/*
 * Feature negotiation, wire validation and CPU renderer pixel tests.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "minigl_raster.h"
#include "mw_parse.h"
#include "mw_ctx.h"
#include "mw_host.h"
#include "mw_types.h"

#define SIZE 8
/* A clear to 0.5 stores 127 (the colour conversion truncates). */
#define GREY 127

/* ------------------------------------------------------------------ */
/* Packet builder                                                      */

typedef struct {
    uint8_t b[16384];
    uint32_t len;
    uint32_t count;
} pk;

static uint32_t F(float f)
{
    union { float f; uint32_t u; } v;

    v.f = f;
    return v.u;
}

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

static void pk_state(pk *p, uint32_t key, uint32_t n, const uint32_t *w)
{
    uint8_t *q = pk_begin(p, MW_STATE, 8 + 4 * n);
    uint32_t i;

    mw_put_be32(q, key);
    mw_put_be32(q + 4, n);
    for (i = 0; i < n; ++i)
        mw_put_be32(q + 8 + 4 * i, w[i]);
}

static void pk_state1(pk *p, uint32_t key, uint32_t value)
{
    pk_state(p, key, 1, &value);
}

static void pk_state3(pk *p, uint32_t key, uint32_t a, uint32_t b, uint32_t c)
{
    const uint32_t w[3] = { a, b, c };

    pk_state(p, key, 3, w);
}

static void pk_box(pk *p, uint32_t key, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    const uint32_t words[4] = { x, y, w, h };

    pk_state(p, key, 4, words);
}

static void pk_clear(pk *p, uint32_t mask, float r, float g, float b)
{
    uint8_t *q = pk_begin(p, MW_CLEAR, 24);

    mw_put_be32(q, mask);
    mw_put_bef(q + 4, r);
    mw_put_bef(q + 8, g);
    mw_put_bef(q + 12, b);
    mw_put_bef(q + 16, 1.0f);
    mw_put_bef(q + 20, 1.0f);
}

static void pk_param(pk *p, uint32_t name, uint32_t pname, uint32_t value)
{
    uint8_t *q = pk_begin(p, MW_TEXTURE_PARAM, 12);

    mw_put_be32(q, name);
    mw_put_be32(q + 4, pname);
    mw_put_be32(q + 8, value);
}

static void pk_filter(pk *p, uint32_t name, uint32_t min_filter, uint32_t mag_filter)
{
    pk_param(p, name, 0x2801, min_filter);
    pk_param(p, name, 0x2800, mag_filter);
}

static void pk_stage(pk *p, uint32_t unit, uint32_t name, uint32_t target, uint32_t env)
{
    const uint32_t w[4] = { unit, name, target, env };

    pk_state(p, MW_TEXTURE_STAGE, 4, w);
}

static void pk_accum(pk *p, uint32_t op, float value)
{
    uint8_t *q = pk_begin(p, MW_ACCUM, 8);

    mw_put_be32(q, op);
    mw_put_bef(q + 4, value);
}

/* Two triangles over the NDC rectangle (x0, y0)-(x1, y1) at depth z, one
 * colour, unit 0 coordinates `tc` (S, T, R, Q per corner, corners counter-
 * clockwise from (x0, y0)) or (0, 0, 0, 1). */
static void pk_quad(pk *p, float x0, float y0, float x1, float y1, float z,
                    const float rgba[4], const float tc[4][4])
{
    static const int corner[6] = { 0, 1, 2, 0, 2, 3 };
    const float xy[4][2] = { { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } };
    uint8_t *q = pk_begin(p, MW_DRAW_OBJECT, 8 + 6 * MW_OBJECT_BYTES);
    int v, k;

    mw_put_be32(q, 4);
    mw_put_be32(q + 4, 6);
    q += 8;
    for (v = 0; v < 6; ++v, q += MW_OBJECT_BYTES) {
        int at = corner[v];

        mw_put_bef(q, xy[at][0]);
        mw_put_bef(q + 4, xy[at][1]);
        mw_put_bef(q + 8, z);
        mw_put_bef(q + 12, 1.0f);
        for (k = 0; k < 4; ++k)
            mw_put_bef(q + 16 + 4 * k, rgba[k]);
        for (k = 0; k < 4; ++k)
            mw_put_bef(q + 32 + 4 * k, tc ? tc[at][k] : (k == 3 ? 1.0f : 0.0f));
        mw_put_bef(q + 60, 1.0f);
        mw_put_bef(q + 72, 1.0f);
    }
}

static void pk_full(pk *p, float z, const float rgba[4])
{
    pk_quad(p, -1.0f, -1.0f, 1.0f, 1.0f, z, rgba, NULL);
}

/* One texture coordinate everywhere. */
static void tc_const(float tc[4][4], float s, float t, float r, float q)
{
    int i;

    for (i = 0; i < 4; ++i) {
        tc[i][0] = s;
        tc[i][1] = t;
        tc[i][2] = r;
        tc[i][3] = q;
    }
}

