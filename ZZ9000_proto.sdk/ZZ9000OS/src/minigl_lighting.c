/* Fixed-function MiniGL vertex lighting. */
#include "minigl_lighting.h"
#include "mw_state.h"

#include <math.h>
#include <stddef.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define GL_FRONT 0x0404U
#define GL_BACK 0x0405U
#define GL_FRONT_AND_BACK 0x0408U
#define GL_AMBIENT 0x1200U
#define GL_DIFFUSE 0x1201U
#define GL_SPECULAR 0x1202U
#define GL_EMISSION 0x1600U
#define GL_AMBIENT_AND_DIFFUSE 0x1602U

#define LIGHT_COUNT 8U
#define COLOR_SCALE (1.0f / 255.0f)

typedef struct Material {
    float ambient[4];
    float diffuse[4];
    float specular[4];
    float emission[4];
    float shininess;
} Material;

typedef struct Light {
    uint32_t enabled;
    float position[4];
    float ambient[4];
    float diffuse[4];
    float specular[4];
    float spot_direction[3];
    float spot_exponent;
    float spot_cutoff;
    float attenuation[3];
} Light;

typedef struct LightingState {
    uint32_t flags;
    uint16_t color_material_face;
    uint16_t color_material_mode;
    float global_ambient[4];
    Material material[2];
    Light light[LIGHT_COUNT];
    float modelview[16];
    float normal_matrix[9];
    float normal_rescale;
    uint8_t modelview_valid;
} LightingState;
typedef char LightingStatePacketPrefix[(offsetof(LightingState, modelview) == 960U) ? 1 : -1];

static LightingState g_lighting;

/* The per-draw state sync calls minigl_lighting_configure_wire_v9 with the
 * same mw_state between draws.  cache_source/cache_input record what the
 * lighting state was last built from; the pointer identity keeps distinct
 * contexts apart even when their bytes match, and every other writer of
 * g_lighting (reset, configure, another context's wire_v9 configure, which
 * overwrites this entry) invalidates or replaces the entry.  A full-struct
 * memcmp can only produce extra runs, never a missed one: configure reads
 * a subset of the compared bytes. */
static const mw_state *g_wire_cache_source;
static mw_state g_wire_cache_input;
static uint8_t g_wire_cache_valid;

/* Light positions, directions and spot cones depend on state, not vertices. */
typedef struct LightCache {
    float position[3];
    float direction[3];
    float spot_direction[3];
    float spot_cosine;
    uint8_t direction_valid;
    uint8_t spot_valid;
    uint8_t specular_mask;
} LightCache;
static LightCache g_light_cache[LIGHT_COUNT];
static uint8_t g_light_specular_mask;

/* Wire v9 lights are evaluated four at a time. The host tests run the same
 * code on plain floats. */
#if defined(__ARM_NEON)
typedef float32x4_t v4f;
typedef uint32x4_t v4m;
static inline v4f v4_load(const float *p) { return vld1q_f32(p); }
static inline v4f v4_dup(float a) { return vdupq_n_f32(a); }
static inline v4f v4_add(v4f a, v4f b) { return vaddq_f32(a, b); }
static inline v4f v4_mul(v4f a, v4f b) { return vmulq_f32(a, b); }
static inline v4f v4_mla(v4f a, v4f b, v4f c) { return vmlaq_f32(a, b, c); }
static inline v4f v4_mls(v4f a, v4f b, v4f c) { return vmlsq_f32(a, b, c); }
static inline v4f v4_max(v4f a, v4f b) { return vmaxq_f32(a, b); }
static inline v4f v4_min(v4f a, v4f b) { return vminq_f32(a, b); }
/* GCC compares vcgtq_f32 lanes one by one in the VFP without unsafe math
 * flags, and the transfers stall the Cortex-A9. The sign of a difference
 * stays in the NEON unit. */
