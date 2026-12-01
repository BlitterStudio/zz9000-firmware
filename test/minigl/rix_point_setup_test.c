/*
 * Exactness test for the constant-attribute point setup in rix_setup.c.
 *
 *  - rix_setup_square_pair must write, word for word, what rix_setup_triangle
 *    writes for the two triangles of a point square (and skip the same ones).
 *  - rix_setup_square (one descriptor) must cover every sample of the clipped
 *    square exactly once and nothing else, by the Rasterizer.v edge rules, and
 *    carry attribute planes numerically equal to the general descriptors'.
 *
 * usage: setup_test [iterations] [seed]
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rix_setup.h"

static uint32_t g_rng;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }
static float frand(float lo, float hi) { return lo + (hi - lo) * ((float)(rnd() & 0xffffffU) / 16777216.0f); }
static float bits_f(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static uint32_t f_bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

static float pick_float(int wide)
{
    static const uint32_t special[] = {
        0x00000000U, 0x80000000U, 0x3f800000U, 0xbf800000U, 0x3f000000U, 0x00000001U, 0x80000001U, 0x007fffffU,
        0x00800000U, 0x7f7fffffU, 0xff7fffffU, 0x7f800000U, 0xff800000U, 0x7fc00000U, 0x7e800001U, 0x40800000U,
        0xc0800000U, 0x40800001U, 0xc0800001U, 0x7effffffU, 0x1e3ce508U /* ~1e-20 */, 0x5f800000U };
    switch (rnd() % 6U) {
    case 0: return bits_f(special[rnd() % (sizeof special / sizeof special[0])]);
    case 1: return frand(-1.0f, 1.0f);
    case 2: return frand(-8.0f, 8.0f);
    case 3: return wide ? frand(-1000.0f, 1000.0f) : frand(0.0f, 1.0f);
    case 4: return (float)((int)(rnd() % 9U) - 4);
    default: return frand(0.0f, 1.0f);
    }
}


/* Rasterizer.v: edge test with the top-left inclusive flags. */
typedef struct { uint32_t words[RIX_TRIANGLE_WORDS]; } Desc;
static int32_t s32(uint32_t v) { return (int32_t)v; }
static int covers(const RixTriangle *t, int x, int y)
{
    int32_t bx = (int32_t)(t->words[1] & 0xffffU), by = (int32_t)(t->words[1] >> 16);
    int32_t ex = (int32_t)(t->words[2] & 0xffffU), ey = (int32_t)(t->words[2] >> 16);
    int i;

    if (x < bx || x >= ex || y < by || y >= ey)
        return 0;
    for (i = 0; i < 3; ++i) {
        int32_t wx = s32(t->words[6 + i]), wy = s32(t->words[9 + i]);
        uint32_t w = t->words[3 + i] + (uint32_t)(x - bx) * (uint32_t)wx + (uint32_t)(y - by) * (uint32_t)wy;
        int incl = wx > 0 || (wx == 0 && wy > 0);
        int inside = !(w >> 31) && (w != 0 || incl);

        if (!inside)
            return 0;
    }
    return 1;
}

static int same_value(uint32_t a, uint32_t b)
{
    float fa = bits_f(a), fb = bits_f(b);
    return a == b || (fa == fb);
}

static unsigned long long n_cases, n_pair, n_bail, n_single, n_fallback, n_empty, n_fail;

static void fail(const char *what, int xf, int yf, int xl, int yl, unsigned detail)
{
    ++n_fail;
    if (n_fail < 20)
        printf("FAIL %s square %d,%d..%d,%d detail %u\n", what, xf, yf, xl, yl, detail);
}