static const float RED[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
static const float GREEN[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
static const float BLUE[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
static const float YELLOW[4] = { 1.0f, 1.0f, 0.0f, 1.0f };
static const float WHITE[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

static void submit(mw_ctx *c, pk *p)
{
    assert(mw_host_submit(c, p->b, pk_end(p)) == MW_STATUS_OK);
}

static void run(mw_ctx *c, pk *p, uint8_t out[SIZE * SIZE * 4])
{
    pk_begin(p, MW_PRESENT, 0);
    submit(c, p);
    assert(mw_host_readback_rgba8(c, out, SIZE * SIZE * 4) == MW_STATUS_OK);
}

/* (x, y) is a window pixel: y counts from the bottom row. */
static void expect_px(const uint8_t *out, int x, int y, int r, int g, int b, int tol,
                      const char *what)
{
    const uint8_t *px = out + ((size_t)(SIZE - 1 - y) * SIZE + (size_t)x) * 4;

    if (abs(px[0] - r) > tol || abs(px[1] - g) > tol || abs(px[2] - b) > tol) {
        fprintf(stderr, "%s: pixel (%d,%d) is (%d,%d,%d), expected (%d,%d,%d)\n",
                what, x, y, px[0], px[1], px[2], r, g, b);
        abort();
    }
}

/* Every pixel of window columns [x0, x1) is the colour. */
static void expect_columns(const uint8_t *out, int x0, int x1, int r, int g, int b,
                           const char *what)
{
    int x, y;

    for (y = 0; y < SIZE; ++y)
        for (x = x0; x < x1; ++x)
            expect_px(out, x, y, r, g, b, 0, what);
}

/* The stencil values of window row y. */
static void read_stencil_row(mw_ctx *c, int y, uint32_t values[SIZE])
{
    uint8_t request[24];
    uint8_t reply[SIZE * 4];
    uint32_t reply_bytes = 0;
    int x;

    mw_put_be32(request, MW_READ_PIXELS);
    mw_put_be32(request + 4, MW_GL_STENCIL_INDEX);
    mw_put_be32(request + 8, 0);
    mw_put_be32(request + 12, (uint32_t)y);
    mw_put_be32(request + 16, SIZE);
    mw_put_be32(request + 20, 1);
    assert(mw_host_request(c, request, sizeof(request), reply, sizeof(reply), &reply_bytes) ==
           MW_STATUS_OK);
    assert(reply_bytes == sizeof(reply));
    for (x = 0; x < SIZE; ++x)
        values[x] = mw_be32(reply + 4 * x);
}

static void expect_stencil_halves(mw_ctx *c, uint32_t left, uint32_t right, const char *what)
{
    uint32_t values[SIZE];
    int x, y;

    for (y = 0; y < SIZE; y += 7) {
        read_stencil_row(c, y, values);
        for (x = 0; x < SIZE; ++x) {
            uint32_t want = x < SIZE / 2 ? left : right;

            if (values[x] != want) {
                fprintf(stderr, "%s: stencil (%d,%d) is %u, expected %u\n", what, x, y,
                        (unsigned)values[x], (unsigned)want);
                abort();
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* MW_LIMITS                                                           */

static void test_limits_request(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t request[8] = { 0 };
    uint8_t reply[32];
    uint32_t reply_bytes = 0;

    assert(c != NULL);
    mw_put_be32(request, MW_LIMITS);
    assert(mw_host_request(c, request, 4, reply, sizeof(reply), &reply_bytes) == MW_STATUS_OK);
    assert(reply_bytes == MW_LIMITS_REPLY_BYTES);
    assert(mw_be32(reply) == 8U);
    assert(mw_be32(reply + 4) == 6U);
    assert(mw_be32(reply + 8) == 128U);
    assert(mw_be32(reply + 12) >= 16U);
    assert(mw_host_request(c, request, 8, reply, sizeof(reply), &reply_bytes) == MW_STATUS_INVALID);
    assert(mw_host_request(c, request, 4, reply, 12, &reply_bytes) == MW_STATUS_CAPACITY);
    mw_host_destroy(c);
    printf("PASS: test_limits_request\n");
}

/* ------------------------------------------------------------------ */
/* Validation                                                          */

static int state_ok(uint32_t key, uint32_t n, const uint32_t *w)
{
    static pk p;

    pk_init(&p);
    pk_state(&p, key, n, w);
    return mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_OK;
}

static int command_ok(uint32_t opcode, const uint8_t *payload, uint32_t bytes)
{
    static pk p;

    pk_init(&p);
    memcpy(pk_begin(&p, opcode, bytes), payload, bytes);
    return mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_OK;
}

static void test_validate_state_keys(void)
{
    uint32_t w[33];
    unsigned i;

    /* Clip plane: index 0..5, enabled 0/1, four finite coefficients. */
    w[0] = 5; w[1] = 1; w[2] = F(1.0f); w[3] = F(0.0f); w[4] = F(-2.0f); w[5] = F(0.5f);
    assert(state_ok(MW_CLIP_PLANE, 6, w));
    assert(!state_ok(MW_CLIP_PLANE, 5, w));
    w[0] = 6;
    assert(!state_ok(MW_CLIP_PLANE, 6, w));
    w[0] = 0; w[1] = 2;
    assert(!state_ok(MW_CLIP_PLANE, 6, w));
    w[1] = 1; w[3] = F(NAN);
    assert(!state_ok(MW_CLIP_PLANE, 6, w));

    /* Stencil words. */
    w[0] = 1;
    assert(state_ok(MW_STENCIL_TEST, 1, w));
    w[0] = 2;
    assert(!state_ok(MW_STENCIL_TEST, 1, w));
    w[0] = 0x207; w[1] = (uint32_t)-5; w[2] = 0xffffffffU;
    assert(state_ok(MW_STENCIL_FUNC, 3, w));
    w[0] = 0x208;
    assert(!state_ok(MW_STENCIL_FUNC, 3, w));
    w[0] = MW_GL_KEEP; w[1] = MW_GL_INVERT; w[2] = MW_GL_REPLACE;
    assert(state_ok(MW_STENCIL_OP, 3, w));
    w[1] = MW_GL_ZERO; w[2] = MW_GL_DECR; w[0] = MW_GL_INCR;
    assert(state_ok(MW_STENCIL_OP, 3, w));
    w[2] = 0x8507; /* GL_INCR_WRAP is GL 1.4 */
    assert(!state_ok(MW_STENCIL_OP, 3, w));
    w[0] = 0x12345678U;
    assert(state_ok(MW_STENCIL_WRITEMASK, 1, w));
    assert(state_ok(MW_STENCIL_CLEAR, 1, w));
    assert(!state_ok(MW_STENCIL_CLEAR, 2, w));

    /* Logic op: GL_CLEAR .. GL_SET. */
    w[0] = 1; w[1] = MW_GL_LOGIC_CLEAR;
    assert(state_ok(MW_LOGIC_OP, 2, w));
    w[1] = MW_GL_LOGIC_SET;
    assert(state_ok(MW_LOGIC_OP, 2, w));
    w[1] = MW_GL_LOGIC_SET + 1U;
    assert(!state_ok(MW_LOGIC_OP, 2, w));
    w[0] = 2; w[1] = MW_GL_LOGIC_COPY;
    assert(!state_ok(MW_LOGIC_OP, 2, w));

    /* Stipple: enable and 32 rows of any bits. */
    w[0] = 1;
    for (i = 1; i < 33; ++i)
        w[i] = 0xdeadbeefU * i;
    assert(state_ok(MW_POLYGON_STIPPLE, 33, w));
    assert(!state_ok(MW_POLYGON_STIPPLE, 32, w));
    w[0] = 3;
    assert(!state_ok(MW_POLYGON_STIPPLE, 33, w));

    /* Accumulation clear value and shared palette enable. */
    w[0] = F(-1.0f); w[1] = F(0.5f); w[2] = F(2.0f); w[3] = F(0.0f);
    assert(state_ok(MW_ACCUM_CLEAR, 4, w));
    w[2] = F(INFINITY);
    assert(!state_ok(MW_ACCUM_CLEAR, 4, w));
    w[0] = 1;
    assert(state_ok(MW_SHARED_PALETTE, 1, w));
    w[0] = 2;
    assert(!state_ok(MW_SHARED_PALETTE, 1, w));

    /* Key 67 is not defined. */
    w[0] = 0;
    assert(!state_ok(67, 1, w));
    printf("PASS: test_validate_state_keys\n");
}

static void test_validate_opcodes(void)
{
    uint8_t payload[2048];

    /* MW_ACCUM: op GL_ACCUM .. GL_ADD, finite value. */
    memset(payload, 0, sizeof(payload));
    mw_put_be32(payload, MW_GL_RETURN);
    mw_put_bef(payload + 4, 0.5f);
    assert(command_ok(MW_ACCUM, payload, 8));
    assert(!command_ok(MW_ACCUM, payload, 12));
    mw_put_be32(payload, MW_GL_ACCUM_ADD + 1U);
    assert(!command_ok(MW_ACCUM, payload, 8));
    mw_put_be32(payload, MW_GL_MULT);
    mw_put_bef(payload + 4, NAN);
    assert(!command_ok(MW_ACCUM, payload, 8));

    /* MW_TEXTURE_3D_IMAGE_RAW: 2x2x2 RGBA bytes. */
    memset(payload, 0, sizeof(payload));
    mw_put_be32(payload, 7);
    mw_put_be32(payload + 8, 0x1908);
    mw_put_be32(payload + 12, 2);
    mw_put_be32(payload + 16, 2);
    mw_put_be32(payload + 20, 2);
    mw_put_be32(payload + 24, 0x1908);
    mw_put_be32(payload + 28, 0x1401);
    mw_put_be32(payload + 32, 32);
    assert(command_ok(MW_TEXTURE_3D_IMAGE_RAW, payload, 36 + 32));
    assert(!command_ok(MW_TEXTURE_3D_IMAGE_RAW, payload, 36 + 36));
    mw_put_be32(payload + 32, 0); /* storage only */
    assert(command_ok(MW_TEXTURE_3D_IMAGE_RAW, payload, 36));
    mw_put_be32(payload + 32, 28);
    assert(!command_ok(MW_TEXTURE_3D_IMAGE_RAW, payload, 36 + 28));
    mw_put_be32(payload + 32, 0);
    mw_put_be32(payload + 20, 129); /* past the reported size */
    assert(!command_ok(MW_TEXTURE_3D_IMAGE_RAW, payload, 36));
    mw_put_be32(payload + 20, 2);
    mw_put_be32(payload + 8, 0x804e); /* not an internal format */
    assert(!command_ok(MW_TEXTURE_3D_IMAGE_RAW, payload, 36));

    /* MW_TEXTURE_3D_SUB_RAW: one 2x2x1 slice of GL_RGB bytes at z = 1. */
    memset(payload, 0, sizeof(payload));
    mw_put_be32(payload, 7);
    mw_put_be32(payload + 16, 1);
    mw_put_be32(payload + 20, 2);
    mw_put_be32(payload + 24, 2);
    mw_put_be32(payload + 28, 1);
    mw_put_be32(payload + 32, 0x1907);
    mw_put_be32(payload + 36, 0x1401);
    mw_put_be32(payload + 40, 12);
    assert(command_ok(MW_TEXTURE_3D_SUB_RAW, payload, 44 + 12));
    mw_put_be32(payload + 40, 0);
    assert(!command_ok(MW_TEXTURE_3D_SUB_RAW, payload, 44));
    mw_put_be32(payload + 40, 12);
    mw_put_be32(payload + 16, 128); /* z + depth past the reported size */
    assert(!command_ok(MW_TEXTURE_3D_SUB_RAW, payload, 44 + 12));

    /* MW_DRAW_IMAGE: the data length follows the kind. */
    memset(payload, 0, sizeof(payload));
    mw_put_bef(payload + 16, 1.0f);
    mw_put_bef(payload + 20, -2.0f);
    mw_put_be32(payload + 24, 33);
    mw_put_be32(payload + 28, 2);
    mw_put_be32(payload, MW_DRAW_IMAGE_RGBA8);
    assert(command_ok(MW_DRAW_IMAGE, payload, 48 + 33 * 4 * 2));
    mw_put_be32(payload, MW_DRAW_IMAGE_BITMAP);
    assert(command_ok(MW_DRAW_IMAGE, payload, 48 + 2 * 4 * 2));
    assert(!command_ok(MW_DRAW_IMAGE, payload, 48 + 1 * 4 * 2));
    mw_put_be32(payload, MW_DRAW_IMAGE_DEPTH);
    assert(command_ok(MW_DRAW_IMAGE, payload, 48 + 33 * 4 * 2));
    mw_put_be32(payload, 3);
    assert(!command_ok(MW_DRAW_IMAGE, payload, 48 + 33 * 4 * 2));
    mw_put_be32(payload, MW_DRAW_IMAGE_DEPTH);
    mw_put_bef(payload + 16, INFINITY);
    assert(!command_ok(MW_DRAW_IMAGE, payload, 48 + 33 * 4 * 2));
    mw_put_bef(payload + 16, 1.0f);
    mw_put_bef(payload + 40, NAN);
    assert(!command_ok(MW_DRAW_IMAGE, payload, 48 + 33 * 4 * 2));
    mw_put_bef(payload + 40, 1.0f);
    mw_put_be32(payload + 24, 0);
    assert(!command_ok(MW_DRAW_IMAGE, payload, 48));

    /* MW_COLOR_TABLE: a texture's own palette has a power-of-two width. */
    memset(payload, 0, sizeof(payload));
    mw_put_be32(payload, MW_GL_TEXTURE_2D);
    mw_put_be32(payload + 4, 9);
    mw_put_be32(payload + 16, 0x1908);
    mw_put_be32(payload + 20, 0x1401);
    mw_put_be32(payload + 12, 4);
    mw_put_be32(payload + 24, 16);
    assert(command_ok(MW_COLOR_TABLE, payload, 28 + 16));
    mw_put_be32(payload + 12, 3);
    mw_put_be32(payload + 24, 12);
    assert(!command_ok(MW_COLOR_TABLE, payload, 28 + 12));
    mw_put_be32(payload, MW_GL_SHARED_TEXTURE_PALETTE);
    assert(command_ok(MW_COLOR_TABLE, payload, 28 + 12));
    mw_put_be32(payload, 0x0de0); /* GL_TEXTURE_1D is not a palette target */
    assert(!command_ok(MW_COLOR_TABLE, payload, 28 + 12));
    printf("PASS: test_validate_opcodes\n");
}

/* ------------------------------------------------------------------ */
/* Pixels                                                              */

static void test_clip_planes(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t out[SIZE * SIZE * 4];
    uint32_t plane[6] = { 2, 1, F(1.0f), F(0.0f), F(0.0f), F(0.0f) };
    pk p;

    /* x_eye >= 0 keeps the right half. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_state(&p, MW_CLIP_PLANE, 6, plane);
    pk_full(&p, 0.0f, RED);
    run(c, &p, out);
    expect_columns(out, 0, SIZE / 2, GREY, GREY, GREY, "clip plane keeps the left half clear");
    expect_columns(out, SIZE / 2, SIZE, 255, 0, 0, "clip plane draws the right half");

    /* Disabled again, the whole quad is drawn. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    plane[1] = 0;
    pk_state(&p, MW_CLIP_PLANE, 6, plane);
    pk_full(&p, 0.0f, RED);
    run(c, &p, out);
    expect_columns(out, 0, SIZE, 255, 0, 0, "disabled clip plane");
    mw_host_destroy(c);
    printf("PASS: test_clip_planes\n");
}

static void test_stencil(void)
{
    static const uint32_t no_color[4] = { 0, 0, 0, 0 };
    static const uint32_t all_color[4] = { 1, 1, 1, 1 };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t out[SIZE * SIZE * 4];
    pk p;

    /* Mark the left half with 1 without drawing colour, then draw where the
     * stencil equals 1. */
    pk_init(&p);
    pk_clear(&p, 1 | 2 | 4, 0.5f, 0.5f, 0.5f);
    pk_state1(&p, MW_STENCIL_TEST, 1);
    pk_state3(&p, MW_STENCIL_FUNC, 0x207, 1, 0xff);
    pk_state3(&p, MW_STENCIL_OP, MW_GL_KEEP, MW_GL_KEEP, MW_GL_REPLACE);
    pk_state(&p, MW_COLOR_MASK, 4, no_color);
    pk_quad(&p, -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, RED, NULL);
    pk_state(&p, MW_COLOR_MASK, 4, all_color);
    pk_state3(&p, MW_STENCIL_FUNC, 0x202, 1, 0xff);
    pk_state3(&p, MW_STENCIL_OP, MW_GL_KEEP, MW_GL_KEEP, MW_GL_KEEP);
    pk_full(&p, 0.0f, BLUE);
    run(c, &p, out);
    expect_columns(out, 0, SIZE / 2, 0, 0, 255, "stencil EQUAL 1 draws the marked half");
    expect_columns(out, SIZE / 2, SIZE, GREY, GREY, GREY, "stencil EQUAL 1 keeps the rest");
    expect_stencil_halves(c, 1, 0, "stencil REPLACE");

    /* The value mask: (0x11 & 0x0f) == (1 & 0x0f). */
    pk_init(&p);
    pk_clear(&p, 1, 0.5f, 0.5f, 0.5f);
    pk_state3(&p, MW_STENCIL_FUNC, 0x202, 0x11, 0x0f);
    pk_full(&p, 0.0f, GREEN);
    run(c, &p, out);
    expect_columns(out, 0, SIZE / 2, 0, 255, 0, "stencil value mask");
    expect_columns(out, SIZE / 2, SIZE, GREY, GREY, GREY, "stencil value mask elsewhere");

    /* A stencil clear goes through the write mask. */
    pk_init(&p);
    pk_state1(&p, MW_STENCIL_WRITEMASK, 6);
    pk_state1(&p, MW_STENCIL_CLEAR, 7);
    pk_clear(&p, 4, 0.0f, 0.0f, 0.0f);
    submit(c, &p);
    expect_stencil_halves(c, 7, 6, "stencil clear write mask");

    /* Depth fail, depth pass and stencil fail each take their operation. */
    pk_init(&p);
    pk_state1(&p, MW_STENCIL_WRITEMASK, 0xff);
    pk_state1(&p, MW_STENCIL_CLEAR, 0);
    pk_clear(&p, 1 | 2 | 4, 0.5f, 0.5f, 0.5f);
    pk_state1(&p, MW_DEPTH_TEST, 1);
    pk_state1(&p, MW_STENCIL_TEST, 0);
    pk_full(&p, -0.5f, GREEN);
    pk_state1(&p, MW_STENCIL_TEST, 1);
    pk_state3(&p, MW_STENCIL_FUNC, 0x207, 0, 0xff);
    pk_state3(&p, MW_STENCIL_OP, MW_GL_KEEP, MW_GL_INCR, MW_GL_INVERT);
    pk_quad(&p, -1.0f, -1.0f, 0.0f, 1.0f, 0.5f, RED, NULL);
    pk_quad(&p, 0.0f, -1.0f, 1.0f, 1.0f, -0.9f, BLUE, NULL);
    run(c, &p, out);
    expect_columns(out, 0, SIZE / 2, 0, 255, 0, "depth-failing fragments are not drawn");
    expect_columns(out, SIZE / 2, SIZE, 0, 0, 255, "depth-passing fragments are drawn");
    expect_stencil_halves(c, 1, 255, "stencil dpfail INCR and dppass INVERT");

    pk_init(&p);
    pk_state3(&p, MW_STENCIL_FUNC, 0x200, 0, 0xff);
    pk_state3(&p, MW_STENCIL_OP, MW_GL_DECR, MW_GL_KEEP, MW_GL_KEEP);
    pk_full(&p, -1.0f, RED);
    submit(c, &p);
    expect_stencil_halves(c, 0, 254, "stencil sfail DECR");
    mw_host_destroy(c);
    printf("PASS: test_stencil\n");
}

static void test_logic_op(void)
{
    static const uint32_t zero_factors[4] = { 0, 0, 0, 0 };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t out[SIZE * SIZE * 4];
    uint32_t op[2] = { 1, 0x1506 }; /* GL_XOR */
    pk p;

    /* The logic op replaces blending (here a blend that would write 0). */
    pk_init(&p);
    pk_clear(&p, 3, 0.0f, 1.0f, 0.0f);
    pk_state1(&p, MW_BLEND, 1);
    pk_state(&p, MW_BLEND_FACTORS, 4, zero_factors);
    pk_state(&p, MW_LOGIC_OP, 2, op);
    pk_full(&p, 0.0f, YELLOW);
    op[1] = MW_GL_INVERT;
    pk_state(&p, MW_LOGIC_OP, 2, op);
    pk_quad(&p, 0.0f, -1.0f, 1.0f, 1.0f, 0.0f, WHITE, NULL);
    run(c, &p, out);
    expect_columns(out, 0, SIZE / 2, 255, 0, 0, "GL_XOR of yellow over green");
    expect_columns(out, SIZE / 2, SIZE, 0, 255, 255, "GL_INVERT of the XOR result");

    /* Disabled, the blend applies again. */
    pk_init(&p);
    pk_clear(&p, 3, 0.0f, 1.0f, 0.0f);
    op[0] = 0;
    pk_state(&p, MW_LOGIC_OP, 2, op);
    pk_full(&p, 0.0f, YELLOW);
    run(c, &p, out);
    expect_columns(out, 0, SIZE, 0, 0, 0, "blend after the logic op is disabled");
    mw_host_destroy(c);
    printf("PASS: test_logic_op\n");
}

static void test_polygon_stipple(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t out[SIZE * SIZE * 4];
    uint32_t stipple[33];
    uint8_t *q;
    int i, x, y;
    pk p;

    /* Even rows keep even columns; odd rows keep nothing. */
    stipple[0] = 1;
    for (i = 0; i < 32; ++i)
        stipple[1 + i] = (i & 1) ? 0U : 0xaaaaaaaaU;
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_state(&p, MW_POLYGON_STIPPLE, 33, stipple);
    pk_full(&p, 0.0f, RED);
    /* A line on window row 1 is not stippled. */
    q = pk_begin(&p, MW_DRAW_OBJECT, 8 + 2 * MW_OBJECT_BYTES);
    mw_put_be32(q, 1);
    mw_put_be32(q + 4, 2);
    for (i = 0; i < 2; ++i) {
        uint8_t *v = q + 8 + i * MW_OBJECT_BYTES;

        mw_put_bef(v, i ? 1.0f : -1.0f);
        mw_put_bef(v + 4, -0.625f);
        mw_put_bef(v + 12, 1.0f);
        mw_put_bef(v + 24, 1.0f);
        mw_put_bef(v + 28, 1.0f);
        mw_put_bef(v + 44, 1.0f);
        mw_put_bef(v + 60, 1.0f);
    }
    run(c, &p, out);
    for (y = 0; y < SIZE; ++y)
        for (x = 0; x < SIZE; ++x) {
            if (y == 1)
                expect_px(out, x, y, 0, 0, 255, 0, "lines ignore the stipple");
            else if (!(y & 1) && !(x & 1))
                expect_px(out, x, y, 255, 0, 0, 0, "stipple bit set");
            else
                expect_px(out, x, y, GREY, GREY, GREY, 0, "stipple bit clear");
        }
    mw_host_destroy(c);
    printf("PASS: test_polygon_stipple\n");
}

/* Large enough for depth-free spans and a wrap in each stipple axis. */
static void test_solid_spans(void)
{
    enum { side = 64 };
    mw_ctx *c = mw_host_create(side, side);
    uint8_t out[side * side * 4];
    uint32_t stipple[33] = { 1 };
    pk p;

    /* Only the marked pixels may receive the subsequent masked XOR. */
    for (int i = 0; i < 32; ++i)
        stipple[i + 1] = (i == 3) ? 0x80000001U : 0U;
    pk_init(&p);
    pk_clear(&p, 1 | 2 | 4, 0.0f, 1.0f, 0.0f);
    pk_state1(&p, MW_SCISSOR, 1);
    pk_box(&p, MW_SCISSOR_BOX, 1, 0, side - 2, side);
    pk_state(&p, MW_POLYGON_STIPPLE, 33, stipple);
    pk_state1(&p, MW_STENCIL_TEST, 1);
    pk_state3(&p, MW_STENCIL_FUNC, 0x207, 1, 0xff);
    pk_state3(&p, MW_STENCIL_OP, MW_GL_KEEP, MW_GL_KEEP, MW_GL_INCR);
    pk_state(&p, MW_COLOR_MASK, 4, (uint32_t[]){0, 0, 0, 0});
    pk_full(&p, 0.0f, WHITE);
    pk_state1(&p, MW_SCISSOR, 0);
    stipple[0] = 0;
    pk_state(&p, MW_POLYGON_STIPPLE, 33, stipple);
    pk_state3(&p, MW_STENCIL_FUNC, 0x202, 1, 0xff);
    pk_state3(&p, MW_STENCIL_OP, MW_GL_KEEP, MW_GL_KEEP, MW_GL_KEEP);
    pk_state(&p, MW_COLOR_MASK, 4, (uint32_t[]){1, 1, 0, 0});
    pk_state(&p, MW_LOGIC_OP, 2, (uint32_t[]){1, 0x1506});
    pk_full(&p, 0.0f, WHITE);
    pk_begin(&p, MW_PRESENT, 0);
    submit(c, &p);
    assert(mw_host_readback_rgba8(c, out, sizeof(out)) == MW_STATUS_OK);
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) {
            const uint8_t *px = out + ((side - 1 - y) * side + x) * 4;
            int marked = (x == 31 || x == 32) && (y == 3 || y == 35);
            assert(px[0] == (marked ? 255 : 0) && px[1] == (marked ? 0 : 255) && px[2] == 0);
        }
    mw_host_destroy(c);
}

static void test_accumulation(void)
{
    const uint32_t accum_clear[4] = { F(0.25f), F(0.5f), F(0.75f), F(1.0f) };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t out[SIZE * SIZE * 4];
    pk p;

    /* Half of red plus half of blue. */
    pk_init(&p);
    pk_clear(&p, 3, 1.0f, 0.0f, 0.0f);
    pk_accum(&p, MW_GL_LOAD, 0.5f);
    pk_clear(&p, 3, 0.0f, 0.0f, 1.0f);
    pk_accum(&p, MW_GL_ACCUM, 0.5f);
    pk_clear(&p, 3, 0.0f, 1.0f, 0.0f);
    pk_accum(&p, MW_GL_RETURN, 1.0f);
    run(c, &p, out);
    expect_columns(out, 0, SIZE, 128, 0, 128, "GL_LOAD, GL_ACCUM and GL_RETURN");

    /* GL_MULT and GL_RETURN within the scissor box. */
    pk_init(&p);
    pk_clear(&p, 3, 0.0f, 1.0f, 0.0f);
    pk_state1(&p, MW_SCISSOR, 1);
    pk_box(&p, MW_SCISSOR_BOX, 0, 0, SIZE / 2, SIZE);
    pk_accum(&p, MW_GL_MULT, 2.0f);
    pk_accum(&p, MW_GL_RETURN, 1.0f);
    run(c, &p, out);
    expect_columns(out, 0, SIZE / 2, 255, 0, 255, "GL_MULT in the scissor box");
    expect_columns(out, SIZE / 2, SIZE, 0, 255, 0, "GL_RETURN outside the scissor box");

    /* GL_ADD on the left, an accumulation clear on the right, a full return. */
    pk_init(&p);
    pk_state1(&p, MW_SCISSOR, 0);
    pk_clear(&p, 3, 0.0f, 1.0f, 0.0f);
    pk_state1(&p, MW_SCISSOR, 1);
    pk_accum(&p, MW_GL_ACCUM_ADD, -1.0f);
    pk_box(&p, MW_SCISSOR_BOX, SIZE / 2, 0, SIZE / 2, SIZE);
    pk_state(&p, MW_ACCUM_CLEAR, 4, accum_clear);
    pk_clear(&p, 8, 0.0f, 0.0f, 0.0f);
    pk_state1(&p, MW_SCISSOR, 0);
    pk_accum(&p, MW_GL_RETURN, 1.0f);
    run(c, &p, out);
    expect_columns(out, 0, SIZE / 2, 0, 0, 0, "GL_ADD clamps the return to zero");
    expect_columns(out, SIZE / 2, SIZE, 64, 128, 191, "accumulation clear value");
    mw_host_destroy(c);
    printf("PASS: test_accumulation\n");
}

/* A 2x2x2 RGBA texture: slice 0 red, slice 1 green. */
static void pk_image_3d(pk *p, uint32_t name)
{
    uint8_t *q = pk_begin(p, MW_TEXTURE_3D_IMAGE_RAW, 36 + 32);
    int i;

    mw_put_be32(q, name);
    mw_put_be32(q + 8, 0x1908);
    mw_put_be32(q + 12, 2);
    mw_put_be32(q + 16, 2);
    mw_put_be32(q + 20, 2);
    mw_put_be32(q + 24, 0x1908);
    mw_put_be32(q + 28, 0x1401);
    mw_put_be32(q + 32, 32);
    for (i = 0; i < 8; ++i) {
        q[36 + i * 4] = i < 4 ? 255 : 0;
        q[36 + i * 4 + 1] = i < 4 ? 0 : 255;
        q[36 + i * 4 + 3] = 255;
    }
}

static void test_texture_3d(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t out[SIZE * SIZE * 4];
    float tc[4][4];
    uint8_t *q;
    int i;
    pk p;

    /* Nearest: r selects the slice, r / q included. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_image_3d(&p, 7);
    pk_filter(&p, 7, 0x2600, 0x2600);
    pk_stage(&p, 0, 7, 3, MW_GL_REPLACE);
    tc_const(tc, 0.5f, 0.5f, 0.25f, 1.0f);
    pk_quad(&p, -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, WHITE, tc);
    tc_const(tc, 1.0f, 1.0f, 1.5f, 2.0f);
    pk_quad(&p, 0.0f, -1.0f, 1.0f, 1.0f, 0.0f, WHITE, tc);
    run(c, &p, out);
    expect_columns(out, 0, SIZE / 2, 255, 0, 0, "3D slice 0");
    expect_columns(out, SIZE / 2, SIZE, 0, 255, 0, "3D slice 1 at r / q");

    /* GL_TEXTURE_WRAP_R: r = 1.25 repeats to slice 0 or clamps to slice 1. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    tc_const(tc, 0.5f, 0.5f, 1.25f, 1.0f);
    pk_quad(&p, -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, WHITE, tc);
    pk_param(&p, 7, MW_GL_TEXTURE_WRAP_R, MW_GL_CLAMP_TO_EDGE);
    pk_quad(&p, 0.0f, -1.0f, 1.0f, 1.0f, 0.0f, WHITE, tc);
    run(c, &p, out);
    expect_columns(out, 0, SIZE / 2, 255, 0, 0, "GL_REPEAT in r");
    expect_columns(out, SIZE / 2, SIZE, 0, 255, 0, "GL_CLAMP_TO_EDGE in r");

    /* Linear: halfway between the slices. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_filter(&p, 7, 0x2601, 0x2601);
    tc_const(tc, 0.5f, 0.5f, 0.5f, 1.0f);
    pk_quad(&p, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, WHITE, tc);
    run(c, &p, out);
    expect_columns(out, 0, SIZE, 128, 128, 0, "trilinear between slices");
    expect_px(out, 0, 0, 128, 127, 0, 1, "trilinear between slices");

    /* A sub-image replaces slice 1 with blue. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_filter(&p, 7, 0x2600, 0x2600);
    q = pk_begin(&p, MW_TEXTURE_3D_SUB_RAW, 44 + 16);
    mw_put_be32(q, 7);
    mw_put_be32(q + 16, 1);
    mw_put_be32(q + 20, 2);
    mw_put_be32(q + 24, 2);
    mw_put_be32(q + 28, 1);
    mw_put_be32(q + 32, 0x1908);
    mw_put_be32(q + 36, 0x1401);
    mw_put_be32(q + 40, 16);
    for (i = 0; i < 4; ++i) {
        q[44 + i * 4 + 2] = 255;
        q[44 + i * 4 + 3] = 255;
    }
    tc_const(tc, 0.5f, 0.5f, 0.75f, 1.0f);
    pk_quad(&p, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, WHITE, tc);
    run(c, &p, out);
    expect_columns(out, 0, SIZE, 0, 0, 255, "3D sub-image");

    /* A generated chain halves the depth too: level 1 is the 1x1x1 mean. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_param(&p, 8, 0x8191, 1);
    pk_image_3d(&p, 8);
    pk_filter(&p, 8, 0x2700, 0x2600);
    pk_stage(&p, 0, 8, 3, MW_GL_REPLACE);
    for (i = 0; i < 4; ++i) {
        tc[i][0] = (i == 1 || i == 2) ? 16.0f : 0.0f;
        tc[i][1] = (i >= 2) ? 16.0f : 0.0f;
        tc[i][2] = 0.25f;
        tc[i][3] = 1.0f;
    }
    pk_quad(&p, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, WHITE, tc);
    run(c, &p, out);
    expect_px(out, 3, 3, 128, 128, 0, 1, "generated 3D level 1");

    /* A 2D stage leaves the 3D name untextured: the vertex colour shows. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_stage(&p, 0, 8, 1, MW_GL_REPLACE);
    pk_quad(&p, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, YELLOW, tc);
    run(c, &p, out);
    expect_columns(out, 0, SIZE, 255, 255, 0, "3D name on a 2D stage");
    mw_host_destroy(c);
    printf("PASS: test_texture_3d\n");
}

static uint8_t *pk_image(pk *p, uint32_t kind, float x, float y, float z, float zx, float zy,
                         uint32_t w, uint32_t h, const float rgba[4], uint32_t data_bytes)
{
    uint8_t *q = pk_begin(p, MW_DRAW_IMAGE, MW_DRAW_IMAGE_HEADER + data_bytes);
    int k;

    mw_put_be32(q, kind);
    mw_put_bef(q + 4, x);
    mw_put_bef(q + 8, y);
    mw_put_bef(q + 12, z);
    mw_put_bef(q + 16, zx);
    mw_put_bef(q + 20, zy);
    mw_put_be32(q + 24, w);
    mw_put_be32(q + 28, h);
    for (k = 0; k < 4; ++k)
        mw_put_bef(q + 32 + 4 * k, rgba[k]);
    return q + MW_DRAW_IMAGE_HEADER;
}

static void test_draw_image(void)
{
    /* Rows bottom first: red, green / blue, white. */
    static const uint8_t pixels[16] = {
        255, 0, 0, 255, 0, 255, 0, 255,
        0, 0, 255, 255, 255, 255, 255, 255
    };
    const uint32_t alpha_func[2] = { 0x204, F(0.5f) };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t out[SIZE * SIZE * 4];
    uint8_t *data;
    pk p;

    /* RGBA8 at (2, 2), zoom 2: each image pixel covers 2x2 window pixels. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    data = pk_image(&p, MW_DRAW_IMAGE_RGBA8, 2.0f, 2.0f, 0.0f, 2.0f, 2.0f, 2, 2, WHITE, 16);
    memcpy(data, pixels, sizeof(pixels));
    run(c, &p, out);
    expect_px(out, 2, 2, 255, 0, 0, 0, "zoomed image pixel (0,0)");
    expect_px(out, 3, 3, 255, 0, 0, 0, "zoomed image pixel (0,0)");
    expect_px(out, 4, 2, 0, 255, 0, 0, "zoomed image pixel (1,0)");
    expect_px(out, 2, 5, 0, 0, 255, 0, "zoomed image pixel (0,1)");
    expect_px(out, 5, 5, 255, 255, 255, 0, "zoomed image pixel (1,1)");
    expect_px(out, 1, 2, GREY, GREY, GREY, 0, "left of the image");
    expect_px(out, 6, 5, GREY, GREY, GREY, 0, "right of the image");

    /* Negative x zoom mirrors from x = 6; the alpha test drops alpha 0. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_state1(&p, MW_ALPHA_TEST, 1);
    pk_state(&p, MW_ALPHA_FUNC, 2, alpha_func);
    data = pk_image(&p, MW_DRAW_IMAGE_RGBA8, 6.0f, 0.0f, 0.0f, -2.0f, 1.0f, 2, 2, WHITE, 16);
    memcpy(data, pixels, sizeof(pixels));
    data[3] = 0;
    run(c, &p, out);
    expect_px(out, 5, 0, GREY, GREY, GREY, 0, "alpha-tested image pixel");
    expect_px(out, 3, 0, 0, 255, 0, 0, "mirrored image pixel (1,0)");
    expect_px(out, 5, 1, 0, 0, 255, 0, "mirrored image pixel (0,1)");
    expect_px(out, 2, 1, 255, 255, 255, 0, "mirrored image pixel (1,1)");
    expect_px(out, 6, 1, GREY, GREY, GREY, 0, "right of the mirrored image");

    /* Negative zoom with edges directly on pixel centres: [lo, hi) owns the
     * lower edge and excludes the upper edge, for outer and internal edges. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_state1(&p, MW_ALPHA_TEST, 0);
    data = pk_image(&p, MW_DRAW_IMAGE_RGBA8, 2.5f, 2.5f, 0.0f, -1.0f, -1.0f, 1, 1, WHITE, 4);
    memcpy(data, pixels + 12, 4); /* white */
    run(c, &p, out);
    expect_px(out, 1, 1, 255, 255, 255, 0, "negative-zoom 1x1 lower centre");
    expect_px(out, 2, 1, GREY, GREY, GREY, 0, "negative-zoom 1x1 upper x edge");
    expect_px(out, 1, 2, GREY, GREY, GREY, 0, "negative-zoom 1x1 upper y edge");
    expect_px(out, 2, 2, GREY, GREY, GREY, 0, "negative-zoom 1x1 upper corner");

    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    data = pk_image(&p, MW_DRAW_IMAGE_RGBA8, 3.5f, 3.5f, 0.0f, -1.0f, -1.0f, 2, 2, WHITE, 16);
    memcpy(data, pixels, sizeof(pixels));
    run(c, &p, out);
    expect_px(out, 2, 2, 255, 0, 0, 0, "negative-zoom 2x2 pixel (0,0)");
    expect_px(out, 1, 2, 0, 255, 0, 0, "negative-zoom 2x2 pixel (1,0)");
    expect_px(out, 2, 1, 0, 0, 255, 0, "negative-zoom 2x2 pixel (0,1)");
    expect_px(out, 1, 1, 255, 255, 255, 0, "negative-zoom 2x2 pixel (1,1)");
    expect_px(out, 3, 2, GREY, GREY, GREY, 0, "negative-zoom 2x2 right edge");
    expect_px(out, 2, 3, GREY, GREY, GREY, 0, "negative-zoom 2x2 top edge");
    expect_px(out, 0, 1, GREY, GREY, GREY, 0, "negative-zoom 2x2 left of image");
    expect_px(out, 1, 0, GREY, GREY, GREY, 0, "negative-zoom 2x2 below image");

    /* A bitmap: bit 31 of the row word is its leftmost pixel. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_state1(&p, MW_ALPHA_TEST, 0);
    data = pk_image(&p, MW_DRAW_IMAGE_BITMAP, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f, 3, 1, YELLOW, 4);
    mw_put_be32(data, 0xa0000000U);
    run(c, &p, out);
    expect_px(out, 1, 1, 255, 255, 0, 0, "bitmap bit 0");
    expect_px(out, 2, 1, GREY, GREY, GREY, 0, "bitmap bit 1");
    expect_px(out, 3, 1, 255, 255, 0, 0, "bitmap bit 2");

    /* Depth data: written through the depth test, then tested against. */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_state1(&p, MW_DEPTH_TEST, 1);
    data = pk_image(&p, MW_DRAW_IMAGE_DEPTH, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 2, 1, RED, 8);
    mw_put_bef(data, 0.2f);
    mw_put_bef(data + 4, 0.8f);
    pk_full(&p, 0.0f, GREEN);
    run(c, &p, out);
    expect_px(out, 0, 0, 255, 0, 0, 0, "image depth 0.2 stays in front");
    expect_px(out, 1, 0, 0, 255, 0, 0, "image depth 0.8 is behind");
    expect_px(out, 2, 0, 0, 255, 0, 0, "outside the depth image");

    /* Depth 1.0 on a 24-bit attachment must clamp to 0xffffff, not round up to
     * 0x1000000 (which fails GL_LEQUAL against a 1.0 clear and wraps to 0 on
     * 3-byte storage). */
    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_state1(&p, MW_DEPTH_TEST, 1);
    pk_state1(&p, MW_DEPTH_FUNC, 0x203); /* GL_LEQUAL */
    data = pk_image(&p, MW_DRAW_IMAGE_RGBA8, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, WHITE, 4);
    memcpy(data, pixels, 4); /* red */
    data = pk_image(&p, MW_DRAW_IMAGE_DEPTH, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1, GREEN, 4);
    mw_put_bef(data, 1.0f);
    pk_state1(&p, MW_DEPTH_FUNC, 0x207); /* GL_ALWAYS */
    data = pk_image(&p, MW_DRAW_IMAGE_RGBA8, 2.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1, 1, WHITE, 4);
    data[0] = 255; data[1] = 255; data[2] = 0; data[3] = 255;
    run(c, &p, out);
    expect_px(out, 0, 0, 255, 0, 0, 0, "RGBA8 image at z=1 passes GL_LEQUAL");
    expect_px(out, 1, 0, 0, 255, 0, 0, "DEPTH image at z=1 passes GL_LEQUAL");
    expect_px(out, 2, 0, 255, 255, 0, 0, "RGBA8 image at z=1 with GL_ALWAYS");
    pk_init(&p);
    pk_state1(&p, MW_DEPTH_FUNC, 0x201); /* GL_LESS */
    pk_full(&p, 0.0f, BLUE);
    run(c, &p, out);
    expect_px(out, 0, 0, 0, 0, 255, 0, "z=1 RGBA8 depth did not wrap to 0");
    expect_px(out, 1, 0, 0, 0, 255, 0, "z=1 DEPTH depth did not wrap to 0");
    expect_px(out, 2, 0, 0, 0, 255, 0, "z=1 GL_ALWAYS depth did not wrap to 0");

    /* The stencil test and logic op apply to images too. */
    pk_init(&p);
    pk_clear(&p, 3 | 4, 0.0f, 1.0f, 0.0f);
    pk_state1(&p, MW_DEPTH_TEST, 0);
    pk_state1(&p, MW_STENCIL_TEST, 1);
    pk_state3(&p, MW_STENCIL_FUNC, 0x207, 3, 0xff);
    pk_state3(&p, MW_STENCIL_OP, MW_GL_KEEP, MW_GL_KEEP, MW_GL_REPLACE);
    {
        const uint32_t xor_op[2] = { 1, 0x1506 };

        pk_state(&p, MW_LOGIC_OP, 2, xor_op);
    }
    data = pk_image(&p, MW_DRAW_IMAGE_BITMAP, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1, 1, YELLOW, 4);
    mw_put_be32(data, 0x80000000U);
    run(c, &p, out);
    expect_px(out, 0, 0, 255, 0, 0, 0, "logic op on a bitmap");
    expect_px(out, 1, 0, 0, 255, 0, 0, "next to the bitmap");
    {
        uint32_t values[SIZE];

        read_stencil_row(c, 0, values);
        assert(values[0] == 3U && values[1] == 0U);
    }
    mw_host_destroy(c);
    printf("PASS: test_draw_image\n");
}

/* A 1x1 GL_COLOR_INDEX texture holding index 1. */
static void pk_index_texture(pk *p, uint32_t name)
{
    uint8_t *q = pk_begin(p, MW_TEXTURE_IMAGE_RAW, 56 + 4);

    mw_put_be32(q, name);
    mw_put_be32(q + 8, 0x1908);
    mw_put_be32(q + 12, 1);
    mw_put_be32(q + 16, 1);
    mw_put_be32(q + 20, MW_GL_COLOR_INDEX);
    mw_put_be32(q + 24, 0x1401);
    mw_put_be32(q + 28, 1);
    mw_put_be32(q + 52, 1);
    q[56] = 1;
}

/* Entries 0 and 1 of a palette: `target` names the table, `name` the
 * texture for GL_TEXTURE_2D. */
static void pk_palette(pk *p, uint32_t target, uint32_t name, const uint8_t rgba[8])
{
    uint8_t *q = pk_begin(p, MW_COLOR_TABLE, 28 + 8);

    mw_put_be32(q, target);
    mw_put_be32(q + 4, name);
    mw_put_be32(q + 8, 0x1908);
    mw_put_be32(q + 12, 2);
    mw_put_be32(q + 16, 0x1908);
    mw_put_be32(q + 20, 0x1401);
    mw_put_be32(q + 24, 8);
    memcpy(q + 28, rgba, 8);
}

static void palette_scene(mw_ctx *c, uint32_t shared, uint8_t out[SIZE * SIZE * 4])
{
    pk p;

    pk_init(&p);
    pk_clear(&p, 3, 0.5f, 0.5f, 0.5f);
    pk_state1(&p, MW_SHARED_PALETTE, shared);
    pk_stage(&p, 0, 9, 1, MW_GL_REPLACE);
    pk_quad(&p, -1.0f, -1.0f, 0.0f, 1.0f, 0.0f, WHITE, NULL);
    pk_stage(&p, 0, 10, 1, MW_GL_REPLACE);
    pk_quad(&p, 0.0f, -1.0f, 1.0f, 1.0f, 0.0f, WHITE, NULL);
    run(c, &p, out);
}

static void test_paletted_textures(void)
{
    static const uint8_t shared[8] = { 255, 0, 0, 255, 0, 255, 0, 255 };
    static const uint8_t own[8] = { 0, 0, 255, 255, 255, 255, 0, 255 };
    static const uint8_t own2[8] = { 0, 0, 0, 255, 255, 0, 255, 255 };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t out[SIZE * SIZE * 4];
    pk p;

    /* Both textures read the shared palette: index 1 is green. */
    pk_init(&p);
    pk_palette(&p, MW_GL_SHARED_TEXTURE_PALETTE, 0, shared);
    pk_index_texture(&p, 9);
    pk_filter(&p, 9, 0x2600, 0x2600);
    pk_index_texture(&p, 10);
    pk_filter(&p, 10, 0x2600, 0x2600);
    submit(c, &p);
    palette_scene(c, 0, out);
    expect_columns(out, 0, SIZE, 0, 255, 0, "shared palette");

    /* Texture 9 gets its own palette: index 1 is yellow there. */
    pk_init(&p);
    pk_palette(&p, MW_GL_TEXTURE_2D, 9, own);
    submit(c, &p);
    palette_scene(c, 0, out);
    expect_columns(out, 0, SIZE / 2, 255, 255, 0, "own palette");
    expect_columns(out, SIZE / 2, SIZE, 0, 255, 0, "texture without its own palette");

    /* GL_SHARED_TEXTURE_PALETTE_EXT overrides it, and gives it back. */
    palette_scene(c, 1, out);
    expect_columns(out, 0, SIZE, 0, 255, 0, "shared palette enabled");
    palette_scene(c, 0, out);
    expect_columns(out, 0, SIZE / 2, 255, 255, 0, "shared palette disabled again");

    /* A new own palette re-expands; a new shared one leaves it alone. */
    pk_init(&p);
    pk_palette(&p, MW_GL_TEXTURE_2D, 9, own2);
    pk_palette(&p, MW_GL_SHARED_TEXTURE_PALETTE, 0, own);
    submit(c, &p);
    palette_scene(c, 0, out);
    expect_columns(out, 0, SIZE / 2, 255, 0, 255, "replaced own palette");
    expect_columns(out, SIZE / 2, SIZE, 255, 255, 0, "replaced shared palette");
    mw_host_destroy(c);
    printf("PASS: test_paletted_textures\n");
}

static void pk_words(pk *p, uint32_t op, const uint32_t *words, uint32_t count)
{
    uint8_t *q = pk_begin(p, op, 4U * count);
    for (uint32_t i = 0; i < count; ++i)
        mw_put_be32(q + 4U * i, words[i]);
}

static void test_validate_v31(void)
{
    uint8_t b[12 + 4 * (MW_OBJECT_WORDS + MW_OBJECT_VERTEX_UNITS_WORDS + MW_VERTEX_UNITS + 1) + 4] = {0};
    uint32_t matrix[17] = {0};

    assert(state_ok(MW_VERTEX_BLEND, 2, (uint32_t[]){4, 1}));
    assert(!state_ok(MW_VERTEX_BLEND, 2, (uint32_t[]){0, 0}));
    assert(!state_ok(MW_VERTEX_BLEND, 2, (uint32_t[]){1, 2}));
    assert(!state_ok(MW_BLEND_MODELVIEW, 17, matrix));
    matrix[0] = 3;
    assert(state_ok(MW_BLEND_MODELVIEW, 17, matrix));
    matrix[0] = MW_PALETTE_MATRICES - 1;
    assert(state_ok(MW_PALETTE_MATRIX, 17, matrix));
    matrix[0]++;
    assert(!state_ok(MW_PALETTE_MATRIX, 17, matrix));
    matrix[0] = 1;
    matrix[16] = F(INFINITY);
    assert(!state_ok(MW_BLEND_MODELVIEW, 17, matrix));

    assert(command_ok(MW_TEXTURE_BORDER_COLOR, b, 20));
    mw_put_bef(b + 16, -0.25f);
    assert(!command_ok(MW_TEXTURE_BORDER_COLOR, b, 20));
    memset(b, 0, sizeof(b));
    assert(command_ok(MW_FRAMEBUFFER, b, 28));
    mw_put_be32(b + 16, 1);
    assert(!command_ok(MW_FRAMEBUFFER, b, 28)); /* window with a depth attachment */
    memset(b, 0, sizeof(b));
    mw_put_be32(b, 1);
    assert(command_ok(MW_RENDERBUFFER, b, 16)); /* delete */
    mw_put_be32(b + 4, 0x81a5);
    mw_put_be32(b + 8, 2);
    assert(!command_ok(MW_RENDERBUFFER, b, 16)); /* zero height */
    mw_put_be32(b + 12, 4);
    assert(command_ok(MW_RENDERBUFFER, b, 16));
    memset(b, 0, sizeof(b));
    mw_put_be32(b, 1);
    mw_put_be32(b + 4, 9);
    mw_put_be32(b + 20, 2);
    mw_put_be32(b + 24, 4);
    assert(command_ok(MW_FRAMEBUFFER, b, 28));
    mw_put_be32(b + 8, 1);
    assert(!command_ok(MW_FRAMEBUFFER, b, 28)); /* nonzero level */
    mw_put_be32(b + 8, 0);
    mw_put_be32(b + 12, 1);
    assert(!command_ok(MW_FRAMEBUFFER, b, 28)); /* cube face */
    mw_put_be32(b + 4, MW_GL_TEXTURE_CUBE_MAP);
    assert(command_ok(MW_GENERATE_MIPMAP, b, 8));
    mw_put_be32(b + 4, MW_GL_TEXTURE_3D);
    assert(!command_ok(MW_GENERATE_MIPMAP, b, 8));

    memset(b, 0, sizeof(b));
    mw_put_be32(b + 4, 1);
    mw_put_be32(b + 8, MW_LOWERED_UNITS | MW_LOWERED_EDGE_MASK);
    assert(command_ok(MW_DRAW_BLENDED, b, sizeof(b)));
    assert(!command_ok(MW_DRAW_BLENDED, b, sizeof(b) - 4U));
    b[sizeof(b) - 8U] = MW_PALETTE_MATRICES;
    assert(!command_ok(MW_DRAW_BLENDED, b, sizeof(b)));
    b[sizeof(b) - 8U] = 0;
    mw_put_bef(b + sizeof(b) - 12U, NAN);
    assert(!command_ok(MW_DRAW_BLENDED, b, sizeof(b)));
    printf("PASS: test_validate_v31\n");
}

static void pk_tex2d(pk *p, uint32_t name, uint32_t internal, uint32_t w, uint32_t h,
                     uint32_t color)
{
    uint8_t *q = pk_begin(p, MW_TEXTURE_IMAGE_RAW, 56 + w * h * 4U);

    mw_put_be32(q, name);
    mw_put_be32(q + 8, internal);
    mw_put_be32(q + 12, w);
    mw_put_be32(q + 16, h);
    mw_put_be32(q + 20, 0x1908);
    mw_put_be32(q + 24, 0x1401);
    mw_put_be32(q + 28, 4);
    mw_put_be32(q + 52, w * h * 4U);
    for (uint32_t i = 0; i < w * h; ++i)
        mw_put_be32(q + 56 + i * 4U, color);
}

static uint32_t read_pixel(mw_ctx *c, uint32_t format, uint32_t x, uint32_t y)
{
    uint8_t q[24], reply[4];
    uint32_t words[] = { MW_READ_PIXELS, format, x, y, 1, 1 }, bytes = 0;

    for (unsigned i = 0; i < 6; ++i)
        mw_put_be32(q + 4U * i, words[i]);
    assert(mw_host_request(c, q, sizeof(q), reply, sizeof(reply), &bytes) == MW_STATUS_OK);
    assert(bytes == sizeof(reply));
    return mw_be32(reply);
}

static void test_border_color(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    pk p;
    float tc[4][4];

    assert(c);
    pk_init(&p);
    pk_tex2d(&p, 1, 0x8058, 1, 1, 0xff0000ff);
    pk_filter(&p, 1, 0x2601, 0x2601);
    pk_param(&p, 1, MW_GL_TEXTURE_WRAP_S, MW_GL_CLAMP_TO_BORDER);
    pk_words(&p, MW_TEXTURE_BORDER_COLOR, (uint32_t[]){1, 0, 0, F(1), F(0.5f)}, 5);
    pk_stage(&p, 0, 1, 1, MW_GL_REPLACE);
    tc_const(tc, -1.0f, 0.5f, 0, 1);
    pk_quad(&p, -1, -1, 0, 1, 0, WHITE, tc);
    tc_const(tc, 0.0f, 0.5f, 0, 1);
    pk_quad(&p, 0, -1, 1, 1, 0, WHITE, tc);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 1, 1) == 0x0000ff80);
    assert(read_pixel(c, 0x1908, 6, 1) == 0x800080c0);

    pk_init(&p);
    pk_param(&p, 1, MW_GL_TEXTURE_WRAP_S, MW_GL_CLAMP);
    tc_const(tc, -1.0f, 0.5f, 0, 1);
    pk_quad(&p, -1, -1, 1, 1, 0, WHITE, tc);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 1, 1) == 0xff0000ff);

    /* A red border supplies luminance, not chroma. Test both a full border
     * fetch and a half border, half black texel at the linear filter edge. */
    pk_init(&p);
    pk_tex2d(&p, 2, 0x1909, 1, 1, 0x000000ff); /* GL_LUMINANCE */
    pk_filter(&p, 2, 0x2600, 0x2600);
    pk_param(&p, 2, MW_GL_TEXTURE_WRAP_S, MW_GL_CLAMP_TO_BORDER);
    pk_words(&p, MW_TEXTURE_BORDER_COLOR, (uint32_t[]){2, F(1), 0, 0, F(0.25f)}, 5);
    pk_stage(&p, 0, 2, 1, MW_GL_REPLACE);
    tc_const(tc, -1, 0.5f, 0, 1);
    pk_quad(&p, -1, -1, 0, 1, 0, WHITE, tc);
    pk_filter(&p, 2, 0x2601, 0x2601);
    tc_const(tc, 0, 0.5f, 0, 1);
    pk_quad(&p, 0, -1, 1, 1, 0, WHITE, tc);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 1, 1) == 0xffffffffU);
    assert(read_pixel(c, 0x1908, 6, 1) == 0x808080ffU);

    /* The 3D linear filter mixes across R. An intensity border supplies
     * both luminance and alpha from red before mixing with its black slice. */
    pk_init(&p);
    pk_words(&p, MW_TEXTURE_3D_IMAGE_RAW,
             (uint32_t[]){3, 0, 0x8049, 1, 1, 1, 0x1908, 0x1401, 4, 0x000000ff}, 10);
    pk_filter(&p, 3, 0x2601, 0x2601);
    pk_param(&p, 3, MW_GL_TEXTURE_WRAP_R, MW_GL_CLAMP_TO_BORDER);
    pk_words(&p, MW_TEXTURE_BORDER_COLOR, (uint32_t[]){3, F(1), 0, 0, F(0.25f)}, 5);
    pk_stage(&p, 0, 3, 3, MW_GL_REPLACE);
    tc_const(tc, 0.5f, 0.5f, 0, 1);
    pk_quad(&p, -1, -1, 1, 1, 0, WHITE, tc);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 1, 1) == 0x80808080U);
    mw_host_destroy(c);
    printf("PASS: test_border_color\n");
}

