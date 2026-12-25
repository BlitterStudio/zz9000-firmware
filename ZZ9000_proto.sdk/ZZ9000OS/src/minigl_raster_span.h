/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The batched triangle renderer of minigl_raster.c, which includes this file
 * once.
 *
 * It draws what RasterIX cannot: the coverage and depth of each pixel are
 * computed as the scalar loops compute them, bit for bit, and the pixels that
 * pass are collected across the rows of the triangle.  A full batch then goes
 * through the texture units, the environments, fog and the store one stage
 * at a time.  Colours are 16-bit fractions (1.0 = 32767) between the stages.
 * On the Cortex-A9 a vector operation or load takes two cycles and a vector
 * store about five, so a stage keeps what it can in registers.
 *
 * span_ready() decides once per draw.  Stencil, logic op and 3D textures stay
 * on the scalar loops. */

#define SPAN_BATCH 64U               /* a multiple of four */
#define SPAN_MAX_TAPS 16U
#define SPAN_LEVELS ZZ9K_MINIGL_MAX_MIP_LEVELS
#define SPAN_ALIGN __attribute__((aligned(16)))

enum { SPAN_UNKNOWN, SPAN_NO, SPAN_YES };
enum { SPAN_MIP_NONE, SPAN_MIP_NEAREST, SPAN_MIP_LINEAR };

typedef struct SpanLevel {
    float size256[2];                /* width and height times 256 */
    const uint32_t *texels;
    int32_t width, height;
    int32_t below[2], above[2];      /* the texel for -1 and for the size */
} SpanLevel;

typedef struct SpanUnit {
    uint8_t active;                  /* its environment is applied */
    uint8_t sampled;                 /* its texel is read by some environment */
    uint8_t cube;
    uint8_t border;                  /* an axis has a border wrap */
    uint8_t direct;                  /* span_filter_taps() can sample it */
    uint8_t lod;                     /* the footprint chooses the level */
    uint8_t differences;             /* footprint from the next pixel, not the slope */
    uint8_t mag_linear, min_linear, mip;
    uint8_t klass;
    uint8_t taps;                    /* the most anisotropic samples */
    uint16_t wrap[2];
    float size[2];                   /* of the base level */
    float inverse_size[2];
    int32_t log2_size[2];            /* of a direct unit */
    uint32_t border_color;           /* as a stored texel */
    float bias, min_lod, max_lod, threshold, deepest;
    SpanLevel level[6][SPAN_LEVELS];
} SpanUnit;

static struct {
    int mode;
    unsigned units;                  /* highest active unit + 1 */
    int classic;
    int early_alpha;                 /* unit 1 decides the alpha test */
    unsigned min_alpha;
    SpanUnit unit[MAX_TMU];
} g_span;

/* The attributes of the triangle being drawn, each already over w. */
typedef struct SpanTriangle {
    const Vertex *v[3];
    int constant_color;
    float coord[MAX_TMU][3][4];
    float slope[MAX_TMU][2][4];
    float color[3][4] SPAN_ALIGN;
    float spec[3][4] SPAN_ALIGN;
    float area;
    int ready;                       /* the fields above but v[] and area are set */
    uint8_t path[MAX_TMU];           /* SPAN_PATH_* of each sampled unit */
    float lambda[MAX_TMU][3];        /* of SPAN_PATH_SMOOTH, at the vertices */
} SpanTriangle;

/* How a unit's coordinates and levels are found: SEPARATE by the general
 * stages, else by span_footprint(), which computes the level of detail of
 * each pixel (EXACT) or interpolates the vertices' (SMOOTH). */
enum { SPAN_PATH_UNKNOWN, SPAN_PATH_SEPARATE, SPAN_PATH_EXACT, SPAN_PATH_SMOOTH };

/* The batch: SPAN_BATCH pixels, structure of arrays. */
static struct {
    float weight[3][SPAN_BATCH];
    float inverse[SPAN_BATCH];       /* 1 / (1/w) */
    uint32_t index[SPAN_BATCH];
    uint32_t depth[SPAN_BATCH];
    int16_t texel[MAX_TMU][SPAN_BATCH * 4U];
    int16_t primary[SPAN_BATCH * 4U];
    int16_t color[SPAN_BATCH * 4U];
    float q[SPAN_BATCH];
    float coord[3][SPAN_BATCH];
    float ux[SPAN_BATCH], vx[SPAN_BATCH], uy[SPAN_BATCH], vy[SPAN_BATCH];
    float rho2[SPAN_BATCH];
    int32_t count_taps[SPAN_BATCH];
    float uv[SPAN_BATCH][2];
    int32_t select[SPAN_BATCH];      /* level * 256 + weight, or -1 to magnify */
    /* What span_filter_taps() samples, and its samples. */
    float tap[2][SPAN_BATCH];
    int32_t tap_select[SPAN_BATCH];
    uint8_t tap_face[SPAN_BATCH], tap_owner[SPAN_BATCH];
    px sample[SPAN_BATCH];
    pxsum sum[SPAN_BATCH];
    int32_t base[2][SPAN_BATCH];     /* 1/4096 texel of the base level, wrapped or not */
    int32_t outside[2][SPAN_BATCH];  /* on a border axis: bit 0 the first, 1 the second */
    int32_t column[2][SPAN_BATCH], line[2][SPAN_BATCH], part[2][SPAN_BATCH];
    int32_t at[2][SPAN_BATCH][2];
    uint8_t face[SPAN_BATCH];
    uint8_t taps[SPAN_BATCH];
    uint8_t linear[SPAN_BATCH];
    uint32_t out[SPAN_BATCH], target[SPAN_BATCH];
    uint8_t kept[SPAN_BATCH];
    unsigned count;
} g_batch SPAN_ALIGN;

/* 1 / n for n samples. */
static const float span_tap_step[SPAN_MAX_TAPS + 1U] = {
    1.0f, 1.0f, 1.0f / 2, 1.0f / 3, 1.0f / 4, 1.0f / 5, 1.0f / 6, 1.0f / 7, 1.0f / 8,
    1.0f / 9, 1.0f / 10, 1.0f / 11, 1.0f / 12, 1.0f / 13, 1.0f / 14, 1.0f / 15, 1.0f / 16
};

/* 65536 / n, without the division the Cortex-A9 has no instruction for. */
static const uint32_t span_tap_scale[SPAN_MAX_TAPS + 1U] = {
    65536U, 65536U, 32768U, 21845U, 16384U, 13107U, 10922U, 9362U, 8192U,
    7281U, 6553U, 5957U, 5461U, 5041U, 4681U, 4369U, 4096U
};

static int span_wrap_known(uint16_t wrap)
{
    return wrap == GL_REPEAT || wrap == GL_MIRRORED_REPEAT || wrap == GL_CLAMP ||
           wrap == GL_CLAMP_TO_EDGE || wrap == GL_CLAMP_TO_BORDER;
}

static void span_levels(SpanUnit *su, unsigned face, const Texture *tex, unsigned first,
                        unsigned last)
{
    unsigned i, axis;

    for (i = first; i <= last; ++i) {
        const TextureLevel *image = &tex->levels[i];
        SpanLevel *level = &su->level[face][i - first];
        const int32_t size[2] = { image->width, image->height };

        level->texels = (const uint32_t *)(g_buffers.texture_pool + image->offset);
        level->width = size[0];
        level->height = size[1];
        for (axis = 0U; axis < 2U; ++axis) {
            const int repeat = su->wrap[axis] == GL_REPEAT;

            level->size256[axis] = 256.0f * (float)size[axis];
            level->below[axis] = repeat ? size[axis] - 1 : 0;
            level->above[axis] = repeat ? 0 : size[axis] - 1;
        }
    }
}

static void span_filter(SpanUnit *su, uint16_t min_filter, uint16_t mag_filter)
{
    su->mag_linear = mag_filter == GL_LINEAR;
    su->min_linear = base_min_filter(min_filter) == GL_LINEAR;
    su->mip = !mip_filter(min_filter) ? SPAN_MIP_NONE :
              (min_filter == GL_NEAREST_MIPMAP_NEAREST ||
               min_filter == GL_LINEAR_MIPMAP_NEAREST) ? SPAN_MIP_NEAREST : SPAN_MIP_LINEAR;
    su->threshold = su->mag_linear && !su->min_linear && su->mip != SPAN_MIP_NONE ? 0.5f : 0.0f;
}

static void span_level_range(SpanUnit *su, const Texture *tex, unsigned first, unsigned last)
{
    const TextureLevel *base = &tex->levels[first];

    su->size[0] = (float)base->width;
    su->size[1] = (float)base->height;
    su->inverse_size[0] = 1.0f / su->size[0];
    su->inverse_size[1] = 1.0f / su->size[1];
    su->deepest = (float)(last - first);
    su->klass = base->klass;
    su->border = su->wrap[0] == GL_CLAMP_TO_BORDER || su->wrap[1] == GL_CLAMP_TO_BORDER;
    if (su->border)
        su->border_color = mw_texmgr_apply_class(tex->border_color, base->klass);
    su->direct = su->mag_linear && su->min_linear &&
                 (base->width & (base->width - 1U)) == 0U &&
                 (base->height & (base->height - 1U)) == 0U;
    if (su->direct) {
        su->log2_size[0] = __builtin_ctz(base->width);
        su->log2_size[1] = __builtin_ctz(base->height);
    }
}

/* One of the two classic units, as sample() and texture_env() treat it. */
static int span_classic_unit(unsigned u)
{
    SpanUnit *su = &g_span.unit[u];
    const Texture *tex = g_bound_texture_info[u];
    const uint16_t mode = g_state.tex_env_mode[u];
    unsigned last = 0U;

    if (!(g_state.enabled_flags &
          (u ? ZZ9K_MGL_STATE_TEXTURE_2D_1 : ZZ9K_MGL_STATE_TEXTURE_2D_0)) ||
        tex == NULL || !tex->levels[0].size)
        return 1;
    if (tex->cube || tex->volume ||
        !span_wrap_known(tex->wrap_s) || !span_wrap_known(tex->wrap_t) ||
        (mode != GL_MODULATE && mode != GL_REPLACE && mode != GL_DECAL &&
         mode != GL_TEXTURE_ENV_BLEND && mode != GL_ADD))
        return 0;
    su->active = su->sampled = 1U;
    su->taps = 1U;
    su->wrap[0] = tex->wrap_s;
    su->wrap[1] = tex->wrap_t;
    span_filter(su, tex->min_filter, tex->mag_filter);
    if (tex->complete && (mip_filter(tex->min_filter) || tex->min_filter != tex->mag_filter)) {
        su->lod = 1U;
        last = tex->last_level;
        su->min_lod = -1000.0f;
        su->max_lod = 1000.0f;
    } else if (mip_filter(tex->min_filter)) {
        su->mag_linear = su->min_linear;
    }
    span_level_range(su, tex, 0U, last);
    span_levels(su, 0U, tex, 0U, last);
    g_span.units = u + 1U;
    return 1;
}

