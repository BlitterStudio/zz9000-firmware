/*
 * Wire-v9 RasterIX Scene Capture Tool.
 * Captures RasterIX command streams (commands.hex) and DDR textures (ddr.hex)
 * from wire-v9 streams, and writes CPU reference frames (cpu.ppm).  With
 * --compose it finishes the mixed GLQuake-like frame from an EF replay.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>

#include "mw_ctx.h"
#include "mw_host.h"
#include "mw_types.h"
#include "minigl_raster.h"
#include "minigl_rix_backend.h"
#include "rix_cmd.h"

#define WIDTH 640U
#define HEIGHT 480U
#define COMMAND_BYTES MINIGL_RIX_COMMAND_BYTES
#define TEXTURE_BYTES MINIGL_RIX_TEXTURE_POOL_BYTES
#define CAPTURE_COMMAND_ADDRESS 0x00100000U
#define CAPTURE_WHITE_ADDRESS   0x00300000U
#define CAPTURE_TEXTURE_ADDRESS 0x00380000U
/*
 * The host service renders through ordinary heap pointers, unlike ARM where
 * these are physical card-pool addresses.  The xsim harness maps these stable
 * physical targets to compact backing arrays when it replays a capture.
 */
#define CAPTURE_COLOR_ADDRESS   0x07820000U
#define CAPTURE_DEPTH_ADDRESS   0x07b20000U

/* The most words a captured FIFO packet can hold.  Only lod_levels is
 * captured with more than RIX_DRV_FIFO_PACKET_WORDS. */
#define CAPTURE_PACKET_WORDS_MAX 1024U

struct capture_model {
    uint32_t csr[32];
    uint32_t fifo[6];
    uint32_t packet[CAPTURE_PACKET_WORDS_MAX + 2U];
    unsigned packet_limit;   /* words of the FIFO vacancy the driver is told: header and payload */
    unsigned packet_words;
    uint32_t color_address;
    uint16_t clear_color;
    uint8_t *command[MINIGL_RIX_COMMAND_BUFFERS];
    uintptr_t command_address[MINIGL_RIX_COMMAND_BUFFERS];
    uint8_t *white;
    uintptr_t white_address;
    uint8_t *texture;
    uintptr_t texture_address;
    uint8_t *submitted;
    size_t submitted_bytes;
    size_t submitted_capacity;
    unsigned submitted_count;
    /* Optional EF replay result written into the target as the hardware's
     * output when a packet draws to it (compose mode only). */
    const uint16_t *replay_color;
    const uint16_t *replay_depth;
    mw_ctx *replay_context;
    unsigned replayed;
};


static uint32_t csr_read(void *context, uint32_t offset)
{
    struct capture_model *model = (struct capture_model *)context;
    return model->csr[offset / 4U];
}

static void csr_write(void *context, uint32_t offset, uint32_t value)
{
    struct capture_model *model = (struct capture_model *)context;
    model->csr[offset / 4U] = value;
}

static uint16_t fence_color(uint32_t rgba)
{
    return (uint16_t)(((rgba >> 27U) << 11U) |
                      ((rgba >> 18U) << 5U) | (rgba >> 11U));
}

static int is_fence_address(const struct capture_model *model, uint32_t address)
{
    unsigned buffer;

    for (buffer = 0U; buffer < MINIGL_RIX_COMMAND_BUFFERS; ++buffer)
        if (address == (uint32_t)(model->command_address[buffer] + COMMAND_BYTES -
                                  MINIGL_RIX_TEXTURE_PAGE_BYTES))
            return 1;
    return 0;
}

static void render_packet(struct capture_model *model)
{
    unsigned index = 2U;
    unsigned parser_words;
    int target_drawn = 0;

    assert(model->packet_words >= 2U);
    parser_words = (model->packet[0] & 0x0fffffffU) / sizeof(uint32_t);
    assert(parser_words + 2U == model->packet_words);
    while (index < model->packet_words) {
        uint32_t command = model->packet[index];
        uint32_t kind = command & 0xf0000000U;

        if (kind == RIX_OP_RENDER_CONFIG) {
            assert(index + 1U < model->packet_words);
            if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_COLOR_BUFFER_ADDR))
                model->color_address = model->packet[index + 1U];
            else if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_CLEAR_COLOR))
                model->clear_color = fence_color(model->packet[index + 1U]);
            index += 2U;
        } else if (kind == RIX_OP_FRAMEBUFFER) {
            if ((command & 0xffU) == (RIX_FRAMEBUFFER_MEMSET |
                                      RIX_FRAMEBUFFER_COLOR) &&
                ((command >> 8U) & 0xfffffU) == 1U) {
                unsigned buffer;
                for (buffer = 0U; buffer < MINIGL_RIX_COMMAND_BUFFERS; ++buffer) {
                    if (model->color_address == model->command_address[buffer] +
                                                COMMAND_BYTES -
                                                MINIGL_RIX_TEXTURE_PAGE_BYTES) {
                        *(uint16_t *)(model->command[buffer] + COMMAND_BYTES -
                                      MINIGL_RIX_TEXTURE_PAGE_BYTES) =
                            model->clear_color;
                        break;
                    }
                }
            }
            ++index;
        } else if (kind == RIX_OP_TRIANGLE_STREAM) {
            unsigned words = (command & 0x3ffU) / sizeof(uint32_t);
            assert((command & 3U) == 0U && index + 1U + words <= model->packet_words);
            if (!is_fence_address(model, model->color_address))
                target_drawn = 1;
            index += 1U + words;
        } else if (kind == RIX_OP_TEXTURE_STREAM) {
            unsigned pages = command & 0x7ffffU;
            assert(index + 1U + pages <= model->packet_words);
            index += 1U + pages;
        } else if (kind == RIX_OP_FOG_LUT_STREAM) {
            unsigned words = (command & 0xffffU) / sizeof(uint32_t);
            assert((command & 3U) == 0U && index + 1U + words <= model->packet_words);
            index += 1U + words;
        } else {
            assert(!"unknown RasterIX parser command");
        }
    }
    if (target_drawn && model->replay_color != NULL) {
        uint16_t *color = (uint16_t *)(uintptr_t)minigl_raster_color_buffer();

        assert(model->replay_context != NULL && model->replayed == 0U);
        memcpy(color, model->replay_color, WIDTH * HEIGHT * sizeof(*color));
        memcpy(model->replay_context->depth_buffer, model->replay_depth,
               WIDTH * HEIGHT * sizeof(*model->replay_depth));
        ++model->replayed;
    }
}

static void append_packet(struct capture_model *model)
{
    unsigned index;
    size_t bytes = (size_t)model->packet_words * sizeof(model->packet[0]);

    assert(model->packet_words >= 2U);
    assert(model->packet[0] == (0x90000000U |
                                ((model->packet_words - 2U) * sizeof(uint32_t))));
    assert(model->packet[1] == 0U);
    assert(model->submitted_bytes + bytes <= model->submitted_capacity);
    for (index = 0U; index < model->packet_words; ++index) {
        uint32_t word = model->packet[index];
        uint8_t *destination = model->submitted + model->submitted_bytes +
                               (size_t)index * sizeof(word);

        destination[0] = (uint8_t)word;
        destination[1] = (uint8_t)(word >> 8U);
        destination[2] = (uint8_t)(word >> 16U);
        destination[3] = (uint8_t)(word >> 24U);
    }
    model->submitted_bytes += bytes;
    ++model->submitted_count;
}

static uint32_t fifo_read(void *context, uint32_t offset)
{
    struct capture_model *model = (struct capture_model *)context;
    return model->fifo[offset / 4U];
}

static void fifo_write(void *context, uint32_t offset, uint32_t value)
{
    struct capture_model *model = (struct capture_model *)context;

    if (offset != RIX_DRV_FIFO_TDFD)
        model->fifo[offset / 4U] = value;
    if (offset == RIX_DRV_FIFO_TDFR) {
        model->packet_words = 0U;
    } else if (offset == RIX_DRV_FIFO_TDFD) {
        assert(model->packet_words < model->packet_limit);
        model->packet[model->packet_words++] = value;
    } else if (offset == RIX_DRV_FIFO_TLF) {
        assert(value == model->packet_words * sizeof(model->packet[0]));
        render_packet(model);
        append_packet(model);
        model->packet_words = 0U;
    }
}

static void cache_noop(void *ctx, uintptr_t addr, size_t bytes) { (void)ctx; (void)addr; (void)bytes; }

static void capture_model_init(struct capture_model *model)
{
    unsigned index;
    memset(model, 0, sizeof(*model));
    model->csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model->csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model->packet_limit = RIX_DRV_FIFO_PACKET_WORDS + 2U;
    model->fifo[RIX_DRV_FIFO_TDFV / 4U] = model->packet_limit;
    for (index = 0U; index < MINIGL_RIX_COMMAND_BUFFERS; ++index) {
        model->command[index] = (uint8_t *)calloc(1U, COMMAND_BYTES);
        assert(model->command[index] != NULL);
        model->command_address[index] = CAPTURE_COMMAND_ADDRESS + (uintptr_t)index * COMMAND_BYTES;
    }
    model->white = (uint8_t *)calloc(1U, MINIGL_RIX_WHITE_TEXTURE_BYTES);
    model->texture = (uint8_t *)calloc(1U, TEXTURE_BYTES);
    model->submitted_capacity = 32U * COMMAND_BYTES;
    model->submitted = (uint8_t *)calloc(1U, model->submitted_capacity);
    assert(model->white && model->texture && model->submitted);
    model->white_address = CAPTURE_WHITE_ADDRESS;
    model->texture_address = CAPTURE_TEXTURE_ADDRESS;
}

static void capture_model_destroy(struct capture_model *model)
{
    unsigned index;
    for (index = 0U; index < MINIGL_RIX_COMMAND_BUFFERS; ++index)
        free(model->command[index]);
    free(model->white);
    free(model->texture);
    free(model->submitted);
}

static void configure_capture_platform(struct capture_model *model)
{
    MiniGLRixPlatform platform;
    memset(&platform, 0, sizeof(platform));
    platform.context = model;
    platform.csr_read = csr_read;
    platform.csr_write = csr_write;
    platform.fifo_read = fifo_read;
    platform.fifo_write = fifo_write;
    platform.cache_clean = cache_noop;
    platform.cache_invalidate = cache_noop;
    platform.command_buffer[0] = model->command[0];
    platform.command_buffer[1] = model->command[1];
    platform.command_address[0] = model->command_address[0];
    platform.command_address[1] = model->command_address[1];
    platform.command_capacity = COMMAND_BYTES;
    platform.white_texture = model->white;
    platform.white_texture_address = model->white_address;
    platform.white_texture_bytes = MINIGL_RIX_WHITE_TEXTURE_BYTES;
    platform.texture_memory = model->texture;
    platform.texture_address = model->texture_address;
    platform.texture_bytes = TEXTURE_BYTES;
    minigl_raster_set_rix_platform(&platform);
}

static uint32_t read_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8U) |
           ((uint32_t)bytes[2] << 16U) | ((uint32_t)bytes[3] << 24U);
}

static void write_le32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8U);
    bytes[2] = (uint8_t)(value >> 16U);
    bytes[3] = (uint8_t)(value >> 24U);
}

static int relocate_address(uint32_t address, const uint32_t *sources,
                            size_t count, uint32_t bytes, uint32_t target,
                            uint32_t *relocated)
{
    size_t index;

    for (index = 0U; index < count; ++index) {
        uint32_t offset = address - sources[index];

        if (offset < bytes) {
            *relocated = target + offset;
            return 1;
        }
    }
    return 0;
}

/*
 * Host MiniGL uses process pointers for its targets.  Rewrite only the
 * RasterIX color/depth register values in the captured DSE payload, preserving
 * every backend command and all offsets.  The resulting physical addresses
 * match the sparse xsim DDR aliases.
 */
static void relocate_capture_targets(struct capture_model *model,
                                     const mw_ctx *context,
                                     unsigned *color_count,
                                     unsigned *depth_count)
{
    uint32_t color_sources[3];
    uint32_t depth_source;
    size_t stream = 0U;
    size_t index;

    assert(model != NULL && context != NULL);
    *color_count = 0U;
    *depth_count = 0U;
    for (index = 0U; index < 3U; ++index)
        color_sources[index] = (uint32_t)(uintptr_t)context->color_buffers[index];
    depth_source = (uint32_t)(uintptr_t)context->depth_buffer;

    while (stream < model->submitted_bytes) {
        uint32_t dse_header;
        size_t parser;
        size_t parser_end;

        assert(model->submitted_bytes - stream >= 8U);
        dse_header = read_le32(model->submitted + stream);
        assert((dse_header & 0xf0000000U) == 0x90000000U);
        parser = stream + 8U;
        parser_end = parser + (dse_header & 0x0fffffffU);
        assert(parser_end >= parser && parser_end <= model->submitted_bytes);
        while (parser < parser_end) {
            uint32_t command = read_le32(model->submitted + parser);
            uint32_t kind = command & 0xf0000000U;

            if (kind == RIX_OP_RENDER_CONFIG) {
                uint32_t value;
                uint32_t relocated;

                assert(parser_end - parser >= 8U);
                value = read_le32(model->submitted + parser + 4U);
                if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_COLOR_BUFFER_ADDR)) {
                    /* The fence page lives in the command buffer, which the
                     * harness loads at its captured physical address. */
                    if (!is_fence_address(model, value)) {
                        assert(relocate_address(value, color_sources, 3U,
                                                WIDTH * HEIGHT * sizeof(uint32_t),
                                                CAPTURE_COLOR_ADDRESS, &relocated));
                        write_le32(model->submitted + parser + 4U, relocated);
                        ++*color_count;
                    }
                } else if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_DEPTH_BUFFER_ADDR)) {
                    assert(relocate_address(value, &depth_source, 1U,
                                            WIDTH * HEIGHT * sizeof(uint32_t),
                                            CAPTURE_DEPTH_ADDRESS, &relocated));
                    write_le32(model->submitted + parser + 4U, relocated);
                    ++*depth_count;
                }
                parser += 8U;
            } else if (kind == RIX_OP_FRAMEBUFFER) {
                parser += 4U;
            } else if (kind == RIX_OP_TRIANGLE_STREAM) {
                size_t bytes = command & 0x3ffU;

                assert((bytes & 3U) == 0U && bytes <= parser_end - parser - 4U);
                parser += 4U + bytes;
            } else if (kind == RIX_OP_TEXTURE_STREAM) {
                size_t pages = command & 0x7ffffU;

                assert(pages <= (parser_end - parser - 4U) / 4U);
                parser += 4U + pages * 4U;
            } else if (kind == RIX_OP_FOG_LUT_STREAM) {
                size_t bytes = command & 0xffffU;

                assert((bytes & 3U) == 0U && bytes <= parser_end - parser - 4U);
                parser += 4U + bytes;
            } else {
                assert(!"unknown RasterIX parser command");
            }
        }
        assert(parser == parser_end);
        stream = parser_end;
    }
    assert(stream == model->submitted_bytes);
}

static void write_words(const char *path, const uint8_t *bytes, size_t count)
{
    FILE *file = fopen(path, "w");
    size_t offset;
    assert(file != NULL && count % 4U == 0U);
    for (offset = 0U; offset < count; offset += 4U) {
        uint32_t word = (uint32_t)bytes[offset] | ((uint32_t)bytes[offset + 1U] << 8U) |
                        ((uint32_t)bytes[offset + 2U] << 16U) | ((uint32_t)bytes[offset + 3U] << 24U);
        assert(fprintf(file, "%08x\n", word) > 0);
    }
    assert(fclose(file) == 0);
}

static void write_ddr_range(FILE *file, uint32_t address, const uint8_t *bytes, size_t count)
{
    size_t offset;
    assert(fprintf(file, "@%08x\n", address) > 0);
    for (offset = 0U; offset < count; ++offset)
        assert(fprintf(file, "%02x\n", bytes[offset]) > 0);
}

static void write_nonzero_ddr_range(FILE *file, uint32_t address, const uint8_t *bytes, size_t count)
{
    size_t offset = 0U;
    while (offset < count) {
        while (offset < count && bytes[offset] == 0U) ++offset;
        if (offset == count) break;
        assert(fprintf(file, "@%08x\n", address + (uint32_t)offset) > 0);
        do {
            assert(fprintf(file, "%02x\n", bytes[offset]) > 0);
            ++offset;
        } while (offset < count && bytes[offset] != 0U);
    }
}

static void write_ddr(const char *path, const struct capture_model *model)
{
    FILE *file = fopen(path, "w");
    assert(file != NULL);
    write_ddr_range(file, (uint32_t)model->white_address, model->white, MINIGL_RIX_WHITE_TEXTURE_BYTES);
    write_nonzero_ddr_range(file, (uint32_t)model->texture_address, model->texture, TEXTURE_BYTES);
    assert(fclose(file) == 0);
}

static void write_ppm(const char *path)
{
    const uint32_t *color = minigl_raster_color_buffer();
    FILE *file = fopen(path, "wb");
    unsigned x, y;
    assert(color != NULL && file != NULL);
    assert(fprintf(file, "P6\n%u %u\n255\n", WIDTH, HEIGHT) > 0);
    for (y = 0U; y < HEIGHT; ++y) {
        for (x = 0U; x < WIDTH; ++x) {
            uint32_t pixel = color[(HEIGHT - 1U - y) * WIDTH + x];
            assert(fputc((int)(pixel >> 24U), file) != EOF);
            assert(fputc((int)(pixel >> 16U), file) != EOF);
            assert(fputc((int)(pixel >> 8U), file) != EOF);
        }
    }
    assert(fclose(file) == 0);
}

/* Gear geometry data structures */
struct gear_spec { float inner, outer, width, tooth; int teeth; };
struct gear_mesh {
    float face[2][18 * 7 * 3 * 3];
    float rim[18 * 4 * 6 * 3];
    float normal[18 * 4 * 3];
};
static const struct gear_spec gear_specs[3] = {
    { 0.45f, 1.25f, 0.42f, 0.22f, 18 },
    { 0.35f, 0.90f, 0.34f, 0.18f, 14 },
    { 0.28f, 0.72f, 0.28f, 0.15f, 12 }
};
static struct gear_mesh gears[3];

static void gear_point(float *out, float radius, float angle, float z)
{
    out[0] = radius * cosf(angle); out[1] = radius * sinf(angle); out[2] = z;
}

static void build_gear(const struct gear_spec *spec, struct gear_mesh *mesh)
{
    const float step = 2.0f * 3.14159265358979323846f / (float)spec->teeth;
    const float half = spec->width * 0.5f;
    const float root = spec->outer - spec->tooth * 0.5f;
    const float tip = spec->outer + spec->tooth * 0.5f;
    int tooth, face, rim = 0, normal = 0;

    memset(mesh, 0, sizeof(*mesh));
    for (face = 0; face < 2; ++face) {
        int vertex = 0;
        float z = face == 0 ? half : -half;
        for (tooth = 0; tooth < spec->teeth; ++tooth) {
            const float a0 = (float)tooth * step;
            const float a1 = a0 + step * .25f;
            const float a2 = a0 + step * .50f;
            const float a3 = a0 + step * .75f;
            const float a4 = a0 + step;
            float *dst = mesh->face[face];
#define FACE_TRI(rA, aA, rB, aB, rC, aC) do { \
    gear_point(dst + vertex * 3, rA, aA, z); \
    gear_point(dst + (vertex + 1) * 3, rB, aB, z); \
    gear_point(dst + (vertex + 2) * 3, rC, aC, z); \
    vertex += 3; \
} while(0)
            if (face == 0) {
                FACE_TRI(spec->inner, a0, root, a0, root, a1);
                FACE_TRI(spec->inner, a0, root, a1, spec->inner, a2);
                FACE_TRI(spec->inner, a2, root, a1, tip, a1);
                FACE_TRI(spec->inner, a2, tip, a1, tip, a2);
                FACE_TRI(spec->inner, a2, tip, a2, root, a3);
                FACE_TRI(spec->inner, a2, root, a3, root, a4);
                FACE_TRI(spec->inner, a2, root, a4, spec->inner, a4);
            } else {
                FACE_TRI(spec->inner, a0, root, a1, root, a0);
                FACE_TRI(spec->inner, a0, spec->inner, a2, root, a1);
                FACE_TRI(spec->inner, a2, tip, a1, root, a1);
                FACE_TRI(spec->inner, a2, tip, a2, tip, a1);
                FACE_TRI(spec->inner, a2, root, a3, tip, a2);
                FACE_TRI(spec->inner, a2, root, a4, root, a3);
                FACE_TRI(spec->inner, a2, spec->inner, a4, root, a4);
            }
#undef FACE_TRI
        }
    }
    for (tooth = 0; tooth < spec->teeth; ++tooth) {
        const float angles[5] = { (float)tooth * step, (float)tooth * step + step * .25f,
                                  (float)tooth * step + step * .50f, (float)tooth * step + step * .75f,
                                  (float)(tooth + 1) * step };
        const float radii[5] = { root, root, tip, tip, root };
        int edge;
        for (edge = 0; edge < 4; ++edge) {
            float *n = mesh->normal + normal * 3;
            float *dst = mesh->rim + rim * 3;
            float angle = (angles[edge] + angles[edge + 1]) * .5f;
            n[0] = cosf(angle); n[1] = sinf(angle);
            gear_point(dst, radii[edge], angles[edge], -half);
            gear_point(dst + 3, radii[edge + 1], angles[edge + 1], -half);
            gear_point(dst + 6, radii[edge + 1], angles[edge + 1], half);
            gear_point(dst + 9, radii[edge], angles[edge], -half);
            gear_point(dst + 12, radii[edge + 1], angles[edge + 1], half);
            gear_point(dst + 15, radii[edge], angles[edge], half);
            ++normal;
            rim += 6;
        }
    }
}

