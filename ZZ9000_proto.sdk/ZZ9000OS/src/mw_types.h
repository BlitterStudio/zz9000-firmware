/*
 * ZZ9000 MiniGL Wire Protocol v9 Types and Protocol Constants
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MW_TYPES_H
#define MW_TYPES_H

#include <stdint.h>
#include <string.h>

#define MW_MAGIC                    0x414d3344UL /* 'AM3D' */
#define MW_VERSION                  9UL
#define MW_MAX_PACKET_BYTES         (256UL * 1024UL)
#define MW_MAX_COMMANDS             4096UL
#define MW_MAX_VERTICES             8192UL
#define MW_MAX_DIMENSION            4096UL
#define MW_VERTEX_WORDS             18UL
#define MW_VERTEX_BYTES             (MW_VERTEX_WORDS * 4UL)
#define MW_OBJECT_WORDS             19UL
#define MW_OBJECT_BYTES             (MW_OBJECT_WORDS * 4UL)
#define MW_PLUGIN_VERSION_BYTES     64UL
#define MW_OBJECT_VERTEX_UNITS_WORDS 16UL /* S,T,R,Q of texture units 2..5 */
#define MW_MAX_TEXTURE_UNITS        6UL
#define MW_EXTRA_UNITS              4UL   /* units 2..5 */

/* Command opcodes */
#define MW_CLEAR                    1UL
#define MW_UPLOAD                   3UL
#define MW_STATE                    4UL
#define MW_TEXTURE_DELETE           7UL
#define MW_TEXTURE_PARAM            8UL
#define MW_TEXTURE_COPY             9UL
#define MW_SYNC                     10UL
#define MW_TARGET                   11UL
#define MW_PRESENT                  12UL
#define MW_DRAW_OBJECT              13UL
#define MW_DRAW_PACKED              14UL
#define MW_DRAW_LOWERED             15UL
#define MW_TEXTURE_IMAGE_RAW        16UL
#define MW_TEXTURE_SUB_RAW          17UL
#define MW_DRAW_ARRAY_RAW           18UL
#define MW_COLOR_TABLE              20UL
#define MW_DRAW_PACKED_INDEXED      21UL
/* Cube-map images: name, face 0..5 (+X, -X, +Y, -Y, +Z, -Z), then the words of
 * MW_TEXTURE_IMAGE_RAW, MW_TEXTURE_SUB_RAW or MW_TEXTURE_COPY after their name. */
#define MW_TEXTURE_CUBE_IMAGE_RAW   56UL
#define MW_TEXTURE_CUBE_SUB_RAW     57UL
#define MW_TEXTURE_CUBE_COPY        58UL
/* Capability-gated direct-card presentation. Its payload is an MW_BLIT
 * request followed by the board-relative destination offset and span bytes,
 * so old v9 implementations reject it and the library keeps BRIDGE_BLIT. */
#define MW_PRESENT_SPAN             51UL
/* Context handle, slot, incarnation, then an indexed packed draw. A replay
 * carries only its current header and constants, a store also its geometry. */
#define MW_DRAW_CACHE_INDEXED       52UL
#define MW_DRAW_CACHE_HEADER        12UL
#define MW_DRAW_CACHE_SLOTS         128UL
#define MW_DRAW_CACHE_SLOT_BYTES    16384UL
/* Context, slot, incarnation, action, index base, retirement watermark.
 * The packed indexed prefix and indices are current; only STORE has vertices. */
#define MW_DRAW_RESIDENT_INDEXED    54UL
#define MW_DRAW_RESIDENT_HEADER     24UL
#define MW_DRAW_RESIDENT_STORE      1UL
#define MW_DRAW_RESIDENT_REUSE      2UL
#define MW_DRAW_RESIDENT_SLOTS      64UL
#define MW_DRAW_RESIDENT_SLOT_BYTES 32496UL
#define MW_DRAW_RESIDENT_XYZ_ST     0x011UL
#define MW_DRAW_RESIDENT_XYZ_ST_ST  0x051UL
#define MW_DRAW_RESIDENT_XYZ_RGBA_ST 0x015UL
/* Additional layouts negotiated via MW_CAP_DRAW_RESIDENT_NORMALS. */
#define MW_DRAW_RESIDENT_XYZ_N      0x101UL
#define MW_DRAW_RESIDENT_XYZ_ST_N   0x111UL
#define MW_DRAW_RESIDENT_NORMAL_SLOT_BYTES 196592UL

