/*
 * Host checks for overlay.c's hand-off of media-session frames.
 *
 * A media PRESENT stays pending until the overlay queues its compose; the
 * session cannot decode, discard or close until then. These checks pin that
 * the overlay releases such a frame when it is closed or hidden before the
 * compose is queued, instead of leaving the session busy for good.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "overlay.h"
#include "memorymap.h"
#include "sdk_video_stream.h"
#include "sdk_media_layer.h"
#include "sdk_media_subpicture.h"
#include "sdk_internal_completion.h"

/* The compose reads the held block, the map cache and the capture through
 * the layer's core-1 helpers. Those live in the layer manager, which is
 * built into this test directly; its card pool is not used here. */
#include "sdk_media_layer.c"

card_pool_t card_pool;

uint32_t card_pool_alloc(card_pool_t *pool, uint32_t size, uint32_t owner)
{
	(void)pool; (void)size; (void)owner;
	return 0U;
}

int card_pool_free(card_pool_t *pool, uint32_t addr, uint32_t owner)
{
	(void)pool; (void)addr; (void)owner;
	return 0;
}

uint32_t card_pool_release_owner(card_pool_t *pool, uint32_t owner)
{
	(void)pool; (void)owner;
	return 0U;
}

uint8_t stride_div = 1U;

static uint32_t released[8];
static unsigned released_count;
static uint32_t mock_closed_session;
static unsigned enqueued;
static uint32_t next_surface = 0x10000000U;
static int real_surfaces;
static void *map32(size_t bytes);

/* What the session stubs saw: how often the overlay dropped a frame or
 * committed a layer snapshot, and in which order the hand-off calls came. */
static unsigned dropped_count;
static unsigned commit_calls;
static uint32_t commit_session;
static int commit_bits;
static unsigned seq, commit_seq, enqueue_seq, queued_seq;
static int enqueue_ok = 1;
static struct SDKMediaLayerSnapshot mock_snap;
static unsigned shown_calls;
static uint32_t shown_flags;
static uint64_t shown_pts;

void sdk_media_session_present_queued(uint32_t session)
{
	if (released_count < sizeof(released) / sizeof(released[0]))
		released[released_count] = session;
	released_count++;
	queued_seq = ++seq;
}

void sdk_media_session_present_dropped(uint32_t session)
{
	(void)session;
	dropped_count++;
}

int sdk_media_session_compose_commit(uint32_t session)
{
	commit_calls++;
	commit_session = session;
	commit_seq = ++seq;
	return commit_bits;
}

static unsigned retired_count;
static uint32_t retired_session;
static int retired_ok;

void sdk_media_session_layer_retired(uint32_t session, int ok)
{
	retired_count++;
	retired_session = session;
	retired_ok = ok;
}

int sdk_media_session_core1(uint32_t session)
{
	return session != mock_closed_session ? 1 : -1;
}

const struct SDKMediaLayerSnapshot *sdk_media_session_layer_snapshot(void)
{
	return &mock_snap;
}

void sdk_media_session_layer_shown(uint32_t flags, uint64_t unit_pts,
                                   uint32_t layer_us)
{
	(void)layer_us;
	shown_calls++;
	shown_flags = flags;
	shown_pts = unit_pts;
}

static struct overlay_compose_params last_compose;
static struct ZZ_VIDEO_STATE vs;
/* A screen split begins, seen by a vblank, while the job is being queued. */
static int split_in_enqueue;

int sdk_mailbox_enqueue_internal(uint32_t op, const void *payload,
                                 uint32_t length)
{
	(void)op;
	if (payload && length == sizeof(last_compose))
		memcpy(&last_compose, payload, sizeof(last_compose));
	enqueued++;
	enqueue_seq = ++seq;
	if (split_in_enqueue) {
		split_in_enqueue = 0;
		vs.split_pos = 100;
		(void)overlay_present_bufpos(&vs);
	}
	return enqueue_ok;
}

uint32_t surface_allocator_alloc(uint32_t size)
{
	uint32_t addr = next_surface;

	if (real_surfaces)
		return (uint32_t)(uintptr_t)map32(size);
	next_surface += (size + 0xfffU) & ~0xfffU;
	return addr;
}

static int hw_running;
static int freed_while_running;

void surface_allocator_free(uint32_t addr)
{
	(void)addr;
	if (hw_running)
		freed_while_running = 1;
}

static int core1_available = 1;
static int irq_masked;

int scheduler_core1_available(void) { return core1_available; }

uint32_t smp_local_irq_save(void)
{
	uint32_t before = (uint32_t)irq_masked;

	irq_masked = 1;
	return before;
}

void smp_local_irq_restore(uint32_t state) { irq_masked = (int)state; }

static uint32_t cleaned_addr, cleaned_bytes;

void l2_maint_dcache_clean_written_range(intptr_t address, uint32_t length)
{
	cleaned_addr = (uint32_t)address;
	cleaned_bytes = length;
}
static int hw_present;
static unsigned hw_starts;
static uint32_t open_video_sessions;
static unsigned hw_buffer_swaps;
static uint32_t hw_addr;
static uint32_t hw_pitch;
static uint16_t hw_src_w;
static uint16_t hw_src_h;
static int16_t hw_dst_w;
static int16_t hw_dst_h;

int overlay_hw_supported(void) { return hw_present; }

/* `vblank_in_stop` lets a vblank arrive right after the channel stopped. */
static int vblank_in_stop;
static uint32_t vblank_scanout;

void overlay_hw_stop(void)
{
	hw_running = 0;
	if (vblank_in_stop && !irq_masked) {
		vblank_in_stop = 0;
		overlay_vblank_rearm();
		vblank_scanout = overlay_present_bufpos(&vs);
		overlay_vblank_cache_flushed();
	}
}
void overlay_hw_set_buffer(uint32_t addr, uint32_t generation)
{
	(void)generation;
	hw_buffer_swaps++;
	hw_addr = addr;
}

int overlay_hw_start_scaled(uint32_t src, uint32_t pitch, uint16_t src_w,
                            uint16_t src_h, int16_t dst_x, int16_t dst_y,
                            uint16_t dst_w, uint16_t dst_h, uint8_t variant,
                            uint32_t key_rgb, uint8_t key_enabled,
                            uint32_t generation)
{
	(void)dst_x; (void)dst_y; (void)variant;
	(void)key_rgb; (void)key_enabled; (void)generation;
	if (!hw_present)
		return 0;
	hw_starts++;
	hw_running = 1;
	hw_addr = src;
	hw_pitch = pitch;
	hw_src_w = src_w;
	hw_src_h = src_h;
	hw_dst_w = (int16_t)dst_w;
	hw_dst_h = (int16_t)dst_h;
	return 1;
}

uint32_t sdk_media_profile_now_us(void) { return 0U; }
void sdk_media_profile_record(uint32_t stage, uint32_t start)
{
	(void)stage;
	(void)start;
}

int sdk_image_stream_presented_canvas(uint32_t session, uint32_t *address,
                                      uint32_t *pitch)
{
	(void)session;
	(void)address;
	(void)pitch;
	return 0;
}

static struct SDKVideoDecodedFrame mock_direct_frame;
static int mock_direct_frame_valid;

int sdk_video_stream_get_direct_frame(uint32_t session,
                                      struct SDKVideoDecodedFrame *frame)
{
	(void)session;
	if (!mock_direct_frame_valid || !frame)
		return 0;
	*frame = mock_direct_frame;
	return 1;
}

uint32_t sdk_video_stream_active_count(void)
{
	return open_video_sessions;
}

/* A stand-in for the pack kernels with the real kernels' sampling: the plain
 * pack reads chroma row y / 2, the half pack reads source pixel (2x, 2y) and
 * chroma row y, and the blend pack averages a luma row with the next. */
static int mock_pack(uint8_t *dst, uint32_t dst_pitch, uint32_t width,
                     uint32_t height, int half, int average,
                     const uint8_t *y, uint32_t y_pitch, const uint8_t *cb,
                     const uint8_t *cr, uint32_t chroma_pitch,
                     uint32_t *bytes_written)
{
	uint32_t out_w = half ? width / 2U : width;
	uint32_t out_h = half ? height / 2U : height;
	uint32_t row, x;

	if (bytes_written)
		*bytes_written = 0U;
	if (!dst || !y || !cb || !cr || dst_pitch < out_w * 2U)
		return 0;
	for (row = 0U; row < out_h; row++) {
		uint32_t sy = half ? 2U * row : row;
		uint32_t crow = half ? row : row / 2U;
		uint8_t *d = dst + (size_t)row * dst_pitch;

		for (x = 0U; x < out_w; x++) {
			uint32_t sx = half ? 2U * x : x;
			uint32_t luma = y[(size_t)sy * y_pitch + sx];
			uint32_t ccol = half ? 2U * (x / 2U) : x / 2U;

			if (average && sy + 1U < height)
				luma = (luma + y[(size_t)(sy + 1U) * y_pitch + sx]) / 2U;
			d[2U * x] = (uint8_t)luma;
			if ((x & 1U) == 0U) {
				d[2U * x + 1U] = cb[(size_t)crow * chroma_pitch + ccol];
				d[2U * x + 3U] = cr[(size_t)crow * chroma_pitch + ccol];
			}
		}
	}
	if (bytes_written)
		*bytes_written = out_h * dst_pitch;
	return 1;
}

