/*
 * The SUBPICTURE handler through the production dispatcher (handle_request),
 * with the real shared-buffer table in sdk_mailbox.c, the real media session
 * module, the real layer manager and the real card pool. Buffers are resolved
 * and range-checked as WRITE does; unit bytes land in pool blocks of the
 * layer owner; replies, BUSY with the backpressure flag, status page 7 and
 * the release of a client's session are checked on the wire.
 *
 * Only the hardware seams are replaced: the surface allocator (anonymous low
 * memory), the aperture queries, the video stream module and the pieces the
 * client-release chain reaches.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "card_pool.h"
#include "memorymap.h"
#include "scheduler.h"
#include "sdk_aperture_layout.h"
#include "sdk_mailbox.h"
#include "sdk_media_layer.h"
#include "sdk_media_session.h"
#include "sdk_video_stream.h"

struct SDKMailboxEntry {
	uint8_t request_id[4];
	uint8_t opcode[2];
	uint8_t status[2];
	uint8_t flags[2];
	uint8_t payload_len[2];
	uint8_t user_cookie[4];
	uint8_t payload[48];
};

extern uint16_t sdk_mailbox_test_handle_request(
	volatile struct SDKMailboxEntry *req,
	volatile struct SDKMailboxEntry *comp);

static int checks;
static int failures;

#define CHECK(expr) do { \
	checks++; \
	if (!(expr)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

#define CLIENT 1U
#define MEDIA_SESSION 7U
#define POOL_BASE 0x30000000U
#define POOL_SIZE 0x01000000U

/* ---- hardware and module seams ---- */

static taskq_shared_t g_shared;
taskq_shared_t *scheduler_shared(void) { return &g_shared; }
/* No core 1: a client release closes its session directly. */
int scheduler_core1_available(void) { return 0; }
void scheduler_core1_publish(void) {}
int smp_cpu_id(void) { return 0; }
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t saved) { (void)saved; }
void smp_raw_spin_lock(volatile uint32_t *w) { *w = 1U; }
void smp_raw_spin_unlock(volatile uint32_t *w) { *w = 0U; }
int smp_raw_spin_try_lock(volatile uint32_t *w)
{
	if (*w != 0U)
		return 0;
	*w = 1U;
	return 1;
}

uint32_t sdk_aperture_runtime_flags(void) { return SDK_APERTURE_FLAG_VALID; }
int sdk_aperture_runtime_is_zorro3(void) { return 1; }
int sdk_aperture_runtime_is_legacy(void) { return 0; }
uint32_t surface_allocator_total_bytes(void) { return 64U * 1024U * 1024U; }

#define MAX_BLOCKS 16U
static struct {
	uint8_t *base;
	uint32_t length;
	int live;
} g_block[MAX_BLOCKS];

