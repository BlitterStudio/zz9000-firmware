/*
 * Code regions (AAR_GROUP_CODEGEN, spec 8.10) on the real commit ledger and
 * address space: the two views of a DUAL region and their section bits, the
 * single view of an RWX region, where the views sit in the private window,
 * the heap stopping below them, accounting against the ledger and the
 * private limit, the region count, synchronisation and its range checks,
 * code_free, and the retire of an app that still holds regions. The cache
 * and TLB operations are the host model's counters in zzapp_as.c.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "aar/app.h"
#include "aar_note_image.h"
#include "card_pool.h"
#include "host_card_pool.h"
#include "xil_cache.h"
#include "zzapp_as.h"
#include "zzapp_rec.h"
#include "zzapp_runtime.h"
#include "loader_feed.h"

#define MIB (1u << 20)

int smp_cpu_id(void) { return 0; }
void smp_raw_spin_lock(volatile uint32_t *word) { *word = 1U; }
int smp_raw_spin_try_lock(volatile uint32_t *word)
{
    if (*word)
        return 0;
    *word = 1U;
    return 1;
}
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t state) { (void)state; }
void smp_raw_spin_unlock(volatile uint32_t *word) { *word = 0U; }
struct xil_cache_mock_state g_xil_cache_mock;

extern unsigned zzapp_as_test_tlb_mva_invalidations;

/* ---- A services layer reduced to what the host calls. ------------------- */

static uint32_t selected;

uint32_t zzapp_services_current_pid(void) { return selected; }
int zzapp_services_select_pid(uint32_t pid) { selected = pid; return 1; }
int zzapp_services_take_start(uint32_t *argc)
{
    (void)argc;
    return 0;
}
int zzapp_services_start_entered(uint32_t generation)
{
    (void)generation;
    return AAR_OK;
}
void zzapp_services_note_refusal(uint32_t reason) { (void)reason; }
void zzapp_services_on_reset(void) {}

static unsigned card_allocs;

uint32_t zzapp_test_card_alloc(uint32_t bytes, uint32_t align,
                               uint32_t *serial)
{
    (void)bytes;
    (void)align;
    *serial = ++card_allocs;
    return 0x0a000000u + card_allocs * 0x10000u;
}

void zzapp_test_card_free(uint32_t card, uint32_t serial)
{
    (void)card;
    (void)serial;
}

/* ---- A loaded app. ------------------------------------------------------- */

#define IMAGE_BYTES 0x200u
#define PHOFF 52u
#define LOAD_OFF 0x100u
#define DYN_OFF 0x0e0u
#define RELA_OFF 0x0d0u

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* One executable PT_LOAD, the AAR note with 1 MiB of private heap, and a
 * DT_RELA table with one relocation inside the segment. */
static void make_image(uint8_t image[IMAGE_BYTES])
{
    uint8_t *ph = image + PHOFF;

    memset(image, 0, IMAGE_BYTES);
    image[0] = 0x7f; image[1] = 'E'; image[2] = 'L'; image[3] = 'F';
    image[4] = 1; image[5] = 1; image[6] = 1;
    put16(image + 16, 3);                 /* ET_DYN */
    put16(image + 18, 40);                /* EM_ARM */
    put32(image + 24, LOAD_OFF);
    put32(image + 28, PHOFF);
    put32(image + 36, 0x05000400);       /* EABI 5, hard-float */
    put16(image + 40, 52);
    put16(image + 42, 32);
    put16(image + 44, 3);
    put16(image + 46, 40);
    put32(ph + 0, 1);                     /* PT_LOAD */
    put32(ph + 16, LOAD_OFF + 4U);
    put32(ph + 20, LOAD_OFF + 8U);
    put32(ph + 24, 1);                    /* PF_X */
    ph += 32;
    put32(ph + 0, 4);                     /* PT_NOTE */
    put32(ph + 4, TEST_NOTE_OFF);
    put32(ph + 16, TEST_NOTE_BYTES);
    ph += 32;
    put32(ph + 0, 2);                     /* PT_DYNAMIC */
    put32(ph + 4, DYN_OFF);
    put32(ph + 8, DYN_OFF);
    put32(ph + 16, 32);
    put32(ph + 20, 32);
    put32(ph + 24, 4);
    test_note_init(image + TEST_NOTE_OFF);
    test_note_set(image + TEST_NOTE_OFF, TEST_NOTE_W_MIN_HEAP_MIB, 1U);
    put32(image + RELA_OFF + 0, LOAD_OFF);
    put32(image + RELA_OFF + 4, 23);      /* R_ARM_RELATIVE */
    put32(image + RELA_OFF + 8, LOAD_OFF);
    put32(image + DYN_OFF + 0, 7);        /* DT_RELA */
    put32(image + DYN_OFF + 4, RELA_OFF);
    put32(image + DYN_OFF + 8, 8);        /* DT_RELASZ */
    put32(image + DYN_OFF + 12, 12);
    put32(image + DYN_OFF + 16, 9);       /* DT_RELAENT */
    put32(image + DYN_OFF + 20, 12);
}

