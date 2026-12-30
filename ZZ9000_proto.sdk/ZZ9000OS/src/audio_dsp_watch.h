/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AUDIO_DSP_WATCH_H
#define AUDIO_DSP_WATCH_H

/* Board reset line shared by boot and the core-0 runtime watch. */
void audio_dsp_reset_line(int asserted);

/* A host reset supersedes the runtime load. Return nonzero when the
 * current DSP cannot be kept, even if it has not been written yet. */
int audio_dsp_watch_cancel(void);
/* After boot/reset, retry a failed restore even if the core is running. */
void audio_dsp_watch_start(int retry);
/* One housekeeping step after servicing the current Zorro request. */
void audio_dsp_watch_poll(void);

#endif
