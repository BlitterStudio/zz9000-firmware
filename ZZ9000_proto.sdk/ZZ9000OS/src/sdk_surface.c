/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 *
 * Small SDK surface helpers used by firmware mailbox services.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdk_surface.h"
#include "sdk_scale_step.h"
#include <string.h>

/* SDK_SURFACE_NO_NEON builds the scalar reference on ARM, for comparison. */
#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && \
	!defined(SDK_SURFACE_NO_NEON)
#include <arm_neon.h>
#define SURFACE_NEON 1
#endif

uint32_t sdk_surface_format_bytes(uint32_t format)
{
	switch (format) {
	case SDK_SURFACE_FORMAT_INDEX8:
		return 1U;
	case SDK_SURFACE_FORMAT_RGB565:
	case SDK_SURFACE_FORMAT_RGB555:
		return 2U;
	case SDK_SURFACE_FORMAT_RGB888:
		return 3U;
	case SDK_SURFACE_FORMAT_ARGB8888:
	case SDK_SURFACE_FORMAT_RGBA8888:
	case SDK_SURFACE_FORMAT_BGRA8888:
		return 4U;
	default:
		return 0U;
	}
}

static int surface_rect_valid(uint32_t width, uint32_t height,
                              uint32_t pitch, uint32_t bytes_per_pixel,
                              uint32_t x, uint32_t y,
                              uint32_t rect_width,
                              uint32_t rect_height)
{
	uint32_t row_bytes;

	if (bytes_per_pixel == 0U || width == 0U || height == 0U ||
	    pitch == 0U || rect_width == 0U || rect_height == 0U) {
		return 0;
	}
	if (x > width || y > height || rect_width > (width - x) ||
	    rect_height > (height - y)) {
		return 0;
	}
	if (rect_width > (0xffffffffU / bytes_per_pixel) ||
	    x > (0xffffffffU / bytes_per_pixel)) {
		return 0;
	}

	row_bytes = rect_width * bytes_per_pixel;
	if ((x * bytes_per_pixel) > pitch ||
	    row_bytes > (pitch - (x * bytes_per_pixel))) {
		return 0;
	}

	return 1;
}

int sdk_surface_intersect_rect(uint32_t ax, uint32_t ay, uint32_t aw,
                               uint32_t ah, uint32_t bx, uint32_t by,
                               uint32_t bw, uint32_t bh, uint32_t *out_x,
                               uint32_t *out_y, uint32_t *out_w,
                               uint32_t *out_h)
{
	uint64_t ax2;
	uint64_t ay2;
	uint64_t bx2;
	uint64_t by2;
	uint64_t x1;
	uint64_t y1;
	uint64_t x2;
	uint64_t y2;

	if (!out_x || !out_y || !out_w || !out_h ||
	    aw == 0U || ah == 0U || bw == 0U || bh == 0U)
		return 0;

	ax2 = (uint64_t)ax + aw;
	ay2 = (uint64_t)ay + ah;
	bx2 = (uint64_t)bx + bw;
	by2 = (uint64_t)by + bh;
	x1 = ax > bx ? ax : bx;
	y1 = ay > by ? ay : by;
	x2 = ax2 < bx2 ? ax2 : bx2;
	y2 = ay2 < by2 ? ay2 : by2;
	if (x1 >= x2 || y1 >= y2)
		return 0;
	if (x1 > 0xffffffffULL || y1 > 0xffffffffULL ||
	    (x2 - x1) > 0xffffffffULL || (y2 - y1) > 0xffffffffULL)
		return 0;

	*out_x = (uint32_t)x1;
	*out_y = (uint32_t)y1;
	*out_w = (uint32_t)(x2 - x1);
	*out_h = (uint32_t)(y2 - y1);
	return 1;
}

