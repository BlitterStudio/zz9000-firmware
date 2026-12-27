/*
 * Unit tests for the Wire-v9 transport guard rails: a freshly bound window
 * is quiescent, and garbage control memory can neither wedge the worker
 * inside mw_service_poll() nor flood the reject log.
 *
 * These reproduce the A4000 boot failure: the transport window is a raw
 * host-visible heap allocation (all ones at power-on), and the worker read
 * producer_seq/op_seq 0xffffffff from it, drained a phantom backlog with
 * one unthrottled reject print per packet, flooded the UART, starved
 * core 0's console, and the Amiga never booted.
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

static uint8_t g_window[MW_WINDOW_SIZE_Z3];

static volatile ZZ9KMiniGLControlBlockV9 *bind_all_ones(void)
{
    memset(g_window, 0xff, sizeof(g_window));
    assert(mw_service_bind_region(g_window, sizeof(g_window)) == 1);
    return (volatile ZZ9KMiniGLControlBlockV9 *)(void *)g_window;
}

/* The host-owned control fields are declared const (firmware never writes
 * them); tests play the 68k host, which stores big-endian wire values. */
static void set_host_u32(const volatile uint32_t *field, uint32_t value)
{
    mw_wire_st32((volatile uint32_t *)(void *)field, value);
}
static void test_bind_zeroes_control_memory(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();
    static const uint32_t z2_sizes[] = { MW_WINDOW_SIZE_Z2_1SLOT, MW_WINDOW_SIZE_Z2_2SLOT };
    const uint32_t capabilities = MW_CAP_WIRE_V9 | MW_CAP_LATEST_READBACK_ROWS |
        MW_CAP_ASYNC_PRESENT | MW_CAP_DRAW_PACKED_INDEXED | MW_CAP_DRAW_CACHE_INDEXED |
        MW_CAP_DRAW_RESIDENT_INDEXED | MW_CAP_DRAW_RESIDENT_BOTH |
        MW_CAP_DRAW_RESIDENT_NORMALS | MW_CAP_DRAW_RESIDENT_COLORS | MW_CAP_SLOT_HANDLES |
        MW_CAP_LIVENESS;
    unsigned i;
    volatile ZZ9KMiniGLStatusV9 *status =
        (volatile ZZ9KMiniGLStatusV9 *)(void *)(g_window + MW_WINDOW_STATUS_OFFSET);

    assert(mw_wire_ld32(&ctrl->magic) == MW_SERVICE_MAGIC);
    assert(mw_wire_ld32(&ctrl->consumer_seq) == 0);
    assert(mw_wire_ld32(&ctrl->completion_fence) == 0);
    assert(mw_wire_ld32(&ctrl->op_done_seq) == 0);
    assert(mw_wire_ld32(&ctrl->slot_capacity) == MW_DEFAULT_SLOT_CAPACITY_Z3);
    assert(mw_wire_ld32(&ctrl->slot_count) == MW_DEFAULT_SLOT_COUNT_Z3);

    /* Host ownership half: no host has opened the transport yet. */
    assert(mw_wire_ld32(&ctrl->producer_seq) == 0);
    assert(mw_wire_ld32(&ctrl->active_slot) == 0);
    assert(mw_wire_ld32(&ctrl->op_code) == 0);
    assert(mw_wire_ld32(&ctrl->op_handle) == 0);
    assert(mw_wire_ld32(&ctrl->op_seq) == 0);

    assert(mw_wire_ld32(&status->capabilities) == capabilities);
    assert(mw_service_has_work() == 0);
    for (i = 0; i < sizeof(z2_sizes) / sizeof(z2_sizes[0]); ++i) {
        assert(mw_service_bind_region(g_window, z2_sizes[i]) == 1);
        assert(mw_wire_ld32(&status->capabilities) == capabilities);
    }
    printf("PASS: test_bind_zeroes_control_memory\n");
}

/* Core-1 (re)start re-runs mw_service_init on a live window: retired ring
 * packets must not come back as a phantom backlog, and a pending sync op
 * must complete with CONTEXT_LOST instead of re-executing stale fields. */
