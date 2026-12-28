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
/* --- 30.6 feature opcodes, each sent only after its MW_FEATURE_* bit. --- */
/* ACCUM (ACCUM): op (GL_ACCUM 0x0100, GL_LOAD 0x0101, GL_RETURN 0x0102,
 * GL_MULT 0x0103, GL_ADD 0x0104), f32 value. */
#define MW_ACCUM                    60UL
/* TEXTURE_3D_IMAGE_RAW (TEXTURE_3D): name, level, internal, width, height,
 * depth, format, type, source bytes, source. TEXTURE_3D_SUB_RAW: name, level,
 * x, y, z, width, height, depth, format, type, source bytes, source. Formats,
 * types and internal formats as MW_TEXTURE_IMAGE_RAW. The source is tightly
 * packed (alignment 1, no row or image skips): rows bottom first within each
 * slice, slices in increasing z. Source bytes 0 in an IMAGE record defines
 * storage only; large uploads follow as SUB records banded by slices or rows. */
#define MW_TEXTURE_3D_IMAGE_RAW     61UL
#define MW_TEXTURE_3D_SUB_RAW       62UL
#define MW_TEXTURE_3D_IMAGE_HEADER  36UL
#define MW_TEXTURE_3D_SUB_HEADER    44UL
/* DRAW_IMAGE (DRAW_IMAGE): kind (0 RGBA8, 1 BITMAP, 2 DEPTH), f32 x, f32 y
 * (window position of the image's lower-left corner), f32 z (window depth
 * 0..1), f32 zoom x, f32 zoom y, width, height (1..MW_MAX_DIMENSION),
 * f32 colour RGBA (used by kinds 1 and 2), then the data, rows bottom first:
 * kind 0 width*4 bytes per row (R,G,B,A); kind 1 ceil(width/32) words per
 * row, bit 31 of a row's first word is its leftmost pixel; kind 2 one f32
 * depth per pixel. Image pixel (i,j) covers the window rectangle
 * [x+i*zx, x+(i+1)*zx) x [y+j*zy, y+(j+1)*zy) (negative zoom mirrors);
 * window pixels whose centre lies inside it get a fragment. Applied: scissor,
 * alpha test, stencil, depth test, blending, logic op, colour/depth/stencil
 * write masks. Not applied: texturing, lighting, fog, polygon stipple, clip
 * planes. */
#define MW_DRAW_IMAGE               63UL
#define MW_DRAW_IMAGE_HEADER        48UL
#define MW_DRAW_IMAGE_RGBA8         0UL
#define MW_DRAW_IMAGE_BITMAP        1UL
#define MW_DRAW_IMAGE_DEPTH         2UL

/* --- 31.0 feature opcodes, each sent only after its MW_FEATURE_* bit. --- */
/* TEXTURE_BORDER_COLOR (BORDER_COLOR): the texture's border colour, default
 * (0,0,0,0), used by GL_CLAMP_TO_BORDER. The guest clamps each component to
 * 0..1 before sending. */
#define MW_TEXTURE_BORDER_COLOR 64UL /* BORDER_COLOR: name, f32 R,G,B,A (each 0..1) */
/* RENDERBUFFER (FRAMEBUFFER): name is a nonzero renderbuffer name (its own
 * namespace, not texture names). internal 0 deletes the renderbuffer;
 * otherwise 0x81A5 GL_DEPTH_COMPONENT16, 0x81A6 GL_DEPTH_COMPONENT24,
 * 0x8058 GL_RGBA8 or, with RGB_RENDERBUFFER also granted, 0x8051 GL_RGB8.
 * width and height 1..MW_MAX_DIMENSION. Each definition gives new storage
 * with undefined contents; GL_RGB8 always reads alpha as one. A peer may
 * keep a DEPTH24 renderbuffer at its own depth precision. */
