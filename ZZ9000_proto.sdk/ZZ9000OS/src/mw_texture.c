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
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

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
    case 0x80e0: /* GL_BGR */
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

static int mw_tex_is_packed(uint32_t type)
{
    return (type >= 0x8032 && type <= 0x8036) || (type >= 0x8362 && type <= 0x8368);
}

static uint32_t mw_tex_packed_bytes(uint32_t type)
{
    switch (type) {
    case 0x8032:
    case 0x8362:
        return 1U;
    case 0x8035:
    case 0x8367:
    case 0x8036:
    case 0x8368:
        return 4U;
    default:
        return 2U;
    }
}

/* Bytes per pixel of a validated format and type. */
static uint32_t mw_tex_pixel_bytes(uint32_t format, uint32_t type)
{
    if (format == MW_RAW_ARGB_4444)
        return 2U;
    if (mw_tex_is_packed(type))
        return mw_tex_packed_bytes(type);
    return mw_tex_raw_components(format) * mw_tex_raw_scalar_bytes(type);
}

/* One packed pixel (GL 1.2 packed types).  The fields run from the most
 * significant bit in the order of the format's components; the _REV types
 * reverse that order.  The source word is big-endian, as the Amiga stores
 * it, unless the unpack state swaps bytes. */
static uint32_t mw_tex_packed_pixel(const uint8_t *p, uint32_t format, uint32_t type, int swap)
{
    uint8_t widths[4];
    char letters[4];
    uint8_t out[4] = { 0U, 0U, 0U, 255U };
    uint32_t value = mw_tex_raw_word(p, mw_tex_packed_bytes(type), swap);
    unsigned count, i, shift = 0U, reverse = 0U;

    switch (type) {
    case 0x8362: reverse = 1U; /* fall through */
    case 0x8032: widths[0] = 3U; widths[1] = 3U; widths[2] = 2U; count = 3U; break;
    case 0x8364: reverse = 1U; /* fall through */
    case 0x8363: widths[0] = 5U; widths[1] = 6U; widths[2] = 5U; count = 3U; break;
    case 0x8365: reverse = 1U; /* fall through */
    case 0x8033: widths[0] = widths[1] = widths[2] = widths[3] = 4U; count = 4U; break;
    case 0x8366: reverse = 1U; /* fall through */
    case 0x8034: widths[0] = widths[1] = widths[2] = 5U; widths[3] = 1U; count = 4U; break;
    case 0x8367: reverse = 1U; /* fall through */
    case 0x8035: widths[0] = widths[1] = widths[2] = widths[3] = 8U; count = 4U; break;
    default:
        reverse = type == 0x8368 ? 1U : 0U;
        widths[0] = widths[1] = widths[2] = 10U; widths[3] = 2U; count = 4U;
        break;
    }
    if (format == 0x80e0 || format == 0x80e1) {
        letters[0] = 'B'; letters[1] = 'G'; letters[2] = 'R'; letters[3] = 'A';
    } else {
        letters[0] = 'R'; letters[1] = 'G'; letters[2] = 'B'; letters[3] = 'A';
    }
    if (reverse) {
        for (i = 0U; i < count / 2U; ++i) {
            uint8_t w = widths[i];
            char l = letters[i];

            widths[i] = widths[count - 1U - i];
            letters[i] = letters[count - 1U - i];
            widths[count - 1U - i] = w;
            letters[count - 1U - i] = l;
        }
    }
    for (i = 0U; i < count; ++i)
        shift += widths[i];
    for (i = 0U; i < count; ++i) {
        uint32_t max = (1U << widths[i]) - 1U;
        uint32_t field;

        shift -= widths[i];
        field = (value >> shift) & max;
        out[letters[i] == 'R' ? 0 : letters[i] == 'G' ? 1 : letters[i] == 'B' ? 2 : 3] =
            (uint8_t)((field * 255U) / max);
    }
    return ((uint32_t)out[0] << 24) | ((uint32_t)out[1] << 16) |
           ((uint32_t)out[2] << 8) | (uint32_t)out[3];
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

    if (mw_tex_is_packed(type))
        return mw_tex_packed_pixel(p, format, type, swap);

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
        case 0x80e0: /* GL_BGR: the alpha entry keeps 255 */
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

/* GL_RGB / GL_UNSIGNED_SHORT_5_6_5 words stored big-endian (video frames): the
 * values mw_tex_packed_pixel gives, field * 255 / max rounded down, alpha 255.
 * In NEON, (v * 2106) >> 8 is v * 255 / 31 for every 5-bit v and
 * (v * 1036 + 12) >> 8 is v * 255 / 63 for every 6-bit v. */
static void mw_tex_rgb565_row(uint32_t *dst, const uint8_t *src, uint32_t width)
{
    uint32_t x = 0U;

#if defined(__ARM_NEON)
    for (; x + 8U <= width; x += 8U) {
        uint16x8_t v = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(src + (size_t)x * 2U)));
        uint16x8_t r = vshrq_n_u16(v, 11);
        uint16x8_t g = vandq_u16(vshrq_n_u16(v, 5), vdupq_n_u16(63U));
        uint16x8_t b = vandq_u16(v, vdupq_n_u16(31U));
        uint8x8x4_t out;

        /* A texel word is 0xRRGGBBAA: A is its first byte in memory. */
        out.val[0] = vdup_n_u8(255U);
        out.val[1] = vshrn_n_u16(vmulq_n_u16(b, 2106U), 8);
        out.val[2] = vshrn_n_u16(vmlaq_n_u16(vdupq_n_u16(12U), g, 1036U), 8);
        out.val[3] = vshrn_n_u16(vmulq_n_u16(r, 2106U), 8);
        vst4_u8((uint8_t *)(dst + x), out);
    }