int sdk_video_yuv420_to_yuy2(uint8_t *dst, uint32_t dst_pitch, uint32_t width,
                             uint32_t height, const uint8_t *y,
                             uint32_t y_pitch, const uint8_t *cb,
                             const uint8_t *cr, uint32_t chroma_pitch,
                             uint32_t *bytes_written)
{
	return mock_pack(dst, dst_pitch, width, height, 0, 0, y, y_pitch, cb, cr,
	                 chroma_pitch, bytes_written);
}

int sdk_video_yuv420_to_yuy2_half(uint8_t *dst, uint32_t dst_pitch,
                                  uint32_t width, uint32_t height,
                                  const uint8_t *y, uint32_t y_pitch,
                                  const uint8_t *cb, const uint8_t *cr,
                                  uint32_t chroma_pitch,
                                  uint32_t *bytes_written)
{
	return mock_pack(dst, dst_pitch, width, height, 1, 0, y, y_pitch, cb, cr,
	                 chroma_pitch, bytes_written);
}

int sdk_video_yuv420_to_yuy2_blend(uint8_t *dst, uint32_t dst_pitch,
                                   uint32_t width, uint32_t height,
                                   const uint8_t *y, uint32_t y_pitch,
                                   const uint8_t *cb, const uint8_t *cr,
                                   uint32_t chroma_pitch,
                                   uint32_t *bytes_written)
{
	return mock_pack(dst, dst_pitch, width, height, 0, 1, y, y_pitch, cb, cr,
	                 chroma_pitch, bytes_written);
}

/* Compose runs on core 1; the tests only check what gets queued. */
void overlay_composite_frame(uint8_t *dst, uint32_t dst_pitch,
                             const uint8_t *screen, uint32_t screen_pitch,
                             uint16_t scr_w, uint16_t scr_h,
                             uint8_t color_format, const uint8_t *src,
                             uint16_t src_pitch, uint16_t src_w,
                             uint16_t src_h, uint8_t variant, int16_t dst_x,
                             int16_t dst_y, int16_t dst_w, int16_t dst_h,
                             uint32_t key_native, uint8_t key_enabled)
{
	(void)dst; (void)dst_pitch; (void)screen; (void)screen_pitch;
	(void)scr_w; (void)scr_h; (void)color_format; (void)src;
	(void)src_pitch; (void)src_w; (void)src_h; (void)variant; (void)dst_x;
	(void)dst_y; (void)dst_w; (void)dst_h; (void)key_native;
	(void)key_enabled;
}

void overlay_composite_planar420_frame(uint8_t *dst, uint32_t dst_pitch,
	const uint8_t *screen, uint32_t screen_pitch,
	uint16_t scr_w, uint16_t scr_h, uint8_t color_format,
	const uint8_t *y, uint32_t y_pitch, const uint8_t *cb, const uint8_t *cr,
	uint32_t chroma_pitch, uint16_t src_w, uint16_t src_h,
	int16_t dst_x, int16_t dst_y, int16_t dst_w, int16_t dst_h,
	uint32_t key_native, uint8_t key_enabled)
{
	(void)dst; (void)dst_pitch; (void)screen; (void)screen_pitch;
	(void)scr_w; (void)scr_h; (void)color_format; (void)y; (void)y_pitch;
	(void)cb; (void)cr; (void)chroma_pitch; (void)src_w; (void)src_h;
	(void)dst_x; (void)dst_y; (void)dst_w; (void)dst_h; (void)key_native;
	(void)key_enabled;
}

static int failures;

static void check(int cond, const char *what)
{
	if (!cond) {
		fprintf(stderr, "FAIL: %s\n", what);
		failures++;
	}
}

static void set_overlay(int active)
{
	struct GFXData data;

	memset(&data, 0, sizeof(data));
	data.offset[1] = 0x00100000U;
	data.pitch[1] = 640U;
	data.x[0] = 16U;
	data.y[0] = 16U;
	data.x[1] = 320U;
	data.y[1] = 240U;
	data.x[2] = 320U;
	data.y[2] = 240U;
	data.user[0] = active ? 2U : 0U;
	data.u8_user[GFXDATA_U8_YUV_VARIANT] = YUV422_VARIANT_CGX;
	overlay_handle_op(&vs, &data);
	check(data.u32_user[0] == 0U, "overlay SET accepted");
}

static void stop_overlay(void)
{
	struct GFXData data;

	memset(&data, 0, sizeof(data));
	data.u8_user[GFXDATA_U8_OVERLAY_SUBCMD] = OVERLAY_SUBCMD_OFF;
	overlay_handle_op(&vs, &data);
}

static void reset(void);

static void set_overlay_rect(uint16_t src_w, uint16_t src_h,
                             uint16_t pitch, int16_t dst_x, int16_t dst_y,
                             uint16_t dst_w, uint16_t dst_h)
{
	struct GFXData data;

	memset(&data, 0, sizeof(data));
	data.offset[1] = 0x00100000U;
	data.pitch[1] = pitch;
	data.x[0] = (uint16_t)dst_x;
	data.y[0] = (uint16_t)dst_y;
	data.x[1] = dst_w;
	data.y[1] = dst_h;
	data.x[2] = src_w;
	data.y[2] = src_h;
	data.user[0] = 2U;
	data.u8_user[GFXDATA_U8_YUV_VARIANT] = YUV422_VARIANT_CGX;
	overlay_handle_op(&vs, &data);
	check(data.u32_user[0] == 0U, "overlay SET accepted");
}


static void complete_compose(uint16_t status)
{
	static const struct sdk_internal_completion_hooks hooks = {
		.overlay_compose_retired = overlay_compose_retired,
	};

	sdk_internal_completion_dispatch(&hooks, TASKQ_OP_VIDEO_COMPOSE,
	                                 status, NULL, 0U);
}

/* One decoded frame through compose, publication and the vblank hand-off
 * to the native overlay. */
static void present_frame(uint32_t session)
{
	check(overlay_video_frame_ready(session) == 1, "frame accepted");
	overlay_main_poll(&vs);
	complete_compose(SDK_STATUS_OK);
	(void)overlay_present_bufpos(&vs);
	overlay_vblank_cache_flushed();
	overlay_vblank_rearm();
}

/* A 1920x1080 frame cannot be fetched by the overlay in time (A4000: a
 * few rows, then black, windowed and fullscreen), so a session frame that
 * large is packed at half size and the overlay scans 960x540 of the same
 * pitch; the P96 source keeps its full geometry. */
static void test_large_frames_scan_half_size(void)
{
	uint32_t src;
	unsigned starts;

	reset();
	hw_present = 1;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 1920U, 1080U);
	src = hw_addr;
	check(hw_src_w == 1920U && hw_src_h == 1080U,
	      "the P96 source is scanned at full size");

	present_frame(7U);
	check(last_compose.variant == 0xfdU && last_compose.scr_h == 540U &&
	      last_compose.src_w == 1920U && last_compose.src_h == 1080U,
	      "a 1080p session frame is packed at half size");
	check(hw_addr != src && hw_src_w == 960U && hw_src_h == 540U &&
	      hw_pitch == 3840U,
	      "the overlay scans the half-size staging copy");

	starts = hw_starts;
	present_frame(7U);
	check(hw_starts == starts && hw_buffer_swaps != 0U,
	      "later frames only swap the buffer");

	overlay_video_session_closed(7U);
	/* The next vblank still scans the last staging frame (the P96 source
	 * returns only after the cache flush); it is half size whatever the
	 * session state now says. */
	overlay_vblank_rearm();
	check(hw_addr == src || (hw_src_w == 960U && hw_src_h == 540U),
	      "a closed session's last frame keeps its half-size geometry");
	overlay_vblank_cache_flushed();
	overlay_vblank_rearm();
	check(hw_addr == src && hw_src_w == 1920U && hw_src_h == 1080U,
	      "closing the session restores the full-size P96 source");

	/* A 720p frame still goes through at full size. */
	reset();
	hw_present = 1;
	set_overlay_rect(1280U, 720U, 2560U, 0, 0, 1280U, 720U);
	starts = hw_starts;
	present_frame(8U);
	check(last_compose.variant == 0xfeU && last_compose.scr_h == 720U,
	      "a 720p session frame is packed at full size");
	check(hw_starts == starts && hw_src_w == 1280U && hw_src_h == 720U,
	      "a 720p hand-off keeps the full geometry");
	hw_present = 0;
}
static void test_interlace_blend_variant(void)
{
	reset();
	hw_present = 1;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 1024U, 576U);

	/* 1. Interlaced direct frame (TFF, no PROGRESSIVE) -> blend variant (0xfc) */
	memset(&mock_direct_frame, 0, sizeof(mock_direct_frame));
	mock_direct_frame.width = 720U;
	mock_direct_frame.height = 576U;
	mock_direct_frame.picture_flags = SDK_VIDEO_PICTURE_FLAG_TFF;
	mock_direct_frame_valid = 1;
	present_frame(11U);
	check(last_compose.variant == 0xfcU,
	      "an interlaced (TFF, no PROGRESSIVE) direct frame composes with the blend variant 0xfc");

	/* Interlaced with BFF, no PROGRESSIVE -> blend variant (0xfc) */
	mock_direct_frame.picture_flags = SDK_VIDEO_PICTURE_FLAG_BFF;
	present_frame(11U);
	check(last_compose.variant == 0xfcU,
	      "an interlaced (BFF, no PROGRESSIVE) direct frame composes with the blend variant 0xfc");

	/* 2. Progressive direct frame -> plain pack variant (0xfe) */
	mock_direct_frame.picture_flags = SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE;
	present_frame(11U);
	check(last_compose.variant == 0xfeU,
	      "a progressive direct frame composes with 0xfe");

	/* Progressive frame with TFF bit set (e.g. cadence) -> still plain pack (0xfe) */
	mock_direct_frame.picture_flags = SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE | SDK_VIDEO_PICTURE_FLAG_TFF;
	present_frame(11U);
	check(last_compose.variant == 0xfeU,
	      "a progressive direct frame with TFF still composes with 0xfe");

	/* Content without flags (e.g. a client-built frame) -> plain pack (0xfe) */
	mock_direct_frame.picture_flags = 0U;
	present_frame(11U);
	check(last_compose.variant == 0xfeU,
	      "a direct frame without picture_flags composes with 0xfe");

	/* 3. >720p frame (1920x1080) -> half-size variant (0xfd) even if interlaced */
	reset();
	hw_present = 1;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 1920U, 1080U);
	mock_direct_frame.width = 1920U;
	mock_direct_frame.height = 1080U;
	mock_direct_frame.picture_flags = SDK_VIDEO_PICTURE_FLAG_TFF;
	mock_direct_frame_valid = 1;
	present_frame(12U);
	check(last_compose.variant == 0xfdU,
	      "a >720p interlaced direct frame composes with 0xfd");

	mock_direct_frame_valid = 0;
	hw_present = 0;
}