static void test_framebuffers(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    pk p;
    float tc[4][4];
    uint8_t out[SIZE * SIZE * 4];
    static const uint32_t window[7] = {0};

    assert(c);
    pk_init(&p);
    pk_clear(&p, 1, 1, 1, 0);
    pk_tex2d(&p, 7, 0x8058, 2, 2, 0);
    pk_words(&p, MW_FRAMEBUFFER, (uint32_t[]){1, 7, 0, 0, 0, 2, 2}, 7);
    pk_box(&p, MW_VIEWPORT, 0, 0, 2, 2);
    pk_state1(&p, MW_DEPTH_TEST, 1);
    pk_state1(&p, MW_DEPTH_FUNC, 0x0200); /* GL_NEVER: no depth attachment */
    pk_state1(&p, MW_STENCIL_TEST, 1);
    pk_state3(&p, MW_STENCIL_FUNC, 0x0200, 0, 0xff);
    pk_clear(&p, 1, 0, 0, 1);
    mw_put_be32(pk_image(&p, MW_DRAW_IMAGE_RGBA8, 0, 0, 0.5f, 1, 1, 1, 1, WHITE, 4),
                0xff0000ff);
    pk_words(&p, MW_TEXTURE_COPY, (uint32_t[]){8, 0, 0x8058, 0, 0, 0, 0, 2, 2, 1}, 10);
    run(c, &p, out);
    expect_px(out, 1, 1, 255, 255, 0, 0, "present uses the window while FBO is bound");
    assert(read_pixel(c, 0x1908, 0, 0) == 0xff0000ff);
    assert(read_pixel(c, 0x1908, 0, 1) == 0x0000ffff);
    assert(read_pixel(c, 0x1908, 2, 0) == 0);
    {
        uint8_t q[40], span[4];
        uint32_t words[] = { MW_BLIT, 8, 4, 0, 0, 1, 0, 0, 1, 1 }, bytes;

        for (unsigned i = 0; i < 10; ++i)
            mw_put_be32(q + 4U * i, words[i]);
        assert(mw_host_request(c, q, sizeof(q), span, sizeof(span), &bytes) == MW_STATUS_OK);
        assert(mw_be32(span) == 0xffff00ff);
        mw_put_be32(q, MW_CAPTURE);
        mw_put_be32(span, 0x00ff00ff);
        assert(mw_host_request(c, q, sizeof(q), span, sizeof(span), &bytes) == MW_STATUS_OK);
        assert(read_pixel(c, 0x1908, 0, 0) == 0xff0000ff);
        mw_put_be32(q, MW_BLIT);
        memset(span, 0, sizeof(span));
        assert(mw_host_request(c, q, sizeof(q), span, sizeof(span), &bytes) == MW_STATUS_OK);
        assert(mw_be32(span) == 0x00ff00ff);
    }

    pk_init(&p);
    pk_words(&p, MW_GENERATE_MIPMAP, (uint32_t[]){7, MW_GL_TEXTURE_2D}, 2);
    pk_words(&p, MW_FRAMEBUFFER, window, 7);
    pk_box(&p, MW_VIEWPORT, 0, 0, SIZE, SIZE);
    pk_state1(&p, MW_DEPTH_TEST, 0);
    pk_state1(&p, MW_STENCIL_TEST, 0);
    pk_filter(&p, 7, 0x2600, 0x2600);
    pk_filter(&p, 8, 0x2600, 0x2600);
    pk_stage(&p, 0, 7, 1, MW_GL_REPLACE);
    tc_const(tc, 0.25f, 0.25f, 0, 1);
    pk_quad(&p, -1, -1, 0, 0, 0, WHITE, tc);
    tc_const(tc, 0.25f, 0.75f, 0, 1);
    pk_quad(&p, -1, 0, 0, 1, 0, WHITE, tc);
    pk_param(&p, 7, MW_GL_TEXTURE_BASE_LEVEL, 1);
    pk_quad(&p, 0, -1, 1, 0, 0, WHITE, tc);
    pk_stage(&p, 0, 8, 1, MW_GL_REPLACE);
    tc_const(tc, 0.25f, 0.25f, 0, 1);
    pk_quad(&p, 0, 0, 1, 1, 0, WHITE, tc);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 1, 1) == 0xff0000ff);
    assert(read_pixel(c, 0x1908, 1, 6) == 0x0000ffff);
    assert(read_pixel(c, 0x1908, 6, 1) == 0x4000bfff);
    assert(read_pixel(c, 0x1908, 6, 6) == 0xff0000ff);

    for (unsigned bits = 16; bits <= 24; bits += 8) {
        pk_init(&p);
        pk_words(&p, MW_RENDERBUFFER, (uint32_t[]){7, 0x8058, 2, 2}, 4);
        pk_words(&p, MW_RENDERBUFFER, (uint32_t[]){9, bits == 16 ? 0x81a5U : 0x81a6U, 2, 2}, 4);
        pk_words(&p, MW_FRAMEBUFFER, (uint32_t[]){2, 7, 0, 0, 9, 2, 2}, 7);
        pk_box(&p, MW_VIEWPORT, 0, 0, 2, 2);
        pk_stage(&p, 0, 0, 0, MW_GL_REPLACE);
        pk_state1(&p, MW_DEPTH_TEST, 1);
        pk_state1(&p, MW_DEPTH_FUNC, 0x0201);
        pk_clear(&p, 3, 0, 0, 1);
        pk_full(&p, -0.5f, GREEN);
        pk_full(&p, 0.5f, RED);
        pk_words(&p, MW_FRAMEBUFFER, window, 7);
        pk_words(&p, MW_FRAMEBUFFER, (uint32_t[]){2, 7, 0, 0, 9, 2, 2}, 7);
        submit(c, &p);
        assert(read_pixel(c, 0x1908, 0, 0) == 0x00ff00ff);
        assert(read_pixel(c, 0x1902, 0, 0) == F(bits == 16 ? 16384.0f / 65535.0f :
                                                             4194304.0f / 16777215.0f));

        pk_init(&p);
        pk_words(&p, MW_FRAMEBUFFER, window, 7);
        pk_words(&p, MW_RENDERBUFFER, (uint32_t[]){9, 0, 0, 0}, 4);
        submit(c, &p);
    }
    /* The window's GL_NONE and larger viewport do not replace FBO state.
     * A subimage edit while the attachment stays bound preserves the
     * rasterized neighbours and updates only its rectangle. */
    pk_init(&p);
    pk_state1(&p, MW_DRAW_BUFFER, 0);
    pk_state1(&p, MW_DEPTH_TEST, 0);
    pk_box(&p, MW_VIEWPORT, 0, 0, SIZE, SIZE);
    pk_tex2d(&p, 17, 0x8050, 2, 2, 0);
    pk_words(&p, MW_FRAMEBUFFER, (uint32_t[]){1, 17, 0, 0, 0, 2, 2}, 7);
    pk_clear(&p, 1, 0.5f, 0, 0);
    pk_quad(&p, -1, -1, -0.75f, -0.75f, 0, BLUE, NULL);
    pk_words(&p, MW_TEXTURE_SUB_RAW,
             (uint32_t[]){17, 0, 1, 1, 1, 1, 0x1908, 0x1401, 4, 0, 0, 0, 0, 0, 4, 0x00ff00ff},
             16);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 0, 0) == 0x0000ffff);
    assert(read_pixel(c, 0x1908, 1, 0) == 0x7b0000ff);
    assert(read_pixel(c, 0x1908, 1, 1) == 0x00ff00ff);
    mw_host_destroy(c);
    printf("PASS: test_framebuffers\n");
}

