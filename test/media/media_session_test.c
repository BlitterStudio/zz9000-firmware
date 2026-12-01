/*
 * Video-only MEDIA_SESSION lifecycle and exact firmware ABI mirror.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "card_pool.h"
#include "overlay_path.h"
#include "sdk_media_layer.h"
#include "sdk_media_profile.h"
#include "sdk_mailbox.h"
#include "sdk_media_session.h"
#include "sdk_video_stream.h"

/* Platform seams of the card pool, which holds the layer's memory. */
int smp_cpu_id(void) { return 0; }
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t saved) { (void)saved; }
void smp_raw_spin_lock(volatile uint32_t *w) { *w = 1U; }
void smp_raw_spin_unlock(volatile uint32_t *w) { *w = 0U; }
int smp_raw_spin_try_lock(volatile uint32_t *w)
{
	if (*w != 0U)
		return 0;
	*w = 1U;
	return 1;
}

#define LAYER_POOL_BASE 0x30000000U
#define LAYER_POOL_SIZE 0x00400000U

static uint32_t mock_session = 7U;
static uint32_t mock_frame_number;
static uint32_t begin_calls;
static uint32_t write_calls;
static uint32_t decode_calls;
static uint32_t close_calls;
static uint32_t present_calls;
static uint32_t overlay_close_calls;
static uint16_t mock_write_status;
static uint32_t mock_bytes_accepted;
static uint8_t mock_video_active;
static int mock_present_accepted;
static uint8_t mock_media_enabled;
static uint8_t mock_decoder_ready;
static uint8_t mock_audio_done;
static uint32_t mock_display_fields;
static uint64_t mock_pcm_produced;
static uint64_t mock_pcm_acknowledged;
static uint8_t pcm_ring[32768];
static uint64_t mock_raw_pts = SDK_VIDEO_MEDIA_NO_PTS;
static uint32_t mock_write_media_flags;

static void fill_video_result(struct SDKVideoStreamResult *result,
                              uint32_t state, uint32_t flags)
{
	memset(result, 0, sizeof(*result));
	result->session = mock_session;
	result->state = state;
	result->width = 320U;
	result->height = 240U;
	result->frame_rate_milli = 25000U;
	result->frame_number = mock_frame_number;
	result->bytes_accepted = mock_bytes_accepted;
	result->flags = flags;
	result->media_pts = SDK_VIDEO_MEDIA_NO_PTS;
	result->raw_pts = SDK_VIDEO_MEDIA_NO_PTS;
	result->display_fields = mock_display_fields;
}

uint16_t sdk_video_stream_begin(const struct SDKVideoStreamBegin *begin,
	                            struct SDKVideoStreamResult *result)
{
	(void)begin;
	if (mock_video_active)
		return SDK_STATUS_NO_MEMORY;
	begin_calls++;
	mock_media_enabled =
		begin->audio_codec == SDK_VIDEO_MEDIA_AUDIO_MP2;
	mock_video_active = 1U;
	mock_frame_number = 0U;
	mock_bytes_accepted = 0U;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_NEED_INPUT,
	                  SDK_VIDEO_SESSION_RESULT_NEED_INPUT);
	return SDK_STATUS_OK;
}

uint16_t sdk_video_stream_write(const struct SDKVideoStreamWrite *write,
	                            struct SDKVideoStreamResult *result)
{
	write_calls++;
	if (mock_write_status != SDK_STATUS_OK)
		return mock_write_status;
	mock_decoder_ready = 1U;
	mock_bytes_accepted += write->src_length;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_READY,
	                  SDK_VIDEO_SESSION_RESULT_HEADER_READY);
	result->media_flags = mock_write_media_flags;
	return SDK_STATUS_OK;
}

uint16_t sdk_video_stream_decode(const struct SDKVideoStreamDecode *decode,
	                             struct SDKVideoStreamResult *result)
{
	(void)decode;
	decode_calls++;
	mock_decoder_ready = 1U;
	mock_frame_number++;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_FRAME_READY,
	                  SDK_VIDEO_SESSION_RESULT_HEADER_READY |
	                  SDK_VIDEO_SESSION_RESULT_FRAME_READY);
	result->raw_pts = mock_raw_pts;
	return SDK_STATUS_OK;
}

uint16_t sdk_video_stream_close(uint32_t session,
	                            struct SDKVideoStreamResult *result)
{
	if (session != mock_session)
		return SDK_STATUS_BAD_HANDLE;
	close_calls++;
	mock_video_active = 0U;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_DONE,
	                  SDK_VIDEO_SESSION_RESULT_DONE);
	return SDK_STATUS_OK;
}

int sdk_video_stream_session_live(uint32_t session)
{
	return mock_video_active && session == mock_session;
}

int sdk_video_stream_get_media_info(
	uint32_t session, struct SDKVideoMediaInfo *info)
{
	if (!mock_video_active || session != mock_session ||
	    !mock_media_enabled || !mock_decoder_ready || !info)
		return 0;
	memset(info, 0, sizeof(*info));
	info->sample_rate = 44100U;
	info->channels = 2U;
	info->sample_format = SDK_VIDEO_MEDIA_SAMPLE_S16BE;
	info->pcm_produced = mock_pcm_produced;
	info->pcm_acknowledged = mock_pcm_acknowledged;
	info->audio_pts = mock_pcm_acknowledged < mock_pcm_produced
		? 54000U + mock_pcm_acknowledged / 4U * 90000U / 44100U
		: 54000U + mock_pcm_produced / 4U * 90000U / 44100U;
	info->current_audio_pts = 54000U;
	info->first_audio_pts = 54000U;
	info->pts_origin = 48600U;
	info->raw_pts = 54000U;
	info->audio_frames = (uint32_t)(mock_pcm_produced / 4608U);
	if (mock_pcm_produced != mock_pcm_acknowledged)
		info->flags |= SDK_VIDEO_MEDIA_FLAG_AUDIO_READY;
	if (mock_audio_done)
		info->flags |= SDK_VIDEO_MEDIA_FLAG_AUDIO_DONE;
	return 1;
}

int sdk_video_stream_ack_media(uint32_t session, uint64_t acknowledged)
{
	if (!mock_video_active || session != mock_session ||
	    !mock_media_enabled)
		return 0;
	if (!mock_decoder_ready)
		return acknowledged == 0U;
	if (acknowledged < mock_pcm_acknowledged ||
	    acknowledged > mock_pcm_produced ||
	    (acknowledged & 3U) != 0U)
		return 0;
	mock_pcm_acknowledged = acknowledged;
	return 1;
}

int overlay_video_frame_ready(uint32_t session)
{
	if (session == mock_session)
		present_calls++;
	return mock_present_accepted;
}

void overlay_video_session_closed(uint32_t session)
{
	if (session == mock_session)
		overlay_close_calls++;
}

/* The shared-buffer paths are covered by media_shared_output_test.c; the
 * overlay lifecycle here never reaches them. */
int sdk_mailbox_enqueue_internal(uint32_t opcode, const void *params,
	                             uint32_t params_len)
{
	(void)opcode;
	(void)params;
	(void)params_len;
	return 0;
}

int sdk_video_stream_get_direct_frame(uint32_t session,
	                                  struct SDKVideoDecodedFrame *frame)
{
	(void)session;
	(void)frame;
	return 0;
}

static struct overlay_path_info mock_path;
static uint32_t mock_path_query_session;

void overlay_path_snapshot(uint32_t session, struct overlay_path_info *out)
{
	mock_path_query_session = session;
	*out = mock_path;
	out->owns_session =
		(session != 0U && session == mock_session) ? 1U : 0U;
}

static void reset_mocks(void)
{
	begin_calls = 0U;
	write_calls = 0U;
	decode_calls = 0U;
	close_calls = 0U;
	present_calls = 0U;
	overlay_close_calls = 0U;
	memset(&mock_path, 0, sizeof(mock_path));
	mock_path_query_session = 0U;
	mock_write_status = SDK_STATUS_OK;
	mock_bytes_accepted = 0U;
	mock_frame_number = 0U;
	mock_video_active = 0U;
	mock_present_accepted = 1;
	mock_media_enabled = 0U;
	mock_decoder_ready = 0U;
	mock_audio_done = 0U;
	mock_display_fields = 2U;
	mock_pcm_produced = 0U;
	mock_pcm_acknowledged = 0U;
	mock_raw_pts = SDK_VIDEO_MEDIA_NO_PTS;
	mock_write_media_flags = 0U;
}

