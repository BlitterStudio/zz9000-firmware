/*
 * ZZ9000 MiniGL Wire Protocol v9 Texture Manager Implementation
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "mw_texture.h"
#if (defined(__arm__) && !defined(MINIGL_HOST_TEST) && !defined(MINIGL_MODULE)) || defined(MINIGL_CARD_POOL_TEST)
#include "card_pool.h"
#define MW_TEXMGR_CARD_POOL 1
#else
#define MW_TEXMGR_CARD_POOL 0
#endif
#include <stdlib.h>
#include <string.h>

static uint32_t mw_tex_raw_scalar_bytes(uint32_t type)
{
    return (type == 0x1400 || type == 0x1401) ? 1U :
           (type == 0x1402 || type == 0x1403) ? 2U : 4U;
}

static uint32_t mw_tex_raw_components(uint32_t format)
{
    switch (format) {
    case 0x1900:
    case 0x1903:
    case 0x1906:
    case 0x1909:
    case 0x8049:
        return 1U;
    case 0x190a:
        return 2U;
    case 0x1907: /* GL_RGB */
        return 3U;
    default:
        return 4U;
    }
}

static uint32_t mw_tex_raw_word(const uint8_t *p, uint32_t bytes, int swap)
{
    uint32_t value = 0;
    uint32_t i;
    for (i = 0; i < bytes; ++i)
        value = (value << 8) | p[swap ? (bytes - 1 - i) : i];
    return value;
}

static uint8_t mw_tex_raw_scalar(const uint8_t *p, uint32_t type, int swap)
{
    switch (type) {
    case 0x1401: /* GL_UNSIGNED_BYTE */
        return *p;
    case 0x1400: { /* GL_BYTE */
        int8_t v = (int8_t)*p;
        return v < 0 ? 0U : (uint8_t)(((uint32_t)v * 255U) / 127U);
    }
    case 0x1403: /* GL_UNSIGNED_SHORT */
        return (uint8_t)(mw_tex_raw_word(p, 2, swap) >> 8);
    case 0x1402: { /* GL_SHORT */
        int16_t v = (int16_t)mw_tex_raw_word(p, 2, swap);
        return v < 0 ? 0U : (uint8_t)(((uint32_t)v * 255U) / 32767U);
    }
    case 0x1405: /* GL_UNSIGNED_INT */
        return (uint8_t)(mw_tex_raw_word(p, 4, swap) >> 24);
    case 0x1404: { /* GL_INT */
        int32_t v = (int32_t)mw_tex_raw_word(p, 4, swap);
        return v < 0 ? 0U : (uint8_t)((uint32_t)v / 8421504U);
    }
    case 0x1406: { /* GL_FLOAT */
        uint32_t bits = mw_tex_raw_word(p, 4, swap);
        float val;
        memcpy(&val, &bits, sizeof(val));
        if (val <= 0.0f) return 0U;
        return val >= 1.0f ? 255U : (uint8_t)(val * 255.0f + 0.5f);
    }
    default:
        return 0U;
    }
}

