/*
 * MNT ZZ9000 Amiga Graphics and ARM Coprocessor Card Operating System
 * (ZZ9000OS)
 *
 * P96 video window (PIP) overlay. Packed-YUV windows with a visible screen
 * intersection use the native PL overlay plane, including bilinear
 * scaling and clipping. Unsupported geometries retain the software shadow
 * compositor. SDK planar video frames are packed into two staging buffers
 * and handed to the same PL plane at vblank.
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <string.h>
#include "xil_cache.h"
#include "xil_cache_l.h"
#include "overlay.h"
#include "overlay_color.h"
#include "overlay_hw.h"
#include "overlay_schedule.h"
#include "l2_maint.h"
#include "memorymap.h"
#include "surface_allocator.h"
#include "sdk_mailbox.h"
#include "sdk_media_profile.h"
#include "sdk_media_layer.h"
#include "sdk_media_session.h"
#include "sdk_smp_lock.h"
#include "sdk_image_stream.h"
#include "sdk_video_stream.h"
#include "sdk_video_yuy2.h"
#include "scheduler.h"
#include "video_vdma.h"

/* taskq_enqueue truncates a payload longer than a task's parameter bytes
 * without a word, so the compose parameters must fit. */
typedef char overlay_compose_params_fit
	[sizeof(struct overlay_compose_params) <= TASKQ_OP_PARAM_BYTES ? 1 : -1];

enum overlay_status {
	OVERLAY_STATUS_OK = 0,
	OVERLAY_STATUS_BAD_PARAMS = 1,
	OVERLAY_STATUS_NO_MEMORY = 2,
};

static struct {
	volatile uint8_t configured;
	volatile uint8_t active;
	volatile uint8_t hw_active;
	uint8_t key_enabled;
	uint8_t variant;

	/* mode snapshot at SET time; the overlay hides on any mismatch */
	uint32_t snap_hsize, snap_vsize;
	uint32_t snap_rows;         /* scanned rows = vsize / vdiv */
	uint32_t snap_stride;       /* scanout stride in bytes */
	int snap_colormode;

	uint32_t src_addr;
	uint16_t src_pitch, src_w, src_h;
	int16_t dst_x, dst_y, dst_w, dst_h;
	uint32_t key_native;

	/* P96 source in YUV420P: src_addr is its Y plane. The PL plane only
	 * reads packed YUV, so core 1 packs the planes into staging like an
	 * SDK session's frames, and src_pitch is the staging pitch. */
	uint8_t planar;
	uint16_t luma_pitch;
	uint32_t cb_addr, cr_addr;

	uint32_t shadow[2];
	uint8_t shadow_div[2];      /* size divisor of the frame packed in each */
	uint32_t shadow_size;
	volatile int8_t front;      /* shadow being scanned, -1 none */
	volatile int8_t ready_idx;  /* completed shadow awaiting present */
	volatile uint8_t compose_request;   /* set in ISR, cleared by poll */
	volatile uint8_t compose_in_flight; /* core-0 main-loop owned */
	volatile uint8_t free_pending;
	volatile uint8_t discard_stale;     /* drop the next published frame */
	volatile uint8_t presenting;        /* ISR: scanout is on a shadow */
	volatile uint8_t mode_stale;        /* mode left the snapshot: latch
	                                     * hidden until a fresh SET (P96
	                                     * reallocates bitmaps across
	                                     * mode switches) */
	uint8_t compose_target;
	uint8_t compose_packed;    /* the queued job packs YUV for the plane */
	uint32_t compose_session;  /* direct session of the queued job, or zero */
	uint32_t direct_session;
	uint32_t image_session;     /* last SDK animation presented to the PIP */
	uint32_t hw_generation;
	uint32_t hw_scan_addr;
	uint8_t hw_scan_div;        /* divisor the VDMA geometry was set for;
	                             * 0: the plane waits for its first frame */
	volatile uint8_t hw_restore_pending;
	uint32_t hw_handoff_addr;
	struct overlay_schedule_state schedule;
} ov;

extern uint8_t stride_div;
static int overlay_copy_image_canvas(uint32_t session);

/* The P96 YUV420P picture the queued compose reads. Core 0 writes it right
 * before the enqueue, and only one compose is in flight, so core 1 never
 * sees it change. */
static struct SDKVideoDecodedFrame ov_host_frame;

/* Divisor of the frame held at `addr`: what was packed into that staging
 * buffer, recorded when its compose was queued. It must not be derived
 * from the session state, which changes (a session closing) while the
 * VDMA is still scanning the last frame. The P96 source bitmap is always
 * full size. */
static uint8_t overlay_scan_divisor(uint32_t addr)
{
	if (addr == ov.shadow[0] && ov.shadow_div[0] != 0U)
		return ov.shadow_div[0];
	if (addr == ov.shadow[1] && ov.shadow_div[1] != 0U)
		return ov.shadow_div[1];
	return 1U;
}

/* Last native-plane (re)program, printed from the main poll: a reprogram
 * can run in the vblank ISR, where a UART line would delay the handoff. */
static volatile struct {
	uint32_t addr;
	uint32_t gen;
	uint16_t w, h;
	uint8_t div;
	uint8_t ok;
	uint8_t pending;
} ov_program_log;

/* (Re)start the native overlay on `addr` with the geometry of the frame
 * held there. */
static int overlay_hw_program(uint32_t addr)
{
	uint8_t div = overlay_scan_divisor(addr);
	int ok;

	ov.hw_generation++;
	if (ov.hw_generation == 0U)
		ov.hw_generation = 1U;
	ok = overlay_hw_start_scaled(addr, ov.src_pitch,
	        (uint16_t)(ov.src_w / div), (uint16_t)(ov.src_h / div),
	        ov.dst_x, ov.dst_y, (uint16_t)ov.dst_w, (uint16_t)ov.dst_h,
	        ov.variant,
	        overlay_key_to_rgb(ov.key_native, ov.snap_colormode),
	        ov.key_enabled, ov.hw_generation);
	ov_program_log.addr = addr;
	ov_program_log.gen = ov.hw_generation;
	ov_program_log.w = (uint16_t)(ov.src_w / div);
	ov_program_log.h = (uint16_t)(ov.src_h / div);
	ov_program_log.div = div;
	ov_program_log.ok = ok ? 1U : 0U;
	ov_program_log.pending = 1U;
	if (!ok)
		return 0;
	ov.hw_scan_addr = addr;
	ov.hw_scan_div = div;
	return 1;
}

static void overlay_free_shadows(void)
{
	for (int i = 0; i < 2; i++) {
		if (ov.shadow[i]) {
			surface_allocator_free(ov.shadow[i]);
			ov.shadow[i] = 0;
			ov.shadow_div[i] = 0U;
		}
	}
	ov.shadow_size = 0;
}