static void write_pixel(uint8_t *dst, uint32_t format, uint32_t color)
{
	switch (format) {
	case SDK_SURFACE_FORMAT_INDEX8:
		dst[0] = (uint8_t)color;
		break;
	case SDK_SURFACE_FORMAT_RGB565:
	case SDK_SURFACE_FORMAT_RGB555:
		dst[0] = (uint8_t)(color >> 8);
		dst[1] = (uint8_t)color;
		break;
	case SDK_SURFACE_FORMAT_ARGB8888:
		dst[0] = (uint8_t)(color >> 24);
		dst[1] = (uint8_t)(color >> 16);
		dst[2] = (uint8_t)(color >> 8);
		dst[3] = (uint8_t)color;
		break;
	case SDK_SURFACE_FORMAT_RGBA8888:
		dst[0] = (uint8_t)(color >> 16);
		dst[1] = (uint8_t)(color >> 8);
		dst[2] = (uint8_t)color;
		dst[3] = (uint8_t)(color >> 24);
		break;
	case SDK_SURFACE_FORMAT_BGRA8888:
		dst[0] = (uint8_t)color;
		dst[1] = (uint8_t)(color >> 8);
		dst[2] = (uint8_t)(color >> 16);
		dst[3] = (uint8_t)(color >> 24);
		break;
	case SDK_SURFACE_FORMAT_RGB888:
		dst[0] = (uint8_t)(color >> 16);
		dst[1] = (uint8_t)(color >> 8);
		dst[2] = (uint8_t)color;
		break;
	default:
		break;
	}
}

int sdk_surface_fill_rect(uint8_t *surface, uint32_t width, uint32_t height,
                          uint32_t pitch, uint32_t format,
                          uint32_t x, uint32_t y,
                          uint32_t rect_width, uint32_t rect_height,
                          uint32_t color)
{
	uint32_t bytes_per_pixel = sdk_surface_format_bytes(format);
	uint32_t row;
	uint32_t col;

	if (!surface ||
	    !surface_rect_valid(width, height, pitch, bytes_per_pixel,
	                        x, y, rect_width, rect_height)) {
		return 0;
	}

	for (row = 0; row < rect_height; row++) {
		uint8_t *dst_row = surface + ((y + row) * pitch) +
		                   (x * bytes_per_pixel);

		for (col = 0; col < rect_width; col++) {
			write_pixel(dst_row + (col * bytes_per_pixel),
			            format, color);
		}
	}

	return 1;
}

int sdk_surface_copy_rect(uint8_t *dst, uint32_t dst_width,
                          uint32_t dst_height, uint32_t dst_pitch,
                          const uint8_t *src, uint32_t src_width,
                          uint32_t src_height, uint32_t src_pitch,
                          uint32_t format, uint32_t src_x,
                          uint32_t src_y, uint32_t dst_x,
                          uint32_t dst_y, uint32_t rect_width,
                          uint32_t rect_height)
{
	uint32_t bytes_per_pixel = sdk_surface_format_bytes(format);
	uint32_t row_bytes;
	uint32_t row;
	int bottom_up;

	if (!dst || !src ||
	    !surface_rect_valid(dst_width, dst_height, dst_pitch,
	                        bytes_per_pixel, dst_x, dst_y,
	                        rect_width, rect_height) ||
	    !surface_rect_valid(src_width, src_height, src_pitch,
	                        bytes_per_pixel, src_x, src_y,
	                        rect_width, rect_height)) {
		return 0;
	}

	row_bytes = rect_width * bytes_per_pixel;
	bottom_up = (dst == src && dst_y > src_y);

	for (row = 0; row < rect_height; row++) {
		uint32_t copy_row = bottom_up ? (rect_height - 1U - row) : row;
		const uint8_t *src_row =
			src + ((src_y + copy_row) * src_pitch) +
			(src_x * bytes_per_pixel);
		uint8_t *dst_row =
			dst + ((dst_y + copy_row) * dst_pitch) +
			(dst_x * bytes_per_pixel);

		memmove(dst_row, src_row, row_bytes);
	}

	return 1;
}

static uint8_t bilinear_channel_weighted(uint8_t p00, uint8_t p10,
                                         uint8_t p01, uint8_t p11,
                                         uint32_t w00, uint32_t w10,
                                         uint32_t w01, uint32_t w11)
{
	return (uint8_t)((((uint32_t)p00 * w00) +
	                  ((uint32_t)p10 * w10) +
	                  ((uint32_t)p01 * w01) +
	                  ((uint32_t)p11 * w11) + 32768U) >> 16);
}

