#include <stdio.h>
#include <string.h>
#include <ff.h>
#include "xil_cache.h"
#include "sdk_crypto.h"
#include "sdk_smp_lock.h"
#include "zzm_loader.h"
#include "zzm_manifest.h"
#include "zzm_registry.h"
#ifdef ZZM_LOAD_BENCH
#include "zzm_load_bench.h"
#endif
#include "zzm_runtime.h"
#define ZZM_MODULE_MAX 8U
#define ZZM_MODULE_COUNT ZZM_MODULE_MAX

/* The loader is also linked into its small host verifier.  Keep registry and
 * allocator cleanup optional there; firmware links the strong definitions. */
extern void zzm_registry_unregister_module(uint32_t module_id) __attribute__((weak));
extern int zzm_registry_module_services_ready(uint32_t module_id) __attribute__((weak));
extern const void *zzm_registry_get_service(uint32_t service_id,
                                             uint32_t min_version) __attribute__((weak));
extern int zzm_runtime_quota_available(uint32_t memory_class,
                                       uint32_t quota) __attribute__((weak));
extern uint32_t zzm_runtime_release_module(uint32_t module_id) __attribute__((weak));
extern const zzm_services_t *zzm_runtime_services_v3(void) __attribute__((weak));
extern void zzm_minigl_unregister(void) __attribute__((weak));
extern int zzm_minigl_poll_active(void) __attribute__((weak));
extern void zzm_minigl_on_core1_fault(void) __attribute__((weak));

static zzm_status_t module_status[ZZM_MODULE_MAX];
static zzm_header_t module_header[ZZM_MODULE_MAX];
static zzm_v3_header_t module_v3_header[ZZM_MODULE_MAX];
static uint8_t module_format[ZZM_MODULE_MAX];
static uint8_t module_header_valid[ZZM_MODULE_MAX];
static uint8_t module_dependencies[ZZM_MODULE_MAX][ZZM_V3_MAX_SERVICE_REQUIREMENTS];
static uint8_t module_dependency_count[ZZM_MODULE_MAX];
static uint8_t module_dependencies_held[ZZM_MODULE_MAX];
static uint64_t module_idle_since[ZZM_MODULE_MAX];
/* Bumped by every status change, so any end of a lifetime (unload, fault,
 * failed load, cancel, core-1 restart) changes it. */
static volatile uint32_t module_lifetime[ZZM_MODULE_MAX];
static uint64_t last_poll_ms;
static int (*storage_idle)(void);
static int (*load_dispatch)(uint32_t module_id);
static zzm_v3_capabilities_t v3_capabilities;
enum v1_load_phase {
    V1_LOAD_IDLE = 0,
    V1_LOAD_READ_HASH,
    V1_LOAD_BSS_ZERO,
    V1_LOAD_DCACHE_FLUSH,
    V1_LOAD_ICACHE_INVALIDATE,
    V1_LOAD_INIT,
    V1_LOAD_FAIL_POISON,
    V1_LOAD_FAIL_DCACHE_FLUSH,
    V1_LOAD_FAIL_ICACHE_INVALIDATE,
    V1_LOAD_FAIL_DONE,
};
enum v3_load_phase {
    V3_LOAD_IDLE = 0,
    V3_LOAD_READ_HASH,
    V3_LOAD_BSS_ZERO,
    V3_LOAD_DCACHE_FLUSH,
    V3_LOAD_ICACHE_INVALIDATE,
    V3_LOAD_INIT,
    V3_LOAD_FAIL_POISON,
    V3_LOAD_FAIL_DCACHE_FLUSH,
    V3_LOAD_FAIL_ICACHE_INVALIDATE,
    V3_LOAD_FAIL_DONE,
};

struct v1_load_state {
    FIL file;
    sdk_sha256_context_t sha256;
    uint32_t offset;
    uint32_t failure_reason;
    enum zzm_state failure_state;
    enum v1_load_phase phase;
    uint8_t file_open;
};

struct v3_load_state {
    FIL file;
    sdk_sha256_context_t sha256;
    uint32_t offset;
    uint32_t failure_reason;
    enum zzm_state failure_state;
    enum v3_load_phase phase;
    uint8_t file_open;
};

static struct v1_load_state v1_loads[ZZM_MODULE_MAX];
static struct v3_load_state v3_loads[ZZM_MODULE_MAX];

#ifdef ZZM_LOADER_HOST_TEST
static uint32_t test_work_bytes;
static enum zzm_loader_test_work test_work_kind;

static void note_test_work(enum zzm_loader_test_work kind, uint32_t bytes)
{
    test_work_kind = kind;
    test_work_bytes = bytes;
}

uint32_t zzm_loader_test_work_bytes(void)
{
    return test_work_bytes;
}

enum zzm_loader_test_work zzm_loader_test_work_kind(void)
{
    return test_work_kind;
}
#else
#define note_test_work(...) ((void)0)
#endif


/* Session-begin module callbacks run on core 1 while core 0 services idle
 * unloading.  This lock prevents a callback from observing a reclaimed
 * module image; it is recursive because load/init paths call back into the
 * loader.  Core 1 holds it across every SD-backed load step, and taking it
 * masks local IRQs, so core 0 must never wait for it (see
 * zzm_loader_session_begin_enter). */
static sdk_smp_lock_t session_begin_lock = SDK_SMP_LOCK_INIT;
/* Releases core 0 requested while core 1 held the lock; poll applies them.
 * Only core 0 touches these.  Each count belongs to the module lifetime in
 * deferred_lifetime and is dropped if that lifetime has ended. */
static uint32_t deferred_releases[ZZM_MODULE_MAX];
static uint32_t deferred_lifetime[ZZM_MODULE_MAX];

/* Core-1 loader work (load steps, cancel) may wait: nothing else runs there
 * while it does. */
static void session_lock_owner(void)
{
    sdk_smp_lock_acquire(&session_begin_lock);
}

int zzm_loader_session_begin_enter(void)
{
    if (smp_cpu_id() == 0)
        return sdk_smp_lock_try_acquire(&session_begin_lock);
    sdk_smp_lock_acquire(&session_begin_lock);
    return 1;
}

void zzm_loader_session_begin_unlock(void)
{
    sdk_smp_lock_release(&session_begin_lock);
}

void zzm_loader_reset_session_lock_if_owned(void)
{
    sdk_smp_lock_reset_if_owned(&session_begin_lock);
}

void zzm_loader_reset_session_lock(void)
{
    sdk_smp_lock_reset(&session_begin_lock);
}

static int module_index(uint32_t module_id)
{
    uint32_t i;
    for (i = 0; i < zzm_slot_count; i++)
        if (zzm_slots[i].id == module_id)
            return (int)i;
    return -1;
}

static void status_from_slot(uint32_t index, enum zzm_state state,
                             const zzm_header_t *header, uint32_t reason)
{
    const zzm_slot_t *slot = &zzm_slots[index];
    zzm_status_t *status = &module_status[index];
    uint32_t refs = status->ref_count;

    memset(status, 0, sizeof(*status));
    status->id = slot->id;
    status->load_address = slot->address;
    status->state = state;
    status->reason = reason;
    status->ref_count = refs;
    strncpy(status->name, slot->name, sizeof(status->name) - 1U);
    if (header) {
        status->version = header->module_version;
        status->abi_version = header->module_abi_version;
        status->image_size = header->image_size;
        status->bss_size = header->bss_size;
    }
    module_lifetime[index]++;
}


static void status_from_v3_slot(uint32_t index, enum zzm_state state,
                                const zzm_v3_header_t *header,
                                uint32_t reason)
{
    const zzm_slot_t *slot = &zzm_slots[index];
    zzm_status_t *status = &module_status[index];
    uint32_t refs = status->ref_count;

    memset(status, 0, sizeof(*status));
    status->id = slot->id;
    status->load_address = slot->address;
    status->state = state;
    status->reason = reason;
    status->ref_count = refs;
    strncpy(status->name, slot->name, sizeof(status->name) - 1U);
    if (header) {
        status->version = header->module_version;
        status->abi_version = ((uint32_t)header->abi_major << 16) |
                              header->abi_minor;
        status->image_size = header->image_size;
        status->bss_size = header->bss_size;
    }
    module_lifetime[index]++;
}

