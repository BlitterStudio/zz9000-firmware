/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AAR_CARD_SCALE_H
#define AAR_CARD_SCALE_H

#include <stdint.h>
#include <string.h>

/*
 * A scaled AAR display drawn by the card: aar-run names the rectangle of its
 * Picasso96 screen bitmap that the app's frame fills (docs/app-runtime.md,
 * "Card-drawn scaled displays"), and the runtime draws each flipped frame
 * there itself.
 */
struct aar_scale_target {
	uint32_t src;       /* ARM address of the client's surface */
	uint32_t dst;       /* ARM address of the rectangle's first pixel */
	uint16_t dst_pitch; /* bytes per row of the screen bitmap */
	uint16_t row_bytes; /* rectangle width in bytes */
	uint16_t rows;      /* rectangle height, 0 for none */
};

/*
 * Nearest-neighbour scale of a sw x sh frame into a dw x dh rectangle, bpp
 * bytes per pixel (1, 2 or 4). Destination pixel (x, y) takes source pixel
 * ((2x + 1) * sw / (2 dw), (2y + 1) * sh / (2 dh)), the pixel under its
 * centre: the same pixels aar-run's own scaler (aar_serve_scale_nn) picks,
 * so the pointer mapping it reports matches what is shown.
 *
 * Each source row is scaled once into line (dw * bpp bytes, cached memory)
 * and copied from there to every destination row that takes it. When the
 * widths are equal, a source row already is the destination row: it is
 * copied straight from src and line is not used. The destination is only
 * written, never read, so it may be mapped non-cacheable.
 */
static inline void aar_card_scale(const uint8_t *src, uint32_t src_pitch,
				  uint32_t sw, uint32_t sh, uint8_t *dst,
				  uint32_t dst_pitch, uint32_t dw, uint32_t dh,
				  uint32_t bpp, uint8_t *line)
{
	const uint32_t row_bytes = dw * bpp;
	uint32_t made_sy = 0U;
	int made = 0;
	uint32_t y, sy = 0U, ay = sh;

	if (!sw || !sh || !dw || !dh)
		return;
	if (sw == dw) {
		for (y = 0U; y < dh; y++, dst += dst_pitch) {
			while (ay >= 2U * dh) {
				ay -= 2U * dh;
				sy++;
			}
			ay += 2U * sh;
			memcpy(dst, src + sy * src_pitch, row_bytes);
		}
		return;
	}
	for (y = 0U; y < dh; y++, dst += dst_pitch) {
		while (ay >= 2U * dh) {
			ay -= 2U * dh;
			sy++;
		}
		ay += 2U * sh;
		if (!made || made_sy != sy) {
			const uint8_t *srow = src + sy * src_pitch;
			uint32_t x, sx = 0U, ax = sw;

			if (bpp == 2U) {
				const uint16_t *s16 = (const uint16_t *)(const void *)srow;
				uint16_t *l16 = (uint16_t *)(void *)line;

				for (x = 0U; x < dw; x++) {
					while (ax >= 2U * dw) {
						ax -= 2U * dw;
						sx++;
					}
					ax += 2U * sw;
					l16[x] = s16[sx];
				}
			} else if (bpp == 4U) {
				const uint32_t *s32 = (const uint32_t *)(const void *)srow;
				uint32_t *l32 = (uint32_t *)(void *)line;

				for (x = 0U; x < dw; x++) {
					while (ax >= 2U * dw) {
						ax -= 2U * dw;
						sx++;
					}
					ax += 2U * sw;
					l32[x] = s32[sx];
				}
			} else {
				for (x = 0U; x < dw; x++) {
					while (ax >= 2U * dw) {
						ax -= 2U * dw;
						sx++;
					}
					ax += 2U * sw;
					line[x] = srow[sx];
				}
			}
			made = 1;
			made_sy = sy;
		}
		memcpy(dst, line, row_bytes);
	}
}

/* aar_card_scale with the firmware's own line buffer (aar_card_scale.c). */
void aar_card_scale_frame(const uint8_t *src, uint32_t src_pitch,
			  uint32_t sw, uint32_t sh, uint8_t *dst,
			  uint32_t dst_pitch, uint32_t dw, uint32_t dh,
			  uint32_t bpp);

#endif