static uint32_t mw_tex_raw_pixel(const uint8_t *p, uint32_t format, uint32_t type, int swap)
{
    uint8_t r, g, b, a;

    if (format == MW_RAW_ARGB_4444) {
        uint32_t val = mw_tex_raw_word(p, 2, swap);
        r = (uint8_t)(((val >> 8) & 15U) * 17U);
        g = (uint8_t)(((val >> 4) & 15U) * 17U);
        b = (uint8_t)((val & 15U) * 17U);
        a = (uint8_t)(((val >> 12) & 15U) * 17U);
        return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
    }

    if (type == 0x8363) { /* GL_UNSIGNED_SHORT_5_6_5 */
        uint32_t val = mw_tex_raw_word(p, 2, swap);
        r = (uint8_t)((((val >> 11) & 31U) * 255U) / 31U);
        g = (uint8_t)((((val >> 5) & 63U) * 255U) / 63U);
        b = (uint8_t)(((val & 31U) * 255U) / 31U);
        a = 255U;
        return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
    }

    if (type == 0x8033) { /* GL_UNSIGNED_SHORT_4_4_4_4 */
        uint32_t val = mw_tex_raw_word(p, 2, swap);
        r = (uint8_t)(((val >> 12) & 15U) * 17U);
        g = (uint8_t)(((val >> 8) & 15U) * 17U);
        b = (uint8_t)(((val >> 4) & 15U) * 17U);
        a = (uint8_t)((val & 15U) * 17U);
        return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
    }

    if (type == 0x8034) { /* GL_UNSIGNED_SHORT_5_5_5_1 */
        uint32_t val = mw_tex_raw_word(p, 2, swap);
        r = (uint8_t)((((val >> 11) & 31U) * 255U) / 31U);
        g = (uint8_t)((((val >> 6) & 31U) * 255U) / 31U);
        b = (uint8_t)((((val >> 1) & 31U) * 255U) / 31U);
        a = (val & 1U) ? 255U : 0U;
        return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
    }

    {
        uint8_t q[4] = {0, 0, 0, 255};
        uint32_t comps = mw_tex_raw_components(format);
        uint32_t stride = mw_tex_raw_scalar_bytes(type);
        uint32_t i;
        for (i = 0; i < comps; ++i)
            q[i] = mw_tex_raw_scalar(p + i * stride, type, swap);

        switch (format) {
        case 0x1906: /* GL_ALPHA: (255, 255, 255, A) */
            r = 255U; g = 255U; b = 255U; a = q[0];
            break;
        case 0x1909: /* GL_LUMINANCE: (L, L, L, 255) */
            r = q[0]; g = q[0]; b = q[0]; a = 255U;
            break;
        case 0x190a: /* GL_LUMINANCE_ALPHA: (L, L, L, A) */
            r = q[0]; g = q[0]; b = q[0]; a = q[1];
            break;
        case 0x8049: /* GL_INTENSITY: (I, I, I, I) */
            r = q[0]; g = q[0]; b = q[0]; a = q[0];
            break;
        case 0x80e1: /* GL_BGRA */
            r = q[2]; g = q[1]; b = q[0]; a = q[3];
            break;
        case MW_RAW_UBYTE_ARGB:
            r = q[1]; g = q[2]; b = q[3]; a = q[0];
            break;
        case 0x1903: /* GL_RED */
            r = q[0]; g = 0U; b = 0U; a = 255U;
            break;
        default: /* GL_RGB / GL_RGBA */
            r = q[0]; g = q[1]; b = q[2]; a = q[3];
            break;
        }
        return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | (uint32_t)a;
    }
}

/* Decode one row of `width` texels.  GL_LUMINANCE of GL_UNSIGNED_BYTE (Quake's
 * dynamic lightmaps) is one byte per texel, (L, L, L, 255); a byte has no byte
 * order, so `swap` does not matter.  Every other layout takes the generic
 * per-texel path, `pixel` bytes apart. */
static void mw_tex_raw_row(uint32_t *dst, const uint8_t *src, uint32_t width,
                           uint32_t pixel, uint32_t format, uint32_t type, int swap)
{
    uint32_t x;

    if (format == 0x1909 && type == 0x1401) {
        for (x = 0; x < width; ++x)
            dst[x] = (uint32_t)src[x] * 0x01010100U | 0xffU;
        return;
    }
    for (x = 0; x < width; ++x)
        dst[x] = mw_tex_raw_pixel(src + (size_t)x * pixel, format, type, swap);
}

#if MW_TEXMGR_CARD_POOL
#define MW_TEXMGR_ARENA_ALIGN 8U
#define MW_TEXMGR_ARENA_NONE UINT32_MAX

typedef struct {
    uint32_t bytes;
    uint32_t next;
} mw_texmgr_arena_block;

static void mw_texmgr_arena_init_chunk(mw_texmgr_arena_chunk *chunk)
{
    mw_texmgr_arena_block *block = (mw_texmgr_arena_block *)chunk->memory;

    block->bytes = chunk->bytes;
    block->next = MW_TEXMGR_ARENA_NONE;
    chunk->free = 0U;
}

static int mw_texmgr_arena_add_chunk(mw_texture_manager *tm, uint32_t needed)
{
    mw_texmgr_arena_chunk *chunk;
    uint32_t bytes = MINIGL_TEXTURE_ARENA_GROW_BYTES;
    uint32_t address;

    if (tm->arena_chunk_count >=
            sizeof(tm->arena_chunks) / sizeof(tm->arena_chunks[0]) ||
        needed > MINIGL_TEXTURE_CPU_ARENA_MAX_BYTES - tm->arena_bytes)
        return 0;
    if (tm->arena_chunk_count == 0U)
        bytes = MINIGL_TEXTURE_CPU_ARENA_INITIAL_BYTES;
    if (bytes < needed)
        bytes = needed;
    if (bytes > MINIGL_TEXTURE_CPU_ARENA_MAX_BYTES - tm->arena_bytes)
        bytes = MINIGL_TEXTURE_CPU_ARENA_MAX_BYTES - tm->arena_bytes;
    if (bytes < needed)
        return 0;
    address = card_pool_alloc(&card_pool, bytes, tm->card_pool_owner);
    if (!address)
        return 0;
    chunk = &tm->arena_chunks[tm->arena_chunk_count++];
    chunk->memory = (uint8_t *)(uintptr_t)address;
    chunk->address = address;
    chunk->bytes = bytes;
    tm->arena_bytes += bytes;
    mw_texmgr_arena_init_chunk(chunk);
    return 1;
}

