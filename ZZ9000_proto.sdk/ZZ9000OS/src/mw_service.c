/*
 * ZZ9000 ARM Firmware Wire-v9 Transport Service Implementation
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "mw_service.h"
#include "mw_host.h"
#include "mw_parse.h"
#include "minigl_platform.h"
#include "rix_drv.h"

#include "memorymap.h"
#include "card_pool.h"
#include <string.h>
#include <stdio.h>
#include "minigl_raster.h"
#include "minigl_profile.h"

#if defined(MINIGL_MODULE)
#include "zzm_runtime.h"
#include "minigl_pool.h"
#endif
#if defined(__arm__) && !defined(MINIGL_HOST_TEST) && !defined(MINIGL_MODULE)
#include "xil_cache.h"
#include "xtime_l.h"
#endif


#define MW_VRAM_ARM_BASE   0x00200000UL /* FRAMEBUFFER_ADDRESS */

/* BLIT/CAPTURE spans are valid below the transport window base; the
 * published descriptor carries the same limit so the library and firmware
 * agree on the bound. Zero until a window is bound. */
static uint32_t g_vram_limit_arm = 0U;

typedef char mw_v9_control_size_matches_window[
    sizeof(ZZ9KMiniGLControlBlockV9) == 128U ? 1 : -1];
typedef char mw_v9_status_size_matches_window[
    sizeof(ZZ9KMiniGLStatusV9) == 128U ? 1 : -1];
typedef char mw_v9_slots_match_window[
    MW_DEFAULT_SLOT_CAPACITY_Z3 == MW_WINDOW_SLOT_STRIDE_Z3 ? 1 : -1];
typedef char mw_v9_reply_matches_window[
    (MW_WINDOW_SIZE_Z3 - MW_WINDOW_REPLY_OFFSET_Z3) ==
        MW_DEFAULT_REPLY_CAPACITY ? 1 : -1];

#if defined(MINIGL_HOST_TEST)
#define MW_DIAG(...) do { } while (0)
#elif defined(MINIGL_MODULE)
#define MW_DIAG(...) minigl_platform_logf(__VA_ARGS__)
#else
#define MW_DIAG(...) printf(__VA_ARGS__)
#endif


static uint32_t mw_packet_first_opcode(const uint8_t *packet, uint32_t bytes)
{
    return packet && bytes >= 24U ? mw_be32(packet + 16U) : 0U;
}

static uint32_t g_reject_total;
static uint32_t g_reject_since_log;
static uint32_t g_reject_log_events;

static MWPacketDiagnostic g_packet_diagnostics[MW_PACKET_DIAG_RING_SIZE];
static uint32_t g_packet_diagnostic_write;
static uint32_t g_packets_processed;
/* Synchronous-op breadcrumbs for the Amiga-reset report: a host that dies
 * inside a bridge wait leaves op_seq ahead of op_done_seq; one that dies
 * between frames leaves them equal with a recent completion. */
static uint32_t g_ops_processed;
static uint32_t g_last_op_code;
static uint32_t g_last_op_ms;

static uint32_t mw_diag_now_ms(void)
{
#if defined(MINIGL_MODULE)
    return (uint32_t)(minigl_platform_time_us() / 1000U);
#elif defined(__arm__) && !defined(MINIGL_HOST_TEST)
    XTime now;

    XTime_GetTime(&now);
    return (uint32_t)((uint64_t)now * 1000U / COUNTS_PER_SECOND);
#else
    return g_packets_processed;
#endif
}

static void mw_diag_record(uint32_t sequence, const uint8_t *packet,
                           uint32_t bytes, uint32_t status)
{
    MWPacketDiagnostic *entry =
        &g_packet_diagnostics[g_packet_diagnostic_write % MW_PACKET_DIAG_RING_SIZE];

    entry->sequence = sequence;
    entry->first_opcode = mw_packet_first_opcode(packet, bytes);
    entry->command_count = bytes >= 16U ? mw_be32(packet + 12U) : 0U;
    entry->bytes = bytes;
    entry->status = status;
    entry->timestamp_ms = mw_diag_now_ms();
    g_packet_diagnostic_write++;
    g_packets_processed++;
}

static void mw_diag_clear(void)
{
    memset(g_packet_diagnostics, 0, sizeof(g_packet_diagnostics));
    g_packet_diagnostic_write = 0U;
    g_packets_processed = 0U;
}

static void mw_log_reject(uint32_t status, uint32_t opcode)
{
    (void)status;
    (void)opcode;
    g_reject_total++;
    g_reject_since_log++;
    /* printf on the worker shares the polled UART FIFO with core 0 with no
     * arbitration: an unthrottled reject print per packet can monopolize
     * the FIFO, starve core 0's console (and its boot), and drown every
     * other diagnostic. Log the first reject, then one line per
     * MW_REJECT_LOG_INTERVAL with the suppressed count. */
    if (g_reject_total == 1U || g_reject_since_log >= MW_REJECT_LOG_INTERVAL) {
        MW_DIAG("[MGL9] reject status=%08lx opcode=%08lx (suppressed %lu)\n",
                (unsigned long)status, (unsigned long)opcode,
                (unsigned long)(g_reject_since_log - 1U));
        g_reject_log_events++;
        g_reject_since_log = 0;
    }
}

uint32_t mw_service_reject_log_events(void)
{
    return g_reject_log_events;
}
#if defined(MINIGL_HOST_TEST)
static uint8_t *g_host_vram_base = NULL;

void mw_service_set_host_vram(void *base, uint32_t limit_arm)
{
    g_host_vram_base = (uint8_t *)base;
    if (limit_arm)
        g_vram_limit_arm = limit_arm;
    else
        g_vram_limit_arm = mw_service_transport_window_base();
    mw_host_set_present_vram(g_host_vram_base, g_vram_limit_arm);
}
#endif

#if (defined(__arm__) && !defined(MINIGL_HOST_TEST)) || defined(MINIGL_MODULE)
static void mw_service_cache_maintain_span(uint32_t arm_base, const uint8_t *req,
                                           uint32_t req_bytes, int is_flush)
{
    uint32_t format, bpp, pitch, count, i;
    if (req_bytes < 24)
        return;
    format = mw_be32(req + 4);
    if (format < 1 || format > 13)
        return;
    bpp = format == 1 ? 1U :
          (format <= 3) ? 3U : (format >= 6 && format <= 9) ? 4U : 2U;
    pitch = mw_be32(req + 8);
    count = mw_be32(req + 20);
    if (!count || count > MW_BLIT_MAX_RECTS || req_bytes != 24 + 16 * count)
        return;
    for (i = 0; i < count; ++i) {
        uint32_t rx0 = mw_be32(req + 24 + i * 16 + 0);
        uint32_t ry0 = mw_be32(req + 24 + i * 16 + 4);
        uint32_t rx1 = mw_be32(req + 24 + i * 16 + 8);
        uint32_t ry1 = mw_be32(req + 24 + i * 16 + 12);
        if (rx0 >= rx1 || ry0 >= ry1)
            continue;
        uint32_t row_bytes = (rx1 - rx0) * bpp;
        for (uint32_t y = ry0; y < ry1; ++y) {
            uintptr_t address = (uintptr_t)(arm_base + (uint64_t)y * pitch +
                                            (uint64_t)rx0 * bpp);
            if (is_flush)
                minigl_platform_cache_clean(NULL, address, row_bytes);
            else if (!minigl_platform_cache_refresh(address, row_bytes))
                /* A BOOT without the flush service: only memory the module
                 * owns and bound app displays can be invalidated. */
                minigl_platform_cache_invalidate(NULL, address, row_bytes);
        }
    }
    if (is_flush)
        minigl_platform_barrier(NULL);
}
#endif