/* The native plane scales a scanned frame down by up to 1.5x per axis
 * (overlay_native_fits); smaller windows use the half-size scan when the
 * source is an SDK session and that fits, else the software compositor.
 * The A4000 case that first showed only a frame's top rows, a 720x576
 * MPEG-2 frame letterboxed into a 720x405 window, is inside that bound. */
static void test_downscaled_window_stays_composited(void)
{
	unsigned starts;

	/* 720x576 into 720x405: down to two thirds, native. */
	reset();
	vs.vmode_hsize = 720U;
	vs.vmode_vdma_rows = 576U;
	hw_present = 1;
	starts = hw_starts;
	set_overlay_rect(720U, 576U, 1440U, 0, 85, 720U, 405U);
	check(hw_starts > starts && hw_dst_w == 720 && hw_dst_h == 405 &&
	      hw_src_w == 720U && hw_src_h == 576U,
	      "a window down to two thirds of the scan scans natively");
	present_frame(21U);
	check(last_compose.variant == 0xfeU,
	      "a natively downscaled window packs for the native plane");

	/* Just under two thirds in one axis: the software compositor. */
	reset();
	vs.vmode_hsize = 720U;
	vs.vmode_vdma_rows = 576U;
	hw_present = 1;
	starts = hw_starts;
	set_overlay_rect(720U, 576U, 1440U, 0, 85, 479U, 405U);
	check(hw_starts == starts,
	      "a window below two thirds of the scan stays on the software compositor");
	present_frame(26U);
	check(last_compose.variant == 0xffU,
	      "a window below two thirds composites planar frames in software");

	/* The working windowed shape of the same clip keeps the native plane. */
	reset();
	vs.vmode_hsize = 1280U;
	vs.vmode_vdma_rows = 720U;
	hw_present = 1;
	starts = hw_starts;
	set_overlay_rect(720U, 576U, 1440U, 128, 72, 1024U, 576U);
	check(hw_starts > starts && hw_dst_w == 1024 && hw_dst_h == 576,
	      "a window at or above the scan size scans natively");
	present_frame(22U);
	check(last_compose.variant == 0xfeU,
	      "an upscaled window packs for the native plane");

	/* A >720p session frame is scanned at half size, so its gate compares
	 * against the half-size scan: a 1280x720 window keeps a 1920x1080
	 * session on the native plane. Players begin the session before the
	 * SET; it binds to the overlay only at its first frame. */
	reset();
	hw_present = 1;
	open_video_sessions = 1U;
	starts = hw_starts;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 1280U, 720U);
	check(hw_starts > starts,
	      "a window at or above the half-size scan stays native");
	present_frame(23U);
	check(last_compose.variant == 0xfdU && hw_src_w == 960U &&
	      hw_src_h == 540U,
	      "a >720p source still packs and scans at half size");
	overlay_video_session_closed(23U);
	open_video_sessions = 0U;

	/* A legacy P96/cgxvideo source is scanned at full size, so it gets no
	 * half-size scan: down to two thirds it scans natively, below that it
	 * composites. */
	reset();
	hw_present = 1;
	starts = hw_starts;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 1280U, 720U);
	check(hw_starts > starts && hw_src_w == 1920U && hw_src_h == 1080U,
	      "a P96 source down to two thirds scans natively at full size");
	reset();
	hw_present = 1;
	starts = hw_starts;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 1200U, 675U);
	check(hw_starts == starts,
	      "a P96 source below two thirds stays on the software compositor");

	/* A session bound before a re-SET (fullscreen toggle) is gated by its
	 * half-size scan at that SET. */
	reset();
	hw_present = 1;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 1920U, 1080U);
	present_frame(25U);
	starts = hw_starts;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 1280U, 720U);
	check(hw_starts > starts,
	      "a bound session re-SET into a smaller window stays native");
	overlay_video_session_closed(25U);

	/* A window below two thirds of even the half-size scan composites. */
	reset();
	hw_present = 1;
	starts = hw_starts;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 600U, 338U);
	check(hw_starts == starts,
	      "a window below the half-size scan's bound composites in software");
	present_frame(24U);
	check(last_compose.variant == 0xffU,
	      "a sub-scan window composites planar frames in software");
	hw_present = 0;
}

/* ---- subpicture layer --------------------------------------------------- */

/* Card addresses are 32 bits, so every block the compose reads or writes
 * through one lives below 4 GiB. */
static void *map32(size_t bytes)
{
	void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
	               MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);

	if (p == MAP_FAILED) {
		fprintf(stderr, "FAIL: no memory below 4 GiB\n");
		exit(1);
	}
	return p;
}

static uint8_t plane_mem[1920U * 1080U * 3U / 2U + 16U];
static uint8_t *staging, *unit_blk, *map_blk, *held_blk;
static uint32_t unit_serial_counter;

#define UNIT_BYTES 36U
#define UNIT_W 16U
#define UNIT_H 8U
#define PLANE_CB 110U
#define PLANE_CR 140U

static void layer_blocks_init(void)
{
	if (staging)
		return;
	staging = map32(4U * 1024U * 1024U);
	unit_blk = map32(4096U);
	map_blk = map32(SDK_MEDIA_LAYER_ROWS_OFFSET + 1200U * 4U);
	held_blk = map32(1920U * 1080U * 3U / 2U + 4096U);
}

/* The decoder frame: planar 4:2:0, tightly packed. `alternate` gives rows
 * of luma 20 and 80 (a deinterlace pack averages them), else a flat 90. */
static void make_frame(uint32_t w, uint32_t h, int alternate, uint32_t flags)
{
	uint32_t cw = (w + 1U) / 2U, ch = (h + 1U) / 2U, row;

	for (row = 0U; row < h; row++)
		memset(plane_mem + row * w, alternate ? ((row & 1U) ? 80 : 20) : 90,
		       w);
	memset(plane_mem + w * h, PLANE_CB, cw * ch);
	memset(plane_mem + w * h + cw * ch, PLANE_CR, cw * ch);
	memset(&mock_direct_frame, 0, sizeof(mock_direct_frame));
	mock_direct_frame.width = w;
	mock_direct_frame.height = h;
	mock_direct_frame.y_pitch = w;
	mock_direct_frame.chroma_pitch = cw;
	mock_direct_frame.y = plane_mem;
	mock_direct_frame.cb = plane_mem + w * h;
	mock_direct_frame.cr = plane_mem + w * h + cw * ch;
	mock_direct_frame.picture_flags = flags;
	mock_direct_frame_valid = 1;
}

