#include "webm_module_alloc.h"

#include <stdlib.h>

#include "sdk_smp_lock.h"

#ifdef __arm__
int smp_cpu_id(void)
{
    uint32_t id;

    __asm__ volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(id));
    return (int)(id & 3U);
}
#endif

void webm_module_set_owner(uint32_t owner)
{
    zzm_allocation_context_t allocation;

    zzm_rt_get_context(&allocation);
    zzm_rt_set_context(owner, allocation.memory_class, allocation.quota);
}

/* Blocks of 2 MB or more (1080p VP9 frames) get their own regions; the
 * rest of the decoder shares 4 MB ones. */
#define WEBM_HEAP_REGION (4U * 1024U * 1024U)
/* 1080p VP9 measured on host: 21 MB live for a typical libvpx stream
 * (5 of libvpx's 12 frame buffers); all 12 in use is about 46 MB. */
#define WEBM_HEAP_LIMIT (64U * 1024U * 1024U)

static uint32_t runtime_region_alloc(void *context, uint32_t bytes, uint32_t owner)
{
    (void)context;
    webm_module_set_owner(owner);
    return (uint32_t)(uintptr_t)malloc(bytes);
}

static int runtime_region_free(void *context, uint32_t address, uint32_t owner)
{
    (void)context;
    (void)owner;
    free((void *)(uintptr_t)address);
    return 1;
}

void webm_module_heap_init(struct sdk_vorbis_heap *heap, uint32_t owner)
{
    sdk_vorbis_heap_init(heap, WEBM_HEAP_REGION, WEBM_HEAP_LIMIT, owner);
    sdk_vorbis_heap_set_region_ops(heap, runtime_region_alloc, runtime_region_free,
                                   0);
}