/* Amiga reset: the legacy surface heap was just reinitialized, so the
 * shadow addresses are no longer ours - drop ALL overlay state without
 * touching the allocator. A compose still in flight may scribble into
 * the freshly reset heap once; the first P96 allocations happen
 * seconds later (driver boot), long after it retires. */
void overlay_amiga_reset(struct ZZ_VIDEO_STATE *vs)
{
	ov.configured = 0;
	ov.hw_active = 0;
	overlay_hw_stop();
	ov.active = 0;
	ov.compose_request = 0;
	ov.free_pending = 0;
	ov.front = -1;
	ov.ready_idx = -1;
	ov.shadow[0] = 0;
	ov.shadow[1] = 0;
	ov.shadow_div[0] = 0U;
	ov.shadow_div[1] = 0U;
	ov.shadow_size = 0;
	/* Mailbox reinit quiesces these jobs and drops their completions. A
	 * discarded marker or owner from that lifetime cannot be reused. */
	ov.discard_stale = 0;
	ov.compose_in_flight = 0;
	ov.compose_session = 0U;
	ov.presenting = 0; /* the reset path reprograms the scanout */
	ov.mode_stale = 0;
	ov.hw_restore_pending = 0;
	ov.hw_handoff_addr = 0U;
	overlay_schedule_reset(&ov.schedule);
	ov.direct_session = 0U;
	ov.image_session = 0U;
	ov.hw_scan_addr = 0U;
	vs->card_feature_enabled[CARD_FEATURE_VIDEO_OVERLAY] = 0;
}

/* A media session's PRESENT stays pending until overlay_main_poll queues
 * its compose, and the session cannot decode, discard or close meanwhile.
 * When the overlay is closed or hidden first (a window closing, the
 * fullscreen toggle), that compose never comes: release the frame instead.
 * Nothing reads the decoder planes without a queued compose, and any compose
 * already queued runs ahead of the next decode on core 1. */
static void overlay_release_direct_present(void)
{
	if (ov.direct_session != 0U)
		sdk_media_session_present_dropped(ov.direct_session);
}

static void overlay_stop(void)
{
	overlay_release_direct_present();
	/* Before the hardware stops: a vblank between the two would take a
	 * pending hand-off and start the plane again on a buffer about to be
	 * freed. */
	ov.configured = 0;
	ov.hw_active = 0;
	overlay_hw_stop();
	if (ov.compose_in_flight)
		ov.discard_stale = 1;
	ov.active = 0;
	ov.compose_request = 0;
	ov.front = -1;
	ov.ready_idx = -1;
	overlay_schedule_reset(&ov.schedule);
	ov.direct_session = 0U;
	ov.hw_scan_addr = 0U;
	ov.hw_restore_pending = 0;
	ov.hw_handoff_addr = 0U;
	/* always deferred: core 1 may still be composing into a shadow,
	 * and the VDMA keeps scanning the presented one until the next
	 * vblank repoints it - the poll frees once both have moved on */
	if (ov.shadow_size)
		ov.free_pending = 1;
}

/* Source bitmaps are at most this large in the driver; the bound also keeps
 * the packed pitch of a planar one inside 16 bits. */
#define OVERLAY_PLANAR_MAX_DIM 4096U

/* A plane of `rows` rows lies inside the VRAM the host can allocate. The
 * product fits (65535 * 65535 < 2^32); `addr` itself can have wrapped below
 * the window, and addr + span could wrap past its end. */
static int overlay_plane_in_vram(uint32_t addr, uint32_t pitch, uint32_t rows)
{
	return addr >= (uint32_t)FRAMEBUFFER_ADDRESS &&
	       addr < (uint32_t)HOST_VISIBLE_HEAP_END &&
	       pitch * rows <= (uint32_t)HOST_VISIBLE_HEAP_END - addr;
}

/* The native plane scans frames core 1 packed, not the P96 bitmap. */
static int overlay_staged(void)
{
	return ov.planar || ov.direct_session != 0U;
}