/* Opcode 54's six words followed by independent index slot, incarnation,
 * action and retirement watermark. */
#define MW_DRAW_RESIDENT_BOTH        55UL
#define MW_DRAW_RESIDENT_BOTH_HEADER 40UL
#define MW_DRAW_RESIDENT_INDEX_SLOTS 64UL
#define MW_DRAW_RESIDENT_INDEX_MAX   2048UL
#define MW_DRAW_RESIDENT_INDEX_BYTES 4096UL

static inline int mw_resident_layout(uint32_t format, uint32_t *prefix, uint32_t *stride)
{
    switch (format) {
    case MW_DRAW_RESIDENT_XYZ_ST:
        *prefix = 60U; *stride = 20U;
        return 1;
    case MW_DRAW_RESIDENT_XYZ_ST_ST:
        *prefix = 44U; *stride = 28U;
        return 1;
    case MW_DRAW_RESIDENT_XYZ_RGBA_ST:
        *prefix = 44U; *stride = 24U;
        return 1;
    case MW_DRAW_RESIDENT_XYZ_N:
        *prefix = 64U; *stride = 24U;
        return 1;
    case MW_DRAW_RESIDENT_XYZ_ST_N:
        *prefix = 48U; *stride = 32U;
        return 1;
    default:
        return 0;
    }
}

static inline uint32_t mw_resident_slot_bytes(uint32_t format)
{
    return (format == MW_DRAW_RESIDENT_XYZ_N || format == MW_DRAW_RESIDENT_XYZ_ST_N) ?
           MW_DRAW_RESIDENT_NORMAL_SLOT_BYTES : MW_DRAW_RESIDENT_SLOT_BYTES;
}
/* Custom raw texture format tokens */
#define MW_RAW_ARGB_4444            0x4d574001UL
#define MW_RAW_UBYTE_ARGB           0x4d574002UL
#define MW_RAW_UBYTE_BGRA           0x4d574003UL

/* Lowered draw flags */
#define MW_LOWERED_FLAT             1UL
#define MW_LOWERED_EDGE_MASK        8UL
#define MW_LOWERED_FRONT_SHIFT      4UL
#define MW_LOWERED_BACK_SHIFT       6UL
/* Each vertex is the object vertex followed by S,T,R,Q of units 2..5. */
#define MW_LOWERED_UNITS            4UL

/* Packed draw bitfield shifts */
#define MW_PACK_POSITION            0UL
#define MW_PACK_COLOR               2UL
#define MW_PACK_TEX0                4UL
#define MW_PACK_TEX1                6UL
#define MW_PACK_NORMAL              8UL
#define MW_PACK_GROUP               9UL
/* Texture units 2..5 of packed draws: 2 bits each, from bit 11. Field values:
 * 0 absent (current coordinate), 1 S,T, 2 S,T,R,Q, 3 constant. Bits 19 and up
 * stay reserved. */
#define MW_PACK_TEX2                11UL
#define MW_PACK_TEX3                13UL
#define MW_PACK_TEX4                15UL
#define MW_PACK_TEX5                17UL

