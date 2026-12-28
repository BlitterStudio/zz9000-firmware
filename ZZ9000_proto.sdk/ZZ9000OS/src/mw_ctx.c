/*
 * ZZ9000 MiniGL Wire Protocol v9 Context Implementation
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "mw_ctx.h"
#include "mw_host.h"
#include "mw_parse.h"
#include "mw_draw.h"
#include "minigl_raster.h"
#include "minigl_rix_backend.h"
#include "minigl_profile.h"
#include "minigl_lighting.h"
#include "minigl_platform.h"
#include "minigl_pool.h"
#include "rix_cmd.h"

#include "card_pool.h"
#include "sdk_palette.h"
#include "memorymap.h"
#if defined(MINIGL_MODULE)
#include "zzm_runtime.h"
#endif
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#ifndef ZZM_MINIGL_BUILD_ID
#define ZZM_MINIGL_BUILD_ID "unknown"
#endif

static uint8_t mw_diag_component(float value)
{
    if (value <= 0.0f)
        return 0U;
    if (value >= 1.0f)
        return 255U;
    return (uint8_t)(value * 255.0f + 0.5f);
}

static void mw_ctx_diag_draw(mw_ctx *c, const float color[4])
{
    mw_frame_diag *diag;
    mw_texture *texture;
    mw_diag_bucket key;
    uint32_t index;

    if (!minigl_profile_enabled())
        return;
    diag = &c->diag_frame;
    if (diag->began_us == 0U)
        diag->began_us = minigl_platform_time_us();
    memset(&key, 0, sizeof(key));
    key.blend_enabled = c->state.blend_enabled;
    key.blend_src = c->state.blend_src_rgb;
    key.blend_dst = c->state.blend_dst_rgb;
    key.texture_enabled = c->state.stages[0].enabled;
    key.alpha_test = c->state.alpha_test;
    key.depth_test = c->state.depth_test;
    key.color = ((uint32_t)mw_diag_component(color[0]) << 24U) |
                ((uint32_t)mw_diag_component(color[1]) << 16U) |
                ((uint32_t)mw_diag_component(color[2]) << 8U) |
                mw_diag_component(color[3]);
    if (key.texture_enabled) {
        /* Sizes and format only: the texels may stay where they are. */
        texture = mw_texmgr_peek(&c->texmgr, c->state.stages[0].name);
        key.texture = c->state.stages[0].name;
        key.tex_env = (uint16_t)c->state.stages[0].environment;
        if (texture && texture->pixels[0]) {
            key.tex_width = (uint16_t)texture->widths[0];
            key.tex_height = (uint16_t)texture->heights[0];
            key.tex_internal_rgb = texture->internal_rgb[0];
        }
    }
    ++diag->draws;
    for (index = 0U; index < diag->bucket_count; ++index) {
        mw_diag_bucket *bucket = &diag->buckets[index];

        if (memcmp(bucket, &key, offsetof(mw_diag_bucket, count)) == 0) {
            ++bucket->count;
            return;
        }
    }
    if (diag->bucket_count < MW_DIAG_BUCKETS) {
        key.count = 1U;
        diag->buckets[diag->bucket_count++] = key;
    }
}

/* MW_TEXTURE_SPAN may leave pixels[0] behind the card's texture pages; the
 * texture manager calls this before it hands the texture out.  Another context
 * may have the rasterizer just then, so the owner's is named. */
static void mw_ctx_card_settle(void *card_owner, mw_texture *t)
{
    const mw_ctx *c = (const mw_ctx *)card_owner;

    if (minigl_raster_card_copy(c->raster, t->id, t->card_x, t->card_y, t->card_w, t->card_h,
                                t->pixels[0] + (size_t)t->card_y * t->widths[0] + t->card_x,
                                t->widths[0]))
        t->card_w = 0U;
}

static void mw_ctx_diag_upload(mw_ctx *c, const uint8_t *payload, uint32_t bytes,
                               const mw_texture *texture, uint32_t name,
                               uint32_t level, uint32_t width, uint32_t height,
                               int subimage)
{
    mw_frame_diag *diag;
    mw_diag_upload *upload;
    uint32_t source, data_offset;

    if (!minigl_profile_enabled())
        return;
    diag = &c->diag_frame;
    ++diag->texture_uploads;
    diag->texture_upload_bytes += width * height * sizeof(*texture->pixels[level]);
    diag->texture_upload_format = texture->base_format[level];
    if (diag->upload_count >= MW_DIAG_UPLOADS)
        return;
    upload = &diag->uploads[diag->upload_count++];
    memset(upload, 0, sizeof(*upload));
    upload->texture = name;
    upload->internal_format = subimage ? 0U : mw_be32(payload + 8U);
    upload->format = subimage ? mw_be32(payload + 24U) : mw_be32(payload + 20U);
    upload->type = subimage ? mw_be32(payload + 28U) : mw_be32(payload + 24U);
    upload->width = (uint16_t)width;
    upload->height = (uint16_t)height;
    upload->level = (uint8_t)level;
    upload->subimage = subimage != 0;
    upload->internal_rgb = texture->internal_rgb[level];
    upload->rgba0 = texture->pixels[level][0];
    data_offset = subimage ? 60U : 56U;
    source = mw_be32(payload + (subimage ? 56U : 52U));
    if (source != 0U && bytes >= data_offset && source <= bytes - data_offset) {
        const uint8_t *raw = payload + data_offset;
        uint32_t raw_bytes = source < 4U ? source : 4U;
        uint32_t index;

        for (index = 0U; index < raw_bytes; ++index)
            upload->raw0 |= (uint32_t)raw[index] << (24U - index * 8U);
    }
}

static void mw_ctx_diag_snapshot(mw_ctx *c, uint32_t target)
{
    mw_frame_diag *diag;

    if (!minigl_profile_enabled() || target >= 3U)
        return;
    diag = &c->diag_frame;
    diag->ended_us = minigl_platform_time_us();
    diag->cpu_draws = minigl_raster_draws_software();
    diag->framebuffer_readbacks = c->diag_framebuffer_readbacks;
    c->present_diag[target] = *diag;
    c->diag_frame_ready[target] = 1U;
    memset(diag, 0, sizeof(*diag));
    c->diag_framebuffer_readbacks = 0U;
    c->diag_frame.began_us = minigl_platform_time_us();
}

void mw_ctx_diag_add_wait(mw_ctx *c, uint32_t copy_us, uint32_t flip_us,
                          uint32_t drain_us, uint32_t target_us)
{
    if (!c || !minigl_profile_enabled())
        return;
    c->diag_frame.copy_wait_us += copy_us;
    c->diag_frame.flip_wait_us += flip_us;
    c->diag_frame.drain_wait_us += drain_us;
    c->diag_frame.target_wait_us += target_us;
}

void mw_ctx_diag_add_present_wait(mw_ctx *c, uint32_t source, uint32_t copy_us,
                                  uint32_t flip_us, uint32_t drain_us)
{
    mw_frame_diag *diag;

    if (!c || source >= 3U || !minigl_profile_enabled())
        return;
    diag = c->diag_frame_ready[source] ? &c->present_diag[source] : &c->diag_frame;
    diag->copy_wait_us += copy_us;
    diag->flip_wait_us += flip_us;
    diag->drain_wait_us += drain_us;
}

void mw_ctx_diag_presented(mw_ctx *c, uint32_t source, const uint8_t *pixels,
                           uint32_t pitch, uint32_t format, uint32_t width,
                           uint32_t height)
{
#if !defined(MINIGL_HOST_TEST)
    const mw_frame_diag *diag;
    uint64_t now;
    uint64_t frame_us;
    uint16_t centre = 0U, corner = 0U, plaque = 0U;
    uint32_t index;
    size_t used;
    static char line[1536];

    if (!c || source >= 3U || !c->diag_frame_ready[source] ||
        !minigl_profile_enabled())
        return;
    diag = &c->present_diag[source];
    now = minigl_platform_time_us();
    frame_us = diag->ended_us >= diag->began_us ?
               diag->ended_us - diag->began_us : 0U;
    if (diag->draws != 0U && frame_us <= 100000U)
        return;
    if (now - c->diag_last_log_us < 1000000U)
        return;
    c->diag_last_log_us = now;
    if (pixels && format == 1U && pitch >= width * 2U && width != 0U && height != 0U) {
        uint32_t corner_x = 4U < width ? 4U : 0U;
        const uint8_t *centre_pixel = pixels + (height / 2U) * pitch +
                                      (width / 2U) * sizeof(uint16_t);
        const uint8_t *plaque_pixel = pixels + (height / 4U) * pitch +
                                      (width / 2U) * sizeof(uint16_t);

        if (c->present_select && c->color_direct[source]) {
            /* These diagnostic samples are CPU reads of HP-port output. */
            minigl_platform_cache_invalidate(NULL, (uintptr_t)(pixels + corner_x * 2U), 2U);
            minigl_platform_cache_invalidate(NULL, (uintptr_t)centre_pixel, 2U);
            minigl_platform_cache_invalidate(NULL, (uintptr_t)plaque_pixel, 2U);
        }
        corner = (uint16_t)(((uint16_t)pixels[corner_x * 2U] << 8U) |
                            pixels[corner_x * 2U + 1U]);
        centre = (uint16_t)(((uint16_t)centre_pixel[0] << 8U) | centre_pixel[1]);
        plaque = (uint16_t)(((uint16_t)plaque_pixel[0] << 8U) | plaque_pixel[1]);
    }
    used = (size_t)snprintf(line, sizeof(line),
                            "[ZZM] [frame] us=%lu draw=%lu sw=%lu rb=%lu up=%lu/%lu/%08lx "
                            "wait=sync:%lu copy:%lu flip:%lu drain:%lu target:%lu rgb565=%04x/%04x/%04x",
                            (unsigned long)frame_us, (unsigned long)diag->draws,
                            (unsigned long)diag->cpu_draws,
                            (unsigned long)diag->framebuffer_readbacks,
                            (unsigned long)diag->texture_uploads,
                            (unsigned long)diag->texture_upload_bytes,
                            (unsigned long)diag->texture_upload_format,
                            (unsigned long)diag->sync_wait_us,
                            (unsigned long)diag->copy_wait_us,
                            (unsigned long)diag->flip_wait_us,
                            (unsigned long)diag->drain_wait_us,
                            (unsigned long)diag->target_wait_us,
                            (unsigned)centre, (unsigned)corner, (unsigned)plaque);
    if (used >= sizeof(line))
        used = sizeof(line) - 1U;
    for (index = 0U; index < diag->upload_count && used < sizeof(line); ++index) {
        const mw_diag_upload *upload = &diag->uploads[index];
        int written = snprintf(line + used, sizeof(line) - used,
                               "%sup%lu/l%u/%ux%u,i%08lx/rgb%u,f%08lx/%08lx,raw%08lx,rgba%08lx",
                               index == 0U ? " uploads=" : ";",
                               (unsigned long)upload->texture,
                               (unsigned)upload->level, (unsigned)upload->width,
                               (unsigned)upload->height,
                               (unsigned long)upload->internal_format,
                               (unsigned)upload->internal_rgb,
                               (unsigned long)upload->format,
                               (unsigned long)upload->type,
                               (unsigned long)upload->raw0,
                               (unsigned long)upload->rgba0);

        if (written <= 0 || (size_t)written >= sizeof(line) - used)
            break;
        used += (size_t)written;
    }
    if (used < sizeof(line)) {
        int written = snprintf(line + used, sizeof(line) - used, " states=");

        if (written > 0 && (size_t)written < sizeof(line) - used)
            used += (size_t)written;
    }
    for (index = 0U; index < diag->bucket_count && used < sizeof(line); ++index) {
        const mw_diag_bucket *bucket = &diag->buckets[index];
        int written = snprintf(line + used, sizeof(line) - used,
                               "%sn%lu:b%u/%04x/%04x,t%u/%lu/%ux%u/rgb%u,e%04x,"
                               "c%08lx,a%u,d%u",
                               index == 0U ? "" : ";", (unsigned long)bucket->count,
                               (unsigned)bucket->blend_enabled,
                               (unsigned)bucket->blend_src, (unsigned)bucket->blend_dst,
                               (unsigned)bucket->texture_enabled,
                               (unsigned long)bucket->texture,
                               (unsigned)bucket->tex_width, (unsigned)bucket->tex_height,
                               (unsigned)bucket->tex_internal_rgb,
                               (unsigned)bucket->tex_env, (unsigned long)bucket->color,
                               (unsigned)bucket->alpha_test, (unsigned)bucket->depth_test);

        if (written <= 0 || (size_t)written >= sizeof(line) - used)
            break;
        used += (size_t)written;
    }
    minigl_platform_log(line);
    c->diag_frame_ready[source] = 0U;
#else
    (void)c;
    (void)source;
    (void)pixels;
    (void)pitch;
    (void)format;
    (void)width;
    (void)height;
#endif
}

#if defined(__arm__) && !defined(MINIGL_HOST_TEST)
#include "xil_cache.h"
#include "xil_io.h"
#include "xil_mmu.h"
#endif

/* MINIGL_RIX_DMA=1 builds stream FIFO packet payloads with PL330 channel
 * MINIGL_RIX_DMAC_CHANNEL; the default build writes every word over MMIO. */
#ifndef MINIGL_RIX_DMA
#define MINIGL_RIX_DMA 0
#endif
#define MW_RIX_DMAC_DBGCMD 0xd04U
#define MW_RIX_DMAC_DBGINST0 0xd08U
#define MW_RIX_DMAC_DBGINST1 0xd0cU
#define MW_RIX_DMAC_STOPPED 0U
#define MW_RIX_DMAC_FAULTING_COMPLETING 14U
#define MW_RIX_DMAC_FAULTING 15U
#define MW_RIX_PL330_DMAMOV 0xbcu
#define MW_RIX_PL330_DMALP 0x20u
#define MW_RIX_PL330_DMALPEND 0x28u
#define MW_RIX_PL330_DMALD 0x04u
#define MW_RIX_PL330_DMAST 0x08u
#define MW_RIX_PL330_DMAWMB 0x13u
#define MW_RIX_PL330_DMAEND 0x00u
#define MW_RIX_PL330_DMAGO 0xa0u
#define MW_RIX_PL330_DMAKILL 0x01u
#define MW_RIX_PL330_RD_SAR 0u
#define MW_RIX_PL330_RD_CCR 1u
#define MW_RIX_PL330_RD_DAR 2u

#define GL_TEXTURE_2D 0x0de1U
#define MW_RIX_TARGET_ALIGNMENT 2048U

/*
 * Set to 1 in a debug module build to run the complete wire validator before
 * trusted ARM-app packets.  Release in-process packets originate in the linked
 * front end, while the 68k transport always takes mw_host_submit_report().
 */
#ifndef MW_TRUSTED_SUBMIT_VALIDATE
#define MW_TRUSTED_SUBMIT_VALIDATE 0
#endif


static uint32_t g_next_handle = 1U;
/* Board-relative P96 VRAM mapping for the packet-owned asynchronous present.
 * Hardware uses the fixed ARM aperture; host tests supply their card image. */
static uint8_t *g_present_vram_base;
static uint32_t g_present_vram_limit_arm;

void mw_host_set_present_vram(uint8_t *base, uint32_t limit_arm)
{
    g_present_vram_base = base;
    g_present_vram_limit_arm = limit_arm;
}

#define MW_GL_INVALID_OPERATION 0x0502U
#define MW_GL_OUT_OF_MEMORY     0x0505U

static void mw_ctx_set_error(mw_ctx *c, uint32_t error)
{
    if (c->error == 0U)
        c->error = error;
}

static uint32_t mw_palette_generation(void)
{
#if defined(MINIGL_MODULE)
    const zzm_palette_service_t *palette = zzm_rt_get_service(
        ZZM_SERVICE_PALETTE, ZZM_SERVICE_PALETTE_V3);
    return palette && palette->generation ? palette->generation() : 0U;
#else
    return sdk_palette_generation();
#endif
}

static int mw_palette_snapshot(uint32_t entries[SDK_PALETTE_ENTRIES],
                               uint32_t *generation)
{
#if defined(MINIGL_MODULE)
    const zzm_palette_service_t *palette = zzm_rt_get_service(
        ZZM_SERVICE_PALETTE, ZZM_SERVICE_PALETTE_V3);
    return palette && palette->snapshot && palette->snapshot(entries, generation);
#else
    return sdk_palette_snapshot(entries, generation);
#endif
}

static uint32_t mw_palette_get(uint32_t index)
{
#if defined(MINIGL_MODULE)
    const zzm_palette_service_t *palette = zzm_rt_get_service(
        ZZM_SERVICE_PALETTE, ZZM_SERVICE_PALETTE_V3);
    return palette && palette->lookup ? palette->lookup(index) : 0U;
#else
    return sdk_palette_get(index);
#endif
}

#if defined(__arm__) && !defined(MINIGL_HOST_TEST) && !defined(MINIGL_MODULE)
#define MW_CONTEXT_CARD_POOL 1
#else
#define MW_CONTEXT_CARD_POOL 0
#endif


int mw_rix_abort_engines(void);
static void mw_context_free(mw_ctx *c, void *memory, uint32_t *address);
/* Only this context may have recorded or submitted RasterIX work. */
static mw_ctx *g_raster_context;
static mw_ctx *g_active_contexts;
/* The one present the ring service may release its slot for before running it
 * (MW_PRESENT_SPAN_DEFER).  The request is a copy, because the slot is the
 * host's again; `source` is the buffer it shows, because a later clear or
 * draw moves `latest` to the back buffer. */
static struct {
    mw_ctx *c; /* NULL: nothing pending */
    uint32_t source;
    uint32_t bytes;
    uint64_t recorded_us;
    uint64_t polled_us;
    uint8_t request[MW_PRESENT_SPAN_MAX_BYTES];
} g_present;
/* Set while mw_host_submit_ring() runs: only its caller completes. */
static int g_present_may_defer;
static void (*g_present_done_hook)(void);
/* When the last wire present began its copy; kept while profiling. */
static uint64_t g_present_copy_us;
/* How often a pending present looks for its frame between commands, and how
 * long it may stay pending before it waits for the frame itself. */
#define MW_PRESENT_POLL_US 200U
#define MW_PRESENT_TIMEOUT_US 3000000U
static int mw_ctx_defer_present(mw_ctx *c, const uint8_t *payload, uint32_t bytes);
static void mw_ctx_present_span(mw_ctx *c, const uint8_t *payload, uint32_t bytes,
                                uint32_t source);
static void mw_rix_quarantine(mw_ctx *c);
static int mw_ctx_replace_rix_target(void *context, MiniGLRasterBuffers *replacement);
static int mw_ctx_cpu_fallback_target(void *context, const MiniGLRasterBuffers *source,
                                      MiniGLRasterBuffers *replacement);
static void mw_ctx_free_cpu_attachments(mw_ctx *c);
#if defined(MINIGL_MODULE)
static void mw_context_select_allocation_owner(const mw_ctx *c)
{
    zzm_rt_set_context(c->card_pool_owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT,
                       MINIGL_CARD_POOL_LIMIT_BYTES);
}
#else
static void mw_context_select_allocation_owner(const mw_ctx *c)
{
    (void)c;
}
#endif

/* The state header and the GPU bytes share an allocation, never a cache line.
 * A zero address marks the stock context, including wire-v9 contexts. */
static uintptr_t mw_stencil_address(const mw_ctx *c)
{
    return c->stencil != NULL ? (uintptr_t)c->stencil + MW_RIX_TARGET_ALIGNMENT : 0U;
}

#if defined(MINIGL_RASTERIX) && defined(MINIGL_MODULE)
static uint32_t mw_rix_owner_for_address(void *context, uintptr_t address)
{
    mw_ctx *c;
    unsigned int index;

    (void)context;
    for (c = g_active_contexts; c != NULL; c = c->next_active) {
        for (index = 0U; index < MW_RIX_COMMAND_BUFFERS; ++index)
            if (c->rix_command_buffer_addresses[index] == (uint32_t)address)
                return c->card_pool_owner;
        for (index = 0U; index < 3U; ++index)
            if (c->color_buffer_addresses[index] == (uint32_t)address)
                return c->card_pool_owner;
        if (c->depth_buffer_address == (uint32_t)address ||
            (c->stencil != NULL && (uint32_t)mw_stencil_address(c) == (uint32_t)address))
            return c->card_pool_owner;
    }
    return 0U;
}

static void mw_rix_quarantine_owner(void *context, uint32_t owner)
{
    mw_ctx *c;

    (void)context;
    for (c = g_active_contexts; c != NULL; c = c->next_active)
        if (c->card_pool_owner == owner) {
            mw_rix_quarantine(c);
            return;
        }
}

#endif

static void mw_ctx_unlink_active(mw_ctx *c)
{
    mw_ctx **link;

    for (link = &g_active_contexts; *link != NULL; link = &(*link)->next_active)
        if (*link == c) {
            *link = c->next_active;
            return;
        }
}

static void *mw_context_alloc(mw_ctx *c, uint32_t bytes, uint32_t *address)
{
    mw_context_select_allocation_owner(c);
#if MW_CONTEXT_CARD_POOL
    uint32_t card_address = card_pool_alloc(&card_pool, bytes, c->card_pool_owner);
    if (!card_address)
        return NULL;
    /* card_pool_alloc() returns 64 KiB pages, stronger than EF's 2 KiB
     * colour/depth alignment requirement. */
    *address = card_address;
    memset((void *)(uintptr_t)card_address, 0, bytes);
    return (void *)(uintptr_t)card_address;
#else
    uintptr_t aligned;
    void *raw;

    (void)c;
    raw = calloc(1, (size_t)bytes + MW_RIX_TARGET_ALIGNMENT - 1U + sizeof(raw));
    if (raw == NULL)
        return NULL;
    aligned = ((uintptr_t)raw + sizeof(raw) + MW_RIX_TARGET_ALIGNMENT - 1U) &
              ~(uintptr_t)(MW_RIX_TARGET_ALIGNMENT - 1U);
    ((void **)aligned)[-1] = raw;
    *address = (uint32_t)aligned;
    return (void *)aligned;
#endif
}

static void *mw_context_alloc_uninitialized(mw_ctx *c, uint32_t bytes,
                                            uint32_t *address)
{
    mw_context_select_allocation_owner(c);
#if MW_CONTEXT_CARD_POOL
    uint32_t card_address = card_pool_alloc(&card_pool, bytes, c->card_pool_owner);
    if (!card_address)
        return NULL;
    *address = card_address;
    return (void *)(uintptr_t)card_address;
#else
    uintptr_t aligned;
    void *raw;

    (void)c;
    raw = malloc((size_t)bytes + MW_RIX_TARGET_ALIGNMENT - 1U + sizeof(raw));
    if (raw == NULL)
        return NULL;
    aligned = ((uintptr_t)raw + sizeof(raw) + MW_RIX_TARGET_ALIGNMENT - 1U) &
              ~(uintptr_t)(MW_RIX_TARGET_ALIGNMENT - 1U);
    ((void **)aligned)[-1] = raw;
    *address = (uint32_t)aligned;
    return (void *)aligned;
#endif
}

#if defined(MINIGL_RASTERIX) && defined(MINIGL_MODULE)
/* RasterIX command buffers: CPU-written, read only by the device. Take them
 * from the firmware's outer non-cacheable ring window when it has room, and
 * from the ordinary heap otherwise (no window, a full one, older firmware).
 * Layout and release are mw_context_alloc()'s. */
static void *mw_context_alloc_command_ring(mw_ctx *c, uint32_t bytes,
                                           uint32_t *address)
{
    uintptr_t aligned;
    void *raw;

    mw_context_select_allocation_owner(c);
    raw = zzm_rt_memalign_attr(sizeof(void *),
                               (size_t)bytes + MW_RIX_TARGET_ALIGNMENT - 1U + sizeof(raw),
                               ZZM_MEMORY_ATTR_DEVICE_READ_RING);
    if (raw == NULL)
        return mw_context_alloc(c, bytes, address);
    memset(raw, 0, (size_t)bytes + MW_RIX_TARGET_ALIGNMENT - 1U + sizeof(raw));
    aligned = ((uintptr_t)raw + sizeof(raw) + MW_RIX_TARGET_ALIGNMENT - 1U) &
              ~(uintptr_t)(MW_RIX_TARGET_ALIGNMENT - 1U);
    ((void **)aligned)[-1] = raw;
    *address = (uint32_t)aligned;
    return (void *)aligned;
}
#else
#define mw_context_alloc_command_ring mw_context_alloc
#endif

static void mw_context_free(mw_ctx *c, void *memory, uint32_t *address)
{
    mw_context_select_allocation_owner(c);
    if (memory != NULL) {
        /* A target handed to the CPU may still hold dirty CPU-order lines:
         * drop them before the memory can be reused by RasterIX. */
        size_t dirty = minigl_raster_buffer_released(memory);

        if (dirty != 0U)
            minigl_platform_cache_invalidate(NULL, (uintptr_t)memory, dirty);
    }
#if MW_CONTEXT_CARD_POOL
    if (*address)
        (void)card_pool_free(&card_pool, *address, c->card_pool_owner);
    *address = 0;
#else
    (void)c;
    (void)address;
    if (memory != NULL)
        free(((void **)memory)[-1]);
#endif
}

/* Off-screen attachments never go to RasterIX, but their pool pages can be
 * returned to an allocation which does. Discard dirty CPU lines on release. */
static void mw_context_free_image(mw_ctx *c, void *memory, uint32_t *address, uint32_t bytes)
{
#if MW_CONTEXT_CARD_POOL || (defined(__arm__) && defined(MINIGL_MODULE))
    if (memory)
        minigl_platform_cache_invalidate(NULL, (uintptr_t)memory, bytes);
#else
    (void)bytes;
#endif
    mw_context_free(c, memory, address);
}

static uint32_t mw_renderbuffer_bytes(const mw_renderbuffer *rb)
{
    return rb->width * rb->height * (rb->depth_bits ? rb->depth_bits / 8U : 4U);
}

int mw_ctx_attach_stencil(mw_ctx *c)
{
    uint32_t address = 0U;
    uint32_t bytes;
    uintptr_t stencil;

    if (!c || c->stencil != NULL || !c->rix_enabled || !minigl_raster_stencil_supported())
        return 0;
    bytes = (c->width * c->height + MINIGL_RIX_COLOR_CACHE_LINE_BYTES - 1U) &
            ~(MINIGL_RIX_COLOR_CACHE_LINE_BYTES - 1U);
    c->stencil = mw_context_alloc_uninitialized(c, MW_RIX_TARGET_ALIGNMENT + bytes, &address);
    if (c->stencil == NULL)
        return 0;
    stencil = mw_stencil_address(c);
    if ((uint32_t)stencil == 0U || bytes - 1U > UINT32_MAX - (uint32_t)stencil) {
        mw_context_free(c, c->stencil, &address);
        c->stencil = NULL;
        return 0;
    }
    *c->stencil = (mw_stencil_state){
        .value = {
            .func = RIX_FUNC_ALWAYS, .fail = RIX_STENCIL_KEEP,
            .zfail = RIX_STENCIL_KEEP, .zpass = RIX_STENCIL_KEEP,
            .read_mask = RIX_STENCIL_VALUE_MASK, .write_mask = RIX_STENCIL_VALUE_MASK
        },
        .read_mask = UINT32_MAX, .write_mask = UINT32_MAX
    };
    memset((void *)stencil, 0, bytes);
    minigl_platform_cache_clean(NULL, stencil, bytes);
    minigl_platform_barrier(NULL);
    return 1;
}


static uint32_t mw_color_from_floats(float r, float g, float b, float a)
{
    uint8_t ur = (uint8_t)(r < 0.0f ? 0.0f : r > 1.0f ? 255.0f : r * 255.0f);
    uint8_t ug = (uint8_t)(g < 0.0f ? 0.0f : g > 1.0f ? 255.0f : g * 255.0f);
    uint8_t ub = (uint8_t)(b < 0.0f ? 0.0f : b > 1.0f ? 255.0f : b * 255.0f);
    uint8_t ua = (uint8_t)(a < 0.0f ? 0.0f : a > 1.0f ? 255.0f : a * 255.0f);
    return ((uint32_t)ur << 24) | ((uint32_t)ug << 16) | ((uint32_t)ub << 8) | (uint32_t)ua;
}

static uint8_t g_dummy_vertices[256];
static uint8_t g_dummy_staging[256];
static uint8_t g_dummy_texture[1];
/* Core 1 builds one CLUT table at a time; staging prevents a rejected
 * palette generation from replacing a context's last known-good table. */
static uint8_t g_presented_clut_staging[32U * 32U * 32U];


static int mw_ctx_grow_texture_pool(void *context, uint32_t minimum_bytes,
                                    uint32_t used_bytes, uint8_t **pool,
                                    uint32_t *pool_bytes)
{
    mw_ctx *c = (mw_ctx *)context;
    uint32_t new_bytes = c->texture_pool == g_dummy_texture ?
                         0U : c->texture_pool_bytes;
    uint32_t new_address = 0U;
    uint8_t *new_pool;

    if (minimum_bytes > MINIGL_TEXTURE_CPU_ARENA_MAX_BYTES)
        return 0;
    if (new_bytes == 0U)
        new_bytes = MINIGL_TEXTURE_CPU_ARENA_INITIAL_BYTES;
    while (new_bytes < minimum_bytes) {
        if (new_bytes > MINIGL_TEXTURE_CPU_ARENA_MAX_BYTES -
                        MINIGL_TEXTURE_ARENA_GROW_BYTES) {
            new_bytes = MINIGL_TEXTURE_CPU_ARENA_MAX_BYTES;
            break;
        }
        new_bytes += MINIGL_TEXTURE_ARENA_GROW_BYTES;
    }
    new_pool = (uint8_t *)mw_context_alloc_uninitialized(c, new_bytes,
                                                          &new_address);
    if (!new_pool)
        return 0;
    if (c->texture_pool != g_dummy_texture) {
        memcpy(new_pool, c->texture_pool, used_bytes);
        mw_context_free(c, c->texture_pool, &c->texture_pool_address);
    }
    c->texture_pool = new_pool;
    c->texture_pool_address = new_address;
    c->texture_pool_bytes = new_bytes;
    *pool = new_pool;
    *pool_bytes = new_bytes;
    return 1;
}

#if defined(MINIGL_RASTERIX) && defined(__arm__) && !defined(MINIGL_HOST_TEST) && !defined(MINIGL_MODULE)

static uint32_t mw_rix_csr_read(void *context, uint32_t offset)
{
    (void)context;
    return Xil_In32(MINIGL_RIX_CSR_BASE + offset);
}

static void mw_rix_csr_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    Xil_Out32(MINIGL_RIX_CSR_BASE + offset, value);
}

static uint32_t mw_rix_fifo_read(void *context, uint32_t offset)
{
    (void)context;
    return Xil_In32(MINIGL_RIX_FIFO_BASE + offset);
}

static void mw_rix_fifo_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    Xil_Out32(MINIGL_RIX_FIFO_BASE + offset, value);
}

static void mw_rix_fifo_write_words(void *context, const uint32_t *words,
                                    uint32_t count)
{
    volatile uint32_t *const data = (volatile uint32_t *)(uintptr_t)
        (MINIGL_RIX_FIFO_BASE + RIX_DRV_FIFO_TDFD);
    uint32_t index = 0U;

    (void)context;
    while (index + 4U <= count) {
        data[0] = words[index];
        data[0] = words[index + 1U];
        data[0] = words[index + 2U];
        data[0] = words[index + 3U];
        index += 4U;
    }
    while (index < count)
        data[0] = words[index++];
}

static void mw_rix_fifo_drain(void *context)
{
    (void)context;
    __asm__ volatile("dsb sy" ::: "memory");
}

#if MINIGL_RIX_DMA
/* Core1 owns this program.  Commands are cache-cleaned by rix_drv.  Each
 * 16-word source burst is stored as one 16-beat INCR burst into the FIFO's
 * AXI4 data window; the backend's start-up self-test must pass before any
 * packet uses it. */
static uint8_t mw_rix_dma_program[256] __attribute__((aligned(64)));