static void test_rgb8_renderbuffer(void)
{
    static const uint32_t target[7] = {2, 1, 0, 0, 0, 2, 2};
    static const uint32_t window[7] = {0};
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    pk p;

    assert(c);
    pk_init(&p);
    pk_words(&p, MW_CLEAR, (uint32_t[]){1, 0, 0, F(1), 0, F(1)}, 6);
    pk_words(&p, MW_RENDERBUFFER, (uint32_t[]){1, 0x8051, 2, 2}, 4);
    pk_words(&p, MW_FRAMEBUFFER, target, 7);
    pk_box(&p, MW_VIEWPORT, 0, 0, 2, 2);
    submit(c, &p);
    /* Unwritten RGB is undefined; the missing alpha channel is still one. */
    assert((read_pixel(c, 0x1908, 0, 0) & 0xffU) == 0xffU);

    pk_init(&p);
    pk_words(&p, MW_CLEAR, (uint32_t[]){1, F(1), 0, 0, 0, F(1)}, 6);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 0, 0) == 0xff0000ffU);

    pk_init(&p);
    pk_state1(&p, MW_BLEND, 1);
    /* GL_DST_ALPHA, GL_ZERO for RGB; zero the alpha result. */
    pk_state(&p, MW_BLEND_FACTORS, 4, (uint32_t[]){0x0304, 0, 0, 0});
    pk_full(&p, 0, GREEN);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 0, 0) == 0x00ff00ffU);

    pk_init(&p);
    pk_state1(&p, MW_BLEND, 0);
    pk_state(&p, MW_LOGIC_OP, 2, (uint32_t[]){1, 0x1503}); /* GL_COPY */
    pk_full(&p, 0, (float[]){0, 0, 1, 0});
    pk_state(&p, MW_COLOR_MASK, 4, (uint32_t[]){1, 0, 0, 0});
    pk_words(&p, MW_CLEAR, (uint32_t[]){1, F(1), 0, 0, 0, F(1)}, 6);
    pk_words(&p, MW_FRAMEBUFFER, window, 7);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 0, 0) == 0x0000ff00U);

    pk_init(&p);
    pk_words(&p, MW_FRAMEBUFFER, target, 7);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 0, 0) == 0xff00ffffU);
    mw_host_destroy(c);
    printf("PASS: test_rgb8_renderbuffer\n");
}