static void build_gears(void)
{
    unsigned index;
    for (index = 0U; index < 3U; ++index) build_gear(&gear_specs[index], &gears[index]);
}

/* Helper to build wire-v9 packet header */
static uint8_t *packet_init(uint8_t *buf, uint32_t cmd_count)
{
    mw_put_be32(buf, MW_MAGIC);
    mw_put_be32(buf + 4, MW_VERSION);
    mw_put_be32(buf + 12, cmd_count);
    return buf + 16;
}

static void packet_finish(uint8_t *buf, uint8_t *q)
{
    uint32_t total = (uint32_t)(q - buf);
    mw_put_be32(buf + 8, total);
}

static void put_state_u32(uint8_t **cursor, uint32_t key, uint32_t value)
{
    uint8_t *q = *cursor;
    mw_put_be32(q, MW_STATE);
    mw_put_be32(q + 4, 12U);
    mw_put_be32(q + 8, key);
    mw_put_be32(q + 12, 1U);
    mw_put_be32(q + 16, value);
    *cursor = q + 20;
}

static void put_state_float2(uint8_t **cursor, uint32_t key, float first, float second)
{
    uint8_t *q = *cursor;
    mw_put_be32(q, MW_STATE);
    mw_put_be32(q + 4, 16U);
    mw_put_be32(q + 8, key);
    mw_put_be32(q + 12, 2U);
    mw_put_bef(q + 16, first);
    mw_put_bef(q + 20, second);
    *cursor = q + 24;
}

static void put_state_u32_float(uint8_t **cursor, uint32_t key,
                                uint32_t first, float second)
{
    uint8_t *q = *cursor;
    mw_put_be32(q, MW_STATE);
    mw_put_be32(q + 4, 16U);
    mw_put_be32(q + 8, key);
    mw_put_be32(q + 12, 2U);
    mw_put_be32(q + 16, first);
    mw_put_bef(q + 20, second);
    *cursor = q + 24;
}

static void put_state_words(uint8_t **cursor, uint32_t key, const uint32_t *words,
                            unsigned count)
{
    uint8_t *q = *cursor;
    unsigned index;

    mw_put_be32(q, MW_STATE);
    mw_put_be32(q + 4, 8U + count * 4U);
    mw_put_be32(q + 8, key);
    mw_put_be32(q + 12, count);
    for (index = 0U; index < count; ++index)
        mw_put_be32(q + 16U + index * 4U, words[index]);
    *cursor = q + 16U + count * 4U;
}

static void put_texture_stage(uint8_t **cursor, uint32_t unit, uint32_t name,
                              uint32_t enabled, uint32_t environment)
{
    uint8_t *q = *cursor;
    mw_put_be32(q, MW_STATE);
    mw_put_be32(q + 4, 24U);
    mw_put_be32(q + 8, MW_TEXTURE_STAGE);
    mw_put_be32(q + 12, 4U);
    mw_put_be32(q + 16, unit);
    mw_put_be32(q + 20, name);
    mw_put_be32(q + 24, enabled);
    mw_put_be32(q + 28, environment);
    *cursor = q + 32;
}

static void put_blend_factors(uint8_t **cursor, uint32_t source, uint32_t destination)
{
    uint8_t *q = *cursor;
    mw_put_be32(q, MW_STATE);
    mw_put_be32(q + 4, 24U);
    mw_put_be32(q + 8, MW_BLEND_FACTORS);
    mw_put_be32(q + 12, 4U);
    mw_put_be32(q + 16, source);
    mw_put_be32(q + 20, destination);
    mw_put_be32(q + 24, source);
    mw_put_be32(q + 28, destination);
    *cursor = q + 32;
}

static void put_texture_image(uint8_t **cursor, uint32_t name,
                              unsigned width, unsigned height,
                              const uint8_t *rgba)
{
    uint8_t *q = *cursor;
    uint32_t source_bytes = width * height * 4U;
    uint32_t payload_bytes = 56U + source_bytes;

    mw_put_be32(q, MW_TEXTURE_IMAGE_RAW);
    mw_put_be32(q + 4, payload_bytes);
    mw_put_be32(q + 8, name);
    mw_put_be32(q + 12, 0U);
    mw_put_be32(q + 16, 4U);
    mw_put_be32(q + 20, width);
    mw_put_be32(q + 24, height);
    mw_put_be32(q + 28, 0x1908U);
    mw_put_be32(q + 32, 0x1401U);
    mw_put_be32(q + 36, 4U);
    mw_put_be32(q + 40, 0U);
    mw_put_be32(q + 44, 0U);
    mw_put_be32(q + 48, 0U);
    mw_put_be32(q + 52, 0U);
    mw_put_be32(q + 56, 0U);
    mw_put_be32(q + 60, source_bytes);
    memcpy(q + 64, rgba, source_bytes);
    *cursor = q + 8U + payload_bytes;
}

static void put_texture_filter(uint8_t **cursor, uint32_t name,
                               uint32_t pname, uint32_t value)
{
    uint8_t *q = *cursor;
    mw_put_be32(q, MW_TEXTURE_PARAM);
    mw_put_be32(q + 4, 12U);
    mw_put_be32(q + 8, name);
    mw_put_be32(q + 12, pname);
    mw_put_be32(q + 16, value);
    *cursor = q + 20;
}

static void put_vertex(uint8_t **cursor, float x, float y, float z,
                       float red, float green, float blue, float alpha,
                       float s0, float t0, float s1, float t1)
{
    uint8_t *q = *cursor;

    mw_put_bef(q, x);
    mw_put_bef(q + 4, y);
    mw_put_bef(q + 8, z);
    mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, red);
    mw_put_bef(q + 20, green);
    mw_put_bef(q + 24, blue);
    mw_put_bef(q + 28, alpha);
    mw_put_bef(q + 32, s0);
    mw_put_bef(q + 36, t0);
    mw_put_bef(q + 40, 0.0f);
    mw_put_bef(q + 44, 1.0f);
    mw_put_bef(q + 48, s1);
    mw_put_bef(q + 52, t1);
    mw_put_bef(q + 56, 0.0f);
    mw_put_bef(q + 60, 1.0f);
    mw_put_bef(q + 64, 0.0f);
    mw_put_bef(q + 68, 0.0f);
    mw_put_bef(q + 72, 1.0f);
    *cursor = q + 76;
}

/* SCENE 1: Blended quad (two triangles sharing diagonal) */
static void submit_blended_quad(mw_ctx *c)
{
    static uint8_t packet[2048];
    uint8_t *q = packet_init(packet, 4);

    /* 1. MW_CLEAR: black clear */
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.0f); mw_put_bef(q + 16, 0.0f); mw_put_bef(q + 20, 0.0f); mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;

    /* 2. MW_BLEND: enabled */
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_BLEND); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 1);
    q += 20;

    /* 3. MW_BLEND_FACTORS: SRC_ALPHA, ONE_MINUS_SRC_ALPHA */
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, MW_BLEND_FACTORS); mw_put_be32(q + 12, 4);
    mw_put_be32(q + 16, 0x0302); mw_put_be32(q + 20, 0x0303); /* RGB */
    mw_put_be32(q + 24, 0x0302); mw_put_be32(q + 28, 0x0303); /* Alpha */
    q += 32;

    /* 4. MW_DRAW_OBJECT: 2 triangles sharing diagonal (-0.5, -0.5) to (0.5, 0.5) */
    /* Alpha = 0.5 (semi-transparent red: 1.0, 0.0, 0.0, 0.5) */
    uint32_t obj_payload = 8 + 6 * 76;
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, obj_payload);
    mw_put_be32(q + 8, 4);  /* GL_TRIANGLES */
    mw_put_be32(q + 12, 6); /* count 6 */
    q += 16;

    /* Triangle 1: (-0.5, -0.5), (0.5, -0.5), (0.5, 0.5) */
    mw_put_bef(q, -0.5f); mw_put_bef(q + 4, -0.5f); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 0.0f); mw_put_bef(q + 24, 0.0f); mw_put_bef(q + 28, 0.5f);
    q += 76;
    mw_put_bef(q, 0.5f); mw_put_bef(q + 4, -0.5f); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 0.0f); mw_put_bef(q + 24, 0.0f); mw_put_bef(q + 28, 0.5f);
    q += 76;
    mw_put_bef(q, 0.5f); mw_put_bef(q + 4, 0.5f); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 0.0f); mw_put_bef(q + 24, 0.0f); mw_put_bef(q + 28, 0.5f);
    q += 76;

    /* Triangle 2: (-0.5, -0.5), (0.5, 0.5), (-0.5, 0.5) */
    mw_put_bef(q, -0.5f); mw_put_bef(q + 4, -0.5f); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 0.0f); mw_put_bef(q + 24, 0.0f); mw_put_bef(q + 28, 0.5f);
    q += 76;
    mw_put_bef(q, 0.5f); mw_put_bef(q + 4, 0.5f); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 0.0f); mw_put_bef(q + 24, 0.0f); mw_put_bef(q + 28, 0.5f);
    q += 76;
    mw_put_bef(q, -0.5f); mw_put_bef(q + 4, 0.5f); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f);
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 0.0f); mw_put_bef(q + 24, 0.0f); mw_put_bef(q + 28, 0.5f);
    q += 76;

    packet_finish(packet, q);
    uint32_t status = mw_host_submit(c, packet, (uint32_t)(q - packet));
    assert(status == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/* SCENE 2: Gears frame */
static void submit_gears(mw_ctx *c)
{
    static uint8_t packet[128 * 1024];
    uint8_t *q = packet_init(packet, 6);

    /* 1. Clear */
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.04f); mw_put_bef(q + 16, 0.04f); mw_put_bef(q + 20, 0.08f); mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;

    /* 2. Depth test */
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_DEPTH_TEST); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 1);
    q += 20;

    /* 3. Depth func LESS */
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_DEPTH_FUNC); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 0x0201);
    q += 20;

    /* 4. Cull face */
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_CULL); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 1);
    q += 20;

    /* 5. Projection matrix (Frustum: -1, 1, -0.75, 0.75, 2.5, 20.0) */
    float proj[16] = {0};
    proj[0] = 2.5f; proj[5] = 2.5f / 0.75f;
    proj[10] = -(20.0f + 2.5f) / (20.0f - 2.5f);
    proj[11] = -1.0f;
    proj[14] = -(2.0f * 20.0f * 2.5f) / (20.0f - 2.5f);
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 72);
    mw_put_be32(q + 8, MW_PROJECTION); mw_put_be32(q + 12, 16);
    memcpy(q + 16, proj, 64);
    q += 80;

    /* 6. Draw Gear 1 face */
    const struct gear_spec *spec = &gear_specs[0];
    const struct gear_mesh *mesh = &gears[0];
    int tri_count = spec->teeth * 7;
    uint32_t obj_payload = 8 + (uint32_t)tri_count * 3 * 76;
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, obj_payload);
    mw_put_be32(q + 8, 4); /* GL_TRIANGLES */
    mw_put_be32(q + 12, (uint32_t)tri_count * 3);
    q += 16;

    for (int t = 0; t < tri_count * 3; ++t) {
        float x = mesh->face[0][t * 3];
        float y = mesh->face[0][t * 3 + 1];
        float z = mesh->face[0][t * 3 + 2] - 5.0f; /* push into view */
        mw_put_bef(q, x); mw_put_bef(q + 4, y); mw_put_bef(q + 8, z); mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, 0.82f); mw_put_bef(q + 20, 0.18f); mw_put_bef(q + 24, 0.12f); mw_put_bef(q + 28, 1.0f);
        q += 76;
    }

    packet_finish(packet, q);
    uint32_t status = mw_host_submit(c, packet, (uint32_t)(q - packet));
    assert(status == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/* SCENE 3: Unit-0 diffuse plus unit-1 lightmap in one GL draw. */
static void submit_textured_lightmap(mw_ctx *c)
{
    static uint8_t tex_diffuse[64 * 64 * 4];
    static uint8_t tex_lightmap[64 * 64 * 4];
    unsigned x, y;

    /* Solid, non-white inputs isolate texture upload/fetch and the second
     * pass blend from the two renderers' different texel-boundary rounding. */
    for (y = 0; y < 64; ++y) {
        for (x = 0; x < 64; ++x) {
            uint8_t *p = tex_diffuse + (y * 64 + x) * 4;
            uint8_t *lm = tex_lightmap + (y * 64 + x) * 4;
            p[0] = 198U; p[1] = 132U; p[2] = 66U; p[3] = 255U;
            lm[0] = 160U; lm[1] = 160U; lm[2] = 160U; lm[3] = 255U;
        }
    }

    /* 1. Upload Texture 1 (diffuse) */
    static uint8_t up_packet[64 * 1024];
    uint8_t *q = packet_init(up_packet, 6);

    mw_put_be32(q, MW_TEXTURE_IMAGE_RAW);
    uint32_t up_bytes = 56 + 64 * 64 * 4;
    mw_put_be32(q + 4, up_bytes);
    mw_put_be32(q + 8, 1);       /* name */
    mw_put_be32(q + 12, 0);      /* level */
    mw_put_be32(q + 16, 4);      /* internal 4 (RGBA) */
    mw_put_be32(q + 20, 64);     /* width */
    mw_put_be32(q + 24, 64);     /* height */
    mw_put_be32(q + 28, 0x1908); /* format GL_RGBA */
    mw_put_be32(q + 32, 0x1401); /* type GL_UNSIGNED_BYTE */
    mw_put_be32(q + 36, 4);      /* alignment */
    mw_put_be32(q + 40, 0);      /* row_length */
    mw_put_be32(q + 44, 0);      /* skip_rows */
    mw_put_be32(q + 48, 0);      /* skip_pixels */
    mw_put_be32(q + 52, 0);      /* swap */
    mw_put_be32(q + 56, 0);      /* lsb */
    mw_put_be32(q + 60, 64 * 64 * 4); /* source bytes */
    memcpy(q + 64, tex_diffuse, 64 * 64 * 4);
    q += 8 + up_bytes;

    /* Upload Texture 2 (lightmap) */
    mw_put_be32(q, MW_TEXTURE_IMAGE_RAW);
    mw_put_be32(q + 4, up_bytes);
    mw_put_be32(q + 8, 2);       /* name */
    mw_put_be32(q + 12, 0);
    mw_put_be32(q + 16, 4);
    mw_put_be32(q + 20, 64);
    mw_put_be32(q + 24, 64);
    mw_put_be32(q + 28, 0x1908);
    mw_put_be32(q + 32, 0x1401);
    mw_put_be32(q + 36, 4);
    mw_put_be32(q + 40, 0);
    mw_put_be32(q + 44, 0);
    mw_put_be32(q + 48, 0);
    mw_put_be32(q + 52, 0);
    mw_put_be32(q + 56, 0);
    mw_put_be32(q + 60, 64 * 64 * 4);
    memcpy(q + 64, tex_lightmap, 64 * 64 * 4);
    q += 8 + up_bytes;

    /* Texture params: nearest */
    mw_put_be32(q, MW_TEXTURE_PARAM); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, 1); mw_put_be32(q + 12, 0x2801); mw_put_be32(q + 16, 0x2600);
    q += 20;
    mw_put_be32(q, MW_TEXTURE_PARAM); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, 2); mw_put_be32(q + 12, 0x2801); mw_put_be32(q + 16, 0x2600);
    q += 20;
    mw_put_be32(q, MW_TEXTURE_PARAM); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, 1); mw_put_be32(q + 12, 0x2800); mw_put_be32(q + 16, 0x2600);
    q += 20;
    mw_put_be32(q, MW_TEXTURE_PARAM); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, 2); mw_put_be32(q + 12, 0x2800); mw_put_be32(q + 16, 0x2600);
    q += 20;

    packet_finish(up_packet, q);
    uint32_t status = mw_host_submit(c, up_packet, (uint32_t)(q - up_packet));
    assert(status == MW_STATUS_OK);

    /* One GL draw: unit 0 replaces primary colour; unit 1 modulates it. */
    static uint8_t draw_packet[4096];
    q = packet_init(draw_packet, 7);

    /* Clear */
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.02f); mw_put_bef(q + 16, 0.03f); mw_put_bef(q + 20, 0.06f); mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;

    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, MW_TEXTURE_STAGE); mw_put_be32(q + 12, 4);
    mw_put_be32(q + 16, 0); mw_put_be32(q + 20, 1); mw_put_be32(q + 24, 1); mw_put_be32(q + 28, 0x1e01);
    q += 32;
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, MW_TEXTURE_STAGE); mw_put_be32(q + 12, 4);
    mw_put_be32(q + 16, 1); mw_put_be32(q + 20, 2); mw_put_be32(q + 24, 1); mw_put_be32(q + 28, 0x2100);
    q += 32;

    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_DEPTH_TEST); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 1);
    q += 20;
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_DEPTH_FUNC); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 0x0203);
    q += 20;
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_DEPTH_MASK); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 1);
    q += 20;

    {
        uint32_t obj_payload = 8 + 6 * 76;
        mw_put_be32(q, MW_DRAW_OBJECT); mw_put_be32(q + 4, obj_payload);
        mw_put_be32(q + 8, 4); mw_put_be32(q + 12, 6);
        q += 16;
#define EMIT_V(px, py, s, t) do { \
    mw_put_bef(q, px); mw_put_bef(q + 4, py); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f); \
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 1.0f); mw_put_bef(q + 24, 1.0f); mw_put_bef(q + 28, 1.0f); \
    mw_put_bef(q + 32, s); mw_put_bef(q + 36, t); mw_put_bef(q + 40, 0.0f); mw_put_bef(q + 44, 1.0f); \
    mw_put_bef(q + 48, s); mw_put_bef(q + 52, t); mw_put_bef(q + 56, 0.0f); mw_put_bef(q + 60, 1.0f); \
    mw_put_bef(q + 64, 0.0f); mw_put_bef(q + 68, 0.0f); mw_put_bef(q + 72, 1.0f); \
    q += 76; \
} while(0)
        EMIT_V(-0.8f, -0.8f, 0.001953125f, 0.001953125f);
        EMIT_V( 0.8f, -0.8f, 0.998046875f, 0.001953125f);
        EMIT_V( 0.8f,  0.8f, 0.998046875f, 0.998046875f);
        EMIT_V(-0.8f, -0.8f, 0.001953125f, 0.001953125f);
        EMIT_V( 0.8f,  0.8f, 0.998046875f, 0.998046875f);
        EMIT_V(-0.8f,  0.8f, 0.001953125f, 0.998046875f);