static inline v4m v4_gt(v4f a, v4f b)
{
    return vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_f32(vsubq_f32(b, a)), 31));
}
static inline v4m v4_ge(v4f a, v4f b) { return vmvnq_u32(v4_gt(b, a)); }
static inline v4f v4_select(v4m m, v4f a, v4f b) { return vbslq_f32(m, a, b); }
static inline v4f v4_recip(v4f a)
{
    v4f e = vrecpeq_f32(a);

    e = vmulq_f32(e, vrecpsq_f32(a, e));
    return vmulq_f32(e, vrecpsq_f32(a, e));
}
static inline v4f v4_rsqrt(v4f a)
{
    v4f e = vrsqrteq_f32(a);

    e = vmulq_f32(e, vrsqrtsq_f32(vmulq_f32(a, e), e));
    return vmulq_f32(e, vrsqrtsq_f32(vmulq_f32(a, e), e));
}
/* a + the four vectors at p, each times its lane of k. */
static inline v4f v4_accumulate(v4f a, const float p[4][4], v4f k)
{
    a = vmlaq_lane_f32(a, vld1q_f32(p[0]), vget_low_f32(k), 0);
    a = vmlaq_lane_f32(a, vld1q_f32(p[1]), vget_low_f32(k), 1);
    a = vmlaq_lane_f32(a, vld1q_f32(p[2]), vget_high_f32(k), 0);
    return vmlaq_lane_f32(a, vld1q_f32(p[3]), vget_high_f32(k), 1);
}
static inline v4f v4_with_alpha(v4f rgb, const float *alpha) { return vld1q_lane_f32(alpha, rgb, 3); }
/* Clamped to [0, 1] and packed with the first lane in the top byte. */
static inline uint32_t v4_rgba(v4f a)
{
    v4f clamped = vminq_f32(vmaxq_f32(a, vdupq_n_f32(0.0f)), vdupq_n_f32(1.0f));
    uint32x4_t whole = vcvtq_u32_f32(vmlaq_f32(vdupq_n_f32(0.5f), clamped, vdupq_n_f32(255.0f)));
    uint16x4_t half = vmovn_u32(whole);

    return vget_lane_u32(vreinterpret_u32_u8(vrev32_u8(vmovn_u16(vcombine_u16(half, half)))), 0);
}
static inline void v4_store(float *p, v4f a) { vst1q_f32(p, a); }
#else
static uint32_t rgba(float red, float green, float blue, float alpha);
typedef struct { float f[4]; } v4f;
typedef struct { int m[4]; } v4m;
#define V4_EACH(type, expr) \
    do { type r_; for (int k = 0; k < 4; ++k) r_.V4_FIELD[k] = (expr); return r_; } while (0)
#define V4_FIELD f
static inline v4f v4_load(const float *p) { V4_EACH(v4f, p[k]); }
static inline v4f v4_dup(float a) { V4_EACH(v4f, a); }
static inline v4f v4_add(v4f a, v4f b) { V4_EACH(v4f, a.f[k] + b.f[k]); }
static inline v4f v4_mul(v4f a, v4f b) { V4_EACH(v4f, a.f[k] * b.f[k]); }
static inline v4f v4_mla(v4f a, v4f b, v4f c) { V4_EACH(v4f, a.f[k] + b.f[k] * c.f[k]); }
static inline v4f v4_mls(v4f a, v4f b, v4f c) { V4_EACH(v4f, a.f[k] - b.f[k] * c.f[k]); }
static inline v4f v4_max(v4f a, v4f b) { V4_EACH(v4f, a.f[k] > b.f[k] ? a.f[k] : b.f[k]); }
static inline v4f v4_min(v4f a, v4f b) { V4_EACH(v4f, a.f[k] < b.f[k] ? a.f[k] : b.f[k]); }
static inline v4f v4_select(v4m m, v4f a, v4f b) { V4_EACH(v4f, m.m[k] ? a.f[k] : b.f[k]); }
static inline v4f v4_recip(v4f a) { V4_EACH(v4f, 1.0f / a.f[k]); }
static inline v4f v4_rsqrt(v4f a) { V4_EACH(v4f, 1.0f / sqrtf(a.f[k])); }
#undef V4_FIELD
#define V4_FIELD m
static inline v4m v4_gt(v4f a, v4f b) { V4_EACH(v4m, a.f[k] > b.f[k]); }
static inline v4m v4_ge(v4f a, v4f b) { V4_EACH(v4m, a.f[k] >= b.f[k]); }
#undef V4_FIELD
#undef V4_EACH
static inline v4f v4_accumulate(v4f a, const float p[4][4], v4f k)
{
    for (int lane = 0; lane < 4; ++lane)
        a = v4_mla(a, v4_load(p[lane]), v4_dup(k.f[lane]));
    return a;
}
static inline v4f v4_with_alpha(v4f rgb, const float *alpha) { rgb.f[3] = *alpha; return rgb; }
static inline uint32_t v4_rgba(v4f a) { return rgba(a.f[0], a.f[1], a.f[2], a.f[3]); }
static inline void v4_store(float *p, v4f a) { memcpy(p, a.f, sizeof(a.f)); }
#endif

/* The enabled lights, packed. A directional light has `positional` 0 and
 * attenuation 1, and an unused lane is a directional light without colour.
 * A light without a spot cone has a cosine that every direction passes. */
typedef struct LightBatch {
    float position[3][4], positional[4];
    float attenuation[3][4];
    float ambient[4][4], diffuse[4][4], specular[4][4]; /* RGB of each light */
    float spot_direction[3][4], spot_cosine[4], spot_exponent[4];
    uint8_t has_ambient, has_spot, has_spot_exponent, specular_mask;
} LightBatch;
static LightBatch g_light_batch[LIGHT_COUNT / 4U];
static unsigned g_light_batches;
static unsigned g_whole_shininess[2]; /* 0: not a whole number up to 128 */