static void test_reinit_absorbs_host_progress(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();

    set_host_u32((volatile uint32_t *)&ctrl->producer_seq, 47U);
    set_host_u32((volatile uint32_t *)&ctrl->op_seq, 5U);
    set_host_u32((volatile uint32_t *)&ctrl->op_code, 1U);
    set_host_u32((volatile uint32_t *)&ctrl->op_handle, 0xdeadbeefU);
    assert(mw_service_has_work());

    mw_service_init();

    assert(mw_wire_ld32(&ctrl->consumer_seq) == 47U);
    assert(mw_wire_ld32(&ctrl->completion_fence) == 47U);
    assert(mw_wire_ld32(&ctrl->op_done_seq) == 5U);
    assert(mw_wire_ld32(&ctrl->op_status) == MW_STATUS_CONTEXT_LOST);
    assert(mw_service_has_work() == 0);
    printf("PASS: test_reinit_absorbs_host_progress\n");
}

/* The exact boot-loop shape: all-ones producer_seq (uninitialized or
 * destroyed control memory). One poll call must retire it. */
static void test_poll_garbage_producer_resyncs_once(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();

    set_host_u32((volatile uint32_t *)&ctrl->producer_seq, 0xffffffffU);
    assert(mw_service_has_work());

    int done = mw_service_poll();

    /* The old firmware drained the phantom backlog one rejected packet at
     * a time (here: 4294967295 iterations); the resync retires it at once. */
    assert(done >= 1);
    assert(done <= (int)MW_POLL_MAX_RING_BATCH + 1);
    assert(mw_wire_ld32(&ctrl->consumer_seq) == 0xffffffffU);
    assert(mw_wire_ld32(&ctrl->completion_fence) == 0xffffffffU);
    assert(mw_service_has_work() == 0);
    printf("PASS: test_poll_garbage_producer_resyncs_once\n");
}

/* A plausible-but-bogus backlog under the resync threshold still drains in
 * bounded batches, so the worker always returns to its scheduler loop. */
static void test_poll_ring_drain_is_batched(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();

    set_host_u32((volatile uint32_t *)&ctrl->producer_seq,
                 mw_wire_ld32(&ctrl->consumer_seq) + 100U);
    assert(mw_service_poll() == (int)MW_POLL_MAX_RING_BATCH);
    assert(mw_wire_ld32(&ctrl->consumer_seq) == MW_POLL_MAX_RING_BATCH);
    assert(mw_service_has_work());

    assert(mw_service_poll() == (int)(100U - MW_POLL_MAX_RING_BATCH));
    assert(mw_wire_ld32(&ctrl->consumer_seq) == 100U);
    assert(mw_wire_ld32(&ctrl->completion_fence) == 100U);
    assert(mw_service_has_work() == 0);
    printf("PASS: test_poll_ring_drain_is_batched\n");
}

/* A sustained reject storm must produce a bounded number of log lines, not
 * one per packet: the UART flood is what starved core 0's console. */
static void test_reject_log_is_throttled(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();
    uint32_t events_before = mw_service_reject_log_events();
    uint32_t rejects = 4U * MW_REJECT_LOG_INTERVAL;
    uint32_t events_after;

    while (rejects) {
        uint32_t round = rejects < MW_POLL_MAX_RING_BATCH ? rejects
                                                          : MW_POLL_MAX_RING_BATCH;
        set_host_u32((volatile uint32_t *)&ctrl->producer_seq,
                     mw_wire_ld32(&ctrl->consumer_seq) + round);
        (void)mw_service_poll();
        rejects -= round;
    }
    assert(mw_wire_ld32(&ctrl->consumer_seq) == mw_wire_ld32(&ctrl->producer_seq));

    events_after = mw_service_reject_log_events();
    assert(events_after > events_before);
    assert(events_after - events_before <=
           4U * MW_REJECT_LOG_INTERVAL / MW_REJECT_LOG_INTERVAL + 1U);
    printf("PASS: test_reject_log_is_throttled (%u events for %u rejects)\n",
           (unsigned)(events_after - events_before),
           (unsigned)(4U * MW_REJECT_LOG_INTERVAL));
}

static void test_packet_diagnostics_ring(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();
    MWPacketDiagnostic entries[MW_PACKET_DIAG_RING_SIZE];
    uint32_t processed;
    size_t count;

    set_host_u32((volatile uint32_t *)&ctrl->producer_seq,
                 MW_PACKET_DIAG_RING_SIZE + 3U);
    (void)mw_service_poll();
    count = mw_service_packet_diagnostics(entries, MW_PACKET_DIAG_RING_SIZE,
                                          &processed);
    assert(count == MW_PACKET_DIAG_RING_SIZE);
    assert(processed == MW_PACKET_DIAG_RING_SIZE + 3U);
    assert(entries[0].sequence == 3U);
    assert(entries[count - 1U].sequence == MW_PACKET_DIAG_RING_SIZE + 2U);
    assert(entries[0].bytes == 0xffffffffU);
    assert(entries[0].status == MW_STATUS_CONTEXT_LOST);
    printf("PASS: test_packet_diagnostics_ring\n");
}