#undef EMIT_V
    }

    packet_finish(draw_packet, q);
    status = mw_host_submit(c, draw_packet, (uint32_t)(q - draw_packet));
    assert(status == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/* SCENE 4: Single diffuse texture (plain textured quad) */
static void submit_plain_textured(mw_ctx *c)
{
    static uint8_t tex_diffuse[64 * 64 * 4];
    unsigned x, y;

    /* The plain case deliberately uses one non-white texel value throughout:
     * it proves the texture path without conflating fetch correctness with
     * the known CPU/RasterIX nearest-coordinate boundary convention. */
    for (y = 0; y < 64; ++y) {
        for (x = 0; x < 64; ++x) {
            uint8_t *p = tex_diffuse + (y * 64 + x) * 4;
            p[0] = 198U; p[1] = 132U; p[2] = 66U; p[3] = 255U;
        }
    }

    static uint8_t up_packet[32 * 1024];
    uint8_t *q = packet_init(up_packet, 3);

    mw_put_be32(q, MW_TEXTURE_IMAGE_RAW);
    uint32_t up_bytes = 56 + 64 * 64 * 4;
    mw_put_be32(q + 4, up_bytes);
    mw_put_be32(q + 8, 1);       /* name */
    mw_put_be32(q + 12, 0);      /* level */
    mw_put_be32(q + 16, 4);      /* internal 4 (RGBA) */
    mw_put_be32(q + 20, 64);     /* width */
    mw_put_be32(q + 24, 64);     /* height */
    mw_put_be32(q + 28, 0x1908); /* format GL_RGBA */
    mw_put_be32(q + 32, 0x1401); /* type GL_UNSIGNED_BYTE */
    mw_put_be32(q + 36, 4);      /* alignment */
    mw_put_be32(q + 40, 0);      /* row_length */
    mw_put_be32(q + 44, 0);      /* skip_rows */
    mw_put_be32(q + 48, 0);      /* skip_pixels */
    mw_put_be32(q + 52, 0);      /* swap */
    mw_put_be32(q + 56, 0);      /* lsb */
    mw_put_be32(q + 60, 64 * 64 * 4); /* source bytes */
    memcpy(q + 64, tex_diffuse, 64 * 64 * 4);
    q += 8 + up_bytes;

    mw_put_be32(q, MW_TEXTURE_PARAM); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, 1); mw_put_be32(q + 12, 0x2801); mw_put_be32(q + 16, 0x2600);
    q += 20;
    mw_put_be32(q, MW_TEXTURE_PARAM); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, 1); mw_put_be32(q + 12, 0x2800); mw_put_be32(q + 16, 0x2600);
    q += 20;

    packet_finish(up_packet, q);
    uint32_t status = mw_host_submit(c, up_packet, (uint32_t)(q - up_packet));
    assert(status == MW_STATUS_OK);

    static uint8_t draw_packet[4096];
    q = packet_init(draw_packet, 7);

    /* Clear */
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.02f); mw_put_bef(q + 16, 0.03f); mw_put_bef(q + 20, 0.06f); mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;

    /* Texture stage 0 enabled */
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, MW_TEXTURE_STAGE); mw_put_be32(q + 12, 4);
    mw_put_be32(q + 16, 0); mw_put_be32(q + 20, 1); mw_put_be32(q + 24, 1); mw_put_be32(q + 28, 0x1e01);
    q += 32;

    /* Texture stage 1 disabled */
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, MW_TEXTURE_STAGE); mw_put_be32(q + 12, 4);
    mw_put_be32(q + 16, 1); mw_put_be32(q + 20, 0); mw_put_be32(q + 24, 0); mw_put_be32(q + 28, 0x1e01);
    q += 32;

    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_DEPTH_TEST); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 1);
    q += 20;
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_DEPTH_FUNC); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 0x0203);
    q += 20;
    mw_put_be32(q, MW_STATE); mw_put_be32(q + 4, 12);
    mw_put_be32(q + 8, MW_DEPTH_MASK); mw_put_be32(q + 12, 1); mw_put_be32(q + 16, 1);
    q += 20;

    {
        uint32_t obj_payload = 8 + 6 * 76;
        mw_put_be32(q, MW_DRAW_OBJECT); mw_put_be32(q + 4, obj_payload);
        mw_put_be32(q + 8, 4); mw_put_be32(q + 12, 6);
        q += 16;
#define EMIT_V(px, py, s, t) do { \
    mw_put_bef(q, px); mw_put_bef(q + 4, py); mw_put_bef(q + 8, 0.0f); mw_put_bef(q + 12, 1.0f); \
    mw_put_bef(q + 16, 1.0f); mw_put_bef(q + 20, 1.0f); mw_put_bef(q + 24, 1.0f); mw_put_bef(q + 28, 1.0f); \
    mw_put_bef(q + 32, s); mw_put_bef(q + 36, t); mw_put_bef(q + 40, 0.0f); mw_put_bef(q + 44, 1.0f); \
    mw_put_bef(q + 48, 0.0f); mw_put_bef(q + 52, 0.0f); mw_put_bef(q + 56, 0.0f); mw_put_bef(q + 60, 1.0f); \
    mw_put_bef(q + 64, 0.0f); mw_put_bef(q + 68, 0.0f); mw_put_bef(q + 72, 1.0f); \
    q += 76; \
} while(0)
        /* Keep interpolated texel coordinates off exact texel boundaries:
         * the hardware interpolator rounds boundary-adjacent coordinates
         * down, which a knife-edge 1.0 mapping turns into whole-row
         * off-by-one sampling under NEAREST filtering. */
        EMIT_V(-0.8f, -0.8f, 0.001953125f, 0.001953125f);
        EMIT_V( 0.8f, -0.8f, 0.998046875f, 0.001953125f);
        EMIT_V( 0.8f,  0.8f, 0.998046875f, 0.998046875f);
        EMIT_V(-0.8f, -0.8f, 0.001953125f, 0.001953125f);
        EMIT_V( 0.8f,  0.8f, 0.998046875f, 0.998046875f);
        EMIT_V(-0.8f,  0.8f, 0.001953125f, 0.998046875f);
#undef EMIT_V
    }

    packet_finish(draw_packet, q);
    status = mw_host_submit(c, draw_packet, (uint32_t)(q - draw_packet));
    assert(status == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/*
 * SCENES 5 and 6: mirrored repeat and clamp to border.  A 4x4 texture of
 * strongly different texels is magnified and drawn with coordinates from
 * -1.25 to 2.25 on both axes, so every quad shows the unwrapped texture, the
 * repeats on both sides of it, and the mirrored or border regions.  Each
 * scene pairs a GL_NEAREST quad with a GL_LINEAR quad.  Blending makes the
 * border alpha visible: the RGBA texture has translucent texels and reads
 * transparent black outside, the RGB texture (stored as RGB565) reads
 * opaque black.  The scenes need the WRAP capability, which
 * capture_scene reports for them only, so the other streams keep their
 * texture words.
 */
struct wrap_quad {
    uint32_t texture;
    uint32_t internal;   /* 4 is GL_RGBA, 3 is GL_RGB */
    uint32_t filter;
    uint32_t wrap_s, wrap_t;
    float x0, y0, x1, y1;
    int blend_rgb;       /* blend an RGB quad too, with fragment alpha 0.5 */
};

static int scene_reports_wrap(const char *name)
{
    return strcmp(name, "wrap_mirror") == 0 || strcmp(name, "wrap_border") == 0 ||
           strcmp(name, "replace_rgb_border") == 0;
}

static void put_wrap_texture(uint8_t **cursor, const struct wrap_quad *quad)
{
    /* Every component is a multiple of 17, so RGBA4444 storage holds it
     * exactly and the replay differs from the CPU reference only where the
     * filters do; RGB565 storage of any value matches after the reference
     * is quantised to RGB565. */
    static const uint8_t colors[16][3] = {
        { 255, 0, 0 },     { 0, 255, 0 },     { 0, 0, 255 },     { 255, 255, 0 },
        { 0, 255, 255 },   { 255, 0, 255 },   { 255, 255, 255 }, { 255, 136, 0 },
        { 0, 136, 255 },   { 136, 0, 255 },   { 136, 255, 0 },   { 255, 0, 136 },
        { 0, 255, 136 },   { 204, 204, 204 }, { 85, 85, 85 },    { 136, 68, 0 }
    };
    uint8_t texels[4 * 4 * 4];
    uint8_t *q = *cursor;
    unsigned i;

    for (i = 0U; i < 16U; ++i) {
        texels[i * 4U] = colors[i][0];
        texels[i * 4U + 1U] = colors[i][1];
        texels[i * 4U + 2U] = colors[i][2];
        /* 0xa0 is exact in RGBA4444; an RGB texture ignores alpha. */
        texels[i * 4U + 3U] = (i % 5U == 3U) ? 160U : 255U;
    }
    mw_put_be32(q, MW_TEXTURE_IMAGE_RAW);
    mw_put_be32(q + 4, 56U + sizeof(texels));
    mw_put_be32(q + 8, quad->texture);
    mw_put_be32(q + 12, 0U);
    mw_put_be32(q + 16, quad->internal);
    mw_put_be32(q + 20, 4U);
    mw_put_be32(q + 24, 4U);
    mw_put_be32(q + 28, 0x1908U);
    mw_put_be32(q + 32, 0x1401U);
    mw_put_be32(q + 36, 4U);
    mw_put_be32(q + 40, 0U);
    mw_put_be32(q + 44, 0U);
    mw_put_be32(q + 48, 0U);
    mw_put_be32(q + 52, 0U);
    mw_put_be32(q + 56, 0U);
    mw_put_be32(q + 60, sizeof(texels));
    memcpy(q + 64, texels, sizeof(texels));
    q += 8U + 56U + sizeof(texels);
    put_texture_filter(&q, quad->texture, 0x2801U, quad->filter);
    put_texture_filter(&q, quad->texture, 0x2800U, quad->filter);
    put_texture_filter(&q, quad->texture, MW_GL_TEXTURE_WRAP_S, quad->wrap_s);
    put_texture_filter(&q, quad->texture, MW_GL_TEXTURE_WRAP_T, quad->wrap_t);
    *cursor = q;
}

static void put_wrap_quad(uint8_t **cursor, const struct wrap_quad *quad)
{
    static const float lo = -1.25f, hi = 2.25f;
    const float alpha = quad->blend_rgb ? 0.5f : 1.0f;
    uint8_t *q = *cursor;

    put_texture_stage(&q, 0U, quad->texture, 1U, 0x1e01U);
    /* The RGBA quads blend.  An RGB quad blends only where the scene asks
     * for it (blend_rgb, with a fragment alpha of 0.5); its border texel is
     * opaque black in RGB565 storage, and the REPLACE environment takes the
     * fragment's alpha, so the blend is the CPU's. */
    put_state_u32(&q, MW_BLEND, quad->internal == 4U || quad->blend_rgb ? 1U : 0U);
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 6U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex(&q, quad->x0, quad->y0, 0.0f, 1.0f, 1.0f, 1.0f, alpha, lo, lo, 0.0f, 0.0f);
    put_vertex(&q, quad->x1, quad->y0, 0.0f, 1.0f, 1.0f, 1.0f, alpha, hi, lo, 0.0f, 0.0f);
    put_vertex(&q, quad->x1, quad->y1, 0.0f, 1.0f, 1.0f, 1.0f, alpha, hi, hi, 0.0f, 0.0f);
    put_vertex(&q, quad->x0, quad->y0, 0.0f, 1.0f, 1.0f, 1.0f, alpha, lo, lo, 0.0f, 0.0f);
    put_vertex(&q, quad->x1, quad->y1, 0.0f, 1.0f, 1.0f, 1.0f, alpha, hi, hi, 0.0f, 0.0f);
    put_vertex(&q, quad->x0, quad->y1, 0.0f, 1.0f, 1.0f, 1.0f, alpha, lo, hi, 0.0f, 0.0f);
    *cursor = q;
}

static void submit_wrap_scene(mw_ctx *c, const struct wrap_quad *quads, unsigned count)
{
    static uint8_t upload[16 * 1024];
    static uint8_t draw[16 * 1024];
    uint8_t *q = packet_init(upload, count * 5U);
    unsigned i;

    for (i = 0U; i < count; ++i)
        put_wrap_texture(&q, &quads[i]);
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);

    q = packet_init(draw, 6U + 3U * count);
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.4f); mw_put_bef(q + 16, 0.4f); mw_put_bef(q + 20, 0.45f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_texture_stage(&q, 1U, 0U, 0U, 0x1e01U);
    put_blend_factors(&q, 0x0302U, 0x0303U);
    put_state_u32(&q, MW_DEPTH_TEST, 1U);
    put_state_u32(&q, MW_DEPTH_FUNC, 0x0203U);
    put_state_u32(&q, MW_DEPTH_MASK, 1U);
    for (i = 0U; i < count; ++i)
        put_wrap_quad(&q, &quads[i]);
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/* Both axes mirrored: a nearest and a linear quad of one RGBA texture. */
static void submit_wrap_mirror(mw_ctx *c)
{
    static const struct wrap_quad quads[2] = {
        { 1U, 4U, 0x2600U, MW_GL_MIRRORED_REPEAT, MW_GL_MIRRORED_REPEAT,
          -0.95f, -0.9f, -0.05f, 0.9f, 0 },
        { 2U, 4U, 0x2601U, MW_GL_MIRRORED_REPEAT, MW_GL_MIRRORED_REPEAT,
          0.05f, -0.9f, 0.95f, 0.9f, 0 }
    };

    submit_wrap_scene(c, quads, 2U);
}

/* SCENE replace_rgb_border: the RGB texture of wrap_border under GL_REPLACE
 * with blending on and a fragment alpha of 0.5, one nearest and one linear
 * quad with border on both axes.  The border texel reads opaque black from
 * RGB565 storage, but the alpha the draw writes is the fragment's, as on the
 * CPU, so the border blends half-way into the background. */
static void submit_replace_rgb_border(mw_ctx *c)
{
    static const struct wrap_quad quads[2] = {
        { 1U, 3U, 0x2600U, MW_GL_CLAMP_TO_BORDER, MW_GL_CLAMP_TO_BORDER,
          -0.95f, -0.9f, -0.05f, 0.9f, 1 },
        { 2U, 3U, 0x2601U, MW_GL_CLAMP_TO_BORDER, MW_GL_CLAMP_TO_BORDER,
          0.05f, -0.9f, 0.95f, 0.9f, 1 }
    };

    submit_wrap_scene(c, quads, 2U);
}

/* A nearest quad of an RGBA texture with border on S and mirrored T (border
 * reads transparent black, so the background shows), and a linear quad of an
 * RGB texture with border on both axes (stored as RGB565, border reads
 * opaque black).  Two quads keep the stream in one FIFO packet. */
static void submit_wrap_border(mw_ctx *c)
{
    static const struct wrap_quad quads[2] = {
        { 1U, 4U, 0x2600U, MW_GL_CLAMP_TO_BORDER, MW_GL_MIRRORED_REPEAT,
          -0.95f, -0.9f, -0.05f, 0.9f, 0 },
        { 2U, 3U, 0x2601U, MW_GL_CLAMP_TO_BORDER, MW_GL_CLAMP_TO_BORDER,
          0.05f, -0.9f, 0.95f, 0.9f, 0 }
    };

    submit_wrap_scene(c, quads, 2U);
}

/* Texture register writes in the captured stream that set a mirror or
 * border bit (16-19), walked like relocate_capture_targets walks it. */
static unsigned count_wrap_texture_words(const struct capture_model *model)
{
    size_t stream = 0U;
    unsigned count = 0U;

    while (stream < model->submitted_bytes) {
        uint32_t dse_header = read_le32(model->submitted + stream);
        size_t parser = stream + 8U;
        size_t parser_end = parser + (dse_header & 0x0fffffffU);

        assert((dse_header & 0xf0000000U) == 0x90000000U &&
               parser_end <= model->submitted_bytes);
        while (parser < parser_end) {
            uint32_t command = read_le32(model->submitted + parser);
            uint32_t kind = command & 0xf0000000U;

            if (kind == RIX_OP_RENDER_CONFIG) {
                if (command == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEXTURE) &&
                    (read_le32(model->submitted + parser + 4U) & 0xf0000U) != 0U)
                    ++count;
                parser += 8U;
            } else if (kind == RIX_OP_FRAMEBUFFER) {
                parser += 4U;
            } else if (kind == RIX_OP_TRIANGLE_STREAM) {
                parser += 4U + (command & 0x3ffU);
            } else if (kind == RIX_OP_TEXTURE_STREAM) {
                parser += 4U + (size_t)(command & 0x7ffffU) * 4U;
            } else if (kind == RIX_OP_FOG_LUT_STREAM) {
                parser += 4U + (command & 0xffffU);
            } else {
                assert(!"unknown RasterIX parser command");
            }
        }
        assert(parser == parser_end);
        stream = parser_end;
    }
    return count;
}

/*
 * SCENE 7: lod_levels.  A 64x64 texture with all seven levels, each one solid
 * colour of its own, drawn as five axis-aligned quads side by side with a
 * constant number of level 0 texels per pixel, so each quad shows one level
 * and the colour names it.  The texture's parameters and the unit's LOD bias
 * change between the quads; the backend records each draw's sampler.  The
 * CPU renderer rounds log2 of the footprint to the nearest level (the point
 * between two levels is at .5), RasterIX picks the largest level k with
 * step * 2^bias >= 1.5 * 2^(k - 1) (the point is at .585).  Every mipmapped
 * quad keeps log2(scale) + bias at least 0.2 away from both points, so the
 * two renderers show the same level.  The scene needs the LOD capability,
 * which capture_scene reports for it only.
 *
 *   A  base level 2, GL_NEAREST: level 2, blue
 *   B  min LOD 4 raises level 1 to level 4, cyan
 *   C  max LOD 1 lowers level 3 to level 1, green
 *   D  bias -1.2 lowers level 4 (log2 scale 4.1) to level 3, yellow
 *   E  bias +1.8 raises level 3 (log2 scale 3.1) to level 5, magenta
 */
#define LOD_TEXTURE 1U
#define LOD_LEVELS 7U
#define LOD_QUADS 5U
#define LOD_QUAD_PIXELS 112U
#define LOD_QUAD_STEP 124U
#define LOD_QUAD_LEFT 16U
#define LOD_QUAD_TOP 184U
#define LOD_SIZE_BYTES (64U * 64U * 4U)
#define LOD_NEAREST_FILTER 0x2600U
#define LOD_MIPMAP_FILTER 0x2700U

static const uint8_t lod_level_colors[LOD_LEVELS][3] = {
    { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 0 },
    { 0, 255, 255 }, { 255, 0, 255 }, { 255, 255, 255 }
};

struct lod_quad {
    uint32_t min_filter;       /* the magnification filter is GL_NEAREST throughout */
    uint32_t base_level;
    float min_lod, max_lod, bias;
    float log2_scale;          /* level 0 texels per pixel, as a power of two */
    unsigned register_min, register_max;
    unsigned level;            /* what both renderers sample */
    uint32_t word;             /* render-config register 19 */
};

static const struct lod_quad lod_quads[LOD_QUADS] = {
    { LOD_NEAREST_FILTER, 2U, -1000.0f, 1000.0f, 0.0f, 1.1f, 2U, 2U, 2U, 0x80008022U },
    { LOD_MIPMAP_FILTER, 0U, 4.0f, 1000.0f, 0.0f, 1.1f, 4U, 6U, 4U, 0x80008064U },
    { LOD_MIPMAP_FILTER, 0U, -1000.0f, 1.0f, 0.0f, 3.1f, 0U, 1U, 1U, 0x80008010U },
    { LOD_MIPMAP_FILTER, 0U, -1000.0f, 1000.0f, -1.2f, 4.1f, 0U, 6U, 3U, 0x803edf60U },
    { LOD_MIPMAP_FILTER, 0U, -1000.0f, 1000.0f, 1.8f, 3.1f, 0U, 6U, 5U, 0x8001df60U }
};

/* The plain case of the same scene: mipmapped quads whose footprint grows from
 * 2.1 to 30 level 0 texels per pixel, with no LOD control of any kind, so the
 * unit runs without register 19. */
static const struct lod_quad mip_quads[LOD_QUADS] = {
    { LOD_MIPMAP_FILTER, 0U, -1000.0f, 1000.0f, 0.0f, 1.1f, 0U, 6U, 1U, 0U },
    { LOD_MIPMAP_FILTER, 0U, -1000.0f, 1000.0f, 0.0f, 2.1f, 0U, 6U, 2U, 0U },
    { LOD_MIPMAP_FILTER, 0U, -1000.0f, 1000.0f, 0.0f, 2.9f, 0U, 6U, 3U, 0U },
    { LOD_MIPMAP_FILTER, 0U, -1000.0f, 1000.0f, 0.0f, 3.9f, 0U, 6U, 4U, 0U },
    { LOD_MIPMAP_FILTER, 0U, -1000.0f, 1000.0f, 0.0f, 4.9f, 0U, 6U, 5U, 0U }
};

static int scene_reports_lod(const char *name)
{
    return strcmp(name, "lod_levels") == 0;
}

static int scene_draws_lod_quads(const char *name)
{
    return scene_reports_lod(name) || strcmp(name, "mip_levels") == 0;
}

static int scene_reports_trilinear(const char *name);

/* The CSR TEXTURE word a scene runs under: only the scenes that need a
 * capability see it, so the other streams keep their texture words. */
static uint32_t scene_texture_cap(const char *name)
{
    if (strcmp(name, "combine_ext") == 0)
        return RIX_DRV_TEXTURE_CAP_WRAP | RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_COMBINE;
    if (scene_reports_trilinear(name))
        return RIX_DRV_TEXTURE_CAP_WRAP | RIX_DRV_TEXTURE_CAP_LOD |
               RIX_DRV_TEXTURE_CAP_COMBINE | RIX_DRV_TEXTURE_CAP_TRILINEAR;
    if (strcmp(name, "texel_la") == 0)
        return RIX_DRV_TEXTURE_CAP_TEXEL_LA;
    if (strcmp(name, "blend_equation") == 0)
        return RIX_DRV_TEXTURE_CAP_BLEND_EQUATION;
    if (strcmp(name, "color_mask") == 0)
        return RIX_DRV_TEXTURE_CAP_COLOR_MASK;
    if (strcmp(name, "wide_texture") == 0)
        return RIX_DRV_TEXTURE_CAP_LOD;
    if (scene_reports_lod(name))
        return RIX_DRV_TEXTURE_CAP_WRAP | RIX_DRV_TEXTURE_CAP_LOD;
    return scene_reports_wrap(name) ? RIX_DRV_TEXTURE_CAP_WRAP : 0U;
}

