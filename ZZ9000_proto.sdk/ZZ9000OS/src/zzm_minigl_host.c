/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "zzm_minigl_host.h"
#include "zzm_format.h"
#include "zzm_runtime.h"
#include "memorymap.h"
#include "sdk_aperture_layout.h"
#include "rix_drv.h"
#include "scheduler.h"

#include <string.h>

#if !defined(TASKQ_HOST_TEST)
#include <stdio.h>
#include "xil_cache.h"
#include "xil_cache_l.h"
#include "xil_io.h"
#include "xil_mmu.h"
#include "l2_maint.h"
#include "native_present.h"
#endif

#if defined(MINIGL_HOST_TEST)
#define ZZM_MINIGL_DSB() ((void)0)
#else
#define ZZM_MINIGL_DSB() __asm__ volatile("dsb sy" ::: "memory")
#endif

#define ZZM_RIX_CSR_BASE 0x83c60000U
#define ZZM_RIX_FIFO_BASE 0x83c70000U
#define ZZM_RIX_AFI3_BASE 0xf800b000U
#define ZZM_RIX_AFI_RD_CTRL 0x00U
#define ZZM_RIX_AFI_WR_CTRL 0x14U
#define ZZM_RIX_CSR_IDENTITY 0x00U
#define ZZM_RIX_CSR_VERSION 0x04U
/* Upper half reads the magic. Bit 0 keeps the renderer clock running and is
 * the only writable bit. */
#define ZZM_RIX_CSR_CLOCK 0x5cU
#define ZZM_RIX_CLOCK_MAGIC 0x5243U

/* UG585: the PL330 has a secure (0xf8003000) and a non-secure (0xf8004000)
 * APB view.  The DMAC ignores debug instructions from the view that does not
 * match its manager's security state, so the base and the DMAGO ns bit come
 * from DSR.DNS at boot (zzm_dmac_probe), never from a constant. */
#define ZZM_RIX_DMAC_S_BASE 0xf8003000U
#define ZZM_RIX_DMAC_NS_BASE 0xf8004000U
#define ZZM_RIX_DMAC_DSR 0x000U
#define ZZM_RIX_DMAC_DSR_DNS (1U << 9U)
#define ZZM_SLCR_APER_CLK_CTRL 0xf800012cU
#define ZZM_SLCR_DMAC_RST_CTRL 0xf800020cU
#define ZZM_RIX_DMAC_CHANNEL 6U
#define ZZM_RIX_DMAC_CSR(channel) (0x100U + (channel) * 8U)
#define ZZM_RIX_DMAC_SAR(channel) (0x400U + (channel) * 0x20U)
#define ZZM_RIX_DMAC_DBGSTATUS 0xd00U
#define ZZM_RIX_DMAC_DBGCMD 0xd04U
#define ZZM_RIX_DMAC_DBGINST0 0xd08U
#define ZZM_RIX_DMAC_DBGINST1 0xd0cU
#define ZZM_RIX_DMAC_STOPPED 0U
#define ZZM_RIX_DMAC_FAULTING_COMPLETING 14U
#define ZZM_RIX_DMAC_FAULTING 15U
#define ZZM_RIX_PL330_DMAMOV 0xbcu
#define ZZM_RIX_PL330_DMALP 0x20u
#define ZZM_RIX_PL330_DMALPEND 0x28u
#define ZZM_RIX_PL330_DMALD 0x04u
#define ZZM_RIX_PL330_DMAST 0x08u
#define ZZM_RIX_PL330_DMAWMB 0x13u
#define ZZM_RIX_PL330_DMAEND 0x00u
#define ZZM_RIX_PL330_DMAGO 0xa0u
#define ZZM_RIX_PL330_DMAKILL 0x01u
#define ZZM_RIX_PL330_RD_SAR 0u
#define ZZM_RIX_PL330_RD_CCR 1u
#define ZZM_RIX_PL330_RD_DAR 2u
/* TDFD is the base of the FIFO's AXI4 data window (rix_drv.h): the core
 * accepts a write or INCR burst only when its address is exactly this. */
#define ZZM_RIX_FIFO_DATA (ZZM_RIX_FIFO_BASE + RIX_DRV_FIFO_TDFD)
#define ZZM_RIX_FIFO_TDFR 0x08U
#define ZZM_RIX_FIFO_ISR 0x00U
#define ZZM_RIX_FIFO_RESET_KEY 0xa5U
#define ZZM_RIX_DMA_MAX_WORDS RIX_DRV_FIFO_MAX_PACKET_WORDS
/* sizeof(ZZ9KMiniGLTransportDescriptorWire), MW_TRANSPORT_DESCRIPTOR_WIRE_BYTES
 * in mw_service.h.  This was 80, so every module publish was rejected and
 * minigl.library found no descriptor. */
#define ZZM_MINIGL_DESCRIPTOR_WIRE_BYTES 84U
#define ZZM_RIX_IDENTITY 0x52495831U
#define ZZM_RIX_CSR_ABI_V2 0x00020000U
#define ZZM_RIX_CSR_ABI_CLOCK 0x00020005U
#define ZZM_RIX_PL330_ABORT_OBSERVATION_LIMIT 32U

static const zzm_minigl_ops_v1_t *g_ops;
static const zzm_minigl_worker_ops_t *g_worker;
static void *g_context;
static int g_poll_active;
static int g_doorbell_installed;
static uint32_t g_module_capabilities;
static int g_reset_active;
static int g_pl330_claimed;
static uint32_t g_pl330_owner;
static zzm_minigl_boot_caps_t g_caps;
#if defined(MINIGL_HOST_TEST)
static void (*g_test_poll_hook)(void);
#endif

#if !defined(TASKQ_HOST_TEST)
static int graphics_p96_span(uintptr_t address, size_t bytes)
{
    return address >= Z3_P96_VRAM_ADDRESS && address < Z3_P96_VRAM_END &&
           bytes <= Z3_P96_VRAM_END - address;
}

static uint32_t g_recovery_trace;

static void graphics_recovery_step(uint32_t bit, const char *name)
{
    if ((g_recovery_trace & bit) == 0U) {
        g_recovery_trace |= bit;
        printf("[recovery] %s\r\n", name);
    }
}
#endif

#if !defined(TASKQ_HOST_TEST)
static uint32_t graphics_csr_read(void *context, uint32_t offset)
{
    (void)context;
    return Xil_In32(ZZM_RIX_CSR_BASE + offset);
}