static void test_ring_reject_survives_next_success_and_reopen(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();
    volatile ZZ9KMiniGLStatusV9 *status =
        (volatile ZZ9KMiniGLStatusV9 *)(void *)(g_window + MW_WINDOW_STATUS_OFFSET);
    uint8_t *packet = g_window + MW_WINDOW_SLOT0_OFFSET + MW_WINDOW_SLOT_STRIDE_Z3;
    uint32_t first, reopened;

    assert((uint32_t)mw_service_open(1920, 1200, 1, &first) == MW_STATUS_INVALID && first == 0U);
    assert(mw_service_open(8, 8, 1, &first) == MW_STATUS_OK);
    set_host_u32(&ctrl->op_handle, first);
    set_host_u32(&ctrl->producer_seq, 1U); /* slot 0 has no packet */
    assert(mw_service_poll() == 1);
    assert(mw_wire_ld32(&status->error) == MW_STATUS_INVALID);
    assert(mw_wire_ld32(&status->error_sequence_lo) == 1U);

    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 24U);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_PRESENT);
    mw_put_be32(packet + 20, 0U);
    set_host_u32(&ctrl->producer_seq, 2U);
    assert(mw_service_poll() == 1);
    assert(mw_wire_ld32(&ctrl->op_status) == MW_STATUS_OK);
    assert(mw_wire_ld32(&status->error) == MW_STATUS_INVALID);
    assert(mw_wire_ld32(&status->error_sequence_lo) == 1U);
    assert(mw_service_close(first) == MW_STATUS_OK);
    assert(mw_service_open(8, 8, 1, &reopened) == MW_STATUS_OK);
    assert(reopened != first);
    assert(mw_service_close(first) != MW_STATUS_OK);
    assert(mw_service_close(reopened) == MW_STATUS_OK);
    printf("PASS: sticky wire rejection and fresh handle on reopen\n");
}

static void clear_packet(uint8_t *packet, unsigned component)
{
    memset(packet, 0, 56);
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 56U);
    mw_put_be32(packet + 12, 2U);
    mw_put_be32(packet + 16, MW_CLEAR);
    mw_put_be32(packet + 20, 24U);
    mw_put_be32(packet + 24, 3U);
    mw_put_bef(packet + 28 + component * 4U, 1.0f);
    mw_put_bef(packet + 40, 1.0f);
    mw_put_bef(packet + 44, 1.0f);
    mw_put_be32(packet + 48, MW_PRESENT);
}

static void check_clear(uint32_t handle, unsigned component)
{
    uint8_t pixels[8 * 8 * 4];
    assert(mw_host_readback_rgba8(mw_service_test_context(handle),
                                  pixels, sizeof(pixels)) == MW_STATUS_OK);
    for (unsigned i = 0; i < 3U; ++i)
        assert(pixels[i] == (i == component ? 255U : 0U));
}