static void *mw_texmgr_arena_alloc_chunk(mw_texmgr_arena_chunk *chunk,
                                         uint32_t needed)
{
    uint32_t offset;
    uint32_t *link = &chunk->free;

    for (offset = chunk->free; offset != MW_TEXMGR_ARENA_NONE;
         offset = ((mw_texmgr_arena_block *)(chunk->memory + offset))->next) {
        mw_texmgr_arena_block *block =
            (mw_texmgr_arena_block *)(chunk->memory + offset);
        uint32_t remainder;

        if (block->bytes < needed) {
            link = &block->next;
            continue;
        }
        remainder = block->bytes - needed;
        if (remainder >= sizeof(*block) + MW_TEXMGR_ARENA_ALIGN) {
            mw_texmgr_arena_block *next =
                (mw_texmgr_arena_block *)(chunk->memory + offset + needed);
            next->bytes = remainder;
            next->next = block->next;
            *link = offset + needed;
            block->bytes = needed;
        } else {
            *link = block->next;
        }
        return block + 1;
    }
    return NULL;
}

static void *mw_texmgr_arena_alloc(mw_texture_manager *tm, size_t bytes)
{
    uint32_t needed;
    uint32_t index;
    void *memory;

    if (!bytes || bytes > UINT32_MAX - sizeof(mw_texmgr_arena_block))
        return NULL;
    needed = (uint32_t)bytes + sizeof(mw_texmgr_arena_block);
    if (needed > UINT32_MAX - (MW_TEXMGR_ARENA_ALIGN - 1U))
        return NULL;
    needed = (needed + MW_TEXMGR_ARENA_ALIGN - 1U) &
             ~(MW_TEXMGR_ARENA_ALIGN - 1U);
    for (index = 0U; index < tm->arena_chunk_count; ++index) {
        memory = mw_texmgr_arena_alloc_chunk(&tm->arena_chunks[index], needed);
        if (memory)
            return memory;
    }
    if (!mw_texmgr_arena_add_chunk(tm, needed))
        return NULL;
    return mw_texmgr_arena_alloc_chunk(
        &tm->arena_chunks[tm->arena_chunk_count - 1U], needed);
}

static void mw_texmgr_arena_free(mw_texture_manager *tm, void *memory)
{
    mw_texmgr_arena_chunk *chunk = NULL;
    mw_texmgr_arena_block *block;
    mw_texmgr_arena_block *previous_block = NULL;
    uint32_t offset;
    uint32_t previous = MW_TEXMGR_ARENA_NONE;
    uint32_t *link;
    uint32_t index;

    if (!memory)
        return;
    for (index = 0U; index < tm->arena_chunk_count; ++index) {
        mw_texmgr_arena_chunk *candidate = &tm->arena_chunks[index];

        if ((uint8_t *)memory >= candidate->memory + sizeof(*block) &&
            (uint8_t *)memory < candidate->memory + candidate->bytes) {
            chunk = candidate;
            break;
        }
    }
    if (!chunk)
        return;
    block = (mw_texmgr_arena_block *)memory - 1;
    offset = (uint32_t)((uint8_t *)block - chunk->memory);
    if (offset >= chunk->bytes || block->bytes > chunk->bytes - offset)
        return;
    link = &chunk->free;
    while (*link != MW_TEXMGR_ARENA_NONE && *link < offset) {
        previous = *link;
        previous_block = (mw_texmgr_arena_block *)(chunk->memory + previous);
        link = &previous_block->next;
    }
    block->next = *link;
    *link = offset;
    if (block->next != MW_TEXMGR_ARENA_NONE) {
        mw_texmgr_arena_block *next =
            (mw_texmgr_arena_block *)(chunk->memory + block->next);
        if (offset + block->bytes == block->next) {
            block->bytes += next->bytes;
            block->next = next->next;
        }
    }
    if (previous != MW_TEXMGR_ARENA_NONE &&
        previous + previous_block->bytes == offset) {
        previous_block->bytes += block->bytes;
        previous_block->next = block->next;
    }
}
#endif

static void *mw_texmgr_alloc(mw_texture_manager *tm, size_t bytes,
                             uint32_t *address)
{
#if MW_TEXMGR_CARD_POOL
    void *memory = mw_texmgr_arena_alloc(tm, bytes);

    *address = 0U;
    return memory;
#else
    (void)tm;
    *address = 0U;
    return malloc(bytes);
#endif
}

static void mw_texmgr_free(mw_texture_manager *tm, void *memory,
                           uint32_t *address)
{
#if MW_TEXMGR_CARD_POOL
    mw_texmgr_arena_free(tm, memory);
    *address = 0U;
#else
    (void)tm;
    (void)address;
    free(memory);
#endif
}

