/*
 * RasterIX upstream differential command test.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Uses RasterIX commit 9269a01c9bd4c3342bfa70ef8e3cdd751c15c6d0 as the
 * independent descriptor/command oracle.  The runner supplies its source root.
 */
#include <array>
#include <cassert>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
#include "rix_cmd.h"
#include "rix_setup.h"
#include "rix_texture.h"
}

#include "renderer/Rasterizer.hpp"
#include "renderer/commands/FogLutStreamCmd.hpp"
#include "renderer/commands/FramebufferCmd.hpp"
#include "renderer/commands/TextureStreamCmd.hpp"
#include "renderer/commands/TriangleStreamCmd.hpp"
#include "renderer/commands/WriteRegisterCmd.hpp"
#include "ImageConverter.hpp"

/* ImageConverter only reaches this singleton for unsupported client formats;
 * the differential passes GL_RGBA/GL_UNSIGNED_BYTE exclusively. */
rr::RIXGL& rr::RIXGL::getInstance()
{
    std::abort();
}

static RixVertex make_vertex(float x, float y, float z, float w, uint32_t rgba,
                             float s, float t, float q)
{
    return RixVertex { x, y, z, w, rgba, s, t, q };
}

static float component(uint32_t rgba, unsigned index)
{
    return static_cast<float>((rgba >> (24U - index * 8U)) & 0xffU) / 255.0f;
}

static rr::Vec4 upstream_vertex(const RixVertex& input)
{
    return rr::Vec4 { input.x, input.y, input.z, input.w };
}

static rr::Vec4 upstream_color(const RixVertex& input)
{
    return rr::Vec4 { component(input.rgba, 0U), component(input.rgba, 1U),
                      component(input.rgba, 2U), component(input.rgba, 3U) };
}

static std::array<rr::Vec4, rr::RenderConfig::TMU_COUNT>
upstream_texture(const RixVertex& input)
{
    return { rr::Vec4 { input.s, input.t, 0.0f, input.q } };
}

static unsigned int comparison_case;

/*
 * Triangle descriptor comparison.
 *
 * Words 1..11 (bounding box, edge-function origin W_INIT and increments
 * W_X/W_Y) are integers.  They are the contract with Rasterizer.v and must
 * match upstream exactly.
 *
 * Words 12..38 are float planes (colour, depth, texture: value at the
 * bounding box origin and its x/y gradients).  rix_setup.c evaluates them as
 * A + (B-A)*n1 + (C-A)*n2 (7577bfb3, one multiply fewer per word than
 * upstream's A*n0 + B*n1 + C*n2).  The two forms are algebraically equal but
 * round differently, so most random triangles differ in the last bits and, where the
 * terms cancel, by more than a relative epsilon of the result.  They are
 * therefore compared against the true plane instead of against each other:
 * the plane A*n0 + B*n1 + C*n2 is evaluated in long double from the exact
 * vertex attributes and from the exact barycentric weights n = W / area taken
 * from the integer descriptor words (W_INIT sums to the triangle area at any
 * origin; W_X and W_Y sum to zero).  Both our word and upstream's word must be
 * within a forward-error bound stated in terms of the operand magnitudes:
 *
 *   plane    : K * u * ( sum|V_i||n_i| + |A| + (|A|+|B|)|n_1| + (|A|+|C|)|n_2| )
 *   gradient : K * u * ( sum|V_i||g_i| +       (|A|+|B|)|g_1| + (|A|+|C|)|g_2| )
 *
 * with u = 2^-24 (float unit roundoff), n_i the weights at the origin and g_i
 * the x or y weight gradients.  The first sum bounds upstream's own rounding
 * (one rounded product per term and two rounded additions, with every weight
 * carrying up to three roundings from float(W) * float(1/area)); the rest
 * bounds ours (the rounded differences B-A and C-A, the same weight errors,
 * and the implicit n_0 = 1 - n_1 - n_2 in A's coefficient).  Texture
 * attributes also carry the rounded perspective scale and offset, which stay
 * inside the same operand magnitudes.  Cancellation is covered because the
 * bound grows with the magnitude of the terms, not of the result.  K = 16
 * leaves a margin over the roughly 6u..10u these operation counts allow;
 * main() prints the worst observed error/bound ratio.
 *
 * Wrapped descriptors: when the 32-bit edge functions overflow (an origin
 * that wrapped through the unsigned bounding-box fields, as for an unscissored
 * triangle starting at a negative coordinate, or a triangle beyond about
 * 1400 pixels) the integer weights no longer sum to the area in real
 * arithmetic, so A*n0 + B*n1 + C*n2 and A + (B-A)*n1 + (C-A)*n2 are different
 * numbers: the planes of such a descriptor are undefined, and ours and
 * upstream's legitimately differ.  Two things follow.
 *  - Random triangles: each side is checked against the plane its own formula
 *    defines.  Unscissored triangles that start at a negative coordinate wrap
 *    the origin and are counted as wrapped.  The shipped renderer scissors to
 *    the render target (minigl_rix_backend.c, op->scissor), clips to the
 *    frustum, and keeps (W+4)*(H+4) of the target at most 2^21
 *    (minigl_target_size_valid in minigl_renderer.h).  A triangle inside the
 *    target covers at most W*H/2 square pixels, so its edge functions in
 *    1/32 pixel units stay below 2^31 and its descriptors never wrap; the
 *    scissored random set therefore must contain no wrapped descriptor,
 *    which main() asserts.  For ordinary
 *    descriptors the two planes must agree within the bound, which is asserted.
 *  - The explicit oversized triangle is a separate case
 *    (compare_oversized_triangle): its integer words are compared exactly,
 *    its planes are not compared at all, and it is asserted to be wrapped.
 *
 * test_comparison_sensitivity() shows that this comparison still rejects a
 * one-unit change in any integer word and a float error 10% outside the bound.
 */
typedef long double Real;

static constexpr Real kUnitRoundoff = 5.9604644775390625e-8L; /* 2^-24 */
static constexpr Real kErrorFactor = 16.0L;
static constexpr size_t kIntegerWordsEnd = 12U;

struct Channel { size_t word, word_x, word_y; };

static constexpr size_t kChannelCount = 9U;
static const Channel kChannels[kChannelCount] = {
    { 12U, 16U, 20U }, { 13U, 17U, 21U }, { 14U, 18U, 22U }, { 15U, 19U, 23U }, /* r, g, b, a */
    { 24U, 26U, 28U }, { 25U, 27U, 29U },                                       /* z, w */
    { 30U, 33U, 36U }, { 31U, 34U, 37U }, { 32U, 35U, 38U }                     /* s, t, q (TMU 0) */
};