void overlay_handle_op(struct ZZ_VIDEO_STATE *vs, struct GFXData *data)
{
	uint32_t status = OVERLAY_STATUS_OK;

	if (data->u8_user[GFXDATA_U8_OVERLAY_SUBCMD] == OVERLAY_SUBCMD_OFF) {
		overlay_stop();
		data->u32_user[0] = 0;
		SWAP32(data->u32_user[0]);
		return;
	}

	uint32_t src_addr = (uint32_t)vs->framebuffer + data->offset[1];
	uint16_t src_pitch = data->pitch[1];
	int16_t dst_x = (int16_t)data->x[0];
	int16_t dst_y = (int16_t)data->y[0];
	int16_t dst_w = (int16_t)data->x[1];
	int16_t dst_h = (int16_t)data->y[1];
	uint16_t src_w = data->x[2];
	uint16_t src_h = data->y[2];
	uint16_t flags = data->user[0];
	uint8_t variant = data->u8_user[GFXDATA_U8_YUV_VARIANT];

	int planar = variant == OVERLAY_SOURCE_YUV420P;
	uint32_t cb_addr = 0U, cr_addr = 0U;

	uint32_t rows = vs->vmode_vdma_rows;
	uint32_t stride = video_vdma_stride_bytes(vs->vmode_hsize,
			vs->vmode_hdiv, vs->framebuffer_pan_width, stride_div);

	if (planar) {
		cb_addr = (uint32_t)vs->framebuffer + data->u32_user[2];
		cr_addr = (uint32_t)vs->framebuffer + data->u32_user[3];
	}

	/* scalemode folds a scan-double divide into hdiv/vdiv; the
	 * compositor only understands plain progressive RTG modes. The
	 * screen depth must be convertible (no YUV->pen for 8-bit CLUT):
	 * rejecting here fails the PIP open cleanly instead of opening an
	 * invisible overlay. Source rows must hold whole 4-byte
	 * macropixels - an odd width still reads the full last one.
	 * The dest rect is only required when ACTIVATING: P96 creates the
	 * feature before the window geometry exists (captured logs show no
	 * FA_Left/Top/Width/Height at CreateFeature) and sends the rect
	 * with the activating SetFeatureAttrs. */
	int activating = (flags & 2) != 0;
	if (!src_w || !src_h ||
	    (activating && (dst_w < 1 || dst_h < 1)) ||
	    (!planar && variant >= YUV422_VARIANT_NUM) ||
	    vs->scalemode != 0 ||
	    (vs->colormode != MNTVA_COLOR_32BIT &&
	     vs->colormode != MNTVA_COLOR_16BIT565 &&
	     vs->colormode != MNTVA_COLOR_15BIT) ||
	    !rows || !stride ||
	    (!planar && src_pitch < (((uint32_t)src_w + 1) / 2) * 4) ||
	    /* the range spans all card VRAM the driver can hand out: the
	     * source comes from P96's own pool (the board window, low)
	     * when rtg.library's constructor made it, or from the legacy
	     * surface heap (high) via the ZZ AllocBitMap hook. */
	    !overlay_plane_in_vram(src_addr, src_pitch, src_h) ||
	    /* P96 only makes 4:2:0 bitmaps of even width and height */
	    (planar &&
	     (!scheduler_core1_available() || /* nothing would pack it */
	      ((src_w | src_h | src_pitch) & 1U) != 0U || src_pitch < src_w ||
	      src_w > OVERLAY_PLANAR_MAX_DIM || src_h > OVERLAY_PLANAR_MAX_DIM ||
	      !overlay_plane_in_vram(cb_addr, src_pitch / 2U, src_h / 2U) ||
	      !overlay_plane_in_vram(cr_addr, src_pitch / 2U, src_h / 2U)))) {
		printf("[overlay] SET rejected: src %ux%u pitch %u dst %dx%d "
		       "act %d variant %u scale %d cm %d rows %lu stride %lu\n",
		       src_w, src_h, src_pitch, dst_w, dst_h, activating,
		       variant, vs->scalemode, vs->colormode,
		       (unsigned long)rows, (unsigned long)stride);
		status = OVERLAY_STATUS_BAD_PARAMS;
		goto out;
	}

	uint16_t luma_pitch = src_pitch;
	if (planar) {
		src_pitch = (uint16_t)(((src_w + 15U) & ~15U) * 2U);
		variant = YUV422_VARIANT_CGX;
	}

	uint32_t need = overlay_buffer_bytes(stride, rows, src_pitch, src_h);
	if (ov.free_pending) {
		if (need == ov.shadow_size) {
			/* re-open while the previous overlay's deferred free is
			 * still pending: reclaim the buffers (the free is no
			 * longer wanted) and drop whatever the still-running
			 * compose publishes - it used the old parameters and
			 * possibly a freed source bitmap */
			ov.free_pending = 0;
			if (ov.compose_in_flight)
				ov.discard_stale = 1;
		} else {
			/* wrong size and the old compose still owns the buffers;
			 * refuse - the driver fails/retries the open cleanly */
			status = OVERLAY_STATUS_NO_MEMORY;
			goto out;
		}
	} else if (need != ov.shadow_size) {
		if (ov.compose_in_flight || ov.presenting) {
			/* the old shadows are still owned by a running compose or
			 * by the scanout (until the next vblank): refuse for now,
			 * a later SET retries once they are quiescent */
			status = OVERLAY_STATUS_NO_MEMORY;
			goto out;
		}
		/* the vblank ISR preempts this handler: make the overlay
		 * unpresentable BEFORE the old shadows are freed, or a
		 * mid-surgery vblank can present a just-freed buffer;
		 * configured is restored below once the state is coherent */
		ov.configured = 0;
		if (ov.hw_active) {
			/* the native plane may be scanning one of them */
			ov.hw_active = 0;
			overlay_hw_stop();
			ov.hw_scan_addr = 0U;
		}
		ov.front = -1;
		ov.ready_idx = -1;
		ov.hw_restore_pending = 0;
		ov.hw_handoff_addr = 0U;
		overlay_free_shadows();
		ov.shadow[0] = surface_allocator_alloc(need);
		ov.shadow[1] = surface_allocator_alloc(need);
		if (!ov.shadow[0] || !ov.shadow[1]) {
			overlay_free_shadows();
			status = OVERLAY_STATUS_NO_MEMORY;
			goto out;
		}
		ov.shadow_size = need;
	}

	ov.src_addr = src_addr;
	ov.src_pitch = src_pitch;
	ov.src_w = src_w;
	ov.src_h = src_h;
	ov.dst_x = dst_x;
	ov.dst_y = dst_y;
	ov.dst_w = dst_w;
	ov.dst_h = dst_h;
	ov.variant = variant;
	ov.planar = planar ? 1U : 0U;
	ov.luma_pitch = luma_pitch;
	ov.cb_addr = cb_addr;
	ov.cr_addr = cr_addr;
	ov.key_enabled = (flags & 1) ? 1 : 0;

	/* The key arrives via the pen convention (unswapped): the raw
	 * little-endian read of the 68k-written ULONG already matches the
	 * in-memory pixel form on 32-bit screens; on 16/15-bit screens the
	 * stored (byte-swapped) u16 sits in the top half. */
	if (vs->colormode == MNTVA_COLOR_32BIT)
		ov.key_native = data->u32_user[1];
	else
		ov.key_native = data->u32_user[1] >> 16;

	ov.snap_hsize = vs->vmode_hsize;
	ov.snap_vsize = vs->vmode_vsize;
	ov.snap_rows = rows;
	ov.snap_stride = stride;
	ov.snap_colormode = vs->colormode;

	ov.configured = 1;
	ov.active = (flags & 2) ? 1 : 0;
	/* a fresh SET re-validated everything against the live mode */
	ov.mode_stale = 0;

	/* Every P96 and cgxvideo client reaches the PL scaler through the existing
	 * driver ABI; no player-specific interface is involved. Keep the software
	 * compositor for rectangles that do not intersect the screen, exceed the
	 * native line fetcher's source bounds, or would need more than the native
	 * plane's 1.5x downscale (overlay_native_fits). What is scanned decides:
	 * a P96 source is scanned at full size, an SDK video session's half-packed
	 * frame at half size, so a >720p frame, or one too large for its window,
	 * still goes native into that window (overlay_session_divisor). A session
	 * binds to the overlay at its first frame, after this SET, but players
	 * begin it first, so an open session means staging frames will be
	 * scanned. A planar P96 source is staged the same way. */
	uint32_t hw_src_addr = ov.src_addr;
	uint8_t scan_div =
		(planar || ov.direct_session != 0U ||
		 sdk_video_stream_active_count() != 0U)
			? overlay_session_divisor(src_w, src_h, dst_w, dst_h)
			: 1U;
	int32_t dst_right = (int32_t)dst_x + dst_w;
	int32_t dst_bottom = (int32_t)dst_y + dst_h;

	if (ov.compose_in_flight)
		ov.discard_stale = 1;
	/* One step for the vblank ISR: with hw_active clear and a packed frame
	 * still in front, it would show that frame as an RGB screen. */
	uint32_t irq_state = smp_local_irq_save();
	uint8_t was_hw_active = ov.hw_active;
	int staged = was_hw_active && ov.front >= 0 &&
		(planar || ov.direct_session != 0U);
	if (staged)
		hw_src_addr = ov.shadow[ov.front];
	ov.hw_restore_pending = 0;
	ov.hw_handoff_addr = 0U;
	ov.hw_active = 0;
	/* The size limits hold for the frames to come, not only for the one a
	 * staged window still shows. */
	if (overlay_hw_supported() && ov.active &&
	    src_w / scan_div <= OVERLAY_MAX_SOURCE_WIDTH &&
	    src_h / scan_div <= OVERLAY_MAX_SOURCE_HEIGHT &&
	    overlay_native_fits(src_w / scan_div, src_h / scan_div,
	                        dst_w, dst_h) &&
	    dst_right > 0 && dst_bottom > 0 &&
	    dst_x < (int32_t)vs->vmode_hsize &&
	    dst_y < (int32_t)rows) {
		if (planar && !staged) {
			/* Nothing is packed yet. The first frame's hand-off starts
			 * the plane; until then the window shows its key colour. */
			if (was_hw_active)
				overlay_hw_stop();
			ov.hw_scan_addr = 0U;
			ov.hw_scan_div = 0U;
			ov.hw_active = 1;
		} else {
			ov.hw_active = overlay_hw_program(hw_src_addr) ? 1U : 0U;
		}
	}
	if (was_hw_active && !ov.hw_active) {
		overlay_hw_stop();
		ov.hw_scan_addr = 0U;
	}
	/* Geometry/source changes need a fresh staged frame when the direct PL
	 * path is ineligible or an SDK session later supplies planar data. */
	if (was_hw_active != ov.hw_active) {
		/* A hardware staging shadow is packed YUV; a software shadow is a
		 * full RGB screen. Never let either path present the other's content. */
		ov.front = -1;
		ov.ready_idx = -1;
		ov.hw_restore_pending = 0;
		ov.hw_handoff_addr = 0U;
	}
	ov.compose_request = (ov.hw_active && !overlay_staged()) ? 0U : 1U;
	smp_local_irq_restore(irq_state);
	/* A reopened PIP has a fresh bitmap: repaint the animation frame
	 * that is still on show instead of leaving it blank until the next
	 * frame (or for good, when paused or ended). */
	if (ov.image_session != 0U && ov.active &&
	    !overlay_copy_image_canvas(ov.image_session))
		ov.image_session = 0U;

	/* UART fingerprint: proves which firmware build handled the SET
	 * (stale-BOOT.bin bench rounds are otherwise undetectable) and
	 * captures the geometry and the path (hw 1 = native plane, at the
	 * given scan divisor) the overlay will run with */
	printf("[overlay] SET ok build " __DATE__ " " __TIME__
	       " src %lux%lu pitch %u dst %d,%d %dx%d act %d hw %u div %u "
	       "scr %lux%lu stride %lu cm %d\n",
	       (unsigned long)src_w, (unsigned long)src_h, src_pitch,
	       dst_x, dst_y, dst_w, dst_h, ov.active,
	       (unsigned)ov.hw_active, (unsigned)scan_div,
	       (unsigned long)vs->vmode_hsize, (unsigned long)rows,
	       (unsigned long)stride, vs->colormode);

out:
	if (!ov.configured || !ov.active)
		overlay_release_direct_present();
	data->u32_user[0] = status;
	SWAP32(data->u32_user[0]);
}