void mw_texmgr_init_owned(mw_texture_manager *tm, uint32_t card_pool_owner)
{
    uint32_t address = 0U;

    memset(tm, 0, sizeof(*tm));
    tm->card_pool_owner = card_pool_owner;
#if MW_TEXMGR_CARD_POOL
    tm->capacity = 1024U;
#else
    tm->capacity = 16U;
#endif
    tm->textures = (mw_texture *)mw_texmgr_alloc(
        tm, (size_t)tm->capacity * sizeof(*tm->textures), &address);
    if (!tm->textures) {
#if MW_TEXMGR_CARD_POOL
        mw_texmgr_destroy(tm);
#endif
        tm->capacity = 0U;
        return;
    }
    tm->textures_address = address;
    memset(tm->textures, 0, (size_t)tm->capacity * sizeof(*tm->textures));
}

void mw_texmgr_init(mw_texture_manager *tm)
{
    mw_texmgr_init_owned(tm, 0U);
}

static void mw_texmgr_free_level(mw_texture_manager *tm, mw_texture *t,
                                 uint32_t level)
{
    if (t->pixels[level]) {
        mw_texmgr_free(tm, t->pixels[level], &t->pixel_addresses[level]);
        t->pixels[level] = NULL;
    }
    if (t->indices[level]) {
        mw_texmgr_free(tm, t->indices[level], &t->index_addresses[level]);
        t->indices[level] = NULL;
    }
    t->widths[level] = 0U;
    t->heights[level] = 0U;
}

void mw_texmgr_destroy(mw_texture_manager *tm)
{
    if (!tm)
        return;
#if MW_TEXMGR_CARD_POOL
    uint32_t index;

    for (index = 0U; index < tm->arena_chunk_count; ++index)
        if (tm->arena_chunks[index].address)
            (void)card_pool_free(&card_pool, tm->arena_chunks[index].address,
                                 tm->card_pool_owner);
    memset(tm, 0, sizeof(*tm));
#else
    uint32_t i, lvl;

    if (!tm->textures)
        return;
    for (i = 0; i < tm->capacity; ++i)
        for (lvl = 0; lvl < MW_MAX_MIP_LEVELS; ++lvl)
            mw_texmgr_free_level(tm, &tm->textures[i], lvl);
    mw_texmgr_free(tm, tm->textures, &tm->textures_address);
    tm->textures = NULL;
    tm->capacity = 0U;
    tm->count = 0U;
#endif
}

mw_texture *mw_texmgr_find(mw_texture_manager *tm, uint32_t id)
{
    uint32_t i;
    if (!tm || !tm->textures)
        return NULL;
    for (i = 0; i < tm->capacity; ++i) {
        if (tm->textures[i].valid && tm->textures[i].id == id)
            return &tm->textures[i];
    }
    return NULL;
}

mw_texture *mw_texmgr_get_or_create(mw_texture_manager *tm, uint32_t id)
{
    mw_texture *t = NULL;
    uint32_t i;

    t = mw_texmgr_find(tm, id);
    if (t)
        return t;
    for (i = 0; i < tm->capacity; ++i) {
        if (!tm->textures[i].valid) {
            t = &tm->textures[i];
            break;
        }
    }
    if (!t) {
        uint32_t new_capacity = tm->capacity * 2U;
        uint32_t new_address = 0U;
        mw_texture *new_textures;
#if MW_TEXMGR_CARD_POOL
        return NULL;
#endif
        if (new_capacity <= tm->capacity ||
            new_capacity > UINT32_MAX / sizeof(*new_textures))
            return NULL;
        new_textures = (mw_texture *)mw_texmgr_alloc(
            tm, (size_t)new_capacity * sizeof(*new_textures), &new_address);
        if (!new_textures)
            return NULL;
        memcpy(new_textures, tm->textures,
               (size_t)tm->capacity * sizeof(*new_textures));
        memset(new_textures + tm->capacity, 0,
               (size_t)(new_capacity - tm->capacity) * sizeof(*new_textures));
        mw_texmgr_free(tm, tm->textures, &tm->textures_address);
        tm->textures = new_textures;
        tm->textures_address = new_address;
        t = &tm->textures[tm->capacity];
        tm->capacity = new_capacity;
    }
    memset(t, 0, sizeof(*t));
    t->id = id;
    t->valid = 1U;
    t->min_filter = 0x2701U;
    t->mag_filter = 0x2601U;
    t->wrap_s = 0x2901U;
    t->wrap_t = 0x2901U;
    t->stale = 1U;
    tm->count++;
    return t;
}

