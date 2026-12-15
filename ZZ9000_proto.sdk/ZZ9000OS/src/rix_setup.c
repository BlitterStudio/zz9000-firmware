/*
 * RasterIX triangle setup for ZZ9000.
 * Derived from RasterIX by ToNi3141; SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "rix_setup.h"

#include <math.h>
#include <string.h>
#define RIX_EDGE_SHIFT 5
#define RIX_EDGE_HALF 16
#define RIX_EDGE_ONE 32

typedef struct RixPoint { int32_t x, y; } RixPoint;

static int32_t rix_fixed_coordinate(float value)
{
    /* This reproduces RasterIX Veci::createFromVec's cast semantics. */
    return (int32_t)(value * (float)RIX_EDGE_ONE + 0.5f);
}

static int32_t rix_edge(const RixPoint *a, const RixPoint *b, const RixPoint *c)
{
    uint32_t dx_ca = (uint32_t)c->x - (uint32_t)a->x;
    uint32_t dy_ba = (uint32_t)b->y - (uint32_t)a->y;
    uint32_t dy_ca = (uint32_t)c->y - (uint32_t)a->y;
    uint32_t dx_ba = (uint32_t)b->x - (uint32_t)a->x;

    /* RasterIX consumes the low 32 bits of this signed fixed-point cross
     * product.  Perform it unsigned so large legal coordinates cannot invoke
     * C signed-overflow UB before that target-width truncation. */
    return (int32_t)(dx_ca * dy_ba - dy_ca * dx_ba);
}

