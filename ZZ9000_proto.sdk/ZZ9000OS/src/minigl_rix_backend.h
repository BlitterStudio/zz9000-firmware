/*
 * MiniGL RasterIX backend.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef MINIGL_RIX_BACKEND_H
#define MINIGL_RIX_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#include "rix_cmd.h"
#include "rix_setup.h"
#include "rix_drv.h"
#include "minigl_renderer.h"
#include "minigl_pool.h"

#define MINIGL_RIX_CSR_BASE 0x83c60000U
#define MINIGL_RIX_FIFO_BASE 0x83c70000U
/* PL330 DMAC (secure APB view) and the channel used by MINIGL_RIX_DMA=1
 * builds to stream packet payloads into TDFD; UG585 Appendix B. */
#define MINIGL_RIX_DMAC_BASE 0xf8004000U
#define MINIGL_RIX_DMAC_CHANNEL 6U
#define MINIGL_RIX_DMAC_DS 0x000U
#define MINIGL_RIX_DMAC_FSRC 0x034U
#define MINIGL_RIX_DMAC_FTR(channel) (0x040U + (channel) * 4U)
#define MINIGL_RIX_DMAC_CSR(channel) (0x100U + (channel) * 8U)
#define MINIGL_RIX_DMAC_CPC(channel) (0x104U + (channel) * 8U)
#define MINIGL_RIX_DMAC_SAR(channel) (0x400U + (channel) * 0x20U)
#define MINIGL_RIX_DMAC_DAR(channel) (0x404U + (channel) * 0x20U)
#define MINIGL_RIX_DMAC_CCR(channel) (0x408U + (channel) * 0x20U)
#define MINIGL_RIX_DMAC_DBGSTATUS 0xd00U
/* S_AXI_HP3 AFI, the RasterIX EF memory port. */
#define MINIGL_RIX_AFI_BASE 0xf800b000U
#define MINIGL_RIX_TEXTURE_PAGE_BYTES 2048U
/* RasterIX EF accepts mailbox colour targets below texture-page alignment.
 * Keep the floor at the smallest alignment qualified by the xsim frames. */
#define MINIGL_RIX_MAILBOX_COLOR_ALIGNMENT 256U
#define MINIGL_RIX_COLOR_CACHE_LINE_BYTES 32U
#define MINIGL_RIX_WHITE_TEXTURE_BYTES MINIGL_RIX_TEXTURE_PAGE_BYTES
/* TextureSampler's sparse mip layout uses a 256x256x16-bit level-zero
 * address space plus a second half for the lower levels. */
#define MINIGL_RIX_TEXTURE_VIRTUAL_BYTES (256U * 256U * 2U * 2U)
#define MINIGL_RIX_TEXTURE_PAGES \
    (MINIGL_RIX_TEXTURE_VIRTUAL_BYTES / MINIGL_RIX_TEXTURE_PAGE_BYTES)
/* RasterIX uses 2 KiB pages and a 32-bit external address space.  Backing
 * begins only on first upload and grows to this card-pool bounded ceiling. */
#define MINIGL_RIX_TEXTURE_POOL_BYTES MINIGL_RIX_TEXTURE_POOL_MAX_BYTES
#define MINIGL_RIX_TEXTURE_POOL_PAGES \
    (MINIGL_RIX_TEXTURE_POOL_BYTES / MINIGL_RIX_TEXTURE_PAGE_BYTES)
/* The CPU rasterizer can retain this many texture identities.  RasterIX
 * residency is page-based and evicts unpinned LRU images on demand. */
#define MINIGL_RIX_MAX_TEXTURES ZZ9K_MINIGL_MAX_TEXTURES
/* Slots a texture id was last found in, indexed by id (see backend_texture). */
#define MINIGL_RIX_TEXTURE_HINTS 256U
#define MINIGL_RIX_COMMAND_BUFFERS 8U
#define MINIGL_RIX_SYNC_COMMAND_BUFFERS 2U
#define MINIGL_RIX_COMMAND_BYTES 0x00010000U
#define MINIGL_RIX_MAX_TRIANGLES 1024U
#define MINIGL_RIX_MAX_OPS 1024U
#define MINIGL_RIX_COMMAND_WORD_BUDGET 15000U


typedef uint32_t (*MiniGLRixReadFn)(void *context, uint32_t offset);
typedef void (*MiniGLRixWriteFn)(void *context, uint32_t offset, uint32_t value);
typedef void (*MiniGLRixCacheCleanFn)(void *context, uintptr_t address, size_t bytes);
typedef void (*MiniGLRixCacheInvalidateFn)(void *context, uintptr_t address,
                                           size_t bytes);
typedef void (*MiniGLRixFifoWordsFn)(void *context, const uint32_t *words,
                                     uint32_t count);
typedef void (*MiniGLRixBarrierFn)(void *context);
typedef int (*MiniGLRixDmaStreamFn)(void *context, uintptr_t source,
                                    uint32_t words, uint32_t burst_words);

/* Asynchronous DMA pair; when present the backend defers each packet's
 * boundary word until the transfer retires (see rix_drv.h). */
typedef int (*MiniGLRixDmaStartAsyncFn)(void *context, uintptr_t source,
                                        uint32_t words, uint32_t burst_words);
