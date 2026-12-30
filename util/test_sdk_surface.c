/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 *
 * Host-side checks for SDK firmware surface helpers.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdk_surface.h"
#include "sdk_scale_step.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int expect_bytes(const char *label, const uint8_t *actual,
                        const uint8_t *expected, uint32_t length)
{
	uint32_t i;

	for (i = 0; i < length; i++) {
		if (actual[i] != expected[i]) {
			printf("%s: mismatch at byte %u got %02x expected %02x\n",
			       label, i, actual[i], expected[i]);
			return 0;
		}
	}

	return 1;
}

static int test_fill_rect_writes_surface_format_bytes(void)
{
	uint8_t argb[4U * 4U * 4U];
	uint8_t bgra[4U * 1U];
	uint8_t rgb888[3U * 1U];
	uint8_t rgb565[2U * 2U * 2U];
	static const uint8_t expected_argb[] = {
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0xaa, 0x11, 0x22, 0x33,
		0xaa, 0x11, 0x22, 0x33,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0xaa, 0x11, 0x22, 0x33,
		0xaa, 0x11, 0x22, 0x33,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00
	};
	static const uint8_t expected_rgb565[] = {
		0xab, 0xcd, 0xab, 0xcd,
		0xab, 0xcd, 0xab, 0xcd
	};
	static const uint8_t expected_bgra[] = {
		0x33, 0x22, 0x11, 0xaa
	};
	static const uint8_t expected_rgb888[] = {
		0x11, 0x22, 0x33
	};

	memset(argb, 0, sizeof(argb));
	if (!sdk_surface_fill_rect(argb, 4U, 4U, 16U,
	                           SDK_SURFACE_FORMAT_ARGB8888,
	                           1U, 1U, 2U, 2U, 0xaa112233UL)) {
		return 1;
	}
	if (!expect_bytes("argb-fill", argb, expected_argb, sizeof(argb))) {
		return 2;
	}

	memset(bgra, 0, sizeof(bgra));
	if (!sdk_surface_fill_rect(bgra, 1U, 1U, 4U,
	                           SDK_SURFACE_FORMAT_BGRA8888,
	                           0U, 0U, 1U, 1U, 0xaa112233UL)) {
		return 6;
	}
	if (!expect_bytes("bgra-fill", bgra, expected_bgra, sizeof(bgra))) {
		return 7;
	}

	memset(rgb888, 0, sizeof(rgb888));
	if (!sdk_surface_fill_rect(rgb888, 1U, 1U, 3U,
	                           SDK_SURFACE_FORMAT_RGB888,
	                           0U, 0U, 1U, 1U, 0xaa112233UL)) {
		return 8;
	}
	if (!expect_bytes("rgb888-fill", rgb888, expected_rgb888,
	                  sizeof(rgb888))) {
		return 9;
	}

	memset(rgb565, 0, sizeof(rgb565));
	if (!sdk_surface_fill_rect(rgb565, 2U, 2U, 4U,
	                           SDK_SURFACE_FORMAT_RGB565,
	                           0U, 0U, 2U, 2U, 0x0000abcdUL)) {
		return 3;
	}
	if (!expect_bytes("rgb565-fill", rgb565, expected_rgb565,
	                  sizeof(rgb565))) {
		return 4;
	}

	if (sdk_surface_fill_rect(argb, 4U, 4U, 16U,
	                          SDK_SURFACE_FORMAT_ARGB8888,
	                          3U, 3U, 2U, 1U, 0U)) {
		return 5;
	}

	return 0;
}