#endif
    for (; x < width; ++x) {
        uint32_t v = ((uint32_t)src[(size_t)x * 2U] << 8) | src[(size_t)x * 2U + 1U];

        dst[x] = (((v >> 11) * 255U / 31U) << 24) |
                 ((((v >> 5) & 63U) * 255U / 63U) << 16) |
                 (((v & 31U) * 255U / 31U) << 8) | 255U;
    }
}

/* Decode one row of `width` texels.  GL_LUMINANCE of GL_UNSIGNED_BYTE (Quake's
 * dynamic lightmaps) is one byte per texel, (L, L, L, 255); a byte has no byte
 * order, so `swap` does not matter.  RGB565 without byte swapping (video) has
 * its own loop.  Every other layout takes the generic per-texel path, `pixel`
 * bytes apart. */
static void mw_tex_raw_row(uint32_t *dst, const uint8_t *src, uint32_t width,
                           uint32_t pixel, uint32_t format, uint32_t type, int swap)
{
    uint32_t x;

    if (format == 0x1907 && type == 0x8363 && !swap) {
        mw_tex_rgb565_row(dst, src, width);
        return;
    }
    if (format == 0x1909 && type == 0x1401) {
        for (x = 0; x < width; ++x)
            dst[x] = (uint32_t)src[x] * 0x01010100U | 0xffU;
        return;
    }
    for (x = 0; x < width; ++x)
        dst[x] = mw_tex_raw_pixel(src + (size_t)x * pixel, format, type, swap);
}

/* Converted rows already agree with their class when the external format is
 * the class's own; every other combination is converted by the class. */
static void mw_tex_apply_class_row(uint32_t *dst, uint32_t width, uint32_t format, uint8_t klass)
{
    uint32_t x;

    if (klass == ZZ9K_MGL_TEXCLASS_LUMINANCE ? format == 0x1909U :
        klass == ZZ9K_MGL_TEXCLASS_LUM_ALPHA ? format == 0x190aU :
        klass == ZZ9K_MGL_TEXCLASS_ALPHA ? format == 0x1906U :
        klass != ZZ9K_MGL_TEXCLASS_INTENSITY)
        return;
    for (x = 0; x < width; ++x)
        dst[x] = mw_texmgr_apply_class(dst[x], klass);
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
    t->depths[level] = 0U;
    t->framebuffer_levels &= (uint16_t)~(1U << level);
}

/* Every level and the own palette of one entry. */
static void mw_texmgr_free_entry(mw_texture_manager *tm, mw_texture *t)
{
    uint32_t lvl;

    for (lvl = 0; lvl < MW_MAX_MIP_LEVELS; ++lvl)
        mw_texmgr_free_level(tm, t, lvl);
    if (t->palette) {
        mw_texmgr_free(tm, t->palette, &t->palette_address);
        t->palette = NULL;
        t->palette_width = 0U;
    }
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
    uint32_t i;

    if (!tm->textures)
        return;
    for (i = 0; i < tm->capacity; ++i)
        mw_texmgr_free_entry(tm, &tm->textures[i]);
    mw_texmgr_free(tm, tm->textures, &tm->textures_address);
    tm->textures = NULL;
    tm->capacity = 0U;
    tm->count = 0U;
#endif
}

mw_texture *mw_texmgr_find_face(mw_texture_manager *tm, uint32_t id, uint32_t face)
{
    uint32_t i;
    if (!tm || !tm->textures)
        return NULL;
    for (i = 0; i < tm->capacity; ++i) {
        if (tm->textures[i].valid && tm->textures[i].id == id &&
            tm->textures[i].face == face)
            return &tm->textures[i];
    }
    return NULL;
}

mw_texture *mw_texmgr_find(mw_texture_manager *tm, uint32_t id)
{
    return mw_texmgr_find_face(tm, id, 0U);
}

static mw_texture *mw_texmgr_new_entry(mw_texture_manager *tm, uint32_t id, uint32_t face)
{
    mw_texture *t = NULL;
    uint32_t i;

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
    t->face = (uint8_t)face;
    t->valid = 1U;
    t->min_filter = 0x2701U;
    t->mag_filter = 0x2601U;
    t->wrap_s = 0x2901U;
    t->wrap_t = 0x2901U;
    t->wrap_r = 0x2901U;
    t->base_level = 0U;
    t->max_level_param = 1000U;
    t->min_lod = -1000.0f;
    t->max_lod = 1000.0f;
    t->max_anisotropy = 1.0f;
    t->stale = 1U;
    tm->count++;
    return t;
}

mw_texture *mw_texmgr_get_or_create(mw_texture_manager *tm, uint32_t id)
{
    mw_texture *t = mw_texmgr_find(tm, id);

    return t ? t : mw_texmgr_new_entry(tm, id, 0U);
}

mw_texture *mw_texmgr_get_or_create_target(mw_texture_manager *tm, uint32_t id,
                                           uint32_t face, uint32_t target)
{
    mw_texture *master, *t;

    if ((target != MW_TEXTURE_TARGET_2D && target != MW_TEXTURE_TARGET_CUBE &&
         target != MW_TEXTURE_TARGET_3D) ||
        face >= MW_CUBE_FACES || (target != MW_TEXTURE_TARGET_CUBE && face != 0U))
        return NULL;
    master = mw_texmgr_get_or_create(tm, id);
    if (!master || (master->target != MW_TEXTURE_TARGET_NONE && master->target != target))
        return NULL;
    t = face == 0U ? master : mw_texmgr_find_face(tm, id, face);
    if (!t) {
        /* Inserting a face can move the texture table without moving its slots. */
        size_t master_slot = (size_t)(master - tm->textures);

        t = mw_texmgr_new_entry(tm, id, face);
        if (!t)
            return NULL;
        master = &tm->textures[master_slot];
        t->min_filter = master->min_filter;
        t->mag_filter = master->mag_filter;
        t->wrap_s = master->wrap_s;
        t->wrap_t = master->wrap_t;
        t->wrap_r = master->wrap_r;
        t->border_color = master->border_color;
        t->border_nonzero = master->border_nonzero;
        t->base_level = master->base_level;
        t->max_level_param = master->max_level_param;
        t->min_lod = master->min_lod;
        t->max_lod = master->max_lod;
        t->max_anisotropy = master->max_anisotropy;
        t->generate_mipmap = master->generate_mipmap;
    }
    master->target = (uint8_t)target;
    t->target = (uint8_t)target;
    return t;
}