typedef int (*MiniGLRixDmaRetireFn)(void *context);
typedef int (*MiniGLRixDmaCompleteFn)(void *context);
typedef int (*MiniGLRixDmaStartNonblockingFn)(void *context, uintptr_t source,
                                               uint32_t words, uint32_t burst_words);
typedef int (*MiniGLRixDmaReadyFn)(void *context);
typedef int (*MiniGLRixDmaAbortFn)(void *context);
typedef void (*MiniGLRixYieldWaitFn)(void *context);
typedef int (*MiniGLRixCanParkFn)(void *context);
typedef void (*MiniGLRixFencePublishFn)(void *context, uintptr_t address,
                                        uint32_t sequence);
typedef uint32_t (*MiniGLRixOwnerForAddressFn)(void *context, uintptr_t address);
typedef void (*MiniGLRixQuarantineOwnerFn)(void *context, uint32_t owner);

/* MiniGLRixLevelSourceFn `face` of a 2D texture. */
#define MINIGL_RIX_FACE_2D 0xffU
/* MiniGLRixTexture.tile_axes.  WINDOW: the axis holds a window from
 * tile_x * 128 (tile_y * 128) rather than the whole level.  CLAMP: past the
 * end of the level its last texel is repeated; without it the level repeats. */
#define MINIGL_RIX_TILE_WINDOW_S 1U
#define MINIGL_RIX_TILE_WINDOW_T 2U
#define MINIGL_RIX_TILE_CLAMP_S 4U
#define MINIGL_RIX_TILE_CLAMP_T 8U
/* The image of one level of a 2D texture, or of a cube face (0..5), as the
 * CPU renderer keeps it: RGBA8 texels (0xRRGGBBAA), rows of `width`.  0 when
 * that level is not defined.  The backend builds tiles (see
 * MINIGL_RIX_TEXTURE_TILE) from it, and catches up dirty levels. */
typedef int (*MiniGLRixLevelSourceFn)(void *context, uint32_t id, uint8_t face, uint8_t level,
                                      const uint32_t **rgba, uint16_t *width,
                                      uint16_t *height);

typedef int (*MiniGLRixTexturePoolGrowFn)(void *context, size_t minimum_bytes,
                                          uint8_t **memory,
                                          uintptr_t *address, size_t *bytes);

typedef struct MiniGLRixPlatform {
    void *context;
    MiniGLRixReadFn csr_read;
    MiniGLRixWriteFn csr_write;
    MiniGLRixReadFn fifo_read;
    MiniGLRixWriteFn fifo_write;
    MiniGLRixFifoWordsFn fifo_write_words;
    MiniGLRixBarrierFn fifo_drain;
    MiniGLRixCacheCleanFn cache_clean;
    MiniGLRixCacheInvalidateFn cache_invalidate;
    MiniGLRixDmaStreamFn dma_stream;
    MiniGLRixDmaStartAsyncFn dma_start_async;
    MiniGLRixDmaRetireFn dma_retire;
    MiniGLRixDmaCompleteFn dma_complete;
    MiniGLRixDmaStartNonblockingFn dma_start_nonblocking;
    MiniGLRixDmaReadyFn dma_ready;
    MiniGLRixDmaAbortFn dma_abort;
    MiniGLRixYieldWaitFn yield_wait;
    MiniGLRixCanParkFn can_park;
    MiniGLRixFencePublishFn publish_fence;
    MiniGLRixOwnerForAddressFn owner_for_address;
    MiniGLRixQuarantineOwnerFn quarantine_owner;
    uint8_t *command_buffer[MINIGL_RIX_COMMAND_BUFFERS];
    uintptr_t command_address[MINIGL_RIX_COMMAND_BUFFERS];
    size_t command_capacity;
    uint8_t command_buffer_count;
    uint8_t async_feed;
    uint8_t submit_mode;
    uint32_t owner_generation;
    uint8_t *white_texture;
    uintptr_t white_texture_address;
    size_t white_texture_bytes;
    uint8_t *texture_memory;
    uintptr_t texture_address;
    size_t texture_bytes;
    MiniGLRixTexturePoolGrowFn grow_texture_pool;
    MiniGLRixLevelSourceFn level_source;
} MiniGLRixPlatform;
typedef struct MiniGLRixVertex {
    float x, y, z, reciprocal_w;
    uint32_t rgba;
    float s, t, q;
    float s1, t1, q1;
    /* Secondary colour (0xRRGGBBAA) of a draw that carries
     * ZZ9K_MGL_GL13_SECONDARY; its second pass draws it as the vertex
     * colour.  Read only for such a draw. */
    uint32_t spec;
    /* The fog coordinate the CPU interpolates for this vertex; it fogs by the
     * magnitude.  Read only for a fogged draw under an orthographic
     * projection. */
    float fog;
} MiniGLRixVertex;

#if defined(MINIGL_HOST_TEST)
/* What texture updates, and the draws after them, cost.  Host tests reset and
 * read these. */
