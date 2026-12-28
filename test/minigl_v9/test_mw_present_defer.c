/*
 * Deferred present (MW_PRESENT_SPAN_DEFER): the ring service releases the
 * packet's slot, goes on, and runs the present once RasterIX has finished the
 * frame, publishing the fence only then. The RasterIX engine here is a fake
 * that holds its fences until a test releases them, so the counters and card
 * memory can be read in between, and every wait for the engine can be seen.
 *
 * Built with the profile counters active in mw_ctx.c, with the clock replaced
 * by the test's and with card RasterIX presence decided by the test.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* sigsetjmp and mprotect stand in for a forced stop in the middle of a copy. */
#define _DEFAULT_SOURCE

#include <assert.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#include "mw_types.h"
#include "mw_service.h"
#include "mw_host.h"
#include "mw_ctx.h"
#include "mw_parse.h"
#include "minigl_platform.h"
#include "minigl_profile.h"
#include "minigl_raster.h"
#include "minigl_rix_backend.h"
#include "rix_cmd.h"

extern int mw_rix_abort_engines(void);

/* The capability is published only on a card that has RasterIX. */
static int g_rasterix = 1;
int __wrap_minigl_platform_has_rasterix(void);
int __wrap_minigl_platform_has_rasterix(void)
{
    return g_rasterix;
}

/* The clock stands still unless a test moves it. */
static uint64_t g_now = 1000U;
static int g_ticking;
static void (*g_on_clock)(void);

uint64_t minigl_platform_time_us(void)
{
    if (g_ticking)
        g_now += 1000U;
    if (g_on_clock != NULL)
        g_on_clock();
    return g_now;
}

#define WIDTH 64U
#define HEIGHT 48U
#define PIXELS (WIDTH * HEIGHT)
#define SPAN_BYTES (PIXELS * 2U)
#define CARD_OFFSET 0x20000U
#define CARD_OFFSET_2 0x30000U
#define FRAME_PIXEL 0xbeefU
#define NEXT_PIXEL 0x7777U
#define VRAM_FILL 0xa5U
#define GL_BACK_BUFFER 0x405U
#define GL_FRONT_BUFFER 0x404U
#define GL_INVALID_OPERATION_ERROR 0x0502U

/* --- The fake engine -------------------------------------------------- */

#define LIST_BYTES (64U * 1024U)
#define LIST_ADDRESS 0x100000U
#define MAX_FENCES 64U

static struct {
    uint32_t csr[32];
    uint32_t fifo[6];
    uint32_t packet[RIX_DRV_FIFO_MAX_PACKET_WORDS + 2U];
    unsigned packet_words;
    uint8_t lists[MINIGL_RIX_COMMAND_BUFFERS][LIST_BYTES];
    uint8_t white[MINIGL_RIX_WHITE_TEXTURE_BYTES];
    uint8_t textures[MINIGL_RIX_TEXTURE_POOL_BYTES];
    size_t texture_bytes;
    int held;         /* fences of committed lists are not written */
    int cannot_park;  /* as on the wire worker: bounded busy wait */
    unsigned fences;
    struct {
        uint8_t *pixel;
        uint16_t value;
    } fence[MAX_FENCES];
} engine;

static void (*g_on_wait)(void);

static void engine_land(void)
{
    unsigned i;

    for (i = 0U; i < engine.fences; ++i)
        memcpy(engine.fence[i].pixel, &engine.fence[i].value, 2U);
    engine.fences = 0U;
    engine.held = 0;
    engine.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
}

/* The list's fence is a one pixel clear into its own last page. */
static void engine_commit(void)
{
    uint32_t color_address = 0U, clear_color = 0U;
    unsigned i, list;

    for (i = 2U; i < engine.packet_words; ++i) {
        const uint32_t word = engine.packet[i];

        if (word == (RIX_OP_RENDER_CONFIG | RIX_REG_COLOR_BUFFER_ADDR)) {
            color_address = engine.packet[++i];
        } else if (word == (RIX_OP_RENDER_CONFIG | RIX_REG_CLEAR_COLOR)) {
            clear_color = engine.packet[++i];
        } else if ((word & 0xf0000000U) == RIX_OP_FRAMEBUFFER &&
                   (word & 0xffU) == (RIX_FRAMEBUFFER_MEMSET |
                                      RIX_FRAMEBUFFER_COLOR) &&
                   ((word >> 8U) & 0xfffffU) == 1U) {
            for (list = 0U; list < MINIGL_RIX_COMMAND_BUFFERS; ++list) {
                if (color_address != LIST_ADDRESS + (list + 1U) * LIST_BYTES -
                                     MINIGL_RIX_TEXTURE_PAGE_BYTES)
                    continue;
                assert(engine.fences < MAX_FENCES);
                engine.fence[engine.fences].pixel =
                    engine.lists[list] + LIST_BYTES - MINIGL_RIX_TEXTURE_PAGE_BYTES;
                engine.fence[engine.fences].value = (uint16_t)(
                    (((clear_color >> 27U) & 0x1fU) << 11U) |
                    (((clear_color >> 18U) & 0x3fU) << 5U) |
                    ((clear_color >> 11U) & 0x1fU));
                ++engine.fences;
            }
        }
    }
    if (engine.held)
        engine.csr[RIX_DRV_CSR_STATUS / 4U] = 0U;
    else
        engine_land();
}

static uint32_t engine_csr_read(void *context, uint32_t offset)
{
    (void)context;
    return offset / 4U < 32U ? engine.csr[offset / 4U] : 0U;
}

static void engine_csr_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    if (offset / 4U < 32U)
        engine.csr[offset / 4U] = value;
}

static uint32_t engine_fifo_read(void *context, uint32_t offset)
{
    (void)context;
    return engine.fifo[offset / 4U];
}

static void engine_fifo_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    if (offset == RIX_DRV_FIFO_TDFD) {
        assert(engine.packet_words < RIX_DRV_FIFO_MAX_PACKET_WORDS + 2U);
        engine.packet[engine.packet_words++] = value;
        return;
    }
    engine.fifo[offset / 4U] = value;
    if (offset == RIX_DRV_FIFO_TDFR) {
        engine.packet_words = 0U;
    } else if (offset == RIX_DRV_FIFO_TLF) {
        engine_commit();
        engine.packet_words = 0U;
    }
}

static void engine_cache(void *context, uintptr_t address, size_t bytes)
{
    (void)context;
    (void)address;
    (void)bytes;
}

static int engine_can_park(void *context)
{
    (void)context;
    return !engine.cannot_park;
}

static void engine_wait(void *context)
{
    (void)context;
    if (g_on_wait != NULL)
        g_on_wait();
    else
        engine_land();
}

