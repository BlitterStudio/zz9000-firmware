/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "minigl_platform.h"
#include <stddef.h>
#include "memorymap.h"
#include "rix_drv.h"


#include <stdarg.h>
#include <stdio.h>

#if defined(__arm__) && !defined(MINIGL_MODULE) && !defined(MINIGL_HOST_TEST)
#include "xil_cache.h"
#include "xtime_l.h"
#endif

#if defined(MINIGL_MODULE)
static const zzm_graphics_hw_service_t *g_graphics;
static zzm_graphics_hw_caps_t g_graphics_caps;
static uint32_t g_graphics_owner;
static uint32_t g_pl330_channel;
static int g_pl330_claimed;
#endif

static int g_memfetch_enabled = 1;

void minigl_platform_set_memfetch_enabled(int enabled)
{
    g_memfetch_enabled = enabled != 0;
}

int minigl_platform_memfetch_enabled(void)
{
    return g_memfetch_enabled;
}


int minigl_platform_set_graphics(const zzm_graphics_hw_service_t *graphics,
                                 const zzm_graphics_hw_caps_t *caps,
                                 uint32_t owner)
{
#if defined(MINIGL_MODULE)
    if (!graphics || !caps || !owner || !graphics->caps || !graphics->csr_read ||
        !graphics->csr_write || !graphics->fifo_read || !graphics->fifo_write ||
        !graphics->fifo_write_words || !graphics->barrier)
        return 0;
    g_graphics = graphics;
    g_graphics_caps = *caps;
    g_graphics_owner = owner;
    (void)minigl_platform_dma_claim();
#else
    (void)graphics;
    (void)caps;
    (void)owner;
#endif
    return 1;
}

static const zzm_native_present_service_t *g_native_present;

void minigl_platform_set_native_present(const zzm_native_present_service_t *service)
{
    g_native_present = service &&
        service->size >= offsetof(zzm_native_present_service_t, wait_shown) ? service : 0;
}

uint32_t minigl_platform_flip_begin(uint32_t front, uint32_t pitch, uint32_t rows)
{
    return g_native_present ? g_native_present->begin(front, pitch, rows) : 0U;
}

int minigl_platform_flip_can_sync(void)
{
    return g_native_present && g_native_present->size >=
        offsetof(zzm_native_present_service_t, wait_shown) +
        sizeof(g_native_present->wait_shown);
}

void minigl_platform_flip_wait_shown(void)
{
    if (minigl_platform_flip_can_sync())
        g_native_present->wait_shown();
}

void minigl_platform_flip_submit(uint32_t page)
{
    if (g_native_present)
        g_native_present->submit(page);
}

void minigl_platform_flip_settle(uint32_t address, uint32_t bytes)
{
    if (g_native_present)
        g_native_present->settle(address, bytes);
}

void minigl_platform_flip_end(void)
{
    if (g_native_present)
        g_native_present->end();
}

int minigl_platform_dma_claim(void)
{
#if defined(MINIGL_MODULE)
    if (g_pl330_claimed)
        return 1;
    if (!g_graphics || !g_graphics_caps.pl330_available || !g_graphics->pl330_claim ||
        g_graphics->size < offsetof(zzm_graphics_hw_service_t,
                                    pl330_start_nonblocking) +
                           sizeof(g_graphics->pl330_start_nonblocking) ||
        !g_graphics->pl330_start_nonblocking ||
        !g_graphics->pl330_claim(g_graphics_owner, &g_pl330_channel))
        return 0;
    g_pl330_claimed = 1;
    return 1;
#else
    return 0;
#endif
}

int minigl_platform_has_rasterix(void)
{
#if defined(MINIGL_MODULE)
    return g_graphics && g_graphics_caps.has_rasterix_ef &&
           g_graphics_caps.rasterix_csr_abi_major == 2U;
#elif defined(__arm__) && !defined(MINIGL_HOST_TEST)
    return 1;
#else
    return 0;
#endif
}