static void put16be(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

/* A whole SPU unit: a 16 x 8 area at (ax, ay) whose pixels are all value 1
 * (CLUT entry 1, full contrast) and whose background is transparent. The
 * snapshot selects it with `flags` on top of VALID and UNIT. */
static void make_layer(uint32_t raster_w, uint32_t raster_h, unsigned ax,
	                   unsigned ay, uint32_t held_w, uint32_t held_h,
	                   uint32_t flags)
{
	static const uint8_t rle[8] = { 0, 1, 0, 1, 0, 1, 0, 1 };
	struct SDKSubpicUnit unit;
	struct SDKSubpicColor *clut;
	uint8_t *d;
	unsigned x2 = ax + UNIT_W - 1U, y2 = ay + UNIT_H - 1U, n = 12U, i;

	layer_blocks_init();
	d = unit_blk;
	memset(d, 0, 64U);
	put16be(d, UNIT_BYTES);
	put16be(d + 2, 12U);
	memcpy(d + 4, rle, sizeof(rle));
	put16be(d + n + 2, 12U);          /* the one sequence points to itself */
	n += 4U;
	d[n++] = 0x01;                    /* STA_DSP */
	d[n++] = 0x03; put16be(d + n, 0x3210U); n += 2U;
	d[n++] = 0x04; put16be(d + n, 0xFFF0U); n += 2U;
	d[n++] = 0x05;                    /* SET_DAREA */
	d[n++] = (uint8_t)(ax >> 4);
	d[n++] = (uint8_t)(((ax & 15U) << 4) | (x2 >> 8));
	d[n++] = (uint8_t)x2;
	d[n++] = (uint8_t)(ay >> 4);
	d[n++] = (uint8_t)(((ay & 15U) << 4) | (y2 >> 8));
	d[n++] = (uint8_t)y2;
	d[n++] = 0x06;                    /* SET_DSPXA: both fields at offset 4 */
	put16be(d + n, 4U); n += 2U;
	put16be(d + n, 4U); n += 2U;
	d[n++] = 0xFF;
	check(n == UNIT_BYTES, "the test unit has the size its header names");
	check(sdk_subpic_parse_dvd(d, UNIT_BYTES, raster_w, raster_h, &unit) ==
	      SDK_SUBPIC_OK, "the test unit parses");

	memset(&mock_snap, 0, sizeof(mock_snap));
	mock_snap.flags = SDK_MEDIA_LAYER_SNAP_VALID | SDK_MEDIA_LAYER_SNAP_UNIT |
		flags;
	mock_snap.unit_serial = ++unit_serial_counter;
	mock_snap.unit_addr = (uint32_t)(uintptr_t)unit_blk;
	mock_snap.unit_length = UNIT_BYTES;
	mock_snap.map_addr = (uint32_t)(uintptr_t)map_blk;
	mock_snap.map_bytes = SDK_MEDIA_LAYER_ROWS_OFFSET + 1200U * 4U;
	mock_snap.held_addr = (uint32_t)(uintptr_t)held_blk;
	mock_snap.held_bytes = held_w * held_h + 2U * ((held_w + 1U) / 2U) *
		((held_h + 1U) / 2U);
	mock_snap.held_w = (uint16_t)held_w;
	mock_snap.held_h = (uint16_t)held_h;
	mock_snap.raster_w = (uint16_t)raster_w;
	mock_snap.raster_h = (uint16_t)raster_h;
	mock_snap.format = SDK_SUBPIC_FORMAT_DVD_SPU;
	mock_snap.state = unit.states[0];
	clut = mock_snap.clut;
	for (i = 0U; i < 16U; i++) {
		clut[i].y = (uint8_t)(16U + i * 14U);
		clut[i].cb = 128U;
		clut[i].cr = 128U;
		clut[i].a = 255U;
	}
	clut[1].y = 200U; clut[1].cb = 90U; clut[1].cr = 160U;
	clut[2].y = 50U; clut[2].cb = 200U; clut[2].cr = 60U;
}

/* Runs the last queued compose on core 1 into a clean staging buffer. */
static uint16_t run_last_compose(void)
{
	struct overlay_compose_params p = last_compose;

	memset(staging, 0x5a, (size_t)p.dst_pitch * p.scr_h);
	p.dst_addr = (uint32_t)(uintptr_t)staging;
	return overlay_run_compose(&p);
}

static unsigned st_y(unsigned x, unsigned y)
{
	return staging[(size_t)y * last_compose.dst_pitch + 2U * x];
}

static unsigned st_cb(unsigned x, unsigned y)
{
	return staging[(size_t)y * last_compose.dst_pitch + 4U * (x / 2U) + 1U];
}

static unsigned st_cr(unsigned x, unsigned y)
{
	return staging[(size_t)y * last_compose.dst_pitch + 4U * (x / 2U) + 3U];
}

/* Every pixel of the w x h rectangle at (x0, y0) carries the colour of CLUT
 * entry 1, and the pixels around it still hold `base` luma. */
static void check_unit_rect(unsigned x0, unsigned y0, unsigned w, unsigned h,
	                        unsigned base, const char *what)
{
	unsigned x, y;
	int inside = 1, outside = 1;

	for (y = y0; y < y0 + h; y++)
		for (x = x0; x < x0 + w; x++) {
			if (st_y(x, y) != 200U)
				inside = 0;
			if ((x & 1U) == 0U && (st_cb(x, y) != 90U || st_cr(x, y) != 160U))
				inside = 0;
		}
	for (x = x0; x < x0 + w; x++)
		if (st_y(x, y0 - 1U) != base || st_y(x, y0 + h) != base)
			outside = 0;
	for (y = y0; y < y0 + h; y++)
		if (st_y(x0 - 1U, y) != base || st_y(x0 + w, y) != base)
			outside = 0;
	if (!inside || !outside)
		fprintf(stderr, "  %s: inside %d outside %d\n", what, inside, outside);
	check(inside, what);
	check(outside, what);
}

/* The commit comes after the in-flight, ready and flip gates and right before
 * the enqueue, the post-enqueue step follows a successful enqueue only, and a
 * retried enqueue commits again. */
static void test_commit_order(void)
{
	reset();
	set_overlay(1);
	commit_bits = SDK_MEDIA_LAYER_SNAP_CAPTURE;
	check(overlay_video_frame_ready(7U) == 1, "frame accepted");
	enqueue_ok = 0;
	overlay_main_poll(&vs);
	check(commit_calls == 1U && commit_session == 7U && released_count == 0U,
	      "a failed enqueue committed but did not release the frame");
	enqueue_ok = 1;
	overlay_main_poll(&vs);
	check(commit_calls == 2U && enqueued == 2U && released_count == 1U &&
	      released[0] == 7U,
	      "the retry commits again and releases once it is queued");
	check(commit_seq < enqueue_seq && enqueue_seq < queued_seq,
	      "commit, then enqueue, then the post-enqueue step");
	check(last_compose.layer == SDK_MEDIA_LAYER_SNAP_CAPTURE,
	      "the commit bits travel in the compose parameters");

	/* A source that is not a media session carries no layer. */
	reset();
	set_overlay(1);
	overlay_main_poll(&vs);
	check(enqueued == 1U && commit_calls == 0U && last_compose.layer == 0U &&
	      released_count == 0U,
	      "a compose without a media session neither commits nor releases");
}

static void test_compose_retirement(void)
{
	uint32_t normal;

	reset();
	hw_present = 0;
	set_overlay(1);
	overlay_main_poll(&vs);
	/* A direct frame arriving mid-compose does not make the legacy job
	 * a media compose. The completion cannot retire a layer snapshot. */
	check(overlay_video_frame_ready(7U) == 1, "direct frame accepted");
	complete_compose(SDK_STATUS_OK);
	check(retired_count == 0U, "legacy completion leaves the layer alone");
	(void)overlay_present_bufpos(&vs);
	overlay_main_poll(&vs);
	check(enqueued == 2U && released_count == 1U,
	      "the direct compose queues after legacy retirement");
	complete_compose(SDK_STATUS_OK);
	check(retired_count == 1U && retired_session == 7U && retired_ok,
	      "direct completion retires the layer successfully");

	reset();
	set_overlay(1);
	check(overlay_video_frame_ready(9U) == 1, "direct frame accepted");
	overlay_main_poll(&vs);
	check(enqueued == 1U && released_count == 1U, "direct compose queued");
	stop_overlay();
	check(retired_count == 0U, "closing cannot retire a running compose");
	complete_compose(SDK_STATUS_BAD_REQUEST);
	check(retired_count == 1U && retired_session == 9U && !retired_ok,
	      "the discarded direct compose retires its layer on failure");
	normal = (uint32_t)(uintptr_t)vs.framebuffer + vs.framebuffer_pan_offset;
	check(overlay_present_bufpos(&vs) == normal,
	      "the closed overlay leaves normal scanout selected");

	set_overlay(1);
	overlay_main_poll(&vs);
	check(enqueued == 2U, "reopening starts a new legacy compose");
	complete_compose(SDK_STATUS_OK);
	check(retired_count == 1U,
	      "the new legacy compose cannot inherit the old direct owner");
}

static void test_drop_refresh_without_source(void)
{
	reset();
	hw_present = 0;
	set_overlay(1);
	check(overlay_video_frame_ready(7U) == 1, "refresh accepted");
	/* The session revalidates the held source at commit, after waiting
	 * for the capture to retire. Here the source was lost. */
	commit_bits = -1;
	overlay_main_poll(&vs);
	overlay_main_poll(&vs);
	check(enqueued == 0U && commit_calls == 1U && released_count == 0U &&
	      dropped_count == 1U,
	      "a refresh that lost its source is dropped without enqueue");
}

/* 0xfe: the unit lands at its raster position in the plain pack. */
static void test_layer_plain_pack(void)
{
	reset();
	hw_present = 1;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 720U, 576U);
	make_frame(720U, 576U, 0, SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE);
	make_layer(720U, 576U, 32U, 16U, 720U, 576U, 0U);
	present_frame(31U);
	check(last_compose.variant == 0xfeU, "plain pack variant");
	check(run_last_compose() == 0U, "the compose runs");
	check_unit_rect(32U, 16U, UNIT_W, UNIT_H, 90U,
	                "the unit is drawn at its rows and columns in 0xfe");
	check(st_cb(10U, 40U) == PLANE_CB && st_cr(10U, 40U) == PLANE_CR,
	      "pixels the unit does not cover keep the picture");
	check(shown_calls == 1U &&
	      shown_flags == SDK_MEDIA_LAYER_SHOWN_UNIT &&
	      shown_pts == UINT64_C(0xffffffffffffffff),
	      "the compose reports the unit, with no known start");

	/* The unit's raw start is reported when the snapshot has it. */
	make_layer(720U, 576U, 32U, 16U, 720U, 576U,
	           SDK_MEDIA_LAYER_SNAP_UNIT_START);
	mock_snap.unit_start = 123456U;
	check(run_last_compose() == 0U && shown_pts == 123456U,
	      "the compose reports the unit's start");

	/* A session whose snapshot is not valid gets no layer work. */
	shown_calls = 0U;
	mock_snap.flags = 0U;
	check(run_last_compose() == 0U && shown_calls == 0U &&
	      st_y(32U, 16U) == 90U && st_y(40U, 20U) == 90U,
	      "without a layer the compose only packs");
	hw_present = 0;
}