static uint8_t bilinear_channel(uint8_t p00, uint8_t p10,
                                uint8_t p01, uint8_t p11,
                                uint32_t wx, uint32_t wy)
{
	uint32_t ix = 256U - wx;
	uint32_t iy = 256U - wy;

	return bilinear_channel_weighted(
		p00, p10, p01, p11,
		ix * iy, wx * iy, ix * wy, wx * wy);
}

#ifdef SURFACE_NEON
/* Blend all four channels, rounding just once as in bilinear_channel(). */
static inline uint16x4_t bilinear_pixel_neon(const uint8_t *top,
                                             const uint8_t *bottom,
                                             uint32_t pos, uint32_t wy)
{
	uint32_t offset = (pos >> 8) * 4U;
	uint32_t wx = pos & 0xffU;
	uint8x8_t upper = vld1_u8(top + offset);
	uint8x8_t lower = vld1_u8(bottom + offset);
	/* upper * 256 + (lower - upper) * wy: the difference wraps, but the
	 * result is exact in 0..65280. */
	uint16x8_t columns = vmlaq_n_u16(vshll_n_u8(upper, 8),
	                                 vsubl_u8(lower, upper),
	                                 (uint16_t)wy);
	uint32x4_t sum = vmull_n_u16(vget_low_u16(columns),
	                             (uint16_t)(256U - wx));

	sum = vmlal_n_u16(sum, vget_high_u16(columns), (uint16_t)wx);
	return vrshrn_n_u32(sum, 16);
}

/* Pack two BGRA pixels in framebuffer byte order without moving each
 * channel back to the ARM core. */
static inline void store_rgb_pair(uint8_t *dst, uint8x8_t bgra,
                                  uint32_t format)
{
	uint32x2_t c = vreinterpret_u32_u8(bgra);
	uint32x2_t red = vand_u32(c, vdup_n_u32(0xf80000U));
	uint32x2_t green;
	uint32x2_t rgb;
	uint8x8_t bytes;

	if (format == SDK_SURFACE_FORMAT_RGB565) {
		green = vand_u32(c, vdup_n_u32(0xfc00U));
		rgb = vorr_u32(vshr_n_u32(red, 8), vshr_n_u32(green, 5));
	} else {
		green = vand_u32(c, vdup_n_u32(0xf800U));
		rgb = vorr_u32(vshr_n_u32(red, 9), vshr_n_u32(green, 6));
	}
	rgb = vorr_u32(rgb, vand_u32(vshr_n_u32(c, 3), vdup_n_u32(31U)));
	bytes = vrev16_u8(vreinterpret_u8_u16(vmovn_u32(vcombine_u32(rgb, rgb))));
	if (((uintptr_t)dst & 3U) == 0U)
		vst1_lane_u32((uint32_t *)(void *)dst, vreinterpret_u32_u8(bytes), 0);
	else
		memcpy(dst, &bytes, 4U);
}

/* Return the number of pixels written. Leave a lone pixel or a sample
 * lacking a right neighbour to the scalar loop with its original phase.
 * A zero conversion format preserves all four channels in source order. */
static inline uint32_t bilinear_pairs_neon(
	uint8_t *dst, const uint8_t *top, const uint8_t *bottom,
	uint32_t src_width, uint32_t count, struct coord_step *col,
	uint32_t wy, uint32_t convert_to)
{
	uint32_t x;

	for (x = 0; x + 1U < count; x += 2U) {
		struct coord_step next = *col;
		uint32_t a = next.pos;
		uint32_t b;
		uint8x8_t pixels;

		coord_step_next(&next);
		b = next.pos;
		if ((a >> 8) + 1U >= src_width || (b >> 8) + 1U >= src_width)
			break;
		coord_step_next(&next);
		*col = next;
		pixels = vmovn_u16(vcombine_u16(
			bilinear_pixel_neon(top, bottom, a, wy),
			bilinear_pixel_neon(top, bottom, b, wy)));
		if (convert_to)
			store_rgb_pair(dst + x * 2U, pixels, convert_to);
		else
			vst1_u8(dst + x * 4U, pixels);
	}
	return x;
}
#endif