static void graphics_csr_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    Xil_Out32(ZZM_RIX_CSR_BASE + offset, value);
}

static uint32_t graphics_fifo_read(void *context, uint32_t offset)
{
    (void)context;
    return Xil_In32(ZZM_RIX_FIFO_BASE + offset);
}

static void graphics_fifo_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    Xil_Out32(ZZM_RIX_FIFO_BASE + offset, value);
}

static void graphics_cache_clean(void *context, uintptr_t address, size_t bytes)
{
    (void)context;
    /* Scanout reads DDR, and core 0's vblank way flush is too late for the
     * refresh in progress: clean P96 spans through L1 and L2 now, keeping
     * the lines for the next frame's writes. Core 1 wrote them. */
    if (graphics_p96_span(address, bytes))
        l2_maint_dcache_clean_written_range((intptr_t)address, (uint32_t)bytes);
    else
        Xil_DCacheFlushRange((INTPTR)address, (u32)bytes);
}

static void graphics_cache_invalidate(void *context, uintptr_t address, size_t bytes)
{
    (void)context;
    if (graphics_p96_span(address, bytes))
        Xil_L1DCacheInvalidateRange((INTPTR)address, (u32)bytes);
    else
        Xil_DCacheInvalidateRange((INTPTR)address, (u32)bytes);
}

static void graphics_barrier(void *context)
{
    (void)context;
    ZZM_MINIGL_DSB();
}
#endif

/* Firmware owns the PL330 program and channel.  Module code can only submit
 * an owned command buffer through the service table. */
#if !defined(TASKQ_HOST_TEST)
static uint8_t g_pl330_program[256] __attribute__((aligned(64)));
static uint32_t g_dmac_base;
static uint32_t g_pl330_expect;   /* SAR value that proves the launch finished */
static int g_pl330_launch_pending;
static int g_pl330_abort_phase;
static uint32_t g_pl330_abort_observations;
static uint32_t g_dmac_go_ns;
/* An APB access to an unclocked or reset DMAC can stall the interconnect, so
 * the SLCR (always readable) is checked before DSR.  The secure view's DSR is
 * readable whatever the manager state; DNS selects the view and the DMAGO ns
 * bit.  Using the non-secure view against a secure manager (the BSP default)
 * made every PL330 self-test fail with err_status=0. */
static int zzm_dmac_probe(void)
{
    uint32_t dsr;

    if ((Xil_In32(ZZM_SLCR_APER_CLK_CTRL) & 1U) == 0U ||
        (Xil_In32(ZZM_SLCR_DMAC_RST_CTRL) & 1U) != 0U)
        return 0;
    dsr = Xil_In32(ZZM_RIX_DMAC_S_BASE + ZZM_RIX_DMAC_DSR);
    if ((dsr & ZZM_RIX_DMAC_DSR_DNS) != 0U) {
        g_dmac_base = ZZM_RIX_DMAC_NS_BASE;
        g_dmac_go_ns = 2U;
    } else {
        g_dmac_base = ZZM_RIX_DMAC_S_BASE;
        g_dmac_go_ns = 0U;
    }
    printf("[ZZM] PL330 manager %s\r\n",
           g_dmac_go_ns != 0U ? "non-secure" : "secure");
    return 1;
}

static unsigned pl330_word(uint8_t *program, unsigned offset, uint32_t value)
{
    program[offset++] = (uint8_t)value;
    program[offset++] = (uint8_t)(value >> 8U);
    program[offset++] = (uint8_t)(value >> 16U);
    program[offset++] = (uint8_t)(value >> 24U);
    return offset;
}

/* PL330 CCR (DDI0424 3.3.14): incrementing 4-byte source and destination
 * beats, `words`-beat bursts on both sides, so each DMAST is one INCR burst
 * into the AXI4 data window. */
static uint32_t pl330_ccr(uint32_t words)
{
    return 1U | (2U << 1U) | ((words - 1U) << 4U) |
           (1U << 14U) | (2U << 15U) | ((words - 1U) << 18U);
}

/* One line per DMA failure (first eight per boot): which step failed and
 * the channel's state, so a self-test failure on the A4000 names its cause
 * instead of the backend's bare err_status=0. */
static uint32_t g_pl330_reports;
static void pl330_report(const char *step)
{
    const uint32_t ch = ZZM_RIX_DMAC_CHANNEL;

    if (g_pl330_reports >= 8U)
        return;
    ++g_pl330_reports;
    printf("[ZZM] PL330 %s: dsr=%08lx csr=%08lx cpc=%08lx sar=%08lx dar=%08lx "
           "ftr=%08lx fsrc=%08lx dbg=%08lx expect=%08lx claimed=%d owner=%lu\r\n", step,
           (unsigned long)Xil_In32(g_dmac_base + ZZM_RIX_DMAC_DSR),
           (unsigned long)Xil_In32(g_dmac_base + ZZM_RIX_DMAC_CSR(ch)),
           (unsigned long)Xil_In32(g_dmac_base + ZZM_RIX_DMAC_CSR(ch) + 4U),
           (unsigned long)Xil_In32(g_dmac_base + ZZM_RIX_DMAC_SAR(ch)),
           (unsigned long)Xil_In32(g_dmac_base + ZZM_RIX_DMAC_SAR(ch) + 4U),
           (unsigned long)Xil_In32(g_dmac_base + 0x040U + ch * 4U),
           (unsigned long)Xil_In32(g_dmac_base + 0x034U),
           (unsigned long)Xil_In32(g_dmac_base + ZZM_RIX_DMAC_DBGSTATUS),
           (unsigned long)g_pl330_expect, g_pl330_claimed,
           (unsigned long)g_pl330_owner);
}

