/*
 * Deferred present (MW_PRESENT_SPAN_DEFER): the ring service releases the
 * packet's slot before the present has run and publishes the fence only after
 * it. The RasterIX engine here is a fake that holds its fences until a test
 * releases them, so the two counters and card memory can be read in between.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "mw_types.h"
#include "mw_service.h"
#include "mw_host.h"
#include "mw_ctx.h"
#include "mw_parse.h"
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

#define WIDTH 64U
#define HEIGHT 48U
#define PIXELS (WIDTH * HEIGHT)
#define SPAN_BYTES (PIXELS * 2U)
#define CARD_OFFSET 0x20000U
#define CARD_OFFSET_2 0x30000U
#define FRAME_PIXEL 0xbeefU
#define OTHER_PIXEL 0x0badU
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

static void engine_install(void)
{
    MiniGLRixPlatform platform;
    unsigned i;

    memset(&engine, 0, sizeof(engine));
    engine.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    engine.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    engine.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    engine.fifo[RIX_DRV_FIFO_TDFV / 4U] = RIX_DRV_FIFO_LEGACY_VACANCY;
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
    platform.texture_bytes = sizeof(engine.textures);
    minigl_raster_set_rix_platform(&platform);
}

/* --- Wire packets ----------------------------------------------------- */

