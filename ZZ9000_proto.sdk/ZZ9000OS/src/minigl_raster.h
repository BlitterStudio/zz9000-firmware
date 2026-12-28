/*
 * ZZ9000 ARM Software 3D Rasterizer & Pipeline
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef MINIGL_RASTER_H
#define MINIGL_RASTER_H

#include <stdint.h>
#include "minigl_renderer.h"
#include "minigl_rix_backend.h"



typedef struct MiniGLRasterBuffers {
    uint32_t *color;
    uint32_t color_bytes;
    uint8_t *depth;
    uint32_t depth_bytes;
    uint8_t *vertices;
    uint32_t vertices_bytes;
    uint8_t *texture_staging;
    uint32_t texture_staging_bytes;
    uint8_t *texture_pool;
    uint32_t texture_pool_bytes;
    uint16_t width;
    uint16_t height;
    uint8_t mailbox_color;
    uint8_t cpu_only;
    uint32_t stencil_address, stencil_bytes;
    /* The wire context's 8-bit stencil buffer, width x height bytes with rows
     * top-down; NULL until the context needs one.  Only the CPU reads it. */
    uint8_t *stencil8;
    /* Optional conversion before CPU colour stores to a texture attachment. */
    uint32_t color_format;
    uint32_t (*convert_color)(uint32_t format, uint32_t color);
} MiniGLRasterBuffers;
typedef int (*MiniGLRasterFailStopTargetFn)(void *context,
                                            MiniGLRasterBuffers *replacement);
/* Converts an RGB565-only display target to writable RGBA storage before a
 * CPU fallback.  `source` remains owned by the caller. */
typedef int (*MiniGLRasterCpuFallbackTargetFn)(void *context,
                                               const MiniGLRasterBuffers *source,
                                               MiniGLRasterBuffers *replacement);
/* `live_bytes` reaches the highest live allocation offset, not the sum of
 * allocations, so a relocating grow callback preserves fragmented residency. */
typedef int (*MiniGLRasterTexturePoolGrowFn)(void *context,
                                             uint32_t minimum_bytes,
                                             uint32_t live_bytes,
                                             uint8_t **pool,
                                             uint32_t *pool_bytes);


typedef struct MiniGLRasterDirtyRegion { uint16_t x, y, width, height; } MiniGLRasterDirtyRegion;

typedef struct MiniGLRasterRixDiagnostics {
    uint32_t status;
    uint32_t completed_fence;
    uint32_t last_fence;
    uint8_t active;
} MiniGLRasterRixDiagnostics;
typedef void (*MiniGLRasterTraceHook)(uint32_t phase);

/* Trace hook phase 1 brackets a vertex transform and attribute preparation. */
void minigl_raster_set_trace_hook(MiniGLRasterTraceHook hook);

typedef void (*MiniGLRasterProgressHook)(void);

/* The CPU rasterizer runs the hook once every few thousand pixels it draws,
 * so a long CPU draw can show the host that the card is still working. */
void minigl_raster_set_progress_hook(MiniGLRasterProgressHook hook);


/* Returns zero if any supplied board-memory region cannot contain the target. */
int minigl_raster_configure_buffers(const MiniGLRasterBuffers *buffers);
void minigl_raster_release_buffers(void);
/* A target buffer is about to be freed. Returns the bytes of it that were
 * handed to the CPU and may still be dirty in the data cache (0: none); the
 * caller invalidates them so a late write-back cannot land in reused memory. */
size_t minigl_raster_buffer_released(const void *buffer);
const uint32_t *minigl_raster_color_buffer(void);
uint16_t minigl_raster_width(void);
uint16_t minigl_raster_height(void);
/* Actual CPU depth storage precision after RasterIX fallback selection. */
uint8_t minigl_raster_depth_bits(void);
uint32_t minigl_raster_get_error(void);
int minigl_raster_take_dirty_region(MiniGLRasterDirtyRegion *region);
int minigl_raster_configure(uint32_t width, uint32_t height);
void minigl_raster_reset(void);

 void minigl_raster_init(void);
/* The caller retires the outgoing ring before selecting a different context.
 * NULL selects the standalone rasterizer, with no wire or app owner. */
typedef struct MiniGLRasterContext MiniGLRasterContext;
MiniGLRasterContext *minigl_raster_create_context(void);
int minigl_raster_select_context(MiniGLRasterContext *context);
/* The context-owned pool can relocate only between commands; the callback
 * grows it before an upload while all residency is represented by offsets. */
void minigl_raster_set_texture_grow_handler(MiniGLRasterTexturePoolGrowFn grow,
                                            void *grow_context);