/* A unit of the extended path, as ext_filter() treats it. */
static int span_ext_unit(unsigned u)
{
    SpanUnit *su = &g_span.unit[u];
    const ExtUnit *eu = &g_ext.unit[u];
    const mw_stage_state *stage = &g_mw_state->stages[u];
    unsigned face, last;

    if (!eu->active)
        return 1;
    if (eu->volume ||
        (!eu->cube && (!span_wrap_known(eu->wrap_s) || !span_wrap_known(eu->wrap_t))) ||
        (stage->environment == MW_EXT_COMBINE &&
         ((stage->rgb_scale != 1.0f && stage->rgb_scale != 2.0f && stage->rgb_scale != 4.0f) ||
          (stage->alpha_scale != 1.0f && stage->alpha_scale != 2.0f &&
           stage->alpha_scale != 4.0f))))
        return 0;
    su->active = eu->blend_ok;
    su->cube = eu->cube;
    su->differences = 1U;
    su->wrap[0] = eu->cube ? GL_CLAMP_TO_EDGE : eu->wrap_s;
    su->wrap[1] = eu->cube ? GL_CLAMP_TO_EDGE : eu->wrap_t;
    su->taps = eu->max_aniso > 1.0f ? (uint8_t)eu->max_aniso : 1U;
    if (su->taps > SPAN_MAX_TAPS)
        return 0;
    span_filter(su, eu->min_filter, eu->mag_filter);
    su->lod = eu->lod_needed;
    su->bias = eu->lod_bias;
    su->min_lod = eu->min_lod <= eu->max_lod ? eu->min_lod : -1000.0f;
    su->max_lod = eu->min_lod <= eu->max_lod ? eu->max_lod : 1000.0f;
    last = su->mip != SPAN_MIP_NONE ? eu->last : eu->first;
    span_level_range(su, eu->face[0], eu->first, last);
    for (face = 0U; face < (eu->cube ? 6U : 1U); ++face)
        span_levels(su, face, eu->face[face], eu->first, last);
    g_span.units = u + 1U;
    return 1;
}

/* Marks the units whose texels the environments read, crossbar included. */
static void span_ext_sampled(void)
{
    unsigned u, i;

    for (u = 0U; u < g_span.units; ++u) {
        const mw_stage_state *stage = &g_mw_state->stages[u];
        const ExtUnit *eu = &g_ext.unit[u];

        if (!g_span.unit[u].active)
            continue;
        g_span.unit[u].sampled = 1U;
        for (i = 0U; i < eu->args_rgb; ++i)
            if (stage->src_rgb[i] >= MW_GL_TEXTURE0 && stage->src_rgb[i] < MW_GL_TEXTURE0 + MAX_TMU)
                g_span.unit[stage->src_rgb[i] - MW_GL_TEXTURE0].sampled = 1U;
        for (i = 0U; i < eu->args_alpha; ++i)
            if (stage->src_alpha[i] >= MW_GL_TEXTURE0 &&
                stage->src_alpha[i] < MW_GL_TEXTURE0 + MAX_TMU)
                g_span.unit[stage->src_alpha[i] - MW_GL_TEXTURE0].sampled = 1U;
    }
}

static __attribute__((noinline)) int span_prepare(void)
{
    unsigned u;

    g_span.mode = SPAN_NO;
    g_span.units = 0U;
    g_span.early_alpha = 0;
    g_span.classic = !g_ext.active;
#if defined(MINIGL_HOST_TEST)
    if (g_span_test_off)
        return 0;
#endif
    if (g_state.feature_flags & (ZZ9K_MGL_FEATURE_STENCIL | ZZ9K_MGL_FEATURE_LOGIC_OP))
        return 0;
    for (u = 0U; u < MAX_TMU; ++u)
        memset(&g_span.unit[u], 0, offsetof(SpanUnit, level));
    if (g_span.classic) {
        for (u = 0U; u < LEGACY_TMU; ++u)
            if (!span_classic_unit(u))
                return 0;
        /* MODULATE cannot raise alpha above unit 1's texel alpha. */
        g_span.early_alpha = (g_state.enabled_flags & ZZ9K_MGL_STATE_ALPHA_TEST) &&
            (g_state.alpha_func == GL_GREATER || g_state.alpha_func == GL_GEQUAL) &&
            g_span.unit[1].active && g_state.tex_env_mode[1] == GL_MODULATE;
        g_span.min_alpha = (g_state.alpha_ref > 255U ? g_state.alpha_ref >> 8 : g_state.alpha_ref) +
                           (g_state.alpha_func == GL_GREATER);
    } else {
        for (u = 0U; u < g_ext.units; ++u)
            if (!span_ext_unit(u))
                return 0;
        span_ext_sampled();
    }
    g_span.mode = SPAN_YES;
    return 1;
}

static inline int span_ready(void)
{
    return g_span.mode == SPAN_UNKNOWN ? span_prepare() : g_span.mode == SPAN_YES;
}

/* Three vertex values weighted over pixels i .. i + 3. */
static inline vf span_plane(vf a, vf b, vf c, unsigned i)
{
    return vf_mla(vf_mla(vf_mul(vf_load(&g_batch.weight[0][i]), a),
                         vf_load(&g_batch.weight[1][i]), b),
                  vf_load(&g_batch.weight[2][i]), c);
}

static void span_store_plane(float *out, float a, float b, float c)
{
    const vf va = vf_dup(a), vb = vf_dup(b), vc = vf_dup(c);
    unsigned i;

    for (i = 0U; i < g_batch.count; i += 4U)
        vf_store(&out[i], span_plane(va, vb, vc, i));
}

/* Drops the pixels whose keep[] is zero.  Units in `units` are sampled. */
static __attribute__((noinline)) void span_compact(const uint8_t *keep, unsigned units)
{
    unsigned i, u, n = 0U;

    for (i = 0U; i < g_batch.count; ++i) {
        if (!keep[i])
            continue;
        if (n != i) {
            g_batch.weight[0][n] = g_batch.weight[0][i];
            g_batch.weight[1][n] = g_batch.weight[1][i];
            g_batch.weight[2][n] = g_batch.weight[2][i];
            g_batch.index[n] = g_batch.index[i];
            g_batch.depth[n] = g_batch.depth[i];
            for (u = 0U; units >> u; ++u)
                if (units & (1U << u))
                    memcpy(&g_batch.texel[u][4U * n], &g_batch.texel[u][4U * i],
                           4U * sizeof(int16_t));
        }
        ++n;
    }
    g_batch.count = n;
}

static int span_q_keeps_sign(const SpanTriangle *tri, unsigned u)
{
    const float a = tri->coord[u][0][3], b = tri->coord[u][1][3], c = tri->coord[u][2][3];

    return (a > 0.0f && b > 0.0f && c > 0.0f) || (a < 0.0f && b < 0.0f && c < 0.0f);
}

/* The 1/q of unit u.  A pixel whose q is zero has no texture coordinate and
 * is not drawn.  A nearest texel on a boundary wants the exact quotient. */
static void span_reciprocal_q(const SpanTriangle *tri, unsigned u, unsigned units)
{
    const vf a = vf_dup(tri->coord[u][0][3]), b = vf_dup(tri->coord[u][1][3]);
    const vf c = vf_dup(tri->coord[u][2][3]);
    uint8_t keep[SPAN_BATCH];
    const int exact = !g_span.unit[u].direct || !span_q_keeps_sign(tri, u);
    unsigned i, dropped;

    do {
        dropped = 0U;
        for (i = 0U; i < g_batch.count; i += 4U) {
            const vf q = span_plane(a, b, c, i);

            vf_store(&g_batch.q[i], exact ? q : vf_recip(q));
        }
        if (!exact)
            return;
        for (i = 0U; i < g_batch.count; ++i) {
            const float q = g_batch.q[i];

            keep[i] = q != 0.0f;
            if (keep[i])
                g_batch.q[i] = 1.0f / q;
            else
                dropped = 1U;
        }
        if (dropped)
            span_compact(keep, units);
    } while (dropped);
}

/* Coordinates and footprint (in texels of the base level) of a 2D unit. */
static void span_coordinates(const SpanTriangle *tri, unsigned u)
{
    const SpanUnit *su = &g_span.unit[u];
    const float (*p)[4] = tri->coord[u];
    const float (*d)[4] = tri->slope[u];
    const vf one = vf_dup(1.0f);
    unsigned i, k;

    for (k = 0U; k < 2U; ++k) {
        const vf a = vf_dup(p[0][k]), b = vf_dup(p[1][k]), c = vf_dup(p[2][k]);
        const vf dx = vf_dup(d[0][k] * su->size[k]), dy = vf_dup(d[1][k] * su->size[k]);
        const vf dqx = vf_dup(d[0][3]), dqy = vf_dup(d[1][3]), size = vf_dup(su->size[k]);
        float *out_x = k ? g_batch.vx : g_batch.ux, *out_y = k ? g_batch.vy : g_batch.uy;

        /* See span_footprint2() for the footprint. */
        for (i = 0U; i < g_batch.count; i += 4U) {
            const vf r = vf_load(&g_batch.q[i]), at = vf_mul(span_plane(a, b, c, i), r);

            vf_store(&g_batch.coord[k][i], at);
            if (su->lod) {
                const vf texel = vf_mul(at, size);
                const vf rx = su->differences ? vf_mul(r, vf_recip(vf_mla(one, dqx, r))) : r;
                const vf ry = su->differences ? vf_mul(r, vf_recip(vf_mla(one, dqy, r))) : r;

                vf_store(&out_x[i], vf_mul(vf_sub(dx, vf_mul(texel, dqx)), rx));
                vf_store(&out_y[i], vf_mul(vf_sub(dy, vf_mul(texel, dqy)), ry));
            }
        }
    }
}

/* The same for a cube map, whose face each direction selects. */
static void span_cube_coordinates(const SpanTriangle *tri, unsigned u)
{
    const SpanUnit *su = &g_span.unit[u];
    unsigned i, k;

    for (k = 0U; k < 3U; ++k) {
        span_store_plane(g_batch.coord[k], tri->coord[u][0][k], tri->coord[u][1][k],
                         tri->coord[u][2][k]);
    }
    for (i = 0U; i < g_batch.count; ++i) {
        const float dir[3] = { g_batch.coord[0][i], g_batch.coord[1][i], g_batch.coord[2][i] };
        const int face = ext_cube_face(dir);
        float s = 0.5f, t = 0.5f, sx, tx, sy, ty;
        float next[2][3];

        (void)ext_cube_project(face, dir, &s, &t);
        g_batch.face[i] = (uint8_t)face;
        g_batch.coord[0][i] = s;
        g_batch.coord[1][i] = t;
        if (!su->lod)
            continue;
        for (k = 0U; k < 3U; ++k) {
            next[0][k] = dir[k] + tri->slope[u][0][k];
            next[1][k] = dir[k] + tri->slope[u][1][k];
        }
        if (ext_cube_project(face, next[0], &sx, &tx) &&
            ext_cube_project(face, next[1], &sy, &ty)) {
            g_batch.ux[i] = (sx - s) * su->size[0];
            g_batch.vx[i] = (tx - t) * su->size[1];
            g_batch.uy[i] = (sy - s) * su->size[0];
            g_batch.vy[i] = (ty - t) * su->size[1];
        } else {                     /* a footprint of one texel */
            g_batch.ux[i] = g_batch.vy[i] = 1.0f;
            g_batch.vx[i] = g_batch.uy[i] = 0.0f;
        }
    }
}

