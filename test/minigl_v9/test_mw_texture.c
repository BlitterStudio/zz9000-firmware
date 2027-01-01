/*
 * Unit tests for Wire Protocol v9 texture manager and image decoding
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "mw_types.h"
#include "mw_texture.h"

static void test_texture_image_raw_rgba8(void)
{
    mw_texture_manager tm;
    uint8_t payload[128];
    mw_texture *t;

    mw_texmgr_init(&tm);
    memset(payload, 0, sizeof(payload));

    /* 2x2 RGBA8 texture upload */
    mw_put_be32(payload, 1);      /* name = 1 */
    mw_put_be32(payload + 4, 0);  /* level = 0 */
    mw_put_be32(payload + 8, 4);  /* internal = 4 (RGBA) */
    mw_put_be32(payload + 12, 2); /* width = 2 */
    mw_put_be32(payload + 16, 2); /* height = 2 */
    mw_put_be32(payload + 20, 0x1908); /* GL_RGBA */
    mw_put_be32(payload + 24, 0x1401); /* GL_UNSIGNED_BYTE */
    mw_put_be32(payload + 28, 4); /* alignment = 4 */
    mw_put_be32(payload + 32, 0); /* row_length = 0 */
    mw_put_be32(payload + 36, 0); /* skip_rows = 0 */
    mw_put_be32(payload + 40, 0); /* skip_pixels = 0 */
    mw_put_be32(payload + 44, 0); /* swap = 0 */
    mw_put_be32(payload + 48, 0); /* lsb = 0 */
    mw_put_be32(payload + 52, 16);/* source = 16 bytes (2x2x4) */

    /* 4 pixels: red, green, blue, white */
    uint8_t *pix = payload + 56;
    pix[0] = 255; pix[1] = 0; pix[2] = 0; pix[3] = 255;     /* (0,0) Red */
    pix[4] = 0; pix[5] = 255; pix[6] = 0; pix[7] = 255;     /* (1,0) Green */
    pix[8] = 0; pix[9] = 0; pix[10] = 255; pix[11] = 255;   /* (0,1) Blue */
    pix[12] = 255; pix[13] = 255; pix[14] = 255; pix[15] = 255; /* (1,1) White */

    assert(mw_texmgr_image_raw(&tm, payload, 56 + 16, NULL, 0));

    t = mw_texmgr_find(&tm, 1);
    assert(t != NULL);
    assert(t->widths[0] == 2 && t->heights[0] == 2);
    assert(t->pixels[0] != NULL);

    /* Verify decoded 32-bit RGBA words */
    assert(t->pixels[0][0] == 0xff0000ff); /* Red */
    assert(t->pixels[0][1] == 0x00ff00ff); /* Green */
    assert(t->pixels[0][2] == 0x0000ffff); /* Blue */
    assert(t->pixels[0][3] == 0xffffffff); /* White */

    mw_texmgr_destroy(&tm);
    printf("PASS: test_texture_image_raw_rgba8\n");
}

static void test_texture_image_raw_rgb565(void)
{
    mw_texture_manager tm;
    uint8_t payload[128];
    mw_texture *t;

    mw_texmgr_init(&tm);
    memset(payload, 0, sizeof(payload));

    /* 1x1 RGB565 texture upload: pure red (0xf800) */
    mw_put_be32(payload, 2);      /* name = 2 */
    mw_put_be32(payload + 4, 0);  /* level = 0 */
    mw_put_be32(payload + 8, 3);  /* internal = 3 (RGB) */
    mw_put_be32(payload + 12, 1); /* width = 1 */
    mw_put_be32(payload + 16, 1); /* height = 1 */
    mw_put_be32(payload + 20, 0x1907); /* GL_RGB */
    mw_put_be32(payload + 24, 0x8363); /* GL_UNSIGNED_SHORT_5_6_5 */
    mw_put_be32(payload + 28, 2); /* alignment = 2 */
    mw_put_be32(payload + 52, 2); /* source = 2 bytes */

    /* 0xf800 is full red (5 bits red = 31, green = 0, blue = 0) */
    payload[56] = 0xf8;
    payload[57] = 0x00;

    assert(mw_texmgr_image_raw(&tm, payload, 56 + 4, NULL, 0));

    t = mw_texmgr_find(&tm, 2);
    assert(t != NULL);
    assert(t->widths[0] == 1 && t->heights[0] == 1);
    assert(t->pixels[0] != NULL);

    /* Decoded RGB565 red should be (255, 0, 0, 255) */
    assert(t->pixels[0][0] == 0xff0000ff);

    mw_texmgr_destroy(&tm);
    printf("PASS: test_texture_image_raw_rgb565\n");
}

static uint32_t expected_rgb565(uint32_t word)
{
    uint32_t r = (word >> 11) * 255 / 31;
    uint32_t g = ((word >> 5) & 63) * 255 / 63;
    uint32_t b = (word & 31) * 255 / 31;
    return (r << 24) | (g << 16) | (b << 8) | 255U;
}

/* Wire swap = 1 is the native A32 layout. Check the full RGBA8 copy:
 * packing back into RGB565 would hide errors in the low bits. */
static void test_rgb565_byte_orders(void)
{
    static uint8_t image[56 + 65536 * 2];
    uint8_t sub[60 + 3 * 40] = {0};
    mw_texture_manager tm;
    mw_mip_update update;

    mw_texmgr_init(&tm);
    mw_put_be32(image, 1);
    mw_put_be32(image + 8, 3);
    mw_put_be32(image + 12, 256);
    mw_put_be32(image + 16, 256);
    mw_put_be32(image + 20, 0x1907);
    mw_put_be32(image + 24, 0x8363);
    mw_put_be32(image + 28, 2);
    mw_put_be32(image + 52, sizeof(image) - 56);

    /* Patch (3,1) from (1,1). 17 source words at alignment 8 give a
     * 40-byte pitch. Each row has one vector and seven scalar texels. */
    mw_put_be32(sub, 1);
    mw_put_be32(sub + 8, 3);
    mw_put_be32(sub + 12, 1);
    mw_put_be32(sub + 16, 15);
    mw_put_be32(sub + 20, 2);
    mw_put_be32(sub + 24, 0x1907);
    mw_put_be32(sub + 28, 0x8363);
    mw_put_be32(sub + 32, 8);
    mw_put_be32(sub + 36, 17);
    mw_put_be32(sub + 40, 1);
    mw_put_be32(sub + 44, 1);
    mw_put_be32(sub + 56, sizeof(sub) - 60);

    for (unsigned swap = 0; swap < 2; ++swap) {
        mw_put_be32(image + 44, swap);
        for (unsigned i = 0; i < 65536; ++i) {
            image[56 + 2 * i + swap] = (uint8_t)(i >> 8);
            image[57 + 2 * i - swap] = (uint8_t)i;
        }
        assert(mw_texmgr_image_raw(&tm, image, sizeof(image), NULL, 0));
        const mw_texture *t = mw_texmgr_find(&tm, 1);
        assert(t);
        for (unsigned i = 0; i < 65536; ++i)
            assert(t->pixels[0][i] == expected_rgb565(i));

        mw_put_be32(sub + 48, swap);
        for (unsigned y = 1; y <= 2; ++y)
            memcpy(sub + 60 + y * 40 + 2, image + 56 + (16 + y) * 512, 30);
        assert(mw_texmgr_sub_raw(&tm, sub, sizeof(sub), NULL, 0, &update));
        for (unsigned y = 0; y < 4; ++y) {
            for (unsigned x = 0; x < 256; ++x) {
                unsigned patched = y >= 1 && y <= 2 && x >= 3 && x < 18;
                unsigned word = patched ? (16 + y) * 256 + x - 3 : y * 256 + x;
                assert(t->pixels[0][y * 256 + x] == expected_rgb565(word));
            }
        }
    }
    mw_texmgr_destroy(&tm);
    printf("PASS: test_rgb565_byte_orders\n");
}

