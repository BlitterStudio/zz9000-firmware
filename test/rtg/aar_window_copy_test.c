/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>

#include "aar_window_copy.h"
#include "sdk_smp_lock.h"

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
		exit(EXIT_FAILURE); \
	} \
} while (0)

/* The test uses the real allocator with a single host thread. */
int smp_cpu_id(void) { return 0; }
uint32_t smp_local_irq_save(void) { return 0; }
void smp_local_irq_restore(uint32_t state) { (void)state; }
void smp_raw_spin_lock(volatile uint32_t *word) { *word = 1; }
int smp_raw_spin_try_lock(volatile uint32_t *word)
{
	if (*word)
		return 0;
	*word = 1;
	return 1;
}
void smp_raw_spin_unlock(volatile uint32_t *word) { *word = 0; }

enum { BLOCK_BYTES = 256, LARGE_BYTES = 27 * 5120, LINE = 32, GUARD = 0xa5 };
static uint8_t vram[LARGE_BYTES], valid[LARGE_BYTES / LINE];
static uint8_t ddr[LARGE_BYTES];
static _Alignas(LINE) uint8_t posted[LARGE_BYTES];
static const uint8_t blank[LARGE_BYTES];
static _Alignas(LINE) uint8_t heap[BLOCK_BYTES * 3 + LARGE_BYTES];
static uint8_t control[BLOCK_BYTES];
static uint32_t heap_base;

#define VRAM_BASE (Z3_P96_VRAM_END - sizeof(vram))
#define BOARD(addr) ((uint32_t)(addr) - ADDR_ADJ)

/* Start with dirty cached neighbours. The display sees DDR, not the
 * cache or the NC writes still in the write buffer. */
static void reset_vram(void)
{
	memset(vram, GUARD, sizeof(vram));
	memset(valid, 1, sizeof(valid));
	memset(ddr, 0, sizeof(ddr));
	memset(posted, 0, sizeof(posted));
}

static void write_back(intptr_t address, uint32_t length, int invalidate)
{
	size_t start = address - VRAM_BASE;
	CHECK(start < sizeof(vram) && length <= sizeof(vram) - start);
	for (size_t i = start / LINE * LINE; i < start + length; i += LINE) {
		if (!valid[i / LINE])
			continue;
		memcpy(ddr + i, vram + i, LINE);
		memcpy(posted + i, vram + i, LINE);
		valid[i / LINE] = !invalidate;
	}
}

void l2_maint_dcache_clean_written_range(intptr_t address, uint32_t length)
{
	write_back(address, length, 0);
}

void l2_maint_dcache_prepare_nc_range(intptr_t address, uint32_t length)
{
	write_back(address, length, 1);
}

void l2_maint_dcache_publish_nc_range(intptr_t address, uint32_t length)
{
	size_t start = address - P96_VRAM_NC_ALIAS(VRAM_BASE);
	CHECK(start < sizeof(ddr) && length <= sizeof(ddr) - start);
	memcpy(ddr + start, posted + start, length);
}

static uint8_t *card_ptr(uint32_t address)
{
	if (address >= P96_VRAM_NC_ALIAS(VRAM_BASE) && address < P96_VRAM_NC_ALIAS(Z3_P96_VRAM_END))
		return posted + (address - P96_VRAM_NC_ALIAS(VRAM_BASE));
	if (address >= VRAM_BASE && address < Z3_P96_VRAM_END) {
		/* A returned pointer can span multiple lines. Refill any misses. */
		for (size_t i = 0; i < sizeof(vram); i += LINE) {
			if (!valid[i / LINE]) {
				memcpy(vram + i, ddr + i, LINE);
				valid[i / LINE] = 1;
			}
		}
		return vram + (address - VRAM_BASE);
	}
	if (address >= heap_base && address - heap_base < sizeof(heap))
		return heap + (address - heap_base);
	CHECK(address == Z3_SCRATCH_ADDR);
	return control;
}