#define MW_MAX_CONTEXTS 8U
#define MW_CONTEXT_SLOT_BITS 4U
#define MW_CONTEXT_SLOT_MASK ((1U << MW_CONTEXT_SLOT_BITS) - 1U)

static volatile ZZ9KMiniGLControlBlockV9 *g_ctrl = NULL;
static volatile ZZ9KMiniGLStatusV9       *g_status = NULL;
static uint8_t *g_slot_ptrs[2] = {NULL, NULL};
static uint8_t *g_reply_ptr = NULL;
static uint32_t g_reply_capacity = 0U;

static mw_ctx *g_contexts[MW_MAX_CONTEXTS];
static uint32_t g_active_handle = 0;
static uint32_t g_generation = 1U;
static uint32_t g_next_context_id = 1U;
static int      g_doorbell_pending = 0;
static int      g_is_bound = 0;

static mw_ctx *mw_service_find_context(uint32_t handle)
{
    uint32_t slot;
    if (!handle)
        return NULL;
    slot = handle & MW_CONTEXT_SLOT_MASK;
    if (slot >= 1U && slot <= MW_MAX_CONTEXTS) {
        mw_ctx *c = g_contexts[slot - 1U];
        if (c && c->handle == handle)
            return c;
    }
    return NULL;
}
#if defined(MINIGL_HOST_TEST)
mw_ctx *mw_service_test_context(uint32_t handle)
{
    return mw_service_find_context(handle);
}
#endif

#if defined(MINIGL_MODULE)
static int mw_service_create_context_owner(uint32_t *owner)
{
    const zzm_reclaim_service_t *reclaim = zzm_rt_get_service(
        ZZM_SERVICE_RECLAIM, ZZM_SERVICE_RECLAIM_V3);

    return reclaim && reclaim->create_owner && owner &&
           reclaim->create_owner(ZZM_MODULE_MINIGL,
                                 ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                                 0U, MINIGL_CARD_POOL_LIMIT_BYTES, owner);
}

static void mw_service_close_context_owner(uint32_t owner)
{
    const zzm_reclaim_service_t *reclaim = zzm_rt_get_service(
        ZZM_SERVICE_RECLAIM, ZZM_SERVICE_RECLAIM_V3);

    if (owner && reclaim && reclaim->close_owner)
        (void)reclaim->close_owner(owner);
}
#endif


int mw_service_bind_region(volatile void *region, uint32_t size)
{
    /* A pending present belongs to the transport that is going away. */
    mw_host_present_drop();
    if (!region || size < (sizeof(ZZ9KMiniGLControlBlockV9) + sizeof(ZZ9KMiniGLStatusV9))) {
        g_ctrl = NULL;
        g_status = NULL;
        g_slot_ptrs[0] = NULL;
        g_slot_ptrs[1] = NULL;
        g_reply_ptr = NULL;
        g_reply_capacity = 0U;
        g_is_bound = 0;
        return 0;
    }
    mw_diag_clear();

    g_ctrl = (volatile ZZ9KMiniGLControlBlockV9 *)region;

    /* The window is one raw allocation from the host-visible heap
     * (surface_allocator_alloc_range): it holds whatever DDR last held --
     * at power-on typically all ones. A fresh binding must present a
     * quiescent transport, so zero BOTH ownership halves of the control
     * and status blocks: the worker then sees producer_seq/op_seq 0 ("no
     * host has opened the transport yet") instead of a garbage backlog it
     * would drain one rejected packet at a time. */
    memset((void *)(uintptr_t)region, 0,
           sizeof(ZZ9KMiniGLControlBlockV9) + sizeof(ZZ9KMiniGLStatusV9));
    g_status = (volatile ZZ9KMiniGLStatusV9 *)((uint8_t *)region + sizeof(ZZ9KMiniGLControlBlockV9));

    if (size >= MW_WINDOW_SIZE_Z3) { /* Full Z3 layout with 256K slots and 64K reply */
        g_slot_ptrs[0] = (uint8_t *)region + MW_WINDOW_SLOT0_OFFSET;
        g_slot_ptrs[1] = (uint8_t *)region + MW_WINDOW_SLOT0_OFFSET + MW_WINDOW_SLOT_STRIDE_Z3;
        g_reply_ptr = (uint8_t *)region + MW_WINDOW_REPLY_OFFSET_Z3;
        g_reply_capacity = MW_DEFAULT_REPLY_CAPACITY;
        g_is_bound = 1;
        mw_service_init();
        mw_wire_st32(&g_ctrl->slot_capacity, MW_DEFAULT_SLOT_CAPACITY_Z3);
        mw_wire_st32(&g_ctrl->slot_count, MW_DEFAULT_SLOT_COUNT_Z3);
    } else if (size >= MW_WINDOW_SIZE_Z2_2SLOT) { /* Zorro II layout with 64K slots (2 slots + 16K reply) */
        g_slot_ptrs[0] = (uint8_t *)region + MW_WINDOW_SLOT0_OFFSET;
        g_slot_ptrs[1] = (uint8_t *)region + MW_WINDOW_SLOT0_OFFSET + MW_WINDOW_SLOT_STRIDE_Z2;
        g_reply_ptr = (uint8_t *)region + MW_WINDOW_REPLY_OFFSET_Z2_2SLOT;
        g_reply_capacity = MW_DEFAULT_REPLY_CAPACITY_Z2;
        g_is_bound = 1;
        mw_service_init();
        mw_wire_st32(&g_ctrl->slot_capacity, MW_DEFAULT_SLOT_CAPACITY_Z2);
        mw_wire_st32(&g_ctrl->slot_count, MW_DEFAULT_SLOT_COUNT_Z2);
    } else if (size >= MW_WINDOW_SIZE_Z2_1SLOT) { /* Zorro II single slot layout (1 slot + 16K reply) */
        g_slot_ptrs[0] = (uint8_t *)region + MW_WINDOW_SLOT0_OFFSET;
        g_slot_ptrs[1] = NULL;
        g_reply_ptr = (uint8_t *)region + MW_WINDOW_REPLY_OFFSET_Z2_1SLOT;
        g_reply_capacity = MW_DEFAULT_REPLY_CAPACITY_Z2;
        g_is_bound = 1;
        mw_service_init();
        mw_wire_st32(&g_ctrl->slot_capacity, MW_DEFAULT_SLOT_CAPACITY_Z2);
        mw_wire_st32(&g_ctrl->slot_count, 1U);
    } else {
        g_slot_ptrs[0] = NULL;
        g_slot_ptrs[1] = NULL;
        g_reply_ptr = NULL;
        g_reply_capacity = 0U;
        g_is_bound = 1;
        mw_service_init();
    }
    return 1;
}

