/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 *
 * Host regression for dynamically programmed clk_wiz_0 PLL presets.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>

#include "zz_video_modes.h"
#include "zz_custom_mode.h"

#define PLL_INPUT_MHZ 100.0
#define PLL_PFD_MIN_MHZ 19.0
#define PLL_PFD_MAX_MHZ 450.0
#define PLL_VCO_MIN_MHZ 800.0
#define PLL_VCO_MAX_MHZ 1600.0
#define FULL_NATIVE_SCALE_FACTOR 4

static uint32_t rounded_pll_clock_hz(const struct zz_video_mode *mode)
{
	uint64_t numerator = UINT64_C(100000000) * (uint32_t)mode->mul;
	uint32_t denominator = (uint32_t)mode->div * (uint32_t)mode->div2;

	return (uint32_t)((numerator + denominator / 2U) / denominator);
}

static int check_all_mode_clock_metadata(void)
{
	int i;
	int ok = 1;

	for (i = 0; i < ZZVMODE_NUM; i++) {
		const struct zz_video_mode *mode = &preset_video_modes[i];
		uint32_t actual = rounded_pll_clock_hz(mode);

		if ((uint32_t)mode->phz != actual) {
			fprintf(stderr,
				"mode %d %dx%d metadata clock %d does not match PLL %lu\n",
				i, mode->hres, mode->vres, mode->phz,
				(unsigned long)actual);
			ok = 0;
		}
	}

	return ok;
}

/* Rows whose tuple is outside the PLL's range. Each needs a different pixel
 * clock to get inside it, and rtg/mode_timing.h in the drivers repeats the
 * clocks of the RTG rows. */
static int legacy_out_of_range(int index)
{
	return index == ZZVMODE_720x576 || index == ZZVMODE_1600x1200 ||
	       index == ZZVMODE_720x576_NS_NTSC;
}

static int check_all_mode_pll_ranges(void)
{
	int i;
	int ok = 1;

	for (i = 0; i < ZZVMODE_NUM; i++) {
		const struct zz_video_mode *mode = &preset_video_modes[i];
		double pfd_mhz = PLL_INPUT_MHZ / mode->div;
		double vco_mhz = pfd_mhz * mode->mul;
		int in_range = pfd_mhz >= PLL_PFD_MIN_MHZ &&
			pfd_mhz <= PLL_PFD_MAX_MHZ &&
			vco_mhz >= PLL_VCO_MIN_MHZ && vco_mhz <= PLL_VCO_MAX_MHZ;

		if (in_range == legacy_out_of_range(i)) {
			fprintf(stderr,
				"mode %d %dx%d PLL tuple %d/%d/%d (PFD %.2f MHz, VCO %.1f MHz) is %s\n",
				i, mode->hres, mode->vres, mode->mul, mode->div,
				mode->div2, pfd_mhz, vco_mhz,
				in_range ? "in range: drop it from legacy_out_of_range()"
					 : "outside the PLL range");
			ok = 0;
		}
	}

	return ok;
}

static int check_mode(const char *name, enum zz_video_modes index,
			      double expected_refresh_hz)
{
	const struct zz_video_mode *mode = &preset_video_modes[index];
	double pfd_mhz;
	double vco_mhz;
	double pixel_clock_hz;
	double refresh_hz;
	int ok = 1;

	if (mode->mul < 2 || mode->mul > 64 ||
	    mode->div < 1 || mode->div > 56 ||
	    mode->div2 < 1 || mode->div2 > 128) {
		fprintf(stderr, "%s PLL divider tuple %d/%d/%d is out of range\n",
			name, mode->mul, mode->div, mode->div2);
		return 0;
	}

	pfd_mhz = PLL_INPUT_MHZ / mode->div;
	vco_mhz = pfd_mhz * mode->mul;
	pixel_clock_hz = vco_mhz * 1000000.0 / mode->div2;
	refresh_hz = pixel_clock_hz / ((double)mode->hmax * mode->vmax);

	if (pfd_mhz < PLL_PFD_MIN_MHZ || pfd_mhz > PLL_PFD_MAX_MHZ) {
		fprintf(stderr, "%s PLL PFD %.3f MHz is outside %.0f-%.0f MHz\n",
			name, pfd_mhz, PLL_PFD_MIN_MHZ, PLL_PFD_MAX_MHZ);
		ok = 0;
	}
	if (vco_mhz < PLL_VCO_MIN_MHZ || vco_mhz > PLL_VCO_MAX_MHZ) {
		fprintf(stderr, "%s PLL VCO %.3f MHz is outside %.0f-%.0f MHz\n",
			name, vco_mhz, PLL_VCO_MIN_MHZ, PLL_VCO_MAX_MHZ);
		ok = 0;
	}
	if (fabs(pixel_clock_hz - mode->phz) > 1.0) {
		fprintf(stderr,
			"%s pixel clock %.3f Hz does not match table value %d Hz\n",
			name, pixel_clock_hz, mode->phz);
		ok = 0;
	}
	if (fabs(refresh_hz - expected_refresh_hz) > 0.03) {
		fprintf(stderr,
			"%s refresh %.5f Hz is not within 0.03 Hz of %.5f Hz\n",
			name, refresh_hz, expected_refresh_hz);
		ok = 0;
	}

	if (ok)
		printf("%s: %.3f MHz pixel clock, %.5f Hz refresh, %.1f MHz VCO\n",
			name, pixel_clock_hz / 1000000.0, refresh_hz, vco_mhz);

	return ok;
}

