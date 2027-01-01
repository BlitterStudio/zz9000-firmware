/*
 * MiniGL RasterIX backend.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "minigl_rix_backend.h"
#include "mw_state.h"
#include "rix_texture.h"
#include "minigl_platform.h"
#include "minigl_profile.h"

#if defined(MINIGL_HOST_TEST) || defined(MINIGL_SERVICE_HOST_TEST)
void (*g_rix_test_log)(const char *fmt, ...) = NULL;
#if defined(MINIGL_HOST_TEST)
MiniGLRixWork minigl_rix_work;
#endif
#define RIX_LOG(...) do { if (g_rix_test_log) g_rix_test_log(__VA_ARGS__); } while (0)
#else
#define RIX_LOG(...) minigl_platform_logf(__VA_ARGS__)
#endif

#if !defined(MINIGL_HOST_TEST) && !defined(MINIGL_SERVICE_HOST_TEST) && \
    !defined(MINIGL_MODULE)
#include "xil_io.h"
#define RIX_PS_DIAGNOSTICS 1
#else
#define RIX_PS_DIAGNOSTICS 0
#endif

#if defined(MINIGL_MODULE)
extern void zzm_module_yield_wait(void);
extern int zzm_module_can_park(void);
#endif
static int backend_yield_wait(MiniGLRixBackend *backend,
                              MiniGLProfileFeedWait reason)
{
    int yielded = 0;
#if defined(MINIGL_PROFILE_ACTIVE)
    uint64_t began = minigl_platform_time_us();
#else
    (void)reason;
#endif

    if (backend->error)
        return 0;
    if (backend->platform.can_park != NULL &&
        !backend->platform.can_park(backend->platform.context))
        return 0;
#if defined(MINIGL_MODULE) && !defined(MINIGL_HOST_TEST)
    if (!zzm_module_can_park())
        return 0;
#endif
    if (backend->platform.yield_wait != NULL) {
        backend->platform.yield_wait(backend->platform.context);
        yielded = 1;
    }
#if defined(MINIGL_MODULE) && !defined(MINIGL_HOST_TEST)
    else {
        zzm_module_yield_wait();
        yielded = 1;
    }
#endif
#if defined(MINIGL_PROFILE_ACTIVE)
    if (yielded)
        minigl_profile_feed_wait(reason, minigl_platform_time_us() - began);
#endif
    return yielded && !backend->error;
}

#if defined(MINIGL_HOST_TEST)
__attribute__((weak)) uint64_t minigl_platform_time_us(void)
{
    return 0U;
}
#endif

#include <string.h>
#include <float.h>
#include <math.h>

#define RIX_TIMEOUT 1000000U
#define RIX_ASYNC_WAIT_LOG_US 1000000ULL
#define RIX_ASYNC_WAIT_TIMEOUT_US 3000000ULL
/* Start-up PL330 self-test: leading parser NOPs put the packet past one
 * 16-word burst plus a tail before the fence MEMSET that proves delivery. */
#define RIX_DMA_SELF_TEST_NOPS 24U
#define RIX_DMA_SELF_TEST_FENCE 0xa55aU
#define RIX_AFI_RD_CTRL 0x00U
#define RIX_AFI_RD_ISSUING_CAP 0x04U
#define RIX_AFI_RD_QOS 0x08U
#define RIX_AFI_RD_DATAFIFO_LEVEL 0x0cU
#define RIX_AFI_RD_DEBUG 0x10U
#define RIX_AFI_WR_CTRL 0x14U
#define RIX_AFI_WR_ISSUING_CAP 0x18U
#define RIX_AFI_WR_QOS 0x1cU
#define RIX_AFI_WR_DATAFIFO_LEVEL 0x20U
#define RIX_AFI_WR_DEBUG 0x24U
#define GL_COLOR_BUFFER_BIT 0x00004000U
#define GL_DEPTH_BUFFER_BIT 0x00000100U
#define GL_STENCIL_BUFFER_BIT 0x00000400U
#define RIX_NATIVE_CLEAR_WORDS 16U
#define GL_FILL 0x1b02U
#define GL_FUNC_ADD 0x8006U
#define GL_REPEAT 0x2901U
#define GL_CLAMP 0x2900U
#define GL_CLAMP_TO_EDGE 0x812fU
#define GL_CLAMP_TO_BORDER 0x812dU
#define GL_MIRRORED_REPEAT 0x8370U
#define GL_NEAREST 0x2600U
#define GL_LINEAR 0x2601U
#define GL_NEAREST_MIPMAP_NEAREST 0x2700U
#define GL_LINEAR_MIPMAP_NEAREST 0x2701U
#define GL_NEAREST_MIPMAP_LINEAR 0x2702U
#define GL_LINEAR_MIPMAP_LINEAR 0x2703U
#define GL_REPLACE 0x1e01U
#define GL_MODULATE 0x2100U
#ifndef GL_DECAL
#define GL_DECAL 0x2101U
#endif
#ifndef GL_BLEND
#define GL_BLEND 0x0be2U
#endif
#ifndef GL_ADD
#define GL_ADD 0x0104U
#endif

static int map_compare(uint16_t value, uint8_t *out)
{
    switch (value) {
    case ZZ9K_MGL_WIRE_ALWAYS: *out = RIX_FUNC_ALWAYS; break;
    case ZZ9K_MGL_WIRE_NEVER: *out = RIX_FUNC_NEVER; break;
    case ZZ9K_MGL_WIRE_LESS: *out = RIX_FUNC_LESS; break;
    case ZZ9K_MGL_WIRE_EQUAL: *out = RIX_FUNC_EQUAL; break;
    case ZZ9K_MGL_WIRE_LEQUAL: *out = RIX_FUNC_LEQUAL; break;
    case ZZ9K_MGL_WIRE_GREATER: *out = RIX_FUNC_GREATER; break;
    case ZZ9K_MGL_WIRE_NOTEQUAL: *out = RIX_FUNC_NOTEQUAL; break;
    case ZZ9K_MGL_WIRE_GEQUAL: *out = RIX_FUNC_GEQUAL; break;
    default: return 0;
    }
    return 1;
}

/* The blend equation as bits 11:9 of the feature register. Whether the image
 * has them is checked in minigl_rix_backend_eval_fallback. */
static int map_blend_equation(uint16_t value, uint32_t *out)
{
    switch (value) {
    case ZZ9K_MGL_WIRE_FUNC_ADD: *out = RIX_BLEND_EQUATION_ADD; break;
    case ZZ9K_MGL_WIRE_FUNC_SUBTRACT: *out = RIX_BLEND_EQUATION_SUBTRACT; break;
    case ZZ9K_MGL_WIRE_FUNC_REVERSE_SUBTRACT: *out = RIX_BLEND_EQUATION_REVERSE_SUBTRACT; break;
    case ZZ9K_MGL_WIRE_MIN: *out = RIX_BLEND_EQUATION_MIN; break;
    case ZZ9K_MGL_WIRE_MAX: *out = RIX_BLEND_EQUATION_MAX; break;
    default: return 0;
    }
    *out <<= RIX_FEATURE_BLEND_EQUATION_SHIFT;
    return 1;
}

static int map_blend(uint16_t value, uint8_t *out)
{
    switch (value) {
    case ZZ9K_MGL_WIRE_ZERO: *out = RIX_BLEND_ZERO; break;
    case ZZ9K_MGL_WIRE_ONE: *out = RIX_BLEND_ONE; break;
    case ZZ9K_MGL_WIRE_DST_COLOR: *out = RIX_BLEND_DST_COLOR; break;
    case ZZ9K_MGL_WIRE_SRC_COLOR: *out = RIX_BLEND_SRC_COLOR; break;
    case ZZ9K_MGL_WIRE_ONE_MINUS_DST_COLOR: *out = RIX_BLEND_ONE_MINUS_DST_COLOR; break;
    case ZZ9K_MGL_WIRE_ONE_MINUS_SRC_COLOR: *out = RIX_BLEND_ONE_MINUS_SRC_COLOR; break;
    case ZZ9K_MGL_WIRE_SRC_ALPHA: *out = RIX_BLEND_SRC_ALPHA; break;
    case ZZ9K_MGL_WIRE_ONE_MINUS_SRC_ALPHA: *out = RIX_BLEND_ONE_MINUS_SRC_ALPHA; break;
    case ZZ9K_MGL_WIRE_DST_ALPHA: *out = RIX_BLEND_DST_ALPHA; break;
    case ZZ9K_MGL_WIRE_ONE_MINUS_DST_ALPHA: *out = RIX_BLEND_ONE_MINUS_DST_ALPHA; break;
    case ZZ9K_MGL_WIRE_SRC_ALPHA_SATURATE: *out = RIX_BLEND_SRC_ALPHA_SATURATE; break;
    default: return 0;
    }
    return 1;
}

#define RIX_COMBINE_VALID (UINT32_C(1) << 31)
#define RIX_COMBINE_RGB 1U
#define RIX_COMBINE_ALPHA 2U
#define RIX_COMBINE_AMPLIFY 4U
#define RIX_COMBINE_SWIZZLE_RGB 8U
#define RIX_COMBINE_SWIZZLE_ALPHA 16U
/* The mapping needs TEX_ENV_EXT or the DOT3 rounding of the COMBINE capability. */
#define RIX_COMBINE_EXTENDED 32U
/* RIX_COMBINE_ALPHA and RIX_COMBINE_AMPLIFY of the alpha function alone.  Its
 * result is the fragment alpha, which only the blend and the alpha test read:
 * RasterIX draws into RGB565, which keeps no alpha.  Without those the alpha
 * function's inputs cannot change a pixel (backend_combine_inputs). */
#define RIX_COMBINE_ALPHA_OUT 64U
#define RIX_COMBINE_AMPLIFY_ALPHA_OUT 128U

/* Arguments the function reads, 0 for one RasterIX cannot run.  DOT3 is an RGB
 * function only; it and the ATI combine3 functions need the COMBINE capability. */
static unsigned combine_mode(uint32_t mode, int rgb, uint8_t *out, uint8_t *combine3,
                             uint32_t *inputs)
{
    *combine3 = RIX_TEX3_NONE;
    switch (mode) {
    case MW_GL_REPLACE: *out = RIX_TEX_REPLACE; return 1U;
    case MW_GL_MODULATE: *out = RIX_TEX_MODULATE; return 2U;
    case MW_GL_ADD: *out = RIX_TEX_ADD; return 2U;
    case MW_GL_ADD_SIGNED: *out = RIX_TEX_ADD_SIGNED; return 2U;
    case MW_GL_INTERPOLATE: *out = RIX_TEX_INTERPOLATE; return 3U;
    case MW_GL_SUBTRACT: *out = RIX_TEX_SUBTRACT; return 2U;
    case MW_GL_MODULATE_ADD_ATI: *combine3 = RIX_TEX3_MODULATE_ADD; break;
    case MW_GL_MODULATE_SIGNED_ADD_ATI: *combine3 = RIX_TEX3_MODULATE_SIGNED_ADD; break;
    case MW_GL_MODULATE_SUBTRACT_ATI: *combine3 = RIX_TEX3_MODULATE_SUBTRACT; break;
    case MW_GL_DOT3_RGB:
    case MW_GL_DOT3_RGB_EXT:
    case MW_GL_DOT3_RGBA:
    case MW_GL_DOT3_RGBA_EXT:
        /* Without the capability the RTL rounds each of the three products
         * before summing and multiplying by four (12 steps for a zero dot
         * product); with it the products are summed exactly and rounded once. */
        if (!rgb)
            return 0U;
        *out = mode == MW_GL_DOT3_RGB || mode == MW_GL_DOT3_RGB_EXT ? RIX_TEX_DOT3_RGB :
                                                                     RIX_TEX_DOT3_RGBA;
        *inputs |= RIX_COMBINE_EXTENDED;
        return 2U;
    default: return 0U;
    }
    /* combine3: the base function field is unused, the extension replaces it. */
    *out = RIX_TEX_MODULATE;
    *inputs |= RIX_COMBINE_EXTENDED;
    return 3U;
}

/* A ZERO or ONE source reads the constant register when nothing else needs it
 * (`live_constant` clear; the register is then set to zero).  Otherwise it is
 * a ZERO source of TEX_ENV_EXT.  ONE is ZERO with the operand inverted. */
static int combine_arg(uint32_t source, uint32_t operand, int rgb, int live_constant,
                       uint8_t *mapped_source, uint8_t *mapped_operand, uint8_t *zero,
                       unsigned *constants, uint32_t *inputs)
{
    switch (operand) {
    case MW_GL_SRC_COLOR: *mapped_operand = RIX_TEXOP_SRC_COLOR; break;
    case MW_GL_ONE_MINUS_SRC_COLOR: *mapped_operand = RIX_TEXOP_ONE_MINUS_SRC_COLOR; break;
    case MW_GL_SRC_ALPHA: *mapped_operand = RIX_TEXOP_SRC_ALPHA; break;
    case MW_GL_ONE_MINUS_SRC_ALPHA: *mapped_operand = RIX_TEXOP_ONE_MINUS_SRC_ALPHA; break;
    default: return 0;
    }
    if (!rgb && *mapped_operand > RIX_TEXAOP_ONE_MINUS_SRC_ALPHA)
        return 0;
    switch (source) {
    case 0x1702U: /* GL_TEXTURE */
    case MW_GL_TEXTURE0: *mapped_source = RIX_TEXSRC_TEXTURE; break;
    case MW_GL_PREVIOUS: /* At stage zero these both read the primary colour. */
    case MW_GL_PRIMARY_COLOR: *mapped_source = RIX_TEXSRC_PRIMARY_COLOR; break;
    case MW_GL_CONSTANT:
        *constants |= 1U;
        *mapped_source = RIX_TEXSRC_CONSTANT;
        break;
    case MW_GL_ZERO:
    case MW_GL_ONE:
        if (live_constant) {
            *zero = 1U;
            *inputs |= RIX_COMBINE_EXTENDED;
        } else {
            *constants |= 2U;
        }
        *mapped_source = RIX_TEXSRC_CONSTANT;
        if (source == MW_GL_ONE)
            *mapped_operand ^= 1U;
        break;
    default:
        return 0;
    }
    return 1;
}

void minigl_rix_backend_map_combine(ZZ9KMiniGLPacketSetState *state, const mw_stage_state *stage)
{
    RixTexEnvState env = { 0 };
    unsigned nr, na, i, rgb_reads = 0U, alpha_reads = 0U, constants = 0U;
    uint32_t inputs = 0U;
    int live_constant = 0, dot3, dot3_ext;

    state->rix_combine_word = 0U;
    state->rix_combine_ext = 0U;
    state->rix_combine_inputs = 0U;
    if ((state->enabled_flags & (ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1)) !=
         ZZ9K_MGL_STATE_TEXTURE_2D_0 || stage->environment != MW_GL_COMBINE)
        return;
    nr = combine_mode(stage->combine_rgb, 1, &env.combine_rgb, &env.combine3_rgb, &inputs);
    dot3 = env.combine3_rgb == RIX_TEX3_NONE && nr != 0U && env.combine_rgb >= RIX_TEX_DOT3_RGB;
    dot3_ext = stage->combine_rgb == MW_GL_DOT3_RGB_EXT || stage->combine_rgb == MW_GL_DOT3_RGBA_EXT;
    if (dot3 && env.combine_rgb == RIX_TEX_DOT3_RGBA) {
        /* The dot product replaces the alpha result: the alpha function and
         * its arguments are not read, as on the CPU (args_alpha 0). */
        na = 0U;
        env.combine_alpha = RIX_TEX_REPLACE;
        env.src_alpha[0] = RIX_TEXSRC_PRIMARY_COLOR;
    } else {
        na = combine_mode(stage->combine_alpha, 0, &env.combine_alpha, &env.combine3_alpha,
                          &inputs);
        if (!na)
            return;
    }
    if (!nr)
        return;
    /* EXT dot3 applies neither scale, also not to the alpha of DOT3_RGB_EXT. */
    if (!dot3_ext) {
        env.shift_rgb = stage->rgb_scale == 4.0f ? 2U : stage->rgb_scale == 2.0f ? 1U : 0U;
        env.shift_alpha = stage->alpha_scale == 4.0f ? 2U : stage->alpha_scale == 2.0f ? 1U : 0U;
    }
    for (i = 0U; i < nr; ++i)
        live_constant |= stage->src_rgb[i] == MW_GL_CONSTANT;
    for (i = 0U; i < na; ++i)
        live_constant |= stage->src_alpha[i] == MW_GL_CONSTANT;
    for (i = 0U; i < nr; ++i) {
        if (!combine_arg(stage->src_rgb[i], stage->operand_rgb[i], 1, live_constant,
                         &env.src_rgb[i], &env.operand_rgb[i], &env.zero_rgb[i], &constants,
                         &inputs))
            return;
        if (env.src_rgb[i] == RIX_TEXSRC_TEXTURE) {
            inputs |= env.operand_rgb[i] <= RIX_TEXOP_ONE_MINUS_SRC_ALPHA ?
                      RIX_COMBINE_ALPHA : RIX_COMBINE_RGB;
            ++rgb_reads;
        }
    }
    for (i = 0U; i < na; ++i) {
        if (!combine_arg(stage->src_alpha[i], stage->operand_alpha[i], 0, live_constant,
                         &env.src_alpha[i], &env.operand_alpha[i], &env.zero_alpha[i],
                         &constants, &inputs))
            return;
        if (env.src_alpha[i] == RIX_TEXSRC_TEXTURE) {
            inputs |= RIX_COMBINE_ALPHA_OUT;
            ++alpha_reads;
        }
    }
    if (constants == 2U)
        state->tex_env_color[0] = 0U;
    /* DOT3 multiplies by four on its own. */
    if (rgb_reads && (rgb_reads > 1U || env.shift_rgb || dot3))
        inputs |= RIX_COMBINE_AMPLIFY;
    if (alpha_reads && (alpha_reads > 1U || env.shift_alpha))
        inputs |= RIX_COMBINE_AMPLIFY_ALPHA_OUT;
    state->rix_combine_inputs = inputs;
    state->rix_combine_word = RIX_COMBINE_VALID | rix_tex_env_word(&env);
    state->rix_combine_ext = rix_tex_env_ext_word(&env);
}

/* The GL 1.3 bits a pass of the draw has to honour in its texture
 * environment.  The secondary colour is not one: it is added by a second pass
 * with the texture off (see backend_emit_state). */
static uint32_t backend_gl13_texture_flags(const ZZ9KMiniGLPacketSetState *state)
{
    return state->gl13_flags & ~ZZ9K_MGL_GL13_SECONDARY;
}

/* COMBINE is mapped when its word is valid.  CUBE is a unit-0 cube drawn as
 * one 2D face texture per triangle; every other GL 1.3 bit stays on the CPU.
 * A cube with the secondary colour stays there too: the second pass walks the
 * op's triangles again, and a cube op changes its texture between them. */
static int backend_gl13_flags_ok(const ZZ9KMiniGLPacketSetState *state)
{
    uint32_t flags = backend_gl13_texture_flags(state);

    if ((flags & ~(ZZ9K_MGL_GL13_CUBE | ZZ9K_MGL_GL13_COMBINE)) != 0U)
        return 0;
    if ((flags & ZZ9K_MGL_GL13_COMBINE) != 0U &&
        (state->rix_combine_word & RIX_COMBINE_VALID) == 0U)
        return 0;
    if ((flags & ZZ9K_MGL_GL13_CUBE) != 0U &&
        (state->gl13_flags & ZZ9K_MGL_GL13_SECONDARY) != 0U)
        return 0;
    return 1;
}

/* Fog on RasterIX.
 *
 * The fog unit mixes the fragment colour toward the fog colour by an
 * intensity it reads from a 33-point table at W = 1 / p, where p is the
 * interpolated "w" plane of the triangle descriptor.  Nothing else reads that
 * plane (rix_setup normalises w before it builds the texture planes), so a
 * draw can put any screen-linear quantity in it.  The backend puts
 *
 *     p = s * b / w_clip = b / d,
 *
 * where the projection makes w_clip = s * d for eye distance d (see
 * minigl_rix_backend_set_projection) and b is the draw's fog base distance
 * (backend_fog_base).  W is then d / b, and table point i, at W = 2^i, holds
 * the fog factor of the distance b * 2^i.  The unit's limits shape this:
 *  - p of 0.5 or more (W of 2 or less) reads as no fog, so the fog factor
 *    must be 1 at every distance up to 2 * b.  Visible geometry has d >= n,
 *    the near distance: b = n / 4 keeps p <= 0.25 there, below the cutoff,
 *    which every fog mode needs.  Linear fog is 1 up to its start, so one
 *    that starts at 2 * b or later takes b up to n.  p is then at most 1 on
 *    visible geometry, which the S1.30 plane holds as it holds depth.
 *  - The plane reaches the table as S1.15, so p below 2^-15 reads 0, which
 *    means fully fogged: distances from b * 2^15 on.  A draw whose fog still
 *    lets light through there stays on the CPU (backend_fog_supported).  The
 *    same step limits how finely the unit tells distances apart, to about
 *    d / (b * 2^15) of d, so the largest base is also the most precise.
 *  - The table is interpolated linearly in p, that is in 1/W, between its
 *    points.  Exp and exp2 fog are smooth enough for that; linear fog is
 *    exact at the points and off by up to 17% of an octave's span between
 *    them.
 * The unit mixes RGB only and keeps alpha, as GL does.
 *
 * Under an orthographic projection the clip w is 1 and says nothing about
 * the distance.  The CPU interpolates each vertex's fog coordinate c
 * (MiniGLRixVertex.fog) and fogs by f(|c|).  A triangle whose three vertices
 * have one coordinate c is fogged by f(|c|) everywhere, and so is an op whose
 * triangles all have c: its table holds that factor at every point, and its
 * plane is the constant p = 1/4, which reads it.  A triangle with another
 * coordinate starts a new op (backend_fog_distance); one whose vertices
 * differ stays on the CPU. */
#define GL_EXP 0x0800U
#define GL_EXP2 0x0801U
#define BACKEND_FOG_POINTS 33U
#define BACKEND_FOG_COLOR_WORDS 2U
#define BACKEND_FOG_LUT_WORDS 65U
/* Eye distance, in fog bases, from which the fog plane reads 0. */
#define BACKEND_FOG_REACH 32768.0f
/* Past the reach the unit fogs fully; a factor below 1/64 (four levels of
 * 255) there is not worth a CPU draw. */
#define BACKEND_FOG_TAIL (1.0f / 64.0f)

/* The fog factor of an eye distance, as the CPU rasterizer computes it
 * (apply_fog in minigl_raster.c), clamped to [0, 1]. */
static float backend_fog_factor(const ZZ9KMiniGLPacketSetState *state, float distance)
{
    float factor;

    if (state->fog_mode == GL_EXP) {
        factor = expf(-state->fog_density * distance);
    } else if (state->fog_mode == GL_EXP2) {
        float density_distance = state->fog_density * distance;

        factor = expf(-(density_distance * density_distance));
    } else {
        factor = state->fog_end == state->fog_start ?
            (distance < state->fog_end ? 1.0f : 0.0f) :
            (state->fog_end - distance) / (state->fog_end - state->fog_start);
    }
    return factor >= 1.0f ? 1.0f : (factor > 0.0f ? factor : 0.0f);
}

/* The factor applied to the reciprocal clip w of an orthographic draw: its w
 * is 1, and p = 1/4 reads table point 2. */
#define BACKEND_FOG_ORTHO_W_SCALE 0.25f

/* The fog base distance b of a draw with this state (see above): n / 4, or for
 * a linear fog that is 1 up to its start, half the start up to n.  0 under an
 * orthographic projection. */
static float backend_fog_base(const MiniGLRixBackend *backend,
                              const ZZ9KMiniGLPacketSetState *state)
{
    float base = backend->fog_near * 0.25f;

    if (base > 0.0f && state->fog_mode == GL_LINEAR && state->fog_start < state->fog_end) {
        float wide = state->fog_start * 0.5f;

        if (wide > backend->fog_near)
            wide = backend->fog_near;
        if (wide > base)
            base = wide;
    }
    return base;
}

/* The factor from a vertex's reciprocal clip w to the plane. */
static float backend_fog_w_scale(const MiniGLRixBackend *backend, float base)
{
    return backend->fog_ortho ? BACKEND_FOG_ORTHO_W_SCALE : backend->fog_clip_scale * base;
}

/* The table of an op: the distances b * 2^i under a perspective projection, f(|c|) at every point for an orthographic op whose primitives
 * have the fog coordinate c. */
static void backend_fog_lut(const ZZ9KMiniGLPacketSetState *state, float base,
                            float ortho_distance, float lut[BACKEND_FOG_POINTS])
{
    float distance = base;
    /* An op that never got a primitive draws nothing with its table. */
    float ortho = ortho_distance == ortho_distance ? fabsf(ortho_distance) : 0.0f;
    unsigned int point;

    for (point = 0U; point < BACKEND_FOG_POINTS; ++point) {
        lut[point] = backend_fog_factor(state, base > 0.0f ? distance : ortho);
        distance *= 2.0f;
    }
}

/* 1 when the current state can be fogged on RasterIX.  A projection other
 * than the perspective or orthographic forms of set_projection, a fog mode GL
 * does not have, a second pass that is not a batched lightmap (its terms
 * would be fogged separately; see backend_emit_state for the lightmap) and a
 * perspective fog that is still visible past the reach of the plane all stay
 * on the CPU.  An orthographic draw is judged per
 * primitive as well (backend_fog_distance). */
static int backend_two_pass_batchable(const ZZ9KMiniGLPacketSetState *state);

static int backend_fog_supported(const MiniGLRixBackend *backend)
{
    const ZZ9KMiniGLPacketSetState *state = &backend->state;
    float reach;

    if ((state->enabled_flags & ZZ9K_MGL_STATE_FOG) == 0U)
        return 1;
    if ((state->fog_mode != GL_LINEAR && state->fog_mode != GL_EXP &&
         state->fog_mode != GL_EXP2) ||
        ((state->enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) != 0U &&
         !backend_two_pass_batchable(state)) ||
        (state->gl13_flags & ZZ9K_MGL_GL13_SECONDARY) != 0U)
        return 0;
    /* An orthographic draw can need a table for each primitive, and a batched
     * pass has one. */
    if (backend->fog_ortho)
        return (state->enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) == 0U;
    if (!(backend->fog_near > 0.0f) || !(backend->fog_clip_scale > 0.0f))
        return 0;
    reach = backend_fog_base(backend, state) * BACKEND_FOG_REACH;
    if (backend->fog_far > 0.0f && backend->fog_far <= reach)
        return 1;
    /* The fog factor is monotone in the distance in every mode, but not
     * always falling (linear fog with start above end, a negative density), so
     * the largest factor past the reach is at one end of it: the reach or the
     * far plane, with FLT_MAX standing for an unbounded one. */
    return backend_fog_factor(state, reach) <= BACKEND_FOG_TAIL &&
           backend_fog_factor(state, backend->fog_far > 0.0f ? backend->fog_far : FLT_MAX) <=
               BACKEND_FOG_TAIL;
}

/* The previous op when its fog registers are the ones the stream holds at
 * `index`: a single-pass draw with fog on, in this command buffer.  Every op
 * that writes state writes the fog registers when it needs them, so the
 * registers after such an op are its own. */
static const MiniGLRixRecordedOp *backend_fog_previous(const MiniGLRixBackend *backend,
                                                       size_t index)
{
    const MiniGLRixRecordedOp *previous;

    if (index == 0U)
        return NULL;
    previous = &backend->ops[index - 1U];
    return previous->type == MINIGL_RIX_OP_DRAW && !previous->two_pass &&
           (previous->state.enabled_flags & ZZ9K_MGL_STATE_FOG) != 0U ? previous : NULL;
}

/* An orthographic op whose fog coordinate is not known yet (NaN) matches no
 * table. */
static int backend_fog_lut_same(const MiniGLRixRecordedOp *previous,
                                const ZZ9KMiniGLPacketSetState *state, float base,
                                float ortho_distance)
{
    if (previous == NULL || previous->fog_base != base ||
        previous->state.fog_mode != state->fog_mode ||
        (base == 0.0f && !(previous->fog_distance == ortho_distance)))
        return 0;
    if (state->fog_mode == GL_EXP || state->fog_mode == GL_EXP2)
        return previous->state.fog_density == state->fog_density;
    return previous->state.fog_start == state->fog_start &&
           previous->state.fog_end == state->fog_end;
}

/* Command words of the fog registers of the op at `index`: the colour and the
 * table, each left out when the op before it wrote the same. */
static size_t backend_fog_words(const MiniGLRixBackend *backend, size_t index,
                                const ZZ9KMiniGLPacketSetState *state, float base,
                                float ortho_distance)
{
    const MiniGLRixRecordedOp *previous;

    if ((state->enabled_flags & ZZ9K_MGL_STATE_FOG) == 0U)
        return 0U;
    previous = backend_fog_previous(backend, index);
    return (previous != NULL && previous->state.fog_color == state->fog_color ?
                0U : BACKEND_FOG_COLOR_WORDS) +
           (backend_fog_lut_same(previous, state, base, ortho_distance) ?
                0U : BACKEND_FOG_LUT_WORDS);
}

/* The render configuration writes and the table stream wait for the fragments
 * in flight, so a triangle sees the colour and table of the state before it
 * and the one before it is unaffected. */
static int backend_emit_fog(RixCmdWriter *writer, const MiniGLRixBackend *backend,
                            const MiniGLRixRecordedOp *op,
                            const ZZ9KMiniGLPacketSetState *state, int last_pass)
{
    const MiniGLRixRecordedOp *previous;
    float lut[BACKEND_FOG_POINTS];

    if ((state->enabled_flags & ZZ9K_MGL_STATE_FOG) == 0U || op->type != MINIGL_RIX_OP_DRAW)
        return 1;
    if (op->fogged) {
        /* Black for the first pass and the fog colour for the last. */
        if (!rix_cmd_fog_color(writer, state->fog_color))
            return 0;
        if (last_pass)
            return 1;
        backend_fog_lut(state, op->fog_base, op->fog_distance, lut);
        return rix_cmd_fog_lut(writer, lut);
    }
    previous = backend_fog_previous(backend, (size_t)(op - backend->ops));
    if ((previous == NULL || previous->state.fog_color != state->fog_color) &&
        !rix_cmd_fog_color(writer, state->fog_color))
        return 0;
    if (backend_fog_lut_same(previous, state, op->fog_base, op->fog_distance))
        return 1;
    backend_fog_lut(state, op->fog_base, op->fog_distance, lut);
    return rix_cmd_fog_lut(writer, lut);
}

static int backend_maps_state(const ZZ9KMiniGLPacketSetState *state,
                              RixFragmentState *fragment,
                              RixTexEnvState *environment,
                              uint32_t *features)
{
    uint32_t enabled;
    uint16_t environment_mode;

    /* RasterIX always stores depth as Z16.  MiniGL's 24/32-bit requests
     * are accepted with that documented precision on this backend. */
    if (state == NULL || fragment == NULL || environment == NULL || features == NULL ||
        !backend_gl13_flags_ok(state) ||
        (state->depth_bits != 16U && state->depth_bits != 24U &&
         state->depth_bits != 32U) ||
        (state->enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) != 0U ||
        (state->polygon_mode != 0U && state->polygon_mode != GL_FILL)) {
        return 0;
    }

    memset(fragment, 0, sizeof(*fragment));
    enabled = state->enabled_flags;
    if (!map_compare(state->depth_func, &fragment->depth_func) ||
        ((enabled & ZZ9K_MGL_STATE_ALPHA_TEST) != 0U &&
         !map_compare(state->alpha_func, &fragment->alpha_func)) ||
        !map_blend(state->blend_src, &fragment->src_factor) ||
        !map_blend(state->blend_dst, &fragment->dst_factor)) {
        return 0;
    }
    if ((enabled & ZZ9K_MGL_STATE_ALPHA_TEST) == 0U)
        fragment->alpha_func = RIX_FUNC_ALWAYS;
    fragment->alpha_ref = (uint8_t)state->alpha_ref;
    fragment->depth_mask = (enabled & ZZ9K_MGL_STATE_DEPTH_WRITE) != 0U;
    fragment->color_mask_r = (state->color_mask & 1U) != 0U;
    fragment->color_mask_g = (state->color_mask & 2U) != 0U;
    fragment->color_mask_b = (state->color_mask & 4U) != 0U;
    fragment->color_mask_a = (state->color_mask & 8U) != 0U;
    *features = RIX_FEATURE_TMU0;
    if (enabled & ZZ9K_MGL_STATE_DEPTH_TEST) *features |= RIX_FEATURE_DEPTH;
    if (enabled & ZZ9K_MGL_STATE_ALPHA_TEST) *features |= RIX_FEATURE_ALPHA;
    if (enabled & ZZ9K_MGL_STATE_BLEND) {
        uint32_t equation;

        /* The equation means nothing without blending, so a draw that left
         * GL_MAX set with blending off is an ordinary draw. */
        if (!map_blend_equation(state->blend_equation, &equation))
            return 0;
        *features |= RIX_FEATURE_BLEND | equation;
    }
    if (enabled & ZZ9K_MGL_STATE_STENCIL_TEST) *features |= RIX_FEATURE_STENCIL;
    if (enabled & ZZ9K_MGL_STATE_FOG) *features |= RIX_FEATURE_FOG;
    /* Scissoring is applied in software by rix_setup_triangle's bounding box
     * clip; the RTL scissor compares band-local descriptor rows and stays
     * disabled. */

    environment_mode = state->tex_env_mode[0];
    memset(environment, 0, sizeof(*environment));
    if ((enabled & ZZ9K_MGL_STATE_TEXTURE_2D_0) == 0U) {
        environment->combine_rgb = RIX_TEX_REPLACE;
        environment->combine_alpha = RIX_TEX_REPLACE;
        environment->src_rgb[0] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->src_alpha[0] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->operand_rgb[0] = RIX_TEXOP_SRC_COLOR;
        environment->operand_alpha[0] = RIX_TEXAOP_SRC_ALPHA;
    } else if (environment_mode == GL_REPLACE) {
        environment->combine_rgb = RIX_TEX_REPLACE;
        environment->combine_alpha = RIX_TEX_REPLACE;
        environment->src_rgb[0] = RIX_TEXSRC_TEXTURE;
        environment->src_alpha[0] = RIX_TEXSRC_TEXTURE;
        environment->operand_rgb[0] = RIX_TEXOP_SRC_COLOR;
        environment->operand_alpha[0] = RIX_TEXAOP_SRC_ALPHA;
    } else if (environment_mode == GL_MODULATE) {
        environment->combine_rgb = RIX_TEX_MODULATE;
        environment->combine_alpha = RIX_TEX_MODULATE;
        environment->src_rgb[0] = RIX_TEXSRC_TEXTURE;
        environment->src_alpha[0] = RIX_TEXSRC_TEXTURE;
        environment->src_rgb[1] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->src_alpha[1] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->operand_rgb[0] = RIX_TEXOP_SRC_COLOR;
        environment->operand_alpha[0] = RIX_TEXAOP_SRC_ALPHA;
        environment->operand_rgb[1] = RIX_TEXOP_SRC_COLOR;
        environment->operand_alpha[1] = RIX_TEXAOP_SRC_ALPHA;
    } else if (environment_mode == GL_ADD) {
        environment->combine_rgb = RIX_TEX_ADD;
        environment->combine_alpha = RIX_TEX_MODULATE;
        environment->src_rgb[0] = RIX_TEXSRC_TEXTURE;
        environment->src_alpha[0] = RIX_TEXSRC_TEXTURE;
        environment->src_rgb[1] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->src_alpha[1] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->operand_rgb[0] = RIX_TEXOP_SRC_COLOR;
        environment->operand_alpha[0] = RIX_TEXAOP_SRC_ALPHA;
        environment->operand_rgb[1] = RIX_TEXOP_SRC_COLOR;
        environment->operand_alpha[1] = RIX_TEXAOP_SRC_ALPHA;
    } else if (environment_mode == GL_DECAL) {
        environment->combine_rgb = RIX_TEX_INTERPOLATE;
        environment->combine_alpha = RIX_TEX_REPLACE;
        environment->src_rgb[0] = RIX_TEXSRC_TEXTURE;
        environment->operand_rgb[0] = RIX_TEXOP_SRC_COLOR;
        environment->src_rgb[1] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->operand_rgb[1] = RIX_TEXOP_SRC_COLOR;
        environment->src_rgb[2] = RIX_TEXSRC_TEXTURE;
        environment->operand_rgb[2] = RIX_TEXOP_SRC_ALPHA;
        environment->src_alpha[0] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->operand_alpha[0] = RIX_TEXAOP_SRC_ALPHA;
    } else if (environment_mode == GL_BLEND) {
        environment->combine_rgb = RIX_TEX_INTERPOLATE;
        environment->combine_alpha = RIX_TEX_MODULATE;
        environment->src_rgb[0] = RIX_TEXSRC_CONSTANT;
        environment->operand_rgb[0] = RIX_TEXOP_SRC_COLOR;
        environment->src_rgb[1] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->operand_rgb[1] = RIX_TEXOP_SRC_COLOR;
        environment->src_rgb[2] = RIX_TEXSRC_TEXTURE;
        environment->operand_rgb[2] = RIX_TEXOP_SRC_COLOR;
        environment->src_alpha[0] = RIX_TEXSRC_TEXTURE;
        environment->operand_alpha[0] = RIX_TEXAOP_SRC_ALPHA;
        environment->src_alpha[1] = RIX_TEXSRC_PRIMARY_COLOR;
        environment->operand_alpha[1] = RIX_TEXAOP_SRC_ALPHA;
    } else if (environment_mode == MW_GL_COMBINE &&
               (state->rix_combine_word & RIX_COMBINE_VALID) != 0U) {
        /* Replay writes the compiled word in place of the classic state. */
        return 1;
    } else {
        return 0;
    }
    return 1;
}

static MiniGLRixTexture *backend_texture(MiniGLRixBackend *backend, uint32_t id)
{
    uint16_t *hint = &backend->texture_hint[id % MINIGL_RIX_TEXTURE_HINTS];
    MiniGLRixTexture *cached = &backend->textures[*hint];
    size_t index;

    /* The table is 1024 slots and this runs on every draw and every bind,
     * so a miss walks the live slots to the texture.  The hint is where this
     * id was last found.  A hit still checks the slot, so a delete, reupload
     * or eviction that moved or reused it cannot return a stale texture, and
     * a hint another id shares or one never set (slot 0) just misses.  The
     * hints belong to the backend and start zeroed with it. */
    if (cached->valid == 1U && !cached->deleted && cached->id == id)
        return cached;
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (backend->textures[index].valid == 1U && !backend->textures[index].deleted &&
            backend->textures[index].id == id) {
            *hint = (uint16_t)index;
            return &backend->textures[index];
        }
    return NULL;
}

static __attribute__((noinline)) MiniGLRixTexture *
backend_texture_face(MiniGLRixBackend *backend, uint32_t id, uint8_t face)
{
    uint32_t key = id * 6U + face;
    uint16_t *hint = &backend->texture_hint[key % MINIGL_RIX_TEXTURE_HINTS];
    MiniGLRixTexture *cached = &backend->textures[*hint];
    size_t index;

    if (face > 5U)
        return NULL;
    if (cached->valid == 2U + face && !cached->deleted && cached->id == id)
        return cached;
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (backend->textures[index].valid == 2U + face &&
            !backend->textures[index].deleted &&
            backend->textures[index].id == id) {
            *hint = (uint16_t)index;
            return &backend->textures[index];
        }
    return NULL;
}

/* All six faces resident at one square size, with level 0 defined. */
static int backend_cube_faces_ready(const MiniGLRixBackend *backend, uint32_t id)
{
    const MiniGLRixTexture *first = backend_texture_face((MiniGLRixBackend *)backend, id, 0U);
    uint8_t face;

    if (first == NULL || (first->levels & 1U) == 0U || first->width != first->height)
        return 0;
    for (face = 1U; face < 6U; ++face) {
        const MiniGLRixTexture *other =
            backend_texture_face((MiniGLRixBackend *)backend, id, face);

        if (other == NULL || (other->levels & 1U) == 0U ||
            other->width != first->width || other->height != first->height ||
            other->format != first->format)
            return 0;
    }
    return 1;
}
/* The classic environments read the class of the texture (GL 1.x table
 * 3.22), as the CPU's texture_env does.  GL_REPLACE with an RGB or LUMINANCE
 * texture takes the fragment's alpha, not the texture's: RGB565 and LA88 store
 * alpha 1 for those classes, so the hardware REPLACE would read 1.  The other
 * modes need nothing for them: a texel alpha of 1 is what MODULATE, ADD and
 * BLEND multiply by and what DECAL blends with, as on the CPU. */
static int backend_replace_keeps_alpha(uint32_t mode, const MiniGLRixTexture *texture)
{
    return mode == GL_REPLACE && texture != NULL &&
           (texture->gl13_class == ZZ9K_MGL_TEXCLASS_RGB ||
            texture->gl13_class == ZZ9K_MGL_TEXCLASS_LUMINANCE);
}

/* An ALPHA texture is stored (1, 1, 1, A).  MODULATE by that white keeps the
 * fragment's colour; REPLACE, BLEND and ADD take it from the primary colour
 * and keep the alpha function of the mode.  DECAL is undefined for ALPHA and
 * samples the stored texel, as on the CPU. */
static int backend_alpha_keeps_colour(uint32_t mode, const MiniGLRixTexture *texture)
{
    return texture != NULL && texture->gl13_class == ZZ9K_MGL_TEXCLASS_ALPHA &&
           (mode == GL_REPLACE || mode == GL_BLEND || mode == GL_ADD);
}

/* Whether the first pass's environment is not the one backend_maps_state
 * builds for the mode alone. */
static int backend_env_follows_class(uint32_t mode, const MiniGLRixTexture *texture)
{
    return backend_replace_keeps_alpha(mode, texture) ||
           backend_alpha_keeps_colour(mode, texture);
}

static const MiniGLRixTexture *backend_recorded_texture(const MiniGLRixBackend *backend,
                                                         const MiniGLRixRecordedOp *op,
                                                         unsigned int unit)
{
    const MiniGLRixTexture *texture;
    uint16_t slot = unit == 0U ? op->texture_slot : op->texture1_slot;
    uint32_t incarnation = unit == 0U ? op->texture_incarnation :
                                         op->texture1_incarnation;

    if (slot >= MINIGL_RIX_MAX_TEXTURES)
        return NULL;
    texture = &backend->textures[slot];
    return texture->valid && texture->incarnation == incarnation ? texture : NULL;
}

static int mip_filter(uint16_t filter)
{
    return filter >= GL_NEAREST_MIPMAP_NEAREST &&
           filter <= GL_LINEAR_MIPMAP_LINEAR;
}

static int backend_wrap_capable(const MiniGLRixBackend *backend)
{
    return (backend->driver.texture_cap & RIX_DRV_TEXTURE_CAP_WRAP) != 0U;
}

int minigl_rix_backend_wrap_capable(const MiniGLRixBackend *backend)
{
    return backend != NULL && backend_wrap_capable(backend);
}

static int backend_lod_capable(const MiniGLRixBackend *backend)
{
    return (backend->driver.texture_cap & RIX_DRV_TEXTURE_CAP_LOD) != 0U;
}

int minigl_rix_backend_lod_capable(const MiniGLRixBackend *backend)
{
    return backend != NULL && backend_lod_capable(backend);
}

static int backend_combine_capable(const MiniGLRixBackend *backend)
{
    return (backend->driver.texture_cap & RIX_DRV_TEXTURE_CAP_COMBINE) != 0U;
}

static int backend_texel_la_capable(const MiniGLRixBackend *backend)
{
    return (backend->driver.texture_cap & RIX_DRV_TEXTURE_CAP_TEXEL_LA) != 0U;
}

/* Blending with an equation other than GL_FUNC_ADD needs the image's
 * equation field; without blending the equation does not matter. */
static int backend_blend_equation_ok(const MiniGLRixBackend *backend,
                                     const ZZ9KMiniGLPacketSetState *state)
{
    uint32_t equation;

    if ((state->enabled_flags & ZZ9K_MGL_STATE_BLEND) == 0U)
        return 1;
    if (!map_blend_equation(state->blend_equation, &equation))
        return 0;
    return equation == 0U ||
           (backend->driver.texture_cap & RIX_DRV_TEXTURE_CAP_BLEND_EQUATION) != 0U;
}

/* A colour mask that keeps some of red, green and blue and writes others
 * needs the image's COLOR_MASK: an older image masks whole bytes of the
 * RGB565 pixel, and red, green and blue share those bytes (with green
 * masked, red was not written either). All of them or none is exact on any
 * image; alpha is not stored. */
static int backend_color_mask_ok(const MiniGLRixBackend *backend, uint32_t color_mask)
{
    return (color_mask & 7U) == 0U || (color_mask & 7U) == 7U ||
           (backend->driver.texture_cap & RIX_DRV_TEXTURE_CAP_COLOR_MASK) != 0U;
}

static int texture_la_class(uint8_t klass)
{
    return klass == ZZ9K_MGL_TEXCLASS_LUMINANCE ||
           klass == ZZ9K_MGL_TEXCLASS_LUM_ALPHA ||
           klass == ZZ9K_MGL_TEXCLASS_INTENSITY;
}

/* The class alpha LA88 stores. Luminance reads 1, intensity reads L, and
 * luminance-alpha reads the source alpha. Red is the luminance. */
static uint32_t la88_stored_pixel(uint32_t rgba, uint8_t klass)
{
    if (klass == ZZ9K_MGL_TEXCLASS_LUMINANCE)
        return (rgba & 0xffffff00U) | 0xffU;
    if (klass == ZZ9K_MGL_TEXCLASS_INTENSITY)
        return (rgba & 0xffffff00U) | (rgba >> 24);
    return rgba;
}

/* Trilinear sampling is bit 30 of the LOD register, so the image needs the
 * LOD capability too. */
static int backend_trilinear_capable(const MiniGLRixBackend *backend)
{
    return (backend->driver.texture_cap & RIX_DRV_TEXTURE_CAP_TRILINEAR) != 0U &&
           backend_lod_capable(backend);
}

static int wrap_extended(uint16_t wrap)
{
    return wrap == GL_MIRRORED_REPEAT || wrap == GL_CLAMP_TO_BORDER;
}

static int wrap_supported(const MiniGLRixBackend *backend, uint16_t wrap)
{
    return wrap == GL_REPEAT || wrap == GL_CLAMP || wrap == GL_CLAMP_TO_EDGE ||
           (wrap_extended(wrap) && backend_wrap_capable(backend));
}

/* Whether the stored image of a level has another size than the application
 * defined (a size above 256 or not a power of two).  A level the texture
 * cannot hold counts as resampled. */
static int texture_level_resampled(const MiniGLRixTexture *texture, uint8_t level)
{
    return level >= MINIGL_RIX_MAX_LEVELS ||
           (texture->levels_resampled & (uint16_t)(1U << level)) != 0U;
}

/* Wrap modes the TMU has: repeat, and clamp (GL_CLAMP and GL_CLAMP_TO_EDGE
 * both sample the edge texel).  Mirrored repeat and clamp to border exist only
 * when the image reports the WRAP capability, and only on a base image that
 * was stored at its own size (a resampled one keeps them on the CPU).  The
 * LOD controls (base level, max level, min and max LOD) exist only when it
 * reports the LOD capability.  Anisotropy is never available.  A cube map is
 * not sampled as one texture: each face is a 2D entry with clamp-to-edge. */
static int texture_sampler_supported(const MiniGLRixBackend *backend,
                                     const MiniGLRixTexture *texture)
{
    return !texture->gl13_sampler &&
           (!texture->lod.controlled || backend_lod_capable(backend)) &&
           wrap_supported(backend, texture->wrap_s) &&
           wrap_supported(backend, texture->wrap_t) &&
           (!(wrap_extended(texture->wrap_s) || wrap_extended(texture->wrap_t)) ||
            !texture_level_resampled(texture, texture->lod.base_level));
}

/* A tap outside the image on a border axis reads the raw texel 0. RGB565
 * unpacks that to (0, 0, 0, 1). RGBA4444, RGBA5551 and LA88 unpack it to
 * (0, 0, 0, 0): LA88 keeps alpha in the low byte, so a zero texel is
 * transparent black even for a luminance class. The CPU samples
 * (0, 0, 0, 0). Classic environments consume that sample as stored
 * (ext_classic), so the two agree when the storage has alpha. Opaque
 * storage differs in alpha only, which changes the colour just where alpha
 * is observed (blend or alpha test) and in GL_DECAL, whose colour mixes by
 * texture alpha. GL_REPLACE of an RGB texture takes the fragment's alpha on
 * both sides (the CPU keeps it, and backend_emit_state takes it from the
 * primary colour), so it is exact. GL_COMBINE applies the class
 * (ext_apply_class): RGB and LUMINANCE read alpha 1, the other classes 0, and
 * that must equal what the storage gives. LA88 luminance therefore does not
 * match a border tap under GL_COMBINE (CPU alpha 1, texel 0 alpha 0).
 * Luminance-alpha and intensity on LA88 do: both sides read alpha 0. */
static int texture_border_exact(const MiniGLRixTexture *texture, uint16_t environment,
                                uint32_t enabled_flags)
{
    int rix_opaque;

    if (texture->wrap_s != GL_CLAMP_TO_BORDER && texture->wrap_t != GL_CLAMP_TO_BORDER)
        return 1;
    rix_opaque = texture->format == RIX_TEXTURE_RGB565;
    if (environment == MW_GL_COMBINE)
        return rix_opaque == (texture->gl13_class == ZZ9K_MGL_TEXCLASS_RGB ||
                              texture->gl13_class == ZZ9K_MGL_TEXCLASS_LUMINANCE);
    /* The alpha of an RGB or LUMINANCE texture under GL_REPLACE is the
     * fragment's on both sides (backend_replace_keeps_alpha), so the opaque
     * border texel shows nowhere. */
    if (backend_replace_keeps_alpha(environment, texture))
        return 1;
    if (!rix_opaque)
        return 1;
    if (environment == GL_DECAL)
        return 0;
    return (enabled_flags & (ZZ9K_MGL_STATE_BLEND | ZZ9K_MGL_STATE_ALPHA_TEST)) == 0U;
}

static int texture_filter_supported(const MiniGLRixBackend *backend,
                                    const MiniGLRixTexture *texture)
{
    if (!texture_sampler_supported(backend, texture))
        return 0;
    if (!mip_filter(texture->min_filter))
        return texture->min_filter == texture->mag_filter;
    if ((texture->min_filter == GL_NEAREST_MIPMAP_NEAREST &&
         texture->mag_filter == GL_NEAREST) ||
        (texture->min_filter == GL_LINEAR_MIPMAP_NEAREST &&
         texture->mag_filter == GL_LINEAR))
        return 1;
    /* The TMU's filter bit applies to every level and to magnification, so
     * the two trilinear filters it can draw are the ones whose magnification
     * filter is the level filter. */
    return backend_trilinear_capable(backend) &&
           ((texture->min_filter == GL_NEAREST_MIPMAP_LINEAR &&
             texture->mag_filter == GL_NEAREST) ||
            (texture->min_filter == GL_LINEAR_MIPMAP_LINEAR &&
             texture->mag_filter == GL_LINEAR));
}

static uint8_t texture_level_loss(const MiniGLRixTexture *texture, uint8_t level)
{
    return level < MINIGL_RIX_MAX_LEVELS ? texture->level_input_loss[level] : 0xffU;
}

/* The texture components a combine draw's pixels depend on, as
 * RIX_COMBINE_RGB, _ALPHA and _AMPLIFY bits.  The alpha function's own reads
 * count only when a blend or the alpha test reads the fragment alpha. */
static uint32_t backend_combine_inputs(const ZZ9KMiniGLPacketSetState *state)
{
    uint32_t inputs = state->rix_combine_inputs;

    if ((state->enabled_flags & (ZZ9K_MGL_STATE_BLEND | ZZ9K_MGL_STATE_ALPHA_TEST)) != 0U) {
        if ((inputs & RIX_COMBINE_ALPHA_OUT) != 0U)
            inputs |= RIX_COMBINE_ALPHA;
        if ((inputs & RIX_COMBINE_AMPLIFY_ALPHA_OUT) != 0U)
            inputs |= RIX_COMBINE_AMPLIFY;
    }
    return inputs & ~(RIX_COMBINE_EXTENDED | RIX_COMBINE_ALPHA_OUT |
                      RIX_COMBINE_AMPLIFY_ALPHA_OUT);
}

/* Whether a pixel of the draw can depend on the texture alpha.  Only a
 * mapped GL_COMBINE on unit 0, the one enabled texture then, says which
 * components it reads; every other environment counts as reading it. */
static int backend_texture_alpha_read(const ZZ9KMiniGLPacketSetState *state)
{
    return (state->gl13_flags & ZZ9K_MGL_GL13_COMBINE) == 0U ||
           (state->rix_combine_word & RIX_COMBINE_VALID) == 0U ||
           (backend_combine_inputs(state) & RIX_COMBINE_ALPHA) != 0U;
}

/* A framebuffer level already has the attachment's format. Keep any draw
 * that would lose more information at the texture sampler on the CPU. */
static int framebuffer_texture_loss(const ZZ9KMiniGLPacketSetState *state,
                                    const MiniGLRixTexture *tex, unsigned unit)
{
    unsigned level, last;
    uint32_t inputs;

    if (!tex->framebuffer_levels)
        return 0;
    if (unit == 0U && (state->gl13_flags & ZZ9K_MGL_GL13_COMBINE) != 0U)
        inputs = backend_combine_inputs(state) & (RIX_COMBINE_RGB | RIX_COMBINE_ALPHA);
    else {
        inputs = RIX_COMBINE_RGB;
        if ((state->enabled_flags & (ZZ9K_MGL_STATE_BLEND | ZZ9K_MGL_STATE_ALPHA_TEST)) != 0U ||
            state->tex_env_mode[unit] == GL_DECAL)
            inputs |= RIX_COMBINE_ALPHA;
    }
    if (!inputs)
        return 0;
    level = tex->lod.base_level;
    last = mip_filter(tex->min_filter) && tex->lod.complete ? tex->lod.last_level : level;
    for (; level <= last && level < MINIGL_RIX_TILED_LEVELS; ++level) {
        uint32_t bit = 1U << level;

        if ((tex->framebuffer_levels & bit) != 0U &&
            ((tex->levels_resampled & bit) != 0U ||
             (tex->level_input_loss[level] & inputs) != 0U))
            return 1;
    }
    return 0;
}

/* RGB565 holds no alpha.  A texture is stored in it only because the base
 * image was opaque (or its class has no alpha to read); an update, or a level
 * of the application's chain, that carries alpha leaves RIX_COMBINE_ALPHA in
 * its level's loss, and the sample reads 1 where the CPU reads that alpha.
 * Whether the alpha is observed (blend, alpha test, GL_DECAL, a texture
 * environment that outputs it) depends on the draw, so a level in the range a
 * draw can sample that lost alpha keeps the draw on the CPU, unless the draw
 * is a combine that reads no texture alpha (backend_texture_alpha_read).
 * Classes with no alpha to read never record the loss. */
static int texture_alpha_lost(const MiniGLRixBackend *backend, const MiniGLRixTexture *texture,
                              unsigned low, unsigned high)
{
    unsigned level;

    if (!backend_texture_alpha_read(&backend->state))
        return 0;
    if (texture->format != RIX_TEXTURE_RGB565 || texture->gl13_class == ZZ9K_MGL_TEXCLASS_RGB ||
        texture->gl13_class == ZZ9K_MGL_TEXCLASS_LUMINANCE)
        return 0;
    for (level = low; level <= high && level < MINIGL_RIX_MAX_LEVELS; ++level)
        if ((texture_level_loss(texture, (uint8_t)level) & RIX_COMBINE_ALPHA) != 0U)
            return 1;
    return 0;
}

/* The level offset the CPU renderer samples for a LOD clamp: floor(lod + 0.5)
 * limited to 0..span.  Rounding is monotonic, so clamping the rounded level
 * to the rounded clamps equals rounding the clamped LOD. */
static uint8_t lod_clamp_offset(float lod, uint8_t span)
{
    unsigned level;

    if (!(lod > 0.0f))
        return 0U;
    if (lod >= (float)span + 0.5f)
        return span;
    level = (unsigned)(lod + 0.5f);
    return level > span ? span : (uint8_t)level;
}

/* The level offset of a LOD clamp that is a whole number, limited to 0..span:
 * trilinear sampling keeps the clamped LOD, so a clamp between two levels
 * would need a fraction the register's integer level clamps cannot hold.
 * Returns 0 for such a clamp, otherwise 1 with the offset in `offset`. */
static int lod_clamp_whole_offset(float lod, uint8_t span, uint8_t *offset)
{
    if (lod != floorf(lod))
        return 0;
    if (!(lod > 0.0f))
        *offset = 0U;
    else if (lod >= (float)span)
        *offset = span;
    else
        *offset = (uint8_t)lod;
    return 1;
}

/* 2^bias as 2^exponent * mantissa / 128 with the mantissa in 128..255. */
static void lod_bias_fields(float bias, RixTextureLodState *lod)
{
    float whole = floorf(bias);
    int exponent = (int)whole;
    unsigned mantissa = (unsigned)(exp2f(bias - whole) * 128.0f + 0.5f);

    if (mantissa >= 256U) {
        ++exponent;
        mantissa = 128U;
    }
    lod->exponent = (int8_t)exponent;
    lod->mantissa = (uint8_t)mantissa;
}

/* The TMU0 LOD register a draw of `texture` needs with its unit's `bias`, and
 * in `needed` the levels that must be resident for it.  Returns 0 when
 * RasterIX cannot draw it exactly.  A texture with default controls and no
 * bias leaves the register disabled and, when mipmapped, needs every level
 * of its stored chain, as it always did.
 * Otherwise the register carries absolute levels: without mipmapping the
 * level is the base level, with it the base level up to the last level of the
 * CPU renderer's chain, narrowed by the min and max LOD where the CPU applies
 * them (min LOD not above max LOD) and shifted by the bias.  Levels from the
 * base level up must be resident, and level 0 still defines the stored
 * texture, so it must be too.  Where the base level is not 0 its stored image
 * must be the one the application defined, or the texel step the TMU measures
 * in level 0 texels would not match the CPU renderer's.
 * A trilinear min filter always takes the second form, with the register's
 * trilinear bit set, so the chain must be complete.  The level clamps keep
 * their LOD there instead of rounding it, so a min or max LOD that is not a
 * whole number stays on the CPU. */
static int texture_lod_plan(const MiniGLRixBackend *backend, const MiniGLRixTexture *texture,
                            float bias, RixTextureLodState *lod, uint16_t *needed)
{
    const MiniGLRixTextureLod *control = &texture->lod;
    int mip = mip_filter(texture->min_filter);
    unsigned first = control->base_level;
    unsigned last = first;
    unsigned low, high;
    int trilinear = mip && (texture->min_filter == GL_NEAREST_MIPMAP_LINEAR ||
                            texture->min_filter == GL_LINEAR_MIPMAP_LINEAR);

    memset(lod, 0, sizeof(*lod));
    *needed = 0U;
    if (trilinear && !backend_trilinear_capable(backend))
        return 0;
    if (!mip) {
        bias = 0.0f;
        if (first == 0U)
            return !texture_alpha_lost(backend, texture, 0U, 0U);
    } else if (!trilinear && !control->controlled && bias == 0.0f) {
        /* The CPU renderer samples only the base image of an incomplete
         * chain.  A mirrored or border wrap is new to this path, so it
         * stays on the CPU then; the repeat and clamp draws keep their
         * routing. */
        if ((wrap_extended(texture->wrap_s) || wrap_extended(texture->wrap_t)) &&
            !control->complete)
            return 0;
        *needed = texture->required_levels;
        return (texture->levels & *needed) == *needed &&
               !texture_alpha_lost(backend, texture, 0U, MINIGL_RIX_MAX_LEVELS - 1U);
    }
    if (!backend_lod_capable(backend))
        return 0;
    if (mip) {
        if (!control->complete)
            return 0;
        last = control->last_level;
    }
    if (last < first || last >= MINIGL_RIX_MAX_LEVELS)
        return 0;
    *needed = (uint16_t)((((1U << (last + 1U)) - 1U) & ~((1U << first) - 1U)) | 1U);
    if ((*needed & ~texture->required_levels) != 0U ||
        (texture->levels & *needed) != *needed)
        return 0;
    if (first != 0U && texture_level_resampled(texture, (uint8_t)first))
        return 0;
    low = first;
    high = last;
    if (mip && control->min_lod <= control->max_lod) {
        uint8_t low_offset, high_offset;

        if (trilinear) {
            if (!lod_clamp_whole_offset(control->min_lod, (uint8_t)(last - first), &low_offset) ||
                !lod_clamp_whole_offset(control->max_lod, (uint8_t)(last - first), &high_offset))
                return 0;
        } else {
            low_offset = lod_clamp_offset(control->min_lod, (uint8_t)(last - first));
            high_offset = lod_clamp_offset(control->max_lod, (uint8_t)(last - first));
        }
        low = first + low_offset;
        high = first + high_offset;
    }
    /* The clamps can select any level from low to high, not just the base
     * level. */
    if (texture_alpha_lost(backend, texture, low, high))
        return 0;
    lod->enable = 1U;
    lod->min_level = (uint8_t)low;
    lod->max_level = (uint8_t)high;
    lod->trilinear = (uint8_t)trilinear;
    lod_bias_fields(bias, lod);
    return 1;
}

/* Whether unit 0 of the current state can draw the tiled texture `tex`
 * (MiniGLRixTexture.tiled), and in `draw` what its tiles then sample:
 * ZZ9K_MGL_FALLBACK_NONE, or the reason for the CPU.  The tiles are drawn on
 * unit 0 alone, with no second pass.  Their sampler rules are the 2D
 * texture's (texture_filter_supported, and texture_lod_plan for the levels
 * and LOD clamps the CPU renderer samples), except that a level is never
 * resampled and the levels run to the application's last one, and that a
 * texture without mipmapping samples its base level from a tile whose level
 * 0 is that level, so it needs no LOD register.  A mipmapped texture always
 * needs the register, which limits each tile to the levels it holds.  An axis
 * of more than 256 texels is cut into clamped windows, so it can repeat or
 * clamp but not mirror or clamp to the border.  A tileable texture draws from
 * tiles only without mipmapping (a level of its chain does not halve exactly,
 * while the TMU halves the coordinate) and only with repeat or clamp. */
static uint8_t texture_log2(uint16_t value);

static uint32_t backend_tile_plan(const MiniGLRixBackend *backend, const MiniGLRixTexture *tex,
                                  MiniGLRixTileDraw *draw)
{
    const MiniGLRixTextureLod *control = &tex->lod;
    int mip = mip_filter(tex->min_filter);
    int trilinear = mip && (tex->min_filter == GL_NEAREST_MIPMAP_LINEAR ||
                            tex->min_filter == GL_LINEAR_MIPMAP_LINEAR);
    unsigned first = control->base_level, last = first, low = first, high = first, level;
    uint16_t wanted;

    if ((backend->state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) != 0U)
        return ZZ9K_MGL_FALLBACK_MULTITEXTURE;
    if ((backend->state.gl13_flags & (ZZ9K_MGL_GL13_SECONDARY | ZZ9K_MGL_GL13_CUBE)) != 0U ||
        (tex->width_log2 > 8U && wrap_extended(tex->wrap_s)) ||
        (tex->height_log2 > 8U && wrap_extended(tex->wrap_t)) ||
        (tex->tileable && (wrap_extended(tex->wrap_s) || wrap_extended(tex->wrap_t))))
        return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    if (backend->platform.level_source == NULL || (tex->tileable && mip) ||
        !texture_filter_supported(backend, tex))
        return ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
    if (mip) {
        if (!control->complete || !backend_lod_capable(backend) ||
            (trilinear && !backend_trilinear_capable(backend)))
            return ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
        last = high = control->last_level;
        if (control->min_lod <= control->max_lod) {
            uint8_t low_offset, high_offset;

            if (trilinear) {
                if (!lod_clamp_whole_offset(control->min_lod, (uint8_t)(last - first),
                                            &low_offset) ||
                    !lod_clamp_whole_offset(control->max_lod, (uint8_t)(last - first),
                                            &high_offset))
                    return ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
            } else {
                low_offset = lod_clamp_offset(control->min_lod, (uint8_t)(last - first));
                high_offset = lod_clamp_offset(control->max_lod, (uint8_t)(last - first));
            }
            low = first + low_offset;
            high = first + high_offset;
        }
    }
    if (last < first || last >= MINIGL_RIX_TILED_LEVELS)
        return ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
    /* A tile from a level where an axis is one texel scales its coordinate
     * (backend_tile_axis), which moves where a border begins. */
    if ((tex->wrap_s == GL_CLAMP_TO_BORDER && tex->width_log2 < high) ||
        (tex->wrap_t == GL_CLAMP_TO_BORDER && tex->height_log2 < high))
        return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    wanted = (uint16_t)(((1U << (last + 1U)) - 1U) & ~((1U << first) - 1U));
    if ((tex->levels & wanted) != wanted)
        return ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
    /* RGB565 keeps no alpha (texture_alpha_lost). */
    if (tex->format == RIX_TEXTURE_RGB565 && tex->gl13_class != ZZ9K_MGL_TEXCLASS_RGB &&
        tex->gl13_class != ZZ9K_MGL_TEXCLASS_LUMINANCE &&
        backend_texture_alpha_read(&backend->state))
        for (level = low; level <= high; ++level)
            if ((tex->level_input_loss[level] & RIX_COMBINE_ALPHA) != 0U)
                return ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
    memset(draw, 0, sizeof(*draw));
    draw->id = tex->id;
    draw->min_filter = tex->min_filter;
    draw->mag_filter = tex->mag_filter;
    draw->wrap_s = tex->wrap_s;
    draw->wrap_t = tex->wrap_t;
    draw->width_log2 = tex->width_log2;
    draw->height_log2 = tex->height_log2;
    if (tex->tileable) {
        const uint32_t *rgba;
        uint16_t width, height;

        if (!backend->platform.level_source(backend->platform.context, tex->id,
                                            MINIGL_RIX_FACE_2D, (uint8_t)first, &rgba, &width,
                                            &height) ||
            rgba == NULL || width == 0U || height == 0U ||
            width > (1U << (MINIGL_RIX_TILED_LEVELS - 1U)) ||
            height > (1U << (MINIGL_RIX_TILED_LEVELS - 1U)))
            return ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
        /* The log2 sizes a tile's math takes are those of level 0. */
        draw->texels_s = (width & (width - 1U)) != 0U ? width : 0U;
        draw->texels_t = (height & (height - 1U)) != 0U ? height : 0U;
        draw->width_log2 = (uint8_t)(texture_log2(width) + first);
        draw->height_log2 = (uint8_t)(texture_log2(height) + first);
    }
    draw->format = tex->format;
    draw->gl13_class = tex->gl13_class;
    draw->low = (uint8_t)low;
    draw->high = (uint8_t)high;
    draw->mip = (uint8_t)mip;
    draw->trilinear = (uint8_t)trilinear;
    draw->bias = mip ? backend->state.lod_bias[0] : 0.0f;
    draw->lod.enable = (uint8_t)mip;
    draw->lod.trilinear = (uint8_t)trilinear;
    lod_bias_fields(draw->bias, &draw->lod);
    return ZZ9K_MGL_FALLBACK_NONE;
}

/* A secondary-colour draw normally adds its secondary colour in a second
 * pass with EQUAL. With depth writes, that meets exactly the fragments the
 * first pass wrote only for LEQUAL, GEQUAL, EQUAL and ALWAYS: a fragment that
 * passes leaves the stored depth equal to its own, and one that fails leaves
 * it different. LESS, GREATER and NOTEQUAL can fail a fragment whose depth
 * already equals the stored one, which EQUAL would then pass, and NEVER
 * writes nothing. Those draw the secondary colour first instead, without
 * depth writes, and add the draw over it. That order also covers the other
 * functions, but it rounds the secondary colour to RGB565 first, which in
 * the xsim replay of secondary_light left the frame further from the CPU's
 * (a downward bias and some two-step errors), so it is kept to these. */
static int backend_secondary_first(const ZZ9KMiniGLPacketSetState *state)
{
    if ((state->gl13_flags & ZZ9K_MGL_GL13_SECONDARY) == 0U ||
        (state->enabled_flags & ZZ9K_MGL_STATE_DEPTH_TEST) == 0U ||
        (state->enabled_flags & ZZ9K_MGL_STATE_DEPTH_WRITE) == 0U)
        return 0;
    return state->depth_func != ZZ9K_MGL_WIRE_LEQUAL &&
           state->depth_func != ZZ9K_MGL_WIRE_GEQUAL &&
           state->depth_func != ZZ9K_MGL_WIRE_EQUAL &&
           state->depth_func != ZZ9K_MGL_WIRE_ALWAYS;
}

/* Every per-texture condition that decides whether unit 0 draws a texture
 * exactly.  A 2D texture is judged once; a cube map is six textures that a
 * draw can each reach, so each of its faces is judged with the same state
 * before a draw records anything.  A condition added to one of these helpers
 * therefore holds for faces too. */
static int backend_tileable_draw(const MiniGLRixBackend *backend, const MiniGLRixTexture *texture,
                                 MiniGLRixTileDraw *draw);

static uint32_t backend_texture_sampler_fallback(const MiniGLRixBackend *backend,
                                                 const MiniGLRixTexture *tex)
{
    MiniGLRixTileDraw plan;

    if (backend_tileable_draw(backend, tex, &plan))
        return ZZ9K_MGL_FALLBACK_NONE;
    if (framebuffer_texture_loss(&backend->state, tex, 0U))
        return ZZ9K_MGL_FALLBACK_FRAMEBUFFER_TEXTURE;
    return texture_sampler_supported(backend, tex) &&
           texture_border_exact(tex, backend->state.tex_env_mode[0],
                                backend->state.enabled_flags) ?
           ZZ9K_MGL_FALLBACK_NONE : ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
}

/* The filter of each level of a minification filter. */
static uint16_t backend_level_filter(uint16_t min_filter)
{
    return min_filter == GL_LINEAR || min_filter == GL_LINEAR_MIPMAP_NEAREST ||
           min_filter == GL_LINEAR_MIPMAP_LINEAR ? GL_LINEAR : GL_NEAREST;
}

/* Whether unit 0 of the current state can draw `tex`, whose magnification
 * filter is not the filter its minification takes from a level, as a
 * MiniGLRixFilterSplit, and in `split` what each side samples.  Side 0 is
 * the magnification filter at the base level without the LOD register;
 * side 1 the minification filter with its own magnification filter, under
 * the rules of any other draw (texture_lod_plan).  Both CPU samplers choose
 * between the two per pixel from the squared texel step rho^2 at level 0:
 * the classic one (sample) magnifies when rho^2 <= 1, or 2 where GL puts the
 * crossover at lambda 0.5 (a LINEAR magnification over a NEAREST_MIPMAP
 * minification), but only for a texture whose whole chain is there
 * (TextureLod.chain; otherwise it takes no footprint); the extended one
 * (ext_filter) when 0.5 log2 rho^2 + bias <= that crossover.  The CPU
 * renderer takes the extended sampler for a draw with any GL 1.3 state
 * (ext_build: gl13_flags, which a LOD bias sets too) or a mirrored or border
 * wrap; base or max level, LOD limits and anisotropy would take it as well,
 * but those textures (LOD controlled, gl13_sampler) are not split, nor are a
 * second texture or pass and a cube map. */
static int backend_filter_split_plan(const MiniGLRixBackend *backend, const MiniGLRixTexture *tex,
                                     MiniGLRixFilterSplit *split)
{
    const ZZ9KMiniGLPacketSetState *state = &backend->state;
    uint16_t level = backend_level_filter(tex->min_filter);
    float bias = state->lod_bias[0];
    float crossover = tex->mag_filter == GL_LINEAR &&
                      (tex->min_filter == GL_NEAREST_MIPMAP_NEAREST ||
                       tex->min_filter == GL_NEAREST_MIPMAP_LINEAR) ? 0.5f : 0.0f;
    MiniGLRixTexture side;
    unsigned i;

    if (tex->tiled || tex->valid != 1U || level == tex->mag_filter ||
        (tex->mag_filter != GL_NEAREST && tex->mag_filter != GL_LINEAR) ||
        (state->enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) != 0U ||
        (state->gl13_flags & (ZZ9K_MGL_GL13_SECONDARY | ZZ9K_MGL_GL13_CUBE)) != 0U ||
        tex->lod.controlled || !tex->lod.complete || !tex->lod.chain ||
        texture_level_resampled(tex, 0U) || tex->width == 0U || tex->height == 0U)
        return 0;
    memset(split, 0, sizeof(*split));
    for (i = 0U; i < 2U; ++i) {
        side = *tex;
        if (i == 0U)
            side.min_filter = tex->mag_filter;
        else
            side.mag_filter = level;
        if (!texture_filter_supported(backend, &side) ||
            !texture_lod_plan(backend, &side, bias, &split->lod[i], &split->levels_needed[i]))
            return 0;
        split->min_filter[i] = side.min_filter;
        split->mag_filter[i] = side.mag_filter;
    }
    split->width = (float)tex->width;
    split->height = (float)tex->height;
    /* The backend's gl13_flags lack ZZ9K_MGL_GL13_LOD_BIAS (set_state). */
    split->legacy = state->gl13_flags == 0U && bias == 0.0f && !wrap_extended(tex->wrap_s) &&
                    !wrap_extended(tex->wrap_t);
    split->legacy_limit = crossover == 0.0f ? 1.0f : 2.0f;
    split->ext_limit = exp2f(2.0f * (crossover - bias));
    return isfinite(split->ext_limit);
}

/* Points an op at side `side` of a split-filter draw. */
static void backend_filter_apply(MiniGLRixRecordedOp *op, const MiniGLRixFilterSplit *split,
                                 unsigned side)
{
    op->min_filter = split->min_filter[side];
    op->mag_filter = split->mag_filter[side];
    op->lod[0] = split->lod[side];
    op->levels_needed[0] = split->levels_needed[side];
    op->filter_split = (uint8_t)(1U + side);
}

static uint32_t backend_texture_lod_fallback(const MiniGLRixBackend *backend,
                                             const MiniGLRixTexture *tex)
{
    RixTextureLodState lod;
    uint16_t needed;

    {
        MiniGLRixTileDraw plan;

        if (tex->tiled)
            return backend_tile_plan(backend, tex, &plan);
        if (backend_tileable_draw(backend, tex, &plan))
            return ZZ9K_MGL_FALLBACK_NONE;
    }
    if (texture_filter_supported(backend, tex))
        return texture_lod_plan(backend, tex, backend->state.lod_bias[0], &lod, &needed) ?
               ZZ9K_MGL_FALLBACK_NONE : ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
    {
        MiniGLRixFilterSplit split;

        return backend_filter_split_plan(backend, tex, &split) ?
               ZZ9K_MGL_FALLBACK_NONE : ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
    }
}

/* The hardware chooses mips from the largest coordinate delta in half
 * texels, not the floating-point footprint used by GL_COMBINE. The two
 * filters also share an enable bit, so retain the legacy filter gate. */
static uint32_t backend_texture_combine_fallback(const MiniGLRixBackend *backend,
                                                 const MiniGLRixTexture *tex)
{
    uint32_t inputs = backend_combine_inputs(&backend->state);
    unsigned first;
    uint8_t loss;
    int one_texel;

    if (inputs == 0U)
        return ZZ9K_MGL_FALLBACK_NONE;
    first = tex->lod.base_level;
    loss = texture_level_loss(tex, first);
    one_texel = first < MINIGL_RIX_MAX_LEVELS && ((unsigned)tex->width >> first) <= 1U &&
                ((unsigned)tex->height >> first) <= 1U;
    if (texture_level_resampled(tex, first) || (!one_texel && mip_filter(tex->min_filter)) ||
        (!one_texel && tex->mag_filter == GL_LINEAR && (inputs & RIX_COMBINE_AMPLIFY) != 0U))
        return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    if ((inputs & RIX_COMBINE_RGB) != 0U &&
        (tex->gl13_class == ZZ9K_MGL_TEXCLASS_ALPHA ||
         (loss & RIX_COMBINE_SWIZZLE_RGB) != 0U ||
         ((loss & RIX_COMBINE_RGB) != 0U &&
          (tex->format != RIX_TEXTURE_RGB565 || (inputs & RIX_COMBINE_AMPLIFY) != 0U ||
           (!one_texel && tex->mag_filter == GL_LINEAR)))))
        return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    if ((inputs & RIX_COMBINE_ALPHA) != 0U && tex->gl13_class != ZZ9K_MGL_TEXCLASS_RGB &&
        (tex->gl13_class == ZZ9K_MGL_TEXCLASS_LUMINANCE ?
         (tex->format != RIX_TEXTURE_RGB565 && tex->format != RIX_TEXTURE_LA88) :
         (loss & (RIX_COMBINE_ALPHA | RIX_COMBINE_SWIZZLE_ALPHA)) != 0U))
        return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    return ZZ9K_MGL_FALLBACK_NONE;
}

static uint32_t backend_texture_fallback(const MiniGLRixBackend *backend,
                                         const MiniGLRixTexture *tex, int combine)
{
    uint32_t reason;

    if (tex == NULL || (tex->levels & 1U) == 0U)
        return ZZ9K_MGL_FALLBACK_RESIDENCY_EXHAUSTED;
    {
        MiniGLRixTileDraw plan;

        /* The tiles hold the texture at its own size, so the rules for a
         * reduced one do not apply to them. */
        if (backend_tileable_draw(backend, tex, &plan))
            return ZZ9K_MGL_FALLBACK_NONE;
    }
    reason = backend_texture_sampler_fallback(backend, tex);
    if (reason == ZZ9K_MGL_FALLBACK_NONE && combine)
        reason = backend_texture_combine_fallback(backend, tex);
    if (reason == ZZ9K_MGL_FALLBACK_NONE)
        reason = backend_texture_lod_fallback(backend, tex);
    return reason;
}

static uint32_t backend_gl13_fallback(const MiniGLRixBackend *backend)
{
    const ZZ9KMiniGLPacketSetState *state = &backend->state;
    uint32_t flags = backend_gl13_texture_flags(state);
    uint32_t rest = flags & ~ZZ9K_MGL_GL13_CUBE;
    int cube = (flags & ZZ9K_MGL_GL13_CUBE) != 0U;
    unsigned face;

    /* The two passes of a secondary-colour draw must meet the same fragments
     * and leave their sum. A blend, an alpha test or a stencil test would
     * have to see the colour sum or decide coverage in one pass only, and
     * the lightmap path already uses the second pass. Every depth function
     * runs (backend_secondary_first). Fog and the other GL 1.3 bits are
     * refused by their own checks; polygon offset biases both passes alike. */
    if ((state->gl13_flags & ZZ9K_MGL_GL13_SECONDARY) != 0U &&
        (state->enabled_flags & (ZZ9K_MGL_STATE_BLEND | ZZ9K_MGL_STATE_ALPHA_TEST |
                                 ZZ9K_MGL_STATE_STENCIL_TEST |
                                 ZZ9K_MGL_STATE_TEXTURE_2D_1)) != 0U)
        return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    if (!backend_gl13_flags_ok(state))
        return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    if (cube && !backend_cube_faces_ready(backend, backend->bound_texture))
        return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    if (rest == 0U && !cube)
        return ZZ9K_MGL_FALLBACK_NONE;
    if (rest != 0U &&
        (rest != ZZ9K_MGL_GL13_COMBINE ||
         (state->rix_combine_word & RIX_COMBINE_VALID) == 0U ||
         ((state->rix_combine_inputs & RIX_COMBINE_EXTENDED) != 0U &&
          !backend_combine_capable(backend))))
        return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    for (face = 0U; face < (cube ? 6U : 1U); ++face) {
        uint32_t reason = backend_texture_fallback(
            backend,
            cube ? backend_texture_face((MiniGLRixBackend *)backend, backend->bound_texture,
                                        (uint8_t)face) :
                   backend_texture((MiniGLRixBackend *)backend, backend->bound_texture),
            rest != 0U);

        if (reason != ZZ9K_MGL_FALLBACK_NONE)
            return reason;
    }
    return ZZ9K_MGL_FALLBACK_NONE;
}

/* A native texel needs no swizzle if its stored components already agree.
 * LA88 applies the class swizzle in the unpacker, so there is nothing to
 * scan for. */
static uint8_t texture_swizzle_check(const MiniGLRixTexture *tex)
{
    if (tex->format == RIX_TEXTURE_LA88)
        return 0U;
    switch (tex->gl13_class) {
    case ZZ9K_MGL_TEXCLASS_LUMINANCE:
    case ZZ9K_MGL_TEXCLASS_LUM_ALPHA:
        return RIX_COMBINE_SWIZZLE_RGB;
    case ZZ9K_MGL_TEXCLASS_INTENSITY:
        return RIX_COMBINE_SWIZZLE_RGB | RIX_COMBINE_SWIZZLE_ALPHA;
    default:
        return 0U;
    }
}

/* What an upload of `level` must track.  RGB565 was selected for level 0 only
 * for an RGB or fully opaque definition; a later level of a class that reads
 * its alpha can still hold alpha, which RGB565 would drop. */
static uint8_t texture_level_check(const MiniGLRixTexture *tex, uint8_t level)
{
    uint8_t check;

    if (tex->format == RIX_TEXTURE_LA88)
        return 0U;
    check = tex->format == RIX_TEXTURE_RGB565 ?
            RIX_COMBINE_RGB : RIX_COMBINE_RGB | RIX_COMBINE_ALPHA;

    if (level != 0U && tex->format == RIX_TEXTURE_RGB565 &&
        tex->gl13_class != ZZ9K_MGL_TEXCLASS_RGB &&
        tex->gl13_class != ZZ9K_MGL_TEXCLASS_LUMINANCE)
        check |= RIX_COMBINE_ALPHA;
    return check | texture_swizzle_check(tex);
}

/* Quantization metadata is computed at upload, not at every draw. Repeated
 * or scaled RGB operands can amplify lost source bits beyond one RGB565
 * step. Alpha may affect the alpha test or blend even on an RGB565 target. */
static uint8_t texture_input_loss(const MiniGLRixTexture *tex, const uint32_t *rgba,
                                  size_t count, uint8_t check, uint8_t loss)
{
    size_t i;

    /* LA88 stores 8-bit L and the class alpha, and the unpacker replicates L
     * into RGB. Nothing in the source is lost. */
    if (tex->format == RIX_TEXTURE_LA88)
        return loss & check;

    for (i = 0U; i < count && (loss & check) != check; ++i) {
        uint32_t pixel = rgba[i];

        /* One step a call and one every 16384 texels of a whole level. */
        if ((i & 16383U) == 0U)
            rix_drv_progress();
        MINIGL_RIX_WORK(texels_examined, 1U);

        if (tex->format == RIX_TEXTURE_RGB565) {
            uint32_t low = ((pixel >> 5U) & 0x07000700U) | ((pixel >> 6U) & 0x00030000U);

            if ((pixel & 0x07030700U) != low)
                loss |= RIX_COMBINE_RGB;
            if ((pixel & 0xffU) != 0xffU)
                loss |= RIX_COMBINE_ALPHA;
        } else if (tex->format == RIX_TEXTURE_RGBA5551) {
            uint32_t alpha = pixel & 0xffU;

            /* The unpacker widens a 5-bit field v to (v << 3) | ((v >> 1) & 7)
             * (TexelColorUnpack.v), not by repeating its top bits. */
            if (((pixel ^ (pixel >> 4U)) & 0x07070700U) != 0U)
                loss |= RIX_COMBINE_RGB;
            if (alpha != 0U && alpha != 0xffU)
                loss |= RIX_COMBINE_ALPHA;
        } else {
            uint32_t low = (pixel ^ (pixel >> 4U)) & 0x0f0f0f0fU;

            if ((low & 0xffffff00U) != 0U)
                loss |= RIX_COMBINE_RGB;
            if ((low & 0xffU) != 0U)
                loss |= RIX_COMBINE_ALPHA;
        }
        if ((check & RIX_COMBINE_SWIZZLE_RGB) != 0U &&
            ((pixel ^ (pixel << 8U)) & 0xffff0000U) != 0U)
            loss |= RIX_COMBINE_SWIZZLE_RGB;
        if ((check & RIX_COMBINE_SWIZZLE_ALPHA) != 0U &&
            (uint8_t)(pixel >> 24U) != (uint8_t)pixel)
            loss |= RIX_COMBINE_SWIZZLE_ALPHA;
    }
    return loss & check;
}

static int backend_multitexture_supported(const MiniGLRixBackend *backend)
{
    const ZZ9KMiniGLPacketSetState *state;
    const MiniGLRixTexture *texture0;
    const MiniGLRixTexture *texture1;
    uint32_t required;
    RixTextureLodState lod;
    uint16_t needed;

    if (backend == NULL)
        return 0;
    state = &backend->state;
    required = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1 |
               ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    if ((state->enabled_flags & required) != required ||
        (state->enabled_flags & (ZZ9K_MGL_STATE_BLEND | ZZ9K_MGL_STATE_ALPHA_TEST)) != 0U ||
        ((state->color_mask & 7U) != 7U &&
         (backend->driver.texture_cap & RIX_DRV_TEXTURE_CAP_COLOR_MASK) == 0U) ||
        state->tex_env_mode[1] != GL_MODULATE ||
        (state->depth_func != ZZ9K_MGL_WIRE_LEQUAL &&
         state->depth_func != ZZ9K_MGL_WIRE_EQUAL &&
         state->depth_func != ZZ9K_MGL_WIRE_GEQUAL &&
         state->depth_func != ZZ9K_MGL_WIRE_ALWAYS))
        return 0;
    texture0 = backend_texture((MiniGLRixBackend *)backend, backend->bound_texture);
    texture1 = backend_texture((MiniGLRixBackend *)backend, backend->bound_texture1);
    if (texture0 == NULL || texture1 == NULL ||
        !texture_filter_supported(backend, texture0) ||
        !texture_filter_supported(backend, texture1))
        return 0;
    return texture_lod_plan(backend, texture0, state->lod_bias[0], &lod, &needed) &&
           texture_lod_plan(backend, texture1, state->lod_bias[1], &lod, &needed);
}

/* RasterIX samples power-of-two textures up to 256 texels a side.  Round a
 * dimension up, not down: a 24-row image stored as 32 rows keeps every
 * source row, where rounding down to 16 dropped a third of them.  Only a
 * dimension above 256 is reduced. */
static uint16_t texture_dimension(uint16_t value)
{
    uint16_t result = 1U;

    while (result < value && result < 256U)
        result = (uint16_t)(result << 1U);
    return result;
}

/* One stored texel per output position: the nearest source texel when the
 * axis grows or keeps its size, the average of the source span when it
 * shrinks, so one-texel strokes fade instead of disappearing.  `out` receives
 * the stored texels [left, right) x [top, bottom), row after row. */
static void texture_resample(uint32_t *out, uint16_t out_width, uint16_t out_height,
                             const uint32_t *rgba, uint16_t width, uint16_t height,
                             uint32_t left, uint32_t top, uint32_t right, uint32_t bottom)
{
    uint32_t x, y;

    for (y = top; y < bottom; ++y) {
        uint32_t y0 = y * height / out_height;
        uint32_t y1 = height > out_height ? (y + 1U) * height / out_height : y0 + 1U;

        rix_drv_progress();
        for (x = left; x < right; ++x) {
            uint32_t *texel_out = &out[(y - top) * (right - left) + (x - left)];
            uint32_t x0 = x * width / out_width;
            uint32_t x1 = width > out_width ? (x + 1U) * width / out_width : x0 + 1U;
            uint32_t sum[4] = { 0U, 0U, 0U, 0U };
            uint32_t count = (x1 - x0) * (y1 - y0);
            uint32_t sx, sy, channel, texel = 0U;

            MINIGL_RIX_WORK(texels_resampled, count);
            if (count == 1U) {
                *texel_out = rgba[y0 * width + x0];
                continue;
            }
            for (sy = y0; sy < y1; ++sy)
                for (sx = x0; sx < x1; ++sx)
                    for (channel = 0U; channel < 4U; ++channel)
                        sum[channel] += (rgba[sy * width + sx] >> (channel * 8U)) & 0xffU;
            for (channel = 0U; channel < 4U; ++channel)
                texel |= ((sum[channel] + count / 2U) / count) << (channel * 8U);
            *texel_out = texel;
        }
    }
}

/* texture_input_loss over a rectangle of an image `stride` texels wide. */
static uint8_t texture_rect_loss(const MiniGLRixTexture *tex, const uint32_t *rgba,
                                 uint32_t stride, uint32_t x, uint32_t y, uint32_t width,
                                 uint32_t height, uint8_t check, uint8_t loss)
{
    uint32_t row;

    for (row = 0U; row < height && (loss & check) != check; ++row)
        loss = texture_input_loss(tex, rgba + (size_t)(y + row) * stride + x, width, check,
                                  loss);
    return loss;
}

/* Which level texel each of `count` tile texels from `origin` (which may be
 * negative) holds, on a level of `source` texels. */
static void backend_tile_map(uint16_t *map, unsigned count, int origin, unsigned source,
                             int clamp)
{
    unsigned k;
    int at = origin;

    if (!clamp) {
        at %= (int)source;
        if (at < 0)
            at += (int)source;
    }
    for (k = 0U; k < count; ++k, ++at) {
        if (clamp) {
            map[k] = (uint16_t)(at < 0 ? 0 : at >= (int)source ? (int)source - 1 : at);
        } else {
            if (at >= (int)source)
                at = 0;
            map[k] = (uint16_t)at;
        }
    }
}

/* Where a level is reduced before it is written: by an upload, or by a draw
 * catching a reduced image up, never both at once. */
static uint32_t g_reduced[256U * 256U];

static uint8_t texture_log2(uint16_t value)
{
    uint8_t result = 0U;

    while (value > 1U) {
        value = (uint16_t)(value >> 1U);
        ++result;
    }
    return result;
}

static uint16_t texture_required_levels(uint8_t width_log2, uint8_t height_log2)
{
    uint8_t last = width_log2 > height_log2 ? width_log2 : height_log2;

    return (uint16_t)((1U << (last + 1U)) - 1U);
}

/* The pages levels 0..last of a texture occupy in TextureSampler's layout. */
static uint16_t texture_page_count_to(uint8_t width_log2, uint8_t height_log2, uint8_t last)
{
    uint8_t level;
    uint32_t bytes = 0U;

    for (level = 0U; level <= last; ++level) {
        uint8_t active_width = 0U;
        uint8_t active_height = 0U;
        uint32_t offset = rix_texture_mip_offset(width_log2, height_log2, level);
        uint32_t width;
        uint32_t height;
        uint32_t end;

        if (level < width_log2)
            active_width = (uint8_t)(width_log2 - level);
        if (level < height_log2)
            active_height = (uint8_t)(height_log2 - level);
        width = 1U << active_width;
        height = 1U << active_height;
        end = offset + width * height;
        if (offset == UINT32_MAX || end < offset || end > UINT32_MAX / 2U)
            return 0U;
        end *= 2U;
        if (end > bytes)
            bytes = end;
    }
    return (uint16_t)((bytes + MINIGL_RIX_TEXTURE_PAGE_BYTES - 1U) /
                      MINIGL_RIX_TEXTURE_PAGE_BYTES);
}

static uint16_t texture_page_count(uint8_t width_log2, uint8_t height_log2)
{
    return texture_page_count_to(width_log2, height_log2,
                                 width_log2 > height_log2 ? width_log2 : height_log2);
}

static void backend_touch_texture(MiniGLRixBackend *backend, MiniGLRixTexture *texture)
{
    ++backend->lru_clock;
    if (backend->lru_clock == 0U)
        ++backend->lru_clock;
    texture->lru_stamp = backend->lru_clock;
}

static void backend_release_texture(MiniGLRixBackend *backend, MiniGLRixTexture *texture)
{
    /* A 2D texture given up while it is the one its name stands for; a
     * deleted entry has a newer copy, or nobody left to read it. */
    if (backend->release_hook != NULL && texture->valid == 1U && !texture->deleted)
        backend->release_hook(texture->id);
    memset(texture, 0, sizeof(*texture));
}

static MiniGLRixTexture *backend_evict_texture(MiniGLRixBackend *backend,
                                                const MiniGLRixTexture *excluded)
{
    MiniGLRixTexture *candidate = NULL;
    size_t index;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index) {
        MiniGLRixTexture *texture = &backend->textures[index];

        if (texture == excluded || !texture->valid || texture->pin_count != 0U)
            continue;
        if (candidate == NULL || (texture->deleted && !candidate->deleted) ||
            (texture->deleted == candidate->deleted &&
             texture->lru_stamp < candidate->lru_stamp))
            candidate = texture;
    }
    return candidate;
}

static int backend_find_pages(const MiniGLRixBackend *backend,
                              MiniGLRixTexture *target, uint32_t total_pages,
                              uint16_t page_count)
{
    uint32_t first = 0U;
    uint32_t limit = total_pages - page_count;

    while (first <= limit) {
        uint32_t end = first + page_count;
        size_t index;

        for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index) {
            const MiniGLRixTexture *texture = &backend->textures[index];
            uint32_t texture_end;

            if (texture == target || !texture->valid)
                continue;
            texture_end = (uint32_t)texture->first_page + texture->page_count;
            if (first < texture_end && texture->first_page < end) {
                /* Every intervening start still overlaps this allocation. */
                first = texture_end;
                break;
            }
        }
        if (index == MINIGL_RIX_MAX_TEXTURES) {
            target->first_page = (uint16_t)first;
            target->page_count = page_count;
            return 1;
        }
    }
    return 0;
}

static int backend_grow_texture_pool(MiniGLRixBackend *backend,
                                     size_t minimum_bytes)
{
    uint8_t *memory;
    uintptr_t address;
    size_t bytes;

    if (backend->platform.grow_texture_pool == NULL ||
        !minigl_rix_backend_drain(backend))
        return 0;
    memory = backend->platform.texture_memory;
    address = backend->platform.texture_address;
    bytes = backend->platform.texture_bytes;
    if (!backend->platform.grow_texture_pool(backend->platform.context,
                                             minimum_bytes, &memory, &address,
                                             &bytes))
        return 0;
    backend->platform.texture_memory = memory;
    backend->platform.texture_address = address;
    backend->platform.texture_bytes = bytes;
    return 1;
}

static int backend_allocate_pages(MiniGLRixBackend *backend, MiniGLRixTexture *texture,
                                  uint16_t page_count)
{
    uint32_t total_pages;
    int grew = 0;

    total_pages = (uint32_t)(backend->platform.texture_bytes /
                             MINIGL_RIX_TEXTURE_PAGE_BYTES);
    if (page_count == 0U || page_count > MINIGL_RIX_TEXTURE_PAGES)
        return 0;
    if (page_count > total_pages) {
        if (!backend_grow_texture_pool(backend,
                (size_t)page_count * MINIGL_RIX_TEXTURE_PAGE_BYTES))
            return 0;
        total_pages = (uint32_t)(backend->platform.texture_bytes /
                                 MINIGL_RIX_TEXTURE_PAGE_BYTES);
        if (page_count > total_pages)
            return 0;
        grew = 1;
    }
    for (;;) {
        if (backend_find_pages(backend, texture, total_pages, page_count))
            return 1;
        if (!grew && backend_grow_texture_pool(backend,
                backend->platform.texture_bytes +
                (size_t)page_count * MINIGL_RIX_TEXTURE_PAGE_BYTES)) {
            total_pages = (uint32_t)(backend->platform.texture_bytes /
                                     MINIGL_RIX_TEXTURE_PAGE_BYTES);
            grew = 1;
            continue;
        }
        {
            MiniGLRixTexture *victim = backend_evict_texture(backend, texture);

            if (victim == NULL)
                return 0;
            minigl_profile_count(MGLP_N_EVICTIONS, 1U);
            backend_release_texture(backend, victim);
        }
    }
}

static MiniGLRixTexture *backend_alloc_texture(MiniGLRixBackend *backend, uint32_t id,
                                                uint16_t page_count)
{
    MiniGLRixTexture *candidate = NULL;
    size_t index;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (!backend->textures[index].valid) {
            candidate = &backend->textures[index];
            break;
        }
    if (candidate == NULL) {
        candidate = backend_evict_texture(backend, NULL);
        if (candidate == NULL)
            return NULL;
        backend_release_texture(backend, candidate);
    }
    memset(candidate, 0, sizeof(*candidate));
    candidate->id = id;
    candidate->valid = 1U;
    ++backend->texture_incarnation_clock;
    if (backend->texture_incarnation_clock == 0U)
        ++backend->texture_incarnation_clock;
    candidate->incarnation = backend->texture_incarnation_clock;
    candidate->min_filter = GL_NEAREST_MIPMAP_LINEAR;
    candidate->mag_filter = GL_LINEAR;
    candidate->wrap_s = GL_REPEAT;
    candidate->wrap_t = GL_REPEAT;
    if (!backend_allocate_pages(backend, candidate, page_count)) {
        memset(candidate, 0, sizeof(*candidate));
        return NULL;
    }
    backend_touch_texture(backend, candidate);
    return candidate;
}

/* LA88 stores the class alpha, not whatever alpha the source happened to
 * hold: luminance is 1, intensity is L. Luminance-alpha already has its
 * alpha in the source pixel. */
static int backend_convert_texels(uint8_t *destination, const uint32_t *rgba,
                                  uint32_t count, const MiniGLRixTexture *texture)
{
    if (texture->format == RIX_TEXTURE_LA88 &&
        (texture->gl13_class == ZZ9K_MGL_TEXCLASS_LUMINANCE ||
         texture->gl13_class == ZZ9K_MGL_TEXCLASS_INTENSITY)) {
        uint32_t index;

        for (index = 0U; index < count; ++index) {
            uint32_t pixel = la88_stored_pixel(rgba[index], texture->gl13_class);

            if (!rix_texture_convert_rgba8_le(destination + (size_t)index * 2U, 2U,
                                               &pixel, 1U, RIX_TEXTURE_LA88))
                return 0;
        }
        return 1;
    }
    return rix_texture_convert_rgba8_le(destination, (size_t)count * 2U, rgba,
                                         count, texture->format);
}

/* The pages of a texture follow each other in memory, so texels [offset,
 * offset + texels) of its mip chain are one range there. */
static uint8_t *backend_texel_address(const MiniGLRixBackend *backend,
                                      const MiniGLRixTexture *texture, uint32_t offset)
{
    return backend->platform.texture_memory +
           (size_t)texture->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES + (size_t)offset * 2U;
}

/* Cache maintenance costs per line and per call: a write is cleaned once,
 * whole, after its last page. */
static void backend_clean_texels(MiniGLRixBackend *backend, const uint8_t *address,
                                 uint32_t texels)
{
    uint64_t began = mwts_begin();

    if (texels != 0U && backend->platform.cache_clean != NULL)
        backend->platform.cache_clean(backend->platform.context, (uintptr_t)address,
                                      (size_t)texels * 2U);
    mwts_end(MWTS_CLEAN, began);
}

static int backend_write_texture(MiniGLRixBackend *backend, MiniGLRixTexture *texture,
                                 uint32_t offset, const uint32_t *rgba, uint32_t texels)
{
    uint8_t *first = backend_texel_address(backend, texture, offset);
    uint32_t written = 0U;

    while (written < texels) {
        uint32_t byte_offset = (offset + written) * 2U;
        uint32_t page = byte_offset / MINIGL_RIX_TEXTURE_PAGE_BYTES;
        uint32_t page_offset = byte_offset % MINIGL_RIX_TEXTURE_PAGE_BYTES;
        uint32_t chunk = (MINIGL_RIX_TEXTURE_PAGE_BYTES - page_offset) / 2U;

        rix_drv_progress();
        if (page >= texture->page_count)
            break;
        if (chunk > texels - written)
            chunk = texels - written;
        if (!backend_convert_texels(first + (size_t)written * 2U, rgba + written, chunk, texture))
            break;
        MINIGL_RIX_WORK(bytes_written, (size_t)chunk * 2U);
        written += chunk;
    }
    backend_clean_texels(backend, first, written);
    return written == texels;
}

static void backend_fill_white_texture(MiniGLRixBackend *backend)
{
    size_t index;

    if (backend->platform.white_texture == NULL || backend->platform.white_texture_bytes < 2048U)
        return;
    for (index = 0U; index < 2048U; index += 2U) {
        backend->platform.white_texture[index] = 0xffU;
        backend->platform.white_texture[index + 1U] = 0xffU;
    }
    if (backend->platform.cache_clean != NULL) {
        backend->platform.cache_clean(backend->platform.context,
                                      (uintptr_t)backend->platform.white_texture,
                                      2048U);
    }
}

void minigl_rix_backend_bind_texture(MiniGLRixBackend *backend, uint16_t unit, uint32_t id)
{
    if (backend == NULL || unit > 1U)
        return;
    if ((unit == 0U) != (backend->unit1_alone != 0U))
        backend->bound_texture = id;
    else
        backend->bound_texture1 = id;
}

int minigl_rix_backend_mem_counters(const MiniGLRixBackend *backend, uint32_t *reads,
                                    uint32_t *writes)
{
    if (backend == NULL || !backend->available || backend->platform.csr_read == NULL ||
        reads == NULL || writes == NULL)
        return 0;
    *reads = backend->platform.csr_read(backend->platform.context, RIX_DRV_CSR_DBG_AR);
    *writes = backend->platform.csr_read(backend->platform.context, RIX_DRV_CSR_DBG_AW);
    return 1;
}

int minigl_rix_backend_texture_resident(const MiniGLRixBackend *backend, uint32_t id)
{
    return backend != NULL &&
           backend_texture((MiniGLRixBackend *)backend, id) != NULL;
}

void minigl_rix_backend_tex_params(MiniGLRixBackend *backend, uint32_t id,
                                   uint16_t min_filter, uint16_t mag_filter,
                                   uint16_t wrap_s, uint16_t wrap_t)
{
    MiniGLRixTexture *texture = backend ? backend_texture(backend, id) : NULL;

    if (texture != NULL) {
        texture->min_filter = min_filter;
        texture->mag_filter = mag_filter;
        texture->wrap_s = wrap_s;
        texture->wrap_t = wrap_t;
    }
}

void minigl_rix_backend_tex_gl13(MiniGLRixBackend *backend, uint32_t id,
                                 int unsupported, uint8_t klass)
{
    MiniGLRixTexture *texture = backend ? backend_texture(backend, id) : NULL;

    if (texture != NULL) {
        texture->gl13_sampler = unsupported ? 1U : 0U;
        texture->gl13_class = klass;
    }
}

void minigl_rix_backend_tex_lod(MiniGLRixBackend *backend, uint32_t id,
                                const MiniGLRixTextureLod *lod)
{
    MiniGLRixTexture *texture = backend ? backend_texture(backend, id) : NULL;

    if (texture != NULL && lod != NULL)
        texture->lod = *lod;
}

static void backend_drop_tiles(MiniGLRixBackend *backend, uint32_t id);

void minigl_rix_backend_delete_texture(MiniGLRixBackend *backend, uint32_t id)
{
    MiniGLRixTexture *texture = backend ? backend_texture(backend, id) : NULL;

    if (backend != NULL)
        backend_drop_tiles(backend, id);
    if (texture != NULL) {
        texture->deleted = 1U;
        if (backend->bound_texture == id)
            backend->bound_texture = 0U;
        if (backend->bound_texture1 == id)
            backend->bound_texture1 = 0U;
        if (texture->pin_count == 0U)
            backend_release_texture(backend, texture);
    }
}

static MiniGLRixTexture *backend_alloc_texture_without_drain(
    MiniGLRixBackend *backend, uint32_t id, uint16_t page_count);

static int backend_drain_for(MiniGLRixBackend *backend, MiniGLProfileFeedWait reason)
{
    uint8_t saved_reason = backend->wait_reason;
    int result;

    backend->wait_reason = (uint8_t)reason;
    result = minigl_rix_backend_drain(backend);
    backend->wait_reason = saved_reason;
    return result;
}

static int backend_writable_texture(MiniGLRixBackend *backend, MiniGLRixTexture **texture);

/* A level 0 that RasterIX samples through tiles (MiniGLRixTexture.tiled):
 * a power of two on both axes, a side above 256 and none above 4096. */
static int texture_tiled_size(uint16_t width, uint16_t height)
{
    return (width & (width - 1U)) == 0U && (height & (height - 1U)) == 0U &&
           (width > 256U || height > 256U) &&
           width <= (1U << (MINIGL_RIX_TILED_LEVELS - 1U)) &&
           height <= (1U << (MINIGL_RIX_TILED_LEVELS - 1U));
}

/* A level 0 that keeps a reduced image and can also be drawn from tiles at its
 * own size (MiniGLRixTexture.tileable): not a power of two on both axes, a
 * side above 256 and none above 4096. */
static int texture_tileable_size(uint16_t width, uint16_t height)
{
    return ((width & (width - 1U)) != 0U || (height & (height - 1U)) != 0U) &&
           (width > 256U || height > 256U) &&
           width <= (1U << (MINIGL_RIX_TILED_LEVELS - 1U)) &&
           height <= (1U << (MINIGL_RIX_TILED_LEVELS - 1U));
}

static void backend_patch_tiles(MiniGLRixBackend *backend, uint32_t id, unsigned level,
                                const uint32_t *rgba, uint32_t width, uint32_t height,
                                uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);

/* Tiles hold the image they were built from.  An upload of level 0 or a
 * delete drops them, an upload of a deeper level drops that level from them,
 * and a sub-image rewrites the texels it changed (backend_patch_tiles); a
 * tile a recorded draw still samples stays as it is until that draw has
 * retired. */
static void backend_drop_tiles(MiniGLRixBackend *backend, uint32_t id)
{
    size_t index;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index) {
        MiniGLRixTexture *tile = &backend->textures[index];

        if (tile->valid != MINIGL_RIX_TEXTURE_TILE || tile->id != id || tile->deleted)
            continue;
        tile->deleted = 1U;
        MINIGL_RIX_WORK(tiles_dropped, 1U);
        if (tile->pin_count == 0U)
            backend_release_texture(backend, tile);
    }
}

static int backend_upload_texture(MiniGLRixBackend *backend, uint32_t id,
                                  int cube, uint8_t face, uint16_t level,
                                  const uint32_t *rgba, uint16_t width,
                                  uint16_t height, uint16_t format)
{
    MiniGLRixTexture *texture;
    uint16_t out_width;
    uint16_t out_height;
    uint32_t offset;
    uint32_t bytes;

    if (backend == NULL || rgba == NULL || width == 0U || height == 0U ||
        backend->error || (cube && face > 5U))
        return 0;
    if (backend->platform.texture_memory == NULL &&
        !backend_grow_texture_pool(backend, MINIGL_RIX_TEXTURE_PAGE_BYTES))
        return 0;
    if (!cube && level == 0U)
        backend_drop_tiles(backend, id);
    texture = cube ? backend_texture_face(backend, id, face) : backend_texture(backend, id);
    if (level == 0U) {
        int tiled = !cube && texture_tiled_size(width, height);
        uint8_t width_log2;
        uint8_t height_log2;
        uint16_t page_count;
        uint16_t min_filter = GL_NEAREST_MIPMAP_LINEAR;
        uint16_t mag_filter = GL_LINEAR;
        uint16_t wrap_s = GL_REPEAT;
        uint16_t wrap_t = GL_REPEAT;
        if (texture != NULL) {
            min_filter = texture->min_filter;
            mag_filter = texture->mag_filter;
            wrap_s = texture->wrap_s;
            wrap_t = texture->wrap_t;
        }
        out_width = tiled ? width : texture_dimension(width);
        out_height = tiled ? height : texture_dimension(height);
        width_log2 = texture_log2(out_width);
        height_log2 = texture_log2(out_height);
        page_count = tiled ? 1U : texture_page_count(width_log2, height_log2);
        if (texture != NULL && texture->pin_count != 0U) {
            MiniGLRixTexture *previous = texture;

            texture = backend_alloc_texture_without_drain(backend, id, page_count);
            if (texture == NULL) {
                minigl_profile_count(MGLP_N_PIN_DRAINS, 1U);
                if (!backend_drain_for(backend, MGLP_FEED_WAIT_TEXTURE))
                    return 0;
                backend_release_texture(backend, previous);
                texture = backend_alloc_texture(backend, id, page_count);
            } else if (previous->pin_count != 0U) {
                previous->deleted = 1U;
            } else {
                backend_release_texture(backend, previous);
            }
        } else {
            if (texture != NULL)
                backend_release_texture(backend, texture);
            texture = backend_alloc_texture(backend, id, page_count);
        }
        if (texture == NULL)
            return 0;
        if (cube)
            texture->valid = (uint8_t)(2U + face);
        texture->tiled = (uint8_t)tiled;
        texture->tileable = (uint8_t)(!cube && backend->platform.level_source != NULL &&
                                      texture_tileable_size(width, height));
        texture->min_filter = min_filter;
        texture->mag_filter = mag_filter;
        texture->wrap_s = cube ? GL_CLAMP_TO_EDGE : wrap_s;
        texture->wrap_t = cube ? GL_CLAMP_TO_EDGE : wrap_t;
        texture->width = out_width;
        texture->height = out_height;
        texture->width_log2 = width_log2;
        texture->height_log2 = height_log2;
        texture->required_levels = texture_required_levels(width_log2, height_log2);
        texture->gl13_class = (uint8_t)((format >> MINIGL_RIX_TEXTURE_CLASS_SHIFT) & 7U);
        /* An RGB internal format has no alpha to read, whatever class a caller
         * left at the default RGBA. */
        if ((format & ZZ9K_MGL_TEX_INTERNAL_RGB) != 0U &&
            texture->gl13_class == ZZ9K_MGL_TEXCLASS_RGBA)
            texture->gl13_class = ZZ9K_MGL_TEXCLASS_RGB;
        if (backend_texel_la_capable(backend) && texture_la_class(texture->gl13_class))
            texture->format = RIX_TEXTURE_LA88;
        else {
            /* GL_RGB5_A1 is stored as asked, opaque or not: a later update
             * may cut holes into it, and tiles of one set then match. */
            texture->format = (format & ZZ9K_MGL_TEX_INTERNAL_RGB) != 0U ?
                              RIX_TEXTURE_RGB565 :
                              (format & MINIGL_RIX_TEXTURE_RGB5_A1) != 0U ?
                              RIX_TEXTURE_RGBA5551 : RIX_TEXTURE_RGBA4444;
            if (texture->format == RIX_TEXTURE_RGBA4444) {
                size_t texel;

                for (texel = 0U; texel < (size_t)width * height; ++texel) {
                    if ((texel & 16383U) == 0U)
                        rix_drv_progress();
                    if ((rgba[texel] & 0xffU) != 0xffU)
                        break;
                }
                MINIGL_RIX_WORK(texels_examined, texel);
                if (texel == (size_t)width * height)
                    texture->format = RIX_TEXTURE_RGB565;
            }
        }
    } else {
        if (texture == NULL || level >= 16U)
            return 0;
        /* A level past the stored chain: a reduced image's chain ends before
         * the application's, and there is nothing to store. */
        if ((texture->required_levels & (uint16_t)(1U << level)) == 0U)
            return 1;
        out_width = texture->width >> level;
        out_height = texture->height >> level;
        if (out_width == 0U) out_width = 1U;
        if (out_height == 0U) out_height = 1U;
        if (!texture->tiled && !backend_writable_texture(backend, &texture))
            return 0;
        /* A level of another size than the tiles were built from drops out
         * of them whole, never written into them. */
        if (!cube)
            backend_patch_tiles(backend, id, level, rgba, width, height, 0U, 0U, width,
                                height);
    }
    if (texture->tiled) {
        /* The tiles are built from the CPU renderer's image when a draw needs
         * them, at its size: nothing is stored here.  A level of another size
         * than halving gives is not one the tiles can hold. */
        uint16_t bit = (uint16_t)(1U << level);

        if (level >= MINIGL_RIX_TILED_LEVELS || width != out_width || height != out_height) {
            texture->levels &= (uint16_t)~bit;
            return 1;
        }
        texture->levels |= bit;
        texture->framebuffer_levels &= (uint16_t)~bit;
        if (format & MINIGL_RIX_TEXTURE_FRAMEBUFFER)
            texture->framebuffer_levels |= bit;
        texture->level_input_loss[level] =
            texture_input_loss(texture, rgba, (size_t)width * height,
                               texture_level_check(texture, (uint8_t)level), 0U);
        backend_touch_texture(backend, texture);
        return 1;
    }
    /* A level stored at its own size needs no resampled copy: the resampler
     * divides per texel, in software on the Cortex-A9. */
    if (width != out_width || height != out_height)
        texture_resample(g_reduced, out_width, out_height, rgba, width, height, 0U, 0U,
                         out_width, out_height);
    offset = rix_texture_mip_offset(texture->width_log2, texture->height_log2,
                                    (uint8_t)level);
    bytes = (uint32_t)out_width * out_height * 2U;
    if (offset == UINT32_MAX || bytes / 2U > UINT32_MAX - offset ||
        !backend_write_texture(backend, texture, offset,
                               width != out_width || height != out_height ? g_reduced : rgba,
                               bytes / 2U))
        return 0;
    {
        uint16_t bit = (uint16_t)(1U << level);

        texture->framebuffer_levels &= (uint16_t)~bit;
        if (format & MINIGL_RIX_TEXTURE_FRAMEBUFFER)
            texture->framebuffer_levels |= bit;
        texture->level_input_loss[level] = 0U;
        if (width != out_width || height != out_height) {
            texture->levels_resampled |= bit;
            /* Resampled levels route GL_COMBINE to the CPU, but the alpha the
             * RGB565 storage drops still has to be known to the classic
             * environments.  A tileable texture is also drawn at its own size,
             * where everything counts. */
            texture->level_input_loss[level] =
                texture_input_loss(texture, rgba, (size_t)width * height,
                                   texture->tileable ?
                                   (uint8_t)(texture_level_check(texture, (uint8_t)level) |
                                             RIX_COMBINE_ALPHA) : RIX_COMBINE_ALPHA, 0U);
        } else {
            texture->levels_resampled &= (uint16_t)~bit;
            texture->level_input_loss[level] =
                texture_input_loss(texture, rgba, (size_t)width * height,
                                   texture_level_check(texture, (uint8_t)level), 0U);
        }
    }
    texture->levels |= (uint16_t)(1U << level);
    texture->dirty_levels &= (uint16_t)~(1U << level);
    /* Rounding a dimension up can make the stored chain longer than the
     * app's: a chain the app ends at 1x1 repeats that texel down to the
     * stored 1x1, or the texture never becomes mip-complete. */
    if (width == 1U && height == 1U) {
        uint16_t next;

        for (next = (uint16_t)(level + 1U);
             next < 16U && (texture->required_levels & (uint16_t)(1U << next)) != 0U;
             ++next) {
            uint32_t next_width = texture->width >> next;
            uint32_t next_height = texture->height >> next;
            uint32_t texels, index;

            if (next_width == 0U) next_width = 1U;
            if (next_height == 0U) next_height = 1U;
            texels = next_width * next_height;
            for (index = 0U; index < texels; ++index)
                g_reduced[index] = rgba[0];
            offset = rix_texture_mip_offset(texture->width_log2, texture->height_log2,
                                            (uint8_t)next);
            if (offset == UINT32_MAX ||
                !backend_write_texture(backend, texture, offset, g_reduced, texels))
                return 0;
            texture->levels |= (uint16_t)(1U << next);
            texture->levels_resampled |= (uint16_t)(1U << next);
            texture->framebuffer_levels &= (uint16_t)~(1U << next);
            if (format & MINIGL_RIX_TEXTURE_FRAMEBUFFER)
                texture->framebuffer_levels |= (uint16_t)(1U << next);
            texture->level_input_loss[next] = texture->level_input_loss[level];
        }
    }
    minigl_profile_count(MGLP_N_RIX_UPLOADS, 1U);
    minigl_profile_count(MGLP_N_RIX_UPLOAD_BYTES, bytes);
    backend_touch_texture(backend, texture);
    return 1;
}

int minigl_rix_backend_upload_texture(MiniGLRixBackend *backend, uint32_t id,
                                      uint16_t level, const uint32_t *rgba,
                                      uint16_t width, uint16_t height,
                                      uint16_t format)
{
    return backend_upload_texture(backend, id, 0, 0U, level, rgba, width, height, format);
}

int minigl_rix_backend_upload_face(MiniGLRixBackend *backend, uint32_t id,
                                   uint8_t face, uint16_t level,
                                   const uint32_t *rgba, uint16_t width,
                                   uint16_t height, uint16_t format)
{
    return backend_upload_texture(backend, id, 1, face, level, rgba, width, height, format);
}

static void backend_drop_texture(MiniGLRixBackend *backend, MiniGLRixTexture *texture)
{
    if (texture == NULL)
        return;
    texture->deleted = 1U;
    if (texture->pin_count == 0U)
        backend_release_texture(backend, texture);
}

void minigl_rix_backend_delete_face(MiniGLRixBackend *backend, uint32_t id, uint8_t face)
{
    if (backend == NULL)
        return;
    backend_drop_texture(backend, backend_texture_face(backend, id, face));
}

void minigl_rix_backend_delete_faces(MiniGLRixBackend *backend, uint32_t id)
{
    uint8_t face;

    if (backend == NULL)
        return;
    for (face = 0U; face < 6U; ++face)
        minigl_rix_backend_delete_face(backend, id, face);
    if (backend->bound_texture == id)
        backend->bound_texture = 0U;
    if (backend->bound_texture1 == id)
        backend->bound_texture1 = 0U;
}

int minigl_rix_backend_face_resident(const MiniGLRixBackend *backend, uint32_t id,
                                     uint8_t face)
{
    return backend != NULL &&
           backend_texture_face((MiniGLRixBackend *)backend, id, face) != NULL;
}

void minigl_rix_backend_sync_face(MiniGLRixBackend *backend, uint32_t id, uint8_t face,
                                  uint16_t min_filter, uint16_t mag_filter, uint8_t klass,
                                  int unsupported,
                                  const MiniGLRixTextureLod *lod)
{
    MiniGLRixTexture *texture = backend ? backend_texture_face(backend, id, face) : NULL;

    if (texture == NULL || lod == NULL)
        return;
    texture->min_filter = min_filter;
    texture->mag_filter = mag_filter;
    texture->wrap_s = GL_CLAMP_TO_EDGE;
    texture->wrap_t = GL_CLAMP_TO_EDGE;
    texture->gl13_sampler = unsupported ? 1U : 0U;
    texture->gl13_class = klass;
    texture->lod = *lod;
}

int minigl_rix_backend_holds_level(const MiniGLRixBackend *backend, uint32_t id, int cube,
                                   uint8_t face, uint16_t level)
{
    const MiniGLRixTexture *texture =
        backend == NULL ? NULL :
        cube ? backend_texture_face((MiniGLRixBackend *)backend, id, face) :
               backend_texture((MiniGLRixBackend *)backend, id);
    uint16_t bit = level < 16U ? (uint16_t)(1U << level) : 0U;

    /* A name without an image here is uploaded whole when a draw binds it. */
    return texture == NULL || (texture->required_levels & bit) == 0U ||
           (texture->levels & bit) != 0U;
}

static int backend_allocate_pages_without_drain(MiniGLRixBackend *backend,
                                                MiniGLRixTexture *texture,
                                                uint16_t page_count)
{
    MiniGLRixTexture *victim;
    uint32_t total_pages = (uint32_t)(backend->platform.texture_bytes /
                                      MINIGL_RIX_TEXTURE_PAGE_BYTES);

    if (page_count == 0U || page_count > total_pages)
        return 0;
    for (;;) {
        if (backend_find_pages(backend, texture, total_pages, page_count))
            return 1;
        victim = backend_evict_texture(backend, texture);
        if (victim == NULL)
            return 0;
        minigl_profile_count(MGLP_N_EVICTIONS, 1U);
        backend_release_texture(backend, victim);
    }
}

static MiniGLRixTexture *backend_alloc_texture_without_drain(
    MiniGLRixBackend *backend, uint32_t id, uint16_t page_count)
{
    MiniGLRixTexture *texture = NULL;
    uint32_t total_pages = (uint32_t)(backend->platform.texture_bytes /
                                      MINIGL_RIX_TEXTURE_PAGE_BYTES);
    size_t index;

    if (page_count == 0U || page_count > total_pages)
        return NULL;
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (!backend->textures[index].valid) {
            texture = &backend->textures[index];
            break;
        }
    if (texture == NULL)
        return NULL;
    memset(texture, 0, sizeof(*texture));
    texture->id = id;
    texture->valid = 1U;
    ++backend->texture_incarnation_clock;
    if (backend->texture_incarnation_clock == 0U)
        ++backend->texture_incarnation_clock;
    texture->incarnation = backend->texture_incarnation_clock;
    texture->min_filter = GL_NEAREST_MIPMAP_LINEAR;
    texture->mag_filter = GL_LINEAR;
    texture->wrap_s = GL_REPEAT;
    texture->wrap_t = GL_REPEAT;
    if (!backend_find_pages(backend, texture, total_pages, page_count)) {
        memset(texture, 0, sizeof(*texture));
        return NULL;
    }
    backend_touch_texture(backend, texture);
    return texture;
}

static MiniGLRixTexture *backend_clone_texture(MiniGLRixBackend *backend,
                                                MiniGLRixTexture *source)
{
    MiniGLRixTexture *copy = NULL;
    uint32_t incarnation;
    size_t index;
    size_t bytes;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (!backend->textures[index].valid) {
            copy = &backend->textures[index];
            break;
        }
    if (copy == NULL) {
        copy = backend_evict_texture(backend, source);
        if (copy == NULL)
            return NULL;
        minigl_profile_count(MGLP_N_EVICTIONS, 1U);
        backend_release_texture(backend, copy);
    }
    memcpy(copy, source, sizeof(*copy));
    ++backend->texture_incarnation_clock;
    if (backend->texture_incarnation_clock == 0U)
        ++backend->texture_incarnation_clock;
    incarnation = backend->texture_incarnation_clock;
    copy->incarnation = incarnation;
    copy->pin_count = 0U;
    copy->deleted = 0U;
    if (!backend_allocate_pages_without_drain(backend, copy, source->page_count)) {
        memset(copy, 0, sizeof(*copy));
        return NULL;
    }
    bytes = (size_t)source->page_count * MINIGL_RIX_TEXTURE_PAGE_BYTES;
    MINIGL_RIX_WORK(bytes_written, bytes);
    memcpy(backend->platform.texture_memory +
               (size_t)copy->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES,
           backend->platform.texture_memory +
               (size_t)source->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES,
           bytes);
    if (backend->platform.cache_clean != NULL)
        backend->platform.cache_clean(backend->platform.context,
            (uintptr_t)(backend->platform.texture_memory +
                (size_t)copy->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES), bytes);
    source->deleted = 1U;
    backend_touch_texture(backend, copy);
    minigl_profile_count(MGLP_N_COW, 1U);
    minigl_profile_count(MGLP_N_COW_BYTES, (uint32_t)bytes);
    return copy;
}

/* The texture a write goes to: itself, or a copy when a recorded draw still
 * samples it, or itself after the queue drained when no spare pages hold a
 * copy.  0 when the drain fails.  Used for every level of 2D textures and
 * cube faces alike. */
static int backend_writable_texture(MiniGLRixBackend *backend, MiniGLRixTexture **texture)
{
    MiniGLRixTexture *copy;

    if ((*texture)->pin_count == 0U)
        return 1;
    copy = backend_clone_texture(backend, *texture);
    if (copy != NULL) {
        *texture = copy;
        return 1;
    }
    minigl_profile_count(MGLP_N_PIN_DRAINS, 1U);
    return backend_drain_for(backend, MGLP_FEED_WAIT_TEXTURE);
}

/* A sub-image of application level `level` into the resident tiles of `id`:
 * `rgba` is the whole level (`width` x `height`), of which [x0, x1) x [y0, y1)
 * changed.  A tile holding some of those texels gets them rewritten, in a copy
 * when a recorded draw samples it.  One whose level changed whole, or that
 * cannot be copied, loses that image and is filled again when drawn. */
static void backend_patch_tiles(MiniGLRixBackend *backend, uint32_t id, unsigned level,
                                const uint32_t *rgba, uint32_t width, uint32_t height,
                                uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    static uint16_t map_s[256U], map_t[256U];
    static uint32_t row[256U];
    const uint32_t before = backend->texture_incarnation_clock;
    size_t index;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index) {
        MiniGLRixTexture *tile = &backend->textures[index];
        unsigned r, tile_width, tile_height, columns = 0U, rows = 0U, x, y;
        uint32_t offset;

        /* A copy made below already has the new texels. */
        if (tile->valid != MINIGL_RIX_TEXTURE_TILE || tile->id != id || tile->deleted ||
            level < tile->tile_level || (int32_t)(tile->incarnation - before) > 0)
            continue;
        r = level - tile->tile_level;
        if (r >= MINIGL_RIX_MAX_LEVELS || (tile->levels & (1U << r)) == 0U)
            continue;
        tile_width = (unsigned)tile->width >> r;
        tile_height = (unsigned)tile->height >> r;
        tile_width = tile_width != 0U ? tile_width : 1U;
        tile_height = tile_height != 0U ? tile_height : 1U;
        /* A large texture can have hundreds of tiles resident. */
        rix_drv_progress();
        backend_tile_map(map_s, tile_width,
                         (tile->tile_axes & MINIGL_RIX_TILE_WINDOW_S) != 0U ?
                         ((int)(int16_t)tile->tile_x * 128) / (1 << r) : 0,
                         width, (tile->tile_axes & MINIGL_RIX_TILE_CLAMP_S) != 0U);
        backend_tile_map(map_t, tile_height,
                         (tile->tile_axes & MINIGL_RIX_TILE_WINDOW_T) != 0U ?
                         ((int)(int16_t)tile->tile_y * 128) / (1 << r) : 0,
                         height, (tile->tile_axes & MINIGL_RIX_TILE_CLAMP_T) != 0U);
        for (x = 0U; x < tile_width; ++x)
            columns += map_s[x] >= x0 && map_s[x] < x1;
        for (y = 0U; y < tile_height; ++y)
            rows += map_t[y] >= y0 && map_t[y] < y1;
        if (columns == 0U || rows == 0U)
            continue;
        if (columns == tile_width && rows == tile_height) {
            MINIGL_RIX_WORK(tiles_dropped, 1U);
            if (tile->pin_count != 0U)
                tile->deleted = 1U;
            else
                tile->levels &= (uint16_t)~(1U << r);
            continue;
        }
        if (tile->pin_count != 0U) {
            MiniGLRixTexture *copy = backend_clone_texture(backend, tile);

            if (copy == NULL) {
                MINIGL_RIX_WORK(tiles_dropped, 1U);
                tile->deleted = 1U;
                continue;
            }
            tile = copy;
        }
        offset = rix_texture_mip_offset(tile->width_log2, tile->height_log2, (uint8_t)r);
        for (y = 0U; y < tile_height; ++y) {
            const uint32_t *line;

            if (map_t[y] < y0 || map_t[y] >= y1)
                continue;
            line = rgba + (size_t)map_t[y] * width;
            for (x = 0U; x < tile_width;) {
                unsigned first = x, count = 0U;

                while (x < tile_width && map_s[x] >= x0 && map_s[x] < x1)
                    row[count++] = line[map_s[x++]];
                if (count == 0U) {
                    ++x;
                    continue;
                }
                if (offset == UINT32_MAX ||
                    !backend_write_texture(backend, tile, offset + y * tile_width + first, row,
                                           count))
                    tile->deleted = 1U;
            }
        }
    }
}

/* The loss of `level` after a sub-image of it: what the new texels lose is
 * added to what the level had, and a sub-image of the whole level replaces
 * that.  A texel that lost something and was overwritten since keeps counting
 * until then, which leaves such a draw on the CPU rather than drawing it
 * wrong. */
static void backend_subimage_loss(MiniGLRixTexture *texture, uint16_t level,
                                  const uint32_t *rgba, uint16_t source_width,
                                  uint16_t source_height, uint16_t xoffset, uint16_t yoffset,
                                  uint16_t width, uint16_t height, uint8_t check)
{
    uint8_t loss = width == source_width && height == source_height ?
                   0U : texture->level_input_loss[level];

    texture->level_input_loss[level] =
        texture_rect_loss(texture, rgba, source_width, xoffset, yoffset, width, height, check,
                          loss);
}

static int backend_refresh_dirty(MiniGLRixBackend *backend, MiniGLRixTexture **texture);

static int backend_write_rect(MiniGLRixBackend *backend, MiniGLRixTexture *texture,
                              uint32_t offset, const uint32_t *rgba, uint16_t pitch,
                              MiniGLRixRect r)
{
    uint32_t start = (uint32_t)r.y * pitch + r.x;
    uint32_t count = (uint32_t)r.width * r.height;

    if (r.width == pitch) {
        if (!backend_write_texture(backend, texture, offset + start, rgba + start, count))
            return 0;
    } else {
        for (unsigned y = 0; y < r.height; ++y, start += pitch)
            if (!backend_write_texture(backend, texture, offset + start, rgba + start, r.width))
                return 0;
    }
    minigl_profile_count(MGLP_N_RIX_UPLOADS, 1U);
    minigl_profile_count(MGLP_N_RIX_UPLOAD_BYTES, count * 2U);
    return 1;
}

/* Bound the cost of merging: two small edits at opposite corners must
 * never turn into a full texture upload. */
static int merge_rect(MiniGLRixRect *r, MiniGLRixRect next)
{
    uint32_t cost = (uint32_t)r->width * r->height + (uint32_t)next.width * next.height;
    unsigned x = r->x < next.x ? r->x : next.x;
    unsigned y = r->y < next.y ? r->y : next.y;
    unsigned end_x = r->x + r->width, end_y = r->y + r->height;

    if (end_x < next.x + next.width) end_x = next.x + next.width;
    if (end_y < next.y + next.height) end_y = next.y + next.height;
    if ((end_x - x) * (end_y - y) > cost)
        return 0;
    *r = (MiniGLRixRect){ x, y, end_x - x, end_y - y };
    return 1;
}

/* Tiles are patched in place or copied. For an ordinary level the source
 * is the renderer's image, never an application's borrowed pointer. */
static int backend_subimage(MiniGLRixBackend *backend, MiniGLRixTexture *texture,
                            uint16_t level, uint16_t xoffset, uint16_t yoffset,
                            uint16_t width, uint16_t height, const uint32_t *rgba,
                            uint16_t source_width, uint16_t source_height)
{
    uint16_t level_width;
    uint16_t level_height;
    uint32_t offset;
    MiniGLRixRect rect = { xoffset, yoffset, width, height };

    if (backend == NULL || rgba == NULL || width == 0U || height == 0U ||
        backend->error)
        return 0;
    if (texture == NULL || level >= 16U ||
        (texture->levels & (uint16_t)(1U << level)) == 0U ||
        width > source_width || height > source_height ||
        xoffset > source_width - width || yoffset > source_height - height)
        return 0;
    level_width = texture->width >> level;
    level_height = texture->height >> level;
    if (level_width == 0U) level_width = 1U;
    if (level_height == 0U) level_height = 1U;
    if (texture->tiled) {
        if (source_width != level_width || source_height != level_height)
            return 0;
        backend_subimage_loss(texture, level, rgba, source_width, source_height, xoffset,
                              yoffset, width, height, texture_level_check(texture, 1U));
        /* Pinned, so that copying a tile cannot evict the texture itself. */
        ++texture->pin_count;
        backend_patch_tiles(backend, texture->id, level, rgba, source_width, source_height,
                            xoffset, yoffset, (uint32_t)xoffset + width,
                            (uint32_t)yoffset + height);
        --texture->pin_count;
        backend_touch_texture(backend, texture);
        return 1;
    }
    if (texture_level_resampled(texture, (uint8_t)level)) {
        uint32_t left, top, right, bottom, cy;

        /* The deeper stored levels repeat a 1x1 level: the upload writes them. */
        if (level >= MINIGL_RIX_MAX_LEVELS || (source_width == 1U && source_height == 1U))
            return 0;
        backend_subimage_loss(texture, level, rgba, source_width, source_height, xoffset,
                              yoffset, width, height,
                              texture->tileable ?
                              (uint8_t)(texture_level_check(texture, 1U) | RIX_COMBINE_ALPHA) :
                              RIX_COMBINE_ALPHA);
        if (texture->tileable) {
            ++texture->pin_count;
            backend_patch_tiles(backend, texture->id, level, rgba, source_width, source_height,
                                xoffset, yoffset, (uint32_t)xoffset + width,
                                (uint32_t)yoffset + height);
            --texture->pin_count;
        }
        /* The stored texels that read any of the changed ones, then the cells
         * of the stored level holding them: cell k holds the texels t with
         * t * 8 / size == k. */
        left = (uint32_t)xoffset * level_width / source_width;
        right = (((uint32_t)xoffset + width) * level_width + source_width - 1U) / source_width;
        top = (uint32_t)yoffset * level_height / source_height;
        bottom = (((uint32_t)yoffset + height) * level_height + source_height - 1U) /
                 source_height;
        left = left * 8U / level_width;
        right = (right - 1U) * 8U / level_width + 1U;
        top = top * 8U / level_height;
        bottom = (bottom - 1U) * 8U / level_height + 1U;
        if ((texture->dirty_levels & (1U << level)) == 0U)
            texture->dirty[level].cells = 0U;
        for (cy = top; cy < bottom; ++cy)
            texture->dirty[level].cells |=
                (uint64_t)(((1U << right) - 1U) & ~((1U << left) - 1U)) << (cy * 8U);
        texture->dirty_levels |= (uint16_t)(1U << level);
        backend_touch_texture(backend, texture);
        return 1;
    }
    if (source_width != level_width || source_height != level_height)
        return 0;
    if (level == 0U && texture->valid == 1U && !texture->tileable &&
        backend->platform.level_source && !texture->framebuffer_levels &&
        (texture->levels == 1U || (texture->dirty_levels & 1U))) {
        if (!(texture->dirty_levels & 1U)) {
            texture->dirty[0].rect = rect;
        } else if (!merge_rect(&texture->dirty[0].rect, rect)) {
            if (!backend_refresh_dirty(backend, &texture))
                return 0;
            texture->dirty[0].rect = rect;
        }
        texture->dirty_levels |= 1U;
        /* Draw eligibility depends on the new texels even before the
         * backend decides whether this draw will use the pages. */
        backend_subimage_loss(texture, level, rgba, source_width, source_height,
                              xoffset, yoffset, width, height, texture_level_check(texture, 1U));
        backend_touch_texture(backend, texture);
        return 1;
    }
    if (!backend_writable_texture(backend, &texture))
        return 0;
    offset = rix_texture_mip_offset(texture->width_log2, texture->height_log2,
                                    (uint8_t)level);
    if (offset == UINT32_MAX ||
        !backend_write_rect(backend, texture, offset, rgba, source_width, rect))
        return 0;
    /* Level 0 is judged like the others here: its RGB565 was chosen for the
     * opaque image it had, and this update may carry alpha. */
    backend_subimage_loss(texture, level, rgba, source_width, source_height, xoffset, yoffset,
                          width, height, texture_level_check(texture, 1U));
    /* A level of a tileable texture whose stored size is its own (a base
     * level of 257x128 is 128x64) is sampled from tiles too. */
    if (texture->tileable) {
        ++texture->pin_count;
        backend_patch_tiles(backend, texture->id, level, rgba, source_width, source_height,
                            xoffset, yoffset, (uint32_t)xoffset + width,
                            (uint32_t)yoffset + height);
        --texture->pin_count;
    }
    backend_touch_texture(backend, texture);
    return 1;
}

/* 1 when an R5G6B5 value widened to RGBA8 (field * 255 / max) is not what the
 * RGB565 unpacker makes of it (the high bits repeated): texture_input_loss on
 * the texel the CPU copy would hold. */
static int backend_565_is_lossy(uint32_t v)
{
    uint32_t r = v >> 11, g = (v >> 5) & 63U, b = v & 31U;

    return r * 255U / 31U != ((r << 3) | (r >> 2)) ||
           g * 255U / 63U != ((g << 2) | (g >> 4)) ||
           b * 255U / 31U != ((b << 3) | (b >> 2));
}

int minigl_rix_backend_write_565(MiniGLRixBackend *backend, uint32_t id, uint16_t xoffset,
                                 uint16_t yoffset, uint16_t width, uint16_t height,
                                 const uint8_t *source, size_t pitch)
{
    MiniGLRixTexture *texture;
    uint8_t *first;
    uint32_t x, y, level_width;
    uint8_t loss;

    if (backend == NULL || !backend->available || backend->error || source == NULL ||
        width == 0U || height == 0U)
        return 0;
    texture = backend_texture(backend, id);
    /* Level 0 alone, stored as defined: nothing else is made from the pages. */
    if (texture == NULL || texture->format != RIX_TEXTURE_RGB565 || texture->tiled ||
        texture->tileable || texture->levels != 1U || texture->framebuffer_levels != 0U ||
        texture_level_resampled(texture, 0U) || width > texture->width ||
        height > texture->height || xoffset > texture->width - width ||
        yoffset > texture->height - height)
        return 0;
    /* Bring the pages up to date before they become the only copy of the
     * new span. A full replacement discards the pending rectangle instead. */
    if (texture->dirty_levels && (width != texture->width || height != texture->height) &&
        !backend_refresh_dirty(backend, &texture))
        return 0;
    /* A recorded draw keeps the old pages; the copy takes what this update
     * leaves of them. */
    if (!backend_writable_texture(backend, &texture))
        return 0;
    level_width = texture->width;
    first = backend_texel_address(backend, texture, (uint32_t)yoffset * level_width + xoffset);
    loss = width == texture->width && height == texture->height ?
           0U : texture->level_input_loss[0];
    for (y = 0U; y < height; ++y) {
        const uint8_t *src = source + (size_t)y * pitch;
        uint8_t *dst = first + (size_t)y * level_width * 2U;

        if ((y & 63U) == 0U)
            rix_drv_progress();
        x = 0U;
#if defined(__ARM_NEON)
        for (; x + 8U <= width; x += 8U) {
            __builtin_prefetch(src + (size_t)x * 2U + 192U);
            vst1q_u8(dst + (size_t)x * 2U, vrev16q_u8(vld1q_u8(src + (size_t)x * 2U)));
        }
#endif
        for (; x < width; ++x) {
            dst[x * 2U] = src[x * 2U + 1U];
            dst[x * 2U + 1U] = src[x * 2U];
        }
        for (x = 0U; (loss & RIX_COMBINE_RGB) == 0U && x < width; ++x)
            if (backend_565_is_lossy(((uint32_t)src[x * 2U] << 8) | src[x * 2U + 1U]))
                loss |= RIX_COMBINE_RGB;
        /* Rows narrower than the level are ranges of their own. */
        if (width != level_width)
            backend_clean_texels(backend, dst, width);
    }
    if (width == level_width)
        backend_clean_texels(backend, first, (uint32_t)width * height);
    texture->dirty_levels = 0U;
    texture->level_input_loss[0] = loss;
    MINIGL_RIX_WORK(bytes_written, (size_t)width * height * 2U);
    minigl_profile_count(MGLP_N_RIX_UPLOADS, 1U);
    minigl_profile_count(MGLP_N_RIX_UPLOAD_BYTES, (uint32_t)width * height * 2U);
    backend_touch_texture(backend, texture);
    return 1;
}

int minigl_rix_backend_read_565(MiniGLRixBackend *backend, uint32_t id, uint16_t xoffset,
                                uint16_t yoffset, uint16_t width, uint16_t height,
                                uint32_t *rgba, size_t stride)
{
    /* The pages stay readable when the engine has been given up. */
    const MiniGLRixTexture *texture = backend != NULL ? backend_texture(backend, id) : NULL;
    const uint8_t *first;
    uint32_t x, y;

    if (texture == NULL || rgba == NULL || width > texture->width || height > texture->height ||
        xoffset > texture->width - width || yoffset > texture->height - height)
        return 0;
    first = backend_texel_address(backend, texture,
                                  (uint32_t)yoffset * texture->width + xoffset);
    for (y = 0U; y < height; ++y) {
        const uint8_t *src = first + (size_t)y * texture->width * 2U;
        uint32_t *dst = rgba + (size_t)y * stride;

        if ((y & 63U) == 0U)
            rix_drv_progress();
        x = 0U;
#if defined(__ARM_NEON)
        for (; x + 8U <= width; x += 8U)
            rix_texture_expand_565x8(dst + x,
                                     vreinterpretq_u16_u8(vld1q_u8(src + (size_t)x * 2U)));
#endif
        for (; x < width; ++x)
            dst[x] = rix_texture_expand_565((uint32_t)src[x * 2U] |
                                            ((uint32_t)src[x * 2U + 1U] << 8));
    }
    return 1;
}

int minigl_rix_backend_subimage_texture(MiniGLRixBackend *backend, uint32_t id,
                                        uint16_t level, uint16_t xoffset,
                                        uint16_t yoffset, uint16_t width,
                                        uint16_t height, const uint32_t *rgba,
                                        uint16_t source_width,
                                        uint16_t source_height)
{
    return backend != NULL &&
           backend_subimage(backend, backend_texture(backend, id), level, xoffset, yoffset,
                            width, height, rgba, source_width, source_height);
}

int minigl_rix_backend_subimage_face(MiniGLRixBackend *backend, uint32_t id,
                                     uint8_t face, uint16_t level, uint16_t xoffset,
                                     uint16_t yoffset, uint16_t width,
                                     uint16_t height, const uint32_t *rgba,
                                     uint16_t source_width, uint16_t source_height)
{
    return backend != NULL &&
           backend_subimage(backend, backend_texture_face(backend, id, face), level,
                            xoffset, yoffset, width, height, rgba, source_width,
                            source_height);
}

static void backend_release_buffer(MiniGLRixBackend *backend, uint8_t index)
{
    size_t texture_index;

    for (texture_index = 0U; texture_index < MINIGL_RIX_MAX_TEXTURES; ++texture_index) {
        MiniGLRixTexture *texture = &backend->textures[texture_index];

        if (backend->pending_pins[index][texture_index] != 0U &&
            texture->valid && texture->pin_count != 0U) {
            --texture->pin_count;
            if (texture->pin_count == 0U) {
                texture->last_used_fence = 0U;
                if (texture->deleted)
                    backend_release_texture(backend, texture);
            }
        }
        backend->pending_pins[index][texture_index] = 0U;
    }
    backend->pending_color_address[index] = 0U;
    backend->pending_stencil_address[index] = 0U;
    backend->pending_stencil_owner[index] = 0U;
}

#if RIX_PS_DIAGNOSTICS
static void backend_log_ps_diagnostics(void)
{
    const uint32_t afi = MINIGL_RIX_AFI_BASE;
    const uint32_t dmac = MINIGL_RIX_DMAC_BASE;
    const uint32_t channel = MINIGL_RIX_DMAC_CHANNEL;

    RIX_LOG("[RasterIX] diag afi3-r=%08lx/%08lx/%08lx/%08lx/%08lx afi3-w=%08lx/%08lx/%08lx/%08lx/%08lx\r\n",
            (unsigned long)Xil_In32(afi + RIX_AFI_RD_CTRL),
            (unsigned long)Xil_In32(afi + RIX_AFI_RD_ISSUING_CAP),
            (unsigned long)Xil_In32(afi + RIX_AFI_RD_QOS),
            (unsigned long)Xil_In32(afi + RIX_AFI_RD_DATAFIFO_LEVEL),
            (unsigned long)Xil_In32(afi + RIX_AFI_RD_DEBUG),
            (unsigned long)Xil_In32(afi + RIX_AFI_WR_CTRL),
            (unsigned long)Xil_In32(afi + RIX_AFI_WR_ISSUING_CAP),
            (unsigned long)Xil_In32(afi + RIX_AFI_WR_QOS),
            (unsigned long)Xil_In32(afi + RIX_AFI_WR_DATAFIFO_LEVEL),
            (unsigned long)Xil_In32(afi + RIX_AFI_WR_DEBUG));
    RIX_LOG("[RasterIX] diag pl330 ds=%08lx fsrc=%08lx dbg=%08lx ch%lu csr=%08lx cpc=%08lx ftr=%08lx sar=%08lx dar=%08lx ccr=%08lx\r\n",
            (unsigned long)Xil_In32(dmac + MINIGL_RIX_DMAC_DS),
            (unsigned long)Xil_In32(dmac + MINIGL_RIX_DMAC_FSRC),
            (unsigned long)Xil_In32(dmac + MINIGL_RIX_DMAC_DBGSTATUS),
            (unsigned long)channel,
            (unsigned long)Xil_In32(dmac + MINIGL_RIX_DMAC_CSR(channel)),
            (unsigned long)Xil_In32(dmac + MINIGL_RIX_DMAC_CPC(channel)),
            (unsigned long)Xil_In32(dmac + MINIGL_RIX_DMAC_FTR(channel)),
            (unsigned long)Xil_In32(dmac + MINIGL_RIX_DMAC_SAR(channel)),
            (unsigned long)Xil_In32(dmac + MINIGL_RIX_DMAC_DAR(channel)),
            (unsigned long)Xil_In32(dmac + MINIGL_RIX_DMAC_CCR(channel)));
}
#endif

/* One snapshot per backend failure: the EF CSR map, the command FIFO's
 * readable registers (TDFD/TLF/TDFR are write-only), the transport of the
 * last packet, the failed buffer and, on hardware, AFI3 and the PL330. */
static void backend_log_diagnostics(MiniGLRixBackend *backend, uint8_t index)
{
    const MiniGLRixPlatform *platform = &backend->platform;
    const struct rix_drv *driver = &backend->driver;
    uint32_t words[16] = { 0U };
    uint32_t command_words = backend->submitted_command_words[index];
    size_t word_count = command_words < 16U ? command_words : 16U;
    const uint8_t *buffer = platform->command_buffer[index];

    RIX_LOG("[RasterIX] diag csr id=%08lx ver=%08lx ctl=%08lx st=%08lx stream=%08lx resp=%08lx\r\n",
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_IDENTITY),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_VERSION),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_CONTROL),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_STATUS),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_DBG_STREAM),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_DBG_RESPONSE));
    RIX_LOG("[RasterIX] diag mem aw=%lu w=%lu b=%lu ar=%lu r=%lu last_ar=%08lx arid=%02lx\r\n",
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_DBG_AW),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_DBG_W),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_DBG_B),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_DBG_AR),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_DBG_R),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_DBG_LAST_AR),
            (unsigned long)platform->csr_read(platform->context, RIX_DRV_CSR_DBG_LAST_ARID));
    RIX_LOG("[RasterIX] diag fifo isr=%08lx ier=%08lx tdfv=%lu last=%s/%lu bytes packets=%lu dma=%lu transport=%s\r\n",
            (unsigned long)platform->fifo_read(platform->context, RIX_DRV_FIFO_ISR),
            (unsigned long)platform->fifo_read(platform->context, RIX_DRV_FIFO_IER),
            (unsigned long)platform->fifo_read(platform->context, RIX_DRV_FIFO_TDFV),
            driver->last_packet_dma ? "dma" : "mmio",
            (unsigned long)driver->last_packet_bytes, (unsigned long)driver->packets,
            (unsigned long)driver->dma_packets,
            driver->dma_stream != NULL ? "dma" : "mmio");
    if (buffer != NULL && word_count != 0U) {
        if (platform->cache_invalidate != NULL)
            platform->cache_invalidate(platform->context, (uintptr_t)buffer,
                                       word_count * sizeof(words[0]));
        memcpy(words, buffer, word_count * sizeof(words[0]));
    }
    RIX_LOG("[RasterIX] diag cmd=%08lx/%lu color=%08lx depth=%08lx tex=%08lx white=%08lx\r\n",
            (unsigned long)platform->command_address[index],
            (unsigned long)command_words, (unsigned long)backend->color_address,
            (unsigned long)backend->depth_address,
            (unsigned long)platform->texture_address,
            (unsigned long)platform->white_texture_address);
    RIX_LOG("[RasterIX] diag words=%08lx/%08lx/%08lx/%08lx %08lx/%08lx/%08lx/%08lx\r\n",
            (unsigned long)words[0], (unsigned long)words[1], (unsigned long)words[2],
            (unsigned long)words[3], (unsigned long)words[4], (unsigned long)words[5],
            (unsigned long)words[6], (unsigned long)words[7]);
    RIX_LOG("[RasterIX] diag words=%08lx/%08lx/%08lx/%08lx %08lx/%08lx/%08lx/%08lx\r\n",
            (unsigned long)words[8], (unsigned long)words[9], (unsigned long)words[10],
            (unsigned long)words[11], (unsigned long)words[12], (unsigned long)words[13],
            (unsigned long)words[14], (unsigned long)words[15]);
#if RIX_PS_DIAGNOSTICS
    backend_log_ps_diagnostics();
#endif
}

static void backend_report_error(MiniGLRixBackend *backend)
{
    if (!backend->error_report_pending)
        return;
    backend->error_report_pending = 0U;
    RIX_LOG("[RasterIX] backend disabled: %s error %d (status=0x%08lx err_status=0x%08lx err_addr=0x%08lx)\r\n",
            backend->error_operation, (int)backend->error_result,
            (unsigned long)backend->driver.last_status,
            (unsigned long)backend->driver.last_error_status,
            (unsigned long)backend->driver.last_error_address);
    backend_log_diagnostics(backend, (uint8_t)backend->error_buffer_index);
}

/* Drops the held direct packet without submitting it.  The slot is only
 * freed while it is still ours: a submission that already moved it on
 * (queued, feeding) keeps its state. */
static void backend_release_packet(MiniGLRixBackend *backend)
{
    if (backend->packet_held &&
        backend->ring_state[backend->packet_buffer] == MINIGL_RIX_RING_BUILDING)
        backend->ring_state[backend->packet_buffer] = MINIGL_RIX_RING_FREE;
    backend->packet_held = 0U;
    backend->packet_ops = 0U;
}

static void backend_disable_now(MiniGLRixBackend *backend, const char *operation,
                                int result, uint8_t buffer_index, int defer_report)
{
    if (backend->error)
        return;
    backend->error = 1U;
    backend->error_operation = operation;
    backend->error_result = (uint32_t)result;
    backend->error_buffer_index = buffer_index;
    backend->error_report_pending = 1U;
    backend->collecting = 0U;
    backend->frame_active = 0U;
    backend->triangle_count = 0U;
    backend->op_count = 0U;
    backend_release_packet(backend);
    backend->surface_rgb565 = 0U;
    if (!defer_report)
        backend_report_error(backend);
}

static void backend_disable(MiniGLRixBackend *backend, const char *operation,
                            int result, uint8_t buffer_index)
{
    backend_disable_now(backend, operation, result, buffer_index, 0);
}

static void backend_disable_feed(MiniGLRixBackend *backend, const char *operation,
                                 int result, uint8_t buffer_index)
{
    backend_disable_now(backend, operation, result, buffer_index, 1);
}

static volatile uint16_t *backend_fence_pixel(MiniGLRixBackend *backend, uint8_t index)
{
    return (volatile uint16_t *)(backend->platform.command_buffer[index] +
                                 backend->platform.command_capacity -
                                 MINIGL_RIX_TEXTURE_PAGE_BYTES);
}

/* The renderer's one-pixel fence goes through the colour write port. */
static inline uint16_t backend_fence_memory(const MiniGLRixBackend *backend,
                                             uint16_t value)
{
    return backend->driver.color_byte_swap ? __builtin_bswap16(value) : value;
}
static void backend_publish_fence(MiniGLRixBackend *backend, uint8_t index,
                                  uint32_t sequence)
{
    if (backend->platform.publish_fence != NULL)
        backend->platform.publish_fence(
            backend->platform.context,
            backend->platform.command_address[index] +
                backend->platform.command_capacity -
                MINIGL_RIX_TEXTURE_PAGE_BYTES,
            backend_fence_memory(backend, (uint16_t)sequence));
}
static uint8_t backend_buffer_count(const MiniGLRixBackend *backend);
static void backend_retire_published_fence(MiniGLRixBackend *backend)
{
    if (backend->platform.publish_fence != NULL)
        backend->platform.publish_fence(backend->platform.context, 0U, 0U);
}

static void backend_retire_fence_if_complete(MiniGLRixBackend *backend)
{
    uint8_t index;

    for (index = 0U; index < backend_buffer_count(backend); ++index) {
        if (!backend->pending[index])
            continue;
        if (!backend->platform.async_feed ||
            backend->ring_state[index] == MINIGL_RIX_RING_FEEDING ||
            backend->ring_state[index] == MINIGL_RIX_RING_RENDERING)
            return;
    }
    backend_retire_published_fence(backend);
}

static void backend_record_owners(MiniGLRixBackend *backend, uint8_t index)
{
    backend->pending_stencil_address[index] = backend->stencil_address;
    if (backend->platform.owner_for_address == NULL)
        return;
    backend->pending_command_owner[index] = backend->platform.owner_for_address(
        backend->platform.context, backend->platform.command_address[index]);
    backend->pending_color_owner[index] = backend->platform.owner_for_address(
        backend->platform.context, backend->color_address);
    backend->pending_depth_owner[index] = backend->platform.owner_for_address(
        backend->platform.context, backend->depth_address);
    if (backend->stencil_address != 0U)
        backend->pending_stencil_owner[index] = backend->platform.owner_for_address(
            backend->platform.context, backend->stencil_address);
}

static void backend_record_sync_submission(MiniGLRixBackend *backend,
                                           uint8_t index, uint16_t fence)
{
    backend->pending_fence[index] = fence;
    backend_record_owners(backend, index);
    backend->pending[index] = 1U;
    memcpy(backend->pending_pins[index], backend->recorded_pins,
           sizeof(backend->pending_pins[index]));
    memset(backend->recorded_pins, 0, sizeof(backend->recorded_pins));
    backend->next_buffer = (uint8_t)((index + 1U) % backend_buffer_count(backend));
    backend->surface_rgb565 = 1U;
    backend_publish_fence(backend, index, fence);
}


static int backend_wait_fence(MiniGLRixBackend *backend, uint8_t index,
                              uint16_t value)
{
    volatile uint16_t *pixel = backend_fence_pixel(backend, index);
    uint32_t attempt = 0U;
    value = backend_fence_memory(backend, value);

    for (;;) {
        if (backend->platform.cache_invalidate != NULL)
            backend->platform.cache_invalidate(backend->platform.context,
                                               (uintptr_t)pixel, sizeof(*pixel));
        if (*pixel == value)
            return 1;
        if (attempt++ >= RIX_TIMEOUT)
            return 0;
    }
}

static int backend_wait_buffer_now(MiniGLRixBackend *backend, uint8_t index)
{
    int result;

    if (backend->error)
        return 0;
    if (!backend->pending[index])
        return 1;
    if (!backend_wait_fence(backend, index, (uint16_t)backend->pending_fence[index])) {
        backend_disable(backend, "fence", RIX_DRV_TIMEOUT, index);
        return 0;
    }
    result = rix_drv_poll(&backend->driver, RIX_TIMEOUT);
    if (result != RIX_DRV_OK) {
        backend_disable(backend, "poll", result, index);
        return 0;
    }
    backend->pending[index] = 0U;
    backend->pending_fence[index] = 0U;
    backend->submitted_command_words[index] = 0U;
    backend_release_buffer(backend, index);
    backend_retire_fence_if_complete(backend);
    return 1;
}

static int backend_wait_buffer(MiniGLRixBackend *backend, uint8_t index)
{
    int ok;

    if (!backend->pending[index])
        return backend->error ? 0 : 1;
    minigl_profile_push(MGLP_FENCE);
    ok = backend_wait_buffer_now(backend, index);
    minigl_profile_pop();
    return ok;
}

static int backend_emit_stencil(RixCmdWriter *writer,
                                const ZZ9KMiniGLStencilState *state)
{
    const RixStencilState stencil = {
        .func = state->func, .fail = state->fail, .zfail = state->zfail,
        .zpass = state->zpass, .read_mask = state->read_mask, .ref = state->ref,
        .clear = state->clear, .write_mask = state->write_mask
    };

    return rix_cmd_stencil_state(writer, &stencil);
}

static int backend_emit_state(MiniGLRixBackend *backend, RixCmdWriter *writer,
                              const MiniGLRixRecordedOp *op, unsigned int pass,
                              int emit_texenv)
{
    ZZ9KMiniGLPacketSetState state = op->state;
    RixFragmentState fragment;
    RixTexEnvState environment;
    RixTextureState texture;
    RixTextureLodState lod;
    MiniGLRixTexture sampled;
    const MiniGLRixTexture *image;
    uint32_t features;
    uint32_t pages[MINIGL_RIX_TEXTURE_PAGES];
    size_t page_count;
    size_t page_index;
    uint16_t slot;

    /* Only the first page word is read when the page list stays empty; the
     * rest is written before it is used. */
    pages[0] = 0U;
    state.enabled_flags &= ~ZZ9K_MGL_STATE_TEXTURE_2D_1;
    /* The passes below that blend add. Their draws do not blend, so the
     * equation the application left set does not apply to them. */
    if (op->two_pass)
        state.blend_equation = GL_FUNC_ADD;
    /* A fogged lightmap draw is f * C0 * C1 + (1 - f) * F for the fog factor
     * f and the fog colour F.  Pass 0 fogs unit 0's result toward black, pass
     * 1 multiplies by unit 1 without fog, and pass 2 adds black fogged toward
     * F, from pass 0's triangles. */
    if (op->fogged) {
        if (pass == 0U)
            state.fog_color &= 0xffU;
        else if (pass == 1U)
            state.enabled_flags &= ~ZZ9K_MGL_STATE_FOG;
    }
    if (op->secondary_first) {
        /* Pass 1 runs before pass 0 on each triangle (backend_emit_ops): the
         * secondary colour as the vertex colour, with no texture, no blend
         * and no depth write. Pass 0, the draw itself, adds to it with
         * ONE, ONE. Both test the draw's own function against the same stored
         * depth, since only pass 0 writes it, so they meet the same
         * fragments: this is the order for a function that EQUAL cannot
         * follow (backend_secondary_first). */
        if (pass != 0U) {
            state.enabled_flags &= ~(ZZ9K_MGL_STATE_DEPTH_WRITE |
                                     ZZ9K_MGL_STATE_TEXTURE_2D_0);
            state.gl13_flags = 0U;
            state.tex_env_mode[0] = GL_REPLACE;
        } else {
            state.enabled_flags |= ZZ9K_MGL_STATE_BLEND;
            state.blend_src = state.blend_dst = ZZ9K_MGL_WIRE_ONE;
            state.blend_src_alpha = state.blend_dst_alpha = ZZ9K_MGL_WIRE_ONE;
        }
    } else if (pass != 0U && op->secondary) {
        /* The secondary colour added to the first pass: the same triangles
         * with it as the vertex colour, no texture, ONE, ONE (the blender
         * saturates), the colour mask of the draw and no depth write. A draw
         * that writes depth with LEQUAL, GEQUAL, EQUAL or ALWAYS gets EQUAL,
         * which meets exactly the fragments the first pass wrote. One that
         * writes no depth repeats its own function, which the first pass left
         * unchanged, and a draw without a depth test stays without. */
        if ((state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_TEST) != 0U &&
            (state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_WRITE) != 0U)
            state.depth_func = ZZ9K_MGL_WIRE_EQUAL;
        state.enabled_flags |= ZZ9K_MGL_STATE_BLEND;
        state.enabled_flags &= ~(ZZ9K_MGL_STATE_DEPTH_WRITE | ZZ9K_MGL_STATE_ALPHA_TEST |
                                 ZZ9K_MGL_STATE_TEXTURE_2D_0);
        state.blend_src = state.blend_dst = ZZ9K_MGL_WIRE_ONE;
        state.blend_src_alpha = state.blend_dst_alpha = ZZ9K_MGL_WIRE_ONE;
        state.gl13_flags = 0U;
        state.tex_env_mode[0] = GL_REPLACE;
    } else if (pass == 2U) {
        state.enabled_flags |= ZZ9K_MGL_STATE_BLEND;
        state.enabled_flags &= ~(ZZ9K_MGL_STATE_DEPTH_WRITE | ZZ9K_MGL_STATE_TEXTURE_2D_0);
        state.depth_func = ZZ9K_MGL_WIRE_EQUAL;
        state.blend_src = state.blend_dst = ZZ9K_MGL_WIRE_ONE;
        state.gl13_flags = 0U;
        state.tex_env_mode[0] = GL_REPLACE;
        state.tex_env_color[0] = 0xffU;
    } else if (pass != 0U) {
        state.enabled_flags |= ZZ9K_MGL_STATE_TEXTURE_2D_0 |
                               ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_BLEND;
        state.enabled_flags &= ~(ZZ9K_MGL_STATE_DEPTH_WRITE |
                                 ZZ9K_MGL_STATE_ALPHA_TEST);
        state.depth_func = ZZ9K_MGL_WIRE_EQUAL;
        state.blend_src = ZZ9K_MGL_WIRE_DST_COLOR;
        state.blend_dst = ZZ9K_MGL_WIRE_ZERO;
        state.tex_env_mode[0] = GL_REPLACE;
        state.tex_env_color[0] = state.tex_env_color[1];
    }
    slot = pass == 0U ? op->texture_slot : op->texture1_slot;
    if ((state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) == 0U ||
        slot == UINT16_MAX)
        state.enabled_flags &= ~ZZ9K_MGL_STATE_TEXTURE_2D_0;
    if (!backend_maps_state(&state, &fragment, &environment, &features))
        return 0;
    if (pass == 2U)
        environment.src_rgb[0] = RIX_TEXSRC_CONSTANT;
    /* RasterIX gates depth writes separately from the comparison. GL draws
     * need both enabled, but a depth clear uses the write mask alone. */
    if (op->type == MINIGL_RIX_OP_DRAW) {
        if ((features & RIX_FEATURE_DEPTH) == 0U)
            fragment.depth_mask = 0U;
    } else {
        features &= ~RIX_FEATURE_FOG;
    }
    if (backend->stencil_address != 0U) {
        /* The target has no alpha channel; an alpha-only mask must not
         * turn either RGB565 byte strobe on. */
        fragment.color_mask_a = (state.color_mask & 7U) != 0U;
    }
    memset(&texture, 0, sizeof(texture));
    memset(&lod, 0, sizeof(lod));
    if ((state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) != 0U) {
        image = backend_recorded_texture(backend, op, pass);
        if (image == NULL)
            return 0;
        sampled = *image;
        /* This op already passed the sampler gate at record time. A later
         * parameter or level command cannot invalidate its recorded sampler:
         * the LOD controls and the level properties they were judged by are
         * not looked at again, only that the levels it needs are resident. */
        sampled.gl13_sampler = 0U;
        memset(&sampled.lod, 0, sizeof(sampled.lod));
        sampled.levels_resampled = 0U;
        if (pass == 0U) {
            sampled.min_filter = op->min_filter;
            sampled.mag_filter = op->mag_filter;
            sampled.wrap_s = op->wrap_s;
            sampled.wrap_t = op->wrap_t;
        } else {
            sampled.min_filter = op->texture1_min_filter;
            sampled.mag_filter = op->texture1_mag_filter;
            sampled.wrap_s = op->texture1_wrap_s;
            sampled.wrap_t = op->texture1_wrap_t;
        }
        if (!texture_filter_supported(backend, &sampled) ||
            (sampled.levels & op->levels_needed[pass]) != op->levels_needed[pass])
            return 0;
        lod = op->lod[pass];
        texture.width_log2 = sampled.width_log2;
        texture.height_log2 = sampled.height_log2;
        texture.pixel_format = sampled.format;
        /* GL_REPLACE with an RGB or LUMINANCE texture keeps the fragment
         * alpha on the CPU (texture_env, ext_classic); the texture is stored
         * RGB565 or LA88 and reads alpha 1, so the mapping that takes alpha
         * from the texture would write 1.  The alpha function of the classic
         * environment is separate from the colour one, so it takes the
         * primary colour, as with no texture.  An ALPHA texture under
         * REPLACE, BLEND or ADD takes its colour from the primary colour in
         * the same way.  Pass 1 of a lightmap draw is not the unit's
         * environment but the unit 1 modulation done by blending: the blend
         * multiplies the destination by this pass's colour and alpha, which
         * must stay the texture's. */
        if (pass == 0U && backend_replace_keeps_alpha(state.tex_env_mode[0], &sampled))
            environment.src_alpha[0] = RIX_TEXSRC_PRIMARY_COLOR;
        if (pass == 0U && backend_alpha_keeps_colour(state.tex_env_mode[0], &sampled)) {
            environment.combine_rgb = RIX_TEX_REPLACE;
            environment.src_rgb[0] = RIX_TEXSRC_PRIMARY_COLOR;
            environment.operand_rgb[0] = RIX_TEXOP_SRC_COLOR;
        }
        /* GL_MIRRORED_REPEAT wraps (clamp off, mirror on) and
         * GL_CLAMP_TO_BORDER clamps (clamp on, border on) set their bits
         * only past texture_filter_supported, which admits them solely on
         * an image reporting the WRAP capability. */
        texture.clamp_s = sampled.wrap_s != GL_REPEAT && sampled.wrap_s != GL_MIRRORED_REPEAT;
        texture.clamp_t = sampled.wrap_t != GL_REPEAT && sampled.wrap_t != GL_MIRRORED_REPEAT;
        texture.mirror_s = sampled.wrap_s == GL_MIRRORED_REPEAT;
        texture.mirror_t = sampled.wrap_t == GL_MIRRORED_REPEAT;
        texture.border_s = sampled.wrap_s == GL_CLAMP_TO_BORDER;
        texture.border_t = sampled.wrap_t == GL_CLAMP_TO_BORDER;
        texture.mag_linear = sampled.mag_filter == GL_LINEAR;
        texture.min_linear = mip_filter(sampled.min_filter);
        page_count = sampled.page_count;
        for (page_index = 0U; page_index < page_count; ++page_index)
            pages[page_index] = (uint32_t)(backend->platform.texture_address +
                (size_t)(sampled.first_page + page_index) * MINIGL_RIX_TEXTURE_PAGE_BYTES);
    } else {
        texture.width_log2 = 3U;
        texture.height_log2 = 3U;
        texture.clamp_s = 1U;
        texture.clamp_t = 1U;
        texture.pixel_format = RIX_TEXTURE_RGB565;
        pages[0] = (uint32_t)backend->platform.white_texture_address;
        page_count = 1U;
    }
    minigl_profile_count(MGLP_N_RIX_STATES, 1U);
    minigl_profile_count(MGLP_N_RIX_PAGE_WORDS, (uint32_t)page_count);
    return pages[0] != 0U && rix_cmd_feature_enable(writer, features) &&
           rix_cmd_fragment_state(writer, &fragment) &&
           ((features & RIX_FEATURE_STENCIL) == 0U ||
            backend_emit_stencil(writer, &state.stencil)) &&
           backend_emit_fog(writer, backend, op, &state, pass == 2U) &&
           rix_cmd_texture_state(writer, 0U, &texture) &&
           (!backend_lod_capable(backend) || rix_cmd_texture_lod(writer, 0U, &lod)) &&
           (!emit_texenv ||
            ((state.tex_env_mode[0] == MW_GL_COMBINE &&
              (state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) != 0U ?
              rix_cmd_register(writer, RIX_REG_TMU0_TEX_ENV,
                               state.rix_combine_word & ~RIX_COMBINE_VALID) :
              rix_cmd_tex_env(writer, 0U, &environment)) &&
             rix_cmd_tex_env_color(writer, 0U, state.tex_env_color[0]) &&
             /* The extension register keeps its value between draws, so
              * every environment rewrites it, zero for the classic ones. */
             (!backend_combine_capable(backend) ||
              rix_cmd_tex_env_ext(writer, 0U,
                                  state.tex_env_mode[0] == MW_GL_COMBINE &&
                                  (state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) != 0U ?
                                  state.rix_combine_ext : 0U)))) &&
           rix_cmd_texture_pages(writer, 0U, pages, page_count);
}

static uint32_t backend_fence_rgba(uint16_t value)
{
    uint32_t red = (value >> 11U) & 31U;
    uint32_t green = (value >> 5U) & 63U;
    uint32_t blue = value & 31U;

    return (((red << 3U) | (red >> 2U)) << 24U) |
           (((green << 2U) | (green >> 4U)) << 16U) |
           (((blue << 3U) | (blue >> 2U)) << 8U) | 0xffU;
}

static int backend_emit_fence(MiniGLRixBackend *backend, RixCmdWriter *writer,
                              uint8_t index, uint16_t value)
{
    RixFragmentState fragment;
    uint32_t address = (uint32_t)(backend->platform.command_address[index] +
                                  backend->platform.command_capacity -
                                  MINIGL_RIX_TEXTURE_PAGE_BYTES);

    memset(&fragment, 0, sizeof(fragment));
    fragment.color_mask_r = fragment.color_mask_g = 1U;
    fragment.color_mask_b = fragment.color_mask_a = 1U;
    return (address & (MINIGL_RIX_TEXTURE_PAGE_BYTES - 1U)) == 0U &&
           rix_cmd_feature_enable(writer, 0U) &&
           rix_cmd_fragment_state(writer, &fragment) &&
           rix_cmd_resolution(writer, 64U, 1U) &&
           rix_cmd_buffer_address(writer, RIX_REG_COLOR_BUFFER_ADDR, address) &&
           rix_cmd_clear_color(writer, backend_fence_rgba(value)) &&
           rix_cmd_framebuffer(writer, RIX_FRAMEBUFFER_MEMSET |
                               RIX_FRAMEBUFFER_COLOR, 1U);
}

static uint8_t backend_buffer_count(const MiniGLRixBackend *backend)
{
    return backend->command_buffer_count != 0U ? backend->command_buffer_count :
           MINIGL_RIX_SYNC_COMMAND_BUFFERS;
}

static void backend_end_async_wait(MiniGLRixBackend *backend)
{
    backend->wait_active = 0U;
    backend->wait_started_us = 0U;
    backend->wait_last_dump_us = 0U;
}

static void backend_log_async_wait(MiniGLRixBackend *backend)
{
    uint8_t index;
    uint32_t status = backend->platform.csr_read ?
        backend->platform.csr_read(backend->platform.context, RIX_DRV_CSR_STATUS) :
        backend->driver.last_status;
    uint32_t vacancy = backend->platform.fifo_read ?
        backend->platform.fifo_read(backend->platform.context, RIX_DRV_FIFO_TDFV) : 0U;
    uint32_t reads = RIX_DRV_STATUS_READS(status);

    RIX_LOG("[RasterIX] wait watchdog reason=%u feed=%u/%lu next=%lu status=%08lx tdfv=%lu reads=%lu error=%u\r\n",
            (unsigned)backend->wait_watchdog_reason, (unsigned)backend->feed_buffer,
            (unsigned long)backend->feed.command_offset,
            (unsigned long)backend->next_feed_sequence, (unsigned long)status,
            (unsigned long)vacancy, (unsigned long)reads, (unsigned)backend->error);
    for (index = 0U; index < backend_buffer_count(backend); ++index) {
        volatile uint16_t *pixel = backend_fence_pixel(backend, index);
        uint16_t live;

        if (backend->platform.cache_invalidate != NULL) {
            backend->platform.cache_invalidate(backend->platform.context,
                                               (uintptr_t)pixel, sizeof(*pixel));
            ++backend->cache_invalidates;
        }
        live = backend_fence_memory(backend, *pixel);
        RIX_LOG("[RasterIX] wait ring[%u]=%u seq=%lu fence=%u/%u\r\n",
                (unsigned)index, (unsigned)backend->ring_state[index],
                (unsigned long)backend->submission_sequence[index],
                (unsigned)backend->pending_fence[index], (unsigned)live);
    }
}

static int backend_watch_async_wait(MiniGLRixBackend *backend,
                                    MiniGLProfileFeedWait reason)
{
    uint64_t now = minigl_platform_time_us();
    uint64_t elapsed;

    if (!backend->wait_active) {
        backend->wait_active = 1U;
        backend->wait_watchdog_reason = (uint8_t)reason;
        backend->wait_started_us = now;
        backend->wait_last_dump_us = 0U;
        return 1;
    }
    elapsed = now - backend->wait_started_us;
    if (elapsed >= RIX_ASYNC_WAIT_LOG_US &&
        (backend->wait_last_dump_us == 0U ||
         now - backend->wait_last_dump_us >= RIX_ASYNC_WAIT_LOG_US)) {
        backend_log_async_wait(backend);
        backend->wait_last_dump_us = now;
    }
    if (elapsed < RIX_ASYNC_WAIT_TIMEOUT_US)
        return 1;
    RIX_LOG("[RasterIX] wait watchdog disabling after %lu us\r\n",
            (unsigned long)elapsed);
    backend_disable(backend, "async wait watchdog", RIX_DRV_TIMEOUT,
                    backend->feed.active ? backend->feed_buffer : 0U);
    return 0;
}

static uint32_t backend_queued_count(const MiniGLRixBackend *backend)
{
    uint8_t index;
    uint32_t queued = 0U;

    for (index = 0U; index < backend_buffer_count(backend); ++index)
        if (backend->ring_state[index] != MINIGL_RIX_RING_FREE &&
            backend->ring_state[index] != MINIGL_RIX_RING_BUILDING)
            ++queued;
    return queued;
}

static int backend_target_pending(const MiniGLRixBackend *backend, uintptr_t address)
{
    uint8_t index;

    for (index = 0U; index < backend_buffer_count(backend); ++index)
        if (backend->ring_state[index] != MINIGL_RIX_RING_FREE &&
            (backend->pending_color_address[index] == (uint32_t)address ||
             (address != 0U &&
              backend->pending_stencil_address[index] == (uint32_t)address)))
            return 1;
    return 0;
}

/* Ring entries execute in submission order.  An entry's fence proves that
 * RasterIX parsed past its commands, not that the pixels they produced have
 * left the write path.  An entry therefore retires once the fence of a later
 * entry has landed too (that entry's commands went through the same pipeline
 * afterwards), or once the engine is idle with no access outstanding.
 * Returns 1 when no entry is left rendering. */
static int backend_retire_async(MiniGLRixBackend *backend)
{
    uint8_t order[MINIGL_RIX_COMMAND_BUFFERS];
    uint8_t count = 0U;
    uint8_t landed;
    uint8_t retire;
    uint8_t index;

    for (index = 0U; index < backend_buffer_count(backend); ++index) {
        uint32_t age;
        uint8_t slot;

        if (backend->ring_state[index] != MINIGL_RIX_RING_RENDERING)
            continue;
        age = backend->next_feed_sequence - backend->submission_sequence[index];
        for (slot = count; slot != 0U &&
             backend->next_feed_sequence -
                 backend->submission_sequence[order[slot - 1U]] < age; --slot)
            order[slot] = order[slot - 1U];
        order[slot] = index;
        ++count;
    }
    for (landed = 0U; landed < count; ++landed) {
        volatile uint16_t *pixel = backend_fence_pixel(backend, order[landed]);

        if (backend->platform.cache_invalidate != NULL) {
            backend->platform.cache_invalidate(backend->platform.context,
                                               (uintptr_t)pixel, sizeof(*pixel));
            ++backend->cache_invalidates;
        }
        if (backend_fence_memory(backend, *pixel) != backend->pending_fence[order[landed]])
            break;
    }
    if (landed == 0U)
        return count == 0U;
    retire = (uint8_t)(landed - 1U);
    if (rix_drv_poll(&backend->driver, 0U) == RIX_DRV_OK)
        retire = landed;
    for (index = 0U; index < retire; ++index) {
        uint8_t entry = order[index];

        backend->ring_state[entry] = MINIGL_RIX_RING_FREE;
        backend->pending[entry] = 0U;
        backend->pending_fence[entry] = 0U;
        backend->submitted_command_words[entry] = 0U;
        backend_release_buffer(backend, entry);
    }
    if (retire != 0U)
        backend_retire_fence_if_complete(backend);
    return retire == count;
}

static int backend_feed_step(MiniGLRixBackend *backend, uint32_t source)
{
    uint8_t index;
    uint32_t committed;
    int result;

    if (!backend->feed.active) {
        for (index = 0U; index < backend_buffer_count(backend); ++index)
            if (backend->ring_state[index] == MINIGL_RIX_RING_QUEUED &&
                backend->submission_sequence[index] == backend->next_feed_sequence)
                break;
        if (index == backend_buffer_count(backend)) {
            for (index = 0U; index < backend_buffer_count(backend); ++index)
                if (backend->ring_state[index] == MINIGL_RIX_RING_QUEUED)
                    break;
            if (index != backend_buffer_count(backend)) {
                backend_disable_feed(backend, "feed sequence", RIX_DRV_BAD_ARGUMENT,
                                    index);
                return RIX_DRV_FEED_ERROR;
            }
            return RIX_DRV_FEED_DONE;
        }
        backend->feed_buffer = index;
        if (backend->entry_owner_generation[index] != backend->platform.owner_generation) {
            backend_disable_feed(backend, "stale feed entry", RIX_DRV_BAD_ARGUMENT, index);
            return RIX_DRV_FEED_ERROR;
        }
        if (rix_drv_feed_begin(&backend->feed,
                               (const uint32_t *)backend->platform.command_buffer[index],
                               backend->platform.command_address[index],
                               backend->submitted_command_words[index], source) != RIX_DRV_OK) {
            backend_disable_feed(backend, "feed begin", RIX_DRV_BAD_ARGUMENT, index);
            return RIX_DRV_FEED_ERROR;
        }
        backend->ring_state[index] = MINIGL_RIX_RING_FEEDING;
    }
    backend->feed.source = source;
    committed = backend->driver.memfetch_commit_count;
    result = rix_drv_try_feed(&backend->driver, &backend->feed);
    if (backend->driver.memfetch_commit_count != committed ||
        (backend->driver.submit_mode != RIX_DRV_SUBMIT_MEMFETCH &&
         (result == RIX_DRV_FEED_PROGRESS || result == RIX_DRV_FEED_DONE))) {
        /* TLF accepts the envelope before the ISR can report an error. */
        backend_publish_fence(backend, backend->feed_buffer,
                              backend->pending_fence[backend->feed_buffer]);
    }
    if (result == RIX_DRV_FEED_ERROR) {
        backend_disable_feed(backend, "feed", result, backend->feed_buffer);
        return result;
    }
    if (result == RIX_DRV_FEED_DONE) {
        backend->ring_state[backend->feed_buffer] = MINIGL_RIX_RING_RENDERING;
        ++backend->next_feed_sequence;
        if (backend->next_feed_sequence == 0U)
            ++backend->next_feed_sequence;
    }
    return result;
}

int minigl_rix_backend_try_feed(MiniGLRixBackend *backend, uint32_t source)
{
    uint32_t reads, invalidates;
    int result;

    if (backend == NULL || !backend->available || !backend->platform.async_feed)
        return RIX_DRV_FEED_DONE;
    reads = backend->driver.device_reads;
    invalidates = backend->cache_invalidates;
    /* A parked waiter needs retirement even after a feed error so a landed
     * fence can preserve the normal quarantine and idle proof. */
    if (source == RIX_DRV_FEED_SOURCE_PARKED)
        (void)backend_retire_async(backend);
    if (backend->error)
        result = RIX_DRV_FEED_ERROR;
    else
        result = backend_feed_step(backend, source);
    minigl_profile_count(MGLP_N_FEED_STEPS, 1U);
    minigl_profile_count(MGLP_N_FEED_DEVICE_READS,
                         backend->driver.device_reads - reads);
    minigl_profile_count(MGLP_N_FEED_INVALIDATES,
                         backend->cache_invalidates - invalidates);
    return result;
}

int minigl_rix_backend_feed_pending(const MiniGLRixBackend *backend)
{
    uint8_t index;

    if (backend == NULL || !backend->platform.async_feed || backend->error)
        return 0;
    for (index = 0U; index < backend_buffer_count(backend); ++index)
        if (backend->ring_state[index] == MINIGL_RIX_RING_QUEUED ||
            backend->ring_state[index] == MINIGL_RIX_RING_FEEDING)
            return 1;
    return 0;
}

int minigl_rix_backend_work_outstanding(const MiniGLRixBackend *backend)
{
    uint8_t index;

    if (backend == NULL || !backend->available || !backend->platform.async_feed ||
        backend->error)
        return 0;
    for (index = 0U; index < backend_buffer_count(backend); ++index)
        if (backend->ring_state[index] != MINIGL_RIX_RING_FREE &&
            backend->ring_state[index] != MINIGL_RIX_RING_BUILDING)
            return 1;
    return 0;
}

/* Synchronous submissions retire together once every fence has landed and
 * the engine is idle with no write outstanding.  One observation, no wait. */
static int backend_retire_sync(MiniGLRixBackend *backend)
{
    size_t index;
    int any = 0;

    for (index = 0U; index < backend_buffer_count(backend); ++index) {
        volatile uint16_t *pixel;

        if (!backend->pending[index])
            continue;
        pixel = backend_fence_pixel(backend, (uint8_t)index);
        if (backend->platform.cache_invalidate != NULL) {
            backend->platform.cache_invalidate(backend->platform.context,
                                               (uintptr_t)pixel, sizeof(*pixel));
            ++backend->cache_invalidates;
        }
        if (backend_fence_memory(backend, *pixel) != backend->pending_fence[index])
            return 0;
        any = 1;
    }
    /* The fence pixel proves RasterIX reached the end of the commands, not
     * that every earlier pixel write has left its write coalescer: on the
     * A4000 the last things drawn (the view model, particles, explosion
     * sprites) were missing from presented frames.  Like the blocking
     * backend_wait_buffer_now, require the engine idle with no write
     * outstanding. */
    if (any && rix_drv_poll(&backend->driver, 0U) != RIX_DRV_OK)
        return 0;
    for (index = 0U; index < backend_buffer_count(backend); ++index) {
        if (!backend->pending[index])
            continue;
        backend->pending[index] = 0U;
        backend->pending_fence[index] = 0U;
        backend->submitted_command_words[index] = 0U;
        backend_release_buffer(backend, (uint8_t)index);
    }
    backend_retire_fence_if_complete(backend);
    return 1;
}

/* A forced stop.  Inline packets leave with the FIFO reset.  A DDR list,
 * once accepted, cannot be recalled: the list being fed is pushed to its end
 * and the stop completes only when every committed list has reached its
 * fence with the engine idle.  The caller bounds the wait and, on timeout,
 * keeps the memory those lists and their targets occupy. */
int minigl_rix_backend_abort_feed(MiniGLRixBackend *backend)
{
    uint8_t index;
    uint32_t committed;
    int result;

    if (backend == NULL)
        return RIX_DRV_FEED_DONE;
    /* The transport self-test can have published a DDR envelope before it
     * failed. It is not an available rendering backend, but its fence still
     * owns command buffer zero until it lands or the caller quarantines it. */
    if (!backend->available && backend->pending[0])
        return backend_retire_sync(backend) ? RIX_DRV_FEED_DONE :
                                             RIX_DRV_FEED_BLOCKED;
    if (!backend->available)
        return RIX_DRV_FEED_DONE;
    if (backend->platform.async_feed) {
        committed = backend->driver.memfetch_commit_count;
        result = rix_drv_feed_abort(&backend->driver, &backend->feed);
        if (backend->driver.memfetch_commit_count != committed)
            backend_publish_fence(backend, backend->feed_buffer,
                                  backend->pending_fence[backend->feed_buffer]);
        if (result != RIX_DRV_FEED_DONE)
            return result;
        if (backend->driver.submit_mode != RIX_DRV_SUBMIT_MEMFETCH)
            return RIX_DRV_FEED_DONE;
        if (backend->ring_state[backend->feed_buffer] == MINIGL_RIX_RING_FEEDING) {
            backend->ring_state[backend->feed_buffer] = MINIGL_RIX_RING_RENDERING;
            ++backend->next_feed_sequence;
            if (backend->next_feed_sequence == 0U)
                ++backend->next_feed_sequence;
        }
        (void)backend_retire_async(backend);
        for (index = 0U; index < backend_buffer_count(backend); ++index)
            if (backend->ring_state[index] == MINIGL_RIX_RING_RENDERING)
                return RIX_DRV_FEED_BLOCKED;
        return RIX_DRV_FEED_DONE;
    }
    if (backend->driver.submit_mode != RIX_DRV_SUBMIT_MEMFETCH)
        return RIX_DRV_FEED_DONE;
    return backend_retire_sync(backend) ? RIX_DRV_FEED_DONE : RIX_DRV_FEED_BLOCKED;
}

/* Hands every queued list to RasterIX, in order, while the FIFO accepts
 * envelopes.  Bounded by the 16 KiB envelopes a full ring can hold. */
static void backend_feed_queued(MiniGLRixBackend *backend, uint32_t source)
{
    uint32_t budget = MINIGL_RIX_COMMAND_BUFFERS *
        (MINIGL_RIX_COMMAND_BYTES / RIX_DRV_MEMFETCH_CHUNK_BYTES + 1U);

    while (budget-- != 0U && minigl_rix_backend_feed_pending(backend)) {
        int result = minigl_rix_backend_try_feed(backend, source);

        if (result == RIX_DRV_FEED_ERROR || result == RIX_DRV_FEED_BLOCKED)
            break;
    }
}

static int backend_pad_memfetch(RixCmdWriter *writer)
{
    while ((writer->length & (RIX_DRV_MEMFETCH_ALIGN_BYTES - 1U)) != 0U)
        if (!rix_cmd_word(writer, 0U))
            return 0;
    return 1;
}

static int backend_submit(MiniGLRixBackend *backend, RixCmdWriter *writer,
                          uint16_t fence)
{
    uint8_t index = backend->current_buffer;
    uint8_t *buffer = backend->platform.command_buffer[index];
    uint32_t command_words;
    int result;

    if (backend->error || writer->failed || writer->length == 0U ||
        buffer == NULL || ((uintptr_t)buffer & (sizeof(uint32_t) - 1U)) != 0U ||
        backend->platform.command_address[index] == 0U)
        return 0;
    if (backend->driver.submit_mode == RIX_DRV_SUBMIT_MEMFETCH &&
        !backend_pad_memfetch(writer))
        return 0;
    command_words = (uint32_t)(writer->length / sizeof(uint32_t));
    backend->submitted_command_words[index] = command_words;
    if (backend->platform.async_feed) {
        if (backend->platform.cache_clean != NULL)
            backend->platform.cache_clean(backend->platform.context,
                                          (uintptr_t)buffer,
                                          (size_t)command_words * sizeof(uint32_t));
        ++backend->driver.submitted_target;
        backend->pending_fence[index] = fence;
        backend->pending[index] = 1U;
        ++backend->next_submission_sequence;
        if (backend->next_submission_sequence == 0U)
            ++backend->next_submission_sequence;
        backend->submission_sequence[index] = backend->next_submission_sequence;
        backend->entry_owner_generation[index] = backend->platform.owner_generation;
        backend->ring_state[index] = MINIGL_RIX_RING_QUEUED;
        backend->pending_color_address[index] = backend->color_address;
        backend_record_owners(backend, index);
        minigl_profile_feed_queued(backend_queued_count(backend));
        memcpy(backend->pending_pins[index], backend->recorded_pins,
               sizeof(backend->pending_pins[index]));
        memset(backend->recorded_pins, 0, sizeof(backend->recorded_pins));
        backend->next_buffer = (uint8_t)((index + 1U) % backend_buffer_count(backend));
        backend->surface_rgb565 = 1U;
        /* A DDR list costs RasterIX two FIFO words, so it is handed over
         * as soon as it is complete rather than at a later feed step. */
        if (backend->driver.submit_mode == RIX_DRV_SUBMIT_MEMFETCH)
            backend_feed_queued(backend, RIX_DRV_FEED_SOURCE_SVC);
        return !backend->error;
    }
    result = rix_drv_submit(&backend->driver, (const uint32_t *)buffer,
                            backend->platform.command_address[index],
                            command_words, RIX_TIMEOUT);
    if (result != RIX_DRV_OK) {
        /* A partial inline submission may already have touched stencil. */
        if (backend->stencil_address != 0U ||
            (backend->driver.submit_mode == RIX_DRV_SUBMIT_MEMFETCH &&
             backend->driver.memfetch_committed))
            backend_record_sync_submission(backend, index, fence);
        backend_disable(backend, "submit", result, index);
        return 0;
    }
    backend_record_sync_submission(backend, index, fence);
    return 1;
}
int minigl_rix_backend_probe_platform(const MiniGLRixPlatform *platform)
{
    static int logged = 0;
    uint32_t csr_id;
    uint32_t csr_ver;

    if (platform == NULL || platform->csr_read == NULL ||
        platform->csr_write == NULL || platform->fifo_read == NULL ||
        platform->fifo_write == NULL) {
        if (!logged) {
            RIX_LOG("[RasterIX] discovery: CPU fallback (platform unavailable)\r\n");
            logged = 1;
        }
        return 0;
    }
    csr_id = platform->csr_read(platform->context, RIX_DRV_CSR_IDENTITY);
    if (csr_id != RIX_DRV_IDENTITY_VALUE) {
        if (!logged) {
            RIX_LOG("[RasterIX] discovery: CPU fallback (CSR id=0x%08lx)\r\n",
                    (unsigned long)csr_id);
            logged = 1;
        }
        return 0;
    }
    csr_ver = platform->csr_read(platform->context, RIX_DRV_CSR_VERSION);
    if ((csr_ver & 0xffff0000U) != (RIX_DRV_VERSION_VALUE & 0xffff0000U)) {
        if (!logged) {
            RIX_LOG("[RasterIX] discovery: CPU fallback (CSR id=0x%08lx ver=0x%08lx)\r\n",
                    (unsigned long)csr_id, (unsigned long)csr_ver);
            logged = 1;
        }
        return 0;
    }
    if (!logged) {
        RIX_LOG("[RasterIX] discovery: RasterIX EF FIFO ABI 0x%08lx (TMU=1)\r\n",
                (unsigned long)csr_ver);
        logged = 1;
    }
    return 1;
}

/* Verify the selected transport end to end before the backend becomes
 * available.  One list of parser NOPs plus a fence MEMSET is committed; the
 * fence must land and the renderer must drain. */
static int backend_dma_self_test(MiniGLRixBackend *backend)
{
    RixCmdWriter writer;
    volatile uint16_t *pixel = backend_fence_pixel(backend, 0U);
    uint8_t *buffer = backend->platform.command_buffer[0];
    uint32_t packets = backend->driver.packets;
    uint32_t dma_packets = backend->driver.dma_packets;
    if (buffer == NULL || ((uintptr_t)buffer & (sizeof(uint32_t) - 1U)) != 0U)
        return 0;
    uint32_t index;

    if (buffer == NULL || backend->platform.command_address[0] == 0U ||
        backend->platform.command_capacity <= MINIGL_RIX_TEXTURE_PAGE_BYTES)
        return 0;
    *pixel = 0U;
    if (backend->platform.cache_clean != NULL)
        backend->platform.cache_clean(backend->platform.context, (uintptr_t)pixel,
                                      sizeof(*pixel));
    rix_cmd_init(&writer, buffer, backend->platform.command_capacity -
                                 MINIGL_RIX_TEXTURE_PAGE_BYTES);
    for (index = 0U; index < RIX_DMA_SELF_TEST_NOPS; ++index)
        (void)rix_cmd_word(&writer, 0U);
    if (!backend_emit_fence(backend, &writer, 0U, RIX_DMA_SELF_TEST_FENCE) ||
        (backend->driver.submit_mode == RIX_DRV_SUBMIT_MEMFETCH &&
         !backend_pad_memfetch(&writer)) || writer.failed)
        return 0;
    backend->submitted_command_words[0] = (uint32_t)(writer.length / sizeof(uint32_t));
    if (rix_drv_submit(&backend->driver, (const uint32_t *)buffer,
                       backend->platform.command_address[0],
                       backend->submitted_command_words[0], RIX_TIMEOUT) != RIX_DRV_OK) {
        if (backend->driver.submit_mode == RIX_DRV_SUBMIT_MEMFETCH &&
            backend->driver.memfetch_committed) {
            backend->pending[0] = 1U;
            backend->pending_fence[0] = RIX_DMA_SELF_TEST_FENCE;
            backend_publish_fence(backend, 0U, RIX_DMA_SELF_TEST_FENCE);
        }
        return 0;
    }
    if (backend->driver.packets == packets ||
        (backend->driver.submit_mode == RIX_DRV_SUBMIT_INLINE &&
         backend->driver.dma_packets == dma_packets))
        return 0;
    /* Submission admission is irreversible for DDR fetch. Keep its fence
     * ownership even when the proof below times out. */
    backend->pending[0] = 1U;
    backend->pending_fence[0] = RIX_DMA_SELF_TEST_FENCE;
    backend_publish_fence(backend, 0U, RIX_DMA_SELF_TEST_FENCE);
    if (!backend_wait_fence(backend, 0U, RIX_DMA_SELF_TEST_FENCE) ||
        rix_drv_poll(&backend->driver, RIX_TIMEOUT) != RIX_DRV_OK)
        return 0;
    backend->pending[0] = 0U;
    backend->pending_fence[0] = 0U;
    backend->submitted_command_words[0] = 0U;
    backend_retire_fence_if_complete(backend);
    return 1;
}

/* Both DMA entry points go together: with only the blocking one cleared, the
 * async launcher kept feeding packets to the PL330 the self-test had just
 * failed on, so the "MMIO" fallback disabled the backend on its first
 * submit (kit 35, 68k: submit error -4 at the command buffer address). */
static void backend_drop_dma(MiniGLRixBackend *backend)
{
    backend->driver.dma_stream = NULL;
    backend->driver.dma_start_async = NULL;
    backend->driver.dma_retire = NULL;
    backend->driver.dma_complete = NULL;
    backend->driver.dma_start_nonblocking = NULL;
    backend->driver.dma_ready = NULL;
    backend->driver.dma_abort = NULL;
    backend->driver.pending_dma = 0;
}

static int backend_select_transport(MiniGLRixBackend *backend)
{
    static int logged = 0;

    /* A previous session -- even one that exited cleanly -- can leave the
     * engine wedged: the parser mid-command, the FIFO sticky-errored, the
     * DMA channel faulted.  None of that resets with the module loaded
     * once and reused across sessions, and the self-test below then
     * failed and disabled the backend until reboot.  Recover the engine
     * before testing it.  The platform abort leaves the renderer disabled
     * (CONTROL=0), so the driver re-enables it here: without that the
     * self-test packet sat in the FIFO, its fence never landed, and every
     * 68k session ran on the CPU rasterizer. */
#if defined(MINIGL_MODULE) || (defined(__arm__) && !defined(MINIGL_HOST_TEST))
    minigl_platform_abort_graphics();
#endif
#if defined(MINIGL_MODULE)
    /* The stop released the DMAC channel; this context claims it back. */
    (void)minigl_platform_dma_claim();
#endif
    (void)rix_drv_recover(&backend->driver, RIX_TIMEOUT, 1);
    (void)rix_drv_enable(&backend->driver);
    if (backend->driver.submit_mode == RIX_DRV_SUBMIT_MEMFETCH) {
        if (!backend_dma_self_test(backend)) {
            RIX_LOG("[RasterIX] transport: DDR memfetch self-test failed (err_status=0x%08lx)\r\n",
                    (unsigned long)backend->driver.last_error_status);
            backend_log_diagnostics(backend, 0U);
            backend->submitted_command_words[0] = 0U;
            return 0;
        }
        if (!logged)
            RIX_LOG("[RasterIX] transport: DDR memfetch (self-test passed)\r\n");
        logged = 1;
        return 1;
    }
    if (backend->driver.dma_stream == NULL &&
        backend->driver.dma_start_async == NULL) {
        if (!logged)
            RIX_LOG("[RasterIX] transport: MMIO\r\n");
        logged = 1;
        return 1;
    }
    if (backend_dma_self_test(backend)) {
        if (!logged)
            RIX_LOG("[RasterIX] transport: PL330 DMA (self-test passed)\r\n");
        logged = 1;
        return 1;
    }
    RIX_LOG("[RasterIX] transport: PL330 self-test failed (err_status=0x%08lx); using MMIO\r\n",
            (unsigned long)backend->driver.last_error_status);
    backend_log_diagnostics(backend, 0U);
    backend->submitted_command_words[0] = 0U;
    backend_drop_dma(backend);
    /* Discard the renderer and FIFO state of the failed packet, then clear
     * the FIFO's sticky errors before MMIO packets are committed. */
    return rix_drv_recover(&backend->driver, RIX_TIMEOUT, 1) == RIX_DRV_OK &&
           rix_drv_enable(&backend->driver) == RIX_DRV_OK;
}

void minigl_rix_backend_init(MiniGLRixBackend *backend,
                             const MiniGLRixPlatform *platform)
{
    struct rix_drv_config config;

    if (backend == NULL)
        return;
    memset(backend, 0, sizeof(*backend));
    if (platform == NULL || !minigl_rix_backend_probe_platform(platform))
        return;
    backend->platform = *platform;
    backend->command_buffer_count = platform->command_buffer_count;
    if (backend->command_buffer_count == 0U)
        backend->command_buffer_count = MINIGL_RIX_SYNC_COMMAND_BUFFERS;
    if (backend->command_buffer_count > MINIGL_RIX_COMMAND_BUFFERS)
        return;
    memset(backend->ring_state, MINIGL_RIX_RING_FREE, sizeof(backend->ring_state));
    backend->wait_reason = MGLP_FEED_WAIT_COUNT;
    backend->next_feed_sequence = 1U;
    memset(&config, 0, sizeof(config));
    config.context = platform->context;
    config.read = platform->csr_read;
    config.write = platform->csr_write;
    config.fifo_read = platform->fifo_read;
    config.fifo_write = platform->fifo_write;
    config.fifo_write_words = platform->fifo_write_words;
    config.fifo_drain = platform->fifo_drain;
    config.clean_dcache = platform->cache_clean;
    config.dma_stream = platform->dma_stream;
    config.dma_start_async = platform->dma_start_async;
    config.dma_retire = platform->dma_retire;
    config.dma_complete = platform->dma_complete;
    config.dma_start_nonblocking = platform->dma_start_nonblocking;
    config.dma_ready = platform->dma_ready;
    config.dma_abort = platform->dma_abort;
    config.submit_mode = platform->submit_mode;
    config.hardware_present = 1;
    if (rix_drv_init(&backend->driver, &config) != RIX_DRV_OK ||
        rix_drv_enable(&backend->driver) != RIX_DRV_OK) {
        RIX_LOG("[RasterIX] backend enable failed (status=0x%08lx)\r\n",
                (unsigned long)backend->driver.last_status);
        return;
    }
    backend_fill_white_texture(backend);
    if (!backend_select_transport(backend)) {
        RIX_LOG("[RasterIX] backend enable failed (status=0x%08lx)\r\n",
                (unsigned long)backend->driver.last_status);
        return;
    }
    backend->available = 1U;
}
void minigl_rix_backend_reinit(MiniGLRixBackend *backend,
                               const MiniGLRixPlatform *platform)
{
    if (backend != NULL && !backend->available && backend->pending[0] &&
        platform != NULL && backend->platform.context == platform->context)
        return;
    minigl_rix_backend_init(backend, platform);
}


void minigl_rix_backend_reset(MiniGLRixBackend *backend)
{
    if (backend == NULL)
        return;
    (void)minigl_rix_backend_drain(backend);
    backend->collecting = 0U;
    backend->frame_active = 0U;
    backend->surface_rgb565 = 0U;
    backend->triangle_count = 0U;
    backend->op_count = 0U;
    backend_release_packet(backend);
}

int minigl_rix_backend_available(const MiniGLRixBackend *backend)
{
    return backend != NULL && backend->available && !backend->error && !backend->force_cpu;
}

/* Unit 1 textured with unit 0 off samples its texture into the primary
 * colour, as unit 0 does alone: TMU0 draws it with unit 1's environment,
 * bias and coordinates (backend_unit_vertex).  The state the backend judges
 * then names unit 0, and the two bindings trade places.  A GL_COMBINE or cube
 * map on unit 1 keeps the multitexture fallback: the wire maps a combiner
 * and selects cube faces for unit 0 only. */
static void backend_select_units(MiniGLRixBackend *backend)
{
    ZZ9KMiniGLPacketSetState *state = &backend->state;
    uint8_t alone = (state->enabled_flags & (ZZ9K_MGL_STATE_TEXTURE_2D_0 |
                                              ZZ9K_MGL_STATE_TEXTURE_2D_1)) ==
                        ZZ9K_MGL_STATE_TEXTURE_2D_1 &&
                    (state->gl13_flags & (ZZ9K_MGL_GL13_COMBINE | ZZ9K_MGL_GL13_CUBE)) == 0U;

    if (alone != backend->unit1_alone) {
        uint32_t id = backend->bound_texture;

        backend->bound_texture = backend->bound_texture1;
        backend->bound_texture1 = id;
        backend->unit1_alone = alone;
    }
    if (!alone)
        return;
    state->enabled_flags ^= ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1;
    state->tex_env_mode[0] = state->tex_env_mode[1];
    state->tex_env_color[0] = state->tex_env_color[1];
    state->lod_bias[0] = state->lod_bias[1];
    state->lod_bias[1] = 0.0f;
}

/* A vertex as TMU0 reads it: unit 1's coordinates while unit 1 draws alone. */
static const MiniGLRixVertex *backend_unit_vertex(const MiniGLRixBackend *backend,
                                                  const MiniGLRixVertex *vertex,
                                                  MiniGLRixVertex *copy)
{
    if (!backend->unit1_alone)
        return vertex;
    *copy = *vertex;
    copy->s = vertex->s1;
    copy->t = vertex->t1;
    copy->q = vertex->q1;
    return copy;
}

void minigl_rix_backend_set_state(MiniGLRixBackend *backend,
                                  const ZZ9KMiniGLPacketSetState *state)
{
    if (backend == NULL || state == NULL)
        return;
    backend->state = *state;
    backend_select_units(backend);
    /* With the LOD capability a bias is drawn (lod_bias), so the flag that
     * kept it on the CPU is not part of the state the backend judges. */
    if (backend_lod_capable(backend))
        backend->state.gl13_flags &= ~ZZ9K_MGL_GL13_LOD_BIAS;
    backend->force_cpu = (state->reserved & ZZ9K_MGL_STATE_FLAG_FORCE_CPU) != 0U;
}

void minigl_rix_backend_set_projection(MiniGLRixBackend *backend,
                                       const float *modelview, const float *projection)
{
    float scale, near_term, far_term, near_distance;

    if (backend == NULL)
        return;
    backend->fog_near = 0.0f;
    backend->fog_far = 0.0f;
    backend->fog_clip_scale = 0.0f;
    backend->fog_ortho = 0U;
    /* The clip w of a visible vertex is -P[11] * z_eye when the fourth row of
     * the projection is (0, 0, P[11], 0) and the modelview leaves w alone: it
     * then stands for the eye distance, which GL fog is a function of.  That
     * is glFrustum and gluPerspective (P[11] = -1), whatever the skew in x and
     * y.  The near plane is then a distance too only when the third row has
     * no x and y terms. */
    if (modelview == NULL || projection == NULL ||
        modelview[3] != 0.0f || modelview[7] != 0.0f || modelview[11] != 0.0f ||
        modelview[15] != 1.0f)
        return;
    /* glOrtho: the fourth row is (0, 0, 0, 1), so the clip w is the object w,
     * which a fogged draw keeps at 1, and each vertex brings its distance. */
    if (projection[3] == 0.0f && projection[7] == 0.0f && projection[11] == 0.0f &&
        projection[15] == 1.0f) {
        backend->fog_ortho = 1U;
        return;
    }
    if (projection[2] != 0.0f || projection[6] != 0.0f ||
        projection[3] != 0.0f || projection[7] != 0.0f || projection[15] != 0.0f)
        return;
    scale = -projection[11];
    /* The near plane, z_clip + w_clip >= 0, is d >= P[14] / (P[10] - s). */
    near_term = projection[10] - scale;
    if (!(scale > 0.0f) || !(near_term < 0.0f) || !(projection[14] < 0.0f))
        return;
    near_distance = projection[14] / near_term;
    /* The plane factor s * b must be a finite positive number for every base
     * from n / 4 to n. */
    if (!(near_distance > 0.0f) || !isfinite(near_distance) || !isfinite(scale) ||
        !(scale * near_distance * 0.25f > 0.0f) || !isfinite(scale * near_distance))
        return;
    backend->fog_near = near_distance;
    backend->fog_clip_scale = scale;
    /* The far plane, w_clip - z_clip >= 0, is d <= P[14] / (P[10] + s); a
     * projection with no such bound reaches infinity. */
    far_term = projection[10] + scale;
    if (far_term < 0.0f) {
        float far_distance = projection[14] / far_term;

        if (far_distance > near_distance && isfinite(far_distance))
            backend->fog_far = far_distance;
    }
}

static int backend_stencil_target_valid(const MiniGLRixBackend *backend,
                                         uint16_t width, uint16_t height)
{
    uint32_t address = backend->stencil_target_address;
    uint32_t pixels = (uint32_t)width * height;

    return backend->driver.stencil_bits == RIX_STENCIL_BITS &&
           address != 0U && (address & (MINIGL_RIX_TEXTURE_PAGE_BYTES - 1U)) == 0U &&
           minigl_target_size_valid(width, height) && pixels - 1U <= UINT32_MAX - address;
}

static int backend_target_changed(const MiniGLRixBackend *backend,
                                   uint16_t width, uint16_t height,
                                   uint32_t color_address, uint32_t depth_address)
{
    return backend->width != width || backend->height != height ||
           backend->color_address != color_address || backend->depth_address != depth_address ||
           backend->stencil_address != backend->stencil_target_address;
}

static size_t backend_frame_words(const MiniGLRixBackend *backend)
{
    return 12U + (backend->stencil_address != 0U ? 2U : 0U);
}

static int backend_start_frame(MiniGLRixBackend *backend, uint16_t width,
                               uint16_t height, uint32_t color_address,
                               uint32_t depth_address)
{
    uint32_t band_rows = minigl_target_band_rows(width, height);

    if (band_rows == 0U ||
        (depth_address & (MINIGL_RIX_TEXTURE_PAGE_BYTES - 1U)) != 0U ||
        ((color_address & (MINIGL_RIX_TEXTURE_PAGE_BYTES - 1U)) != 0U &&
         (color_address != backend->mailbox_color_address ||
          (color_address & (MINIGL_RIX_MAILBOX_COLOR_ALIGNMENT - 1U)) != 0U)))
        return 0;
    backend->width = width;
    backend->height = height;
    backend->band_rows = (uint16_t)band_rows;
    backend->color_address = color_address;
    backend->depth_address = depth_address;
    backend->stencil_address = backend->stencil_target_address;
    backend->triangle_count = 0U;
    backend->op_count = 0U;
    backend->frame_active = 1U;
    backend->command_words_estimate = backend_frame_words(backend);
    return 1;
}

/* A target above ZZ9K_MINIGL_BAND_PIXELS is drawn in bands of
 * backend->band_rows rows (minigl_target_band_rows).  Ops are recorded for
 * the whole target, and flush replays them once per band: a band head sets
 * the band's resolution and buffer addresses, clears cover the band, and
 * each triangle goes to the bands its box reaches (rix_band_triangle).  A
 * band is `rows` rows from the bottom-up row `offset`; NULL stands for the
 * whole target, whose ops are sent as recorded. */
typedef struct BackendBand {
    uint16_t offset;
    uint16_t rows;
} BackendBand;

static int backend_banded(const MiniGLRixBackend *backend)
{
    return backend->band_rows < backend->height;
}

/* The command words of a buffer: each band sends the ops again, and the
 * recording estimate counts one copy (one band head included). */
static size_t backend_word_budget(const MiniGLRixBackend *backend)
{
    size_t bands = backend_banded(backend) ?
        ((size_t)backend->height + backend->band_rows - 1U) / backend->band_rows : 1U;

    return MINIGL_RIX_COMMAND_WORD_BUDGET / bands;
}

/* Triangle `index` of `op`, moved into `band`: 0 when it has no row there. */
static const RixTriangle *backend_band_triangle(const MiniGLRixBackend *backend,
                                                const MiniGLRixRecordedOp *op,
                                                size_t index, unsigned int pass,
                                                const BackendBand *band,
                                                RixTriangle *scratch)
{
    const RixTriangle *triangle = &(pass == 0U ? backend->triangles :
                                   backend->texture1_triangles)[op->first_triangle + index];

    if (band == NULL)
        return triangle;
    return rix_band_triangle(scratch, triangle, band->offset, band->rows) ? scratch : NULL;
}

static int backend_emit_triangle(RixCmdWriter *writer, const RixTriangle *triangle)
{
    return rix_cmd_triangle(writer, triangle->words, RIX_TRIANGLE_WORDS);
}

static int backend_emit_triangles(RixCmdWriter *writer, const MiniGLRixBackend *backend,
                                  const MiniGLRixRecordedOp *op, unsigned int pass,
                                  const BackendBand *band)
{
    const RixTriangle *first = &(pass == 0U ? backend->triangles :
                                 backend->texture1_triangles)[op->first_triangle];
    RixTriangle scratch;
    size_t index;

    if (band == NULL)
        return rix_cmd_triangles(writer, first->words, RIX_TRIANGLE_WORDS,
                                 op->triangle_count);
    for (index = 0U; index < op->triangle_count; ++index)
        if (rix_band_triangle(&scratch, &first[index], band->offset, band->rows) &&
            !backend_emit_triangle(writer, &scratch))
            return 0;
    return 1;
}

/* The register writes an image's texture capabilities add to each texture
 * state: register 19 with LOD, register 21 with COMBINE. */
static size_t backend_capability_words(const MiniGLRixBackend *backend)
{
    return (backend_lod_capable(backend) ? 2U : 0U) +
           (backend_combine_capable(backend) ? 2U : 0U);
}

/* The environment registers a pass can leave out when they repeat: TEX_ENV,
 * its colour and, with COMBINE, TEX_ENV_EXT. */
static size_t backend_texenv_words(const MiniGLRixBackend *backend)
{
    return backend_combine_capable(backend) ? 6U : 4U;
}

static size_t backend_draw_state_words(const MiniGLRixBackend *backend,
                                       const MiniGLRixRecordedOp *op, unsigned int pass)
{
    uint16_t slot = pass == 0U ? op->texture_slot : op->texture1_slot;
    size_t words = 33U + backend_capability_words(backend);
    if ((op->state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) != 0U)
        words += 2U;
    if (!op->fogged)
        words += backend_fog_words(backend, (size_t)(op - backend->ops), &op->state,
                                   op->fog_base, op->fog_distance);
    else if (pass == 0U)
        words += BACKEND_FOG_COLOR_WORDS + BACKEND_FOG_LUT_WORDS;

    if (slot < MINIGL_RIX_MAX_TEXTURES)
        words += backend->textures[slot].page_count;
    else if (op->secondary && pass != 0U)
        words += 1U; /* the white page of the untextured secondary pass */
    return words;
}
/* The texture environment words can be left out of a state that follows one
 * with the same environment.  The secondary pass has no texture, so its
 * environment is not the first pass's; an untextured first pass, and a first
 * pass whose environment follows the texture's class (an RGB or LUMINANCE
 * texture takes its alpha from the primary colour, an ALPHA texture its
 * colour; the lightmap pass takes both from the texture), have another
 * environment too. */
static int backend_two_pass_texenv_same(const MiniGLRixBackend *backend,
                                        const MiniGLRixRecordedOp *op)
{
    const MiniGLRixTexture *texture0 = backend_recorded_texture(backend, op, 0U);

    return !op->secondary && texture0 != NULL &&
           !backend_env_follows_class(op->state.tex_env_mode[0], texture0) &&
           op->state.tex_env_mode[0] == GL_REPLACE &&
           op->state.tex_env_color[0] == op->state.tex_env_color[1];
}

static size_t backend_two_pass_state_words(const MiniGLRixBackend *backend,
                                           const MiniGLRixRecordedOp *op,
                                           unsigned int pass, int transition)
{
    size_t words = backend_draw_state_words(backend, op, pass);

    return transition && backend_two_pass_texenv_same(backend, op) ?
           words - backend_texenv_words(backend) : words;
}

/* A two-pass draw whose first pass keeps the nearest fragment (depth test
 * LESS or LEQUAL, depth writes on) can run every first-pass triangle and
 * then every second-pass one: the EQUAL second pass meets the depth the
 * first pass left, as when the passes alternate per triangle, except where
 * triangles of the same draw overlap at exactly equal depth.  Each pass
 * then sends its state and texture page list once per draw instead of once
 * per triangle, and the texture cache, which every page list invalidates,
 * survives a whole pass (Quake's lightmapped world). */
static int backend_two_pass_batchable(const ZZ9KMiniGLPacketSetState *state)
{
    return (state->enabled_flags & ZZ9K_MGL_STATE_DEPTH_TEST) != 0U &&
           (state->enabled_flags & ZZ9K_MGL_STATE_DEPTH_WRITE) != 0U &&
           (state->depth_func == ZZ9K_MGL_WIRE_LESS ||
            state->depth_func == ZZ9K_MGL_WIRE_LEQUAL);
}

/* The state of a fogged lightmap draw's last pass, with its white page. */
static size_t backend_fog_pass_words(const MiniGLRixBackend *backend)
{
    return 33U + 1U + backend_capability_words(backend) + BACKEND_FOG_COLOR_WORDS;
}

/* `texture1` is NULL for the secondary pass. */
static size_t backend_batched_state_words(const MiniGLRixBackend *backend,
                                          const ZZ9KMiniGLPacketSetState *state,
                                          const MiniGLRixTexture *texture0,
                                          const MiniGLRixTexture *texture1)
{
    int texenv_same = texture0 != NULL && texture1 != NULL &&
                      !backend_env_follows_class(state->tex_env_mode[0], texture0) &&
                      state->tex_env_mode[0] == GL_REPLACE &&
                      state->tex_env_color[0] == state->tex_env_color[1];

    return 33U + (texture0 != NULL ? texture0->page_count : 1U) +
           33U + (texture1 != NULL ? texture1->page_count : 1U) -
           (texenv_same ? backend_texenv_words(backend) : 0U) +
           2U * backend_capability_words(backend) +
           ((state->enabled_flags & ZZ9K_MGL_STATE_FOG) != 0U ?
                BACKEND_FOG_COLOR_WORDS + BACKEND_FOG_LUT_WORDS +
                    backend_fog_pass_words(backend) : 0U);
}

/* GL's scissor box as a RasterIX rectangle: bottom-up like the MEMSET
 * walker and the triangle descriptors (rix_setup_* reflect the vertices to
 * GL's y axis), clipped to the target. 0 when nothing is left. */
static int backend_scissor_rect(const ZZ9KMiniGLPacketSetState *state,
                                uint16_t width, uint16_t height, RixScissor *rect)
{
    int32_t x0 = state->scissor_x;
    int32_t y0 = state->scissor_y;
    int32_t x1 = x0 + state->scissor_w;
    int32_t y1 = y0 + state->scissor_h;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > width) x1 = width;
    if (y1 > height) y1 = height;
    if (x0 >= x1 || y0 >= y1)
        return 0;
    *rect = (RixScissor){
        .start_x = (uint16_t)x0, .start_y = (uint16_t)y0,
        .end_x = (uint16_t)x1, .end_y = (uint16_t)y1, .enabled = 1U
    };
    return 1;
}

static int backend_emit_native_clear(RixCmdWriter *writer, const MiniGLRixRecordedOp *op,
                                     const RixScissor *scissor, uint32_t pixels)
{
    uint32_t flags = 0U;

    if (!rix_cmd_feature_enable(writer, scissor->enabled ? RIX_FEATURE_SCISSOR : 0U) ||
        (scissor->enabled &&
         !rix_cmd_scissor(writer, scissor->start_x, scissor->start_y,
                          scissor->end_x, scissor->end_y)))
        return 0;
    if (op->mask & GL_COLOR_BUFFER_BIT)
        flags |= RIX_FRAMEBUFFER_COLOR;
    if (op->mask & GL_DEPTH_BUFFER_BIT)
        flags |= RIX_FRAMEBUFFER_DEPTH;
    if (flags != 0U) {
        const RixFragmentState fragment = {
            .depth_mask = (flags & RIX_FRAMEBUFFER_DEPTH) != 0U,
            .color_mask_r = 1U, .color_mask_g = 1U,
            .color_mask_b = 1U, .color_mask_a = 1U
        };

        if (!rix_cmd_fragment_state(writer, &fragment) ||
            ((flags & RIX_FRAMEBUFFER_COLOR) && !rix_cmd_clear_color(writer, op->color)) ||
            ((flags & RIX_FRAMEBUFFER_DEPTH) && !rix_cmd_clear_depth(writer, (uint16_t)(op->depth >> 8U))) ||
            !rix_cmd_framebuffer(writer, RIX_FRAMEBUFFER_MEMSET | flags, pixels))
            return 0;
    }
    return (op->mask & GL_STENCIL_BUFFER_BIT) == 0U ||
           (backend_emit_stencil(writer, &op->state.stencil) &&
            rix_cmd_framebuffer(writer, RIX_FRAMEBUFFER_MEMSET | RIX_FRAMEBUFFER_STENCIL, pixels));
}

/* Rows from the top of the buffers to the first memory row of `band`: the
 * buffers are top-down, the band bottom-up. */
static uint32_t backend_band_top(const MiniGLRixBackend *backend, const BackendBand *band)
{
    return band == NULL ? 0U : (uint32_t)backend->height - band->offset - band->rows;
}

static uint32_t backend_band_address(uint32_t address, uint32_t offset)
{
    return address == 0U ? 0U : address + offset;
}

static int backend_emit_frame_head(const MiniGLRixBackend *backend, RixCmdWriter *writer,
                                   const BackendBand *band)
{
    uint32_t stencil_offset = backend_band_top(backend, band) * backend->width;
    uint32_t color_offset = 2U * stencil_offset;

    return minigl_target_size_valid(backend->width, backend->height) &&
           (band != NULL || !backend_banded(backend)) &&
           rix_cmd_resolution(writer, backend->width,
                              band != NULL ? band->rows : backend->height) &&
           rix_cmd_buffer_address(writer, RIX_REG_COLOR_BUFFER_ADDR,
                                  backend_band_address(backend->color_address, color_offset)) &&
           rix_cmd_buffer_address(writer, RIX_REG_DEPTH_BUFFER_ADDR,
                                  backend_band_address(backend->depth_address, color_offset)) &&
           (backend->stencil_address == 0U ||
            rix_cmd_buffer_address(writer, RIX_REG_STENCIL_BUFFER_ADDR,
                                   backend->stencil_address + stencil_offset));
}

/* A clear's scissor rectangle within `band`, band-relative.  0 when the
 * rectangle has no row in the band. */
static int backend_band_scissor(const RixScissor *scissor, const BackendBand *band,
                                RixScissor *out)
{
    uint16_t end;

    *out = *scissor;
    if (band == NULL || !scissor->enabled)
        return 1;
    end = (uint16_t)(band->offset + band->rows);
    if (scissor->end_y <= band->offset || scissor->start_y >= end)
        return 0;
    out->start_y = (uint16_t)((scissor->start_y > band->offset ?
                               scissor->start_y : band->offset) - band->offset);
    out->end_y = (uint16_t)((scissor->end_y < end ? scissor->end_y : end) - band->offset);
    return 1;
}

/* A clear writes 37 words plus the capability registers; a scissored one
 * adds FEATURE_ENABLE and the two scissor registers. */
#define BACKEND_CLEAR_SCISSOR_WORDS 6U

/* A clear whose scissor rectangle misses `band` sends nothing there: no draw
 * inherits state from a clear. */
static int backend_emit_clear(MiniGLRixBackend *backend, RixCmdWriter *writer,
                              const MiniGLRixRecordedOp *op, const BackendBand *band)
{
    uint32_t pixels = (uint32_t)backend->width *
                      (uint32_t)(band != NULL ? band->rows : backend->height);
    uint32_t clear_flags = 0U;
    RixScissor scissor;

    if (!backend_band_scissor(&op->scissor, band, &scissor))
        return 1;
    if (backend->stencil_address != 0U)
        return backend_emit_native_clear(writer, op, &scissor, pixels);
    if (!backend_emit_state(backend, writer, op, 0U, 1))
        return 0;
    /* The clear scans the scissor rectangle. Only the clear switches the
     * scissor feature on: every draw op emits its own FEATURE_ENABLE, and a
     * draw never inherits state from a clear. */
    if (scissor.enabled &&
        (!rix_cmd_feature_enable(writer, RIX_FEATURE_SCISSOR) ||
         !rix_cmd_scissor(writer, scissor.start_x, scissor.start_y,
                          scissor.end_x, scissor.end_y)))
        return 0;
    if (op->mask & GL_COLOR_BUFFER_BIT)
        clear_flags |= RIX_FRAMEBUFFER_COLOR;
    if (op->mask & GL_DEPTH_BUFFER_BIT)
        clear_flags |= RIX_FRAMEBUFFER_DEPTH;
    return rix_cmd_clear_color(writer, op->color) &&
           rix_cmd_clear_depth(writer, (uint16_t)(op->depth >> 8U)) &&
           rix_cmd_framebuffer(writer, RIX_FRAMEBUFFER_MEMSET | clear_flags, pixels);
}

/* Ops [first_op, op_count) for `band`: the ops before first_op are already
 * in the writer (direct packet, whole target only). */
static int backend_emit_ops(MiniGLRixBackend *backend, RixCmdWriter *writer,
                            size_t first_op, const BackendBand *band)
{
    size_t op_index;

    for (op_index = first_op; op_index < backend->op_count; ++op_index) {
        const MiniGLRixRecordedOp *op = &backend->ops[op_index];

        if (op->type == MINIGL_RIX_OP_CLEAR) {
            if (!backend_emit_clear(backend, writer, op, band))
                return 0;
        } else if (!op->two_pass) {
            /* The state goes out even when no triangle reaches the band: the
             * next op may inherit it. */
            if ((!op->inherits_state && !backend_emit_state(backend, writer, op, 0U, 1)) ||
                !backend_emit_triangles(writer, backend, op, 0U, band))
                return 0;
        } else if (op->batched) {
            if (!backend_emit_state(backend, writer, op, 0U, 1) ||
                !backend_emit_triangles(writer, backend, op, 0U, band) ||
                !backend_emit_state(backend, writer, op, 1U,
                                    !backend_two_pass_texenv_same(backend, op)) ||
                !backend_emit_triangles(writer, backend, op, 1U, band) ||
                (op->fogged && (!backend_emit_state(backend, writer, op, 2U, 1) ||
                                !backend_emit_triangles(writer, backend, op, 0U, band))))
                return 0;
        } else {
            size_t triangle_index;
            int omit_texenv = backend_two_pass_texenv_same(backend, op);
            int first = 1;
            unsigned int lead = op->secondary_first ? 1U : 0U;

            for (triangle_index = 0U; triangle_index < op->triangle_count;
                 ++triangle_index) {
                RixTriangle scratch[2];
                const RixTriangle *pass[2];

                pass[0] = backend_band_triangle(backend, op, triangle_index, 0U, band,
                                                &scratch[0]);
                if (pass[0] == NULL)
                    continue;
                pass[1] = backend_band_triangle(backend, op, triangle_index, 1U, band,
                                                &scratch[1]);
                if (pass[1] == NULL ||
                    !backend_emit_state(backend, writer, op, lead, first || !omit_texenv) ||
                    !backend_emit_triangle(writer, pass[lead]) ||
                    !backend_emit_state(backend, writer, op, lead ^ 1U, !omit_texenv) ||
                    !backend_emit_triangle(writer, pass[lead ^ 1U]))
                    return 0;
                first = 0;
            }
        }
    }
    return !writer->failed;
}

/* Every recorded op, once per band of a banded target. */
static int backend_emit_bands(MiniGLRixBackend *backend, RixCmdWriter *writer)
{
    BackendBand band;
    uint32_t top;

    if (!backend_banded(backend))
        return backend_emit_frame_head(backend, writer, NULL) &&
               backend_emit_ops(backend, writer, 0U, NULL);
    for (top = 0U; top < backend->height; top += backend->band_rows) {
        band.rows = (uint16_t)(backend->height - top < backend->band_rows ?
                               backend->height - top : backend->band_rows);
        band.offset = (uint16_t)(backend->height - top - band.rows);
        if (!backend_emit_frame_head(backend, writer, &band) ||
            !backend_emit_ops(backend, writer, 0U, &band))
            return 0;
    }
    return 1;
}

static int backend_flush_now(MiniGLRixBackend *backend, int continue_frame)
{
    RixCmdWriter writer;
    uint8_t *buffer;
    volatile uint16_t *pixel;
    uint16_t fence;
    size_t first_op = 0U;
    int held;
    int submitted;

    if (!backend->frame_active || backend->op_count == 0U)
        return 1;
    if (backend->packet_held) {
        /* The same retirement poll a slot search starts with. */
        (void)backend_retire_async(backend);
        backend->current_buffer = backend->packet_buffer;
    } else if (backend->platform.async_feed) {
        uint8_t index;

        for (;;) {
            (void)backend_retire_async(backend);
            for (index = 0U; index < backend_buffer_count(backend); ++index)
                if (backend->ring_state[index] == MINIGL_RIX_RING_FREE)
                    break;
            if (index != backend_buffer_count(backend))
                break;
            if (minigl_rix_backend_try_feed(backend, RIX_DRV_FEED_SOURCE_PARKED) ==
                RIX_DRV_FEED_ERROR || backend->error) {
                backend_report_error(backend);
                backend_end_async_wait(backend);
                return 0;
            }
            for (index = 0U; index < backend_buffer_count(backend); ++index)
                if (backend->ring_state[index] == MINIGL_RIX_RING_FREE)
                    break;
            if (index != backend_buffer_count(backend))
                break;
            if (!backend_watch_async_wait(backend, MGLP_FEED_WAIT_RING)) {
                backend_report_error(backend);
                return 0;
            }
            if (!backend_yield_wait(backend, MGLP_FEED_WAIT_RING)) {
                uint32_t budget = RIX_TIMEOUT;
                while (budget-- != 0U) {
                    (void)backend_retire_async(backend);
                    for (index = 0U; index < backend_buffer_count(backend); ++index)
                        if (backend->ring_state[index] == MINIGL_RIX_RING_FREE)
                            break;
                    if (index != backend_buffer_count(backend))
                        break;
                    if (minigl_rix_backend_try_feed(
                            backend, RIX_DRV_FEED_SOURCE_PARKED) ==
                        RIX_DRV_FEED_ERROR || backend->error)
                        break;
                }
                if (index == backend_buffer_count(backend)) {
                    backend_report_error(backend);
                    return 0;
                }
                break;
            }
        }
        backend_end_async_wait(backend);
        if (index == backend_buffer_count(backend)) {
            backend_report_error(backend);
            return 0;
        }
        backend->current_buffer = index;
        backend->ring_state[index] = MINIGL_RIX_RING_BUILDING;
    } else {
        if (!backend_wait_buffer(backend, backend->next_buffer))
            return 0;
        backend->current_buffer = backend->next_buffer;
    }
    buffer = backend->platform.command_buffer[backend->current_buffer];
    if (buffer == NULL || backend->platform.command_capacity <=
                       MINIGL_RIX_TEXTURE_PAGE_BYTES)
        return 0;
    fence = (uint16_t)(backend->driver.submitted_target + 1U);
    if (fence == 0U)
        fence = 1U;
    pixel = backend_fence_pixel(backend, backend->current_buffer);
    *pixel = 0U;
    if (backend->platform.cache_clean != NULL)
        backend->platform.cache_clean(backend->platform.context, (uintptr_t)pixel,
                                      sizeof(*pixel));
    held = backend->packet_held;
    if (held) {
        writer = backend->packet;
        first_op = backend->packet_ops;
    } else {
        rix_cmd_init(&writer, buffer, backend->platform.command_capacity -
                                     MINIGL_RIX_TEXTURE_PAGE_BYTES);
    }
    if (!(held ? backend_emit_ops(backend, &writer, first_op, NULL) :
                 backend_emit_bands(backend, &writer)) ||
        !backend_emit_fence(backend, &writer, backend->current_buffer, fence) ||
        writer.length / sizeof(uint32_t) > MINIGL_RIX_COMMAND_WORD_BUDGET)
        return 0;
    /* The held list is only copied back on success, so a failed flush leaves
     * the packet exactly as the direct ops wrote it. */
    submitted = backend_submit(backend, &writer, fence);
    if (held && backend->ring_state[backend->packet_buffer] != MINIGL_RIX_RING_BUILDING) {
        backend->packet_held = 0U;
        backend->packet_ops = 0U;
    }
    if (!submitted)
        return 0;
    backend->triangle_count = 0U;
    backend->op_count = 0U;
    backend->draw_first_op = 0U;
    backend->command_words_estimate = continue_frame ? backend_frame_words(backend) : 0U;
    if (!continue_frame)
        backend->frame_active = 0U;
    return 1;
}

/* EMIT is the command build; the fence wait for the reused buffer and the
 * FIFO push inside are charged to FENCE and FIFO/STALL. */
static int backend_flush(MiniGLRixBackend *backend, int continue_frame)
{
    int ok;

    if (!backend->frame_active)
        return 1;
    if (backend->op_count == 0U) {
        /* Everything recorded is already submitted (an earlier continuing
         * flush); closing the frame still has to end it, or the next draw
         * into another target would inherit this one's addresses. */
        if (!continue_frame)
            backend->frame_active = 0U;
        return 1;
    }
    minigl_profile_push(MGLP_EMIT);
    ok = backend_flush_now(backend, continue_frame);
    minigl_profile_pop();
    return ok;
}

typedef uint32_t __attribute__((may_alias)) rix_word_alias_t;

static int words_differ(const void *a, const void *b, size_t bytes)
{
    const rix_word_alias_t *pa = (const rix_word_alias_t *)a;
    const rix_word_alias_t *pb = (const rix_word_alias_t *)b;
    size_t i;
    uint32_t diff = 0U;

    for (i = 0U; i < bytes / sizeof(uint32_t); ++i)
        diff |= pa[i] ^ pb[i];
    return diff != 0U;
}

/* An op whose state, texture and sampling equal the previous single-pass op
 * in the same command buffer emits no state: RasterIX keeps its registers
 * between triangles.  GLQuake sorts world surfaces by texture and draws
 * text one character per glBegin, so most ops repeat the previous state
 * (33 words plus one per texture page each). */
static int backend_op_inherits_state(const MiniGLRixBackend *backend, int two_pass,
                                     const MiniGLRixTexture *texture0,
                                     const RixTextureLodState *lod0,
                                     float fog_base, float fog_w_scale)
{
    const MiniGLRixRecordedOp *previous;

    if (two_pass || backend->op_count == 0U)
        return 0;
    previous = &backend->ops[backend->op_count - 1U];
    if (previous->type != MINIGL_RIX_OP_DRAW || previous->two_pass || previous->tiled ||
        previous->choose || previous->filter_split ||
        words_differ(&previous->state, &backend->state, sizeof(backend->state)))
        return 0;
    if (previous->fog_base != fog_base || previous->fog_w_scale != fog_w_scale)
        return 0;
    if (texture0 == NULL)
        return previous->texture_slot == UINT16_MAX;
    return previous->texture_slot == (uint16_t)(texture0 - backend->textures) &&
           previous->texture_incarnation == texture0->incarnation &&
           previous->min_filter == texture0->min_filter &&
           previous->mag_filter == texture0->mag_filter &&
           previous->wrap_s == texture0->wrap_s &&
           previous->wrap_t == texture0->wrap_t &&
           memcmp(&previous->lod[0], lod0, sizeof(*lod0)) == 0;
}

static void backend_record_triangle_constants(const MiniGLRixBackend *backend,
                                              MiniGLRixRecordedOp *op)
{
    const ZZ9KMiniGLPacketSetState *state = &op->state;

    op->scissor.start_x = 0U;
    op->scissor.start_y = 0U;
    op->scissor.end_x = backend->width;
    op->scissor.end_y = backend->height;
    op->scissor.enabled = 1U;
    if ((state->enabled_flags & ZZ9K_MGL_STATE_SCISSOR_TEST) != 0U &&
        !backend_scissor_rect(state, backend->width, backend->height, &op->scissor)) {
        op->scissor_empty = 1U;
        return;
    }
    if (state->depth_near != 0U || state->depth_far != 0x00ffffffU) {
        op->depth_remap = 1U;
        op->depth_base = (float)state->depth_near / 16777215.0f;
        op->depth_scale = ((float)state->depth_far - (float)state->depth_near) /
                          16777215.0f;
    } else {
        op->depth_scale = 1.0f;
    }
}

static int backend_full_rgb_mask(uint32_t color_mask)
{
    return (color_mask & 7U) == 7U;
}

/* Direct packet: the stream bytes of an op that is recorded while a ring slot is
 * free are written into that slot at record time, in the exact order and
 * words flush would have used.  Only a prefix of the packet's ops can be
 * direct; the first op that is not (two-pass, no slot, emission refused)
 * and everything after it stay in the arrays and are appended by flush. */
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define MINIGL_RIX_DIRECT_PACKET 1
#else
#define MINIGL_RIX_DIRECT_PACKET 0
#endif
#define BACKEND_TRIANGLE_HEADER (RIX_OP_TRIANGLE_STREAM | (uint32_t)(RIX_TRIANGLE_WORDS * 4U))
#define BACKEND_TRIANGLE_STRIDE ((RIX_TRIANGLE_WORDS + 1U) * sizeof(uint32_t))


/* The last recorded op is in the held packet (so are all before it). */
static int backend_last_direct(const MiniGLRixBackend *backend)
{
    return backend->packet_held && backend->packet_ops == backend->op_count;
}

/* Room for `count` more descriptors in the held packet (always true while
 * the last op is not direct). */
static int backend_direct_room(const MiniGLRixBackend *backend, size_t count)
{
    return !backend_last_direct(backend) ||
           backend->packet.length + count * BACKEND_TRIANGLE_STRIDE <=
               backend->packet.capacity;
}

/* Holds the first FREE ring slot as BUILDING and writes the frame header into
 * it, only if one is free right now: no retirement poll, feed step or wait. */
static int backend_reserve_packet(MiniGLRixBackend *backend)
{
    RixCmdWriter writer;
    uint8_t *buffer;
    uint8_t index;

    /* A banded target sends each op once per band, at flush. */
    if (!MINIGL_RIX_DIRECT_PACKET || !backend->platform.async_feed || backend->error ||
        backend_banded(backend) ||
        backend->platform.command_capacity <= MINIGL_RIX_TEXTURE_PAGE_BYTES)
        return 0;
    for (index = 0U; index < backend_buffer_count(backend); ++index)
        if (backend->ring_state[index] == MINIGL_RIX_RING_FREE)
            break;
    if (index == backend_buffer_count(backend))
        return 0;
    buffer = backend->platform.command_buffer[index];
    if (buffer == NULL || ((uintptr_t)buffer & (sizeof(uint32_t) - 1U)) != 0U ||
        backend->platform.command_address[index] == 0U)
        return 0;
    rix_cmd_init(&writer, buffer, backend->platform.command_capacity -
                                  MINIGL_RIX_TEXTURE_PAGE_BYTES);
    if (!backend_emit_frame_head(backend, &writer, NULL))
        return 0;
    backend->packet = writer;
    backend->packet_buffer = index;
    backend->packet_ops = 0U;
    backend->packet_held = 1U;
    backend->ring_state[index] = MINIGL_RIX_RING_BUILDING;
    return 1;
}

/* The op just recorded (the last one) goes into the held packet, reserving it
 * if this op starts the packet.  It stays staged when the prefix is already
 * broken, when it is two-pass, or when the packet cannot take it. */
static void backend_direct_op(MiniGLRixBackend *backend)
{
    size_t index = backend->op_count - 1U;
    MiniGLRixRecordedOp *op = &backend->ops[index];
    size_t mark;
    int ok;

    /* Cube, tiled and split-filter ops change their texture or sampler after
     * they are recorded, and an orthographic fog op learns its table from its
     * first primitive (backend_fog_distance). */
    if (op->cube || op->tiled || op->filter_split || op->two_pass ||
        backend->packet_ops != index ||
        (op->type == MINIGL_RIX_OP_DRAW &&
         (op->state.enabled_flags & ZZ9K_MGL_STATE_FOG) != 0U && op->fog_base == 0.0f))
        return;
    if (!backend->packet_held && (index != 0U || !backend_reserve_packet(backend)))
        return;
    mark = backend->packet.length;
    if (op->type == MINIGL_RIX_OP_CLEAR)
        ok = backend_emit_clear(backend, &backend->packet, op, NULL);
    else
        ok = op->inherits_state ||
             backend_emit_state(backend, &backend->packet, op, 0U, 1);
    if (!ok) {
        backend->packet.length = mark;
        backend->packet.failed = 0;
        return;
    }
    backend->packet_mark = mark;
    backend->packet_ops = index + 1U;
}

static int backend_wait_submitted(MiniGLRixBackend *backend);

/* Bring dirty pages up to date before a draw reads them. A texture a recorded draw samples is
 * copied first, so that draw keeps the old image, or the queue is drained
 * when no pages hold a copy.  0 when it cannot. */
static int backend_refresh_dirty(MiniGLRixBackend *backend, MiniGLRixTexture **texture)
{
    MiniGLRixTexture *t = *texture;
    unsigned level;

    if (t->dirty_levels == 0U)
        return 1;
    if (t->pin_count != 0U) {
        MiniGLRixTexture *held[6];
        MiniGLRixTexture *copy;
        unsigned face, count = 0U;

        /* The copy of a cube face may not evict another face: the draw
         * samples any of them, and the rasterizer draws a cube in hardware
         * only while all six are resident. */
        if (t->valid != 1U)
            for (face = 0U; face < 6U; ++face) {
                MiniGLRixTexture *other = backend_texture_face(backend, t->id, (uint8_t)face);

                if (other != NULL && other != t) {
                    ++other->pin_count;
                    held[count++] = other;
                }
            }
        copy = backend_clone_texture(backend, t);
        while (count != 0U)
            if (--held[--count]->pin_count == 0U && held[count]->deleted)
                backend_release_texture(backend, held[count]);
        if (copy != NULL) {
            t = *texture = copy;
        } else {
            minigl_profile_count(MGLP_N_PIN_DRAINS, 1U);
            if (!backend_flush(backend, 1))
                return 0;
            backend->draw_submitted = 1U;
            if (!backend_wait_submitted(backend))
                return 0;
        }
    }
    for (level = 0U; level < MINIGL_RIX_MAX_LEVELS; ++level) {
        const uint32_t *rgba;
        uint16_t source_width, source_height;
        uint32_t width = (uint32_t)t->width >> level, height = (uint32_t)t->height >> level;
        uint32_t offset, cy;

        if ((t->dirty_levels & (1U << level)) == 0U)
            continue;
        width = width != 0U ? width : 1U;
        height = height != 0U ? height : 1U;
        offset = rix_texture_mip_offset(t->width_log2, t->height_log2, (uint8_t)level);
        if (offset == UINT32_MAX || backend->platform.level_source == NULL ||
            !backend->platform.level_source(backend->platform.context, t->id,
                                            t->valid == 1U ? MINIGL_RIX_FACE_2D :
                                                             (uint8_t)(t->valid - 2U),
                                            (uint8_t)level, &rgba, &source_width,
                                            &source_height) ||
            rgba == NULL)
            return 0;
        if (!texture_level_resampled(t, (uint8_t)level)) {
            if (source_width != width || source_height != height ||
                !backend_write_rect(backend, t, offset, rgba, source_width, t->dirty[level].rect))
                return 0;
            t->dirty_levels &= (uint16_t)~(1U << level);
            continue;
        }
        for (cy = 0U; cy < 8U; ++cy) {
            unsigned cells = (unsigned)(t->dirty[level].cells >> (cy * 8U)) & 0xffU;
            unsigned cx = 0U;

            while (cells != 0U) {
                uint32_t left, top, right, bottom, y;
                unsigned first;

                while ((cells & (1U << cx)) == 0U)
                    ++cx;
                first = cx;
                while ((cells & (1U << cx)) != 0U)
                    cells &= ~(1U << cx++);
                left = (first * width + 7U) / 8U;
                right = (cx * width + 7U) / 8U;
                top = (cy * height + 7U) / 8U;
                bottom = ((cy + 1U) * height + 7U) / 8U;
                if (left >= right || top >= bottom)
                    continue;
                texture_resample(g_reduced, (uint16_t)width, (uint16_t)height, rgba, source_width,
                                 source_height, left, top, right, bottom);
                for (y = top; y < bottom; ++y)
                    if (!backend_write_texture(backend, t, offset + y * width + left,
                                               g_reduced + (size_t)(y - top) * (right - left),
                                               right - left))
                        return 0;
                minigl_profile_count(MGLP_N_RIX_UPLOAD_BYTES,
                                     (right - left) * (bottom - top) * 2U);
            }
        }
        t->dirty_levels &= (uint16_t)~(1U << level);
        minigl_profile_count(MGLP_N_RIX_UPLOADS, 1U);
    }
    return 1;
}

/* Whether unit 0 draws the tileable texture `texture` from tiles in the
 * current state, and then in `draw` what they sample.  Where it does not, the
 * reduced image is drawn. */
static int backend_tileable_draw(const MiniGLRixBackend *backend, const MiniGLRixTexture *texture,
                                 MiniGLRixTileDraw *draw)
{
    MiniGLRixTexture full;

    if (!texture->tileable)
        return 0;
    /* What the tiles hold is at the application's size. */
    full = *texture;
    full.levels_resampled = 0U;
    if (framebuffer_texture_loss(&backend->state, &full, 0U) ||
        !texture_border_exact(&full, backend->state.tex_env_mode[0],
                              backend->state.enabled_flags) ||
        backend_tile_plan(backend, &full, draw) != ZZ9K_MGL_FALLBACK_NONE)
        return 0;
    if ((backend->state.gl13_flags & ZZ9K_MGL_GL13_COMBINE) != 0U) {
        const unsigned base = full.lod.base_level;

        /* The one-texel rules judge the base level at its own size. */
        full.width = (uint16_t)((draw->texels_s != 0U ? draw->texels_s :
                                 1U << (draw->width_log2 - base)) << base);
        full.height = (uint16_t)((draw->texels_t != 0U ? draw->texels_t :
                                  1U << (draw->height_log2 - base)) << base);
        if (backend_texture_combine_fallback(backend, &full) != ZZ9K_MGL_FALLBACK_NONE)
            return 0;
    }
    return 1;
}

/* The homogeneous S, T and Q planes (index 0, 1, 2) of a triangle in
 * descriptor space, value at the origin and change per x and per y, and their
 * change from a sample to its diagonal neighbour (x + 1, y + 1), where
 * LodCalculator.v takes the second coordinate it measures the texel step
 * against. */
typedef struct BackendTilePlanes {
    float origin[3], per_x[3], per_y[3];
    float ds, dt, dq;
} BackendTilePlanes;

static int backend_tile_planes(const RixVertex *v, BackendTilePlanes *planes, int exact);

/* Tiles of a tileable texture have at most this many windows over the target
 * for the triangle's plane: 40 MiB if all were distinct. */
#define BACKEND_DRAW_WINDOWS 320U
/* A tileable texture minified by less than this is drawn from tiles even
 * where its reduced image is barely smaller: at about its own size the reduced
 * image puts texels off by one. */
#define BACKEND_DRAW_LEAST 1.5f

/* Whether the old path draws `texture` (tileable) from its reduced image in
 * the current state, and then its LOD state and levels. */
static int backend_reduced_draws(const MiniGLRixBackend *backend,
                                 const MiniGLRixTexture *texture, RixTextureLodState *lod,
                                 uint16_t *needed)
{
    return !framebuffer_texture_loss(&backend->state, texture, 0U) &&
           texture_border_exact(texture, backend->state.tex_env_mode[0],
                                backend->state.enabled_flags) &&
           texture_filter_supported(backend, texture) &&
           ((backend->state.gl13_flags & ZZ9K_MGL_GL13_COMBINE) == 0U ||
            backend_texture_combine_fallback(backend, texture) == ZZ9K_MGL_FALLBACK_NONE) &&
           texture_lod_plan(backend, texture, backend->state.lod_bias[0], lod, needed);
}

/* What backend_draw_reduced needs of `texture` and of its tiles
 * (backend->tile). */
static void backend_choose_set(MiniGLRixBackend *backend, const MiniGLRixTexture *texture,
                               const RixTextureLodState *lod, uint16_t needed)
{
    const MiniGLRixTileDraw *draw = &backend->tile;
    MiniGLRixChoose *choose = &backend->choose;
    uint32_t width = (uint32_t)texture->width >> draw->low;
    uint32_t height = (uint32_t)texture->height >> draw->low;

    choose->id = texture->id;
    choose->side = -1;
    choose->min_filter = texture->min_filter;
    choose->mag_filter = texture->mag_filter;
    choose->wrap_s = texture->wrap_s;
    choose->wrap_t = texture->wrap_t;
    choose->lod = *lod;
    choose->needed = needed;
    choose->texels_s = (float)(draw->texels_s != 0U ? draw->texels_s :
                               1U << (draw->width_log2 - draw->low));
    choose->texels_t = (float)(draw->texels_t != 0U ? draw->texels_t :
                               1U << (draw->height_log2 - draw->low));
    choose->least_s = fmaxf(BACKEND_DRAW_LEAST,
                            choose->texels_s / (float)(width != 0U ? width : 1U));
    choose->least_t = fmaxf(BACKEND_DRAW_LEAST,
                            choose->texels_t / (float)(height != 0U ? height : 1U));
}

/* The side a choose draw takes for the triangle `v` (descriptor space): 1 the
 * reduced image, 0 tiles, -1 either (it has no area).  The reduced image where
 * even the most magnified point of the triangle's plane on the target steps at
 * least least_s and least_t texels a pixel, or where the plane reaches its
 * horizon or more than BACKEND_DRAW_WINDOWS windows on the target.  Only the
 * plane and the target decide, never the triangle's corners, and the plane is
 * that of the vertices as given, not of the 1/32-pixel grid.  A triangle that
 * maps the texture as the last one decided did takes the same side, so that
 * rounding cannot part the two triangles of a flat quad at the limit. */
static int backend_draw_reduced(MiniGLRixBackend *backend, const RixVertex *v)
{
    MiniGLRixChoose *choose = &backend->choose;
    BackendTilePlanes p;
    float lo[6], hi[6], at[4][3], q_most = 0.0f, windows, step_s, step_t;
    unsigned corner, k;
    int area = backend_tile_planes(v, &p, 1);
    int same = choose->side >= 0;

    if (area == 0)
        return -1;
    if (area < 0)
        return 1;
    for (k = 0U; k < 6U; ++k) {
        lo[k] = INFINITY;
        hi[k] = -INFINITY;
    }
    for (corner = 0U; corner < 4U; ++corner) {
        const float x = (corner & 1U) != 0U ? (float)backend->width : 0.0f;
        const float y = (corner & 2U) != 0U ? (float)backend->height : 0.0f;
        const float s = p.origin[0] + p.per_x[0] * x + p.per_y[0] * y;
        const float t = p.origin[1] + p.per_x[1] * x + p.per_y[1] * y;
        const float q = p.origin[2] + p.per_x[2] * x + p.per_y[2] * y;
        float value[6];

        if (!(q > 0.0f))
            return 1;
        value[0] = at[corner][0] = s / q;
        value[1] = at[corner][1] = t / q;
        at[corner][2] = q;
        for (k = 0U; k < 3U; ++k) {
            const float a = at[corner][k], b = choose->at[corner][k];

            same = same && fabsf(a - b) <= 1.0e-3f * (fabsf(a) + fabsf(b)) + 1.0e-5f;
        }
        value[2] = p.per_x[0] * q - s * p.per_x[2];
        value[3] = p.per_y[0] * q - s * p.per_y[2];
        value[4] = p.per_x[1] * q - t * p.per_x[2];
        value[5] = p.per_y[1] * q - t * p.per_y[2];
        for (k = 0U; k < 6U; ++k) {
            lo[k] = fminf(lo[k], value[k]);
            hi[k] = fmaxf(hi[k], value[k]);
        }
        q_most = fmaxf(q_most, q);
    }
    if (same)
        return choose->side;
    windows = (floorf((hi[0] - lo[0]) * choose->texels_s * (1.0f / 128.0f)) + 1.0f) *
              (floorf((hi[1] - lo[1]) * choose->texels_t * (1.0f / 128.0f)) + 1.0f);
    /* The least magnitude of each numerator: 0 where its sign changes. */
    for (k = 2U; k < 6U; ++k)
        lo[k] = lo[k] > 0.0f ? lo[k] : hi[k] < 0.0f ? -hi[k] : 0.0f;
    step_s = fmaxf(lo[2], lo[3]) / (q_most * q_most) * choose->texels_s;
    step_t = fmaxf(lo[4], lo[5]) / (q_most * q_most) * choose->texels_t;
    memcpy(choose->at, at, sizeof(at));
    choose->side = !(windows <= (float)BACKEND_DRAW_WINDOWS) ||
                   (step_s >= choose->least_s && step_t >= choose->least_t);
    return choose->side;
}

static int backend_reopen_op(MiniGLRixBackend *backend, const MiniGLRixRecordedOp *copy);
static void backend_unpin_unused(MiniGLRixBackend *backend, uint16_t slot);

/* Makes `copy`, the current op with another texture side, the current op: in
 * place while it has no triangles, else as a new op. */
static int backend_switch_op(MiniGLRixBackend *backend, MiniGLRixRecordedOp *copy)
{
    MiniGLRixRecordedOp *op = backend->op_count != 0U ?
                              &backend->ops[backend->op_count - 1U] : NULL;
    size_t words;

    if (op != NULL && op->triangle_count == 0U) {
        uint16_t displaced = op->texture_slot;

        words = backend_draw_state_words(backend, op, 0U);
        copy->first_triangle = op->first_triangle;
        copy->triangle_count = 0U;
        copy->inherits_state = 0U;
        *op = *copy;
        if (op->texture_slot < MINIGL_RIX_MAX_TEXTURES &&
            backend->recorded_pins[op->texture_slot] == 0U) {
            backend->recorded_pins[op->texture_slot] = 1U;
            ++backend->textures[op->texture_slot].pin_count;
        }
        backend->command_words_estimate += backend_draw_state_words(backend, op, 0U) - words;
        if (displaced != op->texture_slot)
            backend_unpin_unused(backend, displaced);
        return 1;
    }
    words = 33U + backend_capability_words(backend) +
            ((copy->state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) != 0U ? 2U : 0U) +
            (copy->texture_slot < MINIGL_RIX_MAX_TEXTURES ?
                 backend->textures[copy->texture_slot].page_count : 0U) +
            backend_fog_words(backend, backend->op_count, &copy->state, copy->fog_base,
                              copy->fog_distance);
    if (backend->op_count == MINIGL_RIX_MAX_OPS ||
        backend->command_words_estimate + words > backend_word_budget(backend)) {
        if (!backend_flush(backend, 1))
            return 0;
        backend->draw_submitted = 1U;
    }
    return backend_reopen_op(backend, copy);
}

/* Points the current op of a choose draw at the side of the triangle `v`.  The
 * reduced image is brought up to date when it is first taken. */
static int backend_choose_side(MiniGLRixBackend *backend, const RixVertex *v)
{
    const MiniGLRixChoose *choose = &backend->choose;
    MiniGLRixRecordedOp copy = backend->ops[backend->op_count - 1U];
    int reduced = backend_draw_reduced(backend, v);
    MiniGLRixTexture *texture;

    if (reduced < 0)
        return 1;
    if (!reduced) {
        if (copy.tiled)
            return 1;
        /* backend_tile_target picks the tile. */
        copy.tiled = 1U;
        copy.texture_slot = UINT16_MAX;
        return backend_switch_op(backend, &copy);
    }
    if (!copy.tiled)
        return 1;
    texture = backend_texture(backend, choose->id);
    /* Evicted by tiles of this draw: the tiles stand. */
    if (texture == NULL)
        return 1;
    if (texture->dirty_levels != 0U && !backend_refresh_dirty(backend, &texture))
        return 0;
    copy.tiled = 0U;
    copy.texture_slot = (uint16_t)(texture - backend->textures);
    copy.texture_incarnation = texture->incarnation;
    copy.min_filter = choose->min_filter;
    copy.mag_filter = choose->mag_filter;
    copy.wrap_s = choose->wrap_s;
    copy.wrap_t = choose->wrap_t;
    copy.lod[0] = choose->lod;
    copy.levels_needed[0] = choose->needed;
    backend_touch_texture(backend, texture);
    return backend_switch_op(backend, &copy);
}

static int backend_record_draw(MiniGLRixBackend *backend)
{
    MiniGLRixRecordedOp *op;
    MiniGLRixTexture *texture0 = NULL;
    MiniGLRixTexture *texture1 = NULL;
    size_t state_words;
    RixTextureLodState lod[2];
    uint16_t needed[2] = { 0U, 0U };
    /* The second pass is the unit 1 lightmap or the secondary colour; a draw
     * with both stays on the CPU (backend_gl13_fallback). A secondary draw
     * always alternates the passes: two coplanar triangles of one draw can
     * both pass pass 0, and a batched EQUAL pass 1 would then add the
     * secondary colour to both; a pass 1 that runs first writes no depth,
     * and batched it would test every triangle against the depth from before
     * the draw. The lightmap path keeps its batching. */
    int secondary = (backend->state.gl13_flags & ZZ9K_MGL_GL13_SECONDARY) != 0U;
    int lightmap = (backend->state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) != 0U;
    int two_pass = lightmap || secondary;
    int batched = lightmap && backend_two_pass_batchable(&backend->state);
    int inherits;
    int tiled = 0;
    int split = 0;
    int choose = 0;
    size_t stencil_words =
        (backend->state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) ? 2U : 0U;
    const int fog = (backend->state.enabled_flags & ZZ9K_MGL_STATE_FOG) != 0U;
    const float fog_base = fog ? backend_fog_base(backend, &backend->state) : 0.0f;
    const float fog_w_scale = fog ? backend_fog_w_scale(backend, fog_base) : 1.0f;

    if (backend->op_count == MINIGL_RIX_MAX_OPS)
        return 0;
    memset(lod, 0, sizeof(lod));
    if ((backend->state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) != 0U) {
        texture0 = (backend->state.gl13_flags & ZZ9K_MGL_GL13_CUBE) != 0U ?
            backend_texture_face(backend, backend->bound_texture, backend->cube_face) :
            backend_texture(backend, backend->bound_texture);
        if (texture0 != NULL && backend_tileable_draw(backend, texture0, &backend->tile)) {
            RixTextureLodState reduced_lod;
            uint16_t reduced_needed;

            /* Where the reduced image draws this state too, each triangle
             * takes the one that suits it (backend_choose_side). */
            if (backend_reduced_draws(backend, texture0, &reduced_lod, &reduced_needed)) {
                backend_choose_set(backend, texture0, &reduced_lod, reduced_needed);
                choose = 1;
            }
            /* Not pinned: its pages are not read. */
            backend_touch_texture(backend, texture0);
            tiled = 1;
            texture0 = NULL;
        } else if (texture0 != NULL &&
                   framebuffer_texture_loss(&backend->state, texture0, 0U)) {
            return 0;
        } else if (texture0 != NULL && texture0->tiled) {
            /* The op samples no texture until its first rectangle picks a
             * tile (backend_tile_target). */
            if (backend_tile_plan(backend, texture0, &backend->tile) != ZZ9K_MGL_FALLBACK_NONE ||
                !texture_border_exact(texture0, backend->state.tex_env_mode[0],
                                      backend->state.enabled_flags))
                return 0;
            /* Not pinned (it holds no image), but evicting it would make the
             * next bind upload every level again. */
            backend_touch_texture(backend, texture0);
            tiled = 1;
            texture0 = NULL;
        } else if (texture0 == NULL ||
                   !texture_border_exact(texture0, backend->state.tex_env_mode[0],
                                         backend->state.enabled_flags)) {
            return 0;
        } else if (texture_filter_supported(backend, texture0)) {
            if (!texture_lod_plan(backend, texture0, backend->state.lod_bias[0], &lod[0],
                                  &needed[0]))
                return 0;
        } else if (two_pass ||
                   !backend_filter_split_plan(backend, texture0, &backend->filter_split)) {
            return 0;
        } else {
            /* The op takes a side with its first rectangle (backend_filter_target). */
            split = 1;
        }
    }
    if (lightmap) {
        texture1 = backend_texture(backend, backend->bound_texture1);
        if (texture1 == NULL || texture1->tiled || !texture_filter_supported(backend, texture1) ||
            framebuffer_texture_loss(&backend->state, texture1, 1U) ||
            !texture_border_exact(texture1, GL_MODULATE, backend->state.enabled_flags) ||
            !texture_lod_plan(backend, texture1, backend->state.lod_bias[1], &lod[1],
                              &needed[1]))
            return 0;
    }
    /* The dirty images this draw reads; each stays pinned while the other
     * is refreshed, so that copying one cannot evict it. */
    if (texture0 != NULL && texture0->dirty_levels != 0U) {
        int shared = texture1 == texture0;
        int ok;

        if (texture1 != NULL && !shared)
            ++texture1->pin_count;
        ok = backend_refresh_dirty(backend, &texture0);
        if (texture1 != NULL && !shared)
            --texture1->pin_count;
        if (!ok)
            return 0;
        if (shared)
            texture1 = texture0;
    }
    if (texture1 != NULL && texture1->dirty_levels != 0U) {
        int ok;

        if (texture0 != NULL)
            ++texture0->pin_count;
        ok = backend_refresh_dirty(backend, &texture1);
        if (texture0 != NULL)
            --texture0->pin_count;
        if (!ok)
            return 0;
    }
    inherits = !tiled && !split &&
               backend_op_inherits_state(backend, two_pass, texture0, &lod[0], fog_base,
                                         fog_w_scale);
    state_words = inherits ? 0U :
        batched ? backend_batched_state_words(backend, &backend->state, texture0, texture1) :
        two_pass ? 0U : 33U + backend_capability_words(backend) + stencil_words +
                        (texture0 != NULL ? texture0->page_count : 0U) +
                        backend_fog_words(backend, backend->op_count, &backend->state,
                                          fog_base, NAN);
    /* Every op carries its full state and texture page list, so many small
     * draws (GLQuake's console and HUD: one glBegin per character) fill the
     * command budget through state alone.  Submit what is recorded and start
     * a new buffer rather than refusing the draw: a refusal sent the rest of
     * the frame to the CPU rasterizer.  The new buffer starts without a
     * previous op, so this op carries its state again. */
    if (backend->command_words_estimate + state_words > backend_word_budget(backend)) {
        if (backend->op_count == 0U || !backend_flush(backend, 1))
            return 0;
        inherits = 0;
        state_words =
            batched ? backend_batched_state_words(backend, &backend->state, texture0, texture1) :
            two_pass ? 0U : 33U + backend_capability_words(backend) + stencil_words +
                            (texture0 != NULL ? texture0->page_count : 0U) +
                            backend_fog_words(backend, backend->op_count, &backend->state,
                                              fog_base, NAN);
        if (backend->command_words_estimate + state_words > backend_word_budget(backend))
            return 0;
    }
    op = &backend->ops[backend->op_count];
    memset(op, 0, sizeof(*op));
    op->type = MINIGL_RIX_OP_DRAW;
    op->state = backend->state;
    op->fog_base = fog_base;
    op->fog_w_scale = fog_w_scale;
    if (fog) {
        /* An inheriting op keeps the previous table, and so its distance
         * (backend_fog_distance). */
        op->fog_distance = inherits ? backend->ops[backend->op_count - 1U].fog_distance : NAN;
    }
    op->texture_slot = UINT16_MAX;
    op->texture1_slot = UINT16_MAX;
    op->first_triangle = backend->triangle_count;
    op->two_pass = (uint8_t)two_pass;
    op->secondary = (uint8_t)secondary;
    op->secondary_first = (uint8_t)backend_secondary_first(&backend->state);
    op->batched = (uint8_t)batched;
    op->fogged = (uint8_t)(batched && fog);
    op->inherits_state = (uint8_t)inherits;
    op->cube = (backend->state.gl13_flags & ZZ9K_MGL_GL13_CUBE) != 0U ?
               (uint8_t)(1U + backend->cube_face) : 0U;
    op->tiled = (uint8_t)tiled;
    op->choose = (uint8_t)choose;
    memcpy(op->lod, lod, sizeof(lod));
    op->levels_needed[0] = needed[0];
    op->levels_needed[1] = needed[1];
    backend_record_triangle_constants(backend, op);
    if (texture0 != NULL) {
        op->texture_slot = (uint16_t)(texture0 - backend->textures);
        op->texture_incarnation = texture0->incarnation;
        op->min_filter = texture0->min_filter;
        op->mag_filter = texture0->mag_filter;
        op->wrap_s = texture0->wrap_s;
        op->wrap_t = texture0->wrap_t;
        if (split)
            backend_filter_apply(op, &backend->filter_split, 0U);
        if (backend->recorded_pins[op->texture_slot] == 0U) {
            backend->recorded_pins[op->texture_slot] = 1U;
            ++texture0->pin_count;
        }
        backend_touch_texture(backend, texture0);
    }
    if (texture1 != NULL) {
        op->texture1_slot = (uint16_t)(texture1 - backend->textures);
        op->texture1_incarnation = texture1->incarnation;
        op->texture1_min_filter = texture1->min_filter;
        op->texture1_mag_filter = texture1->mag_filter;
        op->texture1_wrap_s = texture1->wrap_s;
        op->texture1_wrap_t = texture1->wrap_t;
        if (backend->recorded_pins[op->texture1_slot] == 0U) {
            backend->recorded_pins[op->texture1_slot] = 1U;
            ++texture1->pin_count;
        }
        backend_touch_texture(backend, texture1);
    }
    backend->command_words_estimate += state_words;
    ++backend->op_count;
    backend_direct_op(backend);
    return 1;
}

int minigl_rix_backend_begin_draw(MiniGLRixBackend *backend, uint16_t width,
                                  uint16_t height, uint32_t color_address,
                                  uint32_t depth_address)
{
    RixFragmentState fragment;
    RixTexEnvState environment;
    ZZ9KMiniGLPacketSetState mapped_state;
    uint32_t features;

    if (backend == NULL)
        return 0;
    backend->reject_stage = MINIGL_RIX_REJECT_UNAVAILABLE;
    if (!minigl_rix_backend_available(backend) || width == 0U || height == 0U)
        return 0;
    if ((backend->state.gl13_flags != 0U &&
         backend_gl13_fallback(backend) != ZZ9K_MGL_FALLBACK_NONE) ||
        backend->state.feature_flags != 0U) {
        backend->reject_stage = MINIGL_RIX_REJECT_STATE;
        return 0;
    }
    if (!backend_fog_supported(backend) ||
        !backend_blend_equation_ok(backend, &backend->state)) {
        backend->reject_stage = MINIGL_RIX_REJECT_STATE;
        return 0;
    }
    if ((backend->stencil_target_address != 0U ||
         (backend->state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) != 0U) &&
        !backend_stencil_target_valid(backend, width, height))
        return 0;
    mapped_state = backend->state;
    if (!backend_color_mask_ok(backend, mapped_state.color_mask)) {
        backend->reject_stage = MINIGL_RIX_REJECT_STATE;
        return 0;
    }
    if ((mapped_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) != 0U) {
        backend->reject_stage = MINIGL_RIX_REJECT_MULTITEXTURE;
        /* A second pass would observe stencil modified by the first. */
        if ((mapped_state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) != 0U ||
            !backend_multitexture_supported(backend))
            return 0;
        mapped_state.enabled_flags &= ~ZZ9K_MGL_STATE_TEXTURE_2D_1;
    }
    backend->reject_stage = MINIGL_RIX_REJECT_STATE;
    if (!backend_maps_state(&mapped_state, &fragment, &environment, &features))
        return 0;
    backend->reject_stage = MINIGL_RIX_REJECT_TARGET_FLUSH;
    if (backend->frame_active &&
        backend_target_changed(backend, width, height, color_address, depth_address) &&
        !backend_flush(backend, 0))
        return 0;
    backend->reject_stage = MINIGL_RIX_REJECT_START_FRAME;
    if (!backend->frame_active &&
        !backend_start_frame(backend, width, height, color_address, depth_address))
        return 0;
    backend->reject_stage = MINIGL_RIX_REJECT_OP_FLUSH;
    if (backend->op_count == MINIGL_RIX_MAX_OPS &&
        !backend_flush(backend, 1))
        return 0;
    backend->reject_stage = MINIGL_RIX_REJECT_RECORD;
    backend->cube_face = 0U;
    backend->tile_regions = 0U;
    backend->draw_first_op = (uint16_t)backend->op_count;
    if (!backend_record_draw(backend))
        return 0;
    backend->reject_stage = MINIGL_RIX_REJECT_NONE;
    backend->draw_submitted = 0U;
    backend->collecting = 1U;
    return 1;
}

/* The full-descriptor copy for a second texture pass is hot.  Keep it local
 * rather than calling the generic 156-byte memcpy, which ARM GCC leaves as a
 * call here.  The fixed three-word loop keeps the copy inline without
 * changing any descriptor word. */
static void backend_copy_triangle(RixTriangle *dst, const RixTriangle *src)
{
    size_t i;

    for (i = 0U; i < RIX_TRIANGLE_WORDS; i += 3U) {
        dst->words[i] = src->words[i];
        dst->words[i + 1U] = src->words[i + 1U];
        dst->words[i + 2U] = src->words[i + 2U];
    }
}

/* Appends one prepared descriptor (header and 39 words) to the held packet;
 * the direct op's room was checked by the caller's flush rule. */
static int backend_direct_put(MiniGLRixBackend *backend, const RixTriangle *source)
{
    uint8_t *slot;

    if (!backend_direct_room(backend, 1U))
        return 0;
    slot = backend->packet.bytes + backend->packet.length;
    memcpy(slot, &(const uint32_t){BACKEND_TRIANGLE_HEADER}, sizeof(uint32_t));
    backend_copy_triangle((RixTriangle *)(void *)(slot + sizeof(uint32_t)), source);
    backend->packet.length += BACKEND_TRIANGLE_STRIDE;
    return 1;
}

/* The S16.15 coordinate the TMU computes holds magnitudes below 2^16.  A
 * mirrored or border axis cannot take a coordinate much beyond that: a
 * border tap would wrap back into the image.  Half the range is allowed. */
#define BACKEND_TEXCOORD_LIMIT 32768.0f

/* Two ranges of the TMU's interpolation limit how far a triangle's texture
 * coordinates may reach (rtl/rasterix/RasterIX: AttributeInterpolationX and
 * ExponentNormalizer in AttributePerspectiveCorrectionX).  The planes hold s,
 * t and q times w / |w| in S3.28 accumulators that wrap at +-8.  The perspective
 * unit then shifts s and q left by the k that normalises q and keeps s * 2^k
 * below 128, so s / q wraps at 128 / (q * 2^k): 16 to 32 repeats, and 27.7 when
 * w is the same at the three vertices (q * 2^k is then 4.62 everywhere).  A wrap
 * makes the texture jump by twice that many repeats, a fraction of one out of
 * phase.  RasterIX takes the mip level from the step to the pixel's diagonal
 * neighbour, so the pixel before a wrap reads the jump as a step of dozens of
 * texels and selects a far coarser level, on a whole row and a whole column of
 * a quad.  Legacy setup subtracts whole tiles from coordinates beyond +-4 but
 * keeps magnitudes up to the span of the triangle: 26 repeats at unit w leave
 * about -15 in the planes, which wraps the accumulators. */

/* Beyond this magnitude after the legacy adjustment the plain repeat draws
 * below are shifted to their centre and scaled; up to it the adjustment is
 * exact and stays in use. */
#define BACKEND_TEXCOORD_TILED_LIMIT 6.0f

/* The largest s / t magnitude a triangle may keep once it is centred.  The
 * wrap of s / q is 27.7 for equal w, 16 otherwise, less a pixel step of the
 * neighbour that the mip level reads. */
#define BACKEND_TEXCOORD_REPEAT_FLAT 27.0f
#define BACKEND_TEXCOORD_REPEAT 15.0f

/* The scale factor of the one rule for homogeneous coordinates: a power of
 * two that brings `extent`, the largest magnitude of S, T and Q, to [2, 4).
 * 0 when `extent` is zero or not finite, or when the factor is beyond the
 * float exponent range. */
static int backend_scale_range_ok(float extent)
{
    int exp;

    if (!(extent > 0.0f) || !isfinite(extent))
        return 0;
    (void)frexpf(extent, &exp);
    return isfinite(ldexpf(1.0f, 2 - exp));
}

/* Scale the texture coordinates and q of every vertex by a power of two that
 * brings `extent`, their largest magnitude, to [2, 4), up or down.  Returns 0
 * with the vertices unchanged when that is not possible. */
static int backend_scale_texcoords(RixVertex *v, unsigned count, float extent)
{
    float scale;
    int exp;
    unsigned i;

    if (!backend_scale_range_ok(extent))
        return 0;
    (void)frexpf(extent, &exp);
    scale = ldexpf(1.0f, 2 - exp);
    for (i = 0U; i < count; ++i) {
        v[i].s *= scale;
        v[i].t *= scale;
        v[i].q *= scale;
    }
    return 1;
}

/* A triangle of a draw that repeats on both axes with unit q, whose
 * coordinates the legacy whole-tile adjustment of setup would leave beyond
 * BACKEND_TEXCOORD_TILED_LIMIT: subtract the whole repeats of its centre
 * (the sampling does not change), which leaves half its span, and scale s, t
 * and q together by a power of two so the planes stay below 4.  Returns 0,
 * with the vertices unchanged, when the half span is beyond what the TMU
 * holds.  Every other triangle keeps the legacy adjustment. */
static int backend_tile_texcoords(uint16_t wrap_s, uint16_t wrap_t, RixVertex *v,
                                  unsigned count)
{
    float min_s, max_s, min_t, max_t, shift_s, shift_t, extent = 0.0f;
    unsigned i;

    if (count != 3U || wrap_s != GL_REPEAT || wrap_t != GL_REPEAT ||
        !rix_setup_texture_exceeds(v, count, BACKEND_TEXCOORD_TILED_LIMIT))
        return 1;
    min_s = max_s = v[0].s;
    min_t = max_t = v[0].t;
    for (i = 0U; i < count; ++i) {
        if (v[i].q != 1.0f || !isfinite(v[i].s) || !isfinite(v[i].t))
            return 1;
        if (v[i].s < min_s) min_s = v[i].s;
        if (v[i].s > max_s) max_s = v[i].s;
        if (v[i].t < min_t) min_t = v[i].t;
        if (v[i].t > max_t) max_t = v[i].t;
    }
    shift_s = roundf(0.5f * (min_s + max_s));
    shift_t = roundf(0.5f * (min_t + max_t));
    for (i = 0U; i < count; ++i) {
        float s = fabsf(v[i].s - shift_s), t = fabsf(v[i].t - shift_t);

        if (s > extent) extent = s;
        if (t > extent) extent = t;
    }
    if (!(extent <= (v[0].w == v[1].w && v[1].w == v[2].w ? BACKEND_TEXCOORD_REPEAT_FLAT :
                                                           BACKEND_TEXCOORD_REPEAT)))
        return 0;
    for (i = 0U; i < count; ++i) {
        v[i].s -= shift_s;
        v[i].t -= shift_t;
    }
    if (extent > 4.0f)
        backend_scale_texcoords(v, count, extent);
    return 1;
}

/* Homogeneous coordinates all below this are tiny for the S3.28 converter. */
#define BACKEND_TEXCOORD_SMALL 0.125f

/* A projective triangle (a texture matrix or texgen Q) whose S, T and Q are
 * all tiny reaches the converter as zeros.  Scale them up by the common rule
 * so S/Q and T/Q survive; triangles of ordinary size are left as they are. */
static __attribute__((noinline, cold)) void backend_lift_small_projective(RixVertex *v,
                                                                         unsigned count)
{
    float extent = 0.0f;
    unsigned i;

    for (i = 0U; i < count; ++i) {
        float s = fabsf(v[i].s), t = fabsf(v[i].t), q = fabsf(v[i].q);

        if (!isfinite(s) || !isfinite(t) || !isfinite(q))
            return;
        if (s > extent) extent = s;
        if (t > extent) extent = t;
        if (q > extent) extent = q;
    }
    if (extent > 0.0f && extent < BACKEND_TEXCOORD_SMALL)
        (void)backend_scale_texcoords(v, count, extent);
}

/* glPolygonOffset for a filled triangle in window coordinates: factor times
 * the larger depth slope plus units steps of RasterIX's Z16 buffer.  Window
 * depth is an affine plane in screen space, so adding the bias to the three
 * vertices moves every fragment by it.  The offset applies to filled
 * polygons only: polygon modes other than fill stay on the CPU, and the
 * triangles of point squares and lines (primitive_triangles) keep their
 * depth.  GL clamps the biased depth per fragment, and so does
 * RasterIX: its perspective-correction stage saturates the interpolated
 * S1.30 depth to [0, 1] before the depth test, so the vertices keep the
 * unclamped plane.  Window depth lies in [0, 1], so a bias in (-1, 1) keeps
 * every vertex inside S1.30's (-2, 2).  A bias of -1 or less (or 1 or more)
 * takes every fragment to 0 (or 1), which a flat plane gives exactly; an
 * edge-on triangle's slope term reaches that easily.  A bias that is not a
 * number leaves the depth alone. */
static void backend_polygon_offset(const MiniGLRixBackend *backend,
                                   const ZZ9KMiniGLPacketSetState *state, RixVertex *v)
{
    float bias = state->polygon_offset_units * (1.0f / 65535.0f);
    float area;
    unsigned index;

    if (backend->primitive_triangles ||
        (state->enabled_flags & ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL) == 0U ||
        (state->polygon_offset_factor == 0.0f && state->polygon_offset_units == 0.0f))
        return;
    area = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y);
    if (state->polygon_offset_factor != 0.0f && area != 0.0f) {
        float dzdx = ((v[1].z - v[0].z) * (v[2].y - v[0].y) -
                      (v[2].z - v[0].z) * (v[1].y - v[0].y)) / area;
        float dzdy = ((v[1].x - v[0].x) * (v[2].z - v[0].z) -
                      (v[2].x - v[0].x) * (v[1].z - v[0].z)) / area;
        bias += state->polygon_offset_factor * fmaxf(fabsf(dzdx), fabsf(dzdy));
    }
    if (bias != bias)
        return;
    for (index = 0U; index < 3U; ++index)
        v[index].z = bias <= -1.0f ? 0.0f : bias >= 1.0f ? 1.0f : v[index].z + bias;
}

/* Legacy setup subtracts whole tiles for large coordinates. That only
 * preserves sampling on a repeating axis with unit Q: on a mirrored axis an
 * odd number of tiles flips the parity, and a border or clamped axis has no
 * tile to subtract.  Scale homogeneous S,T,Q together to keep the ratios
 * while avoiding that adjustment.  GL_COMBINE draws and draws with a
 * mirrored or border wrap need it; the classic repeat and clamp draws of an
 * image without those wraps keep the legacy adjustment, except the plain
 * repeat draws of backend_tile_texcoords.  Returns 0 when a
 * mirrored or border axis has a vertex ratio beyond BACKEND_TEXCOORD_LIMIT
 * (or not a finite one), which the TMU would not sample as the CPU does, and
 * when a repeating triangle spans more repeats than the TMU holds while
 * `may_reject` is set.  Once a continuing flush has submitted part of the
 * draw, a CPU redraw would draw that part twice, so such a triangle then
 * keeps what the draw did before backend_tile_texcoords existed: the legacy
 * adjustment, or the scaling of a GL_COMBINE draw.  backend_add_triangle
 * first tries such a triangle in rectangles (backend_split_regions). */
static int backend_prepare_texcoords(uint16_t wrap_s, uint16_t wrap_t, int combine,
                                     int may_reject, RixVertex *v, unsigned count)
{
    int extended_s = wrap_extended(wrap_s), extended_t = wrap_extended(wrap_t);
    float extent = 4.0f;
    int projective = 0;
    unsigned i;

    if (__builtin_expect(v[0].q != 1.0f || (count > 1U && (v[1].q != 1.0f || v[2].q != 1.0f)), 0))
        backend_lift_small_projective(v, count);

    if (!combine && !extended_s && !extended_t)
        return backend_tile_texcoords(wrap_s, wrap_t, v, count) || !may_reject;
    for (i = 0U; i < count; ++i) {
        float s = fabsf(v[i].s), t = fabsf(v[i].t), q = fabsf(v[i].q);

        if ((extended_s && !(s < BACKEND_TEXCOORD_LIMIT * q)) ||
            (extended_t && !(t < BACKEND_TEXCOORD_LIMIT * q)))
            return 0;
        if (s > extent) extent = s;
        if (t > extent) extent = t;
        projective |= v[i].q != 1.0f;
    }
    if (extent == 4.0f || !isfinite(extent))
        return 1;
    if (!projective && wrap_s == GL_REPEAT && wrap_t == GL_REPEAT &&
        backend_tile_texcoords(wrap_s, wrap_t, v, count))
        return 1;
    if (may_reject && !projective && wrap_s == GL_REPEAT && wrap_t == GL_REPEAT)
        return 0;
    backend_scale_texcoords(v, count, extent);
    return 1;
}

/* S, T and Q of a cube face are one projective coordinate.  Setup subtracts
 * whole tiles from S and T above 4 and leaves Q alone, which would change
 * S/Q, and the converter that feeds the TMU holds S, T and Q as S3.28, so a
 * triangle whose values are all tiny rounds to zero and every texel is read
 * at (0, 0).  Scale all three by the same power of two so the largest
 * magnitude lands in [2, 4), up or down; the ratios do not move.  Faces are
 * clamped, so the ratio itself stays in [0, 1].  A triangle that cannot be
 * scaled that way (not finite, or beyond the float exponent range) is
 * refused: minigl_rix_backend_cube_scale_ok lets the caller know first. */
static __attribute__((noinline, cold)) int backend_scale_cube_coords(RixVertex *v, unsigned count)
{
    float extent = 0.0f;
    unsigned i;

    for (i = 0U; i < count; ++i) {
        float s = fabsf(v[i].s), t = fabsf(v[i].t), q = fabsf(v[i].q);

        if (!isfinite(v[i].s) || !isfinite(v[i].t) || !(v[i].q > 0.0f))
            return 0;
        if (s > extent) extent = s;
        if (t > extent) extent = t;
        if (q > extent) extent = q;
    }
    return backend_scale_texcoords(v, count, extent);
}

int minigl_rix_backend_cube_scale_ok(float extent)
{
    return backend_scale_range_ok(extent);
}

static void backend_unpin_unused(MiniGLRixBackend *backend, uint16_t slot);

int minigl_rix_backend_cube_face(MiniGLRixBackend *backend, uint8_t face)
{
    MiniGLRixRecordedOp *op;
    MiniGLRixTexture *texture;
    RixTextureLodState lod;
    uint16_t needed;

    if (backend == NULL || !backend->collecting || face > 5U)
        return 0;
    op = &backend->ops[backend->op_count - 1U];
    if (!op->cube)
        return 0;
    if (op->cube == 1U + face)
        return 1;
    backend->cube_face = face;
    texture = backend_texture_face(backend, backend->bound_texture, face);
    if (texture == NULL ||
        backend_texture_fallback(backend, texture,
                                 (backend->state.gl13_flags & ZZ9K_MGL_GL13_COMBINE) != 0U) !=
            ZZ9K_MGL_FALLBACK_NONE ||
        !texture_lod_plan(backend, texture, backend->state.lod_bias[0], &lod, &needed))
        return 0;
    if (texture->dirty_levels != 0U) {
        if (!backend_refresh_dirty(backend, &texture))
            return 0;
        /* It submitted what was recorded to get the pages back. */
        if (backend->op_count == 0U)
            return backend_record_draw(backend);
        op = &backend->ops[backend->op_count - 1U];
    }
    if (op->triangle_count == 0U) {
        uint16_t slot = (uint16_t)(texture - backend->textures);
        uint16_t displaced = op->texture_slot;

        /* begin_draw recorded whatever cube_face was then, usually +X.
         * A same-slot inherit must not survive a retarget: the emit would
         * keep the previous face's pages. */
        if (op->inherits_state && op->texture_slot != slot) {
            size_t stencil_words =
                (backend->state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) ? 2U : 0U;

            op->inherits_state = 0U;
            backend->command_words_estimate +=
                33U + backend_capability_words(backend) + stencil_words + texture->page_count +
                backend_fog_words(backend, (size_t)(op - backend->ops), &op->state,
                                  op->fog_base, op->fog_distance);
        }
        op->texture_slot = slot;
        op->texture_incarnation = texture->incarnation;
        op->min_filter = texture->min_filter;
        op->mag_filter = texture->mag_filter;
        op->wrap_s = texture->wrap_s;
        op->wrap_t = texture->wrap_t;
        op->lod[0] = lod;
        op->levels_needed[0] = needed;
        op->cube = (uint8_t)(1U + face);
        if (backend->recorded_pins[op->texture_slot] == 0U) {
            backend->recorded_pins[op->texture_slot] = 1U;
            ++texture->pin_count;
        }
        if (displaced != slot)
            backend_unpin_unused(backend, displaced);
        backend_touch_texture(backend, texture);
        return 1;
    }
    if (backend->op_count == MINIGL_RIX_MAX_OPS && !backend_flush(backend, 1))
        return 0;
    return backend_record_draw(backend);
}

/* Tie rules of edge_rules, two bits per edge function of a descriptor (edge
 * 0 is opposite the first vertex): keep RasterIX's rule, or cover (INCLUDE)
 * or leave out (EXCLUDE) a sample whose edge function is exactly 0. */
#define BACKEND_EDGE_KEEP 0U
#define BACKEND_EDGE_INCLUDE 1U
#define BACKEND_EDGE_EXCLUDE 2U
#define BACKEND_EDGES(e0, e1, e2) ((uint8_t)((e0) | ((e1) << 2) | ((e2) << 4)))

/* Rasterizer.v covers a sample when every edge function W is positive, or 0
 * on an edge it calls inclusive (rix_coverage_test.c).  W is an exact
 * integer, so W + 1 covers W == 0 on any edge and W - 1 leaves it out. */
static void backend_apply_edge_rules(RixTriangle *triangle, uint8_t rules)
{
    unsigned int edge;

    for (edge = 0U; edge < 3U; ++edge) {
        unsigned int rule = (rules >> (2U * edge)) & 3U;
        int32_t inc_x = (int32_t)triangle->words[RIX_WORD_W_X + edge];
        int32_t inc_y = (int32_t)triangle->words[RIX_WORD_W_Y + edge];
        int inclusive = inc_x > 0 || (inc_x == 0 && inc_y > 0);

        if (rule == BACKEND_EDGE_INCLUDE && !inclusive)
            triangle->words[RIX_WORD_W_INIT + edge] += 1U;
        else if (rule == BACKEND_EDGE_EXCLUDE && inclusive)
            triangle->words[RIX_WORD_W_INIT + edge] -= 1U;
    }
}

/* A repeating triangle with unit Q that spans more repeats than the TMU holds
 * is drawn as the same triangle several times, each descriptor's bounding box
 * cut to one rectangle of its own and the texture coordinates moved by whole
 * repeats for that rectangle (backend_split_regions).  The edges stay those of
 * the whole triangle and the rectangles partition its bounding box, so every
 * sample is covered exactly as before, once.  At most this many rectangles. */
#define BACKEND_REGIONS_MAX 64U

/* Where a rectangle of a tiled draw samples: the tile whose level 0 is
 * application level `base` and whose windows are x and y (0 on an axis the
 * tile holds whole), the application levels first..last the TMU can read
 * there, and per axis the tile coordinate scale * (c - shift * q) -
 * offset * q of the application's c (s or t). */
typedef struct BackendTileFit {
    uint8_t base, first, last;
    /* MINIGL_RIX_TILE_*, and the tile's log2 sides. */
    uint8_t axes, side_s, side_t;
    uint16_t x, y;
    float scale_s, shift_s, offset_s;
    float scale_t, shift_t, offset_t;
} BackendTileFit;

typedef struct BackendRegion {
    RixScissor rect;
    float shift_s, shift_t, shift_s1, shift_t1;
    BackendTileFit tile;
} BackendRegion;

static int backend_add_triangle(MiniGLRixBackend *backend, const MiniGLRixVertex *a,
                                const MiniGLRixVertex *b, const MiniGLRixVertex *c,
                                const BackendRegion *region);

/* A pass that repeats on both axes with unit Q at every vertex. */
static int backend_unit_repeat(uint16_t wrap_s, uint16_t wrap_t, const RixVertex *v)
{
    return wrap_s == GL_REPEAT && wrap_t == GL_REPEAT &&
           v[0].q == 1.0f && v[1].q == 1.0f && v[2].q == 1.0f;
}

/* Centres such a pass as backend_tile_texcoords does and returns 0, or
 * returns 1 with `v` unchanged when the pass spans more repeats than that can
 * centre (backend_prepare_texcoords would refuse it or leave it to the legacy
 * adjustment).  Centring twice changes nothing, so prepare may follow. */
static int backend_repeat_too_wide(uint16_t wrap_s, uint16_t wrap_t, RixVertex *v)
{
    return backend_unit_repeat(wrap_s, wrap_t, v) && !backend_tile_texcoords(wrap_s, wrap_t, v, 3U);
}

typedef struct BackendClipVertex {
    float x, y, b[3];
} BackendClipVertex;

/* Sutherland-Hodgman against one side: keep where sign * (coordinate - at)
 * >= 0 on axis 0 (x) or 1 (y). */
static unsigned backend_clip_side(const BackendClipVertex *in, unsigned count,
                                  BackendClipVertex *out, unsigned axis, float at, float sign)
{
    unsigned i, n = 0U;

    for (i = 0U; i < count; ++i) {
        const BackendClipVertex *p = &in[i], *q = &in[(i + 1U) % count];
        float dp = sign * ((axis == 0U ? p->x : p->y) - at);
        float dq = sign * ((axis == 0U ? q->x : q->y) - at);

        if (dp >= 0.0f)
            out[n++] = *p;
        if ((dp >= 0.0f) != (dq >= 0.0f)) {
            float f = dp / (dp - dq);
            unsigned k;

            out[n].x = p->x + (q->x - p->x) * f;
            out[n].y = p->y + (q->y - p->y) * f;
            for (k = 0U; k < 3U; ++k)
                out[n].b[k] = p->b[k] + (q->b[k] - p->b[k]) * f;
            ++n;
        }
    }
    return n;
}

/* rix_setup.c's rix_fixed_coordinate: RasterIX's 1/32-pixel vertex grid. */
static int32_t backend_fixed_coordinate(float value)
{
    return (int32_t)(value * 32.0f + 0.5f);
}

/* The triangle `v` as setup sees it, its vertices on the 1/32-pixel grid that
 * both its edges and its planes come from, clipped to the box of the samples
 * of the pixel rectangle [x0, x1) x [y0, y1) (descriptor space, samples at the
 * integer positions).  The polygon is left in poly[0], each corner with its
 * barycentric weights; returns its corner count, 0 when nothing is left.
 * The box grows by `margin` on each side. */
static unsigned backend_region_polygon(const RixVertex *v, int x0, int y0, int x1, int y1,
                                       float margin, BackendClipVertex poly[2][10])
{
    unsigned count = 3U, i, k;

    for (i = 0U; i < 3U; ++i) {
        poly[0][i].x = (float)backend_fixed_coordinate(v[i].x) * (1.0f / 32.0f);
        poly[0][i].y = (float)backend_fixed_coordinate(v[i].y) * (1.0f / 32.0f);
        for (k = 0U; k < 3U; ++k)
            poly[0][i].b[k] = i == k ? 1.0f : 0.0f;
    }
    count = backend_clip_side(poly[0], count, poly[1], 0U, (float)x0 - margin, 1.0f);
    count = count != 0U ? backend_clip_side(poly[1], count, poly[0], 0U,
                                            (float)(x1 - 1) + margin, -1.0f) : 0U;
    count = count != 0U ? backend_clip_side(poly[0], count, poly[1], 1U,
                                            (float)y0 - margin, 1.0f) : 0U;
    return count != 0U ? backend_clip_side(poly[1], count, poly[0], 1U,
                                           (float)(y1 - 1) + margin, -1.0f) : 0U;
}

/* The range of s / q and t / q the triangle `v` takes at the samples of the
 * pixel rectangle [x0, x1) x [y0, y1): the projective coordinates at the
 * corners of backend_region_polygon, where a ratio of two planes takes its
 * extremes.  range[] is min s, max s, min t, max t.  Returns 0 when nothing is
 * left, -1 when a coordinate is not finite there. */
static int backend_region_range(const RixVertex *v, int x0, int y0, int x1, int y1,
                                float range[4])
{
    BackendClipVertex poly[2][10];
    unsigned count = backend_region_polygon(v, x0, y0, x1, y1, 0.0f, poly), i;

    if (count == 0U)
        return 0;
    range[0] = range[2] = INFINITY;
    range[1] = range[3] = -INFINITY;
    for (i = 0U; i < count; ++i) {
        const float *b = poly[0][i].b;
        float q = b[0] * v[0].q * v[0].w + b[1] * v[1].q * v[1].w + b[2] * v[2].q * v[2].w;
        float s = (b[0] * v[0].s * v[0].w + b[1] * v[1].s * v[1].w + b[2] * v[2].s * v[2].w) / q;
        float t = (b[0] * v[0].t * v[0].w + b[1] * v[1].t * v[1].w + b[2] * v[2].t * v[2].w) / q;

        if (!isfinite(s) || !isfinite(t))
            return -1;
        range[0] = fminf(range[0], s);
        range[1] = fmaxf(range[1], s);
        range[2] = fminf(range[2], t);
        range[3] = fmaxf(range[3], t);
    }
    return 1;
}

/* Whether one pass of the triangle fits the TMU in the rectangle, centred:
 * half its span of s / q and t / q within what backend_tile_texcoords
 * allows.  The whole repeats to subtract go to shift[]. */
static int backend_region_pass_fits(const RixVertex *v, int x0, int y0, int x1, int y1,
                                    float shift[2])
{
    float range[4];
    float limit = v[0].w == v[1].w && v[1].w == v[2].w ? BACKEND_TEXCOORD_REPEAT_FLAT :
                                                         BACKEND_TEXCOORD_REPEAT;
    int covered = backend_region_range(v, x0, y0, x1, y1, range);

    shift[0] = shift[1] = 0.0f;
    if (covered <= 0)
        return covered == 0;
    if (!(range[1] - range[0] <= 2.0f * limit) || !(range[3] - range[2] <= 2.0f * limit))
        return 0;
    shift[0] = roundf(0.5f * (range[0] + range[1]));
    shift[1] = roundf(0.5f * (range[2] + range[3]));
    return 1;
}

/* The rectangles of backend_split_regions: [x0, x1) x [y0, y1) when both
 * repeating passes fit there, else its halves across its longer side.
 * Returns 0 when a rectangle of one sample does not fit or there would be
 * more than BACKEND_REGIONS_MAX of them. */
static int backend_collect_regions(const RixVertex *v, const RixVertex *v1, int x0, int y0,
                                   int x1, int y1, BackendRegion *regions, unsigned *count)
{
    float shift[2] = { 0.0f, 0.0f }, shift1[2] = { 0.0f, 0.0f };

    if ((v == NULL || backend_region_pass_fits(v, x0, y0, x1, y1, shift)) &&
        (v1 == NULL || backend_region_pass_fits(v1, x0, y0, x1, y1, shift1))) {
        BackendRegion *region;

        if (*count == BACKEND_REGIONS_MAX)
            return 0;
        region = &regions[(*count)++];
        region->rect = (RixScissor){ (uint16_t)x0, (uint16_t)y0, (uint16_t)x1, (uint16_t)y1, 1U };
        region->shift_s = shift[0];
        region->shift_t = shift[1];
        region->shift_s1 = shift1[0];
        region->shift_t1 = shift1[1];
        return 1;
    }
    if (x1 - x0 <= 1 && y1 - y0 <= 1)
        return 0;
    if (x1 - x0 >= y1 - y0) {
        int mid = x0 + (x1 - x0) / 2;

        return backend_collect_regions(v, v1, x0, y0, mid, y1, regions, count) &&
               backend_collect_regions(v, v1, mid, y0, x1, y1, regions, count);
    }
    {
        int mid = y0 + (y1 - y0) / 2;

        return backend_collect_regions(v, v1, x0, y0, x1, mid, regions, count) &&
               backend_collect_regions(v, v1, x0, mid, x1, y1, regions, count);
    }
}

/* The pixels setup would visit for the triangle at `position`: its bounding
 * box on the 1/32-pixel grid, cut to the op's scissor and the target, as
 * x0, y0, x1, y1 (end exclusive).  0 when that is empty. */
static int backend_region_box(const MiniGLRixBackend *backend, const MiniGLRixRecordedOp *op,
                              const RixVertex *position, int box[4])
{
    int32_t min_x = INT32_MAX, min_y = INT32_MAX, max_x = INT32_MIN, max_y = INT32_MIN;
    unsigned i;

    for (i = 0U; i < 3U; ++i) {
        int32_t fx = backend_fixed_coordinate(position[i].x);
        int32_t fy = backend_fixed_coordinate(position[i].y);

        min_x = fx < min_x ? fx : min_x;
        min_y = fy < min_y ? fy : min_y;
        max_x = fx > max_x ? fx : max_x;
        max_y = fy > max_y ? fy : max_y;
    }
    box[0] = (min_x + 16) >> 5;
    box[1] = (min_y + 16) >> 5;
    box[2] = (max_x + 48) >> 5;
    box[3] = (max_y + 48) >> 5;
    if (op->scissor.enabled) {
        box[0] = box[0] > op->scissor.start_x ? box[0] : op->scissor.start_x;
        box[1] = box[1] > op->scissor.start_y ? box[1] : op->scissor.start_y;
        box[2] = box[2] < op->scissor.end_x ? box[2] : op->scissor.end_x;
        box[3] = box[3] < op->scissor.end_y ? box[3] : op->scissor.end_y;
    }
    box[0] = box[0] > 0 ? box[0] : 0;
    box[1] = box[1] > 0 ? box[1] : 0;
    box[2] = box[2] < (int)backend->width ? box[2] : (int)backend->width;
    box[3] = box[3] < (int)backend->height ? box[3] : (int)backend->height;
    return box[0] < box[2] && box[1] < box[3];
}

/* Draws a/b/c, whose descriptor-space vertices are `v` and `v1` (the
 * repeating pass of the first and of the second texture; either may be NULL
 * when that pass fits as it is), as one descriptor per rectangle of
 * backend_collect_regions over the pixels setup would visit: its bounding
 * box, cut to the op's scissor and the target.  Returns -1, with nothing
 * recorded, when the rectangles do not fit; otherwise what recording them
 * returned. */
static int backend_split_regions(MiniGLRixBackend *backend, const MiniGLRixRecordedOp *op,
                                 const MiniGLRixVertex *a, const MiniGLRixVertex *b,
                                 const MiniGLRixVertex *c, const RixVertex *v,
                                 const RixVertex *v1)
{
    BackendRegion regions[BACKEND_REGIONS_MAX];
    int box[4];
    unsigned count = 0U, i;

    if (!backend_region_box(backend, op, v != NULL ? v : v1, box)) {
        minigl_profile_count(MGLP_N_CULLED, 1U);
        return 1;
    }
    if (!backend_collect_regions(v, v1, box[0], box[1], box[2], box[3], regions, &count))
        return -1;
    for (i = 0U; i < count; ++i)
        if (!backend_add_triangle(backend, a, b, c, &regions[i]))
            return 0;
    return 1;
}

/* A pass drawn in one rectangle of backend_split_regions: the whole repeats
 * of the rectangle subtracted, then s, t and q scaled by a power of two when
 * the vertices still reach beyond 4, as backend_tile_texcoords does. */
static void backend_region_texcoords(RixVertex *v, float shift_s, float shift_t)
{
    float extent = 0.0f;
    unsigned i;

    for (i = 0U; i < 3U; ++i) {
        v[i].s -= shift_s;
        v[i].t -= shift_t;
        extent = fmaxf(extent, fmaxf(fabsf(v[i].s), fabsf(v[i].t)));
    }
    if (extent > 4.0f)
        backend_scale_texcoords(v, 3U, extent);
}

/* A texture with a side above 256 texels (MiniGLRixTexture.tiled) is drawn
 * from tiles: 2D textures of their own, each the levels from one application
 * level `base` on, of the whole texture or of a window of it.  On an axis of
 * at most 256 texels at level `base` a tile holds the axis whole and samples
 * it with the texture's wrap.  On a longer axis it holds a window of 256
 * texels that starts at a multiple of 128 (wrapping at the end of the axis),
 * clamped to its edge, and at its level r the same window, (start >> r) and
 * 256 >> r texels.  Every triangle is drawn in rectangles as in
 * backend_split_regions, each from the one tile that holds every texel the
 * TMU can read there: the levels its texel step selects, and around the
 * coordinates of the rectangle's samples a texel more on each side than
 * either filter reads.  The tile coordinate is a linear function of the
 * application's, so the rectangle samples the same texels at the same
 * levels as a TMU holding the whole texture would.  A rectangle of one
 * sample always fits: its levels lie within BACKEND_TILE_WINDOW_LEVELS of
 * each other, and the window centred nearest its footprint keeps 64 >> r
 * texels around it at level r. */
#define BACKEND_TILE_WINDOW_LEVELS 6U
/* Rectangles a tiled draw may take while none of it has reached the
 * hardware; one that needs more goes to the CPU.  Once part of it was
 * submitted it takes as many as it needs. */
#define BACKEND_TILE_REGIONS_MAX 4096U

/* 1, or 0 for a triangle of no area on the 1/32-pixel grid (setup draws
 * nothing), -1 when a plane is not finite.  `exact` takes the vertices
 * where the CPU renderer has them instead of on that grid, for planes of
 * the coordinates it interpolates. */
static int backend_tile_planes(const RixVertex *v, BackendTilePlanes *planes, int exact)
{
    float x[3], y[3], a[3][3], det;
    unsigned i, k;

    for (i = 0U; i < 3U; ++i) {
        x[i] = exact ? v[i].x : (float)backend_fixed_coordinate(v[i].x) * (1.0f / 32.0f);
        y[i] = exact ? v[i].y : (float)backend_fixed_coordinate(v[i].y) * (1.0f / 32.0f);
        a[0][i] = v[i].s * v[i].w;
        a[1][i] = v[i].t * v[i].w;
        a[2][i] = v[i].q * v[i].w;
    }
    det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (det == 0.0f || !isfinite(det))
        return 0;
    for (k = 0U; k < 3U; ++k) {
        planes->per_x[k] = ((a[k][1] - a[k][0]) * (y[2] - y[0]) -
                            (a[k][2] - a[k][0]) * (y[1] - y[0])) / det;
        planes->per_y[k] = ((x[1] - x[0]) * (a[k][2] - a[k][0]) -
                            (x[2] - x[0]) * (a[k][1] - a[k][0])) / det;
        planes->origin[k] = a[k][0] - planes->per_x[k] * x[0] - planes->per_y[k] * y[0];
        if (!isfinite(planes->per_x[k]) || !isfinite(planes->per_y[k]) ||
            !isfinite(planes->origin[k]))
            return -1;
    }
    planes->ds = planes->per_x[0] + planes->per_y[0];
    planes->dt = planes->per_x[1] + planes->per_y[1];
    planes->dq = planes->per_x[2] + planes->per_y[2];
    return 1;
}

/* Which side of the rectangle [x0, x1) x [y0, y1) to halve when it fits no
 * tile: the one along which the coordinate `axis` (0 s, 1 t) changes more
 * across it, or for 2, the levels (Q, which the texel step follows). 1 for
 * y.  A side of one pixel is not halved. */
static int backend_tile_split_y(const BackendTilePlanes *planes, unsigned axis,
                                int x0, int y0, int x1, int y1)
{
    float cx = 0.5f * (float)(x0 + x1), cy = 0.5f * (float)(y0 + y1);
    float q = planes->origin[2] + planes->per_x[2] * cx + planes->per_y[2] * cy;
    float along_x, along_y;

    if (x1 - x0 <= 1)
        return 1;
    if (y1 - y0 <= 1)
        return 0;
    if (axis == 2U) {
        along_x = fabsf(planes->per_x[2]);
        along_y = fabsf(planes->per_y[2]);
    } else {
        float c = planes->origin[axis] + planes->per_x[axis] * cx + planes->per_y[axis] * cy;

        along_x = fabsf(planes->per_x[axis] * q - c * planes->per_x[2]);
        along_y = fabsf(planes->per_y[axis] * q - c * planes->per_y[2]);
    }
    along_x *= (float)(x1 - x0);
    along_y *= (float)(y1 - y0);
    if (!(along_x == along_x) || !(along_y == along_y) || along_x == along_y)
        return y1 - y0 > x1 - x0;
    return along_y > along_x;
}

/* The application levels first..last that the TMU can select at the corners
 * S, T, Q (homogeneous) of a polygon, limited to the levels the draw
 * samples.  LodCalculator.v takes the larger of |s(p) - s(p + d)| * width and
 * the same for t, scaled by the bias, d = (1, 1).  With S, T, Q affine,
 * s(p) - s(p + d) = (dq * S - ds * Q) / (Q * (Q + dq)): an affine numerator,
 * whose magnitude has its extremes at the corners (and is 0 between corners
 * of opposite sign), over two positive affine factors.  The bounds take 5%
 * and 1/32 texel more on each side for the TMU's fixed-point arithmetic.
 * The rounded selection is the largest k with step >= 1.5 * 2^(k - 1); the
 * trilinear one floor(log2 step) and the level after it.  Returns 1, or 2
 * with every level of the draw when a Q is not positive: a neighbour beyond
 * the plane's horizon, where the TMU divides by a Q of the wrong sign and
 * the step it measures is no texel step at all, or 0 when a bound is not a
 * number. */
static int backend_tile_levels(const MiniGLRixBackend *backend, const BackendTilePlanes *planes,
                               const float *s, const float *t, const float *q, unsigned count,
                               uint8_t *first, uint8_t *last)
{
    const MiniGLRixTileDraw *draw = &backend->tile;
    float ns_min = INFINITY, ns_max = -INFINITY, nt_min = INFINITY, nt_max = -INFINITY;
    float q_min = INFINITY, q_max = 0.0f, r_min = INFINITY, r_max = 0.0f;
    float ns_low, ns_high, nt_low, nt_high, scale, step_low, step_high;
    int low, high;
    unsigned i;

    if (!draw->mip) {
        *first = *last = draw->low;
        return 1;
    }
    for (i = 0U; i < count; ++i) {
        float r = q[i] + planes->dq;
        float ns = planes->dq * s[i] - planes->ds * q[i];
        float nt = planes->dq * t[i] - planes->dt * q[i];

        if (!(q[i] > 0.0f) || !(r > 0.0f)) {
            *first = draw->low;
            *last = draw->high;
            return 2;
        }
        ns_min = fminf(ns_min, ns);
        ns_max = fmaxf(ns_max, ns);
        nt_min = fminf(nt_min, nt);
        nt_max = fmaxf(nt_max, nt);
        q_min = fminf(q_min, q[i]);
        q_max = fmaxf(q_max, q[i]);
        r_min = fminf(r_min, r);
        r_max = fmaxf(r_max, r);
    }
    ns_high = fmaxf(fabsf(ns_min), fabsf(ns_max));
    nt_high = fmaxf(fabsf(nt_min), fabsf(nt_max));
    ns_low = ns_min <= 0.0f && ns_max >= 0.0f ? 0.0f : fminf(fabsf(ns_min), fabsf(ns_max));
    nt_low = nt_min <= 0.0f && nt_max >= 0.0f ? 0.0f : fminf(fabsf(nt_min), fabsf(nt_max));
    scale = ldexpf((float)draw->lod.mantissa * (1.0f / 128.0f), draw->lod.exponent);
    step_high = fmaxf(ldexpf(ns_high, draw->width_log2), ldexpf(nt_high, draw->height_log2)) /
                (q_min * r_min) * scale;
    step_low = fmaxf(ldexpf(ns_low, draw->width_log2), ldexpf(nt_low, draw->height_log2)) /
               (q_max * r_max) * scale;
    if (!isfinite(step_high) || !(step_low >= 0.0f))
        return 0;
    step_high = step_high * 1.05f + 1.0f / 32.0f;
    step_low = step_low * 0.95f - 1.0f / 32.0f;
    if (draw->trilinear) {
        low = step_low >= 1.0f ? (int)floorf(log2f(step_low)) : -1;
        high = step_high >= 1.0f ? (int)floorf(log2f(step_high)) + 1 : 0;
    } else {
        low = step_low >= 0.75f ? (int)floorf(log2f(step_low * (4.0f / 3.0f))) : -1;
        high = step_high >= 0.75f ? (int)floorf(log2f(step_high * (4.0f / 3.0f))) : -1;
    }
    *first = (uint8_t)(low < (int)draw->low ? draw->low : low > (int)draw->high ? draw->high : low);
    *last = (uint8_t)(high < (int)draw->low ? draw->low : high > (int)draw->high ? draw->high : high);
    return 1;
}

static uint8_t backend_tile_side(uint8_t size_log2, uint8_t base);

/* backend_tile_axis for an axis whose level has `texels` texels, not a power
 * of two (no mipmapping, so there is one level).  A clamped level of at most
 * 256 texels is held whole, its last texel repeated to the tile's end;
 * otherwise the tile is 256 texels of the level from window * 128, the image
 * continued past its ends as the wrap continues it (`axes` gets
 * MINIGL_RIX_TILE_WINDOW_S and CLAMP_S, shifted by `bit` for t). */
static int backend_tile_axis_texels(unsigned texels, uint16_t wrap, float lo, float hi,
                                    float limit, unsigned bit, uint8_t *axes, uint8_t *side,
                                    uint16_t *window, float *scale, float *shift, float *offset)
{
    const int repeat = wrap == GL_REPEAT;
    float size = (float)texels;
    float near, far, beyond = 0.0f;

    *window = 0U;
    *shift = 0.0f;
    *offset = 0.0f;
    if (!repeat)
        *axes |= (uint8_t)(MINIGL_RIX_TILE_CLAMP_S << bit);
    if (!repeat && texels <= 256U) {
        *side = texture_log2(texture_dimension((uint16_t)texels));
        *scale = size / (float)(1U << *side);
    } else {
        int index, last = (int)((texels + 127U) / 128U) - 2;
        float from, to, start;

        *side = 8U;
        *axes |= (uint8_t)(MINIGL_RIX_TILE_WINDOW_S << bit);
        if (last < 0)
            last = 0;
        if (repeat) {
            *shift = floorf(0.5f * (lo + hi));
            lo -= *shift;
            hi -= *shift;
            /* -1 is the window across the seam, from -128. */
            index = (int)floorf(0.5f * (lo + hi) * size * (1.0f / 128.0f) - 0.5f);
        } else {
            if (lo < 0.0f && hi > 1.0f)
                return 0;
            index = lo < 0.0f ? 0 : hi > 1.0f ? last :
                    (int)floorf(0.5f * (lo + hi) * size * (1.0f / 128.0f) - 0.5f);
            index = index < 0 ? 0 : index > last ? last : index;
        }
        from = floorf(lo * size) - 1.0f;
        to = floorf(hi * size) + 1.0f;
        if (!repeat) {
            from = fmaxf(from, 0.0f);
            to = fminf(to, size - 1.0f);
        }
        start = 128.0f * (float)index;
        if (!(from >= start && to < start + 256.0f))
            return 0;
        *window = (uint16_t)(int16_t)index;
        *scale = size * (1.0f / 256.0f);
        *offset = 0.5f * (float)index;
    }
    near = lo * *scale - *offset;
    far = hi * *scale - *offset;
    if (!repeat && !(near >= -limit && far <= limit)) {
        if (near > 2.0f)
            beyond = floorf(near) - 2.0f;
        else if (far < -2.0f)
            beyond = ceilf(far) + 2.0f;
    }
    *offset += beyond;
    return near - beyond >= -limit && far - beyond <= limit;
}

/* One axis of a rectangle: the texture's log2 size on it, its wrap, the
 * range lo..hi of the coordinate at the rectangle's samples, the tile's first
 * level `base` and the levels first..last the TMU reads.  Sets the window and
 * the tile coordinate scale * (c - shift * q) - offset * q; returns 0 when no
 * window holds what the levels read, or when the tile coordinate leaves what
 * the TMU wraps correctly (`limit`, as backend_tile_texcoords).  Whole
 * repeats (two at a time when mirrored) can be subtracted, and on a clamped
 * axis a stretch wholly beyond one edge, which reads only that edge, is moved
 * to two units beyond it. */
static int backend_tile_axis(unsigned size_log2, uint16_t wrap, float lo, float hi,
                             unsigned base, unsigned first, unsigned last, float limit,
                             uint16_t *window, float *scale, float *shift, float *offset)
{
    unsigned span = size_log2 > base ? size_log2 - base : 0U;
    float near, far, beyond = 0.0f;

    *window = 0U;
    *scale = 1.0f;
    *shift = 0.0f;
    *offset = 0.0f;
    if (span <= 8U) {
        if (wrap == GL_REPEAT)
            *shift = roundf(0.5f * (lo + hi));
        else if (wrap == GL_MIRRORED_REPEAT)
            *shift = 2.0f * roundf(0.25f * (lo + hi));
        /* An axis that is one texel from an earlier level on: the tile's is
         * one texel too, but the TMU measures the step in it, where the
         * whole texture's would count 2^-(base - size) of a texel.  Scaling
         * the coordinate keeps the step; one texel reads alike at any
         * coordinate (backend_tile_plan keeps clamp to border off it). */
        if (size_log2 < base)
            *scale = ldexpf(1.0f, (int)size_log2 - (int)base);
        near = (lo - *shift) * *scale;
        far = (hi - *shift) * *scale;
    } else {
        float size = (float)(1U << span);
        int windows = 1 << (span - 7U);
        int index;
        unsigned level;

        if (wrap == GL_REPEAT) {
            *shift = floorf(0.5f * (lo + hi));
            lo -= *shift;
            hi -= *shift;
            index = (int)floorf(0.5f * (lo + hi) * size * (1.0f / 128.0f) - 0.5f);
            if (index < 0) {
                index += windows;
                *shift -= 1.0f;
                lo += 1.0f;
                hi += 1.0f;
            }
        } else if (wrap == GL_CLAMP || wrap == GL_CLAMP_TO_EDGE) {
            if (lo < 0.0f && hi > 1.0f)
                return 0;
            index = lo < 0.0f ? 0 : hi > 1.0f ? windows - 2 :
                    (int)floorf(0.5f * (lo + hi) * size * (1.0f / 128.0f) - 0.5f);
            index = index < 0 ? 0 : index > windows - 2 ? windows - 2 : index;
        } else {
            return 0;
        }
        for (level = first; level <= last; ++level) {
            unsigned r = level - base;
            float texels = ldexpf(size, -(int)r);
            float start = (float)(((unsigned)index * 128U) >> r);
            float end = start + (float)(256U >> r);
            float from = floorf(lo * texels) - 1.0f, to = floorf(hi * texels) + 1.0f;

            if (wrap != GL_REPEAT) {
                from = fmaxf(from, 0.0f);
                to = fminf(to, texels - 1.0f);
            }
            if (!(from >= start && to < end))
                return 0;
        }
        *window = (uint16_t)index;
        *scale = size * (1.0f / 256.0f);
        *offset = (float)index * 0.5f;
        near = lo * *scale - *offset;
        far = hi * *scale - *offset;
    }
    if (wrap != GL_REPEAT && wrap != GL_MIRRORED_REPEAT && !(near >= -limit && far <= limit)) {
        if (near > 2.0f)
            beyond = floorf(near) - 2.0f;
        else if (far < -2.0f)
            beyond = ceilf(far) + 2.0f;
    }
    *offset += beyond;
    return near - beyond >= -limit && far - beyond <= limit;
}

/* Which tile draws the rectangle [x0, x1) x [y0, y1) of the triangle `v`
 * (descriptor space, application coordinates): 1 with `fit` set, 0 when no
 * tile holds what it reads, 2 when it covers no sample, -1 when its
 * coordinates or levels cannot be bounded.  The tile is the one of the whole
 * texture at its largest level of at most 256 texels a side when the
 * rectangle reads no finer level, else the windows from its finest level. */
static int backend_tile_fit(const MiniGLRixBackend *backend, const RixVertex *v,
                            const BackendTilePlanes *planes, int x0, int y0, int x1, int y1,
                            BackendTileFit *fit, int *split_y)
{
    const MiniGLRixTileDraw *draw = &backend->tile;
    BackendClipVertex poly[2][10];
    float s[10], t[10], q[10], range[4] = { INFINITY, -INFINITY, INFINITY, -INFINITY };
    float limit = v[0].w == v[1].w && v[1].w == v[2].w ? BACKEND_TEXCOORD_REPEAT_FLAT :
                                                         BACKEND_TEXCOORD_REPEAT;
    /* A rectangle with nothing inside is left out, so its box is 1/64 pixel
     * larger on each side: setup covers a sample on an edge it calls
     * inclusive, which a float clip through that very point can lose. */
    unsigned count = backend_region_polygon(v, x0, y0, x1, y1, 1.0f / 64.0f, poly), i;
    unsigned largest = draw->width_log2 > draw->height_log2 ? draw->width_log2 :
                                                             draw->height_log2;
    unsigned top = largest > 8U ? largest - 8U : 0U;
    int bounded;

    if (count == 0U)
        return 2;
    for (i = 0U; i < count; ++i) {
        const float *b = poly[0][i].b;

        q[i] = b[0] * v[0].q * v[0].w + b[1] * v[1].q * v[1].w + b[2] * v[2].q * v[2].w;
        s[i] = b[0] * v[0].s * v[0].w + b[1] * v[1].s * v[1].w + b[2] * v[2].s * v[2].w;
        t[i] = b[0] * v[0].t * v[0].w + b[1] * v[1].t * v[1].w + b[2] * v[2].t * v[2].w;
        if (!isfinite(s[i] / q[i]) || !isfinite(t[i] / q[i]))
            return -1;
        range[0] = fminf(range[0], s[i] / q[i]);
        range[1] = fmaxf(range[1], s[i] / q[i]);
        range[2] = fminf(range[2], t[i] / q[i]);
        range[3] = fmaxf(range[3], t[i] / q[i]);
    }
    bounded = backend_tile_levels(backend, planes, s, t, q, count, &fit->first, &fit->last);
    if (bounded == 0)
        return -1;
    /* Where the TMU's level is no measure of the footprint (above), the
     * rectangle is halved down to single pixels, and a pixel that no window
     * tile holds at every level is drawn from the tile of the whole texture:
     * it may then read a level the TMU would not have picked there either. */
    if (bounded == 2) {
        if (x1 - x0 > 1 || y1 - y0 > 1) {
            *split_y = backend_tile_split_y(planes, 2U, x0, y0, x1, y1);
            return 0;
        }
        if (fit->first < top &&
            (unsigned)(fit->last - fit->first) > BACKEND_TILE_WINDOW_LEVELS)
            fit->first = (uint8_t)top;
    }
    /* Without mipmaps the TMU reads its level 0 (no LOD register), which
     * must be the level the draw samples. */
    fit->base = (uint8_t)(!draw->mip || fit->first < top ? fit->first : top);
    if (fit->base != top && (unsigned)(fit->last - fit->base) > BACKEND_TILE_WINDOW_LEVELS) {
        *split_y = backend_tile_split_y(planes, 2U, x0, y0, x1, y1);
        return 0;
    }
    fit->axes = 0U;
    fit->side_s = backend_tile_side(draw->width_log2, fit->base);
    fit->side_t = backend_tile_side(draw->height_log2, fit->base);
    if (draw->texels_s != 0U) {
        bounded = backend_tile_axis_texels(draw->texels_s, draw->wrap_s, range[0], range[1],
                                           limit, 0U, &fit->axes, &fit->side_s, &fit->x,
                                           &fit->scale_s, &fit->shift_s, &fit->offset_s);
    } else {
        if (draw->width_log2 > fit->base + 8U)
            fit->axes |= MINIGL_RIX_TILE_WINDOW_S;
        bounded = backend_tile_axis(draw->width_log2, draw->wrap_s, range[0], range[1],
                                    fit->base, fit->first, fit->last, limit, &fit->x,
                                    &fit->scale_s, &fit->shift_s, &fit->offset_s);
    }
    if (!bounded) {
        *split_y = backend_tile_split_y(planes, 0U, x0, y0, x1, y1);
        return 0;
    }
    if (draw->texels_t != 0U) {
        bounded = backend_tile_axis_texels(draw->texels_t, draw->wrap_t, range[2], range[3],
                                           limit, 1U, &fit->axes, &fit->side_t, &fit->y,
                                           &fit->scale_t, &fit->shift_t, &fit->offset_t);
    } else {
        if (draw->height_log2 > fit->base + 8U)
            fit->axes |= MINIGL_RIX_TILE_WINDOW_T;
        bounded = backend_tile_axis(draw->height_log2, draw->wrap_t, range[2], range[3],
                                    fit->base, fit->first, fit->last, limit, &fit->y,
                                    &fit->scale_t, &fit->shift_t, &fit->offset_t);
    }
    if (!bounded) {
        *split_y = backend_tile_split_y(planes, 1U, x0, y0, x1, y1);
        return 0;
    }
    return 1;
}

/* The log2 size of a tile from application level `base` on an axis of
 * `size_log2`: the level's, up to 256. */
static uint8_t backend_tile_side(uint8_t size_log2, uint8_t base)
{
    uint8_t side = size_log2 > base ? (uint8_t)(size_log2 - base) : 0U;

    return side > 8U ? 8U : side;
}

static MiniGLRixTexture *backend_tile_find(MiniGLRixBackend *backend, const BackendTileFit *fit)
{
    uint32_t id = backend->tile.id;
    uint16_t *hint = &backend->texture_hint[(id * 7U + fit->base * 131U + fit->x * 31U +
                                             fit->y * 1021U) % MINIGL_RIX_TEXTURE_HINTS];
    size_t index;

#define BACKEND_TILE_IS(t)                                                               \
    ((t)->valid == MINIGL_RIX_TEXTURE_TILE && !(t)->deleted && (t)->id == id &&           \
     (t)->tile_level == fit->base && (t)->tile_x == fit->x && (t)->tile_y == fit->y &&    \
     (t)->tile_axes == fit->axes && (t)->width_log2 == fit->side_s &&                     \
     (t)->height_log2 == fit->side_t)
    if (BACKEND_TILE_IS(&backend->textures[*hint]))
        return &backend->textures[*hint];
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (BACKEND_TILE_IS(&backend->textures[index])) {
            *hint = (uint16_t)index;
            return &backend->textures[index];
        }
#undef BACKEND_TILE_IS
    return NULL;
}

/* A new, empty tile with pages for its levels 0..`last`, in a free slot or one
 * the least recently used texture nothing recorded samples gave up.  Every op
 * lists every page of its texture, so a tile has no more than it needs.
 * Never waits: NULL when everything is pinned. */
static MiniGLRixTexture *backend_tile_alloc(MiniGLRixBackend *backend, const BackendTileFit *fit,
                                            uint8_t last)
{
    const MiniGLRixTileDraw *draw = &backend->tile;
    uint8_t width_log2 = fit->side_s;
    uint8_t height_log2 = fit->side_t;
    MiniGLRixTexture *tile = NULL;
    size_t index;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (!backend->textures[index].valid) {
            tile = &backend->textures[index];
            break;
        }
    if (tile == NULL) {
        tile = backend_evict_texture(backend, NULL);
        if (tile == NULL)
            return NULL;
        minigl_profile_count(MGLP_N_EVICTIONS, 1U);
        backend_release_texture(backend, tile);
    }
    memset(tile, 0, sizeof(*tile));
    tile->valid = MINIGL_RIX_TEXTURE_TILE;
    tile->id = draw->id;
    tile->tile_level = fit->base;
    tile->tile_x = fit->x;
    tile->tile_y = fit->y;
    tile->tile_axes = fit->axes;
    ++backend->texture_incarnation_clock;
    if (backend->texture_incarnation_clock == 0U)
        ++backend->texture_incarnation_clock;
    tile->incarnation = backend->texture_incarnation_clock;
    tile->width_log2 = width_log2;
    tile->height_log2 = height_log2;
    tile->width = (uint16_t)(1U << width_log2);
    tile->height = (uint16_t)(1U << height_log2);
    tile->required_levels = (uint16_t)((1U << (last + 1U)) - 1U);
    tile->format = draw->format;
    tile->gl13_class = draw->gl13_class;
    tile->min_filter = draw->min_filter;
    tile->mag_filter = draw->mag_filter;
    tile->wrap_s = draw->wrap_s;
    tile->wrap_t = draw->wrap_t;
    if (!backend_allocate_pages_without_drain(
            backend, tile, texture_page_count_to(width_log2, height_log2, last))) {
        memset(tile, 0, sizeof(*tile));
        return NULL;
    }
    backend_touch_texture(backend, tile);
    return tile;
}

/* Writes the tile levels in `wanted` it does not have yet from the CPU
 * renderer's image of the texture.  A level the draws of a recorded op do
 * not read can be written while that op is still queued. */
static int backend_tile_fill(MiniGLRixBackend *backend, MiniGLRixTexture *tile, uint16_t wanted)
{
    static uint32_t row[256U];
    static uint16_t map_s[256U], map_t[256U];
    const MiniGLRixTileDraw *draw = &backend->tile;
    unsigned r;

    for (r = 0U; r < MINIGL_RIX_MAX_LEVELS; ++r) {
        unsigned level = tile->tile_level + r;
        uint32_t width = (uint32_t)tile->width >> r, height = (uint32_t)tile->height >> r;
        uint32_t x, y, offset;
        uint16_t source_width, source_height;
        const uint32_t *rgba;

        if ((wanted & (1U << r)) == 0U || (tile->levels & (1U << r)) != 0U)
            continue;
        if ((tile->required_levels & (1U << r)) == 0U ||
            !backend->platform.level_source(backend->platform.context, draw->id,
                                            MINIGL_RIX_FACE_2D, (uint8_t)level, &rgba,
                                            &source_width, &source_height) ||
            rgba == NULL ||
            source_width != (draw->texels_s != 0U ? draw->texels_s :
                             draw->width_log2 >= level ? 1U << (draw->width_log2 - level) : 1U) ||
            source_height != (draw->texels_t != 0U ? draw->texels_t :
                              draw->height_log2 >= level ? 1U << (draw->height_log2 - level) : 1U))
            return 0;
        width = width != 0U ? width : 1U;
        height = height != 0U ? height : 1U;
        /* The window across the seam of a repeating axis starts at -128. */
        backend_tile_map(map_s, width,
                         (tile->tile_axes & MINIGL_RIX_TILE_WINDOW_S) != 0U ?
                         ((int)(int16_t)tile->tile_x * 128) / (1 << r) : 0,
                         source_width, (tile->tile_axes & MINIGL_RIX_TILE_CLAMP_S) != 0U);
        backend_tile_map(map_t, height,
                         (tile->tile_axes & MINIGL_RIX_TILE_WINDOW_T) != 0U ?
                         ((int)(int16_t)tile->tile_y * 128) / (1 << r) : 0,
                         source_height, (tile->tile_axes & MINIGL_RIX_TILE_CLAMP_T) != 0U);
        offset = rix_texture_mip_offset(tile->width_log2, tile->height_log2, (uint8_t)r);
        if (offset == UINT32_MAX)
            return 0;
        for (y = 0U; y < height; ++y) {
            const uint32_t *line = rgba + (size_t)map_t[y] * source_width;

            rix_drv_progress();
            for (x = 0U; x < width; ++x)
                row[x] = line[map_s[x]];
            if (!backend_write_texture(backend, tile, offset + y * width, row, width))
                return 0;
        }
        tile->levels |= (uint16_t)(1U << r);
        MINIGL_RIX_WORK(tile_levels_filled, 1U);
        minigl_profile_count(MGLP_N_RIX_UPLOADS, 1U);
        minigl_profile_count(MGLP_N_RIX_UPLOAD_BYTES, width * height * 2U);
    }
    return 1;
}

/* Records a new op that continues `copy` (a draw op of the draw being
 * collected) with no triangles yet, pinning what it samples. */
static int backend_reopen_op(MiniGLRixBackend *backend, const MiniGLRixRecordedOp *copy)
{
    MiniGLRixRecordedOp *op;

    if (backend->op_count == MINIGL_RIX_MAX_OPS)
        return 0;
    op = &backend->ops[backend->op_count++];
    *op = *copy;
    op->first_triangle = backend->triangle_count;
    op->triangle_count = 0U;
    op->inherits_state = 0U;
    if (op->texture_slot < MINIGL_RIX_MAX_TEXTURES) {
        MiniGLRixTexture *texture = &backend->textures[op->texture_slot];

        if (!texture->valid || texture->incarnation != op->texture_incarnation) {
            op->texture_slot = UINT16_MAX;
        } else if (backend->recorded_pins[op->texture_slot] == 0U) {
            backend->recorded_pins[op->texture_slot] = 1U;
            ++texture->pin_count;
        }
    }
    backend->command_words_estimate += backend_draw_state_words(backend, op, 0U);
    return 1;
}

/* Lets the current op of an orthographic fog draw draw a primitive whose
 * `count` vertices have the fog coordinates `distances`: they must be one
 * coordinate c, which the op takes when it has none yet; an op at another
 * one is continued by a new op at c with its own table.  A primitive whose
 * coordinates differ (in value or, the CPU interpolating them signed, in sign)
 * would need a fog factor that varies across it, so the draw goes to the CPU;
 * once part of it is submitted that would draw the part twice, and the
 * primitive takes its first vertex's coordinate instead. */
static int backend_fog_distance(MiniGLRixBackend *backend, const float *distances,
                                unsigned count)
{
    MiniGLRixRecordedOp *op = &backend->ops[backend->op_count - 1U];
    MiniGLRixRecordedOp copy;
    float distance = distances[0];
    size_t words;
    unsigned i;

    if ((op->state.enabled_flags & ZZ9K_MGL_STATE_FOG) == 0U || op->fog_base != 0.0f)
        return 1;
    for (i = 1U; i < count; ++i) {
        if (distances[i] != distance && !backend->draw_submitted) {
            backend->reject_stage = MINIGL_RIX_REJECT_FOG;
            return 0;
        }
    }
    if (op->fog_distance == distance)
        return 1;
    if (op->triangle_count == 0U && !op->inherits_state) {
        op->fog_distance = distance;
        return 1;
    }
    copy = *op;
    copy.fog_distance = distance;
    words = 33U + backend_capability_words(backend) +
            ((copy.state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) != 0U ? 2U : 0U) +
            (copy.texture_slot < MINIGL_RIX_MAX_TEXTURES ?
                 backend->textures[copy.texture_slot].page_count : 0U) +
            backend_fog_words(backend, backend->op_count, &copy.state, 0.0f, distance);
    if (backend->op_count == MINIGL_RIX_MAX_OPS ||
        backend->command_words_estimate + words > backend_word_budget(backend)) {
        if (!backend_flush(backend, 1))
            return 0;
        backend->draw_submitted = 1U;
    }
    return backend_reopen_op(backend, &copy);
}

static int backend_wait_async(MiniGLRixBackend *backend, uintptr_t address);

/* Waits until everything submitted has been drawn, in the middle of a draw:
 * minigl_rix_backend_drain without ending the frame, which it refuses while a
 * draw is collected. */
static int backend_wait_submitted(MiniGLRixBackend *backend)
{
    uint8_t saved_reason = backend->wait_reason;
    uint8_t index;
    int ok = 1;

    backend->wait_reason = (uint8_t)MGLP_FEED_WAIT_TEXTURE;
    if (backend->platform.async_feed)
        ok = backend_wait_async(backend, (uintptr_t)0U);
    else
        for (index = 0U; ok && index < backend_buffer_count(backend); ++index)
            ok = backend_wait_buffer(backend, index);
    backend->wait_reason = saved_reason;
    return ok;
}

/* Points the draw at the tile of `fit` for the triangles that follow: the
 * open op when it has none yet or already samples that tile so, otherwise a
 * new op.  A tile that cannot be allocated while everything recorded pins the
 * pool is allocated after what is recorded has been submitted and drawn. */
static int backend_tile_target(MiniGLRixBackend *backend, const BackendTileFit *fit)
{
    const MiniGLRixTileDraw *draw = &backend->tile;
    uint16_t needed = (uint16_t)((1U << (fit->last - fit->base + 1U)) - 1U);
    MiniGLRixTexture *tile = backend_tile_find(backend, fit);
    MiniGLRixRecordedOp *op, copy;
    RixTextureLodState lod;
    uint16_t slot, displaced, wrap_s, wrap_t;
    size_t words;

    /* Without mipmaps a tile needs level 0 alone; with them every level a
     * rectangle may read from it. */
    uint8_t side_s = backend_tile_side(draw->width_log2, fit->base);
    uint8_t side_t = backend_tile_side(draw->height_log2, fit->base);
    uint8_t cover = side_s > side_t ? side_s : side_t;

    if (!draw->mip)
        cover = 0U;
    else if ((draw->width_log2 > fit->base + 8U || draw->height_log2 > fit->base + 8U) &&
             cover > BACKEND_TILE_WINDOW_LEVELS)
        cover = BACKEND_TILE_WINDOW_LEVELS;
    if (tile != NULL && (tile->required_levels & needed) != needed) {
        /* Pages for fewer levels (a draw without mipmaps built it). */
        tile->deleted = 1U;
        if (tile->pin_count == 0U)
            backend_release_texture(backend, tile);
        tile = NULL;
    }
    if (tile == NULL) {
        /* The entry of the texture itself stays: evicted, the next bind
         * would upload every level of it again. */
        MiniGLRixTexture *parent = backend_texture(backend, draw->id);

        if (parent != NULL)
            ++parent->pin_count;
        tile = backend_tile_alloc(backend, fit, cover);
        if (tile == NULL) {
            /* The op that continues the draw samples the new tile, so it
             * does not pin the one the submitted part sampled. */
            copy = backend->ops[backend->op_count - 1U];
            copy.texture_slot = UINT16_MAX;
            if (backend_flush(backend, 1)) {
                backend->draw_submitted = 1U;
                minigl_profile_count(MGLP_N_PIN_DRAINS, 1U);
                if (backend_wait_submitted(backend) && backend_reopen_op(backend, &copy))
                    tile = backend_tile_alloc(backend, fit, cover);
            }
        }
        if (parent != NULL && --parent->pin_count == 0U && parent->deleted)
            backend_release_texture(backend, parent);
        if (tile == NULL)
            return 0;
    }
    if (!backend_tile_fill(backend, tile, needed))
        return 0;
    wrap_s = (fit->axes & MINIGL_RIX_TILE_WINDOW_S) != 0U ? GL_CLAMP_TO_EDGE : draw->wrap_s;
    wrap_t = (fit->axes & MINIGL_RIX_TILE_WINDOW_T) != 0U ? GL_CLAMP_TO_EDGE : draw->wrap_t;
    memset(&lod, 0, sizeof(lod));
    if (draw->mip) {
        lod = draw->lod;
        lod.min_level = (uint8_t)(fit->first - fit->base);
        lod.max_level = (uint8_t)(fit->last - fit->base);
    }
    slot = (uint16_t)(tile - backend->textures);
    op = &backend->ops[backend->op_count - 1U];
    backend_touch_texture(backend, tile);
    if (op->texture_slot == slot && op->texture_incarnation == tile->incarnation &&
        op->wrap_s == wrap_s && op->wrap_t == wrap_t &&
        memcmp(&op->lod[0], &lod, sizeof(lod)) == 0) {
        op->levels_needed[0] |= needed;
        return 1;
    }
    if (op->triangle_count != 0U) {
        copy = *op;
        copy.texture_slot = UINT16_MAX;
        words = 33U + backend_capability_words(backend) + tile->page_count +
                ((copy.state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) != 0U ? 2U : 0U) +
                backend_fog_words(backend, backend->op_count, &copy.state, copy.fog_base,
                                  copy.fog_distance);
        if (backend->op_count == MINIGL_RIX_MAX_OPS ||
            backend->command_words_estimate + words > backend_word_budget(backend)) {
            if (!backend_flush(backend, 1))
                return 0;
            backend->draw_submitted = 1U;
        }
        if (!backend_reopen_op(backend, &copy))
            return 0;
        op = &backend->ops[backend->op_count - 1U];
    }
    words = backend_draw_state_words(backend, op, 0U);
    displaced = op->texture_slot;
    op->texture_slot = slot;
    op->texture_incarnation = tile->incarnation;
    op->min_filter = draw->min_filter;
    op->mag_filter = draw->mag_filter;
    op->wrap_s = wrap_s;
    op->wrap_t = wrap_t;
    op->lod[0] = lod;
    op->levels_needed[0] = needed;
    if (backend->recorded_pins[slot] == 0U) {
        backend->recorded_pins[slot] = 1U;
        ++tile->pin_count;
    }
    backend->command_words_estimate += backend_draw_state_words(backend, op, 0U) - words;
    if (displaced != slot)
        backend_unpin_unused(backend, displaced);
    return 1;
}

/* A rectangle of backend_tile_fit drawn: the application's coordinates of
 * each vertex turned into the tile's, then s, t and q scaled together by a
 * power of two when the vertices reach beyond 4 or stay below 1/8. */
static void backend_tile_texcoords_of(RixVertex *v, const BackendTileFit *fit)
{
    float extent = 0.0f;
    unsigned i;

    for (i = 0U; i < 3U; ++i) {
        float q = v[i].q;

        v[i].s = fit->scale_s * (v[i].s - fit->shift_s * q) - fit->offset_s * q;
        v[i].t = fit->scale_t * (v[i].t - fit->shift_t * q) - fit->offset_t * q;
        extent = fmaxf(extent, fmaxf(fabsf(v[i].s), fmaxf(fabsf(v[i].t), fabsf(q))));
    }
    if (extent > 4.0f || extent < BACKEND_TEXCOORD_SMALL)
        (void)backend_scale_texcoords(v, 3U, extent);
}

/* Draws the rectangle [x0, x1) x [y0, y1) of a triangle of a tiled draw in
 * rectangles of backend_tile_fit, halving it where no tile holds it, across
 * the side backend_tile_split_y names.  0 when one sample does not fit or
 * recording failed. */
static int backend_tile_regions(MiniGLRixBackend *backend, const MiniGLRixVertex *a,
                                const MiniGLRixVertex *b, const MiniGLRixVertex *c,
                                const RixVertex *v, const BackendTilePlanes *planes,
                                int x0, int y0, int x1, int y1)
{
    BackendRegion region;
    int split_y = 0;
    int fit;

    /* A triangle can take many rectangles, and some cover nothing and send
     * nothing: each is a step. */
    rix_drv_progress();
    fit = backend_tile_fit(backend, v, planes, x0, y0, x1, y1, &region.tile, &split_y);
    if (fit < 0)
        return 0;
    if (fit == 2)
        return 1;
    if (fit == 1) {
        if (!backend->draw_submitted && ++backend->tile_regions > BACKEND_TILE_REGIONS_MAX) {
            /* A choose draw had a hardware path before tiles: it submits
             * what it has and goes on rather than going to the CPU. */
            MiniGLRixRecordedOp copy = backend->ops[backend->op_count - 1U];

            if (!copy.choose)
                return 0;
            copy.texture_slot = UINT16_MAX;
            if (!backend_flush(backend, 1))
                return 0;
            backend->draw_submitted = 1U;
            if (!backend_reopen_op(backend, &copy))
                return 0;
        }
        region.rect = (RixScissor){ (uint16_t)x0, (uint16_t)y0, (uint16_t)x1, (uint16_t)y1, 1U };
        region.shift_s = region.shift_t = region.shift_s1 = region.shift_t1 = 0.0f;
        return backend_tile_target(backend, &region.tile) &&
               backend_add_triangle(backend, a, b, c, &region);
    }
    if (x1 - x0 <= 1 && y1 - y0 <= 1)
        return 0;
    if (!split_y) {
        int mid = x0 + (x1 - x0) / 2;

        return backend_tile_regions(backend, a, b, c, v, planes, x0, y0, mid, y1) &&
               backend_tile_regions(backend, a, b, c, v, planes, mid, y0, x1, y1);
    }
    {
        int mid = y0 + (y1 - y0) / 2;

        return backend_tile_regions(backend, a, b, c, v, planes, x0, y0, x1, mid) &&
               backend_tile_regions(backend, a, b, c, v, planes, x0, mid, x1, y1);
    }
}

/* The side of the split filters (MiniGLRixFilterSplit) the CPU renderer
 * takes at every sample of the triangle `planes` (exact, backend_tile_planes)
 * whose samples lie in `poly` (backend_region_polygon, or one point): 0
 * magnified, 1 minified, -1 not known.
 * Per pixel, s = S / Q of planes S, T, Q.  The classic sampler takes the
 * analytic gradient, ds/dx = (Sx Q - S Qx) / Q^2; the extended one the change
 * to the next pixel to the right and the one below.  Descriptor y grows up
 * the screen (backend_add_triangle), so the pixel below is y - 1:
 * (Sx Q - S Qx) / (Q (Q + Qx)) and (S Qy - Sy Q) / (Q (Q - Qy)), and likewise
 * for t.  Each numerator is affine, so its magnitude is largest at a corner of
 * the polygon and smallest there too unless it changes sign.  Q, and for the
 * extended sampler Q + Qx and Q - Qy, are affine too: each must keep one
 * sign over the polygon, and its magnitude then has its extremes at the
 * corners.  At a single sample whose neighbour has Q 0 the extended sampler
 * takes no gradient (ext_texture_source), so its LOD is the bias alone and it
 * magnifies when the bias is at most the crossover (ext_limit at least 1).
 * rho^2 is the larger of the x and the y footprint,
 * (width ds)^2 + (height dt)^2.
 * The bounds must clear the limit by 1/4096 of it, beyond the rounding of
 * either side.  Bounds closer together than 2^-20 of the limit (one point,
 * or a footprint that is the same everywhere, as on an affine triangle) take
 * the side of their middle instead, which counts as magnified up to 2^-20
 * above the limit: the CPU's rounding decides there, an exact limit (a texel
 * a pixel) magnifies on the CPU, and a step that varies changes by far more
 * than that from one sample to the next, so few samples ever are that near. */
static int backend_filter_side(const MiniGLRixFilterSplit *split, const BackendTilePlanes *p,
                               const BackendClipVertex *poly, unsigned count, float *ratio)
{
    /* Numerators sx, tx, sy, ty, then the denominator factors Q, Q + Qx and
     * Q - Qy: min and max of each. */
    float lo_of[7], hi_of[7], mag_lo[3], mag_hi[3];
    float big[4], small[4], hi, lo, limit, margin = 1.0f / 4096.0f;
    float w = split->width, h = split->height;
    unsigned i, k, factors = split->legacy ? 1U : 3U;

    for (k = 0U; k < 7U; ++k) {
        lo_of[k] = INFINITY;
        hi_of[k] = -INFINITY;
    }
    for (i = 0U; i < count; ++i) {
        float x = poly[i].x, y = poly[i].y;
        float s = p->origin[0] + p->per_x[0] * x + p->per_y[0] * y;
        float t = p->origin[1] + p->per_x[1] * x + p->per_y[1] * y;
        float q = p->origin[2] + p->per_x[2] * x + p->per_y[2] * y;
        float v[7];

        v[0] = p->per_x[0] * q - s * p->per_x[2];
        v[1] = p->per_x[1] * q - t * p->per_x[2];
        v[2] = p->per_y[0] * q - s * p->per_y[2];
        v[3] = p->per_y[1] * q - t * p->per_y[2];
        v[4] = q;
        v[5] = q + p->per_x[2];
        v[6] = q - p->per_y[2];
        for (k = 0U; k < 7U; ++k) {
            lo_of[k] = fminf(lo_of[k], v[k]);
            hi_of[k] = fmaxf(hi_of[k], v[k]);
        }
    }
    if (ratio != NULL)
        *ratio = NAN;
    for (k = 0U; k < factors; ++k) {
        float a = lo_of[4U + k], b = hi_of[4U + k];

        if (count == 1U && k != 0U && a == 0.0f && lo_of[4] != 0.0f) {
            if (ratio != NULL)
                *ratio = 1.0f / split->ext_limit;
            return split->ext_limit >= 1.0f ? 0 : 1;
        }
        if (!(a > 0.0f || b < 0.0f))
            return -1;
        mag_lo[k] = fminf(fabsf(a), fabsf(b));
        mag_hi[k] = fmaxf(fabsf(a), fabsf(b));
    }
    for (k = 0U; k < 4U; ++k) {
        float scale = (k & 1U) != 0U ? h : w;

        big[k] = fmaxf(fabsf(lo_of[k]), fabsf(hi_of[k])) * scale;
        small[k] = lo_of[k] <= 0.0f && hi_of[k] >= 0.0f ? 0.0f :
                   fminf(fabsf(lo_of[k]), fabsf(hi_of[k])) * scale;
    }
    if (split->legacy) {
        float q4_lo = (mag_lo[0] * mag_lo[0]) * (mag_lo[0] * mag_lo[0]);
        float q4_hi = (mag_hi[0] * mag_hi[0]) * (mag_hi[0] * mag_hi[0]);

        hi = fmaxf(big[0] * big[0] + big[1] * big[1], big[2] * big[2] + big[3] * big[3]) / q4_lo;
        lo = fmaxf(small[0] * small[0] + small[1] * small[1],
                   small[2] * small[2] + small[3] * small[3]) / q4_hi;
        limit = split->legacy_limit;
    } else {
        float dx_lo = mag_lo[0] * mag_lo[1], dx_hi = mag_hi[0] * mag_hi[1];
        float dy_lo = mag_lo[0] * mag_lo[2], dy_hi = mag_hi[0] * mag_hi[2];

        hi = fmaxf((big[0] * big[0] + big[1] * big[1]) / (dx_lo * dx_lo),
                   (big[2] * big[2] + big[3] * big[3]) / (dy_lo * dy_lo));
        lo = fmaxf((small[0] * small[0] + small[1] * small[1]) / (dx_hi * dx_hi),
                   (small[2] * small[2] + small[3] * small[3]) / (dy_hi * dy_hi));
        limit = split->ext_limit;
    }
    if (ratio != NULL)
        *ratio = 0.5f * (hi + lo) / limit;
    if (hi <= limit * (1.0f - margin))
        return 0;
    if (lo > limit * (1.0f + margin))
        return 1;
    if (hi - lo <= limit * (1.0f / 1048576.0f))
        return 0.5f * (hi + lo) > limit * (1.0f + 1.0f / 1048576.0f);
    return -1;
}

/* Points the draw at side `side` of its split filters for the triangles that
 * follow: the open op when it has none yet or samples that side, otherwise
 * a new op. */
static int backend_filter_target(MiniGLRixBackend *backend, unsigned side)
{
    MiniGLRixRecordedOp *op = &backend->ops[backend->op_count - 1U], copy;
    size_t words;

    if (op->filter_split == 1U + side)
        return 1;
    if (op->triangle_count != 0U) {
        copy = *op;
        backend_filter_apply(&copy, &backend->filter_split, side);
        /* backend_draw_state_words of the op `copy` becomes. */
        words = 33U + backend_capability_words(backend) +
                ((copy.state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) != 0U ? 2U : 0U) +
                (copy.texture_slot < MINIGL_RIX_MAX_TEXTURES ?
                     backend->textures[copy.texture_slot].page_count : 0U) +
                backend_fog_words(backend, backend->op_count, &copy.state, copy.fog_base,
                                  copy.fog_distance);
        if (backend->op_count == MINIGL_RIX_MAX_OPS ||
            backend->command_words_estimate + words > backend_word_budget(backend)) {
            if (!backend_flush(backend, 1))
                return 0;
            backend->draw_submitted = 1U;
        }
        return backend_reopen_op(backend, &copy);
    }
    words = backend_draw_state_words(backend, op, 0U);
    backend_filter_apply(op, &backend->filter_split, side);
    backend->command_words_estimate += backend_draw_state_words(backend, op, 0U) - words;
    return 1;
}

/* The side of the split filters the CPU renderer takes at the sample (x, y)
 * of `planes` by its own rho^2 (backend_filter_side), or -1, and in `ratio`,
 * when not NULL, rho^2 over the limit. */
static int backend_filter_point(const MiniGLRixFilterSplit *split, const BackendTilePlanes *p,
                                float x, float y, float *ratio)
{
    BackendClipVertex point;

    point.x = x;
    point.y = y;
    point.b[0] = point.b[1] = point.b[2] = 0.0f;
    return backend_filter_side(split, p, &point, 1U, ratio);
}

/* Where to cut the line of samples lo .. hi (a column when `along_y` is set,
 * else a row) at `across` when its ends take one side but the rectangle's
 * bounds do not clear the limit: an eighth of the way in from the end whose
 * rho^2 lies nearer the limit.  The bounds are loose by far less than the
 * texel step changes along the line, so the part away from that end clears
 * them, and the cuts close in on that end in fewer steps than halving.  The
 * result lies in lo + 1 .. hi. */
static int backend_filter_near_cut(const MiniGLRixFilterSplit *split, const BackendTilePlanes *p,
                                   int lo, int hi, int along_y, int across)
{
    float r0, r1;
    int step = (hi + 1 - lo) / 8;

    step = step > 0 ? step : 1;
    if (along_y) {
        (void)backend_filter_point(split, p, (float)across, (float)lo, &r0);
        (void)backend_filter_point(split, p, (float)across, (float)hi, &r1);
    } else {
        (void)backend_filter_point(split, p, (float)lo, (float)across, &r0);
        (void)backend_filter_point(split, p, (float)hi, (float)across, &r1);
    }
    if (!(r0 == r0) || !(r1 == r1))
        return lo + (hi + 1 - lo) / 2;
    return fabsf(r0 - 1.0f) <= fabsf(r1 - 1.0f) ? lo + step : hi + 1 - step;
}

/* On the line of samples `across` (a column when `along_y` is set, else a
 * row), from sample lo to sample hi: the first sample past one where the side
 * changes, found by halving, or -1 when both ends take one side or have none.
 * The result lies in lo + 1 .. hi. */
static int backend_filter_crossing(const MiniGLRixFilterSplit *split, const BackendTilePlanes *p,
                                   int lo, int hi, int along_y, int across)
{
    int side_lo, side_hi;

#define BACKEND_FILTER_AT(c) (along_y ? \
    backend_filter_point(split, p, (float)across, (float)(c), NULL) : \
    backend_filter_point(split, p, (float)(c), (float)across, NULL))
    if (hi <= lo)
        return -1;
    side_lo = BACKEND_FILTER_AT(lo);
    side_hi = BACKEND_FILTER_AT(hi);
    if (side_lo < 0 || side_hi < 0 || side_lo == side_hi)
        return -1;
    while (hi - lo > 1) {
        int mid = lo + (hi - lo) / 2;
        int side = BACKEND_FILTER_AT(mid);

        if (side < 0)
            break;
        if (side == side_lo)
            lo = mid;
        else
            hi = mid;
    }
#undef BACKEND_FILTER_AT
    return hi;
}

/* backend_filter_side for the samples of the rectangle [x0, x1) x [y0, y1)
 * of the triangle `v`, or -2 when setup draws none there.  Every sample setup
 * draws in the rectangle lies in the triangle on the 1/32-pixel grid and in
 * the box of the samples.  Clipping to that box can round a sample on its
 * edge away, and a box of one row or column collapses, so the box grown by
 * 1/64 bounds them.  With `one` (a rectangle of one sample) the side is the
 * sample's own (backend_filter_point).  Not inlined: the polygon stays off
 * the stack of backend_filter_regions, which recurses. */
static __attribute__((noinline)) int backend_filter_rect(const MiniGLRixBackend *backend,
                                                         const RixVertex *v,
                                                         const BackendTilePlanes *planes,
                                                         int x0, int y0, int x1, int y1,
                                                         int one)
{
    BackendClipVertex poly[2][10];
    unsigned count = backend_region_polygon(v, x0, y0, x1, y1, 1.0f / 64.0f, poly);

    if (count == 0U)
        return -2;
    return one ? backend_filter_point(&backend->filter_split, planes, (float)x0, (float)y0,
                                      NULL) :
                 backend_filter_side(&backend->filter_split, planes, poly[0], count, NULL);
}

/* Records rectangle `r` of the triangle a, b, c with side `side`. */
static int backend_filter_emit(MiniGLRixBackend *backend, const MiniGLRixVertex *a,
                               const MiniGLRixVertex *b, const MiniGLRixVertex *c,
                               const MiniGLRixFilterRect *r, unsigned side)
{
    BackendRegion region;

    if (!backend->draw_submitted && ++backend->tile_regions > BACKEND_TILE_REGIONS_MAX)
        return 0;
    memset(&region, 0, sizeof(region));
    region.rect = (RixScissor){ r->x0, r->y0, r->x1, r->y1, 1U };
    region.shift_s = r->shift_s;
    region.shift_t = r->shift_t;
    return backend_filter_target(backend, side) &&
           backend_add_triangle(backend, a, b, c, &region);
}

/* Records the deferred rectangles of the triangle a, b, c, which have side
 * `side`. */
static int backend_filter_flush_deferred(MiniGLRixBackend *backend, const MiniGLRixVertex *a,
                                         const MiniGLRixVertex *b, const MiniGLRixVertex *c,
                                         unsigned side)
{
    unsigned i, count = backend->filter_deferred_count;

    backend->filter_deferred_count = 0U;
    for (i = 0U; i < count; ++i)
        if (!backend_filter_emit(backend, a, b, c, &backend->filter_deferred[i], side))
            return 0;
    return 1;
}

/* Draws the rectangle [x0, x1) x [y0, y1) of a triangle of a split-filter
 * draw in rectangles where one side of the filters holds every sample
 * (backend_filter_side) and, for a pass that repeats with unit Q, the
 * coordinates fit the TMU centred (backend_region_pass_fits).  A rectangle
 * whose sides are mixed is halved across the side along which Q, and with it
 * the texel step, changes more; others across their longer side.  A sample
 * with no side (Q is 0 there) or whose coordinates do not fit (are not
 * numbers) sends the draw to the CPU while none of it is submitted, and is
 * left out after that: the part already submitted cannot be taken back, and
 * the CPU renderer would draw it again.  The rectangles of side `first` are
 * drawn at once, those of the other side are deferred (filter_deferred) and
 * drawn after them by the caller, or earlier when the list is full: the
 * rectangles are disjoint, so the order does not matter, and a triangle
 * takes one op per side. */
static int backend_filter_regions(MiniGLRixBackend *backend, const MiniGLRixVertex *a,
                                  const MiniGLRixVertex *b, const MiniGLRixVertex *c,
                                  const RixVertex *v, const BackendTilePlanes *planes,
                                  int x0, int y0, int x1, int y1, unsigned first)
{
    const MiniGLRixRecordedOp *op = &backend->ops[backend->op_count - 1U];
    float shift[2] = { 0.0f, 0.0f };
    int one = x1 - x0 <= 1 && y1 - y0 <= 1;
    int side = backend_filter_rect(backend, v, planes, x0, y0, x1, y1, one);
    int fits = 0, split_y;

    if (side == -2)
        return 1;
    if (side >= 0)
        fits = !backend_unit_repeat(op->wrap_s, op->wrap_t, v) ||
               backend_region_pass_fits(v, x0, y0, x1, y1, shift);
    if (fits) {
        MiniGLRixFilterRect rect = { (uint16_t)x0, (uint16_t)y0, (uint16_t)x1, (uint16_t)y1,
                                     shift[0], shift[1] };

        if ((unsigned)side == first)
            return backend_filter_emit(backend, a, b, c, &rect, first);
        if (backend->filter_deferred_count == MINIGL_RIX_FILTER_DEFERRED &&
            !backend_filter_flush_deferred(backend, a, b, c, (unsigned)side))
            return 0;
        backend->filter_deferred[backend->filter_deferred_count++] = rect;
        return 1;
    }
    if (one)
        return backend->draw_submitted;
    split_y = side < 0 ? backend_tile_split_y(planes, 2U, x0, y0, x1, y1) :
              y1 - y0 > x1 - x0;
    if (!split_y) {
        int line = (y0 + y1 - 1) / 2;
        int mid = side < 0 ? backend_filter_crossing(&backend->filter_split, planes, x0, x1 - 1,
                                                     0, line) : -1;

        if (mid <= x0)
            mid = side < 0 ? backend_filter_near_cut(&backend->filter_split, planes, x0, x1 - 1,
                                                     0, line) :
                             x0 + (x1 - x0) / 2;
        return backend_filter_regions(backend, a, b, c, v, planes, x0, y0, mid, y1, first) &&
               backend_filter_regions(backend, a, b, c, v, planes, mid, y0, x1, y1, first);
    }
    {
        int line = (x0 + x1 - 1) / 2;
        int mid = side < 0 ? backend_filter_crossing(&backend->filter_split, planes, y0, y1 - 1,
                                                     1, line) : -1;

        if (mid <= y0)
            mid = side < 0 ? backend_filter_near_cut(&backend->filter_split, planes, y0, y1 - 1,
                                                     1, line) :
                             y0 + (y1 - y0) / 2;
        return backend_filter_regions(backend, a, b, c, v, planes, x0, y0, x1, mid, first) &&
               backend_filter_regions(backend, a, b, c, v, planes, x0, mid, x1, y1, first);
    }
}

int minigl_rix_backend_add_triangle(MiniGLRixBackend *backend,
                                    const MiniGLRixVertex *a,
                                    const MiniGLRixVertex *b,
                                    const MiniGLRixVertex *c)
{
    MiniGLRixVertex copies[3];

    if (backend == NULL || a == NULL || b == NULL || c == NULL)
        return 0;
    return backend_add_triangle(backend, backend_unit_vertex(backend, a, &copies[0]),
                                backend_unit_vertex(backend, b, &copies[1]),
                                backend_unit_vertex(backend, c, &copies[2]), NULL);
}

/* One axis of an axis-aligned blit. The two vertices on the same edge must
 * agree on the texture coordinate. */
static int backend_blit_axis(float x0, float x1, float x2, float s0, float s1, float s2,
                             float start, float *origin, float *step)
{
    float slope, delta;
    double from0, from1, fixed;

    if (x0 == x1 && s0 == s1) {
        x1 = x2;
        s1 = s2;
    } else if (!(x0 == x2 && s0 == s2) && !(x1 == x2 && s1 == s2)) {
        return 0;
    }
    if (!(fabsf(x1 - x0) >= 1.0f && s0 >= 0.0f && s0 <= 1.0f &&
          s1 >= 0.0f && s1 <= 1.0f))
        return 0;
    /* Round the gradient to the walker's S3.28 first. At a texel boundary
     * GL_NEAREST takes the higher index. Anchor the rounded line at the end
     * where it would otherwise undershoot, for either direction of travel.
     * Round up the origin through both the integer and float conversions. */
    /* Scale S, T and Q by four before quantising the gradient. This
     * leaves two more fractional bits for long spans without taking a
     * unit coordinate or its step near the signed accumulator limit. */
    slope = (s1 - s0) * 0x1p30f / (x1 - x0);
    /* The rounded gradient can add half a fixed unit per pixel. Rounding
     * the origin upward can add another 64 units (one float ULP below
     * 2^30). If their sum can consume the half-step to a texel edge,
     * truncate the gradient so the high end stays anchored there. */
    delta = fabsf(slope) <= fabsf(x1 - x0) + 2.0f * 64.0f ? truncf(slope) : roundf(slope);
    from0 = s0 * 0x1p30 + ((double)start - x0) * delta;
    from1 = s1 * 0x1p30 + ((double)start - x1) * delta;
    fixed = ceil(from0 > from1 ? from0 : from1);
    *origin = (float)fixed;
    if (*origin < fixed)
        *origin = nextafterf(*origin, INFINITY);
    *origin *= 0x1p-28f;
    *step = delta * 0x1p-28f;
    return 1;
}

/* The 18-bit RasterIX perspective unit truncates S and T before multiplying
 * by the reciprocal of Q. With the usual normalized W (1/sqrt(3)), texel
 * boundaries fall between representable values. For affine nearest blits
 * use Q just below four (mantissa 131070). ComputeRecip gives exactly
 * 32768, and the normalizer shifts the scaled S and T left one bit.
 * The resulting S16.15 is (S3.28 >> 18) << 3: every power-of-two
 * texel boundary survives.
 *
 * Use the original half-pixel shift, not the coverage grid (which rounds
 * -0.5 to -15/32), and evaluate at the clipped box start. */
static void backend_nearest_blit(RixTriangle *triangle, const RixVertex *v)
{
    uint32_t start = triangle->words[RIX_WORD_BB_START];
    float stq[9] = { 0.0f, 0.0f, 4.0f - 0x1p-14f };

    if (v[0].w > 0.0f && v[0].w == v[1].w && v[0].w == v[2].w &&
        v[0].q == 1.0f && v[1].q == 1.0f && v[2].q == 1.0f &&
        backend_blit_axis(v[0].x, v[1].x, v[2].x, v[0].s, v[1].s, v[2].s,
                          (float)(start & 0xffffU), &stq[0], &stq[3]) &&
        backend_blit_axis(v[0].y, v[1].y, v[2].y, v[0].t, v[1].t, v[2].t,
                          (float)(start >> 16), &stq[1], &stq[7]))
        memcpy(&triangle->words[RIX_WORD_TEXTURE], stq, sizeof(stq));
}

static int backend_add_triangle(MiniGLRixBackend *backend, const MiniGLRixVertex *a,
                                const MiniGLRixVertex *b, const MiniGLRixVertex *c,
                                const BackendRegion *region)
{
    int texture1_pass;
    uint32_t c_setup;
    RixVertex vertices[3];
    RixVertex texture1_vertices[3];
    RixTriangle prepared;
    RixTriangle prepared_texture1;
    RixTriangle *triangle;
    MiniGLRixRecordedOp *op;
    size_t triangle_words;
    unsigned int passes;
    int in_place;
    uint8_t *slot;
    if (backend == NULL || !backend->collecting || a == NULL || b == NULL || c == NULL)
        return 0;
    op = &backend->ops[backend->op_count - 1U];
    if (op->scissor_empty) {
        minigl_profile_count(MGLP_N_CULLED, 1U);
        return 1;
    }
    if (region == NULL) {
        const float distances[3] = { a->fog, b->fog, c->fog };

        if (!backend_fog_distance(backend, distances, 3U))
            return 0;
        op = &backend->ops[backend->op_count - 1U];
    }
    passes = op->two_pass ? 2U : 1U;
    c_setup = minigl_profile_cycles();
    /* RasterIX descriptors use the OpenGL bottom-up y axis; the raster
     * service delivers top-down screen rows, so reflect y once here.
     * RasterIX samples pixel i at the integer position i, OpenGL and the
     * CPU rasterizer at its centre i + 0.5: moving the vertices half a pixel
     * back on both axes makes coverage and every interpolated attribute
     * (colour, depth, texture coordinates) match.  Without it, a texture
     * drawn 1:1 was sampled on texel edges, where nearest filtering picks
     * either neighbour. */
    {
        float za = a->z;
        float zb = b->z;
        float zc = c->z;
        float top = (float)backend->height - 0.5f;
        if (op->depth_remap) {
            za = op->depth_base + za * op->depth_scale;
            zb = op->depth_base + zb * op->depth_scale;
            zc = op->depth_base + zc * op->depth_scale;
        }
        vertices[0] = (RixVertex){a->x - 0.5f, top - a->y, za, a->reciprocal_w * op->fog_w_scale,
                                  a->rgba, a->s, a->t, a->q};
        vertices[1] = (RixVertex){b->x - 0.5f, top - b->y, zb, b->reciprocal_w * op->fog_w_scale,
                                  b->rgba, b->s, b->t, b->q};
        vertices[2] = (RixVertex){c->x - 0.5f, top - c->y, zc, c->reciprocal_w * op->fog_w_scale,
                                  c->rgba, c->s, c->t, c->q};
        backend_polygon_offset(backend, &op->state, vertices);
    }
    if (passes == 2U) {
        texture1_vertices[0] = vertices[0];
        texture1_vertices[1] = vertices[1];
        texture1_vertices[2] = vertices[2];
        if (op->secondary) {
            /* The second pass draws the secondary colour as the vertex
             * colour; the geometry and the other attributes are the first
             * pass's and unused, the texture being off. */
            texture1_vertices[0].rgba = a->spec;
            texture1_vertices[1].rgba = b->spec;
            texture1_vertices[2].rgba = c->spec;
        } else {
            texture1_vertices[0].s = a->s1;
            texture1_vertices[0].t = a->t1;
            texture1_vertices[0].q = a->q1;
            texture1_vertices[1].s = b->s1;
            texture1_vertices[1].t = b->t1;
            texture1_vertices[1].q = b->q1;
            texture1_vertices[2].s = c->s1;
            texture1_vertices[2].t = c->t1;
            texture1_vertices[2].q = c->q1;
        }
    }
    texture1_pass = passes == 2U && !op->secondary;
    if (__builtin_expect(op->choose, 0) && region == NULL) {
        if (!backend_choose_side(backend, vertices)) {
            backend->reject_stage = MINIGL_RIX_REJECT_RECORD;
            return 0;
        }
        op = &backend->ops[backend->op_count - 1U];
    }
    if (__builtin_expect(op->tiled, 0) && region == NULL) {
        BackendTilePlanes planes;
        int box[4];
        int area = backend_tile_planes(vertices, &planes, 0);

        if (area == 0 || (area > 0 && !backend_region_box(backend, op, vertices, box))) {
            minigl_profile_count(MGLP_N_CULLED, 1U);
            return 1;
        }
        if (area < 0 || !backend_tile_regions(backend, a, b, c, vertices, &planes, box[0],
                                              box[1], box[2], box[3])) {
            backend->reject_stage = MINIGL_RIX_REJECT_RECORD;
            return 0;
        }
        return 1;
    }
    if (__builtin_expect(op->filter_split != 0U, 0) && region == NULL) {
        /* Points and lines: the CPU renderer takes their footprint otherwise
         * (none, or along the line), which these planes do not give. */
        BackendTilePlanes planes;
        int box[4];
        int area = backend->primitive_triangles ? -1 : backend_tile_planes(vertices, &planes, 1);

        if (area == 0 || (area > 0 && !backend_region_box(backend, op, vertices, box))) {
            minigl_profile_count(MGLP_N_CULLED, 1U);
            return 1;
        }
        if (area > 0) {
            /* The side the op samples first, so the triangle switches once. */
            unsigned first = op->filter_split - 1U;

            backend->filter_deferred_count = 0U;
            if (backend_filter_regions(backend, a, b, c, vertices, &planes, box[0], box[1],
                                       box[2], box[3], first) &&
                backend_filter_flush_deferred(backend, a, b, c, first ^ 1U))
                return 1;
        } else if (!backend->primitive_triangles && backend->draw_submitted &&
                   backend_region_box(backend, op, vertices, box)) {
            /* Planes that are not numbers give no side.  Part of the draw
             * is submitted, so the triangle is drawn whole with the side the
             * op samples rather than handed to the CPU (see
             * backend_filter_regions). */
            BackendRegion region;

            memset(&region, 0, sizeof(region));
            region.rect = (RixScissor){ (uint16_t)box[0], (uint16_t)box[1], (uint16_t)box[2],
                                        (uint16_t)box[3], 1U };
            return backend_add_triangle(backend, a, b, c, &region);
        }
        backend->reject_stage = MINIGL_RIX_REJECT_RECORD;
        return 0;
    }
    if (region == NULL && backend->edge_rules == 0U &&
        (backend_repeat_too_wide(op->wrap_s, op->wrap_t, vertices) ||
         (texture1_pass && backend_repeat_too_wide(op->texture1_wrap_s, op->texture1_wrap_t,
                                                   texture1_vertices)))) {
        /* The rectangles are fitted to the coordinates as the application
         * gave them: one pass may already be centred above. */
        RixVertex raw[3], raw1[3];
        const MiniGLRixVertex *in[3] = { a, b, c };
        unsigned i;
        int split;

        for (i = 0U; i < 3U; ++i) {
            raw[i] = raw1[i] = vertices[i];
            raw[i].s = in[i]->s;
            raw[i].t = in[i]->t;
            raw[i].q = in[i]->q;
            raw1[i].s = in[i]->s1;
            raw1[i].t = in[i]->t1;
            raw1[i].q = in[i]->q1;
        }
        split = backend_split_regions(
            backend, op, a, b, c, backend_unit_repeat(op->wrap_s, op->wrap_t, raw) ? raw : NULL,
            texture1_pass && backend_unit_repeat(op->texture1_wrap_s, op->texture1_wrap_t, raw1) ?
                raw1 : NULL);
        if (split >= 0)
            return split;
    }
    if (region != NULL && op->tiled)
        backend_tile_texcoords_of(vertices, &region->tile);
    else if (region != NULL && backend_unit_repeat(op->wrap_s, op->wrap_t, vertices))
        backend_region_texcoords(vertices, region->shift_s, region->shift_t);
    else if (!backend_prepare_texcoords(op->wrap_s, op->wrap_t,
                                        op->state.rix_combine_inputs != 0U,
                                        !backend->draw_submitted, vertices, 3U) ||
             (__builtin_expect(op->cube != 0U, 0) && !backend_scale_cube_coords(vertices, 3U))) {
        backend->reject_stage = MINIGL_RIX_REJECT_RECORD;
        return 0;
    }
    if (texture1_pass) {
        if (region != NULL &&
            backend_unit_repeat(op->texture1_wrap_s, op->texture1_wrap_t, texture1_vertices))
            backend_region_texcoords(texture1_vertices, region->shift_s1, region->shift_t1);
        else if (!backend_prepare_texcoords(op->texture1_wrap_s, op->texture1_wrap_t, 0,
                                            !backend->draw_submitted, texture1_vertices, 3U)) {
            backend->reject_stage = MINIGL_RIX_REJECT_TEXTURE1;
            return 0;
        }
    }
    /* The triangle words are known before setup runs; when the current
     * buffer certainly has room (the complement of the flush condition
     * below), rix_setup_triangle writes the descriptor straight into the
     * backend array instead of a stack copy that is then duplicated. */
    slot = NULL;
    triangle_words = (passes + op->fogged) * (RIX_TRIANGLE_WORDS + 1U);
    if (op->two_pass && !op->batched)
        triangle_words += backend_two_pass_state_words(backend, op, 0U,
                                                       op->triangle_count != 0U) +
                          backend_two_pass_state_words(backend, op, 1U, 1);
    if (backend->triangle_count < MINIGL_RIX_MAX_TRIANGLES &&
        backend_direct_room(backend, 1U) &&
        backend->command_words_estimate + triangle_words <=
            backend_word_budget(backend)) {
        if (backend_last_direct(backend)) {
            /* The descriptor goes straight behind its stream header in the
             * held packet; the header and length are committed below. */
            slot = backend->packet.bytes + backend->packet.length;
            triangle = (RixTriangle *)(void *)(slot + sizeof(uint32_t));
        } else {
            triangle = &backend->triangles[backend->triangle_count];
        }
        in_place = 1;
    } else {
        triangle = &prepared;
        in_place = 0;
    }
    if (!rix_setup_triangle(triangle, &vertices[0], &vertices[1], &vertices[2],
                            region != NULL ? &region->rect : &op->scissor)) {
        minigl_profile_geom_add_cycles(MGLP_GEOM_SETUP, c_setup);
        /* Zero area at RasterIX's 1/32-pixel precision, or no pixel inside
         * the scissor: the engine would draw nothing. Failing here aborted
         * the whole draw and, through MINIGL_RIX_CPU_FALLBACKS_PER_FRAME,
         * put the rest of the frame on the CPU rasterizer with no logged
         * reason. Slivers from polygon fans and distant models produce
         * such triangles. */
        minigl_profile_count(MGLP_N_CULLED, 1U);
        return 1;
    }
    if (backend->edge_rules != 0U)
        backend_apply_edge_rules(triangle, backend->edge_rules);
    if (op->min_filter == GL_NEAREST && op->mag_filter == GL_NEAREST &&
        !op->cube && !op->tiled && !backend->primitive_triangles && region == NULL)
        backend_nearest_blit(triangle, vertices);
    if (passes == 2U) {
        RixTriangle *texture1 = in_place ?
            &backend->texture1_triangles[backend->triangle_count] :
            &prepared_texture1;

        backend_copy_triangle(texture1, triangle);
        if (!(op->secondary ?
              rix_setup_color(texture1, &texture1_vertices[0], &texture1_vertices[1],
                              &texture1_vertices[2]) :
              rix_setup_texture(texture1, &texture1_vertices[0], &texture1_vertices[1],
                                &texture1_vertices[2]))) {
            minigl_profile_geom_add_cycles(MGLP_GEOM_SETUP, c_setup);
            backend->reject_stage = op->secondary ? MINIGL_RIX_REJECT_RECORD :
                                                    MINIGL_RIX_REJECT_TEXTURE1;
            return 0;
        }
        if (texture1_pass && op->texture1_min_filter == GL_NEAREST &&
            op->texture1_mag_filter == GL_NEAREST && !op->cube && !op->tiled &&
            !backend->primitive_triangles && region == NULL)
            backend_nearest_blit(texture1, texture1_vertices);
    }
    uint32_t c_rec = minigl_profile_geom_split(MGLP_GEOM_SETUP, c_setup);
    if (!in_place) {
        if (backend->triangle_count == MINIGL_RIX_MAX_TRIANGLES ||
            !backend_direct_room(backend, 1U) ||
            backend->command_words_estimate + triangle_words >
                backend_word_budget(backend)) {
            backend->reject_stage = MINIGL_RIX_REJECT_BUDGET;
            if (backend->triangle_count == 0U && op->triangle_count == 0U) {
                minigl_profile_geom_add_cycles(MGLP_GEOM_REC, c_rec);
                return 0;
            }
            MiniGLRixRecordedOp reopened = *op;

            /* A tiled op samples the tile of the rectangle being added, a
             * split-filter op the side of it and a choose op the image its
             * triangle took, which recording the draw again would not
             * choose. */
            if (!backend_flush(backend, 1) ||
                !(reopened.tiled || reopened.filter_split || reopened.choose ?
                      backend_reopen_op(backend, &reopened) : backend_record_draw(backend))) {
                minigl_profile_geom_add_cycles(MGLP_GEOM_REC, c_rec);
                return 0;
            }
            op = &backend->ops[backend->op_count - 1U];
            /* The triangle's fog coordinate was checked against the op it
             * continues (backend_fog_distance). */
            op->fog_distance = reopened.fog_distance;
            backend->draw_submitted = 1U;
            triangle_words = (passes + op->fogged) * (RIX_TRIANGLE_WORDS + 1U);
            if (op->two_pass && !op->batched)
                triangle_words += backend_two_pass_state_words(backend, op, 0U, 0) +
                                  backend_two_pass_state_words(backend, op, 1U, 1);
            if (backend->command_words_estimate + triangle_words >
                backend_word_budget(backend)) {
                minigl_profile_geom_add_cycles(MGLP_GEOM_REC, c_rec);
                return 0;
            }
            backend->reject_stage = MINIGL_RIX_REJECT_NONE;
        }
        if (backend_last_direct(backend)) {
            if (!backend_direct_put(backend, &prepared)) {
                minigl_profile_geom_add_cycles(MGLP_GEOM_REC, c_rec);
                return 0;
            }
        } else {
            triangle = &backend->triangles[backend->triangle_count];
            backend_copy_triangle(triangle, &prepared);
            if (passes == 2U)
                backend_copy_triangle(&backend->texture1_triangles[backend->triangle_count],
                                      &prepared_texture1);
        }
    } else if (slot != NULL) {
        memcpy(slot, &(const uint32_t){BACKEND_TRIANGLE_HEADER}, sizeof(uint32_t));
        backend->packet.length += BACKEND_TRIANGLE_STRIDE;
    }
    ++backend->triangle_count;
    ++op->triangle_count;
    backend->command_words_estimate += triangle_words;
    minigl_profile_count(MGLP_N_TRIANGLES, 1U);
    minigl_profile_geom_add_cycles(MGLP_GEOM_REC, c_rec);
    return 1;
}

/* The general route for a point's pixel square: two triangles through the
 * generic setup, vertices carrying the point's attributes. */
static int backend_add_point_triangles(MiniGLRixBackend *backend, int x_first,
                                       int y_first, int x_last, int y_last,
                                       const MiniGLRixVertex *vertex)
{
    MiniGLRixVertex corner[4];
    unsigned index;
    int ok;

    for (index = 0U; index < 4U; ++index)
        corner[index] = *vertex;
    corner[0].x = corner[3].x = (float)x_first;
    corner[1].x = corner[2].x = (float)x_last + 1.0f;
    corner[0].y = corner[1].y = (float)y_first;
    corner[2].y = corner[3].y = (float)y_last + 1.0f;
    backend->primitive_triangles = 1U;
    ok = minigl_rix_backend_add_triangle(backend, &corner[0], &corner[1], &corner[2]) &&
         minigl_rix_backend_add_triangle(backend, &corner[0], &corner[2], &corner[3]);
    backend->primitive_triangles = 0U;
    return ok;
}

/* A point's pixel square needs no float plane setup: every vertex carries the
 * same attributes, so rix_setup_constants derives the attribute words once
 * and only the integer edge words depend on the square.  It is queued as one
 * descriptor whose bounding box is the square (rix_setup_square: every sample
 * covered exactly once).  Squares that route cannot take (too large) use
 * rix_setup_square_pair, which writes word for word what the general setup
 * writes for the two triangles, as does the whole path when compiled with
 * MINIGL_RIX_POINT_PAIR_ONLY.  A second texture pass, attributes whose
 * constants are not finite, a nearly full command buffer and far-off
 * coordinates queue the two general triangles. */
#define MINIGL_RIX_POINT_COORD_LIMIT 32768

int minigl_rix_backend_add_point_square(MiniGLRixBackend *backend, int x_first,
                                        int y_first, int x_last, int y_last,
                                        const MiniGLRixVertex *vertex)
{
    MiniGLRixRecordedOp *op;
    RixConstAttrs attrs;
    RixVertex constant;
    uint32_t c_setup;
    uint32_t c_rec;
    unsigned written;
    int single;
    RixTriangle *out0;
    RixTriangle *out1;
    uint8_t *slot = NULL;
    MiniGLRixVertex copy;

    if (backend == NULL || !backend->collecting || vertex == NULL)
        return 0;
    vertex = backend_unit_vertex(backend, vertex, &copy);
    op = &backend->ops[backend->op_count - 1U];
    if (op->scissor_empty) {
        minigl_profile_count(MGLP_N_CULLED, 2U);
        return 1;
    }
    if (!backend_fog_distance(backend, &vertex->fog, 1U))
        return 0;
    op = &backend->ops[backend->op_count - 1U];
    if (op->two_pass || op->tiled || op->choose || op->filter_split ||
        x_first < -MINIGL_RIX_POINT_COORD_LIMIT ||
        y_first < -MINIGL_RIX_POINT_COORD_LIMIT || x_last > MINIGL_RIX_POINT_COORD_LIMIT ||
        y_last > MINIGL_RIX_POINT_COORD_LIMIT || x_last < x_first || y_last < y_first ||
        backend->height > MINIGL_RIX_POINT_COORD_LIMIT ||
        backend->triangle_count + 2U > MINIGL_RIX_MAX_TRIANGLES ||
        !backend_direct_room(backend, 2U) ||
        backend->command_words_estimate + 2U * (RIX_TRIANGLE_WORDS + 1U) >
            backend_word_budget(backend))
        return backend_add_point_triangles(backend, x_first, y_first, x_last, y_last, vertex);
    if (backend_last_direct(backend)) {
        /* Descriptors land behind their stream headers; both slots are
         * written before the length is committed, so a rejected first
         * triangle still lets the second take the first slot. */
        slot = backend->packet.bytes + backend->packet.length;
        out0 = (RixTriangle *)(void *)(slot + sizeof(uint32_t));
        out1 = (RixTriangle *)(void *)(slot + sizeof(uint32_t) + BACKEND_TRIANGLE_STRIDE);
    } else {
        out0 = &backend->triangles[backend->triangle_count];
        out1 = &backend->triangles[backend->triangle_count + 1U];
    }
    c_setup = minigl_profile_cycles();
    constant.z = op->depth_remap ? op->depth_base + vertex->z * op->depth_scale : vertex->z;
    constant.w = vertex->reciprocal_w * op->fog_w_scale;
    constant.rgba = vertex->rgba;
    constant.s = vertex->s;
    constant.t = vertex->t;
    constant.q = vertex->q;
    if (!backend_prepare_texcoords(op->wrap_s, op->wrap_t, op->state.rix_combine_inputs != 0U,
                                   1, &constant, 1U) ||
        (__builtin_expect(op->cube != 0U, 0) && !backend_scale_cube_coords(&constant, 1U)) ||
        !rix_setup_constants(&attrs, &constant))
        return backend_add_point_triangles(backend, x_first, y_first, x_last, y_last, vertex);
#ifndef MINIGL_RIX_POINT_PAIR_ONLY
    single = rix_setup_square(out0, &attrs,
                              x_first, x_last + 1, (int)backend->height - 1 - y_last,
                              (int)backend->height - y_first, &op->scissor);
#else
    single = -1;
#endif
    if (single >= 0) {
        written = (unsigned)single;
    } else {
        float top = (float)backend->height - 0.5f;

        written = rix_setup_square_pair(out0, out1, &attrs,
                                        (float)x_first - 0.5f, (float)(x_last + 1) - 0.5f,
                                        top - (float)y_first, top - ((float)y_last + 1.0f),
                                        &op->scissor);
    }
    c_rec = minigl_profile_geom_split(MGLP_GEOM_SETUP, c_setup);
    if (written == 0U) {
        minigl_profile_count(MGLP_N_CULLED, 2U);
        return 1;
    }
    if (slot != NULL) {
        unsigned index;

        for (index = 0U; index < written; ++index)
            memcpy(slot + index * BACKEND_TRIANGLE_STRIDE,
                   &(const uint32_t){BACKEND_TRIANGLE_HEADER}, sizeof(uint32_t));
        backend->packet.length += written * BACKEND_TRIANGLE_STRIDE;
    }
    backend->triangle_count += written;
    op->triangle_count += written;
    backend->command_words_estimate += written * (RIX_TRIANGLE_WORDS + 1U);
    minigl_profile_count(MGLP_N_TRIANGLES, written);
    minigl_profile_geom_add_cycles(MGLP_GEOM_REC, c_rec);
    return 1;
}

/* The line is a parallelogram one pixel across the minor axis, centred on
 * the segment and ending on the endpoints, split along a diagonal: lo, hi
 * are the corners below and above the segment in RasterIX's axes (y up,
 * samples at pixel centres).  Both corners at an end carry that endpoint's
 * attributes, so every plane varies along the major axis alone, linearly
 * between the endpoints as line_screen interpolates.  line_screen covers:
 *  - x-major: the columns whose centre lies between the endpoints, ends
 *    included, and in each the row whose centre (y down) is in
 *    [py - 1/2, py + 1/2): with y up, the low edge is left out and the high
 *    edge covered;
 *  - y-major: the rows between the endpoints, ends included, and in each the
 *    column whose centre is in [px - 1/2, px + 1/2): the low edge covered,
 *    the high one left out.
 * The first triangle (a_lo, b_lo, b_hi) has edge 0 on the b end, edge 1 on
 * the shared diagonal and edge 2 on the low side; the second (a_lo, b_hi,
 * a_hi) has edge 0 on the high side, edge 1 on the a end and edge 2 on the
 * diagonal.  Exactly one of them covers a sample on the diagonal: the edge
 * functions there are exact negatives.  The diagonal ends on a_lo, which
 * belongs to the low side and the a end, and on b_hi, which belongs to the
 * high side and the b end, so the triangle whose side is left out takes the
 * diagonal: there its side decides one corner and the b or a end the
 * other, and in the other triangle the diagonal leaves both out. */
int minigl_rix_backend_add_line(MiniGLRixBackend *backend, const MiniGLRixVertex *a,
                                const MiniGLRixVertex *b)
{
    MiniGLRixVertex a_lo, a_hi, b_lo, b_hi, a_copy, b_copy;
    uint8_t first, second;
    int x_major, ok;

    if (backend == NULL || !backend->collecting || a == NULL || b == NULL)
        return 0;
    a = backend_unit_vertex(backend, a, &a_copy);
    b = backend_unit_vertex(backend, b, &b_copy);
    x_major = fabsf(b->x - a->x) >= fabsf(b->y - a->y);
    a_lo = a_hi = *a;
    b_lo = b_hi = *b;
    if (x_major) {
        /* Screen rows grow downwards: the corner below the segment in
         * RasterIX's axes is the one half a row further down the screen. */
        a_lo.y += 0.5f; b_lo.y += 0.5f;
        a_hi.y -= 0.5f; b_hi.y -= 0.5f;
        first = BACKEND_EDGES(BACKEND_EDGE_INCLUDE, BACKEND_EDGE_INCLUDE,
                              BACKEND_EDGE_EXCLUDE);
        second = BACKEND_EDGES(BACKEND_EDGE_INCLUDE, BACKEND_EDGE_INCLUDE,
                               BACKEND_EDGE_EXCLUDE);
    } else {
        a_lo.x -= 0.5f; b_lo.x -= 0.5f;
        a_hi.x += 0.5f; b_hi.x += 0.5f;
        first = BACKEND_EDGES(BACKEND_EDGE_INCLUDE, BACKEND_EDGE_EXCLUDE,
                              BACKEND_EDGE_INCLUDE);
        second = BACKEND_EDGES(BACKEND_EDGE_EXCLUDE, BACKEND_EDGE_INCLUDE,
                               BACKEND_EDGE_INCLUDE);
    }
    backend->primitive_triangles = 1U;
    backend->edge_rules = first;
    ok = minigl_rix_backend_add_triangle(backend, &a_lo, &b_lo, &b_hi);
    backend->edge_rules = second;
    ok = ok && minigl_rix_backend_add_triangle(backend, &a_lo, &b_hi, &a_hi);
    backend->edge_rules = 0U;
    backend->primitive_triangles = 0U;
    return ok;
}

int minigl_rix_backend_end_draw(MiniGLRixBackend *backend, uint32_t color_address,
                                uint32_t depth_address)
{
    if (backend == NULL || !backend->collecting)
        return 0;
    if (color_address != backend->color_address || depth_address != backend->depth_address ||
        backend->stencil_address != backend->stencil_target_address) {
        backend->reject_stage = MINIGL_RIX_REJECT_END_TARGET;
        return 0;
    }
    backend->collecting = 0U;
    /* RasterIX would otherwise sit idle until the command budget fills or
     * the frame ends: when nothing is queued or rendering, hand over what is
     * recorded so far and keep recording behind it. */
    if (backend->platform.async_feed && backend->op_count != 0U) {
        if (minigl_rix_backend_work_outstanding(backend))
            (void)backend_retire_async(backend);
        if (!minigl_rix_backend_work_outstanding(backend) &&
            !backend_flush(backend, 1))
            return 0;
    }
    return 1;
}
static void backend_recalculate_command_words(MiniGLRixBackend *backend)
{
    size_t op_index;

    backend->command_words_estimate = backend_frame_words(backend);
    for (op_index = 0U; op_index < backend->op_count; ++op_index) {
        const MiniGLRixRecordedOp *op = &backend->ops[op_index];

        if (op->type == MINIGL_RIX_OP_CLEAR) {
            backend->command_words_estimate += backend->stencil_address != 0U ?
                RIX_NATIVE_CLEAR_WORDS : 37U + backend_capability_words(backend) +
                (op->scissor.enabled ? BACKEND_CLEAR_SCISSOR_WORDS : 0U);
        } else {
            if (!op->two_pass) {
                if (!op->inherits_state)
                    backend->command_words_estimate +=
                        backend_draw_state_words(backend, op, 0U);
                backend->command_words_estimate += op->triangle_count *
                    (RIX_TRIANGLE_WORDS + 1U);
            } else if (op->batched) {
                backend->command_words_estimate +=
                    backend_draw_state_words(backend, op, 0U) +
                    backend_two_pass_state_words(backend, op, 1U, 1) +
                    (op->fogged ? backend_fog_pass_words(backend) : 0U) +
                    op->triangle_count * (2U + op->fogged) * (RIX_TRIANGLE_WORDS + 1U);
            } else {
                size_t triangle_index;

                for (triangle_index = 0U; triangle_index < op->triangle_count;
                     ++triangle_index) {
                    backend->command_words_estimate += 2U * (RIX_TRIANGLE_WORDS + 1U);
                    backend->command_words_estimate +=
                        backend_two_pass_state_words(backend, op, 0U,
                                                     triangle_index != 0U);
                    backend->command_words_estimate +=
                        backend_two_pass_state_words(backend, op, 1U, 1);
                }
            }
        }
    }
}

/* Drops the pin of `slot` once no recorded op samples it any more. */
static void backend_unpin_unused(MiniGLRixBackend *backend, uint16_t slot)
{
    size_t index;

    if (slot >= MINIGL_RIX_MAX_TEXTURES || backend->recorded_pins[slot] == 0U)
        return;
    for (index = 0U; index < backend->op_count; ++index) {
        const MiniGLRixRecordedOp *recorded = &backend->ops[index];

        if (recorded->type == MINIGL_RIX_OP_DRAW &&
            (recorded->texture_slot == slot || recorded->texture1_slot == slot))
            return;
    }
    backend->recorded_pins[slot] = 0U;
    if (backend->textures[slot].pin_count != 0U)
        --backend->textures[slot].pin_count;
}

/* A cube draw records one op per run of triangles on a face: all of them go,
 * from the op begin_draw recorded on. */
void minigl_rix_backend_abort_draw(MiniGLRixBackend *backend)
{
    size_t first;
    size_t removed;
    size_t index;

    if (backend == NULL || !backend->collecting)
        return;
    backend->collecting = 0U;
    if (backend->op_count == 0U ||
        backend->ops[backend->op_count - 1U].type != MINIGL_RIX_OP_DRAW)
        return;
    first = backend->draw_first_op;
    removed = backend->op_count;
    backend->triangle_count = backend->ops[first].first_triangle;
    backend->op_count = first;
    if (backend->packet_held && backend->packet_ops > backend->op_count) {
        /* Its words are the tail of the held packet. */
        backend->packet.length = backend->packet_mark;
        backend->packet.failed = 0;
        backend->packet_ops = backend->op_count;
    }
    if (backend->op_count == 0U)
        backend_release_packet(backend);
    for (index = first; index < removed; ++index) {
        backend_unpin_unused(backend, backend->ops[index].texture_slot);
        backend_unpin_unused(backend, backend->ops[index].texture1_slot);
    }
    backend_recalculate_command_words(backend);
}

int minigl_rix_backend_clear(MiniGLRixBackend *backend, uint16_t width,
                             uint16_t height, uint32_t color_address,
                             uint32_t depth_address, uint32_t mask,
                             uint32_t rgba, uint32_t depth)
{
    MiniGLRixRecordedOp *op;
    RixFragmentState fragment;
    RixTexEnvState environment;
    uint32_t features;
    RixScissor scissor;
    int scissored = 0;
    size_t words = 37U + backend_capability_words(backend);

    if (!minigl_rix_backend_available(backend) || width == 0U || height == 0U)
        return 0;
    if (backend->stencil_target_address != 0U) {
        if (!backend_stencil_target_valid(backend, width, height) ||
            (mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) != 0U)
            return 0;
        if ((backend->state.color_mask & 7U) == 0U)
            mask &= ~GL_COLOR_BUFFER_BIT;
        if ((mask & GL_COLOR_BUFFER_BIT) != 0U && !backend_full_rgb_mask(backend->state.color_mask))
            return 0;
        if ((backend->state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_WRITE) == 0U)
            mask &= ~GL_DEPTH_BUFFER_BIT;
        if ((backend->state.stencil.write_mask & RIX_STENCIL_VALUE_MASK) == 0U)
            mask &= ~GL_STENCIL_BUFFER_BIT;
        scissored = (backend->state.enabled_flags & ZZ9K_MGL_STATE_SCISSOR_TEST) != 0U;
        if (mask == 0U || (scissored &&
            !backend_scissor_rect(&backend->state, width, height, &scissor)))
            return 1;
        words = RIX_NATIVE_CLEAR_WORDS;
    } else if (!backend_maps_state(&backend->state, &fragment, &environment, &features) ||
               (backend->state.enabled_flags & ZZ9K_MGL_STATE_STENCIL_TEST) != 0U ||
               (mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT)) != 0U ||
               mask == 0U ||
               ((mask & GL_COLOR_BUFFER_BIT) != 0U &&
                !backend_full_rgb_mask(backend->state.color_mask))) {
        return 0;
    } else {
        scissored = (backend->state.enabled_flags & ZZ9K_MGL_STATE_SCISSOR_TEST) != 0U;
        if (scissored) {
            if (!backend_scissor_rect(&backend->state, width, height, &scissor))
                return 1;
            words += BACKEND_CLEAR_SCISSOR_WORDS;
        }
    }
    if (backend->frame_active &&
        backend_target_changed(backend, width, height, color_address, depth_address) &&
        !backend_flush(backend, 0))
        return 0;
    if (!backend->frame_active &&
        !backend_start_frame(backend, width, height, color_address, depth_address))
        return 0;
    if (backend->op_count == MINIGL_RIX_MAX_OPS ||
        backend->command_words_estimate + words >
            backend_word_budget(backend)) {
        if (!backend_flush(backend, 1))
            return 0;
    }
    op = &backend->ops[backend->op_count++];
    memset(op, 0, sizeof(*op));
    op->type = MINIGL_RIX_OP_CLEAR;
    op->state = backend->state;
    if (scissored)
        op->scissor = scissor;
    op->texture_slot = UINT16_MAX;
    op->mask = mask;
    op->color = rgba;
    op->depth = depth;
    backend->command_words_estimate += words;
    backend_direct_op(backend);
    return 1;
}
static int backend_wait_async(MiniGLRixBackend *backend, uintptr_t address);

int minigl_rix_backend_prepare_target(MiniGLRixBackend *backend,
                                      uint32_t *rgba, size_t pixels)
{
    size_t index;
    uint16_t *destination = (uint16_t *)rgba;

    if (backend == NULL || rgba == NULL)
        return 0;
    if (backend->platform.async_feed && backend->frame_active &&
        backend->color_address != (uint32_t)(uintptr_t)rgba &&
        !backend_flush(backend, 0))
        return 0;
    if (backend->platform.async_feed && !backend->frame_active &&
        backend_target_pending(backend, (uintptr_t)rgba)) {
        uint8_t saved_reason = backend->wait_reason;
        int ok;

        backend->wait_reason = MGLP_FEED_WAIT_TARGET;
        ok = backend_wait_async(backend, (uintptr_t)rgba);
        backend->wait_reason = saved_reason;
        if (!ok)
            return 0;
    }
    if (backend->surface_rgb565)
        return 1;
    for (index = 0U; index < pixels; ++index) {
        uint32_t value = rgba[index];
        destination[index] = (uint16_t)(((value >> 16U) & 0xf800U) |
                                        ((value >> 13U) & 0x07e0U) |
                                        ((value >> 11U) & 0x001fU));
    }
    if (backend->platform.cache_clean != NULL)
        backend->platform.cache_clean(backend->platform.context,
                                      (uintptr_t)rgba, pixels * 2U);
    backend->surface_rgb565 = 1U;
    return 1;
}

int minigl_rix_backend_make_cpu_visible(MiniGLRixBackend *backend,
                                        uint32_t *rgba, size_t pixels)
{
    size_t index;
    const uint16_t *source = (const uint16_t *)rgba;

    if (backend == NULL || rgba == NULL)
        return 0;
    if (!backend->surface_rgb565)
        return 1;
    if (!minigl_rix_backend_drain(backend))
        return 0;
    if (backend->platform.cache_invalidate != NULL)
        backend->platform.cache_invalidate(backend->platform.context,
                                           (uintptr_t)rgba, pixels * 2U);
    for (index = pixels; index != 0U; --index) {
        uint16_t value = source[index - 1U];
        uint32_t red = (uint32_t)((value >> 11U) & 0x1fU);
        uint32_t green = (uint32_t)((value >> 5U) & 0x3fU);
        uint32_t blue = (uint32_t)(value & 0x1fU);

        red = (red << 3U) | (red >> 2U);
        green = (green << 2U) | (green >> 4U);
        blue = (blue << 3U) | (blue >> 2U);
        rgba[index - 1U] = (red << 24U) | (green << 16U) |
                            (blue << 8U) | 0xffU;
    }
    backend->surface_rgb565 = 0U;
    return 1;
}

int minigl_rix_backend_surface_is_rgb565(const MiniGLRixBackend *backend)
{
    return backend != NULL && backend->surface_rgb565;
}

void minigl_rix_backend_discard_target(MiniGLRixBackend *backend, int rgb565)
{
    if (backend != NULL)
        backend->surface_rgb565 = rgb565 != 0;
}


int minigl_rix_backend_submit(MiniGLRixBackend *backend)
{
    int result;

    if (backend == NULL || !backend->available)
        return backend != NULL;
    if (backend->error || backend->collecting)
        return 0;
    result = backend_flush(backend, 0);
    return result;
}

static void backend_quarantine_owner(MiniGLRixBackend *backend, uint32_t owner,
                                     uint32_t *owners, size_t *count)
{
    size_t index;

    if (owner == 0U || backend->platform.quarantine_owner == NULL)
        return;
    for (index = 0U; index < *count; ++index)
        if (owners[index] == owner)
            return;
    owners[(*count)++] = owner;
    backend->platform.quarantine_owner(backend->platform.context, owner);
}

void minigl_rix_backend_quarantine_outstanding(MiniGLRixBackend *backend)
{
    uint32_t owners[MINIGL_RIX_COMMAND_BUFFERS * 4U];
    size_t count = 0U;
    uint8_t index;

    if (backend == NULL)
        return;
    for (index = 0U; index < backend_buffer_count(backend); ++index) {
        if (!backend->pending[index] ||
            (backend->platform.async_feed &&
             backend->ring_state[index] != MINIGL_RIX_RING_FEEDING &&
             backend->ring_state[index] != MINIGL_RIX_RING_RENDERING))
            continue;
        backend_quarantine_owner(backend, backend->pending_command_owner[index],
                                 owners, &count);
        backend_quarantine_owner(backend, backend->pending_color_owner[index],
                                 owners, &count);
        backend_quarantine_owner(backend, backend->pending_depth_owner[index],
                                 owners, &count);
        backend_quarantine_owner(backend, backend->pending_stencil_owner[index],
                                 owners, &count);
    }
}

/* 1 while wire dispatch must keep waiting for this ring. 0 when the ring
 * is idle, already failed, or the three-second wait expired: expiry disables
 * the backend (the watchdog log) and quarantines outstanding owners. */
int minigl_rix_backend_service_wait_blocks(MiniGLRixBackend *backend)
{
    if (backend == NULL || !backend->platform.async_feed)
        return 0;
    if (backend->error) {
        minigl_rix_backend_quarantine_outstanding(backend);
        backend_end_async_wait(backend);
        return 0;
    }
    if (!minigl_rix_backend_work_outstanding(backend)) {
        backend_end_async_wait(backend);
        return 0;
    }
    if (!backend_watch_async_wait(backend, MGLP_FEED_WAIT_DRAIN)) {
        backend_report_error(backend);
        minigl_rix_backend_quarantine_outstanding(backend);
        backend_end_async_wait(backend);
        return 0;
    }
    return 1;
}
int minigl_rix_backend_engine_idle(MiniGLRixBackend *backend)
{
    return backend != NULL && rix_drv_poll(&backend->driver, 0U) == RIX_DRV_OK;
}


/* Waits, feeding and retiring, until no submitted entry renders into the
 * colour target at `address`; address 0 waits for every submitted entry. */
static int backend_wait_async(MiniGLRixBackend *backend, uintptr_t address)
{
#define BACKEND_WAIT_OUTSTANDING() \
    (address != (uintptr_t)0U ? backend_target_pending(backend, address) : \
                                minigl_rix_backend_work_outstanding(backend))
    while (BACKEND_WAIT_OUTSTANDING()) {
        MiniGLProfileFeedWait reason = backend->wait_reason < MGLP_FEED_WAIT_COUNT ?
            (MiniGLProfileFeedWait)backend->wait_reason : MGLP_FEED_WAIT_DRAIN;

        if (minigl_rix_backend_try_feed(backend, RIX_DRV_FEED_SOURCE_PARKED) ==
            RIX_DRV_FEED_ERROR || backend->error) {
            backend_report_error(backend);
            backend_end_async_wait(backend);
            return 0;
        }
        if (!BACKEND_WAIT_OUTSTANDING())
            break;
        if (!backend_watch_async_wait(backend, reason)) {
            backend_report_error(backend);
            return 0;
        }
        if (!backend_yield_wait(backend, reason)) {
            uint32_t budget = RIX_TIMEOUT;

            while (budget-- != 0U && BACKEND_WAIT_OUTSTANDING()) {
                if (minigl_rix_backend_try_feed(
                        backend, RIX_DRV_FEED_SOURCE_PARKED) ==
                    RIX_DRV_FEED_ERROR || backend->error)
                    break;
            }
            if (backend->error) {
                backend_report_error(backend);
                return 0;
            }
            if (BACKEND_WAIT_OUTSTANDING())
                return 0;
        }
    }
#undef BACKEND_WAIT_OUTSTANDING
    backend_end_async_wait(backend);
    return 1;
}

int minigl_rix_backend_target_ready(MiniGLRixBackend *backend, uintptr_t address)
{
    if (backend == NULL || !backend->available)
        return backend != NULL;
    if (backend->error)
        return 0;
    if (!backend->platform.async_feed)
        return minigl_rix_backend_poll(backend);
    if (minigl_rix_backend_try_feed(backend, RIX_DRV_FEED_SOURCE_SWAP) ==
            RIX_DRV_FEED_ERROR ||
        backend->error) {
        backend_report_error(backend);
        return 0;
    }
    (void)backend_retire_async(backend);
    if (backend->error)
        return 0;
    if (backend->frame_active && backend->op_count != 0U &&
        (backend->color_address == (uint32_t)address ||
         (address != 0U && backend->stencil_address == (uint32_t)address)))
        return 0;
    return !backend_target_pending(backend, address);
}

int minigl_rix_backend_wait_target(MiniGLRixBackend *backend, uintptr_t address)
{
    if (backend == NULL)
        return 1;
    if (!backend->available || !backend->platform.async_feed)
        return minigl_rix_backend_drain(backend);
    if (backend->error) {
        backend_report_error(backend);
        return 0;
    }
    if (backend->frame_active && backend->op_count != 0U &&
        (backend->color_address == (uint32_t)address ||
         (address != 0U && backend->stencil_address == (uint32_t)address)) &&
        (backend->collecting || !backend_flush(backend, 0)))
        return 0;
    return backend_wait_async(backend, address);
}

int minigl_rix_backend_poll(MiniGLRixBackend *backend)
{
    size_t index;

    if (backend == NULL || !backend->available)
        return backend != NULL;
    if (backend->error)
        return 0;
    if (backend->platform.async_feed) {
        if (minigl_rix_backend_try_feed(backend, RIX_DRV_FEED_SOURCE_SWAP) ==
                RIX_DRV_FEED_ERROR ||
            backend->error) {
            backend_report_error(backend);
            return 0;
        }
        (void)backend_retire_async(backend);
        if (backend->error)
            return 0;
        return !minigl_rix_backend_work_outstanding(backend);
    }
    if (!backend_retire_sync(backend))
        return 0;
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        backend->textures[index].last_used_fence = 0U;
    return 1;
}

int minigl_rix_backend_drain(MiniGLRixBackend *backend)
{
    size_t index;
    if (backend == NULL)
        return 1;
    if (!backend->available)
        return !backend->pending[0] || backend_retire_sync(backend);
    if (backend->error) {
        backend_report_error(backend);
        return 0;
    }
    if (backend->collecting || !backend_flush(backend, 0))
        return 0;
    if (backend->platform.async_feed) {
        if (!backend_wait_async(backend, (uintptr_t)0U))
            return 0;
    } else for (index = 0U; index < backend_buffer_count(backend); ++index)
        if (!backend_wait_buffer(backend, index)) return 0;
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        backend->textures[index].last_used_fence = 0U;
    return 1;
}

int minigl_rix_backend_set_color_byte_swap(MiniGLRixBackend *backend, int enabled)
{
    /* Normally a swap changes only the address. Changing layout is needed
     * when crossing between direct BE and private LE targets and cannot
     * affect submissions that still have pixels on their way to DDR. */
    if (backend->driver.color_byte_swap == (enabled != 0))
        return 1;
    return backend->available && minigl_rix_backend_drain(backend) &&
           rix_drv_set_color_byte_swap(&backend->driver, enabled);
}

void minigl_rix_backend_abandon(MiniGLRixBackend *backend)
{
    size_t index;

    if (backend == NULL)
        return;
    for (index = 0U; index < MINIGL_RIX_COMMAND_BUFFERS; ++index) {
        backend->pending[index] = 0U;
        backend->pending_fence[index] = 0U;
        backend->submitted_command_words[index] = 0U;
        backend_release_buffer(backend, (uint8_t)index);
    }
    backend_retire_fence_if_complete(backend);
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index) {
        MiniGLRixTexture *texture = &backend->textures[index];

        if (backend->recorded_pins[index] != 0U && texture->pin_count != 0U)
            --texture->pin_count;
        if (texture->valid && texture->deleted && texture->pin_count == 0U)
            backend_release_texture(backend, texture);
    }
    memset(backend->recorded_pins, 0, sizeof(backend->recorded_pins));
    backend->collecting = 0U;
    backend->frame_active = 0U;
    backend->surface_rgb565 = 0U;
    backend_release_packet(backend);
    backend_drop_dma(backend);
}
const char *minigl_rix_backend_fallback_name(uint32_t reason)
{
    switch (reason) {
    case ZZ9K_MGL_FALLBACK_NONE: return "none";
    case ZZ9K_MGL_FALLBACK_DEPTH_BITS: return "depth bits";
    case ZZ9K_MGL_FALLBACK_FOG: return "fog";
    case ZZ9K_MGL_FALLBACK_MULTITEXTURE: return "multitexture";
    case ZZ9K_MGL_FALLBACK_POLYGON_OFFSET: return "polygon offset";
    case ZZ9K_MGL_FALLBACK_POLYGON_MODE: return "polygon mode";
    case ZZ9K_MGL_FALLBACK_BLEND_EQUATION: return "blend equation";
    case ZZ9K_MGL_FALLBACK_TEXTURE_FILTER: return "texture filter";
    case ZZ9K_MGL_FALLBACK_RESIDENCY_EXHAUSTED: return "residency exhausted";
    case ZZ9K_MGL_FALLBACK_BACKEND_DISABLED_OR_ABSENT: return "backend disabled/absent";
    case ZZ9K_MGL_FALLBACK_FORCED_CPU: return "forced CPU";
    case ZZ9K_MGL_FALLBACK_DRAW_REJECTED: return "draw rejected";
    case ZZ9K_MGL_FALLBACK_GL13_TEXTURE: return "gl13 texturing";
    case ZZ9K_MGL_FALLBACK_TEXTURE_NO_LEVEL0: return "texture without level 0";
    case ZZ9K_MGL_FALLBACK_STENCIL: return "stencil";
    case ZZ9K_MGL_FALLBACK_LOGIC_OP: return "logic op";
    case ZZ9K_MGL_FALLBACK_POLYGON_STIPPLE: return "polygon stipple";
    case ZZ9K_MGL_FALLBACK_TEXTURE_3D: return "3D texture";
    case ZZ9K_MGL_FALLBACK_DRAW_IMAGE: return "raster image";
    case ZZ9K_MGL_FALLBACK_BORDER_COLOR: return "texture border colour";
    case ZZ9K_MGL_FALLBACK_FRAMEBUFFER_TEXTURE: return "framebuffer texture precision";
    default: return "unknown";
    }
}

uint32_t minigl_rix_backend_eval_fallback(const MiniGLRixBackend *backend)
{
    uint32_t reason;

    if (backend != NULL && backend->force_cpu)
        return ZZ9K_MGL_FALLBACK_FORCED_CPU;
    if (backend == NULL || !backend->available || backend->error)
        return ZZ9K_MGL_FALLBACK_BACKEND_DISABLED_OR_ABSENT;
    /* Wire state only the CPU renders, named in this order. */
    if (backend->state.feature_flags & ZZ9K_MGL_FEATURE_TEXTURE_3D)
        return ZZ9K_MGL_FALLBACK_TEXTURE_3D;
    if (backend->state.feature_flags & ZZ9K_MGL_FEATURE_STENCIL)
        return ZZ9K_MGL_FALLBACK_STENCIL;
    if (backend->state.feature_flags & ZZ9K_MGL_FEATURE_LOGIC_OP)
        return ZZ9K_MGL_FALLBACK_LOGIC_OP;
    if (backend->state.feature_flags & ZZ9K_MGL_FEATURE_STIPPLE)
        return ZZ9K_MGL_FALLBACK_POLYGON_STIPPLE;
    if (backend->state.gl13_flags != 0U) {
        reason = backend_gl13_fallback(backend);

        if (reason != ZZ9K_MGL_FALLBACK_NONE)
            return reason;
    }
    if ((backend->state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) != 0U) {
        const MiniGLRixTexture *tex =
            (backend->state.gl13_flags & ZZ9K_MGL_GL13_CUBE) != 0U ?
            backend_texture_face((MiniGLRixBackend *)backend, backend->bound_texture, 0U) :
            backend_texture((MiniGLRixBackend *)backend, backend->bound_texture);

        if (tex != NULL) {
            reason = backend_texture_sampler_fallback(backend, tex);
            if (reason != ZZ9K_MGL_FALLBACK_NONE)
                return reason;
        }
    }
    if ((backend->state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) != 0U) {
        const MiniGLRixTexture *tex = backend_texture((MiniGLRixBackend *)backend, backend->bound_texture1);

        if (tex != NULL && framebuffer_texture_loss(&backend->state, tex, 1U))
            return ZZ9K_MGL_FALLBACK_FRAMEBUFFER_TEXTURE;
        if (tex != NULL && tex->tiled)
            return ZZ9K_MGL_FALLBACK_MULTITEXTURE;
        if (tex != NULL &&
            (!texture_sampler_supported(backend, tex) ||
             !texture_border_exact(tex, GL_MODULATE, backend->state.enabled_flags)))
            return ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    }
    if (backend->state.depth_bits != 16U && backend->state.depth_bits != 24U &&
        backend->state.depth_bits != 32U)
        return ZZ9K_MGL_FALLBACK_DEPTH_BITS;
    /* Fog draws on RasterIX with a perspective projection (where the clip w
     * stands for the eye distance) or an orthographic one (where each vertex
     * brings its distance), a mode GL has and one pass; with any other
     * projection it stays on the CPU. */
    if (!backend_fog_supported(backend))
        return ZZ9K_MGL_FALLBACK_FOG;
    if ((backend->state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) != 0U &&
        !backend_multitexture_supported(backend))
        return ZZ9K_MGL_FALLBACK_MULTITEXTURE;
    if (backend->state.polygon_mode != 0U && backend->state.polygon_mode != GL_FILL)
        return ZZ9K_MGL_FALLBACK_POLYGON_MODE;
    if (!backend_blend_equation_ok(backend, &backend->state))
        return ZZ9K_MGL_FALLBACK_BLEND_EQUATION;
    if ((backend->state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) != 0U) {
        const MiniGLRixTexture *tex =
            (backend->state.gl13_flags & ZZ9K_MGL_GL13_CUBE) != 0U ?
            backend_texture_face((MiniGLRixBackend *)backend, backend->bound_texture, 0U) :
            backend_texture((MiniGLRixBackend *)backend, backend->bound_texture);

        /* Not resident is all the backend can tell.  The rasterizer renames
         * the reason when the application never defined level 0 (see
         * rix_texture_reason in minigl_raster.c). */
        if (tex == NULL)
            return ZZ9K_MGL_FALLBACK_RESIDENCY_EXHAUSTED;
        reason = backend_texture_lod_fallback(backend, tex);
        if (reason != ZZ9K_MGL_FALLBACK_NONE)
            return reason;
    }
    return ZZ9K_MGL_FALLBACK_NONE;
}

void minigl_rix_backend_log_fallback(uint32_t reason)
{
    RIX_LOG("[RasterIX] fallback: %s\r\n", minigl_rix_backend_fallback_name(reason));
}

void minigl_rix_backend_log_reject(const MiniGLRixBackend *backend, uint16_t mode)
{
    static const char *const names[MINIGL_RIX_REJECT_STAGES] = {
        "unknown", "primitive", "unavailable", "multitexture", "state",
        "target flush", "start frame", "op flush", "record", "scissor",
        "texture unit 1", "command budget", "target changed", "prepare target",
        "fog distance"
    };
    const ZZ9KMiniGLPacketSetState *s;
    uint32_t stage;

    if (backend == NULL)
        return;
    s = &backend->state;
    stage = backend->reject_stage < MINIGL_RIX_REJECT_STAGES ?
        backend->reject_stage : 0U;
    RIX_LOG("[RasterIX] draw rejected at %s: mode=%04x en=%08lx blend=%04x/%04x "
            "eq=%04x depth=%04x/%u alpha=%04x env=%04x poly=%04x err=%u ops=%lu tri=%lu\r\n",
            names[stage], (unsigned)mode, (unsigned long)s->enabled_flags,
            (unsigned)s->blend_src, (unsigned)s->blend_dst,
            (unsigned)s->blend_equation, (unsigned)s->depth_func,
            (unsigned)s->depth_bits, (unsigned)s->alpha_func,
            (unsigned)s->tex_env_mode[0], (unsigned)s->polygon_mode,
            (unsigned)backend->error, (unsigned long)backend->op_count,
            (unsigned long)backend->triangle_count);
}

void minigl_rix_backend_log_context_backend(const MiniGLRixBackend *backend)
{
    if (minigl_rix_backend_available(backend)) {
        RIX_LOG("[RasterIX] context bind: backend=RasterIX\r\n");
    } else if (backend != NULL && backend->force_cpu) {
        RIX_LOG("[RasterIX] context bind: backend=CPU (forced)\r\n");
    } else {
        RIX_LOG("[RasterIX] context bind: backend=CPU\r\n");
    }
}
#ifdef MINIGL_HOST_TEST
/* What a draw of every texture would do first. */
void minigl_rix_backend_test_refresh(MiniGLRixBackend *backend)
{
    size_t index;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index) {
        MiniGLRixTexture *texture = &backend->textures[index];

        if (texture->valid && texture->valid != MINIGL_RIX_TEXTURE_TILE && !texture->deleted)
            (void)backend_refresh_dirty(backend, &texture);
    }
}

void minigl_rix_backend_test_retire_fences(MiniGLRixBackend *backend)
{
    uint8_t index;
    if (backend == NULL)
        return;
    for (index = 0U; index < backend_buffer_count(backend); ++index) {
        volatile uint16_t *pixel = backend_fence_pixel(backend, index);
        *pixel = backend_fence_memory(backend, (uint16_t)backend->pending_fence[index]);
    }
}
uint8_t minigl_rix_backend_test_command_buffer_count(const MiniGLRixBackend *backend)
{
    return backend == NULL ? 0U : backend->command_buffer_count;
}
size_t minigl_rix_backend_test_command_words(const MiniGLRixBackend *backend)
{
    return backend == NULL ? 0U : backend->command_words_estimate;
}
#endif