static void scale_nearest_rect_clipped(uint8_t *dst, uint32_t dst_pitch,
                                       const uint8_t *src,
                                       uint32_t src_pitch,
                                       uint32_t bytes_per_pixel,
                                       uint32_t src_x, uint32_t src_y,
                                       uint32_t src_rect_width,
                                       uint32_t src_rect_height,
                                       uint32_t dst_x, uint32_t dst_y,
                                       uint32_t dst_rect_width,
                                       uint32_t dst_rect_height,
                                       uint32_t clip_x, uint32_t clip_y,
                                       uint32_t clip_width,
                                       uint32_t clip_height)
{
	/* Nearest offset: floor(local * src_size / dst_size). */
	struct coord_step row = coord_step_at(
		clip_y - dst_y, src_rect_height, dst_rect_height);
	const struct coord_step first_col = coord_step_at(
		clip_x - dst_x, src_rect_width, dst_rect_width);
	uint32_t y;

	for (y = 0; y < clip_height; y++) {
		const uint8_t *src_row =
			src + ((src_y + row.pos) * src_pitch) +
			(src_x * bytes_per_pixel);
		uint8_t *dst_row =
			dst + ((clip_y + y) * dst_pitch) +
			(clip_x * bytes_per_pixel);
		struct coord_step col = first_col;
		uint32_t x;

		if (bytes_per_pixel == 4U &&
		    (((uintptr_t)src_row | (uintptr_t)dst_row) & 3U) == 0U) {
			/* Aligned pixels are either identical or disjoint, so a
			 * word copy matches the byte loop even in place. */
			for (x = 0; x < clip_width; x++) {
				uint32_t pixel;

				memcpy(&pixel, src_row + (col.pos * 4U), 4U);
				memcpy(dst_row + (x * 4U), &pixel, 4U);
				coord_step_next(&col);
			}
		} else {
			for (x = 0; x < clip_width; x++) {
				const uint8_t *src_px =
					src_row + (col.pos * bytes_per_pixel);
				uint8_t *dst_px =
					dst_row + (x * bytes_per_pixel);
				uint32_t b;

				for (b = 0; b < bytes_per_pixel; b++)
					dst_px[b] = src_px[b];
				coord_step_next(&col);
			}
		}
		coord_step_next(&row);
	}
}

static void scale_nearest_rect(uint8_t *dst, uint32_t dst_pitch,
                               const uint8_t *src, uint32_t src_pitch,
                               uint32_t bytes_per_pixel,
                               uint32_t src_x, uint32_t src_y,
                               uint32_t src_rect_width,
                               uint32_t src_rect_height,
                               uint32_t dst_x, uint32_t dst_y,
                               uint32_t dst_rect_width,
                               uint32_t dst_rect_height)
{
	scale_nearest_rect_clipped(dst, dst_pitch, src, src_pitch,
	                           bytes_per_pixel, src_x, src_y,
	                           src_rect_width, src_rect_height,
	                           dst_x, dst_y, dst_rect_width,
	                           dst_rect_height, dst_x, dst_y,
	                           dst_rect_width, dst_rect_height);
}