/* The level the CPU renderer samples (ext_filter): the footprint's log2 plus
 * the bias, clamped to min and max LOD where min <= max, limited to the
 * chain from the base level and rounded half up. */
static unsigned lod_cpu_level(const struct lod_quad *quad)
{
    float lambda = quad->log2_scale + quad->bias;
    float span = (float)(LOD_LEVELS - 1U - quad->base_level);

    if (quad->min_filter != LOD_MIPMAP_FILTER)
        return quad->base_level;
    if (quad->min_lod <= quad->max_lod) {
        if (lambda < quad->min_lod) lambda = quad->min_lod;
        if (lambda > quad->max_lod) lambda = quad->max_lod;
    }
    if (lambda < 0.0f) lambda = 0.0f;
    if (lambda > span) lambda = span;
    return quad->base_level + (unsigned)(lambda + 0.5f);
}

/* The level RasterIX samples: the largest k with step * 2^bias >= 1.5 * 2^(k-1)
 * (0 when there is none), limited to the register's levels. */
static unsigned lod_rasterix_level(const struct lod_quad *quad)
{
    float step = exp2f(quad->log2_scale + quad->bias);
    unsigned level = 0U;

    if (quad->min_filter != LOD_MIPMAP_FILTER)
        return quad->register_min;
    while (level + 1U < LOD_LEVELS && step >= 1.5f * exp2f((float)level))
        ++level;
    if (level < quad->register_min) level = quad->register_min;
    if (level > quad->register_max) level = quad->register_max;
    return level;
}

static void put_lod_level(uint8_t **cursor, unsigned level)
{
    static uint8_t texels[LOD_SIZE_BYTES];
    uint8_t *q = *cursor;
    unsigned size = 64U >> level;
    uint32_t bytes = size * size * 4U;
    unsigned i;

    for (i = 0U; i < size * size; ++i) {
        texels[i * 4U] = lod_level_colors[level][0];
        texels[i * 4U + 1U] = lod_level_colors[level][1];
        texels[i * 4U + 2U] = lod_level_colors[level][2];
        texels[i * 4U + 3U] = 255U;
    }
    mw_put_be32(q, MW_TEXTURE_IMAGE_RAW);
    mw_put_be32(q + 4, 56U + bytes);
    mw_put_be32(q + 8, LOD_TEXTURE);
    mw_put_be32(q + 12, level);
    mw_put_be32(q + 16, 4U);
    mw_put_be32(q + 20, size);
    mw_put_be32(q + 24, size);
    mw_put_be32(q + 28, 0x1908U);
    mw_put_be32(q + 32, 0x1401U);
    mw_put_be32(q + 36, 4U);
    mw_put_be32(q + 40, 0U);
    mw_put_be32(q + 44, 0U);
    mw_put_be32(q + 48, 0U);
    mw_put_be32(q + 52, 0U);
    mw_put_be32(q + 56, 0U);
    mw_put_be32(q + 60, bytes);
    memcpy(q + 64, texels, bytes);
    *cursor = q + 8U + 56U + bytes;
}

static void put_float_param(uint8_t **cursor, uint32_t name, uint32_t pname, float value)
{
    uint32_t bits;

    memcpy(&bits, &value, sizeof(bits));
    put_texture_filter(cursor, name, pname, bits);
}

static void put_lod_quad(uint8_t **cursor, const struct lod_quad *quad, unsigned index)
{
    float extent = exp2f(quad->log2_scale) * (float)LOD_QUAD_PIXELS / 64.0f;
    float x0 = (float)(LOD_QUAD_LEFT + index * LOD_QUAD_STEP) / 320.0f - 1.0f;
    float x1 = x0 + (float)LOD_QUAD_PIXELS / 320.0f;
    float y0 = 1.0f - (float)(LOD_QUAD_TOP + LOD_QUAD_PIXELS) / 240.0f;
    float y1 = 1.0f - (float)LOD_QUAD_TOP / 240.0f;
    uint8_t *q = *cursor;

    put_texture_filter(&q, LOD_TEXTURE, 0x2801U, quad->min_filter);
    put_texture_filter(&q, LOD_TEXTURE, MW_GL_TEXTURE_BASE_LEVEL, quad->base_level);
    put_float_param(&q, LOD_TEXTURE, MW_GL_TEXTURE_MIN_LOD, quad->min_lod);
    put_float_param(&q, LOD_TEXTURE, MW_GL_TEXTURE_MAX_LOD, quad->max_lod);
    put_state_u32_float(&q, MW_TEXTURE_LOD_BIAS, 0U, quad->bias);
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 6U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex(&q, x0, y0, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    put_vertex(&q, x1, y0, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, extent, 0.0f, 0.0f, 0.0f);
    put_vertex(&q, x1, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, extent, extent, 0.0f, 0.0f);
    put_vertex(&q, x0, y0, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    put_vertex(&q, x1, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, extent, extent, 0.0f, 0.0f);
    put_vertex(&q, x0, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, extent, 0.0f, 0.0f);
    *cursor = q;
}

static void submit_lod_quads(mw_ctx *c, const struct lod_quad *lod_quads)
{
    static uint8_t upload[32 * 1024];
    static uint8_t draw[16 * 1024];
    uint8_t *q = packet_init(upload, LOD_LEVELS);
    unsigned i;

    for (i = 0U; i < LOD_QUADS; ++i) {
        /* Both renderers must pick the same level, and the scene must not sit
         * on either rounding point. */
        const struct lod_quad *quad = &lod_quads[i];
        float lambda = quad->log2_scale + quad->bias;
        float fraction = lambda - floorf(lambda);

        assert(lod_cpu_level(quad) == quad->level);
        assert(lod_rasterix_level(quad) == quad->level);
        if (quad->min_filter == LOD_MIPMAP_FILTER)
            assert(fabsf(fraction - 0.5f) >= 0.2f && fabsf(fraction - 0.585f) >= 0.2f);
    }
    for (i = 0U; i < LOD_LEVELS; ++i)
        put_lod_level(&q, i);
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);

    q = packet_init(draw, 7U + 6U * LOD_QUADS);
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.4f); mw_put_bef(q + 16, 0.4f); mw_put_bef(q + 20, 0.45f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_texture_stage(&q, 1U, 0U, 0U, 0x1e01U);
    put_texture_stage(&q, 0U, LOD_TEXTURE, 1U, 0x1e01U);
    put_texture_filter(&q, LOD_TEXTURE, 0x2800U, LOD_NEAREST_FILTER);
    put_state_u32(&q, MW_DEPTH_TEST, 1U);
    put_state_u32(&q, MW_DEPTH_FUNC, 0x0203U);
    put_state_u32(&q, MW_DEPTH_MASK, 1U);
    for (i = 0U; i < LOD_QUADS; ++i)
        put_lod_quad(&q, &lod_quads[i], i);
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

static void submit_lod_levels(mw_ctx *c)
{
    submit_lod_quads(c, lod_quads);
}

static void submit_mip_levels(mw_ctx *c)
{
    submit_lod_quads(c, mip_quads);
}

/* The values of every register `reg` write in the captured stream, walked
 * like count_wrap_texture_words does. */
static unsigned captured_register_words(const struct capture_model *model, uint32_t reg,
                                        uint32_t *words, unsigned limit)
{
    size_t stream = 0U;
    unsigned count = 0U;

    while (stream < model->submitted_bytes) {
        uint32_t dse_header = read_le32(model->submitted + stream);
        size_t parser = stream + 8U;
        size_t parser_end = parser + (dse_header & 0x0fffffffU);

        assert((dse_header & 0xf0000000U) == 0x90000000U &&
               parser_end <= model->submitted_bytes);
        while (parser < parser_end) {
            uint32_t command = read_le32(model->submitted + parser);
            uint32_t kind = command & 0xf0000000U;

            if (kind == RIX_OP_RENDER_CONFIG) {
                if (command == (RIX_OP_RENDER_CONFIG | reg) && count < limit)
                    words[count++] = read_le32(model->submitted + parser + 4U);
                parser += 8U;
            } else if (kind == RIX_OP_FRAMEBUFFER) {
                parser += 4U;
            } else if (kind == RIX_OP_TRIANGLE_STREAM) {
                parser += 4U + (command & 0x3ffU);
            } else if (kind == RIX_OP_TEXTURE_STREAM) {
                parser += 4U + (size_t)(command & 0x7ffffU) * 4U;
            } else if (kind == RIX_OP_FOG_LUT_STREAM) {
                parser += 4U + (command & 0xffffU);
            } else {
                assert(!"unknown RasterIX parser command");
            }
        }
        assert(parser == parser_end);
        stream = parser_end;
    }
    return count;
}

/* The CPU frame shows every quad in its level's colour. */
static void check_lod_reference(const struct lod_quad *lod_quads)
{
    const uint32_t *color = minigl_raster_color_buffer();
    unsigned i, point;

    assert(color != NULL);
    for (i = 0U; i < LOD_QUADS; ++i) {
        const uint8_t *expected = lod_level_colors[lod_quads[i].level];
        unsigned left = LOD_QUAD_LEFT + i * LOD_QUAD_STEP;

        for (point = 0U; point < 5U; ++point) {
            unsigned x = point == 0U ? left + 8U : point == 1U ? left + LOD_QUAD_PIXELS - 8U :
                         left + LOD_QUAD_PIXELS / 2U;
            unsigned y = point == 2U ? LOD_QUAD_TOP + 8U : point == 3U ?
                         LOD_QUAD_TOP + LOD_QUAD_PIXELS - 8U : LOD_QUAD_TOP + LOD_QUAD_PIXELS / 2U;
            uint32_t pixel = color[(HEIGHT - 1U - y) * WIDTH + x];

            assert((pixel >> 24U) == expected[0] && ((pixel >> 16U) & 0xffU) == expected[1] &&
                   ((pixel >> 8U) & 0xffU) == expected[2]);
        }
    }
}

/*
 * SCENE 9: combine_ext.  Five quads of GL_COMBINE functions that need the
 * COMBINE capability (CSR TEXTURE bit 2), each with its own environment and
 * the constant colour (200, 100, 220, 64) / 255:
 *
 *   A  DOT3_RGB of the texture and the constant colour
 *   B  DOT3_RGBA_EXT of the texture and the primary colour, RGB_SCALE 4,
 *      which EXT dot3 ignores
 *   C  DOT3_RGB of the texture and the constant colour, RGB_SCALE 2
 *   D  MODULATE_ADD_ATI: texture * (1 - texture) + constant
 *   E  MODULATE_SIGNED_ADD_ATI with a ONE argument next to GL_CONSTANT
 *      (texture + constant - 0.5) and MODULATE_SUBTRACT_ATI alpha
 *      (texture alpha - constant alpha), blended
 *
 * A to D sample an opaque 4x4 texture whose components RGB565 holds
 * exactly, so it is stored as RGB565 without loss; E samples an RGBA texture
 * of multiples of 17, which RGBA4444 holds exactly.  The primary colour is
 * white.  Each quad is 112 pixels square, 28 pixels per texel.
 */
#define COMBINE_QUADS 5U
#define COMBINE_QUAD_PIXELS 112U
#define COMBINE_QUAD_STEP 124U
#define COMBINE_QUAD_LEFT 16U
#define COMBINE_QUAD_TOP 184U
#define COMBINE_ONE 0x3f800000U
#define COMBINE_TWO 0x40000000U
#define COMBINE_FOUR 0x40800000U

struct combine_quad {
    uint32_t texture;
    uint32_t values[17]; /* MW_TEXTURE_COMBINE: unit, functions, sources, operands, scales */
    uint32_t ext;        /* render-config register 21 */
    int blend;
};

static const struct combine_quad combine_quads[COMBINE_QUADS] = {
    { 1U, { 0U, MW_GL_DOT3_RGB, MW_GL_REPLACE,
            MW_GL_TEXTURE0, MW_GL_CONSTANT, MW_GL_PREVIOUS,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, COMBINE_ONE, COMBINE_ONE },
      0x000U, 0 },
    { 1U, { 0U, MW_GL_DOT3_RGBA_EXT, MW_GL_REPLACE,
            MW_GL_TEXTURE0, MW_GL_PRIMARY_COLOR, MW_GL_PREVIOUS,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, COMBINE_FOUR, COMBINE_FOUR },
      0x000U, 0 },
    { 1U, { 0U, MW_GL_DOT3_RGB, MW_GL_REPLACE,
            MW_GL_TEXTURE0, MW_GL_CONSTANT, MW_GL_PREVIOUS,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, COMBINE_TWO, COMBINE_ONE },
      0x000U, 0 },
    { 1U, { 0U, MW_GL_MODULATE_ADD_ATI, MW_GL_REPLACE,
            MW_GL_TEXTURE0, MW_GL_CONSTANT, MW_GL_TEXTURE0,
            MW_GL_TEXTURE0, MW_GL_PREVIOUS, MW_GL_PREVIOUS,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_ONE_MINUS_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, COMBINE_ONE, COMBINE_ONE },
      0x001U, 0 },
    { 2U, { 0U, MW_GL_MODULATE_SIGNED_ADD_ATI, MW_GL_MODULATE_SUBTRACT_ATI,
            MW_GL_TEXTURE0, MW_GL_CONSTANT, MW_GL_ONE,
            MW_GL_TEXTURE0, MW_GL_CONSTANT, MW_GL_ONE,
            MW_GL_SRC_COLOR, MW_GL_SRC_COLOR, MW_GL_SRC_COLOR,
            MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, MW_GL_SRC_ALPHA, COMBINE_ONE, COMBINE_ONE },
      0x24eU, 1 },
};

static int scene_reports_combine(const char *name)
{
    return strcmp(name, "combine_ext") == 0;
}

static uint8_t expand5(unsigned k) { return (uint8_t)((k << 3) | (k >> 2)); }
static uint8_t expand6(unsigned k) { return (uint8_t)((k << 2) | (k >> 4)); }

static void put_combine_state(uint8_t **cursor, const uint32_t values[17])
{
    uint8_t *q = *cursor;
    unsigned i;

    mw_put_be32(q, MW_STATE);
    mw_put_be32(q + 4, 8U + 17U * 4U);
    mw_put_be32(q + 8, MW_TEXTURE_COMBINE);
    mw_put_be32(q + 12, 17U);
    for (i = 0U; i < 17U; ++i)
        mw_put_be32(q + 16U + i * 4U, values[i]);
    *cursor = q + 16U + 17U * 4U;
}

static void put_env_color(uint8_t **cursor, const uint8_t rgba[4])
{
    uint8_t *q = *cursor;
    unsigned i;

    mw_put_be32(q, MW_STATE);
    mw_put_be32(q + 4, 28U);
    mw_put_be32(q + 8, MW_TEXTURE_ENV_COLOR);
    mw_put_be32(q + 12, 5U);
    mw_put_be32(q + 16, 0U);
    for (i = 0U; i < 4U; ++i)
        mw_put_bef(q + 20U + i * 4U, (float)rgba[i] / 255.0f);
    *cursor = q + 36;
}

static void put_combine_quad(uint8_t **cursor, const struct combine_quad *quad, unsigned index,
                             unsigned *commands)
{
    static const float lo = 0.001953125f, hi = 0.998046875f;
    float x0 = (float)(COMBINE_QUAD_LEFT + index * COMBINE_QUAD_STEP) / 320.0f - 1.0f;
    float x1 = x0 + (float)COMBINE_QUAD_PIXELS / 320.0f;
    float y0 = 1.0f - (float)(COMBINE_QUAD_TOP + COMBINE_QUAD_PIXELS) / 240.0f;
    float y1 = 1.0f - (float)COMBINE_QUAD_TOP / 240.0f;
    uint8_t *q = *cursor;

    put_texture_stage(&q, 0U, quad->texture, 1U, MW_GL_COMBINE);
    put_combine_state(&q, quad->values);
    put_state_u32(&q, MW_BLEND, quad->blend ? 1U : 0U);
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 6U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex(&q, x0, y0, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, lo, lo, 0.0f, 0.0f);
    put_vertex(&q, x1, y0, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, hi, lo, 0.0f, 0.0f);
    put_vertex(&q, x1, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, hi, hi, 0.0f, 0.0f);
    put_vertex(&q, x0, y0, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, lo, lo, 0.0f, 0.0f);
    put_vertex(&q, x1, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, hi, hi, 0.0f, 0.0f);
    put_vertex(&q, x0, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, lo, hi, 0.0f, 0.0f);
    *commands += 4U;
    *cursor = q;
}

static void submit_combine_ext(mw_ctx *c)
{
    static const uint8_t constant[4] = { 200U, 100U, 220U, 64U };
    static uint8_t upload[4096];
    static uint8_t draw[16 * 1024];
    uint8_t opaque[4 * 4 * 4], translucent[4 * 4 * 4];
    uint8_t *q = packet_init(upload, 6U);
    unsigned i, commands = 0U;

    for (i = 0U; i < 16U; ++i) {
        opaque[i * 4U] = expand5((i * 7U + 3U) % 32U);
        opaque[i * 4U + 1U] = expand6((i * 13U + 5U) % 64U);
        opaque[i * 4U + 2U] = expand5((i * 11U + 17U) % 32U);
        opaque[i * 4U + 3U] = 255U;
        translucent[i * 4U] = (uint8_t)(17U * ((i * 5U + 1U) % 16U));
        translucent[i * 4U + 1U] = (uint8_t)(17U * ((i * 3U + 7U) % 16U));
        translucent[i * 4U + 2U] = (uint8_t)(17U * ((i * 9U + 2U) % 16U));
        translucent[i * 4U + 3U] = (uint8_t)(17U * ((i * 7U + 4U) % 16U));
    }
    put_texture_image(&q, 1U, 4U, 4U, opaque);
    put_texture_filter(&q, 1U, 0x2801U, 0x2600U);
    put_texture_filter(&q, 1U, 0x2800U, 0x2600U);
    put_texture_image(&q, 2U, 4U, 4U, translucent);
    put_texture_filter(&q, 2U, 0x2801U, 0x2600U);
    put_texture_filter(&q, 2U, 0x2800U, 0x2600U);
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);

    q = draw + 16;
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.4f); mw_put_bef(q + 16, 0.4f); mw_put_bef(q + 20, 0.45f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_texture_stage(&q, 1U, 0U, 0U, 0x1e01U);
    put_env_color(&q, constant);
    put_blend_factors(&q, 0x0302U, 0x0303U);
    put_state_u32(&q, MW_DEPTH_TEST, 1U);
    put_state_u32(&q, MW_DEPTH_FUNC, 0x0203U);
    put_state_u32(&q, MW_DEPTH_MASK, 1U);
    commands = 7U;
    for (i = 0U; i < COMBINE_QUADS; ++i)
        put_combine_quad(&q, &combine_quads[i], i, &commands);
    (void)packet_init(draw, commands);
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

#define GLQUAKE_WORLD_TEXTURE 11U
#define GLQUAKE_LIGHTMAP_TEXTURE 12U
#define GLQUAKE_ALIAS_TEXTURE 13U
#define GLQUAKE_HUD_TEXTURE 14U

static void submit_glquake_textures(mw_ctx *c)
{
    static uint8_t packet[8192];
    uint8_t world[8U * 8U * 4U];
    uint8_t lightmap[8U * 8U * 4U];
    uint8_t alias[8U * 8U * 4U];
    uint8_t hud[8U * 8U * 4U];
    uint8_t *q;
    unsigned x;
    unsigned y;

    /* The RasterIX-rendered world uses uniform texels (see
     * submit_plain_textured); the CPU-only alias and HUD keep patterns. */
    for (y = 0U; y < 8U; ++y) {
        for (x = 0U; x < 8U; ++x) {
            size_t offset = (y * 8U + x) * 4U;
            int check = ((x >> 1U) ^ (y >> 1U)) & 1U;
            world[offset] = 66U;
            world[offset + 1U] = 99U;
            world[offset + 2U] = 165U;
            world[offset + 3U] = 255U;
            lightmap[offset] = 192U;
            lightmap[offset + 1U] = 192U;
            lightmap[offset + 2U] = 192U;
            lightmap[offset + 3U] = 255U;
            alias[offset] = check ? 230U : 80U;
            alias[offset + 1U] = check ? 80U : 190U;
            alias[offset + 2U] = 48U;
            alias[offset + 3U] = 255U;
            hud[offset] = 255U;
            hud[offset + 1U] = (uint8_t)(160U + y * 8U);
            hud[offset + 2U] = 32U;
            hud[offset + 3U] = (x == 0U || y == 0U || x == 7U || y == 7U) ? 0U : 255U;
        }
    }

    q = packet_init(packet, 12U);
    put_texture_image(&q, GLQUAKE_WORLD_TEXTURE, 8U, 8U, world);
    put_texture_filter(&q, GLQUAKE_WORLD_TEXTURE, 0x2801U, 0x2600U);
    put_texture_filter(&q, GLQUAKE_WORLD_TEXTURE, 0x2800U, 0x2600U);
    put_texture_image(&q, GLQUAKE_LIGHTMAP_TEXTURE, 8U, 8U, lightmap);
    put_texture_filter(&q, GLQUAKE_LIGHTMAP_TEXTURE, 0x2801U, 0x2600U);
    put_texture_filter(&q, GLQUAKE_LIGHTMAP_TEXTURE, 0x2800U, 0x2600U);
    put_texture_image(&q, GLQUAKE_ALIAS_TEXTURE, 8U, 8U, alias);
    put_texture_filter(&q, GLQUAKE_ALIAS_TEXTURE, 0x2801U, 0x2600U);
    put_texture_filter(&q, GLQUAKE_ALIAS_TEXTURE, 0x2800U, 0x2600U);
    put_texture_image(&q, GLQUAKE_HUD_TEXTURE, 8U, 8U, hud);
    put_texture_filter(&q, GLQUAKE_HUD_TEXTURE, 0x2801U, 0x2600U);
    put_texture_filter(&q, GLQUAKE_HUD_TEXTURE, 0x2800U, 0x2600U);
    packet_finish(packet, q);
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
}

static void submit_glquake_world(mw_ctx *c)
{
    static uint8_t packet[4096];
    uint8_t *q = packet_init(packet, 7U);
    uint32_t payload_bytes = 8U + 6U * 76U;

    mw_put_be32(q, MW_CLEAR);
    mw_put_be32(q + 4, 24U);
    mw_put_be32(q + 8, 3U);
    mw_put_bef(q + 12, 0.0f);
    mw_put_bef(q + 16, 0.0f);
    mw_put_bef(q + 20, 0.0f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;

    put_texture_stage(&q, 0U, GLQUAKE_WORLD_TEXTURE, 1U, 0x1e01U);
    put_texture_stage(&q, 1U, GLQUAKE_LIGHTMAP_TEXTURE, 1U, 0x2100U);
    put_state_u32(&q, MW_DEPTH_TEST, 1U);
    put_state_u32(&q, MW_DEPTH_FUNC, 0x0203U);
    put_state_u32(&q, MW_DEPTH_MASK, 1U);

    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, payload_bytes);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex(&q, -0.95f, -0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.0625f, 0.0625f, 0.0625f, 0.0625f);
    put_vertex(&q, 0.95f, -0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.9375f, 0.0625f, 0.9375f, 0.0625f);
    put_vertex(&q, 0.95f, 0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.9375f, 0.9375f, 0.9375f, 0.9375f);
    put_vertex(&q, -0.95f, -0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.0625f, 0.0625f, 0.0625f, 0.0625f);
    put_vertex(&q, 0.95f, 0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.9375f, 0.9375f, 0.9375f, 0.9375f);
    put_vertex(&q, -0.95f, 0.85f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.0625f, 0.9375f, 0.0625f, 0.9375f);

    packet_finish(packet, q);
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
}

static void submit_glquake_alias(mw_ctx *c)
{
    static uint8_t packet[4096];
    uint8_t *q = packet_init(packet, 11U);
    uint32_t payload_bytes = 8U + 12U * 76U;

    put_texture_stage(&q, 1U, 0U, 0U, 0x1e01U);
    put_texture_stage(&q, 0U, GLQUAKE_ALIAS_TEXTURE, 1U, 0x2100U);
    /* Polygon offset draws on RasterIX. Fog does not here: this scene loads
     * no projection, which is orthographic, and the model's centre lies at
     * another eye distance than its rim, so fog (density 0 changes no colour)
     * hands this draw and the rest of the frame to the CPU. */
    put_state_u32(&q, MW_DEPTH_TEST, 1U);
    put_state_u32(&q, MW_DEPTH_FUNC, 0x0203U);
    put_state_u32(&q, MW_DEPTH_MASK, 1U);
    put_state_u32(&q, MW_BLEND, 0U);
    put_state_float2(&q, MW_POLYGON_OFFSET, 1.0f, 1.0f);
    put_state_u32(&q, MW_OFFSET_FILL, 1U);
    put_state_words(&q, MW_FOG_PARAMS, (const uint32_t[]){ 0U, 0U, 0x3f800000U }, 3U);
    put_state_u32(&q, MW_FOG, 1U);

    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, payload_bytes);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 12U);
    q += 16;
#define ALIAS_VERTEX(px, py, s, t, r, g, b) \
    put_vertex(&q, px, py, (px) == 0.0f && (py) == 0.0f ? -0.45f : -0.4f, r, g, b, 1.0f, s, t, \
               0.0f, 0.0f)
    ALIAS_VERTEX(0.0f, 0.55f, 0.5f, 0.0625f, 1.0f, 0.9f, 0.8f);
    ALIAS_VERTEX(-0.34f, -0.2f, 0.0625f, 0.9375f, 0.7f, 0.8f, 1.0f);
    ALIAS_VERTEX(0.0f, 0.0f, 0.5f, 0.5f, 1.0f, 1.0f, 1.0f);
    ALIAS_VERTEX(-0.34f, -0.2f, 0.0625f, 0.9375f, 0.7f, 0.8f, 1.0f);
    ALIAS_VERTEX(0.0f, -0.58f, 0.5f, 0.9375f, 1.0f, 0.8f, 0.7f);
    ALIAS_VERTEX(0.0f, 0.0f, 0.5f, 0.5f, 1.0f, 1.0f, 1.0f);
    ALIAS_VERTEX(0.0f, -0.58f, 0.5f, 0.9375f, 1.0f, 0.8f, 0.7f);
    ALIAS_VERTEX(0.34f, -0.2f, 0.9375f, 0.9375f, 0.8f, 1.0f, 0.7f);
    ALIAS_VERTEX(0.0f, 0.0f, 0.5f, 0.5f, 1.0f, 1.0f, 1.0f);
    ALIAS_VERTEX(0.34f, -0.2f, 0.9375f, 0.9375f, 0.8f, 1.0f, 0.7f);
    ALIAS_VERTEX(0.0f, 0.55f, 0.5f, 0.0625f, 1.0f, 0.9f, 0.8f);
    ALIAS_VERTEX(0.0f, 0.0f, 0.5f, 0.5f, 1.0f, 1.0f, 1.0f);
#undef ALIAS_VERTEX

    packet_finish(packet, q);
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
}