void mw_texmgr_delete(mw_texture_manager *tm, uint32_t id)
{
    mw_texture *t = mw_texmgr_find(tm, id);
    uint32_t lvl;

    if (!t)
        return;
    for (lvl = 0; lvl < MW_MAX_MIP_LEVELS; ++lvl)
        mw_texmgr_free_level(tm, t, lvl);
    memset(t, 0, sizeof(*t));
    tm->count--;
}
void mw_texmgr_discard_indices(mw_texture_manager *tm, mw_texture *t)
{
    uint32_t level;

    if (!t)
        return;
    for (level = 0U; level < MW_MAX_MIP_LEVELS; ++level) {
        if (t->indices[level]) {
            mw_texmgr_free(tm, t->indices[level], &t->index_addresses[level]);
            t->indices[level] = NULL;
        }
    }
    t->indexed = 0U;
}


int mw_texmgr_allocate_level(mw_texture_manager *tm, mw_texture *t,
                             uint32_t level, uint32_t width, uint32_t height)
{
    uint32_t address = 0U;
    uint32_t *pixels;
    size_t bytes;

    if (!t || level >= MW_MAX_MIP_LEVELS || !width || !height ||
        width > SIZE_MAX / height ||
        (size_t)width * height > SIZE_MAX / sizeof(*pixels))
        return 0;
    if (t->pixels[level] && t->widths[level] == width &&
        t->heights[level] == height)
        return 1;
    bytes = (size_t)width * height * sizeof(*pixels);
    pixels = (uint32_t *)mw_texmgr_alloc(tm, bytes, &address);
    if (!pixels)
        return 0;
    if (t->pixels[level])
        mw_texmgr_free(tm, t->pixels[level], &t->pixel_addresses[level]);
    if (t->indices[level]) {
        mw_texmgr_free(tm, t->indices[level], &t->index_addresses[level]);
        t->indices[level] = NULL;
    }
    t->pixels[level] = pixels;
    t->pixel_addresses[level] = address;
    t->widths[level] = width;
    t->heights[level] = height;
    return 1;
}

static int mw_texmgr_allocate_indices(mw_texture_manager *tm, mw_texture *t,
                                      uint32_t level)
{
    uint32_t address = 0U;
    size_t bytes;
    uint8_t *indices;

    if (!t || level >= MW_MAX_MIP_LEVELS || !t->widths[level] ||
        !t->heights[level])
        return 0;
    if (t->indices[level])
        return 1;
    if (t->widths[level] > SIZE_MAX / t->heights[level])
        return 0;
    bytes = (size_t)t->widths[level] * t->heights[level];
    indices = (uint8_t *)mw_texmgr_alloc(tm, bytes, &address);
    if (!indices)
        return 0;
    memset(indices, 0, bytes);
    t->indices[level] = indices;
    t->index_addresses[level] = address;
    return 1;
}

/* One level of the box filter: rebuild texels [x0,x1) x [y0,y1) of a w-wide
 * level from the pw x ph level above it.  A source row or column past the
 * edge repeats the last one, as the full generator always has. */
static void mw_mip_fill(uint32_t *dst, uint32_t w, uint32_t x0, uint32_t y0,
                        uint32_t x1, uint32_t y1, const uint32_t *src,
                        uint32_t pw, uint32_t ph)
{
    uint32_t y, x;

    for (y = y0; y < y1; ++y) {
        uint32_t sy0 = y * 2U;
        uint32_t sy1 = sy0 + 1U < ph ? sy0 + 1U : sy0;
        for (x = x0; x < x1; ++x) {
            uint32_t sx0 = x * 2U;
            uint32_t sx1 = sx0 + 1U < pw ? sx0 + 1U : sx0;
            uint32_t p00 = src[sy0 * pw + sx0];
            uint32_t p10 = src[sy0 * pw + sx1];
            uint32_t p01 = src[sy1 * pw + sx0];
            uint32_t p11 = src[sy1 * pw + sx1];
            uint32_t r = (((p00 >> 24) & 0xffU) + ((p10 >> 24) & 0xffU) +
                          ((p01 >> 24) & 0xffU) + ((p11 >> 24) & 0xffU) + 2U) / 4U;
            uint32_t g = (((p00 >> 16) & 0xffU) + ((p10 >> 16) & 0xffU) +
                          ((p01 >> 16) & 0xffU) + ((p11 >> 16) & 0xffU) + 2U) / 4U;
            uint32_t b = (((p00 >> 8) & 0xffU) + ((p10 >> 8) & 0xffU) +
                          ((p01 >> 8) & 0xffU) + ((p11 >> 8) & 0xffU) + 2U) / 4U;
            uint32_t a = ((p00 & 0xffU) + (p10 & 0xffU) +
                          (p01 & 0xffU) + (p11 & 0xffU) + 2U) / 4U;
            dst[y * w + x] = (r << 24) | (g << 16) | (b << 8) | a;
        }
    }
}

