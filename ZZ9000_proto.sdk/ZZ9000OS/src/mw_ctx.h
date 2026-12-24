/*
 * ZZ9000 MiniGL Wire Protocol v9 Context
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MW_CTX_H
#define MW_CTX_H

#include <stdint.h>
#include <stddef.h>
#include "mw_host.h"
#include "mw_types.h"
#include "mw_state.h"
#include "mw_texture.h"

/* An untracked direct-mailbox swap can submit the completed frame before a
 * new back buffer is available. The next command that needs the back buffer
 * acquires it; the original watchdog starts at the swap's first miss. */
#ifndef ZZAPP_GL_LAZY_TARGET
#define ZZAPP_GL_LAZY_TARGET 1
#endif
#if ZZAPP_GL_LAZY_TARGET
#define MW_LAZY_TARGET 1
#define MW_PRESENT_SELECT_DEFER (UINT32_MAX - 1U)
#else
#define MW_LAZY_TARGET 0
#endif

#ifdef __cplusplus
extern "C" {
#endif


#define MW_DIAG_UPLOADS 8U
#define MW_RIX_COMMAND_BUFFERS 8U

#define MW_DIAG_BUCKETS 6U

typedef struct mw_diag_bucket {
    uint32_t blend_src;
    uint32_t blend_dst;
    uint32_t texture;
    uint32_t color;
    uint16_t tex_env;
    uint16_t tex_width;
    uint16_t tex_height;
    uint8_t tex_internal_rgb;
    uint8_t blend_enabled;
    uint8_t texture_enabled;
    uint8_t alpha_test;
    uint8_t depth_test;
    uint32_t count;
} mw_diag_bucket;

typedef struct mw_diag_upload {
    uint32_t texture;
    uint32_t internal_format;
    uint32_t format;
    uint32_t type;
    uint32_t raw0;
    uint32_t rgba0;
    uint16_t width;
    uint16_t height;
    uint8_t level;
    uint8_t subimage;
    uint8_t internal_rgb;
} mw_diag_upload;

typedef struct mw_frame_diag {
    uint64_t began_us;
    uint64_t ended_us;
    uint32_t draws;
    uint32_t texture_uploads;
    uint32_t texture_upload_bytes;
    uint32_t texture_upload_format;
    uint8_t upload_count;
    mw_diag_upload uploads[MW_DIAG_UPLOADS];
    uint32_t cpu_draws;
    uint32_t framebuffer_readbacks;
    uint32_t sync_wait_us;
    uint32_t target_wait_us;
    uint32_t drain_wait_us;
    uint32_t copy_wait_us;
    uint32_t flip_wait_us;
    uint8_t bucket_count;
    mw_diag_bucket buckets[MW_DIAG_BUCKETS];
} mw_frame_diag;
typedef struct mw_renderbuffer {
    struct mw_renderbuffer *next;
    void *data;
    uint32_t name, width, height, address;
    uint8_t depth_bits; /* zero for colour renderbuffers */
    uint8_t rgb_only;
} mw_renderbuffer;

typedef struct mw_framebuffer {
    uint32_t *color;
    const mw_renderbuffer *depth;
    uint32_t kind, name, width, height;
    uint32_t color_format;
    uint8_t dirty;
} mw_framebuffer;

struct mw_ctx {
    uint32_t width;
    uint32_t height;
    mw_state state;
    mw_blend_state blend;
    mw_renderbuffer *renderbuffers;
    mw_framebuffer framebuffer;
    uint32_t *framebuffer_scratch;
    uint32_t framebuffer_scratch_address, framebuffer_scratch_bytes;
    /* First asynchronous command error; packet transport remains healthy. */
    uint32_t error;
    mw_texture_manager texmgr;
    struct MiniGLRasterContext *raster;
    uint8_t  palette[256][4];
    uint32_t palette_width;
    uint32_t *color_buffers[3];
    /* Optional RGB565 P96 targets selected per colour slot.  The matching
     * color_buffers[] allocation remains available for CPU fallback. */
    uint16_t *direct_color_buffers[3];
    uint8_t color_direct[3];
    uint8_t direct_color_be;
    /* Per colour buffer: contents are in RasterIX's RGB565 layout and a CPU
     * reader must convert through minigl_raster_buffer_to_rgba first.  The
     * layout belongs to the buffer and survives an undefined-content swap. */
    uint8_t  color_rgb565[3];
    /* ARM mailbox hook: after sealing outgoing, returns the next owned
     * target or UINT32_MAX if the surface was lost. */
    uint32_t (*present_select)(mw_ctx *c, uint32_t outgoing);
    uint8_t present_lost;
    /* zzapp_gl marks targets retained for presentation. */
    uint8_t  present_queued[3];
    uint8_t  present_submit_rgb565[3];
    uint32_t present_submit_frame[3];
    uint8_t  *depth_buffer;
    mw_stencil_state *stencil;
    /* Wire stencil (8 bits per pixel) and accumulation buffer (RGBA f32 per
     * pixel), rows top-down like the colour buffers.  Allocated zeroed on
     * first use, freed with the context or a resize. */
    uint8_t  *cpu_stencil;
    float    *accum;
    uint32_t cpu_stencil_address;
    uint32_t accum_address;
    uint8_t  *texture_pool;
    uint32_t texture_pool_bytes;

    /* RasterIX storage is independent from CPU texture residency.  It belongs
     * to this context's card-pool owner and is absent in normal firmware. */
    uint8_t  *rix_command_buffers[MW_RIX_COMMAND_BUFFERS];
    uint8_t  *rix_white_texture;
    uint8_t  *rix_texture_pool;
    uint32_t rix_command_buffer_addresses[MW_RIX_COMMAND_BUFFERS];
    uint32_t rix_white_texture_address;
    uint32_t rix_texture_pool_address;
    uint32_t rix_texture_pool_bytes;
    uint8_t  rix_enabled;
    uint8_t  rix_async;
    uint8_t  rix_submit_mode;
    /* RasterIX never finished this context's command lists: its memory is
     * kept for good (see mw_rix_abort_engines). */
    uint8_t  rix_memory_quarantined;
    /* A disabled RasterIX can retain unbounded DMA writes to its old target.
     * That allocation deliberately outlives this context. */
    uint8_t  rix_target_quarantined;
    uint32_t *rix_quarantined_color_buffers[3];
    uint8_t  *rix_quarantined_depth_buffer;
    uint32_t rix_quarantined_color_addresses[3];
    uint32_t rix_quarantined_depth_address;
    float *vertex_scratch;
    uint32_t vertex_scratch_capacity;
    struct mw_draw_cache *draw_cache;
    uint32_t draw_cache_serial;
    uint32_t draw_cache_retired;
    struct mw_draw_resident *draw_resident;
    uint32_t draw_resident_serial;
    uint32_t draw_resident_retired;
    struct mw_draw_index_resident *draw_index_resident;
    uint32_t draw_index_serial, draw_index_retired;

    uint32_t handle;
    uint32_t generation;
    uint32_t card_pool_owner;
    uint32_t color_buffer_addresses[3];
    uint32_t depth_buffer_address;
    uint32_t texture_pool_address;
    uint32_t vertex_scratch_address;
    uint8_t card_pool_backed;

    /* Indexed P96 presentation cache.  Each byte maps one RGB555 colour to
     * the closest current primary-display CLUT entry. */
    uint8_t   presented_clut[32U * 32U * 32U];
    uint32_t  presented_clut_generation;
    /* ARM-app-only capture of the wire state used to build a presented frame. */
    mw_frame_diag diag_frame;
    mw_frame_diag present_diag[3];
    uint64_t diag_last_log_us;
    uint32_t diag_framebuffer_readbacks;
    uint8_t diag_frame_ready[3];
    struct mw_ctx *next_active;
#if MW_LAZY_TARGET
    /* Untracked, direct, stencil-less swaps only.  nowait does the whole
     * eager select but, where the eager one would wait, returns
     * MW_PRESENT_SELECT_DEFER instead; resume is that wait, without the
     * enqueue.  Both NULL leaves every swap eager. */
    uint32_t (*present_select_nowait)(mw_ctx *c, uint32_t outgoing);
    uint32_t (*present_select_resume)(mw_ctx *c, uint32_t outgoing);
    /* Before another context takes the rasterizer: wait for the queued
     * outgoing frame's fence (the eager deadline) and present it, once. */
    void (*present_flush)(mw_ctx *c);
    /* A swap returned with its outgoing frame submitted and queued but no next
     * target yet: state.target.back is still `outgoing` and must not be used
     * until mw_ctx_ensure_target() succeeds.  Cleared by it, by destroy. */
    uint8_t target_deferred;
    uint8_t deferred_outgoing;
#endif
};

static inline void mw_ctx_retire_wire_draws(mw_ctx *c)
{
    c->draw_cache_retired = c->draw_cache_serial;
    c->draw_resident_retired = c->draw_resident_serial;
    c->draw_index_retired = c->draw_index_serial;
}
/* Native GL additions; they do not extend MW_TARGET or MW_CLEAR. */
int mw_ctx_attach_stencil(mw_ctx *c);
void mw_ctx_clear_native(mw_ctx *c, uint32_t mask, const float color[4],
                          float depth);
struct MiniGLRasterPixels;
int mw_ctx_draw_pixels_native(mw_ctx *c, const struct MiniGLRasterPixels *pixels);
#if MW_LAZY_TARGET
/* Complete a deferred swap: wait for and bind the next target.  1 when there
 * is nothing deferred or the target is bound; 0 (present_lost set, GL error
 * raised) when the surface was lost, exactly as the eager swap would have. */
int mw_ctx_ensure_target(mw_ctx *c);
/* The deferred swap can no longer get a target (watchdog, mailbox failure):
 * the surface is lost exactly as when the eager swap fails. */
void mw_ctx_target_lost(mw_ctx *c);
/* A deferred swap's fence and present checks need the rasterizer on this
 * context; put it back after another context used it (a rebind, as any
 * command of this context would do).  1 when nothing was needed or it worked. */
int mw_ctx_rebind_deferred(mw_ctx *c);
#endif


/* zzapp_gl adds presentation timing and reads the physical RGB565 samples. */
void mw_ctx_diag_add_wait(mw_ctx *c, uint32_t copy_us, uint32_t flip_us,
                          uint32_t drain_us, uint32_t target_us);
void mw_ctx_diag_add_present_wait(mw_ctx *c, uint32_t source, uint32_t copy_us,
                                  uint32_t flip_us, uint32_t drain_us);
void mw_ctx_diag_presented(mw_ctx *c, uint32_t source, const uint8_t *pixels,
                           uint32_t pitch, uint32_t format, uint32_t width,
                           uint32_t height);

#ifdef __cplusplus
}
#endif

#endif /* MW_CTX_H */