static int test_copy_rect_handles_overlap(void)
{
	uint8_t surface[4U * 4U];
	static const uint8_t expected[] = {
		0x00, 0x01, 0x02, 0x03,
		0x04, 0x00, 0x01, 0x07,
		0x08, 0x04, 0x05, 0x0b,
		0x0c, 0x0d, 0x0e, 0x0f
	};
	uint32_t i;

	for (i = 0; i < sizeof(surface); i++)
		surface[i] = (uint8_t)i;

	if (!sdk_surface_copy_rect(surface, 4U, 4U, 4U,
	                           surface, 4U, 4U, 4U,
	                           SDK_SURFACE_FORMAT_INDEX8,
	                           0U, 0U, 1U, 1U, 2U, 2U)) {
		return 1;
	}
	if (!expect_bytes("overlap-copy", surface, expected, sizeof(surface))) {
		return 2;
	}

	if (sdk_surface_copy_rect(surface, 4U, 4U, 4U,
	                          surface, 4U, 4U, 4U,
	                          SDK_SURFACE_FORMAT_INDEX8,
	                          3U, 0U, 0U, 0U, 2U, 2U)) {
		return 3;
	}

	return 0;
}

static int test_scale_rect_bilinear_bgra8888_interpolates(void)
{
	uint8_t src[2U * 2U * 4U] = {
		0x00, 0x00, 0x00, 0xff,
		0x64, 0x00, 0x00, 0xff,
		0x00, 0x64, 0x00, 0xff,
		0x64, 0x64, 0x00, 0xff
	};
	uint8_t dst[3U * 3U * 4U];
	uint8_t formats_dst[3U * 3U * 4U];
	static const uint8_t expected[] = {
		0x00, 0x00, 0x00, 0xff,
		0x32, 0x00, 0x00, 0xff,
		0x64, 0x00, 0x00, 0xff,
		0x00, 0x32, 0x00, 0xff,
		0x32, 0x32, 0x00, 0xff,
		0x64, 0x32, 0x00, 0xff,
		0x00, 0x64, 0x00, 0xff,
		0x32, 0x64, 0x00, 0xff,
		0x64, 0x64, 0x00, 0xff
	};

	memset(dst, 0, sizeof(dst));
	if (!sdk_surface_scale_rect(dst, 3U, 3U, 12U,
	                            src, 2U, 2U, 8U,
	                            SDK_SURFACE_FORMAT_BGRA8888,
	                            0U, 0U, 2U, 2U,
	                            0U, 0U, 3U, 3U,
	                            SDK_SCALE_BILINEAR)) {
		return 1;
	}
	if (!expect_bytes("bilinear-scale", dst, expected, sizeof(dst))) {
		return 2;
	}

	memset(formats_dst, 0, sizeof(formats_dst));
	if (!sdk_surface_scale_rect_formats(
		    formats_dst, 3U, 3U, 12U, SDK_SURFACE_FORMAT_BGRA8888,
		    src, 2U, 2U, 8U, SDK_SURFACE_FORMAT_BGRA8888,
		    0U, 0U, 2U, 2U, 0U, 0U, 3U, 3U,
		    SDK_SCALE_BILINEAR)) {
		return 3;
	}
	if (!expect_bytes("same-format bilinear-scale", formats_dst, expected,
	                  sizeof(formats_dst))) {
		return 4;
	}

	return 0;
}