#define MW_RENDERBUFFER         65UL /* FRAMEBUFFER: name, internal, width, height */
/* FRAMEBUFFER (FRAMEBUFFER): 7 words. colour kind 0 = the window (all other
 * words 0), 1 = texture image, 2 = colour renderbuffer; colour name = texture
 * or renderbuffer name; level = 0 (reserved, peers reject nonzero); face = 0
 * for GL_TEXTURE_2D (1..6 for cube faces +X,-X,+Y,-Y,+Z,-Z are reserved,
 * peers reject nonzero); depth name = depth renderbuffer name or 0; width,
 * height = the framebuffer size. The guest sends it only for a complete
 * framebuffer, sends kind 0 when the window becomes the target again, and
 * sends kind 0 before it deletes or redefines an image the current target
 * uses, so a peer never sees a target whose images are missing or of another
 * size. Until the next FRAMEBUFFER: MW_CLEAR, every MW_DRAW_* opcode,
 * MW_DRAW_IMAGE and MW_DRAW_BLENDED draw into the target; MW_READ_PIXELS,
 * MW_TEXTURE_COPY and MW_TEXTURE_CUBE_COPY read from it. Window (0,0) is
 * texel (0,0) of the attached image, lower left, no flip. Without a depth
 * attachment the depth test passes and nothing writes depth; the target has
 * no stencil or accumulation, so the stencil test passes. MW_PRESENT,
 * MW_PRESENT_SPAN, MW_BLIT and MW_CAPTURE always act on the window's buffers.
 * Rendered texels become the texture's content, seen by sampling from the
 * first draw after the next FRAMEBUFFER; the texture keeps its own internal
 * format. */
#define MW_FRAMEBUFFER          66UL /* FRAMEBUFFER: colour kind, colour name, level, face, depth name, width, height */
/* GENERATE_MIPMAP (FRAMEBUFFER): target 0x0DE1 GL_TEXTURE_2D or 0x8513
 * GL_TEXTURE_CUBE_MAP. The peer rebuilds levels 1..log2(max(w,h)) from
 * level 0 (each cube face from its own level 0) with a 2x2 box filter, after
 * any rendering into level 0 has landed. */
#define MW_GENERATE_MIPMAP      67UL /* FRAMEBUFFER: name, target */
/* DRAW_BLENDED (VERTEX_BLEND): three header words, mode, count and flags (as
 * MW_DRAW_LOWERED's, which has a group word that this opcode does not), so the
 * vertices start at payload byte 12. Then count vertices: the MW_DRAW_LOWERED
 * vertex (19 words, 35 with
 * MW_LOWERED_UNITS) followed by 4 f32 weights and 1 word of matrix indices
 * (unit i's index in byte i, unit 0 in the most significant byte), then the
 * edge mask if flagged. Positions and normals are in OBJECT space. The guest
 * resolves GL_WEIGHT_SUM_UNITY_ARB and sends 0 for units beyond the active
 * count. Eye position = sum over active units of w_i * M_i * v; eye normal =
 * sum of w_i * (M_i^-1)^T * n (upper 3x3), then normalize/rescale as usual.
 * M_i = palette matrix index_i with palette set, else MODELVIEW_i (i = 0 is
 * MW_MODELVIEW, 1..3 are MW_BLEND_MODELVIEW). The rest of the pipeline runs
 * in eye space as for any draw; object-linear texgen uses the object
 * position. */
#define MW_DRAW_BLENDED         68UL /* VERTEX_BLEND: mode, count, flags, blended vertices, optional edge mask */
/* Capability-gated direct-card presentation. Its payload is an MW_BLIT
 * request followed by the board-relative destination offset and span bytes,
 * so old v9 implementations reject it and the library keeps BRIDGE_BLIT. */
#define MW_PRESENT_SPAN             51UL
/* In the first payload word, with MW_CAP_PRESENT_SYNC: show the frame for at
 * least one refresh. */
#define MW_PRESENT_SPAN_SYNC        (1UL << 31)
/* In the same word, with MW_CAP_PRESENT_DEFER: the host accepts that the
 * packet's slot is released before its fence, and waits on the fence for the
 * present. */