static void engine_install(size_t texture_bytes)
{
    MiniGLRixPlatform platform;
    unsigned i;

    memset(&engine, 0, sizeof(engine));
    engine.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    engine.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    engine.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    engine.fifo[RIX_DRV_FIFO_TDFV / 4U] = RIX_DRV_FIFO_LEGACY_VACANCY;
    engine.texture_bytes = texture_bytes;
    memset(&platform, 0, sizeof(platform));
    platform.context = &engine;
    platform.csr_read = engine_csr_read;
    platform.csr_write = engine_csr_write;
    platform.fifo_read = engine_fifo_read;
    platform.fifo_write = engine_fifo_write;
    platform.cache_clean = engine_cache;
    platform.cache_invalidate = engine_cache;
    platform.can_park = engine_can_park;
    platform.yield_wait = engine_wait;
    platform.async_feed = 1U;
    platform.command_buffer_count = MINIGL_RIX_COMMAND_BUFFERS;
    for (i = 0U; i < MINIGL_RIX_COMMAND_BUFFERS; ++i) {
        platform.command_buffer[i] = engine.lists[i];
        platform.command_address[i] = LIST_ADDRESS + i * LIST_BYTES;
    }
    platform.command_capacity = LIST_BYTES;
    platform.white_texture = engine.white;
    platform.white_texture_address = 0x200000U;
    platform.white_texture_bytes = sizeof(engine.white);
    platform.texture_memory = engine.textures;
    platform.texture_address = 0x300000U;
    platform.texture_bytes = texture_bytes;
    minigl_raster_set_rix_platform(&platform);
}

/* --- The flip service: the first thing a present does with card memory -- */

static void (*g_on_copy)(void);

static uint32_t native_begin(uint32_t front, uint32_t pitch, uint32_t rows)
{
    (void)front;
    (void)pitch;
    (void)rows;
    if (g_on_copy != NULL)
        g_on_copy();
    return 0U;
}

static void native_submit(uint32_t page) { (void)page; }
static void native_end(void) { }
static void native_settle(uint32_t address, uint32_t bytes)
{
    (void)address;
    (void)bytes;
}

static const zzm_native_present_service_t native_present = {
    1U, offsetof(zzm_native_present_service_t, wait_shown),
    native_begin, native_submit, native_settle, native_end, NULL
};

/* --- Wire packets ----------------------------------------------------- */

static struct {
    uint8_t bytes[16384];
    uint32_t length;
    uint32_t commands;
} packet;

static void packet_begin(void)
{
    packet.length = 16U;
    packet.commands = 0U;
}

static void packet_add(uint32_t opcode, const uint32_t *words, uint32_t count)
{
    uint32_t i;

    assert(packet.length + 8U + count * 4U <= sizeof(packet.bytes));
    mw_put_be32(packet.bytes + packet.length, opcode);
    mw_put_be32(packet.bytes + packet.length + 4U, count * 4U);
    packet.length += 8U;
    for (i = 0U; i < count; ++i, packet.length += 4U)
        mw_put_be32(packet.bytes + packet.length, words[i]);
    ++packet.commands;
}

static void packet_end(void)
{
    mw_put_be32(packet.bytes, MW_MAGIC);
    mw_put_be32(packet.bytes + 4U, MW_VERSION);
    mw_put_be32(packet.bytes + 8U, packet.length);
    mw_put_be32(packet.bytes + 12U, packet.commands);
}

#define ONE_F 0x3f800000U
#define MINUS_ONE_F 0xbf800000U
#define ADD(opcode, ...) do { \
        static const uint32_t words_[] = { __VA_ARGS__ }; \
        packet_add(opcode, words_, sizeof(words_) / sizeof(words_[0])); \
    } while (0)

/* Colour, opaque red. */
static void add_clear(void) { ADD(MW_CLEAR, 1U, ONE_F, 0U, 0U, ONE_F, ONE_F); }
static void add_present(void) { packet_add(MW_PRESENT, NULL, 0U); }

static void span_words(uint32_t words[12], uint32_t flags, uint32_t card_offset)
{
    const uint32_t request[12] = {
        MW_BLIT | flags, 4U /* RGB565PC */, WIDTH * 2U, 0U, 0U, 1U,
        0U, 0U, WIDTH, HEIGHT, card_offset, SPAN_BYTES
    };

    memcpy(words, request, sizeof(request));
}

static void add_span(uint32_t flags, uint32_t card_offset)
{
    uint32_t words[12];

    span_words(words, flags, card_offset);
    packet_add(MW_PRESENT_SPAN, words, 12U);
}

static void add_draw_buffer(uint32_t buffer)
{
    const uint32_t words[3] = { MW_DRAW_BUFFER, 1U, buffer };

    packet_add(MW_STATE, words, 3U);
}

static void add_target(uint32_t buffers)
{
    const uint32_t words[6] = { WIDTH, HEIGHT, buffers, 16U, WIDTH, HEIGHT };

    packet_add(MW_TARGET, words, 6U);
}

static void add_blend(void) { ADD(MW_STATE, MW_BLEND, 1U, 1U); }

static void add_texture_stage(uint32_t unit)
{
    const uint32_t words[6] = { MW_TEXTURE_STAGE, 4U, unit, 1U, 1U, 0x2100U };

    packet_add(MW_STATE, words, 6U);
}

/* A triangle with texture coordinates. */
static void add_draw(void)
{
    static const uint32_t position[3][2] = {
        { 0U, ONE_F }, { MINUS_ONE_F, MINUS_ONE_F }, { ONE_F, MINUS_ONE_F }
    };
    static const uint32_t texcoord[3][2] = { { 0U, 0U }, { ONE_F, 0U }, { 0U, ONE_F } };
    uint32_t words[2U + 3U * MW_OBJECT_WORDS];
    unsigned v, i;

    memset(words, 0, sizeof(words));
    words[0] = 4U; /* GL_TRIANGLES */
    words[1] = 3U;
    for (v = 0U; v < 3U; ++v) {
        uint32_t *vertex = words + 2U + v * MW_OBJECT_WORDS;

        vertex[0] = position[v][0];
        vertex[1] = position[v][1];
        vertex[3] = ONE_F;
        for (i = 4U; i < 8U; ++i)
            vertex[i] = ONE_F;
        vertex[8] = texcoord[v][0];
        vertex[9] = texcoord[v][1];
        vertex[11] = ONE_F;
    }
    packet_add(MW_DRAW_OBJECT, words, 2U + 3U * MW_OBJECT_WORDS);
}

/* Texture 1: 16 x 16 opaque red RGBA8, linear without mipmaps. */
static void add_texture_image(void)
{
    uint32_t words[14U + 256U];
    unsigned i;
    static const uint32_t header[14] = {
        1U, 0U, 0x1908U, 16U, 16U, 0x1908U, 0x1401U, 4U, 0U, 0U, 0U, 0U, 0U, 1024U
    };

    memcpy(words, header, sizeof(header));
    for (i = 14U; i < 14U + 256U; ++i)
        words[i] = 0xff0000ffU;
    packet_add(MW_TEXTURE_IMAGE_RAW, words, 14U + 256U);
    ADD(MW_TEXTURE_PARAM, 1U, 0x2801U, 0x2601U);
}

