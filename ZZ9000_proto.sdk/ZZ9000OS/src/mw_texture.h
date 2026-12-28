/*
 * ZZ9000 MiniGL Wire Protocol v9 Texture Manager
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MW_TEXTURE_H
#define MW_TEXTURE_H

#include <stdint.h>
#include <stddef.h>
#include "mw_types.h"
#include "minigl_pool.h"
#include "minigl_renderer.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Liveness (MW_CAP_LIVENESS). The service registers a hook that advances the
 * control block's work_progress. The wire dispatcher calls
 * mw_progress_step() before each command; texture conversion and mipmap
 * loops count their texels and take a step every MW_PROGRESS_TEXELS. */
#define MW_PROGRESS_TEXELS 16384U
typedef void (*mw_progress_hook)(void);
void mw_progress_set_hook(mw_progress_hook hook);
void mw_progress_step(void);
void mw_progress_texels(uint32_t texels);

#define MW_MAX_MIP_LEVELS 16U
#define MW_CUBE_FACES 6U
#define MW_TEXTURE_TARGET_NONE 0U
#define MW_TEXTURE_TARGET_2D 1U
#define MW_TEXTURE_TARGET_CUBE 2U
#define MW_TEXTURE_TARGET_3D 3U

typedef struct mw_texture {
    uint32_t id;
    uint16_t min_filter;
    uint16_t mag_filter;
    uint16_t wrap_s;
    uint16_t wrap_t;
    uint8_t  generate_mipmap;
    uint8_t  stale; /* 1: levels above the base are not known to be the regeneration of the base level held by the rasterizer */
    uint8_t  upload_lost; /* 1: an upload failed; the rasterizer's levels may hold old texels */
    uint8_t  valid;
    uint8_t  max_level;
    /* GL 1.3 targets and sampler state.  A cube map is six entries with the
     * same id: the face 0 entry carries the name's sampler state and every
     * face entry keeps a copy of it. */
    uint8_t  target;
    uint8_t  face;
    uint16_t wrap_r;
    uint8_t  border_nonzero;
    uint32_t base_level;
    uint32_t max_level_param; /* GL_TEXTURE_MAX_LEVEL */
    float    min_lod;
    float    max_lod;
    float    max_anisotropy;
    uint32_t border_color;
    uint16_t framebuffer_levels; /* Levels with framebuffer colour data. */
    uint8_t  klass[MW_MAX_MIP_LEVELS]; /* ZZ9K_MGL_TEXCLASS_* of the internal format */

    uint32_t widths[MW_MAX_MIP_LEVELS];
    uint32_t heights[MW_MAX_MIP_LEVELS];
    uint32_t depths[MW_MAX_MIP_LEVELS]; /* 1 for 2D and cube levels */
    uint32_t *pixels[MW_MAX_MIP_LEVELS];
    uint8_t  internal_rgb[MW_MAX_MIP_LEVELS];
    uint32_t base_format[MW_MAX_MIP_LEVELS];
    uint16_t internal_format[MW_MAX_MIP_LEVELS];
    uint8_t  indexed;
    uint8_t  *indices[MW_MAX_MIP_LEVELS];
    uint32_t pixel_addresses[MW_MAX_MIP_LEVELS];
    uint32_t index_addresses[MW_MAX_MIP_LEVELS];
    /* The name's own palette (GL_EXT_paletted_texture), kept on the face 0
     * entry; NULL until MW_COLOR_TABLE sets one. */
    uint8_t  (*palette)[4];
    uint32_t palette_width;
    uint32_t palette_address;
    /* A rectangle of pixels[0] that is behind the card's texture pages, which
     * alone hold what MW_TEXTURE_SPAN wrote there; card_w 0 when none. */
    uint16_t card_x, card_y, card_w, card_h;
} mw_texture;

typedef struct mw_texmgr_arena_chunk {
    uint8_t *memory;
    uint32_t address;
    uint32_t bytes;
    uint32_t free;
} mw_texmgr_arena_chunk;

