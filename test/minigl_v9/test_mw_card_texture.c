/*
 * MW_TEXTURE_SPAN: a texture sub-image read from card memory gives what the
 * same RGB565 pixels give when they are sent over the wire.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "minigl_raster.h"
#include "minigl_platform.h"
#include "mw_ctx.h"
#include "mw_host.h"
#include "mw_service.h"
#include "mw_types.h"

#define SCREEN 32U
#define TEX 5U
#define GL_RGB_ 0x1907U
#define GL_RGBA_ 0x1908U
#define GL_565 0x8363U
#define INVALID_OPERATION 0x0502U

/* Board offset 0 of the card is g_card[0]; spans start at CARD_OFFSET. */
#define CARD_OFFSET 0x20000U
#define CARD_BYTES 0x80000U
/* The service's ARM address of a board offset. */
#define ARM_OF(offset) ((offset) + 0x001f0000U)

extern int minigl_raster_test_level_size(uint32_t id, uint16_t level, uint16_t *width,
                                         uint16_t *height);
extern int minigl_raster_test_level_pixel(uint32_t id, uint16_t level, uint16_t x, uint16_t y,
                                          uint32_t *pixel);

static uint8_t g_card[CARD_BYTES];
static uint8_t g_window[MW_WINDOW_SIZE_Z3];

typedef struct {
    uint8_t b[256U * 1024U];
    uint32_t len;
    uint32_t count;
} pk;

static pk g_pk;

static void pk_init(pk *p)
{
    memset(p->b, 0, 16);
    mw_put_be32(p->b, MW_MAGIC);
    mw_put_be32(p->b + 4, MW_VERSION);
    p->len = 16;
    p->count = 0;
}

static uint8_t *pk_begin(pk *p, uint32_t op, uint32_t payload)
{
    uint8_t *q = p->b + p->len;

    assert(p->len + 8 + payload <= sizeof(p->b));
    memset(q, 0, 8 + payload);
    mw_put_be32(q, op);
    mw_put_be32(q + 4, payload);
    p->len += 8 + payload;
    p->count++;
    return q + 8;
}

static uint32_t pk_end(pk *p)
{
    mw_put_be32(p->b + 8, p->len);
    mw_put_be32(p->b + 12, p->count);
    return p->len;
}

static void pk_words(pk *p, uint32_t op, const uint32_t *words, uint32_t count)
{
    uint8_t *q = pk_begin(p, op, 4U * count);

    for (uint32_t i = 0; i < count; ++i)
        mw_put_be32(q + 4U * i, words[i]);
}

static void pk_state(pk *p, uint32_t key, uint32_t n, const uint32_t *w)
{
    uint8_t *q = pk_begin(p, MW_STATE, 8 + 4 * n);

    mw_put_be32(q, key);
    mw_put_be32(q + 4, n);
    for (uint32_t i = 0; i < n; ++i)
        mw_put_be32(q + 8 + 4 * i, w[i]);
}

static void submit(mw_ctx *c, pk *p)
{
    assert(mw_host_submit(c, p->b, pk_end(p)) == MW_STATUS_OK);
}

/* A source pixel that walks through many values of all three fields. */
static uint16_t pattern(uint32_t seed, uint32_t x, uint32_t y)
{
    return (uint16_t)((x + 1U) * 0x9e37U ^ (y + seed) * 0x6d2bU ^ (seed << 7));
}

/* What the card stores for a pixel: field * 255 / max, rounded down. */
static uint32_t expand565(uint16_t v)
{
    return (((v >> 11) * 255U / 31U) << 24) | ((((v >> 5) & 63U) * 255U / 63U) << 16) |
           (((v & 31U) * 255U / 31U) << 8) | 255U;
}

static void put_pixel(uint8_t *at, uint16_t v)
{
    at[0] = (uint8_t)(v >> 8);
    at[1] = (uint8_t)v;
}

struct rect {
    uint32_t x, y, width, height;
    uint32_t src_x, src_y, pad; /* pitch = 2 * (src_x + width) + pad */
};

static uint32_t rect_pitch(const struct rect *r)
{
    return 2U * (r->src_x + r->width) + r->pad;
}

static uint32_t rect_span_bytes(const struct rect *r)
{
    return (r->src_y + r->height - 1U) * rect_pitch(r) + 2U * (r->src_x + r->width);
}

/* The source span of a rectangle: everything outside it is 0xa5. */
static void fill_span(uint8_t *span, const struct rect *r, uint32_t seed)
{
    uint32_t pitch = rect_pitch(r);

    memset(span, 0xa5, rect_span_bytes(r));
    for (uint32_t y = 0; y < r->height; ++y)
        for (uint32_t x = 0; x < r->width; ++x)
            put_pixel(span + (size_t)(r->src_y + y) * pitch + (size_t)(r->src_x + x) * 2U,
                      pattern(seed, x, y));
}