static void test_texture_generate_mipmap(void)
{
    mw_texture_manager tm;
    uint8_t payload[128];
    uint8_t *pix;
    mw_texture *t;
    unsigned x, y;

    mw_texmgr_init(&tm);
    memset(payload, 0, sizeof(payload));

    /* Regenerate a non-uniform 4x4 base level so every derived level's
     * content, not just its dimensions, is checked. */
    mw_texmgr_param(&tm, 3, 0x8191 /* GL_GENERATE_MIPMAP */, 1, 0.0f);
    mw_put_be32(payload, 3);
    mw_put_be32(payload + 4, 0);
    mw_put_be32(payload + 8, 4);
    mw_put_be32(payload + 12, 4);
    mw_put_be32(payload + 16, 4);
    mw_put_be32(payload + 20, 0x1908);
    mw_put_be32(payload + 24, 0x1401);
    mw_put_be32(payload + 28, 4);
    mw_put_be32(payload + 52, 64);
    pix = payload + 56;
    for (y = 0; y < 4; ++y) {
        for (x = 0; x < 4; ++x) {
            uint32_t rgba = y < 2 ? (x < 2 ? 0xff0000ffU : 0x00ff00ffU)
                                  : (x < 2 ? 0x0000ffffU : 0xffffffffU);
            mw_put_be32(pix + (y * 4 + x) * 4, rgba);
        }
    }
    assert(mw_texmgr_image_raw(&tm, payload, 56 + 64, NULL, 0));

    t = mw_texmgr_find(&tm, 3);
    assert(t != NULL);
    assert(t->widths[1] == 2 && t->heights[1] == 2);
    assert(t->pixels[1][0] == 0xff0000ffU);
    assert(t->pixels[1][1] == 0x00ff00ffU);
    assert(t->pixels[1][2] == 0x0000ffffU);
    assert(t->pixels[1][3] == 0xffffffffU);
    assert(t->widths[2] == 1 && t->heights[2] == 1);
    assert(t->pixels[2][0] == 0x808080ffU);

    /* Replacing level zero must rebuild the chain and discard deeper,
     * now-invalid generated levels. */
    memset(payload + 56, 0xff, 16);
    for (x = 0; x < 4; ++x)
        mw_put_be32(payload + 56 + x * 4, 0xffff00ffU);
    mw_put_be32(payload + 12, 2);
    mw_put_be32(payload + 16, 2);
    mw_put_be32(payload + 52, 16);
    assert(mw_texmgr_image_raw(&tm, payload, 56 + 16, NULL, 0));
    assert(t->widths[0] == 2 && t->heights[0] == 2);
    assert(t->widths[1] == 1 && t->heights[1] == 1);
    assert(t->pixels[1][0] == 0xffff00ffU);
    assert(t->widths[2] == 0 && t->heights[2] == 0 && t->pixels[2] == NULL);

    mw_texmgr_destroy(&tm);
    printf("PASS: test_texture_generate_mipmap\n");
}

static void test_texture_sub_raw(void)
{
    mw_texture_manager tm;
    uint8_t payload[128];
    mw_texture *t;

    mw_texmgr_init(&tm);
    memset(payload, 0, sizeof(payload));

    /* 1. Storage-only allocation (source = 0) of 4x4 texture */
    mw_put_be32(payload, 4);
    mw_put_be32(payload + 4, 0);
    mw_put_be32(payload + 8, 4);
    mw_put_be32(payload + 12, 4);
    mw_put_be32(payload + 16, 4);
    mw_put_be32(payload + 20, 0x1908);
    mw_put_be32(payload + 24, 0x1401);
    mw_put_be32(payload + 28, 4);
    mw_put_be32(payload + 52, 0); /* source_bytes = 0 */

    assert(mw_texmgr_image_raw(&tm, payload, 56, NULL, 0));
    t = mw_texmgr_find(&tm, 4);
    assert(t != NULL && t->widths[0] == 4 && t->heights[0] == 4);

    /* 2. Banded upload: sub-image 2x2 at (1, 1) */
    memset(payload, 0, sizeof(payload));
    mw_put_be32(payload, 4);      /* name = 4 */
    mw_put_be32(payload + 4, 0);  /* level = 0 */
    mw_put_be32(payload + 8, 1);  /* xoffset = 1 */
    mw_put_be32(payload + 12, 1); /* yoffset = 1 */
    mw_put_be32(payload + 16, 2); /* width = 2 */
    mw_put_be32(payload + 20, 2); /* height = 2 */
    mw_put_be32(payload + 24, 0x1908);
    mw_put_be32(payload + 28, 0x1401);
    mw_put_be32(payload + 32, 4);
    mw_put_be32(payload + 56, 16);/* source = 16 */

    uint8_t *pix = payload + 60;
    for (int k = 0; k < 16; ++k) pix[k] = 255; /* White (255, 255, 255, 255) */

    {
        mw_mip_update update;

        assert(mw_texmgr_sub_raw(&tm, payload, 60 + 16, NULL, 0, &update));
    }

    /* Check that pixel (0,0) is still 0 (from storage-only alloc) */
    assert(t->pixels[0][0] == 0);
    /* Check that pixel (1,1) is now White */
    assert(t->pixels[0][1 * 4 + 1] == 0xffffffff);

    mw_texmgr_destroy(&tm);
    printf("PASS: test_texture_sub_raw\n");
}
static void test_texture_indexed_palette(void)
{
    mw_texture_manager tm;
    uint8_t payload[128];
    uint8_t palette[256][4];
    mw_texture *t;

    mw_texmgr_init(&tm);
    memset(payload, 0, sizeof(payload));
    memset(palette, 0, sizeof(palette));

    /* Palette: index 0 = Red, index 1 = Green, index 2 = Blue */
    palette[0][0] = 255; palette[0][1] = 0;   palette[0][2] = 0;   palette[0][3] = 255;
    palette[1][0] = 0;   palette[1][1] = 255; palette[1][2] = 0;   palette[1][3] = 255;
    palette[2][0] = 0;   palette[2][1] = 0;   palette[2][2] = 255; palette[2][3] = 255;

    /* 2x2 indexed texture: indices 0, 1, 2, 0 */
    mw_put_be32(payload, 5);      /* name = 5 */
    mw_put_be32(payload + 4, 0);  /* level = 0 */
    mw_put_be32(payload + 8, 4);  /* internal = RGBA */
    mw_put_be32(payload + 12, 2); /* width = 2 */
    mw_put_be32(payload + 16, 2); /* height = 2 */
    mw_put_be32(payload + 20, 0x1900); /* GL_COLOR_INDEX */
    mw_put_be32(payload + 24, 0x1401); /* GL_UNSIGNED_BYTE */
    mw_put_be32(payload + 28, 1); /* alignment = 1 */
    mw_put_be32(payload + 52, 4); /* source = 4 bytes */

    uint8_t *idx = payload + 56;
    idx[0] = 0; idx[1] = 1; idx[2] = 2; idx[3] = 0;

    assert(mw_texmgr_image_raw(&tm, payload, 56 + 4, palette, 3));

    t = mw_texmgr_find(&tm, 5);
    assert(t != NULL && t->indexed);
    assert(t->pixels[0][0] == 0xff0000ff); /* Red */
    assert(t->pixels[0][1] == 0x00ff00ff); /* Green */
    assert(t->pixels[0][2] == 0x0000ffff); /* Blue */
    assert(t->pixels[0][3] == 0xff0000ff); /* Red */

    mw_texmgr_destroy(&tm);
    printf("PASS: test_texture_indexed_palette\n");
}

static void test_indexed_subupdate_after_mipmap_regeneration(void)
{
    mw_texture_manager tm;
    uint8_t image[128] = {0};
    uint8_t subimage[128] = {0};
    uint8_t palette[256][4] = {{0}};
    mw_texture *t;
    uint32_t i;

    palette[1][0] = 0xffU; palette[1][3] = 0xffU;
    palette[2][1] = 0xffU; palette[2][3] = 0xffU;
    mw_texmgr_init(&tm);

    mw_put_be32(image, 6U);
    mw_put_be32(image + 4, 0U);
    mw_put_be32(image + 8, 4U);
    mw_put_be32(image + 12, 4U);
    mw_put_be32(image + 16, 4U);
    mw_put_be32(image + 20, 0x1900U);
    mw_put_be32(image + 24, 0x1401U);
    mw_put_be32(image + 28, 1U);
    mw_put_be32(image + 52, 16U);
    for (i = 0U; i < 16U; ++i)
        image[56U + i] = 1U;
    assert(mw_texmgr_image_raw(&tm, image, 72U, palette, 3U));

    mw_put_be32(image + 4, 1U);
    mw_put_be32(image + 12, 2U);
    mw_put_be32(image + 16, 2U);
    mw_put_be32(image + 52, 4U);
    memset(image + 56, 1, 4U);
    assert(mw_texmgr_image_raw(&tm, image, 60U, palette, 3U));
    assert(mw_texmgr_param(&tm, 6U, 0x8191U, 1U, 0.0f));
    t = mw_texmgr_find(&tm, 6U);
    assert(t != NULL && t->indices[1] == NULL);

    mw_put_be32(subimage, 6U);
    mw_put_be32(subimage + 4, 1U);
    mw_put_be32(subimage + 16, 1U);
    mw_put_be32(subimage + 20, 1U);
    mw_put_be32(subimage + 24, 0x1900U);
    mw_put_be32(subimage + 28, 0x1401U);
    mw_put_be32(subimage + 32, 1U);
    mw_put_be32(subimage + 56, 1U);
    subimage[60] = 2U;
    {
        mw_mip_update update;

        assert(mw_texmgr_sub_raw(&tm, subimage, 61U, palette, 3U, &update));
    }
    assert(t->indices[1] != NULL);
    assert(t->indices[1][0] == 2U);
    assert(t->pixels[1][0] == 0x00ff00ffU);

    mw_texmgr_destroy(&tm);
    printf("PASS: test_indexed_subupdate_after_mipmap_regeneration\n");
}