static struct {
    uint8_t bytes[8192];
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

static void add_clear(void)
{
    /* Colour, opaque red. */
    static const uint32_t words[6] = { 1U, 0x3f800000U, 0U, 0U, 0x3f800000U, 0x3f800000U };

    packet_add(MW_CLEAR, words, 6U);
}

static void add_present(void)
{
    packet_add(MW_PRESENT, NULL, 0U);
}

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

/* One frame: draw, swap, present. */
static void frame(uint32_t flags)
{
    packet_begin();
    add_clear();
    add_present();
    add_span(flags, CARD_OFFSET);
    packet_end();
}

/* --- Service, host side ----------------------------------------------- */

static uint8_t window[MW_WINDOW_SIZE_Z3];
static uint8_t vram[0x40000];
static uint32_t produced;

#define CTRL ((volatile ZZ9KMiniGLControlBlockV9 *)(void *)window)
#define STATUS ((volatile ZZ9KMiniGLStatusV9 *)(void *)(window + MW_WINDOW_STATUS_OFFSET))

static void host_store(const volatile uint32_t *field, uint32_t value)
{
    mw_wire_st32((volatile uint32_t *)(void *)field, value);
}

static void host_setup(void)
{
    g_on_wait = NULL;
    g_rasterix = 1;
    engine_install();
    assert(mw_service_bind_region(window, sizeof(window)) == 1);
    mw_service_set_host_vram(vram, 0x01000000U);
    memset(vram, VRAM_FILL, sizeof(vram));
    produced = 0U;
}

static mw_ctx *open_context(uint32_t flags, uint32_t *handle)
{
    mw_ctx *c;

    assert(mw_service_open(WIDTH, HEIGHT, flags, handle) == MW_STATUS_OK);
    c = mw_service_test_context(*handle);
    assert(c != NULL);
    return c;
}

/* Publishes the packet in the next ring slot and lets the service poll. */
static void send(uint32_t handle)
{
    uint32_t slot = produced % 2U;

    memcpy(window + MW_WINDOW_SLOT0_OFFSET + slot * MW_WINDOW_SLOT_STRIDE_Z3,
           packet.bytes, packet.length);
    host_store(&CTRL->op_handle, handle);
    host_store(&CTRL->producer_seq, ++produced);
    (void)mw_service_poll();
}

static uint32_t consumed(void)
{
    return mw_wire_ld32(&CTRL->consumer_seq);
}

static uint32_t fence(void)
{
    return mw_wire_ld32(&CTRL->completion_fence);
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

/* --- Wait observers ---------------------------------------------------- */

static mw_ctx *g_context;
static unsigned g_waits;
static struct {
    uint32_t consumed, fence;
    int untouched;
} g_seen;

/* At the first wait for the engine: note what the host can see, then let the
 * engine finish the frame. */
static void observe_and_finish(void)
{
    if (g_waits++ == 0U) {
        g_seen.consumed = consumed();
        g_seen.fence = fence();
        g_seen.untouched = vram_untouched();
    }
    paint(g_context, g_context->state.target.front, FRAME_PIXEL);
    paint(g_context, g_context->state.target.back, OTHER_PIXEL);
    engine_land();
}

/* The engine never finishes: after one look, the bounded wait gives up. */
static void observe_and_stall(void)
{
    ++g_waits;
    g_seen.consumed = consumed();
    g_seen.fence = fence();
    g_seen.untouched = vram_untouched();
    engine.cannot_park = 1;
}

static void hold(mw_ctx *c, void (*observer)(void))
{
    g_context = c;
    g_waits = 0U;
    memset(&g_seen, 0, sizeof(g_seen));
    engine.held = 1;
    g_on_wait = observer;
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

static void test_slot_released_before_the_present(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    hold(c, observe_and_finish);
    frame(MW_PRESENT_SPAN_DEFER);
    send(handle);
    assert(g_waits != 0U);
    assert(g_seen.consumed == 1U && g_seen.fence == 0U && g_seen.untouched);
    assert(consumed() == 1U && fence() == 1U);
    assert(mw_wire_ld32(&CTRL->slot_status[0]) == MW_STATUS_OK);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(c->error == 0U);
    assert(!mw_service_has_work());
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_slot_released_before_the_present\n");
}

static void test_without_the_flag_both_counters_wait_for_the_copy(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    hold(c, observe_and_finish);
    frame(0U);
    send(handle);
    assert(g_waits != 0U);
    assert(g_seen.consumed == 0U && g_seen.fence == 0U);
    assert(consumed() == 1U && fence() == 1U);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_without_the_flag_both_counters_wait_for_the_copy\n");
}

static void test_engine_timeout_after_release(void)
{
    uint32_t handle;
    mw_ctx *c;

    host_setup();
    c = open_context(0U, &handle);
    hold(c, observe_and_stall);
    frame(MW_PRESENT_SPAN_DEFER);
    send(handle);
    assert(g_waits == 1U);
    assert(g_seen.consumed == 1U && g_seen.fence == 0U);
    assert(fence() == 1U);
    assert(c->error == GL_INVALID_OPERATION_ERROR);
    assert(vram_untouched());
    engine_land();
    engine.cannot_park = 0;
    g_on_wait = NULL;
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_engine_timeout_after_release\n");
}

/* Records a frame's present and reports whether it was left pending. */
static int submit_ring(mw_ctx *c)
{
    assert(mw_host_submit_ring(c, packet.bytes, packet.length, NULL) == MW_STATUS_OK);
    return mw_host_present_pending();
}

static void test_ineligible_presents_run_at_once(void)
{
    static const char *const names[] = {
        "sync", "one buffer", "front draw", "framebuffer object",
        "CPU target", "no swap"
    };
    static const uint32_t renderbuffer[4] = { 1U, 0x8058U, WIDTH, HEIGHT };
    static const uint32_t framebuffer[7] = { 2U, 1U, 0U, 0U, 0U, WIDTH, HEIGHT };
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
            packet_add(MW_RENDERBUFFER, renderbuffer, 4U);
            packet_add(MW_FRAMEBUFFER, framebuffer, 7U);
        }
        add_span(MW_PRESENT_SPAN_DEFER | (which == 0U ? MW_PRESENT_SPAN_SYNC : 0U),
                 CARD_OFFSET);
        packet_end();
        if (submit_ring(c) || vram_untouched()) {
            printf("FAIL: %s was deferred\n", names[which]);
            assert(0);
        }
        assert(c->error == 0U);
        assert(mw_service_close(handle) == MW_STATUS_OK);
    }
    printf("PASS: test_ineligible_presents_run_at_once\n");
}

/* A present deferred by submit_ring and not completed yet, with the engine
 * finished: only the pending state keeps card memory unchanged. */
static mw_ctx *pending_frame(uint32_t *handle)
{
    mw_ctx *c = open_context(0U, handle);

    frame(MW_PRESENT_SPAN_DEFER);
    assert(submit_ring(c));
    paint(c, c->state.target.front, FRAME_PIXEL);
    paint(c, c->state.target.back, OTHER_PIXEL);
    assert(vram_untouched());
    return c;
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

static void test_pending_present_is_work(void)
{
    uint32_t handle;

    host_setup();
    (void)pending_frame(&handle);
    assert(mw_service_has_work());
    mw_host_present_complete();
    assert(!mw_service_has_work());
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_pending_present_is_work\n");
}

static void drop_by_reset(void) { mw_service_reset(); }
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
    (void)mw_service_poll();
}

static void test_drops_never_write_card_memory(void)
{
    static const struct {
        const char *name;
        void (*drop)(void);
    } cases[] = {
        { "reset", drop_by_reset }, { "rebind", drop_by_rebind },
        { "unbind", drop_by_unbind }, { "init", drop_by_init },
        { "engine abort", drop_by_engine_abort }, { "resync", drop_by_resync }
    };
    unsigned i;

    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint32_t handle;

        host_setup();
        (void)pending_frame(&handle);
        cases[i].drop();
        if (mw_host_present_pending()) {
            printf("FAIL: %s left the present pending\n", cases[i].name);
            assert(0);
        }
        mw_host_present_complete();
        if (!vram_untouched()) {
            printf("FAIL: %s wrote card memory\n", cases[i].name);
            assert(0);
        }
        mw_service_reset();
    }
    printf("PASS: test_drops_never_write_card_memory\n");
}