typedef struct MiniGLRixWork {
    uint64_t texels_examined;  /* read to classify alpha and precision */
    uint64_t texels_resampled; /* source texels read by the resampler */
    uint64_t bytes_written;    /* to texture memory, copies included */
    uint32_t tiles_dropped;
    uint32_t tile_levels_filled;
} MiniGLRixWork;
extern MiniGLRixWork minigl_rix_work;
#define MINIGL_RIX_WORK(field, amount) (minigl_rix_work.field += (amount))
#else
#define MINIGL_RIX_WORK(field, amount) ((void)0)
#endif

/* Levels a RasterIX texture can hold: 256 texels a side is level 0, 1x1 is
 * level 8. */
#define MINIGL_RIX_MAX_LEVELS 9U
/* Levels of the largest texture the CPU renderer takes (4096 a side). */
#define MINIGL_RIX_TILED_LEVELS 13U
/* MiniGLRixTexture.valid of a tile: a window of a texture whose side is above
 * 256 texels, stored and sampled as a 2D texture of its own. */
#define MINIGL_RIX_TEXTURE_TILE 8U

/* The LOD controls of a texture as the CPU renderer reads them, copied by the
 * rasterizer whenever its texture state changes (minigl_rix_backend_tex_lod).
 * base_level is the clamped base level and last_level the last level of the
 * mip chain it starts, min(chain end, max level); complete says the levels
 * base_level..last_level exist at the sizes halving gives.  controlled is set
 * when the base level, max level, min LOD or max LOD is not the default. */
typedef struct MiniGLRixTextureLod {
    float min_lod, max_lod;
    uint8_t base_level, last_level, complete, controlled;
    /* Every level from 0 to 1x1 is there in level 0's storage format: the
     * classic CPU sampler takes the footprint only then (Texture.complete). */
    uint8_t chain;
} MiniGLRixTextureLod;

typedef struct MiniGLRixRect {
    uint16_t x, y, width, height;
} MiniGLRixRect;

typedef struct MiniGLRixTexture {
    uint32_t id;
    uint32_t last_used_fence;
    uint32_t incarnation;
    uint32_t lru_stamp;
    uint16_t levels;
    uint16_t required_levels;
    uint16_t page_count;
    uint16_t first_page;
    uint16_t min_filter;
    uint16_t mag_filter;
    uint16_t wrap_s;
    uint16_t wrap_t;
    uint16_t width;
    uint16_t height;
    uint8_t width_log2;
    uint8_t height_log2;
    uint8_t format;
    /* 0 free; 1 a 2D texture; 2 + face (0..5: +X -X +Y -Y +Z -Z) a cube face,
     * which is its own 2D residency entry; MINIGL_RIX_TEXTURE_TILE a tile.  A
     * 2D lookup matches 1 only, so it never returns a face or a tile and costs
     * no test beyond the one it always had. */
    uint8_t valid;
    /* A 2D texture whose level 0 is a power of two on both axes with a side
     * above 256: width, height and their log2 are the application's, levels
     * and required_levels count the application's levels, and the entry
     * holds no image (one page).  Draws sample its tiles. */
    uint8_t tiled;
    /* A tile: its first level is application level tile_level, and on an
     * axis of more than 256 texels at that level it holds the 256 texels
     * from tile_x * 128 (tile_y * 128), wrapping at the end of the axis. */
    uint8_t tile_level;
    uint16_t tile_x;
    uint16_t tile_y;
    /* A tile: MINIGL_RIX_TILE_* per axis. */
    uint8_t tile_axes;
    /* A 2D texture whose level 0 is not a power of two on both axes and has a
     * side above 256 (and none above 4096).  Its pages hold the reduced
     * image (width, height and the levels are that image's), and a draw of
     * unit 0 alone samples tiles of its own size instead. */
    uint8_t tileable;
    /* Behind level_source until a draw reads the pages. Reduced images use
     * an 8 x 8 cell mask, an unscaled image uses exact texel bounds. */
    uint16_t dirty_levels;
    union {
        uint64_t cells;
        MiniGLRixRect rect;
    } dirty[MINIGL_RIX_MAX_LEVELS];
    uint8_t deleted;
    uint8_t pin_count;
    /* Sampler state RasterIX cannot express exactly (anisotropy, a cube map, a
     * base level or LOD range that selects nothing); set by the rasterizer
     * from the CPU texture's parameters.  Mirrored repeat and clamp to border
     * are not part of it: the backend decides those from wrap_s and wrap_t and
     * the WRAP capability.  The LOD controls are not either: lod says what
     * they are and the backend draws them when the LOD capability is there. */
    uint8_t gl13_sampler;
    uint8_t gl13_class;
    MiniGLRixTextureLod lod;
    /* Per level, set by the upload that defines it: the stored image has
     * another size than the one the application defined, and the precision
     * the stored format lost (RIX_COMBINE_*; the alpha bit also marks an
     * RGB565 level that dropped alpha). */
    uint16_t levels_resampled;
    uint16_t framebuffer_levels;
    uint8_t level_input_loss[MINIGL_RIX_TILED_LEVELS];
} MiniGLRixTexture;

typedef enum MiniGLRixRecordedOpType {
    MINIGL_RIX_OP_CLEAR,
    MINIGL_RIX_OP_DRAW
} MiniGLRixRecordedOpType;

