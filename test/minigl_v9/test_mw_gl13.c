/*
 * GL 1.3 texturing over wire v9: validation of the new words, decoding of
 * texture units 2..5, packed pixel formats, and CPU rasterizer pixels for
 * every feature family (units, combiner, cube maps, texgen, sampler state,
 * secondary colour).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mw_parse.h"
#include "mw_ctx.h"
#include "mw_host.h"
#include "mw_types.h"
#include "mw_draw.h"
#include "mw_texture.h"
#include "minigl_raster.h"

#define SIZE 8

/* ------------------------------------------------------------------ */
/* Packet builder                                                      */

typedef struct {
    uint8_t b[4096];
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

static void pk_clear(pk *p, float r, float g, float b)
{
    uint8_t *q = pk_begin(p, MW_CLEAR, 24);

    mw_put_be32(q, 3);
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

static void pk_nearest(pk *p, uint32_t name)
{
    pk_param(p, name, 0x2801, 0x2600);
    pk_param(p, name, 0x2800, 0x2600);
}

static void image_words(uint8_t *r, uint32_t level, uint32_t w, uint32_t h,
                        uint32_t format, uint32_t type, uint32_t src_bytes)
{
    mw_put_be32(r, level);
    mw_put_be32(r + 4, 0x1908);
    mw_put_be32(r + 8, w);
    mw_put_be32(r + 12, h);
    mw_put_be32(r + 16, format);
    mw_put_be32(r + 20, type);
    mw_put_be32(r + 24, 1);
    mw_put_be32(r + 48, src_bytes);
}

static void pk_image_internal(pk *p, uint32_t name, uint32_t level, uint32_t w, uint32_t h,
                              uint32_t internal, const uint8_t *rgba)
{
    uint32_t bytes = w * h * 4;
    uint8_t *q = pk_begin(p, MW_TEXTURE_IMAGE_RAW, 56 + bytes);

    mw_put_be32(q, name);
    image_words(q + 4, level, w, h, 0x1908, 0x1401, bytes);
    mw_put_be32(q + 8, internal);
    memcpy(q + 56, rgba, bytes);
}

static void pk_image(pk *p, uint32_t name, uint32_t level, uint32_t w, uint32_t h,
                     const uint8_t *rgba)
{
    pk_image_internal(p, name, level, w, h, 0x1908U, rgba);
}

static void pk_cube_image(pk *p, uint32_t name, uint32_t face, uint32_t w, uint32_t h,
                          uint32_t internal, const uint8_t *rgba)
{
    uint32_t bytes = w * h * 4;
    uint8_t *q = pk_begin(p, MW_TEXTURE_CUBE_IMAGE_RAW, 60 + bytes);

    mw_put_be32(q, name);
    mw_put_be32(q + 4, face);
    image_words(q + 8, 0, w, h, 0x1908, 0x1401, bytes);
    mw_put_be32(q + 12, internal);
    memcpy(q + 60, rgba, bytes);
}

/* A name with level 0 of w by h texels of one colour. */
static void pk_fill(pk *p, uint32_t name, uint32_t level, uint32_t w, uint32_t h,
                    uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    static uint8_t buf[64 * 64 * 4];
    uint32_t i;

    assert(w * h * 4 <= sizeof(buf));
    for (i = 0; i < w * h; ++i) {
        buf[i * 4] = r;
        buf[i * 4 + 1] = g;
        buf[i * 4 + 2] = b;
        buf[i * 4 + 3] = a;
    }
    pk_image(p, name, level, w, h, buf);
}

/* An image of an exact external format and type, such as BGRA bytes. */
static void pk_image_type(pk *p, uint32_t name, uint32_t level, uint32_t w, uint32_t h,
                          uint32_t internal, uint32_t format, uint32_t type,
                          const uint8_t *pixels, uint32_t bytes)
{
    uint8_t *q = pk_begin(p, MW_TEXTURE_IMAGE_RAW, 56 + bytes);

    mw_put_be32(q, name);
    image_words(q + 4, level, w, h, format, type, bytes);
    mw_put_be32(q + 8, internal);
    memcpy(q + 56, pixels, bytes);
}

static void pk_solid(pk *p, uint32_t name, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    pk_fill(p, name, 0, 1, 1, r, g, b, a);
    pk_nearest(p, name);
}

static void pk_stage(pk *p, uint32_t unit, uint32_t name, uint32_t target, uint32_t env)
{
    uint32_t w[4];

    w[0] = unit;
    w[1] = name;
    w[2] = target;
    w[3] = env;
    pk_state(p, MW_TEXTURE_STAGE, 4, w);
}

static void pk_env_color(pk *p, uint32_t unit, float r, float g, float b, float a)
{
    uint32_t w[5];

    w[0] = unit;
    w[1] = F(r);
    w[2] = F(g);
    w[3] = F(b);
    w[4] = F(a);
    pk_state(p, MW_TEXTURE_ENV_COLOR, 5, w);
}

typedef struct {
    uint32_t rgb, alpha;
    uint32_t src_rgb[3], src_alpha[3];
    uint32_t op_rgb[3], op_alpha[3];
    float rgb_scale, alpha_scale;
} combine;

static void combine_init(combine *c)
{
    int i;

    memset(c, 0, sizeof(*c));
    c->rgb = c->alpha = MW_GL_MODULATE;
    c->src_rgb[0] = c->src_alpha[0] = 0x1702; /* GL_TEXTURE */
    c->src_rgb[1] = c->src_alpha[1] = MW_GL_PREVIOUS;
    c->src_rgb[2] = c->src_alpha[2] = MW_GL_CONSTANT;
    for (i = 0; i < 3; ++i) {
        c->op_rgb[i] = MW_GL_SRC_COLOR;
        c->op_alpha[i] = MW_GL_SRC_ALPHA;
    }
    c->rgb_scale = c->alpha_scale = 1.0f;
}

static void combine_words(uint32_t *w, uint32_t unit, const combine *c)
{
    int i;

    w[0] = unit;
    w[1] = c->rgb;
    w[2] = c->alpha;
    for (i = 0; i < 3; ++i) {
        w[3 + i] = c->src_rgb[i];
        w[6 + i] = c->src_alpha[i];
        w[9 + i] = c->op_rgb[i];
        w[12 + i] = c->op_alpha[i];
    }
    w[15] = F(c->rgb_scale);
    w[16] = F(c->alpha_scale);
}

static void pk_combine(pk *p, uint32_t unit, const combine *c)
{
    uint32_t w[17];

    combine_words(w, unit, c);
    pk_state(p, MW_TEXTURE_COMBINE, 17, w);
}

/* Per-unit texture coordinates of a quad: fmt 0 absent, 1 S,T, 2 S,T,R,Q. */
typedef struct {
    int fmt;
    float c[4][4];
} utc;

static void utc_const(utc *u, int fmt, float s, float t, float r, float q)
{
    int i;

    u->fmt = fmt;
    for (i = 0; i < 4; ++i) {
        u->c[i][0] = s;
        u->c[i][1] = t;
        u->c[i][2] = r;
        u->c[i][3] = q;
    }
}

/* S runs s0 to s1 along x, T runs t0 to t1 along y. */
static void utc_ramp(utc *u, float s0, float s1, float t0, float t1)
{
    utc_const(u, 1, 0, 0, 0, 1);
    u->c[0][0] = s0; u->c[0][1] = t0;
    u->c[1][0] = s1; u->c[1][1] = t0;
    u->c[2][0] = s1; u->c[2][1] = t1;
    u->c[3][0] = s0; u->c[3][1] = t1;
}

static const float corner_xy[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
static const int tri_corner[6] = { 0, 1, 2, 0, 2, 3 };

static uint32_t field_words(int fmt)
{
    return fmt == 1 ? 2U : fmt == 2 ? 4U : 0U;
}

static uint32_t quad_format(const utc *u)
{
    uint32_t f = 1U << MW_PACK_POSITION;
    unsigned unit;

    f |= (uint32_t)u[0].fmt << MW_PACK_TEX0;
    f |= (uint32_t)u[1].fmt << MW_PACK_TEX1;
    for (unit = 2; unit < 6; ++unit)
        f |= (uint32_t)u[unit].fmt << (MW_PACK_TEX2 + 2 * (unit - 2));
    return f;
}

/* Two triangles covering the target at depth z with a constant colour and
 * normal. */
static void pk_quad_rgba_at(pk *p, const utc *u, float z, const float normal[3],
                            const float rgba[4], const float xy[4][2]);

static void pk_quad_rgba(pk *p, const utc *u, float z, const float normal[3],
                         const float rgba[4])
{
    pk_quad_rgba_at(p, u, z, normal, rgba, corner_xy);
}

/* The same quad with its corners at xy (normalised device coordinates, in
 * corner_xy's order). */
static void pk_quad_rgba_at(pk *p, const utc *u, float z, const float normal[3],
                            const float rgba[4], const float xy[4][2])
{
    uint32_t format = quad_format(u);
    uint32_t consts = 4 + (u[0].fmt ? 0 : 4) + (u[1].fmt ? 0 : 4) + 3;
    uint32_t words = 3, i, k;
    unsigned unit;
    uint8_t *q;

    for (unit = 0; unit < 6; ++unit)
        words += field_words(u[unit].fmt);
    q = pk_begin(p, MW_DRAW_PACKED, 12 + 4 * (consts + 6 * words));
    mw_put_be32(q, 4);
    mw_put_be32(q + 4, 6);
    mw_put_be32(q + 8, format);
    q += 12;
    for (i = 0; i < 4; ++i, q += 4)
        mw_put_bef(q, rgba[i]);
    if (!u[0].fmt)
        for (i = 0; i < 4; ++i, q += 4)
            mw_put_bef(q, i == 3 ? 1.0f : 0.0f);
    if (!u[1].fmt)
        for (i = 0; i < 4; ++i, q += 4)
            mw_put_bef(q, i == 3 ? 1.0f : 0.0f);
    for (i = 0; i < 3; ++i, q += 4)
        mw_put_bef(q, normal[i]);
    for (k = 0; k < 6; ++k) {
        int corner = tri_corner[k];

        mw_put_bef(q, xy[corner][0]);
        mw_put_bef(q + 4, xy[corner][1]);
        mw_put_bef(q + 8, z);
        q += 12;
        for (unit = 0; unit < 6; ++unit) {
            uint32_t n = field_words(u[unit].fmt);

            for (i = 0; i < n; ++i, q += 4)
                mw_put_bef(q, u[unit].c[corner][i]);
        }
    }
}

static void pk_quad(pk *p, const utc *u, float z, const float normal[3])
{
    static const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

    pk_quad_rgba(p, u, z, normal, white);
}

static const float normal_z[3] = { 0.0f, 0.0f, 1.0f };

static void scene_begin(pk *p)
{
    pk_init(p);
    pk_clear(p, 0.5f, 0.5f, 0.5f);
}

static void run(mw_ctx *c, pk *p, uint8_t out[SIZE * SIZE * 4])
{
    uint32_t bytes;

    pk_begin(p, MW_PRESENT, 0);
    bytes = pk_end(p);
    assert(mw_host_submit(c, p->b, bytes) == MW_STATUS_OK);
    assert(mw_host_readback_rgba8(c, out, SIZE * SIZE * 4) == MW_STATUS_OK);
}

static void expect_px(const uint8_t *out, int x, int y, int r, int g, int b, int tol,
                      const char *what)
{
    const uint8_t *px = out + ((size_t)y * SIZE + (size_t)x) * 4;

    if (abs(px[0] - r) > tol || abs(px[1] - g) > tol || abs(px[2] - b) > tol) {
        fprintf(stderr, "%s: pixel (%d,%d) is (%d,%d,%d), expected (%d,%d,%d)\n",
                what, x, y, px[0], px[1], px[2], r, g, b);
        abort();
    }
}

/* ------------------------------------------------------------------ */
/* MW_FEATURES                                                         */

static void test_features_request(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    uint8_t request[8] = { 0 };
    uint8_t reply[32];
    uint32_t reply_bytes = 0;

    assert(c != NULL);
    mw_put_be32(request, MW_FEATURES);
    assert(mw_host_request(c, request, 4, reply, sizeof(reply), &reply_bytes) == MW_STATUS_OK);
    assert(reply_bytes == MW_FEATURES_REPLY_BYTES);
    assert(mw_be32(reply) == (MW_FEATURE_GL13 | MW_FEATURE_CLIP_PLANES | MW_FEATURE_STENCIL |
                              MW_FEATURE_LOGIC_OP | MW_FEATURE_STIPPLE | MW_FEATURE_ACCUM |
                              MW_FEATURE_TEXTURE_3D | MW_FEATURE_DRAW_IMAGE |
                              MW_FEATURE_PALETTED | MW_FEATURE_BORDER_COLOR |
                              MW_FEATURE_VERTEX_BLEND | MW_FEATURE_FRAMEBUFFER |
                              MW_FEATURE_RGB_RENDERBUFFER));
    assert(mw_be32(reply + 4) == 6);
    assert(mw_be32(reply + 8) == 256);
    assert(mw_bef(reply + 12) == 16.0f);
    assert(mw_bef(reply + 16) == 8.0f);

    /* The request is the id alone. */
    assert(mw_host_request(c, request, 8, reply, sizeof(reply), &reply_bytes) == MW_STATUS_INVALID);
    assert(mw_host_request(c, request, 4, reply, 16, &reply_bytes) == MW_STATUS_CAPACITY);
    mw_host_destroy(c);
    printf("PASS: test_features_request\n");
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

static int param_ok(uint32_t pname, uint32_t value)
{
    static pk p;

    pk_init(&p);
    pk_param(&p, 1, pname, value);
    return mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_OK;
}

static void test_validate_stage_and_state(void)
{
    uint32_t w[41];
    combine c;

    /* MW_TEXTURE_STAGE: unit 0..5, target 0/1/2/3 (3 is GL_TEXTURE_3D),
     * combine accepted. */
    w[0] = 5; w[1] = 1; w[2] = 2; w[3] = MW_GL_COMBINE;
    assert(state_ok(MW_TEXTURE_STAGE, 4, w));
    w[0] = 6;
    assert(!state_ok(MW_TEXTURE_STAGE, 4, w));
    w[0] = 5; w[2] = 3;
    assert(state_ok(MW_TEXTURE_STAGE, 4, w));
    w[2] = 4;
    assert(!state_ok(MW_TEXTURE_STAGE, 4, w));
    w[2] = 1; w[3] = 0x1234;
    assert(!state_ok(MW_TEXTURE_STAGE, 4, w));

    /* MW_TEXTURE_COMBINE */
    combine_init(&c);
    combine_words(w, 1, &c);
    assert(state_ok(MW_TEXTURE_COMBINE, 17, w));
    combine_words(w, 6, &c);
    assert(!state_ok(MW_TEXTURE_COMBINE, 17, w));
    c.rgb = MW_GL_DOT3_RGB;
    combine_words(w, 1, &c);
    assert(state_ok(MW_TEXTURE_COMBINE, 17, w));
    c.rgb = MW_GL_DOT3_RGB_EXT;
    combine_words(w, 1, &c);
    assert(state_ok(MW_TEXTURE_COMBINE, 17, w));
    c.rgb = MW_GL_MODULATE_ADD_ATI;
    c.alpha = MW_GL_MODULATE_SUBTRACT_ATI;
    combine_words(w, 1, &c);
    assert(state_ok(MW_TEXTURE_COMBINE, 17, w));
    /* Dot3 is an RGB mode only. */
    c.alpha = MW_GL_DOT3_RGB;
    combine_words(w, 1, &c);
    assert(!state_ok(MW_TEXTURE_COMBINE, 17, w));
    combine_init(&c);
    c.src_rgb[1] = 0x84c5; /* GL_TEXTURE5 */
    combine_words(w, 1, &c);
    assert(state_ok(MW_TEXTURE_COMBINE, 17, w));
    c.src_rgb[1] = 0x84c6; /* no unit 6 */
    combine_words(w, 1, &c);
    assert(!state_ok(MW_TEXTURE_COMBINE, 17, w));
    combine_init(&c);
    c.op_alpha[0] = MW_GL_SRC_COLOR; /* colour operand on alpha */
    combine_words(w, 1, &c);
    assert(!state_ok(MW_TEXTURE_COMBINE, 17, w));
    combine_init(&c);
    c.rgb_scale = 4.0f;
    combine_words(w, 1, &c);
    assert(state_ok(MW_TEXTURE_COMBINE, 17, w));
    c.rgb_scale = 3.0f;
    combine_words(w, 1, &c);
    assert(!state_ok(MW_TEXTURE_COMBINE, 17, w));
    c.rgb_scale = 1.0f;
    c.alpha_scale = NAN;
    combine_words(w, 1, &c);
    assert(!state_ok(MW_TEXTURE_COMBINE, 17, w));

    /* MW_TEXTURE_LOD_BIAS: unit and an f32 within the reported bias. */
    w[0] = 3; w[1] = F(-2.5f);
    assert(state_ok(MW_TEXTURE_LOD_BIAS, 2, w));
    w[1] = F(8.0f);
    assert(state_ok(MW_TEXTURE_LOD_BIAS, 2, w));
    w[1] = F(16.0f);
    assert(state_ok(MW_TEXTURE_LOD_BIAS, 2, w));
    w[1] = F(16.5f);
    assert(!state_ok(MW_TEXTURE_LOD_BIAS, 2, w));
    w[1] = F(NAN);
    assert(!state_ok(MW_TEXTURE_LOD_BIAS, 2, w));
    w[1] = F(1.0f); w[0] = 6;
    assert(!state_ok(MW_TEXTURE_LOD_BIAS, 2, w));

    /* MW_TEXTURE_MATRIX_UNIT */
    memset(w, 0, sizeof(w));
    w[0] = 5;
    assert(state_ok(MW_TEXTURE_MATRIX_UNIT, 17, w));
    w[0] = 6;
    assert(!state_ok(MW_TEXTURE_MATRIX_UNIT, 17, w));
    w[0] = 2; w[9] = F(INFINITY);
    assert(!state_ok(MW_TEXTURE_MATRIX_UNIT, 17, w));

    /* MW_TEXGEN_UNIT: S and T take sphere map, S, T and R the cube maps. */
    memset(w, 0, sizeof(w));
    w[0] = 4;
    w[5] = w[6] = w[7] = w[8] = MW_GL_EYE_LINEAR;
    assert(state_ok(MW_TEXGEN_UNIT, 41, w));
    w[5] = MW_GL_SPHERE_MAP; w[6] = MW_GL_SPHERE_MAP;
    w[7] = MW_GL_NORMAL_MAP;
    assert(state_ok(MW_TEXGEN_UNIT, 41, w));
    w[7] = MW_GL_REFLECTION_MAP;
    assert(state_ok(MW_TEXGEN_UNIT, 41, w));
    w[7] = MW_GL_SPHERE_MAP;
    assert(!state_ok(MW_TEXGEN_UNIT, 41, w));
    w[7] = MW_GL_EYE_LINEAR;
    w[8] = MW_GL_NORMAL_MAP;
    assert(!state_ok(MW_TEXGEN_UNIT, 41, w));
    w[8] = MW_GL_OBJECT_LINEAR;
    w[1] = 2;
    assert(!state_ok(MW_TEXGEN_UNIT, 41, w));
    w[1] = 1; w[0] = 6;
    assert(!state_ok(MW_TEXGEN_UNIT, 41, w));
    w[0] = 0; w[30] = F(NAN);
    assert(!state_ok(MW_TEXGEN_UNIT, 41, w));

    /* Colour control and current coordinates. */
    w[0] = MW_GL_SINGLE_COLOR;
    assert(state_ok(MW_LIGHT_MODEL_COLOR_CONTROL, 1, w));
    w[0] = MW_GL_SEPARATE_SPECULAR_COLOR;
    assert(state_ok(MW_LIGHT_MODEL_COLOR_CONTROL, 1, w));
    w[0] = 0x1234;
    assert(!state_ok(MW_LIGHT_MODEL_COLOR_CONTROL, 1, w));
    w[0] = 5; w[1] = F(0.0f); w[2] = F(1.0f); w[3] = F(2.0f); w[4] = F(1.0f);
    assert(state_ok(MW_TEXCOORD_CURRENT, 5, w));
    w[0] = 6;
    assert(!state_ok(MW_TEXCOORD_CURRENT, 5, w));
    w[0] = 5; w[3] = F(NAN);
    assert(!state_ok(MW_TEXCOORD_CURRENT, 5, w));

    /* Keys past 56 stay invalid. */
    w[0] = 0;
    assert(!state_ok(57, 1, w));

    printf("PASS: test_validate_stage_and_state\n");
}

static void test_validate_texture_params(void)
{
    assert(param_ok(MW_GL_TEXTURE_WRAP_S, MW_GL_MIRRORED_REPEAT));
    assert(param_ok(MW_GL_TEXTURE_WRAP_T, MW_GL_CLAMP_TO_BORDER));
    assert(param_ok(MW_GL_TEXTURE_WRAP_R, MW_GL_CLAMP_TO_EDGE));
    assert(param_ok(MW_GL_TEXTURE_WRAP_S, MW_GL_CLAMP));
    assert(!param_ok(MW_GL_TEXTURE_WRAP_R, 0x1234));
    assert(param_ok(MW_GL_TEXTURE_BASE_LEVEL, 3));
    assert(param_ok(MW_GL_TEXTURE_MAX_LEVEL, 1000));
    assert(!param_ok(MW_GL_TEXTURE_MAX_LEVEL, 1001));
    assert(param_ok(MW_GL_TEXTURE_MIN_LOD, F(-3.5f)));
    assert(param_ok(MW_GL_TEXTURE_MAX_LOD, F(1000.0f)));
    assert(param_ok(MW_GL_TEXTURE_MAX_LOD, F(1.0e30f)));
    assert(param_ok(MW_GL_TEXTURE_MIN_LOD, F(-1.0e30f)));
    assert(!param_ok(MW_GL_TEXTURE_MAX_LOD, F(INFINITY)));
    assert(!param_ok(MW_GL_TEXTURE_MIN_LOD, F(NAN)));
    assert(param_ok(MW_GL_TEXTURE_MAX_ANISOTROPY, F(1.0f)));
    assert(param_ok(MW_GL_TEXTURE_MAX_ANISOTROPY, F(4.0f)));
    assert(!param_ok(MW_GL_TEXTURE_MAX_ANISOTROPY, F(0.5f)));
    assert(param_ok(MW_GL_TEXTURE_MAX_ANISOTROPY, F(16.0f)));
    assert(!param_ok(MW_GL_TEXTURE_MAX_ANISOTROPY, F(16.5f)));
    /* The value word is a float bit pattern, not an integer. */
    assert(!param_ok(MW_GL_TEXTURE_MAX_ANISOTROPY, 2));
    printf("PASS: test_validate_texture_params\n");
}

static int image_valid(uint32_t format, uint32_t type, uint32_t src_bytes)
{
    static pk p;
    uint8_t *q;

    pk_init(&p);
    q = pk_begin(&p, MW_TEXTURE_IMAGE_RAW, 56 + ((src_bytes + 3) & ~3U));
    mw_put_be32(q, 1);
    image_words(q + 4, 0, 1, 1, format, type, src_bytes);
    return mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_OK;
}

static int cube_valid(uint32_t face, uint32_t w, uint32_t h)
{
    static pk p;
    uint8_t *q;

    pk_init(&p);
    q = pk_begin(&p, MW_TEXTURE_CUBE_IMAGE_RAW, 60);
    mw_put_be32(q, 1);
    mw_put_be32(q + 4, face);
    image_words(q + 8, 0, w, h, 0x1908, 0x1401, 0);
    return mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_OK;
}

static void test_validate_formats_and_cube(void)
{
    assert(image_valid(0x80e0, 0x1401, 3));   /* BGR */
    assert(image_valid(0x80e1, 0x1401, 4));   /* BGRA */
    assert(image_valid(0x80e0, 0x8032, 1));   /* BGR 3_3_2 */
    assert(image_valid(0x80e0, 0x8362, 1));   /* BGR 2_3_3_REV */
    assert(image_valid(0x80e0, 0x8363, 2));   /* BGR 5_6_5 */
    assert(image_valid(0x80e0, 0x8364, 2));   /* BGR 5_6_5_REV */
    assert(image_valid(0x1908, 0x8034, 2));   /* RGBA 5_5_5_1 */
    assert(image_valid(0x80e1, 0x8366, 2));   /* BGRA 1_5_5_5_REV */
    assert(image_valid(0x1907, 0x8032, 1));   /* RGB 3_3_2 */
    assert(image_valid(0x1908, 0x8367, 4));   /* RGBA 8_8_8_8_REV */
    assert(image_valid(0x1908, 0x8368, 4));   /* RGBA 2_10_10_10_REV */
    /* A packed type needs its own formats and size. */
    assert(!image_valid(0x1908, 0x8363, 2));  /* 5_6_5 needs three components */
    assert(!image_valid(0x1907, 0x8034, 2));  /* 5_5_5_1 needs four components */
    assert(!image_valid(0x1908, 0x8035, 2));  /* a 32 bit type needs four bytes */

    assert(cube_valid(0, 1, 1));
    assert(cube_valid(5, 256, 256));
    assert(!cube_valid(6, 1, 1));
    assert(!cube_valid(0, 4, 2));    /* faces are square */
    assert(!cube_valid(0, 512, 512)); /* above the reported maximum */

    {
        static pk p;
        uint8_t *q;

        pk_init(&p);
        q = pk_begin(&p, MW_TEXTURE_CUBE_COPY, 44);
        mw_put_be32(q, 1);
        mw_put_be32(q + 4, 3);
        mw_put_be32(q + 12, 0x1908);
        mw_put_be32(q + 32, 16);
        mw_put_be32(q + 36, 16);
        assert(mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_OK);
        mw_put_be32(p.b + 24 + 4, 6);
        assert(mw_validate_packet(p.b, p.len) == MW_STATUS_INVALID);
    }
    printf("PASS: test_validate_formats_and_cube\n");
}

/* A packed draw payload of n vertices and the given format, constants zero. */
static uint32_t packed_bytes(uint32_t format, uint32_t vertices)
{
    uint32_t consts, words;

    assert(mw_packed_layout(format, &consts, &words));
    return 12 + 4 * (consts + vertices * words);
}

static void test_validate_draw_forms(void)
{
    const uint32_t base = (1U << MW_PACK_POSITION) | (1U << MW_PACK_TEX0);
    uint32_t unit, bytes;
    static pk p;
    uint8_t *q;

    /* Every field value of every extra unit is a valid layout. */
    for (unit = 2; unit < 6; ++unit) {
        uint32_t field;

        for (field = 0; field < 4; ++field) {
            uint32_t format = base | (field << (MW_PACK_TEX2 + 2 * (unit - 2)));

            pk_init(&p);
            q = pk_begin(&p, MW_DRAW_PACKED, packed_bytes(format, 3));
            mw_put_be32(q, 4);
            mw_put_be32(q + 4, 3);
            mw_put_be32(q + 8, format);
            assert(mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_OK);
        }
    }
    /* Bit 19 and up stay reserved. */
    pk_init(&p);
    q = pk_begin(&p, MW_DRAW_PACKED, packed_bytes(base, 3));
    mw_put_be32(q, 4);
    mw_put_be32(q + 4, 3);
    mw_put_be32(q + 8, base | (1U << 19));
    assert(mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_INVALID);

    /* Unit 2 with S,T,R,Q makes the vertex four words longer. */
    {
        uint32_t format = base | (2U << MW_PACK_TEX2);

        pk_init(&p);
        q = pk_begin(&p, MW_DRAW_PACKED, packed_bytes(base | (1U << MW_PACK_TEX2), 3));
        mw_put_be32(q, 4);
        mw_put_be32(q + 4, 3);
        mw_put_be32(q + 8, format);
        assert(mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_INVALID);
    }

    /* Cached indexed draws carry units 0 and 1 only. */
    for (unit = 0; unit < 2; ++unit) {
        uint32_t format = base | (unit ? (1U << MW_PACK_TEX2) : 0U);
        uint32_t consts, words;

        assert(mw_packed_layout(format, &consts, &words));
        bytes = MW_DRAW_CACHE_HEADER + 16 + 4 * consts + 4 * 3 * words + 8;
        pk_init(&p);
        q = pk_begin(&p, MW_DRAW_CACHE_INDEXED, bytes);
        mw_put_be32(q, 1);
        mw_put_be32(q + 4, 0);
        mw_put_be32(q + 8, 1);
        mw_put_be32(q + 12, 4);
        mw_put_be32(q + 16, 3);
        mw_put_be32(q + 20, 3);
        mw_put_be32(q + 24, format);
        mw_put_be16(q + MW_DRAW_CACHE_HEADER + 16 + 4 * consts + 4 * 3 * words + 2, 1);
        mw_put_be16(q + MW_DRAW_CACHE_HEADER + 16 + 4 * consts + 4 * 3 * words + 4, 2);
        assert(mw_validate_packet(p.b, pk_end(&p)) ==
               (unit ? MW_STATUS_INVALID : MW_STATUS_OK));
    }

    /* Lowered draws: 35 word vertices with the units flag, 19 without. */
    pk_init(&p);
    q = pk_begin(&p, MW_DRAW_LOWERED, 16 + 3 * (19 + 16) * 4);
    mw_put_be32(q, 4);
    mw_put_be32(q + 4, 3);
    mw_put_be32(q + 12, MW_LOWERED_UNITS);
    assert(mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_OK);
    pk_init(&p);
    q = pk_begin(&p, MW_DRAW_LOWERED, 16 + 3 * 19 * 4);
    mw_put_be32(q, 4);
    mw_put_be32(q + 4, 3);
    mw_put_be32(q + 12, MW_LOWERED_UNITS);
    assert(mw_validate_packet(p.b, pk_end(&p)) == MW_STATUS_INVALID);
    printf("PASS: test_validate_draw_forms\n");
}

/* ------------------------------------------------------------------ */
/* Decoding                                                            */

static void test_decode_packed_units(void)
{
    /* Unit 2 per-vertex S,T, unit 3 constant, units 4 and 5 absent. */
    const uint32_t format = (1U << MW_PACK_POSITION) | (1U << MW_PACK_TEX0) |
                            (1U << MW_PACK_TEX2) | (3U << MW_PACK_TEX3);
    uint32_t consts, words, i;
    uint8_t payload[512];
    float verts[3 * MW_OBJECT_WORDS];
    float extra[3 * 16];
    const float current[4][4] = {
        { 0.1f, 0.2f, 0.3f, 0.4f }, { 0.5f, 0.6f, 0.7f, 0.8f },
        { 0.9f, 1.0f, 1.1f, 1.2f }, { 1.3f, 1.4f, 1.5f, 1.6f }
    };
    uint32_t mode, count;
    uint8_t *q;

    assert(mw_packed_layout(format, &consts, &words));
    /* colour 4, tex1 4, normal 3, unit 3 constant 4 */
    assert(consts == 15);
    /* xyz, tex0 ST, unit 2 ST */
    assert(words == 7);
    memset(payload, 0, sizeof(payload));
    mw_put_be32(payload, 4);
    mw_put_be32(payload + 4, 3);
    mw_put_be32(payload + 8, format);
    q = payload + 12;
    /* The constants keep the existing order, the unit 3 constant is last. */
    for (i = 0; i < 4; ++i)
        mw_put_bef(q + 4 * i, 1.0f);                 /* colour */
    for (i = 0; i < 4; ++i)
        mw_put_bef(q + 16 + 4 * i, 0.0f);            /* tex1 */
    for (i = 0; i < 3; ++i)
        mw_put_bef(q + 32 + 4 * i, 0.0f);            /* normal */
    mw_put_bef(q + 44, 7.0f);
    mw_put_bef(q + 48, 8.0f);
    mw_put_bef(q + 52, 9.0f);
    mw_put_bef(q + 56, 10.0f);
    q += 4 * consts;
    for (i = 0; i < 3; ++i) {
        mw_put_bef(q, (float)i);          /* x */
        mw_put_bef(q + 4, 0.0f);
        mw_put_bef(q + 8, 0.0f);
        mw_put_bef(q + 12, 0.25f * (float)i);        /* tex0 s */
        mw_put_bef(q + 16, 0.5f);
        mw_put_bef(q + 20, 2.0f + (float)i);         /* unit 2 s */
        mw_put_bef(q + 24, 3.0f + (float)i);         /* unit 2 t */
        q += 28;
    }
    assert(mw_decode_draw_packed_ex(payload, 12 + 4 * (consts + 3 * words), verts, extra,
                                    current, &mode, &count));
    assert(mode == 4 && count == 3);
    for (i = 0; i < 3; ++i) {
        const float *e = extra + 16 * i;

        assert(e[0] == 2.0f + (float)i && e[1] == 3.0f + (float)i && e[2] == 0.0f && e[3] == 1.0f);
        assert(e[4] == 7.0f && e[5] == 8.0f && e[6] == 9.0f && e[7] == 10.0f);
        assert(memcmp(e + 8, current[2], sizeof(current[2])) == 0);
        assert(memcmp(e + 12, current[3], sizeof(current[3])) == 0);
        assert(verts[i * MW_OBJECT_WORDS] == (float)i);
    }
    /* Without current coordinates an absent unit is (0, 0, 0, 1). */
    assert(mw_decode_draw_packed_ex(payload, 12 + 4 * (consts + 3 * words), verts, extra,
                                    NULL, &mode, &count));
    assert(extra[8] == 0.0f && extra[9] == 0.0f && extra[10] == 0.0f && extra[11] == 1.0f);
    assert(extra[12] == 0.0f && extra[15] == 1.0f);
    printf("PASS: test_decode_packed_units\n");
}

static void test_decode_indexed_and_lowered(void)
{
    const uint32_t format = (1U << MW_PACK_POSITION) | (2U << MW_PACK_TEX5);
    uint32_t consts, words, i;
    uint8_t payload[1024];
    float scratch[16 * MW_OBJECT_WORDS];
    float extra[16 * 16];
    uint32_t mode, count, flags;
    const uint8_t *mask;
    uint8_t *q;

    assert(mw_packed_layout(format, &consts, &words));
    memset(payload, 0, sizeof(payload));
    mw_put_be32(payload, 4);
    mw_put_be32(payload + 4, 3);     /* vertices */
    mw_put_be32(payload + 8, 3);     /* indices */
    mw_put_be32(payload + 12, format);
    q = payload + 16 + 4 * consts;
    for (i = 0; i < 3; ++i) {
        mw_put_bef(q, (float)i);
        mw_put_bef(q + 12, 10.0f + (float)i);
        mw_put_bef(q + 16, 20.0f + (float)i);
        mw_put_bef(q + 20, 30.0f + (float)i);
        mw_put_bef(q + 24, 40.0f + (float)i);
        q += 4 * words;
    }
    mw_put_be16(q, 2);
    mw_put_be16(q + 2, 1);
    mw_put_be16(q + 4, 0);
    assert(mw_decode_draw_packed_indexed_ex(payload, 16 + 4 * (consts + 3 * words) + 8, scratch,
                                            extra, NULL, &mode, &count));
    assert(count == 3);
    for (i = 0; i < 3; ++i) {
        const float *e = extra + 16 * i;
        float v = (float)(2 - i);

        assert(scratch[i * MW_OBJECT_WORDS] == v);
        /* Unit 5 follows each index to its vertex. */
        assert(e[12] == 10.0f + v && e[13] == 20.0f + v && e[14] == 30.0f + v &&
               e[15] == 40.0f + v);
        assert(e[0] == 0.0f && e[3] == 1.0f);
    }

    /* Lowered with the units flag. */
    memset(payload, 0, sizeof(payload));
    mw_put_be32(payload, 4);
    mw_put_be32(payload + 4, 3);
    mw_put_be32(payload + 12, MW_LOWERED_UNITS);
    for (i = 0; i < 3; ++i) {
        q = payload + 16 + i * (19 + 16) * 4;
        mw_put_bef(q, (float)i);
        mw_put_bef(q + 19 * 4, 100.0f + (float)i);
        mw_put_bef(q + 34 * 4, 200.0f + (float)i);
    }
    assert(mw_decode_draw_lowered_ex(payload, 16 + 3 * 35 * 4, scratch, extra, &mode, &count,
                                     &flags, &mask));
    assert(count == 3 && (flags & MW_LOWERED_UNITS));
    for (i = 0; i < 3; ++i) {
        assert(scratch[i * MW_OBJECT_WORDS] == (float)i);
        assert(extra[i * 16] == 100.0f + (float)i);
        assert(extra[i * 16 + 15] == 200.0f + (float)i);
    }
    printf("PASS: test_decode_indexed_and_lowered\n");
}

static uint32_t decode_pixel(uint32_t format, uint32_t type, const uint8_t *src, uint32_t src_bytes)
{
    mw_texture_manager tm;
    uint8_t payload[128];
    mw_texture *t;
    uint32_t pixel;

    mw_texmgr_init(&tm);
    memset(payload, 0, sizeof(payload));
    mw_put_be32(payload, 1);
    image_words(payload + 4, 0, 1, 1, format, type, src_bytes);
    memcpy(payload + 56, src, src_bytes);
    assert(mw_texmgr_image_raw(&tm, payload, 56 + ((src_bytes + 3) & ~3U), NULL, 0));
    t = mw_texmgr_find(&tm, 1);
    assert(t != NULL && t->pixels[0] != NULL);
    pixel = t->pixels[0][0];
    mw_texmgr_destroy(&tm);
    return pixel;
}

static void test_pixel_formats(void)
{
    {
        const uint8_t bgr[3] = { 10, 20, 30 };
        const uint8_t bgra[4] = { 10, 20, 30, 40 };

        assert(decode_pixel(0x80e0, 0x1401, bgr, 3) == 0x1e140affU);
        assert(decode_pixel(0x80e1, 0x1401, bgra, 4) == 0x1e140a28U);
    }
    {
        const uint8_t a[2] = { 0xf0, 0x0f };

        assert(decode_pixel(0x1908, 0x8033, a, 2) == 0xff0000ffU);       /* 4_4_4_4 */
    }
    {
        const uint8_t a[2] = { 0xf8, 0x3e };

        assert(decode_pixel(0x1908, 0x8034, a, 2) == 0xff00ff00U);       /* 5_5_5_1 */
    }
    {
        const uint8_t a[2] = { 0xfc, 0x00 };

        assert(decode_pixel(0x80e1, 0x8366, a, 2) == 0xff0000ffU);       /* ARGB 1555 */
    }
    {
        const uint8_t a[1] = { 0xe0 };

        assert(decode_pixel(0x1907, 0x8032, a, 1) == 0xff0000ffU);       /* 3_3_2 */
    }
    {
        const uint8_t rgb332[1] = { 0x03 }, rev332[1] = { 0xc0 };
        const uint8_t rgb565[2] = { 0x00, 0x1f }, rev565[2] = { 0xf8, 0x00 };

        assert(decode_pixel(0x80e0, 0x8032, rgb332, 1) == 0xff0000ffU);
        assert(decode_pixel(0x80e0, 0x8362, rev332, 1) == 0xff0000ffU);
        assert(decode_pixel(0x80e0, 0x8363, rgb565, 2) == 0xff0000ffU);
        assert(decode_pixel(0x80e0, 0x8364, rev565, 2) == 0xff0000ffU);
    }
    {
        const uint8_t a[4] = { 0x11, 0x22, 0x33, 0x44 };

        assert(decode_pixel(0x1908, 0x8367, a, 4) == 0x44332211U);       /* 8_8_8_8_REV */
        assert(decode_pixel(0x1908, 0x8035, a, 4) == 0x11223344U);       /* 8_8_8_8 */
    }
    {
        const uint8_t a[4] = { 0xc0, 0x00, 0x03, 0xff };

        assert(decode_pixel(0x1908, 0x8368, a, 4) == 0xff0000ffU);       /* 2_10_10_10_REV */
    }
    printf("PASS: test_pixel_formats\n");
}

/* ------------------------------------------------------------------ */
/* Rendering                                                           */

static void tc_all(utc *u, float s, float t)
{
    unsigned i;

    for (i = 0; i < 6; ++i)
        utc_const(&u[i], 1, s, t, 0.0f, 1.0f);
}

/* Units 0, 2 and 5 modulate through three textures; unit 5 takes its
 * coordinate from the current texture coordinate. */
static void test_six_units(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    utc u[6];
    uint8_t out[SIZE * SIZE * 4];
    uint8_t two[8] = { 255, 0, 0, 255, 0, 0, 255, 255 };
    uint32_t w[5];

    assert(c != NULL);
    scene_begin(&p);
    pk_solid(&p, 1, 200, 200, 200, 255);
    pk_solid(&p, 2, 128, 128, 128, 255);
    pk_image(&p, 3, 0, 2, 1, two);
    pk_nearest(&p, 3);
    pk_stage(&p, 0, 1, 1, MW_GL_REPLACE);
    pk_stage(&p, 2, 2, 1, MW_GL_MODULATE);
    pk_stage(&p, 5, 3, 1, MW_GL_MODULATE);
    w[0] = 5; w[1] = F(0.75f); w[2] = F(0.5f); w[3] = F(0.0f); w[4] = F(1.0f);
    pk_state(&p, MW_TEXCOORD_CURRENT, 5, w);
    tc_all(u, 0.5f, 0.5f);
    u[5].fmt = 0; /* unit 5: current coordinate, the right half of the texture */
    pk_quad(&p, u, 0.0f, normal_z);
    run(c, &p, out);
    /* 200 * 128 / 255 = 100, unit 5 is blue: only blue survives, so white
     * ... times the blue texel keeps blue only. */
    expect_px(out, 3, 3, 0, 0, 100, 3, "units 0, 2, 5");

    /* Unit 5 absent from the draw and the current coordinate on the left
     * half: red. */
    scene_begin(&p);
    w[0] = 5; w[1] = F(0.25f);
    pk_state(&p, MW_TEXCOORD_CURRENT, 5, w);
    pk_quad(&p, u, 0.0f, normal_z);
    run(c, &p, out);
    expect_px(out, 3, 3, 100, 0, 0, 3, "unit 5 current coordinate");
    mw_host_destroy(c);
    printf("PASS: test_six_units\n");
}

static void stage_two(pk *p, uint32_t tex0, uint32_t tex1, const combine *cb)
{
    pk_stage(p, 0, tex0, 1, MW_GL_REPLACE);
    pk_stage(p, 1, tex1, 1, MW_GL_COMBINE);
    pk_combine(p, 1, cb);
}

static void draw_const(pk *p)
{
    utc u[6];

    tc_all(u, 0.5f, 0.5f);
    pk_quad(p, u, 0.0f, normal_z);
}

static void test_combiner(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    combine cb;

    assert(c != NULL);

    /* ADD_SIGNED: previous + constant - 0.5. */
    scene_begin(&p);
    pk_solid(&p, 1, 100, 150, 200, 255);
    pk_solid(&p, 2, 255, 255, 255, 255);
    combine_init(&cb);
    cb.rgb = MW_GL_ADD_SIGNED;
    cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = MW_GL_PREVIOUS;
    cb.src_rgb[1] = MW_GL_CONSTANT;
    cb.src_alpha[0] = MW_GL_PREVIOUS;
    stage_two(&p, 1, 2, &cb);
    pk_env_color(&p, 1, 0.75f, 0.5f, 0.25f, 1.0f);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 164, 150, 136, 3, "ADD_SIGNED");

    /* INTERPOLATE: texture * c.a + previous * (1 - c.a). */
    scene_begin(&p);
    pk_solid(&p, 1, 0, 0, 255, 255);
    pk_solid(&p, 2, 255, 0, 0, 255);
    combine_init(&cb);
    cb.rgb = MW_GL_INTERPOLATE;
    cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = 0x1702;
    cb.src_rgb[1] = MW_GL_PREVIOUS;
    cb.src_rgb[2] = MW_GL_CONSTANT;
    cb.op_rgb[2] = MW_GL_SRC_ALPHA;
    cb.src_alpha[0] = MW_GL_PREVIOUS;
    stage_two(&p, 1, 2, &cb);
    pk_env_color(&p, 1, 0.0f, 0.0f, 0.0f, 0.25f);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 64, 0, 191, 3, "INTERPOLATE");

    /* SUBTRACT, with a scale of two. */
    scene_begin(&p);
    pk_solid(&p, 1, 200, 100, 50, 255);
    pk_solid(&p, 2, 100, 50, 25, 255);
    combine_init(&cb);
    cb.rgb = MW_GL_SUBTRACT;
    cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = MW_GL_PREVIOUS;
    cb.src_rgb[1] = 0x1702;
    cb.src_alpha[0] = MW_GL_PREVIOUS;
    cb.rgb_scale = 2.0f;
    stage_two(&p, 1, 2, &cb);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 200, 100, 50, 3, "SUBTRACT x2");

    /* Scale on MODULATE: previous * 0.5 * 2. */
    scene_begin(&p);
    pk_solid(&p, 1, 100, 50, 25, 255);
    pk_solid(&p, 2, 255, 255, 255, 255);
    combine_init(&cb);
    cb.rgb = MW_GL_MODULATE;
    cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = MW_GL_PREVIOUS;
    cb.src_rgb[1] = MW_GL_CONSTANT;
    cb.src_alpha[0] = MW_GL_PREVIOUS;
    cb.rgb_scale = 2.0f;
    stage_two(&p, 1, 2, &cb);
    pk_env_color(&p, 1, 0.5f, 0.5f, 0.5f, 1.0f);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 100, 50, 25, 3, "MODULATE x2");

    /* RGB dot3 EXT ignores both scales. ARB scales the dot product and
     * applies the alpha scale separately. RGBA copies the dot to alpha. */
    for (unsigned kind = 0U; kind < 4U; ++kind) {
        static const uint32_t mode[] = {
            MW_GL_DOT3_RGB, MW_GL_DOT3_RGB_EXT, MW_GL_DOT3_RGBA, MW_GL_DOT3_RGBA_EXT
        };
        int rgb = (kind & 1U) ? 128 : 255;
        int alpha = kind >= 2U ? rgb : (kind & 1U) ? 64 : 128;

        scene_begin(&p);
        pk_solid(&p, 1, 255, 128, 128, 64);
        pk_solid(&p, 2, 255, 255, 255, 255);
        combine_init(&cb);
        cb.rgb = mode[kind];
        cb.alpha = MW_GL_REPLACE;
        cb.src_rgb[0] = MW_GL_PREVIOUS;
        cb.src_rgb[1] = MW_GL_CONSTANT;
        cb.src_alpha[0] = MW_GL_PREVIOUS;
        cb.rgb_scale = cb.alpha_scale = 2.0f;
        stage_two(&p, 1, 2, &cb);
        pk_env_color(&p, 1, 0.75f, 0.5f, 0.5f, 1.0f);
        draw_const(&p);
        run(c, &p, out);
        expect_px(out, 3, 3, rgb, rgb, rgb, 1, "DOT3 scale");
        assert(abs(out[(3U * SIZE + 3U) * 4U + 3U] - alpha) <= 1);
    }

    /* Crossbar: unit 1 reads the texture of unit 0 by its enumerant. */
    scene_begin(&p);
    pk_solid(&p, 1, 255, 0, 0, 255);
    pk_solid(&p, 2, 0, 0, 255, 255);
    combine_init(&cb);
    cb.rgb = MW_GL_REPLACE;
    cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = 0x84c0; /* GL_TEXTURE0 */
    cb.src_alpha[0] = 0x84c0;
    stage_two(&p, 1, 2, &cb);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 255, 0, 0, 2, "crossbar TEXTURE0");

    /* The same unit, GL_TEXTURE on unit 1, is its own texture. */
    cb.src_rgb[0] = 0x1702;
    cb.src_alpha[0] = 0x1702;
    scene_begin(&p);
    stage_two(&p, 1, 2, &cb);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 0, 0, 255, 2, "GL_TEXTURE on unit 1");

    /* ATI combine3: arg0 * arg2 + arg1. */
    scene_begin(&p);
    pk_solid(&p, 1, 51, 51, 51, 255);
    pk_solid(&p, 2, 128, 128, 128, 255);
    combine_init(&cb);
    cb.rgb = MW_GL_MODULATE_ADD_ATI;
    cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = 0x1702;
    cb.src_rgb[1] = MW_GL_PREVIOUS;
    cb.src_rgb[2] = MW_GL_CONSTANT;
    cb.src_alpha[0] = MW_GL_PREVIOUS;
    stage_two(&p, 1, 2, &cb);
    pk_env_color(&p, 1, 0.5f, 0.5f, 0.5f, 1.0f);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 115, 115, 115, 3, "MODULATE_ADD_ATI");

    /* ONE and ZERO sources, with a one minus operand. */
    scene_begin(&p);
    pk_solid(&p, 1, 90, 90, 90, 255);
    pk_solid(&p, 2, 255, 255, 255, 255);
    combine_init(&cb);
    cb.rgb = MW_GL_REPLACE;
    cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = MW_GL_ONE;
    cb.op_rgb[0] = MW_GL_ONE_MINUS_SRC_COLOR;
    cb.src_alpha[0] = MW_GL_PREVIOUS;
    stage_two(&p, 1, 2, &cb);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 0, 0, 0, 2, "one minus ONE");
    mw_host_destroy(c);
    printf("PASS: test_combiner\n");
}

