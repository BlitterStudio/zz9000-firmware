/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include "xtime_l.h"
#include "audio_dsp_watch.h"
#include "audio_scene.h"
#include "ax.h"
#include "hdmi.h"

/* Only a failed check needs confirmation. Once a restore is owed, even a
 * running core might hold defaults or a partially written scene. Keep the
 * scene claim across retries so no other writer can unmute that mix. */
static enum {
	WATCH, CONFIRM, RETRY_INIT, START_RESET, BACKOFF, RESET_LOW, PLL_WAIT,
	LOAD, REPLAY, REARM
} phase;
static XTime since;
static unsigned retry_s;
extern void bench_event(int done);

int audio_dsp_watch_cancel(void)
{
	int pending = phase != WATCH && phase != CONFIRM;

	if (phase == LOAD)
		audio_adau_load_cancel();
	if (pending && phase != RETRY_INIT)
		audio_scene_reload_release();
	/* If RESET is low, the reset handler takes over the pulse. */
	phase = WATCH;
	return pending;
}

void audio_dsp_watch_start(int retry)
{
	phase = WATCH;
	if (retry)
		phase = audio_scene_reload_claim() == 0 ? BACKOFF : RETRY_INIT;
	retry_s = 1;
	XTime_GetTime(&since);
}

static void start_reset(void)
{
	bench_event(0);
	hdmi_audio_codec_ready(0);
	audio_dsp_reset_line(1);
	XTime_GetTime(&since);
	phase = RESET_LOW;
}

static void retry_later(void)
{
	/* A failed final volume latch can leave just one channel audible.
	 * Reset also discards any incomplete safeload group. */
	audio_dsp_reset_line(1);
	if (retry_s < 32U)
		retry_s *= 2U;
	phase = BACKOFF;
	XTime_GetTime(&since);
	printf("[audio] DSP reload failed; retrying in %u s\n", retry_s);
}

void audio_dsp_watch_poll(void)
{
	XTime now;
	int result;

	if (phase == WATCH && !audio_codec_present())
		return;
	XTime_GetTime(&now);
	switch (phase) {
	case WATCH:
	case CONFIRM:
		if (phase == WATCH && now - since < COUNTS_PER_SECOND)
			return;
		/* A new commit between the probes invalidates the first sample. */
		if (!audio_scene_quiescent()) {
			phase = WATCH;
			return;
		}
		since = now;
		if (audio_adau_core_running()) {
			phase = WATCH;
			return;
		}
		if (phase == WATCH) {
			phase = CONFIRM;
			return;
		}
		if (audio_scene_reload_claim() == 0) {
			printf("[audio] DSP lost its program: reloading\n");
			phase = START_RESET;
		}
		return;
	case RETRY_INIT:
		if (audio_scene_reload_claim() != 0)
			return;
		phase = BACKOFF;
		return;
	case BACKOFF:
		if (now - since < (XTime)retry_s * COUNTS_PER_SECOND)
			return;
		/* fall through */
	case START_RESET:
		start_reset();
		return;
	case RESET_LOW:
		/* Allow for the audio board's RC filter. Time both intervals
		 * from the actual pin transition, not the top of the loop. */
		if (now - since >= (COUNTS_PER_SECOND + 999U) / 1000U) {
			audio_dsp_reset_line(0);
			XTime_GetTime(&since);
			phase = PLL_WAIT;
		}
		return;
	case PLL_WAIT:
		if (now - since >= (COUNTS_PER_SECOND + 39U) / 40U) {
			audio_adau_load_begin();
			phase = LOAD;
		}
		return;
	case LOAD:
		result = audio_adau_load_step();
		if (result < 0) {
			audio_set_codec_present(0);
			retry_later();
		} else if (result > 0) {
			audio_set_codec_present(1);
			audio_scene_reload_begin();
			phase = REPLAY;
		}
		return;
	case REPLAY:
		result = audio_scene_reload_step();
		if (result < 0)
			retry_later();
		else if (result > 0)
			phase = REARM;
		return;
	case REARM:
		if (hdmi_audio_rearm_step()) {
			audio_scene_reload_release();
			audio_dsp_watch_start(0);
			bench_event(1);
			printf("[audio] DSP reloaded\n");
		}
		return;
	}
}