#define MW_PRESENT_SPAN_DEFER       (1UL << 30)
/* The longest MW_PRESENT_SPAN payload: the MW_BLIT request with all its clip
 * rectangles, the card offset and the span length. */
#define MW_PRESENT_SPAN_MAX_BYTES   (32U + 16U * MW_BLIT_MAX_RECTS)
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
/* Negotiated via MW_CAP_DRAW_RESIDENT_COLORS: XYZ and four f32 of colour. */
#define MW_DRAW_RESIDENT_XYZ_RGBAF  0x009UL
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
    case MW_DRAW_RESIDENT_XYZ_RGBAF:
        *prefix = 60U; *stride = 28U;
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
    return (format == MW_DRAW_RESIDENT_XYZ_N || format == MW_DRAW_RESIDENT_XYZ_ST_N ||
            format == MW_DRAW_RESIDENT_XYZ_RGBAF) ?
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
/* --- 30.6 feature keys, each sent only after its MW_FEATURE_* bit. --- */
#define MW_CLIP_PLANE 57UL        /* 6 words: index 0..5, enabled 0/1, f32 a,b,c,d in EYE space (CLIP_PLANES) */
#define MW_STENCIL_TEST 58UL      /* 1 word: 0/1 (STENCIL) */
#define MW_STENCIL_FUNC 59UL      /* 3 words: func (GL_NEVER..GL_ALWAYS value), ref (i32), value mask (STENCIL) */
#define MW_STENCIL_OP 60UL        /* 3 words: sfail, dpfail, dppass (GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT values) (STENCIL) */
#define MW_STENCIL_WRITEMASK 61UL /* 1 word (STENCIL) */
#define MW_STENCIL_CLEAR 62UL     /* 1 word: clear value (STENCIL) */
#define MW_LOGIC_OP 63UL          /* 2 words: enabled 0/1, opcode GL_CLEAR 0x1500 .. GL_SET 0x150F (LOGIC_OP) */
#define MW_POLYGON_STIPPLE 64UL   /* 33 words: enabled 0/1, then 32 pattern rows (STIPPLE) */
#define MW_ACCUM_CLEAR 65UL       /* 4 words: f32 RGBA clear value (ACCUM) */
#define MW_SHARED_PALETTE 66UL    /* 1 word: GL_SHARED_TEXTURE_PALETTE_EXT enabled 0/1 (PALETTED) */
/* --- 31.0 feature keys, each sent only after its MW_FEATURE_* bit. --- */
/* They apply to MW_DRAW_BLENDED only. Defaults: units 1, palette 0, identity
 * matrices. The guest sends a matrix only when it changes. */
#define MW_VERTEX_BLEND     67UL /* VERTEX_BLEND: 2 words: active units 1..4, palette 0/1 */
#define MW_BLEND_MODELVIEW  68UL /* VERTEX_BLEND: 17 words: index 1..3, 16 f32 column-major */
#define MW_PALETTE_MATRIX   69UL /* VERTEX_BLEND: 17 words: index 0..MW_PALETTE_MATRICES-1, 16 f32 column-major */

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
#define MW_FEATURE_CLIP_PLANES      (1UL << 1)
#define MW_FEATURE_STENCIL          (1UL << 2)
#define MW_FEATURE_LOGIC_OP         (1UL << 3)
#define MW_FEATURE_STIPPLE          (1UL << 4)
#define MW_FEATURE_ACCUM            (1UL << 5)
#define MW_FEATURE_TEXTURE_3D       (1UL << 6)
#define MW_FEATURE_DRAW_IMAGE       (1UL << 7)
#define MW_FEATURE_PALETTED         (1UL << 8)
#define MW_FEATURE_BORDER_COLOR  (1UL << 9)
#define MW_FEATURE_VERTEX_BLEND  (1UL << 10)
#define MW_FEATURE_FRAMEBUFFER   (1UL << 11)
#define MW_FEATURE_RGB_RENDERBUFFER (1UL << 12)
/* Granted when the card can read texture data from card memory: the library
 * may then send MW_TEXTURE_SPAN. */
