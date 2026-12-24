/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The page logic of tear-free native MiniGL presents, against a model of the
 * display: a page being drawn must never be the one the VDMA scans. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "card_pool.h"
#include "native_present.h"
#include "sdk_smp_lock.h"

#define PITCH 64U
#define ROWS 64U
#define BYTES (PITCH * ROWS)
#define BASE 0x20000000U
#define FRONT BASE
#define OTHER (BASE + 8U * BYTES)

static int failures, checks;
#define CHECK(cond) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	} \
} while (0)

/* --- model of the rest of the firmware --- */
card_pool_t card_pool;
static uint64_t clock_us;
static uint32_t visible = FRONT, visible_pitch = PITCH, visible_rows = ROWS;
static uint32_t scanned = FRONT;
static uint32_t pool_block[4];
static int pool_full, locked;

static void blank(void);
static int blank_every_ms, ms;

uint64_t native_present_test_time_us(void)
{
	if (blank_every_ms && ++ms % blank_every_ms == 0)
		blank();
	return clock_us += 1000U;
}

int video_native_front(uint32_t *address, uint32_t *pitch, uint32_t *rows)
{
	*address = visible;
	*pitch = visible_pitch;
	*rows = visible_rows;
	return visible != 0U;
}

uint32_t card_pool_alloc(card_pool_t *pool, uint32_t size, uint32_t owner)
{
	uint32_t i;

	(void)pool;
	(void)owner;
	for (i = 0U; !pool_full && size <= BYTES && i < 4U; ++i)
		if (!pool_block[i])
			return pool_block[i] = BASE + (i + 1U) * BYTES;
	return 0U;
}

int card_pool_free(card_pool_t *pool, uint32_t addr, uint32_t owner)
{
	uint32_t i;

	(void)pool;
	(void)owner;
	for (i = 0U; addr && i < 4U; ++i)
		if (pool_block[i] == addr) {
			CHECK(scanned != addr);
			pool_block[i] = 0U;
			return 1;
		}
	return 0;
}

int card_pool_block_owned(card_pool_t *pool, uint32_t addr, uint32_t length,
			  uint32_t owner)
{
	uint32_t i;

	(void)pool;
	(void)length;
	(void)owner;
	for (i = 0U; addr && i < 4U; ++i)
		if (pool_block[i] == addr)
			return 1;
	return 0;
}

void sdk_smp_lock_acquire(sdk_smp_lock_t *l) { (void)l; locked++; }
void sdk_smp_lock_release(sdk_smp_lock_t *l) { (void)l; CHECK(locked > 0); locked--; }
void sdk_smp_lock_reset(sdk_smp_lock_t *l) { (void)l; locked = 0; }

/* init_vdma() */
static void vdma(uint32_t address)
{
	scanned = address;
	native_present_scanning(address);
}

static void blank_with(int vdma_ok)
{
	uint32_t address = visible;
	int ours = native_present_blank_begin(visible, &address);

	/* Core 1 must not start flipping before the outcome is known. */
	CHECK(locked);
	if (vdma_ok)
		vdma(address);
	CHECK(locked);
	native_present_blank_end(ours);
	CHECK(!locked);
}
static void blank(void) { blank_with(1); }

/* Blanks come at any time, also while a frame is being drawn. */
static int blank_while_drawing;

static uint32_t draw(uint8_t colour)
{
	uint32_t page = native_present_begin(FRONT, PITCH, ROWS);

	if (blank_while_drawing)
		blank();
	if (page) {
		CHECK(page != scanned);
		memset((void *)(uintptr_t)page, colour, BYTES);
	} else {
		memset((void *)(uintptr_t)FRONT, colour, BYTES);
	}
	if (page)
		native_present_submit(page);
	return page;
}

static uint8_t pixel(uint32_t address) { return *(uint8_t *)(uintptr_t)address; }

static void start(void)
{
	int i;

	clock_us += 1000000U; /* not a continuation of the last case */
	for (i = 0; i < 4; ++i)
		CHECK(draw(1) == 0U);
}

static void finish(void)
{
	native_present_end();
	blank();
	native_present_service();
	CHECK(scanned == visible);
	CHECK(!pool_block[0] && !pool_block[1]);
}

/* --- cases --- */
static void test_single_pictures_stay_in_the_bitmap(void)
{
	int i;

	for (i = 0; i < 20; ++i) {
		clock_us += 600000U;
		CHECK(draw((uint8_t)i) == 0U);
		blank();
		CHECK(scanned == FRONT && pixel(FRONT) == i);
	}
}