static void span_request(uint8_t request[44], uint32_t name, const struct rect *r)
{
    MWTextureSpanRequest *q = (MWTextureSpanRequest *)request;

    mw_put_be32(q->id, MW_TEXTURE_SPAN);
    mw_put_be32(q->format, 10U);
    mw_put_be32(q->pitch, rect_pitch(r));
    mw_put_be32(q->src_x, r->src_x);
    mw_put_be32(q->src_y, r->src_y);
    mw_put_be32(q->name, name);
    mw_put_be32(q->level, 0U);
    mw_put_be32(q->xoffset, r->x);
    mw_put_be32(q->yoffset, r->y);
    mw_put_be32(q->width, r->width);
    mw_put_be32(q->height, r->height);
}

static uint32_t span_call(mw_ctx *c, uint8_t request[44], uint32_t bytes, uint8_t *span,
                          uint32_t span_bytes)
{
    return mw_host_texture_span(c, request, bytes, span, span_bytes);
}

static void span_update(mw_ctx *c, uint32_t name, const struct rect *r, uint32_t seed)
{
    uint8_t request[44];

    fill_span(g_card, r, seed);
    span_request(request, name, r);
    assert(span_call(c, request, sizeof(request), g_card, rect_span_bytes(r)) == MW_STATUS_OK);
}

/* The same rectangle as glTexSubImage2D with tightly packed wire pixels. */
static void pk_sub565(pk *p, uint32_t name, const struct rect *r, uint32_t seed)
{
    uint32_t bytes = r->width * r->height * 2U;
    uint8_t *q = pk_begin(p, MW_TEXTURE_SUB_RAW, 60U + ((bytes + 3U) & ~3U));

    mw_put_be32(q, name);
    mw_put_be32(q + 8, r->x);
    mw_put_be32(q + 12, r->y);
    mw_put_be32(q + 16, r->width);
    mw_put_be32(q + 20, r->height);
    mw_put_be32(q + 24, GL_RGB_);
    mw_put_be32(q + 28, GL_565);
    mw_put_be32(q + 32, 1U);
    mw_put_be32(q + 56, bytes);
    for (uint32_t y = 0; y < r->height; ++y)
        for (uint32_t x = 0; x < r->width; ++x)
            put_pixel(q + 60U + (size_t)(y * r->width + x) * 2U, pattern(seed, x, y));
}

static void pk_image565(pk *p, uint32_t name, uint32_t internal, uint32_t w, uint32_t h,
                        uint32_t seed)
{
    uint32_t bytes = w * h * 2U;
    uint8_t *q = pk_begin(p, MW_TEXTURE_IMAGE_RAW, 56U + ((bytes + 3U) & ~3U));

    mw_put_be32(q, name);
    mw_put_be32(q + 8, internal);
    mw_put_be32(q + 12, w);
    mw_put_be32(q + 16, h);
    mw_put_be32(q + 20, GL_RGB_);
    mw_put_be32(q + 24, GL_565);
    mw_put_be32(q + 28, 1U);
    mw_put_be32(q + 52, bytes);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            put_pixel(q + 56U + (size_t)(y * w + x) * 2U, pattern(seed, x, y));
}

static void define_texture(mw_ctx *c, uint32_t name, uint32_t internal, uint32_t w, uint32_t h,
                           int mipmap, int units)
{
    pk_init(&g_pk);
    if (mipmap)
        pk_words(&g_pk, MW_TEXTURE_PARAM, (uint32_t[]){name, 0x8191U, 1U}, 3);
    pk_words(&g_pk, MW_TEXTURE_PARAM,
             (uint32_t[]){name, 0x2801U, mipmap ? 0x2700U : 0x2600U}, 3);
    pk_words(&g_pk, MW_TEXTURE_PARAM, (uint32_t[]){name, 0x2800U, 0x2600U}, 3);
    pk_image565(&g_pk, name, internal, w, h, 1U);
    for (int unit = 0; unit < units; ++unit)
        pk_state(&g_pk, MW_TEXTURE_STAGE, 4,
                 (uint32_t[]){(uint32_t)unit, name, 1U, MW_GL_MODULATE});
    submit(c, &g_pk);
}

/* A grey-tinted textured quad over the whole window, both units' coordinates
 * running from 0 to 1, then the presented frame. */