static void test_vram(uint32_t src)
{
	const uint32_t dst = Z3_P96_VRAM_END - 44;
	const size_t offset = dst - VRAM_BASE, first = sizeof(vram) - 2 * LINE;
	const struct {
		uint16_t src_pitch, dst_pitch, width;
		struct aar_window_scanout scanout;
		int visible;
	} cases[] = {
		/* Only the final byte of the last pitched row is on screen. */
		{ 11, 13, 5, { dst + 43, 1, 0, 1 }, 1 },
		{ 11, 13, 5, { dst + 5, 8, 0, 1 }, 1 }, /* inside the pitch gap */
		{ 10, 10, 10, { dst - 32, 64, 0, 1 }, 1 },
		{ 11, 13, 5, { dst, 44, 0, 0 }, 1 },
		{ 11, 13, 5, { VRAM_BASE, 44, dst, 1 }, 1 }, /* other split screen */
		/* Adjacent and empty scanouts leave staging writes cached. */
		{ 11, 13, 5, { dst - 32, 32, 0, 1 }, 0 },
		{ 10, 10, 10, { dst + 40, 4, VRAM_BASE, 1 }, 0 },
		{ 11, 13, 5, { dst + 1, 0, 0, 1 }, 0 },
	};
	uint8_t expected[sizeof(vram)];

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		const struct aar_window_copy_args args = {
			BOARD(src), BOARD(dst), cases[i].src_pitch, cases[i].dst_pitch, cases[i].width,
		};
		reset_vram();
		memset(expected, GUARD, sizeof(expected));
		for (size_t row = 0; row < 4; ++row)
			memcpy(expected + offset + row * args.dst_pitch,
			       heap + row * args.src_pitch, args.row_bytes);

		CHECK(aar_window_copy_rows(&args, 4, &cases[i].scanout, card_ptr));
		if (!cases[i].visible) {
			CHECK(memcmp(vram, expected, sizeof(vram)) == 0);
			CHECK(memcmp(ddr, blank, sizeof(ddr)) == 0);
			continue;
		}
		CHECK(memcmp(ddr + first, expected + first, 2 * LINE) == 0);
		if (cases[i].scanout.nc_alias) {
			/* Another writer changes a neighbour in DDR. A cached store
			 * on that line must not resurrect stale pixels or neighbours. */
			ddr[offset - 2] = expected[offset - 2] = 0x37;
			*card_ptr(dst - 1) = expected[offset - 1] = 0x48;
			l2_maint_dcache_clean_written_range(dst - 1, 1);
			CHECK(memcmp(ddr + first, expected + first, 2 * LINE) == 0);
		}
		CHECK(memcmp(vram, expected, sizeof(vram)) == 0);
	}
}

static void test_nc_row_edges(uint32_t src)
{
	enum { ROWS = 16 };
	const struct aar_window_scanout scanout = { VRAM_BASE, sizeof(vram), 0, 1 };
	const struct {
		uint16_t width, src_pitch, dst_pitch, offset;
	} cases[] = {
		/* Odd pitches visit every byte alignment within a vector. */
		{ 1023, 1025, 1029, 7 }, { 1024, 1027, 1031, 0 },
		{ 1025, 1029, 1035, 15 }, { 1056, 1059, 1061, 3 },
		{ 1057, 1061, 1063, 1 }, { 1087, 1089, 1093, 7 },
		{ 5032, 5040, 5120, 16 },
		{ 8192, 8192, 8192, 3 },
	};
	uint8_t *pixels = card_ptr(src);
	uint8_t expected[sizeof(vram)];

	reset_vram();
	for (size_t i = 0; i < LARGE_BYTES; ++i)
		pixels[i] = (uint8_t)(i * 2654435761u >> 13) & 0x7f; /* never GUARD */

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		const size_t offset = LINE + cases[i].offset;
		const struct aar_window_copy_args args = {
			BOARD(src), BOARD(VRAM_BASE + offset), cases[i].src_pitch,
			cases[i].dst_pitch, cases[i].width,
		};
		memset(ddr, GUARD, sizeof(ddr));
		memset(posted, GUARD, sizeof(posted));
		memset(expected, GUARD, sizeof(expected));
		for (size_t row = 0; row < ROWS; ++row)
			memcpy(expected + offset + row * args.dst_pitch,
			       pixels + row * args.src_pitch, args.row_bytes);

		CHECK(aar_window_copy_rows(&args, ROWS, &scanout, card_ptr));
		CHECK(memcmp(ddr, expected, sizeof(ddr)) == 0);
		/* Publication copies only the span, hiding stray stores beyond it. */
		CHECK(memcmp(posted, expected, sizeof(posted)) == 0);
	}
}

