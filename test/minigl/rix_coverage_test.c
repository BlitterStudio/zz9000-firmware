/*
 * RasterIX edge-coverage rule test.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Rasterizer.v decides coverage from the descriptor's edge words alone
 * (rtl/rasterix/RasterIX/Rasterizer.v, lines 141-147 and 193-195):
 *
 *   edgeNInclusive <= incX > 0 || (incX == 0 && incY > 0)
 *   edgeNInside     = !W[31] && (W != 0 || edgeNInclusive)
 *
 * so a pixel exactly on an edge belongs to the triangle on one side only.
 * rix_setup_triangle() must therefore hand the RTL the unbiased edge
 * function, as upstream's Rasterizer::rasterize does.  An extra "-1" on
 * non-inclusive edges (what firmware shipped before this test existed) moves
 * every pixel with W == 1 on such an edge to W == 0, which the RTL rule then
 * rejects.  The neighbour across a shared edge sees W == -1 for the same
 * pixel, so neither triangle draws it: a one-pixel crack.
 *
 * The test evaluates the RTL rule on descriptors produced by the real setup
 * code.  For two triangles that share an edge (opposite directions, same
 * winding) every pixel must be accepted by exactly one of them.  A mutant
 * descriptor that re-applies the old bias must break that on the same input,
 * which proves the input actually reaches W == 1 pixels.
 *
 * Rerun: make -C test/minigl rix_coverage_test && ./rix_coverage_test
 */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

#include "rix_setup.h"

#define PI_F 3.14159265358979f

static uint32_t rng_state = 0x1badcafeU;

static uint32_t next_random(void)
{
    rng_state = rng_state * 1664525U + 1013904223U;
    return rng_state >> 8;
}

static float random_unit(void)
{
    return (float)(next_random() & 0xffffU) / 65535.0f;
}

static int edge_inclusive(const RixTriangle *t, unsigned int edge)
{
    int32_t inc_x = (int32_t)t->words[RIX_WORD_W_X + edge];
    int32_t inc_y = (int32_t)t->words[RIX_WORD_W_Y + edge];

    return inc_x > 0 || (inc_x == 0 && inc_y > 0);
}

/* Rasterizer.v edgeNInside at pixel (x, y).  The RTL starts at the bounding
 * box origin and adds the X/Y increments with 32-bit wrap-around. */
static int edge_inside(const RixTriangle *t, unsigned int edge, int x, int y)
{
    uint32_t start = t->words[RIX_WORD_BB_START];
    uint32_t dx = (uint32_t)(x - (int)(start & 0xffffU));
    uint32_t dy = (uint32_t)(y - (int)(start >> 16));
    uint32_t w = t->words[RIX_WORD_W_INIT + edge] +
                 dx * t->words[RIX_WORD_W_X + edge] +
                 dy * t->words[RIX_WORD_W_Y + edge];

    return !(w & 0x80000000U) && (w != 0U || edge_inclusive(t, edge));
}

/* The pre-fix descriptor: W_INIT lowered by one on every non-inclusive edge. */
static void apply_old_bias(RixTriangle *t)
{
    unsigned int edge;

    for (edge = 0U; edge < 3U; ++edge) {
        if (!edge_inclusive(t, edge)) {
            t->words[RIX_WORD_W_INIT + edge] -= 1U;
        }
    }
}

static RixVertex vertex(float x, float y)
{
    RixVertex v = { x, y, 0.5f, 1.0f, 0xffffffffU, 0.0f, 0.0f, 1.0f };

    return v;
}

/* Triangles A = (v0, v1, v2) and B = (v0, v2, v3) share the v0-v2 diagonal:
 * edge 1 of A (v2 -> v0) against edge 2 of B (v0 -> v2).  Returns the number
 * of window pixels that neither or both of the two shared-edge tests accept;
 * 0 means the pair partitions the plane along the diagonal. */
static unsigned long shared_edge_violations(const RixVertex *v, int use_bias)
{
    RixTriangle a, b;
    unsigned long violations = 0U;
    int x0, y0, x1, y1, x, y;

    if (!rix_setup_triangle(&a, &v[0], &v[1], &v[2], NULL) ||
        !rix_setup_triangle(&b, &v[0], &v[2], &v[3], NULL)) {
        return 0U;
    }
    if (use_bias) {
        apply_old_bias(&a);
        apply_old_bias(&b);
    }
    x0 = (int)(a.words[RIX_WORD_BB_START] & 0xffffU);
    y0 = (int)(a.words[RIX_WORD_BB_START] >> 16);
    x1 = (int)(a.words[RIX_WORD_BB_END] & 0xffffU);
    y1 = (int)(a.words[RIX_WORD_BB_END] >> 16);
    for (y = y0; y < y1; ++y) {
        for (x = x0; x < x1; ++x) {
            if (edge_inside(&a, 1U, x, y) == edge_inside(&b, 2U, x, y)) {
                ++violations;
            }
        }
    }
    return violations;
}

static unsigned long random_quads(int use_bias, unsigned long *quads)
{
    unsigned long violations = 0U;
    unsigned int n;

    rng_state = 0x1badcafeU;
    *quads = 0U;
    for (n = 0U; n < 20000U; ++n) {
        float cx = 40.0f + random_unit() * 160.0f;
        float cy = 40.0f + random_unit() * 160.0f;
        float radius = 10.0f + random_unit() * 30.0f;
        RixVertex v[4];
        unsigned int k;

        /* Four points on a circle, one per quadrant: always a convex quad. */
        for (k = 0U; k < 4U; ++k) {
            float angle = ((float)k * 90.0f + random_unit() * 60.0f - 30.0f) * PI_F / 180.0f;

            v[k] = vertex(cx + radius * cosf(angle), cy + radius * sinf(angle));
        }
        violations += shared_edge_violations(v, use_bias);
        ++*quads;
    }
    return violations;
}

/* Diagonals with W increments of zero in one direction take the
 * incX == 0 branch of the inclusivity rule. */
static void test_axis_aligned_diagonals(void)
{
    const RixVertex horizontal[4] = { vertex(10.0f, 20.0f), vertex(30.0f, 5.0f),
                                      vertex(50.0f, 20.0f), vertex(30.0f, 40.0f) };
    const RixVertex vertical[4] = { vertex(20.0f, 10.0f), vertex(40.0f, 30.0f),
                                    vertex(20.0f, 50.0f), vertex(5.0f, 30.0f) };
    const RixVertex fractional[4] = { vertex(10.25f, 20.5f), vertex(30.0f, 5.125f),
                                      vertex(50.75f, 20.5f), vertex(30.5f, 40.0f) };
    RixTriangle t;

    assert(shared_edge_violations(horizontal, 0) == 0U);
    assert(shared_edge_violations(vertical, 0) == 0U);
    assert(shared_edge_violations(fractional, 0) == 0U);
    assert(rix_setup_triangle(&t, &horizontal[0], &horizontal[1], &horizontal[2], NULL));
    assert((int32_t)t.words[RIX_WORD_W_X + 1U] == 0);
}

int main(void)
{
    unsigned long quads, fixed, mutant;

    test_axis_aligned_diagonals();
    fixed = random_quads(0, &quads);
    assert(fixed == 0U);
    /* Sensitivity: the old bias must fail on the very same quads. */
    mutant = random_quads(1, &quads);
    assert(mutant > 0U);
    printf("rix coverage: %lu convex quads, shared-edge violations: %lu with unbiased words, %lu with the old -1 bias\n",
           quads, fixed, mutant);
    return 0;
}