uint32_t minigl_platform_csr_read(void *context, uint32_t offset)
{
    uint32_t value = 0U;
    (void)context;
#if defined(MINIGL_MODULE)
    if (g_graphics && g_graphics->csr_read)
        (void)g_graphics->csr_read(offset, &value);
#else
    (void)offset;
#endif
    return value;
}

void minigl_platform_csr_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
#if defined(MINIGL_MODULE)
    if (g_graphics && g_graphics->csr_write)
        (void)g_graphics->csr_write(offset, value);
#else
    (void)offset;
    (void)value;
#endif
}

uint32_t minigl_platform_fifo_read(void *context, uint32_t offset)
{
    uint32_t value = 0U;
    (void)context;
#if defined(MINIGL_MODULE)
    if (g_graphics && g_graphics->fifo_read)
        (void)g_graphics->fifo_read(offset, &value);
#else
    (void)offset;
#endif
    return value;
}

void minigl_platform_fifo_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
#if defined(MINIGL_MODULE)
    if (g_graphics && g_graphics->fifo_write)
        (void)g_graphics->fifo_write(offset, value);
#else
    (void)offset;
    (void)value;
#endif
}

void minigl_platform_fifo_write_words(void *context, const uint32_t *words,
                                      uint32_t count)
{
    (void)context;
#if defined(MINIGL_MODULE)
    if (g_graphics && g_graphics->fifo_write_words)
        (void)g_graphics->fifo_write_words(words, count);
#else
    (void)words;
    (void)count;
#endif
}

void minigl_platform_cache_clean(void *context, uintptr_t address, size_t bytes)
{
    (void)context;
#if defined(MINIGL_MODULE)
    zzm_rt_dcache_clean((uint32_t)address, (uint32_t)bytes);
#elif defined(__arm__) && !defined(MINIGL_HOST_TEST)
    Xil_DCacheFlushRange((INTPTR)address, (u32)bytes);
#else
    (void)address;
    (void)bytes;
#endif
}

#if defined(MINIGL_HOST_TEST)
static int (*g_refresh_hook)(uintptr_t address, size_t bytes);

void minigl_platform_test_set_refresh_hook(int (*hook)(uintptr_t address, size_t bytes))
{
    g_refresh_hook = hook;
}
#endif

int minigl_platform_cache_refresh(uintptr_t address, size_t bytes)
{
#if defined(MINIGL_MODULE)
    if (zzm_rt_dcache_flush((uint32_t)address, (uint32_t)bytes))
        return 1;
    /* A BOOT without that service.  Its dcache_clean also invalidates, except
     * in P96 VRAM, which it only writes back, and its invalidate takes only
     * ranges the module owns and bound app displays. */
    if (address < Z3_P96_VRAM_END)
        return 0;
    zzm_rt_dcache_clean((uint32_t)address, (uint32_t)bytes);
    return 1;
#elif defined(MINIGL_HOST_TEST)
    return g_refresh_hook ? g_refresh_hook(address, bytes) : 1;
#else
    minigl_platform_cache_clean(NULL, address, bytes);
    return 1;
#endif
}

void minigl_platform_cache_invalidate(void *context, uintptr_t address,
                                      size_t bytes)
{
    (void)context;
#if defined(MINIGL_MODULE)
    (void)zzm_rt_dcache_invalidate((uint32_t)address, (uint32_t)bytes);
#elif defined(__arm__) && !defined(MINIGL_HOST_TEST)
    Xil_DCacheInvalidateRange((INTPTR)address, (u32)bytes);
#else
    (void)address;
    (void)bytes;
#endif
}