typedef struct MiniGLRixRecordedOp {
    ZZ9KMiniGLPacketSetState state;
    size_t first_triangle;
    size_t triangle_count;
    uint32_t color;
    uint32_t depth;
    uint32_t mask;
    uint32_t texture_incarnation;
    uint32_t texture1_incarnation;
    uint16_t texture_slot;
    uint16_t texture1_slot;
    uint16_t min_filter;
    uint16_t mag_filter;
    uint16_t wrap_s;
    uint16_t wrap_t;
    uint16_t texture1_min_filter;
    uint16_t texture1_mag_filter;
    uint16_t texture1_wrap_s;
    uint16_t texture1_wrap_t;
    /* TMU0 LOD register of each pass and the levels it needs resident,
     * computed when the op was recorded. */
    RixTextureLodState lod[2];
    uint16_t levels_needed[2];
    RixScissor scissor;          /* translated once for every triangle in this draw */
    float depth_base;
    /* The fog the draw was recorded with (see backend_fog_base): the base
     * distance its LUT is built from, and the factor applied to every
     * vertex's reciprocal w.  0 and 1 when fog is off.  Under an orthographic
     * projection fog_base is 0 and every triangle of the op has the fog
     * coordinate fog_distance (NaN until its first triangle). */
    float fog_base;
    float fog_w_scale;
    float fog_distance;
    float depth_scale;
    uint8_t two_pass;
    uint8_t type;
    uint8_t inherits_state;   /* same state as the previous op: emit none */
    uint8_t batched;          /* two-pass: every pass-0 triangle, then every pass 1 */
    uint8_t fogged;           /* batched: a third pass adds the fog colour's share */
    uint8_t secondary;        /* two-pass: pass 1 is the secondary colour, no texture */
    uint8_t secondary_first;  /* secondary: pass 1 runs first, pass 0 adds (backend_emit_state) */
    uint8_t scissor_empty;
    uint8_t depth_remap;
    uint8_t cube;             /* 0, or 1 + the face of a unit-0 cube draw (scale S,T,Q together) */
    uint8_t tiled;            /* unit 0 samples the tiles of a texture above 256 */
    /* A draw that takes tiles or the reduced image of a tileable texture per
     * triangle (MiniGLRixChoose); tiled says which this op samples. */
    uint8_t choose;
    /* 0, or 1 + the side of MiniGLRixFilterSplit the op samples. */
    uint8_t filter_split;
} MiniGLRixRecordedOp;

/* A draw whose unit 0 texture magnifies with another filter than the one it
 * minifies with (backend_filter_split_plan).  RasterIX applies one filter to
 * every sample, so the draw is cut into rectangles where the CPU renderer
 * magnifies throughout (side 0) or minifies throughout (side 1), and each
 * side samples the texture with its own filters, LOD register and levels. */
typedef struct MiniGLRixFilterSplit {
    uint16_t min_filter[2], mag_filter[2];
    uint16_t levels_needed[2];
    RixTextureLodState lod[2];
    /* Level 0's size, and the largest squared texel step (rho^2) the CPU
     * renderer magnifies at: the classic sampler with its analytic gradient
     * (legacy, used when `legacy` is set) and the extended one with its
     * differences to the next pixel (ext). */
    float width, height, legacy_limit, ext_limit;
    uint8_t legacy;
} MiniGLRixFilterSplit;

/* A rectangle of a split-filter triangle, x1 and y1 exclusive, and the whole
 * repeats its coordinates are centred by. */
typedef struct MiniGLRixFilterRect {
    uint16_t x0, y0, x1, y1;
    float shift_s, shift_t;
} MiniGLRixFilterRect;

#define MINIGL_RIX_FILTER_DEFERRED 128U

/* A draw of a tileable texture that may sample its reduced image: that
 * image's sampler, the texels of the level the tiles would sample, and the
 * texels a pixel from which the reduced image loses nothing (both axes). */
typedef struct MiniGLRixChoose {
    uint32_t id;
    uint16_t min_filter, mag_filter, wrap_s, wrap_t;
    uint16_t needed;
    RixTextureLodState lod;
    float texels_s, texels_t;
    float least_s, least_t;
    /* The last triangle that decided: S/Q, T/Q and Q at the target's
     * corners, and its side (-1: none yet). */
    float at[4][3];
    int8_t side;
} MiniGLRixChoose;

/* What a draw of a tiled texture samples, taken from the texture when the
 * draw begins (backend_record_draw).  Levels are the application's. */
typedef struct MiniGLRixTileDraw {
    uint32_t id;
    uint16_t min_filter, mag_filter, wrap_s, wrap_t;
    uint8_t width_log2, height_log2;
    /* The texels of an axis of level `low` that is not a power of two (such a
     * draw is not mipmapped), 0 for a power-of-two axis. */
    uint16_t texels_s, texels_t;
    uint8_t format, gl13_class;
    /* Levels the CPU renderer can sample: low..high, as the LOD register
     * would hold them (low == high without mipmapping). */
    uint8_t low, high;
    uint8_t mip, trilinear;
    /* The unit's LOD bias (0 without mipmapping) and its register fields. */
    float bias;
    RixTextureLodState lod;
} MiniGLRixTileDraw;


