/*
 * Banded RasterIX targets: the band plan and rix_band_triangle.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A target above RasterIX's 20-bit pixel index is drawn in bands
 * (minigl_target_band_rows); each triangle descriptor is moved into each
 * band its box reaches (rix_band_triangle).  The test evaluates descriptors
 * the way Rasterizer.v does: the edge functions and attribute planes
 * relative to the box start, the edge inclusion rule of rix_coverage_test.c.
 * For every sampled row of a band, the band descriptor must cover exactly
 * the pixels the whole-target descriptor covers in that row, with the same
 * attribute values up to float rounding of the moved plane origin.
 *
 * Rerun: make -C test/minigl rix_band_test && ./rix_band_test
 */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "minigl_renderer.h"
#include "rix_setup.h"

static uint32_t rng_state = 0x5eedba11U;

static uint32_t next_random(void)
{
    rng_state = rng_state * 1664525U + 1013904223U;
    return rng_state >> 8;
}

static float random_range(float low, float high)
{
    return low + (high - low) * (float)(next_random() & 0xffffU) / 65535.0f;
}

static void test_band_plan(void)
{
    static const struct {
        uint32_t width, height, rows;
    } cases[] = {
        /* One band: up to 0xfffff pixels. */
        { 640U, 480U, 480U }, { 1280U, 720U, 720U }, { 1280U, 800U, 800U },
        { 2047U, 512U, 512U }, { 512U, 2047U, 2047U },
        /* Two bands whose starts keep 2 KiB alignment in a 1-byte buffer. */
        { 1024U, 1024U, 512U }, { 1280U, 1024U, 512U }, { 1920U, 1080U, 544U },
        { 1600U, 1200U, 608U },
        /* Three bands. */
        { 1680U, 1050U, 384U },
        /* Refused: a side above 2047, edge functions beyond 32 bits, no
         * aligned band (an odd width needs 2048-row steps). */
        { 0U, 480U, 0U }, { 2048U, 1U, 0U }, { 1U, 2048U, 0U },
        { 1920U, 1200U, 0U }, { 2047U, 2047U, 0U }, { 1281U, 1000U, 0U },
        { 1366U, 768U, 0U }
    };
    size_t i;

    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint32_t rows = minigl_target_band_rows(cases[i].width, cases[i].height);

        if (rows != cases[i].rows) {
            fprintf(stderr, "%ux%u: %u rows, expected %u\n", (unsigned)cases[i].width,
                    (unsigned)cases[i].height, (unsigned)rows, (unsigned)cases[i].rows);
            assert(0);
        }
        assert(minigl_target_size_valid(cases[i].width, cases[i].height) == (rows != 0U));
        if (rows != 0U && rows < cases[i].height) {
            /* Every band fits the pixel index and starts aligned in the
             * colour, depth and stencil buffers. */
            assert(cases[i].width * rows <= ZZ9K_MINIGL_BAND_PIXELS);
            assert((rows * cases[i].width) % ZZ9K_MINIGL_BAND_ALIGNMENT == 0U);
        }
    }
    printf("PASS: band plan\n");
}

static int edge_inclusive(const RixTriangle *t, unsigned int edge)
{
    int32_t inc_x = (int32_t)t->words[RIX_WORD_W_X + edge];
    int32_t inc_y = (int32_t)t->words[RIX_WORD_W_Y + edge];

    return inc_x > 0 || (inc_x == 0 && inc_y > 0);
}

/* Rasterizer.v at band-local pixel (x, y): inside the box, every edge
 * function non-negative (zero only on an inclusive edge). */
static int covered(const RixTriangle *t, int x, int y)
{
    uint32_t start = t->words[RIX_WORD_BB_START];
    uint32_t end = t->words[RIX_WORD_BB_END];
    int sx = (int)(start & 0xffffU), sy = (int)(start >> 16);
    int ex = (int)(end & 0xffffU), ey = (int)(end >> 16);
    uint32_t dx = (uint32_t)(x - sx);
    uint32_t dy = (uint32_t)(y - sy);
    unsigned int edge;

    if (x < sx || x >= ex || y < sy || y >= ey)
        return 0;
    for (edge = 0U; edge < 3U; ++edge) {
        uint32_t w = t->words[RIX_WORD_W_INIT + edge] +
                     dx * t->words[RIX_WORD_W_X + edge] +
                     dy * t->words[RIX_WORD_W_Y + edge];

        if ((w & 0x80000000U) != 0U || (w == 0U && !edge_inclusive(t, edge)))
            return 0;
    }
    return 1;
}