/* 0xfd: the half-size pack takes the unit at half position and size. */
static void test_layer_half_pack(void)
{
	reset();
	hw_present = 1;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 1920U, 1080U);
	make_frame(1920U, 1080U, 0, SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE);
	make_layer(1920U, 1080U, 64U, 32U, 1920U, 1080U, 0U);
	present_frame(32U);
	check(last_compose.variant == 0xfdU && last_compose.scr_h == 540U,
	      "half-size pack variant");
	check(run_last_compose() == 0U, "the compose runs");
	check_unit_rect(32U, 16U, UNIT_W / 2U, UNIT_H / 2U, 90U,
	                "the unit is drawn at half position and size in 0xfd");
	check(shown_flags == SDK_MEDIA_LAYER_SHOWN_UNIT, "the unit is reported");
	hw_present = 0;
}

/* 0xfc: the blend runs on the packed rows, so the unit's rows keep their
 * colour while the picture around them is the deinterlaced average. */
static void test_layer_deinterlace_pack(void)
{
	reset();
	hw_present = 1;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 1024U, 576U);
	make_frame(720U, 576U, 1, SDK_VIDEO_PICTURE_FLAG_TFF);
	make_layer(720U, 576U, 32U, 16U, 720U, 576U, 0U);
	present_frame(33U);
	check(last_compose.variant == 0xfcU, "deinterlace pack variant");
	check(run_last_compose() == 0U, "the compose runs");
	check_unit_rect(32U, 16U, UNIT_W, UNIT_H, 50U,
	                "the unit rows are not averaged by the deinterlace pack");
	hw_present = 0;
}

/* A filtered layer twice the picture's size. The unit's raster area starts at
 * raster column 65 and row 33, so at 2:1 its first and last output columns
 * (32 and 40) and rows (16 and 20) are half covered, and columns 33 to 39 and
 * rows 17 to 19 are covered fully. The unit's pixels are CLUT entry 1 at full
 * opacity, so a pixel's weight is wx * wy * 256 in units of 2^-24 with wx and
 * wy the 1/256 coverages of its column and row. */
static unsigned filt_wx(unsigned x)
{
	return (x == 32U || x == 40U) ? 128U : (x > 32U && x < 40U) ? 256U : 0U;
}

static unsigned filt_wy(unsigned y)
{
	return (y == 16U || y == 20U) ? 128U : (y > 16U && y < 20U) ? 256U : 0U;
}

/* (p * (2^24 - A) + c * A + 2^23) >> 24 */
static unsigned filt_mix(unsigned p, unsigned c, unsigned wx, unsigned wy)
{
	uint64_t a = (uint64_t)wx * wy * 256U;

	return (unsigned)(((uint64_t)p * ((UINT64_C(1) << 24) - a) + c * a +
	                   (UINT64_C(1) << 23)) >> 24);
}

/* Every pixel of the staged rows around the unit: luma from its own weights,
 * each pair's chroma from the even pixel's, and pixels the footprints do not
 * reach still hold the picture. */
static void check_filtered_rect(unsigned base, unsigned base_cb,
	                            unsigned base_cr, const char *what)
{
	unsigned x, y;
	int luma = 1, chroma = 1;

	for (y = 12U; y < 24U; y++) {
		for (x = 28U; x < 46U; x++) {
			unsigned wx = filt_wx(x), wy = filt_wy(y);
			int hit = wx != 0U && wy != 0U;

			if (st_y(x, y) != (hit ? filt_mix(base, 200U, wx, wy) : base))
				luma = 0;
			if ((x & 1U) != 0U)
				continue;
			if (st_cb(x, y) != (hit ? filt_mix(base_cb, 90U, wx, wy)
			                        : base_cb) ||
			    st_cr(x, y) != (hit ? filt_mix(base_cr, 160U, wx, wy)
			                        : base_cr))
				chroma = 0;
		}
	}
	if (!luma || !chroma)
		fprintf(stderr, "  %s: luma %d chroma %d\n", what, luma, chroma);
	check(luma, what);
	check(chroma, what);
}

/* 0xfe with FILTER: the half covered edge pixels are averages where the
 * nearest pack draws whole pixels or none. */
static void test_layer_filtered_plain_pack(void)
{
	reset();
	hw_present = 1;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 720U, 576U);
	make_frame(720U, 576U, 0, SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE);

	/* Without FILTER the same layer is sampled: column 32 and row 16 read
	 * raster column 65 and row 33 and are drawn whole, column 40 and row 20
	 * read raster 81 and 41 and are not drawn. */
	make_layer(1440U, 1152U, 65U, 33U, 720U, 576U, 0U);
	present_frame(41U);
	check(last_compose.variant == 0xfeU, "plain pack variant");
	check(run_last_compose() == 0U, "the compose runs");
	check(st_y(32U, 16U) == 200U && st_y(39U, 19U) == 200U &&
	      st_y(40U, 18U) == 90U && st_y(36U, 20U) == 90U,
	      "without FILTER a half sized layer is sampled");

	make_layer(1440U, 1152U, 65U, 33U, 720U, 576U,
	           SDK_MEDIA_LAYER_SNAP_FILTER);
	check(run_last_compose() == 0U, "the filtered compose runs");
	/* 90 * 1/2 + 200 * 1/2 = 145 (rounded down from 145.5), the corner has
	 * a quarter of the unit's weight: 118. Chroma 110 / 90 -> 100 and
	 * 140 / 160 -> 150 at a half. */
	check(st_y(32U, 18U) == 145U && st_y(40U, 18U) == 145U &&
	      st_y(36U, 16U) == 145U && st_y(36U, 20U) == 145U &&
	      st_y(32U, 16U) == 118U && st_y(40U, 20U) == 118U,
	      "FILTER averages the half covered edges");
	check(st_y(36U, 18U) == 200U && st_cb(36U, 18U) == 90U &&
	      st_cr(36U, 18U) == 160U,
	      "FILTER leaves fully covered pixels whole");
	check(st_cb(32U, 18U) == 100U && st_cr(32U, 18U) == 150U &&
	      st_cb(40U, 18U) == 100U && st_cr(40U, 18U) == 150U,
	      "an edge pair takes its chroma from the even pixel's average");
	check_filtered_rect(90U, PLANE_CB, PLANE_CR,
	                    "the filtered rows match the weights in 0xfe");
	check(shown_flags == SDK_MEDIA_LAYER_SHOWN_UNIT,
	      "the filtered unit is reported");
	hw_present = 0;
}

/* 0xfd with FILTER: the same weights at the half-size pack. */
static void test_layer_filtered_half_pack(void)
{
	reset();
	hw_present = 1;
	set_overlay_rect(1920U, 1080U, 3840U, 0, 0, 1920U, 1080U);
	make_frame(1920U, 1080U, 0, SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE);
	make_layer(1920U, 1080U, 65U, 33U, 1920U, 1080U,
	           SDK_MEDIA_LAYER_SNAP_FILTER);
	present_frame(42U);
	check(last_compose.variant == 0xfdU && last_compose.scr_h == 540U,
	      "half-size pack variant");
	check(run_last_compose() == 0U, "the compose runs");
	check(st_y(32U, 18U) == 145U && st_y(32U, 16U) == 118U &&
	      st_y(36U, 18U) == 200U,
	      "FILTER averages the edges in the half-size pack");
	check_filtered_rect(90U, PLANE_CB, PLANE_CR,
	                    "the filtered rows match the weights in 0xfd");
	hw_present = 0;
}

/* 0xfc with FILTER: the weights go onto the deinterlaced rows. */
static void test_layer_filtered_deinterlace_pack(void)
{
	reset();
	hw_present = 1;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 1024U, 576U);
	make_frame(720U, 576U, 1, SDK_VIDEO_PICTURE_FLAG_TFF);
	make_layer(1440U, 1152U, 65U, 33U, 720U, 576U,
	           SDK_MEDIA_LAYER_SNAP_FILTER);
	present_frame(43U);
	check(last_compose.variant == 0xfcU, "deinterlace pack variant");
	check(run_last_compose() == 0U, "the compose runs");
	/* (50 + 200 + 1) / 2 rounded down */
	check(st_y(32U, 18U) == 125U && st_y(36U, 18U) == 200U,
	      "FILTER averages the edges over the deinterlaced rows");
	check_filtered_rect(50U, PLANE_CB, PLANE_CR,
	                    "the filtered rows match the weights in 0xfc");
	hw_present = 0;
}