static const char *boot_status_reason(enum zzm_state state)
{
    switch (state) {
    case ZZM_STATE_AVAILABLE:
        return "available";
    case ZZM_STATE_MISSING:
        return "absent: file not found";
    case ZZM_STATE_REJECTED_ABI:
        return "incompatible: ABI";
    case ZZM_STATE_REJECTED_CAPABILITY:
        return "incompatible: capability";
    case ZZM_STATE_REJECTED_SERVICE:
        return "incompatible: service";
    case ZZM_STATE_REJECTED_HASH:
        return "incompatible: hash";
    case ZZM_STATE_REJECTED_SLOT:
        return "incompatible: image";
    case ZZM_STATE_LOAD_FAILED:
        return "incompatible: storage";
    default:
        return "incompatible: unknown";
    }
}

static void report_boot_status(const zzm_slot_t *slot, enum zzm_state state,
                               uint32_t version)
{
    printf("[ZZM] %s %s", slot->name, boot_status_reason(state));
    if (state == ZZM_STATE_AVAILABLE)
        printf(" v%lu", (unsigned long)version);
    printf("\n");
}
static int runtime_service_present(uint32_t id, uint32_t version)
{
    const zzm_services_t *services = zzm_runtime_services();
    return services && services->get_service && services->get_service(id, version);
}

static enum zzm_state verify_header_shape(const zzm_header_t *header,
                                          uint32_t file_size)
{
    const zzm_slot_t *slot;
    uint32_t expected_size;
    uint32_t i;

    if (!header || file_size < ZZM_HEADER_SIZE ||
        memcmp(header->magic, ZZM_MAGIC, 4) != 0 ||
        header->header_size != ZZM_HEADER_SIZE ||
        header->format_version != ZZM_FORMAT_VERSION)
        return ZZM_STATE_REJECTED_SLOT;
    if (header->module_abi_version != ZZM_MODULE_ABI_VERSION)
        return ZZM_STATE_REJECTED_ABI;
    if (memchr(header->name, '\0', ZZM_NAME_SIZE) == 0 ||
        header->required_count > ZZM_MAX_SERVICE_REQUIREMENTS ||
        header->provided_count > ZZM_MAX_SERVICE_PROVISIONS ||
        header->load_policy > ZZM_LOAD_BOOT || header->memory_quota == 0U ||
        header->idle_unload_ms == 0U ||
        header->memory_class < ZZM_MEMORY_CLASS_MEDIA ||
        header->memory_class > ZZM_MEMORY_CLASS_GENERAL)
        return ZZM_STATE_REJECTED_SLOT;
    for (i = 0; i < header->required_count; i++) {
        if (!header->required[i].service_id || !header->required[i].min_version)
            return ZZM_STATE_REJECTED_SERVICE;
    }
    for (i = 0; i < header->provided_count; i++) {
        if (!header->provided[i].service_id || !header->provided[i].min_version)
            return ZZM_STATE_REJECTED_SERVICE;
    }
    for (i = 0; i < sizeof(header->reserved); i++) {
        if (header->reserved[i] != 0U)
            return ZZM_STATE_REJECTED_SLOT;
    }
    slot = zzm_manifest_find(header->module_id, header->name);
    if (!slot || header->slot_load_address != slot->address ||
        header->image_size > slot->size ||
        header->bss_size > slot->size - header->image_size ||
        header->init_entry < slot->address ||
        header->init_entry >= slot->address + header->image_size ||
        (header->fini_entry && (header->fini_entry < slot->address ||
                                header->fini_entry >= slot->address + header->image_size)) ||
        header->image_size > UINT32_MAX - ZZM_HEADER_SIZE)
        return ZZM_STATE_REJECTED_SLOT;
    if (header->module_version < slot->min_version)
        return ZZM_STATE_REJECTED_ABI;
    expected_size = ZZM_HEADER_SIZE + header->image_size;
    return file_size == expected_size ? ZZM_STATE_AVAILABLE : ZZM_STATE_REJECTED_SLOT;
}

static enum zzm_state verify_v1_metadata(const zzm_header_t *header,
                                         uint32_t file_size)
{
    enum zzm_state state = verify_header_shape(header, file_size);
    uint32_t i;

    if (state != ZZM_STATE_AVAILABLE)
        return state;
    for (i = 0; i < header->required_count; i++) {
        if (!runtime_service_present(header->required[i].service_id,
                                     header->required[i].min_version) &&
            (!zzm_registry_get_service ||
             !zzm_registry_get_service(header->required[i].service_id,
                                       header->required[i].min_version)))
            return ZZM_STATE_REJECTED_SERVICE;
    }
    return ZZM_STATE_AVAILABLE;
}

enum zzm_state zzm_verify_image(const zzm_header_t *header,
                                const uint8_t *image, uint32_t file_size,
                                zzm_sha256_fn sha256)
{
    uint8_t digest[ZZM_SHA256_SIZE];
    enum zzm_state state = verify_v1_metadata(header, file_size);

    if (state != ZZM_STATE_AVAILABLE)
        return state;
    if (!image || !sha256)
        return ZZM_STATE_REJECTED_SLOT;
    sha256(image, header->image_size, digest);
    return memcmp(digest, header->image_sha256, sizeof(digest)) == 0
               ? ZZM_STATE_LOADED : ZZM_STATE_REJECTED_HASH;
}

static enum zzm_state verify_v3_header_shape(const zzm_v3_header_t *header,
                                             uint32_t file_size,
                                             const zzm_v3_capabilities_t *caps)
{
    const zzm_slot_t *slot;
    const uint32_t known_image_flags = ZZM_IMAGE_NEEDS_CORE1 |
        ZZM_IMAGE_NEEDS_HOST_VISIBLE | ZZM_IMAGE_NEEDS_VFP_NEON |
        ZZM_IMAGE_NEEDS_RASTERIX_EF | ZZM_IMAGE_NEEDS_PL330;
    const uint32_t known_owner_classes = ZZM_OWNER_CLASS_MINIGL_CONTEXT |
        ZZM_OWNER_CLASS_MINIGL_APP_CONTEXT | ZZM_OWNER_CLASS_MINIGL_TRANSPORT |
        ZZM_OWNER_CLASS_MINIGL_RIX;
    uint32_t expected_size;
    uint32_t i;

    if (!header || !caps || file_size < ZZM_V3_HEADER_SIZE ||
        memcmp(header->magic, ZZM_V3_MAGIC, 4) != 0 ||
        header->header_size != ZZM_V3_HEADER_SIZE ||
        header->format_version != ZZM_V3_FORMAT_VERSION)
        return ZZM_STATE_REJECTED_SLOT;
    if (header->abi_major != ZZM_V3_ABI_MAJOR ||
        header->abi_minor > ZZM_V3_ABI_MINOR)
        return ZZM_STATE_REJECTED_ABI;
    if (memchr(header->name, '\0', ZZM_NAME_SIZE) == 0 ||
        header->required_count > ZZM_V3_MAX_SERVICE_REQUIREMENTS ||
        header->provided_count > ZZM_V3_MAX_SERVICE_PROVISIONS ||
        header->load_policy > ZZM_LOAD_BOOT || header->idle_unload_ms == 0U ||
        header->resident_quota == 0U || header->per_context_quota == 0U ||
        header->owner_class_mask == 0U ||
        (header->owner_class_mask & ~known_owner_classes) != 0U ||
        (header->image_flags & ~known_image_flags) != 0U ||
        header->hardware_requirement > ZZM_HARDWARE_RASTERIX_EF_REQUIRED ||
        header->worker_ops_version == 0U)
        return ZZM_STATE_REJECTED_SLOT;
    if (header->hardware_requirement == ZZM_HARDWARE_RASTERIX_EF_REQUIRED ||
        (header->image_flags & ~caps->image_flags) != 0U ||
        header->required_caps.wire_version != caps->wire_version ||
        header->required_caps.transport_descriptor_major !=
            caps->transport_descriptor_major ||
        header->required_caps.host_window_layout_major !=
            caps->host_window_layout_major)
        return ZZM_STATE_REJECTED_CAPABILITY;
    if (header->image_flags & ZZM_IMAGE_NEEDS_RASTERIX_EF) {
        if (header->hardware_requirement == ZZM_HARDWARE_CPU_ONLY ||
            header->required_caps.rasterix_csr_abi_major !=
                caps->rasterix_csr_abi_major ||
            header->required_caps.rasterix_csr_abi_minor >
                caps->rasterix_csr_abi_minor)
            return ZZM_STATE_REJECTED_CAPABILITY;
    }
    for (i = 0; i < header->required_count; i++) {
        if (!header->required[i].service_id || !header->required[i].min_version)
            return ZZM_STATE_REJECTED_SERVICE;
    }
    for (i = 0; i < header->provided_count; i++) {
        if (!header->provided[i].service_id || !header->provided[i].min_version)
            return ZZM_STATE_REJECTED_SERVICE;
    }
    for (i = 0; i < sizeof(header->reserved); i++) {
        if (header->reserved[i] != 0U)
            return ZZM_STATE_REJECTED_SLOT;
    }
    slot = zzm_manifest_find(header->module_id, header->name);
    if (!slot || header->slot_load_address != slot->address ||
        header->image_size > slot->size ||
        header->bss_size > slot->size - header->image_size ||
        header->init_entry < slot->address ||
        header->init_entry >= slot->address + header->image_size ||
        (header->fini_entry && (header->fini_entry < slot->address ||
                                header->fini_entry >= slot->address + header->image_size)) ||
        header->image_size > UINT32_MAX - ZZM_V3_HEADER_SIZE)
        return ZZM_STATE_REJECTED_SLOT;
    expected_size = ZZM_V3_HEADER_SIZE + header->image_size;
    return file_size == expected_size ? ZZM_STATE_AVAILABLE : ZZM_STATE_REJECTED_SLOT;
}
static enum zzm_state verify_v3_metadata(const zzm_v3_header_t *header,
                                         uint32_t file_size,
                                         const zzm_v3_capabilities_t *caps)
{
    enum zzm_state state = verify_v3_header_shape(header, file_size, caps);
    uint32_t i;

    if (state != ZZM_STATE_AVAILABLE)
        return state;
    for (i = 0; i < header->required_count; i++) {
        if (!runtime_service_present(header->required[i].service_id,
                                     header->required[i].min_version) &&
            (!zzm_registry_get_service ||
             !zzm_registry_get_service(header->required[i].service_id,
                                       header->required[i].min_version)))
            return ZZM_STATE_REJECTED_SERVICE;
    }
    return ZZM_STATE_AVAILABLE;
}


