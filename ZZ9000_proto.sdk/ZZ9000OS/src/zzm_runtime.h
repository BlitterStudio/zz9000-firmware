#ifndef ZZM_RUNTIME_H
#define ZZM_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include "zzm_format.h"

/*
 * Service IDs are permanent.  V2 keeps its original values; v3 appends the
 * MiniGL resource services instead of repurposing a v2 contract.
 */
enum zzm_service_id {
    ZZM_SERVICE_CORE = 1U,
    ZZM_SERVICE_MEMORY = 2U,
    ZZM_SERVICE_CACHE = 3U,
    ZZM_SERVICE_RECLAIM = 4U,
    ZZM_SERVICE_JOBS = 5U,
    ZZM_SERVICE_HOST_WINDOW = 6U,
    ZZM_SERVICE_PALETTE = 7U,
    ZZM_SERVICE_APP_GL_HOST = 8U,
    ZZM_SERVICE_PROFILE = 9U,
    /* Provider implementation is the scheduler/mailbox host. */
    ZZM_SERVICE_TRANSPORT = 10U,
    /* Provider implementation is the scheduler/hardware host. */
    ZZM_SERVICE_GRAPHICS_HW = 11U,
    /* Optional: tear-free full-screen presents of 68k MiniGL. */
    ZZM_SERVICE_NATIVE_PRESENT = 12U,
};

#define ZZM_SERVICE_VERSION(major, minor) \
    ((((uint32_t)(major) & 0xffffU) << 16) | ((uint32_t)(minor) & 0xffffU))
#define ZZM_SERVICE_VERSION_MAJOR(version) ((uint32_t)(version) >> 16)
#define ZZM_SERVICE_VERSION_MINOR(version) ((uint32_t)(version) & 0xffffU)
#define ZZM_SERVICE_VERSION_COMPATIBLE(provided, required) \
    (ZZM_SERVICE_VERSION_MAJOR(provided) == ZZM_SERVICE_VERSION_MAJOR(required) && \
     ZZM_SERVICE_VERSION_MINOR(provided) >= ZZM_SERVICE_VERSION_MINOR(required))

#define ZZM_SERVICE_CORE_V1 1U
#define ZZM_SERVICE_MEMORY_V1 1U
#define ZZM_SERVICE_CACHE_V1 1U
#define ZZM_SERVICE_RECLAIM_V1 1U
#define ZZM_SERVICE_JOBS_V1 1U
#define ZZM_SERVICE_CORE_V3 ZZM_SERVICE_VERSION(3U, 0U)
#define ZZM_SERVICE_MEMORY_V3 ZZM_SERVICE_VERSION(3U, 0U)
#define ZZM_SERVICE_CACHE_V3 ZZM_SERVICE_VERSION(3U, 0U)
/* V3.1 appends dcache_flush.  A module asks for V1 or V3 and checks the size
 * before using it. */
#define ZZM_SERVICE_CACHE_V3_1 ZZM_SERVICE_VERSION(3U, 1U)
#define ZZM_SERVICE_RECLAIM_V3 ZZM_SERVICE_VERSION(3U, 0U)
#define ZZM_SERVICE_HOST_WINDOW_V3 ZZM_SERVICE_VERSION(3U, 0U)
#define ZZM_SERVICE_PALETTE_V3 ZZM_SERVICE_VERSION(3U, 0U)
/* V4: display_flags became display_latest (1 while the display is card-owned).
 * V4.1 appends mailbox presentation, V4.2 adds per-frame feedback and
 * V4.3 declares which added GL slots the resident can marshal.
 * A module asks for V4 and checks the minor and size before using extensions. */
#define ZZM_SERVICE_APP_GL_HOST_V4 ZZM_SERVICE_VERSION(4U, 0U)
#define ZZM_SERVICE_APP_GL_HOST_V4_1 ZZM_SERVICE_VERSION(4U, 1U)
#define ZZM_SERVICE_APP_GL_HOST_V4_2 ZZM_SERVICE_VERSION(4U, 2U)
#define ZZM_SERVICE_APP_GL_HOST_V4_3 ZZM_SERVICE_VERSION(4U, 3U)
#define ZZM_SERVICE_PROFILE_V3 ZZM_SERVICE_VERSION(3U, 0U)
#define ZZM_SERVICE_TRANSPORT_V3 ZZM_SERVICE_VERSION(3U, 0U)
#define ZZM_SERVICE_GRAPHICS_HW_V3 ZZM_SERVICE_VERSION(3U, 0U)
#define ZZM_SERVICE_NATIVE_PRESENT_V3 ZZM_SERVICE_VERSION(3U, 0U)