/* Cross the whole-cache threshold with the pitches of a 1258-pixel
 * window on a 1280-pixel BGRA screen. Both edges share dirty lines. */
static void test_large_window(uint32_t src)
{
	const struct aar_window_scanout scanout = { VRAM_BASE, sizeof(vram), 0, 1 };
	const struct aar_window_copy_args args = {
		BOARD(src), BOARD(VRAM_BASE + 16), 5040, 5120, 5032,
	};
	uint8_t *pixels = card_ptr(src);

	reset_vram();
	for (unsigned frame = 1; frame <= 2; ++frame) {
		*card_ptr(VRAM_BASE + 15) = (uint8_t)frame;
		for (unsigned y = 0; y < 27; ++y)
			memset(pixels + y * args.src_pitch, frame + y, args.row_bytes);
		CHECK(aar_window_copy_rows(&args, 27, &scanout, card_ptr));
		for (unsigned y = 0; y < 27; ++y) {
			const uint8_t *line = ddr + y * args.dst_pitch + 16;
			CHECK(!memcmp(line, pixels + y * args.src_pitch, args.row_bytes));
			CHECK(line[-1] == (y ? GUARD : frame) && line[args.row_bytes] == GUARD);
		}
	}
}

static void test_contiguous_to_heap(uint32_t src, uint32_t dst)
{
	const struct aar_window_copy_args args = { BOARD(src), BOARD(dst), 16, 16, 16 };
	const struct aar_window_scanout scanout = { dst, BLOCK_BYTES, 0, 1 };
	uint8_t *dest = card_ptr(dst);
	reset_vram();
	memset(dest, GUARD, BLOCK_BYTES);
	CHECK(aar_window_copy_rows(&args, 16, &scanout, card_ptr));
	CHECK(memcmp(dest, card_ptr(src), BLOCK_BYTES) == 0);
	CHECK(memcmp(ddr, blank, sizeof(ddr)) == 0);
}

/* Pixels can lie behind an app's own data in the same block, and a rectangle
 * of a surface starts wherever its corner is. */
static void test_interior(uint32_t src, uint32_t dst)
{
	const struct aar_window_scanout scanout = { 0 };
	const struct aar_window_copy_args to_vram = {
		BOARD(src + 37), BOARD(VRAM_BASE + 5), 64, 48, 20
	};
	const struct aar_window_copy_args to_heap = {
		BOARD(src + 37), BOARD(dst + 3), 64, 48, 20
	};
	const struct aar_window_copy_args to_end = {
		BOARD(src + BLOCK_BYTES - 4), BOARD(dst + BLOCK_BYTES - 4), 4, 4, 4
	};
	uint8_t *dest = card_ptr(dst);

	reset_vram();
	memset(dest, GUARD, BLOCK_BYTES);
	CHECK(aar_window_copy_rows(&to_vram, 4, &scanout, card_ptr));
	CHECK(aar_window_copy_rows(&to_heap, 4, &scanout, card_ptr));
	for (uint32_t i = 0; i < BLOCK_BYTES; ++i) {
		uint32_t v = i - 5, h = i - 3;
		CHECK(vram[i] == (v < 4 * 48 && v % 48 < 20 ? 37 + v / 48 * 64 + v % 48 : GUARD));
		CHECK(dest[i] == (h < 4 * 48 && h % 48 < 20 ? 37 + h / 48 * 64 + h % 48 : GUARD));
	}
	CHECK(aar_window_copy_rows(&to_end, 1, &scanout, card_ptr));
	CHECK(memcmp(dest + BLOCK_BYTES - 4, card_ptr(src) + BLOCK_BYTES - 4, 4) == 0);
}

