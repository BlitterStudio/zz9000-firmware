/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The app services over the AAR transport (zzapp_services.c), on the host:
 * claim and release, the deferred load ops, files, console, log, events and
 * messages, display and palette, audio, the system pass, the doorbell, the
 * quarantine and reset. The services run on the stub kernel and loader of
 * ZZAPP_SERVICES_STANDALONE_TEST over the record arena and an injected
 * host-visible heap. The client is the reference model of aar/transport.h,
 * bound from the control block descriptors, answering from the yield hook the
 * services call in every wait loop.
 */
#define _GNU_SOURCE
#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 201112L
#define _Static_assert(cond, msg) typedef char zzapp_sa_##__LINE__[(cond) ? 1 : -1]
#endif

#define ZZAPP_SERVICES_STANDALONE_TEST
#include "zzapp_services.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "card_pool.h"
#include "host_card_pool.h"
#include "memorymap.h"
#include "xil_cache.h"

struct xil_cache_mock_state g_xil_cache_mock;
int smp_cpu_id(void) { return 0; }
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t state) { (void)state; }
void smp_raw_spin_lock(volatile uint32_t *word) { *word = 1U; }
int smp_raw_spin_try_lock(volatile uint32_t *word)
{
	if (*word)
		return 0;
	*word = 1U;
	return 1;
}
void smp_raw_spin_unlock(volatile uint32_t *word) { *word = 0U; }

static int checks;
static int failures;

#define CHECK(expr) do { \
	checks++; \
	if (!(expr)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

/* The host's single retire path (zzapp_host.c) is not linked: the tables go
 * back and the wire layer holds or frees the shell. */
extern unsigned svc_test_latch_calls;
#define latch_calls svc_test_latch_calls
extern int (*svc_test_swap_tracked)(uint32_t surface_id, uint64_t frame_id);
static unsigned revoke_visible_calls;
void zzapp_host_revoke_visible(void)
{
	revoke_visible_calls++;
}

int zzapp_rec_retire(uint32_t pid)
{
	zzapp_rec_t *rec = zzapp_rec_by_pid(pid);

	if (!rec || zzapp_rec_state(pid) == ZZAPP_REC_FREE)
		return -1;
	(void)zzapp_rec_set_state(rec, ZZAPP_REC_RETIRING);
	zzapp_rec_retire_tables(rec);
	return zzapp_services_retire_wire(rec);
}

/* ---- Arena and heap --------------------------------------------------------- */

#define HEAP_78M (78U << 20)
#define DDR_WB 0x15de6U
static uint32_t bsp[4096];

static void setup_arena(uint32_t apps)
{
	zzapp_rec_layout_t lay;
	uint32_t addr;
	uint32_t i;

	host_card_pool_reset(128U << 20);
	zzapp_rec_layout_for(apps, HEAP_78M, &lay);
	addr = card_pool_alloc_aligned(&card_pool, lay.bytes, ZZAPP_REC_ARENA_ALIGN,
		CARD_POOL_OWNER(CARD_POOL_CLASS_APP_ARENA, 0U));
	CHECK(addr != 0U);
	CHECK(zzapp_rec_arena_init((void *)(uintptr_t)addr, &lay) == 0);
	for (i = 0U; i < 4096U; i++)
		bsp[i] = (i << 20) | DDR_WB;
	zzapp_as_init(bsp);
}

#define HEAP_BLOCKS 128U

typedef struct {
	void *ptr;
	uint32_t card;
	uint32_t bytes;
} heap_block_t;

static struct {
	heap_block_t block[HEAP_BLOCKS];
	uint32_t next_card;
	uint32_t allocs, frees, live;
	int32_t fail_after;	/* allocations that still succeed; -1 never fail */
} heap;

static void heap_reset(void)
{
	uint32_t i;

	for (i = 0U; i < HEAP_BLOCKS; i++)
		free(heap.block[i].ptr);
	memset(&heap, 0, sizeof(heap));
	heap.next_card = 0x04000000U;
	heap.fail_after = -1;
}

static int heap_alloc(void *ctx, uint32_t bytes, uint32_t align, uint32_t lo,
		      uint32_t hi, void **ptr, uint32_t *card)
{
	uint32_t i;
	void *p;

	(void)ctx;
	(void)lo;
	(void)hi;
	if (heap.fail_after == 0)
		return -1;
	if (heap.fail_after > 0)
		heap.fail_after--;
	for (i = 0U; i < HEAP_BLOCKS && heap.block[i].ptr; i++)
		;
	if (i == HEAP_BLOCKS)
		return -1;
	p = aligned_alloc(align, bytes);
	if (!p)
		return -1;
	memset(p, 0xA5, bytes);
	heap.next_card = (heap.next_card + align - 1U) & ~(align - 1U);
	heap.block[i].ptr = p;
	heap.block[i].card = heap.next_card;
	heap.block[i].bytes = bytes;
	heap.next_card += bytes + 0x2000U;
	heap.allocs++;
	heap.live++;
	*ptr = p;
	*card = heap.block[i].card;
	return 0;
}

static int heap_release(void *ctx, void *ptr, uint32_t card)
{
	uint32_t i;

	(void)ctx;
	for (i = 0U; i < HEAP_BLOCKS; i++) {
		if (heap.block[i].ptr == ptr && heap.block[i].card == card) {
			free(ptr);
			memset(&heap.block[i], 0, sizeof(heap.block[i]));
			heap.live--;
			heap.frees++;
			return 0;
		}
	}
	return -1;
}

/* What the 68k does with a token: board base (0 here) plus token. */
static void *map_token(uint32_t token)
{
	uint32_t i;

	for (i = 0U; i < HEAP_BLOCKS; i++)
		if (heap.block[i].ptr && token >= heap.block[i].card &&
		    token < heap.block[i].card + heap.block[i].bytes)
			return (uint8_t *)heap.block[i].ptr +
			       (token - heap.block[i].card);
	return NULL;
}

uint32_t zzapp_test_hostheap_free(void) { return 0x100000U; }
uint32_t zzapp_test_hostheap_largest(void) { return 0x80000U; }

/* ---- The client ---------------------------------------------------------------- */

typedef struct {
	volatile uint8_t *cb;
	aar_queue sq, cq;
	uint32_t msgs_posted;
} client_t;

static client_t *cur_client;
static zzapp_rec_t *cur_rec;

static uint32_t word(client_t *c, uint32_t off) { return aar_get_be32(c->cb + off); }

static int client_attach(client_t *c, uint32_t cb_token)
{
	volatile uint8_t *cb = map_token(cb_token);
	uint32_t t;

	memset(c, 0, sizeof(*c));
	if (!cb || aar_cb_check(cb) != AAR_OK)
		return -1;
	c->cb = cb;
	t = aar_get_be32(cb + AAR_CB_SQ_DESC + AAR_QD_TOKEN);
	if (aar_cb_queue_bind(&c->sq, (volatile void *)cb,
			      (uint8_t *)map_token(t) +
			      aar_get_be32(cb + AAR_CB_SQ_DESC + AAR_QD_OFFSET),
			      AAR_QUEUE_SQ) != AAR_OK)
		return -1;
	t = aar_get_be32(cb + AAR_CB_CQ_DESC + AAR_QD_TOKEN);
	if (aar_cb_queue_bind(&c->cq, (volatile void *)cb,
			      (uint8_t *)map_token(t) +
			      aar_get_be32(cb + AAR_CB_CQ_DESC + AAR_QD_OFFSET),
			      AAR_QUEUE_CQ) != AAR_OK)
		return -1;
	return 0;
}

/* What the scripted client does. */
static struct {
	int ignore;			/* answer nothing */
	int32_t result;			/* result of file, list and display ops */
	uint32_t file_size;		/* bytes a file offers to read */
	uint32_t file_pos;
	uint32_t console_accept;	/* bytes a console write consumes; 0: all */
	const char *console_in;
	uint32_t console_in_len, console_in_pos;
	uint32_t flip_flags;		/* completion flags of a flip */
	uint32_t pending_vblank;	/* scanout address the next yield shows */
	uint32_t flip_front;		/* the page a flip completion says is shown */
	int no_vblank;			/* the blank never shows a submitted flip */
	uint32_t open_front, open_back, open_spare, open_pitch, open_layout;
	uint32_t ring_delta;		/* added to the ring token an audio open echoes */
	uint32_t clock_step;		/* microseconds per yield */
	unsigned stop_at_yield;		/* set the host stop on this yield; 0: never */
	unsigned yields;
	unsigned nreq[0x70];
	aar_request last[0x70];
	char path[300];
	uint8_t written[1u << 20];
	uint32_t written_len;
	uint8_t console_out[1u << 17];
	uint32_t console_out_len;
	unsigned console_writes;
	unsigned console_outstanding_max;
	char logs[64][AAR_LOG_MAX + 1];
	uint32_t log_len[64];
	unsigned log_count;
	uint8_t msgs[16][AAR_MSG_BYTES];
	unsigned msg_count;
	uint32_t palette[256];
	/* The client's palette when it handled the latest flip request. */
	uint32_t palette_at_flip[256];
	char names[4][24];
	unsigned name_next;
	unsigned wake_on_yield;
	/* API 0.6 */
	char path2[300];
	uint32_t vol[4];		/* blocks total, used, block bytes, flags */
	uint32_t protect;		/* the protection word FILE_STAT reports */
	uint32_t open_caps;		/* reply flags of a display open and resize */
	uint32_t resize_front, resize_back, resize_spare, resize_pitch, resize_w, resize_h;
	int32_t resize_result;
	uint32_t info[6];		/* the out words of DISPLAY_INFO */
	uint32_t mode_total, mode_max_len;
	char title[300];
	uint8_t menu_wire[AAR_MENU_MAX_BYTES];
	uint32_t ptr_len, ptr_words[2], ptr_last;
	int vblank_silent;
	int32_t vblank_result;
	int64_t time_us;
	uint32_t time_flags;
	uint8_t locale_rec[AAR_LOCALE_REC_BYTES];
	const uint8_t *env_value;
	uint32_t env_len, env_buf_len;
	/* file comments: the client's stored comment, what its completion may
	 * misreport, and what the last SET carried */
	uint8_t comment[AAR_FILE_COMMENT_MAX + 1U];
	uint32_t comment_len;
	int comment_lie;		/* report comment_lie_len, not the length */
	uint32_t comment_lie_len;
	int comment_ok_short;		/* answer OK even when the room was short */
	uint8_t comment_set[512];
	uint32_t comment_set_len;
	const char *picked_path;
	uint32_t picked_bytes, picked_len;
	uint32_t picked_choice;
	uint8_t requester_input[ZZAPP_XPORT_SCRATCH_BYTES];
	const uint8_t *clip_data;
	uint32_t clip_len, clip_cap, clip_seq, clip_max_len;
	int clip_drift, clip_stall;
	uint32_t clip_wr_chunks, clip_wr_off[16], clip_wr_flags[16];
	uint32_t clip_wr_len[16], clip_wr_total[16];
	uint32_t clip_take, clip_fail_chunk, clip_committed;
	/* The card's own blank, from the yield hook: the address handed to the
	 * callbacks of video.c, and which one (0 plain, 1 mailbox with a
	 * latch, 2 mailbox whose latch failed). */
	unsigned blank_at_yield;
	uint32_t blank_addr;
	int blank_mailbox;
	/* AAR_GROUP_NET: the records the client answers with and what it saw.
	 * result of every net op is cl.result; net_out0 replaces out[0] (the
	 * count or the value) when net_out0_set. */
	uint8_t net_rec[AAR_NET_ADDR_REC_BYTES];	/* ACCEPT, RECV, NAME */
	uint8_t net_rec_in[AAR_NET_ADDR_REC_BYTES];	/* CONNECT, BIND, SEND */
	uint8_t net_list[AAR_NET_RESOLVE_MAX][AAR_NET_ADDR_REC_BYTES];
	uint32_t net_list_n;
	uint8_t net_in[2048];
	uint32_t net_in_len, net_in_pos;
	uint8_t net_sent[4096];
	uint32_t net_sent_len, net_take;
	uint32_t net_value;
	int net_out0_set;
	uint32_t net_out0;
	uint16_t net_revents[AAR_NET_POLL_MAX];
	uint8_t net_poll_in[AAR_NET_POLL_MAX * AAR_NET_POLL_REC_BYTES];
	int net_poll_corrupt_id;
} cl;

static uint64_t fake_now;
static uint64_t fake_time(void) { return fake_now; }

static void client_reset(void)
{
	memset(&cl, 0, sizeof(cl));
	cl.open_front = 0x00400000U;
	cl.open_back = 0x00500000U;
	cl.open_pitch = 1280U;
	cl.open_layout = AAR_LAYOUT_RGB565_BE;
	cl.clock_step = 1000U;
}

static void client_post(client_t *c, aar_completion *d)
{
	CHECK(aar_queue_post_completion(&c->cq, d, NULL, NULL) == AAR_OK);
}

static uint8_t clip_sink[1u << 20];

static void client_handle(client_t *c, const aar_request *r)
{
	aar_completion d;
	uint8_t *buf = r->buf ? (uint8_t *)map_token(r->buf) + r->buf_off : NULL;
	uint32_t i;

	if (r->op < 0x70U) {
		cl.nreq[r->op]++;
		cl.last[r->op] = *r;
	}
	memset(&d, 0, sizeof(d));
	d.op = r->op;
	d.id = r->id;
	d.result = cl.result;
	switch (r->op) {
	case AAR_OP_LOG:
		if (cl.log_count < 64U && buf) {
			cl.log_len[cl.log_count] = r->buf_len;
			memcpy(cl.logs[cl.log_count], buf, r->buf_len);
			cl.logs[cl.log_count][r->buf_len] = '\0';
		}
		cl.log_count++;
		return;
	case AAR_OP_MSG: {
		uint8_t m[AAR_MSG_BYTES];

		/* The request struct does not carry msg bytes; they are read from
		 * the entry by the caller (client_service). */
		(void)m;
		return;
	}
	case AAR_OP_FILE_OPEN:
	case AAR_OP_LIST_OPEN:
	case AAR_OP_FILE_STAT:
		if (buf)
			strncpy(cl.path, (const char *)buf, sizeof(cl.path) - 1U);
		cl.file_pos = 0U;
		d.out[AAR_R_STAT_SIZE_LO] = cl.file_size;
		d.out[AAR_R_STAT_MTIME_LO] = 1234U;
		d.out[AAR_R_STAT_MODE] = AAR_MODE_FILE;
		d.out[AAR_R_STAT_PROTECT] = cl.protect;
		break;
	case AAR_OP_FILE_REQUEST: {
		uint32_t in = r->arg[AAR_A_FILE_REQUEST_IN_BYTES];

		CHECK(buf && in <= r->buf_len && in <= sizeof(cl.requester_input));
		if (buf && in <= r->buf_len && in <= sizeof(cl.requester_input))
			memcpy(cl.requester_input, buf, in);
		if (buf && !cl.ignore && cl.picked_path && cl.picked_bytes <= r->buf_len)
			memcpy(buf, cl.picked_path, cl.picked_bytes);
		d.out[AAR_R_FILE_REQUEST_LEN] = cl.picked_len;
		break;
	}
	case AAR_OP_REQUESTER:
		CHECK(buf && r->buf_len <= sizeof(cl.requester_input));
		if (buf && r->buf_len <= sizeof(cl.requester_input))
			memcpy(cl.requester_input, buf, r->buf_len);
		d.out[AAR_R_REQUESTER_CHOICE] = cl.picked_choice;
		break;
	case AAR_OP_FILE_READ: {
		uint32_t left = cl.file_size - cl.file_pos;
		uint32_t n = r->arg[AAR_A_FILE_LEN] < left ? r->arg[AAR_A_FILE_LEN] : left;

		for (i = 0U; i < n; i++)
			buf[i] = (uint8_t)((cl.file_pos + i) * 7U + 3U);
		cl.file_pos += n;
		d.out[AAR_R_FILE_COUNT] = n;
		break;
	}
	case AAR_OP_FILE_WRITE: {
		uint32_t n = r->arg[AAR_A_FILE_LEN];

		if (cl.written_len + n <= sizeof(cl.written))
			memcpy(cl.written + cl.written_len, buf, n);
		cl.written_len += n;
		d.out[AAR_R_FILE_COUNT] = n;
		break;
	}
	case AAR_OP_FILE_SEEK:
		d.out[AAR_R_FILE_POS_HI] = r->arg[AAR_A_FILE_OFF_HI];
		d.out[AAR_R_FILE_POS_LO] = r->arg[AAR_A_FILE_OFF_LO] + 1U;
		break;
	case AAR_OP_LIST_NEXT:
		if (cl.name_next < 3U) {
			strcpy((char *)buf, cl.names[cl.name_next++]);
			d.out[AAR_R_LIST_MODE] = AAR_MODE_FILE;
		} else {
			d.result = AAR_E_NOENT;
		}
		break;
	case AAR_OP_CONSOLE_WRITE: {
		uint32_t n = r->buf_len;

		cl.console_writes++;
		if (cl.console_accept != 0U && cl.console_accept < n)
			n = cl.console_accept;
		if (cl.console_out_len + n <= sizeof(cl.console_out))
			memcpy(cl.console_out + cl.console_out_len, buf, n);
		cl.console_out_len += n;
		d.out[AAR_R_CONSOLE_COUNT] = n;
		d.result = AAR_OK;
		break;
	}
	case AAR_OP_CONSOLE_READ: {
		uint32_t left = cl.console_in_len - cl.console_in_pos;
		uint32_t n = r->buf_len < left ? r->buf_len : left;

		memcpy(buf, cl.console_in + cl.console_in_pos, n);
		cl.console_in_pos += n;
		d.out[AAR_R_CONSOLE_COUNT] = n;
		d.result = AAR_OK;
		break;
	}
	case AAR_OP_DISPLAY_OPEN:
		d.flags = (uint16_t)cl.open_caps;
		d.out[AAR_R_DISPLAY_OPEN_ID] = 7U;
		d.out[AAR_R_DISPLAY_OPEN_PITCH] = cl.open_pitch;
		d.out[AAR_R_DISPLAY_OPEN_LAYOUT] = cl.open_layout;
		d.out[AAR_R_DISPLAY_OPEN_FRONT] = cl.open_front;
		d.out[AAR_R_DISPLAY_OPEN_BACK] = cl.open_back;
		d.out[AAR_R_DISPLAY_OPEN_SPARE] = cl.open_spare;
		break;
	case AAR_OP_DISPLAY_FLIP:
		memcpy(cl.palette_at_flip, cl.palette, sizeof(cl.palette));
		d.flags = (uint16_t)cl.flip_flags;
		d.out[AAR_R_DISPLAY_FLIP_FRONT] = cl.flip_front;
		if ((cl.flip_flags & ZZAPP_FLIPF_SUBMITTED) != 0U && !cl.no_vblank)
			cl.pending_vblank = 1U;	/* resolved by the yield hook */
		break;
	case AAR_OP_DISPLAY_PALETTE:
		for (i = 0U; i < r->arg[AAR_A_DISPLAY_PALETTE_COUNT] && i < 256U; i++)
			cl.palette[r->arg[AAR_A_DISPLAY_PALETTE_FIRST] + i] =
				zzapp_get_be32(buf + i * 4U);
		break;
	case AAR_OP_FILE_DELETE:
	case AAR_OP_DIR_CREATE:
	case AAR_OP_FILE_SET_DATE:
	case AAR_OP_FILE_SET_PROTECT:
		if (buf)
			strncpy(cl.path, (const char *)buf, sizeof(cl.path) - 1U);
		break;
	case AAR_OP_FILE_RENAME:
		if (buf) {
			strncpy(cl.path, (const char *)buf, sizeof(cl.path) - 1U);
			strncpy(cl.path2,
				(const char *)buf + strlen((const char *)buf) + 1U,
				sizeof(cl.path2) - 1U);
		}
		break;
	case AAR_OP_FILE_GET_COMMENT: {
		uint32_t cap = r->arg[AAR_A_FILE_COMMENT_CAP];
		uint32_t n = cl.comment_len < cap ? cl.comment_len : cap;

		CHECK(buf && cap <= r->buf_len);
		/* The path is read first, the comment is written over it. */
		strncpy(cl.path, (const char *)buf, sizeof(cl.path) - 1U);
		if (n != 0U)
			memcpy(buf, cl.comment, n);
		d.out[AAR_R_FILE_COMMENT_LEN] = cl.comment_lie ?
			cl.comment_lie_len : cl.comment_len;
		if (cl.result == 0 && cl.comment_len > cap && !cl.comment_ok_short)
			d.result = AAR_E_NOSPC;
		break;
	}
	case AAR_OP_FILE_SET_COMMENT: {
		uint32_t pl;

		CHECK(buf != NULL);
		pl = (uint32_t)strlen((const char *)buf) + 1U;
		CHECK(r->buf_len >= pl);
		strncpy(cl.path, (const char *)buf, sizeof(cl.path) - 1U);
		cl.comment_set_len = r->buf_len - pl;
		if (cl.comment_set_len <= sizeof(cl.comment_set))
			memcpy(cl.comment_set, buf + pl, cl.comment_set_len);
		if (cl.result == 0 && cl.comment_set_len <= AAR_FILE_COMMENT_MAX) {
			memcpy(cl.comment, buf + pl, cl.comment_set_len);
			cl.comment_len = cl.comment_set_len;
		}
		break;
	}
	case AAR_OP_VOLUME_INFO:
		if (buf)
			strncpy(cl.path, (const char *)buf, sizeof(cl.path) - 1U);
		memcpy(d.out, cl.vol, sizeof(cl.vol));
		break;
	case AAR_OP_DISPLAY_INFO:
		memcpy(d.out, cl.info, sizeof(cl.info));
		break;
	case AAR_OP_DISPLAY_MODES: {
		uint32_t room = buf ? r->buf_len / AAR_DISPLAY_MODE_REC_BYTES : 0U;
		uint32_t n = room < cl.mode_total ? room : cl.mode_total;

		if (r->buf_len > cl.mode_max_len)
			cl.mode_max_len = r->buf_len;
		for (i = 0U; i < n; i++) {
			uint8_t *p = buf + i * AAR_DISPLAY_MODE_REC_BYTES;

			zzapp_put_be32(p, 100U + i);
			zzapp_put_be32(p + 4U, 200U + i);
			zzapp_put_be32(p + 8U, 50000U + i);
			zzapp_put_be32(p + 12U, 0xffffffffU);
			zzapp_put_be32(p + 16U, 0xffffffffU);
			zzapp_put_be32(p + 20U, 7U);
		}
		d.out[AAR_R_DISPLAY_MODES_COUNT] = n;
		d.out[AAR_R_DISPLAY_MODES_TOTAL] = cl.mode_total;
		break;
	}
	case AAR_OP_DISPLAY_RESIZE:
		cl.resize_w = r->arg[AAR_A_DISPLAY_RESIZE_W];
		cl.resize_h = r->arg[AAR_A_DISPLAY_RESIZE_H];
		if (cl.resize_result != 0) {
			d.result = cl.resize_result;
			break;
		}
		d.flags = (uint16_t)cl.open_caps;
		d.out[AAR_R_DISPLAY_OPEN_ID] = 9U;
		d.out[AAR_R_DISPLAY_OPEN_PITCH] = cl.resize_pitch;
		d.out[AAR_R_DISPLAY_OPEN_LAYOUT] = cl.open_layout;
		d.out[AAR_R_DISPLAY_OPEN_FRONT] = cl.resize_front;
		d.out[AAR_R_DISPLAY_OPEN_BACK] = cl.resize_back;
		d.out[AAR_R_DISPLAY_OPEN_SPARE] = cl.resize_spare;
		break;
	case AAR_OP_DISPLAY_TITLE:
		if (buf)
			strncpy(cl.title, (const char *)buf, sizeof(cl.title) - 1U);
		break;
	case AAR_OP_DISPLAY_MENU:
		if (r->buf_len != 0U) {
			CHECK(buf && r->buf_len <= sizeof(cl.menu_wire));
			if (buf && r->buf_len <= sizeof(cl.menu_wire))
				memcpy(cl.menu_wire, buf, r->buf_len);
		}
		break;
	case AAR_OP_DISPLAY_POINTER:
		cl.ptr_len = r->buf_len;
		if (buf && r->buf_len >= 8U) {
			cl.ptr_words[0] = zzapp_get_be32(buf);
			cl.ptr_words[1] = zzapp_get_be32(buf + 4U);
			cl.ptr_last = zzapp_get_be32(buf + r->buf_len - 4U);
		}
		break;
	case AAR_OP_DISPLAY_VBLANK:
		if (cl.vblank_silent)
			return;
		if (cl.vblank_result != 0)
			d.result = cl.vblank_result;
		break;
	case AAR_OP_TIME_UNIX:
		d.out[AAR_R_TIME_UNIX_US_HI] = (uint32_t)((uint64_t)cl.time_us >> 32);
		d.out[AAR_R_TIME_UNIX_US_LO] = (uint32_t)cl.time_us;
		d.out[AAR_R_TIME_UNIX_FLAGS] = cl.time_flags;
		break;
	case AAR_OP_LOCALE_INFO:
		if (buf)
			memcpy(buf, cl.locale_rec, sizeof(cl.locale_rec));
		break;
	case AAR_OP_ENV_GET: {
		uint32_t n = r->buf_len < cl.env_len ? r->buf_len : cl.env_len;

		/* The name is read first, the value is written over it. */
		strncpy(cl.path, (const char *)buf, sizeof(cl.path) - 1U);
		cl.env_buf_len = r->buf_len;
		if (n)
			memcpy(buf, cl.env_value, n);
		if (cl.env_len < r->buf_len)
			buf[cl.env_len] = 0;
		d.out[AAR_R_ENV_LEN] = cl.env_len;
		break;
	}
	case AAR_OP_CLIP_READ: {
		uint32_t off = r->arg[AAR_A_CLIP_OFFSET];
		uint32_t size;
		uint32_t n = 0U;

		if (off == 0U)
			cl.clip_seq = 0U;
		cl.clip_seq++;
		if (r->buf_len > cl.clip_max_len)
			cl.clip_max_len = r->buf_len;
		size = cl.clip_len + (cl.clip_drift && cl.clip_seq > 1U ? 1U : 0U);
		if (off <= cl.clip_len && !(cl.clip_stall && cl.clip_seq > 1U)) {
			n = cl.clip_len - off;
			if (n > r->buf_len)
				n = r->buf_len;
			if (cl.clip_cap != 0U && n > cl.clip_cap)
				n = cl.clip_cap;
			if (n)
				memcpy(buf, cl.clip_data + off, n);
		}
		d.out[AAR_R_CLIP_READ_SIZE] = size;
		d.out[AAR_R_CLIP_READ_COUNT] = n;
		break;
	}
	case AAR_OP_CLIP_WRITE: {
		uint32_t off = r->arg[AAR_A_CLIP_OFFSET];
		unsigned k = cl.clip_wr_chunks;

		if (k < 16U) {
			cl.clip_wr_off[k] = off;
			cl.clip_wr_flags[k] = r->flags;
			cl.clip_wr_len[k] = r->buf_len;
			cl.clip_wr_total[k] = r->arg[AAR_A_CLIP_TOTAL];
		}
		cl.clip_wr_chunks++;
		if (cl.clip_fail_chunk != 0U && cl.clip_wr_chunks == cl.clip_fail_chunk) {
			d.result = AAR_E_NOMEM;
			break;
		}
		if (buf && off + r->buf_len <= sizeof(clip_sink))
			memcpy(clip_sink + off, buf, r->buf_len);
		d.out[AAR_R_CLIP_WRITE_COUNT] = cl.clip_take != 0U ?
			cl.clip_take : r->buf_len;
		if (r->flags & AAR_CLIPF_LAST)
			cl.clip_committed++;
		break;
	}
	case AAR_OP_AUDIO_OPEN:
		d.out[AAR_R_AUDIO_OPEN_RATE] = r->arg[AAR_A_AUDIO_OPEN_RATE];
		d.out[AAR_R_AUDIO_OPEN_CHANNELS] = r->arg[AAR_A_AUDIO_OPEN_CHANNELS];
		d.out[AAR_R_AUDIO_OPEN_RING] = r->buf + cl.ring_delta;
		d.out[AAR_R_AUDIO_OPEN_RING_BYTES] = r->buf_len;
		d.out[AAR_R_AUDIO_OPEN_FRAMES] =
			(r->buf_len - AAR_AUDIO_RING_HDR_BYTES) / 4U;
		break;
	case AAR_OP_NET_CONNECT:
	case AAR_OP_NET_BIND:
		CHECK(buf && r->buf_len == AAR_NET_ADDR_REC_BYTES);
		if (buf && r->buf_len == AAR_NET_ADDR_REC_BYTES)
			memcpy(cl.net_rec_in, buf, AAR_NET_ADDR_REC_BYTES);
		break;
	case AAR_OP_NET_ACCEPT:
	case AAR_OP_NET_NAME:
		CHECK(buf && r->buf_len == AAR_NET_ADDR_REC_BYTES);
		if (buf && r->buf_len == AAR_NET_ADDR_REC_BYTES)
			memcpy(buf, cl.net_rec, AAR_NET_ADDR_REC_BYTES);
		break;
	case AAR_OP_NET_SEND: {
		uint32_t head = (r->flags & AAR_NET_ENTRY_ADDR) ?
				AAR_NET_ADDR_REC_BYTES : 0U;
		uint32_t n = r->arg[AAR_A_NET_LEN];
		uint32_t room = n < sizeof(cl.net_sent) ? n : sizeof(cl.net_sent);

		CHECK(r->buf_len == head + n);
		if (head != 0U && buf)
			memcpy(cl.net_rec_in, buf, head);
		if (n != 0U && buf)
			memcpy(cl.net_sent, buf + head, room);
		cl.net_sent_len = n;
		d.out[AAR_R_NET_COUNT] = cl.net_take != 0U && cl.net_take < n ?
			cl.net_take : n;
		break;
	}
	case AAR_OP_NET_RECV: {
		uint32_t head = (r->flags & AAR_NET_ENTRY_ADDR) ?
				AAR_NET_ADDR_REC_BYTES : 0U;
		uint32_t n = r->arg[AAR_A_NET_LEN];
		uint32_t left = cl.net_in_len - cl.net_in_pos;
		uint32_t take = n < left ? n : left;

		CHECK(r->buf_len == head + n);
		if (head != 0U && buf)
			memcpy(buf, cl.net_rec, head);
		if (take != 0U && buf)
			memcpy(buf + head, cl.net_in + cl.net_in_pos, take);
		if ((r->arg[AAR_A_NET_FLAGS] & AAR_NETF_PEEK) == 0U)
			cl.net_in_pos += take;
		d.out[AAR_R_NET_COUNT] = take;
		break;
	}
	case AAR_OP_NET_GET_OPTION:
		d.out[AAR_R_NET_VALUE] = cl.net_value;
		break;
	case AAR_OP_NET_POLL: {
		uint32_t n = r->arg[AAR_A_NET_POLL_COUNT];
		uint32_t ready = 0U;

		CHECK(n <= AAR_NET_POLL_MAX && r->buf_len == n * AAR_NET_POLL_REC_BYTES &&
		      (n == 0U ? buf == NULL : buf != NULL));
		if (!buf || n > AAR_NET_POLL_MAX)
			break;
		memcpy(cl.net_poll_in, buf, n * AAR_NET_POLL_REC_BYTES);
		for (i = 0U; i < n; i++) {
			uint8_t *p = buf + i * AAR_NET_POLL_REC_BYTES;

			zzapp_put_be16(p + AAR_NET_POLL_REC_REVENTS,
				       cl.net_revents[i]);
			if (cl.net_revents[i] != 0U)
				ready++;
		}
		if (cl.net_poll_corrupt_id)
			zzapp_put_be32(buf + AAR_NET_POLL_REC_ID, 99U);
		d.out[AAR_R_NET_COUNT] = ready;
		break;
	}
	case AAR_OP_NET_RESOLVE: {
		uint32_t max = r->arg[AAR_A_NET_RESOLVE_MAX];
		uint32_t n = cl.net_list_n < max ? cl.net_list_n : max;

		CHECK(buf && max >= 1U && max <= AAR_NET_RESOLVE_MAX &&
		      r->buf_len >= max * AAR_NET_ADDR_REC_BYTES &&
		      r->buf_len >= strlen((const char *)buf) + 1U);
		if (!buf)
			break;
		strncpy(cl.path, (const char *)buf, sizeof(cl.path) - 1U);
		memcpy(buf, cl.net_list, n * AAR_NET_ADDR_REC_BYTES);
		d.out[AAR_R_NET_COUNT] = n;
		break;
	}
	default:
		break;
	}
	if (cl.net_out0_set && r->op >= AAR_OP_NET_SOCKET &&
	    r->op <= AAR_OP_NET_RESOLVE)
		d.out[0] = cl.net_out0;
	if (!cl.ignore)
		client_post(c, &d);
}

/* Drain the SQ the way the library's service loop does. */
static void client_service(client_t *c)
{
	const volatile uint8_t *slot;

	while (c && aar_queue_peek(&c->sq, NULL, &slot) == 1) {
		aar_request r;
		uint16_t op = aar_get_be16(slot + AAR_ENTRY_OP);

		if (op == AAR_OP_MSG) {
			if (cl.msg_count < 16U)
				aar_entry_get_msg(slot, cl.msgs[cl.msg_count]);
			cl.msg_count++;
			cl.nreq[AAR_OP_MSG]++;
		} else {
			aar_entry_get_request(slot, &r);
			client_handle(c, &r);
		}
		aar_queue_pop(&c->sq, NULL);
	}
}

static void client_yield(void)
{
	cl.yields++;
	fake_now += cl.clock_step;
	if (cl.stop_at_yield != 0U && cl.yields == cl.stop_at_yield)
		cur_rec->host.stop_requested = 1U;
	if (cl.blank_at_yield != 0U && cl.yields == cl.blank_at_yield) {
		uint32_t scan = 0U;

		if (cl.blank_mailbox) {
			if (zzapp_services_display_mailbox_begin(cl.blank_addr, &scan))
				zzapp_services_display_mailbox_end(cl.blank_mailbox == 1);
		} else {
			zzapp_services_display_vblank(cl.blank_addr);
		}
	}
	/* The vertical blank that follows a flip the client submitted: it shows
	 * the address the services published. */
	if (cl.pending_vblank == 2U) {
		cl.pending_vblank = 0U;
		zzapp_services_display_vblank(
			runtime_of(cur_rec)->display_flip_address);
	}
	client_service(cur_client);
	if (cl.pending_vblank == 1U)
		cl.pending_vblank = 2U;
}

/* ---- Mailbox helpers ---------------------------------------------------------------- */

static uint32_t request_seq;

static uint16_t mbox(uint16_t op, uint32_t handle, uint32_t w0, uint32_t w1,
		     uint8_t *reply, uint16_t *reply_len)
{
	uint8_t req[ZZAPP_MAILBOX_PAYLOAD_BYTES];
	uint16_t len = 0U;
	uint8_t scratch[ZZAPP_MAILBOX_PAYLOAD_BYTES];

	memset(req, 0, sizeof(req));
	zzapp_put_be32(req, w0);
	zzapp_put_be32(req + 4U, w1);
	zzapp_put_be32(req + ZZAPP_SEL_HANDLE, handle);
	return zzapp_mailbox_dispatch(op, req, sizeof(req),
				      reply ? reply : scratch,
				      reply_len ? reply_len : &len, 1,
				      ++request_seq, 0U);
}

static zzapp_rec_t *claim(client_t *c, uint32_t *handle_out)
{
	uint8_t reply[48];
	uint16_t len = 0U;
	uint16_t st = zzapp_mailbox_dispatch(ZZAPP_OP_CLAIM, NULL, 0U, reply,
					     &len, 1, 0U, 0U);
	uint32_t handle;
	zzapp_rec_t *rec;

	if (st != SDK_STATUS_OK) {
		CHECK(0);
		return NULL;
	}
	CHECK(len == ZZAPP_CLAIM_REPLY_BYTES);
	handle = zzapp_get_be32(reply + ZZAPP_CLAIM_HANDLE);
	rec = zzapp_rec_by_handle(handle);
	CHECK(rec != NULL);
	CHECK(zzapp_get_be32(reply + ZZAPP_CLAIM_CB_BYTES) == AAR_PAIR_BYTES);
	CHECK(client_attach(c, zzapp_get_be32(reply + ZZAPP_CLAIM_CB_TOKEN)) == 0);
	cur_client = c;
	cur_rec = rec;
	zzapp_services_select_pid(rec->hdr.pid);
	if (handle_out)
		*handle_out = handle;
	return rec;
}

/* One deferred op through the mailbox and the system pass. Returns the reply
 * status; *reply_len and reply hold the harvested reply. */
static uint16_t deferred(uint16_t op, uint32_t handle, uint32_t w0, uint32_t w1,
			 uint8_t *reply, uint16_t *reply_len)
{
	uint16_t st = mbox(op, handle, w0, w1, NULL, NULL);
	uint32_t id = 0U, cookie = 0U;
	uint16_t hop = 0U, hst = 0U, hlen = 0U;
	uint8_t hreply[ZZAPP_MAILBOX_PAYLOAD_BYTES];
	unsigned i;

	if (st != SDK_STATUS_QUEUED)
		return st;
	zzapp_services_test_set_core(1);
	for (i = 0U; i < 6U; i++) {
		zzapp_services_poll();
		if (zzapp_mailbox_harvest(&id, &cookie, &hop, &hst, hreply, &hlen))
			break;
	}
	CHECK(i < 6U);
	CHECK(id == request_seq && hop == op);
	if (reply_len)
		*reply_len = hlen;
	if (reply)
		memcpy(reply, hreply, hlen);
	zzapp_mailbox_harvest_ack();
	return hst;
}

static void reset_all(void)
{
	zzapp_xport_env_t e;
	uint32_t i;

	for (i = 0U; i < ZZAPP_REC_MAX_APPS; i++)
		; /* records are re-initialised by the arena */
	zzapp_services_test_reset();
	heap_reset();
	/* The event block of an earlier test lived in the heap just reset. */
	zzapp_xport_init(NULL);
	(void)zzapp_xport_events_init();
	memset(&e, 0, sizeof(e));
	e.alloc = heap_alloc;
	e.release = heap_release;
	e.lo = HOST_VISIBLE_HEAP_ADDRESS;
	e.hi = 0x08100000U;
	e.token_adjust = 0U;
	zzapp_xport_init(&e);
	setup_arena(16U);
	client_reset();
	fake_now = 1000000U;
	latch_calls = 0U;
	revoke_visible_calls = 0U;
	svc_test_swap_tracked = NULL;
	zzapp_test_present_flush_count = 0U;
	request_seq = 0U;
	cur_client = NULL;
	cur_rec = NULL;
	zzapp_services_test_set_time(fake_time);
	zzapp_services_test_set_yield(client_yield);
	zzapp_services_test_set_core(1);
}

static void give_space(zzapp_rec_t *rec)
{
	CHECK(zzapp_as_create(&rec->proc.as, rec->hdr.pid) == 0);
}

/* ---- Claim, QUERY, LIST, RELEASE -------------------------------------------------------- */

static void test_claim_release(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	uint8_t reply[48];
	uint16_t len;
	zzapp_rec_stats_t before, after;

	reset_all();
	zzapp_rec_stats(&before);
	CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_QUERY, NULL, 0U, reply, &len, 1, 0U,
				     0U) == SDK_STATUS_OK);
	CHECK(len == ZZAPP_MAILBOX_PAYLOAD_BYTES);
	/* A library of minor 7 names no minor and refuses one above its own. */
	CHECK(zzapp_get_be32(reply + ZZAPP_QUERY_ABI_MINOR) ==
	      ZZAPP_ABI_MINOR_UNNAMED);
	{
		static const struct {
			uint32_t client, reported;
		} named[] = {
			{ 6U, ZZAPP_ABI_MINOR_UNNAMED },
			{ 7U, 7U },
			{ 8U, 8U },
			{ AAR_API_MINOR, AAR_API_MINOR },
			{ AAR_API_MINOR + 1U, AAR_API_MINOR },
		};
		uint8_t req[ZZAPP_QUERY_REQ_BYTES];
		uint16_t named_len;
		unsigned k;

		for (k = 0U; k < sizeof(named) / sizeof(named[0]); k++) {
			zzapp_put_be32(req + ZZAPP_QUERY_REQ_MINOR,
				       named[k].client);
			CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_QUERY, req,
						     sizeof(req), reply,
						     &named_len, 1, 0U, 0U) ==
			      SDK_STATUS_OK);
			CHECK(zzapp_get_be32(reply + ZZAPP_QUERY_ABI_MINOR) ==
			      named[k].reported);
		}
	}
	CHECK(zzapp_get_be32(reply + ZZAPP_QUERY_QUEUE_DEPTH) == 64U);
	CHECK(zzapp_get_be32(reply + ZZAPP_QUERY_HOSTHEAP_FREE) == 0x100000U);
	CHECK(zzapp_get_be32(reply + ZZAPP_QUERY_HOSTHEAP_LARGEST) == 0x80000U);
	CHECK(zzapp_get_be32(reply + ZZAPP_QUERY_RECORDS_FREE) == before.free);
	CHECK((zzapp_get_be32(reply + ZZAPP_QUERY_CAPS) & ZZAPP_CAP_Z3) != 0U);
	CHECK((zzapp_get_be32(reply + ZZAPP_QUERY_CAPS) & ZZAPP_CAP_NET) != 0U);
	/* Code regions always; block stores only with the SD card's volume,
	 * which this build has none of. */
	CHECK((zzapp_get_be32(reply + ZZAPP_QUERY_CAPS) & ZZAPP_CAP_CODEGEN) != 0U);
	CHECK((zzapp_get_be32(reply + ZZAPP_QUERY_CAPS) & ZZAPP_CAP_BLOCK) == 0U);

	rec = claim(&c, &handle);
	CHECK(rec && zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_LIVE);
	CHECK(heap.live == 1U && heap.allocs == 1U);
	CHECK(word(&c, AAR_CB_HANDLE) == handle);
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_CLAIMED);
	CHECK(word(&c, AAR_CB_LEASE_PERIOD_MS) == 30000U);
	CHECK(rec->claim.state == ZZAPP_ST_CLAIMED);
	CHECK(set_core0.count == 1U);
	zzapp_rec_stats(&after);
	CHECK(after.free + 1U == before.free);

	/* LIST finds it from a cursor, by handle and index, and nothing after. */
	CHECK(mbox(ZZAPP_OP_LIST, 0U, 0U, 0U, reply, &len) == SDK_STATUS_OK);
	CHECK(len == ZZAPP_LIST_REPLY_BYTES);
	CHECK(zzapp_get_be32(reply + ZZAPP_LIST_HANDLE) == handle);
	CHECK(zzapp_get_be32(reply + ZZAPP_LIST_INDEX) == rec->hdr.pid);
	CHECK(zzapp_get_be32(reply + ZZAPP_LIST_STATE) == AAR_STATE_CLAIMED);
	CHECK(mbox(ZZAPP_OP_LIST, 0U, rec->hdr.pid + 1U, 0U, reply, &len) ==
	      SDK_STATUS_OK);
	CHECK(zzapp_get_be32(reply + ZZAPP_LIST_HANDLE) == 0U);

	/* RELEASE ends the claim: the pair, the record and the tables go back,
	 * the handle is stale, and the counts are what they were. */
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U && heap.allocs == heap.frees);
	CHECK(zzapp_rec_by_handle(handle) == NULL);
	CHECK(mbox(ZZAPP_OP_STOP, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	zzapp_rec_stats(&after);
	CHECK(after.free == before.free);
	CHECK(set_core0.count == 0U && set_svc.count == 0U);

	/* A refused claim changes nothing and answers the reason alone. */
	heap.fail_after = 0;
	CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_CLAIM, NULL, 0U, reply, &len, 1, 0U,
				     0U) == SDK_STATUS_NO_MEMORY);
	CHECK(len == ZZAPP_REFUSAL_REPLY_BYTES);
	CHECK(zzapp_get_be32(reply + ZZAPP_REFUSAL_REASON) == AAR_REASON_HOSTHEAP);
	zzapp_rec_stats(&after);
	CHECK(after.free == before.free);
	heap.fail_after = -1;

	/* Z2 is unsupported and QUERY says no caps. */
	CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_CLAIM, NULL, 0U, reply, &len, 0, 0U,
				     0U) == SDK_STATUS_UNSUPPORTED);
	CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_QUERY, NULL, 0U, reply, &len, 0, 0U,
				     0U) == SDK_STATUS_UNSUPPORTED);
	CHECK(zzapp_get_be32(reply + ZZAPP_QUERY_CAPS) == 0U);
}

static void test_bad_handles(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	uint8_t req[ZZAPP_MAILBOX_PAYLOAD_BYTES];
	uint8_t reply[48];
	uint16_t len;

	reset_all();
	rec = claim(&c, &handle);
	CHECK(mbox(ZZAPP_OP_STOP, 0U, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(mbox(ZZAPP_OP_STOP, handle + 0x10000U, 0U, 0U, NULL, NULL) ==
	      SDK_STATUS_BAD_HANDLE);
	CHECK(mbox(ZZAPP_OP_STOP, 0x00ff0000U | 3U, 0U, 0U, NULL, NULL) ==
	      SDK_STATUS_BAD_HANDLE);
	/* A payload that is not 48 bytes is no handle form at all. */
	memset(req, 0, sizeof(req));
	zzapp_put_be32(req + ZZAPP_SEL_HANDLE, handle);
	CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_STOP, req, 44U, reply, &len, 1, 1U, 0U) ==
	      SDK_STATUS_BAD_REQUEST);
	CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_STOP, NULL, 0U, reply, &len, 1, 1U, 0U) ==
	      SDK_STATUS_BAD_REQUEST);
	/* The retired window ops are gone. */
	CHECK(mbox(0x0c07U, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_UNSUPPORTED);
	CHECK(mbox(0x0c08U, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_UNSUPPORTED);
	CHECK(mbox(0x0c0cU, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_UNSUPPORTED);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_LIVE);
	CHECK(latch_calls == 0U);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_kick(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;

	reset_all();
	rec = claim(&c, &handle);
	CHECK(mbox(ZZAPP_OP_KICK, handle, 0x8U, 0U, NULL, NULL) == SDK_STATUS_BAD_REQUEST);
	CHECK(zzapp_xport_kick_take(rec) == 0U);
	CHECK(mbox(ZZAPP_OP_KICK, handle, ZZAPP_KICK_CQ_POSTED | ZZAPP_KICK_SQ_SPACE,
		   0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(set_svc.count == 1U && set_svc.pids[0] == rec->hdr.pid);
	/* The pass takes the bit, finds nothing to do, and drops the record. */
	zzapp_services_poll();
	CHECK(zzapp_xport_kick_take(rec) == 0U);
	CHECK(set_svc.count == 0U);
	CHECK(mbox(ZZAPP_OP_KICK, handle + 0x10000U, ZZAPP_KICK_CQ_POSTED, 0U, NULL,
		   NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* ---- Load, start, stop -------------------------------------------------------------------- */

static uint8_t chunk_seen[256];
static uint32_t chunk_off_seen, chunk_len_seen;
static int chunk_hook(uint32_t off, const void *src, uint32_t len)
{
	chunk_off_seen = off;
	chunk_len_seen = len;
	memcpy(chunk_seen, src, len < sizeof(chunk_seen) ? len : sizeof(chunk_seen));
	return AAR_OK;
}
static int end_calls;
static int end_hook(void)
{
	end_calls++;
	return AAR_OK;
}
static void begin_hook(void) { }

static void test_load_start(void)
{
	client_t c;
	zzapp_rec_t *rec;
	zzapp_xport_buf_t load;
	uint32_t handle;
	uint8_t reply[48];
	uint16_t len;
	uint32_t caps = ZZAPP_CLIENT_CLUT8 | ZZAPP_CLIENT_SCANOUT_ACK;
	uint8_t *area;
	uint32_t argc = 99U;
	uint32_t i;
	const char *argv0 = "Work:bin/prog";

	reset_all();
	service_test_loader_begin_hook = begin_hook;
	service_test_loader_chunk_hook = chunk_hook;
	service_test_loader_end_hook = end_hook;
	rec = claim(&c, &handle);
	aar_put_be32(c.cb + AAR_CB_PRIVATE_MIB, 4U);
	aar_put_be32(c.cb + AAR_CB_SHARED_MIB, 2U);

	/* The client capability word has no unknown bits. */
	CHECK(mbox(ZZAPP_OP_LOAD_BEGIN, handle, 0x80U, 0U, NULL, NULL) ==
	      SDK_STATUS_BAD_REQUEST);
	/* A limit that overflows 4095 MiB is refused before anything queues. */
	aar_put_be32(c.cb + AAR_CB_PRIVATE_MIB, 5000U);
	CHECK(mbox(ZZAPP_OP_LOAD_BEGIN, handle, caps, 0U, NULL, NULL) ==
	      SDK_STATUS_BAD_REQUEST);
	aar_put_be32(c.cb + AAR_CB_PRIVATE_MIB, 4U);

	CHECK(deferred(ZZAPP_OP_LOAD_BEGIN, handle, caps, 0U, reply, &len) ==
	      SDK_STATUS_OK);
	CHECK(len == ZZAPP_LOAD_BEGIN_REPLY_BYTES);
	CHECK(rec->claim.client_caps == caps);
	CHECK(rec->claim.memory_limit == 4U << 20);
	CHECK(rec->claim.host_visible_limit == 2U << 20);
	CHECK(rec->claim.state == ZZAPP_ST_LOADING);
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_LOADING);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_LOAD, &load) == 1);
	CHECK(zzapp_get_be32(reply + ZZAPP_LOAD_REPLY_TOKEN) == load.token);
	CHECK(zzapp_get_be32(reply + ZZAPP_LOAD_REPLY_SIZE) == ZZAPP_LOAD_BUFFER_BYTES);
	CHECK(zzapp_get_be32(reply + ZZAPP_LOAD_REPLY_CHUNK_MAX) == ZZAPP_CHUNK_MAX);
	CHECK(zzapp_get_be32(reply + ZZAPP_LOAD_REPLY_ARGV_OFF) == ZZAPP_LOAD_ARGV_OFF);
	CHECK(zzapp_xport_shared_used(rec) == 0x4000U + ZZAPP_LOAD_BUFFER_BYTES);

	/* A chunk is read from the load buffer the client filled. */
	area = map_token(load.token);
	for (i = 0U; i < 200U; i++)
		area[i] = (uint8_t)(i ^ 0x5a);
	CHECK(deferred(ZZAPP_OP_LOAD_CHUNK, handle, 0x1000U, 200U, NULL, NULL) ==
	      SDK_STATUS_OK);
	CHECK(chunk_off_seen == 0x1000U && chunk_len_seen == 200U);
	CHECK(memcmp(chunk_seen, area, 200U) == 0);
	CHECK(deferred(ZZAPP_OP_LOAD_CHUNK, handle, 0U, 0U, NULL, NULL) ==
	      SDK_STATUS_BAD_REQUEST);
	CHECK(deferred(ZZAPP_OP_LOAD_CHUNK, handle, 0U, ZZAPP_CHUNK_MAX + 1U, NULL,
		       NULL) == SDK_STATUS_BAD_REQUEST);
	CHECK(deferred(ZZAPP_OP_LOAD_END, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(end_calls == 1);

	/* START: argc in the request, argv in the load buffer; the name LIST
	 * shows is the last component of argv[0]. */
	memset(area + ZZAPP_LOAD_ARGV_OFF, 0, ZZAPP_LOAD_ARGV_BYTES);
	zzapp_put_be32(area + ZZAPP_LOAD_ARGV_OFF + ZZAPP_ARGV_ARGC_OFF, 1U);
	zzapp_put_be32(area + ZZAPP_LOAD_ARGV_OFF + ZZAPP_ARGV_OFFS_OFF,
		       ZZAPP_LOAD_ARGV_OFF + ZZAPP_ARGV_STR_OFF);
	strcpy((char *)area + ZZAPP_LOAD_ARGV_OFF + ZZAPP_ARGV_STR_OFF, argv0);
	CHECK(mbox(ZZAPP_OP_START, handle, 1U, 0U, NULL, NULL) == SDK_STATUS_QUEUED);
	zzapp_services_poll();
	CHECK(zzapp_services_take_start(&argc) == 1 && argc == 1U);
	CHECK(zzapp_services_take_start(&argc) == 0);
	CHECK(strcmp((const char *)runtime_of(rec)->name, "prog") == 0);
	CHECK(zzapp_services_start_entered(zzapp_services_generation() + 1U) == AAR_E_IO);
	rec->claim.state = ZZAPP_ST_STARTING;

	/* The generation is the handle's. */
	CHECK(zzapp_services_generation() == aar_handle_generation(handle));
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_start_running(void)
{
	client_t c;
	zzapp_rec_t *rec;
	zzapp_xport_buf_t load;
	uint32_t handle;
	uint32_t argc = 0U;
	uint16_t id, op, st, len;
	uint32_t rid, cookie;

	reset_all();
	service_test_loader_begin_hook = begin_hook;
	service_test_loader_end_hook = end_hook;
	rec = claim(&c, &handle);
	CHECK(deferred(ZZAPP_OP_LOAD_BEGIN, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(deferred(ZZAPP_OP_LOAD_END, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_LOAD, &load) == 1);
	CHECK(mbox(ZZAPP_OP_START, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_QUEUED);
	zzapp_services_poll();
	CHECK(zzapp_services_take_start(&argc) == 1 && argc == 0U);
	/* The reply goes out only once the app is entered. */
	CHECK(zzapp_mailbox_harvest(&rid, &cookie, &op, &st, NULL, &len) == 0);
	CHECK(zzapp_services_start_entered(zzapp_services_generation()) == AAR_OK);
	CHECK(rec->claim.state == ZZAPP_ST_RUNNING);
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_RUNNING);
	CHECK(zzapp_mailbox_harvest(&rid, &cookie, &op, &st, NULL, &len) == 1);
	CHECK(op == ZZAPP_OP_START && st == SDK_STATUS_OK);
	zzapp_mailbox_harvest_ack();
	(void)id;
	/* STOP of a running app latches the stop and changes nothing else. */
	CHECK(mbox(ZZAPP_OP_STOP, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(latch_calls == 1U && rec->host.stop_requested == 1U);
	CHECK(zzapp_services_stop_requested() == 1);
	/* The control block word the client writes is a stop too. */
	rec->host.stop_requested = 0U;
	CHECK(zzapp_services_stop_requested() == 0);
	aar_put_be32(c.cb + AAR_CB_STOP_REQUEST, 1U);
	CHECK(zzapp_services_stop_requested() == 1);
	/* The app ends: IDLE with the end reason in the control block, the shell,
	 * its queues and buffers held for the client. */
	zzapp_services_set_exit(-7);
	zzapp_services_set_terminal(ZZAPP_END_EXIT);
	zzapp_services_on_app_end();
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_STOPPING);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_LOAD, NULL) == 0);
	CHECK(zzapp_rec_retire(rec->hdr.pid) == 0);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_RECLAIMED);
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_IDLE);
	CHECK(word(&c, AAR_CB_END_REASON) == ZZAPP_END_EXIT);
	CHECK((int32_t)word(&c, AAR_CB_EXIT_CODE) == -7);
	CHECK(heap.live == 1U);
	CHECK(zzapp_rec_by_handle(handle) == rec);
	/* The client reads the status and releases. */
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U);
}

static void test_load_refused(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	uint8_t reply[48];
	uint16_t len;

	reset_all();
	service_test_loader_begin_hook = begin_hook;
	rec = claim(&c, &handle);
	/* The load buffer cannot be had: LOAD_BEGIN is refused with the reason
	 * and the claim stays CLAIMED, holding only its pair, for the client to
	 * load again or release. */
	heap.fail_after = 0;
	CHECK(deferred(ZZAPP_OP_LOAD_BEGIN, handle, 0U, 0U, reply, &len) ==
	      SDK_STATUS_NO_MEMORY);
	CHECK(len == ZZAPP_REFUSAL_CODE_REPLY_BYTES);
	CHECK(zzapp_get_be32(reply + ZZAPP_REFUSAL_REASON) == AAR_REASON_MEMORY);
	CHECK(zzapp_get_be32(reply + ZZAPP_REFUSAL_CODE) == (uint32_t)-AAR_E_NOMEM);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_LIVE);
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_CLAIMED);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_LOAD, NULL) == 0);
	CHECK(heap.live == 1U);
	heap.fail_after = -1;
	/* A claim that never loaded releases at once (a reload on the same claim
	 * is covered by admission_test). */
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U);
}

/* RELEASE of a claim that is running: the stop is latched, core 1's retire
 * frees it, and a second RELEASE is stale. */
static void test_release_running(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	uint32_t pid;

	reset_all();
	service_test_loader_begin_hook = begin_hook;
	rec = claim(&c, &handle);
	pid = rec->hdr.pid;
	rec->claim.state = ZZAPP_ST_RUNNING;
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(latch_calls == 1U);
	CHECK(zzapp_xport_flag_test(rec, ZZAPP_XPORT_F_RELEASE_REQUESTED));
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_LIVE);
	CHECK(heap.live == 1U);
	/* The host stops the app and retires: the shell goes with it. */
	zzapp_services_set_terminal(ZZAPP_END_FORCED);
	zzapp_services_on_app_end();
	CHECK(zzapp_rec_retire(pid) == 1);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U);
}

/* ---- Files ------------------------------------------------------------------------------------ */

static void test_files(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	zzapp_xport_buf_t data;
	uint8_t buf[300];
	uint32_t n, i;
	int fd, list;
	aar_stat st;
	aar_dirent de;
	int64_t pos;
	uint8_t *big;
	uint32_t before;

	reset_all();
	rec = claim(&c, &handle);

	/* Open: the flags are checked in the firmware, the path goes to the
	 * scratch area, the fd is the one the request names. */
	cl.file_size = 1000U;
	CHECK(zzapp_svc_file_open("Work:a.txt", AAR_FILE_WRITE | AAR_FILE_EXCL) ==
	      AAR_E_INVAL);
	CHECK(zzapp_svc_file_open("", AAR_FILE_READ) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_FILE_OPEN] == 0U);
	fd = zzapp_svc_file_open("Work:a.txt", AAR_FILE_READ);
	CHECK(fd == ZZAPP_FD_BASE);
	CHECK(strcmp(cl.path, "Work:a.txt") == 0);
	CHECK(cl.last[AAR_OP_FILE_OPEN].arg[AAR_A_FILE_OPEN_FD] == (uint32_t)fd);
	CHECK(cl.last[AAR_OP_FILE_OPEN].arg[AAR_A_FILE_OPEN_FLAGS] == AAR_FILE_READ);
	CHECK(zzapp_xport_shared_used(rec) == 0x4000U + ZZAPP_XPORT_SERVICE_BYTES);
	CHECK(word(&c, AAR_CB_SHARED_USED_LO) == zzapp_xport_shared_used(rec));

	/* Read: through the data block, one request per chunk. */
	CHECK(zzapp_svc_file_read(fd, buf, 100U, &n) == AAR_OK && n == 100U);
	for (i = 0U; i < 100U; i++)
		CHECK(buf[i] == (uint8_t)(i * 7U + 3U));
	CHECK(cl.nreq[AAR_OP_FILE_READ] == 1U);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_DATA, &data) == 1);
	CHECK(data.bytes == 0x2000U);
	/* A short read ends the call; the next read is at the end of the file. */
	CHECK(zzapp_svc_file_read(fd, buf, 300U, &n) == AAR_OK && n == 300U);
	cl.file_size = 450U;
	CHECK(zzapp_svc_file_read(fd, buf, 300U, &n) == AAR_OK && n == 50U);
	CHECK(zzapp_svc_file_read(fd, buf, 300U, &n) == AAR_OK && n == 0U);

	/* A big read starts with a 256 KiB chunk; the client answered it at
	 * once, so the next chunk is twice as large and takes the rest. The
	 * block grown past 256 KiB goes back when the call ends. */
	before = cl.nreq[AAR_OP_FILE_READ];
	cl.file_size = 600000U;
	cl.file_pos = 0U;
	big = malloc(600000U);
	CHECK(zzapp_svc_file_read(fd, big, 600000U, &n) == AAR_OK && n == 600000U);
	CHECK(cl.nreq[AAR_OP_FILE_READ] - before == 2U);
	for (i = 0U; i < 600000U; i += 4099U)
		CHECK(big[i] == (uint8_t)(i * 7U + 3U));
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_DATA, &data) == 0);
	free(big);

	/* An id remembers how it was opened (spec 7.1): a write through an id
	 * opened without WRITE and a read through one opened without READ are
	 * AAR_E_BADF, and nothing reaches the client. */
	{
		uint32_t reads = cl.nreq[AAR_OP_FILE_READ];
		uint32_t writes = cl.nreq[AAR_OP_FILE_WRITE];
		int wfd, rwfd;

		CHECK(fd == ZZAPP_FD_BASE);
		n = 77U;
		CHECK(zzapp_svc_file_write(fd, buf, 16U, &n) == AAR_E_BADF && n == 0U);
		CHECK(zzapp_svc_file_write(fd, buf, 0U, &n) == AAR_E_BADF);
		wfd = zzapp_svc_file_open("Work:w.txt", AAR_FILE_WRITE | AAR_FILE_CREATE);
		CHECK(wfd == ZZAPP_FD_BASE + 1);
		n = 77U;
		CHECK(zzapp_svc_file_read(wfd, buf, 16U, &n) == AAR_E_BADF && n == 0U);
		CHECK(zzapp_svc_file_read(wfd, buf, 0U, &n) == AAR_E_BADF);
		CHECK(cl.nreq[AAR_OP_FILE_READ] == reads);
		CHECK(cl.nreq[AAR_OP_FILE_WRITE] == writes);
		CHECK(zzapp_svc_file_write(wfd, buf, 16U, &n) == AAR_OK && n == 16U);
		CHECK(cl.nreq[AAR_OP_FILE_WRITE] == writes + 1U);
		CHECK(zzapp_svc_file_close(wfd) == AAR_OK);
		/* The flags belong to the open, not to the number: the same id
		 * reopened read-only refuses writes. */
		wfd = zzapp_svc_file_open("Work:w.txt", AAR_FILE_READ);
		CHECK(wfd == ZZAPP_FD_BASE + 1);
		CHECK(zzapp_svc_file_write(wfd, buf, 16U, &n) == AAR_E_BADF);
		CHECK(zzapp_svc_file_read(wfd, buf, 16U, &n) == AAR_OK);
		CHECK(zzapp_svc_file_close(wfd) == AAR_OK);
		rwfd = zzapp_svc_file_open("Work:rw.txt", AAR_FILE_READ | AAR_FILE_WRITE);
		CHECK(rwfd == ZZAPP_FD_BASE + 1);
		CHECK(zzapp_svc_file_read(rwfd, buf, 16U, &n) == AAR_OK);
		CHECK(zzapp_svc_file_write(rwfd, buf, 16U, &n) == AAR_OK && n == 16U);
		CHECK(zzapp_svc_file_close(rwfd) == AAR_OK);
		cl.written_len = 0U;
	}

	/* Write, seek, stat, close. */
	for (i = 0U; i < sizeof(buf); i++)
		buf[i] = (uint8_t)(i * 3U);
	{
		int wfd = zzapp_svc_file_open("Work:w.txt", AAR_FILE_WRITE);

		CHECK(zzapp_svc_file_write(wfd, buf, sizeof(buf), &n) == AAR_OK && n == sizeof(buf));
		CHECK(cl.written_len == sizeof(buf) && memcmp(cl.written, buf, sizeof(buf)) == 0);
		CHECK(zzapp_svc_file_close(wfd) == AAR_OK);
	}
	CHECK(zzapp_svc_file_seek(fd, 0x100000010LL, AAR_SEEK_SET, &pos) == AAR_OK);
	CHECK(pos == 0x100000011LL);
	CHECK(cl.last[AAR_OP_FILE_SEEK].arg[AAR_A_FILE_WHENCE] == (uint32_t)AAR_SEEK_SET);
	CHECK(zzapp_svc_file_seek(fd, 0, 9, &pos) == AAR_E_INVAL);
	cl.file_size = 4242U;
	CHECK(zzapp_svc_file_stat("Work:b", &st) == AAR_OK);
	CHECK(st.size == 4242U && st.mtime == 1234 && st.mode == AAR_MODE_FILE);
	CHECK(zzapp_svc_file_close(fd) == AAR_OK);
	CHECK(zzapp_svc_file_close(fd) == AAR_E_BADF);
	CHECK(zzapp_svc_file_read(fd, buf, 4U, &n) == AAR_E_BADF);

	/* An error result of the client comes back as it is. */
	cl.result = AAR_E_NOENT;
	CHECK(zzapp_svc_file_open("Work:nope", AAR_FILE_READ) == AAR_E_NOENT);
	CHECK(zzapp_svc_file_stat("Work:nope", &st) == AAR_E_NOENT);
	cl.result = AAR_OK;
	/* ...and its fd is free again. */
	CHECK(zzapp_svc_file_open("Work:a.txt", AAR_FILE_READ) == ZZAPP_FD_BASE);
	CHECK(zzapp_svc_file_close(ZZAPP_FD_BASE) == AAR_OK);

	/* Lists. */
	strcpy(cl.names[0], "one");
	strcpy(cl.names[1], "two");
	strcpy(cl.names[2], "three");
	list = zzapp_svc_file_list_open("Work:dir");
	CHECK(list >= ZZAPP_FD_BASE);
	CHECK(zzapp_svc_file_list_next(list, &de) == AAR_OK && strcmp(de.name, "one") == 0);
	CHECK(de.mode == AAR_MODE_FILE);
	CHECK(zzapp_svc_file_list_next(list, &de) == AAR_OK && strcmp(de.name, "two") == 0);
	CHECK(zzapp_svc_file_list_next(list, &de) == AAR_OK && strcmp(de.name, "three") == 0);
	CHECK(zzapp_svc_file_list_next(list, &de) == AAR_E_NOENT);
	CHECK(zzapp_svc_file_list_close(list) == AAR_OK);
	CHECK(zzapp_svc_file_list_next(list, &de) == AAR_E_BADF);

	CHECK(set_svc.count == 1U);	/* parked waits registered it */
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void requester_delayed_yield(void)
{
	if (cl.yields++ == 0U) {
		fake_now += 31000000U;
		zzapp_services_poll();
		CHECK(service_test_wake_count == 0U);
	} else {
		client_service(cur_client);
	}
}

static void requester_stop_yield(void)
{
	cl.yields++;
	client_service(cur_client);
	aar_put_be32(cur_client->cb + AAR_CB_STOP_REQUEST, 1U);
	zzapp_services_poll();
	CHECK(service_test_wake_count == 1U && cur_rec->thread.wake_reason == ZZAPP_WAKE_READY);
}

static void test_file_requester(void)
{
	static const char picked[] = "Work:chosen.txt";
	static const char input[] = "Open work\0Work:old.txt";
	static const struct {
		int32_t result;
		uint32_t len;
		const char *bytes;
		uint32_t bytes_len;
		int expected;
	} replies[] = {
		{ 0, 4U, "bad!", 4U, 0 },
		{ AAR_E_NOSYS, 0U, NULL, 0U, AAR_E_NOSYS },
		{ AAR_E_ACCES, 0U, NULL, 0U, AAR_E_ACCES },
		{ AAR_E_NOSPC, 0U, NULL, 0U, AAR_E_NOSPC },
		{ 2, 3U, "abc", 4U, AAR_E_IO },
		{ 1, 0U, "", 1U, AAR_E_IO },
		{ 1, 4U, NULL, 0U, AAR_E_IO },
		{ 1, UINT32_MAX, NULL, 0U, AAR_E_IO },
		{ 1, 3U, "abcd", 4U, AAR_E_IO },
		{ 1, 3U, "a\0c", 4U, AAR_E_IO },
	};
	client_t c;
	zzapp_rec_t *rec;
	const aar_request *r = &cl.last[AAR_OP_FILE_REQUEST];
	const volatile uint8_t *slot;
	char path[300], before[sizeof(path)], title[256], initial[256], long_input[257];
	uint32_t handle, i;

	reset_all();
	rec = claim(&c, &handle);
	memset(before, '?', sizeof(before));
	memcpy(path, before, sizeof(path));
	memset(long_input, 'x', sizeof(long_input) - 1U);
	long_input[sizeof(long_input) - 1U] = '\0';
	CHECK(zzapp_svc_file_request(4U, NULL, NULL, path, sizeof(path)) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_request(0U, long_input, NULL, path, sizeof(path)) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_request(0U, NULL, long_input, path, sizeof(path)) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_request(0U, NULL, NULL, NULL, sizeof(path)) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_request(0U, NULL, NULL, path, 0U) == AAR_E_INVAL);
	CHECK(aar_queue_peek(&c.sq, NULL, &slot) == 0);

	cl.result = 1;
	cl.picked_path = picked;
	cl.picked_bytes = sizeof(picked);
	cl.picked_len = sizeof(picked) - 1U;
	zzapp_services_test_set_yield(requester_delayed_yield);
	CHECK(zzapp_svc_file_request(0U, "Open work", "Work:old.txt", path, sizeof(path)) == 1);
	CHECK(cl.yields == 2U && fake_now > 31000000U);
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	CHECK(memcmp(path, picked, sizeof(picked)) == 0 && path[sizeof(picked)] == '?');
	CHECK(r->arg[AAR_A_FILE_REQUEST_FLAGS] == 0U);
	CHECK(r->arg[AAR_A_FILE_REQUEST_IN_BYTES] == sizeof(input));
	CHECK(r->arg[AAR_A_FILE_REQUEST_CAP] == 256U && r->buf_len == 256U);
	CHECK(memcmp(cl.requester_input, input, sizeof(input)) == 0);

	zzapp_services_test_set_yield(client_yield);
	memset(title, 't', sizeof(title) - 1U);
	memset(initial, 'i', sizeof(initial) - 1U);
	title[255] = initial[255] = '\0';
	CHECK(zzapp_svc_file_request(AAR_FILE_REQUEST_SAVE, title, initial, path, sizeof(picked)) == 1);
	CHECK(r->arg[AAR_A_FILE_REQUEST_FLAGS] == AAR_FILE_REQUEST_SAVE);
	CHECK(r->arg[AAR_A_FILE_REQUEST_IN_BYTES] == 512U && r->buf_len == 512U);
	CHECK(r->arg[AAR_A_FILE_REQUEST_CAP] == sizeof(picked));
	CHECK(memcmp(cl.requester_input, title, sizeof(title)) == 0);
	CHECK(memcmp(cl.requester_input + sizeof(title), initial, sizeof(initial)) == 0);

	memcpy(path, before, sizeof(path));
	for (i = 0U; i < sizeof(replies) / sizeof(replies[0]); i++) {
		cl.result = replies[i].result;
		cl.picked_path = replies[i].bytes;
		cl.picked_bytes = replies[i].bytes_len;
		cl.picked_len = replies[i].len;
		CHECK(zzapp_svc_file_request(0U, NULL, "", path, 4U) == replies[i].expected);
		CHECK(memcmp(path, before, sizeof(path)) == 0);
	}
	CHECK(r->arg[AAR_A_FILE_REQUEST_IN_BYTES] == 2U && r->buf_len == 4U);
	CHECK(cl.requester_input[0] == 0U && cl.requester_input[1] == 0U);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_file_requester_multi(void)
{
	static const uint32_t sizes[] = {257U, 1024U, 1025U, 16384U};
	static const struct {
		int32_t result;
		uint32_t len;
		const char *bytes;
		uint32_t bytes_len;
		int expected;
	} replies[] = {
		{ 0, 4U, "a\0b\0", 5U, 0 },
		{ AAR_E_NOSYS, 0U, NULL, 0U, AAR_E_NOSYS },
		{ AAR_E_NOSPC, 4U, "a\0b\0", 5U, AAR_E_NOSPC },
		{ 2, 4U, "a\0b\0", 5U, AAR_E_IO },
		{ 1, 0U, "", 1U, AAR_E_IO },
		{ 1, 1U, "\0", 2U, AAR_E_IO },
		{ 1, 4U, "a\0\0x", 5U, AAR_E_IO },
		{ 1, 4U, "a\0b\0x", 5U, AAR_E_IO },
		{ 1, 4U, "a\0bc", 5U, AAR_E_IO },
		{ 1, UINT32_MAX, NULL, 0U, AAR_E_IO },
	};
	const uint32_t multi = AAR_FILE_REQUEST_MULTI;
	const aar_request *r = &cl.last[AAR_OP_FILE_REQUEST];
	const volatile uint8_t *slot;
	char selection[AAR_FILE_REQUEST_MULTI_MAX];
	char path[AAR_FILE_REQUEST_MULTI_MAX + 1U], unchanged[300];
	client_t c;
	uint32_t handle, i;

	reset_all();
	claim(&c, &handle);
	memset(unchanged, '?', sizeof(unchanged));
	memset(path, '?', sizeof(path));
	CHECK(zzapp_svc_file_request(multi | AAR_FILE_REQUEST_SAVE, NULL, NULL,
				     path, sizeof(path)) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_request(multi, NULL, NULL, path, 0U) == AAR_E_INVAL);
	CHECK(memcmp(path, unchanged, sizeof(unchanged)) == 0);
	CHECK(aar_queue_peek(&c.sq, NULL, &slot) == 0);

	/* Fill with records of up to 255 bytes and a final empty record. */
	cl.result = 1;
	cl.picked_path = selection;
	for (i = 0U; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		uint32_t bytes = sizes[i];
		uint32_t cap = bytes == sizeof(selection) ? sizeof(path) : bytes;
		uint32_t off = 0U;

		while (off < bytes - 1U) {
			uint32_t record = bytes - 1U - off;

			if (record > 256U)
				record = 256U;
			memset(selection + off, 'A' + off / 256U % 26U, record - 1U);
			off += record;
			selection[off - 1U] = '\0';
		}
		selection[bytes - 1U] = '\0';
		cl.picked_bytes = bytes;
		cl.picked_len = bytes - 1U;
		path[bytes] = '?';
		CHECK(zzapp_svc_file_request(multi, NULL, NULL, path, cap) == 1);
		CHECK(memcmp(path, selection, bytes) == 0 && path[bytes] == '?');
		CHECK(r->arg[AAR_A_FILE_REQUEST_FLAGS] == multi);
		CHECK(r->arg[AAR_A_FILE_REQUEST_CAP] == bytes && r->buf_len == bytes);
	}

	memcpy(path, unchanged, sizeof(unchanged));
	for (i = 0U; i < sizeof(replies) / sizeof(replies[0]); i++) {
		cl.result = replies[i].result;
		cl.picked_path = replies[i].bytes;
		cl.picked_bytes = replies[i].bytes_len;
		cl.picked_len = replies[i].len;
		CHECK(zzapp_svc_file_request(multi, NULL, NULL, path,
					     sizeof(unchanged)) == replies[i].expected);
		CHECK(memcmp(path, unchanged, sizeof(unchanged)) == 0);
	}

	cl.result = 1;
	cl.picked_path = selection;
	cl.picked_len = 257U;
	cl.picked_bytes = cl.picked_len + 1U;
	memset(selection, 'x', 256U);
	selection[256] = selection[257] = '\0';
	CHECK(zzapp_svc_file_request(multi, NULL, NULL, path,
				     sizeof(unchanged)) == AAR_E_IO);
	CHECK(memcmp(path, unchanged, sizeof(unchanged)) == 0);

	/* A short write leaves the old input where the client claims a sentinel. */
	cl.picked_path = "a\0";
	cl.picked_bytes = 2U;
	cl.picked_len = 2U;
	CHECK(zzapp_svc_file_request(multi, "Open", NULL, path,
				     sizeof(unchanged)) == AAR_E_IO);
	CHECK(memcmp(path, unchanged, sizeof(unchanged)) == 0);

	/* The input makes buf_len longer than the output window. */
	cl.picked_bytes = 3U;
	CHECK(zzapp_svc_file_request(multi, "Open", NULL, path, 2U) == AAR_E_IO);
	CHECK(r->arg[AAR_A_FILE_REQUEST_CAP] == 2U && r->buf_len == 6U);
	CHECK(memcmp(path, unchanged, sizeof(unchanged)) == 0);
	CHECK(zzapp_svc_file_request(multi, "Open", NULL, path, 3U) == 1);
	CHECK(memcmp(path, "a\0", 3U) == 0 && path[3] == '?');
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_file_requester_stop(uint32_t flags, uint32_t capacity)
{
	client_t c, other;
	zzapp_rec_t *rec, *other_rec;
	aar_completion late = { 0 };
	const volatile uint8_t *slot;
	aar_stat st;
	uint32_t handle, other_handle;
	uint32_t names = capacity > ZZAPP_XPORT_SCRATCH_BYTES ? ZZAPP_XPORT_NAMES_DATA :
			 ZZAPP_XPORT_NAMES_AREA(ZZAPP_XPORT_AREA_SCRATCH);
	char path[ZZAPP_XPORT_SCRATCH_BYTES + 1U] = "unchanged";

	reset_all();
	other_rec = claim(&other, &other_handle);
	rec = claim(&c, &handle);
	cl.ignore = 1;
	zzapp_services_test_set_yield(requester_stop_yield);
	CHECK(zzapp_svc_file_request(flags, NULL, NULL, path, capacity) == AAR_E_IO);
	CHECK(cl.yields == 1U && zzapp_services_stop_requested());
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	CHECK(strcmp(path, "unchanged") == 0);
	CHECK(zzapp_xport_buffer_held(rec, names));
	CHECK(cl.nreq[AAR_OP_FILE_REQUEST] == 1U);
	CHECK(zzapp_svc_file_request(flags, NULL, NULL, path, capacity) == AAR_E_IO);
	CHECK(aar_queue_peek(&c.sq, NULL, &slot) == 0);

	/* Neither the stop nor the occupied buffer prevents another app's I/O. */
	zzapp_services_select_pid(other_rec->hdr.pid);
	cur_client = &other;
	cur_rec = other_rec;
	cl.ignore = 0;
	zzapp_services_test_set_yield(client_yield);
	CHECK(!zzapp_services_stop_requested());
	CHECK(zzapp_svc_file_stat("Work:other.txt", &st) == AAR_OK);
	CHECK(strcmp(cl.path, "Work:other.txt") == 0);
	CHECK(mbox(ZZAPP_OP_RELEASE, other_handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);

	/* The abandoned request still owns its buffer until the exact completion. */
	late.id = cl.last[AAR_OP_FILE_REQUEST].id;
	late.op = AAR_OP_FILE_REQUEST;
	late.result = 1;
	client_post(&c, &late);
	CHECK(zzapp_xport_pump(rec) >= 0);
	CHECK(!zzapp_xport_buffer_held(rec, names));
	CHECK(strcmp(path, "unchanged") == 0);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_message_requester(void)
{
	static const char input[] = "Title\0Text: 100% \xc3\xa9\0First|100% done";
	static const char default_input[] = "\0Message\0OK";
	static const char *const invalid_buttons[] = {
		NULL, "", "|A", "A|", "A||B", "A|B|C|D|E|F|G|H|I"
	};
	static const struct {
		int result;
		uint32_t choice;
		int expected;
	} replies[] = {
		{ AAR_E_NOSYS, 1U, AAR_E_NOSYS },
		{ AAR_E_IO, 1U, AAR_E_IO },
		{ 1, 1U, AAR_E_IO },
		{ AAR_OK, 0U, AAR_E_IO },
		{ AAR_OK, 2U, AAR_E_IO },
		{ AAR_OK, UINT32_MAX, AAR_E_IO },
	};
	char title[AAR_REQUESTER_TITLE_MAX + 2U];
	char text[AAR_REQUESTER_TEXT_MAX + 2U];
	char buttons[AAR_REQUESTER_BUTTONS_MAX + 2U];
	const aar_request *r = &cl.last[AAR_OP_REQUESTER];
	const volatile uint8_t *slot;
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, i, choice = 99U;

	reset_all();
	rec = claim(&c, &handle);
	memset(title, 't', sizeof(title) - 1U);
	memset(text, 'm', sizeof(text) - 1U);
	memset(buttons, 'b', sizeof(buttons) - 1U);
	title[sizeof(title) - 1U] = text[sizeof(text) - 1U] =
		buttons[sizeof(buttons) - 1U] = '\0';
	CHECK(zzapp_svc_requester(title, "Message", "OK", &choice) == AAR_E_INVAL);
	CHECK(zzapp_svc_requester(NULL, text, "OK", &choice) == AAR_E_INVAL);
	CHECK(zzapp_svc_requester(NULL, "Message", buttons, &choice) == AAR_E_INVAL);
	CHECK(zzapp_svc_requester(NULL, NULL, "OK", &choice) == AAR_E_INVAL);
	CHECK(zzapp_svc_requester(NULL, "", "OK", &choice) == AAR_E_INVAL);
	CHECK(zzapp_svc_requester(NULL, "Message", "OK", NULL) == AAR_E_INVAL);
	for (i = 0U; i < sizeof(invalid_buttons) / sizeof(invalid_buttons[0]); i++)
		CHECK(zzapp_svc_requester(NULL, "Message", invalid_buttons[i], &choice) == AAR_E_INVAL);
	CHECK(choice == 99U && aar_queue_peek(&c.sq, NULL, &slot) == 0);

	cl.picked_choice = 2U;
	zzapp_services_test_set_yield(requester_delayed_yield);
	CHECK(zzapp_svc_requester("Title", "Text: 100% \xc3\xa9", "First|100% done", &choice) == AAR_OK);
	CHECK(choice == 2U && cl.yields == 2U && fake_now > 31000000U);
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	CHECK(r->flags == 0U && r->buf_len == sizeof(input));
	for (i = 0U; i < AAR_ENTRY_ARGS; i++)
		CHECK(r->arg[i] == 0U);
	CHECK(memcmp(cl.requester_input, input, sizeof(input)) == 0);

	title[AAR_REQUESTER_TITLE_MAX] = text[AAR_REQUESTER_TEXT_MAX] =
		buttons[AAR_REQUESTER_BUTTONS_MAX] = '\0';
	memcpy(buttons, "A|B|C|D|E|F|G|", 14U);
	cl.picked_choice = AAR_REQUESTER_MAX_CHOICES;
	zzapp_services_test_set_yield(client_yield);
	CHECK(zzapp_svc_requester(title, text, buttons, &choice) == AAR_OK);
	CHECK(choice == AAR_REQUESTER_MAX_CHOICES);
	CHECK(r->buf_len == sizeof(title) + sizeof(text) + sizeof(buttons) - 3U);
	CHECK(memcmp(cl.requester_input, title, sizeof(title) - 1U) == 0);
	CHECK(memcmp(cl.requester_input + sizeof(title) - 1U, text, sizeof(text) - 1U) == 0);
	CHECK(memcmp(cl.requester_input + sizeof(title) + sizeof(text) - 2U,
	             buttons, sizeof(buttons) - 1U) == 0);

	cl.picked_choice = 1U;
	CHECK(zzapp_svc_requester(NULL, "Message", "OK", &choice) == AAR_OK);
	CHECK(choice == 1U && r->buf_len == sizeof(default_input));
	CHECK(memcmp(cl.requester_input, default_input, sizeof(default_input)) == 0);
	choice = 99U;
	for (i = 0U; i < sizeof(replies) / sizeof(replies[0]); i++) {
		cl.result = replies[i].result;
		cl.picked_choice = replies[i].choice;
		CHECK(zzapp_svc_requester("", "Message", "OK", &choice) == replies[i].expected);
		CHECK(choice == 99U);
	}
	CHECK(r->buf_len == sizeof(default_input));
	CHECK(memcmp(cl.requester_input, default_input, sizeof(default_input)) == 0);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_message_requester_stop(void)
{
	client_t c;
	zzapp_rec_t *rec;
	aar_completion late = { 0 };
	uint32_t handle, choice = 99U;

	reset_all();
	rec = claim(&c, &handle);
	cl.ignore = 1;
	zzapp_services_test_set_yield(requester_stop_yield);
	CHECK(zzapp_svc_requester(NULL, "Message", "OK", &choice) == AAR_E_IO);
	CHECK(choice == 99U && cl.yields == 1U && zzapp_services_stop_requested());
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	CHECK(zzapp_xport_buffer_held(rec, ZZAPP_XPORT_NAMES_AREA(ZZAPP_XPORT_AREA_SCRATCH)));
	CHECK(zzapp_svc_requester(NULL, "Message", "OK", &choice) == AAR_E_IO);
	CHECK(cl.nreq[AAR_OP_REQUESTER] == 1U);

	late.id = cl.last[AAR_OP_REQUESTER].id;
	late.op = AAR_OP_REQUESTER;
	late.out[AAR_R_REQUESTER_CHOICE] = 1U;
	client_post(&c, &late);
	CHECK(zzapp_xport_pump(rec) >= 0);
	CHECK(!zzapp_xport_buffer_held(rec, ZZAPP_XPORT_NAMES_AREA(ZZAPP_XPORT_AREA_SCRATCH)));
	CHECK(choice == 99U);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static int take_file_request(client_t *c, aar_request *r)
{
	const volatile uint8_t *slot;

	if (aar_queue_peek(&c->sq, NULL, &slot) != 1)
		return 0;
	aar_entry_get_request(slot, r);
	aar_queue_pop(&c->sq, NULL);
	return 1;
}

static void test_async_file_tickets(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, ticket = 0, other = 99U, n = 123U;
	int32_t status = 44;
	aar_request req;
	uint8_t buf[8] = {0};
	uint8_t *big;
	char selection[ZZAPP_XPORT_SCRATCH_BYTES + 1U] = "unchanged";
	int fd, write_fd;
	unsigned yields;

	reset_all();
	rec = claim(&c, &handle);
	cl.file_size = 5;
	fd = zzapp_svc_file_open("Work:a", AAR_FILE_READ | AAR_FILE_WRITE);
	write_fd = zzapp_svc_file_open("Work:b", AAR_FILE_WRITE);
	yields = cl.yields;
	CHECK(zzapp_svc_file_read_async(write_fd, buf, 1U, &ticket) == AAR_E_BADF);
	CHECK(zzapp_svc_file_read_async(fd, buf, sizeof buf, &ticket) == AAR_OK && ticket);
	CHECK(cl.yields == yields);
	CHECK(take_file_request(&c, &req));
	CHECK(req.op == AAR_OP_FILE_READ && req.flags == AAR_FILEF_ASYNC);
	CHECK(zzapp_svc_file_collect(ticket, &status, &n) == AAR_E_BUSY &&
	      status == 44 && n == 123U);
	CHECK(zzapp_svc_file_collect(ticket + 1U, &status, &n) == AAR_E_STALE);
	CHECK(zzapp_svc_file_write_async(write_fd, buf, 1U, &other) == AAR_E_BUSY && other == 99U);
	CHECK(zzapp_svc_file_close(fd) == AAR_E_BUSY);
	CHECK(zzapp_svc_file_seek(fd, 0, AAR_SEEK_SET, NULL) == AAR_E_BUSY);
	CHECK(zzapp_svc_file_truncate(fd, 0U) == AAR_E_BUSY);
	CHECK(zzapp_svc_file_write(write_fd, "x", 1U, &other) == AAR_E_BUSY);
	/* An unrelated blocking path request makes progress with the read held. */
	{
		aar_stat st;

		CHECK(zzapp_svc_file_stat("Work:b", &st) == AAR_OK);
	}
	CHECK(zzapp_svc_file_request(AAR_FILE_REQUEST_MULTI, NULL, NULL, selection,
				     sizeof(selection)) == AAR_E_BUSY);
	client_handle(&c, &req);
	zzapp_services_poll();
	/* The requester must also leave a completed, uncollected read alone. */
	CHECK(zzapp_svc_file_request(AAR_FILE_REQUEST_MULTI, NULL, NULL, selection,
				     sizeof(selection)) == AAR_E_BUSY);
	CHECK(strcmp(selection, "unchanged") == 0);
	CHECK(zzapp_svc_file_write_async(write_fd, buf, 1U, &other) == AAR_E_BUSY);
	CHECK(zzapp_svc_file_collect(ticket, &status, &n) == AAR_OK && status == AAR_OK && n == 5U);
	CHECK(buf[0] == 3U && buf[4] == 31U && buf[5] == 0U);
	CHECK(zzapp_svc_file_collect(ticket, &status, &n) == AAR_E_STALE);

	/* First write chunk completes; only collecting it posts the next chunk.
	 * An error with a nonzero confirmed count preserves both chunks' counts. */
	big = malloc(ZZAPP_XPORT_DATA_MAX + 3U);
	CHECK(big != NULL);
	if (big) {
		memset(big, 0x5a, ZZAPP_XPORT_DATA_MAX + 3U);
		big[ZZAPP_XPORT_DATA_MAX] = 'e';
		CHECK(zzapp_svc_file_write_async(write_fd, big, ZZAPP_XPORT_DATA_MAX + 3U, &other) == AAR_OK);
		CHECK(other != ticket && take_file_request(&c, &req));
		CHECK(req.op == AAR_OP_FILE_WRITE && req.flags == AAR_FILEF_ASYNC &&
		      req.buf_len == ZZAPP_XPORT_DATA_MAX);
		client_handle(&c, &req);
		CHECK(zzapp_svc_file_collect(other, &status, &n) == AAR_E_BUSY);
		CHECK(take_file_request(&c, &req) && req.buf_len == 3U);
		CHECK(*(const uint8_t *)map_token(req.buf) == 'e');
		{
			aar_completion d = {0};

			d.op = req.op;
			d.id = req.id;
			d.result = AAR_E_NOSPC;
			d.out[AAR_R_FILE_COUNT] = 1U;
			client_post(&c, &d);
		}
		CHECK(zzapp_svc_file_collect(other, &status, &n) == AAR_OK &&
		      status == AAR_E_NOSPC && n == ZZAPP_XPORT_DATA_MAX + 1U);
		free(big);
	}
	CHECK(zzapp_svc_file_close(fd) == AAR_OK);
	CHECK(zzapp_svc_file_close(write_fd) == AAR_OK);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	(void)rec;
}

/* A file call whose data block fell back to a smaller one under the shared
 * limit keeps that block for all of its chunks: one allocation per call, for
 * synchronous reads and writes and for an asynchronous read. */
static void test_file_fallback_block_is_kept(void)
{
	const uint32_t chunks = 6U;
	const uint32_t len = chunks * ZZAPP_XPORT_DATA_MAX;
	client_t c;
	zzapp_rec_t *rec;
	aar_request req;
	uint32_t handle, n, allocs, reads, ticket = 0U, i;
	int32_t status = 0;
	uint8_t *big = malloc(len);
	int fd;

	reset_all();
	rec = claim(&c, &handle);
	CHECK(big != NULL);
	if (!big)
		return;
	cl.file_size = len;
	fd = zzapp_svc_file_open("Work:a", AAR_FILE_READ | AAR_FILE_WRITE);
	CHECK(fd == ZZAPP_FD_BASE);
	/* Room for one 256 KiB block and no larger one. */
	zzapp_xport_set_shared_limit(rec, zzapp_xport_shared_used(rec) +
				     ZZAPP_XPORT_DATA_MAX);

	allocs = heap.allocs;
	reads = cl.nreq[AAR_OP_FILE_READ];
	CHECK(zzapp_svc_file_read(fd, big, len, &n) == AAR_OK && n == len);
	CHECK(cl.nreq[AAR_OP_FILE_READ] - reads == chunks);
	CHECK(heap.allocs - allocs == 1U);
	for (i = 0U; i < len; i += 4099U)
		CHECK(big[i] == (uint8_t)(i * 7U + 3U));

	allocs = heap.allocs;
	CHECK(zzapp_svc_file_write(fd, big, len, &n) == AAR_OK && n == len);
	CHECK(heap.allocs - allocs == 1U);

	cl.file_pos = 0U;
	allocs = heap.allocs;
	CHECK(zzapp_svc_file_read_async(fd, big, len, &ticket) == AAR_OK);
	for (i = 0U; i < chunks; i++) {
		CHECK(take_file_request(&c, &req) &&
		      req.buf_len == ZZAPP_XPORT_DATA_MAX);
		client_handle(&c, &req);
		CHECK(zzapp_svc_file_collect(ticket, &status, &n) ==
		      (i + 1U < chunks ? AAR_E_BUSY : AAR_OK));
	}
	CHECK(status == AAR_OK && n == len);
	CHECK(heap.allocs - allocs == 1U);

	zzapp_xport_set_shared_limit(rec, 0U);
	free(big);
	CHECK(zzapp_svc_file_close(fd) == AAR_OK);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_async_file_abandon(void)
{
	for (int stop = 0; stop <= 1; stop++) {
		client_t c;
		zzapp_rec_t *rec;
		uint32_t handle, ticket = 0, n = 0;
		int32_t status = 0;
		aar_request req;
		aar_completion wrong = {0};
		uint8_t buf = 0x5a;
		int fd;

		reset_all();
		rec = claim(&c, &handle);
		cl.file_size = 5;
		fd = zzapp_svc_file_open("Work:a", AAR_FILE_READ);
		CHECK(zzapp_svc_file_read_async(fd, &buf, 1U, &ticket) == AAR_OK);
		CHECK(take_file_request(&c, &req));
		if (stop)
			rec->host.stop_requested = 1U;
		else
			fake_now += 30000001U;
		zzapp_services_poll();
		CHECK(zzapp_svc_file_collect(ticket, &status, &n) == AAR_OK &&
		      status == (stop ? AAR_E_IO : AAR_E_TIMEDOUT) && n == 0U);
		CHECK(buf == 0x5a);
		CHECK(zzapp_xport_data_reserve(rec, 1U, NULL) == AAR_E_BUSY);
		CHECK(zzapp_svc_file_close(fd) == AAR_E_BUSY);
		wrong.id = req.id;
		wrong.op = AAR_OP_FILE_WRITE;
		client_post(&c, &wrong);
		CHECK(zzapp_svc_file_seek(fd, 0, AAR_SEEK_SET, NULL) == AAR_E_BUSY);
		client_handle(&c, &req);
		(void)zzapp_xport_pump(rec);
		CHECK(buf == 0x5a && zzapp_svc_file_collect(ticket, &status, &n) == AAR_E_STALE);
		CHECK(zzapp_xport_block_free(rec, ZZAPP_XPORT_BLOCK_DATA) == AAR_OK);
		if (stop)
			CHECK(zzapp_svc_file_read_async(fd, NULL, 0U, &ticket) == AAR_E_IO);
		else
			CHECK(zzapp_svc_file_close(fd) == AAR_OK);
		CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	}
}

/* A request the client never answers times out after 30 s and its late
 * completion is dropped by id; the next request is unaffected. */
static void test_file_timeout(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	int fd;
	uint32_t late_before;

	reset_all();
	rec = claim(&c, &handle);
	cl.ignore = 1;
	cl.clock_step = 10000000U;
	CHECK(zzapp_svc_file_open("Work:x", AAR_FILE_READ) == AAR_E_TIMEDOUT);
	CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_BLOCKING) == ZZAPP_XPORT_REQ_FREE);
	CHECK(runtime_of(rec)->wait_kind == ZZAPP_WAIT_NONE);
	/* The abandoned open still names its path in the scratch area: the next
	 * open answers BUSY until the client has answered the first. */
	cl.ignore = 0;
	cl.clock_step = 1000U;
	CHECK(zzapp_svc_file_open("Work:y", AAR_FILE_READ) == AAR_E_BUSY);
	/* The old request's completion arrives now and is dropped as late. The
	 * fd stays retired (the client may still complete into it). */
	{
		aar_completion d;

		memset(&d, 0, sizeof(d));
		d.op = AAR_OP_FILE_OPEN;
		late_before = zzapp_xport_stats(rec)->late_dropped;
		d.id = 1U;
		client_post(&c, &d);
	}
	/* No other call pumps: the next open takes the late completion first. */
	fd = zzapp_svc_file_open("Work:y", AAR_FILE_READ);
	CHECK(fd == ZZAPP_FD_BASE + 1);
	CHECK(zzapp_xport_stats(rec)->late_dropped == late_before + 1U);
	CHECK(zzapp_svc_file_close(fd) == AAR_OK);

	/* A stop ends the wait with AAR_E_IO. */
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 2U;
	CHECK(zzapp_svc_file_open("Work:z", AAR_FILE_READ) == AAR_E_IO);
	CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_BLOCKING) == ZZAPP_XPORT_REQ_FREE);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* A full SQ parks the caller until the client drains it; requests never fail
 * on a full SQ. */
static void test_sq_full(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, i;
	uint8_t msg[AAR_MSG_BYTES] = { 1 };
	aar_stat st;

	reset_all();
	rec = claim(&c, &handle);
	for (i = 0U; i < AAR_MSG_CAPACITY; i++)
		CHECK(zzapp_svc_msg_send(msg) == AAR_OK);
	CHECK(zzapp_svc_msg_send(msg) == AAR_E_BUSY);	/* the reserve entry stays */
	CHECK(zzapp_xport_sq_space(rec) == 1);		/* one entry for a request */
	CHECK(zzapp_svc_file_stat("Work:q", &st) == AAR_OK);
	CHECK(cl.msg_count == AAR_MSG_CAPACITY);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);

	/* Really full: the request itself waits for space. */
	reset_all();
	rec = claim(&c, &handle);
	{
		aar_request r;

		memset(&r, 0, sizeof(r));
		r.op = AAR_OP_LOG;
		for (i = 0U; i < 64U; i++)
			if (aar_queue_post_request(&rec->xport.sq, &r, NULL, NULL) != AAR_OK)
				break;
		CHECK(zzapp_xport_sq_space(rec) == 0);
	}
	CHECK(zzapp_svc_file_stat("Work:q", &st) == AAR_OK);
	CHECK(word(&c, AAR_CB_SQ_FULL) >= 1U);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* ---- Console -------------------------------------------------------------------------------- */

static void test_console(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, n, i;
	uint8_t *big;
	char in[32];

	reset_all();
	rec = claim(&c, &handle);

	/* A write returns at once; one span is outstanding at the client. */
	CHECK(zzapp_svc_console_write("hello ", 6U, &n) == AAR_OK && n == 6U);
	CHECK(word(&c, AAR_CB_FLAGS) & AAR_CBF_CONSOLE);
	CHECK(cl.console_writes == 0U);
	CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_CONSOLE_OUT) == ZZAPP_XPORT_REQ_POSTED);
	CHECK(zzapp_svc_console_write("world\n", 6U, &n) == AAR_OK && n == 6U);
	/* The second write waits behind the outstanding one: still one request. */
	CHECK(zzapp_xport_stats(rec)->pumped == 0U);
	client_service(&c);
	CHECK(cl.console_writes == 1U && cl.console_out_len == 6U);
	zzapp_services_poll();	/* the pass completes the span and posts the next */
	client_service(&c);
	zzapp_services_poll();
	CHECK(cl.console_out_len == 12U);
	CHECK(memcmp(cl.console_out, "hello world\n", 12U) == 0);
	CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_CONSOLE_OUT) == ZZAPP_XPORT_REQ_FREE);
	CHECK(set_svc.count == 0U);	/* nothing left in flight: the pass let go */

	/* A client that consumes part of a span gets the rest in the next. */
	cl.console_accept = 4U;
	cl.console_out_len = 0U;
	cl.console_writes = 0U;
	CHECK(zzapp_svc_console_write("abcdefghij", 10U, &n) == AAR_OK && n == 10U);
	for (i = 0U; i < 8U; i++) {
		client_service(&c);
		zzapp_services_poll();
	}
	CHECK(cl.console_out_len == 10U && memcmp(cl.console_out, "abcdefghij", 10U) == 0);
	CHECK(cl.console_writes == 3U);
	cl.console_accept = 0U;

	/* More than the ring holds: the writer parks, the client drains, the
	 * stream arrives complete and in order, in spans that never wrap. */
	big = malloc(100000U);
	for (i = 0U; i < 100000U; i++)
		big[i] = (uint8_t)(i * 13U + (i >> 8));
	cl.console_out_len = 0U;
	cl.console_writes = 0U;
	CHECK(zzapp_svc_console_write(big, 100000U, &n) == AAR_OK && n == 100000U);
	for (i = 0U; i < 40U && cl.console_out_len < 100000U; i++) {
		client_service(&c);
		zzapp_services_poll();
	}
	CHECK(cl.console_out_len == 100000U);
	CHECK(memcmp(cl.console_out, big, 100000U) == 0);
	CHECK(runtime_of(rec)->console_head - runtime_of(rec)->console_tail <= 32768U);
	free(big);

	/* Input is a request the client answers while it is outstanding. */
	cl.console_in = "ab\n";
	cl.console_in_len = 3U;
	CHECK(zzapp_svc_console_read(in, sizeof(in), &n) == AAR_OK && n == 3U);
	CHECK(memcmp(in, "ab\n", 3U) == 0);
	CHECK(cl.last[AAR_OP_CONSOLE_READ].buf_len == sizeof(in));
	CHECK(zzapp_svc_console_read(in, sizeof(in), &n) == AAR_OK && n == 0U);	/* EOF */
	CHECK(zzapp_svc_console_read(in, 0U, &n) == AAR_OK && n == 0U);
	/* The room is at most the 4 KiB console-in area. */
	CHECK(zzapp_svc_console_read(in, 0U, &n) == AAR_OK);
	big = malloc(10000U);
	cl.console_in_pos = cl.console_in_len;
	CHECK(zzapp_svc_console_read(big, 10000U, &n) == AAR_OK && n == 0U);
	CHECK(cl.last[AAR_OP_CONSOLE_READ].buf_len == ZZAPP_XPORT_CONSOLE_IN_BYTES);
	free(big);

	/* A stop ends a read that is waiting. */
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 3U;
	CHECK(zzapp_svc_console_read(in, sizeof(in), &n) == AAR_E_IO);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* Output the app wrote before it ended still goes out, and the shell keeps
 * the pass until it has. */
static void test_console_after_exit(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, n, i;

	reset_all();
	rec = claim(&c, &handle);
	rec->claim.state = ZZAPP_ST_RUNNING;
	CHECK(zzapp_svc_console_write("bye ", 4U, &n) == AAR_OK);
	CHECK(zzapp_svc_console_write("bye\n", 4U, &n) == AAR_OK);
	zzapp_services_set_terminal(ZZAPP_END_EXIT);
	zzapp_services_on_app_end();
	CHECK(zzapp_rec_retire(rec->hdr.pid) == 0);
	for (i = 0U; i < 6U; i++) {
		client_service(&c);
		zzapp_services_poll();
	}
	CHECK(cl.console_out_len == 8U && memcmp(cl.console_out, "bye bye\n", 8U) == 0);
	CHECK(set_svc.count == 0U);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(heap.live == 0U);
}

/* ---- Log, events, messages -------------------------------------------------------------------- */

static void test_log(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, i;

	reset_all();
	rec = claim(&c, &handle);
	zzapp_svc_log("first line", 10U);
	client_service(&c);
	CHECK(cl.log_count == 1U && strcmp(cl.logs[0], "first line") == 0);
	/* 32 a second reach the client; the rest are counted. */
	for (i = 1U; i < 40U; i++) {
		char s[16];

		snprintf(s, sizeof(s), "l%u", (unsigned)i);
		zzapp_svc_log(s, (uint32_t)strlen(s));
		client_service(&c);
	}
	CHECK(cl.log_count == 32U);
	CHECK(word(&c, AAR_CB_LOG_DROPPED) == 8U);
	fake_now += 1000000U;
	zzapp_svc_log("again", 5U);
	client_service(&c);
	CHECK(cl.log_count == 33U && strcmp(cl.logs[32], "again") == 0);
	/* Eight records the client has not taken fill the slots; the ninth drops. */
	fake_now += 1000000U;
	for (i = 0U; i < 9U; i++)
		zzapp_svc_log("x", 1U);
	CHECK(word(&c, AAR_CB_LOG_DROPPED) == 9U);
	/* Truncated at AAR_LOG_MAX. */
	client_service(&c);
	{
		char big[AAR_LOG_MAX + 50U];

		memset(big, 'z', sizeof(big));
		fake_now += 1000000U;
		zzapp_svc_log(big, sizeof(big));
		client_service(&c);
		CHECK(cl.log_len[cl.log_count > 63U ? 63U : cl.log_count - 1U] <= AAR_LOG_MAX ||
		      cl.log_count > 63U);
	}
	(void)rec;
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_events_messages(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, n, i;
	aar_event ev[8], in;
	uint8_t msg[AAR_MSG_BYTES], got[AAR_MSG_BYTES];

	reset_all();
	rec = claim(&c, &handle);

	/* Events the client posts reach event_poll in order. */
	for (i = 0U; i < 5U; i++) {
		memset(&in, 0, sizeof(in));
		in.type = AAR_EV_KEY_DOWN;
		in.code = (uint16_t)(0x10U + i);
		in.time_ms = i;
		CHECK(aar_queue_post_event(&c.cq, &in, NULL, NULL) == AAR_OK);
	}
	CHECK(zzapp_svc_event_poll(ev, 3U, &n) == AAR_OK && n == 3U);
	CHECK(ev[0].code == 0x10U && ev[1].code == 0x11U && ev[2].code == 0x12U);
	CHECK(zzapp_svc_event_poll(ev, 8U, &n) == AAR_OK && n == 2U);
	CHECK(ev[0].code == 0x13U && ev[1].code == 0x14U);
	CHECK(zzapp_svc_event_poll(ev, 8U, &n) == AAR_OK && n == 0U);

	/* The client's stop event is the delivery of a stop request the app was
	 * already told of; lifecycle events come first. */
	memset(&in, 0, sizeof(in));
	in.type = AAR_EV_MOUSE;
	in.dx = -3;
	CHECK(aar_queue_post_event(&c.cq, &in, NULL, NULL) == AAR_OK);
	CHECK(zzapp_svc_event_poll(ev, 8U, &n) == AAR_OK && n == 1U &&
	      ev[0].type == AAR_EV_MOUSE && ev[0].dx == -3);

	/* Messages to the client. */
	memset(msg, 0x42, sizeof(msg));
	CHECK(zzapp_svc_msg_send(msg) == AAR_OK);
	client_service(&c);
	CHECK(cl.msg_count == 1U && memcmp(cl.msgs[0], msg, sizeof(msg)) == 0);

	/* Messages from the client: credits come back when the app takes one. */
	for (i = 0U; i < AAR_MSG_CAPACITY; i++) {
		memset(msg, (int)i, sizeof(msg));
		CHECK(aar_cb_post_msg(&c.cq, c.cb, &c.msgs_posted, msg, NULL, NULL) == AAR_OK);
	}
	CHECK(aar_cb_post_msg(&c.cq, c.cb, &c.msgs_posted, msg, NULL, NULL) == AAR_E_BUSY);
	CHECK(word(&c, AAR_CB_MSG_CONSUMED) == 0U);
	CHECK(zzapp_svc_msg_poll(got) == 1 && got[0] == 0U);
	CHECK(word(&c, AAR_CB_MSG_CONSUMED) == 1U);
	CHECK(aar_cb_post_msg(&c.cq, c.cb, &c.msgs_posted, msg, NULL, NULL) == AAR_OK);
	for (i = 1U; i < AAR_MSG_CAPACITY; i++)
		CHECK(zzapp_svc_msg_poll(got) == 1 && got[0] == (uint8_t)i);
	CHECK(zzapp_svc_msg_poll(got) == 1);	/* the one posted last */
	CHECK(zzapp_svc_msg_poll(got) == 0);
	CHECK(word(&c, AAR_CB_MSG_CONSUMED) == AAR_MSG_CAPACITY + 1U);

	/* msg_wait: zero only tests; a message that arrives while parked ends it;
	 * a timeout is reported; a stop ends it. */
	CHECK(zzapp_svc_msg_wait(0U) == AAR_E_TIMEDOUT);
	cl.clock_step = 5000U;
	CHECK(zzapp_svc_msg_wait(20000U) == AAR_E_TIMEDOUT);
	cl.clock_step = 1000U;
	cl.stop_at_yield = cl.yields + 2U;
	CHECK(zzapp_svc_msg_wait(50000000U) == AAR_E_IO);
	rec->host.stop_requested = 0U;
	cl.stop_at_yield = 0U;
	memset(msg, 9, sizeof(msg));
	CHECK(aar_cb_post_msg(&c.cq, c.cb, &c.msgs_posted, msg, NULL, NULL) == AAR_OK);
	CHECK(zzapp_svc_msg_wait(1000000U) == AAR_OK);
	CHECK(zzapp_svc_msg_poll(got) == 1 && got[0] == 9U);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void post_mouse_at(client_t *c, int16_t dx, int16_t dy, uint16_t buttons,
			  uint16_t code, uint32_t time_ms)
{
	aar_event in;

	memset(&in, 0, sizeof(in));
	in.type = AAR_EV_MOUSE;
	in.code = code;
	in.dx = dx;
	in.dy = dy;
	in.buttons = buttons;
	in.time_ms = time_ms;
	CHECK(aar_queue_post_event(&c->cq, &in, NULL, NULL) == AAR_OK);
}

static void post_mouse(client_t *c, int16_t dx, int16_t dy, uint16_t buttons)
{
	post_mouse_at(c, dx, dy, buttons, 0U, 0U);
}

/* Takes the 64 keys of a full ring and then the one held mouse event after
 * them, and nothing more. */
static void take_full_ring_and_held(zzapp_rec_t *rec, aar_event *held)
{
	aar_event ev;
	uint32_t i;

	for (i = 0U; i < ZZAPP_XPORT_EVENT_ENTRIES; i++)
		CHECK(zzapp_xport_take_event(rec, &ev) == 1 &&
		      ev.type == AAR_EV_KEY_DOWN && ev.code == i);
	CHECK(zzapp_xport_take_event(rec, held) == 1);
	CHECK(zzapp_xport_take_event(rec, &ev) == 0);
}

/* Fills the event ring with ZZAPP_XPORT_EVENT_ENTRIES key events. */
static void fill_event_ring(client_t *c, zzapp_rec_t *rec)
{
	aar_event in;
	uint32_t i;

	for (i = 0U; i < ZZAPP_XPORT_EVENT_ENTRIES; i++) {
		memset(&in, 0, sizeof(in));
		in.type = AAR_EV_KEY_DOWN;
		in.code = (uint16_t)i;
		CHECK(aar_queue_post_event(&c->cq, &in, NULL, NULL) == AAR_OK);
		if ((i & 15U) == 15U)
			CHECK(zzapp_xport_pump(rec) == 16);
	}
	CHECK(zzapp_xport_event_pending(rec) == ZZAPP_XPORT_EVENT_ENTRIES);
}

struct drained {
	uint32_t keys, mice, mouse_after_keys;
	int32_t dx, dy;
};

static void drain_events(struct drained *d)
{
	aar_event ev[8];
	uint32_t n, i;

	memset(d, 0, sizeof(*d));
	while (zzapp_svc_event_poll(ev, 8U, &n) == AAR_OK && n != 0U) {
		for (i = 0U; i < n; i++) {
			if (ev[i].type == AAR_EV_MOUSE) {
				d->mice++;
				d->dx += ev[i].dx;
				d->dy += ev[i].dy;
				if (d->keys == ZZAPP_XPORT_EVENT_ENTRIES)
					d->mouse_after_keys++;
			} else if (ev[i].type == AAR_EV_KEY_DOWN) {
				d->keys++;
			}
		}
	}
}

/* Mouse motion that finds the event ring full is merged and delivered when
 * there is room (spec 10.4), not lost. Anything else that finds it full is
 * dropped and counted. */
static void test_event_ring_full_mouse(void)
{
	client_t c;
	zzapp_rec_t *rec;
	struct drained d;
	uint32_t handle, i;
	aar_event in;

	reset_all();
	rec = claim(&c, &handle);

	/* 64 keys fill the ring, then 20 steps of motion: all of it arrives, in
	 * one event, after the keys. */
	fill_event_ring(&c, rec);
	for (i = 0U; i < 20U; i++)
		post_mouse(&c, 1, -2, 0U);
	CHECK(zzapp_xport_pump(rec) == 20);
	CHECK(zzapp_xport_stats(rec)->events_dropped == 0U);
	drain_events(&d);
	CHECK(d.keys == ZZAPP_XPORT_EVENT_ENTRIES);
	CHECK(d.dx == 20 && d.dy == -40);
	CHECK(d.mice == 1U && d.mouse_after_keys == 1U);
	CHECK(zzapp_xport_event_pending(rec) == 0U);

	/* A button change is not folded into earlier motion, a key has no place
	 * to wait: both are dropped and counted. Motion with the same buttons
	 * still merges. */
	fill_event_ring(&c, rec);
	post_mouse(&c, 2, 0, 0U);
	post_mouse(&c, 5, 0, 1U);
	memset(&in, 0, sizeof(in));
	in.type = AAR_EV_KEY_UP;
	CHECK(aar_queue_post_event(&c.cq, &in, NULL, NULL) == AAR_OK);
	post_mouse(&c, 3, 0, 0U);
	CHECK(zzapp_xport_pump(rec) == 4);
	CHECK(zzapp_xport_stats(rec)->events_dropped == 2U);
	drain_events(&d);
	CHECK(d.keys == ZZAPP_XPORT_EVENT_ENTRIES && d.mice == 1U && d.dx == 5);

	/* Motion saturates instead of wrapping. */
	fill_event_ring(&c, rec);
	post_mouse(&c, 30000, 0, 0U);
	post_mouse(&c, 30000, 0, 0U);
	CHECK(zzapp_xport_pump(rec) == 2);
	drain_events(&d);
	CHECK(d.mice == 1U && d.dx == 32767);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* An absolute mouse event (AAR_MOUSE_ABSOLUTE in buttons) is a position: the
 * merge while the ring is full keeps the latest one with its time, never sums
 * it and never saturates it as a delta; the flag and code stay as posted.
 * Absolute and relative motion, and different buttons, are not folded into
 * each other: the second one is dropped and counted (spec 8.3). */
static void test_event_ring_full_absolute_mouse(void)
{
	client_t c;
	zzapp_rec_t *rec;
	aar_event held;
	uint32_t handle, dropped, i;

	reset_all();
	rec = claim(&c, &handle);

	/* 20 positions (10 i, 5 i): one event, the last position, the flag kept. */
	fill_event_ring(&c, rec);
	dropped = zzapp_xport_stats(rec)->events_dropped;
	for (i = 1U; i <= 20U; i++)
		post_mouse_at(&c, (int16_t)(10U * i), (int16_t)(5U * i),
			      AAR_MOUSE_ABSOLUTE, 0U, 1000U + i);
	CHECK(zzapp_xport_pump(rec) == 20);
	CHECK(zzapp_xport_stats(rec)->events_dropped == dropped);
	take_full_ring_and_held(rec, &held);
	CHECK(held.type == AAR_EV_MOUSE && held.code == 0U);
	CHECK(held.dx == 200 && held.dy == 100);
	CHECK(held.buttons == AAR_MOUSE_ABSOLUTE && held.time_ms == 1020U);

	/* A held button stays set even at coordinates near the int16 limits. */
	fill_event_ring(&c, rec);
	post_mouse_at(&c, 30000, -30000, AAR_MOUSE_ABSOLUTE | AAR_MOUSE_LEFT, 0U, 5U);
	post_mouse_at(&c, -32768, 32767, AAR_MOUSE_ABSOLUTE | AAR_MOUSE_LEFT, 0U, 6U);
	post_mouse_at(&c, 30000, 30000, AAR_MOUSE_ABSOLUTE | AAR_MOUSE_LEFT, 0U, 7U);
	CHECK(zzapp_xport_pump(rec) == 3);
	take_full_ring_and_held(rec, &held);
	CHECK(held.dx == 30000 && held.dy == 30000 && held.code == 0U);
	CHECK(held.buttons == (AAR_MOUSE_ABSOLUTE | AAR_MOUSE_LEFT) && held.time_ms == 7U);

	/* Relative motion into a pending absolute event, a click into it, and
	 * the reverse: dropped, not summed. The position is still the latest
	 * absolute one. */
	fill_event_ring(&c, rec);
	dropped = zzapp_xport_stats(rec)->events_dropped;
	post_mouse_at(&c, 7, 8, AAR_MOUSE_ABSOLUTE, 0U, 1U);
	post_mouse_at(&c, 3, 3, 0U, 0U, 2U);
	post_mouse_at(&c, 9, 9, AAR_MOUSE_ABSOLUTE | AAR_MOUSE_LEFT, 1U, 3U);
	post_mouse_at(&c, 11, 12, AAR_MOUSE_ABSOLUTE, 0U, 4U);
	CHECK(zzapp_xport_pump(rec) == 4);
	CHECK(zzapp_xport_stats(rec)->events_dropped == dropped + 2U);
	take_full_ring_and_held(rec, &held);
	CHECK(held.dx == 11 && held.dy == 12 && held.buttons == AAR_MOUSE_ABSOLUTE &&
	      held.time_ms == 4U);

	fill_event_ring(&c, rec);
	dropped = zzapp_xport_stats(rec)->events_dropped;
	post_mouse_at(&c, 5, 6, 0U, 0U, 1U);
	post_mouse_at(&c, 100, 100, AAR_MOUSE_ABSOLUTE, 0U, 2U);
	post_mouse_at(&c, 1, 1, 0U, 0U, 3U);
	CHECK(zzapp_xport_pump(rec) == 3);
	CHECK(zzapp_xport_stats(rec)->events_dropped == dropped + 1U);
	take_full_ring_and_held(rec, &held);
	CHECK(held.dx == 6 && held.dy == 7 && held.buttons == 0U && held.time_ms == 3U);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* ---- The system pass ---------------------------------------------------------------------------- */

static void test_pass_wakes(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, id;
	aar_request r;
	aar_completion d;
	struct zzapp_service_runtime *st;
	uint8_t msg[AAR_MSG_BYTES] = { 1 };

	reset_all();
	rec = claim(&c, &handle);
	st = runtime_of(rec);

	/* A parked file wait wakes when its completion is in the CQ, not before. */
	memset(&r, 0, sizeof(r));
	r.op = AAR_OP_FILE_STAT;
	CHECK(zzapp_xport_post_request(rec, ZZAPP_XPORT_REQ_BLOCKING, &r, 0U, &id) == AAR_OK);
	st->wait_kind = ZZAPP_WAIT_FILE;
	st->wait_value = id;
	slot_state_lock_acquire();
	set_add(&set_svc, rec->hdr.pid);
	slot_state_lock_release();
	service_test_wake_count = 0U;
	zzapp_services_poll();
	CHECK(service_test_wake_count == 0U);
	cl.ignore = 0;
	client_service(&c);
	zzapp_services_poll();
	CHECK(service_test_wake_count == 1U);
	CHECK(rec->thread.wake_reason == ZZAPP_WAKE_READY);
	CHECK(set_svc.count == 1U);	/* still parked as far as the pass knows */
	st->wait_kind = ZZAPP_WAIT_NONE;
	(void)zzapp_xport_take_completion(rec, ZZAPP_XPORT_REQ_BLOCKING, &d);
	zzapp_services_poll();
	CHECK(set_svc.count == 0U);

	/* A wrong id does not wake. */
	CHECK(zzapp_xport_post_request(rec, ZZAPP_XPORT_REQ_BLOCKING, &r, 0U, &id) == AAR_OK);
	st->wait_kind = ZZAPP_WAIT_FILE;
	st->wait_value = id + 100U;
	slot_state_lock_acquire();
	set_add(&set_svc, rec->hdr.pid);
	slot_state_lock_release();
	service_test_wake_count = 0U;
	client_service(&c);
	zzapp_services_poll();
	CHECK(service_test_wake_count == 0U);
	/* The deadline wakes with the timeout reason. */
	st->wait_deadline = fake_now + 5U;
	fake_now += 10U;
	zzapp_services_poll();
	CHECK(service_test_wake_count == 1U && rec->thread.wake_reason == ZZAPP_WAKE_TIMEOUT);
	zzapp_xport_abandon(rec, ZZAPP_XPORT_REQ_BLOCKING);
	(void)zzapp_xport_pump(rec);
	st->wait_kind = ZZAPP_WAIT_NONE;
	st->wait_deadline = 0U;

	/* An event wait wakes on a message in the inbox, and the message beats the
	 * deadline. */
	st->wait_kind = ZZAPP_WAIT_EVENT;
	st->wait_deadline = fake_now - 1U;
	CHECK(aar_cb_post_msg(&c.cq, c.cb, &c.msgs_posted, msg, NULL, NULL) == AAR_OK);
	service_test_wake_count = 0U;
	zzapp_services_poll();
	CHECK(service_test_wake_count == 1U && rec->thread.wake_reason == ZZAPP_WAKE_READY);
	st->wait_kind = ZZAPP_WAIT_NONE;
	st->wait_deadline = 0U;

	/* SQ space wakes when the client has drained. */
	{
		uint32_t i;

		memset(&r, 0, sizeof(r));
		r.op = AAR_OP_LOG;
		for (i = 0U; i < 64U; i++)
			if (aar_queue_post_request(&rec->xport.sq, &r, NULL, NULL) != AAR_OK)
				break;
		st->wait_kind = ZZAPP_WAIT_SQ_SPACE;
		slot_state_lock_acquire();
		set_add(&set_svc, rec->hdr.pid);
		slot_state_lock_release();
		service_test_wake_count = 0U;
		zzapp_services_poll();
		CHECK(service_test_wake_count == 0U);
		client_service(&c);
		zzapp_services_poll();
		CHECK(service_test_wake_count == 1U);
		st->wait_kind = ZZAPP_WAIT_NONE;
	}
	/* A corrupt CQ wakes the waiter so it can end with an error. */
	st->wait_kind = ZZAPP_WAIT_FILE;
	st->wait_value = 0xfffffU;
	aar_put_be32(c.cq.tail, 0x1000U);
	service_test_wake_count = 0U;
	zzapp_services_poll();
	CHECK(service_test_wake_count == 1U);
	CHECK(zzapp_xport_flag_test(rec, ZZAPP_XPORT_F_CORRUPT));
	st->wait_kind = ZZAPP_WAIT_NONE;
	aar_put_be32(c.cq.tail, 0U);
	zzapp_services_poll();
	CHECK(set_svc.count == 0U);
	zzapp_xport_flag_clear(rec, ZZAPP_XPORT_F_CORRUPT);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* ---- Display ----------------------------------------------------------------------------------- */

static void test_display_pan(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	uint32_t pal[4] = { 0xff112233U, 0x00445566U, 0x00778899U, 0x00aabbccU };

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK | ZZAPP_CLIENT_CLUT8;
	st = runtime_of(rec);

	CHECK(zzapp_svc_display_open(0U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0x200U, &s) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_OPEN] == 0U);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	CHECK(cl.last[AAR_OP_DISPLAY_OPEN].arg[AAR_A_DISPLAY_OPEN_W] == 640U);
	CHECK(cl.last[AAR_OP_DISPLAY_OPEN].arg[AAR_A_DISPLAY_OPEN_H] == 480U);
	CHECK(cl.last[AAR_OP_DISPLAY_OPEN].arg[AAR_A_DISPLAY_OPEN_FORMAT] == AAR_FMT_RGB565);
	CHECK(s.id == 1U && s.width == 640U && s.pitch == 1280U);
	CHECK(s.format == AAR_FMT_RGB565 && s.layout == AAR_LAYOUT_RGB565_BE);
	CHECK((s.caps & AAR_DISPCAP_ASYNC) && (s.caps & AAR_DISPCAP_CLUT8) &&
	      !(s.caps & AAR_DISPCAP_LATEST));
	CHECK(s.front != NULL && s.back != NULL);
	CHECK(st->display_bound == 1 && st->display_client_id == 7U);
	CHECK(st->display_front == 0x00400000U && st->display_back == 0x00500000U);
	CHECK(word(&c, AAR_CB_FLAGS) & AAR_CBF_DISPLAY);
	CHECK(set_display.count == 1U);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_E_BUSY);
	CHECK(zzapp_display_latest() == 0);

	/* A flip is a request; the completion with SUBMITTED leaves the
	 * acknowledgement to the vertical blank, which shows the flip address. */
	cl.flip_flags = ZZAPP_FLIPF_SUBMITTED;
	CHECK(zzapp_display_flip_idle() == 1);
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_DISPLAY_FLIP] == 1U);
	CHECK(cl.last[AAR_OP_DISPLAY_FLIP].arg[AAR_A_DISPLAY_ID] == 7U);
	CHECK(cl.last[AAR_OP_DISPLAY_FLIP].arg[AAR_A_DISPLAY_FLIP_FLAGS] == 0U);
	CHECK(st->display_flip_gen == 1U && st->display_flip_ack == 1U);
	CHECK(st->display_flip_address == 0x00500000U);
	CHECK(zzapp_display_flip_idle() == 1);
	/* The front and back buffers swapped when the flip was acknowledged. */
	CHECK(st->display_front == 0x00500000U && st->display_back == 0x00400000U);
	/* A flip the client completes with an error leaves the scanout alone: the
	 * pages stay where they are and the error reaches the caller. */
	cl.result = AAR_E_IO;
	cl.flip_flags = 0U;
	CHECK(zzapp_svc_display_flip(1U) == AAR_E_IO);
	CHECK(st->display_front == 0x00500000U && st->display_back == 0x00400000U);
	CHECK(zzapp_display_flip_idle() == 1);
	cl.result = AAR_OK;

	/* A flip the client completes without SUBMITTED is complete at once, with
	 * no vertical blank. */
	cl.flip_flags = 0U;
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	CHECK(st->display_flip_gen == 3U && st->display_flip_ack == 3U);
	/* ...and the async form returns before the client has answered. */
	cl.ignore = 1;
	CHECK(zzapp_svc_display_flip_async(1U) == AAR_OK);
	client_service(&c);
	CHECK(cl.last[AAR_OP_DISPLAY_FLIP].arg[AAR_A_DISPLAY_FLIP_FLAGS] == AAR_FLIPF_ASYNC);
	CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_FLIP) == ZZAPP_XPORT_REQ_POSTED);
	CHECK(zzapp_display_flip_idle() == 0);
	CHECK(zzapp_svc_display_flip_async(1U) == AAR_E_BUSY);
	cl.ignore = 0;
	{
		aar_completion d;

		memset(&d, 0, sizeof(d));
		d.op = AAR_OP_DISPLAY_FLIP;
		d.id = rec->xport.req[ZZAPP_XPORT_REQ_FLIP].id;
		client_post(&c, &d);
	}
	CHECK(zzapp_display_flip_idle() == 1);
	/* A vertical blank with nothing submitted changes nothing. */
	zzapp_services_display_vblank(0x00400000U);
	CHECK(st->display_flip_ack == st->display_flip_gen);

	/* A wait for the flip that never gets its blank is reported, not silent:
	 * the stop ends it. */
	cl.flip_flags = ZZAPP_FLIPF_SUBMITTED;
	cl.pending_vblank = 0U;
	cl.ignore = 0;
	st->display_scanout_ack = 0U;
	CHECK(zzapp_svc_display_flip_async(1U) == AAR_OK);
	CHECK(zzapp_display_flip_idle() == 0);
	client_service(&c);
	CHECK(zzapp_display_flip_idle() == 1);
	st->display_scanout_ack = 1U;

	/* Palette of a CLUT8 surface only. */
	CHECK(zzapp_svc_display_set_palette(1U, 0U, 4U, pal) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_DISPLAY_CLOSE] == 1U && cl.last[AAR_OP_DISPLAY_CLOSE].arg[0] == 7U);
	CHECK(st->display_bound == 0 && set_display.count == 0U);
	CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_FLIP) == ZZAPP_XPORT_REQ_FREE);
	CHECK(zzapp_svc_display_close(1U) == AAR_E_INVAL);

	/* CLUT8 with a palette, only for a client that serves it. */
	rec->claim.client_caps = 0U;
	CHECK(zzapp_svc_display_open(320U, 200U, AAR_FMT_CLUT8, 0U, &s) == AAR_E_NOSYS);
	rec->claim.client_caps = ZZAPP_CLIENT_CLUT8;
	cl.open_pitch = 320U;
	cl.open_layout = AAR_LAYOUT_CLUT8;
	CHECK(zzapp_svc_display_open(320U, 200U, AAR_FMT_CLUT8, 0U, &s) == AAR_OK);
	CHECK(zzapp_svc_display_set_palette(1U, 252U, 4U, pal) == AAR_OK);
	/* The call does not wait: the client takes the request when it serves. */
	client_service(&c);
	CHECK(cl.palette[252] == 0x00112233U && cl.palette[253] == 0x00445566U);
	CHECK(cl.last[AAR_OP_DISPLAY_PALETTE].arg[AAR_A_DISPLAY_PALETTE_FIRST] == 252U &&
	      cl.last[AAR_OP_DISPLAY_PALETTE].arg[AAR_A_DISPLAY_PALETTE_COUNT] == 4U);
	CHECK(zzapp_svc_display_set_palette(1U, 0U, 0U, pal) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_set_palette(1U, 255U, 2U, pal) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_set_palette(2U, 0U, 1U, pal) == AAR_E_INVAL);

	/* The app ends with the display bound: grants and the surface lease go. */
	zzapp_services_on_app_end();
	CHECK(st->display_bound == 0 && set_display.count == 0U);
	CHECK(zzapp_rec_retire(rec->hdr.pid) == 0);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(heap.live == 0U);
}

/* The client names the page it shows; the vblank acknowledges at that address.
 * A submitted flip whose blank never comes is complete after 100 ms in the
 * firmware, and a front the client names that is not one of its pages is
 * ignored (the presented page stays the address). */
static void test_display_flip_front_and_timeout(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	uint64_t t0;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK;
	st = runtime_of(rec);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	cl.flip_flags = ZZAPP_FLIPF_SUBMITTED;
	cl.flip_front = 0x00400000U;	/* the client shows the old front page */
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	CHECK(st->display_flip_address == 0x00400000U);
	CHECK(st->display_flip_ack == 1U);

	/* An address that is none of the pages is ignored. */
	cl.flip_front = 0x00999000U;
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	CHECK(st->display_flip_address != 0x00999000U);

	/* No blank ever comes: the flip completes by the firmware's timeout, not
	 * before it. */
	cl.no_vblank = 1;
	cl.clock_step = 30000U;
	t0 = fake_now;
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	CHECK(fake_now - t0 >= FLIP_ACK_TIMEOUT_US);
	CHECK(fake_now - t0 < FLIP_ACK_TIMEOUT_US + 2U * cl.clock_step + 1U);
	CHECK(st->display_flip_ack == st->display_flip_gen);
	CHECK(st->display_flip_gen == 3U);
	/* The pass does it for a parked waiter too. */
	cl.ignore = 1;
	cl.clock_step = 1000U;
	CHECK(zzapp_svc_display_flip_async(1U) == AAR_OK);
	cl.ignore = 0;
	client_service(&c);
	CHECK(zzapp_display_flip_idle() == 0);
	fake_now += FLIP_ACK_TIMEOUT_US;
	st->wait_kind = ZZAPP_WAIT_FLIP;
	st->wait_value = st->display_flip_gen;
	slot_state_lock_acquire();
	set_add(&set_svc, rec->hdr.pid);
	slot_state_lock_release();
	service_test_wake_count = 0U;
	zzapp_services_poll();
	CHECK(service_test_wake_count == 1U);
	CHECK(zzapp_display_flip_idle() == 1);
	st->wait_kind = ZZAPP_WAIT_NONE;
	zzapp_services_on_app_end();
	zzapp_services_poll();
	(void)zzapp_rec_retire(rec->hdr.pid);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(heap.live == 0U);
}

/* The handshake with the vblank ISR: the completion publishes the submit, the
 * ISR acknowledges at the flip address, and not at another. */
static void test_display_vblank(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	aar_completion d;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK;
	st = runtime_of(rec);
	uint32_t rings;

	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	cl.ignore = 1;
	CHECK(zzapp_svc_display_flip_async(1U) == AAR_OK);
	CHECK(st->display_flip_gen == 1U && st->display_flip_ack == 0U &&
	      st->display_flip_submit == 0U);
	memset(&d, 0, sizeof(d));
	d.op = AAR_OP_DISPLAY_FLIP;
	d.id = rec->xport.req[ZZAPP_XPORT_REQ_FLIP].id;
	d.flags = ZZAPP_FLIPF_SUBMITTED;
	client_post(&c, &d);
	CHECK(zzapp_display_flip_idle() == 0);
	CHECK(st->display_flip_submit == 1U && st->display_flip_ack == 0U);
	/* An app parked on the flip is woken by core 1's pass. The vblank ends
	 * its wait without a KICK, so the acknowledgement rings the doorbell:
	 * with another app on the core the pass would otherwise wait for the
	 * next 5 ms tick. A vblank at another address acknowledges nothing and
	 * rings nothing. */
	rings = zzapp_services_test_core1_doorbells();
	zzapp_services_display_vblank(0x12345678U);
	CHECK(st->display_flip_ack == 0U);
	CHECK(zzapp_services_test_core1_doorbells() == rings);
	zzapp_services_display_vblank(st->display_flip_address);
	CHECK(st->display_flip_ack == 1U);
	CHECK(zzapp_services_test_core1_doorbells() == rings + 1U);
	/* The same vblank again has nothing left to acknowledge. */
	zzapp_services_display_vblank(st->display_flip_address);
	CHECK(zzapp_services_test_core1_doorbells() == rings + 1U);
	CHECK(zzapp_display_flip_idle() == 1);
	/* A completion carrying an error finishes the flip too (no stall). */
	CHECK(zzapp_svc_display_flip_async(1U) == AAR_OK);
	d.id = rec->xport.req[ZZAPP_XPORT_REQ_FLIP].id;
	d.flags = 0U;
	d.result = AAR_E_IO;
	client_post(&c, &d);
	CHECK(zzapp_display_flip_idle() == 1);
	/* A stop abandons a wait for a flip the client never answers. */
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 2U;
	CHECK(zzapp_svc_display_flip(1U) == AAR_E_IO);
	CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_FLIP) == ZZAPP_XPORT_REQ_FREE);
	zzapp_services_on_app_end();
	zzapp_services_set_terminal(ZZAPP_END_FORCED);
	(void)zzapp_rec_retire(rec->hdr.pid);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(heap.live == 0U);
}

static void test_display_latest(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	uint32_t scan = 0U;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_LATEST;
	st = runtime_of(rec);
	cl.open_spare = 0x00600000U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_LATEST, &s) ==
	      AAR_OK);
	CHECK(s.caps & AAR_DISPCAP_LATEST);
	CHECK(zzapp_display_latest() == 1);
	CHECK(zzapp_svc_display_latest_dropped() == 0U);
	/* The card owns these flips: the client sees only the open. */
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_DISPLAY_FLIP] == 0U);
	CHECK(st->display_mailbox_pending == 0x00500000U);
	/* The vblank latches the pending frame and the front moves. */
	CHECK(zzapp_services_display_mailbox_begin(0x00400000U, &scan) == 1);
	CHECK(scan == st->display_mailbox_pending || scan == 0x00500000U);
	zzapp_services_display_mailbox_end(1);
	CHECK(st->display_mailbox_pending == 0U);
	CHECK(st->display_front == st->display_mailbox_shown);
	CHECK(zzapp_services_display_mailbox_begin(0x09000000U, &scan) == 0);
	/* Without the client's LATEST capability the open falls back to plain. */
	zzapp_services_on_app_end();
	CHECK(zzapp_display_latest() == 0);
	rec->claim.client_caps = 0U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_LATEST, &s) ==
	      AAR_OK);
	CHECK(!(s.caps & AAR_DISPCAP_LATEST));
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* AAR_DISPCAP_PALETTE_SYNC: palette changes made before a flip reach the
 * client ahead of that flip's request, although only one palette request is
 * in flight at a time. Without the cap the flip may overtake them, as
 * before. A LATEST display, whose frames the card shows without the client,
 * is not granted the cap. */
static void test_display_palette_sync(void)
{
	static const uint32_t pal_a[2] = { 0x00102030U, 0x00405060U };
	static const uint32_t pal_b[2] = { 0x00708090U, 0x00a0b0c0U };
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	int synced;

	for (synced = 1; synced >= 0; synced--) {
		reset_all();
		rec = claim(&c, &handle);
		give_space(rec);
		rec->claim.client_caps = ZZAPP_CLIENT_CLUT8;
		cl.open_caps = AAR_DISPCAP_PALETTE_SYNC;
		cl.open_pitch = 320U;
		cl.open_layout = AAR_LAYOUT_CLUT8;
		cl.flip_flags = 0U;
		CHECK(zzapp_svc_display_open(320U, 200U, AAR_FMT_CLUT8,
					     synced ? AAR_DISPLAY_PALETTE_SYNC : 0U,
					     &s) == AAR_OK);
		/* Granted only on request. */
		CHECK(((s.caps & AAR_DISPCAP_PALETTE_SYNC) != 0U) == synced);
		/* The first run goes out at once; the second waits for its
		 * answer, which the client has not given yet. */
		CHECK(zzapp_svc_display_set_palette(1U, 0U, 2U, pal_a) == AAR_OK);
		CHECK(zzapp_svc_display_set_palette(1U, 10U, 2U, pal_b) == AAR_OK);
		CHECK(cl.nreq[AAR_OP_DISPLAY_PALETTE] == 0U);
		CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
		CHECK(cl.palette_at_flip[0] == pal_a[0] &&
		      cl.palette_at_flip[1] == pal_a[1]);
		if (synced)
			CHECK(cl.palette_at_flip[10] == pal_b[0] &&
			      cl.palette_at_flip[11] == pal_b[1]);
		else
			CHECK(cl.palette_at_flip[10] == 0U);
		/* Either way the second run goes out after the first answer. */
		zzapp_services_poll();
		client_service(&c);
		zzapp_services_poll();
		client_service(&c);
		CHECK(cl.nreq[AAR_OP_DISPLAY_PALETTE] == 2U);
		CHECK(cl.palette[10] == pal_b[0] && cl.palette[11] == pal_b[1]);
		zzapp_services_on_app_end();
		(void)zzapp_rec_retire(rec->hdr.pid);
		(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
	}

	/* The client that does not offer it does not grant it. */
	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_CLUT8;
	cl.open_pitch = 320U;
	cl.open_layout = AAR_LAYOUT_CLUT8;
	CHECK(zzapp_svc_display_open(320U, 200U, AAR_FMT_CLUT8,
				     AAR_DISPLAY_PALETTE_SYNC, &s) == AAR_OK);
	CHECK(!(s.caps & AAR_DISPCAP_PALETTE_SYNC));
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);

	/* LATEST on the card's mailbox: the client never sees these frames. */
	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_CLUT8 | ZZAPP_CLIENT_LATEST;
	cl.open_caps = AAR_DISPCAP_PALETTE_SYNC;
	cl.open_pitch = 320U;
	cl.open_layout = AAR_LAYOUT_CLUT8;
	cl.open_spare = 0x00600000U;
	CHECK(zzapp_svc_display_open(320U, 200U, AAR_FMT_CLUT8,
				     AAR_DISPLAY_LATEST | AAR_DISPLAY_PALETTE_SYNC,
				     &s) == AAR_OK);
	CHECK(s.caps & AAR_DISPCAP_LATEST);
	CHECK(!(s.caps & AAR_DISPCAP_PALETTE_SYNC));
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* What display_resize revokes, as the SVC layer asks before the call: the
 * app's mappings of the surface's buffers, and nothing else. */
static void test_display_grant_overlaps(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	uint32_t front;
	uint32_t back;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	front = (uint32_t)(uintptr_t)s.front;
	back = (uint32_t)(uintptr_t)s.back;
	CHECK(front != 0U && back != 0U);
	CHECK(zzapp_svc_display_grant_overlaps(front, sizeof(aar_surface)) == 1);
	CHECK(zzapp_svc_display_grant_overlaps(back + 1280U * 479U, 16U) == 1);
	CHECK(zzapp_svc_display_grant_overlaps(front - 8U, 16U) == 1);
	CHECK(zzapp_svc_display_grant_overlaps(0x00001000U, 64U) == 0);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	CHECK(zzapp_svc_display_grant_overlaps(front, sizeof(aar_surface)) == 0);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* The GL system worker presents in the service context of an app that is
 * parked in a wait of its own (here a file request). With
 * AAR_DISPCAP_PALETTE_SYNC the worker's flip must leave that wait as it
 * found it, with no palette run waiting and with one: the app's completion
 * still has to satisfy the wake test. */
static void test_display_palette_sync_worker(void)
{
	static const uint32_t pal[2] = { 0x00102030U, 0x00405060U };
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	st = runtime_of(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_CLUT8;
	cl.open_caps = AAR_DISPCAP_PALETTE_SYNC;
	cl.open_pitch = 320U;
	cl.open_layout = AAR_LAYOUT_CLUT8;
	cl.flip_flags = 0U;
	CHECK(zzapp_svc_display_open(320U, 200U, AAR_FMT_CLUT8,
				     AAR_DISPLAY_PALETTE_SYNC, &s) == AAR_OK);
	CHECK(s.caps & AAR_DISPCAP_PALETTE_SYNC);

	/* The app is parked in a file call. */
	st->wait_kind = ZZAPP_WAIT_FILE;
	st->wait_value = 1234U;
	st->wait_deadline = 5678U;
	/* Nothing dirty: the worker's flip goes out at once. */
	CHECK(zzapp_kernel_current_thread() < 0);
	CHECK(zzapp_display_flip_tracked(1U, 0U) == AAR_OK);
	CHECK(st->wait_kind == ZZAPP_WAIT_FILE && st->wait_value == 1234U &&
	      st->wait_deadline == 5678U);
	client_service(&c);
	zzapp_services_poll();

	/* Two runs, the second behind the first's answer: the worker cannot
	 * park, so it is told to come back, and the app's wait stays. */
	CHECK(zzapp_svc_display_set_palette(1U, 0U, 2U, pal) == AAR_OK);
	CHECK(zzapp_svc_display_set_palette(1U, 10U, 2U, pal) == AAR_OK);
	CHECK(zzapp_display_flip_idle() == 1);
	CHECK(zzapp_display_flip_tracked(1U, 0U) == AAR_E_BUSY);
	CHECK(st->wait_kind == ZZAPP_WAIT_FILE && st->wait_value == 1234U &&
	      st->wait_deadline == 5678U);

	st->wait_kind = ZZAPP_WAIT_NONE;
	st->wait_value = 0U;
	st->wait_deadline = 0U;
	client_service(&c);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* A completion that names bitmaps outside the card's ranges is refused, and the
 * client is told to close its screen. */
static void test_display_bad_tokens(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	cl.open_front = 0x0c000000U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_CLOSE] == 1U);
	CHECK(runtime_of(rec)->display_bound == 0);
	cl.open_front = 0x00400000U;
	cl.open_pitch = 100U;	/* less than a row */
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_E_INVAL);
	cl.open_pitch = 1280U;
	cl.open_layout = AAR_LAYOUT_BGRA8888;	/* not a layout of RGB565 */
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_E_INVAL);
	CHECK(set_display.count == 0U);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* ---- API 0.6: files, host environment, clipboard ---------------------------------- */

static void fill_pattern(uint8_t *p, uint32_t n)
{
	uint32_t i;

	for (i = 0U; i < n; i++)
		p[i] = (uint8_t)(i * 13U + (i >> 8) + 1U);
}

static void test_files_v06(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	char p255[256], q255[256], p256[257];
	aar_volume_info vi[4];
	aar_stat st;
	int rfd, wfd;
	uint32_t before;
	unsigned late;
	aar_completion d;
	int32_t errs[4] = { AAR_E_NOENT, AAR_E_EXIST, AAR_E_ACCES, AAR_E_BUSY };
	unsigned i;

	reset_all();
	rec = claim(&c, &handle);
	memset(p255, 'a', 255);
	p255[255] = '\0';
	memset(q255, 'b', 255);
	q255[255] = '\0';
	memset(p256, 'a', 256);
	p256[256] = '\0';

	/* delete and dir_create: the path rules of file_open, the client's error
	 * comes back as it is. */
	CHECK(zzapp_svc_file_delete("Work:old") == AAR_OK);
	CHECK(cl.nreq[AAR_OP_FILE_DELETE] == 1U && strcmp(cl.path, "Work:old") == 0);
	CHECK(zzapp_svc_file_delete("") == AAR_E_INVAL);
	CHECK(zzapp_svc_file_delete(NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_delete(p256) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_FILE_DELETE] == 1U);
	CHECK(zzapp_svc_file_delete(p255) == AAR_OK && strlen(cl.path) == 255U);
	for (i = 0U; i < 4U; i++) {
		cl.result = errs[i];
		CHECK(zzapp_svc_file_delete("Work:x") == errs[i]);
		CHECK(zzapp_svc_dir_create("Work:x") == errs[i]);
	}
	cl.result = AAR_OK;
	CHECK(zzapp_svc_dir_create("Work:newdir") == AAR_OK);
	CHECK(cl.nreq[AAR_OP_DIR_CREATE] == 5U && strcmp(cl.path, "Work:newdir") == 0);
	CHECK(zzapp_svc_dir_create("") == AAR_E_INVAL && cl.nreq[AAR_OP_DIR_CREATE] == 5U);

	/* rename: two paths in one buffer, the flags checked here. */
	CHECK(zzapp_svc_file_rename("Work:a", "Work:b", 0U) == AAR_OK);
	CHECK(strcmp(cl.path, "Work:a") == 0 && strcmp(cl.path2, "Work:b") == 0);
	CHECK(cl.last[AAR_OP_FILE_RENAME].arg[AAR_A_FILE_RENAME_FLAGS] == 0U);
	CHECK(cl.last[AAR_OP_FILE_RENAME].buf_len == 14U);
	CHECK(zzapp_svc_file_rename("Work:a", "Work:b", AAR_RENAME_REPLACE) == AAR_OK);
	CHECK(cl.last[AAR_OP_FILE_RENAME].arg[AAR_A_FILE_RENAME_FLAGS] == AAR_RENAME_REPLACE);
	before = cl.nreq[AAR_OP_FILE_RENAME];
	CHECK(zzapp_svc_file_rename("a", "b", 2U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_rename("a", "b", 0x80000000U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_rename("", "b", 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_rename("a", "", 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_rename(NULL, "b", 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_rename("a", NULL, 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_rename(p256, "b", 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_rename("a", p256, 0U) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_FILE_RENAME] == before);
	CHECK(zzapp_svc_file_rename(p255, q255, 0U) == AAR_OK);
	CHECK(strcmp(cl.path, p255) == 0 && strcmp(cl.path2, q255) == 0);
	CHECK(cl.last[AAR_OP_FILE_RENAME].buf_len == 512U);

	/* set_date: an int64 of seconds in two words; set_protect: only the
	 * eight AAR_PROT_* bits. */
	CHECK(zzapp_svc_file_set_date("Work:f", -2) == AAR_OK);
	CHECK(cl.last[AAR_OP_FILE_SET_DATE].arg[AAR_A_FILE_DATE_HI] == 0xffffffffU);
	CHECK(cl.last[AAR_OP_FILE_SET_DATE].arg[AAR_A_FILE_DATE_LO] == 0xfffffffeU);
	CHECK(zzapp_svc_file_set_date("Work:f", 0x100000005LL) == AAR_OK);
	CHECK(cl.last[AAR_OP_FILE_SET_DATE].arg[AAR_A_FILE_DATE_HI] == 1U);
	CHECK(zzapp_svc_file_set_date("", 5) == AAR_E_INVAL);
	before = cl.nreq[AAR_OP_FILE_SET_PROTECT];
	CHECK(zzapp_svc_file_set_protect("Work:f", 0x100U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_set_protect("Work:f", 0x80000000U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_set_protect("", 0U) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_FILE_SET_PROTECT] == before);
	CHECK(zzapp_svc_file_set_protect("Work:f", 0xffU) == AAR_OK);
	CHECK(cl.last[AAR_OP_FILE_SET_PROTECT].arg[AAR_A_FILE_PROTECT] == 0xffU);

	/* truncate: an id opened for writing only. */
	cl.file_size = 100U;
	rfd = zzapp_svc_file_open("Work:r", AAR_FILE_READ);
	wfd = zzapp_svc_file_open("Work:w", AAR_FILE_WRITE | AAR_FILE_CREATE);
	CHECK(rfd == ZZAPP_FD_BASE && wfd == ZZAPP_FD_BASE + 1);
	CHECK(zzapp_svc_file_truncate(rfd, 5U) == AAR_E_BADF);
	CHECK(zzapp_svc_file_truncate(99, 5U) == AAR_E_BADF);
	CHECK(zzapp_svc_file_truncate(0, 5U) == AAR_E_BADF);
	CHECK(cl.nreq[AAR_OP_FILE_TRUNCATE] == 0U);
	CHECK(zzapp_svc_file_truncate(wfd, 0x100000002ULL) == AAR_OK);
	CHECK(cl.last[AAR_OP_FILE_TRUNCATE].arg[AAR_A_FILE_TRUNC_FD] == (uint32_t)wfd);
	CHECK(cl.last[AAR_OP_FILE_TRUNCATE].arg[AAR_A_FILE_TRUNC_SIZE_HI] == 1U);
	CHECK(cl.last[AAR_OP_FILE_TRUNCATE].arg[AAR_A_FILE_TRUNC_SIZE_LO] == 2U);
	CHECK(zzapp_svc_file_close(wfd) == AAR_OK);
	CHECK(zzapp_svc_file_truncate(wfd, 0U) == AAR_E_BADF);
	CHECK(zzapp_svc_file_close(rfd) == AAR_OK);

	/* stat reports the protection bits, and only those. */
	cl.protect = 0x1ffU;
	CHECK(zzapp_svc_file_stat("Work:b", &st) == AAR_OK && st.protect == 0xffU);

	/* volume_info: bytes from the block counts, the structure capped at the
	 * caller's size. */
	cl.vol[0] = 1000U;
	cl.vol[1] = 250U;
	cl.vol[2] = 512U;
	cl.vol[3] = AAR_VOLF_READONLY | 0x10U;
	memset(vi, 0xee, sizeof(vi));
	vi[0].size = sizeof(vi[0]);
	CHECK(zzapp_svc_volume_info("Work:", &vi[0]) == AAR_OK);
	CHECK(vi[0].size == sizeof(vi[0]) && vi[0].block_bytes == 512U);
	CHECK(vi[0].total_bytes == 512000U && vi[0].free_bytes == 384000U);
	CHECK(vi[0].flags == AAR_VOLF_READONLY);
	CHECK(vi[0].reserved[0] == 0U && vi[0].reserved[2] == 0U);
	CHECK(vi[1].size == 0xeeeeeeeeU);
	memset(vi, 0xee, sizeof(vi));
	vi[0].size = 8U;
	CHECK(zzapp_svc_volume_info("Work:", &vi[0]) == AAR_OK);
	CHECK(vi[0].size == 8U && vi[0].block_bytes == 512U);
	CHECK(vi[0].total_bytes == 0xeeeeeeeeeeeeeeeeULL && vi[0].flags == 0xeeeeeeeeU);
	memset(vi, 0xee, sizeof(vi));
	vi[0].size = sizeof(vi[0]) + 16U;
	CHECK(zzapp_svc_volume_info("Work:", &vi[0]) == AAR_OK);
	CHECK(vi[0].size == sizeof(vi[0]) && vi[1].size == 0xeeeeeeeeU);
	cl.vol[0] = 10U;
	cl.vol[1] = 20U;	/* more used than there is: nothing free */
	vi[0].size = sizeof(vi[0]);
	CHECK(zzapp_svc_volume_info("Work:", &vi[0]) == AAR_OK && vi[0].free_bytes == 0U);
	cl.vol[2] = 0U;
	memset(vi, 0xee, sizeof(vi));
	vi[0].size = sizeof(vi[0]);
	CHECK(zzapp_svc_volume_info("Work:", &vi[0]) == AAR_E_IO);
	CHECK(vi[0].block_bytes == 0xeeeeeeeeU);
	cl.vol[2] = 512U;
	cl.result = AAR_E_NOENT;
	CHECK(zzapp_svc_volume_info("Work:", &vi[0]) == AAR_E_NOENT);
	cl.result = AAR_OK;
	CHECK(zzapp_svc_volume_info("", &vi[0]) == AAR_E_INVAL);
	CHECK(zzapp_svc_volume_info("Work:", NULL) == AAR_E_INVAL);

	/* A request the client never answers ends after 30 s like a file
	 * request, and leaves the scratch area borrowed until its late
	 * completion. */
	cl.ignore = 1;
	cl.clock_step = 10000000U;
	CHECK(zzapp_svc_file_delete("Work:slow") == AAR_E_TIMEDOUT);
	CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_BLOCKING) == ZZAPP_XPORT_REQ_FREE);
	cl.ignore = 0;
	cl.clock_step = 1000U;
	CHECK(zzapp_svc_dir_create("Work:next") == AAR_E_BUSY);
	CHECK(zzapp_svc_file_rename("a", "b", 0U) == AAR_E_BUSY);
	memset(&d, 0, sizeof(d));
	d.op = AAR_OP_FILE_DELETE;
	d.id = zzapp_xport_req_id(rec, ZZAPP_XPORT_REQ_BLOCKING);
	late = zzapp_xport_stats(rec)->late_dropped;
	client_post(&c, &d);
	CHECK(zzapp_svc_dir_create("Work:next") == AAR_OK);
	CHECK(zzapp_xport_stats(rec)->late_dropped == late + 1U);
	/* A stop ends the wait. */
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 2U;
	CHECK(zzapp_svc_file_set_protect("Work:z", 1U) == AAR_E_IO);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* File comments: the scripted client keeps one comment (cl.comment). */
static void test_file_comments(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	uint8_t hi[AAR_FILE_COMMENT_MAX];
	uint8_t nul[5] = { 1U, 2U, 0U, 4U, 5U };
	uint8_t out[300];
	char p255[256], p256[257];
	uint32_t n, before_get, before_set;
	unsigned i;

	reset_all();
	rec = claim(&c, &handle);
	(void)rec;
	/* 79 bytes, every one with the high bit set: native bytes, no
	 * conversion. */
	for (i = 0U; i < sizeof(hi); i++)
		hi[i] = (uint8_t)(0x81U + (i * 5U) % 126U);
	hi[0] = 0x80U;
	hi[1] = 0xffU;

	/* A full-length comment survives a set and a get unchanged; the
	 * request carries the path, a NUL and exactly those bytes. */
	CHECK(zzapp_svc_file_set_comment("Work:f", hi, 79U) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_FILE_SET_COMMENT] == 1U);
	CHECK(strcmp(cl.path, "Work:f") == 0);
	CHECK(cl.comment_set_len == 79U && memcmp(cl.comment_set, hi, 79U) == 0);
	CHECK(cl.last[AAR_OP_FILE_SET_COMMENT].buf_len == 7U + 79U);
	memset(out, 0x5a, sizeof(out));
	n = 0xdeadU;
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 96U, &n) == AAR_OK);
	CHECK(n == 79U && memcmp(out, hi, 79U) == 0 && out[79] == 0x5aU);
	CHECK(cl.last[AAR_OP_FILE_GET_COMMENT].arg[AAR_A_FILE_COMMENT_CAP] == 79U);
	CHECK(cl.last[AAR_OP_FILE_GET_COMMENT].buf_len == 79U);
	/* A caller's room beyond 79 asks for 79 on the wire. */
	memset(out, 0x5a, sizeof(out));
	CHECK(zzapp_svc_file_get_comment("Work:f", out, sizeof(out), &n) == AAR_OK);
	CHECK(n == 79U && memcmp(out, hi, 79U) == 0 && out[79] == 0x5aU);
	CHECK(cl.last[AAR_OP_FILE_GET_COMMENT].arg[AAR_A_FILE_COMMENT_CAP] == 79U);
	CHECK(strcmp(cl.path, "Work:f") == 0);

	/* A short room: the prefix, the full length, AAR_E_NOSPC, and nothing
	 * written past the room. */
	memset(out, 0x5a, sizeof(out));
	n = 0U;
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 10U, &n) == AAR_E_NOSPC);
	CHECK(n == 79U && memcmp(out, hi, 10U) == 0 && out[10] == 0x5aU);
	CHECK(cl.last[AAR_OP_FILE_GET_COMMENT].arg[AAR_A_FILE_COMMENT_CAP] == 10U);
	CHECK(cl.last[AAR_OP_FILE_GET_COMMENT].buf_len == 10U);
	memset(out, 0x5a, sizeof(out));
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 78U, &n) == AAR_E_NOSPC);
	CHECK(n == 79U && memcmp(out, hi, 78U) == 0 && out[78] == 0x5aU);
	/* A room longer than the path and shorter than the comment. */
	memset(out, 0x5a, sizeof(out));
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 1U, &n) == AAR_E_NOSPC);
	CHECK(n == 79U && out[0] == hi[0] && out[1] == 0x5aU);
	CHECK(cl.last[AAR_OP_FILE_GET_COMMENT].buf_len == 7U);	/* the path */

	/* Zero room: the length alone, with no buffer. */
	n = 7U;
	CHECK(zzapp_svc_file_get_comment("Work:f", NULL, 0U, &n) == AAR_E_NOSPC);
	CHECK(n == 79U);
	CHECK(cl.last[AAR_OP_FILE_GET_COMMENT].arg[AAR_A_FILE_COMMENT_CAP] == 0U);
	memset(out, 0x5a, sizeof(out));
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 0U, &n) == AAR_E_NOSPC);
	CHECK(n == 79U && out[0] == 0x5aU);

	/* An empty comment is a success of length 0, with or without room. */
	CHECK(zzapp_svc_file_set_comment("Work:f", NULL, 0U) == AAR_OK);
	CHECK(cl.comment_set_len == 0U && cl.last[AAR_OP_FILE_SET_COMMENT].buf_len == 7U);
	n = 9U;
	CHECK(zzapp_svc_file_get_comment("Work:f", NULL, 0U, &n) == AAR_OK && n == 0U);
	memset(out, 0x5a, sizeof(out));
	n = 9U;
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 8U, &n) == AAR_OK);
	CHECK(n == 0U && out[0] == 0x5aU);
	CHECK(zzapp_svc_file_set_comment("Work:f", out, 0U) == AAR_OK);

	/* The longest path with the longest comment fits the scratch area. */
	memset(p255, 'a', 255);
	p255[255] = '\0';
	CHECK(zzapp_svc_file_set_comment(p255, hi, 79U) == AAR_OK);
	CHECK(cl.last[AAR_OP_FILE_SET_COMMENT].buf_len == 256U + 79U);
	CHECK(strlen(cl.path) == 255U && cl.comment_len == 79U);
	CHECK(zzapp_svc_file_get_comment(p255, out, 79U, &n) == AAR_OK);
	CHECK(n == 79U && memcmp(out, hi, 79U) == 0);
	CHECK(cl.last[AAR_OP_FILE_GET_COMMENT].buf_len == 256U);

	/* Arguments are checked before the client hears of the call. */
	memset(p256, 'b', 256);
	p256[256] = '\0';
	before_get = cl.nreq[AAR_OP_FILE_GET_COMMENT];
	before_set = cl.nreq[AAR_OP_FILE_SET_COMMENT];
	CHECK(zzapp_svc_file_set_comment("Work:f", hi, 80U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_set_comment("Work:f", hi, 0xffffffffU) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_set_comment("Work:f", nul, 5U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_set_comment("Work:f", nul, 3U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_set_comment("Work:f", nul, 2U) == AAR_OK);
	CHECK(zzapp_svc_file_set_comment("Work:f", NULL, 1U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_set_comment(NULL, hi, 1U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_set_comment("", hi, 1U) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_set_comment(p256, hi, 1U) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_FILE_SET_COMMENT] == before_set + 1U);
	memset(out, 0x5a, sizeof(out));
	n = 5U;
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 8U, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_get_comment("Work:f", NULL, 8U, &n) == AAR_E_INVAL && n == 0U);
	CHECK(zzapp_svc_file_get_comment(NULL, out, 8U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_get_comment("", out, 8U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_file_get_comment(p256, out, 8U, &n) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_FILE_GET_COMMENT] == before_get && out[0] == 0x5aU);

	/* A client that does not serve the request, or refuses it, is passed
	 * through; no length and no bytes. */
	CHECK(zzapp_svc_file_set_comment("Work:f", hi, 79U) == AAR_OK);
	cl.result = AAR_E_NOSYS;
	memset(out, 0x5a, sizeof(out));
	n = 5U;
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 96U, &n) == AAR_E_NOSYS);
	CHECK(n == 0U && out[0] == 0x5aU);
	CHECK(zzapp_svc_file_set_comment("Work:f", hi, 3U) == AAR_E_NOSYS);
	cl.result = AAR_E_NOENT;
	n = 5U;
	CHECK(zzapp_svc_file_get_comment("Work:g", out, 96U, &n) == AAR_E_NOENT && n == 0U);
	CHECK(zzapp_svc_file_set_comment("Work:g", hi, 3U) == AAR_E_NOENT);
	cl.result = AAR_E_ACCES;
	CHECK(zzapp_svc_file_set_comment("Work:g", hi, 3U) == AAR_E_ACCES);
	cl.result = AAR_OK;
	CHECK(cl.comment_len == 79U);	/* a refused set changed nothing */

	/* A completion that cannot be true is a broken client: AAR_E_IO, the
	 * caller's bytes and length untouched. */
	memset(out, 0x5a, sizeof(out));
	cl.comment_lie = 1;
	cl.comment_lie_len = AAR_FILE_COMMENT_MAX + 1U;	/* more than a comment */
	n = 5U;
	CHECK(zzapp_svc_file_get_comment("Work:f", out, sizeof(out), &n) == AAR_E_IO);
	CHECK(n == 0U && out[0] == 0x5aU);
	cl.comment_lie_len = 0xffffffffU;
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 10U, &n) == AAR_E_IO);
	CHECK(n == 0U && out[0] == 0x5aU);
	/* OK with a length above the room. */
	cl.comment_ok_short = 1;
	cl.comment_lie = 0;
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 10U, &n) == AAR_E_IO);
	CHECK(n == 0U && out[0] == 0x5aU);
	cl.comment_ok_short = 0;
	/* AAR_E_NOSPC with a length that fits the room. */
	cl.result = AAR_E_NOSPC;
	cl.comment_lie = 1;
	cl.comment_lie_len = 5U;
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 10U, &n) == AAR_E_IO);
	CHECK(n == 0U && out[0] == 0x5aU);
	CHECK(zzapp_svc_file_get_comment("Work:f", NULL, 0U, &n) == AAR_E_NOSPC && n == 5U);
	cl.comment_lie_len = 0U;
	CHECK(zzapp_svc_file_get_comment("Work:f", NULL, 0U, &n) == AAR_E_IO);
	cl.result = AAR_OK;
	cl.comment_lie = 0;

	/* A stop ends the wait. */
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 2U;
	memset(out, 0x5a, sizeof(out));
	CHECK(zzapp_svc_file_get_comment("Work:f", out, 96U, &n) == AAR_E_IO);
	CHECK(n == 0U && out[0] == 0x5aU);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);

	reset_all();
	(void)claim(&c, &handle);
	cl.ignore = 1;
	cl.clock_step = 10000000U;
	CHECK(zzapp_svc_file_get_comment("Work:slow", out, sizeof(out), &n) == AAR_E_TIMEDOUT);
	CHECK(zzapp_svc_file_set_comment("Work:f", NULL, 0U) == AAR_E_BUSY);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* The clipboard the scripted client received (clip_sink, above). */

static void test_time_locale_env(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	zzapp_xport_buf_t data;
	static const uint8_t hello[] = "hello";
	char buf[64];
	char name255[256], name256[257];
	uint8_t *v;
	uint8_t *big;
	uint32_t n, before;
	int64_t us;
	aar_locale_info li;

	reset_all();
	rec = claim(&c, &handle);

	/* Time: an int64 in two words. */
	cl.time_us = 0x0000000123456789LL;
	CHECK(zzapp_svc_time_unix_us(&us) == AAR_OK && us == 0x0000000123456789LL);
	cl.time_us = -5;
	CHECK(zzapp_svc_time_unix_us(&us) == AAR_OK && us == -5);
	CHECK(zzapp_svc_time_unix_us(NULL) == AAR_E_INVAL);
	cl.result = AAR_E_NOSYS;
	us = 77;
	CHECK(zzapp_svc_time_unix_us(&us) == AAR_E_NOSYS && us == 77);
	cl.result = AAR_OK;

	/* Environment, a short value. The first request stages at most the
	 * scratch area, whatever the caller offers, so no data block is made
	 * for it. */
	cl.env_value = hello;
	cl.env_len = 5U;
	memset(buf, 'x', sizeof(buf));
	CHECK(zzapp_svc_env_get("PATH", buf, 0xffffffffU, &n) == AAR_OK);
	CHECK(n == 5U && strcmp(buf, "hello") == 0);
	CHECK(cl.nreq[AAR_OP_ENV_GET] == 1U && strcmp(cl.path, "hello") != 0);
	CHECK(cl.last[AAR_OP_ENV_GET].buf_len == ZZAPP_XPORT_SCRATCH_BYTES);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_DATA, &data) == 0);
	CHECK(zzapp_svc_env_get("PATH", buf, 64U, &n) == AAR_OK);
	CHECK(cl.last[AAR_OP_ENV_GET].buf_len == 64U);
	CHECK(zzapp_svc_env_get("PATH", buf, 6U, &n) == AAR_OK && n == 5U);
	CHECK(strcmp(buf, "hello") == 0);
	/* A value that does not fit with its NUL is AAR_E_NOSPC, the length is
	 * reported, and the caller's buffer is not touched. */
	memset(buf, 'x', sizeof(buf));
	CHECK(zzapp_svc_env_get("PATH", buf, 5U, &n) == AAR_E_NOSPC && n == 5U);
	CHECK(buf[0] == 'x');
	CHECK(zzapp_svc_env_get("PATH", buf, 3U, &n) == AAR_E_NOSPC && n == 5U);
	CHECK(zzapp_svc_env_get("PATH", NULL, 0U, &n) == AAR_E_NOSPC && n == 5U);
	CHECK(cl.last[AAR_OP_ENV_GET].buf_len == 5U);	/* the name and its NUL */
	/* Argument checks, before anything reaches the client. */
	before = cl.nreq[AAR_OP_ENV_GET];
	CHECK(zzapp_svc_env_get(NULL, buf, 8U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_env_get("", buf, 8U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_env_get("PATH", buf, 8U, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_env_get("PATH", NULL, 8U, &n) == AAR_E_INVAL);
	memset(name256, 'n', 256);
	name256[256] = '\0';
	CHECK(zzapp_svc_env_get(name256, buf, 8U, &n) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_ENV_GET] == before);
	memcpy(name255, name256, 255);
	name255[255] = '\0';
	CHECK(zzapp_svc_env_get(name255, buf, 8U, &n) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_ENV_GET] == before + 1U && strlen(cl.path) == 255U);
	cl.result = AAR_E_NOENT;
	n = 99U;
	CHECK(zzapp_svc_env_get("NOPE", buf, 8U, &n) == AAR_E_NOENT && n == 0U);
	cl.result = AAR_OK;

	/* Values beyond the scratch area: the first request learns the length,
	 * the second has room for the value and its NUL. */
	v = malloc(600000U);
	big = malloc(600000U);
	fill_pattern(v, 600000U);
	cl.env_value = v;
	cl.env_len = 5000U;
	before = cl.nreq[AAR_OP_ENV_GET];
	CHECK(zzapp_svc_env_get("BIG", (char *)big, 10000U, &n) == AAR_OK && n == 5000U);
	CHECK(cl.nreq[AAR_OP_ENV_GET] - before == 2U);
	CHECK(cl.last[AAR_OP_ENV_GET].buf_len == 5001U);
	CHECK(memcmp(big, v, 5000U) == 0 && big[5000] == 0U);
	before = cl.nreq[AAR_OP_ENV_GET];
	CHECK(zzapp_svc_env_get("BIG", (char *)big, 5000U, &n) == AAR_E_NOSPC && n == 5000U);
	CHECK(cl.nreq[AAR_OP_ENV_GET] - before == 1U);
	before = cl.nreq[AAR_OP_ENV_GET];
	CHECK(zzapp_svc_env_get("BIG", (char *)big, 5001U, &n) == AAR_OK && n == 5000U);
	CHECK(cl.nreq[AAR_OP_ENV_GET] - before == 2U && big[5000] == 0U);
	/* The largest value one request can carry is DATA_MAX - 1 bytes. */
	cl.env_len = ZZAPP_XPORT_DATA_MAX - 1U;
	before = cl.nreq[AAR_OP_ENV_GET];
	CHECK(zzapp_svc_env_get("BIG", (char *)big, 300000U, &n) == AAR_OK);
	CHECK(n == ZZAPP_XPORT_DATA_MAX - 1U && cl.nreq[AAR_OP_ENV_GET] - before == 2U);
	CHECK(cl.last[AAR_OP_ENV_GET].buf_len == ZZAPP_XPORT_DATA_MAX);
	CHECK(memcmp(big, v, n) == 0 && big[n] == 0U);
	/* One more byte cannot be carried: AAR_E_NOSPC with the full length,
	 * and nothing written, even for a caller that has room. */
	cl.env_len = ZZAPP_XPORT_DATA_MAX;
	memset(big, 0x5a, 16U);
	before = cl.nreq[AAR_OP_ENV_GET];
	CHECK(zzapp_svc_env_get("BIG", (char *)big, 400000U, &n) == AAR_E_NOSPC);
	CHECK(n == ZZAPP_XPORT_DATA_MAX && big[0] == 0x5aU);
	CHECK(cl.nreq[AAR_OP_ENV_GET] - before == 1U);
	cl.env_len = 600000U;
	CHECK(zzapp_svc_env_get("BIG", (char *)big, 0xffffffffU, &n) == AAR_E_NOSPC);
	CHECK(n == 600000U && big[0] == 0x5aU);
	free(v);
	free(big);

	/* Locale: a 64-byte record of big-endian words, unknown bits and
	 * missing NULs repaired here, the structure capped at the caller's
	 * size. */
	zzapp_put_be32(cl.locale_rec + AAR_LOCALE_REC_UTC_OFFSET_MIN, (uint32_t)-90);
	zzapp_put_be32(cl.locale_rec + AAR_LOCALE_REC_FLAGS, AAR_LOCALEF_OFFSET_KNOWN | 0x80U);
	memset(cl.locale_rec + AAR_LOCALE_REC_LANGUAGE, 'x', 32U);
	memcpy(cl.locale_rec + AAR_LOCALE_REC_COUNTRY, "GB", 2U);
	memcpy(cl.locale_rec + AAR_LOCALE_REC_DECIMAL_POINT, ",", 1U);
	memset(cl.locale_rec + AAR_LOCALE_REC_GROUP_SEPARATOR, 'y', 4U);
	memset(&li, 0xee, sizeof(li));
	li.size = sizeof(li);
	CHECK(zzapp_svc_locale_info(&li) == AAR_OK);
	CHECK(cl.last[AAR_OP_LOCALE_INFO].buf_len == AAR_LOCALE_REC_BYTES);
	CHECK(li.size == sizeof(li) && li.utc_offset_min == -90);
	CHECK(li.flags == AAR_LOCALEF_OFFSET_KNOWN);
	CHECK(strlen(li.language) == 31U && li.language[0] == 'x');
	CHECK(strcmp(li.country, "GB") == 0 && strcmp(li.decimal_point, ",") == 0);
	CHECK(strlen(li.group_separator) == 3U);
	CHECK(li.reserved[0] == 0U && li.reserved[2] == 0U);
	memset(&li, 0xee, sizeof(li));
	li.size = 4U;
	CHECK(zzapp_svc_locale_info(&li) == AAR_OK);
	CHECK(li.size == 4U && li.utc_offset_min == (int32_t)0xeeeeeeee);
	memset(&li, 0xee, sizeof(li));
	li.size = 0U;
	CHECK(zzapp_svc_locale_info(&li) == AAR_OK && li.size == 0U);
	CHECK(li.utc_offset_min == (int32_t)0xeeeeeeee && li.flags == 0xeeeeeeeeU);
	CHECK(zzapp_svc_locale_info(NULL) == AAR_E_INVAL);
	cl.result = AAR_E_ACCES;
	li.size = sizeof(li);
	CHECK(zzapp_svc_locale_info(&li) == AAR_E_ACCES && li.utc_offset_min == (int32_t)0xeeeeeeee);
	cl.result = AAR_OK;
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_clipboard(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	uint8_t *data;
	uint8_t *out;
	uint32_t n, before;

	reset_all();
	rec = claim(&c, &handle);
	(void)rec;
	data = malloc(700000U);
	out = malloc(700000U);
	fill_pattern(data, 700000U);
	cl.clip_data = data;
	cl.clip_len = 700000U;

	/* A clip larger than one chunk is read in chunks of at most
	 * ZZAPP_XPORT_DATA_MAX, the offset rising from 0. */
	memset(out, 0, 700000U);
	CHECK(zzapp_svc_clip_read(0U, AAR_CLIP_TEXT, out, 700000U, &n) == AAR_OK);
	CHECK(n == 700000U && memcmp(out, data, 700000U) == 0);
	CHECK(cl.nreq[AAR_OP_CLIP_READ] == 3U);
	CHECK(cl.clip_max_len == ZZAPP_XPORT_DATA_MAX);
	CHECK(cl.last[AAR_OP_CLIP_READ].arg[AAR_A_CLIP_OFFSET] == 2U * ZZAPP_XPORT_DATA_MAX);
	CHECK(cl.last[AAR_OP_CLIP_READ].buf_len == 700000U - 2U * ZZAPP_XPORT_DATA_MAX);
	/* A buffer that is too small: AAR_E_NOSPC, the full size, and the bytes
	 * that fit. */
	before = cl.nreq[AAR_OP_CLIP_READ];
	memset(out, 0, 2000U);
	CHECK(zzapp_svc_clip_read(255U, AAR_CLIP_IFF, out, 1000U, &n) == AAR_E_NOSPC);
	CHECK(n == 700000U && memcmp(out, data, 1000U) == 0 && out[1000] == 0U);
	CHECK(cl.nreq[AAR_OP_CLIP_READ] - before == 1U);
	CHECK(cl.last[AAR_OP_CLIP_READ].arg[AAR_A_CLIP_UNIT] == 255U);
	CHECK(cl.last[AAR_OP_CLIP_READ].arg[AAR_A_CLIP_TYPE] == AAR_CLIP_IFF);
	/* Count only: no buffer at all. */
	before = cl.nreq[AAR_OP_CLIP_READ];
	CHECK(zzapp_svc_clip_read(0U, AAR_CLIP_TEXT, NULL, 0U, &n) == AAR_E_NOSPC && n == 700000U);
	CHECK(cl.nreq[AAR_OP_CLIP_READ] - before == 1U);
	CHECK(cl.last[AAR_OP_CLIP_READ].buf == 0U && cl.last[AAR_OP_CLIP_READ].buf_len == 0U);
	/* A client that answers less than it was asked for is asked again at
	 * the new offset. */
	cl.clip_cap = 1000U;
	before = cl.nreq[AAR_OP_CLIP_READ];
	memset(out, 0, 4000U);
	CHECK(zzapp_svc_clip_read(0U, AAR_CLIP_TEXT, out, 3000U, &n) == AAR_E_NOSPC);
	CHECK(cl.nreq[AAR_OP_CLIP_READ] - before == 3U && n == 700000U);
	CHECK(memcmp(out, data, 3000U) == 0 && out[3000] == 0U);
	/* A client that stops answering bytes, or changes the clip's size under
	 * a sequence, breaks it. */
	cl.clip_stall = 1;
	CHECK(zzapp_svc_clip_read(0U, AAR_CLIP_TEXT, out, 3000U, &n) == AAR_E_IO);
	cl.clip_stall = 0;
	cl.clip_drift = 1;
	CHECK(zzapp_svc_clip_read(0U, AAR_CLIP_TEXT, out, 3000U, &n) == AAR_E_IO);
	cl.clip_drift = 0;
	cl.clip_cap = 0U;
	/* An empty clip, and the client's errors. */
	cl.clip_len = 0U;
	n = 99U;
	CHECK(zzapp_svc_clip_read(0U, AAR_CLIP_TEXT, out, 10U, &n) == AAR_OK && n == 0U);
	cl.result = AAR_E_NOENT;
	CHECK(zzapp_svc_clip_read(0U, AAR_CLIP_TEXT, out, 10U, &n) == AAR_E_NOENT && n == 0U);
	cl.result = AAR_OK;
	/* Unknown unit, unknown type, a missing buffer: nothing is sent. */
	before = cl.nreq[AAR_OP_CLIP_READ];
	CHECK(zzapp_svc_clip_read(256U, AAR_CLIP_TEXT, out, 10U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_clip_read(0U, 0U, out, 10U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_clip_read(0U, 3U, out, 10U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_clip_read(0U, AAR_CLIP_TEXT, NULL, 10U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_clip_read(0U, AAR_CLIP_TEXT, out, 10U, NULL) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_CLIP_READ] == before);

	/* Write: chunks of at most ZZAPP_XPORT_DATA_MAX, offsets rising from 0,
	 * the total in every one, and AAR_CLIPF_LAST on the final chunk only. */
	cl.clip_wr_chunks = 0U;
	cl.clip_committed = 0U;
	memset(clip_sink, 0, 700000U);
	CHECK(zzapp_svc_clip_write(3U, AAR_CLIP_TEXT, data, 600000U) == AAR_OK);
	CHECK(cl.clip_wr_chunks == 3U && cl.clip_committed == 1U);
	CHECK(cl.clip_wr_off[0] == 0U && cl.clip_wr_off[1] == ZZAPP_XPORT_DATA_MAX &&
	      cl.clip_wr_off[2] == 2U * ZZAPP_XPORT_DATA_MAX);
	CHECK(cl.clip_wr_len[0] == ZZAPP_XPORT_DATA_MAX && cl.clip_wr_len[1] == ZZAPP_XPORT_DATA_MAX);
	CHECK(cl.clip_wr_len[2] == 600000U - 2U * ZZAPP_XPORT_DATA_MAX);
	CHECK(cl.clip_wr_flags[0] == 0U && cl.clip_wr_flags[1] == 0U &&
	      cl.clip_wr_flags[2] == AAR_CLIPF_LAST);
	CHECK(cl.clip_wr_total[0] == 600000U && cl.clip_wr_total[2] == 600000U);
	CHECK(cl.last[AAR_OP_CLIP_WRITE].arg[AAR_A_CLIP_UNIT] == 3U);
	CHECK(memcmp(clip_sink, data, 600000U) == 0);
	/* Exactly one chunk is the last one. */
	cl.clip_wr_chunks = 0U;
	CHECK(zzapp_svc_clip_write(0U, AAR_CLIP_IFF, data, ZZAPP_XPORT_DATA_MAX) == AAR_OK);
	CHECK(cl.clip_wr_chunks == 1U && cl.clip_wr_flags[0] == AAR_CLIPF_LAST);
	/* An empty clip is one request, no buffer, and the last. */
	cl.clip_wr_chunks = 0U;
	CHECK(zzapp_svc_clip_write(0U, AAR_CLIP_TEXT, NULL, 0U) == AAR_OK);
	CHECK(cl.clip_wr_chunks == 1U && cl.clip_wr_flags[0] == AAR_CLIPF_LAST);
	CHECK(cl.clip_wr_len[0] == 0U && cl.clip_wr_total[0] == 0U);
	CHECK(cl.last[AAR_OP_CLIP_WRITE].buf == 0U);
	/* An error on a middle chunk ends the sequence before the last one: the
	 * client's clip is not replaced. */
	cl.clip_wr_chunks = 0U;
	cl.clip_committed = 0U;
	cl.clip_fail_chunk = 2U;
	CHECK(zzapp_svc_clip_write(0U, AAR_CLIP_TEXT, data, 600000U) == AAR_E_NOMEM);
	CHECK(cl.clip_wr_chunks == 2U && cl.clip_committed == 0U);
	CHECK(cl.clip_wr_flags[0] == 0U && cl.clip_wr_flags[1] == 0U);
	cl.clip_fail_chunk = 0U;
	/* A client that takes less than it was given breaks the sequence. */
	cl.clip_wr_chunks = 0U;
	cl.clip_take = 1U;
	CHECK(zzapp_svc_clip_write(0U, AAR_CLIP_TEXT, data, 100U) == AAR_E_IO);
	CHECK(cl.clip_wr_chunks == 1U);
	cl.clip_take = 0U;
	cl.clip_wr_chunks = 0U;
	CHECK(zzapp_svc_clip_write(256U, AAR_CLIP_TEXT, data, 10U) == AAR_E_INVAL);
	CHECK(zzapp_svc_clip_write(0U, 0U, data, 10U) == AAR_E_INVAL);
	CHECK(zzapp_svc_clip_write(0U, 3U, data, 10U) == AAR_E_INVAL);
	CHECK(zzapp_svc_clip_write(0U, AAR_CLIP_TEXT, NULL, 10U) == AAR_E_INVAL);
	CHECK(cl.clip_wr_chunks == 0U);
	free(data);
	free(out);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* ---- API 0.6: display --------------------------------------------------------------- */

#define FEATURE_CAPS (AAR_DISPCAP_WINDOW | AAR_DISPCAP_RESIZE | \
		      AAR_DISPCAP_POINTER_ABS | AAR_DISPCAP_TEXT_INPUT | \
		      AAR_DISPCAP_CLOSE_REQUEST | AAR_DISPCAP_SCALED)
#define BASE_DISPLAY_CAPS (AAR_DISPCAP_ASYNC | AAR_DISPCAP_PRESENT_FEEDBACK)

/* Client feature caps reflect the request and reply. Window and scaled
 * surfaces are the client's, never scanned out by the card. */
static void test_display_caps_v06(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	uint32_t all = AAR_DISPLAY_WINDOW | AAR_DISPLAY_RESIZABLE |
		       AAR_DISPLAY_POINTER_ABS | AAR_DISPLAY_TEXT_INPUT |
		       AAR_DISPLAY_CLOSE_REQUEST | AAR_DISPLAY_SCALE;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK | ZZAPP_CLIENT_LATEST;
	st = runtime_of(rec);
	cl.open_spare = 0x00600000U;

	/* An unknown flag bit is refused; the nine known ones are not. */
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0x200U, &s) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0x80000000U, &s) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_OPEN] == 0U);

	/* Every feature asked for and granted; runtime-owned bits and junk in
	 * the reply are not the client's to grant. */
	cl.open_caps = FEATURE_CAPS | AAR_DISPCAP_LATEST | AAR_DISPCAP_CLUT8 | 0x4000U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
				     all | AAR_DISPLAY_VSYNC | AAR_DISPLAY_LATEST, &s) == AAR_OK);
	CHECK(cl.last[AAR_OP_DISPLAY_OPEN].arg[AAR_A_DISPLAY_OPEN_FLAGS] ==
	      (all | AAR_DISPLAY_VSYNC | AAR_DISPLAY_LATEST));
	CHECK(s.caps == (BASE_DISPLAY_CAPS | FEATURE_CAPS));
	CHECK(st->display_caps == FEATURE_CAPS);
	/* Never direct scanout, never card-owned, even with a client that
	 * offers both. */
	CHECK(st->display_scanout_ack == 0U && st->display_mailbox_active == 0);
	CHECK(zzapp_display_latest() == 0);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	CHECK(st->display_caps == 0U && st->display_flags == 0U);

	/* Asked for, not granted. */
	cl.open_caps = 0U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, all, &s) == AAR_OK);
	CHECK(s.caps == BASE_DISPLAY_CAPS && st->display_caps == 0U);
	CHECK(st->display_scanout_ack == 1U);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	/* Granted, not asked for. */
	cl.open_caps = FEATURE_CAPS;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	CHECK(s.caps == BASE_DISPLAY_CAPS);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	/* A resizable window and its close gadget need the window. */
	cl.open_caps = AAR_DISPCAP_WINDOW | AAR_DISPCAP_RESIZE | AAR_DISPCAP_CLOSE_REQUEST;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_RESIZABLE |
				     AAR_DISPLAY_CLOSE_REQUEST, &s) == AAR_OK);
	CHECK(s.caps == BASE_DISPLAY_CAPS);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	cl.open_caps = AAR_DISPCAP_RESIZE | AAR_DISPCAP_CLOSE_REQUEST;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_WINDOW |
				     AAR_DISPLAY_RESIZABLE | AAR_DISPLAY_CLOSE_REQUEST, &s) == AAR_OK);
	CHECK(s.caps == BASE_DISPLAY_CAPS);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	/* Scaled alone is the client's too. */
	cl.open_caps = AAR_DISPCAP_SCALED;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_SCALE |
				     AAR_DISPLAY_LATEST, &s) == AAR_OK);
	CHECK(s.caps == (BASE_DISPLAY_CAPS | AAR_DISPCAP_SCALED));
	CHECK(st->display_scanout_ack == 0U && zzapp_display_latest() == 0);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	/* A plain screen keeps both. */
	cl.open_caps = 0U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_LATEST, &s) == AAR_OK);
	CHECK((s.caps & AAR_DISPCAP_LATEST) && zzapp_display_latest() == 1);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* A window or scaled display completes a flip on the client's reply even
 * when the reply asks for a submitted pan: the card never scans it out, so
 * there is no blank to wait for. */
static void test_display_window_flip(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	uint32_t flips;
	unsigned round;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK | ZZAPP_CLIENT_LATEST;
	st = runtime_of(rec);
	cl.open_spare = 0x00600000U;
	for (round = 0U; round < 2U; round++) {
		cl.open_caps = round == 0U ? AAR_DISPCAP_WINDOW : AAR_DISPCAP_SCALED;
		CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
					     (round == 0U ? AAR_DISPLAY_WINDOW : AAR_DISPLAY_SCALE) |
					     AAR_DISPLAY_LATEST | AAR_DISPLAY_VSYNC, &s) == AAR_OK);
		CHECK(!(s.caps & AAR_DISPCAP_LATEST));
		flips = cl.nreq[AAR_OP_DISPLAY_FLIP];
		cl.flip_flags = ZZAPP_FLIPF_SUBMITTED;
		cl.flip_front = st->display_back;
		CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
		/* It went to the client, not to a card-owned mailbox, and nothing
		 * waits for the scanout. */
		CHECK(cl.nreq[AAR_OP_DISPLAY_FLIP] == flips + 1U);
		CHECK(st->display_flip_ack == st->display_flip_gen);
		CHECK(st->display_flip_submit == 0U && st->display_mailbox_active == 0);
		CHECK(zzapp_display_flip_idle() == 1);
		/* A blank at the address the client named does not matter. */
		zzapp_services_display_vblank(st->display_flip_address);
		CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
		CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	}
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* An unscaled window's flip cleans nothing: no scanout reads the buffer the
 * client draws it from. A scaled window and a screen keep the clean of the
 * presented range. */
static void test_window_flip_skips_present_clean(void)
{
	static const struct {
		uint32_t flags, caps;
		unsigned cleans;
	} cases[] = {
		{ AAR_DISPLAY_WINDOW, AAR_DISPCAP_WINDOW, 0U },
		{ AAR_DISPLAY_WINDOW | AAR_DISPLAY_SCALE,
		  AAR_DISPCAP_WINDOW | AAR_DISPCAP_SCALED, 1U },
		{ 0U, 0U, 1U },
	};
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	unsigned i;

	for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
		reset_all();
		rec = claim(&c, &handle);
		give_space(rec);
		st = runtime_of(rec);
		cl.open_caps = cases[i].caps;
		CHECK(zzapp_svc_display_open(64U, 32U, AAR_FMT_RGB565, cases[i].flags,
					     &s) == AAR_OK);
		CHECK((st->display_caps & (AAR_DISPCAP_WINDOW | AAR_DISPCAP_SCALED)) ==
		      cases[i].caps);
		zzapp_test_present_flush_count = 0U;
		CHECK(zzapp_svc_display_flip(s.id) == AAR_OK);
		CHECK(zzapp_test_present_flush_count == cases[i].cleans);
		CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
		zzapp_services_on_app_end();
		(void)zzapp_rec_retire(rec->hdr.pid);
		(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
	}
}

/* aar_display_last_present_us: 0 until a frame is known to be shown, then the
 * time that was learnt; a submission, a timeout and an error are not it. */
static void test_display_present_time(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	aar_completion d;
	uint64_t t1, t2;
	uint32_t scan = 0U;

	/* A window: the client's reply is the presentation. */
	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK;
	st = runtime_of(rec);
	CHECK(zzapp_svc_display_last_present_us() == 0U);
	cl.open_caps = AAR_DISPCAP_WINDOW;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_WINDOW, &s) == AAR_OK);
	CHECK(zzapp_svc_display_last_present_us() == 0U);
	/* An error reply shows nothing. */
	cl.result = AAR_E_IO;
	CHECK(zzapp_svc_display_flip(1U) == AAR_E_IO);
	cl.result = AAR_OK;
	CHECK(zzapp_svc_display_last_present_us() == 0U);
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	t1 = zzapp_svc_display_last_present_us();
	CHECK(t1 > 1000000U && t1 <= fake_now);
	/* An async flip the client has not answered is not shown yet. */
	cl.ignore = 1;
	fake_now += 50000U;
	CHECK(zzapp_svc_display_flip_async(1U) == AAR_OK);
	client_service(&c);
	CHECK(zzapp_display_flip_idle() == 0);
	CHECK(zzapp_svc_display_last_present_us() == t1);
	cl.ignore = 0;
	fake_now += 50000U;
	memset(&d, 0, sizeof(d));
	d.op = AAR_OP_DISPLAY_FLIP;
	d.id = rec->xport.req[ZZAPP_XPORT_REQ_FLIP].id;
	client_post(&c, &d);
	CHECK(zzapp_display_flip_idle() == 1);
	t2 = zzapp_svc_display_last_present_us();
	CHECK(t2 >= t1 + 100000U);
	/* A new launch starts again from 0. */
	zzapp_services_on_launch();
	CHECK(zzapp_svc_display_last_present_us() == 0U);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);

	/* A screen with scanout acknowledgement: submitting is not showing. The
	 * firmware's 100 ms timeout lets the app go and is not showing either;
	 * the blank that sees the address is. */
	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK;
	st = runtime_of(rec);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	cl.flip_flags = ZZAPP_FLIPF_SUBMITTED;
	cl.no_vblank = 1;
	cl.clock_step = 30000U;
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	CHECK(st->display_flip_ack == st->display_flip_gen);
	CHECK(zzapp_svc_display_last_present_us() == 0U);
	cl.no_vblank = 0;
	cl.clock_step = 1000U;
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	t1 = zzapp_svc_display_last_present_us();
	CHECK(t1 != 0U && t1 <= fake_now);
	/* The blank itself, from the interrupt, stamps the time it ran. */
	cl.ignore = 1;
	CHECK(zzapp_svc_display_flip_async(1U) == AAR_OK);
	memset(&d, 0, sizeof(d));
	d.op = AAR_OP_DISPLAY_FLIP;
	d.id = rec->xport.req[ZZAPP_XPORT_REQ_FLIP].id;
	d.flags = ZZAPP_FLIPF_SUBMITTED;
	client_post(&c, &d);
	CHECK(zzapp_display_flip_idle() == 0);
	CHECK(zzapp_svc_display_last_present_us() == t1);
	fake_now += 16000U;
	zzapp_services_display_vblank(st->display_flip_address);
	CHECK(zzapp_svc_display_last_present_us() == fake_now);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);

	/* A card-owned (LATEST) frame is shown when the blank latches it, not
	 * when it is queued, and not when a latch is abandoned. */
	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_LATEST;
	st = runtime_of(rec);
	cl.open_spare = 0x00600000U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_LATEST, &s) == AAR_OK);
	CHECK(zzapp_display_latest() == 1);
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	CHECK(zzapp_svc_display_last_present_us() == 0U);
	CHECK(zzapp_services_display_mailbox_begin(0x00400000U, &scan) == 1);
	zzapp_services_display_mailbox_end(0);
	CHECK(zzapp_svc_display_last_present_us() == 0U);
	fake_now += 7000U;
	CHECK(zzapp_services_display_mailbox_begin(0x00400000U, &scan) == 1);
	zzapp_services_display_mailbox_end(1);
	CHECK(zzapp_svc_display_last_present_us() == fake_now);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

static void check_present(uint64_t id, uint32_t outcome, uint32_t reason)
{
	aar_present_result result = {0};

	CHECK(id != 0U);
	CHECK(zzapp_svc_display_present_poll(&result) == 1);
	CHECK(result.frame_id == id && result.outcome == outcome);
	CHECK(result.reason == reason && result.completed_us == fake_now);
}

static void test_tracked_strict_present(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	aar_present_result result;
	uint64_t ack, expired, scanned, failed, closed, stopped, rejected = 99U;
	uint64_t last;
	uint32_t shown;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	CHECK((s.caps & AAR_DISPCAP_PRESENT_FEEDBACK) != 0U);
	CHECK(zzapp_svc_display_present(s.id + 1U, 0U, &rejected) == AAR_E_INVAL);
	CHECK(rejected == 0U);
	CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_GL | AAR_PRESENT_ASYNC,
				       &rejected) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_present(s.id, 0U, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_present_poll(NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_GL, &rejected) == AAR_E_NOSYS);
	CHECK(rejected == 0U && cl.nreq[AAR_OP_DISPLAY_FLIP] == 0U);

	CHECK(zzapp_svc_display_present(s.id, 0U, &ack) == AAR_OK);
	check_present(ack, AAR_PRESENT_ACKNOWLEDGED, AAR_PRESENT_REASON_NONE);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	last = zzapp_svc_display_last_present_us();
	CHECK(last == fake_now);

	cl.flip_flags = ZZAPP_FLIPF_SUBMITTED;
	cl.no_vblank = 1;
	CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_ASYNC, &expired) == AAR_OK);
	client_service(&c);
	zzapp_services_poll();
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	CHECK(zzapp_display_flip_idle() == 0);
	shown = runtime_of(rec)->display_flip_address;
	fake_now += FLIP_ACK_TIMEOUT_US - 1U;
	zzapp_services_poll();
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	fake_now += 1U;
	zzapp_services_poll();
	check_present(expired, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_TIMEOUT);
	CHECK(zzapp_display_flip_idle() == 1);
	fake_now += 1U;
	zzapp_services_display_vblank(shown);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	CHECK(zzapp_svc_display_last_present_us() == last);

	CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_ASYNC, &scanned) == AAR_OK);
	client_service(&c);
	zzapp_services_poll();
	shown = runtime_of(rec)->display_flip_address;
	zzapp_services_display_vblank(shown + 2U);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	fake_now += 16U;
	zzapp_services_display_vblank(shown);
	check_present(scanned, AAR_PRESENT_ACKNOWLEDGED, AAR_PRESENT_REASON_NONE);
	last = zzapp_svc_display_last_present_us();
	CHECK(last == fake_now);
	zzapp_services_display_vblank(shown);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);

	cl.result = AAR_E_IO;
	CHECK(zzapp_svc_display_present(s.id, 0U, &failed) == AAR_OK);
	check_present(failed, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_BACKEND);
	CHECK(zzapp_svc_display_last_present_us() == last);
	cl.result = AAR_OK;
	CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_ASYNC, &closed) == AAR_OK);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
	/* A different live app may not collect this app's close result. */
	{
		client_t other;
		uint32_t other_handle;

		CHECK(claim(&other, &other_handle) != NULL);
		CHECK(zzapp_svc_display_present_poll(&result) == 0);
		CHECK(mbox(ZZAPP_OP_RELEASE, other_handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
		CHECK(zzapp_services_select_pid(rec->hdr.pid) == 1);
		cur_client = &c;
		cur_rec = rec;
	}
	check_present(closed, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_CANCELLED);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	CHECK(zzapp_display_flip_tracked(s.id, closed) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_ASYNC, &stopped) == AAR_OK);
	CHECK(stopped != closed && stopped != expired && stopped != ack);
	rec->host.stop_requested = 1U;
	check_present(stopped, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_CANCELLED);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void client_yield_and_poll(void)
{
	client_yield();
	zzapp_services_poll();
}

static void reply_after_feedback_timeout(void)
{
	aar_completion late = {0};

	fake_now += 7U;
	late.op = AAR_OP_DISPLAY_FLIP;
	late.id = zzapp_xport_req_id(cur_rec, ZZAPP_XPORT_REQ_FLIP);
	client_post(cur_client, &late);
}

static void test_tracked_client_reply_timeout(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	aar_present_result result;
	uint64_t id, start;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	cl.ignore = 1;
	cl.clock_step = PRESENT_FEEDBACK_TIMEOUT_US / 2U;
	cl.stop_at_yield = cl.yields + 5U;
	zzapp_services_test_set_yield(client_yield_and_poll);
	start = fake_now;
	CHECK(zzapp_svc_display_present(s.id, 0U, &id) == AAR_OK);
	CHECK(fake_now - start == PRESENT_FEEDBACK_TIMEOUT_US);
	CHECK(rec->thread.wake_reason == ZZAPP_WAKE_READY);
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	check_present(id, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_TIMEOUT);
	CHECK(zzapp_display_flip_idle() == 0);
	CHECK(zzapp_svc_display_refresh(&s) == AAR_E_BUSY);
	CHECK(zzapp_svc_display_last_present_us() == 0U);

	/* MiniGL must wait for the late confirmation even though the tracked
	 * result is already available and the swap is still submitting. */
	runtime_of(rec)->present_submitting = 1;
	zzapp_services_test_set_yield(reply_after_feedback_timeout);
	CHECK(zzapp_display_wait_flip_idle() == AAR_OK);
	runtime_of(rec)->present_submitting = 0;
	CHECK(zzapp_display_flip_idle() == 1);
	CHECK(zzapp_svc_display_last_present_us() == fake_now);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	zzapp_services_test_set_yield(client_yield_and_poll);

	/* A client that promises a pan without scanout feedback is unconfirmed. */
	cl.ignore = 0;
	cl.stop_at_yield = 0U;
	cl.clock_step = 1000U;
	cl.flip_flags = ZZAPP_FLIPF_SUBMITTED;
	cl.no_vblank = 1;
	CHECK(zzapp_svc_display_present(s.id, 0U, &id) == AAR_OK);
	check_present(id, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_BACKEND);
	CHECK(zzapp_display_flip_idle() == 1);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_tracked_latest_present(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	aar_present_result result;
	uint64_t frames[AAR_PRESENT_QUEUE_CAPACITY], next, rejected = 99U;
	uint32_t scan = 0U;
	uint32_t i;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_LATEST;
	cl.open_spare = 0x00600000U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
				     AAR_DISPLAY_LATEST, &s) == AAR_OK);
	for (i = 0U; i < AAR_PRESENT_QUEUE_CAPACITY; i++)
		CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_ASYNC, &frames[i]) == AAR_OK);
	CHECK(zzapp_svc_display_last_present_us() == 0U);
	CHECK(zzapp_svc_display_latest_dropped() == AAR_PRESENT_QUEUE_CAPACITY - 1U);
	CHECK(zzapp_svc_display_refresh(&s) == AAR_OK);
	{
		void *back = s.back;
		unsigned flushes = zzapp_test_present_flush_count;

		CHECK(zzapp_svc_display_present(s.id, 0U, &rejected) == AAR_E_BUSY);
		CHECK(rejected == 0U && zzapp_test_present_flush_count == flushes);
		CHECK(zzapp_svc_display_refresh(&s) == AAR_OK && s.back == back);
	}
	CHECK(zzapp_services_display_mailbox_begin(cl.open_front, &scan) == 1);
	zzapp_services_display_mailbox_end(0);
	/* A legacy flip may replace the last tracked frame even while full. */
	CHECK(zzapp_svc_display_flip_async(s.id) == AAR_OK);
	for (i = 0U; i < AAR_PRESENT_QUEUE_CAPACITY; i++)
		check_present(frames[i], AAR_PRESENT_REPLACED, AAR_PRESENT_REASON_NONE);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	fake_now += 16U;
	CHECK(zzapp_services_display_mailbox_begin(cl.open_front, &scan) == 1);
	zzapp_services_display_mailbox_end(1);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	CHECK(zzapp_svc_display_present(s.id, 0U, &frames[0]) == AAR_OK);
	CHECK(zzapp_services_display_mailbox_begin(cl.open_front, &scan) == 1);
	fake_now += 16U;
	zzapp_services_display_mailbox_end(1);
	CHECK(zzapp_svc_display_present(s.id, 0U, &next) == AAR_OK);
	check_present(frames[0], AAR_PRESENT_ACKNOWLEDGED, AAR_PRESENT_REASON_NONE);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	{
		uint32_t pending = runtime_of(rec)->display_mailbox_pending;

		fake_now += PRESENT_FEEDBACK_TIMEOUT_US - 1U;
		zzapp_services_poll();
		CHECK(zzapp_svc_display_present_poll(&result) == 0);
		fake_now += 1U;
		zzapp_services_poll();
		check_present(next, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_TIMEOUT);
		fake_now += 16U;
		CHECK(zzapp_services_display_mailbox_begin(cl.open_front, &scan) == 1);
		CHECK(scan == pending && pending != 0U);
		zzapp_services_display_mailbox_end(1);
		CHECK(zzapp_svc_display_present_poll(&result) == 0);
		CHECK(zzapp_svc_display_last_present_us() == fake_now);
	}
	CHECK(zzapp_svc_display_present(s.id, 0U, &next) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_DISPLAY_FLIP] == 0U);
	fake_now += 8U;
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
	check_present(next, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_CANCELLED);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static uint64_t sealed_gl_frame;

static int seal_tracked_gl(uint32_t surface_id, uint64_t frame_id)
{
	CHECK(surface_id == 1U && frame_id != 0U);
	sealed_gl_frame = frame_id;
	return AAR_OK;
}

/* Two writable pages in the card's P96 range for pixel ownership tests. */
enum { DISPLAY_PAGE = 4096 };

static uint8_t *map_display_pages(void)
{
	const uintptr_t front = 0x02000000U;
	uint8_t *pages = mmap((void *)front, 2U * DISPLAY_PAGE, PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	CHECK((uintptr_t)pages == front);
	if ((uintptr_t)pages == front)
		return pages;
	if (pages != MAP_FAILED)
		munmap(pages, 2U * DISPLAY_PAGE);
	return NULL;
}

static void test_display_render_ahead(void)
{
	const uint32_t window = AAR_DISPCAP_WINDOW | AAR_DISPCAP_RESIZE;
	const uint32_t flags = AAR_DISPLAY_WINDOW | AAR_DISPLAY_RESIZABLE;
	uint8_t *pages = map_display_pages();
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	uint64_t id;
	aar_surface s, next;

	if (!pages)
		return;
	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK;
	cl.open_front = (uint32_t)(uintptr_t)pages;
	cl.open_back = cl.open_front + DISPLAY_PAGE;
	cl.open_pitch = 128U;
	/* SPARE names the screen here, not a third drawing buffer. */
	cl.open_spare = 0x00600000U;
	cl.open_caps = window | AAR_DISPCAP_RENDER_AHEAD | AAR_DISP_REPLY_SCANOUT;
	CHECK(zzapp_svc_display_open(64U, 32U, AAR_FMT_RGB565, flags, &s) == AAR_OK);
	CHECK((s.caps & (AAR_DISPCAP_ASYNC | AAR_DISPCAP_RENDER_AHEAD)) ==
	      (AAR_DISPCAP_ASYNC | AAR_DISPCAP_RENDER_AHEAD));
	CHECK(zzapp_as_alias_phys(&rec->proc.as, (uint32_t)(uintptr_t)s.front) == cl.open_front);
	CHECK(zzapp_as_alias_phys(&rec->proc.as, (uint32_t)(uintptr_t)s.back) == cl.open_back);
	pages[DISPLAY_PAGE] = 0x11U;
	CHECK(zzapp_svc_display_flip_async(s.id) == AAR_OK);
	/* Draw into the old front while the client still owns the submitted back. */
	pages[0] = 0x22U;
	next = s;
	CHECK(zzapp_display_flip_idle() == 0);
	CHECK(zzapp_svc_display_flip_async(s.id) == AAR_E_BUSY);
	CHECK(zzapp_svc_display_refresh(&next) == AAR_E_BUSY);
	CHECK(zzapp_svc_display_resize(s.id, 32U, 16U, &next) == AAR_E_BUSY);
	client_service(&c);
	CHECK(zzapp_display_flip_idle() == 1);
	CHECK(zzapp_svc_display_refresh(&next) == AAR_OK);
	CHECK(next.front == s.back && next.back == s.front);
	CHECK(next.pitch == s.pitch && next.layout == s.layout && next.caps == s.caps);
	CHECK(pages[DISPLAY_PAGE] == 0x11U && pages[0] == 0x22U);

	/* The tracked form releases the other page on the next frame. */
	CHECK(zzapp_svc_display_present(next.id, AAR_PRESENT_ASYNC, &id) == AAR_OK);
	pages[DISPLAY_PAGE] = 0x33U;
	CHECK(zzapp_display_flip_idle() == 0);
	client_service(&c);
	CHECK(zzapp_display_flip_idle() == 1);
	check_present(id, AAR_PRESENT_ACKNOWLEDGED, AAR_PRESENT_REASON_NONE);
	CHECK(zzapp_svc_display_refresh(&next) == AAR_OK);
	CHECK(next.front == s.front && next.back == s.back);
	CHECK(pages[0] == 0x22U && pages[DISPLAY_PAGE] == 0x33U);

	/* A failed tracked copy leaves the submitted page as the back. */
	CHECK(zzapp_svc_display_present(next.id, AAR_PRESENT_ASYNC, &id) == AAR_OK);
	CHECK(zzapp_display_flip_idle() == 0);
	cl.result = AAR_E_IO;
	client_service(&c);
	cl.result = AAR_OK;
	CHECK(zzapp_display_flip_idle() == 1);
	check_present(id, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_BACKEND);
	CHECK(zzapp_svc_display_refresh(&next) == AAR_OK);
	CHECK(next.front == s.front && next.back == s.back);

	/* Each new pair needs its own grant, in either address order. */
	cl.resize_front = cl.open_back;
	cl.resize_back = cl.open_front;
	cl.resize_pitch = 64U;
	cl.open_caps = window;
	CHECK(zzapp_svc_display_resize(s.id, 32U, 16U, &next) == AAR_OK);
	CHECK(!(next.caps & AAR_DISPCAP_RENDER_AHEAD));
	cl.open_caps |= AAR_DISPCAP_RENDER_AHEAD;
	CHECK(zzapp_svc_display_resize(s.id, 32U, 32U, &next) == AAR_OK);
	CHECK(next.caps & AAR_DISPCAP_RENDER_AHEAD);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(munmap(pages, 2U * DISPLAY_PAGE) == 0);
}

static void test_display_render_ahead_refused(void)
{
	static const struct {
		uint32_t flags, caps, back, spare;
	} cases[] = {
		{ 0U, AAR_DISPCAP_WINDOW, 0x00500000U, 0U },
		{ AAR_DISPLAY_WINDOW, 0U, 0x00500000U, 0U },
		{ AAR_DISPLAY_WINDOW | AAR_DISPLAY_LATEST, AAR_DISPCAP_WINDOW, 0x00500000U, 0U },
		{ AAR_DISPLAY_WINDOW | AAR_DISPLAY_SCALE,
		  AAR_DISPCAP_WINDOW | AAR_DISPCAP_SCALED, 0x00500000U, 0U },
		{ AAR_DISPLAY_WINDOW, AAR_DISPCAP_WINDOW, 0x00500000U, 0x00600000U },
		/* The front is at 0x00400000. Distinct starts can still overlap. */
		{ AAR_DISPLAY_WINDOW, AAR_DISPCAP_WINDOW, 0x00400000U, 0U },
		{ AAR_DISPLAY_WINDOW, AAR_DISPCAP_WINDOW, 0x00480000U, 0U },
	};
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	unsigned i;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
		cl.open_caps = cases[i].caps | AAR_DISPCAP_RENDER_AHEAD;
		cl.open_back = cases[i].back;
		cl.open_spare = cases[i].spare;
		CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, cases[i].flags, &s) == AAR_OK);
		CHECK(!(s.caps & AAR_DISPCAP_RENDER_AHEAD));
		CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
	}
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_tracked_copy_precommit(void)
{
	enum { FRAME_BYTES = 512 };
	uint8_t *pages = map_display_pages();
	client_t c;
	zzapp_rec_t *rec;
	struct zzapp_service_runtime *state;
	uint32_t handle, sq_tail, next_req;
	uint64_t id = 99U;
	aar_surface s;
	aar_present_result result;

	if (!pages)
		return;
	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	state = runtime_of(rec);
	cl.open_front = (uint32_t)(uintptr_t)pages;
	cl.open_back = cl.open_front + DISPLAY_PAGE;
	cl.open_pitch = 32U;
	CHECK(zzapp_svc_display_open(16U, 16U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	/* Use the mapped test page as the firmware-owned drawing buffer. */
	state->display_back_owned = 1;
	memset(pages, 0x11, FRAME_BYTES);
	memset(pages + DISPLAY_PAGE, 0x22, FRAME_BYTES);
	next_req = rec->xport.next_id;
	rec->xport.next_id = 0U;
	CHECK(zzapp_svc_display_present(s.id, 0U, &id) == AAR_E_NOSPC);
	CHECK(id == 0U && pages[0] == 0x11U && zzapp_test_present_flush_count == 0U);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	rec->xport.next_id = next_req;

	svc_test_swap_tracked = seal_tracked_gl;
	CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_GL, &id) == AAR_OK);
	CHECK(id == sealed_gl_frame && zzapp_svc_display_present_poll(&result) == 0);

	/* The GL system worker can make progress while the owner is parked on
	 * a file. Full SQ is retryable without a copy, flush or wait mutation. */
	state->wait_kind = ZZAPP_WAIT_FILE;
	state->wait_value = 0xffffU;
	sq_tail = aar_get_be32(c.sq.tail);
	aar_put_be32(c.sq.tail, aar_get_be32(c.sq.head) + c.sq.depth);
	CHECK(zzapp_display_flip_tracked(s.id, 0U) == AAR_E_BUSY);
	CHECK(zzapp_display_flip_tracked(s.id, id) == AAR_E_BUSY);
	CHECK(state->wait_kind == ZZAPP_WAIT_FILE && state->wait_value == 0xffffU);
	CHECK(pages[0] == 0x11U && zzapp_test_present_flush_count == 0U);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	aar_put_be32(c.sq.tail, sq_tail);
	CHECK(zzapp_display_flip_tracked(s.id, id) == AAR_OK);
	CHECK(state->wait_kind == ZZAPP_WAIT_FILE && state->wait_value == 0xffffU);
	CHECK(memcmp(pages, pages + DISPLAY_PAGE, FRAME_BYTES) == 0);
	CHECK(zzapp_test_present_flush_count == 1U);
	client_service(&c);
	zzapp_services_poll();
	check_present(id, AAR_PRESENT_ACKNOWLEDGED, AAR_PRESENT_REASON_NONE);
	CHECK(cl.nreq[AAR_OP_DISPLAY_FLIP] == 1U);
	CHECK(cl.last[AAR_OP_DISPLAY_FLIP].arg[AAR_A_DISPLAY_FLIP_FLAGS] == AAR_FLIPF_ASYNC);

	CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_GL, &id) == AAR_OK);
	fake_now += 7U;
	zzapp_display_finish_tracked(id, AAR_PRESENT_REASON_CANCELLED);
	check_present(id, AAR_PRESENT_UNCONFIRMED, AAR_PRESENT_REASON_CANCELLED);
	CHECK(zzapp_svc_display_present_poll(&result) == 0);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(munmap(pages, 2U * DISPLAY_PAGE) == 0);
}

static void test_display_info_modes(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	aar_display_info di;
	aar_display_mode ms[100];
	aar_display_mode *big;
	uint32_t n, before;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);

	/* Modes need no display; the first request holds at most 42 records. */
	cl.mode_total = 100U;
	memset(ms, 0xee, sizeof(ms));
	before = cl.nreq[AAR_OP_DISPLAY_MODES];
	CHECK(zzapp_svc_display_modes(ms, 10U, &n) == AAR_E_NOSPC && n == 100U);
	CHECK(cl.nreq[AAR_OP_DISPLAY_MODES] - before == 1U);
	CHECK(cl.last[AAR_OP_DISPLAY_MODES].buf_len == 240U);
	CHECK(ms[0].width == 100U && ms[0].height == 200U && ms[0].refresh_mhz == 50000U);
	CHECK(ms[0].formats == ((1U << AAR_FMT_RGB565) | (1U << AAR_FMT_BGRA8888) | (1U << AAR_FMT_CLUT8)));
	CHECK(ms[0].flags == AAR_MODEF_PREFERRED && ms[0].reserved == 0U);
	CHECK(ms[9].width == 109U && ms[10].width == 0xeeeeeeeeU);
	/* A caller with room for them all has them all, in a second request. */
	before = cl.nreq[AAR_OP_DISPLAY_MODES];
	CHECK(zzapp_svc_display_modes(ms, 100U, &n) == AAR_OK && n == 100U);
	CHECK(cl.nreq[AAR_OP_DISPLAY_MODES] - before == 2U);
	CHECK(cl.last[AAR_OP_DISPLAY_MODES].buf_len == 2400U && ms[99].width == 199U);
	/* A huge `max` stages what the client has, never more than a data
	 * block of records. */
	big = malloc(20000U * sizeof(*big));
	cl.mode_total = 5U;
	before = cl.nreq[AAR_OP_DISPLAY_MODES];
	CHECK(zzapp_svc_display_modes(big, 20000U, &n) == AAR_OK && n == 5U);
	CHECK(cl.nreq[AAR_OP_DISPLAY_MODES] - before == 1U);
	cl.mode_total = 600U;
	before = cl.nreq[AAR_OP_DISPLAY_MODES];
	CHECK(zzapp_svc_display_modes(big, 0xffffffffU, &n) == AAR_OK && n == 600U);
	CHECK(cl.nreq[AAR_OP_DISPLAY_MODES] - before == 2U);
	CHECK(cl.last[AAR_OP_DISPLAY_MODES].buf_len == 600U * 24U && big[599].width == 699U);
	cl.mode_total = 11000U;
	cl.mode_max_len = 0U;
	CHECK(zzapp_svc_display_modes(big, 20000U, &n) == AAR_E_NOSPC && n == 11000U);
	CHECK(cl.mode_max_len == (ZZAPP_XPORT_DATA_MAX / 24U) * 24U);
	CHECK(cl.mode_max_len <= ZZAPP_XPORT_DATA_MAX);
	CHECK(big[ZZAPP_XPORT_DATA_MAX / 24U - 1U].width == 100U + ZZAPP_XPORT_DATA_MAX / 24U - 1U);
	free(big);
	/* Count only. */
	cl.mode_total = 5U;
	CHECK(zzapp_svc_display_modes(NULL, 0U, &n) == AAR_E_NOSPC && n == 5U);
	CHECK(cl.last[AAR_OP_DISPLAY_MODES].buf == 0U && cl.last[AAR_OP_DISPLAY_MODES].buf_len == 0U);
	cl.mode_total = 0U;
	CHECK(zzapp_svc_display_modes(NULL, 0U, &n) == AAR_OK && n == 0U);
	before = cl.nreq[AAR_OP_DISPLAY_MODES];
	CHECK(zzapp_svc_display_modes(NULL, 3U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_modes(ms, 3U, NULL) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_MODES] == before);

	/* Info: the surface size is the runtime's, WINDOW and SCALED are what
	 * was granted, and ACTIVE is the only bit the client adds. */
	cl.info[0] = 111U;
	cl.info[1] = 222U;
	cl.info[2] = 60000U;
	cl.info[3] = 800U;
	cl.info[4] = 600U;
	cl.info[5] = 0xffU;
	memset(&di, 0xee, sizeof(di));
	di.size = sizeof(di);
	CHECK(zzapp_svc_display_info(1U, &di) == AAR_E_INVAL);	/* no display */
	cl.open_caps = AAR_DISPCAP_WINDOW | AAR_DISPCAP_SCALED;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
				     AAR_DISPLAY_WINDOW | AAR_DISPLAY_SCALE, &s) == AAR_OK);
	CHECK(zzapp_svc_display_info(2U, &di) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_info(1U, NULL) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_INFO] == 0U);
	CHECK(zzapp_svc_display_info(1U, &di) == AAR_OK);
	CHECK(cl.last[AAR_OP_DISPLAY_INFO].arg[AAR_A_DISPLAY_ID] == 7U);
	CHECK(di.size == sizeof(di) && di.width == 640U && di.height == 480U);
	CHECK(di.refresh_mhz == 60000U && di.screen_width == 800U && di.screen_height == 600U);
	CHECK(di.flags == (AAR_DISPINFO_ACTIVE | AAR_DISPINFO_WINDOW | AAR_DISPINFO_SCALED));
	CHECK(di.reserved[0] == 0U && di.reserved[4] == 0U);
	memset(&di, 0xee, sizeof(di));
	di.size = 12U;
	CHECK(zzapp_svc_display_info(1U, &di) == AAR_OK);
	CHECK(di.size == 12U && di.height == 480U && di.refresh_mhz == 0xeeeeeeeeU);
	cl.result = AAR_E_NOSYS;
	CHECK(zzapp_svc_display_info(1U, &di) == AAR_E_NOSYS);
	cl.result = AAR_OK;
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	cl.open_caps = 0U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	di.size = sizeof(di);
	CHECK(zzapp_svc_display_info(1U, &di) == AAR_OK && di.flags == AAR_DISPINFO_ACTIVE);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

static void test_display_menu(void)
{
	static const aar_menu_entry menu[] = {
		{ .kind = AAR_MENU_TITLE, .label = "File" },
		{ .kind = AAR_MENU_ITEM, .id = 0x1234U, .label = "Caf\xc3\xa9",
		  .flags = AAR_MENU_CHECKABLE | AAR_MENU_CHECKED, .shortcut = 'c' },
		{ .kind = AAR_MENU_SEPARATOR },
		{ .kind = AAR_MENU_ITEM, .id = 0xffffU, .label = "Quit",
		  .flags = AAR_MENU_DISABLED, .shortcut = '9' },
		{ .kind = AAR_MENU_TITLE, .label = "Edit" },
		{ .kind = AAR_MENU_ITEM, .id = 5U, .label = "\xf0\x9f\x98\x80" },
	};
	static const uint8_t wire[] = {
		1, 0, 0, 0, 0, 4, 'F', 'i', 'l', 'e',
		2, 6, 0x12, 0x34, 'c', 5, 'C', 'a', 'f', 0xc3, 0xa9,
		3, 0, 0, 0, 0, 0,
		2, 1, 0xff, 0xff, '9', 4, 'Q', 'u', 'i', 't',
		1, 0, 0, 0, 0, 4, 'E', 'd', 'i', 't',
		2, 0, 0, 5, 0, 4, 0xf0, 0x9f, 0x98, 0x80,
	};
	static const struct {
		uint32_t index;
		aar_menu_entry entry;
	} bad[] = {
		{ 0U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "x" } },
		{ 1U, { .kind = AAR_MENU_TITLE, .label = "x" } },
		{ 1U, { .kind = AAR_MENU_ITEM, .label = "x" } },
		{ 1U, { .kind = AAR_MENU_ITEM, .id = 1U } },
		{ 1U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "" } },
		{ 1U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "\xc0\x80" } },
		{ 1U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "\xed\xa0\x80" } },
		{ 1U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "\xc3" } },
		{ 1U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "x", .flags = 8U } },
		{ 1U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "x",
			.flags = AAR_MENU_CHECKED } },
		{ 1U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "x", .shortcut = '*' } },
		{ 1U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "x", .reserved = {1U} } },
		{ 2U, { .kind = AAR_MENU_SEPARATOR, .label = "x" } },
		{ 3U, { .kind = AAR_MENU_ITEM, .id = 0x1234U, .label = "x" } },
		{ 3U, { .kind = AAR_MENU_ITEM, .id = 1U, .label = "x", .shortcut = 'C' } },
		{ 5U, { .kind = AAR_MENU_SEPARATOR } },
	};
	client_t c;
	zzapp_rec_t *rec;
	aar_surface s;
	aar_menu_entry entries[AAR_MENU_MAX_ENTRIES];
	aar_request *r = &cl.last[AAR_OP_DISPLAY_MENU];
	aar_event event = { .type = AAR_EV_MENU, .code = 0x1234U, .time_ms = 17U };
	aar_event out;
	char label[AAR_MENU_LABEL_MAX + 2U];
	uint32_t handle, before, i, n;
	const uint32_t count = sizeof(menu) / sizeof(menu[0]);

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	CHECK(zzapp_svc_display_set_menu(1U, NULL, 0U) == AAR_E_INVAL);
	cl.open_caps = AAR_DISPCAP_WINDOW;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
				     AAR_DISPLAY_WINDOW, &s) == AAR_OK);
	CHECK(zzapp_svc_display_set_menu(s.id + 1U, menu, count) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_set_menu(s.id, NULL, count) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_set_menu(s.id, menu, AAR_MENU_MAX_ENTRIES + 1U) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_MENU] == 0U);

	cl.yields = 0U;
	zzapp_services_test_set_yield(requester_delayed_yield);
	CHECK(zzapp_svc_display_set_menu(s.id, menu, count) == AAR_OK);
	CHECK(cl.yields == 2U && fake_now > 31000000U);
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	zzapp_services_test_set_yield(client_yield);
	CHECK(r->arg[AAR_A_DISPLAY_MENU_ID] == 7U);
	for (i = 1U; i < AAR_ENTRY_ARGS; i++)
		CHECK(r->arg[i] == 0U);
	CHECK(r->flags == 0U && r->buf != 0U && r->buf_off == 0U);
	CHECK(r->buf_len == sizeof(wire) && memcmp(cl.menu_wire, wire, sizeof(wire)) == 0);

	before = cl.nreq[AAR_OP_DISPLAY_MENU];
	for (i = 0U; i < sizeof(bad) / sizeof(bad[0]); i++) {
		memcpy(entries, menu, sizeof(menu));
		entries[bad[i].index] = bad[i].entry;
		CHECK(zzapp_svc_display_set_menu(s.id, entries, count) == AAR_E_INVAL);
	}
	CHECK(cl.nreq[AAR_OP_DISPLAY_MENU] == before);

	memset(label, 'x', sizeof(label) - 1U);
	label[sizeof(label) - 1U] = '\0';
	memcpy(entries, menu, sizeof(menu));
	entries[0].label = label;
	CHECK(zzapp_svc_display_set_menu(s.id, entries, count) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_MENU] == before);
	label[AAR_MENU_LABEL_MAX] = '\0';
	CHECK(zzapp_svc_display_set_menu(s.id, entries, count) == AAR_OK);
	CHECK(cl.menu_wire[5] == AAR_MENU_LABEL_MAX);

	for (i = 0U; i < AAR_MENU_MAX_ENTRIES; i++)
		entries[i] = (aar_menu_entry){ .id = i, .kind = AAR_MENU_ITEM,
					     .label = "abcdefghijklmnopqrstuvwxyz" };
	entries[0].kind = AAR_MENU_TITLE;
	CHECK(zzapp_svc_display_set_menu(s.id, entries, AAR_MENU_MAX_ENTRIES) == AAR_OK);
	CHECK(r->buf_len == AAR_MENU_MAX_BYTES && cl.menu_wire[AAR_MENU_MAX_BYTES - 1U] == 'z');
	entries[0].label = "abcdefghijklmnopqrstuvwxyz!";
	before = cl.nreq[AAR_OP_DISPLAY_MENU];
	CHECK(zzapp_svc_display_set_menu(s.id, entries, AAR_MENU_MAX_ENTRIES) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_MENU] == before);

	cl.result = AAR_E_NOSYS;
	CHECK(zzapp_svc_display_set_menu(s.id, menu, count) == AAR_E_NOSYS);
	cl.result = AAR_E_NOMEM;
	CHECK(zzapp_svc_display_set_menu(s.id, menu, count) == AAR_E_NOMEM);
	cl.result = AAR_OK;
	CHECK(aar_queue_post_event(&c.cq, &event, NULL, NULL) == AAR_OK);
	CHECK(zzapp_svc_display_set_menu(s.id, NULL, 0U) == AAR_OK);
	CHECK(r->arg[AAR_A_DISPLAY_MENU_ID] == 7U);
	CHECK(r->buf == 0U && r->buf_off == 0U && r->buf_len == 0U);
	CHECK(zzapp_svc_event_poll(&out, 1U, &n) == AAR_OK);
	CHECK(n == 1U && out.type == AAR_EV_MENU && out.code == event.code &&
	      out.time_ms == event.time_ms && out.dx == 0 && out.dy == 0 &&
	      out.buttons == 0U && out.reserved == 0U);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
	CHECK(zzapp_svc_display_set_menu(s.id, NULL, 0U) == AAR_E_INVAL);

	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
				     AAR_DISPLAY_WINDOW, &s) == AAR_OK);
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 1U;
	CHECK(zzapp_svc_display_set_menu(s.id, menu, count) == AAR_E_IO);
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

static void test_display_title_pointer(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	char t255[256], t256[257];
	uint32_t px[64 * 64];
	aar_pointer p;
	uint32_t before, i;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	memset(t255, 'T', 255);
	t255[255] = '\0';
	memset(t256, 'T', 256);
	t256[256] = '\0';
	CHECK(zzapp_svc_display_set_title(1U, "x") == AAR_E_INVAL);	/* no display */
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_HIDDEN, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);

	CHECK(zzapp_svc_display_set_title(1U, "My Window") == AAR_OK);
	CHECK(strcmp(cl.title, "My Window") == 0);
	CHECK(cl.last[AAR_OP_DISPLAY_TITLE].arg[AAR_A_DISPLAY_ID] == 7U);
	CHECK(cl.last[AAR_OP_DISPLAY_TITLE].buf_len == 10U);
	CHECK(zzapp_svc_display_set_title(1U, "") == AAR_OK);
	CHECK(cl.last[AAR_OP_DISPLAY_TITLE].buf_len == 1U);
	CHECK(zzapp_svc_display_set_title(1U, t255) == AAR_OK);
	CHECK(cl.last[AAR_OP_DISPLAY_TITLE].buf_len == 256U && strlen(cl.title) == 255U);
	before = cl.nreq[AAR_OP_DISPLAY_TITLE];
	CHECK(zzapp_svc_display_set_title(1U, t256) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_set_title(1U, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_set_title(2U, "x") == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_TITLE] == before);

	/* Pointer modes. The image is read only for CUSTOM. */
	before = cl.nreq[AAR_OP_DISPLAY_POINTER];
	CHECK(zzapp_svc_display_pointer(1U, 4U, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_pointer(2U, AAR_POINTER_HIDDEN, NULL) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_POINTER] == before);
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_BUSY, NULL) == AAR_OK);
	CHECK(cl.last[AAR_OP_DISPLAY_POINTER].arg[AAR_A_DISPLAY_ID] == 7U);
	CHECK(cl.last[AAR_OP_DISPLAY_POINTER].arg[AAR_A_DISPLAY_POINTER_MODE] == AAR_POINTER_BUSY);
	CHECK(cl.last[AAR_OP_DISPLAY_POINTER].buf == 0U);
	memset(&p, 0, sizeof(p));
	p.width = 99U;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_DEFAULT, &p) == AAR_OK);
	CHECK(cl.last[AAR_OP_DISPLAY_POINTER].arg[AAR_A_DISPLAY_POINTER_W] == 0U);
	for (i = 0U; i < 64U * 64U; i++)
		px[i] = 0xff000000U | i;
	before = cl.nreq[AAR_OP_DISPLAY_POINTER];
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, NULL) == AAR_E_INVAL);
	memset(&p, 0, sizeof(p));
	p.width = 2U;
	p.height = 3U;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_E_INVAL);	/* no pixels */
	p.argb = px;
	p.width = 0U;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_E_INVAL);
	p.width = 65U;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_E_INVAL);
	p.width = 2U;
	p.height = 65U;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_E_INVAL);
	p.height = 0U;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_E_INVAL);
	p.height = 3U;
	p.hot_x = -1;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_E_INVAL);
	p.hot_x = 2;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_E_INVAL);
	p.hot_x = 1;
	p.hot_y = 3;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_E_INVAL);
	p.hot_y = -1;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_POINTER] == before);
	/* A good image goes out as big-endian words. */
	p.hot_y = 2;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_OK);
	CHECK(cl.last[AAR_OP_DISPLAY_POINTER].arg[AAR_A_DISPLAY_POINTER_MODE] == AAR_POINTER_CUSTOM);
	CHECK(cl.last[AAR_OP_DISPLAY_POINTER].arg[AAR_A_DISPLAY_POINTER_W] == 2U);
	CHECK(cl.last[AAR_OP_DISPLAY_POINTER].arg[AAR_A_DISPLAY_POINTER_H] == 3U);
	CHECK(cl.last[AAR_OP_DISPLAY_POINTER].arg[AAR_A_DISPLAY_POINTER_HOT_X] == 1U);
	CHECK(cl.last[AAR_OP_DISPLAY_POINTER].arg[AAR_A_DISPLAY_POINTER_HOT_Y] == 2U);
	CHECK(cl.ptr_len == 24U && cl.ptr_words[0] == px[0] && cl.ptr_words[1] == px[1]);
	CHECK(cl.ptr_last == px[5]);
	/* The largest image, 16 KiB, through the data block. */
	p.width = 64U;
	p.height = 64U;
	p.hot_x = 63;
	p.hot_y = 63;
	CHECK(zzapp_svc_display_pointer(1U, AAR_POINTER_CUSTOM, &p) == AAR_OK);
	CHECK(cl.ptr_len == 16384U && cl.ptr_last == px[4095]);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* A window or scaled display is the client's: the request goes to the
 * client, its answers pass through, and the card's own blank, which this
 * screen does not show, never ends the wait. */
static void test_display_wait_vblank(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	uint64_t t0;
	uint64_t dt;
	unsigned round;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	st = runtime_of(rec);
	CHECK(zzapp_svc_display_wait_vblank(1000U) == AAR_E_INVAL);	/* no display */
	for (round = 0U; round < 2U; round++) {
		cl.open_caps = round == 0U ? AAR_DISPCAP_WINDOW : AAR_DISPCAP_SCALED;
		CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
					     round == 0U ? AAR_DISPLAY_WINDOW : AAR_DISPLAY_SCALE,
					     &s) == AAR_OK);
		cl.nreq[AAR_OP_DISPLAY_VBLANK] = 0U;
		CHECK(zzapp_svc_display_wait_vblank(0U) == AAR_E_INVAL);
		CHECK(cl.nreq[AAR_OP_DISPLAY_VBLANK] == 0U);
		CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_OK);
		CHECK(cl.nreq[AAR_OP_DISPLAY_VBLANK] == 1U);
		CHECK(cl.last[AAR_OP_DISPLAY_VBLANK].arg[AAR_A_DISPLAY_ID] == 7U);
		CHECK(cl.last[AAR_OP_DISPLAY_VBLANK].arg[AAR_A_DISPLAY_VBLANK_TIMEOUT_US] == 50000U);
		/* The client's own results pass through. */
		cl.vblank_result = AAR_E_TIMEDOUT;
		CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_E_TIMEDOUT);
		cl.vblank_result = AAR_E_NOSYS;
		CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_E_NOSYS);
		cl.vblank_result = AAR_E_IO;
		CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_E_IO);
		cl.vblank_result = AAR_OK;
		/* A client that never answers: AAR_E_TIMEDOUT, not before the
		 * timeout the app gave and not long after it, whatever the card's
		 * blank does meanwhile. */
		cl.vblank_silent = 1;
		cl.clock_step = 1000U;
		cl.blank_at_yield = cl.yields + 1U;
		cl.blank_addr = st->display_front;
		t0 = fake_now;
		CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_E_TIMEDOUT);
		dt = fake_now - t0;
		CHECK(dt >= 50000U && dt < 50000U + ZZAPP_VBLANK_GRACE_US + 3U * cl.clock_step);
		CHECK(st->vblank_seq == 0U && st->vblank_waiting == 0U);
		CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_BLOCKING) == ZZAPP_XPORT_REQ_FREE);
		CHECK(st->wait_kind == ZZAPP_WAIT_NONE);
		cl.blank_at_yield = 0U;
		/* The next wait is served as usual. */
		cl.vblank_silent = 0;
		CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_OK);
		/* A stop ends the wait with AAR_E_IO. */
		cl.vblank_silent = 1;
		cl.stop_at_yield = cl.yields + 2U;
		CHECK(zzapp_svc_display_wait_vblank(5000000U) == AAR_E_IO);
		CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_BLOCKING) == ZZAPP_XPORT_REQ_FREE);
		cl.vblank_silent = 0;
		cl.stop_at_yield = 0U;
		rec->host.stop_requested = 0U;
		/* Nothing here counts as a presentation. */
		CHECK(zzapp_svc_display_last_present_us() == 0U);
		CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	}
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* A display the card scans out directly is waited on natively: the blank
 * callbacks of video.c end the wait, but only a blank of this display's own
 * screen; the client is never asked. */
static void test_display_native_vblank(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	uint64_t t0;
	uint64_t dt;
	uint32_t rings;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_SCANOUT_ACK;
	st = runtime_of(rec);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	CHECK(zzapp_svc_display_wait_vblank(0U) == AAR_E_INVAL);

	/* With nobody waiting a blank costs this record nothing. */
	rings = zzapp_services_test_core1_doorbells();
	zzapp_services_display_vblank(0x00400000U);
	CHECK(st->vblank_seq == 0U && zzapp_services_test_core1_doorbells() == rings);

	/* A blank of this screen (either page of it) ends the wait, with the
	 * doorbell for the parked app; the client is not asked. */
	cl.clock_step = 1000U;
	cl.blank_at_yield = cl.yields + 3U;
	cl.blank_addr = 0x00500000U;
	CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_DISPLAY_VBLANK] == 0U);
	CHECK(st->vblank_seq == 1U && st->vblank_waiting == 0U && st->wait_kind == ZZAPP_WAIT_NONE);
	CHECK(zzapp_services_test_core1_doorbells() == rings + 1U);
	CHECK(zzapp_svc_display_last_present_us() == 0U);	/* a blank is no flip */
	zzapp_services_display_vblank(0x00400000U);	/* nobody waits again */
	CHECK(st->vblank_seq == 1U);

	/* The blank of another screen, or none, confirms nothing: the wait ends
	 * at its timeout, not before and not long after, and not as success. */
	cl.blank_at_yield = cl.yields + 1U;
	cl.blank_addr = 0x12345678U;
	t0 = fake_now;
	CHECK(zzapp_svc_display_wait_vblank(20000U) == AAR_E_TIMEDOUT);
	dt = fake_now - t0;
	CHECK(dt >= 20000U && dt < 20000U + 3U * cl.clock_step);
	cl.blank_at_yield = cl.yields + 1U;
	cl.blank_addr = 0U;
	CHECK(zzapp_svc_display_wait_vblank(20000U) == AAR_E_TIMEDOUT);
	cl.blank_at_yield = 0U;
	CHECK(zzapp_svc_display_wait_vblank(20000U) == AAR_E_TIMEDOUT);
	CHECK(st->vblank_seq == 1U && st->vblank_waiting == 0U && st->wait_kind == ZZAPP_WAIT_NONE);
	CHECK(cl.nreq[AAR_OP_DISPLAY_VBLANK] == 0U);

	/* A stop ends it; a blank that lands with the stop is reported first. */
	cl.stop_at_yield = cl.yields + 2U;
	CHECK(zzapp_svc_display_wait_vblank(5000000U) == AAR_E_IO);
	CHECK(st->vblank_waiting == 0U && st->wait_kind == ZZAPP_WAIT_NONE);
	rec->host.stop_requested = 0U;
	cl.stop_at_yield = cl.yields + 1U;
	cl.blank_at_yield = cl.yields + 1U;
	cl.blank_addr = 0x00400000U;
	CHECK(zzapp_svc_display_wait_vblank(5000000U) == AAR_OK);
	cl.blank_at_yield = 0U;
	cl.stop_at_yield = 0U;
	rec->host.stop_requested = 0U;

	/* The system pass wakes a parked waiter at the blank and not before. */
	st->vblank_waiting = 1U;
	st->wait_kind = ZZAPP_WAIT_FLIP;
	st->wait_value = st->vblank_seq;
	st->wait_deadline = 0U;
	slot_state_lock_acquire();
	set_add(&set_svc, rec->hdr.pid);
	slot_state_lock_release();
	service_test_wake_count = 0U;
	zzapp_services_poll();
	CHECK(service_test_wake_count == 0U);
	zzapp_services_display_vblank(0x12345678U);
	zzapp_services_poll();
	CHECK(service_test_wake_count == 0U);
	zzapp_services_display_vblank(0x00400000U);
	zzapp_services_poll();
	CHECK(service_test_wake_count == 1U);
	st->vblank_waiting = 0U;
	st->wait_kind = ZZAPP_WAIT_NONE;
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);

	/* A card-owned (LATEST) display: the blank the mailbox matched to its
	 * buffers counts, with or without a frame to latch; a blank whose
	 * address is not its buffers, or whose latch failed, does not. */
	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_LATEST;
	st = runtime_of(rec);
	cl.open_spare = 0x00600000U;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_LATEST, &s) == AAR_OK);
	CHECK(zzapp_display_latest() == 1);
	cl.clock_step = 1000U;
	cl.blank_mailbox = 1;
	cl.blank_addr = 0x00400000U;
	cl.blank_at_yield = cl.yields + 2U;
	CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_OK);
	CHECK(st->vblank_seq == 1U && cl.nreq[AAR_OP_DISPLAY_VBLANK] == 0U);
	cl.blank_addr = 0x09000000U;
	cl.blank_at_yield = cl.yields + 1U;
	CHECK(zzapp_svc_display_wait_vblank(20000U) == AAR_E_TIMEDOUT);
	cl.blank_mailbox = 2;
	cl.blank_addr = 0x00400000U;
	cl.blank_at_yield = cl.yields + 1U;
	CHECK(zzapp_svc_display_wait_vblank(20000U) == AAR_E_TIMEDOUT);
	CHECK(st->vblank_seq == 1U && st->vblank_waiting == 0U);
	/* A latched frame is a presentation as well as a blank. */
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	cl.blank_mailbox = 1;
	cl.blank_at_yield = cl.yields + 1U;
	CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_OK);
	CHECK(st->vblank_seq == 2U && zzapp_svc_display_last_present_us() != 0U);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* A SCALED screen whose client named a scale target for its surface
 * (REG_ZZ_AAR_SCALE_TARGET) is drawn by the card: each flip scales the app's
 * back buffer into the named rectangle and completes at once, with no flip
 * request. The bind takes the target; a window, another surface or no target
 * leaves the flips with the client. */
static int wait_blank_at(uint32_t addr, uint32_t timeout_us);

static void test_display_card_scaled(void)
{
	enum { SCREEN = 0x00900000 };
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	struct zzapp_service_runtime *st;
	struct aar_scale_target t;
	aar_present_result r;
	uint64_t id;
	unsigned flips;
	unsigned drawn;
	unsigned yields;
	unsigned i;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	st = runtime_of(rec);
	cl.clock_step = 1000U;
	memset(&t, 0, sizeof(t));
	t.src = cl.open_front;
	t.dst = SCREEN + 60U * 3840U + 2U * 160U;
	t.dst_pitch = 3840U;
	t.row_bytes = 2U * 1600U;
	t.rows = 960U;

	/* Named: card-drawn. LATEST holds as asked, PALETTE_SYNC does not. */
	CHECK(zzapp_services_scale_target(&t) == 1);
	cl.open_caps = AAR_DISPCAP_SCALED | AAR_DISPCAP_PALETTE_SYNC | AAR_DISP_REPLY_SCANOUT;
	cl.open_spare = SCREEN;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_SCALE |
				     AAR_DISPLAY_LATEST | AAR_DISPLAY_PALETTE_SYNC, &s) == AAR_OK);
	CHECK(st->display_scale.rows == 960U && st->display_scale.dst == t.dst);
	CHECK((s.caps & AAR_DISPCAP_LATEST) != 0U);
	CHECK((s.caps & AAR_DISPCAP_PALETTE_SYNC) == 0U);
	for (i = 0U; i < SCALE_TARGETS; i++)
		CHECK(scale_targets[i].rows == 0U);	/* taken */
	flips = cl.nreq[AAR_OP_DISPLAY_FLIP];
	drawn = zzapp_test_scaled_count;
	CHECK(zzapp_svc_display_flip(s.id) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_DISPLAY_FLIP] == flips);
	CHECK(zzapp_test_scaled_count == drawn + 1U);
	CHECK(zzapp_test_scaled_from == st->display_back);
	CHECK(zzapp_test_scaled_target.dst == t.dst && zzapp_test_scaled_target.rows == 960U);
	CHECK(zzapp_display_flip_idle() == 1);
	CHECK(zzapp_svc_display_last_present_us() != 0U);
	CHECK(zzapp_svc_display_flip_async(s.id) == AAR_OK);
	CHECK(zzapp_display_flip_idle() == 1 && zzapp_svc_display_refresh(&s) == AAR_OK);
	/* A tracked frame is acknowledged by the drawing. */
	CHECK(zzapp_svc_display_present(s.id, AAR_PRESENT_ASYNC, &id) == AAR_OK && id != 0U);
	CHECK(zzapp_svc_display_present_poll(&r) == 1);
	CHECK(r.frame_id == id && r.outcome == AAR_PRESENT_ACKNOWLEDGED);
	CHECK(zzapp_svc_display_present(s.id, 0U, &id) == AAR_OK && id != 0U);
	CHECK(zzapp_svc_display_present_poll(&r) == 1);
	CHECK(r.frame_id == id && r.outcome == AAR_PRESENT_ACKNOWLEDGED);
	CHECK(cl.nreq[AAR_OP_DISPLAY_FLIP] == flips);
	CHECK(zzapp_test_scaled_count == drawn + 4U);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
	CHECK(st->display_scale.rows == 0U);

	/* No target named: the client draws, as before. */
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_SCALE, &s) == AAR_OK);
	CHECK(st->display_scale.rows == 0U);
	flips = cl.nreq[AAR_OP_DISPLAY_FLIP];
	drawn = zzapp_test_scaled_count;
	CHECK(zzapp_svc_display_flip(s.id) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_DISPLAY_FLIP] == flips + 1U && zzapp_test_scaled_count == drawn);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);

	/* Another surface's target is not taken; rows 0 drops it. */
	t.src = cl.open_front + 0x1000U;
	CHECK(zzapp_services_scale_target(&t) == 1);
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_SCALE, &s) == AAR_OK);
	CHECK(st->display_scale.rows == 0U);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
	t.rows = 0U;
	CHECK(zzapp_services_scale_target(&t) == 1);
	for (i = 0U; i < SCALE_TARGETS; i++)
		CHECK(scale_targets[i].rows == 0U);

	/* A scaled window stays the client's. */
	t.src = cl.open_front;
	t.rows = 960U;
	CHECK(zzapp_services_scale_target(&t) == 1);
	cl.open_caps = AAR_DISPCAP_WINDOW | AAR_DISPCAP_SCALED;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_WINDOW |
				     AAR_DISPLAY_SCALE, &s) == AAR_OK);
	CHECK(st->display_scale.rows == 0U);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);

	/* A blocking VSYNC flip starts at a blank of the named screen, unless
	 * the app has just waited for one, and that blank serves one flip
	 * only; an async flip does not wait. */
	CHECK(zzapp_services_scale_target(&t) == 1);
	cl.open_caps = AAR_DISPCAP_SCALED | AAR_DISP_REPLY_SCANOUT;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_SCALE |
				     AAR_DISPLAY_VSYNC, &s) == AAR_OK);
	CHECK(st->display_scale.rows == 960U && st->display_source == SCREEN);
	drawn = zzapp_test_scaled_count;
	cl.blank_at_yield = cl.yields + 3U;
	cl.blank_addr = SCREEN;
	yields = cl.yields;
	CHECK(zzapp_svc_display_flip(s.id) == AAR_OK);
	CHECK(cl.yields >= yields + 3U && zzapp_test_scaled_count == drawn + 1U);
	/* Two fast flips wait for two blanks: the one the first flip waited
	 * for is not a blank the app waited for. */
	cl.blank_at_yield = cl.yields + 2U;
	yields = cl.yields;
	CHECK(zzapp_svc_display_flip(s.id) == AAR_OK);
	CHECK(cl.yields >= yields + 2U && zzapp_test_scaled_count == drawn + 2U);
	cl.blank_at_yield = 0U;
	CHECK(wait_blank_at(SCREEN, 50000U) == AAR_OK);
	yields = cl.yields;
	CHECK(zzapp_svc_display_flip(s.id) == AAR_OK);
	CHECK(cl.yields == yields && zzapp_test_scaled_count == drawn + 3U);
	/* The app's blank is used up: the next flip waits again. */
	cl.blank_at_yield = cl.yields + 2U;
	cl.blank_addr = SCREEN;
	CHECK(zzapp_svc_display_flip(s.id) == AAR_OK);
	CHECK(cl.yields >= yields + 2U && zzapp_test_scaled_count == drawn + 4U);
	cl.blank_at_yield = 0U;
	yields = cl.yields;
	CHECK(zzapp_svc_display_flip_async(s.id) == AAR_OK);
	CHECK(cl.yields == yields && zzapp_test_scaled_count == drawn + 5U);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);

	/* An Amiga reset forgets every named target. */
	CHECK(zzapp_services_scale_target(&t) == 1);
	zzapp_services_scale_targets_drop();
	for (i = 0U; i < SCALE_TARGETS; i++)
		CHECK(scale_targets[i].rows == 0U);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* One native-wait attempt with the card's blank at `addr` on the first yield. */
static int wait_blank_at(uint32_t addr, uint32_t timeout_us)
{
	int rc;

	cl.blank_at_yield = cl.yields + 1U;
	cl.blank_addr = addr;
	rc = zzapp_svc_display_wait_vblank(timeout_us);
	cl.blank_at_yield = 0U;
	return rc;
}

/* A WINDOW or SCALED display whose client names the P96 screen that owns it
 * (AAR_DISP_REPLY_SCANOUT, SPARE) is waited on natively, and only the blank
 * that scans out exactly that screen ends the wait. The name is no app
 * surface. Without the flag, or with a name outside the P96 window or equal
 * to the app's own buffers, the wait stays with the client. */
static void test_display_window_source_vblank(void)
{
	enum { SCREEN = 0x00900000, OTHER = 0x00A00000, OUTSIDE = 0x04000000 };
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s, s2;
	struct zzapp_service_runtime *st;
	uint64_t t0;
	uint64_t dt;
	unsigned round;
	unsigned bad;
	uint32_t bad_spare[4] = { 0U, OUTSIDE, 0x00400000U, 0x00100000U };

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	st = runtime_of(rec);
	cl.clock_step = 1000U;
	for (round = 0U; round < 2U; round++) {
		uint32_t caps = round == 0U ?
			(AAR_DISPCAP_WINDOW | AAR_DISPCAP_RESIZE) : AAR_DISPCAP_SCALED;
		uint32_t flags = round == 0U ?
			(AAR_DISPLAY_WINDOW | AAR_DISPLAY_RESIZABLE) : AAR_DISPLAY_SCALE;
		uint32_t seq = st->vblank_seq;

		/* Named screen: native wait, never the client. */
		cl.open_caps = caps | AAR_DISP_REPLY_SCANOUT;
		cl.open_spare = SCREEN;
		CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, flags, &s) == AAR_OK);
		CHECK(st->display_source == SCREEN);
		CHECK(st->display_spare == 0U);	/* not an app surface */
		CHECK((s.caps & AAR_DISP_REPLY_SCANOUT) == 0U);
		CHECK(st->display_scanout_ack == 0U && st->display_mailbox_active == 0);
		cl.nreq[AAR_OP_DISPLAY_VBLANK] = 0U;
		CHECK(wait_blank_at(SCREEN, 50000U) == AAR_OK);
		CHECK(st->vblank_seq == ++seq && st->vblank_waiting == 0U);
		CHECK(cl.nreq[AAR_OP_DISPLAY_VBLANK] == 0U);
		CHECK(st->wait_kind == ZZAPP_WAIT_NONE);
		/* No other scanout counts: another screen, staging memory, the
		 * app's own buffers, nothing. Each ends at the timeout. */
		{
			uint32_t wrong[5] = { OTHER, SCREEN + 0x1000U, st->display_front,
					      st->display_back, 0U };
			unsigned i;

			for (i = 0U; i < 5U; i++) {
				t0 = fake_now;
				CHECK(wait_blank_at(wrong[i], 20000U) == AAR_E_TIMEDOUT);
				dt = fake_now - t0;
				CHECK(dt >= 20000U && dt < 20000U + 3U * cl.clock_step);
			}
		}
		CHECK(st->vblank_seq == seq && st->vblank_waiting == 0U);
		CHECK(cl.nreq[AAR_OP_DISPLAY_VBLANK] == 0U);
		/* A blank with nobody waiting costs nothing. */
		zzapp_services_display_vblank(SCREEN);
		CHECK(st->vblank_seq == seq);
		/* A stop ends the wait, and a blank of the screen is no flip. */
		cl.stop_at_yield = cl.yields + 2U;
		CHECK(zzapp_svc_display_wait_vblank(5000000U) == AAR_E_IO);
		CHECK(st->vblank_waiting == 0U && st->wait_kind == ZZAPP_WAIT_NONE);
		cl.stop_at_yield = 0U;
		rec->host.stop_requested = 0U;
		zzapp_services_display_vblank(SCREEN);
		CHECK(zzapp_svc_display_last_present_us() == 0U);

		/* A resize keeps the owning screen whatever its reply carries: a
		 * flagged reply with another SPARE, then an unflagged one. */
		if (round == 0U) {
			cl.resize_front = 0x00700000U;
			cl.resize_back = 0x00800000U;
			cl.resize_pitch = 1280U;
			cl.resize_spare = OTHER;
			CHECK(zzapp_svc_display_resize(s.id, 320U, 240U, &s2) == AAR_OK);
			CHECK(st->display_source == SCREEN && st->display_spare == 0U);
			CHECK(st->display_front == 0x00700000U);
			CHECK(wait_blank_at(SCREEN, 50000U) == AAR_OK);
			CHECK(wait_blank_at(OTHER, 20000U) == AAR_E_TIMEDOUT);
			CHECK(wait_blank_at(st->display_front, 20000U) == AAR_E_TIMEDOUT);
			cl.open_caps = caps;
			cl.resize_spare = 0U;
			CHECK(zzapp_svc_display_resize(s.id, 400U, 300U, &s2) == AAR_OK);
			CHECK(st->display_source == SCREEN);
			CHECK(wait_blank_at(SCREEN, 50000U) == AAR_OK);
			CHECK(wait_blank_at(OTHER, 20000U) == AAR_E_TIMEDOUT);
			CHECK(cl.nreq[AAR_OP_DISPLAY_VBLANK] == 0U);
			cl.open_caps = caps | AAR_DISP_REPLY_SCANOUT;
		}

		/* The name goes with the display. */
		CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
		CHECK(st->display_source == 0U);
		CHECK(zzapp_svc_display_wait_vblank(1000U) == AAR_E_INVAL);

		/* Not named, or named wrongly: the client is asked, the open
		 * still works, and no native blank is accepted. A name that is
		 * not the owning screen is not an app buffer either. */
		for (bad = 0U; bad < 5U; bad++) {
			seq = st->vblank_seq;
			if (bad < 4U) {
				cl.open_caps = caps | AAR_DISP_REPLY_SCANOUT;
				cl.open_spare = bad_spare[bad];
			} else {
				cl.open_caps = caps;	/* no flag: SPARE is an app buffer */
				cl.open_spare = SCREEN;
			}
			CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, flags, &s) == AAR_OK);
			CHECK(st->display_source == 0U);
			CHECK(st->display_spare == (bad < 4U ? 0U : (uint32_t)SCREEN));
			cl.nreq[AAR_OP_DISPLAY_VBLANK] = 0U;
			cl.vblank_silent = 1;
			t0 = fake_now;
			CHECK(wait_blank_at(SCREEN, 50000U) == AAR_E_TIMEDOUT);
			dt = fake_now - t0;
			CHECK(dt >= 50000U + ZZAPP_VBLANK_GRACE_US - 3U * cl.clock_step);
			CHECK(cl.nreq[AAR_OP_DISPLAY_VBLANK] == 1U);
			CHECK(st->vblank_seq == seq);
			cl.vblank_silent = 0;
			CHECK(zzapp_svc_display_wait_vblank(50000U) == AAR_OK);
			CHECK(cl.nreq[AAR_OP_DISPLAY_VBLANK] == 2U);
			CHECK(zzapp_svc_display_close(s.id) == AAR_OK);
		}
	}

	/* A flag on a direct-scanout open is not a name: SPARE stays the
	 * app's buffer and no source is kept. */
	cl.open_caps = AAR_DISP_REPLY_SCANOUT;
	cl.open_spare = SCREEN;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, 0U, &s) == AAR_OK);
	CHECK(st->display_source == 0U && st->display_spare == (uint32_t)SCREEN);
	CHECK(zzapp_svc_display_close(s.id) == AAR_OK);

	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

static void test_display_resize(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s, s2, s3;
	struct zzapp_service_runtime *st;
	aar_completion d;
	uint32_t old_front, old_back, old_front_alias, before, close_before;
	uint32_t pal[4] = { 0x00112233U, 0x00445566U, 0x00778899U, 0x00aabbccU };

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	st = runtime_of(rec);

	/* Without the granted cap: AAR_E_NOSYS, nothing sent. */
	CHECK(zzapp_svc_display_resize(1U, 800U, 600U, &s2) == AAR_E_INVAL);	/* no display */
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565, AAR_DISPLAY_RESIZABLE, &s) == AAR_OK);
	CHECK(zzapp_svc_display_resize(1U, 800U, 600U, &s2) == AAR_E_NOSYS);
	CHECK(cl.nreq[AAR_OP_DISPLAY_RESIZE] == 0U);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);

	cl.open_caps = AAR_DISPCAP_WINDOW | AAR_DISPCAP_RESIZE;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
				     AAR_DISPLAY_WINDOW | AAR_DISPLAY_RESIZABLE, &s) == AAR_OK);
	CHECK((s.caps & AAR_DISPCAP_RESIZE) && (s.caps & AAR_DISPCAP_WINDOW));
	old_front = st->display_front;
	old_back = st->display_back;
	old_front_alias = st->display_alias[0];
	CHECK(old_front == 0x00400000U && old_back == 0x00500000U);
	CHECK(zzapp_as_alias_phys(&rec->proc.as, old_front_alias) == old_front);

	/* Arguments. */
	CHECK(zzapp_svc_display_resize(2U, 800U, 600U, &s2) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_resize(1U, 0U, 600U, &s2) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_resize(1U, 800U, 0U, &s2) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_resize(1U, AAR_DISPLAY_MAX_DIM + 1U, 600U, &s2) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_resize(1U, 800U, AAR_DISPLAY_MAX_DIM + 1U, &s2) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_resize(1U, 800U, 600U, NULL) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_RESIZE] == 0U);

	/* A flip pending. */
	cl.ignore = 1;
	CHECK(zzapp_svc_display_flip_async(1U) == AAR_OK);
	client_service(&c);
	CHECK(zzapp_svc_display_resize(1U, 800U, 600U, &s2) == AAR_E_BUSY);
	CHECK(cl.nreq[AAR_OP_DISPLAY_RESIZE] == 0U);
	cl.ignore = 0;
	memset(&d, 0, sizeof(d));
	d.op = AAR_OP_DISPLAY_FLIP;
	d.id = rec->xport.req[ZZAPP_XPORT_REQ_FLIP].id;
	client_post(&c, &d);
	CHECK(zzapp_display_flip_idle() == 1);
	old_front = st->display_front;
	old_back = st->display_back;
	old_front_alias = st->display_alias[0];

	/* The client refuses: the surface is exactly as it was. */
	cl.resize_result = AAR_E_NOMEM;
	CHECK(zzapp_svc_display_resize(1U, 800U, 600U, &s2) == AAR_E_NOMEM);
	CHECK(cl.nreq[AAR_OP_DISPLAY_RESIZE] == 1U);
	CHECK(cl.last[AAR_OP_DISPLAY_RESIZE].arg[AAR_A_DISPLAY_ID] == 7U);
	CHECK(cl.last[AAR_OP_DISPLAY_RESIZE].arg[AAR_A_DISPLAY_RESIZE_W] == 800U);
	CHECK(cl.last[AAR_OP_DISPLAY_RESIZE].arg[AAR_A_DISPLAY_RESIZE_H] == 600U);
	CHECK(st->display_bound == 1 && st->display_width == 640U && st->display_height == 480U);
	CHECK(st->display_front == old_front && st->display_back == old_back);
	CHECK(st->display_client_id == 7U && st->display_caps == (AAR_DISPCAP_WINDOW | AAR_DISPCAP_RESIZE));
	CHECK(st->display_alias[0] == old_front_alias);
	CHECK(zzapp_as_alias_phys(&rec->proc.as, old_front_alias) == 0x00400000U);
	memset(&s3, 0, sizeof(s3));
	s3.id = 1U;
	CHECK(zzapp_svc_display_refresh(&s3) == AAR_OK);
	CHECK(s3.width == 640U && s3.height == 480U && s3.pitch == 1280U);
	CHECK(s3.front == s.front || s3.front == s.back);
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);	/* still usable */
	old_front = st->display_front;
	old_back = st->display_back;
	cl.resize_result = AAR_OK;

	/* The client reallocates: the old mappings go, the new ones come, and
	 * the geometry is the reply's. */
	cl.resize_front = 0x00600000U;
	cl.resize_back = 0x00700000U;
	cl.resize_pitch = 1600U;
	CHECK(zzapp_svc_display_resize(1U, 800U, 600U, &s2) == AAR_OK);
	CHECK(s2.id == 1U && s2.width == 800U && s2.height == 600U && s2.pitch == 1600U);
	CHECK(s2.format == AAR_FMT_RGB565 && s2.layout == AAR_LAYOUT_RGB565_BE);
	CHECK((s2.caps & AAR_DISPCAP_RESIZE) && (s2.caps & AAR_DISPCAP_WINDOW));
	CHECK(s2.front != NULL && s2.back != NULL);
	CHECK(st->display_front == 0x00600000U && st->display_back == 0x00700000U);
	CHECK(st->display_width == 800U && st->display_height == 600U);
	CHECK(st->display_pitch == 1600U && st->display_bytes == 1600U * 600U);
	CHECK(st->display_client_id == 9U && st->display_id == 1U);
	CHECK(zzapp_as_alias_phys(&rec->proc.as, (uint32_t)(uintptr_t)s2.front) == 0x00600000U);
	CHECK(zzapp_as_alias_phys(&rec->proc.as, (uint32_t)(uintptr_t)s2.back) == 0x00700000U);
	/* Nothing maps the old bitmaps any more. */
	CHECK(zzapp_as_alias_phys(&rec->proc.as, old_front_alias) != old_front);
	CHECK(zzapp_as_alias_phys(&rec->proc.as, old_front_alias) != old_back);
	CHECK(st->display_flip_gen == 0U && zzapp_display_flip_idle() == 1);
	CHECK(set_display.count == 1U && st->display_bound == 1);
	cl.flip_flags = 0U;
	CHECK(zzapp_svc_display_flip(1U) == AAR_OK);
	CHECK(cl.last[AAR_OP_DISPLAY_FLIP].arg[AAR_A_DISPLAY_ID] == 9U);

	/* A reply that cannot be used leaves no display: the client is told to
	 * close its screen, nothing stays mapped. */
	close_before = cl.nreq[AAR_OP_DISPLAY_CLOSE];
	cl.resize_front = 0x0c000000U;
	CHECK(zzapp_svc_display_resize(1U, 1024U, 768U, &s3) == AAR_E_INVAL);
	CHECK(cl.nreq[AAR_OP_DISPLAY_CLOSE] == close_before + 1U);
	CHECK(cl.last[AAR_OP_DISPLAY_CLOSE].arg[0] == 9U);
	CHECK(st->display_bound == 0 && set_display.count == 0U);
	CHECK(st->display_caps == 0U && st->display_grant_bytes[0] == 0U &&
	      st->display_grant_bytes[1] == 0U);
	CHECK(zzapp_as_alias_phys(&rec->proc.as, (uint32_t)(uintptr_t)s2.front) == 0U);
	CHECK(zzapp_as_alias_phys(&rec->proc.as, (uint32_t)(uintptr_t)s2.back) == 0U);
	CHECK(zzapp_svc_display_flip(1U) == AAR_E_INVAL);
	CHECK(zzapp_svc_display_resize(1U, 800U, 600U, &s3) == AAR_E_INVAL);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);

	/* A CLUT8 screen the client replaced starts with its own colours: the
	 * app's are sent again. */
	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	st = runtime_of(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_CLUT8;
	cl.open_caps = AAR_DISPCAP_WINDOW | AAR_DISPCAP_RESIZE;
	cl.open_pitch = 320U;
	cl.open_layout = AAR_LAYOUT_CLUT8;
	CHECK(zzapp_svc_display_open(320U, 200U, AAR_FMT_CLUT8,
				     AAR_DISPLAY_WINDOW | AAR_DISPLAY_RESIZABLE, &s) == AAR_OK);
	CHECK(zzapp_svc_display_set_palette(1U, 252U, 4U, pal) == AAR_OK);
	client_service(&c);
	CHECK(cl.palette[252] == 0x00112233U);
	memset(cl.palette, 0, sizeof(cl.palette));
	before = cl.nreq[AAR_OP_DISPLAY_PALETTE];
	cl.resize_front = 0x00600000U;
	cl.resize_back = 0x00700000U;
	cl.resize_pitch = 640U;
	CHECK(zzapp_svc_display_resize(1U, 640U, 400U, &s2) == AAR_OK);
	client_service(&c);
	CHECK(cl.nreq[AAR_OP_DISPLAY_PALETTE] == before + 1U);
	CHECK(cl.last[AAR_OP_DISPLAY_PALETTE].arg[AAR_A_DISPLAY_PALETTE_FIRST] == 252U);
	CHECK(cl.last[AAR_OP_DISPLAY_PALETTE].arg[AAR_A_DISPLAY_PALETTE_COUNT] == 4U);
	CHECK(cl.palette[252] == 0x00112233U && cl.palette[255] == 0x00aabbccU && cl.palette[0] == 0U);
	(void)st;
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* The input events a display delivers only on request are not passed on
 * without the matching granted cap. */
static void test_display_event_gating(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_surface s;
	aar_event ev, out[8];
	uint32_t n;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);

#define POST_EVENT(t, cd) do { \
	memset(&ev, 0, sizeof(ev)); \
	ev.type = (t); \
	ev.code = (cd); \
	CHECK(aar_queue_post_event(&c.cq, &ev, NULL, NULL) == AAR_OK); \
} while (0)

	/* No display: a resize event means nothing. */
	POST_EVENT(AAR_EV_RESIZE, 0U);
	POST_EVENT(AAR_EV_WHEEL, 0U);
	CHECK(zzapp_svc_event_poll(out, 8U, &n) == AAR_OK);
	CHECK(n == 1U && out[0].type == AAR_EV_WHEEL);
	/* A resizable window without text input or close request. */
	cl.open_caps = AAR_DISPCAP_WINDOW | AAR_DISPCAP_RESIZE;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
				     AAR_DISPLAY_WINDOW | AAR_DISPLAY_RESIZABLE, &s) == AAR_OK);
	POST_EVENT(AAR_EV_RESIZE, 0U);
	POST_EVENT(AAR_EV_TEXT, 'a');
	POST_EVENT(AAR_EV_CLOSE_REQUEST, 0U);
	POST_EVENT(AAR_EV_ACTIVE, 1U);
	POST_EVENT(AAR_EV_MOUSE, 0U);
	CHECK(zzapp_svc_event_poll(out, 8U, &n) == AAR_OK);
	CHECK(n == 3U && out[0].type == AAR_EV_RESIZE && out[1].type == AAR_EV_ACTIVE &&
	      out[2].type == AAR_EV_MOUSE);
	CHECK(zzapp_svc_display_close(1U) == AAR_OK);
	/* Everything granted. */
	cl.open_caps = FEATURE_CAPS;
	CHECK(zzapp_svc_display_open(640U, 480U, AAR_FMT_RGB565,
				     AAR_DISPLAY_WINDOW | AAR_DISPLAY_RESIZABLE |
				     AAR_DISPLAY_TEXT_INPUT | AAR_DISPLAY_CLOSE_REQUEST, &s) == AAR_OK);
	POST_EVENT(AAR_EV_RESIZE, 0U);
	POST_EVENT(AAR_EV_TEXT, 'a');
	POST_EVENT(AAR_EV_CLOSE_REQUEST, 0U);
	CHECK(zzapp_svc_event_poll(out, 8U, &n) == AAR_OK);
	CHECK(n == 3U && out[1].type == AAR_EV_TEXT && out[2].type == AAR_EV_CLOSE_REQUEST);
#undef POST_EVENT
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(rec->hdr.pid);
	(void)mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL);
}

/* ---- Audio ----------------------------------------------------------------------------------------- */

static const struct {
	uint32_t rate;
	uint32_t frames;
} audio_grants[] = {
	{ AAR_AUDIO_RATE_22050, 8192U },
	{ AAR_AUDIO_RATE_44100, 16384U },
	{ AAR_AUDIO_RATE_48000, 16384U },
};

static zzapp_xport_buf_t check_audio_grant(zzapp_rec_t *rec, const aar_audio *a,
					  uint32_t rate, uint32_t frames)
{
	zzapp_xport_buf_t ring = { 0 };
	const uint32_t *hdr;

	CHECK(a->frames == frames && a->rate == rate && a->channels == 2U &&
	      a->flags == 0U);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, &ring) == 1);
	CHECK(ring.bytes == ZZAPP_XPORT_AUDIO_BYTES(frames));
	hdr = (const uint32_t *)ring.ptr;
	/* The ring is little-endian and the runtime fills its header. */
	if (hdr) {
		CHECK(hdr[AAR_AUDIO_RING_RATE / 4U] == rate);
		CHECK(hdr[AAR_AUDIO_RING_CHANNELS / 4U] == 2U);
		CHECK(hdr[AAR_AUDIO_RING_FORMAT / 4U] == AAR_AUDIO_FORMAT_S16LE);
		CHECK(hdr[AAR_AUDIO_RING_WRITE_FRAME / 4U] == 0U &&
		      hdr[AAR_AUDIO_RING_READ_FRAME / 4U] == 0U &&
		      hdr[AAR_AUDIO_RING_UNDERRUNS / 4U] == 0U);
	}
	CHECK((uintptr_t)a->write_frame - (uintptr_t)a->read_frame ==
	      (uintptr_t)(AAR_AUDIO_RING_WRITE_FRAME) - AAR_AUDIO_RING_READ_FRAME);
	CHECK((uintptr_t)a->samples - (uintptr_t)a->read_frame ==
	      (uintptr_t)(AAR_AUDIO_RING_HDR_BYTES) - AAR_AUDIO_RING_READ_FRAME);
	return ring;
}

static void test_audio_card(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_audio a;
	zzapp_xport_buf_t ring;
	const uint32_t *hdr;
	unsigned i;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	zzapp_test_codec_present = 0;
	CHECK(zzapp_svc_audio_open(11025U, 2U, &a) == AAR_E_INVAL);
	CHECK(zzapp_svc_audio_open(22050U, 1U, &a) == AAR_E_INVAL);
	for (i = 0U; i < sizeof(audio_grants) / sizeof(audio_grants[0]); i++) {
		CHECK(zzapp_svc_audio_open(audio_grants[i].rate, 2U, &a) == AAR_E_NOSYS);
		CHECK(!zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL));
		CHECK(rec->kernel.resources.direct_audio == 0U);
		CHECK(!(word(&c, AAR_CB_FLAGS) & AAR_CBF_AUDIO));
	}
	zzapp_test_codec_present = 1;
	CHECK(zzapp_svc_audio_open(22050U, 2U, &a) == AAR_OK);
	ring = check_audio_grant(rec, &a, AAR_AUDIO_RATE_22050, 8192U);
	hdr = (const uint32_t *)ring.ptr;
	CHECK(runtime_of(rec)->audio_open == 1 && runtime_of(rec)->audio_ahi_route == 0);
	CHECK(word(&c, AAR_CB_FLAGS) & AAR_CBF_AUDIO);
	CHECK(cl.nreq[AAR_OP_AUDIO_OPEN] == 0U);	/* the card route needs no client */
	CHECK(zzapp_svc_audio_open(22050U, 2U, &a) == AAR_E_BUSY);
	CHECK(set_core0.count == 1U);
	/* The runtime counts the underruns of the card route in the ring header
	 * (spec 8.4), little-endian next to read_frame; the app and the client
	 * read the count from there. */
	CHECK(hdr[AAR_AUDIO_RING_UNDERRUNS / 4U] == 0U);
	zzapp_services_test_audio_underrun();
	zzapp_services_test_audio_underrun();
	zzapp_services_test_audio_underrun();
	CHECK(hdr[AAR_AUDIO_RING_UNDERRUNS / 4U] == 3U);
	CHECK(hdr[AAR_AUDIO_RING_READ_FRAME / 4U] == 0U &&
	      hdr[AAR_AUDIO_RING_WRITE_FRAME / 4U] == 0U);
	/* Close returns the ring. */
	CHECK(zzapp_svc_audio_close() == AAR_OK);
	CHECK(zzapp_services_test_audio_detach_count() == 1U);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	CHECK(zzapp_svc_audio_close() == AAR_E_INVAL);
	/* Both higher rates reopen the same app with a larger, fresh ring. */
	for (i = 1U; i < sizeof(audio_grants) / sizeof(audio_grants[0]); i++) {
		CHECK(zzapp_svc_audio_open(audio_grants[i].rate, 2U, &a) == AAR_OK);
		(void)check_audio_grant(rec, &a, audio_grants[i].rate,
				       audio_grants[i].frames);
		CHECK(zzapp_svc_audio_close() == AAR_OK);
		CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	}
	CHECK(cl.nreq[AAR_OP_AUDIO_OPEN] == 0U);
	/* The platform lanes busy: no ring is taken. */
	zzapp_services_test_set_slot_busy(AUDIO_FABRIC_SLOT_MAILBOX, 1);
	zzapp_services_test_set_slot_busy(AUDIO_FABRIC_SLOT_RESERVED, 1);
	CHECK(zzapp_svc_audio_open(22050U, 2U, &a) == AAR_E_BUSY);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	zzapp_services_test_set_slot_busy(AUDIO_FABRIC_SLOT_MAILBOX, 0);
	zzapp_services_test_set_slot_busy(AUDIO_FABRIC_SLOT_RESERVED, 0);
	/* The ring is limited by the shared limit like any block. */
	zzapp_xport_set_shared_limit(rec, 0x4000U + ZZAPP_XPORT_AUDIO_BYTES(8192U));
	CHECK(zzapp_svc_audio_open(AAR_AUDIO_RATE_44100, 2U, &a) == AAR_E_NOMEM);
	CHECK(zzapp_svc_audio_open(22050U, 2U, &a) == AAR_OK);
	CHECK(a.rate == AAR_AUDIO_RATE_22050 && a.frames == 8192U);
	zzapp_xport_set_shared_limit(rec, 0U);
	/* The app ends with the stream open: the handoff is posted, core 0
	 * finishes it, and only then does the shell read IDLE. */
	zzapp_services_set_terminal(ZZAPP_END_EXIT);
	zzapp_services_on_app_end();
	CHECK(runtime_of(rec)->audio_request == AUDIO_REQUEST_CLOSE);
	CHECK(zzapp_rec_retire(rec->hdr.pid) == 0);
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_STOPPING);
	zzapp_services_poll();	/* core 1 quiesces */
	CHECK(runtime_of(rec)->audio_request == AUDIO_REQUEST_CLOSE_QUIESCED);
	zzapp_services_core0_poll();
	CHECK(runtime_of(rec)->audio_request == AUDIO_REQUEST_NONE);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_IDLE);
	/* A release requested during the handoff waits for it. */
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U);
}

static void test_audio_ahi(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_audio a;
	zzapp_xport_buf_t ring;
	unsigned i;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_AUDIO_AHI;
	zzapp_test_codec_present = 0;
	CHECK(zzapp_svc_audio_open(11025U, 2U, &a) == AAR_E_INVAL);
	for (i = 0U; i < sizeof(audio_grants) / sizeof(audio_grants[0]); i++) {
		const aar_request *req = &cl.last[AAR_OP_AUDIO_OPEN];
		uint32_t rate = audio_grants[i].rate;
		uint32_t frames = audio_grants[i].frames;

		CHECK(zzapp_svc_audio_open(rate, 2U, &a) == AAR_OK);
		ring = check_audio_grant(rec, &a, rate, frames);
		CHECK(runtime_of(rec)->audio_ahi_route == 1);
		/* The request names the ring the runtime allocated. */
		CHECK(cl.nreq[AAR_OP_AUDIO_OPEN] == i + 1U);
		CHECK(req->buf == ring.token);
		CHECK(req->buf_len == AAR_AUDIO_RING_HDR_BYTES + frames * 4U);
		CHECK(req->arg[AAR_A_AUDIO_OPEN_RATE] == rate);
		CHECK(req->arg[AAR_A_AUDIO_OPEN_CHANNELS] == 2U);
		CHECK(req->arg[AAR_A_AUDIO_OPEN_ROUTE] == AAR_AUDIO_ROUTE_AHI);
		/* Close tells the client first, then returns the ring. */
		CHECK(zzapp_svc_audio_close() == AAR_OK);
		CHECK(cl.nreq[AAR_OP_AUDIO_CLOSE] == i + 1U);
		CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	}
	/* A client that echoes a different ring is refused and nothing stays. */
	cl.ring_delta = 0x2000U;
	CHECK(zzapp_svc_audio_open(22050U, 2U, &a) == AAR_E_IO);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	CHECK(runtime_of(rec)->audio_open == 0);
	CHECK(rec->kernel.resources.direct_audio == 0U);
	/* A client that fails the open is the same. */
	cl.ring_delta = 0U;
	cl.result = AAR_E_NOSYS;
	CHECK(zzapp_svc_audio_open(22050U, 2U, &a) == AAR_E_NOSYS);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	cl.result = AAR_OK;
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(heap.live == 0U);
}

/* A lease lost with the AHI stream open: the client maps the ring and writes
 * READ_FRAME through it, so the quarantined shell keeps the ring until the
 * shell is released. A stale KICK, which the client posts without reading
 * its status, releases nothing; a request the client is answered does. */
static void test_audio_ring_kept_by_quarantine(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, pid;
	aar_audio a;

	reset_all();
	rec = claim(&c, &handle);
	pid = rec->hdr.pid;
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_AUDIO_AHI;
	rec->claim.state = ZZAPP_ST_RUNNING;
	CHECK(zzapp_svc_audio_open(AAR_AUDIO_RATE_48000, 2U, &a) == AAR_OK);
	CHECK(runtime_of(rec)->audio_ahi_route == 1);
	zzapp_services_set_terminal(ZZAPP_END_LEASE);
	zzapp_services_on_app_end();
	CHECK(runtime_of(rec)->audio_request == AUDIO_REQUEST_CLOSE);
	CHECK(zzapp_rec_retire(pid) == 0);
	zzapp_services_poll();	/* core 1 quiesces */
	zzapp_services_core0_poll();
	CHECK(runtime_of(rec)->audio_request == AUDIO_REQUEST_NONE);
	CHECK(runtime_of(rec)->audio_open == 0);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_RECLAIMED);
	CHECK(zzapp_xport_flag_test(rec, ZZAPP_XPORT_F_QUARANTINED));
	/* The app is gone and its stream is closed, but the ring stays. */
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 1);
	/* A stale doorbell tells the client nothing. */
	CHECK(mbox(ZZAPP_OP_KICK, handle, ZZAPP_KICK_CQ_POSTED, 0U, NULL, NULL) ==
	      SDK_STATUS_BAD_HANDLE);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_RECLAIMED);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 1);
	/* A stale request it is answered releases the shell and the ring. */
	CHECK(mbox(ZZAPP_OP_STOP, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U);
}

/* An AHI app that ends without closing the stream (exit, fault or a forced
 * stop) never told its client to stop reading, so the ring stays until the
 * claim is released. The card route's ring, which no client maps, goes with
 * the app. */
static void test_audio_ahi_ring_kept_when_app_ends(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_audio a;

	reset_all();
	rec = claim(&c, &handle);
	give_space(rec);
	rec->claim.client_caps = ZZAPP_CLIENT_AUDIO_AHI;
	CHECK(zzapp_svc_audio_open(22050U, 2U, &a) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_AUDIO_CLOSE] == 0U);
	zzapp_services_set_terminal(ZZAPP_END_EXIT);
	zzapp_services_on_app_end();
	CHECK(zzapp_rec_retire(rec->hdr.pid) == 0);
	zzapp_services_poll();	/* core 1 quiesces */
	zzapp_services_core0_poll();
	CHECK(runtime_of(rec)->audio_request == AUDIO_REQUEST_NONE);
	CHECK(runtime_of(rec)->audio_open == 0);
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_IDLE);
	/* No close went to the client, so the ring stays. */
	CHECK(cl.nreq[AAR_OP_AUDIO_CLOSE] == 0U);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 1);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U);
}

/* An AHI close returns the ring only once the client has answered it. A close
 * that could not be posted, whose wait ended without an answer, that the
 * client answered with an error, or that met a corrupt CQ leaves the stream
 * open and the ring with the client; the app can retry, and its end or the
 * claim's release returns the ring. */
static void ahi_open(client_t *c, zzapp_rec_t **rec, uint32_t *handle)
{
	aar_audio a;

	reset_all();
	*rec = claim(c, handle);
	give_space(*rec);
	(*rec)->claim.client_caps = ZZAPP_CLIENT_AUDIO_AHI;
	CHECK(zzapp_svc_audio_open(22050U, 2U, &a) == AAR_OK);
	CHECK(cl.nreq[AAR_OP_AUDIO_CLOSE] == 0U);
}

static void ahi_ring_kept(zzapp_rec_t *rec)
{
	CHECK(runtime_of(rec)->audio_open == 1);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 1);
}

/* The app ends with the stream still open: the ring waits for the release. */
static void ahi_end_and_release(client_t *c, zzapp_rec_t *rec, uint32_t handle)
{
	zzapp_services_set_terminal(ZZAPP_END_EXIT);
	zzapp_services_on_app_end();
	CHECK(zzapp_rec_retire(rec->hdr.pid) == 0);
	zzapp_services_poll();
	zzapp_services_core0_poll();
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 1);
	CHECK(word(c, AAR_CB_STATE) == AAR_STATE_IDLE);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U);
}

static void test_audio_ahi_close_failures(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle;
	aar_completion d;

	/* Not posted (the ids are used up): nothing is in flight, nothing held. */
	ahi_open(&c, &rec, &handle);
	rec->xport.next_id = 0U;
	CHECK(zzapp_svc_audio_close() == AAR_E_NOSPC);
	ahi_ring_kept(rec);
	CHECK(!zzapp_xport_buffer_held(rec, 0xffU));
	CHECK(cl.nreq[AAR_OP_AUDIO_CLOSE] == 0U);
	rec->xport.next_id = 0x1000U;
	CHECK(zzapp_svc_audio_close() == AAR_OK);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(heap.live == 0U);

	/* Posted, then the wait ends without an answer: the close names the ring
	 * until the client answers it, even late and with no other call. */
	ahi_open(&c, &rec, &handle);
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 2U;
	CHECK(zzapp_svc_audio_close() == AAR_E_IO);
	ahi_ring_kept(rec);
	CHECK(zzapp_xport_buffer_held(rec, ZZAPP_XPORT_NAMES_AUDIO));
	rec->host.stop_requested = 0U;
	cl.stop_at_yield = 0U;
	cl.ignore = 0;
	CHECK(zzapp_svc_audio_close() == AAR_E_BUSY);	/* nobody answered yet */
	ahi_ring_kept(rec);
	memset(&d, 0, sizeof(d));
	d.op = AAR_OP_AUDIO_CLOSE;
	d.id = rec->xport.req[ZZAPP_XPORT_REQ_BLOCKING].id;
	client_post(&c, &d);
	CHECK(zzapp_svc_audio_close() == AAR_OK);	/* the late answer is taken first */
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(heap.live == 0U);

	/* The client answers with an error: the stream stays open. */
	ahi_open(&c, &rec, &handle);
	cl.result = AAR_E_IO;
	CHECK(zzapp_svc_audio_close() == AAR_E_IO);
	ahi_ring_kept(rec);
	cl.result = AAR_OK;
	CHECK(zzapp_svc_audio_close() == AAR_OK);
	CHECK(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_AUDIO, NULL) == 0);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(heap.live == 0U);

	/* A corrupt CQ ends the wait: the ring stays, and the app's end and the
	 * claim's release return it. */
	ahi_open(&c, &rec, &handle);
	cl.ignore = 1;
	aar_put_be32(c.cq.tail, 0x1000U);
	CHECK(zzapp_svc_audio_close() == AAR_E_IO);
	ahi_ring_kept(rec);
	CHECK(zzapp_xport_buffer_held(rec, ZZAPP_XPORT_NAMES_AUDIO));
	aar_put_be32(c.cq.tail, 0U);
	zzapp_xport_flag_clear(rec, ZZAPP_XPORT_F_CORRUPT);
	cl.ignore = 0;
	ahi_end_and_release(&c, rec, handle);
}

/* ---- Lease, quarantine, reset ------------------------------------------------------------------------- */

static void test_lease_and_quarantine(void)
{
	client_t c;
	zzapp_rec_t *rec, *rec2;
	uint32_t handle, handle2, pid, newh;
	uint8_t reply[48];
	uint16_t len;

	reset_all();
	service_test_loader_begin_hook = begin_hook;
	rec = claim(&c, &handle);
	pid = rec->hdr.pid;
	/* A claim that keeps its lease counter moving is not expired. */
	aar_put_be32(c.cb + AAR_CB_LEASE_COUNTER, 1U);
	zzapp_services_expire_claims(fake_now + 20000000U);
	aar_put_be32(c.cb + AAR_CB_LEASE_COUNTER, 2U);
	zzapp_services_expire_claims(fake_now + 40000000U);
	CHECK(rec->claim.state == ZZAPP_ST_CLAIMED && latch_calls == 0U);
	/* Silent for 30 s: the claim ends, its shell is kept under a revoked
	 * handle and reads IDLE with the end reason. */
	zzapp_services_expire_claims(fake_now + 40000000U + 31000000U);
	CHECK(latch_calls == 1U);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_RECLAIMED);
	CHECK(zzapp_xport_flag_test(rec, ZZAPP_XPORT_F_QUARANTINED));
	CHECK(zzapp_rec_by_handle(handle) == NULL);
	CHECK(rec->hdr.handle != handle && rec->hdr.handle != 0U);
	newh = rec->hdr.handle;
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_IDLE);
	CHECK(word(&c, AAR_CB_END_REASON) == ZZAPP_END_LEASE);
	CHECK(heap.live == 1U);
	/* LIST reports it under its current handle. */
	CHECK(mbox(ZZAPP_OP_LIST, 0U, 0U, 0U, reply, &len) == SDK_STATUS_OK);
	CHECK(zzapp_get_be32(reply + ZZAPP_LIST_HANDLE) == newh);
	CHECK(reply[ZZAPP_LIST_REASONS + 1U] == ZZAPP_END_LEASE);
	/* A deferred load call is answered while the client's lease tick may
	 * still write the control block, so its stale reply leaves the shell;
	 * the client follows it with a RELEASE, which lets the shell go. */
	CHECK(mbox(ZZAPP_OP_LOAD_BEGIN, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_RECLAIMED && heap.live == 1U);
	CHECK(revoke_visible_calls == 0U);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U);
	CHECK(revoke_visible_calls == 1U);

	/* An administrative RELEASE with the listed handle does the same. */
	reset_all();
	rec = claim(&c, &handle);
	pid = rec->hdr.pid;
	zzapp_services_expire_claims(fake_now + 31000000U);
	newh = rec->hdr.handle;
	CHECK(mbox(ZZAPP_OP_RELEASE, newh, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_FREE && heap.live == 0U);

	/* A load in flight: cancelled and quarantined at once, the shell is held
	 * once core 1 retires it, and an old-handle request meanwhile is queued for
	 * release. */
	reset_all();
	service_test_loader_begin_hook = begin_hook;
	rec = claim(&c, &handle);
	pid = rec->hdr.pid;
	CHECK(deferred(ZZAPP_OP_LOAD_BEGIN, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(rec->claim.state == ZZAPP_ST_LOADING);
	zzapp_services_expire_claims(runtime_of(rec)->load_progress + 31000000U);
	CHECK(latch_calls == 1U);
	CHECK(zzapp_xport_flag_test(rec, ZZAPP_XPORT_F_QUARANTINED));
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_LIVE);	/* core 1 retires it */
	CHECK(rec->claim.terminal_reason == ZZAPP_END_QUARANTINED);
	CHECK(mbox(ZZAPP_OP_STOP, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(zzapp_xport_flag_test(rec, ZZAPP_XPORT_F_RELEASE_REQUESTED));
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_LIVE);
	zzapp_services_on_app_end();
	CHECK(zzapp_rec_retire(pid) == 1);	/* the retire frees it: release was asked */
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_FREE && heap.live == 0U);

	/* A running app whose lease ran out (the host ends it with the LEASE end
	 * reason): the shell is kept, quarantined, under a revoked handle; the end
	 * reason is what the client reads; the old handle's next request releases
	 * it and returns the app's own host-visible blocks. */
	reset_all();
	rec = claim(&c, &handle);
	pid = rec->hdr.pid;
	rec->claim.state = ZZAPP_ST_RUNNING;
	zzapp_services_set_terminal(ZZAPP_END_LEASE);
	zzapp_services_on_app_end();
	CHECK(zzapp_rec_retire(pid) == 0);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_RECLAIMED);
	CHECK(zzapp_xport_flag_test(rec, ZZAPP_XPORT_F_QUARANTINED));
	CHECK(zzapp_rec_by_handle(handle) == NULL && rec->hdr.handle != handle);
	CHECK(word(&c, AAR_CB_END_REASON) == ZZAPP_END_LEASE);
	CHECK(word(&c, AAR_CB_STATE) == AAR_STATE_IDLE);
	CHECK(heap.live == 1U && revoke_visible_calls == 0U);
	/* A stale KICK is posted without its status being read: it tells the
	 * client nothing and leaves the shell. */
	CHECK(mbox(ZZAPP_OP_KICK, handle, ZZAPP_KICK_CQ_POSTED, 0U, NULL, NULL) ==
	      SDK_STATUS_BAD_HANDLE);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_RECLAIMED && heap.live == 1U);
	CHECK(revoke_visible_calls == 0U);
	CHECK(mbox(ZZAPP_OP_STOP, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(zzapp_rec_state(pid) == ZZAPP_REC_FREE && heap.live == 0U);
	CHECK(revoke_visible_calls == 1U);

	/* Two claims: the quarantine of one leaves the other alone. */
	reset_all();
	rec = claim(&c, &handle);
	rec2 = claim(&c, &handle2);
	CHECK(rec != rec2);
	zzapp_services_select_pid(rec->hdr.pid);
	zzapp_services_expire_claims(fake_now + 31000000U);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_RECLAIMED &&
	      zzapp_rec_state(rec2->hdr.pid) == ZZAPP_REC_RECLAIMED);
	/* both were silent; releasing the second by its stale handle frees only it */
	CHECK(mbox(ZZAPP_OP_STOP, handle2, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(zzapp_rec_state(rec2->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_RECLAIMED);
	CHECK(heap.live == 1U);
	zzapp_services_on_reset();
	CHECK(zzapp_rec_state(rec->hdr.pid) == ZZAPP_REC_FREE && heap.live == 0U);
}

static void test_reset(void)
{
	client_t c, c2, c3;
	zzapp_rec_t *a, *b, *d;
	uint32_t ha, hb, hd;
	zzapp_rec_stats_t before, after;
	aar_audio au;

	reset_all();
	zzapp_rec_stats(&before);
	a = claim(&c, &ha);
	a->claim.state = ZZAPP_ST_RUNNING;
	give_space(a);
	CHECK(zzapp_svc_audio_open(22050U, 2U, &au) == AAR_OK);
	CHECK(zzapp_svc_console_write("x", 1U, &(uint32_t){ 0 }) == AAR_OK);
	b = claim(&c2, &hb);
	zzapp_services_expire_claims(fake_now + 31000000U);	/* b quarantined */
	d = claim(&c3, &hd);
	CHECK(heap.live >= 4U);
	CHECK(zzapp_rec_state(b->hdr.pid) == ZZAPP_REC_RECLAIMED);
	/* The host retires every record before it calls this. */
	zzapp_services_select_pid(a->hdr.pid);
	zzapp_services_set_terminal(ZZAPP_END_AMIGA_RESET);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(a->hdr.pid);
	zzapp_services_select_pid(d->hdr.pid);
	zzapp_services_on_app_end();
	(void)zzapp_rec_retire(d->hdr.pid);
	/* a's audio handoff is still owed to core 0: its shell stays. */
	zzapp_services_on_reset();
	CHECK(zzapp_rec_state(b->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(zzapp_rec_state(d->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(zzapp_rec_state(a->hdr.pid) != ZZAPP_REC_FREE);
	zzapp_services_select_pid(a->hdr.pid);
	zzapp_services_poll();
	zzapp_services_core0_poll();
	CHECK(zzapp_rec_state(a->hdr.pid) == ZZAPP_REC_FREE);
	CHECK(heap.live == 0U);
	zzapp_rec_stats(&after);
	CHECK(after.free == before.free);
	/* Every handle of before the reset is stale. */
	CHECK(mbox(ZZAPP_OP_STOP, ha, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(mbox(ZZAPP_OP_STOP, hb, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
	CHECK(mbox(ZZAPP_OP_STOP, hd, 0U, 0U, NULL, NULL) == SDK_STATUS_BAD_HANDLE);
}

/* Many claims at once: records and heap stay balanced through a churn. */
static void test_churn(void)
{
	client_t c[8];
	zzapp_rec_t *rec[8];
	uint32_t h[8], i, round;
	zzapp_rec_stats_t before, after;

	reset_all();
	zzapp_rec_stats(&before);
	for (round = 0U; round < 3U; round++) {
		for (i = 0U; i < 8U; i++)
			rec[i] = claim(&c[i], &h[i]);
		CHECK(heap.live == 8U);
		for (i = 0U; i < 8U; i++) {
			uint32_t n;

			cur_client = &c[i];
			cur_rec = rec[i];
			zzapp_services_select_pid(rec[i]->hdr.pid);
			CHECK(zzapp_svc_console_write("x", 1U, &n) == AAR_OK);
		}
		for (i = 0U; i < 8U; i++)
			CHECK(mbox(ZZAPP_OP_RELEASE, h[i], 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
		CHECK(heap.live == 0U);
		zzapp_services_poll();
		CHECK(set_svc.count == 0U && set_core0.count == 0U);
	}
	zzapp_rec_stats(&after);
	CHECK(after.free == before.free);
}

/* ---- Event counts --------------------------------------------------------------------- */

static uint32_t evw(unsigned word)
{
	return aar_get_be32(zzapp_xport_events_block() + 4U * word);
}

static void query_events(int z3, uint32_t *events, uint16_t *len)
{
	uint8_t reply[48];

	memset(reply, 0xEE, sizeof(reply));
	CHECK(zzapp_mailbox_dispatch(ZZAPP_OP_QUERY, NULL, 0U, reply, len, z3, 0U,
				     0U) == (z3 ? SDK_STATUS_OK : SDK_STATUS_UNSUPPORTED));
	*events = zzapp_get_be32(reply + ZZAPP_QUERY_EVENTS);
}

/* QUERY names the event block, and every end reason the services write moves
 * the counts of the record's group and the global count. */
static void test_events(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, before, token;
	uint16_t len;

	/* No block: the word is 0 and the reply is 48 bytes. */
	reset_all();
	CHECK(zzapp_xport_events_block() == NULL && zzapp_xport_events_token() == 0U);
	query_events(1, &token, &len);
	CHECK(token == 0U && len == ZZAPP_MAILBOX_PAYLOAD_BYTES);

	/* A block: zeroed, named by its token (a board offset), 64 bytes of
	 * words in an 8 KiB block of the heap. */
	CHECK(zzapp_xport_events_init() == 0);
	CHECK(heap.live == 1U && zzapp_xport_events_block() != NULL);
	query_events(1, &token, &len);
	CHECK(len == ZZAPP_MAILBOX_PAYLOAD_BYTES);
	CHECK(token != 0U && token == zzapp_xport_events_token());
	CHECK(map_token(token) == (void *)zzapp_xport_events_block());
	CHECK(heap.block[0].bytes == ZZAPP_EVENT_BLOCK_BYTES);
	CHECK(((uintptr_t)heap.block[0].ptr & (ZZAPP_XPORT_BLOCK_STEP - 1U)) == 0U);
	for (before = 0U; before < ZZAPP_EVENT_BYTES / 4U; before++)
		CHECK(evw(before) == 0U);
	query_events(0, &token, &len);                /* Z2: nothing */
	CHECK(token == 0U);

	/* The claim itself posts nothing; an end reason does. */
	rec = claim(&c, &handle);
	CHECK(rec && evw(0) == 0U && evw(1) == 0U);
	zzapp_services_set_terminal(ZZAPP_END_EXIT);
	CHECK(evw(0) == 1U && evw(1) == 1U && evw(2) == 0U);
	zzapp_services_set_terminal(0U);              /* a zero reason shows nothing */
	CHECK(evw(0) == 1U && evw(1) == 1U);

	/* The lease runs out on a claim that never loaded: the end reason comes
	 * with the retire. */
	reset_all();
	CHECK(zzapp_xport_events_init() == 0);
	rec = claim(&c, &handle);
	CHECK(rec && evw(0) == 0U);
	zzapp_services_expire_claims(fake_now + 31000000U);
	CHECK(word(&c, AAR_CB_END_REASON) == ZZAPP_END_LEASE);
	CHECK(evw(0) >= 1U && evw(1) == evw(0));

	/* The lease runs out during a load: the end reason is written at once. */
	reset_all();
	CHECK(zzapp_xport_events_init() == 0);
	service_test_loader_begin_hook = begin_hook;
	rec = claim(&c, &handle);
	CHECK(deferred(ZZAPP_OP_LOAD_BEGIN, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	CHECK(rec->claim.state == ZZAPP_ST_LOADING);
	before = evw(0);
	zzapp_services_expire_claims(runtime_of(rec)->load_progress + 31000000U);
	CHECK(word(&c, AAR_CB_END_REASON) == ZZAPP_END_QUARANTINED);
	CHECK(evw(0) > before && evw(1) == evw(0));

	/* The block of a test is not the next test's. */
	reset_all();
	CHECK(zzapp_xport_events_block() == NULL);
}

/* ---- AAR_GROUP_NET ------------------------------------------------------------------------ */

static aar_sockaddr net_sa4(uint32_t ip, uint16_t port)
{
	aar_sockaddr a;

	memset(&a, 0, sizeof(a));
	a.family = AAR_AF_INET;
	a.port = port;
	zzapp_put_be32(a.addr, ip);
	return a;
}

static void net_rec4(uint8_t *rec, uint32_t ip, uint16_t port)
{
	memset(rec, 0, AAR_NET_ADDR_REC_BYTES);
	zzapp_put_be16(rec + AAR_NET_ADDR_REC_FAMILY, AAR_AF_INET);
	zzapp_put_be16(rec + AAR_NET_ADDR_REC_PORT, port);
	zzapp_put_be32(rec + AAR_NET_ADDR_REC_ADDR, ip);
}

static const uint8_t net_ll6[16] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 1 };

static void net_rec6(uint8_t *rec, uint16_t port, uint32_t scope)
{
	memset(rec, 0, AAR_NET_ADDR_REC_BYTES);
	zzapp_put_be16(rec + AAR_NET_ADDR_REC_FAMILY, AAR_AF_INET6);
	zzapp_put_be16(rec + AAR_NET_ADDR_REC_PORT, port);
	zzapp_put_be32(rec + AAR_NET_ADDR_REC_SCOPE, scope);
	memcpy(rec + AAR_NET_ADDR_REC_ADDR, net_ll6, sizeof(net_ll6));
}

static int net_stream(void)
{
	return zzapp_svc_net_socket(AAR_AF_INET, AAR_SOCK_STREAM, 0U);
}

/* Network requests the client has been sent. */
static unsigned net_posted(void)
{
	unsigned op, n = 0U;

	for (op = AAR_OP_NET_SOCKET; op <= AAR_OP_NET_RESOLVE; op++)
		n += cl.nreq[op];
	return n;
}

static int net_mark(int *seen, unsigned count, int id)
{
	if (id < 0 || (unsigned)id >= count || seen[id])
		return 0;
	seen[id] = 1;
	return 1;
}
#define ARRAY_SIZE_NET(a) (sizeof(a) / sizeof((a)[0]))

/* Files and sockets share the id table: ids never collide, each kind is
 * refused with BADF by the other's calls and holds its own limit, a freed id
 * is the next one taken, and the end of the app frees them all. */
static void test_net_ids(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint32_t handle, got, v, i, posted;
	int sock[ZZAPP_SOCKET_COUNT];
	int file[ZZAPP_FD_COUNT];
	int seen[ZZAPP_FD_BASE + ZZAPP_ID_COUNT];
	aar_sockaddr a = net_sa4(0x7f000001U, 80U);
	int64_t pos;
	uint8_t buf[4] = { 0 };
	int s, f;

	reset_all();
	rec = claim(&c, &handle);
	f = zzapp_svc_file_open("Work:a.txt", AAR_FILE_READ | AAR_FILE_WRITE);
	CHECK(f == ZZAPP_FD_BASE);
	s = net_stream();
	CHECK(s >= ZZAPP_FD_BASE && s != f);
	CHECK(socket_live(runtime_of(rec), s) && !file_live(runtime_of(rec), s));
	CHECK(file_live(runtime_of(rec), f) && !socket_live(runtime_of(rec), f));

	posted = net_posted();
	CHECK(zzapp_svc_file_close(s) == AAR_E_BADF);
	CHECK(zzapp_svc_file_read(s, buf, 4U, &got) == AAR_E_BADF);
	CHECK(zzapp_svc_file_write(s, buf, 4U, &got) == AAR_E_BADF);
	CHECK(zzapp_svc_file_seek(s, 0, AAR_SEEK_SET, &pos) == AAR_E_BADF);
	CHECK(zzapp_svc_file_truncate(s, 0U) == AAR_E_BADF);
	CHECK(zzapp_svc_net_close(f) == AAR_E_BADF);
	CHECK(zzapp_svc_net_connect(f, &a) == AAR_E_BADF);
	CHECK(zzapp_svc_net_bind(f, &a) == AAR_E_BADF);
	CHECK(zzapp_svc_net_listen(f, 1U) == AAR_E_BADF);
	CHECK(zzapp_svc_net_accept(f, NULL) == AAR_E_BADF);
	CHECK(zzapp_svc_net_send(f, buf, 4U, 0U, NULL, &got) == AAR_E_BADF);
	CHECK(zzapp_svc_net_recv(f, buf, 4U, 0U, NULL, &got) == AAR_E_BADF);
	CHECK(zzapp_svc_net_shutdown(f, AAR_SHUT_RD) == AAR_E_BADF);
	CHECK(zzapp_svc_net_name(f, AAR_NAME_LOCAL, &a) == AAR_E_BADF);
	CHECK(zzapp_svc_net_set_option(f, AAR_SO_NONBLOCK, 1U) == AAR_E_BADF);
	CHECK(zzapp_svc_net_get_option(f, AAR_SO_NONBLOCK, &v) == AAR_E_BADF);
	/* Nothing went out for any of them. */
	CHECK(net_posted() == posted);

	memset(seen, 0, sizeof(seen));
	CHECK(net_mark(seen, ARRAY_SIZE_NET(seen), f));
	CHECK(net_mark(seen, ARRAY_SIZE_NET(seen), s));
	sock[0] = s;
	for (i = 1U; i < ZZAPP_SOCKET_COUNT; i++) {
		sock[i] = net_stream();
		CHECK(net_mark(seen, ARRAY_SIZE_NET(seen), sock[i]));
	}
	posted = net_posted();
	CHECK(net_stream() == AAR_E_NOMEM);
	CHECK(net_posted() == posted);
	file[0] = f;
	for (i = 1U; i < ZZAPP_FD_COUNT; i++) {
		file[i] = zzapp_svc_file_open("Work:b.txt", AAR_FILE_READ);
		CHECK(net_mark(seen, ARRAY_SIZE_NET(seen), file[i]));
	}
	CHECK(zzapp_svc_file_open("Work:c.txt", AAR_FILE_READ) == AAR_E_NOMEM);

	/* A freed id is the next one its kind takes. */
	CHECK(zzapp_svc_net_close(sock[3]) == AAR_OK);
	CHECK(zzapp_svc_net_close(sock[3]) == AAR_E_BADF);
	CHECK(net_stream() == sock[3]);
	CHECK(zzapp_svc_file_close(file[5]) == AAR_OK);
	CHECK(zzapp_svc_file_open("Work:d.txt", AAR_FILE_READ) == file[5]);
	/* The native close failing still frees the id. */
	cl.result = AAR_E_CONNRESET;
	CHECK(zzapp_svc_net_close(sock[4]) == AAR_E_CONNRESET);
	cl.result = AAR_OK;
	CHECK(zzapp_svc_net_close(sock[4]) == AAR_E_BADF);
	CHECK(net_stream() == sock[4]);
	/* A released file id can become a socket, and vice versa. */
	CHECK(zzapp_svc_file_close(f) == AAR_OK);
	CHECK(zzapp_svc_net_close(s) == AAR_OK);
	CHECK(net_stream() == f);
	CHECK(zzapp_svc_file_open("Work:d.txt", AAR_FILE_READ) == s);

	/* The app's end frees every id. */
	rec->claim.state = ZZAPP_ST_RUNNING;
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
	zzapp_services_set_terminal(ZZAPP_END_FORCED);
	zzapp_services_on_app_end();
	for (i = 0U; i < ZZAPP_ID_COUNT; i++)
		CHECK(runtime_of(rec)->file_open[i] == 0U);
	CHECK(zzapp_rec_retire(rec->hdr.pid) == 1);
}

/* The calls that name a socket: what goes in the request, which arguments are
 * refused before it goes out, and how the completion is judged. */
static void test_net_calls(void)
{
	client_t c;
	zzapp_rec_t *rec;
	const aar_request *r;
	uint32_t handle, v, i, posted;
	aar_sockaddr a, a6, got, keep;
	uint8_t want[AAR_NET_ADDR_REC_BYTES];
	int s, s2, s3;

	reset_all();
	rec = claim(&c, &handle);

	/* socket */
	CHECK(zzapp_svc_net_socket(0U, AAR_SOCK_STREAM, 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_socket(AAR_AF_INET, 0U, 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_socket(AAR_AF_INET, 3U, 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_socket(AAR_AF_INET, AAR_SOCK_STREAM, 2U) == AAR_E_INVAL);
	CHECK(net_posted() == 0U);
	s = zzapp_svc_net_socket(AAR_AF_INET6, AAR_SOCK_DGRAM, AAR_SOCKF_NONBLOCK);
	CHECK(s >= ZZAPP_FD_BASE);
	r = &cl.last[AAR_OP_NET_SOCKET];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s &&
	      r->arg[AAR_A_NET_FAMILY] == AAR_AF_INET6 &&
	      r->arg[AAR_A_NET_TYPE] == AAR_SOCK_DGRAM &&
	      r->arg[AAR_A_NET_SOCK_FLAGS] == AAR_SOCKF_NONBLOCK &&
	      r->flags == 0U && r->buf == 0U);
	/* A refusal gives the id back; a result no call returns retires it. */
	cl.result = AAR_E_NOSYS;
	CHECK(zzapp_svc_net_socket(AAR_AF_INET6, AAR_SOCK_STREAM, 0U) == AAR_E_NOSYS);
	cl.result = AAR_OK;
	s2 = net_stream();
	CHECK(s2 == s + 1);
	cl.result = 1;
	CHECK(net_stream() == AAR_E_IO);
	cl.result = AAR_E_NOHOST - 1;
	CHECK(net_stream() == AAR_E_IO);
	cl.result = AAR_OK;
	CHECK(runtime_of(rec)->file_open[s + 2 - ZZAPP_FD_BASE] == 2U);
	CHECK(runtime_of(rec)->file_open[s + 3 - ZZAPP_FD_BASE] == 2U);
	s3 = net_stream();
	CHECK(s3 == s + 4);
	CHECK(zzapp_svc_net_close(s + 2) == AAR_E_BADF);

	/* connect and bind carry the address record, big-endian. */
	a = net_sa4(0x0a000001U, 8080U);
	CHECK(zzapp_svc_net_connect(s2, &a) == AAR_OK);
	r = &cl.last[AAR_OP_NET_CONNECT];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s2 && r->flags == 0U &&
	      r->buf_len == AAR_NET_ADDR_REC_BYTES);
	net_rec4(want, 0x0a000001U, 8080U);
	CHECK(memcmp(cl.net_rec_in, want, sizeof(want)) == 0);
	memset(&a6, 0, sizeof(a6));
	a6.family = AAR_AF_INET6;
	a6.port = 443U;
	a6.scope_id = 5U;
	memcpy(a6.addr, net_ll6, sizeof(net_ll6));
	CHECK(zzapp_svc_net_bind(s2, &a6) == AAR_OK);
	CHECK(cl.last[AAR_OP_NET_BIND].arg[AAR_A_NET_ID] == (uint32_t)s2);
	net_rec6(want, 443U, 5U);
	CHECK(memcmp(cl.net_rec_in, want, sizeof(want)) == 0);
	/* An IPv4 address sends zeros after its four bytes and no scope. */
	a = net_sa4(0x0a000001U, 8080U);
	memset(a.addr + 4, 0x55, 12);
	a.scope_id = 9U;
	CHECK(zzapp_svc_net_connect(s2, &a) == AAR_OK);
	net_rec4(want, 0x0a000001U, 8080U);
	CHECK(memcmp(cl.net_rec_in, want, sizeof(want)) == 0);
	posted = net_posted();
	CHECK(zzapp_svc_net_connect(s2, NULL) == AAR_E_INVAL);
	a.family = 0U;
	CHECK(zzapp_svc_net_connect(s2, &a) == AAR_E_INVAL);
	a.family = 7U;
	CHECK(zzapp_svc_net_bind(s2, &a) == AAR_E_INVAL);
	a.family = AAR_AF_INET;
	CHECK(zzapp_svc_net_connect(s2 + 100, &a) == AAR_E_BADF);
	CHECK(net_posted() == posted);
	for (i = 0U; i < 11U; i++) {
		cl.result = AAR_E_AGAIN - (int32_t)i;
		CHECK(zzapp_svc_net_connect(s2, &a) == AAR_E_AGAIN - (int32_t)i);
	}
	cl.result = 3;
	CHECK(zzapp_svc_net_connect(s2, &a) == AAR_E_IO);
	cl.result = AAR_OK;

	/* listen, shutdown */
	CHECK(zzapp_svc_net_listen(s2, 5U) == AAR_OK);
	r = &cl.last[AAR_OP_NET_LISTEN];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s2 && r->arg[AAR_A_NET_BACKLOG] == 5U);
	CHECK(zzapp_svc_net_shutdown(s2, AAR_SHUT_RDWR) == AAR_OK);
	r = &cl.last[AAR_OP_NET_SHUTDOWN];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s2 && r->arg[AAR_A_NET_HOW] == AAR_SHUT_RDWR);
	posted = net_posted();
	CHECK(zzapp_svc_net_shutdown(s2, 3U) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_listen(s2 + 100, 1U) == AAR_E_BADF);
	CHECK(net_posted() == posted);

	/* name: the client's record, as an address */
	net_rec4(cl.net_rec, 0xc0a80002U, 1234U);
	memset(&got, 0xEE, sizeof(got));
	CHECK(zzapp_svc_net_name(s2, AAR_NAME_PEER, &got) == AAR_OK);
	r = &cl.last[AAR_OP_NET_NAME];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s2 &&
	      r->arg[AAR_A_NET_WHICH] == AAR_NAME_PEER &&
	      r->buf_len == AAR_NET_ADDR_REC_BYTES);
	CHECK(got.family == AAR_AF_INET && got.port == 1234U && got.scope_id == 0U);
	CHECK(got.addr[0] == 192U && got.addr[1] == 168U && got.addr[2] == 0U &&
	      got.addr[3] == 2U);
	for (i = 4U; i < sizeof(got.addr); i++)
		CHECK(got.addr[i] == 0U);
	net_rec6(cl.net_rec, 99U, 3U);
	CHECK(zzapp_svc_net_name(s2, AAR_NAME_LOCAL, &got) == AAR_OK);
	CHECK(got.family == AAR_AF_INET6 && got.port == 99U && got.scope_id == 3U &&
	      memcmp(got.addr, net_ll6, sizeof(net_ll6)) == 0);
	posted = net_posted();
	CHECK(zzapp_svc_net_name(s2, 2U, &got) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_name(s2, AAR_NAME_LOCAL, NULL) == AAR_E_INVAL);
	CHECK(net_posted() == posted);
	keep = got;
	zzapp_put_be16(cl.net_rec, 7U);
	CHECK(zzapp_svc_net_name(s2, AAR_NAME_LOCAL, &got) == AAR_E_IO);
	CHECK(memcmp(&got, &keep, sizeof(got)) == 0);

	/* options */
	CHECK(zzapp_svc_net_set_option(s2, AAR_SO_RCVBUF, 8192U) == AAR_OK);
	r = &cl.last[AAR_OP_NET_SET_OPTION];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s2 &&
	      r->arg[AAR_A_NET_OPTION] == AAR_SO_RCVBUF &&
	      r->arg[AAR_A_NET_VALUE] == 8192U);
	CHECK(zzapp_svc_net_set_option(s2, AAR_SO_NONBLOCK, 1U) == AAR_OK);
	CHECK(zzapp_svc_net_set_option(s2, AAR_TCP_NODELAY, 0U) == AAR_OK);
	posted = net_posted();
	CHECK(zzapp_svc_net_set_option(s2, 0U, 1U) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_set_option(s2, 12U, 1U) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_set_option(s2, AAR_SO_ERROR, 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_set_option(s2, AAR_SO_NREAD, 0U) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_set_option(s2, AAR_SO_KEEPALIVE, 2U) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_set_option(s2 + 100, AAR_SO_KEEPALIVE, 1U) == AAR_E_BADF);
	CHECK(zzapp_svc_net_get_option(s2, 0U, &v) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_get_option(s2, AAR_SO_SNDBUF, NULL) == AAR_E_INVAL);
	CHECK(net_posted() == posted);
	cl.net_value = 4096U;
	v = 0U;
	CHECK(zzapp_svc_net_get_option(s2, AAR_SO_SNDBUF, &v) == AAR_OK && v == 4096U);
	r = &cl.last[AAR_OP_NET_GET_OPTION];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s2 && r->arg[AAR_A_NET_OPTION] == AAR_SO_SNDBUF);
	cl.net_value = (uint32_t)AAR_E_CONNRESET;
	CHECK(zzapp_svc_net_get_option(s2, AAR_SO_ERROR, &v) == AAR_OK &&
	      (int32_t)v == AAR_E_CONNRESET);
	cl.net_value = 7U;
	CHECK(zzapp_svc_net_get_option(s2, AAR_SO_NREAD, &v) == AAR_OK && v == 7U);
	v = 55U;
	cl.net_value = 5U;
	CHECK(zzapp_svc_net_get_option(s2, AAR_SO_ERROR, &v) == AAR_E_IO && v == 55U);
	cl.net_value = (uint32_t)(AAR_E_NOHOST - 1);
	CHECK(zzapp_svc_net_get_option(s2, AAR_SO_ERROR, &v) == AAR_E_IO && v == 55U);
	cl.net_value = 2U;
	CHECK(zzapp_svc_net_get_option(s2, AAR_SO_KEEPALIVE, &v) == AAR_E_IO && v == 55U);

	/* close frees the id; a second close finds none */
	CHECK(zzapp_svc_net_close(s2) == AAR_OK);
	r = &cl.last[AAR_OP_NET_CLOSE];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s2 && r->buf == 0U);
	CHECK(zzapp_svc_net_close(s2) == AAR_E_BADF);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* The id of an accepted socket is taken before the request and freed when
 * the accept fails. */
static void test_net_accept(void)
{
	client_t c;
	zzapp_rec_t *rec;
	const aar_request *r;
	aar_sockaddr peer, keep;
	uint32_t handle, posted, failed, taken;
	int s, n1, n2, n3, i;

	reset_all();
	rec = claim(&c, &handle);
	s = net_stream();
	net_rec4(cl.net_rec, 0x0a000005U, 4000U);
	n1 = zzapp_svc_net_accept(s, &peer);
	CHECK(n1 >= ZZAPP_FD_BASE && n1 != s);
	r = &cl.last[AAR_OP_NET_ACCEPT];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s &&
	      r->arg[AAR_A_NET_NEW_ID] == (uint32_t)n1 &&
	      r->buf_len == AAR_NET_ADDR_REC_BYTES);
	CHECK(peer.family == AAR_AF_INET && peer.port == 4000U &&
	      peer.addr[0] == 10U && peer.addr[3] == 5U && peer.addr[4] == 0U);
	CHECK(socket_live(runtime_of(rec), n1));
	CHECK(zzapp_svc_net_close(n1) == AAR_OK);
	/* peer may be NULL; the id of the closed socket comes back */
	n2 = zzapp_svc_net_accept(s, NULL);
	CHECK(n2 == n1);
	CHECK(zzapp_svc_net_close(n2) == AAR_OK);

	/* A failed accept frees the id it took. */
	cl.result = AAR_E_AGAIN;
	memset(&peer, 0xEE, sizeof(peer));
	keep = peer;
	CHECK(zzapp_svc_net_accept(s, &peer) == AAR_E_AGAIN);
	CHECK(memcmp(&peer, &keep, sizeof(peer)) == 0);
	cl.result = AAR_OK;
	failed = cl.last[AAR_OP_NET_ACCEPT].arg[AAR_A_NET_NEW_ID];
	CHECK(!socket_live(runtime_of(rec), (int)failed));
	n3 = net_stream();
	CHECK(n3 == (int)failed);
	CHECK(zzapp_svc_net_close(n3) == AAR_OK);

	/* A peer record that is not an address: the client made the socket, so
	 * its id stays taken. */
	net_rec4(cl.net_rec, 0x0a000005U, 4000U);
	zzapp_put_be16(cl.net_rec, 99U);
	CHECK(zzapp_svc_net_accept(s, &peer) == AAR_E_IO);
	CHECK(memcmp(&peer, &keep, sizeof(peer)) == 0);
	taken = cl.last[AAR_OP_NET_ACCEPT].arg[AAR_A_NET_NEW_ID];
	CHECK(runtime_of(rec)->file_open[taken - ZZAPP_FD_BASE] == 2U);
	CHECK(net_stream() != (int)taken);
	CHECK(zzapp_svc_net_close((int)taken) == AAR_E_BADF);
	cl.result = 1;
	CHECK(zzapp_svc_net_accept(s, NULL) == AAR_E_IO);
	cl.result = AAR_OK;

	/* Nothing to take an id from: no request. */
	for (i = 0; i < 40 && net_stream() >= 0; i++)
		;
	posted = net_posted();
	CHECK(zzapp_svc_net_accept(s, &peer) == AAR_E_NOMEM);
	CHECK(zzapp_svc_net_accept(s + 100, &peer) == AAR_E_BADF);
	CHECK(net_posted() == posted);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static uint8_t net_big[ZZAPP_XPORT_DATA_MAX + 200U];

/* One request per call, capped at the staging buffer; the count is the
 * client's, and nothing it says reaches the app before it is checked. */
static void test_net_send_recv(void)
{
	client_t c;
	zzapp_rec_t *rec;
	const aar_request *r;
	aar_sockaddr to, from, keep;
	uint8_t data[300], in[300], want[AAR_NET_ADDR_REC_BYTES];
	uint32_t handle, n, posted, i;
	int s;

	reset_all();
	rec = claim(&c, &handle);
	(void)rec;
	s = net_stream();
	for (i = 0U; i < sizeof(data); i++)
		data[i] = (uint8_t)(i * 3U + 1U);

	/* send */
	CHECK(zzapp_svc_net_send(s, data, 300U, AAR_NETF_DONTWAIT, NULL, &n) == AAR_OK &&
	      n == 300U);
	r = &cl.last[AAR_OP_NET_SEND];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s && r->arg[AAR_A_NET_LEN] == 300U &&
	      r->arg[AAR_A_NET_FLAGS] == AAR_NETF_DONTWAIT && r->flags == 0U &&
	      r->buf_len == 300U);
	CHECK(memcmp(cl.net_sent, data, 300U) == 0);
	to = net_sa4(0x0a000002U, 5000U);
	CHECK(zzapp_svc_net_send(s, data, 10U, 0U, &to, &n) == AAR_OK && n == 10U);
	CHECK(r->flags == AAR_NET_ENTRY_ADDR && r->arg[AAR_A_NET_LEN] == 10U &&
	      r->buf_len == AAR_NET_ADDR_REC_BYTES + 10U);
	net_rec4(want, 0x0a000002U, 5000U);
	CHECK(memcmp(cl.net_rec_in, want, sizeof(want)) == 0);
	CHECK(memcmp(cl.net_sent, data, 10U) == 0);
	cl.net_take = 100U;
	CHECK(zzapp_svc_net_send(s, data, 300U, 0U, NULL, &n) == AAR_OK && n == 100U);
	cl.net_take = 0U;
	CHECK(zzapp_svc_net_send(s, NULL, 0U, 0U, NULL, &n) == AAR_OK && n == 0U);
	CHECK(r->buf == 0U && r->buf_len == 0U && r->arg[AAR_A_NET_LEN] == 0U);
	CHECK(zzapp_svc_net_send(s, NULL, 0U, 0U, &to, &n) == AAR_OK && n == 0U);
	CHECK(r->flags == AAR_NET_ENTRY_ADDR && r->buf_len == AAR_NET_ADDR_REC_BYTES);
	/* One request moves at most the staging buffer, record included. */
	memset(net_big, 0x5a, sizeof(net_big));
	CHECK(zzapp_svc_net_send(s, net_big, sizeof(net_big), 0U, NULL, &n) == AAR_OK);
	CHECK(n == ZZAPP_XPORT_DATA_MAX && r->arg[AAR_A_NET_LEN] == ZZAPP_XPORT_DATA_MAX &&
	      r->buf_len == ZZAPP_XPORT_DATA_MAX);
	CHECK(zzapp_svc_net_send(s, net_big, sizeof(net_big), 0U, &to, &n) == AAR_OK);
	CHECK(n == ZZAPP_XPORT_DATA_MAX - AAR_NET_ADDR_REC_BYTES &&
	      r->arg[AAR_A_NET_LEN] == n && r->buf_len == ZZAPP_XPORT_DATA_MAX);
	/* refused before a request */
	posted = net_posted();
	n = 77U;
	CHECK(zzapp_svc_net_send(s, NULL, 5U, 0U, NULL, &n) == AAR_E_INVAL && n == 77U);
	CHECK(zzapp_svc_net_send(s, data, 5U, AAR_NETF_PEEK, NULL, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_send(s, data, 5U, 4U, NULL, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_send(s, data, 5U, 0U, NULL, NULL) == AAR_E_INVAL);
	to.family = 0U;
	CHECK(zzapp_svc_net_send(s, data, 5U, 0U, &to, &n) == AAR_E_INVAL);
	to.family = AAR_AF_INET;
	CHECK(zzapp_svc_net_send(s + 100, data, 5U, 0U, NULL, &n) == AAR_E_BADF);
	CHECK(net_posted() == posted);
	/* a count above LEN is a broken client; an error carries no count */
	n = 77U;
	cl.net_out0_set = 1;
	cl.net_out0 = 301U;
	CHECK(zzapp_svc_net_send(s, data, 300U, 0U, NULL, &n) == AAR_E_IO && n == 77U);
	cl.net_out0_set = 0;
	n = 77U;
	cl.result = AAR_E_CONNRESET;
	CHECK(zzapp_svc_net_send(s, data, 300U, 0U, NULL, &n) == AAR_E_CONNRESET && n == 77U);
	cl.result = AAR_OK;

	/* recv: at most the returned count is copied */
	memcpy(cl.net_in, "hello world", 11U);
	cl.net_in_len = 11U;
	memset(in, 0xEE, sizeof(in));
	CHECK(zzapp_svc_net_recv(s, in, 5U, AAR_NETF_PEEK, NULL, &n) == AAR_OK && n == 5U);
	CHECK(memcmp(in, "hello", 5U) == 0 && in[5] == 0xEEU);
	r = &cl.last[AAR_OP_NET_RECV];
	CHECK(r->arg[AAR_A_NET_ID] == (uint32_t)s && r->arg[AAR_A_NET_LEN] == 5U &&
	      r->arg[AAR_A_NET_FLAGS] == AAR_NETF_PEEK && r->flags == 0U && r->buf_len == 5U);
	CHECK(zzapp_svc_net_recv(s, in, 64U, AAR_NETF_DONTWAIT, NULL, &n) == AAR_OK && n == 11U);
	CHECK(memcmp(in, "hello world", 11U) == 0 && in[11] == 0xEEU);
	/* the peer has closed: OK and no bytes */
	n = 77U;
	CHECK(zzapp_svc_net_recv(s, in, 64U, 0U, NULL, &n) == AAR_OK && n == 0U);
	/* the sender's record comes first, the data at +24 */
	net_rec4(cl.net_rec, 0x0a010203U, 99U);
	cl.net_in_pos = 0U;
	memset(&from, 0xEE, sizeof(from));
	CHECK(zzapp_svc_net_recv(s, in, 64U, 0U, &from, &n) == AAR_OK && n == 11U);
	CHECK(r->flags == AAR_NET_ENTRY_ADDR && r->arg[AAR_A_NET_LEN] == 64U &&
	      r->buf_len == AAR_NET_ADDR_REC_BYTES + 64U);
	CHECK(from.family == AAR_AF_INET && from.port == 99U && from.addr[0] == 10U &&
	      from.addr[1] == 1U && from.addr[2] == 2U && from.addr[3] == 3U);
	CHECK(memcmp(in, "hello world", 11U) == 0);
	/* a count above LEN, or a record that is no address: the app's bytes
	 * and `from` stay as they were */
	cl.net_in_pos = 0U;
	memset(in, 0xEE, sizeof(in));
	memset(&from, 0xDD, sizeof(from));
	keep = from;
	n = 77U;
	cl.net_out0_set = 1;
	cl.net_out0 = 65U;
	CHECK(zzapp_svc_net_recv(s, in, 64U, 0U, &from, &n) == AAR_E_IO && n == 77U);
	CHECK(in[0] == 0xEEU && memcmp(&from, &keep, sizeof(from)) == 0);
	cl.net_out0_set = 0;
	cl.net_in_pos = 0U;
	zzapp_put_be16(cl.net_rec, 0U);
	CHECK(zzapp_svc_net_recv(s, in, 64U, 0U, &from, &n) == AAR_E_IO && n == 77U);
	CHECK(in[0] == 0xEEU && memcmp(&from, &keep, sizeof(from)) == 0);
	/* nobody reads the record when `from` was not asked for */
	cl.net_in_pos = 0U;
	CHECK(zzapp_svc_net_recv(s, in, 64U, 0U, NULL, &n) == AAR_OK && n == 11U);
	/* errors leave everything alone */
	memset(in, 0xEE, sizeof(in));
	n = 77U;
	cl.result = AAR_E_AGAIN;
	CHECK(zzapp_svc_net_recv(s, in, 64U, 0U, &from, &n) == AAR_E_AGAIN && n == 77U);
	CHECK(in[0] == 0xEEU && memcmp(&from, &keep, sizeof(from)) == 0);
	cl.result = AAR_OK;
	/* no room, a missing buffer, flags, ids */
	CHECK(zzapp_svc_net_recv(s, NULL, 0U, 0U, NULL, &n) == AAR_OK && n == 0U);
	CHECK(r->buf == 0U && r->buf_len == 0U);
	posted = net_posted();
	CHECK(zzapp_svc_net_recv(s, NULL, 5U, 0U, NULL, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_recv(s, in, 5U, 4U, NULL, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_recv(s, in, 5U, 0U, NULL, NULL) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_recv(s + 100, in, 5U, 0U, NULL, &n) == AAR_E_BADF);
	CHECK(net_posted() == posted);
	/* the cap, with the record */
	cl.net_in_len = 0U;
	cl.net_in_pos = 0U;
	net_rec4(cl.net_rec, 1U, 2U);
	CHECK(zzapp_svc_net_recv(s, net_big, sizeof(net_big), 0U, &from, &n) == AAR_OK && n == 0U);
	CHECK(r->arg[AAR_A_NET_LEN] == ZZAPP_XPORT_DATA_MAX - AAR_NET_ADDR_REC_BYTES &&
	      r->buf_len == ZZAPP_XPORT_DATA_MAX);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* Poll records round-trip as bytes; only revents changes, and only after
 * every record has been checked against what was sent. */
static void test_net_poll(void)
{
	client_t c;
	zzapp_rec_t *rec;
	const aar_request *r;
	aar_pollfd fds[3], keep[3];
	uint32_t handle, n, posted;
	int s;

	reset_all();
	rec = claim(&c, &handle);
	s = net_stream();
	fds[0].id = s;
	fds[0].events = AAR_POLL_IN | AAR_POLL_OUT;
	fds[0].revents = 0xAAAAU;
	fds[1].id = -1;
	fds[1].events = AAR_POLL_IN;
	fds[1].revents = 0xBBBBU;
	fds[2].id = s + 1;
	fds[2].events = AAR_POLL_IN;
	fds[2].revents = 0xCCCCU;
	cl.net_revents[0] = AAR_POLL_IN;
	cl.net_revents[1] = 0U;
	cl.net_revents[2] = AAR_POLL_NVAL;
	CHECK(zzapp_svc_net_poll(fds, 3U, 1234U, &n) == AAR_OK && n == 2U);
	r = &cl.last[AAR_OP_NET_POLL];
	CHECK(r->arg[AAR_A_NET_POLL_COUNT] == 3U &&
	      r->arg[AAR_A_NET_POLL_TIMEOUT_US] == 1234U &&
	      r->buf_len == 3U * AAR_NET_POLL_REC_BYTES);
	CHECK(fds[0].revents == AAR_POLL_IN && fds[1].revents == 0U &&
	      fds[2].revents == AAR_POLL_NVAL);
	CHECK(zzapp_get_be32s(cl.net_poll_in + AAR_NET_POLL_REC_ID) == s);
	CHECK(zzapp_get_be16(cl.net_poll_in + AAR_NET_POLL_REC_EVENTS) ==
	      (AAR_POLL_IN | AAR_POLL_OUT));
	CHECK(zzapp_get_be16(cl.net_poll_in + AAR_NET_POLL_REC_REVENTS) == 0U);
	CHECK(zzapp_get_be32s(cl.net_poll_in + AAR_NET_POLL_REC_BYTES + AAR_NET_POLL_REC_ID) == -1);
	CHECK(zzapp_get_be16(cl.net_poll_in + AAR_NET_POLL_REC_BYTES + AAR_NET_POLL_REC_REVENTS) == 0U);
	CHECK(zzapp_svc_net_poll(fds, 1U, AAR_NET_WAIT_FOREVER, &n) == AAR_OK);
	CHECK(r->arg[AAR_A_NET_POLL_TIMEOUT_US] == AAR_NET_WAIT_FOREVER);
	{
		static aar_pollfd many[AAR_NET_POLL_MAX];
		uint32_t i;

		for (i = 0U; i < AAR_NET_POLL_MAX; i++) {
			many[i].id = s;
			many[i].events = AAR_POLL_IN;
			many[i].revents = 0U;
		}
		memset(cl.net_revents, 0, sizeof(cl.net_revents));
		cl.net_revents[AAR_NET_POLL_MAX - 1U] = AAR_POLL_IN;
		CHECK(zzapp_svc_net_poll(many, AAR_NET_POLL_MAX, 0U, &n) == AAR_OK && n == 1U);
		CHECK(r->arg[AAR_A_NET_POLL_COUNT] == AAR_NET_POLL_MAX &&
		      many[AAR_NET_POLL_MAX - 1U].revents == AAR_POLL_IN &&
		      many[0].revents == 0U);
		cl.net_revents[AAR_NET_POLL_MAX - 1U] = 0U;
		posted = net_posted();
		CHECK(zzapp_svc_net_poll(many, AAR_NET_POLL_MAX + 1U, 0U, &n) == AAR_E_INVAL);
		CHECK(net_posted() == posted);
	}

	/* refused before a request: the array is left alone */
	fds[0].revents = 0x1234U;
	memcpy(keep, fds, sizeof(keep));
	posted = net_posted();
	fds[1].events = 0x0002U;
	CHECK(zzapp_svc_net_poll(fds, 3U, 0U, &n) == AAR_E_INVAL);
	fds[1].events = AAR_POLL_ERR;
	CHECK(zzapp_svc_net_poll(fds, 3U, 0U, &n) == AAR_E_INVAL);
	fds[1].events = AAR_POLL_IN;
	CHECK(zzapp_svc_net_poll(NULL, 1U, 0U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_poll(fds, 3U, 0U, NULL) == AAR_E_INVAL);
	CHECK(net_posted() == posted);

	/* a completion that is not what was sent is a broken client */
	cl.net_revents[0] = AAR_POLL_IN;
	cl.net_revents[1] = 0U;
	cl.net_revents[2] = AAR_POLL_NVAL;
	cl.net_poll_corrupt_id = 1;
	n = 77U;
	CHECK(zzapp_svc_net_poll(fds, 3U, 0U, &n) == AAR_E_IO && n == 77U);
	CHECK(memcmp(keep, fds, sizeof(keep)) == 0);
	cl.net_poll_corrupt_id = 0;
	cl.net_revents[0] = AAR_POLL_IN | AAR_POLL_OUT;
	fds[0].events = AAR_POLL_IN;
	memcpy(keep, fds, sizeof(keep));
	CHECK(zzapp_svc_net_poll(fds, 3U, 0U, &n) == AAR_E_IO);	/* OUT, unasked */
	CHECK(memcmp(keep, fds, sizeof(keep)) == 0);
	cl.net_revents[0] = 0x0100U;
	CHECK(zzapp_svc_net_poll(fds, 3U, 0U, &n) == AAR_E_IO);	/* no such bit */
	cl.net_revents[0] = AAR_POLL_IN;
	cl.net_revents[1] = AAR_POLL_IN;
	CHECK(zzapp_svc_net_poll(fds, 3U, 0U, &n) == AAR_E_IO);	/* skipped id */
	cl.net_revents[1] = 0U;
	cl.net_out0_set = 1;
	cl.net_out0 = 1U;
	CHECK(zzapp_svc_net_poll(fds, 3U, 0U, &n) == AAR_E_IO);	/* wrong ready count */
	cl.net_out0_set = 0;
	cl.net_revents[2] = AAR_POLL_NVAL;
	CHECK(zzapp_svc_net_poll(fds, 3U, 0U, &n) == AAR_OK && n == 2U);
	CHECK(fds[2].revents == AAR_POLL_NVAL);
	CHECK(memcmp(keep, fds, sizeof(keep)) != 0);

	/* Empty poll carries a timeout but no buffer. */
	CHECK(zzapp_svc_net_poll(NULL, 0U, 0U, &n) == AAR_OK && n == 0U);
	CHECK(r->buf == 0U && r->buf_len == 0U && r->arg[AAR_A_NET_POLL_COUNT] == 0U);
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 3U;
	CHECK(zzapp_svc_net_poll(NULL, 0U, AAR_NET_WAIT_FOREVER, &n) == AAR_E_IO);
	CHECK(zzapp_services_stop_requested() && r->arg[AAR_A_NET_POLL_TIMEOUT_US] == AAR_NET_WAIT_FOREVER);
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

static void test_net_resolve(void)
{
	client_t c;
	zzapp_rec_t *rec;
	const aar_request *r;
	aar_sockaddr out[AAR_NET_RESOLVE_MAX], keep[AAR_NET_RESOLVE_MAX];
	char host[300];
	uint32_t handle, n, posted;

	reset_all();
	rec = claim(&c, &handle);
	(void)rec;
	net_rec4(cl.net_list[0], 0x5db8d822U, 0U);
	net_rec6(cl.net_list[1], 0U, 0U);
	cl.net_list_n = 2U;
	memset(out, 0xEE, sizeof(out));
	CHECK(zzapp_svc_net_resolve("example.org", 0U, out, 4U, &n) == AAR_OK && n == 2U);
	r = &cl.last[AAR_OP_NET_RESOLVE];
	CHECK(r->arg[AAR_A_NET_RESOLVE_FAMILY] == 0U && r->arg[AAR_A_NET_RESOLVE_MAX] == 4U &&
	      r->buf_len == 4U * AAR_NET_ADDR_REC_BYTES && r->flags == 0U);
	CHECK(strcmp(cl.path, "example.org") == 0);
	CHECK(out[0].family == AAR_AF_INET && out[0].port == 0U && out[0].addr[0] == 0x5dU &&
	      out[0].addr[3] == 0x22U && out[0].addr[4] == 0U);
	CHECK(out[1].family == AAR_AF_INET6 &&
	      memcmp(out[1].addr, net_ll6, sizeof(net_ll6)) == 0);
	/* beyond the records the caller's array is untouched */
	CHECK(out[2].family == 0xEEEEU);
	/* the room is as long as the name when that is more than the records */
	memset(host, 'a', 100U);
	host[100] = '\0';
	CHECK(zzapp_svc_net_resolve(host, AAR_AF_INET, out, 1U, &n) == AAR_OK && n == 1U);
	CHECK(r->arg[AAR_A_NET_RESOLVE_FAMILY] == AAR_AF_INET && r->buf_len == 101U);
	memset(host, 'b', AAR_NET_HOST_MAX);
	host[AAR_NET_HOST_MAX] = '\0';
	CHECK(zzapp_svc_net_resolve(host, 0U, out, 1U, &n) == AAR_OK);
	CHECK(r->buf_len == AAR_NET_HOST_MAX + 1U);

	/* refused before a request */
	posted = net_posted();
	memset(host, 'c', 256U);
	host[256] = '\0';
	CHECK(zzapp_svc_net_resolve(host, 0U, out, 1U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_resolve("", 0U, out, 1U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_resolve(NULL, 0U, out, 1U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_resolve("a", 0U, NULL, 1U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_resolve("a", 0U, out, 0U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_resolve("a", 0U, out, AAR_NET_RESOLVE_MAX + 1U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_resolve("a", 3U, out, 1U, &n) == AAR_E_INVAL);
	CHECK(zzapp_svc_net_resolve("a", 0U, out, 1U, NULL) == AAR_E_INVAL);
	CHECK(net_posted() == posted);

	/* errors, and completions that cannot be right, leave the array alone */
	memset(out, 0xEE, sizeof(out));
	memcpy(keep, out, sizeof(keep));
	n = 77U;
	cl.result = AAR_E_NOHOST;
	CHECK(zzapp_svc_net_resolve("nowhere.invalid", 0U, out, 4U, &n) == AAR_E_NOHOST && n == 77U);
	cl.result = AAR_E_TIMEDOUT;
	CHECK(zzapp_svc_net_resolve("slow.example", 0U, out, 4U, &n) == AAR_E_TIMEDOUT);
	cl.result = AAR_OK;
	cl.net_out0_set = 1;
	cl.net_out0 = 5U;
	CHECK(zzapp_svc_net_resolve("example.org", 0U, out, 4U, &n) == AAR_E_IO && n == 77U);
	cl.net_out0 = 0U;
	CHECK(zzapp_svc_net_resolve("example.org", 0U, out, 4U, &n) == AAR_E_IO);
	cl.net_out0_set = 0;
	CHECK(zzapp_svc_net_resolve("example.org", AAR_AF_INET, out, 4U, &n) == AAR_E_IO);
	net_rec4(cl.net_list[1], 1U, 9U);
	CHECK(zzapp_svc_net_resolve("example.org", AAR_AF_INET, out, 4U, &n) == AAR_E_IO);
	zzapp_put_be16(cl.net_list[1] + AAR_NET_ADDR_REC_FAMILY, 0U);
	memset(out, 0xEE, sizeof(out));
	CHECK(zzapp_svc_net_resolve("example.org", 0U, out, 4U, &n) == AAR_E_IO);
	CHECK(memcmp(out, keep, sizeof(out)) == 0);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* A call that parks has no deadline of the runtime's own: the file deadline
 * is 30 s, and a receive that waits for 300 s completes. */
static void net_slow_yield(void)
{
	cl.yields++;
	fake_now += 100000000U;
	if (cl.yields < 3U)
		CHECK(zzapp_services_wait_registered(cur_rec->hdr.pid));
	else
		client_service(cur_client);
}

static void test_net_parking(void)
{
	client_t c;
	zzapp_rec_t *rec;
	uint8_t in[16];
	uint64_t t0;
	uint32_t handle, n;
	int s;

	reset_all();
	rec = claim(&c, &handle);
	s = net_stream();
	memcpy(cl.net_in, "late", 4U);
	cl.net_in_len = 4U;
	zzapp_services_test_set_yield(net_slow_yield);
	cl.yields = 0U;
	t0 = fake_now;
	CHECK(zzapp_svc_net_recv(s, in, sizeof(in), 0U, NULL, &n) == AAR_OK && n == 4U);
	CHECK(cl.yields == 3U && fake_now - t0 >= 300000000U);
	CHECK(memcmp(in, "late", 4U) == 0);
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	CHECK(zzapp_xport_req_state(rec, ZZAPP_XPORT_REQ_BLOCKING) == ZZAPP_XPORT_REQ_FREE);
	zzapp_services_test_set_yield(client_yield);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

/* A stop ends the wait with AAR_E_IO; the staging buffer stays the client's
 * until it completes the request; an id a request may still have made is
 * retired for the rest of the app's life. */
static void test_net_stop(void)
{
	client_t c;
	zzapp_rec_t *rec;
	aar_completion late = { 0 };
	aar_sockaddr peer;
	uint8_t in[16];
	uint32_t handle, n, id;
	unsigned posted;
	int s, s2;

	/* a receive */
	reset_all();
	rec = claim(&c, &handle);
	s = net_stream();
	cl.ignore = 1;
	cl.yields = 0U;
	zzapp_services_test_set_yield(requester_stop_yield);
	memset(in, 0xEE, sizeof(in));
	n = 77U;
	CHECK(zzapp_svc_net_recv(s, in, sizeof(in), 0U, NULL, &n) == AAR_E_IO);
	CHECK(n == 77U && in[0] == 0xEEU && cl.yields == 1U && zzapp_services_stop_requested());
	CHECK(!zzapp_services_wait_registered(rec->hdr.pid));
	CHECK(zzapp_xport_buffer_held(rec, ZZAPP_XPORT_NAMES_AREA(ZZAPP_XPORT_AREA_SCRATCH)));
	CHECK(cl.nreq[AAR_OP_NET_RECV] == 1U);
	zzapp_services_test_set_yield(client_yield);
	/* The buffer the client holds is not reused, and a close that cannot go
	 * out leaves the id. */
	posted = net_posted();
	CHECK(zzapp_svc_net_send(s, "x", 1U, 0U, NULL, &n) == AAR_E_BUSY);
	CHECK(zzapp_svc_net_close(s) == AAR_E_BUSY);
	CHECK(net_posted() == posted && socket_live(runtime_of(rec), s));
	late.id = cl.last[AAR_OP_NET_RECV].id;
	late.op = AAR_OP_NET_RECV;
	late.out[AAR_R_NET_COUNT] = 16U;
	cl.ignore = 0;
	client_post(&c, &late);
	CHECK(zzapp_xport_pump(rec) >= 0);
	CHECK(!zzapp_xport_buffer_held(rec, ZZAPP_XPORT_NAMES_AREA(ZZAPP_XPORT_AREA_SCRATCH)));
	CHECK(in[0] == 0xEEU);
	CHECK(zzapp_svc_net_close(s) == AAR_E_IO);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);

	/* socket, accept and close: the client may still act on the id */
	reset_all();
	rec = claim(&c, &handle);
	s = net_stream();
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 2U;
	s2 = net_stream();
	CHECK(s2 == AAR_E_IO);
	id = cl.last[AAR_OP_NET_SOCKET].arg[AAR_A_NET_ID];
	CHECK(id != (uint32_t)s && runtime_of(rec)->file_open[id - ZZAPP_FD_BASE] == 2U);
	CHECK(zzapp_svc_net_close((int)id) == AAR_E_BADF);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);

	reset_all();
	rec = claim(&c, &handle);
	s = net_stream();
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 2U;
	CHECK(zzapp_svc_net_accept(s, &peer) == AAR_E_IO);
	id = cl.last[AAR_OP_NET_ACCEPT].arg[AAR_A_NET_NEW_ID];
	CHECK(id != (uint32_t)s && runtime_of(rec)->file_open[id - ZZAPP_FD_BASE] == 2U);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);

	reset_all();
	rec = claim(&c, &handle);
	s = net_stream();
	cl.ignore = 1;
	cl.stop_at_yield = cl.yields + 2U;
	CHECK(zzapp_svc_net_close(s) == AAR_E_IO);
	CHECK(!socket_live(runtime_of(rec), s) && runtime_of(rec)->file_open[s - ZZAPP_FD_BASE] == 2U);
	CHECK(zzapp_svc_net_close(s) == AAR_E_BADF);
	CHECK(mbox(ZZAPP_OP_RELEASE, handle, 0U, 0U, NULL, NULL) == SDK_STATUS_OK);
}

int main(void)
{
	test_claim_release();
	test_events();
	test_bad_handles();
	test_kick();
	test_load_start();
	test_start_running();
	test_load_refused();
	test_release_running();
	test_files();
	test_file_requester();
	test_file_requester_multi();
	test_file_requester_stop(0U, sizeof("unchanged"));
	test_file_requester_stop(AAR_FILE_REQUEST_MULTI, ZZAPP_XPORT_SCRATCH_BYTES + 1U);
	test_message_requester();
	test_message_requester_stop();
	test_file_timeout();
	test_async_file_tickets();
	test_file_fallback_block_is_kept();
	test_async_file_abandon();
	test_sq_full();
	test_console();
	test_console_after_exit();
	test_log();
	test_events_messages();
	test_event_ring_full_mouse();
	test_event_ring_full_absolute_mouse();
	test_pass_wakes();
	test_display_pan();
	test_display_vblank();
	test_display_flip_front_and_timeout();
	test_display_latest();
	test_display_palette_sync();
	test_display_palette_sync_worker();
	test_display_grant_overlaps();
	test_display_bad_tokens();
	test_files_v06();
	test_file_comments();
	test_time_locale_env();
	test_clipboard();
	test_display_caps_v06();
	test_display_window_flip();
	test_display_render_ahead();
	test_display_render_ahead_refused();
	test_display_card_scaled();
	test_window_flip_skips_present_clean();
	test_display_present_time();
	test_tracked_strict_present();
	test_tracked_client_reply_timeout();
	test_tracked_latest_present();
	test_tracked_copy_precommit();
	test_display_info_modes();
	test_display_title_pointer();
	test_display_menu();
	test_display_wait_vblank();
	test_display_native_vblank();
	test_display_window_source_vblank();
	test_display_resize();
	test_display_event_gating();
	test_audio_card();
	test_audio_ahi();
	test_audio_ring_kept_by_quarantine();
	test_audio_ahi_ring_kept_when_app_ends();
	test_audio_ahi_close_failures();
	test_lease_and_quarantine();
	test_reset();
	test_churn();
	test_net_ids();
	test_net_calls();
	test_net_accept();
	test_net_send_recv();
	test_net_poll();
	test_net_resolve();
	test_net_parking();
	test_net_stop();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