int mw_service_is_bound(void)
{
    return g_is_bound || (g_ctrl != NULL && g_status != NULL);
}

/* The liveness value (MW_CAP_LIVENESS): one step before each wire command,
 * after each packet, before each synchronous op, about every
 * MW_PROGRESS_TEXELS of texture work, every 16384 pixels the CPU rasterizer
 * draws and with every list or envelope RasterIX accepts. The host waits
 * while it moves and gives the card up when it stands still. */
static uint32_t g_work_progress;

#if defined(MINIGL_SPAN_TIMING)
/* Spans of at least 4096 texels, reported every 60; every other report
 * flushes the source as one range instead of row by row. */
static uint64_t s_span_last_end;
static uint32_t s_spans, s_span_texels;

static uint32_t mw_span_texel_count(const uint8_t *request)
{
    uint64_t texels = (uint64_t)mw_be32(request + 36U) * mw_be32(request + 40U);

    return texels > 0xffffU * 0xffffU ? 0U : (uint32_t)texels;
}

static void mw_span_timing_packet(uint64_t began)
{
    if (s_span_last_end != 0U) {
        g_mwts_us[MWTS_PACKET] += (uint32_t)(minigl_platform_time_us() - began);
        ++g_mwts_packets;
    }
}

static uint64_t mw_span_timing_begin(const uint8_t *request)
{
    uint64_t now;

    if (mw_span_texel_count(request) < 4096U)
        return 0U;
    now = minigl_platform_time_us();
    if (s_span_last_end != 0U && now - s_span_last_end < 1000000U)
        g_mwts_us[MWTS_GAP] += (uint32_t)(now - s_span_last_end);
    g_mwts_active = 1;
    return now;
}

static void mw_span_timing_end(const uint8_t *request, uint64_t began)
{
    mwts_end(MWTS_OP, began);
    g_mwts_active = 0;
    s_span_texels += mw_span_texel_count(request);
    if (++s_spans == 60U) {
#define MWTS_AVERAGE(stage) ((unsigned long)(g_mwts_us[stage] / s_spans))
        minigl_platform_logf(
            "[MGTS] spans=%lu texels=%lu flush=%s us/span: op=%lu bind=%lu flush=%lu "
            "direct=%lu master=%lu pool=%lu backend=%lu clean=%lu gap=%lu packet=%lu "
            "packets=%lu",
            (unsigned long)s_spans, (unsigned long)(s_span_texels / s_spans),
            g_mwts_one_range ? "range" : "rows", MWTS_AVERAGE(MWTS_OP),
            MWTS_AVERAGE(MWTS_BIND), MWTS_AVERAGE(MWTS_FLUSH), MWTS_AVERAGE(MWTS_DIRECT),
            MWTS_AVERAGE(MWTS_MASTER), MWTS_AVERAGE(MWTS_POOL), MWTS_AVERAGE(MWTS_BACKEND),
            MWTS_AVERAGE(MWTS_CLEAN), MWTS_AVERAGE(MWTS_GAP), MWTS_AVERAGE(MWTS_PACKET),
            (unsigned long)g_mwts_packets);
#undef MWTS_AVERAGE
        memset(g_mwts_us, 0, sizeof(g_mwts_us));
        g_mwts_packets = 0U;
        g_mwts_one_range = !g_mwts_one_range;
        s_spans = 0U;
        s_span_texels = 0U;
    }
    s_span_last_end = minigl_platform_time_us();
}
#endif

static void mw_note_progress(void)
{
    if (g_ctrl)
        mw_wire_st32(&g_ctrl->work_progress, ++g_work_progress);
}

/* completion_fence stands before the packet of a pending present until that
 * present has run, and then at every packet released so far. */
static void mw_service_publish_fence(void)
{
    uint32_t released;

    if (!g_ctrl || mw_host_present_pending())
        return;
    released = mw_wire_ld32(&g_ctrl->consumer_seq);
    if (mw_wire_ld32(&g_ctrl->completion_fence) != released)
        mw_wire_st32(&g_ctrl->completion_fence, released);
}