uint32_t surface_allocator_alloc_aligned(uint32_t size, uint32_t alignment)
{
	unsigned i;
	void *p;

	(void)alignment;
	for (i = 0U; i < MAX_BLOCKS; i++) {
		if (g_block[i].live)
			continue;
		p = mmap(NULL, size, PROT_READ | PROT_WRITE,
		         MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
		if (p == MAP_FAILED)
			return 0U;
		g_block[i].base = p;
		g_block[i].length = size;
		g_block[i].live = 1;
		return (uint32_t)(uintptr_t)p;
	}
	return 0U;
}

int surface_allocator_free(uint32_t addr)
{
	unsigned i;

	for (i = 0U; i < MAX_BLOCKS; i++) {
		if (g_block[i].live &&
		    (uint32_t)(uintptr_t)g_block[i].base == addr) {
			munmap(g_block[i].base, g_block[i].length);
			g_block[i].live = 0;
			return 1;
		}
	}
	return 0;
}

int surface_allocator_owns(uint32_t addr, uint32_t length)
{
	unsigned i;

	for (i = 0U; i < MAX_BLOCKS; i++) {
		uint32_t base = (uint32_t)(uintptr_t)g_block[i].base;

		if (g_block[i].live && addr >= base &&
		    length <= g_block[i].length &&
		    addr - base <= g_block[i].length - length)
			return 1;
	}
	return 0;
}

/* Client release stages other than the media one: nothing of theirs open. */
int sdk_image_stream_release_client(uint16_t owner, uint32_t *close_session)
{
	(void)owner;
	*close_session = 0U;
	return 1;
}
int sdk_decompress_stream_release_client(uint16_t owner)
{
	(void)owner;
	return 1;
}
int audio_voice_session_active(void) { return 0; }

/* The video stream module: one session, always live once begun. */
static int g_video_open;

static void fill_video_result(struct SDKVideoStreamResult *result,
	                          uint32_t state, uint32_t flags)
{
	memset(result, 0, sizeof(*result));
	result->session = MEDIA_SESSION;
	result->state = state;
	result->width = 320U;
	result->height = 240U;
	result->frame_rate_milli = 25000U;
	result->flags = flags;
	result->media_pts = SDK_VIDEO_MEDIA_NO_PTS;
	result->raw_pts = SDK_VIDEO_MEDIA_NO_PTS;
}

uint16_t sdk_video_stream_begin(const struct SDKVideoStreamBegin *begin,
	                            struct SDKVideoStreamResult *result)
{
	(void)begin;
	if (g_video_open)
		return SDK_STATUS_NO_MEMORY;
	g_video_open = 1;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_NEED_INPUT,
	                  SDK_VIDEO_SESSION_RESULT_NEED_INPUT);
	return SDK_STATUS_OK;
}

uint16_t sdk_video_stream_close(uint32_t session,
	                            struct SDKVideoStreamResult *result)
{
	if (!g_video_open || session != MEDIA_SESSION)
		return SDK_STATUS_BAD_HANDLE;
	g_video_open = 0;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_DONE,
	                  SDK_VIDEO_SESSION_RESULT_DONE);
	return SDK_STATUS_OK;
}

int sdk_video_stream_session_live(uint32_t session)
{
	return g_video_open && session == MEDIA_SESSION;
}

void sdk_media_profile_reset(void) {}
void sdk_video_yuy2_reset_dispatch(void) {}

/* ---- request plumbing ---- */

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t get32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

static struct SDKMailboxEntry g_comp;

static uint16_t call(uint16_t opcode, uint16_t client,
	const uint8_t payload[48], uint16_t payload_len)
{
	struct SDKMailboxEntry req;
	uint16_t flags = (uint16_t)(client << SDK_ENTRY_CLIENT_ID_SHIFT);

	memset(&req, 0, sizeof(req));
	memset(&g_comp, 0, sizeof(g_comp));
	put32(req.request_id, 1U);
	req.opcode[0] = (uint8_t)(opcode >> 8);
	req.opcode[1] = (uint8_t)opcode;
	req.flags[0] = (uint8_t)(flags >> 8);
	req.flags[1] = (uint8_t)flags;
	req.payload_len[0] = (uint8_t)(payload_len >> 8);
	req.payload_len[1] = (uint8_t)payload_len;
	if (payload != NULL)
		memcpy(req.payload, payload, 48U);
	return sdk_mailbox_test_handle_request(&req, &g_comp);
}

static uint16_t comp_payload_len(void)
{
	return (uint16_t)(((uint16_t)g_comp.payload_len[0] << 8) |
	                  g_comp.payload_len[1]);
}

static uint16_t sub_len(uint32_t session, uint32_t command,
	                    const uint32_t arg[10], uint16_t payload_len)
{
	uint8_t payload[48];
	unsigned i;

	memset(payload, 0, sizeof(payload));
	put32(payload, session);
	put32(payload + 4, command);
	for (i = 0; i < 10U; i++)
		put32(payload + 8 + 4U * i, arg ? arg[i] : 0U);
	return call(SDK_OP_MEDIA_SESSION_SUBPICTURE, CLIENT, payload, payload_len);
}

static uint16_t sub(uint32_t command, const uint32_t arg[10])
{
	return sub_len(MEDIA_SESSION, command, arg, 48U);
}