static const aar_api *api;

/* A fresh card with room for the 64 MiB code limit. */
static void boot(void)
{
    host_card_pool_reset(320U << 20);
    zzapp_test_set_arena_apps(64U);
    zzapp_boot_init();
}

/* One loaded app, selected as the current one. */
static uint32_t load_app(void)
{
    uint8_t image[IMAGE_BYTES];
    uint32_t pid;
    int rc;

    pid = zzapp_test_admit();
    assert(pid != ZZAPP_PID_NONE);
    selected = pid;
    make_image(image);
    assert(zzapp_loader_begin() == AAR_OK);
    assert(test_loader_chunk(0, image, IMAGE_BYTES) == AAR_OK);
    do {
        rc = zzapp_loader_end();
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    assert(rc == AAR_OK);
    api = zzapp_api_table();
    assert(api->groups & AAR_GROUP_CODEGEN);
    return pid;
}

static uint32_t boot_and_load(void)
{
    boot();
    return load_app();
}

static zzapp_proc_t *proc(void)
{
    return zzapp_proc_slot(selected);
}

static uint32_t section(const void *va)
{
    return zzapp_as_l1(&proc()->as)[(uint32_t)(uintptr_t)va >> 20];
}

static uint32_t va32(const void *p)
{
    return (uint32_t)(uintptr_t)p;
}

/* Whether the app can reach `va` at all. */
static int user_mapped(const void *va)
{
    uint32_t phys;

    return zzapp_as_user_phys(&proc()->as, va32(va), &phys);
}

#define L1_SECTION_TYPE(d) ((d) & 3u)
#define L1_AP(d) (((d) >> 10) & 3u)
#define L1_XN(d) (((d) >> 4) & 1u)
#define L1_NG(d) (((d) >> 17) & 1u)
#define L1_FRAME(d) ((d) & 0xfff00000u)

static aar_info info_now(void)
{
    aar_info info;

    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    assert(api->info(&info) == AAR_OK);
    return info;
}

/* ---- The views ----------------------------------------------------------- */

static void test_dual_views(void)
{
    aar_code_region r;
    aar_heap_info heap;
    uint32_t ledger_free;
    uint32_t committed;
    unsigned fresh;
    uint32_t i;

    boot_and_load();
    ledger_free = zzapp_loader_pool_free();
    committed = proc()->memory.committed;
    fresh = zzapp_as_test_code_fresh;
    memset(&r, 0xa5, sizeof(r));
    assert(api->code_alloc(3u * MIB - 100u, AAR_CODE_DUAL, &r) == AAR_OK);
    assert(r.bytes == 3u * MIB && r.flags == AAR_CODE_DUAL &&
           r.reserved == 0u);
    assert(r.rw != r.rx);
    /* Both views are whole sections of the private window, past the heap's
     * break and clear of the alias range above. */
    assert(va32(r.rw) % MIB == 0u && va32(r.rx) % MIB == 0u);
    assert(va32(r.rw) >= ZZAPP_AS_WINDOW_BASE + proc()->heap_break);
    assert(va32(r.rw) + 3u * MIB <= va32(r.rx) ||
           va32(r.rx) + 3u * MIB <= va32(r.rw));
    assert(va32(r.rx) + 3u * MIB <= ZZAPP_AS_ALIAS_BASE);
    assert(va32(r.rw) + 3u * MIB <= ZZAPP_AS_ALIAS_BASE);
    for (i = 0u; i < 3u; i++) {
        uint32_t w = section((const uint8_t *)r.rw + i * MIB);
        uint32_t x = section((const uint8_t *)r.rx + i * MIB);

        /* rw: user read/write, never executable; rx: user read-only and
         * executable; both private to the app's ASID, the same frame. */
        assert(L1_SECTION_TYPE(w) == 2u && L1_SECTION_TYPE(x) == 2u);
        assert(L1_AP(w) == 3u && L1_XN(w) == 1u && L1_NG(w) == 1u);
        assert(L1_AP(x) == 2u && L1_XN(x) == 0u && L1_NG(x) == 1u);
        assert(L1_FRAME(w) == L1_FRAME(x));
    }
    /* The instruction cache holds nothing an earlier owner of the frames
     * left there. */
    assert(zzapp_as_test_code_fresh == fresh + 1u);
    /* Charged to the commit like heap, reported apart in aar_info. */
    assert(zzapp_loader_pool_free() == ledger_free - 3u * MIB);
    assert(api->heap_info(&heap) == AAR_OK);
    assert(heap.committed == committed + 3u * MIB);
    assert(info_now().code_used == 3u * MIB);
    assert(info_now().code_limit == 64u * MIB);
}

/* Frames that held data before come back zeroed. */
static void test_zeroed(void)
{
    aar_code_region r;
    uint8_t *frame;

    boot_and_load();
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, &r) == AAR_OK);
    frame = (uint8_t *)(uintptr_t)L1_FRAME(section(r.rx));
    memset(frame, 0xee, MIB);
    assert(api->code_free(&r) == AAR_OK);
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, &r) == AAR_OK);
    frame = (uint8_t *)(uintptr_t)L1_FRAME(section(r.rx));
    assert(frame[0] == 0u && frame[MIB / 2u] == 0u && frame[MIB - 1u] == 0u);
}

