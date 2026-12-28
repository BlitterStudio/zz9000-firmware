/*
 * PIE ELF loader for the trusted ARM apps, one loader state per process
 * record.
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Relocations come from PT_DYNAMIC, so an image without section headers
 * loads: DT_REL/DT_RELSZ/DT_RELENT (8-byte entries, the addend is the word at
 * the target) and DT_RELA/DT_RELASZ/DT_RELAENT (12-byte entries, the addend is
 * in the entry), R_ARM_RELATIVE only, and from API minor 8
 * DT_RELR/DT_RELRSZ/DT_RELRENT (a packed table of 4-byte address and bitmap
 * words, the addend is the word at the target). The relocated word is addend
 * + load_bias. DT_NEEDED, a PLT relocation table and any other relocation
 * type are refused.
 *
 * The tables lie in the file bytes of a PT_LOAD segment, so they are in the
 * image frames once the file is in. LOAD_END walks them there twice, in
 * bounded slices: once to validate every entry, once (after the frames are
 * mapped) to apply them. Nothing is copied out, so the number of
 * relocations is bounded by the image alone.
 */
#if defined(ZZAPP_HOST_TEST) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aar/app.h"
#include "zzapp_proto.h"
#include "zzapp_state.h"
#include "zzapp_runtime.h"
#include "zzapp_rec.h"
#include "zzapp_xport.h"

#define EM_ARM                 40u
#define ET_DYN                 3u
#define PT_LOAD                1u
#define PT_INTERP              3u
#define PT_NOTE                4u
#define PT_DYNAMIC             2u
#define PF_X                   1u
#define PF_W                   2u
#define PF_R                   4u
#define R_ARM_RELATIVE         23u
#define EF_ARM_EABIMASK        0xff000000u
#define EF_ARM_EABI_VER5       0x05000000u
#define EF_ARM_ABI_FLOAT_SOFT  0x200u
#define EF_ARM_ABI_FLOAT_HARD  0x400u
#define DT_NULL                0
#define DT_NEEDED              1
#define DT_PLTRELSZ            2
#define DT_RELA                7
#define DT_RELASZ              8
#define DT_RELAENT             9
#define DT_JMPREL              23
#define DT_REL                 17
#define DT_RELSZ               18
#define DT_RELENT              19
#define DT_RELRSZ              35
#define DT_RELR                36
#define DT_RELRENT             37
#define LOADER_REL_BYTES       8u
#define LOADER_RELA_BYTES      12u
#define LOADER_RELOC_REL       1u
#define LOADER_RELOC_RELA      2u
#define LOADER_RELOC_RELR      3u
#define LOADER_RELR_BYTES      4u
/* A RELR bitmap word covers this many words past the next address. */
#define LOADER_RELR_SPAN       31u
/* The first API minor whose image rules allow a RELR table (spec 2.2 rule 5). */
#define LOADER_RELR_MINOR      8u
/* Relocation tables in walking and applying order: REL, RELA, RELR. */
#define LOADER_RELOC_TABLES    3u
/* Entries read from the frames at a time: 768 bytes of system stack. */
#define LOADER_RELOC_BATCH     64u
#define ELF_NOTE_ALIGN         4u
#define ZZAPP_MAX_PHDR         32u
#define ZZAPP_MAX_SHDR         64u
#define ZZAPP_MAX_LOAD         4u

struct load_seg {
    uint32_t off;
    uint32_t vaddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
};

struct load_image {
    uint32_t entry;
    uint32_t stack_bytes;
    uint32_t note_flags;
    uint32_t min_heap_bytes;
    uint32_t image_end;
    uint32_t nseg;
    int unsupported_api;
    /* The note's api_minor_required. */
    uint32_t api_minor;
    /* Relocation tables found in PT_DYNAMIC, as virtual addresses inside the
     * file bytes of a PT_LOAD (0 bytes: none). */
    uint32_t rel_va;
    uint32_t rel_bytes;
    uint32_t rela_va;
    uint32_t rela_bytes;
    uint32_t relr_va;
    uint32_t relr_bytes;
    /* The relocations the RELR table holds, counted by the check pass. */
    uint32_t relr_relocs;
    struct load_seg seg[ZZAPP_MAX_LOAD];
};

static uint32_t image_proc_limit(void)
{
    uint32_t limit = zzapp_services_memory_limit();

    return limit != 0u && limit < ZZAPP_MEM_PRIVATE_WINDOW_BYTES ?
           limit : ZZAPP_MEM_PRIVATE_WINDOW_BYTES;
}

static int image_commit_fits_limit(const struct load_image *img)
{
    uint32_t image = (img->image_end + ZZAPP_MEM_FRAME_BYTES - 1u) &
                     ~(ZZAPP_MEM_FRAME_BYTES - 1u);
    uint32_t stack = (img->stack_bytes + ZZAPP_MEM_FRAME_BYTES - 1u) &
                     ~(ZZAPP_MEM_FRAME_BYTES - 1u);

    return image + stack + img->min_heap_bytes <= image_proc_limit();
}

/* Defined in zzapp_host.c. The loader does not own the lifecycle words. */
void zzapp_loader_bound(uint32_t card, uint8_t *mem, uint32_t owner,
                        uint32_t generation);
void zzapp_loader_unbound(void);
void zzapp_loader_unbound_resources(void);
uint32_t zzapp_loader_generation(void);
uint32_t zzapp_loader_state(void);
void zzapp_loader_set_state(uint32_t state);
int zzapp_loader_set_image(uint32_t entry, uint32_t image_end,
                           uint32_t stack_bytes, uint32_t note_flags,
                           uint32_t min_heap_bytes);
int zzapp_loader_have_image(void);

/* Where the file bytes of one PT_LOAD go while the image streams in. */
struct load_place {
    uint32_t off;
    uint32_t vaddr;
    uint32_t filesz;
};

/* What LOAD_CHUNK does with the next chunk (loader_slot.load_phase). */
enum loader_load_phase {
    /* Collecting the head buffer: the ELF header and program headers. */
    LOADER_LOAD_HEAD = 0,
    /* Headers in: the next pass allocates the image frames and side buffer. */
    LOADER_LOAD_ALLOC,
    /* The next pass copies the head bytes received so far to their places. */
    LOADER_LOAD_FLUSH,
    /* Each chunk is copied to its places. */
    LOADER_LOAD_STREAM,
    /* The image is refused already: later chunks are accepted and dropped. */
    LOADER_LOAD_DROP
};

struct loader_slot {
    uint32_t card;
    /* The host harness's flat window; NULL on the card. */
    uint8_t *mem;
    uint32_t owner;
    uint32_t generation;
    /* Bytes received: the offset the next chunk must have. */
    uint32_t file_end;
    uint32_t back;
    uint32_t back_owner;
    int ready;
    /* The first ZZAPP_LOAD_HEAD_BYTES of the file (head_len of them in), from
     * LOAD_BEGIN until LOAD_END completes or the load ends. */
    uint8_t *head;
    uint32_t head_len;
    /* PT_NOTE and PT_DYNAMIC contents the frames do not hold (side_regions). */
    uint8_t *side;
    uint32_t side_bytes;
    /* The image frames: whole MiB from window offset 0. */
    uint32_t image_span;
    /* A refusal decided while streaming (an AAR_E_* code), 0 for none. */
    int32_t forced;
    uint8_t load_phase;
    /* The image frames are allocated and receive the PT_LOAD file bytes. */
    uint8_t frames_ok;
    /* The segments can be placed (g_place holds them), whether or not the
     * memory for their frames could be had. */
    uint8_t placeable;
    uint8_t place_count;
    struct load_place place[ZZAPP_MAX_LOAD];
    /* Heap and stack frames to zero, and the progress through them. */
    uint32_t zero_frames;
    uint32_t zeroed_frames;
    uint32_t zero_offset;
    /* Image offset up to which the bytes no PT_LOAD wrote are zeroed. */
    uint32_t gap_cursor;
    uint32_t map_page;
    uint32_t map_flush_end;
    uint32_t map_tail;
    uint8_t map_phase;
    struct load_image image;
    /* Validation: table (0 DT_REL, 1 DT_RELA, 2 DT_RELR, 3 done) and entry
     * in it. */
    uint32_t reloc_entry;
    uint16_t reloc_section;
    uint8_t reloc_prepare_started;
    /* Application, the same way. */
    uint8_t reloc_apply_section;
    uint32_t reloc_apply;
    /* The RELR walks: the next address of the check and of the application,
     * whether the check has seen an address and whether its next address is
     * still inside the 32-bit space. */
    uint32_t relr_where;
    uint32_t relr_apply_where;
    uint8_t relr_have;
    uint8_t relr_where_ok;
    int image_prepared;
    /* Card clock for the load line: LOAD_BEGIN, the first LOAD_END pass,
     * the time in relocation passes and the LOAD_END passes. */
    uint64_t begin_us;
    uint64_t end_us;
    uint32_t check_us;
    uint32_t apply_us;
    uint32_t check_max_us;
    uint32_t apply_max_us;
    uint32_t end_passes;
};

/* The loader's state is the record's loader part: one per process record,
 * type stable. A bad index stops the caller (never "slot 0"). */
_Static_assert(sizeof(struct loader_slot) <= ZZAPP_REC_LOADER_BYTES,
               "loader state exceeds its block of the process record");
_Static_assert(_Alignof(struct loader_slot) <= 8u,
               "loader state alignment");

/* The card's clock in microseconds; the host harness has no use for it. */
static uint64_t loader_now_us(void)
{
#ifdef ZZAPP_HOST_TEST
    return 0U;
#else
    return zzapp_host_time_us();
#endif
}

static void loader_hard_fail(void)
{
#ifdef ZZAPP_HOST_TEST
    abort();
#else
    __builtin_trap();
#endif
}

static uint32_t loader_pid(void)
{
    return zzapp_services_current_pid();
}

static zzapp_rec_t *loader_rec_or_null(void)
{
    return zzapp_rec_by_pid(loader_pid());
}

static struct loader_slot *loader_part(void)
{
    zzapp_rec_t *rec = loader_rec_or_null();

    if (!rec)
        loader_hard_fail();
    return (struct loader_slot *)(void *)rec->loader.bytes;
}

#define g_card       (loader_part()->card)
#define g_mem        (loader_part()->mem)
#define g_owner      (loader_part()->owner)
#define g_file_end   (loader_part()->file_end)
#define g_head       (loader_part()->head)
#define g_head_len   (loader_part()->head_len)
#define g_side       (loader_part()->side)
#define g_side_bytes (loader_part()->side_bytes)
#define g_image_span (loader_part()->image_span)
#define g_forced     (loader_part()->forced)
#define g_load_phase (loader_part()->load_phase)
#define g_frames_ok  (loader_part()->frames_ok)
#define g_placeable  (loader_part()->placeable)
#define g_place_count (loader_part()->place_count)
#define g_place      (loader_part()->place)
#define g_gap_cursor (loader_part()->gap_cursor)
#define g_back       (loader_part()->back)
#define g_zero_frames (loader_part()->zero_frames)
#define g_zeroed_frames (loader_part()->zeroed_frames)
#define g_image      (loader_part()->image)
#define g_reloc_entry (loader_part()->reloc_entry)
#define g_reloc_apply (loader_part()->reloc_apply)
#define g_reloc_apply_section (loader_part()->reloc_apply_section)
#define g_reloc_section (loader_part()->reloc_section)
#define g_reloc_prepare_started (loader_part()->reloc_prepare_started)
#define g_relr_where (loader_part()->relr_where)
#define g_relr_apply_where (loader_part()->relr_apply_where)
#define g_relr_have  (loader_part()->relr_have)
#define g_relr_where_ok (loader_part()->relr_where_ok)
#define g_begin_us   (loader_part()->begin_us)
#define g_end_us     (loader_part()->end_us)
#define g_check_us   (loader_part()->check_us)
#define g_apply_us   (loader_part()->apply_us)
#define g_check_max_us (loader_part()->check_max_us)
#define g_apply_max_us (loader_part()->apply_max_us)
#define g_end_passes (loader_part()->end_passes)
#define g_image_prepared (loader_part()->image_prepared)
#define g_back_owner (loader_part()->back_owner)
#define g_generation (loader_part()->generation)
#define g_ready      (loader_part()->ready)
#define g_zero_offset (loader_part()->zero_offset)
#define g_map_page (loader_part()->map_page)
#define g_map_flush_end (loader_part()->map_flush_end)
#define g_map_tail (loader_part()->map_tail)
#define g_map_phase (loader_part()->map_phase)
#ifdef ZZAPP_HOST_TEST
/* Host harness only: the flat window that stands in for the app's private
 * memory, and the counters tests read. They are kept per record index, apart
 * from the record, which holds the production fields only. */
struct loader_host {
    uint8_t *host_mem;
    uint8_t *host_back;
    uint32_t host_zero_last_bytes;
    uint32_t host_work_last_bytes;
    uint32_t host_reloc_last_entries;
    uint32_t host_work_last_kind;
};
static struct loader_host g_loader_host[ZZAPP_REC_MAX_APPS];

static struct loader_host *loader_host_part(void)
{
    uint32_t pid = loader_pid();

    if (pid >= ZZAPP_REC_MAX_APPS || !zzapp_rec_by_pid(pid))
        loader_hard_fail();
    return &g_loader_host[pid];
}
#define g_host_mem   (loader_host_part()->host_mem)
#define g_host_back  (loader_host_part()->host_back)
#define HOST_CARD 0xc0000000u
#define g_host_zero_last_bytes (loader_host_part()->host_zero_last_bytes)
#define g_host_work_last_bytes (loader_host_part()->host_work_last_bytes)
#define g_host_reloc_last_entries \
    (loader_host_part()->host_reloc_last_entries)