static float clamp01(float value)
{
    if (isnan(value) || value <= 0.0f)
        return 0.0f;
    if (value >= 1.0f)
        return 1.0f;
    return value;
}

static uint8_t color_component(float value)
{
    return (uint8_t)(clamp01(value) * 255.0f + 0.5f);
}

static uint32_t rgba(float red, float green, float blue, float alpha)
{
    return ((uint32_t)color_component(red) << 24) |
           ((uint32_t)color_component(green) << 16) |
           ((uint32_t)color_component(blue) << 8) |
           color_component(alpha);
}


static float dot3(const float left[3], const float right[3])
{
    return left[0] * right[0] + left[1] * right[1] + left[2] * right[2];
}

static int normalize3(float value[3])
{
    float length_squared = dot3(value, value);
    float inverse_length;

    if (length_squared <= 0.0f)
        return 0;
    inverse_length = 1.0f / sqrtf(length_squared);
    value[0] *= inverse_length;
    value[1] *= inverse_length;
    value[2] *= inverse_length;
    return 1;
}

static uint8_t rgb_support(const float color[4])
{
    uint32_t bits[3];

    memcpy(bits, color, sizeof(bits));
    return (uint8_t)(((bits[0] << 1) != 0U) | (((bits[1] << 1) != 0U) << 1) |
                     (((bits[2] << 1) != 0U) << 2));
}

/* Packs what the per-vertex evaluation needs from the enabled lights. */
static void batch_lights(void)
{
    unsigned index, lane, n = 0U;

    for (index = 0U; index < LIGHT_COUNT; ++index) {
        const Light *light = &g_lighting.light[index];
        LightBatch *batch;
        unsigned k;

        if (!light->enabled) continue;
        batch = &g_light_batch[n / 4U];
        lane = n++ & 3U;
        if (lane == 0U) {
            memset(batch, 0, sizeof(*batch));
            for (k = 0U; k < 4U; ++k) {
                batch->position[2][k] = 1.0f;
                batch->attenuation[0][k] = 1.0f;
                batch->spot_cosine[k] = -2.0f;
            }
        }
        for (k = 0U; k < 3U; ++k) {
            batch->position[k][lane] = light->position[k];
            batch->ambient[lane][k] = light->ambient[k];
            batch->diffuse[lane][k] = light->diffuse[k];
            batch->specular[lane][k] = light->specular[k];
        }
        batch->has_ambient |= rgb_support(light->ambient);
        batch->specular_mask |= rgb_support(light->specular);
        if (fabsf(light->position[3]) < 1e-30f)
            continue;
        batch->positional[lane] = 1.0f;
        for (k = 0U; k < 3U; ++k)
            batch->attenuation[k][lane] = light->attenuation[k];
        if (light->spot_cutoff < 180.0f) {
            float direction[3] = { light->spot_direction[0], light->spot_direction[1],
                                   light->spot_direction[2] };

            (void)normalize3(direction);
            for (k = 0U; k < 3U; ++k)
                batch->spot_direction[k][lane] = direction[k];
            batch->spot_cosine[lane] = cosf(light->spot_cutoff * 3.14159265358979323846f / 180.0f);
            batch->has_spot = 1U;
            if (light->spot_exponent > 0.0f) {
                batch->spot_exponent[lane] = light->spot_exponent;
                batch->has_spot_exponent = 1U;
            }
        }
    }
    g_light_batches = (n + 3U) / 4U;
    for (index = 0U; index < 2U; ++index) {
        const float shininess = g_lighting.material[index].shininess;

        g_whole_shininess[index] = shininess > 0.0f && shininess <= 128.0f &&
                                   shininess == (float)(unsigned)shininess ? (unsigned)shininess : 0U;
    }
}

static void cache_lights(void)
{
    unsigned index;
    g_light_specular_mask = 0U;
    for (index = 0U; index < LIGHT_COUNT; ++index) {
        const Light *light = &g_lighting.light[index];
        LightCache *cache = &g_light_cache[index];
        memset(cache, 0, sizeof(*cache));
        if (!light->enabled) continue;
        cache->specular_mask = rgb_support(light->specular);
        g_light_specular_mask |= cache->specular_mask;
        if (fabsf(light->position[3]) < 1e-30f) {
            memcpy(cache->direction, light->position, sizeof(cache->direction));
            cache->direction_valid = (uint8_t)normalize3(cache->direction);
        } else {
            cache->position[0] = light->position[0] / light->position[3];
            cache->position[1] = light->position[1] / light->position[3];
            cache->position[2] = light->position[2] / light->position[3];
            if (light->spot_cutoff >= 0.0f && light->spot_cutoff <= 90.0f) {
                memcpy(cache->spot_direction, light->spot_direction,
                       sizeof(cache->spot_direction));
                cache->spot_valid = (uint8_t)normalize3(cache->spot_direction);
                if (cache->spot_valid)
                    cache->spot_cosine = cosf(light->spot_cutoff * 0.01745329251994329577f);
            }
        }
    }
    batch_lights();
}