static int graphics_pl330_abort_nonblocking(void *context)
{
    uint32_t state;
    int debug_idle = 0;

    (void)context;
    if (!g_pl330_claimed || !g_caps.has_pl330)
        return RIX_DRV_DMA_COMPLETE;
    if (g_pl330_launch_pending) {
        if ((Xil_In32(g_dmac_base + ZZM_RIX_DMAC_DBGSTATUS) & 1U) != 0U) {
            if (++g_pl330_abort_observations >=
                ZZM_RIX_PL330_ABORT_OBSERVATION_LIMIT)
                return RIX_DRV_DMA_ERROR;
            return RIX_DRV_DMA_PENDING;
        }
        g_pl330_launch_pending = 0;
        debug_idle = 1;
    }
    if (g_pl330_abort_phase == 0) {
        if (!debug_idle &&
            (Xil_In32(g_dmac_base + ZZM_RIX_DMAC_DBGSTATUS) & 1U) != 0U) {
            if (++g_pl330_abort_observations >=
                ZZM_RIX_PL330_ABORT_OBSERVATION_LIMIT)
                return RIX_DRV_DMA_ERROR;
            return RIX_DRV_DMA_PENDING;
        }
        Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGINST0,
                  (ZZM_RIX_PL330_DMAKILL << 16U) |
                  (ZZM_RIX_DMAC_CHANNEL << 8U) | 1U);
        Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGINST1, 0U);
        Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGCMD, 0U);
        graphics_barrier(0);
        g_pl330_abort_phase = 1;
        g_pl330_abort_observations = 0U;
        return RIX_DRV_DMA_PENDING;
    }
    state = Xil_In32(g_dmac_base + ZZM_RIX_DMAC_CSR(ZZM_RIX_DMAC_CHANNEL)) & 15U;
    if (state != ZZM_RIX_DMAC_STOPPED) {
        if (++g_pl330_abort_observations >=
            ZZM_RIX_PL330_ABORT_OBSERVATION_LIMIT)
            return RIX_DRV_DMA_ERROR;
        return RIX_DRV_DMA_PENDING;
    }
    g_pl330_expect = 0U;
    g_pl330_abort_phase = 0;
    g_pl330_abort_observations = 0U;
    return RIX_DRV_DMA_COMPLETE;
}

static void graphics_pl330_abort(void *context)
{
    (void)context;
    if (g_pl330_claimed && g_caps.has_pl330) {
        graphics_recovery_step(1U, "PL330 abort");
        Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGINST0,
                  (ZZM_RIX_PL330_DMAKILL << 16U) |
                  (ZZM_RIX_DMAC_CHANNEL << 8U) | 1U);
        Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGINST1, 0U);
        Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGCMD, 0U);
        graphics_barrier(0);
    }
    g_pl330_claimed = 0;
    /* A completed synchronous recovery starts the next feed from a fresh
     * launch/abort handshake. */
    g_pl330_expect = 0U;
    g_pl330_launch_pending = 0;
    g_pl330_abort_phase = 0;
    g_pl330_abort_observations = 0U;
}

static int graphics_pl330_retire(void *context);

static int graphics_pl330_start_async_impl(void *context, uintptr_t source,
                                           uint32_t words, uint32_t burst_words,
                                           int nonblocking)
{
    uint8_t *program = g_pl330_program;
    uint32_t blocks = words / 16U, tail = words % 16U, attempt;
    unsigned offset = 0U, body, loop;

    (void)context;
    if (nonblocking && g_pl330_launch_pending) {
        if ((Xil_In32(g_dmac_base + ZZM_RIX_DMAC_DBGSTATUS) & 1U) != 0U)
            return RIX_DRV_DMA_PENDING;
        g_pl330_launch_pending = 0;
        return RIX_DRV_DMA_COMPLETE;
    }
    if (!g_pl330_claimed || source == 0U || words == 0U ||
        words > ZZM_RIX_DMA_MAX_WORDS || burst_words != 16U) {
        if (nonblocking)
            return RIX_DRV_DMA_ERROR;
        pl330_report(!g_pl330_claimed ? "start: not claimed" : "start: bad request");
        return 0;
    }
    program[offset++] = ZZM_RIX_PL330_DMAMOV;
    program[offset++] = ZZM_RIX_PL330_RD_SAR;
    offset = pl330_word(program, offset, (uint32_t)source);
    /* One DMALD/DMAST pair per burst.  DAR increments through each burst,
     * so it is reloaded before every DMAST: the FIFO decodes TDFD only at
     * the window base. */
    if (blocks != 0U) {
        program[offset++] = ZZM_RIX_PL330_DMAMOV;
        program[offset++] = ZZM_RIX_PL330_RD_CCR;
        offset = pl330_word(program, offset, pl330_ccr(16U));
        program[offset++] = ZZM_RIX_PL330_DMALP;
        program[offset++] = (uint8_t)(blocks - 1U);
        body = offset;
        program[offset++] = ZZM_RIX_PL330_DMALD;
        program[offset++] = ZZM_RIX_PL330_DMAMOV;
        program[offset++] = ZZM_RIX_PL330_RD_DAR;
        offset = pl330_word(program, offset, ZZM_RIX_FIFO_DATA);
        program[offset++] = ZZM_RIX_PL330_DMAST;
        loop = offset;
        program[offset++] = ZZM_RIX_PL330_DMALPEND | 0x10U;
        program[offset++] = (uint8_t)(loop - body);
    }
    if (tail != 0U) {
        program[offset++] = ZZM_RIX_PL330_DMAMOV;
        program[offset++] = ZZM_RIX_PL330_RD_CCR;
        offset = pl330_word(program, offset, pl330_ccr(tail));
        program[offset++] = ZZM_RIX_PL330_DMALD;
        program[offset++] = ZZM_RIX_PL330_DMAMOV;
        program[offset++] = ZZM_RIX_PL330_RD_DAR;
        offset = pl330_word(program, offset, ZZM_RIX_FIFO_DATA);
        program[offset++] = ZZM_RIX_PL330_DMAST;
    }
    program[offset++] = ZZM_RIX_PL330_DMAWMB;
    program[offset++] = ZZM_RIX_PL330_DMAEND;
    if (offset > sizeof(g_pl330_program)) {
        pl330_report("start: program overflow");
        return nonblocking ? RIX_DRV_DMA_ERROR : 0;
    }
    Xil_DCacheFlushRange((INTPTR)program, (u32)sizeof(g_pl330_program));
    graphics_barrier(0);
    if (nonblocking) {
        if ((Xil_In32(g_dmac_base + ZZM_RIX_DMAC_DBGSTATUS) & 1U) != 0U)
            return RIX_DRV_DMA_PENDING;
    } else {
        for (attempt = 0U; attempt < 100000U; ++attempt)
            if ((Xil_In32(g_dmac_base + ZZM_RIX_DMAC_DBGSTATUS) & 1U) == 0U)
                break;
        if (attempt == 100000U) {
            pl330_report("start: debug interface busy");
            return 0;
        }
    }
    Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGINST0,
              ((ZZM_RIX_PL330_DMAGO | g_dmac_go_ns) << 16U) |
              (ZZM_RIX_DMAC_CHANNEL << 24U));
    Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGINST1,
              (uint32_t)(uintptr_t)program);
    graphics_barrier(0);
    Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGCMD, 0U);
    graphics_barrier(0);
    g_pl330_expect = (uint32_t)source + words * sizeof(uint32_t);
    if (nonblocking) {
        g_pl330_launch_pending = 1;
        return RIX_DRV_DMA_PENDING;
    }
    for (attempt = 0U; attempt < 100000U; ++attempt)
        if ((Xil_In32(g_dmac_base + ZZM_RIX_DMAC_DBGSTATUS) & 1U) == 0U)
            break;
    if (attempt == 100000U)
        goto kill;
    return 1;