/* ---- incremental regeneration after a level 0 sub-image ----
 *
 * Texture A takes the commands as they come.  Texture B is the oracle: its
 * chain is declared stale before every sub-image, which forces the full
 * regenerator the baseline always ran.  Both must hold identical levels. */

static uint32_t g_rng = 12345U;
static uint8_t g_buf[70000];
static uint8_t g_data[8192];
static uint32_t g_before[MW_MAX_MIP_LEVELS][16384];

static uint32_t rnd(void)
{
    g_rng = g_rng * 1664525U + 1013904223U;
    return g_rng >> 8;
}

static void random_bytes(uint8_t *out, uint32_t bytes)
{
    uint32_t i;

    for (i = 0U; i < bytes; ++i)
        out[i] = (uint8_t)rnd();
}

static void put_image(mw_texture_manager *tm, uint32_t name, uint32_t level,
                      uint32_t internal, uint32_t w, uint32_t h, uint32_t format,
                      const uint8_t *data, uint32_t bytes,
                      const uint8_t palette[256][4], uint32_t palette_width)
{
    memset(g_buf, 0, 56U);
    mw_put_be32(g_buf, name);
    mw_put_be32(g_buf + 4, level);
    mw_put_be32(g_buf + 8, internal);
    mw_put_be32(g_buf + 12, w);
    mw_put_be32(g_buf + 16, h);
    mw_put_be32(g_buf + 20, format);
    mw_put_be32(g_buf + 24, 0x1401U);
    mw_put_be32(g_buf + 28, 1U);
    mw_put_be32(g_buf + 52, bytes);
    memcpy(g_buf + 56, data, bytes);
    assert(mw_texmgr_image_raw(tm, g_buf, 56U + bytes, palette, palette_width));
}

static int put_sub(mw_texture_manager *tm, uint32_t name, uint32_t level,
                   uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t format,
                   const uint8_t *data, uint32_t bytes,
                   const uint8_t palette[256][4], uint32_t palette_width,
                   mw_mip_update *update)
{
    memset(g_buf, 0, 60U);
    mw_put_be32(g_buf, name);
    mw_put_be32(g_buf + 4, level);
    mw_put_be32(g_buf + 8, x);
    mw_put_be32(g_buf + 12, y);
    mw_put_be32(g_buf + 16, w);
    mw_put_be32(g_buf + 20, h);
    mw_put_be32(g_buf + 24, format);
    mw_put_be32(g_buf + 28, 0x1401U);
    mw_put_be32(g_buf + 32, 1U);
    mw_put_be32(g_buf + 56, bytes);
    memcpy(g_buf + 60, data, bytes);
    return mw_texmgr_sub_raw(tm, g_buf, 60U + bytes, palette, palette_width, update);
}

static int pixels_are_rgba(const uint32_t *pixels, const uint8_t *rgba, uint32_t texels)
{
    uint32_t i;

    for (i = 0U; i < texels; ++i)
        if (pixels[i] != (((uint32_t)rgba[i * 4U] << 24) | ((uint32_t)rgba[i * 4U + 1U] << 16) |
                          ((uint32_t)rgba[i * 4U + 2U] << 8) | rgba[i * 4U + 3U]))
            return 0;
    return 1;
}

static void assert_same_chain(const mw_texture *a, const mw_texture *b)
{
    uint32_t lvl;

    for (lvl = 0U; lvl < MW_MAX_MIP_LEVELS; ++lvl) {
        assert((a->pixels[lvl] != NULL) == (b->pixels[lvl] != NULL));
        assert((a->indices[lvl] != NULL) == (b->indices[lvl] != NULL));
        if (!a->pixels[lvl])
            continue;
        assert(a->widths[lvl] == b->widths[lvl] && a->heights[lvl] == b->heights[lvl]);
        assert(a->internal_rgb[lvl] == b->internal_rgb[lvl]);
        assert(memcmp(a->pixels[lvl], b->pixels[lvl],
                      (size_t)a->widths[lvl] * a->heights[lvl] * 4U) == 0);
        if (a->indices[lvl])
            assert(memcmp(a->indices[lvl], b->indices[lvl],
                          (size_t)a->widths[lvl] * a->heights[lvl]) == 0);
    }
    assert(a->indexed == b->indexed);
}

static void snapshot(const mw_texture *t)
{
    uint32_t lvl;

    for (lvl = 0U; lvl < MW_MAX_MIP_LEVELS; ++lvl)
        if (t->pixels[lvl])
            memcpy(g_before[lvl], t->pixels[lvl],
                   (size_t)t->widths[lvl] * t->heights[lvl] * 4U);
}

/* Texel (x, y) of the level below a pw x ph level reads columns 2x and 2x+1
 * and rows 2y and 2y+1, an edge repeating the last.  Rebuild the dependent
 * rectangle texel by texel, independently of the interval arithmetic in the
 * texture manager, and check what the update reports and what changed. */
static void check_update(const mw_texture *t, const mw_mip_update *update,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    uint32_t px = x, py = y, pw = w, ph = h;
    uint32_t lvl, deepest = 0U, last = 0U, i, j;

    for (lvl = 0U; lvl < MW_MAX_MIP_LEVELS && t->pixels[lvl]; ++lvl)
        last = lvl;
    /* level 0: only the sub-image changed */
    for (j = 0U; j < t->heights[0]; ++j)
        for (i = 0U; i < t->widths[0]; ++i)
            if (!(i >= x && i < x + w && j >= y && j < y + h))
                assert(g_before[0][j * t->widths[0] + i] == t->pixels[0][j * t->widths[0] + i]);
    for (lvl = 1U; lvl <= last; ++lvl) {
        uint32_t lw = t->widths[lvl], lh = t->heights[lvl];
        uint32_t sw = t->widths[lvl - 1U], sh = t->heights[lvl - 1U];
        uint32_t x0 = lw, y0 = lh, x1 = 0U, y1 = 0U;
        int any = 0;

        for (j = 0U; j < lh; ++j)
            for (i = 0U; i < lw; ++i) {
                uint32_t cx0 = 2U * i, cx1 = cx0 + 1U < sw ? cx0 + 1U : cx0;
                uint32_t cy0 = 2U * j, cy1 = cy0 + 1U < sh ? cy0 + 1U : cy0;
                int hit = ((cx0 >= px && cx0 < px + pw) || (cx1 >= px && cx1 < px + pw)) &&
                          ((cy0 >= py && cy0 < py + ph) || (cy1 >= py && cy1 < py + ph));
                if (hit) {
                    any = 1;
                    if (i < x0) x0 = i;
                    if (j < y0) y0 = j;
                    if (i + 1U > x1) x1 = i + 1U;
                    if (j + 1U > y1) y1 = j + 1U;
                }
            }
        /* nothing outside the dependent rectangle may have changed */
        for (j = 0U; j < lh; ++j)
            for (i = 0U; i < lw; ++i)
                if (!any || i < x0 || i >= x1 || j < y0 || j >= y1)
                    assert(g_before[lvl][j * lw + i] == t->pixels[lvl][j * lw + i]);
        if (!any) {
            /* Only dropped columns or rows: nothing from here down. */
            pw = ph = 0U;
            continue;
        }
        deepest = lvl;
        if (update->mode == MW_MIP_UPLOAD_RECT) {
            assert(lvl <= update->levels);
            assert(update->rect[lvl].x == x0 && update->rect[lvl].y == y0 &&
                   update->rect[lvl].width == x1 - x0 && update->rect[lvl].height == y1 - y0);
        }
        px = x0; py = y0; pw = x1 - x0; ph = y1 - y0;
    }
    if (update->mode == MW_MIP_UPLOAD_RECT)
        assert(update->levels == deepest);
}