static void test_mapped_slot_ownership(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();
    uint8_t *slot0 = g_window + MW_WINDOW_SLOT0_OFFSET;
    uint8_t *slot1 = slot0 + MW_WINDOW_SLOT_STRIDE_Z3;
    uint32_t first, second, replacement;

    assert(mw_service_open(8, 8, 1, &first) == MW_STATUS_OK);
    assert(mw_service_open(8, 8, 1, &second) == MW_STATUS_OK);
    /* First claimed slot 0 before second arrived. Second publishes first. */
    clear_packet(slot0, 0);
    clear_packet(slot1, 1);
    set_host_u32(&ctrl->slot_handle[0], second);
    set_host_u32(&ctrl->slot_index[0], 1U);
    set_host_u32(&ctrl->slot_handle[1], first);
    set_host_u32(&ctrl->slot_index[1], 0U);
    set_host_u32(&ctrl->op_handle, second);
    set_host_u32(&ctrl->active_slot, MW_ACTIVE_SLOT_MAPPED);
    set_host_u32(&ctrl->producer_seq, 2U);
    assert(mw_service_poll() == 2);
    check_clear(first, 0);
    check_clear(second, 1);

    /* A stale descriptor cannot target the new occupant of the same slot.
     * Its error remains readable after the next entry succeeds. */
    assert(mw_service_close(second) == MW_STATUS_OK);
    assert(mw_service_open(8, 8, 1, &replacement) == MW_STATUS_OK);
    set_host_u32(&ctrl->op_handle, replacement);
    clear_packet(slot0, 2);
    set_host_u32(&ctrl->producer_seq, 4U);
    assert(mw_service_poll() == 2);
    assert(mw_wire_ld32(&ctrl->slot_status[0]) == MW_STATUS_CONTEXT_LOST);
    assert(mw_wire_ld32(&ctrl->slot_status[1]) == MW_STATUS_OK);
    check_clear(first, 2);

    set_host_u32(&ctrl->slot_handle[0], 0U);
    set_host_u32(&ctrl->slot_index[1], UINT32_MAX);
    set_host_u32(&ctrl->producer_seq, 6U);
    assert(mw_service_poll() == 2);
    assert(mw_wire_ld32(&ctrl->slot_status[0]) == MW_STATUS_CONTEXT_LOST);
    assert(mw_wire_ld32(&ctrl->slot_status[1]) == MW_STATUS_INVALID);

    /* An older host writes active_slot without the marker. Reserved words
     * from the previous host must not affect its handle or slot. */
    set_host_u32(&ctrl->active_slot, 0U);
    set_host_u32(&ctrl->producer_seq, 7U);
    assert(mw_service_poll() == 1);
    check_clear(replacement, 2);
    set_host_u32(&ctrl->op_handle, 0U);
    set_host_u32(&ctrl->active_slot, 1U);
    set_host_u32(&ctrl->producer_seq, 8U);
    assert(mw_service_poll() == 1);
    check_clear(replacement, 1);
    assert(mw_service_close(first) == MW_STATUS_OK);
    assert(mw_service_close(replacement) == MW_STATUS_OK);
    printf("PASS: mapped slots keep handles, results and legacy fallback separate\n");
}

/* A packet the CPU draws for a long time shows progress while it draws, not
 * only once it is retired: one triangle covering a 256x256 target is 65536
 * CPU pixels, at least four runs of the rasterizer's progress hook. */
static void test_cpu_draw_counts_work_progress(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();
    static const float corners[3][2] = { { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f } };
    uint8_t *packet = g_window + MW_WINDOW_SLOT0_OFFSET;
    uint8_t *q = packet + 32;
    uint32_t payload = 8U + 3U * 76U;
    uint32_t handle, before;
    unsigned i;

    assert(mw_service_open(256, 256, 1, &handle) == MW_STATUS_OK);
    memset(packet, 0, 24U + payload);
    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, 24U + payload);
    mw_put_be32(packet + 12, 1U);
    mw_put_be32(packet + 16, MW_DRAW_OBJECT);
    mw_put_be32(packet + 20, payload);
    mw_put_be32(packet + 24, 4U); /* GL_TRIANGLES */
    mw_put_be32(packet + 28, 3U);
    for (i = 0U; i < 3U; ++i, q += 76) {
        mw_put_bef(q, corners[i][0]);
        mw_put_bef(q + 4, corners[i][1]);
        mw_put_bef(q + 12, 1.0f);
        mw_put_bef(q + 16, 1.0f);
        mw_put_bef(q + 20, 1.0f);
        mw_put_bef(q + 24, 1.0f);
        mw_put_bef(q + 28, 1.0f);
    }
    before = mw_wire_ld32(&ctrl->work_progress);
    set_host_u32(&ctrl->op_handle, handle);
    set_host_u32(&ctrl->producer_seq, mw_wire_ld32(&ctrl->consumer_seq) + 1U);
    assert(mw_service_poll() == 1);
    assert(mw_wire_ld32(&ctrl->op_status) == MW_STATUS_OK);
    assert(mw_wire_ld32(&ctrl->work_progress) - before >= 1U + 4U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_cpu_draw_counts_work_progress\n");
}

/* Publishes `bytes` of packet in slot 0 and runs it. Returns the steps the
 * liveness value took. */