void mw_service_init(void)
{
    /* No transport window is bound: the service stays unavailable and every
     * entry point no-ops. The window only exists after the firmware-side
     * transport glue (minigl_transport.c) allocates it from the host-visible
     * heap and binds it, or a host test binds an explicit region. */
    if (!g_ctrl || !g_slot_ptrs[0] || !g_reply_ptr)
        return;

    /* Before the fence below says every published packet is done. */
    mw_host_present_drop();

    /* Initialize firmware ownership block (bytes 0..63) */
    mw_wire_st32(&g_ctrl->magic, MW_SERVICE_MAGIC);
    mw_wire_st16(&g_ctrl->transport_version, MW_SERVICE_TRANSPORT_VER);
    mw_wire_st16(&g_ctrl->wire_version, MW_SERVICE_WIRE_VER);
    /* Absorb host progress instead of replaying it: re-init runs on core-1
     * (re)start and on transport resets, where the host-owned counters can
     * be ahead of the firmware-owned ones. Resetting consumer_seq to 0
     * would re-drain every slot retired before the re-init as a phantom
     * backlog (stale-packet replay); adopting producer_seq retires them. */
    mw_wire_st32(&g_ctrl->consumer_seq, mw_wire_ld32(&g_ctrl->producer_seq));
    mw_wire_st32(&g_ctrl->completion_fence, mw_wire_ld32(&g_ctrl->producer_seq));
    mw_wire_st32(&g_ctrl->slot_capacity, MW_DEFAULT_SLOT_CAPACITY_Z3);
    mw_wire_st32(&g_ctrl->slot_count, MW_DEFAULT_SLOT_COUNT_Z3);
    mw_wire_st32(&g_ctrl->firmware_heartbeat, 0);
    mw_wire_st32(&g_ctrl->work_progress, 0);
    g_work_progress = 0;
    mw_wire_st32(&g_ctrl->op_claim, 0);
    mw_wire_st32(&g_ctrl->op_claim_check, 0);
    mw_wire_st32(&g_ctrl->slot_status[0], MW_STATUS_OK);
    mw_wire_st32(&g_ctrl->slot_status[1], MW_STATUS_OK);
    mw_host_set_present_done_hook(mw_service_publish_fence);
    minigl_raster_set_progress_hook(mw_note_progress);
    mw_progress_set_hook(mw_note_progress);
    rix_drv_set_progress_hook(mw_note_progress);
    mw_wire_st32(&g_ctrl->op_reply_bytes, 0);
    mw_wire_st32(&g_ctrl->op_reply_handle, 0);
    /* Same for a synchronous op left pending by a previous worker life:
     * complete it with CONTEXT_LOST rather than re-executing stale op
     * fields. A host waiting on the fence observes the error and recovers
     * via the generation change; a freshly bound window has op_seq 0, so
     * nothing is published there. */
    if (mw_wire_ld32(&g_ctrl->op_seq) != mw_wire_ld32(&g_ctrl->op_done_seq)) {
        mw_wire_st32(&g_ctrl->op_status, MW_STATUS_CONTEXT_LOST);
        mw_wire_st32(&g_ctrl->op_done_seq, mw_wire_ld32(&g_ctrl->op_seq));
    } else {
        mw_wire_st32(&g_ctrl->op_status, 0);
    }
    /* Initialize status block */
    if (g_status) {
        mw_wire_st32(&g_status->generation, g_generation);
        mw_wire_st32(&g_status->error, 0);
        mw_wire_st32(&g_status->error_sequence_hi, 0);
        mw_wire_st32(&g_status->error_sequence_lo, 0);
        mw_wire_st32(&g_status->firmware_epoch, 0);
        mw_wire_st32(&g_status->heartbeat, 0);
        mw_wire_st32(&g_status->capabilities,
                     MW_CAP_WIRE_V9 | MW_CAP_LATEST_READBACK_ROWS |
                     MW_CAP_ASYNC_PRESENT | MW_CAP_DRAW_PACKED_INDEXED |
                     MW_CAP_DRAW_CACHE_INDEXED | MW_CAP_DRAW_RESIDENT_INDEXED |
                     MW_CAP_DRAW_RESIDENT_BOTH | MW_CAP_DRAW_RESIDENT_NORMALS |
                     MW_CAP_DRAW_RESIDENT_COLORS | MW_CAP_SLOT_HANDLES |
                     MW_CAP_LIVENESS |
                     (minigl_platform_flip_can_sync() ? MW_CAP_PRESENT_SYNC : 0U) |
                     /* Wire contexts render through the asynchronous ring. */
                     (minigl_platform_has_rasterix() ? MW_CAP_PRESENT_DEFER : 0U));
    }
    g_doorbell_pending = 0;
    MW_DIAG("[MGL9] publish magic=%08lx wire=%u transport=%u slot_bytes=%lu slots=%lu caps=%08lx\n",
            (unsigned long)mw_wire_ld32(&g_ctrl->magic),
            (unsigned)mw_wire_ld16(&g_ctrl->wire_version),
            (unsigned)mw_wire_ld16(&g_ctrl->transport_version),
            (unsigned long)mw_wire_ld32(&g_ctrl->slot_capacity),
            (unsigned long)mw_wire_ld32(&g_ctrl->slot_count),
            (unsigned long)(g_status ? mw_wire_ld32(&g_status->capabilities) : 0U));
}

uint32_t mw_service_transport_window_base(void)
{
    return g_slot_ptrs[0] ? (uint32_t)(uintptr_t)(g_slot_ptrs[0] - MW_WINDOW_SLOT0_OFFSET) : 0U;
}

uint32_t mw_service_transport_window_size(void)
{
    if (!g_slot_ptrs[0])
        return 0U;
    if (g_slot_ptrs[1] == g_slot_ptrs[0] + MW_WINDOW_SLOT_STRIDE_Z3)
        return MW_WINDOW_SIZE_Z3;
    if (g_slot_ptrs[1] == g_slot_ptrs[0] + MW_WINDOW_SLOT_STRIDE_Z2)
        return MW_WINDOW_SIZE_Z2_2SLOT;
    if (g_slot_ptrs[1] == NULL)
        return MW_WINDOW_SIZE_Z2_1SLOT;
    return 0U;
}

void mw_service_set_vram_limit_arm(uint32_t limit_arm)
{
    g_vram_limit_arm = limit_arm;
    mw_host_set_present_vram(NULL, limit_arm);
}

int mw_service_get_transport_descriptor(ZZ9KMiniGLTransportDescriptor *out)
{
    uint32_t base;
    uint32_t size;

    if (!out)
        return -1;
    memset(out, 0, sizeof(*out));
    if (!g_ctrl || !g_slot_ptrs[0] || !g_reply_ptr || !g_is_bound)
        return -1;
    base = mw_service_transport_window_base();
    size = mw_service_transport_window_size();
    if (!base || !size)
        return -1;

    out->magic = MW_TRANSPORT_DESCRIPTOR_MAGIC;
    out->descriptor_version = MW_TRANSPORT_DESCRIPTOR_VERSION;
    out->transport_version = MW_SERVICE_TRANSPORT_VER;
    out->generation = g_generation;
    out->window_address = base;
    out->window_bytes = size;
    out->address_adjust = 0x001F0000U; /* ADDR_ADJ: board offset = ARM - adjust */
    out->ctrl_offset = MW_WINDOW_CTRL_OFFSET;
    out->status_offset = MW_WINDOW_STATUS_OFFSET;
    out->slot0_offset = MW_WINDOW_SLOT0_OFFSET;
    out->slot1_offset = (g_slot_ptrs[1] != NULL) ?
        (uint32_t)(MW_WINDOW_SLOT0_OFFSET + (g_slot_ptrs[1] - g_slot_ptrs[0])) : 0U;
    out->slot_capacity = mw_wire_ld32(&g_ctrl->slot_capacity);
    out->slot_count = mw_wire_ld32(&g_ctrl->slot_count);
    out->reply_offset = (uint32_t)(g_reply_ptr - (uint8_t *)(uintptr_t)base);
    out->reply_capacity = (out->reply_offset == MW_WINDOW_REPLY_OFFSET_Z3) ?
        MW_DEFAULT_REPLY_CAPACITY : MW_DEFAULT_REPLY_CAPACITY_Z2;
    out->required_alignment = 4U;
    out->cache_rules = MW_TRANSPORT_CACHE_ARM_NONCACHEABLE;
    out->vram_limit_arm = g_vram_limit_arm;
    return 0;
}