static void scale_bilinear_4byte_rect_clipped(
	uint8_t *dst, uint32_t dst_pitch, const uint8_t *src,
	uint32_t src_pitch, uint32_t src_x, uint32_t src_y,
	uint32_t src_rect_width, uint32_t src_rect_height,
	uint32_t dst_x, uint32_t dst_y, uint32_t dst_rect_width,
	uint32_t dst_rect_height, uint32_t clip_x, uint32_t clip_y,
	uint32_t clip_width, uint32_t clip_height)
{
	struct coord_step row = bilinear_step_at(
		clip_y - dst_y, src_rect_height, dst_rect_height);
	const struct coord_step first_col = bilinear_step_at(
		clip_x - dst_x, src_rect_width, dst_rect_width);
	uint32_t y;

	for (y = 0; y < clip_height; y++) {
		uint32_t sy_fp = row.pos;
		uint32_t sy0 = src_y + (sy_fp >> 8);
		uint32_t sy1 = sy0;
		uint32_t wy = sy_fp & 0xffU;
		uint8_t *dst_row = dst + ((clip_y + y) * dst_pitch) +
		                    (clip_x * 4U);
		struct coord_step col = first_col;
		uint32_t x;

		if ((sy0 - src_y + 1U) < src_rect_height)
			sy1 = sy0 + 1U;

		x = 0U;
#ifdef SURFACE_NEON
		/* Preserve single-pixel traversal for in-place draws. */
		if (src != dst)
			x = bilinear_pairs_neon(
				dst_row, src + sy0 * src_pitch + src_x * 4U,
				src + sy1 * src_pitch + src_x * 4U,
				src_rect_width, clip_width, &col, wy, 0U);
#endif
		for (; x < clip_width; x++) {
			uint32_t sx_fp = col.pos;
			uint32_t sx0 = src_x + (sx_fp >> 8);
			uint32_t sx1 = sx0;
			uint32_t wx = sx_fp & 0xffU;
			const uint8_t *p00;
			const uint8_t *p10;
			const uint8_t *p01;
			const uint8_t *p11;
			uint8_t *dst_px = dst_row + (x * 4U);
			uint32_t b;

			if ((sx0 - src_x + 1U) < src_rect_width)
				sx1 = sx0 + 1U;

			p00 = src + (sy0 * src_pitch) + (sx0 * 4U);
			p10 = src + (sy0 * src_pitch) + (sx1 * 4U);
			p01 = src + (sy1 * src_pitch) + (sx0 * 4U);
			p11 = src + (sy1 * src_pitch) + (sx1 * 4U);
			for (b = 0; b < 4U; b++) {
				dst_px[b] = bilinear_channel(p00[b], p10[b],
				                             p01[b], p11[b],
				                             wx, wy);
			}
			coord_step_next(&col);
		}
		coord_step_next(&row);
	}
}

static void scale_bilinear_4byte_rect(uint8_t *dst, uint32_t dst_pitch,
                                      const uint8_t *src, uint32_t src_pitch,
                                      uint32_t src_x, uint32_t src_y,
                                      uint32_t src_rect_width,
                                      uint32_t src_rect_height,
                                      uint32_t dst_x, uint32_t dst_y,
                                      uint32_t dst_rect_width,
                                      uint32_t dst_rect_height)
{
	scale_bilinear_4byte_rect_clipped(dst, dst_pitch, src, src_pitch,
	                                  src_x, src_y, src_rect_width,
	                                  src_rect_height, dst_x, dst_y,
	                                  dst_rect_width, dst_rect_height,
	                                  dst_x, dst_y, dst_rect_width,
	                                  dst_rect_height);
}

