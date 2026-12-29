/*
 * COPY_SURFACE, SCALE_IMAGE and SCALE_IMAGE_CLIPPED reading the live
 * framebuffer and an ordinary surface, through the production dispatcher
 * (handle_request) and the real pixel routines in sdk_surface.c.
 *
 * The card DDR is modelled twice: `arena` is what the ARM sees (the D-cache),
 * `ddr` is memory behind it. A flush copies arena to ddr, an invalidate copies
 * ddr to arena, so invalidating a range with dirty lines loses them. ARM
 * drawing into the framebuffer exists only in arena until flushed. For
 * ordinary surfaces we simulate a producer that wrote directly to DDR.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "scheduler.h"
#include "sdk_mailbox.h"
#include "video.h"
#include "xil_cache.h"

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

#define FB_W 16U
#define FB_H 8U
#define FB_PITCH (FB_W * 4U)
#define FB_BYTES (FB_PITCH * FB_H)

#define SRC_X 4U
#define SRC_Y 2U
#define RECT_W 8U
#define RECT_H 4U
#define DST_PITCH (RECT_W * 4U)
#define DST_BYTES (DST_PITCH * RECT_H)

#define ARENA_BYTES 8192U

/* ---- hardware seams ---- */

static uint8_t *arena;
static uint8_t ddr[ARENA_BYTES];
static uint32_t heap_used = FB_BYTES;

static int in_arena(uint32_t address, uint32_t length, uint32_t *offset)
{
	uint32_t base = (uint32_t)(uintptr_t)arena;

	if (address < base || length > ARENA_BYTES ||
	    address - base > ARENA_BYTES - length)
		return 0;
	*offset = address - base;
	return 1;
}

void Xil_DCacheFlushRange(uint32_t address, uint32_t length)
{
	uint32_t offset;

	if (in_arena(address, length, &offset))
		memcpy(ddr + offset, arena + offset, length);
}

void Xil_DCacheInvalidateRange(uint32_t address, uint32_t length)
{
	uint32_t offset;

	if (in_arena(address, length, &offset))
		memcpy(arena + offset, ddr + offset, length);
}

void Xil_ICacheInvalidateRange(uint32_t address, uint32_t length)
{
	(void)address;
	(void)length;
}

static struct ZZ_VIDEO_STATE video_state;
static struct zz_video_mode video_mode;

struct ZZ_VIDEO_STATE *video_get_state(void) { return &video_state; }
struct zz_video_mode *get_custom_video_mode_ptr(int mode)
{
	(void)mode;
	return &video_mode;
}

static taskq_shared_t shared;
taskq_shared_t *scheduler_shared(void) { return &shared; }
int scheduler_core1_available(void) { return 1; }
void scheduler_core1_publish(void) {}
int smp_cpu_id(void) { return 0; }
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t saved) { (void)saved; }

uint32_t surface_allocator_total_bytes(void) { return ARENA_BYTES; }

uint32_t surface_allocator_alloc_aligned(uint32_t size, uint32_t alignment)
{
	uint32_t offset = (heap_used + alignment - 1U) & ~(alignment - 1U);

	if (offset > ARENA_BYTES || size > ARENA_BYTES - offset)
		return 0U;
	heap_used = offset + size;
	return (uint32_t)(uintptr_t)(arena + offset);
}

int surface_allocator_owns(uint32_t address, uint32_t length)
{
	uint32_t offset;

	return in_arena(address, length, &offset);
}

/* ---- request plumbing ---- */

static void put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v)
{
	put16(p, v >> 16);
	put16(p + 2, v);
}

static uint32_t get32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

static struct SDKMailboxEntry comp;

static uint16_t call(uint16_t opcode, const uint8_t payload[48],
	uint16_t payload_len)
{
	struct SDKMailboxEntry req;

	memset(&req, 0, sizeof(req));
	memset(&comp, 0, sizeof(comp));
	put32(req.request_id, 1U);
	put16(req.opcode, opcode);
	put16(req.flags, 1U << SDK_ENTRY_CLIENT_ID_SHIFT);
	put16(req.payload_len, payload_len);
	memcpy(req.payload, payload, 48U);
	return sdk_mailbox_test_handle_request(&req, &comp);
}

struct surface {
	uint32_t handle;
	uint32_t offset;	/* into arena and ddr */
};

static struct surface alloc_surface(uint32_t width, uint32_t height)
{
	struct surface s = {0U, 0U};
	uint8_t payload[48];

	memset(payload, 0, sizeof(payload));
	put32(payload, width);
	put32(payload + 4, height);
	put32(payload + 8, SDK_SURFACE_FORMAT_BGRA8888);
	if (call(SDK_OP_ALLOC_SURFACE, payload, 20U) == SDK_STATUS_OK) {
		s.handle = get32(comp.payload);
		s.offset = get32(comp.payload + 4) -
		           (uint32_t)(uintptr_t)arena;
	}
	return s;
}

/* The three reading ops, each moving the same 1:1 rectangle to dst (0,0).
 * The clipped one is limited to the right half of the destination. */

static uint16_t copy_surface(uint32_t src, uint32_t dst)
{
	uint8_t payload[48];

	memset(payload, 0, sizeof(payload));
	put32(payload, src);
	put32(payload + 4, dst);
	put32(payload + 8, SRC_X);
	put32(payload + 12, SRC_Y);
	put32(payload + 24, RECT_W);
	put32(payload + 28, RECT_H);
	return call(SDK_OP_COPY_SURFACE, payload, 48U);
}