static void mw_rix_dma_barrier(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static unsigned mw_rix_dma_word(uint8_t *program, unsigned offset, uint32_t value)
{
    program[offset++] = (uint8_t)value;
    program[offset++] = (uint8_t)(value >> 8U);
    program[offset++] = (uint8_t)(value >> 16U);
    program[offset++] = (uint8_t)(value >> 24U);
    return offset;
}

/* PL330 CCR (DDI0424 3.3.14): incrementing 4-byte source and destination
 * beats, `words`-beat bursts on both sides. */
static uint32_t mw_rix_dma_ccr(uint32_t words)
{
    return 1U | (2U << 1U) | ((words - 1U) << 4U) |
           (1U << 14U) | (2U << 15U) | ((words - 1U) << 18U);
}

static int mw_rix_dma_stream(void *context, uintptr_t source, uint32_t words,
                             uint32_t burst_words)
{
    uint8_t *program = mw_rix_dma_program;
    uint32_t blocks = words / 16U, tail = words % 16U, attempt;
    unsigned offset = 0U, body, loop;

    (void)context;
    if (source == 0U || words == 0U || words > RIX_DRV_FIFO_MAX_PACKET_WORDS ||
        burst_words != 16U)
        return 0;
    program[offset++] = MW_RIX_PL330_DMAMOV; program[offset++] = MW_RIX_PL330_RD_SAR;
    offset = mw_rix_dma_word(program, offset, (uint32_t)source);
    /* DAR increments through each burst, so it is reloaded before every
     * DMAST: the FIFO decodes TDFD only at the data window base. */
    if (blocks != 0U) {
        program[offset++] = MW_RIX_PL330_DMAMOV; program[offset++] = MW_RIX_PL330_RD_CCR;
        offset = mw_rix_dma_word(program, offset, mw_rix_dma_ccr(16U));
        program[offset++] = MW_RIX_PL330_DMALP; program[offset++] = (uint8_t)(blocks - 1U);
        body = offset; program[offset++] = MW_RIX_PL330_DMALD;
        program[offset++] = MW_RIX_PL330_DMAMOV; program[offset++] = MW_RIX_PL330_RD_DAR;
        offset = mw_rix_dma_word(program, offset, MINIGL_RIX_FIFO_BASE + RIX_DRV_FIFO_TDFD);
        program[offset++] = MW_RIX_PL330_DMAST;
        loop = offset; program[offset++] = MW_RIX_PL330_DMALPEND | 0x10U;
        program[offset++] = (uint8_t)(loop - body);
    }
    if (tail != 0U) {
        program[offset++] = MW_RIX_PL330_DMAMOV; program[offset++] = MW_RIX_PL330_RD_CCR;
        offset = mw_rix_dma_word(program, offset, mw_rix_dma_ccr(tail));
        program[offset++] = MW_RIX_PL330_DMALD;
        program[offset++] = MW_RIX_PL330_DMAMOV; program[offset++] = MW_RIX_PL330_RD_DAR;
        offset = mw_rix_dma_word(program, offset, MINIGL_RIX_FIFO_BASE + RIX_DRV_FIFO_TDFD);
        program[offset++] = MW_RIX_PL330_DMAST;
    }
    program[offset++] = MW_RIX_PL330_DMAWMB; program[offset++] = MW_RIX_PL330_DMAEND;
    if (offset > sizeof(mw_rix_dma_program))
        return 0;
    minigl_platform_cache_clean(NULL, (uintptr_t)program,
                                sizeof(mw_rix_dma_program));
    mw_rix_dma_barrier();
    for (attempt = 0U; attempt < 100000U; ++attempt)
        if ((Xil_In32(MINIGL_RIX_DMAC_BASE + MINIGL_RIX_DMAC_DBGSTATUS) & 1U) == 0U)
            break;
    if (attempt == 100000U)
        return 0;
    Xil_Out32(MINIGL_RIX_DMAC_BASE + MW_RIX_DMAC_DBGINST0,
              (MW_RIX_PL330_DMAGO << 16U) | (MINIGL_RIX_DMAC_CHANNEL << 24U));
    Xil_Out32(MINIGL_RIX_DMAC_BASE + MW_RIX_DMAC_DBGINST1, (uint32_t)(uintptr_t)program);
    mw_rix_dma_barrier();
    Xil_Out32(MINIGL_RIX_DMAC_BASE + MW_RIX_DMAC_DBGCMD, 0U);
    mw_rix_dma_barrier();
    /* Until the manager has executed DMAGO the channel still reads Stopped
     * from its previous run, so wait for the debug interface to go idle
     * before treating Stopped as completion. */
    for (attempt = 0U; attempt < 100000U; ++attempt)
        if ((Xil_In32(MINIGL_RIX_DMAC_BASE + MINIGL_RIX_DMAC_DBGSTATUS) & 1U) == 0U)
            break;
    if (attempt == 100000U)
        goto kill;
    for (attempt = 0U; attempt < 1000000U; ++attempt) {
        uint32_t state = Xil_In32(MINIGL_RIX_DMAC_BASE +
                                  MINIGL_RIX_DMAC_CSR(MINIGL_RIX_DMAC_CHANNEL)) & 15U;
        /* DMAWMB precedes DMAEND, so Stopped means every store has its write
         * response.  SAR proves every load was issued. */
        if (state == MW_RIX_DMAC_STOPPED)
            return Xil_In32(MINIGL_RIX_DMAC_BASE +
                            MINIGL_RIX_DMAC_SAR(MINIGL_RIX_DMAC_CHANNEL)) ==
                   (uint32_t)source + words * sizeof(uint32_t);
        if (state == MW_RIX_DMAC_FAULTING_COMPLETING || state == MW_RIX_DMAC_FAULTING)
            break;
    }
kill:
    Xil_Out32(MINIGL_RIX_DMAC_BASE + MW_RIX_DMAC_DBGINST0,
              (MW_RIX_PL330_DMAKILL << 16U) | (MINIGL_RIX_DMAC_CHANNEL << 8U) | 1U);
    Xil_Out32(MINIGL_RIX_DMAC_BASE + MW_RIX_DMAC_DBGINST1, 0U);
    Xil_Out32(MINIGL_RIX_DMAC_BASE + MW_RIX_DMAC_DBGCMD, 0U);
    return 0;
}
#endif

static void mw_rix_cache_clean(void *context, uintptr_t address, size_t bytes)
{
    minigl_platform_cache_clean(context, address, bytes);
}

static void mw_rix_cache_invalidate(void *context, uintptr_t address, size_t bytes)
{
    minigl_platform_cache_invalidate(context, address, bytes);
}

static void mw_rix_publish_fence(void *context, uintptr_t address,
                                 uint32_t sequence)
{
    (void)context;
    minigl_platform_publish_fence((uint32_t)address, sequence);
}

static int mw_ctx_grow_rix_texture_pool(void *context, size_t minimum_bytes,
                                        uint8_t **memory, uintptr_t *address,
                                        size_t *bytes)
{
    mw_ctx *c = (mw_ctx *)context;
    uint32_t new_bytes = c->rix_texture_pool_bytes;
    uint32_t new_address = 0U;
    uint8_t *new_pool;

    if (minimum_bytes > MINIGL_RIX_TEXTURE_POOL_MAX_BYTES)
        return 0;
    if (new_bytes == 0U)
        new_bytes = MINIGL_RIX_TEXTURE_POOL_INITIAL_BYTES;
    while (new_bytes < minimum_bytes) {
        if (new_bytes > MINIGL_RIX_TEXTURE_POOL_MAX_BYTES -
                        MINIGL_TEXTURE_ARENA_GROW_BYTES) {
            new_bytes = MINIGL_RIX_TEXTURE_POOL_MAX_BYTES;
            break;
        }
        new_bytes += MINIGL_TEXTURE_ARENA_GROW_BYTES;
    }
    new_pool = (uint8_t *)mw_context_alloc_uninitialized(c, new_bytes,
                                                          &new_address);
    if (!new_pool)
        return 0;
    if (c->rix_texture_pool) {
        memcpy(new_pool, c->rix_texture_pool, c->rix_texture_pool_bytes);
        mw_rix_cache_clean(NULL, (uintptr_t)new_pool,
                           c->rix_texture_pool_bytes);
        mw_context_free(c, c->rix_texture_pool, &c->rix_texture_pool_address);
    }
    c->rix_texture_pool = new_pool;
    c->rix_texture_pool_address = new_address;
    c->rix_texture_pool_bytes = new_bytes;
    *memory = new_pool;
    *address = new_address;
    *bytes = new_bytes;
    return 1;
}

static void mw_ctx_release_rix(mw_ctx *c)
{
    unsigned index;

    for (index = 0U; index < MINIGL_RIX_COMMAND_BUFFERS; ++index) {
        if (c->rix_command_buffers[index]) {
            mw_context_free(c, c->rix_command_buffers[index],
                            &c->rix_command_buffer_addresses[index]);
            c->rix_command_buffers[index] = NULL;
        }
    }
    if (c->rix_white_texture) {
        mw_context_free(c, c->rix_white_texture, &c->rix_white_texture_address);
        c->rix_white_texture = NULL;
    }
    if (c->rix_texture_pool) {
        mw_context_free(c, c->rix_texture_pool, &c->rix_texture_pool_address);
        c->rix_texture_pool = NULL;
        c->rix_texture_pool_bytes = 0U;
    }
    c->rix_enabled = 0U;
}

static int mw_ctx_configure_rix(mw_ctx *c)
{
    MiniGLRixPlatform platform;
    unsigned index;

    memset(&platform, 0, sizeof(platform));
    platform.context = c;
    platform.csr_read = mw_rix_csr_read;
    platform.csr_write = mw_rix_csr_write;
    platform.fifo_read = mw_rix_fifo_read;
    platform.fifo_write = mw_rix_fifo_write;
    /* GP1's RasterIX section is strongly ordered in the BSP table.  The FIFO
     * accepts posted Device writes; map it Device-bufferable and pair every
     * packet commit with a DSB in the driver.  The 1 MiB section covers the
     * register window and the TDFD data window above it. */
    Xil_SetTlbAttributes((INTPTR)MINIGL_RIX_FIFO_BASE, DEVICE_MEMORY);
    platform.fifo_write_words = mw_rix_fifo_write_words;
    platform.fifo_drain = mw_rix_fifo_drain;
#if MINIGL_RIX_DMA
    /* Native PL330 submission is synchronous; leave the async callbacks
     * unset so rix_drv uses the completed dma_stream path. */
    platform.dma_stream = mw_rix_dma_stream;
#endif
    platform.submit_mode = RIX_DRV_SUBMIT_MEMFETCH;
    platform.cache_clean = mw_rix_cache_clean;
    platform.cache_invalidate = mw_rix_cache_invalidate;
    /* This probe reads only the versioned CSR identity pair. No RIX address is
     * touched by standard firmware because this whole path is build-time opt-in. */
    if (!minigl_rix_backend_probe_platform(&platform)) {
        minigl_raster_set_rix_platform(NULL);
        return 1;
    }
    for (index = 0U; index < MINIGL_RIX_SYNC_COMMAND_BUFFERS; ++index) {
        c->rix_command_buffers[index] = (uint8_t *)mw_context_alloc_command_ring(
            c, MINIGL_RIX_COMMAND_BYTES, &c->rix_command_buffer_addresses[index]);
        if (!c->rix_command_buffers[index])
            goto unavailable;
        platform.command_buffer[index] = c->rix_command_buffers[index];
        platform.command_address[index] = c->rix_command_buffer_addresses[index];
    }
    c->rix_white_texture = (uint8_t *)mw_context_alloc(
        c, MINIGL_RIX_WHITE_TEXTURE_BYTES, &c->rix_white_texture_address);
    if (!c->rix_white_texture)
        goto unavailable;
    platform.command_capacity = MINIGL_RIX_COMMAND_BYTES;
    platform.white_texture = c->rix_white_texture;
    platform.white_texture_address = c->rix_white_texture_address;
    platform.white_texture_bytes = MINIGL_RIX_WHITE_TEXTURE_BYTES;
    platform.texture_memory = NULL;
    platform.texture_address = 0U;
    platform.texture_bytes = 0U;
    platform.grow_texture_pool = mw_ctx_grow_rix_texture_pool;
    minigl_raster_set_rix_platform(&platform);
    c->rix_enabled = 1U;
    return 1;

unavailable:
    mw_ctx_release_rix(c);
    minigl_raster_set_rix_platform(NULL);
    return 1;
}
#elif defined(MINIGL_RASTERIX) && defined(MINIGL_MODULE)
static uint32_t mw_rix_csr_read(void *context, uint32_t offset)
{
    return minigl_platform_csr_read(context, offset);
}

static void mw_rix_csr_write(void *context, uint32_t offset, uint32_t value)
{
    minigl_platform_csr_write(context, offset, value);
}

static uint32_t mw_rix_fifo_read(void *context, uint32_t offset)
{
    return minigl_platform_fifo_read(context, offset);
}

static void mw_rix_fifo_write(void *context, uint32_t offset, uint32_t value)
{
    minigl_platform_fifo_write(context, offset, value);
}

static void mw_rix_fifo_write_words(void *context, const uint32_t *words,
                                    uint32_t count)
{
    minigl_platform_fifo_write_words(context, words, count);
}

static void mw_rix_fifo_drain(void *context)
{
    minigl_platform_barrier(context);
}

static int mw_rix_dma_stream(void *context, uintptr_t source, uint32_t words,
                             uint32_t burst_words)
{
    return minigl_platform_dma_stream(context, source, words, burst_words);
}

static int mw_rix_dma_start_async(void *context, uintptr_t source, uint32_t words,
                                  uint32_t burst_words)
{
    return minigl_platform_dma_start_async(context, source, words, burst_words);
}

static int mw_rix_dma_retire(void *context)
{
    return minigl_platform_dma_retire(context);
}
static int mw_rix_dma_complete(void *context)
{
    return minigl_platform_dma_complete(context);
}

static int mw_rix_dma_start_nonblocking(void *context, uintptr_t source,
                                        uint32_t words, uint32_t burst_words)
{
    return minigl_platform_dma_start_nonblocking(context, source, words, burst_words);
}

static int mw_rix_dma_ready(void *context)
{
    return minigl_platform_dma_ready(context);
}

static int mw_rix_dma_abort(void *context)
{
    return minigl_platform_dma_abort(context);
}
#if MINIGL_MODULE
extern void zzm_module_yield_wait(void);
static void mw_rix_yield_wait(void *context)
{
    (void)context;
    zzm_module_yield_wait();
}

extern int zzm_module_can_park(void);
static int mw_rix_can_park(void *context)
{
    (void)context;
    return zzm_module_can_park();
}
#endif

static void mw_rix_cache_clean(void *context, uintptr_t address, size_t bytes)
{
    minigl_platform_cache_clean(context, address, bytes);
}

static void mw_rix_cache_invalidate(void *context, uintptr_t address,
                                    size_t bytes)
{
    minigl_platform_cache_invalidate(context, address, bytes);
}
static void mw_rix_publish_fence(void *context, uintptr_t address,
                                 uint32_t sequence)
{
    (void)context;
    minigl_platform_publish_fence((uint32_t)address, sequence);
}

static int mw_ctx_grow_rix_texture_pool(void *context, size_t minimum_bytes,
                                        uint8_t **memory, uintptr_t *address,
                                        size_t *bytes)
{
    mw_ctx *c = (mw_ctx *)context;
    uint32_t new_bytes = c->rix_texture_pool_bytes;
    uint32_t new_address = 0U;
    uint8_t *new_pool;

    if (minimum_bytes > MINIGL_RIX_TEXTURE_POOL_MAX_BYTES)
        return 0;
    if (new_bytes == 0U)
        new_bytes = MINIGL_RIX_TEXTURE_POOL_INITIAL_BYTES;
    while (new_bytes < minimum_bytes) {
        if (new_bytes > MINIGL_RIX_TEXTURE_POOL_MAX_BYTES -
                        MINIGL_TEXTURE_ARENA_GROW_BYTES) {
            new_bytes = MINIGL_RIX_TEXTURE_POOL_MAX_BYTES;
            break;
        }
        new_bytes += MINIGL_TEXTURE_ARENA_GROW_BYTES;
    }
    new_pool = (uint8_t *)mw_context_alloc_uninitialized(c, new_bytes,
                                                          &new_address);
    if (!new_pool)
        return 0;
    if (c->rix_texture_pool) {
        memcpy(new_pool, c->rix_texture_pool, c->rix_texture_pool_bytes);
        mw_rix_cache_clean(NULL, (uintptr_t)new_pool,
                           c->rix_texture_pool_bytes);
        mw_context_free(c, c->rix_texture_pool, &c->rix_texture_pool_address);
    }
    c->rix_texture_pool = new_pool;
    c->rix_texture_pool_address = new_address;
    c->rix_texture_pool_bytes = new_bytes;
    *memory = new_pool;
    *address = new_address;
    *bytes = new_bytes;
    return 1;
}

static void mw_ctx_release_rix(mw_ctx *c)
{
    unsigned index;

    for (index = 0U; index < MINIGL_RIX_COMMAND_BUFFERS; ++index) {
        if (c->rix_command_buffers[index]) {
            mw_context_free(c, c->rix_command_buffers[index],
                            &c->rix_command_buffer_addresses[index]);
            c->rix_command_buffers[index] = NULL;
        }
    }
    if (c->rix_white_texture) {
        mw_context_free(c, c->rix_white_texture, &c->rix_white_texture_address);
        c->rix_white_texture = NULL;
    }
    if (c->rix_texture_pool) {
        mw_context_free(c, c->rix_texture_pool, &c->rix_texture_pool_address);
        c->rix_texture_pool = NULL;
        c->rix_texture_pool_bytes = 0U;
    }
    c->rix_enabled = 0U;
}

static int mw_ctx_configure_rix(mw_ctx *c)
{
    MiniGLRixPlatform platform;
    unsigned index;

    if (!minigl_platform_has_rasterix())
        return 1;
    memset(&platform, 0, sizeof(platform));
    platform.context = c;
    platform.csr_read = mw_rix_csr_read;
    platform.csr_write = mw_rix_csr_write;
    platform.fifo_read = mw_rix_fifo_read;
    platform.fifo_write = mw_rix_fifo_write;
    platform.fifo_write_words = mw_rix_fifo_write_words;
    platform.fifo_drain = mw_rix_fifo_drain;
    platform.dma_stream = mw_rix_dma_stream;
    platform.dma_start_async = mw_rix_dma_start_async;
    platform.dma_retire = mw_rix_dma_retire;
    /* A reset or forced stop released the DMAC channel; claim it back here,
     * where a failure only leaves this context on the FIFO-only path. */
    (void)minigl_platform_dma_claim();
    if (minigl_platform_dma_ready(NULL)) {
        platform.dma_complete = mw_rix_dma_complete;
        platform.dma_start_nonblocking = mw_rix_dma_start_nonblocking;
        platform.dma_ready = mw_rix_dma_ready;
        platform.dma_abort = mw_rix_dma_abort;
    }
#if MINIGL_MODULE
    platform.can_park = mw_rix_can_park;
    platform.yield_wait = mw_rix_yield_wait;
#endif
    platform.async_feed = c->rix_async != 0U;
    platform.owner_generation = c->handle;
    platform.command_buffer_count = platform.async_feed ? MINIGL_RIX_COMMAND_BUFFERS :
                                    MINIGL_RIX_SYNC_COMMAND_BUFFERS;
    platform.submit_mode = c->rix_submit_mode;
    platform.cache_clean = mw_rix_cache_clean;
    platform.cache_invalidate = mw_rix_cache_invalidate;
    platform.publish_fence = mw_rix_publish_fence;
    platform.owner_for_address = mw_rix_owner_for_address;
    platform.quarantine_owner = mw_rix_quarantine_owner;
    if (!minigl_rix_backend_probe_platform(&platform)) {
        minigl_raster_set_rix_platform(NULL);
        return 1;
    }
    for (index = 0U; index < platform.command_buffer_count; ++index) {
        c->rix_command_buffers[index] = (uint8_t *)mw_context_alloc_command_ring(
            c, MINIGL_RIX_COMMAND_BYTES, &c->rix_command_buffer_addresses[index]);
        if (!c->rix_command_buffers[index])
            goto unavailable;
        platform.command_buffer[index] = c->rix_command_buffers[index];
        platform.command_address[index] = c->rix_command_buffer_addresses[index];
    }
    c->rix_white_texture = (uint8_t *)mw_context_alloc(
        c, MINIGL_RIX_WHITE_TEXTURE_BYTES, &c->rix_white_texture_address);
    if (!c->rix_white_texture)
        goto unavailable;
    platform.command_capacity = MINIGL_RIX_COMMAND_BYTES;
    platform.white_texture = c->rix_white_texture;
    platform.white_texture_address = c->rix_white_texture_address;
    platform.white_texture_bytes = MINIGL_RIX_WHITE_TEXTURE_BYTES;
    platform.grow_texture_pool = mw_ctx_grow_rix_texture_pool;
    minigl_raster_set_rix_platform(&platform);
    c->rix_enabled = 1U;
    return 1;

unavailable:
    mw_ctx_release_rix(c);
    minigl_raster_set_rix_platform(NULL);
    return 1;
}
#else
static void mw_ctx_release_rix(mw_ctx *c)
{
    (void)c;
}

static int mw_ctx_configure_rix(mw_ctx *c)
{
    (void)c;
    return 1;
}
#endif


/* Wall-time bound for committed RasterIX lists to reach their fences during
 * a forced stop.  A healthy engine finishes a 64 KiB list far sooner; past
 * this the GPU is treated as wedged. */
#define MW_RIX_ABORT_DRAIN_US 100000U
#define MW_RIX_ABORT_DRAIN_STEPS 10000000U
static uint32_t g_rix_quarantines;

static int mw_rix_drain_committed(void)
{
    uint64_t started = minigl_platform_time_us();
    uint32_t step;

    for (step = 0U; step < MW_RIX_ABORT_DRAIN_STEPS; ++step) {
        int result = minigl_raster_abort_feed();

        if (result == RIX_DRV_FEED_DONE)
            return 1;
        if (result == RIX_DRV_FEED_ERROR ||
            minigl_platform_time_us() - started >= MW_RIX_ABORT_DRAIN_US)
            return 0;
    }
    return 0;
}


/* RasterIX may still read this context's command lists or write its targets:
 * their card-pool blocks are permanently retained. */
static void mw_rix_quarantine(mw_ctx *c)
{
    if (c == NULL || c->rix_memory_quarantined)
        return;
    c->rix_memory_quarantined = 1U;
    ++g_rix_quarantines;
#if defined(MINIGL_MODULE)
    zzm_rt_quarantine_owner(c->card_pool_owner);
#elif MW_CONTEXT_CARD_POOL
    card_pool_quarantine_owner(&card_pool, c->card_pool_owner);
#endif
    minigl_platform_logf("[ZZM] RasterIX did not finish; quarantining owner %08lx\r\n",
                         (unsigned long)c->card_pool_owner);
}

uint32_t mw_rix_quarantine_count(void)
{
    return g_rix_quarantines;
}

int mw_rix_abort_engines(void)
{
    int finished;
    int stopped = 1;

    mw_host_present_drop();
    finished = mw_rix_drain_committed();

#if defined(MINIGL_RASTERIX) && defined(__arm__) && !defined(MINIGL_HOST_TEST) && !defined(MINIGL_MODULE)
#if MINIGL_RIX_DMA
    /* One debug instruction. Do not poll: core 0 must not wait on the DMAC. */
    Xil_Out32(MINIGL_RIX_DMAC_BASE + MW_RIX_DMAC_DBGINST0,
              (MW_RIX_PL330_DMAKILL << 16U) | (MINIGL_RIX_DMAC_CHANNEL << 8U) | 1U);
    Xil_Out32(MINIGL_RIX_DMAC_BASE + MW_RIX_DMAC_DBGINST1, 0U);
    Xil_Out32(MINIGL_RIX_DMAC_BASE + MW_RIX_DMAC_DBGCMD, 0U);
    __asm__ volatile("dsb sy" ::: "memory");
#endif
    Xil_Out32(MINIGL_RIX_CSR_BASE + RIX_DRV_CSR_CONTROL, 0U);
    Xil_Out32(MINIGL_RIX_FIFO_BASE + RIX_DRV_FIFO_TDFR, RIX_DRV_FIFO_RESET_KEY);
    __asm__ volatile("dsb sy" ::: "memory");
    Xil_Out32(MINIGL_RIX_CSR_BASE + RIX_DRV_CSR_CONTROL, RIX_DRV_CONTROL_SOFT_RESET);
    __asm__ volatile("dsb sy" ::: "memory");
#elif defined(MINIGL_RASTERIX) && defined(MINIGL_MODULE)
    stopped = minigl_platform_abort_graphics();
#endif
    if (!finished) {
        minigl_raster_quarantine_outstanding();
        mw_rix_quarantine(g_raster_context);
    }
    if (!stopped)
        return 0;
    minigl_raster_abandon();
    return 1;
}

static inline void mw_ctx_update_latest(mw_ctx *c)
{
    if (c->framebuffer.color) {
        if (c->framebuffer.kind == 1U &&
            (c->state.color_mask[0] || c->state.color_mask[1] ||
             c->state.color_mask[2] || c->state.color_mask[3]))
            c->framebuffer.dirty = 1U;
        return;
    }
    if (c->state.draw_buffer == 0) return; /* GL_NONE */
    int front = (c->state.draw_buffer == 0x404 || c->state.draw_buffer == 0x400);
    c->state.target.latest = front ? c->state.target.front : c->state.target.back;
}

static uint32_t mw_active_color_index(const mw_ctx *c);

static int mw_ctx_owns_current_target(const mw_ctx *c)
{
    const uint32_t *target;
    uint32_t index;

    if (!c)
        return 0;
    target = minigl_raster_color_buffer();
    if (target == NULL)
        return 0;
    if (target == c->framebuffer.color)
        return 1;
    for (index = 0U; index < 3U; ++index) {
        if (target == c->color_buffers[index] ||
            target == (const uint32_t *)(const void *)c->direct_color_buffers[index])
            return 1;
    }
    return 0;
}

#if MW_LAZY_TARGET
/* A deferred mailbox frame may already belong to the display. Release it
 * while its owner is current, before any finish can convert it in place. */
static void mw_ctx_release_deferred_raster(mw_ctx *previous)
{
    if (!previous->target_deferred)
        return;
    if (previous->present_flush != NULL)
        previous->present_flush(previous);
    if (mw_ctx_owns_current_target(previous))
        minigl_raster_target_rotate();
}
#endif

/* A wire completion fence only retires the packet. Finish the outgoing
 * command list and its device fences here, without expanding RGB565 or Z16
 * on ordinary switches. A new platform probe can reset the engine, so
 * first return an existing private target to CPU order in that case. */
static int mw_ctx_activate(mw_ctx *c, int creating)
{
    mw_ctx *previous;

    if (g_raster_context == c)
        return 1;
    /* A pending present is another context's: run it while that one still
     * holds the rasterizer. */
    mw_host_present_force(MW_PRESENT_FORCED_BY_CONTEXT);
    previous = g_raster_context;
    if (previous) {
        int ok = 1;

        mw_context_select_allocation_owner(previous);
#if MW_LAZY_TARGET
        mw_ctx_release_deferred_raster(previous);
#endif
        if (creating && mw_ctx_owns_current_target(previous) &&
            !previous->color_direct[mw_active_color_index(previous)])
            ok = minigl_raster_finish();
        if (!ok || !minigl_raster_retire_submitted()) {
            previous->present_lost = 1U;
            if (!mw_rix_abort_engines()) {
                mw_context_select_allocation_owner(c);
                return 0;
            }
        }
    }
    mw_context_select_allocation_owner(c);
    if (!minigl_raster_select_context(c->raster))
        return 0;
    g_raster_context = c;
    minigl_raster_set_texture_grow_handler(mw_ctx_grow_texture_pool, c);
    minigl_raster_set_fail_stop_target_handler(mw_ctx_replace_rix_target, c);
    minigl_raster_set_cpu_fallback_target_handler(mw_ctx_cpu_fallback_target, c);
    return 1;
}

static int mw_ctx_bind_buffers(mw_ctx *c)
{
    MiniGLRasterBuffers buffers;
    uint32_t index;
    int draw_front;
    const mw_framebuffer *fb = &c->framebuffer;

    if (c->present_lost || c->rix_memory_quarantined || !mw_ctx_activate(c, 0))
        return 0;
    memset(&buffers, 0, sizeof(buffers));
    draw_front = (c->state.draw_buffer == 0x404 || c->state.draw_buffer == 0x400) &&
                 c->state.target.buffer_count > 1U;
    index = draw_front ? c->state.target.front : c->state.target.back;
    if (fb->color) {
        buffers.color = fb->color;
        buffers.color_bytes = fb->width * fb->height * sizeof(*buffers.color);
        if (fb->color_format) {
            buffers.color_format = fb->color_format;
            buffers.convert_color = mw_texmgr_render_texel;
        }
        if (fb->depth) {
            buffers.depth = fb->depth->data;
            buffers.depth_bytes = fb->width * fb->height * (fb->depth->depth_bits / 8U);
        }
        buffers.width = (uint16_t)fb->width;
        buffers.height = (uint16_t)fb->height;
        buffers.cpu_only = 1U;
    } else {
        buffers.color = c->color_direct[index] ?
            (uint32_t *)(void *)c->direct_color_buffers[index] : c->color_buffers[index];
        buffers.color_bytes = c->width * c->height *
            (c->color_direct[index] ? 2U : sizeof(*buffers.color));
        buffers.mailbox_color = c->color_direct[index] && c->direct_color_buffers[2] != NULL;
        buffers.depth = c->depth_buffer;
        buffers.depth_bytes = c->width * c->height * 4U;
        if (c->stencil != NULL) {
            buffers.stencil_address = (uint32_t)mw_stencil_address(c);
            buffers.stencil_bytes = c->width * c->height;
        }
        buffers.stencil8 = c->cpu_stencil;
        buffers.width = (uint16_t)c->width;
        buffers.height = (uint16_t)c->height;
    }
    buffers.vertices = g_dummy_vertices;
    buffers.vertices_bytes = sizeof(g_dummy_vertices);
    buffers.texture_staging = g_dummy_staging;
    buffers.texture_staging_bytes = sizeof(g_dummy_staging);
    buffers.texture_pool = c->texture_pool;
    buffers.texture_pool_bytes = c->texture_pool_bytes;
    if (!minigl_raster_configure_buffers(&buffers))
        return 0;
    if (!minigl_raster_set_color_byte_swap(!fb->color && c->direct_color_be && c->color_direct[index]))
        return 0;
    if (!fb->color && c->color_direct[index])
        minigl_raster_target_discard(1);
    return 1;
}

#if MW_LAZY_TARGET
/* Finish a swap that returned without its next target.  Same selector wait
 * (present_select_resume: drain/present loop, stop request, 3 s watchdog) and
 * the same rotate/rebind tail as the eager swap, in the same order. */
int mw_ctx_ensure_target(mw_ctx *c)
{
    uint32_t outgoing;
    uint32_t next;

    if (c == NULL || !c->target_deferred)
        return 1;
    outgoing = c->deferred_outgoing;
    if (c->present_lost || c->present_select_resume == NULL) {
        c->target_deferred = 0U;
        goto lost;
    }
    if (!mw_ctx_rebind_deferred(c)) {
        c->target_deferred = 0U;
        goto lost;
    }
    next = c->present_select_resume(c, outgoing);
    c->target_deferred = 0U;
    if (next >= c->state.target.buffer_count)
        goto lost;
    c->state.target.back = next;
    /* A second context may hold the rasterizer already (it released this
     * one's target on taking it); only release what is still ours. */
    if (mw_ctx_owns_current_target(c))
        minigl_raster_target_rotate();
    if (!mw_ctx_bind_buffers(c))
        goto lost;
    c->color_rgb565[outgoing] = 1U;
    minigl_raster_target_discard(c->color_rgb565[c->state.target.back] != 0U);
    minigl_raster_frame_boundary();
    return 1;

lost:
    mw_ctx_target_lost(c);
    return 0;
}

int mw_ctx_rebind_deferred(mw_ctx *c)
{
    if (c == NULL || !c->target_deferred ||
        (mw_ctx_owns_current_target(c) && g_raster_context == c))
        return 1;
    return mw_ctx_bind_buffers(c);
}

void mw_ctx_target_lost(mw_ctx *c)
{
    if (c == NULL)
        return;
    c->target_deferred = 0U;
    c->present_lost = 1U;
    mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
}

/* Commands that never read or write the colour/depth target nor rebind the
 * rasterizer: host-side state, texture residency, and the finish/flush drain.
 * They may run while a swap is deferred.  Everything else, including every
 * opcode not listed, acquires the target first. */
static int mw_cmd_keeps_target_deferred(const mw_command *cmd)
{
    switch (cmd->opcode) {
    case MW_STATE:
        return cmd->bytes >= 4U && mw_be32(cmd->payload) != MW_DRAW_BUFFER;
    case MW_TEXTURE_IMAGE_RAW:
    case MW_TEXTURE_SUB_RAW:
    case MW_TEXTURE_3D_IMAGE_RAW:
    case MW_TEXTURE_3D_SUB_RAW:
    case MW_TEXTURE_PARAM:
    case MW_TEXTURE_DELETE:
    case MW_COLOR_TABLE:
    case MW_SYNC:
        return 1;
    default:
        return 0;
    }
}
#endif

static int mw_ctx_cpu_fallback_target(void *context,
                                      const MiniGLRasterBuffers *source,
                                      MiniGLRasterBuffers *replacement)
{
    mw_ctx *c = (mw_ctx *)context;
    uint32_t index;
    uint32_t pixel;
    const uint16_t *rgb565;

    if (!c || !source || !replacement || c->stencil != NULL)
        return 0;
    index = mw_active_color_index(c);
    if (index >= 3U || !c->color_direct[index] ||
        source->color != (uint32_t *)(void *)c->direct_color_buffers[index])
        return 0;
    /* RasterIX drained and invalidated the direct source before calling us. */
    rgb565 = c->direct_color_buffers[index];
    for (pixel = c->width * c->height; pixel != 0U; --pixel) {
        uint16_t value = rgb565[pixel - 1U];
        if (c->direct_color_be)
            value = __builtin_bswap16(value);
        uint32_t red = (uint32_t)((value >> 11U) & 0x1fU);
        uint32_t green = (uint32_t)((value >> 5U) & 0x3fU);
        uint32_t blue = (uint32_t)(value & 0x1fU);

        c->color_buffers[index][pixel - 1U] =
            (((red << 3U) | (red >> 2U)) << 24U) |
            (((green << 2U) | (green >> 4U)) << 16U) |
            (((blue << 3U) | (blue >> 2U)) << 8U) | 0xffU;
    }
    c->color_direct[index] = 0U;
    c->color_rgb565[index] = 0U;
    *replacement = *source;
    replacement->color = c->color_buffers[index];
    replacement->color_bytes = c->width * c->height * sizeof(*replacement->color);
    replacement->mailbox_color = 0U;
    return 1;
}

static int mw_ctx_replace_rix_target(void *context,
                                     MiniGLRasterBuffers *replacement)
{
    mw_ctx *c = (mw_ctx *)context;
    uint32_t *new_colors[3] = { NULL, NULL, NULL };
    uint8_t *new_depth = NULL;
    uint32_t new_color_addresses[3] = { 0U, 0U, 0U };
    uint32_t new_depth_address = 0U;
    size_t color_bytes;
    size_t depth_bytes;
    int index;

    if (!c || !replacement || c->rix_target_quarantined || c->stencil != NULL)
        return 0;
    /* The frame a pending present would copy goes with the failed engine. */
    if (g_present.c == c)
        mw_host_present_drop();
    /* A failed engine may still write external mailbox memory. Do not
     * replace it with a shadow that the presenter could mistake for a
     * completed frame; keep this context lost until teardown. */
    if (c->present_select) {
        c->present_lost = 1U;
        return 0;
    }
    color_bytes = (size_t)c->width * c->height * sizeof(*new_colors[0]);
    depth_bytes = (size_t)c->width * c->height * 4U;
    for (index = 0; index < 3; ++index) {
        new_colors[index] = (uint32_t *)mw_context_alloc(
            c, (uint32_t)color_bytes, &new_color_addresses[index]);
        if (!new_colors[index])
            goto allocation_failed;
        memset(new_colors[index], 0, color_bytes);
    }
    new_depth = (uint8_t *)mw_context_alloc(c, (uint32_t)depth_bytes,
                                             &new_depth_address);
    if (!new_depth)
        goto allocation_failed;

    for (index = 0; index < 3; ++index) {
        c->rix_quarantined_color_buffers[index] = c->color_buffers[index];
        c->rix_quarantined_color_addresses[index] =
            c->color_buffer_addresses[index];
        c->color_buffers[index] = new_colors[index];
        c->color_buffer_addresses[index] = new_color_addresses[index];
    }
    c->rix_quarantined_depth_buffer = c->depth_buffer;
    c->rix_quarantined_depth_address = c->depth_buffer_address;
    c->depth_buffer = new_depth;
    c->depth_buffer_address = new_depth_address;
    c->rix_target_quarantined = 1U;

    memset(replacement, 0, sizeof(*replacement));
    replacement->color = c->color_buffers[(c->state.draw_buffer == 0x404 ||
                                           c->state.draw_buffer == 0x400) &&
                                          c->state.target.buffer_count > 1 ?
                                          c->state.target.front :
                                          c->state.target.back];
    replacement->color_bytes = (uint32_t)color_bytes;
    replacement->depth = c->depth_buffer;
    replacement->depth_bytes = (uint32_t)depth_bytes;
    replacement->stencil8 = c->cpu_stencil;
    replacement->vertices = g_dummy_vertices;
    replacement->vertices_bytes = sizeof(g_dummy_vertices);
    replacement->texture_staging = g_dummy_staging;
    replacement->texture_staging_bytes = sizeof(g_dummy_staging);
    replacement->texture_pool = c->texture_pool;
    replacement->texture_pool_bytes = c->texture_pool_bytes;
    replacement->width = (uint16_t)c->width;
    replacement->height = (uint16_t)c->height;
    return 1;

allocation_failed:
    for (index = 0; index < 3; ++index)
        mw_context_free(c, new_colors[index], &new_color_addresses[index]);
    mw_context_free(c, new_depth, &new_depth_address);
    return 0;
}

static uint32_t mw_target_width(const mw_ctx *c)
{
    return c->framebuffer.color ? c->framebuffer.width : c->width;
}

static uint32_t mw_target_height(const mw_ctx *c)
{
    return c->framebuffer.color ? c->framebuffer.height : c->height;
}

static void mw_clip_raster_rect(const mw_ctx *c, int32_t x, int32_t y,
                                uint32_t width, uint32_t height,
                                int16_t *clipped_x, int16_t *clipped_y,
                                uint16_t *clipped_width, uint16_t *clipped_height)
{
    int64_t x0 = x;
    int64_t y0 = y;
    int64_t x1 = x0 + width;
    int64_t y1 = y0 + height;
    int64_t target_w = mw_target_width(c), target_h = mw_target_height(c);

    if (x0 < 0) x0 = 0;
    else if (x0 > target_w) x0 = target_w;
    if (y0 < 0) y0 = 0;
    else if (y0 > target_h) y0 = target_h;
    if (x1 < 0) x1 = 0;
    else if (x1 > target_w) x1 = target_w;
    if (y1 < 0) y1 = 0;
    else if (y1 > target_h) y1 = target_h;

    *clipped_x = (int16_t)x0;
    *clipped_y = (int16_t)y0;
    *clipped_width = (uint16_t)(x1 > x0 ? x1 - x0 : 0);
    *clipped_height = (uint16_t)(y1 > y0 ? y1 - y0 : 0);
}

/* Whether the shared lighting tables last published an enabled lighting
 * configuration (see mw_ctx_sync_to_raster). */
static int g_lighting_configured_on;

/* State bits RasterIX cannot render exactly; see ZZ9K_MGL_GL13_*.  A bit
 * comes only from an enabled unit, so a disabled unit's leftover environment
 * never pushes a draw to the CPU. */
static uint32_t mw_gl13_flags(const mw_state *s)
{
    uint32_t flags = 0U, unit;

    for (unit = 0U; unit < MW_TEXTURE_UNITS; ++unit) {
        const mw_stage_state *stage = &s->stages[unit];
        const mw_texgen_state *gen = &s->texgen[unit];

        if (!stage->enabled)
            continue;
        if (unit >= 2U)
            flags |= ZZ9K_MGL_GL13_UNITS;
        if (stage->environment == MW_GL_COMBINE)
            flags |= ZZ9K_MGL_GL13_COMBINE;
        if (stage->enabled == 2U)
            flags |= ZZ9K_MGL_GL13_CUBE;
        if (stage->lod_bias != 0.0f)
            flags |= ZZ9K_MGL_GL13_LOD_BIAS;
        if (gen->r_enabled || gen->q_enabled ||
            (gen->s_enabled && (gen->s_mode == MW_GL_NORMAL_MAP || gen->s_mode == MW_GL_REFLECTION_MAP)) ||
            (gen->t_enabled && (gen->t_mode == MW_GL_NORMAL_MAP || gen->t_mode == MW_GL_REFLECTION_MAP)))
            flags |= ZZ9K_MGL_GL13_TEXGEN;
    }
    if (s->separate_specular && s->lighting_enabled)
        flags |= ZZ9K_MGL_GL13_SECONDARY;
    return flags;
}

static void mw_ctx_sync_to_raster(mw_ctx *c)
{
    ZZ9KMiniGLPacketSetState rstate;
    uint32_t flags = 0;
    mw_state *s = &c->state;
    uint32_t unit;
    int offscreen = c->framebuffer.color != NULL;
    const mw_renderbuffer *depth = c->framebuffer.depth;

    memset(&rstate, 0, sizeof(rstate));
    rstate.depth_bits = (uint16_t)(offscreen && depth ? depth->depth_bits : s->target.depth_bits);
    if (s->force_cpu || offscreen) rstate.reserved |= ZZ9K_MGL_STATE_FLAG_FORCE_CPU;
    if (!offscreen || depth) {
        if (s->depth_test) flags |= ZZ9K_MGL_STATE_DEPTH_TEST;
        if (s->depth_mask) flags |= ZZ9K_MGL_STATE_DEPTH_WRITE;
    }
    if (s->blend_enabled) flags |= ZZ9K_MGL_STATE_BLEND;
    if (s->alpha_test) flags |= ZZ9K_MGL_STATE_ALPHA_TEST;
    if (s->cull_enabled) flags |= ZZ9K_MGL_STATE_CULL_FACE;
    if (s->scissor_enabled) flags |= ZZ9K_MGL_STATE_SCISSOR_TEST;
    if (s->offset_fill) flags |= ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL;
    if (s->offset_line) flags |= ZZ9K_MGL_STATE_POLYGON_OFFSET_LINE;
    if (s->offset_point) flags |= ZZ9K_MGL_STATE_POLYGON_OFFSET_POINT;
    if (s->stages[0].enabled) flags |= ZZ9K_MGL_STATE_TEXTURE_2D_0;
    if (s->stages[1].enabled) flags |= ZZ9K_MGL_STATE_TEXTURE_2D_1;
    if (s->fog_enabled) flags |= ZZ9K_MGL_STATE_FOG;
    if (!offscreen && c->stencil != NULL) {
        rstate.stencil = c->stencil->value;
        if (c->stencil->enabled)
            flags |= ZZ9K_MGL_STATE_STENCIL_TEST;
    }
    rstate.enabled_flags = flags;
    /* Wire state only the CPU renders.  The stencil test needs its buffer,
     * which the draw commands allocate before they sync. */
    if (!offscreen && s->stencil_test && c->cpu_stencil != NULL)
        rstate.feature_flags |= ZZ9K_MGL_FEATURE_STENCIL;
    if (s->logic_op_enabled)
        rstate.feature_flags |= ZZ9K_MGL_FEATURE_LOGIC_OP;
    if (s->polygon_stipple_enabled)
        rstate.feature_flags |= ZZ9K_MGL_FEATURE_STIPPLE;
    for (unit = 0U; unit < MW_TEXTURE_UNITS; ++unit)
        if (s->stages[unit].enabled == 3U)
            rstate.feature_flags |= ZZ9K_MGL_FEATURE_TEXTURE_3D;
    if (offscreen) {
        /* Binding an attachment does not resize the viewport. Raster
         * coverage clips to its bounds after mapping the vertices. */
        rstate.viewport_x = (int16_t)(s->viewport_x < INT16_MIN ? INT16_MIN :
                                    s->viewport_x > INT16_MAX ? INT16_MAX : s->viewport_x);
        rstate.viewport_y = (int16_t)(s->viewport_y < INT16_MIN ? INT16_MIN :
                                    s->viewport_y > INT16_MAX ? INT16_MAX : s->viewport_y);
        rstate.viewport_w = (uint16_t)(s->viewport_w > UINT16_MAX ? UINT16_MAX : s->viewport_w);
        rstate.viewport_h = (uint16_t)(s->viewport_h > UINT16_MAX ? UINT16_MAX : s->viewport_h);
    } else {
        mw_clip_raster_rect(c, s->viewport_x, s->viewport_y,
                            s->viewport_w, s->viewport_h,
                            &rstate.viewport_x, &rstate.viewport_y,
                            &rstate.viewport_w, &rstate.viewport_h);
    }
    mw_clip_raster_rect(c, s->scissor_x, s->scissor_y,
                        s->scissor_w, s->scissor_h,
                        &rstate.scissor_x, &rstate.scissor_y,
                        &rstate.scissor_w, &rstate.scissor_h);
    rstate.depth_func = (uint16_t)s->depth_func;
    rstate.depth_near = (uint32_t)(s->depth_range_near * 16777215.0f);
    rstate.depth_far = (uint32_t)(s->depth_range_far * 16777215.0f);
    rstate.blend_src = (uint16_t)s->blend_src_rgb;
    rstate.blend_dst = (uint16_t)s->blend_dst_rgb;
    rstate.blend_src_alpha = (uint16_t)s->blend_src_alpha;
    rstate.blend_dst_alpha = (uint16_t)s->blend_dst_alpha;
    rstate.blend_equation = (uint16_t)s->blend_equation;
    rstate.alpha_func = (uint16_t)s->alpha_func;
    rstate.alpha_ref = (uint16_t)(s->alpha_ref * 255.0f);
    rstate.cull_face_mode = (uint16_t)s->cull_face;
    rstate.front_face = (uint16_t)s->front_face;
    rstate.color_mask = !offscreen && s->draw_buffer == 0U ? 0U :
                        (s->color_mask[0] ? 1U : 0U) |
                        (s->color_mask[1] ? 2U : 0U) |
                        (s->color_mask[2] ? 4U : 0U) |
                        (s->color_mask[3] ? 8U : 0U);
    if (offscreen && c->framebuffer.color_format)
        rstate.color_mask = (uint16_t)mw_texmgr_render_mask(c->framebuffer.color_format, rstate.color_mask);
    rstate.shade_model = (uint16_t)s->shade_model;
    rstate.polygon_offset_factor = s->polygon_offset_factor;
    rstate.polygon_offset_units = s->polygon_offset_units;
    rstate.point_size = (uint16_t)s->point_size;
    rstate.line_width = (uint16_t)s->line_width;
    rstate.tex_env_mode[0] = (uint16_t)s->stages[0].environment;
    rstate.tex_env_mode[1] = (uint16_t)s->stages[1].environment;
    rstate.tex_env_color[0] = mw_color_from_floats(s->stages[0].env_color[0], s->stages[0].env_color[1],
                                                  s->stages[0].env_color[2], s->stages[0].env_color[3]);
    rstate.tex_env_color[1] = mw_color_from_floats(s->stages[1].env_color[0], s->stages[1].env_color[1],
                                                  s->stages[1].env_color[2], s->stages[1].env_color[3]);
    rstate.gl13_flags = mw_gl13_flags(s);
    /* Unit 0 and 1 bias, limited as the CPU renderer limits it (ext_unit_setup).
     * A bias alone leaves the mapping of the combiner valid. */
    for (unit = 0U; unit < 2U; ++unit) {
        float bias = s->stages[unit].lod_bias;

        if (!s->stages[unit].enabled)
            continue;
        rstate.lod_bias[unit] = bias > MW_GL13_MAX_LOD_BIAS ? MW_GL13_MAX_LOD_BIAS :
                                bias < -MW_GL13_MAX_LOD_BIAS ? -MW_GL13_MAX_LOD_BIAS : bias;
    }
    if ((rstate.gl13_flags & ~(ZZ9K_MGL_GL13_LOD_BIAS | ZZ9K_MGL_GL13_SECONDARY)) ==
        ZZ9K_MGL_GL13_COMBINE)
        minigl_rix_backend_map_combine(&rstate, &s->stages[0]);
    rstate.fog_mode = (uint16_t)s->fog_mode;
    rstate.fog_density = s->fog_density;
    rstate.fog_start = s->fog_start;
    rstate.fog_end = s->fog_end;
    rstate.fog_color = mw_color_from_floats(s->fog_color[0], s->fog_color[1],
                                            s->fog_color[2], s->fog_color[3]);
    minigl_raster_set_wire_v9_state(&c->state);
    /* The lighting tables are read only while lighting is enabled.  Their
     * rebuild compares and copies the whole context state, so while lighting
     * is off it runs only to publish the switch-off: an enabled
     * configuration left in the shared tables by an earlier sync. */
    if (s->lighting_enabled || g_lighting_configured_on) {
        minigl_lighting_configure_wire_v9(&c->state);
        g_lighting_configured_on = s->lighting_enabled != 0U;
    }

    minigl_raster_set_state(&rstate);
    minigl_raster_load_matrix(0, s->modelview);
    minigl_raster_load_matrix(1, s->projection);
    minigl_raster_load_matrix(2, s->texture_matrix[0]);
    minigl_raster_load_matrix(3, s->texture_matrix[1]);

    for (unit = 0U; unit < MW_TEXTURE_UNITS; ++unit) {
        static const uint16_t targets[4] = {
            0U, GL_TEXTURE_2D, (uint16_t)MW_GL_TEXTURE_CUBE_MAP, (uint16_t)MW_GL_TEXTURE_3D
        };

        if (s->stages[unit].enabled && s->stages[unit].enabled <= 3U)
            minigl_raster_bind_texture((uint16_t)unit, targets[s->stages[unit].enabled],
                                       s->stages[unit].name);
    }
}
void mw_ctx_clear_native(mw_ctx *c, uint32_t mask, const float color[4],
                          float depth)
{
    uint32_t rgba, depth_value;

#if MW_LAZY_TARGET
    if (!mw_ctx_ensure_target(c))
        return;
#endif
    mw_context_select_allocation_owner(c);
    if (!mw_ctx_bind_buffers(c)) {
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
        return;
    }
    rgba = mw_color_from_floats(color[0], color[1], color[2], color[3]);
    depth_value = (uint32_t)(depth < 0.0f ? 0.0f : depth > 1.0f ?
                              16777215.0f : depth * 16777215.0f);
    mw_ctx_sync_to_raster(c);
    minigl_raster_clear(mask, rgba, depth_value);
    if (minigl_raster_take_required_hardware_error())
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
    else
        mw_ctx_update_latest(c);
}

int mw_ctx_draw_pixels_native(mw_ctx *c, const MiniGLRasterPixels *pixels)
{
#if MW_LAZY_TARGET
    if (!mw_ctx_ensure_target(c))
        return 0;
#endif
    mw_context_select_allocation_owner(c);
    if (!mw_ctx_bind_buffers(c))
        return 0;
    mw_ctx_sync_to_raster(c);
    if (!minigl_raster_draw_pixels(pixels))
        return 0;
    if (pixels->kind != MINIGL_PIXELS_DEPTH16)
        mw_ctx_update_latest(c);
    return 1;
}


const mw_ctx *mw_host_rix_platform_context(void)
{
    return g_raster_context && g_raster_context->rix_enabled ? g_raster_context : NULL;
}

mw_ctx *mw_host_create(uint32_t width, uint32_t height)
{
    return mw_host_create_owned(width, height,
                                CARD_POOL_OWNER(CARD_POOL_CLASS_MINIGL,
                                                g_next_handle),
                                minigl_raster_async_feed_enabled());
}

mw_ctx *mw_host_create_owned(uint32_t width, uint32_t height, uint32_t owner,
                             int rix_async)
{
    mw_ctx *c;
    int i;

    if (!minigl_target_size_valid(width, height))
        return NULL;

#if defined(MINIGL_MODULE)
    zzm_rt_set_context(owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT,
                       MINIGL_CARD_POOL_LIMIT_BYTES);
#endif
    c = (mw_ctx *)calloc(1, sizeof(mw_ctx));
    if (!c)
        return NULL;
    c->card_pool_owner = owner;
    c->rix_async = rix_async != 0;
    c->rix_submit_mode = (!c->rix_async || minigl_platform_memfetch_enabled()) ?
                         RIX_DRV_SUBMIT_MEMFETCH : RIX_DRV_SUBMIT_INLINE;
    c->card_pool_backed = MW_CONTEXT_CARD_POOL;
    c->width = width;
    c->height = height;
    mw_state_init(&c->state, width, height);
    mw_texmgr_init_owned(&c->texmgr, owner);
    c->texmgr.card_settle = mw_ctx_card_settle;
    c->texmgr.card_owner = c;
    if (!c->texmgr.textures) {
        mw_host_destroy(c);
        return NULL;
    }

    for (i = 0; i < 3; ++i) {
        c->color_buffers[i] = (uint32_t *)mw_context_alloc(
            c, width * height * sizeof(*c->color_buffers[i]),
            &c->color_buffer_addresses[i]);
        if (!c->color_buffers[i]) {
            mw_host_destroy(c);
            return NULL;
        }
        for (size_t px = 0; px < (size_t)width * height; ++px)
            c->color_buffers[i][px] = 0x000000ffU;
    }

    c->depth_buffer = (uint8_t *)mw_context_alloc(
        c, width * height * 4U, &c->depth_buffer_address);
    if (!c->depth_buffer) {
        mw_host_destroy(c);
        return NULL;
    }

    /* Resident CPU texels grow in 16 MiB steps only when uploaded.  The
     * one-byte sentinel keeps empty contexts out of the card pool. */
    c->texture_pool = g_dummy_texture;
    c->texture_pool_bytes = sizeof(g_dummy_texture);

    c->vertex_scratch_capacity = MW_MAX_VERTICES * MW_OBJECT_WORDS;
    c->vertex_scratch = (float *)mw_context_alloc(
        c, c->vertex_scratch_capacity * sizeof(*c->vertex_scratch),
        &c->vertex_scratch_address);
    if (!c->vertex_scratch) {
        mw_host_destroy(c);
        return NULL;
    }

    c->handle = g_next_handle++;
    c->next_active = g_active_contexts;
    g_active_contexts = c;
    c->raster = minigl_raster_create_context();
    if (!c->raster || !mw_ctx_activate(c, 1) || !mw_ctx_configure_rix(c) ||
        !mw_ctx_bind_buffers(c)) {
        mw_host_destroy(c);
        return NULL;
    }
    minigl_raster_init();
    mw_ctx_sync_to_raster(c);

    return c;
}
int mw_host_bind_direct_rgb565(mw_ctx *c, uint32_t front, uint32_t back,
                               uint32_t spare, uint32_t bytes)
{
    const uint32_t addresses[3] = { front, back, spare };
    uint32_t count = spare != 0U ? 3U : 2U;
    uint32_t alignment = spare != 0U ?
        MINIGL_RIX_MAILBOX_COLOR_ALIGNMENT : MW_RIX_TARGET_ALIGNMENT;
    uint32_t i;

    if (!c || bytes != c->width * c->height * 2U ||
        (spare != 0U && (bytes & (MINIGL_RIX_COLOR_CACHE_LINE_BYTES - 1U)) != 0U))
        return 0;
    /* Once attached, a live native context cannot replace leased pages.
     * The initial direct bind starts with three empty slots. */
    if (c->stencil != NULL &&
        (c->direct_color_buffers[0] || c->direct_color_buffers[1] || c->direct_color_buffers[2]))
        return 0;
    for (i = 0U; i < count; ++i) {
        if (addresses[i] == 0U ||
            (addresses[i] & (alignment - 1U)) != 0U)
            return 0;
    }
    if (g_raster_context != c) {
        if (!mw_ctx_bind_buffers(c))
            return 0;
        mw_ctx_sync_to_raster(c);
    }
    if (!minigl_raster_finish())
        return 0;
    for (i = 0U; i < count; ++i) {
        c->direct_color_buffers[i] = (uint16_t *)(uintptr_t)addresses[i];
        c->color_direct[i] = 1U;
        c->color_rgb565[i] = 1U;
        /* Mailbox leases already clean these ranges through L1 and L2. */
        if (!spare)
            minigl_platform_cache_clean(NULL, addresses[i], bytes);
    }
    if (!spare)
        minigl_platform_barrier(NULL);
    if (!mw_ctx_bind_buffers(c)) {
        for (i = 0U; i < count; ++i) {
            c->direct_color_buffers[i] = NULL;
            c->color_direct[i] = 0U;
            c->color_rgb565[i] = 0U;
        }
        return 0;
    }
    minigl_raster_target_discard(1);
    return 1;
}


struct mw_draw_resident_slot {
    uint32_t serial, base, vertices, format;
    uint8_t draw[];
};

struct mw_draw_resident {
    struct mw_draw_resident_slot *slot[MW_DRAW_RESIDENT_SLOTS];
};

struct mw_draw_index_slot {
    uint32_t serial, base, vertices, count;
    uint8_t data[MW_DRAW_RESIDENT_INDEX_BYTES];
};

struct mw_draw_index_resident {
    struct mw_draw_index_slot *slot[MW_DRAW_RESIDENT_INDEX_SLOTS];
};

/* 256 KiB data plus metadata and at most four allocator granules per block. */
_Static_assert(sizeof(struct mw_draw_index_resident) + 256U +
               MW_DRAW_RESIDENT_INDEX_SLOTS * (sizeof(struct mw_draw_index_slot) + 256U) <= 280U * 1024U,
               "resident index cache exceeds its per-context memory budget");

#define MW_RESIDENT_ALIGN_UP(bytes, alignment) \
    (((bytes) + (alignment) - 1U) & ~(size_t)((alignment) - 1U))
#define MW_RESIDENT_ALLOC_BYTES(payload) \
    MW_RESIDENT_ALIGN_UP(sizeof(struct mw_draw_resident_slot) + (payload), 64U)

/* Small blocks charge one granule each for libzzm_rt rounding, the heap
 * header, and the possible unsplit remainder. Large blocks (128 KiB and
 * above, including the libzzm_rt header) round to full card pool pages. */
#define MW_RESIDENT_TABLE_CHARGE (MW_RESIDENT_ALIGN_UP(sizeof(struct mw_draw_resident), 64U) + 192U)
#define MW_RESIDENT_LEGACY_SLOT_CHARGE (MW_RESIDENT_ALLOC_BYTES(MW_DRAW_RESIDENT_SLOT_BYTES) + 192U)
#define MW_RESIDENT_NORMAL_SLOT_CHARGE \
    MW_RESIDENT_ALIGN_UP(MW_RESIDENT_ALLOC_BYTES(MW_DRAW_RESIDENT_NORMAL_SLOT_BYTES) + 64U, CARD_POOL_PAGE_BYTES)

/* Live block charges, excluding vacant space in shared small-block heap
 * chunks. At most one extra vertex slot is live during a replacement. */
_Static_assert(MW_RESIDENT_TABLE_CHARGE +
               MW_DRAW_RESIDENT_SLOTS * MW_RESIDENT_LEGACY_SLOT_CHARGE <= 2U * 1024U * 1024U,
               "legacy resident draw cache exceeds its per-context memory budget");
_Static_assert(MW_RESIDENT_TABLE_CHARGE +
               (MW_DRAW_RESIDENT_SLOTS + 1U) * MW_RESIDENT_LEGACY_SLOT_CHARGE <= (2U * 1024U + 32U) * 1024U,
               "legacy resident draw replacement exceeds its per-context memory budget");
_Static_assert(MW_RESIDENT_TABLE_CHARGE +
               (MW_DRAW_RESIDENT_SLOTS + 1U) * MW_RESIDENT_NORMAL_SLOT_CHARGE <= (16U * 1024U + 257U) * 1024U,
               "resident draw replacement exceeds its per-context memory budget");
#undef MW_RESIDENT_NORMAL_SLOT_CHARGE
#undef MW_RESIDENT_LEGACY_SLOT_CHARGE
#undef MW_RESIDENT_TABLE_CHARGE

static size_t mw_resident_alloc_bytes(uint32_t format, uint32_t vertices)
{
    const uint32_t max_tail = (2U * MW_MAX_VERTICES + 3U) & ~3U;
    const uint32_t limit = mw_resident_slot_bytes(format);
    uint32_t prefix = 0, stride = 0, geometry, tail;

    /* Validated shapes have at most 8,192 vertices at 32 bytes each,
     * and their packed prefix plus vertices fits the format limit. Opcode
     * 55 stores can be replayed via opcode 54 with larger live lists. */
    (void)mw_resident_layout(format, &prefix, &stride);
    geometry = prefix + vertices * stride;
    tail = limit - geometry;
    return MW_RESIDENT_ALLOC_BYTES(geometry + (tail < max_tail ? tail : max_tail));
}
#undef MW_RESIDENT_ALLOC_BYTES
#undef MW_RESIDENT_ALIGN_UP

void mw_host_destroy(mw_ctx *c)
{
    int i;
    int active;

    if (!c)
        return;
    /* A destroy shows the frame first; a reset has dropped it by now. */
    if (g_present.c == c)
        mw_host_present_force(MW_PRESENT_FORCED_BY_CONTEXT);
    minigl_platform_flip_end();
#if MW_LAZY_TARGET
    c->target_deferred = 0U;
#endif
    active = g_raster_context == c;
    mw_context_select_allocation_owner(c);
    /* CPU-only geometry: RasterIX owns generated commands, not this cache. */
    free(c->draw_cache);
    if (c->draw_resident) {
        for (i = 0; i < (int)MW_DRAW_RESIDENT_SLOTS; ++i)
            free(c->draw_resident->slot[i]);
        free(c->draw_resident);
    }
    if (c->draw_index_resident) {
        for (i = 0; i < (int)MW_DRAW_RESIDENT_INDEX_SLOTS; ++i)
            free(c->draw_index_resident->slot[i]);
        free(c->draw_index_resident);
    }
    /* Inactive rings have already retired. A separately bound target may
     * still belong to the closing context even when its ring is idle. */
    if (!active && mw_ctx_owns_current_target(c) && !minigl_raster_retire_submitted()) {
        /* Backend retirement is independent of a currently bound target. A
         * stopped engine cannot retain this context's freed memory; if it
         * cannot be stopped, quarantine both owners instead. */
        if (!mw_rix_abort_engines()) {
            minigl_raster_quarantine_outstanding();
            mw_rix_quarantine(c);
            mw_rix_quarantine(g_raster_context);
        }
    } else if (active && !minigl_raster_quiesce() && c->rix_enabled) {
        MiniGLRasterRixDiagnostics rix;

        memset(&rix, 0, sizeof(rix));
        (void)minigl_raster_get_rix_diagnostics(&rix);
        minigl_platform_logf("[ZZM] [destroy] quiesce failed pending=%lu/%lu active=%u status=%08lx; aborting graphics\r\n",
                             (unsigned long)rix.completed_fence,
                             (unsigned long)rix.last_fence, (unsigned)rix.active,
                             (unsigned long)rix.status);
        (void)mw_rix_abort_engines();
        if (!minigl_raster_quiesce())
            minigl_platform_log("[ZZM] [destroy] forced abort did not quiesce");
    }
    /* The current target can belong to a context other than the active
     * RasterIX platform. Detach it before either context's buffers free. */
    if (mw_ctx_owns_current_target(c))
        minigl_raster_target_retire();
    if (active) {
        minigl_raster_set_fail_stop_target_handler(NULL, NULL);
        minigl_raster_set_cpu_fallback_target_handler(NULL, NULL);
        minigl_raster_set_texture_grow_handler(NULL, NULL);
        (void)minigl_raster_select_context(NULL);
        g_raster_context = NULL;
    }
    free(c->raster);
    if (c->rix_memory_quarantined) {
        /* The card pool holds every affected block permanently, so ordinary
         * owner-close paths may discard this context bookkeeping. */
        mw_ctx_unlink_active(c);
        free(c);
        return;
    }
    if (c->rix_target_quarantined) {
#if MW_CONTEXT_CARD_POOL
        /* The disabled engine may still write any allocation owned by this
         * context.  The one permitted fail-stop leaves that whole owner
         * intact rather than risking a card-pool record being recycled. */
        mw_ctx_unlink_active(c);
        free(c);
        return;
#else
        for (i = 0; i < 3; ++i)
            mw_context_free(c, c->rix_quarantined_color_buffers[i],
                            &c->rix_quarantined_color_addresses[i]);
        mw_context_free(c, c->rix_quarantined_depth_buffer,
                        &c->rix_quarantined_depth_address);
#endif
    }
    mw_ctx_release_rix(c);

    for (i = 0; i < 3; ++i) {
        if (c->color_buffers[i]) {
            mw_context_free(c, c->color_buffers[i], &c->color_buffer_addresses[i]);
            c->color_buffers[i] = NULL;
        }
    }
    if (c->depth_buffer) {
        mw_context_free(c, c->depth_buffer, &c->depth_buffer_address);
        c->depth_buffer = NULL;
    }
    if (c->stencil != NULL) {
        uint32_t address = (uint32_t)(uintptr_t)c->stencil;

        mw_context_free(c, c->stencil, &address);
    }
    mw_ctx_free_cpu_attachments(c);
    if (c->texture_pool && c->texture_pool != g_dummy_texture) {
        mw_context_free(c, c->texture_pool, &c->texture_pool_address);
        c->texture_pool = NULL;
    }
    if (c->vertex_scratch) {
        mw_context_free(c, c->vertex_scratch, &c->vertex_scratch_address);
        c->vertex_scratch = NULL;
    }
    while (c->renderbuffers) {
        mw_renderbuffer *rb = c->renderbuffers;
        c->renderbuffers = rb->next;
        mw_context_free_image(c, rb->data, &rb->address, mw_renderbuffer_bytes(rb));
        free(rb);
    }
    mw_context_free_image(c, c->framebuffer_scratch, &c->framebuffer_scratch_address,
                          c->framebuffer_scratch_bytes);
    mw_texmgr_destroy(&c->texmgr);
#if MW_CONTEXT_CARD_POOL
    /* Catch every card-pool block belonging to this context, including one
     * from an interrupted resize, before its handle can be reused. */
    (void)card_pool_release_owner(&card_pool, c->card_pool_owner);
#endif
    mw_ctx_unlink_active(c);
    free(c);
}

static int mw_ensure_scratch(mw_ctx *c, uint32_t needed_words)
{
    if (c->vertex_scratch_capacity < needed_words) {
        uint32_t new_address = 0;
        float *new_scratch = (float *)mw_context_alloc_uninitialized(
            c, needed_words * sizeof(*new_scratch), &new_address);

        if (!new_scratch)
            return 0;
        memcpy(new_scratch, c->vertex_scratch,
               c->vertex_scratch_capacity * sizeof(*new_scratch));
        mw_context_free(c, c->vertex_scratch, &c->vertex_scratch_address);
        c->vertex_scratch = new_scratch;
        c->vertex_scratch_address = new_address;
        c->vertex_scratch_capacity = needed_words;
    }
    return 1;
}

/* A 2D texture is face MINIGL_RASTER_FACE_2D to the rasterizer. */
static uint32_t mw_raster_face(const mw_texture *t)
{
    return t->target == MW_TEXTURE_TARGET_CUBE ? t->face : MINIGL_RASTER_FACE_2D;
}

/* One level of a texture entry (a 2D texture, one cube face or a 3D texture)
 * into the rasterizer. */
static int mw_raster_upload_level(mw_texture *t, uint32_t level)
{
    int ok = t->target == MW_TEXTURE_TARGET_3D ?
        minigl_raster_upload_volume(t->id, (uint16_t)level, (uint16_t)t->widths[level],
                                    (uint16_t)t->heights[level],
                                    (uint16_t)t->depths[level], t->pixels[level],
                                    t->internal_rgb[level], t->klass[level],
                                    t->internal_format[level]) :
        minigl_raster_upload_level(t->id, mw_raster_face(t), (uint16_t)level,
                                   (uint16_t)t->widths[level],
                                   (uint16_t)t->heights[level],
                                   t->pixels[level], t->internal_rgb[level],
                                   t->klass[level], t->internal_format[level],
                                   (t->framebuffer_levels >> level) & 1U);

    if (!ok)
        t->upload_lost = 1U;
    return ok;
}

/* Sampler state of a name; the rasterizer applies it to every face. */
static void mw_raster_sampler(const mw_texture *t)
{
    MiniGLRasterSampler sampler;

    sampler.min_filter = t->min_filter;
    sampler.mag_filter = t->mag_filter;
    sampler.wrap_s = t->wrap_s;
    sampler.wrap_t = t->wrap_t;
    sampler.wrap_r = t->wrap_r;
    sampler.base_level = t->base_level;
    sampler.max_level = t->max_level_param;
    sampler.min_lod = t->min_lod;
    sampler.max_lod = t->max_lod;
    sampler.max_anisotropy = t->max_anisotropy;
    sampler.border_color = t->border_color;
    sampler.border_nonzero = t->border_nonzero;
    minigl_raster_tex_sampler(t->id, &sampler);
}

/* GL_GENERATE_MIPMAP fills the texture manager's own level buffers; the
 * rasterizer keeps an independent texture copy, so every generated level
 * must also be uploaded there -- the reference host regenerates the chain
 * on the GPU the same way. Level 0 is uploaded by the image commands.
 * A failed upload leaves the rasterizer's copy unknown, so the chain is
 * marked stale and the next sub-image refreshes it whole. */
static int mw_upload_mips(mw_texture *t, uint32_t lvl)
{
    for (; lvl < MW_MAX_MIP_LEVELS; ++lvl) {
        if (t->pixels[lvl] && t->widths[lvl] && t->heights[lvl] &&
            !mw_raster_upload_level(t, lvl)) {
            t->stale = 1U;
            return 0;
        }
    }
    return 1;
}

static int mw_upload_generated_mips(mw_ctx *c, mw_texture *t)
{
    (void)c;
    return t && mw_upload_mips(t, t->generate_mipmap ? mw_texmgr_base_level(t) + 1U : 1U);
}

/* The same refresh for a chain that stayed the regeneration of level 0: only
 * the rectangle of each level that depends on the sub-image is written, in
 * place, by the rasterizer's sub-image path. */
static int mw_upload_mip_rects(mw_texture *t, const mw_mip_update *update)
{
    uint32_t lvl;

    for (lvl = update->first; lvl <= update->levels; ++lvl) {
        const mw_mip_rect *rect = &update->rect[lvl];

        if (!minigl_raster_subimage_level(t->id, mw_raster_face(t), (uint16_t)lvl, rect->x, rect->y,
                                          rect->width, rect->height,
                                          t->pixels[lvl], t->internal_rgb[lvl])) {
            t->stale = 1U;
            t->upload_lost = 1U;
            return 0;
        }
    }
    return 1;
}

/* Hands the rasterizer a rectangle of `level` the texture manager has just
 * written and the levels regenerated from it.  A write that regenerated nothing
 * sends only the levels the rasterizer does not hold.  Returns 0 when its
 * copies could not all be updated. */
static int mw_publish_subimage(mw_ctx *c, mw_texture *t, uint32_t face, uint32_t level,
                               uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                               const mw_mip_update *update)
{
    uint32_t lvl;

    if (!minigl_raster_subimage_level(t->id, face, (uint16_t)level, (uint16_t)x, (uint16_t)y,
                                      (uint16_t)width, (uint16_t)height, t->pixels[level],
                                      t->internal_rgb[level])) {
        t->upload_lost = 1U;
        return 0;
    }
    if (update->mode == MW_MIP_UPLOAD_RECT)
        return mw_upload_mip_rects(t, update);
    if (mw_texmgr_generates(t, level) || t->upload_lost) {
        if (!mw_upload_generated_mips(c, t))
            return 0;
        t->upload_lost = 0U;
        return 1;
    }
    for (lvl = 1U; lvl < MW_MAX_MIP_LEVELS; ++lvl) {
        if (lvl != level && t->pixels[lvl] && t->widths[lvl] && t->heights[lvl] &&
            !minigl_raster_has_level(t->id, mw_raster_face(t), (uint16_t)lvl,
                                     (uint16_t)t->widths[lvl], (uint16_t)t->heights[lvl]) &&
            !mw_raster_upload_level(t, lvl)) {
            t->stale = 1U;
            return 0;
        }
    }
    return 1;
}

/* The palette index texels of a name expand with: its own palette while it
 * has one and GL_SHARED_TEXTURE_PALETTE_EXT is off, the shared one otherwise. */
static const uint8_t (*mw_ctx_palette_for(mw_ctx *c, uint32_t name, uint32_t *width))[4]
{
    const mw_texture *master = mw_texmgr_find(&c->texmgr, name);

    if (master != NULL && master->palette != NULL && !c->state.shared_palette) {
        *width = master->palette_width;
        return (const uint8_t (*)[4])master->palette;
    }
    *width = c->palette_width;
    return (const uint8_t (*)[4])c->palette;
}

/* Which indexed textures mw_ctx_reexpand refreshes. */
#define MW_EXPAND_SHARED_READERS 0U /* those expanded with the shared palette */
#define MW_EXPAND_OWNERS 1U         /* names with an own palette (`name` or all) */

/* Expands the kept palette indices of the selected textures again and hands
 * the levels to the rasterizer.  Returns 0 after setting the GL error. */
static int mw_ctx_reexpand(mw_ctx *c, uint32_t mode, const uint32_t *name)
{
    uint32_t i;

    for (i = 0; i < c->texmgr.capacity; ++i) {
        mw_texture *t = &c->texmgr.textures[i];
        const mw_texture *master;
        const uint8_t (*palette)[4];
        uint32_t width, lvl;
        int own;

        if (!t->valid || !t->indexed || (name != NULL && t->id != *name))
            continue;
        master = mw_texmgr_find(&c->texmgr, t->id);
        own = master != NULL && master->palette != NULL;
        if (mode == MW_EXPAND_OWNERS ? !own : (own && !c->state.shared_palette))
            continue;
        palette = mw_ctx_palette_for(c, t->id, &width);
        t->stale = 1U;
        for (lvl = 0; lvl < MW_MAX_MIP_LEVELS; ++lvl) {
            uint32_t total, k;

            if (!t->indices[lvl] || !t->pixels[lvl])
                continue;
            total = mw_texmgr_level_texels(t, lvl);
            for (k = 0; k < total; ++k) {
                if (k % MW_PROGRESS_TEXELS == 0U)
                    mw_progress_texels(total - k < MW_PROGRESS_TEXELS ? total - k :
                                                                        MW_PROGRESS_TEXELS);
                t->pixels[lvl][k] = mw_texmgr_palette_texel(palette, width, t->indices[lvl][k]);
            }
            if (!mw_raster_upload_level(t, lvl)) {
                mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                return 0;
            }
        }
        if (t->generate_mipmap &&
            (!mw_texmgr_generate_mips(&c->texmgr, t) || !mw_upload_generated_mips(c, t))) {
            mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
            return 0;
        }
    }
    return 1;
}

/* The wire stencil buffer, allocated zeroed on first use and handed to the
 * rasterizer with the other attachments. */
static int mw_ctx_alloc_cpu_stencil(mw_ctx *c)
{
    if (c->cpu_stencil != NULL)
        return 1;
    c->cpu_stencil = (uint8_t *)mw_context_alloc(c, c->width * c->height,
                                                 &c->cpu_stencil_address);
    if (c->cpu_stencil == NULL) {
        mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
        return 0;
    }
    if (!mw_ctx_bind_buffers(c)) {
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
        return 0;
    }
    return 1;
}

static int mw_ctx_alloc_accum(mw_ctx *c)
{
    if (c->accum != NULL)
        return 1;
    c->accum = (float *)mw_context_alloc(c, c->width * c->height * 4U * sizeof(float),
                                         &c->accum_address);
    if (c->accum == NULL) {
        mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
        return 0;
    }
    return 1;
}

static void mw_ctx_free_cpu_attachments(mw_ctx *c)
{
    mw_context_free(c, c->cpu_stencil, &c->cpu_stencil_address);
    c->cpu_stencil = NULL;
    mw_context_free(c, c->accum, &c->accum_address);
    c->accum = NULL;
}

/* The scissor box (the whole target with the test off) in target columns
 * x0..x1-1 and rows y0..y1-1, rows counted from the top. */
static void mw_ctx_scissor_rows(const mw_ctx *c, uint32_t box[4])
{
    int16_t x, y;
    uint16_t w, h;

    if (!c->state.scissor_enabled) {
        box[0] = 0U;
        box[1] = 0U;
        box[2] = c->width;
        box[3] = c->height;
        return;
    }
    mw_clip_raster_rect(c, c->state.scissor_x, c->state.scissor_y, c->state.scissor_w,
                        c->state.scissor_h, &x, &y, &w, &h);
    box[0] = (uint32_t)x;
    box[1] = c->height - (uint32_t)y - h;
    box[2] = (uint32_t)x + w;
    box[3] = c->height - (uint32_t)y;
}

/* Index of the colour buffer the rasterizer currently draws into; mirrors
 * the choice mw_ctx_bind_buffers makes. */
static uint32_t mw_active_color_index(const mw_ctx *c)
{
    return ((c->state.draw_buffer == 0x404 || c->state.draw_buffer == 0x400) &&
            c->state.target.buffer_count > 1U) ?
               c->state.target.front : c->state.target.back;
}

/* colour_rgb565[] tracks each buffer's memory layout.  The active buffer's
 * flag follows the live raster state; the others change only at a swap or
 * a conversion. */
static void mw_present_layout_note(const mw_ctx *c, uint32_t index,
                                   uint8_t before, const char *reason)
{
#ifndef MINIGL_HOST_TEST
    static uint64_t window_us;
    static uint32_t count;
    uint64_t now;

    if (index >= 3U || !c->present_queued[index])
        return;
    ++count;
    now = minigl_platform_time_us();
    if (now - window_us < 1000000ULL)
        return;
    window_us = now;
    printf("[ZZM] [present] b=%lu sub=%lu flag=%u->%u submitted=%u reason=%s n=%lu\r\n",
           (unsigned long)index, (unsigned long)c->present_submit_frame[index],
           (unsigned)before, (unsigned)c->color_rgb565[index],
           (unsigned)c->present_submit_rgb565[index], reason,
           (unsigned long)count);
    count = 0U;
#else
    (void)c;
    (void)index;
    (void)before;
    (void)reason;
#endif
}

static void mw_sync_active_format(mw_ctx *c)
{
    uint32_t index = mw_active_color_index(c);
    uint8_t before = c->color_rgb565[index];

    if (c->framebuffer.color)
        return;
    c->color_rgb565[index] = minigl_raster_present_is_rgb565() ? 1U : 0U;
    if (before != c->color_rgb565[index])
        mw_present_layout_note(c, index, before, "sync");
}

/* Make a target readable through the CPU shadow. Direct P96 targets remain
 * RGB565 in card memory, so unlike a private RasterIX buffer they cannot be
 * reinterpreted as the RGBA shadow merely by clearing the format marker. */
static int mw_finish_color_read(mw_ctx *c)
{
    /* Colour reads need completed writes, not a CPU drawable target.
     * Keep the direct target installed and read into the private shadow. */
    return !c->framebuffer.color && (c->present_select || c->stencil != NULL) &&
           c->color_direct[mw_active_color_index(c)] ?
        minigl_raster_drain() : minigl_raster_finish();
}

static int mw_buffer_cpu_visible(mw_ctx *c, uint32_t index)
{
    uint8_t before;

    if (index >= 3U || !c->color_buffers[index])
        return 0;
    before = c->color_rgb565[index];
    if (c->color_direct[index]) {
        const uint16_t *source = c->direct_color_buffers[index];
        size_t pixel;

        if (!source)
            return 0;
        /* The HP port bypasses CPU caches. Discard old clean lines only
         * when reading the GPU's pixels, never to hand them to scanout. */
        minigl_platform_cache_invalidate(NULL, (uintptr_t)source,
                                         (size_t)c->width * c->height * 2U);
        for (pixel = 0U; pixel < (size_t)c->width * c->height; pixel++) {
            uint16_t value = source[pixel];
            if (c->direct_color_be)
                value = __builtin_bswap16(value);
            uint32_t red = (value >> 11U) & 0x1fU;
            uint32_t green = (value >> 5U) & 0x3fU;
            uint32_t blue = value & 0x1fU;
            c->color_buffers[index][pixel] =
                (((red << 3U) | (red >> 2U)) << 24U) |
                (((green << 2U) | (green >> 4U)) << 16U) |
                (((blue << 3U) | (blue >> 2U)) << 8U) | 0xffU;
        }
        if (!c->present_select && c->stencil == NULL) {
            c->color_rgb565[index] = 0U;
            if (before != 0U)
                mw_present_layout_note(c, index, before, "direct_to_rgba");
        }
        return 1;
    }
    if (!c->framebuffer.color && index == mw_active_color_index(c)) {
        c->color_rgb565[index] = 0U;
        if (before != 0U)
            mw_present_layout_note(c, index, before, "finish");
        return 1;
    }
    if (!before)
        return 1;
    if (!minigl_raster_buffer_to_rgba(c->color_buffers[index],
                                      (size_t)c->width * c->height))
        return 0;
    c->color_rgb565[index] = 0U;
    mw_present_layout_note(c, index, before, "buffer_to_rgba");
    return 1;
}

/* MW_CLEAR bit 2: the clear value through the stencil write mask, within the
 * scissor box. */
static int mw_ctx_clear_stencil(mw_ctx *c)
{
    uint8_t write = (uint8_t)c->state.stencil_writemask;
    uint8_t value = (uint8_t)c->state.stencil_clear & write;
    uint32_t box[4], x, y;

    if (!mw_ctx_alloc_cpu_stencil(c))
        return 0;
    mw_ctx_scissor_rows(c, box);
    for (y = box[1]; y < box[3]; ++y) {
        uint8_t *row = c->cpu_stencil + (size_t)y * c->width;

        for (x = box[0]; x < box[2]; ++x)
            row[x] = (uint8_t)((row[x] & ~write) | value);
    }
    return 1;
}

/* MW_CLEAR bit 3: the accumulation clear value, limited to [-1, 1], within
 * the scissor box. */
static int mw_ctx_clear_accum(mw_ctx *c)
{
    float value[4];
    uint32_t box[4], x, y, k;

    if (!mw_ctx_alloc_accum(c))
        return 0;
    for (k = 0U; k < 4U; ++k) {
        float v = c->state.accum_clear[k];

        value[k] = v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v;
    }
    mw_ctx_scissor_rows(c, box);
    for (y = box[1]; y < box[3]; ++y)
        for (x = box[0]; x < box[2]; ++x)
            memcpy(c->accum + ((size_t)y * c->width + x) * 4U, value, sizeof(value));
    return 1;
}

/* MW_ACCUM within the scissor box.  GL_ACCUM and GL_LOAD read the read
 * buffer, GL_RETURN writes the draw buffer through the colour mask.  A
 * failure sets the GL error. */
static void mw_ctx_accum(mw_ctx *c, uint32_t op, float value)
{
    const uint32_t *source = NULL;
    uint32_t box[4], x, y, k;

    if (!mw_ctx_alloc_accum(c))
        return;
    mw_ctx_scissor_rows(c, box);
    if (op == MW_GL_RETURN) {
        minigl_raster_accum_return(c->accum, value, box[0], box[1], box[2], box[3]);
        mw_ctx_update_latest(c);
        return;
    }
    if (op == MW_GL_ACCUM || op == MW_GL_LOAD) {
        uint32_t read_idx = (c->state.read_buffer == 0x404 || c->state.read_buffer == 0x400) ?
                            c->state.target.front : c->state.target.back;

        if (c->state.read_buffer == 0U || !mw_finish_color_read(c) ||
            !mw_buffer_cpu_visible(c, read_idx)) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            return;
        }
        source = c->color_buffers[read_idx];
    }
    for (y = box[1]; y < box[3]; ++y) {
        for (x = box[0]; x < box[2]; ++x) {
            size_t index = (size_t)y * c->width + x;
            float *a = c->accum + index * 4U;

            for (k = 0U; k < 4U; ++k) {
                float color = source != NULL ?
                    (float)((source[index] >> (24U - 8U * k)) & 0xffU) / 255.0f : 0.0f;

                switch (op) {
                case MW_GL_ACCUM: a[k] += value * color; break;
                case MW_GL_LOAD: a[k] = value * color; break;
                case MW_GL_MULT: a[k] *= value; break;
                default: a[k] += value; break; /* GL_ADD */
                }
            }
        }
    }
}