void overlay_path_snapshot(uint32_t session, struct overlay_path_info *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	out->configured = ov.configured ? 1U : 0U;
	/* mode_stale latches the overlay hidden until a fresh SET, so an
	 * overlay that is "enabled" but stale is not presenting anything and
	 * must not be reported as an active path. */
	out->active = (ov.configured && ov.active && !ov.mode_stale) ? 1U : 0U;
	out->hw_active = ov.hw_active ? 1U : 0U;
	out->owns_session =
		(session != 0U && ov.direct_session == session) ? 1U : 0U;
	out->src_w = ov.src_w;
	out->src_h = ov.src_h;
	out->dst_x = ov.dst_x;
	out->dst_y = ov.dst_y;
	out->dst_w = ov.dst_w;
	out->dst_h = ov.dst_h;
	out->screen_w = (uint16_t)ov.snap_hsize;
	out->screen_h = (uint16_t)ov.snap_rows;
}

static int overlay_presentable(struct ZZ_VIDEO_STATE *vs)
{
	if (!ov.configured || !ov.active || ov.mode_stale)
		return 0;
	if (!vs->card_feature_enabled[CARD_FEATURE_VIDEO_OVERLAY])
		return 0;
	/* no compositor without core 1: fall back to the live framebuffer
	 * instead of freezing the screen on the last composited shadow */
	if (!ov.hw_active && !scheduler_core1_available())
		return 0;
	if (vs->split_pos != 0)
		return 0;
	/* a snapshot mismatch LATCHES hidden (mode_stale) until the driver
	 * re-SETs: P96 tears down or reallocates bitmaps across mode
	 * switches, so a mode that later returns to the same geometry must
	 * not resurrect the old source/shadow state. The transient hides
	 * above (split, core 1, feature gate) resume by themselves.
	 * Unsupported color modes (8-bit CLUT) need no separate check: the
	 * snapshot is always a supported mode (SET rejects the rest), so
	 * they latch here as a colormode mismatch - an early return before
	 * this block would skip the latch and resurrect the old overlay
	 * when the original mode comes back. */
	if ((uint32_t)vs->vmode_hsize != ov.snap_hsize ||
	    (uint32_t)vs->vmode_vsize != ov.snap_vsize ||
	    vs->colormode != ov.snap_colormode ||
	    vs->scalemode != 0) {
		ov.mode_stale = 1;
		return 0;
	}
	/* the scanout stride can change without a mode switch (OP_PAN with
	 * a different pan width); the shadows were laid out and the VDMA
	 * would scan them with mismatched strides */
	if (video_vdma_stride_bytes(vs->vmode_hsize, vs->vmode_hdiv,
			vs->framebuffer_pan_width, stride_div) != ov.snap_stride) {
		ov.mode_stale = 1;
		return 0;
	}
	return 1;
}