/* Its lower left quarter turns green. */
static void add_texture_sub_image(void)
{
    uint32_t words[15U + 64U];
    unsigned i;
    static const uint32_t header[15] = {
        1U, 0U, 0U, 0U, 8U, 8U, 0x1908U, 0x1401U, 4U, 0U, 0U, 0U, 0U, 0U, 256U
    };

    memcpy(words, header, sizeof(header));
    for (i = 15U; i < 15U + 64U; ++i)
        words[i] = 0x00ff00ffU;
    packet_add(MW_TEXTURE_SUB_RAW, words, 15U + 64U);
}

/* One frame: draw, swap, present. */
static void frame_to(uint32_t flags, uint32_t card_offset)
{
    packet_begin();
    add_clear();
    add_present();
    add_span(flags, card_offset);
    packet_end();
}

static void frame(uint32_t flags) { frame_to(flags, CARD_OFFSET); }

/* --- Service, host side ----------------------------------------------- */

static uint8_t window[MW_WINDOW_SIZE_Z3];
/* Card memory, page aligned so part of a span can be made unwritable. */
#define VRAM_PAGE 4096U
static uint8_t vram[0x40000] __attribute__((aligned(VRAM_PAGE)));
static uint32_t produced;

#define CTRL ((volatile ZZ9KMiniGLControlBlockV9 *)(void *)window)
#define STATUS ((volatile ZZ9KMiniGLStatusV9 *)(void *)(window + MW_WINDOW_STATUS_OFFSET))

static void host_store(const volatile uint32_t *field, uint32_t value)
{
    mw_wire_st32((volatile uint32_t *)(void *)field, value);
}

static mw_ctx *g_context;
static uint32_t g_source;  /* the buffer of the frame the present shows */
static uint16_t g_pixel;   /* what the engine draws into it */
static int g_rehold;       /* hold the engine again after a wait */
static struct {
    unsigned waits;
    int untouched;
    uint32_t consumed, fence, op_done;
    unsigned copies;
    uint32_t copy_consumed, copy_front, copy_draw_buffer, copy_buffers;
    int copy_blend;
} seen;

static void host_setup_with(size_t texture_bytes)
{
    g_on_wait = NULL;
    g_on_copy = NULL;
    g_on_clock = NULL;
    g_ticking = 0;
    g_rehold = 0;
    g_rasterix = 1;
    g_pixel = FRAME_PIXEL;
    memset(&seen, 0, sizeof(seen));
    engine_install(texture_bytes);
    minigl_platform_set_native_present(&native_present);
    assert(mw_service_bind_region(window, sizeof(window)) == 1);
    mw_service_set_host_vram(vram, 0x01000000U);
    memset(vram, VRAM_FILL, sizeof(vram));
    produced = 0U;
    minigl_profile_set_enabled(0);
    minigl_profile_set_enabled(1);
}

static void host_setup(void) { host_setup_with(sizeof(engine.textures)); }

static mw_ctx *open_context(uint32_t flags, uint32_t *handle)
{
    mw_ctx *c;

    assert(mw_service_open(WIDTH, HEIGHT, flags, handle) == MW_STATUS_OK);
    c = mw_service_test_context(*handle);
    assert(c != NULL);
    return c;
}

/* Publishes the packet in the next ring slot. */
static void publish(uint32_t handle)
{
    uint32_t slot = produced % 2U;

    memcpy(window + MW_WINDOW_SLOT0_OFFSET + slot * MW_WINDOW_SLOT_STRIDE_Z3,
           packet.bytes, packet.length);
    host_store(&CTRL->op_handle, handle);
    host_store(&CTRL->producer_seq, ++produced);
}

static void send(uint32_t handle)
{
    publish(handle);
    (void)mw_service_poll();
}

static uint32_t consumed(void) { return mw_wire_ld32(&CTRL->consumer_seq); }
static uint32_t fence(void) { return mw_wire_ld32(&CTRL->completion_fence); }
static uint32_t counted(MiniGLProfileCounter which) { return g_minigl_profile_counts[which]; }

/* No forced completion but `cause`, which happened once; -1: none at all. */
static int forced_only(int cause)
{
    int i;

    for (i = 0; i < 4; ++i)
        if (counted((MiniGLProfileCounter)(MGLP_N_FORCED_PRESENT + i)) !=
            (i == cause ? 1U : 0U))
            return 0;
    return 1;
}

static int vram_untouched(void)
{
    size_t i;

    for (i = 0U; i < sizeof(vram); ++i)
        if (vram[i] != VRAM_FILL)
            return 0;
    return 1;
}

static int vram_holds(uint32_t card_offset, uint16_t pixel)
{
    uint32_t i;

    for (i = 0U; i < PIXELS; ++i)
        if (vram[card_offset + 2U * i] != (uint8_t)pixel ||
            vram[card_offset + 2U * i + 1U] != (uint8_t)(pixel >> 8))
            return 0;
    return 1;
}

/* What the engine leaves in a buffer once it has drawn it. */
static void paint(mw_ctx *c, uint32_t index, uint16_t pixel)
{
    uint16_t *surface = (uint16_t *)(void *)c->color_buffers[index];
    uint32_t i;

    for (i = 0U; i < PIXELS; ++i)
        surface[i] = pixel;
}

/* --- Observers -------------------------------------------------------- */

/* At the first wait for the engine: note what the host can see, then let the
 * engine finish the frame. */
static void observe_and_finish(void)
{
    if (seen.waits++ == 0U) {
        seen.consumed = consumed();
        seen.fence = fence();
        seen.op_done = mw_wire_ld32(&CTRL->op_done_seq);
        seen.untouched = vram_untouched();
        paint(g_context, g_source, g_pixel);
    }
    engine_land();
    engine.held = g_rehold;
}

/* The engine never finishes: the bounded wait gives up. */
static void observe_and_stall(void)
{
    ++seen.waits;
    engine.cannot_park = 1;
}

/* What the first copy of card memory saw. */
static void note_copy(void)
{
    if (seen.copies++ != 0U)
        return;
    seen.copy_consumed = consumed();
    seen.copy_blend = g_context->state.blend_enabled;
    seen.copy_front = g_context->state.target.front;
    seen.copy_draw_buffer = g_context->state.draw_buffer;
    seen.copy_buffers = g_context->state.target.buffer_count;
}

/* The held engine finishes the frame whose present is pending, and the next
 * poll of an idle worker finds it. */
static void finish_frame_and_poll(void)
{
    paint(g_context, g_source, g_pixel);
    engine_land();
    /* Later waits, a destroy's among them, are not this frame's. */
    g_on_wait = NULL;
    (void)mw_service_poll();
}

/* Sends what `packet` holds with a held engine; its present stays pending. */
static void send_held(uint32_t handle, mw_ctx *c)
{
    const uint32_t before = fence();

    g_context = c;
    seen.waits = 0U;
    engine.held = 1;
    g_on_wait = observe_and_finish;
    send(handle);
    g_source = c->state.target.front;
    assert(mw_host_present_pending());
    assert(seen.waits == 0U && consumed() == produced && fence() == before);
    assert(vram_untouched());
}