static void scale_bgra_to_rgb555_rgb565_rect_clipped(
	uint8_t *dst, uint32_t dst_pitch, uint32_t dst_format,
	const uint8_t *src, uint32_t src_pitch,
	uint32_t src_x, uint32_t src_y, uint32_t src_rect_width,
	uint32_t src_rect_height, uint32_t dst_x, uint32_t dst_y,
	uint32_t dst_rect_width, uint32_t dst_rect_height,
	uint32_t clip_x, uint32_t clip_y, uint32_t clip_width,
	uint32_t clip_height, uint32_t filter)
{
	uint32_t red_shift = dst_format == SDK_SURFACE_FORMAT_RGB565 ? 8U : 7U;
	uint32_t green_mask = dst_format == SDK_SURFACE_FORMAT_RGB565 ?
	                      0xfcU : 0xf8U;
	uint32_t green_shift = dst_format == SDK_SURFACE_FORMAT_RGB565 ? 3U : 2U;
	struct coord_step row;
	struct coord_step first_col;
	uint32_t y;

	if (filter == SDK_SCALE_NEAREST) {
		row = coord_step_at(clip_y - dst_y, src_rect_height,
		                    dst_rect_height);
		first_col = coord_step_at(clip_x - dst_x, src_rect_width,
		                          dst_rect_width);
	} else {
		row = bilinear_step_at(clip_y - dst_y, src_rect_height,
		                       dst_rect_height);
		first_col = bilinear_step_at(clip_x - dst_x, src_rect_width,
		                             dst_rect_width);
	}

	for (y = 0U; y < clip_height; y++) {
		uint32_t sample_y = 0U;
		uint32_t sy0 = 0U;
		uint32_t sy1 = 0U;
		uint32_t wy = 0U;
		uint8_t *dst_row = dst + ((clip_y + y) * dst_pitch) +
		                   (clip_x * 2U);
		struct coord_step col = first_col;
		uint32_t x;

		if (filter == SDK_SCALE_NEAREST) {
			sample_y = src_y + row.pos;
		} else {
			uint32_t sy_fp = row.pos;

			sy0 = src_y + (sy_fp >> 8);
			sy1 = sy0;
			wy = sy_fp & 0xffU;
			if ((sy0 - src_y + 1U) < src_rect_height)
				sy1 = sy0 + 1U;
		}
		coord_step_next(&row);

		x = 0U;
#ifdef SURFACE_NEON
		if (filter == SDK_SCALE_BILINEAR && src != dst)
			x = bilinear_pairs_neon(
				dst_row, src + sy0 * src_pitch + src_x * 4U,
				src + sy1 * src_pitch + src_x * 4U,
				src_rect_width, clip_width, &col, wy, dst_format);
#endif
		for (; x < clip_width; x++) {
			uint8_t *dst_pixel = dst_row + (x * 2U);
			uint8_t b;
			uint8_t g;
			uint8_t r;
			uint16_t pixel;

			if (filter == SDK_SCALE_NEAREST) {
				uint32_t sample_x = src_x + col.pos;
				const uint8_t *sample = src + (sample_y * src_pitch) +
				                        (sample_x * 4U);

				coord_step_next(&col);
				b = sample[0];
				g = sample[1];
				r = sample[2];
			} else {
				uint32_t sx_fp = col.pos;
				uint32_t sx0 = src_x + (sx_fp >> 8);
				uint32_t sx1 = sx0;
				uint32_t wx = sx_fp & 0xffU;
				uint32_t ix = 256U - wx;
				uint32_t iy = 256U - wy;
				uint32_t w00 = ix * iy;
				uint32_t w10 = wx * iy;
				uint32_t w01 = ix * wy;
				uint32_t w11 = wx * wy;
				const uint8_t *p00;
				const uint8_t *p10;
				const uint8_t *p01;
				const uint8_t *p11;

				coord_step_next(&col);
				if ((sx0 - src_x + 1U) < src_rect_width)
					sx1 = sx0 + 1U;
				p00 = src + (sy0 * src_pitch) + (sx0 * 4U);
				p10 = src + (sy0 * src_pitch) + (sx1 * 4U);
				p01 = src + (sy1 * src_pitch) + (sx0 * 4U);
				p11 = src + (sy1 * src_pitch) + (sx1 * 4U);
				b = bilinear_channel_weighted(
					p00[0], p10[0], p01[0], p11[0],
					w00, w10, w01, w11);
				g = bilinear_channel_weighted(
					p00[1], p10[1], p01[1], p11[1],
					w00, w10, w01, w11);
				r = bilinear_channel_weighted(
					p00[2], p10[2], p01[2], p11[2],
					w00, w10, w01, w11);
			}

			pixel = (uint16_t)((((uint32_t)r & 0xf8U) << red_shift) |
			                   (((uint32_t)g & green_mask) << green_shift) |
			                   ((uint32_t)b >> 3));
			dst_pixel[0] = (uint8_t)(pixel >> 8);
			dst_pixel[1] = (uint8_t)pixel;
		}
	}
}