void mw_texmgr_delete(mw_texture_manager *tm, uint32_t id)
{
    uint32_t i;

    if (!tm || !tm->textures)
        return;
    for (i = 0; i < tm->capacity; ++i) {
        mw_texture *t = &tm->textures[i];

        if (!t->valid || t->id != id)
            continue;
        mw_texmgr_free_entry(tm, t);
        memset(t, 0, sizeof(*t));
        tm->count--;
    }
}

uint8_t mw_texmgr_internal_class(uint32_t f)
{
    if (f == 1U || f == 0x1909U || (f >= 0x803fU && f <= 0x8042U))
        return ZZ9K_MGL_TEXCLASS_LUMINANCE;
    if (f == 2U || f == 0x190aU || (f >= 0x8043U && f <= 0x8048U))
        return ZZ9K_MGL_TEXCLASS_LUM_ALPHA;
    if (f == 3U || f == 0x1907U || f == 0x2a10U || (f >= 0x804fU && f <= 0x8054U))
        return ZZ9K_MGL_TEXCLASS_RGB;
    if (f == 0x1906U || (f >= 0x803bU && f <= 0x803eU))
        return ZZ9K_MGL_TEXCLASS_ALPHA;
    if (f >= 0x8049U && f <= 0x804dU)
        return ZZ9K_MGL_TEXCLASS_INTENSITY;
    return ZZ9K_MGL_TEXCLASS_RGBA;
}

uint32_t mw_texmgr_render_format(const mw_texture *t, uint32_t level)
{
    uint32_t bits;
    uint32_t klass = t->internal_rgb[level] ? ZZ9K_MGL_TEXCLASS_RGB : t->klass[level];

    /* The low half of the key holds one nibble per channel in RGBA order.
     * Zero means no precision reduction. The upper half is the class. */
    switch (t->internal_format[level]) {
    case 0x2a10: bits = 0x3328; break; /* R3_G3_B2 */
    case 0x804f: bits = 0x4448; break; /* RGB4 */
    case 0x8050: bits = 0x5558; break; /* RGB5 */
    case 0x8055: bits = 0x2222; break; /* RGBA2 */
    case 0x8056: bits = 0x4444; break; /* RGBA4 */
    case 0x8057: bits = 0x5551; break; /* RGB5_A1 */
    case 0x8059: bits = 0xaaa2; break; /* RGB10_A2 */
    case 0x803b: bits = 0x8884; break; /* ALPHA4 */
    case 0x803f: bits = 0x4448; break; /* LUMINANCE4 */
    case 0x8043: bits = 0x4444; break; /* LUMINANCE4_ALPHA4 */
    case 0x8044: bits = 0x6662; break; /* LUMINANCE6_ALPHA2 */
    case 0x8046: bits = 0xaaa4; break; /* LUMINANCE12_ALPHA4 */
    case 0x804a: bits = 0x4444; break; /* INTENSITY4 */
    default: bits = 0U; break;
    }
    return (klass << 16U) | bits;
}

uint32_t mw_texmgr_render_texel(uint32_t format, uint32_t texel)
{
    uint32_t bits = format & 0xffffU;

    texel = mw_texmgr_apply_class(texel, (uint8_t)(format >> 16U));
    /* Keep normalized bytes for the next fragment's destination reads. */
    for (unsigned shift = 0U; bits; shift += 8U, bits >>= 4) {
        uint32_t n = bits & 15U;
        if (n < 8U) {
            uint32_t max = (1U << n) - 1U;
            uint32_t c = (texel >> shift) & 0xffU;

            c = mw_color_expand(mw_color_quantize(c, max), max);
            texel = (texel & ~(0xffU << shift)) | (c << shift);
        }
    }
    return texel;
}

uint32_t mw_texmgr_render_mask(uint32_t format, uint32_t mask)
{
    /* A stored luminance or intensity is controlled by the red mask.
     * Keep all of its expanded copies together during a masked store. */
    switch (format >> 16U) {
    case ZZ9K_MGL_TEXCLASS_LUMINANCE:
    case ZZ9K_MGL_TEXCLASS_LUM_ALPHA:
        return (mask & 1U ? 7U : 0U) | (mask & 8U);
    case ZZ9K_MGL_TEXCLASS_INTENSITY:
        return mask & 1U ? 0xfU : 0U;
    default:
        return mask;
    }
}