static uint32_t rix_float_bits(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

#define RIX_C(x) ((float)(x) / 255.0f)
#define RIX_C8(x) RIX_C(x), RIX_C(x+1), RIX_C(x+2), RIX_C(x+3), RIX_C(x+4), RIX_C(x+5), RIX_C(x+6), RIX_C(x+7)
#define RIX_C64(x) RIX_C8(x), RIX_C8(x+8), RIX_C8(x+16), RIX_C8(x+24), RIX_C8(x+32), RIX_C8(x+40), RIX_C8(x+48), RIX_C8(x+56)

static const float s_rix_u8_to_float[256] = {
    RIX_C64(0), RIX_C64(64), RIX_C64(128), RIX_C64(192)
};

#undef RIX_C64
#undef RIX_C8
#undef RIX_C

static inline float rix_color_component(uint32_t rgba, unsigned int index)
{
    return s_rix_u8_to_float[(rgba >> (24U - index * 8U)) & 0xffU];
}

/* Barycentric weights of vertices 1 and 2 (and their x/y gradients), the
 * only ones the plane equations below use. */
typedef struct RixNormals {
    float n1, n2, nx1, nx2, ny1, ny2;
} RixNormals;

/* A + (B-A)*w1 + (C-A)*w2 and its x and y gradients, written as float bits.
 * The stores go straight from the float registers. */
static inline __attribute__((always_inline)) void
rix_plane(uint32_t *words, unsigned int word, unsigned int word_x,
          unsigned int word_y, float a, float b, float c, const RixNormals *n)
{
    float d1 = b - a;
    float d2 = c - a;
    float plane = a + d1 * n->n1 + d2 * n->n2;
    float plane_x = d1 * n->nx1 + d2 * n->nx2;
    float plane_y = d1 * n->ny1 + d2 * n->ny2;

    memcpy(&words[word], &plane, sizeof(uint32_t));
    memcpy(&words[word_x], &plane_x, sizeof(uint32_t));
    memcpy(&words[word_y], &plane_y, sizeof(uint32_t));
}

static inline __attribute__((always_inline)) void
rix_setup_texture_planes(RixTriangle *triangle, const RixVertex *v0,
                         const RixVertex *v1, const RixVertex *v2,
                         const RixNormals *normals)
{
    float s0 = v0->s, s1 = v1->s, s2 = v2->s;
    float t0 = v0->t, t1 = v1->t, t2 = v2->t;
    float w_length = sqrtf(v0->w * v0->w + v1->w * v1->w + v2->w * v2->w);
    float w_scale = 1.0f / (w_length > 1e-30f ? w_length : 1e-30f);
    float w0, w1, w2;
    float tex0[3], tex1[3], tex2[3];
    unsigned int i;

    /* Below +/-4 no extremum can trigger wrapping. OR is an inexpensive
     * upper bound on the unsigned magnitudes; false positives, including
     * infinities and NaNs, use the original ordered comparisons. */
    uint32_t extent = (rix_float_bits(s0) | rix_float_bits(s1) | rix_float_bits(s2) |
                       rix_float_bits(t0) | rix_float_bits(t1) | rix_float_bits(t2)) & 0x7fffffffU;
    if (extent > 0x40800000U) {
        float min_s = s0 < s1 ? (s0 < s2 ? s0 : s2) : (s1 < s2 ? s1 : s2);
        float max_s = s0 > s1 ? (s0 > s2 ? s0 : s2) : (s1 > s2 ? s1 : s2);
        float min_t = t0 < t1 ? (t0 < t2 ? t0 : t2) : (t1 < t2 ? t1 : t2);
        float max_t = t0 > t1 ? (t0 > t2 ? t0 : t2) : (t1 > t2 ? t1 : t2);

        if (isfinite(min_s) && min_s < -4.0f) {
            float offset = truncf(min_s);
            s0 -= offset; s1 -= offset; s2 -= offset;
        }
        if (isfinite(min_t) && min_t < -4.0f) {
            float offset = truncf(min_t);
            t0 -= offset; t1 -= offset; t2 -= offset;
        }
        if (isfinite(max_s) && max_s > 4.0f) {
            float offset = truncf(max_s);
            s0 -= offset; s1 -= offset; s2 -= offset;
        }
        if (isfinite(max_t) && max_t > 4.0f) {
            float offset = truncf(max_t);
            t0 -= offset; t1 -= offset; t2 -= offset;
        }
    }
    w0 = v0->w * w_scale;
    w1 = v1->w * w_scale;
    w2 = v2->w * w_scale;
    tex0[0] = s0 * w0; tex0[1] = t0 * w0; tex0[2] = v0->q * w0;
    tex1[0] = s1 * w1; tex1[1] = t1 * w1; tex1[2] = v1->q * w1;
    tex2[0] = s2 * w2; tex2[1] = t2 * w2; tex2[2] = v2->q * w2;
    for (i = 0U; i < 3U; ++i)
        rix_plane(triangle->words, RIX_WORD_TEXTURE + i, RIX_WORD_TEXTURE_X + i,
                  RIX_WORD_TEXTURE_Y + i, tex0[i], tex1[i], tex2[i], normals);
}

/* One axis of rix_setup_texture_exceeds: the whole-tile adjustment above moves
 * every coordinate by the truncated minimum (below -4) and maximum (above 4). */
static int rix_axis_exceeds(const float *c, unsigned count, float limit)
{
    float min_c = c[0], max_c = c[0], shift = 0.0f;
    unsigned i;

    for (i = 1U; i < count; ++i) {
        if (c[i] < min_c) min_c = c[i];
        if (c[i] > max_c) max_c = c[i];
    }
    if (min_c >= -4.0f && max_c <= 4.0f)
        return 0;
    if (isfinite(min_c) && min_c < -4.0f)
        shift += truncf(min_c);
    if (isfinite(max_c) && max_c > 4.0f)
        shift += truncf(max_c);
    for (i = 0U; i < count; ++i)
        if (fabsf(c[i] - shift) > limit)
            return 1;
    return 0;
}

int rix_setup_texture_exceeds(const RixVertex *v, unsigned count, float limit)
{
    float s[3], t[3];
    unsigned i;

    if (count == 0U || count > 3U)
        return 0;
    for (i = 0U; i < count; ++i) {
        s[i] = v[i].s;
        t[i] = v[i].t;
    }
    return rix_axis_exceeds(s, count, limit) || rix_axis_exceeds(t, count, limit);
}


/* The colour planes of a descriptor.  wx1, wx2, wy1 and wy2 are the x and y
 * increments of the edge functions of vertices 1 and 2 (their signs fix the
 * gradients of a constant colour). */
static inline __attribute__((always_inline)) void
rix_setup_color_planes(RixTriangle *triangle, const RixVertex *v0, const RixVertex *v1,
                       const RixVertex *v2, const RixNormals *normals,
                       int32_t wx1, int32_t wx2, int32_t wy1, int32_t wy2)
{
    unsigned int i;

    if (v0->rgba == v1->rgba && v0->rgba == v2->rgba) {
        /* Equal vertex colours: both differences are +0, so the plane value
         * is the colour itself (A + (+/-0) + (+/-0) == A for a colour
         * A >= +0) and each gradient is the sum of two signed zeros, -0
         * exactly when both weights' gradients are negative. */
        uint32_t gradient_x = (wx1 < 0 && wx2 < 0) ? 0x80000000U : 0U;
        uint32_t gradient_y = (wy1 < 0 && wy2 < 0) ? 0x80000000U : 0U;

        for (i = 0U; i < 4U; ++i) {
            float value = rix_color_component(v0->rgba, i);

            memcpy(&triangle->words[RIX_WORD_COLOR + i], &value, sizeof(uint32_t));
            triangle->words[RIX_WORD_COLOR_X + i] = gradient_x;
            triangle->words[RIX_WORD_COLOR_Y + i] = gradient_y;
        }
    } else {
        for (i = 0U; i < 4U; ++i)
            rix_plane(triangle->words, RIX_WORD_COLOR + i, RIX_WORD_COLOR_X + i,
                      RIX_WORD_COLOR_Y + i,
                      rix_color_component(v0->rgba, i), rix_color_component(v1->rgba, i),
                      rix_color_component(v2->rgba, i), normals);
    }
}

int rix_setup_triangle(RixTriangle *triangle, const RixVertex *v0,
                       const RixVertex *v1, const RixVertex *v2,
                       const RixScissor *scissor)
{
    RixPoint p0, p1, p2, origin;
    int32_t area, sign, start_x, start_y, end_x, end_y;
    int32_t wi[3], wx[3], wy[3];
    RixNormals normals;
    float area_inv;
    unsigned int i;

    if (triangle == NULL || v0 == NULL || v1 == NULL || v2 == NULL) {
        return 0;
    }
    p0.x = rix_fixed_coordinate(v0->x); p0.y = rix_fixed_coordinate(v0->y);
    p1.x = rix_fixed_coordinate(v1->x); p1.y = rix_fixed_coordinate(v1->y);
    p2.x = rix_fixed_coordinate(v2->x); p2.y = rix_fixed_coordinate(v2->y);
    area = rix_edge(&p0, &p1, &p2);
    sign = area <= 0 ? -1 : 1;
    area *= sign;
    if (area <= 0) {
        return 0;
    }

    start_x = p0.x < p1.x ? p0.x : p1.x;
    start_x = start_x < p2.x ? start_x : p2.x;
    start_y = p0.y < p1.y ? p0.y : p1.y;
    start_y = start_y < p2.y ? start_y : p2.y;
    end_x = p0.x > p1.x ? p0.x : p1.x;
    end_x = end_x > p2.x ? end_x : p2.x;
    end_y = p0.y > p1.y ? p0.y : p1.y;
    end_y = end_y > p2.y ? end_y : p2.y;

    start_x += RIX_EDGE_HALF; start_y += RIX_EDGE_HALF;
    end_x += RIX_EDGE_ONE + RIX_EDGE_HALF; end_y += RIX_EDGE_ONE + RIX_EDGE_HALF;
    if (scissor != NULL && scissor->enabled) {
        int32_t sx0 = (int32_t)scissor->start_x << RIX_EDGE_SHIFT;
        int32_t sy0 = (int32_t)scissor->start_y << RIX_EDGE_SHIFT;
        int32_t sx1 = (int32_t)scissor->end_x << RIX_EDGE_SHIFT;
        int32_t sy1 = (int32_t)scissor->end_y << RIX_EDGE_SHIFT;
        int32_t clipped_start_x = start_x > sx0 ? start_x : sx0;
        int32_t clipped_start_y = start_y > sy0 ? start_y : sy0;
        int32_t clipped_end_x = end_x < sx1 ? end_x : sx1;
        int32_t clipped_end_y = end_y < sy1 ? end_y : sy1;
        if (clipped_start_x >= clipped_end_x || clipped_start_y >= clipped_end_y) {
            return 0;
        }
        start_x = clipped_start_x;
        start_y = clipped_start_y;
        end_x = clipped_end_x;
        end_y = clipped_end_y;
    }

    /* Every descriptor word except the reserved word 0 is written below. */
    triangle->words[RIX_WORD_RESERVED] = 0U;
    triangle->words[RIX_WORD_BB_START] = ((uint32_t)(uint16_t)(start_y >> RIX_EDGE_SHIFT) << 16) |
                                         (uint16_t)(start_x >> RIX_EDGE_SHIFT);
    triangle->words[RIX_WORD_BB_END] = ((uint32_t)(uint16_t)(end_y >> RIX_EDGE_SHIFT) << 16) |
                                       (uint16_t)(end_x >> RIX_EDGE_SHIFT);
    /* RasterIX reloads these through unsigned descriptor fields before
     * calculating edge origins; preserve that upstream off-screen behavior. */
    origin.x = (int32_t)(uint16_t)(start_x >> RIX_EDGE_SHIFT) << RIX_EDGE_SHIFT;
    origin.y = (int32_t)(uint16_t)(start_y >> RIX_EDGE_SHIFT) << RIX_EDGE_SHIFT;
    wi[0] = rix_edge(&p1, &p2, &origin) * sign;
    wi[1] = rix_edge(&p2, &p0, &origin) * sign;
    wi[2] = rix_edge(&p0, &p1, &origin) * sign;
    wx[0] = (p2.y - p1.y) * RIX_EDGE_ONE * sign;
    wx[1] = (p0.y - p2.y) * RIX_EDGE_ONE * sign;
    wx[2] = (p1.y - p0.y) * RIX_EDGE_ONE * sign;
    wy[0] = (p1.x - p2.x) * RIX_EDGE_ONE * sign;
    wy[1] = (p2.x - p0.x) * RIX_EDGE_ONE * sign;
    wy[2] = (p0.x - p1.x) * RIX_EDGE_ONE * sign;
    area_inv = 1.0f / (float)area;
    normals.n1 = (float)wi[1] * area_inv;
    normals.n2 = (float)wi[2] * area_inv;
    normals.nx1 = (float)wx[1] * area_inv;
    normals.nx2 = (float)wx[2] * area_inv;
    normals.ny1 = (float)wy[1] * area_inv;
    normals.ny2 = (float)wy[2] * area_inv;
    /* The top-left rule is applied by Rasterizer.v itself: an edge counts a
     * pixel with W == 0 only when its X/Y increments mark it inclusive
     * (edge*Inclusive).  The descriptor therefore carries the unbiased
     * edge-function values, as upstream's Rasterizer::rasterize does. */
    for (i = 0U; i < 3U; ++i) {
        triangle->words[RIX_WORD_W_INIT + i] = (uint32_t)wi[i];
        triangle->words[RIX_WORD_W_X + i] = (uint32_t)wx[i];
        triangle->words[RIX_WORD_W_Y + i] = (uint32_t)wy[i];
    }

    /* Planes from the differences to vertex 0: the barycentric weights sum
     * to one and their gradients to zero, so A*w0 + B*w1 + C*w2 collapses
     * to A + (B-A)*w1 + (C-A)*w2 -- two multiplies per output word instead
     * of three, across colour, depth and texture (the form Xanxi's
     * librixgpu 1.5 `rix_desc_delta` uses). */
    rix_setup_color_planes(triangle, v0, v1, v2, &normals, wx[1], wx[2], wy[1], wy[2]);
    rix_plane(triangle->words, RIX_WORD_DEPTH, RIX_WORD_DEPTH_X, RIX_WORD_DEPTH_Y,
              v0->z, v1->z, v2->z, &normals);
    rix_plane(triangle->words, RIX_WORD_DEPTH + 1U, RIX_WORD_DEPTH_X + 1U,
              RIX_WORD_DEPTH_Y + 1U, v0->w, v1->w, v2->w, &normals);
    rix_setup_texture_planes(triangle, v0, v1, v2, &normals);
    return 1;
}

/* The barycentric normals of the triangle of an already set-up descriptor,
 * whose bounding box start gives the edge origin, and the x and y increments
 * of the edge functions of vertices 1 and 2 (wx[0], wx[1], wy[0], wy[1]).
 * Returns 0 for a triangle of zero area. */
static inline __attribute__((always_inline)) int
rix_setup_normals(const RixTriangle *triangle, const RixVertex *v0, const RixVertex *v1,
                  const RixVertex *v2, RixNormals *normals, int32_t *wx, int32_t *wy)
{
    RixPoint p0, p1, p2, origin;
    int32_t area, sign, wi1, wi2;
    float area_inv;
    uint32_t start;

    p0.x = rix_fixed_coordinate(v0->x); p0.y = rix_fixed_coordinate(v0->y);
    p1.x = rix_fixed_coordinate(v1->x); p1.y = rix_fixed_coordinate(v1->y);
    p2.x = rix_fixed_coordinate(v2->x); p2.y = rix_fixed_coordinate(v2->y);
    area = rix_edge(&p0, &p1, &p2);
    sign = area <= 0 ? -1 : 1;
    area *= sign;
    if (area <= 0)
        return 0;
    start = triangle->words[RIX_WORD_BB_START];
    origin.x = (int32_t)(uint16_t)start << RIX_EDGE_SHIFT;
    origin.y = (int32_t)(uint16_t)(start >> 16U) << RIX_EDGE_SHIFT;
    wi1 = rix_edge(&p2, &p0, &origin) * sign;
    wi2 = rix_edge(&p0, &p1, &origin) * sign;
    wx[0] = (p0.y - p2.y) * RIX_EDGE_ONE * sign;
    wx[1] = (p1.y - p0.y) * RIX_EDGE_ONE * sign;
    wy[0] = (p2.x - p0.x) * RIX_EDGE_ONE * sign;
    wy[1] = (p0.x - p1.x) * RIX_EDGE_ONE * sign;
    area_inv = 1.0f / (float)area;
    normals->n1 = (float)wi1 * area_inv;
    normals->n2 = (float)wi2 * area_inv;
    normals->nx1 = (float)wx[0] * area_inv;
    normals->nx2 = (float)wx[1] * area_inv;
    normals->ny1 = (float)wy[0] * area_inv;
    normals->ny2 = (float)wy[1] * area_inv;
    return 1;
}

int rix_setup_texture(RixTriangle *triangle, const RixVertex *v0,
                      const RixVertex *v1, const RixVertex *v2)
{
    RixNormals normals;
    int32_t wx[2], wy[2];

    if (triangle == NULL || v0 == NULL || v1 == NULL || v2 == NULL ||
        !rix_setup_normals(triangle, v0, v1, v2, &normals, wx, wy))
        return 0;
    rix_setup_texture_planes(triangle, v0, v1, v2, &normals);
    return 1;
}

int rix_setup_color(RixTriangle *triangle, const RixVertex *v0,
                    const RixVertex *v1, const RixVertex *v2)
{
    RixNormals normals;
    int32_t wx[2], wy[2];

    if (triangle == NULL || v0 == NULL || v1 == NULL || v2 == NULL ||
        !rix_setup_normals(triangle, v0, v1, v2, &normals, wx, wy))
        return 0;
    rix_setup_color_planes(triangle, v0, v1, v2, &normals, wx[0], wx[1], wy[0], wy[1]);
    return 1;
}

/* Three identical vertices make every attribute difference +0, so each plane
 * is  A + (+0)*n1 + (+0)*n2  and each gradient  (+0)*nx1 + (+0)*nx2  with the
 * barycentric normals n = w * (1 / area) and area > 0.  A product is -0
 * exactly when its normal is negative, and a sum of two zeros is -0 exactly
 * when both are, so the planes depend only on the signs of the integer edge
 * values; none of the float divisions, products or planes is needed. */
static inline uint32_t rix_const_plane(uint32_t bits, int both_negative)
{
    return (bits == 0x80000000U && !both_negative) ? 0U : bits;
}

static inline int rix_bits_finite(uint32_t bits)
{
    return (bits & 0x7f800000U) != 0x7f800000U;
}

int rix_setup_constants(RixConstAttrs *attrs, const RixVertex *vertex)
{
    float s = vertex->s;
    float t = vertex->t;
    float w = vertex->w;
    float ww, w_length, w_scale, w0;
    float texture[3];
    uint32_t extent;
    unsigned int i;

    attrs->depth = rix_float_bits(vertex->z);
    attrs->w = rix_float_bits(w);
    if (!rix_bits_finite(attrs->depth) || !rix_bits_finite(attrs->w))
        return 0;
    /* The wrap in rix_setup_texture_planes, for one distinct value. */
    extent = (rix_float_bits(s) | rix_float_bits(t)) & 0x7fffffffU;
    if (extent > 0x40800000U) {
        float original_s = s;
        float original_t = t;

        if (isfinite(original_s) && original_s < -4.0f)
            s -= truncf(original_s);
        if (isfinite(original_t) && original_t < -4.0f)
            t -= truncf(original_t);
        if (isfinite(original_s) && original_s > 4.0f)
            s -= truncf(original_s);
        if (isfinite(original_t) && original_t > 4.0f)
            t -= truncf(original_t);
    }
    ww = w * w;
    w_length = sqrtf(ww + ww + ww);
    w_scale = 1.0f / (w_length > 1e-30f ? w_length : 1e-30f);
    w0 = w * w_scale;
    texture[0] = s * w0;
    texture[1] = t * w0;
    texture[2] = vertex->q * w0;
    for (i = 0U; i < 3U; ++i) {
        attrs->texture[i] = rix_float_bits(texture[i]);
        if (!rix_bits_finite(attrs->texture[i]))
            return 0;
    }
    for (i = 0U; i < 4U; ++i)
        attrs->color[i] = rix_float_bits(rix_color_component(vertex->rgba, i));
    return 1;
}

/* Everything after the bounding box of rix_setup_triangle for a triangle with
 * positive-area sign `sign`, constant attributes and the box words given. */
static inline void rix_write_constant(RixTriangle *triangle, const RixConstAttrs *attrs,
                                      const RixPoint *p0, const RixPoint *p1,
                                      const RixPoint *p2, int32_t sign,
                                      uint32_t bb_start, uint32_t bb_end)
{
    RixPoint origin;
    int32_t wi[3], wx[3], wy[3];
    uint32_t gradient_x, gradient_y, depth, w;
    unsigned int i;

    triangle->words[RIX_WORD_RESERVED] = 0U;
    triangle->words[RIX_WORD_BB_START] = bb_start;
    triangle->words[RIX_WORD_BB_END] = bb_end;
    origin.x = (int32_t)(uint16_t)bb_start << RIX_EDGE_SHIFT;
    origin.y = (int32_t)(uint16_t)(bb_start >> 16U) << RIX_EDGE_SHIFT;
    wi[0] = rix_edge(p1, p2, &origin) * sign;
    wi[1] = rix_edge(p2, p0, &origin) * sign;
    wi[2] = rix_edge(p0, p1, &origin) * sign;
    wx[0] = (p2->y - p1->y) * RIX_EDGE_ONE * sign;
    wx[1] = (p0->y - p2->y) * RIX_EDGE_ONE * sign;
    wx[2] = (p1->y - p0->y) * RIX_EDGE_ONE * sign;
    wy[0] = (p1->x - p2->x) * RIX_EDGE_ONE * sign;
    wy[1] = (p2->x - p0->x) * RIX_EDGE_ONE * sign;
    wy[2] = (p0->x - p1->x) * RIX_EDGE_ONE * sign;
    for (i = 0U; i < 3U; ++i) {
        triangle->words[RIX_WORD_W_INIT + i] = (uint32_t)wi[i];
        triangle->words[RIX_WORD_W_X + i] = (uint32_t)wx[i];
        triangle->words[RIX_WORD_W_Y + i] = (uint32_t)wy[i];
    }
    gradient_x = (wx[1] < 0 && wx[2] < 0) ? 0x80000000U : 0U;
    gradient_y = (wy[1] < 0 && wy[2] < 0) ? 0x80000000U : 0U;
    for (i = 0U; i < 4U; ++i) {
        triangle->words[RIX_WORD_COLOR + i] = attrs->color[i];
        triangle->words[RIX_WORD_COLOR_X + i] = gradient_x;
        triangle->words[RIX_WORD_COLOR_Y + i] = gradient_y;
    }
    {
        int both = wi[1] < 0 && wi[2] < 0;

        depth = rix_const_plane(attrs->depth, both);
        w = rix_const_plane(attrs->w, both);
        triangle->words[RIX_WORD_DEPTH] = depth;
        triangle->words[RIX_WORD_DEPTH + 1U] = w;
        for (i = 0U; i < 3U; ++i)
            triangle->words[RIX_WORD_TEXTURE + i] = rix_const_plane(attrs->texture[i], both);
    }
    triangle->words[RIX_WORD_DEPTH_X] = gradient_x;
    triangle->words[RIX_WORD_DEPTH_X + 1U] = gradient_x;
    triangle->words[RIX_WORD_DEPTH_Y] = gradient_y;
    triangle->words[RIX_WORD_DEPTH_Y + 1U] = gradient_y;
    for (i = 0U; i < 3U; ++i) {
        triangle->words[RIX_WORD_TEXTURE_X + i] = gradient_x;
        triangle->words[RIX_WORD_TEXTURE_Y + i] = gradient_y;
    }
}

/* rix_setup_triangle for constant attributes: the same fixed-point
 * coordinates, area test, bounding box, scissor clip and edge words. */
static int rix_setup_constant_triangle(RixTriangle *triangle, const RixConstAttrs *attrs,
                                       const RixPoint *p0, const RixPoint *p1,
                                       const RixPoint *p2, const RixScissor *scissor)
{
    int32_t area, sign, start_x, start_y, end_x, end_y;

    area = rix_edge(p0, p1, p2);
    sign = area <= 0 ? -1 : 1;
    area *= sign;
    if (area <= 0)
        return 0;
    start_x = p0->x < p1->x ? p0->x : p1->x;
    start_x = start_x < p2->x ? start_x : p2->x;
    start_y = p0->y < p1->y ? p0->y : p1->y;
    start_y = start_y < p2->y ? start_y : p2->y;
    end_x = p0->x > p1->x ? p0->x : p1->x;
    end_x = end_x > p2->x ? end_x : p2->x;
    end_y = p0->y > p1->y ? p0->y : p1->y;
    end_y = end_y > p2->y ? end_y : p2->y;
    start_x += RIX_EDGE_HALF; start_y += RIX_EDGE_HALF;
    end_x += RIX_EDGE_ONE + RIX_EDGE_HALF; end_y += RIX_EDGE_ONE + RIX_EDGE_HALF;
    if (scissor != NULL && scissor->enabled) {
        int32_t sx0 = (int32_t)scissor->start_x << RIX_EDGE_SHIFT;
        int32_t sy0 = (int32_t)scissor->start_y << RIX_EDGE_SHIFT;
        int32_t sx1 = (int32_t)scissor->end_x << RIX_EDGE_SHIFT;
        int32_t sy1 = (int32_t)scissor->end_y << RIX_EDGE_SHIFT;
        int32_t clipped_start_x = start_x > sx0 ? start_x : sx0;
        int32_t clipped_start_y = start_y > sy0 ? start_y : sy0;
        int32_t clipped_end_x = end_x < sx1 ? end_x : sx1;
        int32_t clipped_end_y = end_y < sy1 ? end_y : sy1;
        if (clipped_start_x >= clipped_end_x || clipped_start_y >= clipped_end_y)
            return 0;
        start_x = clipped_start_x;
        start_y = clipped_start_y;
        end_x = clipped_end_x;
        end_y = clipped_end_y;
    }
    rix_write_constant(triangle, attrs, p0, p1, p2, sign,
                       ((uint32_t)(uint16_t)(start_y >> RIX_EDGE_SHIFT) << 16) |
                           (uint16_t)(start_x >> RIX_EDGE_SHIFT),
                       ((uint32_t)(uint16_t)(end_y >> RIX_EDGE_SHIFT) << 16) |
                           (uint16_t)(end_x >> RIX_EDGE_SHIFT));
    return 1;
}

unsigned rix_setup_square_pair(RixTriangle *first, RixTriangle *second,
                               const RixConstAttrs *attrs,
                               float x0, float x1, float y0, float y1,
                               const RixScissor *scissor)
{
    RixPoint a, b, c, d;
    unsigned count = 0U;

    a.x = rix_fixed_coordinate(x0); a.y = rix_fixed_coordinate(y0);
    b.x = rix_fixed_coordinate(x1); b.y = a.y;
    c.x = b.x;                      c.y = rix_fixed_coordinate(y1);
    d.x = a.x;                      d.y = c.y;
    if (rix_setup_constant_triangle(first, attrs, &a, &b, &c, scissor))
        ++count;
    if (rix_setup_constant_triangle(count == 0U ? first : second, attrs, &a, &c, &d,
                                    scissor))
        ++count;
    return count;
}

/* Larger squares, and any beyond the renderer's 11-bit coordinates, keep
 * the general setup's behaviour. */
#define RIX_SQUARE_MAX 128
#define RIX_SQUARE_LIMIT 4096

int rix_setup_square(RixTriangle *out, const RixConstAttrs *attrs, int left,
                     int right, int bottom, int top, const RixScissor *scissor)
{
    RixPoint p0, p1, p2;
    int start_x, start_y, end_x, end_y;

    if (scissor == NULL || !scissor->enabled || right <= left || top <= bottom)
        return -1;
    start_x = left > scissor->start_x ? left : scissor->start_x;
    start_y = bottom > scissor->start_y ? bottom : scissor->start_y;
    end_x = right < scissor->end_x ? right : scissor->end_x;
    end_y = top < scissor->end_y ? top : scissor->end_y;
    if (start_x >= end_x || start_y >= end_y)
        return 0;
    if (right - left > RIX_SQUARE_MAX || top - bottom > RIX_SQUARE_MAX ||
        right > RIX_SQUARE_LIMIT || top > RIX_SQUARE_LIMIT)
        return -1;
    /* Pixel i is sampled at fixed 32 * i, the square's edges are half a
     * pixel before its first and last samples, and a right triangle with
     * legs twice the square's puts its hypotenuse past the far sample by at
     * least 1/4 pixel for every size, so no sample lies on an edge.  The
     * area is positive: sign +1. */
    p0.x = RIX_EDGE_ONE * left - RIX_EDGE_HALF;
    p0.y = RIX_EDGE_ONE * bottom - RIX_EDGE_HALF;
    p1.x = p0.x;
    p1.y = p0.y + 2 * RIX_EDGE_ONE * (top - bottom);
    p2.x = p0.x + 2 * RIX_EDGE_ONE * (right - left);
    p2.y = p0.y;
    rix_write_constant(out, attrs, &p0, &p1, &p2, 1,
                       ((uint32_t)start_y << 16) | (uint32_t)start_x,
                       ((uint32_t)end_y << 16) | (uint32_t)end_x);
    return 1;
}

/* The value, x and y words of every attribute plane: colour, depth and w,
 * texture.  rix_band_triangle moves each value to another origin row. */
static const uint8_t s_rix_plane_value[] = {
    RIX_WORD_COLOR, RIX_WORD_COLOR + 1, RIX_WORD_COLOR + 2, RIX_WORD_COLOR + 3,
    RIX_WORD_DEPTH, RIX_WORD_DEPTH + 1,
    RIX_WORD_TEXTURE, RIX_WORD_TEXTURE + 1, RIX_WORD_TEXTURE + 2
};
static const uint8_t s_rix_plane_y[] = {
    RIX_WORD_COLOR_Y, RIX_WORD_COLOR_Y + 1, RIX_WORD_COLOR_Y + 2, RIX_WORD_COLOR_Y + 3,
    RIX_WORD_DEPTH_Y, RIX_WORD_DEPTH_Y + 1,
    RIX_WORD_TEXTURE_Y, RIX_WORD_TEXTURE_Y + 1, RIX_WORD_TEXTURE_Y + 2
};

int rix_band_triangle(RixTriangle *out, const RixTriangle *in, uint16_t offset,
                      uint16_t rows)
{
    uint32_t start = in->words[RIX_WORD_BB_START];
    uint32_t end = in->words[RIX_WORD_BB_END];
    uint32_t start_y = start >> 16;
    uint32_t end_y = end >> 16;
    uint32_t band_end = (uint32_t)offset + rows;
    uint32_t skip;
    unsigned int i;

    if (end_y <= offset || start_y >= band_end)
        return 0;
    memcpy(out, in, sizeof(*out));
    skip = start_y < offset ? offset - start_y : 0U;
    if (end_y > band_end)
        end_y = band_end;
    out->words[RIX_WORD_BB_START] = ((start_y + skip - offset) << 16) | (start & 0xffffU);
    out->words[RIX_WORD_BB_END] = ((end_y - offset) << 16) | (end & 0xffffU);
    if (skip == 0U)
        return 1;
    /* RasterIX evaluates the edge functions and the planes relative to the
     * box start.  The edge functions at the new start are exact integers
     * inside the box, so they fit the 32-bit words.  A plane whose y
     * gradient is a signed zero keeps its value bits (a constant attribute,
     * rix_setup_constants). */
    for (i = 0U; i < 3U; ++i)
        out->words[RIX_WORD_W_INIT + i] += skip * in->words[RIX_WORD_W_Y + i];
    for (i = 0U; i < sizeof(s_rix_plane_value); ++i) {
        uint32_t gradient_bits = in->words[s_rix_plane_y[i]];
        float value, gradient;

        if ((gradient_bits & 0x7fffffffU) == 0U)
            continue;
        memcpy(&value, &in->words[s_rix_plane_value[i]], sizeof(value));
        memcpy(&gradient, &gradient_bits, sizeof(gradient));
        out->words[s_rix_plane_value[i]] =
            rix_float_bits((float)((double)value + (double)skip * (double)gradient));
    }
    return 1;
}