static void identity_normal_matrix(void)
{
    memset(g_lighting.normal_matrix, 0, sizeof(g_lighting.normal_matrix));
    g_lighting.normal_matrix[0] = 1.0f;
    g_lighting.normal_matrix[4] = 1.0f;
    g_lighting.normal_matrix[8] = 1.0f;
    g_lighting.normal_rescale = 1.0f;
}

static void cache_normal_matrix(const float matrix[16])
{
    float a = matrix[0], b = matrix[4], c = matrix[8];
    float d = matrix[1], e = matrix[5], f = matrix[9];
    float g = matrix[2], h = matrix[6], i = matrix[10];
    float determinant = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    float inverse_determinant;
    float scale_squared;

    if (fabsf(determinant) < 1.0e-20f) {
        identity_normal_matrix();
        return;
    }

    inverse_determinant = 1.0f / determinant;
    g_lighting.normal_matrix[0] = (e * i - f * h) * inverse_determinant;
    g_lighting.normal_matrix[1] = (f * g - d * i) * inverse_determinant;
    g_lighting.normal_matrix[2] = (d * h - e * g) * inverse_determinant;
    g_lighting.normal_matrix[3] = (c * h - b * i) * inverse_determinant;
    g_lighting.normal_matrix[4] = (a * i - c * g) * inverse_determinant;
    g_lighting.normal_matrix[5] = (b * g - a * h) * inverse_determinant;
    g_lighting.normal_matrix[6] = (b * f - c * e) * inverse_determinant;
    g_lighting.normal_matrix[7] = (c * d - a * f) * inverse_determinant;
    g_lighting.normal_matrix[8] = (a * e - b * d) * inverse_determinant;

    scale_squared = a * a + d * d + g * g;
    g_lighting.normal_rescale = scale_squared > 0.0f ? sqrtf(scale_squared) : 1.0f;
}

void minigl_lighting_reset(void)
{
    static const float identity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };

    memset(&g_lighting, 0, sizeof(g_lighting));
    g_wire_cache_valid = 0U;
    memcpy(g_lighting.modelview, identity, sizeof(identity));
    identity_normal_matrix();
    g_lighting.modelview_valid = 1U;
    /* OpenGL light defaults: constant attenuation 1.0 (no falloff) and an
     * omnidirectional 180-degree spot with a +Z direction. Zero attenuation
     * would make a point light's denominator 0, skipping the light. */
    for (unsigned i = 0U; i < LIGHT_COUNT; ++i) {
        g_lighting.light[i].attenuation[0] = 1.0f;
        g_lighting.light[i].spot_cutoff = 180.0f;
        g_lighting.light[i].spot_direction[2] = 1.0f;
    }
    cache_lights();
}

int minigl_lighting_enabled(void)
{
    return (g_lighting.flags & ZZ9K_MGL_LIGHTING_ENABLED) != 0U;
}

int minigl_lighting_configure(const ZZ9KMiniGLPacketLighting *packet)
{
    if (!packet)
        return 0;

    memcpy(&g_lighting.flags, &packet->flags, sizeof(*packet));
    g_wire_cache_valid = 0U;
    cache_lights();
    return 1;
}

void minigl_lighting_modelview(const float modelview[16])
{
    if (!modelview)
        return;
    if (g_lighting.modelview_valid &&
        memcmp(g_lighting.modelview, modelview, sizeof(g_lighting.modelview)) == 0)
        return;

    memcpy(g_lighting.modelview, modelview, sizeof(g_lighting.modelview));
    cache_normal_matrix(g_lighting.modelview);
    g_lighting.modelview_valid = 1U;
}

static void transformed_normal(const float object_normal[3], float normal[3])
{
    const float *matrix = g_lighting.normal_matrix;

    normal[0] = matrix[0] * object_normal[0] + matrix[1] * object_normal[1] +
                matrix[2] * object_normal[2];
    normal[1] = matrix[3] * object_normal[0] + matrix[4] * object_normal[1] +
                matrix[5] * object_normal[2];
    normal[2] = matrix[6] * object_normal[0] + matrix[7] * object_normal[1] +
                matrix[8] * object_normal[2];
    if (g_lighting.flags & ZZ9K_MGL_LIGHTING_NORMALIZE)
        (void)normalize3(normal);
    else if (g_lighting.flags & ZZ9K_MGL_LIGHTING_RESCALE_NORMAL) {
        normal[0] *= g_lighting.normal_rescale;
        normal[1] *= g_lighting.normal_rescale;
        normal[2] *= g_lighting.normal_rescale;
    }
}

static int color_material_applies(unsigned side)
{
    uint16_t face = g_lighting.color_material_face;

    return face == GL_FRONT_AND_BACK ||
           (side == 0U && face == GL_FRONT) ||
           (side == 1U && face == GL_BACK);
}