static void test_combiner_base_formats(void)
{
    static const struct {
        uint32_t internal;
        uint8_t alpha;
        const char *name;
    } cases[] = {
        { 0x8040U, 255U, "LUMINANCE8" },
        { 0x8045U, 144U, "LUMINANCE8_ALPHA8" },
        { 0x804bU, 64U, "INTENSITY8" }
    };
    const uint8_t texel[4] = { 64, 192, 32, 144 };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    combine cb;
    unsigned i;

    assert(c != NULL);
    combine_init(&cb);
    cb.rgb = cb.alpha = MW_GL_REPLACE;
    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        scene_begin(&p);
        pk_image_internal(&p, 1, 0, 1, 1, cases[i].internal, texel);
        pk_nearest(&p, 1);
        pk_stage(&p, 0, 1, 1, MW_GL_COMBINE);
        pk_combine(&p, 0, &cb);
        draw_const(&p);
        run(c, &p, out);
        expect_px(out, 3, 3, 64, 64, 64, 1, cases[i].name);
        assert(out[(3U * SIZE + 3U) * 4U + 3U] == cases[i].alpha);
    }
    mw_host_destroy(c);
    puts("PASS: test_combiner_base_formats");
}

/* The classic environments sample the store as it is, so the store must hold
 * the internal format's texel: INTENSITY is (I, I, I, I), LUMINANCE reads
 * alpha 1 and LUMINANCE_ALPHA keeps its alpha, whichever external format the
 * data came in. REPLACE puts the sampled texel in the frame. */
