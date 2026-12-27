#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "aar/app.h"
#include "card_pool.h"
#include "sdk_compression.h"
#include "sdk_palette.h"
#include "surface_allocator.h"
#include "memorymap.h"
#include "xil_cache_l.h"
#include "zzm_format.h"
#include "zzm_runtime.h"
#include "zzapp_kernel.h"

static int failures;
static uint64_t now_us;
static uint32_t cache_clean_calls;
static uint32_t cache_invalidate_calls;
static uint32_t cache_instruction_calls;
static uint32_t app_in_api;
static uint32_t flip_calls;
static uint64_t tracked_flip, tracked_finish;
static uint32_t tracked_reason;
static zzapp_kernel_t app_kernel;
static int app_thread;
static uint32_t service_pid;
static uint32_t log_lines;

#define CHECK(expr) do { \
    if (!(expr)) { \
        ++failures; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
    } \
} while (0)

static int trap_held_lock;
static int held_lock_taken;
int smp_cpu_id(void) { return 0; }
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t state) { (void)state; }
void smp_raw_spin_lock(volatile uint32_t *word)
{
    if (trap_held_lock && *word) {
        held_lock_taken = 1;
        return;
    }
    *word = 1U;
}
int smp_raw_spin_try_lock(volatile uint32_t *word)
{
    if (*word)
        return 0;
    *word = 1U;
    return 1;
}
void smp_raw_spin_unlock(volatile uint32_t *word) { *word = 0U; }

void XTime_GetTime(uint64_t *time) { *time = now_us; }
static struct { uint32_t address, length; unsigned calls; } flushed, l1_flushed;
void Xil_DCacheFlushRange(uint32_t address, uint32_t length)
{
    ++cache_clean_calls;
    flushed.address = address;
    flushed.length = length;
    ++flushed.calls;
}
void Xil_L1DCacheFlushRange(INTPTR address, u32 length)
{
    l1_flushed.address = (uint32_t)address;
    l1_flushed.length = length;
    ++l1_flushed.calls;
}
void Xil_DCacheInvalidateRange(uint32_t address, uint32_t length)
{
    (void)address;
    (void)length;
    ++cache_invalidate_calls;
}
void Xil_ICacheInvalidateRange(uint32_t address, uint32_t length)
{
    (void)address;
    (void)length;
    ++cache_instruction_calls;
}

int zzm_test_printf(const char *format, ...)
{
    va_list ap;
    /* C23 va_start ignores its second argument, so GCC 15 sees format unused. */
    (void)format;
    va_start(ap, format);
    va_end(ap);
    ++log_lines;
    return 0;
}

void zzapp_api_enter(void) { ++app_in_api; }
void zzapp_api_leave(void) { if (app_in_api) --app_in_api; }
uint32_t zzapp_current_generation(void) { return 7U; }
zzapp_kernel_t *zzapp_runtime_kernel(void) { return &app_kernel; }
int zzapp_kernel_current_thread(void) { return app_thread; }
uint32_t zzapp_services_current_pid(void) { return service_pid; }
int zzapp_services_select_pid(uint32_t pid)
{
    service_pid = pid;
    return pid != ZZAPP_PID_NONE;
}
int zzapp_display_bound(uint32_t *width, uint32_t *height, uint32_t *pitch,
                        uint32_t *format, uint32_t *card_front,
                        uint32_t *card_back)
{
    if (width) *width = 320U;
    if (height) *height = 200U;
    if (pitch) *pitch = 640U;
    if (format) *format = 1U;
    if (card_front) *card_front = 0x200000U;
    if (card_back) *card_back = 0x210000U;
    return 0;
}
int zzapp_display_layout(uint32_t *layout)
{
    if (layout)
        *layout = 5U;
    return 0;
}

int zzapp_svc_display_flip(uint32_t surface_id)
{
    (void)surface_id;
    ++flip_calls;
    return 0;
}
int zzapp_svc_display_flip_async(uint32_t surface_id)
{
    return zzapp_svc_display_flip(surface_id);
}
int zzapp_display_flip_tracked(uint32_t surface_id, uint64_t frame_id)
{
    CHECK(surface_id == 1u);
    tracked_flip = frame_id;
    return AAR_OK;
}