static int test_exact_abi_mirror(void)
{
	if (SDK_CAP_MEDIA_SESSION != (1U << 22)) return 1;
	if (SDK_OP_MEDIA_SESSION_BEGIN != 0x0b04U) return 2;
	if (SDK_OP_MEDIA_SESSION_WRITE != 0x0b05U) return 3;
	if (SDK_OP_MEDIA_SESSION_DECODE != 0x0b06U) return 4;
	if (SDK_OP_MEDIA_SESSION_AUDIO_READ != 0x0b07U) return 5;
	if (SDK_OP_MEDIA_SESSION_PRESENT != 0x0b08U) return 6;
	if (SDK_OP_MEDIA_SESSION_DISCARD != 0x0b09U) return 7;
	if (SDK_OP_MEDIA_SESSION_STATUS != 0x0b0aU) return 8;
	if (SDK_OP_MEDIA_SESSION_AUDIO_BIND != 0x0b0bU) return 9;
	if (SDK_OP_MEDIA_SESSION_AUDIO_UNBIND != 0x0b0cU) return 10;
	if (SDK_OP_MEDIA_SESSION_CLOSE != 0x0b0dU) return 11;
	if (sizeof(struct SDKMediaSessionBeginPayload) != 48U) return 12;
	if (sizeof(struct SDKMediaSessionWritePayload) != 48U) return 13;
	if (sizeof(struct SDKMediaSessionCommandPayload) != 48U) return 14;
	if (sizeof(struct SDKMediaSessionStatusPayload) != 48U) return 15;
	if (sizeof(struct SDKMediaSessionMainResultPayload) != 48U) return 16;
	if (sizeof(struct SDKMediaSessionAudioResultPayload) != 48U) return 17;
	if (sizeof(struct SDKMediaSessionStatusResultPayload) != 48U) return 18;
	if (SDK_MEDIA_NO_PTS != UINT64_MAX) return 19;
	if (SDK_MEDIA_AUDIO_BIND_PAUSE != (1U << 0)) return 20;
	if (SDK_MEDIA_SESSION_RESULT_AUDIO_BOUND != (1U << 11)) return 21;
	if (SDK_MEDIA_SESSION_RESULT_AUDIO_PLAYING != (1U << 12)) return 22;
	if (SDK_MEDIA_SESSION_RESULT_AUDIO_DRAINED != (1U << 13)) return 23;
	if (SDK_MEDIA_SESSION_RESULT_AUDIO_UNDERRUN != (1U << 14)) return 24;
	if (SDK_MEDIA_STATUS_AUDIO_OUTPUT != 3U) return 25;
	if (SDK_MEDIA_STATUS_PRESENTATION != 4U) return 26;
	if (SDK_MEDIA_STATUS_PROFILE != 5U) return 33;
	if (SDK_MEDIA_PRESENT_CONFIGURED != (1U << 0)) return 27;
	if (SDK_MEDIA_PRESENT_ACTIVE != (1U << 1)) return 28;
	if (SDK_MEDIA_PRESENT_NATIVE != (1U << 2)) return 29;
	if (SDK_MEDIA_PRESENT_OWNED != (1U << 3)) return 30;
	if (SDK_MEDIA_PACK_PAIR(320U, 240U) != ((320ULL << 16) | 240ULL))
		return 31;
	/* negative coordinates must survive as sign-extendable 16-bit halves */
	if (SDK_MEDIA_PACK_PAIR(-8, -1) != ((0xfff8ULL << 16) | 0xffffULL))
		return 32;
	return 0;
}

static void fill_begin(struct SDKMediaSessionBegin *begin)
{
	memset(begin, 0, sizeof(*begin));
	begin->video_codec = SDK_VIDEO_CODEC_MPEG1;
	begin->container = SDK_VIDEO_CONTAINER_MPEG_PS;
	begin->width = 320U;
	begin->height = 240U;
	begin->output_format = SDK_VIDEO_OUTPUT_DIRECT_OVERLAY;
	begin->audio_codec = SDK_MEDIA_AUDIO_NONE;
}

static int test_video_lifecycle(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionWrite write;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionStatusResult status;
	uint8_t bytes[64];
	uint16_t rc;

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	rc = sdk_media_session_begin(&begin, &result);
	if (rc != SDK_STATUS_OK || result.session != mock_session ||
	    result.state != SDK_MEDIA_SESSION_STATE_NEED_INPUT ||
	    begin_calls != 1U)
		return 1;
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_NO_MEMORY ||
	    begin_calls != 1U)
		return 2;

	memset(&write, 0, sizeof(write));
	write.session = mock_session;
	write.src = bytes;
	write.src_length = sizeof(bytes);
	if (sdk_media_session_write(&write, &result) != SDK_STATUS_OK ||
	    result.bytes_accepted != sizeof(bytes))
		return 3;
	if (sdk_media_session_decode(mock_session, 0U, &result) != SDK_STATUS_OK ||
	    result.state != SDK_MEDIA_SESSION_STATE_FRAME_HELD ||
	    result.video_pts != 0U ||
	    (result.flags & SDK_MEDIA_SESSION_RESULT_DERIVED_TIME) == 0U)
		return 4;
	if (sdk_media_session_decode(mock_session, 0U, &result) !=
	        SDK_STATUS_BUSY ||
	    decode_calls != 1U)
		return 5;
	if (sdk_media_session_present(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    present_calls != 1U ||
	    (result.flags & SDK_MEDIA_SESSION_RESULT_PRESENTED) == 0U ||
	    (result.flags & SDK_MEDIA_SESSION_RESULT_FRAME_HELD) == 0U)
		return 6;
	/* PRESENT is accepted, but the decoder frame remains owned until the
	 * compositor task is ordered ahead of subsequent decode/close. */
	if (sdk_media_session_decode(mock_session, 0U, &result) !=
	        SDK_STATUS_BUSY ||
	    sdk_media_session_close(mock_session, 0U, &result) !=
	        SDK_STATUS_BUSY ||
	    decode_calls != 1U || close_calls != 0U)
		return 7;
	sdk_media_session_present_queued(mock_session);

	if (sdk_media_session_decode(mock_session, 0U, &result) != SDK_STATUS_OK ||
	    result.video_pts != 3600U)
		return 8;
	if (sdk_media_session_discard(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    present_calls != 1U ||
	    (result.flags & SDK_MEDIA_SESSION_RESULT_DISCARDED) == 0U)
		return 9;
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_TIMING,
	                             0U, &status) != SDK_STATUS_OK ||
	    status.value[0] != 0U || status.value[1] != 3600U ||
	    status.value[2] != SDK_MEDIA_NO_PTS ||
	    status.value[3] != SDK_MEDIA_NO_PTS)
		return 10;
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_COUNTERS,
	                             0U, &status) != SDK_STATUS_OK ||
	    status.value[0] != sizeof(bytes) || status.value[1] != 2U ||
	    status.value[2] != 1U || status.value[3] != 1U)
		return 11;
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_AUDIO,
	                             0U, &status) != SDK_STATUS_OK ||
	    status.value[0] != 0U || status.value[1] != 0U)
		return 12;

	if (sdk_media_session_close(mock_session, 0U, &result) != SDK_STATUS_OK ||
	    close_calls != 1U || overlay_close_calls != 0U)
		return 13;
	sdk_media_session_close_retired(mock_session);
	if (overlay_close_calls != 1U)
		return 14;
	if (sdk_media_session_close(mock_session, 0U, &result) != SDK_STATUS_OK ||
	    close_calls != 1U)
		return 15;
	sdk_media_session_close_retired(mock_session);
	if (overlay_close_calls != 1U)
		return 16;
	if (sdk_media_session_close(mock_session + 1U, 0U, &result) !=
	    SDK_STATUS_BAD_HANDLE)
		return 17;
	return 0;
}

/* Repeat-first-field (3:2 pulldown) frames occupy display_fields/2
 * frame durations, so the derived video PTS must advance by the PREVIOUS
 * frame's field count, not by one frame flat. The mock stream runs at
 * 25000 milli: one frame is 90000/25 = 3600 ticks, so a 3-field frame
 * holds the screen for 5400 ticks. */
static int test_repeat_first_field_duration(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionWrite write;
	struct SDKMediaSessionMainResult result;
	uint8_t bytes[64];
	uint16_t rc;

	reset_mocks();
	mock_display_fields = 3U;
	sdk_media_session_init();
	fill_begin(&begin);
	rc = sdk_media_session_begin(&begin, &result);
	if (rc != SDK_STATUS_OK)
		return 1;

	memset(&write, 0, sizeof(write));
	write.session = mock_session;
	write.src = bytes;
	write.src_length = sizeof(bytes);
	if (sdk_media_session_write(&write, &result) != SDK_STATUS_OK)
		return 2;

	/* Frame 0: 3 fields (repeat first field), derived PTS 0. */
	if (sdk_media_session_decode(mock_session, 0U, &result) != SDK_STATUS_OK ||
	    result.state != SDK_MEDIA_SESSION_STATE_FRAME_HELD ||
	    result.video_pts != 0U)
		return 3;
	sdk_media_session_present(mock_session, 0U, &result);
	sdk_media_session_present_queued(mock_session);

	/* Frame 1: PTS = 0 + 3/2 frame durations = 5400, not 3600. */
	if (sdk_media_session_decode(mock_session, 0U, &result) != SDK_STATUS_OK ||
	    result.video_pts != 5400U)
		return 4;

	sdk_media_session_present(mock_session, 0U, &result);
	sdk_media_session_present_queued(mock_session);

	/* A following 2-field frame is timed by the 3 fields of the frame
	 * before it: 5400 + 5400 = 10800 (the frame's own 2 fields time the
	 * frame after it). */
	mock_display_fields = 2U;
	if (sdk_media_session_decode(mock_session, 0U, &result) != SDK_STATUS_OK)
		return 5;
	if (result.video_pts != 10800U)
		return 6;
	return 0;
}