static void send_held_frame(uint32_t handle, mw_ctx *c)
{
    frame(MW_PRESENT_SPAN_DEFER);
    send_held(handle, c);
}

/* --- Tests ------------------------------------------------------------- */

static void test_capability_needs_rasterix(void)
{
    host_setup();
    assert(mw_wire_ld32(&STATUS->capabilities) & MW_CAP_PRESENT_DEFER);
    g_rasterix = 0;
    mw_service_init();
    assert(!(mw_wire_ld32(&STATUS->capabilities) & MW_CAP_PRESENT_DEFER));
    printf("PASS: test_capability_needs_rasterix\n");
}

static void test_release_makes_the_next_poll_copy(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    assert(mw_wire_ld32(&CTRL->slot_status[0]) == MW_STATUS_OK);
    assert(counted(MGLP_N_DEFERRED) == 1U);
    g_now += 5000U;
    finish_frame_and_poll();
    assert(fence() == 1U && !mw_host_present_pending());
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(counted(MGLP_N_DEFER_LAG_US) == 5000U && forced_only(-1));
    assert(counted(MGLP_N_DEFER_LAG_SAMPLES) == 1U);
    assert(seen.waits == 0U && c->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_release_makes_the_next_poll_copy\n");
}

/* The engine finishing wakes nobody, so a worker with a pending present must
 * keep polling. */
static void test_pending_present_never_parks(void)
{
    uint32_t handle;
    mw_ctx *c;
    int i;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    for (i = 0; i < 3; ++i) {
        assert(mw_service_has_work());
        assert(mw_service_poll() != 0);
    }
    finish_frame_and_poll();
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(!mw_service_has_work() && mw_service_poll() == 0);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_pending_present_never_parks\n");
}

/* A finished engine: the copy happens before the next packet starts. */
static void test_finished_frame_is_copied_between_packets(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    g_context = c;
    g_on_copy = note_copy;
    frame(MW_PRESENT_SPAN_DEFER);
    publish(handle);
    packet_begin();
    add_blend();
    packet_end();
    publish(handle);
    (void)mw_service_poll();
    assert(seen.copies == 1U && !seen.copy_blend);
    assert(consumed() == 2U && fence() == 2U && forced_only(-1));
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_finished_frame_is_copied_between_packets\n");
}

static void land_after_blend(void)
{
    if (g_context->state.blend_enabled && engine.held) {
        paint(g_context, g_source, FRAME_PIXEL);
        engine_land();
    }
}

/* The engine finishing in the middle of a long packet does not wait for the
 * packet's end. */
static void test_finished_frame_is_copied_between_commands(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    packet_begin();
    add_blend();
    add_clear();
    add_clear();
    packet_end();
    g_on_copy = note_copy;
    g_on_clock = land_after_blend;
    g_ticking = 1;
    send(handle);
    g_on_clock = NULL;
    assert(seen.copies == 1U && seen.copy_blend && seen.copy_consumed == 1U);
    assert(seen.waits == 0U && forced_only(-1));
    assert(consumed() == 2U && fence() == 2U);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_finished_frame_is_copied_between_commands\n");
}

static void test_without_the_flag_both_counters_wait_for_the_copy(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    g_context = c;
    g_source = c->state.target.back;
    engine.held = 1;
    g_on_wait = observe_and_finish;
    frame(0U);
    send(handle);
    assert(seen.waits != 0U);
    assert(seen.consumed == 0U && seen.fence == 0U);
    assert(consumed() == 1U && fence() == 1U);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(counted(MGLP_N_DEFERRED) == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_without_the_flag_both_counters_wait_for_the_copy\n");
}

/* The present keeps its own time: 3 s after the record it waits for the frame,
 * and a wait that gives up is the context's GL error. */
static void test_present_times_out_on_its_own(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    g_on_wait = observe_and_stall;
    g_now += 2900000U;
    (void)mw_service_poll();
    assert(mw_host_present_pending() && seen.waits == 0U && c->error == 0U);
    g_now += 200000U;
    (void)mw_service_poll();
    assert(!mw_host_present_pending() && seen.waits != 0U);
    assert(fence() == 1U && c->error == GL_INVALID_OPERATION_ERROR);
    assert(vram_untouched() && forced_only(-1));
    engine_land();
    engine.cannot_park = 0;
    g_on_wait = NULL;
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_present_times_out_on_its_own\n");
}

/* A FIFO error while the frame's list is being fed: the present can't happen,
 * which the context learns without waiting 3 s. */
static void test_engine_failure_ends_the_wait(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    engine.fifo[RIX_DRV_FIFO_TDFV / 4U] = 0U;
    frame(MW_PRESENT_SPAN_DEFER);
    send_held(handle, c);
    engine.fifo[RIX_DRV_FIFO_TDFV / 4U] = RIX_DRV_FIFO_LEGACY_VACANCY;
    engine.fifo[RIX_DRV_FIFO_ISR / 4U] = RIX_DRV_FIFO_ISR_TPOE;
    (void)mw_service_poll();
    assert(!mw_host_present_pending() && fence() == 1U);
    assert(c->error == GL_INVALID_OPERATION_ERROR && vram_untouched());
    engine_land();
    engine.fifo[RIX_DRV_FIFO_ISR / 4U] = 0U;
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_engine_failure_ends_the_wait\n");
}

/* Frames that each stay pending for a second, for longer than any watchdog. */
static void test_streaming_does_not_trip_a_watchdog(void)
{
    uint32_t handle;
    mw_ctx *c;
    uint16_t k;

    host_setup();
    c = open_context(0U, &handle);
    g_context = c;
    for (k = 0U; k < 6U; ++k) {
        if (k != 0U) {
            paint(c, g_source, (uint16_t)(FRAME_PIXEL + k - 1U));
            engine_land();
        }
        engine.held = 1;
        frame(MW_PRESENT_SPAN_DEFER);
        send(handle);
        g_source = c->state.target.front;
        assert(mw_host_present_pending());
        if (k != 0U)
            assert(vram_holds(CARD_OFFSET, (uint16_t)(FRAME_PIXEL + k - 1U)));
        g_now += 1000000U;
        assert(c->error == 0U && !minigl_raster_engine_failed());
    }
    engine_land();
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_streaming_does_not_trip_a_watchdog\n");
}

/* A present elsewhere: two clip rectangles, so the request differs from a
 * one-rectangle one in destination, clip list and length. */
static void frame_in_two_rects(uint32_t card_offset)
{
    const uint32_t words[16] = {
        MW_BLIT | MW_PRESENT_SPAN_DEFER, 4U, WIDTH * 2U, 0U, 0U, 2U,
        0U, 0U, WIDTH, HEIGHT / 2U, 0U, HEIGHT / 2U, WIDTH, HEIGHT,
        card_offset, SPAN_BYTES
    };

    packet_begin();
    add_clear();
    add_present();
    packet_add(MW_PRESENT_SPAN, words, 16U);
    packet_end();
}

/* Frame N+1 is built while N is still being drawn; its present, and only its
 * present, waits for N, and card memory sees N before N+1.  N's request was
 * copied out of its slot: the third packet reuses that slot with another one
 * before N is shown. */
static void test_next_frame_runs_while_this_one_is_drawn(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    packet_begin();
    add_blend();
    add_clear();
    add_draw();
    packet_end();
    send(handle);
    assert(seen.waits == 0U && mw_host_present_pending());
    assert(consumed() == 2U && fence() == 0U && vram_untouched());

    g_rehold = 1;
    frame_in_two_rects(CARD_OFFSET_2);
    send(handle);
    assert(seen.waits != 0U && seen.untouched);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(!vram_holds(CARD_OFFSET_2, FRAME_PIXEL));
    assert(mw_host_present_pending() && forced_only(MW_PRESENT_FORCED_BY_PRESENT));
    /* N is done; the third packet's own present holds the fence before it. */
    assert(consumed() == 3U && fence() == 2U);
    paint(c, c->state.target.front, NEXT_PIXEL);
    engine_land();
    (void)mw_service_poll();
    assert(vram_holds(CARD_OFFSET_2, NEXT_PIXEL) && vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(fence() == 3U && c->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_next_frame_runs_while_this_one_is_drawn\n");
}

/* Three buffers: each present shows the buffer its frame was drawn into, and
 * a change of the buffer count shows it before the buffers go. */
static void test_three_buffers_and_a_buffer_count_change(void)
{
    uint32_t handle;
    mw_ctx *c;
    uint32_t previous = 3U;
    uint16_t k;

    host_setup();
    c = open_context(0U, &handle);
    g_context = c;
    packet_begin();
    add_target(3U);
    packet_end();
    send(handle);
    assert(c->state.target.buffer_count == 3U);
    g_rehold = 1;
    g_on_wait = observe_and_finish;
    engine.held = 1;
    for (k = 0U; k < 5U; ++k) {
        seen.waits = 0U;
        g_pixel = (uint16_t)(FRAME_PIXEL + k - 1U);
        frame(MW_PRESENT_SPAN_DEFER);
        send(handle);
        assert(mw_host_present_pending() && c->error == 0U);
        if (k != 0U) {
            assert(seen.waits != 0U);
            assert(vram_holds(CARD_OFFSET, (uint16_t)(FRAME_PIXEL + k - 1U)));
        }
        g_source = c->state.target.front;
        assert(g_source != previous && g_source != c->state.target.back);
        previous = g_source;
    }
    assert(counted(MGLP_N_FORCED_PRESENT) == 4U);

    seen.waits = 0U;
    g_rehold = 0;
    g_pixel = (uint16_t)(FRAME_PIXEL + 4U);
    packet_begin();
    add_target(2U);
    packet_end();
    send(handle);
    assert(seen.waits != 0U && !mw_host_present_pending());
    assert(counted(MGLP_N_FORCED_COMMAND) == 1U);
    assert(vram_holds(CARD_OFFSET, (uint16_t)(FRAME_PIXEL + 4U)));
    assert(c->state.target.buffer_count == 2U);

    g_pixel = NEXT_PIXEL;
    memset(vram, VRAM_FILL, sizeof(vram));
    send_held_frame(handle, c);
    finish_frame_and_poll();
    assert(vram_holds(CARD_OFFSET, NEXT_PIXEL) && c->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_three_buffers_and_a_buffer_count_change\n");
}

/* A CPU draw in frame N+1 whose drain fails makes the renderer replace the
 * context's buffers: the pending frame goes with the old ones. */
static void test_replaced_target_drops_the_present(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    /* The next list to be fed fails, with the pending frame's already in. */
    engine.fifo[RIX_DRV_FIFO_ISR / 4U] = RIX_DRV_FIFO_ISR_TPOE;
    packet_begin();
    ADD(MW_CLEAR, 3U, 0U, 0U, 0U, ONE_F, ONE_F);
    add_texture_stage(2U);
    add_draw();
    packet_end();
    send(handle);
    assert(c->rix_target_quarantined);
    assert(!mw_host_present_pending() && vram_untouched());
    assert(fence() == consumed() && c->error == 0U && forced_only(-1));
    engine_land();
    engine.fifo[RIX_DRV_FIFO_ISR / 4U] = 0U;
    g_on_wait = NULL;
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_replaced_target_drops_the_present\n");
}

/* Commands of a later packet that can't change the pending frame or where it
 * goes run without waiting for it. */
static void row_state(void) { add_blend(); }
static void row_same_draw_buffer(void) { add_draw_buffer(GL_BACK_BUFFER); }
static void row_clear(void) { add_clear(); }
static void row_draw(void) { add_draw(); }
static void row_texture(void) { add_texture_image(); }
static void row_texture_delete(void) { ADD(MW_TEXTURE_DELETE, 7U); }

/* Everything else waits for it first. */
static void row_front(void) { add_draw_buffer(GL_FRONT_BUFFER); add_clear(); }
static void row_target(void) { add_target(3U); }
static void row_upload(void) { ADD(MW_UPLOAD, 0U, 0U, 1U, 1U, 0xff0000ffU); }
static void row_draw_image(void)
{
    ADD(MW_DRAW_IMAGE, MW_DRAW_IMAGE_RGBA8, 0U, 0U, 0U, ONE_F, ONE_F, 1U, 1U,
        ONE_F, ONE_F, ONE_F, ONE_F, 0xff0000ffU);
}
static void row_accum(void) { ADD(MW_ACCUM, 0x0101U, ONE_F); }
static void row_texture_copy(void)
{
    ADD(MW_TEXTURE_COPY, 2U, 0U, 0x1908U, 0U, 0U, 0U, 0U, 4U, 4U, 0U);
}
static void row_cube_copy(void)
{
    ADD(MW_TEXTURE_CUBE_COPY, 3U, 0U, 0U, 0x1908U, 0U, 0U, 0U, 0U, 4U, 4U, 0U);
}
static void row_renderbuffer(void) { ADD(MW_RENDERBUFFER, 2U, 0x8058U, 4U, 4U); }
static void row_framebuffer(void) { ADD(MW_FRAMEBUFFER, 0U, 0U, 0U, 0U, 0U, 0U, 0U); }
static void row_mipmap(void) { ADD(MW_GENERATE_MIPMAP, 4U, 0x0de1U); }
static void row_present(void) { add_present(); }
static void row_span(void) { add_span(MW_PRESENT_SPAN_DEFER, CARD_OFFSET_2); }
static void row_sync(void) { ADD(MW_SYNC, 1U); }

static void test_every_command_row(void)
{
    static const struct {
        const char *name;
        void (*add)(void);
        int cause; /* -1: may run while the present is pending */
    } rows[] = {
        { "state", row_state, -1 },
        { "unchanged draw buffer", row_same_draw_buffer, -1 },
        { "clear", row_clear, -1 },
        { "draw", row_draw, -1 },
        { "texture image and parameter", row_texture, -1 },
        { "texture delete", row_texture_delete, -1 },
        { "draw buffer change", row_front, MW_PRESENT_FORCED_BY_COMMAND },
        { "target", row_target, MW_PRESENT_FORCED_BY_COMMAND },
        { "upload", row_upload, MW_PRESENT_FORCED_BY_COMMAND },
        { "draw image", row_draw_image, MW_PRESENT_FORCED_BY_COMMAND },
        { "accumulation", row_accum, MW_PRESENT_FORCED_BY_COMMAND },
        { "texture copy", row_texture_copy, MW_PRESENT_FORCED_BY_COMMAND },
        { "cube copy", row_cube_copy, MW_PRESENT_FORCED_BY_COMMAND },
        { "renderbuffer", row_renderbuffer, MW_PRESENT_FORCED_BY_COMMAND },
        { "framebuffer", row_framebuffer, MW_PRESENT_FORCED_BY_COMMAND },
        { "generate mipmap", row_mipmap, MW_PRESENT_FORCED_BY_COMMAND },
        { "next present", row_present, MW_PRESENT_FORCED_BY_PRESENT },
        { "next present span", row_span, MW_PRESENT_FORCED_BY_PRESENT },
        { "sync", row_sync, MW_PRESENT_FORCED_BY_SYNC }
    };
    unsigned i;

    for (i = 0U; i < sizeof(rows) / sizeof(rows[0]); ++i) {
        uint32_t handle;
        mw_ctx *c;

        host_setup();
        c = open_context(0U, &handle);
        send_held_frame(handle, c);
        packet_begin();
        rows[i].add();
        packet_end();
        g_on_copy = note_copy;
        send(handle);
        if (mw_wire_ld32(&CTRL->slot_status[1]) != MW_STATUS_OK) {
            printf("FAIL: %s was rejected\n", rows[i].name);
            assert(0);
        }
        if (rows[i].cause < 0) {
            if (seen.waits != 0U || !mw_host_present_pending() || fence() != 0U ||
                !vram_untouched() || !forced_only(-1)) {
                printf("FAIL: %s did not run beside the pending present\n", rows[i].name);
                assert(0);
            }
            finish_frame_and_poll();
        } else {
            /* Forced inside the packet, before the command changed anything
             * the present reads and before the slot was released. */
            if (seen.waits == 0U || !seen.untouched || seen.consumed != 1U ||
                seen.copy_consumed != 1U || seen.copy_front != g_source ||
                seen.copy_draw_buffer != GL_BACK_BUFFER || seen.copy_buffers != 2U ||
                !forced_only(rows[i].cause)) {
                printf("FAIL: %s did not wait for the present first\n", rows[i].name);
                assert(0);
            }
            if (mw_host_present_pending())
                (void)mw_service_poll();
        }
        if (mw_host_present_pending() || !vram_holds(CARD_OFFSET, FRAME_PIXEL) ||
            fence() != 2U) {
            printf("FAIL: %s: frame not shown, or fence %lu\n", rows[i].name,
                   (unsigned long)fence());
            assert(0);
        }
        engine_land();
        assert(mw_service_close(handle) == MW_STATUS_OK);
    }
    printf("PASS: test_every_command_row\n");
}

/* Synchronous ops on the pending present's context, and its destruction. */
static void test_every_op_row(void)
{
    static const struct {
        const char *name;
        uint32_t op, request[11], words, arg2, arg3;
        int cause;
    } rows[] = {
        { "readback", 3U, { 0 }, 0U, 1U, 0U, MW_PRESENT_FORCED_BY_SYNC },
        { "read pixels", 5U, { MW_READ_PIXELS, 0x1908U, 0U, 0U, 1U, 1U }, 6U, 0U, 64U,
          MW_PRESENT_FORCED_BY_SYNC },
        { "blit", 6U, { MW_BLIT, 4U, WIDTH * 2U, 0U, 0U, 1U, 0U, 0U, WIDTH, HEIGHT },
          10U, CARD_OFFSET_2, SPAN_BYTES, MW_PRESENT_FORCED_BY_SYNC },
        { "capture", 6U, { MW_CAPTURE, 4U, WIDTH * 2U, 0U, 0U, 1U, 0U, 0U, WIDTH, HEIGHT },
          10U, CARD_OFFSET_2, SPAN_BYTES, MW_PRESENT_FORCED_BY_SYNC },
        { "destroy", 4U, { 0 }, 0U, 0U, 0U, MW_PRESENT_FORCED_BY_CONTEXT }
    };
    unsigned i, word;

    for (i = 0U; i < sizeof(rows) / sizeof(rows[0]); ++i) {
        uint32_t handle;
        mw_ctx *c;

        host_setup();
        c = open_context(0U, &handle);
        send_held_frame(handle, c);
        for (word = 0U; word < rows[i].words; ++word)
            mw_put_be32(window + MW_WINDOW_REPLY_OFFSET_Z3 + 4U * word,
                        rows[i].request[word]);
        host_store(&CTRL->op_handle, handle);
        host_store(&CTRL->op_code, rows[i].op);
        host_store(&CTRL->op_arg1, rows[i].op == 3U ? 0U : 4U * rows[i].words);
        host_store(&CTRL->op_arg2, rows[i].arg2);
        host_store(&CTRL->op_arg3, rows[i].arg3);
        host_store(&CTRL->op_seq, 1U);
        (void)mw_service_poll();
        if (mw_wire_ld32(&CTRL->op_done_seq) != 1U ||
            mw_wire_ld32(&CTRL->op_status) != MW_STATUS_OK ||
            seen.waits == 0U || seen.op_done != 0U || !seen.untouched ||
            !forced_only(rows[i].cause) || fence() != 1U ||
            !vram_holds(CARD_OFFSET, FRAME_PIXEL)) {
            printf("FAIL: %s did not wait for the present first\n", rows[i].name);
            assert(0);
        }
        engine_land();
        if (rows[i].op != 4U)
            assert(mw_service_close(handle) == MW_STATUS_OK);
    }
    printf("PASS: test_every_op_row\n");
}

/* Creating a context from the wire waits its turn without blocking; from the
 * host API or an ARM app, taking the rasterizer waits for the frame. */
static void test_another_context_rows(void)
{
    uint32_t handle, other_handle;
    mw_ctx *c, *app;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    host_store(&CTRL->op_code, 1U);
    host_store(&CTRL->op_arg1, WIDTH);
    host_store(&CTRL->op_arg2, HEIGHT);
    host_store(&CTRL->op_arg3, 0U);
    host_store(&CTRL->op_seq, 1U);
    (void)mw_service_poll();
    assert(mw_wire_ld32(&CTRL->op_done_seq) == 0U && seen.waits == 0U);
    assert(mw_host_present_pending());
    finish_frame_and_poll();
    (void)mw_service_poll();
    assert(mw_wire_ld32(&CTRL->op_done_seq) == 1U && forced_only(-1));
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(mw_service_close(mw_wire_ld32(&CTRL->op_reply_handle)) == MW_STATUS_OK);
    assert(mw_service_close(handle) == MW_STATUS_OK);

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    assert(mw_service_open(WIDTH, HEIGHT, 0U, &other_handle) == MW_STATUS_OK);
    assert(seen.waits != 0U && seen.untouched);
    assert(forced_only(MW_PRESENT_FORCED_BY_CONTEXT) && fence() == 1U);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(mw_service_close(handle) == MW_STATUS_OK);
    assert(mw_service_close(other_handle) == MW_STATUS_OK);

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    app = mw_host_create(8U, 8U);
    assert(app != NULL);
    assert(seen.waits != 0U && seen.untouched);
    assert(forced_only(MW_PRESENT_FORCED_BY_CONTEXT) && fence() == 1U);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    mw_host_destroy(app);
    assert(mw_service_close(handle) == MW_STATUS_OK);

    /* The host API's destroy, as the module uses it. */
    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    assert(seen.waits != 0U && seen.untouched);
    assert(forced_only(MW_PRESENT_FORCED_BY_CONTEXT) && fence() == 1U);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    printf("PASS: test_another_context_rows\n");
}

static void test_second_context_packet_waits(void)
{
    uint32_t handle, other_handle;
    mw_ctx *c, *other;

    host_setup();
    other = open_context(0U, &other_handle);
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    packet_begin();
    add_clear();
    packet_end();
    send(other_handle);
    assert(consumed() == 1U && fence() == 0U && seen.waits == 0U);
    assert(mw_host_present_pending() && vram_untouched());
    finish_frame_and_poll();
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(consumed() == 2U && fence() == 2U && forced_only(-1));
    assert(c->error == 0U && other->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    assert(mw_service_close(other_handle) == MW_STATUS_OK);
    printf("PASS: test_second_context_packet_waits\n");
}

/* A rejected packet runs nothing: its slot comes back with its status, and the
 * fence stays for the present. */
static void test_rejected_packet_while_pending(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    packet_begin();
    ADD(0x7fU, 0U);
    packet_end();
    send(handle);
    assert(consumed() == 2U && fence() == 0U && seen.waits == 0U);
    assert(mw_wire_ld32(&CTRL->slot_status[1]) == MW_STATUS_INVALID);
    assert(mw_wire_ld32(&STATUS->error) == MW_STATUS_INVALID);
    assert(mw_host_present_pending());
    finish_frame_and_poll();
    assert(fence() == 2U && vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(c->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_rejected_packet_while_pending\n");
}

/* A draw RasterIX can't do drains the engine and converts the back buffer for
 * the CPU. The pending frame stays RGB565 and is still shown. */
static void test_cpu_draw_in_the_next_frame(void)
{
    uint32_t handle;
    mw_ctx *c;
    uint32_t software;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    software = minigl_raster_draws_software();
    packet_begin();
    add_texture_stage(2U);
    add_draw();
    packet_end();
    send(handle);
    assert(minigl_raster_draws_software() > software);
    /* The drain is not a forced completion. */
    assert(seen.waits != 0U && forced_only(-1));
    assert(c->color_rgb565[g_source] == 1U && !c->color_direct[g_source]);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(c->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_cpu_draw_in_the_next_frame\n");
}

/* Frame N draws with texture 1; frame N+1 changes it while N is still drawn. */
static mw_ctx *textured_frame(uint32_t *handle, size_t texture_bytes)
{
    mw_ctx *c;

    host_setup_with(texture_bytes);
    c = open_context(0U, handle);
    packet_begin();
    add_texture_image();
    add_texture_stage(0U);
    add_clear();
    add_draw();
    add_present();
    add_span(MW_PRESENT_SPAN_DEFER, CARD_OFFSET);
    packet_end();
    send_held(*handle, c);
    return c;
}

static void test_sub_image_of_a_pending_frames_texture(void)
{
    static uint8_t before[sizeof(engine.textures)];
    uint32_t handle;
    mw_ctx *c;
    size_t page, used = 0U, added = 0U;
    static const uint8_t zero[MINIGL_RIX_TEXTURE_PAGE_BYTES];

    c = textured_frame(&handle, sizeof(engine.textures));
    memcpy(before, engine.textures, sizeof(before));
    packet_begin();
    add_texture_sub_image();
    add_draw();
    packet_end();
    send(handle);
    assert(seen.waits == 0U && mw_host_present_pending());
    /* N's list reads the pages it was drawn with: the change went to others. */
    for (page = 0U; page < sizeof(before); page += MINIGL_RIX_TEXTURE_PAGE_BYTES) {
        if (memcmp(before + page, zero, sizeof(zero)) != 0) {
            ++used;
            assert(memcmp(engine.textures + page, before + page,
                          MINIGL_RIX_TEXTURE_PAGE_BYTES) == 0);
        } else if (memcmp(engine.textures + page, zero, sizeof(zero)) != 0) {
            ++added;
        }
    }
    assert(used != 0U && added != 0U);
    finish_frame_and_poll();
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL) && c->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);

    /* No spare page: the write waits for the engine, not for the present. */
    c = textured_frame(&handle, MINIGL_RIX_TEXTURE_PAGE_BYTES);
    packet_begin();
    add_texture_sub_image();
    add_draw();
    packet_end();
    send(handle);
    assert(seen.waits != 0U && seen.untouched && forced_only(-1));
    (void)mw_service_poll();
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL) && c->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_sub_image_of_a_pending_frames_texture\n");
}

static sigjmp_buf g_stop;

static void stop_at_fault(int signal_number)
{
    (void)signal_number;
    siglongjmp(g_stop, 1);
}

/* An app thread that forces the present can be stopped for good in the middle
 * of the copy: the present is still pending afterwards, the context untouched,
 * and the next poll shows the whole frame.  The stop is a fault at the first
 * write past the span's first page. */
static void test_present_survives_a_stop_in_its_copy(void)
{
    struct sigaction action, previous;
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    packet_begin();
    add_clear();
    packet_end();
    send(handle);
    paint(c, g_source, FRAME_PIXEL);
    engine_land();
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_at_fault;
    assert(sigaction(SIGSEGV, &action, &previous) == 0);
    assert(mprotect(vram + CARD_OFFSET + VRAM_PAGE, VRAM_PAGE, PROT_READ) == 0);
    if (sigsetjmp(g_stop, 1) == 0) {
        mw_host_present_force(MW_PRESENT_FORCED_BY_CONTEXT);
        assert(!"the copy was not stopped");
    }
    assert(mprotect(vram + CARD_OFFSET + VRAM_PAGE, VRAM_PAGE, PROT_READ | PROT_WRITE) == 0);
    assert(sigaction(SIGSEGV, &previous, NULL) == 0);
    /* Half a frame is out. */
    assert(vram[CARD_OFFSET] == (uint8_t)FRAME_PIXEL);
    assert(vram[CARD_OFFSET + SPAN_BYTES - 2U] == VRAM_FILL);
    assert(mw_host_present_pending() && mw_service_has_work());
    assert(c->state.target.latest == c->state.target.back && fence() == 0U);
    (void)mw_service_poll();
    assert(!mw_host_present_pending() && fence() == 2U);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL) && c->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_present_survives_a_stop_in_its_copy\n");
}

static void stop_before_publish(void)
{
    siglongjmp(g_stop, 1);
}

/* Stopped after the present ran and its record was cleared, before the fence
 * was published: the lagging fence alone keeps the worker coming. */
static void test_fence_survives_a_stop_before_its_publish(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    send_held_frame(handle, c);
    paint(c, g_source, FRAME_PIXEL);
    engine_land();
    mw_host_set_present_done_hook(stop_before_publish);
    if (sigsetjmp(g_stop, 1) == 0) {
        mw_host_present_force(MW_PRESENT_FORCED_BY_CONTEXT);
        assert(!"not stopped before the publish");
    }
    assert(!mw_host_present_pending() && vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(consumed() == 1U && fence() == 0U);
    /* No further traffic: the worker polls only while there is work. */
    assert(mw_service_has_work());
    (void)mw_service_poll();
    assert(fence() == 1U && !mw_service_has_work());
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_fence_survives_a_stop_before_its_publish\n");
}

static void test_ineligible_presents_run_at_once(void)
{
    static const char *const names[] = {
        "sync", "one buffer", "front draw", "framebuffer object",
        "CPU target", "no swap"
    };
    unsigned which;

    for (which = 0U; which < sizeof(names) / sizeof(names[0]); ++which) {
        uint32_t handle;
        mw_ctx *c;

        host_setup();
        c = open_context(which == 4U ? 1U : 0U, &handle);
        if (which == 1U) {
            packet_begin();
            add_target(1U);
            packet_end();
            assert(mw_host_submit(c, packet.bytes, packet.length) == MW_STATUS_OK);
        }
        packet_begin();
        add_clear();
        if (which != 5U)
            add_present();
        if (which == 2U)
            add_draw_buffer(GL_FRONT_BUFFER);
        if (which == 3U) {
            ADD(MW_RENDERBUFFER, 1U, 0x8058U, WIDTH, HEIGHT);
            ADD(MW_FRAMEBUFFER, 2U, 1U, 0U, 0U, 0U, WIDTH, HEIGHT);
        }
        add_span(MW_PRESENT_SPAN_DEFER | (which == 0U ? MW_PRESENT_SPAN_SYNC : 0U),
                 CARD_OFFSET);
        packet_end();
        assert(mw_host_submit_ring(c, packet.bytes, packet.length, NULL) == MW_STATUS_OK);
        if (mw_host_present_pending() || vram_untouched()) {
            printf("FAIL: %s was deferred\n", names[which]);
            assert(0);
        }
        assert(c->error == 0U);
        assert(mw_service_close(handle) == MW_STATUS_OK);
    }
    printf("PASS: test_ineligible_presents_run_at_once\n");
}

static void test_a_plain_submit_never_defers(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    frame(MW_PRESENT_SPAN_DEFER);
    assert(mw_host_submit(c, packet.bytes, packet.length) == MW_STATUS_OK);
    assert(!mw_host_present_pending() && !vram_untouched());
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_a_plain_submit_never_defers\n");
}

static void drop_by_reset(void) { mw_service_reset(); }
static void drop_by_core_fault(void) { mw_service_on_core1_fault(); }
static void drop_by_rebind(void)
{
    assert(mw_service_bind_region(window, sizeof(window)) == 1);
}
static void drop_by_unbind(void) { (void)mw_service_bind_region(NULL, 0U); }
static void drop_by_init(void) { mw_service_init(); }
static void drop_by_engine_abort(void) { assert(mw_rix_abort_engines()); }
static void drop_by_resync(void)
{
    host_store(&CTRL->producer_seq, consumed() + MW_RING_MAX_OUTSTANDING + 1U);
}

/* The frame is finished, so only dropping the record keeps card memory
 * unchanged. */
static void test_drops_never_write_card_memory(void)
{
    static const struct {
        const char *name;
        void (*drop)(void);
    } cases[] = {
        { "reset", drop_by_reset }, { "core fault", drop_by_core_fault },
        { "rebind", drop_by_rebind }, { "unbind", drop_by_unbind },
        { "init", drop_by_init }, { "engine abort", drop_by_engine_abort },
        { "resync", drop_by_resync }
    };
    unsigned i;

    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint32_t handle;
        mw_ctx *c;

        host_setup();
        c = open_context(0U, &handle);
        send_held_frame(handle, c);
        paint(c, g_source, FRAME_PIXEL);
        engine_land();
        cases[i].drop();
        (void)mw_service_poll();
        if (mw_host_present_pending() || !vram_untouched()) {
            printf("FAIL: %s did not drop the present\n", cases[i].name);
            assert(0);
        }
        /* The dropped present holds no fence back. */
        if (cases[i].drop == drop_by_engine_abort)
            assert(fence() == 1U);
        mw_service_reset();
    }
    printf("PASS: test_drops_never_write_card_memory\n");
}

static void test_validator_accepts_the_flag(void)
{
    static const uint32_t accepted[] = {
        0U, MW_PRESENT_SPAN_SYNC, MW_PRESENT_SPAN_DEFER,
        MW_PRESENT_SPAN_SYNC | MW_PRESENT_SPAN_DEFER
    };
    uint32_t words[12];
    uint8_t payload[48];
    unsigned i, word;

    for (i = 0U; i <= sizeof(accepted) / sizeof(accepted[0]); ++i) {
        const int known = i < sizeof(accepted) / sizeof(accepted[0]);

        span_words(words, known ? accepted[i] : 1U << 29, CARD_OFFSET);
        for (word = 0U; word < 12U; ++word)
            mw_put_be32(payload + 4U * word, words[word]);
        assert(mw_command_valid(MW_PRESENT_SPAN, payload, sizeof(payload)) == known);
    }
    printf("PASS: test_validator_accepts_the_flag\n");
}

int main(void)
{
    test_validator_accepts_the_flag();
    test_capability_needs_rasterix();
    test_release_makes_the_next_poll_copy();
    test_pending_present_never_parks();
    test_finished_frame_is_copied_between_packets();
    test_finished_frame_is_copied_between_commands();
    test_without_the_flag_both_counters_wait_for_the_copy();
    test_present_times_out_on_its_own();
    test_engine_failure_ends_the_wait();
    test_streaming_does_not_trip_a_watchdog();
    test_next_frame_runs_while_this_one_is_drawn();
    test_three_buffers_and_a_buffer_count_change();
    test_replaced_target_drops_the_present();
    test_every_command_row();
    test_every_op_row();
    test_another_context_rows();
    test_second_context_packet_waits();
    test_rejected_packet_while_pending();
    test_cpu_draw_in_the_next_frame();
    test_sub_image_of_a_pending_frames_texture();
    test_present_survives_a_stop_in_its_copy();
    test_fence_survives_a_stop_before_its_publish();
    test_ineligible_presents_run_at_once();
    test_a_plain_submit_never_defers();
    test_drops_never_write_card_memory();
    return 0;
}