static void test_classic_class_store(void)
{
    static const struct {
        uint32_t internal;
        uint32_t format;
        uint8_t red;
        uint8_t alpha;
        const char *name;
    } cases[] = {
        { 0x804bU, 0x1908U,  64U,  64U, "INTENSITY8 from RGBA" },
        { 0x804bU, 0x1909U,  64U,  64U, "INTENSITY8 from LUMINANCE" },
        { 0x8049U, 0x1909U,  64U,  64U, "INTENSITY from LUMINANCE" },
        { 0x8040U, 0x1908U,  64U, 255U, "LUMINANCE8 from RGBA" },
        { 0x8045U, 0x1908U,  64U, 144U, "LUMINANCE8_ALPHA8 from RGBA" },
        { 0x1909U, 0x1909U,  64U, 255U, "LUMINANCE from LUMINANCE" },
    };
    const uint8_t texel[4] = { 64, 192, 32, 144 };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    unsigned i;

    assert(c != NULL);
    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        scene_begin(&p);
        if (cases[i].format == 0x1909U) {
            uint8_t *q = pk_begin(&p, MW_TEXTURE_IMAGE_RAW, 56 + 4);

            mw_put_be32(q, 1);
            image_words(q + 4, 0, 1, 1, 0x1909, 0x1401, 1);
            mw_put_be32(q + 8, cases[i].internal);
            q[56] = texel[0];
        } else {
            pk_image_internal(&p, 1, 0, 1, 1, cases[i].internal, texel);
        }
        pk_nearest(&p, 1);
        pk_stage(&p, 0, 1, 1, MW_GL_REPLACE);
        draw_const(&p);
        run(c, &p, out);
        expect_px(out, 3, 3, cases[i].red, cases[i].red, cases[i].red, 1, cases[i].name);
        assert(out[(3U * SIZE + 3U) * 4U + 3U] == cases[i].alpha);
    }
    mw_host_destroy(c);
    puts("PASS: test_classic_class_store");
}