void zzapp_display_finish_tracked(uint64_t frame_id, uint32_t reason)
{
    tracked_finish = frame_id;
    tracked_reason = reason;
}

int zzapp_display_flip_idle(void) { return 1; }
int zzapp_display_wait_flip_idle(void) { return 0; }
int sdk_aperture_runtime_is_zorro3(void) { return 1; }

int zzm_registry_register_ops(uint32_t module_id, const void *ops, uint32_t size)
{ (void)module_id; (void)ops; (void)size; return 1; }
int zzm_registry_register_service(uint32_t module_id, uint32_t id,
                                  uint32_t version, const void *interface,
                                  uint32_t size)
{ (void)module_id; (void)id; (void)version; (void)interface; (void)size; return 1; }
void zzm_loader_mark_faulted(uint32_t module_id, const char *reason)
{ (void)module_id; (void)reason; }

static void reset_resources(void)
{
    card_pool_init(&card_pool);
    CHECK(card_pool_add_range(&card_pool, 0x10000000U, 0x14000000U, 0) == 0);
    card_pool_open_range(&card_pool, 0U);
    surface_allocator_init(0x08100000U, 0x00100000U);
    sdk_palette_reset();
    now_us = 0U;
    cache_clean_calls = 0U;
    cache_invalidate_calls = 0U;
    cache_instruction_calls = 0U;
    app_in_api = 0U;
    flip_calls = 0U;
    tracked_flip = 0;
    tracked_finish = 0;
    tracked_reason = 0;
    app_kernel.gl_owner = 1;
    app_kernel.gl_generation = 7U;
    app_thread = -1;
    service_pid = ZZAPP_PID_NONE;
    log_lines = 0U;
}

static void test_typed_owner_quota_and_reclaim(void)
{
    const zzm_services_t *services = zzm_runtime_services_v3();
    CHECK(services->abi_version == ZZM_V3_ABI_MAJOR);
    const zzm_reclaim_service_t *reclaim;
    const zzm_memory_service_t *memory;
    const zzm_cache_service_t *cache;
    uint32_t context;
    uint32_t rix;
    uint32_t address;

    reset_resources();
    reclaim = services->get_service(ZZM_SERVICE_RECLAIM, ZZM_SERVICE_RECLAIM_V3);
    memory = services->get_service(ZZM_SERVICE_MEMORY, ZZM_SERVICE_MEMORY_V3);
    cache = services->get_service(ZZM_SERVICE_CACHE, ZZM_SERVICE_CACHE_V3);
    CHECK(reclaim != 0 && memory != 0 && cache != 0);
    CHECK(reclaim->create_owner(4U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                                0U, CARD_POOL_PAGE_BYTES, &context));
    address = memory->alloc_ex(context, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                               CARD_POOL_PAGE_BYTES, CARD_POOL_PAGE_BYTES,
                               64U, ZZM_MEMORY_ATTR_NONE);
    CHECK(address != 0U);
    CHECK(memory->alloc_ex(context, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                           CARD_POOL_PAGE_BYTES, 1U, 64U,
                           ZZM_MEMORY_ATTR_NONE) == 0U);
    CHECK(cache->dcache_clean_owned(context, address + 32U, 64U));
    CHECK(cache_clean_calls == 1U);
    CHECK(!cache->dcache_invalidate_owned(context, address + CARD_POOL_PAGE_BYTES,
                                          1U));
    CHECK(reclaim->create_owner(4U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_RIX,
                                context, CARD_POOL_PAGE_BYTES, &rix));
    CHECK(memory->alloc_ex(rix, ZZM_RUNTIME_OWNER_CLASS_MINIGL_RIX,
                           CARD_POOL_PAGE_BYTES, 1U, 64U,
                           ZZM_MEMORY_ATTR_NONE) != 0U);
    CHECK(reclaim->force_reclaim(context) >= CARD_POOL_PAGE_BYTES * 2U);
    CHECK(card_pool.block_count == 0U);
}

/* MiniGL invalidates a fence in a context-owned command buffer while its
 * allocation context names another owner of the same module (RasterIX,
 * module or app owner).  That must reach the cache; another module must
 * still be refused. */