/* 0xff: the software compositor cannot draw the layer. */
static void test_layer_software_compositor(void)
{
	reset();
	hw_present = 0;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 720U, 576U);
	make_frame(720U, 576U, 0, SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE);
	make_layer(720U, 576U, 32U, 16U, 720U, 576U, 0U);
	present_frame(34U);
	check(last_compose.variant == 0xffU, "software compositor variant");
	check(run_last_compose() == 0U, "the compose runs");
	check(st_y(32U, 16U) == 0x5aU && st_y(40U, 20U) == 0x5aU,
	      "the software compositor leaves its staging rows to itself");
	check(shown_calls == 1U && shown_flags == SDK_MEDIA_LAYER_SHOWN_NOT_DRAWN,
	      "a selected unit is reported as not drawn");

	/* FILTER does not make it draw. */
	make_layer(720U, 576U, 32U, 16U, 720U, 576U,
	           SDK_MEDIA_LAYER_SNAP_FILTER);
	shown_calls = 0U;
	check(run_last_compose() == 0U && shown_calls == 1U &&
	      shown_flags == SDK_MEDIA_LAYER_SHOWN_NOT_DRAWN &&
	      st_y(32U, 16U) == 0x5aU && st_y(40U, 20U) == 0x5aU,
	      "a filtered layer is still not drawn by the software compositor");

	/* Nothing selected: nothing to report as missing. */
	mock_snap.flags = SDK_MEDIA_LAYER_SNAP_VALID;
	shown_calls = 0U;
	check(run_last_compose() == 0U && shown_calls == 1U && shown_flags == 0U,
	      "with nothing selected the software compositor reports no drawing");

	/* It still captures the picture for a later REFRESH. */
	make_layer(720U, 576U, 32U, 16U, 720U, 576U,
	           SDK_MEDIA_LAYER_SNAP_CAPTURE);
	memset(held_blk, 0xee, mock_snap.held_bytes);
	last_compose.layer = SDK_MEDIA_LAYER_SNAP_CAPTURE;
	check(run_last_compose() == 0U &&
	      memcmp(held_blk, plane_mem, mock_snap.held_bytes) == 0,
	      "the software compositor path captures the decoder picture");

	/* A capture without a source must fail rather than retire as captured. */
	mock_direct_frame_valid = 0;
	shown_calls = 0U;
	check(run_last_compose() == SDK_STATUS_BAD_REQUEST && shown_calls == 0U,
	      "the software compositor rejects a capture without a frame");

	mock_snap.flags = 0U;
	last_compose.layer = 0U;
	check(run_last_compose() == SDK_STATUS_OK,
	      "without a layer a missing decoder frame still copies the screen");

	/* A recompose running after CLOSE cannot read a different session's
	 * held copy, even when the singleton snapshot has a held source. */
	make_layer(720U, 576U, 32U, 16U, 720U, 576U,
	           SDK_MEDIA_LAYER_SNAP_HELD_SOURCE);
	mock_closed_session = last_compose.src_addr;
	last_compose.layer = SDK_MEDIA_LAYER_SNAP_HELD_SOURCE;
	check(run_last_compose() == SDK_STATUS_BAD_REQUEST && shown_calls == 0U,
	      "a closed session cannot run a held-source recompose");
}

/* Capture copies the unblended picture; a window move recomposes the layer
 * without capturing again. */
static void test_layer_capture_and_recompose(void)
{
	reset();
	hw_present = 1;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 720U, 576U);
	make_frame(720U, 576U, 0, SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE);
	make_layer(720U, 576U, 32U, 16U, 720U, 576U,
	           SDK_MEDIA_LAYER_SNAP_CAPTURE);
	commit_bits = SDK_MEDIA_LAYER_SNAP_CAPTURE;
	memset(held_blk, 0xee, mock_snap.held_bytes);
	present_frame(35U);
	check(last_compose.layer == SDK_MEDIA_LAYER_SNAP_CAPTURE,
	      "the capture flag reaches core 1");
	check(run_last_compose() == 0U, "the compose runs");
	check(memcmp(held_blk, plane_mem, mock_snap.held_bytes) == 0,
	      "the held block holds the decoder planes, tightly packed");
	check(st_y(32U, 16U) == 200U && held_blk[16U * 720U + 32U] == 90U,
	      "the capture is taken before the layer is blended");

	/* A window move: the session commits a fresh snapshot without capture. */
	commit_bits = 0U;
	mock_snap.flags &= ~SDK_MEDIA_LAYER_SNAP_CAPTURE;
	memset(held_blk, 0xee, mock_snap.held_bytes);
	set_overlay_rect(720U, 576U, 1440U, 8, 8, 720U, 576U);
	commit_calls = 0U;
	overlay_main_poll(&vs);
	check(commit_calls == 1U && last_compose.layer == 0U,
	      "a window move commits again, with no capture");
	check(run_last_compose() == 0U, "the recompose runs");
	check_unit_rect(32U, 16U, UNIT_W, UNIT_H, 90U,
	                "the recompose still draws the unit");
	check(held_blk[0] == 0xeeU && held_blk[5000] == 0xeeU,
	      "the recompose does not capture again");
	hw_present = 0;
}

/* REFRESH of a held still with a highlight: the compose packs the held copy,
 * not the decoder's frame, and recolours the highlight rectangle. */
static void test_layer_held_source(void)
{
	unsigned x;
	uint32_t bytes;

	reset();
	hw_present = 1;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 1024U, 576U);
	/* The decoder has moved on to an interlaced film picture. */
	make_frame(720U, 576U, 1, SDK_VIDEO_PICTURE_FLAG_TFF);
	make_layer(720U, 576U, 32U, 16U, 720U, 576U,
	           SDK_MEDIA_LAYER_SNAP_HELD_SOURCE |
	           SDK_MEDIA_LAYER_SNAP_HIGHLIGHT);
	mock_snap.highlight.x0 = 32U;
	mock_snap.highlight.x1 = 39U;
	mock_snap.highlight.y0 = 16U;
	mock_snap.highlight.y1 = 23U;
	mock_snap.highlight.colcon = (0x0020UL << 16) | 0xFFF0UL;
	bytes = mock_snap.held_bytes;
	memset(held_blk, 60U, 720U * 576U);
	memset(held_blk + 720U * 576U, 100U, bytes - 720U * 576U);
	memset(held_blk + 720U * 576U + 360U * 288U, 150U, 360U * 288U);
	commit_bits = SDK_MEDIA_LAYER_SNAP_HELD_SOURCE;
	present_frame(36U);
	check(last_compose.layer == SDK_MEDIA_LAYER_SNAP_HELD_SOURCE &&
	      last_compose.variant == 0xfeU,
	      "a held source packs plain, whatever the decoder frame says");
	check(run_last_compose() == 0U, "the compose runs");
	check(st_y(5U, 5U) == 60U && st_cb(4U, 5U) == 100U &&
	      st_cr(4U, 5U) == 150U,
	      "the picture is built from the held block");
	for (x = 32U; x < 40U; x++)
		check(st_y(x, 18U) == 50U &&
		      ((x & 1U) != 0U || (st_cb(x, 18U) == 200U &&
		                          st_cr(x, 18U) == 60U)),
		      "the highlight recolours its rectangle");
	for (x = 40U; x < 48U; x++)
		check(st_y(x, 18U) == 200U, "the unit keeps its colours elsewhere");
	check(shown_flags == (SDK_MEDIA_LAYER_SHOWN_UNIT |
	                      SDK_MEDIA_LAYER_SHOWN_HIGHLIGHT),
	      "the unit and the highlight are reported");
	hw_present = 0;
}

/* A unit state is decoded once per serial; a new serial decodes again. */
static void test_layer_decode_cache(void)
{
	reset();
	hw_present = 1;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 720U, 576U);
	make_frame(720U, 576U, 0, SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE);
	make_layer(720U, 576U, 32U, 16U, 720U, 576U, 0U);
	present_frame(37U);
	check(run_last_compose() == 0U && st_y(33U, 17U) == 200U,
	      "the first compose decodes and draws");

	/* Damage the unit behind the cache: the same serial still draws. */
	memset(unit_blk + 4, 0x11, 8U);
	check(run_last_compose() == 0U && st_y(33U, 17U) == 200U &&
	      shown_flags == SDK_MEDIA_LAYER_SHOWN_UNIT,
	      "the same unit and state are not decoded again");

	/* The same bytes under a new serial are decoded: now bad data. */
	mock_snap.unit_serial++;
	check(run_last_compose() == 0U && st_y(33U, 17U) == 90U &&
	      shown_flags == 0U,
	      "a new serial decodes again, and bad data draws nothing");
	hw_present = 0;
}

static void reset(void)
{
	memset(&vs, 0, sizeof(vs));
	vs.framebuffer = (uint32_t *)(uintptr_t)FRAMEBUFFER_ADDRESS;
	vs.colormode = MNTVA_COLOR_32BIT;
	vs.vmode_hsize = 640U;
	vs.vmode_hdiv = 1U;
	vs.vmode_vdma_rows = 480U;
	overlay_amiga_reset(&vs);
	/* The reset hides the overlay until the driver enables it again. */
	vs.card_feature_enabled[CARD_FEATURE_VIDEO_OVERLAY] = 1U;
	released_count = 0U;
	dropped_count = 0U;
	retired_count = 0U;
	mock_closed_session = 0U;
	retired_ok = 0;
	commit_calls = 0U;
	commit_bits = 0U;
	shown_calls = 0U;
	enqueue_ok = 1;
	enqueued = 0U;
	memset(&last_compose, 0, sizeof(last_compose));
	memset(&mock_snap, 0, sizeof(mock_snap));
	mock_direct_frame_valid = 0;
}