static mw_renderbuffer **mw_renderbuffer_slot(mw_ctx *c, uint32_t name)
{
    mw_renderbuffer **slot = &c->renderbuffers;
    while (*slot && (*slot)->name != name)
        slot = &(*slot)->next;
    return slot;
}

static uint32_t mw_define_renderbuffer(mw_ctx *c, const uint8_t *p)
{
    uint32_t name = mw_be32(p), internal = mw_be32(p + 4);
    mw_renderbuffer **slot = mw_renderbuffer_slot(c, name);
    mw_renderbuffer *rb = *slot;
    uint32_t address = 0U;
    void *data;
    uint8_t depth_bits, rgb_only;
    uint32_t width, height;

    if (rb && (rb == c->framebuffer.depth ||
               (c->framebuffer.kind == 2U && name == c->framebuffer.name)))
        return MW_GL_INVALID_OPERATION;
    if (internal == 0U) {
        if (rb) {
            *slot = rb->next;
            mw_context_free_image(c, rb->data, &rb->address, mw_renderbuffer_bytes(rb));
            free(rb);
        }
        return 0U;
    }

    width = mw_be32(p + 8);
    height = mw_be32(p + 12);
    rgb_only = internal == 0x8051U;
    depth_bits = internal == 0x81a5U ? 16U : internal == 0x81a6U ? 24U : 0U;
    data = mw_context_alloc_uninitialized(c, width * height * (depth_bits ? depth_bits / 8U : 4U),
                                           &address);
    if (!data)
        return MW_GL_OUT_OF_MEMORY;
    if (rb) {
        mw_context_free_image(c, rb->data, &rb->address, mw_renderbuffer_bytes(rb));
    } else {
        rb = calloc(1, sizeof(*rb));
        if (!rb) {
            mw_context_free(c, data, &address);
            return MW_GL_OUT_OF_MEMORY;
        }
        *slot = rb;
    }
    rb->name = name;
    rb->width = width;
    rb->height = height;
    if (rgb_only) {
        uint32_t *pixels = data;
        const uint32_t opaque_black = mw_texmgr_apply_class(0U, ZZ9K_MGL_TEXCLASS_RGB);

        /* The first destination read must see alpha one, even before a clear. */
        for (uint32_t i = 0, count = width * height; i < count; ++i)
            pixels[i] = opaque_black;
    }
    rb->depth_bits = depth_bits;
    rb->rgb_only = rgb_only;
    rb->data = data;
    rb->address = address;
    return 0U;
}