struct buffer {
	uint32_t handle;
	uint8_t *ptr;
	uint32_t length;
};

static struct buffer alloc_buffer(uint32_t length)
{
	uint8_t payload[48];
	struct buffer b = { 0U, NULL, 0U };

	memset(payload, 0, sizeof(payload));
	put32(payload, length);
	put32(payload + 4, 64U);
	put32(payload + 8, 0U);
	if (call(SDK_OP_ALLOC_SHARED, CLIENT, payload, 48U) == SDK_STATUS_OK) {
		b.handle = get32(g_comp.payload);
		b.ptr = (uint8_t *)(uintptr_t)get32(g_comp.payload + 4);
		b.length = length;
	}
	return b;
}

static uint16_t release_client(void)
{
	return call(SDK_OP_CLIENT_RELEASE, CLIENT, NULL, 0U);
}

static unsigned layer_blocks(void)
{
	unsigned i, n = 0;

	for (i = 0; i < card_pool.block_count; i++) {
		if (card_pool.blocks[i].owner == SDK_MEDIA_LAYER_OWNER)
			n++;
	}
	return n;
}

static void open_session(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;

	memset(&begin, 0, sizeof(begin));
	begin.video_codec = SDK_VIDEO_CODEC_MPEG1;
	begin.container = SDK_VIDEO_CONTAINER_MPEG_PS;
	begin.width = 320U;
	begin.height = 240U;
	begin.output_format = SDK_VIDEO_OUTPUT_SHARED_BUFFER;
	begin.audio_codec = SDK_MEDIA_AUDIO_NONE;
	CHECK(sdk_media_session_begin_owned(&begin, CLIENT, &result) ==
	      SDK_STATUS_OK);
}

static uint16_t status_page(uint32_t page, uint32_t *flags, uint64_t v[4])
{
	uint8_t payload[48];
	uint16_t status;
	unsigned i;

	memset(payload, 0, sizeof(payload));
	put32(payload, MEDIA_SESSION);
	put32(payload + 4, page);
	status = call(SDK_OP_MEDIA_SESSION_STATUS, CLIENT, payload, 48U);
	if (status != SDK_STATUS_OK)
		return status;
	*flags = get32(g_comp.payload + 12);
	for (i = 0; i < 4U; i++)
		v[i] = ((uint64_t)get32(g_comp.payload + 16 + 8U * i) << 32) |
		       get32(g_comp.payload + 20 + 8U * i);
	return status;
}

/* ---- units ------------------------------------------------------------ */

static void put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

/* A DVD SPU of `size` bytes (at least 64): a 16x4 area shown from its first
 * sequence, written at `d`. */
static void make_spu(uint8_t *d, uint32_t size)
{
	uint32_t s = size - 48U;
	uint32_t p = s + 4U;

	memset(d, 0, size);
	put16(d, size);
	put16(d + 2, s);
	d[p++] = 0x01;
	d[p++] = 0x03;
	put16(d + p, 0x4321);
	p += 2;
	d[p++] = 0x04;
	put16(d + p, 0xFFFF);
	p += 2;
	d[p++] = 0x05;
	d[p++] = 0x00;
	d[p++] = 0x00;
	d[p++] = 0x0F;
	d[p++] = 0x00;
	d[p++] = 0x00;
	d[p++] = 0x03;
	d[p++] = 0x06;
	put16(d + p, 4);
	p += 2;
	put16(d + p, 6);
	p += 2;
	d[p++] = 0xFF;
	put16(d + s + 2, s);
}

static uint16_t send_unit(const struct buffer *b, uint32_t buffer_offset,
	                      uint32_t length, uint32_t pts_lo,
	                      uint32_t unit_offset, uint32_t flags)
{
	uint32_t a[10] = { b->handle, buffer_offset, length,
		               SDK_MEDIA_SUBPICTURE_FORMAT_DVD_SPU, 0U, pts_lo,
		               0U, 0U, unit_offset, flags };

	return sub(SDK_MEDIA_SUBPICTURE_CMD_UNIT, a);
}