struct TriangleReference {
    Real expected_ours[RIX_TRIANGLE_WORDS];     /* A + (B-A)*n1 + (C-A)*n2 */
    Real expected_upstream[RIX_TRIANGLE_WORDS]; /* A*n0 + B*n1 + C*n2 */
    Real bound[RIX_TRIANGLE_WORDS];
    bool wrapped;
};

struct Mismatch {
    int word; /* -1: none */
    bool upstream_side; /* the failing float word was upstream's, not ours */
};

static float word_float(uint32_t bits)
{
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static uint32_t float_word(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

/* The per-vertex attribute behind each float channel, exactly as the
 * descriptor's plane equations see it (perspective scale and the texture
 * wrapping offsets of Rasterizer::rasterize included, in long double). */
static void channel_values(const RixVertex& a, const RixVertex& b, const RixVertex& c,
                           Real values[kChannelCount][3])
{
    const RixVertex *v[3] = { &a, &b, &c };
    float s[3], t[3];
    Real w_length = 0.0L;

    for (size_t i = 0U; i < 3U; ++i) {
        for (size_t k = 0U; k < 4U; ++k) {
            values[k][i] = component(v[i]->rgba, static_cast<unsigned>(k));
        }
        values[4][i] = v[i]->z;
        values[5][i] = v[i]->w;
        s[i] = v[i]->s;
        t[i] = v[i]->t;
        w_length += static_cast<Real>(v[i]->w) * v[i]->w;
    }
    /* Wrapping offsets: the extrema are taken once, on the unshifted values. */
    const float min_s = std::fmin(s[0], std::fmin(s[1], s[2])), max_s = std::fmax(s[0], std::fmax(s[1], s[2]));
    const float min_t = std::fmin(t[0], std::fmin(t[1], t[2])), max_t = std::fmax(t[0], std::fmax(t[1], t[2]));
    Real shifted_s[3] = { s[0], s[1], s[2] }, shifted_t[3] = { t[0], t[1], t[2] };
    const float offsets_s[2] = { min_s < -4.0f ? std::trunc(min_s) : 0.0f, max_s > 4.0f ? std::trunc(max_s) : 0.0f };
    const float offsets_t[2] = { min_t < -4.0f ? std::trunc(min_t) : 0.0f, max_t > 4.0f ? std::trunc(max_t) : 0.0f };
    for (size_t i = 0U; i < 3U; ++i) {
        shifted_s[i] -= offsets_s[0] + offsets_s[1];
        shifted_t[i] -= offsets_t[0] + offsets_t[1];
    }
    w_length = std::sqrt(w_length);
    if (w_length < 1e-30L) {
        w_length = 1e-30L;
    }
    for (size_t i = 0U; i < 3U; ++i) {
        const Real scale = static_cast<Real>(v[i]->w) / w_length;
        values[6][i] = shifted_s[i] * scale;
        values[7][i] = shifted_t[i] * scale;
        values[8][i] = static_cast<Real>(v[i]->q) * scale;
    }
}

static Real plane_bound(const Real v[3], const Real g[3], bool includes_origin_value)
{
    const Real direct = std::fabs(v[0] * g[0]) + std::fabs(v[1] * g[1]) + std::fabs(v[2] * g[2]);
    const Real delta = (std::fabs(v[0]) + std::fabs(v[1])) * std::fabs(g[1]) +
                       (std::fabs(v[0]) + std::fabs(v[2])) * std::fabs(g[2]) +
                       (includes_origin_value ? std::fabs(v[0]) : 0.0L);

    return kErrorFactor * kUnitRoundoff * (direct + delta);
}

static Real weighted_sum(const Real v[3], const Real g[3])
{
    return v[0] * g[0] + v[1] * g[1] + v[2] * g[2];
}

static Real delta_sum(const Real v[3], const Real g[3], bool includes_origin_value)
{
    return (includes_origin_value ? v[0] : 0.0L) + (v[1] - v[0]) * g[1] + (v[2] - v[0]) * g[2];
}

/* The weights come from the integer words only (see the block comment). */
static TriangleReference make_reference(const RixVertex& a, const RixVertex& b, const RixVertex& c,
                                        const uint32_t *words)
{
    TriangleReference reference {};
    Real values[kChannelCount][3];
    Real n[3], nx[3], ny[3];
    const int32_t area = static_cast<int32_t>(words[3] + words[4] + words[5]);

    assert(area > 0);
    reference.wrapped = static_cast<int64_t>(static_cast<int32_t>(words[3])) + static_cast<int32_t>(words[4]) +
                        static_cast<int32_t>(words[5]) != area;
    for (size_t i = 0U; i < 3U; ++i) {
        n[i] = static_cast<Real>(static_cast<int32_t>(words[3U + i])) / area;
        nx[i] = static_cast<Real>(static_cast<int32_t>(words[6U + i])) / area;
        ny[i] = static_cast<Real>(static_cast<int32_t>(words[9U + i])) / area;
    }
    channel_values(a, b, c, values);
    for (const Channel& channel : kChannels) {
        const Real *v = values[&channel - kChannels];

        reference.expected_upstream[channel.word] = weighted_sum(v, n);
        reference.expected_ours[channel.word] = delta_sum(v, n, true);
        reference.bound[channel.word] = plane_bound(v, n, true);
        reference.expected_upstream[channel.word_x] = weighted_sum(v, nx);
        reference.expected_ours[channel.word_x] = delta_sum(v, nx, false);
        reference.bound[channel.word_x] = plane_bound(v, nx, false);
        reference.expected_upstream[channel.word_y] = weighted_sum(v, ny);
        reference.expected_ours[channel.word_y] = delta_sum(v, ny, false);
        reference.bound[channel.word_y] = plane_bound(v, ny, false);
        if (!reference.wrapped) {
            for (const size_t word : { channel.word, channel.word_x, channel.word_y }) {
                assert(std::fabs(reference.expected_ours[word] - reference.expected_upstream[word]) <=
                       reference.bound[word]);
            }
        }
    }
    return reference;
}

static Real word_error_ratio(const TriangleReference& reference, const Real *expected, size_t word,
                             uint32_t bits)
{
    const Real error = std::fabs(static_cast<Real>(word_float(bits)) - expected[word]);

    if (!(error <= reference.bound[word])) { /* also true for NaN */
        return 2.0L;
    }
    return reference.bound[word] > 0.0L ? error / reference.bound[word] : 0.0L;
}

/* expected: words 1..11 are the exact integer oracle; the float words are
 * upstream's own and are only compared when check_upstream_planes is set. */
static Mismatch first_mismatch(const TriangleReference& reference, const uint32_t *ours,
                               const uint32_t *upstream, bool check_upstream_planes, Real *worst_ratio)
{
    for (size_t i = 1U; i < kIntegerWordsEnd; ++i) {
        if (ours[i] != upstream[i]) {
            return Mismatch { static_cast<int>(i), false };
        }
    }
    for (size_t i = kIntegerWordsEnd; i < RIX_TRIANGLE_WORDS; ++i) {
        const Real ours_ratio = word_error_ratio(reference, reference.expected_ours, i, ours[i]);
        const Real upstream_ratio = word_error_ratio(reference, reference.expected_upstream, i, upstream[i]);

        if (ours_ratio > 1.0L) {
            return Mismatch { static_cast<int>(i), false };
        }
        if (check_upstream_planes && upstream_ratio > 1.0L) {
            return Mismatch { static_cast<int>(i), true };
        }
        if (worst_ratio != nullptr) {
            *worst_ratio = std::fmax(*worst_ratio, check_upstream_planes ? std::fmax(ours_ratio, upstream_ratio) : ours_ratio);
        }
    }
    return Mismatch { -1, false };
}

static Real worst_error_ratio;
static unsigned int wrapped_cases[2], visible_cases[2];

static int16_t signed_field(uint32_t word, unsigned int shift)
{
    return static_cast<int16_t>((word >> shift) & 0xffffU);
}

static uint32_t bounding_box_word(int32_t x, int32_t y)
{
    return (static_cast<uint32_t>(static_cast<uint16_t>(y)) << 16) | static_cast<uint16_t>(x);
}

/* Upstream's descriptor is not clipped to the scissor box (its RTL scissor
 * registers do that); rix_setup_triangle clips the bounding box instead
 * (minigl_rix_backend.c leaves the RTL scissor to band-local rows) and, as
 * upstream's constructor does for an unclipped box, evaluates the descriptor
 * at the origin of the box it emits.  The oracle for a scissored triangle is
 * therefore upstream's descriptor with the box intersected with the scissor
 * and W_INIT advanced to the new origin.  The edge function is linear in the
 * origin modulo 2^32, so that advance is exact integer arithmetic. */
/* Returns whether a visible descriptor's edge functions wrapped. */
static bool compare_triangle(const RixVertex& a, const RixVertex& b, const RixVertex& c,
                             const RixScissor *scissor = nullptr, bool planes_defined = true)
{
    RixTriangle ours {};
    rr::Rasterizer rasterizer { true };
    rr::Rasterizer scissored { true };
    const rr::Vec4 av = upstream_vertex(a), bv = upstream_vertex(b), cv = upstream_vertex(c);
    const rr::Vec4 ac = upstream_color(a), bc = upstream_color(b), cc = upstream_color(c);
    const auto at = upstream_texture(a), bt = upstream_texture(b), ct = upstream_texture(c);
    const rr::TransformedTriangle triangle { av, bv, cv, at, bt, ct, ac, bc, cc };

    ++comparison_case;
    rasterizer.enableTmu(0U, true);
    rr::TriangleStreamCmd upstream { rasterizer, triangle };
    bool visible = upstream.isVisible();
    if (scissor != nullptr) {
        /* Visibility only: upstream's scissor test rejects what is clipped away. */
        scissored.enableTmu(0U, true);
        scissored.enableScissor(true);
        scissored.setScissorStart(scissor->start_x, scissor->start_y);
        scissored.setScissorEnd(scissor->end_x - scissor->start_x, scissor->end_y - scissor->start_y);
        visible = rr::TriangleStreamCmd { scissored, triangle }.isVisible();
    }
    assert(rix_setup_triangle(&ours, &a, &b, &c, scissor) == (visible ? 1 : 0));
    if (visible) {
        const auto payload = upstream.payload();
        static_assert(sizeof(RixTriangle) == sizeof(rr::TriangleStreamCmd::TrDesc));
        assert(payload.size() == 1U);
        /* TriangleDesc::param.reserved is intentionally unspecified by the
         * upstream constructor and ignored by RTL; compare defined words. */
        const uint32_t *upstream_words = reinterpret_cast<const uint32_t *>(payload.data());
        uint32_t expected[RIX_TRIANGLE_WORDS];
        bool shifted = false;

        std::memcpy(expected, upstream_words, sizeof(expected));
        if (scissor != nullptr) {
            const int32_t start_x = signed_field(upstream_words[1], 0), start_y = signed_field(upstream_words[1], 16);
            const int32_t end_x = signed_field(upstream_words[2], 0), end_y = signed_field(upstream_words[2], 16);
            const int32_t new_start_x = std::max<int32_t>(start_x, scissor->start_x);
            const int32_t new_start_y = std::max<int32_t>(start_y, scissor->start_y);
            const uint32_t dx = static_cast<uint16_t>(new_start_x) - static_cast<uint32_t>(static_cast<uint16_t>(start_x));
            const uint32_t dy = static_cast<uint16_t>(new_start_y) - static_cast<uint32_t>(static_cast<uint16_t>(start_y));

            expected[1] = bounding_box_word(new_start_x, new_start_y);
            expected[2] = bounding_box_word(std::min<int32_t>(end_x, scissor->end_x),
                                            std::min<int32_t>(end_y, scissor->end_y));
            for (size_t i = 0U; i < 3U; ++i) {
                expected[3U + i] = upstream_words[3U + i] + dx * upstream_words[6U + i] + dy * upstream_words[9U + i];
            }
            shifted = dx != 0U || dy != 0U;
        }
        if (!planes_defined) {
            /* Wrapped edge functions: only the integer words are defined. */
            for (size_t i = 1U; i < kIntegerWordsEnd; ++i) {
                if (ours.words[i] != expected[i]) {
                    std::fprintf(stderr, "oversized triangle case %u word %zu ours=%08x oracle=%08x\n",
                                 comparison_case, i, ours.words[i], expected[i]);
                    assert(false);
                }
            }
            return make_reference(a, b, c, expected).wrapped;
        }
        const TriangleReference reference = make_reference(a, b, c, expected);
        const Mismatch mismatch = first_mismatch(reference, ours.words, expected, !shifted, &worst_error_ratio);

        ++visible_cases[scissor != nullptr ? 1U : 0U];
        wrapped_cases[scissor != nullptr ? 1U : 0U] += reference.wrapped ? 1U : 0U;
        if (mismatch.word >= 0) {
            const size_t i = static_cast<size_t>(mismatch.word);

            std::fprintf(stderr, "triangle case %u word %zu ours=%08x oracle=%08x (%s word outside %s)\n",
                         comparison_case, i, ours.words[i], expected[i],
                         mismatch.upstream_side ? "upstream's" : "our",
                         i < kIntegerWordsEnd ? "exact match" : "the analytic plane bound");
            std::fprintf(stderr, "vertices %.9g,%.9g %.9g,%.9g %.9g,%.9g%s\n",
                         a.x, a.y, b.x, b.y, c.x, c.y, scissor != nullptr ? " (scissored)" : "");
            assert(false);
        }
        return reference.wrapped;
    }
    return false;
}

/* The comparison must not be able to hide drift: any one-unit change of an
 * integer word and any float word 10% beyond its bound is rejected, while a
 * word 10% inside the bound is accepted. */
static void test_comparison_sensitivity(void)
{
    const RixVertex a = make_vertex(10.25f, 4.5f, 0.1f, 1.0f, 0xff0000ffU, 0.0f, 0.0f, 1.0f);
    const RixVertex b = make_vertex(100.75f, 40.125f, 0.6f, 0.5f, 0x00ff00ffU, 1.0f, 0.0f, 1.0f);
    const RixVertex c = make_vertex(20.0f, 88.875f, 0.9f, 0.25f, 0x0000ffffU, 0.0f, 1.0f, 1.0f);
    RixTriangle ours {};
    rr::Rasterizer rasterizer { true };
    const rr::TransformedTriangle triangle { upstream_vertex(a), upstream_vertex(b), upstream_vertex(c),
                                             upstream_texture(a), upstream_texture(b), upstream_texture(c),
                                             upstream_color(a), upstream_color(b), upstream_color(c) };

    rasterizer.enableTmu(0U, true);
    rr::TriangleStreamCmd upstream { rasterizer, triangle };
    assert(upstream.isVisible());
    assert(rix_setup_triangle(&ours, &a, &b, &c, nullptr));
    const uint32_t *upstream_words = reinterpret_cast<const uint32_t *>(upstream.payload().data());
    const TriangleReference reference = make_reference(a, b, c, upstream_words);
    assert(first_mismatch(reference, ours.words, upstream_words, true, nullptr).word == -1);

    for (size_t i = 1U; i < kIntegerWordsEnd; ++i) {
        for (const int32_t delta : { -1, 1 }) {
            RixTriangle changed = ours;
            changed.words[i] += static_cast<uint32_t>(delta);
            assert(first_mismatch(reference, changed.words, upstream_words, true, nullptr).word == static_cast<int>(i));
        }
    }
    for (const Channel& channel : kChannels) {
        for (const size_t word : { channel.word, channel.word_x, channel.word_y }) {
            assert(reference.bound[word] > 0.0L);
            for (const Real direction : { -1.0L, 1.0L }) {
                RixTriangle changed = ours;

                changed.words[word] = float_word(static_cast<float>(reference.expected_ours[word] + direction * 0.9L * reference.bound[word]));
                assert(first_mismatch(reference, changed.words, upstream_words, true, nullptr).word == -1);
                changed.words[word] = float_word(static_cast<float>(reference.expected_ours[word] + direction * 1.1L * reference.bound[word]));
                const Mismatch outside = first_mismatch(reference, changed.words, upstream_words, true, nullptr);
                assert(outside.word == static_cast<int>(word) && !outside.upstream_side);
                /* The same drift on upstream's side is reported as upstream's. */
                RixTriangle drifted_upstream = ours;
                std::memcpy(drifted_upstream.words, upstream_words, sizeof(drifted_upstream.words));
                drifted_upstream.words[word] = float_word(static_cast<float>(reference.expected_upstream[word] + direction * 1.1L * reference.bound[word]));
                const Mismatch upstream_outside = first_mismatch(reference, ours.words, drifted_upstream.words, true, nullptr);
                assert(upstream_outside.word == static_cast<int>(word) && upstream_outside.upstream_side);
            }
        }
    }
    /* NaN must not pass as "not greater than the bound". */
    RixTriangle nan_word = ours;
    nan_word.words[RIX_WORD_COLOR] = 0x7fc00000U;
    assert(first_mismatch(reference, nan_word.words, upstream_words, true, nullptr).word == static_cast<int>(RIX_WORD_COLOR));
}

static uint32_t next_random(uint32_t& state)
{
    state = state * 1664525U + 1013904223U;
    return state;
}

static float random_coordinate(uint32_t& state, float extent)
{
    return (static_cast<float>(next_random(state) >> 8) / 16777215.0f) * extent - extent / 8.0f;
}

/* The renderer's scissor is the render target (minigl_rix_backend.c), narrowed
 * by glScissor; every triangle is compared unscissored, with that target
 * rectangle, and with a narrow one. */
static void compare_triangle_all_scissors(const RixVertex& a, const RixVertex& b, const RixVertex& c)
{
    const RixScissor target { 0U, 0U, 640U, 480U, 1U };
    const RixScissor narrow { 100U, 50U, 300U, 200U, 1U };

    compare_triangle(a, b, c);
    compare_triangle(a, b, c, &target);
    compare_triangle(a, b, c, &narrow);
}

/* A triangle far larger than the target (5000 px) makes the 32-bit edge
 * functions wrap.  Its integer words must still match upstream exactly; its
 * planes are undefined (see the block comment above), so they are not
 * compared. */
static void compare_oversized_triangle(const RixVertex& a, const RixVertex& b, const RixVertex& c)
{
    const RixScissor target { 0U, 0U, 640U, 480U, 1U };
    const RixScissor narrow { 100U, 50U, 300U, 200U, 1U };

    compare_triangle(a, b, c, nullptr, false);
    assert(compare_triangle(a, b, c, &target, false)); /* still wrapped, so still undefined */
    compare_triangle(a, b, c, &narrow, false);
}

static void test_triangles(void)
{
    test_comparison_sensitivity();
    uint32_t random = 0x5eed1234U;
    compare_triangle_all_scissors(make_vertex(10.25f, 4.5f, 0.1f, 1.0f, 0xff0000ffU, 0.0f, 0.0f, 1.0f),
                                  make_vertex(100.75f, 40.125f, 0.6f, 0.5f, 0x00ff00ffU, 1.0f, 0.0f, 1.0f),
                                  make_vertex(20.0f, 88.875f, 0.9f, 0.25f, 0x0000ffffU, 0.0f, 1.0f, 1.0f));
    for (unsigned i = 0; i < 2000U; ++i) {
        const RixVertex a = make_vertex(random_coordinate(random, 720.0f), random_coordinate(random, 560.0f),
                                         random_coordinate(random, 1.0f), 0.25f + random_coordinate(random, 1.0f),
                                         next_random(random), random_coordinate(random, 8.0f), random_coordinate(random, 8.0f), 1.0f);
        const RixVertex b = make_vertex(random_coordinate(random, 720.0f), random_coordinate(random, 560.0f),
                                         random_coordinate(random, 1.0f), 0.25f + random_coordinate(random, 1.0f),
                                         next_random(random), random_coordinate(random, 8.0f), random_coordinate(random, 8.0f), 1.0f);
        const RixVertex c = make_vertex(random_coordinate(random, 720.0f), random_coordinate(random, 560.0f),
                                         random_coordinate(random, 1.0f), 0.25f + random_coordinate(random, 1.0f),
                                         next_random(random), random_coordinate(random, 8.0f), random_coordinate(random, 8.0f), 1.0f);
        compare_triangle_all_scissors(a, b, c);
    }
    /* Explicit sub-pixel sliver, band straddle, huge off-screen, and degenerate. */
    compare_triangle_all_scissors(make_vertex(0.01f, 0.01f, 0.0f, 1.0f, 0xffffffffU, 0.0f, 0.0f, 1.0f),
                                  make_vertex(0.02f, 400.0f, 1.0f, 1.0f, 0xffffffffU, 1.0f, 0.0f, 1.0f),
                                  make_vertex(0.03f, 479.9f, 0.5f, 1.0f, 0xffffffffU, 0.0f, 1.0f, 1.0f));
    compare_oversized_triangle(make_vertex(-2000.0f, -2000.0f, 0.0f, 1.0f, 0xffffffffU, 0.0f, 0.0f, 1.0f),
                               make_vertex(3000.0f, 0.0f, 1.0f, 1.0f, 0xffffffffU, 1.0f, 0.0f, 1.0f),
                               make_vertex(0.0f, 3000.0f, 0.5f, 1.0f, 0xffffffffU, 0.0f, 1.0f, 1.0f));
    /* Triangles that cover the largest admitted targets do not wrap. */
    {
        const RixScissor hd { 0U, 0U, 1280U, 720U, 1U };
        const RixScissor wide { 0U, 0U, 2047U, 512U, 1U };
        const RixScissor full_hd { 0U, 0U, 1920U, 1080U, 1U };

        assert(!compare_triangle(make_vertex(0.0f, 0.0f, 0.0f, 1.0f, 0xff0000ffU, 0.0f, 0.0f, 1.0f),
                                 make_vertex(1280.0f, 0.0f, 1.0f, 1.0f, 0x00ff00ffU, 1.0f, 0.0f, 1.0f),
                                 make_vertex(1280.0f, 720.0f, 0.5f, 1.0f, 0x0000ffffU, 1.0f, 1.0f, 1.0f), &hd));
        assert(!compare_triangle(make_vertex(0.0f, 0.0f, 0.0f, 1.0f, 0xff0000ffU, 0.0f, 0.0f, 1.0f),
                                 make_vertex(1280.0f, 720.0f, 0.5f, 1.0f, 0x0000ffffU, 1.0f, 1.0f, 1.0f),
                                 make_vertex(0.0f, 720.0f, 1.0f, 1.0f, 0x00ff00ffU, 0.0f, 1.0f, 1.0f), &hd));
        assert(!compare_triangle(make_vertex(0.0f, 0.0f, 0.0f, 1.0f, 0xff0000ffU, 0.0f, 0.0f, 1.0f),
                                 make_vertex(2047.0f, 0.0f, 1.0f, 1.0f, 0x00ff00ffU, 1.0f, 0.0f, 1.0f),
                                 make_vertex(2047.0f, 512.0f, 0.5f, 1.0f, 0x0000ffffU, 1.0f, 1.0f, 1.0f), &wide));
        /* The largest banded target (issue #449). */
        assert(!compare_triangle(make_vertex(0.0f, 0.0f, 0.0f, 1.0f, 0xff0000ffU, 0.0f, 0.0f, 1.0f),
                                 make_vertex(1920.0f, 0.0f, 1.0f, 1.0f, 0x00ff00ffU, 1.0f, 0.0f, 1.0f),
                                 make_vertex(1920.0f, 1080.0f, 0.5f, 1.0f, 0x0000ffffU, 1.0f, 1.0f, 1.0f), &full_hd));
        assert(!compare_triangle(make_vertex(0.0f, 0.0f, 0.0f, 1.0f, 0xff0000ffU, 0.0f, 0.0f, 1.0f),
                                 make_vertex(1920.0f, 1080.0f, 0.5f, 1.0f, 0x0000ffffU, 1.0f, 1.0f, 1.0f),
                                 make_vertex(0.0f, 1080.0f, 1.0f, 1.0f, 0x00ff00ffU, 0.0f, 1.0f, 1.0f), &full_hd));
    }
    compare_triangle_all_scissors(make_vertex(20.0f, 20.0f, 0.0f, 1.0f, 0xffffffffU, 0.0f, 0.0f, 1.0f),
                                  make_vertex(20.0f, 20.0f, 0.0f, 1.0f, 0xffffffffU, 0.0f, 0.0f, 1.0f),
                                  make_vertex(20.0f, 20.0f, 0.0f, 1.0f, 0xffffffffU, 0.0f, 0.0f, 1.0f));
}

static uint32_t le_word(const uint8_t *bytes, size_t index)
{
    const uint8_t *p = bytes + index * 4U;
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

template <typename Register>
static void compare_register(const RixCmdWriter& ours, const Register& reg)
{
    rr::WriteRegisterCmd upstream { rr::RegisterVariant { reg } };
    assert(ours.length == 8U);
    assert(le_word(ours.bytes, 0U) == upstream.command());
    assert(le_word(ours.bytes, 1U) == upstream.payload()[0]);
}

template <typename Register>
static void compare_masked_register(const RixCmdWriter& ours, const Register& reg, uint32_t mask)
{
    rr::WriteRegisterCmd upstream { rr::RegisterVariant { reg } };
    assert(ours.length == 8U);
    assert(le_word(ours.bytes, 0U) == upstream.command());
    assert(le_word(ours.bytes, 1U) == (upstream.payload()[0] & mask));
}

static void test_commands(void)
{
    uint8_t bytes[512] {};
    RixCmdWriter ours;
    std::array<float, 33> fog {};
    std::array<std::size_t, 3> page_numbers { 0U, 1U, 2U };
    uint32_t pages[3] { 0x1c000000U, 0x1c000800U, 0x1c001000U };
    rr::FogLutStreamCmd upstream_fog;
    rr::TextureStreamCmd upstream_texture { 0U, page_numbers };
    rr::FramebufferCmd upstream_framebuffer { true, true, false, 16000U };
    for (size_t i = 0; i < fog.size(); ++i) fog[i] = static_cast<float>(i) / 32.0f;
    upstream_fog = rr::FogLutStreamCmd { fog };
    upstream_framebuffer.enableMemset();
    upstream_framebuffer.commitFramebuffer();

    rix_cmd_init(&ours, bytes, sizeof(bytes));
    assert(rix_cmd_fog_lut(&ours, fog.data()));
    assert(le_word(bytes, 0U) == upstream_fog.command());
    for (size_t i = 0; i < upstream_fog.payload().size(); ++i)
        assert(le_word(bytes, i + 1U) == static_cast<uint32_t>(upstream_fog.payload()[i]));

    rix_cmd_init(&ours, bytes, sizeof(bytes));
    assert(rix_cmd_texture_pages(&ours, 0U, pages, 3U));
    assert(le_word(bytes, 0U) == upstream_texture.command());
    for (size_t i = 0; i < upstream_texture.payload().size(); ++i)
        assert(le_word(bytes, i + 1U) == upstream_texture.payload()[i]);

    rix_cmd_init(&ours, bytes, sizeof(bytes));
    assert(rix_cmd_framebuffer(&ours, RIX_FRAMEBUFFER_MEMSET | RIX_FRAMEBUFFER_COMMIT |
                               RIX_FRAMEBUFFER_COLOR | RIX_FRAMEBUFFER_DEPTH, 16000U));
    /* Upstream's generic constructor page-aligns a transfer to 16,384 pixels.
     * ZZ9000's IF writer deliberately emits its exact 16,000-pixel request so
     * it cannot overrun a 25-line destination band.  The operation bits remain
     * an upstream byte-for-byte match. */
    assert((le_word(bytes, 0U) & 0xf00000ffU) == (upstream_framebuffer.command() & 0xf00000ffU));
    assert((le_word(bytes, 0U) >> 8U & 0xfffffU) == 16000U);
    assert((upstream_framebuffer.command() >> 8U & 0xfffffU) == 16384U);
}

static void test_stencil_register(void)
{
    struct Compare {
        RixCompareFunc ours;
        rr::TestFunc upstream;
    };
    struct Operation {
        RixStencilOp ours;
        rr::StencilOp upstream;
    };
    constexpr std::array<Compare, 8> funcs {{
        { RIX_FUNC_NEVER, rr::TestFunc::NEVER },
        { RIX_FUNC_LESS, rr::TestFunc::LESS },
        { RIX_FUNC_EQUAL, rr::TestFunc::EQUAL },
        { RIX_FUNC_LEQUAL, rr::TestFunc::LEQUAL },
        { RIX_FUNC_GREATER, rr::TestFunc::GREATER },
        { RIX_FUNC_NOTEQUAL, rr::TestFunc::NOTEQUAL },
        { RIX_FUNC_GEQUAL, rr::TestFunc::GEQUAL },
        { RIX_FUNC_ALWAYS, rr::TestFunc::ALWAYS }
    }};
    constexpr std::array<Operation, 8> ops {{
        { RIX_STENCIL_KEEP, rr::StencilOp::KEEP },
        { RIX_STENCIL_ZERO, rr::StencilOp::ZERO },
        { RIX_STENCIL_REPLACE, rr::StencilOp::REPLACE },
        { RIX_STENCIL_INCR, rr::StencilOp::INCR },
        { RIX_STENCIL_DECR, rr::StencilOp::DECR },
        { RIX_STENCIL_INVERT, rr::StencilOp::INVERT },
        { RIX_STENCIL_INCR_WRAP, rr::StencilOp::INCR_WRAP },
        { RIX_STENCIL_DECR_WRAP, rr::StencilOp::DECR_WRAP }
    }};
    uint8_t bytes[8];
    RixCmdWriter ours;
    for (unsigned i = 0U; i < 16U; ++i) {
        const Compare func = funcs[i % funcs.size()];
        const Operation fail = ops[i % ops.size()];
        const Operation zfail = ops[(i + 1U) % ops.size()];
        const Operation zpass = ops[(i + 2U) % ops.size()];
        const RixStencilState stencil {
            func.ours, fail.ours, zfail.ours, zpass.ours,
            static_cast<uint8_t>(i), static_cast<uint8_t>(i ^ 5U),
            static_cast<uint8_t>(i ^ 10U), static_cast<uint8_t>(i ^ 15U)
        };
        rr::StencilReg upstream;
        upstream.setTestFunc(func.upstream);
        upstream.setOpFail(fail.upstream);
        upstream.setOpZFail(zfail.upstream);
        upstream.setOpZPass(zpass.upstream);
        upstream.setMask(stencil.read_mask);
        upstream.setRef(stencil.ref);
        upstream.setClearStencil(stencil.clear);
        upstream.setStencilMask(stencil.write_mask);
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_stencil_state(&ours, &stencil));
        compare_masked_register(ours, upstream, 0x0fffffffU);
    }
}

static void test_render_registers(void)
{
    uint8_t bytes[16] {};
    RixCmdWriter ours;
    uint32_t random = 0x9f46a311U;
    for (unsigned i = 0; i < 256U; ++i) {
        const uint32_t value = next_random(random);
        const uint16_t x0 = static_cast<uint16_t>(value);
        const uint16_t y0 = static_cast<uint16_t>(value >> 16);
        const uint16_t x1 = static_cast<uint16_t>(next_random(random));
        const uint16_t y1 = static_cast<uint16_t>(next_random(random) >> 16);
        const uint32_t rgba = next_random(random);
        RixFragmentState fragment {};
        RixTexEnvState texenv {};
        RixTextureState texture {};
        rr::FeatureEnableReg features;
        rr::FragmentPipelineReg upstream_fragment;
        rr::TexEnvReg upstream_texenv;
        rr::TmuTextureReg upstream_texture;
        rr::ColorBufferClearColorReg clear_color;
        rr::DepthBufferClearDepthReg clear_depth;
        rr::FogColorReg fog_color;
        rr::TexEnvColorReg texenv_color;
        rr::RenderResolutionReg resolution;
        rr::YOffsetReg yoffset;
        rr::ScissorStartReg scissor_start;
        rr::ScissorEndReg scissor_end;
        rr::ColorBufferAddrReg color_buffer;
        rr::DepthBufferAddrReg depth_buffer;
        rr::StencilBufferAddrReg stencil_buffer;

        features.setEnableFog((value & RIX_FEATURE_FOG) != 0U);
        features.setEnableBlending((value & RIX_FEATURE_BLEND) != 0U);
        features.setEnableDepthTest((value & RIX_FEATURE_DEPTH) != 0U);
        features.setEnableAlphaTest((value & RIX_FEATURE_ALPHA) != 0U);
        features.setEnableStencilTest((value & RIX_FEATURE_STENCIL) != 0U);
        features.setEnableScissor((value & RIX_FEATURE_SCISSOR) != 0U);
        features.setEnableTmu(0U, (value & RIX_FEATURE_TMU0) != 0U);
        features.setEnableLogicOp((value & RIX_FEATURE_LOGIC) != 0U);
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_feature_enable(&ours, value));
        /* Upstream leaves FeatureEnableReg's reserved high bits unspecified.
         * Bits 11:9 are the ZZ9000 blend equation, which upstream does not
         * have: the rest of the word must match upstream, and those bits
         * must pass through unchanged. */
        {
            rr::WriteRegisterCmd upstream { rr::RegisterVariant { features } };
            const uint32_t word = le_word(ours.bytes, 1U);
            assert(ours.length == 8U);
            assert(le_word(ours.bytes, 0U) == upstream.command());
            assert((word & ~RIX_FEATURE_BLEND_EQUATION_MASK) == (upstream.payload()[0] & 0x17fU));
            assert((word & RIX_FEATURE_BLEND_EQUATION_MASK) == (value & RIX_FEATURE_BLEND_EQUATION_MASK));
        }

        fragment.depth_func = static_cast<uint8_t>(next_random(random) & 7U);
        fragment.alpha_func = static_cast<uint8_t>(next_random(random) & 7U);
        fragment.alpha_ref = static_cast<uint8_t>(next_random(random));
        fragment.depth_mask = static_cast<uint8_t>(next_random(random) & 1U);
        fragment.color_mask_r = static_cast<uint8_t>(next_random(random) & 1U);
        fragment.color_mask_g = static_cast<uint8_t>(next_random(random) & 1U);
        fragment.color_mask_b = static_cast<uint8_t>(next_random(random) & 1U);
        fragment.color_mask_a = static_cast<uint8_t>(next_random(random) & 1U);
        fragment.src_factor = static_cast<uint8_t>(next_random(random) % 11U);
        fragment.dst_factor = static_cast<uint8_t>(next_random(random) % 11U);
        fragment.logic_op = static_cast<uint8_t>(next_random(random) & 15U);
        upstream_fragment.setDepthFunc(static_cast<rr::TestFunc>(fragment.depth_func));
        upstream_fragment.setAlphaFunc(static_cast<rr::TestFunc>(fragment.alpha_func));
        upstream_fragment.setRefAlphaValue(fragment.alpha_ref);
        upstream_fragment.setDepthMask(fragment.depth_mask != 0U);
        upstream_fragment.setColorMaskR(fragment.color_mask_r != 0U);
        upstream_fragment.setColorMaskG(fragment.color_mask_g != 0U);
        upstream_fragment.setColorMaskB(fragment.color_mask_b != 0U);
        upstream_fragment.setColorMaskA(fragment.color_mask_a != 0U);
        upstream_fragment.setBlendFuncSFactor(static_cast<rr::BlendFunc>(fragment.src_factor));
        upstream_fragment.setBlendFuncDFactor(static_cast<rr::BlendFunc>(fragment.dst_factor));
        upstream_fragment.setLogicOp(static_cast<rr::LogicOp>(fragment.logic_op));
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_fragment_state(&ours, &fragment));
        compare_masked_register(ours, upstream_fragment, 0x7fffffffU);

        texenv.combine_rgb = static_cast<uint8_t>(next_random(random) & 7U);
        texenv.combine_alpha = static_cast<uint8_t>(next_random(random) & 7U);
        for (unsigned channel = 0; channel < 3U; ++channel) {
            texenv.src_rgb[channel] = static_cast<uint8_t>(next_random(random) & 3U);
            texenv.src_alpha[channel] = static_cast<uint8_t>(next_random(random) & 3U);
            texenv.operand_rgb[channel] = static_cast<uint8_t>(next_random(random) & 3U);
            texenv.operand_alpha[channel] = static_cast<uint8_t>(next_random(random) & 1U);
        }
        texenv.shift_rgb = static_cast<uint8_t>(next_random(random) & 3U);
        texenv.shift_alpha = static_cast<uint8_t>(next_random(random) & 3U);
        upstream_texenv.setCombineRgb(static_cast<rr::Combine>(texenv.combine_rgb));
        upstream_texenv.setCombineAlpha(static_cast<rr::Combine>(texenv.combine_alpha));
        upstream_texenv.setSrcRegRgb0(static_cast<rr::SrcReg>(texenv.src_rgb[0]));
        upstream_texenv.setSrcRegRgb1(static_cast<rr::SrcReg>(texenv.src_rgb[1]));
        upstream_texenv.setSrcRegRgb2(static_cast<rr::SrcReg>(texenv.src_rgb[2]));
        upstream_texenv.setSrcRegAlpha0(static_cast<rr::SrcReg>(texenv.src_alpha[0]));
        upstream_texenv.setSrcRegAlpha1(static_cast<rr::SrcReg>(texenv.src_alpha[1]));
        upstream_texenv.setSrcRegAlpha2(static_cast<rr::SrcReg>(texenv.src_alpha[2]));
        upstream_texenv.setOperandRgb0(static_cast<rr::Operand>(texenv.operand_rgb[0]));
        upstream_texenv.setOperandRgb1(static_cast<rr::Operand>(texenv.operand_rgb[1]));
        upstream_texenv.setOperandRgb2(static_cast<rr::Operand>(texenv.operand_rgb[2]));
        upstream_texenv.setOperandAlpha0(static_cast<rr::Operand>(texenv.operand_alpha[0]));
        upstream_texenv.setOperandAlpha1(static_cast<rr::Operand>(texenv.operand_alpha[1]));
        upstream_texenv.setOperandAlpha2(static_cast<rr::Operand>(texenv.operand_alpha[2]));
        upstream_texenv.setShiftRgb(texenv.shift_rgb);
        upstream_texenv.setShiftAlpha(texenv.shift_alpha);
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_tex_env(&ours, 0U, &texenv));
        compare_masked_register(ours, upstream_texenv, 0x7fffffffU);

        texture.width_log2 = static_cast<uint8_t>(next_random(random) % 9U);
        texture.height_log2 = static_cast<uint8_t>(next_random(random) % 9U);
        texture.clamp_s = static_cast<uint8_t>(next_random(random) & 1U);
        texture.clamp_t = static_cast<uint8_t>(next_random(random) & 1U);
        texture.mag_linear = static_cast<uint8_t>(next_random(random) & 1U);
        texture.min_linear = static_cast<uint8_t>(next_random(random) & 1U);
        texture.pixel_format = static_cast<uint8_t>(next_random(random) % 3U);
        upstream_texture.setTextureWidth(static_cast<uint16_t>(1U << texture.width_log2));
        upstream_texture.setTextureHeight(static_cast<uint16_t>(1U << texture.height_log2));
        upstream_texture.setWrapModeS(static_cast<rr::TextureWrapMode>(texture.clamp_s));
        upstream_texture.setWrapModeT(static_cast<rr::TextureWrapMode>(texture.clamp_t));
        upstream_texture.setEnableMagFilter(texture.mag_linear != 0U);
        upstream_texture.setEnableMinFilter(texture.min_linear != 0U);
        upstream_texture.setPixelFormat(static_cast<rr::DevicePixelFormat>(texture.pixel_format));
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_texture_state(&ours, 0U, &texture));
        compare_masked_register(ours, upstream_texture, 0xffffU);

        clear_color.setRed(static_cast<uint8_t>(rgba >> 24));
        clear_color.setGreen(static_cast<uint8_t>(rgba >> 16));
        clear_color.setBlue(static_cast<uint8_t>(rgba >> 8));
        clear_color.setAlpha(static_cast<uint8_t>(rgba));
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_clear_color(&ours, rgba));
        compare_register(ours, clear_color);

        clear_depth.setValue(value);
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_clear_depth(&ours, static_cast<uint16_t>(value)));
        compare_register(ours, clear_depth);

        fog_color.setRed(static_cast<uint8_t>(rgba >> 24));
        fog_color.setGreen(static_cast<uint8_t>(rgba >> 16));
        fog_color.setBlue(static_cast<uint8_t>(rgba >> 8));
        fog_color.setAlpha(static_cast<uint8_t>(rgba));
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_fog_color(&ours, rgba));
        compare_register(ours, fog_color);

        texenv_color.setTmu(0U);
        texenv_color.setRed(static_cast<uint8_t>(rgba >> 24));
        texenv_color.setGreen(static_cast<uint8_t>(rgba >> 16));
        texenv_color.setBlue(static_cast<uint8_t>(rgba >> 8));
        texenv_color.setAlpha(static_cast<uint8_t>(rgba));
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_tex_env_color(&ours, 0U, rgba));
        compare_register(ours, texenv_color);

        resolution.setX(x0);
        resolution.setY(y0);
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_resolution(&ours, x0, y0));
        compare_register(ours, resolution);

        yoffset.setX(0U);
        yoffset.setY(y0);
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_y_offset(&ours, y0));
        compare_register(ours, yoffset);

        scissor_start.setX(x0);
        scissor_start.setY(y0);
        scissor_end.setX(x1);
        scissor_end.setY(y1);
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_scissor(&ours, x0, y0, x1, y1));
        assert(ours.length == 16U);
        assert(le_word(bytes, 0U) == (RIX_OP_RENDER_CONFIG | scissor_start.getAddr()));
        assert(le_word(bytes, 1U) == scissor_start.serialize());
        assert(le_word(bytes, 2U) == (RIX_OP_RENDER_CONFIG | scissor_end.getAddr()));
        assert(le_word(bytes, 3U) == scissor_end.serialize());

        /* The C API receives the already translated device bus address. */
        color_buffer.deserialize(value);
        depth_buffer.deserialize(next_random(random));
        stencil_buffer.deserialize(next_random(random));
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_buffer_address(&ours, RIX_REG_COLOR_BUFFER_ADDR, color_buffer.serialize()));
        compare_register(ours, color_buffer);
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_buffer_address(&ours, RIX_REG_DEPTH_BUFFER_ADDR, depth_buffer.serialize()));
        compare_register(ours, depth_buffer);
        rix_cmd_init(&ours, bytes, sizeof(bytes));
        assert(rix_cmd_buffer_address(&ours, RIX_REG_STENCIL_BUFFER_ADDR, stencil_buffer.serialize()));
        compare_register(ours, stencil_buffer);
    }
}