kill:
    pl330_report("start: DMAGO not accepted");
    graphics_pl330_abort(0);
    return 0;
}

static int graphics_pl330_start_async(void *context, uintptr_t source,
                                      uint32_t words, uint32_t burst_words)
{
    return graphics_pl330_start_async_impl(context, source, words, burst_words, 0);
}

static int graphics_pl330_start_nonblocking(void *context, uintptr_t source,
                                            uint32_t words, uint32_t burst_words)
{
    return graphics_pl330_start_async_impl(context, source, words, burst_words, 1);
}

/* Proves the launched transfer completed: channel stopped with every word
 * issued (SAR at the end).  DMAWMB precedes DMAEND, so Stopped also means
 * every store has its write response. */
static int graphics_pl330_retire(void *context)
{
    uint32_t attempt;

    (void)context;
    if (!g_pl330_claimed || g_pl330_expect == 0U)
        return 1;
    for (attempt = 0U; attempt < 1000000U; ++attempt) {
        uint32_t state = Xil_In32(g_dmac_base +
                                  ZZM_RIX_DMAC_CSR(ZZM_RIX_DMAC_CHANNEL)) & 15U;
        if (state == ZZM_RIX_DMAC_STOPPED) {
            uint32_t sar = Xil_In32(g_dmac_base +
                                    ZZM_RIX_DMAC_SAR(ZZM_RIX_DMAC_CHANNEL));
            if (sar != g_pl330_expect)
                pl330_report("retire: stopped short");
            return sar == g_pl330_expect;
        }
        if (state == ZZM_RIX_DMAC_FAULTING_COMPLETING ||
            state == ZZM_RIX_DMAC_FAULTING)
            break;
    }
    pl330_report("retire: fault or timeout");
    graphics_pl330_abort(0);
    return 0;
}

/* A single nonblocking channel-state observation for the resumable FIFO
 * feeder.  The stopped-state SAR check preserves the retire proof without
 * waiting for a running channel. */
static int graphics_pl330_complete(void *context)
{
    uint32_t state;

    (void)context;
    if (!g_pl330_claimed || g_pl330_expect == 0U)
        return -1;
    state = Xil_In32(g_dmac_base +
                     ZZM_RIX_DMAC_CSR(ZZM_RIX_DMAC_CHANNEL)) & 15U;
    if (state == ZZM_RIX_DMAC_STOPPED) {
        if (Xil_In32(g_dmac_base + ZZM_RIX_DMAC_SAR(ZZM_RIX_DMAC_CHANNEL)) !=
            g_pl330_expect)
            return -1;
        return 1;
    }
    if (state == ZZM_RIX_DMAC_FAULTING_COMPLETING ||
        state == ZZM_RIX_DMAC_FAULTING)
        return -1;
    return 0;
}

static int graphics_pl330_start(void *context, uintptr_t source, uint32_t words,
                                uint32_t burst_words)
{
    if (!graphics_pl330_start_async(context, source, words, burst_words))
        return 0;
    return graphics_pl330_retire(context);
}
#else
static void pl330_report(const char *step)
{
    (void)step;
}

static void graphics_pl330_abort(void *context)
{
    (void)context;
    g_pl330_claimed = 0;
}

static int graphics_pl330_abort_nonblocking(void *context)
{
    (void)context;
    return RIX_DRV_DMA_ERROR;
}
static int graphics_pl330_start_async(void *context, uintptr_t source,
                                      uint32_t words, uint32_t burst_words)
{
    (void)context;
    (void)source;
    (void)words;
    (void)burst_words;
    return 0;
}

static int graphics_pl330_start_nonblocking(void *context, uintptr_t source,
                                            uint32_t words, uint32_t burst_words)
{
    (void)context;
    (void)source;
    (void)words;
    (void)burst_words;
    return -1;
}

static int graphics_pl330_retire(void *context)
{
    (void)context;
    return 0;
}

static int graphics_pl330_complete(void *context)
{
    (void)context;
    return -1;
}

static int graphics_pl330_start(void *context, uintptr_t source, uint32_t words,
                                uint32_t burst_words)
{
    (void)context;
    (void)source;
    (void)words;
    (void)burst_words;
    return 0;
}
#endif

static void graphics_pl330_release(void *context)
{
    (void)context;
    g_pl330_claimed = 0;
}

static const zzm_graphics_hw_t g_graphics_hw = {
    ZZM_GRAPHICS_HW_V1, sizeof(g_graphics_hw), &g_caps, 0,
#if !defined(TASKQ_HOST_TEST)
    graphics_csr_read, graphics_csr_write, graphics_fifo_read, graphics_fifo_write,
#else
    0, 0, 0, 0,
#endif
    graphics_pl330_start, graphics_pl330_abort, graphics_pl330_release,
#if !defined(TASKQ_HOST_TEST)
    graphics_cache_clean, graphics_cache_invalidate, graphics_barrier
#else
    0, 0, 0
#endif
};

static int graphics_v3_caps(zzm_graphics_hw_caps_t *out)
{
    if (out == 0)
        return 0;
    out->has_rasterix_ef = g_caps.has_rasterix_ef;
    out->rasterix_csr_abi_major = g_caps.rasterix_csr_abi >> 16U;
    out->rasterix_csr_abi_minor = g_caps.rasterix_csr_abi & 0xffffU;
    out->afi3_ready = g_caps.afi3_64bit;
    out->pl330_available = g_caps.has_pl330;
    return 1;
}

static int graphics_v3_csr_read(uint32_t offset, uint32_t *value_out)
{
#if !defined(TASKQ_HOST_TEST)
    if (!g_caps.has_rasterix_ef || value_out == 0)
        return 0;
    *value_out = graphics_csr_read(0, offset);
    return 1;
#else
    (void)offset;
    (void)value_out;
    return 0;
#endif
}

