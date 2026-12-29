/* Panning in image pixels, shared by both viewer back ends.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef ZZ9K_VIEW_PAN_H
#define ZZ9K_VIEW_PAN_H

#include <stdint.h>

/* Measure from the press, not the last motion: rounding individual moves
 * loses slow drags at high zoom. A positive delta pulls the picture right/down. */
static inline uint32_t zz9k_view_drag_position(uint32_t start, int delta,
                                               uint32_t total, uint32_t visible,
                                               uint32_t drawn)
{
	uint32_t distance = (uint32_t)(delta < 0 ? -delta : delta);
	uint32_t limit = total - visible;

	if (visible != drawn)
		distance = (uint32_t)(((uint64_t)distance * visible + drawn / 2U) / drawn);
	if (delta > 0)
		return distance < start ? start - distance : 0U;
	return distance < limit - start ? start + distance : limit;
}

typedef struct ZZ9KViewPan {
	uint32_t from, target;
	uint32_t start_us;
} ZZ9KViewPan;

static inline int zz9k_view_panning(const ZZ9KViewPan *pan)
{
	return pan->from != pan->target;
}

static inline void zz9k_view_pan_key(ZZ9KViewPan *pan, uint32_t top,
                                     uint32_t total, uint32_t visible,
                                     int forward, uint32_t now_us)
{
	uint32_t step = visible / 8U;
	uint32_t limit = total - visible;
	uint32_t base = top;

	/* Repeats extend the destination. A reversal starts at the displayed pixel. */
	if (zz9k_view_panning(pan) && (pan->target > top) == forward)
		base = pan->target;
	if (!step)
		step = 1U;
	if (forward)
		pan->target = limit - base > step ? base + step : limit;
	else
		pan->target = base > step ? base - step : 0U;
	if (base != top && base == pan->target)
		return; /* Repeats at the edge must not postpone reaching it. */
	pan->from = top;
	pan->start_us = now_us;
}

static inline uint32_t zz9k_view_pan_position(ZZ9KViewPan *pan, uint32_t top,
                                              uint32_t now_us)
{
	uint32_t elapsed = now_us - pan->start_us;
	uint32_t distance, advance;

	if (!zz9k_view_panning(pan))
		return top;
	/* Sample by elapsed time, not redraw count. A slow blit skips intermediate
	 * positions instead of queuing stale frames. 2^17 microseconds per tap. */
	if (elapsed >= (1U << 17)) {
		pan->from = pan->target;
		return pan->target;
	}
	distance = pan->target > pan->from ? pan->target - pan->from : pan->from - pan->target;
	advance = (uint32_t)(((uint64_t)distance * elapsed) >> 17);
	return pan->target > pan->from ? pan->from + advance : pan->from - advance;
}

#endif
