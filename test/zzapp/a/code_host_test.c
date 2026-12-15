/*
 * Code regions in the host harness, where an app runs natively: the two
 * views of a DUAL region are the same memory, an RWX region is one view
 * that takes writes, the commit is counted as heap growth counts it, and a
 * released record gives its regions back.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "aar/app.h"
#include "zzapp_rec.h"
#include "zzapp_runtime.h"

#define MIB (1u << 20)

uint32_t zzapp_test_card_alloc(uint32_t bytes, uint32_t align,
                               uint32_t *serial)
{
    static uint32_t next = 0x03400000u;
    uint32_t card = (next + align - 1u) & ~(align - 1u);

    next = card + ((bytes + 4095u) & ~4095u);
    *serial = 1u;
    return card;
}

void zzapp_test_card_free(uint32_t card, uint32_t serial)
{
    (void)card;
    (void)serial;
}

static const aar_api *api;

static void reset(void)
{
    static int booted;
    zzapp_proc_t *proc;

    if (booted)
        zzapp_loader_release();
    booted = 1;
    zzapp_boot_init();
    assert(zzapp_test_admit() != ZZAPP_PID_NONE);
    assert(zzapp_loader_begin() == AAR_OK);
    api = zzapp_api_table();
    proc = zzapp_proc_slot(0);
    proc->memory.committed = 2u * MIB;
    proc->memory.limit = 128u * MIB;
}

static uint32_t committed(void)
{
    aar_heap_info heap;

    assert(api->heap_info(&heap) == AAR_OK);
    return (uint32_t)heap.committed;
}

int main(void)
{
    aar_code_region dual;
    aar_code_region rwx;
    volatile uint8_t *w;
    volatile const uint8_t *x;

    reset();
    assert(api->code_alloc(2u * MIB, AAR_CODE_DUAL, &dual) == AAR_OK);
    assert(dual.rw != dual.rx && dual.bytes == 2u * MIB);
    assert(committed() == 4u * MIB);
    w = dual.rw;
    x = dual.rx;
    assert(x[0] == 0u && x[2u * MIB - 1u] == 0u);
    w[17] = 0x5a;
    w[2u * MIB - 1u] = 0xa5;
    assert(x[17] == 0x5a && x[2u * MIB - 1u] == 0xa5);
    assert(api->code_sync(dual.rx, 64u) == AAR_OK);
    assert(api->code_sync(dual.rw, 64u) == AAR_E_INVAL);

    assert(api->code_alloc(MIB, AAR_CODE_RWX, &rwx) == AAR_OK);
    assert(rwx.rw == rwx.rx);
    ((volatile uint8_t *)rwx.rw)[3] = 0x42;
    assert(((volatile const uint8_t *)rwx.rx)[3] == 0x42);
    assert(committed() == 5u * MIB);

    /* A descriptor kept inside the memory it frees is refused: it is
     * zeroed after the views are gone. */
    {
        aar_code_region *inside = (aar_code_region *)((uint8_t *)dual.rw + 64);
        aar_code_region *inside_rwx =
            (aar_code_region *)((uint8_t *)rwx.rw + MIB - sizeof(rwx));

        *inside = dual;
        assert(api->code_free(inside) == AAR_E_INVAL);
        *inside_rwx = rwx;
        assert(api->code_free(inside_rwx) == AAR_E_INVAL);
        assert(committed() == 5u * MIB);
        /* In the other region's memory it is fine. */
        *inside = rwx;
        assert(api->code_free(inside) == AAR_OK);
        assert(inside->rx == NULL && committed() == 4u * MIB);
    }

    /* A freed region's memory is zeroed when it is handed out again. */
    assert(api->code_free(&dual) == AAR_OK);
    assert(committed() == 2u * MIB);
    assert(api->code_alloc(2u * MIB, AAR_CODE_DUAL, &dual) == AAR_OK);
    x = dual.rx;
    assert(x[17] == 0u && x[2u * MIB - 1u] == 0u);

    /* The released record keeps nothing: a new app on it starts empty. */
    reset();
    assert(zzapp_proc_code_used() == 0u);
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, &dual) == AAR_OK);
    assert(committed() == 3u * MIB);
    printf("code regions in the host harness: ok\n");
    return 0;
}