static void make_pair(mw_texture_manager *tm, uint32_t w, uint32_t h, uint32_t internal,
                      mw_texture **a, mw_texture **b)
{
    uint32_t name;

    random_bytes(g_data, w * h * 4U);
    for (name = 1U; name <= 2U; ++name) {
        assert(mw_texmgr_param(tm, name, 0x8191U, 1U, 0.0f));
        put_image(tm, name, 0U, internal, w, h, 0x1908U, g_data, w * h * 4U, NULL, 0U);
    }
    *a = mw_texmgr_find(tm, 1U);
    *b = mw_texmgr_find(tm, 2U);
    assert(*a && *b && !(*a)->stale && !(*b)->stale);
}

/* Apply one sub-image to A as it comes and to B through the full path. */
static void sub_both(mw_texture_manager *tm, mw_texture *a, mw_texture *b,
                     uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t format,
                     const uint8_t *data, uint32_t bytes,
                     const uint8_t palette[256][4], uint32_t palette_width,
                     mw_mip_update *ua)
{
    mw_mip_update ub;

    snapshot(a);
    assert(put_sub(tm, 1U, 0U, x, y, w, h, format, data, bytes, palette, palette_width, ua));
    b->stale = 1U;
    assert(put_sub(tm, 2U, 0U, x, y, w, h, format, data, bytes, palette, palette_width, &ub));
    assert(ub.mode == MW_MIP_UPLOAD_ALL);
    assert(!a->stale && !b->stale);
    assert_same_chain(a, b);
}

static void test_incremental_sub_raw_matches_full(void)
{
    static const uint32_t shapes[][2] = {
        {1, 1}, {2, 1}, {1, 2}, {1, 7}, {7, 1}, {1, 16}, {16, 1}, {3, 3}, {5, 3},
        {3, 5}, {9, 6}, {4, 4}, {17, 2}, {2, 17}, {33, 33}, {32, 8}, {8, 32}
    };
    uint32_t s, op;

    for (s = 0U; s < sizeof(shapes) / sizeof(shapes[0]); ++s) {
        uint32_t w = shapes[s][0], h = shapes[s][1];
        mw_texture_manager tm;
        mw_texture *a, *b;
        unsigned rects = 0U;

        mw_texmgr_init(&tm);
        make_pair(&tm, w, h, (s & 1U) ? 3U : 4U, &a, &b);
        for (op = 0U; op < 160U; ++op) {
            uint32_t x, y, sw, sh;
            mw_mip_update ua;

            switch (rnd() % 6U) {
            case 0: x = 0U; y = 0U; sw = w; sh = h; break;
            case 1: x = w - 1U; y = 0U; sw = 1U; sh = h; break;
            case 2: x = 0U; y = h - 1U; sw = w; sh = 1U; break;
            case 3: x = w - 1U; y = h - 1U; sw = 1U; sh = 1U; break;
            default:
                x = rnd() % w; y = rnd() % h;
                sw = 1U + rnd() % (w - x); sh = 1U + rnd() % (h - y);
                break;
            }
            random_bytes(g_data, sw * sh * 4U);
            sub_both(&tm, a, b, x, y, sw, sh, 0x1908U, g_data, sw * sh * 4U, NULL, 0U, &ua);
            check_update(a, &ua, x, y, sw, sh);
            if (ua.mode == MW_MIP_UPLOAD_RECT)
                ++rects;
            assert(ua.mode == MW_MIP_UPLOAD_RECT);
        }
        assert(rects != 0U);
        mw_texmgr_destroy(&tm);
    }
    printf("PASS: test_incremental_sub_raw_matches_full\n");
}

static void test_incremental_sub_raw_fallbacks(void)
{
    mw_texture_manager tm;
    mw_texture *a, *b;
    mw_mip_update ua;
    uint8_t explicit_mip[4U * 4U * 4U];

    mw_texmgr_init(&tm);
    make_pair(&tm, 8U, 8U, 4U, &a, &b);
    random_bytes(g_data, 4U * 4U * 4U);

    /* An explicit mip overwrites a generated level: the chain is unproven,
     * so the next base update regenerates it whole and replaces that level. */
    random_bytes(explicit_mip, sizeof(explicit_mip));
    put_image(&tm, 1U, 1U, 4U, 4U, 4U, 0x1908U, explicit_mip, sizeof(explicit_mip), NULL, 0U);
    put_image(&tm, 2U, 1U, 4U, 4U, 4U, 0x1908U, explicit_mip, sizeof(explicit_mip), NULL, 0U);
    assert(a->stale && b->stale);
    assert(pixels_are_rgba(a->pixels[1], explicit_mip, 16U));
    sub_both(&tm, a, b, 1U, 1U, 2U, 2U, 0x1908U, g_data, 16U, NULL, 0U, &ua);
    assert(ua.mode == MW_MIP_UPLOAD_ALL);
    assert(!pixels_are_rgba(a->pixels[1], explicit_mip, 16U));
    sub_both(&tm, a, b, 0U, 0U, 1U, 1U, 0x1908U, g_data, 4U, NULL, 0U, &ua);
    assert(ua.mode == MW_MIP_UPLOAD_RECT && ua.levels == 3U);

    /* A level 0 image of another size restarts the chain. */
    random_bytes(g_data, 16U * 4U * 4U);
    put_image(&tm, 1U, 0U, 4U, 16U, 4U, 0x1908U, g_data, 16U * 4U * 4U, NULL, 0U);
    put_image(&tm, 2U, 0U, 4U, 16U, 4U, 0x1908U, g_data, 16U * 4U * 4U, NULL, 0U);
    assert(a->widths[1] == 8U && a->heights[1] == 2U && !a->stale);
    random_bytes(g_data, 64U);
    sub_both(&tm, a, b, 14U, 2U, 2U, 2U, 0x1908U, g_data, 16U, NULL, 0U, &ua);
    assert(ua.mode == MW_MIP_UPLOAD_RECT);
    check_update(a, &ua, 14U, 2U, 2U, 2U);

    /* Metadata that is not what the generator leaves: an extra deep level and
     * a wrong format flag both force the full regenerator. */
    assert(mw_texmgr_allocate_level(&tm, a, 6U, 2U, 2U));
    sub_both(&tm, a, b, 0U, 0U, 1U, 1U, 0x1908U, g_data, 4U, NULL, 0U, &ua);
    assert(ua.mode == MW_MIP_UPLOAD_ALL && a->pixels[6] == NULL);
    a->internal_rgb[2] ^= 1U;
    sub_both(&tm, a, b, 0U, 0U, 1U, 1U, 0x1908U, g_data, 4U, NULL, 0U, &ua);
    assert(ua.mode == MW_MIP_UPLOAD_ALL && a->internal_rgb[2] == a->internal_rgb[0]);
    sub_both(&tm, a, b, 0U, 0U, 1U, 1U, 0x1908U, g_data, 4U, NULL, 0U, &ua);
    assert(ua.mode == MW_MIP_UPLOAD_RECT);

    /* A zero-size rectangle keeps the baseline's full pass. */
    sub_both(&tm, a, b, 3U, 3U, 0U, 0U, 0x1908U, g_data, 0U, NULL, 0U, &ua);
    assert(ua.mode == MW_MIP_UPLOAD_ALL);

    /* A sub-image of a deeper level is explicit data: no regeneration, the
     * rest of the chain untouched, and the chain is unproven afterwards. */
    snapshot(a);
    random_bytes(g_data, 16U);
    assert(put_sub(&tm, 1U, 1U, 0U, 0U, 2U, 2U, 0x1908U, g_data, 16U, NULL, 0U, &ua));
    assert(ua.mode == MW_MIP_UPLOAD_ALL && a->stale);
    assert(memcmp(g_before[0], a->pixels[0], 16U * 4U * 4U) == 0);
    assert(memcmp(g_before[2], a->pixels[2], (size_t)a->widths[2] * a->heights[2] * 4U) == 0);
    assert(a->pixels[1][0] != g_before[1][0] || a->pixels[1][1] != g_before[1][1]);

    /* Without GL_GENERATE_MIPMAP nothing is regenerated. */
    assert(mw_texmgr_param(&tm, 1U, 0x8191U, 0U, 0.0f));
    snapshot(a);
    random_bytes(g_data, 16U);
    assert(put_sub(&tm, 1U, 0U, 0U, 0U, 2U, 2U, 0x1908U, g_data, 16U, NULL, 0U, &ua));
    assert(ua.mode == MW_MIP_UPLOAD_ALL && a->stale);
    assert(memcmp(g_before[1], a->pixels[1], (size_t)a->widths[1] * a->heights[1] * 4U) == 0);
    /* Enabling it again regenerates whole and restores the incremental path. */
    assert(mw_texmgr_param(&tm, 1U, 0x8191U, 1U, 0.0f));
    assert(!a->stale);
    random_bytes(g_data, 4U);
    assert(put_sub(&tm, 1U, 0U, 5U, 1U, 1U, 1U, 0x1908U, g_data, 4U, NULL, 0U, &ua));
    assert(ua.mode == MW_MIP_UPLOAD_RECT);

    mw_texmgr_destroy(&tm);
    printf("PASS: test_incremental_sub_raw_fallbacks\n");
}