#define g_host_work_last_kind (loader_host_part()->host_work_last_kind)
#endif

#ifdef ZZAPP_HOST_TEST
/* A new boot of the harness: forget every window left from earlier cases. */
static void loader_host_reset(void)
{
    uint32_t i;

    for (i = 0U; i < ZZAPP_REC_MAX_APPS; i++) {
        free(g_loader_host[i].host_mem);
        free(g_loader_host[i].host_back);
    }
    memset(g_loader_host, 0, sizeof(g_loader_host));
}
#endif

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static int range_ok(uint32_t off, uint32_t len, uint32_t limit)
{
    return len <= limit && off <= limit - len;
}

/* PF_* flags for the image page that starts at `page`: the union of every
 * PT_LOAD whose memory touches it. The SDK linker script packs .data right
 * after .text, so one page often holds code and data. Mapping each segment
 * with only its own flags let the later segment win, which made shared
 * code pages non-executable or shared data pages read-only.
 *
 * The heap (and argv) starts right after `image_end`, so the rest of the
 * page holding image_end is also writable. swquake's last PT_LOAD is a
 * read-only .rela.dyn, and its first malloc wrote into that page. */
uint32_t zzapp_loader_page_flags(const uint32_t (*segs)[3], uint32_t nseg,
                                 uint32_t image_end, uint32_t page)
{
    uint32_t flags = 0;
    uint32_t i;

    for (i = 0; i < nseg; i++) {
        uint32_t start = segs[i][0];
        uint32_t end = start + segs[i][1];

        if (segs[i][1] && start < page + 0x1000u && end > page)
            flags |= segs[i][2];
    }
    if (image_end > page && image_end < page + 0x1000u)
        flags |= PF_R | PF_W;
    return flags;
}

/* Loader service spans use XTime global-timer ticks. COUNTS_PER_SECOND is the
 * CPU clock divided by two, so the 666 MHz CPU's timer runs at about 333 MHz.
 * Loading swquake on the card, the longest pass of each kind was: zero
 * 138667 ticks (0.42 ms), copy 59571 (0.18 ms), map 159258 (0.48 ms),
 * relocation extraction 295814 (0.89 ms), relocation application 110622
 * (0.33 ms). Those copy passes moved 48 KiB from the old staging block;
 * a LOAD_CHUNK pass now copies at most one chunk (ZZAPP_CHUNK_MAX, 64 KiB)
 * from the load buffer to the image frames. Zero is limited to 32 KiB and
 * map to 96 KiB per pass. A map pass never splits inside a 4 KiB page:
 * every map bound is a multiple of the page size, so frame-boundary
 * splitting and image mapping still line up below the 1 MiB frame size. */
#ifndef ZZAPP_LOADER_ZERO_CHUNK_BYTES
#define ZZAPP_LOADER_ZERO_CHUNK_BYTES (32u * 1024u)
#endif
#ifndef ZZAPP_LOADER_MAP_CHUNK_BYTES
#define ZZAPP_LOADER_MAP_CHUNK_BYTES (96u * 1024u)
#endif
#define ZZAPP_LOADER_RELOC_CHUNK_ENTRIES 512U
#define ZZAPP_LOADER_RELOC_APPLY_CHUNK_ENTRIES 256U
/* Cortex-A9 L1 line: relocations within this distance share a flush. */
#define ZZAPP_LOADER_CACHE_LINE_BYTES 32u

/* LOAD_END after the image and its relocations are validated. */
enum loader_map_phase {
    LOADER_MAP_ALLOC = 0,  /* heap and stack frames, a pass of its own */
    LOADER_MAP_ZERO,       /* the heap and stack frames */
    LOADER_MAP_GAPS,       /* the image bytes no PT_LOAD wrote */
    LOADER_MAP_SETUP,
    LOADER_MAP_IMAGE,
    LOADER_MAP_TAIL
};

/* Loader pass kinds, recorded for the core-1 launcher perf attribution. */
#define ZZAPP_LOADER_WORK_ZERO   1u
#define ZZAPP_LOADER_WORK_COPY   2u
#define ZZAPP_LOADER_WORK_MAP    3u
#define ZZAPP_LOADER_WORK_RELOC  4u
#define ZZAPP_LOADER_WORK_APPLY  5u
#define ZZAPP_LOADER_WORK_ALLOC  6u

#if ZZAPP_PERF_COUNTERS || defined(ZZAPP_HOST_TEST)
static uint32_t worker_work_bytes;
static uint32_t worker_work_kind;

void zzapp_loader_work_begin_pass(void)
{
    worker_work_bytes = 0U;
    worker_work_kind = 0U;
}

uint32_t zzapp_loader_work_last_bytes(void)
{
    return worker_work_bytes;
}

uint32_t zzapp_loader_work_last_kind(void)
{
    return worker_work_kind;
}

static void loader_note_work(uint32_t bytes, uint32_t kind)
{
    worker_work_bytes = bytes;
    worker_work_kind = kind;
#ifdef ZZAPP_HOST_TEST
    g_host_work_last_bytes = bytes;
    g_host_work_last_kind = kind;
#endif
}
#else
void zzapp_loader_work_begin_pass(void)
{
}

uint32_t zzapp_loader_work_last_bytes(void)
{
    return 0U;
}

uint32_t zzapp_loader_work_last_kind(void)
{
    return 0U;
}

#define loader_note_work(bytes, kind) \
    do { (void)(bytes); (void)(kind); } while (0)
#endif

static void loader_note_relocs(uint32_t entries)
{
#ifdef ZZAPP_HOST_TEST
    g_host_reloc_last_entries = entries;
#else
    (void)entries;
#endif
}


static uint8_t *image_dst(uint32_t va, uint32_t *room);
static int zero_image_gaps(void);

#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
#include "card_pool.h"
#if !defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
#include "memorymap.h"
#include "xil_cache.h"
#include "xil_cache_l.h"
#else
typedef uintptr_t INTPTR;
/* Host build: L1 flush calls are recorded so tests can prove every
 * relocated word is flushed in the pass that writes it. */
#define ZZAPP_TEST_FLUSH_MAX 4096U
static struct {
    uintptr_t addr;
    uint32_t bytes;
} g_host_flush[ZZAPP_TEST_FLUSH_MAX];
static uint32_t g_host_flush_count;
static uint32_t g_host_flush_dropped;

static void host_note_flush(uintptr_t address, uint32_t bytes)
{
    if (g_host_flush_count < ZZAPP_TEST_FLUSH_MAX) {
        g_host_flush[g_host_flush_count].addr = address;
        g_host_flush[g_host_flush_count].bytes = bytes;
        g_host_flush_count++;
    } else {
        g_host_flush_dropped++;
    }
}

#define Xil_L1DCacheFlushRange(address, bytes) \
    host_note_flush((uintptr_t)(address), (uint32_t)(bytes))
#define Xil_ICacheInvalidateRange(address, bytes) ((void)(address), (void)(bytes))
#endif

static zzapp_mem_t g_app_memory;
static int g_app_memory_ready;

void zzapp_loader_memory_init(void)
{
#ifdef ZZAPP_HOST_TEST
    loader_host_reset();
#endif
    if (!g_app_memory_ready &&
        zzapp_mem_init(&g_app_memory, &card_pool) == 0) {
        zzapp_host_register_low_memory_callback(&g_app_memory);
        g_app_memory_ready = 1;
    }
}

/* Card pool blocks of this record's owner (the display back buffer). The
 * host harness backs the pool with real memory, as on the card. */
static uint32_t pool_alloc(uint32_t bytes, uint32_t owner)
{
    uint32_t addr;
#ifndef ZZAPP_HOST_TEST
    uint32_t end;
#endif

    addr = card_pool_alloc(&card_pool, bytes, owner);
    if (!addr)
        return 0;
#ifndef ZZAPP_HOST_TEST
    end = addr + bytes;
    if (end < addr || addr < CARD_POOL_PERMANENT_ADDRESS ||
        end > CARD_POOL_PERMANENT_END) {
        card_pool_free(&card_pool, addr, owner);
        return 0;
    }
#endif
    return addr;
}
#if defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST) && \
    !defined(ZZAPP_LOADER_REAL_AS_HOST_TEST)
static uint32_t g_host_mapping_calls;
static int host_as_create(zzapp_as_t *as, uint32_t pid)
{
    (void)as;
    (void)pid;
    g_host_mapping_calls++;
    return 0;
}
static void host_as_destroy(zzapp_as_t *as) { (void)as; }
static int host_as_map_frames(zzapp_as_t *as, uint32_t va,
                              const uint32_t *frames, uint32_t count)
{
    (void)as; (void)va; (void)frames; (void)count;
    return 0;
}
static int host_as_map_image(zzapp_as_t *as, uint32_t va, uint32_t pa,
                             uint32_t bytes, uint32_t permissions)
{
    (void)as; (void)va; (void)pa; (void)bytes; (void)permissions;
    return 0;
}
static int host_as_unmap_frames(zzapp_as_t *as, uint32_t va, uint32_t count)
{
    (void)as; (void)va; (void)count;
    return 0;
}
static int host_as_map_code(zzapp_as_t *as, uint32_t va,
                            const uint32_t *frames, uint32_t count,
                            uint32_t kind)
{
    (void)as; (void)va; (void)frames; (void)count; (void)kind;
    return 0;
}
#define zzapp_as_map_code host_as_map_code
#define zzapp_as_create host_as_create
#define zzapp_as_destroy host_as_destroy
#define zzapp_as_map_frames host_as_map_frames
#define zzapp_as_map_image host_as_map_image
#define zzapp_as_unmap_frames host_as_unmap_frames
#endif




static uint32_t loader_image_permissions(uint32_t flags)
{
    if (flags & PF_X)
        return (flags & PF_W) ? ZZAPP_AS_IMAGE_RWX : ZZAPP_AS_IMAGE_RX;
    return (flags & PF_W) ? ZZAPP_AS_IMAGE_RW : ZZAPP_AS_IMAGE_RO;
}

static int loader_section_has_flags(const uint32_t (*segs)[3], uint32_t nseg,
				    uint32_t image_end, uint32_t page,
				    uint32_t flags)
{
    uint32_t offset;

    for (offset = 0U; offset < ZZAPP_MEM_FRAME_BYTES; offset += 0x1000U)
        if (zzapp_loader_page_flags(segs, nseg, image_end, page + offset) !=
            flags)
            return 0;
    return 1;
}

/* The image frames, unzeroed, for the image span: a pass of its own while
 * LOAD_CHUNK streams. The ledger takes the process limit now; the heap and
 * stack follow at LOAD_END. */
static int alloc_image_frames(void)
{
    zzapp_proc_t *proc = zzapp_proc_slot(loader_pid());
    uint32_t frames = g_image_span >> 20;

    if (!g_app_memory_ready || !proc)
        return AAR_E_NOMEM;
    zzapp_mem_proc_init(&proc->memory, image_proc_limit());
    if (zzapp_mem_alloc_unzeroed(&g_app_memory, &proc->memory, frames,
                                 proc->image_frames))
        return AAR_E_NOMEM;
    proc->image_frame_count = frames;
    zzapp_xport_publish_private(loader_rec_or_null());
    return AAR_OK;
}

static uint8_t *image_dst(uint32_t va, uint32_t *room)
{
    zzapp_proc_t *proc = zzapp_proc_slot(loader_pid());
    uint32_t in_frame = va & (ZZAPP_MEM_FRAME_BYTES - 1u);

    *room = ZZAPP_MEM_FRAME_BYTES - in_frame;
    return (uint8_t *)(uintptr_t)(proc->image_frames[va >> 20] + in_frame);
}

/* Heap and stack frame `index` of the ones LOAD_END allocated. */
static uint32_t heap_stack_frame(const zzapp_proc_t *proc, uint32_t index)
{
    return index < proc->heap_frame_count ? proc->heap_frames[index] :
           proc->stack_frames[index - proc->heap_frame_count];
}

/* LOAD_END after the relocations are validated: the heap and stack frames (a
 * pass of their own), zeroing of those and of the image bytes no PT_LOAD
 * wrote, then the address space. The image frames hold the file bytes
 * already. */
