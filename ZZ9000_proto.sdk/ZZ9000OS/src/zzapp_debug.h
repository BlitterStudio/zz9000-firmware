/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZZAPP_DEBUG_H
#define ZZAPP_DEBUG_H

#include "zzapp_rec.h"

/* Core 1 system pass, before START and before an app can first dispatch. */
void zzapp_debug_poll(zzapp_rec_t *rec, zzapp_kernel_t *kernel, uint64_t now);
/* Terminal STOP discards the hold so ordinary cancellation and grace apply. */
void zzapp_debug_clear(zzapp_rec_t *rec, zzapp_kernel_t *kernel, uint64_t now);
/* Called on core 1 after CPU reset, before any app can dispatch. */
void zzapp_debug_core1_reset(void);
zzapp_arm_frame_t *zzapp_debug_switch_frame(zzapp_kernel_t *kernel,
    zzapp_arm_frame_t *frame, zzapp_kernel_dispatch_t source, uint32_t adjust);
/* Return NULL for any prefetch abort the app debugger did not cause. */
zzapp_arm_frame_t *zzapp_debug_prefetch(zzapp_kernel_t *kernel,
    zzapp_arm_frame_t *frame);

#endif