/* ---- tests ------------------------------------------------------------ */

static void test_handler(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	struct buffer b = alloc_buffer(65536U);
	uint32_t config[10] = { SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U, 0U,
		                    (720U << 16) | 576U, 0, 0, 0, 0, 0, 0 };
	uint32_t a[10];
	uint32_t flags;
	uint64_t v[4];
	unsigned i;

	CHECK(b.handle != 0U && b.ptr != NULL);
	open_session();

	/* Payload size, session and command are checked first. */
	CHECK(sub_len(MEDIA_SESSION, SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config,
	              47U) == SDK_STATUS_BAD_REQUEST);
	CHECK(sub_len(MEDIA_SESSION + 1U, SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config,
	              48U) == SDK_STATUS_BAD_HANDLE);
	CHECK(sub(9U, config) == SDK_STATUS_BAD_REQUEST);
	CHECK(sub(0U, config) == SDK_STATUS_BAD_REQUEST);
	CHECK(l->session == 0U);

	/* CONFIG replies with the session's state, flags clear. */
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config) == SDK_STATUS_OK);
	CHECK(comp_payload_len() == 48U);
	CHECK(get32(g_comp.payload) == MEDIA_SESSION);
	CHECK(get32(g_comp.payload + 4) == SDK_MEDIA_SESSION_STATE_NEED_INPUT);
	CHECK(get32(g_comp.payload + 44) == SDK_MEDIA_SESSION_RESULT_NEED_INPUT);
	CHECK(l->session == MEDIA_SESSION && l->raster_w == 720U);
	/* STREAM is refused, with or without FILTER, and leaves the layer as it
	 * was. */
	config[0] = SDK_MEDIA_SUBPICTURE_SOURCE_STREAM;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config) ==
	      SDK_STATUS_UNSUPPORTED);
	config[2] = SDK_MEDIA_SUBPICTURE_FILTER;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config) ==
	      SDK_STATUS_UNSUPPORTED);
	CHECK(l->session == MEDIA_SESSION && layer_blocks() == 1U &&
	      l->filter == 0U);
	/* HOST with FILTER is accepted and stored; the next CONFIG replaces it. */
	config[0] = SDK_MEDIA_SUBPICTURE_SOURCE_HOST;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config) == SDK_STATUS_OK);
	CHECK(l->session == MEDIA_SESSION && layer_blocks() == 1U &&
	      l->filter == 1U);
	config[2] = 0U;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config) == SDK_STATUS_OK);
	CHECK(l->filter == 0U);

	/* CLUT: the 64 bytes at the buffer offset, copied at once. */
	memset(b.ptr, 0, 64U + 64U);
	b.ptr[64 + 1] = 180;
	a[0] = b.handle;
	a[1] = 64U;
	a[2] = 0U;
	a[3] = 9000U;
	a[4] = a[5] = a[6] = a[7] = a[8] = a[9] = 0U;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CLUT, a) == SDK_STATUS_OK);
	CHECK(l->clut.pending[0].used && l->clut.pending[0].colors[0].y == 180U);
	b.ptr[64 + 1] = 0;	/* the card keeps its own copy */
	CHECK(l->clut.pending[0].colors[0].y == 180U);
	a[0] = b.handle + 100U;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CLUT, a) == SDK_STATUS_BAD_HANDLE);
	a[0] = b.handle;
	a[1] = 65536U - 63U;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CLUT, a) == SDK_STATUS_BAD_REQUEST);
	a[1] = 66U;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CLUT, a) == SDK_STATUS_BAD_REQUEST);
	CHECK(!l->clut.pending[1].used);
	/* Two pending CLUTs fill the timeline: BUSY and its flag. */
	a[1] = 0U;
	a[3] = 9500U;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CLUT, a) == SDK_STATUS_OK);
	a[3] = 9900U;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CLUT, a) == SDK_STATUS_BUSY);

	/* HIGHLIGHT has no buffer. */
	a[0] = (10U << 16) | 50U;
	a[1] = (20U << 16) | 40U;
	a[2] = 0x1234ABCDU;
	a[3] = 0U;
	a[4] = 1000U;
	a[5] = 0xFFFFFFFFU;
	a[6] = 0xFFFFFFFFU;
	a[7] = 0U;
	a[8] = a[9] = 0U;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_HIGHLIGHT, a) == SDK_STATUS_OK);
	CHECK(l->highlight.pending[0].used &&
	      l->highlight.pending[0].h.colcon == 0x1234ABCDU);

	/* A unit from the buffer: the bytes sit in a block of the layer owner. */
	make_spu(b.ptr, 100U);
	CHECK(send_unit(&b, 0U, 100U, 1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->n_units == 1U && layer_blocks() == 2U);
	CHECK(memcmp((const void *)(uintptr_t)l->unit_addr[0], b.ptr, 100U) == 0);
	CHECK(card_pool_block_owned(&card_pool, l->unit_addr[0], 100U,
	                            SDK_MEDIA_LAYER_OWNER));
	/* The reply is the session state, with the one-shot flags untouched. */
	CHECK(get32(g_comp.payload) == MEDIA_SESSION && comp_payload_len() == 48U);

	/* Four units fill the queue; the fifth is BUSY with the backpressure
	 * flag in its reply, and nothing changes. */
	for (i = 0; i < 3U; i++)
		CHECK(send_unit(&b, 0U, 100U, 2000U + i, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->n_units == 4U);
	CHECK(send_unit(&b, 0U, 100U, 3000U, 0U, 0U) == SDK_STATUS_BUSY);
	CHECK(comp_payload_len() == 48U &&
	      get32(g_comp.payload) == MEDIA_SESSION &&
	      (get32(g_comp.payload + 44) &
	       SDK_MEDIA_SESSION_RESULT_BACKPRESSURE) != 0U);
	CHECK(l->n_units == 4U && !l->partial.active && layer_blocks() == 5U);
	/* A replace unit is accepted and the old queue goes at its end. */
	CHECK(send_unit(&b, 0U, 100U, 4000U, 0U,
	                SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) == SDK_STATUS_OK);
	CHECK(l->n_units == 1U && l->units[0].start == 4000U &&
	      layer_blocks() == 2U);

	/* A 40 KiB unit in 16 KiB windows of the buffer. */
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CLEAR, NULL) == SDK_STATUS_OK);
	CHECK(l->n_units == 0U && layer_blocks() == 1U);
	make_spu(b.ptr, 40960U);
	CHECK(send_unit(&b, 0U, 16384U, 1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->partial.active && l->n_units == 0U);
	CHECK(send_unit(&b, 16384U, 16384U, 1000U, 16384U, 0U) == SDK_STATUS_OK);
	CHECK(l->partial.active);
	CHECK(send_unit(&b, 32768U, 8192U, 1000U, 32768U, 0U) == SDK_STATUS_OK);
	CHECK(!l->partial.active && l->n_units == 1U &&
	      l->units[0].length == 40960U);
	CHECK(memcmp((const void *)(uintptr_t)l->unit_addr[0], b.ptr, 40960U) == 0);

	/* A wrong offset answers BAD_REQUEST and drops the partial. */
	CHECK(send_unit(&b, 0U, 16384U, 2000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->partial.active);
	CHECK(send_unit(&b, 16384U, 16384U, 2000U, 20000U, 0U) ==
	      SDK_STATUS_BAD_REQUEST);
	CHECK(!l->partial.active && l->n_units == 1U && layer_blocks() == 2U);
	/* A fragment the buffer cannot supply ends the unit too. */
	CHECK(send_unit(&b, 0U, 16384U, 2000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(send_unit(&b, 60000U, 16384U, 2000U, 16384U, 0U) ==
	      SDK_STATUS_BAD_REQUEST);
	CHECK(!l->partial.active && layer_blocks() == 2U);
	CHECK(send_unit(&b, 0U, 16384U, 2000U, 0U, 0U) == SDK_STATUS_OK);
	b.handle += 100U;
	CHECK(send_unit(&b, 16384U, 16384U, 2000U, 16384U, 0U) ==
	      SDK_STATUS_BAD_HANDLE);
	b.handle -= 100U;
	CHECK(!l->partial.active && layer_blocks() == 2U);
	/* A fragment over 64 KiB is refused by the layer's own limit: the
	 * buffer is larger than that, so the mailbox range check passes, and
	 * the INDEX8 unit is larger than the fragment, so the fragment-over-unit
	 * check cannot refuse it either. */
	{
		struct buffer big = alloc_buffer(131072U);
		uint32_t i8[10] = { big.handle, 0U, 65537U,
			                SDK_MEDIA_SUBPICTURE_FORMAT_INDEX8, 0U, 2000U,
			                0U, (300U << 16) | 300U, 0U, 0U };

		CHECK(big.handle != 0U && big.ptr != NULL);
		/* the first fragment */
		CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_UNIT, i8) ==
		      SDK_STATUS_BAD_REQUEST);
		CHECK(!l->partial.active && l->n_units == 1U);
		/* a later fragment ends the unit being received */
		i8[2] = 16384U;
		CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_UNIT, i8) == SDK_STATUS_OK);
		CHECK(l->partial.active);
		i8[2] = 65537U;
		i8[8] = 16384U;
		CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_UNIT, i8) ==
		      SDK_STATUS_BAD_REQUEST);
		CHECK(!l->partial.active && l->n_units == 1U);
	}

	/* Page 7 through the dispatcher. */
	CHECK(status_page(SDK_MEDIA_STATUS_SUBPICTURE, &flags, v) ==
	      SDK_STATUS_OK);
	CHECK(flags == (SDK_MEDIA_SUBPICTURE_STATUS_CONFIGURED |
	                SDK_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN));
	CHECK((v[0] >> 32) == l->received && l->received == 6U);
	CHECK(v[1] == SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES);
	CHECK(v[3] == (SDK_MEDIA_SUBPICTURE_SUPPORT_SOURCE_HOST |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_FORMAT_DVD_SPU |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8 |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_FORCED_ONLY |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_HOLD_LAST |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_FILTER));
	CHECK(v[3] == 0x70302U);
	CHECK(status_page(SDK_MEDIA_STATUS_SUBPICTURE + 1U, &flags, v) ==
	      SDK_STATUS_BAD_REQUEST);
}