static int test_errors_and_reclaim(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionWrite write;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionStatusResult status;
	uint8_t byte = 0U;

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	begin.audio_codec = 6U;	/* no such codec */
	begin.pcm_ring_handle = 0x40000001U;
	begin.pcm_ring_capacity = 32768U;
	begin.pcm_low_water_bytes = 4096U;
	begin.pcm_high_water_bytes = 24576U;
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_UNSUPPORTED ||
	    begin_calls != 0U)
		return 1;
	fill_begin(&begin);
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK)
		return 2;
	if (sdk_media_session_status(mock_session,
	                             SDK_MEDIA_STATUS_SUBPICTURE + 1U,
	                             0U, &status) != SDK_STATUS_BAD_REQUEST ||
	    sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_TIMING,
	                             1U, &status) != SDK_STATUS_BAD_REQUEST)
		return 3;
	if (sdk_media_session_present(mock_session, 0U, &result) !=
	        SDK_STATUS_BAD_REQUEST ||
	    sdk_media_session_discard(mock_session, 0U, &result) !=
	        SDK_STATUS_BAD_REQUEST)
		return 4;

	/* A temporarily unavailable overlay must not release decoder-owned
	 * planes; the client can discard the still-held frame or retry present. */
	if (sdk_media_session_decode(mock_session, 0U, &result) != SDK_STATUS_OK)
		return 5;
	mock_present_accepted = 0;
	if (sdk_media_session_present(mock_session, 0U, &result) !=
	        SDK_STATUS_BUSY ||
	    sdk_media_session_discard(mock_session, 0U, &result) !=
	        SDK_STATUS_OK)
		return 6;
	mock_present_accepted = 1;

	memset(&write, 0, sizeof(write));
	write.session = mock_session;
	write.src = &byte;
	write.src_length = 1U;
	mock_write_status = SDK_STATUS_IO_ERROR;
	if (sdk_media_session_write(&write, &result) != SDK_STATUS_IO_ERROR)
		return 7;
	if (sdk_media_session_close(mock_session, 0U, &result) != SDK_STATUS_OK)
		return 8;

	fill_begin(&begin);
	mock_write_status = SDK_STATUS_OK;
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK)
		return 9;
	sdk_media_session_poison_core1();
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_TIMING,
	                             0U, &status) != SDK_STATUS_OK ||
	    status.state != SDK_MEDIA_SESSION_STATE_ERROR)
		return 10;
	if (sdk_media_session_write(&write, &result) != SDK_STATUS_IO_ERROR ||
	    write_calls != 1U)
		return 11;
	if (sdk_media_session_decode(mock_session, 0U, &result) !=
	        SDK_STATUS_IO_ERROR ||
	    decode_calls != 1U)
		return 12;
	if (sdk_media_session_close(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    close_calls != 2U)
		return 13;
	sdk_media_session_close_retired(mock_session);
	if (overlay_close_calls != 1U)
		return 14;
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK ||
	    begin_calls != 3U)
		return 15;
	return 0;
}

/* Presentation-path honesty: the overlay chooses native scanout versus
 * the shadow compositor internally, so page 4 is the player's only truthful
 * source. Geometry travels as raw 16-bit halves; classification is host-side. */
static int test_presentation_status_page(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionStatusResult status;

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;

	/* An unconfigured overlay reports no path at all rather than failing. */
	if (sdk_media_session_status(mock_session,
	                             SDK_MEDIA_STATUS_PRESENTATION, 0U,
	                             &status) != SDK_STATUS_OK)
		return 2;
	if (status.page != SDK_MEDIA_STATUS_PRESENTATION ||
	    (status.flags & SDK_MEDIA_PRESENT_CONFIGURED) != 0U ||
	    (status.flags & SDK_MEDIA_PRESENT_ACTIVE) != 0U ||
	    (status.flags & SDK_MEDIA_PRESENT_NATIVE) != 0U)
		return 3;
	if (mock_path_query_session != mock_session)
		return 4;

	/* Native 1:1: destination equals source, nothing clipped. */
	mock_path.configured = 1U;
	mock_path.active = 1U;
	mock_path.hw_active = 1U;
	mock_path.src_w = 320U;
	mock_path.src_h = 240U;
	mock_path.dst_x = 40;
	mock_path.dst_y = 20;
	mock_path.dst_w = 320;
	mock_path.dst_h = 240;
	mock_path.screen_w = 640U;
	mock_path.screen_h = 480U;
	if (sdk_media_session_status(mock_session,
	                             SDK_MEDIA_STATUS_PRESENTATION, 0U,
	                             &status) != SDK_STATUS_OK)
		return 5;
	if (status.flags != (SDK_MEDIA_PRESENT_CONFIGURED |
	                     SDK_MEDIA_PRESENT_ACTIVE |
	                     SDK_MEDIA_PRESENT_NATIVE |
	                     SDK_MEDIA_PRESENT_OWNED))
		return 6;
	if (status.value[0] != SDK_MEDIA_PACK_PAIR(320U, 240U) ||
	    status.value[1] != SDK_MEDIA_PACK_PAIR(320U, 240U) ||
	    status.value[2] != SDK_MEDIA_PACK_PAIR(40U, 20U) ||
	    status.value[3] != SDK_MEDIA_PACK_PAIR(640U, 480U))
		return 7;

	/* Native scaled and clipped off the left/top edge: negative origins
	 * must survive the packing as recoverable two's-complement halves. */
	mock_path.dst_x = -16;
	mock_path.dst_y = -9;
	mock_path.dst_w = 640;
	mock_path.dst_h = 480;
	if (sdk_media_session_status(mock_session,
	                             SDK_MEDIA_STATUS_PRESENTATION, 0U,
	                             &status) != SDK_STATUS_OK)
		return 8;
	if (status.value[1] != SDK_MEDIA_PACK_PAIR(640U, 480U) ||
	    status.value[2] != ((0xfff0ULL << 16) | 0xfff7ULL))
		return 9;

	/* Software fallback: still active, but not natively scanned. */
	mock_path.hw_active = 0U;
	if (sdk_media_session_status(mock_session,
	                             SDK_MEDIA_STATUS_PRESENTATION, 0U,
	                             &status) != SDK_STATUS_OK)
		return 10;
	if ((status.flags & SDK_MEDIA_PRESENT_NATIVE) != 0U ||
	    (status.flags & SDK_MEDIA_PRESENT_ACTIVE) == 0U)
		return 11;

	/* The page bound is the subpicture page: 8 is rejected, and a non-zero
	 * flags word remains rejected on the presentation page. */
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_SUBPICTURE + 1U,
	                             0U, &status) != SDK_STATUS_BAD_REQUEST)
		return 12;
	if (sdk_media_session_status(mock_session,
	                             SDK_MEDIA_STATUS_PRESENTATION, 1U,
	                             &status) != SDK_STATUS_BAD_REQUEST)
		return 13;
	if (sdk_media_session_status(mock_session + 1U,
	                             SDK_MEDIA_STATUS_PRESENTATION, 0U,
	                             &status) != SDK_STATUS_BAD_HANDLE)
		return 14;
	return 0;
}

void sdk_media_profile_host_set_now(uint32_t now_us);

/* Per-stage timing must accumulate per stage, survive a 32-bit timer
 * wrap, and reach the host packed as (microseconds << 32) | calls. */