uint8_t mw_texmgr_internal_rgb(uint32_t internal_format)
{
    return mw_texmgr_internal_class(internal_format) == ZZ9K_MGL_TEXCLASS_RGB ? 1U : 0U;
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


uint32_t mw_texmgr_level_texels(const mw_texture *t, uint32_t level)
{
    return t->widths[level] * t->heights[level] * t->depths[level];
}

uint32_t mw_texmgr_palette_texel(const uint8_t palette[256][4], uint32_t palette_width,
                                 uint32_t index)
{
    if (!palette || index >= palette_width)
        return 0x000000ffU;
    return ((uint32_t)palette[index][0] << 24) | ((uint32_t)palette[index][1] << 16) |
           ((uint32_t)palette[index][2] << 8) | (uint32_t)palette[index][3];
}

int mw_texmgr_set_palette(mw_texture_manager *tm, mw_texture *t, const uint8_t *data,
                          uint32_t width, uint32_t format)
{
    uint32_t stride = format == 0x1908U ? 4U : 3U;
    uint32_t i;

    if (width > 256U)
        return 0;
    if (!t->palette) {
        t->palette = (uint8_t (*)[4])mw_texmgr_alloc(tm, 256U * 4U, &t->palette_address);
        if (!t->palette)
            return 0;
    }
    for (i = 0U; i < width; ++i) {
        const uint8_t *src = data + (size_t)i * stride;

        t->palette[i][0] = src[0];
        t->palette[i][1] = src[1];
        t->palette[i][2] = src[2];
        t->palette[i][3] = stride == 4U ? src[3] : 255U;
    }
    t->palette_width = width;
    return 1;
}

static int mw_texmgr_allocate_volume(mw_texture_manager *tm, mw_texture *t, uint32_t level,
                                     uint32_t width, uint32_t height, uint32_t depth)
{
    uint32_t address = 0U;
    uint32_t *pixels;
    size_t bytes;

    if (!t || level >= MW_MAX_MIP_LEVELS || !width || !height || !depth ||
        width > SIZE_MAX / height || (size_t)width * height > SIZE_MAX / depth ||
        (size_t)width * height * depth > SIZE_MAX / sizeof(*pixels))
        return 0;
    if (t->pixels[level] && t->widths[level] == width &&
        t->heights[level] == height && t->depths[level] == depth)
        return 1;
    bytes = (size_t)width * height * depth * sizeof(*pixels);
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
    t->depths[level] = depth;
    return 1;
}

int mw_texmgr_allocate_level(mw_texture_manager *tm, mw_texture *t,
                             uint32_t level, uint32_t width, uint32_t height)
{
    if (!mw_texmgr_allocate_volume(tm, t, level, width, height, 1U))
        return 0;
    t->framebuffer_levels &= (uint16_t)~(1U << level);
    return 1;
}

static int mw_texmgr_allocate_indices(mw_texture_manager *tm, mw_texture *t,
                                      uint32_t level)
{
    uint32_t address = 0U;
    size_t bytes;
    uint8_t *indices;

    if (!t || level >= MW_MAX_MIP_LEVELS || !t->pixels[level])
        return 0;
    if (t->indices[level])
        return 1;
    bytes = mw_texmgr_level_texels(t, level);
    indices = (uint8_t *)mw_texmgr_alloc(tm, bytes, &address);
    if (!indices)
        return 0;
    memset(indices, 0, bytes);
    t->indices[level] = indices;
    t->index_addresses[level] = address;
    return 1;
}

static mw_progress_hook g_progress_hook;
static uint32_t g_progress_texels;

void mw_progress_set_hook(mw_progress_hook hook)
{
    g_progress_hook = hook;
}

void mw_progress_step(void)
{
    if (g_progress_hook)
        g_progress_hook();
}

void mw_progress_texels(uint32_t texels)
{
    g_progress_texels += texels;
    if (g_progress_texels >= MW_PROGRESS_TEXELS) {
        g_progress_texels %= MW_PROGRESS_TEXELS;
        mw_progress_step();
    }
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
        mw_progress_texels(x1 - x0);
        x = x0;
#if defined(__ARM_NEON)
        /* Eight texels from sixteen of each source row, (sum + 2) / 4 per
         * channel.  A level of a source wider than one column has both
         * columns of every texel inside the source. */
        if (pw > 1U) {
            for (; x + 8U <= x1; x += 8U) {
                uint8x16x4_t upper = vld4q_u8((const uint8_t *)(src + (size_t)sy0 * pw + x * 2U));
                uint8x16x4_t lower = vld4q_u8((const uint8_t *)(src + (size_t)sy1 * pw + x * 2U));
                uint8x8x4_t out;
                unsigned c;

                for (c = 0U; c < 4U; ++c)
                    out.val[c] = vrshrn_n_u16(vpadalq_u8(vpaddlq_u8(upper.val[c]),
                                                         lower.val[c]), 2);
                vst4_u8((uint8_t *)(dst + (size_t)y * w + x), out);
            }
        }
#endif
        for (; x < x1; ++x) {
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

/* A whole 3D level from the pw x ph x pd level above it: the mean of the 2 x 2
 * x 2 texels each texel covers, edges repeated as in mw_mip_fill. */
static void mw_mip_fill_volume(uint32_t *dst, uint32_t w, uint32_t h, uint32_t d,
                               const uint32_t *src, uint32_t pw, uint32_t ph, uint32_t pd)
{
    uint32_t x, y, z, k, c;

    for (z = 0U; z < d; ++z) {
        uint32_t sz[2] = { z * 2U, z * 2U + 1U < pd ? z * 2U + 1U : z * 2U };

        for (y = 0U; y < h; ++y) {
            uint32_t sy[2] = { y * 2U, y * 2U + 1U < ph ? y * 2U + 1U : y * 2U };

            mw_progress_texels(w);
            for (x = 0U; x < w; ++x) {
                uint32_t sx[2] = { x * 2U, x * 2U + 1U < pw ? x * 2U + 1U : x * 2U };
                uint32_t sum[4] = { 4U, 4U, 4U, 4U }, out = 0U;

                for (k = 0U; k < 8U; ++k) {
                    uint32_t texel = src[((size_t)sz[k >> 2] * ph + sy[(k >> 1) & 1U]) * pw +
                                         sx[k & 1U]];

                    for (c = 0U; c < 4U; ++c)
                        sum[c] += (texel >> (24U - 8U * c)) & 0xffU;
                }
                for (c = 0U; c < 4U; ++c)
                    out |= (sum[c] / 8U) << (24U - 8U * c);
                dst[((size_t)z * h + y) * w + x] = out;
            }
        }
    }
}

/* First level of the chain GL_GENERATE_MIPMAP builds from: the configured base
 * level, clamped to the levels the manager holds. */
uint32_t mw_texmgr_base_level(const mw_texture *t)
{
    return t->base_level < MW_MAX_MIP_LEVELS ? t->base_level : MW_MAX_MIP_LEVELS - 1U;
}

/* Last level the chain reaches: the maximum level, never below the base. */
static uint32_t mw_texmgr_chain_limit(const mw_texture *t, uint32_t base)
{
    uint32_t limit = t->max_level_param < MW_MAX_MIP_LEVELS ? t->max_level_param :
                                                              MW_MAX_MIP_LEVELS - 1U;

    return limit < base ? base : limit;
}

/* True when writing `level` regenerates the chain. */
int mw_texmgr_generates(const mw_texture *t, uint32_t level)
{
    return t->generate_mipmap && level == mw_texmgr_base_level(t);
}

/* Generates levels base + 1 up to the smaller of the maximum level and the 1x1
 * level from the base level, and frees the levels above that.  Levels below
 * the base stay as defined.  An undefined base level leaves nothing to
 * generate, except that level 0 keeps reporting it. */
static int mw_texmgr_build_mips(mw_texture_manager *tm, mw_texture *t,
                                uint32_t base, uint32_t limit)
{
    uint32_t lvl;

    if (!t->pixels[base] || !t->widths[base] || !t->heights[base])
        return base != 0U;
    t->stale = 1U;
    for (lvl = base + 1U; lvl < MW_MAX_MIP_LEVELS; ++lvl) {
        uint32_t pw = t->widths[lvl - 1U];
        uint32_t ph = t->heights[lvl - 1U];
        uint32_t pd = t->depths[lvl - 1U];
        uint32_t w, h, d;
        uint32_t rem;

        if (!t->pixels[lvl - 1U] || (pw <= 1U && ph <= 1U && pd <= 1U) || lvl > limit) {
            for (rem = lvl; rem < MW_MAX_MIP_LEVELS; ++rem)
                mw_texmgr_free_level(tm, t, rem);
            break;
        }
        w = pw > 1U ? pw / 2U : 1U;
        h = ph > 1U ? ph / 2U : 1U;
        d = pd > 1U ? pd / 2U : 1U;
        if (!mw_texmgr_allocate_volume(tm, t, lvl, w, h, d))
            return 0;
        if (t->indices[lvl]) {
            mw_texmgr_free(tm, t->indices[lvl], &t->index_addresses[lvl]);
            t->indices[lvl] = NULL;
        }
        t->internal_rgb[lvl] = t->internal_rgb[base];
        t->klass[lvl] = t->klass[base];
        t->internal_format[lvl] = t->internal_format[base];
        t->framebuffer_levels &= (uint16_t)~(1U << lvl);
        t->framebuffer_levels |= (uint16_t)(((t->framebuffer_levels >> base) & 1U) << lvl);
        if (t->target == MW_TEXTURE_TARGET_3D)
            mw_mip_fill_volume(t->pixels[lvl], w, h, d, t->pixels[lvl - 1U], pw, ph, pd);
        else
            mw_mip_fill(t->pixels[lvl], w, 0U, 0U, w, h, t->pixels[lvl - 1U], pw, ph);
        t->max_level = (uint8_t)lvl;
    }
    t->stale = 0U;
    return 1;
}

int mw_texmgr_generate_mips(mw_texture_manager *tm, mw_texture *t)
{
    if (!t)
        return 0;
    uint32_t base = mw_texmgr_base_level(t);
    return mw_texmgr_build_mips(tm, t, base, mw_texmgr_chain_limit(t, base));
}

int mw_texmgr_generate_mips_from_zero(mw_texture_manager *tm, mw_texture *t)
{
    return mw_texmgr_build_mips(tm, t, 0U, MW_MAX_MIP_LEVELS - 1U);
}

/* Regenerates the chain of a texture with GL_GENERATE_MIPMAP after its base or
 * maximum level, or the flag itself, changed. */
static int mw_texmgr_regenerate(mw_texture_manager *tm, mw_texture *t)
{
    return !t->generate_mipmap || !t->pixels[mw_texmgr_base_level(t)] ||
           mw_texmgr_generate_mips(tm, t);
}

/* True when the levels above the base are exactly what mw_texmgr_generate_mips
 * leaves: each level half the size of the one above (never below 1), up to
 * the 1x1 end or the last level the maximum level allows, the format flag of
 * the base level, no index copy, and nothing past the end of the chain. */
static int mw_texmgr_chain_regular(const mw_texture *t)
{
    uint32_t base = mw_texmgr_base_level(t);
    uint32_t limit = mw_texmgr_chain_limit(t, base);
    uint32_t lvl;

    for (lvl = base + 1U; lvl < MW_MAX_MIP_LEVELS; ++lvl) {
        uint32_t pw = t->widths[lvl - 1U];
        uint32_t ph = t->heights[lvl - 1U];

        if ((pw <= 1U && ph <= 1U) || lvl > limit) {
            for (; lvl < MW_MAX_MIP_LEVELS; ++lvl)
                if (t->pixels[lvl])
                    return 0;
            return 1;
        }
        if (!t->pixels[lvl] || t->indices[lvl] ||
            t->widths[lvl] != (pw > 1U ? pw / 2U : 1U) ||
            t->heights[lvl] != (ph > 1U ? ph / 2U : 1U) ||
            t->internal_rgb[lvl] != t->internal_rgb[base])
            return 0;
    }
    return 1;
}

/* Refresh the texels of every level that depend on the rectangle just
 * written to the base level, with the arithmetic of the full generator.  A texel
 * (x, y) of a level comes from source columns 2x and 2x + 1 and rows 2y and
 * 2y + 1, so the changed span of the next level is x / 2 through the last
 * changed column / 2.  An odd last source column or row feeds no texel.
 * The caller has checked the chain is regular. */
static void mw_texmgr_regenerate_rect(mw_texture *t, uint32_t x, uint32_t y,
                                      uint32_t width, uint32_t height,
                                      mw_mip_update *update)
{
    uint32_t base = mw_texmgr_base_level(t);
    uint32_t limit = mw_texmgr_chain_limit(t, base);
    uint32_t x0 = x, y0 = y, x1 = x + width, y1 = y + height;
    uint32_t lvl;

    update->first = (uint8_t)(base + 1U);
    for (lvl = base + 1U; lvl <= limit && lvl < MW_MAX_MIP_LEVELS && t->pixels[lvl]; ++lvl) {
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
        /* Only dropped columns or rows changed: nothing from here down does.
         * The levels already refreshed are all the rasterizer lacks. */
        if (x0 >= x1 || y0 >= y1)
            break;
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

static int mw_texmgr_image_raw_impl(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                                    const uint8_t palette[256][4], uint32_t palette_width,
                                    uint32_t name, uint32_t face, uint32_t target)
{
    uint32_t level, internal_format, width, height, format, type;
    uint32_t alignment, row_length, skip_rows, skip_pixels, swap, source;
    uint32_t pixel, source_width, row;
    const uint8_t *src;
    mw_texture *t;
    uint32_t *dst;
    uint32_t y, x;

    if (bytes < 56)
        return 0;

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

    t = mw_texmgr_get_or_create_target(tm, name, face, target);
    if (!t)
        return 0;
    t->stale = 1U;
    if (!mw_texmgr_allocate_level(tm, t, level, width, height))
        return 0;
    t->base_format[level] = format;
    t->internal_rgb[level] = mw_texmgr_internal_rgb(internal_format);
    t->klass[level] = mw_texmgr_internal_class(internal_format);
    t->internal_format[level] = (uint16_t)internal_format;
    dst = t->pixels[level];
    if (format == 0x1900) {
        t->indexed = 1;
        t->internal_rgb[level] = 0;
        t->klass[level] = ZZ9K_MGL_TEXCLASS_RGBA;
        if (!mw_texmgr_allocate_indices(tm, t, level))
            return 0;
        if (source == 0) {
            memset(t->indices[level], 0, (size_t)width * height);
            memset(dst, 0, (size_t)width * height * sizeof(uint32_t));
            if (mw_texmgr_generates(t, level))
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
            mw_progress_texels(width);
            for (x = 0; x < width; ++x) {
                uint32_t index = mw_tex_raw_word(src_row + (size_t)x * pixel, pixel, swap);
                uint8_t idx = (uint8_t)index;
                idx_row[x] = idx;
                dst_row[x] = mw_texmgr_palette_texel(palette, palette_width, index);
            }
        }
    } else {
        mw_texmgr_discard_indices(tm, t);
        if (source == 0U) {
            memset(dst, 0, (size_t)width * height * sizeof(*dst));
            if (mw_texmgr_generates(t, level))
                return mw_texmgr_generate_mips(tm, t);
            return 1;
        }
        pixel = mw_tex_pixel_bytes(format, type);
        source_width = row_length ? row_length : width;
        row = ((source_width * pixel + alignment - 1) / alignment) * alignment;
        src = payload + 56 + (size_t)skip_rows * row + (size_t)skip_pixels * pixel;

        for (y = 0; y < height; ++y) {
            uint32_t *row_dst = dst + (size_t)y * width;

            mw_progress_texels(width);
            mw_tex_raw_row(row_dst, src + (size_t)y * row, width, pixel, format, type, swap);
            mw_tex_apply_class_row(row_dst, width, format, t->klass[level]);
        }
    }

    if (mw_texmgr_generates(t, level))
        return mw_texmgr_generate_mips(tm, t);

    return 1;
}

int mw_texmgr_image_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                        const uint8_t palette[256][4], uint32_t palette_width)
{
    if (bytes < 56)
        return 0;
    return mw_texmgr_image_raw_impl(tm, payload, bytes, palette, palette_width,
                                    mw_be32(payload), 0U, MW_TEXTURE_TARGET_2D);
}

int mw_texmgr_cube_image_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                             const uint8_t palette[256][4], uint32_t palette_width)
{
    if (bytes < 60 || mw_be32(payload + 4) >= MW_CUBE_FACES)
        return 0;
    return mw_texmgr_image_raw_impl(tm, payload + 4, bytes - 4, palette, palette_width,
                                    mw_be32(payload), mw_be32(payload + 4),
                                    MW_TEXTURE_TARGET_CUBE);
}

/* The texels of a sub-image of an existing level of `t`: the first at `src`,
 * `pixel` bytes apart, rows `row` bytes apart. */
static int mw_texmgr_sub_rows(mw_texture_manager *tm, mw_texture *t, uint32_t level,
                              uint32_t xoffset, uint32_t yoffset, uint32_t width,
                              uint32_t height, uint32_t format, uint32_t type, int swap,
                              const uint8_t *src, size_t row, uint32_t pixel,
                              const uint8_t palette[256][4], uint32_t palette_width,
                              mw_mip_update *update)
{
    uint32_t *dst;
    uint32_t y, x;
    int incremental;

    if (xoffset > t->widths[level] || width > t->widths[level] - xoffset ||
        yoffset > t->heights[level] || height > t->heights[level] - yoffset)
        return 0;

    update->mode = MW_MIP_UPLOAD_ALL;
    update->levels = 0U;
    update->first = 1U;
    /* A rectangle of the base level can refresh just the texels that depend on
     * it when the chain is still the regeneration of that level and the
     * rasterizer holds it. Any other write leaves the chain unproven until it
     * is regenerated whole. */
    incremental = level == mw_texmgr_base_level(t) && width != 0U && height != 0U &&
                  t->generate_mipmap && !t->stale && mw_texmgr_chain_regular(t);
    if (!incremental)
        t->stale = 1U;
    dst = t->pixels[level];
    if (t->indexed && format == 0x1900) {
        if (!mw_texmgr_allocate_indices(tm, t, level))
            return 0;
        for (y = 0; y < height; ++y) {
            const uint8_t *src_row = src + (size_t)y * row;
            uint32_t *dst_row = dst + (size_t)(yoffset + y) * t->widths[level] + xoffset;
            uint8_t *idx_row = t->indices[level] + (size_t)(yoffset + y) * t->widths[level] + xoffset;
            mw_progress_texels(width);
            for (x = 0; x < width; ++x) {
                uint32_t index = mw_tex_raw_word(src_row + (size_t)x * pixel, pixel, swap);
                uint8_t idx = (uint8_t)index;
                idx_row[x] = idx;
                dst_row[x] = mw_texmgr_palette_texel(palette, palette_width, index);
            }
        }
    } else {
        mw_texmgr_discard_indices(tm, t);
        for (y = 0; y < height; ++y) {
            uint32_t *row_dst = dst + (size_t)(yoffset + y) * t->widths[level] + xoffset;

            mw_progress_texels(width);
            mw_tex_raw_row(row_dst, src + (size_t)y * row, width, pixel, format, type, swap);
            mw_tex_apply_class_row(row_dst, width, format, t->klass[level]);
        }
    }
    if (!mw_texmgr_generates(t, level))
        return 1;
    if (!incremental)
        return mw_texmgr_generate_mips(tm, t);
    mw_texmgr_regenerate_rect(t, xoffset, yoffset, width, height, update);
    return 1;
}

static int mw_texmgr_sub_raw_impl(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                                  const uint8_t palette[256][4], uint32_t palette_width,
                                  mw_mip_update *update, uint32_t name, uint32_t face)
{
    uint32_t level, width, height, format, type;
    uint32_t alignment, row_length, skip_rows, skip_pixels, swap;
    uint32_t pixel, source_width, row;
    const uint8_t *src;
    mw_texture *t;

    if (bytes < 60)
        return 0;

    level = mw_be32(payload + 4);
    width = mw_be32(payload + 16);
    height = mw_be32(payload + 20);
    format = mw_be32(payload + 24);
    type = mw_be32(payload + 28);
    alignment = mw_be32(payload + 32);
    row_length = mw_be32(payload + 36);
    skip_rows = mw_be32(payload + 40);
    skip_pixels = mw_be32(payload + 44);
    swap = mw_be32(payload + 48);
    if (level >= MW_MAX_MIP_LEVELS)
        return 0;

    t = mw_texmgr_find_face(tm, name, face);
    if (!t || !t->pixels[level] || t->target == MW_TEXTURE_TARGET_3D)
        return 0;

    pixel = t->indexed && format == 0x1900 ? mw_tex_raw_scalar_bytes(type) :
            mw_tex_pixel_bytes(format, type);
    source_width = row_length ? row_length : width;
    row = ((source_width * pixel + alignment - 1) / alignment) * alignment;
    src = payload + 60 + (size_t)skip_rows * row + (size_t)skip_pixels * pixel;
    return mw_texmgr_sub_rows(tm, t, level, mw_be32(payload + 8), mw_be32(payload + 12),
                              width, height, format, type, (int)swap, src, row, pixel,
                              palette, palette_width, update);
}

int mw_texmgr_sub_rgb565(mw_texture_manager *tm, mw_texture *t, uint32_t xoffset,
                         uint32_t yoffset, uint32_t width, uint32_t height,
                         const uint8_t *src, size_t pitch, mw_mip_update *update)
{
    return mw_texmgr_sub_rows(tm, t, 0U, xoffset, yoffset, width, height, 0x1907U, 0x8363U,
                              0, src, pitch, 2U, NULL, 0U, update);
}

int mw_texmgr_sub_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                      const uint8_t palette[256][4], uint32_t palette_width,
                      mw_mip_update *update)
{
    if (bytes < 60)
        return 0;
    return mw_texmgr_sub_raw_impl(tm, payload, bytes, palette, palette_width, update,
                                  mw_be32(payload), 0U);
}

int mw_texmgr_cube_sub_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                           const uint8_t palette[256][4], uint32_t palette_width,
                           mw_mip_update *update)
{
    if (bytes < 64 || mw_be32(payload + 4) >= MW_CUBE_FACES)
        return 0;
    return mw_texmgr_sub_raw_impl(tm, payload + 4, bytes - 4, palette, palette_width, update,
                                  mw_be32(payload), mw_be32(payload + 4));
}

/* Writes a box of tightly packed, big-endian source texels into a 3D level:
 * rows bottom first within each slice, slices in increasing z.  Index data
 * keeps the indices and expands them through `palette`. */
static int mw_texmgr_write_box(mw_texture_manager *tm, mw_texture *t, uint32_t level,
                               const uint32_t origin[3], const uint32_t size[3],
                               uint32_t format, uint32_t type, const uint8_t *src,
                               int indexed, const uint8_t palette[256][4],
                               uint32_t palette_width)
{
    uint32_t w = t->widths[level], h = t->heights[level];
    uint32_t pixel = indexed ? mw_tex_raw_scalar_bytes(type) : mw_tex_pixel_bytes(format, type);
    uint32_t y, z, x;

    if (indexed) {
        if (!mw_texmgr_allocate_indices(tm, t, level))
            return 0;
        t->indexed = 1U;
    } else {
        mw_texmgr_discard_indices(tm, t);
    }
    for (z = 0U; z < size[2]; ++z) {
        for (y = 0U; y < size[1]; ++y) {
            size_t at = ((size_t)(origin[2] + z) * h + origin[1] + y) * w + origin[0];
            uint32_t *dst = t->pixels[level] + at;

            mw_progress_texels(size[0]);
            if (indexed) {
                for (x = 0U; x < size[0]; ++x) {
                    uint32_t index = mw_tex_raw_word(src + (size_t)x * pixel, pixel, 0);

                    t->indices[level][at + x] = (uint8_t)index;
                    dst[x] = mw_texmgr_palette_texel(palette, palette_width, index);
                }
            } else {
                mw_tex_raw_row(dst, src, size[0], pixel, format, type, 0);
                mw_tex_apply_class_row(dst, size[0], format, t->klass[level]);
            }
            src += (size_t)size[0] * pixel;
        }
    }
    return 1;
}

int mw_texmgr_image_3d_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                           const uint8_t palette[256][4], uint32_t palette_width)
{
    static const uint32_t origin[3] = { 0U, 0U, 0U };
    uint32_t level, internal_format, size[3], format, type, source;
    mw_texture *t;

    if (bytes < MW_TEXTURE_3D_IMAGE_HEADER)
        return 0;
    level = mw_be32(payload + 4);
    internal_format = mw_be32(payload + 8);
    size[0] = mw_be32(payload + 12);
    size[1] = mw_be32(payload + 16);
    size[2] = mw_be32(payload + 20);
    format = mw_be32(payload + 24);
    type = mw_be32(payload + 28);
    source = mw_be32(payload + 32);
    if (level >= MW_MAX_MIP_LEVELS)
        return 0;
    t = mw_texmgr_get_or_create_target(tm, mw_be32(payload), 0U, MW_TEXTURE_TARGET_3D);
    if (!t)
        return 0;
    t->stale = 1U;
    if (!mw_texmgr_allocate_volume(tm, t, level, size[0], size[1], size[2]))
        return 0;
    t->base_format[level] = format;
    t->internal_rgb[level] = mw_texmgr_internal_rgb(internal_format);
    t->klass[level] = mw_texmgr_internal_class(internal_format);
    t->internal_format[level] = (uint16_t)internal_format;
    if (format == MW_GL_COLOR_INDEX) {
        t->internal_rgb[level] = 0U;
        t->klass[level] = ZZ9K_MGL_TEXCLASS_RGBA;
    }
    if (source == 0U) {
        if (format == MW_GL_COLOR_INDEX) {
            if (!mw_texmgr_allocate_indices(tm, t, level))
                return 0;
            t->indexed = 1U;
        } else {
            mw_texmgr_discard_indices(tm, t);
        }
        memset(t->pixels[level], 0, (size_t)mw_texmgr_level_texels(t, level) * sizeof(uint32_t));
    } else if (!mw_texmgr_write_box(tm, t, level, origin, size, format, type,
                                    payload + MW_TEXTURE_3D_IMAGE_HEADER,
                                    format == MW_GL_COLOR_INDEX, palette, palette_width)) {
        return 0;
    }
    return mw_texmgr_generates(t, level) ? mw_texmgr_generate_mips(tm, t) : 1;
}