static void test_rwx_view(void)
{
    aar_code_region dual;
    aar_code_region r;
    uint32_t x;

    boot_and_load();
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, &dual) == AAR_OK);
    assert(api->code_alloc(2u * MIB, AAR_CODE_RWX, &r) == AAR_OK);
    assert(r.flags == AAR_CODE_RWX && r.bytes == 2u * MIB && r.rw == r.rx);
    x = section(r.rx);
    assert(L1_SECTION_TYPE(x) == 2u && L1_AP(x) == 3u && L1_XN(x) == 0u &&
           L1_NG(x) == 1u);
    /* No second view: the writable place of those slots stays unmapped. */
    assert(!user_mapped((const uint8_t *)dual.rw +
                        (va32(r.rx) - va32(dual.rx))));
    assert(info_now().code_used == 3u * MIB);
}

/* The first region claims the code areas: the heap can no longer grow into
 * them, and a heap already past their start refuses the region. */
static void test_heap_stops_below(void)
{
    aar_code_region r;
    uint64_t to_rw;

    boot_and_load();
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, &r) == AAR_OK);
    to_rw = va32(r.rw) - ZZAPP_AS_WINDOW_BASE - proc()->heap_break;
    assert(api->heap_grow(to_rw + MIB, NULL) == AAR_E_NOMEM);
    assert(api->heap_grow(MIB, NULL) == AAR_OK);

    boot_and_load();
    proc()->heap_break = ZZAPP_AS_ALIAS_BASE - ZZAPP_AS_WINDOW_BASE -
                         4u * MIB;
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, &r) == AAR_E_NOMEM);
    assert(info_now().code_used == 0u);
}

/* ---- Limits -------------------------------------------------------------- */