uint32_t overlay_present_bufpos(struct ZZ_VIDEO_STATE *vs)
{
	uint32_t normal = (uint32_t)vs->framebuffer + vs->framebuffer_pan_offset;

	if (!overlay_presentable(vs)) {
		if (ov.hw_active) {
			overlay_hw_stop();
			ov.hw_active = 0;
			/* An overlay that comes back without a SET (a removed screen
			 * split) runs on the software path, which must not show the
			 * packed frames. */
			ov.front = -1;
			ov.ready_idx = -1;
			ov.hw_handoff_addr = 0U;
			ov.hw_scan_addr = 0U;
			/* A paused media session sends no frame to replace them. */
			if (!ov.mode_stale)
				ov.compose_request = 1;
		}
		ov.presenting = 0;
		return normal;
	}
	if (ov.hw_active) {
		if (ov.ready_idx >= 0) {
			/* The compose wrote it back to DDR, so this vblank's rearm
			 * can already scan it. */
			ov.front = ov.ready_idx;
			ov.ready_idx = -1;
			ov.hw_handoff_addr = ov.shadow[ov.front];
		} else if (ov.planar &&
		           overlay_schedule_refresh_driven(&ov.schedule)) {
			/* The application writes a planar bitmap without telling
			 * anyone, so keep packing it. Every second refresh leaves
			 * core 1 time for other work. */
			ov.compose_request = 1;
		}
		ov.presenting = 0;
		return normal;
	}

	if (ov.ready_idx >= 0) {
		if (ov.discard_stale) {
			/* frame composed with pre-re-open parameters: drop it */
			ov.discard_stale = 0;
			ov.ready_idx = -1;
		} else {
			ov.front = ov.ready_idx;
			ov.ready_idx = -1;
		}
	}
	/* Legacy overlay writers cannot signal source changes, so retain their
	 * refresh-driven behavior. SDK video decode completions explicitly mark
	 * new frames and avoid recomposing the same frame at every vblank. */
	if (overlay_schedule_refresh_driven(&ov.schedule))
		ov.compose_request = 1;

	if (ov.front < 0) {
		ov.presenting = 0;
		return normal;
	}
	ov.presenting = 1;
	return ov.shadow[ov.front];
}

void overlay_main_poll(struct ZZ_VIDEO_STATE *vs)
{
	if (ov_program_log.pending) {
		ov_program_log.pending = 0U;
		printf("[overlay] program %s addr %08lx scan %ux%u div %u gen %lu "
		       "shadows %08lx/%08lx div %u/%u\n",
		       ov_program_log.ok ? "ok" : "FAILED",
		       (unsigned long)ov_program_log.addr,
		       (unsigned)ov_program_log.w, (unsigned)ov_program_log.h,
		       (unsigned)ov_program_log.div,
		       (unsigned long)ov_program_log.gen,
		       (unsigned long)ov.shadow[0], (unsigned long)ov.shadow[1],
		       (unsigned)ov.shadow_div[0], (unsigned)ov.shadow_div[1]);
	}
	if (ov.free_pending && !ov.compose_in_flight && !ov.presenting) {
		ov.free_pending = 0;
		overlay_free_shadows();
	}

	if (!ov.configured || !ov.active)
		return;
	if (ov.hw_active && !overlay_staged())
		return;
	/* The planes and the desktop pitch may be gone; a fresh SET asks again.
	 * A media session's frame still has to be queued to be released. */
	if (ov.mode_stale && ov.direct_session == 0U)
		return;
	if (!ov.compose_request || ov.compose_in_flight)
		return;
	/* a completed frame is waiting for the flip: with two buffers both
	 * are spoken for (one scanned, one ready) - composing now would
	 * overwrite the buffer the next vblank presents */
	if (ov.ready_idx >= 0)
		return;
	if (ov.hw_active && ov.hw_handoff_addr != 0U)
		return;
	/* A path change forgot `front` while the desktop still scans that
	 * shadow: wait for the vblank that moves it off. */
	if (ov.presenting && ov.front < 0)
		return;
	if (!scheduler_core1_available())
		return;

	struct overlay_compose_params p;
	uint8_t target = (ov.front == 0) ? 1 : 0;
	uint8_t packed_div = 1U;
	uint32_t session = ov.direct_session;

	p.dst_addr = ov.shadow[target];
	p.dst_pitch = ov.snap_stride;
	p.screen_addr = (uint32_t)vs->framebuffer + vs->framebuffer_pan_offset;
	p.screen_pitch = ov.snap_stride;
	p.src_addr = ov.src_addr;
	p.key_native = ov.key_native;
	/* vmode_hsize is the mode's PIXEL width; the bytes-per-pixel
	 * factor lives in hdiv (video_mode_init_internal), which the
	 * stride already accounts for */
	p.scr_w = (uint16_t)ov.snap_hsize;
	p.scr_h = (uint16_t)ov.snap_rows;
	p.src_pitch = ov.src_pitch;
	p.src_w = ov.src_w;
	p.src_h = ov.src_h;
	p.dst_x = ov.dst_x;
	p.dst_y = ov.dst_y;
	p.dst_w = ov.dst_w;
	p.dst_h = ov.dst_h;
	p.color_format = (uint8_t)ov.snap_colormode;
	p.variant = ov.variant;
	p.key_enabled = ov.key_enabled;
	p.target_idx = target;
	p.layer = 0U;
	p.reserved = 0U;
	if (session != 0U || ov.planar) {
		/* No session (0) names the P96 planes in ov_host_frame. */
		p.src_addr = session;
		if (session == 0U) {
			ov_host_frame.width = ov.src_w;
			ov_host_frame.height = ov.src_h;
			ov_host_frame.y_pitch = ov.luma_pitch;
			ov_host_frame.chroma_pitch = ov.luma_pitch / 2U;
			ov_host_frame.y = (const uint8_t *)(uintptr_t)ov.src_addr;
			ov_host_frame.cb = (const uint8_t *)(uintptr_t)ov.cb_addr;
			ov_host_frame.cr = (const uint8_t *)(uintptr_t)ov.cr_addr;
		}
		if (ov.hw_active) {
			struct SDKVideoDecodedFrame frame;
			int interlaced = 0;

			/* Convert decoder-owned planar420 into the non-scanned packed
			 * staging buffer using the pitch already programmed into the PL
			 * VDMA. PL still performs RGB conversion/key/composition; this is
			 * roughly half a frame write, not a full-screen shadow. A frame
			 * too large for the overlay to fetch, or larger than its
			 * window, is packed at half size (variant 0xfd), and the
			 * hand-off scans it at that size.
			 * Interlaced frames (no PROGRESSIVE flag and TFF or BFF set -
			 * backends that leave picture_flags 0 for progressive content
			 * stay unblended) pack with the blend-deinterlace variant 0xfc
			 * instead, which costs about the plain pack and removes the
			 * comb lines a two-field frame shows as progressive. */
			packed_div = overlay_session_divisor(ov.src_w, ov.src_h,
			                                     ov.dst_w, ov.dst_h);
			p.dst_addr = ov.shadow[target];
			p.dst_pitch = overlay_staging_pitch(ov.src_w, ov.src_pitch);
			p.scr_h = (uint16_t)(ov.src_h / packed_div);
			if (packed_div != 2U && session != 0U &&
			    sdk_video_stream_get_direct_frame(session, &frame) &&
			    (frame.picture_flags &
			     SDK_VIDEO_PICTURE_FLAG_PROGRESSIVE) == 0U &&
			    ((frame.picture_flags &
			      SDK_VIDEO_PICTURE_FLAG_TFF) != 0U ||
			     (frame.picture_flags &
			      SDK_VIDEO_PICTURE_FLAG_BFF) != 0U))
				interlaced = 1;
			p.variant = packed_div == 2U ? 0xfdU
				: interlaced ? 0xfcU : 0xfeU;
		} else {
			p.variant = 0xffU;
		}
	}

	if (session != 0U) {
		int layer;

		/* Writes the layer snapshot core 1 reads and says whether this
		 * compose captures the picture or packs the held copy. */
		layer = sdk_media_session_compose_commit(session);
		if (layer < 0) {
			ov.compose_request = 0;
			sdk_media_session_present_dropped(session);
			return;
		}
		p.layer = (uint8_t)layer;
		/* The held copy has no field flags. */
		if ((p.layer & SDK_MEDIA_LAYER_SNAP_HELD_SOURCE) != 0U &&
		    p.variant == 0xfcU)
			p.variant = 0xfeU;
	}

	if (sdk_mailbox_enqueue_internal(TASKQ_OP_VIDEO_COMPOSE, &p, sizeof(p))) {
		ov.compose_request = 0;
		ov.compose_in_flight = 1;
		ov.compose_session = session;
		ov.compose_packed = p.variant >= 0xfcU && p.variant <= 0xfeU;
		ov.compose_target = target;
		ov.shadow_div[target] = packed_div;
		if (session != 0U)
			sdk_media_session_present_queued(session);
	}
}