static void test_refusals(uint32_t src, uint32_t dst, uint32_t freed, uint32_t large)
{
	const uint32_t s = BOARD(src), d = BOARD(dst), f = BOARD(freed);
	const uint32_t l = BOARD(large);
	const uint32_t v = BOARD(VRAM_BASE), c = BOARD(Z3_SCRATCH_ADDR);
	const struct {
		const char *name;
		struct aar_window_copy_args args;
		uint16_t rows;
	} cases[] = {
		{ "zero rows",            { s, v, 4, 4, 4 }, 0 },
		{ "zero row bytes",       { s, v, 4, 4, 0 }, 1 },
		{ "too many rows",        { l, v, 1, 1, 1 }, 4097 },
		{ "row too wide",         { l, v, 16385, 16385, 16385 }, 1 },
		{ "short source pitch",   { s, v, 3, 4, 4 }, 2 },
		{ "short dest pitch",     { s, v, 4, 3, 4 }, 2 },
		{ "aliased spans",        { s, s, 4, 5, 4 }, 2 },
		{ "source in P96 VRAM",   { v, d, 4, 4, 4 }, 1 },
		{ "source freed",         { f, v, 4, 4, 4 }, 1 },
		{ "dest freed",           { s, f, 4, 4, 4 }, 1 },
		{ "source freed inside",  { f + 8, v, 4, 4, 4 }, 1 },
		{ "source crosses block", { s, v, 255, 4, 4 }, 2 },
		{ "dest crosses block",   { s, d, 4, 255, 4 }, 2 },
		{ "source past its end",  { s + BLOCK_BYTES - 3, v, 4, 4, 4 }, 1 },
		{ "dest past its end",    { s, d + BLOCK_BYTES - 3, 4, 4, 4 }, 1 },
		{ "dest crosses VRAM",    { s, BOARD(Z3_P96_VRAM_END - 4), 4, 4, 4 }, 2 },
		{ "source control range", { c, v, 4, 4, 4 }, 1 },
		{ "dest control range",   { s, c, 4, 4, 4 }, 1 },
		{ "source inside control", { c + 64, v, 4, 4, 4 }, 1 },
		{ "dest inside control",  { s, c + 64, 4, 4, 4 }, 1 },
		{ "source address wrap",  { UINT32_MAX, v, 4, 4, 4 }, 1 },
		{ "dest address wrap",    { s, UINT32_MAX, 4, 4, 4 }, 1 },
	};
	const struct aar_window_scanout scanout = { VRAM_BASE, sizeof(vram), 0, 1 };
	uint8_t before_vram[sizeof(vram)], before_heap[sizeof(heap)], before_control[sizeof(control)];
	reset_vram();
	memcpy(before_vram, vram, sizeof(vram));
	memcpy(before_heap, heap, sizeof(heap));
	memcpy(before_control, control, sizeof(control));

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		if (aar_window_copy_rows(&cases[i].args, cases[i].rows, &scanout, card_ptr) ||
		    memcmp(ddr, blank, sizeof(ddr)) || memcmp(posted, blank, sizeof(posted)) ||
		    memcmp(vram, before_vram, sizeof(vram)) ||
		    memcmp(heap, before_heap, sizeof(heap)) ||
		    memcmp(control, before_control, sizeof(control))) {
			fprintf(stderr, "invalid copy accepted or wrote data: %s\n", cases[i].name);
			exit(EXIT_FAILURE);
		}
	}
}