static int map_loaded_image(const struct load_image *img)
{
    zzapp_proc_t *proc = zzapp_proc_slot(loader_pid());
    uint32_t image_frames = g_image_span >> 20;
    uint32_t stack_frames;
    uint32_t heap_frames;
    uint32_t refusal = 0U;

#if ZZAPP_PERF_COUNTERS || defined(ZZAPP_HOST_TEST)
    zzapp_loader_work_begin_pass();
#endif
#ifdef ZZAPP_HOST_TEST
    g_host_work_last_bytes = 0U;
    g_host_work_last_kind = 0U;
    g_host_zero_last_bytes = 0U;
#endif
    if (!g_app_memory_ready || !proc)
        return AAR_E_NOMEM;
    stack_frames = (img->stack_bytes + ZZAPP_MEM_FRAME_BYTES - 1u) >> 20;
    if (g_map_phase == LOADER_MAP_ALLOC) {
        heap_frames = img->min_heap_bytes / ZZAPP_MEM_FRAME_BYTES;
        if (stack_frames > ZZAPP_STACK_MAX_FRAMES ||
            image_frames + stack_frames + heap_frames > ZZAPP_MEM_MAX_FRAMES)
            return AAR_E_NOMEM;
        /* A heap the range cannot hold fails where the range is set up. */
        if (heap_frames > ZZAPP_RANGE_FRAMES - image_frames)
            goto failed;
        if ((heap_frames &&
             zzapp_mem_alloc_unzeroed(&g_app_memory, &proc->memory,
                                      heap_frames, proc->heap_frames)) ||
            zzapp_mem_alloc_unzeroed(&g_app_memory, &proc->memory,
                                     stack_frames, proc->stack_frames))
        {
            refusal = AAR_REASON_MEMORY;
            goto failed;
        }
        proc->heap_frame_count = heap_frames;
        proc->stack_frame_count = stack_frames;
        zzapp_xport_publish_private(loader_rec_or_null());
        g_zero_frames = heap_frames + stack_frames;
        g_zeroed_frames = 0U;
        g_zero_offset = 0U;
        g_gap_cursor = 0U;
        g_map_phase = LOADER_MAP_ZERO;
        /* Frame allocation can scale with the commit. Keep it out of the
         * first bounded zero slice and give it its own service pass. */
        loader_note_work(g_zero_frames * ZZAPP_MEM_FRAME_BYTES,
                         ZZAPP_LOADER_WORK_ALLOC);
        return ZZAPP_LOADER_IN_PROGRESS;
    }
    heap_frames = proc->heap_frame_count;
    if (g_map_phase == LOADER_MAP_ZERO) {
        if (g_zeroed_frames < g_zero_frames) {
            uint32_t count = ZZAPP_MEM_FRAME_BYTES - g_zero_offset;
            uint8_t *dst;

            if (count > ZZAPP_LOADER_ZERO_CHUNK_BYTES)
                count = ZZAPP_LOADER_ZERO_CHUNK_BYTES;
            dst = (uint8_t *)(uintptr_t)heap_stack_frame(proc,
                                                         g_zeroed_frames) +
                  g_zero_offset;
            memset(dst, 0, count);
            loader_note_work(count, ZZAPP_LOADER_WORK_ZERO);
#ifdef ZZAPP_HOST_TEST
            g_host_zero_last_bytes = count;
#endif
            g_zero_offset += count;
            if (g_zero_offset == ZZAPP_MEM_FRAME_BYTES) {
                g_zero_offset = 0U;
                g_zeroed_frames++;
            }
            return ZZAPP_LOADER_IN_PROGRESS;
        }
        g_map_phase = LOADER_MAP_GAPS;
    }
    if (g_map_phase == LOADER_MAP_GAPS) {
        if (zero_image_gaps() == ZZAPP_LOADER_IN_PROGRESS)
            return ZZAPP_LOADER_IN_PROGRESS;
        g_map_phase = LOADER_MAP_SETUP;
    }
    if (g_map_phase == LOADER_MAP_SETUP) {
        uint32_t stack_commit = stack_frames * ZZAPP_MEM_FRAME_BYTES;

        if (zzapp_as_create(&proc->as, loader_pid()))
            goto failed;
        proc->heap_base = image_frames * ZZAPP_MEM_FRAME_BYTES;
        proc->stack_top = zzapp_stack_top(stack_commit);
        proc->stack_base = proc->stack_top - stack_commit;
        if (proc->stack_base < ZZAPP_MEM_FRAME_BYTES)
            goto failed;
        proc->heap_limit = zzapp_heap_limit(stack_commit);
        if (proc->heap_base > proc->heap_limit ||
            heap_frames > (proc->heap_limit - proc->heap_base) /
                          ZZAPP_MEM_FRAME_BYTES)
            goto failed;
        proc->heap_start = proc->heap_base;
        proc->heap_break = proc->heap_base;
        if ((heap_frames &&
             zzapp_as_map_frames(&proc->as,
                                 ZZAPP_AS_WINDOW_BASE + proc->heap_base,
                                 proc->heap_frames, heap_frames)) ||
            zzapp_as_map_frames(&proc->as,
                                ZZAPP_AS_WINDOW_BASE + proc->stack_base,
                                proc->stack_frames, stack_frames))
            goto failed;
        g_map_page = 0U;
        g_map_flush_end = 0U;
        g_map_phase = LOADER_MAP_IMAGE;
        return ZZAPP_LOADER_IN_PROGRESS;
    }
    if (g_map_phase == LOADER_MAP_IMAGE) {
        uint32_t segs[ZZAPP_MAX_LOAD][3];
        uint32_t image_pages_end = (img->image_end + 0xfffU) & ~0xfffU;
        uint32_t scanned = 0U;
        uint32_t i;

        for (i = 0U; i < img->nseg; i++) {
            segs[i][0] = img->seg[i].vaddr;
            segs[i][1] = img->seg[i].memsz;
            segs[i][2] = (img->seg[i].flags & (PF_X | PF_W)) | PF_R;
        }
        if (g_map_page < g_map_flush_end) {
            uint32_t flags = zzapp_loader_page_flags(
                segs, img->nseg, img->image_end, g_map_page);
            uint32_t count = g_map_flush_end - g_map_page;
            uint8_t *address;

            if (count > ZZAPP_LOADER_MAP_CHUNK_BYTES)
                count = ZZAPP_LOADER_MAP_CHUNK_BYTES;
            address = (uint8_t *)(uintptr_t)(
                proc->image_frames[g_map_page >> 20] +
                (g_map_page & (ZZAPP_MEM_FRAME_BYTES - 1u)));
            Xil_L1DCacheFlushRange((INTPTR)(uintptr_t)address, count);
            if (flags & PF_X)
                Xil_ICacheInvalidateRange((INTPTR)(uintptr_t)address, count);
            g_map_page += count;
            loader_note_work(count, ZZAPP_LOADER_WORK_MAP);
            return ZZAPP_LOADER_IN_PROGRESS;
        }
        while (g_map_page < image_pages_end &&
               scanned < ZZAPP_LOADER_MAP_CHUNK_BYTES) {
            uint32_t flags = zzapp_loader_page_flags(
                segs, img->nseg, img->image_end, g_map_page);
            uint32_t count = 0U;
            uint8_t *address;

            if (flags == 0U) {
                g_map_page += 0x1000U;
                scanned += 0x1000U;
                continue;
            }
            if ((g_map_page & (ZZAPP_MEM_FRAME_BYTES - 1u)) == 0U &&
                g_map_page + ZZAPP_MEM_FRAME_BYTES <= image_pages_end &&
                loader_section_has_flags(segs, img->nseg, img->image_end,
                                         g_map_page, flags))
                count = ZZAPP_MEM_FRAME_BYTES;
            else
                while (g_map_page + count < image_pages_end &&
                       count < ZZAPP_LOADER_MAP_CHUNK_BYTES - scanned &&
                       (g_map_page + count) / ZZAPP_MEM_FRAME_BYTES ==
                           g_map_page / ZZAPP_MEM_FRAME_BYTES &&
                       zzapp_loader_page_flags(
                           segs, img->nseg, img->image_end,
                           g_map_page + count) == flags)
                    count += 0x1000U;
            if (zzapp_as_map_image(
                    &proc->as, ZZAPP_AS_WINDOW_BASE + g_map_page,
                    proc->image_frames[g_map_page >> 20] +
                        (g_map_page & (ZZAPP_MEM_FRAME_BYTES - 1u)),
                    count, loader_image_permissions(flags)))
                goto failed;
            if (count == ZZAPP_MEM_FRAME_BYTES) {
                g_map_flush_end = g_map_page + count;
                return ZZAPP_LOADER_IN_PROGRESS;
            }
            address = (uint8_t *)(uintptr_t)(
                proc->image_frames[g_map_page >> 20] +
                (g_map_page & (ZZAPP_MEM_FRAME_BYTES - 1u)));
            Xil_L1DCacheFlushRange((INTPTR)(uintptr_t)address, count);
            if (flags & PF_X)
                Xil_ICacheInvalidateRange((INTPTR)(uintptr_t)address, count);
            g_map_page += count;
            scanned += count;
        }
        loader_note_work(scanned, ZZAPP_LOADER_WORK_MAP);
        if (g_map_page < image_pages_end)
            return ZZAPP_LOADER_IN_PROGRESS;
        g_map_tail = image_pages_end;
        g_map_phase = LOADER_MAP_TAIL;
        return ZZAPP_LOADER_IN_PROGRESS;
    }
    if (g_map_phase == LOADER_MAP_TAIL) {
        uint32_t map_end = image_frames * ZZAPP_MEM_FRAME_BYTES;
        uint32_t in_frame;
        uint32_t count;

        if (g_map_tail < map_end) {
            in_frame = g_map_tail & (ZZAPP_MEM_FRAME_BYTES - 1u);
            count = map_end - g_map_tail;
            if (count > ZZAPP_MEM_FRAME_BYTES - in_frame)
                count = ZZAPP_MEM_FRAME_BYTES - in_frame;
            if (count > ZZAPP_LOADER_MAP_CHUNK_BYTES)
                count = ZZAPP_LOADER_MAP_CHUNK_BYTES;
            if (zzapp_as_map_image(
                    &proc->as, ZZAPP_AS_WINDOW_BASE + g_map_tail,
                    proc->image_frames[g_map_tail >> 20] + in_frame,
                    count, ZZAPP_AS_IMAGE_RW))
                goto failed;
            g_map_tail += count;
            loader_note_work(count, ZZAPP_LOADER_WORK_MAP);
            return ZZAPP_LOADER_IN_PROGRESS;
        }
#ifndef ZZAPP_LOADER_INCREMENTAL_HOST_TEST
        __asm__ __volatile__("dsb\n\tmcr p15, 0, r0, c7, c5, 6\n\tdsb\n\tisb"
                             ::: "memory");
#endif
        return AAR_OK;
    }
    goto failed;

failed:
    /* A refused frame allocation is MEMORY; every other failure here is the
     * address space (L2 tables out of the record's reserve) or the image. */
    zzapp_services_note_refusal(refusal ? refusal : AAR_REASON_TABLES);
    zzapp_as_destroy(&proc->as);
    (void)zzapp_mem_release_proc(&g_app_memory, &proc->memory);
    return AAR_E_NOMEM;
}
static uint8_t *image_frame_ptr(zzapp_proc_t *proc, uint32_t offset)
{
    if (offset >= proc->image_frame_count * ZZAPP_MEM_FRAME_BYTES)
        return NULL;
    return (uint8_t *)(uintptr_t)(proc->image_frames[offset >> 20] +
                                  (offset & (ZZAPP_MEM_FRAME_BYTES - 1u)));
}

int zzapp_loader_heap_grow(uint32_t bytes)
{
    zzapp_proc_t *proc = zzapp_proc_slot(loader_pid());
    uint32_t frames = bytes / ZZAPP_MEM_FRAME_BYTES;
    uint32_t first;

    if (!proc || !frames || frames > ZZAPP_RANGE_FRAMES - proc->heap_frame_count)
        return AAR_E_NOMEM;
    first = proc->heap_frame_count;
    if (zzapp_mem_alloc(&g_app_memory, &proc->memory, frames,
                        proc->heap_frames + first))
        return AAR_E_NOMEM;
    if (zzapp_as_map_frames(&proc->as, ZZAPP_AS_WINDOW_BASE + proc->heap_base +
                            first * ZZAPP_MEM_FRAME_BYTES,
                            proc->heap_frames + first, frames)) {
        while (frames--)
            (void)zzapp_mem_release(&g_app_memory, &proc->memory,
                                    proc->heap_frames[first + frames]);
        return AAR_E_NOMEM;
    }
    proc->heap_frame_count += bytes / ZZAPP_MEM_FRAME_BYTES;
    return AAR_OK;
}

int zzapp_loader_heap_shrink(uint32_t bytes)
{
    zzapp_proc_t *proc = zzapp_proc_slot(loader_pid());
    uint32_t frames = bytes / ZZAPP_MEM_FRAME_BYTES;
    uint32_t first;
    uint32_t i;

    if (!proc || !frames || frames > proc->heap_frame_count)
        return AAR_E_INVAL;
    first = proc->heap_frame_count - frames;
    if (zzapp_as_unmap_frames(&proc->as, ZZAPP_AS_WINDOW_BASE + proc->heap_base +
                              first * ZZAPP_MEM_FRAME_BYTES, frames))
        return AAR_E_INVAL;
    for (i = 0; i < frames; i++)
        (void)zzapp_mem_release(&g_app_memory, &proc->memory,
                                proc->heap_frames[first + i]);
    proc->heap_frame_count = first;
    return AAR_OK;
}

uint32_t zzapp_loader_pool_free(void)
{
    return g_app_memory_ready ? zzapp_mem_free_bytes(&g_app_memory) : 0u;
}

uintptr_t zzapp_loader_code_view(uint32_t first, int rx)
{
    return (uintptr_t)(ZZAPP_AS_WINDOW_BASE +
                       (rx ? ZZAPP_CODE_RX_OFFSET : ZZAPP_CODE_RW_OFFSET) +
                       first * ZZAPP_MEM_FRAME_BYTES);
}

/* The frames come zeroed from the ledger, charged to the app's commit like
 * heap frames. The executable view maps first: the app cannot run before
 * this SVC returns, and by then the L1 data cache holds no dirty line of the
 * zeroing and the instruction cache no line of an earlier owner. */
int zzapp_loader_code_map(uint32_t first, uint32_t frames, int rwx)
{
    zzapp_proc_t *proc = zzapp_proc_slot(loader_pid());
    uint32_t list[ZZAPP_CODE_SLOTS];
    uint32_t rx = (uint32_t)zzapp_loader_code_view(first, 1);
    uint32_t i;

    if (!proc || !g_app_memory_ready || frames == 0U ||
        frames > ZZAPP_CODE_SLOTS || first > ZZAPP_CODE_SLOTS - frames)
        return AAR_E_NOMEM;
    if (zzapp_mem_alloc(&g_app_memory, &proc->memory, frames, list))
        return AAR_E_NOMEM;
    if (zzapp_as_map_code(&proc->as, rx, list, frames,
                          rwx ? ZZAPP_AS_CODE_RWX : ZZAPP_AS_CODE_RX))
        goto release;
    if (!rwx && zzapp_as_map_code(&proc->as,
                                  (uint32_t)zzapp_loader_code_view(first, 0),
                                  list, frames, ZZAPP_AS_CODE_RW)) {
        (void)zzapp_as_unmap_frames(&proc->as, rx, frames);
        goto release;
    }
    zzapp_as_code_fresh();
    return AAR_OK;
release:
    for (i = 0U; i < frames; i++)
        (void)zzapp_mem_release(&g_app_memory, &proc->memory, list[i]);
    return AAR_E_NOMEM;
}