static int mw_is_color_attachment(const mw_ctx *c, uint32_t name)
{
    return c->framebuffer.kind == 1U && c->framebuffer.name == name;
}

static void mw_copy_to_texture(mw_texture *t, uint32_t level, uint32_t xoffset, uint32_t yoffset,
                               int32_t x, int32_t y, uint32_t w, uint32_t h,
                               const uint32_t *source, uint32_t sw, uint32_t sh)
{
    uint32_t format = mw_texmgr_render_format(t, level);
    int row_copy = !format && x >= 0 && (uint64_t)x + w <= sw;

    for (uint32_t r = 0; r < h; ++r) {
        int64_t sy = (int64_t)sh - 1 - ((int64_t)y + r);
        uint32_t *dst = t->pixels[level] + (size_t)(yoffset + r) * t->widths[level] + xoffset;

        if (row_copy && sy >= 0 && sy < sh) {
            memcpy(dst, source + (size_t)sy * sw + (size_t)x, w * sizeof(*dst));
            continue;
        }
        for (uint32_t col = 0; col < w; ++col) {
            int64_t sx = (int64_t)x + col;
            uint32_t px = 0;

            if (sy >= 0 && sy < sh && sx >= 0 && sx < sw)
                px = source[(size_t)sy * sw + (size_t)sx];
            dst[col] = format ? mw_texmgr_render_texel(format, px) : px;
        }
    }
}

/* Make the completed image visible to both samplers before the next draw.
 * The CPU target has top-down rows; level zero has GL's bottom row first. */
static uint32_t mw_flush_framebuffer_texture(mw_ctx *c)
{
    mw_framebuffer *fb = &c->framebuffer;
    mw_texture *t;

    if (fb->kind != 1U || !fb->dirty)
        return 0U;
    t = mw_texmgr_find(&c->texmgr, fb->name);
    for (uint32_t row = 0; row < fb->height; ++row)
        memcpy(t->pixels[0] + (size_t)row * fb->width,
               fb->color + (size_t)(fb->height - 1U - row) * fb->width,
               (size_t)fb->width * sizeof(*fb->color));
    t->framebuffer_levels |= 1U;
    t->stale = 1U;
    if (!mw_raster_upload_level(t, 0U))
        return MW_GL_OUT_OF_MEMORY;
    fb->dirty = 0U;
    return 0U;
}

/* Keep a window colour page leased for direct presentation in its original
 * layout. The depth buffer must be CPU-order before its address changes. */
static int mw_ctx_suspend_window(mw_ctx *c)
{
    if (!minigl_raster_drain())
        return 0;
    if (c->color_direct[mw_active_color_index(c)]) {
        mw_sync_active_format(c);
        return minigl_raster_suspend_direct_target();
    }
    if (!minigl_raster_finish())
        return 0;
    mw_sync_active_format(c);
    return 1;
}

static void mw_ctx_restore_window_layout(mw_ctx *c)
{
    uint32_t index = mw_active_color_index(c);
    minigl_raster_target_discard(c->color_direct[index] || c->color_rgb565[index]);
}

/* Presentation and capture work on the window without committing or
 * replacing the framebuffer's attachments. */
static int mw_ctx_enter_window(mw_ctx *c, uint32_t **offscreen)
{
    *offscreen = c->framebuffer.color;
    if (!*offscreen)
        return 1;
    c->framebuffer.color = NULL;
    if (!mw_ctx_bind_buffers(c)) {
        c->framebuffer.color = *offscreen;
        return 0;
    }
    mw_ctx_restore_window_layout(c);
    mw_ctx_sync_to_raster(c);
    return 1;
}

static int mw_ctx_leave_window(mw_ctx *c, uint32_t *offscreen)
{
    int ok;

    if (!offscreen)
        return 1;
    ok = mw_ctx_suspend_window(c);
    c->framebuffer.color = offscreen;
    if (!ok || !mw_ctx_bind_buffers(c))
        return 0;
    mw_ctx_sync_to_raster(c);
    return 1;
}

/* Copy a texture rectangle to the top-down CPU attachment. */
static void mw_load_framebuffer_texture(const mw_framebuffer *fb, const mw_texture *t,
                                        uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    /* Uploads may hold texels at higher precision than the render target. */
    for (uint32_t row = y; row < y + height; ++row) {
        uint32_t *dst = fb->color + (size_t)(fb->height - 1U - row) * fb->width + x;
        const uint32_t *src = t->pixels[0] + (size_t)row * fb->width + x;

        if (fb->color_format) {
            for (uint32_t col = 0; col < width; ++col)
                dst[col] = mw_texmgr_render_texel(fb->color_format, src[col]);
        } else {
            memcpy(dst, src, (size_t)width * sizeof(*dst));
        }
    }
}

static uint32_t mw_bind_framebuffer(mw_ctx *c, const uint8_t *p)
{
    mw_framebuffer fb = {0}, previous;
    mw_texture *t = NULL;
    uint32_t depth_name = mw_be32(p + 16), address = 0U, size = 0U, error;
    uint32_t *scratch = c->framebuffer_scratch;
    int new_scratch = 0;

    fb.kind = mw_be32(p);
    fb.name = mw_be32(p + 4);
    fb.width = mw_be32(p + 20);
    fb.height = mw_be32(p + 24);

    if (depth_name) {
        fb.depth = *mw_renderbuffer_slot(c, depth_name);
        if (!fb.depth || !fb.depth->depth_bits ||
            fb.depth->width != fb.width || fb.depth->height != fb.height)
            return MW_GL_INVALID_OPERATION;
    }
    if (fb.kind == 1U) {
        t = mw_texmgr_find(&c->texmgr, fb.name);
        if (!t || t->target != MW_TEXTURE_TARGET_2D || !t->pixels[0] ||
            t->widths[0] != fb.width || t->heights[0] != fb.height)
            return MW_GL_INVALID_OPERATION;
    } else if (fb.kind == 2U) {
        const mw_renderbuffer *rb = *mw_renderbuffer_slot(c, fb.name);
        if (!rb || rb->depth_bits || rb->width != fb.width || rb->height != fb.height)
            return MW_GL_INVALID_OPERATION;
        fb.color = rb->data;
        if (rb->rgb_only)
            fb.color_format = (uint32_t)ZZ9K_MGL_TEXCLASS_RGB << 16U;
    }

    if (c->framebuffer.color && !minigl_raster_drain())
        return MW_GL_INVALID_OPERATION;
    error = mw_flush_framebuffer_texture(c);
    if (error)
        return error;

    if (t) {
        size = fb.width * fb.height * sizeof(*scratch);
        if (size > c->framebuffer_scratch_bytes) {
            scratch = mw_context_alloc_uninitialized(c, size, &address);
            if (!scratch)
                return MW_GL_OUT_OF_MEMORY;
            new_scratch = 1;
        }
        fb.color = scratch;
        fb.color_format = mw_texmgr_render_format(t, 0U);
    }

    previous = c->framebuffer;
    if (!previous.color && fb.color && !mw_ctx_suspend_window(c)) {
        if (new_scratch)
            mw_context_free(c, scratch, &address);
        return MW_GL_INVALID_OPERATION;
    }
    c->framebuffer = fb;
    if (!mw_ctx_bind_buffers(c)) {
        c->framebuffer = previous;
        if (mw_ctx_bind_buffers(c) && !previous.color)
            mw_ctx_restore_window_layout(c);
        if (new_scratch)
            mw_context_free(c, scratch, &address);
        return MW_GL_INVALID_OPERATION;
    }
    if (new_scratch) {
        mw_context_free_image(c, c->framebuffer_scratch, &c->framebuffer_scratch_address,
                              c->framebuffer_scratch_bytes);
        c->framebuffer_scratch = scratch;
        c->framebuffer_scratch_address = address;
        c->framebuffer_scratch_bytes = size;
    }
    if (t) {
        mw_load_framebuffer_texture(&fb, t, 0U, 0U, fb.width, fb.height);
    } else if (previous.color && !fb.color) {
        mw_ctx_restore_window_layout(c);
    }
    mw_ctx_sync_to_raster(c);
    return 0U;
}

static uint32_t mw_generate_mipmap(mw_ctx *c, uint32_t name, uint32_t target)
{
    int cube = target == MW_GL_TEXTURE_CUBE_MAP;
    uint32_t error;

    for (unsigned face = 0; face < (cube ? MW_CUBE_FACES : 1U); ++face) {
        const mw_texture *t = mw_texmgr_find_face(&c->texmgr, name, face);
        if (!t || t->target != (cube ? MW_TEXTURE_TARGET_CUBE : MW_TEXTURE_TARGET_2D) || !t->pixels[0])
            return MW_GL_INVALID_OPERATION;
    }
    if (mw_is_color_attachment(c, name)) {
        error = mw_flush_framebuffer_texture(c);
        if (error)
            return error;
    }
    for (unsigned face = 0; face < (cube ? MW_CUBE_FACES : 1U); ++face) {
        mw_texture *t = mw_texmgr_find_face(&c->texmgr, name, face);
        if (!mw_texmgr_generate_mips_from_zero(&c->texmgr, t))
            return MW_GL_OUT_OF_MEMORY;
        minigl_raster_drop_mip_levels_face(name, mw_raster_face(t), 0U);
        if (!mw_upload_mips(t, 1U))
            return MW_GL_OUT_OF_MEMORY;
    }
    return 0U;
}