typedef enum MiniGLRixRingState {
    MINIGL_RIX_RING_FREE,
    MINIGL_RIX_RING_BUILDING,
    MINIGL_RIX_RING_QUEUED,
    MINIGL_RIX_RING_FEEDING,
    MINIGL_RIX_RING_RENDERING
} MiniGLRixRingState;

typedef struct MiniGLRixBackend {
    struct rix_drv driver;
    MiniGLRixPlatform platform;
    RixTriangle triangles[MINIGL_RIX_MAX_TRIANGLES];
    RixTriangle texture1_triangles[MINIGL_RIX_MAX_TRIANGLES];
    MiniGLRixRecordedOp ops[MINIGL_RIX_MAX_OPS];
    ZZ9KMiniGLPacketSetState state;
    uint32_t color_address, depth_address;
    uint32_t stencil_address, stencil_target_address;
    uint32_t mailbox_color_address;
    uint16_t width, height;
    /* Rows per band (minigl_target_band_rows); below height, flush sends
     * the recorded ops once per band. */
    uint16_t band_rows;
    uint8_t current_buffer;
    uint8_t next_buffer;
    uint8_t available;
    uint8_t force_cpu;
    uint8_t collecting;
    /* A continuing flush has submitted part of the draw being recorded. */
    uint8_t draw_submitted;
    /* The triangles being added draw a point's square or a line: polygon
     * offset, which GL applies to polygons only, leaves them alone. */
    uint8_t primitive_triangles;
    /* Tie rules for the edges of the triangle being added, set by
     * minigl_rix_backend_add_line (BACKEND_EDGES in the .c); 0 keeps
     * RasterIX's own rule. */
    uint8_t edge_rules;
    /* What the current projection allows for fog, set by
     * minigl_rix_backend_set_projection: the near and far eye distances (far 0
     * is unbounded) and the clip w per unit of eye distance.  fog_near 0 means the projection cannot carry fog, unless
     * fog_ortho says it is orthographic. */
    float fog_near, fog_far, fog_clip_scale;
    uint8_t fog_ortho;
    uint8_t frame_active;
    uint8_t needs_color_read;
    uint8_t needs_depth_read;
    uint8_t surface_rgb565;
    uint8_t error;
    /* Why the last draw left the hardware path (MINIGL_RIX_REJECT_*). */
    uint8_t reject_stage;
    uint32_t pending_fence[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t submitted_command_words[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t submission_sequence[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t entry_owner_generation[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t pending_command_owner[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t pending_color_owner[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t pending_depth_owner[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t pending_stencil_owner[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t next_submission_sequence;
    uint32_t next_feed_sequence;
    uint8_t pending[MINIGL_RIX_COMMAND_BUFFERS];
    uint8_t pending_pins[MINIGL_RIX_COMMAND_BUFFERS][MINIGL_RIX_MAX_TEXTURES];
    uint8_t recorded_pins[MINIGL_RIX_MAX_TEXTURES];
    uint8_t ring_state[MINIGL_RIX_COMMAND_BUFFERS];
    uint8_t feed_buffer;
    uint8_t command_buffer_count;
    uint8_t wait_reason;
    uint8_t error_report_pending;
    uint32_t error_result;
    uint32_t error_buffer_index;
    const char *error_operation;
    uint32_t pending_color_address[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t pending_stencil_address[MINIGL_RIX_COMMAND_BUFFERS];
    struct rix_drv_feed feed;
    MiniGLRixTexture textures[MINIGL_RIX_MAX_TEXTURES];
    uint16_t texture_hint[MINIGL_RIX_TEXTURE_HINTS];
    /* The textures TMU0 and the lightmap pass sample.  While unit1_alone is
     * set (unit 1 textured with unit 0 off, minigl_rix_backend_set_state),
     * bound_texture holds unit 1's binding and bound_texture1 unit 0's. */
    uint32_t bound_texture;
    uint32_t bound_texture1;
    uint8_t unit1_alone;
    uint32_t lru_clock;
    uint32_t texture_incarnation_clock;
    size_t triangle_count;
    size_t op_count;
    size_t command_words_estimate;
    /* Direct packet: ring slot packet_buffer is BUILDING and `packet` is its command list
     * so far (frame header and ops [0, packet_ops)); flush appends the staged ops. */
    RixCmdWriter packet;
    size_t packet_ops;
    size_t packet_mark;          /* byte offset in `packet` where the last direct op starts */
    uint8_t packet_held;
    uint8_t packet_buffer;
    uint8_t cube_face;           /* face the current cube draw samples next */
    /* Fence-pixel cache invalidates issued by retirement polls. */
    uint32_t cache_invalidates;
    uint8_t wait_active;
    uint8_t wait_watchdog_reason;
    uint16_t draw_first_op;      /* first op of the draw being collected */
    MiniGLRixTileDraw tile;      /* the tiled texture of the draw being collected */
    MiniGLRixFilterSplit filter_split; /* the split filters of the draw being collected */
    MiniGLRixChoose choose;      /* the choose draw being collected */
    /* Rectangles of the side a split-filter triangle draws second. */
    MiniGLRixFilterRect filter_deferred[MINIGL_RIX_FILTER_DEFERRED];
    uint16_t filter_deferred_count;
    /* Rectangles the tiled draw being collected has recorded; only bounded
     * while nothing of it has reached the hardware. */
    uint32_t tile_regions;
    uint64_t wait_started_us;
    uint64_t wait_last_dump_us;
    /* Called before the pages of 2D texture `id` are given up for another use,
     * while they still hold its texels. */
    void (*release_hook)(uint32_t id);
} MiniGLRixBackend;

/* Writes big-endian R5G6B5 words into level 0 of RGB565 texture `id`, whose
 * only level it is.  0, with nothing written, when `id` is not such a
 * texture. */
int minigl_rix_backend_write_565(MiniGLRixBackend *backend, uint32_t id, uint16_t xoffset,
                                 uint16_t yoffset, uint16_t width, uint16_t height,
                                 const uint8_t *source, size_t pitch);
/* A rectangle of level 0 of texture `id` back from its pages as RGBA8 texels,
 * `stride` of them a row.  0 when the pages are gone. */
int minigl_rix_backend_read_565(MiniGLRixBackend *backend, uint32_t id, uint16_t xoffset,
                                uint16_t yoffset, uint16_t width, uint16_t height,
                                uint32_t *rgba, size_t stride);
/* Executes at most one FIFO feed/completion step. It never waits. Only a
 * PARKED step polls fences, so an idle feed step touches no hardware. */
int minigl_rix_backend_try_feed(MiniGLRixBackend *backend, uint32_t source);
/* Queued or partly fed command buffers exist: feed steps can progress. */
int minigl_rix_backend_feed_pending(const MiniGLRixBackend *backend);
/* Asynchronous ring buffers submitted and not yet retired: queued, feeding
 * or rendering. */
int minigl_rix_backend_work_outstanding(const MiniGLRixBackend *backend);
/* 1 while wire dispatch must keep waiting for ARM ring retirement. */
int minigl_rix_backend_service_wait_blocks(MiniGLRixBackend *backend);
/* One step of a forced stop.  DONE once no command memory can still be
 * read: inline packets dropped, or every committed DDR list fenced and the
 * engine idle.  BLOCKED while a list is still being pushed or executed. */
int minigl_rix_backend_abort_feed(MiniGLRixBackend *backend);

/* Probe only the versioned CSR identity contract. This is the sole CSR access
 * permitted before the RasterIX ABI has been validated. */
int minigl_rix_backend_probe_platform(const MiniGLRixPlatform *platform);
/* Validates the RasterIX CSR identity before rix_drv_init can access it. */
void minigl_rix_backend_init(MiniGLRixBackend *backend,
                             const MiniGLRixPlatform *platform);
/* Reinitialize a backend whose lifetime is already known. A retained failed
 * self-test fence keeps its command buffer owned until it lands. */
void minigl_rix_backend_reinit(MiniGLRixBackend *backend,
                               const MiniGLRixPlatform *platform);
void minigl_rix_backend_reset(MiniGLRixBackend *backend);
int minigl_rix_backend_available(const MiniGLRixBackend *backend);
/* True when the cached CSR TEXTURE capability reports WRAP: the TMU honours
 * mirrored repeat and clamp to border. */
int minigl_rix_backend_wrap_capable(const MiniGLRixBackend *backend);
/* True when the cached CSR TEXTURE capability reports LOD: render-config
 * register 19 sets level clamps and a LOD bias. */
int minigl_rix_backend_lod_capable(const MiniGLRixBackend *backend);
void minigl_rix_backend_set_state(MiniGLRixBackend *backend,
                                  const ZZ9KMiniGLPacketSetState *state);
/* Tells the backend the modelview and projection matrices (column-major, as
 * GL).  Fog runs on RasterIX only when the projection is a perspective one
 * that makes the clip w proportional to the eye distance; the backend keeps
 * the near distance and the scale that need. */
void minigl_rix_backend_set_projection(MiniGLRixBackend *backend,
                                       const float *modelview, const float *projection);
struct mw_stage_state;
/* Compile unit 0 into the state snapshot copied by the hardware recorder. */
void minigl_rix_backend_map_combine(ZZ9KMiniGLPacketSetState *state,
                                    const struct mw_stage_state *stage);
void minigl_rix_backend_bind_texture(MiniGLRixBackend *backend, uint16_t unit, uint32_t id);

/* begin_draw/add_triangle/end_draw record a draw in the active frame.  The
 * frame is band-replayed and submitted at drain or the next required hand-off. */
/* RasterIX addresses a 256 KiB virtual texture: level 0 begins at zero and
 * later mip levels occupy the sparse page layout used by TextureSampler. */
/* Additional format bits: internal format GL_RGB5_A1, framebuffer colour data
 * and its texture class. */
#define MINIGL_RIX_TEXTURE_RGB5_A1 (1U << 10U)
#define MINIGL_RIX_TEXTURE_FRAMEBUFFER (1U << 11U)
#define MINIGL_RIX_TEXTURE_CLASS_SHIFT 12U

int minigl_rix_backend_upload_texture(MiniGLRixBackend *backend, uint32_t id,
                                      uint16_t level, const uint32_t *rgba,
                                      uint16_t width, uint16_t height,
                                      uint16_t format);
/* Updates a sub-rectangle. With level_source, the renderer's copy must
 * already contain the new pixels: the pages may be updated at draw time.
 * Earlier command buffers retain their original version. */
int minigl_rix_backend_subimage_texture(MiniGLRixBackend *backend, uint32_t id,
                                        uint16_t level, uint16_t xoffset,
                                        uint16_t yoffset, uint16_t width,
                                        uint16_t height, const uint32_t *rgba,
                                        uint16_t source_width,
                                        uint16_t source_height);
void minigl_rix_backend_tex_params(MiniGLRixBackend *backend, uint32_t id,
                                   uint16_t min_filter, uint16_t mag_filter,
                                   uint16_t wrap_s, uint16_t wrap_t);
/* Marks a texture whose GL 1.3 sampler parameters the hardware cannot render. */
void minigl_rix_backend_tex_gl13(MiniGLRixBackend *backend, uint32_t id,
                                 int unsupported, uint8_t klass);
/* Records the texture's LOD controls.  Without the LOD capability a
 * controlled texture stays on the CPU. */
void minigl_rix_backend_tex_lod(MiniGLRixBackend *backend, uint32_t id,
                                const MiniGLRixTextureLod *lod);
void minigl_rix_backend_delete_texture(MiniGLRixBackend *backend, uint32_t id);
/* One face of a cube map, stored and sampled as its own 2D texture. */
int minigl_rix_backend_upload_face(MiniGLRixBackend *backend, uint32_t id,
                                   uint8_t face, uint16_t level,
                                   const uint32_t *rgba, uint16_t width,
                                   uint16_t height, uint16_t format);
/* The face counterpart of minigl_rix_backend_subimage_texture. */
int minigl_rix_backend_subimage_face(MiniGLRixBackend *backend, uint32_t id,
                                     uint8_t face, uint16_t level, uint16_t xoffset,
                                     uint16_t yoffset, uint16_t width,
                                     uint16_t height, const uint32_t *rgba,
                                     uint16_t source_width, uint16_t source_height);
void minigl_rix_backend_delete_face(MiniGLRixBackend *backend, uint32_t id,
                                    uint8_t face);
void minigl_rix_backend_delete_faces(MiniGLRixBackend *backend, uint32_t id);
int minigl_rix_backend_face_resident(const MiniGLRixBackend *backend,
                                     uint32_t id, uint8_t face);
/* 0 when the backend's image of the name (or cube face) lacks `level`: an
 * image that was replaced whole starts again with the levels sent since. */
int minigl_rix_backend_holds_level(const MiniGLRixBackend *backend, uint32_t id, int cube,
                                   uint8_t face, uint16_t level);
/* Sampler state of one face.  Wrap is forced to clamp-to-edge, matching the
 * CPU cube sampler. */
void minigl_rix_backend_sync_face(MiniGLRixBackend *backend, uint32_t id,
                                  uint8_t face, uint16_t min_filter,
                                  uint16_t mag_filter, uint8_t klass,
                                  int unsupported,
                                  const MiniGLRixTextureLod *lod);
/* Retarget the open cube op at `face`, or start a new op when the current
 * one already has triangles.  Consecutive triangles of one face share an op. */
int minigl_rix_backend_cube_face(MiniGLRixBackend *backend, uint8_t face);
/* 1 when S, T and Q whose largest magnitude is `extent` can be scaled by a
 * power of two into [2, 4), the rule every cube triangle and point follows.
 * The caller checks before it records, since a refusal after the draw has
 * reached the hardware cannot be taken back. */
int minigl_rix_backend_cube_scale_ok(float extent);
/* True only while all RasterIX page mappings for this texture are resident. */
int minigl_rix_backend_texture_resident(const MiniGLRixBackend *backend, uint32_t id);
/* RasterIX AXI read and write address counts (profiling; wrap at 2^32). */
int minigl_rix_backend_mem_counters(const MiniGLRixBackend *backend, uint32_t *reads,
                                    uint32_t *writes);
int minigl_rix_backend_begin_draw(MiniGLRixBackend *backend, uint16_t width,
                                  uint16_t height, uint32_t color_address,
                                  uint32_t depth_address);
int minigl_rix_backend_add_triangle(MiniGLRixBackend *backend,
                                    const MiniGLRixVertex *a,
                                    const MiniGLRixVertex *b,
                                    const MiniGLRixVertex *c);
/* Queues what the two triangles of add_triangle would for a point's pixel
 * square x_first..x_last by y_first..y_last (top-down screen rows), all
 * vertices carrying `vertex`' attributes (its x and y are not read).  Same
 * result and return convention as the two calls. */
int minigl_rix_backend_add_point_square(MiniGLRixBackend *backend, int x_first,
                                        int y_first, int x_last, int y_last,
                                        const MiniGLRixVertex *vertex);
/* Queues a width-1 line from `a` to `b` (screen pixels, rows top-down, the
 * endpoints not equal) as two triangles that cover the pixels the CPU's
 * line_screen covers: along the major axis every pixel whose centre lies
 * between the endpoints, ends included, and in each such column (row) the
 * one pixel whose centre lies in [c - 1/2, c + 1/2) of the line's crossing
 * c.  RasterIX rounds the endpoints to 1/32 pixel first, as it does a
 * triangle's vertices.  Attributes vary along the line as the CPU
 * interpolates them.  Same return convention as add_triangle. */
int minigl_rix_backend_add_line(MiniGLRixBackend *backend, const MiniGLRixVertex *a,
                                const MiniGLRixVertex *b);
int minigl_rix_backend_end_draw(MiniGLRixBackend *backend, uint32_t color_address,
                                uint32_t depth_address);
void minigl_rix_backend_abort_draw(MiniGLRixBackend *backend);
int minigl_rix_backend_clear(MiniGLRixBackend *backend, uint16_t width,
                             uint16_t height, uint32_t color_address,
                             uint32_t depth_address, uint32_t mask,
                             uint32_t rgba, uint32_t depth);
/* The CPU buffer and the RasterIX target share storage.  These functions
 * perform the ordered in-place format hand-off around mixed execution. */
int minigl_rix_backend_prepare_target(MiniGLRixBackend *backend,
                                      uint32_t *rgba, size_t pixels);
int minigl_rix_backend_make_cpu_visible(MiniGLRixBackend *backend,
                                        uint32_t *rgba, size_t pixels);
int minigl_rix_backend_surface_is_rgb565(const MiniGLRixBackend *backend);
/* The next colour target can have a different layout from the retired one. */
void minigl_rix_backend_discard_target(MiniGLRixBackend *backend, int rgb565);
/* Completion is the ownership hand-off: no CPU access may occur before it. */
int minigl_rix_backend_drain(MiniGLRixBackend *backend);
int minigl_rix_backend_set_color_byte_swap(MiniGLRixBackend *backend, int enabled);
/* Finish the current frame's command stream without waiting for its fence.
 * `poll` returns true only after every submitted stream has reached its fence. */
int minigl_rix_backend_submit(MiniGLRixBackend *backend);
int minigl_rix_backend_poll(MiniGLRixBackend *backend);
/* True once no submitted work for the colour target at `address` remains
 * unretired; later targets may still be rendering.  One feed and retirement
 * observation, no wait. */
int minigl_rix_backend_target_ready(MiniGLRixBackend *backend, uintptr_t address);
/* Waits until that target is ready without draining later targets. */
int minigl_rix_backend_wait_target(MiniGLRixBackend *backend, uintptr_t address);
/* One non-blocking hardware-idle observation without retiring ownership. */
int minigl_rix_backend_engine_idle(MiniGLRixBackend *backend);
/* Retains every owner referenced by a committed list that did not retire. */
void minigl_rix_backend_quarantine_outstanding(MiniGLRixBackend *backend);
/* Releases pins and retired copy-on-write pages without waiting. The caller
 * must already have stopped PL330 and RasterIX; a live engine may still
 * sample those pages. */
void minigl_rix_backend_abandon(MiniGLRixBackend *backend);
uint32_t minigl_rix_backend_eval_fallback(const MiniGLRixBackend *backend);
const char *minigl_rix_backend_fallback_name(uint32_t reason);
void minigl_rix_backend_log_fallback(uint32_t reason);
void minigl_rix_backend_log_context_backend(const MiniGLRixBackend *backend);
#ifdef MINIGL_HOST_TEST
void minigl_rix_backend_test_retire_fences(MiniGLRixBackend *backend);
void minigl_rix_backend_test_refresh(MiniGLRixBackend *backend);
uint8_t minigl_rix_backend_test_command_buffer_count(const MiniGLRixBackend *backend);
size_t minigl_rix_backend_test_command_words(const MiniGLRixBackend *backend);
#endif

/* Stage at which RasterIX refused a draw that eval_fallback accepts. */
#define MINIGL_RIX_REJECT_NONE          0U
#define MINIGL_RIX_REJECT_MODE          1U
#define MINIGL_RIX_REJECT_UNAVAILABLE   2U
#define MINIGL_RIX_REJECT_MULTITEXTURE  3U
#define MINIGL_RIX_REJECT_STATE         4U
#define MINIGL_RIX_REJECT_TARGET_FLUSH  5U
#define MINIGL_RIX_REJECT_START_FRAME   6U
#define MINIGL_RIX_REJECT_OP_FLUSH      7U
#define MINIGL_RIX_REJECT_RECORD        8U
#define MINIGL_RIX_REJECT_SCISSOR       9U
#define MINIGL_RIX_REJECT_TEXTURE1     10U
#define MINIGL_RIX_REJECT_BUDGET       11U
#define MINIGL_RIX_REJECT_END_TARGET   12U
#define MINIGL_RIX_REJECT_PREPARE_TARGET 13U
/* An orthographic fog triangle whose vertices lie at different distances. */
#define MINIGL_RIX_REJECT_FOG          14U
#define MINIGL_RIX_REJECT_STAGES       15U
/* One line per stage per context: the stage and the draw state. */
void minigl_rix_backend_log_reject(const MiniGLRixBackend *backend, uint16_t mode);

#endif /* MINIGL_RIX_BACKEND_H */