static void submit_glquake_particles(mw_ctx *c)
{
    static uint8_t packet[2048];
    uint8_t *q = packet_init(packet, 8U);
    uint32_t payload_bytes = 8U + 9U * 76U;

    put_state_u32(&q, MW_FOG, 0U);
    put_state_u32(&q, MW_OFFSET_FILL, 0U);
    put_state_float2(&q, MW_POLYGON_OFFSET, 0.0f, 0.0f);
    put_texture_stage(&q, 0U, 0U, 0U, 0x1e01U);
    put_state_u32(&q, MW_DEPTH_MASK, 0U);
    put_state_u32(&q, MW_BLEND, 1U);
    put_blend_factors(&q, 0x0302U, 0x0303U);

    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, payload_bytes);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 9U);
    q += 16;
#define PARTICLE(px, py, r, g, b) do { \
    put_vertex(&q, (px) - 0.06f, (py) - 0.05f, -0.6f, r, g, b, 0.55f, 0.0f, 0.0f, 0.0f, 0.0f); \
    put_vertex(&q, (px) + 0.06f, (py) - 0.05f, -0.6f, r, g, b, 0.55f, 0.0f, 0.0f, 0.0f, 0.0f); \
    put_vertex(&q, (px), (py) + 0.07f, -0.6f, r, g, b, 0.55f, 0.0f, 0.0f, 0.0f, 0.0f); \
} while (0)
    PARTICLE(-0.55f, 0.20f, 1.0f, 0.2f, 0.1f);
    PARTICLE(0.52f, 0.28f, 0.1f, 0.8f, 1.0f);
    PARTICLE(0.43f, -0.45f, 1.0f, 0.8f, 0.1f);
#undef PARTICLE

    packet_finish(packet, q);
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
}

static void submit_glquake_hud(mw_ctx *c)
{
    static uint8_t packet[2048];
    uint8_t *q = packet_init(packet, 6U);
    uint32_t payload_bytes = 8U + 6U * 76U;

    put_state_u32(&q, MW_BLEND, 0U);
    put_state_u32(&q, MW_DEPTH_TEST, 0U);
    put_texture_stage(&q, 0U, GLQUAKE_HUD_TEXTURE, 1U, 0x1e01U);
    put_state_u32(&q, MW_ALPHA_TEST, 1U);
    put_state_u32_float(&q, MW_ALPHA_FUNC, 0x0204U, 0.5f);

    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, payload_bytes);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex(&q, -0.90f, 0.67f, -0.9f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.0625f, 0.0625f, 0.0f, 0.0f);
    put_vertex(&q, -0.25f, 0.67f, -0.9f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.9375f, 0.0625f, 0.0f, 0.0f);
    put_vertex(&q, -0.25f, 0.90f, -0.9f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.9375f, 0.9375f, 0.0f, 0.0f);
    put_vertex(&q, -0.90f, 0.67f, -0.9f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.0625f, 0.0625f, 0.0f, 0.0f);
    put_vertex(&q, -0.25f, 0.90f, -0.9f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.9375f, 0.9375f, 0.0f, 0.0f);
    put_vertex(&q, -0.90f, 0.90f, -0.9f, 1.0f, 1.0f, 1.0f, 1.0f,
               0.0625f, 0.9375f, 0.0f, 0.0f);

    packet_finish(packet, q);
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
}

static void submit_glquake_like(mw_ctx *c)
{
    submit_glquake_textures(c);
    submit_glquake_world(c);
    submit_glquake_alias(c);
    submit_glquake_particles(c);
    submit_glquake_hud(c);
    (void)minigl_raster_finish();
}

/*
 * SCENE secondary_light: lighting with GL_SEPARATE_SPECULAR_COLOR and the
 * depth test on (LEQUAL, writes).  A smooth-shaded quad, a flat-shaded quad in
 * front of its right side, and a smooth quad under a MODULATE texture, each
 * with a normal per corner so the primary and the secondary colour both vary.
 * RasterIX draws every quad in two passes: the quad, then its secondary
 * colour added with ONE, ONE where the depth equals the first pass's.  The
 * CPU frame adds the colour once, before the single RGB565 conversion.
 * secondary_light_single is the same scene with GL_SINGLE_COLOR, one pass, and
 * without flat shading (RasterIX draws a draw without the secondary colour
 * smooth whatever the shade model).  It shows the difference between the CPU
 * and RasterIX frames that the second pass does not cause.
 *
 * SCENE secondary_less: secondary_light with LESS, which RasterIX draws the
 * other way round: per triangle the secondary colour first, with no depth
 * write, then the quad added with ONE, ONE, both with LESS against the same
 * stored depth.  The flat quad is then drawn once more where it is,
 * untextured: every fragment ties with the stored depth and fails LESS, so
 * the frame must not change.  An EQUAL second pass would have added its
 * secondary colour there.
 */
#define SECONDARY_TEXTURE 1U
#define SECONDARY_DRAWS 3U