/* ---- subpicture layer (core 1) ------------------------------------------ */

/* A CLOSE can run ahead of a window recompose. The job must not read the
 * layer of a session that already closed, or of its successor. */
static const struct SDKMediaLayerSnapshot *overlay_layer_snapshot(uint32_t session)
{
	const struct SDKMediaLayerSnapshot *snap =
		sdk_media_session_layer_snapshot();

	if (session == 0U || (snap->flags & SDK_MEDIA_LAYER_SNAP_VALID) == 0U ||
	    sdk_media_session_core1(session) < 0)
		return NULL;
	return snap;
}

/* The picture this compose packs: the P96 planes without a session, the held
 * copy when the job says so, else the decoder's frame. Fails when the picture
 * does not have the source size the window was set with. */
static int overlay_compose_frame(const struct overlay_compose_params *p,
	                             const struct SDKMediaLayerSnapshot *snap,
	                             struct SDKVideoDecodedFrame *frame)
{
	if (p->src_addr == 0U) {
		*frame = ov_host_frame;
		return frame->width == p->src_w && frame->height == p->src_h;
	}
	if (p->layer != 0U && !snap)
		return 0;
	if ((p->layer & SDK_MEDIA_LAYER_SNAP_HELD_SOURCE) != 0U)
		return sdk_media_layer_held_frame(snap, frame) &&
		       frame->width == p->src_w && frame->height == p->src_h;
	return sdk_video_stream_get_direct_frame(p->src_addr, frame) &&
	       frame->width == p->src_w && frame->height == p->src_h;
}

/* Copies the unblended decoder planes into the held block, tightly packed,
 * and flushes it so no dirty line lands on the block after core 0 frees it. */
static int overlay_layer_capture(const struct SDKMediaLayerSnapshot *snap,
	                             const struct SDKVideoDecodedFrame *frame)
{
	if (!sdk_media_layer_capture(snap, frame))
		return 0;
	Xil_DCacheFlushRange(
		(INTPTR)snap->held_addr,
		sdk_media_layer_held_bytes(frame->width, frame->height));
	return 1;
}

/* Blends the selected unit and highlight into the packed rows at `dst`, a
 * picture of target_w x target_h YUY2 pixels, and returns the
 * SDK_MEDIA_LAYER_SHOWN_* flags for what was drawn. */
static uint32_t overlay_layer_blend(const struct SDKMediaLayerSnapshot *snap,
	                                uint8_t *dst, uint32_t dst_pitch,
	                                uint32_t target_w, uint32_t target_h)
{
	const struct SDKSubpicSurface *surface;
	struct SDKSubpicBlend blend;
	uint32_t first, end, ty, wrote = 0U;

	if ((snap->flags & SDK_MEDIA_LAYER_SNAP_UNIT) == 0U)
		return 0U;
	surface = sdk_media_layer_surface(snap);
	if (!surface)
		return 0U;
	sdk_subpic_blend_init(&blend, surface, &snap->state, snap->clut,
	                      (snap->flags & SDK_MEDIA_LAYER_SNAP_HIGHLIGHT) ?
	                      &snap->highlight : NULL,
	                      snap->raster_w, snap->raster_h,
	                      target_w, target_h);
	blend.filter = (snap->flags & SDK_MEDIA_LAYER_SNAP_FILTER) != 0U;
	if (!sdk_subpic_blend_rows(&blend, &first, &end))
		return 0U;
	for (ty = first; ty < end; ty++)
		wrote |= sdk_subpic_blend_yuy2_row(&blend, ty, dst + ty * dst_pitch);
	return wrote ? sdk_media_layer_drawn_flags(snap) : 0U;
}