static void test_owned_ops_cover_the_whole_module(void)
{
    const zzm_services_t *services = zzm_runtime_services_v3();
    const zzm_reclaim_service_t *reclaim;
    const zzm_memory_service_t *memory;
    const zzm_cache_service_t *cache;
    uint32_t context;
    uint32_t rix;
    uint32_t other;
    uint32_t address;

    reset_resources();
    reclaim = services->get_service(ZZM_SERVICE_RECLAIM, ZZM_SERVICE_RECLAIM_V3);
    memory = services->get_service(ZZM_SERVICE_MEMORY, ZZM_SERVICE_MEMORY_V3);
    cache = services->get_service(ZZM_SERVICE_CACHE, ZZM_SERVICE_CACHE_V3);
    CHECK(reclaim->create_owner(4U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                                0U, CARD_POOL_PAGE_BYTES, &context));
    CHECK(reclaim->create_owner(4U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_RIX,
                                0U, CARD_POOL_PAGE_BYTES, &rix));
    CHECK(reclaim->create_owner(5U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                                0U, CARD_POOL_PAGE_BYTES, &other));
    address = memory->alloc_ex(context, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                               CARD_POOL_PAGE_BYTES, 256U, 64U,
                               ZZM_MEMORY_ATTR_NONE);
    CHECK(address != 0U);
    CHECK(cache->dcache_invalidate_owned(rix, address, 2U));
    CHECK(cache->dcache_invalidate_owned(
        (11U << 24) | ZZM_MODULE_OWNER(4U), address, 2U));
    CHECK(cache_invalidate_calls == 2U);
    CHECK(!cache->dcache_invalidate_owned(other, address, 2U));
    CHECK(cache_invalidate_calls == 2U);
}

/*
 * Module malloc goes through memory->alloc.  GLQuake makes thousands of
 * small allocations (texture levels, objects); with one 64 KiB card-pool
 * block per call the card's CARD_POOL_MAX_BLOCKS ran out and every later
 * allocation failed.  Small allocations must share chunks, stay disjoint,
 * and give the chunks back.
 */
static void test_small_allocations_share_chunks(void)
{
    const zzm_services_t *services = zzm_runtime_services_v3();
    const zzm_reclaim_service_t *reclaim;
    const zzm_memory_service_t *memory;
    static uint32_t addresses[2000];
    uint32_t context;
    uint32_t i;
    int ok = 1;

    reset_resources();
    /* The allocator writes its block headers into card memory. */
    CHECK(mmap((void *)0x10000000UL, 0x04000000UL, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) ==
          (void *)0x10000000UL);
    reclaim = services->get_service(ZZM_SERVICE_RECLAIM, ZZM_SERVICE_RECLAIM_V3);
    memory = services->get_service(ZZM_SERVICE_MEMORY, ZZM_SERVICE_MEMORY_V3);
    CHECK(reclaim->create_owner(4U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                                0U, 32U << 20, &context));
    for (i = 0U; i < 2000U; ++i) {
        addresses[i] = memory->alloc(context, ZZM_MEMORY_CLASS_MINIGL_CONTEXT,
                                     32U << 20, 100U + (i % 7U) * 300U, 8U);
        if (!addresses[i]) {
            ok = 0;
            break;
        }
        memset((void *)(uintptr_t)addresses[i], (int)(i & 0xffU),
               100U + (i % 7U) * 300U);
    }
    CHECK(ok);
    CHECK(card_pool.block_count < 16U);
    for (i = 0U; ok && i < 2000U; ++i) {
        const uint8_t *bytes = (const uint8_t *)(uintptr_t)addresses[i];
        uint32_t n;

        CHECK((addresses[i] & 63U) == 0U);
        for (n = 0U; n < 100U + (i % 7U) * 300U; ++n)
            if (bytes[n] != (uint8_t)(i & 0xffU)) {
                CHECK(!"allocations overlap");
                ok = 0;
                break;
            }
    }
    for (i = 0U; ok && i < 2000U; i += 2U)
        CHECK(memory->free(addresses[i], context));
    for (i = 1U; ok && i < 2000U; i += 2U)
        CHECK(memory->free(addresses[i], context));
    CHECK(card_pool.block_count == 0U);
    /* Closing an owner must not leave chunk records that a new owner hits. */
    CHECK(memory->alloc(context, ZZM_MEMORY_CLASS_MINIGL_CONTEXT, 32U << 20,
                        64U, 8U) != 0U);
    CHECK(reclaim->close_owner(context) != 0U);
    CHECK(card_pool.block_count == 0U);
}