int mw_texmgr_generate_mips(mw_texture_manager *tm, mw_texture *t)
{
    uint32_t lvl;

    if (!t || !t->pixels[0] || !t->widths[0] || !t->heights[0])
        return 0;
    t->stale = 1U;
    for (lvl = 1; lvl < MW_MAX_MIP_LEVELS; ++lvl) {
        uint32_t pw = t->widths[lvl - 1U];
        uint32_t ph = t->heights[lvl - 1U];
        uint32_t w, h;
        uint32_t rem;

        if (!t->pixels[lvl - 1U] || (pw <= 1U && ph <= 1U)) {
            for (rem = lvl; rem < MW_MAX_MIP_LEVELS; ++rem)
                mw_texmgr_free_level(tm, t, rem);
            break;
        }
        w = pw > 1U ? pw / 2U : 1U;
        h = ph > 1U ? ph / 2U : 1U;
        if (!mw_texmgr_allocate_level(tm, t, lvl, w, h))
            return 0;
        if (t->indices[lvl]) {
            mw_texmgr_free(tm, t->indices[lvl], &t->index_addresses[lvl]);
            t->indices[lvl] = NULL;
        }
        t->internal_rgb[lvl] = t->internal_rgb[0];
        mw_mip_fill(t->pixels[lvl], w, 0U, 0U, w, h, t->pixels[lvl - 1U], pw, ph);
        t->max_level = (uint8_t)lvl;
    }
    t->stale = 0U;
    return 1;
}

/* True when levels 1 up are exactly what mw_texmgr_generate_mips leaves: each
 * level half the size of the one above (never below 1), the format flag of
 * level 0, no index copy, and nothing past the 1x1 end of the chain. */
static int mw_texmgr_chain_regular(const mw_texture *t)
{
    uint32_t lvl;

    for (lvl = 1U; lvl < MW_MAX_MIP_LEVELS; ++lvl) {
        uint32_t pw = t->widths[lvl - 1U];
        uint32_t ph = t->heights[lvl - 1U];

        if (pw <= 1U && ph <= 1U) {
            for (; lvl < MW_MAX_MIP_LEVELS; ++lvl)
                if (t->pixels[lvl])
                    return 0;
            return 1;
        }
        if (!t->pixels[lvl] || t->indices[lvl] ||
            t->widths[lvl] != (pw > 1U ? pw / 2U : 1U) ||
            t->heights[lvl] != (ph > 1U ? ph / 2U : 1U) ||
            t->internal_rgb[lvl] != t->internal_rgb[0])
            return 0;
    }
    return 1;
}

/* Refresh the texels of every level that depend on the rectangle just
 * written to level 0, with the arithmetic of the full generator.  A texel
 * (x, y) of a level comes from source columns 2x and 2x + 1 and rows 2y and
 * 2y + 1, so the changed span of the next level is x / 2 through the last
 * changed column / 2.  An odd last source column or row feeds no texel.
 * The caller has checked the chain is regular. */
static void mw_texmgr_regenerate_rect(mw_texture *t, uint32_t x, uint32_t y,
                                      uint32_t width, uint32_t height,
                                      mw_mip_update *update)
{
    uint32_t x0 = x, y0 = y, x1 = x + width, y1 = y + height;
    uint32_t lvl;

    for (lvl = 1U; lvl < MW_MAX_MIP_LEVELS && t->pixels[lvl]; ++lvl) {
        uint32_t w = t->widths[lvl];
        uint32_t h = t->heights[lvl];

        x0 /= 2U;
        y0 /= 2U;
        x1 = (x1 - 1U) / 2U + 1U;
        y1 = (y1 - 1U) / 2U + 1U;
        if (x1 > w)
            x1 = w;
        if (y1 > h)
            y1 = h;
        if (x0 >= x1 || y0 >= y1)
            return; /* nothing deeper changes; the rasterizer still needs the whole chain */
        mw_mip_fill(t->pixels[lvl], w, x0, y0, x1, y1, t->pixels[lvl - 1U],
                    t->widths[lvl - 1U], t->heights[lvl - 1U]);
        update->rect[lvl].x = (uint16_t)x0;
        update->rect[lvl].y = (uint16_t)y0;
        update->rect[lvl].width = (uint16_t)(x1 - x0);
        update->rect[lvl].height = (uint16_t)(y1 - y0);
        update->levels = (uint8_t)lvl;
    }
    update->mode = MW_MIP_UPLOAD_RECT;
}