int sdk_surface_scale_rect(uint8_t *dst, uint32_t dst_width,
                           uint32_t dst_height, uint32_t dst_pitch,
                           const uint8_t *src, uint32_t src_width,
                           uint32_t src_height, uint32_t src_pitch,
                           uint32_t format, uint32_t src_x,
                           uint32_t src_y, uint32_t src_rect_width,
                           uint32_t src_rect_height, uint32_t dst_x,
                           uint32_t dst_y, uint32_t dst_rect_width,
                           uint32_t dst_rect_height, uint32_t filter)
{
	uint32_t bytes_per_pixel = sdk_surface_format_bytes(format);

	if (!dst || !src ||
	    !surface_rect_valid(src_width, src_height, src_pitch,
	                        bytes_per_pixel, src_x, src_y,
	                        src_rect_width, src_rect_height) ||
	    !surface_rect_valid(dst_width, dst_height, dst_pitch,
	                        bytes_per_pixel, dst_x, dst_y,
	                        dst_rect_width, dst_rect_height)) {
		return 0;
	}

	if (filter == SDK_SCALE_NEAREST) {
		scale_nearest_rect(dst, dst_pitch, src, src_pitch,
		                   bytes_per_pixel, src_x, src_y,
		                   src_rect_width, src_rect_height,
		                   dst_x, dst_y,
		                   dst_rect_width, dst_rect_height);
		return 1;
	}

	if (filter == SDK_SCALE_BILINEAR && bytes_per_pixel == 4U) {
		scale_bilinear_4byte_rect(dst, dst_pitch, src, src_pitch,
		                          src_x, src_y,
		                          src_rect_width, src_rect_height,
		                          dst_x, dst_y,
		                          dst_rect_width, dst_rect_height);
		return 1;
	}

	return 0;
}

int sdk_surface_scale_rect_clipped(
	uint8_t *dst, uint32_t dst_width, uint32_t dst_height,
	uint32_t dst_pitch, const uint8_t *src, uint32_t src_width,
	uint32_t src_height, uint32_t src_pitch, uint32_t format,
	uint32_t src_x, uint32_t src_y, uint32_t src_rect_width,
	uint32_t src_rect_height, uint32_t dst_x, uint32_t dst_y,
	uint32_t dst_rect_width, uint32_t dst_rect_height,
	uint32_t clip_x, uint32_t clip_y, uint32_t clip_width,
	uint32_t clip_height, uint32_t filter)
{
	uint32_t bytes_per_pixel = sdk_surface_format_bytes(format);
	uint32_t visible_x;
	uint32_t visible_y;
	uint32_t visible_w;
	uint32_t visible_h;

	if (!dst || !src ||
	    !surface_rect_valid(src_width, src_height, src_pitch,
	                        bytes_per_pixel, src_x, src_y,
	                        src_rect_width, src_rect_height) ||
	    !surface_rect_valid(dst_width, dst_height, dst_pitch,
	                        bytes_per_pixel, dst_x, dst_y,
	                        dst_rect_width, dst_rect_height) ||
	    clip_width == 0U || clip_height == 0U) {
		return 0;
	}

	if (!sdk_surface_intersect_rect(
		    dst_x, dst_y, dst_rect_width, dst_rect_height,
		    clip_x, clip_y, clip_width, clip_height,
		    &visible_x, &visible_y, &visible_w, &visible_h)) {
		return 1;
	}
	if (!surface_rect_valid(dst_width, dst_height, dst_pitch,
	                        bytes_per_pixel, visible_x, visible_y,
	                        visible_w, visible_h)) {
		return 0;
	}

	if (filter == SDK_SCALE_NEAREST) {
		scale_nearest_rect_clipped(dst, dst_pitch, src, src_pitch,
		                           bytes_per_pixel, src_x, src_y,
		                           src_rect_width, src_rect_height,
		                           dst_x, dst_y, dst_rect_width,
		                           dst_rect_height, visible_x,
		                           visible_y, visible_w, visible_h);
		return 1;
	}

	if (filter == SDK_SCALE_BILINEAR && bytes_per_pixel == 4U) {
		scale_bilinear_4byte_rect_clipped(
			dst, dst_pitch, src, src_pitch, src_x, src_y,
			src_rect_width, src_rect_height, dst_x, dst_y,
			dst_rect_width, dst_rect_height, visible_x, visible_y,
			visible_w, visible_h);
		return 1;
	}

	return 0;
}

int sdk_surface_scale_formats_supported(uint32_t src_format,
                                        uint32_t dst_format,
                                        uint32_t filter)
{
	uint32_t bytes_per_pixel;

	if (filter != SDK_SCALE_NEAREST && filter != SDK_SCALE_BILINEAR)
		return 0;
	if (src_format == dst_format) {
		bytes_per_pixel = sdk_surface_format_bytes(src_format);
		return bytes_per_pixel != 0U &&
		       (filter == SDK_SCALE_NEAREST || bytes_per_pixel == 4U);
	}
	return src_format == SDK_SURFACE_FORMAT_BGRA8888 &&
	       (dst_format == SDK_SURFACE_FORMAT_RGB565 ||
	        dst_format == SDK_SURFACE_FORMAT_RGB555);
}