void minigl_platform_barrier(void *context)
{
    (void)context;
#if defined(MINIGL_MODULE)
    zzm_rt_barrier();
#elif defined(__arm__) && !defined(MINIGL_HOST_TEST)
    __asm__ volatile ("dsb sy" ::: "memory");
#endif
}
void minigl_platform_publish_fence(uint32_t address, uint32_t sequence)
{
#if defined(MINIGL_MODULE)
    if (g_graphics &&
        g_graphics->size >= offsetof(zzm_graphics_hw_service_t, publish_fence) +
                            sizeof(g_graphics->publish_fence) &&
        g_graphics->publish_fence)
        g_graphics->publish_fence(address, sequence);
#else
    (void)address;
    (void)sequence;
#endif
}


int minigl_platform_dma_start_async(void *context, uintptr_t source,
                                    uint32_t words, uint32_t burst_words)
{
    (void)context;
#if defined(MINIGL_MODULE)
    if (!g_graphics || !g_graphics_caps.pl330_available || !g_graphics->pl330_claim ||
        !g_graphics->pl330_start_async || source == 0U || words == 0U ||
        burst_words != 16U)
        return 0;
    if (!g_pl330_claimed) {
        if (!g_graphics->pl330_claim(g_graphics_owner, &g_pl330_channel))
            return 0;
        g_pl330_claimed = 1;
    }
    minigl_platform_cache_clean(0, source, (size_t)words * sizeof(uint32_t));
    minigl_platform_barrier(0);
    return g_graphics->pl330_start_async(g_pl330_channel, (uint32_t)source,
                                         words * sizeof(uint32_t));
#else
    (void)source;
    (void)words;
    (void)burst_words;
    return 0;
#endif
}

int minigl_platform_dma_retire(void *context)
{
    (void)context;
#if defined(MINIGL_MODULE)
    if (!g_graphics || !g_pl330_claimed || !g_graphics->pl330_retire)
        return 0;
    return g_graphics->pl330_retire(g_pl330_channel);
#else
    return 0;
#endif
}

int minigl_platform_dma_complete(void *context)
{
    (void)context;
#if defined(MINIGL_MODULE)
    if (!g_graphics || !g_pl330_claimed ||
        g_graphics->size < offsetof(zzm_graphics_hw_service_t, pl330_complete) +
                           sizeof(g_graphics->pl330_complete) ||
        !g_graphics->pl330_complete)
        return RIX_DRV_DMA_ERROR;
    return g_graphics->pl330_complete(g_pl330_channel);
#else
    return RIX_DRV_DMA_ERROR;
#endif
}

int minigl_platform_dma_ready(void *context)
{
    (void)context;
#if defined(MINIGL_MODULE)
    return g_graphics && g_pl330_claimed && g_graphics_caps.pl330_available &&
           g_graphics->size >= offsetof(zzm_graphics_hw_service_t,
                                        pl330_abort_nonblocking) +
                               sizeof(g_graphics->pl330_abort_nonblocking) &&
           g_graphics->pl330_start_nonblocking &&
           g_graphics->pl330_complete &&
           g_graphics->pl330_abort_nonblocking;
#else
    return 0;
#endif
}

int minigl_platform_dma_abort(void *context)
{
    (void)context;
#if defined(MINIGL_MODULE)
    if (!minigl_platform_dma_ready(0))
        return RIX_DRV_DMA_ERROR;
    return g_graphics->pl330_abort_nonblocking(g_pl330_channel);
#else
    return RIX_DRV_DMA_ERROR;
#endif
}

int minigl_platform_dma_start_nonblocking(void *context, uintptr_t source,
                                          uint32_t words, uint32_t burst_words)
{
    (void)context;
#if defined(MINIGL_MODULE)
    if (!g_graphics || !g_graphics_caps.pl330_available || !g_graphics->pl330_claim ||
        g_graphics->size < offsetof(zzm_graphics_hw_service_t, pl330_start_nonblocking) +
                           sizeof(g_graphics->pl330_start_nonblocking) ||
        !g_graphics->pl330_start_nonblocking || source == 0U || words == 0U ||
        burst_words != 16U)
        return RIX_DRV_DMA_ERROR;
    if (!g_pl330_claimed)
        return RIX_DRV_DMA_ERROR;
    return g_graphics->pl330_start_nonblocking(g_pl330_channel, (uint32_t)source,
                                                words * sizeof(uint32_t));
#else
    (void)source;
    (void)words;
    (void)burst_words;
    return RIX_DRV_DMA_ERROR;
#endif
}