/* The frames are read back from the executable view before it goes. */
void zzapp_loader_code_unmap(uint32_t first, uint32_t frames, int rwx)
{
    zzapp_proc_t *proc = zzapp_proc_slot(loader_pid());
    uint32_t list[ZZAPP_CODE_SLOTS];
    uint32_t rx = (uint32_t)zzapp_loader_code_view(first, 1);
    uint32_t found = 0U;
    uint32_t i;

    if (!proc || frames == 0U || frames > ZZAPP_CODE_SLOTS ||
        first > ZZAPP_CODE_SLOTS - frames)
        return;
    for (i = 0U; i < frames; i++) {
        uint32_t phys;

        if (zzapp_as_user_phys(&proc->as, rx + i * ZZAPP_MEM_FRAME_BYTES,
                               &phys))
            list[found++] = phys & ~(ZZAPP_MEM_FRAME_BYTES - 1u);
    }
    (void)zzapp_as_unmap_frames(&proc->as, rx, frames);
    if (!rwx)
        (void)zzapp_as_unmap_frames(&proc->as,
                                    (uint32_t)zzapp_loader_code_view(first, 0),
                                    frames);
    for (i = 0U; i < found; i++)
        (void)zzapp_mem_release(&g_app_memory, &proc->memory, list[i]);
}

void zzapp_loader_code_sync(uintptr_t address, uint32_t bytes)
{
    zzapp_as_code_sync((uint32_t)address, bytes);
}
#else
#include <sys/mman.h>
#include <unistd.h>

/*
 * The host harness runs apps natively, so a code area is a memfd of
 * ZZAPP_CODE_LIMIT_BYTES mapped twice: writable and executable. An RWX
 * region makes its part of the executable mapping writable as well. There
 * is no ledger here; the commit is counted as heap growth counts it.
 */
static struct {
    uint8_t *rw;
    uint8_t *rx;
} g_host_code[ZZAPP_REC_MAX_APPS];

static int host_code_area(uint32_t pid)
{
    void *rw;
    void *rx;
    int fd;

    if (pid >= ZZAPP_REC_MAX_APPS)
        return -1;
    if (g_host_code[pid].rw)
        return 0;
    fd = memfd_create("zzapp-code", 0);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, ZZAPP_CODE_LIMIT_BYTES) != 0) {
        close(fd);
        return -1;
    }
    rw = mmap(NULL, ZZAPP_CODE_LIMIT_BYTES, PROT_READ | PROT_WRITE,
              MAP_SHARED, fd, 0);
    rx = mmap(NULL, ZZAPP_CODE_LIMIT_BYTES, PROT_READ | PROT_EXEC,
              MAP_SHARED, fd, 0);
    close(fd);
    if (rw == MAP_FAILED || rx == MAP_FAILED) {
        if (rw != MAP_FAILED)
            munmap(rw, ZZAPP_CODE_LIMIT_BYTES);
        if (rx != MAP_FAILED)
            munmap(rx, ZZAPP_CODE_LIMIT_BYTES);
        return -1;
    }
    g_host_code[pid].rw = rw;
    g_host_code[pid].rx = rx;
    return 0;
}

static void host_code_release(uint32_t pid)
{
    if (pid >= ZZAPP_REC_MAX_APPS || !g_host_code[pid].rw)
        return;
    munmap(g_host_code[pid].rw, ZZAPP_CODE_LIMIT_BYTES);
    munmap(g_host_code[pid].rx, ZZAPP_CODE_LIMIT_BYTES);
    g_host_code[pid].rw = NULL;
    g_host_code[pid].rx = NULL;
}

uintptr_t zzapp_loader_code_view(uint32_t first, int rx)
{
    uint32_t pid = loader_pid();

    if (pid >= ZZAPP_REC_MAX_APPS || !g_host_code[pid].rw)
        return 0U;
    return (uintptr_t)((rx ? g_host_code[pid].rx : g_host_code[pid].rw) +
                       first * ZZAPP_MEM_FRAME_BYTES);
}

int zzapp_loader_code_map(uint32_t first, uint32_t frames, int rwx)
{
    uint32_t pid = loader_pid();
    size_t offset = (size_t)first * ZZAPP_MEM_FRAME_BYTES;
    size_t bytes = (size_t)frames * ZZAPP_MEM_FRAME_BYTES;

    if (frames == 0U || frames > ZZAPP_CODE_SLOTS ||
        first > ZZAPP_CODE_SLOTS - frames || host_code_area(pid) != 0)
        return AAR_E_NOMEM;
    memset(g_host_code[pid].rw + offset, 0, bytes);
    if (rwx && mprotect(g_host_code[pid].rx + offset, bytes,
                        PROT_READ | PROT_WRITE | PROT_EXEC) != 0)
        return AAR_E_NOMEM;
    zzapp_proc_slot(pid)->memory.committed += (uint32_t)bytes;
    return AAR_OK;
}

void zzapp_loader_code_unmap(uint32_t first, uint32_t frames, int rwx)
{
    uint32_t pid = loader_pid();

    if (pid >= ZZAPP_REC_MAX_APPS || !g_host_code[pid].rx)
        return;
    if (rwx)
        (void)mprotect(g_host_code[pid].rx +
                           (size_t)first * ZZAPP_MEM_FRAME_BYTES,
                       (size_t)frames * ZZAPP_MEM_FRAME_BYTES,
                       PROT_READ | PROT_EXEC);
    zzapp_proc_slot(pid)->memory.committed -= frames * ZZAPP_MEM_FRAME_BYTES;
}

void zzapp_loader_code_sync(uintptr_t address, uint32_t bytes)
{
    __builtin___clear_cache((char *)address, (char *)address + bytes);
}

static uint32_t pool_alloc(uint32_t bytes, uint32_t owner)
{
    if (owner == g_owner && g_host_mem)
        return 0;
    if (bytes == ZZAPP_HOST_WINDOW_BYTES) {
        g_host_mem = (uint8_t *)malloc(bytes);
        return g_host_mem ? HOST_CARD : 0;
    }
    g_host_back = (uint8_t *)malloc(bytes);
    return g_host_back ? (HOST_CARD - 0x01000000u) : 0;
}

/* The flat window stands in for the image frames: it exists from
 * LOAD_BEGIN, and an image offset is a window offset. */
static int alloc_image_frames(void)
{
    return g_image_span <= ZZAPP_HOST_WINDOW_BYTES ? AAR_OK : AAR_E_NOMEM;
}

static uint8_t *image_dst(uint32_t va, uint32_t *room)
{
    *room = ZZAPP_HOST_WINDOW_BYTES - va;
    return g_mem + va;
}

void zzapp_loader_memory_init(void)
{
    loader_host_reset();
}
#endif
static void reset_relocs(void)
{
    g_reloc_entry = 0U;
    g_reloc_section = 0U;
    g_reloc_prepare_started = 0U;
    g_reloc_apply = 0U;
    g_reloc_apply_section = 0U;
    g_relr_where = 0U;
    g_relr_apply_where = 0U;
    g_relr_have = 0U;
    g_relr_where_ok = 0U;
}

/* The head and side buffers are detached before they are freed, so a replay
 * after a core-1 restart frees nothing twice. */
static void free_load_buffers(void)
{
    uint8_t *head = g_head;
    uint8_t *side = g_side;

    g_head = NULL;
    g_side = NULL;
    g_head_len = 0U;
    g_side_bytes = 0U;
    free(head);
    free(side);
}

/*
 * Retire stage 3, loader half: the host-visible blocks and the API layer's
 * resources (zzapp_loader_unbound_resources), then the back buffer, the
 * head and side buffers of a load still in flight, the relocation table,
 * and the host harness windows. Idempotent: a replay after a core-1
 * restart finds them gone and frees nothing.
 */
void zzapp_loader_retire_resources(void)
{
    zzapp_loader_unbound_resources();
#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    if (g_back)
        card_pool_free(&card_pool, g_back, g_back_owner);
#endif
#ifdef ZZAPP_HOST_TEST
    free(g_host_mem);
    free(g_host_back);
    g_host_mem = NULL;
    g_host_back = NULL;
    g_host_zero_last_bytes = 0U;
    g_host_work_last_bytes = 0U;
    g_host_reloc_last_entries = 0U;
    g_host_work_last_kind = 0U;
#endif
    g_back = 0;
    g_back_owner = 0;
    g_mem = NULL;
    free_load_buffers();
    reset_relocs();
}

/*
 * Retire stage 5, loader half: the frames go back to the ledger (the address
 * space that mapped them is gone by now), and the loader, host and process
 * state of the record are cleared.
 */
void zzapp_loader_retire_commit(void)
{
#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    zzapp_proc_t *proc = zzapp_proc_slot(loader_pid());

    if (proc)
        (void)zzapp_mem_release_proc(&g_app_memory, &proc->memory);
#else
    host_code_release(loader_pid());
#endif
    g_card = 0;
    g_owner = 0;
    g_generation = 0;
    g_file_end = 0;
    g_image_span = 0U;
    g_forced = 0;
    g_load_phase = LOADER_LOAD_HEAD;
    g_frames_ok = 0U;
    g_place_count = 0U;
    g_image_prepared = 0;
    g_zero_frames = 0U;
    g_zeroed_frames = 0U;
    g_zero_offset = 0U;
    g_gap_cursor = 0U;
    g_map_page = 0U;
    g_map_tail = 0U;
    g_map_phase = LOADER_MAP_ALLOC;
    g_ready = 0;
    zzapp_loader_unbound();
}

/* Everything the loader holds for the selected record goes back, and the
 * claim goes on: the record, its L2 reserve and its handle stay. */
static void drop_arena(void)
{
    zzapp_loader_retire_resources();
#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    {
        zzapp_proc_t *proc = zzapp_proc_slot(loader_pid());

        if (proc)
            zzapp_as_destroy(&proc->as);
    }
#endif
    zzapp_loader_retire_commit();
}

int zzapp_loader_set_generation(uint32_t generation)
{
    if (generation == 0u || g_card != 0u)
        return AAR_E_INVAL;
    g_generation = generation;
    return AAR_OK;
}

int zzapp_loader_begin(void)
{
    uint32_t gen;
    uint32_t owner;
    uint8_t *head;

    if (zzapp_loader_state() != ZZAPP_ST_IDLE)
        return AAR_E_BUSY;
    gen = g_generation ? g_generation : zzapp_loader_generation() + 1u;
    if (gen == 0u)
        gen = 1u;
    owner = CARD_POOL_OWNER(CARD_POOL_CLASS_APP,
                            zzapp_rec_by_pid(loader_pid()) ?
                            zzapp_rec_by_pid(loader_pid())->hdr.owner_serial :
                            0U);
#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    if (!g_app_memory_ready)
        return AAR_E_NOMEM;
#endif
    /* The image streams into its frames; only the head of the file is kept
     * here until the program headers are in. */
    head = (uint8_t *)malloc(ZZAPP_LOAD_HEAD_BYTES);
    if (!head)
        goto refused;
#if defined(ZZAPP_HOST_TEST) && !defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    if (!pool_alloc(ZZAPP_HOST_WINDOW_BYTES, owner)) {
        free(head);
        goto refused;
    }
    g_card = HOST_CARD;
    g_mem = g_host_mem;
    zzapp_loader_bound(g_card, g_mem, owner, gen);
#elif defined(ZZAPP_HOST_TEST)
    /* The flat window the host-run app executes in; the image itself goes
     * to real frames of the card pool. It stays until the arena is
     * dropped. */
    g_host_mem = (uint8_t *)malloc(ZZAPP_HOST_WINDOW_BYTES);
    if (!g_host_mem) {
        free(head);
        goto refused;
    }
    g_card = HOST_CARD;
    zzapp_loader_bound(g_card, g_host_mem, owner, gen);
#else
    g_card = ZZAPP_AS_WINDOW_BASE;
    /* On the card the host block's `mem` is only a flag that an arena is
     * bound: the app's memory is its frames, behind the window. */
    zzapp_loader_bound(g_card, (uint8_t *)(uintptr_t)ZZAPP_AS_WINDOW_BASE,
                       owner, gen);
#endif
    g_owner = owner;
    g_head = head;
    g_head_len = 0U;
    g_file_end = 0;
    g_load_phase = LOADER_LOAD_HEAD;
    g_begin_us = loader_now_us();
    g_end_us = 0U;
    g_check_us = 0U;
    g_apply_us = 0U;
    g_check_max_us = 0U;
    g_apply_max_us = 0U;
    g_end_passes = 0U;
    g_forced = 0;
    g_frames_ok = 0U;
    g_place_count = 0U;
    g_image_span = 0U;
    g_ready = 0;
#ifdef ZZAPP_LOADER_INCREMENTAL_HOST_TEST
#if !defined(ZZAPP_LOADER_REAL_AS_HOST_TEST)
    g_host_mapping_calls = 0U;
#endif
    g_host_flush_count = 0U;
    g_host_flush_dropped = 0U;
    g_host_reloc_last_entries = 0U;
#endif
    zzapp_services_on_launch();
    zzapp_loader_set_state(ZZAPP_ST_LOADING);
    return AAR_OK;

refused:
    zzapp_services_note_refusal(AAR_REASON_MEMORY);
    zzapp_loader_set_state(ZZAPP_ST_IDLE);
    return AAR_E_NOMEM;
}

/* ---- Streaming the file in ----------------------------------------------- */

/* The fields of the ELF header the loader uses. */
struct elf_hdr {
    uint32_t phoff;
    uint32_t shoff;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
};