static rr::InternalPixelFormat upstream_texture_format(enum RixTextureFormat format)
{
    switch (format) {
    case RIX_TEXTURE_RGB565: return rr::InternalPixelFormat::RGB;
    case RIX_TEXTURE_RGBA4444: return rr::InternalPixelFormat::RGBA;
    case RIX_TEXTURE_RGBA5551: return rr::InternalPixelFormat::RGBA1;
    default: assert(false); return rr::InternalPixelFormat::RGB;
    }
}

static void test_texture_uploads(void)
{
    constexpr size_t max_texels = 256U * 256U;
    std::array<uint32_t, max_texels> input {};
    std::array<uint8_t, max_texels * 4U> client {};
    std::array<uint8_t, max_texels * 2U> ours {};
    uint32_t random = 0x4f4b1d2eU;
    for (unsigned format = RIX_TEXTURE_RGBA4444; format <= RIX_TEXTURE_RGB565; ++format) {
        for (size_t side = 256U; side != 0U; side >>= 1U) {
            const size_t count = side * side;
            std::shared_ptr<uint16_t> upstream { new uint16_t[count], std::default_delete<uint16_t[]>() };
            rr::ImageConverter converter;
            for (size_t i = 0U; i < count; ++i) {
                const uint32_t rgba = next_random(random);
                input[i] = rgba;
                client[i * 4U] = static_cast<uint8_t>(rgba >> 24);
                client[i * 4U + 1U] = static_cast<uint8_t>(rgba >> 16);
                client[i * 4U + 2U] = static_cast<uint8_t>(rgba >> 8);
                client[i * 4U + 3U] = static_cast<uint8_t>(rgba);
            }
            converter.convertUnpack(upstream, upstream_texture_format(static_cast<enum RixTextureFormat>(format)),
                                    side, 0, 0, static_cast<GLsizei>(side),
                                    static_cast<GLsizei>(side), GL_RGBA, GL_UNSIGNED_BYTE, client.data());
            assert(rix_texture_convert_rgba8_le(ours.data(), count * 2U, input.data(), count,
                                                static_cast<enum RixTextureFormat>(format)));
            assert(std::memcmp(ours.data(), upstream.get(), count * 2U) == 0);
        }
    }
}

int main()
{
    test_triangles();
    std::printf("rix triangle planes: %u unscissored (%u wrapped) and %u scissored (%u wrapped) visible descriptors, worst error/bound %.3Lg\n",
                visible_cases[0], wrapped_cases[0], visible_cases[1], wrapped_cases[1], worst_error_ratio);
    /* The shipped path scissors to the render target, so the random set must
     * not wrap there.  Most unscissored descriptors must be ordinary so the
     * planes are really compared. */
    assert(wrapped_cases[1] == 0U);
    assert(visible_cases[0] - wrapped_cases[0] >= 1500U);
    test_commands();
    test_stencil_register();
    test_render_registers();
    test_texture_uploads();
    std::puts("rix upstream differential: 2003 triangles each unscissored, target-scissored and narrow-scissored, plus one oversized triangle (integer words only); 16 stencil cases; 256 each of feature, fragment, texenv, texture, clear color/depth, fog, texenv color, resolution, y offset, scissor, and 3 buffer addresses; RGB565/RGBA4444/RGBA5551 256x256 plus 8 mip levels; fog, texture pages, framebuffer");
    return 0;
}