static int mw_execute_command_body(void *user, const mw_command *cmd, int wire_validated)
{
    mw_ctx *c = (mw_ctx *)user;
    const uint8_t *p = cmd->payload;

    switch (cmd->opcode) {
    case MW_TARGET: {
        uint32_t w = mw_be32(p);
        uint32_t h = mw_be32(p + 4);
        uint32_t buf_count = mw_be32(p + 8);
        uint32_t depth_bits = mw_be32(p + 12);
        uint32_t pres_w = mw_be32(p + 16);
        uint32_t pres_h = mw_be32(p + 20);
        uint32_t *new_colors[3] = { NULL, NULL, NULL };
        uint32_t *old_colors[3];
        uint8_t *new_depth = NULL;
        uint8_t *old_depth;
        uint32_t new_color_addresses[3] = { 0U, 0U, 0U };
        uint32_t old_color_addresses[3];
        uint32_t new_depth_address = 0U;
        uint32_t old_depth_address;
        uint32_t old_width = c->width;
        uint32_t old_height = c->height;
        uint32_t old_target_width = c->state.target.width;
        uint32_t old_target_height = c->state.target.height;
        uint32_t old_buffer_count = c->state.target.buffer_count;
        int32_t old_viewport_x = c->state.viewport_x;
        int32_t old_viewport_y = c->state.viewport_y;
        uint32_t old_viewport_w = c->state.viewport_w;
        uint32_t old_viewport_h = c->state.viewport_h;
        int resize = w != c->width || h != c->height;
        int rebind = resize || buf_count != c->state.target.buffer_count;
        int i;

        /* App colour pages can rotate, but one stencil attachment owns this
         * geometry until close. Leave all targets intact on resize. */
        if (resize && c->stencil != NULL) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (rebind && !minigl_raster_finish()) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (resize) {
            for (i = 0; i < 3; ++i) {
                old_colors[i] = c->color_buffers[i];
                old_color_addresses[i] = c->color_buffer_addresses[i];
                new_colors[i] = (uint32_t *)mw_context_alloc(
                    c, w * h * sizeof(*new_colors[i]), &new_color_addresses[i]);
                if (!new_colors[i])
                    goto target_allocation_failed;
                for (size_t px = 0; px < (size_t)w * h; ++px)
                    new_colors[i][px] = 0x000000ffU;
            }
            old_depth = c->depth_buffer;
            old_depth_address = c->depth_buffer_address;
            new_depth = (uint8_t *)mw_context_alloc(
                c, w * h * 4U, &new_depth_address);
            if (!new_depth)
                goto target_allocation_failed;
            for (i = 0; i < 3; ++i) {
                c->color_buffers[i] = new_colors[i];
                c->color_buffer_addresses[i] = new_color_addresses[i];
            }
            c->depth_buffer = new_depth;
            c->depth_buffer_address = new_depth_address;
            c->width = w;
            c->height = h;
            c->state.target.width = w;
            c->state.target.height = h;
            c->state.viewport_x = 0;
            c->state.viewport_y = 0;
            c->state.viewport_w = w;
            c->state.viewport_h = h;
            /* The stencil and accumulation buffers follow the new size when
             * they are next needed. */
            mw_ctx_free_cpu_attachments(c);
        }
        c->state.target.buffer_count = buf_count;
        if (rebind && !mw_ctx_bind_buffers(c)) {
            if (resize) {
                for (i = 0; i < 3; ++i) {
                    c->color_buffers[i] = old_colors[i];
                    c->color_buffer_addresses[i] = old_color_addresses[i];
                }
                c->depth_buffer = old_depth;
                c->depth_buffer_address = old_depth_address;
                c->width = old_width;
                c->height = old_height;
                c->state.target.width = old_target_width;
                c->state.target.height = old_target_height;
                c->state.viewport_x = old_viewport_x;
                c->state.viewport_y = old_viewport_y;
                c->state.viewport_w = old_viewport_w;
                c->state.viewport_h = old_viewport_h;
            }
            c->state.target.buffer_count = old_buffer_count;
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto target_rebind_failed;
        }
        if (resize) {
            for (i = 0; i < 3; ++i)
                mw_context_free(c, old_colors[i], &old_color_addresses[i]);
            mw_context_free(c, old_depth, &old_depth_address);
        }
        c->state.target.depth_bits = depth_bits;
        c->state.target.present_width = pres_w;
        c->state.target.present_height = pres_h;
        /* A one-buffer target has one storage slot: make all front, back,
         * and latest references name it before later draw/read commands. */
        if (buf_count == 1U) {
            c->state.target.front = c->state.target.back;
            c->state.target.latest = c->state.target.back;
        }
        break;

target_rebind_failed:
        for (i = 0; i < 3; ++i)
            mw_context_free(c, new_colors[i], &new_color_addresses[i]);
        mw_context_free(c, new_depth, &new_depth_address);
        goto command_complete;

target_allocation_failed:
        for (i = 0; i < 3; ++i)
            mw_context_free(c, new_colors[i], &new_color_addresses[i]);
        mw_context_free(c, new_depth, &new_depth_address);
        mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
        goto command_complete;
    }

    case MW_CLEAR: {
        uint32_t mask = mw_be32(p);
        uint32_t raster_mask = (mask & 1U ? 0x4000U : 0U) | (mask & 2U ? 0x100U : 0U);
        float r = mw_bef(p + 4);
        float g = mw_bef(p + 8);
        float b = mw_bef(p + 12);
        float a = mw_bef(p + 16);
        float depth_f = mw_bef(p + 20);
        uint32_t color_rgba = mw_color_from_floats(r, g, b, a);
        uint32_t depth_val = (uint32_t)(depth_f < 0.0f ? 0.0f : depth_f > 1.0f ? 16777215.0f : depth_f * 16777215.0f);

        c->state.clear_color[0] = r;
        c->state.clear_color[1] = g;
        c->state.clear_color[2] = b;
        c->state.clear_color[3] = a;
        c->state.clear_depth = depth_f;

        if (!mw_ctx_bind_buffers(c) && (c->framebuffer.color || c->stencil != NULL)) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        mw_ctx_sync_to_raster(c);
        minigl_raster_clear(raster_mask, color_rgba, depth_val);
        if (c->stencil != NULL && minigl_raster_take_required_hardware_error()) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (!c->framebuffer.color || (mask & 1U))
            mw_ctx_update_latest(c);
        if (!c->framebuffer.color) {
            if ((mask & 4U) && !mw_ctx_clear_stencil(c))
                goto command_complete;
            if ((mask & 8U) && !mw_ctx_clear_accum(c))
                goto command_complete;
        }
        break;
    }

    case MW_STATE: {
        uint32_t key = mw_be32(p);
        const uint8_t *v = p + 8;
        mw_state *s = &c->state;

        switch (key) {
        case MW_DEPTH_TEST: s->depth_test = (uint8_t)(mw_be32(v) != 0); break;
        case MW_DEPTH_FUNC: s->depth_func = mw_be32(v); break;
        case MW_DEPTH_MASK: s->depth_mask = (uint8_t)(mw_be32(v) != 0); break;
        case MW_DEPTH_RANGE: s->depth_range_near = mw_bef(v); s->depth_range_far = mw_bef(v + 4); break;
        case MW_BLEND: s->blend_enabled = (uint8_t)(mw_be32(v) != 0); break;
        case MW_BLEND_FACTORS:
            s->blend_src_rgb = mw_be32(v); s->blend_dst_rgb = mw_be32(v + 4);
            s->blend_src_alpha = mw_be32(v + 8); s->blend_dst_alpha = mw_be32(v + 12);
            break;
        case MW_BLEND_EQUATION: s->blend_equation = mw_be32(v); break;
        case MW_ALPHA_TEST: s->alpha_test = (uint8_t)(mw_be32(v) != 0); break;
        case MW_ALPHA_FUNC: s->alpha_func = mw_be32(v); s->alpha_ref = mw_bef(v + 4); break;
        case MW_CULL: s->cull_enabled = (uint8_t)(mw_be32(v) != 0); break;
        case MW_CULL_FACE: s->cull_face = mw_be32(v); break;
        case MW_FRONT_FACE: s->front_face = mw_be32(v); break;
        case MW_SCISSOR: s->scissor_enabled = (uint8_t)(mw_be32(v) != 0); break;
        case MW_SCISSOR_BOX:
            s->scissor_x = (int32_t)mw_be32(v); s->scissor_y = (int32_t)mw_be32(v + 4);
            s->scissor_w = mw_be32(v + 8); s->scissor_h = mw_be32(v + 12);
            break;
        case MW_COLOR_MASK:
            s->color_mask[0] = (uint8_t)(mw_be32(v) != 0);
            s->color_mask[1] = (uint8_t)(mw_be32(v + 4) != 0);
            s->color_mask[2] = (uint8_t)(mw_be32(v + 8) != 0);
            s->color_mask[3] = (uint8_t)(mw_be32(v + 12) != 0);
            break;
        case MW_POLYGON_OFFSET:
            s->polygon_offset_factor = mw_bef(v); s->polygon_offset_units = mw_bef(v + 4);
            break;
        case MW_OFFSET_FILL: s->offset_fill = (uint8_t)(mw_be32(v) != 0); break;
        case MW_OFFSET_LINE: s->offset_line = (uint8_t)(mw_be32(v) != 0); break;
        case MW_OFFSET_POINT: s->offset_point = (uint8_t)(mw_be32(v) != 0); break;
        case MW_LINE_WIDTH: s->line_width = mw_bef(v); break;
        case MW_POINT_SIZE: s->point_size = mw_bef(v); break;
        case MW_SHADE_MODEL: s->shade_model = mw_be32(v); break;
        case MW_FOG: s->fog_enabled = (uint8_t)(mw_be32(v) != 0); break;
        case MW_FOG_MODE: s->fog_mode = mw_be32(v); break;
        case MW_FOG_PARAMS:
            s->fog_density = mw_bef(v); s->fog_start = mw_bef(v + 4); s->fog_end = mw_bef(v + 8);
            break;
        case MW_FOG_COLOR: {
            int k; for (k = 0; k < 4; ++k) s->fog_color[k] = mw_bef(v + k * 4);
            break;
        }
        case MW_TEXTURE_STAGE: {
            uint32_t unit = mw_be32(v);
            if (unit < MW_TEXTURE_UNITS) {
                s->stages[unit].name = mw_be32(v + 4);
                s->stages[unit].enabled = (uint8_t)mw_be32(v + 8);
                s->stages[unit].environment = mw_be32(v + 12);
            }
            break;
        }
        case MW_DRAW_BUFFER: {
            uint32_t draw_buffer = mw_be32(v);
            uint32_t old_draw_buffer = s->draw_buffer;
            uint32_t old_latest = s->target.latest;

            if (draw_buffer == old_draw_buffer)
                break;
            if (c->framebuffer.color) {
                s->draw_buffer = draw_buffer;
                break;
            }
            if (!minigl_raster_finish()) {
                mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                goto command_complete;
            }
            s->draw_buffer = draw_buffer;
            mw_ctx_update_latest(c);
            if (!mw_ctx_bind_buffers(c)) {
                s->draw_buffer = old_draw_buffer;
                s->target.latest = old_latest;
                mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                goto command_complete;
            }
            break;
        }
        case MW_READ_BUFFER: s->read_buffer = mw_be32(v); break;
        case MW_DITHER: s->dither = (uint8_t)(mw_be32(v) != 0); break;
        case MW_POINT_SMOOTH: s->point_smooth = (uint8_t)(mw_be32(v) != 0); break;
        case MW_VIEWPORT:
            s->viewport_x = (int32_t)mw_be32(v); s->viewport_y = (int32_t)mw_be32(v + 4);
            s->viewport_w = mw_be32(v + 8); s->viewport_h = mw_be32(v + 12);
            break;
        case MW_Z_OFFSET: s->z_offset = mw_bef(v); break;
        case MW_PERSPECTIVE: s->perspective = (uint8_t)(mw_be32(v) != 0); break;
        case MW_MODELVIEW: {
            int k; for (k = 0; k < 16; ++k) s->modelview[k] = mw_bef(v + k * 4);
            mw_state_update_normal_matrix(s);
            mw_state_update_mvp(s);
            break;
        }
        case MW_VERTEX_BLEND:
            c->blend.units = (uint8_t)mw_be32(v);
            c->blend.use_palette = (uint8_t)mw_be32(v + 4);
            break;
        case MW_BLEND_MODELVIEW:
        case MW_PALETTE_MATRIX: {
            uint32_t index = mw_be32(v);
            mw_blend_matrix *matrix = key == MW_PALETTE_MATRIX ?
                &c->blend.palette[index] : &c->blend.modelview[index - 1U];

            for (unsigned i = 0; i < 16U; ++i)
                matrix->eye[i] = mw_bef(v + 4U + i * 4U);
            mw_matrix_normal(matrix->normal, matrix->eye);
            matrix->defined = 1U;
            break;
        }
        case MW_TEXGEN0:
        case MW_TEXGEN1: {
            uint32_t u = (key == MW_TEXGEN0 ? 0 : 1);
            s->texgen[u].s_enabled = (uint8_t)(mw_be32(v) != 0);
            s->texgen[u].t_enabled = (uint8_t)(mw_be32(v + 4) != 0);
            s->texgen[u].s_mode = mw_be32(v + 8);
            s->texgen[u].t_mode = mw_be32(v + 12);
            /* The v9 words carry S and T only: R and Q generation stay off. */
            s->texgen[u].r_enabled = 0U;
            s->texgen[u].q_enabled = 0U;
            int k;
            for (k = 0; k < 4; ++k) {
                s->texgen[u].obj_plane_s[k] = mw_bef(v + (4 + k) * 4);
                s->texgen[u].obj_plane_t[k] = mw_bef(v + (8 + k) * 4);
                s->texgen[u].eye_plane_s[k] = mw_bef(v + (12 + k) * 4);
                s->texgen[u].eye_plane_t[k] = mw_bef(v + (16 + k) * 4);
            }
            break;
        }
        case MW_TEXGEN_UNIT: {
            uint32_t u = mw_be32(v);
            mw_texgen_state *g;
            int k;
            if (u >= MW_TEXTURE_UNITS)
                break;
            g = &s->texgen[u];
            g->s_enabled = (uint8_t)(mw_be32(v + 4) != 0);
            g->t_enabled = (uint8_t)(mw_be32(v + 8) != 0);
            g->r_enabled = (uint8_t)(mw_be32(v + 12) != 0);
            g->q_enabled = (uint8_t)(mw_be32(v + 16) != 0);
            g->s_mode = mw_be32(v + 20);
            g->t_mode = mw_be32(v + 24);
            g->r_mode = mw_be32(v + 28);
            g->q_mode = mw_be32(v + 32);
            for (k = 0; k < 4; ++k) {
                g->obj_plane_s[k] = mw_bef(v + (9 + k) * 4);
                g->obj_plane_t[k] = mw_bef(v + (13 + k) * 4);
                g->obj_plane_r[k] = mw_bef(v + (17 + k) * 4);
                g->obj_plane_q[k] = mw_bef(v + (21 + k) * 4);
                g->eye_plane_s[k] = mw_bef(v + (25 + k) * 4);
                g->eye_plane_t[k] = mw_bef(v + (29 + k) * 4);
                g->eye_plane_r[k] = mw_bef(v + (33 + k) * 4);
                g->eye_plane_q[k] = mw_bef(v + (37 + k) * 4);
            }
            break;
        }
        case MW_PROJECTION: {
            int k; for (k = 0; k < 16; ++k) s->projection[k] = mw_bef(v + k * 4);
            mw_state_update_mvp(s);
            break;
        }
        case MW_TEXTURE_MATRIX0: {
            int k; for (k = 0; k < 16; ++k) s->texture_matrix[0][k] = mw_bef(v + k * 4);
            break;
        }
        case MW_TEXTURE_MATRIX1: {
            int k; for (k = 0; k < 16; ++k) s->texture_matrix[1][k] = mw_bef(v + k * 4);
            break;
        }
        case MW_TEXTURE_MATRIX_UNIT: {
            uint32_t u = mw_be32(v);
            int k;
            if (u >= MW_TEXTURE_UNITS)
                break;
            for (k = 0; k < 16; ++k) s->texture_matrix[u][k] = mw_bef(v + (1 + k) * 4);
            break;
        }
        case MW_LIGHTING: s->lighting_enabled = (uint8_t)(mw_be32(v) != 0); break;
        case MW_LIGHT: {
            uint32_t idx = mw_be32(v);
            if (idx < 8) {
                int k;
                s->lights[idx].enabled = (uint8_t)(mw_be32(v + 4) != 0);
                for (k = 0; k < 4; ++k) s->lights[idx].ambient[k] = mw_bef(v + (2 + k) * 4);
                for (k = 0; k < 4; ++k) s->lights[idx].diffuse[k] = mw_bef(v + (6 + k) * 4);
                for (k = 0; k < 4; ++k) s->lights[idx].specular[k] = mw_bef(v + (10 + k) * 4);
                for (k = 0; k < 4; ++k) s->lights[idx].position[k] = mw_bef(v + (14 + k) * 4);
                for (k = 0; k < 3; ++k) s->lights[idx].spot_direction[k] = mw_bef(v + (18 + k) * 4);
                s->lights[idx].spot_exponent = mw_bef(v + 21 * 4);
                s->lights[idx].spot_cutoff = mw_bef(v + 22 * 4);
                s->lights[idx].constant = mw_bef(v + 23 * 4);
                s->lights[idx].linear = mw_bef(v + 24 * 4);
                s->lights[idx].quadratic = mw_bef(v + 25 * 4);
            }
            break;
        }
        case MW_LIGHT_MODEL: {
            int k;
            for (k = 0; k < 4; ++k) s->light_model_ambient[k] = mw_bef(v + k * 4);
            s->light_model_local_viewer = (uint8_t)(mw_be32(v + 16) != 0);
            s->light_model_two_side = (uint8_t)(mw_be32(v + 20) != 0);
            break;
        }
        case MW_MATERIAL: {
            uint32_t face = mw_be32(v);
            if (face < 2) {
                int k;
                for (k = 0; k < 4; ++k) s->materials[face].ambient[k] = mw_bef(v + (1 + k) * 4);
                for (k = 0; k < 4; ++k) s->materials[face].diffuse[k] = mw_bef(v + (5 + k) * 4);
                for (k = 0; k < 4; ++k) s->materials[face].specular[k] = mw_bef(v + (9 + k) * 4);
                for (k = 0; k < 4; ++k) s->materials[face].emission[k] = mw_bef(v + (13 + k) * 4);
                s->materials[face].shininess = mw_bef(v + 17 * 4);
            }
            break;
        }
        case MW_COLOR_MATERIAL:
            s->color_material_enabled = (uint8_t)(mw_be32(v) != 0);
            s->color_material_face = mw_be32(v + 4);
            s->color_material_mode = mw_be32(v + 8);
            break;
        case MW_NORMALIZE: s->normalize_enabled = (uint8_t)(mw_be32(v) != 0); break;
        case MW_TEXTURE_ENV_COLOR: {
            uint32_t unit = mw_be32(v);
            if (unit < MW_TEXTURE_UNITS) {
                int k; for (k = 0; k < 4; ++k) s->stages[unit].env_color[k] = mw_bef(v + (1 + k) * 4);
            }
            break;
        }
        case MW_TEXTURE_COMBINE: {
            mw_stage_state *stage;
            int k;
            if (mw_be32(v) >= MW_TEXTURE_UNITS)
                break;
            stage = &s->stages[mw_be32(v)];
            stage->combine_rgb = mw_be32(v + 4);
            stage->combine_alpha = mw_be32(v + 8);
            for (k = 0; k < 3; ++k) {
                stage->src_rgb[k] = mw_be32(v + 12 + k * 4);
                stage->src_alpha[k] = mw_be32(v + 24 + k * 4);
                stage->operand_rgb[k] = mw_be32(v + 36 + k * 4);
                stage->operand_alpha[k] = mw_be32(v + 48 + k * 4);
            }
            stage->rgb_scale = mw_bef(v + 60);
            stage->alpha_scale = mw_bef(v + 64);
            break;
        }
        case MW_TEXTURE_LOD_BIAS:
            if (mw_be32(v) < MW_TEXTURE_UNITS)
                s->stages[mw_be32(v)].lod_bias = mw_bef(v + 4);
            break;
        case MW_LIGHT_MODEL_COLOR_CONTROL:
            s->separate_specular = (uint8_t)(mw_be32(v) == MW_GL_SEPARATE_SPECULAR_COLOR);
            break;
        case MW_TEXCOORD_CURRENT: {
            float *current;
            int k;
            if (mw_be32(v) >= MW_TEXTURE_UNITS)
                break;
            current = s->texcoord_current[mw_be32(v)];
            for (k = 0; k < 4; ++k) current[k] = mw_bef(v + (1 + k) * 4);
            break;
        }
        case MW_CLIP_PLANE: {
            uint32_t plane = mw_be32(v);
            int k;

            if (plane >= MW_USER_CLIP_PLANES)
                break;
            for (k = 0; k < 4; ++k)
                s->user_clip_plane[plane][k] = mw_bef(v + 8 + k * 4);
            if (mw_be32(v + 4))
                s->user_clip_mask |= (uint8_t)(1U << plane);
            else
                s->user_clip_mask &= (uint8_t)~(1U << plane);
            break;
        }
        case MW_STENCIL_TEST: s->stencil_test = (uint8_t)(mw_be32(v) != 0); break;
        case MW_STENCIL_FUNC:
            s->stencil_func = mw_be32(v);
            s->stencil_ref = (int32_t)mw_be32(v + 4);
            s->stencil_value_mask = mw_be32(v + 8);
            break;
        case MW_STENCIL_OP:
            s->stencil_fail = mw_be32(v);
            s->stencil_zfail = mw_be32(v + 4);
            s->stencil_zpass = mw_be32(v + 8);
            break;
        case MW_STENCIL_WRITEMASK: s->stencil_writemask = mw_be32(v); break;
        case MW_STENCIL_CLEAR: s->stencil_clear = mw_be32(v); break;
        case MW_LOGIC_OP:
            s->logic_op_enabled = (uint8_t)(mw_be32(v) != 0);
            s->logic_op = mw_be32(v + 4);
            break;
        case MW_POLYGON_STIPPLE: {
            int k;
            s->polygon_stipple_enabled = (uint8_t)(mw_be32(v) != 0);
            for (k = 0; k < 32; ++k) s->polygon_stipple[k] = mw_be32(v + (1 + k) * 4);
            break;
        }
        case MW_ACCUM_CLEAR: {
            int k;
            for (k = 0; k < 4; ++k) s->accum_clear[k] = mw_bef(v + k * 4);
            break;
        }
        case MW_SHARED_PALETTE: {
            uint8_t shared = (uint8_t)(mw_be32(v) != 0);

            /* Textures with their own palette switch between it and the
             * shared one. */
            if (shared != s->shared_palette) {
                s->shared_palette = shared;
                if (!mw_ctx_reexpand(c, MW_EXPAND_OWNERS, NULL))
                    goto command_complete;
            }
            break;
        }
        default:
            break;
        }
        mw_ctx_sync_to_raster(c);
        break;
    }

    case MW_RENDERBUFFER:
        mw_ctx_set_error(c, mw_define_renderbuffer(c, p));
        break;
    case MW_FRAMEBUFFER:
        mw_ctx_set_error(c, mw_bind_framebuffer(c, p));
        break;
    case MW_GENERATE_MIPMAP:
        mw_ctx_set_error(c, mw_generate_mipmap(c, mw_be32(p), mw_be32(p + 4)));
        break;
    case MW_TEXTURE_BORDER_COLOR: {
        uint32_t name = mw_be32(p);
        mw_texture *t = mw_texmgr_get_or_create(&c->texmgr, name);
        uint32_t border = 0U;
        uint8_t nonzero = 0U;

        if (!t) {
            mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
            goto command_complete;
        }
        for (unsigned u = 0; u < 4U; ++u) {
            float value = mw_bef(p + 4U + u * 4U);
            border = (border << 8U) | (uint32_t)(value * 255.0f + 0.5f);
            nonzero |= (uint8_t)(value != 0.0f);
        }
        t->border_color = border;
        t->border_nonzero = nonzero;
        if (t->target == MW_TEXTURE_TARGET_CUBE) {
            for (unsigned face = 1U; face < MW_CUBE_FACES; ++face) {
                mw_texture *image = mw_texmgr_find_face(&c->texmgr, name, face);
                if (image) {
                    image->border_color = border;
                    image->border_nonzero = nonzero;
                }
            }
        }
        mw_raster_sampler(t);
        break;
    }

    case MW_TEXTURE_IMAGE_RAW:
    case MW_TEXTURE_CUBE_IMAGE_RAW: {
        /* The cube form is the 2D record with its name followed by a face. */
        int cube = cmd->opcode == MW_TEXTURE_CUBE_IMAGE_RAW;
        const uint8_t *r = cube ? p + 4 : p;
        uint32_t name = mw_be32(p);
        uint32_t face = cube ? mw_be32(p + 4) : 0U;
        uint32_t level = mw_be32(r + 4);
        uint32_t width = mw_be32(r + 12);
        uint32_t height = mw_be32(r + 16);
        uint32_t palette_width;
        const uint8_t (*palette)[4] = mw_ctx_palette_for(c, name, &palette_width);
        mw_texture *t;

        if (level == 0U && mw_is_color_attachment(c, name)) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (!(cube ? mw_texmgr_cube_image_raw(&c->texmgr, p, cmd->bytes, palette, palette_width)
                   : mw_texmgr_image_raw(&c->texmgr, p, cmd->bytes, palette, palette_width))) {
            mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
            goto command_complete;
        }

        t = mw_texmgr_find_face(&c->texmgr, name, face);
        /* With GL_GENERATE_MIPMAP a base level image replaces the whole chain:
         * drop the rasterizer's deeper levels, then push the regenerated
         * ones, as the subimage handler does. Other uploads leave the
         * remaining levels alone, as GL specifies. */
        if (t && mw_texmgr_generates(t, level))
            minigl_raster_drop_mip_levels_face(name, cube ? face : MINIGL_RASTER_FACE_2D,
                                               (uint16_t)level);
        if (!t || !t->pixels[level] || !mw_raster_upload_level(t, level)) {
            if (t)
                t->stale = 1U;
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (t->target == MW_TEXTURE_TARGET_CUBE)
            mw_raster_sampler(t);
        if (mw_texmgr_generates(t, level) && !mw_upload_generated_mips(c, t)) {
            mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
            goto command_complete;
        }
        mw_ctx_diag_upload(c, r, (uint32_t)cmd->bytes, t, name, level, width, height, 0);
        break;
    }

    case MW_TEXTURE_SUB_RAW:
    case MW_TEXTURE_CUBE_SUB_RAW: {
        int cube = cmd->opcode == MW_TEXTURE_CUBE_SUB_RAW;
        const uint8_t *r = cube ? p + 4 : p;
        uint32_t name = mw_be32(p);
        uint32_t face = cube ? mw_be32(p + 4) : 0U;
        uint32_t level = mw_be32(r + 4);
        uint32_t palette_width;
        const uint8_t (*palette)[4] = mw_ctx_palette_for(c, name, &palette_width);
        mw_texture *t;
        mw_mip_update update;
        int attached = !cube && level == 0U && mw_is_color_attachment(c, name);

        if (attached) {
            uint32_t error = mw_flush_framebuffer_texture(c);
            if (error) {
                mw_ctx_set_error(c, error);
                goto command_complete;
            }
        }
        if (!(cube ? mw_texmgr_cube_sub_raw(&c->texmgr, p, cmd->bytes, palette, palette_width,
                                            &update)
                   : mw_texmgr_sub_raw(&c->texmgr, p, cmd->bytes, palette, palette_width,
                                       &update))) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }

        t = mw_texmgr_find_face(&c->texmgr, name, face);
        {
            uint32_t xoffset = mw_be32(r + 8);
            uint32_t yoffset = mw_be32(r + 12);
            uint32_t width = mw_be32(r + 16);
            uint32_t height = mw_be32(r + 20);

            if (attached)
                mw_load_framebuffer_texture(&c->framebuffer, t, xoffset, yoffset, width, height);
            if (!t || !t->pixels[level] ||
                !mw_publish_subimage(c, t, cube ? face : MINIGL_RASTER_FACE_2D, level,
                                     xoffset, yoffset, width, height, &update)) {
                if (t)
                    t->stale = 1U;
                mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                goto command_complete;
            }
            mw_ctx_diag_upload(c, r, (uint32_t)cmd->bytes, t, name, level,
                               width, height, 1);
        }
        break;
    }
    case MW_TEXTURE_PARAM: {
        uint32_t name = mw_be32(p);
        uint32_t pname = mw_be32(p + 4);
        uint32_t val = mw_be32(p + 8);
        float fval = mw_bef(p + 8);
        mw_texture *t;

        if (!mw_texmgr_param(&c->texmgr, name, pname, val, fval)) {
            mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
            goto command_complete;
        }
        t = mw_texmgr_find(&c->texmgr, name);
        if (t) {
            uint32_t face;

            mw_raster_sampler(t);
            for (face = 0U; face < MW_CUBE_FACES; ++face) {
                mw_texture *ft = face ? mw_texmgr_find_face(&c->texmgr, name, face) : t;

                /* Generation switched on, or a new base or maximum level,
                 * rebuilds the chain from the base level: the rasterizer's
                 * levels above it are replaced. */
                if (ft && ft->generate_mipmap &&
                    (pname == 0x8191U || pname == 0x813cU || pname == 0x813dU) &&
                    ft->pixels[mw_texmgr_base_level(ft)])
                    minigl_raster_drop_mip_levels_face(
                        name, ft->target == MW_TEXTURE_TARGET_CUBE ? face : MINIGL_RASTER_FACE_2D,
                        (uint16_t)mw_texmgr_base_level(ft));
                if (ft && !mw_upload_generated_mips(c, ft)) {
                    mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                    goto command_complete;
                }
            }
        }
        break;
    }

    case MW_TEXTURE_DELETE: {
        uint32_t name = mw_be32(p);
        /* The default texture, with its cube faces, is never deleted; the
         * rasterizer keeps it, so the manager must too. */
        if (mw_is_color_attachment(c, name)) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (name != 0U) {
            mw_texmgr_delete(&c->texmgr, name);
            minigl_raster_delete_texture(name);
        }
        break;
    }
    case MW_TEXTURE_COPY:
    case MW_TEXTURE_CUBE_COPY: {
        int cube = cmd->opcode == MW_TEXTURE_CUBE_COPY;
        const uint8_t *rec = cube ? p + 4 : p;
        uint32_t name = mw_be32(p);
        uint32_t face = cube ? mw_be32(p + 4) : 0U;
        uint32_t level = mw_be32(rec + 4);
        uint32_t internal_format = mw_be32(rec + 8);
        uint32_t xoffset = mw_be32(rec + 12);
        uint32_t yoffset = mw_be32(rec + 16);
        int32_t  x = (int32_t)mw_be32(rec + 20);
        int32_t  y = (int32_t)mw_be32(rec + 24);
        uint32_t w = mw_be32(rec + 28);
        uint32_t h = mw_be32(rec + 32);
        uint32_t define = mw_be32(rec + 36);
        mw_texture *t;

        if (level >= MW_MAX_MIP_LEVELS || !w || !h ||
            w > MW_MAX_DIMENSION || h > MW_MAX_DIMENSION ||
            (level == 0U && mw_is_color_attachment(c, name))) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }

        if (!mw_finish_color_read(c)) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        t = mw_texmgr_get_or_create_target(&c->texmgr, name, face,
                                           cube ? MW_TEXTURE_TARGET_CUBE : MW_TEXTURE_TARGET_2D);
        if (!t) {
            mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
            goto command_complete;
        }
        t->stale = 1U;

        const uint32_t *src_buf = c->framebuffer.color;
        if (!src_buf) {
            uint32_t read_idx = (c->state.read_buffer == 0x404 || c->state.read_buffer == 0x400) ?
                                c->state.target.front : c->state.target.back;
            if (!mw_buffer_cpu_visible(c, read_idx)) {
                mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                goto command_complete;
            }
            src_buf = c->color_buffers[read_idx];
        }

        if (define) {
            mw_texmgr_discard_indices(&c->texmgr, t);
            if (!mw_texmgr_allocate_level(&c->texmgr, t, level, w, h)) {
                mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
                goto command_complete;
            }
            t->base_format[level] = internal_format;
            t->internal_rgb[level] = mw_texmgr_internal_rgb(internal_format);
            t->klass[level] = mw_texmgr_internal_class(internal_format);
            t->internal_format[level] = (uint16_t)internal_format;
            xoffset = yoffset = 0U;
        } else if (!t->pixels[level] || xoffset > t->widths[level] ||
                   w > t->widths[level] - xoffset ||
                   yoffset > t->heights[level] || h > t->heights[level] - yoffset) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        mw_copy_to_texture(t, level, xoffset, yoffset, x, y, w, h, src_buf,
                           mw_target_width(c), mw_target_height(c));
        if (c->framebuffer.color)
            t->framebuffer_levels |= (uint16_t)(1U << level);
        if (!mw_raster_upload_level(t, level)) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (mw_texmgr_generates(t, level) &&
            (!mw_texmgr_generate_mips(&c->texmgr, t) ||
             !mw_upload_generated_mips(c, t))) {
            mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
            goto command_complete;
        }
        break;
    }
    case MW_COLOR_TABLE: {
        uint32_t target = mw_be32(p);
        uint32_t name = mw_be32(p + 4);
        uint32_t width = mw_be32(p + 12);
        uint32_t format = mw_be32(p + 16);
        uint32_t i;
        if (width > 256) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (target == MW_GL_TEXTURE_2D) {
            /* The name's own palette: only its textures that read it change. */
            mw_texture *t = mw_texmgr_get_or_create(&c->texmgr, name);

            if (t == NULL || !mw_texmgr_set_palette(&c->texmgr, t, p + 28, width, format)) {
                mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
                goto command_complete;
            }
            if (!c->state.shared_palette && !mw_ctx_reexpand(c, MW_EXPAND_OWNERS, &name))
                goto command_complete;
            break;
        }
        for (i = 0; i < width; ++i) {
            const uint8_t *src = p + 28 + i * (format == 0x1908 ? 4 : 3);
            c->palette[i][0] = src[0];
            c->palette[i][1] = src[1];
            c->palette[i][2] = src[2];
            c->palette[i][3] = (format == 0x1908 ? src[3] : 255U);
        }
        c->palette_width = width;
        if (!mw_ctx_reexpand(c, MW_EXPAND_SHARED_READERS, NULL))
            goto command_complete;
        break;
    }

    case MW_DRAW_PACKED:
    case MW_DRAW_PACKED_INDEXED:
    case MW_DRAW_OBJECT:
    case MW_DRAW_LOWERED:
    case MW_DRAW_BLENDED:
    case MW_DRAW_ARRAY_RAW: {
        uint32_t mode = 0, count = 0, flags = 0;
        const uint8_t *edge_mask = NULL, *weights = NULL;
        uint32_t blend_stride = 0U;
        float *extra = NULL; /* S,T,R,Q of units 2..5 per vertex, or NULL */
        mw_packed_indexed indexed;
        const mw_packed_indexed *packed = NULL;
        int ok = 0;

        /* The stencil test needs its buffer before the draw state is synced. */
        if (!c->framebuffer.color && c->state.stencil_test && !mw_ctx_alloc_cpu_stencil(c))
            goto command_complete;

        if ((cmd->opcode == MW_DRAW_PACKED || cmd->opcode == MW_DRAW_PACKED_INDEXED) &&
            cmd->bytes >= 12U && c->vertex_scratch) {
            int fast;
            mw_ctx_sync_to_raster(c);
            minigl_profile_push(MGLP_GEOM);
            fast = minigl_raster_draw_packed_fast(p, cmd->bytes,
                                                  cmd->opcode == MW_DRAW_PACKED_INDEXED,
                                                  c->vertex_scratch);
            if (fast > 0) {
                minigl_profile_pop();
                mw_ctx_update_latest(c);
                break;
            }
            if (fast < 0) {
                if (c->stencil != NULL) {
                    minigl_profile_pop();
                    mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                    goto command_complete;
                }
                if (cmd->opcode == MW_DRAW_PACKED)
                    ok = mw_decode_draw_packed(p, cmd->bytes, c->vertex_scratch, &mode, &count);
                else
                    ok = mw_decode_draw_packed_indexed_validated(p, cmd->bytes, c->vertex_scratch, &mode, &count);
                if (ok)
                    minigl_raster_cpu_redraw((uint16_t)mode, c->vertex_scratch, count);
                else
                    mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                minigl_profile_pop();
                mw_ctx_update_latest(c);
                break;
            }
            minigl_profile_pop();
        }

        if (cmd->opcode == MW_DRAW_PACKED) {
            uint32_t constants, words, format;
            uint32_t per_vertex = MW_OBJECT_WORDS;
            if (cmd->bytes < 12 ||
                !mw_packed_layout(mw_be32(p + 8), &constants, &words)) {
                mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                goto command_complete;
            }
            format = mw_be32(p + 8);
            count = mw_be32(p + 4);
            if (format >> MW_PACK_TEX2)
                per_vertex += MW_OBJECT_VERTEX_UNITS_WORDS;
            if (!mw_ensure_scratch(c, count * per_vertex)) {
                mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
                goto command_complete;
            }
            if (format >> MW_PACK_TEX2)
                extra = c->vertex_scratch + (size_t)count * MW_OBJECT_WORDS;
            ok = mw_decode_draw_packed_ex(p, cmd->bytes, c->vertex_scratch, extra,
                                          (const float (*)[4])&c->state.texcoord_current[2],
                                          &mode, &count);
        } else if (cmd->opcode == MW_DRAW_PACKED_INDEXED) {
            if (!mw_read_packed_indexed(p, cmd->bytes, &indexed)) {
                mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                goto command_complete;
            }
            if (indexed.mode == 4U && ((indexed.format >> MW_PACK_POSITION) & 3U) == 1U) {
                if (!wire_validated && !mw_packed_indexed_indices_valid(&indexed)) {
                    mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                    goto command_complete;
                }
                packed = &indexed;
                ok = 1;
            } else {
                uint32_t records = indexed.vertex_count + indexed.count;
                uint32_t per_vertex = MW_OBJECT_WORDS;

                if (indexed.format >> MW_PACK_TEX2)
                    per_vertex += MW_OBJECT_VERTEX_UNITS_WORDS;
                if (!mw_ensure_scratch(c, records * per_vertex)) {
                    mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
                    goto command_complete;
                }
                if (indexed.format >> MW_PACK_TEX2)
                    extra = c->vertex_scratch + (size_t)records * MW_OBJECT_WORDS;
                ok = mw_expand_packed_indexed(&indexed, c->vertex_scratch, extra,
                                              (const float (*)[4])&c->state.texcoord_current[2]);
                mode = indexed.mode;
                count = indexed.count;
            }
        } else if (cmd->opcode == MW_DRAW_OBJECT) {
            count = mw_be32(p + 4);
            if (!mw_ensure_scratch(c, count * MW_OBJECT_WORDS)) {
                mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
                goto command_complete;
            }
            ok = mw_decode_draw_object(p, cmd->bytes, c->vertex_scratch, &mode, &count);
        } else if (cmd->opcode == MW_DRAW_LOWERED) {
            uint32_t per_vertex = MW_OBJECT_WORDS;
            int units = cmd->bytes >= 16U && (mw_be32(p + 12) & MW_LOWERED_UNITS) != 0U;
            count = mw_be32(p + 4);
            if (units)
                per_vertex += MW_OBJECT_VERTEX_UNITS_WORDS;
            if (!mw_ensure_scratch(c, count * per_vertex)) {
                mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
                goto command_complete;
            }
            if (units)
                extra = c->vertex_scratch + (size_t)count * MW_OBJECT_WORDS;
            ok = mw_decode_draw_lowered_ex(p, cmd->bytes, c->vertex_scratch, extra, &mode,
                                           &count, &flags, &edge_mask);
        } else if (cmd->opcode == MW_DRAW_BLENDED) {
            const uint8_t *v = p + 12U;
            uint32_t words;

            mode = mw_be32(p);
            count = mw_be32(p + 4);
            flags = mw_be32(p + 8);
            words = MW_OBJECT_WORDS + ((flags & MW_LOWERED_UNITS) ? MW_OBJECT_VERTEX_UNITS_WORDS : 0U);
            blend_stride = 4U * (words + MW_VERTEX_UNITS + 1U);
            if (!mw_ensure_scratch(c, count * words)) {
                mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
                goto command_complete;
            }
            if (flags & MW_LOWERED_UNITS)
                extra = c->vertex_scratch + (size_t)count * MW_OBJECT_WORDS;
            weights = v + 4U * words;
            for (uint32_t i = 0; i < count; ++i, v += blend_stride) {
                for (unsigned w = 0; w < MW_OBJECT_WORDS; ++w)
                    c->vertex_scratch[(size_t)i * MW_OBJECT_WORDS + w] = mw_bef(v + w * 4U);
                if (extra)
                    for (unsigned w = 0; w < MW_OBJECT_VERTEX_UNITS_WORDS; ++w)
                        extra[(size_t)i * MW_OBJECT_VERTEX_UNITS_WORDS + w] =
                            mw_bef(v + (MW_OBJECT_WORDS + w) * 4U);
            }
            if (flags & MW_LOWERED_EDGE_MASK)
                edge_mask = v;
            ok = 1;
        } else if (cmd->opcode == MW_DRAW_ARRAY_RAW) {
            count = mw_be32(p + 4);
            if (!mw_ensure_scratch(c, count * MW_OBJECT_WORDS)) {
                mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
                goto command_complete;
            }
            ok = mw_decode_draw_array_raw(p, cmd->bytes, c->vertex_scratch, &mode, &count);
        }

        if (!ok) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }

        if (packed) {
            if (minigl_profile_enabled()) {
                float first[MW_OBJECT_WORDS];

                mw_packed_indexed_vertex_init(packed, first, NULL, NULL);
                mw_packed_indexed_vertex_load(packed, mw_be16(packed->indices), first, NULL);
                mw_ctx_diag_draw(c, first + 4);
            }
        } else {
            mw_ctx_diag_draw(c, c->vertex_scratch + 4);
        }
        mw_ctx_sync_to_raster(c);
        minigl_profile_push(MGLP_GEOM);
        if (packed) {
            minigl_raster_draw_wire_v9_indexed(packed);
        } else {
            flags &= ~(uint32_t)MW_LOWERED_UNITS;
            minigl_raster_set_wire_extra_units(extra);
            if (weights)
                minigl_raster_draw_wire_blended((uint16_t)mode, c->vertex_scratch, count, flags,
                                                 (const uint32_t *)edge_mask, &c->blend, weights, blend_stride);
            else
                minigl_raster_draw_wire_v9((uint16_t)mode, c->vertex_scratch, count, flags,
                                           (const uint32_t *)edge_mask);
            minigl_raster_set_wire_extra_units(NULL);
        }
        minigl_profile_pop();
        if (c->stencil != NULL && minigl_raster_take_required_hardware_error()) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        mw_ctx_update_latest(c);
        break;
    }

    case MW_PRESENT: {
        uint32_t old_front = c->state.target.front;
        uint32_t old_latest = c->state.target.latest;
        uint32_t old_back = c->state.target.back;

        uint32_t outgoing = c->state.target.back;
        int gpu_format = minigl_raster_present_is_rgb565();
        int retire = gpu_format && c->state.target.buffer_count > 1U;

        uint32_t next;
        /* Hand the command stream to RasterIX and immediately rotate to an
         * independent colour target.  The presenter owns the fence before it
         * reads `outgoing`; only command-buffer reuse may wait later. */
        if (!minigl_raster_submit_present()) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            if (c->present_select) {
                c->present_lost = 1U;
                return 0;
            }
            goto command_complete;
        }
        minigl_profile_count(MGLP_N_FRAMES, 1U);
        if (c->present_select) {
            c->color_rgb565[outgoing] = gpu_format ? 1U : 0U;
            mw_ctx_diag_snapshot(c, outgoing);
#if MW_LAZY_TARGET
            if (retire && c->framebuffer.kind == 0U && c->present_select_nowait != NULL && c->stencil == NULL &&
                c->present_select_resume != NULL) {
                next = c->present_select_nowait(c, outgoing);
                if (next == MW_PRESENT_SELECT_DEFER) {
                    /* Submitted and queued; no next target yet.  Only what the
                     * eager swap does before choosing it is done here. */
                    c->state.target.front = c->state.target.back;
                    c->state.target.latest = c->state.target.front;
                    c->deferred_outgoing = (uint8_t)outgoing;
                    c->target_deferred = 1U;
                    break;
                }
            } else
                next = c->present_select(c, outgoing);
#else
            next = c->present_select(c, outgoing);
#endif
            if (next >= c->state.target.buffer_count) {
                c->present_lost = 1U;
                mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                return 0;
            }
        } else if (c->state.target.buffer_count == 1U) {
            /* One storage slot: MW_TARGET left front, back and latest on
             * it, and it is not slot 0 (back starts at 1).  Rotating to
             * (back + 1) % 1 would move back to slot 0 and leave the
             * presented frame in front, so the next frame would read its
             * predecessor. */
            next = old_back;
        } else {
            next = (old_back + 1U) % c->state.target.buffer_count;
        }
        c->state.target.front = c->state.target.back;
        c->state.target.latest = c->state.target.front;
        c->state.target.back = next;
        if (retire)
            minigl_raster_target_rotate();
        if (!mw_ctx_bind_buffers(c)) {
            if (c->present_select) {
                c->present_lost = 1U;
                mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
                return 0;
            }
            c->state.target.front = old_front;
            c->state.target.latest = old_latest;
            c->state.target.back = old_back;
            /* Still bound to the outgoing buffer: re-adopt its 565 frame. */
            if (retire)
                minigl_raster_target_discard(gpu_format);
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        /* The outgoing frame keeps its RasterIX format for span presents
         * and read pixels.  Always adopt the incoming target's own layout:
         * a CPU frame can rotate into an older RGB565 target, whose bytes
         * must not be relabelled as RGBA by the next command. */
        c->color_rgb565[outgoing] = gpu_format ? 1U : 0U;
        if (c->state.target.buffer_count > 1U)
            minigl_raster_target_discard(
                c->color_rgb565[c->state.target.back] != 0U);
        if (!c->present_select)
            mw_ctx_diag_snapshot(c, outgoing);
        minigl_raster_frame_boundary();
        break;
    }

    case MW_PRESENT_SPAN:
        if (!mw_ctx_defer_present(c, p, cmd->bytes))
            mw_ctx_present_span(c, p, cmd->bytes, c->state.target.latest);
        break;

    case MW_SYNC: {
        uint64_t started = minigl_platform_time_us();
        const int drained = minigl_raster_drain();

        c->diag_frame.sync_wait_us +=
            (uint32_t)(minigl_platform_time_us() - started);
        if (!drained) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            /* A finish must not look done: the host reads the packet's
             * status, not this context's GL error. */
            if (mw_be32(p) != 0U)
                return 0;
        }
        break;
    }

    case MW_ACCUM:
        if (c->framebuffer.color || (!wire_validated && cmd->bytes < 8U)) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        mw_ctx_sync_to_raster(c);
        mw_ctx_accum(c, mw_be32(p), mw_bef(p + 4));
        break;

    case MW_TEXTURE_3D_IMAGE_RAW:
    case MW_TEXTURE_3D_SUB_RAW: {
        int sub = cmd->opcode == MW_TEXTURE_3D_SUB_RAW;
        uint32_t name = mw_be32(p);
        uint32_t level = mw_be32(p + 4);
        uint32_t palette_width;
        const uint8_t (*palette)[4];
        mw_texture *t;
        int ok;

        if (!wire_validated && !mw_command_valid(cmd->opcode, p, cmd->bytes)) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        palette = mw_ctx_palette_for(c, name, &palette_width);
        if (!(sub ? mw_texmgr_sub_3d_raw(&c->texmgr, p, cmd->bytes, palette, palette_width)
                  : mw_texmgr_image_3d_raw(&c->texmgr, p, cmd->bytes, palette, palette_width))) {
            mw_ctx_set_error(c, sub ? MW_GL_INVALID_OPERATION : MW_GL_OUT_OF_MEMORY);
            goto command_complete;
        }
        t = mw_texmgr_find(&c->texmgr, name);
        /* A regenerated chain replaces the rasterizer's deeper levels. */
        if (mw_texmgr_generates(t, level))
            minigl_raster_drop_mip_levels(name, (uint16_t)level);
        if (sub && !mw_texmgr_generates(t, level)) {
            uint32_t origin[3], size[3], k;

            for (k = 0U; k < 3U; ++k) {
                origin[k] = mw_be32(p + 8 + 4 * k);
                size[k] = mw_be32(p + 20 + 4 * k);
            }
            ok = minigl_raster_subimage_volume(name, (uint16_t)level, origin, size,
                                               t->pixels[level], t->internal_rgb[level]);
        } else {
            ok = mw_raster_upload_level(t, level);
        }
        if (!ok) {
            t->stale = 1U;
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (mw_texmgr_generates(t, level) && !mw_upload_generated_mips(c, t)) {
            mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
            goto command_complete;
        }
        break;
    }

    case MW_DRAW_IMAGE: {
        MiniGLRasterImage image;

        if (!wire_validated && !mw_command_valid(cmd->opcode, p, cmd->bytes)) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        if (!c->framebuffer.color && c->state.stencil_test && !mw_ctx_alloc_cpu_stencil(c))
            goto command_complete;
        image.kind = mw_be32(p);
        image.x = mw_bef(p + 4);
        image.y = mw_bef(p + 8);
        image.z = mw_bef(p + 12);
        image.zoom_x = mw_bef(p + 16);
        image.zoom_y = mw_bef(p + 20);
        image.width = mw_be32(p + 24);
        image.height = mw_be32(p + 28);
        image.color = mw_color_from_floats(mw_bef(p + 32), mw_bef(p + 36), mw_bef(p + 40),
                                           mw_bef(p + 44));
        image.data = p + MW_DRAW_IMAGE_HEADER;
        mw_ctx_sync_to_raster(c);
        minigl_raster_draw_image(&image);
        mw_ctx_update_latest(c);
        break;
    }

    case MW_UPLOAD: {
        uint32_t x = mw_be32(p);
        uint32_t y = mw_be32(p + 4);
        uint32_t w = mw_be32(p + 8);
        uint32_t h = mw_be32(p + 12);
        const uint8_t *src_pixels = p + 16;
        int draw_front;
        uint32_t *dst_buffer;
        uint32_t r, col;

        if (x > c->width || w > c->width - x ||
            y > c->height || h > c->height - y) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }

        if (!minigl_raster_finish()) {
            mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
            goto command_complete;
        }
        draw_front = (c->state.draw_buffer == 0x404 || c->state.draw_buffer == 0x400) &&
                     c->state.target.buffer_count > 1;
        dst_buffer = c->color_buffers[draw_front ? c->state.target.front :
                                      c->state.target.back];
        c->color_rgb565[draw_front ? c->state.target.front : c->state.target.back] = 0U;

        for (r = 0; r < h; ++r) {
            const uint8_t *src_row = src_pixels + (size_t)r * w * 4;
            uint32_t *dst_row = dst_buffer + (size_t)(y + r) * c->width + x;
            for (col = 0; col < w; ++col) {
                uint8_t pr = src_row[col * 4];
                uint8_t pg = src_row[col * 4 + 1];
                uint8_t pb = src_row[col * 4 + 2];
                uint8_t pa = src_row[col * 4 + 3];
                dst_row[col] = ((uint32_t)pr << 24) | ((uint32_t)pg << 16) |
                               ((uint32_t)pb << 8) | (uint32_t)pa;
            }
        }
        mw_ctx_update_latest(c);
        break;
    }

    case MW_DRAW_CACHE_INDEXED:
    case MW_DRAW_RESIDENT_INDEXED:
    case MW_DRAW_RESIDENT_BOTH:
        /* A trusted in-process producer does not negotiate wire caching. */
        return 0;

    default:
        break;
    }

