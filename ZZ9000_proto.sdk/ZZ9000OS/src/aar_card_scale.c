/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The card-drawn scaled present's pixel work, in its own object so that it
 * builds as ARM at -O2 like the other pixel paths (zzapp_services.o, which
 * calls it, is a Thumb-2 -Os control-path object) and so that its code
 * placement does not move with unrelated changes around it.
 */
#include "aar_card_scale.h"

/* One destination row: a scale target is at most 4096 pixels of at most 4
 * bytes (scale_target_take). Used only inside an AAR API body, which holds
 * the API lock and is not preempted, so one buffer serves every app. */
static uint8_t scale_line[4096U * 4U] __attribute__((aligned(64)));

void aar_card_scale_frame(const uint8_t *src, uint32_t src_pitch,
			  uint32_t sw, uint32_t sh, uint8_t *dst,
			  uint32_t dst_pitch, uint32_t dw, uint32_t dh,
			  uint32_t bpp)
{
	aar_card_scale(src, src_pitch, sw, sh, dst, dst_pitch, dw, dh, bpp,
		       scale_line);
}