enum zzm_memory_class {
    ZZM_MEMORY_CLASS_MEDIA = 1U,
    ZZM_MEMORY_CLASS_MEDIA_INPUT = 2U,
    ZZM_MEMORY_CLASS_IMAGE = 3U,
    ZZM_MEMORY_CLASS_GENERAL = 4U,
    ZZM_MEMORY_CLASS_MINIGL_MODULE = 5U,
    ZZM_MEMORY_CLASS_MINIGL_TRANSPORT = 6U,
    ZZM_MEMORY_CLASS_MINIGL_CONTEXT = 7U,
    ZZM_MEMORY_CLASS_MINIGL_APP_CONTEXT = 8U,
    ZZM_MEMORY_CLASS_MINIGL_RIX = 9U,
};

enum zzm_runtime_owner_class {
    /* Module bookkeeping is runtime-internal, not a v3 header owner mask. */
    ZZM_RUNTIME_OWNER_CLASS_MINIGL_MODULE = 1U << 4,
    ZZM_RUNTIME_OWNER_CLASS_MINIGL_CONTEXT = 1U << 0,
    ZZM_RUNTIME_OWNER_CLASS_MINIGL_APP_CONTEXT = 1U << 1,
    ZZM_RUNTIME_OWNER_CLASS_MINIGL_TRANSPORT = 1U << 2,
    ZZM_RUNTIME_OWNER_CLASS_MINIGL_RIX = 1U << 3,
};

enum zzm_memory_attributes {
    ZZM_MEMORY_ATTR_NONE = 0U,
    ZZM_MEMORY_ATTR_HOST_VISIBLE = 1U << 0,
    ZZM_MEMORY_ATTR_NONCACHEABLE = 1U << 1,
    /* Device-read command memory from the firmware's dedicated MiniGL ring
     * window: outer non-cacheable, CPU-written and read only by the device
     * (a device-written word in it needs the usual invalidate before the CPU
     * reads it). Refused when there is no window or it is full. */
    ZZM_MEMORY_ATTR_DEVICE_READ_RING = 1U << 2,
};

/* Resident module allocations use a namespace disjoint from session owners.
 * The card pool keeps only 24 owner bits below its memory-class byte. */
#define ZZM_MODULE_OWNER_TAG 0x00800000U
#define ZZM_MODULE_OWNER(id) \
    (ZZM_MODULE_OWNER_TAG | ((uint32_t)(id) & (ZZM_MODULE_OWNER_TAG - 1U)))


typedef struct zzm_allocation_context {
    uint32_t owner;
    uint32_t memory_class;
    uint32_t quota;
} zzm_allocation_context_t;

typedef struct zzm_core_service {
    uint32_t version;
    uint32_t size;
    void (*log)(const char *message);
    void (*fault)(const char *reason);
    uint64_t (*time_us)(void);
    void (*module_fault)(uint32_t module_id, const char *reason);
    /* V3: the firmware suppresses repeated module diagnostics. */
    void (*log_limited)(uint32_t module_id, uint32_t level,
                        const char *message);
} zzm_core_service_t;

typedef struct zzm_memory_service {
    uint32_t version;
    uint32_t size;
    uint32_t (*alloc)(uint32_t owner, uint32_t memory_class, uint32_t quota,
                      uint32_t bytes, uint32_t alignment);
    int (*free)(uint32_t address, uint32_t owner);
    uint32_t (*realloc)(uint32_t address, uint32_t owner, uint32_t bytes,
                        uint32_t alignment);
    /* V3: attributes and typed owner classes are explicit. */
    uint32_t (*alloc_ex)(uint32_t owner, uint32_t owner_class,
                         uint32_t quota, uint32_t bytes, uint32_t alignment,
                         uint32_t attributes);
    uint32_t (*realloc_ex)(uint32_t address, uint32_t owner,
                           uint32_t owner_class, uint32_t quota,
                           uint32_t bytes, uint32_t alignment,
                           uint32_t attributes);
    uint32_t (*quota_used)(uint32_t owner, uint32_t owner_class);
    /* Appended (size-gated): the plain alloc with explicit attributes. Only
     * ZZM_MEMORY_ATTR_NONE and ZZM_MEMORY_ATTR_DEVICE_READ_RING are accepted. */
    uint32_t (*alloc_attr)(uint32_t owner, uint32_t memory_class, uint32_t quota,
                           uint32_t bytes, uint32_t alignment,
                           uint32_t attributes);
} zzm_memory_service_t;