command_complete:

    return 1;
}

/* While a present is pending, what may run without completing it first: state
 * other than a change of draw buffer, texture and palette updates, and draws
 * and clears, which go to the back buffer.  Every other command, including
 * every opcode not listed, completes it first. */
static int mw_cmd_may_run_before_present(const mw_ctx *c, const mw_command *cmd)
{
    switch (cmd->opcode) {
    case MW_STATE:
        return cmd->bytes >= 12U &&
               (mw_be32(cmd->payload) != MW_DRAW_BUFFER ||
                mw_be32(cmd->payload + 8) == c->state.draw_buffer);
    case MW_CLEAR:
    case MW_DRAW_OBJECT:
    case MW_DRAW_PACKED:
    case MW_DRAW_LOWERED:
    case MW_DRAW_ARRAY_RAW:
    case MW_DRAW_PACKED_INDEXED:
    case MW_DRAW_CACHE_INDEXED:
    case MW_DRAW_RESIDENT_INDEXED:
    case MW_DRAW_RESIDENT_BOTH:
    case MW_DRAW_BLENDED:
    case MW_TEXTURE_IMAGE_RAW:
    case MW_TEXTURE_SUB_RAW:
    case MW_TEXTURE_CUBE_IMAGE_RAW:
    case MW_TEXTURE_CUBE_SUB_RAW:
    case MW_TEXTURE_3D_IMAGE_RAW:
    case MW_TEXTURE_3D_SUB_RAW:
    case MW_TEXTURE_PARAM:
    case MW_TEXTURE_BORDER_COLOR:
    case MW_TEXTURE_DELETE:
    case MW_COLOR_TABLE:
        return 1;
    default:
        return 0;
    }
}

/* Texture uploads are charged to TEX (conversion, mip generation, RasterIX
 * residency); everything else stays in the packet's PARSE stage, with the
 * draw path's own GEOM/CPU/RasterIX stages nested inside. */
static int mw_execute_command(void *user, const mw_command *cmd, int wire_validated)
{
    int texture = cmd->opcode == MW_TEXTURE_IMAGE_RAW ||
                  cmd->opcode == MW_TEXTURE_SUB_RAW ||
                  cmd->opcode == MW_TEXTURE_3D_IMAGE_RAW ||
                  cmd->opcode == MW_TEXTURE_3D_SUB_RAW ||
                  cmd->opcode == MW_TEXTURE_COPY ||
                  cmd->opcode == MW_GENERATE_MIPMAP ||
                  cmd->opcode == MW_COLOR_TABLE;
    mw_ctx *c = user;
    uint32_t *offscreen = NULL;
    int result;

    if (c->present_lost)
        return 0;
    /* In-process submissions skip validation of older hot-path records, but
     * the new commands share the wire decoder's size, enum and index checks. */
    if (!wire_validated &&
        ((cmd->opcode >= MW_TEXTURE_BORDER_COLOR && cmd->opcode <= MW_DRAW_BLENDED) ||
         (cmd->opcode == MW_STATE && cmd->bytes >= 4U && mw_be32(cmd->payload) >= MW_VERTEX_BLEND)) &&
        !mw_command_valid(cmd->opcode, cmd->payload, cmd->bytes)) {
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
        return 1;
    }
    if (g_present.c == c) {
        if (!mw_cmd_may_run_before_present(c, cmd))
            mw_host_present_force(
                cmd->opcode == MW_PRESENT || cmd->opcode == MW_PRESENT_SPAN ?
                    MW_PRESENT_FORCED_BY_PRESENT :
                cmd->opcode == MW_SYNC ? MW_PRESENT_FORCED_BY_SYNC :
                                         MW_PRESENT_FORCED_BY_COMMAND);
        else if (minigl_platform_time_us() - g_present.polled_us >= MW_PRESENT_POLL_US)
            (void)mw_host_present_poll();
    }
#if MW_LAZY_TARGET
    if (((mw_ctx *)user)->target_deferred) {
        /* While deferred, active_format would read the stale back index. */
        if (!mw_cmd_keeps_target_deferred(cmd)) {
            if (!mw_ctx_ensure_target((mw_ctx *)user))
                return 0;
            mw_sync_active_format((mw_ctx *)user);
        }
    } else
#endif
    mw_sync_active_format((mw_ctx *)user);

    if (minigl_profile_enabled()) {
        const uint8_t *p = cmd->payload;
        uint32_t layout = 0U, vertices = 0U;

        if (cmd->opcode == MW_DRAW_PACKED && cmd->bytes >= 12U) {
            vertices = mw_be32(p + 4);
            layout = mw_be32(p + 8);
        } else if (cmd->opcode == MW_DRAW_PACKED_INDEXED && cmd->bytes >= 16U) {
            vertices = mw_be32(p + 4);
            layout = mw_be32(p + 12);
        } else if ((cmd->opcode == MW_DRAW_OBJECT || cmd->opcode == MW_DRAW_LOWERED ||
                    cmd->opcode == MW_DRAW_ARRAY_RAW || cmd->opcode == MW_DRAW_BLENDED) && cmd->bytes >= 8U) {
            vertices = mw_be32(p + 4);
        }
        minigl_profile_command(cmd->opcode, cmd->bytes, layout, vertices);
    }
    if ((cmd->opcode == MW_PRESENT || cmd->opcode == MW_UPLOAD) &&
        !mw_ctx_enter_window(c, &offscreen)) {
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
        return 0;
    }
    if (texture) {
        minigl_profile_push(MGLP_TEX);
        minigl_profile_count(MGLP_N_TEX_UPLOADS, 1U);
    }
    result = mw_execute_command_body(user, cmd, wire_validated);
    if (offscreen && !mw_ctx_leave_window(c, offscreen)) {
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
        result = 0;
    }
    if (texture)
        minigl_profile_pop();
    return result;
}
static int mw_execute_trusted_command(void *user, const mw_command *cmd)
{
    return mw_execute_command(user, cmd, 0);
}


struct mw_draw_cache {
    struct {
        uint32_t serial;
        uint8_t draw[MW_DRAW_CACHE_SLOT_BYTES];
    } slot[MW_DRAW_CACHE_SLOTS];
};

struct mw_resident_shape {
    uint32_t serial, base, vertices, format;
};

static struct mw_resident_shape mw_resident_shape(const uint8_t *p, uint32_t header)
{
    return (struct mw_resident_shape){
        mw_be32(p + 8U), mw_be32(p + 16U),
        mw_be32(p + header + 4U), mw_be32(p + header + 12U)
    };
}

struct mw_resident_preflight {
    const mw_ctx *ctx;
    uint32_t serial, retired;
    const uint8_t *store[MW_DRAW_RESIDENT_SLOTS];
    uint32_t index_serial, index_retired;
    const uint8_t *index_store[MW_DRAW_RESIDENT_INDEX_SLOTS];
};

static int mw_check_resident_indices(struct mw_resident_preflight *check,
                                     const uint8_t *p, const struct mw_resident_shape *shape)
{
    const uint32_t slot = mw_be32(p + 24U), serial = mw_be32(p + 28U);
    const uint32_t count = mw_be32(p + MW_DRAW_RESIDENT_BOTH_HEADER + 8U);
    const uint32_t retired = mw_be32(p + 36U);
    const uint8_t *stored = check->index_store[slot];
    const struct mw_draw_index_resident *cache = check->ctx->draw_index_resident;

    if (serial <= check->index_retired)
        return 0;
    if (mw_be32(p + 32U) == MW_DRAW_RESIDENT_STORE) {
        if (serial <= check->index_serial)
            return 0;
        check->index_serial = serial;
        check->index_store[slot] = p;
    } else if (stored) {
        if (serial != mw_be32(stored + 28U) || shape->base != mw_be32(stored + 16U) ||
            shape->vertices != mw_be32(stored + MW_DRAW_RESIDENT_BOTH_HEADER + 4U) ||
            count != mw_be32(stored + MW_DRAW_RESIDENT_BOTH_HEADER + 8U))
            return 0;
    } else {
        const struct mw_draw_index_slot *entry = cache ? cache->slot[slot] : NULL;
        if (!entry || serial != entry->serial || shape->base != entry->base ||
            shape->vertices != entry->vertices || count != entry->count)
            return 0;
    }
    if (retired > check->index_retired)
        check->index_retired = retired;
    return 1;
}

static int mw_check_resident_command(void *user, const mw_command *cmd)
{
    struct mw_resident_preflight *check = user;
    const mw_ctx *c = check->ctx;
    const uint8_t *p = cmd->payload;
    uint32_t slot, retired;
    const int both = cmd->opcode == MW_DRAW_RESIDENT_BOTH;
    const uint32_t header = both ? MW_DRAW_RESIDENT_BOTH_HEADER : MW_DRAW_RESIDENT_HEADER;
    struct mw_resident_shape shape;

    if (!both && cmd->opcode != MW_DRAW_RESIDENT_INDEXED)
        return 1;
    shape = mw_resident_shape(p, header);
    if (mw_be32(p) != c->handle || shape.serial <= check->retired)
        return 0;
    slot = mw_be32(p + 4U);
    if (mw_be32(p + 12U) == MW_DRAW_RESIDENT_STORE) {
        if (shape.serial <= check->serial)
            return 0;
        check->serial = shape.serial;
        check->store[slot] = p;
    } else {
        struct mw_resident_shape stored;
        if (check->store[slot]) {
            const uint8_t *previous = check->store[slot];
            stored = mw_resident_shape(previous, mw_be32(previous - 8U) == MW_DRAW_RESIDENT_BOTH ?
                                       MW_DRAW_RESIDENT_BOTH_HEADER : MW_DRAW_RESIDENT_HEADER);
        } else {
            const struct mw_draw_resident_slot *entry =
                c->draw_resident ? c->draw_resident->slot[slot] : NULL;
            if (!entry)
                return 0;
            stored = (struct mw_resident_shape){entry->serial, entry->base, entry->vertices, entry->format};
        }
        if (shape.serial != stored.serial || shape.base != stored.base ||
            shape.vertices != stored.vertices || shape.format != stored.format)
            return 0;
    }
    retired = mw_be32(p + 20U);
    if (retired > check->retired)
        check->retired = retired;
    return !both || mw_check_resident_indices(check, p, &shape);
}

static uint32_t mw_preflight_resident_draws(const mw_ctx *c, const uint8_t *packet,
                                           uint32_t bytes, uint32_t *failed_opcode)
{
    /* Replay slot metadata on the stack without mutating GL state or
     * allocating a slot. A REUSE may name a STORE earlier in this packet. */
    struct mw_resident_preflight check = {
        .ctx = c, .serial = c->draw_resident_serial, .retired = c->draw_resident_retired,
        .index_serial = c->draw_index_serial, .index_retired = c->draw_index_retired
    };
    return mw_parse_packet_validated_report(packet, bytes, mw_check_resident_command, &check, failed_opcode);
}

#if defined(MINIGL_HOST_TEST)
uint32_t mw_test_resident_view_bytes;
uint8_t mw_test_resident_view[MW_DRAW_RESIDENT_NORMAL_SLOT_BYTES];
#endif

static int mw_execute_resident_draw(mw_ctx *c, const mw_command *cmd)
{
    const uint8_t *p = cmd->payload;
    const uint32_t slot = mw_be32(p + 4U), serial = mw_be32(p + 8U);
    const uint32_t action = mw_be32(p + 12U), base = mw_be32(p + 16U);
    const uint32_t retired = mw_be32(p + 20U);
    const int both = cmd->opcode == MW_DRAW_RESIDENT_BOTH;
    const uint32_t header = both ? MW_DRAW_RESIDENT_BOTH_HEADER : MW_DRAW_RESIDENT_HEADER;
    const uint8_t *packed = p + header;
    const uint32_t vertices = mw_be32(packed + 4U), count = mw_be32(packed + 8U);
    const uint32_t format = mw_be32(packed + 12U);
    struct mw_draw_resident *cache = c->draw_resident;
    struct mw_draw_resident_slot *old_entry = cache ? cache->slot[slot] : NULL;
    struct mw_draw_resident_slot *entry = old_entry;
    struct mw_draw_index_resident *index_cache = c->draw_index_resident;
    struct mw_draw_index_slot *index = NULL;
    uint32_t index_slot = 0, index_action = 0, index_retired = 0, index_bytes = 0;
    mw_command draw = { MW_DRAW_PACKED_INDEXED, packed, cmd->bytes - header };

    /* Both packet framing and the ordered slot references were checked in
     * preflight. The ring slot remains owned by this consumer until return. */
    if (action == MW_DRAW_RESIDENT_STORE) {
        const size_t slot_bytes = mw_resident_alloc_bytes(format, vertices);

        if (!cache) {
            cache = calloc(1, sizeof(*cache));
            if (!cache)
                goto oom;
        }
        if (!entry || slot_bytes != mw_resident_alloc_bytes(entry->format, entry->vertices)) {
            entry = malloc(slot_bytes);
            if (!entry)
                goto oom;
        }
    }
    if (both) {
        index_slot = mw_be32(p + 24U);
        index_action = mw_be32(p + 32U);
        index_retired = mw_be32(p + 36U);
        index_bytes = (count * 2U + 3U) & ~3U;
        if (!index_cache) {
            index_cache = calloc(1, sizeof(*index_cache));
            if (!index_cache)
                goto oom;
        }
        index = index_cache->slot[index_slot];
        if (!index) {
            index = malloc(sizeof(*index));
            if (!index)
                goto oom;
        }
    }

    /* No allocation follows this point: publish either both roots or
     * neither for this command. Packet rejection retires any earlier roots. */
    if (index_action == MW_DRAW_RESIDENT_STORE) {
        index->serial = mw_be32(p + 28U);
        index->base = base;
        index->vertices = vertices;
        index->count = count;
        memcpy(index->data, packed + draw.bytes - index_bytes, index_bytes);
        index_cache->slot[index_slot] = index;
        c->draw_index_resident = index_cache;
        c->draw_index_serial = index->serial;
    }
    if (index_retired > c->draw_index_retired)
        c->draw_index_retired = index_retired;
    if (action == MW_DRAW_RESIDENT_STORE) {
        if (entry != old_entry) {
            free(old_entry);
            cache->slot[slot] = entry;
        }
        c->draw_resident = cache;
        entry->serial = serial;
        entry->base = base;
        entry->vertices = vertices;
        entry->format = format;
        c->draw_resident_serial = serial;
        memcpy(entry->draw, packed, draw.bytes);
        if (index_action == MW_DRAW_RESIDENT_REUSE) {
            memcpy(entry->draw + draw.bytes, index->data, index_bytes);
            draw.payload = entry->draw;
            draw.bytes += index_bytes;
        }
    } else {
        uint32_t prefix = 0, stride = 0, vertex_bytes;
        (void)mw_resident_layout(format, &prefix, &stride);
        vertex_bytes = vertices * stride;
        /* Both packed consumers finish reading the input during this call.
         * RasterIX records its own triangle/state data; only the slot's
         * vertex words are needed by a future command. */
        memcpy(entry->draw, packed, prefix);
        if (index_action == MW_DRAW_RESIDENT_REUSE) {
            memcpy(entry->draw + prefix + vertex_bytes, index->data, index_bytes);
            draw.bytes += index_bytes;
        } else {
            memcpy(entry->draw + prefix + vertex_bytes, packed + prefix, draw.bytes - prefix);
        }
        draw.payload = entry->draw;
        draw.bytes += vertex_bytes;
    }
    if (retired > c->draw_resident_retired)
        c->draw_resident_retired = retired;
#if defined(MINIGL_HOST_TEST)
    /* Host proof only: the exact packed indexed draw handed to the common
     * renderer entry, before any raster backend consumes it. */
    mw_test_resident_view_bytes = draw.bytes;
    memcpy(mw_test_resident_view, draw.payload, draw.bytes);
#endif
    return mw_execute_command(c, &draw, 1);

oom:
    if (entry != old_entry)
        free(entry);
    if (cache != c->draw_resident)
        free(cache);
    if (index_cache != c->draw_index_resident)
        free(index_cache);
    mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
    return 0;
}

static int mw_execute_wire_command(void *user, const mw_command *cmd)
{
    mw_ctx *c = user;
    const uint8_t *p = cmd->payload;
    uint32_t slot, serial, constants, words, prefix, bytes;
    mw_command draw;

    mw_progress_step();
    if (cmd->opcode == MW_DRAW_RESIDENT_INDEXED || cmd->opcode == MW_DRAW_RESIDENT_BOTH)
        return mw_execute_resident_draw(c, cmd);
    if (cmd->opcode != MW_DRAW_CACHE_INDEXED)
        return mw_execute_command(user, cmd, 1);
    /* The transport's handle is shared control state. The embedded handle
     * ensures a cache command cannot be replayed in another live context. */
    if (mw_be32(p) != c->handle)
        return 0;
    slot = mw_be32(p + 4U);
    serial = mw_be32(p + 8U);
    p += MW_DRAW_CACHE_HEADER;
    bytes = cmd->bytes - MW_DRAW_CACHE_HEADER;
    if (!mw_packed_layout(mw_be32(p + 12U), &constants, &words))
        return 0;
    prefix = 16U + constants * 4U;
    draw.opcode = MW_DRAW_PACKED_INDEXED;
    if (bytes != prefix) {
        if (serial <= c->draw_cache_serial)
            return 0;
        if (!c->draw_cache) {
            uint32_t i;
            c->draw_cache = malloc(sizeof(*c->draw_cache));
            if (!c->draw_cache) {
                mw_ctx_set_error(c, MW_GL_OUT_OF_MEMORY);
                return 0;
            }
            for (i = 0U; i < MW_DRAW_CACHE_SLOTS; ++i)
                c->draw_cache->slot[i].serial = 0U;
        }
        memcpy(c->draw_cache->slot[slot].draw, p, bytes);
        c->draw_cache->slot[slot].serial = serial;
        c->draw_cache_serial = serial;
        draw.payload = p;
        draw.bytes = bytes;
        minigl_profile_count(MGLP_N_DRAW_CACHE_STORES, 1U);
    } else {
        uint8_t *stored;
        if (!c->draw_cache || serial <= c->draw_cache_retired ||
            c->draw_cache->slot[slot].serial != serial)
            return 0;
        stored = c->draw_cache->slot[slot].draw;
        /* Count/layout must match. Mode and constants are from this draw.
         * All consumers decode/emit before returning, so neither the next
         * replay nor eviction can change any queued RasterIX command. */
        if (memcmp(p + 4U, stored + 4U, 12U))
            return 0;
        memcpy(stored, p, prefix);
        draw.payload = stored;
        draw.bytes = prefix + 4U * mw_be32(p + 4U) * words +
                     ((2U * mw_be32(p + 8U) + 3U) & ~3U);
        minigl_profile_count(MGLP_N_DRAW_CACHE_HITS, 1U);
        minigl_profile_count(MGLP_N_DRAW_CACHE_REPLAY_BYTES, draw.bytes - prefix);
    }
    return mw_execute_command(user, &draw, 1);
}

static uint32_t mw_host_submit_impl(mw_ctx *c, const uint8_t *packet,
                                    uint32_t bytes, uint32_t *failed_opcode,
                                    int trusted)
{
    uint32_t status;
    int has_resident_draw = 0;

    if (failed_opcode)
        *failed_opcode = 0U;
    if (!c)
        return MW_STATUS_INVALID;
    if (!packet || bytes < 16U) {
        if (!trusted)
            mw_ctx_retire_wire_draws(c);
        return MW_STATUS_INVALID;
    }

    if (trusted)
        status = MW_TRUSTED_SUBMIT_VALIDATE ?
            mw_validate_packet_report(packet, bytes, failed_opcode) :
            mw_parse_packet_trusted_report(packet, bytes, NULL, NULL, failed_opcode);
    else
        status = mw_validate_wire_packet_report(packet, bytes, failed_opcode, &has_resident_draw);
    if (status == MW_STATUS_OK && has_resident_draw)
        status = mw_preflight_resident_draws(c, packet, bytes, failed_opcode);
    if (status != MW_STATUS_OK) {
        if (!trusted)
            mw_ctx_retire_wire_draws(c);
        return status;
    }

    mw_context_select_allocation_owner(c);
#if MW_LAZY_TARGET
    /* A deferred swap leaves the rasterizer on the outgoing target, which a
     * rebind to the stale back index would only repeat.  Leave it unless
     * another context took the rasterizer or its textures; then complete the
     * swap now, as the eager one would have. */
    if (c->target_deferred) {
        if ((!mw_ctx_owns_current_target(c) || g_raster_context != c) &&
            !mw_ctx_ensure_target(c)) {
            if (!trusted)
                mw_ctx_retire_wire_draws(c);
            return MW_STATUS_FAILED;
        }
    } else
#endif
    if (!mw_ctx_bind_buffers(c)) {
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
        if (!trusted)
            mw_ctx_retire_wire_draws(c);
        return MW_STATUS_FAILED;
    }
    mw_ctx_sync_to_raster(c);

    status = trusted ?
        mw_parse_packet_trusted_report(packet, bytes, mw_execute_trusted_command, c,
                                       failed_opcode) :
        mw_parse_packet_validated_report(packet, bytes, mw_execute_wire_command, c,
                                         failed_opcode);
    if (!trusted && status != MW_STATUS_OK)
        mw_ctx_retire_wire_draws(c);
    /* The RGBA view of the colour surface is built on demand: every CPU
     * reader (read pixels, capture, copy-to-texture, a rasterizer fallback)
     * converts through minigl_raster_finish before it touches the buffer.
     * Converting here instead cost two full-frame passes per packet on
     * RasterIX-bound frames (MGLP tgt: 565->RGBA at packet end, then
     * RGBA->565 again at the next frame's first draw). */
    return status;
}

uint32_t mw_host_submit_report(mw_ctx *c, const uint8_t *packet, uint32_t bytes,
                               uint32_t *failed_opcode)
{
    return mw_host_submit_impl(c, packet, bytes, failed_opcode, 0);
}

uint32_t mw_host_submit_ring(mw_ctx *c, const uint8_t *packet, uint32_t bytes,
                             uint32_t *failed_opcode)
{
    uint32_t status;

    g_present_may_defer = 1;
    status = mw_host_submit_impl(c, packet, bytes, failed_opcode, 0);
    g_present_may_defer = 0;
    return status;
}

static uint32_t mw_host_submit_profiled(mw_ctx *c, const uint8_t *packet,
                                        uint32_t bytes, int trusted)
{
    uint32_t status;

    minigl_profile_packet_begin();
    status = mw_host_submit_impl(c, packet, bytes, NULL, trusted);
    minigl_profile_packet_end(bytes, packet && bytes >= 16U ?
                              ((uint32_t)packet[12] << 24) |
                              ((uint32_t)packet[13] << 16) |
                              ((uint32_t)packet[14] << 8) | packet[15] : 0U);
    return status;
}

uint32_t mw_host_submit(mw_ctx *c, const uint8_t *packet, uint32_t bytes)
{
    return mw_host_submit_profiled(c, packet, bytes, 0);
}

uint32_t mw_host_submit_trusted(mw_ctx *c, const uint8_t *packet, uint32_t bytes)
{
    /* Debug validation checks packet structure without selecting wire execution. */
    return mw_host_submit_profiled(c, packet, bytes, 1);
}

static inline uint8_t mw_widen5(uint32_t v) {
    return (uint8_t)((v << 3) | (v >> 2));
}

static inline uint8_t mw_widen6(uint32_t v) {
    return (uint8_t)((v << 2) | (v >> 4));
}

static void mw_letterbox_rect(uint32_t width, uint32_t height,
                             uint32_t present_width, uint32_t present_height,
                             int32_t *dx0, int32_t *dy0, int32_t *dx1, int32_t *dy1)
{
    double scale = ((double)present_width / (double)width < (double)present_height / (double)height)
                 ? ((double)present_width / (double)width)
                 : ((double)present_height / (double)height);
    int32_t dw = (int32_t)lround(width * scale);
    int32_t dh = (int32_t)lround(height * scale);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > (int32_t)present_width) dw = (int32_t)present_width;
    if (dh > (int32_t)present_height) dh = (int32_t)present_height;
    *dx0 = (int32_t)((present_width - (uint32_t)dw) / 2U);
    *dy0 = (int32_t)((present_height - (uint32_t)dh) / 2U);
    *dx1 = *dx0 + dw;
    *dy1 = *dy0 + dh;
}

static void mw_refresh_presented_clut(mw_ctx *c)
{
    uint32_t palette[SDK_PALETTE_ENTRIES];
    uint32_t generation = mw_palette_generation();
    uint32_t r5, g5, b5;

    if (!(generation & 1U) && c->presented_clut_generation == generation)
        return;
    if (!mw_palette_snapshot(palette, &generation))
        return;

    for (r5 = 0; r5 < 32U; ++r5) {
        const int r = (int)mw_widen5(r5);
        for (g5 = 0; g5 < 32U; ++g5) {
            const int g = (int)mw_widen5(g5);
            for (b5 = 0; b5 < 32U; ++b5) {
                const int b = (int)mw_widen5(b5);
                uint32_t best = 0U;
                uint32_t best_distance = UINT32_MAX;
                uint32_t entry;

                for (entry = 0; entry < SDK_PALETTE_ENTRIES; ++entry) {
                    uint32_t xrgb = palette[entry];
                    int dr = r - (int)(xrgb >> 16);
                    int dg = g - (int)((xrgb >> 8) & 0xffU);
                    int db = b - (int)(xrgb & 0xffU);
                    uint32_t distance = (uint32_t)(dr * dr + dg * dg + db * db);
                    if (distance < best_distance) {
                        best_distance = distance;
                        best = entry;
                        if (distance == 0U)
                            break;
                    }
                }
                g_presented_clut_staging[(r5 << 10) | (g5 << 5) | b5] =
                    (uint8_t)best;
            }
        }
    }
    if (mw_palette_generation() != generation)
        return;
    memcpy(c->presented_clut, g_presented_clut_staging,
           sizeof(c->presented_clut));
    c->presented_clut_generation = generation;
}