static int test_scale_rect_clipped_preserves_full_mapping(void)
{
	uint8_t src[2U * 2U * 4U] = {
		0x00, 0x00, 0x00, 0xff,
		0x64, 0x00, 0x00, 0xff,
		0x00, 0x64, 0x00, 0xff,
		0x64, 0x64, 0x00, 0xff
	};
	uint8_t full[4U * 4U * 4U];
	uint8_t clipped[4U * 4U * 4U];
	uint8_t formats_clipped[4U * 4U * 4U];
	uint32_t x;
	uint32_t y;

	memset(full, 0, sizeof(full));
	memset(clipped, 0xee, sizeof(clipped));
	memset(formats_clipped, 0xee, sizeof(formats_clipped));
	if (!sdk_surface_scale_rect(full, 4U, 4U, 16U,
	                            src, 2U, 2U, 8U,
	                            SDK_SURFACE_FORMAT_BGRA8888,
	                            0U, 0U, 2U, 2U,
	                            0U, 0U, 4U, 4U,
	                            SDK_SCALE_BILINEAR)) {
		return 1;
	}
	if (!sdk_surface_scale_rect_clipped(clipped, 4U, 4U, 16U,
	                                    src, 2U, 2U, 8U,
	                                    SDK_SURFACE_FORMAT_BGRA8888,
	                                    0U, 0U, 2U, 2U,
	                                    0U, 0U, 4U, 4U,
	                                    1U, 1U, 2U, 2U,
	                                    SDK_SCALE_BILINEAR)) {
		return 2;
	}
	if (!sdk_surface_scale_rect_formats_clipped(
		    formats_clipped, 4U, 4U, 16U,
		    SDK_SURFACE_FORMAT_BGRA8888,
		    src, 2U, 2U, 8U, SDK_SURFACE_FORMAT_BGRA8888,
		    0U, 0U, 2U, 2U, 0U, 0U, 4U, 4U,
		    1U, 1U, 2U, 2U, SDK_SCALE_BILINEAR)) {
		return 7;
	}
	if (!expect_bytes("same-format clipped-scale", formats_clipped, clipped,
	                  sizeof(clipped))) {
		return 8;
	}

	for (y = 0; y < 4U; y++) {
		for (x = 0; x < 4U; x++) {
			uint32_t offset = ((y * 4U) + x) * 4U;

			if (x >= 1U && x < 3U && y >= 1U && y < 3U) {
				if (memcmp(&clipped[offset], &full[offset], 4U) != 0) {
					printf("clipped-scale: visible pixel mismatch at %u,%u\n",
					       x, y);
					return 3;
				}
			} else if (clipped[offset] != 0xeeU ||
			           clipped[offset + 1U] != 0xeeU ||
			           clipped[offset + 2U] != 0xeeU ||
			           clipped[offset + 3U] != 0xeeU) {
				printf("clipped-scale: modified hidden pixel at %u,%u\n",
				       x, y);
				return 4;
			}
		}
	}

	memset(clipped, 0xcc, sizeof(clipped));
	if (!sdk_surface_scale_rect_clipped(clipped, 4U, 4U, 16U,
	                                    src, 2U, 2U, 8U,
	                                    SDK_SURFACE_FORMAT_BGRA8888,
	                                    0U, 0U, 2U, 2U,
	                                    0U, 0U, 4U, 4U,
	                                    6U, 6U, 2U, 2U,
	                                    SDK_SCALE_BILINEAR)) {
		return 5;
	}
	for (x = 0; x < sizeof(clipped); x++) {
		if (clipped[x] != 0xccU) {
			printf("clipped-scale: no-intersection changed byte %u\n", x);
			return 6;
		}
	}

	return 0;
}