/* Called by the core-1 service before initialization; it is safe to omit on
 * old bitstreams and host tests, which leaves RasterIX unavailable. */
void minigl_raster_set_rix_platform(const MiniGLRixPlatform *platform);
/* ARM in-process contexts opt into the kernel-owned asynchronous command ring. */
void minigl_raster_set_async_feed(int enabled);
int minigl_raster_async_feed_enabled(void);
/* Command buffers waiting to be fed (feed steps can make progress). */
int minigl_raster_feed_pending(void);
/* Submitted RasterIX work not yet retired, including rendering buffers. */
int minigl_raster_work_outstanding(void);
/* 1 while wire dispatch must keep waiting for ARM ring retirement. */
int minigl_raster_service_wait_blocks(void);
int minigl_raster_try_feed(uint32_t source);
int minigl_raster_abort_feed(void);
int minigl_raster_engine_idle(void);
void minigl_raster_quarantine_outstanding(void);
/* Submit the current frame without waiting for RasterIX, then poll its fences. */
int minigl_raster_submit_present(void);
int minigl_raster_present_ready(void);
/* Per-target form of the two calls around it: true once RasterIX has
 * finished every submitted command stream that draws into the colour buffer
 * at this address, while later frames may still be rendering.  The wait
 * variant blocks for that target only. */
int minigl_raster_target_ready(uintptr_t color_address);
/* The current context's RasterIX backend has stopped on an error. */
int minigl_raster_engine_failed(void);
int minigl_raster_wait_target(uintptr_t color_address);
/* Retires the RasterIX command stream for card-side presentation without
 * expanding its RGB565 surface to RGBA. */
int minigl_raster_prepare_present(void);
/* These describe the bytes currently authored in the bound color target. */
int minigl_raster_present_is_rgb565(void);
/* Marks a completed wire-protocol frame without presenting it. */
void minigl_raster_frame_boundary(void);
int minigl_raster_present_is_bottom_up(void);
/* Drains RasterIX and restores the shared target to CPU RGBA before readback. */
int minigl_raster_finish(void);
int minigl_raster_drain(void);
/* Retires backend work even after target retirement left no bound buffers. */
int minigl_raster_retire_submitted(void);
int minigl_raster_set_color_byte_swap(int enabled);
void minigl_raster_target_discard(int rgb565);
void minigl_raster_target_rotate(void);
/* Leave a direct colour target in RGB565 while returning its depth storage
 * to CPU order. The caller has drained the pipeline and saves the layout. */
int minigl_raster_suspend_direct_target(void);
void minigl_raster_target_retire(void);
int minigl_raster_buffer_to_rgba(uint32_t *rgba, size_t pixels);
/* Retires all queued engine work before its card-pool buffers are released. */
int minigl_raster_quiesce(void);
/* Engines have been stopped from outside. The next quiesce must not wait
 * for a fence that will never arrive. */
void minigl_raster_abandon(void);
/* Replaces a target after a RasterIX fail-stop without reusing memory that
 * may still be subject to an unbounded DMA write. */
void minigl_raster_set_fail_stop_target_handler(MiniGLRasterFailStopTargetFn handler,
                                                void *context);
void minigl_raster_set_cpu_fallback_target_handler(
    MiniGLRasterCpuFallbackTargetFn handler, void *context);
typedef enum {
    MINIGL_PIXELS_BITMAP,
    MINIGL_PIXELS_RGBA8,
    MINIGL_PIXELS_LUMINANCE8,
    MINIGL_PIXELS_DEPTH16
} MiniGLPixelKind;

typedef struct MiniGLRasterPixels {
    const uint8_t *source;
    double x, y, z;
    uint32_t width, height, stride;
    uint32_t color; /* Raster color for bitmap fragments, packed RGBA. */
    MiniGLPixelKind kind;
    uint8_t bit_offset; /* First bitmap bit within the source byte. */
    uint8_t reverse;    /* Bitmap LSB-first or depth source byte swap. */
} MiniGLRasterPixels;

/* Draw an unpacked source into the active attachments, retaining their
 * format and ownership. Returns zero for unsupported state or engine failure. */
int minigl_raster_draw_pixels(const MiniGLRasterPixels *pixels);

/* MW_DRAW_IMAGE: an image at window position (x, y) of its lower-left corner
 * with pixel zoom, through scissor, alpha test, stencil, depth test, blending
 * or logic op and the write masks.  `data` holds big-endian rows, bottom row
 * first, in the layout of the wire record. */
