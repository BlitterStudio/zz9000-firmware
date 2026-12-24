/*
 * AAR block stores across the two cores (spec 8.11, AAR_GROUP_BLOCK). An
 * app's call runs here in its thread, validates, copies through its request
 * channel and parks. Core 0's main-loop poll (block_store_jobs_poll) only
 * queues a job; the core-1 task worker runs it in block_store.c over the
 * firmware's FatFs, with a RAM disk in place of the SD card, and core 0
 * harvests it. The suite's yield hook is one core-0 pass, then the worker.
 * The RAM disk counts every access by the core that issued it; core 0 must
 * issue none.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define ZZAPP_SERVICES_STANDALONE_TEST
#include "zzapp_services.c"
#include "svc_env.h"

#include <stdio.h>
#include <string.h>

#include "block_store_job.h"
#include "ramdisk.h"

static int checks;
static int failures;

#define CHECK(expr) do { \
	checks++; \
	if (!(expr)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

#define RW (AAR_BLOCK_READ | AAR_BLOCK_WRITE)

static uint8_t data[BLOCK_STORE_MAX_SECTORS * 512u];
static uint8_t back[BLOCK_STORE_MAX_SECTORS * 512u];
static unsigned yields;
static unsigned core0_passes;
static int core0_enabled;
static void (*on_yield)(unsigned n);

/* The suite's task queue. Core 0 queues one internal job at a time, so one
 * entry is enough; it sits in task slot JOB_SLOT. */
#define JOB_SLOT 3
static struct block_store_job queued_job;
static int job_queued;
static int jobs_run;

int fw_update_busy(void)
{
	return 0;
}

int block_store_job_submit(const struct block_store_job *job)
{
	if (job_queued)
		return -1;
	queued_job = *job;
	job_queued = 1;
	return JOB_SLOT;
}

/* Core 0's main loop, as main.c runs it between its other work: it only
 * queues the next job. */
static void core0_post(void)
{
	struct svc_ctx saved;

	zzapp_services_test_set_core(0);
	saved = ctx_save();
	ramdisk_core = 0;
	block_store_jobs_poll();
	ramdisk_core = -1;
	ctx_restore(saved);
	zzapp_services_test_set_core(1);
}

/* The core-1 task worker runs the queued job; core 0 then harvests it. */
static void core1_worker(void)
{
	struct svc_ctx saved;
	uint8_t result[48];
	uint32_t len = 0U;

	if (!job_queued)
		return;
	saved = ctx_save();
	ramdisk_core = 1;
	(void)block_store_job_run(&queued_job, result, &len);
	ramdisk_core = -1;
	ctx_restore(saved);
	job_queued = 0;
	block_store_job_done(JOB_SLOT, 1);
	jobs_run++;
}

static void core0_pass(void)
{
	core0_post();
	core1_worker();
	core0_passes++;
}

/* Passes until no job is left. */
static void drain(void)
{
	int before;

	do {
		before = jobs_run;
		core0_pass();
	} while (jobs_run != before);
}

static void test_yield(void)
{
	yields++;
	if (on_yield)
		on_yield(yields);
	if (core0_enabled)
		core0_pass();
}

static void make_store(const char *path, uint32_t sectors, uint8_t fill)
{
	if (ramdisk_make_file(path, sectors, fill) != 0) {
		fprintf(stderr, "cannot create %s\n", path);
		exit(2);
	}
}

/* Sector `s` of a store as FatFs reads it from the medium. */
static void read_back(const char *path, uint32_t s, uint8_t *out)
{
	CHECK(ramdisk_read_sector(path, s, out) == 0);
}

