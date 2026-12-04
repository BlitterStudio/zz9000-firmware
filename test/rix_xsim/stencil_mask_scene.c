/*
 * Directed stencil mask scene for tb_zz9k_rasterix.sv (scene ef-stencil-mask).
 *
 * One 64x32 RasterIX EF command stream, written as a single DSE buffer on
 * stdout (one little-endian 32-bit word per line).  It exercises, with no
 * host wait between commands:
 *   - a full-mask clear of the whole stencil buffer, then unaligned,
 *     scissored clears (full, partial and zero masks, empty X and Y scissors)
 *     on a second stencil buffer seeded with an alternating bit pattern;
 *   - stencil-only triangles whose hardware scissor stops at row 9, with
 *     per-bit write masks, a depth-failing pass and a zero write mask;
 *   - writes and clears that share one 64-bit memory beat in sequence, so a
 *     later read must see the earlier write (the write-drain fence).
 * run_stencil_mask.py builds this file against ZZ9000OS/src/rix_cmd.c and
 * rix_setup.c and checks the literal stencil, colour and depth bytes in DDR.
 */
#include <stdio.h>
#include <stdlib.h>
#include "rix_cmd.h"
#include "rix_setup.h"

#define WIDTH 64u
#define HEIGHT 32u
#define COLOR_ADDR 0x00200000u
#define DEPTH_ADDR 0x00220000u
#define STENCIL_ADDR 0x00300000u
#define FULL_STENCIL_ADDR 0x00310000u
#define TEXTURE_ADDR 0x00340000u
#define STENCIL_OP_INVERT 7u
#define STENCIL_OP_INCR 3u
#define STENCIL_SCISSOR (RIX_FEATURE_TMU0 | RIX_FEATURE_STENCIL | RIX_FEATURE_SCISSOR)

static int clear_stencil(RixCmdWriter *w, uint16_t x0, uint16_t y0,
                         uint16_t x1, uint16_t y1, uint32_t mask, uint32_t value)
{
    return rix_cmd_scissor(w, x0, y0, x1, y1) &&
           rix_cmd_register(w, RIX_REG_STENCIL, (mask << 24) | (value << 20)) &&
           rix_cmd_framebuffer(w, RIX_FRAMEBUFFER_MEMSET | RIX_FRAMEBUFFER_STENCIL, WIDTH * HEIGHT);
}

static int draw(RixCmdWriter *w, uint16_t x0, uint16_t x1, uint32_t rgba,
                uint32_t mask, uint32_t ref, uint32_t test_mask, uint32_t func, uint32_t ops)
{
    /* All ten pixels in each of these two bbox rows lie strictly inside the
     * triangle. The separate hardware scissor must keep the writes in row 9. */
    const RixScissor bbox = {8, 8, 18, 10, 1};
    const RixVertex a = {0, 0, 0.5f, 1.0f, rgba, 0, 0, 1},
                    b = {32, 0, 0.5f, 1.0f, rgba, 0, 0, 1},
                    c = {0, 24, 0.5f, 1.0f, rgba, 0, 0, 1};
    RixTriangle desc;
    return rix_cmd_scissor(w, x0, 9, x1, 10) &&
           rix_cmd_register(w, RIX_REG_STENCIL, (mask << 24) | ops |
                            (ref << 7) | (test_mask << 3) | func) &&
           rix_setup_triangle(&desc, &a, &b, &c, &bbox) &&
           rix_cmd_triangle(w, desc.words, RIX_TRIANGLE_WORDS);
}