int main(int argc, char **argv)
{
    unsigned long long iterations = argc > 1 ? strtoull(argv[1], NULL, 10) : 60000ULL;
    unsigned long long it;

    g_rng = argc > 2 ? (uint32_t)atoi(argv[2]) : 12345U;
    for (it = 0; it < iterations; ++it) {
        RixVertex proto;
        RixConstAttrs attrs;
        RixScissor scissor;
        RixTriangle generic[2], pair[2], single;
        int width = 16 + (int)(rnd() % 640U), height = 16 + (int)(rnd() % 480U);
        int size_w, size_h, xf, yf, xl, yl, i, ok_generic[2], got_pair, got_single;
        float top, x0, x1, y0, y1;

        proto.z = pick_float(0);
        proto.w = pick_float(1);
        proto.rgba = (rnd() & 1U) ? rnd() : (rnd() & 0xff000000U) | 0x00ff00ffU;
        proto.s = pick_float(1);
        proto.t = pick_float(1);
        proto.q = pick_float(0);
        proto.x = proto.y = 0.0f;
        scissor.enabled = 1U;
        scissor.start_x = 0U;
        scissor.start_y = 0U;
        scissor.end_x = (uint16_t)width;
        scissor.end_y = (uint16_t)height;
        if (rnd() & 1U) {
            int sx0 = (int)(rnd() % (unsigned)width), sy0 = (int)(rnd() % (unsigned)height);
            int sx1 = sx0 + 1 + (int)(rnd() % (unsigned)(width - sx0)), sy1 = sy0 + 1 + (int)(rnd() % (unsigned)(height - sy0));
            scissor.start_x = (uint16_t)sx0; scissor.start_y = (uint16_t)sy0;
            scissor.end_x = (uint16_t)sx1; scissor.end_y = (uint16_t)sy1;
        }
        switch (rnd() % 8U) {
        case 0: size_w = size_h = 1; break;
        case 1: size_w = size_h = 2; break;
        case 2: size_w = size_h = 1 + (int)(rnd() % 9U); break;
        case 3: size_w = 1 + (int)(rnd() % 20U); size_h = 1 + (int)(rnd() % 20U); break;
        case 4: size_w = size_h = 120 + (int)(rnd() % 20U); break;
        default: size_w = size_h = 1 + (int)(rnd() % 6U); break;
        }
        xf = (int)(rnd() % (unsigned)(width + 2 * size_w + 8)) - size_w - 4;
        yf = (int)(rnd() % (unsigned)(height + 2 * size_h + 8)) - size_h - 4;
        if ((rnd() & 15U) == 0U) { xf = -(int)(rnd() % 6U); yf = (int)height - (int)(rnd() % 6U); }
        xl = xf + size_w - 1;
        yl = yf + size_h - 1;
        ++n_cases;

        if (!rix_setup_constants(&attrs, &proto)) {
            ++n_bail;
            continue;
        }

        /* The general route: corners as the backend builds them. */
        top = (float)height - 0.5f;
        x0 = (float)xf - 0.5f;
        x1 = ((float)xl + 1.0f) - 0.5f;
        y0 = top - (float)yf;
        y1 = top - ((float)yl + 1.0f);
        {
            float cx[4] = { x0, x1, x1, x0 }, cy[4] = { y0, y0, y1, y1 };
            RixVertex c[4];

            for (i = 0; i < 4; ++i) {
                c[i] = proto;
                c[i].x = cx[i];
                c[i].y = cy[i];
            }
            ok_generic[0] = rix_setup_triangle(&generic[0], &c[0], &c[1], &c[2], &scissor);
            ok_generic[1] = rix_setup_triangle(&generic[1], &c[0], &c[2], &c[3], &scissor);
        }
        /* pair */
        {
            RixTriangle expect[2];
            unsigned e = 0U;

            for (i = 0; i < 2; ++i)
                if (ok_generic[i])
                    expect[e++] = generic[i];
            memset(pair, 0xa5, sizeof pair);
            got_pair = (int)rix_setup_square_pair(&pair[0], &pair[1], &attrs, x0, x1, y0, y1, &scissor);
            ++n_pair;
            if ((unsigned)got_pair != e)
                fail("pair count", xf, yf, xl, yl, (unsigned)got_pair * 10U + e);
            else
                for (i = 0; i < got_pair; ++i)
                    if (memcmp(&pair[i], &expect[i], sizeof(RixTriangle)) != 0) {
                        unsigned w;
                        for (w = 0; w < RIX_TRIANGLE_WORDS; ++w)
                            if (pair[i].words[w] != expect[i].words[w]) {
                                fail("pair word", xf, yf, xl, yl, w * 1000U + (unsigned)i);
                                if (n_fail < 20)
                                    printf("   word %u got %08x expect %08x proto z=%08x w=%08x rgba=%08x s=%08x t=%08x q=%08x\n", w,
                                           pair[i].words[w], expect[i].words[w], f_bits(proto.z), f_bits(proto.w), proto.rgba,
                                           f_bits(proto.s), f_bits(proto.t), f_bits(proto.q));
                                break;
                            }
                    }
        }
        /* single descriptor */
        {
            int left = xf, right = xl + 1, bottom = height - 1 - yl, topc = height - yf;
            int x, y, cx0, cx1, cy0, cy1;
            unsigned expected_samples = 0U, seen_samples = 0U;

            memset(&single, 0xa5, sizeof single);
            got_single = rix_setup_square(&single, &attrs, left, right, bottom, topc, &scissor);
            if (got_single < 0) {
                ++n_fallback;
                if (size_w <= 128 && size_h <= 128 && right <= 4096 && topc <= 4096)
                    fail("single declined small", xf, yf, xl, yl, 0);
                continue;
            }
            ++n_single;
            cx0 = left > scissor.start_x ? left : scissor.start_x;
            cx1 = right < scissor.end_x ? right : scissor.end_x;
            cy0 = bottom > scissor.start_y ? bottom : scissor.start_y;
            cy1 = topc < scissor.end_y ? topc : scissor.end_y;
            if (cx0 >= cx1 || cy0 >= cy1) {
                ++n_empty;
                if (got_single != 0)
                    fail("single should be empty", xf, yf, xl, yl, 0);
                /* The general path covers no sample either. */
                for (i = 0; i < 2; ++i)
                    if (ok_generic[i])
                        for (y = -2; y < height + 2; ++y)
                            for (x = -2; x < width + 2; ++x)
                                if (x >= 0 && y >= 0 && x < width && y < height && covers(&generic[i], x, y) &&
                                    x >= scissor.start_x && x < scissor.end_x && y >= scissor.start_y && y < scissor.end_y)
                                    fail("general covers outside square", xf, yf, xl, yl, 1);
                continue;
            }
            if (got_single != 1) {
                fail("single not written", xf, yf, xl, yl, (unsigned)got_single);
                continue;
            }
            /* Samples: coverage of the one descriptor against the square, and
             * against the union of the general pair, each sample exactly once. */
            for (y = -2; y < height + 4; ++y)
                for (x = -2; x < width + 4; ++x) {
                    int in_square = x >= cx0 && x < cx1 && y >= cy0 && y < cy1;
                    int c = covers(&single, x, y);
                    int g = 0;

                    for (i = 0; i < 2; ++i)
                        if (ok_generic[i] && covers(&generic[i], x, y))
                            ++g;
                    if (in_square) ++expected_samples;
                    if (c) ++seen_samples;
                    if (c != in_square)
                        fail("single coverage", xf, yf, xl, yl, (unsigned)(x + 8) * 1000U + (unsigned)(y + 8));
                    if (g != (in_square ? 1 : 0) && x >= 0 && y >= 0 && x < width && y < height)
                        fail("general pair coverage not once", xf, yf, xl, yl, (unsigned)g * 100000U + (unsigned)(x + 8) * 1000U + (unsigned)(y + 8));
                }
            (void)expected_samples; (void)seen_samples;
            /* Attribute planes: numerically equal to the general descriptor's. */
            for (i = 0; i < 2 && ok_generic[i]; ++i) {
                unsigned w;
                if (i == 1 && 0) break;
                for (w = 12U; w < RIX_TRIANGLE_WORDS; ++w) {
                    int gradient = (w >= 16U && w <= 23U) || (w >= 26U && w <= 29U) || (w >= 33U);
                    uint32_t a = single.words[w], b = generic[i].words[w];
                    if (gradient) {
                        if ((a & 0x7fffffffU) != 0U || (b & 0x7fffffffU) != 0U)
                            fail("gradient not zero", xf, yf, xl, yl, w);
                    } else if (!same_value(a, b))
                        fail("plane value", xf, yf, xl, yl, w);
                }
            }
        }
    }
    printf("cases %llu bail %llu pair-checked %llu single-checked %llu single-declined %llu clipped-empty %llu FAILURES %llu\n",
           n_cases, n_bail, n_pair, n_single, n_fallback, n_empty, n_fail);
    return n_fail != 0ULL;
}