static void apply_color_material(Material *material, unsigned side, const float color[4])
{
    if (!(g_lighting.flags & ZZ9K_MGL_LIGHTING_COLOR_MATERIAL) ||
        !color_material_applies(side))
        return;

    switch (g_lighting.color_material_mode) {
    case GL_AMBIENT:
        memcpy(material->ambient, color, sizeof(material->ambient));
        break;
    case GL_DIFFUSE:
        memcpy(material->diffuse, color, sizeof(material->diffuse));
        break;
    case GL_AMBIENT_AND_DIFFUSE:
        memcpy(material->ambient, color, sizeof(material->ambient));
        memcpy(material->diffuse, color, sizeof(material->diffuse));
        break;
    case GL_SPECULAR:
        memcpy(material->specular, color, sizeof(material->specular));
        break;
    case GL_EMISSION:
        memcpy(material->emission, color, sizeof(material->emission));
        break;
    default:
        break;
    }
}

static float spotlight_factor(const Light *light, const LightCache *cache,
                              const float direction_to_light[3])
{
    float cosine;
    if (light->spot_cutoff >= 180.0f) return 1.0f;
    if (!cache->spot_valid) return 0.0f;
    cosine = -(direction_to_light[0] * cache->spot_direction[0] +
               direction_to_light[1] * cache->spot_direction[1] +
               direction_to_light[2] * cache->spot_direction[2]);
    if (cosine < cache->spot_cosine) return 0.0f;
    return light->spot_exponent > 0.0f ? powf(clamp01(cosine), light->spot_exponent) : 1.0f;
}

static void shade_face(const float eye_position[3], const float normal[3], const Material *base,
                       unsigned side, const float color[4], float result[4])
{
    Material material = *base;
    float view[3] = { 0.0f, 0.0f, 1.0f };
    uint8_t specular_mask;
    unsigned index;

    apply_color_material(&material, side, color);
    result[0] = material.emission[0] + material.ambient[0] * g_lighting.global_ambient[0];
    result[1] = material.emission[1] + material.ambient[1] * g_lighting.global_ambient[1];
    result[2] = material.emission[2] + material.ambient[2] * g_lighting.global_ambient[2];
    result[3] = material.diffuse[3];

    specular_mask = rgb_support(material.specular);
    if ((specular_mask & g_light_specular_mask) &&
        (g_lighting.flags & ZZ9K_MGL_LIGHTING_LOCAL_VIEWER)) {
        view[0] = -eye_position[0];
        view[1] = -eye_position[1];
        view[2] = -eye_position[2];
        if (!normalize3(view)) {
            view[0] = 0.0f;
            view[1] = 0.0f;
            view[2] = 1.0f;
        }
    }

    for (index = 0; index < LIGHT_COUNT; ++index) {
        const Light *light = &g_lighting.light[index];
        const LightCache *cache = &g_light_cache[index];
        float direction[3];
        float attenuation = 1.0f;
        float diffuse;

        if (!light->enabled)
            continue;
        if (fabsf(light->position[3]) >= 1e-30f) {
            float distance;
            float denominator;

            direction[0] = cache->position[0] - eye_position[0];
            direction[1] = cache->position[1] - eye_position[1];
            direction[2] = cache->position[2] - eye_position[2];
            distance = sqrtf(dot3(direction, direction));
            if (distance <= 0.0f)
                continue;
            direction[0] /= distance;
            direction[1] /= distance;
            direction[2] /= distance;
            denominator = light->attenuation[0] + light->attenuation[1] * distance +
                          light->attenuation[2] * distance * distance;
            attenuation = denominator > 0.0f ? 1.0f / denominator : 0.0f;
            attenuation *= spotlight_factor(light, cache, direction);
        } else {
            if (!cache->direction_valid) continue;
            memcpy(direction, cache->direction, sizeof(direction));
        }
        if (attenuation <= 0.0f)
            continue;

        result[0] += attenuation * light->ambient[0] * material.ambient[0];
        result[1] += attenuation * light->ambient[1] * material.ambient[1];
        result[2] += attenuation * light->ambient[2] * material.ambient[2];

        diffuse = dot3(normal, direction);
        if (diffuse > 0.0f) {
            float specular = 0.0f;

            result[0] += attenuation * diffuse * light->diffuse[0] * material.diffuse[0];
            result[1] += attenuation * diffuse * light->diffuse[1] * material.diffuse[1];
            result[2] += attenuation * diffuse * light->diffuse[2] * material.diffuse[2];
            /* Disjoint RGB specular channels cannot contribute. Color material
             * has already been applied before computing the material mask. */
            if (specular_mask & cache->specular_mask) {
                float half_vector[3] = {
                    direction[0] + view[0], direction[1] + view[1], direction[2] + view[2]
                };
                if (normalize3(half_vector)) {
                    specular = dot3(normal, half_vector);
                    if (specular > 0.0f)
                        specular = powf(specular, material.shininess);
                    else
                        specular = 0.0f;
                }
                result[0] += attenuation * specular * light->specular[0] * material.specular[0];
                result[1] += attenuation * specular * light->specular[1] * material.specular[1];
                result[2] += attenuation * specular * light->specular[2] * material.specular[2];
            }
        }
    }
}