#define MW_FEATURE_CARD_TEXTURE (1UL << 13)
/* TEXTURE_SPAN: a synchronous request, sent like MW_CAPTURE. It replaces a
 * rectangle of level 0 of a 2D texture with pixels that are already in card
 * memory, as glTexSubImage2D with GL_RGB / GL_UNSIGNED_SHORT_5_6_5 would. The
 * source span's board offset and length travel in op_arg2 and op_arg3. */
#define MW_TEXTURE_SPAN             7UL

/* The library's minigl_wire.h declares the same struct under the same guard. */
#ifndef MW_TEXTURE_SPAN_REQUEST_DEFINED
#define MW_TEXTURE_SPAN_REQUEST_DEFINED
typedef struct MWTextureSpanRequest {        /* 44 bytes, big-endian words */
    uint8_t id[4];       /* MW_TEXTURE_SPAN */
    uint8_t format[4];   /* RGBFTYPE; 10 (R5G6B5, big-endian words) only */
    uint8_t pitch[4];    /* source bytes per row */
    uint8_t src_x[4];    /* first source pixel within a row */
    uint8_t src_y[4];    /* first source row */
    uint8_t name[4];     /* wire texture name */
    uint8_t level[4];    /* 0 */
    uint8_t xoffset[4];
    uint8_t yoffset[4];
    uint8_t width[4];
    uint8_t height[4];
} MWTextureSpanRequest;
#endif
#define MW_VERTEX_UNITS          4UL   /* GL_MAX_VERTEX_UNITS_ARB with VERTEX_BLEND */
#define MW_PALETTE_MATRICES      32UL  /* GL_MAX_PALETTE_MATRICES_ARB with VERTEX_BLEND */
/* LIMITS request is the id alone; the reply is four big-endian words: stencil
 * bits (0, 4 or 8; nonzero exactly when MW_FEATURE_STENCIL is set), user clip
 * planes (0 or 6; 6 exactly when MW_FEATURE_CLIP_PLANES is set), maximum 3D
 * texture size (a power of two from 16 to MW_MAX_DIMENSION, 0 without
 * MW_FEATURE_TEXTURE_3D), accumulation bits per channel (0, or 16 or more
 * when MW_FEATURE_ACCUM is set). A peer that does not know it fails the
 * request and the caller drops bits 1..8. */
#define MW_LIMITS                   6UL
#define MW_LIMITS_REPLY_BYTES       16UL
/* Limits this implementation reports with the 30.6 feature bits: an 8-bit
 * stencil buffer, six planes, 3D textures up to 128 texels on a side (a
 * 128 x 128 x 128 RGBA8 level is 8 MiB of each texture store) and a float
 * accumulation buffer. */
#define MW_LIMIT_STENCIL_BITS       8UL
#define MW_LIMIT_CLIP_PLANES        6UL
#define MW_LIMIT_MAX_3D_SIZE        128UL
#define MW_LIMIT_ACCUM_BITS         32UL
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
#define MW_GL_RGB5_A1               0x8057UL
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
/* GL enumerants of the 30.6 feature words. */
#define MW_GL_TEXTURE_3D            0x806fUL
#define MW_GL_COLOR_TABLE           0x80d0UL
#define MW_GL_SHARED_TEXTURE_PALETTE 0x81fbUL
#define MW_GL_COLOR_INDEX           0x1900UL
#define MW_GL_STENCIL_INDEX         0x1901UL
#define MW_GL_KEEP                  0x1e00UL
#define MW_GL_INCR                  0x1e02UL
#define MW_GL_DECR                  0x1e03UL
#define MW_GL_INVERT                0x150aUL
#define MW_GL_LOGIC_CLEAR           0x1500UL
#define MW_GL_LOGIC_COPY            0x1503UL
#define MW_GL_LOGIC_SET             0x150fUL
#define MW_GL_ACCUM                 0x0100UL
#define MW_GL_LOAD                  0x0101UL
#define MW_GL_RETURN                0x0102UL
#define MW_GL_MULT                  0x0103UL
#define MW_GL_ACCUM_ADD             0x0104UL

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
