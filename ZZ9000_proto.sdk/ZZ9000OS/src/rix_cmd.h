/*
 * RasterIX command encoder for ZZ9000.
 * Derived from RasterIX by ToNi3141; SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef RIX_CMD_H
#define RIX_CMD_H

#include <stddef.h>
#include <stdint.h>

#define RIX_OP_RENDER_CONFIG    0x10000000U
#define RIX_OP_FRAMEBUFFER      0x20000000U
#define RIX_OP_TRIANGLE_STREAM  0x30000000U
#define RIX_OP_FOG_LUT_STREAM   0x40000000U
#define RIX_OP_TEXTURE_STREAM   0x50000000U

#define RIX_REG_FEATURE_ENABLE      0U
#define RIX_REG_CLEAR_COLOR         1U
#define RIX_REG_CLEAR_DEPTH         2U
#define RIX_REG_FRAGMENT_PIPELINE   3U
#define RIX_REG_STENCIL             4U
#define RIX_REG_FOG_COLOR           5U
#define RIX_REG_SCISSOR_START       6U
#define RIX_REG_SCISSOR_END         7U
#define RIX_REG_Y_OFFSET             8U
#define RIX_REG_RESOLUTION           9U
#define RIX_REG_TMU0_TEX_ENV        10U
#define RIX_REG_TMU0_TEX_ENV_COLOR  11U
#define RIX_REG_TMU0_TEXTURE        12U
/* Present only when CSR TEXTURE bit 1 (LOD) is set: an older image has the
 * registers 0 to 18 and the encoder never checks for that. */
#define RIX_REG_TMU0_TEXTURE_LOD    19U
/* Present only when CSR TEXTURE bit 2 (COMBINE) is set. */
#define RIX_REG_TMU0_TEX_ENV_EXT    21U
#define RIX_REG_COLOR_BUFFER_ADDR   16U
#define RIX_REG_DEPTH_BUFFER_ADDR   17U
#define RIX_REG_STENCIL_BUFFER_ADDR 18U

#define RIX_FEATURE_FOG      (1U << 0)
#define RIX_FEATURE_BLEND    (1U << 1)
#define RIX_FEATURE_DEPTH    (1U << 2)
#define RIX_FEATURE_ALPHA    (1U << 3)
#define RIX_FEATURE_STENCIL  (1U << 4)
#define RIX_FEATURE_SCISSOR  (1U << 5)
#define RIX_FEATURE_TMU0     (1U << 6)
#define RIX_FEATURE_LOGIC    (1U << 8)
/* Bits 11:9, the blend equation: only on an image whose CSR TEXTURE word has
 * bit 5 (BLEND_EQUATION). An older image ignores the bits and adds. */
#define RIX_FEATURE_BLEND_EQUATION_SHIFT 9U
#define RIX_FEATURE_BLEND_EQUATION_MASK  (7U << RIX_FEATURE_BLEND_EQUATION_SHIFT)
#define RIX_BLEND_EQUATION_ADD              0U
#define RIX_BLEND_EQUATION_SUBTRACT         1U
#define RIX_BLEND_EQUATION_REVERSE_SUBTRACT 2U
#define RIX_BLEND_EQUATION_MIN              3U
#define RIX_BLEND_EQUATION_MAX              4U

#define RIX_FRAMEBUFFER_COMMIT  (1U << 0)
#define RIX_FRAMEBUFFER_MEMSET  (1U << 1)
#define RIX_FRAMEBUFFER_SWAP    (1U << 2)
#define RIX_FRAMEBUFFER_READ    (1U << 3)
#define RIX_FRAMEBUFFER_COLOR   (1U << 4)
#define RIX_FRAMEBUFFER_DEPTH   (1U << 5)
#define RIX_FRAMEBUFFER_STENCIL (1U << 6)
#define RIX_FRAMEBUFFER_VSYNC   (1U << 7)

#define RIX_STENCIL_BITS         4U
#define RIX_STENCIL_VALUE_MASK   ((1U << RIX_STENCIL_BITS) - 1U)