typedef struct zzm_cache_service {
    uint32_t version;
    uint32_t size;
    void (*dcache_clean)(uint32_t address, uint32_t length);
    void (*icache_invalidate)(uint32_t address, uint32_t length);
    /* V3 operations reject a range not owned by the supplied owner. */
    int (*dcache_clean_owned)(uint32_t owner, uint32_t address, uint32_t length);
    int (*dcache_invalidate_owned)(uint32_t owner, uint32_t address,
                                   uint32_t length);
    int (*instruction_sync_owned)(uint32_t owner, uint32_t address,
                                  uint32_t length);
    /* Appended (V3.1, size-gated): clean and invalidate any range of board
     * DDR in every L1 and the shared L2, so the next read comes from memory.
     * It needs no owner because nothing dirty is lost.  Returns 0 for a range
     * outside board DDR. */
    int (*dcache_flush)(uint32_t address, uint32_t length);
} zzm_cache_service_t;

typedef struct zzm_reclaim_service {
    uint32_t version;
    uint32_t size;
    uint32_t (*release_owner)(uint32_t owner);
    int (*create_owner)(uint32_t module_id, uint32_t owner_class,
                        uint32_t parent_owner, uint32_t quota,
                        uint32_t *owner_out);
    uint32_t (*close_owner)(uint32_t owner);
    uint32_t (*force_reclaim)(uint32_t owner);
    uint32_t (*owner_refcount)(uint32_t owner);
    void (*quarantine_owner)(uint32_t owner);
} zzm_reclaim_service_t;

typedef struct zzm_host_window {
    uint32_t arm_address;
    uint32_t board_offset;
    uint32_t bytes;
    uint32_t attributes;
    uint32_t generation;
} zzm_host_window_t;

typedef struct zzm_host_window_service {
    uint32_t version;
    uint32_t size;
    int (*alloc)(uint32_t owner, uint32_t bytes, uint32_t alignment,
                 zzm_host_window_t *out);
    int (*free)(uint32_t owner, uint32_t arm_address, uint32_t generation);
} zzm_host_window_service_t;

typedef struct zzm_palette_service {
    uint32_t version;
    uint32_t size;
    uint32_t (*generation)(void);
    int (*snapshot)(uint32_t entries[256], uint32_t *generation);
    uint32_t (*lookup)(uint32_t index);
} zzm_palette_service_t;

typedef struct zzm_app_gl_host_service {
    uint32_t version;
    uint32_t size;
    void (*api_enter)(void);
    void (*api_leave)(void);
    int (*bound_display)(uint32_t *width, uint32_t *height, uint32_t *pitch,
                         uint32_t *format, uint32_t *card_front,
                         uint32_t *card_back);
    int (*flip_bound)(uint32_t generation);
    int (*flip_idle)(uint32_t generation);
    uint32_t (*generation)(void);
    int (*display_layout)(uint32_t *layout);
    int (*display_latest)(void);
    int (*stop_requested)(void);
    void (*yield_wait)(void);
    /* Blocks the calling app thread until the bound display's last flip is
     * acknowledged, as a wait the core-1 service pass wakes.  0 when idle;
     * nonzero for a stale generation, a stop or a lost display. */
    int (*wait_flip)(uint32_t generation);
    /*
     * V4.1: zero-copy presentation on the LATEST (mailbox) display. A
     * module checks the version and size before using these fields. With
     * an older table it presents by copy. Each call rejects a stale generation.
     *
     * mailbox_buffers: the display's three buffers (front, back and spare as
     *   opened) and the byte size of one.
     * mailbox_owned: the buffers the app may write now (the back buffer and
     *   the spare; 0 for an absent one), read under the mailbox lock.
     * mailbox_present: submits an owned buffer as the pending frame.  With
     *   ZZM_DISPLAY_PRESENT_NO_DIRTY the caller guarantees that no CPU cache
     *   holds a dirty line of the buffer and no cache clean is done.  A
     *   buffer that is not owned is refused.
     * mailbox_lease: reserve the buffers for direct GL, or release the
     *   reservation after draining RasterIX. Ordinary display flip and
     *   close return busy while the lease is held.
     */
    int (*mailbox_buffers)(uint32_t generation, uint32_t buffers[3],
                           uint32_t *bytes);
    int (*mailbox_owned)(uint32_t generation, uint32_t *back, uint32_t *spare);
    int (*mailbox_present_v4_1)(uint32_t generation, uint32_t address,
                                uint32_t flags);
    int (*mailbox_lease)(uint32_t generation, int acquire);
    /* V4.2: AAR_OK transfers a nonzero frame ID to the display service.
     * An error leaves the module responsible for finishing the ID.
     * Zero submits without feedback. */
    int (*mailbox_present)(uint32_t generation, uint32_t address,
                           uint32_t flags, uint64_t frame_id);
    int (*flip_bound_tracked)(uint32_t generation, uint64_t frame_id);
    /* Finish a still module-owned ID as unconfirmed for the given reason. */
    void (*finish_tracked)(uint32_t generation, uint64_t frame_id,
                           uint32_t reason);
    /* Run one nonblocking module presentation step with its app selected.
     * Only the core-1 system thread may enter the callback. */
    int (*poll_present)(uint32_t generation, int (*poll)(void));
    /* V4.3: SVC operations the resident can safely marshal. */
    uint32_t svc_gl_flags;
} zzm_app_gl_host_service_t;
#define ZZM_APP_GL_SVC_DISPLAY_LISTS 1U
#define ZZM_APP_GL_SVC_PIXELS 2U
#define ZZM_DISPLAY_PRESENT_NO_DIRTY 1U