static void reset(unsigned apps)
{
	unsigned i;

	svc_apps_reset();
	memset(&service_test_kernel, 0, sizeof(service_test_kernel));
	for (i = 0U; i < apps; i++) {
		svc_app_new(i);
		test_force_state(i, AAR_STATE_RUNNING);
	}
	svc_select(0U);
	zzapp_services_test_set_core(1);
	zzapp_services_test_set_yield(test_yield);
	yields = 0U;
	core0_passes = 0U;
	core0_enabled = 1;
	on_yield = NULL;
	job_queued = 0;
	block_store_jobs_forget();

	if (ramdisk_volume(0xA5u) != 0) {
		fprintf(stderr, "cannot make the RAM volume\n");
		exit(2);
	}
	/* The channels' bounce buffers are the SD DMA's: the app's copies
	 * reach the card only through the job's maintenance around the DMA. */
	ramdisk_cache_watch(bstore_buffers, sizeof(bstore_buffers));
	make_store("0:/AAR/BLOCK/DISK.IMG", 64u, 0x11u);
	make_store("0:/AAR/BLOCK/SPARE.IMG", 16u, 0x22u);
}

/* The app's own stores never outlive it: every test ends with none open. */
static void end_all(unsigned apps)
{
	unsigned i;

	for (i = 0U; i < apps; i++) {
		if (zzapp_rec_state(PID_OF(i)) != ZZAPP_REC_LIVE)
			continue;
		svc_select(i);
		zzapp_services_on_app_end();
		(void)zzapp_rec_retire(PID_OF(i));
	}
	drain();
	CHECK(block_store_open_count() == 0u);
	CHECK(!sd_card_core1_owned());
	/* Every access to the card came from a core-1 job. */
	CHECK(ramdisk_stats.core0 == 0u);
}

static void test_group_declared(void)
{
	uint8_t reply[ZZAPP_MAILBOX_PAYLOAD_BYTES];
	uint16_t len = 0U;

	/* QUERY carries the block group to the client while, and only while,
	 * the SD card's volume is there. */
	block_store_attach(NULL, 0u);
	CHECK(!zzapp_services_block_available());
	CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_QUERY, NULL, 0U, reply, &len, 1, 0U,
				     0U) == SDK_STATUS_OK &&
	      (zzapp_get_be32(reply + ZZAPP_QUERY_CAPS) & ZZAPP_CAP_BLOCK) == 0U);
	reset(1U);
	CHECK(zzapp_services_block_available());
	CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_QUERY, NULL, 0U, reply, &len, 1, 0U,
				     0U) == SDK_STATUS_OK &&
	      (zzapp_get_be32(reply + ZZAPP_QUERY_CAPS) & ZZAPP_CAP_BLOCK) != 0U);
	end_all(1U);
}

/* A call parks until core 0 has done the work, and moves the data both
 * ways through the channel. */
static void test_sync_io(void)
{
	aar_block_info info;
	int id;
	uint32_t i;

	reset(1U);
	memset(&info, 0, sizeof(info));
	id = zzapp_svc_block_open("disk.img", RW, &info);
	CHECK(id >= 0);
	CHECK(yields >= 1U && core0_passes >= 1U);
	CHECK(info.sector_count == 64u && info.sector_size == 512u &&
	      info.max_sectors >= AAR_MIN_BLOCK_SECTORS &&
	      strcmp(info.name, "DISK.IMG") == 0 &&
	      info.flags == AAR_BLOCKF_IN_USE);
	CHECK(!zzapp_services_wait_registered(PID_OF(0U)));

	for (i = 0u; i < sizeof(data); i++)
		data[i] = (uint8_t)(i * 3u + 1u);
	/* An odd address: the app's buffer has no alignment rule. */
	memmove(data + 1, data, 3u * 512u);
	CHECK(zzapp_svc_block_write(id, 60u, 3u, data + 1) == AAR_OK);
	read_back("0:/AAR/BLOCK/DISK.IMG", 61u, back);
	CHECK(memcmp(back, data + 1 + 512u, 512u) == 0);
	memset(back, 0, sizeof(back));
	CHECK(zzapp_svc_block_read(id, 59u, 4u, back + 3) == AAR_OK);
	CHECK(back[3] == 0x11u && memcmp(back + 3 + 512u, data + 1, 3u * 512u) == 0);
	CHECK(zzapp_svc_block_flush(id) == AAR_OK);
	CHECK(zzapp_svc_block_close(id) == AAR_OK);
	CHECK(block_store_open_count() == 0u);
	/* An app that holds nothing gives its channel back. */
	CHECK(!block_handoff_pending(APP(0).rec));
	end_all(1U);
}