/* The level of detail of four squared footprints. */
static inline vf span_lambda(const SpanUnit *su, vf rho2)
{
    return vf_mla(vf_dup(su->bias), vf_log2(rho2), vf_dup(0.5f));
}

/* select[] of four levels of detail, the bias included. */
static inline vi span_select(const SpanUnit *su, vf lambda)
{
    vi level = vi_dup(0);

    lambda = vf_max(vf_min(lambda, vf_dup(su->max_lod)), vf_dup(su->min_lod));
    if (su->mip != SPAN_MIP_NONE) {
        level = vf_trunc(vf_mla(vf_dup(0.5f), vf_max(vf_min(lambda, vf_dup(su->deepest)),
                                                     vf_dup(0.0f)), vf_dup(256.0f)));
        if (su->mip == SPAN_MIP_NEAREST)
            level = vi_shl(vi_sar(vi_add(level, vi_dup(128)), 8), 8);
    }
    /* The scalar test is on rho2, exactly; the estimate of a footprint of
     * one texel may fall to either side. */
    return vi_or(level, vf_gt(vf_dup(su->threshold + 1.0e-5f), lambda));
}

/* select[] of rho2[]. */
static void span_rho_select(const SpanUnit *su, int32_t *out, unsigned n)
{
    unsigned i;

    for (i = 0U; i < n; i += 4U)
        vi_store(&out[i], span_select(su, span_lambda(su, vf_load(&g_batch.rho2[i]))));
}

/* Rounds down, so that a negative repeated coordinate wraps evenly. */
static inline vi span_floor_int(vf a)
{
    const vi whole = vf_trunc(a);

    return vi_add(whole, vf_gt(vi_float(whole), a));
}

static void span_clamp_base(int32_t *base, unsigned n, int32_t size)
{
    unsigned i;

    for (i = 0U; i < n; i += 4U)
        vi_store(&base[i], vi_max(vi_min(vi_load(&base[i]), vi_dup(size)), vi_dup(0)));
}

static unsigned span_select_levels(const SpanUnit *su);

/* The squared footprint, in base texels, at s = a / q with a in base texels:
 * d(a/q) is (da - s dq) / q as a slope and over the next pixel's q as a
 * difference, where 1 / (q + dq) = r / (1 + dq r) for r = 1 / q. */
static inline vf span_footprint2(const SpanUnit *su, const SpanTriangle *tri, unsigned u, vf s,
                                 vf t, vf r)
{
    const float (*d)[4] = tri->slope[u];
    const vf width = vf_dup(su->size[0]), height = vf_dup(su->size[1]), one = vf_dup(1.0f);
    const vf dqx = vf_dup(d[0][3]), dqy = vf_dup(d[1][3]);
    vf rx = vf_mul(r, r), ry = rx, ux, vx, uy, vy;

    if (su->differences) {
        const vf next_x = vf_mul(r, vf_recip(vf_mla(one, dqx, r)));
        const vf next_y = vf_mul(r, vf_recip(vf_mla(one, dqy, r)));

        rx = vf_mul(next_x, next_x);
        ry = vf_mul(next_y, next_y);
    }
    ux = vf_sub(vf_mul(vf_dup(d[0][0]), width), vf_mul(s, dqx));
    vx = vf_sub(vf_mul(vf_dup(d[0][1]), height), vf_mul(t, dqx));
    uy = vf_sub(vf_mul(vf_dup(d[1][0]), width), vf_mul(s, dqy));
    vy = vf_sub(vf_mul(vf_dup(d[1][1]), height), vf_mul(t, dqy));
    return vf_max(vf_mul(vf_mla(vf_mul(ux, ux), vx, vx), rx),
                  vf_mul(vf_mla(vf_mul(uy, uy), vy, vy), ry));
}

/* Chooses the path of a sampled unit over this triangle. */
static __attribute__((noinline)) void span_choose_path(SpanTriangle *tri, unsigned u)
{
    const SpanUnit *su = &g_span.unit[u];
    const float (*p)[4] = tri->coord[u];
    float s[4] SPAN_ALIGN, t[4] SPAN_ALIGN, q[4] SPAN_ALIGN, lambda[4] SPAN_ALIGN;
    float least = fabsf(p[0][3]), most, spread, mean;
    unsigned i, k;

    tri->path[u] = SPAN_PATH_SEPARATE;
    if (!su->direct || su->cube || su->taps > 1U || !span_q_keeps_sign(tri, u))
        return;
    least = min_f(least, min_f(fabsf(p[1][3]), fabsf(p[2][3])));
    for (k = 0U; k < 2U; ++k) {
        if (su->wrap[k] == GL_MIRRORED_REPEAT || su->wrap[k] == GL_CLAMP_TO_BORDER)
            return;
        /* The coordinate is wrapped or clamped as an integer, so it has to
         * fit one. */
        most = max_f(fabsf(p[0][k]), max_f(fabsf(p[1][k]), fabsf(p[2][k])));
        if (!(most * su->size[k] * 4096.0f < least * 1073741824.0f))
            return;
    }
    tri->path[u] = SPAN_PATH_EXACT;
    if (!su->lod)
        return;
    for (i = 0U; i < 4U; ++i) {      /* the vertices and the centroid */
        const float third = 1.0f / 3.0f;

        s[i] = (i < 3U ? p[i][0] : (p[0][0] + p[1][0] + p[2][0]) * third) * su->size[0];
        t[i] = (i < 3U ? p[i][1] : (p[0][1] + p[1][1] + p[2][1]) * third) * su->size[1];
        q[i] = i < 3U ? p[i][3] : (p[0][3] + p[1][3] + p[2][3]) * third;
    }
    {
        const vf r = vf_recip(vf_load(q));

        vf_store(lambda, span_lambda(su, span_footprint2(su, tri, u, vf_mul(vf_load(s), r),
                                                         vf_mul(vf_load(t), r), r)));
    }
    mean = (lambda[0] + lambda[1] + lambda[2]) * (1.0f / 3.0f);
    spread = max_f(lambda[0], max_f(lambda[1], lambda[2])) -
             min_f(lambda[0], min_f(lambda[1], lambda[2]));
    if (spread < 1.0f && fabsf(lambda[3] - mean) < 1.0f / 32.0f) {
        tri->path[u] = SPAN_PATH_SMOOTH;
        memcpy(tri->lambda[u], lambda, 3U * sizeof(float));
    }
}

/* base[] and select[] of a unit on the EXACT or SMOOTH path. */
static void span_footprint(const SpanTriangle *tri, unsigned u)
{
    const SpanUnit *su = &g_span.unit[u];
    const float (*p)[4] = tri->coord[u];
    const float w = 4096.0f * su->size[0], h = 4096.0f * su->size[1];
    const vf sa = vf_dup(p[0][0] * w), sb = vf_dup(p[1][0] * w), sc = vf_dup(p[2][0] * w);
    const vf ta = vf_dup(p[0][1] * h), tb = vf_dup(p[1][1] * h), tc = vf_dup(p[2][1] * h);
    const vf qa = vf_dup(p[0][3]), qb = vf_dup(p[1][3]), qc = vf_dup(p[2][3]);
    const vf texels = vf_dup(1.0f / 4096.0f);
    const int exact = su->lod && tri->path[u] == SPAN_PATH_EXACT;
    const unsigned n = g_batch.count;
    unsigned i;

    for (i = 0U; i < n; i += 4U) {
        const vf r = vf_recip(span_plane(qa, qb, qc, i));
        const vf s = vf_mul(span_plane(sa, sb, sc, i), r);
        const vf t = vf_mul(span_plane(ta, tb, tc, i), r);

        vi_store(&g_batch.base[0][i], span_floor_int(s));
        vi_store(&g_batch.base[1][i], span_floor_int(t));
        if (exact)
            vi_store(&g_batch.tap_select[i],
                     span_select(su, span_lambda(su, span_footprint2(su, tri, u, vf_mul(s, texels),
                                                                     vf_mul(t, texels), r))));
    }
    if (su->lod && !exact) {
        const vf la = vf_dup(tri->lambda[u][0]), lb = vf_dup(tri->lambda[u][1]);
        const vf lc = vf_dup(tri->lambda[u][2]);

        for (i = 0U; i < n; i += 4U)
            vi_store(&g_batch.tap_select[i], span_select(su, span_plane(la, lb, lc, i)));
    } else if (!su->lod) {
        (void)span_select_levels(su);
        memcpy(g_batch.tap_select, g_batch.select, n * sizeof(int32_t));
    }
    for (i = 0U; i < 2U; ++i)
        if (su->wrap[i] != GL_REPEAT)
            span_clamp_base(g_batch.base[i], n, 4096 << su->log2_size[i]);
}