static double word_float(uint32_t bits)
{
    float value;

    memcpy(&value, &bits, sizeof(value));
    return value;
}

/* The plane values Rasterizer.v interpolates: colour 4, depth and w,
 * texture 3, each the value at the box start plus the box-relative x and y
 * times its gradients.  `scale` gets the magnitude of the terms, for the
 * rounding bound. */
static const unsigned plane_value[] = { 12, 13, 14, 15, 24, 25, 30, 31, 32 };
static const unsigned plane_x[] = { 16, 17, 18, 19, 26, 27, 33, 34, 35 };
static const unsigned plane_y[] = { 20, 21, 22, 23, 28, 29, 36, 37, 38 };

static double plane(const RixTriangle *t, unsigned i, int x, int y, double *scale)
{
    uint32_t start = t->words[RIX_WORD_BB_START];
    double dx = (double)(x - (int)(start & 0xffffU));
    double dy = (double)(y - (int)(start >> 16));
    double a = word_float(t->words[plane_value[i]]);
    double gx = word_float(t->words[plane_x[i]]) * dx;
    double gy = word_float(t->words[plane_y[i]]) * dy;

    *scale = fabs(a) + fabs(gx) + fabs(gy);
    return a + gx + gy;
}

static unsigned long g_pixels;

/* Rows of the whole target checked in each band: all near the band edges,
 * every seventh elsewhere. */
static int sampled_row(int y, int band_start, int band_end)
{
    return y - band_start < 8 || band_end - y <= 8 || y % 7 == 0;
}

static void check_bands(const RixTriangle *whole, uint32_t width, uint32_t height)
{
    uint32_t rows = minigl_target_band_rows(width, height);
    uint32_t start = whole->words[RIX_WORD_BB_START];
    uint32_t end = whole->words[RIX_WORD_BB_END];
    int sx = (int)(start & 0xffffU), ex = (int)(end & 0xffffU);
    int sy = (int)(start >> 16), ey = (int)(end >> 16);
    uint32_t top;
    unsigned reached = 0U;

    assert(rows != 0U && rows < height);
    for (top = 0U; top < height; top += rows) {
        uint16_t band_rows = (uint16_t)(height - top < rows ? height - top : rows);
        uint16_t offset = (uint16_t)(height - top - band_rows);
        int band_end = offset + band_rows;
        RixTriangle band;
        int x, y;

        memset(&band, 0xa5, sizeof(band));
        if (!rix_band_triangle(&band, whole, offset, band_rows)) {
            /* Nothing written, and the box really misses the band. */
            uint32_t word;

            for (word = 0U; word < RIX_TRIANGLE_WORDS; ++word)
                assert(band.words[word] == 0xa5a5a5a5U);
            assert(ey <= offset || sy >= band_end);
            continue;
        }
        ++reached;
        assert(ey > offset && sy < band_end);
        /* The box is band-relative and inside the band. */
        assert((band.words[RIX_WORD_BB_START] >> 16) < band_rows);
        assert((band.words[RIX_WORD_BB_END] >> 16) <= band_rows);
        assert((band.words[RIX_WORD_BB_START] & 0xffffU) == (start & 0xffffU));
        assert((band.words[RIX_WORD_BB_END] & 0xffffU) == (end & 0xffffU));
        for (y = offset; y < band_end; ++y) {
            if (!sampled_row(y, offset, band_end))
                continue;
            for (x = sx; x < ex; ++x) {
                int in_whole = covered(whole, x, y);
                unsigned i;

                assert(in_whole == covered(&band, x, y - offset));
                if (!in_whole)
                    continue;
                ++g_pixels;
                for (i = 0U; i < 9U; ++i) {
                    double scale_whole, scale_band;
                    double a = plane(whole, i, x, y, &scale_whole);
                    double b = plane(&band, i, x, y - offset, &scale_band);
                    double bound = 4.0 * 5.9604644775390625e-8 * (scale_whole + scale_band) + 1e-30;

                    if (fabs(a - b) > bound) {
                        fprintf(stderr, "plane %u at %d,%d: %.9g vs %.9g\n", i, x, y, a, b);
                        assert(0);
                    }
                }
            }
        }
    }
    /* A box inside the target reaches at least one band. */
    assert(reached != 0U);
}

static RixVertex make_vertex(float x, float y, float z, uint32_t rgba, float s, float t)
{
    RixVertex v = { x, y, z, 1.0f, rgba, s, t, 1.0f };

    return v;
}