static uint32_t run_counting_steps(volatile ZZ9KMiniGLControlBlockV9 *ctrl,
                                   uint32_t handle, uint32_t commands, uint32_t bytes)
{
    uint8_t *packet = g_window + MW_WINDOW_SLOT0_OFFSET;
    const uint32_t before = mw_wire_ld32(&ctrl->work_progress);

    mw_put_be32(packet, MW_MAGIC);
    mw_put_be32(packet + 4, MW_VERSION);
    mw_put_be32(packet + 8, bytes);
    mw_put_be32(packet + 12, commands);
    set_host_u32(&ctrl->op_handle, handle);
    set_host_u32(&ctrl->active_slot, 0U);
    /* slot_count is 2: an even sequence selects slot 0. */
    set_host_u32(&ctrl->producer_seq, mw_wire_ld32(&ctrl->consumer_seq) + 1U);
    assert(mw_service_poll() == 1);
    assert(mw_wire_ld32(&ctrl->op_status) == MW_STATUS_OK);
    return mw_wire_ld32(&ctrl->work_progress) - before;
}

/* The value advances before every command, not once a packet. */
static void test_each_command_is_a_step(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();
    uint8_t *q = g_window + MW_WINDOW_SLOT0_OFFSET + 16;
    uint32_t handle, i;

    assert(mw_service_open(64, 64, 0, &handle) == MW_STATUS_OK);
    for (i = 0U; i < 100U; ++i, q += 12) {
        mw_put_be32(q, MW_SYNC);
        mw_put_be32(q + 4, 4U);
        mw_put_be32(q + 8, 1U);
    }
    /* 100 commands and the retired packet. */
    assert(run_counting_steps(ctrl, handle, 100U, 16U + 100U * 12U) == 101U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_each_command_is_a_step\n");
}

/* One command that converts many texels and builds their mipmaps advances
 * the value while it runs. */
static void test_texture_work_counts_steps(void)
{
    volatile ZZ9KMiniGLControlBlockV9 *ctrl = bind_all_ones();
    uint8_t *q = g_window + MW_WINDOW_SLOT0_OFFSET + 16;
    const uint32_t texels = 256U * 256U, bytes = texels * 2U;
    uint32_t handle, steps;

    assert(mw_service_open(64, 64, 0, &handle) == MW_STATUS_OK);
    mw_put_be32(q, MW_TEXTURE_PARAM);
    mw_put_be32(q + 4, 12U);
    mw_put_be32(q + 8, 7U);         /* name */
    mw_put_be32(q + 12, 0x8191U);   /* GL_GENERATE_MIPMAP */
    mw_put_be32(q + 16, 1U);
    q += 20;
    memset(q, 0, 8U + 56U + bytes);
    mw_put_be32(q, MW_TEXTURE_IMAGE_RAW);
    mw_put_be32(q + 4, 56U + bytes);
    mw_put_be32(q + 8, 7U);
    mw_put_be32(q + 16, 0x1907U);   /* internal GL_RGB */
    mw_put_be32(q + 20, 256U);
    mw_put_be32(q + 24, 256U);
    mw_put_be32(q + 28, 0x1907U);   /* GL_RGB */
    mw_put_be32(q + 32, 0x8363U);   /* GL_UNSIGNED_SHORT_5_6_5 */
    mw_put_be32(q + 36, 1U);        /* alignment */
    mw_put_be32(q + 60, bytes);
    steps = run_counting_steps(ctrl, handle, 2U, 16U + 20U + 8U + 56U + bytes);
    /* Two commands, the packet, four steps of 16384 converted texels and at
     * least one for the 21845 mipmap texels. */
    assert(steps >= 2U + 1U + 4U + 1U);
    assert(mw_service_close(handle) == MW_STATUS_OK);
    printf("PASS: test_texture_work_counts_steps\n");
}

int main(void)
{
    printf("Starting ZZ9000 MiniGL Wire-v9 Transport Guard Tests...\n");
    test_bind_zeroes_control_memory();
    test_reinit_absorbs_host_progress();
    test_poll_garbage_producer_resyncs_once();
    test_poll_ring_drain_is_batched();
    test_reject_log_is_throttled();
    test_packet_diagnostics_ring();
    test_ring_reject_survives_next_success_and_reopen();
    test_mapped_slot_ownership();
    test_cpu_draw_counts_work_progress();
    test_each_command_is_a_step();
    test_texture_work_counts_steps();
    printf("All transport guard tests passed.\n");
    return 0;
}