static inline uint8_t mw_clut_index(const mw_ctx *c, const uint8_t *p)
{
    return c->presented_clut[((uint32_t)(p[0] >> 3) << 10) |
                             ((uint32_t)(p[1] >> 3) << 5) |
                             (uint32_t)(p[2] >> 3)];
}

static inline uint32_t mw_present_source_pixel(const uint32_t *rgba,
                                               int source_rgb565, size_t index)
{
    if (source_rgb565) {
        uint16_t value = ((const uint16_t *)rgba)[index];
        return ((uint32_t)mw_widen5(value >> 11) << 24) |
               ((uint32_t)mw_widen6((value >> 5) & 63U) << 16) |
               ((uint32_t)mw_widen5(value & 31U) << 8) | 0xffU;
    }
    return rgba[index];
}

static inline void mw_encode_pixel(uint32_t format, const uint8_t *p, uint8_t *d)
{
    switch (format) {
    case 2: /* RGBFB_R8G8B8 */
        d[0] = p[0]; d[1] = p[1]; d[2] = p[2];
        break;
    case 3: /* RGBFB_B8G8R8 */
        d[0] = p[2]; d[1] = p[1]; d[2] = p[0];
        break;
    case 4: { /* RGBFB_R5G6B5PC (LE) */
        const unsigned r = p[0] >> 3, g = p[1] >> 2, b = p[2] >> 3;
        d[0] = (uint8_t)(((g & 7) << 5) | b);
        d[1] = (uint8_t)((r << 3) | (g >> 3));
        break;
    }
    case 5: { /* RGBFB_R5G5B5PC (LE) */
        const unsigned r = p[0] >> 3, g = p[1] >> 3, b = p[2] >> 3;
        d[0] = (uint8_t)(((g & 7) << 5) | b);
        d[1] = (uint8_t)((r << 2) | (g >> 3));
        break;
    }
    case 6: /* RGBFB_A8R8G8B8 */
        d[0] = 0xff; d[1] = p[0]; d[2] = p[1]; d[3] = p[2];
        break;
    case 7: /* RGBFB_A8B8G8R8 */
        d[0] = 0xff; d[1] = p[2]; d[2] = p[1]; d[3] = p[0];
        break;
    case 8: /* RGBFB_R8G8B8A8 */
        d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 0xff;
        break;
    case 9: /* RGBFB_B8G8R8A8 */
        d[0] = p[2]; d[1] = p[1]; d[2] = p[0]; d[3] = 0xff;
        break;
    case 10: { /* RGBFB_R5G6B5 (BE) */
        uint16_t r = p[0] >> 3, g = p[1] >> 2, b = p[2] >> 3;
        uint16_t v = (uint16_t)((r << 11) | (g << 5) | b);
        d[0] = (uint8_t)(v >> 8);
        d[1] = (uint8_t)v;
        break;
    }
    case 11: { /* RGBFB_R5G5B5 (BE) */
        uint16_t r = p[0] >> 3, g = p[1] >> 3, b = p[2] >> 3;
        uint16_t v = (uint16_t)((r << 10) | (g << 5) | b);
        d[0] = (uint8_t)(v >> 8);
        d[1] = (uint8_t)v;
        break;
    }
    case 12: { /* RGBFB_B5G6R5PC (LE) */
        const unsigned r = p[0] >> 3, g = p[1] >> 2, b = p[2] >> 3;
        d[0] = (uint8_t)(((g & 7) << 5) | r);
        d[1] = (uint8_t)((b << 3) | (g >> 3));
        break;
    }
    case 13: { /* RGBFB_B5G5R5PC (LE) */
        const unsigned r = p[0] >> 3, g = p[1] >> 3, b = p[2] >> 3;
        d[0] = (uint8_t)(((g & 7) << 5) | r);
        d[1] = (uint8_t)((b << 2) | (g >> 3));
        break;
    }
    default:
        break;
    }
}

static inline void mw_decode_pixel(uint32_t format, const uint8_t *d, uint8_t *o)
{
    switch (format) {
    case 1: { /* RGBFB_CLUT */
        const uint32_t xrgb = mw_palette_get(d[0]);
        o[0] = (uint8_t)(xrgb >> 16);
        o[1] = (uint8_t)(xrgb >> 8);
        o[2] = (uint8_t)xrgb;
        break;
    }
    case 2: /* RGBFB_R8G8B8 */
        o[0] = d[0]; o[1] = d[1]; o[2] = d[2];
        break;
    case 3: /* RGBFB_B8G8R8 */
        o[0] = d[2]; o[1] = d[1]; o[2] = d[0];
        break;
    case 4: /* RGBFB_R5G6B5PC */
        o[0] = mw_widen5(d[1] >> 3);
        o[1] = mw_widen6(((d[1] & 7) << 3) | (d[0] >> 5));
        o[2] = mw_widen5(d[0] & 31);
        break;
    case 5: /* RGBFB_R5G5B5PC */
        o[0] = mw_widen5((d[1] >> 2) & 31);
        o[1] = mw_widen5(((d[1] & 3) << 3) | (d[0] >> 5));
        o[2] = mw_widen5(d[0] & 31);
        break;
    case 6: /* RGBFB_A8R8G8B8 */
        o[0] = d[1]; o[1] = d[2]; o[2] = d[3];
        break;
    case 7: /* RGBFB_A8B8G8R8 */
        o[0] = d[3]; o[1] = d[2]; o[2] = d[1];
        break;
    case 8: /* RGBFB_R8G8B8A8 */
        o[0] = d[0]; o[1] = d[1]; o[2] = d[2];
        break;
    case 9: /* RGBFB_B8G8R8A8 */
        o[0] = d[2]; o[1] = d[1]; o[2] = d[0];
        break;
    case 10: { /* RGBFB_R5G6B5 */
        const uint32_t v = ((uint32_t)d[0] << 8) | d[1];
        o[0] = mw_widen5(v >> 11);
        o[1] = mw_widen6((v >> 5) & 63);
        o[2] = mw_widen5(v & 31);
        break;
    }
    case 11: { /* RGBFB_R5G5B5 */
        const uint32_t v = ((uint32_t)d[0] << 8) | d[1];
        o[0] = mw_widen5((v >> 10) & 31);
        o[1] = mw_widen5((v >> 5) & 31);
        o[2] = mw_widen5(v & 31);
        break;
    }
    case 12: { /* RGBFB_B5G6R5PC */
        o[0] = mw_widen5(d[0] & 31);
        o[1] = mw_widen6(((d[1] & 7) << 3) | (d[0] >> 5));
        o[2] = mw_widen5(d[1] >> 3);
        break;
    }
    case 13: { /* RGBFB_B5G5R5PC */
        o[0] = mw_widen5(d[0] & 31);
        o[1] = mw_widen5(((d[1] & 3) << 3) | (d[0] >> 5));
        o[2] = mw_widen5((d[1] >> 2) & 31);
        break;
    }
    default:
        o[0] = 0; o[1] = 0; o[2] = 0;
        break;
    }
    o[3] = 0xff;
}

typedef struct {
    uint32_t format;
    uint32_t bytes_per_pixel;
    uint32_t pitch;
    int32_t  frame_x;
    int32_t  frame_y;
    uint32_t count;
    uint32_t rects[MW_BLIT_MAX_RECTS * 4];
} mw_span_request;

static uint32_t mw_span_pixel_bytes(uint32_t format)
{
    return format == 1U ? 1U :
           format <= 3U ? 3U :
           (format >= 6U && format <= 9U) ? 4U : 2U;
}

static uint32_t mw_parse_span(const uint8_t *p, uint32_t bytes,
                             const uint8_t *span, uint32_t span_bytes,
                             mw_span_request *r)
{
    uint32_t kept = 0, i;
    if (bytes < 24)
        return MW_STATUS_INVALID;

    r->format = mw_be32(p + 4);
    if (r->format < 1 || r->format > 13)
        return MW_STATUS_INVALID;

    r->bytes_per_pixel = mw_span_pixel_bytes(r->format);
    r->pitch = mw_be32(p + 8);
    if (!r->pitch || r->pitch < r->bytes_per_pixel)
        return MW_STATUS_INVALID;

    r->frame_x = (int32_t)mw_be32(p + 12);
    r->frame_y = (int32_t)mw_be32(p + 16);
    r->count = mw_be32(p + 20);
    if (!r->count || r->count > MW_BLIT_MAX_RECTS || bytes != 24 + 16 * r->count)
        return MW_STATUS_INVALID;

    for (i = 0; i < r->count; ++i) {
        uint32_t rx0 = mw_be32(p + 24 + i * 16 + 0);
        uint32_t ry0 = mw_be32(p + 24 + i * 16 + 4);
        uint32_t rx1 = mw_be32(p + 24 + i * 16 + 8);
        uint32_t ry1 = mw_be32(p + 24 + i * 16 + 12);

        if (rx0 > rx1 || ry0 > ry1)
            return MW_STATUS_INVALID;
        if (rx0 == rx1 || ry0 == ry1)
            continue;
        if ((uint64_t)(ry1 - 1) * r->pitch + (uint64_t)rx1 * r->bytes_per_pixel > span_bytes)
            return MW_STATUS_INVALID;

        r->rects[kept * 4 + 0] = rx0;
        r->rects[kept * 4 + 1] = ry0;
        r->rects[kept * 4 + 2] = rx1;
        r->rects[kept * 4 + 3] = ry1;
        kept++;
    }

    r->count = kept;
    if (span_bytes && !span)
        return MW_STATUS_INVALID;

    return MW_STATUS_OK;
}

/* Present row converters: one unscaled row per call, one function per
 * (source layout, screen format) pair, resolved once per blit instead of
 * a per-pixel format dispatch (68k GLQuake spent ~21 ms per frame in that
 * per-pixel encoder).  Every converter produces exactly the bytes
 * mw_present_source_pixel + mw_encode_pixel -- or mw_clut_index for
 * RGBFB_CLUT -- produce per pixel, byte for byte. */
typedef void (*mw_blit_row_fn)(const mw_ctx *c, uint8_t *dst,
                               const uint32_t *src_buf, size_t first,
                               uint32_t count);

/* Little-endian 16/32-bit stores without spelling a cast the optimizer
 * would have to prove safe; both lower to a single str/strh. */
static inline void mw_store_u16(uint8_t *dst, uint32_t w)
{
    uint16_t v = (uint16_t)w;
    memcpy(dst, &v, sizeof(v));
}

static inline void mw_store_u32(uint8_t *dst, uint32_t w)
{
    memcpy(dst, &w, sizeof(w));
}

#if defined(__ARM_NEON)
/* Widen eight packed 565 pixels to interleaved 8-bit lanes.  alpha_first
 * picks A8R8G8B8 lane order over R8G8B8A8; the byte results equal the
 * scalar mw_widen5/mw_widen6 widening exactly. */
static uint8x8x4_t mw_565_to_lanes(uint16x8_t v, int alpha_first)
{
    uint16x8_t r5 = vshrq_n_u16(v, 11);
    uint16x8_t g6 = vandq_u16(vshrq_n_u16(v, 5), vdupq_n_u16(63U));
    uint16x8_t b5 = vandq_u16(v, vdupq_n_u16(31U));
    uint16x8_t r8 = vorrq_u16(vshlq_n_u16(r5, 3), vshrq_n_u16(r5, 2));
    uint16x8_t g8 = vorrq_u16(vshlq_n_u16(g6, 2), vshrq_n_u16(g6, 4));
    uint16x8_t b8 = vorrq_u16(vshlq_n_u16(b5, 3), vshrq_n_u16(b5, 2));
    uint8x8x4_t out;

    if (alpha_first) {
        out.val[0] = vdup_n_u8(0xffU);
        out.val[1] = vmovn_u16(r8);
        out.val[2] = vmovn_u16(g8);
        out.val[3] = vmovn_u16(b8);
    } else {
        out.val[0] = vmovn_u16(r8);
        out.val[1] = vmovn_u16(g8);
        out.val[2] = vmovn_u16(b8);
        out.val[3] = vdup_n_u8(0xffU);
    }
    return out;
}

/* Convert whole 8-pixel groups and return the first index left to the
 * scalar tail.  swap_rb exchanges the red and blue byte lanes; with the
 * alpha lane first that is lanes 1 and 3, otherwise 0 and 2. */
static uint32_t mw_neon_565_to_32(const uint16_t *src, uint8_t *dst,
                                  uint32_t count, int alpha_first, int swap_rb)
{
    uint32_t i = 0U;

    while (i + 8U <= count) {
        uint8x8x4_t out = mw_565_to_lanes(vld1q_u16(src + i), alpha_first);

        if (swap_rb) {
            uint8x8_t t = alpha_first ? out.val[1] : out.val[0];

            if (alpha_first) {
                out.val[1] = out.val[3];
                out.val[3] = t;
            } else {
                out.val[0] = out.val[2];
                out.val[2] = t;
            }
        }
        vst4_u8(dst + i * 4U, out);
        i += 8U;
    }
    return i;
}

static uint32_t mw_neon_565_to_24(const uint16_t *src, uint8_t *dst,
                                  uint32_t count, int swap_rb)
{
    uint32_t i = 0U;

    while (i + 8U <= count) {
        uint8x8x4_t lanes = mw_565_to_lanes(vld1q_u16(src + i), 0);
        uint8x8x3_t out;

        out.val[0] = swap_rb ? lanes.val[2] : lanes.val[0];
        out.val[1] = lanes.val[1];
        out.val[2] = swap_rb ? lanes.val[0] : lanes.val[2];
        vst3_u8(dst + i * 3U, out);
        i += 8U;
    }
    return i;
}

static uint32_t mw_neon_swap16(const uint16_t *src, uint8_t *dst, uint32_t count)
{
    uint32_t i = 0U;

    while (i + 8U <= count) {
        uint8x16_t bytes = vld1q_u8((const uint8_t *)(const void *)(src + i));

        vst1q_u8(dst + i * 2U, vrev16q_u8(bytes));
        i += 8U;
    }
    return i;
}
#else
static uint32_t mw_neon_565_to_32(const uint16_t *src, uint8_t *dst,
                                  uint32_t count, int alpha_first, int swap_rb)
{
    (void)src; (void)dst; (void)count; (void)alpha_first; (void)swap_rb;
    return 0U;
}

static uint32_t mw_neon_565_to_24(const uint16_t *src, uint8_t *dst,
                                  uint32_t count, int swap_rb)
{
    (void)src; (void)dst; (void)count; (void)swap_rb;
    return 0U;
}

static uint32_t mw_neon_swap16(const uint16_t *src, uint8_t *dst, uint32_t count)
{
    (void)src; (void)dst; (void)count;
    return 0U;
}
#endif

static void mw_row_565_to_rgb565pc(const mw_ctx *c, uint8_t *dst,
                                   const uint32_t *src_buf, size_t first,
                                   uint32_t count)
{
    (void)c;
    memcpy(dst, (const uint16_t *)src_buf + first, (size_t)count * 2U);
}

static void mw_row_565_to_rgb565be(const mw_ctx *c, uint8_t *dst,
                                   const uint32_t *src_buf, size_t first,
                                   uint32_t count)
{
    const uint16_t *src = (const uint16_t *)src_buf + first;
    uint32_t i = mw_neon_swap16(src, dst, count);

    (void)c;
    for (; i < count; ++i) {
        uint16_t v = src[i];
        dst[i * 2U] = (uint8_t)(v >> 8);
        dst[i * 2U + 1U] = (uint8_t)v;
    }
}

static void mw_row_565_to_rgb555pc(const mw_ctx *c, uint8_t *dst,
                                   const uint32_t *src_buf, size_t first,
                                   uint32_t count)
{
    const uint16_t *src = (const uint16_t *)src_buf + first;
    uint32_t i;

    (void)c;
    for (i = 0U; i < count; ++i) {
        uint32_t v = src[i];

        mw_store_u16(dst + i * 2U, ((v >> 11) << 10) |
                                    ((((v >> 5) & 63U) >> 1) << 5) | (v & 31U));
    }
}

static void mw_row_565_to_rgb555be(const mw_ctx *c, uint8_t *dst,
                                   const uint32_t *src_buf, size_t first,
                                   uint32_t count)
{
    const uint16_t *src = (const uint16_t *)src_buf + first;
    uint32_t i;

    (void)c;
    for (i = 0U; i < count; ++i) {
        uint32_t v = src[i];
        uint32_t w = ((v >> 11) << 10) |
                     ((((v >> 5) & 63U) >> 1) << 5) | (v & 31U);

        dst[i * 2U] = (uint8_t)(w >> 8);
        dst[i * 2U + 1U] = (uint8_t)w;
    }
}

static void mw_row_565_to_bgr565pc(const mw_ctx *c, uint8_t *dst,
                                   const uint32_t *src_buf, size_t first,
                                   uint32_t count)
{
    const uint16_t *src = (const uint16_t *)src_buf + first;
    uint32_t i;

    (void)c;
    for (i = 0U; i < count; ++i) {
        uint32_t v = src[i];

        mw_store_u16(dst + i * 2U, ((v & 31U) << 11) |
                                    (((v >> 5) & 63U) << 5) | (v >> 11));
    }
}

static void mw_row_565_to_bgr555pc(const mw_ctx *c, uint8_t *dst,
                                   const uint32_t *src_buf, size_t first,
                                   uint32_t count)
{
    const uint16_t *src = (const uint16_t *)src_buf + first;
    uint32_t i;

    (void)c;
    for (i = 0U; i < count; ++i) {
        uint32_t v = src[i];

        mw_store_u16(dst + i * 2U, ((v & 31U) << 10) |
                                    ((((v >> 5) & 63U) >> 1) << 5) | (v >> 11));
    }
}

#define MW_ROW_565_TO_32(FN, ALPHA_FIRST, SWAP_RB)                          \
static void FN(const mw_ctx *c, uint8_t *dst, const uint32_t *src_buf,      \
               size_t first, uint32_t count)                               \
{                                                                           \
    const uint16_t *src = (const uint16_t *)src_buf + first;                \
    uint32_t i = mw_neon_565_to_32(src, dst, count, ALPHA_FIRST, SWAP_RB);  \
                                                                            \
    (void)c;                                                                \
    for (; i < count; ++i) {                                                \
        uint32_t v = src[i];                                                \
        uint32_t r = mw_widen5(v >> 11);                                    \
        uint32_t g = mw_widen6((v >> 5) & 63U);                             \
        uint32_t b = mw_widen5(v & 31U);                                    \
                                                                            \
        if (ALPHA_FIRST)                                                    \
            mw_store_u32(dst + i * 4U, SWAP_RB ?                            \
                ((r << 24) | (g << 16) | (b << 8) | 0xffU) :                \
                ((b << 24) | (g << 16) | (r << 8) | 0xffU));                \
        else                                                                \
            mw_store_u32(dst + i * 4U, SWAP_RB ?                            \
                (0xff000000U | (r << 16) | (g << 8) | b) :                  \
                (0xff000000U | (b << 16) | (g << 8) | r));                  \
    }                                                                       \
}

MW_ROW_565_TO_32(mw_row_565_to_argb8888, 1, 0)   /* 6: RGBFB_A8R8G8B8 */
MW_ROW_565_TO_32(mw_row_565_to_abgr8888, 1, 1)   /* 7: RGBFB_A8B8G8R8 */
MW_ROW_565_TO_32(mw_row_565_to_rgba8888, 0, 0)   /* 8: RGBFB_R8G8B8A8 */
MW_ROW_565_TO_32(mw_row_565_to_bgra8888, 0, 1)   /* 9: RGBFB_B8G8R8A8 */
#undef MW_ROW_565_TO_32

static void mw_row_565_to_rgb888(const mw_ctx *c, uint8_t *dst,
                                 const uint32_t *src_buf, size_t first,
                                 uint32_t count)
{
    const uint16_t *src = (const uint16_t *)src_buf + first;
    uint32_t i = mw_neon_565_to_24(src, dst, count, 0);

    (void)c;
    for (; i < count; ++i) {
        uint16_t v = src[i];

        dst[i * 3U] = mw_widen5(v >> 11);
        dst[i * 3U + 1U] = mw_widen6((v >> 5) & 63U);
        dst[i * 3U + 2U] = mw_widen5(v & 31U);
    }
}

static void mw_row_565_to_bgr888(const mw_ctx *c, uint8_t *dst,
                                 const uint32_t *src_buf, size_t first,
                                 uint32_t count)
{
    const uint16_t *src = (const uint16_t *)src_buf + first;
    uint32_t i = mw_neon_565_to_24(src, dst, count, 1);

    (void)c;
    for (; i < count; ++i) {
        uint16_t v = src[i];

        dst[i * 3U] = mw_widen5(v & 31U);
        dst[i * 3U + 1U] = mw_widen6((v >> 5) & 63U);
        dst[i * 3U + 2U] = mw_widen5(v >> 11);
    }
}

static void mw_row_565_to_clut8(const mw_ctx *c, uint8_t *dst,
                                const uint32_t *src_buf, size_t first,
                                uint32_t count)
{
    const uint16_t *src = (const uint16_t *)src_buf + first;
    uint32_t i;

    for (i = 0U; i < count; ++i) {
        uint32_t v = src[i];
        uint32_t r = mw_widen5(v >> 11);
        uint32_t g = mw_widen6((v >> 5) & 63U);
        uint32_t b = mw_widen5(v & 31U);

        dst[i] = c->presented_clut[((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)];
    }
}

static void mw_row_rgba_to_rgb888(const mw_ctx *c, uint8_t *dst,
                                  const uint32_t *src_buf, size_t first,
                                  uint32_t count)
{
    uint32_t i;

    (void)c;
    for (i = 0U; i < count; ++i) {
        uint32_t pix = src_buf[first + i];

        dst[i * 3U] = (uint8_t)(pix >> 24);
        dst[i * 3U + 1U] = (uint8_t)(pix >> 16);
        dst[i * 3U + 2U] = (uint8_t)(pix >> 8);
    }
}

static void mw_row_rgba_to_bgr888(const mw_ctx *c, uint8_t *dst,
                                  const uint32_t *src_buf, size_t first,
                                  uint32_t count)
{
    uint32_t i;

    (void)c;
    for (i = 0U; i < count; ++i) {
        uint32_t pix = src_buf[first + i];

        dst[i * 3U] = (uint8_t)(pix >> 8);
        dst[i * 3U + 1U] = (uint8_t)(pix >> 16);
        dst[i * 3U + 2U] = (uint8_t)(pix >> 24);
    }
}

/* 16-bit big-endian targets from an RGBA source. */
#define MW_ROW_RGBA_TO_16(FN, PACK, BIG_ENDIAN)                             \
static void FN(const mw_ctx *c, uint8_t *dst, const uint32_t *src_buf,      \
               size_t first, uint32_t count)                                \
{                                                                           \
    uint32_t i;                                                             \
                                                                            \
    (void)c;                                                                \
    for (i = 0U; i < count; ++i) {                                          \
        uint32_t pix = src_buf[first + i];                                  \
        uint32_t r = pix >> 24;                                             \
        uint32_t g = (pix >> 16) & 0xffU;                                             \
        uint32_t b = (pix >> 8) & 0xffU;                                              \
        uint32_t w = PACK;                                                  \
                                                                            \
        if (BIG_ENDIAN) {                                                   \
            dst[i * 2U] = (uint8_t)(w >> 8);                                \
            dst[i * 2U + 1U] = (uint8_t)w;                                  \
        } else {                                                            \
            mw_store_u16(dst + i * 2U, w);                                  \
        }                                                                   \
    }                                                                       \
}

MW_ROW_RGBA_TO_16(mw_row_rgba_to_rgb565pc, ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3), 0)
MW_ROW_RGBA_TO_16(mw_row_rgba_to_rgb555pc, ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3), 0)
MW_ROW_RGBA_TO_16(mw_row_rgba_to_bgr565pc, ((b >> 3) << 11) | ((g >> 2) << 5) | (r >> 3), 0)
MW_ROW_RGBA_TO_16(mw_row_rgba_to_bgr555pc, ((b >> 3) << 10) | ((g >> 3) << 5) | (r >> 3), 0)
MW_ROW_RGBA_TO_16(mw_row_rgba_to_rgb565be, ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3), 1)
MW_ROW_RGBA_TO_16(mw_row_rgba_to_rgb555be, ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3), 1)
#undef MW_ROW_RGBA_TO_16

#define MW_ROW_RGBA_TO_32(FN, ALPHA_FIRST, SWAP_RB)                         \
static void FN(const mw_ctx *c, uint8_t *dst, const uint32_t *src_buf,      \
               size_t first, uint32_t count)                                \
{                                                                           \
    uint32_t i;                                                             \
                                                                            \
    (void)c;                                                                \
    for (i = 0U; i < count; ++i) {                                          \
        uint32_t pix = src_buf[first + i];                                  \
        uint32_t r = pix >> 24;                                             \
        uint32_t g = (pix >> 16) & 0xffU;                                             \
        uint32_t b = (pix >> 8) & 0xffU;                                              \
                                                                            \
        if (ALPHA_FIRST)                                                    \
            mw_store_u32(dst + i * 4U, SWAP_RB ?                            \
                ((r << 24) | (g << 16) | (b << 8) | 0xffU) :                \
                ((b << 24) | (g << 16) | (r << 8) | 0xffU));                \
        else                                                                \
            mw_store_u32(dst + i * 4U, SWAP_RB ?                            \
                (0xff000000U | (r << 16) | (g << 8) | b) :                  \
                (0xff000000U | (b << 16) | (g << 8) | r));                  \
    }                                                                       \
}

MW_ROW_RGBA_TO_32(mw_row_rgba_to_argb8888, 1, 0)  /* 6: RGBFB_A8R8G8B8 */
MW_ROW_RGBA_TO_32(mw_row_rgba_to_abgr8888, 1, 1)  /* 7: RGBFB_A8B8G8R8 */
MW_ROW_RGBA_TO_32(mw_row_rgba_to_rgba8888, 0, 0)  /* 8: RGBFB_R8G8B8A8 */
MW_ROW_RGBA_TO_32(mw_row_rgba_to_bgra8888, 0, 1)  /* 9: RGBFB_B8G8R8A8 */
#undef MW_ROW_RGBA_TO_32

static void mw_row_rgba_to_clut8(const mw_ctx *c, uint8_t *dst,
                                 const uint32_t *src_buf, size_t first,
                                 uint32_t count)
{
    uint32_t i;

    for (i = 0U; i < count; ++i) {
        uint32_t pix = src_buf[first + i];

        dst[i] = c->presented_clut[(((pix >> 24) >> 3) << 10) |
                                   ((((pix >> 16) & 0xffU) >> 3) << 5) |
                                   (((pix >> 8) & 0xffU) >> 3)];
    }
}

static mw_blit_row_fn mw_blit_row_for(int source_rgb565, uint32_t format)
{
    static const mw_blit_row_fn rows565[14] = {
        NULL,
        mw_row_565_to_clut8,
        mw_row_565_to_rgb888,
        mw_row_565_to_bgr888,
        mw_row_565_to_rgb565pc,
        mw_row_565_to_rgb555pc,
        mw_row_565_to_argb8888,
        mw_row_565_to_abgr8888,
        mw_row_565_to_rgba8888,
        mw_row_565_to_bgra8888,
        mw_row_565_to_rgb565be,
        mw_row_565_to_rgb555be,
        mw_row_565_to_bgr565pc,
        mw_row_565_to_bgr555pc
    };
    static const mw_blit_row_fn rows_rgba[14] = {
        NULL,
        mw_row_rgba_to_clut8,
        mw_row_rgba_to_rgb888,
        mw_row_rgba_to_bgr888,
        mw_row_rgba_to_rgb565pc,
        mw_row_rgba_to_rgb555pc,
        mw_row_rgba_to_argb8888,
        mw_row_rgba_to_abgr8888,
        mw_row_rgba_to_rgba8888,
        mw_row_rgba_to_bgra8888,
        mw_row_rgba_to_rgb565be,
        mw_row_rgba_to_rgb555be,
        mw_row_rgba_to_bgr565pc,
        mw_row_rgba_to_bgr555pc
    };

    if (format == 0U || format > 13U)
        return NULL;
    return (source_rgb565 ? rows565 : rows_rgba)[format];
}

/* Waits until the frame to be read out is in memory and readable. */
static int mw_blit_wait_source(mw_ctx *c, uint32_t latest)
{
    if (!c->color_rgb565[latest])
        return minigl_raster_prepare_present();
    if (c->color_direct[latest])
        return mw_buffer_cpu_visible(c, latest);
    return minigl_raster_wait_target((uintptr_t)c->color_buffers[latest]);
}

/* Copies colour buffer `latest` out. `present` charges the wait and the copy to
 * the swap stages; a synchronous MW_BLIT stays in the op's own stage. */
static uint32_t mw_blit(mw_ctx *c, const uint8_t *p, uint32_t bytes,
                       uint8_t *span, uint32_t span_bytes, uint32_t latest,
                       size_t *written_offset, size_t *written_bytes, int present)
{
    mw_span_request r;
    uint32_t status = mw_parse_span(p, bytes, span, span_bytes, &r);
    if (status != MW_STATUS_OK)
        return status;

    const uint32_t *src_buf;
    int source_rgb565;
    int source_bottom_up;

    /* Host requests bypass the per-command format sync. */
    mw_sync_active_format(c);
    if (present)
        minigl_profile_push(MGLP_SWAP_DRAIN);
    int ready = mw_blit_wait_source(c, latest);
    if (present)
        minigl_profile_pop();
    if (!ready)
        return MW_STATUS_FAILED;
    if (present) {
        if (minigl_profile_enabled())
            g_present_copy_us = minigl_platform_time_us();
        minigl_profile_push(MGLP_SWAP_COPY);
    }
    /* RasterIX wrote this frame past the caches, and reading the end of the
     * buffer before it can have prefetched its first lines. Invalidate the
     * presented buffer, which MW_PRESENT has already unbound. */
    if (c->color_rgb565[latest] && !c->color_direct[latest])
        minigl_platform_cache_invalidate(NULL, (uintptr_t)c->color_buffers[latest],
                                         (size_t)c->width * c->height * 2U);
    /* The latest buffer may keep the GPU layout while the active one was
     * already converted (or vice versa); follow the buffer, not the live
     * raster target. */
    source_rgb565 = c->color_rgb565[latest] != 0U &&
                    !(c->framebuffer.color && c->color_direct[latest]);
    /* The RGB565 layout shares its row order with the RGBA view converted
     * in place (hardware-confirmed unflipped through app-runtime-25), so no
     * row flip here either; the flip the 68k span path historically applied
     * double-flipped RasterIX frames. */
    source_bottom_up = 0;
    src_buf = c->color_buffers[latest];
    if (!src_buf) {
        if (present)
            minigl_profile_pop();
        return MW_STATUS_FAILED;
    }
    if (r.format == 1U)
        mw_refresh_presented_clut(c);

    int scaled = (c->state.target.present_width != c->width || c->state.target.present_height != c->height);
    uint32_t frame_w = scaled ? c->state.target.present_width : c->width;
    uint32_t frame_h = scaled ? c->state.target.present_height : c->height;

    int32_t bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    if (scaled) {
        mw_letterbox_rect(c->width, c->height, frame_w, frame_h, &bx0, &by0, &bx1, &by1);
    }

    size_t clean_offset = 0U, clean_bytes = 0U;

    if (r.count > 0) {
        uint32_t top = 0x7fffffffU, bottom = 0;
        uint32_t i;
        for (i = 0; i < r.count; ++i) {
            if (r.rects[i * 4 + 1] < top) top = r.rects[i * 4 + 1];
            if (r.rects[i * 4 + 3] > bottom) bottom = r.rects[i * 4 + 3];
        }

        int64_t first = (int64_t)top > (int64_t)r.frame_y ? (int64_t)top : (int64_t)r.frame_y;
        int64_t last = (int64_t)bottom < (int64_t)r.frame_y + frame_h ? (int64_t)bottom : (int64_t)r.frame_y + frame_h;

        if (last > first) {
            mw_blit_row_fn row_fn = scaled ? NULL :
                mw_blit_row_for(source_rgb565, r.format);
            int64_t frame_right = (int64_t)frame_w + r.frame_x;
            int64_t frame_left = r.frame_x < 0 ? 0 : r.frame_x;

            if (row_fn != NULL && r.count == 1) {
                /* One clip rectangle: its column clip is the same for every
                 * row, so hoist it out of the row loop and let the row
                 * converter run without any per-pixel bounds work. */
                int64_t lo = (int64_t)r.rects[0] > frame_left ? (int64_t)r.rects[0] : frame_left;
                int64_t hi = (int64_t)r.rects[2] < frame_right ? (int64_t)r.rects[2] : frame_right;

                if (hi > lo) {
                    size_t dst_x = (size_t)lo * r.bytes_per_pixel;
                    size_t src_x = (size_t)(lo - r.frame_x);
                    uint32_t count = (uint32_t)(hi - lo);
                    int64_t at;

                    for (at = first; at < last; ++at)
                        row_fn(c, span + (size_t)at * r.pitch + dst_x, src_buf,
                               (size_t)(at - r.frame_y) * c->width + src_x, count);
                }
            } else if (row_fn != NULL) {
                for (int64_t at = first; at < last; ++at) {
                    uint32_t row = (uint32_t)at;
                    int64_t fy = at - r.frame_y;
                    uint8_t *dst_row = span + (size_t)row * r.pitch;

                    for (i = 0; i < r.count; ++i) {
                        int64_t lo, hi;

                        if (row < r.rects[i * 4 + 1] || row >= r.rects[i * 4 + 3])
                            continue;
                        lo = (int64_t)r.rects[i * 4] > frame_left ? (int64_t)r.rects[i * 4] : frame_left;
                        hi = (int64_t)r.rects[i * 4 + 2] < frame_right ? (int64_t)r.rects[i * 4 + 2] : frame_right;
                        if (hi <= lo)
                            continue;
                        row_fn(c, dst_row + (size_t)lo * r.bytes_per_pixel, src_buf,
                               (size_t)fy * c->width + (size_t)(lo - r.frame_x),
                               (uint32_t)(hi - lo));
                    }
                }
            } else {
                /* Scaled present: sample the source per destination pixel. */
                for (int64_t at = first; at < last; ++at) {
                    uint32_t row = (uint32_t)at;
                    int64_t fy = at - r.frame_y;
                    uint8_t *dst_row = span + (size_t)row * r.pitch;

                    for (i = 0; i < r.count; ++i) {
                        if (row < r.rects[i * 4 + 1] || row >= r.rects[i * 4 + 3])
                            continue;

                        int64_t lo = (int64_t)r.rects[i * 4] > frame_left ? (int64_t)r.rects[i * 4] : frame_left;
                        int64_t hi = (int64_t)r.rects[i * 4 + 2] < frame_right ? (int64_t)r.rects[i * 4 + 2] : frame_right;

                        for (int64_t col = lo; col < hi; ++col) {
                            int64_t fx = col - r.frame_x;
                            uint32_t pix;

                            if (fx >= bx0 && fx < bx1 && fy >= by0 && fy < by1) {
                                int64_t sx = (fx - bx0) * (int64_t)c->width / (bx1 - bx0);
                                int64_t sy = (fy - by0) * (int64_t)c->height / (by1 - by0);
                                if (sx >= 0 && sx < (int64_t)c->width && sy >= 0 && sy < (int64_t)c->height) {
                                    if (source_bottom_up)
                                        sy = (int64_t)c->height - 1 - sy;
                                    pix = mw_present_source_pixel(src_buf, source_rgb565,
                                                                  (size_t)sy * c->width + sx);
                                } else {
                                    pix = 0x000000ffU;
                                }
                            } else {
                                pix = 0x000000ffU;
                            }

                            uint8_t p_col[4];
                            p_col[0] = (uint8_t)(pix >> 24);
                            p_col[1] = (uint8_t)(pix >> 16);
                            p_col[2] = (uint8_t)(pix >> 8);
                            p_col[3] = (uint8_t)pix;

                            uint8_t *dst = dst_row + (size_t)col * r.bytes_per_pixel;
                            if (r.format == 1U)
                                *dst = mw_clut_index(c, p_col);
                            else
                                mw_encode_pixel(r.format, p_col, dst);
                        }
                    }
                }
            }
            /* Only the rows the request touched were written; the caller
             * cleans this range instead of the whole span. */
            clean_offset = (size_t)first * r.pitch;
            clean_bytes = span_bytes - clean_offset;
            {
                uint64_t rows_bytes = (uint64_t)(last - first) * r.pitch;

                if (rows_bytes < (uint64_t)clean_bytes)
                    clean_bytes = (size_t)rows_bytes;
            }
        }
    }

    if (present)
        minigl_profile_pop();
    if (written_offset)
        *written_offset = clean_offset;
    if (written_bytes)
        *written_bytes = clean_bytes;
    return MW_STATUS_OK;
}

