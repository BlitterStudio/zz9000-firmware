/* ZZ9000 ARM Software 3D Rasterizer & Pipeline. */
#include "minigl_raster.h"
#include "minigl_present.h"
#include "minigl_lighting.h"
#include "minigl_platform.h"
#include "mw_types.h"
#include "mw_state.h"
#include "mw_draw.h"
#include "mw_texture.h"
#include "minigl_profile.h"
#include "rix_cmd.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

/* Texture units the CPU rasterizer can sample (GL 1.3 phase 1).  The legacy
 * fast paths know units 0 and 1 only: LEGACY_TMU. */
#define MAX_TMU 6U
#define LEGACY_TMU 2U
#define MAX_TEXTURES ZZ9K_MINIGL_MAX_TEXTURES
#define VERTEX_CACHE_SIZE 128U
#define MATRIX_STACK_DEPTH 32U
#define RAST_SUBPIX_SHIFT 8
#define RAST_SUBPIX_ONE   (1 << RAST_SUBPIX_SHIFT)
#define RAST_SUBPIX_HALF  (RAST_SUBPIX_ONE / 2)
#define RASTER_SCREEN_COORD_LIMIT ((INT_MAX / 2 - RAST_SUBPIX_ONE) / RAST_SUBPIX_ONE)
#define CLIP_MAX_VERTICES 32U

#define GL_POINTS 0x0000U
#define GL_LINES 0x0001U
#define GL_LINE_LOOP 0x0002U
#define GL_LINE_STRIP 0x0003U
#define GL_TRIANGLES 0x0004U
#define GL_TRIANGLE_STRIP 0x0005U
#define GL_TRIANGLE_FAN 0x0006U
#define GL_QUADS 0x0007U
#define GL_QUAD_STRIP 0x0008U
#define GL_POLYGON 0x0009U
#define GL_TEXTURE_2D 0x0de1U
#define GL_MODULATE 0x2100U
#define GL_DECAL 0x2101U
#define GL_REPLACE 0x1e01U
#define GL_ADD 0x0104U
#define GL_TEXTURE_ENV_BLEND 0x0be2U
#define GL_NEAREST 0x2600U
#define GL_LINEAR 0x2601U
#define GL_NEAREST_MIPMAP_NEAREST 0x2700U
#define GL_LINEAR_MIPMAP_NEAREST 0x2701U
#define GL_NEAREST_MIPMAP_LINEAR 0x2702U
#define GL_LINEAR_MIPMAP_LINEAR 0x2703U
#define GL_EXP 0x0800U
#define GL_EXP2 0x0801U
#define GL_REPEAT 0x2901U
#define GL_CLAMP 0x2900U
#define GL_CLAMP_TO_EDGE 0x812fU
#define GL_FRONT 0x0404U
#define GL_BACK 0x0405U
#define GL_FRONT_AND_BACK 0x0408U
#define GL_CCW 0x0901U
#define GL_FLAT 0x1d00U
#define GL_POINT 0x1b00U
#define GL_LINE 0x1b01U
#define GL_FILL 0x1b02U
#define GL_NEVER 0x0200U
#define GL_LESS 0x0201U
#define GL_EQUAL 0x0202U
#define GL_LEQUAL 0x0203U
#define GL_GREATER 0x0204U
#define GL_NOTEQUAL 0x0205U
#define GL_GEQUAL 0x0206U
#define GL_ALWAYS 0x0207U
#define GL_ZERO 0U
#define GL_ONE 1U
#define GL_SRC_COLOR 0x0300U
#define GL_ONE_MINUS_SRC_COLOR 0x0301U
#define GL_SRC_ALPHA 0x0302U
#define GL_ONE_MINUS_SRC_ALPHA 0x0303U
#define GL_DST_ALPHA 0x0304U
#define GL_ONE_MINUS_DST_ALPHA 0x0305U
#define GL_DST_COLOR 0x0306U
#define GL_ONE_MINUS_DST_COLOR 0x0307U
#define GL_SRC_ALPHA_SATURATE 0x0308U
#define GL_FUNC_ADD 0x8006U
#define GL_MIN 0x8007U
#define GL_MAX 0x8008U
#define GL_FUNC_SUBTRACT 0x800aU
#define GL_FUNC_REVERSE_SUBTRACT 0x800bU
#define GL_COLOR_BUFFER_BIT 0x00004000U
#ifndef ZZ9K_MGL_TEX_INTERNAL_RGB
#define ZZ9K_MGL_TEX_INTERNAL_RGB 0x8000U
#define ZZ9K_MGL_TEX_STORAGE_MASK 0x7fffU
#endif
#define GL_DEPTH_BUFFER_BIT 0x00000100U
#define GL_STENCIL_BUFFER_BIT 0x00000400U

#define RASTER_ERR_MEMORY 1U
#define RASTER_ERR_STATE 2U
#define RASTER_ERR_TEXTURE 4U
#define RASTER_ERR_VERTEX 8U
#define RASTER_ERR_MATRIX 16U
#define RASTER_ERR_REQUIRED_HARDWARE 32U

typedef struct TextureLevel {
    uint32_t offset;
    uint32_t size;
    uint16_t width;
    uint16_t height;
    uint16_t depth; /* slices of a 3D level, 1 otherwise */
    uint16_t format;
    uint16_t internal_format;
    uint8_t internal_rgb;
    uint8_t klass; /* ZZ9K_MGL_TEXCLASS_* */
    uint8_t framebuffer;
    struct TextureLevel *next;
} TextureLevel;

/* One texture name, or one face of a cube-map name: a cube map is six
 * entries with the same id and faces 0..5 (+X -X +Y -Y +Z -Z).  Sampler state
 * is kept on every entry.  A 3D texture is one entry whose levels hold their
 * slices one after another; only the extended path samples it. */
typedef struct Texture {
    uint32_t id;
    TextureLevel levels[ZZ9K_MINIGL_MAX_MIP_LEVELS];
    uint16_t min_filter;
    uint16_t mag_filter;
    uint16_t wrap_s;
    uint16_t wrap_t;
    uint16_t wrap_r;
    uint8_t valid;
    uint8_t complete;
    uint8_t last_level;
    uint8_t face;
    uint8_t cube;
    uint8_t volume;
    uint8_t border_nonzero;
    uint32_t base_level;
    uint32_t max_level;
    float min_lod;
    float max_lod;
    float max_aniso;
    uint32_t border_color;
} Texture;

typedef struct Vertex {
    union {
        struct { float x, y, z, w; };
        float clip[4];
    };
    /* Pre-projection scratch.  project() writes inv_w/sx/sy/sz from the clip
     * coordinates; until then no stage reads them.  A wire-v9 draw with user
     * clip planes enabled (g_user_clip_mask != 0) parks the homogeneous eye
     * position here so clipping crossings interpolate it without growing
     * Vertex.  With no planes enabled nothing writes or reads eye. */
    union {
        struct {
            float inv_w;
            float sx;
            float sy;
            float sz;
        };
        float eye[4];
    };
    float u0;
    float v0;
    float q0;
    float u1;
    float v1;
    float q1;
    float fog_coord;
    uint32_t color;
    uint32_t front_color;
    uint32_t back_color;
    uint32_t flat_color;
    /* Extended texturing (g_ext.active only): R of units 0 and 1 and S,T,R,Q of
     * units 2..5.  Never read or written otherwise.  The secondary colour
     * below is also set while collecting a draw for RasterIX (g_rix_secondary). */
    float r0;
    float r1;
    float tcx[4][4];
    uint32_t spec;
    uint32_t front_spec;
    uint32_t back_spec;
    uint32_t flat_spec;
} Vertex;

/* Unit-0 cube draws collected for RasterIX.  Defined before every other
 * global so these 45 KB come last in .bss and the per-draw globals below stay
 * next to the ones they always sat beside. */
#define CUBE_VERT_MAX 8U
#define CUBE_POLY_MAX 16U

typedef struct CubeVert {
    Vertex v;
    float d[3];
} CubeVert;

typedef struct CubePoly {
    CubeVert v[CUBE_VERT_MAX];
    unsigned n;
} CubePoly;

static CubePoly g_cube_poly[CUBE_POLY_MAX];
static CubePoly g_cube_next[CUBE_POLY_MAX];
/* Set while a unit-0 cube draw is collected.  Vertex r0 then holds the
 * post-matrix direction, and triangles are emitted per face. */
static int g_cube_rix;
/* Set while a cube draw is only checked: nothing is recorded (cube_draw_dry). */
static int g_cube_dry;

/* TextureLevel links and the bound sampler pointers point into this object.
 * Switch the pointer, never copy or rebuild the tables. The backend owns the
 * page map, ring, fences and the target's current hardware representation. */
struct MiniGLRasterContext {
    MiniGLRixBackend rix;
    MiniGLRixPlatform platform;
    int platform_set;
    MiniGLRasterBuffers buffers;
    Texture textures[MAX_TEXTURES];
    Texture default_texture;
    TextureLevel *allocations;
    uint32_t used;
    uint16_t lookup[MAX_TEXTURES * 2U];
    uint32_t bound[MAX_TMU];
    Texture *bound_info[MAX_TMU];
    uint32_t *surface;
    int rgb565, z16, abandoned;
    uint32_t error;
    MiniGLRasterDirtyRegion dirty;
    int dirty_valid;
    uint32_t cpu_round_trips, cpu_reason;
    int cpu_frame;
    uint32_t draws_hardware, draws_software, fallback_reason;
    uint32_t last_hardware, last_software, last_fallback;
    MiniGLRasterRixDiagnostics diagnostics;
};

static MiniGLRasterContext g_standalone;
static MiniGLRasterContext *g_raster = &g_standalone;
#define g_buffers            (g_raster->buffers)
#define g_rix                (g_raster->rix)
#define g_textures           (g_raster->textures)
#define g_default_texture    (g_raster->default_texture)
#define g_texture_allocations (g_raster->allocations)
#define g_texture_used       (g_raster->used)
#define g_texture_lookup     (g_raster->lookup)
#define g_bound_texture      (g_raster->bound)
#define g_bound_texture_info (g_raster->bound_info)
#define g_error              (g_raster->error)
#define g_dirty              (g_raster->dirty)
#define g_dirty_valid        (g_raster->dirty_valid)

/* Transforms and assembly scratch are shared, rebuilt by the wire state sync. */
static ZZ9KMiniGLPacketSetState g_state;
static uint8_t g_state_valid;
static Vertex g_vertex_cache[VERTEX_CACHE_SIZE];
static uint32_t g_vertex_cache_index[VERTEX_CACHE_SIZE];
static uint32_t g_vertex_cache_epoch[VERTEX_CACHE_SIZE];
static uint32_t g_draw_epoch;
static uint16_t g_draw_attr_code;
static float g_matrix[4][16];
static uint8_t g_matrix_valid[4];
static float g_mvp[16];
static float g_stack[4][MATRIX_STACK_DEPTH][16];
static uint8_t g_stack_depth[4];
static uint8_t g_matrix_is_identity[4] = {1U, 1U, 1U, 1U};

static inline int matrix_is_identity(const float *m)
{
    return m[0] == 1.0f && m[1] == 0.0f && m[2] == 0.0f && m[3] == 0.0f &&
           m[4] == 0.0f && m[5] == 1.0f && m[6] == 0.0f && m[7] == 0.0f &&
           m[8] == 0.0f && m[9] == 0.0f && m[10] == 1.0f && m[11] == 0.0f &&
           m[12] == 0.0f && m[13] == 0.0f && m[14] == 0.0f && m[15] == 1.0f;
}
static uint8_t g_depth_bits;
static float g_polygon_offset_units;
static float g_polygon_depth_scale;
#if defined(__ARM_NEON)
static int g_mvp_neon_ok;
#endif
static const mw_state *g_mw_state = NULL;
static uint32_t g_clip_start_cycle;
/* Nonzero only during a wire-v9 assembly. Legacy draws use the frustum. */
static unsigned g_user_clip_mask;
typedef struct ExtUnit {
    uint8_t active;       /* enabled with a texture that can be sampled */
    uint8_t cube;
    uint8_t volume;       /* a 3D texture, sampled at (s, t, r) */
    uint8_t mip;          /* the chain is complete and the min filter uses it */
    uint8_t lod_needed;   /* the footprint changes the result */
    uint8_t sampler_ext;  /* sampler state the legacy path does not implement */
    uint8_t klass;        /* ZZ9K_MGL_TEXCLASS_* of the base level */
    uint8_t tm_identity;  /* the texture matrix is the identity */
    uint8_t texgen;       /* some coordinate is generated */
    uint8_t blend_ok;     /* the stage may blend; a crossbar argument names an unusable unit otherwise */
    uint8_t args_rgb;     /* RGB and alpha combine arguments that are read */
    uint8_t args_alpha;
    unsigned first, last; /* level range: base level .. max level */
    uint16_t min_filter, mag_filter, wrap_s, wrap_t, wrap_r;
    float lod_bias, min_lod, max_lod, max_aniso;
    const Texture *face[6];
} ExtUnit;

static struct {
    int active;           /* the draw being assembled takes the extended path */
    int secondary;        /* a secondary colour is carried */
    unsigned units;       /* highest enabled unit + 1 */
    ExtUnit unit[MAX_TMU];
} g_ext;
/* Units 2..5 of the wire draw being assembled: 16 floats per vertex, parallel
 * to the object vertices that start at g_wire_base; NULL takes the current
 * texture coordinates. */
static const float *g_wire_extra;
static const float *g_wire_base;
static const mw_blend_state *g_wire_blend;
static const uint8_t *g_wire_weights;
static uint32_t g_wire_blend_stride;
static uint32_t g_flat_spec_front, g_flat_spec_back;

/* Charges the clip stage once per primitive_triangle start.  Points and
 * lines reach triangle_fill without one; 0 means nothing is pending. */
static inline void clip_charge(void)
{
    if (g_clip_start_cycle) {
        minigl_profile_geom_add_cycles(MGLP_GEOM_CLIP, g_clip_start_cycle);
        g_clip_start_cycle = 0U;
    }
}
static int g_need_eye;
static int g_need_normal;

static inline int vert_needs_eye(void)
{
    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_FOG) != 0U)
        return 1;
    if (g_mw_state) {
        if (g_mw_state->lighting_enabled)
            return 1;
        if (g_mw_state->texgen[0].s_enabled && (g_mw_state->texgen[0].s_mode == 0x2400 || g_mw_state->texgen[0].s_mode == 0x2402))
            return 1;
        if (g_mw_state->texgen[0].t_enabled && (g_mw_state->texgen[0].t_mode == 0x2400 || g_mw_state->texgen[0].t_mode == 0x2402))
            return 1;
        if (g_mw_state->texgen[1].s_enabled && (g_mw_state->texgen[1].s_mode == 0x2400 || g_mw_state->texgen[1].s_mode == 0x2402))
            return 1;
        if (g_mw_state->texgen[1].t_enabled && (g_mw_state->texgen[1].t_mode == 0x2400 || g_mw_state->texgen[1].t_mode == 0x2402))
            return 1;
    }
    return 0;
}

static inline int vert_needs_normal(void)
{
    if (g_mw_state) {
        if (g_mw_state->lighting_enabled)
            return 1;
        if (g_mw_state->texgen[0].s_enabled && g_mw_state->texgen[0].s_mode == 0x2402)
            return 1;
        if (g_mw_state->texgen[0].t_enabled && g_mw_state->texgen[0].t_mode == 0x2402)
            return 1;
        if (g_mw_state->texgen[1].s_enabled && g_mw_state->texgen[1].s_mode == 0x2402)
            return 1;
        if (g_mw_state->texgen[1].t_enabled && g_mw_state->texgen[1].t_mode == 0x2402)
            return 1;
    }
    return 0;
}

void minigl_raster_set_wire_v9_state(const struct mw_state *state)
{
    g_mw_state = state;
}

static MiniGLRasterTraceHook g_trace_hook;
static MiniGLRasterFailStopTargetFn g_rix_fail_stop_target_handler;
static void *g_rix_fail_stop_target_context;
static MiniGLRasterCpuFallbackTargetFn g_rix_cpu_fallback_target_handler;
static void *g_rix_cpu_fallback_target_context;
#define g_rix_platform (g_raster->platform)
#define g_rix_platform_set (g_raster->platform_set)
static MiniGLRasterTexturePoolGrowFn g_texture_pool_grow;
static void *g_texture_pool_grow_context;
/* Positive while assemble emits setup triangles, negative on capacity failure. */
static int g_rix_collecting;
/* Set while assemble_wire_v9 collects a draw whose state carries
 * ZZ9K_MGL_GL13_SECONDARY: the vertices then carry the secondary colour the
 * CPU path computes only for the extended draw (g_ext.active), and
 * flat shading takes both colours from the provoking vertex. */
static int g_rix_secondary;
#define g_frame_draws_hardware      (g_raster->draws_hardware)
#define g_frame_draws_software      (g_raster->draws_software)
#define g_frame_fallback_reason     (g_raster->fallback_reason)
#define g_last_frame_draws_hardware (g_raster->last_hardware)
#define g_last_frame_draws_software (g_raster->last_software)
#define g_last_frame_fallback_reason (g_raster->last_fallback)
static uint32_t g_logged_fallback_mask = 0U;
static uint32_t g_rix_logged_rejects;
static int g_context_backend_logged = 0;

/* These track ownership independently of backend fail-stop, which clears its
 * own surface flag before the CPU can safely recover the target. */
#define g_rix_surface (g_raster->surface)
#define g_rix_surface_rgb565 (g_raster->rgb565)
#define g_rix_depth_z16 (g_raster->z16)
#define g_rix_diagnostics (g_raster->diagnostics)

/* A CPU draw while RasterIX owns the target drains it and converts the
 * whole target to the CPU's format, and the next RasterIX draw converts it
 * back.  That round trip moves the target through memory twice, about
 * 30 Mpix/s, while the CPU draws at 1 to 10 Mpix/s, so after a CPU draw the
 * frame goes back to RasterIX.  A frame that keeps alternating stays on the
 * CPU after this many round trips, which bounds what the conversions can
 * cost it. */
#define MINIGL_RIX_CPU_ROUND_TRIPS_PER_FRAME 8U
#define g_rix_cpu_round_trips (g_raster->cpu_round_trips)
#define g_rix_cpu_reason (g_raster->cpu_reason)
#define g_rix_cpu_frame (g_raster->cpu_frame)

/* Bitwise equality of two 4-byte-aligned blocks whose size is a multiple of
 * four: the per-draw state sync compares ~120 and ~64 bytes several times
 * per command, which a library memcmp walks byte by byte. */
typedef uint32_t __attribute__((may_alias)) word_alias_t;

static inline int words_equal(const void *a, const void *b, size_t bytes)
{
    const word_alias_t *pa = (const word_alias_t *)a;
    const word_alias_t *pb = (const word_alias_t *)b;
    size_t count = bytes / sizeof(uint32_t);
    uint32_t diff = 0U;
    size_t i;

    for (i = 0U; i < count; ++i)
        diff |= pa[i] ^ pb[i];
    return diff == 0U;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static float bef(const uint8_t *p)
{
    union { uint32_t u; float f; } value;
    value.u = be32(p);
    return value.f;
}

static inline uint32_t float_bits(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static inline float min_f(float a, float b) { return a < b ? a : b; }
static inline float max_f(float a, float b) { return a > b ? a : b; }

#if defined(__ARM_NEON)
static void be_float4(const uint8_t *source, float *out)
{
    uint8x16_t bytes = vrev32q_u8(vld1q_u8(source));
    vst1q_u8((uint8_t *)out, bytes);
}
#endif

static uint8_t channel(uint32_t color, unsigned shift)
{
    return (uint8_t)(color >> shift);
}

static uint32_t rgba(uint8_t red, uint8_t green, uint8_t blue, uint8_t alpha)
{
    return ((uint32_t)red << 24) | ((uint32_t)green << 16) |
           ((uint32_t)blue << 8) | alpha;
}

static inline float fast_floorf(float x)
{
    int i = (int)x;
    return (float)(i - (x < (float)i));
}

static uint8_t expand5(uint8_t value) { return (uint8_t)((value << 3) | (value >> 2)); }
static uint8_t expand6(uint8_t value) { return (uint8_t)((value << 2) | (value >> 4)); }
static inline uint8_t mul8(uint8_t a, uint8_t b)
{
    uint32_t p = (uint32_t)a * b + 128U;
    return (uint8_t)((p + (p >> 8)) >> 8);
}
static uint8_t satadd(uint8_t a, uint8_t b)
{
    uint16_t sum = (uint16_t)a + b;
    return (uint8_t)(sum > 255U ? 255U : sum);
}

static float clamp01(float value)
{
    if (isnan(value) || value <= 0.0f)
        return 0.0f;
    if (value >= 1.0f)
        return 1.0f;
    return value;
}

static void identity(float *matrix)
{
    memset(matrix, 0, 16U * sizeof(*matrix));
    matrix[0] = matrix[5] = matrix[10] = matrix[15] = 1.0f;
}

static void matrix_mul(float *out, const float *left, const float *right)
{
    float value[16];
    unsigned row;
    unsigned column;
    unsigned term;

    for (column = 0; column < 4U; ++column) {
        for (row = 0; row < 4U; ++row) {
            value[column * 4U + row] = 0.0f;
            for (term = 0; term < 4U; ++term)
                value[column * 4U + row] += left[term * 4U + row] * right[column * 4U + term];
        }
    }
    memcpy(out, value, sizeof(value));
}

#if defined(__ARM_NEON)
static inline int exponent_only_invalid(uint32_t bits)
{
    uint32_t mag = bits & 0x7fffffffU;
    return mag != 0U && (mag - 0x00800000U) >= 0x7f000000U;
}

static int matrix_neon_ok(const float *matrix)
{
    unsigned index;
    for (index = 0U; index < 16U; ++index)
        if (exponent_only_invalid(float_bits(matrix[index])))
            return 0;
    return 1;
}
#endif

static void update_mvp(void)
{
    matrix_mul(g_mvp, g_matrix[1], g_matrix[0]);
#if defined(__ARM_NEON)
    g_mvp_neon_ok = matrix_neon_ok(g_mvp);
#endif
    /* RasterIX fog needs to know whether the clip w stands for the eye
     * distance (minigl_rix_backend_set_projection). */
    minigl_rix_backend_set_projection(&g_rix, g_matrix[0], g_matrix[1]);
}
static int mode_ok(uint16_t mode) { return mode < 4U; }
static uint32_t pixels(void) { return (uint32_t)g_buffers.width * g_buffers.height; }
static int target_is_rgb565_only(const MiniGLRasterBuffers *buffers)
{
    return buffers->color_bytes == (uint32_t)buffers->width * buffers->height * 2U;
}
static uint32_t depth_bytes_per_pixel(void) { return g_depth_bits == 16U ? 2U : 3U; }
static uint32_t depth_max(void) { return g_depth_bits == 16U ? 0xffffU : 0xffffffU; }
static int ready(void);
void minigl_raster_set_texture_grow_handler(MiniGLRasterTexturePoolGrowFn grow,
                                            void *grow_context)
{
    g_texture_pool_grow = grow;
    g_texture_pool_grow_context = grow_context;
}

/* Set when the engines were stopped from outside; applies to the backend
 * state of that moment only. */
#define g_rix_abandoned (g_raster->abandoned)

MiniGLRasterContext *minigl_raster_create_context(void)
{
    MiniGLRasterContext *context = calloc(1, sizeof(*context));

    /* Standalone callers can supply a platform before creating a context.
     * The card installs each owner's platform and storage during creation. */
    if (context && g_standalone.platform_set) {
        context->platform = g_standalone.platform;
        context->platform_set = 1;
    }
    return context;
}

int minigl_raster_select_context(MiniGLRasterContext *context)
{
    if (context && context->rix.available && !context->rix.error) {
        struct rix_drv *driver = &context->rix.driver;

        /* Fences are retired, but the other owner changed the FIFO's free
         * space and possibly the display byte order. The next command list
         * starts with a fresh target and state header. */
        driver->fifo_vacancy_estimate = 0U;
        if (context->rix.platform.dma_ready)
            (void)minigl_platform_dma_claim();
        if (!rix_drv_set_color_byte_swap(driver, driver->color_byte_swap))
            return 0;
    }
    g_raster = context ? context : &g_standalone;
    g_mw_state = NULL;
    g_state_valid = 0U;
    memset(g_matrix_valid, 0, sizeof(g_matrix_valid));
    return 1;
}

/* 8 contexts x (3 colour + 1 depth buffer) plus quarantined targets. Entries
 * leave through a RasterIX handoff, a replacing clear or the buffer's free
 * (minigl_raster_buffer_released), so the table cannot outlive its memory. */
#define RIX_CPU_DIRTY_SLOTS 48U
static struct { uintptr_t address; size_t bytes; } g_rix_cpu_dirty[RIX_CPU_DIRTY_SLOTS];
/* A buffer that could not be recorded may hold dirty CPU-order lines nobody
 * can discard; replacing clears are disabled so every handoff cleans. */
static int g_rix_cpu_dirty_overflow;

static int rix_level_source(void *context, uint32_t id, uint8_t level, const uint32_t **rgba,
                            uint16_t *width, uint16_t *height);

void minigl_raster_set_rix_platform(const MiniGLRixPlatform *platform)
{
    if (platform == NULL) {
        /* Do not retain callbacks or card-pool addresses owned by a destroyed
         * context.  A surviving context must explicitly register its platform
         * again before it can use RasterIX. */
        minigl_rix_backend_init(&g_rix, NULL);
        memset(&g_rix_platform, 0, sizeof(g_rix_platform));
        memset(&g_rix_diagnostics, 0, sizeof(g_rix_diagnostics));
        g_rix_platform_set = 0;
        g_rix_surface = NULL;
        g_rix_surface_rgb565 = 0;
        g_rix_depth_z16 = 0;
        g_rix_collecting = 0;
        return;
    }
    g_rix_platform = *platform;
    g_rix_platform.level_source = rix_level_source;
    g_rix_platform_set = 1;
    /* A new platform is a new backend: an earlier abandon must not let its
     * teardown skip waiting for work submitted from now on. */
    g_rix_abandoned = 0;
    minigl_rix_backend_reinit(&g_rix, &g_rix_platform);
    /* Reinitializing cleared what the backend knew of the matrices. */
    minigl_rix_backend_set_projection(&g_rix, g_matrix[0], g_matrix[1]);
}

/* The Z16/565 -> CPU conversions rewrite the first two bytes of every pixel in
 * place, and the CPU renderer writes the same buffers afterwards; all of it
 * stays dirty in the data cache. A clear that replaces both targets skips the
 * preparation that cleans them, so a late write-back would land over what
 * RasterIX wrote next (byte-swapped depth, or a clear that never took).
 * Every CPU gate (minigl_raster_finish) notes the buffers it hands to the CPU;
 * a replacing clear discards the notes' stale cache lines, a normal
 * preparation cleans them, and a free invalidates them. Nothing is ever
 * dropped unresolved: when the table is full the replacing clear is simply
 * not used (see g_rix_cpu_dirty_overflow). */
static void rix_cpu_dirty_note(const void *buffer, size_t bytes)
{
    uintptr_t address = (uintptr_t)buffer;
    unsigned index, free_slot = RIX_CPU_DIRTY_SLOTS;

    if (buffer == NULL)
        return;
    for (index = 0U; index < RIX_CPU_DIRTY_SLOTS; ++index) {
        if (g_rix_cpu_dirty[index].address == address) {
            g_rix_cpu_dirty[index].bytes = bytes;
            return;
        }
        if (g_rix_cpu_dirty[index].address == 0U && free_slot == RIX_CPU_DIRTY_SLOTS)
            free_slot = index;
    }
    if (free_slot == RIX_CPU_DIRTY_SLOTS) {
        g_rix_cpu_dirty_overflow = 1;
        return;
    }
    g_rix_cpu_dirty[free_slot].address = address;
    g_rix_cpu_dirty[free_slot].bytes = bytes;
}

static void rix_cpu_dirty_note_current(void)
{
    if (g_buffers.cpu_only || !minigl_rix_backend_available(&g_rix))
        return;
    if (g_buffers.stencil_address == 0U || !target_is_rgb565_only(&g_buffers))
        rix_cpu_dirty_note(g_buffers.color, pixels() * 2U);
    rix_cpu_dirty_note(g_buffers.depth, pixels() * 2U);
}

/* Returns the bytes that were noted for the buffer (0: none) and forgets it. */
size_t minigl_raster_buffer_released(const void *buffer)
{
    unsigned index;
    size_t bytes = 0U;

    if (buffer == NULL)
        return 0U;
    for (index = 0U; index < RIX_CPU_DIRTY_SLOTS; ++index) {
        if (g_rix_cpu_dirty[index].address != (uintptr_t)buffer)
            continue;
        bytes = g_rix_cpu_dirty[index].bytes;
        g_rix_cpu_dirty[index].address = 0U;
        g_rix_cpu_dirty[index].bytes = 0U;
    }
    return bytes;
}

/* discard != 0: the CPU copy is dead (the buffer is about to be fully
 * rewritten by RasterIX), so its lines are invalidated. Otherwise the caller
 * already cleaned it. */
static void rix_cpu_dirty_release(const void *buffer, int discard)
{
    size_t bytes = minigl_raster_buffer_released(buffer);

    if (bytes != 0U && discard && g_rix.platform.cache_invalidate != NULL)
        g_rix.platform.cache_invalidate(g_rix.platform.context, (uintptr_t)buffer, bytes);
}

static int rix_target_is_rgb565(void)
{
    return g_rix_surface_rgb565 && g_rix_surface == g_buffers.color;
}

/* Called for a CPU draw before it makes the target CPU-visible. */
static void rix_cpu_round_trip_note(void)
{
    if (rix_target_is_rgb565() &&
        ++g_rix_cpu_round_trips >= MINIGL_RIX_CPU_ROUND_TRIPS_PER_FRAME)
        g_rix_cpu_frame = 1;
}

/* Swaps the two bytes of each of `count` 16-bit depth values in place: the
 * CPU's big-endian Z16 and RasterIX's little-endian one.  Two values a word. */
static void depth_swap16(uint8_t *depth, uint32_t count)
{
    uint32_t words = count / 2U, word;

    for (; words != 0U; --words, depth += 4U) {
        memcpy(&word, depth, sizeof(word));
        word = ((word & 0x00ff00ffU) << 8U) | ((word >> 8U) & 0x00ff00ffU);
        memcpy(depth, &word, sizeof(word));
    }
    if (count & 1U) {
        uint8_t high = depth[0];

        depth[0] = depth[1];
        depth[1] = high;
    }
}

static int rix_prepare_depth(void)
{
    uint8_t *depth = g_buffers.depth;
    uint32_t count = pixels();

    if (g_rix_depth_z16)
        return 1;
    if (g_depth_bits == 16U) {
        depth_swap16(depth, count);
    } else {
        /* Big-endian Z24 to little-endian Z16, the top 16 bits, in place
         * from the start: each pixel's two bytes are read before its
         * output, which lies at or below them, is written. */
        const uint8_t *in = depth;
        uint8_t *out = depth;
        uint32_t n;

        for (n = count; n != 0U; --n, in += 3, out += 2) {
            uint8_t high = in[0], low = in[1];

            out[0] = low;
            out[1] = high;
        }
    }
    if (g_rix.platform.cache_clean != NULL)
        g_rix.platform.cache_clean(g_rix.platform.context, (uintptr_t)depth,
                                   pixels() * 2U);
    g_rix_depth_z16 = 1;
    rix_cpu_dirty_release(depth, 0);
    return 1;
}

static int rix_make_cpu_depth_visible(void)
{
    uint8_t *depth = g_buffers.depth;
    uint32_t count = pixels();

    if (!g_rix_depth_z16)
        return 1;
    if (g_rix.platform.cache_invalidate != NULL)
        g_rix.platform.cache_invalidate(g_rix.platform.context, (uintptr_t)depth,
                                        pixels() * 2U);
    if (g_depth_bits == 16U) {
        depth_swap16(depth, count);
    } else {
        /* Little-endian Z16 to big-endian Z24 (the value shifted up 8), in
         * place from the end so no output overwrites an unread input. */
        const uint8_t *in = depth + (size_t)count * 2U;
        uint8_t *out = depth + (size_t)count * 3U;
        uint32_t n;

        for (n = count; n != 0U; --n) {
            uint8_t low, high;

            in -= 2;
            out -= 3;
            low = in[0];
            high = in[1];
            out[0] = high;
            out[1] = low;
            out[2] = 0U;
        }
    }
    g_rix_depth_z16 = 0;
    return 1;
}

static int rix_prepare_target(void)
{
    int ok;

    minigl_profile_push(MGLP_TARGET);
    ok = minigl_rix_backend_prepare_target(&g_rix, g_buffers.color, pixels()) &&
         rix_prepare_depth();
    if (ok)
        rix_cpu_dirty_release(g_buffers.color, 0);
    if (ok) {
        g_rix_surface = g_buffers.color;
        g_rix_surface_rgb565 = 1;
    }
    minigl_profile_pop();
    return ok;
}
static int rix_clear_replaces_targets(uint32_t mask)
{
    return !g_rix_cpu_dirty_overflow && !rix_target_is_rgb565() &&
           (g_state.enabled_flags & ZZ9K_MGL_STATE_SCISSOR_TEST) == 0U &&
           (mask & (GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT)) ==
               (GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

static void rix_adopt_cleared_targets(void)
{
    g_rix_surface = g_buffers.color;
    g_rix_surface_rgb565 = 1;
    g_rix_depth_z16 = 1;
}


static int rix_make_cpu_visible_now(void)
{
    MiniGLRasterBuffers replacement;

    if (g_buffers.stencil_address != 0U && !minigl_raster_stencil_supported())
        return 0;
    if (!rix_target_is_rgb565())
        return !g_rix_depth_z16 ||
            (minigl_rix_backend_drain(&g_rix) && rix_make_cpu_depth_visible());
    /* The backend marks its surface RGB565 when it submits. A clear that
     * replaces both targets adopts them (rix_adopt_cleared_targets) while
     * it is only recorded, so a healthy engine can still say otherwise:
     * submit the recorded work first. A failed drain leaves the mark clear
     * and takes the fail-stop path below, as before. */
    if (!minigl_rix_backend_surface_is_rgb565(&g_rix) &&
        minigl_rix_backend_available(&g_rix))
        (void)minigl_rix_backend_drain(&g_rix);
    if (!minigl_rix_backend_surface_is_rgb565(&g_rix)) {
        if (g_rix_fail_stop_target_handler == NULL ||
            !g_rix_fail_stop_target_handler(g_rix_fail_stop_target_context,
                                            &replacement))
            return 0;
        g_buffers = replacement;
        g_rix.mailbox_color_address = 0U;
        g_rix_surface = NULL;
        g_rix_surface_rgb565 = 0;
        g_rix_depth_z16 = 0;
        return 1;
    }
    if (target_is_rgb565_only(&g_buffers)) {
        /* Readbacks use the colour shadow; keep the leased RGB565 target
         * installed and convert only depth for the CPU. */
        if (g_buffers.stencil_address != 0U)
            return minigl_rix_backend_drain(&g_rix) && rix_make_cpu_depth_visible();
        if (g_rix_cpu_fallback_target_handler == NULL ||
            !minigl_rix_backend_drain(&g_rix))
            return 0;
        if (g_rix.platform.cache_invalidate != NULL)
            g_rix.platform.cache_invalidate(g_rix.platform.context,
                                            (uintptr_t)g_buffers.color,
                                            pixels() * 2U);
        if (!g_rix_cpu_fallback_target_handler(g_rix_cpu_fallback_target_context,
                                                &g_buffers, &replacement) ||
            !rix_make_cpu_depth_visible() ||
            !minigl_rix_backend_set_color_byte_swap(&g_rix, 0))
            return 0;
        minigl_rix_backend_discard_target(&g_rix, 0);
        g_buffers = replacement;
        g_rix.mailbox_color_address = 0U;
        g_rix_surface = NULL;
        g_rix_surface_rgb565 = 0;
        return 1;
    }
    if (!minigl_rix_backend_make_cpu_visible(&g_rix, g_buffers.color, pixels()) ||
        !rix_make_cpu_depth_visible())
        return 0;
    g_rix_surface_rgb565 = 0;
    return 1;
}

/* The RasterIX drain inside is charged to its own stages; TARGET keeps the
 * 565->RGBA8 and Z16->Z24 conversions and their cache maintenance. */
static int rix_make_cpu_visible(void)
{
    int ok;

    minigl_profile_push(MGLP_TARGET);
    ok = rix_make_cpu_visible_now();
    minigl_profile_pop();
    return ok;
}

int minigl_raster_submit_present(void)
{
    if (!ready())
        return 0;
    if (g_buffers.stencil_address != 0U && !minigl_raster_stencil_supported())
        return 0;
    if (!rix_target_is_rgb565())
        return 1;
    if (g_buffers.stencil_address != 0U && !rix_prepare_depth())
        return 0;
    return minigl_rix_backend_submit(&g_rix);
}

int minigl_raster_present_ready(void)
{
    if (!ready())
        return 0;
    /*
     * MW_PRESENT retires the current RasterIX target before zzapp_gl polls
     * it, so g_rix_surface_rgb565 is no longer a pending-work indicator.
     * The backend owns the fences until they are observed here.
     */
    return minigl_rix_backend_poll(&g_rix);
}

int minigl_raster_target_ready(uintptr_t color_address)
{
    if (!ready())
        return 0;
    return minigl_rix_backend_target_ready(&g_rix, color_address);
}

int minigl_raster_wait_target(uintptr_t color_address)
{
    if (!ready())
        return 0;
    return minigl_rix_backend_wait_target(&g_rix, color_address);
}

int minigl_raster_prepare_present(void)
{
    if (!ready())
        return 0;
    if (!rix_target_is_rgb565())
        return 1;
    if (!minigl_rix_backend_drain(&g_rix))
        return 0;
    if (g_rix.platform.cache_invalidate != NULL)
        g_rix.platform.cache_invalidate(g_rix.platform.context, (uintptr_t)g_buffers.color,
                                        pixels() * 2U);
    return 1;
}

int minigl_raster_present_is_rgb565(void)
{
    return rix_target_is_rgb565();
}

void minigl_raster_frame_boundary(void)
{
    g_rix_cpu_round_trips = 0U;
    g_rix_cpu_reason = ZZ9K_MGL_FALLBACK_NONE;
    g_rix_cpu_frame = 0;
}

int minigl_raster_present_is_bottom_up(void)
{
    /* Historical trap: the RGB565 layout was assumed bottom-up.  It is the
     * same memory the RGBA view converts in place, and that view has always
     * presented unflipped and correct on hardware (app-runtime-25), so no
     * presentation path flips.  Kept as an API for callers that report it. */
    return 0;
}

/* Synchronise with the rasterizer without building the RGBA view: enough
 * for a frame boundary or a guest "finish", whose only reader is the next
 * GPU pass. */
int minigl_raster_drain(void)
{
    if (!ready() ||
        (g_buffers.stencil_address != 0U && !minigl_raster_stencil_supported()))
        return 0;
    return minigl_rix_backend_drain(&g_rix);
}

int minigl_raster_retire_submitted(void)
{
    return minigl_rix_backend_drain(&g_rix);
}

int minigl_raster_set_color_byte_swap(int enabled)
{
    return minigl_rix_backend_set_color_byte_swap(&g_rix, enabled);
}
static int g_async_feed;

void minigl_raster_set_async_feed(int enabled)
{
    g_async_feed = enabled != 0;
}

int minigl_raster_async_feed_enabled(void)
{
    return g_async_feed;
}

int minigl_raster_feed_pending(void)
{
    return minigl_rix_backend_feed_pending(&g_rix);
}

int minigl_raster_work_outstanding(void)
{
    return minigl_rix_backend_work_outstanding(&g_rix);
}

int minigl_raster_service_wait_blocks(void)
{
    return minigl_rix_backend_service_wait_blocks(&g_rix);
}

int minigl_raster_try_feed(uint32_t source)
{
    return minigl_rix_backend_try_feed(&g_rix, source);
}
int minigl_raster_abort_feed(void)
{
    return minigl_rix_backend_abort_feed(&g_rix);
}
int minigl_raster_engine_idle(void)
{
    return minigl_rix_backend_engine_idle(&g_rix);
}
void minigl_raster_quarantine_outstanding(void)
{
    minigl_rix_backend_quarantine_outstanding(&g_rix);
}



/* GL leaves a back buffer's contents undefined after a swap, but its byte
 * layout remains per target.  Keep that layout so a CPU fallback does not
 * expand initial RGBA bytes as RGB565. */
void minigl_raster_target_discard(int rgb565)
{
    if (!ready())
        return;
    minigl_rix_backend_discard_target(&g_rix, rgb565);
    g_rix_surface = g_buffers.color;
    g_rix_surface_rgb565 = rgb565 != 0;
}

/* Preserve the outgoing RasterIX colour layout for presentation. Depth
 * and stencil are context attachments and do not rotate with colour. */
void minigl_raster_target_rotate(void)
{
    g_rix_surface = NULL;
    g_rix_surface_rgb565 = 0;
    g_buffers.color = NULL;
}

int minigl_raster_suspend_direct_target(void)
{
    if (!rix_make_cpu_depth_visible())
        return 0;
    rix_cpu_dirty_note(g_buffers.depth, pixels() * 2U);
    minigl_raster_target_rotate();
    return 1;
}

void minigl_raster_target_retire(void)
{
    minigl_raster_target_rotate();
    g_rix_depth_z16 = 0;
    g_buffers.depth = NULL;
    g_buffers.stencil_address = 0U;
    g_rix.stencil_target_address = 0U;
}

/* Convert one colour buffer that is not the active raster target: the same
 * drain + 565->RGBA pass minigl_raster_finish applies to g_buffers.color. */
int minigl_raster_buffer_to_rgba(uint32_t *rgba, size_t pixels)
{
    if (!ready() || rgba == NULL)
        return 0;
    /* The caller tracks this inactive buffer's layout independently of the
     * rasterizer's current surface. Convert it without changing that surface. */
    int surface_rgb565 = minigl_rix_backend_surface_is_rgb565(&g_rix);
    minigl_rix_backend_discard_target(&g_rix, 1);
    int ok = minigl_rix_backend_make_cpu_visible(&g_rix, rgba, pixels);
    minigl_rix_backend_discard_target(&g_rix, surface_rgb565);
    if (!ok)
        return 0;
    rix_cpu_dirty_note(rgba, pixels * 2U);
    return 1;
}

int minigl_raster_finish(void)
{
    if (!ready())
        return 0;
    if (!rix_make_cpu_visible()) {
        g_error |= RASTER_ERR_MEMORY;
        return 0;
    }
    rix_cpu_dirty_note_current();
    return 1;
}

void minigl_raster_abandon(void)
{
    g_user_clip_mask = 0U;
    g_mw_state = NULL;
    g_rix_abandoned = 1;
    minigl_rix_backend_abandon(&g_rix);
}

int minigl_raster_quiesce(void)
{
    int result;

    if (g_rix_abandoned) {
        minigl_rix_backend_abandon(&g_rix);
        minigl_raster_set_rix_platform(NULL);
        g_rix_abandoned = 0;
        return 1;
    }
    result = g_buffers.stencil_address != 0U ? minigl_raster_drain() :
                                             minigl_raster_finish();
    if (result)
        result = minigl_rix_backend_drain(&g_rix);
    if (result) {
        minigl_rix_backend_reset(&g_rix);
        minigl_raster_set_rix_platform(NULL);
    }
    return result;
}

void minigl_raster_set_fail_stop_target_handler(MiniGLRasterFailStopTargetFn handler,
                                                void *context)
{
    g_rix_fail_stop_target_handler = handler;
    g_rix_fail_stop_target_context = context;
}
void minigl_raster_set_cpu_fallback_target_handler(
    MiniGLRasterCpuFallbackTargetFn handler, void *context)
{
    g_rix_cpu_fallback_target_handler = handler;
    g_rix_cpu_fallback_target_context = context;
}


static int rix_cpu_visible(void)
{
    return minigl_raster_finish();
}

static int rix_cpu_draw_permitted(void)
{
    if (g_buffers.stencil_address == 0U)
        return 1;
    g_error |= RASTER_ERR_REQUIRED_HARDWARE;
    return 0;
}


void minigl_raster_set_trace_hook(MiniGLRasterTraceHook hook)
{
    g_trace_hook = hook;
}

/* CPU pixels between two runs of the progress hook: at the CPU path's
 * slowest, about 1 Mpix/s, some 60 runs a second. */
#define RASTER_PROGRESS_PIXELS 16384U

static MiniGLRasterProgressHook g_progress_hook;
static uint32_t g_progress_pixels;

void minigl_raster_set_progress_hook(MiniGLRasterProgressHook hook)
{
    g_progress_hook = hook;
}

/* Counts pixels the CPU is about to draw: a triangle's row, a line, a
 * point. */
static inline void raster_progress(uint32_t pixels)
{
    g_progress_pixels += pixels;
    if (g_progress_pixels >= RASTER_PROGRESS_PIXELS) {
        g_progress_pixels = 0U;
        if (g_progress_hook != NULL)
            g_progress_hook();
    }
}

static void mark_dirty(int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= g_buffers.width) x1 = (int)g_buffers.width - 1;
    if (y1 >= g_buffers.height) y1 = (int)g_buffers.height - 1;
    if (x0 > x1 || y0 > y1)
        return;
    if (!g_dirty_valid) {
        g_dirty.x = (uint16_t)x0; g_dirty.y = (uint16_t)y0;
        g_dirty.width = (uint16_t)(x1 - x0 + 1); g_dirty.height = (uint16_t)(y1 - y0 + 1);
        g_dirty_valid = 1;
        return;
    }
    { int right = g_dirty.x + g_dirty.width - 1, bottom = g_dirty.y + g_dirty.height - 1;
      if (x0 < g_dirty.x) g_dirty.x = (uint16_t)x0;
      if (y0 < g_dirty.y) g_dirty.y = (uint16_t)y0;
      if (x1 > right) right = x1;
      if (y1 > bottom) bottom = y1;
      g_dirty.width = (uint16_t)(right - g_dirty.x + 1); g_dirty.height = (uint16_t)(bottom - g_dirty.y + 1); }
}

int minigl_raster_take_dirty_region(MiniGLRasterDirtyRegion *region)
{
    if (!region || !g_dirty_valid)
        return 0;
    *region = g_dirty;
    g_dirty_valid = 0;
    return 1;
}

static int ready(void)
{
    return g_buffers.color && (g_buffers.depth || g_buffers.cpu_only) && g_buffers.vertices &&
           g_buffers.texture_staging && g_buffers.texture_pool &&
           g_buffers.width && g_buffers.height;
}

int minigl_raster_configure_buffers(const MiniGLRasterBuffers *buffers)
{
    uint32_t count;

    if (!buffers || !buffers->color || (!buffers->depth && !buffers->cpu_only) ||
        !buffers->vertices || !buffers->texture_staging || !buffers->texture_pool ||
        (buffers->cpu_only ?
         (!buffers->width || !buffers->height || buffers->width > MW_MAX_DIMENSION ||
          buffers->height > MW_MAX_DIMENSION) :
         !minigl_target_size_valid(buffers->width, buffers->height))) {
        g_error |= RASTER_ERR_MEMORY;
        return 0;
    }
    count = (uint32_t)buffers->width * buffers->height;
    if (buffers->stencil_address != 0U &&
        (!minigl_raster_stencil_supported() ||
         (buffers->stencil_address & (MINIGL_RIX_TEXTURE_PAGE_BYTES - 1U)) != 0U ||
         count > buffers->stencil_bytes ||
         count - 1U > UINT32_MAX - buffers->stencil_address))
        return 0;
    if (buffers->mailbox_color &&
        (!target_is_rgb565_only(buffers) ||
         ((uintptr_t)buffers->color & (MINIGL_RIX_MAILBOX_COLOR_ALIGNMENT - 1U)) != 0U ||
         (buffers->color_bytes & (MINIGL_RIX_COLOR_CACHE_LINE_BYTES - 1U)) != 0U)) {
        g_error |= RASTER_ERR_MEMORY;
        return 0;
    }
    if ((target_is_rgb565_only(buffers) ?
         (count > buffers->color_bytes / 2U ||
          g_rix_cpu_fallback_target_handler == NULL) :
         count > buffers->color_bytes / sizeof(*buffers->color)) ||
        (buffers->depth && count > buffers->depth_bytes / (buffers->cpu_only ? 2U : 3U)) ||
        !buffers->vertices_bytes ||
        !buffers->texture_staging_bytes || !buffers->texture_pool_bytes) {
        g_error |= RASTER_ERR_MEMORY;
        return 0;
    }
    if (g_buffers.color != NULL &&
        (g_buffers.color != buffers->color || g_buffers.depth != buffers->depth) &&
        !minigl_raster_finish())
        return 0;
    if (g_buffers.depth != buffers->depth)
        g_rix_depth_z16 = 0;
    g_buffers = *buffers;
    g_rix.stencil_target_address = buffers->stencil_address;
    g_rix.mailbox_color_address = buffers->mailbox_color ?
        (uintptr_t)buffers->color : 0U;
    if (g_rix_surface != g_buffers.color) {
        g_rix_surface = NULL;
        g_rix_surface_rgb565 = 0;
    }
    return 1;
}

void minigl_raster_release_buffers(void)
{
    memset(&g_buffers, 0, sizeof(g_buffers));
    g_rix.mailbox_color_address = 0U;
    g_rix.stencil_target_address = 0U;
    g_rix_surface = NULL;
    g_rix_surface_rgb565 = 0;
    g_rix_depth_z16 = 0;
    memset(g_textures, 0, sizeof(g_textures));
    memset(&g_default_texture, 0, sizeof(g_default_texture));
    g_texture_allocations = NULL;
    g_texture_used = 0U;
    memset(g_texture_lookup, 0, sizeof(g_texture_lookup));
    memset(g_bound_texture, 0, sizeof(g_bound_texture));
    memset(g_bound_texture_info, 0, sizeof(g_bound_texture_info));
    g_dirty_valid = 0;
}

const uint32_t *minigl_raster_color_buffer(void) { return g_buffers.color; }
uint16_t minigl_raster_width(void) { return g_buffers.width; }
uint16_t minigl_raster_height(void) { return g_buffers.height; }
uint8_t minigl_raster_depth_bits(void) { return g_depth_bits; }
uint32_t minigl_raster_get_error(void)
{
    uint32_t error = g_error;
    g_error = 0U;
    return error;
}

int minigl_raster_take_required_hardware_error(void)
{
    int rejected = (g_error & RASTER_ERR_REQUIRED_HARDWARE) != 0U;

    g_error &= ~RASTER_ERR_REQUIRED_HARDWARE;
    return rejected;
}

int minigl_raster_stencil_supported(void)
{
    return g_rix.available && !g_rix.error && g_rix.driver.stencil_bits == RIX_STENCIL_BITS;
}

int minigl_raster_configure(uint32_t width, uint32_t height)
{
    MiniGLRasterBuffers buffers;

    if (!minigl_target_size_valid(width, height) || !ready()) {
        g_error |= RASTER_ERR_MEMORY;
        return 0;
    }
    if (g_buffers.stencil_address != 0U &&
        (width != g_buffers.width || height != g_buffers.height))
        return 0;
    g_frame_draws_hardware = 0U;
    g_frame_draws_software = 0U;
    g_frame_fallback_reason = ZZ9K_MGL_FALLBACK_NONE;
    g_last_frame_draws_hardware = 0U;
    g_last_frame_draws_software = 0U;
    g_last_frame_fallback_reason = ZZ9K_MGL_FALLBACK_NONE;
    g_logged_fallback_mask = 0U;
    g_rix_logged_rejects = 0U;
    g_context_backend_logged = 0;
    g_rix_cpu_round_trips = 0U;
    g_rix_cpu_frame = 0;
    buffers = g_buffers;
    buffers.width = (uint16_t)width;
    buffers.height = (uint16_t)height;
    return minigl_raster_configure_buffers(&buffers);
}

void minigl_raster_reset(void)
{
    if (g_buffers.stencil_address != 0U && !minigl_raster_drain())
        return;
    (void)minigl_raster_finish();
    minigl_rix_backend_reset(&g_rix);
    g_error = 0U;
    g_frame_draws_hardware = 0U;
    g_frame_draws_software = 0U;
    g_frame_fallback_reason = ZZ9K_MGL_FALLBACK_NONE;
    g_last_frame_draws_hardware = 0U;
    g_last_frame_draws_software = 0U;
    g_last_frame_fallback_reason = ZZ9K_MGL_FALLBACK_NONE;
    g_logged_fallback_mask = 0U;
    g_rix_logged_rejects = 0U;
    g_context_backend_logged = 0;
    g_rix_cpu_round_trips = 0U;
    g_rix_cpu_frame = 0;
    minigl_raster_init();
}

static inline unsigned texture_slot(uint32_t id, uint32_t face)
{
    return (unsigned)(id * 2654435761U + face * 2246822519U) & (MAX_TEXTURES * 2U - 1U);
}

static Texture *texture_face(uint32_t id, uint32_t face)
{
    unsigned slot = texture_slot(id, face);
    unsigned probes;

    /* Name 0 is the default texture: face 0 is the static one, the other cube
     * faces of name 0 are table entries like those of any cube map. */
    if (!id && !face)
        return &g_default_texture;
    for (probes = 0U; probes < MAX_TEXTURES * 2U; ++probes) {
        uint16_t entry = g_texture_lookup[slot];
        if (!entry) return NULL;
        if (entry != UINT16_MAX && g_textures[entry - 1U].id == id &&
            g_textures[entry - 1U].face == face)
            return &g_textures[entry - 1U];
        slot = (slot + 1U) & (MAX_TEXTURES * 2U - 1U);
    }
    return NULL;
}

static Texture *texture(uint32_t id)
{
    if (!id) return &g_default_texture;
    return texture_face(id, 0U);
}

/* MiniGLRixLevelSourceFn: the backend builds the tiles of a 2D texture above
 * 256 texels from the levels kept here, which hold RGBA8 texels as uploaded. */
static int rix_level_source(void *context, uint32_t id, uint8_t level, const uint32_t **rgba,
                            uint16_t *width, uint16_t *height)
{
    const Texture *info = texture(id);
    const TextureLevel *image;

    (void)context;
    if (info == NULL || info->cube || info->volume || level >= ZZ9K_MINIGL_MAX_MIP_LEVELS)
        return 0;
    image = &info->levels[level];
    if (image->size == 0U)
        return 0;
    *rgba = (const uint32_t *)(g_buffers.texture_pool + image->offset);
    *width = image->width;
    *height = image->height;
    return 1;
}

static void texture_index(uint32_t id, uint32_t face, uint16_t entry)
{
    unsigned slot = texture_slot(id, face);
    unsigned probes;
    unsigned vacant = MAX_TEXTURES * 2U;
    for (probes = 0U; probes < MAX_TEXTURES * 2U; ++probes) {
        uint16_t current = g_texture_lookup[slot];
        if (!current) {
            if (entry) g_texture_lookup[vacant < MAX_TEXTURES * 2U ? vacant : slot] = entry;
            return;
        }
        if (current == UINT16_MAX) { if (vacant == MAX_TEXTURES * 2U) vacant = slot; }
        else if (g_textures[current - 1U].id == id && g_textures[current - 1U].face == face) {
            g_texture_lookup[slot] = entry ? entry : UINT16_MAX;
            return;
        }
        slot = (slot + 1U) & (MAX_TEXTURES * 2U - 1U);
    }
    if (entry && vacant < MAX_TEXTURES * 2U) g_texture_lookup[vacant] = entry;
}

static void texture_initialize(Texture *texture_info, uint32_t id)
{
    memset(texture_info, 0, sizeof(*texture_info));
    texture_info->id = id;
    texture_info->min_filter = GL_NEAREST_MIPMAP_LINEAR;
    texture_info->mag_filter = GL_LINEAR;
    texture_info->wrap_s = GL_REPEAT;
    texture_info->wrap_t = GL_REPEAT;
    texture_info->wrap_r = GL_REPEAT;
    texture_info->max_level = 1000U;
    texture_info->min_lod = -1000.0f;
    texture_info->max_lod = 1000.0f;
    texture_info->max_aniso = 1.0f;
    texture_info->valid = 1U;
}

static Texture *texture_create_face(uint32_t id, uint32_t face)
{
    Texture *existing = texture_face(id, face);
    unsigned index;

    if (existing)
        return existing;
    for (index = 0; index < MAX_TEXTURES; ++index) {
        if (!g_textures[index].valid) {
            const Texture *first = face ? texture_face(id, 0U) : NULL;

            texture_initialize(&g_textures[index], id);
            g_textures[index].face = (uint8_t)face;
            if (first) { /* a new face starts with the name's sampler state */
                g_textures[index].min_filter = first->min_filter;
                g_textures[index].mag_filter = first->mag_filter;
                g_textures[index].wrap_s = first->wrap_s;
                g_textures[index].wrap_t = first->wrap_t;
                g_textures[index].wrap_r = first->wrap_r;
                g_textures[index].border_color = first->border_color;
                g_textures[index].border_nonzero = first->border_nonzero;
                g_textures[index].base_level = first->base_level;
                g_textures[index].max_level = first->max_level;
                g_textures[index].min_lod = first->min_lod;
                g_textures[index].max_lod = first->max_lod;
                g_textures[index].max_aniso = first->max_aniso;
            }
            texture_index(id, face, (uint16_t)(index + 1U));
            return &g_textures[index];
        }
    }
    return NULL;
}

static Texture *texture_create(uint32_t id)
{
    return texture_create_face(id, 0U);
}

static void texture_unlink(TextureLevel *level)
{
    TextureLevel **at = &g_texture_allocations;
    while (*at && *at != level) at = &(*at)->next;
    if (*at) *at = level->next;
    level->next = NULL;
}

static int texture_pool_ensure(uint32_t minimum_bytes, uint32_t used_bytes)
{
    if (minimum_bytes <= g_buffers.texture_pool_bytes)
        return 1;
    if (!g_texture_pool_grow ||
        !g_texture_pool_grow(g_texture_pool_grow_context, minimum_bytes,
                             used_bytes, &g_buffers.texture_pool,
                             &g_buffers.texture_pool_bytes))
        return 0;
    return minimum_bytes <= g_buffers.texture_pool_bytes;
}

static uint32_t texture_pool_live_bytes(void)
{
    TextureLevel *current;
    uint32_t live_bytes = 0U;

    for (current = g_texture_allocations; current; current = current->next) {
        uint32_t end = current->offset + current->size;
        if (end > live_bytes)
            live_bytes = end;
    }
    return live_bytes;
}

static int texture_alloc(TextureLevel *level, uint32_t size, uint32_t *out)
{
    TextureLevel *current;
    TextureLevel **insert;
    uint32_t at = 0U;
    uint32_t old_size = level->size;
    uint32_t minimum = g_texture_used - old_size + size;

    if (!texture_pool_ensure(minimum, texture_pool_live_bytes()) ||
        size > g_buffers.texture_pool_bytes) return 0;
    for (current = g_texture_allocations; current; current = current->next) {
        if (current == level) continue;
        if (size <= current->offset - at) break;
        at = current->offset + current->size;
    }
    texture_unlink(level);
    if (size > g_buffers.texture_pool_bytes - at) {
        at = 0U;
        for (current = g_texture_allocations; current; current = current->next) {
            if (current->offset != at)
                memmove(g_buffers.texture_pool + at, g_buffers.texture_pool + current->offset, current->size);
            current->offset = at;
            at += current->size;
        }
    }
    level->offset = at;
    level->size = size;
    insert = &g_texture_allocations;
    while (*insert && (*insert)->offset < at) insert = &(*insert)->next;
    level->next = *insert;
    *insert = level;
    g_texture_used = g_texture_used - old_size + size;
    *out = at;
    return 1;
}

static int mip_filter(uint16_t filter)
{
    return filter >= GL_NEAREST_MIPMAP_NEAREST && filter <= GL_LINEAR_MIPMAP_LINEAR;
}

static void texture_complete(Texture *texture_info)
{
    const TextureLevel *base = &texture_info->levels[0];
    unsigned level = 0U;
    uint16_t width = base->width;
    uint16_t height = base->height;
    texture_info->complete = base->size != 0U;
    while (width > 1U || height > 1U) {
        const TextureLevel *image;
        width = width > 1U ? width / 2U : 1U;
        height = height > 1U ? height / 2U : 1U;
        image = &texture_info->levels[++level];
        if (!image->size || image->width != width || image->height != height || image->format != base->format)
            texture_info->complete = 0U;
    }
    texture_info->last_level = (uint8_t)level;
}

static uint32_t unpack_texel(uint16_t format, const uint8_t *data, uint32_t index)
{
    uint16_t value;
    uint8_t luminance;

    switch (format) {
    case ZZ9K_MGL_TEXFMT_RGBA8888:
        return be32(data + (size_t)index * 4U);
    case ZZ9K_MGL_TEXFMT_RGB565:
        value = be16(data + (size_t)index * 2U);
        return rgba(expand5((uint8_t)((value >> 11) & 0x1fU)), expand6((uint8_t)((value >> 5) & 0x3fU)),
                    expand5((uint8_t)(value & 0x1fU)), 255U);
    case ZZ9K_MGL_TEXFMT_ARGB1555:
        value = be16(data + (size_t)index * 2U);
        return rgba(expand5((uint8_t)((value >> 10) & 0x1fU)), expand5((uint8_t)((value >> 5) & 0x1fU)),
                    expand5((uint8_t)(value & 0x1fU)), (value & 0x8000U) ? 255U : 0U);
    case ZZ9K_MGL_TEXFMT_RGB888:
        return rgba(data[(size_t)index * 3U], data[(size_t)index * 3U + 1U],
                    data[(size_t)index * 3U + 2U], 255U);
    case ZZ9K_MGL_TEXFMT_LUM8:
        luminance = data[index];
        return rgba(luminance, luminance, luminance, 255U);
    case ZZ9K_MGL_TEXFMT_LUM_A8:
        luminance = data[(size_t)index * 2U];
        return rgba(luminance, luminance, luminance, data[(size_t)index * 2U + 1U]);
    case ZZ9K_MGL_TEXFMT_P8:
        return be32(data + (size_t)data[1024U + index] * 4U);
    default:
        return 0U;
    }
}

static inline float sample_coord(float value, uint16_t wrap)
{
    if (wrap != GL_REPEAT) return clamp01(value);
    /* At 2^23 and above a float has no fractional bits. Keep the integer
     * conversion in fast_floorf in range even for large projected UVs. */
    return fabsf(value) < 8388608.0f ? value - fast_floorf(value) : 0.0f;
}

static inline uint32_t upper_tap(uint32_t i, uint16_t size, uint16_t wrap)
{
    return i == size ? (wrap == GL_REPEAT ? 0U : size - 1U) : i;
}

static inline uint32_t mix_texel_channel(uint32_t a, uint32_t b, uint32_t c, uint32_t d,
                                         float x, float y, unsigned shift)
{
    float left = channel(a, shift), right = channel(b, shift);
    float lower_left = channel(c, shift), lower_right = channel(d, shift);
    float top = left + (right - left) * x;
    float bot = lower_left + (lower_right - lower_left) * x;
    return (uint32_t)(top + (bot - top) * y + 0.5f);
}

static inline uint32_t mix_texel(uint32_t a, uint32_t b, uint32_t c, uint32_t d, float x, float y)
{
    return (mix_texel_channel(a, b, c, d, x, y, 24U) << 24) |
           (mix_texel_channel(a, b, c, d, x, y, 16U) << 16) |
           (mix_texel_channel(a, b, c, d, x, y, 8U) << 8) |
           mix_texel_channel(a, b, c, d, x, y, 0U);
}

static inline uint32_t mix_lum_alpha(uint32_t a, uint32_t b, uint32_t c, uint32_t d, float x, float y)
{
    return mix_texel_channel(a, b, c, d, x, y, 24U) * 0x01010100U |
           mix_texel_channel(a, b, c, d, x, y, 0U);
}

typedef struct TextureGradient { float dudx, dvdx, dudy, dvdy; } TextureGradient;

static uint32_t ext_level_sample(const Texture *tex, unsigned level, uint16_t filter,
                                 uint16_t wrap_s, uint16_t wrap_t, float s, float t);

static uint32_t sample_level(const Texture *texture_info, unsigned level, uint16_t filter, float u, float v)
{
    const TextureLevel *image = &texture_info->levels[level];
    const uint32_t *texels = (const uint32_t *)(g_buffers.texture_pool + image->offset);
    float sample_x;
    float sample_y;
    int x;
    int y;
    uint32_t x0, x1, y0, y1;
    if (texture_info->wrap_s == MW_GL_CLAMP_TO_BORDER || texture_info->wrap_t == MW_GL_CLAMP_TO_BORDER)
        return ext_level_sample(texture_info, level, filter, texture_info->wrap_s,
                                 texture_info->wrap_t, u, v);
    /* Normalized coordinates include 1 even for repeat after rounding. */
    if (filter != GL_LINEAR)
        return texels[upper_tap((uint32_t)(u * image->width), image->width, texture_info->wrap_s) +
                      upper_tap((uint32_t)(v * image->height), image->height, texture_info->wrap_t) * image->width];
    sample_x = u * image->width - 0.5f;
    sample_y = v * image->height - 0.5f;
    x = sample_x < 0.0f ? -1 : (int)sample_x;
    y = sample_y < 0.0f ? -1 : (int)sample_y;
    x0 = x < 0 ? (texture_info->wrap_s == GL_REPEAT ? image->width - 1U : 0U) : (uint32_t)x;
    x1 = upper_tap((uint32_t)(x + 1), image->width, texture_info->wrap_s);
    y0 = y < 0 ? (texture_info->wrap_t == GL_REPEAT ? image->height - 1U : 0U) : (uint32_t)y;
    y1 = upper_tap((uint32_t)(y + 1), image->height, texture_info->wrap_t);
    y0 *= image->width;
    y1 *= image->width;
    sample_x -= (float)x;
    sample_y -= (float)y;
    if (image->klass == ZZ9K_MGL_TEXCLASS_LUM_ALPHA)
        return mix_lum_alpha(texels[x0 + y0], texels[x1 + y0], texels[x0 + y1], texels[x1 + y1],
                             sample_x, sample_y);
    return mix_texel(texels[x0 + y0], texels[x1 + y0], texels[x0 + y1], texels[x1 + y1],
                     sample_x, sample_y);
}
static inline uint16_t base_min_filter(uint16_t filter)
{
    return (filter == GL_LINEAR || filter == GL_LINEAR_MIPMAP_NEAREST ||
            filter == GL_LINEAR_MIPMAP_LINEAR) ? GL_LINEAR : GL_NEAREST;
}

static uint32_t sample(const Texture *texture_info, float u, float v, const TextureGradient *gradient)
{
    uint16_t min_filter = texture_info->min_filter;
    uint16_t mag_filter = texture_info->mag_filter;
    float lambda;
    float rho2;
    float threshold;
    unsigned level;
    uint16_t filter;
    if (texture_info->wrap_s != MW_GL_CLAMP_TO_BORDER && texture_info->wrap_t != MW_GL_CLAMP_TO_BORDER) {
        u = sample_coord(u, texture_info->wrap_s);
        v = sample_coord(v, texture_info->wrap_t);
    }
    if (!mip_filter(min_filter) && min_filter == mag_filter)
        return sample_level(texture_info, 0U, min_filter, u, v);
    if (!gradient) {
        return sample_level(texture_info, 0U,
                            (!texture_info->complete && mip_filter(min_filter))
                                ? base_min_filter(min_filter) : mag_filter,
                            u, v);
    }
    {
        const TextureLevel *base = &texture_info->levels[0];
        float ux = gradient->dudx * base->width;
        float vx = gradient->dvdx * base->height;
        float uy = gradient->dudy * base->width;
        float vy = gradient->dvdy * base->height;
        rho2 = fmaxf(ux * ux + vx * vx, uy * uy + vy * vy);
    }
    threshold = mag_filter == GL_LINEAR &&
        (min_filter == GL_NEAREST_MIPMAP_NEAREST || min_filter == GL_NEAREST_MIPMAP_LINEAR) ? 0.5f : 0.0f;
    if (rho2 <= (threshold == 0.0f ? 1.0f : 2.0f))
        return sample_level(texture_info, 0U, mag_filter, u, v);
    if (!texture_info->complete)
        return sample_level(texture_info, 0U, base_min_filter(min_filter), u, v);
    if (!mip_filter(min_filter)) return sample_level(texture_info, 0U, min_filter, u, v);
    lambda = 0.5f * log2f(rho2);
    if (lambda > texture_info->last_level) lambda = texture_info->last_level;
    if (lambda < 0.0f) lambda = 0.0f;
    filter = (min_filter == GL_LINEAR_MIPMAP_NEAREST || min_filter == GL_LINEAR_MIPMAP_LINEAR) ? GL_LINEAR : GL_NEAREST;
    if (min_filter == GL_NEAREST_MIPMAP_NEAREST || min_filter == GL_LINEAR_MIPMAP_NEAREST) {
        level = (unsigned)(lambda + 0.5f);
        return sample_level(texture_info, level, filter, u, v);
    }
    level = (unsigned)lambda;
    {
        unsigned next = level < texture_info->last_level ? level + 1U : level;
        uint32_t a = sample_level(texture_info, level, filter, u, v);
        uint32_t b = sample_level(texture_info, next, filter, u, v);
        if (texture_info->levels[level].klass == ZZ9K_MGL_TEXCLASS_LUM_ALPHA &&
            texture_info->levels[next].klass == ZZ9K_MGL_TEXCLASS_LUM_ALPHA)
            return mix_lum_alpha(a, b, a, b, lambda - level, 0.0f);
        return mix_texel(a, b, a, b, lambda - level, 0.0f);
    }
}

static inline uint32_t modulate(uint32_t left, uint32_t right)
{
#if defined(__ARM_NEON)
    uint8x8_t vl = vreinterpret_u8_u32(vdup_n_u32(left));
    uint8x8_t vr = vreinterpret_u8_u32(vdup_n_u32(right));
    uint16x8_t prod = vmull_u8(vl, vr);
    uint8x8_t res = vrshrn_n_u16(prod, 8);
    return vget_lane_u32(vreinterpret_u32_u8(res), 0);
#else
    return rgba(mul8(channel(left, 24U), channel(right, 24U)),
                mul8(channel(left, 16U), channel(right, 16U)),
                mul8(channel(left, 8U), channel(right, 8U)),
                mul8(channel(left, 0U), channel(right, 0U)));
#endif
}

/* REPLACE takes the fragment alpha for textures whose stored alpha is the
 * class's 1, not data: RGB and LUMINANCE. */
static inline int replace_keeps_alpha(const TextureLevel *level)
{
    return level->internal_rgb || level->klass == ZZ9K_MGL_TEXCLASS_LUMINANCE;
}

/* The classic environments by the class of the base level (GL 1.x table
 * 3.22).  An ALPHA texel is stored (1, 1, 1, A), so MODULATE already keeps the
 * fragment colour; REPLACE, BLEND and ADD take it explicitly.  DECAL is
 * undefined for ALPHA and keeps the stored texel.  REPLACE keeps the fragment
 * alpha for RGB and LUMINANCE textures, whose stored alpha is 1. */
static uint32_t texture_env(uint16_t mode, uint32_t incoming, uint32_t texel, uint32_t env_color,
                            const TextureLevel *level)
{
    uint8_t alpha = channel(incoming, 0U);
    uint8_t texel_alpha = channel(texel, 0U);
    if (level->klass == ZZ9K_MGL_TEXCLASS_ALPHA) {
        if (mode == GL_REPLACE)
            return (incoming & 0xffffff00U) | texel_alpha;
        if (mode == GL_TEXTURE_ENV_BLEND || mode == GL_ADD)
            return (incoming & 0xffffff00U) | mul8(alpha, texel_alpha);
    }
    switch (mode) {
    case GL_MODULATE: return modulate(incoming, texel);
    case GL_REPLACE: return replace_keeps_alpha(level) ? (texel & 0xffffff00U) | alpha : texel;
    case GL_DECAL:
        return rgba((uint8_t)(mul8(channel(texel, 24U), texel_alpha) + mul8(channel(incoming, 24U), (uint8_t)(255U - texel_alpha))),
                    (uint8_t)(mul8(channel(texel, 16U), texel_alpha) + mul8(channel(incoming, 16U), (uint8_t)(255U - texel_alpha))),
                    (uint8_t)(mul8(channel(texel, 8U), texel_alpha) + mul8(channel(incoming, 8U), (uint8_t)(255U - texel_alpha))), alpha);
    case GL_TEXTURE_ENV_BLEND:
        return rgba((uint8_t)(mul8(channel(incoming, 24U), (uint8_t)(255U - channel(texel, 24U))) + mul8(channel(env_color, 24U), channel(texel, 24U))),
                    (uint8_t)(mul8(channel(incoming, 16U), (uint8_t)(255U - channel(texel, 16U))) + mul8(channel(env_color, 16U), channel(texel, 16U))),
                    (uint8_t)(mul8(channel(incoming, 8U), (uint8_t)(255U - channel(texel, 8U))) + mul8(channel(env_color, 8U), channel(texel, 8U))), mul8(alpha, texel_alpha));
    case GL_ADD:
        return rgba(satadd(channel(incoming, 24U), channel(texel, 24U)), satadd(channel(incoming, 16U), channel(texel, 16U)),
                    satadd(channel(incoming, 8U), channel(texel, 8U)), mul8(alpha, texel_alpha));
    default: g_error |= RASTER_ERR_STATE; return incoming;
    }
}

static inline uint32_t apply_texture(unsigned unit, float u, float v, uint32_t color,
                                     const TextureGradient *gradient)
{
    if (g_state.enabled_flags & (unit ? ZZ9K_MGL_STATE_TEXTURE_2D_1 : ZZ9K_MGL_STATE_TEXTURE_2D_0)) {
        const Texture *tex = g_bound_texture_info[unit];
        if (tex && tex->levels[0].size)
            color = texture_env(g_state.tex_env_mode[unit], color, sample(tex, u, v, gradient),
                                g_state.tex_env_color[unit], &tex->levels[0]);
    }
    return color;
}

static uint32_t depth_get(uint32_t index)
{
    const uint8_t *value = g_buffers.depth + index * depth_bytes_per_pixel();
    return g_depth_bits == 16U ? ((uint32_t)value[0] << 8) | value[1] :
        ((uint32_t)value[0] << 16) | ((uint32_t)value[1] << 8) | value[2];
}

static void depth_put(uint32_t index, uint32_t value)
{
    uint8_t *out = g_buffers.depth + index * depth_bytes_per_pixel();
    if (g_depth_bits == 16U) {
        out[0] = (uint8_t)(value >> 8);
        out[1] = (uint8_t)value;
    } else {
        out[0] = (uint8_t)(value >> 16);
        out[1] = (uint8_t)(value >> 8);
        out[2] = (uint8_t)value;
    }
}

static int compare(uint32_t function, uint32_t left, uint32_t right)
{
    switch (function ? function : GL_LESS) {
    case GL_NEVER: return 0;
    case GL_LESS: return left < right;
    case GL_EQUAL: return left == right;
    case GL_LEQUAL: return left <= right;
    case GL_GREATER: return left > right;
    case GL_NOTEQUAL: return left != right;
    case GL_GEQUAL: return left >= right;
    case GL_ALWAYS: return 1;
    default: return 0;
    }
}

/* A blend factor for all four channels at once, one byte each in the
 * colour's layout.  The alpha byte is what the same function gives the
 * alpha channel, so a colour function and the separate alpha function
 * each take their own bytes from it. */
static inline uint32_t factor4(uint16_t function, uint32_t source, uint32_t destination)
{
    uint32_t source_alpha = (source & 0xffU) * 0x01010101U;
    uint32_t destination_alpha = (destination & 0xffU) * 0x01010101U;

    switch (function) {
    case GL_ZERO: return 0U;
    case GL_ONE: return 0xffffffffU;
    case GL_SRC_ALPHA: return source_alpha;
    case GL_ONE_MINUS_SRC_ALPHA: return ~source_alpha;
    case GL_DST_ALPHA: return destination_alpha;
    case GL_ONE_MINUS_DST_ALPHA: return ~destination_alpha;
    case GL_SRC_COLOR: return source;
    case GL_ONE_MINUS_SRC_COLOR: return ~source;
    case GL_DST_COLOR: return destination;
    case GL_ONE_MINUS_DST_COLOR: return ~destination;
    case GL_SRC_ALPHA_SATURATE: {
        uint32_t inverse = 255U - (destination & 0xffU);
        uint32_t alpha = source & 0xffU;

        return (alpha < inverse ? alpha : inverse) * 0x01010101U;
    }
    default: return 0U;
    }
}

/* Apply mul8 independently to bytes 0 and 2, using two 16-bit products. */
static inline uint32_t mul8_pair(uint32_t color, uint32_t factor)
{
    uint32_t p = (color & 0x00ff00ffU) * factor + 0x00800080U;
    p += (p >> 8) & 0x00ff00ffU;
    return (p >> 8) & 0x00ff00ffU;
}

/* Runs `expr` on each channel: s and d are the source and destination
 * bytes, sf and df their factors. */
#define BLEND_BYTES(expr) \
    do { \
        unsigned shift_; \
        for (shift_ = 0U; shift_ < 32U; shift_ += 8U) { \
            uint8_t s = (uint8_t)(source >> shift_), d = (uint8_t)(destination >> shift_); \
            uint8_t sf = (uint8_t)(source_factor >> shift_); \
            uint8_t df = (uint8_t)(destination_factor >> shift_); \
            (void)sf; (void)df; \
            out |= (uint32_t)(uint8_t)(expr) << shift_; \
        } \
    } while (0)

/* GL blending of a source over a destination colour, 8 bits a channel.
 * The factors are computed for all channels at once, the alpha byte with
 * the separate alpha functions (GL_SRC_ALPHA_SATURATE is 1 for alpha). */
static uint32_t blend(uint32_t source, uint32_t destination)
{
    uint32_t source_factor = 0U, destination_factor = 0U, out = 0U;
    uint16_t equation = g_state.blend_equation;

    if (equation == GL_FUNC_ADD &&
        g_state.blend_src == GL_SRC_ALPHA && g_state.blend_src_alpha == GL_SRC_ALPHA &&
        g_state.blend_dst == GL_ONE_MINUS_SRC_ALPHA && g_state.blend_dst_alpha == GL_ONE_MINUS_SRC_ALPHA) {
        uint32_t alpha = source & 0xffU, inverse = 255U - alpha;
        /* Each rounded product is at most its factor, so the sums fit in bytes. */
        uint32_t even = mul8_pair(source, alpha) + mul8_pair(destination, inverse);
        uint32_t odd = mul8_pair(source >> 8, alpha) + mul8_pair(destination >> 8, inverse);
        return even | (odd << 8);
    }
    if (equation != GL_MIN && equation != GL_MAX) {
        source_factor = (factor4(g_state.blend_src, source, destination) & 0xffffff00U) |
            (g_state.blend_src_alpha == GL_SRC_ALPHA_SATURATE ? 0xffU :
             factor4(g_state.blend_src_alpha, source, destination) & 0xffU);
        destination_factor = (factor4(g_state.blend_dst, source, destination) & 0xffffff00U) |
            (factor4(g_state.blend_dst_alpha, source, destination) & 0xffU);
    }
    switch (equation) {
    case GL_FUNC_ADD:
        BLEND_BYTES(satadd(mul8(s, sf), mul8(d, df)));
        break;
    case GL_MIN:
        BLEND_BYTES(s < d ? s : d);
        break;
    case GL_MAX:
        BLEND_BYTES(s > d ? s : d);
        break;
    case GL_FUNC_SUBTRACT:
        BLEND_BYTES(mul8(s, sf) > mul8(d, df) ? mul8(s, sf) - mul8(d, df) : 0);
        break;
    case GL_FUNC_REVERSE_SUBTRACT:
        BLEND_BYTES(mul8(d, df) > mul8(s, sf) ? mul8(d, df) - mul8(s, sf) : 0);
        break;
    default:
        break;
    }
    return out;
}

#undef BLEND_BYTES

static uint32_t apply_fog(uint32_t color, float eye_distance)
{
    float factor_value;
    uint32_t fog_color;

    if (!(g_state.enabled_flags & ZZ9K_MGL_STATE_FOG))
        return color;
    eye_distance = fabsf(eye_distance);
    if (g_state.fog_mode == GL_EXP) {
        factor_value = expf(-g_state.fog_density * eye_distance);
    } else if (g_state.fog_mode == GL_EXP2) {
        float density_distance = g_state.fog_density * eye_distance;
        factor_value = expf(-(density_distance * density_distance));
    } else {
        factor_value = g_state.fog_end == g_state.fog_start ?
            (eye_distance < g_state.fog_end ? 1.0f : 0.0f) :
            (g_state.fog_end - eye_distance) / (g_state.fog_end - g_state.fog_start);
    }
    factor_value = clamp01(factor_value);
    fog_color = g_state.fog_color;
    float r = (float)channel(fog_color, 24U) + ((float)channel(color, 24U) - (float)channel(fog_color, 24U)) * factor_value;
    float g = (float)channel(fog_color, 16U) + ((float)channel(color, 16U) - (float)channel(fog_color, 16U)) * factor_value;
    float b = (float)channel(fog_color, 8U) + ((float)channel(color, 8U) - (float)channel(fog_color, 8U)) * factor_value;
    return rgba((uint8_t)(r + 0.5f), (uint8_t)(g + 0.5f), (uint8_t)(b + 0.5f),
                channel(color, 0U));
}

static uint32_t mask_color(uint32_t old, uint32_t value)
{
    uint32_t mask = g_state.color_mask & 0xfU;
    if (!(mask & 1U)) value = (value & 0x00ffffffU) | (old & 0xff000000U);
    if (!(mask & 2U)) value = (value & 0xff00ffffU) | (old & 0x00ff0000U);
    if (!(mask & 4U)) value = (value & 0xffff00ffU) | (old & 0x0000ff00U);
    if (!(mask & 8U)) value = (value & 0xffffff00U) | (old & 0x000000ffU);
    return value;
}

/* ---- Wire stencil, logic op and polygon stipple ---------------------------
 * Only the CPU renders these (ZZ9K_MGL_FEATURE_*): the fast triangle loops
 * and RasterIX are bypassed while any of them is on.  The stencil buffer is
 * the context's 8-bit buffer, rows top-down like the colour target. */
#define FRAGMENT_FEATURES (ZZ9K_MGL_FEATURE_STENCIL | ZZ9K_MGL_FEATURE_LOGIC_OP | \
                           ZZ9K_MGL_FEATURE_STIPPLE)
/* With the stencil test a fragment that fails the depth test still reaches
 * the stencil update; its depth value carries this bit instead. */
#define FRAGMENT_DEPTH_FAIL 0x80000000U

/* Pattern of the filled polygon being rasterized, NULL when not stippled. */
static const uint32_t *g_stipple;

static const uint32_t *fill_stipple(void)
{
    return (g_state.feature_flags & ZZ9K_MGL_FEATURE_STIPPLE) && g_mw_state ?
           g_mw_state->polygon_stipple : NULL;
}

/* Window row y counts from the bottom; the target's rows from the top. */
static inline uint32_t stipple_row(int y)
{
    return g_stipple[((uint32_t)g_buffers.height - 1U - (uint32_t)y) & 31U];
}

static inline int stipple_keeps(int x, uint32_t row)
{
    return (int)((row >> (31U - ((uint32_t)x & 31U))) & 1U);
}

static uint8_t stencil_ref(void)
{
    int32_t ref = g_mw_state->stencil_ref;

    return (uint8_t)(ref < 0 ? 0 : ref > 255 ? 255 : ref);
}

static uint8_t stencil_apply(uint32_t op, uint8_t value, uint8_t ref)
{
    switch (op) {
    case MW_GL_ZERO: return 0U;
    case MW_GL_REPLACE: return ref;
    case MW_GL_INCR: return value == 255U ? 255U : (uint8_t)(value + 1U);
    case MW_GL_DECR: return value == 0U ? 0U : (uint8_t)(value - 1U);
    case MW_GL_INVERT: return (uint8_t)~value;
    default: return value; /* GL_KEEP */
    }
}

/* Stencil test and update of a fragment that passed the alpha test.  Returns
 * 1 when it passes both the stencil and the depth test. */
static int fragment_stencil(uint32_t index, uint32_t depth_value)
{
    const mw_state *s = g_mw_state;
    uint8_t *at = g_buffers.stencil8 + index;
    uint8_t ref = stencil_ref();
    uint8_t mask = (uint8_t)s->stencil_value_mask;
    uint8_t write = (uint8_t)s->stencil_writemask;
    uint32_t op;
    int pass = 0;

    if (!compare(s->stencil_func, ref & mask, *at & mask))
        op = s->stencil_fail;
    else if (depth_value & FRAGMENT_DEPTH_FAIL)
        op = s->stencil_zfail;
    else {
        op = s->stencil_zpass;
        pass = 1;
    }
    *at = (uint8_t)((*at & ~write) | (stencil_apply(op, *at, ref) & write));
    return pass;
}

/* GL_CLEAR (0x1500) .. GL_SET (0x150f) on whole stored words: the operation
 * is bitwise, so it gives the same high bits as one on an RGB565 target. */
static uint32_t logic_op(uint32_t op, uint32_t s, uint32_t d)
{
    switch (op & 0xfU) {
    case 0x0U: return 0U;
    case 0x1U: return s & d;
    case 0x2U: return s & ~d;
    case 0x3U: return s;
    case 0x4U: return ~s & d;
    case 0x5U: return d;
    case 0x6U: return s ^ d;
    case 0x7U: return s | d;
    case 0x8U: return ~(s | d);
    case 0x9U: return ~(s ^ d);
    case 0xaU: return ~d;
    case 0xbU: return s | ~d;
    case 0xcU: return ~s;
    case 0xdU: return ~s | d;
    case 0xeU: return ~(s & d);
    default: return 0xffffffffU;
    }
}

static int fragment_in_scissor(int x, int y)
{
    int32_t left, top;

    if (!(g_state.enabled_flags & ZZ9K_MGL_STATE_SCISSOR_TEST))
        return 1;
    left = g_state.scissor_x;
    top = (int32_t)g_buffers.height - g_state.scissor_y - g_state.scissor_h;
    return x >= left && x < left + g_state.scissor_w && y >= top && y < top + g_state.scissor_h;
}

/* Depth test of a fragment with window depth `depth_value`.  Returns 0 when
 * it is rejected; with the stencil test the result is kept in the value. */
static int fragment_depth_test(uint32_t index, uint32_t *depth_value)
{
    if (compare(g_state.depth_func, *depth_value, depth_get(index)))
        return 1;
    if (!(g_state.feature_flags & ZZ9K_MGL_FEATURE_STENCIL))
        return 0;
    *depth_value |= FRAGMENT_DEPTH_FAIL;
    return 1;
}

/* Scissor, stipple, depth range and depth test of one fragment.  Returns 0
 * when it is rejected; otherwise `index` is its pixel and `depth_value` its
 * depth. */
static int fragment_depth(int x, int y, float z, float polygon_offset,
                          uint32_t *out_index, uint32_t *out_depth)
{
    uint32_t index;
    uint32_t depth_value;
    float ranged_depth;

    if (x < 0 || y < 0 || x >= g_buffers.width || y >= g_buffers.height ||
        z < 0.0f || z > 1.0f || !fragment_in_scissor(x, y) ||
        (g_stipple && !stipple_keeps(x, stipple_row(y))))
        return 0;
    index = (uint32_t)y * g_buffers.width + (uint32_t)x;
    if (g_state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_TEST) {
        if (g_state.depth_offset == 0.0f && polygon_offset == 0.0f && (z == 0.0f || z == 1.0f)) {
            uint32_t endpoint = z == 0.0f ? g_state.depth_near : g_state.depth_far;
            if (endpoint > 0x00ffffffU) endpoint = 0x00ffffffU;
            depth_value = g_depth_bits == 24U ? endpoint :
                (uint32_t)((double)endpoint * 65535.0 / 16777215.0 + 0.5);
        } else {
            ranged_depth = ((float)g_state.depth_near + z * ((float)g_state.depth_far - g_state.depth_near)) / 16777215.0f;
            ranged_depth = clamp01(ranged_depth + g_state.depth_offset + polygon_offset);
            depth_value = (uint32_t)(ranged_depth * depth_max() + 0.5f);
            if (depth_value > depth_max()) depth_value = depth_max();
        }
        if (!fragment_depth_test(index, &depth_value))
            return 0;
    } else {
        depth_value = 0;
    }
    *out_index = index;
    *out_depth = depth_value;
    return 1;
}

/* Alpha test and stencil test of a fragment.  Returns 0 when it is dropped. */
static int fragment_tests(uint32_t index, uint32_t depth_value, uint32_t color)
{
    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_ALPHA_TEST) &&
        !compare(g_state.alpha_func ? g_state.alpha_func : GL_ALWAYS, channel(color, 0U),
                 g_state.alpha_ref > 255U ? g_state.alpha_ref >> 8 : g_state.alpha_ref))
        return 0;
    return !(g_state.feature_flags & ZZ9K_MGL_FEATURE_STENCIL) ||
           fragment_stencil(index, depth_value);
}

static inline uint32_t target_color(uint32_t color)
{
    return g_buffers.convert_color ? g_buffers.convert_color(g_buffers.color_format, color) : color;
}

static inline void store_color(uint32_t *dst, uint32_t color, uint32_t mask)
{
    color = target_color(color);
    *dst = mask == 0xfU ? color : mask_color(*dst, color);
}

/* Put each attachment integer in its byte lane for the bitwise operation,
 * then expand the result for storage. Expanded destination bytes already
 * hold the attachment integer in their high bits. */
static uint32_t target_logic_color(uint32_t op, uint32_t source, uint32_t dest)
{
    uint32_t format = g_buffers.color_format;
    uint32_t widths = format & 0xffffU;
    uint32_t result, bits;
    unsigned shift;

    for (bits = widths, shift = 0U; bits; bits >>= 4U, shift += 8U) {
        uint32_t n = bits & 15U;

        if (n < 8U) {
            uint32_t lane = 0xffU << shift;
            uint32_t max = (1U << n) - 1U;

            source = (source & ~lane) | (mw_color_quantize(channel(source, shift), max) << shift);
            dest = (dest & ~lane) | ((uint32_t)(channel(dest, shift) >> (8U - n)) << shift);
        }
    }
    result = logic_op(op, source, dest);
    for (bits = widths, shift = 0U; bits; bits >>= 4U, shift += 8U) {
        uint32_t n = bits & 15U;

        if (n < 8U) {
            uint32_t max = (1U << n) - 1U;
            uint32_t expanded = mw_color_expand((result >> shift) & max, max);

            result = (result & ~(0xffU << shift)) | (expanded << shift);
        }
    }
    return mw_texmgr_apply_class(result, (uint8_t)(format >> 16U));
}

static inline void store_shaded_color(uint32_t *dst, uint32_t color, uint32_t mask, int logic)
{
    if (logic) {
        uint32_t op = g_mw_state->logic_op;

        color = g_buffers.convert_color ? target_logic_color(op, color, *dst) : logic_op(op, color, *dst);
        *dst = mask == 0xfU ? color : mask_color(*dst, color);
    } else {
        if (g_state.enabled_flags & ZZ9K_MGL_STATE_BLEND)
            color = blend(color, *dst);
        store_color(dst, color, mask);
    }
}

/* Depth write, then blend or logic op and colour write. */
static void fragment_store(uint32_t index, uint32_t depth_value, uint32_t color)
{
    uint32_t mask = g_state.color_mask & 0xfU;
    uint32_t *dst = g_buffers.color + index;

    if ((g_state.enabled_flags & (ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE)) ==
        (ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE))
        depth_put(index, depth_value);
    /* Masking color output must not bypass alpha rejection or depth writes. */
    if (mask == 0U)
        return;
    store_shaded_color(dst, color, mask, g_state.feature_flags & ZZ9K_MGL_FEATURE_LOGIC_OP);
}

/* Alpha test, stencil, fog, depth write, blend and colour write of a textured
 * fragment.  Fog leaves alpha alone, so it can follow the alpha test. */
static void fragment_output(uint32_t index, uint32_t depth_value, uint32_t color, float fog_coord)
{
    if (fragment_tests(index, depth_value, color))
        fragment_store(index, depth_value, apply_fog(color, fog_coord));
}

static void fragment(int x, int y, float z, float u0, float v0, float u1, float v1,
                     float fog_coord, uint32_t color, const TextureGradient *gradients,
                     float polygon_offset)
{
    uint32_t index;
    uint32_t depth_value;

    if (!fragment_depth(x, y, z, polygon_offset, &index, &depth_value))
        return;
    color = apply_texture(0U, u0, v0, color, gradients);
    color = apply_texture(1U, u1, v1, color, gradients ? &gradients[1] : NULL);
    fragment_output(index, depth_value, color, fog_coord);
}

static uint32_t pixel_depth_get(uint32_t index)
{
    const uint8_t *p = g_buffers.depth + index * 2U;

    return g_rix_depth_z16 ? (uint32_t)p[0] | (uint32_t)p[1] << 8U :
        depth_get(index);
}

static void pixel_depth_put(uint32_t index, uint32_t value)
{
    if (g_rix_depth_z16) {
        uint8_t *p = g_buffers.depth + index * 2U;

        p[0] = (uint8_t)value;
        p[1] = (uint8_t)(value >> 8U);
    } else {
        depth_put(index, value);
    }
}

static uint32_t pixel_color565_get(const uint16_t *target)
{
    uint16_t value = *target;

    if (g_rix.driver.color_byte_swap)
        value = __builtin_bswap16(value);
    return rgba(expand5((uint8_t)(value >> 11U)),
                expand6((uint8_t)((value >> 5U) & 63U)),
                expand5((uint8_t)(value & 31U)), 255U);
}

static void pixel_color565_put(uint16_t *target, uint32_t color)
{
    uint16_t value = (uint16_t)(((color >> 16U) & 0xf800U) |
                                ((color >> 13U) & 0x07e0U) |
                                ((color >> 11U) & 0x001fU));

    *target = g_rix.driver.color_byte_swap ? __builtin_bswap16(value) : value;
}

/* The caller owns the aligned attachment base. Clip at its allocation
 * boundary so a direct display lease can validate the cache operation. */
static size_t pixel_cache_span(uintptr_t *address, size_t bytes, uintptr_t limit)
{
    const uintptr_t mask = MINIGL_RIX_COLOR_CACHE_LINE_BYTES - 1U;
    uintptr_t end = (*address + bytes + mask) & ~mask;

    *address &= ~mask;
    return (end < limit ? end : limit) - *address;
}

/* Intersect in window coordinates before computing source offsets. Keep
 * framebuffer storage top-down and unpack rows bottom-up. */
int minigl_raster_draw_pixels(const MiniGLRasterPixels *p)
{
    const uint32_t flags = g_state.enabled_flags;
    const uint32_t mask = g_state.color_mask & 0xfU;
    const int upload_depth = p->kind == MINIGL_PIXELS_DEPTH16;
    const int test_depth = (flags & ZZ9K_MGL_STATE_DEPTH_TEST) != 0U;
    const int write_depth = test_depth && (flags & ZZ9K_MGL_STATE_DEPTH_WRITE);
    const int color565 = rix_target_is_rgb565() || target_is_rgb565_only(&g_buffers);
    /* The window's native image path retains its existing blend-only behaviour. */
    const int logic = g_buffers.cpu_only && (g_state.feature_flags & ZZ9K_MGL_FEATURE_LOGIC_OP);
    const int write_color = !upload_depth && (color565 ? (mask & 7U) : mask);
    const int write_color_dma = write_color && color565;
    const int write_depth_dma = write_depth && g_rix_depth_z16;
    uint32_t z = 0U, row_bytes;
    int x0 = 0, y0 = 0, x1 = g_buffers.width, y1 = g_buffers.height;
    int source_x, source_y;
    double x, y;

    if (!ready() || (flags & (ZZ9K_MGL_STATE_STENCIL_TEST | ZZ9K_MGL_STATE_FOG)) ||
        (color565 && (mask & 7U) != 0U && (mask & 7U) != 7U))
        return 0;
    if (upload_depth && (!write_depth || g_state.depth_func != GL_ALWAYS || mask ||
                         (flags & (ZZ9K_MGL_STATE_ALPHA_TEST | ZZ9K_MGL_STATE_BLEND))))
        return 0;
    if (((color565 || g_rix_depth_z16) && !minigl_rix_backend_available(&g_rix)) ||
        !isfinite(p->x) || !isfinite(p->y))
        return 0;
    if (!write_color && !write_depth)
        return 1;

    if (flags & ZZ9K_MGL_STATE_SCISSOR_TEST) {
        x0 = g_state.scissor_x;
        y0 = g_state.scissor_y;
        x1 = x0 + g_state.scissor_w;
        y1 = y0 + g_state.scissor_h;
    }
    x = floor(p->x);
    y = floor(p->y);
    if (x >= x1 || y >= y1 || x + p->width <= x0 || y + p->height <= y0)
        return 1;
    if (x > x0) x0 = (int)x;
    if (y > y0) y0 = (int)y;
    if (x + p->width < x1) x1 = (int)(x + p->width);
    if (y + p->height < y1) y1 = (int)(y + p->height);
    if (x0 >= x1 || y0 >= y1)
        return 1;
    source_x = x0 - (int)x;
    source_y = y0 - (int)y;
    row_bytes = (uint32_t)(x1 - x0) * 2U;

    /* Retire work on the shared depth owner as well as the colour target.
     * An RGB565/Z16 span can share its first or last cache line with an
     * untouched pixel: invalidate before touching either attachment, then
     * clean modified lines before the renderer can use them again. */
    if (!minigl_raster_drain())
        return 0;
    if (test_depth && !upload_depth) {
        uint32_t max = g_rix_depth_z16 ? 65535U : depth_max();

        z = (uint32_t)(p->z * max + 0.5);
    }
    for (int window_y = y0; window_y < y1; ++window_y, ++source_y) {
        uint32_t screen_y = (uint32_t)g_buffers.height - 1U - (uint32_t)window_y;
        uint32_t index = screen_y * g_buffers.width + (uint32_t)x0;
        const uint8_t *src = p->source + (size_t)source_y * p->stride;
        uint16_t *target565 = (uint16_t *)(void *)g_buffers.color + index;
        uint8_t *target_depth = g_rix_depth_z16 ? g_buffers.depth + index * 2U : NULL;

        uintptr_t color_cache = (uintptr_t)target565, depth_cache = (uintptr_t)target_depth;
        size_t color_cache_bytes = row_bytes, depth_cache_bytes = row_bytes;

        if (write_color_dma)
            color_cache_bytes = pixel_cache_span(&color_cache, row_bytes,
                (uintptr_t)g_buffers.color + g_buffers.color_bytes);
        if (test_depth && g_rix_depth_z16)
            depth_cache_bytes = pixel_cache_span(&depth_cache, row_bytes,
                (uintptr_t)g_buffers.depth + g_buffers.depth_bytes);
        if (g_rix.platform.cache_invalidate) {
            if (write_color_dma)
                g_rix.platform.cache_invalidate(g_rix.platform.context, color_cache, color_cache_bytes);
            if (test_depth && g_rix_depth_z16)
                g_rix.platform.cache_invalidate(g_rix.platform.context, depth_cache, depth_cache_bytes);
        }
        if (upload_depth) {
            src += (size_t)source_x * 2U;
            if (g_rix_depth_z16 && p->reverse == (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)) {
                memcpy(target_depth, src, row_bytes);
            } else {
                for (int i = x0; i < x1; ++i, src += 2U, ++index) {
                    uint16_t value;
                    uint32_t mapped;

                    memcpy(&value, src, sizeof(value));
                    if (p->reverse)
                        value = __builtin_bswap16(value);
                    mapped = value;
                    if (!g_rix_depth_z16 && g_depth_bits == 24U)
                        mapped = (mapped << 8U) + (mapped * 255U + 32767U) / 65535U;
                    pixel_depth_put(index, mapped);
                }
            }
        } else {
            uint32_t source_col = (uint32_t)source_x;

            for (int i = x0; i < x1; ++i, ++index, ++source_col) {
                uint32_t color;

                if (p->kind == MINIGL_PIXELS_BITMAP) {
                    uint32_t bit = source_col + p->bit_offset;
                    uint32_t shift = p->reverse ? bit & 7U : 7U - (bit & 7U);

                    if (!(src[bit / 8U] & (1U << shift)))
                        continue;
                    color = p->color;
                } else if (p->kind == MINIGL_PIXELS_RGBA8) {
                    const uint8_t *s = src + (size_t)source_col * 4U;

                    color = rgba(s[0], s[1], s[2], s[3]);
                } else {
                    uint8_t l = src[source_col];

                    color = rgba(l, l, l, 255U);
                }
                if ((flags & ZZ9K_MGL_STATE_ALPHA_TEST) &&
                    !compare(g_state.alpha_func, channel(color, 0U), g_state.alpha_ref))
                    continue;
                if (test_depth && !compare(g_state.depth_func, z, pixel_depth_get(index)))
                    continue;
                if (write_depth)
                    pixel_depth_put(index, z);
                if (write_color) {
                    if (color565) {
                        uint16_t *out = target565 + (i - x0);

                        if (flags & ZZ9K_MGL_STATE_BLEND)
                            color = blend(color, pixel_color565_get(out));
                        pixel_color565_put(out, color);
                    } else {
                        store_shaded_color(g_buffers.color + index, color, mask, logic);
                    }
                }
            }
        }
        if (g_rix.platform.cache_clean) {
            if (write_color_dma)
                g_rix.platform.cache_clean(g_rix.platform.context, color_cache, color_cache_bytes);
            if (write_depth_dma)
                g_rix.platform.cache_clean(g_rix.platform.context, depth_cache, depth_cache_bytes);
        }
    }
    if (write_color_dma || write_depth_dma)
        minigl_platform_barrier(NULL);
    if (minigl_rix_backend_available(&g_rix)) {
        if (write_color && !write_color_dma)
            rix_cpu_dirty_note(g_buffers.color, pixels() * 2U);
        if (write_depth && !write_depth_dma)
            rix_cpu_dirty_note(g_buffers.depth, pixels() * 2U);
    }
    if (write_color)
        mark_dirty(x0, (int)g_buffers.height - y1, x1 - 1,
                   (int)g_buffers.height - y0 - 1);
    return 1;
}

static uint32_t color_lerp(uint32_t a, uint32_t b, float amount)
{
    amount = clamp01(amount);
    return rgba((uint8_t)(channel(a, 24U) + (channel(b, 24U) - channel(a, 24U)) * amount),
                (uint8_t)(channel(a, 16U) + (channel(b, 16U) - channel(a, 16U)) * amount),
                (uint8_t)(channel(a, 8U) + (channel(b, 8U) - channel(a, 8U)) * amount),
                (uint8_t)(channel(a, 0U) + (channel(b, 0U) - channel(a, 0U)) * amount));
}

/* `with_color` false leaves the interpolated `color` field at a's value:
 * triangle, quad and polygon callers replace `color` with the front or back
 * colour before anything reads it, while lines interpolate it.  A vertex
 * whose front and back colours match on both ends gets one colour lerp for
 * both. */
static void lerp_vertex_into(Vertex *out, const Vertex *a, const Vertex *b, float amount,
                             int with_color)
{
    amount = clamp01(amount);
    out->x = a->x + (b->x - a->x) * amount;
    out->y = a->y + (b->y - a->y) * amount;
    out->z = a->z + (b->z - a->z) * amount;
    out->w = a->w + (b->w - a->w) * amount;
    if (g_user_clip_mask) {
        for (unsigned i = 0U; i < 4U; ++i)
            out->eye[i] = a->eye[i] + (b->eye[i] - a->eye[i]) * amount;
    } else {
        out->inv_w = out->sx = out->sy = out->sz = 0.0f;
    }
    out->u0 = a->u0 + (b->u0 - a->u0) * amount;
    out->v0 = a->v0 + (b->v0 - a->v0) * amount;
    out->q0 = a->q0 + (b->q0 - a->q0) * amount;
    out->u1 = a->u1 + (b->u1 - a->u1) * amount;
    out->v1 = a->v1 + (b->v1 - a->v1) * amount;
    out->q1 = a->q1 + (b->q1 - a->q1) * amount;
    out->fog_coord = a->fog_coord + (b->fog_coord - a->fog_coord) * amount;
    out->color = with_color ? color_lerp(a->color, b->color, amount) : a->color;
    out->front_color = color_lerp(a->front_color, b->front_color, amount);
    out->back_color = (a->front_color == a->back_color && b->front_color == b->back_color) ?
                      out->front_color : color_lerp(a->back_color, b->back_color, amount);
    out->flat_color = a->flat_color;
    if (g_ext.active) {
        unsigned unit, component;

        out->r0 = a->r0 + (b->r0 - a->r0) * amount;
        out->r1 = a->r1 + (b->r1 - a->r1) * amount;
        for (unit = 0U; unit < 4U; ++unit)
            for (component = 0U; component < 4U; ++component)
                out->tcx[unit][component] = a->tcx[unit][component] +
                    (b->tcx[unit][component] - a->tcx[unit][component]) * amount;
    }
    if (g_ext.active || g_rix_secondary) {
        out->spec = with_color ? color_lerp(a->spec, b->spec, amount) : a->spec;
        out->front_spec = color_lerp(a->front_spec, b->front_spec, amount);
        out->back_spec = (a->front_spec == a->back_spec && b->front_spec == b->back_spec) ?
                         out->front_spec : color_lerp(a->back_spec, b->back_spec, amount);
        out->flat_spec = a->flat_spec;
    }
    if (__builtin_expect(g_cube_rix, 0))
        out->r0 = a->r0 + (b->r0 - a->r0) * amount;
}

static Vertex lerp_vertex(const Vertex *a, const Vertex *b, float amount)
{
    Vertex out;

    lerp_vertex_into(&out, a, b, amount, 1);
    return out;
}

static inline float user_clip_distance(const Vertex *vertex, unsigned index)
{
    const float *equation = g_mw_state->user_clip_plane[index];

    return equation[0] * vertex->eye[0] + equation[1] * vertex->eye[1] +
           equation[2] * vertex->eye[2] + equation[3] * vertex->eye[3];
}

static inline float plane(const Vertex *vertex, unsigned index)
{
    switch (index) {
    case 0U: return vertex->x + vertex->w;
    case 1U: return vertex->w - vertex->x;
    case 2U: return vertex->y + vertex->w;
    case 3U: return vertex->w - vertex->y;
    case 4U: return vertex->z + vertex->w;
    case 5U: return vertex->w - vertex->z;
    default: return user_clip_distance(vertex, index - 6U);
    }
}
static inline unsigned vertex_outcode(const Vertex *v)
{
    float w = v->w;
    float x = v->x;
    float y = v->y;
    float z = v->z;
    unsigned code = 0U;
    if (x + w < 0.0f) code |= 1U << 0;
    if (w - x < 0.0f) code |= 1U << 1;
    if (y + w < 0.0f) code |= 1U << 2;
    if (w - y < 0.0f) code |= 1U << 3;
    if (z + w < 0.0f) code |= 1U << 4;
    if (w - z < 0.0f) code |= 1U << 5;
    for (unsigned mask = g_user_clip_mask; mask; mask &= mask - 1U) {
        unsigned index = (unsigned)__builtin_ctz(mask);

        if (!(user_clip_distance(v, index) >= 0.0f))
            code |= 1U << (6U + index);
    }
    return code;
}


/* Clip against the frustum and any enabled user planes. Compute each
 * surviving vertex's distance once per plane and alternate output buffers. */
static unsigned clip_polygon_ex(const Vertex *in, unsigned count, Vertex *out, int with_color)
{
    Vertex scratch[CLIP_MAX_VERTICES];
    float distance[CLIP_MAX_VERTICES];
    const Vertex *current = in;
    Vertex *target = scratch;
    unsigned any = 0U;
    unsigned all = 63U | (g_user_clip_mask << 6U);
    unsigned index;

    if (count < 2U || count + 6U > CLIP_MAX_VERTICES) {
        g_error |= RASTER_ERR_MEMORY;
        return 0U;
    }
    for (index = 0U; index < count; ++index) {
        unsigned code = vertex_outcode(&in[index]);
        any |= code;
        all &= code;
    }
    if (all)
        return 0U;
    while (any) {
        unsigned plane_index = (unsigned)__builtin_ctz(any);
        unsigned result_count = 0U;
        int all_inside = 1;

        any &= any - 1U;
        for (index = 0U; index < count; ++index) {
            distance[index] = plane(&current[index], plane_index);
            if (!(distance[index] >= 0.0f))
                all_inside = 0;
        }
        if (all_inside)
            continue;
        for (index = 0U; index < count; ++index) {
            unsigned next = index + 1U == count ? 0U : index + 1U;
            float start_distance = distance[index];
            float end_distance = distance[next];
            int start_inside = start_distance >= 0.0f;
            int end_inside = end_distance >= 0.0f;

            if (start_inside) {
                if (result_count >= CLIP_MAX_VERTICES) {
                    g_error |= RASTER_ERR_MEMORY;
                    return 0U;
                }
                target[result_count++] = current[index];
            }
            if (start_inside != end_inside) {
                if (result_count >= CLIP_MAX_VERTICES) {
                    g_error |= RASTER_ERR_MEMORY;
                    return 0U;
                }
                lerp_vertex_into(&target[result_count++], &current[index], &current[next],
                                 start_distance / (start_distance - end_distance), with_color);
            }
        }
        count = result_count;
        if (!count)
            break;
        if (current == in) {
            current = scratch;
            target = out;
        } else {
            const Vertex *finished = target;

            target = (Vertex *)(uintptr_t)current;
            current = finished;
        }
    }
    if (count && current != out)
        memcpy(out, current, count * sizeof(*out));
    return count;
}

static unsigned clip_polygon(const Vertex *in, unsigned count, Vertex *out)
{
    return clip_polygon_ex(in, count, out, 1);
}

static int project(Vertex *vertex)
{
    float inverse_w;
    float gl_y;

    if (vertex->w == 0.0f || !isfinite(vertex->w) ||
        !isfinite(vertex->x) || !isfinite(vertex->y) || !isfinite(vertex->z))
        return 0;
    inverse_w = 1.0f / vertex->w;
    vertex->inv_w = inverse_w;
    vertex->sx = (vertex->x * inverse_w + 1.0f) * 0.5f * g_state.viewport_w + g_state.viewport_x;
    gl_y = (vertex->y * inverse_w + 1.0f) * 0.5f * g_state.viewport_h + g_state.viewport_y;
    vertex->sy = (float)g_buffers.height - gl_y;
    vertex->sz = vertex->z * inverse_w * 0.5f + 0.5f;
    return (float_bits(vertex->sx) & 0x7fffffffU) <= float_bits((float)RASTER_SCREEN_COORD_LIMIT) &&
           (float_bits(vertex->sy) & 0x7fffffffU) <= float_bits((float)RASTER_SCREEN_COORD_LIMIT) &&
           (float_bits(vertex->sz) & 0x7fffffffU) < 0x7f800000U;
}

static void texture_matrix(unsigned unit, float *u, float *v, float r, float *q)
{
    if (g_matrix_is_identity[2U + unit])
        return;
    const float *matrix = g_matrix[2U + unit];
    float input_u = *u;
    float input_v = *v;
    float input_r = r;
    float input_q = *q;

    *u = input_u * matrix[0] + input_v * matrix[4] + input_r * matrix[8] + input_q * matrix[12];
    *v = input_u * matrix[1] + input_v * matrix[5] + input_r * matrix[9] + input_q * matrix[13];
    *q = input_u * matrix[3] + input_v * matrix[7] + input_r * matrix[11] + input_q * matrix[15];
}

#if defined(__ARM_NEON)
static inline int float_neon_ok(float f)
{
    return !exponent_only_invalid(float_bits(f));
}

static inline int neon_input_ok(float x, float y, float z, float w)
{
    return float_neon_ok(x) && float_neon_ok(y) && float_neon_ok(z) && float_neon_ok(w);
}
#endif

static void transform_mvp(const float *matrix, float x, float y, float z, float w, float out[4])
{
#if defined(__ARM_NEON)
    if (g_mvp_neon_ok && neon_input_ok(x, y, z, w)) {
        float32x4_t value = vmulq_n_f32(vld1q_f32(matrix), x);
        value = vmlaq_n_f32(value, vld1q_f32(matrix + 4U), y);
        value = vmlaq_n_f32(value, vld1q_f32(matrix + 8U), z);
        value = vmlaq_n_f32(value, vld1q_f32(matrix + 12U), w);
        vst1q_f32(out, value);
        return;
    }
#endif
    out[0] = x * matrix[0] + y * matrix[4] + z * matrix[8] + w * matrix[12];
    out[1] = x * matrix[1] + y * matrix[5] + z * matrix[9] + w * matrix[13];
    out[2] = x * matrix[2] + y * matrix[6] + z * matrix[10] + w * matrix[14];
    out[3] = x * matrix[3] + y * matrix[7] + z * matrix[11] + w * matrix[15];
}

#if defined(__ARM_NEON)
/* Four-lane form of float_neon_ok: every lane is zero or a normal number. */
static inline int neon_vec_ok(float32x4_t value)
{
    uint32x4_t magnitude = vandq_u32(vreinterpretq_u32_f32(value), vdupq_n_u32(0x7fffffffU));
    uint32x4_t normal = vcltq_u32(vsubq_u32(magnitude, vdupq_n_u32(0x00800000U)),
                                  vdupq_n_u32(0x7f000000U));
    uint32x4_t ok = vorrq_u32(vceqq_u32(magnitude, vdupq_n_u32(0U)), normal);
    uint32x2_t both = vpmin_u32(vget_low_u32(ok), vget_high_u32(ok));

    both = vpmin_u32(both, both);
    return vget_lane_u32(both, 0) != 0U;
}
#endif

/* transform_mvp of an object-space position into four clip floats. */
static inline void transform_xyzw(const float *v, float *clip_out)
{
#if defined(__ARM_NEON)
    if (g_mvp_neon_ok) {
        float32x4_t position = vld1q_f32(v);

        if (neon_vec_ok(position)) {
            float32x2_t low = vget_low_f32(position);
            float32x2_t high = vget_high_f32(position);
            float32x4_t value = vmulq_lane_f32(vld1q_f32(g_mvp), low, 0);

            value = vmlaq_lane_f32(value, vld1q_f32(g_mvp + 4U), low, 1);
            value = vmlaq_lane_f32(value, vld1q_f32(g_mvp + 8U), high, 0);
            value = vmlaq_lane_f32(value, vld1q_f32(g_mvp + 12U), high, 1);
            vst1q_f32(clip_out, value);
            return;
        }
    }
#endif
    transform_mvp(g_mvp, v[0], v[1], v[2], v[3], clip_out);
}

static inline void transform_vertex(const float *v, Vertex *out)
{
    transform_xyzw(v, out->clip);
}

/* rgba((uint8_t)(clamp01(c[0]) * 255.0f + 0.5f), ...) for four floats.  The
 * mask keeps the lanes whose bits are at most +infinity (non-negative, not
 * NaN) and zeroes the rest, as clamp01 does (-0 included: both end as byte
 * 0); denormal lanes are flushed, which gives the same byte (a denormal
 * times 255 plus one half is one half).  The compare is done on the bits
 * because a float vector compare is lowered to scalar code unless the
 * compiler may ignore NaN semantics. */
#if defined(__ARM_NEON)
static inline uint32_t color_from_vector(float32x4_t value)
{
    uint32x4_t bits = vreinterpretq_u32_f32(value);
    uint32x4_t positive = vcleq_u32(bits, vdupq_n_u32(0x7f800000U));
    uint16x4_t half;
    uint8x8_t bytes;

    value = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(value), positive));
    value = vminq_f32(value, vdupq_n_f32(1.0f));
    value = vmulq_f32(value, vdupq_n_f32(255.0f));
    value = vaddq_f32(value, vdupq_n_f32(0.5f));
    half = vmovn_u32(vcvtq_u32_f32(value));
    bytes = vmovn_u16(vcombine_u16(half, half));
    return vget_lane_u32(vreinterpret_u32_u8(vrev32_u8(bytes)), 0);
}
#endif

static inline uint32_t color_from_floats(const float *c)
{
#if defined(__ARM_NEON)
    return color_from_vector(vld1q_f32(c));
#else
    return rgba((uint8_t)(clamp01(c[0]) * 255.0f + 0.5f),
                (uint8_t)(clamp01(c[1]) * 255.0f + 0.5f),
                (uint8_t)(clamp01(c[2]) * 255.0f + 0.5f),
                (uint8_t)(clamp01(c[3]) * 255.0f + 0.5f));
#endif
}

static int read_vertex(const uint8_t *source, uint16_t stride, Vertex *out)
{
    const float *modelview = g_matrix[0];
    const float *mvp = g_mvp;
    float x;
    float y;
    float z;

    if (stride != MINIGL_RASTER_VERTEX_STRIDE)
        return 0;
    if (g_trace_hook != NULL)
        g_trace_hook(1U);
    if (g_draw_attr_code & MINIGL_RASTER_ATTR_POSITION_INT32) {
        x = (float)(int32_t)be32(source);
        y = (float)(int32_t)be32(source + 4U);
        z = (float)(int32_t)be32(source + 8U);
    } else {
#if defined(__ARM_NEON)
        {
            float position[4];
            be_float4(source, position);
            x = position[0];
            y = position[1];
            z = position[2];
        }
#else
        x = bef(source);
        y = bef(source + 4U);
        z = bef(source + 8U);
#endif
    }
    {
        float input_w = bef(source + 44U);
        float eye_position[4];
        float clip_position[4];
        int lighting = minigl_lighting_enabled();
        int need_eye_position = lighting || (g_state.enabled_flags & ZZ9K_MGL_STATE_FOG);

        transform_mvp(mvp, x, y, z, input_w, clip_position);
        out->x = clip_position[0];
        out->y = clip_position[1];
        out->z = clip_position[2];
        out->w = clip_position[3];
        out->color = be32(source + 12U);
        if (need_eye_position) {
            eye_position[0] = x * modelview[0] + y * modelview[4] + z * modelview[8] + input_w * modelview[12];
            eye_position[1] = x * modelview[1] + y * modelview[5] + z * modelview[9] + input_w * modelview[13];
            eye_position[2] = x * modelview[2] + y * modelview[6] + z * modelview[10] + input_w * modelview[14];
            eye_position[3] = x * modelview[3] + y * modelview[7] + z * modelview[11] + input_w * modelview[15];
            out->fog_coord = eye_position[2];
        } else {
            out->fog_coord = 0.0f;
        }
        if (lighting) {
            float normal[3] = {bef(source + 32U), bef(source + 36U), bef(source + 40U)};
            minigl_lighting_shade(eye_position, normal, out->color, &out->front_color, &out->back_color);
        } else {
            out->front_color = out->color;
            out->back_color = out->color;
        }
        out->color = out->front_color;
        out->flat_color = out->front_color;
    }
    {
        float r0 = bef(source + 56U);
        float r1 = bef(source + 60U);
        float q0 = bef(source + 48U);
        float q1 = bef(source + 52U);
        out->u0 = bef(source + 16U);
        out->v0 = bef(source + 20U);
        out->q0 = q0;
        out->u1 = bef(source + 24U);
        out->v1 = bef(source + 28U);
        out->q1 = q1;
        if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0)
            texture_matrix(0U, &out->u0, &out->v0, r0, &out->q0);
        if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1)
            texture_matrix(1U, &out->u1, &out->v1, r1, &out->q1);
    }
    if (g_trace_hook != NULL)
        g_trace_hook(0U);
    return 1;
}

static int vertex_address(uint32_t base, uint32_t index, uint16_t stride, const uint8_t **out)
{
    uint64_t address = (uint64_t)base + (uint64_t)index * stride;

    if (stride != MINIGL_RASTER_VERTEX_STRIDE || address + stride > g_buffers.vertices_bytes)
        return 0;
    *out = g_buffers.vertices + (uint32_t)address;
    return 1;
}

static int fetch(uint16_t stride, uint32_t base, uint32_t index, Vertex *out)
{
    const uint8_t *source;

    if (!vertex_address(base, index, stride, &source) || !read_vertex(source, stride, out)) {
        g_error |= RASTER_ERR_VERTEX;
        return 0;
    }
    return 1;
}

static inline uint8_t round_byte(float value)
{
    if (!(value > 0.0f))
        return 0U; /* Includes NaN. */
    if (value >= 255.0f)
        return 255U;
    return (uint8_t)(value + 0.5f);
}

static uint32_t interp_color(const Vertex *a, const Vertex *b, const Vertex *c,
                             float wa, float wb, float wc, float denominator)
{
    const unsigned shifts[4] = {24U, 16U, 8U, 0U};
    uint8_t out[4];
    unsigned index;

    if (g_state.shade_model == GL_FLAT)
        return a->flat_color;
    for (index = 0U; index < 4U; ++index) {
        float value = (channel(a->color, shifts[index]) * wa * a->inv_w +
                       channel(b->color, shifts[index]) * wb * b->inv_w +
                       channel(c->color, shifts[index]) * wc * c->inv_w) / denominator;
        out[index] = round_byte(value);
    }
    return rgba(out[0], out[1], out[2], out[3]);
}

static float edge(const Vertex *a, const Vertex *b, float x, float y)
{
    return (b->sx - a->sx) * (y - a->sy) - (b->sy - a->sy) * (x - a->sx);
}

typedef struct RastPoint {
    int32_t x;
    int32_t y;
} RastPoint;

static inline RastPoint rast_to_fixed(float sx, float sy)
{
    RastPoint p;
    p.x = (int32_t)roundf(sx * (float)RAST_SUBPIX_ONE);
    p.y = (int32_t)roundf(sy * (float)RAST_SUBPIX_ONE);
    return p;
}

static inline int rast_top_left(RastPoint a, RastPoint b)
{
    int32_t dx = b.x - a.x;
    int32_t dy = b.y - a.y;
    return dy < 0 || (dy == 0 && dx > 0);
}

static inline int rast_edge_covers(RastPoint a, RastPoint b, int x, int y, int inclusive)
{
    int64_t px = ((int64_t)x << RAST_SUBPIX_SHIFT) + RAST_SUBPIX_HALF;
    int64_t py = ((int64_t)y << RAST_SUBPIX_SHIFT) + RAST_SUBPIX_HALF;
    int64_t e = (int64_t)(b.x - a.x) * (py - (int64_t)a.y) - (int64_t)(b.y - a.y) * (px - (int64_t)a.x);
    return e > 0 || (e == 0 && inclusive);
}

static void edge_span(RastPoint a, RastPoint b, int y, int *left, int *right)
{
    int lo = *left;
    int hi = *right;
    int inclusive = rast_top_left(a, b);
    int descending = b.y > a.y;
    if (lo > hi) return;
    if (b.y == a.y) {
        if (!rast_edge_covers(a, b, lo, y, inclusive)) *right = lo - 1;
        return;
    }
    if (descending) {
        if (!rast_edge_covers(a, b, lo, y, inclusive)) { *right = lo - 1; return; }
        if (rast_edge_covers(a, b, hi, y, inclusive)) return;
        while (lo + 1 < hi) {
            int mid = lo + (hi - lo) / 2;
            if (rast_edge_covers(a, b, mid, y, inclusive)) lo = mid;
            else hi = mid;
        }
        *right = lo;
    } else {
        if (!rast_edge_covers(a, b, hi, y, inclusive)) { *right = lo - 1; return; }
        if (rast_edge_covers(a, b, lo, y, inclusive)) return;
        while (lo + 1 < hi) {
            int mid = lo + (hi - lo) / 2;
            if (rast_edge_covers(a, b, mid, y, inclusive)) hi = mid;
            else lo = mid;
        }
        *left = hi;
    }
}

typedef struct TextureSlope { float ux, vx, qx, uy, vy, qy; } TextureSlope;

static unsigned gradient_units(void)
{
    unsigned unit;
    unsigned mask = 0U;
    for (unit = 0U; unit < LEGACY_TMU; ++unit) {
        Texture *image = g_bound_texture_info[unit];
        if ((g_state.enabled_flags & (unit ? ZZ9K_MGL_STATE_TEXTURE_2D_1 : ZZ9K_MGL_STATE_TEXTURE_2D_0)) &&
            image && image->levels[0].size && image->complete &&
            (mip_filter(image->min_filter) || image->min_filter != image->mag_filter)) mask |= 1U << unit;
    }
    return mask;
}

static TextureSlope texture_slope(const Vertex *a, const Vertex *b, const Vertex *c, unsigned unit,
                                  float ax, float bx, float cx, float ay, float by, float cy)
{
    TextureSlope out;
    float au = unit ? a->u1 : a->u0, bu = unit ? b->u1 : b->u0, cu = unit ? c->u1 : c->u0;
    float av = unit ? a->v1 : a->v0, bv = unit ? b->v1 : b->v0, cv = unit ? c->v1 : c->v0;
    float aq = unit ? a->q1 : a->q0, bq = unit ? b->q1 : b->q0, cq = unit ? c->q1 : c->q0;
    out.ux = ax * au * a->inv_w + bx * bu * b->inv_w + cx * cu * c->inv_w;
    out.vx = ax * av * a->inv_w + bx * bv * b->inv_w + cx * cv * c->inv_w;
    out.qx = ax * aq * a->inv_w + bx * bq * b->inv_w + cx * cq * c->inv_w;
    out.uy = ay * au * a->inv_w + by * bu * b->inv_w + cy * cu * c->inv_w;
    out.vy = ay * av * a->inv_w + by * bv * b->inv_w + cy * cv * c->inv_w;
    out.qy = ay * aq * a->inv_w + by * bq * b->inv_w + cy * cq * c->inv_w;
    return out;
}

static TextureGradient texture_gradient(const TextureSlope *slope, float u, float v, float q)
{
    TextureGradient out;
    out.dudx = (slope->ux - u * slope->qx) / q;
    out.dvdx = (slope->vx - v * slope->qx) / q;
    out.dudy = (slope->uy - u * slope->qy) / q;
    out.dvdy = (slope->vy - v * slope->qy) / q;
    return out;
}

static uint32_t polygon_offset_flag(uint16_t mode)
{
    switch (mode) {
    case GL_FILL: return ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL;
    case GL_LINE: return ZZ9K_MGL_STATE_POLYGON_OFFSET_LINE;
    case GL_POINT: return ZZ9K_MGL_STATE_POLYGON_OFFSET_POINT;
    default: return 0U;
    }
}

static float polygon_offset_bias(const Vertex *a, const Vertex *b, const Vertex *c,
                                 uint16_t mode)
{
    uint32_t flag = mode ? polygon_offset_flag(mode) :
        (ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL | ZZ9K_MGL_STATE_POLYGON_OFFSET_LINE |
         ZZ9K_MGL_STATE_POLYGON_OFFSET_POINT);
    float units;
    float area;
    float scale;
    float za;
    float zb;
    float zc;
    float dzdx;
    float dzdy;

    if (!flag || !(g_state.enabled_flags & flag) ||
        (g_state.polygon_offset_factor == 0.0f && g_state.polygon_offset_units == 0.0f))
        return 0.0f;
    units = g_polygon_offset_units;
    if (g_state.polygon_offset_factor == 0.0f)
        return units;
    area = edge(a, b, c->sx, c->sy);
    if (area == 0.0f)
        return units;
    scale = g_polygon_depth_scale;
    za = a->sz * scale;
    zb = b->sz * scale;
    zc = c->sz * scale;
    dzdx = ((zb - za) * (c->sy - a->sy) - (zc - za) * (b->sy - a->sy)) / area;
    dzdy = ((b->sx - a->sx) * (zc - za) - (c->sx - a->sx) * (zb - za)) / area;
    return g_state.polygon_offset_factor * fmaxf(fabsf(dzdx), fabsf(dzdy)) + units;
}

static float polygon_offset_polygon(const Vertex *vertices, unsigned count)
{
    unsigned index;
    uint16_t mode = g_state.polygon_mode ? g_state.polygon_mode : GL_FILL;
    uint32_t flag = polygon_offset_flag(mode);

    if (!flag || !(g_state.enabled_flags & flag) ||
        (g_state.polygon_offset_factor == 0.0f && g_state.polygon_offset_units == 0.0f))
        return 0.0f;
    if (g_state.polygon_offset_factor == 0.0f)
        return g_polygon_offset_units;
    for (index = 2U; index < count; ++index)
        if (edge(&vertices[0], &vertices[index - 1U], vertices[index].sx, vertices[index].sy) != 0.0f)
            return polygon_offset_bias(&vertices[0], &vertices[index - 1U], &vertices[index], mode);
    return g_polygon_offset_units;
}
static inline int clamp_coord(int value, int max_val)
{
    return value < 0 ? 0 : value > max_val ? max_val : value;
}

static inline uint32_t sample_pot_linear_repeat(const uint32_t *texels, float u, float v,
                                                float fw, float fh, uint32_t mask_x, uint32_t mask_y, unsigned shift_y)
{
    u -= fast_floorf(u);
    v -= fast_floorf(v);
    float sx = u * fw - 0.5f;
    float sy = v * fh - 0.5f;
    int ix = (int)fast_floorf(sx);
    int iy = (int)fast_floorf(sy);
    uint32_t x0 = (uint32_t)ix & mask_x;
    uint32_t x1 = (uint32_t)(ix + 1) & mask_x;
    uint32_t y0 = ((uint32_t)iy & mask_y) << shift_y;
    uint32_t y1 = ((uint32_t)(iy + 1) & mask_y) << shift_y;
    return mix_texel(texels[x0 + y0], texels[x1 + y0], texels[x0 + y1], texels[x1 + y1],
                     sx - (float)ix, sy - (float)iy);
}

static inline uint32_t sample_pot_nearest_clamp(const uint32_t *texels, float u, float v,
                                                float fw, float fh, int max_x, int max_y, unsigned shift_y)
{
    u = clamp01(u);
    v = clamp01(v);
    int ix = (int)(u * fw);
    int iy = (int)(v * fh);
    uint32_t x = (uint32_t)clamp_coord(ix, max_x);
    uint32_t y = ((uint32_t)clamp_coord(iy, max_y)) << shift_y;
    return texels[x + y];
}

static inline uint32_t sample_pot_linear_clamp(const uint32_t *texels, float u, float v,
                                               float fw, float fh, int max_x, int max_y, unsigned shift_y)
{
    u = clamp01(u);
    v = clamp01(v);
    float sx = u * fw - 0.5f;
    float sy = v * fh - 0.5f;
    int ix = (int)fast_floorf(sx);
    int iy = (int)fast_floorf(sy);
    uint32_t x0 = (uint32_t)clamp_coord(ix, max_x);
    uint32_t x1 = (uint32_t)clamp_coord(ix + 1, max_x);
    uint32_t y0 = (uint32_t)clamp_coord(iy, max_y) << shift_y;
    uint32_t y1 = (uint32_t)clamp_coord(iy + 1, max_y) << shift_y;
    return mix_texel(texels[x0 + y0], texels[x1 + y0], texels[x0 + y1], texels[x1 + y1],
                     sx - (float)ix, sy - (float)iy);
}

static inline uint32_t blend_alpha_fast(uint32_t src, uint32_t dst, uint8_t a)
{
#if defined(__ARM_NEON)
    uint8x8_t vsrc = vreinterpret_u8_u32(vdup_n_u32(src));
    uint8x8_t vdst = vreinterpret_u8_u32(vdup_n_u32(dst));
    uint8x8_t va = vdup_n_u8(a);
    uint8x8_t vinv_a = vdup_n_u8((uint8_t)(255U - a));
    uint16x8_t p1 = vmull_u8(vsrc, va);
    uint16x8_t p2 = vmlal_u8(p1, vdst, vinv_a);
    uint8x8_t res = vrshrn_n_u16(p2, 8);
    return vget_lane_u32(vreinterpret_u32_u8(res), 0);
#else
    uint8_t inv_a = (uint8_t)(255U - a);
    uint32_t r = mul8((uint8_t)(src >> 24), a) + mul8((uint8_t)(dst >> 24), inv_a);
    uint32_t g = mul8((uint8_t)(src >> 16), a) + mul8((uint8_t)(dst >> 16), inv_a);
    uint32_t b = mul8((uint8_t)(src >> 8), a) + mul8((uint8_t)(dst >> 8), inv_a);
    uint32_t out_a = mul8(a, a) + mul8((uint8_t)(dst & 0xffU), inv_a);
    return (r << 24) | (g << 16) | (b << 8) | out_a;
#endif
}

/* ---- GL 1.3 texturing: the extended CPU path --------------------------------
 *
 * A draw takes this path when it needs more than the v9 fast paths and
 * RasterIX can express: a unit above 1, GL_COMBINE, a cube map RasterIX is
 * not drawing as face textures, mirrored repeat or border clamp, non-default
 * LOD or anisotropy parameters, a LOD bias, R or Q texgen, normal or
 * reflection map texgen, or a secondary colour (ext_build decides).  A
 * complete unit-0 cube with no texgen is drawn on RasterIX as one 2D face
 * per triangle (cube_rix_routable).  RasterIX that reports the WRAP texture
 * capability draws a texture whose only such state is a mirrored repeat or
 * border clamp itself, and one that reports the LOD capability also draws a
 * base or max level, min or max LOD and a LOD bias (ext_sampler_blocks_rix);
 * this path stays their reference and fallback.  Every other draw keeps the
 * code above and below byte for byte.
 *
 * Texturing runs in floating point per fragment.  Anisotropic filtering takes
 * up to ceil(rho_max / rho_min) trilinear samples spread along the major axis
 * of the pixel footprint, at most the sampler's maximum anisotropy (capped by
 * MW_GL13_MAX_ANISOTROPY), with the level chosen from rho_max over the
 * sample count.  Lines and points have no footprint and sample the level the
 * LOD bias and clamps give for a footprint of one texel. */
#define GL_MIRRORED_REPEAT 0x8370U
#define GL_CLAMP_TO_BORDER 0x812dU
#define MW_EXT_COMBINE 0x8570U


void minigl_raster_set_wire_extra_units(const float *extra)
{
    g_wire_extra = extra;
}

static int texture_wrap_extended(const Texture *t)
{
    return t->wrap_s == GL_MIRRORED_REPEAT || t->wrap_s == GL_CLAMP_TO_BORDER ||
           t->wrap_t == GL_MIRRORED_REPEAT || t->wrap_t == GL_CLAMP_TO_BORDER;
}

/* Base level, max level, min LOD or max LOD is not the default. */
static int texture_lod_controlled(const Texture *t)
{
    return t->base_level != 0U || t->max_level < 1000U ||
           t->min_lod != -1000.0f || t->max_lod != 1000.0f;
}

static int texture_lod_extended(const Texture *t)
{
    return texture_lod_controlled(t) || t->max_aniso > 1.0f;
}

static int texture_sampler_extended(const Texture *t)
{
    return texture_wrap_extended(t) || texture_lod_extended(t);
}

/* Level range base..q of GL 1.2 (q = min(p, max level)) and whether every
 * level in it exists at the size halving gives.  The depth of a 3D texture
 * halves with the width and height. */
static void ext_mip_range(const Texture *t, unsigned *first, unsigned *last, int *complete)
{
    unsigned base = t->base_level > ZZ9K_MINIGL_MAX_MIP_LEVELS - 1U ?
                    ZZ9K_MINIGL_MAX_MIP_LEVELS - 1U : (unsigned)t->base_level;
    unsigned p = base, limit, level;
    uint16_t w, h, d;

    *first = base;
    *last = base;
    *complete = 0;
    if (!t->levels[base].size)
        return;
    w = t->levels[base].width;
    h = t->levels[base].height;
    d = t->volume ? t->levels[base].depth : 1U;
    while ((w > 1U || h > 1U || d > 1U) && p + 1U < ZZ9K_MINIGL_MAX_MIP_LEVELS) {
        w = w > 1U ? (uint16_t)(w / 2U) : 1U;
        h = h > 1U ? (uint16_t)(h / 2U) : 1U;
        d = d > 1U ? (uint16_t)(d / 2U) : 1U;
        ++p;
    }
    limit = t->max_level < p ? (unsigned)t->max_level : p;
    if (limit < base)
        limit = base;
    w = t->levels[base].width;
    h = t->levels[base].height;
    d = t->volume ? t->levels[base].depth : 1U;
    *complete = 1;
    for (level = base + 1U; level <= limit; ++level) {
        const TextureLevel *image = &t->levels[level];

        w = w > 1U ? (uint16_t)(w / 2U) : 1U;
        h = h > 1U ? (uint16_t)(h / 2U) : 1U;
        d = d > 1U ? (uint16_t)(d / 2U) : 1U;
        if (!image->size || image->width != w || image->height != h ||
            (t->volume && image->depth != d) ||
            image->internal_format != t->levels[base].internal_format) {
            *complete = 0;
            return;
        }
    }
    *last = limit;
}

static int ext_unit_setup(unsigned u)
{
    ExtUnit *eu = &g_ext.unit[u];
    const mw_stage_state *stage = &g_mw_state->stages[u];
    const mw_texgen_state *gen = &g_mw_state->texgen[u];
    const Texture *tex;
    unsigned first, last, face, level;
    int complete;

    memset(eu, 0, sizeof(*eu));
    if (!stage->enabled)
        return 0;
    tex = g_bound_texture_info[u];
    if (tex == NULL || (stage->enabled == 2U) != (tex->cube != 0U) ||
        (stage->enabled == 3U) != (tex->volume != 0U))
        return 0;
    if (tex->base_level >= ZZ9K_MINIGL_MAX_MIP_LEVELS || tex->base_level > tex->max_level)
        return 0;
    ext_mip_range(tex, &first, &last, &complete);
    if (!tex->levels[first].size)
        return 0;
    eu->face[0] = tex;
    if (tex->cube) {
        const TextureLevel *base = &tex->levels[first];

        if (base->width != base->height || (mip_filter(tex->min_filter) && !complete))
            return 0;
        for (face = 1U; face < 6U; ++face) {
            eu->face[face] = texture_face(tex->id, face);
            if (!eu->face[face])
                return 0;
        }
        for (face = 0U; face < 6U; ++face) {
            for (level = first; level <= (mip_filter(tex->min_filter) ? last : first); ++level) {
                const TextureLevel *a = &tex->levels[level];
                const TextureLevel *b = &eu->face[face]->levels[level];

                if (!b->size || b->width != a->width || b->height != a->height ||
                    b->internal_format != a->internal_format)
                    return 0;
            }
        }
        eu->cube = 1U;
    }
    if (tex->volume) {
        eu->volume = 1U;
        eu->wrap_r = tex->wrap_r;
    }
    eu->first = first;
    eu->last = complete ? last : first;
    eu->mag_filter = tex->mag_filter;
    eu->mip = (uint8_t)(complete && mip_filter(tex->min_filter));
    eu->min_filter = (mip_filter(tex->min_filter) && !complete) ?
                     base_min_filter(tex->min_filter) : tex->min_filter;
    eu->wrap_s = tex->wrap_s;
    eu->wrap_t = tex->wrap_t;
    /* The effective bias is limited to the reported range once per draw; the
     * requested value stays in the wire state. */
    eu->lod_bias = stage->lod_bias > MW_GL13_MAX_LOD_BIAS ? MW_GL13_MAX_LOD_BIAS :
                   stage->lod_bias < -MW_GL13_MAX_LOD_BIAS ? -MW_GL13_MAX_LOD_BIAS :
                   stage->lod_bias;
    eu->min_lod = tex->min_lod;
    eu->max_lod = tex->max_lod;
    eu->max_aniso = tex->max_aniso < MW_GL13_MAX_ANISOTROPY ? tex->max_aniso :
                    MW_GL13_MAX_ANISOTROPY;
    eu->klass = tex->levels[first].klass;
    eu->sampler_ext = (uint8_t)texture_sampler_extended(tex);
    eu->lod_needed = (uint8_t)(mip_filter(eu->min_filter) || eu->min_filter != eu->mag_filter ||
                               eu->max_aniso > 1.0f);
    eu->tm_identity = (uint8_t)matrix_is_identity(g_mw_state->texture_matrix[u]);
    eu->texgen = (uint8_t)(gen->s_enabled || gen->t_enabled || gen->r_enabled || gen->q_enabled);
    eu->active = 1U;
    return 1;
}

/* The enabled unit asks for a cube target or a sampler state the classic path
 * does not implement, whether or not ext_unit_setup can honour the request.
 * With rix_wrap, a mirrored or border wrap alone does not count: RasterIX
 * with the WRAP capability samples those, and the backend refuses the cases
 * it cannot reproduce.  With rix_lod only anisotropy counts of the LOD
 * state: RasterIX with the LOD capability samples the rest, and the backend
 * refuses the cases it cannot reproduce. */
static int ext_unit_requested(unsigned u, int rix_wrap, int rix_lod)
{
    const Texture *tex = g_bound_texture_info[u];

    if (!g_mw_state->stages[u].enabled)
        return 0;
    return g_mw_state->stages[u].enabled >= 2U ||
           (tex != NULL && (tex->cube != 0U || tex->volume != 0U ||
                            (rix_lod ? tex->max_aniso > 1.0f : texture_lod_extended(tex)) ||
                            (!rix_wrap && texture_wrap_extended(tex))));
}

static int ext_sampler_requested(int rix_wrap, int rix_lod)
{
    unsigned u;

    if (g_mw_state == NULL)
        return 0;
    for (u = 0U; u < MAX_TMU; ++u)
        if (ext_unit_requested(u, rix_wrap, rix_lod))
            return 1;
    return 0;
}

/* RasterIX's border tap is fixed at zero. Cube sampling already clamps
 * within a face, so its wrap parameters do not produce border taps. */
static int border_color_blocks_rix(void)
{
    unsigned u;

    for (u = 0U; u < LEGACY_TMU; ++u) {
        const Texture *t = g_bound_texture_info[u];
        uint32_t enable = u ? ZZ9K_MGL_STATE_TEXTURE_2D_1 : ZZ9K_MGL_STATE_TEXTURE_2D_0;

        if ((g_state.enabled_flags & enable) && t != NULL && !t->cube && t->border_nonzero &&
            (t->wrap_s == GL_CLAMP_TO_BORDER || t->wrap_t == GL_CLAMP_TO_BORDER))
            return 1;
    }
    return 0;
}

/* The extended sampler state RasterIX cannot draw for this draw. */
static int ext_sampler_blocks_rix(void)
{
    return ext_sampler_requested(minigl_rix_backend_wrap_capable(&g_rix),
                                 minigl_rix_backend_lod_capable(&g_rix));
}

static int cube_filter_rix(const Texture *t)
{
    if (!mip_filter(t->min_filter))
        return t->min_filter == t->mag_filter &&
               (t->min_filter == GL_NEAREST || t->min_filter == GL_LINEAR);
    return (t->min_filter == GL_NEAREST_MIPMAP_NEAREST && t->mag_filter == GL_NEAREST) ||
           (t->min_filter == GL_LINEAR_MIPMAP_NEAREST && t->mag_filter == GL_LINEAR);
}

/* Unit 0 cube, no texgen, no second unit, faces resident and complete.
 * ZZ9K_MGL_GL13_TEXGEN stays on the CPU: reflection and normal maps are
 * computed in the extended vertex path, which does not run while collecting. */
static int cube_rix_routable(void)
{
    const Texture *tex;
    const mw_texgen_state *gen;
    unsigned face, u, first, last, level;
    int complete;

    if (g_mw_state == NULL || (g_state.gl13_flags & ZZ9K_MGL_GL13_CUBE) == 0U)
        return 0;
    if ((g_state.gl13_flags & ~(ZZ9K_MGL_GL13_CUBE | ZZ9K_MGL_GL13_COMBINE)) != 0U)
        return 0;
    if (g_mw_state->stages[0].enabled != 2U || g_mw_state->stages[1].enabled)
        return 0;
    for (u = 2U; u < MAX_TMU; ++u)
        if (g_mw_state->stages[u].enabled)
            return 0;
    gen = &g_mw_state->texgen[0];
    if (gen->s_enabled || gen->t_enabled || gen->r_enabled || gen->q_enabled)
        return 0;
    tex = g_bound_texture_info[0];
    if (tex == NULL || !tex->cube || tex->max_aniso > 1.0f || !cube_filter_rix(tex))
        return 0;
    if (tex->base_level >= ZZ9K_MINIGL_MAX_MIP_LEVELS || tex->base_level > tex->max_level)
        return 0;
    ext_mip_range(tex, &first, &last, &complete);
    if (!tex->levels[first].size ||
        tex->levels[first].width != tex->levels[first].height ||
        (mip_filter(tex->min_filter) && !complete))
        return 0;
    for (face = 0U; face < 6U; ++face) {
        const Texture *image = face == 0U ? tex : texture_face(tex->id, face);

        if (image == NULL ||
            !minigl_rix_backend_face_resident(&g_rix, tex->id, (uint8_t)face))
            return 0;
        for (level = first; level <= (mip_filter(tex->min_filter) ? last : first); ++level) {
            const TextureLevel *a = &tex->levels[level];
            const TextureLevel *b = &image->levels[level];

            if (!b->size || b->width != a->width || b->height != a->height ||
                b->internal_format != a->internal_format)
                return 0;
        }
    }
    return 1;
}

/* Arguments the combine function reads: argument 0 for REPLACE, 0 and 1 for
 * the two-operand functions and DOT3, all three for INTERPOLATE and the ATI
 * forms. */
static unsigned ext_mode_args(uint32_t mode)
{
    switch (mode) {
    case GL_REPLACE:
        return 1U;
    case MW_GL_INTERPOLATE:
    case MW_GL_MODULATE_ADD_ATI:
    case MW_GL_MODULATE_SIGNED_ADD_ATI:
    case MW_GL_MODULATE_SUBTRACT_ATI:
        return 3U;
    default:
        return 2U;
    }
}

static int ext_source_usable(uint32_t source)
{
    if (source >= (uint32_t)MW_GL_TEXTURE0 && source < (uint32_t)MW_GL_TEXTURE0 + MAX_TMU)
        return g_ext.unit[source - (uint32_t)MW_GL_TEXTURE0].active != 0U;
    return 1;
}

/* ARB_texture_env_crossbar: a GL_COMBINE stage that reads a GL_TEXTUREn whose
 * unit has no usable texture is skipped (it passes the previous colour on);
 * only the arguments the functions read count, and the alpha arguments do not
 * when DOT3_RGBA replaces the alpha result.  The other units keep sampling a
 * texture whose own stage is skipped.  Runs once per draw, after every unit
 * is set up. */
static void ext_stage_setup(unsigned u)
{
    ExtUnit *eu = &g_ext.unit[u];
    const mw_stage_state *stage = &g_mw_state->stages[u];
    unsigned i;

    eu->blend_ok = 1U;
    eu->args_rgb = 0U;
    eu->args_alpha = 0U;
    if (stage->environment != MW_EXT_COMBINE)
        return;
    eu->args_rgb = (uint8_t)ext_mode_args(stage->combine_rgb);
    eu->args_alpha = (stage->combine_rgb == MW_GL_DOT3_RGBA ||
                      stage->combine_rgb == MW_GL_DOT3_RGBA_EXT) ?
                     0U : (uint8_t)ext_mode_args(stage->combine_alpha);
    for (i = 0U; i < eu->args_rgb; ++i)
        if (!ext_source_usable(stage->src_rgb[i]))
            eu->blend_ok = 0U;
    for (i = 0U; i < eu->args_alpha; ++i)
        if (!ext_source_usable(stage->src_alpha[i]))
            eu->blend_ok = 0U;
}

/* Describes the enabled units for the draw about to be assembled and says
 * whether the extended path is needed.  Free of side effects on the draw. */
static int ext_build(void)
{
    unsigned u;
    int need;

    g_ext.units = 0U;
    g_ext.secondary = 0;
    for (u = 0U; u < MAX_TMU; ++u)
        g_ext.unit[u].active = 0U;
    if (g_mw_state == NULL)
        return 0;
    need = g_state.gl13_flags != 0U;
    g_ext.secondary = (g_state.gl13_flags & ZZ9K_MGL_GL13_SECONDARY) != 0U;
    for (u = 0U; u < MAX_TMU; ++u) {
        if (!ext_unit_setup(u)) {
            /* A unit whose requested sampler cannot be honoured is still
             * not sampled by the classic level zero path. */
            if (ext_unit_requested(u, 0, 0))
                need = 1;
            continue;
        }
        g_ext.units = u + 1U;
        if (g_ext.unit[u].cube || g_ext.unit[u].volume || g_ext.unit[u].sampler_ext)
            need = 1;
    }
    for (u = 0U; u < g_ext.units; ++u)
        if (g_ext.unit[u].active)
            ext_stage_setup(u);
    return need;
}

static inline void vertex_unit_tc(const Vertex *v, unsigned unit, float out[4])
{
    if (unit == 0U) {
        out[0] = v->u0; out[1] = v->v0; out[2] = v->r0; out[3] = v->q0;
    } else if (unit == 1U) {
        out[0] = v->u1; out[1] = v->v1; out[2] = v->r1; out[3] = v->q1;
    } else {
        memcpy(out, v->tcx[unit - 2U], 4U * sizeof(float));
    }
}

/* Per-fragment texture coordinates, homogeneous (each component already
 * weighted by 1/w) at the pixel centre and one pixel right and down. */
typedef struct ExtPixel {
    float a0[MAX_TMU][4];
    float ax[MAX_TMU][4];
    float ay[MAX_TMU][4];
    int grad;
    int fail;
    unsigned done;        /* bit per unit: tex[] holds its sample */
    float tex[MAX_TMU][4];
} ExtPixel;

static inline int ext_floor_to_int(float x)
{
    return (int)fast_floorf(x);
}

static inline float ext_wrap_coord(float u, uint16_t wrap)
{
    switch (wrap) {
    case GL_REPEAT:
        return u - fast_floorf(u);
    case GL_MIRRORED_REPEAT: {
        float whole = fast_floorf(u);
        float frac = u - whole;

        return (((int)whole) & 1) ? 1.0f - frac : frac;
    }
    case GL_CLAMP_TO_BORDER:
        return u < -1.0f ? -1.0f : u > 2.0f ? 2.0f : u;
    default: /* GL_CLAMP and GL_CLAMP_TO_EDGE sample the edge texel */
        return clamp01(u);
    }
}

static inline int ext_texel_index(int i, int n, uint16_t wrap, int *border)
{
    if (wrap == GL_REPEAT) {
        if ((n & (n - 1)) == 0)
            return (int)((unsigned)i & (unsigned)(n - 1));
        i %= n;
        return i < 0 ? i + n : i;
    }
    if (wrap == GL_CLAMP_TO_BORDER && (i < 0 || i >= n)) {
        *border = 1;
        return 0;
    }
    return i < 0 ? 0 : i >= n ? n - 1 : i;
}

/* One level at one filter, including its border taps. */
static uint32_t ext_level_sample(const Texture *tex, unsigned level, uint16_t filter,
                                 uint16_t wrap_s, uint16_t wrap_t, float s, float t)
{
    const TextureLevel *image = &tex->levels[level];
    const uint32_t *texels = (const uint32_t *)(g_buffers.texture_pool + image->offset);
    int w = image->width, h = image->height;
    float us = ext_wrap_coord(s, wrap_s);
    float vt = ext_wrap_coord(t, wrap_t);
    int bx0 = 0, bx1 = 0, by0 = 0, by1 = 0;
    int ix, iy, x0, x1, y0, y1;
    float sx, sy;
    uint32_t border, t00, t10, t01, t11;

    if (filter != GL_LINEAR) {
        ix = ext_floor_to_int(us * (float)w);
        iy = ext_floor_to_int(vt * (float)h);
        x0 = ext_texel_index(ix, w, wrap_s, &bx0);
        y0 = ext_texel_index(iy, h, wrap_t, &by0);
        return (bx0 || by0) ? mw_texmgr_apply_class(tex->border_color, image->klass) :
                             texels[x0 + y0 * w];
    }
    sx = us * (float)w - 0.5f;
    sy = vt * (float)h - 0.5f;
    ix = ext_floor_to_int(sx);
    iy = ext_floor_to_int(sy);
    x0 = ext_texel_index(ix, w, wrap_s, &bx0);
    x1 = ext_texel_index(ix + 1, w, wrap_s, &bx1);
    y0 = ext_texel_index(iy, h, wrap_t, &by0);
    y1 = ext_texel_index(iy + 1, h, wrap_t, &by1);
    border = (bx0 || bx1 || by0 || by1) ? mw_texmgr_apply_class(tex->border_color, image->klass) : 0U;
    t00 = (bx0 || by0) ? border : texels[x0 + y0 * w];
    t10 = (bx1 || by0) ? border : texels[x1 + y0 * w];
    t01 = (bx0 || by1) ? border : texels[x0 + y1 * w];
    t11 = (bx1 || by1) ? border : texels[x1 + y1 * w];
    return mix_texel(t00, t10, t01, t11, sx - (float)ix, sy - (float)iy);
}

/* One level of a 3D texture at one filter: nearest, or the trilinear mix of
 * the eight texels around (s, t, r). */
static uint32_t ext_level_sample_volume(const ExtUnit *eu, const Texture *tex, unsigned level,
                                        uint16_t filter, const float str[3])
{
    const TextureLevel *image = &tex->levels[level];
    const uint32_t *texels = (const uint32_t *)(g_buffers.texture_pool + image->offset);
    const int size[3] = { image->width, image->height, image->depth };
    const uint16_t wrap[3] = { eu->wrap_s, eu->wrap_t, eu->wrap_r };
    int index[3][2], border[3][2] = { { 0, 0 }, { 0, 0 }, { 0, 0 } };
    const int linear = filter == GL_LINEAR;
    int has_border = 0;
    float frac[3];
    uint32_t border_color, corner[8];
    unsigned axis, k;

    for (axis = 0U; axis < 3U; ++axis) {
        float u = ext_wrap_coord(str[axis], wrap[axis]) * (float)size[axis];
        int i;

        if (linear)
            u -= 0.5f;
        i = ext_floor_to_int(u);
        index[axis][0] = ext_texel_index(i, size[axis], wrap[axis], &border[axis][0]);
        if (linear) {
            frac[axis] = u - (float)i;
            index[axis][1] = ext_texel_index(i + 1, size[axis], wrap[axis], &border[axis][1]);
        }
        has_border |= border[axis][0] | border[axis][1];
    }
    border_color = has_border ? mw_texmgr_apply_class(tex->border_color, image->klass) : 0U;
    for (k = 0U; k < (linear ? 8U : 1U); ++k) {
        unsigned x = k & 1U, y = (k >> 1) & 1U, z = k >> 2;

        corner[k] = (border[0][x] || border[1][y] || border[2][z]) ? border_color :
                    texels[((size_t)index[2][z] * size[1] + (size_t)index[1][y]) * size[0] +
                           (size_t)index[0][x]];
    }
    if (!linear)
        return corner[0];
    {
        uint32_t near_slice = mix_texel(corner[0], corner[1], corner[2], corner[3],
                                        frac[0], frac[1]);
        uint32_t far_slice = mix_texel(corner[4], corner[5], corner[6], corner[7],
                                       frac[0], frac[1]);

        return mix_texel(near_slice, far_slice, near_slice, far_slice, frac[2], 0.0f);
    }
}

/* Filtered colour (0..1 per channel) of a texture at (s, t, r); r is read for
 * a 3D texture only.  `grad` holds the change of (s, t, r) over one pixel to
 * the right and down as {ds/dx, dt/dx, dr/dx, ds/dy, dt/dy, dr/dy}, or is
 * NULL for a footprint of one texel. */
static void ext_filter(const ExtUnit *eu, const Texture *tex, uint16_t wrap_s, uint16_t wrap_t,
                       const float str[3], const float *grad, float out[4])
{
    const TextureLevel *base = &tex->levels[eu->first];
    uint16_t min_f = eu->min_filter;
    uint16_t mag_f = eu->mag_filter;
    float lambda = 0.0f;
    float major[3] = { 0.0f, 0.0f, 0.0f };
    float sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    unsigned samples = 1U, l0 = eu->first, l1 = eu->first, i, k;
    uint16_t filter;
    float frac = 0.0f, threshold;

    if (grad && eu->lod_needed) {
        float depth = eu->volume ? (float)base->depth : 0.0f;
        float ux = grad[0] * (float)base->width, vx = grad[1] * (float)base->height;
        float wx = grad[2] * depth;
        float uy = grad[3] * (float)base->width, vy = grad[4] * (float)base->height;
        float wy = grad[5] * depth;
        float rx2 = ux * ux + vx * vx + wx * wx, ry2 = uy * uy + vy * vy + wy * wy;
        float rmax2 = rx2 > ry2 ? rx2 : ry2, rmin2 = rx2 > ry2 ? ry2 : rx2;
        float rho2 = rmax2;

        if (eu->max_aniso > 1.0f && rmax2 > 1.0f) {
            /* The axes of an even footprint come out of the planes a
             * rounding error apart (a ratio of 1 + 2^-23): a ratio less than
             * 1/4096 of itself above a whole number counts as that number,
             * or such a square would take two samples and read a level
             * finer. */
            float ratio = rmin2 > 0.0f ? sqrtf(rmax2 / rmin2) : 1.0e6f;
            unsigned limit = (unsigned)eu->max_aniso;
            unsigned n = ratio > (float)limit ? limit :
                         (unsigned)ceilf(ratio * (1.0f - 1.0f / 4096.0f));

            if (n > 1U) {
                samples = n;
                rho2 = rmax2 / (float)(n * n);
                for (k = 0U; k < 3U; ++k)
                    major[k] = rx2 > ry2 ? grad[k] : grad[3U + k];
            }
        }
        lambda = rho2 > 0.0f ? 0.5f * log2f(rho2) : -1000.0f;
    }
    lambda += eu->lod_bias;
    if (eu->min_lod <= eu->max_lod)
        lambda = lambda < eu->min_lod ? eu->min_lod : lambda > eu->max_lod ? eu->max_lod : lambda;
    threshold = (mag_f == GL_LINEAR &&
                 (min_f == GL_NEAREST_MIPMAP_NEAREST || min_f == GL_NEAREST_MIPMAP_LINEAR)) ?
                0.5f : 0.0f;
    if (lambda <= threshold) {
        filter = mag_f;
    } else if (!mip_filter(min_f)) {
        filter = min_f;
    } else {
        float d = lambda;
        float deepest = (float)(eu->last - eu->first);

        if (d > deepest)
            d = deepest;
        filter = (min_f == GL_LINEAR_MIPMAP_NEAREST || min_f == GL_LINEAR_MIPMAP_LINEAR) ?
                 GL_LINEAR : GL_NEAREST;
        if (min_f == GL_NEAREST_MIPMAP_NEAREST || min_f == GL_LINEAR_MIPMAP_NEAREST) {
            l0 = l1 = eu->first + (unsigned)(d + 0.5f);
            if (l0 > eu->last)
                l0 = l1 = eu->last;
        } else {
            unsigned whole = (unsigned)d;

            l0 = eu->first + whole;
            l1 = l0 < eu->last ? l0 + 1U : l0;
            frac = d - (float)whole;
        }
    }
    for (i = 0U; i < samples; ++i) {
        float offset = samples > 1U ? ((float)i + 0.5f) / (float)samples - 0.5f : 0.0f;
        float at[3];
        uint32_t texel;

        for (k = 0U; k < 3U; ++k)
            at[k] = str[k] + offset * major[k];
        texel = eu->volume ? ext_level_sample_volume(eu, tex, l0, filter, at) :
                             ext_level_sample(tex, l0, filter, wrap_s, wrap_t, at[0], at[1]);
        if (l1 != l0 && frac > 0.0f) {
            uint32_t deeper = eu->volume ?
                ext_level_sample_volume(eu, tex, l1, filter, at) :
                ext_level_sample(tex, l1, filter, wrap_s, wrap_t, at[0], at[1]);

            texel = mix_texel(texel, deeper, texel, deeper, frac, 0.0f);
        }
        for (k = 0U; k < 4U; ++k)
            sum[k] += (float)((texel >> (24U - 8U * k)) & 0xffU);
    }
    for (k = 0U; k < 4U; ++k)
        out[k] = sum[k] / (255.0f * (float)samples);
}

/* GL 1.3 table 3.21: the face a direction selects and its (s, t). */
static int ext_cube_face(const float r[3])
{
    float ax = fabsf(r[0]), ay = fabsf(r[1]), az = fabsf(r[2]);

    if (ax >= ay && ax >= az)
        return r[0] >= 0.0f ? 0 : 1;
    if (ay >= az)
        return r[1] >= 0.0f ? 2 : 3;
    return r[2] >= 0.0f ? 4 : 5;
}

/* (s, t) of direction r on `face`; 0 when r points away from the face. */
static int ext_cube_project(int face, const float r[3], float *s, float *t)
{
    float sc, tc, ma;

    switch (face) {
    case 0: ma = r[0]; sc = -r[2]; tc = -r[1]; break;
    case 1: ma = -r[0]; sc = r[2]; tc = -r[1]; break;
    case 2: ma = r[1]; sc = r[0]; tc = r[2]; break;
    case 3: ma = -r[1]; sc = r[0]; tc = -r[2]; break;
    case 4: ma = r[2]; sc = r[0]; tc = -r[1]; break;
    default: ma = -r[2]; sc = -r[0]; tc = -r[1]; break;
    }
    if (!(ma > 0.0f))
        return 0;
    *s = 0.5f * (sc / ma + 1.0f);
    *t = 0.5f * (tc / ma + 1.0f);
    return 1;
}

/* Class of the base level turns the stored texel into (Cs, As). */
static void ext_apply_class(unsigned klass, float c[4])
{
    switch (klass) {
    case ZZ9K_MGL_TEXCLASS_RGB:
        c[3] = 1.0f;
        break;
    case ZZ9K_MGL_TEXCLASS_ALPHA:
        c[0] = c[1] = c[2] = 0.0f;
        break;
    case ZZ9K_MGL_TEXCLASS_LUMINANCE:
        c[3] = 1.0f;
        /* fall through */
    case ZZ9K_MGL_TEXCLASS_LUM_ALPHA:
        c[1] = c[2] = c[0];
        break;
    case ZZ9K_MGL_TEXCLASS_INTENSITY:
        c[1] = c[2] = c[3] = c[0];
        break;
    }
}

/* Sample of unit u at this fragment, cached.  A coordinate with q == 0 has no
 * sample and fails the fragment. */
static const float *ext_tex(unsigned u, ExtPixel *px)
{
    static const float none[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    const ExtUnit *eu;
    float *out;

    if (u >= MAX_TMU || !g_ext.unit[u].active)
        return none;
    out = px->tex[u];
    if (px->done & (1U << u))
        return out;
    px->done |= 1U << u;
    eu = &g_ext.unit[u];
    if (eu->cube) {
        const float *c0 = px->a0[u];
        float dir[3] = { c0[0], c0[1], c0[2] };
        int face = ext_cube_face(dir);
        float str[3] = { 0.5f, 0.5f, 0.0f }, grad[6];
        int have = 0;

        if (!isfinite(dir[0]) || !isfinite(dir[1]) || !isfinite(dir[2])) {
            out[0] = out[1] = out[2] = out[3] = 0.0f;
            return out;
        }
        (void)ext_cube_project(face, dir, &str[0], &str[1]);
        if (px->grad && eu->lod_needed) {
            float sx, tx, sy, ty;
            float rx[3] = { px->ax[u][0], px->ax[u][1], px->ax[u][2] };
            float ry[3] = { px->ay[u][0], px->ay[u][1], px->ay[u][2] };

            if (ext_cube_project(face, rx, &sx, &tx) && ext_cube_project(face, ry, &sy, &ty)) {
                grad[0] = sx - str[0]; grad[1] = tx - str[1]; grad[2] = 0.0f;
                grad[3] = sy - str[0]; grad[4] = ty - str[1]; grad[5] = 0.0f;
                have = 1;
            }
        }
        ext_filter(eu, eu->face[face], GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, str,
                   have ? grad : NULL, out);
    } else {
        /* 2D textures read s and t; 3D textures also read r. */
        const float *c0 = px->a0[u];
        float str[3], grad[6];
        unsigned k;
        int have = 0;

        if (c0[3] == 0.0f || !isfinite(c0[3])) {
            px->fail = 1;
            out[0] = out[1] = out[2] = out[3] = 0.0f;
            return out;
        }
        for (k = 0U; k < 3U; ++k) {
            str[k] = c0[k] / c0[3];
            if (!(str[k] > -1.0e6f && str[k] < 1.0e6f))
                str[k] = 0.0f;
        }
        if (px->grad && eu->lod_needed && px->ax[u][3] != 0.0f && px->ay[u][3] != 0.0f) {
            for (k = 0U; k < 3U; ++k) {
                grad[k] = px->ax[u][k] / px->ax[u][3] - str[k];
                grad[3U + k] = px->ay[u][k] / px->ay[u][3] - str[k];
            }
            have = 1;
        }
        ext_filter(eu, eu->face[0], eu->wrap_s, eu->wrap_t, str, have ? grad : NULL, out);
    }
    /* The stored texel; the class applies where a combiner reads it. */
    return out;
}

static inline float ext_unit_float(uint32_t packed, unsigned shift)
{
    return (float)((packed >> shift) & 0xffU) * (1.0f / 255.0f);
}

static void ext_color_floats(uint32_t packed, float out[4])
{
    out[0] = ext_unit_float(packed, 24U);
    out[1] = ext_unit_float(packed, 16U);
    out[2] = ext_unit_float(packed, 8U);
    out[3] = ext_unit_float(packed, 0U);
}

static inline uint8_t ext_byte(float v)
{
    return (uint8_t)(clamp01(v) * 255.0f + 0.5f);
}

/* The v9 environments on the stored texel, as the two unit path computes
 * them (texture_env): an ALPHA texture is stored (1, 1, 1, A) and keeps the
 * incoming colour in REPLACE, BLEND and ADD; RGB and LUMINANCE textures keep
 * the incoming alpha under REPLACE. */
static void ext_classic(uint32_t mode, unsigned klass, const float prev[4], const float cs[4],
                        const float cc[4], float out[4])
{
    unsigned k;

    for (k = 0U; k < 4U; ++k)
        out[k] = prev[k];
    if (klass == ZZ9K_MGL_TEXCLASS_ALPHA &&
        (mode == GL_REPLACE || mode == GL_TEXTURE_ENV_BLEND || mode == GL_ADD)) {
        out[3] = clamp01(mode == GL_REPLACE ? cs[3] : prev[3] * cs[3]);
        return;
    }
    switch (mode) {
    case GL_REPLACE:
        for (k = 0U; k < 4U; ++k)
            out[k] = cs[k];
        if (klass == ZZ9K_MGL_TEXCLASS_RGB || klass == ZZ9K_MGL_TEXCLASS_LUMINANCE)
            out[3] = prev[3];
        break;
    case GL_MODULATE:
        for (k = 0U; k < 4U; ++k)
            out[k] = prev[k] * cs[k];
        break;
    case GL_DECAL:
        for (k = 0U; k < 3U; ++k)
            out[k] = cs[k] * cs[3] + prev[k] * (1.0f - cs[3]);
        break;
    case GL_TEXTURE_ENV_BLEND:
        for (k = 0U; k < 3U; ++k)
            out[k] = prev[k] * (1.0f - cs[k]) + cc[k] * cs[k];
        out[3] = prev[3] * cs[3];
        break;
    case GL_ADD:
        for (k = 0U; k < 3U; ++k)
            out[k] = prev[k] + cs[k];
        out[3] = prev[3] * cs[3];
        break;
    default:
        return;
    }
    for (k = 0U; k < 4U; ++k)
        out[k] = clamp01(out[k]);
}

/* The texel of unit u as a GL_COMBINE source: an ALPHA texture is (0, 0, 0, A)
 * and a texture without alpha has A = 1. */
static void ext_texture_source(unsigned u, ExtPixel *px, float out[4])
{
    memcpy(out, ext_tex(u, px), 4U * sizeof(float));
    ext_apply_class(g_ext.unit[u < MAX_TMU ? u : 0U].klass, out);
}

static void ext_source(unsigned u, uint32_t source, ExtPixel *px, const float primary[4],
                       const float prev[4], const float constant[4], float out[4])
{
    unsigned k;

    switch (source) {
    case 0x1702U: /* GL_TEXTURE */
        ext_texture_source(u, px, out);
        return;
    case MW_GL_CONSTANT:
        memcpy(out, constant, 4U * sizeof(float));
        return;
    case MW_GL_PRIMARY_COLOR:
        memcpy(out, primary, 4U * sizeof(float));
        return;
    case MW_GL_PREVIOUS:
        memcpy(out, prev, 4U * sizeof(float));
        return;
    case 0U: /* GL_ZERO */
    case 1U: /* GL_ONE */
        for (k = 0U; k < 4U; ++k)
            out[k] = source == 0U ? 0.0f : 1.0f;
        return;
    default:
        if (source >= MW_GL_TEXTURE0 && source < MW_GL_TEXTURE0 + MAX_TMU) {
            ext_texture_source(source - (uint32_t)MW_GL_TEXTURE0, px, out);
            return;
        }
    }
    for (k = 0U; k < 4U; ++k)
        out[k] = 0.0f;
}

static float ext_operand_alpha(uint32_t operand, const float c[4])
{
    return operand == MW_GL_ONE_MINUS_SRC_ALPHA ? 1.0f - c[3] : c[3];
}

static void ext_operand_rgb(uint32_t operand, const float c[4], float out[3])
{
    unsigned k;

    for (k = 0U; k < 3U; ++k) {
        switch (operand) {
        case MW_GL_ONE_MINUS_SRC_COLOR: out[k] = 1.0f - c[k]; break;
        case MW_GL_SRC_ALPHA: out[k] = c[3]; break;
        case MW_GL_ONE_MINUS_SRC_ALPHA: out[k] = 1.0f - c[3]; break;
        default: out[k] = c[k]; break;
        }
    }
}

static float ext_combine_mode(uint32_t mode, float a0, float a1, float a2)
{
    switch (mode) {
    case GL_REPLACE: return a0;
    case GL_ADD: return a0 + a1;
    case MW_GL_ADD_SIGNED: return a0 + a1 - 0.5f;
    case MW_GL_INTERPOLATE: return a0 * a2 + a1 * (1.0f - a2);
    case MW_GL_SUBTRACT: return a0 - a1;
    case MW_GL_MODULATE_ADD_ATI: return a0 * a2 + a1;
    case MW_GL_MODULATE_SIGNED_ADD_ATI: return a0 * a2 + a1 - 0.5f;
    case MW_GL_MODULATE_SUBTRACT_ATI: return a0 * a2 - a1;
    default: return a0 * a1; /* GL_MODULATE */
    }
}

/* ARB_texture_env_combine with ARB and EXT dot3, ARB_texture_env_crossbar and
 * ATI_texture_env_combine3.  ARB dot3 applies RGB_SCALE to its result, EXT dot3
 * applies neither scale; DOT3_RGBA replaces the alpha result with the dot product. */
static void ext_combine(unsigned u, const mw_stage_state *stage, ExtPixel *px,
                        const float primary[4], const float prev[4], const float constant[4],
                        float out[4])
{
    float arg_rgb[3][3];
    float arg_a[3];
    float source[4];
    const ExtUnit *eu = &g_ext.unit[u];
    unsigned i, k;
    uint32_t rgb_mode = stage->combine_rgb;
    int dot3 = rgb_mode == MW_GL_DOT3_RGB || rgb_mode == MW_GL_DOT3_RGBA ||
               rgb_mode == MW_GL_DOT3_RGB_EXT || rgb_mode == MW_GL_DOT3_RGBA_EXT;
    int dot3_alpha = rgb_mode == MW_GL_DOT3_RGBA || rgb_mode == MW_GL_DOT3_RGBA_EXT;
    int dot3_ext = rgb_mode == MW_GL_DOT3_RGB_EXT || rgb_mode == MW_GL_DOT3_RGBA_EXT;

    memset(arg_rgb, 0, sizeof(arg_rgb));
    memset(arg_a, 0, sizeof(arg_a));
    for (i = 0U; i < 3U; ++i) {
        if (i < eu->args_rgb) {
            ext_source(u, stage->src_rgb[i], px, primary, prev, constant, source);
            ext_operand_rgb(stage->operand_rgb[i], source, arg_rgb[i]);
        }
        if (i < eu->args_alpha) {
            ext_source(u, stage->src_alpha[i], px, primary, prev, constant, source);
            arg_a[i] = ext_operand_alpha(stage->operand_alpha[i], source);
        }
    }
    if (dot3) {
        float d = 4.0f * ((arg_rgb[0][0] - 0.5f) * (arg_rgb[1][0] - 0.5f) +
                          (arg_rgb[0][1] - 0.5f) * (arg_rgb[1][1] - 0.5f) +
                          (arg_rgb[0][2] - 0.5f) * (arg_rgb[1][2] - 0.5f));

        if (!dot3_ext)
            d *= stage->rgb_scale;
        d = clamp01(d);
        out[0] = out[1] = out[2] = d;
        out[3] = dot3_alpha ? d : clamp01(ext_combine_mode(stage->combine_alpha, arg_a[0], arg_a[1],
                                                           arg_a[2]) * (dot3_ext ? 1.0f : stage->alpha_scale));
        return;
    }
    for (k = 0U; k < 3U; ++k)
        out[k] = clamp01(ext_combine_mode(rgb_mode, arg_rgb[0][k], arg_rgb[1][k], arg_rgb[2][k]) *
                         stage->rgb_scale);
    out[3] = clamp01(ext_combine_mode(stage->combine_alpha, arg_a[0], arg_a[1], arg_a[2]) *
                     stage->alpha_scale);
}

/* Runs the texture environments of every enabled unit over the fragment colour
 * and adds the secondary colour.  Returns 0 when a coordinate has no sample. */
static int ext_shade(ExtPixel *px, uint32_t primary_color, uint32_t spec, uint32_t *out_color)
{
    float primary[4], prev[4], result[4];
    unsigned u, k;

    px->done = 0U;
    px->fail = 0;
    ext_color_floats(primary_color, primary);
    memcpy(prev, primary, sizeof(prev));
    for (u = 0U; u < g_ext.units; ++u) {
        const mw_stage_state *stage = &g_mw_state->stages[u];
        const float *cs;
        float constant[4];

        if (!g_ext.unit[u].active || !g_ext.unit[u].blend_ok)
            continue;
        for (k = 0U; k < 4U; ++k)
            constant[k] = clamp01(stage->env_color[k]);
        cs = ext_tex(u, px);
        if (px->fail)
            return 0;
        if (stage->environment == MW_EXT_COMBINE) {
            ext_combine(u, stage, px, primary, prev, constant, result);
        } else {
            ext_classic(stage->environment, g_ext.unit[u].klass, prev, cs, constant, result);
        }
        if (px->fail)
            return 0;
        memcpy(prev, result, sizeof(prev));
    }
    if (spec != 0U) {
        prev[0] += ext_unit_float(spec, 24U);
        prev[1] += ext_unit_float(spec, 16U);
        prev[2] += ext_unit_float(spec, 8U);
    }
    *out_color = ((uint32_t)ext_byte(prev[0]) << 24) | ((uint32_t)ext_byte(prev[1]) << 16) |
                 ((uint32_t)ext_byte(prev[2]) << 8) | (uint32_t)ext_byte(prev[3]);
    return 1;
}

static void ext_emit(int x, int y, float z, ExtPixel *px, uint32_t color, uint32_t spec,
                     float fog_coord, float polygon_offset)
{
    uint32_t index, depth_value;

    if (!fragment_depth(x, y, z, polygon_offset, &index, &depth_value))
        return;
    if (!ext_shade(px, color, spec, &color))
        return;
    fragment_output(index, depth_value, color, fog_coord);
}

static uint32_t interp_spec(const Vertex *a, const Vertex *b, const Vertex *c,
                            float wa, float wb, float wc, float denominator)
{
    const unsigned shifts[3] = {24U, 16U, 8U};
    uint32_t out = 0U;
    unsigned index;

    if (!g_ext.secondary)
        return 0U;
    if (g_state.shade_model == GL_FLAT)
        return a->flat_spec;
    for (index = 0U; index < 3U; ++index) {
        float value = (channel(a->spec, shifts[index]) * wa * a->inv_w +
                       channel(b->spec, shifts[index]) * wb * b->inv_w +
                       channel(c->spec, shifts[index]) * wc * c->inv_w) / denominator;

        out |= (uint32_t)(uint8_t)(clamp01(value / 255.0f) * 255.0f + 0.5f) << shifts[index];
    }
    return out;
}

static void triangle_fill_ext(const Vertex *a, const Vertex *b, const Vertex *c, float area,
                              int x0, int y0, int x1, int y1, float polygon_offset)
{
    float pa[MAX_TMU][4], pb[MAX_TMU][4], pc[MAX_TMU][4];
    float sx[MAX_TMU][4], sy[MAX_TMU][4];
    float wax = -(c->sy - b->sy) / area, wbx = -(a->sy - c->sy) / area, wcx = -(b->sy - a->sy) / area;
    float way = (c->sx - b->sx) / area, wby = (a->sx - c->sx) / area, wcy = (b->sx - a->sx) / area;
    int endpoint_depth = (a->sz == 0.0f || a->sz == 1.0f) && a->sz == b->sz && a->sz == c->sz;
    RastPoint pta = rast_to_fixed(a->sx, a->sy);
    RastPoint ptb = rast_to_fixed(b->sx, b->sy);
    RastPoint ptc = rast_to_fixed(c->sx, c->sy);
    ExtPixel px;
    unsigned u, k;
    int x, y;

    for (u = 0U; u < g_ext.units; ++u) {
        float ta[4], tb[4], tc[4];

        if (!g_ext.unit[u].active)
            continue;
        vertex_unit_tc(a, u, ta);
        vertex_unit_tc(b, u, tb);
        vertex_unit_tc(c, u, tc);
        for (k = 0U; k < 4U; ++k) {
            pa[u][k] = ta[k] * a->inv_w;
            pb[u][k] = tb[k] * b->inv_w;
            pc[u][k] = tc[k] * c->inv_w;
            sx[u][k] = wax * pa[u][k] + wbx * pb[u][k] + wcx * pc[u][k];
            sy[u][k] = way * pa[u][k] + wby * pb[u][k] + wcy * pc[u][k];
        }
    }
    px.grad = 1;
    for (y = y0; y <= y1; ++y) {
        float py = y + 0.5f;
        int left = x0, right = x1;

        raster_progress((uint32_t)(x1 - x0 + 1));
        edge_span(ptb, ptc, y, &left, &right);
        edge_span(ptc, pta, y, &left, &right);
        edge_span(pta, ptb, y, &left, &right);
        for (x = left; x <= right; ++x) {
            float wa = edge(b, c, x + 0.5f, py) / area;
            float wb = edge(c, a, x + 0.5f, py) / area;
            float wc = edge(a, b, x + 0.5f, py) / area;
            float denominator, z, fog_coord = 0.0f;
            uint32_t color, spec;

            if (wa < 0.0f) wa = 0.0f;
            if (wb < 0.0f) wb = 0.0f;
            if (wc < 0.0f) wc = 0.0f;
            denominator = wa * a->inv_w + wb * b->inv_w + wc * c->inv_w;
            if (denominator == 0.0f)
                continue;
            z = endpoint_depth ? a->sz : wa * a->sz + wb * b->sz + wc * c->sz;
            for (u = 0U; u < g_ext.units; ++u) {
                if (!g_ext.unit[u].active)
                    continue;
                for (k = 0U; k < 4U; ++k) {
                    px.a0[u][k] = wa * pa[u][k] + wb * pb[u][k] + wc * pc[u][k];
                    px.ax[u][k] = px.a0[u][k] + sx[u][k];
                    px.ay[u][k] = px.a0[u][k] + sy[u][k];
                }
            }
            if (g_state.enabled_flags & ZZ9K_MGL_STATE_FOG)
                fog_coord = (wa * a->fog_coord * a->inv_w + wb * b->fog_coord * b->inv_w +
                             wc * c->fog_coord * c->inv_w) / denominator;
            color = interp_color(a, b, c, wa, wb, wc, denominator);
            spec = interp_spec(a, b, c, wa, wb, wc, denominator);
            ext_emit(x, y, z, &px, color, spec, fog_coord, polygon_offset);
        }
    }
}

/* Attributes of a point on the segment a-b at `amount`, or of a single vertex
 * (b == NULL); no pixel footprint. */
static void ext_segment_pixel(const Vertex *a, const Vertex *b, float amount, ExtPixel *px)
{
    unsigned u, k;

    px->grad = 0;
    for (u = 0U; u < g_ext.units; ++u) {
        float ta[4], tb[4];

        if (!g_ext.unit[u].active)
            continue;
        vertex_unit_tc(a, u, ta);
        if (b) {
            vertex_unit_tc(b, u, tb);
            for (k = 0U; k < 4U; ++k)
                px->a0[u][k] = (1.0f - amount) * ta[k] * a->inv_w + amount * tb[k] * b->inv_w;
        } else {
            for (k = 0U; k < 4U; ++k)
                px->a0[u][k] = ta[k];
        }
    }
}

static void line_screen_ext(const Vertex *a, const Vertex *b, float polygon_offset)
{
    float dx = b->sx - a->sx;
    float dy = b->sy - a->sy;
    int width = g_state.line_width ? g_state.line_width : 1;
    int flat = g_state.shade_model == GL_FLAT;
    int major_x = fabsf(dx) >= fabsf(dy);
    float lo = major_x ? fminf(a->sx, b->sx) : fminf(a->sy, b->sy);
    float hi = major_x ? fmaxf(a->sx, b->sx) : fmaxf(a->sy, b->sy);
    int first = (int)ceilf(lo - 0.5f);
    int last = (int)floorf(hi - 0.5f);
    int step;
    ExtPixel px;

    if (dx == 0.0f && dy == 0.0f) {
        int cx = (int)floorf(a->sx + 0.5f);
        int cy = (int)floorf(a->sy + 0.5f);
        int x_start = cx - width / 2;
        int y_start = cy - width / 2;
        int x, y;

        ext_segment_pixel(a, NULL, 0.0f, &px);
        for (y = 0; y < width; ++y)
            for (x = 0; x < width; ++x)
                ext_emit(x_start + x, y_start + y, a->sz, &px,
                         flat ? a->flat_color : a->color,
                         flat ? a->flat_spec : a->spec, 0.0f, polygon_offset);
        return;
    }
    mark_dirty((int)floorf(fminf(a->sx, b->sx)) - width / 2, (int)floorf(fminf(a->sy, b->sy)) - width / 2,
               (int)ceilf(fmaxf(a->sx, b->sx)) + width / 2, (int)ceilf(fmaxf(a->sy, b->sy)) + width / 2);
    for (step = first; step <= last; ++step) {
        float centre = (float)step + 0.5f;
        float amount = major_x ? (centre - a->sx) / dx : (centre - a->sy) / dy;
        float minor = major_x ? a->sy + dy * amount : a->sx + dx * amount;
        float denominator = (1.0f - amount) * a->inv_w + amount * b->inv_w;
        float z, fog_coord;
        uint32_t color, spec;
        int span_first, span_last, w;

        if (denominator == 0.0f)
            continue;
        z = a->sz + (b->sz - a->sz) * amount;
        ext_segment_pixel(a, b, amount, &px);
        fog_coord = ((1.0f - amount) * a->fog_coord * a->inv_w + amount * b->fog_coord * b->inv_w) /
                    denominator;
        color = flat ? a->flat_color : color_lerp(a->color, b->color, amount);
        spec = !g_ext.secondary ? 0U :
               flat ? a->flat_spec : color_lerp(a->spec, b->spec, amount);
        span_first = (int)ceilf(minor - (float)width * 0.5f - 0.5f);
        span_last = (int)ceilf(minor + (float)width * 0.5f - 0.5f) - 1;
        for (w = span_first; w <= span_last; ++w) {
            if (major_x)
                ext_emit(step, w, z, &px, color, spec, fog_coord, polygon_offset);
            else
                ext_emit(w, step, z, &px, color, spec, fog_coord, polygon_offset);
        }
    }
}

static void point_pixels_ext(const Vertex *vertex, uint32_t color, int x_first, int x_last,
                             int y_first, int y_last, float polygon_offset)
{
    ExtPixel px;
    int x, y;

    ext_segment_pixel(vertex, NULL, 0.0f, &px);
    for (y = y_first; y <= y_last; ++y)
        for (x = x_first; x <= x_last; ++x)
            ext_emit(x, y, vertex->sz, &px, color, vertex->spec, vertex->fog_coord, polygon_offset);
}

/* GL 1.3 table 3.21, the same rule as ext_cube_face.  Ties take the first
 * axis that reaches the maximum, X then Y then Z.  A zero direction is +X. */
static int cube_face_of(const float d[3])
{
    float ax = fabsf(d[0]), ay = fabsf(d[1]), az = fabsf(d[2]);

    if (ax >= ay && ax >= az)
        return d[0] >= 0.0f ? 0 : 1;
    if (ay >= az)
        return d[1] >= 0.0f ? 2 : 3;
    return d[2] >= 0.0f ? 4 : 5;
}

/* Closed cone of `face`, including the boundary planes.  A zero direction
 * lies in every cone; cube_project rejects it. */
static int cube_in_cone(int face, const float d[3])
{
    float ax = fabsf(d[0]), ay = fabsf(d[1]), az = fabsf(d[2]);

    switch (face) {
    case 0: return d[0] >= 0.0f && ax >= ay && ax >= az;
    case 1: return d[0] <= 0.0f && ax >= ay && ax >= az;
    case 2: return d[1] >= 0.0f && ay >= ax && ay >= az;
    case 3: return d[1] <= 0.0f && ay >= ax && ay >= az;
    case 4: return d[2] >= 0.0f && az >= ax && az >= ay;
    default: return d[2] <= 0.0f && az >= ax && az >= ay;
    }
}

/* S = 0.5*(sc+|ma|), T = 0.5*(tc+|ma|), Q = |ma|.  On the selected face ma
 * is that component and is positive, so S/Q and T/Q are the CPU projection. */
static int cube_project(int face, const float d[3], float *s, float *t, float *q)
{
    float sc, tc, ma;

    switch (face) {
    case 0: ma = d[0]; sc = -d[2]; tc = -d[1]; break;
    case 1: ma = -d[0]; sc = d[2]; tc = -d[1]; break;
    case 2: ma = d[1]; sc = d[0]; tc = d[2]; break;
    case 3: ma = -d[1]; sc = d[0]; tc = -d[2]; break;
    case 4: ma = d[2]; sc = d[0]; tc = -d[1]; break;
    default: ma = -d[2]; sc = -d[0]; tc = -d[1]; break;
    }
    if (!(ma > 0.0f))
        return 0;
    *s = 0.5f * (sc + ma);
    *t = 0.5f * (tc + ma);
    *q = ma;
    return 1;
}

static int cube_dir_finite(const float d[3])
{
    return isfinite(d[0]) && isfinite(d[1]) && isfinite(d[2]);
}

static int cube_dir_zero(const float d[3])
{
    return d[0] == 0.0f && d[1] == 0.0f && d[2] == 0.0f;
}

static float cube_plane_dist(const float d[3], unsigned plane)
{
    switch (plane) {
    case 0U: return d[0] - d[1];
    case 1U: return d[0] + d[1];
    case 2U: return d[0] - d[2];
    case 3U: return d[0] + d[2];
    case 4U: return d[1] - d[2];
    default: return d[1] + d[2];
    }
}


static int cube_lerp(CubeVert *out, const CubeVert *a, const CubeVert *b, float amount)
{
    unsigned k;

    lerp_vertex_into(&out->v, &a->v, &b->v, amount, 1);
    for (k = 0U; k < 3U; ++k)
        out->d[k] = a->d[k] + (b->d[k] - a->d[k]) * amount;
    out->v.u0 = out->d[0];
    out->v.v0 = out->d[1];
    out->v.r0 = out->d[2];
    return project(&out->v);
}

static int cube_emit(const CubeVert *a, const CubeVert *b, const CubeVert *c, int face)
{
    MiniGLRixVertex va, vb, vc;
    float s, t, q;

    if (!cube_project(face, a->d, &s, &t, &q))
        return 0;
    va = (MiniGLRixVertex){ a->v.sx, a->v.sy, a->v.sz, a->v.inv_w, a->v.color,
                            s, t, q, a->v.u1, a->v.v1, a->v.q1, 0U, a->v.fog_coord };
    if (!cube_project(face, b->d, &s, &t, &q))
        return 0;
    vb = (MiniGLRixVertex){ b->v.sx, b->v.sy, b->v.sz, b->v.inv_w, b->v.color,
                            s, t, q, b->v.u1, b->v.v1, b->v.q1, 0U, b->v.fog_coord };
    if (!cube_project(face, c->d, &s, &t, &q))
        return 0;
    vc = (MiniGLRixVertex){ c->v.sx, c->v.sy, c->v.sz, c->v.inv_w, c->v.color,
                            s, t, q, c->v.u1, c->v.v1, c->v.q1, 0U, c->v.fog_coord };
    return minigl_rix_backend_add_triangle(&g_rix, &va, &vb, &vc);
}

static int cube_emit_poly(const CubePoly *poly, int face)
{
    unsigned i;

    if (poly->n < 3U)
        return 1;
    if (__builtin_expect(g_cube_dry, 0)) {
        float extent[CUBE_VERT_MAX];
        float s, t, q;

        for (i = 0U; i < poly->n; ++i) {
            if (!cube_project(face, poly->v[i].d, &s, &t, &q))
                return 0;
            extent[i] = fmaxf(fabsf(s), fmaxf(fabsf(t), fabsf(q)));
        }
        /* Each triangle of the fan is scaled by its own largest value. */
        for (i = 1U; i + 1U < poly->n; ++i)
            if (!minigl_rix_backend_cube_scale_ok(
                    fmaxf(extent[0], fmaxf(extent[i], extent[i + 1U]))))
                return 0;
        return 1;
    }
    if (!minigl_rix_backend_cube_face(&g_rix, (uint8_t)face))
        return 0;
    for (i = 1U; i + 1U < poly->n; ++i)
        if (!cube_emit(&poly->v[0], &poly->v[i], &poly->v[i + 1U], face))
            return 0;
    return 1;
}

static int cube_clip_side(const CubePoly *in, unsigned plane, int positive, CubePoly *out)
{
    unsigned i, n = 0U;

    for (i = 0U; i < in->n; ++i) {
        unsigned next = i + 1U == in->n ? 0U : i + 1U;
        float d0 = cube_plane_dist(in->v[i].d, plane);
        float d1 = cube_plane_dist(in->v[next].d, plane);
        int in0 = positive ? d0 >= 0.0f : d0 <= 0.0f;
        int in1 = positive ? d1 >= 0.0f : d1 <= 0.0f;

        if (in0) {
            if (n >= CUBE_VERT_MAX)
                return 0;
            out->v[n++] = in->v[i];
        }
        if (in0 != in1) {
            float amount = d0 / (d0 - d1);

            if (n >= CUBE_VERT_MAX || !cube_lerp(&out->v[n], &in->v[i], &in->v[next], amount))
                return 0;
            ++n;
        }
    }
    out->n = n;
    return 1;
}

static int cube_split_emit(const CubePoly *start)
{
    unsigned count = 1U, plane, i;

    g_cube_poly[0] = *start;
    for (plane = 0U; plane < 6U; ++plane) {
        unsigned next_count = 0U;

        for (i = 0U; i < count; ++i) {
            const CubePoly *poly = &g_cube_poly[i];
            int pos = 0, neg = 0;
            unsigned v;

            for (v = 0U; v < poly->n; ++v) {
                float dist = cube_plane_dist(poly->v[v].d, plane);

                if (dist > 0.0f) pos = 1;
                if (dist < 0.0f) neg = 1;
            }
            if (!(pos && neg)) {
                if (next_count >= CUBE_POLY_MAX)
                    return 0;
                g_cube_next[next_count++] = *poly;
                continue;
            }
            if (next_count + 2U > CUBE_POLY_MAX)
                return 0;
            if (!cube_clip_side(poly, plane, 1, &g_cube_next[next_count]) ||
                !cube_clip_side(poly, plane, 0, &g_cube_next[next_count + 1U]))
                return 0;
            {
                unsigned kept = next_count;

                if (g_cube_next[kept].n >= 3U)
                    ++next_count;
                if (g_cube_next[kept + 1U].n >= 3U) {
                    if (next_count != kept + 1U)
                        g_cube_next[next_count] = g_cube_next[kept + 1U];
                    ++next_count;
                }
            }
        }
        if (next_count == 0U)
            return 1;
        memcpy(g_cube_poly, g_cube_next, next_count * sizeof(g_cube_poly[0]));
        count = next_count;
    }
    for (i = 0U; i < count; ++i) {
        const CubePoly *poly = &g_cube_poly[i];
        float centre[3] = { 0.0f, 0.0f, 0.0f };
        int face, all_zero = 1;
        unsigned v, k;

        for (v = 0U; v < poly->n; ++v) {
            if (!cube_dir_zero(poly->v[v].d))
                all_zero = 0;
            for (k = 0U; k < 3U; ++k)
                centre[k] += poly->v[v].d[k];
        }
        if (all_zero) {
            /* A zero direction samples the centre of +X.  Q = 1 keeps S/Q. */
            if (g_cube_dry)
                continue;
            if (!minigl_rix_backend_cube_face(&g_rix, 0U))
                return 0;
            for (v = 1U; v + 1U < poly->n; ++v) {
                MiniGLRixVertex va, vb, vc;

                va = (MiniGLRixVertex){ poly->v[0].v.sx, poly->v[0].v.sy, poly->v[0].v.sz,
                    poly->v[0].v.inv_w, poly->v[0].v.color, 0.5f, 0.5f, 1.0f,
                    poly->v[0].v.u1, poly->v[0].v.v1, poly->v[0].v.q1, 0U, poly->v[0].v.fog_coord };
                vb = (MiniGLRixVertex){ poly->v[v].v.sx, poly->v[v].v.sy, poly->v[v].v.sz,
                    poly->v[v].v.inv_w, poly->v[v].v.color, 0.5f, 0.5f, 1.0f,
                    poly->v[v].v.u1, poly->v[v].v.v1, poly->v[v].v.q1, 0U, poly->v[v].v.fog_coord };
                vc = (MiniGLRixVertex){ poly->v[v + 1U].v.sx, poly->v[v + 1U].v.sy,
                    poly->v[v + 1U].v.sz, poly->v[v + 1U].v.inv_w, poly->v[v + 1U].v.color,
                    0.5f, 0.5f, 1.0f, poly->v[v + 1U].v.u1, poly->v[v + 1U].v.v1,
                    poly->v[v + 1U].v.q1, 0U, poly->v[v + 1U].v.fog_coord };
                if (!minigl_rix_backend_add_triangle(&g_rix, &va, &vb, &vc))
                    return 0;
            }
            continue;
        }
        face = cube_face_of(centre);
        for (v = 0U; v < poly->n; ++v)
            if (!cube_dir_zero(poly->v[v].d) && !cube_in_cone(face, poly->v[v].d))
                return 0;
        if (!cube_emit_poly(poly, face))
            return 0;
    }
    return 1;
}

/* GL_FLAT gives every vertex the provoking vertex's colour before the face
 * cut, so cut vertices interpolate equal colours and keep it. */
static void cube_load(CubeVert *out, const Vertex *v)
{
    out->v = *v;
    if (g_state.shade_model == GL_FLAT)
        out->v.color = v->flat_color;
    out->d[0] = v->u0;
    out->d[1] = v->v0;
    out->d[2] = v->r0;
}

/* One triangle whose directions are in u0, v0, r0.  A single face is exact.
 * A crossing triangle is cut on the six direction planes, attributes lerped
 * in clip space the way the frustum clipper lerps them.  0 falls the draw
 * back to the CPU. */
static int cube_submit(const Vertex *a, const Vertex *b, const Vertex *c)
{
    CubeVert va, vb, vc;
    int fa, fb, fc;

    cube_load(&va, a);
    cube_load(&vb, b);
    cube_load(&vc, c);
    if (!cube_dir_finite(va.d) || !cube_dir_finite(vb.d) || !cube_dir_finite(vc.d))
        return 0;
    fa = cube_face_of(va.d);
    fb = cube_face_of(vb.d);
    fc = cube_face_of(vc.d);
    if (fa == fb && fb == fc) {
        CubePoly one;

        one.v[0] = va;
        one.v[1] = vb;
        one.v[2] = vc;
        one.n = 3U;
        return cube_emit_poly(&one, fa) ||
               (cube_dir_zero(va.d) && cube_dir_zero(vb.d) && cube_dir_zero(vc.d) &&
                cube_split_emit(&one));
    }
    {
        CubePoly one;

        one.v[0] = va;
        one.v[1] = vb;
        one.v[2] = vc;
        one.n = 3U;
        return cube_split_emit(&one);
    }
}

/* The colour of every pixel of an untextured, unfogged triangle whose
 * colour does not vary: the flat colour, or the colour all three vertices
 * share.  interp_color's perspective blend of three equal channels lands
 * within a few float ulps of the channel, far inside the 0.5 its rounding
 * allows, so it returns the shared colour exactly. */
static int solid_triangle_color(const Vertex *a, const Vertex *b, const Vertex *c,
                                uint32_t *color)
{
    if (g_state.enabled_flags & (ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1 |
                                 ZZ9K_MGL_STATE_FOG))
        return 0;
    if (g_state.shade_model == GL_FLAT) {
        *color = a->flat_color;
        return 1;
    }
    *color = a->color;
    return a->color == b->color && a->color == c->color;
}

/* fragment() for pixels left..right of row y, all inside the target, in
 * one colour with no texture or fog and the depth test off, at a depth
 * inside [0, 1] (solid_depth_free): the scissor and alpha test decide for
 * the whole row, the stipple, stencil and colour write per pixel. */
static void solid_span(int y, int left, int right, uint32_t color)
{
    const uint32_t mask = g_state.color_mask & 0xfU;
    const int stencil = g_state.feature_flags & ZZ9K_MGL_FEATURE_STENCIL;
    const int logic = g_state.feature_flags & ZZ9K_MGL_FEATURE_LOGIC_OP;
    uint32_t index, row;
    int x;

    if (g_state.enabled_flags & ZZ9K_MGL_STATE_SCISSOR_TEST) {
        int32_t scissor_left = g_state.scissor_x;
        int32_t top = (int32_t)g_buffers.height - g_state.scissor_y - g_state.scissor_h;

        if (y < top || y >= top + g_state.scissor_h)
            return;
        if (left < scissor_left)
            left = scissor_left;
        if (right >= scissor_left + g_state.scissor_w)
            right = scissor_left + g_state.scissor_w - 1;
    }
    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_ALPHA_TEST) &&
        !compare(g_state.alpha_func ? g_state.alpha_func : GL_ALWAYS, channel(color, 0U),
                 g_state.alpha_ref > 255U ? g_state.alpha_ref >> 8 : g_state.alpha_ref))
        return;
    if (left > right || (!mask && !stencil))
        return;
    row = g_stipple ? stipple_row(y) : UINT32_MAX;
    if (!row)
        return;

    /* With a fixed source, each bit of a logic op is a function of one
     * destination bit. Its outputs for 0 and 1 give (dst & change) ^ base.
     * Converted attachments need the operation at their own bit widths. */
    const int direct = !g_buffers.convert_color &&
                       (logic || !(g_state.enabled_flags & ZZ9K_MGL_STATE_BLEND));
    uint32_t *target = g_buffers.color;
    uint32_t base = color, change = 0U;
    if (direct && mask) {
        uint32_t ones = color;
        if (logic) {
            base = logic_op(g_mw_state->logic_op, color, 0U);
            ones = logic_op(g_mw_state->logic_op, color, UINT32_MAX);
        }
        base = mask_color(0U, base);
        change = mask_color(UINT32_MAX, ones) ^ base;
    }

    index = (uint32_t)y * g_buffers.width + (uint32_t)left;
    for (x = left; x <= right; ++x, ++index) {
        if (!stipple_keeps(x, row))
            continue;
        if (stencil && !fragment_stencil(index, 0U))
            continue;
        if (!mask)
            continue;
        if (direct)
            target[index] = change ? (target[index] & change) ^ base : base;
        else
            store_shaded_color(target + index, color, mask, logic);
    }
}

/* With the depth test off a solid triangle's pixels need its barycentric
 * weights only to drop a pixel whose weights all vanish or whose
 * interpolated depth leaves [0, 1].  Neither can happen when every inv_w is
 * a positive normal number, every depth lies in [0, 0.998] (or all are the
 * same endpoint), and the clamped weights sum to 1 within 2^-10.  Two
 * things move that sum away from 1:
 * - edge() rounds each of its products, all below 4 m^2, where m bounds
 *   the coordinates: the three weights together are off by less than
 *   72 m^2 2^-24 / area;
 * - coverage comes from vertices snapped to 1/256 pixel, so a covered pixel
 *   centre can lie up to 1/256 pixel outside an unsnapped edge.  Its weight
 *   there, the edge's length times that distance over area, is clamped to
 *   zero, which raises the sum by less than the perimeter / (256 area).
 * Both together stay below 2^-10 when 72 m^2 + 65536 P < 16384 area, with
 * the perimeter P bounded by the sum of |dx| + |dy| over the edges. */
static int solid_depth_free(const Vertex *a, const Vertex *b, const Vertex *c, float area,
                            int endpoint_depth)
{
    const Vertex *v[3] = { a, b, c };
    float m = (float)(g_buffers.width > g_buffers.height ? g_buffers.width : g_buffers.height);
    float perimeter = 0.0f;
    unsigned i;

    if (g_state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_TEST)
        return 0;
    for (i = 0U; i < 3U; ++i) {
        const Vertex *next = v[(i + 1U) % 3U];

        if (!(v[i]->inv_w >= 1e-20f && v[i]->inv_w <= 1e20f) ||
            (!endpoint_depth && !(v[i]->sz >= 0.0f && v[i]->sz <= 0.998f)))
            return 0;
        m = fmaxf(m, fmaxf(fabsf(v[i]->sx), fabsf(v[i]->sy)));
        perimeter += fabsf(next->sx - v[i]->sx) + fabsf(next->sy - v[i]->sy);
    }
    return 72.0f * m * m + 65536.0f * perimeter < area * 16384.0f;
}

static void triangle_fill(const Vertex *first, const Vertex *second, const Vertex *third, float polygon_offset)
{
    const Vertex *v0 = first;
    const Vertex *v1 = second;
    const Vertex *v2 = third;
    float area = edge(v0, v1, v2->sx, v2->sy);
    int x0;
    int x1;
    int y0;
    int y1;

    if (!isfinite(area) || area == 0.0f) {
        clip_charge();
        return;
    }
    if (area < 0.0f) {
        v1 = third;
        v2 = second;
        area = -area;
    }
    /* Callers either project or form an integer pixel square. These
     * coordinates are finite; min/max tie signs do not affect a cast. */
    x0 = (int)floorf(min_f(v0->sx, min_f(v1->sx, v2->sx)));
    x1 = (int)ceilf(max_f(v0->sx, max_f(v1->sx, v2->sx)));
    y0 = (int)floorf(min_f(v0->sy, min_f(v1->sy, v2->sy)));
    y1 = (int)ceilf(max_f(v0->sy, max_f(v1->sy, v2->sy)));
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= g_buffers.width) x1 = (int)g_buffers.width - 1;
    if (y1 >= g_buffers.height) y1 = (int)g_buffers.height - 1;
    if (x0 > x1 || y0 > y1) {
        clip_charge();
        return;
    }
    if (g_rix_collecting != 0) {
        if (g_rix_collecting > 0) {
            clip_charge();
            if (__builtin_expect(g_cube_rix, 0)) {
                if (!cube_submit(v0, v1, v2))
                    g_rix_collecting = -1;
            } else {
                MiniGLRixVertex va = { v0->sx, v0->sy, v0->sz, v0->inv_w, v0->color,
                                       v0->u0, v0->v0, v0->q0, v0->u1, v0->v1, v0->q1, 0U,
                                       v0->fog_coord };
                MiniGLRixVertex vb = { v1->sx, v1->sy, v1->sz, v1->inv_w, v1->color,
                                       v1->u0, v1->v0, v1->q0, v1->u1, v1->v1, v1->q1, 0U,
                                       v1->fog_coord };
                MiniGLRixVertex vc = { v2->sx, v2->sy, v2->sz, v2->inv_w, v2->color,
                                       v2->u0, v2->v0, v2->q0, v2->u1, v2->v1, v2->q1, 0U,
                                       v2->fog_coord };

                if (g_state.shade_model == GL_FLAT) {
                    /* The flat colour render_clipped_polygon and the point
                     * square set: the provoking vertex's, as on the CPU. */
                    va.rgba = vb.rgba = vc.rgba = v0->flat_color;
                }
                if (g_rix_secondary) {
                    va.spec = v0->spec;
                    vb.spec = v1->spec;
                    vc.spec = v2->spec;
                    if (g_state.shade_model == GL_FLAT)
                        va.spec = vb.spec = vc.spec = v0->flat_spec;
                }

                if (!minigl_rix_backend_add_triangle(&g_rix, &va, &vb, &vc))
                    g_rix_collecting = -1;
            }
        }
        return;
    }
    clip_charge();
    if (g_ext.active) {
        mark_dirty(x0, y0, x1, y1);
        triangle_fill_ext(v0, v1, v2, area, x0, y0, x1, y1, polygon_offset);
        return;
    }

    Vertex a = *v0;
    Vertex b = *v1;
    Vertex c = *v2;
    int endpoint_depth = (a.sz == 0.0f || a.sz == 1.0f) && a.sz == b.sz && a.sz == c.sz;
    unsigned units;
    unsigned unit;
    TextureSlope slopes[MAX_TMU];
    int x;
    int y;
    /* Per-pixel mip gradients exist only for the CPU loop below; a
     * triangle queued for RasterIX above never reads them. */
    units = gradient_units();
    for (unit = 0U; unit < MAX_TMU; ++unit)
        if (units & (1U << unit))
            slopes[unit] = texture_slope(&a, &b, &c, unit,
                -(c.sy - b.sy) / area, -(a.sy - c.sy) / area, -(b.sy - a.sy) / area,
                (c.sx - b.sx) / area, (a.sx - c.sx) / area, (b.sx - a.sx) / area);
    mark_dirty(x0, y0, x1, y1);
    int is_fast_world = 0;
    int is_fast_lm_mt = 0;
    int is_fast_lm_blend = 0;
    int is_fast_alias = 0;

    const Texture *t0 = (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) ? g_bound_texture_info[0] : NULL;
    const Texture *t1 = (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) ? g_bound_texture_info[1] : NULL;
    const uint32_t *texels0 = NULL;
    const uint32_t *texels1 = NULL;
    float fw0 = 0.0f, fh0 = 0.0f;
    float fw1 = 0.0f, fh1 = 0.0f;
    uint32_t mask_x0 = 0U, mask_y0 = 0U;
    int max_x0 = 0, max_y0 = 0;
    int max_x1 = 0, max_y1 = 0;
    unsigned shift_y0 = 0U, shift_y1 = 0U;
    int depth_func_is_less = (g_state.depth_func == GL_LESS);
    int blend_is_mult = 0;
    int t0_keep_alpha = 0;
    int is_fast_hud = 0;
    uint8_t alpha_ref_byte = (uint8_t)(g_state.alpha_ref > 255U ? g_state.alpha_ref >> 8 : g_state.alpha_ref);
    /* Every branch of the specialized loop reads a three-byte depth value,
     * even if its own pixel write does not use depth. */
    int fast_target = !g_buffers.convert_color && g_buffers.depth && g_depth_bits == 24U;
    int base_depth_ok = fast_target &&
        (g_state.depth_func == GL_LEQUAL || g_state.depth_func == GL_LESS) &&
        (g_state.depth_near == 0U && g_state.depth_far == 0x00ffffffU) &&
        (g_state.depth_offset == 0.0f && polygon_offset == 0.0f) &&
        ((g_state.color_mask & 0xfU) == 0xfU) &&
        !(g_state.enabled_flags & (ZZ9K_MGL_STATE_ALPHA_TEST | ZZ9K_MGL_STATE_FOG | ZZ9K_MGL_STATE_SCISSOR_TEST)) &&
        !(g_state.feature_flags & FRAGMENT_FEATURES);

    if (base_depth_ok &&
        (g_state.enabled_flags & (ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE)) ==
            (ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE) &&
        !(g_state.enabled_flags & ZZ9K_MGL_STATE_BLEND) &&
        (g_state.enabled_flags & (ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1)) == ZZ9K_MGL_STATE_TEXTURE_2D_0 &&
        g_state.tex_env_mode[0] == GL_REPLACE &&
        t0 && t0->levels[0].size && t0->levels[0].klass != ZZ9K_MGL_TEXCLASS_ALPHA &&
        !mip_filter(t0->min_filter) && t0->min_filter == GL_LINEAR && t0->mag_filter == GL_LINEAR &&
        t0->wrap_s == GL_REPEAT && t0->wrap_t == GL_REPEAT &&
        (t0->levels[0].width & (t0->levels[0].width - 1U)) == 0U &&
        (t0->levels[0].height & (t0->levels[0].height - 1U)) == 0U)
    {
        is_fast_world = 1;
        t0_keep_alpha = replace_keeps_alpha(&t0->levels[0]);
        texels0 = (const uint32_t *)(g_buffers.texture_pool + t0->levels[0].offset);
        fw0 = (float)t0->levels[0].width;
        fh0 = (float)t0->levels[0].height;
        mask_x0 = t0->levels[0].width - 1U;
        mask_y0 = t0->levels[0].height - 1U;
        shift_y0 = (unsigned)__builtin_ctz((unsigned)t0->levels[0].width);
    }
    else if (base_depth_ok &&
        (g_state.enabled_flags & (ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE)) ==
            (ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE) &&
        !(g_state.enabled_flags & ZZ9K_MGL_STATE_BLEND) &&
        (g_state.enabled_flags & (ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1)) ==
            (ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1) &&
        g_state.tex_env_mode[0] == GL_REPLACE &&
        g_state.tex_env_mode[1] == GL_MODULATE &&
        t0 && t0->levels[0].size && t0->levels[0].klass != ZZ9K_MGL_TEXCLASS_ALPHA &&
        !mip_filter(t0->min_filter) && t0->min_filter == GL_LINEAR && t0->mag_filter == GL_LINEAR &&
        t0->wrap_s == GL_REPEAT && t0->wrap_t == GL_REPEAT &&
        (t0->levels[0].width & (t0->levels[0].width - 1U)) == 0U &&
        (t0->levels[0].height & (t0->levels[0].height - 1U)) == 0U &&
        t1 && t1->levels[0].size &&
        !mip_filter(t1->min_filter) && t1->min_filter == GL_LINEAR && t1->mag_filter == GL_LINEAR &&
        t1->wrap_s == GL_CLAMP && t1->wrap_t == GL_CLAMP &&
        (t1->levels[0].width & (t1->levels[0].width - 1U)) == 0U &&
        (t1->levels[0].height & (t1->levels[0].height - 1U)) == 0U)
    {
        is_fast_lm_mt = 1;
        t0_keep_alpha = replace_keeps_alpha(&t0->levels[0]);
        texels0 = (const uint32_t *)(g_buffers.texture_pool + t0->levels[0].offset);
        fw0 = (float)t0->levels[0].width;
        fh0 = (float)t0->levels[0].height;
        mask_x0 = t0->levels[0].width - 1U;
        mask_y0 = t0->levels[0].height - 1U;
        shift_y0 = (unsigned)__builtin_ctz((unsigned)t0->levels[0].width);

        texels1 = (const uint32_t *)(g_buffers.texture_pool + t1->levels[0].offset);
        fw1 = (float)t1->levels[0].width;
        fh1 = (float)t1->levels[0].height;
        max_x1 = (int)t1->levels[0].width - 1;
        max_y1 = (int)t1->levels[0].height - 1;
        shift_y1 = (unsigned)__builtin_ctz((unsigned)t1->levels[0].width);
    }
    else if (base_depth_ok &&
        (g_state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_TEST) &&
        !(g_state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_WRITE) &&
        (g_state.enabled_flags & ZZ9K_MGL_STATE_BLEND) &&
        (g_state.blend_equation == ZZ9K_MGL_WIRE_FUNC_ADD || g_state.blend_equation == GL_FUNC_ADD) &&
        (g_state.enabled_flags & (ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1)) == ZZ9K_MGL_STATE_TEXTURE_2D_0 &&
        (g_state.tex_env_mode[0] == GL_REPLACE || g_state.tex_env_mode[0] == GL_MODULATE) &&
        t0 && t0->levels[0].size && t0->levels[0].klass != ZZ9K_MGL_TEXCLASS_ALPHA &&
        !mip_filter(t0->min_filter) && t0->min_filter == GL_LINEAR && t0->mag_filter == GL_LINEAR &&
        t0->wrap_s == GL_CLAMP && t0->wrap_t == GL_CLAMP &&
        (t0->levels[0].width & (t0->levels[0].width - 1U)) == 0U &&
        (t0->levels[0].height & (t0->levels[0].height - 1U)) == 0U &&
        ((g_state.blend_src == GL_ZERO && g_state.blend_dst == GL_SRC_COLOR) ||
         (g_state.blend_src == GL_SRC_ALPHA && g_state.blend_dst == GL_ONE_MINUS_SRC_ALPHA &&
          (g_state.tex_env_mode[0] != GL_REPLACE ||
           t0->levels[0].klass != ZZ9K_MGL_TEXCLASS_LUMINANCE))))
    {
        is_fast_lm_blend = 1;
        blend_is_mult = (g_state.blend_src == GL_ZERO && g_state.blend_dst == GL_SRC_COLOR);
        texels0 = (const uint32_t *)(g_buffers.texture_pool + t0->levels[0].offset);
        fw0 = (float)t0->levels[0].width;
        fh0 = (float)t0->levels[0].height;
        max_x0 = (int)t0->levels[0].width - 1;
        max_y0 = (int)t0->levels[0].height - 1;
        shift_y0 = (unsigned)__builtin_ctz((unsigned)t0->levels[0].width);
    }
    else if (base_depth_ok &&
        (g_state.enabled_flags & (ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE)) ==
            (ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE) &&
        !(g_state.enabled_flags & ZZ9K_MGL_STATE_BLEND) &&
        (g_state.enabled_flags & (ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1)) == ZZ9K_MGL_STATE_TEXTURE_2D_0 &&
        g_state.tex_env_mode[0] == GL_MODULATE &&
        t0 && t0->levels[0].size &&
        !mip_filter(t0->min_filter) && t0->min_filter == GL_LINEAR && t0->mag_filter == GL_LINEAR &&
        t0->wrap_s == GL_REPEAT && t0->wrap_t == GL_REPEAT &&
        (t0->levels[0].width & (t0->levels[0].width - 1U)) == 0U &&
        (t0->levels[0].height & (t0->levels[0].height - 1U)) == 0U)
    {
        is_fast_alias = 1;
        t0_keep_alpha = t0->levels[0].internal_rgb;
        texels0 = (const uint32_t *)(g_buffers.texture_pool + t0->levels[0].offset);
        fw0 = (float)t0->levels[0].width;
        fh0 = (float)t0->levels[0].height;
        mask_x0 = t0->levels[0].width - 1U;
        mask_y0 = t0->levels[0].height - 1U;
        shift_y0 = (unsigned)__builtin_ctz((unsigned)t0->levels[0].width);
    }
    else if (fast_target &&
        !(g_state.enabled_flags & (ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE | ZZ9K_MGL_STATE_BLEND | ZZ9K_MGL_STATE_FOG | ZZ9K_MGL_STATE_SCISSOR_TEST)) &&
        !(g_state.feature_flags & FRAGMENT_FEATURES) &&
        (g_state.enabled_flags & (ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1)) == ZZ9K_MGL_STATE_TEXTURE_2D_0 &&
        (g_state.enabled_flags & ZZ9K_MGL_STATE_ALPHA_TEST) &&
        (g_state.alpha_func == GL_GREATER) &&
        (g_state.tex_env_mode[0] == GL_REPLACE) &&
        ((g_state.color_mask & 0xfU) == 0xfU) &&
        t0 && t0->levels[0].size && t0->levels[0].klass != ZZ9K_MGL_TEXCLASS_ALPHA &&
        t0->levels[0].klass != ZZ9K_MGL_TEXCLASS_LUMINANCE &&
        t0->min_filter == GL_NEAREST && t0->mag_filter == GL_NEAREST &&
        (t0->levels[0].width & (t0->levels[0].width - 1U)) == 0U &&
        (t0->levels[0].height & (t0->levels[0].height - 1U)) == 0U &&
        t0->wrap_s == GL_CLAMP && t0->wrap_t == GL_CLAMP)
    {
        is_fast_hud = 1;
        texels0 = (const uint32_t *)(g_buffers.texture_pool + t0->levels[0].offset);
        fw0 = (float)t0->levels[0].width;
        fh0 = (float)t0->levels[0].height;
        max_x0 = (int)t0->levels[0].width - 1;
        max_y0 = (int)t0->levels[0].height - 1;
        shift_y0 = (unsigned)__builtin_ctz((unsigned)t0->levels[0].width);
    }

    if (is_fast_world || is_fast_lm_mt || is_fast_lm_blend || is_fast_alias || is_fast_hud) {
        RastPoint pa = rast_to_fixed(a.sx, a.sy);
        RastPoint pb = rast_to_fixed(b.sx, b.sy);
        RastPoint pc = rast_to_fixed(c.sx, c.sy);
        float C_bc_base = (c.sx - b.sx);
        float C_ca_base = (a.sx - c.sx);
        float C_ab_base = (b.sx - a.sx);
        float dy_bc = c.sy - b.sy;
        float dy_ca = a.sy - c.sy;
        float dy_ab = b.sy - a.sy;
        float B_bc = 0.5f - b.sx;
        float B_ca = 0.5f - c.sx;
        float B_ab = 0.5f - a.sx;

        for (y = y0; y <= y1; ++y) {
            float py = y + 0.5f;
            int left = x0, right = x1;
            raster_progress((uint32_t)(x1 - x0 + 1));
            edge_span(pb, pc, y, &left, &right);
            edge_span(pc, pa, y, &left, &right);
            edge_span(pa, pb, y, &left, &right);
            if (left > right) continue;

            float C_bc = C_bc_base * (py - b.sy);
            float C_ca = C_ca_base * (py - c.sy);
            float C_ab = C_ab_base * (py - a.sy);
            uint32_t *color_row = &g_buffers.color[(uint32_t)y * g_buffers.width];
            uint8_t *depth_row = g_buffers.depth + (size_t)y * g_buffers.width * 3U;

            for (x = left; x <= right; ++x) {
                float fx = (float)x;
                float edge_bc = C_bc - dy_bc * (fx + B_bc);
                float edge_ca = C_ca - dy_ca * (fx + B_ca);
                float edge_ab = C_ab - dy_ab * (fx + B_ab);
                float wa = edge_bc / area;
                float wb = edge_ca / area;
                float wc = edge_ab / area;

                float z = endpoint_depth ? a.sz : (wa * a.sz + wb * b.sz + wc * c.sz);
                if (z < 0.0f || z > 1.0f) continue;
                uint32_t depth_val = (uint32_t)(z * 16777215.0f + 0.5f);

                uint8_t *dp = depth_row + (size_t)x * 3U;
                uint32_t curr_depth = ((uint32_t)dp[0] << 16) | ((uint32_t)dp[1] << 8) | dp[2];
                if (depth_func_is_less ? (depth_val >= curr_depth) : (depth_val > curr_depth))
                    continue;

                float q0 = wa * a.q0 * a.inv_w + wb * b.q0 * b.inv_w + wc * c.q0 * c.inv_w;
                if (q0 == 0.0f) continue;
                float inv_q0 = 1.0f / q0;
                float u0 = (wa * a.u0 * a.inv_w + wb * b.u0 * b.inv_w + wc * c.u0 * c.inv_w) * inv_q0;
                float v0 = (wa * a.v0 * a.inv_w + wb * b.v0 * b.inv_w + wc * c.v0 * c.inv_w) * inv_q0;

                if (is_fast_world) {
                    dp[0] = (uint8_t)(depth_val >> 16);
                    dp[1] = (uint8_t)(depth_val >> 8);
                    dp[2] = (uint8_t)depth_val;
                    uint32_t texel = sample_pot_linear_repeat(texels0, u0, v0, fw0, fh0, mask_x0, mask_y0, shift_y0);
                    if (t0_keep_alpha) texel = (texel & 0xffffff00U) | (a.color & 0xffU);
                    color_row[x] = texel;
                } else if (is_fast_lm_mt) {
                    float q1 = wa * a.q1 * a.inv_w + wb * b.q1 * b.inv_w + wc * c.q1 * c.inv_w;
                    if (q1 == 0.0f) continue;
                    float inv_q1 = 1.0f / q1;
                    float u1 = (wa * a.u1 * a.inv_w + wb * b.u1 * b.inv_w + wc * c.u1 * c.inv_w) * inv_q1;
                    float v1 = (wa * a.v1 * a.inv_w + wb * b.v1 * b.inv_w + wc * c.v1 * c.inv_w) * inv_q1;

                    dp[0] = (uint8_t)(depth_val >> 16);
                    dp[1] = (uint8_t)(depth_val >> 8);
                    dp[2] = (uint8_t)depth_val;

                    uint32_t t0_col = sample_pot_linear_repeat(texels0, u0, v0, fw0, fh0, mask_x0, mask_y0, shift_y0);
                    if (t0_keep_alpha) t0_col = (t0_col & 0xffffff00U) | (a.color & 0xffU);
                    uint32_t t1_col = sample_pot_linear_clamp(texels1, u1, v1, fw1, fh1, max_x1, max_y1, shift_y1);
                    color_row[x] = modulate(t0_col, t1_col);
                } else if (is_fast_lm_blend) {
                    uint32_t lm_tex = sample_pot_linear_clamp(texels0, u0, v0, fw0, fh0, max_x0, max_y0, shift_y0);
                    uint32_t dst = color_row[x];
                    if (blend_is_mult) {
                        color_row[x] = modulate(dst, lm_tex);
                    } else {
                        color_row[x] = blend_alpha_fast(lm_tex, dst, (uint8_t)(lm_tex & 0xffU));
                    }
                } else if (is_fast_hud) {
                    float q0 = wa * a.q0 * a.inv_w + wb * b.q0 * b.inv_w + wc * c.q0 * c.inv_w;
                    if (q0 == 0.0f) continue;
                    float inv_q0 = 1.0f / q0;
                    float u0 = (wa * a.u0 * a.inv_w + wb * b.u0 * b.inv_w + wc * c.u0 * c.inv_w) * inv_q0;
                    float v0 = (wa * a.v0 * a.inv_w + wb * b.v0 * b.inv_w + wc * c.v0 * c.inv_w) * inv_q0;
                    uint32_t texel = sample_pot_nearest_clamp(texels0, u0, v0, fw0, fh0, max_x0, max_y0, shift_y0);
                    if ((uint8_t)texel <= alpha_ref_byte) continue;
                    color_row[x] = texel;
                } else if (is_fast_alias) {
                    dp[0] = (uint8_t)(depth_val >> 16);
                    dp[1] = (uint8_t)(depth_val >> 8);
                    dp[2] = (uint8_t)depth_val;

                    float denominator = wa * a.inv_w + wb * b.inv_w + wc * c.inv_w;
                    uint32_t prim_col = (g_state.shade_model == GL_FLAT) ? a.flat_color :
                                        interp_color(&a, &b, &c, wa, wb, wc, denominator);
                    uint32_t t0_col = sample_pot_linear_repeat(texels0, u0, v0, fw0, fh0, mask_x0, mask_y0, shift_y0);
                    if (t0_keep_alpha) t0_col = (t0_col & 0xffffff00U) | (prim_col & 0xffU);
                    color_row[x] = modulate(prim_col, t0_col);
                }
            }
        }
        return;
    }
    RastPoint pa = rast_to_fixed(a.sx, a.sy);
    RastPoint pb = rast_to_fixed(b.sx, b.sy);
    RastPoint pc = rast_to_fixed(c.sx, c.sy);
    uint32_t solid_color;
    int solid = solid_triangle_color(&a, &b, &c, &solid_color);
    int weightless = solid && solid_depth_free(&a, &b, &c, area, endpoint_depth);
    /* MODULATE cannot raise alpha above unit 1's texel alpha, even with
     * NEON rounding. Keep invalid unit 0 modes on the path that reports them. */
    const uint16_t mode0 = g_state.tex_env_mode[0];
    const int early_alpha = (g_state.enabled_flags & ZZ9K_MGL_STATE_ALPHA_TEST) &&
        (g_state.alpha_func == GL_GREATER || g_state.alpha_func == GL_GEQUAL) &&
        g_state.tex_env_mode[1] == GL_MODULATE && t1 && t1->levels[0].size &&
        t0 && t0->levels[0].size &&
        (mode0 == GL_MODULATE || mode0 == GL_REPLACE || mode0 == GL_DECAL ||
         mode0 == GL_TEXTURE_ENV_BLEND || mode0 == GL_ADD);
    const unsigned min_alpha = alpha_ref_byte + (g_state.alpha_func == GL_GREATER);
    for (y = y0; y <= y1; ++y) {
        float py = y + 0.5f;
        float wa;
        float wb;
        float wc;
        int left = x0;
        int right = x1;
        raster_progress((uint32_t)(x1 - x0 + 1));
        edge_span(pb, pc, y, &left, &right);
        edge_span(pc, pa, y, &left, &right);
        edge_span(pa, pb, y, &left, &right);
        if (weightless) {
            solid_span(y, left, right, solid_color);
            continue;
        }
        if (solid) {
            for (x = left; x <= right; ++x) {
                wa = edge(&b, &c, x + 0.5f, py) / area;
                wb = edge(&c, &a, x + 0.5f, py) / area;
                wc = edge(&a, &b, x + 0.5f, py) / area;
                if (wa < 0.0f) wa = 0.0f;
                if (wb < 0.0f) wb = 0.0f;
                if (wc < 0.0f) wc = 0.0f;
                if (wa * a.inv_w + wb * b.inv_w + wc * c.inv_w == 0.0f)
                    continue;
                fragment(x, y, endpoint_depth ? a.sz : wa * a.sz + wb * b.sz + wc * c.sz,
                         0.0f, 0.0f, 0.0f, 0.0f, 0.0f, solid_color, NULL, polygon_offset);
            }
            continue;
        }
        for (x = left; x <= right; ++x) {
            wa = edge(&b, &c, x + 0.5f, py) / area;
            wb = edge(&c, &a, x + 0.5f, py) / area;
            wc = edge(&a, &b, x + 0.5f, py) / area;
            if (wa < 0.0f) wa = 0.0f;
            if (wb < 0.0f) wb = 0.0f;
            if (wc < 0.0f) wc = 0.0f;
            float denominator;
            float z;
            float u0;
            float v0;
            float u1;
            float v1;
            float q0;
            float q1;
            float fog_coord;

            uint32_t index, depth_value, color;
            uint32_t texel1 = 0U;
            TextureGradient grad0, grad1;
            z = endpoint_depth ? a.sz : wa * a.sz + wb * b.sz + wc * c.sz;
            if (!fragment_depth(x, y, z, polygon_offset, &index, &depth_value))
                continue;
            denominator = wa * a.inv_w + wb * b.inv_w + wc * c.inv_w;
            if (denominator == 0.0f)
                continue;
            if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) {
                q1 = wa * a.q1 * a.inv_w + wb * b.q1 * b.inv_w + wc * c.q1 * c.inv_w;
                if (q1 == 0.0f) continue;
                u1 = (wa * a.u1 * a.inv_w + wb * b.u1 * b.inv_w + wc * c.u1 * c.inv_w) / q1;
                v1 = (wa * a.v1 * a.inv_w + wb * b.v1 * b.inv_w + wc * c.v1 * c.inv_w) / q1;
                if (units & 2U) grad1 = texture_gradient(&slopes[1], u1, v1, q1);
            } else { u1 = 0.0f; v1 = 0.0f; }
            if (early_alpha) {
                texel1 = sample(t1, u1, v1, (units & 2U) ? &grad1 : NULL);
                if (channel(texel1, 0U) < min_alpha)
                    continue;
            }
            if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) {
                q0 = wa * a.q0 * a.inv_w + wb * b.q0 * b.inv_w + wc * c.q0 * c.inv_w;
                if (q0 == 0.0f) continue;
                u0 = (wa * a.u0 * a.inv_w + wb * b.u0 * b.inv_w + wc * c.u0 * c.inv_w) / q0;
                v0 = (wa * a.v0 * a.inv_w + wb * b.v0 * b.inv_w + wc * c.v0 * c.inv_w) / q0;
                if (units & 1U) grad0 = texture_gradient(&slopes[0], u0, v0, q0);
            } else { u0 = 0.0f; v0 = 0.0f; }

            fog_coord = (g_state.enabled_flags & ZZ9K_MGL_STATE_FOG) ?
                (wa * a.fog_coord * a.inv_w + wb * b.fog_coord * b.inv_w + wc * c.fog_coord * c.inv_w) / denominator : 0.0f;
            color = interp_color(&a, &b, &c, wa, wb, wc, denominator);
            color = apply_texture(0U, u0, v0, color, (units & 1U) ? &grad0 : NULL);
            color = early_alpha ? modulate(color, texel1) :
                apply_texture(1U, u1, v1, color, (units & 2U) ? &grad1 : NULL);
            fragment_output(index, depth_value, color, fog_coord);
        }
    }
}

/* A segment line_screen would draw, queued on RasterIX: width 1 only, and
 * no cube map (its face is chosen per vertex).  A zero-length segment is
 * line_screen's one-pixel square in the endpoint's colour. */
static void rix_line(const Vertex *a, const Vertex *b, int width)
{
    MiniGLRixVertex va = { a->sx, a->sy, a->sz, a->inv_w, a->color,
                           a->u0, a->v0, a->q0, a->u1, a->v1, a->q1, 0U, a->fog_coord };
    MiniGLRixVertex vb = { b->sx, b->sy, b->sz, b->inv_w, b->color,
                           b->u0, b->v0, b->q0, b->u1, b->v1, b->q1, 0U, b->fog_coord };
    int ok;

    clip_charge();
    if (width != 1 || g_cube_rix) {
        g_rix.reject_stage = MINIGL_RIX_REJECT_MODE;
        g_rix_collecting = -1;
        return;
    }
    if (g_rix_secondary) {
        va.spec = a->spec;
        vb.spec = b->spec;
    }
    if (a->sx == b->sx && a->sy == b->sy) {
        int x = (int)floorf(a->sx + 0.5f);
        int y = (int)floorf(a->sy + 0.5f);

        ok = minigl_rix_backend_add_point_square(&g_rix, x, y, x, y, &va);
    } else {
        if (g_state.shade_model == GL_FLAT) {
            va.rgba = vb.rgba = a->flat_color;
            if (g_rix_secondary)
                va.spec = vb.spec = a->flat_spec;
        }
        ok = minigl_rix_backend_add_line(&g_rix, &va, &vb);
    }
    if (!ok)
        g_rix_collecting = -1;
}

static void line_screen(const Vertex *a, const Vertex *b, float polygon_offset)
{
    float dx = b->sx - a->sx;
    float dy = b->sy - a->sy;
    int width = g_state.line_width ? g_state.line_width : 1;
    unsigned units = gradient_units();
    unsigned unit;
    TextureSlope slopes[MAX_TMU];

    if (g_rix_collecting != 0) {
        if (g_rix_collecting > 0)
            rix_line(a, b, width);
        return;
    }
    raster_progress((uint32_t)(fabsf(dx) + fabsf(dy) + 1.0f) * (uint32_t)width);
    if (g_ext.active) {
        line_screen_ext(a, b, polygon_offset);
        return;
    }
    if (dx == 0.0f && dy == 0.0f) {
        int cx = (int)floorf(a->sx + 0.5f);
        int cy = (int)floorf(a->sy + 0.5f);
        int x_start = cx - width / 2;
        int y_start = cy - width / 2;
        int x, y;
        for (y = 0; y < width; ++y)
            for (x = 0; x < width; ++x)
                fragment(x_start + x, y_start + y, a->sz, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, a->color, NULL, polygon_offset);
        return;
    }

    for (unit = 0U; unit < MAX_TMU; ++unit)
        if (units & (1U << unit)) {
            float squared = dx * dx + dy * dy;
            float ax = dx / squared;
            float ay = dy / squared;
            slopes[unit] = texture_slope(a, b, b, unit, -ax, ax, 0.0f, -ay, ay, 0.0f);
        }

    mark_dirty((int)floorf(fminf(a->sx, b->sx)) - width / 2, (int)floorf(fminf(a->sy, b->sy)) - width / 2,
               (int)ceilf(fmaxf(a->sx, b->sx)) + width / 2, (int)ceilf(fmaxf(a->sy, b->sy)) + width / 2);

    if (fabsf(dx) >= fabsf(dy)) {
        /* X-major line: step along X, widen column along Y */
        float x_min = fminf(a->sx, b->sx);
        float x_max = fmaxf(a->sx, b->sx);
        int start_x = (int)ceilf(x_min - 0.5f);
        int end_x = (int)floorf(x_max - 0.5f);

        for (int x = start_x; x <= end_x; ++x) {
            float px = (float)x + 0.5f;
            float amount = (px - a->sx) / dx;
            float py = a->sy + dy * amount;
            float denominator = (1.0f - amount) * a->inv_w + amount * b->inv_w;
            if (denominator == 0.0f) continue;
            float z = a->sz + (b->sz - a->sz) * amount;

            float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
            TextureGradient pixel_gradients[MAX_TMU];
            if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) {
                float q0 = (1.0f - amount) * a->q0 * a->inv_w + amount * b->q0 * b->inv_w;
                if (q0 == 0.0f) continue;
                u0 = ((1.0f - amount) * a->u0 * a->inv_w + amount * b->u0 * b->inv_w) / q0;
                v0 = ((1.0f - amount) * a->v0 * a->inv_w + amount * b->v0 * b->inv_w) / q0;
                if (units & 1U) pixel_gradients[0] = texture_gradient(&slopes[0], u0, v0, q0);
            }
            if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) {
                float q1 = (1.0f - amount) * a->q1 * a->inv_w + amount * b->q1 * b->inv_w;
                if (q1 == 0.0f) continue;
                u1 = ((1.0f - amount) * a->u1 * a->inv_w + amount * b->u1 * b->inv_w) / q1;
                v1 = ((1.0f - amount) * a->v1 * a->inv_w + amount * b->v1 * b->inv_w) / q1;
                if (units & 2U) pixel_gradients[1] = texture_gradient(&slopes[1], u1, v1, q1);
            }
            float fog_coord = ((1.0f - amount) * a->fog_coord * a->inv_w + amount * b->fog_coord * b->inv_w) / denominator;
            uint32_t color = g_state.shade_model == GL_FLAT ? a->flat_color : color_lerp(a->color, b->color, amount);

            /* Minor-axis span: pixel centres inside the half-open interval
             * [c - w/2, c + w/2), as llvmpipe covers wide aliased lines
             * (a width-1 line on an integer centre covers the pixel below). */
            int y_first = (int)ceilf(py - (float)width * 0.5f - 0.5f);
            int y_last = (int)ceilf(py + (float)width * 0.5f - 0.5f) - 1;
            for (int w = y_first; w <= y_last; ++w) {
                fragment(x, w, z, u0, v0, u1, v1, fog_coord, color, units ? pixel_gradients : NULL, polygon_offset);
            }
        }
    } else {
        /* Y-major line: step along Y, widen row along X */
        float y_min = fminf(a->sy, b->sy);
        float y_max = fmaxf(a->sy, b->sy);
        int start_y = (int)ceilf(y_min - 0.5f);
        int end_y = (int)floorf(y_max - 0.5f);

        for (int y = start_y; y <= end_y; ++y) {
            float py = (float)y + 0.5f;
            float amount = (py - a->sy) / dy;
            float px = a->sx + dx * amount;
            float denominator = (1.0f - amount) * a->inv_w + amount * b->inv_w;
            if (denominator == 0.0f) continue;
            float z = a->sz + (b->sz - a->sz) * amount;

            float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
            TextureGradient pixel_gradients[MAX_TMU];
            if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) {
                float q0 = (1.0f - amount) * a->q0 * a->inv_w + amount * b->q0 * b->inv_w;
                if (q0 == 0.0f) continue;
                u0 = ((1.0f - amount) * a->u0 * a->inv_w + amount * b->u0 * b->inv_w) / q0;
                v0 = ((1.0f - amount) * a->v0 * a->inv_w + amount * b->v0 * b->inv_w) / q0;
                if (units & 1U) pixel_gradients[0] = texture_gradient(&slopes[0], u0, v0, q0);
            }
            if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) {
                float q1 = (1.0f - amount) * a->q1 * a->inv_w + amount * b->q1 * b->inv_w;
                if (q1 == 0.0f) continue;
                u1 = ((1.0f - amount) * a->u1 * a->inv_w + amount * b->u1 * b->inv_w) / q1;
                v1 = ((1.0f - amount) * a->v1 * a->inv_w + amount * b->v1 * b->inv_w) / q1;
                if (units & 2U) pixel_gradients[1] = texture_gradient(&slopes[1], u1, v1, q1);
            }
            float fog_coord = ((1.0f - amount) * a->fog_coord * a->inv_w + amount * b->fog_coord * b->inv_w) / denominator;
            uint32_t color = g_state.shade_model == GL_FLAT ? a->flat_color : color_lerp(a->color, b->color, amount);

            /* Minor-axis span: pixel centres inside the half-open interval
             * [c - w/2, c + w/2), as llvmpipe covers wide aliased lines. */
            int x_first = (int)ceilf(px - (float)width * 0.5f - 0.5f);
            int x_last = (int)ceilf(px + (float)width * 0.5f - 0.5f) - 1;
            for (int w = x_first; w <= x_last; ++w) {
                fragment(w, y, z, u0, v0, u1, v1, fog_coord, color, units ? pixel_gradients : NULL, polygon_offset);
            }
        }
    }
}

/* Point squares beyond this many pixels from the origin stay on the
 * general triangle path. */
#define POINT_SQUARE_LIMIT 32768

/* The face and projected S, T, Q of a cube point; 0 sends the draw to the CPU. */
static __attribute__((noinline, cold)) int
point_cube_coords(const Vertex *vertex, float *ps, float *pt, float *pq)
{
    float d[3] = { vertex->u0, vertex->v0, vertex->r0 };
    int face = cube_dir_finite(d) ? cube_face_of(d) : -1;

    if (face < 0 ||
        (!cube_project(face, d, ps, pt, pq) &&
         !(cube_dir_zero(d) && (*ps = 0.5f, *pt = 0.5f, *pq = 1.0f, face = 0, 1))) ||
        (!g_cube_dry && !minigl_rix_backend_cube_face(&g_rix, (uint8_t)face)))
        return 0;
    if (g_cube_dry) {
        float extent = fmaxf(fabsf(*ps), fmaxf(fabsf(*pt), fabsf(*pq)));

        if (!minigl_rix_backend_cube_scale_ok(extent))
            return 0;
    }
    return 1;
}

static void point_screen(const Vertex *vertex, uint32_t color, float polygon_offset)
{
    int size = g_state.point_size ? g_state.point_size : 1;
    /* Pixels whose centres lie in the half-open square [c - s/2, c + s/2),
     * the same llvmpipe convention line_screen applies to its minor axis:
     * a size-1 point at a half-integer centre covers the pixel containing
     * that centre, and a boundary centre on the low edge is included while
     * one on the high edge is not. */
    int x_first = (int)ceilf(vertex->sx - (float)size * 0.5f - 0.5f);
    int x_last = (int)ceilf(vertex->sx + (float)size * 0.5f - 0.5f) - 1;
    int y_first = (int)ceilf(vertex->sy - (float)size * 0.5f - 0.5f);
    int y_last = (int)ceilf(vertex->sy + (float)size * 0.5f - 0.5f) - 1;
    int x, y;

    if (g_rix_collecting != 0) {
        /* RasterIX has no point primitive: queue the covered pixel square
         * as two triangles carrying the point's attributes.  The backend
         * aligns RasterIX samples with pixel centres, so the square's
         * pixel edges cover x_first..x_last and y_first..y_last with no
         * centre on an edge: the CPU coverage above, with no fill-rule tie. */
        /* A square of whole pixels well inside float's exact integers: both
         * triangles have the same positive area and the same box, so
         * triangle_fill's only decision is the clamped-box rejection below
         * and the backend gets the square itself, with no vertex copies. */
        if (x_first >= -POINT_SQUARE_LIMIT && x_last < POINT_SQUARE_LIMIT &&
            y_first >= -POINT_SQUARE_LIMIT && y_last < POINT_SQUARE_LIMIT &&
            x_first <= x_last && y_first <= y_last) {
            int x0 = x_first < 0 ? 0 : x_first;
            int y0 = y_first < 0 ? 0 : y_first;
            int x1 = x_last + 1 >= (int)g_buffers.width ? (int)g_buffers.width - 1 : x_last + 1;
            int y1 = y_last + 1 >= (int)g_buffers.height ? (int)g_buffers.height - 1 : y_last + 1;

            clip_charge();
            if (x0 > x1 || y0 > y1 || g_rix_collecting < 0)
                return;
            {
                float ps = vertex->u0, pt = vertex->v0, pq = vertex->q0;

                if (__builtin_expect(g_cube_rix, 0)) {
                    if (!point_cube_coords(vertex, &ps, &pt, &pq)) {
                        g_rix_collecting = -1;
                        return;
                    }
                    if (g_cube_dry)
                        return;
                }
                {
                    MiniGLRixVertex rix = { 0.0f, 0.0f, vertex->sz, vertex->inv_w, color,
                                            ps, pt, pq, vertex->u1, vertex->v1, vertex->q1,
                                            g_rix_secondary ? vertex->spec : 0U,
                                            vertex->fog_coord };

                    if (!minigl_rix_backend_add_point_square(&g_rix, x_first, y_first, x_last,
                                                             y_last, &rix))
                        g_rix_collecting = -1;
                }
            }
            return;
        }

        /* Larger coordinates: the generic triangles. */
        Vertex corner[4];
        unsigned index;

        for (index = 0U; index < 4U; ++index) {
            corner[index] = *vertex;
            corner[index].color = color;
            corner[index].flat_color = color;
        }
        corner[0].sx = corner[3].sx = (float)x_first;
        corner[1].sx = corner[2].sx = (float)x_last + 1.0f;
        corner[0].sy = corner[1].sy = (float)y_first;
        corner[2].sy = corner[3].sy = (float)y_last + 1.0f;
        /* A point's square: no polygon offset on RasterIX. */
        g_rix.primitive_triangles = 1U;
        triangle_fill(&corner[0], &corner[1], &corner[2], polygon_offset);
        triangle_fill(&corner[0], &corner[2], &corner[3], polygon_offset);
        g_rix.primitive_triangles = 0U;
        return;
    }
    mark_dirty(x_first, y_first, x_last, y_last);
    raster_progress((uint32_t)size * (uint32_t)size);
    if (g_ext.active) {
        point_pixels_ext(vertex, color, x_first, x_last, y_first, y_last, polygon_offset);
        return;
    }
    for (y = y_first; y <= y_last; ++y)
        for (x = x_first; x <= x_last; ++x)
            fragment(x, y, vertex->sz,
                     vertex->q0 != 0.0f ? vertex->u0 / vertex->q0 : 0.0f,
                     vertex->q0 != 0.0f ? vertex->v0 / vertex->q0 : 0.0f,
                     vertex->q1 != 0.0f ? vertex->u1 / vertex->q1 : 0.0f,
                     vertex->q1 != 0.0f ? vertex->v1 / vertex->q1 : 0.0f,
                     vertex->fog_coord, color, NULL, polygon_offset);
}

/* Takes ownership of `verts` (callers pass their own clip output): the face
 * colour and flat colour are written into it rather than into a copy. */
static void render_clipped_polygon(Vertex *verts, unsigned count, uint32_t flat_color)
{
    float area;
    float polygon_offset;
    int front;
    uint16_t face;
    unsigned i;

    if (count < 3U) {
        clip_charge();
        return;
    }
    area = 0.0f;
    for (i = 2U; i < count; ++i)
        area += edge(&verts[0], &verts[i - 1U], verts[i].sx, verts[i].sy);
    if (g_state.min_triangle_area > 0.0f && fabsf(area) < 2.0f * g_state.min_triangle_area) {
        clip_charge();
        return;
    }
    front = (g_state.front_face ? g_state.front_face : GL_CCW) == GL_CCW ? area < 0.0f : area > 0.0f;
    if (g_state.enabled_flags & ZZ9K_MGL_STATE_CULL_FACE) {
        face = g_state.cull_face_mode ? g_state.cull_face_mode : GL_BACK;
        if (face == GL_FRONT_AND_BACK || (front && face == GL_FRONT) || (!front && face == GL_BACK)) {
            clip_charge();
            return;
        }
    }
    for (i = 0U; i < count; ++i) {
        verts[i].color = front ? verts[i].front_color : verts[i].back_color;
        verts[i].flat_color = flat_color;
        if (g_ext.active || g_rix_secondary) {
            verts[i].spec = front ? verts[i].front_spec : verts[i].back_spec;
            verts[i].flat_spec = front ? g_flat_spec_front : g_flat_spec_back;
        }
    }
    polygon_offset = polygon_offset_polygon(verts, count);
    switch (g_state.polygon_mode ? g_state.polygon_mode : GL_FILL) {
    case GL_POINT:
        for (i = 0U; i < count; ++i)
            point_screen(&verts[i], verts[i].flat_color, polygon_offset);
        break;
    case GL_LINE:
        for (i = 0U; i < count; ++i)
            line_screen(&verts[i], &verts[i + 1U == count ? 0U : i + 1U], polygon_offset);
        break;
    default:
        g_stipple = fill_stipple();
        for (i = 2U; i < count; ++i) {
            if (i > 2U)
                g_clip_start_cycle = minigl_profile_cycles();
            triangle_fill(&verts[0], &verts[i - 1U], &verts[i], polygon_offset);
        }
        g_stipple = NULL;
        break;
    }
}

static void primitive_triangle_provoking(const Vertex *first, const Vertex *second,
                                         const Vertex *third, const Vertex *provoking)
{
    g_clip_start_cycle = minigl_profile_cycles();
    if (g_ext.active || g_rix_secondary) {
        g_flat_spec_front = provoking->front_spec;
        g_flat_spec_back = provoking->back_spec;
    }

    unsigned c0 = vertex_outcode(first);
    unsigned c1 = vertex_outcode(second);
    unsigned c2 = vertex_outcode(third);
    if ((c0 & c1 & c2) != 0U) {
        clip_charge();
        return;
    }
    if ((c0 | c1 | c2) == 0U) {
        Vertex clipped[3];
        clipped[0] = *first;
        clipped[1] = *second;
        clipped[2] = *third;
        if (!project(&clipped[0]) || !project(&clipped[1]) || !project(&clipped[2])) {
            clip_charge();
            return;
        }
        render_clipped_polygon(clipped, 3U, provoking->color);
        return;
    }

    Vertex input[3];
    Vertex clipped[CLIP_MAX_VERTICES];
    unsigned count;
    unsigned index;

    input[0] = *first;
    input[1] = *second;
    input[2] = *third;
    input[0].flat_color = input[1].flat_color = input[2].flat_color = provoking->color;
    count = clip_polygon_ex(input, 3U, clipped, 0);
    if (!count) {
        clip_charge();
        return;
    }
    for (index = 0U; index < count; ++index)
        if (!project(&clipped[index])) {
            clip_charge();
            return;
        }
    render_clipped_polygon(clipped, count, provoking->color);
}

static void primitive_triangle(const Vertex *first, const Vertex *second, const Vertex *third)
{
    primitive_triangle_provoking(first, second, third, third);
}

/* ---- wire-v9 triangle path for RasterIX collection -------------------------
 *
 * A fan, strip, quad or polygon shares vertices between triangles.  The wire
 * path converts each vertex once into a TriVertex, which also caches the
 * outcode and the screen projection, hands triangles around by pointer, and
 * keeps the unclipped RasterIX case free of struct copies.  Every decision
 * and every float expression is the one primitive_triangle, project,
 * render_clipped_polygon and triangle_fill apply to a triangle that needs no
 * clipping (the only kind this path accepts); triangles that touch a clip
 * plane, and all CPU rasterization, still go through those functions. */
typedef struct TriVertex {
    Vertex v;
    unsigned outcode;
    int projected;      /* 0 not yet, 1 inside the screen limits, -1 rejected */
} TriVertex;

static struct {
    int fast;           /* RasterIX collecting and a filled polygon mode */
    float viewport_w;
    float viewport_x;
    float viewport_h;
    float viewport_y;
    float target_height;
    float coord_limit;
    uint32_t right_bits;
    uint32_t target_height_bits;
    int width;
    int height;
    int front_is_negative;  /* GL_CCW front faces have negative screen area */
    int cull_enabled;
    int cull_front;
    int cull_back;
    int check_min_area;
    float min_area2;
} g_tri;

static void tri_prepare(void)
{
    uint16_t polygon_mode = g_state.polygon_mode ? g_state.polygon_mode : GL_FILL;
    uint16_t face;

    /* The projection fields alias eye position, which another triangle
     * sharing the vertex may still need when clipping. */
    g_tri.fast = g_rix_collecting > 0 && !g_user_clip_mask &&
                 polygon_mode != GL_POINT && polygon_mode != GL_LINE;
    g_tri.viewport_w = (float)g_state.viewport_w;
    g_tri.viewport_x = (float)g_state.viewport_x;
    g_tri.viewport_h = (float)g_state.viewport_h;
    g_tri.viewport_y = (float)g_state.viewport_y;
    g_tri.target_height = (float)g_buffers.height;
    g_tri.coord_limit = (float)RASTER_SCREEN_COORD_LIMIT;
    g_tri.width = (int)g_buffers.width;
    g_tri.height = (int)g_buffers.height;
    g_tri.right_bits = float_bits((float)g_buffers.width);
    g_tri.target_height_bits = float_bits(g_tri.target_height);
    g_tri.front_is_negative = (g_state.front_face ? g_state.front_face : GL_CCW) == GL_CCW;
    g_tri.cull_enabled = (g_state.enabled_flags & ZZ9K_MGL_STATE_CULL_FACE) != 0U;
    face = g_state.cull_face_mode ? g_state.cull_face_mode : GL_BACK;
    g_tri.cull_front = face == GL_FRONT_AND_BACK || face == GL_FRONT;
    g_tri.cull_back = face == GL_FRONT_AND_BACK || face == GL_BACK;
    g_tri.check_min_area = g_state.min_triangle_area > 0.0f;
    g_tri.min_area2 = 2.0f * g_state.min_triangle_area;
}

/* Same result as project(): the finiteness tests on x, y and z and on the
 * screen values are implied by the range tests below (an infinite or NaN
 * input gives an infinite or NaN screen value, also when 1/w underflows to
 * zero), so only w and sz are tested separately. */
static int project_tv(TriVertex *t)
{
    Vertex *vertex = &t->v;
    float inverse_w;
    float gl_y;

    if (t->projected != 0)
        return t->projected > 0;
    t->projected = -1;
    if (vertex->w == 0.0f || (vertex->w - vertex->w) != 0.0f)
        return 0;
    inverse_w = 1.0f / vertex->w;
    vertex->inv_w = inverse_w;
    vertex->sx = (vertex->x * inverse_w + 1.0f) * 0.5f * g_tri.viewport_w + g_tri.viewport_x;
    gl_y = (vertex->y * inverse_w + 1.0f) * 0.5f * g_tri.viewport_h + g_tri.viewport_y;
    vertex->sy = g_tri.target_height - gl_y;
    vertex->sz = vertex->z * inverse_w * 0.5f + 0.5f;
    if ((vertex->sz - vertex->sz) != 0.0f ||
        !(vertex->sx >= -g_tri.coord_limit && vertex->sx <= g_tri.coord_limit &&
          vertex->sy >= -g_tri.coord_limit && vertex->sy <= g_tri.coord_limit))
        return 0;
    t->projected = 1;
    return 1;
}

/* (int)floorf(x) and (int)ceilf(x) for the screen range project() admits. */
static inline int floor_to_int(float x)
{
    int i = (int)x;

    return i - (x < (float)i);
}

static inline int ceil_to_int(float x)
{
    int i = (int)x;

    return i + (x > (float)i);
}

/* The cube path copies three whole vertices; kept out of line so the common
 * triangle does not carry that stack frame.  `flat` is the provoking vertex's
 * colour, which cube_load applies under GL_FLAT. */
static __attribute__((noinline, cold)) void
triangle_unclipped_cube(const Vertex *v0, const Vertex *v1, const Vertex *v2,
                        uint32_t c0, uint32_t c1, uint32_t c2, uint32_t flat)
{
    Vertex ca = *v0, cb = *v1, cc = *v2;

    ca.color = c0;
    cb.color = c1;
    cc.color = c2;
    ca.flat_color = cb.flat_color = cc.flat_color = flat;
    clip_charge();
    if (!cube_submit(&ca, &cb, &cc))
        g_rix_collecting = -1;
}

static void triangle_unclipped(const Vertex *v0, const Vertex *v1, const Vertex *v2,
                               const Vertex *flat_provoking)
{
    float area = 0.0f;
    const Vertex *swap;
    const Vertex *provoking = flat_provoking;
    int front;
    int x0;
    int x1;
    int y0;
    int y1;
    uint32_t c0;
    uint32_t c1;
    uint32_t c2;

    area += edge(v0, v1, v2->sx, v2->sy);
    if (g_tri.check_min_area && fabsf(area) < g_tri.min_area2) {
        clip_charge();
        return;
    }
    front = g_tri.front_is_negative ? area < 0.0f : area > 0.0f;
    if (g_tri.cull_enabled && (front ? g_tri.cull_front : g_tri.cull_back)) {
        clip_charge();
        return;
    }
    if (!isfinite(area) || area == 0.0f) {
        clip_charge();
        return;
    }
    if (area < 0.0f) {
        swap = v1;
        v1 = v2;
        v2 = swap;
    }
    x0 = floor_to_int(min_f(v0->sx, min_f(v1->sx, v2->sx)));
    x1 = ceil_to_int(max_f(v0->sx, max_f(v1->sx, v2->sx)));
    y0 = floor_to_int(min_f(v0->sy, min_f(v1->sy, v2->sy)));
    y1 = ceil_to_int(max_f(v0->sy, max_f(v1->sy, v2->sy)));
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= g_tri.width) x1 = g_tri.width - 1;
    if (y1 >= g_tri.height) y1 = g_tri.height - 1;
    if (x0 > x1 || y0 > y1) {
        clip_charge();
        return;
    }
    if (front) {
        c0 = v0->front_color; c1 = v1->front_color; c2 = v2->front_color;
    } else {
        c0 = v0->back_color; c1 = v1->back_color; c2 = v2->back_color;
    }
    if (__builtin_expect(g_cube_rix, 0)) {
        triangle_unclipped_cube(v0, v1, v2, c0, c1, c2, provoking->color);
    } else {
        MiniGLRixVertex va = { v0->sx, v0->sy, v0->sz, v0->inv_w, c0,
                               v0->u0, v0->v0, v0->q0, v0->u1, v0->v1, v0->q1, 0U, v0->fog_coord };
        MiniGLRixVertex vb = { v1->sx, v1->sy, v1->sz, v1->inv_w, c1,
                               v1->u0, v1->v0, v1->q0, v1->u1, v1->v1, v1->q1, 0U, v1->fog_coord };
        MiniGLRixVertex vc = { v2->sx, v2->sy, v2->sz, v2->inv_w, c2,
                               v2->u0, v2->v0, v2->q0, v2->u1, v2->v1, v2->q1, 0U, v2->fog_coord };

        if (g_state.shade_model == GL_FLAT) {
            /* The CPU path's flat colour is the provoking vertex's colour,
             * whatever the face drawn; its flat secondary colour is that of
             * the face drawn. */
            va.rgba = vb.rgba = vc.rgba = provoking->color;
            if (g_rix_secondary)
                va.spec = vb.spec = vc.spec = front ? provoking->front_spec :
                                                      provoking->back_spec;
        } else if (g_rix_secondary) {
            va.spec = front ? v0->front_spec : v0->back_spec;
            vb.spec = front ? v1->front_spec : v1->back_spec;
            vc.spec = front ? v2->front_spec : v2->back_spec;
        }
        clip_charge();
        if (!minigl_rix_backend_add_triangle(&g_rix, &va, &vb, &vc))
            g_rix_collecting = -1;
    }
}

/* `provoking` is the vertex whose colour a GL_FLAT triangle takes: the third
 * vertex for a list, strip or fan, and the vertex GL names for the quads and
 * polygons lowered here. */
static void primitive_triangle_tv(TriVertex *a, TriVertex *b, TriVertex *c,
                                  const TriVertex *provoking)
{
    unsigned c0;
    unsigned c1;
    unsigned c2;

    if (!g_tri.fast || g_rix_collecting <= 0) {
        primitive_triangle_provoking(&a->v, &b->v, &c->v, &provoking->v);
        return;
    }
    g_clip_start_cycle = minigl_profile_cycles();
    c0 = a->outcode;
    c1 = b->outcode;
    c2 = c->outcode;
    if ((c0 & c1 & c2) != 0U) {
        clip_charge();
        return;
    }
    if ((c0 | c1 | c2) != 0U) {
        primitive_triangle_provoking(&a->v, &b->v, &c->v, &provoking->v);
        return;
    }
    if (!project_tv(a) || !project_tv(b) || !project_tv(c)) {
        clip_charge();
        return;
    }
    triangle_unclipped(&a->v, &b->v, &c->v, &provoking->v);
}

static void primitive_quad(const Vertex *first, const Vertex *second, const Vertex *third, const Vertex *fourth)
{
    Vertex input[4];
    Vertex clipped[CLIP_MAX_VERTICES];
    unsigned count;
    unsigned index;

    input[0] = *first;
    input[1] = *second;
    input[2] = *third;
    input[3] = *fourth;
    input[0].flat_color = input[1].flat_color = input[2].flat_color = input[3].flat_color = fourth->color;
    count = clip_polygon_ex(input, 4U, clipped, 0);
    if (!count)
        return;
    for (index = 0U; index < count; ++index)
        if (!project(&clipped[index]))
            return;
    render_clipped_polygon(clipped, count, fourth->color);
}

static void primitive_polygon(const Vertex *in, unsigned in_count)
{
    Vertex input[CLIP_MAX_VERTICES];
    Vertex clipped[CLIP_MAX_VERTICES];
    unsigned count;
    unsigned index;

    if (in_count < 3U || in_count + 6U > CLIP_MAX_VERTICES) {
        g_error |= RASTER_ERR_MEMORY;
        return;
    }
    for (index = 0U; index < in_count; ++index) {
        input[index] = in[index];
        input[index].flat_color = in[0].color;
    }
    count = clip_polygon_ex(input, in_count, clipped, 0);
    if (!count)
        return;
    for (index = 0U; index < count; ++index)
        if (!project(&clipped[index]))
            return;
    render_clipped_polygon(clipped, count, in[0].color);
}

static void primitive_line(const Vertex *first, const Vertex *second)
{
    Vertex input[2];
    Vertex clipped[CLIP_MAX_VERTICES];
    unsigned count;

    input[0] = *first;
    input[1] = *second;
    input[0].flat_color = input[1].flat_color = second->color;
    if ((g_ext.active && g_ext.secondary) || g_rix_secondary)
        input[0].flat_spec = input[1].flat_spec = second->spec;
    count = clip_polygon(input, 2U, clipped);
    if (count < 2U || !project(&clipped[0]) || !project(&clipped[count - 1U]))
        return;
    line_screen(&clipped[0], &clipped[count - 1U], 0.0f);
}

static void primitive_point(Vertex *vertex)
{
    if (vertex_outcode(vertex))
        return;
    if (project(vertex))
        point_screen(vertex, vertex->flat_color, 0.0f);
}

/* Segments are clipped parametrically, not as a 2-gon: polygon clipping of
 * a segment whose first endpoint is outside returns two copies of the same
 * crossing. */
static void primitive_line_user(const Vertex *first, const Vertex *second)
{
    Vertex clipped[2];
    unsigned any = vertex_outcode(first);
    unsigned second_code = vertex_outcode(second);
    float t0 = 0.0f;
    float t1 = 1.0f;

    if (any & second_code)
        return;
    any |= second_code;
    while (any) {
        unsigned stage = (unsigned)__builtin_ctz(any);
        float d0;
        float d1;
        float t;
        int inside0;
        int inside1;

        any &= any - 1U;
        d0 = plane(first, stage);
        d1 = plane(second, stage);
        inside0 = d0 >= 0.0f;
        inside1 = d1 >= 0.0f;
        if (inside0 && inside1)
            continue;
        if (!inside0 && !inside1)
            return;
        t = d0 / (d0 - d1);
        if (!isfinite(t))
            return;
        if (!inside0) {
            if (t > t0) t0 = t;
        } else if (t < t1) {
            t1 = t;
        }
        if (t0 > t1)
            return;
    }
    clipped[0] = t0 > 0.0f ? lerp_vertex(first, second, t0) : *first;
    clipped[1] = t1 < 1.0f ? lerp_vertex(first, second, t1) : *second;
    clipped[0].flat_color = clipped[1].flat_color = second->color;
    if ((g_ext.active && g_ext.secondary) || g_rix_secondary)
        clipped[0].flat_spec = clipped[1].flat_spec = second->spec;
    if (!project(&clipped[0]) || !project(&clipped[1]))
        return;
    line_screen(&clipped[0], &clipped[1], 0.0f);
}

static void v9_line(const Vertex *first, const Vertex *second)
{
    if (g_user_clip_mask) primitive_line_user(first, second);
    else primitive_line(first, second);
}

static uint32_t index_at(const uint8_t *indices, uint32_t first, uint32_t index)
{
    return indices ? be16(indices + (size_t)index * 2U) : first + index;
}

static int fetch_indexed(uint16_t stride, uint32_t base, const uint8_t *indices,
                         uint32_t first, uint32_t index, Vertex *out)
{
    uint32_t key = index_at(indices, first, index);
    unsigned slot = key & (VERTEX_CACHE_SIZE - 1U);
    if (g_vertex_cache_epoch[slot] == g_draw_epoch && g_vertex_cache_index[slot] == key) {
        *out = g_vertex_cache[slot];
        return 1;
    }
    if (!fetch(stride, base, key, out)) return 0;
    g_vertex_cache[slot] = *out;
    g_vertex_cache_index[slot] = key;
    g_vertex_cache_epoch[slot] = g_draw_epoch;
    return 1;
}

typedef struct PolygonStream {
    Vertex *first;
    Vertex *last;
    unsigned planes;
    unsigned seen, first_edges, last_edges;
    int anchor_edge, previous_edge;
    uint16_t mode;
    Vertex anchor;
    Vertex previous;
    unsigned count;
    uint32_t flat_color;
    uint32_t flat_spec;
    float area;
    float depth_bias;
    int depth_bias_ready;
    int front;
    int rejected;
    int measure;
} PolygonStream;

static void polygon_stream_boundary(const PolygonStream *stream,
                                    const Vertex *a, const Vertex *b)
{
    if (stream->mode == GL_POINT)
        point_screen(a, g_state.shade_model == GL_FLAT ? a->flat_color : a->color,
                     stream->depth_bias);
    else if (stream->mode == GL_LINE)
        line_screen(a, b, stream->depth_bias);
}

static void polygon_stream_emit(PolygonStream *stream, unsigned planes,
                                const Vertex *input, int boundary)
{
    if (planes) {
        unsigned stage = (unsigned)__builtin_ctz(planes);
        unsigned bit = 1U << stage;
        Vertex *last = &stream->last[stage];

        if (stream->seen & bit) {
            float da = plane(last, stage);
            float db = plane(input, stage);
            int inside = da >= 0.0f;
            int last_boundary = (stream->last_edges & bit) != 0U;

            planes &= planes - 1U;
            if (inside)
                polygon_stream_emit(stream, planes, last, last_boundary);
            if (inside != (db >= 0.0f)) {
                Vertex crossing = lerp_vertex(last, input, da / (da - db));

                /* Leaving the half-space starts a new boundary edge.
                 * Entering it continues the original edge. */
                polygon_stream_emit(stream, planes, &crossing, inside || last_boundary);
            }
        } else {
            stream->first[stage] = *input;
            stream->seen |= bit;
            if (boundary)
                stream->first_edges |= bit;
        }
        *last = *input;
        stream->last_edges = (stream->last_edges & ~bit) | (boundary ? bit : 0U);
        return;
    }

    Vertex vertex = *input;
    if (!project(&vertex)) { stream->rejected = 1; return; }
    vertex.flat_color = stream->flat_color;
    vertex.flat_spec = stream->flat_spec;
    if (stream->count == 0U) {
        stream->anchor = vertex;
        stream->anchor_edge = boundary;
    } else if (stream->count >= 2U) {
        float area = edge(&stream->anchor, &stream->previous, vertex.sx, vertex.sy);
        stream->area += area;
        if (!stream->depth_bias_ready &&
            (g_state.polygon_offset_factor == 0.0f ||
             (stream->mode && !(g_state.enabled_flags & polygon_offset_flag(stream->mode))) ||
             area != 0.0f)) {
            stream->depth_bias = polygon_offset_bias(&stream->anchor, &stream->previous,
                                                     &vertex, stream->mode);
            stream->depth_bias_ready = 1;
        }
        if (stream->count == 2U) {
            stream->anchor.color = stream->front ? stream->anchor.front_color : stream->anchor.back_color;
            stream->previous.color = stream->front ? stream->previous.front_color : stream->previous.back_color;
            if (g_ext.active) {
                stream->anchor.spec = stream->front ? stream->anchor.front_spec : stream->anchor.back_spec;
                stream->previous.spec = stream->front ? stream->previous.front_spec : stream->previous.back_spec;
            }
            if (!stream->measure && !stream->rejected && stream->anchor_edge)
                polygon_stream_boundary(stream, &stream->anchor, &stream->previous);
        }
        vertex.color = stream->front ? vertex.front_color : vertex.back_color;
        if (g_ext.active)
            vertex.spec = stream->front ? vertex.front_spec : vertex.back_spec;
        if (!stream->measure && !stream->rejected) {
            if (stream->mode == GL_FILL) {
                g_stipple = fill_stipple();
                triangle_fill(&stream->anchor, &stream->previous, &vertex, stream->depth_bias);
                g_stipple = NULL;
            } else if (stream->previous_edge) {
                polygon_stream_boundary(stream, &stream->previous, &vertex);
            }
        }
    }
    stream->previous = vertex;
    stream->previous_edge = boundary;
    ++stream->count;
}

static void polygon_stream_finish(PolygonStream *stream)
{
    for (unsigned planes = stream->planes; planes; planes &= planes - 1U) {
        unsigned stage = (unsigned)__builtin_ctz(planes);
        unsigned bit = 1U << stage;

        if (stream->seen & bit)
            polygon_stream_emit(stream, planes, &stream->first[stage],
                                (stream->first_edges & bit) != 0U);
    }
    if (!stream->measure && !stream->rejected && stream->count >= 3U &&
        stream->previous_edge)
        polygon_stream_boundary(stream, &stream->previous, &stream->anchor);
}

static int polygon_stream_visible(const PolygonStream *stream, int *front)
{
    uint16_t face = g_state.cull_face_mode ? g_state.cull_face_mode : GL_BACK;

    if (stream->rejected || stream->count < 3U ||
        fabsf(stream->area) < 2.0f * g_state.min_triangle_area)
        return 0;
    *front = (g_state.front_face ? g_state.front_face : GL_CCW) == GL_CCW ?
             stream->area < 0.0f : stream->area > 0.0f;
    return !(g_state.enabled_flags & ZZ9K_MGL_STATE_CULL_FACE) ||
           (face != GL_FRONT_AND_BACK && !(*front && face == GL_FRONT) &&
            !(!*front && face == GL_BACK));
}

static void large_polygon(uint16_t stride, uint32_t base, const uint8_t *indices,
                          uint32_t first, uint32_t count)
{
    PolygonStream stream;
    Vertex first_clip[6], last_clip[6];
    uint32_t index;
    unsigned pass;
    float depth_bias = 0.0f;
    int depth_bias_ready = 0;
    int front = 0;
    uint16_t mode = g_state.polygon_mode ? g_state.polygon_mode : GL_FILL;
    for (pass = 0U; pass < 2U; ++pass) {
        memset(&stream, 0, sizeof(stream));
        stream.first = first_clip;
        stream.last = last_clip;
        stream.planes = 63U;
        stream.mode = mode;
        stream.measure = pass == 0U;
        stream.front = front;
        stream.depth_bias = depth_bias;
        stream.depth_bias_ready = depth_bias_ready;
        for (index = 0U; index < count; ++index) {
            Vertex vertex;
            if (!fetch_indexed(stride, base, indices, first, index, &vertex)) return;
            if (index == 0U) stream.flat_color = vertex.color;
            polygon_stream_emit(&stream, stream.planes, &vertex, 1);
        }
        polygon_stream_finish(&stream);
        if (pass == 0U && !stream.depth_bias_ready && stream.count >= 2U) {
            stream.depth_bias = polygon_offset_bias(&stream.anchor, &stream.previous,
                                                    &stream.previous, stream.mode);
            stream.depth_bias_ready = 1;
        }
        if (pass == 0U) {
            depth_bias = stream.depth_bias;
            depth_bias_ready = stream.depth_bias_ready;
            if (!polygon_stream_visible(&stream, &front))
                return;
        }
    }
}

static void assemble(uint16_t mode, uint16_t stride, uint32_t base, const uint8_t *indices,
                     uint32_t first, uint32_t count)
{
    uint32_t index;
    Vertex a;
    Vertex b;
    Vertex c;
    Vertex d;
    if (++g_draw_epoch == 0U) {
        memset(g_vertex_cache_epoch, 0, sizeof(g_vertex_cache_epoch));
        g_draw_epoch = 1U;
    }
    if (mode == GL_POINTS) {
        for (index = 0U; index < count; ++index)
            if (fetch_indexed(stride, base, indices, first, index, &a)) primitive_point(&a);
        return;
    }
    if (mode == GL_LINES) {
        for (index = 1U; index < count; index += 2U)
            if (fetch_indexed(stride, base, indices, first, index - 1U, &a) &&
                fetch_indexed(stride, base, indices, first, index, &b)) primitive_line(&a, &b);
        return;
    }
    if (mode == GL_LINE_STRIP || mode == GL_LINE_LOOP) {
        for (index = 1U; index < count; ++index)
            if (fetch_indexed(stride, base, indices, first, index - 1U, &a) &&
                fetch_indexed(stride, base, indices, first, index, &b)) primitive_line(&a, &b);
        if (mode == GL_LINE_LOOP && count > 2U &&
            fetch_indexed(stride, base, indices, first, count - 1U, &a) &&
            fetch_indexed(stride, base, indices, first, 0U, &b)) primitive_line(&a, &b);
        return;
    }
    if (mode == GL_TRIANGLES) {
        for (index = 2U; index < count; index += 3U)
            if (fetch_indexed(stride, base, indices, first, index - 2U, &a) &&
                fetch_indexed(stride, base, indices, first, index - 1U, &b) &&
                fetch_indexed(stride, base, indices, first, index, &c)) primitive_triangle(&a, &b, &c);
        return;
    }
    if (mode == GL_TRIANGLE_STRIP) {
        if (count < 3U) return;
        if (!fetch_indexed(stride, base, indices, first, 0U, &a) ||
            !fetch_indexed(stride, base, indices, first, 1U, &b)) return;
        for (index = 2U; index < count; ++index) {
            if (!fetch_indexed(stride, base, indices, first, index, &c)) return;
            if (index & 1U) primitive_triangle(&b, &a, &c);
            else primitive_triangle(&a, &b, &c);
            a = b;
            b = c;
        }
        return;
    }
    if (mode == GL_TRIANGLE_FAN) {
        if (count < 3U) return;
        if (!fetch_indexed(stride, base, indices, first, 0U, &a) ||
            !fetch_indexed(stride, base, indices, first, 1U, &b)) return;
        for (index = 2U; index < count; ++index) {
            if (!fetch_indexed(stride, base, indices, first, index, &c)) return;
            primitive_triangle(&a, &b, &c);
            b = c;
        }
        return;
    }
    if (mode == GL_POLYGON) {
        Vertex poly[CLIP_MAX_VERTICES];
        if (count > CLIP_MAX_VERTICES - 6U) {
            large_polygon(stride, base, indices, first, count);
            return;
        }
        if (count < 3U) {
            g_error |= RASTER_ERR_MEMORY;
            return;
        }
        for (index = 0U; index < count; ++index)
            if (!fetch_indexed(stride, base, indices, first, index, &poly[index])) return;
        primitive_polygon(poly, count);
        return;
    }
    if (mode == GL_QUADS) {
        for (index = 3U; index < count; index += 4U)
            if (fetch_indexed(stride, base, indices, first, index - 3U, &a) &&
                fetch_indexed(stride, base, indices, first, index - 2U, &b) &&
                fetch_indexed(stride, base, indices, first, index - 1U, &c) &&
                fetch_indexed(stride, base, indices, first, index, &d)) {
                primitive_quad(&a, &b, &c, &d);
            }
        return;
    }
    if (mode == GL_QUAD_STRIP) {
        for (index = 3U; index < count; index += 2U)
            if (fetch_indexed(stride, base, indices, first, index - 3U, &a) &&
                fetch_indexed(stride, base, indices, first, index - 2U, &b) &&
                fetch_indexed(stride, base, indices, first, index - 1U, &c) &&
                fetch_indexed(stride, base, indices, first, index, &d)) {
                primitive_quad(&a, &b, &d, &c);
            }
        return;
    }
    g_error |= RASTER_ERR_VERTEX;
}

void minigl_raster_init(void)
{
    unsigned index;

    g_user_clip_mask = 0U;
    g_mw_state = NULL;

    /* Wire-v9 contexts supply all renderer storage before initialization.
     * Never resurrect the retired MGL5 fixed DDR staging window here. */
    if (!ready()) {
        g_error |= RASTER_ERR_MEMORY;
        return;
    }
    minigl_rix_backend_reinit(&g_rix,
                              g_rix_platform_set ? &g_rix_platform : NULL);
    g_rix.stencil_target_address = g_buffers.stencil_address;
    memset(&g_rix_diagnostics, 0, sizeof(g_rix_diagnostics));
    g_rix_depth_z16 = 0;
    g_rix_cpu_round_trips = 0U;
    g_rix_cpu_frame = 0;
    for (index = 0U; index < 4U; ++index) {
        identity(g_matrix[index]);
        g_matrix_is_identity[index] = 1U;
        g_matrix_valid[index] = 0U;
    }
    update_mvp();
    memset(g_stack_depth, 0, sizeof(g_stack_depth));
    memset(&g_state, 0, sizeof(g_state));
    g_state_valid = 0U;
    memset(g_textures, 0, sizeof(g_textures));
    texture_initialize(&g_default_texture, 0U);
    g_texture_allocations = NULL;
    g_texture_used = 0U;
    memset(g_texture_lookup, 0, sizeof(g_texture_lookup));
    memset(g_bound_texture, 0, sizeof(g_bound_texture));
    for (index = 0U; index < MAX_TMU; ++index) g_bound_texture_info[index] = &g_default_texture;
    g_dirty_valid = 0;
    g_depth_bits = 24U;
    g_state.blend_src = GL_ONE;
    g_state.blend_dst = GL_ZERO;
    g_state.blend_src_alpha = GL_ONE;
    g_state.blend_dst_alpha = GL_ZERO;
    g_state.blend_equation = GL_FUNC_ADD;
    g_state.depth_func = GL_LESS;
    g_state.depth_far = 0x00ffffffU;
    g_state.enabled_flags = ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    g_polygon_offset_units = g_state.polygon_offset_units / (float)depth_max();
    g_polygon_depth_scale = ((float)g_state.depth_far - (float)g_state.depth_near) / 16777215.0f;
    g_state.color_mask = 0xfU;
    g_state.viewport_w = g_buffers.width;
    g_state.viewport_h = g_buffers.height;
    g_state.polygon_mode = GL_FILL;
    g_state.point_size = 1U;
    g_state.line_width = 1U;
    g_state.tex_env_mode[0] = GL_MODULATE;
    g_state.tex_env_mode[1] = GL_MODULATE;
    minigl_lighting_reset();
    minigl_lighting_modelview(g_matrix[0]);
}

static void rix_clear_stencil_target(uint32_t mask, uint32_t color, uint32_t depth)
{
    uint32_t rgb_mask = g_state.color_mask & 7U;

    if (rgb_mask == 0U)
        mask &= ~GL_COLOR_BUFFER_BIT;
    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_WRITE) == 0U)
        mask &= ~GL_DEPTH_BUFFER_BIT;
    if (g_state.stencil.write_mask == 0U)
        mask &= ~GL_STENCIL_BUFFER_BIT;
    if (mask == 0U ||
        ((g_state.enabled_flags & ZZ9K_MGL_STATE_SCISSOR_TEST) != 0U &&
         (g_state.scissor_w == 0U || g_state.scissor_h == 0U)))
        return;
    /* Reject unsupported colour writes before preparing, or the rejected
     * clear could still quantize the CPU-format target in place. */
    if (!minigl_raster_stencil_supported() ||
        !minigl_rix_backend_available(&g_rix) ||
        ((mask & GL_COLOR_BUFFER_BIT) != 0U && rgb_mask != 7U) ||
        !rix_prepare_target() ||
        !minigl_rix_backend_clear(&g_rix, g_buffers.width, g_buffers.height,
                                  (uintptr_t)g_buffers.color, (uintptr_t)g_buffers.depth,
                                  mask, color, depth)) {
        g_error |= RASTER_ERR_REQUIRED_HARDWARE;
        return;
    }
    if ((mask & GL_COLOR_BUFFER_BIT) != 0U)
        mark_dirty(0, 0, (int)g_buffers.width - 1, (int)g_buffers.height - 1);
}

void minigl_raster_clear(uint32_t mask, uint32_t color, uint32_t depth)
{
    int x0 = 0;
    int y0 = 0;
    int x1;
    int y1;
    int32_t y;
    int32_t x;
    uint32_t scaled_depth;
    uint32_t clear_mask;

    if (!ready())
        return;
    if (g_buffers.stencil_address != 0U) {
        rix_clear_stencil_target(mask, color, depth);
        return;
    }
    /*
     * Apply the write masks before either clear path: glDepthMask(GL_FALSE)
     * must keep the depth buffer intact. A legacy stencil-only clear is
     * a no-op. The colour path derives from
     * the per-channel colour mask below.
     */
    clear_mask = mask;
    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_WRITE) == 0U)
        clear_mask &= ~(GL_DEPTH_BUFFER_BIT | 2U);
    if ((clear_mask & (GL_COLOR_BUFFER_BIT | 1U | GL_DEPTH_BUFFER_BIT | 2U)) == 0U)
        return;
    if (!g_context_backend_logged) {
        g_context_backend_logged = 1;
        minigl_rix_backend_log_context_backend(&g_rix);
    }
    if (!g_buffers.cpu_only && minigl_rix_backend_available(&g_rix) &&
        rix_clear_replaces_targets(clear_mask) &&
        (g_state.color_mask & 7U) == 7U) {
        /* RasterIX rewrites both targets in full (RGB565 keeps no alpha):
         * drop CPU-format copies. */
        rix_cpu_dirty_release(g_buffers.color, 1);
        rix_cpu_dirty_release(g_buffers.depth, 1);
    }
    if (!g_buffers.cpu_only && minigl_rix_backend_available(&g_rix) &&
        (rix_clear_replaces_targets(clear_mask) || rix_prepare_target()) &&
        minigl_rix_backend_clear(&g_rix, g_buffers.width, g_buffers.height,
                                 (uintptr_t)g_buffers.color, (uintptr_t)g_buffers.depth,
                                 clear_mask, color, depth)) {
        if (!rix_target_is_rgb565())
            rix_adopt_cleared_targets();
        if (((clear_mask & GL_COLOR_BUFFER_BIT) != 0U) || ((clear_mask & 1U) != 0U))
            mark_dirty(0, 0, (int)g_buffers.width - 1, (int)g_buffers.height - 1);
        return;
    }
    if (!rix_cpu_visible())
        return;
    scaled_depth = depth >> (24U - (g_depth_bits == 16U ? 16U : 24U));
    x1 = (int)g_buffers.width - 1;
    y1 = (int)g_buffers.height - 1;
    if (g_state.enabled_flags & ZZ9K_MGL_STATE_SCISSOR_TEST) {
        /* The same rectangle the per-pixel scissor test accepted: clamp the
         * clear loops instead of testing every pixel. */
        int32_t left = g_state.scissor_x;
        int32_t right = left + g_state.scissor_w;
        int32_t top = (int32_t)g_buffers.height - g_state.scissor_y - g_state.scissor_h;
        if (left > x0) x0 = (int)left;
        if (right - 1 < x1) x1 = (int)right - 1;
        if (top > y0) y0 = (int)top;
        if (top + (int32_t)g_state.scissor_h - 1 < y1)
            y1 = (int)(top + (int32_t)g_state.scissor_h - 1);
        if (x0 > x1 || y0 > y1)
            return;
    }
    {
        uint32_t cmask = g_state.color_mask & 0xfU;
        int write_color = (((clear_mask & GL_COLOR_BUFFER_BIT) != 0U) || ((clear_mask & 1U) != 0U)) && cmask != 0U;
        int write_depth = (((clear_mask & GL_DEPTH_BUFFER_BIT) != 0U) || ((clear_mask & 2U) != 0U));
        if (!write_color && !write_depth)
            return;
        if (write_color) {
            color = target_color(color);
            mark_dirty(x0, y0, x1, y1);
        }
        uint32_t total_pix = (uint32_t)g_buffers.width * g_buffers.height;
        if (x0 == 0 && y0 == 0 && x1 == (int)g_buffers.width - 1 && y1 == (int)g_buffers.height - 1) {
            if (write_color) {
                if (cmask == 0xfU) {
                    for (uint32_t i = 0; i < total_pix; ++i) g_buffers.color[i] = color;
                } else {
                    for (uint32_t i = 0; i < total_pix; ++i) g_buffers.color[i] = mask_color(g_buffers.color[i], color);
                }
            }
            if (write_depth) {
                if (g_depth_bits == 16U) {
                    uint8_t d0 = (uint8_t)(scaled_depth >> 8);
                    uint8_t d1 = (uint8_t)scaled_depth;
                    if (d0 == d1) {
                        memset(g_buffers.depth, d0, total_pix * 2U);
                    } else {
                        uint8_t *dp = g_buffers.depth;
                        for (uint32_t i = 0; i < total_pix; ++i) {
                            *dp++ = d0; *dp++ = d1;
                        }
                    }
                } else {
                    if (scaled_depth == 0x00ffffffU) {
                        memset(g_buffers.depth, 0xff, total_pix * 3U);
                    } else if (scaled_depth == 0U) {
                        memset(g_buffers.depth, 0x00, total_pix * 3U);
                    } else {
                        uint8_t d0 = (uint8_t)(scaled_depth >> 16);
                        uint8_t d1 = (uint8_t)(scaled_depth >> 8);
                        uint8_t d2 = (uint8_t)scaled_depth;
                        uint8_t *dp = g_buffers.depth;
                        for (uint32_t i = 0; i < total_pix; ++i) {
                            *dp++ = d0; *dp++ = d1; *dp++ = d2;
                        }
                    }
                }
            }
            return;
        }

        if (g_depth_bits == 16U) {
            for (y = y0; y <= y1; ++y) {
                uint32_t *row = &g_buffers.color[(uint32_t)y * g_buffers.width];
                uint8_t *drow = write_depth ? g_buffers.depth + (size_t)y * g_buffers.width * 2U : NULL;
                for (x = x0; x <= x1; ++x) {
                    if (write_color)
                        row[x] = cmask == 0xfU ? color : mask_color(row[x], color);
                    if (write_depth) {
                        drow[(size_t)x * 2U] = (uint8_t)(scaled_depth >> 8);
                        drow[(size_t)x * 2U + 1U] = (uint8_t)scaled_depth;
                    }
                }
            }
        } else {
            for (y = y0; y <= y1; ++y) {
                uint32_t *row = &g_buffers.color[(uint32_t)y * g_buffers.width];
                uint8_t *drow = write_depth ? g_buffers.depth + (size_t)y * g_buffers.width * 3U : NULL;
                for (x = x0; x <= x1; ++x) {
                    if (write_color)
                        row[x] = cmask == 0xfU ? color : mask_color(row[x], color);
                    if (write_depth) {
                        drow[(size_t)x * 3U] = (uint8_t)(scaled_depth >> 16);
                        drow[(size_t)x * 3U + 1U] = (uint8_t)(scaled_depth >> 8);
                        drow[(size_t)x * 3U + 2U] = (uint8_t)scaled_depth;
                    }
                }
            }
        }
    }
}

void minigl_raster_set_state(const ZZ9KMiniGLPacketSetState *state)
{
    if (!state)
        return;
    /* The per-draw sync re-sends the same state between draws; every
     * value derived below is a deterministic function of *state, so an
     * incoming copy identical to the raster-side one changes nothing.
     * Comparing against the raster-side copy (not a cached input) keeps
     * the skip correct across contexts, raster-side resets and any
     * mutation of g_state elsewhere. */
    if (g_state_valid && words_equal(&g_state, state, sizeof(g_state)))
        return;
    memcpy(&g_state, state, sizeof(g_state));
    g_state_valid = 1U;
    minigl_rix_backend_set_state(&g_rix, &g_state);


    if (state->depth_bits == 16U || state->depth_bits == 24U)
        g_depth_bits = (uint8_t)state->depth_bits;
    else if (state->depth_bits == 32U)
        g_depth_bits = minigl_rix_backend_available(&g_rix) ? 16U : 24U;
    else {
        g_error |= RASTER_ERR_STATE;
        g_depth_bits = 24U;
    }
    g_polygon_offset_units = g_state.polygon_offset_units / (float)depth_max();
    g_polygon_depth_scale = ((float)g_state.depth_far - (float)g_state.depth_near) / 16777215.0f;
    if (g_buffers.depth && pixels() > g_buffers.depth_bytes / depth_bytes_per_pixel())
        g_error |= RASTER_ERR_MEMORY;
    /* State is sent before selecting the CPU representation: RasterIX accepts
     * 24/32 requests as Z16, while a forced CPU context remains unchanged. */
    if (!g_context_backend_logged) {
        g_context_backend_logged = 1;
        minigl_rix_backend_log_context_backend(&g_rix);
    }
}

void minigl_raster_load_matrix(uint16_t mode, const float *matrix)
{
    if (!mode_ok(mode) || !matrix) {
        g_error |= RASTER_ERR_MATRIX;
        return;
    }
    /* Same contract as set_state: an identical matrix changes neither the
     * copy, the identity flag, g_mvp (any mutation of matrices 0/1 calls
     * update_mvp, so g_mvp always holds their current product) nor the
     * lighting modelview (guarded by its own comparison). */
    if (g_matrix_valid[mode] && words_equal(g_matrix[mode], matrix, sizeof(g_matrix[mode])))
        return;
    memcpy(g_matrix[mode], matrix, sizeof(g_matrix[mode]));
    g_matrix_valid[mode] = 1U;
    g_matrix_is_identity[mode] = (uint8_t)matrix_is_identity(g_matrix[mode]);
    if (mode < 2U)
        update_mvp();
    if (mode == 0U)
        minigl_lighting_modelview(g_matrix[0]);
}

void minigl_raster_multiply_matrix(uint16_t mode, const float *matrix)
{
    if (!mode_ok(mode) || !matrix) {
        g_error |= RASTER_ERR_MATRIX;
        return;
    }
    matrix_mul(g_matrix[mode], g_matrix[mode], matrix);
    g_matrix_is_identity[mode] = (uint8_t)matrix_is_identity(g_matrix[mode]);
    if (mode < 2U)
        update_mvp();
    if (mode == 0U)
        minigl_lighting_modelview(g_matrix[0]);
}

int minigl_raster_push_matrix(uint16_t mode)
{
    if (!mode_ok(mode) || g_stack_depth[mode] >= MATRIX_STACK_DEPTH) {
        g_error |= RASTER_ERR_MATRIX;
        return 0;
    }
    memcpy(g_stack[mode][g_stack_depth[mode]++], g_matrix[mode], sizeof(g_matrix[mode]));
    return 1;
}

int minigl_raster_pop_matrix(uint16_t mode)
{
    if (!mode_ok(mode) || !g_stack_depth[mode]) {
        g_error |= RASTER_ERR_MATRIX;
        return 0;
    }
    memcpy(g_matrix[mode], g_stack[mode][--g_stack_depth[mode]], sizeof(g_matrix[mode]));
    g_matrix_is_identity[mode] = (uint8_t)matrix_is_identity(g_matrix[mode]);
    if (mode < 2U)
        update_mvp();
    if (mode == 0U)
        minigl_lighting_modelview(g_matrix[0]);
    return 1;
}

static uint16_t texture_gpu_format(const TextureLevel *image)
{
    return image->format | (uint16_t)(image->klass << MINIGL_RIX_TEXTURE_CLASS_SHIFT) |
           (image->framebuffer ? MINIGL_RIX_TEXTURE_FRAMEBUFFER : 0U);
}

/* The LOD controls of a texture as the backend takes them.  Zero when the
 * CPU renderer would not sample the texture by level at all (no base image, a
 * base level above the max level), or when the base image is not of the
 * class and format of level 0, which the RasterIX image keeps for every
 * level. */
static int texture_rix_lod(const Texture *t, MiniGLRixTextureLod *lod)
{
    unsigned first, last;
    int complete;

    memset(lod, 0, sizeof(*lod));
    lod->min_lod = t->min_lod;
    lod->max_lod = t->max_lod;
    lod->controlled = (uint8_t)texture_lod_controlled(t);
    lod->chain = t->complete;
    if (t->base_level >= ZZ9K_MINIGL_MAX_MIP_LEVELS || t->base_level > t->max_level)
        return 0;
    ext_mip_range(t, &first, &last, &complete);
    if (!t->levels[first].size)
        return 0;
    lod->base_level = (uint8_t)first;
    lod->last_level = (uint8_t)(complete ? last : first);
    lod->complete = (uint8_t)complete;
    return first == 0U ||
           (t->levels[first].klass == t->levels[0].klass &&
            t->levels[first].internal_rgb == t->levels[0].internal_rgb);
}

/* The Texture shadow keeps the sampler state a client set, with or without a
 * RasterIX image. A new or recreated image starts from defaults, so a
 * successful level-0 upload copies the shadow onto it.  `face` is
 * MINIGL_RASTER_FACE_2D for the 2D image of `id` or 0..5 for one face of a
 * cube, whose image is its own backend entry.  One function, so a rule the 2D
 * image gets (a base level of another class than level 0, anisotropy) holds
 * for a face too; only a 2D image of a cube is never drawn as one. */
static void texture_sync_gpu(uint32_t id, uint32_t face, const Texture *texture_info)
{
    MiniGLRixTextureLod lod;
    int unsupported = !texture_rix_lod(texture_info, &lod) || texture_info->max_aniso > 1.0f;

    if (face == MINIGL_RASTER_FACE_2D) {
        minigl_rix_backend_tex_params(&g_rix, id, texture_info->min_filter,
                                      texture_info->mag_filter, texture_info->wrap_s,
                                      texture_info->wrap_t);
        minigl_rix_backend_tex_gl13(&g_rix, id, unsupported || texture_info->cube,
                                    texture_info->levels[0].klass);
        minigl_rix_backend_tex_lod(&g_rix, id, &lod);
    } else {
        minigl_rix_backend_sync_face(&g_rix, id, (uint8_t)face, texture_info->min_filter,
                                     texture_info->mag_filter, texture_info->levels[0].klass,
                                     unsupported, &lod);
    }
}

/* Faces missing from the RasterIX pool are uploaded from the CPU store.
 * A face already resident keeps its pages; a sampler change syncs it. */
static void cube_ensure_gpu(uint32_t id)
{
    Texture *master = texture_face(id, 0U);
    unsigned face;

    if (master == NULL || !master->cube)
        return;
    for (face = 0U; face < 6U; ++face) {
        Texture *info = face == 0U ? master : texture_face(id, face);
        unsigned level;

        if (info == NULL || info->levels[0].size == 0U)
            continue;
        if (minigl_rix_backend_face_resident(&g_rix, id, (uint8_t)face)) {
            texture_sync_gpu(id, face, info);
            continue;
        }
        for (level = 0U; level < ZZ9K_MINIGL_MAX_MIP_LEVELS && info->levels[level].size != 0U; ++level) {
            TextureLevel *image = &info->levels[level];

            if (!minigl_rix_backend_upload_face(&g_rix, id, (uint8_t)face, (uint16_t)level,
                    (const uint32_t *)(g_buffers.texture_pool + image->offset),
                    image->width, image->height, texture_gpu_format(image))) {
                level = 0U;
                break;
            }
        }
        if (level != 0U)
            texture_sync_gpu(id, face, info);
    }
}

void minigl_raster_bind_texture(uint16_t unit, uint16_t target, uint32_t id)
{
    Texture *texture_info;
    unsigned level;
    int cube = target == (uint16_t)MW_GL_TEXTURE_CUBE_MAP;
    int volume = target == (uint16_t)MW_GL_TEXTURE_3D;

    if (unit >= MAX_TMU || (target != GL_TEXTURE_2D && !cube && !volume)) {
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    g_bound_texture[unit] = id;
    texture_info = texture_create(id);
    if (cube && texture_info != NULL)
        texture_info->cube = 1U;
    g_bound_texture_info[unit] = texture_info;
    /* Units above 1 and 3D textures stay on the CPU.  A cube map's faces are
     * ordinary 2D images; the draw path binds one face per triangle. */
    if (volume)
        return;
    if (cube) {
        cube_ensure_gpu(id);
        if (unit < LEGACY_TMU)
            minigl_rix_backend_bind_texture(&g_rix, unit, id);
        return;
    }
    if (unit >= LEGACY_TMU)
        return;
    if (texture_info != NULL && texture_info->levels[0].size != 0U &&
        !minigl_rix_backend_texture_resident(&g_rix, id)) {
        for (level = 0U; level < ZZ9K_MINIGL_MAX_MIP_LEVELS; ++level) {
            TextureLevel *image = &texture_info->levels[level];

            if (!image->size)
                break;
            if (!minigl_rix_backend_upload_texture(&g_rix, id, (uint16_t)level,
                (const uint32_t *)(g_buffers.texture_pool + image->offset),
                image->width, image->height, texture_gpu_format(image))) {
                level = 0U;
                break;
            }
        }
        if (level != 0U)
            texture_sync_gpu(id, MINIGL_RASTER_FACE_2D, texture_info);
    }
    minigl_rix_backend_bind_texture(&g_rix, unit, id);
}

void minigl_raster_upload_texture(uint32_t id, uint16_t level, uint16_t width, uint16_t height,
                                  uint16_t format, uint16_t slot, uint32_t size_bytes)
{
    Texture *texture_info;
    TextureLevel *image;
    const uint8_t *source;
    uint64_t texels;
    uint64_t raw_size;
    uint64_t output_size;
    uint64_t staging_offset;
    uint32_t pool_offset;
    uint32_t index;
    uint16_t storage_format = format & ZZ9K_MGL_TEX_STORAGE_MASK;

    if (!ready() || !width || !height || level >= ZZ9K_MINIGL_MAX_MIP_LEVELS) {
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    texels = (uint64_t)width * height;
    switch (storage_format) {
    case ZZ9K_MGL_TEXFMT_RGBA8888: raw_size = texels * 4U; break;
    case ZZ9K_MGL_TEXFMT_RGB565:
    case ZZ9K_MGL_TEXFMT_ARGB1555:
    case ZZ9K_MGL_TEXFMT_LUM_A8: raw_size = texels * 2U; break;
    case ZZ9K_MGL_TEXFMT_RGB888: raw_size = texels * 3U; break;
    case ZZ9K_MGL_TEXFMT_LUM8: raw_size = texels; break;
    case ZZ9K_MGL_TEXFMT_P8: raw_size = 1024U + texels; break;
    default:
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    output_size = texels * sizeof(uint32_t);
    staging_offset = (uint64_t)slot * MINIGL_RASTER_STAGING_SLOT_BYTES;
    if (raw_size != size_bytes || raw_size > UINT32_MAX || output_size > UINT32_MAX ||
        staging_offset > g_buffers.texture_staging_bytes ||
        raw_size > (uint64_t)g_buffers.texture_staging_bytes - staging_offset ||
        !texture_pool_ensure((uint32_t)output_size, g_texture_used)) {
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    texture_info = texture_create(id);
    image = texture_info ? &texture_info->levels[level] : NULL;
    if (!image || !texture_alloc(image, (uint32_t)output_size, &pool_offset)) {
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    source = g_buffers.texture_staging + (uint32_t)staging_offset;
    for (index = 0U; index < (uint32_t)texels; ++index)
        ((uint32_t *)(g_buffers.texture_pool + pool_offset))[index] = unpack_texel(storage_format, source, index);
    image->width = width;
    image->height = height;
    image->format = format & ZZ9K_MGL_TEX_INTERNAL_RGB;
    image->internal_rgb = (format & ZZ9K_MGL_TEX_INTERNAL_RGB) != 0U;
    image->klass = image->internal_rgb ? ZZ9K_MGL_TEXCLASS_RGB : ZZ9K_MGL_TEXCLASS_RGBA;
    image->framebuffer = 0U;
    texture_complete(texture_info);
    if (image->internal_rgb)
        for (index = 0U; index < (uint32_t)texels; ++index)
            ((uint32_t *)(g_buffers.texture_pool + pool_offset))[index] |= 0xffU;
    { unsigned unit; for (unit = 0U; unit < MAX_TMU; ++unit) if (g_bound_texture[unit] == id) g_bound_texture_info[unit] = texture_info; }
    if (!minigl_rix_backend_upload_texture(&g_rix, id, level,
                                           (const uint32_t *)(g_buffers.texture_pool + pool_offset),
                                           width, height, format)) {
        /* CPU residency remains valid; this draw will take the ordered fallback. */
        minigl_rix_backend_bind_texture(&g_rix, 0U, 0U);
        minigl_rix_backend_bind_texture(&g_rix, 1U, 0U);
    } else {
        texture_sync_gpu(id, MINIGL_RASTER_FACE_2D, texture_info);
    }
}

void minigl_raster_tex_subimage(uint32_t id, uint16_t level, uint16_t xoffset, uint16_t yoffset,
                                uint16_t width, uint16_t height, uint16_t format,
                                uint16_t slot, uint32_t size_bytes)
{
    Texture *texture_info = texture(id);
    TextureLevel *image = texture_info && level < ZZ9K_MINIGL_MAX_MIP_LEVELS ? &texture_info->levels[level] : NULL;
    const uint8_t *source;
    uint64_t texels;
    uint64_t raw_size;
    uint64_t staging_offset;
    uint32_t x;
    uint32_t y;
    uint16_t storage_format = format & ZZ9K_MGL_TEX_STORAGE_MASK;

    if (!ready() || !image || !image->size || !width || !height ||
        xoffset > image->width || width > image->width - xoffset ||
        yoffset > image->height || height > image->height - yoffset) {
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    texels = (uint64_t)width * height;
    switch (storage_format) {
    case ZZ9K_MGL_TEXFMT_RGBA8888: raw_size = texels * 4U; break;
    case ZZ9K_MGL_TEXFMT_RGB565:
    case ZZ9K_MGL_TEXFMT_ARGB1555:
    case ZZ9K_MGL_TEXFMT_LUM_A8: raw_size = texels * 2U; break;
    case ZZ9K_MGL_TEXFMT_RGB888: raw_size = texels * 3U; break;
    case ZZ9K_MGL_TEXFMT_LUM8: raw_size = texels; break;
    case ZZ9K_MGL_TEXFMT_P8: raw_size = 1024U + texels; break;
    default:
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    staging_offset = (uint64_t)slot * MINIGL_RASTER_STAGING_SLOT_BYTES;
    if (raw_size != size_bytes || raw_size > UINT32_MAX ||
        staging_offset > g_buffers.texture_staging_bytes ||
        raw_size > (uint64_t)g_buffers.texture_staging_bytes - staging_offset) {
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    source = g_buffers.texture_staging + (uint32_t)staging_offset;
    for (y = 0U; y < height; ++y) {
        for (x = 0U; x < width; ++x) {
            uint32_t source_index = y * width + x;
            uint32_t destination_index = ((uint32_t)yoffset + y) * image->width + xoffset + x;
            ((uint32_t *)(g_buffers.texture_pool + image->offset))[destination_index] =
                unpack_texel(storage_format, source, source_index) | (image->internal_rgb ? 0xffU : 0U);
        }
    }
    if (!minigl_rix_backend_upload_texture(&g_rix, id, level,
                                           (const uint32_t *)(g_buffers.texture_pool +
                                           image->offset), image->width, image->height,
                                           image->format)) {
        minigl_rix_backend_delete_texture(&g_rix, id);
    }
}

void minigl_raster_tex_params(uint32_t id, uint16_t min_filter, uint16_t mag_filter,
                              uint16_t wrap_s, uint16_t wrap_t)
{
    Texture *texture_info = texture_create(id);
    if (!texture_info ||
        (min_filter != GL_NEAREST && min_filter != GL_LINEAR && !mip_filter(min_filter)) ||
        (mag_filter != GL_NEAREST && mag_filter != GL_LINEAR) ||
        (wrap_s != GL_REPEAT && wrap_s != GL_CLAMP && wrap_s != GL_CLAMP_TO_EDGE) ||
        (wrap_t != GL_REPEAT && wrap_t != GL_CLAMP && wrap_t != GL_CLAMP_TO_EDGE)) {
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    texture_info->min_filter = min_filter;
    texture_info->mag_filter = mag_filter;
    texture_info->wrap_s = wrap_s;
    texture_info->wrap_t = wrap_t;
    minigl_rix_backend_tex_params(&g_rix, id, min_filter, mag_filter, wrap_s, wrap_t);
}

static int sampler_wrap_ok(uint16_t wrap)
{
    return wrap == GL_REPEAT || wrap == GL_CLAMP || wrap == GL_CLAMP_TO_EDGE ||
           wrap == GL_MIRRORED_REPEAT || wrap == GL_CLAMP_TO_BORDER;
}

void minigl_raster_tex_sampler(uint32_t id, const MiniGLRasterSampler *sampler)
{
    Texture *first = texture_create(id);
    unsigned face;

    if (!first || !sampler ||
        (sampler->min_filter != GL_NEAREST && sampler->min_filter != GL_LINEAR &&
         !mip_filter(sampler->min_filter)) ||
        (sampler->mag_filter != GL_NEAREST && sampler->mag_filter != GL_LINEAR) ||
        !sampler_wrap_ok(sampler->wrap_s) || !sampler_wrap_ok(sampler->wrap_t) ||
        !sampler_wrap_ok(sampler->wrap_r) || !(sampler->max_anisotropy >= 1.0f)) {
        g_error |= RASTER_ERR_TEXTURE;
        return;
    }
    for (face = 0U; face < 6U; ++face) {
        Texture *texture_info = face ? texture_face(id, face) : first;

        if (!texture_info)
            continue;
        texture_info->min_filter = sampler->min_filter;
        texture_info->mag_filter = sampler->mag_filter;
        texture_info->wrap_s = sampler->wrap_s;
        texture_info->wrap_t = sampler->wrap_t;
        texture_info->wrap_r = sampler->wrap_r;
        texture_info->border_color = sampler->border_color;
        texture_info->border_nonzero = sampler->border_nonzero;
        texture_info->base_level = sampler->base_level;
        texture_info->max_level = sampler->max_level;
        texture_info->min_lod = sampler->min_lod;
        texture_info->max_lod = sampler->max_lod;
        texture_info->max_aniso = sampler->max_anisotropy;
    }
    texture_sync_gpu(id, MINIGL_RASTER_FACE_2D, first);
    if (first->cube)
        cube_ensure_gpu(id);
}

void minigl_raster_delete_texture(uint32_t id)
{
    unsigned index;
    unsigned face;
    int any = 0;

    if (!id) return;
    for (face = 0U; face < 6U; ++face) {
        Texture *texture_info = texture_face(id, face);

        if (!texture_info)
            continue;
        any = 1;
        for (index = 0U; index < ZZ9K_MINIGL_MAX_MIP_LEVELS; ++index) {
            TextureLevel *image = &texture_info->levels[index];
            if (image->size) { texture_unlink(image); g_texture_used -= image->size; }
        }
        texture_index(id, face, 0U);
        memset(texture_info, 0, sizeof(*texture_info));
    }
    if (any) {
        minigl_rix_backend_delete_texture(&g_rix, id);
        minigl_rix_backend_delete_faces(&g_rix, id);
    }
    for (index = 0U; index < MAX_TMU; ++index)
        if (g_bound_texture[index] == id) {
            g_bound_texture[index] = 0U;
            g_bound_texture_info[index] = &g_default_texture;
        }
}

void minigl_raster_drop_mip_levels(uint32_t id, uint16_t keep)
{
    minigl_raster_drop_mip_levels_face(id, MINIGL_RASTER_FACE_2D, keep);
}

void minigl_raster_drop_mip_levels_face(uint32_t id, uint32_t face, uint16_t keep)
{
    int cube = face != MINIGL_RASTER_FACE_2D;
    Texture *texture_info = texture_face(id, cube ? face : 0U);
    unsigned index;
    int dropped = 0;

    if (!texture_info)
        return;
    for (index = (unsigned)keep + 1U; index < ZZ9K_MINIGL_MAX_MIP_LEVELS; ++index) {
        TextureLevel *image = &texture_info->levels[index];

        if (!image->size)
            continue;
        texture_unlink(image);
        g_texture_used -= image->size;
        memset(image, 0, sizeof(*image));
        dropped = 1;
    }
    if (!dropped)
        return;
    texture_complete(texture_info);
    /* The RasterIX copy still holds the dropped levels. Forget it; the next
     * bind uploads the remaining levels from this store. */
    if (cube)
        minigl_rix_backend_delete_face(&g_rix, id, (uint8_t)face);
    else
        minigl_rix_backend_delete_texture(&g_rix, id);
}

#ifdef MINIGL_HOST_TEST
int minigl_raster_test_level_size(uint32_t id, uint16_t level,
                                  uint16_t *width, uint16_t *height)
{
    Texture *texture_info = id ? texture(id) : NULL;
    const TextureLevel *image;

    if (!texture_info || level >= ZZ9K_MINIGL_MAX_MIP_LEVELS)
        return 0;
    image = &texture_info->levels[level];
    if (!image->size)
        return 0;
    *width = image->width;
    *height = image->height;
    return 1;
}

int minigl_raster_test_level_pixel(uint32_t id, uint16_t level,
                                   uint16_t x, uint16_t y, uint32_t *pixel)
{
    Texture *texture_info = id ? texture(id) : NULL;
    const TextureLevel *image;

    if (!texture_info || !pixel || level >= ZZ9K_MINIGL_MAX_MIP_LEVELS)
        return 0;
    image = &texture_info->levels[level];
    if (!image->size || x >= image->width || y >= image->height)
        return 0;
    *pixel = ((const uint32_t *)(const void *)(g_buffers.texture_pool + image->offset))
                 [(size_t)y * image->width + x];
    return 1;
}
void minigl_raster_test_retire_fences(void)
{
    minigl_rix_backend_test_retire_fences(&g_rix);
}
uint8_t minigl_raster_test_command_buffer_count(void)
{
    return minigl_rix_backend_test_command_buffer_count(&g_rix);
}
/* The RasterIX image alone, as after an eviction; the CPU texture stays. */
void minigl_raster_test_drop_gpu_texture(uint32_t id)
{
    minigl_rix_backend_delete_texture(&g_rix, id);
}
#endif

static int draw_arrays_valid(uint16_t attr_code, uint16_t stride, uint32_t first,
                             uint32_t count, uint32_t base)
{
    uint64_t first_end = (uint64_t)first + count;
    uint64_t last_byte = (uint64_t)base + first_end * stride;

    return ready() && !(attr_code & ~MINIGL_RASTER_ATTR_POSITION_INT32) &&
           stride == MINIGL_RASTER_VERTEX_STRIDE &&
           last_byte <= g_buffers.vertices_bytes;
}
/* Points are queued as pixel squares (point_screen), width-1 lines as two
 * triangles each (line_screen); wider lines go to the CPU from there. */
static int rix_mode_supported(uint16_t mode)
{
    return mode == GL_POINTS || mode == GL_LINES || mode == GL_LINE_LOOP ||
           mode == GL_LINE_STRIP ||
           mode == GL_TRIANGLES || mode == GL_TRIANGLE_STRIP ||
           mode == GL_TRIANGLE_FAN || mode == GL_QUADS ||
           mode == GL_QUAD_STRIP || mode == GL_POLYGON;
}
static uint32_t rix_draw_triangles(uint16_t mode, uint32_t count)
{
    switch (mode) {
    case GL_LINES: return count & ~1U;
    case GL_LINE_STRIP: return count >= 2U ? 2U * (count - 1U) : 0U;
    case GL_LINE_LOOP: return count >= 2U ? 2U * count : 0U;
    case GL_TRIANGLES: return count / 3U;
    case GL_TRIANGLE_STRIP:
    case GL_TRIANGLE_FAN:
    case GL_POLYGON: return count >= 3U ? count - 2U : 0U;
    case GL_QUADS: return count / 2U;
    case GL_QUAD_STRIP: return count >= 4U ? count - 2U : 0U;
    default: return 0U;
    }
}

/* The backend sees only its own pool: a texture it does not hold is
 * "residency exhausted", and a cube map with a missing face is a GL 1.3
 * reason.  The CPU store knows whether the application ever defined level 0
 * of the image TMU0 samples (unit 1's when it draws alone).  An image with no
 * level 0 (never defined, or only deeper levels) has nothing to upload, so
 * nothing ran out; the draw is named for that. */
static uint32_t rix_texture_reason(uint32_t reason)
{
    int cube = (g_state.gl13_flags & ZZ9K_MGL_GL13_CUBE) != 0U;
    unsigned unit = g_rix.unit1_alone ? 1U : 0U;
    unsigned face;

    if ((reason != ZZ9K_MGL_FALLBACK_RESIDENCY_EXHAUSTED &&
         !(cube && reason == ZZ9K_MGL_FALLBACK_GL13_TEXTURE)) ||
        (g_state.enabled_flags &
         (unit ? ZZ9K_MGL_STATE_TEXTURE_2D_1 : ZZ9K_MGL_STATE_TEXTURE_2D_0)) == 0U)
        return reason;
    for (face = 0U; face < (cube ? 6U : 1U); ++face) {
        const Texture *image = cube ? texture_face(g_bound_texture[unit], face) :
                                      g_bound_texture_info[unit];

        if (image == NULL ? cube : image->levels[0].size == 0U)
            return ZZ9K_MGL_FALLBACK_TEXTURE_NO_LEVEL0;
    }
    return reason;
}

static uint32_t rix_fallback_reason(uint32_t reason)
{
    if ((g_state.reserved & ZZ9K_MGL_STATE_FLAG_FORCE_CPU) != 0U)
        return ZZ9K_MGL_FALLBACK_FORCED_CPU;
    if (border_color_blocks_rix())
        return ZZ9K_MGL_FALLBACK_BORDER_COLOR;
    if (reason == ZZ9K_MGL_FALLBACK_NONE && g_rix_cpu_frame &&
        g_rix_cpu_reason != ZZ9K_MGL_FALLBACK_NONE)
        return g_rix_cpu_reason;
    if (reason == ZZ9K_MGL_FALLBACK_NONE)
        return g_rix.reject_stage == MINIGL_RIX_REJECT_FOG ? ZZ9K_MGL_FALLBACK_FOG :
                                                             ZZ9K_MGL_FALLBACK_DRAW_REJECTED;
    return rix_texture_reason(reason);
}
static int rix_begin_draw(void)
{
    if (g_buffers.cpu_only || border_color_blocks_rix())
        return 0;
    if (!minigl_rix_backend_begin_draw(&g_rix, g_buffers.width, g_buffers.height,
                                       (uintptr_t)g_buffers.color,
                                       (uintptr_t)g_buffers.depth))
        return 0;
    if (rix_prepare_target())
        return 1;
    g_rix.reject_stage = MINIGL_RIX_REJECT_PREPARE_TARGET;
    minigl_rix_backend_abort_draw(&g_rix);
    return 0;
}


/* One UART line per refusal stage per context (minigl_rix_backend_log_reject):
 * "draw rejected" alone does not say which check failed. */

static void rix_note_reject(uint16_t mode)
{
    uint32_t bit = 1U << g_rix.reject_stage;

    if (!(g_rix_logged_rejects & bit)) {
        g_rix_logged_rejects |= bit;
        minigl_rix_backend_log_reject(&g_rix, mode);
    }
}

/* With an object w other than 1 the near plane is at the eye distance n * w
 * (the clip test is z_clip + w_clip >= 0 and both carry w), so the fog plane
 * value is no longer bounded by 0.25: geometry the CPU fogs as near can read
 * the unit's no-fog cutoff or leave its range.  As on the wire path
 * (wire_fog_w_not_one), a fogged draw with any vertex whose w is not 1 stays on
 * the CPU. */
static int arrays_fog_w_not_one(uint32_t base, const uint8_t *indices, uint32_t first,
                                uint32_t count)
{
    uint32_t index;

    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_FOG) == 0U)
        return 0;
    for (index = 0U; index < count; ++index) {
        const uint8_t *source;

        if (vertex_address(base, index_at(indices, first, index), MINIGL_RASTER_VERTEX_STRIDE,
                           &source) &&
            bef(source + 44U) != 1.0f)
            return 1;
    }
    return 0;
}

static int rix_draw(uint16_t mode, uint16_t stride, uint32_t base,
                    const uint8_t *indices, uint32_t first, uint32_t count)
{
    if (g_rix_cpu_frame)
        return 0;
    if (!rix_mode_supported(mode)) {
        g_rix.reject_stage = MINIGL_RIX_REJECT_MODE;
        rix_note_reject(mode);
        return 0;
    }
    if (!rix_begin_draw()) {
        rix_note_reject(mode);
        return 0;
    }
    g_rix_collecting = 1;
    assemble(mode, stride, base, indices, first, count);
    if (g_rix_collecting > 0 &&
        minigl_rix_backend_end_draw(&g_rix, (uintptr_t)g_buffers.color,
                                    (uintptr_t)g_buffers.depth)) {
        g_rix_collecting = 0;
        mark_dirty(0, 0, (int)g_buffers.width - 1, (int)g_buffers.height - 1);
        return 1;
    }
    rix_note_reject(mode);
    minigl_rix_backend_abort_draw(&g_rix);
    g_rix_collecting = 0;
    return 0;
}


void minigl_raster_draw_arrays(uint16_t mode, uint16_t attr_code, uint16_t vertex_stride,
                               uint32_t first, uint32_t count, uint32_t vertex_base_offset)
{
    if (!draw_arrays_valid(attr_code, vertex_stride, first, count, vertex_base_offset)) {
        g_error |= RASTER_ERR_VERTEX;
        return;
    }
    g_draw_attr_code = attr_code;
    if (!g_context_backend_logged) {
        g_context_backend_logged = 1;
        minigl_rix_backend_log_context_backend(&g_rix);
    }
    int fog_w = arrays_fog_w_not_one(vertex_base_offset, NULL, first, count);

    if (!fog_w && rix_draw(mode, vertex_stride, vertex_base_offset, NULL, first, count)) {
        minigl_profile_count(MGLP_N_DRAW_HW, 1U);
        ++g_frame_draws_hardware;
    } else if (rix_cpu_draw_permitted()) {
        uint32_t reason = rix_fallback_reason(fog_w ? ZZ9K_MGL_FALLBACK_FOG :
                              minigl_rix_backend_eval_fallback(&g_rix));
        ++g_frame_draws_software;
        minigl_profile_count(MGLP_N_DRAW_SW, 1U);
        minigl_profile_fallback(reason, rix_draw_triangles(mode, count));
        if (g_frame_fallback_reason == ZZ9K_MGL_FALLBACK_NONE)
            g_frame_fallback_reason = reason;
        if (!(g_logged_fallback_mask & (1U << reason))) {
            g_logged_fallback_mask |= 1U << reason;
            minigl_rix_backend_log_fallback(reason);
        }
        g_rix_cpu_reason = reason;
        rix_cpu_round_trip_note();
        if (!rix_cpu_visible()) return;
        assemble(mode, vertex_stride, vertex_base_offset, NULL, first, count);
    }
}

void minigl_raster_draw_elements(uint16_t mode, uint16_t attr_code, uint16_t vertex_stride,
                                 uint32_t count, uint32_t vertex_base_offset,
                                 uint32_t index_base_offset)
{
    const uint8_t *indices;
    uint32_t index;

    if (!ready() || (attr_code & ~MINIGL_RASTER_ATTR_POSITION_INT32) ||
        vertex_stride != MINIGL_RASTER_VERTEX_STRIDE ||
        index_base_offset > g_buffers.vertices_bytes ||
        count > (g_buffers.vertices_bytes - index_base_offset) / 2U) {
        g_error |= RASTER_ERR_VERTEX;
        return;
    }
    indices = g_buffers.vertices + index_base_offset;
    for (index = 0U; index < count; ++index) {
        const uint8_t *unused;
        if (!vertex_address(vertex_base_offset, be16(indices + (size_t)index * 2U), vertex_stride, &unused)) {
            g_error |= RASTER_ERR_VERTEX;
            return;
        }
    }
    g_draw_attr_code = attr_code;
    if (!g_context_backend_logged) {
        g_context_backend_logged = 1;
        minigl_rix_backend_log_context_backend(&g_rix);
    }
    int fog_w = arrays_fog_w_not_one(vertex_base_offset, indices, 0U, count);

    if (!fog_w && rix_draw(mode, vertex_stride, vertex_base_offset, indices, 0U, count)) {
        minigl_profile_count(MGLP_N_DRAW_HW, 1U);
        ++g_frame_draws_hardware;
    } else if (rix_cpu_draw_permitted()) {
        uint32_t reason = rix_fallback_reason(fog_w ? ZZ9K_MGL_FALLBACK_FOG :
                              minigl_rix_backend_eval_fallback(&g_rix));
        ++g_frame_draws_software;
        minigl_profile_count(MGLP_N_DRAW_SW, 1U);
        minigl_profile_fallback(reason, rix_draw_triangles(mode, count));
        if (g_frame_fallback_reason == ZZ9K_MGL_FALLBACK_NONE)
            g_frame_fallback_reason = reason;
        if (!(g_logged_fallback_mask & (1U << reason))) {
            g_logged_fallback_mask |= 1U << reason;
            minigl_rix_backend_log_fallback(reason);
        }
        g_rix_cpu_reason = reason;
        rix_cpu_round_trip_note();
        if (!rix_cpu_visible()) return;
        assemble(mode, vertex_stride, vertex_base_offset, indices, 0U, count);
    }
}

void minigl_raster_present(const ZZ9KMiniGLPacketPresent *present)
{
    g_last_frame_draws_hardware = g_frame_draws_hardware;
    g_last_frame_draws_software = g_frame_draws_software;
    g_last_frame_fallback_reason = g_frame_fallback_reason;
    g_frame_draws_hardware = 0U;
    g_frame_draws_software = 0U;
    g_frame_fallback_reason = ZZ9K_MGL_FALLBACK_NONE;
    g_rix_cpu_round_trips = 0U;
    g_rix_cpu_reason = ZZ9K_MGL_FALLBACK_NONE;
    g_rix_cpu_frame = 0;
    if (!present || !ready() ||
        (minigl_rix_backend_surface_is_rgb565(&g_rix) ?
         (!minigl_rix_backend_drain(&g_rix) ||
          !minigl_present_frame_rgb565(present, (const uint16_t *)g_buffers.color)) :
         !minigl_present_frame(present, g_buffers.color))) {
        g_error |= RASTER_ERR_MEMORY;
    }
}
uint32_t minigl_raster_draws_hardware(void)
{
    return (g_frame_draws_hardware || g_frame_draws_software) ?
        g_frame_draws_hardware : g_last_frame_draws_hardware;
}

uint32_t minigl_raster_draws_software(void)
{
    return (g_frame_draws_hardware || g_frame_draws_software) ?
        g_frame_draws_software : g_last_frame_draws_software;
}

uint32_t minigl_raster_first_fallback_reason(void)
{
    if (g_rix.force_cpu)
        return ZZ9K_MGL_FALLBACK_FORCED_CPU;
    return (g_frame_draws_hardware || g_frame_draws_software) ?
        g_frame_fallback_reason : g_last_frame_fallback_reason;
}

int minigl_raster_hardware_available(void)
{
    return minigl_rix_backend_available(&g_rix);
}

int minigl_raster_mem_counters(uint32_t *reads, uint32_t *writes)
{
    return minigl_rix_backend_mem_counters(&g_rix, reads, writes);
}

int minigl_raster_get_rix_diagnostics(MiniGLRasterRixDiagnostics *out)
{
    if (!out)
        return 0;
    if (!g_rix.available)
        return 0;
    if (g_rix.error) {
        *out = g_rix_diagnostics;
        out->active = 0U;
        out->last_fence = g_rix.driver.submitted_target;
        out->status = g_rix.driver.last_status;
        return 1;
    }
    memset(out, 0, sizeof(*out));
    out->active = (uint8_t)minigl_rix_backend_available(&g_rix);
    out->last_fence = g_rix.driver.submitted_target;
    out->status = g_rix.platform.csr_read ?
        g_rix.platform.csr_read(g_rix.platform.context, RIX_DRV_CSR_STATUS) :
        g_rix.driver.last_status;
    out->completed_fence = (!g_rix.pending[0] && !g_rix.pending[1]) ?
        g_rix.driver.submitted_target : 0U;
    g_rix_diagnostics = *out;
    return 1;
}

void minigl_raster_reset_frame_counters(void)
{
    g_frame_draws_hardware = 0U;
    g_frame_draws_software = 0U;
    g_frame_fallback_reason = ZZ9K_MGL_FALLBACK_NONE;
    g_last_frame_draws_hardware = 0U;
    g_last_frame_draws_software = 0U;
    g_last_frame_fallback_reason = ZZ9K_MGL_FALLBACK_NONE;
}

/* Shared by the exported uploads and by minigl_raster_upload_rgba8, which
 * passes the 2D face and folds the cube branches away.  A 3D level
 * (MINIGL_RASTER_FACE_3D) stays in the CPU store only. */
static inline __attribute__((always_inline)) int
raster_upload_level(uint32_t id, uint32_t face, uint16_t level, uint16_t width,
                    uint16_t height, uint16_t depth, const uint32_t *rgba_pixels,
                    int internal_rgb, uint8_t klass, uint16_t internal_format, uint8_t framebuffer)
{
    Texture *texture_info;
    TextureLevel *image;
    uint32_t pool_offset;
    uint64_t texels;
    uint64_t output_size;
    uint32_t index;
    int volume = face == MINIGL_RASTER_FACE_3D;
    int cube = face != MINIGL_RASTER_FACE_2D && !volume;

    if (!ready() || !width || !height || !depth || level >= ZZ9K_MINIGL_MAX_MIP_LEVELS ||
        (cube && face > 5U)) {
        g_error |= RASTER_ERR_TEXTURE;
        return 0;
    }
    texels = (uint64_t)width * height * depth;
    output_size = texels * sizeof(uint32_t);
    if (!texture_pool_ensure((uint32_t)output_size, g_texture_used)) {
        g_error |= RASTER_ERR_TEXTURE;
        return 0;
    }
    if (cube && face != 0U) {
        Texture *master = texture_create_face(id, 0U);

        if (!master) {
            g_error |= RASTER_ERR_TEXTURE;
            return 0;
        }
        master->cube = 1U;
    }
    texture_info = texture_create_face(id, cube ? face : 0U);
    if (cube && texture_info)
        texture_info->cube = 1U;
    if (volume && texture_info)
        texture_info->volume = 1U;
    image = texture_info ? &texture_info->levels[level] : NULL;
    if (!image || !texture_alloc(image, (uint32_t)output_size, &pool_offset)) {
        g_error |= RASTER_ERR_TEXTURE;
        return 0;
    }
    if (rgba_pixels != NULL) {
        memcpy(g_buffers.texture_pool + pool_offset, rgba_pixels, (size_t)output_size);
        if (internal_rgb) {
            uint32_t *dst = (uint32_t *)(g_buffers.texture_pool + pool_offset);
            for (index = 0U; index < (uint32_t)texels; ++index)
                dst[index] |= 0xffU;
        }
    } else {
        memset(g_buffers.texture_pool + pool_offset, 0, (size_t)output_size);
    }
    image->width = width;
    image->height = height;
    image->depth = depth;
    image->format = internal_rgb ? ZZ9K_MGL_TEX_INTERNAL_RGB : 0U;
    image->internal_rgb = (uint8_t)(internal_rgb ? 1U : 0U);
    image->klass = klass;
    image->internal_format = internal_format;
    image->framebuffer = framebuffer;
    texture_complete(texture_info);
    if (!cube || face == 0U) {
        unsigned unit;
        for (unit = 0U; unit < MAX_TMU; ++unit) {
            if (g_bound_texture[unit] == id)
                g_bound_texture_info[unit] = texture_info;
        }
    }
    if (volume)
        return 1;
    /* Any level definition can change what the LOD metadata describes (the
     * base image, whether the chain is complete, its last level), so every
     * successful upload refreshes it, not only level 0. */
    if (cube) {
        if (minigl_rix_backend_upload_face(&g_rix, id, (uint8_t)face, level,
                (const uint32_t *)(g_buffers.texture_pool + pool_offset),
                width, height, texture_gpu_format(image)))
            texture_sync_gpu(id, face, texture_info);
    } else if (minigl_rix_backend_upload_texture(&g_rix, id, level,
                                          (const uint32_t *)(g_buffers.texture_pool + pool_offset),
                                          width, height, texture_gpu_format(image)))
        texture_sync_gpu(id, MINIGL_RASTER_FACE_2D, texture_info);
    return 1;
}

int minigl_raster_upload_level(uint32_t id, uint32_t face, uint16_t level, uint16_t width,
                               uint16_t height, const uint32_t *rgba_pixels, int internal_rgb,
                               uint8_t klass, uint16_t internal_format, uint8_t framebuffer)
{
    return raster_upload_level(id, face, level, width, height, 1U, rgba_pixels, internal_rgb,
                               klass, internal_format, framebuffer);
}

int minigl_raster_upload_volume(uint32_t id, uint16_t level, uint16_t width, uint16_t height,
                                uint16_t depth, const uint32_t *rgba_pixels, int internal_rgb,
                                uint8_t klass, uint16_t internal_format)
{
    return raster_upload_level(id, MINIGL_RASTER_FACE_3D, level, width, height, depth,
                               rgba_pixels, internal_rgb, klass, internal_format, 0U);
}

int minigl_raster_upload_rgba8(uint32_t id, uint16_t level, uint16_t width, uint16_t height,
                               const uint32_t *rgba_pixels, int internal_rgb)
{
    return raster_upload_level(id, MINIGL_RASTER_FACE_2D, level, width, height, 1U,
                               rgba_pixels, internal_rgb,
                               internal_rgb ? ZZ9K_MGL_TEXCLASS_RGB : ZZ9K_MGL_TEXCLASS_RGBA,
                               internal_rgb ? 0x1907U : 0x1908U, 0U);
}

int minigl_raster_subimage_volume(uint32_t id, uint16_t level, const uint32_t origin[3],
                                  const uint32_t size[3], const uint32_t *level_pixels,
                                  int internal_rgb)
{
    Texture *texture_info = texture_face(id, 0U);
    TextureLevel *image = (texture_info && texture_info->volume &&
                           level < ZZ9K_MINIGL_MAX_MIP_LEVELS) ?
                          &texture_info->levels[level] : NULL;
    uint32_t *dest;
    uint32_t y, z, x;

    if (!ready() || !image || !image->size || !level_pixels ||
        origin[0] > image->width || size[0] > image->width - origin[0] ||
        origin[1] > image->height || size[1] > image->height - origin[1] ||
        origin[2] > image->depth || size[2] > image->depth - origin[2]) {
        g_error |= RASTER_ERR_TEXTURE;
        return 0;
    }
    dest = (uint32_t *)(g_buffers.texture_pool + image->offset);
    for (z = 0U; z < size[2]; ++z) {
        for (y = 0U; y < size[1]; ++y) {
            size_t at = ((size_t)(origin[2] + z) * image->height + origin[1] + y) *
                        image->width + origin[0];

            if (internal_rgb) {
                for (x = 0U; x < size[0]; ++x)
                    dest[at + x] = level_pixels[at + x] | 0xffU;
            } else {
                memcpy(dest + at, level_pixels + at, (size_t)size[0] * sizeof(uint32_t));
            }
        }
    }
    return 1;
}

int minigl_raster_subimage_level(uint32_t id, uint32_t face, uint16_t level, uint16_t xoffset,
                                 uint16_t yoffset, uint16_t width, uint16_t height,
                                 const uint32_t *rgba_pixels, int internal_rgb)
{
    int cube = face != MINIGL_RASTER_FACE_2D;
    Texture *texture_info = (cube && face > 5U) ? NULL : texture_face(id, cube ? face : 0U);
    TextureLevel *image = (texture_info && level < ZZ9K_MINIGL_MAX_MIP_LEVELS) ?
                          &texture_info->levels[level] : NULL;
    uint32_t *dest;
    uint32_t y;

    if (!ready() || !image || !image->size || !rgba_pixels) {
        g_error |= RASTER_ERR_TEXTURE;
        return 0;
    }
    if (xoffset > image->width || width > image->width - xoffset ||
        yoffset > image->height || height > image->height - yoffset) {
        g_error |= RASTER_ERR_TEXTURE;
        return 0;
    }
    dest = (uint32_t *)(g_buffers.texture_pool + image->offset);
    for (y = 0; y < height; ++y) {
        uint32_t *dst_row = dest + (size_t)(yoffset + y) * image->width + xoffset;
        const uint32_t *src_row = rgba_pixels +
            (size_t)(yoffset + y) * image->width + xoffset;
        if (internal_rgb) {
            uint32_t x;
            for (x = 0; x < width; ++x)
                dst_row[x] = src_row[x] | 0xffU;
        } else {
            memcpy(dst_row, src_row, (size_t)width * sizeof(uint32_t));
        }
    }
    if (cube) {
        if (minigl_rix_backend_subimage_face(&g_rix, id, (uint8_t)face, level, xoffset,
                                             yoffset, width, height, dest, image->width,
                                             image->height) ||
            minigl_rix_backend_upload_face(&g_rix, id, (uint8_t)face, level, dest,
                                           image->width, image->height,
                                           texture_gpu_format(image)))
            texture_sync_gpu(id, face, texture_info);
    } else if (!minigl_rix_backend_subimage_texture(&g_rix, id, level, xoffset, yoffset,
                                             width, height, rgba_pixels,
                                             image->width, image->height) &&
        minigl_rix_backend_upload_texture(&g_rix, id, level, dest,
                                          image->width, image->height,
                                          texture_gpu_format(image)) && level == 0U)
        texture_sync_gpu(id, MINIGL_RASTER_FACE_2D, texture_info);
    return 1;
}

int minigl_raster_subimage_rgba8(uint32_t id, uint16_t level, uint16_t xoffset, uint16_t yoffset,
                                 uint16_t width, uint16_t height, const uint32_t *rgba_pixels,
                                 int internal_rgb)
{
    return minigl_raster_subimage_level(id, MINIGL_RASTER_FACE_2D, level, xoffset, yoffset, width,
                                        height, rgba_pixels, internal_rgb);
}

static void sphere_map_coords(const float eye[4], const float normal_eye[3], float out_st[2])
{
    out_st[0] = 0.5f;
    out_st[1] = 0.5f;
    float normal_len = sqrtf(normal_eye[0]*normal_eye[0] + normal_eye[1]*normal_eye[1] + normal_eye[2]*normal_eye[2]);
    float eye_len = sqrtf(eye[0]*eye[0] + eye[1]*eye[1] + eye[2]*eye[2]);
    if (normal_len < 1e-7f || eye_len < 1e-7f) return;
    float n[3] = { normal_eye[0] / normal_len, normal_eye[1] / normal_len, normal_eye[2] / normal_len };
    float u[3] = { eye[0] / eye_len, eye[1] / eye_len, eye[2] / eye_len };
    float d = u[0]*n[0] + u[1]*n[1] + u[2]*n[2];
    float r[3] = { u[0] - 2.0f * d * n[0], u[1] - 2.0f * d * n[1], u[2] - 2.0f * d * n[2] };
    float divisor = 2.0f * sqrtf(r[0]*r[0] + r[1]*r[1] + (r[2] + 1.0f)*(r[2] + 1.0f));
    if (divisor < 1e-7f) return;
    out_st[0] += r[0] / divisor;
    out_st[1] += r[1] / divisor;
}

/* Per-draw conversion mode. Without fog, lighting, texgen or user clip
 * planes, the vertex does not need an eye position or normal and uses
 * the same colour for both faces. */
static struct {
    int plain;
    int texture_matrix0;
    int texture_matrix1;
} g_conv;

static void conv_prepare(void)
{
    g_need_eye = vert_needs_eye();
    g_need_normal = vert_needs_normal();
    g_conv.plain = !g_wire_blend && !g_user_clip_mask && !g_need_eye && !g_need_normal &&
                   !(g_mw_state != NULL &&
                     (g_mw_state->lighting_enabled ||
                      g_mw_state->texgen[0].s_enabled || g_mw_state->texgen[0].t_enabled ||
                      g_mw_state->texgen[1].s_enabled || g_mw_state->texgen[1].t_enabled));
    g_conv.texture_matrix0 = (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) != 0U &&
                             !g_matrix_is_identity[2];
    g_conv.texture_matrix1 = (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) != 0U &&
                             !g_matrix_is_identity[3];
}

/* A cube draw keeps the direction, through the texture matrix, in u0, v0 and
 * r0 for the face selection.  Out of line: the other draws never take it. */
static __attribute__((noinline, cold)) void
cube_texcoords(const float tc[4], int use_matrix, Vertex *out)
{
    float s = tc[0], t = tc[1], r = tc[2], q = tc[3];

    if (use_matrix) {
        const float *m = g_matrix[2];
        float ns = s * m[0] + t * m[4] + r * m[8] + q * m[12];
        float nt = s * m[1] + t * m[5] + r * m[9] + q * m[13];
        float nr = s * m[2] + t * m[6] + r * m[10] + q * m[14];

        s = ns;
        t = nt;
        r = nr;
    }
    out->u0 = s;
    out->v0 = t;
    out->r0 = r;
    out->q0 = 1.0f;
}

static inline void v9_vert_convert_plain(const float *v, Vertex *out)
{
    uint32_t color;

    transform_vertex(v, out);
    out->fog_coord = 0.0f;
    color = color_from_floats(&v[4]);
    out->front_color = color;
    out->back_color = color;
    out->color = color;
    out->flat_color = color;
    if (__builtin_expect(g_cube_rix, 0)) {
        cube_texcoords(&v[8], g_conv.texture_matrix0, out);
    } else {
        out->u0 = v[8];
        out->v0 = v[9];
        out->q0 = v[11];
        if (g_conv.texture_matrix0)
            texture_matrix(0U, &out->u0, &out->v0, v[10], &out->q0);
    }
    out->u1 = v[12];
    out->v1 = v[13];
    out->q1 = v[15];
    if (g_conv.texture_matrix1)
        texture_matrix(1U, &out->u1, &out->v1, v[14], &out->q1);
}

static int ext_gen_enabled(const mw_texgen_state *gen, unsigned component)
{
    return component == 0U ? gen->s_enabled : component == 1U ? gen->t_enabled :
           component == 2U ? gen->r_enabled : gen->q_enabled;
}

static uint32_t ext_gen_mode(const mw_texgen_state *gen, unsigned component)
{
    return component == 0U ? gen->s_mode : component == 1U ? gen->t_mode :
           component == 2U ? gen->r_mode : gen->q_mode;
}

static const float *ext_gen_plane(const mw_texgen_state *gen, unsigned component, int eye)
{
    switch (component) {
    case 0U: return eye ? gen->eye_plane_s : gen->obj_plane_s;
    case 1U: return eye ? gen->eye_plane_t : gen->obj_plane_t;
    case 2U: return eye ? gen->eye_plane_r : gen->obj_plane_r;
    default: return eye ? gen->eye_plane_q : gen->obj_plane_q;
    }
}

/* Vertex conversion of the extended path: every enabled unit gets its
 * (S, T, R, Q) from the vertex or the current coordinate, texgen (including
 * R, Q, normal map and reflection map) and its texture matrix, and lighting
 * may split off the specular term. */
/* Keep v in object space for object-linear texgen. Only the modelview
 * position and normal feeding the rest of the pipeline are replaced. */
static void v9_blend_transform(const float *v, float clip[4], float eye[4],
                               float normal[3], int need_normal)
{
    const mw_blend_state *blend = g_wire_blend;
    const uint8_t *weights = g_wire_weights +
                            ((size_t)(v - g_wire_base) / MW_OBJECT_WORDS) * g_wire_blend_stride;
    unsigned units = blend->units ? blend->units : 1U;

    memset(eye, 0, 4U * sizeof(float));
    memset(normal, 0, 3U * sizeof(float));
    for (unsigned u = 0U; u < units; ++u) {
        float w = mw_bef(weights + u * 4U);
        const float *m = NULL, *nm = NULL;

        if (w == 0.0f)
            continue;
        if (blend->use_palette || u != 0U) {
            const mw_blend_matrix *unit = blend->use_palette ?
                &blend->palette[weights[4U * MW_VERTEX_UNITS + u]] : &blend->modelview[u - 1U];

            if (unit->defined) {
                m = unit->eye;
                nm = unit->normal;
            }
        } else {
            m = g_matrix[0];
            nm = g_mw_state->normal_matrix;
        }
        for (unsigned k = 0U; k < 4U; ++k)
            eye[k] += w * (m ? v[0] * m[k] + v[1] * m[k + 4U] +
                              v[2] * m[k + 8U] + v[3] * m[k + 12U] : v[k]);
        if (need_normal)
            for (unsigned k = 0U; k < 3U; ++k)
                normal[k] += w * (nm ? v[16] * nm[k] + v[17] * nm[k + 3U] +
                                       v[18] * nm[k + 6U] : v[16U + k]);
    }
    transform_mvp(g_matrix[1], eye[0], eye[1], eye[2], eye[3], clip);
}

static void v9_vert_convert_ext(const float *v, Vertex *out)
{
    const mw_state *s = g_mw_state;
    const float *mv = g_matrix[0];
    float clip[4], eye[4], normal_eye[3] = { 0.0f, 0.0f, 0.0f };
    float unit_normal[3] = { 0.0f, 0.0f, 0.0f }, reflect[3] = { 0.0f, 0.0f, 0.0f };
    float sphere[2] = { 0.5f, 0.5f };
    uint32_t front_spec = 0U, back_spec = 0U;
    int need_direction = 0, need_sphere = 0;
    unsigned unit, component;

    if (g_wire_blend) {
        v9_blend_transform(v, clip, eye, normal_eye, 1);
    } else {
        const float *nm = s->normal_matrix;

        transform_mvp(g_mvp, v[0], v[1], v[2], v[3], clip);
        eye[0] = v[0] * mv[0] + v[1] * mv[4] + v[2] * mv[8] + v[3] * mv[12];
        eye[1] = v[0] * mv[1] + v[1] * mv[5] + v[2] * mv[9] + v[3] * mv[13];
        eye[2] = v[0] * mv[2] + v[1] * mv[6] + v[2] * mv[10] + v[3] * mv[14];
        eye[3] = v[0] * mv[3] + v[1] * mv[7] + v[2] * mv[11] + v[3] * mv[15];
        normal_eye[0] = nm[0] * v[16] + nm[3] * v[17] + nm[6] * v[18];
        normal_eye[1] = nm[1] * v[16] + nm[4] * v[17] + nm[7] * v[18];
        normal_eye[2] = nm[2] * v[16] + nm[5] * v[17] + nm[8] * v[18];
    }
    out->x = clip[0];
    out->y = clip[1];
    out->z = clip[2];
    out->w = clip[3];
    out->fog_coord = eye[3] != 0.0f ? fabsf(eye[2] / eye[3]) : 0.0f;
    if (g_user_clip_mask)
        memcpy(out->eye, eye, sizeof(out->eye));
    if (s->lighting_enabled) {
        minigl_lighting_shade_wire_v9_separate(eye, normal_eye, &v[4], &out->front_color,
                                               &out->back_color, &front_spec, &back_spec);
    } else {
        out->front_color = rgba((uint8_t)(clamp01(v[4]) * 255.0f + 0.5f),
                                (uint8_t)(clamp01(v[5]) * 255.0f + 0.5f),
                                (uint8_t)(clamp01(v[6]) * 255.0f + 0.5f),
                                (uint8_t)(clamp01(v[7]) * 255.0f + 0.5f));
        out->back_color = out->front_color;
    }
    out->color = out->front_color;
    out->flat_color = out->front_color;
    out->spec = out->front_spec = front_spec;
    out->back_spec = back_spec;
    out->flat_spec = front_spec;

    for (unit = 0U; unit < g_ext.units; ++unit) {
        const mw_texgen_state *gen = &s->texgen[unit];

        if (!g_ext.unit[unit].active || !g_ext.unit[unit].texgen)
            continue;
        for (component = 0U; component < 4U; ++component) {
            uint32_t mode = ext_gen_mode(gen, component);

            if (!ext_gen_enabled(gen, component))
                continue;
            if (mode == MW_GL_NORMAL_MAP || mode == MW_GL_REFLECTION_MAP)
                need_direction = 1;
            else if (mode == MW_GL_SPHERE_MAP)
                need_sphere = 1;
        }
    }
    if (need_direction) {
        float normal_length = sqrtf(normal_eye[0] * normal_eye[0] + normal_eye[1] * normal_eye[1] +
                                    normal_eye[2] * normal_eye[2]);
        float eye_length = sqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);

        if (normal_length > 1e-20f) {
            unit_normal[0] = normal_eye[0] / normal_length;
            unit_normal[1] = normal_eye[1] / normal_length;
            unit_normal[2] = normal_eye[2] / normal_length;
        }
        if (eye_length > 1e-20f) {
            float u[3] = { eye[0] / eye_length, eye[1] / eye_length, eye[2] / eye_length };
            float d = u[0] * unit_normal[0] + u[1] * unit_normal[1] + u[2] * unit_normal[2];

            reflect[0] = u[0] - 2.0f * d * unit_normal[0];
            reflect[1] = u[1] - 2.0f * d * unit_normal[1];
            reflect[2] = u[2] - 2.0f * d * unit_normal[2];
        }
    }
    if (need_sphere)
        sphere_map_coords(eye, normal_eye, sphere);

    for (unit = 0U; unit < g_ext.units; ++unit) {
        const mw_texgen_state *gen = &s->texgen[unit];
        float tc[4];

        if (!g_ext.unit[unit].active)
            continue;
        if (unit < 2U) {
            memcpy(tc, &v[8U + unit * 4U], sizeof(tc));
        } else if (g_wire_extra != NULL) {
            size_t index = (size_t)(v - g_wire_base) / MW_OBJECT_WORDS;

            memcpy(tc, g_wire_extra + index * MW_OBJECT_VERTEX_UNITS_WORDS + (unit - 2U) * 4U,
                   sizeof(tc));
        } else {
            memcpy(tc, s->texcoord_current[unit], sizeof(tc));
        }
        if (g_ext.unit[unit].texgen) {
            for (component = 0U; component < 4U; ++component) {
                uint32_t mode = ext_gen_mode(gen, component);
                const float *plane;

                if (!ext_gen_enabled(gen, component))
                    continue;
                if (mode == MW_GL_EYE_LINEAR) {
                    plane = ext_gen_plane(gen, component, 1);
                    tc[component] = plane[0] * eye[0] + plane[1] * eye[1] + plane[2] * eye[2] +
                                    plane[3] * eye[3];
                } else if (mode == MW_GL_OBJECT_LINEAR) {
                    plane = ext_gen_plane(gen, component, 0);
                    tc[component] = plane[0] * v[0] + plane[1] * v[1] + plane[2] * v[2] +
                                    plane[3] * v[3];
                } else if (mode == MW_GL_SPHERE_MAP && component < 2U) {
                    tc[component] = sphere[component];
                } else if (mode == MW_GL_NORMAL_MAP && component < 3U) {
                    /* NORMAL_MAP is the transformed normal, unit length only
                     * when GL_NORMALIZE is enabled; REFLECTION_MAP always
                     * uses the unit normal. */
                    tc[component] = s->normalize_enabled ? unit_normal[component] :
                                                           normal_eye[component];
                } else if (mode == MW_GL_REFLECTION_MAP && component < 3U) {
                    tc[component] = reflect[component];
                }
            }
        }
        if (!g_ext.unit[unit].tm_identity) {
            const float *m = s->texture_matrix[unit];
            float in[4] = { tc[0], tc[1], tc[2], tc[3] };

            tc[0] = in[0] * m[0] + in[1] * m[4] + in[2] * m[8] + in[3] * m[12];
            tc[1] = in[0] * m[1] + in[1] * m[5] + in[2] * m[9] + in[3] * m[13];
            tc[2] = in[0] * m[2] + in[1] * m[6] + in[2] * m[10] + in[3] * m[14];
            tc[3] = in[0] * m[3] + in[1] * m[7] + in[2] * m[11] + in[3] * m[15];
        }
        if (unit == 0U) {
            out->u0 = tc[0]; out->v0 = tc[1]; out->r0 = tc[2]; out->q0 = tc[3];
        } else if (unit == 1U) {
            out->u1 = tc[0]; out->v1 = tc[1]; out->r1 = tc[2]; out->q1 = tc[3];
        } else {
            memcpy(out->tcx[unit - 2U], tc, sizeof(tc));
        }
    }
}

static void v9_vert_convert(const float *v, Vertex *out)
{
    uint32_t c_conv = minigl_profile_cycles();
    float clip[4];
    if (g_ext.active) {
        v9_vert_convert_ext(v, out);
        minigl_profile_geom_add_cycles(MGLP_GEOM_CONV, c_conv);
        return;
    }

    if (g_conv.plain) {
        v9_vert_convert_plain(v, out);
        minigl_profile_geom_add_cycles(MGLP_GEOM_CONV, c_conv);
        return;
    }
    float eye[4] = {0};
    float normal_eye[3] = {0};
    if (g_wire_blend)
        v9_blend_transform(v, clip, eye, normal_eye, g_need_normal);
    else
        transform_mvp(g_mvp, v[0], v[1], v[2], v[3], clip);
    out->x = clip[0];
    out->y = clip[1];
    out->z = clip[2];
    out->w = clip[3];

    if (!g_wire_blend && (g_need_eye || g_user_clip_mask)) {
        const float *mv = g_matrix[0];
        eye[0] = v[0] * mv[0] + v[1] * mv[4] + v[2] * mv[8] + v[3] * mv[12];
        eye[1] = v[0] * mv[1] + v[1] * mv[5] + v[2] * mv[9] + v[3] * mv[13];
        eye[2] = v[0] * mv[2] + v[1] * mv[6] + v[2] * mv[10] + v[3] * mv[14];
        eye[3] = v[0] * mv[3] + v[1] * mv[7] + v[2] * mv[11] + v[3] * mv[15];
    }
    out->fog_coord = (g_need_eye && eye[3] != 0.0f) ? fabsf(eye[2] / eye[3]) : 0.0f;
    if (g_user_clip_mask)
        memcpy(out->eye, eye, sizeof(out->eye));

    if (!g_wire_blend && g_need_normal) {
        if (g_mw_state) {
            const float *nm = g_mw_state->normal_matrix;
            normal_eye[0] = nm[0] * v[16] + nm[3] * v[17] + nm[6] * v[18];
            normal_eye[1] = nm[1] * v[16] + nm[4] * v[17] + nm[7] * v[18];
            normal_eye[2] = nm[2] * v[16] + nm[5] * v[17] + nm[8] * v[18];
        } else {
            normal_eye[0] = v[16];
            normal_eye[1] = v[17];
            normal_eye[2] = v[18];
        }
    }

    if (g_mw_state && g_mw_state->lighting_enabled) {
        if (g_rix_secondary) {
            uint32_t front_spec, back_spec;

            minigl_lighting_shade_wire_v9_separate(eye, normal_eye, &v[4], &out->front_color,
                                                   &out->back_color, &front_spec, &back_spec);
            out->spec = out->front_spec = out->flat_spec = front_spec;
            out->back_spec = back_spec;
        } else {
            minigl_lighting_shade_wire_v9(eye, normal_eye, &v[4], &out->front_color,
                                          &out->back_color);
        }
    } else {
        uint8_t r = (uint8_t)(clamp01(v[4]) * 255.0f + 0.5f);
        uint8_t g = (uint8_t)(clamp01(v[5]) * 255.0f + 0.5f);
        uint8_t b = (uint8_t)(clamp01(v[6]) * 255.0f + 0.5f);
        uint8_t a = (uint8_t)(clamp01(v[7]) * 255.0f + 0.5f);
        out->front_color = rgba(r, g, b, a);
        out->back_color = out->front_color;
    }
    out->color = out->front_color;
    out->flat_color = out->front_color;

    float sphere[2];
    int sphere_computed = 0;

    /* Unit 0 */
    float tc0[4] = { v[8], v[9], v[10], v[11] };
    if (g_mw_state && (g_mw_state->texgen[0].s_enabled || g_mw_state->texgen[0].t_enabled)) {
        if (g_mw_state->texgen[0].s_enabled) {
            uint32_t mode = g_mw_state->texgen[0].s_mode;
            if (mode == 0x2400)
                tc0[0] = g_mw_state->texgen[0].eye_plane_s[0]*eye[0] + g_mw_state->texgen[0].eye_plane_s[1]*eye[1] +
                         g_mw_state->texgen[0].eye_plane_s[2]*eye[2] + g_mw_state->texgen[0].eye_plane_s[3]*eye[3];
            else if (mode == 0x2401)
                tc0[0] = g_mw_state->texgen[0].obj_plane_s[0]*v[0] + g_mw_state->texgen[0].obj_plane_s[1]*v[1] +
                         g_mw_state->texgen[0].obj_plane_s[2]*v[2] + g_mw_state->texgen[0].obj_plane_s[3]*v[3];
            else if (mode == 0x2402) {
                if (!sphere_computed) { sphere_map_coords(eye, normal_eye, sphere); sphere_computed = 1; }
                tc0[0] = sphere[0];
            }
        }
        if (g_mw_state->texgen[0].t_enabled) {
            uint32_t mode = g_mw_state->texgen[0].t_mode;
            if (mode == 0x2400)
                tc0[1] = g_mw_state->texgen[0].eye_plane_t[0]*eye[0] + g_mw_state->texgen[0].eye_plane_t[1]*eye[1] +
                         g_mw_state->texgen[0].eye_plane_t[2]*eye[2] + g_mw_state->texgen[0].eye_plane_t[3]*eye[3];
            else if (mode == 0x2401)
                tc0[1] = g_mw_state->texgen[0].obj_plane_t[0]*v[0] + g_mw_state->texgen[0].obj_plane_t[1]*v[1] +
                         g_mw_state->texgen[0].obj_plane_t[2]*v[2] + g_mw_state->texgen[0].obj_plane_t[3]*v[3];
            else if (mode == 0x2402) {
                if (!sphere_computed) { sphere_map_coords(eye, normal_eye, sphere); sphere_computed = 1; }
                tc0[1] = sphere[1];
            }
        }
    }
    if (__builtin_expect(g_cube_rix, 0)) {
        cube_texcoords(tc0, !g_matrix_is_identity[2], out);
    } else {
        out->u0 = tc0[0];
        out->v0 = tc0[1];
        out->q0 = tc0[3];
        if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0)
            texture_matrix(0U, &out->u0, &out->v0, tc0[2], &out->q0);
    }

    /* Unit 1 */
    float tc1[4] = { v[12], v[13], v[14], v[15] };
    if (g_mw_state && (g_mw_state->texgen[1].s_enabled || g_mw_state->texgen[1].t_enabled)) {
        if (g_mw_state->texgen[1].s_enabled) {
            uint32_t mode = g_mw_state->texgen[1].s_mode;
            if (mode == 0x2400)
                tc1[0] = g_mw_state->texgen[1].eye_plane_s[0]*eye[0] + g_mw_state->texgen[1].eye_plane_s[1]*eye[1] +
                         g_mw_state->texgen[1].eye_plane_s[2]*eye[2] + g_mw_state->texgen[1].eye_plane_s[3]*eye[3];
            else if (mode == 0x2401)
                tc1[0] = g_mw_state->texgen[1].obj_plane_s[0]*v[0] + g_mw_state->texgen[1].obj_plane_s[1]*v[1] +
                         g_mw_state->texgen[1].obj_plane_s[2]*v[2] + g_mw_state->texgen[1].obj_plane_s[3]*v[3];
            else if (mode == 0x2402) {
                if (!sphere_computed) { sphere_map_coords(eye, normal_eye, sphere); sphere_computed = 1; }
                tc1[0] = sphere[0];
            }
        }
        if (g_mw_state->texgen[1].t_enabled) {
            uint32_t mode = g_mw_state->texgen[1].t_mode;
            if (mode == 0x2400)
                tc1[1] = g_mw_state->texgen[1].eye_plane_t[0]*eye[0] + g_mw_state->texgen[1].eye_plane_t[1]*eye[1] +
                         g_mw_state->texgen[1].eye_plane_t[2]*eye[2] + g_mw_state->texgen[1].eye_plane_t[3]*eye[3];
            else if (mode == 0x2401)
                tc1[1] = g_mw_state->texgen[1].obj_plane_t[0]*v[0] + g_mw_state->texgen[1].obj_plane_t[1]*v[1] +
                         g_mw_state->texgen[1].obj_plane_t[2]*v[2] + g_mw_state->texgen[1].obj_plane_t[3]*v[3];
            else if (mode == 0x2402) {
                if (!sphere_computed) { sphere_map_coords(eye, normal_eye, sphere); sphere_computed = 1; }
                tc1[1] = sphere[1];
            }
        }
    }
    out->u1 = tc1[0];
    out->v1 = tc1[1];
    out->q1 = tc1[3];
    if (g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1)
        texture_matrix(1U, &out->u1, &out->v1, tc1[2], &out->q1);
    minigl_profile_geom_add_cycles(MGLP_GEOM_CONV, c_conv);
}

static inline void tri_vertex_convert(const float *source, TriVertex *t)
{
    v9_vert_convert(source, &t->v);
    t->projected = 0;
    if (g_tri.fast)
        t->outcode = vertex_outcode(&t->v);
}

static int v9_mask_edge(const uint32_t *mask, size_t i)
{
    /* The wire carries the edge-mask words big-endian (mw_draw.c's
     * mw_mask_edge reads them the same way). */
    if (!mask) return 1;
    return (mw_be32((const uint8_t *)mask + (i / 32) * 4) & (1U << (i % 32))) != 0;
}

#define V9_POLYGON_STYLE_MASK ((3U << MW_LOWERED_FRONT_SHIFT) | (3U << MW_LOWERED_BACK_SHIFT))

/* A lowered polygon must reach the clipper before its boundary becomes
 * points or lines. Streaming keeps large GL_POLYGON chunks bounded and
 * carries their edge masks across both original and newly clipped edges. */
static void v9_clipped_polygon(const float *vertices, const uint32_t *indices,
                               unsigned count, uint32_t provoking, uint32_t flags,
                               const uint32_t *edge_mask)
{
    Vertex first[6U + MW_USER_CLIP_PLANES], last[6U + MW_USER_CLIP_PLANES];
    uint32_t flat_color = 0;
    uint32_t flat_spec = 0;
    uint16_t mode = 0;
    float depth_bias = 0.0f;
    int front = 0;

    for (unsigned pass = 0; pass < 2; ++pass) {
        PolygonStream stream = {
            .first = first, .last = last, .planes = 63U | (g_user_clip_mask << 6U),
            .mode = mode, .front = front, .measure = pass == 0U,
            .flat_color = flat_color, .flat_spec = flat_spec, .depth_bias = depth_bias,
            .depth_bias_ready = pass != 0U
        };

        for (unsigned i = 0; i < count; ++i) {
            uint32_t index = indices ? indices[i] : i;
            Vertex vertex;

            v9_vert_convert(vertices + index * MW_OBJECT_WORDS, &vertex);
            if (stream.measure && index == provoking)
            {
                flat_color = vertex.color;
                if (g_ext.active)
                    flat_spec = vertex.front_spec;
            }
            polygon_stream_emit(&stream, stream.planes, &vertex, v9_mask_edge(edge_mask, index));
        }
        polygon_stream_finish(&stream);
        if (stream.measure) {
            unsigned style;

            if (!polygon_stream_visible(&stream, &front))
                return;
            style = (flags >> (front ? MW_LOWERED_FRONT_SHIFT : MW_LOWERED_BACK_SHIFT)) & 3U;
            mode = style == 1U ? GL_POINT : style == 2U ? GL_LINE : GL_FILL;
            if (g_state.enabled_flags & polygon_offset_flag(mode))
                depth_bias = stream.depth_bias_ready ? stream.depth_bias : g_polygon_offset_units;
        }
    }
}

static void v9_clipped_lowered(uint16_t mode, const float *vertices, uint32_t count,
                              uint32_t flags, const uint32_t *edge_mask)
{
    if (mode == GL_POLYGON) {
        v9_clipped_polygon(vertices, NULL, count, 0U, flags, edge_mask);
        return;
    }
    uint32_t group = mode == GL_QUADS || mode == GL_QUAD_STRIP ? 4U : 3U;
    uint32_t step = mode == GL_QUAD_STRIP ? 2U :
        mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN ? 1U : group;
    for (uint32_t i = 0; i + group <= count; i += step) {
        uint32_t indices[4] = { i, i + 1U, i + 2U, i + 3U };

        if (mode == GL_TRIANGLE_STRIP && (i & 1U)) {
            indices[0] = i + 1U;
            indices[1] = i;
        } else if (mode == GL_TRIANGLE_FAN) {
            indices[0] = 0;
        } else if (mode == GL_QUAD_STRIP) {
            indices[2] = i + 3U;
            indices[3] = i + 2U;
        }
        v9_clipped_polygon(vertices, indices, group, i + group - 1U, flags, edge_mask);
    }
}

static void assemble_wire_v9_prims(uint16_t mode, const float *object_vertices,
                                   uint32_t count, uint32_t flags,
                                   const uint32_t *edge_mask)
{
    uint32_t i;
    Vertex a, b;
    TriVertex slot[4];

    if ((g_user_clip_mask || g_wire_blend) && (flags & V9_POLYGON_STYLE_MASK) && mode >= GL_TRIANGLES) {
        v9_clipped_lowered(mode, object_vertices, count, flags, edge_mask);
        return;
    }

    if (flags != 0 && count >= 3 && mode >= GL_TRIANGLES) {
        float area = mw_clipped_area(g_mvp, (float)g_state.viewport_w, (float)g_state.viewport_h,
                                     object_vertices, object_vertices + MW_OBJECT_WORDS,
                                     object_vertices + 2 * MW_OBJECT_WORDS);
        int ccw = area >= 0.0f;
        int front = (g_state.front_face == 0x0900U /* GL_CW */) ? !ccw : ccw;
        unsigned style = (flags >> (front ? MW_LOWERED_FRONT_SHIFT : MW_LOWERED_BACK_SHIFT)) & 3U;

        if (style == 1U) {
            for (i = 0; i < count; ++i) {
                v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &a);
                primitive_point(&a);
            }
            return;
        }

        if (style == 2U) {
            /* Outline: emit the primitive's boundary edges as independent
             * lines, exactly as the reference lowers them (one GL_LINES
             * pair per kept edge, edge mask applied per leading vertex).
             * Vertices are converted per edge -- the lowered chunk ceiling
             * (3443) is far above any stack buffer, and a vertex joins at
             * most three edges, so no count falls back to fill here. */
            if (mode == GL_TRIANGLES) {
                for (i = 0; i + 2 < count; i += 3) {
                    if (v9_mask_edge(edge_mask, i)) {
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + (i + 1) * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i + 1)) {
                        v9_vert_convert(object_vertices + (i + 1) * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + (i + 2) * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i + 2)) {
                        v9_vert_convert(object_vertices + (i + 2) * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                }
            } else if (mode == GL_TRIANGLE_STRIP) {
                for (i = 2; i < count; ++i) {
                    uint32_t p = i - 2, q = i - 1;
                    if (i & 1) { uint32_t t = p; p = q; q = t; }
                    if (v9_mask_edge(edge_mask, p)) {
                        v9_vert_convert(object_vertices + p * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + q * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, q)) {
                        v9_vert_convert(object_vertices + q * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i)) {
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + p * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                }
            } else if (mode == GL_TRIANGLE_FAN) {
                for (i = 2; i < count; ++i) {
                    if (v9_mask_edge(edge_mask, 0)) {
                        v9_vert_convert(object_vertices, &a);
                        v9_vert_convert(object_vertices + (i - 1) * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i - 1)) {
                        v9_vert_convert(object_vertices + (i - 1) * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i)) {
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices, &b);
                        v9_line(&a, &b);
                    }
                }
            } else if (mode == GL_QUADS) {
                for (i = 0; i + 3 < count; i += 4) {
                    if (v9_mask_edge(edge_mask, i)) {
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + (i + 1) * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i + 1)) {
                        v9_vert_convert(object_vertices + (i + 1) * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + (i + 2) * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i + 2)) {
                        v9_vert_convert(object_vertices + (i + 2) * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + (i + 3) * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i + 3)) {
                        v9_vert_convert(object_vertices + (i + 3) * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                }
            } else if (mode == GL_QUAD_STRIP) {
                for (i = 0; i + 3 < count; i += 2) {
                    if (v9_mask_edge(edge_mask, i)) {
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + (i + 1) * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i + 1)) {
                        v9_vert_convert(object_vertices + (i + 1) * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + (i + 3) * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i + 3)) {
                        v9_vert_convert(object_vertices + (i + 3) * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + (i + 2) * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                    if (v9_mask_edge(edge_mask, i + 2)) {
                        v9_vert_convert(object_vertices + (i + 2) * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                }
            } else if (mode == GL_POLYGON) {
                for (i = 0; i < count; ++i) {
                    uint32_t next = (i + 1 == count) ? 0 : i + 1;
                    if (v9_mask_edge(edge_mask, i)) {
                        v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &a);
                        v9_vert_convert(object_vertices + next * MW_OBJECT_WORDS, &b);
                        v9_line(&a, &b);
                    }
                }
            }
            return;
        }

        /* A flat-lowered triangle list takes the plain list path below:
         * the flat colour it would set is replaced by the third vertex's
         * colour in every case that reads it. */
    }

    if (mode == GL_POINTS) {
        for (i = 0; i < count; ++i) {
            v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &a);
            primitive_point(&a);
        }
        return;
    }

    if (mode == GL_LINES) {
        for (i = 1; i < count; i += 2) {
            v9_vert_convert(object_vertices + (i - 1) * MW_OBJECT_WORDS, &a);
            v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &b);
            v9_line(&a, &b);
        }
        return;
    }

    if (mode == GL_LINE_STRIP || mode == GL_LINE_LOOP) {
        for (i = 1; i < count; ++i) {
            v9_vert_convert(object_vertices + (i - 1) * MW_OBJECT_WORDS, &a);
            v9_vert_convert(object_vertices + i * MW_OBJECT_WORDS, &b);
            v9_line(&a, &b);
        }
        if (mode == GL_LINE_LOOP && count > 2) {
            v9_vert_convert(object_vertices + (count - 1) * MW_OBJECT_WORDS, &a);
            v9_vert_convert(object_vertices, &b);
            v9_line(&a, &b);
        }
        return;
    }

    if (mode == GL_TRIANGLES) {
        for (i = 2; i < count; i += 3) {
            tri_vertex_convert(object_vertices + (i - 2) * MW_OBJECT_WORDS, &slot[0]);
            tri_vertex_convert(object_vertices + (i - 1) * MW_OBJECT_WORDS, &slot[1]);
            tri_vertex_convert(object_vertices + i * MW_OBJECT_WORDS, &slot[2]);
            primitive_triangle_tv(&slot[0], &slot[1], &slot[2], &slot[2]);
        }
        return;
    }

    if (mode == GL_TRIANGLE_STRIP) {
        TriVertex *pa = &slot[0], *pb = &slot[1], *pc = &slot[2], *swap;

        if (count < 3) return;
        tri_vertex_convert(object_vertices, pa);
        tri_vertex_convert(object_vertices + MW_OBJECT_WORDS, pb);
        for (i = 2; i < count; ++i) {
            tri_vertex_convert(object_vertices + i * MW_OBJECT_WORDS, pc);
            if (i & 1)
                primitive_triangle_tv(pb, pa, pc, pc);
            else
                primitive_triangle_tv(pa, pb, pc, pc);
            swap = pa;
            pa = pb;
            pb = pc;
            pc = swap;
        }
        return;
    }

    /* A lowered polygon is a fan from vertex 0, as the reference lowers it;
     * the whole-polygon clip path stays with the legacy consumer ABI. */
    if (mode == GL_TRIANGLE_FAN || mode == GL_POLYGON) {
        TriVertex *pa = &slot[0], *pb = &slot[1], *pc = &slot[2], *swap;

        if (count < 3) return;
        tri_vertex_convert(object_vertices, pa);
        tri_vertex_convert(object_vertices + MW_OBJECT_WORDS, pb);
        for (i = 2; i < count; ++i) {
            tri_vertex_convert(object_vertices + i * MW_OBJECT_WORDS, pc);
            /* A flat polygon takes its first vertex's colour, a fan its
             * triangle's last vertex. */
            primitive_triangle_tv(pa, pb, pc, mode == GL_POLYGON ? pa : pc);
            swap = pb;
            pb = pc;
            pc = swap;
        }
        return;
    }

    if (mode == GL_QUADS) {
        /* A lowered quad is expanded into two triangles before clipping,
         * mirroring the reference's guest-lowering (expand_lowered).  GL_FLAT
         * gives both the colour of the quad's last vertex. */
        for (i = 3; i < count; i += 4) {
            tri_vertex_convert(object_vertices + (i - 3) * MW_OBJECT_WORDS, &slot[0]);
            tri_vertex_convert(object_vertices + (i - 2) * MW_OBJECT_WORDS, &slot[1]);
            tri_vertex_convert(object_vertices + (i - 1) * MW_OBJECT_WORDS, &slot[2]);
            tri_vertex_convert(object_vertices + i * MW_OBJECT_WORDS, &slot[3]);
            primitive_triangle_tv(&slot[0], &slot[1], &slot[2], &slot[3]);
            primitive_triangle_tv(&slot[0], &slot[2], &slot[3], &slot[3]);
        }
        return;
    }

    if (mode == GL_QUAD_STRIP) {
        TriVertex *pa = &slot[0], *pb = &slot[1], *pc = &slot[2], *pd = &slot[3], *swap;

        if (count < 4) return;
        tri_vertex_convert(object_vertices, pa);
        tri_vertex_convert(object_vertices + MW_OBJECT_WORDS, pb);
        for (i = 3; i < count; i += 2) {
            tri_vertex_convert(object_vertices + (i - 1) * MW_OBJECT_WORDS, pc);
            tri_vertex_convert(object_vertices + i * MW_OBJECT_WORDS, pd);
            /* GL_FLAT: both triangles of a quad take its last vertex. */
            primitive_triangle_tv(pa, pb, pd, pd);
            primitive_triangle_tv(pa, pd, pc, pd);
            swap = pa;
            pa = pc;
            pc = swap;
            swap = pb;
            pb = pd;
            pd = swap;
        }
        return;
    }
}

/* Per-assembly cache: the dry run and CPU replay can have different
 * conversion state. Clear only the tags, never the transformed records. */
#define WIRE_TRI_CACHE_SIZE 512U
static TriVertex g_wire_tri_cache[WIRE_TRI_CACHE_SIZE];

static __attribute__((noinline)) void assemble_wire_indexed(const mw_packed_indexed *draw)
{
    uint16_t keys[WIRE_TRI_CACHE_SIZE];
    TriVertex spill[2];
    float vertex[MW_OBJECT_WORDS];
    float extra_coords[MW_OBJECT_VERTEX_UNITS_WORDS];
    float *extra = g_ext.active && (draw->format >> MW_PACK_TEX2) ? extra_coords : NULL;
    const float *saved_extra = g_wire_extra;
    const float *saved_base = g_wire_base;

    memset(keys, 0xff, sizeof(keys));
    mw_packed_indexed_vertex_init(draw, vertex, extra,
                                 extra ? (const float (*)[4])&g_mw_state->texcoord_current[2] : NULL);
    g_wire_base = vertex;
    g_wire_extra = extra;
    for (uint32_t i = 0; i < draw->count; i += 3U) {
        TriVertex *corner[3];

        for (unsigned j = 0; j < 3U; ++j) {
            uint16_t index = mw_be16(draw->indices + (i + j) * 2U);
            unsigned slot = index & (WIRE_TRI_CACHE_SIZE - 1U);
            TriVertex *t = &g_wire_tri_cache[slot];

            if (keys[slot] != index) {
                /* An earlier corner can still point here. Convert a
                 * conflicting index into its own slot until emission. */
                if ((j >= 1U && t == corner[0]) || (j == 2U && t == corner[1]))
                    t = &spill[j - 1U];
                else
                    keys[slot] = index;
                mw_packed_indexed_vertex_load(draw, index, vertex, extra);
                tri_vertex_convert(vertex, t);
            }
            corner[j] = t;
        }
        primitive_triangle_tv(corner[0], corner[1], corner[2], corner[2]);
    }
    g_wire_extra = saved_extra;
    g_wire_base = saved_base;
}

/* Lighting costs far more than the clip position, and culling drops about
 * half of a closed object, so this assembly lights a vertex when the first
 * triangle that survives needs it. Without lighting, reading the vertex twice
 * costs more than that saves. */
static __attribute__((noinline)) void assemble_wire_indexed_lit(const mw_packed_indexed *draw)
{
    uint16_t keys[WIRE_TRI_CACHE_SIZE];
    uint8_t lit[WIRE_TRI_CACHE_SIZE + 2U];
    TriVertex spill[2];
    float vertex[MW_OBJECT_WORDS];

    memset(keys, 0xff, sizeof(keys));
    mw_packed_indexed_vertex_init(draw, vertex, NULL, NULL);
    for (uint32_t i = 0; i < draw->count; i += 3U) {
        TriVertex *corner[3];
        uint8_t *corner_lit[3];
        uint16_t index[3];
        unsigned any, all;

        for (unsigned j = 0; j < 3U; ++j) {
            unsigned slot;
            TriVertex *t;

            index[j] = mw_be16(draw->indices + (i + j) * 2U);
            slot = index[j] & (WIRE_TRI_CACHE_SIZE - 1U);
            t = &g_wire_tri_cache[slot];
            corner_lit[j] = &lit[slot];
            if (keys[slot] != index[j]) {
                /* As in assemble_wire_indexed. */
                if ((j >= 1U && t == corner[0]) || (j == 2U && t == corner[1])) {
                    t = &spill[j - 1U];
                    corner_lit[j] = &lit[WIRE_TRI_CACHE_SIZE + j - 1U];
                } else {
                    keys[slot] = index[j];
                }
                mw_packed_indexed_vertex_load(draw, index[j], vertex, NULL);
                transform_mvp(g_mvp, vertex[0], vertex[1], vertex[2], vertex[3], t->v.clip);
                t->outcode = vertex_outcode(&t->v);
                t->projected = 0;
                *corner_lit[j] = 0U;
            }
            corner[j] = t;
        }
        any = corner[0]->outcode | corner[1]->outcode | corner[2]->outcode;
        all = corner[0]->outcode & corner[1]->outcode & corner[2]->outcode;
        if (all)
            continue;
        if (!any) {
            float area;

            if (!project_tv(corner[0]) || !project_tv(corner[1]) || !project_tv(corner[2]))
                continue;
            /* The culling test of triangle_unclipped. */
            area = edge(&corner[0]->v, &corner[1]->v, corner[2]->v.sx, corner[2]->v.sy);
            if ((g_tri.front_is_negative ? area < 0.0f : area > 0.0f) ? g_tri.cull_front :
                                                                       g_tri.cull_back)
                continue;
        }
        for (unsigned j = 0; j < 3U; ++j) {
            if (*corner_lit[j])
                continue;
            mw_packed_indexed_vertex_load(draw, index[j], vertex, NULL);
            v9_vert_convert(vertex, &corner[j]->v);
            *corner_lit[j] = 1U;
        }
        primitive_triangle_tv(corner[0], corner[1], corner[2], corner[2]);
    }
}

/* RasterIX collection and CPU fallback both go through this assembly. */
static void assemble_wire_v9(uint16_t mode, const float *object_vertices,
                             uint32_t count, uint32_t flags,
                             const uint32_t *edge_mask, const mw_packed_indexed *packed)
{
    g_user_clip_mask = g_mw_state ?
        g_mw_state->user_clip_mask & ((1U << MW_USER_CLIP_PLANES) - 1U) : 0U;
    g_ext.active = !g_rix_collecting && ext_build();
    g_rix_secondary = g_rix_collecting > 0 &&
                      (g_state.gl13_flags & ZZ9K_MGL_GL13_SECONDARY) != 0U;
    g_cube_rix = g_rix_collecting > 0 && (g_state.gl13_flags & ZZ9K_MGL_GL13_CUBE) != 0U &&
                 cube_rix_routable();
    conv_prepare();
    tri_prepare();
    if (packed && g_tri.fast && g_tri.cull_enabled && !g_wire_blend && !g_cube_rix &&
        g_mw_state && g_mw_state->lighting_enabled) {
        assemble_wire_indexed_lit(packed);
    } else if (packed) {
        assemble_wire_indexed(packed);
    } else {
        g_wire_base = object_vertices;
        assemble_wire_v9_prims(mode, object_vertices, count, flags, edge_mask);
    }
    g_ext.active = 0;
    g_rix_secondary = 0;
    g_cube_rix = 0;
    g_user_clip_mask = 0U;
}

/* A cube draw is a run of ops, one per face, and a draw that went partly to
 * the hardware cannot be taken back.  So the draw is first assembled without
 * recording anything (g_cube_dry): every direction, cut and projection is
 * checked, and a draw the face path would refuse goes to the CPU whole. */
static __attribute__((noinline, cold)) int
cube_draw_dry(uint16_t mode, const float *object_vertices, uint32_t count,
              uint32_t flags, const uint32_t *edge_mask, const mw_packed_indexed *packed)
{
    int ok;

    g_cube_dry = 1;
    g_rix_collecting = 1;
    assemble_wire_v9(mode, object_vertices, count, flags, edge_mask, packed);
    ok = g_rix_collecting > 0;
    g_rix_collecting = 0;
    g_cube_dry = 0;
    return ok;
}

/* Counts a draw the CPU renders for `reason`.  Once the shared target was
 * handed to the CPU, the rest of the frame stays there. */
static void cpu_draw_note(uint32_t reason, uint32_t triangles)
{
    ++g_frame_draws_software;
    minigl_profile_count(MGLP_N_DRAW_SW, 1U);
    minigl_profile_fallback(reason, triangles);
    if (g_frame_fallback_reason == ZZ9K_MGL_FALLBACK_NONE && reason != ZZ9K_MGL_FALLBACK_NONE)
        g_frame_fallback_reason = reason;
    if (reason != ZZ9K_MGL_FALLBACK_NONE && !(g_logged_fallback_mask & (1U << reason))) {
        g_logged_fallback_mask |= (1U << reason);
        minigl_rix_backend_log_fallback(reason);
    }
    g_rix_cpu_reason = reason;
    rix_cpu_round_trip_note();
}

static void draw_wire_cpu(uint16_t mode, const float *object_vertices, uint32_t count,
                          uint32_t flags, const uint32_t *edge_mask,
                          const mw_packed_indexed *packed, uint32_t reason)
{
    if (!rix_cpu_draw_permitted())
        return;
    cpu_draw_note(reason, rix_draw_triangles(mode, count));
    minigl_profile_push(MGLP_CPU);
    if (minigl_raster_finish()) {
        g_rix_collecting = 0;
        assemble_wire_v9(mode, object_vertices, count, flags, edge_mask, packed);
    }
    minigl_profile_pop();
}

/* Window pixels [*first, *last) whose centres lie in the span from `origin`
 * over `count` zoomed pixels, limited to [0, limit). */
static void image_span(float origin, float zoom, uint32_t count, int limit,
                       int *first, int *last)
{
    float end = origin + zoom * (float)count;
    float lo = fminf(origin, end), hi = fmaxf(origin, end);

    *first = lo < 0.0f ? 0 : lo > (float)limit ? limit : (int)ceilf(lo - 0.5f);
    *last = hi < 0.0f ? 0 : hi > (float)limit ? limit : (int)ceilf(hi - 0.5f);
}

/* Image pixel of a window pixel centre, or -1 outside the image. */
static inline int image_index(float centre, float origin, float zoom, uint32_t count)
{
    float at = (centre - origin) / zoom;

    at = zoom < 0.0f ? ceilf(at) - 1.0f : floorf(at);
    return at >= 0.0f && at < (float)count ? (int)at : -1;
}

void minigl_raster_draw_image(const MiniGLRasterImage *image)
{
    const uint32_t bitmap_words = (image->width + 31U) / 32U;
    const int depth_test = (g_state.enabled_flags & ZZ9K_MGL_STATE_DEPTH_TEST) != 0U;
    int x0, x1, y0, y1, wx, wy;

    if (!ready() || !rix_cpu_draw_permitted())
        return;
    image_span(image->x, image->zoom_x, image->width, (int)g_buffers.width, &x0, &x1);
    image_span(image->y, image->zoom_y, image->height, (int)g_buffers.height, &y0, &y1);
    if (x0 >= x1 || y0 >= y1)
        return;
    cpu_draw_note(minigl_rix_backend_available(&g_rix) ? ZZ9K_MGL_FALLBACK_DRAW_IMAGE :
                                                         minigl_rix_backend_eval_fallback(&g_rix),
                  0U);
    if (!minigl_raster_finish())
        return;
    for (wy = y0; wy < y1; ++wy) {
        int j = image_index((float)wy + 0.5f, image->y, image->zoom_y, image->height);
        int y = (int)g_buffers.height - 1 - wy;

        if (j < 0)
            continue;
        for (wx = x0; wx < x1; ++wx) {
            int i = image_index((float)wx + 0.5f, image->x, image->zoom_x, image->width);
            uint32_t index = (uint32_t)y * g_buffers.width + (uint32_t)wx;
            uint32_t color = image->color, depth_value = 0U;
            float z = image->z;

            if (i < 0 || !fragment_in_scissor(wx, y))
                continue;
            if (image->kind == MW_DRAW_IMAGE_RGBA8) {
                color = be32(image->data + ((size_t)j * image->width + (size_t)i) * 4U);
            } else if (image->kind == MW_DRAW_IMAGE_BITMAP) {
                uint32_t word = be32(image->data +
                                     ((size_t)j * bitmap_words + (size_t)i / 32U) * 4U);

                if (!((word >> (31U - ((uint32_t)i & 31U))) & 1U))
                    continue;
            } else {
                z = bef(image->data + ((size_t)j * image->width + (size_t)i) * 4U);
            }
            if (depth_test) {
                uint32_t max_depth = depth_max();

                depth_value = (uint32_t)(clamp01(z) * (float)max_depth + 0.5f);
                if (depth_value > max_depth)
                    depth_value = max_depth;
                if (!fragment_depth_test(index, &depth_value))
                    continue;
            }
            if (fragment_tests(index, depth_value, color))
                fragment_store(index, depth_value, color);
        }
    }
    mark_dirty(x0, (int)g_buffers.height - y1, x1 - 1, (int)g_buffers.height - 1 - y0);
}

void minigl_raster_accum_return(const float *accum, float value, uint32_t x0, uint32_t y0,
                                uint32_t x1, uint32_t y1)
{
    uint32_t x, y;

    if (!ready() || (g_state.color_mask & 0xfU) == 0U || x0 >= x1 || y0 >= y1 ||
        !rix_cpu_draw_permitted() || !minigl_raster_finish())
        return;
    for (y = y0; y < y1; ++y) {
        for (x = x0; x < x1; ++x) {
            size_t index = (size_t)y * g_buffers.width + x;
            const float *a = accum + index * 4U;
            uint32_t color = rgba(ext_byte(a[0] * value), ext_byte(a[1] * value),
                                  ext_byte(a[2] * value), ext_byte(a[3] * value));

            g_buffers.color[index] = (g_state.color_mask & 0xfU) == 0xfU ? color :
                                     mask_color(g_buffers.color[index], color);
        }
    }
    mark_dirty((int)x0, (int)y0, (int)x1 - 1, (int)y1 - 1);
}

/* The CPU fog distance of a wire vertex is |eye z / eye w| (v9_vert_convert),
 * and RasterIX fog is fed |eye z| (minigl_rix_backend_set_projection); with
 * the affine modelview the backend requires, eye w is the object w.  A vertex
 * whose w is not 1 would be fogged differently by the two, so a fogged draw
 * with one stays on the CPU. */
static int wire_fog_w_not_one(const float *object_vertices, uint32_t count)
{
    uint32_t index;

    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_FOG) == 0U)
        return 0;
    for (index = 0U; index < count; ++index)
        if (object_vertices[(size_t)index * MW_OBJECT_WORDS + 3U] != 1.0f)
            return 1;
    return 0;
}

static void draw_wire_v9(uint16_t mode, const float *object_vertices,
                         uint32_t count, uint32_t flags, const uint32_t *edge_mask,
                         const mw_packed_indexed *packed)
{
    uint32_t c_geom_start = minigl_profile_cycles();
    unsigned style = 0;

    if (!ready() || count == 0 || (!object_vertices && !packed))
        return;

    if (!g_context_backend_logged) {
        g_context_backend_logged = 1;
        minigl_rix_backend_log_context_backend(&g_rix);
    }

    if ((g_wire_blend || (g_mw_state && g_mw_state->user_clip_mask)) && (flags & V9_POLYGON_STYLE_MASK) &&
        mode >= GL_TRIANGLES) {
        /* Select front/back mode after clipping. A mixed-mode draw may
         * contain outlines, which RasterIX cannot render as polygons. */
        style = 1U;
    } else if ((flags & V9_POLYGON_STYLE_MASK) && count >= 3 && mode >= GL_TRIANGLES) {
        float area = mw_clipped_area(g_mvp, (float)g_state.viewport_w, (float)g_state.viewport_h,
                                     object_vertices, object_vertices + MW_OBJECT_WORDS,
                                     object_vertices + 2 * MW_OBJECT_WORDS);
        int ccw = area >= 0.0f;
        int front = (g_state.front_face == 0x0900U /* GL_CW */) ? !ccw : ccw;
        style = (flags >> (front ? MW_LOWERED_FRONT_SHIFT : MW_LOWERED_BACK_SHIFT)) & 3U;
    }

    /* The indexed entry only accepts XYZ, whose object w is always 1. */
    int fog_w = !packed && (g_wire_blend ?
        (g_state.enabled_flags & ZZ9K_MGL_STATE_FOG) != 0U :
        wire_fog_w_not_one(object_vertices, count));

    if (!g_buffers.cpu_only && !border_color_blocks_rix() &&
        !g_rix_cpu_frame && style == 0U && !fog_w && minigl_rix_backend_available(&g_rix) &&
        (!ext_sampler_blocks_rix() || cube_rix_routable()) &&
        ((g_state.gl13_flags == 0U && g_state.feature_flags == 0U) ||
         minigl_rix_backend_eval_fallback(&g_rix) == ZZ9K_MGL_FALLBACK_NONE)) {
        /* Same refusal reporting as rix_draw: GLQuake's immediate-mode
         * draws arrive here, and "draw rejected" alone named no cause. */
        if (!rix_mode_supported(mode)) {
            g_rix.reject_stage = MINIGL_RIX_REJECT_MODE;
            rix_note_reject(mode);
        } else if ((g_state.gl13_flags & ZZ9K_MGL_GL13_CUBE) != 0U && cube_rix_routable() &&
                   !cube_draw_dry(mode, object_vertices, count, flags, edge_mask, packed)) {
            g_rix.reject_stage = MINIGL_RIX_REJECT_RECORD;
            rix_note_reject(mode);
        } else if (!rix_begin_draw()) {
            rix_note_reject(mode);
        } else {
            g_rix_collecting = 1;
            assemble_wire_v9(mode, object_vertices, count, flags, edge_mask, packed);
            if (g_rix_collecting > 0 &&
                minigl_rix_backend_end_draw(&g_rix, (uintptr_t)g_buffers.color,
                                            (uintptr_t)g_buffers.depth)) {
                g_rix_collecting = 0;
                ++g_frame_draws_hardware;
                minigl_profile_count(MGLP_N_DRAW_HW, 1U);
                mark_dirty(0, 0, (int)g_buffers.width - 1, (int)g_buffers.height - 1);
                minigl_profile_geom_add_total_cycles(c_geom_start);
                return;
            }
            rix_note_reject(mode);
            minigl_rix_backend_abort_draw(&g_rix);
            g_rix_collecting = 0;
        }
    }

    /* Fallback to software rasterizer */
    uint32_t base_reason = (style != 0U) ? ZZ9K_MGL_FALLBACK_POLYGON_MODE :
                           fog_w ? ZZ9K_MGL_FALLBACK_FOG :
                                   minigl_rix_backend_eval_fallback(&g_rix);
    if (style == 0U && base_reason == ZZ9K_MGL_FALLBACK_NONE && ext_sampler_blocks_rix())
        base_reason = ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    uint32_t reason = rix_fallback_reason(base_reason);
    draw_wire_cpu(mode, object_vertices, count, flags, edge_mask, packed, reason);
    minigl_profile_geom_add_total_cycles(c_geom_start);
}

void minigl_raster_draw_wire_v9(uint16_t mode, const float *object_vertices,
                                uint32_t count, uint32_t flags,
                                const uint32_t *edge_mask)
{
    draw_wire_v9(mode, object_vertices, count, flags, edge_mask, NULL);
}

void minigl_raster_draw_wire_blended(uint16_t mode, const float *object_vertices,
                                     uint32_t count, uint32_t flags, const uint32_t *edge_mask,
                                     const mw_blend_state *blend,
                                     const uint8_t *weights, uint32_t stride)
{
    g_wire_blend = blend;
    g_wire_weights = weights;
    g_wire_blend_stride = stride;
    draw_wire_v9(mode, object_vertices, count, flags, edge_mask, NULL);
    g_wire_blend = NULL;
}

void minigl_raster_draw_wire_v9_indexed(const mw_packed_indexed *draw)
{
    draw_wire_v9(GL_TRIANGLES, NULL, draw->count, 0, NULL, draw);
}

/* Packed draws whose state makes the general convert a plain transform
 * (no lighting, fog, texgen or texture matrix) skip the 19-float object
 * record.  Each wire vertex is transformed, outcoded and, when inside,
 * projected once; a fan or an index list then reuses that result.  A
 * triangle that crosses a clip plane is handed to primitive_triangle, so
 * clipping stays the general path. */
#define FAST_MAX 2048U
typedef struct FastVert {
    union {
        struct { float x, y, z, w; };
        float clip[4];
    };
    MiniGLRixVertex rix;
    unsigned outcode;
    int screen; /* -1: unprojectable; otherwise four screen edge bits. */
} FastVert;
static FastVert g_fast[FAST_MAX];

/* The fast path only collects for RasterIX, so it needs no extended state
 * (ext_build) except the wraps and LOD controls the backend draws itself. */
static int packed_fast_needs_ext(void)
{
    uint32_t flags = g_state.gl13_flags;

    if (minigl_rix_backend_lod_capable(&g_rix))
        flags &= ~ZZ9K_MGL_GL13_LOD_BIAS;
    return border_color_blocks_rix() ||
           (g_mw_state != NULL && (flags != 0U || ext_sampler_blocks_rix()));
}

static int packed_fast_eligible(void)
{
    uint16_t polygon_mode = g_state.polygon_mode ? g_state.polygon_mode : GL_FILL;

    if (!ready() || g_buffers.cpu_only || g_rix_cpu_frame || !minigl_rix_backend_available(&g_rix) ||
        g_state.feature_flags != 0U || packed_fast_needs_ext())
        return 0;
    if (polygon_mode == GL_POINT || polygon_mode == GL_LINE)
        return 0;
    if (g_mw_state && (g_mw_state->user_clip_mask || g_mw_state->lighting_enabled ||
                       g_mw_state->texgen[0].s_enabled || g_mw_state->texgen[0].t_enabled ||
                       g_mw_state->texgen[1].s_enabled || g_mw_state->texgen[1].t_enabled))
        return 0;
    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_0) && !g_matrix_is_identity[2])
        return 0;
    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_TEXTURE_2D_1) && !g_matrix_is_identity[3])
        return 0;
    return 1;
}

static unsigned fast_outcode(float x, float y, float z, float w)
{
    unsigned code = 0U;

    if (x + w < 0.0f) code |= 1U << 0;
    if (w - x < 0.0f) code |= 1U << 1;
    if (y + w < 0.0f) code |= 1U << 2;
    if (w - y < 0.0f) code |= 1U << 3;
    if (z + w < 0.0f) code |= 1U << 4;
    if (w - z < 0.0f) code |= 1U << 5;
    return code;
}

static inline void fast_project(FastVert *vertex, float x, float y, float z, float w)
{
    uint32_t mag_w = float_bits(w) & 0x7fffffffU;
    uint32_t sx_bits, sy_bits;
    float inverse_w, sx, sy, sz, gl_y;

    vertex->screen = -1;
    if (vertex->outcode || !mag_w || mag_w >= 0x7f800000U)
        return;
    inverse_w = 1.0f / w;
    sx = (x * inverse_w + 1.0f) * 0.5f * g_tri.viewport_w + g_tri.viewport_x;
    gl_y = (y * inverse_w + 1.0f) * 0.5f * g_tri.viewport_h + g_tri.viewport_y;
    sy = g_tri.target_height - gl_y;
    sz = z * inverse_w * 0.5f + 0.5f;
    sx_bits = float_bits(sx);
    sy_bits = float_bits(sy);
    if ((float_bits(sz) & 0x7fffffffU) >= 0x7f800000U ||
        (sx_bits & 0x7fffffffU) > float_bits(g_tri.coord_limit) ||
        (sy_bits & 0x7fffffffU) > float_bits(g_tri.coord_limit))
        return;
    vertex->rix.x = sx;
    vertex->rix.y = sy;
    vertex->rix.z = sz;
    vertex->rix.reciprocal_w = inverse_w;
    /* floor(min) >= size iff all coordinates >= size; ceil(max) < 0 iff
     * all coordinates <= -1. Encode those tests for the integer AND in
     * fast_triangle. Positive finite floats have monotone bit patterns. */
    vertex->screen = ((sx_bits >= 0xbf800000U)      ? 1 : 0) |
                     ((sy_bits >= 0xbf800000U)      ? 2 : 0) |
                     ((int32_t)sx_bits >= (int32_t)g_tri.right_bits ? 4 : 0) |
                     ((int32_t)sy_bits >= (int32_t)g_tri.target_height_bits ? 8 : 0);
}

static void fast_as_vertex(const FastVert *f, Vertex *v)
{
    *v = (Vertex){
        .x = f->x, .y = f->y, .z = f->z, .w = f->w,
        .u0 = f->rix.s, .v0 = f->rix.t, .q0 = f->rix.q,
        .u1 = f->rix.s1, .v1 = f->rix.t1, .q1 = f->rix.q1,
        .color = f->rix.rgba, .front_color = f->rix.rgba,
        .back_color = f->rix.rgba, .flat_color = f->rix.rgba,
    };
}

/* The three Vertex records live only here, out of the frame of the common
 * accept and reject path in fast_triangle. */
static __attribute__((noinline)) void fast_triangle_clip(const FastVert *v0, const FastVert *v1,
                                                         const FastVert *v2)
{
    Vertex va, vb, vc;

    fast_as_vertex(v0, &va);
    fast_as_vertex(v1, &vb);
    fast_as_vertex(v2, &vc);
    primitive_triangle(&va, &vb, &vc);
}

static void fast_triangle(const FastVert *v0, const FastVert *v1, const FastVert *v2)
{
    const MiniGLRixVertex *a = &v0->rix, *b = &v1->rix, *c = &v2->rix;
    float area;
    uint32_t bits, magnitude;
    int negative, front;

    if ((v0->outcode & v1->outcode & v2->outcode) != 0U)
        return;
    if ((v0->screen | v1->screen | v2->screen) < 0) {
        fast_triangle_clip(v0, v1, v2);
        return;
    }
    if ((v0->screen & v1->screen & v2->screen) != 0)
        return;
    area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    bits = float_bits(area);
    magnitude = bits & 0x7fffffffU;
    if (!magnitude || magnitude >= 0x7f800000U ||
        (g_tri.check_min_area && fabsf(area) < g_tri.min_area2))
        return;
    negative = (int32_t)bits < 0;
    front = negative == g_tri.front_is_negative;
    if (g_tri.cull_enabled && (front ? g_tri.cull_front : g_tri.cull_back))
        return;
    if (__builtin_expect(g_state.shade_model == GL_FLAT, 0)) {
        /* The provoking vertex is the third one the caller names, whichever
         * way the winding swaps the other two. */
        MiniGLRixVertex fa = *a, fb = *b, fc = *c;

        fa.rgba = fb.rgba = fc.rgba = c->rgba;
        if (!minigl_rix_backend_add_triangle(&g_rix, &fa, negative ? &fc : &fb,
                                             negative ? &fb : &fc))
            g_rix_collecting = -1;
        return;
    }
    if (!minigl_rix_backend_add_triangle(&g_rix, a, negative ? c : b, negative ? b : c))
        g_rix_collecting = -1;
}

static void fast_emit(uint16_t mode, const FastVert *v, uint32_t count)
{
    uint32_t i;

    if (mode == GL_TRIANGLES) {
        for (i = 2; i < count && g_rix_collecting > 0; i += 3)
            fast_triangle(&v[i - 2], &v[i - 1], &v[i]);
    } else if (mode == GL_TRIANGLE_STRIP) {
        for (i = 2; i < count && g_rix_collecting > 0; ++i)
            if (i & 1)
                fast_triangle(&v[i - 1], &v[i - 2], &v[i]);
            else
                fast_triangle(&v[i - 2], &v[i - 1], &v[i]);
    } else if (mode == GL_TRIANGLE_FAN || mode == GL_POLYGON) {
        for (i = 2; i < count && g_rix_collecting > 0; ++i)
            fast_triangle(&v[0], &v[i - 1], &v[i]);
    }
}

static void fast_emit_indexed(uint16_t mode, const FastVert *v, uint32_t v_count,
                              const uint8_t *idx, uint32_t count)
{
    uint32_t i;
    uint16_t i0, i1, i2;

    if (mode == GL_TRIANGLES) {
        for (i = 2; i < count && g_rix_collecting > 0; i += 3) {
            i0 = mw_be16(idx + (i - 2) * 2);
            i1 = mw_be16(idx + (i - 1) * 2);
            i2 = mw_be16(idx + i * 2);
            if (i0 >= v_count || i1 >= v_count || i2 >= v_count) {
                g_rix_collecting = -1;
                return;
            }
            fast_triangle(&v[i0], &v[i1], &v[i2]);
        }
    } else if (mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN || mode == GL_POLYGON) {
        for (i = 2; i < count && g_rix_collecting > 0; ++i) {
            uint32_t a = i - 2, b = i - 1, c = i;

            if (mode == GL_TRIANGLE_STRIP && (i & 1)) {
                uint32_t t = a;
                a = b;
                b = t;
            }
            if (mode == GL_TRIANGLE_FAN || mode == GL_POLYGON)
                a = 0;
            i0 = mw_be16(idx + a * 2);
            i1 = mw_be16(idx + b * 2);
            i2 = mw_be16(idx + c * 2);
            if (i0 >= v_count || i1 >= v_count || i2 >= v_count) {
                g_rix_collecting = -1;
                return;
            }
            fast_triangle(&v[i0], &v[i1], &v[i2]);
        }
    }
}

static const uint8_t *fast_load(const uint8_t *q, FastVert *fv,
                                uint32_t position, uint32_t color_mode,
                                uint32_t tex0, uint32_t tex1, uint32_t normal,
                                uint32_t constant_color, const float *ct0, const float *ct1)
{
    float pos[4];
    float col[4];
    pos[0] = bef(q);
    pos[1] = bef(q + 4);
    q += 8;
    pos[2] = position >= 3U ? bef(q) : 0.0f;
    if (position >= 3U)
        q += 4;
    pos[3] = position == 4U ? bef(q) : 1.0f;
    if (position == 4U)
        q += 4;
    transform_xyzw(pos, fv->clip);
    fv->outcode = fast_outcode(fv->x, fv->y, fv->z, fv->w);
    fast_project(fv, fv->x, fv->y, fv->z, fv->w);
    if (color_mode == 1U) {
        uint32_t rgba = be32(q);

        q += 4;
        /* The unpack/pack float round trip incurs far less than half a
         * byte of error across [0, 255], so this colour is unchanged. */
        fv->rix.rgba = rgba;
    } else if (color_mode == 2U) {
        col[0] = bef(q);
        col[1] = bef(q + 4);
        col[2] = bef(q + 8);
        col[3] = bef(q + 12);
        q += 16;
        fv->rix.rgba = color_from_floats(col);
    } else {
        fv->rix.rgba = constant_color;
    }
    if (tex0 == 1U) {
        fv->rix.s = bef(q);
        fv->rix.t = bef(q + 4);
        fv->rix.q = 1.0f;
        q += 8;
    } else if (tex0 == 2U) {
        fv->rix.s = bef(q);
        fv->rix.t = bef(q + 4);
        fv->rix.q = bef(q + 12);
        q += 16;
    } else {
        fv->rix.s = ct0[0];
        fv->rix.t = ct0[1];
        fv->rix.q = ct0[3];
    }
    if (tex1 == 1U) {
        fv->rix.s1 = bef(q);
        fv->rix.t1 = bef(q + 4);
        fv->rix.q1 = 1.0f;
        q += 8;
    } else if (tex1 == 2U) {
        fv->rix.s1 = bef(q);
        fv->rix.t1 = bef(q + 4);
        fv->rix.q1 = bef(q + 12);
        q += 16;
    } else {
        fv->rix.s1 = ct1[0];
        fv->rix.t1 = ct1[1];
        fv->rix.q1 = ct1[3];
    }
    if (normal)
        q += 12;
    return q;
}

#if defined(__ARM_NEON)
static inline int neon_projection_mode(void)
{
    uint32_t fpscr;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    /* Scalar clip distances need gradual underflow, and vector arithmetic
     * always rounds to nearest even regardless of the scalar rounding mode. */
    return !(fpscr & (7U << 22));
}

static inline unsigned neon_outcode(float32x4_t clip)
{
    const uint32x4_t low_bits = { 1U, 4U, 16U, 0U };
    const uint32x4_t high_bits = { 2U, 8U, 32U, 0U };
    float32x4_t w = vdupq_lane_f32(vget_high_f32(clip), 1);
    float32x4_t neg_w = vnegq_f32(w);
    uint32x4_t below, above, planes;
    uint32x2_t pairs;

    /* The NEON transform emits no denormals, and the scalar distances
     * are evaluated with gradual underflow. x+w < 0 iff x < -w, and
     * w-x < 0 iff w < x. Both forms reject neither a NaN nor equal
     * infinities (their difference would be NaN), and ignore signed zero.
     * Spell out the instructions: GCC otherwise lowers these intrinsics
     * to scalar comparisons when compiling with strict floating point. */
    __asm__("vcgt.f32 %q0, %q1, %q2" : "=w"(below) : "w"(neg_w), "w"(clip));
    __asm__("vcgt.f32 %q0, %q1, %q2" : "=w"(above) : "w"(clip), "w"(w));
    planes = vorrq_u32(vandq_u32(below, low_bits), vandq_u32(above, high_bits));
    pairs = vorr_u32(vget_low_u32(planes), vget_high_u32(planes));
    return vget_lane_u32(vpadd_u32(pairs, pairs), 0);
}

static inline __attribute__((always_inline)) void
fast_project_neon(FastVert *f, float32x4_t clip, float inverse_w,
                  float32x4_t scale, float32x4_t offset)
{
    const float32x4_t add_xy = { 1.0f, 1.0f, 0.0f, 0.0f };
    const uint32x4_t y_lane = { 0U, UINT32_MAX, 0U, 0U };
    const uint32x4_t screen_hi = { g_tri.right_bits, g_tri.target_height_bits, 0, 0 };
    const uint32x4_t below_bits = { 1U, 2U, 0U, 0U };
    const uint32x4_t above_bits = { 4U, 8U, 0U, 0U };
    const uint32_t coord = float_bits((float)RASTER_SCREEN_COORD_LIMIT);
    const uint32x4_t limit = { coord, coord, 0x7f7fffffU, UINT32_MAX };
    float32x4_t projected, flipped;
    uint32x4_t bits, outside, above, below;
    uint32x2_t pair;
    /* Keep the scalar operation order in each lane. Subnormal products
     * disappear below half an ulp of the +1 (x/y) or +0.5 (z). After
     * those additions, the viewport multiply and integer offsets cannot
     * introduce a subnormal. The unused w lane is replaced below. */
    projected = vmulq_n_f32(clip, inverse_w);
    projected = vaddq_f32(projected, add_xy);
    projected = vmulq_n_f32(projected, 0.5f);
    projected = vmlaq_f32(offset, projected, scale);
    flipped = vsubq_f32(vdupq_n_f32(g_tri.target_height), projected);
    projected = vbslq_f32(y_lane, flipped, projected);
    bits = vreinterpretq_u32_f32(projected);
    outside = vcgtq_u32(vandq_u32(bits, vdupq_n_u32(0x7fffffffU)), limit);
    below = vcgeq_u32(bits, vdupq_n_u32(0xbf800000U));
    above = vcgeq_s32(vreinterpretq_s32_u32(bits), vreinterpretq_s32_u32(screen_hi));
    bits = vorrq_u32(vandq_u32(below, below_bits), vandq_u32(above, above_bits));
    bits = vorrq_u32(bits, outside);
    pair = vorr_u32(vget_low_u32(bits), vget_high_u32(bits));
    f->screen = (int32_t)vget_lane_u32(vorr_u32(pair, vrev64_u32(pair)), 0);
    vst1q_f32(&f->rix.x, vsetq_lane_f32(inverse_w, projected, 3));
}

/* The caller checks the full wire span, including the s/t following xyz;
 * the 16-byte position load therefore fits even on the last vertex. */
static inline __attribute__((always_inline)) int
fast_load_xyz_st_neon(const uint8_t *wire, unsigned count, unsigned color_mode,
                      unsigned tex1, uint32_t constant_color, const float *ct1)
{
    const float32x4_t m0 = vld1q_f32(g_mvp);
    const float32x4_t m1 = vld1q_f32(g_mvp + 4);
    const float32x4_t m2 = vld1q_f32(g_mvp + 8);
    const float32x4_t m3 = vld1q_f32(g_mvp + 12);
    const float32x4_t scale = { g_tri.viewport_w, g_tri.viewport_h, 1.0f, 0.0f };
    const float32x4_t offset = { g_tri.viewport_x, g_tri.viewport_y, 0.5f, 0.0f };
    const unsigned color_bytes = color_mode == 2U ? 16U : color_mode * 4U;
    uint32x4_t invalid = vdupq_n_u32(0);
    unsigned i;

    for (i = 0; i < count; ++i, wire += 20U + color_bytes + tex1 * 8U) {
        FastVert *f = &g_fast[i];
        float32x4_t pos = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(wire)));
        float32x2_t xy = vget_low_f32(pos), zw = vget_high_f32(pos);
        uint32x4_t mag, nonzero, bad;
        float32x4_t clip;
        const uint8_t *st = wire + 12U + color_bytes;

        mag = vandq_u32(vreinterpretq_u32_f32(pos), vdupq_n_u32(0x7fffffffU));
        nonzero = vmvnq_u32(vceqq_u32(mag, vdupq_n_u32(0)));
        bad = vcgeq_u32(vsubq_u32(mag, vdupq_n_u32(0x00800000U)),
                        vdupq_n_u32(0x7f000000U));
        invalid = vorrq_u32(invalid, vandq_u32(nonzero, bad));

        clip = vmulq_lane_f32(m0, xy, 0);
        clip = vmlaq_lane_f32(clip, m1, xy, 1);
        clip = vmlaq_lane_f32(clip, m2, zw, 0);
        /* The fourth object coordinate is exactly +1, so the last
         * unfused multiply-accumulate reduces to this same add. */
        clip = vaddq_f32(clip, m3);
        vst1q_f32(f->clip, clip);
        f->outcode = neon_outcode(clip);
        if (!f->outcode) {
            float w = vgetq_lane_f32(clip, 3);
            uint32_t mag_w = float_bits(w) & 0x7fffffffU;

            /* The NEON transform has already flushed subnormal clip
             * coordinates. For finite |w| > 2^126 the exact reciprocal
             * can be subnormal, so replay conversion on the scalar path. */
            if (__builtin_expect(mag_w > 0x7e800000U, 0))
                return 0;
            if (mag_w) {
                fast_project_neon(f, clip, 1.0f / w, scale, offset);
            } else {
                f->screen = -1;
            }
        } else {
            f->screen = -1;
        }

        if (color_mode == 2U)
            f->rix.rgba = color_from_vector(vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(wire + 12))));
        else if (color_mode == 1U)
            f->rix.rgba = be32(wire + 12);
        else
            f->rix.rgba = constant_color;
        vst1_u8((uint8_t *)&f->rix.s, vrev32_u8(vld1_u8(st)));
        f->rix.q = 1.0f;
        if (tex1) {
            vst1_u8((uint8_t *)&f->rix.s1, vrev32_u8(vld1_u8(st + 8)));
            f->rix.q1 = 1.0f;
        } else {
            f->rix.s1 = ct1[0];
            f->rix.t1 = ct1[1];
            f->rix.q1 = ct1[3];
        }
    }
    /* Only xyz came from position; lane 3 is the next wire attribute.
     * No triangles have been emitted if a position needs scalar math. */
    invalid = vsetq_lane_u32(0, invalid, 3);
    return !(vgetq_lane_u64(vreinterpretq_u64_u32(invalid), 0) |
             vgetq_lane_u64(vreinterpretq_u64_u32(invalid), 1));
}
#endif

int minigl_raster_draw_packed_fast(const uint8_t *payload, uint32_t bytes,
                                   int indexed, float *scratch)
{
    uint32_t mode, count, v_count, format, constants, words, position, color_mode, tex0, tex1, normal;
    uint32_t constant_color;
    float ct0[4], ct1[4], cc[4];
    const uint8_t *q;
    const uint8_t *idx = NULL;
    uint32_t i;
    uint32_t c_geom = 0U, c_conv = 0U;
    int profiling;

    if (!payload || !packed_fast_eligible())
        return 0;
    if (!indexed) {
        if (bytes < 12U)
            return 0;
        mode = be32(payload);
        count = be32(payload + 4);
        v_count = count;
        format = be32(payload + 8);
        q = payload + 12;
    } else {
        if (bytes < 16U)
            return 0;
        mode = be32(payload);
        v_count = be32(payload + 4);
        count = be32(payload + 8);
        format = be32(payload + 12);
        q = payload + 16;
    }
    if (mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLE_FAN)
        return 0;
    if (!count || count > FAST_MAX || !v_count || v_count > FAST_MAX)
        return 0;
    /* Formats with texture units 2..5 carry words this path does not read. */
    if ((format >> MW_PACK_TEX2) != 0U || !mw_packed_layout(format, &constants, &words))
        return 0;
    position = ((format >> 0) & 3U) + 2U;
    /* The fog plane carries |eye z| and the CPU fogs |eye z / eye w|: a packed
     * position with a w is left to the general path, which checks each w
     * (wire_fog_w_not_one).  Orthographic fog needs each vertex's distance
     * (MiniGLRixVertex.fog), which this path does not compute. */
    if ((g_state.enabled_flags & ZZ9K_MGL_STATE_FOG) != 0U &&
        (position == 4U || g_rix.fog_ortho))
        return 0;
    color_mode = (format >> 2) & 3U;
    tex0 = (format >> 4) & 3U;
    tex1 = (format >> 6) & 3U;
    normal = (format >> 8) & 1U;
    if ((size_t)(payload + bytes - q) <
        (size_t)(constants + words * v_count) * 4U + (indexed ? count * 2U : 0U))
        return 0;
    cc[0] = cc[1] = cc[2] = cc[3] = 1.0f;
    ct0[0] = ct0[1] = ct0[2] = 0.0f;
    ct0[3] = 1.0f;
    ct1[0] = ct1[1] = ct1[2] = 0.0f;
    ct1[3] = 1.0f;
    if (!color_mode) {
        for (i = 0; i < 4U; ++i, q += 4)
            cc[i] = bef(q);
    }
    if (!tex0) {
        for (i = 0; i < 4U; ++i, q += 4)
            ct0[i] = bef(q);
    }
    if (!tex1) {
        for (i = 0; i < 4U; ++i, q += 4)
            ct1[i] = bef(q);
    }
    if (!normal)
        q += 12; /* A normal is consumed only by the general geometry path. */
    constant_color = color_from_floats(cc);
    if (scratch) {
        scratch[4] = cc[0];
        scratch[5] = cc[1];
        scratch[6] = cc[2];
        scratch[7] = cc[3];
    }
    if (!g_context_backend_logged) {
        g_context_backend_logged = 1;
        minigl_rix_backend_log_context_backend(&g_rix);
    }
    if (!rix_begin_draw())
        return 0;
    g_rix_collecting = 1;
    tri_prepare();
    profiling = minigl_profile_enabled();
    if (profiling)
        c_geom = minigl_profile_cycles();
#if defined(__ARM_NEON)
    if (!g_mvp_neon_ok || !neon_projection_mode() ||
        !((format == 0x011U && fast_load_xyz_st_neon(q, v_count, 0, 0, constant_color, ct1)) ||
          (format == 0x019U && fast_load_xyz_st_neon(q, v_count, 2, 0, constant_color, ct1)) ||
          (format == 0x051U && fast_load_xyz_st_neon(q, v_count, 0, 1, constant_color, ct1)) ||
          (format == 0x015U && fast_load_xyz_st_neon(q, v_count, 1, 0, constant_color, ct1))))
#endif
        for (i = 0; i < v_count; ++i)
            fast_load(q + (size_t)i * words * 4U, &g_fast[i], position, color_mode,
                      tex0, tex1, normal, constant_color, ct0, ct1);
    if (indexed)
        idx = q + (size_t)v_count * words * 4U;
    if (profiling)
        c_conv = minigl_profile_geom_split(MGLP_GEOM_CONV, c_geom);
    if (indexed)
        fast_emit_indexed((uint16_t)mode, g_fast, v_count, idx, count);
    else
        fast_emit((uint16_t)mode, g_fast, count);
    if (profiling) {
        minigl_profile_geom_add_cycles(MGLP_GEOM_SETUP, c_conv);
        minigl_profile_geom_add_total_cycles(c_geom);
    }
    if (g_rix_collecting > 0 &&
        minigl_rix_backend_end_draw(&g_rix, (uintptr_t)g_buffers.color,
                                    (uintptr_t)g_buffers.depth)) {
        g_rix_collecting = 0;
        ++g_frame_draws_hardware;
        minigl_profile_count(MGLP_N_DRAW_HW, 1U);
        mark_dirty(0, 0, (int)g_buffers.width - 1, (int)g_buffers.height - 1);
        return 1;
    }
    /* Hardware accepted the draw and then refused it.  The caller redraws
     * on the CPU; the general path would begin_draw again and submit the
     * triangles a second time. */
    rix_note_reject((uint16_t)mode);
    minigl_rix_backend_abort_draw(&g_rix);
    g_rix_collecting = 0;
    return -1;
}

void minigl_raster_cpu_redraw(uint16_t mode, const float *object_vertices, uint32_t count)
{
    draw_wire_cpu(mode, object_vertices, count, 0, NULL, NULL,
                  rix_fallback_reason(minigl_rix_backend_eval_fallback(&g_rix)));
}