static int check_full_native_vsync(const char *name,
				   enum zz_video_modes index)
{
	const struct zz_video_mode *mode = &preset_video_modes[index];
	int active_video_end = mode->vres + FULL_NATIVE_SCALE_FACTOR;

	if (mode->vstart < active_video_end) {
		fprintf(stderr,
			"%s VSync starts at line %d while x4 active video ends at line %d\n",
			name, mode->vstart, active_video_end);
		return 0;
	}

	return 1;
}

static int check_centered_1080p_timing(enum zz_video_modes index,
				      int horizontal_total)
{
	const struct zz_video_mode *mode = &preset_video_modes[index];

	if (mode->hres != 1920 || mode->vres != 1080 ||
	    mode->hmax != horizontal_total || mode->vmax != 1125) {
		fprintf(stderr,
			"centered mode %d must retain 1920x1080 with %dx1125 totals\n",
			index, horizontal_total);
		return 0;
	}

	return 1;
}

/* Compare the fast resolver against exhaustive legal-divider enumeration,
 * using floating-point arithmetic independent of its integer rounding. */
static int check_custom_clock(uint32_t requested)
{
	struct zz_custom_mode mode = {0};
	uint32_t actual = zz_custom_resolve_clock(requested, &mode);
	double best_error = 1e30;
	unsigned mul, div, output;

	for (div = 1; div <= 5; div++) {
		for (mul = 2; mul <= 64; mul++) {
			double vco = 100000000.0 * mul / div;
			if (vco < 1000000000.0 || vco > 1500000000.0)
				continue;
			for (output = 1; output <= 128; output++) {
				double hz = floor(vco / output + 0.5);
				double error = fabs(hz - requested);
				if (hz >= ZZ_CUSTOM_MIN_CLOCK_HZ &&
				    hz <= ZZ_CUSTOM_MAX_CLOCK_HZ && error < best_error)
					best_error = error;
			}
		}
	}
	if (!actual || fabs((double)actual - requested) != best_error ||
	    fabs((double)actual - requested) > requested / 200.0 ||
	    actual != zz_custom_clock_hz(mode.mul, mode.div, mode.div2)) {
		fprintf(stderr, "custom clock %lu resolved to %lu, minimum error %.0f\n",
			(unsigned long)requested, (unsigned long)actual, best_error);
		return 0;
	}
	printf("custom clock: requested %lu, achieved %lu Hz\n",
		(unsigned long)requested, (unsigned long)actual);
	return 1;
}

static int check_custom_clock_rejection(void)
{
	struct zz_custom_mode mode = {0};
	mode.mul = 12;
	mode.div = 1;
	mode.div2 = 20;
	if (zz_custom_resolve_clock(ZZ_CUSTOM_MIN_CLOCK_HZ - 1U, &mode) ||
	    zz_custom_resolve_clock(ZZ_CUSTOM_MAX_CLOCK_HZ + 1U, &mode) ||
	    mode.mul != 12 || mode.div != 1 || mode.div2 != 20 ||
	    zz_custom_clock_hz(12, 0, 20) ||
	    zz_custom_clock_hz(12, 1, 0) ||
	    zz_custom_clock_hz(64, 1, 20)) {
		fprintf(stderr, "invalid custom clock accepted or modified the previous tuple\n");
		return 0;
	}
	return 1;
}

int main(void)
{
	int ok = 1;

	ok &= check_all_mode_clock_metadata();
	ok &= check_all_mode_pll_ranges();
	ok &= check_custom_clock(ZZ_CUSTOM_MIN_CLOCK_HZ);
	ok &= check_custom_clock(64123456U);
	ok &= check_custom_clock(ZZ_CUSTOM_MAX_CLOCK_HZ);
	ok &= check_custom_clock_rejection();
	ok &= check_mode("1280x1024 PAL exact-refresh",
		ZZVMODE_1280x1024_NS_PAL, 49.92226);
	ok &= check_mode("1280x1024 NTSC exact-refresh",
		ZZVMODE_1280x1024_NS_NTSC, 59.93257);
	ok &= check_mode("1280x1024 native standard-refresh",
		ZZVMODE_1280x1024_NATIVE_60, 60.01995);
	ok &= check_mode("centered 1920x1080 standard-refresh",
		ZZVMODE_1920x1080_60, 60.0);
	ok &= check_mode("centered 1920x1080 nominal 50Hz",
		ZZVMODE_1920x1080_50, 50.0);
	ok &= check_centered_1080p_timing(ZZVMODE_1920x1080_60, 2200);
	ok &= check_centered_1080p_timing(ZZVMODE_1920x1080_50, 2640);
	ok &= check_full_native_vsync("1280x1024 PAL exact-refresh",
		ZZVMODE_1280x1024_NS_PAL);
	ok &= check_full_native_vsync("1280x1024 NTSC exact-refresh",
		ZZVMODE_1280x1024_NS_NTSC);
	ok &= check_full_native_vsync("1280x1024 native standard-refresh",
		ZZVMODE_1280x1024_NATIVE_60);

	if (!ok)
		return 1;

	puts("video_mode_pll_test: PASS");
	return 0;
}