/* Chooses the level, its weight and the number of samples of each pixel. */
static unsigned span_select_levels(const SpanUnit *su)
{
    const unsigned n = g_batch.count;
    unsigned i, most = 1U;

    if (!su->lod) {
        float lambda = su->bias;

        lambda = lambda < su->min_lod ? su->min_lod : lambda > su->max_lod ? su->max_lod : lambda;
        for (i = 0U; i < n; ++i) {
            g_batch.select[i] = lambda <= su->threshold ? -1 : 0;
            g_batch.taps[i] = 1U;
        }
        return 1U;
    }
    if (su->taps > 1U) {
        const vf one = vf_dup(1.0f), limit = vf_dup((float)su->taps);
        /* See ext_filter() for the 1/4096; the sum rounds a count up. */
        const vf shrink = vf_dup(1.0f - 1.0f / 4096.0f), up = vf_dup(1.0f - 1.0f / 65536.0f);

        for (i = 0U; i < n; i += 4U) {
            const vf ux = vf_load(&g_batch.ux[i]), vx = vf_load(&g_batch.vx[i]);
            const vf uy = vf_load(&g_batch.uy[i]), vy = vf_load(&g_batch.vy[i]);
            const vf rx2 = vf_mla(vf_mul(ux, ux), vx, vx), ry2 = vf_mla(vf_mul(uy, uy), vy, vy);
            const vf longest = vf_max(rx2, ry2), shortest = vf_min(rx2, ry2);
            const vi along_x = vf_gt(rx2, ry2);
            /* The footprint's length over its width, 1 for one below a texel. */
            const vf ratio2 = vf_select(vf_gt(longest, one),
                                        vf_mul(longest, vf_recip(vf_max(shortest,
                                                                        vf_dup(1.0e-12f)))), one);
            const vf ratio = vf_mul(ratio2, vf_recip_sqrt(vf_min(vf_max(ratio2, one),
                                                                 vf_dup(1.0e6f))));
            const vi taps = vf_trunc(vf_max(vf_min(vf_mla(up, ratio, shrink), limit), one));
            const vf share = vf_recip(vi_float(taps));

            vi_store(&g_batch.count_taps[i], taps);
            vf_store(&g_batch.rho2[i], vf_mul(longest, vf_mul(share, share)));
            vf_store(&g_batch.ux[i], vf_select(along_x, ux, uy));
            vf_store(&g_batch.vx[i], vf_select(along_x, vx, vy));
        }
        for (i = 0U; i < n; ++i) {
            g_batch.taps[i] = (uint8_t)g_batch.count_taps[i];
            if (g_batch.taps[i] > most)
                most = g_batch.taps[i];
        }
    } else {
        for (i = 0U; i < n; i += 4U) {
            const vf ux = vf_load(&g_batch.ux[i]), vx = vf_load(&g_batch.vx[i]);
            const vf uy = vf_load(&g_batch.uy[i]), vy = vf_load(&g_batch.vy[i]);

            vf_store(&g_batch.rho2[i], vf_max(vf_mla(vf_mul(ux, ux), vx, vx),
                                              vf_mla(vf_mul(uy, uy), vy, vy)));
        }
        memset(g_batch.taps, 1, n);
    }
    span_rho_select(su, g_batch.select, n);
    return most;
}

static inline vf span_wrap(vf a, uint16_t wrap)
{
    if (wrap == GL_REPEAT || wrap == GL_MIRRORED_REPEAT) {
        vf whole, part;

        /* A float has no fraction at 2^23 and above. */
        a = vf_and(vf_gt(vf_dup(8388608.0f), vf_abs(a)), a);
        whole = vf_floor(a);
        part = vf_sub(a, whole);
        if (wrap == GL_MIRRORED_REPEAT) {
            const vi odd = vi_sar(vi_shl(vf_trunc(whole), 31), 31);

            part = vf_select(odd, vf_sub(vf_dup(1.0f), part), part);
        }
        return part;
    }
    if (wrap == GL_CLAMP_TO_BORDER)
        return vf_max(vf_min(a, vf_dup(2.0f)), vf_dup(-1.0f));
    return vf_max(vf_min(a, vf_dup(1.0f)), vf_dup(0.0f));
}

/* Texel positions of `n` wrapped coordinates, in 1/256. */
static inline void span_position(int32_t *out, const SpanLevel *level, const float *uv,
                                 int linear)
{
#if defined(__ARM_NEON)
    float32x2_t p = vmul_f32(vld1_f32(uv), vld1_f32(level->size256));
    int32x2_t at;

    /* Rounded down: just below zero is outside a border texture. */
    if (linear)
        p = vadd_f32(p, vdup_n_f32(0.5f));
    at = vcvt_s32_f32(p);
    at = vadd_s32(at, vshr_n_s32(vreinterpret_s32_f32(vsub_f32(p, vcvt_f32_s32(at))), 31));
    vst1_s32(out, linear ? vsub_s32(at, vdup_n_s32(128)) : at);
#else
    unsigned k;

    for (k = 0U; k < 2U; ++k)
        out[k] = vec_int(floorf(uv[k] * level->size256[k] + (linear ? 0.5f : 0.0f))) -
                 (linear ? 128 : 0);
#endif
}

/* A sample whose texels beyond the image on a border axis are the border
 * colour. */
static __attribute__((noinline)) px span_fetch_border(const SpanUnit *su, const SpanLevel *level,
                                                      const int32_t *at, int linear)
{
    uint32_t texel[4];
    unsigned k;

    for (k = 0U; k < (linear ? 4U : 1U); ++k) {
        int border = 0;
        const int x = ext_texel_index((at[0] >> 8) + (int)(k & 1U), level->width, su->wrap[0],
                                      &border);
        const int y = ext_texel_index((at[1] >> 8) + (int)(k >> 1), level->height, su->wrap[1],
                                      &border);

        texel[k] = border ? su->border_color : level->texels[y * level->width + x];
    }
    return linear ? px_bilinear(texel, texel + 2, 0, 1, (uint32_t)at[0] & 255U,
                                (uint32_t)at[1] & 255U) : px_texel(texel);
}

static inline px span_fetch(const SpanUnit *su, const SpanLevel *level, const int32_t *at,
                            int linear)
{
    int32_t x0 = at[0] >> 8, y0 = at[1] >> 8;

    if (__builtin_expect(su->border, 0))
        return span_fetch_border(su, level, at, linear);
    if (linear) {
        int32_t x1 = x0 + 1, y1 = y0 + 1;

        if (x0 < 0) x0 = level->below[0];
        if (y0 < 0) y0 = level->below[1];
        if (x1 >= level->width) x1 = level->above[0];
        if (y1 >= level->height) y1 = level->above[1];
        return px_bilinear(level->texels + y0 * level->width, level->texels + y1 * level->width,
                           x0, x1, (uint32_t)at[0] & 255U, (uint32_t)at[1] & 255U);
    }
    if (x0 >= level->width) x0 = level->above[0];
    if (y0 >= level->height) y0 = level->above[1];
    return px_texel(level->texels + y0 * level->width + x0);
}

static inline const SpanLevel *span_level(const SpanUnit *su, unsigned i)
{
    const int32_t select = g_batch.select[i];

    return &su->level[su->cube ? g_batch.face[i] : 0U][select < 0 ? 0 : select >> 8];
}

static inline uint32_t span_level_weight(unsigned i)
{
    const int32_t select = g_batch.select[i];

    return select < 0 ? 0U : (uint32_t)select & 255U;
}

/* The texel columns or lines (k = 0: columns) around `n` coordinates on level
 * select + deeper, and the weight of the second one in 1/256.  A level is the
 * base level shifted, down to one texel. */
static inline void span_texels(const SpanUnit *su, unsigned k, unsigned n, int deeper)
{
    const vi log2_size = vi_dup(su->log2_size[k]), last = vi_dup((1 << su->log2_size[k]) - 1);
    const vi log2_width = vi_dup(su->log2_size[0]), zero = vi_dup(0), one = vi_dup(1);
    int32_t *out0 = k ? g_batch.line[0] : g_batch.column[0];
    int32_t *out1 = k ? g_batch.line[1] : g_batch.column[1];
    const uint16_t wrap = su->wrap[k];
    unsigned i;

    for (i = 0U; i < n; i += 4U) {
        const vi level = vi_add(vi_max(vi_sar(vi_load(&g_batch.tap_select[i]), 8), zero),
                                vi_dup(deeper));
        const vi shift = vi_min(level, log2_size), limit = vi_sarv(last, shift);
        const vi at = vi_sub(vi_sar(vi_add(vi_sarv(vi_load(&g_batch.base[k][i]), shift),
                                           vi_dup(8)), 4), vi_dup(128));
        vi x0 = vi_sar(at, 8), x1 = vi_add(x0, one);

        if (wrap == GL_REPEAT) {
            x0 = vi_and(x0, limit);
            x1 = vi_and(x1, limit);
        } else if (wrap == GL_CLAMP_TO_BORDER) {
            /* Beyond the image: its texels are the border colour. */
            const vi beyond0 = vi_or(vi_gt(zero, x0), vi_gt(x0, limit));
            const vi beyond1 = vi_or(vi_gt(zero, x1), vi_gt(x1, limit));

            vi_store(&g_batch.outside[k][i], vi_or(vi_and(beyond0, one),
                                                   vi_and(beyond1, vi_dup(2))));
            x0 = vi_max(vi_min(x0, limit), zero);
            x1 = vi_max(vi_min(x1, limit), zero);
        } else {
            x0 = vi_max(x0, zero);
            x1 = vi_min(x1, limit);
        }
        if (k) {
            const vi pitch = vi_sub(log2_width, vi_min(level, log2_width));

            x0 = vi_shlv(x0, pitch);
            x1 = vi_shlv(x1, pitch);
        }
        vi_store(&out0[i], x0);
        vi_store(&out1[i], x1);
        vi_store(&g_batch.part[k][i], vi_and(at, vi_dup(255)));
    }
}

/* base[] of the wrapped tap[]. */
static void span_tap_base(const SpanUnit *su, unsigned n)
{
    unsigned i, k;

    for (k = 0U; k < 2U; ++k) {
        const vf scale = vf_dup(4096.0f * su->size[k]);

        for (i = 0U; i < n; i += 4U)
            vi_store(&g_batch.base[k][i],
                     span_floor_int(vf_mul(span_wrap(vf_load(&g_batch.tap[k][i]), su->wrap[k]),
                                           scale)));
    }
}

static __attribute__((noinline)) px span_border_mix(const SpanUnit *su, const uint32_t *texels,
                                                    unsigned i)
{
    uint32_t texel[4];
    unsigned k;

    for (k = 0U; k < 4U; ++k) {
        const int beyond = ((g_batch.outside[0][i] >> (k & 1U)) |
                            (g_batch.outside[1][i] >> (k >> 1))) & 1;

        texel[k] = beyond ? su->border_color :
                   texels[g_batch.line[k >> 1][i] + g_batch.column[k & 1U][i]];
    }
    return px_bilinear(texel, texel + 2, 0, 1, (uint32_t)g_batch.part[0][i],
                       (uint32_t)g_batch.part[1][i]);
}

static inline px span_fetch_level(const SpanUnit *su, unsigned i, int deeper)
{
    const int32_t select = g_batch.tap_select[i];
    const uint32_t *texels = su->level[su->cube ? g_batch.tap_face[i] : 0U]
                                      [(select < 0 ? 0 : select >> 8) + deeper].texels;

    if (su->border && (g_batch.outside[0][i] | g_batch.outside[1][i]))
        return span_border_mix(su, texels, i);
    return px_bilinear(texels + g_batch.line[0][i], texels + g_batch.line[1][i],
                       g_batch.column[0][i], g_batch.column[1][i],
                       (uint32_t)g_batch.part[0][i], (uint32_t)g_batch.part[1][i]);
}