void minigl_lighting_shade(const float eye_position[4], const float object_normal[3],
                           uint32_t incoming, uint32_t *front, uint32_t *back)
{
    float color[4] = {
        (float)((incoming >> 24) & 0xffU) * COLOR_SCALE,
        (float)((incoming >> 16) & 0xffU) * COLOR_SCALE,
        (float)((incoming >> 8) & 0xffU) * COLOR_SCALE,
        (float)(incoming & 0xffU) * COLOR_SCALE
    };
    float normal[3];
    float cartesian_position[3];
    const float *position = eye_position;
    float front_result[4];
    float back_result[4];

    if (!(g_lighting.flags & ZZ9K_MGL_LIGHTING_ENABLED) || !eye_position || !object_normal) {
        if (front)
            *front = incoming;
        if (back)
            *back = incoming;
        return;
    }

    if (eye_position[3] != 0.0f && eye_position[3] != 1.0f) {
        cartesian_position[0] = eye_position[0] / eye_position[3];
        cartesian_position[1] = eye_position[1] / eye_position[3];
        cartesian_position[2] = eye_position[2] / eye_position[3];
        position = cartesian_position;
    }
    transformed_normal(object_normal, normal);
    shade_face(position, normal, &g_lighting.material[0], 0U, color, front_result);
    if (g_lighting.flags & ZZ9K_MGL_LIGHTING_TWO_SIDE) {
        normal[0] = -normal[0];
        normal[1] = -normal[1];
        normal[2] = -normal[2];
        shade_face(position, normal, &g_lighting.material[1], 1U, color, back_result);
    } else {
        memcpy(back_result, front_result, sizeof(back_result));
    }

    if (front)
        *front = rgba(front_result[0], front_result[1], front_result[2], front_result[3]);
    if (back)
        *back = rgba(back_result[0], back_result[1], back_result[2], back_result[3]);
}

/* base ^ exponent for bases in [0, 1]. A whole exponent, the usual case,
 * takes at most 14 multiplications instead of four powf calls. */
static inline v4f v4_pow(v4f base, float exponent, unsigned n)
{
    float lane[4];

    if (n) {
        v4f result;

        for (; !(n & 1U); n >>= 1U)
            base = v4_mul(base, base);
        result = base;
        while (n >>= 1U) {
            base = v4_mul(base, base);
            if (n & 1U) result = v4_mul(result, base);
        }
        return result;
    }
    v4_store(lane, base);
    for (unsigned k = 0U; k < 4U; ++k)
        lane[k] = lane[k] > 0.0f ? powf(lane[k], exponent) : 0.0f;
    return v4_load(lane);
}

/* The packed colour of one face. `separate`, when not NULL, receives the
 * highlights, which are otherwise part of the colour. */