static int test_profile_status_page(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionStatusResult status;
	uint32_t start;

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;

	/* sdk_media_session_init() must have zeroed the accumulators, so a
	 * second run in the same boot is not read as a continuation. */
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_PROFILE,
	                             0U, &status) != SDK_STATUS_OK)
		return 2;
	if (status.value[SDK_MEDIA_PROFILE_YUY2_PACK] != 0U)
		return 3;

	/* One 1500 us pack. */
	sdk_media_profile_host_set_now(1000U);
	start = sdk_media_profile_now_us();
	sdk_media_profile_host_set_now(2500U);
	sdk_media_profile_record(SDK_MEDIA_PROFILE_YUY2_PACK, start);

	/* A second, 500 us, so the accumulation is visible. */
	sdk_media_profile_host_set_now(3000U);
	start = sdk_media_profile_now_us();
	sdk_media_profile_host_set_now(3500U);
	sdk_media_profile_record(SDK_MEDIA_PROFILE_YUY2_PACK, start);

	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_PROFILE,
	                             0U, &status) != SDK_STATUS_OK)
		return 4;
	if ((status.value[SDK_MEDIA_PROFILE_YUY2_PACK] >> 32) != 2000U)
		return 5;
	if ((status.value[SDK_MEDIA_PROFILE_YUY2_PACK] & 0xffffffffU) != 2U)
		return 6;
	/* Stages must not bleed into one another. */
	if (status.value[SDK_MEDIA_PROFILE_VIDEO_DECODE] != 0U)
		return 7;

	/* A start straddling the 32-bit timer wrap still yields the true
	 * elapsed time, because the subtraction is unsigned. */
	sdk_media_profile_host_set_now(0xfffffe00U);
	start = sdk_media_profile_now_us();
	sdk_media_profile_host_set_now(0x00000200U);
	sdk_media_profile_record(SDK_MEDIA_PROFILE_VIDEO_DECODE, start);
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_PROFILE,
	                             0U, &status) != SDK_STATUS_OK)
		return 8;
	if ((status.value[SDK_MEDIA_PROFILE_VIDEO_DECODE] >> 32) != 1024U)
		return 9;

	/* An unmeasured build reports nothing rather than nonsense. */
	sdk_media_profile_record(SDK_MEDIA_PROFILE_PRESENT, 0U);
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_PROFILE,
	                             0U, &status) != SDK_STATUS_OK)
		return 10;
	if (status.value[SDK_MEDIA_PROFILE_PRESENT] != 0U)
		return 11;

	/* A second session must start from zero. The r1 profiling round had
	 * every run after the first accumulating on top of it, because the
	 * reset lived in init() which only runs on an Amiga reset. */
	if (sdk_media_session_close(mock_session, 0U, &result) != SDK_STATUS_OK)
		return 13;
	fill_begin(&begin);
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK)
		return 14;
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_PROFILE,
	                             0U, &status) != SDK_STATUS_OK)
		return 15;
	if (status.value[SDK_MEDIA_PROFILE_YUY2_PACK] != 0U ||
	    status.value[SDK_MEDIA_PROFILE_VIDEO_DECODE] != 0U)
		return 16;

	/* Out-of-range stages are ignored, not written past the array. */
	sdk_media_profile_record(SDK_MEDIA_PROFILE_STAGES, 1U);
	sdk_media_profile_record(99U, 1U);
	if (sdk_media_profile_read(SDK_MEDIA_PROFILE_STAGES, 0, 0) != 0)
		return 12;
	return 0;
}

static int test_mp2_audio_snapshot_and_ack(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionAudioResult audio;
	struct SDKMediaSessionStatusResult status;

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	begin.audio_codec = SDK_MEDIA_AUDIO_MP2;
	begin.pcm_ring_handle = 0x40000001U;
	begin.pcm_ring = pcm_ring;
	begin.pcm_ring_capacity = sizeof(pcm_ring);
	begin.pcm_low_water_bytes = 4608U;
	begin.pcm_high_water_bytes = 24576U;
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK ||
	    !mock_media_enabled)
		return 1;
	if (sdk_media_session_audio_read(mock_session, 0U, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    audio.sample_rate != 0U || audio.channels != 0U ||
	    audio.sample_format != 0U || audio.pcm_produced != 0U ||
	    audio.pcm_acknowledged != 0U || audio.audio_pts != SDK_MEDIA_NO_PTS)
		return 2;
	mock_pcm_produced = 9216U;
	if (sdk_media_session_decode(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    (result.flags & SDK_MEDIA_SESSION_RESULT_AUDIO_READY) == 0U)
		return 3;
	if (sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_AUDIO,
	                             0U, &status) != SDK_STATUS_OK ||
	    status.value[0] != 9216U || status.value[1] != 0U ||
	    status.value[2] != 54000U || status.value[3] != 54000U)
		return 4;
	if (sdk_media_session_audio_read(mock_session, 4U, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    audio.sample_rate != 44100U || audio.channels != 2U ||
	    audio.sample_format != SDK_VIDEO_MEDIA_SAMPLE_S16BE ||
	    audio.pcm_acknowledged != 4U ||
	    audio.audio_pts != 54002U)
		return 5;
	if (sdk_media_session_audio_read(mock_session, 2U, 0U, &audio) !=
	        SDK_STATUS_BAD_REQUEST ||
	    sdk_media_session_audio_read(mock_session, 9217U, 0U, &audio) !=
	        SDK_STATUS_BAD_REQUEST)
		return 6;
	return 0;
}

/* MPEG-2 Program Stream sessions carry LPCM or AC-3, decoded on the card
 * into the PCM ring like MP2. */
static int test_dvd_audio_codecs_begin(void)
{
	static const uint32_t codecs[2] = {
		SDK_MEDIA_AUDIO_LPCM, SDK_MEDIA_AUDIO_AC3
	};
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	unsigned i;

	for (i = 0U; i < 2U; i++) {
		reset_mocks();
		sdk_media_session_init();
		fill_begin(&begin);
		begin.video_codec = SDK_VIDEO_CODEC_MPEG2;
		begin.audio_codec = codecs[i];
		begin.pcm_ring_handle = 0x40000001U;
		begin.pcm_ring = pcm_ring;
		begin.pcm_ring_capacity = sizeof(pcm_ring);
		begin.pcm_low_water_bytes = 6144U;
		begin.pcm_high_water_bytes = 24576U;
		/* Before, both were refused here without reaching the
		 * stream layer. */
		if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK ||
		    begin_calls != 1U)
			return 1 + (int)i;
	}
	return 0;
}