/* Fills sample[] from base[], tap_select[] and tap_face[] of a direct unit. */
static void span_filter_taps(const SpanUnit *su, unsigned n)
{
    int deeper;
    unsigned i;

    /* span_border_mix() reads both axes, span_texels() writes those with a
     * border: the other one must not keep an earlier unit's flags. */
    if (su->border)
        for (i = 0U; i < 2U; ++i)
            if (su->wrap[i] != GL_CLAMP_TO_BORDER)
                memset(g_batch.outside[i], 0, n * sizeof(int32_t));
    for (deeper = 0; deeper < 2; ++deeper) {
        if (deeper) {
            if (su->mip != SPAN_MIP_LINEAR)
                return;
            for (i = 0U; i < n && (g_batch.tap_select[i] < 0 ||
                                   (g_batch.tap_select[i] & 255) == 0); ++i)
                ;
            if (i == n)
                return;
        }
        span_texels(su, 0U, n, deeper);
        span_texels(su, 1U, n, deeper);
        for (i = 0U; i < n; ++i) {
            const int32_t select = g_batch.tap_select[i];
            const uint32_t weight = select < 0 ? 0U : (uint32_t)select & 255U;

            if (!deeper)
                g_batch.sample[i] = span_fetch_level(su, i, 0);
            else if (weight)
                g_batch.sample[i] = px_mix(g_batch.sample[i], span_fetch_level(su, i, 1), weight);
        }
    }
}

/* texel[u] of a direct unit from coord[], select[], face[] and, when `most`
 * is above one, the taps along the longer axis of each footprint. */
static void span_sample_direct(unsigned u, unsigned most)
{
    const SpanUnit *su = &g_span.unit[u];
    int16_t *out = g_batch.texel[u];
    const unsigned count = g_batch.count;
    unsigned i, k, n = 0U;

    if (most == 1U) {
        memcpy(g_batch.tap[0], g_batch.coord[0], count * sizeof(float));
        memcpy(g_batch.tap[1], g_batch.coord[1], count * sizeof(float));
        memcpy(g_batch.tap_select, g_batch.select, count * sizeof(int32_t));
        if (su->cube)
            memcpy(g_batch.tap_face, g_batch.face, count);
        span_tap_base(su, count);
        span_filter_taps(su, count);
        for (i = 0U; i < count; ++i)
            px_store(&out[4U * i], g_batch.sample[i]);
        return;
    }
    for (i = 0U; i < count; ++i)
        g_batch.sum[i] = pxsum_zero();
    for (i = 0U; i < count; ++i) {
        const unsigned taps = g_batch.taps[i];
        const float step = span_tap_step[taps], first = 0.5f * step - 0.5f;
        const float ds = taps > 1U ? g_batch.ux[i] * su->inverse_size[0] : 0.0f;
        const float dt = taps > 1U ? g_batch.vx[i] * su->inverse_size[1] : 0.0f;

        float at_s = g_batch.coord[0][i] + first * ds, at_t = g_batch.coord[1][i] + first * dt;

        for (k = 0U; k < taps; ++k) {
            g_batch.tap[0][n] = at_s;
            g_batch.tap[1][n] = at_t;
            at_s += step * ds;
            at_t += step * dt;
            g_batch.tap_select[n] = g_batch.select[i];
            g_batch.tap_face[n] = su->cube ? g_batch.face[i] : 0U;
            g_batch.tap_owner[n] = (uint8_t)i;
            if (++n == SPAN_BATCH) {
                span_tap_base(su, n);
                span_filter_taps(su, n);
                for (n = 0U; n < SPAN_BATCH; ++n)
                    g_batch.sum[g_batch.tap_owner[n]] =
                        pxsum_add(g_batch.sum[g_batch.tap_owner[n]], g_batch.sample[n]);
                n = 0U;
            }
        }
    }
    span_tap_base(su, n);
    span_filter_taps(su, n);
    for (k = 0U; k < n; ++k)
        g_batch.sum[g_batch.tap_owner[k]] =
            pxsum_add(g_batch.sum[g_batch.tap_owner[k]], g_batch.sample[k]);
    for (i = 0U; i < count; ++i)
        px_store(&out[4U * i], pxsum_scale(g_batch.sum[i], span_tap_scale[g_batch.taps[i]]));
}

/* The mean of `taps` samples along the longer axis of the footprint. */
static __attribute__((noinline)) px span_anisotropic(const SpanUnit *su, unsigned i,
                                                     unsigned taps, int linear)
{
    const SpanLevel *level = span_level(su, i);
    const uint32_t weight = span_level_weight(i);
    const float step = 1.0f / (float)taps, first = 0.5f * step - 0.5f;
    const float major[2] = { g_batch.ux[i] / su->size[0], g_batch.vx[i] / su->size[1] };
    const float count[4] = { 0.0f, 1.0f, 2.0f, 3.0f };
    float uv[SPAN_MAX_TAPS][2] SPAN_ALIGN;
    int32_t at[2][SPAN_MAX_TAPS][2];
    pxsum sum = pxsum_zero();
    unsigned k;

    for (k = 0U; k < taps; k += 4U) {
        const vf offset = vf_mla(vf_dup(first + (float)k * step), vf_load(count), vf_dup(step));

        vf_store2(uv[0] + 2U * k,
                  span_wrap(vf_mla(vf_dup(g_batch.coord[0][i]), offset, vf_dup(major[0])),
                            su->wrap[0]),
                  span_wrap(vf_mla(vf_dup(g_batch.coord[1][i]), offset, vf_dup(major[1])),
                            su->wrap[1]));
    }
    for (k = 0U; k < taps; ++k) {
        span_position(at[0][k], level, uv[k], linear);
        if (weight)
            span_position(at[1][k], level + 1, uv[k], linear);
    }
    for (k = 0U; k < taps; ++k) {
        px texel = span_fetch(su, level, at[0][k], linear);

        if (weight)
            texel = px_mix(texel, span_fetch(su, level + 1, at[1][k], linear), weight);
        sum = pxsum_add(sum, texel);
    }
    return pxsum_scale(sum, span_tap_scale[taps]);
}

/* Fills texel[u] for the batch.  `units` are the units already filled. */
static void span_sample(SpanTriangle *tri, unsigned u, unsigned units)
{
    const SpanUnit *su = &g_span.unit[u];
    int16_t *out = g_batch.texel[u];
    unsigned i, n, most;

    if (tri->path[u] == SPAN_PATH_UNKNOWN)
        span_choose_path(tri, u);
    if (tri->path[u] != SPAN_PATH_SEPARATE) {
        span_footprint(tri, u);
        n = g_batch.count;
        span_filter_taps(su, n);
        for (i = 0U; i < n; ++i)
            px_store(&out[4U * i], g_batch.sample[i]);
        return;
    }
    if (su->cube) {
        span_cube_coordinates(tri, u);
    } else {
        span_reciprocal_q(tri, u, units);
        span_coordinates(tri, u);
    }
    n = g_batch.count;
    most = span_select_levels(su);
    if (su->direct) {
        span_sample_direct(u, most);
        return;
    }
    for (i = 0U; i < n; i += 4U)
        vf_store2(g_batch.uv[0] + 2U * i, span_wrap(vf_load(&g_batch.coord[0][i]), su->wrap[0]),
                  span_wrap(vf_load(&g_batch.coord[1][i]), su->wrap[1]));
    for (i = 0U; i < n; ++i) {
        const SpanLevel *level = span_level(su, i);
        const int linear = g_batch.select[i] < 0 ? su->mag_linear : su->min_linear;

        g_batch.linear[i] = (uint8_t)linear;
        span_position(g_batch.at[0][i], level, g_batch.uv[i], linear);
        if (span_level_weight(i))
            span_position(g_batch.at[1][i], level + 1, g_batch.uv[i], linear);
    }
    for (i = 0U; i < n; ++i) {
        const int linear = g_batch.linear[i];
        px texel;

        if (most > 1U && g_batch.taps[i] > 1U) {
            texel = span_anisotropic(su, i, g_batch.taps[i], linear);
        } else {
            const SpanLevel *level = span_level(su, i);
            const uint32_t weight = span_level_weight(i);

            texel = span_fetch(su, level, g_batch.at[0][i], linear);
            if (weight)
                texel = px_mix(texel, span_fetch(su, level + 1, g_batch.at[1][i], linear), weight);
        }
        px_store(&out[4U * i], texel);
    }
}

static const int16_t span_alpha_lanes[8] = { -1, 0, 0, 0, -1, 0, 0, 0 };

static vh span_constant(const float c[4])
{
    int16_t out[8];
    unsigned k;

    for (k = 0U; k < 4U; ++k)        /* c is red, green, blue, alpha */
        out[3U - k] = out[7U - k] = (int16_t)(clamp01(c[k]) * 32767.0f + 0.5f);
    return vh_load(out);
}

static vh span_constant_bytes(uint32_t color)
{
    float c[4];

    ext_color_floats(color, c);
    return span_constant(c);
}

/* The v9 environments (texture_env, ext_classic) on the batch's colours. */
static void span_environment(unsigned u, uint32_t mode, vh constant)
{
    const vh alpha = vh_load(span_alpha_lanes);
    const int16_t *texels = g_batch.texel[u];
    int16_t *colors = g_batch.color;
    const uint8_t klass = g_span.unit[u].klass;
    const unsigned n = g_batch.count * 4U;
    unsigned i;

    if (klass == ZZ9K_MGL_TEXCLASS_ALPHA &&
        (mode == GL_REPLACE || mode == GL_TEXTURE_ENV_BLEND || mode == GL_ADD)) {
        for (i = 0U; i < n; i += 8U) {
            const vh c = vh_load(colors + i), t = vh_load(texels + i);

            vh_store(colors + i, vh_select(alpha, mode == GL_REPLACE ? t : vh_mul(c, t), c));
        }
        return;
    }
    switch (mode) {
    case GL_MODULATE:
        for (i = 0U; i < n; i += 8U)
            vh_store(colors + i, vh_mul(vh_load(colors + i), vh_load(texels + i)));
        break;
    case GL_REPLACE:
        if (klass != ZZ9K_MGL_TEXCLASS_RGB && klass != ZZ9K_MGL_TEXCLASS_LUMINANCE) {
            memcpy(colors, texels, n * sizeof(*colors));
            break;
        }
        for (i = 0U; i < n; i += 8U)
            vh_store(colors + i, vh_select(alpha, vh_load(colors + i), vh_load(texels + i)));
        break;
    case GL_DECAL:
        for (i = 0U; i < n; i += 8U) {
            const vh c = vh_load(colors + i), t = vh_load(texels + i);

            vh_store(colors + i, vh_select(alpha, c, vh_adds(c, vh_mul(vh_subs(t, c),
                                                                       vh_alpha(t)))));
        }
        break;
    case GL_TEXTURE_ENV_BLEND:
        for (i = 0U; i < n; i += 8U) {
            const vh c = vh_load(colors + i), t = vh_load(texels + i);

            vh_store(colors + i, vh_select(alpha, vh_mul(c, t),
                                           vh_adds(c, vh_mul(vh_subs(constant, c), t))));
        }
        break;
    case GL_ADD:
        for (i = 0U; i < n; i += 8U) {
            const vh c = vh_load(colors + i), t = vh_load(texels + i);

            vh_store(colors + i, vh_select(alpha, vh_mul(c, t), vh_adds(c, t)));
        }
        break;
    default:
        break;
    }
}