static void test_framebuffer_textured_alpha(void)
{
    const uint32_t alpha_func[] = { 0x0204, F(0.5f) }; /* GL_GREATER */
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    pk p;
    float tc[4][4];

    assert(c);
    pk_init(&p);
    pk_tex2d(&p, 1, 0x8058, SIZE, SIZE, 0);
    pk_tex2d(&p, 2, 0x8058, 1, 1, 0xff0000ff);
    pk_tex2d(&p, 3, 0x8058, 1, 1, 0x00ff0000);
    pk_words(&p, MW_RENDERBUFFER, (uint32_t[]){1, 0x8058, SIZE, SIZE}, 4);
    for (uint32_t tex = 2; tex <= 3; ++tex) {
        pk_filter(&p, tex, 0x2600, 0x2600);
        pk_param(&p, tex, MW_GL_TEXTURE_WRAP_S, MW_GL_CLAMP);
        pk_param(&p, tex, MW_GL_TEXTURE_WRAP_T, MW_GL_CLAMP);
    }
    pk_state1(&p, MW_ALPHA_TEST, 1);
    pk_state(&p, MW_ALPHA_FUNC, 2, alpha_func);
    tc_const(tc, -0.5f, 1.5f, 0, 1);
    submit(c, &p);

    /* Neither the RGBA8 texture nor the RGBA8 renderbuffer has depth. */
    for (uint32_t kind = 1; kind <= 2; ++kind) {
        pk_init(&p);
        pk_words(&p, MW_FRAMEBUFFER, (uint32_t[]){kind, 1, 0, 0, 0, SIZE, SIZE}, 7);
        pk_clear(&p, 1, 0, 0, 1);
        pk_stage(&p, 0, 2, 1, MW_GL_REPLACE);
        pk_quad(&p, -1, -1, 0, 1, 0, WHITE, tc);
        pk_stage(&p, 0, 3, 1, MW_GL_REPLACE);
        pk_quad(&p, 0, -1, 1, 1, 0, WHITE, tc);
        submit(c, &p);
        assert(read_pixel(c, 0x1908, 1, 1) == 0xff0000ffU);
        assert(read_pixel(c, 0x1908, 6, 1) == 0x0000ffffU);
    }
    mw_host_destroy(c);
    printf("PASS: test_framebuffer_textured_alpha\n");
}