/* Commands that follow the present in its own packet.  The first group may
 * run while it is pending; the second completes it first. */
static void test_later_commands_of_the_packet(void)
{
    static const uint32_t blend[3] = { MW_BLEND, 1U, 1U };
    static const uint32_t finish[1] = { 1U };
    enum { STATE, SAME_DRAW_BUFFER, CLEAR, FRONT_DRAW, TARGET, NEXT_PRESENT,
           NEXT_SPAN, SYNC, CASES };
    static const char *const names[CASES] = {
        "state", "unchanged draw buffer", "clear", "draw buffer change",
        "target", "next present", "next present span", "sync"
    };
    unsigned which;

    for (which = 0U; which < CASES; ++which) {
        const int may_run = which <= CLEAR;
        uint32_t handle;
        mw_ctx *c;
        uint32_t shown;

        host_setup();
        c = open_context(0U, &handle);
        hold(c, observe_and_finish);
        packet_begin();
        add_clear();
        add_present();
        add_span(MW_PRESENT_SPAN_DEFER, CARD_OFFSET);
        switch (which) {
        case STATE: packet_add(MW_STATE, blend, 3U); break;
        case SAME_DRAW_BUFFER: add_draw_buffer(GL_BACK_BUFFER); break;
        case CLEAR: add_clear(); break;
        case FRONT_DRAW: add_draw_buffer(GL_FRONT_BUFFER); add_clear(); break;
        case TARGET: add_target(3U); break;
        case NEXT_PRESENT: add_present(); add_clear(); break;
        case NEXT_SPAN: add_span(MW_PRESENT_SPAN_DEFER, CARD_OFFSET_2); break;
        case SYNC: packet_add(MW_SYNC, finish, 1U); break;
        }
        packet_end();
        /* The buffer the packet's present shows: the one it draws into now. */
        shown = c->state.target.back;
        send(handle);
        assert(g_waits != 0U);
        /* Completed inside the packet means the slot was not yet released
         * when the wait for the frame began. */
        if (g_seen.consumed != (may_run ? 1U : 0U) || !g_seen.untouched) {
            printf("FAIL: %s: consumed %lu at the first wait\n", names[which],
                   (unsigned long)g_seen.consumed);
            assert(0);
        }
        assert(fence() == 1U && !mw_host_present_pending());
        /* A later clear moved `latest` on; the present still shows the frame
         * it was recorded for. */
        if (which != TARGET && (vram_holds(CARD_OFFSET, OTHER_PIXEL) ||
                                (may_run && !vram_holds(CARD_OFFSET, FRAME_PIXEL)))) {
            printf("FAIL: %s showed buffer %lu wrongly\n", names[which],
                   (unsigned long)shown);
            assert(0);
        }
        assert(!vram_untouched());
        assert(c->error == 0U);
        assert(mw_service_close(handle) == MW_STATUS_OK);
    }
    printf("PASS: test_later_commands_of_the_packet\n");
}