static uint32_t lit_color_eval(const LightingState *s, const float eye[3], const float normal[3],
                               const float vtx_color[4], int back, uint32_t *separate)
{
    const Material *mat = &s->material[back ? 1 : 0];
    const float *m_ambient = mat->ambient, *m_diffuse = mat->diffuse;
    const float *m_specular = mat->specular, *m_emission = mat->emission;
    const v4f zero = v4_dup(0.0f), tiny = v4_dup(1e-36f);
    const v4f nx = v4_dup(normal[0]), ny = v4_dup(normal[1]), nz = v4_dup(normal[2]);
    const v4f ex = v4_dup(eye[0]), ey = v4_dup(eye[1]), ez = v4_dup(eye[2]);
    v4f ambient = v4_load(s->global_ambient), diffuse = zero, specular = zero, color;
    float viewer[3] = { 0.0f, 0.0f, 1.0f };
    static const float no_alpha = 0.0f;
    uint8_t specular_mask;
    unsigned i, k;

    if ((s->flags & ZZ9K_MGL_LIGHTING_COLOR_MATERIAL) &&
        (s->color_material_face == GL_FRONT_AND_BACK ||
         s->color_material_face == (back ? GL_BACK : GL_FRONT))) {
        switch (s->color_material_mode) {
        case GL_AMBIENT: m_ambient = vtx_color; break;
        case GL_DIFFUSE: m_diffuse = vtx_color; break;
        case GL_SPECULAR: m_specular = vtx_color; break;
        case GL_EMISSION: m_emission = vtx_color; break;
        default: m_ambient = m_diffuse = vtx_color; break; /* GL_AMBIENT_AND_DIFFUSE */
        }
    }

    specular_mask = rgb_support(m_specular) & g_light_specular_mask;
    if (specular_mask && (s->flags & ZZ9K_MGL_LIGHTING_LOCAL_VIEWER)) {
        float length = sqrtf(dot3(eye, eye));

        if (length > 1e-20f) {
            float inverse = -1.0f / length;

            viewer[0] = eye[0] * inverse;
            viewer[1] = eye[1] * inverse;
            viewer[2] = eye[2] * inverse;
        }
    }

    for (i = 0U; i < g_light_batches; ++i) {
        const LightBatch *batch = &g_light_batch[i];
        const v4f positional = v4_load(batch->positional);
        v4f lx = v4_mls(v4_load(batch->position[0]), positional, ex);
        v4f ly = v4_mls(v4_load(batch->position[1]), positional, ey);
        v4f lz = v4_mls(v4_load(batch->position[2]), positional, ez);
        v4f square = v4_mla(v4_mla(v4_mul(lx, lx), ly, ly), lz, lz);
        const v4m apart = v4_gt(square, tiny);
        v4f inverse = v4_select(apart, v4_rsqrt(square), zero);
        const v4f distance = v4_mul(square, inverse);
        v4f scale, facing;

        lx = v4_mul(lx, inverse);
        ly = v4_mul(ly, inverse);
        lz = v4_select(apart, v4_mul(lz, inverse), v4_dup(1.0f));
        scale = v4_mla(v4_load(batch->attenuation[1]), distance, v4_load(batch->attenuation[2]));
        scale = v4_mla(v4_load(batch->attenuation[0]), distance, scale);
        scale = v4_recip(v4_max(scale, v4_dup(1e-20f)));
        if (batch->has_spot) {
            v4f cone = v4_mls(zero, lx, v4_load(batch->spot_direction[0]));

            cone = v4_mls(cone, ly, v4_load(batch->spot_direction[1]));
            cone = v4_mls(cone, lz, v4_load(batch->spot_direction[2]));
            scale = v4_select(v4_ge(cone, v4_load(batch->spot_cosine)), scale, zero);
            if (batch->has_spot_exponent) {
                float lane[4], factor[4];

                v4_store(lane, cone);
                for (k = 0U; k < 4U; ++k)
                    factor[k] = batch->spot_exponent[k] <= 0.0f ? 1.0f :
                                lane[k] > 0.0f ? powf(lane[k], batch->spot_exponent[k]) : 0.0f;
                scale = v4_mul(scale, v4_load(factor));
            }
        }
        if (batch->has_ambient)
            ambient = v4_accumulate(ambient, (const float (*)[4])batch->ambient, scale);

        facing = v4_max(v4_mla(v4_mla(v4_mul(nx, lx), ny, ly), nz, lz), zero);
        diffuse = v4_accumulate(diffuse, (const float (*)[4])batch->diffuse, v4_mul(scale, facing));

        /* A highlight in a channel that the light or the material lacks
         * adds nothing. */
        if (specular_mask & batch->specular_mask) {
            const v4f hx = v4_add(lx, v4_dup(viewer[0]));
            const v4f hy = v4_add(ly, v4_dup(viewer[1]));
            const v4f hz = v4_add(lz, v4_dup(viewer[2]));
            const v4m lit = v4_gt(facing, zero);
            v4f shine;

            square = v4_mla(v4_mla(v4_mul(hx, hx), hy, hy), hz, hz);
            inverse = v4_select(v4_gt(square, tiny), v4_rsqrt(square), zero);
            shine = v4_mul(v4_mla(v4_mla(v4_mul(nx, hx), ny, hy), nz, hz), inverse);
            shine = mat->shininess <= 0.0f ? v4_dup(1.0f) :
                    v4_pow(v4_max(shine, zero), mat->shininess, g_whole_shininess[back ? 1 : 0]);
            /* A normal longer than 1 can overflow the power. Infinity times
             * the black of an unused lane would spoil the other lights. */
            shine = v4_min(shine, v4_dup(1e15f));
            shine = v4_select(lit, v4_mul(scale, shine), zero);
            specular = v4_accumulate(specular, (const float (*)[4])batch->specular, shine);
        }
    }

    color = v4_mla(v4_load(m_emission), ambient, v4_load(m_ambient));
    color = v4_mla(color, diffuse, v4_load(m_diffuse));
    if (specular_mask)
        specular = v4_mul(specular, v4_load(m_specular));
    if (separate)
        *separate = v4_rgba(v4_with_alpha(specular, &no_alpha));
    else
        color = v4_add(color, specular);
    return v4_rgba(v4_with_alpha(color, &m_diffuse[3]));
}