static void check_triangle(RixVertex a, RixVertex b, RixVertex c, uint32_t width,
                           uint32_t height)
{
    const RixScissor target = { 0U, 0U, (uint16_t)width, (uint16_t)height, 1U };
    RixTriangle whole;

    if (rix_setup_triangle(&whole, &a, &b, &c, &target))
        check_bands(&whole, width, height);
}

static void test_band_descriptors(uint32_t width, uint32_t height)
{
    float w = (float)width, h = (float)height;
    unsigned n;

    /* The whole target in two triangles, and slivers along each seam. */
    check_triangle(make_vertex(-0.5f, -0.5f, 0.0f, 0xff0000ffU, 0.0f, 0.0f),
                   make_vertex(w - 0.5f, -0.5f, 0.5f, 0x00ff00ffU, 1.0f, 0.0f),
                   make_vertex(w - 0.5f, h - 0.5f, 1.0f, 0x0000ffffU, 1.0f, 1.0f),
                   width, height);
    check_triangle(make_vertex(-0.5f, -0.5f, 0.0f, 0xff0000ffU, 0.0f, 0.0f),
                   make_vertex(w - 0.5f, h - 0.5f, 1.0f, 0x0000ffffU, 1.0f, 1.0f),
                   make_vertex(-0.5f, h - 0.5f, 0.25f, 0x808080ffU, 0.0f, 1.0f),
                   width, height);
    for (n = 0U; n < 64U; ++n) {
        uint32_t rows = minigl_target_band_rows(width, height);
        float seam = (float)(height % rows + (next_random() % (height / rows)) * rows);
        float x0 = random_range(0.0f, w - 1.0f);

        check_triangle(make_vertex(x0, seam - random_range(0.0f, 3.0f), 0.1f, 0x112233ffU, 0.0f, 0.0f),
                       make_vertex(x0 + random_range(1.0f, 300.0f), seam + random_range(-2.0f, 2.0f),
                                   0.7f, 0x445566ffU, 2.0f, 0.5f),
                       make_vertex(x0 + random_range(-50.0f, 50.0f), seam + random_range(0.0f, 3.0f),
                                   0.4f, 0xffeeddffU, 0.5f, 3.0f),
                       width, height);
    }
    /* Random triangles of every size. */
    for (n = 0U; n < 256U; ++n) {
        float span = (n & 3U) == 0U ? w : random_range(4.0f, 400.0f);
        float cx = random_range(0.0f, w), cy = random_range(0.0f, h);

        check_triangle(make_vertex(cx + random_range(-span, span), cy + random_range(-span, span),
                                   random_range(0.0f, 1.0f), next_random() | 0xffU,
                                   random_range(-4.0f, 4.0f), random_range(-4.0f, 4.0f)),
                       make_vertex(cx + random_range(-span, span), cy + random_range(-span, span),
                                   random_range(0.0f, 1.0f), next_random() | 0xffU,
                                   random_range(-4.0f, 4.0f), random_range(-4.0f, 4.0f)),
                       make_vertex(cx + random_range(-span, span), cy + random_range(-span, span),
                                   random_range(0.0f, 1.0f), next_random() | 0xffU,
                                   random_range(-4.0f, 4.0f), random_range(-4.0f, 4.0f)),
                       width, height);
    }
    printf("PASS: band descriptors %ux%u\n", (unsigned)width, (unsigned)height);
}

/* A triangle with identical attributes keeps its constant plane words bit
 * for bit (signed-zero gradients, rix_setup_constants). */
static void test_constant_planes_unchanged(void)
{
    const RixScissor target = { 0U, 0U, 1920U, 1080U, 1U };
    RixVertex a = make_vertex(10.0f, 10.0f, 0.5f, 0x80402010U, 0.25f, 0.75f);
    RixVertex b = a, c = a;
    RixTriangle whole, band;
    unsigned i;

    b.x = 1500.0f;
    c.y = 1000.0f;
    assert(rix_setup_triangle(&whole, &a, &b, &c, &target));
    assert(rix_band_triangle(&band, &whole, 536U, 544U));
    assert((band.words[RIX_WORD_BB_START] >> 16) == 0U);
    for (i = 0U; i < 9U; ++i)
        assert(band.words[plane_value[i]] == whole.words[plane_value[i]]);
    printf("PASS: constant planes\n");
}

int main(void)
{
    test_band_plan();
    test_constant_planes_unchanged();
    test_band_descriptors(1920U, 1080U);
    test_band_descriptors(1280U, 1024U);
    test_band_descriptors(1680U, 1050U);
    printf("PASS: rix_band_test (%lu covered pixels compared)\n", g_pixels);
    return 0;
}