static uint32_t float_bits(float value)
{
    uint32_t bits;

    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

/* Five commands: one white directional light, a material with a strong
 * specular term, a dim global ambient and the colour control. */
static void put_secondary_lighting(uint8_t **cursor, int separate)
{
    uint32_t w[26];
    unsigned k;

    put_state_u32(cursor, MW_LIGHTING, 1U);
    memset(w, 0, sizeof(w));
    w[1] = 1U;
    w[2] = w[3] = w[4] = float_bits(0.15f);
    w[5] = float_bits(1.0f);
    for (k = 6U; k < 14U; ++k)
        w[k] = float_bits(1.0f);
    w[14] = float_bits(-0.4f);
    w[15] = float_bits(0.5f);
    w[16] = float_bits(0.76f); /* w = 0: directional */
    w[20] = float_bits(-1.0f);
    w[22] = float_bits(180.0f);
    w[23] = float_bits(1.0f);
    put_state_words(cursor, MW_LIGHT, w, 26U);
    memset(w, 0, sizeof(w));
    w[1] = w[2] = w[3] = float_bits(0.4f);
    w[4] = float_bits(1.0f);
    w[5] = float_bits(0.55f);
    w[6] = float_bits(0.5f);
    w[7] = float_bits(0.45f);
    w[8] = float_bits(1.0f);
    w[9] = w[10] = float_bits(0.8f);
    w[11] = float_bits(0.7f);
    w[12] = float_bits(1.0f);
    w[16] = float_bits(1.0f);
    w[17] = float_bits(12.0f);
    put_state_words(cursor, MW_MATERIAL, w, 18U);
    memset(w, 0, sizeof(w));
    w[0] = w[1] = w[2] = float_bits(0.2f);
    w[3] = float_bits(1.0f);
    put_state_words(cursor, MW_LIGHT_MODEL, w, 6U);
    put_state_u32(cursor, MW_LIGHT_MODEL_COLOR_CONTROL,
                  separate ? MW_GL_SEPARATE_SPECULAR_COLOR : MW_GL_SINGLE_COLOR);
}

static void put_lit_vertex(uint8_t **cursor, float x, float y, float z, float s, float t,
                           float nx, float ny, float nz)
{
    put_vertex(cursor, x, y, z, 1.0f, 1.0f, 1.0f, 1.0f, s, t, 0.0f, 0.0f);
    mw_put_bef(*cursor - 12, nx);
    mw_put_bef(*cursor - 8, ny);
    mw_put_bef(*cursor - 4, nz);
}

/* One GL_TRIANGLES draw of two triangles; the normal of each corner leans
 * away from the quad's centre. */
static void put_lit_quad(uint8_t **cursor, float x0, float y0, float x1, float y1, float z)
{
    const float lean = 0.5f, up = 0.70710678f;
    uint8_t *q = *cursor;

    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 6U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_lit_vertex(&q, x0, y0, z, 0.001953125f, 0.001953125f, -lean, -lean, up);
    put_lit_vertex(&q, x1, y0, z, 0.998046875f, 0.001953125f, lean, -lean, up);
    put_lit_vertex(&q, x1, y1, z, 0.998046875f, 0.998046875f, lean, lean, up);
    put_lit_vertex(&q, x0, y0, z, 0.001953125f, 0.001953125f, -lean, -lean, up);
    put_lit_vertex(&q, x1, y1, z, 0.998046875f, 0.998046875f, lean, lean, up);
    put_lit_vertex(&q, x0, y1, z, 0.001953125f, 0.998046875f, -lean, lean, up);
    *cursor = q;
}

static void submit_secondary_light(mw_ctx *c, int separate, int less)
{
    static uint8_t upload[32 * 1024];
    static uint8_t draw[8192];
    static uint8_t texel[64 * 64 * 4];
    uint8_t *q = packet_init(upload, 3);
    unsigned index;

    /* One texel value that RGB565 stores exactly, so the texture adds no
     * quantization of its own to the comparison. */
    for (index = 0U; index < 64U * 64U; ++index) {
        texel[index * 4U] = 198U;
        texel[index * 4U + 1U] = 134U;
        texel[index * 4U + 2U] = 66U;
        texel[index * 4U + 3U] = 255U;
    }
    put_texture_image(&q, SECONDARY_TEXTURE, 64U, 64U, texel);
    put_texture_filter(&q, SECONDARY_TEXTURE, 0x2801U, 0x2600U);
    put_texture_filter(&q, SECONDARY_TEXTURE, 0x2800U, 0x2600U);
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);

    q = packet_init(draw, less ? 20U : 17U);
    mw_put_be32(q, MW_CLEAR);
    mw_put_be32(q + 4, 24U);
    mw_put_be32(q + 8, 3U);
    mw_put_bef(q + 12, 0.02f);
    mw_put_bef(q + 16, 0.03f);
    mw_put_bef(q + 20, 0.06f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_state_u32(&q, MW_DEPTH_TEST, 1U);
    put_state_u32(&q, MW_DEPTH_FUNC, less ? 0x0201U : 0x0203U);
    put_state_u32(&q, MW_DEPTH_MASK, 1U);
    put_secondary_lighting(&q, separate);
    /* Smooth, far. */
    put_state_u32(&q, MW_SHADE_MODEL, 0x1d01U);
    put_texture_stage(&q, 0U, SECONDARY_TEXTURE, 0U, 0x2100U);
    put_lit_quad(&q, -0.9f, -0.6f, -0.1f, 0.6f, 0.2f);
    /* Flat, in front of the right side of the first. */
    put_state_u32(&q, MW_SHADE_MODEL, separate ? 0x1d00U : 0x1d01U);
    put_lit_quad(&q, -0.5f, -0.3f, 0.3f, 0.8f, -0.2f);
    /* Smooth and textured. */
    put_state_u32(&q, MW_SHADE_MODEL, 0x1d01U);
    put_texture_stage(&q, 0U, SECONDARY_TEXTURE, 1U, 0x2100U);
    put_lit_quad(&q, 0.35f, -0.7f, 0.9f, 0.5f, 0.0f);
    if (less) {
        /* The flat quad again, untextured: every fragment ties and fails. */
        put_state_u32(&q, MW_SHADE_MODEL, 0x1d00U);
        put_texture_stage(&q, 0U, SECONDARY_TEXTURE, 0U, 0x2100U);
        put_lit_quad(&q, -0.5f, -0.3f, 0.3f, 0.8f, -0.2f);
    }
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/*
 * SCENE flat_shading: GL_FLAT with a colour per vertex.  A triangle strip, a
 * fan and a triangle list; each triangle takes the colour of its last vertex
 * on the CPU, so every one is a single colour.  Interpolating the vertex
 * colours, as RasterIX did without the secondary colour, would show
 * gradients.
 */
static void put_object_header(uint8_t **cursor, uint32_t mode, uint32_t count)
{
    uint8_t *q = *cursor;

    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + count * 76U);
    mw_put_be32(q + 8, mode);
    mw_put_be32(q + 12, count);
    *cursor = q + 16;
}

static void submit_flat_shading(mw_ctx *c)
{
    static uint8_t draw[8192];
    static const float colors[5][3] = {
        { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f },
        { 1.0f, 1.0f, 0.0f }, { 0.0f, 1.0f, 1.0f }
    };
    static const float strip[5][2] = {
        { -0.9f, -0.8f }, { -0.9f, 0.0f }, { -0.6f, -0.8f }, { -0.6f, 0.0f }, { -0.3f, -0.8f }
    };
    static const float fan[5][2] = {
        { 0.3f, -0.35f }, { 0.9f, -0.35f }, { 0.8f, 0.4f }, { 0.3f, 0.8f }, { -0.2f, 0.3f }
    };
    static const float list[6][2] = {
        { -0.1f, -0.9f }, { 0.4f, -0.9f }, { 0.15f, -0.5f },
        { 0.5f, -0.9f }, { 0.95f, -0.9f }, { 0.7f, -0.5f }
    };
    uint8_t *q = packet_init(draw, 5U);
    unsigned i;

    mw_put_be32(q, MW_CLEAR);
    mw_put_be32(q + 4, 24U);
    mw_put_be32(q + 8, 3U);
    mw_put_bef(q + 12, 0.02f);
    mw_put_bef(q + 16, 0.03f);
    mw_put_bef(q + 20, 0.06f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_state_u32(&q, MW_SHADE_MODEL, 0x1d00U);
    put_object_header(&q, 5U, 5U);
    for (i = 0U; i < 5U; ++i)
        put_vertex(&q, strip[i][0], strip[i][1], 0.0f, colors[i][0], colors[i][1],
                   colors[i][2], 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    put_object_header(&q, 6U, 5U);
    for (i = 0U; i < 5U; ++i)
        put_vertex(&q, fan[i][0], fan[i][1], 0.0f, colors[i][0], colors[i][1],
                   colors[i][2], 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    put_object_header(&q, 4U, 6U);
    for (i = 0U; i < 6U; ++i)
        put_vertex(&q, list[i][0], list[i][1], 0.0f, colors[(i + 1U) % 5U][0],
                   colors[(i + 1U) % 5U][1], colors[(i + 1U) % 5U][2], 1.0f,
                   0.0f, 0.0f, 0.0f, 0.0f);
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/*
 * SCENE replace_rgb_alpha: GL_REPLACE with blending over a background.  The
 * left quad has an RGB texture, so its alpha is the vertex alpha (0.5) as on
 * the CPU; RGB565 storage alone would make it opaque.  The right quad has an
 * RGBA texture with alpha 0x88, which replaces the vertex alpha (0.25).
 */
static void put_solid_texture(uint8_t **cursor, uint32_t name, uint32_t internal,
                             const uint8_t rgba[4])
{
    uint8_t texels[8 * 8 * 4];
    uint8_t *q = *cursor;
    unsigned i;

    for (i = 0U; i < 64U; ++i)
        memcpy(texels + i * 4U, rgba, 4U);
    mw_put_be32(q, MW_TEXTURE_IMAGE_RAW);
    mw_put_be32(q + 4, 56U + sizeof(texels));
    mw_put_be32(q + 8, name);
    mw_put_be32(q + 12, 0U);
    mw_put_be32(q + 16, internal);
    mw_put_be32(q + 20, 8U);
    mw_put_be32(q + 24, 8U);
    mw_put_be32(q + 28, 0x1908U);
    mw_put_be32(q + 32, 0x1401U);
    mw_put_be32(q + 36, 4U);
    mw_put_be32(q + 40, 0U);
    mw_put_be32(q + 44, 0U);
    mw_put_be32(q + 48, 0U);
    mw_put_be32(q + 52, 0U);
    mw_put_be32(q + 56, 0U);
    mw_put_be32(q + 60, sizeof(texels));
    memcpy(q + 64, texels, sizeof(texels));
    *cursor = q + 8U + 56U + sizeof(texels);
    put_texture_filter(cursor, name, 0x2801U, 0x2600U);
    put_texture_filter(cursor, name, 0x2800U, 0x2600U);
}

static void put_replace_quad(uint8_t **cursor, uint32_t name, float x0, float x1, float alpha)
{
    uint8_t *q = *cursor;

    put_texture_stage(&q, 0U, name, 1U, 0x1e01U);
    put_object_header(&q, 4U, 6U);
    put_vertex(&q, x0, -0.8f, 0.0f, 1.0f, 1.0f, 1.0f, alpha, 0.125f, 0.125f, 0.0f, 0.0f);
    put_vertex(&q, x1, -0.8f, 0.0f, 1.0f, 1.0f, 1.0f, alpha, 0.875f, 0.125f, 0.0f, 0.0f);
    put_vertex(&q, x1, 0.8f, 0.0f, 1.0f, 1.0f, 1.0f, alpha, 0.875f, 0.875f, 0.0f, 0.0f);
    put_vertex(&q, x0, -0.8f, 0.0f, 1.0f, 1.0f, 1.0f, alpha, 0.125f, 0.125f, 0.0f, 0.0f);
    put_vertex(&q, x1, 0.8f, 0.0f, 1.0f, 1.0f, 1.0f, alpha, 0.875f, 0.875f, 0.0f, 0.0f);
    put_vertex(&q, x0, 0.8f, 0.0f, 1.0f, 1.0f, 1.0f, alpha, 0.125f, 0.875f, 0.0f, 0.0f);
    *cursor = q;
}

static void submit_replace_rgb_alpha(mw_ctx *c)
{
    static uint8_t upload[8192];
    static uint8_t draw[8192];
    static const uint8_t rgb_texel[4] = { 198U, 132U, 66U, 255U };
    static const uint8_t rgba_texel[4] = { 204U, 68U, 34U, 136U };
    uint8_t *q = packet_init(upload, 6U);

    put_solid_texture(&q, 1U, 3U, rgb_texel);
    put_solid_texture(&q, 2U, 4U, rgba_texel);
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);

    q = packet_init(draw, 8U);
    mw_put_be32(q, MW_CLEAR);
    mw_put_be32(q + 4, 24U);
    mw_put_be32(q + 8, 3U);
    mw_put_bef(q + 12, 0.2f);
    mw_put_bef(q + 16, 0.5f);
    mw_put_bef(q + 20, 0.3f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_texture_stage(&q, 1U, 0U, 0U, 0x1e01U);
    put_blend_factors(&q, 0x0302U, 0x0303U);
    put_state_u32(&q, MW_BLEND, 1U);
    put_replace_quad(&q, 1U, -0.9f, -0.1f, 0.5f);
    put_replace_quad(&q, 2U, 0.1f, 0.9f, 0.25f);
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/* Direction on `face` whose projection is (s, t), major axis 1. */
static void cube_face_dir(int face, float s, float t, float d[3])
{
    float sc = 2.0f * s - 1.0f;
    float tc = 2.0f * t - 1.0f;

    d[0] = d[1] = d[2] = 0.0f;
    switch (face) {
    case 0: d[0] = 1.0f; d[2] = -sc; d[1] = -tc; break;
    case 1: d[0] = -1.0f; d[2] = sc; d[1] = -tc; break;
    case 2: d[1] = 1.0f; d[0] = sc; d[2] = tc; break;
    case 3: d[1] = -1.0f; d[0] = sc; d[2] = -tc; break;
    case 4: d[2] = 1.0f; d[0] = sc; d[1] = -tc; break;
    default: d[2] = -1.0f; d[0] = -sc; d[1] = -tc; break;
    }
}

static void put_cube_vertex(uint8_t **cursor, float x, float y, float z, float w,
                            const float d[3])
{
    uint8_t *q = *cursor;

    mw_put_bef(q, x);
    mw_put_bef(q + 4, y);
    mw_put_bef(q + 8, z);
    mw_put_bef(q + 12, w);
    mw_put_bef(q + 16, 1.0f);
    mw_put_bef(q + 20, 1.0f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    mw_put_bef(q + 32, d[0]);
    mw_put_bef(q + 36, d[1]);
    mw_put_bef(q + 40, d[2]);
    mw_put_bef(q + 44, 1.0f);
    mw_put_bef(q + 60, 1.0f);
    mw_put_bef(q + 72, 1.0f);
    *cursor = q + 76;
}

static void put_cube_quad(uint8_t **cursor, int face, float x0, float y0, float x1, float y1,
                          float w0, float w1)
{
    float d00[3], d10[3], d11[3], d01[3];
    uint8_t *q = *cursor;

    cube_face_dir(face, 0.15f, 0.15f, d00);
    cube_face_dir(face, 0.85f, 0.15f, d10);
    cube_face_dir(face, 0.85f, 0.85f, d11);
    cube_face_dir(face, 0.15f, 0.85f, d01);
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 6U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_cube_vertex(&q, x0, y0, -0.5f, w0, d00);
    put_cube_vertex(&q, x1, y0, -0.5f, w0, d10);
    put_cube_vertex(&q, x1, y1, -0.5f, w1, d11);
    put_cube_vertex(&q, x0, y0, -0.5f, w0, d00);
    put_cube_vertex(&q, x1, y1, -0.5f, w1, d11);
    put_cube_vertex(&q, x0, y1, -0.5f, w1, d01);
    *cursor = q;
}

/* Six face images, a quad looking at each, a perspective quad inside +Z,
 * and one triangle whose vertices lie on +X, +Y and +Z. */
static void submit_cube_faces(mw_ctx *c)
{
    enum { N = 8 };
    static uint8_t upload[16 * 1024];
    static uint8_t draw[16 * 1024];
    uint8_t *q = packet_init(upload, 18U);
    unsigned face, x, y;


    for (face = 0U; face < 6U; ++face) {
        uint8_t texels[N * N * 4];
        uint8_t *image = q;

        for (y = 0U; y < N; ++y) {
            for (x = 0U; x < N; ++x) {
                uint8_t *p = texels + (y * N + x) * 4U;
                uint8_t ramp = (uint8_t)(32U + x * 24U);
                uint8_t ramp_y = (uint8_t)(16U + y * 24U);

                p[0] = p[1] = p[2] = 0U;
                p[face / 2U] = face == 0U || face == 2U || face == 4U ? ramp : ramp_y;
                if (face >= 2U)
                    p[(face / 2U + 1U) % 3U] = ramp_y;
                p[3] = 255U;
            }
        }
        mw_put_be32(image, MW_TEXTURE_CUBE_IMAGE_RAW);
        mw_put_be32(image + 4, 60U + sizeof(texels));
        mw_put_be32(image + 8, 1U);
        mw_put_be32(image + 12, face);
        mw_put_be32(image + 16, 0U);
        mw_put_be32(image + 20, 0x1908U);
        mw_put_be32(image + 24, N);
        mw_put_be32(image + 28, N);
        mw_put_be32(image + 32, 0x1908U);
        mw_put_be32(image + 36, 0x1401U);
        mw_put_be32(image + 40, 4U);
        mw_put_be32(image + 64, sizeof(texels));
        memcpy(image + 68, texels, sizeof(texels));
        q = image + 8U + 60U + sizeof(texels);
        put_texture_filter(&q, 1U, 0x2801U, 0x2600U);
        put_texture_filter(&q, 1U, 0x2800U, 0x2600U);
    }
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);

    q = packet_init(draw, 13U);
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.15f); mw_put_bef(q + 16, 0.15f); mw_put_bef(q + 20, 0.18f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_state_u32(&q, MW_DEPTH_TEST, 1U);
    put_state_u32(&q, MW_DEPTH_FUNC, 0x0203U);
    put_state_u32(&q, MW_DEPTH_MASK, 1U);
    put_texture_stage(&q, 0U, 1U, 2U, 0x1e01U);
    for (face = 0U; face < 6U; ++face) {
        float x0 = -0.95f + (float)face * 0.32f;

        put_cube_quad(&q, (int)face, x0, 0.42f, x0 + 0.28f, 0.92f, 1.0f, 1.0f);
    }
    /* Perspective, still inside +Z: the far edge has a larger w. */
    put_cube_quad(&q, 4, -0.85f, -0.85f, -0.15f, -0.15f, 1.0f, 2.5f);
    {
        float a[3] = { 1.0f, 0.2f, 0.0f };
        float b[3] = { 0.2f, 1.0f, 0.0f };
        float cdir[3] = { 0.0f, 0.0f, 1.0f };
        mw_put_be32(q, MW_DRAW_OBJECT);
        mw_put_be32(q + 4, 8U + 3U * 76U);
        mw_put_be32(q + 8, 4U);
        mw_put_be32(q + 12, 3U);
        q += 16;
        put_cube_vertex(&q, 0.15f, -0.85f, -0.5f, 1.0f, a);
        put_cube_vertex(&q, 0.85f, -0.85f, -0.5f, 1.0f, b);
        put_cube_vertex(&q, 0.50f, -0.15f, -0.5f, 1.0f, cdir);
    }
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/* L, LA and I gradients that RGB565 cannot hold, stored as LA88 when the
 * image reports TEXEL_LA. Nearest and linear, MODULATE and REPLACE, and one
 * blended LA quad so the alpha byte is in the colour. */
#define TEXEL_LA_L 1U
#define TEXEL_LA_LA 2U
#define TEXEL_LA_I 3U
#define TEXEL_LA_SIZE 8U

static void put_class_image(uint8_t **cursor, uint32_t name, uint32_t internal,
                            uint32_t format, unsigned pixel, const uint8_t *texels,
                            uint32_t source_bytes)
{
    uint8_t *q = *cursor;
    uint32_t payload = 56U + source_bytes;

    mw_put_be32(q, MW_TEXTURE_IMAGE_RAW);
    mw_put_be32(q + 4, payload);
    mw_put_be32(q + 8, name);
    mw_put_be32(q + 12, 0U);
    mw_put_be32(q + 16, internal);
    mw_put_be32(q + 20, TEXEL_LA_SIZE);
    mw_put_be32(q + 24, TEXEL_LA_SIZE);
    mw_put_be32(q + 28, format);
    mw_put_be32(q + 32, 0x1401U);
    mw_put_be32(q + 36, 1U);
    mw_put_be32(q + 40, 0U);
    mw_put_be32(q + 44, 0U);
    mw_put_be32(q + 48, 0U);
    mw_put_be32(q + 52, 0U);
    mw_put_be32(q + 56, 0U);
    mw_put_be32(q + 60, source_bytes);
    memcpy(q + 64, texels, source_bytes);
    *cursor = q + 8U + payload;
    (void)pixel;
}

static void put_screen_quad(uint8_t **cursor, float x0, float y0, float x1, float y1,
                            float red, float green, float blue)
{
    uint8_t *q = *cursor;
    uint32_t payload = 8U + 6U * 76U;

    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, payload);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex(&q, x0, y0, 0.0f, red, green, blue, 1.0f, 0.0625f, 0.0625f, 0.0f, 0.0f);
    put_vertex(&q, x1, y0, 0.0f, red, green, blue, 1.0f, 0.9375f, 0.0625f, 0.0f, 0.0f);
    put_vertex(&q, x1, y1, 0.0f, red, green, blue, 1.0f, 0.9375f, 0.9375f, 0.0f, 0.0f);
    put_vertex(&q, x0, y0, 0.0f, red, green, blue, 1.0f, 0.0625f, 0.0625f, 0.0f, 0.0f);
    put_vertex(&q, x1, y1, 0.0f, red, green, blue, 1.0f, 0.9375f, 0.9375f, 0.0f, 0.0f);
    put_vertex(&q, x0, y1, 0.0f, red, green, blue, 1.0f, 0.0625f, 0.9375f, 0.0f, 0.0f);
    *cursor = q;
}

static void submit_texel_la(mw_ctx *c)
{
    static uint8_t luma[TEXEL_LA_SIZE * TEXEL_LA_SIZE];
    static uint8_t la[TEXEL_LA_SIZE * TEXEL_LA_SIZE * 2U];
    static uint8_t intensity[TEXEL_LA_SIZE * TEXEL_LA_SIZE];
    static uint8_t upload[8U * 1024U];
    static uint8_t draw[32U * 1024U];
    uint8_t *q;
    unsigned x, y;

    for (y = 0U; y < TEXEL_LA_SIZE; ++y) {
        for (x = 0U; x < TEXEL_LA_SIZE; ++x) {
            uint8_t l = (uint8_t)(1U + 2U * x);
            luma[y * TEXEL_LA_SIZE + x] = l;
            intensity[y * TEXEL_LA_SIZE + x] = l;
            la[(y * TEXEL_LA_SIZE + x) * 2U] = l;
            la[(y * TEXEL_LA_SIZE + x) * 2U + 1U] = (uint8_t)(16U + 4U * x);
        }
    }

    q = packet_init(upload, 9U);
    put_class_image(&q, TEXEL_LA_L, 0x1909U, 0x1909U, 1U, luma, sizeof(luma));
    put_class_image(&q, TEXEL_LA_LA, 0x190aU, 0x190aU, 2U, la, sizeof(la));
    /* GL_INTENSITY is an internal format only: the data arrives as GL_LUMINANCE. */
    put_class_image(&q, TEXEL_LA_I, 0x8049U, 0x1909U, 1U, intensity, sizeof(intensity));
    put_texture_filter(&q, TEXEL_LA_L, 0x2801U, 0x2600U);
    put_texture_filter(&q, TEXEL_LA_L, 0x2800U, 0x2600U);
    put_texture_filter(&q, TEXEL_LA_LA, 0x2801U, 0x2600U);
    put_texture_filter(&q, TEXEL_LA_LA, 0x2800U, 0x2600U);
    put_texture_filter(&q, TEXEL_LA_I, 0x2801U, 0x2600U);
    put_texture_filter(&q, TEXEL_LA_I, 0x2800U, 0x2600U);
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);

    q = packet_init(draw, 25U);
    mw_put_be32(q, MW_CLEAR);
    mw_put_be32(q + 4, 24U);
    mw_put_be32(q + 8, 3U);
    mw_put_bef(q + 12, 0.05f);
    mw_put_bef(q + 16, 0.08f);
    mw_put_bef(q + 20, 0.12f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_state_u32(&q, MW_DEPTH_TEST, 1U);
    put_state_u32(&q, MW_DEPTH_FUNC, 0x0203U);
    put_state_u32(&q, MW_DEPTH_MASK, 1U);
    put_texture_stage(&q, 1U, 0U, 0U, 0x1e01U);

    put_texture_stage(&q, 0U, TEXEL_LA_L, 1U, 0x2100U);
    put_screen_quad(&q, -0.90f, 0.05f, -0.62f, 0.55f, 1.0f, 0.75f, 0.50f);
    put_texture_stage(&q, 0U, TEXEL_LA_LA, 1U, 0x1e01U);
    put_screen_quad(&q, -0.54f, 0.05f, -0.26f, 0.55f, 1.0f, 1.0f, 1.0f);
    put_texture_stage(&q, 0U, TEXEL_LA_I, 1U, 0x2100U);
    put_screen_quad(&q, -0.18f, 0.05f, 0.10f, 0.55f, 1.0f, 0.75f, 0.50f);

    put_texture_filter(&q, TEXEL_LA_L, 0x2801U, 0x2601U);
    put_texture_filter(&q, TEXEL_LA_L, 0x2800U, 0x2601U);
    put_texture_stage(&q, 0U, TEXEL_LA_L, 1U, 0x1e01U);
    put_screen_quad(&q, 0.18f, 0.05f, 0.46f, 0.55f, 1.0f, 1.0f, 1.0f);
    put_texture_filter(&q, TEXEL_LA_I, 0x2801U, 0x2601U);
    put_texture_filter(&q, TEXEL_LA_I, 0x2800U, 0x2601U);
    put_texture_stage(&q, 0U, TEXEL_LA_I, 1U, 0x1e01U);
    put_screen_quad(&q, 0.54f, 0.05f, 0.82f, 0.55f, 1.0f, 1.0f, 1.0f);

    put_state_u32(&q, MW_BLEND, 1U);
    put_blend_factors(&q, 0x0302U, 0x0303U);
    put_texture_filter(&q, TEXEL_LA_LA, 0x2801U, 0x2601U);
    put_texture_filter(&q, TEXEL_LA_LA, 0x2800U, 0x2601U);
    put_texture_stage(&q, 0U, TEXEL_LA_LA, 1U, 0x2100U);
    put_screen_quad(&q, -0.12f, -0.55f, 0.12f, -0.35f, 1.0f, 0.85f, 0.40f);

    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/*
 * SCENE 10: trilinear (and trilinear_base).  The 64x64 texture of lod_levels,
 * its seven levels solid colours of their own, drawn as six axis-aligned
 * quads whose footprint (and so lambda) falls between two levels, so the
 * colour of a pixel names the mix of two levels.  The quads are
 * GL_LINEAR_MIPMAP_LINEAR with GL_LINEAR and GL_NEAREST_MIPMAP_LINEAR with
 * GL_NEAREST, the two filters RasterIX draws trilinear on an image with the
 * TRILINEAR capability, at lambda 0.5, 1.75, 3.25 (linear) and 0.75, 2.5
 * (nearest), and one linear quad whose footprint of 3.5 is lowered by a unit
 * bias of -1.25 to lambda 2.25.  An axis-aligned quad has the same step on
 * both axes, so the CPU's Euclidean footprint and RasterIX's larger-axis
 * step agree.  trilinear_base draws the same quads with
 * GL_LINEAR_MIPMAP_NEAREST and GL_NEAREST_MIPMAP_NEAREST, which take one
 * level and one fetch, for the cost of the second fetch.  Both scenes report
 * the WRAP, LOD, COMBINE and TRILINEAR capabilities.
 */
#define TRI_QUADS 6U
#define TRI_QUAD_PIXELS 128U
#define TRI_COLUMN_STEP 208U
#define TRI_ROW_STEP 200U
#define TRI_LEFT 32U
#define TRI_TOP 64U
#define TRI_NEAREST_MIPMAP_NEAREST 0x2700U
#define TRI_LINEAR_MIPMAP_NEAREST 0x2701U
#define TRI_NEAREST_MIPMAP_LINEAR 0x2702U
#define TRI_LINEAR_MIPMAP_LINEAR 0x2703U
#define TRI_LINEAR 0x2601U

struct tri_quad {
    int linear;
    float log2_scale;          /* level 0 texels per pixel, as a power of two */
    float bias;
};

static const struct tri_quad tri_quads[TRI_QUADS] = {
    { 1, 0.5f, 0.0f }, { 1, 1.75f, 0.0f }, { 1, 3.25f, 0.0f },
    { 0, 0.75f, 0.0f }, { 0, 2.5f, 0.0f }, { 1, 3.5f, -1.25f }
};

static int scene_reports_trilinear(const char *name)
{
    return strcmp(name, "trilinear") == 0 || strcmp(name, "trilinear_base") == 0;
}

static void put_tri_quad(uint8_t **cursor, const struct tri_quad *quad, unsigned index,
                         int baseline)
{
    float extent = exp2f(quad->log2_scale) * (float)TRI_QUAD_PIXELS / 64.0f;
    unsigned column = index % 3U, row = index / 3U;
    float x0 = (float)(TRI_LEFT + column * TRI_COLUMN_STEP) / 320.0f - 1.0f;
    float x1 = x0 + (float)TRI_QUAD_PIXELS / 320.0f;
    float y0 = 1.0f - (float)(TRI_TOP + row * TRI_ROW_STEP + TRI_QUAD_PIXELS) / 240.0f;
    float y1 = 1.0f - (float)(TRI_TOP + row * TRI_ROW_STEP) / 240.0f;
    uint32_t min_filter = quad->linear ?
        (baseline ? TRI_LINEAR_MIPMAP_NEAREST : TRI_LINEAR_MIPMAP_LINEAR) :
        (baseline ? TRI_NEAREST_MIPMAP_NEAREST : TRI_NEAREST_MIPMAP_LINEAR);
    uint8_t *q = *cursor;

    put_texture_filter(&q, LOD_TEXTURE, 0x2801U, min_filter);
    put_texture_filter(&q, LOD_TEXTURE, 0x2800U, quad->linear ? TRI_LINEAR : LOD_NEAREST_FILTER);
    put_state_u32_float(&q, MW_TEXTURE_LOD_BIAS, 0U, quad->bias);
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 6U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex(&q, x0, y0, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    put_vertex(&q, x1, y0, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, extent, 0.0f, 0.0f, 0.0f);
    put_vertex(&q, x1, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, extent, extent, 0.0f, 0.0f);
    put_vertex(&q, x0, y0, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    put_vertex(&q, x1, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, extent, extent, 0.0f, 0.0f);
    put_vertex(&q, x0, y1, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, extent, 0.0f, 0.0f);
    *cursor = q;
}

static void submit_trilinear(mw_ctx *c, int baseline)
{
    static uint8_t upload[32 * 1024];
    static uint8_t draw[16 * 1024];
    uint8_t *q = packet_init(upload, LOD_LEVELS);
    unsigned i;

    for (i = 0U; i < LOD_LEVELS; ++i)
        put_lod_level(&q, i);
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);

    q = packet_init(draw, 6U + 4U * TRI_QUADS);
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.4f); mw_put_bef(q + 16, 0.4f); mw_put_bef(q + 20, 0.45f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_texture_stage(&q, 1U, 0U, 0U, 0x1e01U);
    put_texture_stage(&q, 0U, LOD_TEXTURE, 1U, 0x1e01U);
    put_state_u32(&q, MW_DEPTH_TEST, 1U);
    put_state_u32(&q, MW_DEPTH_FUNC, 0x0203U);
    put_state_u32(&q, MW_DEPTH_MASK, 1U);
    for (i = 0U; i < TRI_QUADS; ++i)
        put_tri_quad(&q, &tri_quads[i], i, baseline);
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/*
 * SCENE blend_equation: the five blend equations over a varied destination.
 * A smooth opaque quad covers the middle of a coloured clear, then five
 * vertical strips blend over it with GL_FUNC_ADD (SRC_ALPHA,
 * ONE_MINUS_SRC_ALPHA), GL_FUNC_SUBTRACT (SRC_ALPHA, ONE), GL_FUNC_REVERSE_SUBTRACT
 * (ONE, ONE, as the Demo Party's dark glass), GL_MIN and GL_MAX (ONE, ONE, as
 * its copper bars). Every corner of a strip has its own colour and alpha. A
 * last quad is drawn with blending off and GL_MAX still set: the equation
 * does not apply to it. The image reports BLEND_EQUATION, so every draw is a
 * RasterIX draw.
 */
#define BLEND_EQUATION_DRAWS 7U

static void put_colour_quad(uint8_t **cursor, float x0, float y0, float x1, float y1,
                            const float (*rgba)[4])
{
    static const unsigned corner[6] = { 0U, 1U, 2U, 0U, 2U, 3U };
    const float x[4] = { x0, x1, x1, x0 };
    const float y[4] = { y0, y0, y1, y1 };
    unsigned i;

    put_object_header(cursor, 4U, 6U);
    for (i = 0U; i < 6U; ++i) {
        const unsigned k = corner[i];

        put_vertex(cursor, x[k], y[k], 0.0f, rgba[k][0], rgba[k][1], rgba[k][2], rgba[k][3],
                   0.0f, 0.0f, 0.0f, 0.0f);
    }
}

static void submit_blend_equation(mw_ctx *c)
{
    static uint8_t packet[16384];
    static const float base[4][4] = {
        { 0.9f, 0.1f, 0.3f, 1.0f }, { 0.2f, 0.8f, 0.1f, 1.0f },
        { 0.1f, 0.3f, 0.95f, 1.0f }, { 0.6f, 0.6f, 0.6f, 1.0f }
    };
    static const float strip[4][4] = {
        { 0.7f, 0.2f, 0.5f, 0.25f }, { 0.1f, 0.9f, 0.4f, 0.9f },
        { 0.5f, 0.5f, 0.05f, 0.6f }, { 0.95f, 0.35f, 0.8f, 0.1f }
    };
    static const float plain[4][4] = {
        { 0.3f, 0.3f, 0.3f, 1.0f }, { 0.3f, 0.3f, 0.3f, 1.0f },
        { 0.3f, 0.3f, 0.3f, 1.0f }, { 0.3f, 0.3f, 0.3f, 1.0f }
    };
    static const struct {
        uint32_t equation, source, destination;
    } strips[5] = {
        { 0x8006U, 0x0302U, 0x0303U },
        { 0x800aU, 0x0302U, 1U },
        { 0x800bU, 1U, 1U },
        { 0x8007U, 1U, 1U },
        { 0x8008U, 1U, 1U },
    };
    uint8_t *q = packet_init(packet, 3U + 3U * 5U + 2U);
    unsigned index;

    mw_put_be32(q, MW_CLEAR);
    mw_put_be32(q + 4, 24U);
    mw_put_be32(q + 8, 3U);
    mw_put_bef(q + 12, 0.15f);
    mw_put_bef(q + 16, 0.45f);
    mw_put_bef(q + 20, 0.7f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_colour_quad(&q, -0.95f, -0.7f, 0.95f, 0.7f, base);
    put_state_u32(&q, MW_BLEND, 1U);
    for (index = 0U; index < 5U; ++index) {
        const float x0 = -0.9f + 0.36f * (float)index;

        put_blend_factors(&q, strips[index].source, strips[index].destination);
        put_state_u32(&q, MW_BLEND_EQUATION, strips[index].equation);
        put_colour_quad(&q, x0, -0.9f, x0 + 0.3f, 0.9f, strip);
    }
    put_state_u32(&q, MW_BLEND, 0U);
    put_colour_quad(&q, -0.2f, -0.15f, 0.2f, 0.15f, plain);
    assert((size_t)(q - packet) <= sizeof(packet));
    packet_finish(packet, q);
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/*
 * SCENE color_mask: colour masks that keep some of red, green and blue. A
 * smooth opaque quad covers the middle of a coloured clear, then eight
 * vertical strips with their own colour and alpha at every corner are drawn
 * over it, each with a colour mask: red, green or blue alone, red and green,
 * green and blue, red and blue (no blending), and red and blue and green alone
 * with SRC_ALPHA, ONE_MINUS_SRC_ALPHA blending. A last quad is drawn with the
 * full mask and blending off. The image reports COLOR_MASK, so every draw is
 * a RasterIX draw. A masked component keeps the destination's RGB565 value,
 * so the unblended strips match the CPU frame exactly where the colour
 * interpolation does.
 */
#define COLOR_MASK_DRAWS 10U

static void submit_color_mask(mw_ctx *c)
{
    static uint8_t packet[16384];
    static const float base[4][4] = {
        { 0.9f, 0.1f, 0.3f, 1.0f }, { 0.2f, 0.8f, 0.1f, 1.0f },
        { 0.1f, 0.3f, 0.95f, 1.0f }, { 0.6f, 0.6f, 0.6f, 1.0f }
    };
    static const float strip[4][4] = {
        { 0.7f, 0.2f, 0.5f, 0.25f }, { 0.1f, 0.9f, 0.4f, 0.9f },
        { 0.5f, 0.5f, 0.05f, 0.6f }, { 0.95f, 0.35f, 0.8f, 0.1f }
    };
    static const float plain[4][4] = {
        { 0.3f, 0.3f, 0.3f, 1.0f }, { 0.3f, 0.3f, 0.3f, 1.0f },
        { 0.3f, 0.3f, 0.3f, 1.0f }, { 0.3f, 0.3f, 0.3f, 1.0f }
    };
    static const struct {
        uint32_t mask[4];
        uint32_t blend;
    } strips[8] = {
        { { 1U, 0U, 0U, 1U }, 0U }, { { 0U, 1U, 0U, 1U }, 0U },
        { { 0U, 0U, 1U, 1U }, 0U }, { { 1U, 1U, 0U, 1U }, 0U },
        { { 0U, 1U, 1U, 1U }, 0U }, { { 1U, 0U, 1U, 1U }, 0U },
        { { 1U, 0U, 1U, 1U }, 1U }, { { 0U, 1U, 0U, 0U }, 1U },
    };
    static const uint32_t full[4] = { 1U, 1U, 1U, 1U };
    uint8_t *q = packet_init(packet, 2U + 4U * 8U + 3U);
    unsigned index;

    mw_put_be32(q, MW_CLEAR);
    mw_put_be32(q + 4, 24U);
    mw_put_be32(q + 8, 3U);
    mw_put_bef(q + 12, 0.15f);
    mw_put_bef(q + 16, 0.45f);
    mw_put_bef(q + 20, 0.7f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_colour_quad(&q, -0.95f, -0.7f, 0.95f, 0.7f, base);
    for (index = 0U; index < 8U; ++index) {
        const float x0 = -0.9f + 0.225f * (float)index;

        put_state_u32(&q, MW_BLEND, strips[index].blend);
        put_blend_factors(&q, 0x0302U, 0x0303U);
        put_state_words(&q, MW_COLOR_MASK, strips[index].mask, 4U);
        put_colour_quad(&q, x0, -0.9f, x0 + 0.2f, 0.9f, strip);
    }
    put_state_words(&q, MW_COLOR_MASK, full, 4U);
    put_state_u32(&q, MW_BLEND, 0U);
    put_colour_quad(&q, -0.2f, -0.15f, 0.2f, 0.15f, plain);
    assert((size_t)(q - packet) <= sizeof(packet));
    packet_finish(packet, q);
    assert(mw_host_submit(c, packet, (uint32_t)(q - packet)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/*
 * SCENE wide_repeat: GLBench 1.0's lake, a receding quad whose texture
 * repeats 24 times across and 40 times into the distance (w from 1 near to 20
 * far), more than the TMU can interpolate in one triangle.  The texture is one
 * period of a smooth pattern on both axes, filtered linearly, so a sample a
 * little off its place changes the colour a little and a wrong repeat shows.
 * The backend draws each triangle as several descriptors, each cut to a
 * rectangle with its coordinates centred there; the capture asserts one
 * RasterIX draw and no CPU draw.
 */
static void put_vertex_w(uint8_t **cursor, float x, float y, float w, float s, float t)
{
    uint8_t *q = *cursor;

    put_vertex(cursor, x * w, y * w, 0.0f, 0.9f, 0.95f, 1.0f, 1.0f, s, t, 0.0f, 0.0f);
    mw_put_bef(q + 12, w);
}

static void submit_wide_repeat(mw_ctx *c)
{
    enum { N = 16 };
    static uint8_t upload[8 * 1024];
    static uint8_t draw[4096];
    static const float pattern[N] = {
        0.50f, 0.69f, 0.85f, 0.96f, 1.00f, 0.96f, 0.85f, 0.69f,
        0.50f, 0.31f, 0.15f, 0.04f, 0.00f, 0.04f, 0.15f, 0.31f
    };
    uint8_t texels[N * N * 4];
    uint8_t *q = packet_init(upload, 5U);
    unsigned x, y;

    for (y = 0U; y < N; ++y)
        for (x = 0U; x < N; ++x) {
            uint8_t *p = texels + (y * N + x) * 4U;

            p[0] = (uint8_t)(40.0f + 180.0f * pattern[x]);
            p[1] = (uint8_t)(40.0f + 180.0f * pattern[y]);
            p[2] = (uint8_t)(60.0f + 120.0f * pattern[(x + y) % N]);
            p[3] = 255U;
        }
    put_texture_image(&q, 1U, N, N, texels);
    put_texture_filter(&q, 1U, 0x2801U, 0x2601U);
    put_texture_filter(&q, 1U, 0x2800U, 0x2601U);
    put_texture_filter(&q, 1U, MW_GL_TEXTURE_WRAP_S, 0x2901U);
    put_texture_filter(&q, 1U, MW_GL_TEXTURE_WRAP_T, 0x2901U);
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);

    q = packet_init(draw, 3U);
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.08f); mw_put_bef(q + 16, 0.07f); mw_put_bef(q + 20, 0.15f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_texture_stage(&q, 0U, 1U, 1U, 0x2100U);
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 6U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex_w(&q, -0.95f, -0.95f, 1.0f, -12.0f, 0.3f);
    put_vertex_w(&q, 0.95f, -0.95f, 1.0f, 12.0f, 0.3f);
    put_vertex_w(&q, 0.25f, 0.1f, 20.0f, 12.0f, 40.3f);
    put_vertex_w(&q, -0.95f, -0.95f, 1.0f, -12.0f, 0.3f);
    put_vertex_w(&q, 0.25f, 0.1f, 20.0f, 12.0f, 40.3f);
    put_vertex_w(&q, -0.25f, 0.1f, 20.0f, -12.0f, 40.3f);
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/*
 * SCENE wide_texture: textures above 256 texels, drawn from tiles.  Across
 * the top, a 1024 x 32 band of single texels (GLBench 1.0's tex.wide: yellow
 * and blue alternating on both axes, under a gradient that differs per
 * column) drawn 1:1 from texel 200 on, nearest and clamped.  Below it, three
 * quads in one draw under a 1024 x 32 texture with its whole chain, each level
 * its own smooth pattern and tint, GL_LINEAR_MIPMAP_NEAREST with GL_LINEAR,
 * repeating: magnified (level 0, from windows), at about 2.6 texels a pixel
 * (level 1, from windows of the 512-texel level) and at about 10 (level 3,
 * from the tile of the whole texture at level 2).  The quads are not in
 * perspective: the CPU renderer takes the level from its texture gradient
 * along the pixel axes and RasterIX from the step to the diagonal neighbour,
 * and on a receding floor the two pick different levels in places, tiles or
 * not.  (One wire packet holds 256 KiB, so no texture here is larger.)  The
 * capture asserts two RasterIX draws and no CPU draw.
 */
static void put_texture_level(uint8_t **cursor, uint32_t name, unsigned level,
                              unsigned width, unsigned height, const uint8_t *rgba)
{
    uint8_t *q = *cursor;

    put_texture_image(cursor, name, width, height, rgba);
    mw_put_be32(q + 12, level);
}

static void submit_wide_texture(mw_ctx *c)
{
    enum { BAND_W = 1024, BAND_H = 32, FLOOR_W = 1024, FLOOR_H = 32 };
    static uint8_t texels[BAND_W * BAND_H * 4];
    static uint8_t upload[BAND_W * BAND_H * 4 + 4096];
    static uint8_t draw[4096];
    uint8_t *q;
    unsigned x, y, level;
    float left = -1.0f, right = 1.0f;
    float top = 1.0f - 2.0f * 8.0f / (float)HEIGHT, bottom = 1.0f - 2.0f * 40.0f / (float)HEIGHT;

    for (y = 0U; y < BAND_H; ++y)
        for (x = 0U; x < BAND_W; ++x) {
            uint8_t *p = texels + (y * BAND_W + x) * 4U;
            int yellow = ((x + y) & 1U) != 0U;

            p[0] = (uint8_t)(yellow ? 255U : 0U);
            p[1] = (uint8_t)(yellow ? 255U - x / 4U : x / 4U);
            p[2] = (uint8_t)(yellow ? y * 2U : 255U);
            p[3] = 255U;
        }
    q = packet_init(upload, 5U);
    put_texture_image(&q, 2U, BAND_W, BAND_H, texels);
    put_texture_filter(&q, 2U, 0x2801U, 0x2600U);
    put_texture_filter(&q, 2U, 0x2800U, 0x2600U);
    put_texture_filter(&q, 2U, MW_GL_TEXTURE_WRAP_S, 0x2900U);
    put_texture_filter(&q, 2U, MW_GL_TEXTURE_WRAP_T, 0x2900U);
    packet_finish(upload, q);
    assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);
    for (level = 0U; ((unsigned)FLOOR_W >> level) != 0U; ++level) {
        unsigned width = (unsigned)FLOOR_W >> level;
        unsigned height = (unsigned)FLOOR_H >> level;

        height = height != 0U ? height : 1U;

        for (y = 0U; y < height; ++y)
            for (x = 0U; x < width; ++x) {
                uint8_t *p = texels + (y * width + x) * 4U;
                float u = (float)x / (float)width, v = (float)y / (float)height;

                p[0] = (uint8_t)(60.0f + 150.0f * (0.5f + 0.5f * sinf(6.2832f * 3.0f * u)));
                p[1] = (uint8_t)(60.0f + 150.0f * (0.5f + 0.5f * sinf(6.2832f * 5.0f * v)));
                p[2] = (uint8_t)(20U * level + 40U);
                p[3] = 255U;
            }
        q = packet_init(upload, level == 0U ? 5U : 1U);
        put_texture_level(&q, 3U, level, width, height, texels);
        if (level == 0U) {
            put_texture_filter(&q, 3U, 0x2801U, 0x2701U);
            put_texture_filter(&q, 3U, 0x2800U, 0x2601U);
            put_texture_filter(&q, 3U, MW_GL_TEXTURE_WRAP_S, 0x2901U);
            put_texture_filter(&q, 3U, MW_GL_TEXTURE_WRAP_T, 0x2901U);
        }
        packet_finish(upload, q);
        assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);
    }

    q = packet_init(draw, 5U);
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.08f); mw_put_bef(q + 16, 0.07f); mw_put_bef(q + 20, 0.15f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_texture_stage(&q, 0U, 2U, 1U, 0x1e01U);
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 6U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex_w(&q, left, bottom, 1.0f, 200.0f / BAND_W, 1.0f);
    put_vertex_w(&q, right, bottom, 1.0f, 840.0f / BAND_W, 1.0f);
    put_vertex_w(&q, right, top, 1.0f, 840.0f / BAND_W, 0.0f);
    put_vertex_w(&q, left, bottom, 1.0f, 200.0f / BAND_W, 1.0f);
    put_vertex_w(&q, right, top, 1.0f, 840.0f / BAND_W, 0.0f);
    put_vertex_w(&q, left, top, 1.0f, 200.0f / BAND_W, 0.0f);
    put_texture_stage(&q, 0U, 3U, 1U, 0x2100U);
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 18U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 18U);
    q += 16;
    {
        /* Rows (pixels from the top) and coordinates of the three quads. */
        static const float quads[3][6] = {
            { 60.0f, 180.0f, 0.1037f, 0.0213f, 0.4129f, 1.6031f },
            { 190.0f, 310.0f, 0.0119f, 0.0071f, 1.6337f, 7.5013f },
            { 320.0f, 440.0f, 0.0311f, 0.0157f, 6.2273f, 30.0117f },
        };
        unsigned i;

        for (i = 0U; i < 3U; ++i) {
            float y0 = 1.0f - 2.0f * quads[i][0] / (float)HEIGHT;
            float y1 = 1.0f - 2.0f * quads[i][1] / (float)HEIGHT;

            put_vertex_w(&q, -1.0f, y1, 1.0f, quads[i][2], quads[i][5]);
            put_vertex_w(&q, 1.0f, y1, 1.0f, quads[i][4], quads[i][5]);
            put_vertex_w(&q, 1.0f, y0, 1.0f, quads[i][4], quads[i][3]);
            put_vertex_w(&q, -1.0f, y1, 1.0f, quads[i][2], quads[i][5]);
            put_vertex_w(&q, 1.0f, y0, 1.0f, quads[i][4], quads[i][3]);
            put_vertex_w(&q, -1.0f, y0, 1.0f, quads[i][2], quads[i][3]);
        }
    }
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

/*
 * SCENE filter_split: GLBench's tex.filter.nearest floor.  A 64 x 64 texture
 * with its whole chain, each texel of level 0 its own colour, GL_NEAREST for
 * minification and GL_LINEAR for magnification, repeating, on a quad that
 * fills the target with w 1 at the bottom and 8 at the top and the texture
 * once across it.  The CPU renderer magnifies over most of it and minifies
 * in the rows near the top, so RasterIX draws it in rectangles of either
 * filter (MiniGLRixFilterSplit).  The capture asserts one RasterIX draw and no
 * CPU draw.
 */
static void submit_filter_split(mw_ctx *c)
{
    enum { SIZE = 64 };
    static uint8_t texels[SIZE * SIZE * 4];
    static uint8_t upload[SIZE * SIZE * 4 + 4096];
    static uint8_t draw[4096];
    uint8_t *q;
    unsigned x, y, level;

    for (level = 0U; ((unsigned)SIZE >> level) != 0U; ++level) {
        unsigned size = (unsigned)SIZE >> level;

        for (y = 0U; y < size; ++y)
            for (x = 0U; x < size; ++x) {
                uint8_t *p = texels + (y * size + x) * 4U;

                p[0] = (uint8_t)(x * 4U);
                p[1] = (uint8_t)(y * 4U);
                p[2] = (uint8_t)(((x ^ y) & 1U) != 0U ? 255U - 30U * level : 40U * level);
                p[3] = 255U;
            }
        q = packet_init(upload, level == 0U ? 5U : 1U);
        put_texture_level(&q, 2U, level, size, size, texels);
        if (level == 0U) {
            put_texture_filter(&q, 2U, 0x2801U, 0x2600U);
            put_texture_filter(&q, 2U, 0x2800U, 0x2601U);
            put_texture_filter(&q, 2U, MW_GL_TEXTURE_WRAP_S, 0x2901U);
            put_texture_filter(&q, 2U, MW_GL_TEXTURE_WRAP_T, 0x2901U);
        }
        packet_finish(upload, q);
        assert(mw_host_submit(c, upload, (uint32_t)(q - upload)) == MW_STATUS_OK);
    }

    q = packet_init(draw, 3U);
    mw_put_be32(q, MW_CLEAR); mw_put_be32(q + 4, 24);
    mw_put_be32(q + 8, 3);
    mw_put_bef(q + 12, 0.08f); mw_put_bef(q + 16, 0.07f); mw_put_bef(q + 20, 0.15f);
    mw_put_bef(q + 24, 1.0f);
    mw_put_bef(q + 28, 1.0f);
    q += 32;
    put_texture_stage(&q, 0U, 2U, 1U, 0x1e01U);
    mw_put_be32(q, MW_DRAW_OBJECT);
    mw_put_be32(q + 4, 8U + 6U * 76U);
    mw_put_be32(q + 8, 4U);
    mw_put_be32(q + 12, 6U);
    q += 16;
    put_vertex_w(&q, -1.0f, -1.0f, 1.0f, 0.0f, 0.0f);
    put_vertex_w(&q, 1.0f, -1.0f, 1.0f, 1.0f, 0.0f);
    put_vertex_w(&q, 1.0f, 1.0f, 8.0f, 1.0f, 1.0f);
    put_vertex_w(&q, -1.0f, -1.0f, 1.0f, 0.0f, 0.0f);
    put_vertex_w(&q, 1.0f, 1.0f, 8.0f, 1.0f, 1.0f);
    put_vertex_w(&q, -1.0f, 1.0f, 8.0f, 0.0f, 1.0f);
    packet_finish(draw, q);
    assert(mw_host_submit(c, draw, (uint32_t)(q - draw)) == MW_STATUS_OK);
    (void)minigl_raster_finish();
}

static void run_scene(const char *name, mw_ctx *c)
{
    if (strcmp(name, "blended_quad") == 0) submit_blended_quad(c);
    else if (strcmp(name, "gears") == 0) submit_gears(c);
    else if (strcmp(name, "textured_lightmap") == 0) submit_textured_lightmap(c);
    else if (strcmp(name, "plain_textured") == 0) submit_plain_textured(c);
    else if (strcmp(name, "wrap_mirror") == 0) submit_wrap_mirror(c);
    else if (strcmp(name, "wrap_border") == 0) submit_wrap_border(c);
    else if (strcmp(name, "lod_levels") == 0) submit_lod_levels(c);
    else if (strcmp(name, "mip_levels") == 0) submit_mip_levels(c);
    else if (strcmp(name, "combine_ext") == 0) submit_combine_ext(c);
    else if (strcmp(name, "texel_la") == 0) submit_texel_la(c);
    else if (strcmp(name, "glquake_like") == 0) submit_glquake_like(c);
    else if (strcmp(name, "secondary_light") == 0) submit_secondary_light(c, 1, 0);
    else if (strcmp(name, "secondary_light_single") == 0) submit_secondary_light(c, 0, 0);
    else if (strcmp(name, "secondary_less") == 0) submit_secondary_light(c, 1, 1);
    else if (strcmp(name, "trilinear") == 0) submit_trilinear(c, 0);
    else if (strcmp(name, "trilinear_base") == 0) submit_trilinear(c, 1);
    else if (strcmp(name, "cube_faces") == 0) submit_cube_faces(c);
    else if (strcmp(name, "flat_shading") == 0) submit_flat_shading(c);
    else if (strcmp(name, "replace_rgb_alpha") == 0) submit_replace_rgb_alpha(c);
    else if (strcmp(name, "replace_rgb_border") == 0) submit_replace_rgb_border(c);
    else if (strcmp(name, "blend_equation") == 0) submit_blend_equation(c);
    else if (strcmp(name, "color_mask") == 0) submit_color_mask(c);
    else if (strcmp(name, "wide_repeat") == 0) submit_wide_repeat(c);
    else if (strcmp(name, "wide_texture") == 0) submit_wide_texture(c);
    else if (strcmp(name, "filter_split") == 0) submit_filter_split(c);
    else assert(!"unknown scene");
}

/* Read a replayed RasterIX frame as RGB565.  PPM row 0 is the top of the
 * image; the MiniGL target, like write_ppm(), is bottom-up. */
static void load_rgb565_ppm(const char *path, uint16_t *destination)
{
    FILE *file = fopen(path, "rb");
    unsigned width;
    unsigned height;
    unsigned maximum;
    unsigned x;
    unsigned y;

    assert(file != NULL && destination != NULL);
    assert(fscanf(file, "P6 %u %u %u", &width, &height, &maximum) == 3);
    assert(width == WIDTH && height == HEIGHT && maximum == 255U);
    assert(fgetc(file) != EOF);
    for (y = 0U; y < HEIGHT; ++y) {
        for (x = 0U; x < WIDTH; ++x) {
            int red = fgetc(file);
            int green = fgetc(file);
            int blue = fgetc(file);

            assert(red != EOF && green != EOF && blue != EOF);
            destination[(HEIGHT - 1U - y) * WIDTH + x] =
                (uint16_t)((((unsigned)red >> 3U) << 11U) |
                           (((unsigned)green >> 2U) << 5U) |
                           ((unsigned)blue >> 3U));
        }
    }
    assert(fgetc(file) == EOF);
    assert(fclose(file) == 0);
}

/* RasterIX's Z16 target for the world, taken from the CPU reference: the
 * testbench PPM carries colour only.  Layout matches rix_prepare_depth(). */
static void glquake_world_depth(uint16_t *destination)
{
    mw_ctx *c;
    size_t index;

    minigl_raster_set_rix_platform(NULL);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL && c->state.target.depth_bits == 24U);
    submit_glquake_textures(c);
    submit_glquake_world(c);
    (void)minigl_raster_finish();
    for (index = 0U; index < WIDTH * HEIGHT; ++index) {
        const uint8_t *depth = c->depth_buffer + index * 3U;
        destination[index] = (uint16_t)(((uint32_t)depth[0] << 8U) | depth[1]);
    }
    mw_host_destroy(c);
}

/*
 * Finish a GLQuake-like frame on the real firmware path with the EF xsim
 * result standing in for the hardware: the capture model writes the replayed
 * RGB565 world into the target when the world packet is committed.  The
 * alias fallback then performs the production drain/convert hand-off before
 * the remaining CPU draws, so composite.ppm proves order and composition.
 */
static void compose_glquake(const char *directory)
{
    struct capture_model model;
    uint16_t *world = (uint16_t *)malloc(WIDTH * HEIGHT * sizeof(*world));
    uint16_t *depth = (uint16_t *)malloc(WIDTH * HEIGHT * sizeof(*depth));
    mw_ctx *c;
    char path[1024];

    assert(world != NULL && depth != NULL);
    assert(snprintf(path, sizeof(path), "%s/frame.ppm", directory) > 0);
    load_rgb565_ppm(path, world);
    glquake_world_depth(depth);
    capture_model_init(&model);
    model.replay_color = world;
    model.replay_depth = depth;
    configure_capture_platform(&model);
    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    model.replay_context = c;
    minigl_raster_reset_frame_counters();
    submit_glquake_like(c);
    assert(model.submitted_count == 1U && model.replayed == 1U);
    assert(minigl_raster_draws_hardware() == 1U);
    assert(minigl_raster_draws_software() == 3U);
    assert(minigl_raster_first_fallback_reason() == ZZ9K_MGL_FALLBACK_FOG);
    assert(snprintf(path, sizeof(path), "%s/composite.ppm", directory) > 0);
    write_ppm(path);
    printf("composed scene=glquake_like hardware=1 software=3 first_fallback=%s\n",
           minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_FOG));
    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    capture_model_destroy(&model);
    free(world);
    free(depth);
}

static void capture_scene(const char *directory, const char *name)
{
    struct capture_model model;
    mw_ctx *c;
    char path[1024];
    unsigned color_relocations;
    unsigned depth_relocations;

    capture_model_init(&model);
    if (scene_draws_lod_quads(name) || scene_reports_combine(name) ||
        scene_reports_trilinear(name) || strcmp(name, "texel_la") == 0) {
        /* Five quads with their own sampler or environment state do not fit
         * the 248-word packet of the other scenes; a deeper FIFO takes them
         * in one. */
        model.packet_limit = CAPTURE_PACKET_WORDS_MAX + 2U;
        model.fifo[RIX_DRV_FIFO_TDFV / 4U] = model.packet_limit;
    }
    model.csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = scene_texture_cap(name);
    configure_capture_platform(&model);

    c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);
    minigl_raster_reset_frame_counters();

    run_scene(name, c);

    assert(model.submitted_count >= 1U);
    relocate_capture_targets(&model, c, &color_relocations, &depth_relocations);
    assert(color_relocations != 0U && depth_relocations != 0U);
    assert(snprintf(path, sizeof(path), "%s/commands.hex", directory) > 0);
    write_words(path, model.submitted, model.submitted_bytes);
    assert(snprintf(path, sizeof(path), "%s/ddr.hex", directory) > 0);
    write_ddr(path, &model);
    if (strcmp(name, "glquake_like") == 0) {
        /* One accelerated world draw, then fog across eye distances under
         * an orthographic projection hands the alias model and everything
         * after it to the CPU for the frame. */
        assert(model.submitted_count == 1U);
        assert(minigl_raster_draws_hardware() == 1U);
        assert(minigl_raster_draws_software() == 3U);
        assert(minigl_raster_first_fallback_reason() == ZZ9K_MGL_FALLBACK_FOG);
    }
    if (scene_reports_wrap(name)) {
        /* Every quad is a RasterIX draw in one submission, and the stream
         * carries the mirror or border bits of each quad's texture. */
        const unsigned quads = 2U;

        assert(model.submitted_count == 1U);
        assert(minigl_raster_draws_hardware() == quads);
        assert(minigl_raster_draws_software() == 0U);
        assert(count_wrap_texture_words(&model) == quads);
    }
    if (strcmp(name, "blend_equation") == 0) {
        /* Every quad is a RasterIX draw, none a CPU draw. */
        assert(minigl_raster_draws_hardware() == BLEND_EQUATION_DRAWS);
        assert(minigl_raster_draws_software() == 0U);
    }
    if (strcmp(name, "color_mask") == 0) {
        /* Every quad is a RasterIX draw, none a CPU draw. */
        assert(minigl_raster_draws_hardware() == COLOR_MASK_DRAWS);
        assert(minigl_raster_draws_software() == 0U);
    }
    if (strcmp(name, "wide_repeat") == 0) {
        /* The lake is one RasterIX draw, not a CPU draw. */
        assert(minigl_raster_draws_hardware() == 1U);
        assert(minigl_raster_draws_software() == 0U);
    }
    if (strcmp(name, "wide_texture") == 0) {
        /* The band and the floor are RasterIX draws, not CPU draws. */
        assert(minigl_raster_draws_hardware() == 2U);
        assert(minigl_raster_draws_software() == 0U);
    }
    if (strcmp(name, "filter_split") == 0) {
        /* The floor is one RasterIX draw, not a CPU draw. */
        assert(minigl_raster_draws_hardware() == 1U);
        assert(minigl_raster_draws_software() == 0U);
    }
    if (strcmp(name, "secondary_light") == 0 || strcmp(name, "secondary_light_single") == 0 ||
        strcmp(name, "secondary_less") == 0) {
        /* Every quad is a RasterIX draw, none a CPU draw. */
        assert(minigl_raster_draws_hardware() ==
               SECONDARY_DRAWS + (strcmp(name, "secondary_less") == 0 ? 1U : 0U));
        assert(minigl_raster_draws_software() == 0U);
    }
    if (scene_reports_lod(name)) {
        /* Every quad is a RasterIX draw in one submission and none is a CPU
         * draw.  Every texture state is followed by a register 19 write: the
         * clear's (the white texture, enable clear) and each quad's. */
        uint32_t words[LOD_QUADS + 1U];
        unsigned i;

        printf("  submissions=%u hardware=%u software=%u first_fallback=%s\n",
               model.submitted_count, minigl_raster_draws_hardware(),
               minigl_raster_draws_software(),
               minigl_rix_backend_fallback_name(minigl_raster_first_fallback_reason()));
        assert(model.submitted_count == 1U);
        assert(minigl_raster_draws_hardware() == LOD_QUADS);
        assert(minigl_raster_draws_software() == 0U);
        assert(count_wrap_texture_words(&model) == 0U);
        assert(captured_register_words(&model, RIX_REG_TMU0_TEXTURE, words,
                                       LOD_QUADS + 1U) == LOD_QUADS + 1U);
        assert(captured_register_words(&model, RIX_REG_TMU0_TEXTURE_LOD, words,
                                       LOD_QUADS + 1U) == LOD_QUADS + 1U);
        assert(words[0] == 0U);
        for (i = 0U; i < LOD_QUADS; ++i) {
            printf("  quad %u register 19 = %08x, level %u\n", i, (unsigned)words[i + 1U],
                   lod_quads[i].level);
            assert(words[i + 1U] == lod_quads[i].word);
        }
    }
    if (strcmp(name, "texel_la") == 0) {
        uint32_t words[8];
        unsigned count;
        unsigned i;
        unsigned la88 = 0U;

        assert(minigl_raster_draws_hardware() == 6U);
        assert(minigl_raster_draws_software() == 0U);
        count = captured_register_words(&model, RIX_REG_TMU0_TEXTURE, words, 8U);
        assert(count >= 1U && count <= 8U);
        for (i = 0U; i < count; ++i) {
            unsigned fmt = (words[i] >> 12) & 15U;

            assert(fmt == RIX_TEXTURE_RGB565 || fmt == RIX_TEXTURE_LA88);
            if (fmt == RIX_TEXTURE_LA88)
                ++la88;
            printf("  texture word %u = %08x\n", i, (unsigned)words[i]);
        }
        assert(la88 >= 1U);
    }
    if (strcmp(name, "mip_levels") == 0) {
        /* The plain quads are RasterIX draws in one submission, and no draw
         * enables the LOD register. */
        uint32_t words[LOD_QUADS + 1U];
        unsigned count, i;

        assert(model.submitted_count == 1U);
        assert(minigl_raster_draws_hardware() == LOD_QUADS);
        assert(minigl_raster_draws_software() == 0U);
        count = captured_register_words(&model, RIX_REG_TMU0_TEXTURE_LOD, words,
                                        LOD_QUADS + 1U);
        for (i = 0U; i < count; ++i)
            assert(words[i] == 0U);
    }
    if (scene_reports_combine(name)) {
        /* Every quad is a RasterIX draw in one submission.  Every texture
         * environment is followed by a register 21 write: the clear's (zero)
         * and each quad's. */
        uint32_t words[COMBINE_QUADS + 1U];
        unsigned i;

        printf("  submissions=%u hardware=%u software=%u first_fallback=%s\n",
               model.submitted_count, minigl_raster_draws_hardware(),
               minigl_raster_draws_software(),
               minigl_rix_backend_fallback_name(minigl_raster_first_fallback_reason()));
        assert(model.submitted_count == 1U);
        assert(minigl_raster_draws_hardware() == COMBINE_QUADS);
        assert(minigl_raster_draws_software() == 0U);
        assert(captured_register_words(&model, RIX_REG_TMU0_TEX_ENV_EXT, words,
                                       COMBINE_QUADS + 1U) == COMBINE_QUADS + 1U);
        assert(words[0] == 0U);
        for (i = 0U; i < COMBINE_QUADS; ++i) {
            printf("  quad %u register 21 = %08x\n", i, (unsigned)words[i + 1U]);
            assert(words[i + 1U] == combine_quads[i].ext);
        }
    }

    if (scene_reports_trilinear(name)) {
        /* Every quad is a RasterIX draw.  A draw whose texture state equals
         * the previous draw's writes no register again, so the stream holds
         * the clear's register 19 (zero) and one write per change: trilinear
         * quads enable it with bit 30 and the levels 0 to 6; the base scene's
         * one-level filters leave bit 30 clear. */
        const int baseline = strcmp(name, "trilinear_base") == 0;
        uint32_t words[TRI_QUADS + 1U];
        unsigned count, i;

        printf("  submissions=%u hardware=%u software=%u first_fallback=%s\n",
               model.submitted_count, minigl_raster_draws_hardware(),
               minigl_raster_draws_software(),
               minigl_rix_backend_fallback_name(minigl_raster_first_fallback_reason()));
        assert(minigl_raster_draws_hardware() == TRI_QUADS);
        assert(minigl_raster_draws_software() == 0U);
        count = captured_register_words(&model, RIX_REG_TMU0_TEXTURE_LOD, words,
                                        TRI_QUADS + 1U);
        assert(count >= 2U && words[0] == 0U);
        for (i = 1U; i < count; ++i) {
            printf("  register 19 write %u = %08x\n", i, (unsigned)words[i]);
            if (baseline)
                assert((words[i] & 0x40000000U) == 0U);
            else
                assert((words[i] & 0xc0000000U) == 0xc0000000U && (words[i] & 0xffU) == 0x60U);
        }
    }

    printf("captured scene=%s submissions=%u command_bytes=%zu targets=%u/%u\n",
           name, model.submitted_count, model.submitted_bytes,
           color_relocations, depth_relocations);

    mw_host_destroy(c);
    minigl_raster_set_rix_platform(NULL);
    capture_model_destroy(&model);
}

static void reference_scene(const char *directory, const char *name)
{
    char path[1024];

    minigl_raster_set_rix_platform(NULL);
    mw_ctx *c = mw_host_create(WIDTH, HEIGHT);
    assert(c != NULL);

    if (strcmp(name, "glquake_like") == 0) {
        /* World-only CPU reference for the EF replay, which ends at the
         * hand-off; cpu.ppm below is the complete frame. */
        submit_glquake_textures(c);
        submit_glquake_world(c);
        (void)minigl_raster_finish();
        assert(snprintf(path, sizeof(path), "%s/cpu_world.ppm", directory) > 0);
        write_ppm(path);
        mw_host_destroy(c);
        c = mw_host_create(WIDTH, HEIGHT);
        assert(c != NULL);
    }
    run_scene(name, c);

    assert(snprintf(path, sizeof(path), "%s/cpu.ppm", directory) > 0);
    write_ppm(path);
    if (scene_reports_lod(name))
        check_lod_reference(lod_quads);
    else if (strcmp(name, "mip_levels") == 0)
        check_lod_reference(mip_quads);

    mw_host_destroy(c);
}

/* No scene names after the directory selects every scene. */
static int scene_selected(int argc, char **argv, const char *name)
{
    int i;

    if (argc == 2)
        return 1;
    for (i = 2; i < argc; ++i)
        if (strcmp(argv[i], name) == 0)
            return 1;
    return 0;
}

int main(int argc, char **argv)
{
    static const char *const scenes[] = {
        "blended_quad", "gears", "textured_lightmap", "plain_textured", "secondary_light",
        "secondary_light_single", "secondary_less", "wrap_mirror", "wrap_border",
        "glquake_like", "lod_levels",
        "mip_levels", "combine_ext", "texel_la", "trilinear", "trilinear_base",
        "cube_faces", "flat_shading", "replace_rgb_alpha", "replace_rgb_border",
        "blend_equation", "color_mask", "wide_repeat", "wide_texture", "filter_split"
    };
    size_t index;

    if (argc == 3 && strcmp(argv[1], "--compose") == 0) {
        compose_glquake(argv[2]);
        return 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: %s <output-directory> [scene...]\n"
                        "       %s --compose <glquake_like-directory>\n",
                argv[0], argv[0]);
        return 2;
    }

    build_gears();

    for (index = 0U; index < sizeof(scenes) / sizeof(scenes[0]); ++index) {
        char scene_dir[1024];

        if (!scene_selected(argc, argv, scenes[index]))
            continue;
        assert(snprintf(scene_dir, sizeof(scene_dir), "%s/%s", argv[1], scenes[index]) > 0);
        (void)mkdir(scene_dir, 0777);

        capture_scene(scene_dir, scenes[index]);
        reference_scene(scene_dir, scenes[index]);
    }

    printf("real wire-v9 RasterIX capture passed successfully\n");
    return 0;
}