static void test_framebuffer_store_formats(void)
{
    static const float transparent_red[4] = { 1, 0, 0, 0 };
    static const float small_red[4] = { 0.012f, 0, 0, 0 }; /* 3/255 */
    static const uint8_t pixel[4] = { 3, 0, 0, 0 };
    static const uint8_t bitmap[1] = { 0x80 };
    MiniGLRasterPixels native = {
        .source = pixel, .x = 4, .y = 0, .z = 0.5,
        .width = 1, .height = 1, .stride = 4, .kind = MINIGL_PIXELS_RGBA8
    };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    pk p;
    uint8_t *vertices;

    assert(c);
    for (unsigned rgb5 = 0; rgb5 <= 1; ++rgb5) {
        uint32_t name = 7 + rgb5;

        pk_init(&p);
        pk_tex2d(&p, name, rgb5 ? 0x8050 : 0x8058, SIZE, SIZE, 0); /* RGB5 / RGBA8 */
        pk_words(&p, MW_FRAMEBUFFER, (uint32_t[]){1, name, 0, 0, 0, SIZE, SIZE}, 7);
        pk_box(&p, MW_VIEWPORT, 0, 0, SIZE, SIZE);
        pk_state1(&p, MW_BLEND, 0);
        pk_full(&p, 0, transparent_red);
        pk_state1(&p, MW_BLEND, 1);
        /* GL_DST_ALPHA, GL_ZERO for RGB; GL_ONE, GL_ZERO for alpha. */
        pk_state(&p, MW_BLEND_FACTORS, 4, (uint32_t[]){0x0304, 0, 1, 0});
        pk_full(&p, 0, GREEN);
        submit(c, &p);
        assert(read_pixel(c, 0x1908, 3, 2) == (rgb5 ? 0x00ff00ffU : 0x000000ffU));
    }

    /* Write red byte 3 via clear, wire images, and native images. Green
     * stays masked off. Each RGB5 store must round red back to zero. */
    pk_init(&p);
    pk_state1(&p, MW_BLEND, 0);
    pk_state(&p, MW_COLOR_MASK, 4, (uint32_t[]){1, 0, 1, 0});
    pk_clear(&p, 1, small_red[0], 0, 0);
    mw_put_be32(pk_image(&p, MW_DRAW_IMAGE_RGBA8, 2, 0, 0.5f, 1, 1, 1, 1, WHITE, 4),
                0x03000000);
    mw_put_be32(pk_image(&p, MW_DRAW_IMAGE_BITMAP, 3, 0, 0.5f, 1, 1, 1, 1, small_red, 4),
                0x80000000);
    submit(c, &p);
    assert(mw_ctx_draw_pixels_native(c, &native));
    native.source = bitmap;
    native.x = 5;
    native.stride = 1;
    native.color = 0x03000000;
    native.kind = MINIGL_PIXELS_BITMAP;
    assert(mw_ctx_draw_pixels_native(c, &native));

    pk_init(&p);
    pk_state1(&p, MW_BLEND, 1);
    pk_state(&p, MW_BLEND_FACTORS, 4, (uint32_t[]){1, 1, 1, 0}); /* RGB: add */
    vertices = p.b + p.len + 16; /* opcode header, primitive and count */
    pk_full(&p, 0, (float[]){small_red[0], 0, 0.032f, 0}); /* blue byte 8 */
    /* Two overlapping triangles in one draw. If conversion waits until
     * the end of the draw, the two red increments add up to a nonzero
     * RGB5 value. Blue advances one RGB5 step per fragment. */
    memcpy(vertices + 3 * MW_OBJECT_BYTES, vertices, 3 * MW_OBJECT_BYTES);
    submit(c, &p);
    for (unsigned x = 1; x <= 5; ++x)
        assert(read_pixel(c, 0x1908, x, 0) == 0x00ff10ff);

    pk_init(&p);
    pk_words(&p, MW_FRAMEBUFFER, (uint32_t[7]){0}, 7);
    pk_state1(&p, MW_BLEND, 0);
    pk_state(&p, MW_COLOR_MASK, 4, (uint32_t[]){1, 1, 1, 1});
    pk_full(&p, 0, small_red);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 3, 2) == 0x03000000);

    mw_host_destroy(c);
    printf("PASS: test_framebuffer_store_formats\n");
}

