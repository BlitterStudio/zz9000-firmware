/*
 * Additive video-first media session layered over sdk_video_stream.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SDK_MEDIA_SESSION_H
#define SDK_MEDIA_SESSION_H

#include <stdint.h>

#include "sdk_mailbox.h"
#include "sdk_media_output.h"

struct SDKMediaSessionBegin {
	uint32_t video_codec;
	uint32_t container;
	uint32_t width;
	uint32_t height;
	uint32_t output_format;
	uint32_t audio_codec;
	uint32_t pcm_ring_handle;
	uint32_t pcm_ring_capacity;
	uint32_t pcm_low_water_bytes;
	uint32_t pcm_high_water_bytes;
	uint32_t flags;
	uint8_t *pcm_ring;
};

struct SDKMediaSessionWrite {
	uint32_t session;
	const uint8_t *src;
	uint32_t src_length;
	uint32_t flags;
};

struct SDKMediaSessionMainResult {
	uint32_t session;
	uint32_t state;
	uint32_t width;
	uint32_t height;
	uint32_t frame_rate_num;
	uint32_t frame_rate_den;
	uint32_t frame_number;
	uint64_t video_pts;
	uint32_t bytes_accepted;
	uint32_t bytes_written;
	uint32_t flags;
};

struct SDKMediaSessionStatusResult {
	uint32_t session;
	uint32_t state;
	uint32_t page;
	uint32_t flags;
	uint64_t value[4];
};

struct SDKMediaSessionAudioResult {
	uint32_t session;
	uint32_t state;
	uint32_t sample_rate;
	uint32_t channels;
	uint32_t sample_format;
	uint64_t pcm_produced;
	uint64_t pcm_acknowledged;
	uint64_t audio_pts;
	uint32_t flags;
};

/* A validated OUTPUT_CONFIG with the buffers resolved to card addresses. */
struct SDKMediaOutputBinding {
	struct SDKMediaOutputConfig config;
	uint32_t buffer_addr;   /* ARM address of the picture buffer */
	uint32_t buffer_length;
	uint32_t palette_addr;  /* ARM address of the host palette, else 0 */
};

struct SDKMediaAudioSource {
	uint8_t *ring;
	uint32_t capacity;
	uint64_t produced_bytes;
	uint64_t staged_bytes;
	uint32_t sample_rate;
	uint32_t channels;
	uint32_t sample_format;
	uint8_t done;
};

void sdk_media_session_init(void);
int sdk_media_session_core1(uint32_t session);
int sdk_media_session_close_known(uint32_t session);
void sdk_media_session_poison_core1(void);
void sdk_media_session_present_queued(uint32_t session);
void sdk_media_session_close_retired(uint32_t session);

/* The coded size of the active session's video. Returns 0 when `session` is
 * not the active session. */
int sdk_media_session_coded_size(uint32_t session, uint32_t *width,
	                             uint32_t *height);
/* The reply of a SUBPICTURE command: the session's current state with
 * `extra_flags` added. It leaves the one-shot timeline flags alone. */
void sdk_media_session_subpicture_reply(
	uint32_t extra_flags, struct SDKMediaSessionMainResult *result);

/* Nonzero for the audio codecs a media session decodes into a client PCM
 * ring; their begin request must name one. */
int sdk_media_session_audio_uses_ring(uint32_t codec);

uint16_t sdk_media_session_begin(
	const struct SDKMediaSessionBegin *begin,
	struct SDKMediaSessionMainResult *result);
uint16_t sdk_media_session_begin_owned(
	const struct SDKMediaSessionBegin *begin, uint16_t owner_id,
	struct SDKMediaSessionMainResult *result);
int sdk_media_session_release_client(uint16_t owner_id, uint32_t *close_session);
/* Nonzero when session is the active media session and owner_id opened it. */
int sdk_media_session_owned_by(uint32_t session, uint16_t owner_id);
uint16_t sdk_media_session_write(
	const struct SDKMediaSessionWrite *write,
	struct SDKMediaSessionMainResult *result);
uint16_t sdk_media_session_decode(
	uint32_t session, uint32_t flags,
	struct SDKMediaSessionMainResult *result);
uint16_t sdk_media_session_present(
	uint32_t session, uint32_t flags,
	struct SDKMediaSessionMainResult *result);
uint16_t sdk_media_session_discard(
	uint32_t session, uint32_t flags,
	struct SDKMediaSessionMainResult *result);
uint16_t sdk_media_session_status(
	uint32_t session, uint32_t page, uint32_t flags,
	struct SDKMediaSessionStatusResult *result);
uint16_t sdk_media_session_audio_read(
	uint32_t session, uint64_t acknowledged, uint32_t flags,
	struct SDKMediaSessionAudioResult *result);
uint16_t sdk_media_session_audio_bind(
	uint32_t session, uint32_t flags,
	struct SDKMediaSessionAudioResult *result);
uint16_t sdk_media_session_audio_unbind(
	uint32_t session, uint32_t flags,
	struct SDKMediaSessionAudioResult *result);
int sdk_media_session_audio_source(
	uint32_t session, struct SDKMediaAudioSource *source);
int sdk_media_session_audio_stage(uint32_t session, uint32_t bytes);
int sdk_media_session_audio_retire(uint32_t session, uint32_t bytes);
void sdk_media_session_audio_underrun(uint32_t session);
uint16_t sdk_media_session_close(
	uint32_t session, uint32_t flags,
	struct SDKMediaSessionMainResult *result);

/* Shared-buffer output (SDK_VIDEO_OUTPUT_SHARED_BUFFER). Returns 1 when the
 * active session outputs to a shared buffer, 0 when it uses the overlay and
 * -1 when `session` is not the active session. */
int sdk_media_session_output_shared(uint32_t session);
/* Binds or rebinds the output. BUSY while a picture is being written. After
 * a rebind the next picture goes to slot 0 and no picture is complete. */
uint16_t sdk_media_session_output_config(
	uint32_t session, const struct SDKMediaOutputBinding *binding,
	struct SDKMediaSessionMainResult *result);
/* Core 0, from the retirement of a conversion task. `session` 0 means the
 * active session. */
void sdk_media_session_output_retired(uint32_t session, int ok,
	                                  uint32_t elapsed_us);
/* Core-1 task body of TASKQ_OP_MEDIA_OUTPUT: converts the held picture of
 * job->session into its slot and flushes the slot to DDR. */
uint16_t sdk_media_session_run_output(const struct SDKMediaOutputJob *job,
	                                  uint32_t *elapsed_us);

#endif /* SDK_MEDIA_SESSION_H */