enum zzm_state zzm_verify_v3_image(const zzm_v3_header_t *header,
                                   const uint8_t *image, uint32_t file_size,
                                   const zzm_v3_capabilities_t *caps,
                                   zzm_sha256_fn sha256)
{
    uint8_t digest[ZZM_SHA256_SIZE];
    enum zzm_state state = verify_v3_metadata(header, file_size, caps);

    if (state != ZZM_STATE_AVAILABLE)
        return state;
    if (!image || !sha256)
        return ZZM_STATE_REJECTED_SLOT;
    sha256(image, header->image_size, digest);
    return memcmp(digest, header->image_sha256, sizeof(digest)) == 0
               ? ZZM_STATE_LOADED : ZZM_STATE_REJECTED_HASH;
}

void zzm_loader_set_v3_capabilities(const zzm_v3_capabilities_t *caps)
{
    if (caps)
        v3_capabilities = *caps;
    else
        memset(&v3_capabilities, 0, sizeof(v3_capabilities));
}

static int find_provider(uint32_t consumer, uint32_t service_id,
                         uint32_t min_version)
{
    uint32_t i;
    uint32_t j;
    for (i = 0; i < zzm_slot_count; i++) {
        if (i == consumer || !module_header_valid[i] ||
            module_status[i].state != ZZM_STATE_AVAILABLE)
            continue;
        for (j = 0; j < module_header[i].provided_count; j++) {
            if (module_header[i].provided[j].service_id == service_id &&
                module_header[i].provided[j].min_version >= min_version)
                return (int)i;
        }
    }
    return -1;
}

/* Run once after the header-only scan.  Firmware-owned services are already
 * callable; module-provided ones become load-order edges. */
static void resolve_dependencies(void)
{
    uint32_t i;
    uint32_t j;
    for (i = 0; i < zzm_slot_count; i++) {
        module_dependency_count[i] = 0U;
        if (module_status[i].state != ZZM_STATE_AVAILABLE)
            continue;
        if (module_format[i] == ZZM_V3_FORMAT_VERSION) {
            for (j = 0; j < module_v3_header[i].required_count; j++) {
                if (!runtime_service_present(
                        module_v3_header[i].required[j].service_id,
                        module_v3_header[i].required[j].min_version)) {
                    status_from_v3_slot(i, ZZM_STATE_REJECTED_SERVICE,
                                        &module_v3_header[i],
                                        module_v3_header[i].required[j].service_id);
                    break;
                }
            }
            continue;
        }
        for (j = 0; j < module_header[i].required_count; j++) {
            int provider;
            if (runtime_service_present(module_header[i].required[j].service_id,
                                        module_header[i].required[j].min_version))
                continue;
            provider = find_provider(i, module_header[i].required[j].service_id,
                                     module_header[i].required[j].min_version);
            if (provider < 0) {
                status_from_slot(i, ZZM_STATE_REJECTED_SERVICE, &module_header[i],
                                 module_header[i].required[j].service_id);
                break;
            }
            module_dependencies[i][module_dependency_count[i]++] = (uint8_t)provider;
        }
    }
}

static void poison_slot(uint32_t index)
{
    const zzm_header_t *header = &module_header[index];
    uint32_t bytes = header->image_size + header->bss_size;
    uint32_t *word = (uint32_t *)(uintptr_t)header->slot_load_address;
    uint32_t count = bytes / sizeof(*word);
    uint32_t i;

    if (!module_header_valid[index] || bytes == 0U)
        return;
    for (i = 0; i < count; i++)
        word[i] = ZZM_POISON_WORD;
    if (bytes & (sizeof(*word) - 1U))
        memset((uint8_t *)(void *)(word + count), 0xf0, bytes & 3U);
    Xil_DCacheFlushRange(header->slot_load_address, bytes);
    Xil_ICacheInvalidateRange(header->slot_load_address, bytes);
}

static void unregister_module(uint32_t index)
{
    if (zzm_registry_unregister_module)
        zzm_registry_unregister_module(module_status[index].id);
}

static void unregister_and_reclaim(uint32_t index, int run_fini)
{
    const zzm_header_t *header = &module_header[index];

    unregister_module(index);
    if (run_fini && header->fini_entry)
        ((zzm_fini_fn)(uintptr_t)header->fini_entry)();
    if (zzm_runtime_release_module)
        (void)zzm_runtime_release_module(module_status[index].id);
    poison_slot(index);
}

static void release_dependencies(uint32_t index)
{
    uint32_t dependency;

    for (dependency = 0; dependency < module_dependencies_held[index]; dependency++)
        zzm_loader_release(zzm_slots[module_dependencies[index][dependency]].id);
    module_dependencies_held[index] = 0U;
}

static void load_failed(uint32_t index, enum zzm_state state, uint32_t reason)
{
    unregister_and_reclaim(index, 0);
    release_dependencies(index);
    module_status[index].ref_count = 0U;
    status_from_slot(index, state, &module_header[index], reason);
}

static void close_v1_file(struct v1_load_state *load)
{
    if (!load->file_open)
        return;
    (void)f_close(&load->file);
    load->file_open = 0U;
}

static void clear_v1_load(uint32_t index)
{
    close_v1_file(&v1_loads[index]);
    memset(&v1_loads[index], 0, sizeof(v1_loads[index]));
}

static void poison_v1_range(uint32_t index, uint32_t offset, uint32_t bytes)
{
    const zzm_header_t *header = &module_header[index];
    uint32_t *word =
        (uint32_t *)(uintptr_t)(header->slot_load_address + offset);
    uint32_t count = bytes / sizeof(*word);
    uint32_t i;

    for (i = 0; i < count; i++)
        word[i] = ZZM_POISON_WORD;
    if (bytes & (sizeof(*word) - 1U))
        memset((uint8_t *)(void *)(word + count), 0xf0, bytes & 3U);
}

static void begin_v1_failure(uint32_t index, enum zzm_state state,
                             uint32_t reason, int init_called)
{
    struct v1_load_state *load = &v1_loads[index];

    close_v1_file(load);
    unregister_module(index);
    if (init_called && module_header[index].fini_entry)
        ((zzm_fini_fn)(uintptr_t)module_header[index].fini_entry)();
    if (zzm_runtime_release_module)
        (void)zzm_runtime_release_module(module_status[index].id);
    release_dependencies(index);
    load->offset = 0U;
    load->failure_state = state;
    load->failure_reason = reason;
    load->phase = V1_LOAD_FAIL_POISON;
}