/* The classic environments follow table 3.22 of GL 1.x for the class
 * (issue #441): an ALPHA texture keeps the fragment colour in REPLACE,
 * MODULATE, BLEND and ADD, and REPLACE of a LUMINANCE texture keeps the
 * fragment alpha.  ALPHA data and RGBA data stored as ALPHA read the same.
 * Both CPU paths: the two-unit texture_env, and ext_classic when unit 2 holds
 * a white MODULATE stage. */
static void test_classic_alpha_luminance_env(void)
{
    static const struct {
        uint32_t internal;
        uint32_t format;
        uint32_t env;
        uint8_t r, g, b, a;
        const char *name;
    } cases[] = {
        { 0x1906U, 0x1906U, MW_GL_REPLACE,  51U, 102U, 230U, 153U, "ALPHA REPLACE" },
        { 0x1906U, 0x1906U, MW_GL_MODULATE, 51U, 102U, 230U,  77U, "ALPHA MODULATE" },
        { 0x1906U, 0x1906U, 0x0be2U,        51U, 102U, 230U,  77U, "ALPHA BLEND" },
        { 0x1906U, 0x1906U, 0x0104U,        51U, 102U, 230U,  77U, "ALPHA ADD" },
        { 0x803cU, 0x1908U, MW_GL_REPLACE,  51U, 102U, 230U, 153U, "ALPHA8 from RGBA REPLACE" },
        { 0x803cU, 0x1908U, MW_GL_MODULATE, 51U, 102U, 230U,  77U, "ALPHA8 from RGBA MODULATE" },
        { 0x1909U, 0x1909U, MW_GL_REPLACE,  64U,  64U,  64U, 128U, "LUMINANCE REPLACE" },
        { 0x1909U, 0x1909U, MW_GL_MODULATE, 13U,  26U,  58U, 128U, "LUMINANCE MODULATE" },
    };
    static const float colour[4] = { 51.0f / 255.0f, 102.0f / 255.0f, 230.0f / 255.0f,
                                     128.0f / 255.0f };
    const uint8_t texel[4] = { 64, 192, 32, 153 };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    unsigned i, ext;

    assert(c != NULL);
    for (ext = 0U; ext < 2U; ++ext) {
        for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            utc u[6];
            char what[64];
            uint8_t alpha;

            scene_begin(&p);
            if (cases[i].format != 0x1908U) {
                /* One byte of the external format's only component. */
                uint8_t *q = pk_begin(&p, MW_TEXTURE_IMAGE_RAW, 56 + 4);

                mw_put_be32(q, 1);
                image_words(q + 4, 0, 1, 1, cases[i].format, 0x1401, 1);
                mw_put_be32(q + 8, cases[i].internal);
                q[56] = cases[i].format == 0x1906U ? texel[3] : texel[0];
            } else {
                pk_image_internal(&p, 1, 0, 1, 1, cases[i].internal, texel);
            }
            pk_nearest(&p, 1);
            pk_stage(&p, 0, 1, 1, cases[i].env);
            if (ext) {
                pk_solid(&p, 2, 255, 255, 255, 255);
                pk_stage(&p, 2, 2, 1, MW_GL_MODULATE);
            }
            tc_all(u, 0.5f, 0.5f);
            pk_quad_rgba(&p, u, 0.0f, normal_z, colour);
            run(c, &p, out);
            snprintf(what, sizeof(what), "%s%s", cases[i].name, ext ? " (extended)" : "");
            expect_px(out, 3, 3, cases[i].r, cases[i].g, cases[i].b, 1, what);
            alpha = out[(3U * SIZE + 3U) * 4U + 3U];
            if (abs((int)alpha - (int)cases[i].a) > 1) {
                fprintf(stderr, "%s: alpha %u, expected %u\n", what, alpha, cases[i].a);
                abort();
            }
        }
    }
    mw_host_destroy(c);
    puts("PASS: test_classic_alpha_luminance_env");
}

/* Cube map face selection by direction, then by texgen. */
static void upload_cube(pk *p, uint32_t name)
{
    static const uint8_t faces[6][4] = {
        { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 },
        { 255, 255, 0, 255 }, { 255, 0, 255, 255 }, { 0, 255, 255, 255 }
    };
    uint32_t f;

    pk_nearest(p, name);
    for (f = 0; f < 6; ++f)
        pk_cube_image(p, name, f, 1, 1, 0x1908, faces[f]);
}

static void test_cube_map(void)
{
    static const float dir[6][3] = {
        { 1.0f, 0.2f, 0.1f }, { -1.0f, 0.1f, 0.3f }, { 0.1f, 1.0f, 0.2f },
        { 0.2f, -1.0f, 0.1f }, { 0.1f, 0.2f, 1.0f }, { -0.1f, 0.2f, -1.0f }
    };
    static const int rgb[6][3] = {
        { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 },
        { 255, 255, 0 }, { 255, 0, 255 }, { 0, 255, 255 }
    };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    utc u[6];
    uint8_t out[SIZE * SIZE * 4];
    uint32_t w[41];
    int f;

    assert(c != NULL);
    scene_begin(&p);
    /* The third complete cube grows the host texture table while adding faces. */
    upload_cube(&p, 5);
    upload_cube(&p, 6);
    upload_cube(&p, 7);
    pk_stage(&p, 0, 7, 2, MW_GL_REPLACE);
    run(c, &p, out);

    for (f = 0; f < 6; ++f) {
        scene_begin(&p);
        tc_all(u, 0.0f, 0.0f);
        utc_const(&u[0], 2, dir[f][0], dir[f][1], dir[f][2], 1.0f);
        pk_quad(&p, u, 0.0f, normal_z);
        run(c, &p, out);
        expect_px(out, 3, 3, rgb[f][0], rgb[f][1], rgb[f][2], 2, "cube direction");
    }
    /* RGBA and RGB5_A1 share a base class but cannot complete one cube. */
    {
        const uint8_t magenta[4] = { 255, 0, 255, 255 };

        scene_begin(&p);
        pk_cube_image(&p, 7, 4, 1, 1, 0x8057, magenta); /* GL_RGB5_A1 */
        tc_all(u, 0.0f, 0.0f);
        utc_const(&u[0], 2, 0.0f, 0.0f, 1.0f, 1.0f);
        pk_quad(&p, u, 0.0f, normal_z);
        run(c, &p, out);
        expect_px(out, 3, 3, 255, 255, 255, 2, "cube with mismatched internal formats");

        scene_begin(&p);
        pk_cube_image(&p, 7, 4, 1, 1, 0x1908, magenta);
        pk_quad(&p, u, 0.0f, normal_z);
        run(c, &p, out);
        expect_px(out, 3, 3, 255, 0, 255, 2, "cube with matching internal formats");
    }


    /* NORMAL_MAP texgen: the eye normal is the coordinate. */
    memset(w, 0, sizeof(w));
    w[0] = 0;
    w[1] = w[2] = w[3] = 1;
    w[5] = w[6] = w[7] = MW_GL_NORMAL_MAP;
    w[8] = MW_GL_EYE_LINEAR;
    {
        static const float normals[2][3] = { { 1.0f, 0.0f, 0.0f }, { 0.0f, -1.0f, 0.0f } };
        static const int faces[2] = { 0, 3 };
        int k;

        scene_begin(&p);
        pk_state(&p, MW_TEXGEN_UNIT, 41, w);
        run(c, &p, out);
        for (k = 0; k < 2; ++k) {
            scene_begin(&p);
            tc_all(u, 0.0f, 0.0f);
            u[0].fmt = 0;
            pk_quad(&p, u, 0.0f, normals[k]);
            run(c, &p, out);
            expect_px(out, 3, 3, rgb[faces[k]][0], rgb[faces[k]][1], rgb[faces[k]][2], 2,
                      "NORMAL_MAP");
        }

        /* REFLECTION_MAP: a plane facing the viewer, below the near plane,
         * reflects the eye ray to +Z at the centre of the target. */
        w[5] = w[6] = w[7] = MW_GL_REFLECTION_MAP;
        scene_begin(&p);
        pk_state(&p, MW_TEXGEN_UNIT, 41, w);
        tc_all(u, 0.0f, 0.0f);
        u[0].fmt = 0;
        pk_quad(&p, u, -0.5f, normal_z);
        run(c, &p, out);
        expect_px(out, 3, 3, 255, 0, 255, 2, "REFLECTION_MAP");
    }
    mw_host_destroy(c);
    printf("PASS: test_cube_map\n");
}