/* ---- P96 planar 4:2:0 source --------------------------------------------- */

#define PLANAR_W 64U
#define PLANAR_H 32U
#define PLANAR_PITCH 80U

/* One vblank as the ISR and the main loop run it; core 1 runs what it queues. */
static void planar_vblank(void)
{
	unsigned before = enqueued;

	overlay_vblank_rearm();
	(void)overlay_present_bufpos(&vs);
	overlay_vblank_cache_flushed();
	overlay_main_poll(&vs);
	if (enqueued != before)
		complete_compose(overlay_run_compose(&last_compose));
}

static uint32_t set_planar(uint32_t y, uint32_t cb, uint32_t cr, uint16_t w,
                           uint16_t h, uint16_t pitch, uint16_t dst_w,
                           uint16_t dst_h)
{
	struct GFXData data;

	memset(&data, 0, sizeof(data));
	data.offset[1] = y;
	data.u32_user[2] = cb;
	data.u32_user[3] = cr;
	data.pitch[1] = pitch;
	data.x[1] = dst_w;
	data.y[1] = dst_h;
	data.x[2] = w;
	data.y[2] = h;
	data.user[0] = 2U;
	data.u8_user[GFXDATA_U8_YUV_VARIANT] = OVERLAY_SOURCE_YUV420P;
	overlay_handle_op(&vs, &data);
	return data.u32_user[0];
}

/* The scanned YUY2 pixel holds the picture's luma and chroma: planes with
 * separate addresses and a padded pitch, and values that differ per sample. */
static int planar_matches(uint8_t seed)
{
	const uint8_t *scan = (const uint8_t *)(uintptr_t)hw_addr;
	unsigned x, y;

	for (y = 0U; y < PLANAR_H; y++)
		for (x = 0U; x < PLANAR_W; x++) {
			const uint8_t *p = scan + y * hw_pitch + 4U * (x / 2U);

			if (p[2U * (x & 1U)] != (uint8_t)(seed + 3U * x + 7U * y) ||
			    p[1] != (uint8_t)(seed + 5U * (x / 2U) + 11U * (y / 2U)) ||
			    p[3] != (uint8_t)(seed + 13U * (x / 2U) + 2U * (y / 2U)))
				return 0;
		}
	return 1;
}

static void planar_fill(uint8_t *vram, uint32_t cb, uint32_t cr, uint8_t seed)
{
	unsigned x, y;

	memset(vram, 0xee, 16384U);
	for (y = 0U; y < PLANAR_H; y++)
		for (x = 0U; x < PLANAR_W; x++) {
			vram[y * PLANAR_PITCH + x] = (uint8_t)(seed + 3U * x + 7U * y);
			vram[cb + y / 2U * (PLANAR_PITCH / 2U) + x / 2U] =
				(uint8_t)(seed + 5U * (x / 2U) + 11U * (y / 2U));
			vram[cr + y / 2U * (PLANAR_PITCH / 2U) + x / 2U] =
				(uint8_t)(seed + 13U * (x / 2U) + 2U * (y / 2U));
		}
}

static void test_planar_source(void)
{
	/* P96 aligns each chroma plane, so there is a gap before it. */
	const uint32_t cb = PLANAR_PITCH * PLANAR_H + 16U;
	const uint32_t cr = cb + PLANAR_PITCH / 2U * (PLANAR_H / 2U) + 16U;
	uint8_t *vram = mmap((void *)(uintptr_t)(FRAMEBUFFER_ADDRESS + 0x1000000U),
	                     16384U, PROT_READ | PROT_WRITE,
	                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
	                     -1, 0);
	const uint32_t base = 0x1000000U;
	const uint32_t normal = FRAMEBUFFER_ADDRESS;
	unsigned i, starts;

	check(vram != MAP_FAILED, "card memory for the planes is mapped");
	if (vram == MAP_FAILED)
		return;
	reset();
	real_surfaces = 1;
	hw_present = 1;
	planar_fill(vram, cb, cr, 1U);
	starts = hw_starts;
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U,
	      "a planar source is accepted");
	check(hw_starts == starts, "the plane waits for the first packed frame");
	for (i = 0U; i < 3U; i++)
		planar_vblank();
	check(hw_starts == starts + 1U && hw_src_w == PLANAR_W &&
	      hw_src_h == PLANAR_H && hw_pitch == 2U * PLANAR_W &&
	      planar_matches(1U), "the packed planes start the plane");
	check(commit_calls == 0U && released_count == 0U && dropped_count == 0U,
	      "a planar source involves no media session");

	/* The application draws the next picture without telling the card. */
	planar_fill(vram, cb, cr, 90U);
	for (i = 0U; i < 5U; i++)
		planar_vblank();
	check(planar_matches(90U), "a new picture is packed and shown");

	/* Moving the window keeps the picture instead of blanking it. */
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, 2U * PLANAR_W, 2U * PLANAR_H) == 0U &&
	      hw_dst_w == 2 * (int)PLANAR_W && planar_matches(90U),
	      "a resized window keeps showing the picture");

	/* A media session takes over and hands the window back. */
	mock_direct_frame_valid = 0;
	present_frame(17U);
	check(last_compose.src_addr == 17U, "a media session's frame is packed");
	overlay_video_session_closed(17U);
	planar_fill(vram, cb, cr, 40U);
	for (i = 0U; i < 6U; i++)
		planar_vblank();
	check(last_compose.src_addr == 0U && planar_matches(40U),
	      "the P96 planes return after the session closes");

	/* A small window gets the half-size pack, a smaller one the software
	 * compositor. */
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, 30U, 16U) == 0U, "small window accepted");
	for (i = 0U; i < 5U; i++)
		planar_vblank();
	check(last_compose.variant == 0xfdU && hw_src_w == PLANAR_W / 2U &&
	      hw_src_h == PLANAR_H / 2U,
	      "a small window scans the half-size pack");
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, 16U, 8U) == 0U, "tiny window accepted");
	planar_vblank();
	check(last_compose.variant == 0xffU && last_compose.src_addr == 0U,
	      "a tiny window is composited in software");

	/* Back to the native plane while the desktop scans one RGB shadow: no
	 * pack until the vblank that moves it off. */
	(void)overlay_present_bufpos(&vs);
	check(overlay_scanout_active(), "the software path is on show");
	i = enqueued;
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "enlarged");
	overlay_main_poll(&vs);
	check(enqueued == i, "no pack into a shadow the desktop still scans");
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, 16U, 8U) == 0U, "shrunk again at once");
	overlay_main_poll(&vs);
	check(enqueued == i, "nor a software compose into it");
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "enlarged");
	for (i = 0U; i < 5U; i++)
		planar_vblank();
	check(planar_matches(40U), "the native plane takes over again");

	/* A screen split hides the overlay and goes away without a SET. The
	 * software path must not show a packed frame as an RGB screen. */
	planar_vblank();
	planar_vblank();
	vs.split_pos = 100;
	check(overlay_present_bufpos(&vs) == normal, "hidden while split");
	vs.split_pos = 0;
	check(overlay_present_bufpos(&vs) == normal,
	      "no packed frame is shown as an RGB screen");
	/* The same with the pack still running on core 1. */
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "set again");
	(void)overlay_present_bufpos(&vs);
	overlay_main_poll(&vs);
	check(last_compose.variant == 0xfeU, "a pack is running");
	vs.split_pos = 100;
	(void)overlay_present_bufpos(&vs);
	vs.split_pos = 0;
	complete_compose(SDK_STATUS_OK);
	check(overlay_present_bufpos(&vs) == normal,
	      "a pack that finished late is dropped");

	/* A paused media session gets a software compose after the split. */
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "set again");
	present_frame(18U);
	(void)overlay_present_bufpos(&vs);
	overlay_main_poll(&vs);
	i = enqueued;
	vs.split_pos = 100;
	(void)overlay_present_bufpos(&vs);
	vs.split_pos = 0;
	(void)overlay_present_bufpos(&vs);
	overlay_main_poll(&vs);
	check(enqueued == i + 1U && last_compose.variant == 0xffU &&
	      last_compose.src_addr == 18U, "the paused picture is composed again");
	complete_compose(SDK_STATUS_OK);
	stop_overlay();
	overlay_main_poll(&vs);
	(void)overlay_present_bufpos(&vs);
	overlay_main_poll(&vs);

	/* The same when the split begins while the pack is being queued. */
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "set again");
	check(overlay_video_frame_ready(19U) == 1, "frame accepted");
	split_in_enqueue = 1;
	overlay_main_poll(&vs);
	check(last_compose.variant == 0xfeU, "the pack was queued");
	complete_compose(SDK_STATUS_OK);
	vs.split_pos = 0;
	(void)overlay_present_bufpos(&vs);
	overlay_main_poll(&vs);
	check(last_compose.variant == 0xffU && last_compose.src_addr == 19U,
	      "the refused pack is replaced by a software compose");
	complete_compose(SDK_STATUS_OK);
	stop_overlay();
	overlay_main_poll(&vs);
	(void)overlay_present_bufpos(&vs);
	overlay_main_poll(&vs);

	/* A new desktop pitch without a SET: nothing reads the old layout. */
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "set again");
	for (i = 0U; i < 4U; i++)
		planar_vblank();
	(void)overlay_present_bufpos(&vs);
	vs.framebuffer_pan_width = 1024U;
	(void)overlay_present_bufpos(&vs);
	i = enqueued;
	overlay_main_poll(&vs);
	check(enqueued == i, "a stale mode composes nothing");
	vs.framebuffer_pan_width = 0U;

	/* A media session's frame that arrives while the planes are packed is
	 * still queued, and so released, when the mode goes stale meanwhile. */
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "set again");
	overlay_vblank_rearm();
	(void)overlay_present_bufpos(&vs);
	overlay_main_poll(&vs);
	check(last_compose.src_addr == 0U && last_compose.variant == 0xfeU,
	      "a pack of the planes is running");
	i = enqueued;
	released_count = 0U;
	check(overlay_video_frame_ready(20U) == 1, "frame accepted");
	vs.framebuffer_pan_width = 1024U;
	(void)overlay_present_bufpos(&vs);
	complete_compose(SDK_STATUS_OK);
	overlay_main_poll(&vs);
	check(enqueued == i + 1U && released_count == 1U,
	      "the session's frame is released");
	complete_compose(SDK_STATUS_OK);
	vs.framebuffer_pan_width = 0U;
	stop_overlay();
	overlay_main_poll(&vs);
	(void)overlay_present_bufpos(&vs);
	overlay_main_poll(&vs);

	/* A new desktop pitch changes the staging size: the plane stops before
	 * its buffers are freed. */
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "set again");
	for (i = 0U; i < 5U; i++)
		planar_vblank();
	check(hw_running, "the plane runs");
	overlay_vblank_rearm();
	freed_while_running = 0;
	vs.framebuffer_pan_width = 1024U;
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "new pitch");
	check(!freed_while_running, "no buffer is freed under the plane");
	vs.framebuffer_pan_width = 0U;
	stop_overlay();
	overlay_main_poll(&vs);

	/* A source too wide for the plane at full size runs at half size, and
	 * leaves the plane when its window grows to need the full size. */
	check(set_planar(base, base + 0x200000U, base + 0x280000U, 2592U, 240U,
	                 2592U, 1296U, 120U) == 0U, "wide source, small window");
	for (i = 0U; i < 3U; i++)
		overlay_main_poll(&vs);
	check(last_compose.variant == 0xfdU, "packed at half size");
	complete_compose(SDK_STATUS_OK);
	(void)overlay_present_bufpos(&vs);
	overlay_vblank_cache_flushed();
	overlay_vblank_rearm();
	check(hw_running && hw_src_w == 1296U, "scanned at half size");
	check(set_planar(base, base + 0x200000U, base + 0x280000U, 2592U, 240U,
	                 2592U, 1800U, 240U) == 0U && !hw_running,
	      "too wide at full size: the software compositor takes it");
	stop_overlay();
	overlay_main_poll(&vs);

	/* OFF while a half-size frame waits for its hand-off, with a vblank
	 * arriving in the middle: the plane stays off. */
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) == 0U, "set again");
	for (i = 0U; i < 5U; i++)
		planar_vblank();
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, 30U, 16U) == 0U, "small window");
	for (i = 0U; i < 8U && last_compose.variant != 0xfdU; i++) {
		overlay_vblank_rearm();
		(void)overlay_present_bufpos(&vs);
		overlay_vblank_cache_flushed();
		overlay_main_poll(&vs);
		if (last_compose.variant != 0xfdU)
			complete_compose(SDK_STATUS_OK);
	}
	check(last_compose.variant == 0xfdU, "a half-size pack is queued");
	complete_compose(overlay_run_compose(&last_compose));
	(void)overlay_present_bufpos(&vs);
	overlay_vblank_cache_flushed();
	vblank_in_stop = 1;
	vblank_scanout = 0U;
	stop_overlay();
	check(vblank_scanout == normal && !hw_running,
	      "a vblank during OFF does not start the plane again");

	/* Nothing packs the planes without core 1. */
	core1_available = 0;
	check(set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, PLANAR_W, PLANAR_H) != 0U,
	      "a planar source is refused without core 1");
	core1_available = 1;

	/* Refusals: odd size, a luma pitch below the width, a chroma plane that
	 * ends outside card memory, and a layout this firmware does not know. */
	reset();
	check(set_planar(base, base + cb, base + cr, PLANAR_W - 1U, PLANAR_H,
	                 PLANAR_PITCH, 64U, 32U) != 0U &&
	      set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H - 1U,
	                 PLANAR_PITCH, 64U, 32U) != 0U &&
	      set_planar(base, base + cb, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_W - 2U, 64U, 32U) != 0U,
	      "a bad planar geometry is refused");
	i = HOST_VISIBLE_HEAP_END - FRAMEBUFFER_ADDRESS;
	check(set_planar(base, i - 8U, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, 64U, 32U) != 0U &&
	      set_planar(base, base + cb, i - 8U, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, 64U, 32U) != 0U &&
	      set_planar(base, 0xfffffff0U, base + cr, PLANAR_W, PLANAR_H,
	                 PLANAR_PITCH, 64U, 32U) != 0U,
	      "a chroma plane outside card memory is refused");
	real_surfaces = 0;
	hw_present = 0;
}