typedef struct mw_texture_manager {
    mw_texture *textures;
    uint32_t capacity;
    uint32_t count;
    uint32_t card_pool_owner;
    uint32_t textures_address;
    mw_texmgr_arena_chunk arena_chunks[
        MINIGL_TEXTURE_CPU_ARENA_MAX_BYTES / MINIGL_TEXTURE_ARENA_GROW_BYTES];
    uint32_t arena_chunk_count;
    uint32_t arena_bytes;
    /* Brings a texture with a card rectangle up to date before it is handed
     * out.  card_owner is whose rasterizer holds the rectangle. */
    void (*card_settle)(void *card_owner, mw_texture *t);
    void *card_owner;
} mw_texture_manager;

/* What a base level sub-image left for the rasterizer to refresh.
 * MW_MIP_UPLOAD_ALL: every level above the base may differ from the
 * rasterizer's copy (full regeneration, explicit mips, or no generated
 * chain); the caller uploads each of them whole.
 * MW_MIP_UPLOAD_RECT: the chain was already the regeneration of the base level
 * and only the rectangles in rect[first .. levels] changed; no other level or
 * texel differs. The rectangles are never empty and reach the last level. */
#define MW_MIP_UPLOAD_ALL  0U
#define MW_MIP_UPLOAD_RECT 1U

typedef struct mw_mip_rect {
    uint16_t x, y, width, height;
} mw_mip_rect;

typedef struct mw_mip_update {
    uint8_t mode;
    uint8_t levels; /* last level of rect[] */
    uint8_t first;  /* first level of rect[]: the base level plus one */
    mw_mip_rect rect[MW_MAX_MIP_LEVELS];
} mw_mip_update;

/* mw_texmgr_find without bringing pixels[0] up to date, for a caller that
 * does not read it. */
mw_texture *mw_texmgr_peek(mw_texture_manager *tm, uint32_t id);
void mw_texmgr_init(mw_texture_manager *tm);
void mw_texmgr_init_owned(mw_texture_manager *tm, uint32_t card_pool_owner);
void mw_texmgr_destroy(mw_texture_manager *tm);

mw_texture *mw_texmgr_get_or_create(mw_texture_manager *tm, uint32_t id);
mw_texture *mw_texmgr_find(mw_texture_manager *tm, uint32_t id);
/* Entry of a cube face (face 0 for a 2D texture or the cube's master). */
mw_texture *mw_texmgr_find_face(mw_texture_manager *tm, uint32_t id, uint32_t face);
/* Creates or finds the face entry for an image operation and fixes the name's
 * target on first use.  NULL when the name already has the other target or
 * the table is full. */
mw_texture *mw_texmgr_get_or_create_target(mw_texture_manager *tm, uint32_t id,
                                           uint32_t face, uint32_t target);
void mw_texmgr_delete(mw_texture_manager *tm, uint32_t id);
void mw_texmgr_discard_indices(mw_texture_manager *tm, mw_texture *t);
/* Internal format properties: GL_RGB-like formats have no alpha channel. */
uint8_t mw_texmgr_internal_rgb(uint32_t internal_format);
uint8_t mw_texmgr_internal_class(uint32_t internal_format);

/* Expand a border or stored texel to the class's RGBA layout. ALPHA keeps
 * white RGB here for the classic texture environments; GL_COMBINE reads
 * that class with black RGB. */
static inline uint32_t mw_texmgr_apply_class(uint32_t texel, uint8_t klass)
{
    uint32_t luminance = texel >> 24;

    switch (klass) {
    case ZZ9K_MGL_TEXCLASS_RGB:
        return texel | 0xffU;
    case ZZ9K_MGL_TEXCLASS_LUMINANCE:
        return luminance * 0x01010100U | 0xffU;
    case ZZ9K_MGL_TEXCLASS_LUM_ALPHA:
        return luminance * 0x01010100U | (texel & 0xffU);
    case ZZ9K_MGL_TEXCLASS_INTENSITY:
        return luminance * 0x01010101U;
    case ZZ9K_MGL_TEXCLASS_ALPHA:
        return 0xffffff00U | (texel & 0xffU);
    default:
        return texel;
    }
}

