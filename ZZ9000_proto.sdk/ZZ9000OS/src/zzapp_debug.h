/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZZAPP_DEBUG_H
#define ZZAPP_DEBUG_H

#include "zzapp_rec.h"

/* Core 1 system pass, before START and before an app can first dispatch. */
void zzapp_debug_poll(zzapp_rec_t *rec, zzapp_kernel_t *kernel, uint64_t now);
/* Terminal STOP discards the hold so ordinary cancellation and grace apply. */
void zzapp_debug_clear(zzapp_rec_t *rec, zzapp_kernel_t *kernel, uint64_t now);

#endif