uint16_t overlay_run_compose(const struct overlay_compose_params *p)
{
	const struct SDKMediaLayerSnapshot *snap = NULL;
	uint32_t layer_us = 0U;
	uint32_t shown = 0U;

	/* No invalidation needed for the host-written source/screen: the
	 * Zorro bridge enters the PS through the cache-coherent ACP port
	 * (see the flush comment in isr_video), so host writes snoop the
	 * ARM caches. A defensive L1 range-invalidate pass here was
	 * benched as a no-op and cost milliseconds per frame. */
	if (p->variant == 0xfeU || p->variant == 0xfdU ||
	    p->variant == 0xfcU) {
		struct SDKVideoDecodedFrame frame;
		uint32_t bytes_written;
		uint32_t profile_start;
		uint32_t layer_start;
		int packed;

		snap = overlay_layer_snapshot(p->src_addr);
		if (!overlay_compose_frame(p, snap, &frame))
			return SDK_STATUS_BAD_REQUEST;
		if (snap && (p->layer & SDK_MEDIA_LAYER_SNAP_CAPTURE) != 0U) {
			layer_start = sdk_media_profile_now_us();
			if (!overlay_layer_capture(snap, &frame))
				return SDK_STATUS_BAD_REQUEST;
			layer_us += sdk_media_profile_now_us() - layer_start;
		}
		/* Timed on its own: whether this pack is material against decode
		 * is what gates the planar FPGA subproject. */
		profile_start = sdk_media_profile_now_us();
		if (p->variant == 0xfdU)
			packed = sdk_video_yuv420_to_yuy2_half(
				(uint8_t *)p->dst_addr, p->dst_pitch,
				frame.width, frame.height,
				frame.y, frame.y_pitch, frame.cb, frame.cr,
				frame.chroma_pitch, &bytes_written);
		else if (p->variant == 0xfcU)
			packed = sdk_video_yuv420_to_yuy2_blend(
				(uint8_t *)p->dst_addr, p->dst_pitch,
				frame.width, frame.height,
				frame.y, frame.y_pitch, frame.cb, frame.cr,
				frame.chroma_pitch, &bytes_written);
		else
			packed = sdk_video_yuv420_to_yuy2(
				(uint8_t *)p->dst_addr, p->dst_pitch,
				frame.width, frame.height,
				frame.y, frame.y_pitch, frame.cb, frame.cr,
				frame.chroma_pitch, &bytes_written);
		sdk_media_profile_record(
			SDK_MEDIA_PROFILE_YUY2_PACK, profile_start);
		if (!packed)
			return SDK_STATUS_BAD_REQUEST;
		/* The layer goes onto the packed rows, at the packed size, before
		 * the flush below. */
		if (snap) {
			layer_start = sdk_media_profile_now_us();
			shown = overlay_layer_blend(
				snap, (uint8_t *)p->dst_addr, p->dst_pitch,
				p->variant == 0xfdU ? frame.width / 2U : frame.width,
				p->variant == 0xfdU ? frame.height / 2U : frame.height);
			layer_us += sdk_media_profile_now_us() - layer_start;
		}
	} else if (p->variant == 0xffU) {
		struct SDKVideoDecodedFrame frame;
		uint32_t layer_start;

		snap = overlay_layer_snapshot(p->src_addr);
		if (overlay_compose_frame(p, snap, &frame)) {
			if (snap && (p->layer & SDK_MEDIA_LAYER_SNAP_CAPTURE) != 0U) {
				layer_start = sdk_media_profile_now_us();
				if (!overlay_layer_capture(snap, &frame))
					return SDK_STATUS_BAD_REQUEST;
				layer_us += sdk_media_profile_now_us() - layer_start;
			}
			overlay_composite_planar420_frame(
				(uint8_t *)p->dst_addr, p->dst_pitch,
				(const uint8_t *)p->screen_addr, p->screen_pitch,
				p->scr_w, p->scr_h, p->color_format,
				frame.y, frame.y_pitch, frame.cb, frame.cr,
				frame.chroma_pitch, frame.width, frame.height,
				p->dst_x, p->dst_y, p->dst_w, p->dst_h,
				p->key_native, p->key_enabled);
		} else {
			if (p->layer != 0U)
				return SDK_STATUS_BAD_REQUEST;
			overlay_composite_frame((uint8_t *)p->dst_addr, p->dst_pitch,
				(const uint8_t *)p->screen_addr, p->screen_pitch,
				p->scr_w, p->scr_h, p->color_format, 0, 0, 0, 0, 0,
				p->dst_x, p->dst_y, p->dst_w, p->dst_h,
				p->key_native, p->key_enabled);
		}
		/* The software compositor cannot draw the layer. */
		if (snap && (snap->flags & (SDK_MEDIA_LAYER_SNAP_UNIT |
		                            SDK_MEDIA_LAYER_SNAP_HIGHLIGHT)) != 0U)
			shown = SDK_MEDIA_LAYER_SHOWN_NOT_DRAWN;
	} else {
		overlay_composite_frame((uint8_t *)p->dst_addr, p->dst_pitch,
				(const uint8_t *)p->screen_addr, p->screen_pitch,
				p->scr_w, p->scr_h, p->color_format,
				(const uint8_t *)p->src_addr, p->src_pitch,
				p->src_w, p->src_h, p->variant,
				p->dst_x, p->dst_y, p->dst_w, p->dst_h,
				p->key_native, p->key_enabled);
	}

	if (p->variant >= 0xfcU && p->variant <= 0xfeU) {
		/* The plane may scan this frame from the next vblank entry on,
		 * before the flush of that vblank. */
		l2_maint_dcache_clean_written_range((INTPTR)p->dst_addr,
			p->dst_pitch * p->scr_h);
	} else {
		/* L1-only deliberately: an RGB shadow is covered by the mandatory
		 * vblank L2 way flush before VDMA selects it.  Avoiding a second
		 * multi-megabyte L2 walk keeps the producer off the vblank
		 * deadline. */
		Xil_L1DCacheFlushRange((INTPTR)p->dst_addr,
			(INTPTR)p->dst_pitch * p->scr_h);
	}

	if (snap)
		sdk_media_session_layer_shown(
			shown, sdk_media_layer_shown_pts(snap, shown), layer_us);

	/* No ov state is touched here: the completed frame is published by
	 * overlay_compose_retired() on CORE 0 (via the coherent task-queue
	 * harvest), so every overlay field stays single-core. */
	return 0; /* SDK_STATUS_OK */
}

/* Called after the task queue is quiesced and reinitialized outside an
 * Amiga reset (firmware update). Those jobs no longer retire. Mailbox init
 * separately resets the layer after the same quiesce. */
void overlay_scheduler_reset(void)
{
	ov.compose_in_flight = 0;
	ov.compose_session = 0U;
	ov.discard_stale = 0;
	overlay_schedule_reset(&ov.schedule);
	ov.direct_session = 0U;
	if (ov.configured && ov.active)
		ov.compose_request = 1;
}

int overlay_video_frame_ready(uint32_t session)
{
	/* Media sessions keep their decoder frame held until overlay_main_poll
	 * confirms the compose was enqueued ahead of any later decode. */
	if (!ov.configured || !ov.active)
		return 0;
	/* Decoder-owned planar420 is packed into the non-scanned YUV staging
	 * buffer on core 1, then flipped into the same native PL plane at vblank.
	 * A later planar fetcher can remove this final compact conversion. */
	overlay_schedule_frame_ready(&ov.schedule, session);
	ov.direct_session = session;
	ov.compose_request = 1;
	return 1;
}