void mw_service_serialize_transport_descriptor(
    const ZZ9KMiniGLTransportDescriptor *desc,
    ZZ9KMiniGLTransportDescriptorWire *out)
{
    if (!desc || !out)
        return;
    memset(out, 0, sizeof(*out));
    mw_put_be32(out->magic, desc->magic);
    mw_put_be16(out->descriptor_version, desc->descriptor_version);
    mw_put_be16(out->transport_version, desc->transport_version);
    mw_put_be32(out->generation, desc->generation);
    mw_put_be32(out->window_address, desc->window_address);
    mw_put_be32(out->window_bytes, desc->window_bytes);
    mw_put_be32(out->address_adjust, desc->address_adjust);
    mw_put_be32(out->ctrl_offset, desc->ctrl_offset);
    mw_put_be32(out->status_offset, desc->status_offset);
    mw_put_be32(out->slot0_offset, desc->slot0_offset);
    mw_put_be32(out->slot1_offset, desc->slot1_offset);
    mw_put_be32(out->slot_capacity, desc->slot_capacity);
    mw_put_be32(out->slot_count, desc->slot_count);
    mw_put_be32(out->reply_offset, desc->reply_offset);
    mw_put_be32(out->reply_capacity, desc->reply_capacity);
    mw_put_be32(out->required_alignment, desc->required_alignment);
    mw_put_be32(out->cache_rules, desc->cache_rules);
    mw_put_be32(out->vram_limit_arm, desc->vram_limit_arm);
}

void mw_service_deserialize_transport_descriptor(
    const ZZ9KMiniGLTransportDescriptorWire *wire,
    ZZ9KMiniGLTransportDescriptor *out)
{
    if (!wire || !out)
        return;
    memset(out, 0, sizeof(*out));
    out->magic = mw_be32(wire->magic);
    out->descriptor_version = ((uint16_t)wire->descriptor_version[0] << 8) |
                              wire->descriptor_version[1];
    out->transport_version = ((uint16_t)wire->transport_version[0] << 8) |
                             wire->transport_version[1];
    out->generation = mw_be32(wire->generation);
    out->window_address = mw_be32(wire->window_address);
    out->window_bytes = mw_be32(wire->window_bytes);
    out->address_adjust = mw_be32(wire->address_adjust);
    out->ctrl_offset = mw_be32(wire->ctrl_offset);
    out->status_offset = mw_be32(wire->status_offset);
    out->slot0_offset = mw_be32(wire->slot0_offset);
    out->slot1_offset = mw_be32(wire->slot1_offset);
    out->slot_capacity = mw_be32(wire->slot_capacity);
    out->slot_count = mw_be32(wire->slot_count);
    out->reply_offset = mw_be32(wire->reply_offset);
    out->reply_capacity = mw_be32(wire->reply_capacity);
    out->required_alignment = mw_be32(wire->required_alignment);
    out->cache_rules = mw_be32(wire->cache_rules);
    out->vram_limit_arm = mw_be32(wire->vram_limit_arm);
}
void mw_service_doorbell(void)
{
    g_doorbell_pending = 1;
}

int mw_service_has_work(void)
{
    if (!g_ctrl)
        return 0;

    /* A fence behind consumer_seq is work too: an app thread can be stopped
     * after its forced present ran and before the fence was published. */
    return g_doorbell_pending || mw_host_present_pending() ||
           (mw_wire_ld32(&g_ctrl->producer_seq) != mw_wire_ld32(&g_ctrl->consumer_seq)) ||
           (mw_wire_ld32(&g_ctrl->completion_fence) !=
            mw_wire_ld32(&g_ctrl->consumer_seq)) ||
           (mw_wire_ld32(&g_ctrl->op_seq) != mw_wire_ld32(&g_ctrl->op_done_seq));
}

int mw_service_open(uint32_t width, uint32_t height, uint32_t flags,
                    uint32_t *handle)
{
    uint32_t slot;
    uint32_t new_handle;
    uint32_t owner;
    mw_ctx *context;

    if (handle)
        *handle = 0;
    if (!minigl_target_size_valid(width, height)) {
        MW_DIAG("[MGL9] context %lux%lu refused: RasterIX draws at most %lu wide or high, "
                "(width+4)*(height+4) at most %lu, in bands it can align\n",
                (unsigned long)width, (unsigned long)height,
                (unsigned long)ZZ9K_MINIGL_MAX_SIDE, (unsigned long)ZZ9K_MINIGL_MAX_EDGE_AREA);
        return MW_STATUS_INVALID;
    }
    for (slot = 0; slot < MW_MAX_CONTEXTS; ++slot)
        if (!g_contexts[slot])
            break;
    if (slot == MW_MAX_CONTEXTS)
        return MW_STATUS_CAPACITY;

    /* A new occupant of a service slot must not inherit the old handle.
     * Keep ids below bridge error values and don't recycle within a worker. */
    if (g_next_context_id > INT32_MAX >> MW_CONTEXT_SLOT_BITS)
        return MW_STATUS_CAPACITY;
    new_handle = (g_next_context_id++ << MW_CONTEXT_SLOT_BITS) | (slot + 1U);
    owner = CARD_POOL_OWNER(CARD_POOL_CLASS_MINIGL, new_handle);
#if defined(MINIGL_MODULE)
    if (!mw_service_create_context_owner(&owner))
        return MW_STATUS_FAILED;
#endif
    /* Wire contexts use the asynchronous ring too: RasterIX renders the
     * lists of a packet while the service is still decoding the rest. */
    context = mw_host_create_owned(width, height, owner, 1);
    if (!context) {
#if defined(MINIGL_MODULE)
        mw_service_close_context_owner(owner);
#endif
        return MW_STATUS_FAILED;
    }
    if (flags & 1U)
        context->state.force_cpu = 1;
    context->handle = new_handle;
    g_contexts[slot] = context;
    g_active_handle = new_handle;
    if (handle)
        *handle = new_handle;
    return MW_STATUS_OK;
}

int mw_service_close(uint32_t handle)
{
    uint32_t slot = handle & MW_CONTEXT_SLOT_MASK;
    mw_ctx *context;
#if defined(MINIGL_MODULE)
    uint32_t owner;
#endif

    if (slot < 1U || slot > MW_MAX_CONTEXTS)
        return MW_STATUS_UNAVAILABLE;
    context = g_contexts[slot - 1U];
    if (!context || context->handle != handle)
        return MW_STATUS_UNAVAILABLE;
#if defined(MINIGL_MODULE)
    owner = context->card_pool_owner;
#endif
    mw_host_destroy(context);
    g_contexts[slot - 1U] = NULL;
#if defined(MINIGL_MODULE)
    mw_service_close_context_owner(owner);
#endif
    if (g_active_handle == handle)
        g_active_handle = 0;
    return MW_STATUS_OK;
}

void mw_service_reset_local(void)
{
    uint32_t i;
    if (!mw_rix_abort_engines())
        return;
    for (i = 0; i < MW_MAX_CONTEXTS; ++i) {
        if (g_contexts[i]) {
#if defined(MINIGL_MODULE)
            uint32_t owner = g_contexts[i]->card_pool_owner;
#endif

            mw_host_destroy(g_contexts[i]);
#if defined(MINIGL_MODULE)
            mw_service_close_context_owner(owner);
#endif
            g_contexts[i] = NULL;
        }
    }
    g_active_handle = 0;
    mw_service_init();
    mw_diag_clear();
}

