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

#ifdef __cplusplus
extern "C" {
#endif

#define MW_MAX_MIP_LEVELS 16U

typedef struct mw_texture {
    uint32_t id;
    uint16_t min_filter;
    uint16_t mag_filter;
    uint16_t wrap_s;
    uint16_t wrap_t;
    uint8_t  generate_mipmap;
    uint8_t  stale; /* 1: levels from 1 up are not known to be the regeneration of level 0 held by the rasterizer */
    uint8_t  valid;
    uint8_t  max_level;

    uint32_t widths[MW_MAX_MIP_LEVELS];
    uint32_t heights[MW_MAX_MIP_LEVELS];
    uint32_t *pixels[MW_MAX_MIP_LEVELS];
    uint8_t  internal_rgb[MW_MAX_MIP_LEVELS];
    uint32_t base_format[MW_MAX_MIP_LEVELS];
    uint8_t  indexed;
    uint8_t  *indices[MW_MAX_MIP_LEVELS];
    uint32_t pixel_addresses[MW_MAX_MIP_LEVELS];
    uint32_t index_addresses[MW_MAX_MIP_LEVELS];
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
} mw_texture_manager;

/* What a level 0 sub-image left for the rasterizer to refresh.
 * MW_MIP_UPLOAD_ALL: every level from 1 up may differ from the rasterizer's
 * copy (full regeneration, explicit mips, or no generated chain); the caller
 * uploads each of them whole.
 * MW_MIP_UPLOAD_RECT: the chain was already the regeneration of level 0 and
 * only the rectangles in rect[1 .. levels] changed; no other level or texel
 * differs. The rectangles are never empty and reach the last level. */
#define MW_MIP_UPLOAD_ALL  0U
#define MW_MIP_UPLOAD_RECT 1U

typedef struct mw_mip_rect {
    uint16_t x, y, width, height;
} mw_mip_rect;

typedef struct mw_mip_update {
    uint8_t mode;
    uint8_t levels;
    mw_mip_rect rect[MW_MAX_MIP_LEVELS];
} mw_mip_update;

void mw_texmgr_init(mw_texture_manager *tm);
void mw_texmgr_init_owned(mw_texture_manager *tm, uint32_t card_pool_owner);
void mw_texmgr_destroy(mw_texture_manager *tm);

mw_texture *mw_texmgr_get_or_create(mw_texture_manager *tm, uint32_t id);
mw_texture *mw_texmgr_find(mw_texture_manager *tm, uint32_t id);
void mw_texmgr_delete(mw_texture_manager *tm, uint32_t id);
void mw_texmgr_discard_indices(mw_texture_manager *tm, mw_texture *t);


int mw_texmgr_allocate_level(mw_texture_manager *tm, mw_texture *t,
                             uint32_t level, uint32_t width, uint32_t height);
int mw_texmgr_image_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                        const uint8_t palette[256][4], uint32_t palette_width);
int mw_texmgr_sub_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                      const uint8_t palette[256][4], uint32_t palette_width,
                      mw_mip_update *update);
int mw_texmgr_param(mw_texture_manager *tm, uint32_t id, uint32_t pname, uint32_t value, float fvalue);
int mw_texmgr_generate_mips(mw_texture_manager *tm, mw_texture *t);

#ifdef __cplusplus
}
#endif

#endif /* MW_TEXTURE_H */