/* The firmware's scheduler drops the kernel lock around the work and
 * charges it to `owner`; here the work runs as it is and the owners of the
 * last jobs are kept. */
static uint32_t work_owners[4];
static unsigned work_count;

void scheduler_core1_run_unlocked(uint32_t owner, void (*fn)(void *),
				  void *arg)
{
	work_owners[work_count % 4u] = owner;
	work_count++;
	fn(arg);
}

/* The job's work is for the app that asked (issues #464, #469), not for an
 * app that shares the channel pool; a create step is nobody's. */
static void test_job_work_owner(void)
{
	int id;

	reset(2U);
	svc_select(1U);
	id = zzapp_svc_block_open("disk.img", AAR_BLOCK_READ, NULL);
	CHECK(id >= 0);
	work_count = 0u;
	CHECK(zzapp_svc_block_read(id, 0u, 8u, back) == AAR_OK);
	CHECK(work_count == 1u && work_owners[0] == PID_OF(1U));
	CHECK(back[0] == 0x11u);
	CHECK(zzapp_svc_block_close(id) == AAR_OK);
	CHECK(zzapp_services_block_owner(0u) == ZZAPP_PID_NONE);
	CHECK(zzapp_services_block_owner(ZZAPP_BSTORE_CHANNELS) == ZZAPP_PID_NONE);
	CHECK(block_store_create_begin("NEW.IMG", 4u) == AAR_OK);
	work_count = 0u;
	drain();
	CHECK(work_count != 0u && work_owners[0] == BLOCK_JOB_NO_OWNER);
	CHECK(!block_store_create_running());
	end_all(2U);
}