int mw_texmgr_sub_3d_raw(mw_texture_manager *tm, const uint8_t *payload, size_t bytes,
                         const uint8_t palette[256][4], uint32_t palette_width)
{
    uint32_t level, origin[3], size[3], format, type, i;
    mw_texture *t;

    if (bytes < MW_TEXTURE_3D_SUB_HEADER)
        return 0;
    level = mw_be32(payload + 4);
    for (i = 0U; i < 3U; ++i) {
        origin[i] = mw_be32(payload + 8 + 4 * i);
        size[i] = mw_be32(payload + 20 + 4 * i);
    }
    format = mw_be32(payload + 32);
    type = mw_be32(payload + 36);
    if (level >= MW_MAX_MIP_LEVELS)
        return 0;
    t = mw_texmgr_find(tm, mw_be32(payload));
    if (!t || t->target != MW_TEXTURE_TARGET_3D || !t->pixels[level] ||
        origin[0] > t->widths[level] || size[0] > t->widths[level] - origin[0] ||
        origin[1] > t->heights[level] || size[1] > t->heights[level] - origin[1] ||
        origin[2] > t->depths[level] || size[2] > t->depths[level] - origin[2])
        return 0;
    t->stale = 1U;
    if (!mw_texmgr_write_box(tm, t, level, origin, size, format, type,
                             payload + MW_TEXTURE_3D_SUB_HEADER,
                             t->indexed && format == MW_GL_COLOR_INDEX, palette, palette_width))
        return 0;
    return mw_texmgr_generates(t, level) ? mw_texmgr_generate_mips(tm, t) : 1;
}