/* Wrap modes of a two texel texture, red then blue. */
static void test_wrap_modes(void)
{
    static const uint8_t two[8] = { 255, 0, 0, 255, 0, 0, 255, 255 };
    static const struct {
        uint32_t wrap;
        float s0, s1;
        int left[3], right[3];
        const char *what;
    } cases[] = {
        { MW_GL_REPEAT, 0.0f, 1.0f, { 255, 0, 0 }, { 0, 0, 255 }, "repeat" },
        { MW_GL_MIRRORED_REPEAT, 1.0f, 2.0f, { 0, 0, 255 }, { 255, 0, 0 }, "mirrored repeat" },
        { MW_GL_MIRRORED_REPEAT, 0.0f, 1.0f, { 255, 0, 0 }, { 0, 0, 255 }, "mirrored inside" },
        { MW_GL_CLAMP_TO_EDGE, -1.0f, 0.0f, { 255, 0, 0 }, { 255, 0, 0 }, "clamp to edge" },
        { MW_GL_CLAMP_TO_EDGE, 1.0f, 2.0f, { 0, 0, 255 }, { 0, 0, 255 }, "clamp to edge high" },
        { MW_GL_CLAMP, -1.0f, 0.0f, { 255, 0, 0 }, { 255, 0, 0 }, "clamp" },
        { MW_GL_CLAMP_TO_BORDER, -1.0f, 0.0f, { 0, 0, 0 }, { 0, 0, 0 }, "border below" },
        { MW_GL_CLAMP_TO_BORDER, 1.0f, 2.0f, { 0, 0, 0 }, { 0, 0, 0 }, "border above" },
        { MW_GL_CLAMP_TO_BORDER, 0.0f, 1.0f, { 255, 0, 0 }, { 0, 0, 255 }, "border inside" },
    };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    utc u[6];
    uint8_t out[SIZE * SIZE * 4];
    size_t i;

    assert(c != NULL);
    scene_begin(&p);
    pk_image(&p, 20, 0, 2, 1, two);
    pk_nearest(&p, 20);
    pk_stage(&p, 0, 20, 1, MW_GL_REPLACE);
    run(c, &p, out);

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        scene_begin(&p);
        pk_param(&p, 20, MW_GL_TEXTURE_WRAP_S, cases[i].wrap);
        tc_all(u, 0.0f, 0.0f);
        utc_ramp(&u[0], cases[i].s0, cases[i].s1, 0.5f, 0.5f);
        pk_quad(&p, u, 0.0f, normal_z);
        run(c, &p, out);
        expect_px(out, 1, 3, cases[i].left[0], cases[i].left[1], cases[i].left[2], 2,
                  cases[i].what);
        expect_px(out, 6, 3, cases[i].right[0], cases[i].right[1], cases[i].right[2], 2,
                  cases[i].what);
    }
    mw_host_destroy(c);
    printf("PASS: test_wrap_modes\n");
}

/* A mip chain whose levels are distinct colours. */
static void upload_chain(pk *p, uint32_t name, uint32_t levels)
{
    static const uint8_t colour[5][3] = {
        { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 255 }, { 255, 255, 0 }
    };
    uint32_t l, size = 1U << (levels - 1);

    for (l = 0; l < levels; ++l, size >>= 1)
        pk_fill(p, name, l, size, size, colour[l][0], colour[l][1], colour[l][2], 255);
    pk_param(p, name, 0x2801, 0x2700); /* NEAREST_MIPMAP_NEAREST */
    pk_param(p, name, 0x2800, 0x2600);
}

static void lod_scene(mw_ctx *c, pk *p, uint8_t *out, float s1, float t1, float bias)
{
    utc u[6];
    uint32_t w[2];

    scene_begin(p);
    w[0] = 0;
    w[1] = F(bias);
    pk_state(p, MW_TEXTURE_LOD_BIAS, 2, w);
    tc_all(u, 0.0f, 0.0f);
    utc_ramp(&u[0], 0.0f, s1, 0.0f, t1);
    pk_quad(p, u, 0.0f, normal_z);
    run(c, p, out);
}

static void test_lod_controls(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];

    assert(c != NULL);
    scene_begin(&p);
    upload_chain(&p, 30, 3); /* 4x4 red, 2x2 green, 1x1 blue */
    pk_stage(&p, 0, 30, 1, MW_GL_REPLACE);
    run(c, &p, out);

    /* Four texels over eight pixels: lambda is -1, so level 0. */
    lod_scene(c, &p, out, 1.0f, 1.0f, 0.0f);
    expect_px(out, 3, 3, 255, 0, 0, 2, "level 0");
    /* Bias moves it up. */
    lod_scene(c, &p, out, 1.0f, 1.0f, 2.0f);
    expect_px(out, 3, 3, 0, 255, 0, 2, "bias +2");
    lod_scene(c, &p, out, 1.0f, 1.0f, 3.0f);
    expect_px(out, 3, 3, 0, 0, 255, 2, "bias +3");

    /* GL_TEXTURE_MIN_LOD raises the floor, MAX_LOD lowers the ceiling. */
    pk_init(&p);
    pk_param(&p, 30, MW_GL_TEXTURE_MIN_LOD, F(1.0e30f));
    pk_param(&p, 30, MW_GL_TEXTURE_MAX_LOD, F(1.0e30f));
    pk_begin(&p, MW_PRESENT, 0);
    assert(mw_host_submit(c, p.b, pk_end(&p)) == MW_STATUS_OK);
    lod_scene(c, &p, out, 1.0f, 1.0f, 0.0f);
    expect_px(out, 3, 3, 0, 0, 255, 2, "large positive min lod");
    pk_init(&p);
    pk_param(&p, 30, MW_GL_TEXTURE_MIN_LOD, F(-1.0e30f));
    pk_param(&p, 30, MW_GL_TEXTURE_MAX_LOD, F(-1.0e30f));
    pk_begin(&p, MW_PRESENT, 0);
    assert(mw_host_submit(c, p.b, pk_end(&p)) == MW_STATUS_OK);
    lod_scene(c, &p, out, 1.0f, 1.0f, 3.0f);
    expect_px(out, 3, 3, 255, 0, 0, 2, "large negative max lod");

    /* Base and max level. */
    pk_init(&p);
    pk_param(&p, 30, MW_GL_TEXTURE_MAX_LOD, F(1000.0f));
    pk_param(&p, 30, MW_GL_TEXTURE_BASE_LEVEL, 1);
    pk_begin(&p, MW_PRESENT, 0);
    assert(mw_host_submit(c, p.b, pk_end(&p)) == MW_STATUS_OK);
    lod_scene(c, &p, out, 1.0f, 1.0f, 0.0f);
    expect_px(out, 3, 3, 0, 255, 0, 2, "base level 1");
    pk_init(&p);
    pk_param(&p, 30, MW_GL_TEXTURE_BASE_LEVEL, 0);
    pk_param(&p, 30, MW_GL_TEXTURE_MAX_LEVEL, 1);
    pk_begin(&p, MW_PRESENT, 0);
    assert(mw_host_submit(c, p.b, pk_end(&p)) == MW_STATUS_OK);
    lod_scene(c, &p, out, 1.0f, 1.0f, 3.0f);
    expect_px(out, 3, 3, 0, 255, 0, 2, "max level 1");
    mw_host_destroy(c);
    printf("PASS: test_lod_controls\n");
}

static void test_level1_only_texture(void)
{
    /* A fresh name whose only defined level is level 1: a bright cyan BGRA
     * texel, with the base and maximum level both 1. */
    static const uint8_t cyan_bgra[4] = { 0xee, 0xdd, 0x22, 0xff };
    static const uint8_t expected[4] = { 0x22, 0xdd, 0xee, 0xff };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    utc u[6];
    uint8_t out[SIZE * SIZE * 4];
    unsigned i;

    assert(c != NULL);
    scene_begin(&p);
    pk_image_type(&p, 60, 1, 1, 1, 0x1908, 0x80e1, 0x1401, cyan_bgra, sizeof(cyan_bgra));
    pk_param(&p, 60, MW_GL_TEXTURE_BASE_LEVEL, 1);
    pk_param(&p, 60, MW_GL_TEXTURE_MAX_LEVEL, 1);
    pk_param(&p, 60, 0x2801, 0x2700); /* NEAREST_MIPMAP_NEAREST */
    pk_param(&p, 60, 0x2800, 0x2600);
    pk_stage(&p, 0, 60, 1, MW_GL_REPLACE);
    tc_all(u, 0.5f, 0.5f);
    pk_quad(&p, u, 0.0f, normal_z);
    run(c, &p, out);
    for (i = 0U; i < SIZE * SIZE; ++i) {
        if (memcmp(out + i * 4U, expected, 4U) != 0) {
            fprintf(stderr, "level 1 only: pixel %u is (%u,%u,%u,%u), expected (%u,%u,%u,%u)\n",
                    i, out[i * 4U], out[i * 4U + 1U], out[i * 4U + 2U], out[i * 4U + 3U],
                    expected[0], expected[1], expected[2], expected[3]);
            abort();
        }
    }
    /* The same texture with the sampler set before the image, as a guest
     * does when TexParameter follows BindTexture and precedes TexImage. */
    scene_begin(&p);
    pk_param(&p, 61, MW_GL_TEXTURE_BASE_LEVEL, 1);
    pk_param(&p, 61, MW_GL_TEXTURE_MAX_LEVEL, 1);
    pk_param(&p, 61, 0x2801, 0x2700);
    pk_param(&p, 61, 0x2800, 0x2600);
    pk_image_type(&p, 61, 1, 1, 1, 0x1908, 0x80e1, 0x1401, cyan_bgra, sizeof(cyan_bgra));
    pk_stage(&p, 0, 61, 1, MW_GL_REPLACE);
    tc_all(u, 0.5f, 0.5f);
    pk_quad(&p, u, 0.0f, normal_z);
    run(c, &p, out);
    expect_px(out, 3, 3, expected[0], expected[1], expected[2], 0, "level 1 only, sampler first");
    mw_host_destroy(c);
    puts("PASS: test_level1_only_texture");
}


/* Anisotropic filtering takes the level from the shorter axis, so the more
 * samples a texture allows, the finer the level it reads. */
static void test_anisotropy(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    static const float limits[] = { 1.0f, 2.0f, 4.0f, 8.0f, 16.0f };
    static const int expect[5][3] = {
        { 255, 255, 0 },     /* level 4 */
        { 255, 255, 255 },   /* level 3 */
        { 0, 0, 255 },       /* level 2 */
        { 0, 255, 0 },       /* level 1: eight taps cover the 8:1 footprint */
        { 0, 255, 0 }        /* level 1: no more taps than the footprint needs */
    };
    int i;

    assert(c != NULL);
    scene_begin(&p);
    upload_chain(&p, 40, 5);
    pk_stage(&p, 0, 40, 1, MW_GL_REPLACE);
    run(c, &p, out);
    for (i = 0; i < 5; ++i) {
        pk_init(&p);
        pk_param(&p, 40, MW_GL_TEXTURE_MAX_ANISOTROPY, F(limits[i]));
        pk_begin(&p, MW_PRESENT, 0);
        assert(mw_host_submit(c, p.b, pk_end(&p)) == MW_STATUS_OK);
        /* Two texels per pixel along S, sixteen along T. */
        lod_scene(c, &p, out, 1.0f, 8.0f, 0.0f);
        expect_px(out, 3, 3, expect[i][0], expect[i][1], expect[i][2], 2, "anisotropy");
    }
    mw_host_destroy(c);
    printf("PASS: test_anisotropy\n");
}

/* A square the texture covers evenly needs one sample whatever the maximum
 * anisotropy: its footprint's axes are equally long.  Placed off the pixel
 * grid, its two axes come out of setup a rounding error apart; that must not
 * count as a second sample and read a level finer (GLBench 1.0's
 * tex.aniso.*: a 64-texel texture on 25.6 pixels read level 0.32 instead
 * of 1.32). */
static void test_anisotropy_isotropic_square(void)
{
    enum { W = 32 };
    static const uint8_t colour[5][3] = {
        { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 255 }, { 255, 255, 0 }
    };
    static const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    static const float limits[] = { 2.0f, 16.0f };
    mw_ctx *c = mw_host_create(W, W);
    static pk p;
    static uint8_t out[W * W * 4];
    unsigned li, step;

    assert(c != NULL);
    scene_begin(&p);
    upload_chain(&p, 41, 5); /* 16x16 red, then green, blue, white, yellow */
    pk_param(&p, 41, 0x2801, 0x2703); /* LINEAR_MIPMAP_LINEAR */
    pk_param(&p, 41, 0x2800, 0x2601);
    pk_stage(&p, 0, 41, 1, MW_GL_REPLACE);
    pk_begin(&p, MW_PRESENT, 0);
    assert(mw_host_submit(c, p.b, pk_end(&p)) == MW_STATUS_OK);
    for (li = 0U; li < sizeof(limits) / sizeof(limits[0]); ++li) {
        pk_init(&p);
        pk_param(&p, 41, MW_GL_TEXTURE_MAX_ANISOTROPY, F(limits[li]));
        pk_begin(&p, MW_PRESENT, 0);
        assert(mw_host_submit(c, p.b, pk_end(&p)) == MW_STATUS_OK);
        for (step = 0U; step < 40U; ++step) {
            /* 16 texels on 5 to 10 pixels: lambda 0.68 to 1.68. */
            float size = 5.0f + 0.125f * (float)step;
            float x0 = 2.0f + 0.37f * (float)(step % 7U);
            float y0 = 16.0f - 0.5f * size;
            float xy[4][2], lambda, frac, expected[3];
            unsigned level, k;
            utc u[6];
            const uint8_t *px;
            int cx = (int)(x0 + 0.5f * size), cy = W / 2;

            xy[0][0] = xy[3][0] = 2.0f * x0 / (float)W - 1.0f;
            xy[1][0] = xy[2][0] = 2.0f * (x0 + size) / (float)W - 1.0f;
            xy[0][1] = xy[1][1] = 2.0f * y0 / (float)W - 1.0f;
            xy[2][1] = xy[3][1] = 2.0f * (y0 + size) / (float)W - 1.0f;
            scene_begin(&p);
            tc_all(u, 0.0f, 0.0f);
            utc_ramp(&u[0], 0.0f, 1.0f, 0.0f, 1.0f);
            pk_quad_rgba_at(&p, u, 0.0f, normal_z, white, (const float (*)[2])xy);
            pk_begin(&p, MW_PRESENT, 0);
            assert(mw_host_submit(c, p.b, pk_end(&p)) == MW_STATUS_OK);
            assert(mw_host_readback_rgba8(c, out, sizeof(out)) == MW_STATUS_OK);
            lambda = log2f(16.0f / size);
            level = (unsigned)lambda;
            frac = lambda - (float)level;
            for (k = 0U; k < 3U; ++k)
                expected[k] = (float)colour[level][k] +
                              frac * ((float)colour[level + 1U][k] - (float)colour[level][k]);
            px = out + ((size_t)cy * W + (size_t)cx) * 4U;
            for (k = 0U; k < 3U; ++k) {
                if (fabsf((float)px[k] - expected[k]) > 4.0f) {
                    fprintf(stderr,
                            "isotropic anisotropy %g, square %g at %g: pixel (%d,%d) is "
                            "(%d,%d,%d), expected (%.0f,%.0f,%.0f) for lambda %.3f\n",
                            (double)limits[li], (double)size, (double)x0, cx, cy, px[0],
                            px[1], px[2], (double)expected[0], (double)expected[1],
                            (double)expected[2], (double)lambda);
                    abort();
                }
            }
        }
    }
    mw_host_destroy(c);
    printf("PASS: test_anisotropy_isotropic_square\n");
}