static int test_scale_bgra8888_to_rgb15_rgb16(void)
{
	uint8_t src[2U * 2U * 4U] = {
		0x00, 0x00, 0x00, 0xff,
		0x00, 0x00, 0xff, 0xff,
		0x00, 0xff, 0x00, 0xff,
		0xff, 0x00, 0x00, 0xff
	};
	uint8_t rgb565[3U * 3U * 2U];
	uint8_t rgb555[3U * 3U * 2U];
	uint8_t nearest[2U * 2U * 2U];
	uint8_t clipped[3U * 3U * 2U];
	static const uint8_t expected_rgb565[] = {
		0x00, 0x00, 0x80, 0x00, 0xf8, 0x00,
		0x04, 0x00, 0x42, 0x08, 0x80, 0x10,
		0x07, 0xe0, 0x04, 0x10, 0x00, 0x1f
	};
	static const uint8_t expected_rgb555[] = {
		0x00, 0x00, 0x40, 0x00, 0x7c, 0x00,
		0x02, 0x00, 0x21, 0x08, 0x40, 0x10,
		0x03, 0xe0, 0x02, 0x10, 0x00, 0x1f
	};
	static const uint8_t expected_nearest[] = {
		0x00, 0x00, 0xf8, 0x00,
		0x07, 0xe0, 0x00, 0x1f
	};
	uint32_t i;

	memset(rgb565, 0, sizeof(rgb565));
	if (!sdk_surface_scale_rect_formats(
		    rgb565, 3U, 3U, 6U, SDK_SURFACE_FORMAT_RGB565,
		    src, 2U, 2U, 8U, SDK_SURFACE_FORMAT_BGRA8888,
		    0U, 0U, 2U, 2U, 0U, 0U, 3U, 3U,
		    SDK_SCALE_BILINEAR)) {
		return 1;
	}
	if (!expect_bytes("bgra-to-rgb565", rgb565, expected_rgb565,
	                  sizeof(rgb565))) {
		return 2;
	}

	memset(rgb555, 0, sizeof(rgb555));
	if (!sdk_surface_scale_rect_formats(
		    rgb555, 3U, 3U, 6U, SDK_SURFACE_FORMAT_RGB555,
		    src, 2U, 2U, 8U, SDK_SURFACE_FORMAT_BGRA8888,
		    0U, 0U, 2U, 2U, 0U, 0U, 3U, 3U,
		    SDK_SCALE_BILINEAR)) {
		return 3;
	}
	if (!expect_bytes("bgra-to-rgb555", rgb555, expected_rgb555,
	                  sizeof(rgb555))) {
		return 4;
	}

	memset(nearest, 0, sizeof(nearest));
	if (!sdk_surface_scale_rect_formats(
		    nearest, 2U, 2U, 4U, SDK_SURFACE_FORMAT_RGB565,
		    src, 2U, 2U, 8U, SDK_SURFACE_FORMAT_BGRA8888,
		    0U, 0U, 2U, 2U, 0U, 0U, 2U, 2U,
		    SDK_SCALE_NEAREST)) {
		return 5;
	}
	if (!expect_bytes("bgra-to-rgb565-nearest", nearest,
	                  expected_nearest, sizeof(nearest))) {
		return 6;
	}

	memset(clipped, 0xee, sizeof(clipped));
	if (!sdk_surface_scale_rect_formats_clipped(
		    clipped, 3U, 3U, 6U, SDK_SURFACE_FORMAT_RGB565,
		    src, 2U, 2U, 8U, SDK_SURFACE_FORMAT_BGRA8888,
		    0U, 0U, 2U, 2U, 0U, 0U, 3U, 3U,
		    1U, 1U, 1U, 1U, SDK_SCALE_BILINEAR)) {
		return 7;
	}
	for (i = 0U; i < sizeof(clipped); i++) {
		uint8_t expected = (i == 8U) ? 0x42U :
		                   (i == 9U) ? 0x08U : 0xeeU;

		if (clipped[i] != expected) {
			printf("converted clipped-scale: mismatch at byte %u "
			       "got %02x expected %02x\n",
			       i, clipped[i], expected);
			return 8;
		}
	}

	memset(clipped, 0xdd, sizeof(clipped));
	if (!sdk_surface_scale_rect_formats_clipped(
		    clipped, 3U, 3U, 6U, SDK_SURFACE_FORMAT_RGB565,
		    src, 2U, 2U, 8U, SDK_SURFACE_FORMAT_BGRA8888,
		    0U, 0U, 2U, 2U, 0U, 0U, 3U, 3U,
		    4U, 4U, 1U, 1U, SDK_SCALE_BILINEAR)) {
		return 9;
	}
	for (i = 0U; i < sizeof(clipped); i++) {
		if (clipped[i] != 0xddU) {
			printf("converted clipped-scale: no-intersection changed "
			       "byte %u\n", i);
			return 10;
		}
	}

	if (sdk_surface_scale_rect_formats(
		    rgb565, 3U, 3U, 6U, SDK_SURFACE_FORMAT_RGB565,
		    src, 2U, 2U, 8U, SDK_SURFACE_FORMAT_ARGB8888,
		    0U, 0U, 2U, 2U, 0U, 0U, 3U, 3U,
		    SDK_SCALE_BILINEAR)) {
		return 11;
	}

	return 0;
}

