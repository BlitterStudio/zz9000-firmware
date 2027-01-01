/*
 * Unit and integration tests for wire-v9 to RasterIX mapper and fallback dispatch.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mw_host.h"
#include "mw_types.h"
#include "mw_service.h"
#include "mw_ctx.h"
#include "minigl_raster.h"
#include "minigl_rix_backend.h"
#include "rix_cmd.h"
#include "rix_texture.h"
#include "minigl_platform.h"
extern void (*g_rix_test_log)(const char *fmt, ...);
#include <stdarg.h>
static void test_log_wrapper(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

#define WIDTH 64U
#define HEIGHT 48U

/* Mock platform for capture & hardware path routing */
struct mock_platform {
    uint32_t csr[32];
    uint32_t fifo[6];
    uint32_t packet[RIX_DRV_FIFO_MAX_PACKET_WORDS + 2U];
    unsigned packet_words;
    uint32_t committed[8][RIX_DRV_FIFO_MAX_PACKET_WORDS + 2U];
    unsigned committed_words[8];
    uint32_t color_address;
    uint32_t clear_color;
    uint8_t cmd_buf[2][64 * 1024];
    uint8_t white_tex[MINIGL_RIX_WHITE_TEXTURE_BYTES];
    uint8_t tex_pool[MINIGL_RIX_TEXTURE_POOL_BYTES];
    unsigned csr_reads;
    unsigned submissions;
    unsigned cache_cleans;
    unsigned clean_bytes;
    int complete_submissions;
};
static struct mock_platform s_mock;
/* Cache cleans of RasterIX texture memory. */
static unsigned s_tex_cleans;
static size_t s_tex_clean_bytes;


static uint32_t mock_csr_read(void *ctx, uint32_t offset)
{
    struct mock_platform *p = (struct mock_platform *)ctx;
    ++p->csr_reads;
    if (offset / 4U < sizeof(p->csr) / sizeof(p->csr[0]))
        return p->csr[offset / 4U];
    return 0U;
}

static void mock_csr_write(void *ctx, uint32_t offset, uint32_t value)
{
    struct mock_platform *p = (struct mock_platform *)ctx;
    if (offset / 4U < sizeof(p->csr) / sizeof(p->csr[0]))
        p->csr[offset / 4U] = value;
}

static uint16_t mock_fence_color(uint32_t rgba)
{
    return (uint16_t)((((rgba >> 27U) & 0x1fU) << 11U) |
                      (((rgba >> 18U) & 0x3fU) << 5U) | ((rgba >> 11U) & 0x1fU));
}

/* Pixel coverage of every triangle RasterIX would draw while capture is on,
 * from the descriptor's edge equations (as test_watertight_tessellation).
 * RasterIX rows count up from the bottom (the backend sends height - y), so
 * row r lands in memory row height - 1 - r. */
static int s_capture_coverage;
static int s_capture_tex_env;
static unsigned s_tex_env_count;
static unsigned s_tex_clamped_draws;
/* Fog tables, fog colour writes and feature words with the fog bit the mock
 * has seen. */
static unsigned s_fog_lut_count, s_fog_color_count, s_fog_feature_count;
static uint32_t s_tex_env_words[2];
static int s_capture_texture_words;
static unsigned s_texture_word_count;
static uint32_t s_texture_words[8];
static uint32_t s_page_words[8];
static unsigned s_page_word_count;
static unsigned s_lod_word_count;
static uint32_t s_lod_words[8];
/* TEX_ENV and TEX_ENV_EXT words sent while texture words are captured. */
static unsigned s_env_word_count;
static uint32_t s_env_words[8];
static unsigned s_ext_word_count;
static uint32_t s_ext_words[8];
/* S/Q and T/Q of each triangle descriptor sent while texture words are
 * captured: the texture coordinate at the descriptor's origin of a triangle
 * whose vertices all carry one coordinate. */
static unsigned s_descriptor_count;
/* The largest plane magnitude and coordinate in repeats of each descriptor,
 * see mock_texture_plane_extents, and its Q. */
static float s_descriptor_plane_extent[256];
static float s_descriptor_repeat_extent[256];
static float s_descriptor_plane_q[256];
static float s_descriptor_step_s[256];
static float s_descriptor_red[256];
static uint32_t s_descriptor_color_gradient[256];
static float s_descriptor_ratio[256][2];
static uint8_t s_coverage[HEIGHT][WIDTH];

static void mock_cover_triangle(const uint32_t *words)
{
    int32_t bx = (int32_t)(words[RIX_WORD_BB_START] & 0xffffU);
    int32_t by = (int32_t)(words[RIX_WORD_BB_START] >> 16);
    int32_t ex = (int32_t)(words[RIX_WORD_BB_END] & 0xffffU);
    int32_t ey = (int32_t)(words[RIX_WORD_BB_END] >> 16);
    int32_t x, y;
    unsigned e;

    for (y = by; y < ey; ++y) {
        for (x = bx; x < ex; ++x) {
            int inside = 1;

            for (e = 0U; e < 3U && inside; ++e) {
                int32_t wx = (int32_t)words[RIX_WORD_W_X + e];
                int32_t wy = (int32_t)words[RIX_WORD_W_Y + e];
                int32_t val = (int32_t)words[RIX_WORD_W_INIT + e] +
                              wx * (x - bx) + wy * (y - by);
                int inc = (wx > 0) || (wx == 0 && wy > 0);

                inside = !((uint32_t)val >> 31) && ((val != 0) || inc);
            }
            if (inside && x >= 0 && y >= 0 && x < (int32_t)WIDTH && y < (int32_t)HEIGHT)
                ++s_coverage[HEIGHT - 1U - (uint32_t)y][x];
        }
    }
}

/* The largest |S| or |T| of a descriptor's texture planes, and the largest
 * |S / Q| or |T / Q| (the coordinate in repeats), over the pixels it covers and
 * the diagonal neighbour of each, which the mip level step reads. */
static void mock_texture_plane_extents(const uint32_t *words, float *plane, float *ratio)
{
    int32_t bx = (int32_t)(words[RIX_WORD_BB_START] & 0xffffU);
    int32_t by = (int32_t)(words[RIX_WORD_BB_START] >> 16);
    int32_t ex = (int32_t)(words[RIX_WORD_BB_END] & 0xffffU);
    int32_t ey = (int32_t)(words[RIX_WORD_BB_END] >> 16);
    float value[3], gx[3], gy[3];
    int32_t x, y;
    unsigned e, i;

    for (i = 0U; i < 3U; ++i) {
        memcpy(&value[i], &words[RIX_WORD_TEXTURE + i], sizeof(float));
        memcpy(&gx[i], &words[RIX_WORD_TEXTURE_X + i], sizeof(float));
        memcpy(&gy[i], &words[RIX_WORD_TEXTURE_Y + i], sizeof(float));
    }
    *plane = 0.0f;
    *ratio = 0.0f;
    for (y = by; y < ey; ++y) {
        for (x = bx; x < ex; ++x) {
            int inside = 1;

            for (e = 0U; e < 3U && inside; ++e) {
                int32_t wx = (int32_t)words[RIX_WORD_W_X + e];
                int32_t wy = (int32_t)words[RIX_WORD_W_Y + e];
                int32_t val = (int32_t)words[RIX_WORD_W_INIT + e] +
                              wx * (x - bx) + wy * (y - by);
                int inc = (wx > 0) || (wx == 0 && wy > 0);

                inside = !((uint32_t)val >> 31) && ((val != 0) || inc);
            }
            if (!inside)
                continue;
            for (i = 0U; i < 2U; ++i) {
                unsigned neighbour;

                for (neighbour = 0U; neighbour < 2U; ++neighbour) {
                    float dx = (float)(x - bx + (int32_t)neighbour);
                    float dy = (float)(y - by + (int32_t)neighbour);
                    float a = value[i] + gx[i] * dx + gy[i] * dy;
                    float q = value[2] + gx[2] * dx + gy[2] * dy;

                    if (fabsf(a) > *plane)
                        *plane = fabsf(a);
                    if (fabsf(a / q) > *ratio)
                        *ratio = fabsf(a / q);
                }
            }
        }
    }
}

static void mock_render_packet(struct mock_platform *p)
{
    unsigned index;

    for (index = 2U; index < p->packet_words; ++index) {
        uint32_t command = p->packet[index];

        if ((command & 0xf0000000U) == RIX_OP_TRIANGLE_STREAM) {
            uint32_t words = (command & 0x3ffU) / 4U;

            assert(index + words < p->packet_words);
            if (s_capture_coverage) {
                assert(words >= RIX_TRIANGLE_WORDS);
                mock_cover_triangle(&p->packet[index + 1U]);
            }
            if (s_capture_tex_env) {
                uint32_t offset;

                for (offset = 0U; offset < words; offset += RIX_TRIANGLE_WORDS) {
                    const uint32_t *descriptor = &p->packet[index + 1U + offset];
                    float s, q;

                    memcpy(&s, &descriptor[RIX_WORD_TEXTURE], sizeof(s));
                    memcpy(&q, &descriptor[RIX_WORD_TEXTURE + 2U], sizeof(q));
                    /* The descriptor keeps S/Q at five, so clamp selects the
                     * right texel. Legacy tile subtraction would select left. */
                    if (s > 4.99f * q && s < 5.01f * q)
                        ++s_tex_clamped_draws;
                }
            }
            if (s_capture_texture_words) {
                uint32_t offset;

                for (offset = 0U; offset < words; offset += RIX_TRIANGLE_WORDS) {
                    const uint32_t *descriptor = &p->packet[index + 1U + offset];
                    float s, t, q;

                    memcpy(&s, &descriptor[RIX_WORD_TEXTURE], sizeof(s));
                    memcpy(&t, &descriptor[RIX_WORD_TEXTURE + 1U], sizeof(t));
                    memcpy(&q, &descriptor[RIX_WORD_TEXTURE + 2U], sizeof(q));
                    if (s_descriptor_count <
                        sizeof(s_descriptor_ratio) / sizeof(s_descriptor_ratio[0])) {
                        s_descriptor_ratio[s_descriptor_count][0] = s / q;
                        s_descriptor_ratio[s_descriptor_count][1] = t / q;
                        mock_texture_plane_extents(descriptor,
                                                   &s_descriptor_plane_extent[s_descriptor_count],
                                                   &s_descriptor_repeat_extent[s_descriptor_count]);
                        s_descriptor_plane_q[s_descriptor_count] = q;
                        {
                            float sx;

                            memcpy(&sx, &descriptor[RIX_WORD_TEXTURE_X], sizeof(sx));
                            s_descriptor_step_s[s_descriptor_count] = sx / q;
                        }
                        {
                            unsigned k;
                            uint32_t gradient = 0U;

                            memcpy(&s_descriptor_red[s_descriptor_count],
                                   &descriptor[RIX_WORD_COLOR], sizeof(float));
                            for (k = 0U; k < 4U; ++k)
                                gradient |= (descriptor[RIX_WORD_COLOR_X + k] |
                                             descriptor[RIX_WORD_COLOR_Y + k]) & 0x7fffffffU;
                            s_descriptor_color_gradient[s_descriptor_count] = gradient;
                        }
                    }
                    ++s_descriptor_count;
                }
            }
            index += words;
            continue;
        }
        if ((command & 0xf0000000U) == RIX_OP_FOG_LUT_STREAM) {
            assert(index + 64U < p->packet_words);
            ++s_fog_lut_count;
            index += 64U;
            continue;
        }
        if ((command & 0xf0000000U) == 0x50000000U) {
            unsigned pages = command & 0x7ffffU;

            if (s_capture_texture_words && pages > 0U && index + 1U < p->packet_words) {
                if (s_page_word_count < sizeof(s_page_words) / sizeof(s_page_words[0]))
                    s_page_words[s_page_word_count] = p->packet[index + 1U];
                ++s_page_word_count;
            }
            index += pages;
            continue;
        }
        if ((command & 0xf0000000U) == RIX_OP_RENDER_CONFIG) {
            assert(index + 1U < p->packet_words);
            if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_FOG_COLOR))
                ++s_fog_color_count;
            else if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_FEATURE_ENABLE) &&
                     (p->packet[index + 1U] & RIX_FEATURE_FOG) != 0U)
                ++s_fog_feature_count;
            if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_COLOR_BUFFER_ADDR))
                p->color_address = p->packet[index + 1U];
            else if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_CLEAR_COLOR))
                p->clear_color = mock_fence_color(p->packet[index + 1U]);
            else if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEXTURE) &&
                     s_capture_texture_words) {
                if (s_texture_word_count <
                    sizeof(s_texture_words) / sizeof(s_texture_words[0]))
                    s_texture_words[s_texture_word_count] = p->packet[index + 1U];
                ++s_texture_word_count;
            } else if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEXTURE_LOD) &&
                       s_capture_texture_words) {
                assert(s_lod_word_count < sizeof(s_lod_words) / sizeof(s_lod_words[0]));
                s_lod_words[s_lod_word_count++] = p->packet[index + 1U];
            } else if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEX_ENV_EXT) &&
                       s_capture_texture_words) {
                if (s_ext_word_count < sizeof(s_ext_words) / sizeof(s_ext_words[0]))
                    s_ext_words[s_ext_word_count] = p->packet[index + 1U];
                ++s_ext_word_count;
            } else if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEX_ENV)) {
                if (s_capture_tex_env) {
                    assert(s_tex_env_count < sizeof(s_tex_env_words) / sizeof(s_tex_env_words[0]));
                    s_tex_env_words[s_tex_env_count++] = p->packet[index + 1U];
                }
                if (s_capture_texture_words) {
                    if (s_env_word_count < sizeof(s_env_words) / sizeof(s_env_words[0]))
                        s_env_words[s_env_word_count] = p->packet[index + 1U];
                    ++s_env_word_count;
                }
            }
            ++index;
        } else if ((command & 0xf0000000U) == RIX_OP_FRAMEBUFFER &&
                   (command & 0xffU) == (RIX_FRAMEBUFFER_MEMSET |
                                         RIX_FRAMEBUFFER_COLOR) &&
                   ((command >> 8U) & 0xfffffU) == 1U && p->complete_submissions) {
            if (p->color_address == 0x100000U + sizeof(p->cmd_buf[0]) -
                                    MINIGL_RIX_TEXTURE_PAGE_BYTES)
                *(uint16_t *)(p->cmd_buf[0] + sizeof(p->cmd_buf[0]) -
                              MINIGL_RIX_TEXTURE_PAGE_BYTES) = p->clear_color;
            else if (p->color_address == 0x110000U + sizeof(p->cmd_buf[1]) -
                                         MINIGL_RIX_TEXTURE_PAGE_BYTES)
                *(uint16_t *)(p->cmd_buf[1] + sizeof(p->cmd_buf[1]) -
                              MINIGL_RIX_TEXTURE_PAGE_BYTES) = p->clear_color;
        }
    }
}

static uint32_t mock_fifo_read(void *ctx, uint32_t offset)
{
    return ((struct mock_platform *)ctx)->fifo[offset / 4U];
}

/* A test that needs every submitted command, however many packets they fill,
 * takes the payload words of each committed packet here instead of the
 * bounded committed[] copy. */
static void (*s_packet_hook)(const uint32_t *words, unsigned count);

static void mock_fifo_write(void *ctx, uint32_t offset, uint32_t value)
{
    struct mock_platform *p = (struct mock_platform *)ctx;

    if (offset != RIX_DRV_FIFO_TDFD)
        p->fifo[offset / 4U] = value;
    if (offset == RIX_DRV_FIFO_TDFR) {
        p->packet_words = 0U;
    } else if (offset == RIX_DRV_FIFO_TDFD) {
        assert(p->packet_words < RIX_DRV_FIFO_MAX_PACKET_WORDS + 2U);
        p->packet[p->packet_words++] = value;
    } else if (offset == RIX_DRV_FIFO_TLF) {
        assert(value == p->packet_words * sizeof(p->packet[0]));
        assert(p->packet_words >= 2U);
        assert(p->packet[0] == (0x90000000U |
                                ((p->packet_words - 2U) * sizeof(uint32_t))));
        assert(p->packet[1] == 0U);
        if (s_packet_hook != NULL) {
            s_packet_hook(&p->packet[2], p->packet_words - 2U);
        } else if (p->submissions < sizeof(p->committed_words) / sizeof(p->committed_words[0])) {
            p->committed_words[p->submissions] = p->packet_words;
            memcpy(p->committed[p->submissions], p->packet,
                   p->packet_words * sizeof(p->packet[0]));
        }
        mock_render_packet(p);
        ++p->submissions;
        p->packet_words = 0U;
    }
}

static void mock_cache_noop(void *ctx, uintptr_t addr, size_t bytes)
{
    struct mock_platform *p = (struct mock_platform *)ctx;

    if (addr >= (uintptr_t)p->tex_pool && addr < (uintptr_t)p->tex_pool + sizeof(p->tex_pool)) {
        ++s_tex_cleans;
        s_tex_clean_bytes += bytes;
    }
    p->clean_bytes += (unsigned)bytes;
    ++p->cache_cleans;
}

static void setup_mock_platform(struct mock_platform *p, MiniGLRixPlatform *out)
{
    memset(p, 0, sizeof(*p));
    memset(out, 0, sizeof(*out));
    p->complete_submissions = 1;
    p->csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    p->csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    p->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    p->fifo[RIX_DRV_FIFO_TDFV / 4U] = RIX_DRV_FIFO_LEGACY_VACANCY;
    out->context = p;
    out->csr_read = mock_csr_read;
    out->csr_write = mock_csr_write;
    out->fifo_read = mock_fifo_read;
    out->fifo_write = mock_fifo_write;
    out->cache_clean = mock_cache_noop;
    out->cache_invalidate = mock_cache_noop;
    out->command_buffer[0] = p->cmd_buf[0];
    out->command_buffer[1] = p->cmd_buf[1];
    out->command_address[0] = 0x100000;
    out->command_address[1] = 0x110000;
    out->command_capacity = sizeof(p->cmd_buf[0]);
    out->white_texture = p->white_tex;
    out->white_texture_address = 0x200000;
    out->white_texture_bytes = sizeof(p->white_tex);
    out->texture_memory = p->tex_pool;
    out->texture_address = 0x300000;
    out->texture_bytes = sizeof(p->tex_pool);
}

static void test_platform_probe_guard(void)
{
    MiniGLRixPlatform platform;

    setup_mock_platform(&s_mock, &platform);
    s_mock.csr[RIX_DRV_CSR_IDENTITY / 4U] = 0U;
    assert(!minigl_rix_backend_probe_platform(&platform));
    assert(s_mock.csr_reads == 1U);

    setup_mock_platform(&s_mock, &platform);
    s_mock.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE + 0x00010000U;
    assert(!minigl_rix_backend_probe_platform(&platform));
    assert(s_mock.csr_reads == 2U);

    setup_mock_platform(&s_mock, &platform);
    assert(minigl_rix_backend_probe_platform(&platform));
    assert(s_mock.csr_reads == 2U);
    printf("PASS: test_platform_probe_guard\n");
}

static void test_fifo_depth_packet_boundaries(void)
{
    MiniGLRixPlatform platform;
    MiniGLRixBackend backend;
    static uint32_t commands[RIX_DRV_FIFO_MAX_PACKET_WORDS + 7U];
    unsigned index;

    for (index = 0U; index < sizeof(commands) / sizeof(commands[0]); ++index)
        commands[index] = index;

    setup_mock_platform(&s_mock, &platform);
    minigl_rix_backend_init(&backend, &platform);
    assert(backend.available);
    assert(backend.driver.packet_words == RIX_DRV_FIFO_PACKET_WORDS);
    assert(rix_drv_submit(&backend.driver, commands, 0U, 300U, 0U) == RIX_DRV_OK);
    assert(s_mock.submissions == 2U);
    assert(s_mock.committed_words[0] == 250U);
    assert(s_mock.committed_words[1] == 54U);
    assert(memcmp(&s_mock.committed[0][2], commands, 248U * sizeof(*commands)) == 0);
    assert(memcmp(&s_mock.committed[1][2], commands + 248U,
                  52U * sizeof(*commands)) == 0);

    setup_mock_platform(&s_mock, &platform);
    s_mock.fifo[RIX_DRV_FIFO_TDFV / 4U] = 4092U;
    minigl_rix_backend_init(&backend, &platform);
    assert(backend.available);
    assert(backend.driver.packet_words == RIX_DRV_FIFO_MAX_PACKET_WORDS);
    assert(rix_drv_submit(&backend.driver, commands, 0U,
                          (uint32_t)(sizeof(commands) / sizeof(commands[0])),
                          0U) == RIX_DRV_OK);
    assert(s_mock.submissions == 2U);
    assert(s_mock.committed_words[0] == RIX_DRV_FIFO_MAX_PACKET_WORDS + 2U);
    assert(s_mock.committed_words[1] == 9U);
    assert(memcmp(&s_mock.committed[0][2], commands,
                  RIX_DRV_FIFO_MAX_PACKET_WORDS * sizeof(*commands)) == 0);
    assert(memcmp(&s_mock.committed[1][2],
                  commands + RIX_DRV_FIFO_MAX_PACKET_WORDS,
                  7U * sizeof(*commands)) == 0);
    printf("PASS: test_fifo_depth_packet_boundaries\n");
}
/* The per-draw fallback evaluation must stay silent: on CPU-only builds it
 * runs for every software draw and a log line there floods the UART. */
static unsigned s_eval_log_lines;
static void counting_log(const char *fmt, ...)
{
    (void)fmt;
    ++s_eval_log_lines;
}

static void test_eval_fallback_is_silent(void)
{
    g_rix_test_log = counting_log;
    s_eval_log_lines = 0U;
    assert(minigl_rix_backend_eval_fallback(NULL) ==
           ZZ9K_MGL_FALLBACK_BACKEND_DISABLED_OR_ABSENT);
    {
        static MiniGLRixBackend disabled;

        memset(&disabled, 0, sizeof(disabled));
        assert(minigl_rix_backend_eval_fallback(&disabled) ==
               ZZ9K_MGL_FALLBACK_BACKEND_DISABLED_OR_ABSENT);
    }
    assert(s_eval_log_lines == 0U);
    g_rix_test_log = test_log_wrapper;
    printf("PASS: test_eval_fallback_is_silent\n");
}


/* 1. Direct state mapper test */
static void test_state_mapper_fallback_rules(void)
{
    MiniGLRixBackend backend;
    MiniGLRixPlatform platform;
    ZZ9KMiniGLPacketSetState state;
    uint32_t unit0_reason;

    setup_mock_platform(&s_mock, &platform);
    minigl_rix_backend_init(&backend, &platform);
    assert(minigl_rix_backend_available(&backend));

    memset(&state, 0, sizeof(state));
    state.depth_bits = 24U;
    state.blend_equation = 0x8006U; /* GL_FUNC_ADD */
    state.depth_func = 0x0201U; /* GL_LESS */
    state.alpha_func = 0x0207U; /* GL_ALWAYS */
    state.blend_src = 0x0302U;  /* GL_SRC_ALPHA */
    state.blend_dst = 0x0303U;  /* GL_ONE_MINUS_SRC_ALPHA */

    /* Baseline valid state */
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* 1a. Forced CPU */
    state.reserved = ZZ9K_MGL_STATE_FLAG_FORCE_CPU;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_FORCED_CPU);
    state.reserved = 0U;

    /* 1b. Z16 backend accepts MiniGL's 24/32-bit requests. */
    state.depth_bits = 32U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.depth_bits = 16U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.depth_bits = 24U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* 1c. Fog: RasterIX fogs a perspective or orthographic projection with a
     * mode GL has.  Without a projection the backend knows of (as after a
     * reset) the CPU keeps the draw. */
    {
        float modelview[16] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
        /* glFrustum / gluPerspective with near 1 and far 100. */
        float perspective[16] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                  0.0f, 0.0f, -101.0f / 99.0f, -1.0f,
                                  0.0f, 0.0f, -200.0f / 99.0f, 0.0f };
        float ortho[16] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                            0.0f, 0.0f, -0.02f, 0.0f, 0.0f, 0.0f, -1.0f, 1.0f };

        state.enabled_flags |= ZZ9K_MGL_STATE_FOG;
        state.fog_mode = 0x0800U; /* GL_EXP */
        state.fog_density = 0.5f;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_FOG);
        minigl_rix_backend_set_projection(&backend, modelview, ortho);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        minigl_rix_backend_set_projection(&backend, modelview, perspective);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        state.fog_mode = 0x2601U; /* GL_LINEAR */
        state.fog_start = 2.0f;
        state.fog_end = 50.0f;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        state.fog_mode = 0U;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_FOG);
        state.fog_mode = 0x0800U;
        /* Fog on the lightmap path is two passes: the CPU.  Unit 1 alone is
         * one pass on TMU0, judged as unit 0 alone. */
        state.enabled_flags |= ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_FOG);
        state.enabled_flags &= ~ZZ9K_MGL_STATE_TEXTURE_2D_1;
        minigl_rix_backend_set_state(&backend, &state);
        unit0_reason = minigl_rix_backend_eval_fallback(&backend);
        assert(unit0_reason != ZZ9K_MGL_FALLBACK_FOG);
        state.enabled_flags ^= ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) == unit0_reason);
        state.enabled_flags &= ~(ZZ9K_MGL_STATE_FOG | ZZ9K_MGL_STATE_TEXTURE_2D_1);
        minigl_rix_backend_set_projection(&backend, modelview, ortho);
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        minigl_rix_backend_set_projection(&backend, NULL, NULL);
    }

    /* 1d. Multitexture: both units need the lightmap path's depth test;
     * unit 1 alone draws on TMU0. */
    state.enabled_flags |= ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
    state.enabled_flags &= ~ZZ9K_MGL_STATE_TEXTURE_2D_1;
    minigl_rix_backend_set_state(&backend, &state);
    unit0_reason = minigl_rix_backend_eval_fallback(&backend);
    assert(unit0_reason != ZZ9K_MGL_FALLBACK_MULTITEXTURE);
    state.enabled_flags ^= ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == unit0_reason);
    state.enabled_flags &= ~ZZ9K_MGL_STATE_TEXTURE_2D_1;

    /* 1e. Polygon offset: filled triangles take the bias on RasterIX, and
     * offset values without the enable change nothing. */
    state.enabled_flags |= ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL;
    state.polygon_offset_factor = 1.0f;
    state.polygon_offset_units = 1.0f;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.enabled_flags &= ~ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.polygon_offset_factor = 0.0f;
    state.polygon_offset_units = 0.0f;

    /* 1f. Polygon mode */
    state.polygon_mode = 0x1b01U; /* GL_LINE */
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_POLYGON_MODE);
    state.polygon_mode = 0U;

    /* 1g. Blend equation: GL_MIN while blending, on an image without the
     * BLEND_EQUATION capability; without blending it does not apply. */
    state.blend_equation = 0x8007U; /* GL_MIN */
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.enabled_flags |= ZZ9K_MGL_STATE_BLEND;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_BLEND_EQUATION);
    state.enabled_flags &= ~ZZ9K_MGL_STATE_BLEND;
    state.blend_equation = 0x8006U; /* GL_FUNC_ADD */

    /* 1h. Verify all fallback strings */
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_NONE), "none") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_DEPTH_BITS), "depth bits") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_FOG), "fog") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_MULTITEXTURE), "multitexture") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_POLYGON_OFFSET), "polygon offset") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_POLYGON_MODE), "polygon mode") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_BLEND_EQUATION), "blend equation") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_TEXTURE_FILTER), "texture filter") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_RESIDENCY_EXHAUSTED), "residency exhausted") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_TEXTURE_NO_LEVEL0), "texture without level 0") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_BACKEND_DISABLED_OR_ABSENT), "backend disabled/absent") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_FORCED_CPU), "forced CPU") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_DRAW_REJECTED), "draw rejected") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_GL13_TEXTURE), "gl13 texturing") == 0);

    /* 1i. GL 1.3 texturing state is CPU only, for every flag but the secondary
     * colour, which RasterIX adds in a second pass (see 1j). */
    {
        const uint32_t flags[] = {
            ZZ9K_MGL_GL13_UNITS, ZZ9K_MGL_GL13_COMBINE, ZZ9K_MGL_GL13_CUBE,
            ZZ9K_MGL_GL13_TEXGEN, ZZ9K_MGL_GL13_LOD_BIAS
        };
        size_t k;

        for (k = 0U; k < sizeof(flags) / sizeof(flags[0]); ++k) {
            state.gl13_flags = flags[k];
            minigl_rix_backend_set_state(&backend, &state);
            assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
        }
        state.gl13_flags = 0U;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    }

    /* 1j. The secondary colour: a state RasterIX draws in two passes, and the
     * states that stay on the CPU, each for the reason it has without it or
     * for gl13 texturing. */
    {
        const struct {
            uint32_t gl13, enabled;
            uint16_t depth_func;
            uint32_t reason;
        } cases[] = {
            { ZZ9K_MGL_GL13_SECONDARY, 0U, 0U, ZZ9K_MGL_FALLBACK_NONE },
            /* Every depth function, with writes on or off: both passes test
             * the same stored depth. */
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE,
              0x0203U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE,
              0x0206U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE,
              0x0202U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE,
              0x0207U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE,
              0x0201U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE,
              0x0204U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE,
              0x0205U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE,
              0x0200U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST, 0x0201U,
              ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_CULL_FACE,
              0U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_BLEND, 0U, ZZ9K_MGL_FALLBACK_GL13_TEXTURE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_ALPHA_TEST, 0U, ZZ9K_MGL_FALLBACK_GL13_TEXTURE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_STENCIL_TEST, 0U, ZZ9K_MGL_FALLBACK_GL13_TEXTURE },
            /* The lightmap path's second pass; unit 1 alone has none. */
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1, 0U,
              ZZ9K_MGL_FALLBACK_GL13_TEXTURE },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_FOG, 0U, ZZ9K_MGL_FALLBACK_FOG },
            { ZZ9K_MGL_GL13_SECONDARY, ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL,
              0U, ZZ9K_MGL_FALLBACK_NONE },
            { ZZ9K_MGL_GL13_SECONDARY | ZZ9K_MGL_GL13_UNITS, 0U, 0U, ZZ9K_MGL_FALLBACK_GL13_TEXTURE },
            { ZZ9K_MGL_GL13_SECONDARY | ZZ9K_MGL_GL13_CUBE, 0U, 0U, ZZ9K_MGL_FALLBACK_GL13_TEXTURE },
            { ZZ9K_MGL_GL13_SECONDARY | ZZ9K_MGL_GL13_TEXGEN, 0U, 0U, ZZ9K_MGL_FALLBACK_GL13_TEXTURE },
            { ZZ9K_MGL_GL13_SECONDARY | ZZ9K_MGL_GL13_LOD_BIAS, 0U, 0U, ZZ9K_MGL_FALLBACK_GL13_TEXTURE },
            /* A combiner without a valid mapping stays on the CPU with or without the
             * secondary colour. */
            { ZZ9K_MGL_GL13_SECONDARY | ZZ9K_MGL_GL13_COMBINE, 0U, 0U, ZZ9K_MGL_FALLBACK_GL13_TEXTURE },
        };
        size_t k;

        for (k = 0U; k < sizeof(cases) / sizeof(cases[0]); ++k) {
            state.gl13_flags = cases[k].gl13;
            state.enabled_flags = cases[k].enabled;
            state.depth_func = cases[k].depth_func != 0U ? cases[k].depth_func : 0x0201U;
            minigl_rix_backend_set_state(&backend, &state);
            if (minigl_rix_backend_eval_fallback(&backend) != cases[k].reason) {
                fprintf(stderr, "FAIL secondary case %u: reason %u, expected %u\n", (unsigned)k,
                        (unsigned)minigl_rix_backend_eval_fallback(&backend),
                        (unsigned)cases[k].reason);
                assert(0);
            }
        }
        state.gl13_flags = 0U;
        state.enabled_flags = 0U;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    }

    printf("PASS: test_state_mapper_fallback_rules\n");
}

/* 2. Texture environment mode mapping: REPLACE, MODULATE, ADD, DECAL, BLEND */
static void test_texture_env_modes(void)
{
    MiniGLRixBackend backend;
    MiniGLRixPlatform platform;
    ZZ9KMiniGLPacketSetState state;
    uint32_t texels[64 * 64];

    setup_mock_platform(&s_mock, &platform);
    minigl_rix_backend_init(&backend, &platform);

    memset(texels, 0xff, sizeof(texels));
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, texels, 64, 64, 0));
    assert(s_mock.cache_cleans != 0U);
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    minigl_rix_backend_tex_params(&backend, 1, 0x2600U, 0x2600U, 0x2901U, 0x2901U);

    memset(&state, 0, sizeof(state));
    state.depth_bits = 24U;
    state.blend_equation = 0x8006U;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;

    /* GL_REPLACE (0x1e01) */
    state.tex_env_mode[0] = 0x1e01U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* GL_MODULATE (0x2100) */
    state.tex_env_mode[0] = 0x2100U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* GL_ADD (0x0104) */
    state.tex_env_mode[0] = 0x0104U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* GL_DECAL (0x2101) */
    state.tex_env_mode[0] = 0x2101U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* GL_BLEND (0x0be2) */
    state.tex_env_mode[0] = 0x0be2U;
    state.tex_env_color[0] = 0x808080ffU;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* A unit-0 REPLACE plus unit-1 MODULATE draw maps to RasterIX as two
     * depth-coupled passes; blending and unsupported unit-1 env modes do not. */
    assert(minigl_rix_backend_upload_texture(&backend, 2U, 0U, texels, 64U, 64U, 0));
    minigl_rix_backend_tex_params(&backend, 2U, 0x2600U, 0x2600U, 0x2901U, 0x2901U);
    minigl_rix_backend_bind_texture(&backend, 1U, 2U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 |
                          ZZ9K_MGL_STATE_TEXTURE_2D_1 |
                          ZZ9K_MGL_STATE_DEPTH_TEST |
                          ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.depth_func = 0x0203U;
    state.color_mask = 7U;
    state.tex_env_mode[0] = 0x1e01U;
    state.tex_env_mode[1] = 0x2100U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.depth_func = 0x0201U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
    state.depth_func = 0x0203U;
    state.enabled_flags |= ZZ9K_MGL_STATE_BLEND;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
    state.enabled_flags &= ~ZZ9K_MGL_STATE_BLEND;
    /* Green masked: both passes keep it on an image with COLOR_MASK; an
     * older image masks whole bytes, so the draw stays on the CPU. */
    state.color_mask = 0xdU;
    backend.driver.texture_cap &= ~RIX_DRV_TEXTURE_CAP_COLOR_MASK;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
    backend.driver.texture_cap |= RIX_DRV_TEXTURE_CAP_COLOR_MASK;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.color_mask = 7U;
    state.tex_env_mode[1] = 0x2101U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);

    printf("PASS: test_texture_env_modes\n");
}

/* The second texture pass shares coverage, colour and depth with the first.
 * Its descriptor must therefore be the first descriptor with only the
 * texture planes replaced, byte-for-byte as a complete setup would produce. */
static void test_second_pass_descriptor_derivation(void)
{
    RixVertex a = { 10.25f, 12.5f, 0.2f, 0.75f, 0x4080c0ffU, 0.0f, 0.0f, 1.0f };
    RixVertex b = { 50.75f, 15.25f, 0.4f, 1.25f, 0x804020ffU, 1.0f, 0.0f, 1.0f };
    RixVertex c = { 17.5f, 40.75f, 0.6f, 0.5f, 0x206080ffU, 0.0f, 1.0f, 1.0f };
    RixVertex texture_a = a, texture_b = b, texture_c = c;
    RixTriangle first, expected, derived;

    texture_a.s = -8.25f; texture_a.t = 0.25f; texture_a.q = 0.5f;
    texture_b.s = -7.0f; texture_b.t = 2.5f; texture_b.q = 1.0f;
    texture_c.s = -6.5f; texture_c.t = 3.0f; texture_c.q = 0.75f;
    assert(rix_setup_triangle(&first, &a, &b, &c, NULL));
    assert(rix_setup_triangle(&expected, &texture_a, &texture_b, &texture_c, NULL));
    derived = first;
    assert(rix_setup_texture(&derived, &texture_a, &texture_b, &texture_c));
    assert(memcmp(&derived, &expected, sizeof(derived)) == 0);
    printf("PASS: test_second_pass_descriptor_derivation\n");
}

/* 3. Integration: wire-v9 draws route to RasterIX and fallback cleanly */
static void test_wire_v9_draw_routing_and_fallback(void)
{
    MiniGLRixPlatform platform;
    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);

    mw_ctx *c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    minigl_raster_reset_frame_counters();


    /* Construct wire-v9 packet with a single packed triangle */
    uint8_t packet[512];
    memset(packet, 0, sizeof(packet));

    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 12, 1); /* 1 command: MW_DRAW_OBJECT */

    uint32_t obj_payload = 8 + 3 * 76;
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, obj_payload);
    mw_put_be32(packet + 24, 4);  /* GL_TRIANGLES */
    mw_put_be32(packet + 28, 3);  /* count 3 */

    uint8_t *q = packet + 32;
    /* Vert 0: (0, 0.8, 0.5, 1), white.  Its eye distance differs from the
     * other two, so under the identity (orthographic) projection a fogged
     * draw of the triangle stays on the CPU. */
    mw_put_bef(q, 0.0f); mw_put_bef(q + 4, 0.8f); mw_put_bef(q + 8, 0.5f); mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 1.0f); mw_put_bef(q + 24, 1.0f); mw_put_bef(q + 28, 1.0f);
    q += 76;
    /* Vert 1: (-0.8, -0.8, 0, 1), white */
    mw_put_bef(q, -0.8f); mw_put_bef(q + 4, -0.8f); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 1.0f); mw_put_bef(q + 24, 1.0f); mw_put_bef(q + 28, 1.0f);
    q += 76;
    /* Vert 2: (0.8, -0.8, 0, 1), white */
    mw_put_bef(q, 0.8f); mw_put_bef(q + 4, -0.8f); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 1.0f); mw_put_bef(q + 24, 1.0f); mw_put_bef(q + 28, 1.0f);
    q += 76;

    uint32_t packet_bytes = 16 + 8 + obj_payload;
    mw_put_be32(packet + 8, packet_bytes);
    /* Submit: should route to hardware! */
    uint32_t status = mw_host_submit(c, packet, packet_bytes);
    assert(status == MW_STATUS_OK);
    assert(minigl_raster_draws_hardware() >= 1U);

    /* Test fallback on fog: send MW_FOG = 1 */
    uint8_t fog_packet[64];
    memset(fog_packet, 0, sizeof(fog_packet));
    mw_put_be32(fog_packet, MW_MAGIC);
    mw_put_be32(fog_packet + 4, MW_VERSION);
    mw_put_be32(fog_packet + 12, 1);
    mw_put_be32(fog_packet + 16, MW_STATE);
    mw_put_be32(fog_packet + 20, 12);
    mw_put_be32(fog_packet + 24, MW_FOG);
    mw_put_be32(fog_packet + 28, 1);
    mw_put_be32(fog_packet + 32, 1); /* fog = 1 */
    uint32_t fog_bytes = 16 + 8 + 12;
    mw_put_be32(fog_packet + 8, fog_bytes);

    status = mw_host_submit(c, fog_packet, fog_bytes);
    assert(status == MW_STATUS_OK);

    uint32_t sw_before = minigl_raster_draws_software();
    status = mw_host_submit(c, packet, packet_bytes);
    assert(status == MW_STATUS_OK);
    assert(minigl_raster_draws_software() > sw_before);
    assert(minigl_raster_first_fallback_reason() == ZZ9K_MGL_FALLBACK_FOG);
    minigl_raster_reset_frame_counters();

    /* After a CPU fallback the next draw RasterIX can take goes back to
     * RasterIX.  Each fallback from a RasterIX target is a round trip; after
     * eight in one frame the frame stays on the CPU until the wire frame
     * boundary, even once the unsupported state is removed. */
    {
        uint8_t present_packet[24] = { 0 };
        unsigned trip;
        uint32_t hw_before;

        mw_put_be32(present_packet, MW_MAGIC);
        mw_put_be32(present_packet + 4, MW_VERSION);
        mw_put_be32(present_packet + 8, sizeof(present_packet));
        mw_put_be32(present_packet + 12, 1);
        mw_put_be32(present_packet + 16, MW_PRESENT);
        assert(mw_host_submit(c, present_packet, sizeof(present_packet)) == MW_STATUS_OK);
        for (trip = 1U; trip <= 8U; ++trip) {
            mw_put_be32(fog_packet + 32, 0);
            assert(mw_host_submit(c, fog_packet, fog_bytes) == MW_STATUS_OK);
            hw_before = minigl_raster_draws_hardware();
            sw_before = minigl_raster_draws_software();
            assert(mw_host_submit(c, packet, packet_bytes) == MW_STATUS_OK);
            assert(minigl_raster_draws_hardware() == hw_before + 1U);
            assert(minigl_raster_draws_software() == sw_before);
            mw_put_be32(fog_packet + 32, 1);
            assert(mw_host_submit(c, fog_packet, fog_bytes) == MW_STATUS_OK);
            assert(mw_host_submit(c, packet, packet_bytes) == MW_STATUS_OK);
            assert(minigl_raster_draws_software() == sw_before + 1U);
        }
        mw_put_be32(fog_packet + 32, 0);
        assert(mw_host_submit(c, fog_packet, fog_bytes) == MW_STATUS_OK);
        hw_before = minigl_raster_draws_hardware();
        sw_before = minigl_raster_draws_software();
        assert(mw_host_submit(c, packet, packet_bytes) == MW_STATUS_OK);
        assert(minigl_raster_draws_software() == sw_before + 1U);
        assert(minigl_raster_draws_hardware() == hw_before);
    }
    {
        uint8_t present_packet[24];
        memset(present_packet, 0, sizeof(present_packet));
        mw_put_be32(present_packet, MW_MAGIC);
        mw_put_be32(present_packet + 4, MW_VERSION);
        mw_put_be32(present_packet + 8, sizeof(present_packet));
        mw_put_be32(present_packet + 12, 1);
        mw_put_be32(present_packet + 16, MW_PRESENT);
        assert(mw_host_submit(c, present_packet, sizeof(present_packet)) == MW_STATUS_OK);
    }
    {
        uint32_t hw_before = minigl_raster_draws_hardware();
        assert(mw_host_submit(c, packet, packet_bytes) == MW_STATUS_OK);
        assert(minigl_raster_draws_hardware() > hw_before);
    }

    /* Test forced CPU */
    c->state.force_cpu = 1;
    status = mw_host_submit(c, packet, packet_bytes);
    assert(status == MW_STATUS_OK);
    assert(minigl_raster_first_fallback_reason() == ZZ9K_MGL_FALLBACK_FORCED_CPU);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);

    printf("PASS: test_wire_v9_draw_routing_and_fallback\n");
}

/* The wire state of the fog tests: a projection (a frustum, or an orthographic
 * matrix), exponential fog and its parameters. */
static void fog_wire_state(mw_ctx *c, int ortho)
{
    uint8_t packet[256];
    uint8_t *q = packet + 16;
    float matrix[16] = { 0.0f };
    unsigned v;

    matrix[0] = matrix[5] = 1.0f;
    if (!ortho) {
        /* glFrustum / gluPerspective with near 1 and far 100. */
        matrix[10] = -101.0f / 99.0f;
        matrix[11] = -1.0f;
        matrix[14] = -200.0f / 99.0f;
    } else {
        matrix[10] = -0.02f;
        matrix[14] = -1.0f;
        matrix[15] = 1.0f;
    }
    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 12, 4U);
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 72U);
    mw_put_be32(q + 8, MW_PROJECTION); mw_put_be32(q + 12, 16U);
    for (v = 0U; v < 16U; ++v)
        mw_put_bef(q + 16U + v * 4U, matrix[v]);
    q += 80;
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12U);
    mw_put_be32(q + 8, MW_FOG_MODE); mw_put_be32(q + 12, 1U);
    mw_put_be32(q + 16, 0x0800U); /* GL_EXP */
    q += 20;
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 20U);
    mw_put_be32(q + 8, MW_FOG_PARAMS); mw_put_be32(q + 12, 3U);
    mw_put_bef(q + 16, 0.5f); mw_put_bef(q + 20, 0.0f); mw_put_bef(q + 24, 1.0f);
    q += 28;
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12U);
    mw_put_be32(q + 8, MW_FOG); mw_put_be32(q + 12, 1U);
    mw_put_be32(q + 16, 1U);
    q += 20;
    mw_put_be32(packet + 8, (uint32_t)(q - packet));
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
}

static const float s_fog_wire_xy[3][2] = { { 0.0f, 0.8f }, { -0.8f, -0.8f }, { 0.8f, -0.8f } };

/* One triangle at eye distance 5 whose vertices are (x, y, -5) scaled by w:
 * the same point as w = 1, with an object w of w.  A tilt moves vertex v to
 * the distance 5 + v * tilt. */
static void fog_wire_object(mw_ctx *c, float w, float tilt)
{
    uint8_t packet[320];
    uint8_t *q = packet + 32;
    unsigned v;

    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, 8U + 3U * 76U);
    mw_put_be32(packet + 24, 4U); /* GL_TRIANGLES */
    mw_put_be32(packet + 28, 3U);
    for (v = 0U; v < 3U; ++v, q += 76) {
        mw_put_bef(q, s_fog_wire_xy[v][0] * w); mw_put_bef(q + 4, s_fog_wire_xy[v][1] * w);
        mw_put_bef(q + 8, -(5.0f + (float)v * tilt) * w); mw_put_bef(q + 12, w);
        mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 1.0f);
        mw_put_bef(q + 24, 1.0f); mw_put_bef(q + 28, 1.0f);
    }
    mw_put_be32(packet + 8, (uint32_t)(q - packet));
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
}

/* The same triangle as one packed draw with a position of xyz (w is 1) or
 * xyzw, and constant colour, texture coordinates and normal. */
static void fog_wire_packed(mw_ctx *c, unsigned position, float w)
{
    uint8_t packet[24 + 12 + 4 * (15 + 3 * 4)];
    uint32_t payload = 12U + 4U * (15U + 3U * position);
    uint8_t *q = packet + 24;
    unsigned i, v;

    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_PACKED);
    mw_put_be32(packet + 20, payload);
    mw_put_be32(q, 4U);
    mw_put_be32(q + 4, 3U);
    mw_put_be32(q + 8, (position - 2U) << MW_PACK_POSITION);
    q += 12;
    for (i = 0U; i < 4U; ++i, q += 4)
        mw_put_bef(q, 1.0f); /* constant colour */
    for (i = 0U; i < 4U; ++i, q += 4)
        mw_put_bef(q, i == 3U ? 1.0f : 0.0f); /* constant texture 0 coordinate */
    for (i = 0U; i < 4U; ++i, q += 4)
        mw_put_bef(q, i == 3U ? 1.0f : 0.0f); /* constant texture 1 coordinate */
    for (i = 0U; i < 3U; ++i, q += 4)
        mw_put_bef(q, i == 2U ? 1.0f : 0.0f); /* constant normal */
    for (v = 0U; v < 3U; ++v) {
        mw_put_bef(q, s_fog_wire_xy[v][0] * w);
        mw_put_bef(q + 4, s_fog_wire_xy[v][1] * w);
        mw_put_bef(q + 8, -5.0f * w);
        q += 12;
        if (position == 4U) {
            mw_put_bef(q, w);
            q += 4;
        }
    }
    mw_put_be32(packet + 8, (uint32_t)(q - packet));
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
}

static void fog_wire_present(mw_ctx *c)
{
    uint8_t present_packet[24];

    memset(present_packet, 0, sizeof(present_packet));
    mw_put_be32(present_packet, MW_MAGIC);
    mw_put_be32(present_packet + 4, MW_VERSION);
    mw_put_be32(present_packet + 8, sizeof(present_packet));
    mw_put_be32(present_packet + 12, 1);
    mw_put_be32(present_packet + 16, MW_PRESENT);
    assert(mw_host_submit(c, present_packet, sizeof(present_packet)) == MW_STATUS_OK);
}

/* Fog follows the projection through the whole stack: the wire state loads
 * the matrix into the raster, which tells the backend.  A frustum draws the
 * fogged triangle on RasterIX, and so does an orthographic matrix while the
 * triangle lies at one eye distance; a tilted one stays on the CPU with the
 * fog reason.  The CPU fogs |eye z / eye w| and RasterIX |eye z|, so a vertex
 * whose w is not 1 keeps the draw on the CPU too, as object vertices and as a
 * packed position with a w; a packed xyz position and an xyzw one with w of
 * 1 draw on RasterIX. */
static void test_wire_v9_fog_follows_projection(void)
{
    static const struct {
        int ortho;
        int packed;      /* 0: object vertices; 3 or 4: packed position size */
        float w, tilt;
        int hardware;
    } cases[] = {
        { 0, 0, 1.0f, 0.0f, 1 }, { 0, 0, 2.0f, 0.0f, 0 }, { 0, 3, 1.0f, 0.0f, 1 },
        { 0, 4, 1.0f, 0.0f, 1 }, { 0, 4, 2.0f, 0.0f, 0 }, { 1, 0, 1.0f, 0.0f, 1 },
        { 1, 3, 1.0f, 0.0f, 1 }, { 1, 0, 1.0f, 0.5f, 0 }, { 1, 0, 2.0f, 0.0f, 0 },
    };
    MiniGLRixPlatform platform;
    mw_ctx *c;
    unsigned k;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    minigl_raster_reset_frame_counters();
    s_fog_lut_count = s_fog_color_count = s_fog_feature_count = 0U;

    for (k = 0U; k < sizeof(cases) / sizeof(cases[0]); ++k) {
        uint32_t sw_before, hw_before;

        fog_wire_state(c, cases[k].ortho);
        sw_before = minigl_raster_draws_software();
        hw_before = minigl_raster_draws_hardware();
        if (cases[k].packed != 0)
            fog_wire_packed(c, (unsigned)cases[k].packed, cases[k].w);
        else
            fog_wire_object(c, cases[k].w, cases[k].tilt);
        if (cases[k].hardware) {
            assert(minigl_raster_draws_hardware() > hw_before);
            assert(minigl_raster_draws_software() == sw_before);
        } else {
            assert(minigl_raster_draws_hardware() == hw_before);
            assert(minigl_raster_draws_software() > sw_before);
            assert(minigl_raster_first_fallback_reason() == ZZ9K_MGL_FALLBACK_FOG);
        }
        /* The present submits what was recorded and starts a new frame, so a
         * CPU draw does not hold the next case back. */
        fog_wire_present(c);
        if (k == 0U) {
            /* One table, one colour and a feature word with the fog bit
             * reached the engine. */
            assert(s_fog_lut_count == 1U && s_fog_color_count == 1U);
            assert(s_fog_feature_count >= 1U);
        }
    }
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_wire_v9_fog_follows_projection\n");
}

/* Wire state that needs the GL 1.3 sampler or combiner keeps the draw on the
 * CPU rasterizer and records why; removing it restores hardware routing at
 * the next frame boundary. */
static void test_gl13_state_routes_to_cpu(void)
{
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint8_t packet[512];
    uint8_t state_packet[64];
    uint8_t present_packet[24];
    uint8_t *q;
    uint32_t obj_payload = 8 + 3 * 76;
    uint32_t packet_bytes = 16 + 8 + obj_payload;
    uint32_t sw_before, hw_before;
    int v;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    minigl_raster_reset_frame_counters();

    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, packet_bytes);
    mw_put_be32(packet + 12, 1);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, obj_payload);
    mw_put_be32(packet + 24, 4);
    mw_put_be32(packet + 28, 3);
    q = packet + 32;
    for (v = 0; v < 3; ++v) {
        static const float xy[3][2] = { { 0.0f, 0.8f }, { -0.8f, -0.8f }, { 0.8f, -0.8f } };

        mw_put_bef(q, xy[v][0]);
        mw_put_bef(q + 4, xy[v][1]);
        mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, 1.0f);
        mw_put_bef(q + 20, 1.0f);
        mw_put_bef(q + 24, 1.0f);
        mw_put_bef(q + 28, 1.0f);
        q += 76;
    }
    assert(mw_host_submit(c, packet, packet_bytes) == MW_STATUS_OK);
    assert(minigl_raster_draws_hardware() >= 1U);

    /* An enabled third texture unit is a GL 1.3 state. */
    memset(state_packet, 0, sizeof(state_packet));
    mw_put_be32(state_packet, MW_MAGIC);
    mw_put_be32(state_packet + 4, MW_VERSION);
    mw_put_be32(state_packet + 8, 16 + 8 + 24);
    mw_put_be32(state_packet + 12, 1);
    mw_put_be32(state_packet + 16, MW_STATE);
    mw_put_be32(state_packet + 20, 24);
    mw_put_be32(state_packet + 24, MW_TEXTURE_STAGE);
    mw_put_be32(state_packet + 28, 4);
    mw_put_be32(state_packet + 32, 2);
    mw_put_be32(state_packet + 36, 1);
    mw_put_be32(state_packet + 40, 1);
    mw_put_be32(state_packet + 44, MW_GL_MODULATE);
    assert(mw_host_submit(c, state_packet, 16 + 8 + 24) == MW_STATUS_OK);
    minigl_raster_reset_frame_counters();
    sw_before = minigl_raster_draws_software();
    assert(mw_host_submit(c, packet, packet_bytes) == MW_STATUS_OK);
    assert(minigl_raster_draws_software() > sw_before);
    assert(minigl_raster_first_fallback_reason() == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);

    mw_put_be32(state_packet + 40, 0);
    assert(mw_host_submit(c, state_packet, 16 + 8 + 24) == MW_STATUS_OK);
    memset(present_packet, 0, sizeof(present_packet));
    mw_put_be32(present_packet, MW_MAGIC);
    mw_put_be32(present_packet + 4, MW_VERSION);
    mw_put_be32(present_packet + 8, sizeof(present_packet));
    mw_put_be32(present_packet + 12, 1);
    mw_put_be32(present_packet + 16, MW_PRESENT);
    assert(mw_host_submit(c, present_packet, sizeof(present_packet)) == MW_STATUS_OK);
    hw_before = minigl_raster_draws_hardware();
    assert(mw_host_submit(c, packet, packet_bytes) == MW_STATUS_OK);
    assert(minigl_raster_draws_hardware() > hw_before);

    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_gl13_state_routes_to_cpu\n");
}

static void put_blit_request(uint8_t *request)
{
    memset(request, 0, 40U);
    mw_put_be32(request, MW_BLIT);
    mw_put_be32(request + 4, 8U); /* RGBFB_R8G8B8A8 */
    mw_put_be32(request + 8, 8U);
    mw_put_be32(request + 20, 1U);
    mw_put_be32(request + 32, 2U);
    mw_put_be32(request + 36, 2U);
}

static uint32_t submit_single_command(mw_ctx *c, uint32_t opcode,
                                      const uint8_t *payload, uint32_t payload_bytes);

static void assert_blit_pixels(mw_ctx *c, const uint8_t expected[16])
{
    uint8_t request[40];
    uint8_t span[16];
    uint32_t reply_bytes = 0U;

    put_blit_request(request);
    memset(span, 0, sizeof(span));
    assert(mw_host_request(c, request, sizeof(request), span, sizeof(span),
                           &reply_bytes) == MW_STATUS_OK);
    assert(reply_bytes == sizeof(span));
    assert(memcmp(span, expected, sizeof(span)) == 0);
}

static void test_cpu_present_orientation(void)
{
    static const uint8_t expected[16] = {
        0xffU, 0x00U, 0x00U, 0xffU, 0x00U, 0xffU, 0x00U, 0xffU,
        0x00U, 0x00U, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU
    };
    mw_ctx *c;

    minigl_raster_set_rix_platform(NULL);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);
    c->color_buffers[c->state.target.latest][0] = 0xff0000ffU;
    c->color_buffers[c->state.target.latest][1] = 0x00ff00ffU;
    c->color_buffers[c->state.target.latest][2] = 0x0000ffffU;
    c->color_buffers[c->state.target.latest][3] = 0xffffffffU;
    assert_blit_pixels(c, expected);
    mw_host_destroy(c);
    printf("PASS: test_cpu_present_orientation\n");
}

static void test_rasterix_rgb565_present_orientation(void)
{
    static const uint8_t expected[16] = {
        0xffU, 0x00U, 0x00U, 0xffU, 0x00U, 0xffU, 0x00U, 0xffU,
        0x00U, 0x00U, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU
    };
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint16_t *surface;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);
    c->state.target.latest = c->state.target.back;
    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    /* The 565 layout presents unflipped like the RGBA view converted in
     * place; the historical span-path flip double-flipped it. */
    assert(!minigl_raster_present_is_bottom_up());
    surface = (uint16_t *)c->color_buffers[c->state.target.latest];
    surface[0] = 0xf800U; /* top row: red, green. */
    surface[1] = 0x07e0U;
    surface[2] = 0x001fU; /* bottom row: blue, white. */
    surface[3] = 0xffffU;
    {
        uint8_t present_cmd[24];
        memset(present_cmd, 0, sizeof(present_cmd));
        mw_put_be32(present_cmd, MW_MAGIC);
        mw_put_be32(present_cmd + 4, MW_VERSION);
        mw_put_be32(present_cmd + 8, sizeof(present_cmd));
        mw_put_be32(present_cmd + 12, 1);
        mw_put_be32(present_cmd + 16, MW_PRESENT);
        assert(mw_host_submit(c, present_cmd, sizeof(present_cmd)) == MW_STATUS_OK);
    }
    assert_blit_pixels(c, expected);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_rasterix_rgb565_present_orientation\n");
}

static void test_rasterix_rgb565_span_presentation(void)
{
    static const uint8_t expected_rgba[16] = {
        0xffU, 0x00U, 0x00U, 0xffU, 0x00U, 0xffU, 0x00U, 0xffU,
        0x00U, 0x00U, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU
    };
    static uint8_t mock_vram[0x30000];
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint16_t *surface;
    uint8_t target_cmd[48];
    uint8_t span_packet[80];
    uint32_t card_offset = 0x00020000U;
    uint8_t *span_dest;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);

    /* 1. Configure single-buffered context via wire command */
    memset(target_cmd, 0, sizeof(target_cmd));
    mw_put_be32(target_cmd, 2U);
    mw_put_be32(target_cmd + 4, 2U);
    mw_put_be32(target_cmd + 8, 1U); /* buffer_count = 1 */
    mw_put_be32(target_cmd + 12, 16U);
    mw_put_be32(target_cmd + 16, 2U);
    mw_put_be32(target_cmd + 20, 2U);
    assert(submit_single_command(c, MW_TARGET, target_cmd, 24U) == MW_STATUS_OK);
    assert(c->state.target.buffer_count == 1U);

    /* 2. Execute MW_PRESENT per frame on single-buffered context */
    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    {
        uint8_t present_cmd[24];
        memset(present_cmd, 0, sizeof(present_cmd));
        mw_put_be32(present_cmd, MW_MAGIC);
        mw_put_be32(present_cmd + 4, MW_VERSION);
        mw_put_be32(present_cmd + 8, sizeof(present_cmd));
        mw_put_be32(present_cmd + 12, 1);
        mw_put_be32(present_cmd + 16, MW_PRESENT);
        assert(mw_host_submit(c, present_cmd, sizeof(present_cmd)) == MW_STATUS_OK);
    }

    /* 3. Populate 565 surface the way hardware leaves it */
    surface = (uint16_t *)c->color_buffers[c->state.target.latest];
    surface[0] = 0xf800U; /* (0,0): red */
    surface[1] = 0x07e0U; /* (1,0): green */
    surface[2] = 0x001fU; /* (0,1): blue */
    surface[3] = 0xffffU; /* (1,1): white */
    /* 4. Execute direct card span presentation (MW_PRESENT_SPAN, RGBFB_R5G6B5PC = 4) */
    memset(mock_vram, 0xa5, sizeof(mock_vram));
    mw_host_set_present_vram(mock_vram, 0x01000000U);
    span_dest = mock_vram + card_offset;

    memset(span_packet, 0, sizeof(span_packet));
    mw_put_be32(span_packet, MW_MAGIC);
    mw_put_be32(span_packet + 4, MW_VERSION);
    mw_put_be32(span_packet + 8, 24U + 48U); /* 1 command: MW_PRESENT_SPAN, 48 payload bytes */
    mw_put_be32(span_packet + 12, 1U);
    mw_put_be32(span_packet + 16, MW_PRESENT_SPAN);
    mw_put_be32(span_packet + 20, 48U);

    /* Payload: MW_BLIT (24 bytes) + rect (16 bytes) + card_offset (4) + span_bytes (4) */
    uint8_t *p = span_packet + 24;
    mw_put_be32(p, MW_BLIT);
    mw_put_be32(p + 4, 4U);  /* format: RGBFB_R5G6B5PC (LE) */
    mw_put_be32(p + 8, 4U);  /* pitch: 2 pixels * 2 bytes = 4 */
    mw_put_be32(p + 12, 0U); /* in_x */
    mw_put_be32(p + 16, 0U); /* in_y */
    mw_put_be32(p + 20, 1U); /* 1 rect */
    mw_put_be32(p + 24, 0U); /* rx0 */
    mw_put_be32(p + 28, 0U); /* ry0 */
    mw_put_be32(p + 32, 2U); /* rx1 */
    mw_put_be32(p + 36, 2U); /* ry1 */
    mw_put_be32(p + 40, card_offset);
    mw_put_be32(p + 44, 8U); /* 4 pixels * 2 bytes = 8 bytes */

    assert(mw_host_submit(c, span_packet, 24U + 48U) == MW_STATUS_OK);

    /* Assert exact RGB565PC (LE) bytes: red=0x00,0xf8; green=0xe0,0x07; blue=0x1f,0x00; white=0xff,0xff */
    assert(span_dest[0] == 0x00 && span_dest[1] == 0xf8);
    assert(span_dest[2] == 0xe0 && span_dest[3] == 0x07);
    assert(span_dest[4] == 0x1f && span_dest[5] == 0x00);
    assert(span_dest[6] == 0xff && span_dest[7] == 0xff);

    /* 5. Also assert blit to RGBA output */
    assert_blit_pixels(c, expected_rgba);

    /* 6. Verify CPU fallback frame in single-buffer mode doesn't corrupt to blue */
    c->color_buffers[0][0] = 0xff0000ffU; /* Red RGBA */
    c->color_buffers[0][1] = 0x00ff00ffU; /* Green RGBA */
    c->color_buffers[0][2] = 0x0000ffffU; /* Blue RGBA */
    c->color_buffers[0][3] = 0xffffffffU; /* White RGBA */
    minigl_raster_finish();
    assert(!minigl_raster_present_is_rgb565());
    {
        uint8_t present_cmd[24];
        memset(present_cmd, 0, sizeof(present_cmd));
        mw_put_be32(present_cmd, MW_MAGIC);
        mw_put_be32(present_cmd + 4, MW_VERSION);
        mw_put_be32(present_cmd + 8, sizeof(present_cmd));
        mw_put_be32(present_cmd + 12, 1);
        mw_put_be32(present_cmd + 16, MW_PRESENT);
        assert(mw_host_submit(c, present_cmd, sizeof(present_cmd)) == MW_STATUS_OK);
    }
    assert(c->color_rgb565[0] == 0U);
    assert_blit_pixels(c, expected_rgba);

    mw_host_set_present_vram(NULL, 0);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_rasterix_rgb565_span_presentation\n");
}

static void submit_point_size(mw_ctx *c, float size)
{
    uint8_t payload[12];

    mw_put_be32(payload, MW_POINT_SIZE);
    mw_put_be32(payload + 4, 1U);
    mw_put_bef(payload + 8, size);
    assert(submit_single_command(c, MW_STATE, payload, sizeof(payload)) == MW_STATUS_OK);
}

/* Window coordinates (sx, sy) of each vertex; NDC for the identity MVP. */
static void submit_vertices(mw_ctx *c, uint32_t mode, const float (*window)[2],
                            uint32_t count)
{
    static uint8_t packet[16 + 8 + 8 + 8 * 76];
    uint32_t payload = 8U + count * 76U;
    uint8_t *q = packet + 32;
    uint32_t i;

    assert(count <= 8U);
    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 24U + payload);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, payload);
    mw_put_be32(packet + 24, mode);
    mw_put_be32(packet + 28, count);
    for (i = 0U; i < count; ++i, q += 76) {
        mw_put_bef(q, window[i][0] * 2.0f / (float)WIDTH - 1.0f);
        mw_put_bef(q + 4, window[i][1] * 2.0f / (float)HEIGHT - 1.0f);
        mw_put_bef(q + 8, 0.0f);
        mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, 1.0f);
        mw_put_bef(q + 20, 1.0f);
        mw_put_bef(q + 24, 1.0f);
        mw_put_bef(q + 28, 1.0f);
    }
    assert(mw_host_submit(c, packet, 24U + payload) == MW_STATUS_OK);
}

/* Draws the same vertices on RasterIX (coverage from the descriptors it is
 * sent) and on the CPU rasterizer, and requires the same pixels, each
 * covered once, or at least once when `overlap` allows primitives of the
 * draw to share pixels (the joints of a line strip). */
static void assert_rasterix_covers_cpu(mw_ctx *c, uint32_t mode, const float (*window)[2],
                                       uint32_t count, int overlap)
{
    uint32_t hw_before, sw_before;
    const uint32_t *cpu;
    unsigned x, y;

    c->state.force_cpu = 0;
    minigl_raster_reset_frame_counters();
    hw_before = minigl_raster_draws_hardware();
    sw_before = minigl_raster_draws_software();
    memset(s_coverage, 0, sizeof(s_coverage));
    s_capture_coverage = 1;
    submit_vertices(c, mode, window, count);
    assert(minigl_raster_drain());
    s_capture_coverage = 0;
    assert(minigl_raster_draws_hardware() == hw_before + 1U);
    assert(minigl_raster_draws_software() == sw_before);

    c->state.force_cpu = 1;
    assert(minigl_raster_finish());
    memset(c->color_buffers[c->state.target.back], 0, WIDTH * HEIGHT * 4U);
    submit_vertices(c, mode, window, count);
    cpu = c->color_buffers[c->state.target.back];
    for (y = 0U; y < HEIGHT; ++y)
        for (x = 0U; x < WIDTH; ++x) {
            unsigned covered = overlap && s_coverage[y][x] > 1U ? 1U : s_coverage[y][x];

            if (covered != (cpu[y * WIDTH + x] != 0U ? 1U : 0U)) {
                fprintf(stderr, "FAIL mode %u: pixel %u,%u covered %u times, CPU %s\n",
                        (unsigned)mode, x, y, (unsigned)s_coverage[y][x],
                        cpu[y * WIDTH + x] != 0U ? "drew it" : "did not");
                assert(0);
            }
        }
    /* The forced CPU draw latched this frame to the CPU. */
    minigl_raster_frame_boundary();
    c->state.force_cpu = 0;
}

static void assert_rasterix_matches_cpu(mw_ctx *c, uint32_t mode,
                                        const float (*window)[2], uint32_t count)
{
    assert_rasterix_covers_cpu(c, mode, window, count, 0);
}

/* GL_POINTS (particles) stay on RasterIX instead of latching the frame to
 * the CPU rasterizer, and cover exactly the pixels the CPU path covers. */
static void test_points_render_on_rasterix(void)
{
    static const float window[][2] = {
        { 10.5f, 10.5f }, { 30.0f, 20.0f }, { 47.25f, 33.75f }, { 0.2f, 0.2f }
    };
    static const float sizes[] = { 1.0f, 2.0f, 3.0f };
    MiniGLRixPlatform platform;
    mw_ctx *c;
    unsigned s;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    for (s = 0U; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        submit_point_size(c, sizes[s]);
        assert_rasterix_matches_cpu(c, 0U /* GL_POINTS */, window, 4U);
    }
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_points_render_on_rasterix\n");
}

/* Width-1 lines stay on RasterIX and cover the pixels the CPU rasterizer's
 * line_screen covers: segments through pixel centres and corners (every
 * fill-rule tie), steep, shallow and diagonal, both directions, as lists,
 * strips and loops.  The endpoints lie on RasterIX's 1/32-pixel grid; off
 * it, RasterIX rounds them and a near tie can land on the other pixel. */
static void test_lines_render_on_rasterix(void)
{
    static const float lists[][8][2] = {
        { { 4.0f, 10.0f }, { 40.0f, 10.0f }, { 4.5f, 20.5f }, { 40.5f, 20.5f },
          { 10.0f, 4.0f }, { 10.0f, 44.0f }, { 20.5f, 44.5f }, { 20.5f, 4.5f } },
        { { 5.5f, 5.5f }, { 45.5f, 45.5f }, { 50.0f, 6.0f }, { 10.0f, 46.0f },
          { 3.25f, 30.75f }, { 60.75f, 33.25f }, { 30.125f, 2.25f }, { 33.75f, 46.875f } }
    };
    static const float strip[6][2] = {
        { 2.5f, 2.5f }, { 61.5f, 7.0f }, { 55.25f, 44.75f }, { 8.0f, 42.5f },
        { 32.0f, 32.0f }, { 33.0f, 2.0f }
    };
    MiniGLRixPlatform platform;
    mw_ctx *c;
    unsigned l, s;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    /* One segment a draw: crossing segments would share pixels. */
    for (l = 0U; l < sizeof(lists) / sizeof(lists[0]); ++l)
        for (s = 0U; s < 8U; s += 2U)
            assert_rasterix_matches_cpu(c, 1U /* GL_LINES */, &lists[l][s], 2U);
    assert_rasterix_covers_cpu(c, 3U /* GL_LINE_STRIP */, strip, 6U, 1);
    assert_rasterix_covers_cpu(c, 2U /* GL_LINE_LOOP */, strip, 6U, 1);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_lines_render_on_rasterix\n");
}

/* RasterIX samples where OpenGL does (pixel centres): triangles whose edges
 * fall between pixel centres cover the CPU rasterizer's pixels, not ones
 * half a pixel away. */
static void test_triangles_sample_pixel_centres(void)
{
    static const float triangles[][3][2] = {
        { { 3.3f, 4.7f }, { 20.6f, 5.2f }, { 9.4f, 19.8f } },
        { { 30.25f, 2.75f }, { 41.75f, 2.75f }, { 41.75f, 14.25f } },
        { { 50.5f, 30.1f }, { 60.9f, 44.6f }, { 45.2f, 41.3f } }
    };
    MiniGLRixPlatform platform;
    mw_ctx *c;
    unsigned t;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    for (t = 0U; t < sizeof(triangles) / sizeof(triangles[0]); ++t)
        assert_rasterix_matches_cpu(c, 4U /* GL_TRIANGLES */, triangles[t], 3U);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_triangles_sample_pixel_centres\n");
}

/* The row fast paths of the 68k present must give the bytes the per-pixel
 * encoder gives, including the 5/6-bit widening, in every screen format
 * they cover. */
static void test_rasterix_rgb565_present_formats(void)
{
    static const struct {
        uint32_t format;
        uint32_t bpp;
        uint8_t bytes[16];
    } cases[] = {
        { 1U, 1U, { 0, 0, 0, 0 } },
        { 2U, 3U, { 0xff, 0x00, 0x00, 0x00, 0xff, 0x00,
                    0x00, 0x00, 0xff, 0x84, 0x82, 0x84 } },
        { 3U, 3U, { 0x00, 0x00, 0xff, 0x00, 0xff, 0x00,
                    0xff, 0x00, 0x00, 0x84, 0x82, 0x84 } },
        { 4U, 2U, { 0x00, 0xf8, 0xe0, 0x07, 0x1f, 0x00, 0x10, 0x84 } },
        { 5U, 2U, { 0x00, 0x7c, 0xe0, 0x03, 0x1f, 0x00, 0x10, 0x42 } },
        { 6U, 4U, { 0xff, 0xff, 0x00, 0x00, 0xff, 0x00, 0xff, 0x00,
                    0xff, 0x00, 0x00, 0xff, 0xff, 0x84, 0x82, 0x84 } },
        { 7U, 4U, { 0xff, 0x00, 0x00, 0xff, 0xff, 0x00, 0xff, 0x00,
                    0xff, 0xff, 0x00, 0x00, 0xff, 0x84, 0x82, 0x84 } },
        { 8U, 4U, { 0xff, 0x00, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff,
                    0x00, 0x00, 0xff, 0xff, 0x84, 0x82, 0x84, 0xff } },
        { 9U, 4U, { 0x00, 0x00, 0xff, 0xff, 0x00, 0xff, 0x00, 0xff,
                    0xff, 0x00, 0x00, 0xff, 0x84, 0x82, 0x84, 0xff } },
        { 10U, 2U, { 0xf8, 0x00, 0x07, 0xe0, 0x00, 0x1f, 0x84, 0x10 } },
        { 11U, 2U, { 0x7c, 0x00, 0x03, 0xe0, 0x00, 0x1f, 0x42, 0x10 } },
        { 12U, 2U, { 0x1f, 0x00, 0xe0, 0x07, 0x00, 0xf8, 0x10, 0x84 } },
        { 13U, 2U, { 0x1f, 0x00, 0xe0, 0x03, 0x00, 0x7c, 0x10, 0x42 } }
    };
    static const struct {
        uint32_t format;
        uint32_t bpp;
        uint8_t bytes[16];
    } rgba_cases[] = {
        { 2U, 3U, { 0xff, 0x00, 0x00, 0x00, 0xff, 0x00,
                    0x00, 0x00, 0xff, 0x84, 0x84, 0x84 } },
        { 3U, 3U, { 0x00, 0x00, 0xff, 0x00, 0xff, 0x00,
                    0xff, 0x00, 0x00, 0x84, 0x84, 0x84 } },
        { 4U, 2U, { 0x00, 0xf8, 0xe0, 0x07, 0x1f, 0x00, 0x30, 0x84 } },
        { 6U, 4U, { 0xff, 0xff, 0x00, 0x00, 0xff, 0x00, 0xff, 0x00,
                    0xff, 0x00, 0x00, 0xff, 0xff, 0x84, 0x84, 0x84 } },
        { 10U, 2U, { 0xf8, 0x00, 0x07, 0xe0, 0x00, 0x1f, 0x84, 0x30 } }
    };
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint16_t *surface;
    unsigned i;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);
    c->state.target.latest = c->state.target.back;
    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    surface = (uint16_t *)c->color_buffers[c->state.target.latest];
    surface[0] = 0xf800U;
    surface[1] = 0x07e0U;
    surface[2] = 0x001fU;
    surface[3] = 0x8410U;
    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint8_t request[40];
        uint8_t span[16];
        uint32_t reply_bytes = 0U;

        put_blit_request(request);
        mw_put_be32(request + 4, cases[i].format);
        mw_put_be32(request + 8, 2U * cases[i].bpp);
        memset(span, 0, sizeof(span));
        assert(mw_host_request(c, request, sizeof(request), span, 4U * cases[i].bpp,
                               &reply_bytes) == MW_STATUS_OK);
        assert(memcmp(span, cases[i].bytes, 4U * cases[i].bpp) == 0);
    }
    /* The same formats straight from an RGBA-latest buffer (the CPU or
     * converted view): red, green, blue, grey 0x84.  Without a RasterIX
     * platform the format sync marks the buffer RGBA. */
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);
    c->color_buffers[c->state.target.latest][0] = 0xff0000ffU;
    c->color_buffers[c->state.target.latest][1] = 0x00ff00ffU;
    c->color_buffers[c->state.target.latest][2] = 0x0000ffffU;
    c->color_buffers[c->state.target.latest][3] = 0x848484ffU;
    for (i = 0U; i < sizeof(rgba_cases) / sizeof(rgba_cases[0]); ++i) {
        uint8_t request[40];
        uint8_t span[16];
        uint32_t reply_bytes = 0U;

        put_blit_request(request);
        mw_put_be32(request + 4, rgba_cases[i].format);
        mw_put_be32(request + 8, 2U * rgba_cases[i].bpp);
        memset(span, 0, sizeof(span));
        assert(mw_host_request(c, request, sizeof(request), span,
                               4U * rgba_cases[i].bpp, &reply_bytes) == MW_STATUS_OK);
        assert(memcmp(span, rgba_cases[i].bytes, 4U * rgba_cases[i].bpp) == 0);
    }
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_rasterix_rgb565_present_formats\n");
}

/* A second context binding its buffers must not strand the first one's
 * RasterIX frame: the first context's next packet still reads its pixels. */
static void test_second_context_keeps_first_frame(void)
{
    static const uint8_t expected[16] = {
        0xffU, 0x00U, 0x00U, 0xffU, 0x00U, 0xffU, 0x00U, 0xffU,
        0x00U, 0x00U, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU
    };
    static const uint8_t sync_payload[4] = { 0U, 0U, 0U, 0U };
    MiniGLRixPlatform platform;
    mw_ctx *first;
    mw_ctx *second;
    uint16_t *surface;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    first = mw_host_create(2U, 2U);
    assert(first != NULL);
    first->state.target.latest = first->state.target.back;
    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    surface = (uint16_t *)first->color_buffers[first->state.target.latest];
    surface[0] = 0xf800U;
    surface[1] = 0x07e0U;
    surface[2] = 0x001fU;
    surface[3] = 0xffffU;

    second = mw_host_create(2U, 2U);
    assert(second != NULL);
    assert(submit_single_command(second, MW_SYNC, sync_payload, 4U) == MW_STATUS_OK);
    assert(submit_single_command(first, MW_SYNC, sync_payload, 4U) == MW_STATUS_OK);
    assert_blit_pixels(first, expected);

    /* Unlike creation, an ordinary switch leaves the old target in 565.
     * A sliced read must activate that target before expanding it. */
    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    surface[0] = 0xf800U;
    surface[1] = 0x07e0U;
    assert(submit_single_command(second, MW_SYNC, sync_payload, 4U) == MW_STATUS_OK);
    assert(surface[0] == 0xf800U && surface[1] == 0x07e0U);
    {
        uint8_t row[8];

        assert(mw_host_readback_latest_rows(first, row, sizeof(row), 0U, 1U) == MW_STATUS_OK);
        assert(memcmp(row, expected, sizeof(row)) == 0);
    }

    mw_host_destroy(second);
    mw_host_destroy(first);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_second_context_keeps_first_frame\n");
}

static void test_backend_disable_cpu_rerender_present(void)
{
    static const uint8_t expected[16] = {
        0xffU, 0x00U, 0x00U, 0xffU, 0x00U, 0xffU, 0x00U, 0xffU,
        0x00U, 0x00U, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU
    };
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint32_t *old_color;
    uint8_t *old_depth;
    uint32_t old_pixels[4];

    setup_mock_platform(&s_mock, &platform);
    s_mock.complete_submissions = 0;
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);
    c->state.target.latest = c->state.target.back;
    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    old_color = c->color_buffers[c->state.target.back];
    old_depth = c->depth_buffer;
    memcpy(old_pixels, old_color, sizeof(old_pixels));
    assert(!minigl_raster_prepare_present()); /* Timeout disables RasterIX. */
    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(c->rix_target_quarantined);
    assert(c->color_buffers[c->state.target.back] != old_color);
    assert(c->depth_buffer != old_depth);
    assert(memcmp(old_color, old_pixels, sizeof(old_pixels)) == 0);
    assert(!minigl_raster_present_is_rgb565());
    assert(!minigl_raster_present_is_bottom_up());
    c->color_buffers[c->state.target.latest][0] = 0xff0000ffU;
    c->color_buffers[c->state.target.latest][1] = 0x00ff00ffU;
    c->color_buffers[c->state.target.latest][2] = 0x0000ffffU;
    c->color_buffers[c->state.target.latest][3] = 0xffffffffU;
    assert_blit_pixels(c, expected);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_backend_disable_cpu_rerender_present\n");
}

static uint32_t submit_single_command(mw_ctx *c, uint32_t opcode,
                                      const uint8_t *payload, uint32_t payload_bytes)
{
    uint8_t packet[512];
    uint32_t packet_bytes = 24U + payload_bytes;

    assert(packet_bytes <= sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, packet_bytes);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, opcode);
    mw_put_be32(packet + 20, payload_bytes);
    if (payload_bytes != 0U)
        memcpy(packet + 24, payload, payload_bytes);
    return mw_host_submit(c, packet, packet_bytes);
}

static void test_closing_nonowning_context_retires_its_target(void)
{
    MiniGLRixPlatform platform;
    mw_ctx *wire;
    mw_ctx *app;
    const uint32_t *target;
    uint8_t clear[24] = { 0 };

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    wire = mw_host_create(2U, 2U);
    assert(wire != NULL);
    app = mw_host_create(2U, 2U);
    assert(app != NULL);
    assert(submit_single_command(wire, MW_CLEAR, clear, sizeof(clear)) ==
           MW_STATUS_OK);
    target = minigl_raster_color_buffer();
    assert(target == wire->color_buffers[wire->state.target.back]);
    mw_host_destroy(wire);
    assert(minigl_raster_color_buffer() != target);
    mw_host_destroy(app);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_closing_nonowning_context_retires_its_target\n");
}

static void test_wire_cpu_handoffs(void)
{
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint8_t upload[20] = { 0 };
    uint8_t copy[40] = { 0 };
    uint8_t target[24] = { 0 };
    uint8_t draw_buffer[12] = { 0 };

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);

    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    mw_put_be32(upload + 8, 1U);
    mw_put_be32(upload + 12, 1U);
    upload[16] = 0x12U;
    upload[17] = 0x34U;
    upload[18] = 0x56U;
    upload[19] = 0x78U;
    assert(submit_single_command(c, MW_UPLOAD, upload, sizeof(upload)) == MW_STATUS_OK);
    assert(!minigl_raster_present_is_rgb565());
    assert(c->color_buffers[c->state.target.back][0] == 0x12345678U);

    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    mw_put_be32(copy, 1U);
    mw_put_be32(copy + 8, 0x1908U);
    mw_put_be32(copy + 28, 1U);
    mw_put_be32(copy + 32, 1U);
    mw_put_be32(copy + 36, 1U);
    assert(submit_single_command(c, MW_TEXTURE_COPY, copy, sizeof(copy)) == MW_STATUS_OK);
    assert(!minigl_raster_present_is_rgb565());

    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    mw_put_be32(target, 4U);
    mw_put_be32(target + 4, 2U);
    mw_put_be32(target + 8, 2U);
    mw_put_be32(target + 12, 24U);
    mw_put_be32(target + 16, 4U);
    mw_put_be32(target + 20, 2U);
    assert(submit_single_command(c, MW_TARGET, target, sizeof(target)) == MW_STATUS_OK);
    assert(c->width == 4U && c->height == 2U);
    assert(!minigl_raster_present_is_rgb565());

    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    mw_put_be32(draw_buffer, MW_DRAW_BUFFER);
    mw_put_be32(draw_buffer + 4, 1U);
    mw_put_be32(draw_buffer + 8, 0x404U);
    assert(submit_single_command(c, MW_STATE, draw_buffer, sizeof(draw_buffer)) == MW_STATUS_OK);
    assert(!minigl_raster_present_is_rgb565());

    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_wire_cpu_handoffs\n");
}

/* A clear on an unchanged target is only recorded: nothing is submitted until
 * the next flush.  A CPU handoff right after it must submit that clear and
 * convert the target, not take the healthy engine for a failed one and
 * replace the context's buffers. */
static void test_cpu_handoff_after_recorded_clear(void)
{
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint8_t upload[20] = { 0 };
    uint32_t *color;
    uint8_t *depth;
    int round;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);
    mw_put_be32(upload + 8, 1U);
    mw_put_be32(upload + 12, 1U);
    upload[16] = 0x12U;
    upload[17] = 0x34U;
    upload[18] = 0x56U;
    upload[19] = 0x78U;
    color = c->color_buffers[c->state.target.back];
    depth = c->depth_buffer;
    for (round = 0; round < 3; ++round) {
        /* Colour and depth: the clear replaces both targets, so the raster
         * adopts them as RGB565 without converting anything first. */
        minigl_raster_clear(0x4100U, 0U, 0U);
        assert(minigl_raster_present_is_rgb565());
        assert(submit_single_command(c, MW_UPLOAD, upload, sizeof(upload)) == MW_STATUS_OK);
        assert(!c->rix_target_quarantined);
        assert(c->color_buffers[c->state.target.back] == color);
        assert(c->depth_buffer == depth);
        assert(!minigl_raster_present_is_rgb565());
        assert(color[0] == 0x12345678U);
    }
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_cpu_handoff_after_recorded_clear\n");
}

/* A queued GPU frame does not change the layout of the next, untouched
 * colour target.  Its first CPU fallback must see the initial RGBA layout. */
static void test_queued_present_preserves_incoming_format(void)
{
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint8_t target[24] = { 0 };

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);
    mw_put_be32(target, 2U);
    mw_put_be32(target + 4U, 2U);
    mw_put_be32(target + 8U, 3U);
    mw_put_be32(target + 12U, 24U);
    mw_put_be32(target + 16U, 2U);
    mw_put_be32(target + 20U, 2U);
    assert(submit_single_command(c, MW_TARGET, target, sizeof(target)) == MW_STATUS_OK);

    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(minigl_raster_present_is_rgb565());
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    assert(c->state.target.back == 2U);
    assert(c->color_rgb565[2] == 0U);
    assert(!minigl_raster_present_is_rgb565());

    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_queued_present_preserves_incoming_format\n");
}

/* A CPU-only frame can rotate into an older RGB565 target.  Its layout must
 * be adopted before the next command observes the active raster state. */
static void test_cpu_frames_preserve_recycled_gpu_target_format(void)
{
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint8_t target[24] = { 0 };
    uint8_t sync[4] = { 0 };

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);
    mw_put_be32(target, 2U);
    mw_put_be32(target + 4U, 2U);
    mw_put_be32(target + 8U, 3U);
    mw_put_be32(target + 12U, 24U);
    mw_put_be32(target + 16U, 2U);
    mw_put_be32(target + 20U, 2U);
    assert(submit_single_command(c, MW_TARGET, target, sizeof(target)) == MW_STATUS_OK);

    minigl_raster_clear(0x4000U, 0U, 0U);
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    assert(c->state.target.back == 1U);
    assert(c->color_rgb565[1] == 1U);
    assert(submit_single_command(c, MW_SYNC, sync, sizeof(sync)) == MW_STATUS_OK);
    assert(c->color_rgb565[1] == 1U);

    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_cpu_frames_preserve_recycled_gpu_target_format\n");
}

/* 4. Watertight tessellated grid test */
static void test_watertight_tessellation(void)
{
    #define GRID_N 8
    static uint8_t hit_counts[640 * 480];
    RixVertex grid[GRID_N + 1][GRID_N + 1];
    unsigned i, j;

    memset(hit_counts, 0, sizeof(hit_counts));

    /* Build grid from (100, 100) to (260, 260) with 20px step */
    for (j = 0; j <= GRID_N; ++j) {
        for (i = 0; i <= GRID_N; ++i) {
            float jx = (i > 0 && i < GRID_N) ? (float)((int)((i * 7 + j * 13) % 7) - 3) * 0.125f : 0.0f;
            float jy = (j > 0 && j < GRID_N) ? (float)((int)((i * 11 + j * 5) % 7) - 3) * 0.125f : 0.0f;
            float x = 100.0f + (float)i * 20.0f + jx;
            float y = 100.0f + (float)j * 20.0f + jy;
            grid[j][i].x = x;
            grid[j][i].y = y;
            grid[j][i].z = 0.0f;
            grid[j][i].w = 1.0f;
            grid[j][i].rgba = 0xffffffffU;
            grid[j][i].s = 0.0f; grid[j][i].t = 0.0f; grid[j][i].q = 1.0f;
        }
    }

    /* Render all 2 * GRID_N * GRID_N triangles */
    for (j = 0; j < GRID_N; ++j) {
        for (i = 0; i < GRID_N; ++i) {
            RixTriangle tri1, tri2;
            RixVertex p00 = grid[j][i];
            RixVertex p10 = grid[j][i + 1];
            RixVertex p11 = grid[j + 1][i + 1];
            RixVertex p01 = grid[j + 1][i];

            assert(rix_setup_triangle(&tri1, &p00, &p10, &p11, NULL));
            assert(rix_setup_triangle(&tri2, &p00, &p11, &p01, NULL));

            RixTriangle *tris[2] = { &tri1, &tri2 };
            for (int t = 0; t < 2; ++t) {
                int32_t bx = (int32_t)(tris[t]->words[RIX_WORD_BB_START] & 0xffffU);
                int32_t by = (int32_t)(tris[t]->words[RIX_WORD_BB_START] >> 16);
                int32_t ex = (int32_t)(tris[t]->words[RIX_WORD_BB_END] & 0xffffU);
                int32_t ey = (int32_t)(tris[t]->words[RIX_WORD_BB_END] >> 16);
                int32_t x, y;
                for (y = by; y < ey; ++y) {
                    for (x = bx; x < ex; ++x) {
                        int inside = 1;
                        for (unsigned e = 0; e < 3; ++e) {
                            int32_t wx = (int32_t)tris[t]->words[RIX_WORD_W_X + e];
                            int32_t wy = (int32_t)tris[t]->words[RIX_WORD_W_Y + e];
                            int32_t val = (int32_t)tris[t]->words[RIX_WORD_W_INIT + e] +
                                          wx * (x - bx) + wy * (y - by);
                            int inc = (wx > 0) || (wx == 0 && wy > 0);
                            int edge_in = !((uint32_t)val >> 31) && ((val != 0) || inc);
                            if (!edge_in) { inside = 0; break; }
                        }
                        if (inside && x < 640 && y < 480) {
                            hit_counts[y * 640 + x]++;
                        }
                    }
                }
            }
        }
    }

    /* Verify: every interior pixel in (101..259, 101..259) is hit exactly once! */
    unsigned missing = 0, double_drawn = 0;
    for (int y = 101; y < 259; ++y) {
        for (int x = 101; x < 259; ++x) {
            uint8_t count = hit_counts[y * 640 + x];
            if (count == 0) missing++;
            else if (count > 1) double_drawn++;
        }
    }

    assert(missing == 0);
    assert(double_drawn == 0);
    printf("PASS: test_watertight_tessellation (interior pixels hit exactly once, zero cracks, zero overlaps)\n");
}

/* Direct P96 binding has only two targets.  After every present, the next
 * RasterIX target must be the buffer made hidden by the simulated flip, not
 * the one that was displaying when MW_PRESENT rotated the context. */
static void test_direct_p96_target_rotation(void)
{
    mw_ctx *c = mw_host_create(2U, 2U);
    const uint8_t *present = NULL;
    const uint32_t front = 0x00200000U;
    const uint32_t back = 0x00202000U;
    uint32_t displayed = front;
    uint32_t hidden = back;

    assert(c != NULL);
    assert(mw_host_bind_direct_rgb565(c, front, back, 0U, 8U));
    assert((uintptr_t)minigl_raster_color_buffer() == hidden);

    assert(submit_single_command(c, MW_PRESENT, present, 0U) == MW_STATUS_OK);
    displayed = hidden;
    hidden = front;
    assert((uintptr_t)minigl_raster_color_buffer() == hidden);
    assert((uintptr_t)minigl_raster_color_buffer() != displayed);

    assert(submit_single_command(c, MW_PRESENT, present, 0U) == MW_STATUS_OK);
    displayed = hidden;
    hidden = back;
    assert((uintptr_t)minigl_raster_color_buffer() == hidden);
    assert((uintptr_t)minigl_raster_color_buffer() != displayed);

    c->color_direct[0] = 0U;
    c->color_direct[1] = 0U;
    minigl_raster_target_discard(0);
    mw_host_destroy(c);
    printf("PASS: test_direct_p96_target_rotation\n");
}

/* A 32-bit requested depth target uses RasterIX's Z16 CPU backing.  The mock
 * does not execute the depth-clear packet, so seed the CPU-visible Z16
 * memory after draining the RasterIX clear. */
static void test_rasterix_z16_depth_readback(void)
{
    MiniGLRixPlatform platform;
    ZZ9KMiniGLPacketSetState state;
    mw_ctx *c;
    uint8_t request[24] = { 0 };
    uint8_t reply[16] = { 0 };
    uint32_t reply_bytes = 0U;
    uint32_t index;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(2U, 2U);
    assert(c != NULL);
    memset(&state, 0, sizeof(state));
    state.depth_bits = 32U;
    state.enabled_flags = ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.color_mask = 0xfU;
    state.blend_equation = 0x8006U;
    state.depth_func = 0x0201U;
    state.alpha_func = 0x0207U;
    state.blend_src = 0x0302U;
    state.blend_dst = 0x0303U;
    c->state.target.depth_bits = 32U;
    minigl_raster_set_state(&state);
    assert(minigl_raster_depth_bits() == 16U);
    minigl_raster_clear(0x4100U, 0U, 0x800000U);
    assert(minigl_raster_present_is_rgb565());
    assert(minigl_raster_finish());
    for (index = 0U; index < 4U; ++index) {
        c->depth_buffer[index * 2U] = 0x80U;
        c->depth_buffer[index * 2U + 1U] = 0U;
    }

    mw_put_be32(request, MW_READ_PIXELS);
    mw_put_be32(request + 4U, 0x1902U);
    mw_put_be32(request + 16U, 2U);
    mw_put_be32(request + 20U, 2U);
    assert(mw_host_request(c, request, sizeof(request), reply, sizeof(reply),
                           &reply_bytes) == MW_STATUS_OK);
    assert(minigl_raster_depth_bits() == 16U);
    assert(reply_bytes == sizeof(reply));
    for (index = 0U; index < 4U; ++index) {
        float depth = mw_bef(reply + index * 4U);
        assert(depth > 0.499f && depth < 0.501f);
    }
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_rasterix_z16_depth_readback\n");
}


extern int minigl_raster_test_level_size(uint32_t id, uint16_t level,
                                         uint16_t *width, uint16_t *height);

static void test_rasterix_large_texture_coords(void)
{
    MiniGLRixPlatform platform;
    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);

    mw_ctx *c = mw_host_create(4U, 4U);
    assert(c != NULL);

    uint8_t packet[512] = { 0 };
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4U, MW_VERSION);
    mw_put_be32(packet + 12U, 1U);
    uint8_t *p = packet + 16U;
    mw_put_be32(p, MW_DRAW_OBJECT);
    mw_put_be32(p + 4U, 8U + 3U * MW_OBJECT_BYTES);
    mw_put_be32(p + 8U, 4U); /* GL_TRIANGLES */
    mw_put_be32(p + 12U, 3U);
    uint8_t *v = p + 16U;
    for (int i = 0; i < 3; ++i) {
        mw_put_bef(v, i == 0 ? -1.0f : i == 1 ? 1.0f : 0.0f);
        mw_put_bef(v + 4, i == 2 ? 1.0f : -1.0f);
        mw_put_bef(v + 8, 0.0f);
        mw_put_bef(v + 12, 1.0f);
        mw_put_bef(v + 16, 1.0f);
        mw_put_bef(v + 20, 1.0f);
        mw_put_bef(v + 24, 1.0f);
        mw_put_bef(v + 28, 1.0f);
        /* Huge texture coordinates */
        mw_put_bef(v + 44, i == 0 ? -1e32f : 1e32f); /* s0 */
        mw_put_bef(v + 48, i == 1 ? -1e32f : 1e32f); /* t0 */
        v += MW_OBJECT_BYTES;
    }
    uint32_t bytes = 16U + 8U + 8U + 3U * MW_OBJECT_BYTES;
    mw_put_be32(packet + 8U, bytes);

    assert(mw_host_submit(c, packet, bytes) == MW_STATUS_OK);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_rasterix_large_texture_coords\n");
}

/* ---- level 0 sub-images with GL_GENERATE_MIPMAP: full pass vs incremental ----
 *
 * The same wire script runs twice from a fresh rasterizer and RasterIX pool.
 * The first run declares every chain stale before each sub-image, which is
 * the baseline: regenerate the whole chain and upload every level.  The
 * second takes the incremental path.  After every command the rasterizer's
 * texture store, the texture manager's levels and the RasterIX texture
 * pages (RGB565 / RGBA4444 as written by the real backend) must be
 * identical.  The script mixes odd and non-power-of-two sizes, a 1xN
 * texture, an indexed texture with a palette change, an explicit mip
 * written under a generated chain, a resize, a filter change, a copy into
 * a generated level and a switch to another context and back. */

extern int minigl_raster_test_level_pixel(uint32_t id, uint16_t level,
                                          uint16_t x, uint16_t y, uint32_t *pixel);
/* Catches RasterIX's reduced images up, as a draw would. */
extern void minigl_raster_test_refresh_textures(void);

static uint8_t s_wire[16384];
static uint32_t s_wire_rng;

static uint32_t wire_rnd(void)
{
    s_wire_rng = s_wire_rng * 1664525U + 1013904223U;
    return s_wire_rng >> 8;
}

static void wire_random(uint8_t *out, uint32_t bytes)
{
    uint32_t i;

    for (i = 0U; i < bytes; ++i)
        out[i] = (uint8_t)wire_rnd();
}

static uint32_t wire_begin(uint32_t opcode, uint32_t payload_bytes)
{
    memset(s_wire, 0, 24U + payload_bytes);
    mw_put_be32(s_wire, MW_MAGIC);
    mw_put_be32(s_wire + 4, MW_VERSION);
    mw_put_be32(s_wire + 8, 24U + payload_bytes);
    mw_put_be32(s_wire + 12, 1U);
    mw_put_be32(s_wire + 16, opcode);
    mw_put_be32(s_wire + 20, payload_bytes);
    return 24U + payload_bytes;
}

static void wire_param(mw_ctx *c, uint32_t name, uint32_t pname, uint32_t value)
{
    uint32_t bytes = wire_begin(MW_TEXTURE_PARAM, 12U);

    mw_put_be32(s_wire + 24, name);
    mw_put_be32(s_wire + 28, pname);
    mw_put_be32(s_wire + 32, value);
    assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
}

static void wire_image(mw_ctx *c, uint32_t name, uint32_t level, uint32_t internal,
                       uint32_t w, uint32_t h, uint32_t format,
                       const uint8_t *data, uint32_t data_bytes)
{
    uint32_t bytes = wire_begin(MW_TEXTURE_IMAGE_RAW, 56U + ((data_bytes + 3U) & ~3U));

    mw_put_be32(s_wire + 24, name);
    mw_put_be32(s_wire + 28, level);
    mw_put_be32(s_wire + 32, internal);
    mw_put_be32(s_wire + 36, w);
    mw_put_be32(s_wire + 40, h);
    mw_put_be32(s_wire + 44, format);
    mw_put_be32(s_wire + 48, 0x1401U);
    mw_put_be32(s_wire + 52, 1U);
    mw_put_be32(s_wire + 76, data_bytes);
    memcpy(s_wire + 80, data, data_bytes);
    assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
}

static void wire_combine(mw_ctx *c, const uint32_t values[17])
{
    uint8_t payload[8 + 17 * 4];
    unsigned i;

    mw_put_be32(payload, MW_TEXTURE_COMBINE);
    mw_put_be32(payload + 4, 17U);
    for (i = 0U; i < 17U; ++i)
        mw_put_be32(payload + 8U + i * 4U, values[i]);
    assert(submit_single_command(c, MW_STATE, payload, sizeof(payload)) == MW_STATUS_OK);
}

static void test_gl13_combine_routing(void)
{
    static const uint8_t texel[8] = { 0, 0, 0, 0, 170, 136, 68, 221 };
    static const float pos[3][2] = { { -0.75f, -0.75f }, { 0.75f, -0.75f }, { 0.0f, 0.75f } };
    uint32_t combine[17] = {
        0, MW_GL_SUBTRACT, MW_GL_REPLACE,
        MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_TEXTURE0 + 1U,
        MW_GL_TEXTURE0, MW_GL_TEXTURE0 + 2U, MW_GL_TEXTURE0 + 3U,
        MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
        MW_GL_ONE_MINUS_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA,
        0x40000000U, 0x40800000U
    };
    uint8_t stage[24] = { 0 }, color[28] = { 0 }, tri[8 + 3 * MW_OBJECT_BYTES] = { 0 };
    MiniGLRixPlatform platform;
    mw_ctx *c;
    unsigned i;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    wire_image(c, 1, 0, 0x1908, 2, 1, 0x1908, texel, sizeof(texel));
    wire_param(c, 1, 0x2801, 0x2600); /* NEAREST */
    wire_param(c, 1, 0x2800, 0x2600);
    wire_param(c, 1, MW_GL_TEXTURE_WRAP_S, MW_GL_CLAMP_TO_EDGE);
    mw_put_be32(stage, MW_TEXTURE_STAGE);
    mw_put_be32(stage + 4, 4);
    mw_put_be32(stage + 12, 1);
    mw_put_be32(stage + 16, 1);
    mw_put_be32(stage + 20, MW_GL_COMBINE);
    assert(submit_single_command(c, MW_STATE, stage, sizeof(stage)) == MW_STATUS_OK);
    mw_put_be32(color, MW_TEXTURE_ENV_COLOR);
    mw_put_be32(color + 4, 5);
    mw_put_bef(color + 12, 238.0f / 255.0f);
    mw_put_bef(color + 16, 34.0f / 255.0f);
    mw_put_bef(color + 20, 170.0f / 255.0f);
    mw_put_bef(color + 24, 1.0f);
    assert(submit_single_command(c, MW_STATE, color, sizeof(color)) == MW_STATUS_OK);
    mw_put_be32(tri, 4);
    mw_put_be32(tri + 4, 3);
    for (i = 0U; i < 3U; ++i) {
        uint8_t *v = tri + 8U + i * MW_OBJECT_BYTES;

        mw_put_bef(v, pos[i][0]);
        mw_put_bef(v + 4, pos[i][1]);
        mw_put_bef(v + 12, 1.0f);
        mw_put_bef(v + 16, 60.0f / 255.0f);
        mw_put_bef(v + 20, 40.0f / 255.0f);
        mw_put_bef(v + 24, 20.0f / 255.0f);
        mw_put_bef(v + 28, 1.0f);
        mw_put_bef(v + 32, 5.0f); /* S beyond the legacy tile adjustment */
        mw_put_bef(v + 44, 1.0f); /* texture 0 Q */
    }

    minigl_raster_reset_frame_counters();
    s_tex_env_count = 0U;
    s_tex_clamped_draws = 0U;
    s_capture_tex_env = 1;
    /* A local crossbar alias is GL_TEXTURE. Unused remote sources are ignored. */
    wire_combine(c, combine);
    assert(submit_single_command(c, MW_DRAW_OBJECT, tri, sizeof(tri)) == MW_STATUS_OK);
    combine[1] = MW_GL_INTERPOLATE;
    combine[3] = MW_GL_CONSTANT;
    combine[5] = 0x1702U; /* GL_TEXTURE */
    combine[11] = MW_GL_SRC_ALPHA;
    combine[12] = MW_GL_SRC_ALPHA;
    combine[15] = combine[16] = 0x3f800000U;
    wire_combine(c, combine);
    assert(submit_single_command(c, MW_DRAW_OBJECT, tri, sizeof(tri)) == MW_STATUS_OK);
    assert(minigl_raster_draws_hardware() == 2U && minigl_raster_draws_software() == 0U);
    /* The later sampler and combiner must not alter either recorded draw. */
    wire_param(c, 1, MW_GL_TEXTURE_WRAP_S, MW_GL_MIRRORED_REPEAT);
    combine[3] = MW_GL_TEXTURE0 + 1U;
    wire_combine(c, combine);
    assert(minigl_raster_finish());
    s_capture_tex_env = 0;
    assert(s_tex_env_count == 2U);
    assert(s_tex_clamped_draws == 2U);
    /* These two emitted words are also exercised by texenv_modulate_tb.v. */
    assert(s_tex_env_words[0] == 0x49280205U);
    assert(s_tex_env_words[1] == 0x00280244U);

    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    minigl_raster_reset_frame_counters();
    wire_param(c, 1, MW_GL_TEXTURE_WRAP_S, MW_GL_REPEAT);
    assert(submit_single_command(c, MW_DRAW_OBJECT, tri, sizeof(tri)) == MW_STATUS_OK);
    assert(minigl_raster_draws_hardware() == 0U && minigl_raster_draws_software() == 1U);
    assert(minigl_raster_first_fallback_reason() == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    puts("PASS: test_gl13_combine_routing");
}

static void test_gl13_combine_precision(void)
{
    static const uint32_t modes[] = {
        MW_GL_REPLACE, MW_GL_MODULATE, MW_GL_ADD, MW_GL_ADD_SIGNED,
        MW_GL_INTERPOLATE, MW_GL_SUBTRACT,
        MW_GL_DOT3_RGB, MW_GL_DOT3_RGBA, MW_GL_DOT3_RGB_EXT, MW_GL_DOT3_RGBA_EXT,
        MW_GL_MODULATE_ADD_ATI, MW_GL_MODULATE_SIGNED_ADD_ATI, MW_GL_MODULATE_SUBTRACT_ATI
    };
    MiniGLRixBackend backend;
    MiniGLRixPlatform platform;
    mw_stage_state stage = { 0 };
    ZZ9KMiniGLPacketSetState state = { 0 };
    uint32_t pixels[3] = { 0x170307ffU, 0x00ff00ffU, 0x0000ffffU };
    unsigned i;

    setup_mock_platform(&s_mock, &platform);
    minigl_rix_backend_init(&backend, &platform);
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, pixels + 1, 1, 1, 0));
    minigl_rix_backend_tex_params(&backend, 1, 0x2600, 0x2600, MW_GL_REPEAT, MW_GL_REPEAT);
    minigl_rix_backend_bind_texture(&backend, 0, 1);
    state.depth_bits = 24;
    state.blend_equation = 0x8006;
    /* The blend reads the fragment alpha, so the alpha function's inputs count. */
    state.blend_src = state.blend_src_alpha = ZZ9K_MGL_WIRE_SRC_ALPHA;
    state.blend_dst = state.blend_dst_alpha = ZZ9K_MGL_WIRE_ONE_MINUS_SRC_ALPHA;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_BLEND;
    state.gl13_flags = ZZ9K_MGL_GL13_COMBINE;
    stage.environment = state.tex_env_mode[0] = MW_GL_COMBINE;
    stage.combine_alpha = MW_GL_REPLACE;
    stage.rgb_scale = stage.alpha_scale = 1.0f;
    stage.src_alpha[0] = MW_GL_TEXTURE0;
    stage.operand_alpha[0] = MW_GL_SRC_ALPHA;
    stage.src_rgb[0] = MW_GL_TEXTURE0;
    stage.src_rgb[1] = MW_GL_PREVIOUS;
    stage.src_rgb[2] = MW_GL_CONSTANT;
    for (i = 0U; i < 3U; ++i)
        stage.operand_rgb[i] = MW_GL_SRC_COLOR;

    for (i = 0U; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        stage.combine_rgb = modes[i];
        minigl_rix_backend_map_combine(&state, &stage);
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) ==
               (i < 6U ? ZZ9K_MGL_FALLBACK_NONE : ZZ9K_MGL_FALLBACK_GL13_TEXTURE));
    }
    stage.combine_rgb = MW_GL_REPLACE;
    stage.src_rgb[0] = MW_GL_ONE;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    stage.combine_rgb = MW_GL_ADD;
    stage.src_rgb[1] = MW_GL_CONSTANT;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);

    stage.combine_rgb = MW_GL_REPLACE;
    stage.src_rgb[0] = MW_GL_TEXTURE0;
    stage.rgb_scale = 4.0f;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    assert(minigl_rix_backend_subimage_texture(&backend, 1, 0, 0, 0, 1, 1, pixels, 1, 1));
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    stage.rgb_scale = 1.0f;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* The texel's RGB lost bits in RGB565.  An alpha function that reads the
     * texture twice and scales it amplifies only the alpha result, so the
     * lost RGB bits count as amplified only when the alpha is read. */
    stage.combine_alpha = MW_GL_ADD;
    stage.src_alpha[1] = MW_GL_TEXTURE0;
    stage.operand_alpha[1] = MW_GL_SRC_ALPHA;
    stage.alpha_scale = 4.0f;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_BLEND;
    stage.combine_alpha = MW_GL_REPLACE;
    stage.src_alpha[1] = 0U;
    stage.operand_alpha[1] = 0U;
    stage.alpha_scale = 1.0f;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(&backend, &state);

    pixels[0] &= ~0xffU; /* a subimage can invalidate an opaque RGBA image's alpha */
    assert(minigl_rix_backend_subimage_texture(&backend, 1, 0, 0, 0, 1, 1, pixels, 1, 1));
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    /* The RGB565 store dropped that alpha.  Only the alpha function reads it,
     * so it matters exactly when a blend or the alpha test reads the result. */
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_ALPHA_TEST;
    state.alpha_func = ZZ9K_MGL_WIRE_GREATER;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    /* An RGB argument that reads the texture alpha needs it with no blend. */
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    stage.operand_rgb[0] = MW_GL_SRC_ALPHA;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    stage.operand_rgb[0] = MW_GL_SRC_COLOR;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_BLEND;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(&backend, &state);
    minigl_rix_backend_tex_gl13(&backend, 1, 0, ZZ9K_MGL_TEXCLASS_RGB);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    minigl_rix_backend_tex_gl13(&backend, 1, 0, ZZ9K_MGL_TEXCLASS_ALPHA);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, pixels, 3, 1, 0));
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    minigl_rix_backend_bind_texture(&backend, 0, 2);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_RESIDENCY_EXHAUSTED);

    /* A swizzle is safe only when the stored components already agree. */
    {
        const uint32_t colored = 0x446688aaU, luminance_alpha = 0x444444aaU;
        const uint32_t intensity = 0x44444444U;
        const uint16_t luma_class = ZZ9K_MGL_TEXCLASS_LUM_ALPHA << MINIGL_RIX_TEXTURE_CLASS_SHIFT;
        const uint16_t int_class = ZZ9K_MGL_TEXCLASS_INTENSITY << MINIGL_RIX_TEXTURE_CLASS_SHIFT;

        minigl_rix_backend_bind_texture(&backend, 0, 1);
        assert(minigl_rix_backend_upload_texture(&backend, 1, 0, &colored, 1, 1, luma_class));
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
        assert(minigl_rix_backend_subimage_texture(&backend, 1, 0, 0, 0, 1, 1,
                                                   &luminance_alpha, 1, 1));
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        assert(minigl_rix_backend_upload_texture(&backend, 1, 0, &luminance_alpha, 1, 1, int_class));
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
        assert(minigl_rix_backend_subimage_texture(&backend, 1, 0, 0, 0, 1, 1, &intensity, 1, 1));
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    }
    puts("PASS: test_gl13_combine_precision");
}

static void wire_sub(mw_ctx *c, uint32_t name, uint32_t level, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h, uint32_t format,
                     const uint8_t *data, uint32_t data_bytes)
{
    uint32_t bytes = wire_begin(MW_TEXTURE_SUB_RAW, 60U + ((data_bytes + 3U) & ~3U));

    mw_put_be32(s_wire + 24, name);
    mw_put_be32(s_wire + 28, level);
    mw_put_be32(s_wire + 32, x);
    mw_put_be32(s_wire + 36, y);
    mw_put_be32(s_wire + 40, w);
    mw_put_be32(s_wire + 44, h);
    mw_put_be32(s_wire + 48, format);
    mw_put_be32(s_wire + 52, 0x1401U);
    mw_put_be32(s_wire + 56, 1U);
    mw_put_be32(s_wire + 80, data_bytes);
    memcpy(s_wire + 84, data, data_bytes);
    assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
}

static void wire_color_table(mw_ctx *c, const uint8_t *rgba, uint32_t width)
{
    uint32_t bytes = wire_begin(MW_COLOR_TABLE, 28U + width * 4U);

    mw_put_be32(s_wire + 24, 0x80d0U);
    mw_put_be32(s_wire + 36, width);
    mw_put_be32(s_wire + 40, 0x1908U);
    mw_put_be32(s_wire + 44, 0x1401U);
    mw_put_be32(s_wire + 48, width * 4U);
    memcpy(s_wire + 52, rgba, width * 4U);
    assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
}

static void wire_copy(mw_ctx *c, uint32_t name, uint32_t level, uint32_t w, uint32_t h)
{
    uint32_t bytes = wire_begin(MW_TEXTURE_COPY, 40U);

    mw_put_be32(s_wire + 24, name);
    mw_put_be32(s_wire + 28, level);
    mw_put_be32(s_wire + 32, 4U);
    mw_put_be32(s_wire + 52, w);
    mw_put_be32(s_wire + 56, h);
    assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
}

static uint64_t fnv(uint64_t h, const void *data, size_t bytes)
{
    const uint8_t *p = data;

    while (bytes--)
        h = (h ^ *p++) * 0x100000001b3ULL;
    return h;
}

/* Everything a draw could read: the rasterizer's levels, the texture
 * manager's levels and the first RasterIX texture pages. */
static uint64_t mip_checkpoint(mw_ctx *c)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    uint32_t id, lvl;

    minigl_raster_test_refresh_textures();

    for (id = 1U; id <= 4U; ++id) {
        const mw_texture *t = mw_texmgr_find(&c->texmgr, id);

        for (lvl = 0U; lvl < MW_MAX_MIP_LEVELS; ++lvl) {
            uint16_t w = 0U, hgt = 0U, x, y;

            if (t && t->pixels[lvl])
                h = fnv(h, t->pixels[lvl], (size_t)t->widths[lvl] * t->heights[lvl] * 4U);
            if (!minigl_raster_test_level_size(id, (uint16_t)lvl, &w, &hgt)) {
                h = fnv(h, &lvl, sizeof(lvl));
                continue;
            }
            h = fnv(h, &w, sizeof(w));
            h = fnv(h, &hgt, sizeof(hgt));
            for (y = 0U; y < hgt; ++y)
                for (x = 0U; x < w; ++x) {
                    uint32_t pixel;

                    assert(minigl_raster_test_level_pixel(id, (uint16_t)lvl, x, y, &pixel));
                    h = fnv(h, &pixel, sizeof(pixel));
                }
        }
    }
    return fnv(h, s_mock.tex_pool, 128U * 1024U);
}

#define MIP_STEPS 140U

static void run_mip_script(int force_full, uint64_t *trace, unsigned *cleans)
{
    static const uint32_t sizes[4][2] = { {32, 16}, {17, 9}, {8, 1}, {16, 16} };
    uint8_t palette[200U * 4U];
    MiniGLRixPlatform platform;
    mw_ctx *c, *other;
    uint32_t id, step;
    uint8_t data[40U * 40U * 4U];

    s_wire_rng = 777U;
    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(64U, 48U);
    other = mw_host_create(8U, 8U);
    assert(c != NULL && other != NULL);

    wire_random(palette, sizeof(palette));
    wire_color_table(c, palette, 200U);
    for (id = 1U; id <= 4U; ++id) {
        uint32_t w = sizes[id - 1U][0], h = sizes[id - 1U][1];

        wire_param(c, id, 0x2801U, 0x2702U);
        wire_param(c, id, 0x8191U, 1U);
        wire_random(data, w * h * 4U);
        if (id == 4U)
            wire_image(c, id, 0U, 4U, w, h, 0x1900U, data, w * h);
        else
            wire_image(c, id, 0U, id == 2U ? 3U : 4U, w, h, 0x1908U, data, w * h * 4U);
    }
    assert(c->error == 0U);

    for (step = 0U; step < MIP_STEPS; ++step) {
        int sub = 0;

        if (step % 25U == 7U) {
            /* an explicit mip under the generated chain of texture 1 */
            const mw_texture *t = mw_texmgr_find(&c->texmgr, 1U);
            uint32_t lw = t->widths[1], lh = t->heights[1];

            assert(t->pixels[1] != NULL);
            wire_random(data, lw * lh * 4U);
            wire_image(c, 1U, 1U, 4U, lw, lh, 0x1908U, data, lw * lh * 4U);
            if (!force_full)
                assert(mw_texmgr_find(&c->texmgr, 1U)->stale);
        } else if (step == 30U) {
            wire_random(palette, sizeof(palette));
            wire_color_table(c, palette, 200U);
        } else if (step == 45U || step == 90U) {
            /* Switch away and back between updates of a generated chain. */
            wire_param(other, 9U, 0x2801U, 0x2601U);
        } else if (step == 60U) {
            wire_random(data, 16U * 16U * 4U);
            wire_image(c, 1U, 0U, 4U, 16U, 16U, 0x1908U, data, 16U * 16U * 4U);
        } else if (step == 75U) {
            wire_param(c, 1U, 0x2801U, 0x2701U);
        } else if (step == 100U) {
            wire_copy(c, 1U, 1U, 4U, 4U);
        } else {
            uint32_t w, h, x, y, sw, sh;
            const mw_texture *t;

            id = 1U + wire_rnd() % 4U;
            t = mw_texmgr_find(&c->texmgr, id);
            w = t->widths[0];
            h = t->heights[0];
            switch (wire_rnd() % 5U) {
            case 0: x = 0U; y = 0U; sw = w; sh = h; break;
            case 1: x = w - 1U; y = 0U; sw = 1U; sh = h; break;
            case 2: x = 0U; y = h - 1U; sw = w; sh = 1U; break;
            default:
                x = wire_rnd() % w; y = wire_rnd() % h;
                sw = 1U + wire_rnd() % (w - x); sh = 1U + wire_rnd() % (h - y);
                break;
            }
            if (force_full)
                mw_texmgr_find(&c->texmgr, id)->stale = 1U;
            if (id == 4U) {
                wire_random(data, sw * sh);
                wire_sub(c, id, 0U, x, y, sw, sh, 0x1900U, data, sw * sh);
            } else {
                wire_random(data, sw * sh * 4U);
                wire_sub(c, id, 0U, x, y, sw, sh, 0x1908U, data, sw * sh * 4U);
            }
            if (!force_full)
                assert(!mw_texmgr_find(&c->texmgr, id)->stale);
            sub = 1;
        }
        if (sub || step != 100U)
            assert(c->error == 0U);
        trace[step] = mip_checkpoint(c);
        c->error = 0U;
    }
    *cleans = s_mock.clean_bytes;
    mw_host_destroy(other);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
}

static void test_sub_image_mips_incremental_vs_full(void)
{
    static uint64_t full[MIP_STEPS], incremental[MIP_STEPS];
    unsigned full_cleans = 0U, incremental_cleans = 0U, step;

    run_mip_script(1, full, &full_cleans);
    run_mip_script(0, incremental, &incremental_cleans);
    for (step = 0U; step < MIP_STEPS; ++step)
        assert(full[step] == incremental[step]);
    /* the incremental run wrote fewer bytes of RasterIX texture memory */
    assert(incremental_cleans < full_cleans);
    printf("PASS: test_sub_image_mips_incremental_vs_full\n");
}
/* ---- GL_MIRRORED_REPEAT and GL_CLAMP_TO_BORDER on RasterIX ----
 *
 * These run the real wire path: the sampler parameters, texture environment
 * and blend state arrive as wire commands, the draw is recorded by the
 * backend and the TMU0 texture register word is read back from the packet
 * the driver commits.  A draw RasterIX refuses lands on the CPU renderer and
 * says why. */

#define WRAP_ENV_DECAL 0x2101U
#define WRAP_BITS_MIRROR_S (1U << 16)
#define WRAP_BITS_MIRROR_T (1U << 17)
#define WRAP_BITS_BORDER_S (1U << 18)
#define WRAP_BITS_BORDER_T (1U << 19)
#define WRAP_CLAMP_S (1U << 8)
#define WRAP_CLAMP_T (1U << 9)
#define WRAP_MAG_LINEAR (1U << 10)

static MiniGLRixPlatform s_wrap_platform;

static mw_ctx *wrap_open(uint32_t texture_cap)
{
    mw_ctx *c;

    setup_mock_platform(&s_mock, &s_wrap_platform);
    s_mock.csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = texture_cap;
    minigl_raster_set_rix_platform(&s_wrap_platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    return c;
}

static void wrap_close(mw_ctx *c)
{
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
}

static void wrap_state(mw_ctx *c, uint32_t key, uint32_t value)
{
    uint8_t payload[12];

    mw_put_be32(payload, key);
    mw_put_be32(payload + 4, 1U);
    mw_put_be32(payload + 8, value);
    assert(submit_single_command(c, MW_STATE, payload, sizeof(payload)) == MW_STATUS_OK);
}

static void wrap_alpha_test(mw_ctx *c)
{
    uint8_t payload[16];

    wrap_state(c, MW_ALPHA_TEST, 1U);
    mw_put_be32(payload, MW_ALPHA_FUNC);
    mw_put_be32(payload + 4, 2U);
    mw_put_be32(payload + 8, 0x0204U);
    mw_put_bef(payload + 12, 0.5f);
    assert(submit_single_command(c, MW_STATE, payload, sizeof(payload)) == MW_STATUS_OK);
}

static void wrap_stage(mw_ctx *c, uint32_t unit, uint32_t name, uint32_t target,
                       uint32_t environment)
{
    uint8_t payload[24];

    mw_put_be32(payload, MW_TEXTURE_STAGE);
    mw_put_be32(payload + 4, 4U);
    mw_put_be32(payload + 8, unit);
    mw_put_be32(payload + 12, name);
    mw_put_be32(payload + 16, target);
    mw_put_be32(payload + 20, environment);
    assert(submit_single_command(c, MW_STATE, payload, sizeof(payload)) == MW_STATUS_OK);
}

/* Texture combiner on unit 0 that returns the texture unchanged. */
static void wrap_combine_texture(mw_ctx *c)
{
    const uint32_t values[17] = {
        0, MW_GL_REPLACE, MW_GL_REPLACE,
        MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
        MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
        MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
        MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA,
        0x3f800000U, 0x3f800000U
    };

    wire_combine(c, values);
}

/* 4x4 texels, colour channels 0 or 255 so every storage format holds them
 * exactly.  The one- and two-component classes upload in their own source
 * format, so the stored texel is already (L, L, L, 255), (255, 255, 255, A),
 * (L, L, L, A) or (I, I, I, I); the other two upload RGBA.  `bright` keeps
 * red at 255 everywhere, which with GL_INTENSITY makes every alpha 255 and
 * so the texture opaque. */
static void wrap_upload(mw_ctx *c, uint32_t name, uint32_t internal, uint8_t alpha, int bright)
{
    uint8_t texels[4 * 4 * 4];
    uint32_t format = 0x1908U;
    uint32_t bytes = sizeof(texels);
    unsigned i;

    switch (internal) {
    case 0x1906U:
    case 0x1909U:
    case 0x190aU:
    case 0x8049U:
        format = internal;
        bytes = internal == 0x190aU ? 32U : 16U;
        break;
    default:
        break;
    }
    for (i = 0U; i < 16U; ++i) {
        uint8_t red = (bright || (i & 1U)) ? 255U : 0U;

        switch (format) {
        case 0x1906U:
            texels[i] = alpha;
            break;
        case 0x1909U:
        case 0x8049U:
            texels[i] = red;
            break;
        case 0x190aU:
            texels[i * 2U] = red;
            texels[i * 2U + 1U] = alpha;
            break;
        default:
            texels[i * 4U] = red;
            texels[i * 4U + 1U] = (i & 2U) ? 255U : 0U;
            texels[i * 4U + 2U] = (i & 4U) ? 255U : 0U;
            texels[i * 4U + 3U] = alpha;
            break;
        }
    }
    wire_image(c, name, 0, internal, 4, 4, format, texels, bytes);
}

static void wrap_params(mw_ctx *c, uint32_t name, uint32_t filter, uint32_t wrap_s,
                        uint32_t wrap_t)
{
    wire_param(c, name, 0x2801, filter);
    wire_param(c, name, 0x2800, filter);
    wire_param(c, name, MW_GL_TEXTURE_WRAP_S, wrap_s);
    wire_param(c, name, MW_GL_TEXTURE_WRAP_T, wrap_t);
}

/* The texture coordinates of the next wrap draw, three S/T pairs, when a
 * test sets them; otherwise the draws span -1.25 to 2.25 on both axes. */
static const float (*s_wrap_st)[2];

/* A triangle whose texture coordinates span -1.25 to 2.25 on both axes. */
static void wrap_draw(mw_ctx *c)
{
    static const float xy[3][2] = { { 0.0f, 0.8f }, { -0.8f, -0.8f }, { 0.8f, -0.8f } };
    static const float default_st[3][2] = { { 0.5f, 2.25f }, { -1.25f, -1.25f }, { 2.25f, -1.25f } };
    const float (*st)[2] = s_wrap_st != NULL ? s_wrap_st : default_st;
    static uint8_t packet[24 + 8 + 3 * 76];
    uint32_t payload = 8U + 3U * 76U;
    uint8_t *q = packet + 32;
    unsigned i;

    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, sizeof(packet));
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, payload);
    mw_put_be32(packet + 24, 4U);
    mw_put_be32(packet + 28, 3U);
    for (i = 0U; i < 3U; ++i, q += 76) {
        mw_put_bef(q, xy[i][0]);
        mw_put_bef(q + 4, xy[i][1]);
        mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, 1.0f);
        mw_put_bef(q + 20, 1.0f);
        mw_put_bef(q + 24, 1.0f);
        mw_put_bef(q + 28, 1.0f);
        mw_put_bef(q + 32, st[i][0]);
        mw_put_bef(q + 36, st[i][1]);
        mw_put_bef(q + 44, 1.0f);
        mw_put_bef(q + 48, st[i][0]);
        mw_put_bef(q + 52, st[i][1]);
        mw_put_bef(q + 60, 1.0f);
    }
    assert(mw_host_submit(c, packet, sizeof(packet)) == MW_STATUS_OK);
}

struct wrap_result {
    unsigned hardware;
    unsigned software;
    uint32_t reason;
    unsigned words;
    uint32_t word[2];
    unsigned lods;
    uint32_t lod[2];
    unsigned envs;
    uint32_t env[2];
    unsigned exts;
    uint32_t ext[2];
};

/* The same triangle as one packed draw (xyz and S/T per vertex, constant
 * colour), the form the packed fast path takes. */
static int s_wrap_packed;

static void wrap_draw_packed(mw_ctx *c)
{
    static const float xy[3][2] = { { 0.0f, 0.8f }, { -0.8f, -0.8f }, { 0.8f, -0.8f } };
    static const float default_st[3][2] = { { 0.5f, 2.25f }, { -1.25f, -1.25f }, { 2.25f, -1.25f } };
    const float (*st)[2] = s_wrap_st != NULL ? s_wrap_st : default_st;
    static uint8_t packet[24 + 12 + 4 * (11 + 3 * 5)];
    uint32_t payload = 12U + 4U * (11U + 3U * 5U);
    uint8_t *q = packet + 24;
    unsigned i;

    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, sizeof(packet));
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_PACKED);
    mw_put_be32(packet + 20, payload);
    mw_put_be32(q, 4U);
    mw_put_be32(q + 4, 3U);
    mw_put_be32(q + 8, (1U << MW_PACK_POSITION) | (1U << MW_PACK_TEX0));
    q += 12;
    for (i = 0U; i < 4U; ++i, q += 4)
        mw_put_bef(q, 1.0f); /* constant colour */
    for (i = 0U; i < 4U; ++i, q += 4)
        mw_put_bef(q, i == 3U ? 1.0f : 0.0f); /* constant texture 1 coordinate */
    for (i = 0U; i < 3U; ++i, q += 4)
        mw_put_bef(q, i == 2U ? 1.0f : 0.0f); /* constant normal */
    for (i = 0U; i < 3U; ++i, q += 20) {
        mw_put_bef(q, xy[i][0]);
        mw_put_bef(q + 4, xy[i][1]);
        mw_put_bef(q + 8, 0.0f);
        mw_put_bef(q + 12, st[i][0]);
        mw_put_bef(q + 16, st[i][1]);
    }
    assert(mw_host_submit(c, packet, sizeof(packet)) == MW_STATUS_OK);
}

/* Draws once, flushes, and ends the frame so a CPU fallback does not hold
 * the next case back.  The mock keeps a bounded log of committed packets;
 * only this run's words are read, so it starts over each time. */
static struct wrap_result wrap_run(mw_ctx *c)
{
    struct wrap_result result;

    minigl_raster_reset_frame_counters();
    s_texture_word_count = 0U;
    s_descriptor_count = 0U;
    s_lod_word_count = 0U;
    s_env_word_count = 0U;
    s_ext_word_count = 0U;
    s_mock.submissions = 0U;
    s_capture_texture_words = 1;
    if (s_wrap_packed)
        wrap_draw_packed(c);
    else
        wrap_draw(c);
    (void)minigl_raster_finish();
    s_capture_texture_words = 0;
    result.hardware = minigl_raster_draws_hardware();
    result.software = minigl_raster_draws_software();
    result.reason = minigl_raster_first_fallback_reason();
    result.words = s_texture_word_count;
    result.word[0] = s_texture_words[0];
    result.word[1] = s_texture_words[1];
    result.lods = s_lod_word_count;
    result.lod[0] = s_lod_words[0];
    result.lod[1] = s_lod_words[1];
    result.envs = s_env_word_count;
    result.env[0] = s_env_words[0];
    result.env[1] = s_env_words[1];
    result.exts = s_ext_word_count;
    result.ext[0] = s_ext_words[0];
    result.ext[1] = s_ext_words[1];
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    return result;
}

static void wrap_expect_hardware(const struct wrap_result *r, const char *what)
{
    if (r->hardware != 1U || r->software != 0U || r->words != 1U) {
        fprintf(stderr, "FAIL %s: hw=%u sw=%u reason=%u words=%u\n", what, r->hardware, r->software,
               (unsigned)r->reason, r->words);
        assert(0);
    }
}

static void wrap_expect_cpu(const struct wrap_result *r, const char *what)
{
    if (r->hardware != 0U || r->software != 1U || r->words != 0U ||
        r->reason != ZZ9K_MGL_FALLBACK_GL13_TEXTURE) {
        fprintf(stderr, "FAIL %s: hw=%u sw=%u reason=%u words=%u\n", what, r->hardware, r->software,
               (unsigned)r->reason, r->words);
        assert(0);
    }
}

/* Mirror T without the hardware capability to sample on the CPU. At
 * S = 1.25, repeat selects the first texel and mirror selects the second.
 * Neither the image nor the sampler is sent again on a context switch. */
static void test_context_texture_restore(void)
{
    static const float st[3][2] = { {1.25f, 0.5f}, {1.25f, 0.5f}, {1.25f, 0.5f} };
    static const uint8_t images[2][8] = {
        { 255, 0, 0, 255, 0, 255, 0, 255 },
        { 255, 255, 0, 255, 0, 0, 255, 255 }
    };
    mw_ctx *client[2];
    uint8_t name[4], sync[4] = { 0 };
    uint16_t width, height;
    unsigned i;

    client[0] = wrap_open(0U);
    client[1] = mw_host_create(WIDTH, HEIGHT);
    assert(client[1] != NULL);
    for (i = 0U; i < 2U; ++i) {
        wire_image(client[i], 7U, 0U, 4U, 2U, 1U, 0x1908U, images[i], sizeof(images[i]));
        wrap_params(client[i], 7U, 0x2600U, i ? MW_GL_MIRRORED_REPEAT : MW_GL_REPEAT,
                    MW_GL_MIRRORED_REPEAT);
        wrap_stage(client[i], 0U, 7U, 1U, MW_GL_REPLACE);
    }
    s_wrap_st = st;
    for (i = 0U; i < 4U; ++i) {
        mw_ctx *c = client[i % 2U];
        struct wrap_result r = wrap_run(c);
        const uint32_t *surface = c->color_buffers[c->state.target.latest];

        wrap_expect_cpu(&r, "switched texture");
        assert(surface[HEIGHT / 2U * WIDTH + WIDTH / 2U] ==
               (i % 2U ? 0x0000ffffU : 0xff0000ffU));
    }
    s_wrap_st = NULL;
    mw_put_be32(name, 7U);
    assert(submit_single_command(client[0], MW_TEXTURE_DELETE, name, sizeof(name)) == MW_STATUS_OK);
    assert(!minigl_raster_test_level_size(7U, 0U, &width, &height));
    assert(submit_single_command(client[1], MW_SYNC, sync, sizeof(sync)) == MW_STATUS_OK);
    assert(minigl_raster_test_level_size(7U, 0U, &width, &height));
    assert(submit_single_command(client[0], MW_SYNC, sync, sizeof(sync)) == MW_STATUS_OK);
    assert(!minigl_raster_test_level_size(7U, 0U, &width, &height));
    mw_host_destroy(client[1]);
    wrap_close(client[0]);
    printf("PASS: test_context_texture_restore\n");
}

static uint32_t wrap_bits(uint32_t wrap, uint32_t clamp, uint32_t mirror, uint32_t border)
{
    switch (wrap) {
    case MW_GL_REPEAT:
        return 0U;
    case MW_GL_MIRRORED_REPEAT:
        return mirror;
    case MW_GL_CLAMP_TO_BORDER:
        return clamp | border;
    default:
        return clamp;
    }
}

static int wrap_is_extended(uint32_t wrap)
{
    return wrap == MW_GL_MIRRORED_REPEAT || wrap == MW_GL_CLAMP_TO_BORDER;
}

/* Every S/T wrap pair, nearest and linear, with and without the capability.
 * The texture word carries the mirror and border bits exactly; without the
 * capability an extended wrap is a CPU draw for the reason it always was. */
static void test_rasterix_wrap_texture_word(void)
{
    static const uint32_t wraps[] = {
        MW_GL_REPEAT, MW_GL_CLAMP, MW_GL_CLAMP_TO_EDGE, MW_GL_MIRRORED_REPEAT,
        MW_GL_CLAMP_TO_BORDER
    };
    static const uint32_t caps[] = { RIX_DRV_TEXTURE_CAP_WRAP, 0U };
    unsigned cap_index, s_index, t_index, filter_index;

    for (cap_index = 0U; cap_index < 2U; ++cap_index) {
        for (filter_index = 0U; filter_index < 2U; ++filter_index) {
            uint32_t filter = filter_index ? 0x2601U : 0x2600U;

            for (s_index = 0U; s_index < 5U; ++s_index) {
                mw_ctx *c = wrap_open(caps[cap_index]);

                wrap_upload(c, 1, 0x1908, 136U, 0); /* RGBA4444 */
                wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
                for (t_index = 0U; t_index < 5U; ++t_index) {
                    uint32_t ws = wraps[s_index], wt = wraps[t_index];
                    struct wrap_result r;
                    uint32_t expected = 2U | (2U << 4) |
                        (filter_index ? WRAP_MAG_LINEAR : 0U) |
                        ((uint32_t)RIX_TEXTURE_RGBA4444 << 12) |
                        wrap_bits(ws, WRAP_CLAMP_S, WRAP_BITS_MIRROR_S, WRAP_BITS_BORDER_S) |
                        wrap_bits(wt, WRAP_CLAMP_T, WRAP_BITS_MIRROR_T, WRAP_BITS_BORDER_T);

                    wrap_params(c, 1, filter, ws, wt);
                    r = wrap_run(c);
                    if (caps[cap_index] != 0U ||
                        (!wrap_is_extended(ws) && !wrap_is_extended(wt))) {
                        wrap_expect_hardware(&r, "wrap word");
                        if (r.word[0] != expected) {
                            fprintf(stderr,
                                    "FAIL wrap word %08x expected %08x (s=%04x t=%04x cap=%u)\n",
                                    (unsigned)r.word[0], (unsigned)expected, (unsigned)ws,
                                    (unsigned)wt, (unsigned)caps[cap_index]);
                            assert(0);
                        }
                        if (caps[cap_index] == 0U)
                            assert((r.word[0] & 0xf0000U) == 0U);
                    } else {
                        wrap_expect_cpu(&r, "wrap word without capability");
                    }
                }
                wrap_close(c);
            }
        }
    }
    printf("PASS: test_rasterix_wrap_texture_word\n");
}

/* Mirrored S with border T, as one explicit literal. */
static void test_rasterix_wrap_mixed_axes(void)
{
    mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
    struct wrap_result r;

    wrap_upload(c, 1, 0x1908, 136U, 0);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wrap_params(c, 1, 0x2600U, MW_GL_MIRRORED_REPEAT, MW_GL_CLAMP_TO_BORDER);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "mirror S border T");
    assert(r.word[0] == 0x00090222U);
    wrap_params(c, 1, 0x2600U, MW_GL_CLAMP_TO_BORDER, MW_GL_MIRRORED_REPEAT);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "border S mirror T");
    assert(r.word[0] == 0x00060122U);
    wrap_close(c);
    printf("PASS: test_rasterix_wrap_mixed_axes\n");
}

struct wrap_kind {
    const char *name;
    uint32_t internal;
    uint8_t alpha;
    int bright;
    /* Hardware draw expected with border on both axes under REPLACE,
     * MODULATE, DECAL, REPLACE with blending, MODULATE with blending, and
     * GL_COMBINE returning the texture. */
    uint8_t hardware[6];
};

/* The border tap reads texel zero: (0,0,0,0) from RGBA4444 storage, (0,0,0,1)
 * from RGB565.  Opaque storage only matches the CPU's (0,0,0,0) where alpha
 * is not observed (blend, alpha test) and GL_DECAL does not weigh by it.
 * That does not hold for REPLACE of an RGB or LUMINANCE texture: the CPU
 * keeps the fragment alpha there and so does the environment RasterIX is
 * given.  GL_COMBINE applies the class: RGB and LUMINANCE read alpha 1. */
static const struct wrap_kind s_wrap_kinds[] = {
    { "RGBA 4444",         0x1908, 136U, 0, { 1, 1, 1, 1, 1, 1 } },
    { "RGBA opaque 565",   0x1908, 255U, 0, { 1, 1, 0, 0, 0, 0 } },
    { "RGB 565",           0x1907, 255U, 0, { 1, 1, 0, 1, 0, 1 } },
    { "LUMINANCE 565",     0x1909, 255U, 0, { 1, 1, 0, 1, 0, 1 } },
    { "LUM_ALPHA 4444",    0x190a, 136U, 0, { 1, 1, 1, 1, 1, 1 } },
    { "LUM_ALPHA opaque",  0x190a, 255U, 0, { 1, 1, 0, 0, 0, 0 } },
    { "ALPHA 4444",        0x1906, 136U, 0, { 1, 1, 1, 1, 1, 0 } },
    { "ALPHA opaque",      0x1906, 255U, 0, { 1, 1, 0, 0, 0, 0 } },
    { "INTENSITY 4444",    0x8049, 255U, 0, { 1, 1, 1, 1, 1, 1 } },
    { "INTENSITY opaque",  0x8049, 255U, 1, { 1, 1, 0, 0, 0, 0 } },
};

static void border_class_run(uint32_t cap, const struct wrap_kind *kinds, size_t count)
{
    unsigned kind, variant;

    for (kind = 0U; kind < count; ++kind) {
        const struct wrap_kind *k = &kinds[kind];
        mw_ctx *c = wrap_open(cap);
        struct wrap_result r;
        char label[64];

        wrap_upload(c, 1, k->internal, k->alpha, k->bright);
        wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        wrap_state(c, MW_BLEND, 1);
        /* Control: the same texture with repeat wraps is always hardware. */
        r = wrap_run(c);
        wrap_expect_hardware(&r, k->name);
        wrap_params(c, 1, 0x2600U, MW_GL_CLAMP_TO_BORDER, MW_GL_CLAMP_TO_BORDER);
        wrap_state(c, MW_BLEND, 0);
        for (variant = 0U; variant < 6U; ++variant) {
            const uint32_t environments[6] = {
                MW_GL_REPLACE, MW_GL_MODULATE, WRAP_ENV_DECAL, MW_GL_REPLACE,
                MW_GL_MODULATE, MW_GL_COMBINE
            };

            wrap_state(c, MW_BLEND, variant == 3U || variant == 4U);
            wrap_stage(c, 0, 1, 1, environments[variant]);
            if (variant == 5U)
                wrap_combine_texture(c);
            r = wrap_run(c);
            snprintf(label, sizeof(label), "%s variant %u", k->name, variant);
            if (k->hardware[variant]) {
                wrap_expect_hardware(&r, label);
                assert((r.word[0] & 0xf0300U) == (WRAP_BITS_BORDER_S | WRAP_BITS_BORDER_T |
                                                   WRAP_CLAMP_S | WRAP_CLAMP_T));
            } else {
                wrap_expect_cpu(&r, label);
            }
        }
        /* Alpha test makes opaque storage observable like blending does. */
        wrap_state(c, MW_BLEND, 0);
        wrap_alpha_test(c);
        wrap_stage(c, 0, 1, 1, MW_GL_MODULATE);
        r = wrap_run(c);
        if (k->hardware[4])
            wrap_expect_hardware(&r, k->name);
        else
            wrap_expect_cpu(&r, k->name);
        /* REPLACE observes the alpha the same way, except for an RGB or
         * LUMINANCE texture, whose alpha is the fragment's on both sides. */
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        r = wrap_run(c);
        if (k->hardware[3])
            wrap_expect_hardware(&r, k->name);
        else
            wrap_expect_cpu(&r, k->name);
        wrap_close(c);
    }
}

/* LA88 unpacks texel 0 to (0, 0, 0, 0) for every class, like RGBA4444, and
 * the CPU consumes that sample as stored in every classic environment, so
 * every classic draw is exact whatever blend or alpha test is on. Only
 * GL_COMBINE reads LUMINANCE as alpha 1 (ext_apply_class), which a zero
 * texel does not give; luminance-alpha and intensity read alpha 0 on both
 * sides. ALPHA never uses LA88 and keeps the RGBA4444 rows above. */
static const struct wrap_kind s_wrap_kinds_la88[] = {
    { "LUMINANCE LA88",    0x1909, 255U, 0, { 1, 1, 1, 1, 1, 0 } },
    { "LUM_ALPHA LA88",    0x190a, 255U, 0, { 1, 1, 1, 1, 1, 1 } },
    { "LUM_ALPHA a LA88",  0x190a, 136U, 0, { 1, 1, 1, 1, 1, 1 } },
    { "INTENSITY LA88",    0x8049, 255U, 1, { 1, 1, 1, 1, 1, 1 } },
    { "ALPHA with LA",     0x1906, 136U, 0, { 1, 1, 1, 1, 1, 0 } },
    { "ALPHA opaque w LA", 0x1906, 255U, 0, { 1, 1, 0, 0, 0, 0 } },
};

static void test_rasterix_border_color(void)
{
    mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
    uint8_t payload[20] = {0};
    struct wrap_result r;

    wrap_upload(c, 1, 0x1908, 136U, 0);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wrap_params(c, 1, 0x2600U, MW_GL_CLAMP_TO_BORDER, MW_GL_REPEAT);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "zero border");
    mw_put_be32(payload, 1);
    mw_put_bef(payload + 4, 1.0f);
    assert(submit_single_command(c, MW_TEXTURE_BORDER_COLOR, payload, sizeof(payload)) == MW_STATUS_OK);
    for (s_wrap_packed = 0; s_wrap_packed < 2; ++s_wrap_packed) {
        r = wrap_run(c);
        assert(r.hardware == 0U && r.software == 1U && r.words == 0U);
        assert(r.reason == ZZ9K_MGL_FALLBACK_BORDER_COLOR);
    }
    s_wrap_packed = 0;
    wrap_params(c, 1, 0x2600U, MW_GL_CLAMP, MW_GL_REPEAT);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "nonzero border with edge clamp");
    wrap_close(c);
    printf("PASS: test_rasterix_border_color\n");
}

static void test_rasterix_framebuffer_texture_precision(void)
{
    mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP | RIX_DRV_TEXTURE_CAP_LOD);
    uint8_t target[28] = {0}, window_target[28] = {0}, clear[24] = {0}, mipmap[8];
    uint8_t window[WIDTH * HEIGHT * 4U];
    struct wrap_result r;

    wrap_upload(c, 1, 0x8058, 136U, 0);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wrap_params(c, 1, 0x2600U, MW_GL_CLAMP, MW_GL_CLAMP);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "uploaded RGBA8 before framebuffer rendering");

    mw_put_be32(target, 1U);
    mw_put_be32(target + 4, 1U);
    mw_put_be32(target + 20, 4U);
    mw_put_be32(target + 24, 4U);
    assert(submit_single_command(c, MW_FRAMEBUFFER, target, sizeof(target)) == MW_STATUS_OK);
    mw_put_be32(clear, 1U);
    mw_put_bef(clear + 4, 200.25f / 255.0f);
    mw_put_bef(clear + 8, 100.25f / 255.0f);
    mw_put_bef(clear + 12, 240.25f / 255.0f);
    mw_put_bef(clear + 16, 16.25f / 255.0f);
    assert(submit_single_command(c, MW_CLEAR, clear, sizeof(clear)) == MW_STATUS_OK);
    assert(submit_single_command(c, MW_FRAMEBUFFER, window_target, sizeof(window_target)) == MW_STATUS_OK);
    for (s_wrap_packed = 0; s_wrap_packed < 2; ++s_wrap_packed) {
        r = wrap_run(c);
        assert(r.hardware == 0U && r.software == 1U);
        assert(r.reason == ZZ9K_MGL_FALLBACK_FRAMEBUFFER_TEXTURE);
        assert(mw_host_readback_rgba8(c, window, sizeof(window)) == MW_STATUS_OK);
        assert(mw_be32(window + ((HEIGHT / 2U) * WIDTH + WIDTH / 2U) * 4U) == 0xc864f010U);
    }
    s_wrap_packed = 0;
    mw_put_be32(mipmap, 1);
    mw_put_be32(mipmap + 4, MW_GL_TEXTURE_2D);
    assert(submit_single_command(c, MW_GENERATE_MIPMAP, mipmap, sizeof(mipmap)) == MW_STATUS_OK);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
    r = wrap_run(c);
    assert(r.reason == ZZ9K_MGL_FALLBACK_FRAMEBUFFER_TEXTURE);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 0U);

    wrap_upload(c, 1, 0x8058, 136U, 0);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "texture redefined by a regular upload");

    /* Framebuffer provenance alone does not force the CPU: this colour
     * fits RGBA4444 without losing any input bits. */
    assert(submit_single_command(c, MW_FRAMEBUFFER, target, sizeof(target)) == MW_STATUS_OK);
    mw_put_bef(clear + 4, 1.0f);
    mw_put_bef(clear + 8, 0.0f);
    mw_put_bef(clear + 12, 1.0f);
    mw_put_bef(clear + 16, 136.25f / 255.0f);
    assert(submit_single_command(c, MW_CLEAR, clear, sizeof(clear)) == MW_STATUS_OK);
    assert(submit_single_command(c, MW_FRAMEBUFFER, window_target, sizeof(window_target)) == MW_STATUS_OK);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "framebuffer texture exact in RGBA4444");
    wrap_close(c);
    printf("PASS: test_rasterix_framebuffer_texture_precision\n");
}

static void test_rasterix_border_class_and_format(void)
{
    border_class_run(RIX_DRV_TEXTURE_CAP_WRAP, s_wrap_kinds,
                     sizeof(s_wrap_kinds) / sizeof(s_wrap_kinds[0]));
    border_class_run(RIX_DRV_TEXTURE_CAP_WRAP | RIX_DRV_TEXTURE_CAP_TEXEL_LA, s_wrap_kinds_la88,
                     sizeof(s_wrap_kinds_la88) / sizeof(s_wrap_kinds_la88[0]));
    printf("PASS: test_rasterix_border_class_and_format\n");
}

/* GL_INTENSITY is an internal format only, so its data arrives as GL_LUMINANCE
 * or RGBA. The store holds (I, I, I, I) either way, which makes the texture
 * opaque only when every I is 255: without the LA88 capability that picks
 * RGB565, otherwise RGBA4444, and with it LA88 for every luminance class. */
static void test_rasterix_intensity_from_luminance_source(void)
{
    static const uint32_t caps[2] = { 0U, RIX_DRV_TEXTURE_CAP_TEXEL_LA };
    unsigned cap, kind, i;

    for (cap = 0U; cap < 2U; ++cap) {
        for (kind = 0U; kind < 4U; ++kind) {
            /* internal format, source format, opaque, expected pixel format */
            static const struct { uint32_t internal; uint32_t source; int opaque; } k[4] = {
                { 0x8049U, 0x1909U, 1 }, { 0x8049U, 0x1909U, 0 },
                { 0x1909U, 0x1908U, 0 }, { 0x190aU, 0x1908U, 0 }
            };
            const uint32_t expect[2][4] = { { 2U, 0U, 2U, 0U }, { 3U, 3U, 3U, 3U } };
            uint8_t texels[16 * 4];
            mw_ctx *c = wrap_open(caps[cap]);
            struct wrap_result r;
            uint32_t bytes = k[kind].source == 0x1909U ? 16U : 64U;

            for (i = 0U; i < 16U; ++i) {
                uint8_t value = (k[kind].opaque || (i & 1U)) ? 255U : 0U;

                if (k[kind].source == 0x1909U) {
                    texels[i] = value;
                } else {
                    texels[i * 4U] = value;
                    texels[i * 4U + 1U] = 17U;
                    texels[i * 4U + 2U] = 34U;
                    texels[i * 4U + 3U] = kind == 3U ? 136U : 255U;
                }
            }
            wire_image(c, 1, 0, k[kind].internal, 4, 4, k[kind].source, texels, bytes);
            wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
            wrap_stage(c, 0, 1, 1, MW_GL_MODULATE);
            wrap_state(c, MW_BLEND, 1);
            r = wrap_run(c);
            wrap_expect_hardware(&r, "intensity source");
            if (((r.word[0] >> 12) & 15U) != expect[cap][kind]) {
                fprintf(stderr, "FAIL intensity source cap=%u kind=%u format=%u\n", cap, kind,
                        (unsigned)((r.word[0] >> 12) & 15U));
                assert(0);
            }
            wrap_close(c);
        }
    }
    printf("PASS: test_rasterix_intensity_from_luminance_source\n");
}

static void wrap_float_param(mw_ctx *c, uint32_t name, uint32_t pname, float value)
{
    uint32_t bits;

    memcpy(&bits, &value, sizeof(bits));
    wire_param(c, name, pname, bits);
}

/* The capability covers the two wraps only: every other sampler extension
 * stays on the CPU, with or without a mirrored wrap beside it. */
static void test_rasterix_wrap_capability_keeps_lod_and_cube_on_cpu(void)
{
    static const uint8_t face[4] = { 255, 0, 0, 255 };
    unsigned variant, mirrored;
    unsigned face_index;

    for (variant = 0U; variant < 5U; ++variant) {
        for (mirrored = 0U; mirrored < 2U; ++mirrored) {
            mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
            struct wrap_result r;
            uint32_t wrap = mirrored ? MW_GL_MIRRORED_REPEAT : MW_GL_REPEAT;

            wrap_upload(c, 1, 0x1908, 136U, 0);
            wrap_params(c, 1, 0x2600U, wrap, wrap);
            wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
            r = wrap_run(c);
            wrap_expect_hardware(&r, "baseline");
            switch (variant) {
            case 0:
                wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_ANISOTROPY, 2.0f);
                break;
            case 1:
                wrap_float_param(c, 1, MW_GL_TEXTURE_MIN_LOD, 0.5f);
                break;
            case 2:
                wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_LOD, 0.5f);
                break;
            case 3:
                wire_param(c, 1, MW_GL_TEXTURE_MAX_LEVEL, 0U);
                break;
            default:
                wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
                break;
            }
            r = wrap_run(c);
            wrap_expect_cpu(&r, "lod");
            wrap_close(c);
        }
    }

    {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
        struct wrap_result r;

        for (face_index = 0U; face_index < 6U; ++face_index) {
            uint32_t bytes = wire_begin(MW_TEXTURE_CUBE_IMAGE_RAW, 60U + sizeof(face));

            mw_put_be32(s_wire + 24, 1U);
            mw_put_be32(s_wire + 28, face_index);
            mw_put_be32(s_wire + 32, 0U);
            mw_put_be32(s_wire + 36, 0x1908U);
            mw_put_be32(s_wire + 40, 1U);
            mw_put_be32(s_wire + 44, 1U);
            mw_put_be32(s_wire + 48, 0x1908U);
            mw_put_be32(s_wire + 52, 0x1401U);
            mw_put_be32(s_wire + 56, 1U);
            mw_put_be32(s_wire + 80, sizeof(face));
            memcpy(s_wire + 84, face, sizeof(face));
            assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
        }
        wrap_params(c, 1, 0x2600U, MW_GL_MIRRORED_REPEAT, MW_GL_MIRRORED_REPEAT);
        wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
        r = wrap_run(c);
        wrap_expect_cpu(&r, "cube");
        wrap_close(c);
    }
    printf("PASS: test_rasterix_wrap_capability_keeps_lod_and_cube_on_cpu\n");
}

/* A base image that was resampled to a power of two keeps the extended wraps
 * on the CPU; repeat on the same texture stays on the card. */
static void test_rasterix_wrap_resampled_base_stays_on_cpu(void)
{
    uint8_t texels[3 * 3 * 4];
    mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
    struct wrap_result r;
    unsigned i;

    for (i = 0U; i < sizeof(texels); ++i)
        texels[i] = (uint8_t)(i % 3U == 0U ? 255U : (i & 4U) ? 255U : 0U);
    wire_image(c, 1, 0, 0x1908, 3, 3, 0x1908, texels, sizeof(texels));
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "resampled repeat");
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_MIRRORED_REPEAT);
    r = wrap_run(c);
    wrap_expect_cpu(&r, "resampled mirrored");
    wrap_params(c, 1, 0x2600U, MW_GL_CLAMP_TO_BORDER, MW_GL_CLAMP);
    r = wrap_run(c);
    wrap_expect_cpu(&r, "resampled border");
    wrap_close(c);
    printf("PASS: test_rasterix_wrap_resampled_base_stays_on_cpu\n");
}

/* Pass 2 of the lightmap path samples texture 1.  The mirrored texture 1
 * reaches the second pass's texture word; texture 0 keeps its own. */
static void test_rasterix_wrap_lightmap_second_pass(void)
{
    static const uint32_t caps[] = { RIX_DRV_TEXTURE_CAP_WRAP, 0U };
    unsigned cap_index, variant;

    for (cap_index = 0U; cap_index < 2U; ++cap_index) {
        for (variant = 0U; variant < 3U; ++variant) {
            mw_ctx *c = wrap_open(caps[cap_index]);
            struct wrap_result r;

            wrap_upload(c, 1, 0x1908, 136U, 0); /* diffuse, RGBA4444 */
            /* Lightmap: RGB565 for variants 0 and 2, RGBA4444 for 1. */
            wrap_upload(c, 2, variant == 1U ? 0x1908 : 0x1907, variant == 1U ? 136U : 255U, 0);
            wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
            wrap_params(c, 2, 0x2601U, MW_GL_MIRRORED_REPEAT,
                        variant == 0U ? MW_GL_REPEAT : MW_GL_CLAMP_TO_BORDER);
            wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
            wrap_stage(c, 1, 2, 1, MW_GL_MODULATE);
            wrap_state(c, MW_DEPTH_TEST, 1);
            wrap_state(c, MW_DEPTH_FUNC, 0x0203U);
            wrap_state(c, MW_DEPTH_MASK, 1);
            wrap_state(c, MW_BLEND, variant == 2U);
            r = wrap_run(c);
            if (caps[cap_index] != 0U && variant != 2U) {
                uint32_t pass1 = 2U | (2U << 4) | WRAP_MAG_LINEAR | WRAP_BITS_MIRROR_S |
                                 (variant == 0U ? 0U : (WRAP_BITS_BORDER_T | WRAP_CLAMP_T)) |
                                 ((uint32_t)(variant == 1U ? RIX_TEXTURE_RGBA4444 :
                                                            RIX_TEXTURE_RGB565) << 12);

                assert(r.hardware == 1U && r.software == 0U && r.words == 2U);
                assert(r.word[0] == (2U | (2U << 4) | ((uint32_t)RIX_TEXTURE_RGBA4444 << 12)));
                assert(r.word[1] == pass1);
            } else {
                /* Without the capability, or with blending that shows the
                 * opaque border's alpha, the draw is a CPU draw. */
                assert(r.hardware == 0U && r.software == 1U);
                assert(r.reason == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
            }
            wrap_close(c);
        }
    }
    printf("PASS: test_rasterix_wrap_lightmap_second_pass\n");
}

/* A packed draw with a mirrored or border texture takes the card with the
 * capability and the CPU without it, like the object draw does. */
static void test_rasterix_wrap_packed_draw(void)
{
    static const uint32_t caps[] = { RIX_DRV_TEXTURE_CAP_WRAP, 0U };
    unsigned cap_index;

    s_wrap_packed = 1;
    for (cap_index = 0U; cap_index < 2U; ++cap_index) {
        mw_ctx *c = wrap_open(caps[cap_index]);
        struct wrap_result r;

        wrap_upload(c, 1, 0x1908, 136U, 0);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        wrap_params(c, 1, 0x2601U, MW_GL_REPEAT, MW_GL_REPEAT);
        r = wrap_run(c);
        wrap_expect_hardware(&r, "packed repeat");
        wrap_params(c, 1, 0x2601U, MW_GL_MIRRORED_REPEAT, MW_GL_CLAMP_TO_BORDER);
        r = wrap_run(c);
        if (caps[cap_index] != 0U) {
            wrap_expect_hardware(&r, "packed mirror border");
            assert(r.word[0] == (0x22U | WRAP_CLAMP_T | WRAP_MAG_LINEAR | WRAP_BITS_MIRROR_S |
                                 WRAP_BITS_BORDER_T));
        } else {
            wrap_expect_cpu(&r, "packed mirror border without capability");
        }
        wrap_close(c);
    }
    s_wrap_packed = 0;
    printf("PASS: test_rasterix_wrap_packed_draw\n");
}

/* ---- Level clamps and LOD bias on RasterIX (CSR TEXTURE bit 1) ----
 *
 * The wire path again: GL texture parameters and the unit bias arrive as
 * wire commands, and render-config register 19 is read back from the packet
 * the driver commits.  The texture is 16x16 with levels 0 to 4, each a solid
 * colour of its own.  A draw RasterIX refuses lands on the CPU renderer. */

#define LOD_NEAREST 0x2600U
#define LOD_NEAREST_MIPMAP_NEAREST 0x2700U
#define LOD_ALL 0x1fU /* levels 0 to 4 */

static void lod_wire_level(mw_ctx *c, uint32_t name, unsigned level)
{
    uint8_t texels[16 * 16 * 4];
    unsigned size = 16U >> level, i;

    for (i = 0U; i < size * size; ++i) {
        texels[i * 4U] = (level & 1U) ? 255U : 0U;
        texels[i * 4U + 1U] = (level & 2U) ? 255U : 0U;
        texels[i * 4U + 2U] = (level & 4U) ? 255U : 0U;
        texels[i * 4U + 3U] = 136U;
    }
    wire_image(c, name, level, 0x1908, size, size, 0x1908, texels, size * size * 4U);
}

/* The levels in `mask` (bit k is level k), in ascending order. */
static void lod_wire_levels(mw_ctx *c, uint32_t name, unsigned mask)
{
    unsigned level;

    for (level = 0U; level < 5U; ++level)
        if ((mask & (1U << level)) != 0U)
            lod_wire_level(c, name, level);
}

static void lod_wire_filters(mw_ctx *c, uint32_t name, uint32_t min_filter, uint32_t mag_filter)
{
    wire_param(c, name, 0x2801, min_filter);
    wire_param(c, name, 0x2800, mag_filter);
}

static void lod_wire_bias(mw_ctx *c, uint32_t unit, float bias)
{
    uint8_t payload[16];

    mw_put_be32(payload, MW_TEXTURE_LOD_BIAS);
    mw_put_be32(payload + 4, 2U);
    mw_put_be32(payload + 8, unit);
    mw_put_bef(payload + 12, bias);
    assert(submit_single_command(c, MW_STATE, payload, sizeof(payload)) == MW_STATUS_OK);
}

struct lod_wire_case {
    const char *name;
    uint32_t min_filter, mag_filter;
    unsigned levels;
    uint32_t base_level, max_level;
    float min_lod, max_lod, bias;
    uint32_t word;    /* register 19 */
};

static void lod_expect(const struct wrap_result *r, const char *what, uint32_t texture_word,
                       uint32_t lod_word)
{
    wrap_expect_hardware(r, what);
    if (r->lods != 1U || r->lod[0] != lod_word || r->word[0] != texture_word) {
        fprintf(stderr, "FAIL %s: texture word %08x (expected %08x), %u register 19 writes, "
                "word %08x (expected %08x)\n", what, (unsigned)r->word[0],
                (unsigned)texture_word, r->lods, (unsigned)r->lod[0], (unsigned)lod_word);
        assert(0);
    }
}

static void lod_expect_cpu(const struct wrap_result *r, const char *what, uint32_t reason)
{
    if (r->hardware != 0U || r->software != 1U || r->words != 0U || r->lods != 0U ||
        r->reason != reason) {
        fprintf(stderr, "FAIL %s: hw=%u sw=%u reason=%u (expected %u) texture words=%u "
                "register 19 writes=%u\n", what, r->hardware, r->software, (unsigned)r->reason,
                (unsigned)reason, r->words, r->lods);
        assert(0);
    }
}

static void test_rasterix_lod_register_words(void)
{
    const uint32_t nearest = LOD_NEAREST, mip = LOD_NEAREST_MIPMAP_NEAREST;
    const struct lod_wire_case cases[] = {
        { "default flat", nearest, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 0.0f, 0x0U },
        { "default mip", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 0.0f, 0x0U },
        { "base 2 flat", nearest, nearest, LOD_ALL, 2U, 1000U, -1000.0f, 1000.0f, 0.0f,
          0x80008022U },
        { "base 3 flat, levels 1 and 2 never defined", nearest, nearest, 0x19U, 3U, 1000U,
          -1000.0f, 1000.0f, 0.0f, 0x80008033U },
        { "base 1 mip", mip, nearest, LOD_ALL, 1U, 1000U, -1000.0f, 1000.0f, 0.0f, 0x80008041U },
        { "base 2 mip, level 1 never defined", mip, nearest, 0x1dU, 2U, 1000U, -1000.0f,
          1000.0f, 0.0f, 0x80008042U },
        { "max level 2 mip", mip, nearest, LOD_ALL, 0U, 2U, -1000.0f, 1000.0f, 0.0f,
          0x80008020U },
        { "max level 2 mip, levels 3 and 4 never defined", mip, nearest, 0x07U, 0U, 2U,
          -1000.0f, 1000.0f, 0.0f, 0x80008020U },
        { "min lod 0.6 max lod 2.4", mip, nearest, LOD_ALL, 0U, 1000U, 0.6f, 2.4f, 0.0f,
          0x80008021U },
        { "min lod 1.5", mip, nearest, LOD_ALL, 0U, 1000U, 1.5f, 1000.0f, 0.0f, 0x80008042U },
        { "max lod 1.5", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1.5f, 0.0f, 0x80008020U },
        { "max lod 0.2", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 0.2f, 0.0f, 0x80008000U },
        { "min lod above max lod", mip, nearest, LOD_ALL, 0U, 1000U, 3.0f, 1.0f, 0.0f,
          0x80008040U },
        { "negative lods", mip, nearest, LOD_ALL, 0U, 1000U, -2.0f, -0.7f, 0.0f, 0x80008000U },
        { "flat ignores lod range", nearest, nearest, LOD_ALL, 0U, 1000U, 2.0f, 3.0f, 0.0f,
          0x0U },
        { "flat ignores bias", nearest, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 3.0f,
          0x0U },
        { "bias +0.5", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 0.5f, 0x8000b540U },
        { "bias -0.25", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, -0.25f,
          0x803fd740U },
        { "bias -1.5", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, -1.5f, 0x803eb540U },
        { "bias +0.999 carries", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 0.999f,
          0x80018040U },
        /* The CPU renderer limits the bias to the range it reports (8). */
        { "bias +8", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 8.0f, 0x80088040U },
        { "bias +12 limited", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 12.0f,
          0x80088040U },
        { "bias -12 limited", mip, nearest, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, -12.0f,
          0x80388040U },
        { "base 1, lod range and bias", mip, nearest, LOD_ALL, 1U, 1000U, 0.0f, 2.0f, 1.0f,
          0x80018031U },
    };
    size_t index;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        const struct lod_wire_case *test = &cases[index];
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
        struct wrap_result r;
        int mipmapped = test->min_filter == mip;

        lod_wire_levels(c, 1, test->levels);
        lod_wire_filters(c, 1, test->min_filter, test->mag_filter);
        wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, test->base_level);
        wire_param(c, 1, MW_GL_TEXTURE_MAX_LEVEL, test->max_level);
        wrap_float_param(c, 1, MW_GL_TEXTURE_MIN_LOD, test->min_lod);
        wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_LOD, test->max_lod);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        lod_wire_bias(c, 0U, test->bias);
        r = wrap_run(c);
        lod_expect(&r, test->name, 0x44U | (mipmapped ? 0x800U : 0U), test->word);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_lod_register_words\n");
}

/* Parameter changes between draws reach the next draw, and a later change
 * does not alter a draw that was already recorded. */
static void test_rasterix_lod_follows_parameter_changes(void)
{
    mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
    struct wrap_result r;

    lod_wire_levels(c, 1, LOD_ALL);
    lod_wire_filters(c, 1, LOD_NEAREST, LOD_NEAREST);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    lod_expect(&r, "default", 0x44U, 0x0U);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 2U);
    r = wrap_run(c);
    lod_expect(&r, "base 2", 0x44U, 0x80008022U);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 3U);
    r = wrap_run(c);
    lod_expect(&r, "base 3", 0x44U, 0x80008033U);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 0U);
    r = wrap_run(c);
    lod_expect(&r, "base 0 again", 0x44U, 0x0U);
    wrap_close(c);

    /* Record a draw with base 2, then change what the next draw would use
     * before the card is fed. */
    c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
    lod_wire_levels(c, 1, LOD_ALL);
    lod_wire_filters(c, 1, LOD_NEAREST, LOD_NEAREST);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 2U);
    minigl_raster_reset_frame_counters();
    s_lod_word_count = 0U;
    s_texture_word_count = 0U;
    s_capture_texture_words = 1;
    wrap_draw(c);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 3U);
    lod_wire_filters(c, 1, LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
    lod_wire_bias(c, 0U, 2.0f);
    (void)minigl_raster_finish();
    s_capture_texture_words = 0;
    assert(minigl_raster_draws_hardware() == 1U && minigl_raster_draws_software() == 0U);
    assert(s_lod_word_count == 1U && s_lod_words[0] == 0x80008022U);
    assert(s_texture_word_count == 1U && s_texture_words[0] == 0x44U);
    wrap_close(c);
    printf("PASS: test_rasterix_lod_follows_parameter_changes\n");
}

/* A wrap that returns to GL_REPEAT in a later frame clears the mirror bit
 * of the next texture word. */
static void test_rasterix_wrap_returns_to_repeat(void)
{
    mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP | RIX_DRV_TEXTURE_CAP_LOD);
    struct wrap_result r;

    wrap_upload(c, 1, 0x1908, 136U, 0);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wrap_params(c, 1, 0x2600U, MW_GL_MIRRORED_REPEAT, MW_GL_REPEAT);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "mirrored S");
    assert(r.word[0] == 0x00010022U);
    wire_param(c, 1, MW_GL_TEXTURE_WRAP_S, MW_GL_REPEAT);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "repeat again");
    assert(r.word[0] == 0x00000022U);
    wrap_close(c);
    printf("PASS: test_rasterix_wrap_returns_to_repeat\n");
}

/* Without the capability nothing about the routing changes: register 19 is
 * never written, a texture with LOD controls or a unit with a bias is a CPU
 * draw for the reason it always was, and a default texture is a card draw. */
static void test_rasterix_lod_without_capability(void)
{
    static const uint32_t caps[] = { 0U, RIX_DRV_TEXTURE_CAP_WRAP };
    unsigned cap_index, variant;

    for (cap_index = 0U; cap_index < 2U; ++cap_index) {
        for (variant = 0U; variant < 7U; ++variant) {
            mw_ctx *c = wrap_open(caps[cap_index]);
            struct wrap_result r;

            lod_wire_levels(c, 1, LOD_ALL);
            lod_wire_filters(c, 1, LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
            wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
            r = wrap_run(c);
            wrap_expect_hardware(&r, "default");
            assert(r.lods == 0U && r.word[0] == 0x844U);
            switch (variant) {
            case 0: wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U); break;
            case 1: wire_param(c, 1, MW_GL_TEXTURE_MAX_LEVEL, 2U); break;
            case 2: wrap_float_param(c, 1, MW_GL_TEXTURE_MIN_LOD, 1.0f); break;
            case 3: wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_LOD, 3.0f); break;
            case 4: lod_wire_bias(c, 0U, 1.0f); break;
            case 5: lod_wire_bias(c, 0U, -0.5f); break;
            default:
                lod_wire_filters(c, 1, LOD_NEAREST, LOD_NEAREST);
                wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 2U);
                break;
            }
            r = wrap_run(c);
            lod_expect_cpu(&r, "lod without capability", ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
            wrap_close(c);
        }
    }
    printf("PASS: test_rasterix_lod_without_capability\n");
}

/* Anisotropy and cube maps stay on the CPU with the capability, alone or
 * beside LOD controls; so does a base level that selects no image. */
static void test_rasterix_lod_cpu_cases(void)
{
    static const uint8_t face[4] = { 255, 0, 0, 255 };
    unsigned variant, face_index;

    for (variant = 0U; variant < 7U; ++variant) {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
        struct wrap_result r;

        lod_wire_levels(c, 1, variant == 6U ? 0x1cU : variant == 5U ? 0x03U : LOD_ALL);
        lod_wire_filters(c, 1, variant == 4U || variant == 5U ? LOD_NEAREST :
                         LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        if (variant != 6U) {
            r = wrap_run(c);
            wrap_expect_hardware(&r, "baseline");
        }
        switch (variant) {
        case 0:
            wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_ANISOTROPY, 2.0f);
            break;
        case 1:
            wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_ANISOTROPY, 4.0f);
            wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
            break;
        case 2:
            /* Base level above the max level: the CPU samples nothing. */
            wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 3U);
            wire_param(c, 1, MW_GL_TEXTURE_MAX_LEVEL, 1U);
            break;
        case 3:
            /* A base level the texture has no image for. */
            wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 7U);
            break;
        case 4:
            wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 2U);
            wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_ANISOTROPY, 2.0f);
            break;
        case 5:
            /* Level 2 was never defined. */
            wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 2U);
            break;
        default:
            /* Level 0 was never defined: the texture has no stored size. */
            wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 2U);
            break;
        }
        r = wrap_run(c);
        if (variant == 6U)
            assert(r.hardware == 0U && r.software == 1U && r.lods == 0U);
        else
            lod_expect_cpu(&r, "cpu case", ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
        wrap_close(c);
    }

    {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
        struct wrap_result r;

        for (face_index = 0U; face_index < 6U; ++face_index) {
            uint32_t bytes = wire_begin(MW_TEXTURE_CUBE_IMAGE_RAW, 60U + sizeof(face));

            mw_put_be32(s_wire + 24, 1U);
            mw_put_be32(s_wire + 28, face_index);
            mw_put_be32(s_wire + 32, 0U);
            mw_put_be32(s_wire + 36, 0x1908U);
            mw_put_be32(s_wire + 40, 1U);
            mw_put_be32(s_wire + 44, 1U);
            mw_put_be32(s_wire + 48, 0x1908U);
            mw_put_be32(s_wire + 52, 0x1401U);
            mw_put_be32(s_wire + 56, 1U);
            mw_put_be32(s_wire + 80, sizeof(face));
            memcpy(s_wire + 84, face, sizeof(face));
            assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
        }
        wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
        r = wrap_run(c);
        lod_expect_cpu(&r, "cube", ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_lod_cpu_cases\n");
}

/* A mipmapped texture whose chain is not resident for the levels a draw
 * samples is a CPU draw with the texture filter reason; levels outside the
 * base to last range may be missing. */
static void test_rasterix_lod_incomplete_chain(void)
{
    static const struct {
        const char *name;
        unsigned levels;
        uint32_t base_level, max_level;
        float bias;
        int hardware;
    } cases[] = {
        { "default chain, level 3 missing", 0x17U, 0U, 1000U, 0.0f, 0 },
        { "default chain, level 3 missing, bias", 0x17U, 0U, 1000U, 1.0f, 0 },
        { "max level 2, level 3 missing", 0x17U, 0U, 2U, 0.0f, 1 },
        { "base 2, level 3 missing", 0x17U, 2U, 1000U, 0.0f, 0 },
        { "base 2 max level 2, levels 3 and 4 missing", 0x07U, 2U, 2U, 0.0f, 1 },
        { "base 3, levels 1 and 2 missing", 0x19U, 3U, 1000U, 0.0f, 1 },
    };
    size_t index;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
        struct wrap_result r;

        lod_wire_levels(c, 1, cases[index].levels);
        lod_wire_filters(c, 1, LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
        wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, cases[index].base_level);
        wire_param(c, 1, MW_GL_TEXTURE_MAX_LEVEL, cases[index].max_level);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        lod_wire_bias(c, 0U, cases[index].bias);
        r = wrap_run(c);
        if (cases[index].hardware) {
            wrap_expect_hardware(&r, cases[index].name);
            assert(r.lods == 1U);
        } else {
            lod_expect_cpu(&r, cases[index].name, ZZ9K_MGL_FALLBACK_TEXTURE_FILTER);
        }
        wrap_close(c);
    }
    printf("PASS: test_rasterix_lod_incomplete_chain\n");
}

/* GL_COMBINE on unit 0 takes a base level without mipmapping, as it takes
 * every non-mipmapped texture; with mipmapping it stays on the CPU, for a
 * default texture and for LOD controls alike. */
static void test_rasterix_lod_combine(void)
{
    static const struct {
        const char *name;
        uint32_t min_filter;
        uint32_t base_level;
        float min_lod;
        float bias;
        int hardware;
        uint32_t word;
    } cases[] = {
        { "default flat", LOD_NEAREST, 0U, -1000.0f, 0.0f, 1, 0x0U },
        { "base 2 flat", LOD_NEAREST, 2U, -1000.0f, 0.0f, 1, 0x80008022U },
        { "base 2 flat with bias", LOD_NEAREST, 2U, -1000.0f, 1.0f, 1, 0x80008022U },
        { "bias alone, flat", LOD_NEAREST, 0U, -1000.0f, 1.0f, 1, 0x0U },
        { "min lod alone, flat", LOD_NEAREST, 0U, 1.0f, 0.0f, 1, 0x0U },
        { "default mip", LOD_NEAREST_MIPMAP_NEAREST, 0U, -1000.0f, 0.0f, 0, 0x0U },
        { "base 1 mip", LOD_NEAREST_MIPMAP_NEAREST, 1U, -1000.0f, 0.0f, 0, 0x0U },
        { "bias mip", LOD_NEAREST_MIPMAP_NEAREST, 0U, -1000.0f, 1.0f, 0, 0x0U },
    };
    size_t index;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
        struct wrap_result r;

        lod_wire_levels(c, 1, LOD_ALL);
        lod_wire_filters(c, 1, cases[index].min_filter, LOD_NEAREST);
        wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, cases[index].base_level);
        wrap_float_param(c, 1, MW_GL_TEXTURE_MIN_LOD, cases[index].min_lod);
        wrap_stage(c, 0, 1, 1, MW_GL_COMBINE);
        wrap_combine_texture(c);
        lod_wire_bias(c, 0U, cases[index].bias);
        r = wrap_run(c);
        if (cases[index].hardware) {
            lod_expect(&r, cases[index].name, 0x44U, cases[index].word);
        } else {
            lod_expect_cpu(&r, cases[index].name, ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
        }
        wrap_close(c);
    }
    printf("PASS: test_rasterix_lod_combine\n");
}

/* GL_LINEAR_MIPMAP_LINEAR with GL_LINEAR and GL_NEAREST_MIPMAP_LINEAR with
 * GL_NEAREST are card draws on an image with the TRILINEAR capability, which
 * sets bit 30 of register 19 and needs its level range: the register is
 * enabled even for a default texture, and a min or max LOD between two
 * levels stays on the CPU because the register holds whole levels.  Without
 * the capability the routing is what it was. */
#define TRI_LINEAR 0x2601U
#define TRI_NEAREST_MIPMAP_LINEAR 0x2702U
#define TRI_LINEAR_MIPMAP_LINEAR 0x2703U
#define TRI_CAP (RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_TRILINEAR)
#define TRI_LL_TEXTURE_WORD 0xc44U
#define TRI_NN_TEXTURE_WORD 0x844U

static void test_rasterix_trilinear_routing(void)
{
    static const uint32_t filter = ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
    static const uint32_t gl13 = ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    static const struct {
        const char *name;
        uint32_t cap, min_filter, mag_filter;
        unsigned levels;
        uint32_t base_level, max_level;
        float min_lod, max_lod, bias;
        int combine;
        int hardware;
        uint32_t texture_word, lod_word, reason;
    } cases[] = {
        { "linear, default texture", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, LOD_ALL, 0U,
          1000U, -1000.0f, 1000.0f, 0.0f, 0, 1, TRI_LL_TEXTURE_WORD, 0xc0008040U, 0U },
        { "nearest, default texture", TRI_CAP, TRI_NEAREST_MIPMAP_LINEAR, LOD_NEAREST, LOD_ALL,
          0U, 1000U, -1000.0f, 1000.0f, 0.0f, 0, 1, TRI_NN_TEXTURE_WORD, 0xc0008040U, 0U },
        { "linear, base 1", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, LOD_ALL, 1U, 1000U,
          -1000.0f, 1000.0f, 0.0f, 0, 1, TRI_LL_TEXTURE_WORD, 0xc0008041U, 0U },
        { "linear, max level 2", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, LOD_ALL, 0U, 2U,
          -1000.0f, 1000.0f, 0.0f, 0, 1, TRI_LL_TEXTURE_WORD, 0xc0008020U, 0U },
        { "linear, whole lod range 1 to 3", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR,
          LOD_ALL, 0U, 1000U, 1.0f, 3.0f, 0.0f, 0, 1, TRI_LL_TEXTURE_WORD, 0xc0008031U, 0U },
        { "linear, whole lod range past the chain", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR,
          LOD_ALL, 0U, 1000U, 2.0f, 100.0f, 0.0f, 0, 1, TRI_LL_TEXTURE_WORD, 0xc0008042U, 0U },
        { "linear, negative lod range", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, LOD_ALL,
          0U, 1000U, -3.0f, -1.0f, 0.0f, 0, 1, TRI_LL_TEXTURE_WORD, 0xc0008000U, 0U },
        { "nearest, bias +0.5", TRI_CAP, TRI_NEAREST_MIPMAP_LINEAR, LOD_NEAREST, LOD_ALL, 0U,
          1000U, -1000.0f, 1000.0f, 0.5f, 0, 1, TRI_NN_TEXTURE_WORD, 0xc000b540U, 0U },
        { "linear, bias -1.5", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, LOD_ALL, 0U, 1000U,
          -1000.0f, 1000.0f, -1.5f, 0, 1, TRI_LL_TEXTURE_WORD, 0xc03eb540U, 0U },
        { "linear, base 1 with lod range and bias", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR,
          TRI_LINEAR, LOD_ALL, 1U, 1000U, 0.0f, 2.0f, 1.0f, 0, 1, TRI_LL_TEXTURE_WORD,
          0xc0018031U, 0U },
        /* The CPU applies no range when the minimum is above the maximum. */
        { "fractional lods, min above max", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR,
          LOD_ALL, 0U, 1000U, 3.5f, 1.5f, 0.0f, 0, 1, TRI_LL_TEXTURE_WORD, 0xc0008040U, 0U },
        /* A clamp between two levels cannot be held by the register. */
        { "fractional min lod", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, LOD_ALL, 0U,
          1000U, 1.5f, 1000.0f, 0.0f, 0, 0, 0U, 0U, filter },
        { "fractional max lod", TRI_CAP, TRI_NEAREST_MIPMAP_LINEAR, LOD_NEAREST, LOD_ALL, 0U,
          1000U, -1000.0f, 2.5f, 0.0f, 0, 0, 0U, 0U, filter },
        { "small fractional lods", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, LOD_ALL, 0U,
          1000U, 0.25f, 0.75f, 0.0f, 0, 0, 0U, 0U, filter },
        /* The TMU's filter bit is shared by both levels and magnification.
         * This triangle is minified throughout, so it is drawn with the
         * minification filter alone (MiniGLRixFilterSplit). */
        { "linear mip with nearest magnification", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR,
          LOD_NEAREST, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 0.0f, 0, 1, TRI_LL_TEXTURE_WORD,
          0xc0008040U, 0U },
        { "nearest mip with linear magnification", TRI_CAP, TRI_NEAREST_MIPMAP_LINEAR,
          TRI_LINEAR, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 0.0f, 0, 1, TRI_NN_TEXTURE_WORD,
          0xc0008040U, 0U },
        { "level 3 missing", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, 0x17U, 0U, 1000U,
          -1000.0f, 1000.0f, 0.0f, 0, 0, 0U, 0U, filter },
        { "max level 2, level 3 missing", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, 0x17U,
          0U, 2U, -1000.0f, 1000.0f, 0.0f, 0, 1, TRI_LL_TEXTURE_WORD, 0xc0008020U, 0U },
        /* GL_COMBINE keeps its rule: a mipmapped texture above 1x1 is a CPU draw. */
        { "combine", TRI_CAP, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, LOD_ALL, 0U, 1000U,
          -1000.0f, 1000.0f, 0.0f, 1, 0, 0U, 0U, gl13 },
        /* Images without the capability keep both filters on the CPU. */
        { "LOD capability only, linear", RIX_DRV_TEXTURE_CAP_LOD, TRI_LINEAR_MIPMAP_LINEAR,
          TRI_LINEAR, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 0.0f, 0, 0, 0U, 0U, filter },
        { "LOD capability only, nearest", RIX_DRV_TEXTURE_CAP_LOD, TRI_NEAREST_MIPMAP_LINEAR,
          LOD_NEAREST, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 0.0f, 0, 0, 0U, 0U, filter },
        { "no capability", 0U, TRI_LINEAR_MIPMAP_LINEAR, TRI_LINEAR, LOD_ALL, 0U, 1000U,
          -1000.0f, 1000.0f, 0.0f, 0, 0, 0U, 0U, filter },
        { "capability bit without LOD", RIX_DRV_TEXTURE_CAP_TRILINEAR, TRI_LINEAR_MIPMAP_LINEAR,
          TRI_LINEAR, LOD_ALL, 0U, 1000U, -1000.0f, 1000.0f, 0.0f, 0, 0, 0U, 0U, filter },
    };
    size_t index;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        mw_ctx *c = wrap_open(cases[index].cap);
        struct wrap_result r;

        lod_wire_levels(c, 1, cases[index].levels);
        lod_wire_filters(c, 1, cases[index].min_filter, cases[index].mag_filter);
        wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, cases[index].base_level);
        wire_param(c, 1, MW_GL_TEXTURE_MAX_LEVEL, cases[index].max_level);
        wrap_float_param(c, 1, MW_GL_TEXTURE_MIN_LOD, cases[index].min_lod);
        wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_LOD, cases[index].max_lod);
        wrap_stage(c, 0, 1, 1, cases[index].combine ? MW_GL_COMBINE : MW_GL_REPLACE);
        if (cases[index].combine)
            wrap_combine_texture(c);
        lod_wire_bias(c, 0U, cases[index].bias);
        r = wrap_run(c);
        if (cases[index].hardware)
            lod_expect(&r, cases[index].name, cases[index].texture_word, cases[index].lod_word);
        else
            lod_expect_cpu(&r, cases[index].name, cases[index].reason);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_trilinear_routing\n");
}

/* The second pass of the lightmap path samples unit 1's texture with unit 1's
 * bias and that texture's LOD controls; the first pass keeps unit 0's. */
static void test_rasterix_lod_lightmap_second_pass(void)
{
    static const struct {
        const char *name;
        float bias0, bias1;
        uint32_t base1;
        unsigned levels1;
        int hardware;
        uint32_t word0, word1;
    } cases[] = {
        { "biases on both units", -1.0f, 0.5f, 0U, LOD_ALL, 1, 0x803f8040U, 0x8000b540U },
        { "bias on unit 1 only", 0.0f, 0.5f, 0U, LOD_ALL, 1, 0x0U, 0x8000b540U },
        { "bias on unit 0 only", -0.25f, 0.0f, 0U, LOD_ALL, 1, 0x803fd740U, 0x0U },
        { "base level on unit 1", 0.0f, 0.5f, 1U, LOD_ALL, 1, 0x0U, 0x8000b541U },
        { "base level on unit 1, chain incomplete", 0.0f, 0.5f, 1U, 0x17U, 0, 0x0U, 0x0U },
    };
    size_t index;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
        struct wrap_result r;

        lod_wire_levels(c, 1, LOD_ALL);
        lod_wire_levels(c, 2, cases[index].levels1);
        lod_wire_filters(c, 1, LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
        lod_wire_filters(c, 2, LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
        wire_param(c, 2, MW_GL_TEXTURE_BASE_LEVEL, cases[index].base1);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        wrap_stage(c, 1, 2, 1, MW_GL_MODULATE);
        lod_wire_bias(c, 0U, cases[index].bias0);
        lod_wire_bias(c, 1U, cases[index].bias1);
        wrap_state(c, MW_DEPTH_TEST, 1);
        wrap_state(c, MW_DEPTH_FUNC, 0x0203U);
        wrap_state(c, MW_DEPTH_MASK, 1);
        r = wrap_run(c);
        if (cases[index].hardware) {
            if (r.hardware != 1U || r.software != 0U || r.words != 2U || r.lods != 2U ||
                r.lod[0] != cases[index].word0 || r.lod[1] != cases[index].word1) {
                fprintf(stderr, "FAIL %s: hw=%u sw=%u words=%u lods=%u %08x %08x\n",
                        cases[index].name, r.hardware, r.software, r.words, r.lods,
                        (unsigned)r.lod[0], (unsigned)r.lod[1]);
                assert(0);
            }
        } else {
            assert(r.hardware == 0U && r.software == 1U && r.lods == 0U);
            assert(r.reason == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
        }
        wrap_close(c);
    }
    printf("PASS: test_rasterix_lod_lightmap_second_pass\n");
}

/* A packed draw takes the card with a bias or LOD controls, and the CPU
 * without the capability, like the object draw does. */
static void test_rasterix_lod_packed_draw(void)
{
    static const uint32_t caps[] = { RIX_DRV_TEXTURE_CAP_LOD, 0U };
    unsigned cap_index;

    s_wrap_packed = 1;
    for (cap_index = 0U; cap_index < 2U; ++cap_index) {
        mw_ctx *c = wrap_open(caps[cap_index]);
        struct wrap_result r;

        lod_wire_levels(c, 1, LOD_ALL);
        lod_wire_filters(c, 1, LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        r = wrap_run(c);
        wrap_expect_hardware(&r, "packed default");
        lod_wire_bias(c, 0U, 1.0f);
        wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
        r = wrap_run(c);
        if (caps[cap_index] != 0U)
            lod_expect(&r, "packed bias and base", 0x844U, 0x80018041U);
        else
            lod_expect_cpu(&r, "packed without capability", ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
        wrap_close(c);
    }
    s_wrap_packed = 0;
    printf("PASS: test_rasterix_lod_packed_draw\n");
}

/* ---- Texture coordinates beyond +-4 ----
 *
 * RasterIX setup subtracts whole tiles from coordinates beyond +-4, which
 * only a repeating axis survives.  Every vertex of the triangle carries one
 * coordinate, so the S/Q and T/Q of a descriptor are that coordinate itself
 * wherever the triangle is sampled; a subtracted tile shows as a shift of the
 * ratio.  5.25 on a mirrored axis would become 0.25 and sample the mirror
 * image, and a border axis would sample the image instead of the border. */

static int wrap_ratio_matches(unsigned index, float s, float t)
{
    float bound_s = 1e-4f * (fabsf(s) > 1.0f ? fabsf(s) : 1.0f);
    float bound_t = 1e-4f * (fabsf(t) > 1.0f ? fabsf(t) : 1.0f);

    return fabsf(s_descriptor_ratio[index][0] - s) <= bound_s &&
           fabsf(s_descriptor_ratio[index][1] - t) <= bound_t;
}

static unsigned wrap_ratio_count(float s, float t)
{
    unsigned index, count = 0U;

    for (index = 0U; index < s_descriptor_count; ++index)
        count += (unsigned)wrap_ratio_matches(index, s, t);
    return count;
}

static void wrap_expect_ratio(const char *what, float s, float t)
{
    if (s_descriptor_count == 0U || wrap_ratio_count(s, t) != s_descriptor_count) {
        unsigned index;

        fprintf(stderr, "FAIL %s: expected texture coordinate (%g, %g) in %u descriptors\n",
                what, s, t, s_descriptor_count);
        for (index = 0U; index < s_descriptor_count; ++index)
            fprintf(stderr, "  descriptor %u: (%g, %g)\n", index,
                    s_descriptor_ratio[index][0], s_descriptor_ratio[index][1]);
        assert(0);
    }
}

static void test_rasterix_wrap_large_coordinates(void)
{
    static const struct {
        const char *name;
        uint32_t wrap_s, wrap_t;
        float s, t;
    } cases[] = {
        { "mirror both", MW_GL_MIRRORED_REPEAT, MW_GL_MIRRORED_REPEAT, 5.25f, -5.75f },
        { "mirror S, repeat T", MW_GL_MIRRORED_REPEAT, MW_GL_REPEAT, 5.25f, -5.75f },
        { "mirror S, clamp T", MW_GL_MIRRORED_REPEAT, MW_GL_CLAMP, 6.5f, 7.25f },
        { "border both", MW_GL_CLAMP_TO_BORDER, MW_GL_CLAMP_TO_BORDER, 5.25f, -5.75f },
        { "repeat S, border T", MW_GL_REPEAT, MW_GL_CLAMP_TO_BORDER, -9.5f, 5.25f },
        { "mirror S, border T", MW_GL_MIRRORED_REPEAT, MW_GL_CLAMP_TO_BORDER, 200.25f, -6.5f },
        { "border, far inside the range", MW_GL_CLAMP_TO_BORDER, MW_GL_MIRRORED_REPEAT,
          20000.5f, -20000.5f },
    };
    unsigned packed, index;

    for (packed = 0U; packed < 2U; ++packed) {
        s_wrap_packed = (int)packed;
        for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
            const float st[3][2] = { { cases[index].s, cases[index].t },
                                     { cases[index].s, cases[index].t },
                                     { cases[index].s, cases[index].t } };
            mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
            struct wrap_result r;

            wrap_upload(c, 1, 0x1908, 136U, 0);
            wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
            wrap_params(c, 1, 0x2600U, cases[index].wrap_s, cases[index].wrap_t);
            s_wrap_st = st;
            r = wrap_run(c);
            s_wrap_st = NULL;
            wrap_expect_hardware(&r, cases[index].name);
            wrap_expect_ratio(cases[index].name, cases[index].s, cases[index].t);
            wrap_close(c);
        }
    }
    s_wrap_packed = 0;
    printf("PASS: test_rasterix_wrap_large_coordinates\n");
}

/* The second pass of the lightmap path takes the lightmap's own coordinates
 * and wraps; the diffuse pass of repeating axes keeps the tile subtraction.
 * A coordinate on a mirrored or border axis beyond what the TMU holds stays
 * on the CPU, and so does nothing else about a repeating axis. */
static void test_rasterix_wrap_large_coordinates_second_pass(void)
{
    static const float st[3][2] = { { 5.25f, -5.75f }, { 5.25f, -5.75f }, { 5.25f, -5.75f } };
    static const float far_st[3][2] = { { 40000.0f, 0.5f }, { 40000.0f, 0.5f },
                                        { 40000.0f, 0.5f } };
    static const uint32_t extended[] = { MW_GL_MIRRORED_REPEAT, MW_GL_CLAMP_TO_BORDER };
    unsigned index;
    mw_ctx *c;
    struct wrap_result r;

    for (index = 0U; index < 2U; ++index) {
        c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
        wrap_upload(c, 1, 0x1908, 136U, 0);
        wrap_upload(c, 2, 0x1908, 136U, 0);
        wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_params(c, 2, 0x2601U, extended[index], extended[index]);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        wrap_stage(c, 1, 2, 1, MW_GL_MODULATE);
        wrap_state(c, MW_DEPTH_TEST, 1);
        wrap_state(c, MW_DEPTH_FUNC, 0x0203U);
        wrap_state(c, MW_DEPTH_MASK, 1);
        s_wrap_st = st;
        r = wrap_run(c);
        s_wrap_st = NULL;
        assert(r.hardware == 1U && r.software == 0U && r.words == 2U);
        /* The repeating diffuse pass drops the tiles as it always did, the
         * lightmap pass keeps its coordinate. */
        assert(s_descriptor_count == 2U);
        assert(wrap_ratio_count(0.25f, -0.75f) == 1U);
        assert(wrap_ratio_count(5.25f, -5.75f) == 1U);
        /* Beyond the range of a mirrored or border axis. */
        s_wrap_st = far_st;
        r = wrap_run(c);
        s_wrap_st = NULL;
        assert(r.hardware == 0U && r.software == 1U);
        wrap_close(c);
    }

    /* One draw alone, past the range of a border axis; a repeating axis
     * takes any coordinate. */
    c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
    wrap_upload(c, 1, 0x1908, 136U, 0);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wrap_params(c, 1, 0x2600U, MW_GL_CLAMP_TO_BORDER, MW_GL_REPEAT);
    s_wrap_st = far_st;
    r = wrap_run(c);
    assert(r.hardware == 0U && r.software == 1U);
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    r = wrap_run(c);
    s_wrap_st = NULL;
    wrap_expect_hardware(&r, "repeat far coordinate");
    wrap_close(c);

    /* Without the capability repeat keeps the tile subtraction. */
    c = wrap_open(0U);
    wrap_upload(c, 1, 0x1908, 136U, 0);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    s_wrap_st = st;
    r = wrap_run(c);
    s_wrap_st = NULL;
    wrap_expect_hardware(&r, "repeat without capability");
    wrap_expect_ratio("repeat without capability", 0.25f, -0.75f);
    wrap_close(c);
    printf("PASS: test_rasterix_wrap_large_coordinates_second_pass\n");
}

/* A repeating draw whose triangle spans many repeats.  The planes hold the
 * coordinates times w / |w|.  The TMU's S3.28 accumulators wrap at 8 and its
 * perspective unit at 27.7 repeats for equal w: past either the texture jumps
 * by a fraction of a repeat and the mip level selection reads the step across
 * the jump at the pixel before it.  Spans the unit holds are centred and
 * scaled.  A wider triangle is drawn as several descriptors, each cut to a
 * rectangle where its coordinates fit, centred there (hardware 2); one that
 * needs more rectangles than the backend allows stays on the CPU. */
static void test_rasterix_repeat_span_stays_in_range(void)
{
    static const struct {
        float st[3][2];
        int hardware;
    } spans[] = {
        { { { 13.0f, 26.0f }, { 0.0f, 0.0f }, { 26.0f, 0.0f } }, 1 },
        { { { 0.0f, 0.0f }, { 52.0f, 0.0f }, { 52.0f, 52.0f } }, 1 },
        { { { -13.0f, 13.0f }, { 13.0f, 13.0f }, { 13.0f, -13.0f } }, 1 },
        { { { 7.0f, 56.0f }, { 0.0f, 0.0f }, { 56.0f, 0.0f } }, 2 },
        { { { 1000.5f, 0.0f }, { 0.0f, 1000.5f }, { 500.25f, 500.25f } }, 0 },
    };
    static const float small[3][2] = { { 0.5f, 5.25f }, { 0.0f, 0.0f }, { 5.0f, 0.0f } };
    unsigned index;
    mw_ctx *c;
    struct wrap_result r;

    for (index = 0U; index < sizeof(spans) / sizeof(spans[0]); ++index) {
        unsigned d;

        c = wrap_open(0U);
        wrap_upload(c, 1, 0x1908, 136U, 0);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        s_wrap_st = spans[index].st;
        r = wrap_run(c);
        s_wrap_st = NULL;
        if (!spans[index].hardware) {
            assert(r.hardware == 0U && r.software == 1U);
            wrap_close(c);
            continue;
        }
        wrap_expect_hardware(&r, "repeat across many tiles");
        assert(s_descriptor_count != 0U);
        assert(spans[index].hardware != 2 || s_descriptor_count > 1U);
        assert(s_descriptor_count <= sizeof(s_descriptor_ratio) / sizeof(s_descriptor_ratio[0]));
        for (d = 0U; d < s_descriptor_count; ++d) {
            assert(s_descriptor_plane_extent[d] < 6.0f);
            assert(s_descriptor_repeat_extent[d] < 27.0f);
        }
        wrap_close(c);
    }

    /* Scaling keeps the ratio: the first triangle takes s from 0 to 26 between
     * its two bottom vertices, 1.6 NDC units or 0.8 * WIDTH pixels apart. */
    c = wrap_open(0U);
    wrap_upload(c, 1, 0x1908, 136U, 0);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    s_wrap_st = spans[0].st;
    r = wrap_run(c);
    s_wrap_st = NULL;
    wrap_expect_hardware(&r, "repeat step");
    assert(s_descriptor_count == 1U);
    {
        float expected = 26.0f / (0.8f * (float)WIDTH);

        if (fabsf(s_descriptor_step_s[0] - expected) >= 0.02f * expected) {
            fprintf(stderr, "FAIL repeat step: %g per pixel, expected %g\n",
                    s_descriptor_step_s[0], expected);
            assert(0);
        }
    }
    wrap_close(c);

    /* A span the whole-tile adjustment handles keeps it: Q stays at the
     * normalised w of three equal vertices, 1 / sqrt(3). */
    c = wrap_open(0U);
    wrap_upload(c, 1, 0x1908, 136U, 0);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    s_wrap_st = small;
    r = wrap_run(c);
    s_wrap_st = NULL;
    wrap_expect_hardware(&r, "repeat across a few tiles");
    assert(s_descriptor_count == 1U);
    assert(fabsf(s_descriptor_plane_q[0] - 0.57735027f) < 1e-4f);
    wrap_close(c);
    printf("PASS: test_rasterix_repeat_span_stays_in_range\n");
}

/* ---- LOD metadata follows level definitions ---- */

/* One level of a 4x4 RGBA texture, `size` texels square, solid white with
 * the alpha given. */
static void lod_wire_alpha_level(mw_ctx *c, uint32_t name, unsigned level, unsigned size,
                                 uint8_t alpha)
{
    uint8_t texels[4 * 4 * 4];
    unsigned i;

    for (i = 0U; i < size * size; ++i) {
        texels[i * 4U] = texels[i * 4U + 1U] = texels[i * 4U + 2U] = 255U;
        texels[i * 4U + 3U] = alpha;
    }
    wire_image(c, name, level, 0x1908, size, size, 0x1908, texels, size * size * 4U);
}

/* A complete chain with a min LOD, then a level redefined at another size:
 * the CPU treats the chain as incomplete and samples the base image, so the
 * mipmapped draw stays on the CPU until the level has its size again. */
static void test_rasterix_lod_level_redefinition(void)
{
    mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
    struct wrap_result r;

    lod_wire_levels(c, 1, LOD_ALL);
    lod_wire_filters(c, 1, LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
    wrap_float_param(c, 1, MW_GL_TEXTURE_MIN_LOD, 2.0f);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    lod_expect(&r, "complete chain", 0x844U, 0x80008042U);
    lod_wire_alpha_level(c, 1, 2, 1U, 136U);
    r = wrap_run(c);
    lod_expect_cpu(&r, "level 2 redefined as 1x1", ZZ9K_MGL_FALLBACK_TEXTURE_FILTER);
    /* Level 2 of a 16x16 chain is 4x4 again. */
    lod_wire_level(c, 1, 2);
    r = wrap_run(c);
    lod_expect(&r, "level 2 back at 4x4", 0x844U, 0x80008042U);
    wrap_close(c);
    printf("PASS: test_rasterix_lod_level_redefinition\n");
}

/* The same redefinition with default LOD controls and a mirrored wrap: the
 * CPU renderer samples only the base image of the incomplete chain, so the
 * mipmapped mirrored draw stays on the CPU until level 2 has its size again. */
static void test_rasterix_wrap_incomplete_chain(void)
{
    mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
    struct wrap_result r;

    lod_wire_levels(c, 1, LOD_ALL);
    lod_wire_filters(c, 1, LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
    wire_param(c, 1, MW_GL_TEXTURE_WRAP_S, MW_GL_MIRRORED_REPEAT);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "complete mirrored chain");
    lod_wire_alpha_level(c, 1, 2, 1U, 136U);
    r = wrap_run(c);
    lod_expect_cpu(&r, "mirrored, level 2 redefined as 1x1", ZZ9K_MGL_FALLBACK_TEXTURE_FILTER);
    lod_wire_level(c, 1, 2);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "mirrored, level 2 back at 4x4");
    wrap_close(c);
    printf("PASS: test_rasterix_wrap_incomplete_chain\n");
}

/* An opaque level 0 stores the chain as RGB565.  The LOD clamps can select a
 * deeper level with alpha, which RGB565 would drop, so only a draw whose
 * selected levels are all opaque runs on RasterIX. */
static void test_rasterix_lod_alpha_loss_in_selected_level(void)
{
    static const struct {
        const char *name;
        float min_lod, max_lod;
        int hardware;
    } cases[] = {
        { "level 2 selected", 1.0f, 1.0f, 0 },
        { "levels 1 to 2 selected", -1000.0f, 1000.0f, 0 },
        { "level 1 selected", 0.0f, 0.0f, 1 },
    };
    unsigned index, test_alpha;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        for (test_alpha = 0U; test_alpha < 2U; ++test_alpha) {
            mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
            struct wrap_result r;

            lod_wire_alpha_level(c, 1, 0, 4U, 255U);
            lod_wire_alpha_level(c, 1, 1, 2U, 255U);
            lod_wire_alpha_level(c, 1, 2, 1U, 0U);
            lod_wire_filters(c, 1, LOD_NEAREST_MIPMAP_NEAREST, LOD_NEAREST);
            wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
            wrap_float_param(c, 1, MW_GL_TEXTURE_MIN_LOD, cases[index].min_lod);
            wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_LOD, cases[index].max_lod);
            wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
            if (test_alpha)
                wrap_alpha_test(c);
            r = wrap_run(c);
            if (cases[index].hardware)
                wrap_expect_hardware(&r, cases[index].name);
            else
                lod_expect_cpu(&r, cases[index].name, ZZ9K_MGL_FALLBACK_TEXTURE_FILTER);
            wrap_close(c);
        }
    }
    printf("PASS: test_rasterix_lod_alpha_loss_in_selected_level\n");
}

/* ---- GL_SEPARATE_SPECULAR_COLOR on RasterIX ----
 *
 * A lit draw with the separate specular colour is drawn in two passes per
 * triangle: pass A, the draw with its primary colour and texture environment,
 * and pass B, the same triangle with the secondary colour as the vertex
 * colour, no texture and no depth write.  Usually A runs first and B adds
 * with ONE, ONE and the depth rule of the draw.  A draw that writes depth
 * with LESS, GREATER, NOTEQUAL or NEVER runs B first, unblended, and A adds
 * with ONE, ONE, both with the draw's depth function.  The tests read every
 * command the draw sent: register states and the colour planes of each
 * triangle descriptor. */

#define SEC_STREAM_WORDS (1U << 17)
#define SEC_MAX_TRIANGLES 2048U

struct sec_tri {
    uint32_t feature, fragment, texture, texenv;
    const uint32_t *descriptor;
    float color[4];
    float gradient[8]; /* x then y gradients of the four colour planes */
};

static uint32_t s_sec_stream[SEC_STREAM_WORDS];
static unsigned s_sec_stream_words;
static struct sec_tri s_sec_tri[SEC_MAX_TRIANGLES];
static unsigned s_sec_tri_count;

static void sec_hook(const uint32_t *words, unsigned count)
{
    assert(s_sec_stream_words + count <= SEC_STREAM_WORDS);
    memcpy(&s_sec_stream[s_sec_stream_words], words, count * sizeof(*words));
    s_sec_stream_words += count;
}

static float sec_float(uint32_t bits)
{
    float value;

    memcpy(&value, &bits, sizeof(value));
    return value;
}

static uint32_t sec_bits(float value)
{
    uint32_t bits;

    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

/* Decode each triangle's register state and count unmasked depth clears. */
static unsigned sec_decode(void)
{
    uint32_t reg[32];
    unsigned i = 0U, depth_clears = 0U;

    memset(reg, 0, sizeof(reg));
    s_sec_tri_count = 0U;
    while (i < s_sec_stream_words) {
        uint32_t command = s_sec_stream[i];
        uint32_t op = command & 0xf0000000U;

        if (op == RIX_OP_RENDER_CONFIG) {
            assert(i + 1U < s_sec_stream_words);
            if ((command & 0xffU) < 32U)
                reg[command & 0xffU] = s_sec_stream[i + 1U];
            i += 2U;
        } else if (op == RIX_OP_TRIANGLE_STREAM) {
            unsigned words = (command & 0x3ffU) / 4U;
            const uint32_t *descriptor = &s_sec_stream[i + 1U];
            struct sec_tri *t;
            unsigned k;

            assert(words == RIX_TRIANGLE_WORDS && i + words < s_sec_stream_words);
            assert(s_sec_tri_count < SEC_MAX_TRIANGLES);
            t = &s_sec_tri[s_sec_tri_count++];
            t->descriptor = descriptor;
            t->feature = reg[RIX_REG_FEATURE_ENABLE];
            t->fragment = reg[RIX_REG_FRAGMENT_PIPELINE];
            t->texture = reg[RIX_REG_TMU0_TEXTURE];
            t->texenv = reg[RIX_REG_TMU0_TEX_ENV];
            for (k = 0U; k < 4U; ++k) {
                t->color[k] = sec_float(descriptor[RIX_WORD_COLOR + k]);
                t->gradient[k] = sec_float(descriptor[RIX_WORD_COLOR_X + k]);
                t->gradient[4U + k] = sec_float(descriptor[RIX_WORD_COLOR_Y + k]);
            }
            i += 1U + words;
        } else if (op == RIX_OP_TEXTURE_STREAM) {
            i += 1U + (command & 0x7ffffU);
        } else {
            const uint32_t clear = RIX_FRAMEBUFFER_MEMSET | RIX_FRAMEBUFFER_DEPTH;
            if (op == RIX_OP_FRAMEBUFFER && (command & clear) == clear &&
                (reg[RIX_REG_FRAGMENT_PIPELINE] & (1U << 14)) != 0U)
                ++depth_clears;
            ++i;
        }
    }
    return depth_clears;
}

static void sec_state(mw_ctx *c, uint32_t key, const uint32_t *words, unsigned count)
{
    uint8_t payload[8 + 26 * 4];
    unsigned i;

    mw_put_be32(payload, key);
    mw_put_be32(payload + 4, count);
    for (i = 0U; i < count; ++i)
        mw_put_be32(payload + 8U + i * 4U, words[i]);
    assert(submit_single_command(c, MW_STATE, payload, 8U + count * 4U) == MW_STATUS_OK);
}

/* One directional light along +z with white ambient 0, diffuse and specular.
 * A normal of (0, 0, 1) lights the front material fully; (0, 0, -1) lights
 * the back material of a two-sided model.  The shininess is zero so the
 * specular term is the light times the material specular wherever the
 * diffuse term is positive.
 *   front: diffuse (.5, .25, .125) -> 128, 64, 32   specular (.25, .5, .75) -> 64, 128, 191
 *   back:  diffuse (.125, .25, .5) -> 32, 64, 128   specular (.75, .5, .25) -> 191, 128, 64 */
static void sec_lighting(mw_ctx *c, int separate, int two_side)
{
    static const float material[2][2][3] = {
        { { 0.5f, 0.25f, 0.125f }, { 0.25f, 0.5f, 0.75f } },
        { { 0.125f, 0.25f, 0.5f }, { 0.75f, 0.5f, 0.25f } }
    };
    uint32_t w[26];
    unsigned face, k;

    w[0] = 1U;
    sec_state(c, MW_LIGHTING, w, 1U);
    memset(w, 0, sizeof(w));
    w[1] = 1U;
    w[5] = sec_bits(1.0f);
    for (k = 6U; k < 14U; ++k)
        w[k] = sec_bits(1.0f);
    w[16] = sec_bits(1.0f);
    w[20] = sec_bits(-1.0f);
    w[22] = sec_bits(180.0f);
    w[23] = sec_bits(1.0f);
    sec_state(c, MW_LIGHT, w, 26U);
    for (face = 0U; face < 2U; ++face) {
        memset(w, 0, sizeof(w));
        w[0] = face;
        w[4] = sec_bits(1.0f);
        for (k = 0U; k < 3U; ++k) {
            w[5U + k] = sec_bits(material[face][0][k]);
            w[9U + k] = sec_bits(material[face][1][k]);
        }
        w[8] = sec_bits(1.0f);
        w[12] = sec_bits(1.0f);
        w[16] = sec_bits(1.0f);
        sec_state(c, MW_MATERIAL, w, 18U);
    }
    memset(w, 0, sizeof(w));
    w[3] = sec_bits(1.0f);
    w[5] = (uint32_t)two_side;
    sec_state(c, MW_LIGHT_MODEL, w, 6U);
    w[0] = separate ? MW_GL_SEPARATE_SPECULAR_COLOR : MW_GL_SINGLE_COLOR;
    sec_state(c, MW_LIGHT_MODEL_COLOR_CONTROL, w, 1U);
}

struct sec_vertex {
    float x, y, nx, ny, nz;
};

/* Texture coordinates follow the position. */
static void sec_draw_mode(mw_ctx *c, uint32_t mode, const struct sec_vertex *v,
                          unsigned count)
{
    static uint8_t packet[24 + 8 + 12 * 76];
    uint32_t payload = 8U + count * 76U;
    uint8_t *q = packet + 32;
    unsigned i;

    assert(count <= 12U);
    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 24U + payload);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, payload);
    mw_put_be32(packet + 24, mode);
    mw_put_be32(packet + 28, count);
    for (i = 0U; i < count; ++i, q += 76) {
        mw_put_bef(q, v[i].x);
        mw_put_bef(q + 4, v[i].y);
        mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, 1.0f);
        mw_put_bef(q + 20, 1.0f);
        mw_put_bef(q + 24, 1.0f);
        mw_put_bef(q + 28, 1.0f);
        mw_put_bef(q + 32, v[i].x * 0.5f + 0.5f);
        mw_put_bef(q + 36, v[i].y * 0.5f + 0.5f);
        mw_put_bef(q + 44, 1.0f);
        mw_put_bef(q + 48, v[i].x * 0.5f + 0.5f);
        mw_put_bef(q + 52, v[i].y * 0.5f + 0.5f);
        mw_put_bef(q + 60, 1.0f);
        mw_put_bef(q + 64, v[i].nx);
        mw_put_bef(q + 68, v[i].ny);
        mw_put_bef(q + 72, v[i].nz);
    }
    assert(mw_host_submit(c, packet, 24U + payload) == MW_STATUS_OK);
}

static void sec_draw(mw_ctx *c, const struct sec_vertex *v, unsigned count)
{
    sec_draw_mode(c, 4U /* GL_TRIANGLES */, v, count);
}

/* Two front-facing triangles with the front-lit normal. */
static const struct sec_vertex s_sec_quad[6] = {
    { -0.8f, -0.8f, 0.0f, 0.0f, 1.0f }, { 0.8f, -0.8f, 0.0f, 0.0f, 1.0f },
    { 0.8f, 0.8f, 0.0f, 0.0f, 1.0f },
    { -0.8f, -0.8f, 0.0f, 0.0f, 1.0f }, { 0.8f, 0.8f, 0.0f, 0.0f, 1.0f },
    { -0.8f, 0.8f, 0.0f, 0.0f, 1.0f }
};

struct sec_result {
    unsigned hardware, software, depth_clears;
    uint32_t reason;
};

static void sec_capture_begin(void)
{
    minigl_raster_reset_frame_counters();
    s_sec_stream_words = 0U;
    s_packet_hook = sec_hook;
}

static struct sec_result sec_capture_end(mw_ctx *c)
{
    struct sec_result result;

    (void)minigl_raster_finish();
    s_packet_hook = NULL;
    result.hardware = minigl_raster_draws_hardware();
    result.software = minigl_raster_draws_software();
    result.reason = minigl_raster_first_fallback_reason();
    result.depth_clears = sec_decode();
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    return result;
}

static struct sec_result sec_run(mw_ctx *c, const struct sec_vertex *v, unsigned count)
{
    sec_capture_begin();
    sec_draw(c, v, count);
    return sec_capture_end(c);
}

/* The second pass of a pair: blended with ONE, ONE. */
static int sec_adds(const struct sec_tri *t)
{
    return (t->feature & RIX_FEATURE_BLEND) != 0U &&
           ((t->fragment >> 19) & 15U) == RIX_BLEND_ONE &&
           ((t->fragment >> 23) & 15U) == RIX_BLEND_ONE;
}

static unsigned sec_depth_func(const struct sec_tri *t)
{
    return t->fragment & 7U;
}

static unsigned sec_depth_mask(const struct sec_tri *t)
{
    return (t->fragment >> 14) & 1U;
}

static int sec_writes_depth(const struct sec_tri *t)
{
    return (t->feature & RIX_FEATURE_DEPTH) != 0U && sec_depth_mask(t) != 0U;
}

/* Pass B never writes depth. Added second it is the adding triangle; run
 * first it is the unblended triangle before an adding one that writes depth
 * (pass A of a draw that writes depth). */
static int sec_is_pass_b(const struct sec_tri *t)
{
    unsigned index = (unsigned)(t - s_sec_tri);

    if (sec_adds(t))
        return !sec_writes_depth(t);
    return index + 1U < s_sec_tri_count && sec_adds(&s_sec_tri[index + 1U]) &&
           sec_writes_depth(&s_sec_tri[index + 1U]);
}

static unsigned sec_color_mask(const struct sec_tri *t)
{
    return (t->fragment >> 15) & 15U;
}

static void sec_expect_color(const struct sec_tri *t, int r, int g, int b, const char *what)
{
    const int want[3] = { r, g, b };
    unsigned k;

    for (k = 0U; k < 3U; ++k) {
        int got = (int)lroundf(t->color[k] * 255.0f);

        if (abs(got - want[k]) > 1) {
            fprintf(stderr, "FAIL %s: channel %u is %d, expected %d\n", what, k, got, want[k]);
            assert(0);
        }
    }
}

static int sec_gradient_is_zero(const struct sec_tri *t)
{
    unsigned k;

    for (k = 0U; k < 8U; ++k)
        if (t->gradient[k] != 0.0f)
            return 0;
    return 1;
}

/* The white 8x8 texture an untextured pass samples. */
static uint32_t sec_white_texture_word(void)
{
    return 3U | (3U << 4) | WRAP_CLAMP_S | WRAP_CLAMP_T | ((uint32_t)RIX_TEXTURE_RGB565 << 12);
}

/* A pass B triangle `b` of the draw whose pass A is `a`: no texture, no
 * depth write and the colour mask of pass A. Added second, with ONE, ONE, it
 * tests EQUAL after an A that writes depth and A's function otherwise; run
 * first, unblended, it tests A's function and A adds with ONE, ONE. */
static void sec_expect_pass_b(const struct sec_tri *a, const struct sec_tri *b, const char *what)
{
    int a_depth = (a->feature & RIX_FEATURE_DEPTH) != 0U;
    int b_second = sec_adds(b);
    unsigned func = b_second && sec_writes_depth(a) ? (unsigned)RIX_FUNC_EQUAL :
                                                      sec_depth_func(a);

    if ((b_second ? (a->feature & RIX_FEATURE_BLEND) != 0U : !sec_adds(a)) ||
        (b->feature & (RIX_FEATURE_ALPHA | RIX_FEATURE_STENCIL)) != 0U ||
        (b->feature & RIX_FEATURE_TMU0) == 0U ||
        b->texture != sec_white_texture_word() ||
        sec_depth_mask(b) != 0U || sec_color_mask(b) != sec_color_mask(a) ||
        ((b->feature & RIX_FEATURE_DEPTH) != 0U) != a_depth ||
        (a_depth && sec_depth_func(b) != func)) {
        fprintf(stderr, "FAIL %s: pass B feature=%03x fragment=%08x texture=%08x\n", what,
                (unsigned)b->feature, (unsigned)b->fragment, (unsigned)b->texture);
        assert(0);
    }
}

static void sec_expect_order(const char *what, const char *order)
{
    unsigned i;

    if (s_sec_tri_count != strlen(order)) {
        fprintf(stderr, "FAIL %s: %u triangles, expected %u\n", what, s_sec_tri_count,
                (unsigned)strlen(order));
        assert(0);
    }
    for (i = 0U; i < s_sec_tri_count; ++i) {
        if (sec_is_pass_b(&s_sec_tri[i]) != (order[i] == 'B')) {
            fprintf(stderr, "FAIL %s: triangle %u is pass %c, expected %c\n", what, i,
                    order[i] == 'B' ? 'A' : 'B', order[i]);
            assert(0);
        }
    }
}

static void sec_expect_hardware(const struct sec_result *r, unsigned draws, const char *what)
{
    if (r->hardware != draws || r->software != 0U) {
        fprintf(stderr, "FAIL %s: hw=%u sw=%u reason=%u\n", what, r->hardware, r->software,
                (unsigned)r->reason);
        assert(0);
    }
}

static void sec_depth_setup(mw_ctx *c, int depth_test, uint32_t func, int mask)
{
    wrap_state(c, MW_DEPTH_TEST, (uint32_t)depth_test);
    wrap_state(c, MW_DEPTH_FUNC, func);
    wrap_state(c, MW_DEPTH_MASK, (uint32_t)mask);
}

/* Trio clears depth and paints a background with the test off. Only the
 * clear and the subsequent depth-tested geometry may write Z. */
static void test_rasterix_background_preserves_depth(void)
{
    mw_ctx *c = wrap_open(0U);
    uint8_t clear[24] = {0};
    struct sec_result r;

    sec_depth_setup(c, 0, 0x0203U /* GL_LEQUAL */, 1);
    sec_capture_begin();
    mw_put_be32(clear, 2U);
    mw_put_bef(clear + 20, 1.0f);
    assert(submit_single_command(c, MW_CLEAR, clear, sizeof(clear)) == MW_STATUS_OK);
    sec_draw(c, s_sec_quad, 3U);
    wrap_state(c, MW_DEPTH_TEST, 1U);
    sec_draw(c, s_sec_quad, 3U);
    r = sec_capture_end(c);

    sec_expect_hardware(&r, 2U, "background then geometry");
    assert(r.depth_clears == 1U);
    assert(s_sec_tri_count == 2U);
    assert((s_sec_tri[0].feature & RIX_FEATURE_DEPTH) == 0U);
    assert(sec_depth_mask(&s_sec_tri[0]) == 0U);
    assert(sec_writes_depth(&s_sec_tri[1]));
    assert(sec_depth_func(&s_sec_tri[1]) == RIX_FUNC_LEQUAL);
    wrap_close(c);
    printf("PASS: test_rasterix_background_preserves_depth\n");
}

/* Pass order and pass state for every depth function, with and without
 * depth writes. A secondary draw always alternates A and B. With depth
 * writes, LEQUAL, GEQUAL, EQUAL and ALWAYS run A, then B with EQUAL. LESS,
 * GREATER, NOTEQUAL and NEVER, for which EQUAL would also pass a fragment
 * that failed A on a tie, run B first with the draw's function and no depth
 * write, then A adding with ONE, ONE and writing depth. Without writes B
 * repeats the draw's function after A, and without a depth test neither pass
 * has one. */
static void test_rasterix_secondary_two_passes(void)
{
    static const struct {
        const char *name;
        int depth_test;
        uint32_t func;
        unsigned rix_func;
        int mask;
        int b_first;
    } cases[] = {
        { "lequal with writes", 1, 0x0203U, RIX_FUNC_LEQUAL, 1, 0 },
        { "gequal with writes", 1, 0x0206U, RIX_FUNC_GEQUAL, 1, 0 },
        { "equal with writes", 1, 0x0202U, RIX_FUNC_EQUAL, 1, 0 },
        { "always with writes", 1, 0x0207U, RIX_FUNC_ALWAYS, 1, 0 },
        { "less with writes", 1, 0x0201U, RIX_FUNC_LESS, 1, 1 },
        { "greater with writes", 1, 0x0204U, RIX_FUNC_GREATER, 1, 1 },
        { "notequal with writes", 1, 0x0205U, RIX_FUNC_NOTEQUAL, 1, 1 },
        { "never with writes", 1, 0x0200U, RIX_FUNC_NEVER, 1, 1 },
        { "less without writes", 1, 0x0201U, RIX_FUNC_LESS, 0, 0 },
        { "greater without writes", 1, 0x0204U, RIX_FUNC_GREATER, 0, 0 },
        { "notequal without writes", 1, 0x0205U, RIX_FUNC_NOTEQUAL, 0, 0 },
        { "never without writes", 1, 0x0200U, RIX_FUNC_NEVER, 0, 0 },
        { "always without writes", 1, 0x0207U, RIX_FUNC_ALWAYS, 0, 0 },
        { "no depth test", 0, 0x0201U, RIX_FUNC_LESS, 1, 0 },
    };
    unsigned index;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;
        const struct sec_tri *a;
        unsigned i;

        sec_lighting(c, 1, 0);
        sec_depth_setup(c, cases[index].depth_test, cases[index].func, cases[index].mask);
        r = sec_run(c, s_sec_quad, 6U);
        sec_expect_hardware(&r, 1U, cases[index].name);
        sec_expect_order(cases[index].name, cases[index].b_first ? "BABA" : "ABAB");
        a = &s_sec_tri[cases[index].b_first ? 1U : 0U];
        if (((a->feature & RIX_FEATURE_DEPTH) != 0U) != cases[index].depth_test ||
            (cases[index].depth_test && sec_depth_func(a) != cases[index].rix_func) ||
            sec_depth_mask(a) != (unsigned)(cases[index].depth_test && cases[index].mask)) {
            fprintf(stderr, "FAIL %s: pass A fragment=%08x\n", cases[index].name,
                    (unsigned)a->fragment);
            assert(0);
        }
        for (i = 0U; i < s_sec_tri_count; ++i) {
            const struct sec_tri *t = &s_sec_tri[i];

            if (sec_is_pass_b(t)) {
                sec_expect_pass_b(a, t, cases[index].name);
                sec_expect_color(t, 64, 128, 191, cases[index].name);
                assert(t->color[3] == 0.0f);
            } else {
                assert(t->feature == a->feature && t->fragment == a->fragment);
                assert(cases[index].b_first ? sec_adds(t) : (t->feature & RIX_FEATURE_BLEND) == 0U);
                sec_expect_color(t, 128, 64, 32, cases[index].name);
            }
        }
        wrap_close(c);
    }
    printf("PASS: test_rasterix_secondary_two_passes\n");
}

/* Without the separate colour the specular term is part of the primary colour
 * and the draw is one pass. */
static void test_rasterix_secondary_single_colour_is_one_pass(void)
{
    mw_ctx *c = wrap_open(0U);
    struct sec_result r;
    unsigned i;

    sec_lighting(c, 0, 0);
    r = sec_run(c, s_sec_quad, 6U);
    sec_expect_hardware(&r, 1U, "single colour");
    sec_expect_order("single colour", "AA");
    for (i = 0U; i < 2U; ++i)
        sec_expect_color(&s_sec_tri[i], 191, 191, 223, "single colour");
    wrap_close(c);
    printf("PASS: test_rasterix_secondary_single_colour_is_one_pass\n");
}

/* The first pass keeps its texture and environment; the second has the white
 * texture and the primary-colour environment.  GL_COMBINE composes: its
 * register is the first pass's, as without the secondary colour. */
static void test_rasterix_secondary_textured_and_combine(void)
{
    RixTexEnvState plain;
    uint32_t combine_alone = 0U;
    unsigned variant;

    memset(&plain, 0, sizeof(plain));
    plain.combine_rgb = plain.combine_alpha = RIX_TEX_REPLACE;
    plain.src_rgb[0] = plain.src_alpha[0] = RIX_TEXSRC_PRIMARY_COLOR;
    plain.operand_rgb[0] = RIX_TEXOP_SRC_COLOR;
    plain.operand_alpha[0] = RIX_TEXAOP_SRC_ALPHA;
    for (variant = 0U; variant < 4U; ++variant) {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;
        const int combine = variant >= 2U;
        const int separate = (variant & 1U) != 0U;
        const struct sec_tri *a, *b;

        wrap_upload(c, 1, 0x1908, 255U, 0);
        wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_stage(c, 0, 1, 1, combine ? MW_GL_COMBINE : MW_GL_MODULATE);
        if (combine)
            wrap_combine_texture(c);
        sec_lighting(c, separate, 0);
        sec_depth_setup(c, 1, 0x0203U, 1);
        r = sec_run(c, s_sec_quad, 6U);
        sec_expect_hardware(&r, 1U, "textured");
        a = &s_sec_tri[0];
        if (!separate) {
            sec_expect_order("textured, single colour", "AA");
            assert(a->texture != sec_white_texture_word());
            if (combine)
                combine_alone = a->texenv;
            wrap_close(c);
            continue;
        }
        sec_expect_order("textured", "ABAB");
        b = &s_sec_tri[1];
        assert(sec_is_pass_b(b) && a->texture != sec_white_texture_word());
        sec_expect_pass_b(a, b, "textured");
        assert(b->texenv == rix_tex_env_word(&plain));
        assert(a->texenv != b->texenv);
        if (combine)
            assert(a->texenv == combine_alone);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_secondary_textured_and_combine\n");
}

/* Two-sided lighting: each pass B triangle carries the secondary colour of
 * the face it draws.  A back face with a normal along -z is lit by the back
 * material; a model that is not two-sided lights it with the front material,
 * where this normal gives no diffuse and so no specular term. */
static void test_rasterix_secondary_back_face(void)
{
    static const struct sec_vertex mixed[6] = {
        /* front: counter-clockwise, normal +z */
        { -0.8f, -0.8f, 0.0f, 0.0f, 1.0f }, { 0.0f, -0.8f, 0.0f, 0.0f, 1.0f },
        { -0.4f, 0.8f, 0.0f, 0.0f, 1.0f },
        /* back: clockwise, normal -z */
        { 0.1f, -0.8f, 0.0f, 0.0f, -1.0f }, { 0.5f, 0.8f, 0.0f, 0.0f, -1.0f },
        { 0.9f, -0.8f, 0.0f, 0.0f, -1.0f }
    };
    unsigned two_side;

    for (two_side = 0U; two_side < 2U; ++two_side) {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;

        sec_lighting(c, 1, (int)two_side);
        sec_depth_setup(c, 0, 0x0201U, 1);
        r = sec_run(c, mixed, 6U);
        sec_expect_hardware(&r, 1U, "back face");
        sec_expect_order("back face", "ABAB");
        sec_expect_color(&s_sec_tri[0], 128, 64, 32, "front primary");
        sec_expect_color(&s_sec_tri[1], 64, 128, 191, "front secondary");
        if (two_side) {
            sec_expect_color(&s_sec_tri[2], 32, 64, 128, "back primary");
            sec_expect_color(&s_sec_tri[3], 191, 128, 64, "back secondary");
        } else {
            sec_expect_color(&s_sec_tri[2], 0, 0, 0, "back primary without two-sided lighting");
            sec_expect_color(&s_sec_tri[3], 0, 0, 0, "back secondary without two-sided lighting");
        }
        wrap_close(c);
    }
    printf("PASS: test_rasterix_secondary_back_face\n");
}

/* Smooth shading interpolates the secondary colour; flat shading takes both
 * colours from the provoking (last) vertex of the triangle, whose normal
 * lights it while the other two are dark. */
static void test_rasterix_secondary_shade_model(void)
{
    static const struct sec_vertex bright_last[3] = {
        { -0.8f, -0.8f, 0.0f, 0.0f, -1.0f }, { 0.8f, -0.8f, 0.0f, 0.0f, -1.0f },
        { 0.0f, 0.8f, 0.0f, 0.0f, 1.0f }
    };
    unsigned flat;

    for (flat = 0U; flat < 2U; ++flat) {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;

        sec_lighting(c, 1, 0);
        sec_depth_setup(c, 0, 0x0201U, 1);
        wrap_state(c, MW_SHADE_MODEL, flat ? 0x1d00U : 0x1d01U);
        r = sec_run(c, bright_last, 3U);
        sec_expect_hardware(&r, 1U, "shade model");
        sec_expect_order("shade model", "AB");
        if (flat) {
            sec_expect_color(&s_sec_tri[0], 128, 64, 32, "flat primary");
            sec_expect_color(&s_sec_tri[1], 64, 128, 191, "flat secondary");
            assert(sec_gradient_is_zero(&s_sec_tri[0]) && sec_gradient_is_zero(&s_sec_tri[1]));
        } else {
            assert(!sec_gradient_is_zero(&s_sec_tri[0]));
            assert(!sec_gradient_is_zero(&s_sec_tri[1]));
            /* The dark vertices carry no specular term, the bright one all
             * of it: the blue plane rises towards the last vertex. */
            assert(s_sec_tri[1].gradient[2] != 0.0f || s_sec_tri[1].gradient[6] != 0.0f);
        }
        wrap_close(c);
    }
    printf("PASS: test_rasterix_secondary_shade_model\n");
}

/* A flat-shaded line takes both colours from its provoking (second) vertex
 * on RasterIX as on the CPU: each of the two triangles of the line, in both
 * passes, carries the lit second vertex's colours. */
static void test_rasterix_secondary_flat_line(void)
{
    static const struct sec_vertex dark_then_lit[2] = {
        { -0.8f, -0.4f, 0.0f, 0.0f, -1.0f }, { 0.8f, 0.4f, 0.0f, 0.0f, 1.0f }
    };
    mw_ctx *c = wrap_open(0U);
    struct sec_result r;
    unsigned i;

    sec_lighting(c, 1, 0);
    sec_depth_setup(c, 0, 0x0201U, 1);
    wrap_state(c, MW_SHADE_MODEL, 0x1d00U);
    sec_capture_begin();
    sec_draw_mode(c, 1U /* GL_LINES */, dark_then_lit, 2U);
    r = sec_capture_end(c);
    sec_expect_hardware(&r, 1U, "flat line");
    sec_expect_order("flat line", "ABAB");
    for (i = 0U; i < s_sec_tri_count; ++i) {
        if (sec_is_pass_b(&s_sec_tri[i]))
            sec_expect_color(&s_sec_tri[i], 64, 128, 191, "flat line secondary");
        else
            sec_expect_color(&s_sec_tri[i], 128, 64, 32, "flat line primary");
        assert(sec_gradient_is_zero(&s_sec_tri[i]));
    }
    wrap_close(c);
    printf("PASS: test_rasterix_secondary_flat_line\n");
}

/* ---- GL_FLAT and the REPLACE alpha of an RGB texture on RasterIX ----
 *
 * Both are rules of the CPU renderer the hardware draw has to meet.  The CPU
 * gives every triangle of a primitive the colour of its provoking vertex, as
 * GL names it: the last vertex of the triangle for a list, strip or fan (the
 * third of (v0, v1, v2)), the last vertex of the quad for both triangles of a
 * quad or quad strip pair, the first vertex for a polygon.  The guest library
 * lowers GL_QUADS and GL_QUAD_STRIP to triangle lists itself, with the quad's
 * last vertex colour on both triangles, and sends GL_POLYGON as a fan whose
 * vertices all carry the first vertex's colour; the wire quad, quad strip and
 * polygon primitives (MW_DRAW_LOWERED) are lowered by the module and give the
 * same colours.  The descriptors read from the command stream show it: the
 * colour of every triangle is the provoking vertex's and the colour
 * gradients are zero. */

#define FLAT_MAX_VERTICES 8U

/* Vertex k of a flat draw: eight colours, each different in every channel. */
static void flat_rgb(unsigned k, int rgb[3])
{
    rgb[0] = (int)(30U + 31U * k);
    rgb[1] = (int)(220U - 25U * k);
    rgb[2] = (int)(10U + 17U * k);
}

/* Colour index of each vertex of the next flat draw; NULL gives vertex k
 * colour k. */
static const unsigned *s_flat_color_of;

/* One unlit draw, a colour per vertex, texture coordinates following the
 * position on both units.  `packed` sends it as the packed form the fast path
 * takes, which only draws a triangle list, strip or fan. */
static void flat_draw(mw_ctx *c, uint32_t mode, const float (*xy)[2], unsigned count, int packed)
{
    static uint8_t packet[24 + 12 + 4 * (7 + FLAT_MAX_VERTICES * 6)];
    static uint8_t object[24 + 16 + FLAT_MAX_VERTICES * 76];
    unsigned i;

    assert(count <= FLAT_MAX_VERTICES);
    if (packed) {
        uint32_t payload = 12U + 4U * (7U + count * 6U);
        uint8_t *q = packet + 24;

        memset(packet, 0, sizeof(packet));
        mw_put_be32(packet, MW_MAGIC);
        mw_put_be32(packet + 4, MW_VERSION);
        mw_put_be32(packet + 8, 24U + payload);
        mw_put_be32(packet + 12, 1U);
        mw_put_be32(packet + 16, MW_DRAW_PACKED);
        mw_put_be32(packet + 20, payload);
        mw_put_be32(q, mode);
        mw_put_be32(q + 4, count);
        mw_put_be32(q + 8, (1U << MW_PACK_POSITION) | (1U << MW_PACK_COLOR) |
                           (1U << MW_PACK_TEX0));
        q += 12;
        for (i = 0U; i < 4U; ++i, q += 4)
            mw_put_bef(q, i == 3U ? 1.0f : 0.0f); /* constant texture 1 coordinate */
        for (i = 0U; i < 3U; ++i, q += 4)
            mw_put_bef(q, i == 2U ? 1.0f : 0.0f); /* constant normal */
        for (i = 0U; i < count; ++i, q += 24) {
            int rgb[3];

            flat_rgb(i, rgb);
            mw_put_bef(q, xy[i][0]);
            mw_put_bef(q + 4, xy[i][1]);
            mw_put_bef(q + 8, 0.0f);
            mw_put_be32(q + 12, ((uint32_t)rgb[0] << 24) | ((uint32_t)rgb[1] << 16) |
                                ((uint32_t)rgb[2] << 8) | 0xffU);
            mw_put_bef(q + 16, xy[i][0] * 0.5f + 0.5f);
            mw_put_bef(q + 20, xy[i][1] * 0.5f + 0.5f);
        }
        assert(mw_host_submit(c, packet, 24U + payload) == MW_STATUS_OK);
    } else {
        /* Quads and polygons come as lowered draws: mode, count, group and
         * flags, then the vertices. */
        const int lowered = mode > 6U;
        const uint32_t header = lowered ? 16U : 8U;
        uint32_t payload = header + count * 76U;
        uint8_t *q = object + 24 + header;

        memset(object, 0, sizeof(object));
        mw_put_be32(object, MW_MAGIC);
        mw_put_be32(object + 4, MW_VERSION);
        mw_put_be32(object + 8, 24U + payload);
        mw_put_be32(object + 12, 1U);
        mw_put_be32(object + 16, lowered ? MW_DRAW_LOWERED : MW_DRAW_OBJECT);
        mw_put_be32(object + 20, payload);
        mw_put_be32(object + 24, mode);
        mw_put_be32(object + 28, count);
        /* The library sets the flat bit of a lowered draw under GL_FLAT; the
         * host does not read it. */
        mw_put_be32(object + 36, lowered ? (uint32_t)MW_LOWERED_FLAT : 0U);
        for (i = 0U; i < count; ++i, q += 76) {
            int rgb[3];

            flat_rgb(s_flat_color_of ? s_flat_color_of[i] : i, rgb);
            mw_put_bef(q, xy[i][0]);
            mw_put_bef(q + 4, xy[i][1]);
            mw_put_bef(q + 12, 1.0f);
            mw_put_bef(q + 16, (float)rgb[0] / 255.0f);
            mw_put_bef(q + 20, (float)rgb[1] / 255.0f);
            mw_put_bef(q + 24, (float)rgb[2] / 255.0f);
            mw_put_bef(q + 28, 1.0f);
            mw_put_bef(q + 32, xy[i][0] * 0.5f + 0.5f);
            mw_put_bef(q + 36, xy[i][1] * 0.5f + 0.5f);
            mw_put_bef(q + 44, 1.0f);
            mw_put_bef(q + 48, xy[i][0] * 0.5f + 0.5f);
            mw_put_bef(q + 52, xy[i][1] * 0.5f + 0.5f);
            mw_put_bef(q + 60, 1.0f);
        }
        assert(mw_host_submit(c, object, 24U + payload) == MW_STATUS_OK);
    }
}

/* The colour of every triangle of the draw is the colour of vertex
 * provoking[i] and its gradients are zero; with smooth shading the same draw
 * has gradients, which shows the draw can tell the two apart.  `tris` 0 takes
 * any number of triangles, all with provoking[0]. */
static void flat_expect(const char *what, int flat, unsigned tris, const unsigned *provoking)
{
    unsigned i;

    if (tris != 0U && s_sec_tri_count != tris) {
        fprintf(stderr, "FAIL %s: %u triangles, expected %u\n", what, s_sec_tri_count, tris);
        assert(0);
    }
    assert(s_sec_tri_count != 0U);
    for (i = 0U; i < s_sec_tri_count; ++i) {
        int rgb[3];

        flat_rgb(s_flat_color_of ? s_flat_color_of[provoking[tris != 0U ? i : 0U]] :
                                   provoking[tris != 0U ? i : 0U], rgb);
        if (flat) {
            sec_expect_color(&s_sec_tri[i], rgb[0], rgb[1], rgb[2], what);
            if (!sec_gradient_is_zero(&s_sec_tri[i])) {
                fprintf(stderr, "FAIL %s: triangle %u has colour gradients\n", what, i);
                assert(0);
            }
        } else {
            assert(!sec_gradient_is_zero(&s_sec_tri[i]));
        }
    }
}

static void test_rasterix_flat_shading_primitives(void)
{
    static const float list_xy[6][2] = {
        { -0.8f, -0.8f }, { -0.2f, -0.8f }, { -0.5f, 0.0f },
        { 0.2f, -0.8f }, { 0.8f, -0.8f }, { 0.5f, 0.0f }
    };
    static const float strip_xy[5][2] = {
        { -0.8f, -0.8f }, { -0.8f, 0.0f }, { -0.2f, -0.8f }, { -0.2f, 0.0f }, { 0.4f, -0.8f }
    };
    static const float fan_xy[5][2] = {
        { 0.0f, -0.4f }, { 0.8f, -0.4f }, { 0.6f, 0.6f }, { 0.0f, 0.8f }, { -0.7f, 0.4f }
    };
    static const float quads_xy[8][2] = {
        { -0.8f, -0.8f }, { -0.2f, -0.8f }, { -0.2f, 0.0f }, { -0.8f, 0.0f },
        { 0.2f, -0.8f }, { 0.8f, -0.8f }, { 0.8f, 0.0f }, { 0.2f, 0.0f }
    };
    static const float quad_strip_xy[6][2] = {
        { -0.8f, -0.8f }, { -0.8f, 0.0f }, { 0.0f, -0.8f }, { 0.0f, 0.0f },
        { 0.8f, -0.8f }, { 0.8f, 0.0f }
    };
    static const float lib_quad_xy[6][2] = {
        { -0.8f, -0.8f }, { -0.2f, -0.8f }, { -0.2f, 0.0f },
        { -0.8f, -0.8f }, { -0.2f, 0.0f }, { -0.8f, 0.0f }
    };
    static const float lib_strip_xy[6][2] = {
        { -0.8f, -0.8f }, { -0.8f, 0.0f }, { 0.0f, 0.0f },
        { -0.8f, -0.8f }, { 0.0f, 0.0f }, { 0.0f, -0.8f }
    };
    /* What the guest library does under GL_FLAT: the quad (v0..v3) as the
     * list (v0, v1, v2, v0, v2, v3), the quad strip pair as (v0, v1, v3, v0,
     * v3, v2), and the third vertex of each triangle carries the colour of
     * the quad's last vertex.  Entries are the colour index of each vertex. */
    static const unsigned lib_colors[6] = { 0U, 1U, 3U, 0U, 3U, 3U };
    static const struct {
        const char *name;
        uint32_t mode;
        const float (*xy)[2];
        unsigned vertices, tris;
        unsigned provoking[4];
        int packed;
        const unsigned *color_of;   /* colour index per vertex; NULL: the vertex's own */
    } cases[] = {
        { "triangles", 4U, list_xy, 6U, 2U, { 2U, 5U }, 0, NULL },
        { "triangle strip", 5U, strip_xy, 5U, 3U, { 2U, 3U, 4U }, 0, NULL },
        { "triangle fan", 6U, fan_xy, 5U, 3U, { 2U, 3U, 4U }, 0, NULL },
        /* GL_QUADS as the library sends it: a triangle list.  Both triangles
         * have the colour of the quad's last vertex, GL's rule. */
        { "library quad list", 4U, lib_quad_xy, 6U, 2U, { 2U, 5U }, 0, lib_colors },
        { "library quad strip list", 4U, lib_strip_xy, 6U, 2U, { 2U, 5U }, 0, lib_colors },
        /* The wire primitives 7 to 9 come only in MW_DRAW_LOWERED, which the
         * library sends for a polygon mode other than GL_FILL and for a draw
         * with texture units 2 to 5 enabled.  The module lowers them itself
         * and follows GL: both triangles of a quad take its last vertex, the
         * pair of a quad strip its fourth vertex, a polygon its first. */
        { "wire quads", 7U, quads_xy, 8U, 4U, { 3U, 3U, 7U, 7U }, 0, NULL },
        { "wire quad strip", 8U, quad_strip_xy, 6U, 4U, { 3U, 3U, 5U, 5U }, 0, NULL },
        { "wire polygon", 9U, fan_xy, 5U, 3U, { 0U, 0U, 0U }, 0, NULL },
        { "packed triangles", 4U, list_xy, 6U, 2U, { 2U, 5U }, 1, NULL },
        { "packed triangle strip", 5U, strip_xy, 5U, 3U, { 2U, 3U, 4U }, 1, NULL },
        { "packed triangle fan", 6U, fan_xy, 5U, 3U, { 2U, 3U, 4U }, 1, NULL },
    };
    unsigned index, flat;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        for (flat = 0U; flat < 2U; ++flat) {
            mw_ctx *c = wrap_open(0U);
            struct sec_result r;

            wrap_state(c, MW_SHADE_MODEL, flat ? 0x1d00U : 0x1d01U);
            s_flat_color_of = cases[index].color_of;
            sec_capture_begin();
            flat_draw(c, cases[index].mode, cases[index].xy, cases[index].vertices,
                      cases[index].packed);
            r = sec_capture_end(c);
            sec_expect_hardware(&r, 1U, cases[index].name);
            flat_expect(cases[index].name, (int)flat, cases[index].tris, cases[index].provoking);
            s_flat_color_of = NULL;
            wrap_close(c);
        }
    }
    printf("PASS: test_rasterix_flat_shading_primitives\n");
}

/* A triangle cut by the viewport edge is several triangles; every one of them
 * has the colour of the provoking vertex of the original. */
static void test_rasterix_flat_shading_clipped(void)
{
    static const float cut_xy[3][2] = { { -0.5f, -0.5f }, { 1.5f, -0.5f }, { -0.5f, 0.5f } };
    static const unsigned provoking[1] = { 2U };
    unsigned flat;

    for (flat = 0U; flat < 2U; ++flat) {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;

        wrap_state(c, MW_SHADE_MODEL, flat ? 0x1d00U : 0x1d01U);
        sec_capture_begin();
        flat_draw(c, 4U, cut_xy, 3U, 0);
        r = sec_capture_end(c);
        sec_expect_hardware(&r, 1U, "clipped flat");
        assert(s_sec_tri_count >= 2U);
        flat_expect("clipped flat", (int)flat, 0U, provoking);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_flat_shading_clipped\n");
}

/* Vertices 0 and 512 collide in the transformed cache. The first triangle
 * also crosses the right clip plane, and the next triangle shares two of
 * its vertices but has a different provoking vertex. */
static unsigned s_indexed_order;

static uint32_t indexed_scene(mw_ctx *c, int indexed, int extra, int bad_index)
{
    enum { VERTICES = 513, COUNT = 6 };
    static const float xy[4][2] = {
        { -0.75f, -0.75f }, { 1.25f, -0.75f }, { 0.75f, 0.75f }, { -0.75f, 0.75f }
    };
    static const uint32_t rgba[4] = { 0x00ff00ffU, 0xffff00ffU, 0x0000ffffU, 0xff0000ffU };
    /* Both triangles counter-clockwise, then with the clipped or the other
     * one turned round, also in front of the triangle it shares vertices
     * with. */
    static const unsigned index_orders[4][COUNT] = {
        { 0U, 512U, 1U, 0U, 1U, 2U }, { 512U, 0U, 1U, 0U, 1U, 2U },
        { 0U, 512U, 1U, 1U, 0U, 2U }, { 1U, 0U, 2U, 0U, 512U, 1U }
    };
    static const unsigned vertex_orders[4][COUNT] = {
        { 0U, 1U, 2U, 0U, 2U, 3U }, { 1U, 0U, 2U, 0U, 2U, 3U },
        { 0U, 1U, 2U, 2U, 0U, 3U }, { 2U, 0U, 3U, 0U, 1U, 2U }
    };
    const unsigned *index_order = index_orders[s_indexed_order];
    const unsigned *vertex_order = vertex_orders[s_indexed_order];
    static uint8_t packet[24U + 16U + 16U + VERTICES * 44U + COUNT * 2U];
    const unsigned stride = extra ? 44U : 36U;
    const unsigned header = indexed ? 16U : 12U;
    const unsigned payload = header + 16U + (indexed ? VERTICES * stride + COUNT * 2U : COUNT * stride);
    uint8_t *p = packet + 24;
    uint8_t *v = p + header + 16U;

    memset(packet, 0, 24U + payload);
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 24U + payload);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, indexed ? MW_DRAW_PACKED_INDEXED : MW_DRAW_PACKED);
    mw_put_be32(packet + 20, payload);
    mw_put_be32(p, 4U); /* GL_TRIANGLES */
    mw_put_be32(p + 4, indexed ? VERTICES : COUNT);
    if (indexed)
        mw_put_be32(p + 8, COUNT);
    mw_put_be32(p + header - 4U, (1U << MW_PACK_POSITION) | (1U << MW_PACK_COLOR) |
                                 (1U << MW_PACK_TEX0) | (1U << MW_PACK_NORMAL) |
                                 (extra ? 1U << (MW_PACK_TEX2 + 2U) : 0U));
    mw_put_bef(p + header + 12U, 1.0f); /* unit 1 constant q */
    for (unsigned i = 0U; i < COUNT; ++i) {
        unsigned k = vertex_order[i];
        uint8_t *q = v + (indexed ? index_order[i] : i) * stride;
        float s = xy[k][0] * 0.5f + 0.5f;

        mw_put_bef(q, xy[k][0]);
        mw_put_bef(q + 4, xy[k][1]);
        mw_put_be32(q + 12, rgba[k]);
        mw_put_bef(q + 16, s);
        mw_put_bef(q + 20, 0.5f);
        mw_put_bef(q + 32, k == 1U ? 0.5f : 1.0f);
        if (extra) {
            mw_put_bef(q + 36, s);
            mw_put_bef(q + 40, 0.5f);
        }
        if (indexed)
            mw_put_be16(v + VERTICES * stride + i * 2U,
                        i == COUNT - 1U && bad_index ? VERTICES : index_order[i]);
    }
    return mw_host_submit(c, packet, 24U + payload);
}

static void test_wire_v9_packed_indexed_geometry(void)
{
    static const uint32_t color_material[] = { 1U, 0x0408U, 0x1201U }; /* both faces, diffuse */
    static const uint8_t unit2[] = { 255U, 0U, 0U, 255U, 255U, 255U, 255U, 255U };
    static const uint8_t unit3[] = { 0U, 255U, 0U, 255U, 0U, 0U, 255U, 255U };
    uint32_t reference[3][RIX_TRIANGLE_WORDS];
    uint32_t pixels[WIDTH * HEIGHT];
    mw_ctx *c = wrap_open(0U);

    sec_lighting(c, 0, 0); /* Lighting excludes the packed fast path. */
    sec_state(c, MW_COLOR_MATERIAL, color_material, 3U);
    for (unsigned flat = 0U; flat < 2U; ++flat) {
        wrap_state(c, MW_SHADE_MODEL, flat ? 0x1d00U : 0x1d01U);
        for (unsigned indexed = 0U; indexed < 2U; ++indexed) {
            struct sec_result result;

            sec_capture_begin();
            assert(indexed_scene(c, indexed, 0, 0) == MW_STATUS_OK);
            result = sec_capture_end(c);
            sec_expect_hardware(&result, 1U, "lit indexed geometry");
            assert(s_sec_tri_count == 3U);
            if (flat) {
                assert(sec_gradient_is_zero(&s_sec_tri[0]));
                assert(memcmp(s_sec_tri[0].color, s_sec_tri[1].color,
                              sizeof(s_sec_tri[0].color)) == 0);
                assert(s_sec_tri[0].color[2] > s_sec_tri[2].color[2]);
                assert(s_sec_tri[0].color[0] < s_sec_tri[2].color[0]);
            }
            for (unsigned i = 0U; i < s_sec_tri_count; ++i) {
                if (indexed)
                    assert(memcmp(reference[i], s_sec_tri[i].descriptor, sizeof(reference[i])) == 0);
                else
                    memcpy(reference[i], s_sec_tri[i].descriptor, sizeof(reference[i]));
            }
        }
    }
    /* With culling, lighting waits until a triangle is known to be visible.
     * Every triangle must still arrive as in the plain draw. */
    wrap_state(c, MW_CULL, 1U);
    for (unsigned variant = 0U; variant < 16U; ++variant) {
        static const unsigned drawn[2][4] = { { 3U, 1U, 2U, 2U }, { 0U, 2U, 1U, 1U } };
        unsigned count = 0U;

        s_indexed_order = variant & 3U;
        wrap_state(c, MW_CULL_FACE, variant & 4U ? 0x0404U : 0x0405U);
        wrap_state(c, MW_SHADE_MODEL, variant & 8U ? 0x1d00U : 0x1d01U);
        for (unsigned indexed = 0U; indexed < 2U; ++indexed) {
            sec_capture_begin();
            assert(indexed_scene(c, indexed, 0, 0) == MW_STATUS_OK);
            (void)sec_capture_end(c);
            assert(!indexed || s_sec_tri_count == count);
            count = s_sec_tri_count;
            for (unsigned i = 0U; i < count; ++i) {
                if (indexed)
                    assert(memcmp(reference[i], s_sec_tri[i].descriptor, sizeof(reference[i])) == 0);
                else
                    memcpy(reference[i], s_sec_tri[i].descriptor, sizeof(reference[i]));
            }
        }
        assert(count == drawn[(variant >> 2U) & 1U][s_indexed_order]);
    }
    s_indexed_order = 0U;
    wrap_state(c, MW_CULL, 0U);
    sec_capture_begin();
    assert(indexed_scene(c, 1, 0, 1) == MW_STATUS_INVALID);
    {
        struct sec_result result = sec_capture_end(c);

        assert(result.hardware == 0U && result.software == 0U && s_sec_tri_count == 0U);
    }
    wrap_close(c);

    /* A user clip plane needs the cached eye position. Unit 2 has a current
     * coordinate, while unit 3 takes its coordinate from each wire vertex. */
    for (unsigned indexed = 0U; indexed < 2U; ++indexed) {
        const uint32_t *surface;

        c = wrap_open(0U);
        c->state.user_clip_mask = 1U;
        c->state.user_clip_plane[0][0] = 1.0f;
        c->state.user_clip_plane[0][3] = 0.25f;
        c->state.texcoord_current[2][0] = 0.75f;
        wire_image(c, 1, 0, 0x1908U, 2, 1, 0x1908U, unit2, sizeof(unit2));
        wire_image(c, 2, 0, 0x1908U, 2, 1, 0x1908U, unit3, sizeof(unit3));
        wrap_params(c, 1, 0x2600U, MW_GL_CLAMP, MW_GL_CLAMP);
        wrap_params(c, 2, 0x2600U, MW_GL_CLAMP, MW_GL_CLAMP);
        wrap_stage(c, 2, 1, 1, MW_GL_REPLACE);
        wrap_stage(c, 3, 2, 1, MW_GL_MODULATE);
        minigl_raster_reset_frame_counters();
        assert(indexed_scene(c, indexed, 1, 0) == MW_STATUS_OK);
        assert(minigl_raster_draws_software() == 1U && minigl_raster_draws_hardware() == 0U);
        assert(minigl_raster_finish());
        surface = c->color_buffers[c->state.target.latest];
        assert(surface[HEIGHT / 2U * WIDTH + 12U] == 0x000000ffU);
        assert(surface[HEIGHT / 2U * WIDTH + 28U] == 0x00ff00ffU);
        assert(surface[HEIGHT / 2U * WIDTH + 44U] == 0x0000ffffU);
        if (indexed)
            assert(memcmp(pixels, surface, sizeof(pixels)) == 0);
        else
            memcpy(pixels, surface, sizeof(pixels));
        wrap_close(c);
    }
    printf("PASS: test_wire_v9_packed_indexed_geometry\n");
}

/* A wire quad or polygon cut by the viewport edge keeps the GL provoking
 * vertex's colour on every piece: the quad's last vertex, the polygon's
 * first. */
static void test_rasterix_flat_shading_clipped_lowered(void)
{
    static const float cut_xy[4][2] = {
        { -0.5f, -0.5f }, { 1.5f, -0.5f }, { 1.5f, 0.5f }, { -0.5f, 0.5f }
    };
    static const struct { const char *name; uint32_t mode; unsigned provoking; } cases[2] = {
        { "clipped wire quad", 7U, 3U }, { "clipped wire polygon", 9U, 0U }
    };
    unsigned index;

    for (index = 0U; index < 2U; ++index) {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;

        wrap_state(c, MW_SHADE_MODEL, 0x1d00U);
        sec_capture_begin();
        flat_draw(c, cases[index].mode, cut_xy, 4U, 0);
        r = sec_capture_end(c);
        sec_expect_hardware(&r, 1U, cases[index].name);
        assert(s_sec_tri_count >= 2U);
        flat_expect(cases[index].name, 1, 0U, &cases[index].provoking);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_flat_shading_clipped_lowered\n");
}

/* The lightmap draw sends the same triangles twice, diffuse then lightmap;
 * both passes carry the flat colour. */
static void test_rasterix_flat_shading_lightmap(void)
{
    static const float list_xy[6][2] = {
        { -0.8f, -0.8f }, { -0.2f, -0.8f }, { -0.5f, 0.0f },
        { 0.2f, -0.8f }, { 0.8f, -0.8f }, { 0.5f, 0.0f }
    };
    unsigned batched;

    for (batched = 0U; batched < 2U; ++batched) {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
        struct sec_result r;
        unsigned i;

        wrap_upload(c, 1, 0x1908, 136U, 0);
        wrap_upload(c, 2, 0x1907, 255U, 0);
        wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_params(c, 2, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        wrap_stage(c, 1, 2, 1, MW_GL_MODULATE);
        /* The lightmap pass needs depth test and write: LEQUAL runs the passes
         * batched, ALWAYS alternates them per triangle. */
        sec_depth_setup(c, 1, batched ? 0x0203U : 0x0207U, 1);
        wrap_state(c, MW_SHADE_MODEL, 0x1d00U);
        sec_capture_begin();
        flat_draw(c, 4U, list_xy, 6U, 0);
        r = sec_capture_end(c);
        sec_expect_hardware(&r, 1U, "flat lightmap");
        assert(s_sec_tri_count == 4U);
        for (i = 0U; i < s_sec_tri_count; ++i) {
            int rgb[3];

            /* Batched: both diffuse triangles, then both lightmap ones.
             * Alternating: each triangle's diffuse and lightmap pass. */
            flat_rgb(batched ? (i % 2U ? 5U : 2U) : (i & 2U ? 5U : 2U), rgb);
            sec_expect_color(&s_sec_tri[i], rgb[0], rgb[1], rgb[2], "flat lightmap");
            assert(sec_gradient_is_zero(&s_sec_tri[i]));
        }
        wrap_close(c);
    }
    printf("PASS: test_rasterix_flat_shading_lightmap\n");
}

/* The alpha source of the texture environment in force for a triangle. */
static unsigned env_alpha_source(const struct sec_tri *t)
{
    return (t->texenv >> 12) & 3U;
}

static void env_expect_source(const struct sec_tri *t, unsigned want, const char *what,
                              unsigned index)
{
    if (env_alpha_source(t) != want) {
        fprintf(stderr, "FAIL %s: triangle %u has alpha source %u, expected %u\n", what, index,
                env_alpha_source(t), want);
        assert(0);
    }
}

/* GL_REPLACE with an RGB texture keeps the fragment alpha on the CPU
 * (texture_env: the texel colour with the incoming alpha), while the texture
 * is stored RGB565 and reads alpha 1.  So the alpha of the environment comes
 * from the primary colour for an RGB texture and from the texture for one
 * with alpha.  The texture of every draw decides, also when the GL
 * environment repeats: textures 1 (RGBA) and 2 (RGB) are drawn in one frame. */
static void test_rasterix_replace_alpha_follows_texture_class(void)
{
    static const unsigned names[] = { 1U, 2U, 2U, 1U, 2U };
    unsigned order, i;

    for (order = 0U; order < 2U; ++order) {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;
        const unsigned count = order == 0U ? 1U : (unsigned)(sizeof(names) / sizeof(names[0]));

        wrap_upload(c, 1, 0x1908, 136U, 0);
        wrap_upload(c, 2, 0x1907, 255U, 0);
        wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_params(c, 2, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        sec_capture_begin();
        for (i = 0U; i < count; ++i) {
            /* A single draw takes the RGB texture; the sequence repeats it. */
            wrap_stage(c, 0, order == 0U ? 2U : names[i], 1, MW_GL_REPLACE);
            wrap_draw(c);
        }
        r = sec_capture_end(c);
        sec_expect_hardware(&r, count, "REPLACE alpha");
        assert(s_sec_tri_count == count);
        for (i = 0U; i < count; ++i)
            env_expect_source(&s_sec_tri[i],
                              (order == 0U ? 2U : names[i]) == 2U ?
                                  (unsigned)RIX_TEXSRC_PRIMARY_COLOR :
                                  (unsigned)RIX_TEXSRC_TEXTURE,
                              "REPLACE alpha", i);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_replace_alpha_follows_texture_class\n");
}

/* The fields of the classic environment word a triangle was drawn with. */
static unsigned env_rgb_combine(const struct sec_tri *t)
{
    return t->texenv & 7U;
}

static unsigned env_rgb_source(const struct sec_tri *t)
{
    return (t->texenv >> 6) & 3U;
}

/* The classic environments follow the class (issue #441, GL 1.x table 3.22):
 * an ALPHA texture is stored (1, 1, 1, A) and takes its colour from the
 * primary colour under REPLACE, BLEND and ADD, while MODULATE by the white
 * texel needs nothing.  REPLACE of a LUMINANCE texture takes the alpha from
 * the primary colour, like an RGB one. */
static void test_rasterix_classic_env_follows_alpha_and_luminance(void)
{
    static const struct {
        uint32_t internal;
        uint32_t env;
        unsigned combine, rgb_source, alpha_source;
        const char *name;
    } cases[] = {
        { 0x1906U, MW_GL_REPLACE, RIX_TEX_REPLACE, RIX_TEXSRC_PRIMARY_COLOR,
          RIX_TEXSRC_TEXTURE, "ALPHA REPLACE" },
        { 0x1906U, 0x0be2U /* GL_BLEND */, RIX_TEX_REPLACE, RIX_TEXSRC_PRIMARY_COLOR,
          RIX_TEXSRC_TEXTURE, "ALPHA BLEND" },
        { 0x1906U, 0x0104U /* GL_ADD */, RIX_TEX_REPLACE, RIX_TEXSRC_PRIMARY_COLOR,
          RIX_TEXSRC_TEXTURE, "ALPHA ADD" },
        { 0x1906U, MW_GL_MODULATE, RIX_TEX_MODULATE, RIX_TEXSRC_TEXTURE,
          RIX_TEXSRC_TEXTURE, "ALPHA MODULATE" },
        { 0x1909U, MW_GL_REPLACE, RIX_TEX_REPLACE, RIX_TEXSRC_TEXTURE,
          RIX_TEXSRC_PRIMARY_COLOR, "LUMINANCE REPLACE" },
        { 0x1909U, MW_GL_MODULATE, RIX_TEX_MODULATE, RIX_TEXSRC_TEXTURE,
          RIX_TEXSRC_TEXTURE, "LUMINANCE MODULATE" },
        { 0x1908U, MW_GL_REPLACE, RIX_TEX_REPLACE, RIX_TEXSRC_TEXTURE,
          RIX_TEXSRC_TEXTURE, "RGBA REPLACE" },
    };
    unsigned i;

    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;

        wrap_upload(c, 1, cases[i].internal, 136U, 0);
        wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_stage(c, 0, 1, 1, cases[i].env);
        sec_capture_begin();
        wrap_draw(c);
        r = sec_capture_end(c);
        sec_expect_hardware(&r, 1U, cases[i].name);
        assert(s_sec_tri_count == 1U);
        if (env_rgb_combine(&s_sec_tri[0]) != cases[i].combine ||
            env_rgb_source(&s_sec_tri[0]) != cases[i].rgb_source) {
            fprintf(stderr, "FAIL %s: colour combine %u source %u, expected %u %u\n",
                    cases[i].name, env_rgb_combine(&s_sec_tri[0]),
                    env_rgb_source(&s_sec_tri[0]), cases[i].combine, cases[i].rgb_source);
            assert(0);
        }
        env_expect_source(&s_sec_tri[0], cases[i].alpha_source, cases[i].name, 0U);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_classic_env_follows_alpha_and_luminance\n");
}

/* The lightmap draw: unit 0 is REPLACE over texture 1, the lightmap is
 * multiplied in by a second pass whose blend multiplies the destination by
 * the pass's colour and alpha, so that pass keeps the texture's.  The first
 * pass follows its own texture class, and the second pass's environment must
 * be written even where both GL environments are REPLACE with one colour:
 * the two environments differ for an RGB or ALPHA diffuse texture. */
static void test_rasterix_replace_alpha_two_pass(void)
{
    static const float list_xy[6][2] = {
        { -0.8f, -0.8f }, { -0.2f, -0.8f }, { -0.5f, 0.0f },
        { 0.2f, -0.8f }, { 0.8f, -0.8f }, { 0.5f, 0.0f }
    };
    static const uint32_t diffuse[3] = { 0x1908U, 0x1907U, 0x1906U };
    unsigned kind, batched;

    for (kind = 0U; kind < 3U; ++kind) {
        for (batched = 0U; batched < 2U; ++batched) {
            const int rgb = diffuse[kind] == 0x1907U;
            const int alpha_only = diffuse[kind] == 0x1906U;
            mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP);
            struct sec_result r;
            unsigned i;

            wrap_upload(c, 1, diffuse[kind], rgb ? 255U : 136U, 0);
            wrap_upload(c, 2, 0x1907, 255U, 0);
            wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
            wrap_params(c, 2, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
            wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
            wrap_stage(c, 1, 2, 1, MW_GL_MODULATE);
            sec_depth_setup(c, 1, batched ? 0x0203U : 0x0207U, 1);
            sec_capture_begin();
            flat_draw(c, 4U, list_xy, 6U, 0);
            r = sec_capture_end(c);
            sec_expect_hardware(&r, 1U, "two-pass REPLACE alpha");
            assert(s_sec_tri_count == 4U);
            for (i = 0U; i < s_sec_tri_count; ++i) {
                const struct sec_tri *t = &s_sec_tri[i];
                const int lightmap_pass = (t->feature & RIX_FEATURE_BLEND) != 0U;

                env_expect_source(t, !lightmap_pass && rgb ? (unsigned)RIX_TEXSRC_PRIMARY_COLOR :
                                                             (unsigned)RIX_TEXSRC_TEXTURE,
                                  rgb ? "two-pass RGB REPLACE alpha" :
                                        "two-pass RGBA REPLACE alpha", i);
                if (env_rgb_source(t) != (!lightmap_pass && alpha_only ?
                                          (unsigned)RIX_TEXSRC_PRIMARY_COLOR :
                                          (unsigned)RIX_TEXSRC_TEXTURE)) {
                    fprintf(stderr, "FAIL two-pass kind %u: triangle %u colour source %u\n",
                            kind, i, env_rgb_source(t));
                    assert(0);
                }
            }
            wrap_close(c);
        }
    }
    printf("PASS: test_rasterix_replace_alpha_two_pass\n");
}

/* A triangle clipped by the viewport goes through the polygon clipper; the
 * secondary colour of the clipped vertices is interpolated like the primary. */
static void test_rasterix_secondary_clipped_triangle(void)
{
    static const struct sec_vertex big[3] = {
        { -1.6f, -1.6f, 0.0f, 0.0f, 1.0f }, { 1.6f, -1.6f, 0.0f, 0.0f, 1.0f },
        { 0.0f, 1.9f, 0.0f, 0.0f, 1.0f }
    };
    mw_ctx *c = wrap_open(0U);
    struct sec_result r;
    unsigned i;
    unsigned passes_b = 0U;

    sec_lighting(c, 1, 0);
    sec_depth_setup(c, 0, 0x0201U, 1);
    r = sec_run(c, big, 3U);
    sec_expect_hardware(&r, 1U, "clipped");
    assert(s_sec_tri_count >= 4U && (s_sec_tri_count % 2U) == 0U);
    for (i = 0U; i < s_sec_tri_count; ++i) {
        if (sec_is_pass_b(&s_sec_tri[i])) {
            ++passes_b;
            sec_expect_color(&s_sec_tri[i], 64, 128, 191, "clipped secondary");
        } else {
            sec_expect_color(&s_sec_tri[i], 128, 64, 32, "clipped primary");
        }
    }
    assert(passes_b * 2U == s_sec_tri_count);
    wrap_close(c);
    printf("PASS: test_rasterix_secondary_clipped_triangle\n");
}

/* A point carries its own secondary colour in a second pass. */
static void test_rasterix_secondary_point(void)
{
    uint8_t packet[24 + 8 + 76];
    mw_ctx *c = wrap_open(0U);
    struct sec_result r;
    uint8_t *q = packet + 32;
    unsigned i;

    sec_lighting(c, 1, 0);
    sec_depth_setup(c, 0, 0x0201U, 1);
    wrap_state(c, MW_POINT_SIZE, sec_bits(3.0f));
    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, sizeof(packet));
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, 8U + 76U);
    mw_put_be32(packet + 24, 0U);
    mw_put_be32(packet + 28, 1U);
    mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 44, 1.0f);
    mw_put_bef(q + 60, 1.0f);
    mw_put_bef(q + 72, 1.0f);
    sec_capture_begin();
    assert(mw_host_submit(c, packet, sizeof(packet)) == MW_STATUS_OK);
    r = sec_capture_end(c);
    sec_expect_hardware(&r, 1U, "point");
    assert(s_sec_tri_count >= 2U && (s_sec_tri_count % 2U) == 0U);
    for (i = 0U; i < s_sec_tri_count; ++i) {
        if (sec_is_pass_b(&s_sec_tri[i]))
            sec_expect_color(&s_sec_tri[i], 64, 128, 191, "point secondary");
        else
            sec_expect_color(&s_sec_tri[i], 128, 64, 32, "point primary");
    }
    wrap_close(c);
    printf("PASS: test_rasterix_secondary_point\n");
}

/* Every condition that keeps a secondary-colour draw on the CPU, and the
 * reason it records. */
static void test_rasterix_secondary_cpu_cases(void)
{
    enum { BLEND, ALPHA_TEST, TWO_UNITS, THIRD_UNIT, FOG, COMBINE_UNUSABLE, CASES };
    static const char *const names[CASES] = {
        "blend", "alpha test", "two texture units", "third texture unit", "fog",
        "combine without a mapping"
    };
    static const uint32_t reasons[CASES] = {
        ZZ9K_MGL_FALLBACK_GL13_TEXTURE, ZZ9K_MGL_FALLBACK_GL13_TEXTURE,
        ZZ9K_MGL_FALLBACK_GL13_TEXTURE, ZZ9K_MGL_FALLBACK_GL13_TEXTURE,
        ZZ9K_MGL_FALLBACK_FOG, ZZ9K_MGL_FALLBACK_GL13_TEXTURE
    };
    unsigned index;

    for (index = 0U; index < CASES; ++index) {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;

        wrap_upload(c, 1, 0x1908, 255U, 0);
        wrap_upload(c, 2, 0x1908, 255U, 0);
        wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_params(c, 2, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        sec_lighting(c, 1, 0);
        sec_depth_setup(c, 1, 0x0203U, 1);
        switch (index) {
        case BLEND:
            wrap_state(c, MW_BLEND, 1U);
            break;
        case ALPHA_TEST:
            wrap_alpha_test(c);
            break;
        case TWO_UNITS:
            wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
            wrap_stage(c, 1, 2, 1, MW_GL_MODULATE);
            break;
        case THIRD_UNIT:
            wrap_stage(c, 2, 1, 1, MW_GL_MODULATE);
            break;
        case FOG:
            wrap_state(c, MW_FOG, 1U);
            break;
        default:
            /* A combiner that reads another unit has no RasterIX mapping. */
            wrap_stage(c, 0, 1, 1, MW_GL_COMBINE);
            {
                const uint32_t values[17] = {
                    0, MW_GL_REPLACE, MW_GL_REPLACE,
                    MW_GL_TEXTURE0 + 1U, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
                    MW_GL_TEXTURE0 + 1U, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
                    MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
                    MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA,
                    0x3f800000U, 0x3f800000U
                };

                wire_combine(c, values);
            }
            break;
        }
        r = sec_run(c, s_sec_quad, 6U);
        if (r.hardware != 0U || r.software != 1U || r.reason != reasons[index] ||
            s_sec_tri_count != 0U) {
            fprintf(stderr, "FAIL %s: hw=%u sw=%u reason=%u triangles=%u\n", names[index],
                    r.hardware, r.software, (unsigned)r.reason, s_sec_tri_count);
            assert(0);
        }
        wrap_close(c);
    }
    printf("PASS: test_rasterix_secondary_cpu_cases\n");
}

/* Blend equations go to RasterIX in bits 11:9 of the feature register on an
 * image that reports BLEND_EQUATION; without it every equation but ADD stays
 * on the CPU. The equation does not matter without blending, and a pass the
 * backend blends itself (the secondary colour) always adds. */
static void test_rasterix_blend_equations(void)
{
    static const struct {
        uint32_t gl;
        unsigned rix;
    } equations[] = {
        { 0x8006U, RIX_BLEND_EQUATION_ADD },
        { 0x800aU, RIX_BLEND_EQUATION_SUBTRACT },
        { 0x800bU, RIX_BLEND_EQUATION_REVERSE_SUBTRACT },
        { 0x8007U, RIX_BLEND_EQUATION_MIN },
        { 0x8008U, RIX_BLEND_EQUATION_MAX },
    };
    static const uint32_t factors[4] = { 0x0302U, 1U, 0x0302U, 1U };
    unsigned cap, index, i;

    for (cap = 0U; cap < 2U; ++cap) {
        for (index = 0U; index < sizeof(equations) / sizeof(equations[0]); ++index) {
            mw_ctx *c = wrap_open(cap ? RIX_DRV_TEXTURE_CAP_BLEND_EQUATION : 0U);
            struct sec_result r;
            int hardware = cap || equations[index].rix == RIX_BLEND_EQUATION_ADD;

            wrap_state(c, MW_BLEND, 1U);
            sec_state(c, MW_BLEND_FACTORS, factors, 4U);
            wrap_state(c, MW_BLEND_EQUATION, equations[index].gl);
            r = sec_run(c, s_sec_quad, 6U);
            if (!hardware) {
                if (r.hardware != 0U || r.software != 1U ||
                    r.reason != ZZ9K_MGL_FALLBACK_BLEND_EQUATION || s_sec_tri_count != 0U) {
                    fprintf(stderr, "FAIL equation %04x without the capability: hw=%u sw=%u "
                            "reason=%u\n", (unsigned)equations[index].gl, r.hardware,
                            r.software, (unsigned)r.reason);
                    assert(0);
                }
                wrap_close(c);
                continue;
            }
            sec_expect_hardware(&r, 1U, "blend equation");
            assert(s_sec_tri_count == 2U);
            for (i = 0U; i < s_sec_tri_count; ++i) {
                const struct sec_tri *t = &s_sec_tri[i];

                if ((t->feature & RIX_FEATURE_BLEND) == 0U ||
                    ((t->feature & RIX_FEATURE_BLEND_EQUATION_MASK) >>
                     RIX_FEATURE_BLEND_EQUATION_SHIFT) != equations[index].rix) {
                    fprintf(stderr, "FAIL equation %04x: feature=%08x\n",
                            (unsigned)equations[index].gl, (unsigned)t->feature);
                    assert(0);
                }
            }
            wrap_close(c);
        }
    }

    /* GL_MAX left set with blending off: an ordinary draw, on any image. */
    {
        mw_ctx *c = wrap_open(0U);
        struct sec_result r;

        wrap_state(c, MW_BLEND_EQUATION, 0x8008U);
        r = sec_run(c, s_sec_quad, 6U);
        sec_expect_hardware(&r, 1U, "equation without blending");
        for (i = 0U; i < s_sec_tri_count; ++i)
            assert((s_sec_tri[i].feature &
                    (RIX_FEATURE_BLEND | RIX_FEATURE_BLEND_EQUATION_MASK)) == 0U);
        wrap_close(c);
    }

    /* A secondary-colour draw does not blend, so GL_MAX left set must not
     * reach the pass that adds, in either pass order (LEQUAL and LESS). */
    for (index = 0U; index < 2U; ++index) {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_BLEND_EQUATION);
        struct sec_result r;
        unsigned adding = 0U;

        sec_lighting(c, 1, 0);
        sec_depth_setup(c, 1, index ? 0x0201U : 0x0203U, 1);
        wrap_state(c, MW_BLEND_EQUATION, 0x8008U);
        r = sec_run(c, s_sec_quad, 6U);
        sec_expect_hardware(&r, 1U, "secondary with a stale equation");
        for (i = 0U; i < s_sec_tri_count; ++i) {
            assert((s_sec_tri[i].feature & RIX_FEATURE_BLEND_EQUATION_MASK) == 0U);
            adding += sec_adds(&s_sec_tri[i]) ? 1U : 0U;
        }
        assert(adding == 2U);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_blend_equations\n");
}

/* A colour mask that keeps some of red, green and blue goes to RasterIX on an
 * image that reports COLOR_MASK, with the mask bits as GL gave them; an older
 * image masks whole bytes of the RGB565 pixel, so such a draw stays on the
 * CPU. All of red, green and blue, or none of them, is exact on any image. */
static void test_rasterix_color_mask(void)
{
    static const uint32_t masks[][4] = {
        { 1U, 0U, 1U, 1U }, { 1U, 0U, 0U, 1U }, { 0U, 1U, 0U, 0U },
        { 0U, 1U, 1U, 1U }, { 1U, 1U, 0U, 0U }, { 0U, 0U, 1U, 1U },
        { 1U, 1U, 1U, 0U }, { 0U, 0U, 0U, 1U },
    };
    unsigned cap, index, i;

    for (cap = 0U; cap < 2U; ++cap) {
        for (index = 0U; index < sizeof(masks) / sizeof(masks[0]); ++index) {
            const uint32_t *m = masks[index];
            unsigned rgb = (m[0] << 2) | (m[1] << 1) | m[2];
            unsigned want = (m[0] << 3) | (m[1] << 2) | (m[2] << 1) | m[3];
            int hardware = cap || rgb == 0U || rgb == 7U;
            mw_ctx *c = wrap_open(cap ? RIX_DRV_TEXTURE_CAP_COLOR_MASK : 0U);
            struct sec_result r;

            sec_state(c, MW_COLOR_MASK, m, 4U);
            r = sec_run(c, s_sec_quad, 6U);
            if (!hardware) {
                if (r.hardware != 0U || r.software != 1U || s_sec_tri_count != 0U) {
                    fprintf(stderr, "FAIL mask %u%u%u%u without the capability: hw=%u sw=%u\n",
                            (unsigned)m[0], (unsigned)m[1], (unsigned)m[2], (unsigned)m[3],
                            r.hardware, r.software);
                    assert(0);
                }
                wrap_close(c);
                continue;
            }
            sec_expect_hardware(&r, 1U, "colour mask");
            assert(s_sec_tri_count == 2U);
            for (i = 0U; i < s_sec_tri_count; ++i) {
                if (sec_color_mask(&s_sec_tri[i]) != want) {
                    fprintf(stderr, "FAIL mask %u%u%u%u: fragment=%08x\n",
                            (unsigned)m[0], (unsigned)m[1], (unsigned)m[2], (unsigned)m[3],
                            (unsigned)s_sec_tri[i].fragment);
                    assert(0);
                }
            }
            wrap_close(c);
        }
    }
    printf("PASS: test_rasterix_color_mask\n");
}

/* A frame of many alternating two-pass draws, textured and not, plus plain
 * draws that follow one, must fit the command buffer accounting: no draw is
 * refused, and every secondary-colour draw sends the same number of
 * triangles in each pass. */
static void test_rasterix_secondary_command_budget(void)
{
    enum { KINDS = 5U, DRAWS = 140U };
    mw_ctx *c = wrap_open(0U);
    struct sec_result r;
    unsigned draw, i, pass_a = 0U, pass_b = 0U, secondary_draws = 0U;

    wrap_upload(c, 1, 0x1908, 255U, 0);
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    sec_lighting(c, 1, 0);
    sec_capture_begin();
    for (draw = 0U; draw < DRAWS; ++draw) {
        switch (draw % KINDS) {
        case 0U: /* writes, alternating */
            wrap_stage(c, 0, 1, 0, MW_GL_MODULATE);
            sec_depth_setup(c, 1, 0x0203U, 1);
            ++secondary_draws;
            break;
        case 1U: /* alternating, no depth test */
            sec_depth_setup(c, 0, 0x0201U, 1);
            ++secondary_draws;
            break;
        case 2U: /* textured, writes, alternating */
            wrap_stage(c, 0, 1, 1, MW_GL_MODULATE);
            sec_depth_setup(c, 1, 0x0203U, 1);
            ++secondary_draws;
            break;
        case 3U: /* the same state without the secondary colour */
            sec_lighting(c, 0, 0);
            break;
        default: /* an unlit draw after it */
            wrap_state(c, MW_LIGHTING, 0U);
            break;
        }
        sec_draw(c, s_sec_quad, 6U);
        if (draw % KINDS == 3U)
            sec_lighting(c, 1, 0);
        else if (draw % KINDS == 4U)
            wrap_state(c, MW_LIGHTING, 1U);
    }
    r = sec_capture_end(c);
    sec_expect_hardware(&r, DRAWS, "command budget");
    /* Recorded commands overran one command buffer's budget. */
    assert(s_sec_stream_words > MINIGL_RIX_COMMAND_WORD_BUDGET);
    for (i = 0U; i < s_sec_tri_count; ++i) {
        if (sec_is_pass_b(&s_sec_tri[i]))
            ++pass_b;
        else
            ++pass_a;
    }
    assert(pass_b == secondary_draws * 2U);
    assert(pass_a == DRAWS * 2U);
    wrap_close(c);
    printf("PASS: test_rasterix_secondary_command_budget\n");
}

/* DOT3, the ATI combine3 functions and a ZERO or ONE source next to
 * GL_CONSTANT run on RasterIX only when the image reports COMBINE; the
 * TEX_ENV_EXT register then follows every environment, zero for the others.
 * A ZERO or ONE source without GL_CONSTANT keeps reading the constant
 * register set to zero, on any image. */
static void test_rasterix_combine_extension(void)
{
#define CX_ONE 0x3f800000U
#define CX_TWO 0x40000000U
#define CX_FOUR 0x40800000U
    static const struct {
        const char *name;
        uint32_t combine[17];
        uint32_t env, ext;
        int needs_cap;
    } cases[] = {
        { "dot3 rgb",
          { 0, MW_GL_DOT3_RGB, MW_GL_REPLACE,
            MW_GL_TEXTURE0, MW_GL_CONSTANT, MW_GL_PREVIOUS,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, CX_ONE, CX_ONE },
          0x00280106U, 0x0U, 1 },
        /* EXT dot3 ignores RGB_SCALE; DOT3_RGBA reads no alpha argument. */
        { "dot3 rgba ext with scale 4",
          { 0, MW_GL_DOT3_RGBA_EXT, MW_GL_MODULATE_ADD_ATI,
            MW_GL_TEXTURE0, MW_GL_CONSTANT, MW_GL_PREVIOUS,
            MW_GL_TEXTURE0 + 3U, MW_GL_TEXTURE0 + 3U, MW_GL_TEXTURE0 + 3U,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, CX_FOUR, CX_FOUR },
          0x00282107U, 0x0U, 1 },
        { "dot3 rgba arb with scales 2 and 4",
          { 0, MW_GL_DOT3_RGBA, MW_GL_REPLACE,
            MW_GL_TEXTURE0, MW_GL_CONSTANT, MW_GL_PREVIOUS,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, CX_TWO, CX_FOUR },
          0x48282107U, 0x0U, 1 },
        { "modulate add, modulate subtract",
          { 0, MW_GL_MODULATE_ADD_ATI, MW_GL_MODULATE_SUBTRACT_ATI,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_CONSTANT,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_CONSTANT,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, CX_ONE, CX_ONE },
          0x00a98609U, 0xdU, 1 },
        { "modulate signed add",
          { 0, MW_GL_MODULATE_SIGNED_ADD_ATI, MW_GL_REPLACE,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PRIMARY_COLOR,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_ONE_MINUS_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, CX_ONE, CX_ONE },
          0x00e80a01U, 0x2U, 1 },
        /* ONE as arg2 and ZERO as the alpha source with GL_CONSTANT live. */
        { "zero and one next to constant",
          { 0, MW_GL_INTERPOLATE, MW_GL_REPLACE,
            MW_GL_CONSTANT, MW_GL_TEXTURE0, MW_GL_ONE,
            MW_GL_ZERO, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, CX_ONE, CX_ONE },
          0x00e81444U, 0xc0U, 1 },
        { "zero without constant",
          { 0, MW_GL_ADD, MW_GL_REPLACE,
            MW_GL_TEXTURE0, MW_GL_ZERO, MW_GL_PREVIOUS,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, CX_ONE, CX_ONE },
          0x00280102U, 0x0U, 0 },
    };
    static const uint32_t caps[] = { RIX_DRV_TEXTURE_CAP_COMBINE, 0U };
    unsigned index, cap_index;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        for (cap_index = 0U; cap_index < 2U; ++cap_index) {
            mw_ctx *c = wrap_open(caps[cap_index]);
            struct wrap_result r;

            wrap_upload(c, 1, 0x1908, 255U, 0);
            wrap_params(c, 1, 0x2600, MW_GL_REPEAT, MW_GL_REPEAT);
            wrap_stage(c, 0, 1, 1, MW_GL_COMBINE);
            wire_combine(c, cases[index].combine);
            r = wrap_run(c);
            if (caps[cap_index] != 0U || !cases[index].needs_cap) {
                wrap_expect_hardware(&r, cases[index].name);
                if (r.envs != 1U || r.env[0] != cases[index].env ||
                    r.exts != (caps[cap_index] != 0U ? 1U : 0U) ||
                    (r.exts != 0U && r.ext[0] != cases[index].ext)) {
                    fprintf(stderr, "FAIL %s (cap %u): env %u %08x ext %u %08x\n",
                            cases[index].name, (unsigned)caps[cap_index], r.envs,
                            (unsigned)r.env[0], r.exts, (unsigned)r.ext[0]);
                    assert(0);
                }
            } else {
                wrap_expect_cpu(&r, cases[index].name);
            }
            wrap_close(c);
        }
    }

    /* A classic environment writes TEX_ENV_EXT as zero, so a combine3 word
     * of an earlier draw does not stay in force. */
    {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_COMBINE);
        struct wrap_result r;

        wrap_upload(c, 1, 0x1908, 255U, 0);
        wrap_params(c, 1, 0x2600, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_stage(c, 0, 1, 1, MW_GL_COMBINE);
        wire_combine(c, cases[3].combine);
        r = wrap_run(c);
        assert(r.exts == 1U && r.ext[0] == cases[3].ext);
        wrap_stage(c, 0, 1, 1, MW_GL_MODULATE);
        r = wrap_run(c);
        wrap_expect_hardware(&r, "classic after combine3");
        assert(r.exts == 1U && r.ext[0] == 0U);
        wrap_close(c);
    }

    /* The two-pass lightmap path with the extra register in every state:
     * the command budget must count it. */
    {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_COMBINE | RIX_DRV_TEXTURE_CAP_LOD);
        struct wrap_result r;

        wrap_upload(c, 1, 0x1908, 255U, 0);
        wrap_upload(c, 2, 0x1908, 255U, 1);
        wrap_params(c, 1, 0x2600, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_params(c, 2, 0x2600, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
        wrap_stage(c, 1, 2, 1, MW_GL_MODULATE);
        wrap_state(c, MW_DEPTH_TEST, 1);
        wrap_state(c, MW_DEPTH_FUNC, 0x0203U);
        wrap_state(c, MW_DEPTH_MASK, 1);
        r = wrap_run(c);
        assert(r.hardware == 1U && r.software == 0U && r.words == 2U);
        assert(r.exts >= 1U && r.ext[0] == 0U && (r.exts == 1U || r.ext[1] == 0U));
        wrap_close(c);
    }
#undef CX_ONE
#undef CX_TWO
#undef CX_FOUR
    printf("PASS: test_rasterix_combine_extension\n");
}

static int cube_near(float a, float b)
{
    return fabsf(a - b) < 1.0e-4f;
}

static void cube_upload(mw_ctx *c, uint32_t name, unsigned faces)
{
    static const uint8_t color[6][4] = {
        { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 },
        { 255, 255, 0, 255 }, { 0, 255, 255, 255 }, { 255, 0, 255, 255 }
    };
    unsigned face;

    for (face = 0U; face < faces && face < 6U; ++face) {
        uint32_t bytes = wire_begin(MW_TEXTURE_CUBE_IMAGE_RAW, 64U);

        mw_put_be32(s_wire + 24, name);
        mw_put_be32(s_wire + 28, face);
        mw_put_be32(s_wire + 32, 0U);
        mw_put_be32(s_wire + 36, 0x1908U);
        mw_put_be32(s_wire + 40, 1U);
        mw_put_be32(s_wire + 44, 1U);
        mw_put_be32(s_wire + 48, 0x1908U);
        mw_put_be32(s_wire + 52, 0x1401U);
        mw_put_be32(s_wire + 56, 1U);
        mw_put_be32(s_wire + 80, 4U);
        memcpy(s_wire + 84, color[face], 4U);
        assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
    }
    wrap_params(c, name, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
}

/* One triangle.  dir[vertex][3] is the cube direction (S, T, R). */
static void cube_draw_dirs(mw_ctx *c, const float dir[3][3])
{
    static const float xy[3][2] = { { 0.0f, 0.6f }, { -0.6f, -0.6f }, { 0.6f, -0.6f } };
    static uint8_t packet[24 + 8 + 3 * 76];
    uint8_t *q = packet + 32;
    unsigned i;

    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, sizeof(packet));
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, 8U + 3U * 76U);
    mw_put_be32(packet + 24, 4U);
    mw_put_be32(packet + 28, 3U);
    for (i = 0U; i < 3U; ++i, q += 76) {
        mw_put_bef(q, xy[i][0]);
        mw_put_bef(q + 4, xy[i][1]);
        mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, 1.0f);
        mw_put_bef(q + 20, 1.0f);
        mw_put_bef(q + 24, 1.0f);
        mw_put_bef(q + 28, 1.0f);
        mw_put_bef(q + 32, dir[i][0]);
        mw_put_bef(q + 36, dir[i][1]);
        mw_put_bef(q + 40, dir[i][2]);
        mw_put_bef(q + 44, 1.0f);
    }
    assert(mw_host_submit(c, packet, sizeof(packet)) == MW_STATUS_OK);
}

static struct wrap_result cube_run_dirs(mw_ctx *c, const float dir[3][3])
{
    struct wrap_result result;

    minigl_raster_reset_frame_counters();
    s_texture_word_count = 0U;
    s_page_word_count = 0U;
    s_descriptor_count = 0U;
    s_capture_texture_words = 1;
    cube_draw_dirs(c, dir);
    (void)minigl_raster_finish();
    s_capture_texture_words = 0;
    result.hardware = minigl_raster_draws_hardware();
    result.software = minigl_raster_draws_software();
    result.reason = minigl_raster_first_fallback_reason();
    result.words = s_texture_word_count;
    result.word[0] = s_page_word_count > 0U ? s_page_words[0] : 0U;
    result.word[1] = s_page_word_count > 1U ? s_page_words[1] : 0U;
    result.lods = s_descriptor_count;
    result.lod[0] = 0U;
    result.lod[1] = 0U;
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    return result;
}

static void cube_expect_ratio(const char *what, float s, float t)
{
    if (s_descriptor_count < 1U ||
        !cube_near(s_descriptor_ratio[0][0], s) ||
        !cube_near(s_descriptor_ratio[0][1], t)) {
        fprintf(stderr, "FAIL %s: descriptors=%u s/q=%g t/q=%g\n", what,
                s_descriptor_count,
                s_descriptor_count ? s_descriptor_ratio[0][0] : 0.0,
                s_descriptor_count ? s_descriptor_ratio[0][1] : 0.0);
        assert(0);
    }
}

static void test_rasterix_cube_faces(void)
{
    static const float pos_x[3][3] = { { 1, 0, 0 }, { 1, 0, 0 }, { 1, 0, 0 } };
    static const float neg_x[3][3] = { { -1, 0, 0 }, { -1, 0, 0 }, { -1, 0, 0 } };
    static const float pos_y[3][3] = { { 0, 1, 0 }, { 0, 1, 0 }, { 0, 1, 0 } };
    static const float neg_y[3][3] = { { 0, -1, 0 }, { 0, -1, 0 }, { 0, -1, 0 } };
    static const float pos_z[3][3] = { { 0, 0, 1 }, { 0, 0, 1 }, { 0, 0, 1 } };
    static const float neg_z[3][3] = { { 0, 0, -1 }, { 0, 0, -1 }, { 0, 0, -1 } };
    static const float tie_xy[3][3] = { { 1, 1, 0 }, { 1, 1, 0 }, { 1, 1, 0 } };
    static const float projected[3][3] = { { 2, 0, -2 }, { 2, 0, -2 }, { 2, 0, -2 } };
    static const float zero[3][3] = { { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } };
    static const float cross[3][3] = { { 1, 0.2f, 0 }, { 0.2f, 1, 0 }, { 0, 0, 1 } };
    static const float nan_dir[3][3] = { { 1, 0, 0 }, { 0, 0, 0 }, { 1, 0, 0 } };
    const float (*faces[6])[3] = { pos_x, neg_x, pos_y, neg_y, pos_z, neg_z };
    uint32_t face_word[6];
    unsigned i;
    mw_ctx *c;
    struct wrap_result r;
    float nandir[3][3];

    c = wrap_open(0U);
    cube_upload(c, 1, 6U);
    wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
    for (i = 0U; i < 6U; ++i) {
        r = cube_run_dirs(c, faces[i]);
        wrap_expect_hardware(&r, "face");
        assert(r.words == 1U);
        face_word[i] = r.word[0];
    }
    for (i = 1U; i < 6U; ++i)
        assert(face_word[i] != face_word[0]);
    /* Two draws, no present between them. begin_draw records +X first, so
     * the -X draw must not keep +X's pages by inheriting that slot. */
    minigl_raster_reset_frame_counters();
    s_page_word_count = 0U;
    s_texture_word_count = 0U;
    s_capture_texture_words = 1;
    cube_draw_dirs(c, pos_x);
    cube_draw_dirs(c, neg_x);
    (void)minigl_raster_finish();
    s_capture_texture_words = 0;
    if (minigl_raster_draws_hardware() != 2U || minigl_raster_draws_software() != 0U ||
        s_page_word_count < 2U || s_page_words[0] != face_word[0] ||
        s_page_words[1] != face_word[1]) {
        fprintf(stderr, "FAIL consecutive faces: hw=%u sw=%u pages=%u %08x %08x\n",
                minigl_raster_draws_hardware(), minigl_raster_draws_software(),
                s_page_word_count,
                s_page_word_count > 0U ? s_page_words[0] : 0U,
                s_page_word_count > 1U ? s_page_words[1] : 0U);
        assert(0);
    }
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);

    r = cube_run_dirs(c, tie_xy);
    wrap_expect_hardware(&r, "tie +X");
    assert(r.word[0] == face_word[0]);
    cube_expect_ratio("tie projects to s=0.5 t=0", 0.5f, 0.0f);
    r = cube_run_dirs(c, projected);
    wrap_expect_hardware(&r, "projective +X");
    assert(r.word[0] == face_word[0]);
    cube_expect_ratio("S/Q T/Q of (2,0,-2)", 1.0f, 0.5f);
    r = cube_run_dirs(c, zero);
    wrap_expect_hardware(&r, "zero direction");
    assert(r.word[0] == face_word[0]);
    cube_expect_ratio("zero direction centre", 0.5f, 0.5f);
    r = cube_run_dirs(c, cross);
    if (r.hardware != 1U || r.software != 0U || r.words < 2U) {
        fprintf(stderr, "FAIL crossing: hw=%u sw=%u words=%u\n",
                r.hardware, r.software, r.words);
        assert(0);
    }
    wrap_close(c);

    c = wrap_open(0U);
    cube_upload(c, 1, 5U);
    wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
    r = cube_run_dirs(c, pos_x);
    if (r.hardware != 0U || r.software != 1U ||
        r.reason != ZZ9K_MGL_FALLBACK_TEXTURE_NO_LEVEL0) {
        fprintf(stderr, "FAIL incomplete faces: hw=%u sw=%u reason=%u\n",
                r.hardware, r.software, (unsigned)r.reason);
        assert(0);
    }
    wrap_close(c);

    c = wrap_open(0U);
    cube_upload(c, 1, 6U);
    wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
    wrap_float_param(c, 1, MW_GL_TEXTURE_MAX_ANISOTROPY, 2.0f);
    r = cube_run_dirs(c, pos_x);
    wrap_expect_cpu(&r, "anisotropy");
    wrap_close(c);

    c = wrap_open(0U);
    cube_upload(c, 1, 6U);
    wrap_stage(c, 1, 1, 2, MW_GL_REPLACE);
    r = cube_run_dirs(c, pos_x);
    wrap_expect_cpu(&r, "unit 1 cube");
    wrap_close(c);

    c = wrap_open(0U);
    cube_upload(c, 1, 6U);
    wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
    memcpy(nandir, nan_dir, sizeof(nandir));
    nandir[1][0] = nanf("");
    r = cube_run_dirs(c, (const float (*)[3])nandir);
    if (r.hardware != 0U || r.software != 1U ||
        r.reason != ZZ9K_MGL_FALLBACK_GL13_TEXTURE) {
        fprintf(stderr, "FAIL non-finite: hw=%u sw=%u reason=%u\n",
                r.hardware, r.software, (unsigned)r.reason);
        assert(0);
    }
    wrap_close(c);

    /* The secondary colour is a second pass over the op's triangles, and a
     * cube op changes its texture between them: the draw stays on the CPU. */
    c = wrap_open(0U);
    cube_upload(c, 1, 6U);
    wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
    sec_lighting(c, 1, 0);
    r = cube_run_dirs(c, pos_x);
    if (r.hardware != 0U || r.software != 1U ||
        r.reason != ZZ9K_MGL_FALLBACK_GL13_TEXTURE || r.words != 0U) {
        fprintf(stderr, "FAIL cube with secondary colour: hw=%u sw=%u reason=%u words=%u\n",
                r.hardware, r.software, (unsigned)r.reason, r.words);
        assert(0);
    }
    wrap_close(c);

    /* Alternating faces: each switch pays a texture state.  Enough of them
     * overflow a command buffer that forgot those words. */
    {
        enum { N = 250 };
        static uint8_t packet[24 + 8 + N * 3 * 76];
        uint8_t *q;
        unsigned tri;

        c = wrap_open(0U);
        cube_upload(c, 1, 6U);
        wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
        memset(packet, 0, sizeof(packet));
        mw_put_be32(packet, MW_MAGIC);
        mw_put_be32(packet + 4, MW_VERSION);
        mw_put_be32(packet + 8, (uint32_t)sizeof(packet));
        mw_put_be32(packet + 12, 1U);
        mw_put_be32(packet + 16, MW_DRAW_OBJECT);
        mw_put_be32(packet + 20, 8U + N * 3U * 76U);
        mw_put_be32(packet + 24, 4U);
        mw_put_be32(packet + 28, N * 3U);
        q = packet + 32;
        for (tri = 0U; tri < N; ++tri) {
            static const float axis[6][3] = {
                { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 },
                { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 }
            };
            float x = -0.9f + (float)(tri % 20U) * 0.08f;
            float y = -0.9f + (float)(tri / 20U) * 0.15f;
            unsigned v;

            for (v = 0U; v < 3U; ++v, q += 76) {
                mw_put_bef(q, x + (v == 1U ? 0.03f : 0.0f));
                mw_put_bef(q + 4, y + (v == 2U ? 0.03f : 0.0f));
                mw_put_bef(q + 12, 1.0f);
                mw_put_bef(q + 16, 1.0f);
                mw_put_bef(q + 20, 1.0f);
                mw_put_bef(q + 24, 1.0f);
                mw_put_bef(q + 28, 1.0f);
                mw_put_bef(q + 32, axis[tri % 6U][0]);
                mw_put_bef(q + 36, axis[tri % 6U][1]);
                mw_put_bef(q + 40, axis[tri % 6U][2]);
                mw_put_bef(q + 44, 1.0f);
            }
        }
        minigl_raster_reset_frame_counters();
        s_texture_word_count = 0U;
        s_capture_texture_words = 1;
        assert(mw_host_submit(c, packet, (uint32_t)sizeof(packet)) == MW_STATUS_OK);
        (void)minigl_raster_finish();
        s_capture_texture_words = 0;
        if (minigl_raster_draws_hardware() != 1U || minigl_raster_draws_software() != 0U ||
            s_texture_word_count < N) {
            fprintf(stderr, "FAIL face switches: hw=%u sw=%u words=%u\n",
                    minigl_raster_draws_hardware(), minigl_raster_draws_software(),
                    s_texture_word_count);
            assert(0);
        }
        assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
        wrap_close(c);
    }
    printf("PASS: test_rasterix_cube_faces\n");
}

/* ---- Review findings on unit-0 cube maps ---------------------------------- */

/* Six `size` square faces; face +X also has level 1.  Nearest filtering, so
 * the chain beyond that is not needed. */
static void cube_upload_size(mw_ctx *c, uint32_t name, unsigned size, uint32_t internal)
{
    static uint8_t texels[16 * 16 * 4];
    unsigned face, level, i;

    for (i = 0U; i < sizeof(texels); ++i)
        texels[i] = (i & 3U) == 3U ? 255U : (uint8_t)(i * 7U + 3U);
    for (face = 0U; face < 6U; ++face) {
        for (level = 0U; level < (face == 0U ? 2U : 1U); ++level) {
            unsigned dim = size >> level;
            uint32_t data = dim * dim * 4U;
            uint32_t bytes = wire_begin(MW_TEXTURE_CUBE_IMAGE_RAW, 60U + data);

            mw_put_be32(s_wire + 24, name);
            mw_put_be32(s_wire + 28, face);
            mw_put_be32(s_wire + 32, level);
            mw_put_be32(s_wire + 36, internal);
            mw_put_be32(s_wire + 40, dim);
            mw_put_be32(s_wire + 44, dim);
            mw_put_be32(s_wire + 48, 0x1908U);
            mw_put_be32(s_wire + 52, 0x1401U);
            mw_put_be32(s_wire + 56, 1U);
            mw_put_be32(s_wire + 80, data);
            memcpy(s_wire + 84, texels, data);
            assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
        }
    }
    wrap_params(c, name, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
}

static void wire_cube_sub(mw_ctx *c, uint32_t name, uint32_t face, uint32_t level,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          const uint8_t *data, uint32_t data_bytes)
{
    uint32_t bytes = wire_begin(MW_TEXTURE_CUBE_SUB_RAW, 64U + ((data_bytes + 3U) & ~3U));

    mw_put_be32(s_wire + 24, name);
    mw_put_be32(s_wire + 28, face);
    mw_put_be32(s_wire + 32, level);
    mw_put_be32(s_wire + 36, x);
    mw_put_be32(s_wire + 40, y);
    mw_put_be32(s_wire + 44, w);
    mw_put_be32(s_wire + 48, h);
    mw_put_be32(s_wire + 52, 0x1908U);
    mw_put_be32(s_wire + 56, 0x1401U);
    mw_put_be32(s_wire + 60, 1U);
    mw_put_be32(s_wire + 84, data_bytes);
    memcpy(s_wire + 88, data, data_bytes);
    assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
}

/* One MW_DRAW_OBJECT of `tris` triangles.  dir is the cube direction of every
 * vertex, rgba its colour (NULL: white), xy its clip position. */
static void cube_draw_tris(mw_ctx *c, unsigned tris, const float (*dir)[3][3],
                           const float (*rgba)[3][4], const float (*xy)[3][2])
{
    static uint8_t packet[24 + 8 + 4 * 3 * 76];
    uint32_t total = 32U + tris * 3U * 76U;
    uint8_t *q = packet + 32;
    unsigned t, v, k;

    assert(tris <= 4U);
    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, total);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, 8U + tris * 3U * 76U);
    mw_put_be32(packet + 24, 4U);
    mw_put_be32(packet + 28, tris * 3U);
    for (t = 0U; t < tris; ++t) {
        for (v = 0U; v < 3U; ++v, q += 76) {
            mw_put_bef(q, xy[t][v][0]);
            mw_put_bef(q + 4, xy[t][v][1]);
            mw_put_bef(q + 12, 1.0f);
            for (k = 0U; k < 4U; ++k)
                mw_put_bef(q + 16 + 4 * k, rgba != NULL ? rgba[t][v][k] : 1.0f);
            mw_put_bef(q + 32, dir[t][v][0]);
            mw_put_bef(q + 36, dir[t][v][1]);
            mw_put_bef(q + 40, dir[t][v][2]);
            mw_put_bef(q + 44, 1.0f);
        }
    }
    assert(mw_host_submit(c, packet, total) == MW_STATUS_OK);
}

static void cube_capture_begin(void)
{
    minigl_raster_reset_frame_counters();
    s_texture_word_count = 0U;
    s_page_word_count = 0U;
    s_descriptor_count = 0U;
    s_env_word_count = 0U;
    s_capture_texture_words = 1;
}

static void cube_capture_end(void)
{
    (void)minigl_raster_finish();
    s_capture_texture_words = 0;
}

/* A triangle of the draw is refused after face ops were recorded: the
 * whole draw goes to the CPU once, and no op of it stays queued. */
static void test_rasterix_cube_refused_draw_leaves_nothing_queued(void)
{
    static const float xy[3][3][2] = {
        { { -0.6f, -0.6f }, { -0.1f, -0.6f }, { -0.3f, 0.0f } },
        { { 0.1f, -0.6f }, { 0.6f, -0.6f }, { 0.3f, 0.0f } },
        { { -0.3f, 0.2f }, { 0.3f, 0.2f }, { 0.0f, 0.8f } }
    };
    float dir[3][3][3] = {
        { { 1, 0, 0 }, { 1, 0, 0 }, { 1, 0, 0 } },
        { { -1, 0, 0 }, { -1, 0, 0 }, { -1, 0, 0 } },
        { { 1, 0, 0 }, { 0, 0, 0 }, { 1, 0, 0 } }
    };
    mw_ctx *c = wrap_open(0U);

    dir[2][1][0] = nanf("");
    cube_upload(c, 1, 6U);
    wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
    cube_capture_begin();
    cube_draw_tris(c, 3U, dir, NULL, xy);
    cube_capture_end();
    if (minigl_raster_draws_hardware() != 0U || minigl_raster_draws_software() != 1U ||
        s_descriptor_count != 0U || s_texture_word_count != 0U) {
        fprintf(stderr, "FAIL refused cube draw: hw=%u sw=%u descriptors=%u texture words=%u\n",
                minigl_raster_draws_hardware(), minigl_raster_draws_software(),
                s_descriptor_count, s_texture_word_count);
        assert(0);
    }
    wrap_close(c);
}

/* The backend rolls back every op of an aborted cube draw, with its pins. */
static void test_rasterix_cube_abort_removes_every_op(void)
{
    MiniGLRixBackend backend;
    MiniGLRixPlatform platform;
    ZZ9KMiniGLPacketSetState state;
    MiniGLRixTextureLod lod;
    static uint32_t texels[8 * 8];
    MiniGLRixVertex v[3];
    unsigned face, i;

    setup_mock_platform(&s_mock, &platform);
    minigl_rix_backend_init(&backend, &platform);
    memset(texels, 0xff, sizeof(texels));
    memset(&lod, 0, sizeof(lod));
    for (face = 0U; face < 6U; ++face) {
        assert(minigl_rix_backend_upload_face(&backend, 1, (uint8_t)face, 0, texels, 8, 8, 0));
        minigl_rix_backend_sync_face(&backend, 1, (uint8_t)face, 0x2600U, 0x2600U, 0, 0, &lod);
    }
    memset(&state, 0, sizeof(state));
    state.depth_bits = 24U;
    state.blend_equation = 0x8006U;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = 0x1e01U;
    state.gl13_flags = ZZ9K_MGL_GL13_CUBE;
    state.depth_func = ZZ9K_MGL_WIRE_ALWAYS;
    state.blend_src = ZZ9K_MGL_WIRE_ONE;
    state.blend_dst = ZZ9K_MGL_WIRE_ZERO;
    state.color_mask = 15U;
    minigl_rix_backend_set_state(&backend, &state);
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    memset(v, 0, sizeof(v));
    for (i = 0U; i < 3U; ++i) {
        v[i].reciprocal_w = 1.0f;
        v[i].rgba = 0xffffffffU;
        v[i].q = 1.0f;
    }
    v[0].x = 10.0f; v[0].y = 10.0f;
    v[1].x = 40.0f; v[1].y = 10.0f; v[1].s = 1.0f;
    v[2].x = 10.0f; v[2].y = 40.0f; v[2].t = 1.0f;
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x400000U, 0x500000U));
    assert(minigl_rix_backend_add_triangle(&backend, &v[0], &v[1], &v[2]));
    assert(minigl_rix_backend_cube_face(&backend, 1U));
    assert(minigl_rix_backend_add_triangle(&backend, &v[0], &v[1], &v[2]));
    assert(minigl_rix_backend_cube_face(&backend, 2U));
    assert(minigl_rix_backend_add_triangle(&backend, &v[0], &v[1], &v[2]));
    minigl_rix_backend_abort_draw(&backend);
    for (i = 0U; i < MINIGL_RIX_MAX_TEXTURES; ++i)
        if (backend.textures[i].valid)
            assert(backend.textures[i].pin_count == 0U);
    s_texture_word_count = 0U;
    s_descriptor_count = 0U;
    s_capture_texture_words = 1;
    (void)minigl_rix_backend_submit(&backend);
    s_capture_texture_words = 0;
    if (s_descriptor_count != 0U) {
        fprintf(stderr, "FAIL aborted cube draw left %u triangles queued\n", s_descriptor_count);
        assert(0);
    }
}

/* The rule for the homogeneous S, T, Q of a cube triangle or point: one power
 * of two brings the largest magnitude to [2, 4), up or down, and S/Q, T/Q stay
 * (0.5, 0.5) for a direction (m, 0, 0).  The converter holds S3.28, so tiny
 * values would round to zero. */
static void cube_scale_check(const char *what, float mag)
{
    unsigned i;

    assert(minigl_raster_draws_hardware() == 1U && minigl_raster_draws_software() == 0U);
    assert(s_descriptor_count >= 1U);
    for (i = 0U; i < s_descriptor_count && i < 8U; ++i) {
        if (!cube_near(s_descriptor_ratio[i][0], 0.5f) ||
            !cube_near(s_descriptor_ratio[i][1], 0.5f) ||
            !(s_descriptor_plane_q[i] / 0.57735027f >= 1.999f &&
              s_descriptor_plane_q[i] / 0.57735027f < 4.001f)) {
            fprintf(stderr, "FAIL cube %s (%g,0,0): S/Q=%g T/Q=%g Q=%g\n", what, (double)mag,
                    (double)s_descriptor_ratio[i][0], (double)s_descriptor_ratio[i][1],
                    (double)s_descriptor_plane_q[i]);
            assert(0);
        }
    }
}

static void cube_point_draw(mw_ctx *c, float mag)
{
    uint8_t packet[24 + 8 + 76];
    uint8_t *q = packet + 32;
    unsigned i;

    wrap_state(c, MW_POINT_SIZE, sec_bits(3.0f));
    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, sizeof(packet));
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, 8U + 76U);
    mw_put_be32(packet + 24, 0U);
    mw_put_be32(packet + 28, 1U);
    mw_put_bef(q + 12, 1.0f);
    for (i = 0U; i < 4U; ++i)
        mw_put_bef(q + 16 + 4 * i, 1.0f);
    mw_put_bef(q + 32, mag);
    mw_put_bef(q + 44, 1.0f);
    assert(mw_host_submit(c, packet, sizeof(packet)) == MW_STATUS_OK);
}

static void test_rasterix_cube_scale_range(void)
{
    static const float mags[] = { 1e-9f, 16.0f, 1e9f };
    static const float xy[1][3][2] = { { { 0.0f, 0.6f }, { -0.6f, -0.6f }, { 0.6f, -0.6f } } };
    unsigned m, point;

    for (m = 0U; m < sizeof(mags) / sizeof(mags[0]); ++m) {
        for (point = 0U; point < 2U; ++point) {
            mw_ctx *c = wrap_open(0U);

            cube_upload(c, 1, 6U);
            wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
            cube_capture_begin();
            if (point) {
                cube_point_draw(c, mags[m]);
            } else {
                const float dirs[1][3][3] = {
                    { { mags[m], 0, 0 }, { mags[m], 0, 0 }, { mags[m], 0, 0 } } };

                cube_draw_tris(c, 1U, dirs, NULL, xy);
            }
            cube_capture_end();
            cube_scale_check(point ? "point" : "triangle", mags[m]);
            wrap_close(c);
        }
    }
    /* A magnitude whose scale factor is beyond the float exponent range goes
     * to the CPU as a whole draw, before anything is recorded. */
    for (point = 0U; point < 2U; ++point) {
        mw_ctx *c = wrap_open(0U);
        const float dirs[1][3][3] = { { { 1e-40f, 0, 0 }, { 1e-40f, 0, 0 }, { 1e-40f, 0, 0 } } };

        cube_upload(c, 1, 6U);
        wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
        cube_capture_begin();
        if (point)
            cube_point_draw(c, 1e-40f);
        else
            cube_draw_tris(c, 1U, dirs, NULL, xy);
        cube_capture_end();
        if (minigl_raster_draws_hardware() != 0U || minigl_raster_draws_software() != 1U ||
            s_descriptor_count != 0U) {
            fprintf(stderr, "FAIL cube %s 1e-40: hw=%u sw=%u descriptors=%u\n",
                    point ? "point" : "triangle", minigl_raster_draws_hardware(),
                    minigl_raster_draws_software(), s_descriptor_count);
            assert(0);
        }
        wrap_close(c);
    }
}

/* Tiny projective coordinates need lifting. Ordinary projective draws
 * keep Q; affine nearest draws scale all three planes for precision. */
static void test_rasterix_small_projective_2d_is_lifted(void)
{
    static const uint32_t texels[4] = { 0x204060ffU, 0x204060ffU, 0x204060ffU, 0x204060ffU };
    static const struct { float q; float expect_q; } cases[] = {
        { 1e-9f, 0.0f },   /* lifted into [2, 4) */
        { 0.0625f, 0.0f }, /* lifted */
        { 0.5f, 0.5f },    /* ordinary projective: unchanged */
        { 1.0f, 0.0f }     /* affine nearest: scaled into [2, 4) */
    };
    unsigned k, i;

    for (k = 0U; k < sizeof(cases) / sizeof(cases[0]); ++k) {
        MiniGLRixBackend backend;
        MiniGLRixPlatform platform;
        ZZ9KMiniGLPacketSetState state = { 0 };
        MiniGLRixVertex v[3];

        setup_mock_platform(&s_mock, &platform);
        minigl_rix_backend_init(&backend, &platform);
        assert(minigl_rix_backend_upload_texture(&backend, 1, 0, texels, 2, 2, 0));
        minigl_rix_backend_tex_params(&backend, 1, 0x2600U, 0x2600U, MW_GL_CLAMP_TO_EDGE,
                                      MW_GL_CLAMP_TO_EDGE);
        minigl_rix_backend_bind_texture(&backend, 0U, 1U);
        state.depth_bits = 24U;
        state.blend_equation = 0x8006U;
        state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
        state.depth_func = ZZ9K_MGL_WIRE_ALWAYS;
        state.blend_src = ZZ9K_MGL_WIRE_ONE;
        state.blend_dst = ZZ9K_MGL_WIRE_ZERO;
        state.color_mask = 15U;
        state.tex_env_mode[0] = MW_GL_REPLACE;
        minigl_rix_backend_set_state(&backend, &state);
        memset(v, 0, sizeof(v));
        for (i = 0U; i < 3U; ++i) {
            v[i].reciprocal_w = 1.0f;
            v[i].rgba = 0xffffffffU;
            v[i].s = v[i].t = 0.5f * cases[k].q;
            v[i].q = cases[k].q;
        }
        v[0].x = 10.0f; v[0].y = 10.0f;
        v[1].x = 40.0f; v[1].y = 10.0f;
        v[2].x = 10.0f; v[2].y = 40.0f;
        assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x400000U, 0x500000U));
        assert(minigl_rix_backend_add_triangle(&backend, &v[0], &v[1], &v[2]));
        assert(minigl_rix_backend_end_draw(&backend, 0x400000U, 0x500000U));
        s_descriptor_count = 0U;
        s_capture_texture_words = 1;
        (void)minigl_rix_backend_submit(&backend);
        s_capture_texture_words = 0;
        assert(s_descriptor_count >= 1U);
        {
            /* Only projective setup normalizes the three equal w's. */
            float q = s_descriptor_plane_q[0];
            if (cases[k].q != 1.0f)
                q /= 0.57735027f;
            int ok = cases[k].expect_q == 0.0f ? (q >= 1.999f && q < 4.001f)
                                               : cube_near(q, cases[k].expect_q);

            if (!ok || !cube_near(s_descriptor_ratio[0][0], 0.5f * cases[k].q / cases[k].q)) {
                fprintf(stderr, "FAIL 2D projective q=%g: Q=%g S/Q=%g\n", (double)cases[k].q,
                        (double)q, (double)s_descriptor_ratio[0][0]);
                assert(0);
            }
        }
    }
}

/* A level of a face that a queued draw samples is copied before it is
 * written, so the queued draw keeps the image it was recorded with. */
static void test_rasterix_cube_subimage_level_copies_queued_face(void)
{
    static const float pos_x[3][3] = { { 1, 0, 0 }, { 1, 0, 0 }, { 1, 0, 0 } };
    static uint8_t texels[4 * 4 * 4];
    mw_ctx *c = wrap_open(0U);

    memset(texels, 0x55, sizeof(texels));
    cube_upload_size(c, 1, 8U, 0x1908U);
    wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
    cube_capture_begin();
    cube_draw_dirs(c, pos_x);
    wire_cube_sub(c, 1, 0U, 1U, 0U, 0U, 4U, 4U, texels, sizeof(texels));
    cube_draw_dirs(c, pos_x);
    cube_capture_end();
    if (minigl_raster_draws_hardware() != 2U || s_page_word_count != 2U ||
        s_page_words[0] == s_page_words[1]) {
        fprintf(stderr, "FAIL cube subimage level: hw=%u pages=%u %08x %08x\n",
                minigl_raster_draws_hardware(), s_page_word_count,
                s_page_words[0], s_page_words[1]);
        assert(0);
    }
    wrap_close(c);
}

/* GL_FLAT: the provoking vertex's colour covers the whole triangle, also the
 * pieces a face cut and a screen clip make of it. */
static void test_rasterix_cube_flat_shading(void)
{
    static const float rgba[1][3][4] = {
        { { 0.2f, 0.0f, 0.0f, 1.0f }, { 0.5f, 0.0f, 0.0f, 1.0f }, { 0.8f, 0.0f, 0.0f, 1.0f } }
    };
    static const float inside[1][3][2] = { { { -0.6f, -0.6f }, { 0.6f, -0.6f }, { 0.0f, 0.6f } } };
    static const float clipped[1][3][2] = { { { -0.5f, -0.5f }, { 1.5f, -0.5f }, { -0.5f, 0.5f } } };
    static const float one_face[1][3][3] = { { { 1, 0.1f, 0 }, { 1, -0.1f, 0 }, { 1, 0, 0.1f } } };
    static const float crossing[1][3][3] = { { { 1, 0.2f, 0 }, { 0.2f, 1, 0 }, { 0, 0, 1 } } };
    const float (*dirs[3])[3][3] = { one_face, crossing, one_face };
    const float (*where[3])[3][2] = { inside, inside, clipped };
    static const char *const names[3] = { "one face", "face cut", "clipped" };
    uint32_t flat = 0x1d00U;
    unsigned i, d;

    for (i = 0U; i < 3U; ++i) {
        mw_ctx *c = wrap_open(0U);

        cube_upload(c, 1, 6U);
        wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
        sec_state(c, MW_SHADE_MODEL, &flat, 1U);
        cube_capture_begin();
        cube_draw_tris(c, 1U, dirs[i], rgba, where[i]);
        cube_capture_end();
        assert(minigl_raster_draws_hardware() == 1U && minigl_raster_draws_software() == 0U);
        assert(s_descriptor_count >= 1U);
        for (d = 0U; d < s_descriptor_count && d < 8U; ++d) {
            if (s_descriptor_color_gradient[d] != 0U ||
                (fabsf(s_descriptor_red[d] - 204.0f) > 0.01f &&
                 fabsf(s_descriptor_red[d] - 0.8f) > 0.001f)) {
                fprintf(stderr, "FAIL flat cube (%s) piece %u: red=%g gradient=%08x\n",
                        names[i], d, s_descriptor_red[d], (unsigned)s_descriptor_color_gradient[d]);
                assert(0);
            }
        }
        wrap_close(c);
    }
}

/* Six opaque 1x1 faces of cube 1, nearest, bound to unit 0. */
static void cube_opaque_backend(MiniGLRixBackend *backend, MiniGLRixPlatform *platform,
                                unsigned size, uint16_t min_filter)
{
    static const uint32_t opaque[4] = { 0x204060ffU, 0x204060ffU, 0x204060ffU, 0x204060ffU };
    MiniGLRixTextureLod lod;
    unsigned face, level;

    setup_mock_platform(&s_mock, platform);
    minigl_rix_backend_init(backend, platform);
    memset(&lod, 0, sizeof(lod));
    lod.min_lod = -1000.0f;
    lod.max_lod = 1000.0f;
    lod.complete = size > 1U;
    lod.last_level = size > 1U ? 1U : 0U;
    for (face = 0U; face < 6U; ++face) {
        for (level = 0U; (size >> level) != 0U; ++level)
            assert(minigl_rix_backend_upload_face(backend, 1, (uint8_t)face, (uint16_t)level,
                                                  opaque, (uint16_t)(size >> level),
                                                  (uint16_t)(size >> level), 0));
        minigl_rix_backend_sync_face(backend, 1, (uint8_t)face, min_filter, 0x2600U, 0, 0, &lod);
    }
    minigl_rix_backend_bind_texture(backend, 0U, 1U);
}

/* Every condition that decides whether the bound texture draws exactly holds
 * for all six faces, not only +X: a face that lost its alpha after an update
 * keeps the cube on the CPU. */
static void test_rasterix_cube_combine_checks_every_face(void)
{
    static const uint32_t opaque = 0x204060ffU, clear = 0x20406000U;
    MiniGLRixBackend backend;
    MiniGLRixPlatform platform;
    mw_stage_state stage = { 0 };
    ZZ9KMiniGLPacketSetState state = { 0 };
    unsigned face, i;

    cube_opaque_backend(&backend, &platform, 1U, 0x2600U);
    state.depth_bits = 24U;
    state.blend_equation = 0x8006U;
    /* The blend reads the alpha the combine's alpha function takes from the face. */
    state.blend_src = state.blend_src_alpha = ZZ9K_MGL_WIRE_SRC_ALPHA;
    state.blend_dst = state.blend_dst_alpha = ZZ9K_MGL_WIRE_ONE_MINUS_SRC_ALPHA;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_BLEND;
    state.gl13_flags = ZZ9K_MGL_GL13_CUBE | ZZ9K_MGL_GL13_COMBINE;
    stage.environment = state.tex_env_mode[0] = MW_GL_COMBINE;
    stage.combine_rgb = stage.combine_alpha = MW_GL_REPLACE;
    stage.rgb_scale = stage.alpha_scale = 1.0f;
    stage.src_rgb[0] = stage.src_alpha[0] = MW_GL_TEXTURE0;
    stage.operand_rgb[0] = MW_GL_SRC_COLOR;
    stage.operand_alpha[0] = MW_GL_SRC_ALPHA;
    for (i = 1U; i < 3U; ++i)
        stage.operand_rgb[i] = MW_GL_SRC_COLOR;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    for (face = 0U; face < 6U; ++face) {
        assert(minigl_rix_backend_subimage_face(&backend, 1, (uint8_t)face, 0, 0, 0, 1, 1,
                                                &clear, 1, 1));
        if (minigl_rix_backend_eval_fallback(&backend) != ZZ9K_MGL_FALLBACK_GL13_TEXTURE) {
            fprintf(stderr, "FAIL cube COMBINE: face %u lost its alpha, fallback %u\n", face,
                    (unsigned)minigl_rix_backend_eval_fallback(&backend));
            assert(0);
        }
        assert(!minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x400000U, 0x500000U));
        assert(minigl_rix_backend_upload_face(&backend, 1, (uint8_t)face, 0, &opaque, 1, 1, 0));
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    }
}

/* The checks of the classic environments hold for every face too.  With a
 * LOD bias the register can select a deeper level, and an RGB565 chain
 * drops the alpha such a level got from an update (texture_lod_plan). */
static void test_rasterix_cube_classic_checks_every_face(void)
{
    static const uint32_t opaque = 0x204060ffU, clear = 0x20406000U;
    MiniGLRixBackend backend;
    MiniGLRixPlatform platform;
    ZZ9KMiniGLPacketSetState state = { 0 };
    unsigned face;

    cube_opaque_backend(&backend, &platform, 2U, 0x2700U);
    backend.driver.texture_cap |= RIX_DRV_TEXTURE_CAP_LOD;
    state.depth_bits = 24U;
    state.blend_equation = 0x8006U;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_ALPHA_TEST;
    state.alpha_func = ZZ9K_MGL_WIRE_GREATER;
    state.depth_func = ZZ9K_MGL_WIRE_ALWAYS;
    state.blend_src = ZZ9K_MGL_WIRE_ONE;
    state.blend_dst = ZZ9K_MGL_WIRE_ZERO;
    state.color_mask = 15U;
    state.gl13_flags = ZZ9K_MGL_GL13_CUBE;
    state.tex_env_mode[0] = MW_GL_MODULATE;
    state.lod_bias[0] = 1.0f;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    for (face = 0U; face < 6U; ++face) {
        assert(minigl_rix_backend_subimage_face(&backend, 1, (uint8_t)face, 1, 0, 0, 1, 1,
                                                &clear, 1, 1));
        if (minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE ||
            minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x400000U, 0x500000U)) {
            fprintf(stderr, "FAIL cube MODULATE: face %u level 1 lost its alpha\n", face);
            assert(0);
        }
        assert(minigl_rix_backend_upload_face(&backend, 1, (uint8_t)face, 1, &opaque, 1, 1, 0));
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    }
}

/* Redefining a level above 0 of a texture that a recorded draw samples must
 * not write the pages that draw reads: the draw keeps its image, the next one
 * reads the new one.  A 2D texture and a cube face alike. */
static void upload_level_case(int cube)
{
    static const uint32_t opaque[4] = { 0x204060ffU, 0x204060ffU, 0x204060ffU, 0x204060ffU };
    static const uint32_t changed = 0xe0a020ffU;
    MiniGLRixBackend backend;
    MiniGLRixPlatform platform;
    ZZ9KMiniGLPacketSetState state = { 0 };
    MiniGLRixVertex v[3];
    unsigned draw, i;

    if (cube) {
        cube_opaque_backend(&backend, &platform, 2U, 0x2600U);
    } else {
        setup_mock_platform(&s_mock, &platform);
        minigl_rix_backend_init(&backend, &platform);
        assert(minigl_rix_backend_upload_texture(&backend, 1, 0, opaque, 2, 2, 0));
        assert(minigl_rix_backend_upload_texture(&backend, 1, 1, opaque, 1, 1, 0));
        minigl_rix_backend_tex_params(&backend, 1, 0x2600U, 0x2600U, MW_GL_CLAMP_TO_EDGE,
                                      MW_GL_CLAMP_TO_EDGE);
        minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    }
    state.depth_bits = 24U;
    state.blend_equation = 0x8006U;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.depth_func = ZZ9K_MGL_WIRE_ALWAYS;
    state.blend_src = ZZ9K_MGL_WIRE_ONE;
    state.blend_dst = ZZ9K_MGL_WIRE_ZERO;
    state.color_mask = 15U;
    state.gl13_flags = cube ? ZZ9K_MGL_GL13_CUBE : 0U;
    state.tex_env_mode[0] = MW_GL_REPLACE;
    minigl_rix_backend_set_state(&backend, &state);
    memset(v, 0, sizeof(v));
    for (i = 0U; i < 3U; ++i) {
        v[i].reciprocal_w = 1.0f;
        v[i].rgba = 0xffffffffU;
        v[i].q = 1.0f;
    }
    v[0].x = 10.0f; v[0].y = 10.0f;
    v[1].x = 40.0f; v[1].y = 10.0f; v[1].s = 1.0f;
    v[2].x = 10.0f; v[2].y = 40.0f; v[2].t = 1.0f;
    for (draw = 0U; draw < 2U; ++draw) {
        assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x400000U, 0x500000U));
        assert(minigl_rix_backend_add_triangle(&backend, &v[0], &v[1], &v[2]));
        assert(minigl_rix_backend_end_draw(&backend, 0x400000U, 0x500000U));
        if (draw == 0U) {
            if (cube)
                assert(minigl_rix_backend_upload_face(&backend, 1, 0U, 1, &changed, 1, 1, 0));
            else
                assert(minigl_rix_backend_upload_texture(&backend, 1, 1, &changed, 1, 1, 0));
        }
    }
    s_page_word_count = 0U;
    s_capture_texture_words = 1;
    (void)minigl_rix_backend_submit(&backend);
    s_capture_texture_words = 0;
    if (s_page_word_count != 2U || s_page_words[0] == s_page_words[1]) {
        fprintf(stderr, "FAIL %s level 1 upload under a queued draw: pages=%u %08x %08x\n",
                cube ? "cube face" : "2D", s_page_word_count, s_page_words[0], s_page_words[1]);
        assert(0);
    }
}

static void test_rasterix_upload_level_copies_pinned_texture(void)
{
    upload_level_case(0);
    upload_level_case(1);
}

/* GL_REPLACE with an RGB cube keeps the fragment alpha (CPU ext_classic):
 * the environment's alpha comes from the primary colour, not the face. */
static void test_rasterix_cube_replace_rgb_keeps_fragment_alpha(void)
{
    static const float pos_x[3][3] = { { 1, 0, 0 }, { 1, 0, 0 }, { 1, 0, 0 } };
    unsigned rgb;

    for (rgb = 0U; rgb < 2U; ++rgb) {
        mw_ctx *c = wrap_open(0U);
        unsigned source;

        cube_upload_size(c, 1, 8U, rgb ? 0x1907U : 0x1908U);
        wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
        cube_capture_begin();
        cube_draw_dirs(c, pos_x);
        cube_capture_end();
        assert(minigl_raster_draws_hardware() == 1U && s_env_word_count >= 1U);
        source = (s_env_words[0] >> 12) & 3U;
        if (source != (rgb ? (unsigned)RIX_TEXSRC_PRIMARY_COLOR : (unsigned)RIX_TEXSRC_TEXTURE)) {
            fprintf(stderr, "FAIL cube REPLACE %s: alpha source %u\n", rgb ? "RGB" : "RGBA",
                    source);
            assert(0);
        }
        wrap_close(c);
    }
}

/* The empty +X op that begin_draw records is retargeted to -X and the draw is
 * aborted: the +X pin it took must go with it. */
static void test_rasterix_cube_retarget_abort_releases_pin(void)
{
    MiniGLRixBackend backend;
    MiniGLRixPlatform platform;
    ZZ9KMiniGLPacketSetState state = { 0 };
    unsigned i, pinned = 0U;

    cube_opaque_backend(&backend, &platform, 1U, 0x2600U);
    state.depth_bits = 24U;
    state.blend_equation = 0x8006U;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.depth_func = ZZ9K_MGL_WIRE_ALWAYS;
    state.blend_src = ZZ9K_MGL_WIRE_ONE;
    state.blend_dst = ZZ9K_MGL_WIRE_ZERO;
    state.color_mask = 15U;
    state.gl13_flags = ZZ9K_MGL_GL13_CUBE;
    state.tex_env_mode[0] = MW_GL_REPLACE;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x400000U, 0x500000U));
    assert(minigl_rix_backend_cube_face(&backend, 1U));
    minigl_rix_backend_abort_draw(&backend);
    (void)minigl_rix_backend_submit(&backend);
    for (i = 0U; i < MINIGL_RIX_MAX_TEXTURES; ++i)
        if (backend.textures[i].valid && backend.textures[i].pin_count != 0U)
            ++pinned;
    if (pinned != 0U) {
        fprintf(stderr, "FAIL aborted retargeted cube draw leaves %u textures pinned\n", pinned);
        assert(0);
    }
}

/* An update that wrote alpha into a texture stored in RGB565 (it was opaque
 * when uploaded) must keep the draws on the CPU, for a 2D texture and a face
 * alike: the sample would read alpha 1 where the CPU reads the stored alpha. */
static void stored_alpha_case(int cube)
{
    static const uint32_t opaque = 0x204060ffU, clear = 0x20406000U;
    static const struct { uint16_t env; uint32_t flags; } combos[] = {
        { MW_GL_REPLACE, ZZ9K_MGL_STATE_ALPHA_TEST },
        { MW_GL_REPLACE, ZZ9K_MGL_STATE_BLEND },
        { MW_GL_MODULATE, ZZ9K_MGL_STATE_ALPHA_TEST },
        { 0x2101U, 0U },
        { MW_GL_REPLACE, 0U },
        { MW_GL_MODULATE, 0U }
    };
    unsigned rgb, i;

    for (rgb = 0U; rgb < 2U; ++rgb) {
        MiniGLRixBackend backend;
        MiniGLRixPlatform platform;
        ZZ9KMiniGLPacketSetState state = { 0 };
        uint16_t format = rgb ? (uint16_t)(ZZ9K_MGL_TEX_INTERNAL_RGB |
                                           (ZZ9K_MGL_TEXCLASS_RGB << MINIGL_RIX_TEXTURE_CLASS_SHIFT))
                              : 0U;

        if (cube) {
            MiniGLRixTextureLod lod;
            unsigned face;

            setup_mock_platform(&s_mock, &platform);
            minigl_rix_backend_init(&backend, &platform);
            memset(&lod, 0, sizeof(lod));
            for (face = 0U; face < 6U; ++face) {
                assert(minigl_rix_backend_upload_face(&backend, 1, (uint8_t)face, 0, &opaque, 1,
                                                      1, format));
                minigl_rix_backend_sync_face(&backend, 1, (uint8_t)face, 0x2600U, 0x2600U,
                                             rgb ? ZZ9K_MGL_TEXCLASS_RGB : 0U, 0, &lod);
            }
        } else {
            setup_mock_platform(&s_mock, &platform);
            minigl_rix_backend_init(&backend, &platform);
            assert(minigl_rix_backend_upload_texture(&backend, 1, 0, &opaque, 1, 1, format));
            minigl_rix_backend_tex_params(&backend, 1, 0x2600U, 0x2600U, MW_GL_CLAMP_TO_EDGE,
                                          MW_GL_CLAMP_TO_EDGE);
            if (rgb)
                minigl_rix_backend_tex_gl13(&backend, 1, 0, ZZ9K_MGL_TEXCLASS_RGB);
        }
        minigl_rix_backend_bind_texture(&backend, 0U, 1U);
        state.depth_bits = 24U;
        state.blend_equation = 0x8006U;
        state.depth_func = ZZ9K_MGL_WIRE_ALWAYS;
        state.blend_src = ZZ9K_MGL_WIRE_SRC_ALPHA;
        state.blend_dst = ZZ9K_MGL_WIRE_ONE_MINUS_SRC_ALPHA;
        state.alpha_func = ZZ9K_MGL_WIRE_GREATER;
        state.color_mask = 15U;
        state.gl13_flags = cube ? ZZ9K_MGL_GL13_CUBE : 0U;
        if (cube)
            assert(minigl_rix_backend_subimage_face(&backend, 1, 0U, 0, 0, 0, 1, 1, &clear, 1, 1));
        else
            assert(minigl_rix_backend_subimage_texture(&backend, 1, 0, 0, 0, 1, 1, &clear, 1, 1));
        for (i = 0U; i < sizeof(combos) / sizeof(combos[0]); ++i) {
            uint32_t reason;

            state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | combos[i].flags;
            state.tex_env_mode[0] = combos[i].env;
            minigl_rix_backend_set_state(&backend, &state);
            reason = minigl_rix_backend_eval_fallback(&backend);
            /* An RGB texture never has alpha to lose; whether a draw observes
             * the alpha is not judged, as for the deeper levels. */
            if ((reason == ZZ9K_MGL_FALLBACK_NONE) != (rgb != 0U)) {
                fprintf(stderr, "FAIL %s %s env %04x flags %x: fallback %u\n",
                        cube ? "face" : "2D", rgb ? "RGB" : "RGBA", (unsigned)combos[i].env,
                        (unsigned)combos[i].flags, (unsigned)reason);
                assert(0);
            }
        }
    }
}

static void test_rasterix_stored_alpha_follows_updates(void)
{
    stored_alpha_case(0);
    stored_alpha_case(1);
}

/* Six faces of a 2x2 level 0 and a 1x1 level 1, each level with its own
 * internal format. */
static void cube_upload_chain(mw_ctx *c, uint32_t name, uint32_t internal0, uint32_t internal1)
{
    static const uint8_t texels[16] = { 0x20, 0x40, 0x60, 0x80, 0x20, 0x40, 0x60, 0x80,
                                        0x20, 0x40, 0x60, 0x80, 0x20, 0x40, 0x60, 0x80 };
    unsigned face, level;

    for (face = 0U; face < 6U; ++face) {
        for (level = 0U; level < 2U; ++level) {
            unsigned dim = 2U >> level;
            uint32_t data = dim * dim * 4U;
            uint32_t bytes = wire_begin(MW_TEXTURE_CUBE_IMAGE_RAW, 60U + data);

            mw_put_be32(s_wire + 24, name);
            mw_put_be32(s_wire + 28, face);
            mw_put_be32(s_wire + 32, level);
            mw_put_be32(s_wire + 36, level ? internal1 : internal0);
            mw_put_be32(s_wire + 40, dim);
            mw_put_be32(s_wire + 44, dim);
            mw_put_be32(s_wire + 48, 0x1908U);
            mw_put_be32(s_wire + 52, 0x1401U);
            mw_put_be32(s_wire + 56, 1U);
            mw_put_be32(s_wire + 80, data);
            memcpy(s_wire + 84, texels, data);
            assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
        }
    }
    wrap_params(c, name, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
}

/* A selected base level of another class than level 0 keeps the draw on the
 * CPU for a cube as for a 2D texture: the RasterIX face keeps level 0's
 * storage and class.  RGB level 0, RGBA level 1, base level 1, alpha test. */
static void test_rasterix_cube_base_level_class_follows_2d(void)
{
    static const float pos_x[3][3] = { { 1, 0, 0 }, { 1, 0, 0 }, { 1, 0, 0 } };
    unsigned base;

    for (base = 0U; base < 2U; ++base) {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);

        cube_upload_chain(c, 1, 0x1907U, 0x1908U);
        if (base)
            wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
        wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
        wrap_alpha_test(c);
        cube_capture_begin();
        cube_draw_dirs(c, pos_x);
        cube_capture_end();
        if (minigl_raster_draws_hardware() != (base ? 0U : 1U) ||
            minigl_raster_draws_software() != (base ? 1U : 0U)) {
            fprintf(stderr, "FAIL cube base level %u: hw=%u sw=%u\n", base,
                    minigl_raster_draws_hardware(), minigl_raster_draws_software());
            assert(0);
        }
        wrap_close(c);
    }
}

static void test_rasterix_cube_review_findings(void)
{
    test_rasterix_cube_refused_draw_leaves_nothing_queued();
    test_rasterix_cube_abort_removes_every_op();
    test_rasterix_cube_subimage_level_copies_queued_face();
    test_rasterix_cube_flat_shading();
    test_rasterix_cube_retarget_abort_releases_pin();
    test_rasterix_stored_alpha_follows_updates();
    test_rasterix_upload_level_copies_pinned_texture();
    test_rasterix_cube_replace_rgb_keeps_fragment_alpha();
    test_rasterix_cube_combine_checks_every_face();
    test_rasterix_cube_classic_checks_every_face();
    printf("PASS: test_rasterix_cube_review_findings\n");
    test_rasterix_cube_base_level_class_follows_2d();
    test_rasterix_cube_scale_range();
    test_rasterix_small_projective_2d_is_lifted();
}

static void la_backend(MiniGLRixBackend *backend, MiniGLRixPlatform *platform, uint32_t cap)
{
    setup_mock_platform(&s_mock, platform);
    s_mock.csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = cap;
    minigl_rix_backend_init(backend, platform);
    assert(minigl_rix_backend_available(backend));
}

static void la_combine(MiniGLRixBackend *backend, int linear)
{
    mw_stage_state stage = { 0 };
    ZZ9KMiniGLPacketSetState state = { 0 };
    uint16_t filter = linear ? 0x2601U : 0x2600U;

    state.depth_bits = 24;
    state.blend_equation = 0x8006U;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.gl13_flags = ZZ9K_MGL_GL13_COMBINE;
    stage.environment = state.tex_env_mode[0] = MW_GL_COMBINE;
    stage.combine_rgb = MW_GL_REPLACE;
    stage.combine_alpha = MW_GL_REPLACE;
    stage.rgb_scale = stage.alpha_scale = 1.0f;
    stage.src_rgb[0] = MW_GL_TEXTURE0;
    stage.operand_rgb[0] = MW_GL_SRC_COLOR;
    stage.src_alpha[0] = MW_GL_TEXTURE0;
    stage.operand_alpha[0] = MW_GL_SRC_ALPHA;
    minigl_rix_backend_map_combine(&state, &stage);
    minigl_rix_backend_set_state(backend, &state);
    minigl_rix_backend_tex_params(backend, 1, filter, filter, MW_GL_REPEAT, MW_GL_REPEAT);
    minigl_rix_backend_bind_texture(backend, 0, 1);
}

static void test_texel_la88(void)
{
    MiniGLRixBackend backend;
    MiniGLRixPlatform platform;
    uint32_t rgba[4];
    uint32_t sub[2];
    uint8_t packed[8];
    uint16_t luma = (uint16_t)(ZZ9K_MGL_TEXCLASS_LUMINANCE << MINIGL_RIX_TEXTURE_CLASS_SHIFT);
    uint16_t la = (uint16_t)(ZZ9K_MGL_TEXCLASS_LUM_ALPHA << MINIGL_RIX_TEXTURE_CLASS_SHIFT);
    uint16_t intensity = (uint16_t)(ZZ9K_MGL_TEXCLASS_INTENSITY << MINIGL_RIX_TEXTURE_CLASS_SHIFT);
    uint16_t alpha = (uint16_t)(ZZ9K_MGL_TEXCLASS_ALPHA << MINIGL_RIX_TEXTURE_CLASS_SHIFT);
    uint16_t rgb = (uint16_t)(ZZ9K_MGL_TEX_INTERNAL_RGB |
                              (ZZ9K_MGL_TEXCLASS_RGB << MINIGL_RIX_TEXTURE_CLASS_SHIFT));
    MiniGLRixTextureLod lod = { 0 };
    ZZ9KMiniGLPacketSetState plain = { 0 };

    rgba[0] = 0x01020304U;
    rgba[1] = 0xaabbccddU;
    rgba[2] = 0x000000ffU;
    assert(rix_texture_convert_rgba8_le(packed, sizeof(packed), rgba, 3U, RIX_TEXTURE_LA88));
    assert(packed[0] == 0x04U && packed[1] == 0x01U);
    assert(packed[2] == 0xddU && packed[3] == 0xaaU);
    assert(packed[4] == 0xffU && packed[5] == 0x00U);
    assert(!rix_texture_convert_rgba8_le(packed, 1U, rgba, 1U, RIX_TEXTURE_LA88));
    assert(!rix_texture_convert_rgba8_le(packed, sizeof(packed), rgba, 1U,
                                          (enum RixTextureFormat)4));

    /* Without the capability the old storage and the old rejection stand. */
    la_backend(&backend, &platform, 0U);
    rgba[0] = 0x010101ffU;
    rgba[1] = 0x030303ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 2, 1, luma));
    assert(s_mock.tex_pool[0] == 0x00U && s_mock.tex_pool[1] == 0x00U);
    assert(s_mock.tex_pool[2] == 0x00U && s_mock.tex_pool[3] == 0x00U);
    la_combine(&backend, 1);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    rgba[0] = 0x11223381U;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 1, 1, la));
    la_combine(&backend, 0);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    rgba[0] = 0x81818111U;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 1, 1, intensity));
    la_combine(&backend, 0);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);

    la_backend(&backend, &platform, RIX_DRV_TEXTURE_CAP_TEXEL_LA);
    rgba[0] = 0x010203ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 1, 1, rgb));
    assert(s_mock.tex_pool[0] == 0x00U && s_mock.tex_pool[1] == 0x00U);
    rgba[0] = 0x11223380U;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 1, 1, alpha));
    assert(s_mock.tex_pool[0] == 0x38U && s_mock.tex_pool[1] == 0x12U);
    la_combine(&backend, 0);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);

    rgba[0] = 0x010101ffU;
    rgba[1] = 0x030303ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 2, 1, luma));
    assert(s_mock.tex_pool[0] == 0xffU && s_mock.tex_pool[1] == 0x01U);
    assert(s_mock.tex_pool[2] == 0xffU && s_mock.tex_pool[3] == 0x03U);
    sub[0] = 0x05050500U;
    sub[1] = 0x070707ffU;
    assert(minigl_rix_backend_subimage_texture(&backend, 1, 0, 0, 0, 1, 1, sub, 2, 1));
    assert(s_mock.tex_pool[0] == 0xffU && s_mock.tex_pool[1] == 0x05U);
    assert(s_mock.tex_pool[2] == 0xffU && s_mock.tex_pool[3] == 0x03U);
    la_combine(&backend, 1);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    rgba[0] = 0x11223381U;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 1, 1, la));
    assert(s_mock.tex_pool[0] == 0x81U && s_mock.tex_pool[1] == 0x11U);
    la_combine(&backend, 1);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    rgba[0] = 0x81818111U;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 1, 1, intensity));
    assert(s_mock.tex_pool[0] == 0x81U && s_mock.tex_pool[1] == 0x81U);
    sub[0] = 0x22223311U;
    assert(minigl_rix_backend_subimage_texture(&backend, 1, 0, 0, 0, 1, 1, sub, 1, 1));
    assert(s_mock.tex_pool[0] == 0x22U && s_mock.tex_pool[1] == 0x22U);
    la_combine(&backend, 1);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* Border texel 0 is transparent black. Combine luminance wants alpha 1. */
    la_backend(&backend, &platform,
               RIX_DRV_TEXTURE_CAP_TEXEL_LA | RIX_DRV_TEXTURE_CAP_WRAP);
    rgba[0] = 0x444444ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 1, 1, luma));
    la_combine(&backend, 0);
    minigl_rix_backend_tex_params(&backend, 1, 0x2600U, 0x2600U,
                                  MW_GL_CLAMP_TO_BORDER, MW_GL_CLAMP_TO_BORDER);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    rgba[0] = 0x444444aaU;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 1, 1, la));
    la_combine(&backend, 0);
    minigl_rix_backend_tex_params(&backend, 1, 0x2600U, 0x2600U,
                                  MW_GL_CLAMP_TO_BORDER, MW_GL_CLAMP_TO_BORDER);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    rgba[0] = 0x44444444U;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 1, 1, intensity));
    la_combine(&backend, 0);
    minigl_rix_backend_tex_params(&backend, 1, 0x2600U, 0x2600U,
                                  MW_GL_CLAMP_TO_BORDER, MW_GL_CLAMP_TO_BORDER);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    /* A deeper level's alpha is kept, so a LOD clamp that selects it is exact. */
    la_backend(&backend, &platform,
               RIX_DRV_TEXTURE_CAP_TEXEL_LA | RIX_DRV_TEXTURE_CAP_LOD);
    rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0x44444480U;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 0, rgba, 2, 2, la));
    rgba[0] = 0x22222240U;
    assert(minigl_rix_backend_upload_texture(&backend, 1, 1, rgba, 1, 1, la));
    minigl_rix_backend_tex_params(&backend, 1, 0x2700U, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    lod.min_lod = 1.0f;
    lod.max_lod = 1.0f;
    lod.base_level = 0U;
    lod.last_level = 1U;
    lod.complete = 1U;
    lod.controlled = 1U;
    minigl_rix_backend_tex_lod(&backend, 1, &lod);
    minigl_rix_backend_bind_texture(&backend, 0, 1);
    plain.depth_bits = 24;
    plain.blend_equation = 0x8006U;
    plain.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    minigl_rix_backend_set_state(&backend, &plain);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    puts("PASS: test_texel_la88");
}

/* ---- GL 1.3 conformance replay: which texture layouts reach the CPU ----
 *
 * The GL 1.3 conformance run (mgl-conformance --gl13-only) draws a mip texture
 * whose only defined level is 1, a texture whose base level is raised to a
 * generated level, and a cube map generated from level 1.  Each case here
 * sends the same texture commands and reads the reason the frame recorded. */

#define GL13_FULL_CAP (RIX_DRV_TEXTURE_CAP_WRAP | RIX_DRV_TEXTURE_CAP_LOD | \
                       RIX_DRV_TEXTURE_CAP_COMBINE | RIX_DRV_TEXTURE_CAP_TRILINEAR | \
                       RIX_DRV_TEXTURE_CAP_TEXEL_LA)
#define GL13_GENERATE_MIPMAP 0x8191U
#define GL13_NEAREST_MIPMAP_NEAREST 0x2700U

static void gl13_cube_face_image(mw_ctx *c, uint32_t name, uint32_t face, uint32_t level,
                                 uint32_t dim)
{
    uint8_t texels[2 * 2 * 4];
    uint32_t data = dim * dim * 4U;
    uint32_t bytes = wire_begin(MW_TEXTURE_CUBE_IMAGE_RAW, 60U + data);
    uint32_t i;

    for (i = 0U; i < dim * dim; ++i) {
        texels[i * 4U] = (uint8_t)(40U * face);
        texels[i * 4U + 1U] = (uint8_t)(255U - 40U * face);
        texels[i * 4U + 2U] = (uint8_t)(20U + face);
        texels[i * 4U + 3U] = 255U;
    }
    mw_put_be32(s_wire + 24, name);
    mw_put_be32(s_wire + 28, face);
    mw_put_be32(s_wire + 32, level);
    mw_put_be32(s_wire + 36, 0x1908U);
    mw_put_be32(s_wire + 40, dim);
    mw_put_be32(s_wire + 44, dim);
    mw_put_be32(s_wire + 48, 0x1908U);
    mw_put_be32(s_wire + 52, 0x1401U);
    mw_put_be32(s_wire + 56, 1U);
    mw_put_be32(s_wire + 80, data);
    memcpy(s_wire + 84, texels, data);
    assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
}

/* `what` names the replayed case, `hardware` is whether RasterIX must draw
 * it, `reason` the first fallback reason the frame must report. */
static void gl13_replay_expect(const struct wrap_result *r, const char *what, unsigned hardware,
                               uint32_t reason)
{
    printf("  replay %-34s hw=%u sw=%u reason=%u (%s)\n", what, r->hardware, r->software,
           (unsigned)r->reason, minigl_rix_backend_fallback_name(r->reason));
    if (r->hardware != hardware || r->software != 1U - hardware || r->reason != reason) {
        fprintf(stderr, "FAIL replay %s: hw=%u sw=%u reason=%u (expected hw=%u reason=%u)\n", what,
                r->hardware, r->software, (unsigned)r->reason, hardware, (unsigned)reason);
        assert(0);
    }
}

static void test_rasterix_gl13_conformance_replay(void)
{
    static const uint8_t bgra[4] = { 200, 100, 50, 255 };
    static const uint8_t two[8] = { 0, 0, 0, 255, 255, 255, 255, 255 };
    static const float forward[3][3] = { { 0, 0, 1 }, { 0, 0, 1 }, { 0, 0, 1 } };
    mw_ctx *c;
    struct wrap_result r;
    unsigned face;

    /* A texture with level 0, as every other case of the run defines. */
    c = wrap_open(GL13_FULL_CAP);
    wire_image(c, 1, 0, 0x1908, 1, 1, 0x1908, bgra, 4U);
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    gl13_replay_expect(&r, "level-0-baseline", 1U, ZZ9K_MGL_FALLBACK_NONE);
    wrap_close(c);

    /* nonzero-base-level: a mip texture whose only defined and sampled level
     * is 1. */
    c = wrap_open(GL13_FULL_CAP);
    wire_param(c, 1, 0x2800, 0x2600U);
    wire_param(c, 1, GL13_GENERATE_MIPMAP, 0U);
    wire_image(c, 1, 1, 0x1908, 1, 1, 0x1908, bgra, 4U);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
    wire_param(c, 1, MW_GL_TEXTURE_MAX_LEVEL, 1U);
    wire_param(c, 1, 0x2801, GL13_NEAREST_MIPMAP_NEAREST);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    gl13_replay_expect(&r, "nonzero-base-level", 0U, ZZ9K_MGL_FALLBACK_TEXTURE_NO_LEVEL0);
    wrap_close(c);

    /* generated-level-becomes-base: level 0 is defined, so is the generated
     * level 1 the base level then moves to. */
    c = wrap_open(GL13_FULL_CAP);
    wire_param(c, 1, 0x2801, 0x2600U);
    wire_param(c, 1, 0x2800, 0x2600U);
    wire_param(c, 1, GL13_GENERATE_MIPMAP, 1U);
    wire_image(c, 1, 0, 0x1908, 2, 1, 0x1908, two, 8U);
    wire_param(c, 1, GL13_GENERATE_MIPMAP, 0U);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
    wire_param(c, 1, MW_GL_TEXTURE_MAX_LEVEL, 1U);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    gl13_replay_expect(&r, "generated-level-becomes-base", 1U, ZZ9K_MGL_FALLBACK_NONE);
    wrap_close(c);

    /* cube-normal-map-positive-z: six 1x1 faces at level 0. */
    c = wrap_open(GL13_FULL_CAP);
    wire_param(c, 1, 0x2800, 0x2600U);
    wire_param(c, 1, 0x2801, 0x2600U);
    for (face = 0U; face < 6U; ++face)
        gl13_cube_face_image(c, 1, face, 0U, 1U);
    wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
    r = cube_run_dirs(c, forward);
    gl13_replay_expect(&r, "cube-normal-map-positive-z", 1U, ZZ9K_MGL_FALLBACK_NONE);
    wrap_close(c);

    /* cube-generated-from-level-one: six 2x2 faces at level 1, base 1, max 2,
     * level 2 generated. */
    c = wrap_open(GL13_FULL_CAP);
    wire_param(c, 1, 0x2800, 0x2600U);
    wire_param(c, 1, 0x2801, GL13_NEAREST_MIPMAP_NEAREST);
    wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
    wire_param(c, 1, MW_GL_TEXTURE_MAX_LEVEL, 2U);
    wire_param(c, 1, GL13_GENERATE_MIPMAP, 1U);
    for (face = 0U; face < 6U; ++face)
        gl13_cube_face_image(c, 1, face, 1U, 2U);
    wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
    r = cube_run_dirs(c, forward);
    gl13_replay_expect(&r, "cube-generated-from-level-one", 0U,
                       ZZ9K_MGL_FALLBACK_TEXTURE_NO_LEVEL0);
    wrap_close(c);

    /* Mirrored repeat, and the combine path, on a level 0 texture. */
    c = wrap_open(GL13_FULL_CAP);
    wire_image(c, 1, 0, 0x1908, 2, 1, 0x1908, two, 8U);
    wrap_params(c, 1, 0x2600U, MW_GL_MIRRORED_REPEAT, MW_GL_REPEAT);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    gl13_replay_expect(&r, "mirrored-repeat", 1U, ZZ9K_MGL_FALLBACK_NONE);
    wrap_combine_texture(c);
    r = wrap_run(c);
    gl13_replay_expect(&r, "combine-replace", 1U, ZZ9K_MGL_FALLBACK_NONE);
    wrap_close(c);

    /* A texture name that was bound and never defined has no image either. */
    c = wrap_open(GL13_FULL_CAP);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    gl13_replay_expect(&r, "bound-never-defined", 0U, ZZ9K_MGL_FALLBACK_TEXTURE_NO_LEVEL0);
    wrap_close(c);

    /* A level 0 image the pool has no room for is a real residency failure:
     * the CPU store holds it, the card does not.  One page cannot hold a
     * 32x32 texture and its chain. */
    c = wrap_open(GL13_FULL_CAP);
    s_wrap_platform.texture_bytes = MINIGL_RIX_TEXTURE_PAGE_BYTES;
    minigl_raster_set_rix_platform(&s_wrap_platform);
    {
        static uint8_t big[32 * 32 * 4];

        memset(big, 0x80, sizeof(big));
        wire_image(c, 1, 0, 0x1908, 32, 32, 0x1908, big, sizeof(big));
    }
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    gl13_replay_expect(&r, "level-0-pool-exhausted", 0U, ZZ9K_MGL_FALLBACK_RESIDENCY_EXHAUSTED);
    wrap_close(c);
    printf("PASS: test_rasterix_gl13_conformance_replay\n");
}

static void feature_expect(const struct wrap_result *r, unsigned hardware, uint32_t reason,
                           const char *what)
{
    if (r->hardware != hardware || r->software != (hardware ? 0U : 1U) || r->reason != reason) {
        fprintf(stderr, "FAIL %s: hw=%u sw=%u reason=%u\n", what, r->hardware, r->software,
                (unsigned)r->reason);
        assert(0);
    }
}

static void feature_words(mw_ctx *c, uint32_t key, uint32_t count, const uint32_t *words)
{
    uint8_t payload[8 + 33 * 4];
    uint32_t i;

    mw_put_be32(payload, key);
    mw_put_be32(payload + 4, count);
    for (i = 0U; i < count; ++i)
        mw_put_be32(payload + 8 + 4 * i, words[i]);
    assert(submit_single_command(c, MW_STATE, payload, 8U + 4U * count) == MW_STATUS_OK);
}

/* Wire state only the CPU renders sends a draw there with its own reason, in
 * the object and in the packed form; user clip planes cut the geometry before
 * RasterIX and stay on it.  A raster image is always a CPU draw. */
static void test_feature_state_routes_to_cpu(void)
{
    mw_ctx *c = wrap_open(0U);
    uint32_t words[33];
    uint8_t image[MW_DRAW_IMAGE_HEADER + 4];
    struct wrap_result r;
    unsigned packed, i;

    for (packed = 0U; packed < 2U; ++packed) {
        s_wrap_packed = (int)packed;
        r = wrap_run(c);
        feature_expect(&r, 1U, ZZ9K_MGL_FALLBACK_NONE, "plain draw");

        wrap_state(c, MW_STENCIL_TEST, 1U);
        r = wrap_run(c);
        feature_expect(&r, 0U, ZZ9K_MGL_FALLBACK_STENCIL, "stencil test");
        wrap_state(c, MW_STENCIL_TEST, 0U);

        words[0] = 1U;
        words[1] = 0x1506U; /* GL_XOR */
        feature_words(c, MW_LOGIC_OP, 2U, words);
        r = wrap_run(c);
        feature_expect(&r, 0U, ZZ9K_MGL_FALLBACK_LOGIC_OP, "logic op");
        words[0] = 0U;
        feature_words(c, MW_LOGIC_OP, 2U, words);

        words[0] = 1U;
        for (i = 1U; i < 33U; ++i)
            words[i] = 0xffffffffU;
        feature_words(c, MW_POLYGON_STIPPLE, 33U, words);
        r = wrap_run(c);
        feature_expect(&r, 0U, ZZ9K_MGL_FALLBACK_POLYGON_STIPPLE, "polygon stipple");
        words[0] = 0U;
        feature_words(c, MW_POLYGON_STIPPLE, 33U, words);

        wrap_stage(c, 0U, 5U, 3U, MW_GL_MODULATE);
        r = wrap_run(c);
        feature_expect(&r, 0U, ZZ9K_MGL_FALLBACK_TEXTURE_3D, "3D texture");
        wrap_stage(c, 0U, 0U, 0U, MW_GL_MODULATE);

        words[0] = 0U;
        words[1] = 1U;
        words[2] = 0x3f800000U; /* x_eye + 0.5 >= 0 */
        words[3] = 0U;
        words[4] = 0U;
        words[5] = 0x3f000000U;
        feature_words(c, MW_CLIP_PLANE, 6U, words);
        r = wrap_run(c);
        feature_expect(&r, 1U, ZZ9K_MGL_FALLBACK_NONE, "clip plane");
        words[1] = 0U;
        feature_words(c, MW_CLIP_PLANE, 6U, words);
    }
    s_wrap_packed = 0;

    memset(image, 0, sizeof(image));
    mw_put_bef(image + 16, 1.0f);
    mw_put_bef(image + 20, 1.0f);
    mw_put_be32(image + 24, 1U);
    mw_put_be32(image + 28, 1U);
    image[MW_DRAW_IMAGE_HEADER] = 255U;
    image[MW_DRAW_IMAGE_HEADER + 3] = 255U;
    minigl_raster_reset_frame_counters();
    assert(submit_single_command(c, MW_DRAW_IMAGE, image, sizeof(image)) == MW_STATUS_OK);
    assert(minigl_raster_draws_hardware() == 0U && minigl_raster_draws_software() == 1U);
    assert(minigl_raster_first_fallback_reason() == ZZ9K_MGL_FALLBACK_DRAW_IMAGE);
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    wrap_close(c);
    printf("PASS: test_feature_state_routes_to_cpu\n");
}

/* Fail-stop target replacement keeps the wire context's CPU stencil buffer:
 * a stencil-tested CPU draw after a RasterIX timeout still reads and updates
 * the allocated stencil attachment instead of dereferencing NULL. */
static void test_fail_stop_preserves_cpu_stencil(void)
{
    MiniGLRixPlatform platform;
    mw_ctx *c;
    uint8_t *old_stencil;
    uint8_t clear[24];
    uint8_t image[MW_DRAW_IMAGE_HEADER + 4];
    uint32_t words[3];

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(4U, 4U);
    assert(c != NULL);

    /* Allocate and fill the CPU stencil buffer before RasterIX fails. */
    wrap_state(c, MW_STENCIL_CLEAR, 5U);
    memset(clear, 0, sizeof(clear));
    mw_put_be32(clear, 4U); /* stencil only */
    mw_put_bef(clear + 16, 1.0f);
    mw_put_bef(clear + 20, 1.0f);
    assert(submit_single_command(c, MW_CLEAR, clear, sizeof(clear)) == MW_STATUS_OK);
    assert(c->cpu_stencil != NULL);
    old_stencil = c->cpu_stencil;
    assert(old_stencil[3U * 4U + 0U] == 5U);

    /* Record a hardware clear whose drain will time out on the next CPU draw. */
    s_mock.complete_submissions = 0;
    mw_put_be32(clear, 3U); /* colour + depth */
    assert(submit_single_command(c, MW_CLEAR, clear, sizeof(clear)) == MW_STATUS_OK);
    assert(minigl_raster_present_is_rgb565());

    /* Submit a stencil-tested MW_DRAW_IMAGE: its drain times out and triggers
     * mw_ctx_replace_rix_target() before fragment_stencil() runs. */
    wrap_state(c, MW_STENCIL_TEST, 1U);
    words[0] = 0x202U; /* GL_EQUAL */
    words[1] = 5U;
    words[2] = 0xffU;
    feature_words(c, MW_STENCIL_FUNC, 3U, words);
    words[0] = MW_GL_KEEP;
    words[1] = MW_GL_KEEP;
    words[2] = MW_GL_INCR;
    feature_words(c, MW_STENCIL_OP, 3U, words);

    memset(image, 0, sizeof(image));
    mw_put_bef(image + 16, 1.0f);
    mw_put_bef(image + 20, 1.0f);
    mw_put_be32(image + 24, 1U);
    mw_put_be32(image + 28, 1U);
    image[MW_DRAW_IMAGE_HEADER + 0] = 255U;
    image[MW_DRAW_IMAGE_HEADER + 1] = 255U;
    image[MW_DRAW_IMAGE_HEADER + 2] = 255U;
    image[MW_DRAW_IMAGE_HEADER + 3] = 255U;
    assert(submit_single_command(c, MW_DRAW_IMAGE, image, sizeof(image)) == MW_STATUS_OK);

    assert(c->rix_target_quarantined);
    assert(c->cpu_stencil == old_stencil);
    assert(c->color_buffers[c->state.target.back][3U * 4U + 0U] == 0xffffffffU);
    assert(c->color_buffers[c->state.target.back][3U * 4U + 1U] == 0U);
    assert(c->cpu_stencil[3U * 4U + 0U] == 6U);
    assert(c->cpu_stencil[3U * 4U + 1U] == 5U);

    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_fail_stop_preserves_cpu_stencil\n");
}

/* glFrustum with a unit window, near n and far f. */
static void game_projection(mw_ctx *c, float n, float f)
{
    uint8_t payload[8 + 64];
    float m[16] = { 0.0f };
    unsigned v;

    m[0] = m[5] = 1.0f;
    m[10] = -(f + n) / (f - n);
    m[11] = -1.0f;
    m[14] = -2.0f * f * n / (f - n);
    mw_put_be32(payload, MW_PROJECTION);
    mw_put_be32(payload + 4, 16U);
    for (v = 0U; v < 16U; ++v)
        mw_put_bef(payload + 8U + v * 4U, m[v]);
    assert(submit_single_command(c, MW_STATE, payload, sizeof(payload)) == MW_STATUS_OK);
}

/* The state of a cel-shaded model: a 16x4 opaque RGBA ramp with GL_NEAREST
 * (or the given) filters and GL_CLAMP on both axes, GL_MODULATE, the depth
 * test, a perspective projection and GL_LINEAR fog from 0.3 f to f. */
static mw_ctx *game_open(float n, float f, uint32_t min_filter, uint32_t mag_filter)
{
    uint8_t ramp[16 * 4 * 4];
    uint8_t fog[20];
    mw_ctx *c = wrap_open(0U);
    unsigned i;

    for (i = 0U; i < 16U * 4U; ++i) {
        ramp[i * 4U] = ramp[i * 4U + 1U] = ramp[i * 4U + 2U] = (uint8_t)((i % 16U) * 17U);
        ramp[i * 4U + 3U] = 255U;
    }
    game_projection(c, n, f);
    wrap_state(c, MW_DEPTH_TEST, 1U);
    wire_image(c, 1, 0, 0x1908U, 16, 4, 0x1908U, ramp, sizeof(ramp));
    wire_param(c, 1, 0x2801, min_filter);
    wire_param(c, 1, 0x2800, mag_filter);
    wire_param(c, 1, MW_GL_TEXTURE_WRAP_S, MW_GL_CLAMP);
    wire_param(c, 1, MW_GL_TEXTURE_WRAP_T, MW_GL_CLAMP);
    wrap_stage(c, 0, 1, 1, MW_GL_MODULATE);
    wrap_state(c, MW_FOG_MODE, 0x2601U);
    mw_put_be32(fog, MW_FOG_PARAMS);
    mw_put_be32(fog + 4, 3U);
    mw_put_bef(fog + 8, 1.0f);
    mw_put_bef(fog + 12, 0.3f * f);
    mw_put_bef(fog + 16, f);
    assert(submit_single_command(c, MW_STATE, fog, sizeof(fog)) == MW_STATUS_OK);
    wrap_state(c, MW_FOG, 1U);
    return c;
}

/* One triangle at eye depth z with a colour per vertex, S/T from 0 to 1. */
static struct wrap_result game_run(mw_ctx *c, float z)
{
    static const float xy[3][2] = { { 0.0f, 0.8f }, { -0.8f, -0.8f }, { 0.8f, -0.8f } };
    static const float st[3][2] = { { 0.5f, 1.0f }, { 0.0f, 0.0f }, { 1.0f, 0.0f } };
    static uint8_t packet[24 + 8 + 3 * 76];
    struct wrap_result result;
    uint8_t *q = packet + 32;
    unsigned i;

    memset(packet, 0, sizeof(packet));
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, sizeof(packet));
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, 8U + 3U * 76U);
    mw_put_be32(packet + 24, 4U);
    mw_put_be32(packet + 28, 3U);
    for (i = 0U; i < 3U; ++i, q += 76) {
        mw_put_bef(q, xy[i][0] * -z);
        mw_put_bef(q + 4, xy[i][1] * -z);
        mw_put_bef(q + 8, z);
        mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, i == 0U ? 1.0f : 0.25f);
        mw_put_bef(q + 20, i == 1U ? 1.0f : 0.25f);
        mw_put_bef(q + 24, i == 2U ? 1.0f : 0.25f);
        mw_put_bef(q + 28, 1.0f);
        mw_put_bef(q + 32, st[i][0]);
        mw_put_bef(q + 36, st[i][1]);
        mw_put_bef(q + 44, 1.0f);
    }
    minigl_raster_reset_frame_counters();
    s_texture_word_count = 0U;
    s_lod_word_count = 0U;
    s_env_word_count = 0U;
    s_ext_word_count = 0U;
    s_fog_lut_count = 0U;
    s_capture_texture_words = 1;
    assert(mw_host_submit(c, packet, sizeof(packet)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
    s_capture_texture_words = 0;
    memset(&result, 0, sizeof(result));
    result.hardware = minigl_raster_draws_hardware();
    result.software = minigl_raster_draws_software();
    result.reason = minigl_raster_first_fallback_reason();
    result.words = s_texture_word_count;
    result.word[0] = s_texture_words[0];
    assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    return result;
}

/* A cel-shaded model of a game: GL_NEAREST for both filters samples on
 * RasterIX with the nearest texel (no filter bits) and the clamp bits, and its
 * linear fog from 0.3 f to f fogs on RasterIX up to f = n * 2^15, which a
 * linear fog that starts at 2 n or later reaches (before, n * 2^13: this
 * draw, f = 10000 n, stayed on the CPU for fog).  A far plane at 50000 n stays
 * on the CPU for fog.  GLBench's GL_NEAREST filter test magnifies with
 * GL_LINEAR: the TMU's one filter bit cannot tell minification from
 * magnification, so that draw stays on the CPU for the texture filter. */
static void test_rasterix_game_nearest_fog(void)
{
    const uint32_t word = 4U | (2U << 4) | WRAP_CLAMP_S | WRAP_CLAMP_T |
                          ((uint32_t)RIX_TEXTURE_RGB565 << 12);
    struct wrap_result r;
    mw_ctx *c;

    c = game_open(0.1f, 1000.0f, 0x2600U, 0x2600U);
    r = game_run(c, -500.0f);
    wrap_expect_hardware(&r, "game model, far 10000 n");
    assert(r.word[0] == word);
    assert(s_fog_lut_count == 1U);
    /* Locked arrays arrive as packed indexed draws: the same routing. */
    {
        uint8_t payload[8 + 64];
        unsigned v;

        mw_put_be32(payload, MW_MODELVIEW);
        mw_put_be32(payload + 4, 16U);
        for (v = 0U; v < 16U; ++v)
            mw_put_bef(payload + 8U + v * 4U,
                       (v % 5U) == 0U ? 1.0f : v == 14U ? -5.0f : 0.0f);
        assert(submit_single_command(c, MW_STATE, payload, sizeof(payload)) == MW_STATUS_OK);
        minigl_raster_reset_frame_counters();
        assert(indexed_scene(c, 1, 0, 0) == MW_STATUS_OK);
        (void)minigl_raster_finish();
        assert(minigl_raster_draws_hardware() == 1U && minigl_raster_draws_software() == 0U);
        assert(submit_single_command(c, MW_PRESENT, NULL, 0U) == MW_STATUS_OK);
    }
    wrap_close(c);

    c = game_open(0.1f, 5000.0f, 0x2600U, 0x2600U);
    r = game_run(c, -2500.0f);
    assert(r.hardware == 0U && r.software == 1U && r.reason == ZZ9K_MGL_FALLBACK_FOG);
    wrap_close(c);

    c = game_open(1.0f, 100.0f, 0x2600U, 0x2601U);
    r = game_run(c, -50.0f);
    assert(r.hardware == 0U && r.software == 1U &&
           r.reason == ZZ9K_MGL_FALLBACK_TEXTURE_FILTER);
    wrap_close(c);
    printf("PASS: test_rasterix_game_nearest_fog\n");
}

/* MW_TEXTURE_SPAN leaves RasterIX's texture memory as the same pixels sent
 * over the wire do. */
/* The name the span helpers work on; the default-texture test makes it 0. */
static uint32_t s_span_tex = 9U;
#define SPAN_TEX s_span_tex

static uint8_t s_span_packet[640U * 1024U];
static uint8_t s_span_source[300U * 1024U];

static void span_submit(mw_ctx *c, uint32_t opcode, uint32_t payload)
{
    uint32_t bytes = 24U + payload;

    mw_put_be32(s_span_packet, MW_MAGIC);
    mw_put_be32(s_span_packet + 4, MW_VERSION);
    mw_put_be32(s_span_packet + 8, bytes);
    mw_put_be32(s_span_packet + 12, 1U);
    mw_put_be32(s_span_packet + 16, opcode);
    mw_put_be32(s_span_packet + 20, payload);
    assert(mw_host_submit(c, s_span_packet, bytes) == MW_STATUS_OK);
    assert(c->error == 0U);
}

static uint16_t span_pixel(uint32_t seed, uint32_t x, uint32_t y)
{
    return (uint16_t)((x + 1U) * 0x9e37U ^ (y + seed) * 0x6d2bU);
}

/* The payload of an image or sub-image record, cleared; pixels from `at`. */
static uint8_t *span_record(uint32_t header, uint32_t width, uint32_t height, uint32_t seed)
{
    uint8_t *q = s_span_packet + 24;
    uint8_t *at = q + header;

    memset(q, 0, header + width * height * 2U + 4U);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x, at += 2) {
            at[0] = (uint8_t)(span_pixel(seed, x, y) >> 8);
            at[1] = (uint8_t)span_pixel(seed, x, y);
        }
    return q;
}

static void span_define(mw_ctx *c, uint32_t internal, uint32_t w, uint32_t h)
{
    uint8_t *q = span_record(56U, w, h, 1U);

    mw_put_be32(q, SPAN_TEX);
    mw_put_be32(q + 8, internal);
    mw_put_be32(q + 12, w);
    mw_put_be32(q + 16, h);
    mw_put_be32(q + 20, 0x1907U);
    mw_put_be32(q + 24, 0x8363U);
    mw_put_be32(q + 28, 1U);
    mw_put_be32(q + 52, w * h * 2U);
    span_submit(c, MW_TEXTURE_IMAGE_RAW, 56U + ((w * h * 2U + 3U) & ~3U));
    for (uint32_t pname = 0x2800U; pname <= 0x2801U; ++pname) { /* nearest */
        q = s_span_packet + 24;
        mw_put_be32(q, SPAN_TEX);
        mw_put_be32(q + 4, pname);
        mw_put_be32(q + 8, 0x2600U);
        span_submit(c, MW_TEXTURE_PARAM, 12U);
    }
}

/* A draw with the texture, recorded and not yet presented. */
static void span_draw(mw_ctx *c)
{
    static const float xy[3][2] = { { -1, -1 }, { 3, -1 }, { -1, 3 } };
    uint8_t *q = s_span_packet + 24;

    memset(q, 0, 16U);
    mw_put_be32(q, MW_TEXTURE_STAGE);
    mw_put_be32(q + 4, 4U);
    memset(q + 8, 0, 16U);
    mw_put_be32(q + 12, SPAN_TEX);
    mw_put_be32(q + 16, 1U);
    mw_put_be32(q + 20, MW_GL_REPLACE);
    span_submit(c, MW_STATE, 24U);
    memset(q, 0, 8U + 3U * MW_OBJECT_BYTES);
    mw_put_be32(q, 4U);
    mw_put_be32(q + 4, 3U);
    q += 8;
    for (int v = 0; v < 3; ++v, q += MW_OBJECT_BYTES) {
        mw_put_bef(q, xy[v][0]);
        mw_put_bef(q + 4, xy[v][1]);
        mw_put_bef(q + 12, 1.0f);
        for (int k = 0; k < 4; ++k)
            mw_put_bef(q + 16 + 4 * k, 1.0f);
        mw_put_bef(q + 32, (xy[v][0] + 1.0f) * 0.5f);
        mw_put_bef(q + 36, (xy[v][1] + 1.0f) * 0.5f);
        mw_put_bef(q + 44, 1.0f);
        mw_put_bef(q + 60, 1.0f);
        mw_put_bef(q + 72, 1.0f);
    }
    span_submit(c, MW_DRAW_OBJECT, 8U + 3U * MW_OBJECT_BYTES);
}

struct span_case {
    uint32_t internal, width, height;
    uint32_t x, y, w, h;
    int drawn_first; /* a recorded draw samples the texture at the update */
};

static void span_apply(mw_ctx *c, const struct span_case *k, int by_span)
{
    if (by_span) {
        const uint32_t src_x = 3U, src_y = 2U, pitch = 2U * (src_x + k->w) + 6U;
        MWTextureSpanRequest r;

        for (uint32_t y = 0; y < k->h; ++y)
            for (uint32_t x = 0; x < k->w; ++x) {
                uint8_t *at = s_span_source + (size_t)(src_y + y) * pitch + (src_x + x) * 2U;

                at[0] = (uint8_t)(span_pixel(2U, x, y) >> 8);
                at[1] = (uint8_t)span_pixel(2U, x, y);
            }
        mw_put_be32(r.id, MW_TEXTURE_SPAN);
        mw_put_be32(r.format, 10U);
        mw_put_be32(r.pitch, pitch);
        mw_put_be32(r.src_x, src_x);
        mw_put_be32(r.src_y, src_y);
        mw_put_be32(r.name, SPAN_TEX);
        mw_put_be32(r.level, 0U);
        mw_put_be32(r.xoffset, k->x);
        mw_put_be32(r.yoffset, k->y);
        mw_put_be32(r.width, k->w);
        mw_put_be32(r.height, k->h);
        assert(mw_host_texture_span(c, r.id, sizeof(r), s_span_source,
                                    sizeof(s_span_source)) == MW_STATUS_OK);
        assert(c->error == 0U);
    } else {
        uint8_t *q = span_record(60U, k->w, k->h, 2U);

        mw_put_be32(q, SPAN_TEX);
        mw_put_be32(q + 8, k->x);
        mw_put_be32(q + 12, k->y);
        mw_put_be32(q + 16, k->w);
        mw_put_be32(q + 20, k->h);
        mw_put_be32(q + 24, 0x1907U);
        mw_put_be32(q + 28, 0x8363U);
        mw_put_be32(q + 32, 1U);
        mw_put_be32(q + 56, k->w * k->h * 2U);
        span_submit(c, MW_TEXTURE_SUB_RAW, 60U + ((k->w * k->h * 2U + 3U) & ~3U));
    }
}

/* RasterIX's texture memory after the update and a draw with the result. */
static void span_run(const struct span_case *k, int by_span)
{
    MiniGLRixPlatform platform;
    mw_ctx *c;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    minigl_raster_reset_frame_counters();
    span_define(c, k->internal, k->width, k->height);
    if (k->drawn_first) {
        span_draw(c);
        assert(minigl_raster_draws_hardware() == 1U);
    }
    span_apply(c, k, by_span);
    span_draw(c);
    span_submit(c, MW_PRESENT, 0U);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
}

static void test_card_texture_span_rasterix_copy(void)
{
    static const struct span_case cases[] = {
        { 0x1907U, 256, 256, 0, 0, 256, 256, 0 },
        { 0x1907U, 256, 256, 17, 9, 101, 33, 0 },
        { 0x1908U, 64, 32, 5, 3, 19, 7, 0 },
        { 0x1909U, 64, 32, 5, 3, 19, 7, 0 },
        { 0x1907U, 40, 24, 1, 1, 13, 11, 0 },  /* stored resampled */
        { 0x1907U, 512, 16, 250, 2, 20, 9, 0 }, /* sampled through tiles */
        { 0x1907U, 256, 256, 0, 0, 256, 256, 1 },
        { 0x1907U, 256, 256, 30, 40, 50, 60, 1 },
    };
    uint8_t *wire = malloc(sizeof(s_mock.tex_pool));

    assert(wire != NULL);
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        span_run(&cases[i], 0);
        memcpy(wire, s_mock.tex_pool, sizeof(s_mock.tex_pool));
        span_run(&cases[i], 1);
        if (memcmp(wire, s_mock.tex_pool, sizeof(s_mock.tex_pool)) != 0) {
            fprintf(stderr, "card texture case %u: RasterIX texture memory differs\n", i);
            abort();
        }
        if (i == 0U || i == 6U) {
            /* The stored RGB565 words are the source words, little-endian.
             * With a draw holding the old image, the new one is a copy after
             * the 86 pages of the first (a 256 x 256 mip chain). */
            const uint8_t *stored = s_mock.tex_pool +
                                    (i == 6U ? 86U * MINIGL_RIX_TEXTURE_PAGE_BYTES : 0U);

            for (uint32_t y = 0; y < 256U; ++y)
                for (uint32_t x = 0; x < 256U; ++x, stored += 2)
                    assert((uint16_t)(stored[0] | (stored[1] << 8)) == span_pixel(2U, x, y));
            if (i == 6U)
                assert((uint16_t)(s_mock.tex_pool[0] | (s_mock.tex_pool[1] << 8)) ==
                       span_pixel(1U, 0U, 0U));
        }
    }
    free(wire);
    printf("PASS: test_card_texture_span_rasterix_copy\n");
}

/* A level's pages follow each other, so a write of whole rows is cleaned in
 * one call, whatever pages it crosses. */
static void test_card_span_cleans_pages_in_one_range(void)
{
    static const struct span_case whole = { 0x1907U, 64, 64, 0, 0, 64, 64, 0 };
    MiniGLRixPlatform platform;
    mw_ctx *c;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    span_define(c, whole.internal, whole.width, whole.height);
    s_tex_cleans = 0U;
    s_tex_clean_bytes = 0U;
    span_apply(c, &whole, 1);
    assert(s_tex_cleans == 1U);
    assert(s_tex_clean_bytes == 64U * 64U * 2U);
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_card_span_cleans_pages_in_one_range\n");
}

static void span_param(mw_ctx *c, uint32_t pname, uint32_t value);

/* What the card stores for a 565 pixel: field * 255 / max, rounded down. */
static uint32_t span_texel(uint16_t v)
{
    return (((v >> 11) * 255U / 31U) << 24) | ((((v >> 5) & 63U) * 255U / 63U) << 16) |
           (((v & 31U) * 255U / 31U) << 8) | 255U;
}

/* The CPU rasterizer's copy, read without bringing it up to date. */
static uint32_t span_copy_texel(uint16_t x, uint16_t y)
{
    uint32_t texel = 0U;

    assert(minigl_raster_test_level_pixel(SPAN_TEX, 0, x, y, &texel));
    return texel;
}

static mw_ctx *span_context(MiniGLRixPlatform *platform, uint32_t texture_bytes)
{
    mw_ctx *c;

    setup_mock_platform(&s_mock, platform);
    if (texture_bytes != 0U)
        platform->texture_bytes = texture_bytes;
    minigl_raster_set_rix_platform(platform);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    minigl_raster_reset_frame_counters();
    return c;
}

static void span_context_end(mw_ctx *c)
{
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
}

/* Reuse the wire buffer before the draw. The second band wins the overlap. */
static void test_dirty_texture_bands(void)
{
    static const struct span_case top = { 0x1907U, 64, 64, 0, 0, 64, 12, 0 };
    static const struct span_case next = { 0x1907U, 64, 64, 0, 8, 64, 8, 0 };
    static const struct span_case corner = { 0x1907U, 64, 64, 63, 63, 1, 1, 0 };
    MiniGLRixPlatform platform;
    mw_ctx *c = span_context(&platform, 0U);

    span_define(c, top.internal, top.width, top.height);
    s_tex_cleans = s_tex_clean_bytes = 0;
    span_apply(c, &top, 0);
    span_apply(c, &next, 0);
    assert(s_tex_cleans == 0U);
    assert(span_copy_texel(0, 8) == span_texel(span_pixel(2U, 0, 0)));
    span_draw(c);
    assert(minigl_raster_draws_hardware() == 1U);
    assert(s_tex_cleans == 1U && s_tex_clean_bytes == 64U * 16U * 2U);
    for (unsigned y = 0; y < 64U; ++y) {
        const uint8_t *at = s_mock.tex_pool + y * 128U;
        unsigned row = y >= 8 && y < 16 ? y - 8 : y;
        assert((at[0] | at[1] << 8) == span_pixel(y < 16 ? 2 : 1, 0, row));
    }
    span_submit(c, MW_PRESENT, 0U);
    span_context_end(c);

    c = span_context(&platform, 0U);
    span_define(c, top.internal, top.width, top.height);
    s_tex_clean_bytes = 0;
    span_apply(c, &top, 0);
    span_apply(c, &corner, 0);
    assert(s_tex_clean_bytes == 64U * 12U * 2U);
    span_draw(c);
    assert(s_tex_clean_bytes == 64U * 12U * 2U + 2U);
    span_context_end(c);
    printf("PASS: test_dirty_texture_bands\n");
}

/* A full-level span of a plain RGB texture writes the RasterIX pages alone.
 * The RGBA8 copies follow when something reads them. */
static void test_card_span_writes_pages_first(void)
{
    static const struct span_case whole = { 0x1907U, 256, 256, 0, 0, 256, 256, 0 };
    MiniGLRixPlatform platform;
    mw_ctx *c = span_context(&platform, 0U);
    const mw_texture *t;

    span_define(c, 0x1907U, 256, 256);
    span_apply(c, &whole, 1);
    for (uint32_t y = 0; y < 256U; ++y)
        for (uint32_t x = 0; x < 256U; ++x) {
            const uint8_t *stored = s_mock.tex_pool + (y * 256U + x) * 2U;

            assert((uint16_t)(stored[0] | (stored[1] << 8)) == span_pixel(2U, x, y));
            assert(span_copy_texel((uint16_t)x, (uint16_t)y) == span_texel(span_pixel(1U, x, y)));
        }
    t = mw_texmgr_find(&c->texmgr, SPAN_TEX);
    for (uint32_t y = 0; y < 256U; ++y)
        for (uint32_t x = 0; x < 256U; ++x) {
            assert(t->pixels[0][y * 256U + x] == span_texel(span_pixel(2U, x, y)));
            assert(span_copy_texel((uint16_t)x, (uint16_t)y) == span_texel(span_pixel(2U, x, y)));
        }
    span_context_end(c);
    printf("PASS: test_card_span_writes_pages_first\n");
}

enum card_reader {
    CARD_READ_WIRE_UPDATE,    /* glTexSubImage2D from the Amiga's memory */
    CARD_READ_SECOND_SPAN,    /* a span that does not cover the first */
    CARD_READ_GENERATE,       /* mipmap generation switched on */
    CARD_READ_CPU_DRAW,       /* a draw the CPU rasterizer renders */
    CARD_READ_FRAMEBUFFER,    /* attached as the colour buffer and read */
    CARD_READ_REDEFINE,       /* deleted, and the name defined again */
    CARD_READ_COPY_INTO,      /* glCopyTexSubImage2D from the window into it */
    CARD_READ_COPY_FROM,      /* attached, and copied into another texture */
    CARD_READERS
};

struct card_seen {
    uint32_t master[64U * 64U];
    uint32_t copy[64U * 64U];
    uint32_t level1[32U * 32U];
    uint8_t frame[64U * 64U * 4U]; /* the window or the attachment */
};

/* A solid polygon stipple: the same picture, drawn by the CPU rasterizer. */
static void span_stipple(mw_ctx *c)
{
    uint8_t *q = s_span_packet + 24;

    mw_put_be32(q, MW_POLYGON_STIPPLE);
    mw_put_be32(q + 4, 33U);
    mw_put_be32(q + 8, 1U);
    memset(q + 12, 0xff, 32U * 4U);
    span_submit(c, MW_STATE, 8U + 33U * 4U);
}

/* glReadPixels of the bound framebuffer, attachment included. */
static void span_read_pixels(mw_ctx *c, uint8_t *out, uint32_t width, uint32_t height)
{
    const uint32_t words[] = { MW_READ_PIXELS, 0x1908U, 0U, 0U, width, height };
    uint8_t request[24];
    uint32_t bytes = 0U;

    for (unsigned i = 0; i < 6U; ++i)
        mw_put_be32(request + 4U * i, words[i]);
    assert(mw_host_request(c, request, sizeof(request), out, width * height * 4U, &bytes) ==
           MW_STATUS_OK);
    assert(bytes == width * height * 4U);
}

static void card_reader_run(enum card_reader reader, const struct span_case *k, int by_span,
                            struct card_seen *seen)
{
    MiniGLRixPlatform platform;
    mw_ctx *c = span_context(&platform, 0U);
    const mw_texture *t;
    uint8_t *q;

    memset(seen, 0, sizeof(*seen));
    span_define(c, k->internal, k->width, k->height);
    span_draw(c);
    span_submit(c, MW_PRESENT, 0U);
    if (k->drawn_first)
        span_draw(c); /* recorded: the update takes a copy of the texture */
    span_apply(c, k, by_span);
    switch (reader) {
    case CARD_READ_WIRE_UPDATE: {
        static const struct span_case inside = { 0x1907U, 64, 64, 30, 20, 9, 9, 0 };

        span_apply(c, &inside, 0);
        break;
    }
    case CARD_READ_SECOND_SPAN: {
        static const struct span_case corner = { 0x1907U, 64, 64, 50, 50, 8, 8, 0 };

        span_apply(c, &corner, by_span);
        break;
    }
    case CARD_READ_GENERATE:
        span_param(c, 0x8191U, 1U);
        break;
    case CARD_READ_CPU_DRAW:
        span_stipple(c);
        span_draw(c);
        assert(minigl_raster_draws_software() != 0U);
        span_submit(c, MW_PRESENT, 0U);
        assert(mw_host_readback_rgba8(c, seen->frame, sizeof(seen->frame)) == MW_STATUS_OK);
        break;
    case CARD_READ_COPY_INTO: {
        /* A CPU draw gives the window known pixels to copy. */
        const uint32_t copy[10] = { SPAN_TEX, 0U, 0x1907U, 30U, 20U, 3U, 5U, 9U, 7U, 0U };

        span_stipple(c);
        span_draw(c);
        span_submit(c, MW_PRESENT, 0U);
        span_apply(c, k, by_span); /* the draw read the copy: behind again */
        q = s_span_packet + 24;
        for (unsigned i = 0; i < 10U; ++i)
            mw_put_be32(q + 4U * i, copy[i]);
        span_submit(c, MW_TEXTURE_COPY, 40U);
        break;
    }
    case CARD_READ_COPY_FROM: {
        const uint32_t attach[7] = { 1U, SPAN_TEX, 0U, 0U, 0U, 64U, 64U };
        /* A 64 x 64 level 0 of texture 10, defined by the copy. */
        const uint32_t copy[10] = { 10U, 0U, 0x1907U, 0U, 0U, 0U, 0U, 64U, 64U, 1U };
        const mw_texture *into;

        q = s_span_packet + 24;
        for (unsigned i = 0; i < 7U; ++i)
            mw_put_be32(q + 4U * i, attach[i]);
        span_submit(c, MW_FRAMEBUFFER, 28U);
        for (unsigned i = 0; i < 10U; ++i)
            mw_put_be32(q + 4U * i, copy[i]);
        span_submit(c, MW_TEXTURE_COPY, 40U);
        memset(q, 0, 28U);
        span_submit(c, MW_FRAMEBUFFER, 28U);
        into = mw_texmgr_find(&c->texmgr, 10U);
        assert(into != NULL && into->widths[0] == 64U);
        memcpy(seen->frame, into->pixels[0], sizeof(seen->frame));
        break;
    }
    case CARD_READ_FRAMEBUFFER: {
        const uint32_t attach[7] = { 1U, SPAN_TEX, 0U, 0U, 0U, 64U, 64U };

        q = s_span_packet + 24;
        for (unsigned i = 0; i < 7U; ++i)
            mw_put_be32(q + 4U * i, attach[i]);
        span_submit(c, MW_FRAMEBUFFER, 28U);
        span_read_pixels(c, seen->frame, 64U, 64U);
        memset(q, 0, 28U);
        span_submit(c, MW_FRAMEBUFFER, 28U);
        break;
    }
    case CARD_READ_REDEFINE:
        mw_put_be32(s_span_packet + 24, SPAN_TEX);
        span_submit(c, MW_TEXTURE_DELETE, 4U);
        span_define(c, k->internal, k->width, k->height);
        break;
    default:
        abort();
    }
    assert(c->error == 0U);
    t = mw_texmgr_find(&c->texmgr, SPAN_TEX);
    assert(t != NULL && t->pixels[0] != NULL);
    memcpy(seen->master, t->pixels[0], sizeof(seen->master));
    for (uint16_t y = 0; y < 64U; ++y)
        for (uint16_t x = 0; x < 64U; ++x)
            seen->copy[y * 64U + x] = span_copy_texel(x, y);
    if (reader == CARD_READ_GENERATE)
        for (uint16_t y = 0; y < 32U; ++y)
            for (uint16_t x = 0; x < 32U; ++x)
                assert(minigl_raster_test_level_pixel(SPAN_TEX, 1, x, y,
                                                      &seen->level1[y * 32U + x]));
    span_context_end(c);
}

/* Everything that reads a texture's RGBA8 copies sees what a span wrote, as
 * after the same pixels sent over the wire. */
static void test_card_span_copies_follow_the_pages(void)
{
    static const struct span_case updates[] = {
        { 0x1907U, 64, 64, 0, 0, 64, 64, 0 },
        { 0x1907U, 64, 64, 5, 3, 40, 33, 0 },
        { 0x1907U, 64, 64, 5, 3, 40, 33, 1 }, /* while a draw holds it */
    };
    static struct card_seen wire, span;

    for (unsigned u = 0; u < sizeof(updates) / sizeof(updates[0]); ++u)
        for (int reader = 0; reader < CARD_READERS; ++reader) {
            card_reader_run((enum card_reader)reader, &updates[u], 0, &wire);
            card_reader_run((enum card_reader)reader, &updates[u], 1, &span);
            if (memcmp(&wire, &span, sizeof(wire)) != 0) {
                fprintf(stderr, "card span reader %d, update %u: texels differ\n", reader, u);
                abort();
            }
        }
    printf("PASS: test_card_span_copies_follow_the_pages\n");
}

/* The pages hold the only new texels, so they are read back before the card
 * gives them up: for another texture, or when the RasterIX platform goes. */
static void test_card_span_survives_losing_the_pages(void)
{
    static const struct span_case whole = { 0x1907U, 256, 256, 0, 0, 256, 256, 0 };

    for (int lost = 0; lost < 2; ++lost) {
        MiniGLRixPlatform platform;
        mw_ctx *c = span_context(&platform, lost ? 0U : 200U * MINIGL_RIX_TEXTURE_PAGE_BYTES);
        const mw_texture *t;

        span_define(c, 0x1907U, 256, 256);
        span_draw(c);
        span_submit(c, MW_PRESENT, 0U);
        span_apply(c, &whole, 1);
        if (lost) {
            minigl_raster_set_rix_platform(NULL);
        } else {
            /* Two more 256 x 256 chains of 86 pages do not fit beside it. */
            for (uint32_t name = 20U; name < 22U; ++name) {
                uint8_t *q = span_record(56U, 256U, 256U, name);

                mw_put_be32(q, name);
                mw_put_be32(q + 8, 0x1907U);
                mw_put_be32(q + 12, 256U);
                mw_put_be32(q + 16, 256U);
                mw_put_be32(q + 20, 0x1907U);
                mw_put_be32(q + 24, 0x8363U);
                mw_put_be32(q + 28, 1U);
                mw_put_be32(q + 52, 256U * 256U * 2U);
                span_submit(c, MW_TEXTURE_IMAGE_RAW, 56U + 256U * 256U * 2U);
            }
        }
        for (uint32_t y = 0; y < 256U; ++y)
            for (uint32_t x = 0; x < 256U; ++x)
                assert(span_copy_texel((uint16_t)x, (uint16_t)y) ==
                       span_texel(span_pixel(2U, x, y)));
        t = mw_texmgr_find(&c->texmgr, SPAN_TEX);
        assert(t->pixels[0][255U * 256U + 255U] == span_texel(span_pixel(2U, 255U, 255U)));
        span_context_end(c);
    }
    printf("PASS: test_card_span_survives_losing_the_pages\n");
}

/* Name 0 is a texture like any other to a span: the CPU samples what it
 * wrote, with the pages there and after the RasterIX platform has gone. */
static void test_card_span_default_texture(void)
{
    static const struct span_case whole = { 0x1907U, 64, 64, 0, 0, 64, 64, 0 };
    static uint8_t frames[2][WIDTH * HEIGHT * 4U];

    s_span_tex = 0U;
    for (int lost = 0; lost < 2; ++lost) {
        for (int by_span = 0; by_span < 2; ++by_span) {
            MiniGLRixPlatform platform;
            mw_ctx *c = span_context(&platform, 0U);
            const mw_texture *t;

            span_define(c, 0x1907U, 64, 64);
            span_draw(c);
            span_submit(c, MW_PRESENT, 0U);
            span_apply(c, &whole, by_span);
            if (lost)
                minigl_raster_set_rix_platform(NULL);
            span_stipple(c);
            minigl_raster_reset_frame_counters();
            span_draw(c);
            assert(minigl_raster_draws_software() != 0U);
            span_submit(c, MW_PRESENT, 0U);
            assert(mw_host_readback_rgba8(c, frames[by_span], sizeof(frames[0])) ==
                   MW_STATUS_OK);
            t = mw_texmgr_find(&c->texmgr, SPAN_TEX);
            assert(t->pixels[0][63U * 64U + 63U] == span_texel(span_pixel(2U, 63U, 63U)));
            span_context_end(c);
        }
        assert(memcmp(frames[0], frames[1], sizeof(frames[0])) == 0);
    }
    s_span_tex = 9U;
    printf("PASS: test_card_span_default_texture\n");
}

/* A level above the base that was defined alone, as the sampled one, is one
 * the rasterizer may have to be given again after an update of level 0: the
 * update must not leave the draw to the CPU. */
static void test_card_span_keeps_higher_levels(void)
{
    static const struct span_case whole = { 0x1907U, 64, 64, 0, 0, 64, 64, 0 };

    for (int by_span = 0; by_span < 2; ++by_span) {
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
        uint8_t *q;

        /* Nothing sends the texture's parameters after level 0, which would
         * give the rasterizer level 2 again. */
        span_param(c, 0x2800U, 0x2600U);
        span_param(c, 0x2801U, 0x2600U);
        span_param(c, 0x813cU, 2U); /* GL_TEXTURE_BASE_LEVEL */
        for (uint32_t level = 2U;; level = 0U) {
            const uint32_t side = level == 2U ? 16U : 64U;

            q = span_record(56U, side, side, 3U);
            mw_put_be32(q, SPAN_TEX);
            mw_put_be32(q + 4, level);
            mw_put_be32(q + 8, 0x1907U);
            mw_put_be32(q + 12, side);
            mw_put_be32(q + 16, side);
            mw_put_be32(q + 20, 0x1907U);
            mw_put_be32(q + 24, 0x8363U);
            mw_put_be32(q + 28, 1U);
            mw_put_be32(q + 52, side * side * 2U);
            span_submit(c, MW_TEXTURE_IMAGE_RAW, 56U + side * side * 2U);
            if (level == 0U)
                break;
        }
        span_apply(c, &whole, by_span);
        minigl_raster_reset_frame_counters();
        span_draw(c);
        span_submit(c, MW_PRESENT, 0U);
        assert(c->error == 0U);
        assert(minigl_raster_draws_software() == 0U);
        assert(minigl_raster_draws_hardware() == 1U);
        wrap_close(c);
    }
    printf("PASS: test_card_span_keeps_higher_levels\n");
}

/* Two contexts use one texture name.  A lookup in the first brings its copy
 * up to date from its own pages, whichever context the rasterizer has. */
static void test_card_span_rebuilds_against_its_context(void)
{
    static const struct span_case whole = { 0x1907U, 64, 64, 0, 0, 64, 64, 0 };
    MiniGLRixPlatform platform;
    mw_ctx *a = span_context(&platform, 0U);
    mw_ctx *b = mw_host_create(WIDTH, HEIGHT);
    const mw_texture *t;
    uint8_t *q;

    assert(b != NULL);
    span_define(a, 0x1907U, 64, 64);
    span_define(b, 0x1907U, 64, 64);
    q = span_record(60U, 64U, 64U, 7U);
    mw_put_be32(q, SPAN_TEX);
    mw_put_be32(q + 16, 64U);
    mw_put_be32(q + 20, 64U);
    mw_put_be32(q + 24, 0x1907U);
    mw_put_be32(q + 28, 0x8363U);
    mw_put_be32(q + 32, 1U);
    mw_put_be32(q + 56, 64U * 64U * 2U);
    span_submit(b, MW_TEXTURE_SUB_RAW, 60U + 64U * 64U * 2U);
    span_apply(a, &whole, 1);
    span_param(b, 0x2800U, 0x2600U); /* b is current again */
    t = mw_texmgr_find(&a->texmgr, SPAN_TEX);
    for (uint32_t y = 0; y < 64U; ++y)
        for (uint32_t x = 0; x < 64U; ++x)
            assert(t->pixels[0][y * 64U + x] == span_texel(span_pixel(2U, x, y)));
    t = mw_texmgr_find(&b->texmgr, SPAN_TEX);
    assert(t->pixels[0][0] == span_texel(span_pixel(7U, 0U, 0U)));
    mw_host_destroy(b);
    span_context_end(a);
    printf("PASS: test_card_span_rebuilds_against_its_context\n");
}

static void span_param(mw_ctx *c, uint32_t pname, uint32_t value)
{
    uint8_t *q = s_span_packet + 24;

    mw_put_be32(q, SPAN_TEX);
    mw_put_be32(q + 4, pname);
    mw_put_be32(q + 8, value);
    span_submit(c, MW_TEXTURE_PARAM, 12U);
}

/* A texture that once generated mipmaps keeps them. A later update sends the
 * rasterizer what it wrote, and the other levels only when the image holding
 * them was replaced. */
static void test_texture_update_sends_no_unchanged_mips(void)
{
    static const struct span_case one_texel = { 0x1907U, 256, 256, 5, 5, 1, 1, 0 };
    static const struct span_case resampled = { 0x1907U, 40, 24, 1, 1, 1, 1, 0 };

    for (int by_span = 0; by_span < 2; ++by_span) {
        for (int replaced = 0; replaced < 2; ++replaced) {
            const struct span_case *k = replaced ? &resampled : &one_texel;
            MiniGLRixPlatform platform;
            mw_ctx *c;
            unsigned cleaned;

            setup_mock_platform(&s_mock, &platform);
            minigl_raster_set_rix_platform(&platform);
            c = mw_host_create(WIDTH, HEIGHT);
            assert(c != NULL);
            span_define(c, k->internal, k->width, k->height);
            span_param(c, 0x8191U, 1U); /* GL_GENERATE_MIPMAP */
            span_param(c, 0x8191U, 0U);
            /* Set before the update: a parameter command sends every level. */
            span_param(c, 0x2801U, 0x2700U); /* GL_NEAREST_MIPMAP_NEAREST */
            cleaned = s_mock.clean_bytes;
            span_apply(c, k, by_span);
            minigl_raster_test_refresh_textures();
            if (!replaced) {
                /* One 16-bit texel, none of the 21845 below it. */
                assert(s_mock.clean_bytes - cleaned == 2U);
            } else {
                /* Level 0 was stored anew: the chain must still be there for a
                 * mipmapped draw to run on RasterIX. */
                minigl_raster_reset_frame_counters();
                span_draw(c);
                assert(minigl_raster_draws_hardware() == 1U);
            }
            mw_host_destroy(c);
            minigl_raster_set_rix_platform(NULL);
        }
    }
    printf("PASS: test_texture_update_sends_no_unchanged_mips\n");
}

/* The work of one update is that of its rectangle: the source rows it reads
 * are dropped from the cache once, and RasterIX's memory is written with the
 * rectangle alone, or with the texels generated from it. */
static unsigned s_refresh_calls;
static size_t s_refresh_bytes;

static int count_refresh(uintptr_t address, size_t bytes)
{
    (void)address;
    ++s_refresh_calls;
    s_refresh_bytes += bytes;
    return 1;
}

static void test_update_work_follows_rectangle(void)
{
    static const struct {
        struct span_case update;
        int chain; /* 1: mipmaps generated once, 2: generation still on */
        unsigned rix_cleans, rix_bytes;
    } cases[] = {
        /* A whole level: its 64 pages in one call. */
        { { 0x1907U, 256, 256, 0, 0, 256, 256, 0 }, 0, 1, 131072 },
        { { 0x1907U, 256, 256, 0, 0, 256, 256, 0 }, 1, 1, 131072 },
        /* and the 21845 texels of the 8 levels below it, when they are
         * generated anew. */
        { { 0x1907U, 256, 256, 0, 0, 256, 256, 0 }, 2, 9, 131072 + 43690 },
        /* 33 rows of 101 texels. */
        { { 0x1907U, 256, 256, 17, 9, 101, 33, 0 }, 0, 33, 6666 },
        { { 0x1907U, 256, 256, 17, 9, 101, 33, 0 }, 1, 33, 6666 },
    };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        for (int by_span = 0; by_span < 2; ++by_span) {
            const struct span_case *k = &cases[i].update;
            MiniGLRixPlatform platform;
            unsigned cleans, bytes;
            mw_ctx *c;

            setup_mock_platform(&s_mock, &platform);
            minigl_raster_set_rix_platform(&platform);
            c = mw_host_create(WIDTH, HEIGHT);
            assert(c != NULL);
            span_define(c, k->internal, k->width, k->height);
            if (cases[i].chain)
                span_param(c, 0x8191U, 1U); /* GL_GENERATE_MIPMAP */
            if (cases[i].chain == 1)
                span_param(c, 0x8191U, 0U);
            cleans = s_mock.cache_cleans;
            bytes = s_mock.clean_bytes;
            s_refresh_calls = 0U;
            s_refresh_bytes = 0U;
            minigl_platform_test_set_refresh_hook(count_refresh);
            span_apply(c, k, by_span);
            minigl_raster_test_refresh_textures();
            minigl_platform_test_set_refresh_hook(NULL);
            cleans = s_mock.cache_cleans - cleans;
            bytes = s_mock.clean_bytes - bytes;
            if (cleans != cases[i].rix_cleans || bytes != cases[i].rix_bytes ||
                s_refresh_calls != (by_span ? k->h : 0U) ||
                s_refresh_bytes != (by_span ? (size_t)k->w * k->h * 2U : 0U)) {
                fprintf(stderr, "update work case %u %s: %u cleans of %u bytes, "
                        "%u source reads of %u bytes\n", i, by_span ? "span" : "wire",
                        cleans, bytes, s_refresh_calls, (unsigned)s_refresh_bytes);
                abort();
            }
            mw_host_destroy(c);
            minigl_raster_set_rix_platform(NULL);
        }
    printf("PASS: test_update_work_follows_rectangle\n");
}

/* A draw of the WIDTH x HEIGHT texels of the w x h texture at (x, y), one
 * texel a pixel. */
static void span_draw_texels(mw_ctx *c, uint32_t w, uint32_t h, uint32_t x, uint32_t y)
{
    static const float xy[3][2] = { { -1, -1 }, { 3, -1 }, { -1, 3 } };
    uint8_t *q = s_span_packet + 24;

    memset(q, 0, 8U + 3U * MW_OBJECT_BYTES);
    mw_put_be32(q, 4U);
    mw_put_be32(q + 4, 3U);
    q += 8;
    for (int v = 0; v < 3; ++v, q += MW_OBJECT_BYTES) {
        mw_put_bef(q, xy[v][0]);
        mw_put_bef(q + 4, xy[v][1]);
        mw_put_bef(q + 12, 1.0f);
        for (int k = 0; k < 4; ++k)
            mw_put_bef(q + 16 + 4 * k, 1.0f);
        mw_put_bef(q + 32, ((float)x + (xy[v][0] + 1.0f) * 0.5f * WIDTH) / (float)w);
        mw_put_bef(q + 36, ((float)y + (xy[v][1] + 1.0f) * 0.5f * HEIGHT) / (float)h);
        mw_put_bef(q + 44, 1.0f);
        mw_put_bef(q + 60, 1.0f);
        mw_put_bef(q + 72, 1.0f);
    }
    span_submit(c, MW_DRAW_OBJECT, 8U + 3U * MW_OBJECT_BYTES);
}

/* An internal-format texture with no data (the tile engine's definition),
 * sampled with GL_NEAREST. */
static void span_define_empty(mw_ctx *c, uint32_t internal, uint32_t w, uint32_t h)
{
    uint8_t *q = s_span_packet + 24;

    memset(q, 0, 56U);
    mw_put_be32(q, SPAN_TEX);
    mw_put_be32(q + 8, internal);
    mw_put_be32(q + 12, w);
    mw_put_be32(q + 16, h);
    mw_put_be32(q + 20, 0x1907U);
    mw_put_be32(q + 24, 0x8363U);
    mw_put_be32(q + 28, 1U);
    span_submit(c, MW_TEXTURE_IMAGE_RAW, 56U);
    for (uint32_t pname = 0x2800U; pname <= 0x2801U; ++pname)
        span_param(c, pname, 0x2600U);
}

/* What a 32x32 update and the draw after it cost in textures of the sizes of
 * issue 554. */
static void test_large_texture_update_work(void)
{
    static const uint32_t sizes[][2] = {
        { 256U, 256U }, { 512U, 512U }, { 1024U, 1024U }, { 640U, 480U }, { 1024U, 960U },
    };
    static const struct span_case update = { 0x8057U, 0, 0, 70, 40, 32, 32, 0 };

    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i)
        for (int queued = 0; queued < 2; ++queued) {
            const uint32_t w = sizes[i][0], h = sizes[i][1];
            MiniGLRixPlatform platform;
            MiniGLRixWork after_update, after_draw;
            mw_ctx *c;

            setup_mock_platform(&s_mock, &platform);
            minigl_raster_set_rix_platform(&platform);
            c = mw_host_create(WIDTH, HEIGHT);
            assert(c != NULL);
            span_define_empty(c, 0x8057U, w, h); /* GL_RGB5_A1 */
            span_param(c, 0x2802U, 0x812fU); /* GL_CLAMP_TO_EDGE */
            span_param(c, 0x2803U, 0x812fU);
            span_draw(c); /* sets the unit's state */
            span_submit(c, MW_PRESENT, 0U);
            span_draw_texels(c, w, h, 64U, 32U);
            if (!queued)
                span_submit(c, MW_PRESENT, 0U);
            memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
            span_apply(c, &update, 0);
            after_update = minigl_rix_work;
            memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
            minigl_raster_reset_frame_counters();
            span_draw_texels(c, w, h, 64U, 32U);
            span_submit(c, MW_PRESENT, 0U);
            assert(minigl_raster_draws_hardware() == 1U);
            after_draw = minigl_rix_work;
            /* The rectangle, and at most one copy of the tile (or of the
             * 256 x 256 chain) that the draw before still holds. */
            if (after_update.texels_examined != 32U * 32U || after_update.texels_resampled != 0U ||
                after_update.tiles_dropped != 0U || after_update.tile_levels_filled != 0U ||
                after_update.bytes_written + after_draw.bytes_written >
                    (w == 256U ? 87U : 65U) * 2048U ||
                after_draw.texels_examined != 0U || after_draw.texels_resampled != 0U ||
                (w == 256U ? after_update.bytes_written : after_draw.bytes_written) != 0U ||
                after_draw.tile_levels_filled != 0U) {
                fprintf(stderr, "%ux%u %s update: %llu examined %llu resampled %llu bytes "
                        "%u dropped %u filled | draw: %llu examined %llu resampled %llu bytes "
                        "%u filled\n", w, h, queued ? "queued" : "idle",
                        (unsigned long long)after_update.texels_examined,
                        (unsigned long long)after_update.texels_resampled,
                        (unsigned long long)after_update.bytes_written,
                        after_update.tiles_dropped, after_update.tile_levels_filled,
                        (unsigned long long)after_draw.texels_examined,
                        (unsigned long long)after_draw.texels_resampled,
                        (unsigned long long)after_draw.bytes_written,
                        after_draw.tile_levels_filled);
                abort();
            }
            mw_host_destroy(c);
            minigl_raster_set_rix_platform(NULL);
        }
    printf("PASS: test_large_texture_update_work\n");
}

/* Many updates and then one draw (issue 554's tile engine) cost the updated
 * texels once: nothing of the whole texture per update, and no reduced image
 * for a texture drawn from tiles.  A reduced image (a size below 256 that is
 * not a power of two) is brought up to date once, by the draw. */
static void test_many_updates_then_one_draw(void)
{
    static const struct {
        uint32_t width, height;
        uint64_t resampled; /* by the one draw, at most */
    } cases[] = { { 1024U, 960U, 0U }, { 200U, 100U, 256U * 128U } };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const uint32_t w = cases[i].width, h = cases[i].height;
        MiniGLRixPlatform platform;
        struct span_case update = { 0x8057U, 0, 0, 0, 0, 32, 32, 0 };
        mw_ctx *c;

        setup_mock_platform(&s_mock, &platform);
        minigl_raster_set_rix_platform(&platform);
        c = mw_host_create(WIDTH, HEIGHT);
        assert(c != NULL);
        span_define_empty(c, 0x8057U, w, h);
        span_draw(c);
        span_submit(c, MW_PRESENT, 0U);
        memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
        for (unsigned n = 0; n < 300U; ++n) {
            update.x = (n * 37U) % (w - 32U);
            update.y = (n * 61U) % (h - 32U);
            span_apply(c, &update, 0);
        }
        assert(minigl_rix_work.texels_examined <= 300U * 32U * 32U);
        assert(minigl_rix_work.texels_resampled == 0U);
        memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
        minigl_raster_reset_frame_counters();
        if (w > 256U)
            span_draw_texels(c, w, h, 0U, 0U); /* 1:1: from tiles */
        else
            span_draw(c);
        span_submit(c, MW_PRESENT, 0U);
        assert(minigl_raster_draws_hardware() == 1U);
        assert(minigl_rix_work.texels_examined == 0U);
        assert(minigl_rix_work.texels_resampled <= cases[i].resampled);
        mw_host_destroy(c);
        minigl_raster_set_rix_platform(NULL);
    }
    printf("PASS: test_many_updates_then_one_draw\n");
}

/* A non-power-of-two texture whose mipmaps the card generates: an update in
 * the last columns or rows, which the deeper levels drop, sends only the
 * levels it changed.  Nothing is reduced again, no tile is dropped, and a
 * draw 1:1 after it fills nothing. */
static void test_npot_generated_chain_updates(void)
{
    static const uint32_t sizes[][2] = { { 640U, 480U }, { 1024U, 960U } };

    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        const uint32_t w = sizes[i][0], h = sizes[i][1];
        const struct span_case corners[] = {
            { 0x8057U, 0, 0, 0U, 0U, 32U, 32U, 0 }, /* down to 1x1 */
            { 0x8057U, 0, 0, w - 32U, 40U, 32U, 32U, 0 },
            { 0x8057U, 0, 0, 70U, h - 32U, 32U, 32U, 0 },
            { 0x8057U, 0, 0, w - 32U, h - 32U, 32U, 32U, 0 },
        };
        MiniGLRixPlatform platform;
        mw_ctx *c;

        setup_mock_platform(&s_mock, &platform);
        minigl_raster_set_rix_platform(&platform);
        c = mw_host_create(WIDTH, HEIGHT);
        assert(c != NULL);
        span_define_empty(c, 0x8057U, w, h);
        span_param(c, 0x8191U, 1U); /* GL_GENERATE_MIPMAP */
        span_define_empty(c, 0x8057U, w, h);
        span_draw(c); /* sets the unit's state */
        span_submit(c, MW_PRESENT, 0U);
        span_draw_texels(c, w, h, 0U, 0U);
        span_submit(c, MW_PRESENT, 0U);
        for (unsigned n = 0; n < sizeof(corners) / sizeof(corners[0]); ++n) {
            memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
            span_apply(c, &corners[n], 0);
            assert(minigl_rix_work.texels_examined <= 2U * 32U * 32U);
            assert(minigl_rix_work.texels_resampled == 0U);
            assert(minigl_rix_work.tiles_dropped == 0U);
            memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
            minigl_raster_reset_frame_counters();
            span_draw_texels(c, w, h, 0U, 0U);
            span_submit(c, MW_PRESENT, 0U);
            assert(minigl_raster_draws_hardware() == 1U);
            assert(minigl_rix_work.texels_resampled == 0U);
            assert(minigl_rix_work.tile_levels_filled == 0U);
        }
        mw_host_destroy(c);
        minigl_raster_set_rix_platform(NULL);
    }
    printf("PASS: test_npot_generated_chain_updates\n");
}

extern const MiniGLRixBackend *minigl_raster_test_backend(void);

/* Every texel of every tile of a 640x480 texture whose texel (x, y) is
 * `pattern(x, y)`, each mapped to the image as its window and wrap say. */
static unsigned check_resident_tiles(uint16_t (*pattern)(uint32_t, uint32_t))
{
    const MiniGLRixBackend *rix = minigl_raster_test_backend();
    unsigned i, tiles = 0U;

    for (i = 0U; i < MINIGL_RIX_MAX_TEXTURES; ++i) {
        const MiniGLRixTexture *t = &rix->textures[i];
        const uint8_t *texels;
        uint32_t x, y, width, height;

        if (t->valid != MINIGL_RIX_TEXTURE_TILE || t->deleted)
            continue;
        ++tiles;
        assert(t->levels == 1U && t->format == RIX_TEXTURE_RGB565);
        width = 1U << t->width_log2;
        height = 1U << t->height_log2;
        texels = rix->platform.texture_memory +
                 (size_t)t->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES;
        for (y = 0U; y < height; ++y)
            for (x = 0U; x < width; ++x) {
                int ax = (int)x, ay = (int)y;
                const uint8_t *at = texels + ((size_t)y * width + x) * 2U;

                if ((t->tile_axes & MINIGL_RIX_TILE_WINDOW_S) != 0U)
                    ax += (int16_t)t->tile_x * 128;
                if ((t->tile_axes & MINIGL_RIX_TILE_WINDOW_T) != 0U)
                    ay += (int16_t)t->tile_y * 128;
                ax = (t->tile_axes & MINIGL_RIX_TILE_CLAMP_S) != 0U ?
                     (ax < 0 ? 0 : ax > 639 ? 639 : ax) : ((ax % 640) + 640) % 640;
                ay = (t->tile_axes & MINIGL_RIX_TILE_CLAMP_T) != 0U ?
                     (ay < 0 ? 0 : ay > 479 ? 479 : ay) : ((ay % 480) + 480) % 480;
                assert((uint16_t)(at[0] | at[1] << 8) == pattern((uint32_t)ax, (uint32_t)ay));
            }
    }
    return tiles;
}

static uint16_t checker_pattern(uint32_t x, uint32_t y)
{
    return ((x ^ y) & 1U) != 0U ? 0xffffU : 0U;
}

/* A different value at every position a shift could confuse. */
static uint16_t position_pattern(uint32_t x, uint32_t y)
{
    return (uint16_t)(x * 13U + y * 641U);
}

/* Issue 556: a 640x480 one-texel checkerboard drawn 1:1.  RasterIX draws it
 * from tiles at its own size (the backend tests compare every texel read),
 * not from a 256x256 average, and the CPU rasterizer, the reference, shows
 * the checkerboard. */
static void test_npot_checkerboard_one_to_one(void)
{
    /* On the CPU the checkerboard; in hardware it and then a pattern that no
     * shift of the tile's texels would keep. */
    for (int pass = 0; pass < 3; ++pass) {
        const int hardware = pass != 0;
        uint16_t (*pattern)(uint32_t, uint32_t) = pass == 2 ? position_pattern : checker_pattern;
        MiniGLRixPlatform platform;
        mw_ctx *c;
        uint8_t *q, *at;

        setup_mock_platform(&s_mock, &platform);
        minigl_raster_set_rix_platform(hardware ? &platform : NULL);
        c = mw_host_create(640U, 480U);
        assert(c != NULL);
        span_define_empty(c, 0x1907U, 640U, 480U);
        /* In strips of 80 rows, one packet each. */
        for (uint32_t strip = 0; strip < 480U; strip += 80U) {
            q = s_span_packet + 24;
            memset(q, 0, 60U);
            mw_put_be32(q, SPAN_TEX);
            mw_put_be32(q + 12, strip);
            mw_put_be32(q + 16, 640U);
            mw_put_be32(q + 20, 80U);
            mw_put_be32(q + 24, 0x1907U);
            mw_put_be32(q + 28, 0x8363U);
            mw_put_be32(q + 32, 1U);
            mw_put_be32(q + 56, 640U * 80U * 2U);
            at = q + 60;
            for (uint32_t y = strip; y < strip + 80U; ++y)
                for (uint32_t x = 0; x < 640U; ++x, at += 2) {
                    at[0] = (uint8_t)(pattern(x, y) >> 8);
                    at[1] = (uint8_t)pattern(x, y);
                }
            span_submit(c, MW_TEXTURE_SUB_RAW, 60U + 640U * 80U * 2U);
        }
        memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
        minigl_raster_reset_frame_counters();
        span_draw(c);
        if (hardware) {
            span_submit(c, MW_PRESENT, 0U);
            assert(minigl_raster_draws_hardware() == 1U);
            assert(minigl_rix_work.tile_levels_filled > 0U);
            assert(minigl_rix_work.texels_resampled == 0U);
            assert(check_resident_tiles(pattern) > 0U);
        } else {
            const uint32_t *pixels = c->color_buffers[c->state.target.back];

            assert(minigl_raster_finish());
            for (uint32_t y = 0; y < 480U; ++y)
                for (uint32_t x = 0; x < 640U; ++x)
                    assert((pixels[y * 640U + x] >> 8) ==
                           ((pixels[0] >> 8) ^ (((x ^ y) & 1U) != 0U ? 0xffffffU : 0U)));
        }
        mw_host_destroy(c);
        minigl_raster_set_rix_platform(NULL);
    }
    printf("PASS: test_npot_checkerboard_one_to_one\n");
}

static void host_store(const volatile uint32_t *field, uint32_t value)
{
    mw_wire_st32((volatile uint32_t *)(void *)field, value);
}

/* A worker held up by a list RasterIX never finishes goes on polling, but the
 * liveness value stands still; it moves again once the list lands. */
static void test_blocked_service_does_not_advance(void)
{
    static uint8_t window[MW_WINDOW_SIZE_Z3];
    volatile ZZ9KMiniGLControlBlockV9 *ctrl =
        (volatile ZZ9KMiniGLControlBlockV9 *)(void *)window;
    MiniGLRixPlatform platform;
    uint32_t owner = 0U, peer = 0U, progress, heartbeat, i;
    uint8_t *packet = window + MW_WINDOW_SLOT0_OFFSET;
    uint8_t *q;

    setup_mock_platform(&s_mock, &platform);
    platform.async_feed = 1U;
    s_mock.complete_submissions = 0;
    minigl_raster_set_rix_platform(&platform);
    assert(mw_service_bind_region(window, sizeof(window)) == 1);
    assert(mw_service_open(WIDTH, HEIGHT, 0U, &owner) == MW_STATUS_OK);
    assert(mw_service_open(WIDTH, HEIGHT, 0U, &peer) == MW_STATUS_OK);

    /* The owner's packet: one triangle for RasterIX. */
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 24U + 8U + 3U * 76U);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, 8U + 3U * 76U);
    mw_put_be32(packet + 24, 4U); /* GL_TRIANGLES */
    mw_put_be32(packet + 28, 3U);
    for (i = 0U, q = packet + 32; i < 3U; ++i, q += 76) {
        static const float xy[3][2] = { { 0.0f, 0.8f }, { -0.8f, -0.8f }, { 0.8f, -0.8f } };
        mw_put_bef(q, xy[i][0]);
        mw_put_bef(q + 4, xy[i][1]);
        mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, 1.0f);
        mw_put_bef(q + 20, 1.0f);
        mw_put_bef(q + 24, 1.0f);
        mw_put_bef(q + 28, 1.0f);
    }
    host_store(&ctrl->op_handle, owner);
    host_store(&ctrl->producer_seq, 1U);
    assert(mw_service_poll() == 1);
    assert(mw_wire_ld32(&ctrl->consumer_seq) == 1U);

    /* The peer's packet waits for that list. */
    packet = window + MW_WINDOW_SLOT0_OFFSET + MW_WINDOW_SLOT_STRIDE_Z3;
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 28U);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_SYNC);
    mw_put_be32(packet + 20, 4U);
    mw_put_be32(packet + 24, 1U);
    host_store(&ctrl->op_handle, peer);
    host_store(&ctrl->producer_seq, 2U);
    (void)mw_service_poll();
    progress = mw_wire_ld32(&ctrl->work_progress);
    heartbeat = mw_wire_ld32(&ctrl->firmware_heartbeat);
    for (i = 0U; i < 1000U; ++i)
        (void)mw_service_poll();
    assert(mw_wire_ld32(&ctrl->consumer_seq) == 1U);
    assert(mw_wire_ld32(&ctrl->firmware_heartbeat) == heartbeat + 1000U);
    assert(mw_wire_ld32(&ctrl->work_progress) == progress);

    /* The list lands. */
    s_mock.complete_submissions = 1;
    for (i = 0U; i < s_mock.submissions && i < 8U; ++i) {
        memcpy(s_mock.packet, s_mock.committed[i],
               s_mock.committed_words[i] * sizeof(s_mock.packet[0]));
        s_mock.packet_words = s_mock.committed_words[i];
        mock_render_packet(&s_mock);
    }
    for (i = 0U; i < 16U && mw_wire_ld32(&ctrl->consumer_seq) != 2U; ++i)
        (void)mw_service_poll();
    assert(mw_wire_ld32(&ctrl->consumer_seq) == 2U);
    assert(mw_wire_ld32(&ctrl->work_progress) != progress);

    assert(mw_service_close(owner) == MW_STATUS_OK);
    assert(mw_service_close(peer) == MW_STATUS_OK);
    mw_service_bind_region(NULL, 0U);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_blocked_service_does_not_advance\n");
}

/* One command that RasterIX renders as many envelopes takes a step for each. */
static void test_each_rasterix_envelope_is_a_step(void)
{
    static uint8_t window[MW_WINDOW_SIZE_Z3];
    volatile ZZ9KMiniGLControlBlockV9 *ctrl =
        (volatile ZZ9KMiniGLControlBlockV9 *)(void *)window;
    enum { TRIANGLES = 200 };
    const uint32_t payload = 8U + TRIANGLES * 3U * 76U;
    MiniGLRixPlatform platform;
    uint32_t handle = 0U, before, i;
    uint8_t *packet = window + MW_WINDOW_SLOT0_OFFSET;
    uint8_t *q;

    setup_mock_platform(&s_mock, &platform);
    minigl_raster_set_rix_platform(&platform);
    assert(mw_service_bind_region(window, sizeof(window)) == 1);
    assert(mw_service_open(WIDTH, HEIGHT, 0U, &handle) == MW_STATUS_OK);

    memset(packet, 0, 16U + 8U + payload + 12U);
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 16U + 8U + payload + 12U);
    mw_put_be32(packet + 12, 2U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, payload);
    mw_put_be32(packet + 24, 4U); /* GL_TRIANGLES */
    mw_put_be32(packet + 28, TRIANGLES * 3U);
    for (i = 0U, q = packet + 32; i < TRIANGLES * 3U; ++i, q += 76) {
        static const float xy[3][2] = { { 0.0f, 0.8f }, { -0.8f, -0.8f }, { 0.8f, -0.8f } };
        mw_put_bef(q, xy[i % 3U][0]);
        mw_put_bef(q + 4, xy[i % 3U][1]);
        mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, 1.0f);
        mw_put_bef(q + 20, 1.0f);
        mw_put_bef(q + 24, 1.0f);
        mw_put_bef(q + 28, 1.0f);
    }
    mw_put_be32(q, MW_SYNC);
    mw_put_be32(q + 4, 4U);
    mw_put_be32(q + 8, 1U);
    before = mw_wire_ld32(&ctrl->work_progress);
    host_store(&ctrl->op_handle, handle);
    host_store(&ctrl->producer_seq, 1U);
    assert(mw_service_poll() == 1);
    assert(mw_wire_ld32(&ctrl->op_status) == MW_STATUS_OK);
    assert(s_mock.submissions >= 8U);
    /* Two commands, the packet and every envelope RasterIX took. */
    assert(mw_wire_ld32(&ctrl->work_progress) - before >= 3U + s_mock.submissions);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    mw_service_bind_region(NULL, 0U);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_each_rasterix_envelope_is_a_step (%u envelopes)\n", s_mock.submissions);
}

/* A finish whose engine wait times out fails its packet, which is how the
 * host learns of it. */
static void test_failed_finish_fails_the_packet(void)
{
    static uint8_t window[MW_WINDOW_SIZE_Z3];
    volatile ZZ9KMiniGLControlBlockV9 *ctrl =
        (volatile ZZ9KMiniGLControlBlockV9 *)(void *)window;
    MiniGLRixPlatform platform;
    uint32_t handle = 0U;
    uint8_t *packet = window + MW_WINDOW_SLOT0_OFFSET;

    setup_mock_platform(&s_mock, &platform);
    s_mock.complete_submissions = 0;
    minigl_raster_set_rix_platform(&platform);
    assert(mw_service_bind_region(window, sizeof(window)) == 1);
    assert(mw_service_open(WIDTH, HEIGHT, 0U, &handle) == MW_STATUS_OK);

    memset(packet, 0, 16U + 32U + 12U);
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 16U + 32U + 12U);
    mw_put_be32(packet + 12, 2U);
    mw_put_be32(packet + 16, MW_CLEAR);
    mw_put_be32(packet + 20, 24U);
    mw_put_be32(packet + 24, 1U); /* colour */
    mw_put_bef(packet + 28, 1.0f);
    mw_put_be32(packet + 48, MW_SYNC);
    mw_put_be32(packet + 52, 4U);
    mw_put_be32(packet + 56, 1U); /* glFinish */
    host_store(&ctrl->op_handle, handle);
    host_store(&ctrl->producer_seq, 1U);
    assert(mw_service_poll() == 1);
    assert(mw_wire_ld32(&ctrl->consumer_seq) == 1U);
    assert(mw_wire_ld32(&ctrl->op_status) == MW_STATUS_FAILED);
    assert(mw_wire_ld32(&ctrl->slot_status[0]) == MW_STATUS_FAILED);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    mw_service_bind_region(NULL, 0U);
    minigl_raster_set_rix_platform(NULL);
    printf("PASS: test_failed_finish_fails_the_packet\n");
}

/* ---- GL_RGB5_A1 is stored as RGBA5551 ---- */

#define A1_SIZE 16U

/* The RasterIX entry of texture `id`: `valid` is 1 for the 2D image, 2 + face
 * for a cube face and MINIGL_RIX_TEXTURE_TILE for a tile. */
static const MiniGLRixTexture *a1_entry(uint32_t id, uint8_t valid)
{
    const MiniGLRixBackend *backend = minigl_raster_test_backend();
    size_t i;

    for (i = 0U; i < MINIGL_RIX_MAX_TEXTURES; ++i)
        if (backend->textures[i].valid == valid && !backend->textures[i].deleted &&
            backend->textures[i].id == id)
            return &backend->textures[i];
    return NULL;
}

static uint16_t a1_page_texel(const MiniGLRixTexture *entry, uint32_t index)
{
    const uint8_t *texel = minigl_raster_test_backend()->platform.texture_memory +
        (size_t)entry->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES + (size_t)index * 2U;

    return (uint16_t)(texel[0] | (texel[1] << 8));
}

/* Free the first allocation, then grow the CPU pool while the second
 * texture still has an update that its next draw must read from the pool. */
static void test_dirty_band_survives_pool_growth(void)
{
    static const struct span_case band = { 0x1907U, 64, 64, 0, 8, 64, 8, 0 };
    MiniGLRixPlatform platform;
    mw_ctx *c = span_context(&platform, 0U);
    uint32_t first = SPAN_TEX + 1U;

    s_span_tex = first;
    span_define(c, band.internal, band.width, band.height);
    s_span_tex = first - 1U;
    span_define(c, band.internal, band.width, band.height);
    mw_put_be32(s_span_packet + 24, first);
    span_submit(c, MW_TEXTURE_DELETE, 4U);
    span_apply(c, &band, 0);
    uint32_t capacity = c->texture_pool_bytes;
    assert(minigl_raster_upload_rgba8(first + 1U, 0, 3072, 2048, NULL, 1));
    assert(c->texture_pool_bytes > capacity);
    span_draw(c);
    assert(minigl_raster_draws_hardware() == 1U);
    const MiniGLRixTexture *entry = a1_entry(SPAN_TEX, 1U);
    assert(entry && a1_page_texel(entry, 8U * 64U) == span_pixel(2, 0, 0));
    assert(span_copy_texel(0, 0) == span_texel(span_pixel(1, 0, 0)));
    span_context_end(c);
    printf("PASS: test_dirty_band_survives_pool_growth\n");
}

/* A partial card write after a wire update must still go directly to the
 * pages, and the draw recorded before either update keeps its old image. */
static void test_card_span_after_dirty_band(void)
{
    static const struct span_case band = { 0x1907U, 64, 64, 0, 8, 64, 8, 0 };
    static const struct span_case patch = { 0x1907U, 64, 64, 4, 12, 8, 8, 0 };
    static const struct span_case whole = { 0x1907U, 64, 64, 0, 0, 64, 64, 0 };
    MiniGLRixPlatform platform;
    mw_ctx *c = span_context(&platform, 0U);

    span_define(c, band.internal, band.width, band.height);
    span_draw(c);
    const MiniGLRixTexture *old = a1_entry(SPAN_TEX, 1U);
    assert(old && old->pin_count);
    span_apply(c, &band, 0);
    span_apply(c, &patch, 1);
    const mw_texture *t = mw_texmgr_peek(&c->texmgr, SPAN_TEX);
    assert(t && t->card_w == patch.w && t->card_h == patch.h);
    memset(s_span_source, 0, sizeof(s_span_source));
    span_draw(c);
    assert(minigl_raster_draws_hardware() == 2U);
    const MiniGLRixTexture *current = a1_entry(SPAN_TEX, 1U);
    assert(current && current != old && old->pin_count);
    t = mw_texmgr_find(&c->texmgr, SPAN_TEX);
    for (unsigned y = 0; y < 64; ++y)
        for (unsigned x = 0; x < 64; ++x) {
            unsigned i = y * 64 + x;
            uint16_t pixel = span_pixel(1, x, y);
            assert(a1_page_texel(old, i) == pixel);
            if (y >= 8 && y < 16)
                pixel = span_pixel(2, x, y - 8);
            if (x >= 4 && x < 12 && y >= 12 && y < 20)
                pixel = span_pixel(2, x - 4, y - 12);
            assert(a1_page_texel(current, i) == pixel);
            assert(t->pixels[0][i] == span_texel(pixel));
            assert(span_copy_texel(x, y) == span_texel(pixel));
        }
    span_context_end(c);

    c = span_context(&platform, 0U);
    span_define(c, band.internal, band.width, band.height);
    s_tex_clean_bytes = 0;
    span_apply(c, &band, 0);
    span_apply(c, &whole, 1);
    span_draw(c);
    assert(s_tex_clean_bytes == 64U * 64U * 2U);
    current = a1_entry(SPAN_TEX, 1U);
    assert(current && a1_page_texel(current, 8U * 64U) == span_pixel(2, 0, 8));
    span_context_end(c);
    printf("PASS: test_card_span_after_dirty_band\n");
}

/* R5 G5 B5 A1 of an RRGGBBAA word; alpha is one from 128 up. */
static uint16_t a1_expect(uint32_t p)
{
    return (uint16_t)(((p >> 27) << 11) | (((p >> 19) & 31U) << 6) |
                      (((p >> 11) & 31U) << 1) | ((p >> 7) & 1U));
}

/* Every level the texture manager holds, in the pages as RGBA5551 and in the
 * CPU renderer's copy with the same 8-bit colour and one bit of alpha. */
static void a1_check_chain(mw_ctx *c, uint32_t name, uint32_t levels)
{
    const mw_texture *t = mw_texmgr_find(&c->texmgr, name);
    const MiniGLRixTexture *entry = a1_entry(name, 1U);
    uint32_t level;

    assert(t != NULL && entry != NULL && entry->format == RIX_TEXTURE_RGBA5551);
    for (level = 0U; level < levels; ++level) {
        uint32_t w = t->widths[level], h = t->heights[level], x, y;
        uint32_t offset = rix_texture_mip_offset(entry->width_log2, entry->height_log2,
                                                 (uint8_t)level);

        assert(t->pixels[level] != NULL && w == A1_SIZE >> level);
        for (y = 0U; y < h; ++y)
            for (x = 0U; x < w; ++x) {
                uint32_t master = t->pixels[level][y * w + x];
                uint32_t copy = 0U;
                uint16_t page = a1_page_texel(entry, offset + y * w + x);

                assert(minigl_raster_test_level_pixel(name, (uint16_t)level, (uint16_t)x,
                                                      (uint16_t)y, &copy));
                if (page != a1_expect(master) ||
                    copy != ((master & 0xffffff00U) | ((master & 0x80U) ? 0xffU : 0U))) {
                    fprintf(stderr, "FAIL level %u (%u,%u): master %08x page %04x copy %08x\n",
                            (unsigned)level, (unsigned)x, (unsigned)y, (unsigned)master,
                            (unsigned)page, (unsigned)copy);
                    assert(0);
                }
            }
    }
}

/* A gradient with cut-out holes: most values are not multiples of 17, and two
 * texels sit on either side of the alpha threshold. */
static void a1_texels(uint8_t *texels, uint32_t size, uint8_t seed)
{
    uint32_t x, y;

    for (y = 0U; y < size; ++y)
        for (x = 0U; x < size; ++x) {
            uint8_t *t = texels + (y * size + x) * 4U;

            t[0] = (uint8_t)(x * 16U + 3U + seed);
            t[1] = (uint8_t)(y * 16U + 9U + seed);
            t[2] = (uint8_t)((x + y) * 8U + seed);
            t[3] = ((x ^ y) & 4U) != 0U ? 0U : 255U;
        }
    texels[7] = 127U;
    texels[11] = 128U;
}

static void test_rgb5_a1_stored_as_rgba5551(void)
{
    static uint8_t texels[A1_SIZE * A1_SIZE * 4U], patch[4U * 4U * 4U];
    mw_ctx *c = wrap_open(0U);
    const MiniGLRixTexture *entry;
    struct wrap_result r;
    uint32_t i;

    /* One 2 KiB page: any second texture evicts the first. */
    s_wrap_platform.texture_bytes = MINIGL_RIX_TEXTURE_PAGE_BYTES;
    minigl_raster_set_rix_platform(&s_wrap_platform);
    a1_texels(texels, A1_SIZE, 0U);
    wire_param(c, 1, 0x8191, 1U); /* GL_GENERATE_MIPMAP */
    wire_image(c, 1, 0, 0x8057, A1_SIZE, A1_SIZE, 0x1908, texels, sizeof(texels));
    a1_check_chain(c, 1U, 5U);
    assert((a1_page_texel(a1_entry(1U, 1U), 1U) & 1U) == 0U);
    assert((a1_page_texel(a1_entry(1U, 1U), 2U) & 1U) == 1U);

    /* A sub-image and the levels regenerated from it. */
    for (i = 0U; i < 16U; ++i) {
        patch[i * 4U] = (uint8_t)(200U + i);
        patch[i * 4U + 1U] = (uint8_t)(100U + i * 5U);
        patch[i * 4U + 2U] = (uint8_t)(i * 13U);
        patch[i * 4U + 3U] = (uint8_t)(i * 17U);
    }
    wire_sub(c, 1, 0, 4, 4, 4, 4, 0x1908U, patch, sizeof(patch));
    a1_check_chain(c, 1U, 5U);

    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "RGB5_A1 draw");
    assert(((r.word[0] >> 12) & 15U) == RIX_TEXTURE_RGBA5551);

    /* Evicted by another texture, then uploaded again from the CPU copy when
     * the name is bound. */
    wire_image(c, 2, 0, 0x1908, A1_SIZE, A1_SIZE, 0x1908, texels, sizeof(texels));
    assert(a1_entry(1U, 1U) == NULL && a1_entry(2U, 1U) != NULL);
    wrap_stage(c, 0, 2, 1, MW_GL_REPLACE);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "RGB5_A1 reloaded");
    assert(((r.word[0] >> 12) & 15U) == RIX_TEXTURE_RGBA5551);
    a1_check_chain(c, 1U, 5U);

    /* Every other internal format keeps its storage: RGBA4444 with mixed
     * alpha, RGB565 when opaque.  RGB5_A1 stays RGBA5551 when opaque. */
    {
        static const struct { uint32_t internal; uint8_t opaque, format; } k[] = {
            { 0x1908U, 0U, RIX_TEXTURE_RGBA4444 }, { 4U, 0U, RIX_TEXTURE_RGBA4444 },
            { 0x8058U, 0U, RIX_TEXTURE_RGBA4444 }, { 0x1908U, 1U, RIX_TEXTURE_RGB565 },
            { 0x8057U, 1U, RIX_TEXTURE_RGBA5551 }, { 0x1907U, 0U, RIX_TEXTURE_RGB565 }
        };
        unsigned n;

        for (n = 0U; n < sizeof(k) / sizeof(k[0]); ++n) {
            a1_texels(texels, A1_SIZE, 0U);
            if (k[n].opaque)
                for (i = 0U; i < A1_SIZE * A1_SIZE; ++i)
                    texels[i * 4U + 3U] = 255U;
            wire_image(c, 3, 0, k[n].internal, A1_SIZE, A1_SIZE, 0x1908, texels,
                       sizeof(texels));
            entry = a1_entry(3U, 1U);
            assert(entry != NULL);
            if (entry->format != k[n].format) {
                fprintf(stderr, "FAIL internal %04x opaque %u: format %u\n",
                        (unsigned)k[n].internal, (unsigned)k[n].opaque,
                        (unsigned)entry->format);
                assert(0);
            }
        }
    }
    wrap_close(c);
    printf("PASS: test_rgb5_a1_stored_as_rgba5551\n");
}

/* Cube faces, glCopyTexImage2D, a reduced image and the tiles of a large one. */
static void test_rgb5_a1_other_uploads(void)
{
    static uint8_t texels[512U * 4U * 4U];
    uint8_t clear[24] = { 0 };
    mw_ctx *c = wrap_open(0U);
    const MiniGLRixTexture *entry;
    struct wrap_result r;
    uint32_t i, bytes;
    uint8_t face;

    cube_upload_size(c, 1, 8U, 0x8057U);
    for (face = 0U; face < 6U; ++face) {
        entry = a1_entry(1U, (uint8_t)(2U + face));
        assert(entry != NULL && entry->format == RIX_TEXTURE_RGBA5551);
        /* cube_upload_size's first texel is (3, 10, 17, 255). */
        assert(a1_page_texel(entry, 0U) == a1_expect(0x030a11ffU));
    }

    mw_put_be32(clear, 1U);
    mw_put_bef(clear + 4, 1.0f);
    mw_put_bef(clear + 16, 1.0f);
    assert(submit_single_command(c, MW_CLEAR, clear, sizeof(clear)) == MW_STATUS_OK);
    bytes = wire_begin(MW_TEXTURE_COPY, 40U);
    mw_put_be32(s_wire + 24, 2U);
    mw_put_be32(s_wire + 32, 0x8057U);
    mw_put_be32(s_wire + 52, 8U);
    mw_put_be32(s_wire + 56, 8U);
    mw_put_be32(s_wire + 60, 1U);
    assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
    entry = a1_entry(2U, 1U);
    assert(entry != NULL && entry->format == RIX_TEXTURE_RGBA5551);

    /* A uniform colour, so that every resampled or tiled texel is the same. */
    for (i = 0U; i < 512U * 4U; ++i) {
        texels[i * 4U] = 19U;
        texels[i * 4U + 1U] = 9U;
        texels[i * 4U + 2U] = 200U;
        texels[i * 4U + 3U] = 255U;
    }
    wire_image(c, 3, 0, 0x8057, 24U, 24U, 0x1908, texels, 24U * 24U * 4U);
    entry = a1_entry(3U, 1U);
    assert(entry != NULL && entry->width == 32U && entry->format == RIX_TEXTURE_RGBA5551 &&
           a1_page_texel(entry, 0U) == a1_expect(0x1309c8ffU));

    wire_image(c, 4, 0, 0x8057, 512U, 4U, 0x1908, texels, 512U * 4U * 4U);
    wrap_params(c, 4, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    wrap_stage(c, 0, 4, 1, MW_GL_REPLACE);
    (void)wrap_run(c);
    entry = a1_entry(4U, MINIGL_RIX_TEXTURE_TILE);
    assert(entry != NULL && entry->format == RIX_TEXTURE_RGBA5551 &&
           a1_page_texel(entry, 0U) == a1_expect(0x1309c8ffU));
    wrap_close(c);

    /* GL_COMBINE stays on RasterIX when the stored texels lose nothing: each
     * channel is what the unpacker makes of five bits, and the alpha between
     * 0 and 255 was dropped from the CPU copy too. */
    c = wrap_open(0U);
    for (i = 0U; i < 16U; ++i) {
        uint32_t v = i * 2U + 1U;

        texels[i * 4U] = texels[i * 4U + 1U] = texels[i * 4U + 2U] =
            (uint8_t)((v << 3) | ((v >> 1) & 7U));
        texels[i * 4U + 3U] = (uint8_t)(i * 17U);
    }
    wire_image(c, 1, 0, 0x8057, 4U, 4U, 0x1908, texels, 64U);
    wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    wrap_stage(c, 0, 1, 1, MW_GL_COMBINE);
    wrap_combine_texture(c);
    r = wrap_run(c);
    wrap_expect_hardware(&r, "combine, exact in RGBA5551");
    texels[0] = 4U; /* five bits give 0 or 8 */
    wire_image(c, 1, 0, 0x8057, 4U, 4U, 0x1908, texels, 64U);
    r = wrap_run(c);
    wrap_expect_cpu(&r, "combine, lossy in RGBA5551");
    wrap_close(c);
    printf("PASS: test_rgb5_a1_other_uploads\n");
}

/* A solid square level of alpha `alpha`, of a 2D texture or a cube face. */
static void a1_level(mw_ctx *c, uint32_t name, int face, uint32_t level, uint32_t internal,
                     uint32_t side, uint8_t alpha)
{
    uint8_t texels[2 * 2 * 4];
    uint32_t i, data = side * side * 4U, bytes;

    for (i = 0U; i < side * side; ++i) {
        texels[i * 4U] = 19U;
        texels[i * 4U + 1U] = 9U;
        texels[i * 4U + 2U] = 200U;
        texels[i * 4U + 3U] = alpha;
    }
    if (face < 0) {
        wire_image(c, name, level, internal, side, side, 0x1908, texels, data);
        return;
    }
    bytes = wire_begin(MW_TEXTURE_CUBE_IMAGE_RAW, 60U + data);
    mw_put_be32(s_wire + 24, name);
    mw_put_be32(s_wire + 28, (uint32_t)face);
    mw_put_be32(s_wire + 32, level);
    mw_put_be32(s_wire + 36, internal);
    mw_put_be32(s_wire + 40, side);
    mw_put_be32(s_wire + 44, side);
    mw_put_be32(s_wire + 48, 0x1908U);
    mw_put_be32(s_wire + 52, 0x1401U);
    mw_put_be32(s_wire + 56, 1U);
    mw_put_be32(s_wire + 80, data);
    memcpy(s_wire + 84, texels, data);
    assert(mw_host_submit(c, s_wire, bytes) == MW_STATUS_OK);
}

/* RasterIX holds every level in the format chosen for level 0.  A draw that
 * can sample a level of the other alpha depth goes to the CPU. */
static void test_rgb5_a1_mixed_levels(void)
{
    static const struct {
        const char *what;
        uint32_t level0, level1, base_level, min_filter;
        uint8_t hardware;
    } k[] = {
        { "RGBA base level under RGB5_A1", 0x8057U, 0x1908U, 1U, 0x2600U, 0U },
        { "RGB5_A1 base level under RGBA", 0x1908U, 0x8057U, 1U, 0x2600U, 0U },
        { "RGBA level of an RGB5_A1 chain", 0x8057U, 0x1908U, 0U, 0x2700U, 0U },
        { "RGB5_A1 level of an RGBA chain", 0x1908U, 0x8057U, 0U, 0x2700U, 0U },
        { "RGB5_A1 base level 1", 0x8057U, 0x8057U, 1U, 0x2600U, 1U },
        { "RGB5_A1 chain", 0x8057U, 0x8057U, 0U, 0x2700U, 1U },
        { "unsampled RGBA level", 0x8057U, 0x1908U, 0U, 0x2600U, 1U },
        { "RGBA8 base level under RGBA", 0x1908U, 0x8058U, 1U, 0x2600U, 1U },
    };
    static const uint32_t caps[2] = { RIX_DRV_TEXTURE_CAP_LOD, 0U };
    unsigned cap, n;

    for (cap = 0U; cap < 2U; ++cap) {
        for (n = 0U; n < sizeof(k) / sizeof(k[0]); ++n) {
            mw_ctx *c;
            struct wrap_result r;

            /* A base level above 0 needs the LOD registers. */
            if (caps[cap] == 0U && k[n].base_level != 0U)
                continue;
            c = wrap_open(caps[cap]);
            /* Not opaque: RGBA would be stored as RGB565. */
            a1_level(c, 1, -1, 0U, k[n].level0, 2U, 136U);
            a1_level(c, 1, -1, 1U, k[n].level1, 1U, 100U);
            wire_param(c, 1, 0x2801U, k[n].min_filter);
            wire_param(c, 1, 0x2800U, 0x2600U);
            wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, k[n].base_level);
            wrap_alpha_test(c);
            wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
            r = wrap_run(c);
            if (r.hardware != k[n].hardware || r.software != (k[n].hardware ? 0U : 1U)) {
                fprintf(stderr, "FAIL %s, cap %u: hw=%u sw=%u reason=%u\n", k[n].what,
                        (unsigned)caps[cap], r.hardware, r.software, (unsigned)r.reason);
                assert(0);
            }
            wrap_close(c);
        }
    }

    /* The same for the faces of a cube map. */
    for (n = 0U; n < 3U; ++n) {
        static const uint32_t level0[3] = { 0x8057U, 0x1908U, 0x8057U };
        static const uint32_t level1[3] = { 0x1908U, 0x8057U, 0x8057U };
        static const float dir[3][3] = { { 1, 0, 0 }, { 1, 0, 0 }, { 1, 0, 0 } };
        mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_LOD);
        struct wrap_result r;
        int face;

        for (face = 0; face < 6; ++face) {
            a1_level(c, 1, face, 0U, level0[n], 2U, 136U);
            a1_level(c, 1, face, 1U, level1[n], 1U, 100U);
        }
        wrap_params(c, 1, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wire_param(c, 1, MW_GL_TEXTURE_BASE_LEVEL, 1U);
        wrap_stage(c, 0, 1, 2, MW_GL_REPLACE);
        r = cube_run_dirs(c, dir);
        if (r.hardware != (n == 2U ? 1U : 0U) || r.software != (n == 2U ? 0U : 1U)) {
            fprintf(stderr, "FAIL cube %u: hw=%u sw=%u reason=%u\n", n, r.hardware, r.software,
                    (unsigned)r.reason);
            assert(0);
        }
        wrap_close(c);
    }
    printf("PASS: test_rgb5_a1_mixed_levels\n");
}

/* A GL_RGB5_A1 texture as the colour buffer: what is rendered into it holds
 * one bit of alpha and five of colour, read back and sampled. */
static void test_rgb5_a1_framebuffer(void)
{
    static const struct {
        float red, green, alpha;
        uint8_t stored_alpha, hardware;
    } k[] = {
        { 1.0f, 0.0f, 100.0f / 255.0f, 0U, 1U },
        { 1.0f, 0.0f, 200.0f / 255.0f, 255U, 1U },
        /* What the card renders here is no RGBA5551 unpacker value. */
        { 200.0f / 255.0f, 100.0f / 255.0f, 1.0f, 255U, 0U },
    };
    static uint8_t texels[4 * 4 * 4], read[4 * 4 * 4];
    mw_ctx *c = wrap_open(RIX_DRV_TEXTURE_CAP_WRAP | RIX_DRV_TEXTURE_CAP_LOD);
    unsigned n;

    wire_image(c, 1, 0, 0x8057, 4U, 4U, 0x1908, texels, sizeof(texels));
    wrap_params(c, 1, 0x2600U, MW_GL_CLAMP, MW_GL_CLAMP);
    wrap_stage(c, 0, 1, 1, MW_GL_REPLACE);
    for (n = 0U; n < sizeof(k) / sizeof(k[0]); ++n) {
        uint8_t target[28] = { 0 }, window[28] = { 0 }, clear[24] = { 0 };
        const MiniGLRixTexture *entry;
        const mw_texture *t;
        struct wrap_result r;

        mw_put_be32(target, 1U);
        mw_put_be32(target + 4, 1U);
        mw_put_be32(target + 20, 4U);
        mw_put_be32(target + 24, 4U);
        assert(submit_single_command(c, MW_FRAMEBUFFER, target, sizeof(target)) == MW_STATUS_OK);
        mw_put_be32(clear, 1U);
        mw_put_bef(clear + 4, k[n].red);
        mw_put_bef(clear + 8, k[n].green);
        mw_put_bef(clear + 12, 1.0f);
        mw_put_bef(clear + 16, k[n].alpha);
        assert(submit_single_command(c, MW_CLEAR, clear, sizeof(clear)) == MW_STATUS_OK);
        span_read_pixels(c, read, 4U, 4U);
        assert(read[3] == k[n].stored_alpha && read[2] == 255U);
        assert(submit_single_command(c, MW_FRAMEBUFFER, window, sizeof(window)) == MW_STATUS_OK);
        r = wrap_run(c);
        assert(r.hardware == k[n].hardware && r.software == (k[n].hardware ? 0U : 1U));
        assert(k[n].hardware || r.reason == ZZ9K_MGL_FALLBACK_FRAMEBUFFER_TEXTURE);
        t = mw_texmgr_find(&c->texmgr, 1U);
        entry = a1_entry(1U, 1U);
        assert(t != NULL && entry != NULL && entry->format == RIX_TEXTURE_RGBA5551);
        assert((t->pixels[0][0] & 0xffU) == k[n].stored_alpha);
        assert(a1_page_texel(entry, 0U) == a1_expect(t->pixels[0][0]));
    }
    wrap_close(c);
    printf("PASS: test_rgb5_a1_framebuffer\n");
}

/* A span from card memory into an RGB5_A1 texture is no RGB565 copy into the
 * pages: it takes the ordinary sub-image path. */
static void test_rgb5_a1_card_span(void)
{
    static const struct span_case whole = { 0x8057U, 64, 64, 0, 0, 64, 64, 0 };
    MiniGLRixPlatform platform;
    mw_ctx *c = span_context(&platform, 0U);
    const MiniGLRixTexture *entry;
    uint32_t x, y;

    span_define(c, 0x8057U, 64U, 64U);
    span_apply(c, &whole, 1);
    /* The caller can already reuse the buffer, even before the draw. */
    memset(s_span_source, 0, sizeof(s_span_source));
    span_draw(c);
    assert(minigl_raster_draws_hardware() == 1U);
    entry = a1_entry(SPAN_TEX, 1U);
    assert(entry != NULL && entry->format == RIX_TEXTURE_RGBA5551);
    for (y = 0U; y < 64U; ++y)
        for (x = 0U; x < 64U; ++x) {
            const uint32_t texel = span_texel(span_pixel(2U, x, y));

            assert(a1_page_texel(entry, y * 64U + x) == a1_expect(texel));
            assert(span_copy_texel((uint16_t)x, (uint16_t)y) == texel);
        }
    span_context_end(c);
    printf("PASS: test_rgb5_a1_card_span\n");
}

/* Colour-index data defined as GL_RGB5_A1: a new palette expands into the
 * same RGBA5551 pages. */
static void test_rgb5_a1_palette(void)
{
    static const uint8_t palettes[2][16] = {
        { 19, 9, 200, 100, 255, 0, 0, 200, 0, 255, 0, 127, 80, 160, 240, 128 },
        { 80, 160, 240, 255, 19, 9, 200, 0, 255, 255, 0, 129, 0, 0, 255, 1 },
    };
    uint8_t indices[16];
    mw_ctx *c = wrap_open(0U);
    unsigned n, i;

    for (i = 0U; i < 16U; ++i)
        indices[i] = (uint8_t)(i & 3U);
    for (n = 0U; n < 2U; ++n) {
        const MiniGLRixTexture *entry;

        wire_color_table(c, palettes[n], 4U);
        if (n == 0U)
            wire_image(c, 1, 0, 0x8057, 4U, 4U, 0x1900, indices, sizeof(indices));
        entry = a1_entry(1U, 1U);
        assert(entry != NULL && entry->format == RIX_TEXTURE_RGBA5551);
        for (i = 0U; i < 16U; ++i) {
            const uint8_t *q = palettes[n] + (i & 3U) * 4U;
            const uint32_t texel = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16) |
                                   ((uint32_t)q[2] << 8) | q[3];

            assert(a1_page_texel(entry, i) == a1_expect(texel));
        }
    }
    wrap_close(c);
    printf("PASS: test_rgb5_a1_palette\n");
}

/* A sub-image of a cube face, and images with holes that are stored reduced
 * or drawn from tiles. */
static void test_rgb5_a1_cube_sub_and_resampled_alpha(void)
{
    static const uint8_t patch[8] = { 19, 9, 200, 100, 19, 9, 200, 200 };
    static uint8_t texels[512U * 4U * 4U];
    mw_ctx *c = wrap_open(0U);
    const MiniGLRixTexture *entry;
    uint32_t i, copy = 0U;
    uint8_t face;

    cube_upload_size(c, 1, 8U, 0x8057U);
    for (face = 0U; face < 3U; face += 2U) {
        wire_cube_sub(c, 1, face, 0U, 0U, 0U, 2U, 1U, patch, sizeof(patch));
        entry = a1_entry(1U, (uint8_t)(2U + face));
        assert(entry != NULL && entry->format == RIX_TEXTURE_RGBA5551);
        assert(a1_page_texel(entry, 0U) == a1_expect(0x1309c864U));
        assert(a1_page_texel(entry, 1U) == a1_expect(0x1309c8c8U));
    }
    /* Face 0 is the one the test reads the CPU copy of. */
    assert(minigl_raster_test_level_pixel(1U, 0U, 0U, 0U, &copy) && copy == 0x1309c800U);
    assert(minigl_raster_test_level_pixel(1U, 0U, 1U, 0U, &copy) && copy == 0x1309c8ffU);

    /* 24x24, the left half a hole, is stored 32x32. */
    for (i = 0U; i < 24U * 24U; ++i) {
        texels[i * 4U] = 19U;
        texels[i * 4U + 1U] = 9U;
        texels[i * 4U + 2U] = 200U;
        texels[i * 4U + 3U] = i % 24U < 12U ? 0U : 255U;
    }
    wire_image(c, 2, 0, 0x8057, 24U, 24U, 0x1908, texels, 24U * 24U * 4U);
    entry = a1_entry(2U, 1U);
    assert(entry != NULL && entry->width == 32U && entry->format == RIX_TEXTURE_RGBA5551);
    assert((a1_page_texel(entry, 0U) & 1U) == 0U && (a1_page_texel(entry, 31U) & 1U) == 1U);
    /* The reduced image catches up with an update when a draw reads it. */
    for (i = 0U; i < 4U * 4U; ++i)
        texels[i * 4U + 3U] = 200U;
    wire_sub(c, 2, 0, 0, 0, 4, 4, 0x1908U, texels, 4U * 4U * 4U);
    wrap_params(c, 2, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
    wrap_stage(c, 0, 2, 1, MW_GL_REPLACE);
    (void)wrap_run(c);
    entry = a1_entry(2U, 1U);
    assert(entry != NULL && (a1_page_texel(entry, 0U) & 1U) == 1U);

    for (i = 0U; i < 2U; ++i) {
        const uint8_t alpha = i == 0U ? 100U : 200U;
        const uint32_t name = 3U + i;
        uint32_t x;

        for (x = 0U; x < 512U * 4U; ++x) {
            texels[x * 4U] = 19U;
            texels[x * 4U + 1U] = 9U;
            texels[x * 4U + 2U] = 200U;
            texels[x * 4U + 3U] = alpha;
        }
        wire_image(c, name, 0, 0x8057, 512U, 4U, 0x1908, texels, 512U * 4U * 4U);
        wrap_params(c, name, 0x2600U, MW_GL_REPEAT, MW_GL_REPEAT);
        wrap_stage(c, 0, name, 1, MW_GL_REPLACE);
        (void)wrap_run(c);
        entry = a1_entry(name, MINIGL_RIX_TEXTURE_TILE);
        assert(entry != NULL && entry->format == RIX_TEXTURE_RGBA5551 &&
               a1_page_texel(entry, 0U) == a1_expect(0x1309c800U | alpha));
    }
    wrap_close(c);
    printf("PASS: test_rgb5_a1_cube_sub_and_resampled_alpha\n");
}

int main(void)
{
    g_rix_test_log = test_log_wrapper;
    printf("Starting Wire-v9 RasterIX Mapper Tests...\n");
    test_platform_probe_guard();
    test_blocked_service_does_not_advance();
    test_each_rasterix_envelope_is_a_step();
    test_failed_finish_fails_the_packet();
    test_card_texture_span_rasterix_copy();
    test_texture_update_sends_no_unchanged_mips();
    test_update_work_follows_rectangle();
    test_large_texture_update_work();
    test_many_updates_then_one_draw();
    test_npot_generated_chain_updates();
    test_npot_checkerboard_one_to_one();
    test_eval_fallback_is_silent();
    test_fifo_depth_packet_boundaries();
    test_state_mapper_fallback_rules();
    test_texture_env_modes();
    test_second_pass_descriptor_derivation();
    test_wire_v9_draw_routing_and_fallback();
    test_wire_v9_fog_follows_projection();
    test_gl13_state_routes_to_cpu();
    test_feature_state_routes_to_cpu();
    test_fail_stop_preserves_cpu_stencil();
    test_gl13_combine_routing();
    test_gl13_combine_precision();
    test_cpu_present_orientation();
    test_rasterix_rgb565_present_orientation();
    test_rasterix_rgb565_span_presentation();
    test_rasterix_rgb565_present_formats();
    test_second_context_keeps_first_frame();
    test_points_render_on_rasterix();
    test_lines_render_on_rasterix();
    test_closing_nonowning_context_retires_its_target();
    test_triangles_sample_pixel_centres();
    test_backend_disable_cpu_rerender_present();
    test_wire_cpu_handoffs();
    test_cpu_handoff_after_recorded_clear();
    test_queued_present_preserves_incoming_format();
    test_cpu_frames_preserve_recycled_gpu_target_format();
    test_watertight_tessellation();
    test_direct_p96_target_rotation();
    test_rasterix_z16_depth_readback();
    test_context_texture_restore();
    test_rasterix_large_texture_coords();
    test_sub_image_mips_incremental_vs_full();
    test_rasterix_wrap_texture_word();
    test_rasterix_wrap_mixed_axes();
    test_rasterix_border_class_and_format();
    test_rasterix_border_color();
    test_rasterix_framebuffer_texture_precision();
    test_rasterix_intensity_from_luminance_source();
    test_rasterix_wrap_capability_keeps_lod_and_cube_on_cpu();
    test_rasterix_wrap_resampled_base_stays_on_cpu();
    test_rasterix_wrap_lightmap_second_pass();
    test_rasterix_wrap_packed_draw();
    test_rasterix_lod_register_words();
    test_rasterix_lod_follows_parameter_changes();
    test_rasterix_wrap_returns_to_repeat();
    test_rasterix_lod_without_capability();
    test_rasterix_lod_cpu_cases();
    test_rasterix_lod_incomplete_chain();
    test_rasterix_lod_combine();
    test_rasterix_trilinear_routing();
    test_rasterix_lod_lightmap_second_pass();
    test_rasterix_lod_packed_draw();
    test_rasterix_wrap_large_coordinates();
    test_rasterix_wrap_large_coordinates_second_pass();
    test_rasterix_repeat_span_stays_in_range();
    test_rasterix_lod_level_redefinition();
    test_rasterix_wrap_incomplete_chain();
    test_rasterix_lod_alpha_loss_in_selected_level();
    test_rasterix_background_preserves_depth();
    test_rasterix_secondary_two_passes();
    test_rasterix_secondary_single_colour_is_one_pass();
    test_rasterix_secondary_textured_and_combine();
    test_rasterix_secondary_back_face();
    test_rasterix_secondary_shade_model();
    test_rasterix_secondary_flat_line();
    test_rasterix_flat_shading_primitives();
    test_rasterix_flat_shading_clipped();
    test_wire_v9_packed_indexed_geometry();
    test_rasterix_flat_shading_clipped_lowered();
    test_rasterix_flat_shading_lightmap();
    test_rasterix_replace_alpha_follows_texture_class();
    test_rasterix_classic_env_follows_alpha_and_luminance();
    test_rasterix_replace_alpha_two_pass();
    test_rasterix_secondary_clipped_triangle();
    test_rasterix_secondary_point();
    test_rasterix_secondary_cpu_cases();
    test_rasterix_secondary_command_budget();
    test_rasterix_blend_equations();
    test_rasterix_color_mask();
    test_rasterix_combine_extension();
    test_rasterix_cube_faces();
    test_rasterix_cube_review_findings();
    test_texel_la88();
    test_rasterix_gl13_conformance_replay();
    test_card_span_cleans_pages_in_one_range();
    test_dirty_texture_bands();
    test_card_span_after_dirty_band();
    test_dirty_band_survives_pool_growth();
    test_card_span_writes_pages_first();
    test_card_span_copies_follow_the_pages();
    test_card_span_survives_losing_the_pages();
    test_card_span_default_texture();
    test_card_span_keeps_higher_levels();
    test_card_span_rebuilds_against_its_context();
    test_rasterix_game_nearest_fog();
    test_rgb5_a1_stored_as_rgba5551();
    test_rgb5_a1_other_uploads();
    test_rgb5_a1_mixed_levels();
    test_rgb5_a1_framebuffer();
    test_rgb5_a1_card_span();
    test_rgb5_a1_palette();
    test_rgb5_a1_cube_sub_and_resampled_alpha();
    printf("ALL Wire-v9 RasterIX Mapper Tests PASSED!\n");
    return 0;
}