void overlay_video_session_closed(uint32_t session)
{
	overlay_schedule_session_closed(&ov.schedule, session);
	if (ov.direct_session == session) {
		ov.direct_session = 0U;
		if (ov.compose_in_flight)
			ov.discard_stale = 1;
		if (ov.hw_active && ov.planar) {
			/* The P96 planes are staged as well: the last session frame
			 * stays on show until they are packed. */
			ov.compose_request = 1;
		} else if (ov.hw_active) {
			/* Return ownership to the live P96 bitmap at the next flushed
			 * vblank; the VDMA may currently point at an SDK staging shadow. */
			ov.front = -1;
			ov.ready_idx = -1;
			ov.hw_handoff_addr = 0U;
			ov.hw_restore_pending = 1;
		}
	}
	/* If this was the final SDK producer, immediately restore the legacy
	 * periodic policy rather than waiting an extra vblank to request work. */
	if (overlay_schedule_refresh_driven(&ov.schedule) &&
	    ov.configured && ov.active)
		ov.compose_request = 1;
}

/* Copy the presented canvas of `session` into the P96 PIP source. The
 * session is re-validated on every call, so a closed or advanced session is
 * never read. */
static int overlay_copy_image_canvas(uint32_t session)
{
	uintptr_t address;
	const uint8_t *src;
	uint8_t *dst;
	uint32_t pitch, width, height;
	uint32_t row_bytes;
	uint32_t rows;
	uint32_t y;

	/* The P96 PIP source is host memory the window owner fills; a stale
	 * snapshot may describe a reallocated bitmap, and a bound SDK video
	 * session scans its own staging instead. */
	if (!ov.configured || ov.mode_stale || ov.direct_session != 0U ||
	    ov.planar || ov.variant != YUV422_VARIANT_CGX || ov.src_addr == 0U)
		return 0;
	if (!sdk_image_stream_presented_canvas(session, &address, &pitch,
	                                       &width, &height) ||
	    pitch == 0U || width == 0U || height == 0U)
		return 0;
	src = (const uint8_t *)address;
	if (width > ov.src_w)
		width = ov.src_w;
	rows = height < ov.src_h ? height : ov.src_h;
	/* Whole macropixels: an odd final pixel was duplicated by the
	 * converter, and SET guarantees the source pitch holds it. */
	row_bytes = ((width + 1U) / 2U) * 4U;
	if (row_bytes > ov.src_pitch)
		row_bytes = ov.src_pitch;
	if (row_bytes > pitch)
		row_bytes = pitch;
	dst = (uint8_t *)(uintptr_t)ov.src_addr;
	for (y = 0U; y < rows; y++)
		memcpy(dst + y * ov.src_pitch, src + y * pitch, row_bytes);
	Xil_DCacheFlushRange((INTPTR)dst, (INTPTR)ov.src_pitch * rows);
	/* The native plane rescans the source every frame; the software
	 * compositor needs a fresh compose. */
	if (!ov.hw_active && ov.active)
		ov.compose_request = 1;
	return 1;
}

int overlay_image_frame_present(uint32_t session)
{
	/* Remembered so a reopened PIP (fullscreen toggle, P96 bitmap
	 * reallocation) is repainted at its SET without a second PRESENT. */
	ov.image_session = session;
	return overlay_copy_image_canvas(session);
}

int overlay_scanout_active(void)
{
	return ov.presenting;
}

void overlay_scanout_released(void)
{
	ov.presenting = 0;
}

static void overlay_hw_rearm(uint32_t address)
{
	if (!address)
		return;
	/* A hand-off between the full-size P96 source and a half-size staging
	 * frame changes what the VDMA fetches, not just where. */
	if (overlay_scan_divisor(address) != ov.hw_scan_div) {
		(void)overlay_hw_program(address);
		return;
	}
	ov.hw_generation++;
	if (ov.hw_generation == 0U)
		ov.hw_generation = 1U;
	overlay_hw_set_buffer(address, ov.hw_generation);
	ov.hw_scan_addr = address;
}

void overlay_vblank_rearm(void)
{
	uint32_t address;

	if (!ov.hw_active)
		return;
	/* Early rearm is safe only for immutable SDK staging (shadows or
	 * direct-session frames flushed before publication). A legacy
	 * P96/cgxvideo source is the host-written src_addr: restarting the
	 * non-coherent VDMA before the mandatory global cache flush can
	 * fetch stale or partially flushed source data (PR #88 review), so
	 * the legacy path rearms after the flush instead (in
	 * overlay_vblank_cache_flushed). */
	if (ov.direct_session == 0U && ov.hw_scan_addr == ov.src_addr)
		return;
	/* A staging buffer was written back to DDR before it was published and
	 * is immutable while scanned. Restart it, or the frame composed since
	 * the last vblank, at vblank entry, before unrelated dirty cache lines
	 * can delay the mandatory global flush and leave the native-overlay VDMA
	 * stalled on a black frame.
	 * The restart is also the overlay stream's phase lock to the raster:
	 * the VDMA and the display both restart at row zero together, which
	 * is what keeps the free-running line fetcher on the right source
	 * row (an unlocked stream drifts and shows wrong/black rows). */
	address = overlay_vblank_take_rearm(
		ov.hw_scan_addr, &ov.hw_handoff_addr);
	overlay_hw_rearm(address);
}

void overlay_vblank_cache_flushed(void)
{
	if (!ov.hw_active)
		return;
	/* Do not reset the VDMA a second time in the same vblank. Remember the
	 * freshly flushed P96 source for the next vblank's early rearm; main-poll
	 * composition stays blocked until that handoff has been consumed. */
	if (ov.hw_restore_pending) {
		ov.hw_restore_pending = 0;
		ov.hw_handoff_addr = ov.src_addr;
	}

	/* Legacy direct sources skipped the early rearm: their scan address
	 * is the host-written src_addr, so restart the VDMA only now that
	 * the global cache flush has landed (same vblank, correct order). */
	if (ov.direct_session == 0U && ov.hw_scan_addr == ov.src_addr)
		overlay_hw_rearm(ov.hw_scan_addr);
}

void overlay_compose_retired(int ok)
{
	/* core 0 (main-loop harvest): the compose this retires targeted
	 * compose_target, which only core 0 writes. Failed/stranded tasks
	 * retire without publishing (the shadow was never composed). */
	if (ov.compose_in_flight) {
		if (ov.compose_session != 0U)
			sdk_media_session_layer_retired(ov.compose_session, ok);
		ov.compose_session = 0U;
		/* A packed frame is no RGB screen: drop it when the vblank ISR
		 * left the native plane meanwhile. */
		uint32_t irq_state = smp_local_irq_save();
		if (ov.discard_stale)
			ov.discard_stale = 0;
		else if (ov.compose_packed && !ov.hw_active) {
			if (ov.configured && ov.active && !ov.mode_stale)
				ov.compose_request = 1;
		} else if (ok && ov.compose_packed == ov.hw_active)
			ov.ready_idx = (int8_t)ov.compose_target;
		smp_local_irq_restore(irq_state);
	}
	ov.compose_in_flight = 0;
}