static inline uint32_t mw_color_quantize(uint32_t channel, uint32_t max)
{
    return (channel * max + 127U) / 255U;
}

static inline uint32_t mw_color_expand(uint32_t channel, uint32_t max)
{
    return (channel * 255U + max / 2U) / max;
}

/* A render format key of zero stores RGBA8 unchanged. */
uint32_t mw_texmgr_render_format(const mw_texture *t, uint32_t level);
uint32_t mw_texmgr_render_texel(uint32_t format, uint32_t texel);
uint32_t mw_texmgr_render_mask(uint32_t format, uint32_t mask);


int mw_texmgr_allocate_level(mw_texture_manager *tm, mw_texture *t,
                             uint32_t level, uint32_t width, uint32_t height);
/* Texels of a level: width x height x depth. */
uint32_t mw_texmgr_level_texels(const mw_texture *t, uint32_t level);
/* Expands an index into RGBA8 through `palette` (0x000000ff past its width). */
uint32_t mw_texmgr_palette_texel(const uint8_t palette[256][4], uint32_t palette_width,
                                 uint32_t index);
/* Sets the name's own palette from `width` RGB or RGBA bytes. */
int mw_texmgr_set_palette(mw_texture_manager *tm, mw_texture *t, const uint8_t *data,
                          uint32_t width, uint32_t format);
int mw_texmgr_image_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                        const uint8_t palette[256][4], uint32_t palette_width);
int mw_texmgr_sub_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                      const uint8_t palette[256][4], uint32_t palette_width,
                      mw_mip_update *update);
/* mw_texmgr_sub_raw of level 0 with GL_RGB / GL_UNSIGNED_SHORT_5_6_5 pixels
 * in place (MW_TEXTURE_SPAN): `t` is a 2D texture with a level 0, `src` its
 * first big-endian source word and `pitch` the bytes between rows. */
int mw_texmgr_sub_rgb565(mw_texture_manager *tm, mw_texture *t, uint32_t xoffset,
                         uint32_t yoffset, uint32_t width, uint32_t height,
                         const uint8_t *src, size_t pitch, mw_mip_update *update);
/* Cube-map forms: the payload starts with the name and the face, followed by the
 * words of the 2D record after its name. */
int mw_texmgr_cube_image_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                             const uint8_t palette[256][4], uint32_t palette_width);
int mw_texmgr_cube_sub_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                           const uint8_t palette[256][4], uint32_t palette_width,
                           mw_mip_update *update);
/* 3D forms (MW_TEXTURE_3D_IMAGE_RAW and MW_TEXTURE_3D_SUB_RAW, the payload
 * from the name on).  A 3D sub-image regenerates the whole chain when the
 * texture generates mipmaps. */
int mw_texmgr_image_3d_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                           const uint8_t palette[256][4], uint32_t palette_width);
int mw_texmgr_sub_3d_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                         const uint8_t palette[256][4], uint32_t palette_width);
int mw_texmgr_param(mw_texture_manager *tm, uint32_t id, uint32_t pname, uint32_t value, float fvalue);
int mw_texmgr_generate_mips(mw_texture_manager *tm, mw_texture *t);
int mw_texmgr_generate_mips_from_zero(mw_texture_manager *tm, mw_texture *t);
/* The level GL_GENERATE_MIPMAP builds from (GL_TEXTURE_BASE_LEVEL clamped to
 * the levels held) and whether an image written to `level` regenerates the
 * chain. */
uint32_t mw_texmgr_base_level(const mw_texture *t);
int mw_texmgr_generates(const mw_texture *t, uint32_t level);

#ifdef __cplusplus
}
#endif

#endif /* MW_TEXTURE_H */