/* A black texture modulated by a lit surface: the specular term survives
 * only with the separate specular colour. */
static void test_separate_specular(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    uint32_t w[26];
    utc u[6];
    int separate;

    assert(c != NULL);
    for (separate = 0; separate < 2; ++separate) {
        scene_begin(&p);
        pk_solid(&p, 50, 0, 0, 0, 255);
        pk_stage(&p, 0, 50, 1, MW_GL_MODULATE);
        w[0] = 1;
        pk_state(&p, MW_LIGHTING, 1, w);
        memset(w, 0, sizeof(w));
        w[0] = 0; w[1] = 1;
        w[5] = F(1.0f);                                       /* ambient alpha */
        w[9] = F(1.0f);                                       /* diffuse alpha */
        w[10] = w[11] = w[12] = w[13] = F(1.0f);              /* specular */
        w[16] = F(1.0f);                                      /* position z, w = 0 */
        w[20] = F(-1.0f);                                     /* spot direction z */
        w[22] = F(180.0f);
        w[23] = F(1.0f);
        pk_state(&p, MW_LIGHT, 26, w);
        memset(w, 0, sizeof(w));
        w[0] = 0;
        w[4] = F(1.0f);
        w[8] = F(1.0f);
        w[9] = w[10] = w[11] = w[12] = F(1.0f);
        w[16] = F(1.0f);
        w[17] = F(8.0f);
        pk_state(&p, MW_MATERIAL, 18, w);
        memset(w, 0, sizeof(w));
        w[3] = F(1.0f);
        pk_state(&p, MW_LIGHT_MODEL, 6, w);
        w[0] = separate ? MW_GL_SEPARATE_SPECULAR_COLOR : MW_GL_SINGLE_COLOR;
        pk_state(&p, MW_LIGHT_MODEL_COLOR_CONTROL, 1, w);
        tc_all(u, 0.5f, 0.5f);
        pk_quad(&p, u, 0.0f, normal_z);
        run(c, &p, out);
        if (separate)
            expect_px(out, 3, 3, 255, 255, 255, 4, "separate specular");
        else
            expect_px(out, 3, 3, 0, 0, 0, 2, "single colour");
    }
    for (int user_clip = 0; user_clip <= 1; ++user_clip) {
        uint8_t *q;

        /* In the second case the unlit provoking endpoint is clipped away. */
        c->state.user_clip_mask = (uint8_t)user_clip;
        c->state.user_clip_plane[0][0] = -1.0f;
        c->state.user_clip_plane[0][3] = 0.5f;
        scene_begin(&p);
        w[0] = 0x1d00U; /* GL_FLAT */
        pk_state(&p, MW_SHADE_MODEL, 1, w);
        q = pk_begin(&p, MW_DRAW_OBJECT, 8U + 2U * MW_OBJECT_BYTES);
        mw_put_be32(q, 1U); /* GL_LINES */
        mw_put_be32(q + 4, 2U);
        for (int i = 0; i < 2; ++i) {
            uint8_t *v = q + 8U + (size_t)i * MW_OBJECT_BYTES;
            int lit = i != user_clip;

            mw_put_bef(v, i == 0 ? -0.75f : 0.75f);
            mw_put_bef(v + 4, 0.125f);
            mw_put_bef(v + 12, 1.0f);
            mw_put_bef(v + 44, 1.0f);
            mw_put_bef(v + 64, lit ? 0.0f : 1.0f);
            mw_put_bef(v + 72, lit ? 1.0f : 0.0f);
        }
        run(c, &p, out);
        if (user_clip)
            expect_px(out, 3, 3, 0, 0, 0, 2, "flat line with clipped dark provoker");
        else
            expect_px(out, 3, 3, 255, 255, 255, 4, "flat line with bright provoker");
    }
    mw_host_destroy(c);
    printf("PASS: test_separate_specular\n");
}

/* ARB_texture_env_crossbar: a GL_COMBINE stage that reads the GL_TEXTUREn of a
 * unit with no usable texture is skipped and passes the previous colour on.
 * Only the arguments the function reads count, the alpha arguments do not
 * when DOT3_RGBA writes the alpha, and a texture whose own stage is skipped
 * stays available to the other stages. */
static void test_crossbar_unusable_unit(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    combine cb, first;
    int alpha;

    assert(c != NULL);
    scene_begin(&p);
    pk_solid(&p, 1, 255, 0, 0, 255);
    pk_solid(&p, 2, 0, 0, 255, 255);
    combine_init(&cb);
    cb.rgb = cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = MW_GL_TEXTURE0 + 2U; /* unit 2 is disabled */
    cb.src_alpha[0] = MW_GL_PREVIOUS;
    stage_two(&p, 1, 2, &cb);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 255, 0, 0, 2, "stage reading a disabled unit is skipped");

    /* REPLACE reads argument 0 only; the others may name any unit. */
    scene_begin(&p);
    pk_solid(&p, 1, 255, 0, 0, 255);
    pk_solid(&p, 2, 0, 0, 255, 255);
    combine_init(&cb);
    cb.rgb = cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = MW_GL_CONSTANT;
    cb.src_rgb[1] = cb.src_rgb[2] = MW_GL_TEXTURE0 + 2U;
    cb.src_alpha[0] = MW_GL_PREVIOUS;
    cb.src_alpha[1] = cb.src_alpha[2] = MW_GL_TEXTURE0 + 3U;
    stage_two(&p, 1, 2, &cb);
    pk_env_color(&p, 1, 0.0f, 1.0f, 0.0f, 1.0f);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 0, 255, 0, 2, "unread arguments do not skip");

    /* DOT3_RGBA ignores the alpha arguments; DOT3_RGB reads them. */
    for (alpha = 0; alpha < 2; ++alpha) {
        scene_begin(&p);
        pk_solid(&p, 1, 255, 128, 128, 255);
        pk_solid(&p, 2, 255, 255, 255, 255);
        combine_init(&cb);
        cb.rgb = alpha ? MW_GL_DOT3_RGBA : MW_GL_DOT3_RGB;
        cb.alpha = MW_GL_REPLACE;
        cb.src_rgb[0] = MW_GL_PREVIOUS;
        cb.src_rgb[1] = MW_GL_CONSTANT;
        cb.src_alpha[0] = MW_GL_TEXTURE0 + 2U;
        stage_two(&p, 1, 2, &cb);
        pk_env_color(&p, 1, 0.75f, 0.5f, 0.5f, 1.0f);
        draw_const(&p);
        run(c, &p, out);
        if (alpha) {
            expect_px(out, 3, 3, 128, 128, 128, 2, "DOT3_RGBA ignores alpha arguments");
            assert(abs(out[(3U * SIZE + 3U) * 4U + 3U] - 128) <= 2);
        } else {
            expect_px(out, 3, 3, 255, 128, 128, 2, "DOT3_RGB reads alpha arguments");
        }
    }

    /* Unit 0 is skipped, its texture still reaches unit 1 by enumerant. */
    scene_begin(&p);
    pk_solid(&p, 1, 0, 0, 255, 255);
    pk_solid(&p, 2, 255, 0, 0, 255);
    combine_init(&first);
    first.rgb = first.alpha = MW_GL_REPLACE;
    first.src_rgb[0] = MW_GL_TEXTURE0 + 3U;
    first.src_alpha[0] = MW_GL_PREVIOUS;
    pk_stage(&p, 0, 1, 1, MW_GL_COMBINE);
    pk_combine(&p, 0, &first);
    combine_init(&cb);
    cb.rgb = cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = MW_GL_TEXTURE0;
    cb.src_alpha[0] = MW_GL_TEXTURE0;
    pk_stage(&p, 1, 2, 1, MW_GL_COMBINE);
    pk_combine(&p, 1, &cb);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 0, 0, 255, 2, "skipped stage keeps its texture available");
    mw_host_destroy(c);
    printf("PASS: test_crossbar_unusable_unit\n");
}

/* NORMAL_MAP generates the transformed normal, unit length only with
 * GL_NORMALIZE; REFLECTION_MAP always starts from the unit normal. */
static void test_normal_map_scaling(void)
{
    static const uint8_t two[8] = { 255, 0, 0, 255, 0, 0, 255, 255 };
    static const float normal[3] = { 0.3f, 0.0f, 0.4f };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    utc u[6];
    uint8_t out[SIZE * SIZE * 4], reflect_off[SIZE * SIZE * 4];
    uint32_t w[41];
    int normalize, reflection;

    assert(c != NULL);
    for (reflection = 0; reflection < 2; ++reflection) {
        for (normalize = 0; normalize < 2; ++normalize) {
            scene_begin(&p);
            pk_image(&p, 70, 0, 2, 1, two);
            pk_nearest(&p, 70);
            pk_stage(&p, 0, 70, 1, MW_GL_REPLACE);
            w[0] = (uint32_t)normalize;
            pk_state(&p, MW_NORMALIZE, 1, w);
            memset(w, 0, sizeof(w));
            w[1] = w[2] = 1;
            w[5] = w[6] = reflection ? MW_GL_REFLECTION_MAP : MW_GL_NORMAL_MAP;
            w[7] = w[8] = MW_GL_EYE_LINEAR;
            pk_state(&p, MW_TEXGEN_UNIT, 41, w);
            tc_all(u, 0.0f, 0.0f);
            u[0].fmt = 0;
            pk_quad(&p, u, -0.5f, normal);
            run(c, &p, out);
            if (!reflection) {
                if (normalize)
                    expect_px(out, 3, 3, 0, 0, 255, 2, "NORMAL_MAP with GL_NORMALIZE");
                else
                    expect_px(out, 3, 3, 255, 0, 0, 2, "NORMAL_MAP without GL_NORMALIZE");
            } else if (!normalize) {
                memcpy(reflect_off, out, sizeof(out));
            } else {
                assert(memcmp(reflect_off, out, sizeof(out)) == 0);
            }
        }
    }
    mw_host_destroy(c);
    printf("PASS: test_normal_map_scaling\n");
}

/* A level of one colour for a cube face. */
static void pk_cube_level(pk *p, uint32_t name, uint32_t face, uint32_t level, uint32_t size,
                          const uint8_t rgb[3])
{
    static uint8_t texels[4 * 4 * 4];
    uint32_t i, bytes = size * size * 4U;
    uint8_t *q;

    assert(bytes <= sizeof(texels));
    for (i = 0; i < size * size; ++i) {
        texels[i * 4U] = rgb[0];
        texels[i * 4U + 1U] = rgb[1];
        texels[i * 4U + 2U] = rgb[2];
        texels[i * 4U + 3U] = 255;
    }
    q = pk_begin(p, MW_TEXTURE_CUBE_IMAGE_RAW, 60 + bytes);
    mw_put_be32(q, name);
    mw_put_be32(q + 4, face);
    image_words(q + 8, level, size, size, 0x1908, 0x1401, bytes);
    mw_put_be32(q + 12, 0x1908);
    memcpy(q + 60, texels, bytes);
}

static void generate_params(pk *p, uint32_t name)
{
    pk_param(p, name, MW_GL_TEXTURE_BASE_LEVEL, 1);
    pk_param(p, name, 0x8191, 1); /* GL_GENERATE_MIPMAP */
}

/* GL_GENERATE_MIPMAP builds the chain from the configured base level: level 1
 * here, so level 2 comes from the level 1 image and not from level 0.  The
 * minimum LOD of one selects the level above the base.  The parameters come
 * before or after the images. */
static void test_generated_mips_from_base(void)
{
    static const float dir[6][3] = {
        { 1.0f, 0.2f, 0.1f }, { -1.0f, 0.1f, 0.3f }, { 0.1f, 1.0f, 0.2f },
        { 0.2f, -1.0f, 0.1f }, { 0.1f, 0.2f, 1.0f }, { -0.1f, 0.2f, -1.0f }
    };
    static const uint8_t rgb[6][3] = {
        { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 },
        { 255, 255, 0 }, { 255, 0, 255 }, { 0, 255, 255 }
    };
    static const uint8_t gray[3] = { 100, 100, 100 };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    utc u[6];
    uint8_t out[SIZE * SIZE * 4];
    int order, f;

    assert(c != NULL);
    for (order = 0; order < 2; ++order) {
        uint32_t name = 80U + (uint32_t)order;

        scene_begin(&p);
        if (order == 0)
            generate_params(&p, name);
        pk_fill(&p, name, 0, 8, 8, 255, 0, 0, 255);
        pk_fill(&p, name, 1, 4, 4, 0, 255, 0, 255);
        pk_param(&p, name, 0x2801, 0x2700); /* NEAREST_MIPMAP_NEAREST */
        pk_param(&p, name, 0x2800, 0x2600);
        if (order == 1)
            generate_params(&p, name);
        pk_param(&p, name, MW_GL_TEXTURE_MIN_LOD, F(1.0f));
        pk_stage(&p, 0, name, 1, MW_GL_REPLACE);
        draw_const(&p);
        run(c, &p, out);
        expect_px(out, 3, 3, 0, 255, 0, 2, order ? "2D chain, parameters last" :
                                                    "2D chain, parameters first");
    }

    for (order = 0; order < 2; ++order) {
        uint32_t name = 90U + (uint32_t)order;

        scene_begin(&p);
        if (order == 0) {
            generate_params(&p, name);
            pk_param(&p, name, 0x2801, 0x2700);
            pk_param(&p, name, 0x2800, 0x2600);
            pk_param(&p, name, MW_GL_TEXTURE_MIN_LOD, F(1.0f));
        }
        for (f = 0; f < 6; ++f) {
            pk_cube_level(&p, name, (uint32_t)f, 0, 4, gray);
            pk_cube_level(&p, name, (uint32_t)f, 1, 2, rgb[f]);
        }
        if (order == 1) {
            pk_param(&p, name, 0x2801, 0x2700);
            pk_param(&p, name, 0x2800, 0x2600);
            pk_param(&p, name, MW_GL_TEXTURE_MIN_LOD, F(1.0f));
            generate_params(&p, name);
        }
        pk_stage(&p, 0, name, 2, MW_GL_REPLACE);
        run(c, &p, out);
        for (f = 0; f < 6; ++f) {
            scene_begin(&p);
            tc_all(u, 0.0f, 0.0f);
            utc_const(&u[0], 2, dir[f][0], dir[f][1], dir[f][2], 1.0f);
            pk_quad(&p, u, 0.0f, normal_z);
            run(c, &p, out);
            expect_px(out, 3, 3, rgb[f][0], rgb[f][1], rgb[f][2], 2,
                      order ? "cube chain, parameters last" : "cube chain, parameters first");
        }
    }
    mw_host_destroy(c);
    printf("PASS: test_generated_mips_from_base\n");
}

/* A level the generator made stays a valid base: with no draw in between,
 * generation is switched off or the base level moves to it, and a non-mip
 * filter samples it. */