/* State keys 1..56 */
#define MW_DEPTH_TEST               1UL
#define MW_DEPTH_FUNC               2UL
#define MW_DEPTH_MASK               3UL
#define MW_DEPTH_RANGE              4UL
#define MW_BLEND                    5UL
#define MW_BLEND_FACTORS            6UL
#define MW_BLEND_EQUATION           7UL
#define MW_ALPHA_TEST               8UL
#define MW_ALPHA_FUNC               9UL
#define MW_CULL                     10UL
#define MW_CULL_FACE                11UL
#define MW_FRONT_FACE               12UL
#define MW_SCISSOR                  13UL
#define MW_SCISSOR_BOX              14UL
#define MW_COLOR_MASK               15UL
#define MW_POLYGON_OFFSET           17UL
#define MW_OFFSET_FILL              18UL
#define MW_OFFSET_LINE              19UL
#define MW_OFFSET_POINT             20UL
#define MW_LINE_WIDTH               21UL
#define MW_POINT_SIZE               22UL
#define MW_SHADE_MODEL              23UL
#define MW_FOG                      24UL
#define MW_FOG_MODE                 25UL
#define MW_FOG_PARAMS               26UL
#define MW_FOG_COLOR                27UL
#define MW_TEXTURE_STAGE            28UL
#define MW_DRAW_BUFFER              29UL
#define MW_READ_BUFFER              30UL
#define MW_DITHER                   31UL
#define MW_POINT_SMOOTH             32UL
#define MW_VIEWPORT                 33UL
#define MW_Z_OFFSET                 34UL
#define MW_PERSPECTIVE              35UL
#define MW_MODELVIEW                36UL
#define MW_PROJECTION               37UL
/* Key 38 retired */
#define MW_TEXTURE_MATRIX0          39UL
#define MW_TEXTURE_MATRIX1          40UL
#define MW_TEXGEN0                  41UL
#define MW_TEXGEN1                  42UL
/* Key 43 retired */
#define MW_LIGHTING                 44UL
#define MW_LIGHT                    45UL
#define MW_LIGHT_MODEL              46UL
#define MW_MATERIAL                 47UL
#define MW_COLOR_MATERIAL           48UL
#define MW_NORMALIZE                49UL
#define MW_TEXTURE_ENV_COLOR        50UL
#define MW_TEXTURE_COMBINE          51UL /* 17 words */
#define MW_TEXTURE_LOD_BIAS         52UL /* unit, f32 bias */
#define MW_TEXTURE_MATRIX_UNIT      53UL /* unit 0..5, 16 f32 column-major */
#define MW_TEXGEN_UNIT              54UL /* 41 words */
#define MW_LIGHT_MODEL_COLOR_CONTROL 55UL /* GL_SINGLE_COLOR or GL_SEPARATE_SPECULAR_COLOR */
#define MW_TEXCOORD_CURRENT         56UL /* unit 0..5, f32 S,T,R,Q */

/* Synchronous requests */
#define MW_READ_PIXELS              1UL
#define MW_BLIT                     2UL
#define MW_CAPTURE                  3UL
#define MW_PLUGIN_VERSION           4UL
#define MW_BLIT_MAX_RECTS           256UL
/* Feature request: id alone; reply of five big-endian words: feature bits,
 * maximum texture units, maximum cube-map size, maximum anisotropy (f32) and
 * maximum LOD bias (f32). */
#define MW_FEATURES                 5UL
#define MW_FEATURES_REPLY_BYTES     20UL
#define MW_FEATURE_GL13             (1UL << 0)
/* Limits this implementation reports with MW_FEATURE_GL13. */
#define MW_GL13_MAX_UNITS           6UL
#define MW_GL13_MAX_CUBE_SIZE       256UL
#define MW_GL13_MAX_ANISOTROPY      16.0f
#define MW_GL13_MAX_LOD_BIAS        8.0f
/* Ranges the decoder accepts. A peer clamps to the maximum it reports, so
 * these are wider than the reported limits. */
#define MW_GL13_VALID_LOD_BIAS      16.0f
#define MW_GL13_VALID_ANISOTROPY    16.0f
#define MW_GL13_VALID_LEVEL         1000UL