int main(void)
{
    unsigned char payload[4096];
    RixCmdWriter w;
    RixFragmentState frag = {
        .color_mask_r = 1, .color_mask_g = 1, .color_mask_b = 1, .color_mask_a = 1,
        .src_factor = RIX_BLEND_ONE, .dst_factor = RIX_BLEND_ZERO,
        .depth_mask = 0, .depth_func = RIX_FUNC_NEVER,
    };
    const RixTextureState texture = {
        .width_log2 = 3, .height_log2 = 3, .clamp_s = 1, .clamp_t = 1,
        .pixel_format = RIX_TEXTURE_RGB565,
    };
    /* Match the existing flat-primary EF scene: source 1 stays TEXTURE so
     * the external TMU accepts the fetch even though REPLACE uses source 0. */
    const RixTexEnvState env = {
        .combine_rgb = RIX_TEX_REPLACE, .combine_alpha = RIX_TEX_REPLACE,
        .src_rgb = {RIX_TEXSRC_PRIMARY_COLOR, RIX_TEXSRC_TEXTURE},
        .src_alpha = {RIX_TEXSRC_PRIMARY_COLOR, RIX_TEXSRC_TEXTURE},
        .operand_rgb = {RIX_TEXOP_SRC_COLOR},
    };
    const uint32_t page = TEXTURE_ADDR;

    rix_cmd_init(&w, payload, sizeof payload);
    if (!rix_cmd_resolution(&w, WIDTH, HEIGHT) ||
        !rix_cmd_feature_enable(&w, STENCIL_SCISSOR) ||
        !rix_cmd_buffer_address(&w, RIX_REG_COLOR_BUFFER_ADDR, COLOR_ADDR) ||
        !rix_cmd_buffer_address(&w, RIX_REG_DEPTH_BUFFER_ADDR, DEPTH_ADDR) ||
        !rix_cmd_buffer_address(&w, RIX_REG_STENCIL_BUFFER_ADDR, FULL_STENCIL_ADDR) ||
        !rix_cmd_fragment_state(&w, &frag) ||
        !rix_cmd_texture_state(&w, 0, &texture) ||
        !rix_cmd_tex_env(&w, 0, &env) ||
        !rix_cmd_texture_pages(&w, 0, &page, 1) ||
        /* Full-mask, full-screen and then unaligned scissored clears. */
        !clear_stencil(&w, 0, 0, WIDTH, HEIGHT, 0xf, 9) ||
        !rix_cmd_buffer_address(&w, RIX_REG_STENCIL_BUFFER_ADDR, STENCIL_ADDR) ||
        !clear_stencil(&w, 21, 11, 29, 14, 0xf, 3) ||
        /* Preserve the alternating seed bits. The next clear starts in the
         * last beat written by the first and must preserve its newly set bit. */
        !clear_stencil(&w, 5, 4, 15, 10, 0xa, 8) ||
        !clear_stencil(&w, 9, 9, 14, 10, 3, 1) ||
        /* All following transitions share that beat, with no host waits.
         * NOTEQUAL(D) fails on the new D and flips bits 0 and 2 to make 8. */
        !draw(&w, 10, 14, 0xff0000ffu, 5, 0xd, 0xf, RIX_FUNC_NOTEQUAL, STENCIL_OP_INVERT << 17) ||
        !rix_cmd_feature_enable(&w, STENCIL_SCISSOR | RIX_FEATURE_DEPTH) ||
        /* EQUAL(8), but depth NEVER: flip bit 1 to make A, don't write color. */
        !draw(&w, 11, 14, 0xff00ffffu, 2, 8, 0xf, RIX_FUNC_EQUAL, STENCIL_OP_INVERT << 14)) {
        fputs("could not assemble stencil mask scene\n", stderr);
        return EXIT_FAILURE;
    }
    frag.depth_func = RIX_FUNC_ALWAYS;
    if (!rix_cmd_fragment_state(&w, &frag) ||
        /* EQUAL(A), depth ALWAYS: flip bit 0 to make B, and paint green. */
        !draw(&w, 12, 14, 0x00ff00ffu, 1, 0xa, 0xf, RIX_FUNC_EQUAL, STENCIL_OP_INVERT << 11) ||
        /* Clear reads the new B to make F, then an independent test mask
         * compares only bits 3:1 and paints blue. A zero write mask must
         * suppress all stencil ops, even on unchanged, high-nibble seed lanes. */
        !clear_stencil(&w, 13, 9, 14, 10, 4, 4) ||
        !draw(&w, 13, 17, 0x0000ffffu, 0, 0xe, 0xe, RIX_FUNC_EQUAL,
              (STENCIL_OP_INVERT << 17) | (STENCIL_OP_INVERT << 11)) ||
        /* Zero write mask with a nonempty scissor, then empty X/Y scissors. */
        !clear_stencil(&w, 7, 5, 17, 10, 0, 0xf) ||
        !clear_stencil(&w, 11, 8, 11, 10, 0xf, 2) ||
        !clear_stencil(&w, 10, 9, 14, 9, 4, 4) ||
        /* Six back-to-back triangles over the same pixels with no host wait:
         * each reads the byte the previous one has just incremented, so the
         * stencil writes of one triangle must have drained before the next
         * triangle starts, whatever the phase of a stalled write channel. */
        !draw(&w, 15, 17, 0xffffffffu, 0xf, 0, 0, RIX_FUNC_ALWAYS,
              (STENCIL_OP_INCR << 17) | (STENCIL_OP_INCR << 14) | (STENCIL_OP_INCR << 11)) ||
        !draw(&w, 15, 17, 0xffffffffu, 0xf, 0, 0, RIX_FUNC_ALWAYS,
              (STENCIL_OP_INCR << 17) | (STENCIL_OP_INCR << 14) | (STENCIL_OP_INCR << 11)) ||
        !draw(&w, 15, 17, 0xffffffffu, 0xf, 0, 0, RIX_FUNC_ALWAYS,
              (STENCIL_OP_INCR << 17) | (STENCIL_OP_INCR << 14) | (STENCIL_OP_INCR << 11)) ||
        !draw(&w, 15, 17, 0xffffffffu, 0xf, 0, 0, RIX_FUNC_ALWAYS,
              (STENCIL_OP_INCR << 17) | (STENCIL_OP_INCR << 14) | (STENCIL_OP_INCR << 11)) ||
        !draw(&w, 15, 17, 0xffffffffu, 0xf, 0, 0, RIX_FUNC_ALWAYS,
              (STENCIL_OP_INCR << 17) | (STENCIL_OP_INCR << 14) | (STENCIL_OP_INCR << 11)) ||
        !draw(&w, 15, 17, 0xffffffffu, 0xf, 0, 0, RIX_FUNC_ALWAYS,
              (STENCIL_OP_INCR << 17) | (STENCIL_OP_INCR << 14) | (STENCIL_OP_INCR << 11))) {
        fputs("could not assemble stencil mask scene\n", stderr);
        return EXIT_FAILURE;
    }

    printf("%08x\n00000000\n", 0x90000000u | (unsigned)w.length);
    for (size_t i = 0; i < w.length; i += 4)
        printf("%02x%02x%02x%02x\n", (unsigned)payload[i + 3], (unsigned)payload[i + 2],
               (unsigned)payload[i + 1], (unsigned)payload[i]);
    return EXIT_SUCCESS;
}