static void test_generated_level_as_new_base(void)
{
    static const uint8_t two[8] = { 255, 0, 0, 255, 0, 0, 255, 255 };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    int keep_generating;

    assert(c != NULL);
    for (keep_generating = 0; keep_generating < 2; ++keep_generating) {
        uint32_t name = 130U + (uint32_t)keep_generating;

        scene_begin(&p);
        pk_param(&p, name, 0x8191, 1); /* GL_GENERATE_MIPMAP */
        pk_image(&p, name, 0, 2, 1, two); /* level 1 is generated: 1x1, the average */
        pk_nearest(&p, name);
        if (!keep_generating)
            pk_param(&p, name, 0x8191, 0);
        pk_param(&p, name, MW_GL_TEXTURE_BASE_LEVEL, 1);
        pk_stage(&p, 0, name, 1, MW_GL_REPLACE);
        draw_const(&p);
        run(c, &p, out);
        expect_px(out, 3, 3, 128, 0, 128, 2,
                  keep_generating ? "generated level as base, still generating" :
                                    "generated level as base, generation off");
    }
    mw_host_destroy(c);
    printf("PASS: test_generated_level_as_new_base\n");
}

/* The default texture (name 0) as a cube map: six distinct faces that
 * coexist with a named cube map and survive switching between the two. */
static void test_default_cube_faces(void)
{
    static const float dir[6][3] = {
        { 1.0f, 0.2f, 0.1f }, { -1.0f, 0.1f, 0.3f }, { 0.1f, 1.0f, 0.2f },
        { 0.2f, -1.0f, 0.1f }, { 0.1f, 0.2f, 1.0f }, { -0.1f, 0.2f, -1.0f }
    };
    static const uint8_t named[6][3] = {
        { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 },
        { 255, 255, 0 }, { 255, 0, 255 }, { 0, 255, 255 }
    };
    static const uint8_t standard[6][3] = {
        { 0, 255, 255 }, { 255, 0, 255 }, { 255, 255, 0 },
        { 0, 0, 255 }, { 0, 255, 0 }, { 255, 0, 0 }
    };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    utc u[6];
    uint8_t out[SIZE * SIZE * 4];
    int round, f;

    assert(c != NULL);
    scene_begin(&p);
    pk_nearest(&p, 0);
    for (f = 0; f < 6; ++f)
        pk_cube_level(&p, 0, (uint32_t)f, 0, 1, standard[f]);
    upload_cube(&p, 120);
    run(c, &p, out);
    for (round = 0; round < 3; ++round) {
        uint32_t name = round == 1 ? 120U : 0U;
        const uint8_t (*expect)[3] = round == 1 ? named : standard;

        scene_begin(&p);
        pk_stage(&p, 0, name, 2, MW_GL_REPLACE);
        run(c, &p, out);
        for (f = 0; f < 6; ++f) {
            scene_begin(&p);
            tc_all(u, 0.0f, 0.0f);
            utc_const(&u[0], 2, dir[f][0], dir[f][1], dir[f][2], 1.0f);
            pk_quad(&p, u, 0.0f, normal_z);
            run(c, &p, out);
            expect_px(out, 3, 3, expect[f][0], expect[f][1], expect[f][2], 2,
                      round == 1 ? "named cube beside the default cube" : "default cube face");
        }
    }
    mw_host_destroy(c);
    printf("PASS: test_default_cube_faces\n");
}

/* The effective LOD bias is limited to the reported range: 8 up and down.
 * Five levels of a 16 by 16 texture, nearest mip selection.  A texture
 * coordinate that spans s1 over eight pixels is a footprint of 2 * s1 texels,
 * so lambda is log2(2 * s1) before the bias. */
static void bias_scene(mw_ctx *c, pk *p, uint8_t *out, float s1, float bias)
{
    utc u[6];
    uint32_t w[2];

    scene_begin(p);
    w[0] = 0;
    w[1] = F(bias);
    pk_state(p, MW_TEXTURE_LOD_BIAS, 2, w);
    tc_all(u, 0.0f, 0.0f);
    utc_ramp(&u[0], 0.0f, s1, 0.5f, 0.5f);
    pk_quad(p, u, 0.0f, normal_z);
    run(c, p, out);
}

static void test_lod_bias_clamp(void)
{
    static const uint8_t col[5][3] = {
        { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 0 },
        { 255, 0, 255 }
    };
    static const struct { float s1, bias; int level; const char *what; } cases[] = {
        { 0x1p-7f, 7.0f, 1, "bias +7 is not clamped" },
        { 0x1p-7f, 8.0f, 2, "bias +8" },
        { 0x1p-7f, 9.0f, 2, "bias +9 is limited to +8" },
        { 0x1p-7f, 16.0f, 2, "bias +16 is limited to +8" },
        { 0x1p-9f, 9.0f, 0, "bias +9 on a small footprint" },
        { 1024.0f, -7.0f, 4, "bias -7 is not clamped" },
        { 1024.0f, -8.0f, 3, "bias -8" },
        { 1024.0f, -9.0f, 3, "bias -9 is limited to -8" },
        { 1024.0f, -16.0f, 3, "bias -16 is limited to -8" },
    };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    uint32_t l;
    size_t i;

    assert(c != NULL);
    scene_begin(&p);
    for (l = 0; l < 5; ++l)
        pk_fill(&p, 110, l, 16U >> l, 16U >> l, col[l][0], col[l][1], col[l][2], 255);
    pk_param(&p, 110, 0x2801, 0x2700); /* NEAREST_MIPMAP_NEAREST */
    pk_param(&p, 110, 0x2800, 0x2600);
    pk_stage(&p, 0, 110, 1, MW_GL_REPLACE);
    run(c, &p, out);
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        bias_scene(c, &p, out, cases[i].s1, cases[i].bias);
        expect_px(out, 3, 3, col[cases[i].level][0], col[cases[i].level][1],
                  col[cases[i].level][2], 2, cases[i].what);
    }
    mw_host_destroy(c);
    printf("PASS: test_lod_bias_clamp\n");
}

/* The default texture takes part in the extended path, and a unit whose
 * requested sampler cannot be honoured is not sampled at level 0 instead. */
static void test_default_texture_and_rejected_sampler(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    combine cb;

    assert(c != NULL);
    scene_begin(&p);
    pk_solid(&p, 0, 50, 100, 200, 255);
    combine_init(&cb);
    cb.rgb = cb.alpha = MW_GL_REPLACE;
    cb.src_rgb[0] = cb.src_alpha[0] = 0x1702; /* GL_TEXTURE */
    pk_stage(&p, 0, 0, 1, MW_GL_COMBINE);
    pk_combine(&p, 0, &cb);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 50, 100, 200, 2, "default texture in the extended path");

    /* The base level is not defined. */
    scene_begin(&p);
    pk_fill(&p, 95, 0, 4, 4, 255, 0, 0, 255);
    pk_nearest(&p, 95);
    pk_param(&p, 95, MW_GL_TEXTURE_BASE_LEVEL, 1);
    pk_stage(&p, 0, 95, 1, MW_GL_REPLACE);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 255, 255, 255, 2, "undefined base level is not level 0");

    /* The base level lies past the maximum level. */
    scene_begin(&p);
    pk_fill(&p, 96, 0, 4, 4, 255, 0, 0, 255);
    pk_fill(&p, 96, 2, 1, 1, 255, 0, 0, 255);
    pk_nearest(&p, 96);
    pk_param(&p, 96, MW_GL_TEXTURE_BASE_LEVEL, 2);
    pk_param(&p, 96, MW_GL_TEXTURE_MAX_LEVEL, 1);
    pk_stage(&p, 0, 96, 1, MW_GL_REPLACE);
    draw_const(&p);
    run(c, &p, out);
    expect_px(out, 3, 3, 255, 255, 255, 2, "base level above the maximum level");
    mw_host_destroy(c);
    printf("PASS: test_default_texture_and_rejected_sampler\n");
}

/* Flat shading takes the provoking vertex's specular colour of the face that
 * is drawn: the back face of a two-sided lit polygon has none here. */
static void test_flat_specular_facing(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[SIZE * SIZE * 4];
    uint32_t w[26];
    utc u[6];
    int back;

    assert(c != NULL);
    for (back = 0; back < 2; ++back) {
        scene_begin(&p);
        pk_solid(&p, 50, 0, 0, 0, 255);
        pk_stage(&p, 0, 50, 1, MW_GL_MODULATE);
        w[0] = 0x1d00U; /* GL_FLAT */
        pk_state(&p, MW_SHADE_MODEL, 1, w);
        w[0] = back ? 0x0900U : 0x0901U; /* GL_CW, GL_CCW */
        pk_state(&p, MW_FRONT_FACE, 1, w);
        w[0] = 1;
        pk_state(&p, MW_LIGHTING, 1, w);
        memset(w, 0, sizeof(w));
        w[0] = 0; w[1] = 1;
        w[5] = F(1.0f);
        w[9] = F(1.0f);
        w[10] = w[11] = w[12] = w[13] = F(1.0f);
        w[16] = F(1.0f);
        w[20] = F(-1.0f);
        w[22] = F(180.0f);
        w[23] = F(1.0f);
        pk_state(&p, MW_LIGHT, 26, w);
        memset(w, 0, sizeof(w));
        w[0] = 0;
        w[4] = F(1.0f);
        w[8] = F(1.0f);
        w[9] = w[10] = w[11] = w[12] = F(1.0f);
        w[16] = F(1.0f);
        w[17] = F(8.0f);
        pk_state(&p, MW_MATERIAL, 18, w);
        memset(w, 0, sizeof(w));
        w[3] = F(1.0f);
        w[5] = 1; /* two-sided */
        pk_state(&p, MW_LIGHT_MODEL, 6, w);
        w[0] = MW_GL_SEPARATE_SPECULAR_COLOR;
        pk_state(&p, MW_LIGHT_MODEL_COLOR_CONTROL, 1, w);
        tc_all(u, 0.5f, 0.5f);
        pk_quad(&p, u, 0.0f, normal_z);
        run(c, &p, out);
        if (back)
            expect_px(out, 3, 3, 0, 0, 0, 2, "flat back face has no specular");
        else
            expect_px(out, 3, 3, 255, 255, 255, 4, "flat front face has specular");
    }
    mw_host_destroy(c);
    printf("PASS: test_flat_specular_facing\n");
}

/* Without the new words a draw is identical to the same draw made with them
 * left at their defaults. */
static void test_defaults_unchanged(void)
{
    mw_ctx *a = mw_host_create(SIZE, SIZE);
    mw_ctx *b = mw_host_create(SIZE, SIZE);
    static pk p;
    utc u[6];
    uint8_t out_a[SIZE * SIZE * 4], out_b[SIZE * SIZE * 4];
    uint8_t checker[16] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255 };
    combine cb;
    uint32_t w[17];
    int i;

    assert(a != NULL && b != NULL);
    for (i = 0; i < 2; ++i) {
        scene_begin(&p);
        pk_image(&p, 1, 0, 2, 2, checker);
        pk_nearest(&p, 1);
        pk_stage(&p, 0, 1, 1, MW_GL_MODULATE);
        if (i) {
            /* Explicit defaults of every new key. */
            combine_init(&cb);
            combine_words(w, 0, &cb);
            pk_state(&p, MW_TEXTURE_COMBINE, 17, w);
            w[0] = 0; w[1] = F(0.0f);
            pk_state(&p, MW_TEXTURE_LOD_BIAS, 2, w);
            w[0] = MW_GL_SINGLE_COLOR;
            pk_state(&p, MW_LIGHT_MODEL_COLOR_CONTROL, 1, w);
        }
        tc_all(u, 0.0f, 0.0f);
        utc_ramp(&u[0], 0.0f, 1.0f, 0.0f, 1.0f);
        pk_quad(&p, u, 0.0f, normal_z);
        run(i ? b : a, &p, i ? out_b : out_a);
    }
    assert(memcmp(out_a, out_b, sizeof(out_a)) == 0);
    mw_host_destroy(a);
    mw_host_destroy(b);
    printf("PASS: test_defaults_unchanged\n");
}

static uint32_t batched_seed;

static uint32_t rnd(uint32_t n)
{
    batched_seed = batched_seed * 1664525U + 1013904223U;
    return (batched_seed >> 12) % n;
}

static float rndf(float lo, float hi)
{
    return lo + (hi - lo) * (float)rnd(4097U) / 4096.0f;
}

static void state1(pk *p, uint32_t key, uint32_t value)
{
    pk_state(p, key, 1, &value);
}

/* Smooth textures with full chains: names 1..4 are 2D, 5 is a cube map. */
static void batched_textures(mw_ctx *c, pk *p)
{
    static const uint32_t internal[5] = { 0x1908U, 0x1907U, 0x190aU, 0x1909U, 0x1908U };
    static uint8_t image[16 * 16 * 4];
    uint32_t name, level, face, x, y, k;

    for (name = 1U; name <= 5U; ++name) {
        for (face = 0U; face < (name == 5U ? 6U : 1U); ++face) {
            for (level = 0U; level < (name == 5U ? 1U : 5U); ++level) {
                const uint32_t size = 16U >> level;

                for (y = 0U; y < size; ++y)
                    for (x = 0U; x < size; ++x)
                        for (k = 0U; k < 4U; ++k)
                            image[(y * size + x) * 4U + k] = (uint8_t)(128.0f + 100.0f *
                                sinf((float)(x << level) * 0.39f * (float)(1U + (k & 1U)) +
                                     (float)(y << level) * 0.39f + (float)(k + name + face)));
                pk_init(p);
                if (name == 5U)
                    pk_cube_image(p, name, face, size, size, internal[name - 1U], image);
                else
                    pk_image_internal(p, name, level, size, size, internal[name - 1U], image);
                pk_begin(p, MW_PRESENT, 0);
                assert(mw_host_submit(c, p->b, pk_end(p)) == MW_STATUS_OK);
            }
        }
    }
}