/* One argument of a GL_COMBINE function: two pixels are
 * ((values[i * stride] & keep) | set) ^ operand. */
typedef struct SpanSource {
    const int16_t *values;
    unsigned stride;
    vh keep, set;
    int splat;                       /* the operand is the alpha */
    int invert;
} SpanSource;

static void span_source(SpanSource *out, unsigned u, uint32_t source, uint32_t operand,
                        const int16_t *constant, int for_alpha)
{
    static const int16_t color_lanes[8] = { 0, -1, -1, -1, 0, -1, -1, -1 };
    static const int16_t opaque[8] = { 32767, 0, 0, 0, 32767, 0, 0, 0 };
    static const int16_t zero[8] SPAN_ALIGN = { 0 };
    static const int16_t one[8] SPAN_ALIGN = {
        32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767
    };
    unsigned from = MAX_TMU;

    out->stride = 0U;
    out->keep = vh_dup(-1);
    out->set = vh_dup(0);
    out->splat = !for_alpha && (operand == MW_GL_SRC_ALPHA || operand == MW_GL_ONE_MINUS_SRC_ALPHA);
    out->invert = operand == MW_GL_ONE_MINUS_SRC_ALPHA ||
                  (!for_alpha && operand == MW_GL_ONE_MINUS_SRC_COLOR);
    if (source == 0x1702U) /* GL_TEXTURE */
        from = u;
    else if (source >= MW_GL_TEXTURE0 && source < MW_GL_TEXTURE0 + MAX_TMU)
        from = source - MW_GL_TEXTURE0;
    if (from < MAX_TMU) {
        const uint8_t klass = g_span.unit[from].klass;

        out->values = g_batch.texel[from];
        out->stride = 1U;
        if (klass == ZZ9K_MGL_TEXCLASS_ALPHA) {
            out->keep = vh_load(span_alpha_lanes);
        } else if (klass == ZZ9K_MGL_TEXCLASS_RGB || klass == ZZ9K_MGL_TEXCLASS_LUMINANCE) {
            out->keep = vh_load(color_lanes);
            out->set = vh_load(opaque);
        }
        return;
    }
    switch (source) {
    case MW_GL_PRIMARY_COLOR: out->values = g_batch.primary; out->stride = 1U; break;
    case MW_GL_PREVIOUS: out->values = g_batch.color; out->stride = 1U; break;
    case MW_GL_CONSTANT: out->values = constant; break;
    case 1U: out->values = one; break;
    default: out->values = zero; break;
    }
}

static inline vh span_argument(const SpanSource *source, unsigned i)
{
    vh a = vh_or(vh_and(vh_load(source->values + i * source->stride), source->keep), source->set);

    if (source->splat)
        a = vh_alpha(a);
    return source->invert ? vh_subs(vh_dup(32767), a) : a;
}

/* A GL_COMBINE function times 1 << shift, clamped to 0 .. 1.  Sums that can
 * pass 1 before the scale are formed at half size. */
static inline vh span_combine_mode(uint32_t mode, int shift, const SpanSource *source, unsigned i)
{
    const vh a = span_argument(&source[0], i);
    const vh half = vh_dup(8192);
    vh r;

    switch (mode) {
    case GL_REPLACE:
        r = a;
        break;
    case GL_ADD:
        r = vh_avg(a, span_argument(&source[1], i));
        ++shift;
        break;
    case MW_GL_ADD_SIGNED:
        r = vh_subs(vh_avg(a, span_argument(&source[1], i)), half);
        ++shift;
        break;
    case MW_GL_INTERPOLATE: {
        const vh b = span_argument(&source[1], i);

        r = vh_adds(b, vh_mul(vh_subs(a, b), span_argument(&source[2], i)));
        break;
    }
    case MW_GL_SUBTRACT:
        r = vh_subs(a, span_argument(&source[1], i));
        break;
    case MW_GL_MODULATE_ADD_ATI:
        r = vh_avg(vh_mul(a, span_argument(&source[2], i)), span_argument(&source[1], i));
        ++shift;
        break;
    case MW_GL_MODULATE_SIGNED_ADD_ATI:
        r = vh_subs(vh_avg(vh_mul(a, span_argument(&source[2], i)),
                           span_argument(&source[1], i)), half);
        ++shift;
        break;
    case MW_GL_MODULATE_SUBTRACT_ATI:
        r = vh_subs(vh_mul(a, span_argument(&source[2], i)), span_argument(&source[1], i));
        break;
    default:                         /* GL_MODULATE */
        r = vh_mul(a, span_argument(&source[1], i));
        break;
    }
    if (shift)
        r = vh_shls(r, shift);
    return vh_max(r, vh_dup(0));
}

static inline int span_scale_shift(float scale)
{
    return scale == 4.0f ? 2 : scale == 2.0f ? 1 : 0;
}

/* ext_combine() on the batch's colours. */
static void span_combine(unsigned u, const mw_stage_state *stage)
{
    const ExtUnit *eu = &g_ext.unit[u];
    const uint32_t mode = stage->combine_rgb;
    const int dot3_ext = mode == MW_GL_DOT3_RGB_EXT || mode == MW_GL_DOT3_RGBA_EXT;
    const int dot3_alpha = mode == MW_GL_DOT3_RGBA || mode == MW_GL_DOT3_RGBA_EXT;
    const int dot3 = dot3_ext || dot3_alpha || mode == MW_GL_DOT3_RGB;
    const int shift = dot3_ext ? 0 : span_scale_shift(stage->rgb_scale);
    const int alpha_shift = dot3_ext ? 0 : span_scale_shift(stage->alpha_scale);
    const vh alpha = vh_load(span_alpha_lanes), half = vh_dup(16384);
    const unsigned n = g_batch.count * 4U;
    int16_t constant[8] SPAN_ALIGN;
    SpanSource rgb[3], a[3];
    int same;
    unsigned i;

    vh_store(constant, span_constant(stage->env_color));
    for (i = 0U; i < 3U; ++i) {
        const int used = i < eu->args_rgb, used_alpha = i < eu->args_alpha;

        span_source(&rgb[i], u, used ? stage->src_rgb[i] : 0U, stage->operand_rgb[i], constant, 0);
        span_source(&a[i], u, used_alpha ? stage->src_alpha[i] : 0U, stage->operand_alpha[i],
                    constant, 1);
    }
    /* The alpha lane of the colour function is the alpha function when both
     * ask for the same thing. */
    same = !dot3 && mode == stage->combine_alpha && shift == alpha_shift;
    for (i = 0U; same && i < eu->args_rgb; ++i)
        same = stage->src_rgb[i] == stage->src_alpha[i] && rgb[i].invert == a[i].invert;
    for (i = 0U; i < n; i += 8U) {
        vh color;

        if (dot3) {
            color = vh_max(vh_dot3(vh_subs(span_argument(&rgb[0], i), half),
                                   vh_subs(span_argument(&rgb[1], i), half), shift), vh_dup(0));
            if (!dot3_alpha)
                color = vh_select(alpha, span_combine_mode(stage->combine_alpha, alpha_shift, a, i),
                                  color);
        } else {
            color = span_combine_mode(mode, shift, rgb, i);
            if (!same)
                color = vh_select(alpha, span_combine_mode(stage->combine_alpha, alpha_shift, a, i),
                                  color);
        }
        vh_store(g_batch.color + i, color);
    }
}

/* Vertex colours (already over w) at every pixel of the batch. */
static void span_interpolate(int16_t *out, const float vertex[3][4])
{
    const vf a = vf_load(vertex[0]), b = vf_load(vertex[1]), c = vf_load(vertex[2]);
    unsigned i, k;

    for (i = 0U; i < g_batch.count; i += 2U) {
        vf r[2];

        for (k = 0U; k < 2U; ++k) {
            vf value = vf_mul(a, vf_dup_load(&g_batch.weight[0][i + k]));

            value = vf_mla(value, b, vf_dup_load(&g_batch.weight[1][i + k]));
            value = vf_mla(value, c, vf_dup_load(&g_batch.weight[2][i + k]));
            r[k] = vf_mul(value, vf_dup_load(&g_batch.inverse[i + k]));
        }
        vh_store_float2(&out[4U * i], r[0], r[1]);
    }
}

static void span_fill(int16_t *out, uint32_t color)
{
    const vh value = span_constant_bytes(color);
    unsigned i;

    for (i = 0U; i < g_batch.count; i += 2U)
        vh_store(&out[4U * i], value);
}

/* apply_fog() on the batch. */
static void span_fog(const SpanTriangle *tri)
{
    const vh fog = span_constant_bytes(g_state.fog_color);
    const vh alpha = vh_load(span_alpha_lanes);
    const vf a = vf_dup(tri->v[0]->fog_coord * tri->v[0]->inv_w);
    const vf b = vf_dup(tri->v[1]->fog_coord * tri->v[1]->inv_w);
    const vf c = vf_dup(tri->v[2]->fog_coord * tri->v[2]->inv_w);
    const vf density = vf_dup(g_state.fog_density), end = vf_dup(g_state.fog_end);
    const vf one = vf_dup(1.0f), zero = vf_dup(0.0f);
    const int step = g_state.fog_end == g_state.fog_start;
    const vf scale = vf_dup(step ? 0.0f : 1.0f / (g_state.fog_end - g_state.fog_start));
    int16_t factors[SPAN_BATCH] SPAN_ALIGN;
    unsigned i;

    for (i = 0U; i < g_batch.count; i += 4U) {
        const vf d = vf_abs(vf_mul(span_plane(a, b, c, i), vf_load(&g_batch.inverse[i])));
        vf f;

        if (g_state.fog_mode == GL_EXP || g_state.fog_mode == GL_EXP2) {
            f = vf_mul(d, density);
            if (g_state.fog_mode == GL_EXP2)
                f = vf_mul(f, f);
            f = vf_exp_neg(vf_max(f, zero));
        } else if (step) {
            f = vf_and(vf_gt(end, d), one);
        } else {
            f = vf_max(vf_min(vf_mul(vf_sub(end, d), scale), one), zero);
        }
        vh_store_float(&factors[i], vf_mul(f, vf_dup(32767.0f)));
    }
    for (i = 0U; i < g_batch.count; i += 2U) {
        const vh color = vh_load(g_batch.color + 4U * i);
        const int16_t f0 = factors[i], f1 = factors[i + 1U];
        const int16_t both[8] SPAN_ALIGN = { f0, f0, f0, f0, f1, f1, f1, f1 };

        vh_store(g_batch.color + 4U * i,
                 vh_select(alpha, color, vh_adds(fog, vh_mul(vh_subs(color, fog), vh_load(both)))));
    }
}