void mw_service_reset(void)
{
    g_generation++;
    mw_service_reset_local();
}

void mw_service_on_core1_fault(void)
{
    g_generation++;
    if (g_status) {
        mw_wire_st32(&g_status->generation, g_generation);
        mw_wire_st32(&g_status->error, 3U); /* Reset error */
    }
    mw_service_reset_local();
}

size_t mw_service_packet_diagnostics(MWPacketDiagnostic *out, size_t capacity,
                                     uint32_t *packets_processed)
{
    uint32_t count = g_packet_diagnostic_write < MW_PACKET_DIAG_RING_SIZE ?
        g_packet_diagnostic_write : MW_PACKET_DIAG_RING_SIZE;
    uint32_t first = g_packet_diagnostic_write - count;
    uint32_t index;

    if (packets_processed)
        *packets_processed = g_packets_processed;
    if (!out || capacity == 0U)
        return count;
    if (capacity < count) {
        first += count - (uint32_t)capacity;
        count = (uint32_t)capacity;
    }
    for (index = 0U; index < count; ++index)
        out[index] = g_packet_diagnostics[(first + index) % MW_PACKET_DIAG_RING_SIZE];
    return count;
}

/* Two lines, printed on core 1 inside the 50 ms reset budget (about 20 ms
 * of UART): what the 68k was doing when the Amiga went down and how long
 * ago it last spoke.  An Amiga-side crash leaves no other ARM trace. */
void mw_service_report_amiga_reset(void)
{
    mw_ctx *context = mw_service_find_context(g_active_handle);

    if (!context || !g_ctrl)
        return;
#if defined(MINIGL_HOST_TEST)
    (void)context;
#else
    MiniGLRasterRixDiagnostics rix;
    const MWPacketDiagnostic *last = NULL;
    uint32_t processed;
    uint32_t op_seq = mw_wire_ld32(&g_ctrl->op_seq);
    uint32_t op_done = mw_wire_ld32(&g_ctrl->op_done_seq);
    uint32_t now = mw_diag_now_ms();

    if (mw_service_packet_diagnostics(NULL, 0U, &processed) != 0)
        last = &g_packet_diagnostics[(g_packet_diagnostic_write - 1U) %
                                     MW_PACKET_DIAG_RING_SIZE];
    MW_DIAG("[MGL9] reset %lux%lu hw=%lu sw=%lu seq=%lu/%lu pk=%lu last=%lums op=%08lx st=%08lx ops=%lu/%lu pend=%lu lastop=%lu %lums\n",
            (unsigned long)context->width, (unsigned long)context->height,
            (unsigned long)minigl_raster_draws_hardware(),
            (unsigned long)minigl_raster_draws_software(),
            (unsigned long)mw_wire_ld32(&g_ctrl->producer_seq),
            (unsigned long)mw_wire_ld32(&g_ctrl->consumer_seq),
            (unsigned long)processed,
            (unsigned long)(last ? now - last->timestamp_ms : 0U),
            (unsigned long)(last ? last->first_opcode : 0U),
            (unsigned long)(last ? last->status : 0U),
            (unsigned long)op_seq, (unsigned long)op_done,
            (unsigned long)(op_seq != op_done ? mw_wire_ld32(&g_ctrl->op_code) : 0U),
            (unsigned long)g_last_op_code,
            (unsigned long)(g_ops_processed ? now - g_last_op_ms : 0U));
    if (minigl_raster_get_rix_diagnostics(&rix))
        MW_DIAG("[RasterIX] reset engine=%s status=%08lx fence=%lu/%lu\n",
                (rix.status & RIX_DRV_STATUS_IDLE) ? "idle" : "busy",
                (unsigned long)rix.status, (unsigned long)rix.completed_fence,
                (unsigned long)rix.last_fence);
#endif
}

static void mw_ring_reject(uint32_t status, uint32_t opcode)
{
    /* Publish before the fence. op_status alone can be overwritten by the
     * next successful packet before the asynchronous producer checks it. */
    if (g_status) {
        mw_wire_st32(&g_status->error, status);
        mw_wire_st32(&g_status->error_sequence_lo,
                     mw_wire_ld32(&g_status->error_sequence_lo) + 1U);
    }
    mw_log_reject(status, opcode);
}

