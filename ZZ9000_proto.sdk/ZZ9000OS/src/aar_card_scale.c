/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The card-drawn scaled present's pixel work, in its own object so that it
 * builds as ARM at -O2 like the other pixel paths (zzapp_services.o, which
 * calls it, is a Thumb-2 -Os control-path object) and so that its code
 * placement does not move with unrelated changes around it.
 */
#include "aar_card_scale.h"

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

/* One destination row: a scale target is at most 4096 pixels of at most 4
 * bytes (scale_target_take). Used only inside an AAR API body, which holds
 * the API lock and is not preempted, so one buffer serves every app, and so
 * does one row plan below. */
static uint8_t scale_line[4096U * 4U] __attribute__((aligned(64)));

#ifdef __ARM_NEON
/*
 * The horizontal mapping of an enlarged frame, per 16 bytes of destination
 * row: the source byte offset to load 16 bytes from, and which of those each
 * destination byte takes. Enlarging, neighbouring destination pixels take the
 * same or the next source pixel, so one such load covers the whole block.
 */
#define SCALE_BLOCKS (sizeof(scale_line) / 16U)
static uint16_t plan_offset[SCALE_BLOCKS];
static uint8_t plan_index[SCALE_BLOCKS][16] __attribute__((aligned(16)));

/* With fewer source rows to build than this, the plan is not worth making. */
#define SCALE_PLAN_MIN_ROWS 8U

/* Plans one block, stepping *sx and *ax over its pixels as aar_card_scale
 * does along a row. */
static void plan_block(uint32_t block, uint32_t *sx, uint32_t *ax,
		       uint32_t sw, uint32_t dw, uint32_t bpp)
{
	uint32_t first = 0U, i, b;

	for (i = 0U; i < 16U; i += bpp) {
		if (*ax >= 2U * dw) {
			*ax -= 2U * dw;
			(*sx)++;
		}
		*ax += 2U * sw;
		if (i == 0U) {
			/* The load stays inside the source row. */
			const uint32_t last = sw - 16U / bpp;

			first = *sx < last ? *sx : last;
			plan_offset[block] = (uint16_t)(first * bpp);
		}
		for (b = 0U; b < bpp; b++)
			plan_index[block][i + b] =
				(uint8_t)((*sx - first) * bpp + b);
	}
}

/* aar_card_scale for sw < dw <= 4096 and sw * bpp >= 16. */
static void scale_frame_planned(const uint8_t *src, uint32_t src_pitch,
				uint32_t sw, uint32_t sh, uint8_t *dst,
				uint32_t dst_pitch, uint32_t dw, uint32_t dh,
				uint32_t bpp)
{
	const uint32_t row_bytes = dw * bpp;
	const uint32_t pixels = 16U / bpp;
	uint32_t made_sy = sh;
	uint32_t block = 0U, x, sx = 0U, ax = sw;
	uint32_t y, sy = 0U, ay = sh;

	for (x = 0U; x + pixels <= dw; x += pixels)
		plan_block(block++, &sx, &ax, sw, dw, bpp);
	if (x < dw) {
		/* The odd tail is a full block ending at the row's end,
		 * overlapping the one before it. */
		const uint32_t centre = (2U * (dw - pixels) + 1U) * sw;

		sx = centre / (2U * dw);
		ax = centre - sx * 2U * dw;
		plan_block(block, &sx, &ax, sw, dw, bpp);
	}

	for (y = 0U; y < dh; y++, dst += dst_pitch) {
		while (ay >= 2U * dh) {
			ay -= 2U * dh;
			sy++;
		}
		ay += 2U * sh;
		if (made_sy != sy) {
			const uint8_t *srow = src + sy * src_pitch;
			uint32_t at;

			for (block = 0U, at = 0U; at < row_bytes;
			     block++, at += 16U) {
				const uint32_t to = at + 16U <= row_bytes ?
						    at : row_bytes - 16U;
				const uint8x16_t s =
					vld1q_u8(srow + plan_offset[block]);
				const uint8x8x2_t table = {
					{ vget_low_u8(s), vget_high_u8(s) }
				};
				const uint8_t *index = plan_index[block];

				vst1q_u8(scale_line + to, vcombine_u8(
					vtbl2_u8(table, vld1_u8(index)),
					vtbl2_u8(table, vld1_u8(index + 8))));
			}
			made_sy = sy;
		}
		memcpy(dst, scale_line, row_bytes);
	}
}
#endif

void aar_card_scale_frame(const uint8_t *src, uint32_t src_pitch,
			  uint32_t sw, uint32_t sh, uint8_t *dst,
			  uint32_t dst_pitch, uint32_t dw, uint32_t dh,
			  uint32_t bpp)
{
#ifdef __ARM_NEON
	if (sw < dw && dw <= 4096U && (bpp == 1U || bpp == 2U || bpp == 4U) &&
	    sw >= 16U / bpp && sh >= SCALE_PLAN_MIN_ROWS &&
	    dh >= SCALE_PLAN_MIN_ROWS) {
		scale_frame_planned(src, src_pitch, sw, sh, dst, dst_pitch,
				    dw, dh, bpp);
		return;
	}
#endif
	aar_card_scale(src, src_pitch, sw, sh, dst, dst_pitch, dw, dh, bpp,
		       scale_line);
}