/* The pixel aar-run's scaler and the card both take for (x, y). */
static uint32_t ref_pixel(const uint8_t *src, uint32_t pitch, uint32_t sw, uint32_t sh,
			  uint32_t dw, uint32_t dh, uint32_t bpp, uint32_t x, uint32_t y)
{
	uint32_t sx = (uint32_t)(((2ull * x + 1u) * sw) / (2ull * dw));
	uint32_t sy = (uint32_t)(((2ull * y + 1u) * sh) / (2ull * dh));
	uint32_t v = 0;

	memcpy(&v, src + sy * pitch + sx * bpp, bpp);
	return v;
}

static void test_scale_case(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, uint32_t bpp)
{
	const uint32_t src_pitch = sw * bpp + 12u, dst_pitch = dw * bpp + 20u;
	/* The source ends at its last pixel, so a sanitizer sees an overread. */
	const size_t src_bytes = (size_t)src_pitch * (sh - 1u) + (size_t)sw * bpp;
	const size_t dst_bytes = (size_t)dst_pitch * dh;
	uint8_t *src = malloc(src_bytes);
	uint8_t *raw = malloc(LINE + dst_bytes + LINE);
	uint8_t *line = malloc((size_t)dw * bpp);
	uint8_t *dst;

	CHECK(src && raw && line);
	dst = raw + LINE;
	for (size_t i = 0; i < src_bytes; ++i)
		src[i] = (uint8_t)(i * 2654435761u >> 13);
	memset(raw, GUARD, LINE + dst_bytes + LINE);
	aar_card_scale(src, src_pitch, sw, sh, dst, dst_pitch, dw, dh, bpp, line);
	for (size_t i = 0; i < LINE; ++i)
		CHECK(raw[i] == GUARD && dst[dst_bytes + i] == GUARD);
	for (uint32_t y = 0; y < dh; ++y) {
		for (uint32_t x = 0; x < dw; ++x) {
			uint32_t v = 0;

			memcpy(&v, dst + y * dst_pitch + x * bpp, bpp);
			CHECK(v == ref_pixel(src, src_pitch, sw, sh, dw, dh, bpp, x, y));
		}
		for (uint32_t x = dw * bpp; x < dst_pitch; ++x)
			CHECK(dst[y * dst_pitch + x] == GUARD);	/* padding untouched */
	}
	free(src);
	free(raw);
	free(line);
}

static void test_scale(void)
{
	test_scale_case(384, 224, 1851, 1080, 2);	/* FBNeo into 1080p */
	test_scale_case(640, 480, 1440, 1080, 2);
	test_scale_case(320, 240, 333, 251, 4);
	test_scale_case(320, 200, 640, 400, 1);
	test_scale_case(640, 480, 300, 200, 2);	/* down */
	test_scale_case(1, 1, 7, 5, 4);
	/* Every small width ratio, up and down: a wrong step or carry shows. */
	for (uint32_t bpp = 1; bpp <= 4; bpp <<= 1)
		for (uint32_t sw = 1; sw <= 24; ++sw)
			for (uint32_t dw = 1; dw <= 24; ++dw)
				test_scale_case(sw, 2, dw, 3, bpp);
	/* Equal widths: whole rows, the same size, repeated or skipped. */
	for (uint32_t bpp = 1; bpp <= 4; bpp <<= 1) {
		test_scale_case(17, 9, 17, 9, bpp);
		test_scale_case(333, 200, 333, 451, bpp);
		test_scale_case(333, 451, 333, 200, bpp);
		test_scale_case(1, 3, 1, 8, bpp);
	}

	/* An empty source or rectangle draws nothing. */
	static const uint32_t empty[][4] = {
		{ 0, 4, 0, 4 }, { 0, 4, 4, 4 }, { 4, 0, 4, 4 },
		{ 4, 4, 0, 4 }, { 4, 4, 4, 0 },
	};
	uint8_t src[64] = { 0 }, dst[64], line[16], untouched[64];

	memset(untouched, GUARD, sizeof(untouched));
	for (size_t i = 0; i < sizeof(empty) / sizeof(empty[0]); ++i) {
		memset(dst, GUARD, sizeof(dst));
		aar_card_scale(src, 16, empty[i][0], empty[i][1], dst, 16,
			       empty[i][2], empty[i][3], 4, line);
		CHECK(!memcmp(dst, untouched, sizeof(dst)));
	}
}

