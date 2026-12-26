/* Playback pacing arithmetic for zzplay.
 * SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef ZZPLAY_SYNC_H
#define ZZPLAY_SYNC_H

#include <stdint.h>

typedef enum ZZPlaySyncDecision {
  ZZPLAY_SYNC_HOLD = 0,
  ZZPLAY_SYNC_PRESENT,
  ZZPLAY_SYNC_DISCARD
} ZZPlaySyncDecision;

typedef struct ZZPlaySyncPolicy {
  uint64_t hold_ahead_pts;
  uint64_t drop_late_pts;
} ZZPlaySyncPolicy;

uint32_t zzplay_frame_period_us(uint32_t frame_rate_milli);

/* Paces video that has no audio clock to follow. Each frame is due one
 * period after the previous one was due, not after it was shown, so the time
 * spent feeding, decoding and presenting does not add to the period. Zero
 * initialized before use. */
typedef struct ZZPlayFramePacer {
  uint64_t due_us;
} ZZPlayFramePacer;

/* Returns how long to wait before showing the next frame. A frame at most
 * this late catches up; after a longer gap (a pause, a stalled disk) pacing
 * starts again from now. */
#define ZZPLAY_PACER_MAX_LAG_US 100000U
uint32_t zzplay_pacer_wait_us(ZZPlayFramePacer *pacer, uint64_t now_us,
                              uint32_t frame_period_us);
/* The frame was shown: the one after it is due a period later. A frame the
 * card refused as busy is waited for again without this. */
void zzplay_pacer_shown(ZZPlayFramePacer *pacer, uint32_t frame_period_us);
uint64_t zzplay_frame_period_pts(uint32_t frame_rate_num,
                                 uint32_t frame_rate_den);
void zzplay_sync_policy_init(ZZPlaySyncPolicy *policy,
                             uint32_t frame_rate_num,
                             uint32_t frame_rate_den);
ZZPlaySyncDecision zzplay_sync_decide(
    const ZZPlaySyncPolicy *policy,
    uint64_t video_pts,
    uint64_t master_pts,
    int64_t *drift_pts);
ZZPlaySyncDecision zzplay_sync_resolve_audio_starvation(
    ZZPlaySyncDecision decision,
    uint64_t queued_audio_frames,
    uint64_t low_water_frames);
int zzplay_sync_audio_may_start(uint64_t video_pts,
                                uint64_t audio_origin_pts,
                                uint64_t allowed_lead_pts);

/* Video is more than 500 ms behind the audio master. Small lags stay on
 * the ordinary late-frame discard path; this one asks the card to drop
 * compressed video through the next keyframe. */
int zzplay_sync_needs_keyframe_skip(int64_t drift_pts);

/* Discarding a late frame that is already decoded only saves showing it.
 * When decoding alone barely keeps pace, video stays 40-500 ms behind and
 * every frame would be discarded: the picture froze. After
 * ZZPLAY_SYNC_MAX_DISCARD_RUN discards in a row the next late frame is
 * shown, unless it is past the keyframe skip and the stream can skip (that
 * discard lets the card stop decoding, which is how video catches up).
 * discard_run counts the discards since the last frame shown. */
#define ZZPLAY_SYNC_MAX_DISCARD_RUN 2U
ZZPlaySyncDecision zzplay_sync_limit_discard_run(
    ZZPlaySyncDecision decision,
    uint32_t discard_run,
    int64_t drift_pts,
    int keyframe_skip_available);
#endif /* ZZPLAY_SYNC_H */