static void test_incremental_sub_raw_indexed(void)
{
    static const uint32_t shapes[][2] = { {8, 8}, {5, 3}, {1, 6}, {6, 1} };
    uint8_t palette[256][4];
    uint32_t s, op;

    random_bytes(&palette[0][0], sizeof(palette));
    for (s = 0U; s < sizeof(shapes) / sizeof(shapes[0]); ++s) {
        uint32_t w = shapes[s][0], h = shapes[s][1], name;
        mw_texture_manager tm;
        mw_texture *a, *b;
        mw_mip_update ua;

        mw_texmgr_init(&tm);
        random_bytes(g_data, w * h);
        for (name = 1U; name <= 2U; ++name) {
            assert(mw_texmgr_param(&tm, name, 0x8191U, 1U, 0.0f));
            put_image(&tm, name, 0U, 4U, w, h, 0x1900U, g_data, w * h, palette, 200U);
        }
        a = mw_texmgr_find(&tm, 1U);
        b = mw_texmgr_find(&tm, 2U);
        assert(a->indexed && a->indices[0] && !a->stale);
        for (op = 0U; op < 60U; ++op) {
            uint32_t x = rnd() % w, y = rnd() % h;
            uint32_t sw = 1U + rnd() % (w - x), sh = 1U + rnd() % (h - y);

            random_bytes(g_data, sw * sh); /* indices 200..255 are out of range */
            sub_both(&tm, a, b, x, y, sw, sh, 0x1900U, g_data, sw * sh, palette, 200U, &ua);
            check_update(a, &ua, x, y, sw, sh);
            assert(a->indices[0] != NULL && a->indices[1] == NULL);
            assert(ua.mode == MW_MIP_UPLOAD_RECT);
        }
        /* A direct-colour sub-image drops the index copy of an indexed texture. */
        random_bytes(g_data, 4U);
        sub_both(&tm, a, b, 0U, 0U, 1U, 1U, 0x1908U, g_data, 4U, palette, 200U, &ua);
        assert(!a->indexed && a->indices[0] == NULL);
        check_update(a, &ua, 0U, 0U, 1U, 1U);
        mw_texmgr_destroy(&tm);
    }
    printf("PASS: test_incremental_sub_raw_indexed\n");
}

/* ---- GL_LUMINANCE / GL_UNSIGNED_BYTE decoding (Quake's dynamic lightmaps) ----
 *
 * Expected texels come from the GL definition, (L, L, L, 255), not from the
 * decoder.  Layouts take the full unpack state: alignment, row length, skip
 * rows and skip pixels.  A twin texture receiving the same texels as RGBA
 * through the generic decoder must keep an identical chain, update mode and
 * rectangles. */

#define LUM_MAX_W 128U
#define LUM_MAX_H 128U

static uint8_t g_lum[LUM_MAX_W * LUM_MAX_H];
static uint8_t g_lum_rgba[LUM_MAX_W * LUM_MAX_H * 4U];
static uint8_t g_lum_buf[70000];

static uint32_t lum_word(uint8_t l)
{
    return ((uint32_t)l << 24) | ((uint32_t)l << 16) | ((uint32_t)l << 8) | 0xffU;
}

/* Lay w x h texels out under an unpack state; everything else is 0xa5. */
static uint32_t lum_layout(uint8_t *out, uint32_t w, uint32_t h, uint32_t alignment,
                           uint32_t row_length, uint32_t skip_rows, uint32_t skip_pixels,
                           const uint8_t *texels)
{
    uint32_t src_w = row_length ? row_length : w;
    uint32_t row = ((src_w + alignment - 1U) / alignment) * alignment;
    uint32_t bytes = (skip_rows + h) * row, x, y;

    assert(bytes <= sizeof(g_lum_buf) - 60U);
    memset(out, 0xa5, bytes);
    for (y = 0U; y < h; ++y)
        for (x = 0U; x < w; ++x)
            out[(skip_rows + y) * row + skip_pixels + x] = texels[y * w + x];
    return bytes;
}

/* The source bytes are already at g_lum_buf + 56. */
static void lum_put_image(mw_texture_manager *tm, uint32_t name, uint32_t w, uint32_t h,
                          uint32_t format, uint32_t type, uint32_t alignment,
                          uint32_t row_length, uint32_t skip_rows, uint32_t skip_pixels,
                          uint32_t swap, uint32_t bytes)
{
    memset(g_lum_buf, 0, 56U);
    mw_put_be32(g_lum_buf, name);
    mw_put_be32(g_lum_buf + 8, format == 0x1909U ? 0x1909U : 4U);
    mw_put_be32(g_lum_buf + 12, w);
    mw_put_be32(g_lum_buf + 16, h);
    mw_put_be32(g_lum_buf + 20, format);
    mw_put_be32(g_lum_buf + 24, type);
    mw_put_be32(g_lum_buf + 28, alignment);
    mw_put_be32(g_lum_buf + 32, row_length);
    mw_put_be32(g_lum_buf + 36, skip_rows);
    mw_put_be32(g_lum_buf + 40, skip_pixels);
    mw_put_be32(g_lum_buf + 44, swap);
    mw_put_be32(g_lum_buf + 52, bytes);
    assert(mw_texmgr_image_raw(tm, g_lum_buf, 56U + bytes, NULL, 0U));
}

/* The source bytes are already at g_lum_buf + 60. */
static int lum_put_sub(mw_texture_manager *tm, uint32_t name, uint32_t x, uint32_t y,
                       uint32_t w, uint32_t h, uint32_t alignment, uint32_t row_length,
                       uint32_t skip_rows, uint32_t skip_pixels, uint32_t swap,
                       uint32_t bytes, mw_mip_update *update)
{
    memset(g_lum_buf, 0, 60U);
    mw_put_be32(g_lum_buf, name);
    mw_put_be32(g_lum_buf + 8, x);
    mw_put_be32(g_lum_buf + 12, y);
    mw_put_be32(g_lum_buf + 16, w);
    mw_put_be32(g_lum_buf + 20, h);
    mw_put_be32(g_lum_buf + 24, 0x1909U);
    mw_put_be32(g_lum_buf + 28, 0x1401U);
    mw_put_be32(g_lum_buf + 32, alignment);
    mw_put_be32(g_lum_buf + 36, row_length);
    mw_put_be32(g_lum_buf + 40, skip_rows);
    mw_put_be32(g_lum_buf + 44, skip_pixels);
    mw_put_be32(g_lum_buf + 48, swap);
    mw_put_be32(g_lum_buf + 56, bytes);
    return mw_texmgr_sub_raw(tm, g_lum_buf, 60U + bytes, NULL, 0U, update);
}

static void lum_expand_rgba(uint32_t texels)
{
    uint32_t i;

    for (i = 0U; i < texels; ++i) {
        g_lum_rgba[i * 4U] = g_lum_rgba[i * 4U + 1U] = g_lum_rgba[i * 4U + 2U] = g_lum[i];
        g_lum_rgba[i * 4U + 3U] = 255U;
    }
}

static void lum_check_level0(const mw_texture *t, uint32_t x, uint32_t y, uint32_t w,
                             uint32_t h, const uint8_t *texels)
{
    uint32_t i, j;

    for (j = 0U; j < h; ++j)
        for (i = 0U; i < w; ++i)
            assert(t->pixels[0][(y + j) * t->widths[0] + x + i] == lum_word(texels[j * w + i]));
}