#define NN_SRC_W 13U
#define NN_SRC_H 11U
#define NN_DST_W 32U
#define NN_DST_H 29U
#define NN_PAD 5U
#define NN_SENTINEL 0xa5U

struct nn_rects {
	uint32_t sx, sy, sw, sh;
	uint32_t dx, dy, dw, dh;
};

/* Bilinear source position in 1/256 pixel: the first and last destination
 * positions land on the first and last source pixels.
 */
static uint32_t bilinear_position(uint32_t local, uint32_t src_size,
                                  uint32_t dst_size)
{
	if (dst_size == 1U)
		return 0U;
	return (uint32_t)(((uint64_t)local * (src_size - 1U) * 256U) /
	                  (dst_size - 1U));
}

static void bilinear_sample(uint8_t out[4], const uint8_t *src,
                            uint32_t src_pitch, const struct nn_rects *r,
                            uint32_t local_x, uint32_t local_y)
{
	uint32_t fx = bilinear_position(local_x, r->sw, r->dw);
	uint32_t fy = bilinear_position(local_y, r->sh, r->dh);
	uint32_t x0 = fx >> 8;
	uint32_t y0 = fy >> 8;
	uint32_t x1 = x0 + 1U < r->sw ? x0 + 1U : x0;
	uint32_t y1 = y0 + 1U < r->sh ? y0 + 1U : y0;
	uint32_t wx = fx & 0xffU;
	uint32_t wy = fy & 0xffU;
	const uint8_t *top = src + (r->sy + y0) * src_pitch;
	const uint8_t *bottom = src + (r->sy + y1) * src_pitch;
	uint32_t c;

	for (c = 0U; c < 4U; c++) {
		uint32_t upper = top[(r->sx + x0) * 4U + c] * (256U - wx) +
		                 top[(r->sx + x1) * 4U + c] * wx;
		uint32_t lower = bottom[(r->sx + x0) * 4U + c] * (256U - wx) +
		                 bottom[(r->sx + x1) * 4U + c] * wx;

		out[c] = (uint8_t)((upper * (256U - wy) + lower * wy +
		                    32768U) >> 16);
	}
}

/* Every destination pixel inside both the clip and the destination rect
 * samples the source at the position its filter defines; all other bytes are
 * untouched.
 */
static void scale_reference(uint8_t *out, uint32_t dst_pitch,
                            uint32_t dst_format, const uint8_t *src,
                            uint32_t src_pitch, uint32_t src_format,
                            const struct nn_rects *r,
                            uint32_t clip_x, uint32_t clip_y,
                            uint32_t clip_w, uint32_t clip_h,
                            uint32_t filter)
{
	uint32_t src_bytes = sdk_surface_format_bytes(src_format);
	uint32_t dst_bytes = sdk_surface_format_bytes(dst_format);
	uint32_t x;
	uint32_t y;

	for (y = clip_y; y < clip_y + clip_h; y++) {
		for (x = clip_x; x < clip_x + clip_w; x++) {
			uint8_t filtered[4];
			const uint8_t *in;
			uint8_t *px;

			if (x < r->dx || x >= r->dx + r->dw ||
			    y < r->dy || y >= r->dy + r->dh)
				continue;
			if (filter == SDK_SCALE_NEAREST) {
				uint32_t sx = r->sx + (uint32_t)(
					((uint64_t)(x - r->dx) * r->sw) / r->dw);
				uint32_t sy = r->sy + (uint32_t)(
					((uint64_t)(y - r->dy) * r->sh) / r->dh);

				in = src + (sy * src_pitch) + (sx * src_bytes);
			} else {
				bilinear_sample(filtered, src, src_pitch, r,
				                x - r->dx, y - r->dy);
				in = filtered;
			}
			px = out + (y * dst_pitch) + (x * dst_bytes);
			if (src_format == dst_format) {
				memcpy(px, in, dst_bytes);
			} else {
				uint32_t pixel =
					dst_format == SDK_SURFACE_FORMAT_RGB565 ?
					(((in[2] & 0xf8U) << 8) |
					 ((in[1] & 0xfcU) << 3) | (in[0] >> 3)) :
					(((in[2] & 0xf8U) << 7) |
					 ((in[1] & 0xf8U) << 2) | (in[0] >> 3));

				px[0] = (uint8_t)(pixel >> 8);
				px[1] = (uint8_t)pixel;
			}
		}
	}
}