int mw_texmgr_image_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                        const uint8_t palette[256][4], uint32_t palette_width)
{
    uint32_t name, level, internal_format, width, height, format, type;
    uint32_t alignment, row_length, skip_rows, skip_pixels, swap, source;
    uint32_t pixel, source_width, row;
    const uint8_t *src;
    mw_texture *t;
    uint32_t *dst;
    uint32_t y, x;

    if (bytes < 56)
        return 0;

    name = mw_be32(payload);
    level = mw_be32(payload + 4);
    internal_format = mw_be32(payload + 8);
    width = mw_be32(payload + 12);
    height = mw_be32(payload + 16);
    format = mw_be32(payload + 20);
    type = mw_be32(payload + 24);
    alignment = mw_be32(payload + 28);
    row_length = mw_be32(payload + 32);
    skip_rows = mw_be32(payload + 36);
    skip_pixels = mw_be32(payload + 40);
    swap = mw_be32(payload + 44);
    source = mw_be32(payload + 52);

    if (level >= MW_MAX_MIP_LEVELS)
        return 0;

    t = mw_texmgr_get_or_create(tm, name);
    if (!t)
        return 0;
    t->stale = 1U;
    if (!mw_texmgr_allocate_level(tm, t, level, width, height))
        return 0;
    t->base_format[level] = format;
    t->internal_rgb[level] = (internal_format == 3 || internal_format == 0x1907 ||
                              internal_format == 0x8050 || internal_format == 0x8051);
    dst = t->pixels[level];
    if (format == 0x1900) {
        t->indexed = 1;
        t->internal_rgb[level] = 0;
        if (!mw_texmgr_allocate_indices(tm, t, level))
            return 0;
        if (source == 0) {
            memset(t->indices[level], 0, (size_t)width * height);
            memset(dst, 0, (size_t)width * height * sizeof(uint32_t));
            if (level == 0 && t->generate_mipmap)
                return mw_texmgr_generate_mips(tm, t);
            return 1;
        }
        source_width = row_length ? row_length : width;
        pixel = mw_tex_raw_scalar_bytes(type);
        row = ((source_width * pixel + alignment - 1) / alignment) * alignment;
        src = payload + 56 + (size_t)skip_rows * row + (size_t)skip_pixels * pixel;
        for (y = 0; y < height; ++y) {
            const uint8_t *src_row = src + (size_t)y * row;
            uint32_t *dst_row = dst + (size_t)y * width;
            uint8_t *idx_row = t->indices[level] + (size_t)y * width;
            for (x = 0; x < width; ++x) {
                uint32_t index = mw_tex_raw_word(src_row + (size_t)x * pixel, pixel, swap);
                uint8_t idx = (uint8_t)index;
                idx_row[x] = idx;
                if (palette && index < palette_width) {
                    dst_row[x] = ((uint32_t)palette[index][0] << 24) |
                                 ((uint32_t)palette[index][1] << 16) |
                                 ((uint32_t)palette[index][2] << 8)  |
                                 (uint32_t)palette[index][3];
                } else {
                    dst_row[x] = 0x000000ffU;
                }
            }
        }
    } else {
        mw_texmgr_discard_indices(tm, t);
        if (source == 0U) {
            memset(dst, 0, (size_t)width * height * sizeof(*dst));
            if (level == 0 && t->generate_mipmap)
                return mw_texmgr_generate_mips(tm, t);
            return 1;
        }
        pixel = (type == 0x8363 || type == 0x8033 || format == MW_RAW_ARGB_4444) ? 2U :
                mw_tex_raw_components(format) * mw_tex_raw_scalar_bytes(type);
        source_width = row_length ? row_length : width;
        row = ((source_width * pixel + alignment - 1) / alignment) * alignment;
        src = payload + 56 + (size_t)skip_rows * row + (size_t)skip_pixels * pixel;

        for (y = 0; y < height; ++y)
            mw_tex_raw_row(dst + (size_t)y * width, src + (size_t)y * row, width,
                           pixel, format, type, swap);
    }

    if (level == 0 && t->generate_mipmap)
        return mw_texmgr_generate_mips(tm, t);

    return 1;
}