typedef struct zzm_profile_service {
    uint32_t version;
    uint32_t size;
    int (*register_counter)(uint32_t module_id, const char *name,
                            uint32_t *counter_out);
    uint64_t (*sample_time_us)(void);
    int (*sample_counter)(uint32_t counter, uint64_t *value_out);
    int (*snapshot)(uint32_t module_id, void *out, uint32_t *bytes_inout);
} zzm_profile_service_t;

/*
 * The scheduler/mailbox host provides this table.  The module supplies only
 * descriptor bytes and its registered MiniGL operation table; it never
 * reaches into the mailbox reservation or installs a raw interrupt target.
 */
typedef struct zzm_transport_service {
    uint32_t version;
    uint32_t size;
    int (*publish_descriptor)(uint32_t module_id, const void *descriptor,
                              uint32_t descriptor_bytes);
    void (*retract_descriptor)(uint32_t module_id);
    int (*install_doorbell)(uint32_t module_id);
    void (*remove_doorbell)(uint32_t module_id);
    void (*publish_capabilities)(uint32_t module_id, uint32_t capabilities);
} zzm_transport_service_t;

typedef struct zzm_graphics_hw_caps {
    uint32_t has_rasterix_ef;
    uint32_t rasterix_csr_abi_major;
    uint32_t rasterix_csr_abi_minor;
    uint32_t afi3_ready;
    uint32_t pl330_available;
} zzm_graphics_hw_caps_t;

/*
 * The scheduler/hardware host owns MMU attributes, AFI3 setup, RasterIX
 * image selection, and PL330 arbitration. A module receives no raw MMIO
 * address and validates `caps` before using any optional RasterIX path.
 */
typedef struct zzm_graphics_hw_service {
    uint32_t version;
    uint32_t size;
    int (*caps)(zzm_graphics_hw_caps_t *out);
    int (*csr_read)(uint32_t offset, uint32_t *value_out);
    int (*csr_write)(uint32_t offset, uint32_t value);
    int (*fifo_read)(uint32_t offset, uint32_t *value_out);
    int (*fifo_write)(uint32_t offset, uint32_t value);
    int (*fifo_write_words)(const uint32_t *words, uint32_t word_count);
    int (*pl330_claim)(uint32_t owner, uint32_t *channel_out);
    int (*pl330_start)(uint32_t channel, uint32_t source_address,
                       uint32_t bytes);
    int (*pl330_start_async)(uint32_t channel, uint32_t source_address,
                             uint32_t bytes);
    int (*pl330_retire)(uint32_t channel);
    void (*pl330_abort)(uint32_t channel);
    void (*pl330_release)(uint32_t channel);
    void (*barrier)(void);
    /* Appended optional callbacks; size-gate before use with V3 modules. */
    int (*pl330_complete)(uint32_t channel);
    int (*pl330_start_nonblocking)(uint32_t channel, uint32_t source_address,
                                   uint32_t bytes);
    int (*pl330_abort_nonblocking)(uint32_t channel);
    /* Core 1 publishes a committed RasterIX fence for core-0 reset safety. */
    void (*publish_fence)(uint32_t address, uint32_t sequence);
} zzm_graphics_hw_service_t;

/* Core 1 only; see native_present.h. begin returns the page to draw the next
 * frame of the visible bitmap `front` into, or 0 for the bitmap itself; the
 * frame must write all of it. submit shows a finished page. settle comes before
 * any other access to a range of card memory, end when a context closes. */