static int test_scale_clipped_matches_reference_mapping(void)
{
	static const uint32_t filters[] = {
		SDK_SCALE_NEAREST, SDK_SCALE_BILINEAR
	};
	static const uint32_t formats[][2] = {
		{ SDK_SURFACE_FORMAT_INDEX8, SDK_SURFACE_FORMAT_INDEX8 },
		{ SDK_SURFACE_FORMAT_RGB565, SDK_SURFACE_FORMAT_RGB565 },
		{ SDK_SURFACE_FORMAT_RGB555, SDK_SURFACE_FORMAT_RGB555 },
		{ SDK_SURFACE_FORMAT_RGB888, SDK_SURFACE_FORMAT_RGB888 },
		{ SDK_SURFACE_FORMAT_BGRA8888, SDK_SURFACE_FORMAT_BGRA8888 },
		{ SDK_SURFACE_FORMAT_BGRA8888, SDK_SURFACE_FORMAT_RGB565 },
		{ SDK_SURFACE_FORMAT_BGRA8888, SDK_SURFACE_FORMAT_RGB555 }
	};
	static const struct nn_rects cases[] = {
		{ 1U, 2U, 5U, 3U, 3U, 2U, 17U, 11U },   /* fractional up */
		{ 2U, 1U, 11U, 9U, 5U, 3U, 7U, 5U },    /* fractional down */
		{ 3U, 1U, 7U, 9U, 1U, 4U, 23U, 5U },    /* x up, y down */
		{ 1U, 3U, 11U, 5U, 2U, 1U, 5U, 19U },   /* x down, y up */
		{ 0U, 0U, 13U, 11U, 4U, 5U, 3U, 2U },   /* more than 2:1 */
		{ 12U, 10U, 1U, 1U, 1U, 1U, 27U, 25U }, /* one source pixel */
		{ 2U, 3U, 9U, 7U, 4U, 2U, 9U, 7U },     /* 1:1 */
		{ 2U, 3U, 9U, 7U, 4U, 2U, 1U, 1U },     /* one output pixel */
		{ 4U, 1U, 1U, 9U, 3U, 2U, 7U, 1U },     /* one column in, row out */
		{ 1U, 5U, 9U, 1U, 6U, 1U, 1U, 13U }     /* one row in, column out */
	};
	/* Clip sizes tiled over the whole surface: full, row and column
	 * strips, and small blocks that straddle the destination rect.
	 */
	static const uint32_t tiles[][2] = {
		{ NN_DST_W, NN_DST_H }, { NN_DST_W, 1U }, { NN_DST_W, 3U },
		{ 1U, NN_DST_H }, { 5U, 3U }
	};
	static uint8_t src[NN_SRC_H * (NN_SRC_W * 4U + NN_PAD)];
	static uint8_t actual[NN_DST_H * (NN_DST_W * 4U + NN_PAD)];
	static uint8_t expected[sizeof(actual)];
	uint32_t f;
	uint32_t c;
	uint32_t t;
	uint32_t m;

	for (m = 0U; m < sizeof(filters) / sizeof(filters[0]); m++)
	for (f = 0U; f < sizeof(formats) / sizeof(formats[0]); f++) {
		uint32_t src_format = formats[f][0];
		uint32_t dst_format = formats[f][1];
		uint32_t src_bytes = sdk_surface_format_bytes(src_format);
		uint32_t src_pitch = NN_SRC_W * src_bytes + NN_PAD;
		uint32_t dst_pitch =
			NN_DST_W * sdk_surface_format_bytes(dst_format) + NN_PAD;
		uint32_t filter = filters[m];
		uint32_t x;
		uint32_t y;

		if (!sdk_surface_scale_formats_supported(src_format, dst_format,
		                                         filter))
			continue;

		/* Neighbouring pixels stay distinct after 15/16-bit conversion. */
		memset(src, 0x5a, sizeof(src));
		for (y = 0U; y < NN_SRC_H; y++) {
			for (x = 0U; x < NN_SRC_W; x++) {
				uint8_t *px = src + (y * src_pitch) +
				              (x * src_bytes);
				uint8_t value[4];

				value[0] = src_bytes == 1U ?
				           (uint8_t)(y * 16U + x) :
				           (uint8_t)(x * 8U + 3U);
				value[1] = (uint8_t)(y * 8U + 5U);
				value[2] = (uint8_t)((x + y) * 8U + 7U);
				value[3] = (uint8_t)(y * 16U + x);
				/* Full-scale steps expose an off-by-one weight. */
				if (filter == SDK_SCALE_BILINEAR) {
					value[0] = (x & 1U) ? 0xffU : 0U;
					value[1] = (y & 1U) ? 0xffU : 0U;
					value[2] = ((x + y) & 1U) ? 0xffU : 0U;
				}
				memcpy(px, value, src_bytes);
			}
		}

		for (c = 0U; c < sizeof(cases) / sizeof(cases[0]); c++) {
			const struct nn_rects *r = &cases[c];

			memset(actual, NN_SENTINEL, sizeof(actual));
			memset(expected, NN_SENTINEL, sizeof(expected));
			scale_reference(expected, dst_pitch, dst_format,
			                src, src_pitch, src_format, r,
			                0U, 0U, NN_DST_W, NN_DST_H, filter);
			if (!sdk_surface_scale_rect_formats(
				    actual, NN_DST_W, NN_DST_H, dst_pitch,
				    dst_format, src, NN_SRC_W, NN_SRC_H,
				    src_pitch, src_format,
				    r->sx, r->sy, r->sw, r->sh,
				    r->dx, r->dy, r->dw, r->dh,
				    filter) ||
			    memcmp(actual, expected, sizeof(actual)) != 0) {
				printf("scale: unclipped mismatch, filter %u "
				       "format %u case %u\n", filter, f, c);
				return 1;
			}

			for (t = 0U; t < sizeof(tiles) / sizeof(tiles[0]); t++) {
				for (y = 0U; y < NN_DST_H; y += tiles[t][1]) {
					for (x = 0U; x < NN_DST_W; x += tiles[t][0]) {
						memset(actual, NN_SENTINEL,
						       sizeof(actual));
						memset(expected, NN_SENTINEL,
						       sizeof(expected));
						scale_reference(
							expected, dst_pitch,
							dst_format, src, src_pitch,
							src_format, r, x, y,
							tiles[t][0], tiles[t][1],
							filter);
						if (!sdk_surface_scale_rect_formats_clipped(
							    actual, NN_DST_W,
							    NN_DST_H, dst_pitch,
							    dst_format, src,
							    NN_SRC_W, NN_SRC_H,
							    src_pitch, src_format,
							    r->sx, r->sy,
							    r->sw, r->sh,
							    r->dx, r->dy,
							    r->dw, r->dh, x, y,
							    tiles[t][0], tiles[t][1],
							    filter) ||
						    memcmp(actual, expected,
						           sizeof(actual)) != 0) {
							printf("scale: clipped mismatch, "
							       "filter %u format %u "
							       "case %u clip %u,%u "
							       "%ux%u\n",
							       filter, f, c, x, y,
							       tiles[t][0],
							       tiles[t][1]);
							return 2;
						}
					}
				}
			}
		}
	}

	return 0;
}