enum RixCompareFunc {
    RIX_FUNC_ALWAYS, RIX_FUNC_NEVER, RIX_FUNC_LESS, RIX_FUNC_EQUAL,
    RIX_FUNC_LEQUAL, RIX_FUNC_GREATER, RIX_FUNC_NOTEQUAL, RIX_FUNC_GEQUAL
};
enum RixStencilOp {
    RIX_STENCIL_KEEP = 0, RIX_STENCIL_ZERO = 1, RIX_STENCIL_REPLACE = 2,
    RIX_STENCIL_INCR = 3, RIX_STENCIL_INCR_WRAP = 4, RIX_STENCIL_DECR = 5,
    RIX_STENCIL_DECR_WRAP = 6, RIX_STENCIL_INVERT = 7
};
enum RixBlendFactor {
    RIX_BLEND_ZERO, RIX_BLEND_ONE, RIX_BLEND_DST_COLOR, RIX_BLEND_SRC_COLOR,
    RIX_BLEND_ONE_MINUS_DST_COLOR, RIX_BLEND_ONE_MINUS_SRC_COLOR,
    RIX_BLEND_SRC_ALPHA, RIX_BLEND_ONE_MINUS_SRC_ALPHA, RIX_BLEND_DST_ALPHA,
    RIX_BLEND_ONE_MINUS_DST_ALPHA, RIX_BLEND_SRC_ALPHA_SATURATE
};
enum RixTextureFormat { RIX_TEXTURE_RGBA4444, RIX_TEXTURE_RGBA5551, RIX_TEXTURE_RGB565,
                        RIX_TEXTURE_LA88 };
enum RixTexCombine { RIX_TEX_REPLACE, RIX_TEX_MODULATE, RIX_TEX_ADD, RIX_TEX_ADD_SIGNED,
                     RIX_TEX_INTERPOLATE, RIX_TEX_SUBTRACT, RIX_TEX_DOT3_RGB, RIX_TEX_DOT3_RGBA };
enum RixTexSource { RIX_TEXSRC_TEXTURE, RIX_TEXSRC_CONSTANT, RIX_TEXSRC_PRIMARY_COLOR, RIX_TEXSRC_PREVIOUS };
enum RixTexOperand { RIX_TEXOP_SRC_ALPHA, RIX_TEXOP_ONE_MINUS_SRC_ALPHA,
                     RIX_TEXOP_SRC_COLOR, RIX_TEXOP_ONE_MINUS_SRC_COLOR };
enum RixTexAlphaOperand { RIX_TEXAOP_SRC_ALPHA, RIX_TEXAOP_ONE_MINUS_SRC_ALPHA };
/* TEX_ENV_EXT combine3 functions; a nonzero one replaces combine_rgb or
 * combine_alpha. */
enum RixTexCombine3 { RIX_TEX3_NONE, RIX_TEX3_MODULATE_ADD, RIX_TEX3_MODULATE_SIGNED_ADD,
                      RIX_TEX3_MODULATE_SUBTRACT };

typedef struct RixCmdWriter {
    uint8_t *bytes;
    size_t capacity;
    size_t length;
    int failed;
} RixCmdWriter;

typedef struct RixFragmentState {
    uint8_t depth_func, alpha_func, alpha_ref, depth_mask;
    uint8_t color_mask_r, color_mask_g, color_mask_b, color_mask_a;
    uint8_t src_factor, dst_factor, logic_op;
} RixFragmentState;

/* Hardware values: the encoder uses the low RIX_STENCIL_BITS of each byte. */
typedef struct RixStencilState {
    enum RixCompareFunc func;
    enum RixStencilOp fail, zfail, zpass;
    uint8_t read_mask, ref, clear, write_mask;
} RixStencilState;

/* combine3_* and zero_* form the TEX_ENV_EXT register (21), which exists only
 * on an image whose TEXTURE capability reports COMBINE.  A set zero_* makes
 * that argument read zero before its operand. */
typedef struct RixTexEnvState {
    uint8_t combine_rgb, combine_alpha;
    uint8_t src_rgb[3], src_alpha[3];
    uint8_t operand_rgb[3], operand_alpha[3];
    uint8_t shift_rgb, shift_alpha;
    uint8_t combine3_rgb, combine3_alpha;
    uint8_t zero_rgb[3], zero_alpha[3];
} RixTexEnvState;