static void test_luminance_ubyte_decode(void)
{
    static const uint32_t aligns[] = { 1U, 2U, 4U, 8U };
    mw_texture_manager tm;
    mw_texture *t;
    mw_mip_update update;
    uint32_t v, a, swap, bytes;

    /* every byte value, tight and padded, both swap settings */
    for (v = 0U; v < 256U; ++v)
        g_lum[v] = (uint8_t)v;
    for (swap = 0U; swap < 2U; ++swap) {
        mw_texmgr_init(&tm);
        bytes = lum_layout(g_lum_buf + 56, 16U, 16U, 1U, 0U, 0U, 0U, g_lum);
        lum_put_image(&tm, 1U, 16U, 16U, 0x1909U, 0x1401U, 1U, 0U, 0U, 0U, swap, bytes);
        t = mw_texmgr_find(&tm, 1U);
        assert(t && t->widths[0] == 16U && t->heights[0] == 16U && !t->internal_rgb[0]);
        lum_check_level0(t, 0U, 0U, 16U, 16U, g_lum);
        /* 256 x 1 under a padded, skipped layout: 0xa5 padding must never show */
        bytes = lum_layout(g_lum_buf + 56, 256U, 1U, 4U, 259U, 2U, 3U, g_lum);
        lum_put_image(&tm, 2U, 256U, 1U, 0x1909U, 0x1401U, 4U, 259U, 2U, 3U, swap, bytes);
        lum_check_level0(mw_texmgr_find(&tm, 2U), 0U, 0U, 256U, 1U, g_lum);
        mw_texmgr_destroy(&tm);
    }

    /* padded rows and unpack skips, image and odd sub-image */
    for (a = 0U; a < 4U; ++a) {
        uint32_t w = 5U, h = 3U, rl, sr, sp;

        for (rl = 0U; rl < 2U; ++rl)
            for (sr = 0U; sr < 3U; ++sr)
                for (sp = 0U; sp < 3U; ++sp) {
                    uint32_t row_length = rl ? w + sp + 2U : 0U;
                    uint32_t i;

                    if (rl == 0U && sp != 0U)
                        continue; /* skip pixels past a tight row would leave it */
                    random_bytes(g_lum, w * h);
                    mw_texmgr_init(&tm);
                    bytes = lum_layout(g_lum_buf + 56, w, h, aligns[a], row_length, sr, sp, g_lum);
                    lum_put_image(&tm, 1U, w, h, 0x1909U, 0x1401U, aligns[a], row_length,
                                  sr, sp, a & 1U, bytes);
                    lum_check_level0(mw_texmgr_find(&tm, 1U), 0U, 0U, w, h, g_lum);
                    /* odd rectangle inside a larger RGBA-filled texture */
                    random_bytes(g_lum_rgba, 9U * 7U * 4U);
                    put_image(&tm, 2U, 0U, 3U, 9U, 7U, 0x1908U, g_lum_rgba, 9U * 7U * 4U, NULL, 0U);
                    t = mw_texmgr_find(&tm, 2U);
                    snapshot(t);
                    bytes = lum_layout(g_lum_buf + 60, w, h, aligns[a], row_length, sr, sp, g_lum);
                    assert(lum_put_sub(&tm, 2U, 3U, 2U, w, h, aligns[a], row_length, sr, sp,
                                       a >> 1, bytes, &update));
                    lum_check_level0(t, 3U, 2U, w, h, g_lum);
                    for (i = 0U; i < 9U * 7U; ++i) {
                        uint32_t px = i % 9U, py = i / 9U;
                        if (px < 3U || px >= 3U + w || py < 2U || py >= 2U + h)
                            assert(t->pixels[0][i] == g_before[0][i]);
                    }
                    mw_texmgr_destroy(&tm);
                }
    }

    /* the generic path is unchanged for everything else, byte order included */
    mw_texmgr_init(&tm);
    g_lum_buf[56] = 0x12U; g_lum_buf[57] = 0x34U;
    lum_put_image(&tm, 1U, 1U, 1U, 0x1909U, 0x1403U, 1U, 0U, 0U, 0U, 0U, 2U);
    assert(mw_texmgr_find(&tm, 1U)->pixels[0][0] == lum_word(0x12U));
    lum_put_image(&tm, 1U, 1U, 1U, 0x1909U, 0x1403U, 1U, 0U, 0U, 0U, 1U, 2U);
    assert(mw_texmgr_find(&tm, 1U)->pixels[0][0] == lum_word(0x34U));
    g_lum_buf[56] = 0x40U; g_lum_buf[57] = 0x99U;
    lum_put_image(&tm, 1U, 1U, 1U, 0x190aU, 0x1401U, 1U, 0U, 0U, 0U, 0U, 2U);
    assert(mw_texmgr_find(&tm, 1U)->pixels[0][0] == 0x40404099U);
    lum_put_image(&tm, 1U, 1U, 1U, 0x1906U, 0x1401U, 1U, 0U, 0U, 0U, 0U, 1U);
    assert(mw_texmgr_find(&tm, 1U)->pixels[0][0] == 0xffffff40U);
    lum_put_image(&tm, 1U, 1U, 1U, 0x8049U, 0x1401U, 1U, 0U, 0U, 0U, 0U, 1U);
    assert(mw_texmgr_find(&tm, 1U)->pixels[0][0] == 0x40404040U);
    lum_put_image(&tm, 1U, 1U, 1U, 0x1909U, 0x1400U, 1U, 0U, 0U, 0U, 0U, 1U);
    assert(mw_texmgr_find(&tm, 1U)->pixels[0][0] == lum_word((uint8_t)((0x40U * 255U) / 127U)));
    mw_texmgr_destroy(&tm);
    printf("PASS: test_luminance_ubyte_decode\n");
}

static void lum_both(mw_texture_manager *tm, mw_texture *a, mw_texture *b, uint32_t x,
                     uint32_t y, uint32_t w, uint32_t h, uint32_t alignment,
                     uint32_t row_length, uint32_t skip_rows, uint32_t skip_pixels,
                     uint32_t swap)
{
    mw_mip_update ua, ub;
    uint32_t bytes, lvl;

    random_bytes(g_lum, w * h);
    lum_expand_rgba(w * h);
    bytes = lum_layout(g_lum_buf + 60, w, h, alignment, row_length, skip_rows, skip_pixels,
                       g_lum);
    snapshot(a);
    assert(lum_put_sub(tm, 1U, x, y, w, h, alignment, row_length, skip_rows, skip_pixels,
                       swap, bytes, &ua));
    lum_check_level0(a, x, y, w, h, g_lum);
    check_update(a, &ua, x, y, w, h);
    /* twin: the same texels through the generic RGBA decoder */
    assert(put_sub(tm, 2U, 0U, x, y, w, h, 0x1908U, g_lum_rgba, w * h * 4U, NULL, 0U, &ub));
    assert(ua.mode == ub.mode && ua.levels == ub.levels);
    if (ua.mode == MW_MIP_UPLOAD_RECT)
        for (lvl = 1U; lvl <= ua.levels; ++lvl)
            assert(memcmp(&ua.rect[lvl], &ub.rect[lvl], sizeof(ua.rect[lvl])) == 0);
    assert(a->stale == b->stale);
    assert_same_chain(a, b);
}

/* A 128-wide lightmap page: dirty rows and odd rectangles, chain kept incremental. */
static void test_luminance_ubyte_incremental(void)
{
    static const uint32_t aligns[] = { 1U, 2U, 4U, 8U };
    mw_texture_manager tm;
    mw_texture *a, *b;
    uint32_t op, bytes;

    mw_texmgr_init(&tm);
    random_bytes(g_lum, LUM_MAX_W * LUM_MAX_H);
    lum_expand_rgba(LUM_MAX_W * LUM_MAX_H);
    assert(mw_texmgr_param(&tm, 1U, 0x8191U, 1U, 0.0f));
    bytes = lum_layout(g_lum_buf + 56, LUM_MAX_W, LUM_MAX_H, 4U, 0U, 0U, 0U, g_lum);
    lum_put_image(&tm, 1U, LUM_MAX_W, LUM_MAX_H, 0x1909U, 0x1401U, 4U, 0U, 0U, 0U, 0U, bytes);
    assert(mw_texmgr_param(&tm, 2U, 0x8191U, 1U, 0.0f));
    memcpy(g_lum_buf + 56, g_lum_rgba, sizeof(g_lum_rgba));
    lum_put_image(&tm, 2U, LUM_MAX_W, LUM_MAX_H, 0x1908U, 0x1401U, 1U, 0U, 0U, 0U, 0U,
                  sizeof(g_lum_rgba));
    a = mw_texmgr_find(&tm, 1U);
    b = mw_texmgr_find(&tm, 2U);
    assert(a && b && !a->stale && !b->stale);
    assert_same_chain(a, b);
    for (op = 0U; op < 200U; ++op) {
        uint32_t x, y, w, h;
        uint32_t al = aligns[rnd() % 4U];
        uint32_t sr = rnd() % 3U, sp = rnd() % 4U;
        uint32_t rl = (rnd() & 1U) ? 0U : LUM_MAX_W + sp + rnd() % 5U;

        switch (rnd() % 3U) {
        case 0: /* dirty rows, full width */
            x = 0U; w = LUM_MAX_W; y = rnd() % LUM_MAX_H; h = 1U + rnd() % (LUM_MAX_H - y);
            if (h > 8U)
                h = 1U + (h % 8U);
            break;
        case 1: /* odd rectangle */
            x = 1U + 2U * (rnd() % 60U); y = 1U + 2U * (rnd() % 60U);
            w = 1U + 2U * (rnd() % ((LUM_MAX_W - x) / 2U));
            h = 1U + 2U * (rnd() % ((LUM_MAX_H - y) / 2U));
            break;
        default:
            x = rnd() % LUM_MAX_W; y = rnd() % LUM_MAX_H;
            w = 1U + rnd() % (LUM_MAX_W - x); h = 1U + rnd() % (LUM_MAX_H - y);
            break;
        }
        if (rl && rl < sp + w)
            rl = sp + w;
        lum_both(&tm, a, b, x, y, w, h, al, rl, sr, sp, rnd() & 1U);
    }
    mw_texmgr_destroy(&tm);
    printf("PASS: test_luminance_ubyte_incremental\n");
}