typedef struct zzm_native_present_service {
    uint32_t version;
    uint32_t size;
    uint32_t (*begin)(uint32_t front, uint32_t pitch, uint32_t rows);
    void (*submit)(uint32_t page);
    void (*settle)(uint32_t address, uint32_t bytes);
    void (*end)(void);
    /* Added later; check size. Before submit, waits until the previous frame
     * is on display. */
    void (*wait_shown)(void);
} zzm_native_present_service_t;
typedef const void *(*zzm_get_service_fn)(uint32_t id, uint32_t min_version);

typedef struct zzm_services {
    uint32_t abi_version;
    uint32_t size;
    zzm_get_service_fn get_service;
    int (*register_ops)(uint32_t module_id, const void *ops, uint32_t ops_size);
    int (*register_service)(uint32_t module_id, uint32_t id, uint32_t version,
                            const void *interface, uint32_t interface_size);
} zzm_services_t;

typedef int (*zzm_init_fn)(const zzm_services_t *services);
typedef void (*zzm_fini_fn)(void);

const zzm_services_t *zzm_runtime_services(void);
const zzm_services_t *zzm_runtime_services_v3(void);
int zzm_runtime_register_ops(uint32_t module_id, const void *ops,
                             uint32_t ops_size);
void zzm_runtime_module_fault(uint32_t module_id, const char *reason);
uint32_t zzm_runtime_release_module(uint32_t module_id);
/* A quarantined owner can still be referenced by a failed device operation;
 * its card-pool blocks remain allocated until firmware restart. */
void zzm_runtime_quarantine_owner(uint32_t owner);
void zzm_runtime_quarantine_module(uint32_t module_id);
/* Core 0 only, while core 1 is halted and cannot hold heap_lock. */
void zzm_runtime_reset_heap_lock(void);
int zzm_runtime_quota_available(uint32_t memory_class, uint32_t quota);

/* libzzm_rt public module-side binding and context API. */
int zzm_rt_bind(const zzm_services_t *services, uint32_t module_id,
                uint32_t memory_class, uint32_t quota);
const void *zzm_rt_get_service(uint32_t id, uint32_t min_version);
void zzm_rt_set_context(uint32_t owner, uint32_t memory_class, uint32_t quota);
void zzm_rt_get_context(zzm_allocation_context_t *out);
void zzm_rt_log(const char *message);
void zzm_rt_fault(const char *reason);
/* memalign() with memory attributes; 0 when the firmware has no such service,
 * refuses the attribute, or has no memory. Release with free(). */
void *zzm_rt_memalign_attr(size_t alignment, size_t bytes, uint32_t attributes);
void zzm_rt_dcache_clean(uint32_t address, uint32_t length);
void zzm_rt_dcache_invalidate(uint32_t address, uint32_t length);
/* 0 when the firmware has no dcache_flush (cache service before V3.1) or
 * refuses the range; nothing was done then. */
int zzm_rt_dcache_flush(uint32_t address, uint32_t length);
int zzm_rt_dcache_clean_owned(uint32_t owner, uint32_t address,
                               uint32_t length);
void zzm_rt_barrier(void);
uint64_t zzm_rt_time_us(void);
void zzm_rt_quarantine_owner(uint32_t owner);

/* Codec plug-in contracts. Payload addresses are card addresses; formats are
 * intentionally fixed to 8-bit 4:2:0 video and interleaved signed PCM. */
typedef struct zzm_packet {
    const uint8_t *data;
    uint32_t bytes;
    uint64_t pts90k;
    uint32_t flags;
} zzm_packet_t;
typedef struct zzm_video_frame {
    uint8_t *plane[3];
    uint32_t stride[3];
    uint32_t width;
    uint32_t height;
    uint64_t pts90k;
} zzm_video_frame_t;
typedef struct zzm_video_decoder_service {
    uint32_t version, size;
    int (*decode)(void *decoder, const zzm_packet_t *, zzm_video_frame_t *);
    int (*flush)(void *decoder, zzm_video_frame_t *);
    void (*seek_reset)(void *decoder);
} zzm_video_decoder_service_t;
typedef struct zzm_audio_decoder_service {
    uint32_t version, size, sample_rate, channels;
    int (*decode)(void *decoder, const zzm_packet_t *, int16_t *, uint32_t *);
    int (*flush)(void *decoder, int16_t *, uint32_t *);
    void (*seek_reset)(void *decoder);
} zzm_audio_decoder_service_t;
typedef struct zzm_demuxer_service {
    uint32_t version, size;
    int (*probe)(const uint8_t *, uint32_t);
    int (*open)(void *demuxer, const void *, uint32_t);
    int (*read_packet)(void *demuxer, zzm_packet_t *);
    int (*seek)(void *demuxer, uint64_t pts90k);
} zzm_demuxer_service_t;
#endif