/* Every refresh can show a new picture, and each is in DDR before the plane
 * scans it. The packed buffer is never the one on show. */
static void test_full_rate(void)
{
	unsigned i, swaps, late = 0U, dirty = 0U, reused = 0U;

	reset();
	real_surfaces = 1;
	hw_present = 1;
	set_overlay_rect(720U, 576U, 1440U, 0, 0, 720U, 576U);
	make_frame(720U, 576U, 0, SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE);
	present_frame(51U);
	swaps = hw_buffer_swaps;
	for (i = 0U; i < 10U; i++) {
		check(overlay_video_frame_ready(51U) == 1, "frame accepted");
		overlay_main_poll(&vs);
		if (last_compose.dst_addr == hw_addr)
			reused++;
		cleaned_addr = 0U;
		complete_compose(overlay_run_compose(&last_compose));
		if (cleaned_addr != last_compose.dst_addr ||
		    cleaned_bytes != 1440U * 576U)
			dirty++;
		(void)overlay_present_bufpos(&vs);
		overlay_vblank_rearm();
		overlay_vblank_cache_flushed();
		if (hw_addr != last_compose.dst_addr)
			late++;
	}
	check(hw_buffer_swaps == swaps + 10U && late == 0U,
	      "each refresh shows the picture packed before it");
	check(dirty == 0U, "a packed picture is written back before it is shown");
	check(reused == 0U, "the buffer on show is never packed into");
	stop_overlay();
	real_surfaces = 0;
	hw_present = 0;
}

int main(void)
{
	/* The normal path: the poll queues the compose, then releases. */
	reset();
	set_overlay(1);
	check(overlay_video_frame_ready(7U) == 1, "frame accepted");
	check(released_count == 0U, "held until the compose is queued");
	overlay_main_poll(&vs);
	check(enqueued == 1U && released_count == 1U && released[0] == 7U,
	      "compose queued, then frame released");

	/* The window closes after PRESENT but before the poll. */
	reset();
	set_overlay(1);
	check(overlay_video_frame_ready(7U) == 1, "frame accepted");
	stop_overlay();
	check(enqueued == 0U && dropped_count == 1U && released_count == 0U &&
	      commit_calls == 0U,
	      "closing the overlay drops the pending frame without a compose");

	/* The window is hidden (fullscreen toggle) before the poll. */
	reset();
	set_overlay(1);
	check(overlay_video_frame_ready(9U) == 1, "frame accepted");
	set_overlay(0);
	check(enqueued == 0U && dropped_count == 1U && released_count == 0U &&
	      commit_calls == 0U,
	      "hiding the overlay drops the pending frame without a compose");
	overlay_main_poll(&vs);
	check(enqueued == 0U, "a hidden overlay composes nothing");
	check(overlay_video_frame_ready(9U) == 0,
	      "a hidden overlay refuses new frames");

	/* A geometry change that keeps the overlay visible keeps the frame. */
	reset();
	set_overlay(1);
	check(overlay_video_frame_ready(5U) == 1, "frame accepted");
	set_overlay(1);
	check(released_count == 0U, "a visible re-SET keeps the frame pending");
	overlay_main_poll(&vs);
	check(enqueued == 1U && released_count == 1U && released[0] == 5U,
	      "the re-SET overlay composes and releases");

	test_large_frames_scan_half_size();
	test_interlace_blend_variant();
	test_downscaled_window_stays_composited();
	test_commit_order();
	test_compose_retirement();
	test_drop_refresh_without_source();
	test_layer_plain_pack();
	test_layer_half_pack();
	test_layer_deinterlace_pack();
	test_layer_filtered_plain_pack();
	test_layer_filtered_half_pack();
	test_layer_filtered_deinterlace_pack();
	test_layer_software_compositor();
	test_layer_capture_and_recompose();
	test_layer_held_source();
	test_layer_decode_cache();
	test_planar_source();
	test_full_rate();

	if (failures) {
		fprintf(stderr, "overlay_present_test: %d failure(s)\n", failures);
		return 1;
	}
	printf("overlay_present_test: all checks passed\n");
	return 0;
}