typedef struct MiniGLRasterImage {
    uint32_t kind; /* MW_DRAW_IMAGE_RGBA8, _BITMAP or _DEPTH */
    float x, y, z, zoom_x, zoom_y;
    uint32_t width, height;
    uint32_t color; /* packed RGBA of bitmap and depth fragments */
    const uint8_t *data;
} MiniGLRasterImage;
void minigl_raster_draw_image(const MiniGLRasterImage *image);
/* GL_RETURN: `value` times the RGBA float accumulation buffer (width x height,
 * rows top-down), clamped to [0, 1], into the bound colour target through
 * the colour mask, within target rows y0..y1-1 and columns x0..x1-1. */
void minigl_raster_accum_return(const float *accum, float value, uint32_t x0, uint32_t y0,
                                uint32_t x1, uint32_t y1);

void minigl_raster_clear(uint32_t mask, uint32_t color_rgba, uint32_t depth_value);
void minigl_raster_set_state(const ZZ9KMiniGLPacketSetState *state);
void minigl_raster_load_matrix(uint16_t mode, const float *m);
void minigl_raster_multiply_matrix(uint16_t mode, const float *m);
int minigl_raster_push_matrix(uint16_t mode);
int minigl_raster_pop_matrix(uint16_t mode);
void minigl_raster_bind_texture(uint16_t unit, uint16_t target, uint32_t texture_id);
void minigl_raster_upload_texture(uint32_t texture_id, uint16_t level, uint16_t width, uint16_t height,
                                  uint16_t format, uint16_t staging_slot, uint32_t size_bytes);
void minigl_raster_tex_params(uint32_t texture_id, uint16_t min_filter, uint16_t mag_filter,
                              uint16_t wrap_s, uint16_t wrap_t);
void minigl_raster_tex_subimage(uint32_t texture_id, uint16_t level, uint16_t xoffset, uint16_t yoffset,
                                uint16_t width, uint16_t height, uint16_t format,
                                uint16_t staging_slot, uint32_t size_bytes);
void minigl_raster_delete_texture(uint32_t texture_id);
/* Writes big-endian R5G6B5 pixels into level 0 of the RGB texture `id` in the
 * RasterIX pages alone, leaving the CPU rasterizer's copy behind until
 * something reads it.  0, with nothing written, when the pages cannot be the
 * only copy of this texture. */
int minigl_raster_card_texels(uint32_t texture_id, uint16_t xoffset, uint16_t yoffset,
                              uint16_t width, uint16_t height, const uint8_t *source,
                              size_t pitch);
/* Brings the CPU rasterizer's copy of `context` up to date and copies the
 * rectangle of level 0 to `out`, `stride` texels a row.  The context that is
 * current stays current.  0 when the texture is gone. */
int minigl_raster_card_copy(MiniGLRasterContext *context, uint32_t texture_id, uint16_t xoffset,
                            uint16_t yoffset, uint16_t width, uint16_t height, uint32_t *out,
                            uint32_t stride);
/* Free the mip levels above `keep` while the texture stays bound. */
void minigl_raster_drop_mip_levels(uint32_t texture_id, uint16_t keep);
void minigl_raster_draw_arrays(uint16_t mode, uint16_t attr_code, uint16_t vertex_stride,
                               uint32_t first, uint32_t count, uint32_t vertex_base_offset);
void minigl_raster_draw_elements(uint16_t mode, uint16_t attr_code, uint16_t vertex_stride,
                                 uint32_t count, uint32_t vertex_base_offset,
                                 uint32_t index_base_offset);
void minigl_raster_present(const ZZ9KMiniGLPacketPresent *present);
uint32_t minigl_raster_draws_hardware(void);
uint32_t minigl_raster_draws_software(void);
uint32_t minigl_raster_first_fallback_reason(void);
void minigl_raster_reset_frame_counters(void);
int minigl_raster_hardware_available(void);
/* Native app stencil attachment requirement; depth is a bind-time choice. */
int minigl_raster_stencil_supported(void);
int minigl_raster_take_required_hardware_error(void);
/* Snapshot the RasterIX CSR state without changing command ownership. */
int minigl_raster_get_rix_diagnostics(MiniGLRasterRixDiagnostics *out);
int minigl_raster_mem_counters(uint32_t *reads, uint32_t *writes);
int minigl_raster_upload_rgba8(uint32_t id, uint16_t level, uint16_t width, uint16_t height,
                               const uint32_t *rgba_pixels, int internal_rgb);
/* Whether both copies of a level of this size are still there, so a write to
 * another level need not send it again. */