int minigl_platform_dma_stream(void *context, uintptr_t source, uint32_t words,
                               uint32_t burst_words)
{
    (void)context;
#if defined(MINIGL_MODULE)
    if (!g_graphics || !g_graphics_caps.pl330_available || !g_graphics->pl330_claim ||
        !g_graphics->pl330_start || source == 0U || words == 0U ||
        burst_words != 16U)
        return 0;
    if (!g_pl330_claimed) {
        if (!g_graphics->pl330_claim(g_graphics_owner, &g_pl330_channel))
            return 0;
        g_pl330_claimed = 1;
    }
    minigl_platform_cache_clean(0, source, (size_t)words * sizeof(uint32_t));
    minigl_platform_barrier(0);
    return g_graphics->pl330_start(g_pl330_channel, (uint32_t)source,
                                   words * sizeof(uint32_t));
#else
    (void)source;
    (void)words;
    (void)burst_words;
    return 0;
#endif
}

int minigl_platform_abort_graphics(void)
{
#if defined(MINIGL_MODULE)
    uint32_t control = 0U;

    /* Without the service this module never drove RasterIX or the DMAC. */
    if (!g_graphics)
        return 1;
    if (g_pl330_claimed && g_graphics->pl330_abort)
        g_graphics->pl330_abort(g_pl330_channel);
    if (g_pl330_claimed && g_graphics->pl330_release)
        g_graphics->pl330_release(g_pl330_channel);
    /* The next context bind claims the channel again (minigl_platform_dma_claim):
     * a stop must not depend on the channel being free again. */
    g_pl330_claimed = 0;
    /* Stop admission, drop queued packets and reset the renderer.  An
     * accepted DDR list is not recalled by any of this: the caller has
     * either seen its fence and idle, or keeps every buffer RasterIX may
     * still read quarantined. */
    (void)g_graphics->csr_read(RIX_DRV_CSR_CONTROL, &control);
    control &= RIX_DRV_CONTROL_COLOR_SWAP;
    g_graphics->csr_write(RIX_DRV_CSR_CONTROL, control);
    g_graphics->fifo_write(RIX_DRV_FIFO_TDFR, RIX_DRV_FIFO_RESET_KEY);
    g_graphics->barrier();
    g_graphics->csr_write(RIX_DRV_CSR_CONTROL, control | RIX_DRV_CONTROL_SOFT_RESET);
    g_graphics->barrier();
    return 1;
#else
    return 0;
#endif
}

#if defined(MINIGL_SPAN_TIMING)
uint32_t g_mwts_us[MWTS_STAGES];
uint32_t g_mwts_packets;
int g_mwts_active;
int g_mwts_one_range;
#endif

uint64_t minigl_platform_time_us(void)
{
#if defined(MINIGL_MODULE)
    return zzm_rt_time_us();
#elif defined(__arm__) && !defined(MINIGL_HOST_TEST)
    XTime now;
    XTime_GetTime(&now);
    return (uint64_t)now * 1000000U / COUNTS_PER_SECOND;
#else
    return 0U;
#endif
}

void minigl_platform_log(const char *message)
{
#if defined(MINIGL_MODULE)
    zzm_rt_log(message);
#else
    printf("%s\n", message ? message : "");
#endif
}

void minigl_platform_logf(const char *format, ...)
{
    char message[768];
    va_list args;

    va_start(args, format);
    (void)vsnprintf(message, sizeof(message), format, args);
    va_end(args);
#if defined(MINIGL_MODULE)
    zzm_rt_log(message);
#else
    fputs(message, stdout);
#endif
}
