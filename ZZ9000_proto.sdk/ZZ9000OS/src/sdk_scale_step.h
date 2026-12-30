/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef SDK_SCALE_STEP_H
#define SDK_SCALE_STEP_H

#include <stdint.h>

/* floor(out_pos * num / den) for consecutive output coordinates. Start
 * at the clip offset, not at a new origin for each band. */
struct coord_step {
	uint32_t pos;
	uint32_t rem;
	uint32_t step;
	uint32_t frac;
	uint32_t wrap; /* den - frac: rem at or above this carries */
};

static inline struct coord_step coord_step_at(uint32_t out_pos, uint64_t num,
                                             uint32_t den)
{
	struct coord_step s;

	s.step = (uint32_t)(num / den);
	s.frac = (uint32_t)(num % den);
	s.wrap = den - s.frac;
	s.pos = out_pos * s.step;
	s.rem = 0U;
	if (out_pos && s.frac) {
		/* Only multiply the remainder: the fixed-point numerator may
		 * already exceed 32 bits for a wide source. */
		uint64_t scaled = (uint64_t)out_pos * s.frac;
		uint32_t carry = (uint32_t)(scaled / den);

		s.pos += carry;
		s.rem = (uint32_t)scaled - carry * den;
	}
	return s;
}

/* Bilinear positions count 1/256 pixels, with both endpoints included. */
static inline struct coord_step bilinear_step_at(uint32_t out_pos,
                                                uint32_t in_size,
                                                uint32_t out_size)
{
	if (out_size <= 1U)
		return coord_step_at(0U, 0U, 1U);
	return coord_step_at(out_pos, (uint64_t)(in_size - 1U) * 256U,
	                     out_size - 1U);
}

static inline void coord_step_next(struct coord_step *s)
{
	s->pos += s->step;
	if (s->rem >= s->wrap) {
		s->rem -= s->wrap;
		s->pos++;
	} else {
		s->rem += s->frac;
	}
}

#endif