static void test_arguments_and_limits(void)
{
    aar_code_region r[ZZAPP_CODE_REGIONS + 1u];
    aar_code_region one;
    void *reused;
    uint32_t i;

    boot_and_load();
    assert(api->code_alloc(MIB, 0u, &one) == AAR_E_INVAL);
    assert(api->code_alloc(MIB, AAR_CODE_DUAL | AAR_CODE_RWX, &one) ==
           AAR_E_INVAL);
    assert(api->code_alloc(MIB, 4u, &one) == AAR_E_INVAL);
    assert(api->code_alloc(0u, AAR_CODE_DUAL, &one) == AAR_E_INVAL);
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, NULL) == AAR_E_INVAL);
    /* More than the code limit, alone or together. */
    assert(api->code_alloc(64u * MIB + 1u, AAR_CODE_DUAL, &one) ==
           AAR_E_NOMEM);
    assert(api->code_alloc((uint64_t)1 << 40, AAR_CODE_DUAL, &one) ==
           AAR_E_NOMEM);
    assert(api->code_alloc(40u * MIB, AAR_CODE_DUAL, &r[0]) == AAR_OK);
    assert(api->code_alloc(24u * MIB, AAR_CODE_RWX, &r[1]) == AAR_OK);
    assert(info_now().code_used == 64u * MIB);
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, &one) == AAR_E_NOMEM);
    assert(api->code_free(&r[0]) == AAR_OK);
    assert(api->code_free(&r[1]) == AAR_OK);
    assert(info_now().code_used == 0u);

    /* The region count: ZZAPP_CODE_REGIONS live regions, at least the
     * standard's minimum, then AAR_E_NOMEM with memory to spare. */
    assert(ZZAPP_CODE_REGIONS >= AAR_MIN_CODE_REGIONS);
    for (i = 0u; i < ZZAPP_CODE_REGIONS; i++)
        assert(api->code_alloc(MIB, AAR_CODE_DUAL, &r[i]) == AAR_OK);
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, &r[i]) == AAR_E_NOMEM);
    reused = r[3].rx;
    assert(api->code_free(&r[3]) == AAR_OK);
    assert(api->code_alloc(MIB, AAR_CODE_DUAL, &r[3]) == AAR_OK);
    assert(r[3].rx == reused);

    /* The private limit: the code limit shrinks to it, and the commit
     * left under it bounds a region. */
    boot_and_load();
    proc()->memory.limit = proc()->memory.committed + 2u * MIB;
    assert(info_now().code_limit == (proc()->memory.limit & ~(MIB - 1u)));
    assert(api->code_alloc(3u * MIB, AAR_CODE_DUAL, &one) == AAR_E_NOMEM);
    assert(api->code_alloc(2u * MIB, AAR_CODE_DUAL, &one) == AAR_OK);
}

/* ---- Synchronisation ----------------------------------------------------- */