/* The owner's release closes its session directly (no core 1), and the layer
 * memory goes with it. A second release finds nothing. */
static void test_client_release(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	struct buffer b;
	uint32_t config[10] = { SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U, 0U,
		                    (720U << 16) | 576U, 0, 0, 0, 0, 0, 0 };
	uint32_t flags;
	uint64_t v[4];

	CHECK(release_client() == SDK_STATUS_OK);
	CHECK(layer_blocks() == 0U);
	b = alloc_buffer(4096U);
	open_session();
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config) == SDK_STATUS_OK);
	make_spu(b.ptr, 100U);
	CHECK(send_unit(&b, 0U, 100U, 1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(layer_blocks() == 2U);
	/* Another client's release leaves the layer alone. */
	{
		uint16_t status = call(SDK_OP_CLIENT_RELEASE, 2U, NULL, 0U);

		CHECK(status == SDK_STATUS_OK);
	}
	CHECK(layer_blocks() == 2U && l->n_units == 1U);

	CHECK(release_client() == SDK_STATUS_OK);
	CHECK(layer_blocks() == 0U && l->session == 0U && l->n_units == 0U);
	CHECK(release_client() == SDK_STATUS_OK);
	CHECK(layer_blocks() == 0U);

	/* A new session reports page 7 all zero and starts from a clean layer. */
	open_session();
	CHECK(status_page(SDK_MEDIA_STATUS_SUBPICTURE, &flags, v) ==
	      SDK_STATUS_OK);
	CHECK(flags == 0U && v[0] == 0U && v[1] == 0U && v[2] == 0U && v[3] == 0U);
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CLEAR, NULL) == SDK_STATUS_BAD_REQUEST);
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config) == SDK_STATUS_OK);
	CHECK(l->n_units == 0U && layer_blocks() == 1U);
	CHECK(release_client() == SDK_STATUS_OK);
	CHECK(layer_blocks() == 0U);
}