/* Exercise a numerator wider than 32 bits without a 64 MiB image. */
static int test_scale_bilinear_source_wider_than_24_bits(void)
{
	struct coord_step col = bilinear_step_at(0U, 0x01000003U, 3U);

	coord_step_next(&col);
	return col.pos != 0x80000100U;
}

/* The firmware flushes exactly this area after a clipped scale. */
static int test_intersect_rect_bounds_clipped_writes(void)
{
	static const struct {
		const char *label;
		uint32_t dst[4];
		uint32_t clip[4];
		int meets;
		uint32_t written[4];
	} cases[] = {
		{ "partial", { 10U, 20U, 100U, 50U }, { 0U, 0U, 40U, 30U },
		  1, { 10U, 20U, 30U, 10U } },
		{ "band", { 0U, 0U, 828U, 526U }, { 0U, 96U, 828U, 96U },
		  1, { 0U, 96U, 828U, 96U } },
		{ "strip", { 0U, 0U, 828U, 526U }, { 796U, 0U, 64U, 600U },
		  1, { 796U, 0U, 32U, 526U } },
		{ "disjoint", { 0U, 0U, 4U, 4U }, { 6U, 6U, 2U, 2U },
		  0, { 0U, 0U, 0U, 0U } },
		{ "touching", { 0U, 0U, 4U, 4U }, { 4U, 0U, 2U, 4U },
		  0, { 0U, 0U, 0U, 0U } },
		{ "empty clip", { 0U, 0U, 4U, 4U }, { 1U, 1U, 0U, 2U },
		  0, { 0U, 0U, 0U, 0U } },
		{ "32-bit overflow", { 0xfffffff0U, 0U, 0x20U, 4U },
		  { 0xfffffff8U, 1U, 0xffffffffU, 0xffffffffU },
		  1, { 0xfffffff8U, 1U, 0x18U, 3U } }
	};
	uint32_t i;

	for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
		uint32_t out[4] = { 0U, 0U, 0U, 0U };
		int meets = sdk_surface_intersect_rect(
			cases[i].dst[0], cases[i].dst[1],
			cases[i].dst[2], cases[i].dst[3],
			cases[i].clip[0], cases[i].clip[1],
			cases[i].clip[2], cases[i].clip[3],
			&out[0], &out[1], &out[2], &out[3]);

		if (meets != cases[i].meets ||
		    memcmp(out, cases[i].written, sizeof(out)) != 0) {
			printf("intersect: %s gave %d %u,%u %ux%u\n",
			       cases[i].label, meets,
			       out[0], out[1], out[2], out[3]);
			return 1;
		}
	}

	return 0;
}

int main(void)
{
	int result;

	result = test_fill_rect_writes_surface_format_bytes();
	if (result)
		return 10 + result;

	result = test_copy_rect_handles_overlap();
	if (result)
		return 30 + result;

	result = test_scale_rect_bilinear_bgra8888_interpolates();
	if (result)
		return 50 + result;

	result = test_scale_rect_clipped_preserves_full_mapping();
	if (result)
		return 70 + result;

	result = test_scale_bgra8888_to_rgb15_rgb16();
	if (result)
		return 90 + result;

	result = test_scale_clipped_matches_reference_mapping();
	if (result)
		return 110 + result;

	result = test_scale_bilinear_source_wider_than_24_bits();
	if (result)
		return 120 + result;

	result = test_intersect_rect_bounds_clipped_writes();
	if (result)
		return 130 + result;

	return 0;
}