/* The hardware register word, shared by classic and recorded GL_COMBINE state. */
uint32_t rix_tex_env_word(const RixTexEnvState *state);
/* The TEX_ENV_EXT word of the same state; zero for every classic environment. */
uint32_t rix_tex_env_ext_word(const RixTexEnvState *state);

/* mirror_* and border_* are the TMU0 wrap extension (bits 16-19); they are
 * valid only with the matching clamp unset (mirror) or set (border) and only
 * on an image whose TEXTURE capability reports WRAP. */
typedef struct RixTextureState {
    uint8_t width_log2, height_log2, clamp_s, clamp_t;
    uint8_t mag_linear, min_linear, pixel_format;
    uint8_t mirror_s, mirror_t, border_s, border_t;
} RixTextureState;

/* TMU0 texture LOD register: enable, level clamps (absolute levels) and the
 * bias 2^(exponent) * mantissa / 128 as a mantissa of 128..255 and a signed
 * 6-bit exponent.  `trilinear` (bit 30, only with `enable` and on an image
 * whose TEXTURE capability reports TRILINEAR) mixes the two levels around the
 * biased level by its fraction.  All zero is the state after configuration:
 * the TMU picks levels as it always did. */
typedef struct RixTextureLodState {
    uint8_t enable, min_level, max_level, mantissa;
    int8_t exponent;
    uint8_t trilinear;
} RixTextureLodState;

uint32_t rix_texture_lod_word(const RixTextureLodState *state);

void rix_cmd_init(RixCmdWriter *writer, void *bytes, size_t capacity);
size_t rix_cmd_words(const RixCmdWriter *writer);
int rix_cmd_word(RixCmdWriter *writer, uint32_t word);
int rix_cmd_register(RixCmdWriter *writer, uint8_t reg, uint32_t value);
int rix_cmd_feature_enable(RixCmdWriter *writer, uint32_t flags);
int rix_cmd_clear_color(RixCmdWriter *writer, uint32_t rgba);
int rix_cmd_clear_depth(RixCmdWriter *writer, uint16_t depth);
int rix_cmd_fragment_state(RixCmdWriter *writer, const RixFragmentState *state);
int rix_cmd_stencil_state(RixCmdWriter *writer, const RixStencilState *state);
int rix_cmd_fog_color(RixCmdWriter *writer, uint32_t rgba);
int rix_cmd_scissor(RixCmdWriter *writer, uint16_t start_x, uint16_t start_y,
                    uint16_t end_x, uint16_t end_y);
int rix_cmd_y_offset(RixCmdWriter *writer, uint16_t y);
int rix_cmd_resolution(RixCmdWriter *writer, uint16_t width, uint16_t height);
int rix_cmd_tex_env(RixCmdWriter *writer, uint8_t tmu, const RixTexEnvState *state);
int rix_cmd_tex_env_color(RixCmdWriter *writer, uint8_t tmu, uint32_t rgba);
int rix_cmd_texture_state(RixCmdWriter *writer, uint8_t tmu, const RixTextureState *state);
int rix_cmd_texture_lod(RixCmdWriter *writer, uint8_t tmu, const RixTextureLodState *state);
int rix_cmd_tex_env_ext(RixCmdWriter *writer, uint8_t tmu, uint32_t word);
int rix_cmd_buffer_address(RixCmdWriter *writer, uint8_t reg, uint32_t address);
int rix_cmd_framebuffer(RixCmdWriter *writer, uint32_t flags, uint32_t pixels);
int rix_cmd_triangle(RixCmdWriter *writer, const uint32_t *words, size_t count);
/* `triangles` back-to-back descriptors of `count` words each, every one
 * preceded by its own stream header: the same bytes as that many
 * rix_cmd_triangle calls, with a single capacity check. */
int rix_cmd_triangles(RixCmdWriter *writer, const uint32_t *words, size_t count,
                      size_t triangles);
int rix_cmd_texture_pages(RixCmdWriter *writer, uint8_t tmu, const uint32_t *pages, size_t count);
int rix_cmd_fog_lut(RixCmdWriter *writer, const float fog[33]);

#endif