static uint16_t refresh_op(uint32_t session, uint32_t value_lo, uint32_t flags,
	                       uint16_t payload_len)
{
	uint8_t payload[48];

	memset(payload, 0, sizeof(payload));
	put32(payload, session);
	put32(payload + 8, value_lo);
	put32(payload + 12, flags);
	return call(SDK_OP_MEDIA_SESSION_REFRESH, CLIENT, payload, payload_len);
}

/* REFRESH (0x0b10) reaches the session through the dispatcher and answers
 * for the layer's state: no layer, no HOLD_LAST and no capture are all
 * BAD_REQUEST, and the command payload is checked like PRESENT's. */
static void test_refresh_dispatch(void)
{
	uint32_t config[10] = { SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U, 0U, 0U,
		                    0U, 0U, 0U, 0U, 0U, 0U };

	open_session();
	CHECK(refresh_op(MEDIA_SESSION, 0U, 0U, 47U) == SDK_STATUS_BAD_REQUEST);
	CHECK(refresh_op(MEDIA_SESSION, 1U, 0U, 48U) == SDK_STATUS_BAD_REQUEST);
	CHECK(refresh_op(MEDIA_SESSION, 0U, 1U, 48U) == SDK_STATUS_BAD_REQUEST);
	CHECK(refresh_op(0U, 0U, 0U, 48U) == SDK_STATUS_BAD_REQUEST);
	CHECK(refresh_op(MEDIA_SESSION + 1U, 0U, 0U, 48U) ==
	      SDK_STATUS_BAD_HANDLE);
	/* Never configured. */
	CHECK(refresh_op(MEDIA_SESSION, 0U, 0U, 48U) == SDK_STATUS_BAD_REQUEST);
	/* Configured without HOLD_LAST. */
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config) == SDK_STATUS_OK);
	CHECK(refresh_op(MEDIA_SESSION, 0U, 0U, 48U) == SDK_STATUS_BAD_REQUEST);
	/* With HOLD_LAST, but nothing was ever presented. */
	config[2] = SDK_MEDIA_SUBPICTURE_HOLD_LAST;
	CHECK(sub(SDK_MEDIA_SUBPICTURE_CMD_CONFIG, config) == SDK_STATUS_OK);
	CHECK(refresh_op(MEDIA_SESSION, 0U, 0U, 48U) == SDK_STATUS_BAD_REQUEST);
	CHECK(release_client() == SDK_STATUS_OK);
	CHECK(layer_blocks() == 0U);
}

int main(void)
{
	/* The audio-stream table lives at a fixed firmware address; the
	 * client-release chain reads it. */
	CHECK(mmap((void *)(uintptr_t)SDK_AUDIO_STREAMS_ADDRESS,
	           SDK_AUDIO_STREAMS_MAX_BYTES, PROT_READ | PROT_WRITE,
	           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
	           0) != MAP_FAILED);
	CHECK(mmap((void *)(uintptr_t)POOL_BASE, POOL_SIZE,
	           PROT_READ | PROT_WRITE,
	           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
	           0) != MAP_FAILED);
	if (failures != 0)
		return 1;
	card_pool_init(&card_pool);
	card_pool_add_range(&card_pool, POOL_BASE, POOL_BASE + POOL_SIZE, 0);
	card_pool_open_range(&card_pool, 0);
	taskq_init(&g_shared.queue);
	sdk_media_session_init();
	test_handler();
	test_client_release();
	test_refresh_dispatch();
	if (failures != 0) {
		printf("subpicture_handler_test: %d of %d checks FAILED\n",
		       failures, checks);
		return 1;
	}
	printf("subpicture_handler_test: %d checks passed\n", checks);
	return 0;
}