int mw_texmgr_param(mw_texture_manager *tm, uint32_t id, uint32_t pname, uint32_t value, float fvalue)
{
    mw_texture *master = mw_texmgr_get_or_create(tm, id);
    uint32_t i;

    if (!master)
        return 0;

    /* A cube map's faces share the name's sampler state. */
    for (i = 0; i < tm->capacity; ++i) {
        mw_texture *t = &tm->textures[i];

        if (!t->valid || t->id != id)
            continue;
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
        case 0x8072: /* GL_TEXTURE_WRAP_R */
            t->wrap_r = (uint16_t)value;
            break;
        case 0x813c: /* GL_TEXTURE_BASE_LEVEL */
            t->base_level = value;
            if (!mw_texmgr_regenerate(tm, t))
                return 0;
            break;
        case 0x813d: /* GL_TEXTURE_MAX_LEVEL */
            t->max_level_param = value;
            if (!mw_texmgr_regenerate(tm, t))
                return 0;
            break;
        case 0x813a: /* GL_TEXTURE_MIN_LOD */
            t->min_lod = fvalue;
            break;
        case 0x813b: /* GL_TEXTURE_MAX_LOD */
            t->max_lod = fvalue;
            break;
        case 0x84fe: /* GL_TEXTURE_MAX_ANISOTROPY_EXT */
            t->max_anisotropy = fvalue;
            break;
        case 0x8191: /* GL_GENERATE_MIPMAP */
            t->generate_mipmap = (value != 0);
            if (!mw_texmgr_regenerate(tm, t))
                return 0;
            break;
        default:
            break;
        }
    }
    return 1;
}