static void test_another_context_completes_first(void)
{
    uint32_t handle, other_handle;
    mw_ctx *c, *other;

    host_setup();
    other = open_context(0U, &other_handle);
    c = pending_frame(&handle);
    packet_begin();
    add_clear();
    packet_end();
    assert(mw_host_submit(other, packet.bytes, packet.length) == MW_STATUS_OK);
    assert(!mw_host_present_pending());
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(c->error == 0U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    assert(mw_service_close(other_handle) == MW_STATUS_OK);
    printf("PASS: test_another_context_completes_first\n");
}

static void test_create_and_destroy_complete_first(void)
{
    uint32_t handle, other_handle;

    host_setup();
    (void)pending_frame(&handle);
    assert(mw_service_open(WIDTH, HEIGHT, 0U, &other_handle) == MW_STATUS_OK);
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(mw_service_close(handle) == MW_STATUS_OK);
    assert(mw_service_close(other_handle) == MW_STATUS_OK);

    host_setup();
    (void)pending_frame(&handle);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    assert(!mw_host_present_pending());
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    printf("PASS: test_create_and_destroy_complete_first\n");
}

/* The host must not reuse the card memory or read the frame before the
 * present: a synchronous op runs it first. */
static void test_synchronous_op_completes_first(void)
{
    uint32_t handle;
    int i;

    host_setup();
    (void)pending_frame(&handle);
    mw_put_be32(window + MW_WINDOW_REPLY_OFFSET_Z3, MW_PLUGIN_VERSION);
    host_store(&CTRL->op_handle, handle);
    host_store(&CTRL->op_code, 5U);
    host_store(&CTRL->op_arg1, 4U);
    host_store(&CTRL->op_arg3, 64U);
    host_store(&CTRL->op_seq, 1U);
    /* The op first waits for the ring the frame left behind. */
    for (i = 0; i < 4 && mw_wire_ld32(&CTRL->op_done_seq) != 1U; ++i)
        (void)mw_service_poll();
    assert(mw_wire_ld32(&CTRL->op_done_seq) == 1U);
    assert(mw_wire_ld32(&CTRL->op_status) == MW_STATUS_OK);
    assert(!mw_host_present_pending());
    assert(vram_holds(CARD_OFFSET, FRAME_PIXEL));
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_synchronous_op_completes_first\n");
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
    test_slot_released_before_the_present();
    test_without_the_flag_both_counters_wait_for_the_copy();
    test_engine_timeout_after_release();
    test_ineligible_presents_run_at_once();
    test_a_plain_submit_never_defers();
    test_pending_present_is_work();
    test_drops_never_write_card_memory();
    test_later_commands_of_the_packet();
    test_another_context_completes_first();
    test_create_and_destroy_complete_first();
    test_synchronous_op_completes_first();
    return 0;
}