enum {
    ELF_HDR_OK,     /* header valid, program header table in `avail` */
    ELF_HDR_MORE,   /* more of the file is needed */
    ELF_HDR_BAD,    /* parse_elf refuses the header (AAR_E_INVAL) */
    ELF_HDR_FAR     /* the table ends beyond the head buffer */
};

/* The checks of the 52-byte ELF header, in parse_elf's order, over the
 * first `avail` bytes of the file. */
static int elf_header_check(const uint8_t *eh, uint32_t avail,
                            struct elf_hdr *h)
{
    uint32_t table;

    if (avail < 52u)
        return ELF_HDR_MORE;
    if (eh[0] != 0x7fu || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F')
        return ELF_HDR_BAD;
    if (eh[4] != 1u || eh[5] != 1u || eh[6] != 1u)
        return ELF_HDR_BAD;
    if (rd16(eh + 16u) != ET_DYN || rd16(eh + 18u) != EM_ARM)
        return ELF_HDR_BAD;
    /* Spec 2.2.2: EABI version 5, hard float. */
    if ((rd32(eh + 36u) & EF_ARM_EABIMASK) != EF_ARM_EABI_VER5 ||
        (rd32(eh + 36u) & EF_ARM_ABI_FLOAT_HARD) == 0u ||
        (rd32(eh + 36u) & EF_ARM_ABI_FLOAT_SOFT) != 0u)
        return ELF_HDR_BAD;
    h->phoff = rd32(eh + 28u);
    h->shoff = rd32(eh + 32u);
    h->phentsize = rd16(eh + 42u);
    h->phnum = rd16(eh + 44u);
    h->shentsize = rd16(eh + 46u);
    h->shnum = rd16(eh + 48u);
    if (h->phentsize < 32u || h->phnum == 0u || h->phnum > ZZAPP_MAX_PHDR)
        return ELF_HDR_BAD;
    /* An image without section headers has e_shnum 0 and any e_shentsize. */
    if (h->shnum && (h->shentsize < 40u || h->shnum > ZZAPP_MAX_SHDR))
        return ELF_HDR_BAD;
    table = (uint32_t)h->phnum * h->phentsize;
    if (!range_ok(h->phoff, table, ZZAPP_LOAD_HEAD_BYTES))
        return ELF_HDR_FAR;
    return h->phoff + table <= avail ? ELF_HDR_OK : ELF_HDR_MORE;
}

/* Program header `i`, in the head buffer once elf_header_check said OK. */
static const uint8_t *phdr_at(const struct elf_hdr *h, uint32_t i)
{
    return g_head + h->phoff + i * h->phentsize;
}

/* Where the PT_LOAD file bytes go. The segments can be placed when there
 * are at most ZZAPP_MAX_LOAD of them, memsz >= filesz, inside the private
 * window and no two overlapping. Their frames are allocated only when the
 * image also ends below the alias range and its frames fit the process
 * limit. Otherwise nothing goes to frames and LOAD_END finds the reason
 * with the checks of parse_elf. */
static void plan_places(const struct elf_hdr *h)
{
    uint32_t end = 0U;
    uint32_t n = 0U;
    uint32_t i;
    uint32_t j;

    g_frames_ok = 0U;
    g_placeable = 0U;
    g_place_count = 0U;
    g_image_span = 0U;
    for (i = 0U; i < h->phnum; i++) {
        const uint8_t *ph = phdr_at(h, i);
        uint32_t off = rd32(ph + 4u);
        uint32_t vaddr = rd32(ph + 8u);
        uint32_t filesz = rd32(ph + 16u);
        uint32_t memsz = rd32(ph + 20u);

        if (rd32(ph) != PT_LOAD)
            continue;
        if (n == ZZAPP_MAX_LOAD || memsz < filesz ||
            !range_ok(vaddr, memsz, ZZAPP_MEM_PRIVATE_WINDOW_BYTES) ||
            !range_ok(off, filesz, ZZAPP_FILE_MAX))
            return;
        for (j = 0U; j < i; j++) {
            const uint8_t *other = phdr_at(h, j);
            uint32_t b = rd32(other + 8u);
            uint32_t bn = rd32(other + 20u);

            if (rd32(other) == PT_LOAD && memsz && bn &&
                vaddr < b + bn && b < vaddr + memsz)
                return;
        }
        g_place[n].off = off;
        g_place[n].vaddr = vaddr;
        g_place[n].filesz = filesz;
        n++;
        if (vaddr + memsz > end)
            end = vaddr + memsz;
    }
    if (n == 0U)
        return;
    g_place_count = (uint8_t)n;
    g_placeable = 1U;
    end = (end + 31u) & ~31u;
#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    if (end > ZZAPP_AS_ALIAS_BASE - ZZAPP_AS_WINDOW_BASE)
        return;
#endif
    g_image_span = (end + ZZAPP_MEM_FRAME_BYTES - 1u) &
                   ~(ZZAPP_MEM_FRAME_BYTES - 1u);
    if (g_image_span > image_proc_limit())
        return;
    g_frames_ok = 1U;
}

/* The file range [off, off + bytes) lies inside the file bytes of one
 * placed PT_LOAD, so the frames would hold it. */
static int in_placed_file(uint32_t off, uint32_t bytes)
{
    uint32_t i;

    for (i = 0U; i < g_place_count; i++)
        if (off >= g_place[i].off &&
            range_ok(off - g_place[i].off, bytes, g_place[i].filesz))
            return 1;
    return 0;
}

struct side_region {
    uint32_t off;    /* file offset */
    uint32_t bytes;
    uint32_t at;     /* offset in the side buffer */
};

/* The PT_NOTE and PT_DYNAMIC contents the frames do not hold, in program
 * header order, laid out back to back in the side buffer: those outside
 * every placed PT_LOAD, or all of them when `framed` is 0 (nothing goes to
 * frames). Returns their total size, or UINT32_MAX when it exceeds
 * ZZAPP_LOAD_SIDE_BYTES. A range outside the file limit is left out:
 * parse_elf refuses it from the file size alone. */
static uint32_t side_regions(struct side_region *reg, uint32_t *count,
                             int framed)
{
    struct elf_hdr h;
    uint32_t total = 0U;
    uint32_t n = 0U;
    uint32_t i;

    *count = 0U;
    if (elf_header_check(g_head, g_head_len, &h) != ELF_HDR_OK)
        return 0U;
    for (i = 0U; i < h.phnum; i++) {
        const uint8_t *ph = phdr_at(&h, i);
        uint32_t type = rd32(ph);
        uint32_t off = rd32(ph + 4u);
        uint32_t filesz = rd32(ph + 16u);

        if ((type != PT_NOTE && type != PT_DYNAMIC) || filesz == 0U ||
            !range_ok(off, filesz, ZZAPP_FILE_MAX) ||
            (framed && in_placed_file(off, filesz)))
            continue;
        if (filesz > ZZAPP_LOAD_SIDE_BYTES - total)
            return UINT32_MAX;
        reg[n].off = off;
        reg[n].bytes = filesz;
        reg[n].at = total;
        total += filesz;
        n++;
    }
    *count = n;
    return total;
}

/* Copies file bytes [off, off + len) from `src` to every place that keeps
 * them: the image frames of each PT_LOAD and the side buffer. */
static void route_bytes(uint32_t off, const uint8_t *src, uint32_t len)
{
    struct side_region reg[ZZAPP_MAX_PHDR];
    uint32_t count;
    uint32_t i;

    for (i = 0U; g_frames_ok && i < g_place_count; i++) {
        const struct load_place *p = &g_place[i];
        uint32_t lo = off > p->off ? off : p->off;
        uint32_t hi = off + len < p->off + p->filesz ? off + len :
                      p->off + p->filesz;

        while (lo < hi) {
            uint32_t room;
            uint8_t *dst = image_dst(p->vaddr + (lo - p->off), &room);
            uint32_t n = hi - lo < room ? hi - lo : room;

            memcpy(dst, src + (lo - off), n);
            lo += n;
        }
    }
    if (!g_side)
        return;
    (void)side_regions(reg, &count, g_frames_ok);
    for (i = 0U; i < count; i++) {
        uint32_t lo = off > reg[i].off ? off : reg[i].off;
        uint32_t hi = off + len < reg[i].off + reg[i].bytes ? off + len :
                      reg[i].off + reg[i].bytes;

        if (lo < hi)
            memcpy(g_side + reg[i].at + (lo - reg[i].off), src + (lo - off),
                   hi - lo);
    }
}

/* Reads file bytes the load kept: from the head buffer, the image frames or
 * the side buffer. 0 when a byte is in none of them. A read may cross a
 * frame boundary and the end of one source. */
static int file_read(uint32_t off, void *out, uint32_t len)
{
    uint8_t *dst = (uint8_t *)out;

    while (len) {
        uint32_t n = 0U;
        uint32_t i;

        if (off < g_head_len) {
            n = g_head_len - off < len ? g_head_len - off : len;
            memcpy(dst, g_head + off, n);
        }
        for (i = 0U; !n && g_frames_ok && i < g_place_count; i++) {
            const struct load_place *p = &g_place[i];
            uint32_t room;
            const uint8_t *src;

            if (off < p->off || off - p->off >= p->filesz)
                continue;
            src = image_dst(p->vaddr + (off - p->off), &room);
            n = p->filesz - (off - p->off);
            if (n > room)
                n = room;
            if (n > len)
                n = len;
            memcpy(dst, src, n);
        }
        if (!n && g_side) {
            struct side_region reg[ZZAPP_MAX_PHDR];
            uint32_t count;

            (void)side_regions(reg, &count, g_frames_ok);
            for (i = 0U; !n && i < count; i++) {
                if (off < reg[i].off || off - reg[i].off >= reg[i].bytes)
                    continue;
                n = reg[i].bytes - (off - reg[i].off);
                if (n > len)
                    n = len;
                memcpy(dst, g_side + reg[i].at + (off - reg[i].off), n);
            }
        }
        if (!n)
            return 0;
        off += n;
        dst += n;
        len -= n;
    }
    return 1;
}

/* LOAD_CHUNK while the head buffer fills. Returns ZZAPP_LOADER_IN_PROGRESS
 * once the program headers are in, without taking the chunk: the next pass
 * allocates and the one after it takes the chunk again. */
static int take_head(uint32_t file_off, const uint8_t *src, uint32_t len)
{
    struct elf_hdr h;
    uint32_t end = file_off + len;

    if (end > ZZAPP_LOAD_HEAD_BYTES)
        end = ZZAPP_LOAD_HEAD_BYTES;
    if (end > g_head_len) {
        memcpy(g_head + g_head_len, src + (g_head_len - file_off),
               end - g_head_len);
        loader_note_work(end - g_head_len, ZZAPP_LOADER_WORK_COPY);
        g_head_len = end;
    }
    switch (elf_header_check(g_head, g_head_len, &h)) {
    case ELF_HDR_MORE:
        return AAR_OK;
    case ELF_HDR_BAD:
        /* parse_elf refuses it from the head alone. */
        g_load_phase = LOADER_LOAD_DROP;
        return AAR_OK;
    case ELF_HDR_FAR:
        g_forced = AAR_E_INVAL;
        g_load_phase = LOADER_LOAD_DROP;
        return AAR_OK;
    default:
        plan_places(&h);
        g_load_phase = LOADER_LOAD_ALLOC;
        return ZZAPP_LOADER_IN_PROGRESS;
    }
}

/* The pass after the program headers came in: the image frames, unzeroed,
 * and the side buffer. Frames that cannot be had leave nothing placed;
 * LOAD_END then refuses the image with the code the checks give. */
static void alloc_places(void)
{
    struct side_region reg[ZZAPP_MAX_PHDR];
    uint32_t count;
    uint32_t side;

    if (g_frames_ok) {
        if (alloc_image_frames() == AAR_OK)
            loader_note_work(g_image_span, ZZAPP_LOADER_WORK_ALLOC);
        else
            g_frames_ok = 0U;
    }
    side = side_regions(reg, &count, g_frames_ok);
    if (side == UINT32_MAX) {
        /* Too much metadata outside the frames. When the segments could be
         * placed and only their memory is missing (the process limit, the
         * heap range, the pool), the metadata inside them would have fit:
         * that image is refused for memory, as when it was staged. */
        g_forced = g_placeable && !g_frames_ok &&
                   side_regions(reg, &count, 1) != UINT32_MAX ?
                   AAR_E_NOMEM : AAR_E_INVAL;
        g_load_phase = LOADER_LOAD_DROP;
        return;
    }
    if (side) {
        g_side = (uint8_t *)malloc(side);
        if (!g_side) {
            g_forced = AAR_E_NOMEM;
            g_load_phase = LOADER_LOAD_DROP;
            return;
        }
        g_side_bytes = side;
    }
    g_load_phase = LOADER_LOAD_FLUSH;
}

/*
 * The chunks arrive in file order, contiguous and ascending: `file_off` must
 * be the count of bytes received, anything else is AAR_E_INVAL.
 * aar.library is the only sender: aar_core_load_memory and the AARLoadFile
 * path (v_load_file in aar_shell.c) of the aar commit in sdk/AAR_REF send
 * the file from offset 0 in chunks of at most chunk_max, each at the offset
 * the previous one ended.
 *
 * A pass copies at most one chunk. The pass that completes the program
 * headers, the frame allocation and the copy of the head bytes received
 * before the chunk each return ZZAPP_LOADER_IN_PROGRESS, and the services
 * run the same chunk again.
 */
int zzapp_loader_chunk(uint32_t file_off, const void *src, uint32_t len)
{
    int rc;

    if (zzapp_loader_state() != ZZAPP_ST_LOADING || !g_head)
        return AAR_E_INVAL;
    if (!src || len < ZZAPP_CHUNK_MIN || len > ZZAPP_CHUNK_MAX)
        return AAR_E_INVAL;
    if (file_off != g_file_end || !range_ok(file_off, len, ZZAPP_FILE_MAX))
        return AAR_E_INVAL;
    switch (g_load_phase) {
    case LOADER_LOAD_HEAD:
        rc = take_head(file_off, (const uint8_t *)src, len);
        if (rc != AAR_OK)
            return rc;
        break;
    case LOADER_LOAD_ALLOC:
        alloc_places();
        if (g_load_phase == LOADER_LOAD_FLUSH && file_off == 0U)
            g_load_phase = LOADER_LOAD_STREAM;
        return ZZAPP_LOADER_IN_PROGRESS;
    case LOADER_LOAD_FLUSH:
        /* The bytes before this chunk are all in the head buffer. */
        route_bytes(0U, g_head, file_off);
        loader_note_work(file_off, ZZAPP_LOADER_WORK_COPY);
        g_load_phase = LOADER_LOAD_STREAM;
        return ZZAPP_LOADER_IN_PROGRESS;
    case LOADER_LOAD_STREAM:
        route_bytes(file_off, (const uint8_t *)src, len);
        loader_note_work(len, ZZAPP_LOADER_WORK_COPY);
        break;
    default:
        break;
    }
    g_file_end = file_off + len;
    return AAR_OK;
}

/* Zeroes the image bytes no PT_LOAD wrote from the file (bss tails, gaps
 * between segments, the tail past the last one), at most
 * ZZAPP_LOADER_ZERO_CHUNK_BYTES per pass. */
static int zero_image_gaps(void)
{
    uint32_t done = 0U;

    while (g_gap_cursor < g_image_span &&
           done < ZZAPP_LOADER_ZERO_CHUNK_BYTES) {
        uint32_t at = g_gap_cursor;
        uint32_t end = g_image_span;
        uint32_t room;
        uint32_t n;
        uint32_t i;
        uint8_t *dst;

        for (i = 0U; i < g_place_count; i++) {
            const struct load_place *p = &g_place[i];

            if (p->filesz && at >= p->vaddr && at - p->vaddr < p->filesz) {
                at = p->vaddr + p->filesz;
                i = UINT32_MAX;     /* the next segment may follow */
            }
        }
        if (at >= g_image_span) {
            g_gap_cursor = g_image_span;
            break;
        }
        for (i = 0U; i < g_place_count; i++)
            if (g_place[i].filesz && g_place[i].vaddr > at &&
                g_place[i].vaddr < end)
                end = g_place[i].vaddr;
        dst = image_dst(at, &room);
        n = end - at;
        if (n > room)
            n = room;
        if (n > ZZAPP_LOADER_ZERO_CHUNK_BYTES - done)
            n = ZZAPP_LOADER_ZERO_CHUNK_BYTES - done;
        memset(dst, 0, n);
        done += n;
        g_gap_cursor = at + n;
    }
    if (done == 0U)
        return AAR_OK;
    loader_note_work(done, ZZAPP_LOADER_WORK_ZERO);
#ifdef ZZAPP_HOST_TEST
    g_host_zero_last_bytes = done;
#endif
    return ZZAPP_LOADER_IN_PROGRESS;
}

/* AAR_CBF_* bits (AAR_CB_FLAGS) for the groups an app names. */
static uint32_t note_wire_flags(uint32_t groups)
{
    uint32_t flags = 0u;

    if (groups & AAR_GROUP_DISPLAY)
        flags |= AAR_CBF_DISPLAY;
    if (groups & AAR_GROUP_AUDIO)
        flags |= AAR_CBF_AUDIO;
    if (groups & AAR_GROUP_GL)
        flags |= AAR_CBF_GL;
    return flags;
}

/* Applies spec 2.3 to one 40-byte AAR note descriptor. */
static int note_descriptor_ok(const uint8_t *desc, struct load_image *img)
{
    uint32_t magic = rd32(desc);
    uint32_t version = rd32(desc + 4u);
    uint32_t profile = rd32(desc + 8u);
    uint32_t api_major = rd32(desc + 12u);
    uint32_t api_minor = rd32(desc + 16u);
    uint32_t stack_bytes = rd32(desc + 20u);
    uint32_t min_heap_mib = rd32(desc + 24u);
    uint32_t groups_required = rd32(desc + 28u);
    uint32_t groups_optional = rd32(desc + 32u);
    uint32_t reserved = rd32(desc + 36u);

    if (magic != AAR_NOTE_MAGIC || version != AAR_NOTE_VERSION)
        return AAR_E_INVAL;
    /* The image is ELF32 ARM: profile A32. */
    if (profile != AAR_PROFILE_A32)
        return AAR_E_PROFILE;
    if (stack_bytes == 0u)
        stack_bytes = ZZAPP_STACK_DEFAULT;
    if (stack_bytes < ZZAPP_STACK_MIN || stack_bytes > ZZAPP_STACK_MAX ||
        (stack_bytes & 15u) != 0u)
        return AAR_E_INVAL;
    if (reserved != 0u)
        return AAR_E_INVAL;
    img->stack_bytes = stack_bytes;
    img->api_minor = api_minor;
    if (api_major != AAR_API_MAJOR || api_minor < AAR_API_MINOR_OLDEST ||
        api_minor > AAR_API_MINOR) {
        img->unsupported_api = 1;
        return AAR_OK; /* Finish structural validation before refusing it. */
    }
    if (groups_required & ~zzapp_runtime_groups())
        return AAR_E_NOGROUP;
    if (min_heap_mib >
        ZZAPP_MEM_PRIVATE_WINDOW_BYTES / ZZAPP_MEM_FRAME_BYTES)
        return AAR_E_NOMEM;
    img->note_flags = note_wire_flags(groups_required | groups_optional);
    img->min_heap_bytes = min_heap_mib << 20;
    return AAR_OK;
}

/* Walks the notes of one segment, the `nlen` file bytes at `base`. Counts
 * every AAR note (owner "AAR", type AAR_NOTE_TYPE) in *found and applies the
 * descriptor rules to it; other notes are skipped. */
static int note_scan(uint32_t base, uint32_t nlen, struct load_image *img,
                     uint32_t *found)
{
    uint32_t off = 0;

    while (off + 12u <= nlen) {
        uint8_t head[12];
        uint8_t name[4];
        uint8_t descriptor[AAR_NOTE_DESC_BYTES];
        uint32_t namesz;
        uint32_t descsz;
        uint32_t type;
        uint32_t name_pad;
        uint32_t desc_pad;
        uint32_t desc;

        if (!file_read(base + off, head, sizeof(head)))
            return AAR_E_INVAL;
        namesz = rd32(head);
        descsz = rd32(head + 4u);
        type = rd32(head + 8u);
        name_pad = (namesz + 3u) & ~3u;
        desc_pad = (descsz + 3u) & ~3u;
        if (namesz > nlen || off + 12u + name_pad < off + 12u)
            return AAR_E_INVAL;
        desc = off + 12u + name_pad;
        if (!range_ok(desc, descsz, nlen))
            return AAR_E_INVAL;
        if (type == AAR_NOTE_TYPE && namesz == 4u &&
            !file_read(base + off + 12u, name, sizeof(name)))
            return AAR_E_INVAL;
        if (type == AAR_NOTE_TYPE && namesz == 4u &&
            memcmp(name, "AAR", 4) == 0) {
            int rc;

            if (descsz != AAR_NOTE_DESC_BYTES)
                return AAR_E_INVAL;
            if (++*found > 1u)
                return AAR_E_INVAL;
            if (!file_read(base + desc, descriptor, sizeof(descriptor)))
                return AAR_E_INVAL;
            rc = note_descriptor_ok(descriptor, img);
            if (rc != AAR_OK)
                return rc;
        }
        if (desc + desc_pad < desc)
            return AAR_E_INVAL;
        off = desc + desc_pad;
    }
    return AAR_OK;
}

static int find_note(struct load_image *img, const struct elf_hdr *h)
{
    uint32_t found = 0u;
    uint32_t notes = 0u;
    uint16_t i;
    int rc;

    for (i = 0; i < h->phnum; i++) {
        const uint8_t *ph = phdr_at(h, i);
        uint32_t type = rd32(ph);
        uint32_t off = rd32(ph + 4u);
        uint32_t filesz = rd32(ph + 16u);

        if (type != PT_NOTE)
            continue;
        if (!range_ok(off, filesz, g_file_end))
            return AAR_E_INVAL;
        /* Bounds the work of the LOAD_END pass that walks the notes. */
        if (filesz > ZZAPP_LOAD_NOTES_MAX - notes)
            return AAR_E_INVAL;
        notes += filesz;
        rc = note_scan(off, filesz, img, &found);
        if (rc != AAR_OK)
            return rc;
    }
    /* No SHT_NOTE fallback: spec 2.2.7 puts the note in a PT_NOTE segment. */
    return found == 1u ? AAR_OK : AAR_E_INVAL;
}

static int vaddr_to_file(const struct load_image *img, uint32_t vaddr,
                         uint32_t bytes, uint32_t *off)
{
    uint32_t i;

    for (i = 0; i < img->nseg; i++) {
        const struct load_seg *seg = &img->seg[i];

        if (vaddr >= seg->vaddr &&
            range_ok(vaddr - seg->vaddr, bytes, seg->filesz)) {
            *off = seg->off + (vaddr - seg->vaddr);
            return 1;
        }
    }
    return 0;
}

/* Spec 2.2 rule 5: a relocation target is a whole word inside the memory
 * (p_vaddr up to p_vaddr + p_memsz) of one PT_LOAD segment. The image's
 * frames also cover the gaps between segments and the page tail past the last
 * one, which are not the image's own memory. */
static int in_load_memory(const struct load_image *img, uint32_t vaddr,
                          uint32_t bytes)
{
    uint32_t i;

    for (i = 0; i < img->nseg; i++) {
        const struct load_seg *seg = &img->seg[i];

        if (vaddr >= seg->vaddr &&
            range_ok(vaddr - seg->vaddr, bytes, seg->memsz))
            return 1;
    }
    return 0;
}

/* PT_DYNAMIC: refuses DT_NEEDED and a PLT relocation table, and finds the
 * REL and RELA tables, whose DT values are virtual addresses inside a PT_LOAD
 * (needs the segments, so after they were read). A table that is named
 * without a size, a size that is not a whole number of entries, an entry
 * size other than the one the format fixes, or a table outside the file
 * bytes of every segment is refused. */
static int parse_dynamic(struct load_image *img, uint32_t off, uint32_t filesz)
{
    uint32_t rel = 0U, relsz = 0U, relent = 0U;
    uint32_t rela = 0U, relasz = 0U, relaent = 0U;
    uint32_t relr = 0U, relrsz = 0U, relrent = 0U;
    uint32_t have_rel = 0U, have_rela = 0U, have_relr = 0U;
    uint32_t table_off;
    uint32_t i;

    if (!range_ok(off, filesz, g_file_end) || (filesz & 7u) != 0u ||
        filesz > ZZAPP_LOAD_DYNAMIC_MAX)
        return AAR_E_INVAL;
    for (i = 0; i + 8u <= filesz; i += 8u) {
        uint8_t entry[8];
        int32_t tag;
        uint32_t value;

        if (!file_read(off + i, entry, sizeof(entry)))
            return AAR_E_INVAL;
        tag = (int32_t)rd32(entry);
        value = rd32(entry + 4u);
        if (tag == DT_NULL)
            break;
        switch (tag) {
        case DT_NEEDED:
            return AAR_E_INVAL;
        case DT_PLTRELSZ:
            if (value != 0U)
                return AAR_E_INVAL;
            break;
        case DT_REL:
            rel = value;
            have_rel = 1U;
            break;
        case DT_RELSZ:
            relsz = value;
            break;
        case DT_RELENT:
            relent = value;
            break;
        case DT_RELA:
            rela = value;
            have_rela = 1U;
            break;
        case DT_RELASZ:
            relasz = value;
            break;
        case DT_RELAENT:
            relaent = value;
            break;
        case DT_RELR:
            relr = value;
            have_relr |= 1U;
            break;
        case DT_RELRSZ:
            relrsz = value;
            have_relr |= 2U;
            break;
        case DT_RELRENT:
            relrent = value;
            have_relr |= 4U;
            break;
        default:
            break;
        }
    }
    if (relent != 0U && relent != LOADER_REL_BYTES)
        return AAR_E_INVAL;
    if (relaent != 0U && relaent != LOADER_RELA_BYTES)
        return AAR_E_INVAL;
    if (relsz != 0U) {
        if (!have_rel || relent != LOADER_REL_BYTES ||
            (relsz % LOADER_REL_BYTES) != 0U ||
            !vaddr_to_file(img, rel, relsz, &table_off))
            return AAR_E_INVAL;
        img->rel_va = rel;
        img->rel_bytes = relsz;
    }
    if (relasz != 0U) {
        if (!have_rela || relaent != LOADER_RELA_BYTES ||
            (relasz % LOADER_RELA_BYTES) != 0U ||
            !vaddr_to_file(img, rela, relasz, &table_off))
            return AAR_E_INVAL;
        img->rela_va = rela;
        img->rela_bytes = relasz;
    }
    /* Spec 2.2 rules 4 and 5: all three RELR tags or none, 4-byte entries,
     * the table aligned to them in the file bytes of a PT_LOAD, and a note
     * that declares minor 8. That last rule is structural, so it comes
     * before the API test: a RELR image of a lower minor is AAR_E_INVAL
     * whatever this firmware's minor. */
    if (have_relr != 0U) {
        if (have_relr != 7U || relrent != LOADER_RELR_BYTES ||
            (relr % LOADER_RELR_BYTES) != 0U ||
            (relrsz % LOADER_RELR_BYTES) != 0U ||
            !vaddr_to_file(img, relr, relrsz, &table_off) ||
            img->api_minor < LOADER_RELR_MINOR)
            return AAR_E_INVAL;
        img->relr_va = relr;
        img->relr_bytes = relrsz;
    }
    return AAR_OK;
}



/* The image's structure, read through file_read: the head buffer holds the
 * ELF and program headers, the frames or the side buffer the rest. The
 * checks and their order are those of the loader that staged all of the
 * file, so a refused image gets the same code. */
static int parse_elf(struct load_image *img)
{
    const uint8_t *eh = g_head;
    struct elf_hdr h;
    uint32_t filesz_sum = 0;
    uint32_t memsz_sum = 0;
    uint32_t image_limit;
    uint16_t i;
    uint32_t dyn_off = 0U;
    uint32_t dyn_size = 0U;
    int have_dyn = 0;
    int rc;

    memset(img, 0, sizeof(*img));
    if (g_file_end < 52u)
        return AAR_E_INVAL;
    /* A table that ends beyond the head buffer is refused while streaming
     * (forced), so a table inside the file is inside the head here. */
    if (elf_header_check(eh, g_head_len, &h) == ELF_HDR_BAD)
        return AAR_E_INVAL;
    if (!range_ok(h.phoff, (uint32_t)h.phnum * h.phentsize, g_file_end))
        return AAR_E_INVAL;
    if (h.shnum &&
        !range_ok(h.shoff, (uint32_t)h.shnum * h.shentsize, g_file_end))
        return AAR_E_INVAL;

    rc = find_note(img, &h);
    if (rc != AAR_OK)
        return rc;

    image_limit = ZZAPP_MEM_PRIVATE_WINDOW_BYTES;
    for (i = 0; i < h.phnum; i++) {
        const uint8_t *ph = phdr_at(&h, i);
        uint32_t type = rd32(ph);
        uint32_t off = rd32(ph + 4u);
        uint32_t vaddr = rd32(ph + 8u);
        uint32_t filesz = rd32(ph + 16u);
        uint32_t memsz = rd32(ph + 20u);
        uint32_t flags = rd32(ph + 24u);
        struct load_seg *seg;

        if (type == PT_INTERP)
            return AAR_E_INVAL;
        if (type == PT_DYNAMIC) {
            if (have_dyn)
                return AAR_E_INVAL;
            have_dyn = 1;
            dyn_off = off;
            dyn_size = filesz;
        }
        if (type != PT_LOAD)
            continue;
        if (img->nseg >= ZZAPP_MAX_LOAD)
            return AAR_E_INVAL;
        if ((flags & PF_W) && (flags & PF_X))
            return AAR_E_INVAL;
        if (memsz < filesz)
            return AAR_E_INVAL;
        if (!range_ok(off, filesz, g_file_end))
            return AAR_E_INVAL;
        if (!range_ok(vaddr, memsz, image_limit))
            return AAR_E_INVAL;
        if (filesz_sum + filesz < filesz_sum)
            return AAR_E_INVAL;
        filesz_sum += filesz;
        memsz_sum += memsz;
        seg = &img->seg[img->nseg++];
        seg->off = off;
        seg->vaddr = vaddr;
        seg->filesz = filesz;
        seg->memsz = memsz;
        seg->flags = flags;
        if (vaddr + memsz > img->image_end)
            img->image_end = vaddr + memsz;
    }
    if (img->nseg == 0u || filesz_sum > ZZAPP_FILE_MAX)
        return AAR_E_INVAL;
    if (memsz_sum + img->stack_bytes + ZZAPP_IMAGE_SLACK >
        ZZAPP_MEM_PRIVATE_WINDOW_BYTES)
        return AAR_E_INVAL;
    /* The heap starts here, so VFP/NEdouble data in app allocations
     * (GLQuake's hunk typed loads, newlib's double-heavy code) keeps its
     * natural alignment whatever an image's .bss tail happens to be.  An
     * 8-byte round let a rebuilt image with a larger .data shift the heap
     * base and abort the app on a misaligned float load. */
    img->image_end = (img->image_end + 31u) & ~31u;
    if (img->image_end + img->stack_bytes > ZZAPP_MEM_PRIVATE_WINDOW_BYTES)
        return AAR_E_INVAL;
    /* A stack above 1 MiB sits below the code areas with its guard below
     * it; the image must end below the guard. */
    if (img->stack_bytes > ZZAPP_STACK_HIGH_MAX &&
        img->image_end > zzapp_heap_limit(
            (img->stack_bytes + ZZAPP_MEM_FRAME_BYTES - 1u) &
            ~(ZZAPP_MEM_FRAME_BYTES - 1u)))
        return AAR_E_INVAL;
    for (i = 0; i < img->nseg; i++) {
        uint32_t a = img->seg[i].vaddr;
        uint32_t ae = a + img->seg[i].memsz;
        uint16_t j;

        if (ae > ZZAPP_MEM_PRIVATE_WINDOW_BYTES - img->stack_bytes)
            return AAR_E_INVAL;
        for (j = (uint16_t)(i + 1u); j < img->nseg; j++) {
            uint32_t b = img->seg[j].vaddr;
            uint32_t be = b + img->seg[j].memsz;

            if (a < be && b < ae)
                return AAR_E_INVAL;
        }
    }
    /* Spec 2.2 rule 4: one PT_DYNAMIC even when there are no relocations. */
    if (!have_dyn)
        return AAR_E_INVAL;
    rc = parse_dynamic(img, dyn_off, dyn_size);
    if (rc != AAR_OK)
        return rc;
    img->entry = rd32(eh + 24u);
    if (img->entry >= ZZAPP_MEM_PRIVATE_WINDOW_BYTES - img->stack_bytes)
        return AAR_E_INVAL;
    /* Spec 2.2.6: inside an executable segment, and A32 entries are even. */
    if ((img->entry & 1u) != 0u)
        return AAR_E_INVAL;
    for (i = 0; i < img->nseg; i++) {
        const struct load_seg *seg = &img->seg[i];

        if ((seg->flags & PF_X) && img->entry >= seg->vaddr &&
            img->entry - seg->vaddr < seg->memsz)
            break;
    }
    if (i == img->nseg)
        return AAR_E_INVAL;
    return AAR_OK;
}

/* One relocation table: 0 is DT_REL, 1 is DT_RELA, 2 is DT_RELR (its entries
 * are its words). */
struct reloc_table {
    uint32_t kind;
    uint32_t stride;
    uint32_t va;
    uint32_t entries;
};

static void reloc_table_of(const struct load_image *img, uint32_t section,
                           struct reloc_table *t)
{
    uint32_t bytes;