static void test_framebuffer_logic_precision(void)
{
    static const float source_color[4] = { 5.25f / 255.0f, 128.25f / 255.0f, 0, 0 };
    static const uint8_t pixel[] = { 5, 128, 0, 0 };
    static const uint8_t bitmap[] = { 0x80 };
    MiniGLRasterPixels native = {
        .source = pixel, .x = 4, .y = 0, .z = 0.5,
        .width = 1, .height = 1, .stride = 4, .kind = MINIGL_PIXELS_RGBA8
    };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    pk p;

    assert(c);
    pk_init(&p);
    pk_tex2d(&p, 1, 0x8050, SIZE, SIZE, 0); /* GL_RGB5 */
    pk_words(&p, MW_FRAMEBUFFER, (uint32_t[]){1, 1, 0, 0, 0, SIZE, SIZE}, 7);
    pk_clear(&p, 1, 0, 1, 0);
    pk_state(&p, MW_COLOR_MASK, 4, (uint32_t[]){1, 0, 1, 1});
    pk_state(&p, MW_LOGIC_OP, 2, (uint32_t[]){1, MW_GL_LOGIC_COPY});
    pk_full(&p, 0, source_color);
    submit(c, &p);
    assert(read_pixel(c, 0x1908, 1, 0) == 0x08ff00ffU);

    /* At each written pixel, XOR the same source red. Green is masked
     * and stays set; the untouched pixels still have the copied red. */
    pk_init(&p);
    pk_state(&p, MW_LOGIC_OP, 2, (uint32_t[]){1, 0x1506}); /* GL_XOR */
    pk_quad(&p, -1, -1, -0.5f, 1, 0, source_color, NULL);
    mw_put_be32(pk_image(&p, MW_DRAW_IMAGE_RGBA8, 2, 0, 0.5f, 1, 1, 1, 1, WHITE, 4),
                0x05800000);
    mw_put_be32(pk_image(&p, MW_DRAW_IMAGE_BITMAP, 3, 0, 0.5f, 1, 1, 1, 1, source_color, 4),
                0x80000000);
    submit(c, &p);
    assert(mw_ctx_draw_pixels_native(c, &native));
    native.source = bitmap;
    native.x = 5;
    native.stride = 1;
    native.color = 0x05800000;
    native.kind = MINIGL_PIXELS_BITMAP;
    assert(mw_ctx_draw_pixels_native(c, &native));
    for (unsigned x = 0; x <= 5; ++x)
        assert(read_pixel(c, 0x1908, x, 0) == 0x00ff00ffU);
    assert(read_pixel(c, 0x1908, 6, 0) == 0x08ff00ffU);

    /* Mixed-width luminance and alpha use independent integers. ALPHA4
     * also keeps its implicit white RGB through the logic operation. */
    for (unsigned alpha_only = 0; alpha_only <= 1; ++alpha_only) {
        const float color[] = { 3.25f / 255.0f, 1, 0, (alpha_only ? 9.25f : 50.25f) / 255.0f };
        uint32_t name = 2 + alpha_only;

        pk_init(&p);
        pk_tex2d(&p, name, alpha_only ? 0x803b : 0x8044, SIZE, SIZE, 0);
        pk_words(&p, MW_FRAMEBUFFER, (uint32_t[]){1, name, 0, 0, 0, SIZE, SIZE}, 7);
        pk_state(&p, MW_COLOR_MASK, 4, (uint32_t[]){1, 1, 1, 1});
        pk_state(&p, MW_LOGIC_OP, 2, (uint32_t[]){1, MW_GL_LOGIC_COPY});
        pk_full(&p, 0, color);
        submit(c, &p);
        assert(read_pixel(c, 0x1908, 1, 1) == (alpha_only ? 0xffffff11U : 0x04040455U));

        pk_init(&p);
        pk_state(&p, MW_LOGIC_OP, 2, (uint32_t[]){1, 0x1506});
        pk_full(&p, 0, color);
        submit(c, &p);
        assert(read_pixel(c, 0x1908, 1, 1) == (alpha_only ? 0xffffff00U : 0x00000000U));
    }
    mw_host_destroy(c);
    printf("PASS: test_framebuffer_logic_precision\n");
}