static void render(mw_ctx *c, uint8_t frame[SCREEN * SCREEN * 4U])
{
    static const int corner[6] = { 0, 1, 2, 0, 2, 3 };
    static const float xy[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
    uint8_t *q;

    pk_init(&g_pk);
    q = pk_begin(&g_pk, MW_DRAW_OBJECT, 8 + 6 * MW_OBJECT_BYTES);
    mw_put_be32(q, 4);
    mw_put_be32(q + 4, 6);
    q += 8;
    for (int v = 0; v < 6; ++v, q += MW_OBJECT_BYTES) {
        float x = xy[corner[v]][0], y = xy[corner[v]][1];
        float s = (x + 1.0f) * 0.5f, t = (y + 1.0f) * 0.5f;

        mw_put_bef(q, x);
        mw_put_bef(q + 4, y);
        mw_put_bef(q + 12, 1.0f);
        for (int k = 0; k < 4; ++k)
            mw_put_bef(q + 16 + 4 * k, k == 3 ? 1.0f : 0.9f);
        mw_put_bef(q + 32, s);
        mw_put_bef(q + 36, t);
        mw_put_bef(q + 44, 1.0f);
        mw_put_bef(q + 48, s);
        mw_put_bef(q + 52, t);
        mw_put_bef(q + 60, 1.0f);
        mw_put_bef(q + 72, 1.0f);
    }
    pk_begin(&g_pk, MW_PRESENT, 0);
    submit(c, &g_pk);
    assert(mw_host_readback_rgba8(c, frame, SCREEN * SCREEN * 4U) == MW_STATUS_OK);
}

/* Every texel of every level of the texture manager's master and of the CPU
 * rasterizer's copy.  `c` must be the context last worked on. */
struct snapshot {
    uint32_t words;
    uint32_t data[2U * 400U * 1024U];
};

static void snapshot_texture(mw_ctx *c, uint32_t name, struct snapshot *s)
{
    const mw_texture *t = mw_texmgr_find(&c->texmgr, name);

    s->words = 0U;
    assert(t != NULL);
    for (uint32_t level = 0U; level < MW_MAX_MIP_LEVELS; ++level) {
        uint16_t w = 0U, h = 0U;
        int uploaded = minigl_raster_test_level_size(name, (uint16_t)level, &w, &h);

        s->data[s->words++] = t->pixels[level] != NULL;
        s->data[s->words++] = (uint32_t)uploaded;
        if (t->pixels[level]) {
            uint32_t texels = mw_texmgr_level_texels(t, level);

            s->data[s->words++] = t->widths[level];
            s->data[s->words++] = t->heights[level];
            assert(s->words + texels < sizeof(s->data) / sizeof(s->data[0]));
            memcpy(s->data + s->words, t->pixels[level], (size_t)texels * 4U);
            s->words += texels;
        }
        if (uploaded) {
            s->data[s->words++] = w;
            s->data[s->words++] = h;
            assert(s->words + (uint32_t)w * h < sizeof(s->data) / sizeof(s->data[0]));
            for (uint16_t y = 0; y < h; ++y)
                for (uint16_t x = 0; x < w; ++x)
                    assert(minigl_raster_test_level_pixel(name, (uint16_t)level, x, y,
                                                          &s->data[s->words++]));
        }
    }
}

static void expect_same(const struct snapshot *a, const struct snapshot *b, const char *what)
{
    if (a->words == b->words && memcmp(a->data, b->data, (size_t)a->words * 4U) == 0)
        return;
    fprintf(stderr, "%s: texture copies differ (%u and %u words)\n", what, (unsigned)a->words,
            (unsigned)b->words);
    abort();
}

static struct snapshot g_wire, g_span;

static void assert_matches_wire(uint32_t internal, uint32_t tw, uint32_t th, int mipmap,
                                int units, const struct rect *r, const char *what)
{
    uint8_t frames[2][SCREEN * SCREEN * 4U];

    for (int span = 0; span < 2; ++span) {
        mw_ctx *c = mw_host_create(SCREEN, SCREEN);

        assert(c);
        define_texture(c, TEX, internal, tw, th, mipmap, units);
        if (span) {
            span_update(c, TEX, r, 2U);
        } else {
            pk_init(&g_pk);
            pk_sub565(&g_pk, TEX, r, 2U);
            submit(c, &g_pk);
        }
        assert(c->error == 0U);
        render(c, frames[span]);
        snapshot_texture(c, TEX, span ? &g_span : &g_wire);
        mw_host_destroy(c);
    }
    expect_same(&g_wire, &g_span, what);
    if (memcmp(frames[0], frames[1], sizeof(frames[0])) != 0) {
        fprintf(stderr, "%s: rendered frames differ\n", what);
        abort();
    }
}

static void test_matches_wire_sub_image(void)
{
    static const struct rect rects[] = {
        { 0, 0, 32, 16, 0, 0, 0 },  /* the whole level */
        { 0, 0, 32, 16, 3, 2, 10 }, /* from the middle of a wider picture */
        { 5, 3, 7, 5, 0, 0, 0 },
        { 1, 1, 17, 9, 1, 3, 1 }, /* odd pitch */
        { 31, 15, 1, 1, 9, 9, 6 },
        { 3, 0, 29, 16, 0, 1, 2 },
    };
    static const uint32_t formats[] = { GL_RGB_, GL_RGBA_, 0x1909U, 0x190aU, 0x1906U, 0x8049U };
    char what[96];

    for (unsigned i = 0; i < sizeof(rects) / sizeof(rects[0]); ++i)
        for (unsigned f = 0; f < sizeof(formats) / sizeof(formats[0]); ++f) {
            snprintf(what, sizeof(what), "rect %u format 0x%x", i, (unsigned)formats[f]);
            assert_matches_wire(formats[f], 32, 16, 0, 1, &rects[i], what);
        }
    for (unsigned i = 0; i < sizeof(rects) / sizeof(rects[0]); ++i) {
        snprintf(what, sizeof(what), "generated mipmaps, rect %u", i);
        assert_matches_wire(GL_RGB_, 32, 16, 1, 1, &rects[i], what);
        snprintf(what, sizeof(what), "two units, rect %u", i);
        assert_matches_wire(GL_RGB_, 32, 16, 0, 2, &rects[i], what);
    }
    {
        static const struct rect npot = { 2, 1, 9, 7, 5, 0, 0 };
        static const struct rect wide = { 200, 1, 301, 6, 0, 2, 4 };

        assert_matches_wire(GL_RGB_, 12, 10, 0, 1, &npot, "12x10 texture");
        assert_matches_wire(GL_RGB_, 512, 8, 0, 1, &wide, "512x8 texture");
    }
    printf("PASS: test_matches_wire_sub_image\n");
}

/* All 65536 pixel values, in one 256 x 256 update. */
static void test_every_pixel_value(void)
{
    static const struct rect full = { 0, 0, 256, 256, 0, 0, 0 };
    mw_ctx *c = mw_host_create(SCREEN, SCREEN);
    uint8_t request[44];
    const mw_texture *t;

    assert(c);
    define_texture(c, TEX, GL_RGB_, 256, 256, 0, 1);
    for (uint32_t i = 0; i < 65536U; ++i)
        put_pixel(g_card + 2U * i, (uint16_t)i);
    span_request(request, TEX, &full);
    assert(span_call(c, request, sizeof(request), g_card, 131072U) == MW_STATUS_OK);
    t = mw_texmgr_find(&c->texmgr, TEX);
    for (uint32_t i = 0; i < 65536U; ++i) {
        uint32_t raster = 0U;

        assert(t->pixels[0][i] == expand565((uint16_t)i));
        assert(minigl_raster_test_level_pixel(TEX, 0, (uint16_t)(i & 255U), (uint16_t)(i >> 8),
                                              &raster));
        assert(raster == expand565((uint16_t)i));
    }
    mw_host_destroy(c);
    printf("PASS: test_every_pixel_value\n");
}

/* A texture attached to the framebuffer: the update reaches what is rendered
 * into it, as the wire sub-image does. */
static void test_matches_wire_on_attached_texture(void)
{
    static const struct rect r = { 3, 2, 6, 7, 2, 1, 4 };
    uint8_t frames[2][SCREEN * SCREEN * 4U];

    for (int span = 0; span < 2; ++span) {
        mw_ctx *c = mw_host_create(SCREEN, SCREEN);

        assert(c);
        define_texture(c, TEX, GL_RGBA_, 16, 16, 0, 0);
        pk_init(&g_pk);
        pk_words(&g_pk, MW_FRAMEBUFFER, (uint32_t[]){1, TEX, 0, 0, 0, 16, 16}, 7);
        pk_state(&g_pk, MW_VIEWPORT, 4, (uint32_t[]){0, 0, 16, 16});
        {
            uint8_t *q = pk_begin(&g_pk, MW_CLEAR, 24);

            mw_put_be32(q, 1U);
            mw_put_bef(q + 4, 1.0f);
            mw_put_bef(q + 16, 1.0f);
        }
        submit(c, &g_pk);
        if (span) {
            span_update(c, TEX, &r, 2U);
        } else {
            pk_init(&g_pk);
            pk_sub565(&g_pk, TEX, &r, 2U);
            submit(c, &g_pk);
        }
        assert(c->error == 0U);
        pk_init(&g_pk);
        pk_words(&g_pk, MW_FRAMEBUFFER, (uint32_t[]){0, 0, 0, 0, 0, 0, 0}, 7);
        pk_state(&g_pk, MW_VIEWPORT, 4, (uint32_t[]){0, 0, SCREEN, SCREEN});
        pk_state(&g_pk, MW_TEXTURE_STAGE, 4, (uint32_t[]){0, TEX, 1U, MW_GL_MODULATE});
        submit(c, &g_pk);
        render(c, frames[span]);
        snapshot_texture(c, TEX, span ? &g_span : &g_wire);
        mw_host_destroy(c);
    }
    expect_same(&g_wire, &g_span, "attached texture");
    assert(memcmp(frames[0], frames[1], sizeof(frames[0])) == 0);
    printf("PASS: test_matches_wire_on_attached_texture\n");
}

static void expect_rejected(mw_ctx *c, uint8_t request[44], uint32_t bytes, uint8_t *span,
                            uint32_t span_bytes, uint32_t gl_error, const char *what)
{
    uint32_t status;

    c->error = 0U;
    status = span_call(c, request, bytes, span, span_bytes);
    snapshot_texture(c, TEX, &g_span);
    if (status != MW_STATUS_INVALID || c->error != gl_error) {
        fprintf(stderr, "%s: status %08x error %04x\n", what, (unsigned)status,
                (unsigned)c->error);
        abort();
    }
    expect_same(&g_wire, &g_span, what);
}

static void test_rejections_change_nothing(void)
{
    static const struct rect r = { 4, 2, 8, 4, 1, 1, 2 };
    mw_ctx *c = mw_host_create(SCREEN, SCREEN);
    uint8_t request[44];
    uint32_t span_bytes = rect_span_bytes(&r);
    MWTextureSpanRequest *q = (MWTextureSpanRequest *)request;

    assert(c);
    define_texture(c, TEX, GL_RGB_, 16, 8, 0, 1);
    pk_init(&g_pk);
    /* A name without an image, and a cube map. */
    pk_words(&g_pk, MW_TEXTURE_PARAM, (uint32_t[]){6, 0x2800U, 0x2600U}, 3);
    {
        uint8_t *face = pk_begin(&g_pk, MW_TEXTURE_CUBE_IMAGE_RAW, 60U + 16U * 16U * 2U);

        mw_put_be32(face, 7U);
        mw_put_be32(face + 12, GL_RGB_);
        mw_put_be32(face + 16, 16U);
        mw_put_be32(face + 20, 16U);
        mw_put_be32(face + 24, GL_RGB_);
        mw_put_be32(face + 28, GL_565);
        mw_put_be32(face + 32, 1U);
        mw_put_be32(face + 56, 16U * 16U * 2U);
    }
    submit(c, &g_pk);
    assert(c->error == 0U);
    snapshot_texture(c, TEX, &g_wire);
    fill_span(g_card, &r, 2U);

#define REJECT(field, value, gl_error)                                                   \
    do {                                                                                 \
        span_request(request, TEX, &r);                                                  \
        mw_put_be32(q->field, (value));                                                  \
        expect_rejected(c, request, sizeof(request), g_card, span_bytes, (gl_error),     \
                        #field " = " #value);                                            \
    } while (0)
    REJECT(format, 11U, 0U);
    REJECT(format, 5U, 0U);
    REJECT(level, 1U, 0U);
    REJECT(pitch, 2U * (1U + 8U) - 1U, 0U);
    REJECT(pitch, 0U, 0U);
    /* Source rectangle outside the span, including sizes that would wrap. */
    REJECT(src_y, 2U, 0U);
    REJECT(height, 5U, 0U);
    REJECT(pitch, 0x80000000U, 0U);
    REJECT(src_y, 0xffffffffU, 0U);
    REJECT(height, 0xffffffffU, 0U);
    REJECT(src_x, 0x80000000U, 0U);
    REJECT(width, 0xffffffffU, 0U);
    /* Destination outside the level. */
    REJECT(xoffset, 9U, INVALID_OPERATION);
    REJECT(yoffset, 5U, INVALID_OPERATION);
    REJECT(xoffset, 0xfffffffcU, INVALID_OPERATION);
    REJECT(yoffset, 0xffffffffU, INVALID_OPERATION);
    /* No such texture, no image, or a name that is not a 2D texture. */
    REJECT(name, 999U, INVALID_OPERATION);
    REJECT(name, 6U, INVALID_OPERATION);
    REJECT(name, 7U, INVALID_OPERATION);
#undef REJECT

    span_request(request, TEX, &r);
    expect_rejected(c, request, sizeof(request), g_card, span_bytes - 1U, 0U, "short span");
    expect_rejected(c, request, 40U, g_card, span_bytes, 0U, "truncated request");

    /* An empty rectangle is valid and changes nothing. */
    mw_put_be32(q->width, 0U);
    assert(span_call(c, request, sizeof(request), g_card, span_bytes) == MW_STATUS_OK);
    snapshot_texture(c, TEX, &g_span);
    assert(c->error == 0U);
    expect_same(&g_wire, &g_span, "empty rectangle");

    /* A deleted name is unknown; defined again it takes the update. */
    pk_init(&g_pk);
    pk_words(&g_pk, MW_TEXTURE_DELETE, (uint32_t[]){TEX}, 1);
    submit(c, &g_pk);
    span_request(request, TEX, &r);
    assert(span_call(c, request, sizeof(request), g_card, span_bytes) == MW_STATUS_INVALID);
    assert(c->error == INVALID_OPERATION);
    c->error = 0U;
    define_texture(c, TEX, GL_RGB_, 16, 8, 0, 1);
    assert(span_call(c, request, sizeof(request), g_card, span_bytes) == MW_STATUS_OK);
    assert(c->error == 0U);
    assert(mw_texmgr_find(&c->texmgr, TEX)->pixels[0][2U * 16U + 4U] ==
           expand565(pattern(2U, 0U, 0U)));
    mw_host_destroy(c);
    printf("PASS: test_rejections_change_nothing\n");
}

/* The cache lines the card drops before reading: the rows of the rectangle and
 * nothing between or around them. */
static struct {
    uintptr_t address;
    size_t bytes;
} g_refreshed[32];
static unsigned g_refresh_count;

/* What the service claims while an op reads its source. */
static volatile ZZ9KMiniGLControlBlockV9 *g_claim_ctrl;
static uint32_t g_claim, g_claim_check;

static int record_claim(uintptr_t address, size_t bytes)
{
    (void)address;
    (void)bytes;
    g_claim = mw_wire_ld32(&g_claim_ctrl->op_claim);
    g_claim_check = mw_wire_ld32(&g_claim_ctrl->op_claim_check);
    return 1;
}

static int record_refresh(uintptr_t address, size_t bytes)
{
    assert(g_refresh_count < sizeof(g_refreshed) / sizeof(g_refreshed[0]));
    g_refreshed[g_refresh_count].address = address;
    g_refreshed[g_refresh_count].bytes = bytes;
    ++g_refresh_count;
    return 1;
}

/* A source the platform cannot make fresh: P96 VRAM under a BOOT without the
 * flush service. */
static int refuse_refresh(uintptr_t address, size_t bytes)
{
    (void)address;
    (void)bytes;
    return 0;
}

static void test_source_rows_are_read_fresh(void)
{
    static const struct rect part = { 4, 2, 7, 5, 3, 2, 40 };
    static const struct rect rows = { 0, 1, 16, 6, 0, 1, 0 }; /* pitch is the row */
    mw_ctx *c = mw_host_create(SCREEN, SCREEN);

    assert(c);
    define_texture(c, TEX, GL_RGB_, 16, 8, 0, 1);
    minigl_platform_test_set_refresh_hook(record_refresh);

    g_refresh_count = 0U;
    span_update(c, TEX, &part, 2U);
    assert(g_refresh_count == part.height);
    for (unsigned row = 0U; row < part.height; ++row) {
        assert(g_refreshed[row].address ==
               (uintptr_t)(g_card + (part.src_y + row) * rect_pitch(&part) + part.src_x * 2U));
        assert(g_refreshed[row].bytes == part.width * 2U);
    }

    g_refresh_count = 0U;
    span_update(c, TEX, &rows, 2U);
    assert(g_refresh_count == 1U);
    assert(g_refreshed[0].address == (uintptr_t)(g_card + rect_pitch(&rows)));
    assert(g_refreshed[0].bytes == (size_t)rows.height * rows.width * 2U);

    /* The request is refused, so the library sends the pixels instead. */
    {
        const mw_texture *t = mw_texmgr_find(&c->texmgr, TEX);
        uint32_t before[16 * 8];
        uint8_t request[44];

        memcpy(before, t->pixels[0], sizeof(before));
        minigl_platform_test_set_refresh_hook(refuse_refresh);
        span_request(request, TEX, &part);
        assert(span_call(c, request, sizeof(request), g_card, rect_span_bytes(&part)) ==
               MW_STATUS_UNAVAILABLE);
        assert(c->error == 0U);
        assert(memcmp(before, t->pixels[0], sizeof(before)) == 0);
    }

    minigl_platform_test_set_refresh_hook(NULL);
    mw_host_destroy(c);
    printf("PASS: test_source_rows_are_read_fresh\n");
}

/* The host's side of the transport. */
static volatile ZZ9KMiniGLControlBlockV9 *g_ctrl;
static uint32_t g_op_seq;

static void set_host_u32(const volatile uint32_t *field, uint32_t value)
{
    mw_wire_st32((volatile uint32_t *)(void *)field, value);
}

static void post_op(uint32_t op, uint32_t handle, uint32_t arg1, uint32_t arg2, uint32_t arg3)
{
    set_host_u32(&g_ctrl->op_code, op);
    set_host_u32(&g_ctrl->op_handle, handle);
    set_host_u32(&g_ctrl->op_arg1, arg1);
    set_host_u32(&g_ctrl->op_arg2, arg2);
    set_host_u32(&g_ctrl->op_arg3, arg3);
    set_host_u32(&g_ctrl->op_seq, ++g_op_seq);
}

static uint32_t finish_op(void)
{
    (void)mw_service_poll();
    assert(mw_wire_ld32(&g_ctrl->op_done_seq) == g_op_seq);
    return mw_wire_ld32(&g_ctrl->op_status);
}

static uint8_t *reply_area(void)
{
    return g_window + MW_WINDOW_REPLY_OFFSET_Z3;
}

static uint32_t service_span(uint32_t handle, const struct rect *r, uint32_t card_offset,
                             uint32_t span_bytes)
{
    span_request(reply_area(), TEX, r);
    post_op(6U, handle, 44U, card_offset, span_bytes);
    return finish_op();
}

static uint32_t service_features(uint32_t handle)
{
    mw_put_be32(reply_area(), MW_FEATURES);
    post_op(5U, handle, 4U, 0U, MW_FEATURES_REPLY_BYTES);
    assert(finish_op() == MW_STATUS_OK);
    return mw_be32(reply_area());
}

static uint32_t direct_features(mw_ctx *c)
{
    uint8_t request[4], reply[MW_FEATURES_REPLY_BYTES];
    uint32_t reply_bytes = 0U;

    mw_put_be32(request, MW_FEATURES);
    assert(mw_host_request(c, request, 4U, reply, sizeof(reply), &reply_bytes) == MW_STATUS_OK);
    return mw_be32(reply);
}

static void test_feature_bit(void)
{
    mw_ctx *c = mw_host_create(SCREEN, SCREEN);

    assert(c);
    mw_host_set_present_vram(NULL, 0U);
    assert((direct_features(c) & MW_FEATURE_CARD_TEXTURE) == 0U);
    mw_host_set_present_vram(g_card, ARM_OF(CARD_BYTES));
    assert((direct_features(c) & MW_FEATURE_CARD_TEXTURE) != 0U);
    mw_host_set_present_vram(NULL, 0U);
    mw_host_destroy(c);
    printf("PASS: test_feature_bit\n");
}

static void test_service_requests(void)
{
    static const struct rect r = { 2, 1, 6, 4, 0, 0, 4 };
    static const struct rect wire_rect = { 0, 0, 16, 4, 0, 0, 0 };
    uint32_t span_bytes = rect_span_bytes(&r);
    uint32_t handle = 0U, other = 0U;
    mw_ctx *c, *d;
    const mw_texture *t;

    assert(mw_service_bind_region(g_window, sizeof(g_window)) == 1);
    g_ctrl = (volatile ZZ9KMiniGLControlBlockV9 *)(void *)g_window;
    mw_service_set_host_vram(g_card, ARM_OF(CARD_BYTES));
    assert(mw_service_open(SCREEN, SCREEN, 0U, &handle) == MW_STATUS_OK);
    assert(mw_service_open(SCREEN, SCREEN, 0U, &other) == MW_STATUS_OK);
    assert((service_features(handle) & MW_FEATURE_CARD_TEXTURE) != 0U);
    c = mw_service_test_context(handle);
    d = mw_service_test_context(other);
    define_texture(d, TEX, GL_RGB_, 16, 8, 0, 1);

    /* The commands queued before the request run before it: the texture is
     * defined and written by a packet the worker has not seen yet. */
    pk_init(&g_pk);
    pk_image565(&g_pk, TEX, GL_RGB_, 16, 8, 1U);
    pk_sub565(&g_pk, TEX, &wire_rect, 3U);
    memcpy(g_window + MW_WINDOW_SLOT0_OFFSET, g_pk.b, pk_end(&g_pk));
    set_host_u32(&g_ctrl->op_handle, handle);
    set_host_u32(&g_ctrl->producer_seq, 1U);
    fill_span(g_card + CARD_OFFSET, &r, 2U);
    assert(service_span(handle, &r, CARD_OFFSET, span_bytes) == MW_STATUS_OK);
    assert(mw_wire_ld32(&g_ctrl->consumer_seq) == 1U);
    assert(mw_wire_ld32(&g_ctrl->op_reply_bytes) == 0U);
    t = mw_texmgr_find(&c->texmgr, TEX);
    assert(c->error == 0U);
    assert(t->pixels[0][1U * 16U + 2U] == expand565(pattern(2U, 0U, 0U)));
    assert(t->pixels[0][1U * 16U + 7U] == expand565(pattern(2U, 5U, 0U)));
    assert(t->pixels[0][1U * 16U + 8U] == expand565(pattern(3U, 8U, 1U)));
    /* The other context's texture of the same name is not the caller's. */
    assert(mw_texmgr_find(&d->texmgr, TEX)->pixels[0][1U * 16U + 2U] ==
           expand565(pattern(1U, 2U, 1U)));

    /* Only the operation with a checked card span takes the request. Through the
     * generic request operation, or the generic host entry, the request buffer
     * would be taken for the source. */
    {
        static const struct rect texel = { 0, 0, 1, 1, 0, 0, 0 };
        uint32_t before = mw_texmgr_find(&c->texmgr, TEX)->pixels[0][0];
        uint32_t reply_bytes = 0U;

        span_request(reply_area(), TEX, &texel);
        post_op(5U, handle, 44U, 0U, 1024U);
        assert(finish_op() == MW_STATUS_INVALID);
        assert(mw_texmgr_find(&c->texmgr, TEX)->pixels[0][0] == before);
        assert(mw_host_request(c, reply_area(), 44U, g_card, 2U, &reply_bytes) ==
               MW_STATUS_INVALID);
        assert(mw_texmgr_find(&c->texmgr, TEX)->pixels[0][0] == before);
        assert(c->error == 0U);
    }

    /* The doorbell of an operation the worker has already taken is still a
     * step, or the worker would wait in WFE for the next request. */
    mw_service_doorbell();
    assert(mw_service_poll() != 0);
    assert(!mw_service_has_work());
    assert(mw_service_poll() == 0);

    /* The card keeps no reference to the source. */
    memset(g_card + CARD_OFFSET, 0, span_bytes);
    assert(t->pixels[0][1U * 16U + 2U] == expand565(pattern(2U, 0U, 0U)));

    /* Spans outside the memory the transport may read, as MW_CAPTURE. */
    fill_span(g_card + CARD_OFFSET, &r, 4U);
    assert(service_span(handle, &r, 0xf000U, span_bytes) == MW_STATUS_UNAVAILABLE);
    assert(service_span(handle, &r, CARD_OFFSET, 0U) == MW_STATUS_UNAVAILABLE);
    assert(service_span(handle, &r, CARD_BYTES - span_bytes + 1U, span_bytes) ==
           MW_STATUS_UNAVAILABLE);
    assert(t->pixels[0][1U * 16U + 2U] == expand565(pattern(2U, 0U, 0U)));
    fill_span(g_card + CARD_BYTES - span_bytes, &r, 4U);
    assert(service_span(handle, &r, CARD_BYTES - span_bytes, span_bytes) == MW_STATUS_OK);
    assert(t->pixels[0][1U * 16U + 2U] == expand565(pattern(4U, 0U, 0U)));

    /* A host that never writes the words leaves them zero, which withdraws
     * no sequence, sequence 0 after a wrap included. */
    fill_span(g_card + CARD_OFFSET, &r, 7U);
    g_op_seq = UINT32_MAX;
    assert(service_span(handle, &r, CARD_OFFSET, span_bytes) == MW_STATUS_OK);
    assert(g_op_seq == 0U);
    assert(t->pixels[0][1U * 16U + 2U] == expand565(pattern(7U, 0U, 0U)));

    /* While an op runs it is claimed by its sequence; afterwards the claim is
     * gone, so it cannot stand for a later op. */
    fill_span(g_card + CARD_OFFSET, &r, 7U);
    g_claim_ctrl = g_ctrl;
    g_claim = g_claim_check = 0U;
    minigl_platform_test_set_refresh_hook(record_claim);
    assert(service_span(handle, &r, CARD_OFFSET, span_bytes) == MW_STATUS_OK);
    minigl_platform_test_set_refresh_hook(NULL);
    assert(g_claim == g_op_seq && g_claim_check == ~g_op_seq);
    assert(mw_wire_ld32(&g_ctrl->op_claim) == 0U);
    assert(mw_wire_ld32(&g_ctrl->op_claim_check) == 0U);
    /* Half a withdrawal is none. */
    set_host_u32(&g_ctrl->op_withdraw, g_op_seq + 1U);
    set_host_u32(&g_ctrl->op_withdraw_check, 0U);
    assert(service_span(handle, &r, CARD_OFFSET, span_bytes) == MW_STATUS_OK);

    /* An op the host withdrew is not started. */
    fill_span(g_card + CARD_OFFSET, &r, 6U);
    set_host_u32(&g_ctrl->op_withdraw, g_op_seq + 1U);
    set_host_u32(&g_ctrl->op_withdraw_check, ~(g_op_seq + 1U));
    assert(service_span(handle, &r, CARD_OFFSET, span_bytes) == MW_STATUS_UNAVAILABLE);
    assert(t->pixels[0][1U * 16U + 2U] == expand565(pattern(7U, 0U, 0U)));
    /* The next op is not withdrawn, although the old words are still there. */
    assert(service_span(handle, &r, CARD_OFFSET, span_bytes) == MW_STATUS_OK);
    assert(t->pixels[0][1U * 16U + 2U] == expand565(pattern(6U, 0U, 0U)));

    /* A destroyed context takes no request; the other one still does. */
    post_op(4U, handle, 0U, 0U, 0U);
    assert(finish_op() == MW_STATUS_OK);
    fill_span(g_card + CARD_OFFSET, &r, 5U);
    assert(service_span(handle, &r, CARD_OFFSET, span_bytes) == MW_STATUS_UNAVAILABLE);
    assert(service_span(other, &r, CARD_OFFSET, span_bytes) == MW_STATUS_OK);
    assert(mw_texmgr_find(&d->texmgr, TEX)->pixels[0][1U * 16U + 2U] ==
           expand565(pattern(5U, 0U, 0U)));
    post_op(4U, other, 0U, 0U, 0U);
    assert(finish_op() == MW_STATUS_OK);
    mw_service_bind_region(NULL, 0);
    printf("PASS: test_service_requests\n");
}

int main(void)
{
    test_matches_wire_sub_image();
    test_every_pixel_value();
    test_matches_wire_on_attached_texture();
    test_rejections_change_nothing();
    test_feature_bit();
    test_source_rows_are_read_fresh();
    test_service_requests();
    printf("All MiniGL card texture tests PASSED!\n");
    return 0;
}