/* Whether a present request writes every byte of a bitmap of `span_bytes`, for
 * a program that asked for more than one buffer. A flipped page holds an older
 * picture, so a narrower present or a padded row can't use one. */
static int mw_present_covers_screen(const mw_ctx *c, const uint8_t *p,
                                    uint32_t span_bytes)
{
    uint32_t pitch = mw_be32(p + 8);
    uint32_t height = c->state.target.present_height;

    return c->state.target.buffer_count > 1U && mw_be32(p + 20) == 1U &&
           mw_be32(p + 12) == 0U && mw_be32(p + 16) == 0U &&
           mw_be32(p + 24) == 0U && mw_be32(p + 28) == 0U &&
           mw_be32(p + 32) == c->state.target.present_width &&
           mw_be32(p + 36) == height && height != 0U &&
           (uint64_t)c->state.target.present_width *
               mw_span_pixel_bytes(mw_be32(p + 4)) == pitch &&
           (uint64_t)pitch * height == span_bytes;
}

/* The card memory a span request writes, when its offset and length lie in the
 * aperture presents may use. */
static uint32_t mw_present_span_target(const uint8_t *payload, uint32_t bytes,
                                       uint8_t **span, uint32_t *arm,
                                       uint32_t *span_bytes)
{
    uint32_t card_offset = mw_be32(payload + bytes - 8U);

    *span_bytes = mw_be32(payload + bytes - 4U);
    *arm = card_offset + ADDR_ADJ;
    if (card_offset < MNT_FB_BASE || *span_bytes == 0U || *arm < card_offset ||
        !g_present_vram_limit_arm ||
        (uint64_t)*arm + *span_bytes > g_present_vram_limit_arm)
        return MW_STATUS_UNAVAILABLE;
    *span = g_present_vram_base ? g_present_vram_base + card_offset :
                                  (uint8_t *)(uintptr_t)*arm;
    return MW_STATUS_OK;
}

static uint32_t mw_present_span(mw_ctx *c, const uint8_t *payload, uint32_t bytes,
                                uint32_t source)
{
    uint32_t page = 0U;
    uint32_t request_bytes;
    uint32_t span_bytes;
    uint32_t arm;
    uint8_t *span;
    uint32_t status;

    if (!c || !payload || bytes < 32U)
        return MW_STATUS_INVALID;
#if MW_LAZY_TARGET
    if (!mw_ctx_ensure_target(c))
        return MW_STATUS_FAILED;
#endif
    if (g_raster_context != c) {
        if (!mw_ctx_bind_buffers(c))
            return MW_STATUS_FAILED;
        mw_ctx_sync_to_raster(c);
    }
    request_bytes = bytes - 8U;
    status = mw_present_span_target(payload, bytes, &span, &arm, &span_bytes);
    if (status != MW_STATUS_OK)
        return status;
    {
        size_t written_offset = 0U, written_bytes = 0U;

        minigl_profile_push(MGLP_SWAP_FLIP);
        if (request_bytes >= 40U &&
            mw_present_covers_screen(c, payload, span_bytes))
            page = minigl_platform_flip_begin(arm, mw_be32(payload + 8),
                                              c->state.target.present_height);
        else
            minigl_platform_flip_settle(arm, span_bytes);
        minigl_profile_pop();
        if (page != 0U)
            span = (uint8_t *)(uintptr_t)page;
        status = mw_blit(c, payload, request_bytes, span, span_bytes, source,
                         &written_offset, &written_bytes, 1);
        if (page != 0U) {
            if (status == MW_STATUS_OK) {
                minigl_profile_push(MGLP_SWAP_FLIP);
                if (mw_be32(payload) & MW_PRESENT_SPAN_SYNC)
                    minigl_platform_flip_wait_shown();
                minigl_platform_flip_submit(page);
                minigl_profile_pop();
            }
        } else if (status == MW_STATUS_OK && written_bytes != 0U) {
            minigl_profile_push(MGLP_SWAP_COPY);
            minigl_platform_cache_clean(NULL, (uintptr_t)span + written_offset,
                                        written_bytes);
            minigl_platform_barrier(NULL);
            minigl_profile_pop();
        }
    }
    return status;
}

uint32_t mw_host_present_span(mw_ctx *c, const uint8_t *payload, uint32_t bytes)
{
    if (!c)
        return MW_STATUS_INVALID;
    return mw_present_span(c, payload, bytes, c->state.target.latest);
}

/* One wire present, now: counted, or reported as the context's GL error.  Its
 * wait, copy and flip are charged to sdr, scpy and sfli, so what stays in
 * srest is the rest of it. */
static void mw_ctx_present_span(mw_ctx *c, const uint8_t *payload, uint32_t bytes,
                                uint32_t source)
{
    minigl_profile_push(MGLP_SWAP_REST);
    if (mw_present_span(c, payload, bytes, source) != MW_STATUS_OK)
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
    else
        minigl_profile_count(MGLP_N_ASYNC_PRESENTS, 1U);
    minigl_profile_pop();
}

/* Leaves a flagged present pending when nothing that may run before it can
 * change what it shows: the frame is in a RasterIX buffer no draw is bound to,
 * and the request is already known to be good. */
static int mw_ctx_defer_present(mw_ctx *c, const uint8_t *payload, uint32_t bytes)
{
    mw_span_request r;
    uint8_t *span;
    uint32_t arm, span_bytes;
    uint32_t latest = c->state.target.latest;

    if (!g_present_may_defer || bytes < 32U || bytes > MW_PRESENT_SPAN_MAX_BYTES ||
        (mw_be32(payload) & (MW_PRESENT_SPAN_SYNC | MW_PRESENT_SPAN_DEFER)) !=
            MW_PRESENT_SPAN_DEFER ||
        c->present_select != NULL || c->framebuffer.color != NULL ||
        c->state.target.buffer_count < 2U ||
        c->state.draw_buffer == 0x404 || c->state.draw_buffer == 0x400 ||
        latest == c->state.target.back ||
        !c->color_rgb565[latest] || c->color_direct[latest] ||
        mw_present_span_target(payload, bytes, &span, &arm, &span_bytes) != MW_STATUS_OK ||
        mw_parse_span(payload, bytes - 8U, span, span_bytes, &r) != MW_STATUS_OK)
        return 0;
    memcpy(g_present.request, payload, bytes);
    g_present.bytes = bytes;
    g_present.source = latest;
    g_present.recorded_us = minigl_platform_time_us();
    g_present.polled_us = g_present.recorded_us;
    g_present.c = c;
    minigl_profile_count(MGLP_N_DEFERRED, 1U);
    return 1;
}

/* Runs the pending present.  `cause` is a mw_present_cause when something
 * needed it before its frame was known to be finished, else -1.
 *
 * An ARM app that takes the rasterizer gets here on its own stack, where the
 * wait can park and the app can be stopped for good, in the wait or in the
 * copy.  So the frame is waited for with the record and the context untouched,
 * and the record is cleared only once the present has run: whoever looks next
 * finds it still pending and starts over. */
static void mw_present_run(int cause)
{
    mw_ctx *c = g_present.c;
    uint64_t began = 0U;
    int ready;

    if (c == NULL)
        return;
    if (minigl_profile_enabled())
        began = minigl_platform_time_us();
    g_present_copy_us = 0U;
    minigl_profile_push(MGLP_SWAP_DRAIN);
    ready = minigl_raster_wait_target((uintptr_t)c->color_buffers[g_present.source]);
    minigl_profile_pop();
    /* A reset or another call may have ended it while this one was parked. */
    if (g_present.c != c)
        return;
    if (ready)
        mw_ctx_present_span(c, g_present.request, g_present.bytes, g_present.source);
    else
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
    g_present.c = NULL;
    if (minigl_profile_enabled()) {
        if (cause >= 0) {
            const uint64_t waited = (g_present_copy_us != 0U ? g_present_copy_us :
                                     minigl_platform_time_us()) - began;

            minigl_profile_count((MiniGLProfileCounter)(MGLP_N_FORCED_PRESENT + cause), 1U);
            minigl_profile_count(MGLP_N_FORCED_US, (uint32_t)waited);
        }
        if (g_present_copy_us != 0U) {
            minigl_profile_count(MGLP_N_DEFER_LAG_US,
                                 (uint32_t)(g_present_copy_us - g_present.recorded_us));
            minigl_profile_count(MGLP_N_DEFER_LAG_SAMPLES, 1U);
        }
    }
    if (g_present_done_hook != NULL)
        g_present_done_hook();
}

void mw_host_present_force(mw_present_cause cause)
{
    mw_present_run((int)cause);
}

int mw_host_present_poll(void)
{
    mw_ctx *c = g_present.c;
    uint64_t now;

    if (c == NULL)
        return 0;
    now = minigl_platform_time_us();
    g_present.polled_us = now;
    /* The pending context holds the rasterizer: any other one runs the present
     * before it takes it.  A failed engine finishes nothing, and the present
     * then fails in its wait.  The time limit is the present's own: the ring's
     * watchdog restarts only when the ring is empty, which a streaming program
     * may never leave it. */
    if (!minigl_raster_target_ready((uintptr_t)c->color_buffers[g_present.source]) &&
        !minigl_raster_engine_failed() &&
        now - g_present.recorded_us < MW_PRESENT_TIMEOUT_US)
        return 1;
    mw_present_run(-1);
    return 0;
}

const mw_ctx *mw_host_present_owner(void)
{
    return g_present.c;
}

void mw_host_set_present_done_hook(void (*hook)(void))
{
    g_present_done_hook = hook;
}

void mw_host_present_drop(void)
{
    g_present.c = NULL;
    g_present_may_defer = 0;
}

int mw_host_present_pending(void)
{
    return g_present.c != NULL;
}

static uint32_t mw_capture(mw_ctx *c, const uint8_t *p, uint32_t bytes,
                          const uint8_t *span, uint32_t span_bytes)
{
    mw_span_request r;
    uint32_t status = mw_parse_span(p, bytes, span, span_bytes, &r);
    if (status != MW_STATUS_OK)
        return status;

    mw_sync_active_format(c);
    if (!minigl_raster_finish())
        return MW_STATUS_FAILED;

    int scaled = (c->state.target.present_width != c->width || c->state.target.present_height != c->height);
    uint32_t frame_w = scaled ? c->state.target.present_width : c->width;
    uint32_t frame_h = scaled ? c->state.target.present_height : c->height;


    /* Slow path: decode span into back buffer */
    memset(c->color_buffers[c->state.target.back], 0, (size_t)c->width * c->height * sizeof(uint32_t));
    c->color_rgb565[c->state.target.back] = 0U;

    int32_t bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    if (scaled) {
        mw_letterbox_rect(c->width, c->height, frame_w, frame_h, &bx0, &by0, &bx1, &by1);
    }

    for (uint32_t i = 0; i < r.count; ++i) {
        const uint32_t *rc = &r.rects[i * 4];
        int64_t lo = (int64_t)rc[0] > (int64_t)(r.frame_x < 0 ? 0 : r.frame_x)
                   ? (int64_t)rc[0] : (int64_t)(r.frame_x < 0 ? 0 : r.frame_x);
        int64_t hi = (int64_t)rc[2] < (int64_t)frame_w + r.frame_x
                   ? (int64_t)rc[2] : (int64_t)frame_w + r.frame_x;
        int64_t first = (int64_t)rc[1] > (int64_t)r.frame_y
                      ? (int64_t)rc[1] : (int64_t)r.frame_y;
        int64_t last = (int64_t)rc[3] < (int64_t)frame_h + r.frame_y
                     ? (int64_t)rc[3] : (int64_t)frame_h + r.frame_y;

        for (int64_t row = first; row < last; ++row) {
            int64_t fy = row - r.frame_y;
            int64_t dy = fy;
            if (scaled) {
                if (bx1 <= bx0 || by1 <= by0)
                    continue;
                dy = (fy - by0) * (int64_t)c->height / (by1 - by0);
                if (dy < 0 || dy >= (int64_t)c->height)
                    continue;
            }

            const uint8_t *src_row = span + (size_t)row * r.pitch;
            uint32_t *dst_row = c->color_buffers[c->state.target.back] + (size_t)dy * c->width;

            for (int64_t c_col = lo; c_col < hi; ++c_col) {
                int64_t px = c_col - r.frame_x;
                int64_t dx = px;
                if (scaled) {
                    dx = (px - bx0) * (int64_t)c->width / (bx1 - bx0);
                    if (dx < 0 || dx >= (int64_t)c->width)
                        continue;
                }

                const uint8_t *d = src_row + (size_t)c_col * r.bytes_per_pixel;
                uint8_t o[4];
                mw_decode_pixel(r.format, d, o);
                dst_row[dx] = ((uint32_t)o[0] << 24) | ((uint32_t)o[1] << 16) | ((uint32_t)o[2] << 8) | 0xffU;
            }
        }
    }

    c->state.target.latest = c->state.target.back;
    return MW_STATUS_OK;
}

/* The one texture whose update MW_TEXTURE_SPAN can leave in the card's pages
 * alone: an RGB image of level 0 that the pages hold texel for texel, with
 * nothing derived from it. */
static int mw_card_texels_candidate(const mw_texture *t)
{
    uint32_t w = t->widths[0], h = t->heights[0], level;

    /* A higher level defined on its own may have to be sent to the
     * rasterizer again, which the path through mw_publish_subimage does. */
    for (level = 1U; level < MW_MAX_MIP_LEVELS; ++level)
        if (t->pixels[level])
            return 0;
    return t->target == MW_TEXTURE_TARGET_2D && !t->indexed &&
           t->klass[0] == ZZ9K_MGL_TEXCLASS_RGB && t->internal_rgb[0] &&
           w <= 256U && h <= 256U && (w & (w - 1U)) == 0U && (h & (h - 1U)) == 0U &&
           !mw_texmgr_generates(t, 0U) && !t->upload_lost;
}

/* MW_TEXTURE_SPAN: glTexSubImage2D of level 0 with RGB565 pixels that are
 * already in card memory.  `span` is the source the service has checked
 * against readable card memory; nothing refers to it after the call.  The
 * request's own faults are reported by the status.  An unknown texture or a
 * rectangle outside the level also sets the GL error the wire command sets. */
static uint32_t mw_texture_span(mw_ctx *c, const uint8_t *p, uint32_t bytes,
                                const uint8_t *span, uint32_t span_bytes)
{
    const MWTextureSpanRequest *r = (const MWTextureSpanRequest *)p;
    uint32_t pitch, src_x, src_y, name, xoffset, yoffset, width, height;
    const uint8_t *source;
    mw_mip_update update;
    mw_texture *t;
    int attached;

    if (bytes != sizeof(*r) || mw_be32(r->format) != 10U || mw_be32(r->level) != 0U)
        return MW_STATUS_INVALID;
    pitch = mw_be32(r->pitch);
    src_x = mw_be32(r->src_x);
    src_y = mw_be32(r->src_y);
    name = mw_be32(r->name);
    xoffset = mw_be32(r->xoffset);
    yoffset = mw_be32(r->yoffset);
    width = mw_be32(r->width);
    height = mw_be32(r->height);
    if (((uint64_t)src_x + width) * 2U > pitch)
        return MW_STATUS_INVALID;
    if (width && height) {
        uint64_t last_row = (uint64_t)src_y + height - 1U;

        /* The pitch is at least one row here, so the division is defined and
         * the product stays within 32 bits. */
        if (!span || last_row > span_bytes / pitch ||
            last_row * pitch + ((uint64_t)src_x + width) * 2U > span_bytes)
            return MW_STATUS_INVALID;
    }

    t = mw_texmgr_peek(&c->texmgr, name);
    if (!t || !t->pixels[0] || t->target == MW_TEXTURE_TARGET_CUBE ||
        t->target == MW_TEXTURE_TARGET_3D ||
        xoffset > t->widths[0] || width > t->widths[0] - xoffset ||
        yoffset > t->heights[0] || height > t->heights[0] - yoffset) {
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
        return MW_STATUS_INVALID;
    }
    if (!width || !height)
        return MW_STATUS_OK;

    source = span + (size_t)src_y * pitch + (size_t)src_x * 2U;
    /* The media session, the host or a device wrote the pixels: read them
     * from memory, not from lines a cache still holds.  Only the rows of the
     * rectangle, as one range when they touch.  Before any write, so a source
     * that cannot be read fresh changes nothing. */
    uint64_t flush_began = mwts_begin();
    if (pitch == width * 2U || g_mwts_one_range) {
        /* The last row ends at its last pixel, not at the pitch. */
        if (!minigl_platform_cache_refresh((uintptr_t)source,
                                           (size_t)(height - 1U) * pitch + (size_t)width * 2U))
            return MW_STATUS_UNAVAILABLE;
    } else {
        for (uint32_t row = 0U; row < height; ++row)
            if (!minigl_platform_cache_refresh((uintptr_t)(source + (size_t)row * pitch),
                                               (size_t)width * 2U))
                return MW_STATUS_UNAVAILABLE;
    }
    mwts_end(MWTS_FLUSH, flush_began);

    attached = mw_is_color_attachment(c, name);
    if (attached) {
        uint32_t error = mw_flush_framebuffer_texture(c);

        if (error) {
            mw_ctx_set_error(c, error);
            return MW_STATUS_FAILED;
        }
    }

    if (!attached && mw_card_texels_candidate(t)) {
        /* One rectangle is kept behind: an earlier one the new pixels do not
         * cover is brought up to date first. */
        if (t->card_w &&
            (xoffset > t->card_x || yoffset > t->card_y ||
             xoffset + width < (uint32_t)t->card_x + t->card_w ||
             yoffset + height < (uint32_t)t->card_y + t->card_h))
            (void)mw_texmgr_find(&c->texmgr, name);
        if (minigl_raster_card_texels(name, (uint16_t)xoffset, (uint16_t)yoffset,
                                      (uint16_t)width, (uint16_t)height, source, pitch)) {
            t->card_x = (uint16_t)xoffset;
            t->card_y = (uint16_t)yoffset;
            t->card_w = (uint16_t)width;
            t->card_h = (uint16_t)height;
            return MW_STATUS_OK;
        }
    }
    t = mw_texmgr_find(&c->texmgr, name);
    uint64_t master_began = mwts_begin();
    if (!mw_texmgr_sub_rgb565(&c->texmgr, t, xoffset, yoffset, width, height, source, pitch,
                              &update)) {
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
        return MW_STATUS_FAILED;
    }
    mwts_end(MWTS_MASTER, master_began);
    if (attached)
        mw_load_framebuffer_texture(&c->framebuffer, t, xoffset, yoffset, width, height);
    if (!mw_publish_subimage(c, t, MINIGL_RASTER_FACE_2D, 0U, xoffset, yoffset, width, height,
                             &update)) {
        t->stale = 1U;
        mw_ctx_set_error(c, MW_GL_INVALID_OPERATION);
        return MW_STATUS_FAILED;
    }
    return MW_STATUS_OK;
}

/* Every request that touches the context's targets or textures goes through
 * the single global rasterizer. With several live contexts that may currently
 * hold another context's buffers and format, so activate this one first, as
 * mw_host_submit does. */
static int mw_ctx_begin_request(mw_ctx *c)
{
#if MW_LAZY_TARGET
    if (!mw_ctx_ensure_target(c))
        return 0;
#endif
    mw_context_select_allocation_owner(c);
    if (!mw_ctx_bind_buffers(c))
        return 0;
    mw_ctx_sync_to_raster(c);
    return 1;
}

uint32_t mw_host_texture_span(mw_ctx *c, const uint8_t *request, uint32_t bytes,
                              const uint8_t *span, uint32_t span_bytes)
{
    if (!c || !request || bytes < 4U || mw_be32(request) != MW_TEXTURE_SPAN)
        return MW_STATUS_INVALID;
    uint64_t bind_began = mwts_begin();
    if (!mw_ctx_begin_request(c))
        return MW_STATUS_FAILED;
    mwts_end(MWTS_BIND, bind_began);
    return mw_texture_span(c, request, bytes, span, span_bytes);
}

uint32_t mw_host_request(mw_ctx *c, const uint8_t *request, uint32_t bytes,
                         uint8_t *reply, uint32_t reply_capacity, uint32_t *reply_bytes)
{
    uint32_t id;

    if (!c || !request || bytes < 4)
        return MW_STATUS_INVALID;

    id = mw_be32(request);

    if (id == MW_PLUGIN_VERSION) {
        static const char version[] = "zz9000-minigl-v29-v9+" ZZM_MINIGL_BUILD_ID;
        size_t len = strlen(version) + 1;
        if (len > MW_PLUGIN_VERSION_BYTES)
            len = MW_PLUGIN_VERSION_BYTES;
        if (reply_capacity < len)
            return MW_STATUS_CAPACITY;
        if (!reply)
            return MW_STATUS_INVALID;
        memcpy(reply, version, len);
        reply[len - 1] = 0;
        if (reply_bytes)
            *reply_bytes = (uint32_t)len;
        return MW_STATUS_OK;
    }

    /* This decoder always grants these features, and MW_FEATURE_CARD_TEXTURE
     * when it has a card memory limit to check a source span against. RasterIX
     * hands draws it cannot render to the CPU. The request is the id alone. */
    if (id == MW_FEATURES) {
        uint32_t features = (uint32_t)(MW_FEATURE_GL13 | MW_FEATURE_CLIP_PLANES |
                                       MW_FEATURE_STENCIL | MW_FEATURE_LOGIC_OP |
                                       MW_FEATURE_STIPPLE | MW_FEATURE_ACCUM |
                                       MW_FEATURE_TEXTURE_3D | MW_FEATURE_DRAW_IMAGE |
                                       MW_FEATURE_PALETTED | MW_FEATURE_BORDER_COLOR |
                                       MW_FEATURE_VERTEX_BLEND | MW_FEATURE_FRAMEBUFFER |
                                       MW_FEATURE_RGB_RENDERBUFFER);

        if (bytes != 4U)
            return MW_STATUS_INVALID;
        if (reply_capacity < MW_FEATURES_REPLY_BYTES)
            return MW_STATUS_CAPACITY;
        if (!reply)
            return MW_STATUS_INVALID;
        if (g_present_vram_limit_arm)
            features |= MW_FEATURE_CARD_TEXTURE;
        mw_put_be32(reply, features);
        mw_put_be32(reply + 4, (uint32_t)MW_GL13_MAX_UNITS);
        mw_put_be32(reply + 8, (uint32_t)MW_GL13_MAX_CUBE_SIZE);
        mw_put_bef(reply + 12, MW_GL13_MAX_ANISOTROPY);
        mw_put_bef(reply + 16, MW_GL13_MAX_LOD_BIAS);
        if (reply_bytes)
            *reply_bytes = (uint32_t)MW_FEATURES_REPLY_BYTES;
        return MW_STATUS_OK;
    }

    if (id == MW_LIMITS) {
        if (bytes != 4U)
            return MW_STATUS_INVALID;
        if (reply_capacity < MW_LIMITS_REPLY_BYTES)
            return MW_STATUS_CAPACITY;
        if (!reply)
            return MW_STATUS_INVALID;
        mw_put_be32(reply, (uint32_t)MW_LIMIT_STENCIL_BITS);
        mw_put_be32(reply + 4, (uint32_t)MW_LIMIT_CLIP_PLANES);
        mw_put_be32(reply + 8, (uint32_t)MW_LIMIT_MAX_3D_SIZE);
        mw_put_be32(reply + 12, (uint32_t)MW_LIMIT_ACCUM_BITS);
        if (reply_bytes)
            *reply_bytes = (uint32_t)MW_LIMITS_REPLY_BYTES;
        return MW_STATUS_OK;
    }

    /* MW_TEXTURE_SPAN is not served here: its source is a span of card memory
     * that only the operation carrying one has checked (mw_host_texture_span). */
    if (!mw_ctx_begin_request(c))
        return MW_STATUS_FAILED;

    /* These read or write a bitmap directly, perhaps the one on display. */
    if (id == MW_BLIT || id == MW_CAPTURE)
        minigl_platform_flip_settle((uint32_t)(uintptr_t)reply, reply_capacity);

    if (id == MW_BLIT) {
        uint32_t status = mw_blit(c, request, bytes, reply, reply_capacity,
                                  c->state.target.latest, NULL, NULL, 0);
        if (status == MW_STATUS_OK && reply_bytes)
            *reply_bytes = reply_capacity;
        return status;
    }

    if (id == MW_CAPTURE) {
        uint32_t *offscreen;
        uint32_t status;

        if (!mw_ctx_enter_window(c, &offscreen))
            return MW_STATUS_FAILED;
        status = mw_capture(c, request, bytes, reply, reply_capacity);
        if (!mw_ctx_leave_window(c, offscreen))
            return MW_STATUS_FAILED;
        if (status == MW_STATUS_OK && reply_bytes)
            *reply_bytes = 0;
        return status;
    }

    if (id == MW_READ_PIXELS) {
        if (minigl_profile_enabled())
            ++c->diag_framebuffer_readbacks;
        uint32_t format, w, h;
        int32_t x, y;
        uint64_t req_bytes;
        const uint32_t *color_buffer = NULL;
        const uint8_t *depth, *stencil;
        uint32_t row, tw = mw_target_width(c), th = mw_target_height(c);
        unsigned depth_bytes;

        if (bytes != 24)
            return MW_STATUS_INVALID;

        format = mw_be32(request + 4);
        x = (int32_t)mw_be32(request + 8);
        y = (int32_t)mw_be32(request + 12);
        w = mw_be32(request + 16);
        h = mw_be32(request + 20);

        if ((format != 0x1908 && format != 0x1902 && format != MW_GL_STENCIL_INDEX) ||
            w > MW_MAX_DIMENSION || h > MW_MAX_DIMENSION)
            return MW_STATUS_INVALID;

        req_bytes = (uint64_t)w * h * 4;
        if (reply_capacity < req_bytes)
            return MW_STATUS_CAPACITY;
        if (req_bytes && !reply)
            return MW_STATUS_INVALID;
        if (!req_bytes) {
            if (reply_bytes) *reply_bytes = 0;
            return MW_STATUS_OK;
        }

        if (c->framebuffer.color) {
            color_buffer = c->framebuffer.color;
            depth = c->framebuffer.depth ? c->framebuffer.depth->data : NULL;
            stencil = NULL;
        } else {
            mw_sync_active_format(c);
            if (format == MW_GL_STENCIL_INDEX ? !mw_ctx_alloc_cpu_stencil(c) :
                !(format == 0x1908 ? mw_finish_color_read(c) : minigl_raster_finish()))
                return MW_STATUS_FAILED;

            /* GL_FRONT refers to the last presented frame even when there
             * is only one window colour buffer. */
            if (format == 0x1908 && c->state.read_buffer != 0U) {
                uint32_t read_idx = (c->state.read_buffer == 0x404 || c->state.read_buffer == 0x400) ?
                    c->state.target.front : c->state.target.back;
                if (!mw_buffer_cpu_visible(c, read_idx))
                    return MW_STATUS_FAILED;
                color_buffer = c->color_buffers[read_idx];
            }
            depth = c->depth_buffer;
            stencil = c->cpu_stencil;
        }
        depth_bytes = minigl_raster_depth_bits() / 8U;

        /* GL glReadPixels produces bottom-row-first reply */
        for (row = 0; row < h; ++row) {
            int64_t gl_row = (int64_t)y + row;
            int64_t rast_row = (int64_t)th - 1 - gl_row;
            uint8_t *dst_row = reply + (size_t)row * w * 4;
            uint32_t col;

            for (col = 0; col < w; ++col) {
                int64_t gl_col = (int64_t)x + col;
                if (rast_row >= 0 && rast_row < th && gl_col >= 0 && gl_col < tw) {
                    size_t pixel = (size_t)rast_row * tw + (size_t)gl_col;
                    if (format == 0x1908) { /* GL_RGBA */
                        if (color_buffer) {
                            uint32_t pix = color_buffer[pixel];
                            dst_row[col * 4]     = (uint8_t)(pix >> 24);
                            dst_row[col * 4 + 1] = (uint8_t)(pix >> 16);
                            dst_row[col * 4 + 2] = (uint8_t)(pix >> 8);
                            dst_row[col * 4 + 3] = (uint8_t)pix;
                        } else {
                            memset(dst_row + col * 4, 0, 4);
                        }
                    } else if (format == MW_GL_STENCIL_INDEX) {
                        mw_put_be32(dst_row + col * 4, stencil ? stencil[pixel] : 0U);
                    } else if (depth) { /* GL_DEPTH_COMPONENT */
                        const uint8_t *dp = depth + pixel * depth_bytes;
                        uint32_t dval = mw_be16(dp);
                        float max = 65535.0f;
                        if (depth_bytes == 3U) {
                            dval = (dval << 8U) | dp[2];
                            max = 16777215.0f;
                        }
                        mw_put_bef(dst_row + col * 4, (float)dval / max);
                    } else {
                        mw_put_be32(dst_row + col * 4, 0U);
                    }
                } else {
                    memset(dst_row + col * 4, 0, 4);
                }
            }
        }

        if (reply_bytes)
            *reply_bytes = (uint32_t)req_bytes;
        return MW_STATUS_OK;
    }

    return MW_STATUS_INVALID;
}

uint32_t mw_host_readback_latest_rows(mw_ctx *c, uint8_t *out,
                                      uint32_t capacity, uint32_t first_row,
                                      uint32_t row_count)
{
    uint64_t req_bytes;
    const uint32_t *color_buffer;
    uint32_t y, x;

    if (!c || !out)
        return MW_STATUS_UNAVAILABLE;
    if (first_row > c->height || row_count > c->height - first_row)
        return MW_STATUS_INVALID;
    req_bytes = (uint64_t)c->width * row_count * 4U;
    if (capacity < req_bytes)
        return MW_STATUS_CAPACITY;

#if MW_LAZY_TARGET
    if (!mw_ctx_ensure_target(c))
        return MW_STATUS_FAILED;
#endif
    if (!mw_ctx_bind_buffers(c))
        return MW_STATUS_FAILED;
    mw_ctx_sync_to_raster(c);
    mw_sync_active_format(c);
    if (!mw_finish_color_read(c))
        return MW_STATUS_FAILED;
    if (!mw_buffer_cpu_visible(c, c->state.target.latest))
        return MW_STATUS_FAILED;
    color_buffer = c->color_buffers[c->state.target.latest];
    for (y = 0; y < row_count; ++y) {
        const uint32_t *src_row =
            color_buffer + (size_t)(first_row + y) * c->width;
        uint8_t *dst_row = out + (size_t)y * c->width * 4U;
        for (x = 0; x < c->width; ++x) {
            uint32_t pix = src_row[x];
            dst_row[x * 4U]     = (uint8_t)(pix >> 24);
            dst_row[x * 4U + 1U] = (uint8_t)(pix >> 16);
            dst_row[x * 4U + 2U] = (uint8_t)(pix >> 8);
            dst_row[x * 4U + 3U] = (uint8_t)pix;
        }
    }
    return MW_STATUS_OK;
}

uint32_t mw_host_readback_rgba8(mw_ctx *c, uint8_t *out, uint32_t capacity)
{
    if (!c)
        return MW_STATUS_UNAVAILABLE;
    return mw_host_readback_latest_rows(c, out, capacity, 0U, c->height);
}