static void pk_blended_point(pk *p, int palette, float w0, float w1)
{
    uint8_t *v = pk_begin(p, MW_DRAW_BLENDED, 12U + 4U * (MW_OBJECT_WORDS + 5U));
    mw_put_be32(v + 4, 1);
    v += 12;
    mw_put_bef(v + 0, -0.5f);
    mw_put_bef(v + 4, -0.25f);
    mw_put_bef(v + 12, 1.0f);
    for (unsigned i = 4U; i < 8U; ++i)
        mw_put_bef(v + 4U * i, 1.0f);
    mw_put_bef(v + 44, 1.0f);
    mw_put_bef(v + 60, 1.0f);
    mw_put_bef(v + 72, 1.0f);
    mw_put_bef(v + 76, w0);
    mw_put_bef(v + 80, w1);
    if (palette)
        mw_put_be32(v + 92, 0x1f030000);
}

static void test_blended_draw(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t out[SIZE * SIZE * 4];
    pk p;
    uint32_t first[17] = {0}, second[17] = {0}, light[26] = {0};
    float expected = 0.25f * 0.5f + 0.75f * 0.25f;

    assert(c);
    /* Unit 0 translates X by 0.5 and scales Z by 2; unit 1 translates
     * X by 1.25, Y by 0.5 and scales Z by 4. The blended (X,Y) is (0.5625,
     * 0.125), so the point lands at (6,4). Diffuse lighting sees a normal
     * with Z = .25/2 + .75/4, not the position's weighted Z scale. */
    first[1] = first[6] = first[16] = F(1);
    first[11] = F(2);
    first[13] = F(0.5f);
    second[1] = second[6] = second[16] = F(1);
    second[11] = F(4);
    second[13] = F(1.25f);
    second[14] = F(0.5f);
    light[1] = 1;
    light[6] = light[7] = light[8] = light[9] = F(1);
    light[16] = F(1);
    light[22] = F(180);
    light[23] = F(1);
    pk_init(&p);
    pk_state(&p, MW_LIGHT, 26, light);
    pk_state(&p, MW_LIGHT_MODEL, 6, (uint32_t[]){0, 0, 0, 0, 0, 0});
    pk_state(&p, MW_MATERIAL, 18, (uint32_t[]){0, 0, 0, 0, 0, F(0.8f), F(0.8f), F(0.8f), F(1),
                                              0, 0, 0, 0, 0, 0, 0, 0, 0});
    pk_state1(&p, MW_LIGHTING, 1);
    pk_state(&p, MW_MODELVIEW, 16, first + 1);
    second[0] = 1;
    pk_state(&p, MW_BLEND_MODELVIEW, 17, second);
    pk_state(&p, MW_VERTEX_BLEND, 2, (uint32_t[]){2, 0});
    pk_clear(&p, 1, 0, 0, 0);
    pk_blended_point(&p, 0, 0.25f, 0.75f);
    run(c, &p, out);
    int gray = (int)(0.8f * expected * 255.0f + 0.5f);
    expect_px(out, 6, 4, gray, gray, gray, 1, "two modelview matrices");
    expect_px(out, 4, 3, 0, 0, 0, 0, "unblended point location");

    pk_init(&p);
    first[0] = 31;
    second[0] = 3;
    pk_state(&p, MW_PALETTE_MATRIX, 17, first);
    pk_state(&p, MW_PALETTE_MATRIX, 17, second);
    pk_state(&p, MW_VERTEX_BLEND, 2, (uint32_t[]){2, 1});
    pk_clear(&p, 1, 0, 0, 0);
    pk_blended_point(&p, 1, 0.25f, 0.75f);
    run(c, &p, out);
    expect_px(out, 6, 4, gray, gray, gray, 1, "two palette indices in wire byte order");

    /* Two identity modelviews and two unit weights give (-1, -.5, 0, 2).
     * The same Cartesian point is at the centre of a 15-degree spot.
     * Using the undivided eye coordinates puts it outside the cone. */
    memset(first, 0, sizeof(first));
    first[0] = 1;
    first[1] = first[6] = first[11] = first[16] = F(1);
    light[14] = F(-0.5f);
    light[15] = F(-0.25f);
    light[17] = F(1.0f);
    light[20] = F(-1.0f);
    light[22] = F(15.0f);
    pk_init(&p);
    pk_state(&p, MW_LIGHT, 26, light);
    pk_state(&p, MW_MODELVIEW, 16, first + 1);
    pk_state(&p, MW_BLEND_MODELVIEW, 17, first);
    pk_state(&p, MW_VERTEX_BLEND, 2, (uint32_t[]){2, 0});
    pk_state1(&p, MW_NORMALIZE, 1);
    pk_clear(&p, 1, 0, 0, 0);
    pk_blended_point(&p, 0, 1.0f, 1.0f);
    run(c, &p, out);
    expect_px(out, 1, 3, 204, 204, 204, 1, "spotlight uses Cartesian blended position");
    mw_host_destroy(c);
    printf("PASS: test_blended_draw\n");
}

int main(void)
{
    test_limits_request();
    test_validate_state_keys();
    test_validate_opcodes();
    test_clip_planes();
    test_stencil();
    test_logic_op();
    test_polygon_stipple();
    test_solid_spans();
    test_accumulation();
    test_texture_3d();
    test_draw_image();
    test_paletted_textures();
    test_validate_v31();
    test_border_color();
    test_framebuffers();
    test_rgb8_renderbuffer();
    test_framebuffer_textured_alpha();
    test_framebuffer_store_formats();
    test_framebuffer_logic_precision();
    test_blended_draw();
    printf("All MiniGL feature tests PASSED!\n");
    return 0;
}