static int graphics_v3_csr_write(uint32_t offset, uint32_t value)
{
#if !defined(TASKQ_HOST_TEST)
    if (!g_caps.has_rasterix_ef)
        return 0;
    graphics_csr_write(0, offset, value);
    return 1;
#else
    (void)offset;
    (void)value;
    return 0;
#endif
}

static int graphics_v3_fifo_read(uint32_t offset, uint32_t *value_out)
{
#if !defined(TASKQ_HOST_TEST)
    if (!g_caps.has_rasterix_ef || value_out == 0)
        return 0;
    *value_out = graphics_fifo_read(0, offset);
    return 1;
#else
    (void)offset;
    (void)value_out;
    return 0;
#endif
}

static int graphics_v3_fifo_write(uint32_t offset, uint32_t value)
{
#if !defined(TASKQ_HOST_TEST)
    if (!g_caps.has_rasterix_ef)
        return 0;
    graphics_fifo_write(0, offset, value);
    return 1;
#else
    (void)offset;
    (void)value;
    return 0;
#endif
}

static int graphics_v3_fifo_write_words(const uint32_t *words,
                                        uint32_t word_count)
{
#if !defined(TASKQ_HOST_TEST)
    uint32_t i;
    if (!g_caps.has_rasterix_ef || words == 0 || word_count == 0)
        return 0;
    for (i = 0U; i < word_count; ++i)
        graphics_fifo_write(0, RIX_DRV_FIFO_TDFD, words[i]);
    return 1;
#else
    (void)words;
    (void)word_count;
    return 0;
#endif
}

static int graphics_v3_pl330_claim(uint32_t owner, uint32_t *channel_out)
{
    if (!g_caps.has_pl330 || owner == 0U || channel_out == 0)
        return 0;
    /* One MiniGL module owns the channel at a time.  Its own re-claim (a
     * reloaded module or a new session) is granted and resets the channel
     * below; only a different owner is refused. */
    if (g_pl330_claimed && g_pl330_owner != owner) {
        pl330_report("claim refused: held by another owner");
        return 0;
    }
    /* A crashed session can leave the channel faulted, the FIFO holding a
     * sticky error and the parser mid-packet; a warm reset reloads the
     * module but resets none of this hardware, and the next session then
     * found the transport dead and fell back to CPU rendering until power
     * cycle.  Clear all of it before the new context's self-test. */
#if !defined(TASKQ_HOST_TEST)
    /* A crashed session can leave the channel faulted, the FIFO holding a
     * sticky error and the parser mid-packet; a warm reset reloads the
     * module but resets none of this hardware, and the next session then
     * found the transport dead and fell back to CPU rendering until power
     * cycle.  Clear all of it before the new context's self-test. */
    uint32_t attempt;

    Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGINST0,
              (ZZM_RIX_PL330_DMAKILL << 16U) |
              (ZZM_RIX_DMAC_CHANNEL << 8U) | 1U);
    Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGINST1, 0U);
    Xil_Out32(g_dmac_base + ZZM_RIX_DMAC_DBGCMD, 0U);
    graphics_barrier(0);
    for (attempt = 0U; attempt < 1000000U; ++attempt)
        if ((Xil_In32(g_dmac_base + ZZM_RIX_DMAC_CSR(ZZM_RIX_DMAC_CHANNEL)) &
             15U) == ZZM_RIX_DMAC_STOPPED)
            break;
    if (attempt == 1000000U) {
        pl330_report("claim: channel did not stop");
        return 0;
    }
    g_pl330_expect = 0U;
    Xil_Out32(ZZM_RIX_FIFO_BASE + ZZM_RIX_FIFO_TDFR, ZZM_RIX_FIFO_RESET_KEY);
    Xil_Out32(ZZM_RIX_FIFO_BASE + ZZM_RIX_FIFO_ISR, 0xffffffffU);
    graphics_barrier(0);
#endif
    g_pl330_claimed = 1;
    g_pl330_owner = owner;
    *channel_out = ZZM_RIX_DMAC_CHANNEL;
    return 1;
}

static int graphics_v3_pl330_start(uint32_t channel, uint32_t source_address,
                                   uint32_t bytes)
{
    if (channel != ZZM_RIX_DMAC_CHANNEL || (bytes & 3U) != 0U)
        return 0;
    return graphics_pl330_start(0, source_address, bytes / sizeof(uint32_t),
                                16U);
}
static int graphics_v3_pl330_start_async(uint32_t channel,
                                         uint32_t source_address,
                                         uint32_t bytes)
{
    if (channel != ZZM_RIX_DMAC_CHANNEL || (bytes & 3U) != 0U)
        return 0;
    return graphics_pl330_start_async(0, source_address,
                                      bytes / sizeof(uint32_t), 16U);
}

static int graphics_v3_pl330_retire(uint32_t channel)
{
    if (channel != ZZM_RIX_DMAC_CHANNEL)
        return 0;
    return graphics_pl330_retire(0);
}

static int graphics_v3_pl330_complete(uint32_t channel)
{
    if (channel != ZZM_RIX_DMAC_CHANNEL)
        return -1;
    return graphics_pl330_complete(0);
}

static int graphics_v3_pl330_start_nonblocking(uint32_t channel,
                                                uint32_t source_address,
                                                uint32_t bytes)
{
    if (channel != ZZM_RIX_DMAC_CHANNEL || (bytes & 3U) != 0U)
        return -1;
    return graphics_pl330_start_nonblocking(0, source_address,
                                            bytes / sizeof(uint32_t), 16U);
}

static int graphics_v3_pl330_abort_nonblocking(uint32_t channel)
{
    if (channel != ZZM_RIX_DMAC_CHANNEL)
        return RIX_DRV_DMA_ERROR;
    return graphics_pl330_abort_nonblocking(0);
}
static void graphics_v3_pl330_abort(uint32_t channel)
{
    (void)channel;
    graphics_pl330_abort(0);
}

static void graphics_v3_pl330_release(uint32_t channel)
{
    (void)channel;
    graphics_pl330_release(0);
}