static int app_present_for_owner(void)
{
    CHECK(service_pid == 1U);
    return 1;
}

static void test_host_window_palette_and_app_guard(void)
{
    const zzm_services_t *services = zzm_runtime_services_v3();
    const zzm_reclaim_service_t *reclaim;
    const zzm_host_window_service_t *window;
    const zzm_palette_service_t *palette;
    const zzm_app_gl_host_service_t *app_host;
    zzm_host_window_t allocation;
    uint32_t owner;
    uint32_t snapshot[256];
    uint32_t generation;

    reset_resources();
    reclaim = services->get_service(ZZM_SERVICE_RECLAIM, ZZM_SERVICE_RECLAIM_V3);
    window = services->get_service(ZZM_SERVICE_HOST_WINDOW, ZZM_SERVICE_HOST_WINDOW_V3);
    palette = services->get_service(ZZM_SERVICE_PALETTE, ZZM_SERVICE_PALETTE_V3);
    app_host = services->get_service(ZZM_SERVICE_APP_GL_HOST,
                                     ZZM_SERVICE_APP_GL_HOST_V4_2);
    CHECK(reclaim->create_owner(4U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_TRANSPORT,
                                0U, CARD_POOL_PAGE_BYTES, &owner));
    CHECK(window->alloc(owner, 0x91000U, 4096U, &allocation));
    CHECK((allocation.attributes & (ZZM_MEMORY_ATTR_HOST_VISIBLE |
                                    ZZM_MEMORY_ATTR_NONCACHEABLE)) ==
          (ZZM_MEMORY_ATTR_HOST_VISIBLE | ZZM_MEMORY_ATTR_NONCACHEABLE));
    CHECK(allocation.board_offset == allocation.arm_address - ADDR_ADJ);
    CHECK(window->free(owner, allocation.arm_address, allocation.generation));

    sdk_palette_set(3U, 0x00112233U);
    CHECK(palette->snapshot(snapshot, &generation));
    CHECK((generation & 1U) == 0U && snapshot[3] == 0x00112233U);
    CHECK(palette->lookup(3U) == snapshot[3]);

    app_host->api_enter();
    CHECK(app_in_api == 1U);
    app_host->api_leave();
    CHECK(app_in_api == 0U);
    CHECK(app_host->flip_bound(6U) != 0);
    CHECK(app_host->flip_bound(7U) == 0 && flip_calls == 1U);
    CHECK(app_host->flip_bound_tracked(6U, 0x300000017ULL) == AAR_E_INVAL);
    CHECK(tracked_flip == 0U);
    CHECK(app_host->flip_bound_tracked(7U, 0x300000018ULL) == AAR_OK);
    CHECK(tracked_flip == 0x300000018ULL);
    app_host->finish_tracked(6U, 0x300000017ULL, AAR_PRESENT_REASON_CANCELLED);
    CHECK(tracked_finish == 0U);
    app_host->finish_tracked(7U, 0x300000018ULL, AAR_PRESENT_REASON_BACKEND);
    CHECK(tracked_finish == 0x300000018ULL && tracked_reason == AAR_PRESENT_REASON_BACKEND);
    CHECK(app_host->poll_present(6U, app_present_for_owner) == 0);
    app_thread = 2;
    CHECK(app_host->poll_present(7U, app_present_for_owner) == 0);
    app_thread = -1;
    service_pid = 2U;
    CHECK(app_host->poll_present(7U, app_present_for_owner) == 1);
    CHECK(service_pid == 2U);
}

static void test_log_rate_limit(void)
{
    const zzm_services_t *services = zzm_runtime_services_v3();
    const zzm_core_service_t *core;
    uint32_t i;

    reset_resources();
    core = services->get_service(ZZM_SERVICE_CORE, ZZM_SERVICE_CORE_V3);
    for (i = 0U; i < 40U; ++i)
        core->log_limited(4U, 0U, "noisy");
    CHECK(log_lines == 32U);
    now_us = 1000000U;
    core->log_limited(4U, 0U, "next");
    /* the "suppressed 8 logs" summary, then the new line */
    CHECK(log_lines == 34U);
}

