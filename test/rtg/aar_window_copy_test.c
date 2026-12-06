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

enum { BLOCK_BYTES = 256, LARGE_BYTES = 65 * BLOCK_BYTES, GUARD = 0xa5 };
static uint8_t vram[LARGE_BYTES];
static uint8_t heap[BLOCK_BYTES * 3 + LARGE_BYTES];
static uint8_t control[BLOCK_BYTES];
static uint32_t heap_base;

#define VRAM_BASE (Z3_P96_VRAM_END - sizeof(vram))
#define BOARD(addr) ((uint32_t)(addr) - ADDR_ADJ)

static uint8_t *card_ptr(uint32_t address)
{
	if (address >= VRAM_BASE && address < Z3_P96_VRAM_END)
		return vram + (address - VRAM_BASE);
	if (address >= heap_base && address - heap_base < sizeof(heap))
		return heap + (address - heap_base);
	CHECK(address == Z3_SCRATCH_ADDR);
	return control;
}

static void test_pitched_to_vram(uint32_t src)
{
	const struct aar_window_copy_args args = {
		BOARD(src), BOARD(Z3_P96_VRAM_END - 44), 11, 13, 5,
	};
	uint8_t expected[sizeof(vram)];
	memset(vram, GUARD, sizeof(vram));
	memset(expected, GUARD, sizeof(expected));
	for (size_t row = 0; row < 4; ++row)
		for (size_t col = 0; col < 5; ++col)
			expected[sizeof(vram) - 44 + row * 13 + col] = heap[row * 11 + col];

	CHECK(aar_window_copy_rows(&args, 4, card_ptr));
	CHECK(memcmp(vram, expected, sizeof(vram)) == 0);
}

static void test_contiguous_to_heap(uint32_t src, uint32_t dst)
{
	const struct aar_window_copy_args args = { BOARD(src), BOARD(dst), 16, 16, 16 };
	uint8_t *dest = card_ptr(dst);
	memset(dest, GUARD, BLOCK_BYTES);
	CHECK(aar_window_copy_rows(&args, 16, card_ptr));
	CHECK(memcmp(dest, card_ptr(src), BLOCK_BYTES) == 0);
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
		{ "source interior",      { s + 1, v, 4, 4, 4 }, 1 },
		{ "dest interior",        { s, d + 1, 4, 4, 4 }, 1 },
		{ "source freed",         { f, v, 4, 4, 4 }, 1 },
		{ "dest freed",           { s, f, 4, 4, 4 }, 1 },
		{ "source crosses block", { s, v, 255, 4, 4 }, 2 },
		{ "dest crosses block",   { s, d, 4, 255, 4 }, 2 },
		{ "dest crosses VRAM",    { s, BOARD(Z3_P96_VRAM_END - 4), 4, 4, 4 }, 2 },
		{ "source control range", { c, v, 4, 4, 4 }, 1 },
		{ "dest control range",   { s, c, 4, 4, 4 }, 1 },
		{ "source address wrap",  { UINT32_MAX, v, 4, 4, 4 }, 1 },
		{ "dest address wrap",    { s, UINT32_MAX, 4, 4, 4 }, 1 },
	};
	uint8_t before_vram[sizeof(vram)], before_heap[sizeof(heap)], before_control[sizeof(control)];
	memcpy(before_vram, vram, sizeof(vram));
	memcpy(before_heap, heap, sizeof(heap));
	memcpy(before_control, control, sizeof(control));

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
		if (aar_window_copy_rows(&cases[i].args, cases[i].rows, card_ptr) ||
		    memcmp(vram, before_vram, sizeof(vram)) ||
		    memcmp(heap, before_heap, sizeof(heap)) ||
		    memcmp(control, before_control, sizeof(control))) {
			fprintf(stderr, "invalid copy accepted or wrote data: %s\n", cases[i].name);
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

	test_pitched_to_vram(src);
	test_contiguous_to_heap(src, dst);
	test_refusals(src, dst, freed, large);
	puts("aar_window_copy_test: ok");
	return 0;
}