static void graphics_v3_barrier(void)
{
#if !defined(TASKQ_HOST_TEST)
    graphics_barrier(0);
#endif
}
static void graphics_v3_publish_fence(uint32_t address, uint32_t sequence)
{
#if !defined(TASKQ_HOST_TEST) && !defined(MINIGL_HOST_TEST)
    taskq_shared_t *sh = scheduler_shared();
    uint32_t epoch;

    if ((sh->minigl_rix_fence_epoch & 1U) == 0U)
        ++sh->minigl_rix_fence_epoch;
    ZZM_MINIGL_DSB();
    sh->minigl_rix_fence_sequence = sequence;
    sh->minigl_rix_fence_address = address;
    ZZM_MINIGL_DSB();
    epoch = sh->minigl_rix_fence_epoch + 1U;
    sh->minigl_rix_fence_epoch = epoch == 0U ? 2U : epoch;
#else
    (void)address;
    (void)sequence;
#endif
}


static const zzm_graphics_hw_service_t graphics_hw_service = {
    ZZM_SERVICE_GRAPHICS_HW_V3, sizeof(graphics_hw_service),
    graphics_v3_caps, graphics_v3_csr_read, graphics_v3_csr_write,
    graphics_v3_fifo_read, graphics_v3_fifo_write, graphics_v3_fifo_write_words,
    graphics_v3_pl330_claim,
    graphics_v3_pl330_start, graphics_v3_pl330_start_async,
    graphics_v3_pl330_retire, graphics_v3_pl330_abort,
    graphics_v3_pl330_release, graphics_v3_barrier,
    graphics_v3_pl330_complete, graphics_v3_pl330_start_nonblocking,
    graphics_v3_pl330_abort_nonblocking, graphics_v3_publish_fence
};
static int transport_publish_descriptor(uint32_t module_id,
                                        const void *descriptor,
                                        uint32_t descriptor_bytes)
{
#if !defined(TASKQ_HOST_TEST)
    volatile uint8_t *slot;
    const uint8_t *source = descriptor;
    uint32_t i;

    if (module_id != ZZM_MODULE_MINIGL || descriptor == 0 ||
        descriptor_bytes != ZZM_MINIGL_DESCRIPTOR_WIRE_BYTES ||
        !sdk_aperture_runtime_is_zorro3())
        return 0;
    slot = (volatile uint8_t *)(uintptr_t)(SDK_MAILBOX_Z3_ADDRESS +
                                           SDK_MAILBOX_MINIGL_DESC_OFFSET);
    for (i = 0U; i < descriptor_bytes; ++i)
        slot[i] = source[i];
    ZZM_MINIGL_DSB();
    /*
     * These stores are non-cacheable, but the 68k reads through the ACP
     * (ARCACHE=0xF), which allocates PL310 lines and keeps hitting them.
     * Drop any line left from an earlier read (the previous session's
     * retracted zeros), or minigl.library rejects the descriptor it reads
     * right after ACQUIRE returns.
     */
    l2_maint_l2_invalidate_range((intptr_t)(uintptr_t)slot, 256U);
    /* One line per ACQUIRE: what the library will validate. */
    printf("[ZZM] MGTD published:");
    for (i = 0U; i + 4U <= descriptor_bytes && i < 64U; i += 4U)
        printf(" %02x%02x%02x%02x", source[i], source[i + 1U],
               source[i + 2U], source[i + 3U]);
    printf("\n");
    return 1;
#else
    (void)module_id;
    (void)descriptor;
    (void)descriptor_bytes;
    return 0;
#endif
}

static void transport_retract_descriptor(uint32_t module_id)
{
#if !defined(TASKQ_HOST_TEST)
    volatile uint8_t *slot;
    uint32_t i;

    if (module_id != ZZM_MODULE_MINIGL)
        return;
    slot = (volatile uint8_t *)(uintptr_t)(SDK_MAILBOX_Z3_ADDRESS +
                                           SDK_MAILBOX_MINIGL_DESC_OFFSET);
    for (i = 0U; i < 256U; ++i)
        slot[i] = 0U;
    ZZM_MINIGL_DSB();
    l2_maint_l2_invalidate_range((intptr_t)(uintptr_t)slot, 256U);
#else
    (void)module_id;
#endif
}

static int transport_install_doorbell(uint32_t module_id)
{
    /*
     * Module initialization installs its firmware-owned route before it
     * publishes the operation table through register_ops().  The route is
     * inert until registration completes, so rejecting that ordering made
     * every real MiniGL module load fail.
     */
    if (module_id != ZZM_MODULE_MINIGL)
        return 0;
    g_doorbell_installed = 1;
    return 1;
}

static void transport_remove_doorbell(uint32_t module_id)
{
    if (module_id == ZZM_MODULE_MINIGL)
        g_doorbell_installed = 0;
}

static void transport_publish_capabilities(uint32_t module_id,
                                           uint32_t capabilities)
{
    if (module_id == ZZM_MODULE_MINIGL)
        g_module_capabilities = capabilities;
}

static const zzm_transport_service_t transport_service = {
    ZZM_SERVICE_TRANSPORT_V3, sizeof(transport_service),
    transport_publish_descriptor, transport_retract_descriptor,
    transport_install_doorbell, transport_remove_doorbell,
    transport_publish_capabilities
};
#if !defined(TASKQ_HOST_TEST) && !defined(MINIGL_HOST_TEST)
static const zzm_native_present_service_t native_present_service_table = {
    ZZM_SERVICE_NATIVE_PRESENT_V3, sizeof(native_present_service_table),
    native_present_begin, native_present_submit, native_present_settle,
    native_present_end, native_present_wait_shown
};
#endif
const void *zzm_minigl_host_get_service(uint32_t id, uint32_t min_version)
{
#if !defined(TASKQ_HOST_TEST) && !defined(MINIGL_HOST_TEST)
    if (id == ZZM_SERVICE_NATIVE_PRESENT &&
        min_version <= ZZM_SERVICE_NATIVE_PRESENT_V3)
        return &native_present_service_table;
#endif
    if (id == ZZM_SERVICE_GRAPHICS_HW &&
        min_version <= ZZM_SERVICE_GRAPHICS_HW_V3)
        return &graphics_hw_service;
    if (id == ZZM_SERVICE_TRANSPORT && min_version <= ZZM_SERVICE_TRANSPORT_V3)
        return &transport_service;
    return 0;
}

static int table_has(uint32_t size, size_t end)
{
    return size >= end;
}