static void test_scale_target(uint32_t src, uint32_t freed)
{
	const uint32_t s = BOARD(src), f = BOARD(freed);
	const uint32_t v = BOARD(VRAM_BASE), c = BOARD(Z3_SCRATCH_ADDR);
	struct aar_scale_target t;
	const struct {
		const char *name;
		struct aar_window_copy_args args;
		uint16_t rows;
	} refused[] = {
		{ "zero row bytes",    { s, v, 0, 64, 0 }, 1 },
		{ "row too wide",      { s, v, 0, 16385, 16385 }, 1 },
		{ "short dest pitch",  { s, v, 0, 63, 64 }, 2 },
		{ "too many rows",     { s, v, 0, 64, 64 }, 4097 },
		{ "dest past VRAM",    { s, BOARD(Z3_P96_VRAM_END - 64), 0, 64, 64 }, 2 },
		{ "dest in the heap",  { s, s, 0, 64, 64 }, 1 },
		{ "dest control",      { s, c, 0, 64, 64 }, 1 },
		{ "source in VRAM",    { v, v, 0, 64, 64 }, 1 },
		{ "source freed",      { f, v, 0, 64, 64 }, 1 },
		{ "source interior",   { s + 4, v, 0, 64, 64 }, 1 },
	};

	CHECK(aar_scale_target_from_args(&(struct aar_window_copy_args){ s, v, 0, 64, 48 },
					 4, &t));
	CHECK(t.src == src && t.dst == VRAM_BASE && t.dst_pitch == 64 &&
	      t.row_bytes == 48 && t.rows == 4);
	/* No rows: a drop, for a source live or freed. */
	CHECK(aar_scale_target_from_args(&(struct aar_window_copy_args){ f, 0, 0, 0, 0 }, 0, &t));
	CHECK(t.src == freed && t.rows == 0);
	for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
		if (aar_scale_target_from_args(&refused[i].args, refused[i].rows, &t)) {
			fprintf(stderr, "invalid scale target accepted: %s\n", refused[i].name);
			exit(EXIT_FAILURE);
		}
	}
}

int main(void)
{
	surface_allocator_init(HOST_VISIBLE_HEAP_ADDRESS, HOST_VISIBLE_HEAP_SIZE);
#define RESERVE(address, size) CHECK(surface_allocator_reserve((address), (size)) == 0);
	Z3_HOST_CONTROL_RANGES(RESERVE)
#undef RESERVE

	uint32_t src = surface_allocator_alloc(BLOCK_BYTES);
	uint32_t dst = surface_allocator_alloc(BLOCK_BYTES);
	uint32_t freed = surface_allocator_alloc(BLOCK_BYTES);
	uint32_t large = surface_allocator_alloc(LARGE_BYTES);
	CHECK(src != 0 && dst == src + BLOCK_BYTES && freed == dst + BLOCK_BYTES);
	CHECK(large == freed + BLOCK_BYTES);
	CHECK(surface_allocator_free(freed) == 0);
	heap_base = src;
	for (size_t i = 0; i < BLOCK_BYTES; ++i)
		heap[i] = (uint8_t)i;
	memset(control, GUARD, sizeof(control));

	test_vram(src);
	test_nc_row_edges(large);
	test_large_window(large);
	test_contiguous_to_heap(src, dst);
	test_interior(src, dst);
	test_refusals(src, dst, freed, large);
	test_scale();
	test_scale_target(src, freed);
	puts("aar_window_copy_test: ok");
	return 0;
}