/* A random state: `ext` asks for the GL 1.3 path. */
static void batched_state(pk *p, int ext)
{
    static const uint32_t env[5] = { 0x1e01U, 0x2100U, 0x2101U, 0x0be2U, 0x0104U };
    static const uint32_t compare[8] = {
        0x201U, 0x203U, 0x203U, 0x203U, 0x204U, 0x206U, 0x205U, 0x207U
    };
    static const uint32_t minify[6] = { 0x2600U, 0x2601U, 0x2700U, 0x2701U, 0x2702U, 0x2703U };
    static const uint32_t wraps[5] = {
        MW_GL_REPEAT, MW_GL_CLAMP, MW_GL_CLAMP_TO_EDGE, MW_GL_MIRRORED_REPEAT,
        MW_GL_CLAMP_TO_BORDER
    };
    static const uint32_t modes[12] = {
        MW_GL_REPLACE, MW_GL_MODULATE, MW_GL_ADD, MW_GL_ADD_SIGNED, MW_GL_INTERPOLATE,
        MW_GL_SUBTRACT, MW_GL_MODULATE_ADD_ATI, MW_GL_MODULATE_SIGNED_ADD_ATI,
        MW_GL_MODULATE_SUBTRACT_ATI, MW_GL_DOT3_RGB, MW_GL_DOT3_RGBA, MW_GL_DOT3_RGB_EXT
    };
    static const uint32_t sources[5] = {
        0x1702U, MW_GL_CONSTANT, MW_GL_PRIMARY_COLOR, MW_GL_PREVIOUS, MW_GL_TEXTURE0
    };
    uint32_t w[4], unit, name, k;

    for (name = 1U; name <= 5U; ++name) {
        pk_param(p, name, 0x2801, name == 5U ? 0x2601U : minify[rnd(6U)]);
        pk_param(p, name, 0x2800, 0x2600U + rnd(2U));
        pk_param(p, name, MW_GL_TEXTURE_WRAP_S, wraps[rnd(ext ? 5U : 3U)]);
        pk_param(p, name, MW_GL_TEXTURE_WRAP_T, wraps[rnd(ext ? 5U : 3U)]);
        pk_param(p, name, MW_GL_TEXTURE_MAX_ANISOTROPY,
                 F(ext && rnd(2U) ? (float)(1U + rnd(16U)) : 1.0f));
    }
    for (unit = 0U; unit < 6U; ++unit) {
        const int on = rnd(4U) != 0U && unit < (ext ? 6U : 2U);
        const int cube = ext && on && rnd(5U) == 0U;
        uint32_t bias[2];

        pk_stage(p, unit, cube ? 5U : 1U + rnd(4U), on ? (cube ? 2U : 1U) : 0U,
                 ext && rnd(2U) ? MW_GL_COMBINE : env[rnd(5U)]);
        pk_env_color(p, unit, rndf(0, 1), rndf(0, 1), rndf(0, 1), rndf(0, 1));
        bias[0] = unit;
        bias[1] = F(ext && rnd(4U) == 0U ? rndf(-2.0f, 2.0f) : 0.0f);
        pk_state(p, MW_TEXTURE_LOD_BIAS, 2, bias);
        if (ext) {
            combine cb;

            combine_init(&cb);
            cb.rgb = modes[rnd(12U)];
            cb.alpha = modes[rnd(9U)];
            for (k = 0U; k < 3U; ++k) {
                cb.src_rgb[k] = sources[rnd(5U)];
                cb.src_alpha[k] = sources[rnd(5U)];
                cb.op_rgb[k] = MW_GL_SRC_COLOR + rnd(4U);
                cb.op_alpha[k] = MW_GL_SRC_ALPHA + rnd(2U);
            }
            cb.rgb_scale = (float)(1U << rnd(3U));
            cb.alpha_scale = (float)(1U << rnd(3U));
            pk_combine(p, unit, &cb);
        }
    }
    state1(p, MW_DEPTH_TEST, rnd(4U) != 0U);
    state1(p, MW_DEPTH_FUNC, compare[rnd(8U)]);
    state1(p, MW_DEPTH_MASK, rnd(4U) != 0U);
    state1(p, MW_BLEND, rnd(2U));
    w[0] = w[2] = rnd(2U) ? 0x302U : 1U;
    w[1] = w[3] = rnd(2U) ? 0x303U : 0x301U;
    pk_state(p, MW_BLEND_FACTORS, 4, w);
    state1(p, MW_SHADE_MODEL, 0x1d00U + rnd(2U));
    state1(p, MW_FOG, rnd(2U));
    state1(p, MW_FOG_MODE, rnd(3U) == 0U ? 0x2601U : 0x800U + rnd(2U));
    w[0] = F(rndf(0.0f, 2.0f));
    w[1] = F(rndf(0.0f, 0.4f));
    w[2] = F(rndf(0.5f, 2.0f));
    pk_state(p, MW_FOG_PARAMS, 3, w);
    for (k = 0U; k < 4U; ++k)
        w[k] = F(rndf(0.0f, 1.0f));
    pk_state(p, MW_FOG_COLOR, 4, w);
    state1(p, MW_SCISSOR, rnd(4U) == 0U);
    w[0] = rnd(10U); w[1] = rnd(10U); w[2] = 10U + rnd(20U); w[3] = 10U + rnd(20U);
    pk_state(p, MW_SCISSOR_BOX, 4, w);
}

/* `n` random triangles with colours, w and every unit's coordinates. */
static void batched_triangles(pk *p, uint32_t n)
{
    const uint32_t format = (2U << MW_PACK_POSITION) | (2U << MW_PACK_COLOR) |
        (1U << MW_PACK_TEX0) | (2U << MW_PACK_TEX1) | (2U << MW_PACK_TEX2) |
        (2U << MW_PACK_TEX3) | (1U << MW_PACK_TEX4) | (2U << MW_PACK_TEX5);
    static const uint8_t field[6] = { 1, 2, 2, 2, 1, 2 };
    const float scale = rndf(0.05f, 3.0f);
    uint32_t i, k, unit, constants, words;
    uint8_t *q;

    assert(mw_packed_layout(format, &constants, &words));
    q = pk_begin(p, MW_DRAW_PACKED, 12 + 4 * (constants + 3 * n * words));
    mw_put_be32(q, 4);
    mw_put_be32(q + 4, 3 * n);
    mw_put_be32(q + 8, format);
    q += 12;
    for (i = 0U; i < constants; ++i, q += 4)
        mw_put_bef(q, i == 2U ? 1.0f : 0.0f);
    for (i = 0U; i < 3U * n; ++i) {
        const float w = rndf(0.5f, 2.0f);

        mw_put_bef(q, rndf(-1.3f, 1.3f) * w);
        mw_put_bef(q + 4, rndf(-1.3f, 1.3f) * w);
        mw_put_bef(q + 8, rndf(-1.0f, 1.0f) * w);
        mw_put_bef(q + 12, w);
        q += 16;
        for (k = 0U; k < 4U; ++k, q += 4)
            mw_put_bef(q, rndf(0.0f, 1.0f));
        for (unit = 0U; unit < 6U; ++unit) {
            const uint32_t count = field[unit] == 1U ? 2U : 4U;

            for (k = 0U; k < count; ++k, q += 4)
                mw_put_bef(q, k == 3U ? 1.0f : rndf(-scale, scale));
        }
    }
}

/* The batched triangle renderer draws what the scalar loops draw.  Colours may
 * differ by rounding, which a combiner scale and later stages multiply, and a
 * nearest texel or a compare may go the other way on a boundary: a few pixels
 * in ten thousand.  Every pixel is covered by both or by neither. */
static void test_batched_matches_scalar(void)
{
    enum { W = 32, SCENES = 600 };
    static uint8_t out[2][W * W * 4];
    static pk p;
    mw_ctx *c = mw_host_create(W, W);
    unsigned scene, pass, ext, i;

    assert(c != NULL);
    batched_textures(c, &p);
    for (ext = 0U; ext < 2U; ++ext) {
        unsigned far_off = 0U, drawn = 0U;

        for (scene = 0U; scene < SCENES; ++scene) {
            for (pass = 0U; pass < 2U; ++pass) {
                batched_seed = scene * 7919U + ext * 104729U + 1U;
                minigl_raster_test_scalar_only(pass == 0U);
                for (i = 0U; i < 3U; ++i) {
                    pk_init(&p);
                    if (i == 0U) {      /* the last scene's state would mask the clear */
                        state1(&p, MW_SCISSOR, 0U);
                        state1(&p, MW_DEPTH_MASK, 1U);
                        pk_clear(&p, 0.5f, 0.5f, 0.5f);
                    }
                    batched_state(&p, (int)ext);
                    batched_triangles(&p, 2U);
                    pk_begin(&p, MW_PRESENT, 0);
                    assert(mw_host_submit(c, p.b, pk_end(&p)) == MW_STATUS_OK);
                }
                assert(mw_host_readback_rgba8(c, out[pass], sizeof(out[pass])) == MW_STATUS_OK);
            }
            for (i = 0U; i < W * W; ++i) {
                int worst = 0;
                unsigned k;

                for (k = 0U; k < 4U; ++k) {
                    int d = abs(out[0][4U * i + k] - out[1][4U * i + k]);

                    worst = d > worst ? d : worst;
                }
                far_off += worst > (ext ? 12 : 3);
                drawn += worst >= 0;
            }
            if (getenv("BATCHED_VERBOSE"))
                fprintf(stderr, "ext %u scene %u: %u off\n", ext, scene, far_off);
        }
        if (far_off * 2000U > drawn) {
            fprintf(stderr, "batched renderer, ext %u: %u of %u pixels differ\n", ext, far_off,
                    drawn);
            abort();
        }
        printf("batched renderer, ext %u: %u of %u pixels beyond rounding\n", ext, far_off, drawn);
    }
    minigl_raster_test_scalar_only(0);
    mw_host_destroy(c);
    printf("PASS: test_batched_matches_scalar\n");
}

/* One white quad over `clear`ed depth, by the scalar loops and in batches. */
static void batched_quad(mw_ctx *c, float z, const utc *u, uint8_t out[2][SIZE * SIZE * 4])
{
    static const float shade[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    static pk p;
    unsigned pass;

    for (pass = 0U; pass < 2U; ++pass) {
        minigl_raster_test_scalar_only(pass == 0U);
        scene_begin(&p);
        pk_quad_rgba(&p, u, z, normal_z, shade);
        run(c, &p, out[pass]);
    }
    minigl_raster_test_scalar_only(0);
}

/* A textured plane at the far end of the default 24-bit depth range passes
 * GL_LEQUAL against a cleared buffer, and still does after GL_ALWAYS wrote it. */
static void test_batched_far_plane(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[2][SIZE * SIZE * 4];
    utc u[6];
    unsigned pass;

    assert(c != NULL);
    tc_all(u, 0.5f, 0.5f);
    scene_begin(&p);
    pk_solid(&p, 1, 40, 80, 120, 255);
    pk_stage(&p, 0, 1, 1, MW_GL_REPLACE);
    state1(&p, MW_DEPTH_TEST, 1U);
    state1(&p, MW_DEPTH_MASK, 1U);
    state1(&p, MW_DEPTH_FUNC, 0x203U);
    run(c, &p, out[0]);
    batched_quad(c, 1.0f, u, out);
    for (pass = 0U; pass < 2U; ++pass)
        expect_px(out[pass], 3, 3, 40, 80, 120, 1, "far plane, GL_LEQUAL");

    /* GL_ALWAYS stores the far value; a second plane there still passes. */
    scene_begin(&p);
    state1(&p, MW_DEPTH_FUNC, 0x207U);
    pk_quad(&p, u, 1.0f, normal_z);
    state1(&p, MW_DEPTH_FUNC, 0x202U);
    pk_solid(&p, 2, 200, 100, 50, 255);
    pk_stage(&p, 0, 2, 1, MW_GL_REPLACE);
    pk_quad(&p, u, 1.0f, normal_z);
    run(c, &p, out[0]);
    expect_px(out[0], 3, 3, 200, 100, 50, 1, "far plane, GL_EQUAL after GL_ALWAYS");
    mw_host_destroy(c);
    printf("PASS: test_batched_far_plane\n");
}

/* Two units with a border on different axes: each reads its border on its own
 * axis only. */
static void test_batched_border_axes(void)
{
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[2][SIZE * SIZE * 4];
    utc u[6];
    unsigned name;

    assert(c != NULL);
    tc_all(u, 0.0f, 0.0f);
    scene_begin(&p);
    for (name = 1U; name <= 2U; ++name) {
        pk_fill(&p, name, 0, 1, 1, 255, 255, 255, 255);
        pk_param(&p, name, 0x2801, 0x2601U);
        pk_param(&p, name, 0x2800, 0x2601U);
        pk_param(&p, name, MW_GL_TEXTURE_WRAP_S, name == 1U ? MW_GL_CLAMP_TO_BORDER : MW_GL_REPEAT);
        pk_param(&p, name, MW_GL_TEXTURE_WRAP_T, name == 1U ? MW_GL_REPEAT : MW_GL_CLAMP_TO_BORDER);
        pk_stage(&p, name - 1U, name, 1, MW_GL_MODULATE);
    }
    run(c, &p, out[0]);
    /* Each unit mixes half of its black border: a quarter remains. */
    batched_quad(c, 0.0f, u, out);
    expect_px(out[0], 3, 3, 64, 64, 64, 1, "borders on two axes, scalar");
    expect_px(out[1], 3, 3, 64, 64, 64, 1, "borders on two axes, batched");
    mw_host_destroy(c);
    printf("PASS: test_batched_border_axes\n");
}

/* Coordinates where a fixed-point position could go wrong: far outside a
 * clamped texture, and just below a border texture's first texel. */
static void test_batched_coordinate_limits(void)
{
    static const uint8_t two[8] = { 255, 0, 0, 255, 0, 0, 255, 255 };
    static const struct { uint32_t filter, wrap; float s; int r, b; } cases[] = {
        { 0x2601U, MW_GL_CLAMP, -300000.0f, 255, 0 },
        { 0x2601U, MW_GL_CLAMP, 300000.0f, 0, 255 },
        { 0x2601U, MW_GL_CLAMP_TO_EDGE, -3.0e9f, 255, 0 },
        { 0x2600U, MW_GL_CLAMP_TO_BORDER, -0.0001f, 0, 0 },
        { 0x2600U, MW_GL_CLAMP_TO_BORDER, 1.0001f, 0, 0 },
        { 0x2600U, MW_GL_CLAMP_TO_BORDER, 0.0001f, 255, 0 },
    };
    mw_ctx *c = mw_host_create(SIZE, SIZE);
    static pk p;
    uint8_t out[2][SIZE * SIZE * 4];
    utc u[6];
    size_t i;

    assert(c != NULL);
    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        scene_begin(&p);
        pk_image(&p, 1, 0, 2, 1, two);
        pk_param(&p, 1, 0x2801, cases[i].filter);
        pk_param(&p, 1, 0x2800, cases[i].filter);
        pk_param(&p, 1, MW_GL_TEXTURE_WRAP_S, cases[i].wrap);
        pk_param(&p, 1, MW_GL_TEXTURE_WRAP_T, MW_GL_CLAMP_TO_EDGE);
        pk_stage(&p, 0, 1, 1, MW_GL_REPLACE);
        run(c, &p, out[0]);
        tc_all(u, cases[i].s, 0.5f);
        batched_quad(c, 0.0f, u, out);
        expect_px(out[0], 3, 3, cases[i].r, 0, cases[i].b, 1, "coordinate limit, scalar");
        expect_px(out[1], 3, 3, cases[i].r, 0, cases[i].b, 1, "coordinate limit, batched");
    }
    mw_host_destroy(c);
    printf("PASS: test_batched_coordinate_limits\n");
}

int main(void)
{
    test_features_request();
    test_validate_stage_and_state();
    test_validate_texture_params();
    test_validate_formats_and_cube();
    test_validate_draw_forms();
    test_decode_packed_units();
    test_decode_indexed_and_lowered();
    test_pixel_formats();
    test_six_units();
    test_combiner();
    test_combiner_base_formats();
    test_classic_class_store();
    test_classic_alpha_luminance_env();
    test_cube_map();
    test_wrap_modes();
    test_lod_controls();
    test_level1_only_texture();
    test_anisotropy();
    test_anisotropy_isotropic_square();
    test_separate_specular();
    test_defaults_unchanged();
    test_batched_far_plane();
    test_batched_border_axes();
    test_batched_coordinate_limits();
    test_batched_matches_scalar();
    test_crossbar_unusable_unit();
    test_normal_map_scaling();
    test_generated_mips_from_base();
    test_default_texture_and_rejected_sampler();
    test_flat_specular_facing();
    test_default_cube_faces();
    test_lod_bias_clamp();
    test_generated_level_as_new_base();
    printf("ALL GL 1.3 texturing tests PASSED!\n");
    return 0;
}