static int finish_v1_failure_step(uint32_t index)
{
    const zzm_header_t *header = &module_header[index];
    struct v1_load_state *load = &v1_loads[index];
    uint32_t total = header->image_size + header->bss_size;
    uint32_t bytes;

    if (load->phase == V1_LOAD_FAIL_POISON) {
        if (load->offset == total) {
            load->offset = 0U;
            load->phase = V1_LOAD_FAIL_DCACHE_FLUSH;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = total - load->offset;
        if (bytes > ZZM_LOAD_MEMORY_CHUNK_BYTES)
            bytes = ZZM_LOAD_MEMORY_CHUNK_BYTES;
        poison_v1_range(index, load->offset, bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_POISON, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V1_LOAD_FAIL_DCACHE_FLUSH) {
        if (load->offset == total) {
            load->offset = 0U;
            load->phase = V1_LOAD_FAIL_ICACHE_INVALIDATE;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = total - load->offset;
        if (bytes > ZZM_LOAD_MEMORY_CHUNK_BYTES)
            bytes = ZZM_LOAD_MEMORY_CHUNK_BYTES;
        Xil_DCacheFlushRange(header->slot_load_address + load->offset, bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_DCACHE_FLUSH, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V1_LOAD_FAIL_ICACHE_INVALIDATE) {
        if (load->offset == header->image_size) {
            load->phase = V1_LOAD_FAIL_DONE;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = header->image_size - load->offset;
        if (bytes > ZZM_LOAD_MEMORY_CHUNK_BYTES)
            bytes = ZZM_LOAD_MEMORY_CHUNK_BYTES;
        Xil_ICacheInvalidateRange(header->slot_load_address + load->offset,
                                  bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_ICACHE_INVALIDATE, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V1_LOAD_FAIL_DONE) {
        enum zzm_state state = load->failure_state;
        uint32_t reason = load->failure_reason;

        module_status[index].ref_count = 0U;
        status_from_slot(index, state, header, reason);
        clear_v1_load(index);
    }
    return ZZM_LOAD_FAILED;
}

static int load_v1_module(uint32_t index)
{
    const zzm_slot_t *slot = &zzm_slots[index];
    zzm_header_t *header = &module_header[index];
    struct v1_load_state *load = &v1_loads[index];
    FRESULT fatfs;
    uint32_t total;
    uint32_t bytes;
    UINT read = 0U;

    note_test_work(ZZM_LOADER_TEST_WORK_NONE, 0U);
    if (module_status[index].state == ZZM_STATE_LOADED)
        return ZZM_LOAD_READY;
    if (module_status[index].state != ZZM_STATE_LOADING)
        return ZZM_LOAD_FAILED;
    if (load->phase >= V1_LOAD_FAIL_POISON)
        return finish_v1_failure_step(index);
    if (load->phase == V1_LOAD_IDLE) {
        char path[32];

        snprintf(path, sizeof(path), "0:/ZZ9K/%s.ZZM", slot->name);
        fatfs = f_open(&load->file, path, FA_READ);
        if (fatfs != FR_OK) {
            begin_v1_failure(index, ZZM_STATE_LOAD_FAILED,
                             ZZM_REASON_FILE_OPEN, 0);
            return ZZM_LOAD_IN_PROGRESS;
        }
        load->file_open = 1U;
        fatfs = f_lseek(&load->file, ZZM_HEADER_SIZE);
        if (fatfs != FR_OK) {
            begin_v1_failure(index, ZZM_STATE_LOAD_FAILED,
                             ZZM_REASON_FILE_READ, 0);
            return ZZM_LOAD_IN_PROGRESS;
        }
        sdk_sha256_init(&load->sha256);
        load->phase = V1_LOAD_READ_HASH;
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V1_LOAD_READ_HASH) {
        uint8_t digest[ZZM_SHA256_SIZE];
        enum zzm_state verified;

        bytes = header->image_size - load->offset;
        if (bytes > ZZM_LOAD_READ_HASH_CHUNK_BYTES)
            bytes = ZZM_LOAD_READ_HASH_CHUNK_BYTES;
        fatfs = f_read(&load->file,
                       (void *)(uintptr_t)(header->slot_load_address +
                                           load->offset),
                       bytes, &read);
        if (fatfs != FR_OK || read != bytes) {
            note_test_work(ZZM_LOADER_TEST_WORK_READ_HASH, read);
            begin_v1_failure(index, ZZM_STATE_LOAD_FAILED,
                             ZZM_REASON_FILE_READ, 0);
            return ZZM_LOAD_IN_PROGRESS;
        }
        sdk_sha256_update(
            &load->sha256,
            (const uint8_t *)(uintptr_t)(header->slot_load_address +
                                         load->offset),
            bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_READ_HASH, bytes);
        if (load->offset != header->image_size)
            return ZZM_LOAD_IN_PROGRESS;
        close_v1_file(load);
        verified = verify_v1_metadata(header,
                                      ZZM_HEADER_SIZE + header->image_size);
        sdk_sha256_final(&load->sha256, digest);
        if (verified != ZZM_STATE_AVAILABLE ||
            memcmp(digest, header->image_sha256, sizeof(digest)) != 0) {
            begin_v1_failure(index, ZZM_STATE_LOAD_FAILED,
                             ZZM_REASON_IMAGE_INVALID, 0);
            return ZZM_LOAD_IN_PROGRESS;
        }
        load->offset = 0U;
        load->phase = V1_LOAD_BSS_ZERO;
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V1_LOAD_BSS_ZERO) {
        if (load->offset == header->bss_size) {
            load->offset = 0U;
            load->phase = V1_LOAD_DCACHE_FLUSH;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = header->bss_size - load->offset;
        if (bytes > ZZM_LOAD_MEMORY_CHUNK_BYTES)
            bytes = ZZM_LOAD_MEMORY_CHUNK_BYTES;
        memset((void *)(uintptr_t)(header->slot_load_address +
                                   header->image_size + load->offset),
               0, bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_BSS_ZERO, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    total = header->image_size + header->bss_size;
    if (load->phase == V1_LOAD_DCACHE_FLUSH) {
        if (load->offset == total) {
            load->offset = 0U;
            load->phase = V1_LOAD_ICACHE_INVALIDATE;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = total - load->offset;
        if (bytes > ZZM_LOAD_MEMORY_CHUNK_BYTES)
            bytes = ZZM_LOAD_MEMORY_CHUNK_BYTES;
        Xil_DCacheFlushRange(header->slot_load_address + load->offset, bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_DCACHE_FLUSH, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V1_LOAD_ICACHE_INVALIDATE) {
        if (load->offset == header->image_size) {
            load->phase = V1_LOAD_INIT;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = header->image_size - load->offset;
        if (bytes > ZZM_LOAD_MEMORY_CHUNK_BYTES)
            bytes = ZZM_LOAD_MEMORY_CHUNK_BYTES;
        Xil_ICacheInvalidateRange(header->slot_load_address + load->offset,
                                  bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_ICACHE_INVALIDATE, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase != V1_LOAD_INIT)
        return ZZM_LOAD_FAILED;
    if (((zzm_init_fn)(uintptr_t)header->init_entry)(zzm_runtime_services()) != 0 ||
        (zzm_registry_module_services_ready &&
         !zzm_registry_module_services_ready(module_status[index].id))) {
        begin_v1_failure(index, ZZM_STATE_LOAD_FAILED, ZZM_REASON_INIT, 1);
        return ZZM_LOAD_IN_PROGRESS;
    }
    status_from_slot(index, ZZM_STATE_LOADED, header, ZZM_REASON_NONE);
    module_idle_since[index] = last_poll_ms;
    clear_v1_load(index);
    printf("[ZZM] %s loaded v%lu\n", slot->name,
           (unsigned long)header->module_version);
    return ZZM_LOAD_READY;
}

static void poison_v3_range(uint32_t index, uint32_t offset, uint32_t bytes)
{
    const zzm_v3_header_t *header = &module_v3_header[index];
    uint32_t *word =
        (uint32_t *)(uintptr_t)(header->slot_load_address + offset);
    uint32_t count = bytes / sizeof(*word);
    uint32_t i;

    for (i = 0; i < count; i++)
        word[i] = ZZM_POISON_WORD;
    if (bytes & (sizeof(*word) - 1U))
        memset((uint8_t *)(void *)(word + count), 0xf0, bytes & 3U);
}

static void poison_v3_slot(uint32_t index)
{
    const zzm_v3_header_t *header = &module_v3_header[index];
    uint32_t total = header->image_size + header->bss_size;
    uint32_t offset;

    if (!module_header_valid[index])
        return;
    for (offset = 0U; offset < total;) {
        uint32_t bytes = total - offset;

        if (bytes > ZZM_V3_MEMORY_CHUNK_BYTES)
            bytes = ZZM_V3_MEMORY_CHUNK_BYTES;
        poison_v3_range(index, offset, bytes);
        Xil_DCacheFlushRange(header->slot_load_address + offset, bytes);
        Xil_ICacheInvalidateRange(header->slot_load_address + offset, bytes);
        offset += bytes;
    }
}

static void report_v3_load_failure(const zzm_slot_t *slot, uint32_t reason,
                                   FRESULT fatfs)
{
    const char *name = "unknown";

    if (reason == ZZM_REASON_STORAGE_BUSY)
        name = "storage-busy";
    else if (reason == ZZM_REASON_QUOTA)
        name = "quota";
    else if (reason == ZZM_REASON_FILE_OPEN)
        name = "file-open";
    else if (reason == ZZM_REASON_FILE_READ)
        name = "file-read";
    else if (reason == ZZM_REASON_IMAGE_INVALID)
        name = "image-invalid";
    else if (reason == ZZM_REASON_INIT)
        name = "init";
    printf("[ZZM] %s load failed reason=%s(%lu) fatfs=%u\r\n",
           slot->name, name, (unsigned long)reason, (unsigned)fatfs);
}

static void close_v3_file(struct v3_load_state *load)
{
    if (!load->file_open)
        return;
    (void)f_close(&load->file);
    load->file_open = 0U;
}

static void clear_v3_load(uint32_t index)
{
    close_v3_file(&v3_loads[index]);
    memset(&v3_loads[index], 0, sizeof(v3_loads[index]));
}

static void begin_v3_failure(uint32_t index, enum zzm_state state,
                             uint32_t reason, int init_called)
{
    struct v3_load_state *load = &v3_loads[index];

    close_v3_file(load);
    unregister_module(index);
    /*
     * Before init_entry() runs, the slot may still contain the poison from a
     * previous unload. Never follow the old fini_entry in that state.
     */
    if (init_called && module_v3_header[index].fini_entry)
        ((zzm_fini_fn)(uintptr_t)module_v3_header[index].fini_entry)();
    if (module_status[index].id == ZZM_MODULE_MINIGL &&
        zzm_minigl_unregister)
        zzm_minigl_unregister();
    if (zzm_runtime_release_module)
        (void)zzm_runtime_release_module(module_status[index].id);
    load->offset = 0U;
    load->failure_state = state;
    load->failure_reason = reason;
    load->phase = V3_LOAD_FAIL_POISON;
}

static int finish_v3_failure_step(uint32_t index)
{
    const zzm_v3_header_t *header = &module_v3_header[index];
    struct v3_load_state *load = &v3_loads[index];
    uint32_t total = header->image_size + header->bss_size;
    uint32_t bytes;

    if (load->phase == V3_LOAD_FAIL_POISON) {
        if (load->offset == total) {
            load->offset = 0U;
            load->phase = V3_LOAD_FAIL_DCACHE_FLUSH;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = total - load->offset;
        if (bytes > ZZM_V3_MEMORY_CHUNK_BYTES)
            bytes = ZZM_V3_MEMORY_CHUNK_BYTES;
        poison_v3_range(index, load->offset, bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_POISON, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V3_LOAD_FAIL_DCACHE_FLUSH) {
        if (load->offset == total) {
            load->offset = 0U;
            load->phase = V3_LOAD_FAIL_ICACHE_INVALIDATE;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = total - load->offset;
        if (bytes > ZZM_V3_MEMORY_CHUNK_BYTES)
            bytes = ZZM_V3_MEMORY_CHUNK_BYTES;
        Xil_DCacheFlushRange(header->slot_load_address + load->offset, bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_DCACHE_FLUSH, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V3_LOAD_FAIL_ICACHE_INVALIDATE) {
        if (load->offset == total) {
            load->phase = V3_LOAD_FAIL_DONE;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = total - load->offset;
        if (bytes > ZZM_V3_MEMORY_CHUNK_BYTES)
            bytes = ZZM_V3_MEMORY_CHUNK_BYTES;
        Xil_ICacheInvalidateRange(header->slot_load_address + load->offset,
                                  bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_ICACHE_INVALIDATE, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V3_LOAD_FAIL_DONE) {
        enum zzm_state state = load->failure_state;
        uint32_t reason = load->failure_reason;

        module_status[index].ref_count = 0U;
        status_from_v3_slot(index, state, header, reason);
        clear_v3_load(index);
        return ZZM_LOAD_FAILED;
    }
    return ZZM_LOAD_FAILED;
}

static int load_v3_module(uint32_t index)
{
    const zzm_slot_t *slot = &zzm_slots[index];
    zzm_v3_header_t *header = &module_v3_header[index];
    struct v3_load_state *load = &v3_loads[index];
    FRESULT fatfs;
    uint32_t total;
    uint32_t bytes;
    UINT read = 0U;

    note_test_work(ZZM_LOADER_TEST_WORK_NONE, 0U);
    if (module_status[index].state == ZZM_STATE_LOADED)
        return ZZM_LOAD_READY;
    if (module_status[index].state == ZZM_STATE_AVAILABLE) {
        char path[32];

        if (!module_header_valid[index])
            return ZZM_LOAD_FAILED;
        if (storage_idle && !storage_idle()) {
            report_v3_load_failure(slot, ZZM_REASON_STORAGE_BUSY, FR_OK);
            status_from_v3_slot(index, ZZM_STATE_LOAD_FAILED, header,
                                ZZM_REASON_STORAGE_BUSY);
            return ZZM_LOAD_FAILED;
        }
        clear_v3_load(index);
        module_status[index].state = ZZM_STATE_LOADING;
        if (zzm_runtime_quota_available &&
            !zzm_runtime_quota_available(ZZM_MEMORY_CLASS_MINIGL_MODULE,
                                         header->resident_quota)) {
            report_v3_load_failure(slot, ZZM_REASON_QUOTA, FR_OK);
            begin_v3_failure(index, ZZM_STATE_LOAD_FAILED, ZZM_REASON_QUOTA,
                             0);
            return ZZM_LOAD_IN_PROGRESS;
        }
        snprintf(path, sizeof(path), "0:/ZZ9K/%s.ZZM", slot->name);
        fatfs = f_open(&load->file, path, FA_READ);
        if (fatfs != FR_OK) {
            report_v3_load_failure(slot, ZZM_REASON_FILE_OPEN, fatfs);
            begin_v3_failure(index, ZZM_STATE_LOAD_FAILED,
                             ZZM_REASON_FILE_OPEN, 0);
            return ZZM_LOAD_IN_PROGRESS;
        }
        load->file_open = 1U;
        fatfs = f_lseek(&load->file, ZZM_V3_HEADER_SIZE);
        if (fatfs != FR_OK) {
            report_v3_load_failure(slot, ZZM_REASON_FILE_READ, fatfs);
            begin_v3_failure(index, ZZM_STATE_LOAD_FAILED,
                             ZZM_REASON_FILE_READ, 0);
            return ZZM_LOAD_IN_PROGRESS;
        }
        sdk_sha256_init(&load->sha256);
        load->phase = V3_LOAD_READ_HASH;
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (module_status[index].state != ZZM_STATE_LOADING)
        return ZZM_LOAD_FAILED;
    if (load->phase >= V3_LOAD_FAIL_POISON)
        return finish_v3_failure_step(index);

    if (load->phase == V3_LOAD_READ_HASH) {
        uint8_t digest[ZZM_SHA256_SIZE];
        enum zzm_state verified;

        bytes = header->image_size - load->offset;
        if (bytes > ZZM_V3_READ_HASH_CHUNK_BYTES)
            bytes = ZZM_V3_READ_HASH_CHUNK_BYTES;
        fatfs = f_read(&load->file,
                       (void *)(uintptr_t)(header->slot_load_address +
                                           load->offset),
                       bytes, &read);
        if (fatfs != FR_OK || read != bytes) {
            note_test_work(ZZM_LOADER_TEST_WORK_READ_HASH, read);
            report_v3_load_failure(slot, ZZM_REASON_FILE_READ, fatfs);
            begin_v3_failure(index, ZZM_STATE_LOAD_FAILED,
                             ZZM_REASON_FILE_READ, 0);
            return ZZM_LOAD_IN_PROGRESS;
        }
        sdk_sha256_update(
            &load->sha256,
            (const uint8_t *)(uintptr_t)(header->slot_load_address +
                                         load->offset),
            bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_READ_HASH, bytes);
        if (load->offset != header->image_size)
            return ZZM_LOAD_IN_PROGRESS;
        close_v3_file(load);
        verified = verify_v3_metadata(
            header, ZZM_V3_HEADER_SIZE + header->image_size,
            &v3_capabilities);
        sdk_sha256_final(&load->sha256, digest);
        if (verified != ZZM_STATE_AVAILABLE ||
            memcmp(digest, header->image_sha256, sizeof(digest)) != 0) {
            report_v3_load_failure(slot, ZZM_REASON_IMAGE_INVALID, FR_OK);
            begin_v3_failure(index, ZZM_STATE_LOAD_FAILED,
                             ZZM_REASON_IMAGE_INVALID, 0);
            return ZZM_LOAD_IN_PROGRESS;
        }
        load->offset = 0U;
        load->phase = V3_LOAD_BSS_ZERO;
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V3_LOAD_BSS_ZERO) {
        if (load->offset == header->bss_size) {
            load->offset = 0U;
            load->phase = V3_LOAD_DCACHE_FLUSH;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = header->bss_size - load->offset;
        if (bytes > ZZM_V3_MEMORY_CHUNK_BYTES)
            bytes = ZZM_V3_MEMORY_CHUNK_BYTES;
        memset((void *)(uintptr_t)(header->slot_load_address +
                                   header->image_size + load->offset),
               0, bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_BSS_ZERO, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    total = header->image_size + header->bss_size;
    if (load->phase == V3_LOAD_DCACHE_FLUSH) {
        if (load->offset == total) {
            load->offset = 0U;
            load->phase = V3_LOAD_ICACHE_INVALIDATE;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = total - load->offset;
        if (bytes > ZZM_V3_MEMORY_CHUNK_BYTES)
            bytes = ZZM_V3_MEMORY_CHUNK_BYTES;
        Xil_DCacheFlushRange(header->slot_load_address + load->offset, bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_DCACHE_FLUSH, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase == V3_LOAD_ICACHE_INVALIDATE) {
        if (load->offset == header->image_size) {
            load->offset = 0U;
            load->phase = V3_LOAD_INIT;
            return ZZM_LOAD_IN_PROGRESS;
        }
        bytes = header->image_size - load->offset;
        if (bytes > ZZM_V3_MEMORY_CHUNK_BYTES)
            bytes = ZZM_V3_MEMORY_CHUNK_BYTES;
        Xil_ICacheInvalidateRange(header->slot_load_address + load->offset,
                                  bytes);
        load->offset += bytes;
        note_test_work(ZZM_LOADER_TEST_WORK_ICACHE_INVALIDATE, bytes);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (load->phase != V3_LOAD_INIT)
        return ZZM_LOAD_FAILED;
    if (!zzm_runtime_services_v3) {
        report_v3_load_failure(slot, ZZM_REASON_INIT, FR_OK);
        begin_v3_failure(index, ZZM_STATE_LOAD_FAILED, ZZM_REASON_INIT, 0);
        return ZZM_LOAD_IN_PROGRESS;
    }
    if (((int (*)(const void *))(uintptr_t)header->init_entry)(
            zzm_runtime_services_v3()) != 0 ||
        (zzm_registry_module_services_ready &&
         !zzm_registry_module_services_ready(module_status[index].id))) {
        report_v3_load_failure(slot, ZZM_REASON_INIT, FR_OK);
        begin_v3_failure(index, ZZM_STATE_LOAD_FAILED, ZZM_REASON_INIT, 1);
        return ZZM_LOAD_IN_PROGRESS;
    }
    status_from_v3_slot(index, ZZM_STATE_LOADED, header, ZZM_REASON_NONE);
    module_idle_since[index] = last_poll_ms;
    clear_v3_load(index);
    printf("[ZZM] %s loaded v%lu\n", slot->name,
           (unsigned long)header->module_version);
    return ZZM_LOAD_READY;
}
static void unload_v3_on_owner(uint32_t index)
{
    const zzm_v3_header_t *header = &module_v3_header[index];

    /* A transport release can arrive from MiniGL's own worker poll.  That
     * poll still executes in this image, so poisoning the slot here turns
     * its return into an instruction fault and leaves stale registration
     * pointers behind.  Keep the idle module loaded; its next acquire can
     * safely reuse the registration. */
    if (module_status[index].id == ZZM_MODULE_MINIGL &&
        zzm_minigl_poll_active && zzm_minigl_poll_active())
        return;

    unregister_module(index);
    if (header->fini_entry)
        ((zzm_fini_fn)(uintptr_t)header->fini_entry)();
    if (module_status[index].id == ZZM_MODULE_MINIGL &&
        zzm_minigl_unregister)
        zzm_minigl_unregister();
    if (zzm_runtime_release_module)
        (void)zzm_runtime_release_module(module_status[index].id);
    poison_v3_slot(index);
    status_from_v3_slot(index, ZZM_STATE_AVAILABLE, header, ZZM_REASON_NONE);
    module_idle_since[index] = 0U;
    release_dependencies(index);
}
static int load_module(uint32_t index, uint8_t visiting[ZZM_MODULE_COUNT])
{
    zzm_header_t *header = &module_header[index];
    uint32_t i;

    if (module_format[index] == ZZM_V3_FORMAT_VERSION)
        return load_v3_module(index);
    if (module_status[index].state == ZZM_STATE_LOADED)
        return ZZM_LOAD_READY;
    if (module_status[index].state == ZZM_STATE_LOADING)
        return load_v1_module(index);
    if (visiting[index]) {
        status_from_slot(index, ZZM_STATE_REJECTED_SERVICE, header,
                         ZZM_REASON_CYCLE);
        return ZZM_LOAD_FAILED;
    }
    if (module_status[index].state == ZZM_STATE_LOAD_FAILED)
        status_from_slot(index, ZZM_STATE_AVAILABLE, header, ZZM_REASON_NONE);
    if (module_status[index].state != ZZM_STATE_AVAILABLE ||
        !module_header_valid[index])
        return ZZM_LOAD_FAILED;
    if (storage_idle && !storage_idle()) {
        status_from_slot(index, ZZM_STATE_LOAD_FAILED, header,
                         ZZM_REASON_STORAGE_BUSY);
        return ZZM_LOAD_FAILED;
    }

    visiting[index] = 1U;
    module_status[index].state = ZZM_STATE_LOADING;
    for (i = 0; i < module_dependency_count[index]; i++) {
        uint32_t dependency = module_dependencies[index][i];
        int dependency_result = load_module(dependency, visiting);

        if (dependency_result == ZZM_LOAD_IN_PROGRESS) {
            release_dependencies(index);
            status_from_slot(index, ZZM_STATE_AVAILABLE, header,
                             ZZM_REASON_NONE);
            visiting[index] = 0U;
            return ZZM_LOAD_IN_PROGRESS;
        }
        if (dependency_result != ZZM_LOAD_READY) {
            uint32_t reason = module_status[dependency].reason;

            load_failed(index, reason == ZZM_REASON_CYCLE ?
                        ZZM_STATE_REJECTED_SERVICE : ZZM_STATE_LOAD_FAILED,
                        reason == ZZM_REASON_CYCLE ? reason :
                                                    ZZM_REASON_DEPENDENCY);
            visiting[index] = 0U;
            return ZZM_LOAD_FAILED;
        }
        module_status[dependency].ref_count++;
        module_dependencies_held[index] = (uint8_t)(i + 1U);
    }
    if (zzm_runtime_quota_available &&
        !zzm_runtime_quota_available(header->memory_class,
                                      header->memory_quota)) {
        begin_v1_failure(index, ZZM_STATE_LOAD_FAILED, ZZM_REASON_QUOTA, 0);
        visiting[index] = 0U;
        return ZZM_LOAD_IN_PROGRESS;
    }
    visiting[index] = 0U;
    return load_v1_module(index);
}

void zzm_loader_boot_load(void)
{
    uint32_t i;

    for (i = 0; i < zzm_slot_count; i++) {
        const zzm_slot_t *slot = &zzm_slots[i];
        zzm_header_t header;
        zzm_v3_header_t v3_header;
        uint8_t prefix[8];
        FIL file;
        UINT read = 0;
        char path[32];
        enum zzm_state state;

        clear_v1_load(i);
        clear_v3_load(i);
        module_header_valid[i] = 0U;
        module_format[i] = 0U;
        module_idle_since[i] = 0U;
        module_dependencies_held[i] = 0U;
        status_from_slot(i, ZZM_STATE_MISSING, 0, ZZM_REASON_NONE);
        if (storage_idle && !storage_idle()) {
            status_from_slot(i, ZZM_STATE_LOAD_FAILED, 0, ZZM_REASON_STORAGE_BUSY);
            report_boot_status(slot, ZZM_STATE_LOAD_FAILED, 0U);
            continue;
        }
        snprintf(path, sizeof(path), "0:/ZZ9K/%s.ZZM", slot->name);
        if (f_open(&file, path, FA_READ) != FR_OK) {
            report_boot_status(slot, ZZM_STATE_MISSING, 0U);
            continue;
        }
        if (f_read(&file, prefix, sizeof(prefix), &read) != FR_OK ||
            read != sizeof(prefix) || f_lseek(&file, 0U) != FR_OK) {
            (void)f_close(&file);
            status_from_slot(i, ZZM_STATE_REJECTED_SLOT, 0, ZZM_REASON_FILE_READ);
            report_boot_status(slot, ZZM_STATE_REJECTED_SLOT, 0U);
            continue;
        }
        if (memcmp(prefix, ZZM_V3_MAGIC, 4) == 0) {
            if (f_read(&file, &v3_header, sizeof(v3_header), &read) != FR_OK ||
                read != sizeof(v3_header)) {
                (void)f_close(&file);
                status_from_slot(i, ZZM_STATE_REJECTED_SLOT, 0,
                                 ZZM_REASON_FILE_READ);
                report_boot_status(slot, ZZM_STATE_REJECTED_SLOT, 0U);
                continue;
            }
            state = verify_v3_header_shape(&v3_header,
                                           (uint32_t)f_size(&file),
                                           &v3_capabilities);
            if (state == ZZM_STATE_AVAILABLE &&
                (v3_header.module_id != slot->id ||
                 strcmp(v3_header.name, slot->name) != 0))
                state = ZZM_STATE_REJECTED_SLOT;
            (void)f_close(&file);
            status_from_v3_slot(i, state, &v3_header, ZZM_REASON_NONE);
            if (state == ZZM_STATE_AVAILABLE) {
                module_v3_header[i] = v3_header;
                module_format[i] = ZZM_V3_FORMAT_VERSION;
                module_header_valid[i] = 1U;
            }
            report_boot_status(slot, state, v3_header.module_version);
        } else {
            if (f_read(&file, &header, sizeof(header), &read) != FR_OK ||
                read != sizeof(header)) {
                (void)f_close(&file);
                status_from_slot(i, ZZM_STATE_REJECTED_SLOT, 0,
                                 ZZM_REASON_FILE_READ);
                report_boot_status(slot, ZZM_STATE_REJECTED_SLOT, 0U);
                continue;
            }
            state = verify_header_shape(&header, (uint32_t)f_size(&file));
            if (state == ZZM_STATE_AVAILABLE &&
                (header.module_id != slot->id ||
                 strcmp(header.name, slot->name) != 0))
                state = ZZM_STATE_REJECTED_SLOT;
            (void)f_close(&file);
            status_from_slot(i, state, &header, ZZM_REASON_NONE);
            if (state == ZZM_STATE_AVAILABLE) {
                module_header[i] = header;
                module_format[i] = ZZM_FORMAT_VERSION;
                module_header_valid[i] = 1U;
            }
            report_boot_status(slot, state, header.module_version);
        }
    }
    resolve_dependencies();
    /* Boot validation intentionally reads headers only. Module code and
     * FatFs payload reads are deferred to the first requesting service. */
}

#ifdef ZZM_LOAD_BENCH
_Static_assert(ZZM_MODULE_MAX <= ZZM_LOAD_BENCH_MODULES,
               "bench tables cover every module slot");

/* The phase the next load step of this module will run, from the loader
 * state before the step. */
static uint32_t load_bench_phase(uint32_t index)
{
    uint32_t phase;

    if (module_status[index].state != ZZM_STATE_LOADING)
        return ZZM_LOAD_BENCH_OPEN;
    phase = module_format[index] == ZZM_V3_FORMAT_VERSION ?
        (uint32_t)v3_loads[index].phase : (uint32_t)v1_loads[index].phase;
    return phase >= ZZM_LOAD_BENCH_FAIL ? ZZM_LOAD_BENCH_FAIL : phase;
}
#endif

static int load_on_owner_locked(uint32_t module_id)
{
    uint8_t visiting[ZZM_MODULE_COUNT] = { 0 };
    int index = module_index(module_id);
#ifdef ZZM_LOAD_BENCH
    uint32_t phase;
    uint64_t t0;
    int result;
#endif

    if (index < 0)
        return ZZM_LOAD_FAILED;
#ifdef ZZM_LOAD_BENCH
    phase = load_bench_phase((uint32_t)index);
    t0 = zzm_load_bench_now();
    result = load_module((uint32_t)index, visiting);
    zzm_load_bench_record((uint32_t)index, zzm_slots[index].name, phase,
                          zzm_load_bench_now() - t0);
    return result;
#else
    return load_module((uint32_t)index, visiting);
#endif
}

int zzm_loader_load_on_owner(uint32_t module_id)
{
    int loaded;

    session_lock_owner();
    loaded = load_on_owner_locked(module_id);
    zzm_loader_session_begin_unlock();
    return loaded;
}

void zzm_loader_cancel_loading(uint32_t module_id)
{
    int index;

    session_lock_owner();
    index = module_index(module_id);
    if (index >= 0 && module_status[index].state == ZZM_STATE_LOADING) {
        if (module_format[index] == ZZM_V3_FORMAT_VERSION) {
            clear_v3_load((uint32_t)index);
            unregister_module((uint32_t)index);
            poison_v3_slot((uint32_t)index);
            status_from_v3_slot((uint32_t)index, ZZM_STATE_AVAILABLE,
                                &module_v3_header[index], ZZM_REASON_NONE);
        } else {
            clear_v1_load((uint32_t)index);
            unregister_module((uint32_t)index);
            poison_slot((uint32_t)index);
            status_from_slot((uint32_t)index, ZZM_STATE_AVAILABLE,
                             &module_header[index], ZZM_REASON_NONE);
        }
        module_status[index].ref_count = 0U;
        module_idle_since[index] = 0U;
        release_dependencies((uint32_t)index);
    }
    zzm_loader_session_begin_unlock();
}

/* With core 1 online, core 0 only queues the load, and it must not wait for
 * the guard core 1 holds during a load step: report the load as in progress
 * and let the client retry. */
int zzm_loader_ensure_loaded(uint32_t module_id)
{
    int loaded;

    if (!zzm_loader_session_begin_enter())
        return ZZM_LOAD_IN_PROGRESS;
    if (load_dispatch) {
        loaded = load_dispatch(module_id);
        if (loaded == ZZM_LOAD_FAILED && smp_cpu_id() == 0) {
            zzm_status_t status;

            /* The dispatcher only queued the load for core 1; a module
             * that is still available or loading has not failed. */
            if (zzm_loader_status_by_id(module_id, &status) &&
                (status.state == ZZM_STATE_AVAILABLE ||
                 status.state == ZZM_STATE_LOADING))
                loaded = ZZM_LOAD_IN_PROGRESS;
        }
    } else {
        loaded = load_on_owner_locked(module_id);
    }
    zzm_loader_session_begin_unlock();
    return loaded;
}

int zzm_loader_acquire(uint32_t module_id)
{
    int index;
    int result = ZZM_LOAD_FAILED;

    if (!zzm_loader_session_begin_enter())
        return ZZM_LOAD_IN_PROGRESS;
    index = module_index(module_id);
    if (index >= 0)
        result = zzm_loader_ensure_loaded(module_id);
    if (result == ZZM_LOAD_READY) {
        module_status[index].ref_count++;
        module_idle_since[index] = 0U;
    }
    zzm_loader_session_begin_unlock();
    return result;
}

static void release_locked(uint32_t index)
{
    if (module_status[index].state == ZZM_STATE_LOADED &&
        module_status[index].ref_count != 0U) {
        module_status[index].ref_count--;
        if (module_status[index].ref_count == 0U) {
            module_idle_since[index] = last_poll_ms;
            /*
             * Core-1-owned releases may tear down a v3 module immediately.
             * Core 0 only marks it idle; it must never enter module code.
             */
            if (module_format[index] == ZZM_V3_FORMAT_VERSION &&
                smp_cpu_id() == 1)
                unload_v3_on_owner(index);
        }
    }
}

void zzm_loader_release(uint32_t module_id)
{
    int index = module_index(module_id);

    if (index < 0)
        return;
    if (!zzm_loader_session_begin_enter()) {
        /* Core 0 while core 1 is mid-load: keep the reference counted and
         * let the next poll pass that gets the guard drop it.  Only a live
         * reference can be released later; a module that is not loaded has
         * lost it already. */
        if (module_status[index].state == ZZM_STATE_LOADED &&
            module_status[index].ref_count != 0U) {
            if (deferred_lifetime[index] != module_lifetime[index]) {
                deferred_releases[index] = 0U;
                deferred_lifetime[index] = module_lifetime[index];
            }
            deferred_releases[index]++;
        }
        return;
    }
    release_locked((uint32_t)index);
    zzm_loader_session_begin_unlock();
}

void zzm_loader_poll(uint64_t now_ms)
{
    uint32_t i;

    /* Core 0 must never wait with its IRQs masked for an SD-backed core-1
     * load. A live begin holds this guard, so defer unloading one pass. */
    if (!sdk_smp_lock_try_acquire(&session_begin_lock))
        return;
    last_poll_ms = now_ms;
    for (i = 0; i < zzm_slot_count; i++) {
        uint32_t pending = deferred_releases[i];

        deferred_releases[i] = 0U;
        /* A release counted against a lifetime that has since ended (fault
         * restart, cancel, unload, failed load) has nothing left to drop. */
        if (deferred_lifetime[i] != module_lifetime[i])
            continue;
        while (pending-- != 0U)
            release_locked(i);
    }
    for (i = 0; i < zzm_slot_count; i++) {
        uint32_t idle_ms;
        if (module_status[i].state != ZZM_STATE_LOADED ||
            module_status[i].ref_count != 0U)
            continue;
        idle_ms = module_format[i] == ZZM_V3_FORMAT_VERSION ?
            module_v3_header[i].idle_unload_ms : module_header[i].idle_unload_ms;
        if (idle_ms == 0U)
            idle_ms = ZZM_DEFAULT_IDLE_UNLOAD_MS;
        if (now_ms - module_idle_since[i] < idle_ms)
            continue;
        if (module_format[i] == ZZM_V3_FORMAT_VERSION) {
            /*
             * Core 0 cannot run module fini or poison an image still
             * reachable from the core-1 worker. The final core-1 release
             * performs the drain/detach/fini/reclaim sequence.
             */
            module_idle_since[i] = now_ms;
            continue;
        } else {
            unregister_and_reclaim(i, 1);
            status_from_slot(i, ZZM_STATE_AVAILABLE, &module_header[i],
                             ZZM_REASON_NONE);
        }
        module_idle_since[i] = 0U;
        release_dependencies(i);
        printf("[ZZM] %s unloaded\n", zzm_slots[i].name);
    }
    zzm_loader_session_begin_unlock();
}

/*
 * Core 0, with core 1 held in reset by core1_cold_restart. A core-1 module's
 * image and resumable load state live on core 1. Discard either a loaded
 * image or a partially read one without entering module code; the next
 * acquire loads it afresh from SD.
 */
void zzm_loader_forget_core1_modules(void)
{
    uint32_t i;

    for (i = 0; i < zzm_slot_count; i++) {
        int is_v3 = module_format[i] == ZZM_V3_FORMAT_VERSION;

        if ((!is_v3 && module_status[i].id != ZZM_MODULE_MINIGL) ||
            (module_status[i].state != ZZM_STATE_LOADED &&
             module_status[i].state != ZZM_STATE_LOADING))
            continue;
        if (is_v3)
            clear_v3_load(i);
        else
            clear_v1_load(i);
        unregister_module(i);
        if (module_status[i].id == ZZM_MODULE_MINIGL &&
            zzm_minigl_on_core1_fault)
            zzm_minigl_on_core1_fault();
        if (zzm_runtime_release_module)
            (void)zzm_runtime_release_module(module_status[i].id);
        if (is_v3) {
            poison_v3_slot(i);
            status_from_v3_slot(i, ZZM_STATE_AVAILABLE, &module_v3_header[i],
                                ZZM_REASON_NONE);
        } else {
            poison_slot(i);
            status_from_slot(i, ZZM_STATE_AVAILABLE, &module_header[i],
                             ZZM_REASON_NONE);
        }
        module_status[i].ref_count = 0U;
        module_idle_since[i] = 0U;
        release_dependencies(i);
        printf("[ZZM] %s discarded after core 1 restart\n", zzm_slots[i].name);
    }
}

void zzm_loader_mark_faulted(uint32_t module_id, const char *reason)
{
    int index = module_index(module_id);

    (void)reason;
    if (index < 0 || module_status[index].state == ZZM_STATE_FAULTED)
        return;
    /* A fault can be reported from module code. Withdraw every callable
     * entry first, but never poison the slot on that stack; it remains
     * faulted until reboot. */
    unregister_module((uint32_t)index);
    if (module_status[index].id == ZZM_MODULE_MINIGL &&
        zzm_minigl_on_core1_fault)
        zzm_minigl_on_core1_fault();
    if (zzm_runtime_release_module)
        (void)zzm_runtime_release_module(module_status[index].id);
    if (module_format[index] == ZZM_V3_FORMAT_VERSION)
        clear_v3_load((uint32_t)index);
    else
        clear_v1_load((uint32_t)index);
    if (module_format[index] == ZZM_V3_FORMAT_VERSION)
        status_from_v3_slot((uint32_t)index, ZZM_STATE_FAULTED,
                            &module_v3_header[index], ZZM_REASON_FAULT);
    else
        status_from_slot((uint32_t)index, ZZM_STATE_FAULTED,
                         &module_header[index], ZZM_REASON_FAULT);
    release_dependencies((uint32_t)index);
}
void zzm_loader_mark_load_failed(uint32_t module_id, uint32_t reason)
{
    int index = module_index(module_id);
    if (index >= 0 && module_status[index].state == ZZM_STATE_AVAILABLE) {
        if (module_format[index] == ZZM_V3_FORMAT_VERSION)
            status_from_v3_slot((uint32_t)index, ZZM_STATE_LOAD_FAILED,
                                &module_v3_header[index], reason);
        else
            status_from_slot((uint32_t)index, ZZM_STATE_LOAD_FAILED,
                             &module_header[index], reason);
    }
}
int zzm_loader_can_register(uint32_t module_id)
{
    int index = module_index(module_id);
    return index >= 0 && module_status[index].state == ZZM_STATE_LOADING;
}

int zzm_loader_service_declared(uint32_t module_id, uint32_t service_id,
                                uint32_t version)
{
    int index = module_index(module_id);
    uint32_t i;
    if (index < 0 || !module_header_valid[index])
        return 0;
    if (module_format[index] == ZZM_V3_FORMAT_VERSION) {
        for (i = 0; i < module_v3_header[index].provided_count; i++) {
            if (module_v3_header[index].provided[i].service_id == service_id &&
                module_v3_header[index].provided[i].min_version <= version)
                return 1;
        }
        return 0;
    }
    for (i = 0; i < module_header[index].provided_count; i++) {
        if (module_header[index].provided[i].service_id == service_id &&
            module_header[index].provided[i].min_version <= version)
            return 1;
    }
    return 0;
}

uint32_t zzm_loader_service_declared_count(uint32_t module_id)
{
    int index = module_index(module_id);
    if (index < 0 || !module_header_valid[index])
        return 0U;
    return module_format[index] == ZZM_V3_FORMAT_VERSION ?
        module_v3_header[index].provided_count : module_header[index].provided_count;
}

int zzm_loader_ensure_service(uint32_t service_id, uint32_t min_version)
{
    uint32_t i;
    uint32_t j;
    for (i = 0; i < zzm_slot_count; i++) {
        if (!module_header_valid[i] ||
            (module_status[i].state != ZZM_STATE_AVAILABLE &&
             module_status[i].state != ZZM_STATE_LOADED))
            continue;
        if (module_format[i] == ZZM_V3_FORMAT_VERSION) {
            for (j = 0; j < module_v3_header[i].provided_count; j++) {
                if (module_v3_header[i].provided[j].service_id == service_id &&
                    module_v3_header[i].provided[j].min_version >= min_version)
                    return zzm_loader_ensure_loaded(module_status[i].id);
            }
            continue;
        }
        for (j = 0; j < module_header[i].provided_count; j++) {
            if (module_header[i].provided[j].service_id == service_id &&
                module_header[i].provided[j].min_version >= min_version)
                return zzm_loader_ensure_loaded(module_status[i].id);
        }
    }
    return 0;
}

void zzm_loader_set_load_dispatch(int (*dispatch)(uint32_t module_id))
{
    load_dispatch = dispatch;
}
void zzm_loader_set_storage_idle(int (*is_idle)(void)) { storage_idle = is_idle; }
uint32_t zzm_loader_count(void) { return zzm_slot_count; }
int zzm_loader_status_by_id(uint32_t module_id, zzm_status_t *out)
{
    int index = module_index(module_id);

    return index >= 0 && zzm_loader_status((uint32_t)index, out);
}
int zzm_loader_status(uint32_t index, zzm_status_t *out)
{
    if (!out || index >= zzm_slot_count) return 0;
    *out = module_status[index];
    return 1;
}