static void test_quarantined_owner_survives_module_reclaim(void)
{
    const zzm_services_t *services = zzm_runtime_services_v3();
    const zzm_reclaim_service_t *reclaim;
    const zzm_memory_service_t *memory;
    uint32_t owner;
    uint32_t address;

    reset_resources();
    reclaim = services->get_service(ZZM_SERVICE_RECLAIM, ZZM_SERVICE_RECLAIM_V3);
    memory = services->get_service(ZZM_SERVICE_MEMORY, ZZM_SERVICE_MEMORY_V3);
    CHECK(reclaim->create_owner(4U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_APP_CONTEXT,
                                0U, CARD_POOL_PAGE_BYTES, &owner));
    address = memory->alloc_ex(owner, ZZM_RUNTIME_OWNER_CLASS_MINIGL_APP_CONTEXT,
                               CARD_POOL_PAGE_BYTES, CARD_POOL_PAGE_BYTES,
                               64U, ZZM_MEMORY_ATTR_NONE);
    CHECK(address != 0U);
    zzm_runtime_quarantine_owner(owner);
    CHECK(reclaim->force_reclaim(owner) == 0U);
    CHECK(card_pool.block_count == 1U);
    CHECK(zzm_runtime_release_module(4U) == 0U);
    CHECK(card_pool.block_count == 1U);
}

static void test_app_decoder_owners_survive_minigl_unload(void)
{
    uint32_t app_owner;
    uint32_t module_owner;
    uint32_t app_block;
    uint32_t module_block;
    uint32_t serial;
    int namespace_ok = 1;

    reset_resources();
    /* Every admission serial, 1 to 0xffffff, maps into the app range. */
    for (serial = 1U; serial <= 0x00ffffffU; ++serial) {
        app_owner = sdk_compression_app_owner_bits(serial);
        if (CARD_POOL_OWNER_CLASS(app_owner) != CARD_POOL_CLASS_MEDIA ||
            (app_owner & ZZM_MODULE_OWNER_TAG) != 0U ||
            (app_owner & 0x00ffffffU) < SDK_MEDIA_APP_INSTANCE_BASE ||
            (app_owner & 0x00ffffffU) >= SDK_MEDIA_APP_INSTANCE_LIMIT ||
            app_owner == SDK_DECODE_POOL_OWNER)
            namespace_ok = 0;
    }
    CHECK(namespace_ok);

    app_owner = sdk_compression_app_owner_bits(1U);
    module_owner = CARD_POOL_OWNER(CARD_POOL_CLASS_MEDIA,
                                   ZZM_MODULE_OWNER(ZZM_MODULE_MINIGL));
    app_block = card_pool_alloc(&card_pool, CARD_POOL_PAGE_BYTES, app_owner);
    module_block = card_pool_alloc(&card_pool, CARD_POOL_PAGE_BYTES,
                                   module_owner);
    CHECK(app_block != 0U && module_block != 0U);
    CHECK(zzm_runtime_release_module(ZZM_MODULE_MINIGL) ==
          CARD_POOL_PAGE_BYTES);
    CHECK(card_pool.block_count == 1U);
    CHECK(card_pool.blocks[0].addr == app_block);
    CHECK(card_pool.blocks[0].owner == app_owner);
}

static void test_cold_restart_rescans_new_minigl_owners(void)
{
    const zzm_services_t *services = zzm_runtime_services_v3();
    const zzm_reclaim_service_t *reclaim;
    const zzm_memory_service_t *memory;
    uint32_t first;
    uint32_t second;

    reset_resources();
    reclaim = services->get_service(ZZM_SERVICE_RECLAIM, ZZM_SERVICE_RECLAIM_V3);
    memory = services->get_service(ZZM_SERVICE_MEMORY, ZZM_SERVICE_MEMORY_V3);
    CHECK(reclaim->create_owner(4U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                                0U, CARD_POOL_PAGE_BYTES, &first));
    CHECK(memory->alloc_ex(first, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                           CARD_POOL_PAGE_BYTES, CARD_POOL_PAGE_BYTES,
                           64U, ZZM_MEMORY_ATTR_NONE) != 0U);
    zzm_runtime_quarantine_module(4U);
    CHECK(reclaim->force_reclaim(first) == 0U);
    CHECK(reclaim->create_owner(4U, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                                0U, CARD_POOL_PAGE_BYTES, &second));
    CHECK(memory->alloc_ex(second, ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT,
                           CARD_POOL_PAGE_BYTES, CARD_POOL_PAGE_BYTES,
                           64U, ZZM_MEMORY_ATTR_NONE) != 0U);
    zzm_runtime_quarantine_module(4U);
    CHECK(reclaim->force_reclaim(second) == 0U);
    CHECK(card_pool.block_count == 2U);
}