/* The chain GL_GENERATE_MIPMAP builds from a base image held as level 0 of a
 * fresh name. */
static const mw_texture *reference_chain(mw_texture_manager *tm, uint32_t name, uint32_t w,
                                         uint32_t h, const uint8_t *data)
{
    assert(mw_texmgr_param(tm, name, 0x8191U, 1U, 0.0f));
    put_image(tm, name, 0U, 4U, w, h, 0x1908U, data, w * h * 4U, NULL, 0U);
    return mw_texmgr_find(tm, name);
}

/* Levels first.. of t are the levels 0.. of the reference chain. */
static void same_levels(const mw_texture *t, uint32_t first, const mw_texture *ref)
{
    uint32_t l;

    for (l = 0U; first + l < MW_MAX_MIP_LEVELS; ++l) {
        uint32_t at = first + l;

        assert((t->pixels[at] != NULL) == (ref->pixels[l] != NULL));
        if (!ref->pixels[l])
            continue;
        assert(t->widths[at] == ref->widths[l] && t->heights[at] == ref->heights[l]);
        assert(memcmp(t->pixels[at], ref->pixels[l],
                      (size_t)ref->widths[l] * ref->heights[l] * 4U) == 0);
        assert(t->internal_rgb[at] == ref->internal_rgb[l] &&
               t->klass[at] == ref->klass[l] &&
               t->internal_format[at] == ref->internal_format[l]);
    }
}

/* GL_GENERATE_MIPMAP builds levels base + 1 up to the smaller of the maximum
 * level and the 1x1 level from the configured base level. */
static void test_generate_mipmap_base_level(void)
{
    mw_texture_manager tm;
    uint8_t l0[16U * 16U * 4U], l1[8U * 8U * 4U], l2[4U * 4U * 4U], sub[16U], small[4U * 4U];
    mw_mip_update up;
    mw_texture *t;
    const mw_texture *ref;
    uint32_t x, y;

    mw_texmgr_init(&tm);
    random_bytes(l0, sizeof(l0));
    random_bytes(l1, sizeof(l1));
    random_bytes(l2, sizeof(l2));
    put_image(&tm, 1U, 0U, 4U, 16U, 16U, 0x1908U, l0, sizeof(l0), NULL, 0U);
    put_image(&tm, 1U, 1U, 4U, 8U, 8U, 0x1908U, l1, sizeof(l1), NULL, 0U);
    put_image(&tm, 1U, 2U, 4U, 4U, 4U, 0x1908U, l2, sizeof(l2), NULL, 0U);
    t = mw_texmgr_find(&tm, 1U);
    assert(t != NULL);

    /* Base level 2: the chain is levels 3 and 4, from level 2. */
    assert(mw_texmgr_param(&tm, 1U, 0x813cU, 2U, 0.0f));
    assert(t->pixels[3] == NULL);
    assert(mw_texmgr_param(&tm, 1U, 0x8191U, 1U, 0.0f));
    assert(mw_texmgr_base_level(t) == 2U && mw_texmgr_generates(t, 2U) &&
           !mw_texmgr_generates(t, 0U));
    ref = reference_chain(&tm, 2U, 4U, 4U, l2);
    t = mw_texmgr_find(&tm, 1U);
    same_levels(t, 2U, ref);
    assert(t->pixels[3] != NULL && t->pixels[4] != NULL && t->pixels[5] == NULL);
    assert(pixels_are_rgba(t->pixels[0], l0, 256U) && pixels_are_rgba(t->pixels[1], l1, 64U));

    /* The maximum level cuts the chain; raising it brings the levels back. */
    assert(mw_texmgr_param(&tm, 1U, 0x813dU, 3U, 0.0f));
    assert(t->pixels[3] != NULL && t->pixels[4] == NULL);
    assert(mw_texmgr_param(&tm, 1U, 0x813dU, 1U, 0.0f)); /* below the base: just the base */
    assert(t->pixels[2] != NULL && t->pixels[3] == NULL);
    assert(mw_texmgr_param(&tm, 1U, 0x813dU, 1000U, 0.0f));
    same_levels(t, 2U, ref);

    /* A new base level restarts the chain from that level. */
    assert(mw_texmgr_param(&tm, 1U, 0x813cU, 1U, 0.0f));
    ref = reference_chain(&tm, 3U, 8U, 8U, l1);
    t = mw_texmgr_find(&tm, 1U);
    same_levels(t, 1U, ref);
    assert(pixels_are_rgba(t->pixels[0], l0, 256U));
    assert(!pixels_are_rgba(t->pixels[2], l2, 16U));
    /* A base level that is not defined leaves the levels alone. */
    assert(mw_texmgr_param(&tm, 1U, 0x813cU, 9U, 0.0f));
    assert(t->pixels[2] != NULL && t->pixels[4] != NULL);
    assert(mw_texmgr_param(&tm, 1U, 0x813cU, 1U, 0.0f));
    assert(!t->stale);

    /* A rectangle of the base level refreshes only what depends on it. */
    random_bytes(sub, sizeof(sub));
    assert(put_sub(&tm, 1U, 1U, 0U, 0U, 2U, 2U, 0x1908U, sub, sizeof(sub), NULL, 0U, &up));
    assert(up.mode == MW_MIP_UPLOAD_RECT && up.first == 2U && up.levels == 4U);
    assert(up.rect[2].x == 0U && up.rect[2].y == 0U && up.rect[2].width == 1U &&
           up.rect[2].height == 1U);
    for (y = 0U; y < 2U; ++y)
        for (x = 0U; x < 2U; ++x)
            memcpy(l1 + ((size_t)y * 8U + x) * 4U, sub + ((size_t)y * 2U + x) * 4U, 4U);
    ref = reference_chain(&tm, 4U, 8U, 8U, l1);
    t = mw_texmgr_find(&tm, 1U);
    same_levels(t, 1U, ref);

    /* A write to another level is explicit data: no regeneration. */
    t = mw_texmgr_find(&tm, 1U);
    random_bytes(sub, sizeof(sub));
    memcpy(g_before[2], t->pixels[2], 16U * 4U);
    assert(put_sub(&tm, 1U, 0U, 0U, 0U, 2U, 2U, 0x1908U, sub, sizeof(sub), NULL, 0U, &up));
    assert(up.mode == MW_MIP_UPLOAD_ALL && t->stale);
    assert(memcmp(g_before[2], t->pixels[2], 16U * 4U) == 0);

    /* A smaller base image replaces the chain above it. */
    random_bytes(small, sizeof(small));
    put_image(&tm, 1U, 1U, 4U, 2U, 2U, 0x1908U, small, sizeof(small), NULL, 0U);
    ref = reference_chain(&tm, 5U, 2U, 2U, small);
    t = mw_texmgr_find(&tm, 1U);
    same_levels(t, 1U, ref);
    assert(t->pixels[3] == NULL && !t->stale);
    mw_texmgr_destroy(&tm);
    printf("PASS: test_generate_mipmap_base_level\n");
}

/* The RGBA8888 store holds a texel the way its internal format keeps it, not
 * the way the external data arrived: INTENSITY reads (I, I, I, I) and
 * LUMINANCE reads alpha 1 whatever the external format is. The classic CPU
 * path samples that store as it is. */
