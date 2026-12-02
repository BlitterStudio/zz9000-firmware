/*
 * The units zz9k-subpic builds are the units the firmware engine reads: a
 * bitmap encoded by the tool's RLE encoder and control-sequence builder
 * parses and decodes back to the same pixel values, area, colours,
 * contrasts and delays.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "zz9k-subpic-logic.h"
#include "sdk_media_subpicture.h"

static int checks;
static int failures;

#define CHECK(expr) do { \
	checks++; \
	if (!(expr)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

static uint8_t unit[ZZ9K_SUBPIC_UNIT_MAX];
static uint8_t pixels[ZZ9K_SUBPIC_PIXELS_MAX];
static uint8_t bits[720 / 4 * 576];
static struct SDKSubpicExtent rows[576];

/* Pixel value at (x, y) of a decoded 2-bit map: pixel 0 in the top bits,
 * (w + 3) / 4 bytes a row. */
static unsigned map_value(const struct SDKSubpicSurface *s, unsigned x,
	                      unsigned y)
{
	unsigned stride = (s->w + 3U) / 4U;
	uint8_t b = s->pixels[y * stride + x / 4U];

	return (b >> (6U - 2U * (x & 3U))) & 3U;
}

static void spec_init(ZZ9KSubpicUnitSpec *spec, uint32_t w, uint32_t h,
	                  uint32_t stop_delay, int forced)
{
	memset(spec, 0, sizeof(*spec));
	spec->format = ZZ9K_MEDIA_SUBPICTURE_FORMAT_DVD_SPU;
	spec->x = 40U;
	spec->y = 300U;
	spec->w = w;
	spec->h = h;
	spec->colors[0] = 0U;
	spec->colors[1] = 5U;
	spec->colors[2] = 9U;
	spec->colors[3] = 14U;
	spec->contrast[0] = 0U;
	spec->contrast[1] = 15U;
	spec->contrast[2] = 8U;
	spec->contrast[3] = 3U;
	spec->stop_delay = stop_delay;
	spec->forced = forced;
}

/* Encodes `pixels` with the tool, parses and decodes it with the engine and
 * compares every pixel and the control-sequence fields. */
static void round_trip(uint32_t w, uint32_t h, uint32_t stop_delay,
	                   int forced)
{
	ZZ9KSubpicUnitSpec spec;
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	uint32_t length;
	unsigned x, y;
	int same = 1;

	spec_init(&spec, w, h, stop_delay, forced);
	length = zz9k_subpic_spu_build(&spec, pixels, unit, sizeof(unit));
	CHECK(length != 0U);
	CHECK(sdk_subpic_parse_dvd(unit, length, 720, 576, &u) == SDK_SUBPIC_OK);
	CHECK(u.length == length);
	CHECK(((u.flags & SDK_SUBPIC_UNIT_FORCED) != 0U) == (forced != 0));
	CHECK(u.n_states == (stop_delay != 0U ? 2U : 1U));
	CHECK(u.states[0].shown == 1U);
	CHECK(u.states[0].delay == 0U);
	CHECK(u.states[0].x == spec.x && u.states[0].y == spec.y);
	CHECK(u.states[0].w == w && u.states[0].h == h);
	/* SET_COLOR and SET_CONTR nibbles: pixel 3 highest, pixel 0 lowest */
	CHECK(u.states[0].colors == ((14U << 12) | (9U << 8) | (5U << 4) | 0U));
	CHECK(u.states[0].contrast == ((3U << 12) | (8U << 8) | (15U << 4) | 0U));
	if (stop_delay != 0U) {
		CHECK(u.states[1].shown == 0U);
		CHECK(u.states[1].delay == stop_delay * 1024U);
	}
	CHECK(sdk_subpic_decode(unit, length, &u.states[0], bits, rows, &surf) ==
	      SDK_SUBPIC_OK);
	CHECK(surf.drawable != 0U);
	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			if (map_value(&surf, x, y) != pixels[y * w + x])
				same = 0;
	CHECK(same);
}

int main(void)
{
	static const char *const pattern[4] = {
		"0000000000000000",
		"1122222300000000",
		"3333333333333333",
		"0002222222222222"
	};
	unsigned x, y;
	unsigned i;

	/* the hand-checked 16x4 pattern from the tool's own test */
	for (y = 0; y < 4U; y++)
		for (x = 0; x < 16U; x++)
			pixels[y * 16U + x] = (uint8_t)(pattern[y][x] - '0');
	round_trip(16U, 4U, 176U, 0);
	round_trip(16U, 4U, 0U, 1);

	/* long runs on both sides of the 255-pixel split and lines ending in
	 * runs of every pixel value */
	for (y = 0; y < 6U; y++)
		for (x = 0; x < 660U; x++)
			pixels[y * 660U + x] = (uint8_t)((x < 300U + y) ? (y & 3U)
			                                                 : ((y + 1U) & 3U));
	round_trip(660U, 6U, 10U, 0);

	/* the tool's text pattern over most of the raster width */
	zz9k_subpic_pattern_2bit(ZZ9K_SUBPIC_PATTERN_TEXT, 600U, 60U, pixels);
	round_trip(600U, 60U, 176U, 0);

	/* random bitmaps of odd widths; the tool builds even heights only */
	srand(348);
	for (i = 0; i < 50U; i++) {
		uint32_t w = 1U + (uint32_t)rand() % 300U;
		uint32_t h = 2U + 2U * ((uint32_t)rand() % 20U);

		for (y = 0; y < h; y++) {
			unsigned v = (unsigned)rand() & 3U;

			for (x = 0; x < w; x++) {
				if (rand() % 7 == 0)
					v = (unsigned)rand() & 3U;
				pixels[y * w + x] = (uint8_t)v;
			}
		}
		round_trip(w, h, (uint32_t)i, (int)(i & 1U));
	}

	if (failures != 0) {
		printf("subpic_tool_roundtrip_test: %d failure(s) of %d checks\n",
		       failures, checks);
		return 1;
	}
	printf("subpic_tool_roundtrip_test: %d checks passed\n", checks);
	return 0;
}