void zzm_runtime_test_orphan_heap_lock(void);

static void test_orphaned_heap_lock_does_not_deadlock(void)
{
    reset_resources();
    zzm_runtime_test_orphan_heap_lock();
    zzm_runtime_reset_heap_lock();
    trap_held_lock = 1;
    held_lock_taken = 0;
    (void)zzm_runtime_release_module(1U);
    trap_held_lock = 0;
    CHECK(!held_lock_taken);
}


/* The ring window through the real module memory/cache services: the attribute is granted only for the
 * MiniGL context classes and only from the dedicated window; ranges of 128 bytes or more inside it take the
 * outer-NC clean, everything else (the 2-byte fence, other memory) the legacy path. */
extern unsigned zzm_runtime_test_ring_cleans;
extern unsigned zzm_runtime_test_ring_receipts;
extern uint32_t zzm_runtime_test_receipt_owner;
extern uint32_t zzm_runtime_test_receipt_address;
extern uint32_t zzm_runtime_test_receipt_bytes;
extern uint32_t zzm_runtime_test_receipt_count;
extern unsigned zzm_runtime_test_ring_refusals;
extern uint32_t zzm_runtime_test_ring_address;
extern uint32_t zzm_runtime_test_ring_length;

static void test_ring_window_service(void)
{
    const zzm_services_t *services = zzm_runtime_services_v3();
    const zzm_memory_service_t *memory;
    const zzm_cache_service_t *cache;
    const uint32_t owner = ZZM_MODULE_OWNER(4U);
    const uint32_t card_owner = CARD_POOL_OWNER(CARD_POOL_CLASS_MINIGL_CONTEXT, owner);
    const uint32_t quota = 8U * CARD_POOL_PAGE_BYTES;
    uint32_t base = 0U;
    uint32_t ring;
    uint32_t plain;
    int range;

    reset_resources();
    memory = services->get_service(ZZM_SERVICE_MEMORY, ZZM_SERVICE_MEMORY_V3);
    cache = services->get_service(ZZM_SERVICE_CACHE, ZZM_SERVICE_CACHE_V3);
    CHECK(memory != 0 && cache != 0);
    CHECK(memory->size >= offsetof(zzm_memory_service_t, alloc_attr) + sizeof(memory->alloc_attr));
    CHECK(memory->alloc_attr != 0);
    /* no window: the attribute is refused silently (no receipt, no refusal line), plain allocations as before */
    zzm_runtime_test_ring_receipts = 0U;
    zzm_runtime_test_ring_refusals = 0U;
    CHECK(memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT, quota, 2U * CARD_POOL_PAGE_BYTES, 2048U,
                             ZZM_MEMORY_ATTR_DEVICE_READ_RING) == 0U);
    CHECK(zzm_runtime_test_ring_receipts == 0U && zzm_runtime_test_ring_refusals == 0U);
    /* >= 128 KiB: a direct pool block (smaller ones come from the runtime's shared heap chunks) */
    plain = memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT, quota, 2U * CARD_POOL_PAGE_BYTES, 64U,
                               ZZM_MEMORY_ATTR_NONE);
    CHECK(plain != 0U && !card_pool_in_dedicated(&card_pool, plain, 1U));
    CHECK(card_pool.block_count == 1U);

    /* a carved, closed window still refuses; opened, it grants */
    range = card_pool_carve_dedicated(&card_pool, 0x00200000U, &base);
    CHECK(range == 1 && base == 0x14000000U - 0x00200000U);
    CHECK(memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT, quota, 2U * CARD_POOL_PAGE_BYTES, 2048U,
                             ZZM_MEMORY_ATTR_DEVICE_READ_RING) == 0U);
    CHECK(zzm_runtime_test_ring_refusals == 1U && zzm_runtime_test_ring_receipts == 0U);   /* "window not open" */
    /* a closed (unconverted or failed) window gets no outer-NC publish either */
    zzm_runtime_test_ring_cleans = 0U;
    cache_clean_calls = 0U;
    cache->dcache_clean(base + 4096U, 24000U);
    CHECK(zzm_runtime_test_ring_cleans == 0U && cache_clean_calls == 1U);
    card_pool_open_range(&card_pool, (uint32_t)range);
    /* other attributes and other classes are refused */
    CHECK(memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT, quota, CARD_POOL_PAGE_BYTES, 64U,
                             ZZM_MEMORY_ATTR_NONCACHEABLE) == 0U);
    CHECK(memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT, quota, CARD_POOL_PAGE_BYTES, 64U,
                             ZZM_MEMORY_ATTR_DEVICE_READ_RING | ZZM_MEMORY_ATTR_NONCACHEABLE) == 0U);
    CHECK(memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MEDIA, quota, CARD_POOL_PAGE_BYTES, 64U,
                             ZZM_MEMORY_ATTR_DEVICE_READ_RING) == 0U);
    CHECK(memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MINIGL_MODULE, quota, CARD_POOL_PAGE_BYTES, 64U,
                             ZZM_MEMORY_ATTR_DEVICE_READ_RING) == 0U);
    CHECK(card_pool.block_count == 1U);
    CHECK(zzm_runtime_test_ring_receipts == 0U);                                  /* refusals leave no receipt */
    /* quota is the plain allocation's quota */
    CHECK(memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT, quota, quota, 64U,
                             ZZM_MEMORY_ATTR_DEVICE_READ_RING) == 0U);        /* 8 pages + 2 in use */
    CHECK(zzm_runtime_test_ring_refusals == 2U);                                  /* a quota refusal is receipted too */
    CHECK(memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT, 0U, CARD_POOL_PAGE_BYTES, 64U,
                             ZZM_MEMORY_ATTR_DEVICE_READ_RING) == 0U);
    ring = memory->alloc_attr(owner, ZZM_MEMORY_CLASS_MINIGL_CONTEXT, quota, 2U * CARD_POOL_PAGE_BYTES, 2048U,
                              ZZM_MEMORY_ATTR_DEVICE_READ_RING);
    CHECK(ring == base);
    /* the receipt: exact owner, block address and size, and the owner's running count in the window */
    CHECK(zzm_runtime_test_ring_receipts == 1U && zzm_runtime_test_receipt_owner == card_owner);
    CHECK(zzm_runtime_test_receipt_address == ring && zzm_runtime_test_receipt_bytes == 2U * CARD_POOL_PAGE_BYTES);
    CHECK(zzm_runtime_test_receipt_count == 1U);
    CHECK(card_pool_block_owned(&card_pool, ring, 2U * CARD_POOL_PAGE_BYTES, card_owner));
    CHECK(card_pool_in_dedicated(&card_pool, ring, 2U * CARD_POOL_PAGE_BYTES));

    /* publication dispatch (owned and unowned entry points) */
    zzm_runtime_test_ring_cleans = 0U;
    cache_clean_calls = 0U;
    cache->dcache_clean(ring + 2048U, 24000U);
    CHECK(zzm_runtime_test_ring_cleans == 1U && cache_clean_calls == 0U);
    CHECK(zzm_runtime_test_ring_address == ring + 2048U && zzm_runtime_test_ring_length == 24000U);
    cache->dcache_clean(ring + 2048U, 127U);             /* shorter than the threshold: legacy */
    cache->dcache_clean(ring + 2048U, 2U);               /* the fence clear: legacy flush */
    CHECK(zzm_runtime_test_ring_cleans == 1U && cache_clean_calls == 2U);
    cache->dcache_clean(plain, 24000U);                  /* ordinary memory: legacy */
    cache->dcache_clean(base - 64U, 256U);               /* just below the window */
    cache->dcache_clean(base + 0x00200000U - 64U, 256U); /* straddles its end */
    CHECK(zzm_runtime_test_ring_cleans == 1U && cache_clean_calls == 5U);
    CHECK(cache->dcache_clean_owned(card_owner, ring, 128U));
    CHECK(zzm_runtime_test_ring_cleans == 2U && cache_clean_calls == 5U);
    CHECK(!cache->dcache_clean_owned(CARD_POOL_OWNER(CARD_POOL_CLASS_MINIGL_CONTEXT, ZZM_MODULE_OWNER(5U)),
                                     ring, 4096U));         /* another module: refused, nothing published */
    CHECK(zzm_runtime_test_ring_cleans == 2U && cache_clean_calls == 5U);
    CHECK(!cache->dcache_clean_owned(card_owner, ring, 3U * CARD_POOL_PAGE_BYTES));   /* past its block */
    /* the fence invalidate path is the unchanged one */
    cache_invalidate_calls = 0U;
    CHECK(cache->dcache_invalidate_owned(card_owner, ring + 63488U, 2U));
    CHECK(cache_invalidate_calls == 1U);
    /* release returns the window pages; the pool is empty again */
    CHECK(memory->free(ring, owner) == 1);
    CHECK(memory->free(plain, owner) == 1);
    CHECK(card_pool.block_count == 0U);
    CHECK(card_pool_range_free_bytes(&card_pool, (uint32_t)range) == 0x00200000U);
}