int mw_service_poll(void)
{
    int work_done = 0;

    if (!g_ctrl)
        return 0;

    /* Make progress even if the next packet belongs to another client.
     * Only that handoff waits. The worker cannot park inside a fence wait. */
    if (minigl_raster_work_outstanding())
        (void)minigl_raster_try_feed(RIX_DRV_FEED_SOURCE_PARKED);
    else
        (void)minigl_raster_service_wait_blocks();

    /* The doorbell can arrive after the worker has already taken the operation
     * it announced. Taking the doorbell is still a step: a poll without
     * progress parks the worker in WFE, and the host's next request would wait
     * until something else wakes it. */
    if (g_doorbell_pending) {
        g_doorbell_pending = 0;
        work_done = 1;
    }
    mw_wire_st32(&g_ctrl->firmware_heartbeat, mw_wire_ld32(&g_ctrl->firmware_heartbeat) + 1U);
#if defined(ZZM_MINIGL_DRAW_CACHE_PROFILE)
    minigl_profile_set_enabled(g_status != NULL);
#else
    minigl_profile_set_enabled(g_status != NULL &&
                               mw_wire_ld32(&g_status->trace_enabled) != 0U);
#endif
    if (g_status) {
        mw_wire_st32(&g_status->heartbeat, mw_wire_ld32(&g_ctrl->firmware_heartbeat));
        mw_wire_st32(&g_status->trace_draws_hardware, minigl_raster_draws_hardware());
        mw_wire_st32(&g_status->trace_draws_software, minigl_raster_draws_software());
        mw_wire_st32(&g_status->trace_fallback_reason, minigl_raster_first_fallback_reason());
    }

    /* Read the operation sequence before the ring's producer sequence. The host
     * publishes its packets before an operation, so every packet sent before
     * the operation seen here is part of the drain below and runs first. */
    uint32_t op_seq = mw_wire_ld32(&g_ctrl->op_seq);

    /* 1. Process asynchronous command packets from slot ring.
     * Guard rails: a gap no compliant host can produce means uninitialized
     * or destroyed control memory -- resynchronize once instead of
     * draining a phantom backlog (the boot-loop failure), and never drain
     * more than MW_POLL_MAX_RING_BATCH packets per call so this poll
     * always returns to its scheduler. */
    uint32_t producer = mw_wire_ld32(&g_ctrl->producer_seq);
    uint32_t outstanding = producer - mw_wire_ld32(&g_ctrl->consumer_seq);
    uint32_t batch;

    if (outstanding > MW_RING_MAX_OUTSTANDING) {
        uint32_t i;
        for (i = 0U; i < MW_MAX_CONTEXTS; ++i)
            if (g_contexts[i])
                mw_ctx_retire_wire_draws(g_contexts[i]);
        mw_ring_reject(MW_STATUS_INVALID, 0U);
        mw_host_present_drop();
        mw_wire_st32(&g_ctrl->consumer_seq, producer);
        mw_wire_st32(&g_ctrl->completion_fence, producer);
        work_done++;
    } else {
        batch = (outstanding < MW_POLL_MAX_RING_BATCH) ? outstanding
                                                       : MW_POLL_MAX_RING_BATCH;
        while (batch--) {
            uint32_t seq = mw_wire_ld32(&g_ctrl->consumer_seq);
            uint32_t slots = mw_wire_ld32(&g_ctrl->slot_count);
            uint32_t entry = seq % slots;
            uint32_t mapped = mw_wire_ld32(&g_ctrl->active_slot) & MW_ACTIVE_SLOT_MAPPED;
            uint32_t index = mapped ? mw_wire_ld32(&g_ctrl->slot_index[entry]) : entry;
            uint32_t handle = mapped ? mw_wire_ld32(&g_ctrl->slot_handle[entry])
                                     : mw_wire_ld32(&g_ctrl->op_handle);
            const uint8_t *packet = index < slots ? g_slot_ptrs[index] : NULL;
            uint32_t bytes = packet ? mw_be32(packet + 8) : 0U;
            uint32_t opcode = 0U;
            uint32_t status;
            mw_ctx *c = mw_service_find_context(!mapped && !handle ? g_active_handle : handle);
            const mw_ctx *owner = mw_host_present_owner();

            /* Another context's packet stays published until the pending
             * present has run.  A packet without a context runs nothing. */
            if (owner != NULL && c != NULL && c != owner) {
                if (mw_host_present_poll())
                    return 1;
                owner = NULL;
            }
            /* A previous entry in this very batch may have started a frame.
             * Leave the new entry published, including its handle and result
             * slot, until the prior owner's fence lands or its watchdog fires.
             * While a present is pending the ring is its context's, and the
             * present keeps its own time. */
            if (owner == NULL && c != mw_host_rix_platform_context() &&
                minigl_raster_service_wait_blocks())
                return 1;
            if (!c) {
                status = MW_STATUS_CONTEXT_LOST;
                opcode = mw_packet_first_opcode(packet, bytes);
            } else if (bytes < 16U || bytes > mw_wire_ld32(&g_ctrl->slot_capacity)) {
                status = MW_STATUS_INVALID;
                mw_ctx_retire_wire_draws(c);
                opcode = mw_packet_first_opcode(packet, bytes);
            } else {
                minigl_profile_packet_begin();
#if defined(MINIGL_SPAN_TIMING)
                {
                    uint64_t packet_began = minigl_platform_time_us();

                    status = mw_host_submit_ring(c, packet, bytes, &opcode);
                    mw_span_timing_packet(packet_began);
                }
#else
                status = mw_host_submit_ring(c, packet, bytes, &opcode);
#endif
                minigl_profile_packet_end(bytes, mw_be32(packet + 12U));
            }
            if (status != MW_STATUS_OK)
                mw_ring_reject(status, opcode);
            mw_diag_record(seq, packet, bytes, status);
            mw_wire_st32(&g_ctrl->op_status, status);
            mw_wire_st32(&g_ctrl->slot_status[entry], status);
            mw_wire_st32(&g_ctrl->consumer_seq, seq + 1U);
            /* A deferred present holds the fence back: the slot is the host's
             * again, but the packet is done only when the frame is out. */
            (void)mw_host_present_poll();
            mw_service_publish_fence();
            mw_note_progress();
            work_done++;
        }
    }

    /* The idle poll's look at a pending present, after the ring so a
     * resynchronization has dropped it first.  The publish also releases the
     * fence of a present that a stopped engine dropped. */
    (void)mw_host_present_poll();
    mw_service_publish_fence();

    /* 2. Process synchronous bridge operations (op_code != 0) */
    if (op_seq != mw_wire_ld32(&g_ctrl->op_done_seq)) {
        uint32_t op = mw_wire_ld32(&g_ctrl->op_code);
        uint32_t handle = mw_wire_ld32(&g_ctrl->op_handle);

        /* CREATE installs a new platform. DESTROY retires only its own ring
         * and must remain available for recovery after a timed-out frame. */
        const mw_ctx *owner = mw_host_present_owner();
        const mw_ctx *target = mw_service_find_context(handle);

        if (op != 4U && (op == 1U || (target != mw_host_rix_platform_context() &&
                                      (owner == NULL || target != owner))) &&
            minigl_raster_service_wait_blocks())
            return 1;
        /* Readbacks, blits, create and destroy all come after the present. */
        mw_host_present_force(op != 1U && op != 4U && target == owner ?
                                  MW_PRESENT_FORCED_BY_SYNC :
                                  MW_PRESENT_FORCED_BY_CONTEXT);
        minigl_profile_push(op == 6U ? MGLP_PRESENT : MGLP_OP);
        minigl_profile_count(MGLP_N_OPS, 1U);
        mw_note_progress();
        switch (op) {
        case 1: { /* CREATE: width = op_arg1, height = op_arg2 */
            uint32_t new_handle = 0;
            uint32_t status = mw_service_open(mw_wire_ld32(&g_ctrl->op_arg1),
                                              mw_wire_ld32(&g_ctrl->op_arg2),
                                              mw_wire_ld32(&g_ctrl->op_arg3),
                                              &new_handle);

            mw_wire_st32(&g_ctrl->op_reply_handle, new_handle);
            mw_wire_st32(&g_ctrl->op_status, status);
            break;
        }

        case 3: { /* Latest rows, or legacy full-frame readback when arg2 is 0 */
            mw_ctx *c = mw_service_find_context(handle);
            uint32_t first_row = mw_wire_ld32(&g_ctrl->op_arg1);
            uint32_t row_count = mw_wire_ld32(&g_ctrl->op_arg2);
            if (!c || !g_reply_ptr || !g_reply_capacity) {
                mw_wire_st32(&g_ctrl->op_status, MW_STATUS_UNAVAILABLE);
            } else {
                uint32_t status;
                uint32_t reply_bytes;

                if (row_count == 0U) {
                    status = mw_host_readback_rgba8(c, g_reply_ptr,
                                                    g_reply_capacity);
                    reply_bytes = c->width * c->height * 4U;
                } else {
                    status = mw_host_readback_latest_rows(
                        c, g_reply_ptr, g_reply_capacity, first_row, row_count);
                    reply_bytes = c->width * row_count * 4U;
                }
                mw_wire_st32(&g_ctrl->op_status, status);
                mw_wire_st32(&g_ctrl->op_reply_bytes,
                             status == MW_STATUS_OK ? reply_bytes : 0U);
            }
            break;
        }

        case 4: /* DESTROY: op_handle */
            mw_wire_st32(&g_ctrl->op_status, mw_service_close(handle));
            break;

        case 5: { /* REQUEST: op_handle, op_arg1 = req bytes, op_arg3 = reply capacity */
            mw_ctx *c = mw_service_find_context(handle);
            uint32_t req_bytes = mw_wire_ld32(&g_ctrl->op_arg1);
            uint32_t reply_cap = mw_wire_ld32(&g_ctrl->op_arg3);
            if (!c || !g_reply_ptr || !g_reply_capacity) {
                mw_wire_st32(&g_ctrl->op_status, MW_STATUS_UNAVAILABLE);
            } else if (req_bytes > g_reply_capacity) {
                mw_wire_st32(&g_ctrl->op_status, MW_STATUS_CAPACITY);
            } else {
                uint32_t reply_written = 0;
                if (!reply_cap || reply_cap > g_reply_capacity)
                    reply_cap = g_reply_capacity;
                uint32_t status = mw_host_request(c, g_reply_ptr, req_bytes,
                                                  g_reply_ptr, reply_cap, &reply_written);
                mw_wire_st32(&g_ctrl->op_status, status);
                mw_wire_st32(&g_ctrl->op_reply_bytes, reply_written);
            }
            break;
        }

        case 6: { /* BLIT / CAPTURE / TEXTURE_SPAN: a request with a span of card memory */
            mw_ctx *c = mw_service_find_context(handle);
            int withdrawn;

            /* The request lends this op memory. Claim it, then look for a
             * withdrawal. The host writes its withdrawal, then reads the
             * claim, so either this op is skipped or the host sees the claim
             * and keeps the memory until the op is done. The barrier keeps
             * the stores ahead of the load for the 68k's side of the bus. */
            mw_wire_st32(&g_ctrl->op_claim, op_seq);
            mw_wire_st32(&g_ctrl->op_claim_check, ~op_seq);
            minigl_platform_barrier(NULL);
            withdrawn = mw_wire_ld32(&g_ctrl->op_withdraw) == op_seq &&
                        mw_wire_ld32(&g_ctrl->op_withdraw_check) == ~op_seq;
            if (withdrawn || !c || !g_reply_ptr || !g_reply_capacity) {
                mw_wire_st32(&g_ctrl->op_status, MW_STATUS_UNAVAILABLE);
            } else {
                uint32_t req_bytes = mw_wire_ld32(&g_ctrl->op_arg1);
                uint32_t card_offset = mw_wire_ld32(&g_ctrl->op_arg2);
                uint32_t span_total = mw_wire_ld32(&g_ctrl->op_arg3);
                uint32_t arm = card_offset + 0x001F0000UL;

                /* Check bounds against the card's RTG VRAM range */
                if (req_bytes > g_reply_capacity) {
                    mw_wire_st32(&g_ctrl->op_status, MW_STATUS_CAPACITY);
                } else if (card_offset < MNT_FB_BASE || arm < MW_VRAM_ARM_BASE ||
                    span_total == 0 || (uint64_t)arm + span_total > g_vram_limit_arm) {
                    mw_wire_st32(&g_ctrl->op_status, MW_STATUS_UNAVAILABLE);
                } else if (req_bytes < 24) {
                    mw_wire_st32(&g_ctrl->op_status, MW_STATUS_INVALID);
                } else {
#if defined(MINIGL_MODULE)
                    minigl_platform_cache_invalidate(NULL, (uintptr_t)g_reply_ptr,
                                                      req_bytes);
#elif defined(__arm__) && !defined(MINIGL_HOST_TEST)
                    Xil_DCacheInvalidateRange((INTPTR)g_reply_ptr, req_bytes);
#endif
                    uint32_t req_id = mw_be32(g_reply_ptr);
                    if (req_id != MW_BLIT && req_id != MW_CAPTURE &&
                        req_id != MW_TEXTURE_SPAN) {
                        mw_wire_st32(&g_ctrl->op_status, MW_STATUS_INVALID);
                    } else {
#if defined(MINIGL_HOST_TEST)
                        uint8_t *span = g_host_vram_base ? (g_host_vram_base + card_offset)
                                                         : (uint8_t *)(uintptr_t)arm;
#else
                        uint8_t *span = (uint8_t *)(uintptr_t)arm;
#endif

#if (defined(__arm__) && !defined(MINIGL_HOST_TEST)) || defined(MINIGL_MODULE)
                        if (req_id == MW_CAPTURE)
                            mw_service_cache_maintain_span(arm, g_reply_ptr,
                                                           req_bytes, 0);
#endif
                        uint32_t reply_written = 0;
#if defined(MINIGL_SPAN_TIMING)
                        uint64_t span_began = req_id == MW_TEXTURE_SPAN && req_bytes >= 44U ?
                            mw_span_timing_begin(g_reply_ptr) : 0U;
#endif
                        uint32_t status = req_id == MW_TEXTURE_SPAN ?
                            mw_host_texture_span(c, g_reply_ptr, req_bytes, span, span_total) :
                            mw_host_request(c, g_reply_ptr, req_bytes, span, span_total,
                                            &reply_written);
#if defined(MINIGL_SPAN_TIMING)
                        if (span_began != 0U)
                            mw_span_timing_end(g_reply_ptr, span_began);
#endif
                        mw_wire_st32(&g_ctrl->op_status, status);
                        mw_wire_st32(&g_ctrl->op_reply_bytes, reply_written);

#if (defined(__arm__) && !defined(MINIGL_HOST_TEST)) || defined(MINIGL_MODULE)
                        if (req_id == MW_BLIT && status == MW_STATUS_OK)
                            mw_service_cache_maintain_span(arm, g_reply_ptr,
                                                           req_bytes, 1);
#endif
                    }
                }
            }
            break;
        }

        default:
            mw_wire_st32(&g_ctrl->op_status, MW_STATUS_INVALID);
            mw_log_reject(MW_STATUS_INVALID, op);
            break;
        }

        minigl_profile_pop();
        mw_wire_st32(&g_ctrl->op_done_seq, op_seq);
        if (op == 6U) {
            /* After the completion: a host that reads no claim reads the
             * op done. */
            mw_wire_st32(&g_ctrl->op_claim, 0U);
            mw_wire_st32(&g_ctrl->op_claim_check, 0U);
        }
        g_ops_processed++;
        g_last_op_code = op;
        g_last_op_ms = mw_diag_now_ms();
        work_done++;
    }

    /* After every completion is published: the summary print blocks this
     * core on the UART, never the host. */
    minigl_profile_report();
    /* The engine finishing a frame wakes nobody: a poll that leaves a present
     * pending is progress, so the worker does not park. */
    return work_done + mw_host_present_pending();
}