int minigl_raster_has_level(uint32_t id, uint32_t face, uint16_t level, uint16_t width,
                            uint16_t height);
int minigl_raster_subimage_rgba8(uint32_t id, uint16_t level, uint16_t xoffset, uint16_t yoffset,
                                 uint16_t width, uint16_t height, const uint32_t *rgba_pixels,
                                 int internal_rgb);

/* GL 1.3 texturing.  `face` is MINIGL_RASTER_FACE_2D for a 2D texture or 0..5
 * for a cube-map face (+X -X +Y -Y +Z -Z); `klass` is ZZ9K_MGL_TEXCLASS_*. */
#define MINIGL_RASTER_FACE_2D 0xffU
/* A 3D texture's levels; RasterIX never receives them. */
#define MINIGL_RASTER_FACE_3D 0xfeU
typedef struct MiniGLRasterSampler {
    uint16_t min_filter, mag_filter, wrap_s, wrap_t, wrap_r;
    uint32_t base_level, max_level;
    float min_lod, max_lod, max_anisotropy;
    uint32_t border_color;
    uint8_t border_nonzero; /* Before quantizing to eight bits per channel. */
} MiniGLRasterSampler;
int minigl_raster_upload_level(uint32_t id, uint32_t face, uint16_t level, uint16_t width,
                               uint16_t height, const uint32_t *rgba_pixels, int internal_rgb,
                               uint8_t klass, uint16_t internal_format, uint8_t framebuffer);
int minigl_raster_subimage_level(uint32_t id, uint32_t face, uint16_t level, uint16_t xoffset,
                                 uint16_t yoffset, uint16_t width, uint16_t height,
                                 const uint32_t *rgba_pixels, int internal_rgb);
/* 3D levels: `level_pixels` of a sub-image is the whole level, of which the
 * box at `origin` of `size` texels is copied. */
int minigl_raster_upload_volume(uint32_t id, uint16_t level, uint16_t width, uint16_t height,
                                uint16_t depth, const uint32_t *rgba_pixels, int internal_rgb,
                                uint8_t klass, uint16_t internal_format);
int minigl_raster_subimage_volume(uint32_t id, uint16_t level, const uint32_t origin[3],
                                  const uint32_t size[3], const uint32_t *level_pixels,
                                  int internal_rgb);
/* Sampler state of a name, applied to every face. */
void minigl_raster_tex_sampler(uint32_t id, const MiniGLRasterSampler *sampler);
void minigl_raster_drop_mip_levels_face(uint32_t id, uint32_t face, uint16_t keep);
/* Texture units 2..5 of the next wire draw: 16 floats per vertex (S,T,R,Q of
 * each unit), parallel to the object vertices; NULL uses the current texture
 * coordinates of the state. Set before and cleared after the draw. */
void minigl_raster_set_wire_extra_units(const float *extra);
void minigl_raster_draw_wire_v9(uint16_t mode, const float *object_vertices,
                                uint32_t count, uint32_t flags,
                                const uint32_t *edge_mask);
struct mw_blend_state;
/* Weight/index words are read from the validated wire vertices, in parallel
 * with the decoded object vertices. */
void minigl_raster_draw_wire_blended(uint16_t mode, const float *object_vertices,
                                     uint32_t count, uint32_t flags, const uint32_t *edge_mask,
                                     const struct mw_blend_state *blend,
                                     const uint8_t *weights, uint32_t stride);
struct mw_packed_indexed;
/* Draw a validated packed XYZ triangle list, keeping the indices for assembly. */
void minigl_raster_draw_wire_v9_indexed(const struct mw_packed_indexed *draw);
/* 1: drawn on hardware.  0: not started, the caller draws it the general
 * way.  -1: hardware accepted the draw and then refused it; the caller
 * decodes into `scratch` and calls minigl_raster_cpu_redraw. */
int minigl_raster_draw_packed_fast(const uint8_t *payload, uint32_t bytes,
                                   int indexed, float *scratch);
void minigl_raster_cpu_redraw(uint16_t mode, const float *object_vertices, uint32_t count);
struct mw_state;
void minigl_raster_set_wire_v9_state(const struct mw_state *state);
#ifdef MINIGL_HOST_TEST
void minigl_raster_test_retire_fences(void);
/* Nonzero: triangles take the scalar loops, not the batched renderer. */
void minigl_raster_test_scalar_only(int on);
uint8_t minigl_raster_test_command_buffer_count(void);
void minigl_raster_test_drop_gpu_texture(uint32_t texture_id);
#endif

#endif /* MINIGL_RASTER_H */