/* The checks the spec lists are made on core 1, before anything moves. */
static void test_validation(void)
{
	uint32_t ticket = 0u;
	int ro;
	int rw;

	reset(1U);
	CHECK(zzapp_svc_block_open(NULL, AAR_BLOCK_READ, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_open("disk.img", AAR_BLOCK_WRITE, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_open("disk.img", 7u, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_open(".disk", AAR_BLOCK_READ, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_open("NOSUCH.IMG", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	ro = zzapp_svc_block_open("SPARE.IMG", AAR_BLOCK_READ, NULL);
	rw = zzapp_svc_block_open("DISK.IMG", RW, NULL);
	CHECK(ro >= 0 && rw >= 0 && ro != rw);
	yields = 0U;
	CHECK(zzapp_svc_block_read(99, 0u, 1u, data) == AAR_E_BADF);
	CHECK(zzapp_svc_block_read(-1, 0u, 1u, data) == AAR_E_BADF);
	CHECK(zzapp_svc_block_write(ro, 0u, 1u, data) == AAR_E_BADF);
	CHECK(zzapp_svc_block_write_async(ro, 0u, 1u, data, &ticket) == AAR_E_BADF);
	CHECK(zzapp_svc_block_read(rw, 0u, 0u, data) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_read(rw, 0u, BLOCK_STORE_MAX_SECTORS + 1u, data) ==
	      AAR_E_INVAL);
	CHECK(zzapp_svc_block_read(rw, 63u, 2u, data) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_read(rw, 64u, 1u, data) == AAR_E_INVAL);
	/* No wrap: a sector near 2^64 is outside, whatever the count. */
	CHECK(zzapp_svc_block_read(rw, UINT64_MAX, 2u, data) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_read(rw, 1ull << 32, 1u, data) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_read(rw, 0u, 1u, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_read_async(rw, 0u, 1u, data, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_read_async(rw, 70u, 1u, data, &ticket) == AAR_E_INVAL);
	CHECK(ticket == 0u);
	CHECK(zzapp_svc_block_collect(1u, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_close(5) == AAR_E_BADF);
	CHECK(yields == 0U);
	CHECK(zzapp_svc_block_close(ro) == AAR_OK);
	CHECK(zzapp_svc_block_close(ro) == AAR_E_BADF);
	CHECK(zzapp_svc_block_close(rw) == AAR_OK);
	end_all(1U);
}

/* Spec 8.11 exclusivity holds across apps. */
static void test_exclusive_across_apps(void)
{
	int w;
	int r;

	reset(2U);
	svc_select(0U);
	w = zzapp_svc_block_open("DISK.IMG", RW, NULL);
	CHECK(w >= 0);
	svc_select(1U);
	CHECK(zzapp_svc_block_open("DISK.IMG", AAR_BLOCK_READ, NULL) == AAR_E_BUSY);
	CHECK(zzapp_svc_block_open("DISK.IMG", RW, NULL) == AAR_E_BUSY);
	r = zzapp_svc_block_open("SPARE.IMG", AAR_BLOCK_READ, NULL);
	CHECK(r >= 0);
	svc_select(0U);
	CHECK(zzapp_svc_block_open("SPARE.IMG", AAR_BLOCK_READ, NULL) >= 0);
	CHECK(zzapp_svc_block_open("SPARE.IMG", RW, NULL) == AAR_E_BUSY);
	CHECK(zzapp_svc_block_close(w) == AAR_OK);
	svc_select(1U);
	CHECK(zzapp_svc_block_open("DISK.IMG", AAR_BLOCK_READ, NULL) >= 0);
	end_all(2U);
}

static void test_readonly(void)
{
	aar_block_info list[4];
	uint32_t n = 0u;
	int r;

	reset(1U);
	CHECK(block_store_protect("DISK.IMG", 1) == AAR_OK);
	CHECK(zzapp_svc_block_open("DISK.IMG", RW, NULL) == AAR_E_ACCES);
	r = zzapp_svc_block_open("DISK.IMG", AAR_BLOCK_READ, NULL);
	CHECK(r >= 0);
	CHECK(zzapp_svc_block_write(r, 0u, 1u, data) == AAR_E_BADF);
	CHECK(zzapp_svc_block_list(list, 4u, &n) == AAR_OK && n == 2u);
	CHECK(strcmp(list[0].name, "DISK.IMG") == 0 &&
	      (list[0].flags & AAR_BLOCKF_READONLY) != 0u);
	end_all(1U);
}

static void test_list(void)
{
	aar_block_info list[2];
	uint32_t n = 99u;

	reset(1U);
	CHECK(zzapp_svc_block_list(NULL, 0u, &n) == AAR_E_NOSPC && n == 2u);
	n = 0u;
	memset(list, 0, sizeof(list));
	CHECK(zzapp_svc_block_list(list, 1u, &n) == AAR_E_NOSPC && n == 2u &&
	      strcmp(list[0].name, "DISK.IMG") == 0 && list[1].name[0] == '\0');
	CHECK(zzapp_svc_block_list(list, 2u, &n) == AAR_OK && n == 2u &&
	      strcmp(list[1].name, "SPARE.IMG") == 0 &&
	      list[1].sector_count == 16u);
	CHECK(zzapp_svc_block_list(list, 2u, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_block_list(NULL, 2u, &n) == AAR_E_INVAL);
	/* Listing leaves no channel bound. */
	CHECK(!block_handoff_pending(APP(0).rec));
	end_all(1U);
}

/* One ticket per app: it counts until block_collect consumes it, finished
 * or not, and it is consumed once. */
static void test_ticket_rules(void)
{
	uint32_t t1 = 0u;
	uint32_t t2 = 0u;
	int32_t status = 1;
	int id;

	reset(1U);
	id = zzapp_svc_block_open("DISK.IMG", RW, NULL);
	CHECK(id >= 0);
	core0_passes = 0U;
	memset(back, 0, sizeof(back));
	CHECK(zzapp_svc_block_read_async(id, 0u, 2u, back, &t1) == AAR_OK);
	CHECK(t1 != 0u && core0_passes == 0U);
	CHECK(zzapp_svc_block_read_async(id, 2u, 1u, back, &t2) == AAR_E_BUSY);
	CHECK(zzapp_svc_block_collect(t1, &status) == AAR_E_BUSY);
	CHECK(status == 1);
	core0_pass();
	/* Finished, not yet collected: still the app's one ticket, also once a
	 * sync call has taken the transfer's data off the channel. */
	CHECK(zzapp_svc_block_write_async(id, 2u, 1u, data, &t2) == AAR_E_BUSY);
	CHECK(zzapp_svc_block_read(id, 5u, 1u, data) == AAR_OK);
	CHECK(zzapp_svc_block_write_async(id, 2u, 1u, data, &t2) == AAR_E_BUSY);
	CHECK(t2 == 0u);
	CHECK(zzapp_svc_block_collect(t1 + 1u, &status) == AAR_E_STALE);
	CHECK(zzapp_svc_block_collect(0u, &status) == AAR_E_STALE);
	CHECK(zzapp_svc_block_collect(t1, &status) == AAR_OK && status == AAR_OK);
	CHECK(back[0] == 0x11u && back[1023] == 0x11u);
	CHECK(zzapp_svc_block_collect(t1, &status) == AAR_E_STALE);

	/* The next ticket is a new one; a failed transfer reports its status. */
	ramdisk_fail_writes = 1;
	CHECK(zzapp_svc_block_write_async(id, 2u, 1u, data, &t2) == AAR_OK);
	CHECK(t2 != 0u && t2 != t1);
	core0_pass();
	ramdisk_fail_writes = 0;
	CHECK(zzapp_svc_block_collect(t2, &status) == AAR_OK && status == AAR_E_IO);

	/* A sync call while a ticket's transfer is in flight waits for it; the
	 * ticket stays collectable with its own result. */
	memset(data, 0x5Au, 512u);
	CHECK(zzapp_svc_block_write_async(id, 3u, 1u, data, &t1) == AAR_OK);
	memset(data, 0x00u, 512u);
	memset(back, 0, 512u);
	CHECK(zzapp_svc_block_read(id, 3u, 1u, back) == AAR_OK);
	CHECK(back[0] == 0x5Au && back[511] == 0x5Au);
	CHECK(zzapp_svc_block_collect(t1, &status) == AAR_OK && status == AAR_OK);
	end_all(1U);
}

/* Closing an id with a transfer of the ticket in flight waits for it; the
 * ticket stays collectable after the close. */
static void test_close_waits_for_ticket(void)
{
	uint32_t t = 0u;
	int32_t status = 1;
	int id;

	reset(1U);
	id = zzapp_svc_block_open("DISK.IMG", RW, NULL);
	memset(data, 0x6Bu, 2u * 512u);
	CHECK(zzapp_svc_block_write_async(id, 10u, 2u, data, &t) == AAR_OK);
	core0_passes = 0U;
	CHECK(zzapp_svc_block_close(id) == AAR_OK);
	CHECK(core0_passes >= 2U);
	read_back("0:/AAR/BLOCK/DISK.IMG", 11u, back);
	CHECK(back[0] == 0x6Bu && back[511] == 0x6Bu);
	CHECK(block_store_open_count() == 0u);
	/* The ticket keeps the channel until it is collected. */
	CHECK(block_handoff_pending(APP(0).rec));
	CHECK(zzapp_svc_block_collect(t, &status) == AAR_OK && status == AAR_OK);
	CHECK(!block_handoff_pending(APP(0).rec));
	end_all(1U);
}

static void test_open_limit_and_channels(void)
{
	int ids[ZZAPP_BSTORE_IDS];
	uint32_t i;

	reset(ZZAPP_BSTORE_CHANNELS + 1U);
	for (i = 0u; i < ZZAPP_BSTORE_IDS; i++) {
		ids[i] = zzapp_svc_block_open(i & 1u ? "SPARE.IMG" : "DISK.IMG",
					      AAR_BLOCK_READ, NULL);
		CHECK(ids[i] == (int)i);
	}
	CHECK(zzapp_svc_block_open("DISK.IMG", AAR_BLOCK_READ, NULL) == AAR_E_NOMEM);
	for (i = 0u; i < ZZAPP_BSTORE_IDS; i++)
		CHECK(zzapp_svc_block_close(ids[i]) == AAR_OK);

	/* Every channel held by an app with a store open: the next app has
	 * none until one is given back. */
	for (i = 0u; i < ZZAPP_BSTORE_CHANNELS; i++) {
		svc_select(i);
		CHECK(zzapp_svc_block_open("SPARE.IMG", AAR_BLOCK_READ, NULL) >= 0);
	}
	svc_select(ZZAPP_BSTORE_CHANNELS);
	CHECK(zzapp_svc_block_open("DISK.IMG", AAR_BLOCK_READ, NULL) == AAR_E_NOMEM);
	svc_select(0U);
	CHECK(zzapp_svc_block_close(0) == AAR_OK);
	svc_select(ZZAPP_BSTORE_CHANNELS);
	CHECK(zzapp_svc_block_open("DISK.IMG", AAR_BLOCK_READ, NULL) >= 0);
	end_all(ZZAPP_BSTORE_CHANNELS + 1U);
}

/* An app that ends with a store open for writing: core 0 flushes and closes
 * it, and only then is the shell released and the store free again. */
static void test_teardown_closes_and_holds_shell(void)
{
	uint32_t t = 0u;
	uint32_t syncs;
	int id;

	reset(2U);
	svc_select(0U);
	id = zzapp_svc_block_open("DISK.IMG", RW, NULL);
	CHECK(id >= 0);
	/* A transfer still in flight when the app ends. */
	memset(data, 0x4Du, 512u);
	CHECK(zzapp_svc_block_write_async(id, 7u, 1u, data, &t) == AAR_OK);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(PID_OF(0U));
	CHECK(zzapp_rec_state(PID_OF(0U)) == ZZAPP_REC_RECLAIMED);
	CHECK(APP(0).rec->claim.state == ZZAPP_ST_STOPPING);
	svc_select(1U);
	CHECK(zzapp_svc_block_open("DISK.IMG", AAR_BLOCK_READ, NULL) == AAR_E_BUSY);
	CHECK(block_store_open_count() == 1u);

	syncs = ramdisk_stats.syncs;
	/* The transfer's job, then the release's. */
	core0_pass();
	CHECK(block_store_open_count() == 1u);
	core0_pass();
	CHECK(ramdisk_stats.syncs > syncs);
	read_back("0:/AAR/BLOCK/DISK.IMG", 7u, back);
	CHECK(back[0] == 0x4Du);
	CHECK(!block_handoff_pending(APP(0).rec));
	CHECK(APP(0).rec->claim.state == ZZAPP_ST_IDLE);
	CHECK(block_store_open_count() == 0u);
	svc_select(1U);
	CHECK(zzapp_svc_block_open("DISK.IMG", RW, NULL) >= 0);
	end_all(2U);
}

/* A completed open the app thread never saw (it was stopped right after
 * core 0 answered) is still closed at teardown: core 0 owns the ids. */
static void test_teardown_after_unseen_open(void)
{
	struct zzapp_bstore_channel *ch;

	reset(1U);
	ch = bstore_bind(APP(0).rec);
	CHECK(ch != NULL);
	ch->op = BSTORE_OP_OPEN;
	ch->id = 0u;
	ch->mode = RW;
	strcpy(ch->name, "DISK.IMG");
	bstore_publish(ch, BSTORE_POSTED);
	core0_pass();
	CHECK(block_store_open_count() == 1u);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(PID_OF(0U));
	core0_pass();
	CHECK(block_store_open_count() == 0u);
	CHECK(APP(0).rec->claim.state == ZZAPP_ST_IDLE);
	end_all(1U);
}

static void stop_while_parked(unsigned n)
{
	(void)n;
	/* The stop lands before core 0 got to the request. */
	core0_enabled = 0;
	CHECK(RT(0).wait_kind == ZZAPP_WAIT_BLOCK);
	CHECK(mock_client_stop(&CL(0)) == SDK_STATUS_OK);
}

/* A stop ends the wait with AAR_E_IO; core 0 still finishes the request,
 * and teardown closes the store. */
static void test_stop_while_parked(void)
{
	int id;

	reset(1U);
	id = zzapp_svc_block_open("DISK.IMG", RW, NULL);
	on_yield = stop_while_parked;
	CHECK(zzapp_svc_block_write(id, 0u, 1u, data) == AAR_E_IO);
	CHECK(!zzapp_services_wait_registered(PID_OF(0U)));
	CHECK(zzapp_svc_block_flush(id) == AAR_E_IO);
	on_yield = NULL;
	core0_enabled = 1;
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(PID_OF(0U));
	drain();
	CHECK(block_store_open_count() == 0u);
	end_all(1U);
}

/* zzsd.device's gate: from core 0's enqueue until it harvested the job, the
 * card is core 1's, and core 0 itself has not touched it. A job core 1
 * faulted in ends the app's request with AAR_E_IO. */
static void test_card_owned_while_job_queued(void)
{
	uint32_t t = 0u;
	int32_t status = 1;
	uint32_t writes;
	int id;

	reset(1U);
	id = zzapp_svc_block_open("DISK.IMG", RW, NULL);
	CHECK(id >= 0);
	CHECK(!sd_card_core1_owned());
	memset(data, 0x3Cu, 2u * 512u);
	CHECK(zzapp_svc_block_write_async(id, 4u, 2u, data, &t) == AAR_OK);
	writes = ramdisk_stats.writes;
	core0_post();
	CHECK(job_queued && queued_job.kind == BLOCK_JOB_CHANNEL);
	CHECK(sd_card_core1_owned());
	CHECK(ramdisk_stats.writes == writes && ramdisk_stats.core0 == 0u);
	/* The card is taken: the next pass queues nothing and stays busy. */
	core0_post();
	CHECK(sd_card_core1_owned());
	CHECK(zzapp_svc_block_collect(t, &status) == AAR_E_BUSY);
	core1_worker();
	CHECK(!sd_card_core1_owned());
	CHECK(ramdisk_stats.writes > writes);
	CHECK(zzapp_svc_block_collect(t, &status) == AAR_OK && status == AAR_OK);
	read_back("0:/AAR/BLOCK/DISK.IMG", 5u, back);
	CHECK(back[0] == 0x3Cu && back[511] == 0x3Cu);

	/* Core 1 faulted in the job: the request ends, the card is free. */
	writes = ramdisk_stats.writes;
	CHECK(zzapp_svc_block_write_async(id, 6u, 1u, data, &t) == AAR_OK);
	core0_post();
	CHECK(job_queued && sd_card_core1_owned());
	job_queued = 0;
	block_store_job_done(JOB_SLOT, 0);
	CHECK(!sd_card_core1_owned());
	CHECK(zzapp_svc_block_collect(t, &status) == AAR_OK &&
	      status == AAR_E_IO);
	CHECK(ramdisk_stats.writes == writes);
	end_all(1U);
}

int main(void)
{
	svc_env_init(8U, 0U, NULL);
	test_group_declared();
	test_sync_io();
	test_job_work_owner();
	test_validation();
	test_exclusive_across_apps();
	test_readonly();
	test_list();
	test_ticket_rules();
	test_close_waits_for_ticket();
	test_open_limit_and_channels();
	test_teardown_closes_and_holds_shell();
	test_teardown_after_unseen_open();
	test_stop_while_parked();
	test_card_owned_while_job_queued();
	printf("block_store_test: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