int sdk_surface_scale_rect_formats(
	uint8_t *dst, uint32_t dst_width, uint32_t dst_height,
	uint32_t dst_pitch, uint32_t dst_format,
	const uint8_t *src, uint32_t src_width, uint32_t src_height,
	uint32_t src_pitch, uint32_t src_format,
	uint32_t src_x, uint32_t src_y, uint32_t src_rect_width,
	uint32_t src_rect_height, uint32_t dst_x, uint32_t dst_y,
	uint32_t dst_rect_width, uint32_t dst_rect_height,
	uint32_t filter)
{
	if (src_format == dst_format) {
		return sdk_surface_scale_rect(
			dst, dst_width, dst_height, dst_pitch,
			src, src_width, src_height, src_pitch, src_format,
			src_x, src_y, src_rect_width, src_rect_height,
			dst_x, dst_y, dst_rect_width, dst_rect_height, filter);
	}
	return sdk_surface_scale_rect_formats_clipped(
		dst, dst_width, dst_height, dst_pitch, dst_format,
		src, src_width, src_height, src_pitch, src_format,
		src_x, src_y, src_rect_width, src_rect_height,
		dst_x, dst_y, dst_rect_width, dst_rect_height,
		dst_x, dst_y, dst_rect_width, dst_rect_height, filter);
}

int sdk_surface_scale_rect_formats_clipped(
	uint8_t *dst, uint32_t dst_width, uint32_t dst_height,
	uint32_t dst_pitch, uint32_t dst_format,
	const uint8_t *src, uint32_t src_width, uint32_t src_height,
	uint32_t src_pitch, uint32_t src_format,
	uint32_t src_x, uint32_t src_y, uint32_t src_rect_width,
	uint32_t src_rect_height, uint32_t dst_x, uint32_t dst_y,
	uint32_t dst_rect_width, uint32_t dst_rect_height,
	uint32_t clip_x, uint32_t clip_y, uint32_t clip_width,
	uint32_t clip_height, uint32_t filter)
{
	uint32_t src_bytes = sdk_surface_format_bytes(src_format);
	uint32_t dst_bytes = sdk_surface_format_bytes(dst_format);
	uint32_t visible_x;
	uint32_t visible_y;
	uint32_t visible_w;
	uint32_t visible_h;

	if (src_format == dst_format) {
		return sdk_surface_scale_rect_clipped(
			dst, dst_width, dst_height, dst_pitch,
			src, src_width, src_height, src_pitch, src_format,
			src_x, src_y, src_rect_width, src_rect_height,
			dst_x, dst_y, dst_rect_width, dst_rect_height,
			clip_x, clip_y, clip_width, clip_height, filter);
	}
	if (!dst || !src ||
	    !sdk_surface_scale_formats_supported(src_format, dst_format,
	                                         filter) ||
	    !surface_rect_valid(src_width, src_height, src_pitch, src_bytes,
	                        src_x, src_y, src_rect_width, src_rect_height) ||
	    !surface_rect_valid(dst_width, dst_height, dst_pitch, dst_bytes,
	                        dst_x, dst_y, dst_rect_width, dst_rect_height) ||
	    clip_width == 0U || clip_height == 0U) {
		return 0;
	}
	if (!sdk_surface_intersect_rect(
		    dst_x, dst_y, dst_rect_width, dst_rect_height,
		    clip_x, clip_y, clip_width, clip_height,
		    &visible_x, &visible_y, &visible_w, &visible_h)) {
		return 1;
	}
	if (!surface_rect_valid(dst_width, dst_height, dst_pitch, dst_bytes,
	                        visible_x, visible_y, visible_w, visible_h)) {
		return 0;
	}

	scale_bgra_to_rgb555_rgb565_rect_clipped(
		dst, dst_pitch, dst_format, src, src_pitch,
		src_x, src_y, src_rect_width, src_rect_height,
		dst_x, dst_y, dst_rect_width, dst_rect_height,
		visible_x, visible_y, visible_w, visible_h, filter);
	return 1;
}
