/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BLITTER_REGS_H_
#define BLITTER_REGS_H_

#include <stdint.h>

#include "zz_video_modes.h"

/*
 * The register-fed operands of the blitter, pan and sprite registers: the
 * host writes them one by one and a later register write reads them.
 *
 * The Zorro II RTG driver skips a write whose value it believes the card
 * already holds, and a freshly loaded driver believes these start values.
 * blitter_regs_init() therefore runs at firmware start and again on every
 * Amiga reset. Nothing reads these fields between register writes, so
 * resetting them does not move or redraw anything on screen.
 */
struct blitter_regs {
	uint32_t pan_hi;		/* REG_ZZ_PAN_HI, in the upper half */
	uint32_t src_offset;
	uint32_t dst_offset;
	uint32_t rgb;
	uint32_t rgb2;
	uint32_t colormode;
	uint16_t colormode_hibyte;	/* mask, minterm or draw mode */
	uint16_t x1;
	uint16_t y1;
	uint16_t x2;
	uint16_t y2;
	uint16_t x3;
	uint16_t y3;
	uint16_t dst_pitch;
	uint16_t src_pitch;
	uint16_t user1;
	uint16_t user2;
	int16_t user3;			/* line Bresenham work-variable seed */
};

static inline void blitter_regs_init(struct blitter_regs *regs)
{
	*regs = (struct blitter_regs){ .colormode = MNTVA_COLOR_32BIT };
}

/* Scan-out offset for a REG_ZZ_PAN_LO write: the written address moved by
 * x1/y1 pixels inside a screen that is x2 pixels wide. */
static inline uint32_t blitter_regs_pan_offset(const struct blitter_regs *regs,
					       uint32_t raw_pan)
{
	uint32_t width = regs->x2;
	uint32_t offset = raw_pan;

	offset += (uint32_t)regs->x1 << regs->colormode;
	offset += regs->y1 * (width << regs->colormode);
	return offset;
}

#endif