static int test_mp2_direct_audio_output(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionAudioResult audio;
	struct SDKMediaSessionStatusResult status;
	struct SDKMediaAudioSource source;
	uint64_t expected_pts;

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	begin.audio_codec = SDK_MEDIA_AUDIO_MP2;
	begin.pcm_ring_handle = 0x40000001U;
	begin.pcm_ring = pcm_ring;
	begin.pcm_ring_capacity = sizeof(pcm_ring);
	begin.pcm_low_water_bytes = 4608U;
	begin.pcm_high_water_bytes = 24576U;
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	/* Format discovery is a precondition: BIND does not cross from core 0
	 * into the decoder objects owned by core 1. */
	if (sdk_media_session_audio_bind(mock_session, 0U, &audio) !=
	        SDK_STATUS_BAD_REQUEST)
		return 2;

	mock_pcm_produced = 9216U;
	if (sdk_media_session_decode(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    sdk_media_session_discard(mock_session, 0U, &result) !=
	        SDK_STATUS_OK)
		return 3;
	if (sdk_media_session_audio_bind(mock_session, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    (audio.flags & (SDK_MEDIA_SESSION_RESULT_AUDIO_BOUND |
	                    SDK_MEDIA_SESSION_RESULT_AUDIO_PLAYING)) !=
	        (SDK_MEDIA_SESSION_RESULT_AUDIO_BOUND |
	         SDK_MEDIA_SESSION_RESULT_AUDIO_PLAYING) ||
	    audio.pcm_acknowledged != 0U ||
	    audio.audio_pts != 54000U)
		return 4;
	if (sdk_media_session_audio_read(mock_session, 0U, 0U, &audio) !=
	        SDK_STATUS_BUSY ||
	    sdk_media_session_close(mock_session, 0U, &result) !=
	        SDK_STATUS_BUSY)
		return 5;

	if (!sdk_media_session_audio_source(mock_session, &source) ||
	    source.ring != pcm_ring || source.capacity != sizeof(pcm_ring) ||
	    source.produced_bytes != 9216U || source.staged_bytes != 0U ||
	    source.sample_rate != 44100U || source.channels != 2U ||
	    source.sample_format != SDK_VIDEO_MEDIA_SAMPLE_S16BE)
		return 6;
	if (sdk_media_session_audio_stage(mock_session, 2U) ||
	    !sdk_media_session_audio_stage(mock_session, 4608U) ||
	    sdk_media_session_audio_stage(mock_session, 4609U))
		return 7;
	if (!sdk_media_session_audio_source(mock_session, &source) ||
	    source.staged_bytes != 4608U)
		return 8;
	if (sdk_media_session_audio_retire(mock_session, 2U) ||
	    !sdk_media_session_audio_retire(mock_session, 2304U) ||
	    sdk_media_session_audio_retire(mock_session, 2308U))
		return 9;
	expected_pts = 54000U + (576U * UINT64_C(90000)) / 44100U;
	/* UNBIND runs inline on core 0, before a core-1 operation can publish
	 * the retired cursor back into the decoder snapshot. Rebinding must
	 * continue from retirement rather than replaying those samples. */
	if (sdk_media_session_audio_unbind(mock_session, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    audio.pcm_acknowledged != 2304U ||
	    audio.audio_pts != expected_pts ||
	    sdk_media_session_audio_bind(mock_session, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    audio.pcm_acknowledged != 2304U ||
	    !sdk_media_session_audio_source(mock_session, &source) ||
	    source.staged_bytes != 2304U ||
	    !sdk_media_session_audio_stage(mock_session, 2304U))
		return 10;
	if (sdk_media_session_audio_bind(mock_session, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    audio.pcm_acknowledged != 2304U ||
	    audio.audio_pts != expected_pts)
		return 11;
	if (sdk_media_session_status(mock_session,
	                             SDK_MEDIA_STATUS_AUDIO_OUTPUT,
	                             0U, &status) != SDK_STATUS_OK ||
	    status.value[0] != 576U || status.value[1] != 576U ||
	    status.value[2] != 1152U || status.value[3] != 0U)
		return 12;

	sdk_media_session_audio_underrun(mock_session);
	memset(&source, 0, sizeof(source));
	if (sdk_media_session_audio_bind(mock_session,
	                                 SDK_MEDIA_AUDIO_BIND_PAUSE,
	                                 &audio) != SDK_STATUS_OK ||
	    (audio.flags & SDK_MEDIA_SESSION_RESULT_AUDIO_PLAYING) != 0U ||
	    sdk_media_session_audio_source(mock_session, &source))
		return 13;
	/* A paused source is intentionally unavailable to the ISR. */
	if (sdk_media_session_audio_stage(mock_session, 4U))
		return 14;
	if (sdk_media_session_audio_bind(mock_session, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    (audio.flags & SDK_MEDIA_SESSION_RESULT_AUDIO_PLAYING) == 0U ||
	    !sdk_media_session_audio_source(mock_session, &source) ||
	    source.staged_bytes != 2304U ||
	    (audio.flags & SDK_MEDIA_SESSION_RESULT_AUDIO_UNDERRUN) == 0U)
		return 15;

	if (!sdk_media_session_audio_stage(mock_session, 6912U) ||
	    !sdk_media_session_audio_retire(mock_session, 6912U))
		return 16;
	mock_audio_done = 1U;
	/* A core-1 operation publishes AUDIO_DONE and acknowledges retirement. */
	if (sdk_media_session_decode(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    sdk_media_session_discard(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    mock_pcm_acknowledged != 9216U ||
	    sdk_media_session_audio_bind(mock_session, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    (audio.flags & SDK_MEDIA_SESSION_RESULT_AUDIO_DRAINED) == 0U)
		return 17;
	if (sdk_media_session_audio_unbind(mock_session, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    (audio.flags & SDK_MEDIA_SESSION_RESULT_AUDIO_BOUND) != 0U)
		return 18;
	if (sdk_media_session_audio_read(mock_session, 9216U, 0U, &audio) !=
	        SDK_STATUS_OK)
		return 19;
	return 0;
}

static int test_mp2_direct_audio_cursor_rollover(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionAudioResult audio;
	struct SDKMediaAudioSource source;
	const uint64_t start = UINT64_C(0xfffffffc);

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	begin.audio_codec = SDK_MEDIA_AUDIO_MP2;
	begin.pcm_ring_handle = 0x40000001U;
	begin.pcm_ring = pcm_ring;
	begin.pcm_ring_capacity = sizeof(pcm_ring);
	begin.pcm_low_water_bytes = 4608U;
	begin.pcm_high_water_bytes = 24576U;
	if (sdk_media_session_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	mock_pcm_acknowledged = start;
	mock_pcm_produced = start + 9216U;
	if (sdk_media_session_decode(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    sdk_media_session_discard(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    sdk_media_session_audio_bind(mock_session, 0U, &audio) !=
	        SDK_STATUS_OK ||
	    audio.pcm_acknowledged != start)
		return 2;
	if (!sdk_media_session_audio_source(mock_session, &source) ||
	    source.produced_bytes != start + 9216U ||
	    source.staged_bytes != start ||
	    !sdk_media_session_audio_stage(mock_session, 4608U) ||
	    !sdk_media_session_audio_retire(mock_session, 4608U) ||
	    !sdk_media_session_audio_source(mock_session, &source) ||
	    source.staged_bytes != start + 4608U)
		return 3;
	if (sdk_media_session_decode(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    sdk_media_session_discard(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    mock_pcm_acknowledged != start + 4608U)
		return 4;
	return 0;
}

/* CLIENT_RELEASE on an audio-bound session: release_client must unbind the
 * session's audio (rewinding staging) so the close it reports can actually
 * run -- before the fix, a bound session answered BUSY from close forever,
 * pinning the client's PCM ring for good. */
static int test_release_client_unbinds_audio(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionAudioResult audio;
	uint32_t close_session = 0U;

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	begin.audio_codec = SDK_MEDIA_AUDIO_MP2;
	begin.pcm_ring_handle = 0x40000001U;
	begin.pcm_ring = pcm_ring;
	begin.pcm_ring_capacity = sizeof(pcm_ring);
	begin.pcm_low_water_bytes = 4608U;
	begin.pcm_high_water_bytes = 24576U;
	if (sdk_media_session_begin_owned(&begin, 17U, &result) != SDK_STATUS_OK)
		return 1;
	mock_pcm_produced = 9216U;
	if (sdk_media_session_decode(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    sdk_media_session_discard(mock_session, 0U, &result) !=
	        SDK_STATUS_OK ||
	    sdk_media_session_audio_bind(mock_session, 0U, &audio) !=
	        SDK_STATUS_OK)
		return 2;
	/* Ownership names the opener only: a pump bound to this session is
	 * the opener's to stop, not another client's on its release. */
	if (!sdk_media_session_owned_by(mock_session, 17U) ||
	    sdk_media_session_owned_by(mock_session, 18U) ||
	    sdk_media_session_owned_by(mock_session + 1U, 17U))
		return 8;
	/* Bound sessions refuse close: the hazard CLIENT_RELEASE must clear. */
	if (sdk_media_session_close(mock_session, 0U, &result) != SDK_STATUS_BUSY)
		return 3;
	/* The owner going away: release reports the session for closing... */
	if (sdk_media_session_release_client(17U, &close_session) != 0 ||
	    close_session != mock_session)
		return 4;
	/* The release only unbinds: the owner stays recorded until the close
	 * it asked for, so the mailbox's ownership test, which runs before
	 * this call and again on every BUSY resubmit, never loses the owner
	 * of a still-open session. */
	if (!sdk_media_session_owned_by(mock_session, 17U))
		return 9;
	/* ...and the close it asked for now succeeds without any further
	 * unbind call from the mailbox. */
	if (sdk_media_session_close(close_session, 0U, &result) != SDK_STATUS_OK)
		return 5;
	sdk_media_session_close_retired(close_session);
	/* A second release pass finds nothing left of the owner. */
	if (sdk_media_session_release_client(17U, &close_session) != 1 ||
	    close_session != 0U)
		return 6;
	/* The closed session belongs to nobody. */
	if (sdk_media_session_owned_by(mock_session, 17U))
		return 7;
	return 0;
}

/* The subpicture layer's memory follows the session: status page 7 is zero
 * until a CONFIG, and the layer owner holds no pool blocks after every way a
 * session can end. */
static unsigned layer_blocks(void)
{
	unsigned i, n = 0;

	for (i = 0; i < card_pool.block_count; i++) {
		if (card_pool.blocks[i].owner == SDK_MEDIA_LAYER_OWNER)
			n++;
	}
	return n;
}

static int layer_failures;

#define LCHECK(expr) do { \
	if (!(expr)) { \
		layer_failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

/* A session with a CONFIG and one INDEX8 unit: a map cache and a unit block. */
static void layer_open_session(void)
{
	static uint8_t bitmap[8 + 1024];
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	uint32_t config[10] = { SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U, 0U, 0U,
		                    0U, 0U, 0U, 0U, 0U, 0U };
	uint32_t unit[10] = { 0U, 0U, sizeof(bitmap),
		                  SDK_MEDIA_SUBPICTURE_FORMAT_INDEX8, 0U, 1000U,
		                  (8U << 16) | 4U, (4U << 16) | 2U, 0U, 0U };

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	LCHECK(sdk_media_session_begin(&begin, &result) == SDK_STATUS_OK);
	LCHECK(sdk_media_layer_config(mock_session, config, 320U, 240U) ==
	       SDK_STATUS_OK);
	LCHECK(sdk_media_layer_unit(mock_session, unit, bitmap) == SDK_STATUS_OK);
	LCHECK(layer_blocks() == 2U);
}

static int test_subpicture_layer(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionStatusResult status;
	uint32_t config[10] = { SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U, 0U, 0U,
		                    0U, 0U, 0U, 0U, 0U, 0U };
	unsigned i;

	layer_failures = 0;
	sdk_media_session_init();

	/* Page 7 of a session that never sent CONFIG is all zero. */
	reset_mocks();
	fill_begin(&begin);
	LCHECK(sdk_media_session_begin(&begin, &result) == SDK_STATUS_OK);
	LCHECK(sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_SUBPICTURE,
	                                0U, &status) == SDK_STATUS_OK);
	LCHECK(status.page == SDK_MEDIA_STATUS_SUBPICTURE && status.flags == 0U);
	for (i = 0; i < 4U; i++)
		LCHECK(status.value[i] == 0U);
	LCHECK(sdk_media_session_close(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	sdk_media_session_close_retired(mock_session);

	/* After a CONFIG and a unit: configured, one unit received, and no raw
	 * PTS yet. The layer keeps its memory until the close is retired, then
	 * lets go of it. */
	layer_open_session();
	LCHECK(sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_SUBPICTURE,
	                                0U, &status) == SDK_STATUS_OK);
	LCHECK(status.flags == (SDK_MEDIA_SUBPICTURE_STATUS_CONFIGURED |
	                        SDK_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN) &&
	       (status.value[0] >> 32) == 1U &&
	       status.value[1] == SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES &&
	       status.value[3] != 0U);
	LCHECK(sdk_media_session_close(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK(layer_blocks() == 2U);
	sdk_media_session_close_retired(mock_session);
	LCHECK(layer_blocks() == 0U);
	/* A late or repeated retire finds nothing to do. */
	sdk_media_session_close_retired(mock_session);
	LCHECK(layer_blocks() == 0U);

	/* A new session after the CLOSE starts from a clean layer. */
	reset_mocks();
	fill_begin(&begin);
	LCHECK(sdk_media_session_begin(&begin, &result) == SDK_STATUS_OK);
	LCHECK(sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_SUBPICTURE,
	                                0U, &status) == SDK_STATUS_OK);
	LCHECK(status.flags == 0U && status.value[0] == 0U &&
	       status.value[2] == 0U && status.value[3] == 0U);
	LCHECK(sdk_media_layer_config(mock_session, config, 320U, 240U) ==
	       SDK_STATUS_OK);
	LCHECK(layer_blocks() == 1U && sdk_media_layer_state()->n_units == 0U);
	LCHECK(sdk_media_session_close(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	sdk_media_session_close_retired(mock_session);
	LCHECK(layer_blocks() == 0U);

	/* A core-1 fault after a close that was never retired: the session is
	 * no longer active, and the layer still lets go. */
	layer_open_session();
	LCHECK(sdk_media_session_close(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK(layer_blocks() == 2U);
	sdk_media_session_poison_core1();
	LCHECK(layer_blocks() == 0U);
	sdk_media_session_poison_core1();
	sdk_media_session_close_retired(mock_session);
	LCHECK(layer_blocks() == 0U);

	/* A core-1 fault with the session active. */
	layer_open_session();
	sdk_media_session_poison_core1();
	LCHECK(layer_blocks() == 0U);

	/* Mailbox re-initialisation forgets the session without a retire. */
	layer_open_session();
	sdk_media_session_init();
	LCHECK(layer_blocks() == 0U);
	sdk_media_session_init();
	LCHECK(layer_blocks() == 0U);
	return layer_failures;
}


/* ---- the layer per picture: raw PTS, resolve, commit and retire ------- */

static void put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

/* A DVD SPU of 100 bytes: a 16x4 area shown from its first sequence. */
static void make_spu(uint8_t *d)
{
	uint32_t size = 100U;
	uint32_t s = size - 48U;
	uint32_t p = s + 4U;

	memset(d, 0, size);
	put16(d, size);
	put16(d + 2, s);
	d[p++] = 0x01;
	d[p++] = 0x03;
	put16(d + p, 0x4321);
	p += 2;
	d[p++] = 0x04;
	put16(d + p, 0xFFFF);
	p += 2;
	d[p++] = 0x05;
	d[p++] = 0x00;
	d[p++] = 0x00;
	d[p++] = 0x0F;
	d[p++] = 0x00;
	d[p++] = 0x00;
	d[p++] = 0x03;
	d[p++] = 0x06;
	put16(d + p, 4);
	p += 2;
	put16(d + p, 6);
	p += 2;
	d[p++] = 0xFF;
	put16(d + s + 2, s);
}

#define ALL_ONES 0xFFFFFFFFU

/* CONFIG in the way the mailbox handler does it: the layer, then the reply
 * that mirrors the session's layer state for core 1. */
static void pic_config(uint32_t flags)
{
	struct SDKMediaSessionMainResult result;
	uint32_t config[10] = { SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U, 0U, 0U,
		                    0U, 0U, 0U, 0U, 0U, 0U };

	config[2] = flags;
	LCHECK(sdk_media_layer_config(mock_session, config, 320U, 240U) ==
	       SDK_STATUS_OK);
	sdk_media_session_subpicture_reply(0U, &result);
}

/* A DVD unit starting at `lo` (ALL_ONES for the next picture). */
static uint16_t pic_unit(uint32_t lo, uint32_t flags)
{
	static uint8_t spu[100];
	uint32_t hi = lo == ALL_ONES ? ALL_ONES : 0U;
	uint32_t unit[10] = { 0U, 0U, 100U, SDK_MEDIA_SUBPICTURE_FORMAT_DVD_SPU,
		                  0U, 0U, 0U, 0U, 0U, 0U };

	unit[4] = hi;
	unit[5] = lo;
	unit[9] = flags;
	make_spu(spu);
	return sdk_media_layer_unit(mock_session, unit, spu);
}

static void pic_highlight(uint32_t start_lo)
{
	uint32_t hl[10] = { (2U << 16) | 9U, (1U << 16) | 3U, 0x12345678U,
		                0U, 0U, ALL_ONES, ALL_ONES, 0U, 0U, 0U };

	hl[3] = start_lo == ALL_ONES ? ALL_ONES : 0U;
	hl[4] = start_lo;
	LCHECK(sdk_media_layer_highlight(mock_session, hl) == SDK_STATUS_OK);
}

/* An overlay session whose native plane is active. */
static void pic_open(void)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;

	reset_mocks();
	sdk_media_session_init();
	fill_begin(&begin);
	LCHECK(sdk_media_session_begin(&begin, &result) == SDK_STATUS_OK);
	mock_path.configured = 1U;
	mock_path.active = 1U;
	mock_path.hw_active = 1U;
}

static void pic_close(void)
{
	struct SDKMediaSessionMainResult result;

	LCHECK(sdk_media_session_close(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	sdk_media_session_close_retired(mock_session);
	LCHECK(layer_blocks() == 0U);
}

/* DECODE of a picture whose raw PTS is `pts` (all ones: none). */
static uint32_t pic_decode(uint64_t pts)
{
	struct SDKMediaSessionMainResult result;

	mock_raw_pts = pts;
	LCHECK(sdk_media_session_decode(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	return result.flags;
}

static void pic_discard(void)
{
	struct SDKMediaSessionMainResult result;

	LCHECK(sdk_media_session_discard(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
}

/* What overlay_main_poll does for one compose: commit, then (the enqueue
 * succeeding) the post-enqueue step. Returns the commit's compose bits. */
static uint32_t pic_compose(void)
{
	uint32_t bits = sdk_media_session_compose_commit(mock_session);

	sdk_media_session_present_queued(mock_session);
	return bits;
}

static const struct SDKMediaLayerSnapshot *pic_snap(void)
{
	return sdk_media_session_layer_snapshot();
}

static uint32_t page7_flags(uint64_t value[4])
{
	struct SDKMediaSessionStatusResult status;

	LCHECK(sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_SUBPICTURE,
	                                0U, &status) == SDK_STATUS_OK);
	if (value)
		memcpy(value, status.value, sizeof(status.value));
	return status.flags;
}

/* DECODE tracks the raw PTS and flags a jump from the picture's own result. */
static int test_raw_pts_and_jump(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionWrite write;
	const uint32_t jump = SDK_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP;

	layer_failures = 0;

	/* 25 fps: a picture lasts 3600 ticks. The first picture with a PTS has
	 * nothing to follow, the next follows on, and a far one does not. */
	pic_open();
	pic_config(0U);
	LCHECK((pic_decode(3600U) & jump) == 0U);
	pic_discard();
	LCHECK((pic_decode(7200U) & jump) == 0U);
	pic_discard();
	LCHECK((pic_decode(900000U) & jump) != 0U);
	pic_discard();
	/* A backward jump counts too. */
	LCHECK((pic_decode(0U) & jump) != 0U);
	pic_discard();
	/* One picture duration away from the prediction is still in step. */
	LCHECK((pic_decode(3600U) & jump) == 0U);
	pic_discard();
	LCHECK((pic_decode(10800U) & jump) == 0U);
	pic_discard();
	LCHECK((pic_decode(21600U) & jump) != 0U);
	pic_discard();
	pic_close();

	/* A picture without a PTS carries on from the one before it. */
	pic_open();
	pic_config(0U);
	LCHECK(pic_unit(ALL_ONES, 0U) == SDK_STATUS_OK);
	LCHECK((pic_decode(3600U) & jump) == 0U);
	pic_discard();
	LCHECK((pic_decode(SDK_VIDEO_MEDIA_NO_PTS) & jump) == 0U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	(void)pic_compose();
	LCHECK(pic_snap()->pts == 7200U &&
	       (pic_snap()->flags & SDK_MEDIA_LAYER_SNAP_CLOCK) != 0U);
	sdk_media_session_layer_retired(mock_session, 1);
	pic_close();

	/* A session that never sent CONFIG never sees the flag. */
	pic_open();
	LCHECK((pic_decode(3600U) & jump) == 0U);
	pic_discard();
	LCHECK((pic_decode(900000U) & jump) == 0U);
	pic_discard();
	LCHECK(page7_flags(NULL) == 0U);
	pic_close();

	/* Before the first picture with a PTS only all-ones entries are
	 * selected, and page 7 says the clock is unknown. */
	pic_open();
	pic_config(0U);
	LCHECK(pic_unit(1000U, 0U) == SDK_STATUS_OK);
	(void)pic_decode(SDK_VIDEO_MEDIA_NO_PTS);
	LCHECK((page7_flags(NULL) & SDK_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN) != 0U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK((result.flags & SDK_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) == 0U);
	(void)pic_compose();
	LCHECK((pic_snap()->flags & SDK_MEDIA_LAYER_SNAP_UNIT) == 0U);
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK(pic_unit(ALL_ONES, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) ==
	       SDK_STATUS_OK);
	(void)pic_decode(SDK_VIDEO_MEDIA_NO_PTS);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK((result.flags & SDK_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) != 0U);
	(void)pic_compose();
	LCHECK((pic_snap()->flags & SDK_MEDIA_LAYER_SNAP_UNIT) != 0U &&
	       (pic_snap()->flags & SDK_MEDIA_LAYER_SNAP_CLOCK) == 0U);
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK((page7_flags(NULL) & SDK_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN) != 0U);

	/* A picture with a PTS ends that. A WRITE that raises DISCONTINUITY and
	 * REBASED while it is held changes neither its clock nor its flags. */
	(void)pic_decode(5000U);
	LCHECK((page7_flags(NULL) & SDK_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN) == 0U);
	memset(&write, 0, sizeof(write));
	write.session = mock_session;
	mock_write_media_flags = SDK_VIDEO_MEDIA_FLAG_DISCONTINUITY |
	                         SDK_VIDEO_MEDIA_FLAG_REBASED;
	LCHECK(sdk_media_session_write(&write, &result) == SDK_STATUS_OK);
	mock_write_media_flags = 0U;
	LCHECK((result.flags & SDK_MEDIA_SESSION_RESULT_DISCONTINUITY) != 0U &&
	       (result.flags & jump) == 0U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK((result.flags & jump) == 0U);
	(void)pic_compose();
	LCHECK(pic_snap()->pts == 5000U);
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK((pic_decode(8600U) & jump) == 0U);
	pic_discard();
	pic_close();
	return layer_failures;
}

/* PRESENT resolves into a snapshot that names the selected unit, and the
 * side effects wait for the job to be queued. */
static int test_resolve_and_commit(void)
{
	struct SDKMediaSessionMainResult result;
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint64_t v[4];
	uint32_t flags;

	layer_failures = 0;
	pic_open();
	pic_config(0U);
	LCHECK(pic_unit(ALL_ONES, 0U) == SDK_STATUS_OK);
	(void)pic_decode(3600U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK((result.flags & SDK_MEDIA_SESSION_RESULT_PRESENTED) != 0U &&
	       (result.flags & SDK_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) != 0U);
	/* Resolving consumed nothing. */
	LCHECK(l->units[0].start_kind == SDK_SUBPIC_START_NEXT);
	LCHECK(sdk_media_session_compose_commit(mock_session) == 0U);
	LCHECK(l->units[0].start_kind == SDK_SUBPIC_START_NEXT);
	LCHECK(pic_snap()->flags == (SDK_MEDIA_LAYER_SNAP_VALID |
	                             SDK_MEDIA_LAYER_SNAP_UNIT |
	                             SDK_MEDIA_LAYER_SNAP_CLOCK |
	                             SDK_MEDIA_LAYER_SNAP_UNIT_START));
	LCHECK(pic_snap()->unit_serial == l->units[0].serial &&
	       pic_snap()->unit_addr == l->unit_addr[0] &&
	       pic_snap()->unit_length == 100U &&
	       pic_snap()->map_addr == l->map_addr &&
	       pic_snap()->format == SDK_SUBPIC_FORMAT_DVD_SPU &&
	       pic_snap()->state.w == 16U && pic_snap()->state.h == 4U &&
	       pic_snap()->raster_w == 320U && pic_snap()->raster_h == 240U &&
	       pic_snap()->pts == 3600U && pic_snap()->unit_start == 3600U);
	/* The snapshot is the card's own copy of the colour table. */
	LCHECK(pic_snap()->clut[15].y == 235U);
	sdk_media_session_present_queued(mock_session);
	LCHECK(l->units[0].start_kind == SDK_SUBPIC_START_TIMED &&
	       l->units[0].start == 3600U && l->pins.session == mock_session);
	LCHECK((page7_flags(v) & SDK_MEDIA_SUBPICTURE_STATUS_CONFIGURED) != 0U &&
	       (v[0] & 0xFFFFFFFFU) == 1U);
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK(l->pins.session == 0U);

	/* The same unit on the software compositor: selected, but the reply
	 * does not promise it and it does not count as shown. */
	(void)pic_decode(7200U);
	mock_path.hw_active = 0U;
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK((result.flags & SDK_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) == 0U);
	LCHECK(pic_compose() == 0U);
	LCHECK((pic_snap()->flags & SDK_MEDIA_LAYER_SNAP_UNIT) != 0U);
	sdk_media_session_layer_retired(mock_session, 1);

	/* Core 1's report reaches page 7: showing, highlight, the unit's start
	 * and the layer time. */
	LCHECK((page7_flags(v) & SDK_MEDIA_SUBPICTURE_STATUS_SHOWING) == 0U &&
	       v[1] == SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES);
	sdk_media_session_layer_shown(SDK_MEDIA_LAYER_SHOWN_UNIT |
	                              SDK_MEDIA_LAYER_SHOWN_HIGHLIGHT,
	                              0x100000005ULL, 777U);
	flags = page7_flags(v);
	LCHECK((flags & SDK_MEDIA_SUBPICTURE_STATUS_SHOWING) != 0U &&
	       (flags & SDK_MEDIA_SUBPICTURE_STATUS_HIGHLIGHT) != 0U &&
	       (flags & SDK_MEDIA_SUBPICTURE_STATUS_NOT_DRAWN) == 0U &&
	       v[1] == 0x100000005ULL && (v[2] >> 32) == 777U);
	sdk_media_session_layer_shown(SDK_MEDIA_LAYER_SHOWN_NOT_DRAWN,
	                              SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES, 0U);
	flags = page7_flags(v);
	LCHECK((flags & SDK_MEDIA_SUBPICTURE_STATUS_SHOWING) == 0U &&
	       (flags & SDK_MEDIA_SUBPICTURE_STATUS_NOT_DRAWN) != 0U &&
	       v[1] == SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES);
	pic_close();
	return layer_failures;
}

/* A block a pending copy or an in-flight snapshot names is freed after the
 * retire, whether the job succeeded or not. */
static int test_deferred_frees(void)
{
	struct SDKMediaSessionMainResult result;
	uint32_t off[10] = { SDK_MEDIA_SUBPICTURE_SOURCE_OFF, 0U, 0U, 0U,
		                 0U, 0U, 0U, 0U, 0U, 0U };
	unsigned ok;

	layer_failures = 0;
	for (ok = 0; ok < 2U; ok++) {
		pic_open();
		pic_config(0U);
		LCHECK(pic_unit(ALL_ONES, 0U) == SDK_STATUS_OK);
		(void)pic_decode(3600U);
		LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
		       SDK_STATUS_OK);
		/* Replaced between PRESENT and the commit: the old block stays. */
		LCHECK(layer_blocks() == 2U);
		LCHECK(pic_unit(ALL_ONES, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) ==
		       SDK_STATUS_OK);
		LCHECK(layer_blocks() == 3U);
		(void)pic_compose();
		LCHECK(layer_blocks() == 3U);
		sdk_media_session_layer_retired(mock_session + 1U, (int)ok);
		LCHECK(layer_blocks() == 3U);
		sdk_media_session_layer_retired(mock_session, (int)ok);
		LCHECK(layer_blocks() == 2U);
		/* A second retire finds nothing to do. */
		sdk_media_session_layer_retired(mock_session, (int)ok);
		LCHECK(layer_blocks() == 2U);
		pic_close();
	}

	/* A PRESENT released without a compose frees at once and consumes
	 * nothing. */
	pic_open();
	pic_config(SDK_MEDIA_SUBPICTURE_HOLD_LAST);
	LCHECK(pic_unit(ALL_ONES, 0U) == SDK_STATUS_OK);
	(void)pic_decode(3600U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK(pic_unit(ALL_ONES, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) ==
	       SDK_STATUS_OK);
	LCHECK(layer_blocks() == 4U);
	sdk_media_session_present_dropped(mock_session);
	LCHECK(layer_blocks() == 3U);
	LCHECK(sdk_media_layer_state()->units[0].start_kind ==
	       SDK_SUBPIC_START_NEXT);
	/* No capture was queued, so there is nothing to refresh, and no
	 * capture flag lingers for a recompose. */
	LCHECK(!sdk_media_layer_state()->held_valid);
	LCHECK(sdk_media_session_compose_commit(mock_session) == 0U);
	sdk_media_session_present_queued(mock_session);
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_BAD_REQUEST);
	/* The frame the dropped PRESENT was for is released: none is held. */
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_BAD_REQUEST);
	pic_close();

	/* A retire hook after a core-1 fault or a mailbox re-initialisation
	 * has nothing left to do. */
	pic_open();
	pic_config(0U);
	LCHECK(pic_unit(ALL_ONES, 0U) == SDK_STATUS_OK);
	(void)pic_decode(3600U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	(void)pic_compose();
	sdk_media_session_poison_core1();
	LCHECK(layer_blocks() == 0U);
	sdk_media_session_layer_retired(mock_session, 0);
	LCHECK(layer_blocks() == 0U && sdk_media_layer_state()->session == 0U);

	pic_open();
	pic_config(0U);
	LCHECK(pic_unit(ALL_ONES, 0U) == SDK_STATUS_OK);
	(void)pic_decode(3600U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	(void)pic_compose();
	sdk_media_session_init();
	LCHECK(layer_blocks() == 0U);
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK(layer_blocks() == 0U && sdk_media_layer_state()->session == 0U);

	/* CONFIG source off while a compose is in flight: the blocks it reads
	 * go when it retires. */
	pic_open();
	pic_config(0U);
	LCHECK(pic_unit(ALL_ONES, 0U) == SDK_STATUS_OK);
	(void)pic_decode(3600U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	(void)pic_compose();
	LCHECK(sdk_media_layer_config(mock_session, off, 320U, 240U) ==
	       SDK_STATUS_OK);
	LCHECK(layer_blocks() == 2U);
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK(layer_blocks() == 0U);
	pic_close();
	return layer_failures;
}

/* REFRESH on the overlay: the rules, the held source and the counters. */
static int test_refresh(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionStatusResult status;
	const struct SDKMediaLayer *l = sdk_media_layer_state();

	layer_failures = 0;

	/* Without a layer, or without HOLD_LAST, or before a capture. */
	pic_open();
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_BAD_REQUEST);
	pic_config(0U);
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_BAD_REQUEST);
	LCHECK(sdk_media_session_refresh(mock_session, 1U, &result) ==
	       SDK_STATUS_BAD_REQUEST);
	LCHECK(sdk_media_session_refresh(mock_session + 1U, 0U, &result) ==
	       SDK_STATUS_BAD_HANDLE);
	pic_config(SDK_MEDIA_SUBPICTURE_HOLD_LAST);
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_BAD_REQUEST);
	LCHECK(pic_unit(ALL_ONES, 0U) == SDK_STATUS_OK);

	/* A menu still: PRESENT captures. */
	(void)pic_decode(2000U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	/* While the PRESENT is pending a REFRESH is BUSY. */
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_BUSY);
	LCHECK(pic_compose() == SDK_MEDIA_LAYER_SNAP_CAPTURE);
	LCHECK(pic_snap()->held_addr == l->held_addr && l->held_addr != 0U &&
	       pic_snap()->held_bytes == sdk_media_layer_held_bytes(320U, 240U) &&
	       pic_snap()->held_w == 320U && pic_snap()->held_h == 240U);
	LCHECK(l->held_valid && l->held_pts == 2000U);
	LCHECK((page7_flags(NULL) & SDK_MEDIA_SUBPICTURE_STATUS_HELD_COPY) != 0U);

	/* A highlight for the next picture, then REFRESH before the capture
	 * retires. The compose reads the held copy after the capture succeeds. */
	pic_highlight(ALL_ONES);
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK((result.flags & SDK_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) != 0U &&
	       (result.flags & SDK_MEDIA_SESSION_RESULT_PRESENTED) != 0U);
	LCHECK(present_calls == 2U && decode_calls == 1U);
	sdk_media_session_layer_retired(mock_session, 1);
	/* PRESENT, DISCARD and CLOSE wait for it; so does another REFRESH. */
	(void)pic_decode(5600U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_BUSY);
	LCHECK(sdk_media_session_discard(mock_session, 0U, &result) ==
	       SDK_STATUS_BUSY);
	LCHECK(sdk_media_session_close(mock_session, 0U, &result) ==
	       SDK_STATUS_BUSY);
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_BUSY);
	LCHECK(l->highlight.pending[0].start_kind == SDK_SUBPIC_START_NEXT);
	LCHECK(pic_compose() == SDK_MEDIA_LAYER_SNAP_HELD_SOURCE);
	LCHECK((pic_snap()->flags & SDK_MEDIA_LAYER_SNAP_HIGHLIGHT) != 0U &&
	       (pic_snap()->flags & SDK_MEDIA_LAYER_SNAP_UNIT) != 0U &&
	       pic_snap()->pts == 2000U && pic_snap()->highlight.x0 == 2U);
	/* The latch was consumed at the held picture's PTS. */
	LCHECK(l->highlight.active.used && !l->highlight.pending[0].used &&
	       l->highlight.active.start == 2000U);
	sdk_media_session_layer_retired(mock_session, 1);
	/* It never clears a held decoded frame: that one presents next. */
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK(pic_compose() == SDK_MEDIA_LAYER_SNAP_CAPTURE &&
	       pic_snap()->pts == 5600U);
	sdk_media_session_layer_retired(mock_session, 1);

	/* Counters: the refresh has its own, and PRESENT's stay in step. */
	LCHECK(sdk_media_session_refresh_count() == 1U);
	LCHECK(sdk_media_session_status(mock_session, SDK_MEDIA_STATUS_COUNTERS,
	                                0U, &status) == SDK_STATUS_OK);
	LCHECK(status.value[1] == 2U && status.value[2] == 2U);

	/* A recompose with neither pending (a window move) after a REFRESH keeps
	 * the held source, even after a newer picture was decoded; after a
	 * PRESENT it goes back to the decoder frame. */
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	(void)pic_compose();
	sdk_media_session_layer_retired(mock_session, 1);
	(void)pic_decode(9200U);
	LCHECK(sdk_media_session_compose_commit(mock_session) ==
	       SDK_MEDIA_LAYER_SNAP_HELD_SOURCE);
	LCHECK(pic_snap()->pts == 5600U);
	sdk_media_session_present_queued(mock_session);
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	(void)pic_compose();
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK(sdk_media_session_compose_commit(mock_session) == 0U);
	LCHECK((pic_snap()->flags & SDK_MEDIA_LAYER_SNAP_HELD_SOURCE) == 0U &&
	       pic_snap()->pts == 9200U);
	sdk_media_session_present_queued(mock_session);
	sdk_media_session_layer_retired(mock_session, 1);
	/* A recompose never consumes a latch. */
	pic_highlight(ALL_ONES);
	LCHECK(sdk_media_session_compose_commit(mock_session) == 0U);
	sdk_media_session_present_queued(mock_session);
	sdk_media_session_layer_retired(mock_session, 1);
	LCHECK(l->highlight.pending[0].used &&
	       l->highlight.pending[0].start_kind == SDK_SUBPIC_START_NEXT);

	/* A REFRESH released without a compose leaves no refresh pending. A
	 * failed REFRESH keeps the held copy; a failed capture loses it. */
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	sdk_media_session_present_dropped(mock_session);
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	(void)pic_compose();
	sdk_media_session_layer_retired(mock_session, 0);
	LCHECK(l->held_valid);
	(void)pic_decode(12800U);
	LCHECK(sdk_media_session_present(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	LCHECK(pic_compose() == SDK_MEDIA_LAYER_SNAP_CAPTURE);
	pic_highlight(ALL_ONES);
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_OK);
	sdk_media_session_layer_retired(mock_session, 0);
	LCHECK(!l->held_valid);
	LCHECK(sdk_media_session_compose_commit(mock_session) < 0);
	sdk_media_session_present_dropped(mock_session);
	LCHECK(sdk_media_session_refresh(mock_session, 0U, &result) ==
	       SDK_STATUS_BAD_REQUEST);
	LCHECK(l->highlight.pending[0].start_kind == SDK_SUBPIC_START_NEXT);
	pic_close();
	return layer_failures;
}

int main(void)
{
	int rc;

	if (mmap((void *)(uintptr_t)LAYER_POOL_BASE, LAYER_POOL_SIZE,
	         PROT_READ | PROT_WRITE,
	         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
	         0) == MAP_FAILED)
		return 1;
	card_pool_init(&card_pool);
	card_pool_add_range(&card_pool, LAYER_POOL_BASE,
	                    LAYER_POOL_BASE + LAYER_POOL_SIZE, 0);
	card_pool_open_range(&card_pool, 0);

	rc = test_exact_abi_mirror();
	if (rc != 0) return 10 + rc;
	rc = test_video_lifecycle();
	if (rc != 0) return 50 + rc;
	rc = test_repeat_first_field_duration();
	if (rc != 0) return 60 + rc;
	rc = test_errors_and_reclaim();
	if (rc != 0) return 90 + rc;
	rc = test_presentation_status_page();
	if (rc != 0) return 230 + rc;
	rc = test_profile_status_page();
	if (rc != 0) return 245 + rc;
	rc = test_mp2_audio_snapshot_and_ack();
	if (rc != 0) return 130 + rc;
	rc = test_dvd_audio_codecs_begin();
	if (rc != 0) return 120 + rc;
	rc = test_mp2_direct_audio_output();
	if (rc != 0) return 170 + rc;
	rc = test_mp2_direct_audio_cursor_rollover();
	if (rc != 0) return 210 + rc;
	rc = test_release_client_unbinds_audio();
	if (rc != 0) return 250 + rc;
	rc = test_subpicture_layer();
	if (rc != 0) return 20;
	rc = test_raw_pts_and_jump();
	if (rc != 0) return 21;
	rc = test_resolve_and_commit();
	if (rc != 0) return 22;
	rc = test_deferred_frees();
	if (rc != 0) return 23;
	rc = test_refresh();
	if (rc != 0) return 24;
	return 0;
}