/* The alpha test, blend, masks, depth and colour writes of the batch. */
static void span_store(void)
{
    const int alpha_test = (g_state.enabled_flags & ZZ9K_MGL_STATE_ALPHA_TEST) != 0U;
    const uint32_t func = g_state.alpha_func ? g_state.alpha_func : GL_ALWAYS;
    const uint32_t ref = g_state.alpha_ref > 255U ? g_state.alpha_ref >> 8 : g_state.alpha_ref;
    const uint32_t depth_write = ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    const int blended = (g_state.enabled_flags & ZZ9K_MGL_STATE_BLEND) != 0U;
    const unsigned n = g_batch.count;
    unsigned i;

    for (i = 0U; i < n; i += 2U)
        vh_store_bytes(&g_batch.out[i], vh_load(g_batch.color + 4U * i));
    if (alpha_test) {
        for (i = 0U; i < n; ++i)
            g_batch.kept[i] = (uint8_t)compare(func, g_batch.out[i] & 0xffU, ref);
    } else {
        memset(g_batch.kept, 1, n);
    }
    if (g_buffers.convert_color || (g_state.color_mask & 0xfU) != 0xfU ||
        (blended && !(g_state.blend_equation == GL_FUNC_ADD &&
                      g_state.blend_src == GL_SRC_ALPHA &&
                      g_state.blend_src_alpha == GL_SRC_ALPHA &&
                      g_state.blend_dst == GL_ONE_MINUS_SRC_ALPHA &&
                      g_state.blend_dst_alpha == GL_ONE_MINUS_SRC_ALPHA))) {
        for (i = 0U; i < n; ++i)
            if (g_batch.kept[i])
                fragment_store(g_batch.index[i], g_batch.depth[i], g_batch.out[i]);
        return;
    }
    if (blended) {
        for (i = 0U; i < n; ++i)
            g_batch.target[i] = g_buffers.color[g_batch.index[i]];
        for (i = 0U; i < n; i += 2U)
            blend_alpha_pair(&g_batch.out[i], &g_batch.out[i], &g_batch.target[i]);
    }
    if ((g_state.enabled_flags & depth_write) == depth_write)
        for (i = 0U; i < n; ++i)
            if (g_batch.kept[i])
                depth_put(g_batch.index[i], g_batch.depth[i]);
    for (i = 0U; i < n; ++i)
        if (g_batch.kept[i])
            g_buffers.color[g_batch.index[i]] = g_batch.out[i];
}

/* A colour over w, scaled for vh_store_float. */
static void span_vertex_color(float out[4], uint32_t color, float inv_w)
{
    unsigned k;

    for (k = 0U; k < 4U; ++k)
        out[k] = (float)channel(color, 8U * k) * inv_w * (32767.0f / 255.0f);
}

/* The attributes of a triangle, computed when its first pixels pass. */
static __attribute__((noinline)) void span_setup(SpanTriangle *tri)
{
    const Vertex *a = tri->v[0], *b = tri->v[1], *c = tri->v[2];
    const float scale = 1.0f / tri->area;
    const float weight_x[3] = { -(c->sy - b->sy) * scale, -(a->sy - c->sy) * scale,
                                -(b->sy - a->sy) * scale };
    const float weight_y[3] = { (c->sx - b->sx) * scale, (a->sx - c->sx) * scale,
                                (b->sx - a->sx) * scale };
    unsigned u, k, i;

    tri->ready = 1;
    memset(tri->path, SPAN_PATH_UNKNOWN, sizeof(tri->path));
    tri->constant_color = g_state.shade_model == GL_FLAT ||
                          (a->color == b->color && a->color == c->color);
    for (i = 0U; i < 3U; ++i) {
        const Vertex *v = tri->v[i];

        if (!tri->constant_color)
            span_vertex_color(tri->color[i], v->color, v->inv_w);
        if (!g_span.classic && g_ext.secondary)
            span_vertex_color(tri->spec[i], v->spec & 0xffffff00U, v->inv_w);
        for (u = 0U; u < g_span.units; ++u) {
            if (!g_span.unit[u].sampled)
                continue;
            vertex_unit_tc(v, u, tri->coord[u][i]);
            for (k = 0U; k < 4U; ++k)
                tri->coord[u][i][k] *= v->inv_w;
        }
    }
    for (u = 0U; u < g_span.units; ++u) {
        if (!g_span.unit[u].sampled || !g_span.unit[u].lod)
            continue;
        for (k = 0U; k < 4U; ++k) {
            tri->slope[u][0][k] = weight_x[0] * tri->coord[u][0][k] +
                                  weight_x[1] * tri->coord[u][1][k] +
                                  weight_x[2] * tri->coord[u][2][k];
            tri->slope[u][1][k] = weight_y[0] * tri->coord[u][0][k] +
                                  weight_y[1] * tri->coord[u][1][k] +
                                  weight_y[2] * tri->coord[u][2][k];
        }
    }
}

static __attribute__((noinline)) void span_flush(SpanTriangle *tri)
{
    unsigned u, i, sampled = 0U;

    if (!tri->ready)
        span_setup(tri);

    if (g_span.early_alpha) {
        uint8_t keep[SPAN_BATCH];
        unsigned kept = 0U;

        span_sample(tri, 1U, 0U);
        sampled = 2U;
        for (i = 0U; i < g_batch.count; ++i) {
            keep[i] = (((uint32_t)g_batch.texel[1][4U * i] * 255U + 0x4000U) >> 15) >=
                      g_span.min_alpha;
            kept += keep[i];
        }
        if (kept != g_batch.count)
            span_compact(keep, sampled);
    }
    for (u = 0U; u < g_span.units && g_batch.count; ++u) {
        if (g_span.unit[u].sampled && !(sampled & (1U << u))) {
            span_sample(tri, u, sampled);
            sampled |= 1U << u;
        }
    }
    if (g_batch.count == 0U)
        return;
    if (!tri->constant_color || (g_state.enabled_flags & ZZ9K_MGL_STATE_FOG) ||
        (!g_span.classic && g_ext.secondary)) {
        const vf a = vf_dup(tri->v[0]->inv_w), b = vf_dup(tri->v[1]->inv_w);
        const vf c = vf_dup(tri->v[2]->inv_w);

        for (i = 0U; i < g_batch.count; i += 4U)
            vf_store(&g_batch.inverse[i], vf_recip(span_plane(a, b, c, i)));
    }
    if (tri->constant_color)
        span_fill(g_batch.color, g_state.shade_model == GL_FLAT ? tri->v[0]->flat_color :
                                                                  tri->v[0]->color);
    else
        span_interpolate(g_batch.color, tri->color);
    if (g_span.classic) {
        for (u = 0U; u < g_span.units; ++u)
            if (g_span.unit[u].active)
                span_environment(u, g_state.tex_env_mode[u],
                                 span_constant_bytes(g_state.tex_env_color[u]));
    } else {
        memcpy(g_batch.primary, g_batch.color, g_batch.count * 4U * sizeof(int16_t));
        for (u = 0U; u < g_span.units; ++u) {
            const mw_stage_state *stage = &g_mw_state->stages[u];

            if (!g_span.unit[u].active)
                continue;
            if (stage->environment == MW_EXT_COMBINE)
                span_combine(u, stage);
            else
                span_environment(u, stage->environment, span_constant(stage->env_color));
        }
        if (g_ext.secondary) {
            if (g_state.shade_model == GL_FLAT)
                span_fill(g_batch.primary, tri->v[0]->flat_spec & 0xffffff00U);
            else
                span_interpolate(g_batch.primary, tri->spec);
            for (i = 0U; i < g_batch.count; i += 2U)
                vh_store(g_batch.color + 4U * i, vh_adds(vh_load(g_batch.color + 4U * i),
                                                   vh_load(g_batch.primary + 4U * i)));
        }
    }
    if (g_state.enabled_flags & ZZ9K_MGL_STATE_FOG)
        span_fog(tri);
    span_store();
}

/* edge_span() for the rows of one triangle: the crossing is stepped from row to
 * row, and the exact test decides only when a pixel centre lies close to it. */
typedef struct SpanEdge {
    int64_t at, step;                /* crossing on this row and its change, 32.32 pixels */
    RastPoint a, b;
    int direction;                   /* 0 horizontal, 1 bounds the right, -1 the left */
    int bounded;                     /* the crossing fits 32.32 on every row */
} SpanEdge;

static int64_t span_fixed32(double value)
{
    const int32_t whole = (int32_t)value - (value < 0.0);

    return ((int64_t)whole * 4294967296LL) + (uint32_t)((value - whole) * 4294967295.0);
}

static void span_edge_setup(SpanEdge *e, RastPoint a, RastPoint b, int y)
{
    e->a = a;
    e->b = b;
    e->direction = b.y == a.y ? 0 : b.y > a.y ? 1 : -1;
    e->bounded = 0;
    if (e->direction) {
        const double height = g_buffers.height;
        const double slope = ((double)b.x - a.x) / ((double)b.y - a.y);
        /* At row 0, less the half pixel of a centre. */
        const double x = (a.x + ((double)RAST_SUBPIX_HALF - a.y) * slope - RAST_SUBPIX_HALF) /
                         RAST_SUBPIX_ONE;

        if (fabs(x) + fabs(slope) * height < 1073741824.0) {
            e->bounded = 1;
            e->at = span_fixed32(x + y * slope);
            e->step = span_fixed32(slope);
        }
    }
}

static inline void span_edge_bound(SpanEdge *e, int y, int *left, int *right)
{
    if (e->bounded) {
        const int whole = (int)(e->at >> 32);
        /* The steps and rounding are good to 2^-20 of a pixel. */
        const uint32_t part = (uint32_t)e->at + 0x10000U;

        e->at += e->step;
        if (part >= 0x20000U) {
            /* The crossing lies between pixel centres `whole` and whole + 1. */
            if (e->direction > 0) {
                if (whole < *right)
                    *right = whole;
            } else if (whole >= *left) {
                *left = whole + 1;
            }
            return;
        }
    }
    edge_span(e->a, e->b, y, left, right);
}

/* The depth value of window z, as fragment_depth() computes it. */
typedef struct SpanDepth {
    vf base, range, offset, polygon_offset, scale;
    vi first, last, max;             /* the values of z = 0 and z = 1 */
    vi less, equal, greater;         /* the comparison */
    int test, unbiased;
    int plain;                       /* the whole range without an offset: z itself */
} SpanDepth;

