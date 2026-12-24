/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "scanout_blank.h"

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
		exit(EXIT_FAILURE); \
	} \
} while (0)

#define UNKNOWN ZZ_AAR_SCANOUT_BLANK_UNKNOWN

/* A 1 MHz pixel clock and timer: one tick is one pixel is one microsecond.
 * 200 x 125 pixels per frame make a 25000 us period. The blank starts with
 * line 100 and the interrupt comes at pixel 100 of line 110, 2100 us later. */
enum { TPS = 1000000, PERIOD = 25000, IRQ_DELAY = 2100 };
static const uint64_t blank = 1000000;

static struct scanout_blank_clock small_mode(void)
{
	struct scanout_blank_clock c = {0};

	scanout_blank_set_timing(&c, 100, 100, 200, 110, 125, 1000000, TPS);
	CHECK(c.period == PERIOD && c.irq_delay == IRQ_DELAY);
	scanout_blank_seen(&c, blank + IRQ_DELAY);
	return c;
}

static uint16_t at(const struct scanout_blank_clock *c, uint64_t now)
{
	return scanout_blank_in_us(c, 0, 0, now, TPS);
}

static void test_remaining(void)
{
	struct scanout_blank_clock c = small_mode();

	CHECK(c.blank_start == blank);
	CHECK(at(&c, blank + IRQ_DELAY) == PERIOD - IRQ_DELAY);
	CHECK(at(&c, blank + 5000) == 20000);
	CHECK(at(&c, blank + PERIOD - 1) == 1);
	/* The next blank starts now; the live bit lags by a few clocks. */
	CHECK(at(&c, blank + PERIOD) == 0);
	/* Missed interrupts: the output kept its period. */
	CHECK(at(&c, blank + 2 * PERIOD + 7000) == 18000);
	CHECK(at(&c, blank + SCANOUT_BLANK_STALE_FRAMES * PERIOD - 1) == 1);
}

static void test_in_blank(void)
{
	struct scanout_blank_clock c = small_mode();

	CHECK(scanout_blank_in_us(&c, 0, 1, blank + 3000, TPS) == 0);
	/* The live bit is enough even when no blank was recorded. */
	scanout_blank_set_timing(&c, 100, 100, 200, 110, 125, 1000000, TPS);
	CHECK(scanout_blank_in_us(&c, 0, 1, blank + 3000, TPS) == 0);
}

static void test_unknown(void)
{
	struct scanout_blank_clock c = small_mode();
	const struct scanout_blank_clock none = {0};

	/* Stale: no RTG vblank interrupt for several frames. */
	CHECK(at(&c, blank + SCANOUT_BLANK_STALE_FRAMES * PERIOD) == UNKNOWN);
	CHECK(at(&c, blank + 100 * PERIOD + 7000) == UNKNOWN);
	/* Capture owns the scanout, blank or not. */
	CHECK(scanout_blank_in_us(&c, 1, 0, blank + 5000, TPS) == UNKNOWN);
	CHECK(scanout_blank_in_us(&c, 1, 1, blank + 5000, TPS) == UNKNOWN);
	/* No mode programmed yet. */
	CHECK(scanout_blank_in_us(&none, 0, 0, 5000, TPS) == UNKNOWN);
	CHECK(scanout_blank_in_us(&none, 0, 1, 5000, TPS) == UNKNOWN);
	/* A new mode drops the blank of the old timing. */
	scanout_blank_set_timing(&c, 100, 100, 200, 110, 125, 1000000, TPS);
	CHECK(at(&c, blank + 5000) == UNKNOWN);
	scanout_blank_seen(&c, blank + PERIOD + IRQ_DELAY);
	CHECK(at(&c, blank + PERIOD + 5000) == 20000);
}

/* The low word holds up to 65534 us; a longer frame cannot be reported. */
static void test_long_frame(void)
{
	struct scanout_blank_clock c = {0};

	scanout_blank_set_timing(&c, 1, 1, 2, 2, 32767, 1000000, TPS);
	scanout_blank_seen(&c, 1000 + c.irq_delay);
	CHECK(c.period == 65534);
	CHECK(at(&c, 1001) == 65533);
	scanout_blank_set_timing(&c, 1, 1, 2, 2, 32768, 1000000, TPS);
	scanout_blank_seen(&c, 1000 + c.irq_delay);
	CHECK(at(&c, 1001) == UNKNOWN);
	CHECK(scanout_blank_in_us(&c, 0, 1, 1001, TPS) == UNKNOWN);
	/* The longest custom mode: 4095 x 4095 at 25 MHz. */
	scanout_blank_set_timing(&c, 640, 480, 4095, 490, 4095, 25000000, TPS);
	scanout_blank_seen(&c, 1000000);
	CHECK(at(&c, 1000001) == UNKNOWN);
}

/* A tick that is a fraction of a microsecond still waits for the blank. */
static void test_rounds_up(void)
{
	struct scanout_blank_clock c = {0};

	scanout_blank_set_timing(&c, 100, 100, 200, 110, 125, 1000000, 3 * TPS);
	scanout_blank_seen(&c, 3 * blank + c.irq_delay);
	CHECK(c.period == 3 * PERIOD);
	CHECK(scanout_blank_in_us(&c, 0, 0, 3 * blank + 3 * PERIOD - 1,
				  3 * TPS) == 1);
	CHECK(scanout_blank_in_us(&c, 0, 0, 3 * blank + 3 * PERIOD - 4,
				  3 * TPS) == 2);
}

/* 1920x1080 at 60 Hz on the card's global timer: the remaining time after
 * the interrupt is the frame less the front porch and the active part of
 * the vsync line, independently computed from the pixel clock. */
static void test_1080p60(void)
{
	const uint32_t tps = 666666687U / 2U, pixel_hz = 148571429U;
	struct scanout_blank_clock c = {0};
	const uint64_t irq = 123456789012ULL;
	double frame_us = 2200.0 * 1125.0 * 1e6 / pixel_hz;
	double delay_us = ((1084.0 - 1080.0) * 2200.0 + 1920.0) * 1e6 / pixel_hz;
	double want = frame_us - delay_us;
	uint16_t got;

	scanout_blank_set_timing(&c, 1920, 1080, 2200, 1084, 1125, pixel_hz, tps);
	scanout_blank_seen(&c, irq);
	got = scanout_blank_in_us(&c, 0, 0, irq, tps);
	CHECK(fabs((double)got - want) <= 1.0);
	/* Half a frame later, half a frame less. */
	got = scanout_blank_in_us(&c, 0, 0, irq + c.period / 2U, tps);
	CHECK(fabs((double)got - (want - frame_us / 2.0)) <= 1.0);
}

int main(void)
{
	test_remaining();
	test_in_blank();
	test_unknown();
	test_long_frame();
	test_rounds_up();
	test_1080p60();
	puts("scanout_blank_test: ok");
	return 0;
}