    if (section == 0u) {
        t->kind = LOADER_RELOC_REL;
        t->stride = LOADER_REL_BYTES;
        t->va = img->rel_va;
        bytes = img->rel_bytes;
    } else if (section == 1u) {
        t->kind = LOADER_RELOC_RELA;
        t->stride = LOADER_RELA_BYTES;
        t->va = img->rela_va;
        bytes = img->rela_bytes;
    } else {
        t->kind = LOADER_RELOC_RELR;
        t->stride = LOADER_RELR_BYTES;
        t->va = img->relr_va;
        bytes = img->relr_bytes;
    }
    t->entries = bytes / t->stride;
}

/* Up to `limit` entries of table `t` from entry `at` into `buf`
 * (LOADER_RELOC_BATCH entries), returning the count. They are read from the
 * frames at the table's virtual address, the copy reloc_entry_ok protects:
 * two PT_LOADs may map the same file bytes at different addresses, and a
 * relocation may change the other copy. */
static uint32_t reloc_batch(const struct reloc_table *t, uint32_t at,
                            uint32_t limit, uint8_t *buf)
{
    uint32_t n = t->entries - at;
    uint32_t va = t->va + at * t->stride;
    uint32_t left;

    if (n > limit)
        n = limit;
    if (n > LOADER_RELOC_BATCH)
        n = LOADER_RELOC_BATCH;
    for (left = n * t->stride; left;) {
        uint32_t room;
        const uint8_t *src = image_dst(va, &room);
        uint32_t part = left < room ? left : room;

        memcpy(buf, src, part);
        buf += part;
        va += part;
        left -= part;
    }
    return n;
}

static int overlaps(uint32_t a, uint32_t a_bytes, uint32_t b, uint32_t b_bytes)
{
    return b_bytes != 0U && a < b + b_bytes && b < a + a_bytes;
}

/* Spec 2.2 rule 5: a target is an aligned whole word in the memory of one
 * PT_LOAD. The tables are applied where they lie, so a relocation of a word
 * of a table would change entries yet to be applied: a target in any of the
 * three tables is refused too (no linker writes one). */
static int reloc_target_ok(const struct load_image *img, uint32_t r)
{
    return (r & 3u) == 0u && in_load_memory(img, r, 4u) &&
           !overlaps(r, 4u, img->rel_va, img->rel_bytes) &&
           !overlaps(r, 4u, img->rela_va, img->rela_bytes) &&
           !overlaps(r, 4u, img->relr_va, img->relr_bytes);
}

/* A REL or RELA entry: R_ARM_RELATIVE with symbol 0 and a good target. */
static int reloc_entry_ok(const struct load_image *img, const uint8_t *rel)
{
    uint32_t info = rd32(rel + 4u);

    return (info & 0xffu) == R_ARM_RELATIVE && (info >> 8) == 0u &&
           reloc_target_ok(img, rd32(rel));
}

/* The relocations one RELR word names: 1 for an address, the set bits 1 to
 * 31 of a bitmap. */
static uint32_t relr_word_relocs(uint32_t e)
{
    return (e & 1u) ? (uint32_t)__builtin_popcount(e >> 1) : 1u;
}

/* What a RELR word counts against a pass: its relocations, and 1 for a
 * bitmap without any, so a pass also reads a bounded number of words. */
static uint32_t relr_word_cost(uint32_t e)
{
    uint32_t n = relr_word_relocs(e);

    return n ? n : 1u;
}

/* One RELR word of the check pass (spec 2.2 rule 5). An address relocates
 * the word there, and the next address is the word after it; bit i of a
 * bitmap relocates the word i - 1 words past the next address, which then
 * moves on by 31 words. The first word is an address. The next address may
 * run past the 32-bit space only where no bit is set. */
static int relr_check_word(const struct load_image *img, uint32_t e)
{
    uint32_t at;
    int ok;

    if (!(e & 1u)) {
        if (!reloc_target_ok(img, e))
            return 0;
        g_relr_have = 1U;
        g_relr_where_ok = e <= UINT32_MAX - 4u;
        g_relr_where = e + 4u;
        return 1;
    }
    if (!g_relr_have)
        return 0;
    for (at = g_relr_where, ok = g_relr_where_ok, e >>= 1; e != 0u; e >>= 1) {
        if ((e & 1u) && (!ok || !reloc_target_ok(img, at)))
            return 0;
        if (at > UINT32_MAX - 4u)
            ok = 0;
        else
            at += 4u;
    }
    if (g_relr_where > UINT32_MAX - LOADER_RELR_SPAN * 4u)
        g_relr_where_ok = 0U;
    else
        g_relr_where += LOADER_RELR_SPAN * 4u;
    return 1;
}

static int prepare_loaded_image(void)
{
    uint8_t buf[LOADER_RELOC_BATCH * LOADER_RELA_BYTES];
    uint32_t processed = 0U;
    uint32_t read_bytes = 0U;

    if (!g_reloc_prepare_started) {
        int rc = parse_elf(&g_image);

        if (rc != AAR_OK)
            return rc;
        if (!g_frames_ok) {
            /* A valid image whose frames could not be had: over the
             * process limit, past the heap range or more than the pool
             * gives. Its relocation tables were not kept, so an image
             * for another API is refused for that without them. */
            if (g_image.unsupported_api)
                return AAR_E_VERSION;
            zzapp_services_note_refusal(AAR_REASON_MEMORY);
            return AAR_E_NOMEM;
        }
        if (!g_image.unsupported_api &&
            !image_commit_fits_limit(&g_image)) {
            zzapp_services_note_refusal(AAR_REASON_MEMORY);
            return AAR_E_NOMEM;
        }
        g_reloc_prepare_started = 1U;
    }

    /* Unsupported images are validated too. A pass checks at most
     * ZZAPP_LOADER_RELOC_CHUNK_ENTRIES relocations; a RELR word counts the
     * relocations it names, and one that does not fit waits for the next
     * pass. */
    while (g_reloc_section < LOADER_RELOC_TABLES &&
           processed < ZZAPP_LOADER_RELOC_CHUNK_ENTRIES) {
        struct reloc_table t;

        reloc_table_of(&g_image, g_reloc_section, &t);
        while (g_reloc_entry < t.entries &&
               processed < ZZAPP_LOADER_RELOC_CHUNK_ENTRIES) {
            uint32_t n = reloc_batch(&t, g_reloc_entry,
                                     ZZAPP_LOADER_RELOC_CHUNK_ENTRIES -
                                         processed, buf);
            uint32_t i;

            for (i = 0U; i < n; i++) {
                const uint8_t *entry = buf + i * t.stride;

                if (t.kind == LOADER_RELOC_RELR) {
                    uint32_t e = rd32(entry);
                    uint32_t cost = relr_word_cost(e);

                    if (processed != 0U &&
                        processed + cost > ZZAPP_LOADER_RELOC_CHUNK_ENTRIES)
                        break;
                    if (!relr_check_word(&g_image, e))
                        return AAR_E_INVAL;
                    g_image.relr_relocs += relr_word_relocs(e);
                    processed += cost;
                } else {
                    if (!reloc_entry_ok(&g_image, entry))
                        return AAR_E_INVAL;
                    processed++;
                }
            }
            g_reloc_entry += i;
            read_bytes += i * t.stride;
            if (i < n)
                break;
        }
        if (g_reloc_entry < t.entries)
            break;
        g_reloc_section++;
        g_reloc_entry = 0U;
    }
    loader_note_work(read_bytes, ZZAPP_LOADER_WORK_RELOC);
    if (g_reloc_section != LOADER_RELOC_TABLES)
        return ZZAPP_LOADER_IN_PROGRESS;
    if (g_image.unsupported_api)
        return AAR_E_VERSION;
    g_image_prepared = 1;
    /* Do not combine the final extraction slice with allocation or zeroing. */
    return ZZAPP_LOADER_IN_PROGRESS;
}

/* Where one application pass writes: the flat host window, or the image
 * frames and the span of words written but not yet flushed. */
struct apply_ctx {
#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    zzapp_proc_t *proc;
    uintptr_t span_lo;
    uintptr_t span_hi;
#endif
    uint32_t relocs;
};

/* The word at image offset `roff` becomes its addend plus the load bias: the
 * word itself (REL, RELR) or `addend` (RELA, `in_entry` set). */
static int relocate_word(struct apply_ctx *c, uint32_t roff, int in_entry,
                         uint32_t addend)
{
#if defined(ZZAPP_HOST_TEST) && !defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    uint32_t place = (in_entry ? addend : rd32(g_mem + roff)) + g_card;

    memcpy(g_mem + roff, &place, sizeof(place));
#else
    uint8_t *target = c->proc ? image_frame_ptr(c->proc, roff) : NULL;
    uint32_t place;

    if (!target)
        return 0;
    place = (in_entry ? addend : rd32(target)) + g_card;
    memcpy(target, &place, sizeof(place));
    /* One flush per contiguous span replaces one flush per word. Each word
     * is flushed after its write and before this pass returns, so the point
     * of coherency is reached exactly as before; words farther apart than a
     * cache line never merge into an over-wide range flush. */
    if (c->span_lo &&
        ((uintptr_t)target > c->span_hi + ZZAPP_LOADER_CACHE_LINE_BYTES ||
         (uintptr_t)target + sizeof(place) + ZZAPP_LOADER_CACHE_LINE_BYTES <
             c->span_lo)) {
        Xil_L1DCacheFlushRange((INTPTR)c->span_lo,
                               (uint32_t)(c->span_hi - c->span_lo));
        c->span_lo = (uintptr_t)target;
        c->span_hi = c->span_lo + sizeof(place);
    } else {
        if (c->span_lo == 0U || (uintptr_t)target < c->span_lo)
            c->span_lo = (uintptr_t)target;
        if ((uintptr_t)target + sizeof(place) > c->span_hi)
            c->span_hi = (uintptr_t)target + sizeof(place);
    }
#endif
    c->relocs++;
    return 1;
}

/* One checked RELR word: an address, or the set bits of a bitmap from the
 * next address, which then moves on by 31 words. */
static int relr_apply_word(struct apply_ctx *c, uint32_t e)
{
    uint32_t at;

    if (!(e & 1u)) {
        g_relr_apply_where = e + 4u;
        return relocate_word(c, e, 0, 0U);
    }
    for (at = g_relr_apply_where, e >>= 1; e != 0u; e >>= 1, at += 4u)
        if ((e & 1u) && !relocate_word(c, at, 0, 0U))
            return 0;
    g_relr_apply_where += LOADER_RELR_SPAN * 4u;
    return 1;
}

/* The checked tables, read again from the frames (the targets are in no
 * table, so applying never changes an entry yet to be read): REL, RELA, then
 * RELR, at most ZZAPP_LOADER_RELOC_APPLY_CHUNK_ENTRIES relocations a pass,
 * counted as in the check pass. */
static int apply_loaded_relocations(void)
{
    uint8_t buf[LOADER_RELOC_BATCH * LOADER_RELA_BYTES];
    uint32_t applied = 0U;
    uint32_t read_bytes = 0U;
    struct apply_ctx c;

    memset(&c, 0, sizeof(c));
#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    c.proc = zzapp_proc_slot(loader_pid());
#endif
    while (g_reloc_apply_section < LOADER_RELOC_TABLES &&
           applied < ZZAPP_LOADER_RELOC_APPLY_CHUNK_ENTRIES) {
        struct reloc_table t;

        reloc_table_of(&g_image, g_reloc_apply_section, &t);
        while (g_reloc_apply < t.entries &&
               applied < ZZAPP_LOADER_RELOC_APPLY_CHUNK_ENTRIES) {
            uint32_t n = reloc_batch(&t, g_reloc_apply,
                                     ZZAPP_LOADER_RELOC_APPLY_CHUNK_ENTRIES -
                                         applied, buf);
            uint32_t i;

            for (i = 0U; i < n; i++) {
                const uint8_t *rel = buf + i * t.stride;
                int ok;

                if (t.kind == LOADER_RELOC_RELR) {
                    uint32_t e = rd32(rel);
                    uint32_t cost = relr_word_cost(e);

                    if (applied != 0U &&
                        applied + cost > ZZAPP_LOADER_RELOC_APPLY_CHUNK_ENTRIES)
                        break;
                    ok = relr_apply_word(&c, e);
                    applied += cost;
                } else {
                    ok = relocate_word(&c, rd32(rel),
                                       t.kind == LOADER_RELOC_RELA,
                                       t.kind == LOADER_RELOC_RELA ?
                                           rd32(rel + 8u) : 0U);
                    applied++;
                }
                if (!ok)
                    return AAR_E_INVAL;
            }
            g_reloc_apply += i;
            read_bytes += i * t.stride;
            if (i < n)
                break;
        }
        if (g_reloc_apply < t.entries)
            break;
        g_reloc_apply_section++;
        g_reloc_apply = 0U;
    }
#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    if (c.span_lo)
        Xil_L1DCacheFlushRange((INTPTR)c.span_lo,
                               (uint32_t)(c.span_hi - c.span_lo));
#endif
    loader_note_relocs(c.relocs);
    loader_note_work(read_bytes, ZZAPP_LOADER_WORK_APPLY);
    return g_reloc_apply_section == LOADER_RELOC_TABLES ?
        AAR_OK : ZZAPP_LOADER_IN_PROGRESS;
}

/* Adds the pass that began at `started` to a total and a longest pass. */
static void loader_note_time(uint32_t *total, uint32_t *longest,
                             uint64_t started)
{
    uint32_t us = (uint32_t)(loader_now_us() - started);

    *total += us;
    if (us > *longest)
        *longest = us;
}

/* One line per loaded image, from the card's clock: the whole load from
 * LOAD_BEGIN, LOAD_END from its first pass, and the relocation passes. */
static void loader_report(void)
{
#ifndef ZZAPP_HOST_TEST
    uint64_t now = loader_now_us();

    printf("[app] loaded %lu KiB, %lu relocations (%lu from a RELR table of "
           "%lu bytes): %lu ms from LOAD_BEGIN, "
           "LOAD_END %lu ms in %lu passes (relocation checks %lu ms, "
           "longest pass %lu us; applied in %lu ms, longest pass %lu us)\r\n",
           (unsigned long)(g_file_end >> 10),
           (unsigned long)(g_image.rel_bytes / LOADER_REL_BYTES +
                           g_image.rela_bytes / LOADER_RELA_BYTES +
                           g_image.relr_relocs),
           (unsigned long)g_image.relr_relocs,
           (unsigned long)g_image.relr_bytes,
           (unsigned long)((now - g_begin_us) / 1000U),
           (unsigned long)((now - g_end_us) / 1000U),
           (unsigned long)g_end_passes,
           (unsigned long)(g_check_us / 1000U),
           (unsigned long)g_check_max_us,
           (unsigned long)(g_apply_us / 1000U),
           (unsigned long)g_apply_max_us);
#endif
}

int zzapp_loader_end(void)
{
    uint64_t started;
    int rc;

    if (zzapp_loader_state() != ZZAPP_ST_LOADING || !g_head)
        return AAR_E_INVAL;
    /* A LOAD_CHUNK still takes its passes. */
    if (g_load_phase == LOADER_LOAD_ALLOC || g_load_phase == LOADER_LOAD_FLUSH)
        return AAR_E_INVAL;
    started = loader_now_us();
    if (g_end_passes++ == 0U)
        g_end_us = started;
    if (!g_image_prepared) {
        rc = g_forced ? g_forced : prepare_loaded_image();
        loader_note_time(&g_check_us, &g_check_max_us, started);
        if (rc == AAR_E_NOMEM && g_forced)
            zzapp_services_note_refusal(AAR_REASON_MEMORY);
        if (rc == ZZAPP_LOADER_IN_PROGRESS)
            return rc;
        if (rc != AAR_OK) {
            drop_arena();
            zzapp_loader_set_state(ZZAPP_ST_IDLE);
            return rc;
        }
    }
#if defined(ZZAPP_HOST_TEST) && !defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    /* The flat window has no heap or stack frames and no address space. */
    rc = zero_image_gaps();
#else
    rc = map_loaded_image(&g_image);
#endif
    if (rc == ZZAPP_LOADER_IN_PROGRESS)
        return rc;
    if (rc != AAR_OK)
        goto failed;
    started = loader_now_us();
    rc = apply_loaded_relocations();
    loader_note_time(&g_apply_us, &g_apply_max_us, started);
    if (rc == ZZAPP_LOADER_IN_PROGRESS)
        return rc;
    if (rc != AAR_OK)
        goto failed;
    reset_relocs();
    rc = zzapp_loader_set_image(g_image.entry, g_image.image_end,
                                g_image.stack_bytes, g_image.note_flags,
                                g_image.min_heap_bytes);
    if (rc != AAR_OK) {
        zzapp_services_note_refusal(AAR_REASON_MEMORY);
        goto failed;
    }
    g_ready = 1;
    loader_report();
    /* Nothing reads the uploaded file again. */
    free_load_buffers();
    return AAR_OK;

failed:
    drop_arena();
    zzapp_loader_set_state(ZZAPP_ST_IDLE);
    return rc;
}

/* The claim goes on: the resources go back and the host state is idle (the
 * control block's IDLE is published by the retire that ends the claim). */
int zzapp_loader_abort(void)
{
    uint32_t state = zzapp_loader_state();

    if (state != ZZAPP_ST_LOADING && state != ZZAPP_ST_STARTING)
        return AAR_E_BUSY;
    drop_arena();
    zzapp_loader_set_state(ZZAPP_ST_IDLE);
    return AAR_OK;
}

int zzapp_loader_alloc_back(uint32_t bytes, uint32_t *addr_out)
{
    uint32_t addr;

    if (!addr_out || !bytes)
        return AAR_E_INVAL;
    if (g_back)
        return AAR_E_BUSY;
    if (!g_owner)
        return AAR_E_INVAL;
    /* A firmware-owned display allocation cannot consume the app arena's
     * class budget, which is already fully reserved by the live arena. */
    g_back_owner = CARD_POOL_OWNER(CARD_POOL_CLASS_APP_DISPLAY, g_owner);
    addr = pool_alloc(bytes, g_back_owner);
    if (!addr) {
        g_back_owner = 0;
        return AAR_E_NOMEM;
    }
    g_back = addr;
    *addr_out = addr;
    return AAR_OK;
}

void zzapp_loader_free_back(uint32_t addr)
{
    if (!addr || addr != g_back)
        return;
#if !defined(ZZAPP_HOST_TEST) || defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
    card_pool_free(&card_pool, g_back, g_back_owner);
#else
    free(g_host_back);
    g_host_back = NULL;
#endif
    g_back = 0;
}

uint32_t zzapp_loader_card(void)
{
    return loader_rec_or_null() ? g_card : 0U;
}

uint8_t *zzapp_loader_mem(void)
{
    return loader_rec_or_null() ? g_mem : NULL;
}

int zzapp_loader_ready(void)
{
    return loader_rec_or_null() ? g_ready : 0;
}

void zzapp_loader_release(void)
{
    drop_arena();
}

#ifdef ZZAPP_HOST_TEST
uint32_t zzapp_test_arena_card(void)
{
    return loader_rec_or_null() ? g_card : 0U;
}

uint8_t *zzapp_test_arena_mem(void)
{
    return loader_rec_or_null() ? g_mem : NULL;
}
uint32_t zzapp_test_loader_zero_last_bytes(void)
{
    return loader_rec_or_null() ? g_host_zero_last_bytes : 0U;
}
uint32_t zzapp_test_loader_work_last_bytes(void)
{
    return loader_rec_or_null() ? g_host_work_last_bytes : 0U;
}

#if defined(ZZAPP_HOST_TEST) && defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST)
uint32_t zzapp_test_loader_flush_count(void)
{
    return g_host_flush_count;
}

int zzapp_test_loader_flush_range(uint32_t index, uintptr_t *addr,
                                  uint32_t *bytes)
{
    if (index >= g_host_flush_count)
        return 0;
    *addr = g_host_flush[index].addr;
    *bytes = g_host_flush[index].bytes;
    return 1;
}

uint32_t zzapp_test_loader_flush_dropped(void)
{
    return g_host_flush_dropped;
}

uint32_t zzapp_test_loader_reloc_entries_last(void)
{
    return loader_rec_or_null() ? g_host_reloc_last_entries : 0U;
}
#endif
#if defined(ZZAPP_LOADER_INCREMENTAL_HOST_TEST) && \
    !defined(ZZAPP_LOADER_REAL_AS_HOST_TEST)
uint32_t zzapp_test_loader_mapping_calls(void)
{
    return g_host_mapping_calls;
}
#else
uint32_t zzapp_test_loader_mapping_calls(void)
{
    return 0U;
}
#endif

uint32_t zzapp_test_loader_work_last_kind(void)
{
    return loader_rec_or_null() ? g_host_work_last_kind : 0U;
}
#endif