static void test_internal_format_class_store(void)
{
    static const uint8_t rgba_texel[4] = { 0x10, 0x20, 0x30, 0x40 };
    static const uint8_t lum_texel[1] = { 0x1f };
    static const uint8_t la_texel[2] = { 0x40, 0x99 };
    static const uint8_t alpha_texel[1] = { 0x40 };
    static const uint32_t internals[] = { 1U, 2U, 0x1909U, 0x190aU, 0x8049U, 0x804bU };
    mw_texture_manager tm;
    mw_texture *t;
    mw_mip_update update;
    uint32_t klass, i;
    uint8_t sub[4];

    mw_texmgr_init(&tm);
    /* INTENSITY from a GL_LUMINANCE source and from RGBA. */
    put_image(&tm, 1U, 0U, 0x8049U, 1U, 1U, 0x1909U, lum_texel, 1U, NULL, 0U);
    assert(mw_texmgr_find(&tm, 1U)->pixels[0][0] == 0x1f1f1f1fU);
    put_image(&tm, 1U, 0U, 0x804bU, 1U, 1U, 0x1908U, rgba_texel, 4U, NULL, 0U);
    assert(mw_texmgr_find(&tm, 1U)->pixels[0][0] == 0x10101010U);
    /* LUMINANCE keeps red, drops green and blue and alpha, and reads alpha 1. */
    put_image(&tm, 2U, 0U, 0x1909U, 1U, 1U, 0x1908U, rgba_texel, 4U, NULL, 0U);
    assert(mw_texmgr_find(&tm, 2U)->pixels[0][0] == 0x101010ffU);
    put_image(&tm, 2U, 0U, 0x1909U, 1U, 1U, 0x190aU, la_texel, 2U, NULL, 0U);
    assert(mw_texmgr_find(&tm, 2U)->pixels[0][0] == 0x404040ffU);
    /* LUMINANCE_ALPHA keeps red and alpha. */
    put_image(&tm, 3U, 0U, 0x190aU, 1U, 1U, 0x1908U, rgba_texel, 4U, NULL, 0U);
    assert(mw_texmgr_find(&tm, 3U)->pixels[0][0] == 0x10101040U);
    put_image(&tm, 3U, 0U, 0x190aU, 1U, 1U, 0x190aU, la_texel, 2U, NULL, 0U);
    assert(mw_texmgr_find(&tm, 3U)->pixels[0][0] == 0x40404099U);
    /* The other classes keep what the external format gives. */
    put_image(&tm, 4U, 0U, 0x1906U, 1U, 1U, 0x1906U, alpha_texel, 1U, NULL, 0U);
    assert(mw_texmgr_find(&tm, 4U)->pixels[0][0] == 0xffffff40U);
    put_image(&tm, 5U, 0U, 4U, 1U, 1U, 0x1909U, lum_texel, 1U, NULL, 0U);
    assert(mw_texmgr_find(&tm, 5U)->pixels[0][0] == 0x1f1f1fffU);
    put_image(&tm, 6U, 0U, 3U, 1U, 1U, 0x1908U, rgba_texel, 4U, NULL, 0U);
    assert(mw_texmgr_find(&tm, 6U)->pixels[0][0] == 0x10203040U);

    /* A sub-image takes the class of the level it lands in. */
    put_image(&tm, 7U, 0U, 0x8049U, 2U, 1U, 0x1909U, (const uint8_t[]){ 1, 2 }, 2U, NULL, 0U);
    sub[0] = 0x77U;
    assert(put_sub(&tm, 7U, 0U, 1U, 0U, 1U, 1U, 0x1909U, sub, 1U, NULL, 0U, &update));
    t = mw_texmgr_find(&tm, 7U);
    assert(t->pixels[0][0] == 0x01010101U && t->pixels[0][1] == 0x77777777U);
    sub[0] = 0x10U; sub[1] = 0x20U; sub[2] = 0x30U; sub[3] = 0x40U;
    assert(put_sub(&tm, 7U, 0U, 0U, 0U, 1U, 1U, 0x1908U, sub, 4U, NULL, 0U, &update));
    assert(t->pixels[0][0] == 0x10101010U);
    put_image(&tm, 8U, 0U, 0x1909U, 2U, 1U, 0x1909U, (const uint8_t[]){ 1, 2 }, 2U, NULL, 0U);
    assert(put_sub(&tm, 8U, 0U, 0U, 0U, 1U, 1U, 0x1908U, sub, 4U, NULL, 0U, &update));
    assert(mw_texmgr_find(&tm, 8U)->pixels[0][0] == 0x101010ffU);
    mw_texmgr_destroy(&tm);

    /* The class conversion is idempotent for every class and internal format, which is
     * what the rasterizer's extended path (ext_apply_class) relies on. */
    for (i = 0U; i < sizeof(internals) / sizeof(internals[0]); ++i) {
        uint32_t texel;

        klass = mw_texmgr_internal_class(internals[i]);
        for (texel = 0U; texel < 0x40000000U; texel += 0x01234567U) {
            uint32_t once = mw_texmgr_apply_class(texel, (uint8_t)klass);

            assert(mw_texmgr_apply_class(once, (uint8_t)klass) == once);
        }
    }
    printf("PASS: test_internal_format_class_store\n");
}

/* Every generated level is the 2 x 2 average, rounded to nearest, of the level
 * above, an edge row or column repeating.  Checked against arithmetic of its
 * own, so a vectorised filter is held to the same values. */
static void assert_box_chain(const mw_texture *t)
{
    uint32_t level;

    for (level = 1U; level < MW_MAX_MIP_LEVELS && t->pixels[level]; ++level) {
        uint32_t pw = t->widths[level - 1U], ph = t->heights[level - 1U];
        uint32_t w = t->widths[level], h = t->heights[level];
        uint32_t x, y, shift;

        assert(w == (pw > 1U ? pw / 2U : 1U) && h == (ph > 1U ? ph / 2U : 1U));
        for (y = 0U; y < h; ++y)
            for (x = 0U; x < w; ++x) {
                uint32_t x1 = 2U * x + 1U < pw ? 2U * x + 1U : 2U * x;
                uint32_t y1 = 2U * y + 1U < ph ? 2U * y + 1U : 2U * y;
                const uint32_t *src = t->pixels[level - 1U];
                uint32_t want = 0U;

                for (shift = 0U; shift < 32U; shift += 8U) {
                    uint32_t sum = ((src[2U * y * pw + 2U * x] >> shift) & 255U) +
                                   ((src[2U * y * pw + x1] >> shift) & 255U) +
                                   ((src[y1 * pw + 2U * x] >> shift) & 255U) +
                                   ((src[y1 * pw + x1] >> shift) & 255U);

                    want |= ((sum + 2U) / 4U) << shift;
                }
                assert(t->pixels[level][y * w + x] == want);
            }
    }
    assert(t->widths[level - 1U] == 1U && t->heights[level - 1U] == 1U);
}

static void test_mipmap_box_filter(void)
{
    static const uint32_t sizes[][2] = {
        { 64, 32 }, { 40, 24 }, { 33, 9 }, { 17, 17 }, { 1, 64 },
        { 64, 1 }, { 48, 2 }, { 2, 48 }, { 19, 1 },
    };
    mw_texture_manager tm;
    unsigned i, round;

    mw_texmgr_init(&tm);
    for (i = 0U; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        uint32_t name = 100U + i, w = sizes[i][0], h = sizes[i][1];
        mw_texture *t;

        random_bytes(g_data, w * h * 4U);
        assert(mw_texmgr_param(&tm, name, 0x8191U, 1U, 0.0f));
        put_image(&tm, name, 0U, 0x1908U, w, h, 0x1908U, g_data, w * h * 4U, NULL, 0U);
        t = mw_texmgr_find(&tm, name);
        assert_box_chain(t);
        /* A rectangle refreshes just the texels that depend on it. */
        for (round = 0U; round < 20U; ++round) {
            uint32_t x = rnd() % w, y = rnd() % h;
            uint32_t sw = 1U + rnd() % (w - x), sh = 1U + rnd() % (h - y);
            mw_mip_update update;

            random_bytes(g_data, sw * sh * 4U);
            assert(put_sub(&tm, name, 0U, x, y, sw, sh, 0x1908U, g_data, sw * sh * 4U,
                           NULL, 0U, &update));
            assert_box_chain(t);
        }
    }
    mw_texmgr_destroy(&tm);
    printf("PASS: test_mipmap_box_filter\n");
}

int main(void)
{
    test_mipmap_box_filter();
    test_texture_image_raw_rgba8();
    test_luminance_ubyte_decode();
    test_internal_format_class_store();
    test_luminance_ubyte_incremental();
    test_texture_image_raw_rgb565();
    test_rgb565_byte_orders();
    test_texture_generate_mipmap();
    test_texture_sub_raw();
    test_texture_indexed_palette();
    test_indexed_subupdate_after_mipmap_regeneration();
    test_incremental_sub_raw_matches_full();
    test_incremental_sub_raw_fallbacks();
    test_incremental_sub_raw_indexed();
    test_generate_mipmap_base_level();
    printf("All texture tests PASSED!\n");
    return 0;
}