static void span_depth_setup(SpanDepth *d, float polygon_offset)
{
    const uint32_t func = g_state.depth_func ? g_state.depth_func : GL_LESS;
    int32_t endpoint[2];
    unsigned i;

    d->test = (g_state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_TEST) != 0U;
    d->unbiased = g_state.depth_offset == 0.0f && polygon_offset == 0.0f;
    for (i = 0U; i < 2U; ++i) {
        uint32_t value = i ? g_state.depth_far : g_state.depth_near;

        if (value > 0x00ffffffU) value = 0x00ffffffU;
        endpoint[i] = (int32_t)(g_depth_bits == 24U ? value :
                                (uint32_t)((double)value * 65535.0 / 16777215.0 + 0.5));
    }
    d->first = vi_dup(endpoint[0]);
    d->last = vi_dup(endpoint[1]);
    d->max = vi_dup((int32_t)depth_max());
    d->scale = vf_dup((float)depth_max());
    d->base = vf_dup(g_depth_base);
    d->range = vf_dup(g_polygon_depth_scale);
    d->plain = d->unbiased && g_depth_base == 0.0f && g_polygon_depth_scale == 1.0f;
    d->offset = vf_dup(g_state.depth_offset);
    d->polygon_offset = vf_dup(polygon_offset);
    d->less = vi_dup(compare(func, 0U, 1U) ? -1 : 0);
    d->equal = vi_dup(compare(func, 1U, 1U) ? -1 : 0);
    d->greater = vi_dup(compare(func, 1U, 0U) ? -1 : 0);
}

static inline vi span_depth_value(const SpanDepth *d, vf z)
{
    const vf one = vf_dup(1.0f), zero = vf_dup(0.0f);
    vf ranged = vf_add(d->base, vf_mul(z, d->range));
    vi value;

    /* A failing z outside 0 .. 1 may give any value.  At 1 the half rounds the
     * 24-bit sum up to 2^24. */
    if (d->plain)
        return vi_min(vf_trunc(vf_add(vf_mul(z, d->scale), vf_dup(0.5f))), d->max);
    ranged = vf_add(vf_add(ranged, d->offset), d->polygon_offset);
    ranged = vf_max(vf_min(ranged, one), zero);
    value = vi_min(vf_trunc(vf_add(vf_mul(ranged, d->scale), vf_dup(0.5f))), d->max);
    if (d->unbiased) {
        const vi at_zero = vi_eq(vf_bits(z), vi_dup(0)), at_one = vi_eq(vf_bits(z), vf_bits(one));

        value = vi_or(vi_and(at_zero, d->first), vi_andnot(value, at_zero));
        value = vi_or(vi_and(at_one, d->last), vi_andnot(value, at_one));
    }
    return value;
}

/* Covered pixels waiting for their depth test. */
static struct {
    float x[SPAN_BATCH + 4U], y[SPAN_BATCH + 4U];   /* centres */
    uint32_t index[SPAN_BATCH + 4U];
    float weight[3][SPAN_BATCH];
    int32_t stored[SPAN_BATCH], depth[SPAN_BATCH], failed[SPAN_BATCH];
    unsigned count;
} g_covered SPAN_ALIGN;

/* Weighs and depth-tests the covered pixels and moves those that pass to the
 * batch.  The weights are the scalar loops': edge() times 1 / area. */
static __attribute__((noinline)) void span_test_covered(SpanTriangle *tri, const SpanDepth *sd)
{
    const vf inverse = vf_dup(1.0f / tri->area), zero = vf_dup(0.0f), one = vf_dup(1.0f);
    const Vertex *a = tri->v[0], *b = tri->v[1], *c = tri->v[2];
    const int endpoint_depth = (a->sz == 0.0f || a->sz == 1.0f) && a->sz == b->sz &&
                               a->sz == c->sz;
    /* With every 1/w positive no covered pixel has a zero sum of them. */
    const int check_w = !(a->inv_w > 0.0f && b->inv_w > 0.0f && c->inv_w > 0.0f);
    const vf za = vf_dup(a->sz), zb = vf_dup(b->sz), zc = vf_dup(c->sz);
    const vf xa = vf_dup(a->sx), xb = vf_dup(b->sx), xc = vf_dup(c->sx);
    const vf ya = vf_dup(a->sy), yb = vf_dup(b->sy), yc = vf_dup(c->sy);
    const vf dxa = vf_dup(c->sx - b->sx), dya = vf_dup(c->sy - b->sy);
    const vf dxb = vf_dup(a->sx - c->sx), dyb = vf_dup(a->sy - c->sy);
    const vf dxc = vf_dup(b->sx - a->sx), dyc = vf_dup(b->sy - a->sy);
    const unsigned count = g_covered.count;
    unsigned i, n = g_batch.count;

    if (sd->test) {
        const uint8_t *depth = g_buffers.depth;

        if (g_depth_bits == 16U) {
            for (i = 0U; i < count; ++i) {
                const uint8_t *at = depth + (size_t)g_covered.index[i] * 2U;

                g_covered.stored[i] = (at[0] << 8) | at[1];
            }
        } else {
            for (i = 0U; i < count; ++i) {
                const uint8_t *at = depth + (size_t)g_covered.index[i] * 3U;

                g_covered.stored[i] = (at[0] << 16) | (at[1] << 8) | at[2];
            }
        }
    }
    for (i = 0U; i < count; i += 4U) {
        const vf x = vf_load(&g_covered.x[i]), y = vf_load(&g_covered.y[i]);
        const vf wa = vf_max(vf_mul(vf_sub(vf_mul(dxa, vf_sub(y, yb)), vf_mul(dya, vf_sub(x, xb))),
                                    inverse), zero);
        const vf wb = vf_max(vf_mul(vf_sub(vf_mul(dxb, vf_sub(y, yc)), vf_mul(dyb, vf_sub(x, xc))),
                                    inverse), zero);
        const vf wc = vf_max(vf_mul(vf_sub(vf_mul(dxc, vf_sub(y, ya)), vf_mul(dyc, vf_sub(x, xa))),
                                    inverse), zero);
        const vf z = endpoint_depth ? za : vf_mla(vf_mla(vf_mul(wa, za), wb, zb), wc, zc);
        vi failed = vi_or(vf_gt(zero, z), vf_gt(z, one)), value = vi_dup(0);

        vf_store(&g_covered.weight[0][i], wa);
        vf_store(&g_covered.weight[1][i], wb);
        vf_store(&g_covered.weight[2][i], wc);
        if (sd->test) {
            const vi stored = vi_load(&g_covered.stored[i]);
            vi passed;

            value = span_depth_value(sd, z);
            passed = vi_or(vi_or(vi_and(vi_gt(stored, value), sd->less),
                                 vi_and(vi_eq(stored, value), sd->equal)),
                           vi_and(vi_gt(value, stored), sd->greater));
            failed = vi_or(failed, vi_eq(passed, vi_dup(0)));
        }
        vi_store(&g_covered.depth[i], value);
        vi_store(&g_covered.failed[i], failed);
    }
    for (i = 0U; i < count; ++i) {
        if (g_covered.failed[i] ||
            (check_w && g_covered.weight[0][i] * a->inv_w + g_covered.weight[1][i] * b->inv_w +
                            g_covered.weight[2][i] * c->inv_w == 0.0f))
            continue;
        g_batch.weight[0][n] = g_covered.weight[0][i];
        g_batch.weight[1][n] = g_covered.weight[1][i];
        g_batch.weight[2][n] = g_covered.weight[2][i];
        g_batch.index[n] = g_covered.index[i];
        g_batch.depth[n] = (uint32_t)g_covered.depth[i];
        /* Read, or written, once the batch is shaded. */
        __builtin_prefetch(g_buffers.color + g_covered.index[i], 1);
        if (++n == SPAN_BATCH) {
            g_batch.count = n;
            span_flush(tri);
            n = 0U;
        }
    }
    g_batch.count = n;
    g_covered.count = 0U;
}

/* Appends the pixels left .. right of row y. */
static inline void span_cover(SpanTriangle *tri, const SpanDepth *sd, int y, int left, int right)
{
    static const float lanes[4] SPAN_ALIGN = { 0.5f, 1.5f, 2.5f, 3.5f };
    static const int32_t steps[4] SPAN_ALIGN = { 0, 1, 2, 3 };
    const uint32_t row = (uint32_t)y * g_buffers.width;
    const vf centre = vf_dup(y + 0.5f);
    const unsigned depth_bytes = depth_bytes_per_pixel();

    while (left <= right) {
        unsigned n = g_covered.count, run = (unsigned)(right - left) + 1U, i;

        if (run > SPAN_BATCH - n)
            run = SPAN_BATCH - n;
        for (i = 0U; i < run; i += 4U) {
            const uint32_t index = row + (uint32_t)left + i;

            __builtin_prefetch(g_buffers.depth + (size_t)index * depth_bytes);
            vf_store(&g_covered.x[n + i], vf_add(vf_dup((float)(left + (int)i)), vf_load(lanes)));
            vf_store(&g_covered.y[n + i], centre);
            vi_store((int32_t *)&g_covered.index[n + i],
                     vi_add(vi_dup((int32_t)index), vi_load(steps)));
        }
        left += (int)run;
        g_covered.count = n + run;
        if (g_covered.count == SPAN_BATCH)
            span_test_covered(tri, sd);
    }
}

/* Draws the triangle.  `area` is positive and the box is inside the target. */
static __attribute__((noinline)) void span_triangle(const Vertex *a, const Vertex *b,
                                                    const Vertex *c, float area, int x0, int y0,
                                                    int x1, int y1, float polygon_offset)
{
    const RastPoint pa = rast_to_fixed(a->sx, a->sy), pb = rast_to_fixed(b->sx, b->sy);
    const RastPoint pc = rast_to_fixed(c->sx, c->sy);
    SpanTriangle tri;
    SpanDepth sd;
    SpanEdge edges[3];
    unsigned i;
    int y;

    if (g_state.enabled_flags & ZZ9K_MGL_STATE_SCISSOR_TEST) {
        const int left = g_state.scissor_x;
        const int top = (int32_t)g_buffers.height - g_state.scissor_y - g_state.scissor_h;

        if (x0 < left) x0 = left;
        if (y0 < top) y0 = top;
        if (x1 >= left + g_state.scissor_w) x1 = left + g_state.scissor_w - 1;
        if (y1 >= top + g_state.scissor_h) y1 = top + g_state.scissor_h - 1;
        if (x0 > x1 || y0 > y1)
            return;
    }
    tri.v[0] = a;
    tri.v[1] = b;
    tri.v[2] = c;
    tri.area = area;
    tri.ready = 0;
    g_batch.count = g_covered.count = 0U;
    span_depth_setup(&sd, polygon_offset);
    span_edge_setup(&edges[0], pb, pc, y0);
    span_edge_setup(&edges[1], pc, pa, y0);
    span_edge_setup(&edges[2], pa, pb, y0);
    for (y = y0; y <= y1; ++y) {
        int left = x0, right = x1;

        raster_progress((uint32_t)(x1 - x0 + 1));
        for (i = 0U; i < 3U; ++i)
            span_edge_bound(&edges[i], y, &left, &right);
        if (g_stipple) {
            const uint32_t stipple = stipple_row(y);

            for (; left <= right; ++left)
                if (stipple_keeps(left, stipple))
                    span_cover(&tri, &sd, y, left, left);
        } else {
            span_cover(&tri, &sd, y, left, right);
        }
    }
    if (g_covered.count)
        span_test_covered(&tri, &sd);
    if (g_batch.count)
        span_flush(&tri);
}