/* GL enumerants of the GL 1.3 texturing words. */
#define MW_GL_TEXTURE_2D            0x0de1UL
#define MW_GL_TEXTURE_CUBE_MAP      0x8513UL
#define MW_GL_COMBINE               0x8570UL
#define MW_GL_COMBINE_RGB           0x8571UL
#define MW_GL_COMBINE_ALPHA         0x8572UL
#define MW_GL_ADD_SIGNED            0x8574UL
#define MW_GL_INTERPOLATE           0x8575UL
#define MW_GL_CONSTANT              0x8576UL
#define MW_GL_PRIMARY_COLOR         0x8577UL
#define MW_GL_PREVIOUS              0x8578UL
#define MW_GL_SUBTRACT              0x84e7UL
#define MW_GL_MODULATE_ADD_ATI      0x8744UL
#define MW_GL_MODULATE_SIGNED_ADD_ATI 0x8745UL
#define MW_GL_MODULATE_SUBTRACT_ATI 0x8746UL
#define MW_GL_DOT3_RGB              0x86aeUL
#define MW_GL_DOT3_RGBA             0x86afUL
#define MW_GL_DOT3_RGB_EXT          0x8740UL
#define MW_GL_DOT3_RGBA_EXT         0x8741UL
#define MW_GL_TEXTURE0              0x84c0UL
#define MW_GL_REPLACE               0x1e01UL
#define MW_GL_MODULATE              0x2100UL
#define MW_GL_ADD                   0x0104UL
#define MW_GL_ZERO                  0UL
#define MW_GL_ONE                   1UL
#define MW_GL_SRC_COLOR             0x0300UL
#define MW_GL_ONE_MINUS_SRC_COLOR   0x0301UL
#define MW_GL_SRC_ALPHA             0x0302UL
#define MW_GL_ONE_MINUS_SRC_ALPHA   0x0303UL
#define MW_GL_CLAMP                 0x2900UL
#define MW_GL_REPEAT                0x2901UL
#define MW_GL_CLAMP_TO_BORDER       0x812dUL
#define MW_GL_CLAMP_TO_EDGE         0x812fUL
#define MW_GL_MIRRORED_REPEAT       0x8370UL
#define MW_GL_TEXTURE_WRAP_S        0x2802UL
#define MW_GL_TEXTURE_WRAP_T        0x2803UL
#define MW_GL_TEXTURE_WRAP_R        0x8072UL
#define MW_GL_TEXTURE_BASE_LEVEL    0x813cUL
#define MW_GL_TEXTURE_MAX_LEVEL     0x813dUL
#define MW_GL_TEXTURE_MIN_LOD       0x813aUL
#define MW_GL_TEXTURE_MAX_LOD       0x813bUL
#define MW_GL_TEXTURE_MAX_ANISOTROPY 0x84feUL
#define MW_GL_EYE_LINEAR            0x2400UL
#define MW_GL_OBJECT_LINEAR         0x2401UL
#define MW_GL_SPHERE_MAP            0x2402UL
#define MW_GL_NORMAL_MAP            0x8511UL
#define MW_GL_REFLECTION_MAP        0x8512UL
#define MW_GL_SINGLE_COLOR          0x81f9UL
#define MW_GL_SEPARATE_SPECULAR_COLOR 0x81faUL

/* Bridge return status codes */
#define MW_STATUS_OK                0x00000000U
#define MW_STATUS_UNAVAILABLE       0xffffffffU
#define MW_STATUS_INVALID           0xfffffffeU
#define MW_STATUS_CAPACITY          0xfffffffdU
#define MW_STATUS_CONTEXT_LOST      0xfffffffcU
#define MW_STATUS_FAILED            0xfffffffbU

/* Big-endian helpers */
static inline uint32_t mw_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static inline void mw_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline uint16_t mw_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void mw_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static inline float mw_bef(const uint8_t *p)
{
    union { uint32_t u; float f; } val;
    val.u = mw_be32(p);
    return val.f;
}

static inline void mw_put_bef(uint8_t *p, float f)
{
    union { uint32_t u; float f; } val;
    val.f = f;
    mw_put_be32(p, val.u);
}

/* Texture unit field of a packed format (units 2..5 map to bit pairs). */
static inline uint32_t mw_packed_extra_field(uint32_t format, uint32_t unit)
{
    return (format >> (MW_PACK_TEX2 + 2U * (unit - 2U))) & 3U;
}

static inline int mw_packed_layout(uint32_t format, uint32_t *constants, uint32_t *vertex_words)
{
    uint32_t position = (format >> MW_PACK_POSITION) & 3U;
    uint32_t color    = (format >> MW_PACK_COLOR) & 3U;
    uint32_t tex0     = (format >> MW_PACK_TEX0) & 3U;
    uint32_t tex1     = (format >> MW_PACK_TEX1) & 3U;
    uint32_t normal   = (format >> MW_PACK_NORMAL) & 1U;
    uint32_t group    = (format >> MW_PACK_GROUP) & 3U;
    uint32_t extra_words = 0U, extra_constants = 0U, unit;

    if ((format >> 19) || position == 3U || color == 3U ||
        tex0 == 3U || tex1 == 3U || group == 3U)
        return 0;

    for (unit = 2U; unit < 6U; ++unit) {
        uint32_t field = mw_packed_extra_field(format, unit);

        extra_words += field == 1U ? 2U : field == 2U ? 4U : 0U;
        extra_constants += field == 3U ? 4U : 0U;
    }

    if (vertex_words)
        *vertex_words = position + 2U +
                        (color == 1U ? 1U : color == 2U ? 4U : 0U) +
                        tex0 * 2U + tex1 * 2U + normal * 3U + extra_words;

    if (constants)
        *constants = (color ? 0U : 4U) +
                     (tex0 ? 0U : 4U) +
                     (tex1 ? 0U : 4U) +
                     (normal ? 0U : 3U) + extra_constants;

    return 1;
}

#endif /* MW_TYPES_H */