int mw_texmgr_sub_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                      const uint8_t palette[256][4], uint32_t palette_width,
                      mw_mip_update *update)
{
    uint32_t name, level, xoffset, yoffset, width, height, format, type;
    uint32_t alignment, row_length, skip_rows, skip_pixels, swap, source;
    uint32_t pixel, source_width, row;
    const uint8_t *src;
    mw_texture *t;
    uint32_t *dst;
    uint32_t y, x;
    int incremental;

    if (bytes < 60)
        return 0;

    name = mw_be32(payload);
    level = mw_be32(payload + 4);
    xoffset = mw_be32(payload + 8);
    yoffset = mw_be32(payload + 12);
    width = mw_be32(payload + 16);
    height = mw_be32(payload + 20);
    format = mw_be32(payload + 24);
    type = mw_be32(payload + 28);
    alignment = mw_be32(payload + 32);
    row_length = mw_be32(payload + 36);
    skip_rows = mw_be32(payload + 40);
    skip_pixels = mw_be32(payload + 44);
    swap = mw_be32(payload + 48);
    source = mw_be32(payload + 56);
    (void)source;
    if (level >= MW_MAX_MIP_LEVELS)
        return 0;

    t = mw_texmgr_find(tm, name);
    if (!t || !t->pixels[level])
        return 0;

    if (xoffset > t->widths[level] || width > t->widths[level] - xoffset ||
        yoffset > t->heights[level] || height > t->heights[level] - yoffset)
        return 0;

    update->mode = MW_MIP_UPLOAD_ALL;
    update->levels = 0U;
    /* A rectangle of level 0 can refresh just the texels that depend on it
     * when the chain is still the regeneration of level 0 and the rasterizer
     * holds it. Any other write leaves the chain unproven until it is
     * regenerated whole. */
    incremental = level == 0U && width != 0U && height != 0U &&
                  t->generate_mipmap && !t->stale && mw_texmgr_chain_regular(t);
    if (!incremental)
        t->stale = 1U;
    dst = t->pixels[level];
    if (t->indexed && format == 0x1900) {
        if (!mw_texmgr_allocate_indices(tm, t, level))
            return 0;
        source_width = row_length ? row_length : width;
        pixel = mw_tex_raw_scalar_bytes(type);
        row = ((source_width * pixel + alignment - 1) / alignment) * alignment;
        src = payload + 60 + (size_t)skip_rows * row + (size_t)skip_pixels * pixel;
        for (y = 0; y < height; ++y) {
            const uint8_t *src_row = src + (size_t)y * row;
            uint32_t *dst_row = dst + (size_t)(yoffset + y) * t->widths[level] + xoffset;
            uint8_t *idx_row = t->indices[level] + (size_t)(yoffset + y) * t->widths[level] + xoffset;
            for (x = 0; x < width; ++x) {
                uint32_t index = mw_tex_raw_word(src_row + (size_t)x * pixel, pixel, swap);
                uint8_t idx = (uint8_t)index;
                idx_row[x] = idx;
                if (palette && index < palette_width) {
                    dst_row[x] = ((uint32_t)palette[index][0] << 24) |
                                 ((uint32_t)palette[index][1] << 16) |
                                 ((uint32_t)palette[index][2] << 8)  |
                                 (uint32_t)palette[index][3];
                } else {
                    dst_row[x] = 0x000000ffU;
                }
            }
        }
    } else {
        mw_texmgr_discard_indices(tm, t);
        pixel = (type == 0x8363 || type == 0x8033 || format == MW_RAW_ARGB_4444) ? 2U :
                mw_tex_raw_components(format) * mw_tex_raw_scalar_bytes(type);
        source_width = row_length ? row_length : width;
        row = ((source_width * pixel + alignment - 1) / alignment) * alignment;
        src = payload + 60 + (size_t)skip_rows * row + (size_t)skip_pixels * pixel;

        for (y = 0; y < height; ++y)
            mw_tex_raw_row(dst + (size_t)(yoffset + y) * t->widths[level] + xoffset,
                           src + (size_t)y * row, width, pixel, format, type, swap);
    }
    if (level != 0U || !t->generate_mipmap)
        return 1;
    if (!incremental)
        return mw_texmgr_generate_mips(tm, t);
    mw_texmgr_regenerate_rect(t, xoffset, yoffset, width, height, update);
    return 1;
}

int mw_texmgr_param(mw_texture_manager *tm, uint32_t id, uint32_t pname, uint32_t value, float fvalue)
{
    mw_texture *t = mw_texmgr_get_or_create(tm, id);
    if (!t)
        return 0;

    (void)fvalue;
    switch (pname) {
    case 0x2800: /* GL_TEXTURE_MAG_FILTER */
        t->mag_filter = (uint16_t)value;
        break;
    case 0x2801: /* GL_TEXTURE_MIN_FILTER */
        t->min_filter = (uint16_t)value;
        break;
    case 0x2802: /* GL_TEXTURE_WRAP_S */
        t->wrap_s = (uint16_t)value;
        break;
    case 0x2803: /* GL_TEXTURE_WRAP_T */
        t->wrap_t = (uint16_t)value;
        break;
    case 0x8191: /* GL_GENERATE_MIPMAP */
        t->generate_mipmap = (value != 0);
        if (t->generate_mipmap && t->pixels[0] &&
            !mw_texmgr_generate_mips(tm, t))
            return 0;
        break;
    default:
        break;
    }
    return 1;
}
