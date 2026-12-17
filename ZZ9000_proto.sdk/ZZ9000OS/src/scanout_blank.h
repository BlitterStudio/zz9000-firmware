/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef SCANOUT_BLANK_H
#define SCANOUT_BLANK_H

#include <stdint.h>

#include "zz_regs.h"

/* A blank seen longer ago than this many frames no longer tells where the
 * output is: the video interrupt is paused or capture took the scanout. */
#define SCANOUT_BLANK_STALE_FRAMES 4U

/* Where the RTG output is in its frame, in global timer ticks. */
struct scanout_blank_clock {
	uint64_t blank_start; /* start of the last vertical blank seen */
	uint32_t period;      /* ticks per frame, 0 before a mode is set */
	uint32_t irq_delay;   /* ticks from blank start to the vblank interrupt */
	uint32_t seen;        /* blank_start holds a blank of this timing */
};

/* Take the timing of a newly programmed mode. The formatter counts htotal
 * pixels per line and vtotal lines per frame. Its vertical blank starts with
 * line vres, and it raises the vblank interrupt at pixel hres of line
 * vsync_start (video_formatter.v). The blank of the old timing is dropped. */
static inline void scanout_blank_set_timing(struct scanout_blank_clock *c,
		uint32_t hres, uint32_t vres, uint32_t htotal,
		uint32_t vsync_start, uint32_t vtotal, uint32_t pixel_hz,
		uint32_t ticks_per_second)
{
	uint64_t frame = (uint64_t)htotal * vtotal;
	uint64_t delay = (uint64_t)(vsync_start - vres) * htotal + hres;

	c->period = (uint32_t)((frame * ticks_per_second + pixel_hz / 2U) /
			       pixel_hz);
	c->irq_delay = (uint32_t)((delay * ticks_per_second + pixel_hz / 2U) /
				  pixel_hz);
	c->seen = 0;
}

/* The vblank interrupt of the RTG output arrived at irq_time. */
static inline void scanout_blank_seen(struct scanout_blank_clock *c,
				      uint64_t irq_time)
{
	c->blank_start = irq_time - c->irq_delay;
	c->seen = 1;
}

/* The low word of REG_ZZ_AAR_SCANOUT_BLANK at time now: 0 while in_blank,
 * else the microseconds, rounded up, until the next blank starts.
 * ZZ_AAR_SCANOUT_BLANK_UNKNOWN while capture owns the scanout, before a
 * mode and a blank of it are known, when the last blank is stale, or when a
 * frame is too long for the field. */
static inline uint16_t scanout_blank_in_us(const struct scanout_blank_clock *c,
		int capture, int in_blank, uint64_t now,
		uint32_t ticks_per_second)
{
	uint64_t elapsed, left;

	if (capture || c->period == 0U ||
	    (uint64_t)c->period * 1000000U >
	    (uint64_t)(ZZ_AAR_SCANOUT_BLANK_UNKNOWN - 1U) * ticks_per_second)
		return ZZ_AAR_SCANOUT_BLANK_UNKNOWN;
	if (in_blank)
		return 0;
	elapsed = now - c->blank_start;
	if (!c->seen ||
	    elapsed >= (uint64_t)c->period * SCANOUT_BLANK_STALE_FRAMES)
		return ZZ_AAR_SCANOUT_BLANK_UNKNOWN;
	/* A missed interrupt does not shift the phase: the output keeps
	 * its period. */
	left = (c->period - elapsed % c->period) % c->period;
	return (uint16_t)((left * 1000000U + ticks_per_second - 1U) /
			  ticks_per_second);
}

#endif