static void test_newest_frame_wins(void)
{
	uint32_t a, b;

	start();
	a = draw(10);
	CHECK(a != 0U && a != FRONT);
	CHECK(scanned == FRONT);
	blank();
	CHECK(scanned == a && pixel(scanned) == 10);
	/* Faster than the display: the older waiting frame is dropped. */
	draw(11);
	b = draw(12);
	blank();
	CHECK(scanned == b && pixel(scanned) == 12);
	/* Slower than the display: the frame stays. */
	blank();
	blank();
	CHECK(scanned == b && pixel(scanned) == 12);
	/* A blank the VDMA refused keeps the frame for the next one. */
	draw(13);
	blank_with(0);
	CHECK(pixel(scanned) == 12);
	blank();
	CHECK(pixel(scanned) == 13);
	finish();
	CHECK(pixel(FRONT) == 13);
}

static void test_random_order(void)
{
	int i;

	srand(1);
	start();
	for (i = 0; i < 5000; ++i) {
		blank_while_drawing = rand() % 4 == 0;
		if (rand() % 3)
			draw((uint8_t)i);
		else
			blank_with(rand() % 10 != 0);
	}
	blank_while_drawing = 0;
	finish();
}

static void test_screen_switch(void)
{
	start();
	draw(20);
	blank();
	visible = OTHER;
	blank();
	CHECK(scanned == OTHER);
	/* The game draws on behind the other screen: into its own bitmap. */
	CHECK(draw(21) == 0U);
	CHECK(pixel(FRONT) == 21);
	blank();
	CHECK(scanned == OTHER);
	visible = FRONT;
	blank();
	CHECK(scanned == FRONT);
	finish();
}

static void test_idle_settles(void)
{
	int i;

	start();
	draw(30);
	draw(31);
	for (i = 0; i < 39; ++i) {
		blank();
		native_present_service();
	}
	CHECK(scanned != FRONT && pixel(scanned) == 31);
	blank();
	native_present_service();
	CHECK(pixel(FRONT) == 31);
	blank();
	CHECK(scanned == FRONT);
	finish();
}

static void test_other_accesses(void)
{
	start();
	draw(40);
	blank();
	native_present_settle(OTHER, BYTES);
	blank();
	CHECK(scanned != FRONT);
	native_present_settle(FRONT + BYTES - 4U, 4U);
	CHECK(pixel(FRONT) == 40);
	blank();
	CHECK(scanned == FRONT);
	finish();
}

/* The display reads a hidden page until a later blank, not until the settle. */
static void test_present_right_after_a_settle(void)
{
	uint32_t old;

	start();
	old = draw(70);
	blank();
	CHECK(scanned == old);
	native_present_settle(FRONT, BYTES);
	/* Something else wrote the bitmap: that is newer than the old page. */
	memset((void *)(uintptr_t)FRONT, 71, BYTES);
	blank_with(0);
	CHECK(scanned == old);
	CHECK(native_present_begin(FRONT, PITCH, ROWS) != old);
	blank();
	CHECK(pixel(scanned) == 71);
	draw(72);
	blank();
	CHECK(pixel(scanned) == 72);
	finish();
}

/* The pool fails the test when a page is freed that the display reads. */
static void test_pages_stay_until_the_display_left(void)
{
	int i;

	start();
	draw(80);
	blank();
	native_present_end();
	for (i = 0; i < 5; ++i) {
		native_present_service();
		blank_with(0);
	}
	CHECK(pool_block[0] && pool_block[1]);
	CHECK(pixel(scanned) == 80);
	blank();
	native_present_service();
	CHECK(scanned == FRONT && !pool_block[0] && !pool_block[1]);
	/* A new context that starts first keeps the pages. */
	start();
	draw(81);
	blank();
	native_present_end();
	start();
	CHECK(draw(82) != 0U);
	blank();
	native_present_service();
	CHECK(pool_block[0] && pool_block[1]);
	CHECK(pixel(scanned) == 82);
	finish();
}

static void test_larger_pages_wait_for_the_display(void)
{
	uint32_t page = 0U;
	int i;

	clock_us += 1000000U;
	visible_rows = ROWS / 2U;
	for (i = 0; i < 6; ++i) {
		page = native_present_begin(FRONT, PITCH, ROWS / 2U);
		if (page)
			native_present_submit(page);
	}
	blank();
	CHECK(page != 0U && scanned == page);
	visible_rows = ROWS;
	for (i = 0; i < 10; ++i) {
		CHECK(draw(90) == 0U);
		blank_with(0);
	}
	CHECK(scanned == page);
	blank();
	CHECK(draw(91) != 0U);
	finish();
}

static void test_mode_change_at_the_same_address(void)
{
	start();
	draw(95);
	blank();
	CHECK(scanned != FRONT);
	visible_pitch = PITCH * 2U;
	visible_rows = ROWS / 2U;
	blank();
	CHECK(scanned == FRONT);
	visible_pitch = PITCH;
	visible_rows = ROWS;
	finish();
}