int zzm_minigl_register(const zzm_minigl_ops_v1_t *ops, void *context,
                        const zzm_minigl_worker_ops_t *worker_ops)
{
    if (ops == 0 || worker_ops == 0 || ops->version != ZZM_MINIGL_OPS_V1 ||
        worker_ops->version != ZZM_MINIGL_WORKER_OPS_V1 ||
        !table_has(ops->size, offsetof(zzm_minigl_ops_v1_t, reset_protocol) +
                              sizeof(ops->reset_protocol)) ||
        ops->reset_protocol != ZZM_MINIGL_RESET_PROTOCOL_V2 ||
        !table_has(ops->size, offsetof(zzm_minigl_ops_v1_t, app_reclaim) +
                              sizeof(ops->app_reclaim)) ||
        !table_has(worker_ops->size, offsetof(zzm_minigl_worker_ops_t, poll) +
                                      sizeof(worker_ops->poll)) ||
        worker_ops->has_work == 0 || worker_ops->poll == 0 ||
        ops->app_bind == 0 || ops->app_swap == 0 || ops->app_unbind == 0 ||
        ops->app_reclaim == 0) {
        return 0;
    }
    if (g_ops != 0)
        return 0;
    g_ops = ops;
    g_worker = worker_ops;
    g_context = context;
    g_reset_active = 0;
    /* A newly registered module starts without a DMA claim, whatever the
     * previous module left behind. */
    graphics_pl330_abort(0);
    return 1;
}

int zzm_minigl_register_ops(uint32_t module_id, const void *ops,
                            uint32_t ops_size)
{
    const zzm_minigl_registration_v1_t *registration = ops;

    if (module_id != ZZM_MODULE_MINIGL || registration == 0 ||
        ops_size < sizeof(*registration) ||
        registration->version != ZZM_MINIGL_REGISTRATION_V1 ||
        registration->size < sizeof(*registration)) {
        return 0;
    }
    return zzm_minigl_register(registration->ops, registration->context,
                               registration->worker_ops);
}

void zzm_minigl_unregister(void)
{
    if (g_poll_active)
        return;
    g_worker = 0;
    g_ops = 0;
    g_context = 0;
    g_reset_active = 0;
    g_doorbell_installed = 0;
    g_module_capabilities = 0U;
    /*
     * Module fini has already quiesced RasterIX before this clean unload.
     * Release its channel ownership without issuing DMAKILL: that operation
     * is fault recovery and its "[recovery] PL330 abort" log made an ordinary
     * 68k context close look like a failed reset.
     */
    graphics_pl330_release(0);
}
int zzm_minigl_poll_active(void)
{
    return g_poll_active;
}


const zzm_minigl_ops_v1_t *zzm_minigl_ops(void **context)
{
    if (context)
        *context = g_context;
    return g_ops;
}

int zzm_minigl_worker_registered(void)
{
    return g_worker != 0;
}

int zzm_minigl_has_work(void)
{
    return g_worker != 0 && g_worker->has_work(g_context);
}

void zzm_minigl_doorbell(void)
{
    if (g_doorbell_installed && g_ops && g_ops->doorbell) {
        g_ops->doorbell(g_context);
#if defined(__arm__) && !defined(TASKQ_HOST_TEST) && !defined(MINIGL_HOST_TEST)
        /* The MiniGL worker may be in WFE after a step that had to wait. */
        __asm__ __volatile__("dsb\n\tsev" ::: "memory");
#endif
    }
}

int zzm_minigl_transport_acquire(uint32_t *generation)
{
    if (!g_ops || !g_ops->transport_acquire)
        return 0;
    return g_ops->transport_acquire(g_context, generation);
}

int zzm_minigl_transport_release(void)
{
    if (!g_ops || !g_ops->transport_release)
        return 0;
    return g_ops->transport_release(g_context);
}

#if defined(MINIGL_HOST_TEST)
void zzm_minigl_test_set_poll_hook(void (*hook)(void))
{
    g_test_poll_hook = hook;
}
#endif

int zzm_minigl_service_tick(int in_api)
{
    int worked;

#if !defined(TASKQ_HOST_TEST) && !defined(MINIGL_HOST_TEST)
    if (!in_api && !g_poll_active)
        native_present_service();
#endif
    if (in_api || !g_worker || g_poll_active || !g_worker->has_work(g_context))
        return 0;
    g_poll_active = 1;
#if defined(MINIGL_HOST_TEST)
    if (g_test_poll_hook)
        g_test_poll_hook();
#endif
    worked = g_worker->poll(g_context, ZZM_MINIGL_POLL_BUDGET) != 0;
    g_poll_active = 0;
    return worked;
}

int zzm_minigl_begin_reset(void)
{
    int result;

    if (g_reset_active)
        return ZZM_MINIGL_RESET_BUSY;
    if (!g_ops || !g_ops->begin_reset)
        return ZZM_MINIGL_RESET_QUIESCENT;
    g_reset_active = 1;
    result = g_ops->begin_reset(g_context);
    /* Only a reset the module is still draining is continued by polls; a
     * finished or failed one leaves the next request free to start. */
    if (result != ZZM_MINIGL_RESET_BUSY)
        g_reset_active = 0;
    return result;
}

int zzm_minigl_reset_poll(void)
{
    int result;
    if (!g_reset_active)
        return ZZM_MINIGL_RESET_QUIESCENT;
    if (!g_ops || !g_ops->reset_poll)
        return ZZM_MINIGL_RESET_FAILED;
    result = g_ops->reset_poll(g_context);
    if (result != ZZM_MINIGL_RESET_BUSY)
        g_reset_active = 0;
    return result;
}

int zzm_minigl_reset_step(void)
{
    int result = zzm_minigl_begin_reset();

    /* BUSY from begin is a reset in progress, this one or an earlier
     * request's: only polling moves it on. */
    if (result == ZZM_MINIGL_RESET_BUSY)
        result = zzm_minigl_reset_poll();
    return result;
}

void zzm_minigl_abort_reset(void)
{
    /*
     * Recovery can run on core 0 after core 1 faulted.  Pixels and other
     * non-GL apps never initialise RasterIX, so never write its windows
     * merely because this image supports them.  A registered module plus
     * the boot identity probe is the required ownership proof.
     */
    graphics_pl330_abort(0);
#if !defined(TASKQ_HOST_TEST)
    if (g_ops != 0 && g_caps.has_rasterix_ef) {
        uint32_t control = graphics_csr_read(0, RIX_DRV_CSR_CONTROL) &
                           RIX_DRV_CONTROL_COLOR_SWAP;

        graphics_recovery_step(2U, "RasterIX control disable");
        Xil_Out32(ZZM_RIX_CSR_BASE + RIX_DRV_CSR_CONTROL, control);
        ZZM_MINIGL_DSB();
        graphics_recovery_step(4U, "RasterIX FIFO reset");
        Xil_Out32(ZZM_RIX_FIFO_BASE + RIX_DRV_FIFO_TDFR, RIX_DRV_FIFO_RESET_KEY);
        ZZM_MINIGL_DSB();
    }
#endif
    zzm_minigl_on_core1_fault();
}