static void test_sync(void)
{
    aar_code_region r;
    aar_code_region copy;
    const uint8_t *rx;
    uint32_t start;
    unsigned lines;
    unsigned whole;

    boot_and_load();
    assert(api->code_alloc(2u * MIB, AAR_CODE_DUAL, &r) == AAR_OK);
    rx = (const uint8_t *)r.rx;

    /* A translated block: the 32-byte lines it touches, by MVA, from its
     * first line on. */
    lines = zzapp_as_test_code_mva_lines;
    whole = zzapp_as_test_code_whole_syncs;
    start = va32(rx) + 0x43u;
    assert(api->code_sync(rx + 0x43u, 100u) == AAR_OK);
    assert(zzapp_as_test_code_mva_lines - lines ==
           ((start + 99u) >> 5) - (start >> 5) + 1u);
    assert(zzapp_as_test_code_first_line == (start & ~31u));
    assert(zzapp_as_test_code_last_line == ((start + 99u) & ~31u));
    assert(zzapp_as_test_code_whole_syncs == whole);
    assert(api->code_sync(rx + 2u * MIB - 4u, 4u) == AAR_OK);

    /* Only inside the executable view of one live region. */
    lines = zzapp_as_test_code_mva_lines;
    assert(api->code_sync(rx, 0u) == AAR_E_INVAL);
    assert(api->code_sync(NULL, 4u) == AAR_E_INVAL);
    assert(api->code_sync(r.rw, 16u) == AAR_E_INVAL);
    assert(api->code_sync(rx + 2u * MIB - 4u, 8u) == AAR_E_INVAL);
    assert(api->code_sync(rx + 2u * MIB, 4u) == AAR_E_INVAL);
    assert(api->code_sync(rx - 4u, 8u) == AAR_E_INVAL);
    assert(api->code_sync(rx, (uint64_t)1 << 32) == AAR_E_INVAL);
    assert(zzapp_as_test_code_mva_lines == lines);

    /* A long range takes the whole-cache path. */
    assert(api->code_sync(rx, ZZAPP_AS_CODE_SYNC_WHOLE_BYTES) == AAR_OK);
    assert(zzapp_as_test_code_whole_syncs == whole + 1u);
    assert(zzapp_as_test_code_mva_lines == lines);

    /* sync_all names a live region by its rx base. */
    assert(api->code_sync_all(&r) == AAR_OK);
    assert(zzapp_as_test_code_whole_syncs == whole + 2u);
    copy = r;
    copy.rx = (uint8_t *)r.rx + 4096u;
    assert(api->code_sync_all(&copy) == AAR_E_INVAL);
    assert(api->code_sync_all(NULL) == AAR_E_INVAL);
    copy = r;
    assert(api->code_free(&r) == AAR_OK);
    assert(api->code_sync_all(&copy) == AAR_E_INVAL);
    assert(api->code_sync(copy.rx, 4u) == AAR_E_INVAL);
}

/* ---- Free and retire ----------------------------------------------------- */

static void test_free(void)
{
    aar_code_region r;
    aar_code_region copy;
    aar_code_region zero;
    uint32_t ledger_free;
    uint32_t committed;
    unsigned tlb;

    boot_and_load();
    ledger_free = zzapp_loader_pool_free();
    committed = proc()->memory.committed;
    assert(api->code_alloc(2u * MIB, AAR_CODE_DUAL, &r) == AAR_OK);
    copy = r;
    tlb = zzapp_as_test_tlb_mva_invalidations;
    assert(api->code_free(&r) == AAR_OK);
    memset(&zero, 0, sizeof(zero));
    assert(memcmp(&r, &zero, sizeof(r)) == 0);
    /* Both views are gone from the tables and from the TLB. */
    assert(!user_mapped(copy.rw) && !user_mapped(copy.rx));
    assert(!user_mapped((const uint8_t *)copy.rx + MIB));
    assert(zzapp_as_test_tlb_mva_invalidations > tlb);
    assert(zzapp_loader_pool_free() == ledger_free);
    assert(proc()->memory.committed == committed);
    assert(info_now().code_used == 0u);
    /* Not a live region any more, or never one. */
    assert(api->code_free(&copy) == AAR_E_INVAL);
    copy.rx = (uint8_t *)copy.rx + MIB;
    assert(api->code_free(&copy) == AAR_E_INVAL);
    assert(api->code_free(NULL) == AAR_E_INVAL);
}

/* An app that ends with regions live gives every frame back. */
static void test_retire_returns_frames(void)
{
    aar_code_region a;
    aar_code_region b;
    uint32_t pool_used;
    uint32_t ledger_free;
    uint32_t pid;

    boot();
    pool_used = host_card_pool_used();
    ledger_free = zzapp_loader_pool_free();
    pid = load_app();
    assert(api->code_alloc(5u * MIB, AAR_CODE_DUAL, &a) == AAR_OK);
    assert(api->code_alloc(3u * MIB, AAR_CODE_RWX, &b) == AAR_OK);
    assert(zzapp_rec_retire(pid) == 1);
    assert(host_card_pool_used() == pool_used);
    assert(zzapp_loader_pool_free() == ledger_free);
}

int main(void)
{
    test_dual_views();
    test_zeroed();
    test_rwx_view();
    test_heap_stops_below();
    test_arguments_and_limits();
    test_sync();
    test_free();
    test_retire_returns_frames();
    printf("code regions: ok\n");
    return 0;
}