/* Setting a mode programs the bitmap at once, between two blanks. */
static void test_mode_set_between_blanks(void)
{
	int i;

	start();
	draw(96);
	blank();
	vdma(FRONT);
	for (i = 0; i < 4; ++i)
		CHECK(draw((uint8_t)(97 + i)) != FRONT);
	blank();
	CHECK(pixel(scanned) == 100);
	/* Without another frame, the newest one comes back. */
	vdma(FRONT);
	blank();
	CHECK(scanned != FRONT && pixel(scanned) == 100);
	vdma(FRONT);
	finish();
	CHECK(pixel(FRONT) == 100);
}

/* With vertical sync every frame is shown, in order. Frames come faster and
 * slower than the display. */
static void test_sync_shows_every_frame(void)
{
	int next = 1, last = 0, i, k;

	start();
	blank_every_ms = 16;
	for (i = 0; i < 400; ++i) {
		uint32_t page = native_present_begin(FRONT, PITCH, ROWS);

		CHECK(page != 0U && page != scanned);
		memset((void *)(uintptr_t)page, next, BYTES);
		for (k = i % 50; k > 0; --k)
			(void)native_present_test_time_us();
		native_present_wait_shown();
		CHECK(pixel(scanned) == (uint8_t)last || last == 0);
		native_present_submit(page);
		last = next;
		next = next % 250 + 1;
	}
	blank();
	CHECK(pixel(scanned) == last);
	/* Another screen in front: the wait gives up. */
	blank_every_ms = 0;
	draw(1);
	clock_us = 1000000000U;
	native_present_wait_shown();
	CHECK(clock_us > 1000040000U && clock_us < 1000060000U);
	/* No flipping, no wait. */
	native_present_settle(FRONT, BYTES);
	clock_us = 2000000000U;
	native_present_wait_shown();
	CHECK(clock_us < 2000003000U);
	finish();
}

static void test_random_everything(void)
{
	int i;

	srand(2);
	for (i = 0; i < 60000; ++i) {
		blank_while_drawing = rand() % 4 == 0;
		switch (rand() % 40) {
		case 0:
			native_present_settle(FRONT, BYTES);
			break;
		case 1:
			native_present_end();
			break;
		case 2:
			visible = visible == FRONT ? OTHER : FRONT;
			break;
		case 3:
			clock_us += 600000U;
			break;
		case 4:
			pool_full = !pool_full;
			break;
		case 5:
			vdma(visible);
			break;
		default:
			if (visible == OTHER && rand() % 4 == 0)
				visible = FRONT;
			if (rand() % 2)
				draw((uint8_t)i);
			else
				blank_with(rand() % 5 != 0);
		}
		native_present_service();
	}
	blank_while_drawing = 0;
	pool_full = 0;
	visible = FRONT;
	finish();
}

static void test_refusals(void)
{
	int i;

	/* A window, or a bitmap that is not the visible one. */
	for (i = 0; i < 8; ++i)
		CHECK(native_present_begin(FRONT, PITCH / 2U, ROWS) == 0U);
	for (i = 0; i < 8; ++i)
		CHECK(native_present_begin(FRONT, PITCH * 2U, ROWS / 2U) == 0U);
	for (i = 0; i < 8; ++i)
		CHECK(native_present_begin(OTHER, PITCH, ROWS) == 0U);
	pool_full = 1;
	for (i = 0; i < 8; ++i)
		CHECK(draw(50) == 0U);
	pool_full = 0;
	CHECK(draw(51) != 0U);
	finish();
}

static void test_reset(void)
{
	start();
	draw(60);
	blank();
	native_present_reset();
	blank();
	CHECK(scanned == FRONT);
	/* The reset gave the memory away: it must not be used again. */
	pool_block[0] = pool_block[1] = 0U;
	pool_full = 1;
	start();
	CHECK(draw(61) == 0U);
	pool_full = 0;
	finish();
}

int main(void)
{
	void *map = mmap((void *)(uintptr_t)BASE, 16U * BYTES, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

	if (map != (void *)(uintptr_t)BASE) {
		perror("mmap");
		return 1;
	}
	test_single_pictures_stay_in_the_bitmap();
	test_newest_frame_wins();
	test_random_order();
	test_screen_switch();
	test_idle_settles();
	test_other_accesses();
	test_present_right_after_a_settle();
	test_pages_stay_until_the_display_left();
	test_larger_pages_wait_for_the_display();
	test_mode_change_at_the_same_address();
	test_mode_set_between_blanks();
	test_sync_shows_every_frame();
	test_random_everything();
	test_refusals();
	test_reset();
	if (failures) {
		printf("%d/%d native present checks failed\n", failures, checks);
		return 1;
	}
	printf("%d native present checks passed\n", checks);
	return 0;
}