/* dcache_flush takes any range of board DDR, owned or not: the MiniGL module
 * reads P96 bitmaps and shared buffers it does not own. */
static void test_flush_of_unowned_memory(void)
{
    static const uint32_t ranges[][2] = {
        { 0x00200000U, 2U },           /* first byte of P96 VRAM */
        { 0x01234560U, 1280U },        /* P96 bitmap */
        { 0x04000000U, 460800U },      /* shared heap */
        { 0x081ffffeU, 2U },           /* last bytes of board DDR */
    };
    static const uint32_t refused[][2] = {
        { 0x001fffffU, 2U }, { 0x08200000U, 2U }, { 0x081ffffeU, 4U },
        { 0x04000000U, 0U }, { 0x04000000U, 0xfffffff0U },
    };
    const zzm_services_t *services = zzm_runtime_services_v3();
    const zzm_cache_service_t *cache =
        services->get_service(ZZM_SERVICE_CACHE, ZZM_SERVICE_CACHE_V3_1);
    unsigned i;

    CHECK(cache);
    CHECK(cache->size >= offsetof(zzm_cache_service_t, dcache_flush) +
                             sizeof(cache->dcache_flush));
    /* A module built before the service grew still gets it. */
    CHECK(services->get_service(ZZM_SERVICE_CACHE, ZZM_SERVICE_CACHE_V3) == cache);
    CHECK(services->get_service(ZZM_SERVICE_CACHE, ZZM_SERVICE_CACHE_V1) == cache);
    for (i = 0U; i < sizeof(ranges) / sizeof(ranges[0]); ++i) {
        flushed.calls = l1_flushed.calls = 0U;
        CHECK(cache->dcache_flush(ranges[i][0], ranges[i][1]) == 1);
        CHECK(flushed.calls == 1U && flushed.address == ranges[i][0] &&
              flushed.length == ranges[i][1]);
        CHECK(l1_flushed.calls == 1U && l1_flushed.address == ranges[i][0] &&
              l1_flushed.length == ranges[i][1]);
    }
    flushed.calls = l1_flushed.calls = 0U;
    for (i = 0U; i < sizeof(refused) / sizeof(refused[0]); ++i)
        CHECK(cache->dcache_flush(refused[i][0], refused[i][1]) == 0);
    CHECK(flushed.calls == 0U && l1_flushed.calls == 0U);
}

int main(void)
{
    test_flush_of_unowned_memory();
    test_typed_owner_quota_and_reclaim();
    test_ring_window_service();
    test_small_allocations_share_chunks();
    test_owned_ops_cover_the_whole_module();
    test_host_window_palette_and_app_guard();
    test_log_rate_limit();
    test_quarantined_owner_survives_module_reclaim();
    test_app_decoder_owners_survive_minigl_unload();
    test_cold_restart_rescans_new_minigl_owners();
    test_orphaned_heap_lock_does_not_deadlock();
    if (failures)
        return 1;
    puts("runtime resource tests passed");
    return 0;
}
