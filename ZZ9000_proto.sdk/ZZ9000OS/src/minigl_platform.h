/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef MINIGL_PLATFORM_H
#define MINIGL_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

#include "zzm_runtime.h"

/* The module entry injects the firmware-owned graphics table.  Resident
 * firmware uses the same callbacks through its local hardware adapter. */
int minigl_platform_set_graphics(const zzm_graphics_hw_service_t *graphics,
                                 const zzm_graphics_hw_caps_t *caps,
                                 uint32_t owner);
int minigl_platform_has_rasterix(void);
/* FrameStreamingCore memory fetch is part of every supported RasterIX EF
 * image.  Apps may force the inline FIFO path for an A/B comparison. */
void minigl_platform_set_memfetch_enabled(int enabled);
int minigl_platform_memfetch_enabled(void);
uint32_t minigl_platform_csr_read(void *context, uint32_t offset);
void minigl_platform_csr_write(void *context, uint32_t offset, uint32_t value);
uint32_t minigl_platform_fifo_read(void *context, uint32_t offset);
void minigl_platform_fifo_write(void *context, uint32_t offset, uint32_t value);
void minigl_platform_fifo_write_words(void *context, const uint32_t *words,
                                      uint32_t count);
void minigl_platform_cache_clean(void *context, uintptr_t address, size_t bytes);
/* Before this core reads card memory it does not own and another writer may
 * have changed: write back and drop the cached lines of these bytes, in the L1
 * caches and the L2.  Returns 0 if that cannot be done (P96 VRAM under a BOOT
 * without the dcache_flush service); the memory must not be read then. */
int minigl_platform_cache_refresh(uintptr_t address, size_t bytes);
#if defined(MINIGL_HOST_TEST)
/* Stands in for minigl_platform_cache_refresh outside the module (NULL:
 * nothing to observe, it succeeds). */
void minigl_platform_test_set_refresh_hook(int (*hook)(uintptr_t address, size_t bytes));
#endif
void minigl_platform_cache_invalidate(void *context, uintptr_t address,
                                      size_t bytes);

void minigl_platform_barrier(void *context);
void minigl_platform_publish_fence(uint32_t address, uint32_t sequence);
int minigl_platform_dma_stream(void *context, uintptr_t source, uint32_t words,
                               uint32_t burst_words);
int minigl_platform_dma_start_async(void *context, uintptr_t source,
                                    uint32_t words, uint32_t burst_words);
int minigl_platform_dma_retire(void *context);
int minigl_platform_dma_complete(void *context);
int minigl_platform_dma_start_nonblocking(void *context, uintptr_t source,
                                          uint32_t words, uint32_t burst_words);
/* Claims the DMAC channel unless already held: at module start and at each
 * RasterIX context bind, since a stop releases it without claiming it back. */
int minigl_platform_dma_claim(void);
int minigl_platform_dma_ready(void *context);
int minigl_platform_dma_abort(void *context);
/* Stops the DMAC channel and RasterIX and releases the channel.  Nonzero
 * once both are stopped; it does not depend on claiming the channel again. */
int minigl_platform_abort_graphics(void);
/* Tear-free presents (zzm_native_present_service_t). Without the service,
 * begin returns 0 and the rest does nothing. */
void minigl_platform_set_native_present(const zzm_native_present_service_t *service);
uint32_t minigl_platform_flip_begin(uint32_t front, uint32_t pitch, uint32_t rows);
int minigl_platform_flip_can_sync(void);
void minigl_platform_flip_wait_shown(void);
void minigl_platform_flip_submit(uint32_t page);
void minigl_platform_flip_settle(uint32_t address, uint32_t bytes);
void minigl_platform_flip_end(void);
uint64_t minigl_platform_time_us(void);
void minigl_platform_log(const char *message);
void minigl_platform_logf(const char *format, ...);

/* Where a MW_TEXTURE_SPAN spends its time, printed as [MGTS] lines.  Compiled
 * in only with -DMINIGL_SPAN_TIMING (MODULE_EXTRA_CFLAGS of the module build);
 * without it the calls below are empty. */
typedef enum {
    MWTS_OP,      /* the whole operation on this core */
    MWTS_BIND,    /* activating the context */
    MWTS_FLUSH,   /* cache maintenance on the source */
    MWTS_DIRECT,  /* source into the RasterIX pages, clean included */
    MWTS_MASTER,  /* or: RGB565 to the RGBA8 texture, */
    MWTS_POOL,    /* to the rasterizer's copy, */
    MWTS_BACKEND, /* and from there into the pages, clean included */
    MWTS_CLEAN,   /* cache clean of the pages */
    MWTS_GAP,     /* from the end of one span to the start of the next */
    MWTS_PACKET,  /* of which running ring packets */
    MWTS_STAGES
} MwtsStage;
#if defined(MINIGL_SPAN_TIMING)
extern uint32_t g_mwts_us[MWTS_STAGES];
extern uint32_t g_mwts_packets;
extern int g_mwts_active;     /* a timed span is running */
extern int g_mwts_one_range;  /* flush the source as one range, not by rows */
static inline uint64_t mwts_begin(void)
{
    return g_mwts_active ? minigl_platform_time_us() : 0U;
}
static inline void mwts_end(MwtsStage stage, uint64_t began)
{
    if (g_mwts_active)
        g_mwts_us[stage] += (uint32_t)(minigl_platform_time_us() - began);
}
#else
#define g_mwts_one_range 0
static inline uint64_t mwts_begin(void) { return 0U; }
static inline void mwts_end(MwtsStage stage, uint64_t began)
{
    (void)stage;
    (void)began;
}
#endif

#endif /* MINIGL_PLATFORM_H */