void zzm_minigl_on_core1_fault(void)
{
    /* Never call module code on the faulting stack. */
    g_worker = 0;
    g_ops = 0;
    g_context = 0;
    g_reset_active = 0;
    g_poll_active = 0;
    g_doorbell_installed = 0;
    g_module_capabilities = 0U;
    graphics_pl330_abort(0);
}
int zzm_minigl_rasterix_active(void)
{
    return (g_module_capabilities & ZZM_MINIGL_CAP_RASTERIX) != 0U;
}
int zzm_minigl_rasterix_idle(void)
{
#if !defined(TASKQ_HOST_TEST) && !defined(MINIGL_HOST_TEST)
    return g_caps.has_rasterix_ef &&
           (graphics_csr_read(0, RIX_DRV_CSR_STATUS) & RIX_DRV_STATUS_IDLE) != 0U;
#else
    return 0;
#endif
}


int zzm_minigl_fence_snapshot(uint32_t *address, uint32_t *sequence)
{
#if !defined(TASKQ_HOST_TEST) && !defined(MINIGL_HOST_TEST)
    taskq_shared_t *sh = scheduler_shared();
    uint32_t begin;
    uint32_t end;
    uint32_t attempts;

    if (!address || !sequence)
        return 0;
    for (attempts = 0U; attempts < 1024U; ++attempts) {
        begin = sh->minigl_rix_fence_epoch;
        ZZM_MINIGL_DSB();
        if (begin & 1U)
            continue;
        *address = sh->minigl_rix_fence_address;
        *sequence = sh->minigl_rix_fence_sequence;
        ZZM_MINIGL_DSB();
        end = sh->minigl_rix_fence_epoch;
        if (begin == end && (end & 1U) == 0U)
            return *address != 0U;
    }
    return -1;
#else
    (void)address;
    (void)sequence;
    return 0;
#endif
}

void zzm_minigl_forget_fence(void)
{
#if !defined(TASKQ_HOST_TEST) && !defined(MINIGL_HOST_TEST)
    taskq_shared_t *sh = scheduler_shared();
    uint32_t epoch;

    if ((sh->minigl_rix_fence_epoch & 1U) == 0U)
        ++sh->minigl_rix_fence_epoch;
    ZZM_MINIGL_DSB();
    sh->minigl_rix_fence_sequence = 0U;
    sh->minigl_rix_fence_address = 0U;
    ZZM_MINIGL_DSB();
    epoch = sh->minigl_rix_fence_epoch + 1U;
    sh->minigl_rix_fence_epoch = epoch == 0U ? 2U : epoch;
#endif
}

void zzm_minigl_boot_caps_init(uint32_t image_flavour)
{
    memset(&g_caps, 0, sizeof(g_caps));
    g_caps.version = ZZM_GRAPHICS_HW_V1;
    g_caps.size = sizeof(g_caps);
    g_caps.image_flavour = image_flavour;
    if (image_flavour != ZZM_MINIGL_IMAGE_RASTERIX_EF)
        return;
#if !defined(TASKQ_HOST_TEST)
    /* AFI3 is widened only in the RasterIX EF image.  Do not read its CSR
     * window until the selected image has passed this firmware-owned gate. */
    Xil_Out32(ZZM_RIX_AFI3_BASE + ZZM_RIX_AFI_RD_CTRL,
              Xil_In32(ZZM_RIX_AFI3_BASE + ZZM_RIX_AFI_RD_CTRL) & ~1U);
    Xil_Out32(ZZM_RIX_AFI3_BASE + ZZM_RIX_AFI_WR_CTRL,
              Xil_In32(ZZM_RIX_AFI3_BASE + ZZM_RIX_AFI_WR_CTRL) & ~1U);
    g_caps.afi3_64bit = 1U;
    if (Xil_In32(ZZM_RIX_CSR_BASE + ZZM_RIX_CSR_IDENTITY) == ZZM_RIX_IDENTITY) {
        g_caps.rasterix_csr_abi = Xil_In32(ZZM_RIX_CSR_BASE + ZZM_RIX_CSR_VERSION);
        g_caps.has_rasterix_ef = (g_caps.rasterix_csr_abi >= ZZM_RIX_CSR_ABI_V2);
        g_caps.has_pl330 = g_caps.has_rasterix_ef && zzm_dmac_probe();
    }
#endif
}

const zzm_minigl_boot_caps_t *zzm_minigl_boot_caps(void)
{
    return &g_caps;
}

const zzm_graphics_hw_t *zzm_minigl_graphics_hw(void)
{
    return g_caps.has_rasterix_ef ? &g_graphics_hw : 0;
}

/* Older CSR ABIs do not map the clock offset, so the version is checked
 * before the read. */
static int rasterix_clock_read(uint32_t *csr)
{
#if !defined(TASKQ_HOST_TEST)
    if (!g_caps.has_rasterix_ef ||
        g_caps.rasterix_csr_abi < ZZM_RIX_CSR_ABI_CLOCK ||
        (g_caps.rasterix_csr_abi >> 16U) != (ZZM_RIX_CSR_ABI_V2 >> 16U))
        return 0;
    *csr = graphics_csr_read(0, ZZM_RIX_CSR_CLOCK);
    return (*csr >> 16U) == ZZM_RIX_CLOCK_MAGIC;
#else
    (void)csr;
    return 0;
#endif
}

int zzm_minigl_rasterix_clock_set(uint32_t always_on)
{
    uint32_t csr;

    if (always_on > 1U || !rasterix_clock_read(&csr))
        return 0;
#if !defined(TASKQ_HOST_TEST)
    graphics_csr_write(0, ZZM_RIX_CSR_CLOCK, always_on);
#endif
    return 1;
}

uint16_t zzm_minigl_rasterix_clock_query(uint16_t *present)
{
    uint32_t csr = 0U;

    *present = (uint16_t)rasterix_clock_read(&csr);
    return *present ? (uint16_t)csr : 0U;
}