void minigl_lighting_configure_wire_v9(const struct mw_state *s)
{
    if (!s) return;
    if (g_wire_cache_valid && s == g_wire_cache_source &&
        memcmp(s, &g_wire_cache_input, sizeof(g_wire_cache_input)) == 0)
        return;   /* g_lighting was last built from exactly these bytes */
    g_wire_cache_source = s;
    memcpy(&g_wire_cache_input, s, sizeof(g_wire_cache_input));
    g_wire_cache_valid = 1U;
    uint32_t flags = 0;
    if (s->lighting_enabled) flags |= ZZ9K_MGL_LIGHTING_ENABLED;
    if (s->normalize_enabled) flags |= ZZ9K_MGL_LIGHTING_NORMALIZE;
    if (s->color_material_enabled) flags |= ZZ9K_MGL_LIGHTING_COLOR_MATERIAL;
    if (s->light_model_two_side) flags |= ZZ9K_MGL_LIGHTING_TWO_SIDE;
    if (s->light_model_local_viewer) flags |= ZZ9K_MGL_LIGHTING_LOCAL_VIEWER;
    if (s->separate_specular) flags |= ZZ9K_MGL_LIGHTING_SEPARATE_SPECULAR;

    g_lighting.flags = flags;
    g_lighting.color_material_face = (uint16_t)s->color_material_face;
    g_lighting.color_material_mode = (uint16_t)s->color_material_mode;
    memcpy(g_lighting.global_ambient, s->light_model_ambient, sizeof(g_lighting.global_ambient));

    for (unsigned face = 0; face < 2; ++face) {
        const mw_material_param *m = &s->materials[face];
        Material *dm = &g_lighting.material[face];
        memcpy(dm->ambient, m->ambient, sizeof(dm->ambient));
        memcpy(dm->diffuse, m->diffuse, sizeof(dm->diffuse));
        memcpy(dm->specular, m->specular, sizeof(dm->specular));
        memcpy(dm->emission, m->emission, sizeof(dm->emission));
        dm->shininess = m->shininess;
    }

    for (unsigned i = 0; i < LIGHT_COUNT; ++i) {
        const mw_light_param *l = &s->lights[i];
        Light *dl = &g_lighting.light[i];
        dl->enabled = l->enabled;
        memcpy(dl->position, l->position, sizeof(dl->position));
        memcpy(dl->ambient, l->ambient, sizeof(dl->ambient));
        memcpy(dl->diffuse, l->diffuse, sizeof(dl->diffuse));
        memcpy(dl->specular, l->specular, sizeof(dl->specular));
        memcpy(dl->spot_direction, l->spot_direction, sizeof(dl->spot_direction));
        dl->spot_exponent = l->spot_exponent;
        dl->spot_cutoff = l->spot_cutoff;
        dl->attenuation[0] = l->constant;
        dl->attenuation[1] = l->linear;
        dl->attenuation[2] = l->quadratic;
    }

    cache_lights();
    minigl_lighting_modelview(s->modelview);
}

void minigl_lighting_shade_wire_v9_separate(const float eye_position[4], const float normal_eye[3],
                                            const float color[4], uint32_t *front, uint32_t *back,
                                            uint32_t *front_specular, uint32_t *back_specular)
{
    float normal[3] = { normal_eye[0], normal_eye[1], normal_eye[2] };
    float cartesian[3];
    const float *eye = eye_position;
    int separate = (g_lighting.flags & ZZ9K_MGL_LIGHTING_SEPARATE_SPECULAR) != 0U &&
                   front_specular != NULL;
    uint32_t front_color, back_color, front_spec = 0U, back_spec = 0U;
    if (g_lighting.flags & ZZ9K_MGL_LIGHTING_NORMALIZE) {
        normalize3(normal);
    }
    /* Positional lights and the local viewer use Cartesian distances.
     * Projection and texgen still receive the original homogeneous vertex. */
    if (eye_position[3] != 1.0f && eye_position[3] != 0.0f) {
        for (unsigned i = 0; i < 3U; ++i)
            cartesian[i] = eye_position[i] / eye_position[3];
        eye = cartesian;
    }
    front_color = lit_color_eval(&g_lighting, eye, normal, color, 0, separate ? &front_spec : NULL);
    if (g_lighting.flags & ZZ9K_MGL_LIGHTING_TWO_SIDE) {
        float back_normal[3] = { -normal[0], -normal[1], -normal[2] };
        back_color = lit_color_eval(&g_lighting, eye, back_normal, color, 1,
                                    separate ? &back_spec : NULL);
    } else {
        back_color = front_color;
        back_spec = front_spec;
    }
    if (front) *front = front_color;
    if (back)  *back  = back_color;
    if (front_specular)
        *front_specular = front_spec;
    if (back_specular)
        *back_specular = back_spec;
}

void minigl_lighting_shade_wire_v9(const float eye_position[4], const float normal_eye[3],
                                   const float color[4], uint32_t *front, uint32_t *back)
{
    minigl_lighting_shade_wire_v9_separate(eye_position, normal_eye, color, front, back,
                                           NULL, NULL);
}