static uint16_t scale_image(uint32_t src, uint32_t dst)
{
	uint8_t payload[48];

	memset(payload, 0, sizeof(payload));
	put32(payload, src);
	put32(payload + 4, dst);
	put32(payload + 8, SRC_X);
	put32(payload + 12, SRC_Y);
	put32(payload + 16, RECT_W);
	put32(payload + 20, RECT_H);
	put32(payload + 32, RECT_W);
	put32(payload + 36, RECT_H);
	put32(payload + 40, SDK_SCALE_NEAREST);
	return call(SDK_OP_SCALE_IMAGE, payload, 48U);
}

static uint16_t scale_image_clipped(uint32_t src, uint32_t dst)
{
	uint8_t payload[48];

	memset(payload, 0, sizeof(payload));
	put32(payload, src);
	put32(payload + 4, dst);
	put16(payload + 8, SRC_X);
	put16(payload + 10, SRC_Y);
	put16(payload + 12, RECT_W);
	put16(payload + 14, RECT_H);
	put16(payload + 20, RECT_W);
	put16(payload + 22, RECT_H);
	put16(payload + 24, RECT_W / 2U);	/* clip x, y, w, h */
	put16(payload + 28, RECT_W / 2U);
	put16(payload + 30, RECT_H);
	put32(payload + 32, SDK_SCALE_NEAREST);
	return call(SDK_OP_SCALE_IMAGE_CLIPPED, payload, 48U);
}

static const struct read_op {
	const char *name;
	uint16_t (*run)(uint32_t src, uint32_t dst);
	uint32_t first_column;	/* first destination column written */
} read_ops[] = {
	{"copy", copy_surface, 0U},
	{"scale", scale_image, 0U},
	{"scale clipped", scale_image_clipped, RECT_W / 2U},
};

/* ---- cases ---- */

static void fill_pattern(uint8_t *p)
{
	uint32_t i;

	for (i = 0U; i < FB_W * FB_H; i++)
		put32(p + i * 4U, 0x10203000U + i);
}

static void run_case(const struct read_op *op, uint32_t src_handle,
	struct surface dst)
{
	uint8_t pattern[FB_BYTES];
	uint8_t expected[DST_BYTES];
	const uint32_t x = op->first_column;
	uint32_t y;

	fill_pattern(pattern);
	memset(expected, 0, sizeof(expected));
	for (y = 0U; y < RECT_H; y++) {
		memcpy(expected + y * DST_PITCH + x * 4U,
		       pattern + (SRC_Y + y) * FB_PITCH + (SRC_X + x) * 4U,
		       (RECT_W - x) * 4U);
	}

	memset(arena + dst.offset, 0, DST_BYTES);
	memset(ddr + dst.offset, 0, DST_BYTES);
	CHECK(op->run(src_handle, dst.handle) == SDK_STATUS_OK);
	CHECK(memcmp(arena + dst.offset, expected, DST_BYTES) == 0);
	/* The destination must also be visible in DDR. */
	CHECK(memcmp(ddr + dst.offset, expected, DST_BYTES) == 0);
}

/* Freshly drawn pixels are dirty in the cache and stale in DDR. Reading the
 * framebuffer must use them and leave all of them, inside and outside the
 * source rectangle, in place. */
static void test_framebuffer_source(const struct read_op *op,
	struct surface dst)
{
	uint8_t drawn[FB_BYTES];

	fill_pattern(drawn);
	memcpy(arena, drawn, FB_BYTES);
	memset(ddr, 0x5A, FB_BYTES);
	run_case(op, SDK_SURFACE_HANDLE_FRAMEBUFFER, dst);
	CHECK(memcmp(arena, drawn, FB_BYTES) == 0);
}

/* The host wrote DDR behind stale cache lines: the read must see its data. */
static void test_host_written_source(const struct read_op *op,
	struct surface src, struct surface dst)
{
	memset(arena + src.offset, 0x5A, FB_BYTES);
	fill_pattern(ddr + src.offset);
	run_case(op, src.handle, dst);
}

int main(void)
{
	struct surface src;
	struct surface dst;
	uint32_t i;

	arena = mmap(NULL, ARENA_BYTES, PROT_READ | PROT_WRITE,
	             MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	if (arena == MAP_FAILED) {
		printf("FAIL: no 32-bit mapping\n");
		return 1;
	}

	video_state.framebuffer = (uint32_t *)(void *)arena;
	video_state.colormode = MNTVA_COLOR_32BIT;
	video_state.vmode_hsize = FB_W;
	video_state.vmode_vdma_rows = FB_H;

	src = alloc_surface(FB_W, FB_H);
	dst = alloc_surface(RECT_W, RECT_H);
	CHECK(src.handle != 0U && dst.handle != 0U);
	if (src.handle == 0U || dst.handle == 0U)
		return 1;

	for (i = 0U; i < sizeof(read_ops) / sizeof(read_ops[0]); i++) {
		int before = failures;

		test_framebuffer_source(&read_ops[i], dst);
		test_host_written_source(&read_ops[i], src, dst);
		if (failures != before)
			printf("  in %s\n", read_ops[i].name);
	}
	printf("%d checks, %d failures\n", checks, failures);
	return failures != 0;
}
