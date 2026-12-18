#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "aar/app.h"
#include "aar/transport.h"
#include "zzapp_runtime.h"
#include "loader_feed.h"
#include "zzapp_xport.h"
#include "aar_note_image.h"
#include "host_card_pool.h"
#include "xil_cache.h"
#include "zzapp_as.h"

/* Every scenario starts from a fresh arena with record 0 admitted, as the
 * services layer does at claim. */
static void boot_with_record(void)
{
    (zzapp_boot_init)();
    assert(zzapp_test_admit() == 0U);
}
#define zzapp_boot_init() boot_with_record()

/* The firmware's newlib heap is about 7.9 MB for all of the firmware, so a
 * loader allocation that grows with the image cannot come from it. The test
 * links with --wrap=malloc: while `heap_capped` is set, one malloc above
 * 1 MiB fails, as a copy of a large relocation table does on the card. */
void *__real_malloc(size_t bytes);
void *__wrap_malloc(size_t bytes);
static int heap_capped;
static uint32_t heap_refused;

void *__wrap_malloc(size_t bytes)
{
    if (heap_capped && bytes > (1U << 20)) {
        heap_refused++;
        return NULL;
    }
    return __real_malloc(bytes);
}
int zzapp_loader_have_image(void);
uint32_t zzapp_test_loader_flush_count(void);
int zzapp_test_loader_flush_range(uint32_t index, uintptr_t *addr,
                                  uint32_t *bytes);
uint32_t zzapp_test_loader_flush_dropped(void);
uint32_t zzapp_test_loader_reloc_entries_last(void);
uint32_t zzapp_test_loader_work_last_kind(void);
static uint32_t selected_slot;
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
struct xil_cache_mock_state g_xil_cache_mock;
void smp_raw_spin_unlock(volatile uint32_t *word) { *word = 0U; }

uint32_t zzapp_services_current_pid(void)
{
    return selected_slot;
}
static int start_pending;
static int dynamic_started;
static uint32_t start_argc;
static int argv_started;
static uint32_t launcher_memory_limit;
static int start_entered_result = AAR_OK;
static uint32_t start_entered_generation;

int zzapp_services_start_entered(uint32_t generation)
{
    start_entered_generation = generation;
    return start_entered_result;
}


uint32_t zzapp_services_memory_limit(void)
{
    return launcher_memory_limit;
}

/* The refusal reason the loader noted last. */
static uint32_t last_refusal;

void zzapp_services_note_refusal(uint32_t reason)
{
    last_refusal = reason;
}


int zzapp_services_take_start(uint32_t *argc)
{
    if (!start_pending)
        return 0;
    start_pending = 0;
    *argc = start_argc;
    return 1;
}

void zzapp_host_heap(void **base, uint32_t *bytes);

static void argv_entry(const void *api_ptr, int argc, char **argv)
{
    void *base;
    uint32_t bytes;

    (void)api_ptr;
    assert(argc == 1);
    assert(strcmp(argv[0], "argv-test") == 0);
    zzapp_host_heap(&base, &bytes);
    assert(base > (void *)argv[0]);
    assert(bytes != 0u);
    argv_started = 1;
}

static int full_argv_started;

/* Sixteen arguments of 127 bytes: the limits QUERY advertises. */
static void full_argv_entry(const void *api_ptr, int argc, char **argv)
{
    int i;

    (void)api_ptr;
    assert(argc == (int)ZZAPP_ARGV_MAX);
    for (i = 0; i < argc; i++) {
        assert(strlen(argv[i]) == ZZAPP_ARGV_STR_MAX - 1u);
        assert(argv[i][0] == (char)('a' + i));
        assert(argv[i][ZZAPP_ARGV_STR_MAX - 2u] == (char)('a' + i));
    }
    assert(argv[argc] == NULL);
    full_argv_started = 1;
}
static int rejected_started;

static void rejected_entry(const void *api_ptr, int argc, char **argv)
{
    (void)api_ptr;
    (void)argc;
    (void)argv;
    rejected_started = 1;
}



static void dynamic_entry(const void *api_ptr, int argc, char **argv)
{
    const aar_api *api = api_ptr;
    void *base;
    void *old_break;
    uint32_t bytes;

    assert(argc == 1);
    assert(argv != NULL);
    assert(strcmp(argv[0], "dynamic-argv") == 0);
    zzapp_host_heap(&base, &bytes);
    assert(base > (void *)argv[0]);
    assert(bytes != 0u);
    assert(api->heap_grow(1u << 20, &old_break) == AAR_OK);
    assert(old_break != NULL);
    assert(api->heap_shrink(1u << 20, NULL) == AAR_OK);
    dynamic_started = 1;
}

static int boundary_started;
static int boundary_argc;
static char *boundary_argv0;
static uint32_t boundary_frames;

static void boundary_entry(const void *api_ptr, int argc, char **argv)
{
    (void)api_ptr;
    boundary_argc = argc;
    boundary_argv0 = argv ? argv[0] : (char *)1;
    boundary_frames = zzapp_proc_slot(0)->heap_frame_count;
    boundary_started = 1;
}

static void crossing_entry(const void *api_ptr, int argc, char **argv)
{
    (void)api_ptr;
    assert(argc == 1);
    assert(argv != NULL && argv[0] != NULL);
    assert(strcmp(argv[0], "frame-crossing-arg") == 0);
    boundary_started = 1;
}



#define IMAGE_BYTES 0x200u
#define PHOFF 52u
#define LOAD_OFF 0x100u
#define NOTE_OFF TEST_NOTE_OFF
#define RELA_OFF 0x0d0u
#define LOADER_UPLOAD_CHUNK_BYTES (64U * 1024U)
#define LOADER_ZERO_CHUNK_BYTES (32U * 1024U)
#define LOADER_COPY_CHUNK_BYTES (48U * 1024U)
#define LOADER_MAP_CHUNK_BYTES (96U * 1024U)
#define LOADER_RELOC_PREPARE_ENTRIES 512U
#define LOADER_RELOC_APPLY_ENTRIES 256U
/* Mirror of the loader's pass kinds (zzapp_loader.c). */
#define TEST_WORK_KIND_ZERO  1U
#define TEST_WORK_KIND_COPY  2U
#define TEST_WORK_KIND_MAP   3U
#define TEST_WORK_KIND_RELOC 4U
#define TEST_WORK_KIND_APPLY 5U
#define TEST_WORK_KIND_ALLOC 6U
#define SHOFF 0x180u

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

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint8_t *app_memory(uint32_t slot, uint32_t offset)
{
    zzapp_proc_t *proc = zzapp_proc_slot(slot);

    return (uint8_t *)(uintptr_t)(proc->image_frames[offset >> 20] +
                                  (offset & ((1U << 20) - 1U)));
}


/* The dynamic section sits at DYN_OFF, 32 bytes. make_image gives it a bare
 * DT_NULL; make_reloc_image names a relocation table in it. */
#define DYN_OFF 0x0e0u
#define DT_BYTES 32u

static void put_dynamic_header(uint8_t *image, uint32_t dyn_off)
{
    uint8_t *ph = image + PHOFF + 64U;

    put32(ph + 0, 2);                     /* PT_DYNAMIC */
    put32(ph + 4, dyn_off);
    put32(ph + 8, dyn_off);
    put32(ph + 16, DT_BYTES);
    put32(ph + 20, DT_BYTES);
    put32(ph + 24, 4);                    /* PF_R */
}

/* Moves the program header table to `table_off`, which must have 128 bytes
 * free, and adds a zeroed fourth header, returned. The first three are the
 * ones make_image wrote (PT_LOAD, PT_NOTE, PT_DYNAMIC). The three slots
 * below LOAD_OFF hold no more headers, and a test with two PT_LOAD segments
 * needs the fourth. */
static uint8_t *grow_phdrs(uint8_t *image, uint32_t table_off)
{
    memcpy(image + table_off, image + PHOFF, 3U * 32U);
    memset(image + table_off + 3U * 32U, 0, 32U);
    put32(image + 28, table_off);
    put16(image + 44, 4);
    put16(image + 48, 0);                 /* no section headers */
    return image + table_off;
}

static void make_image(uint8_t image[IMAGE_BYTES])
{
    uint8_t *ph;
    uint8_t *note;


    memset(image, 0, IMAGE_BYTES);
    image[0] = 0x7f; image[1] = 'E'; image[2] = 'L'; image[3] = 'F';
    image[4] = 1; image[5] = 1; image[6] = 1;
    put16(image + 16, 3);                 /* ET_DYN */
    put16(image + 18, 40);                /* EM_ARM */
    put32(image + 24, LOAD_OFF);
    put32(image + 28, PHOFF);
    put32(image + 32, SHOFF);
    put32(image + 36, 0x05000400);       /* EABI 5, hard-float */
    put16(image + 40, 52);
    put16(image + 42, 32);
    put16(image + 44, 3);
    put16(image + 46, 40);
    put16(image + 48, 1);

    ph = image + PHOFF;
    put32(ph + 0, 1);                     /* PT_LOAD */
    put32(ph + 4, LOAD_OFF);
    put32(ph + 8, LOAD_OFF);
    put32(ph + 16, 4);
    put32(ph + 20, 8);
    put32(ph + 24, 1);                    /* PF_X */
    ph += 32;
    put32(ph + 0, 4);                     /* PT_NOTE */
    put32(ph + 4, NOTE_OFF);
    put32(ph + 16, TEST_NOTE_BYTES);

    note = image + NOTE_OFF;
    test_note_init(note);

    put_dynamic_header(image, DYN_OFF);   /* an empty dynamic section */
    put32(image + 48, 0);                 /* no section headers */
}

/*
 * Relocations come from PT_DYNAMIC. The first PT_LOAD maps the file from
 * offset 0 (so a table in the header area has a virtual address), the
 * dynamic section sits at `dyn_off` and names a REL or RELA table at
 * `table_va`, the third program header.
 */

static void load0_from_file_start(uint8_t *image, uint32_t filesz,
                                  uint32_t memsz)
{
    uint8_t *ph = image + PHOFF;

    put32(ph + 4, 0);
    put32(ph + 8, 0);
    put32(ph + 16, filesz);
    put32(ph + 20, memsz);
}

static void add_dynamic(uint8_t *image, uint32_t dyn_off, uint32_t table_va,
                        uint32_t table_bytes, int use_rela)
{
    uint8_t *dyn = image + dyn_off;

    memset(dyn, 0, DT_BYTES);
    put32(dyn + 0, use_rela ? 7u : 17u);      /* DT_RELA / DT_REL */
    put32(dyn + 4, table_va);
    put32(dyn + 8, use_rela ? 8u : 18u);      /* DT_RELASZ / DT_RELSZ */
    put32(dyn + 12, table_bytes);
    put32(dyn + 16, use_rela ? 9u : 19u);     /* DT_RELAENT / DT_RELENT */
    put32(dyn + 20, use_rela ? 12u : 8u);
    put_dynamic_header(image, dyn_off);
}

/* One relocation of the word at LOAD_OFF, by RELA (addend in the entry) or
 * by REL (addend is the target word). */
static void make_reloc_image(uint8_t image[IMAGE_BYTES], int use_rela)
{
    make_image(image);
    load0_from_file_start(image, LOAD_OFF + 4U, LOAD_OFF + 8U);
    put32(image + RELA_OFF + 0, LOAD_OFF);
    put32(image + RELA_OFF + 4, 23);      /* R_ARM_RELATIVE, symbol zero */
    if (use_rela) {
        put32(image + RELA_OFF + 8, LOAD_OFF);
        add_dynamic(image, DYN_OFF, RELA_OFF, 12U, 1);
    } else {
        put32(image + LOAD_OFF, LOAD_OFF);
        add_dynamic(image, DYN_OFF, RELA_OFF, 8U, 0);
    }
}
static uint32_t successful_loads;

static void assert_pass_work_bounded(void)
{
    uint32_t zero = zzapp_test_loader_zero_last_bytes();
    uint32_t work = zzapp_test_loader_work_last_bytes();
    uint32_t kind = zzapp_test_loader_work_last_kind();

    /* XTime spans use COUNTS_PER_SECOND = CPU/2, about 333 MHz on the
     * 666 MHz CPU. These are the production loader's measured pass bounds. */
    assert(zero <= LOADER_ZERO_CHUNK_BYTES);
    assert(zzapp_test_loader_reloc_entries_last() <=
           LOADER_RELOC_APPLY_ENTRIES);
    if (work == 0U)
        return;
    switch (kind) {
    case TEST_WORK_KIND_ZERO:
        assert(work <= LOADER_ZERO_CHUNK_BYTES);
        break;
    case TEST_WORK_KIND_COPY:
        assert(work <= LOADER_COPY_CHUNK_BYTES);
        break;
    case TEST_WORK_KIND_MAP:
        assert(work <= LOADER_MAP_CHUNK_BYTES);
        break;
    case TEST_WORK_KIND_RELOC:
        assert(work <= LOADER_RELOC_PREPARE_ENTRIES * 16U);
        break;
    case TEST_WORK_KIND_APPLY:
        assert(work <= LOADER_RELOC_APPLY_ENTRIES * 16U);
        break;
    case TEST_WORK_KIND_ALLOC:
        break;
    default:
        assert(0);
    }
}

/* START's argv table and strings are in the load buffer the client filled. */
static void set_argv(const char *text, uint32_t bytes)
{
    zzapp_rec_t *rec = zzapp_rec_by_pid(0U);
    zzapp_xport_buf_t load;

    assert(rec != NULL);
    (void)zzapp_xport_block_free(rec, ZZAPP_XPORT_BLOCK_LOAD);
    assert(zzapp_xport_block_alloc(rec, ZZAPP_XPORT_BLOCK_LOAD,
                                   ZZAPP_LOAD_BUFFER_BYTES, &load) == AAR_OK);
    zzapp_put_be32((uint8_t *)load.ptr + ZZAPP_LOAD_ARGV_OFF +
                   ZZAPP_ARGV_OFFS_OFF, ZZAPP_LOAD_ARGV_OFF + ZZAPP_ARGV_STR_OFF);
    memcpy((uint8_t *)load.ptr + ZZAPP_LOAD_ARGV_OFF + ZZAPP_ARGV_STR_OFF,
           text, bytes);
}

/* START's argv area with ZZAPP_ARGV_MAX strings of ZZAPP_ARGV_STR_MAX - 1
 * bytes, laid out back to back after the offset table. */
static void set_argv_full(void)
{
    zzapp_rec_t *rec = zzapp_rec_by_pid(0U);
    zzapp_xport_buf_t load;
    uint8_t *area;
    uint32_t i;

    assert(rec != NULL);
    (void)zzapp_xport_block_free(rec, ZZAPP_XPORT_BLOCK_LOAD);
    assert(zzapp_xport_block_alloc(rec, ZZAPP_XPORT_BLOCK_LOAD,
                                   ZZAPP_LOAD_BUFFER_BYTES, &load) == AAR_OK);
    area = (uint8_t *)load.ptr;
    for (i = 0U; i < ZZAPP_ARGV_MAX; i++) {
        uint32_t off = ZZAPP_LOAD_ARGV_OFF + ZZAPP_ARGV_STR_OFF +
                       i * ZZAPP_ARGV_STR_MAX;

        zzapp_put_be32(area + ZZAPP_LOAD_ARGV_OFF + ZZAPP_ARGV_OFFS_OFF +
                       4u * i, off);
        memset(area + off, (int)('a' + i), ZZAPP_ARGV_STR_MAX - 1u);
        area[off + ZZAPP_ARGV_STR_MAX - 1u] = '\0';
    }
}

static int load_end(uint8_t image[IMAGE_BYTES])
{
    int rc;
    uint32_t passes = 0U;

    assert(zzapp_loader_begin() == AAR_OK);
    assert(test_loader_chunk(0, image, IMAGE_BYTES) == AAR_OK);
    do {
        rc = zzapp_loader_end();
        if (rc == ZZAPP_LOADER_IN_PROGRESS)
            assert_pass_work_bounded();
        passes++;
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    if (rc == AAR_OK)
        assert(successful_loads++ != 0U || passes > 1U);
    return rc;
}

static void test_large_load_is_bounded_and_exact(void)
{
    const uint32_t filesz = 2U << 20;
    const uint32_t memsz = 3U << 20;
    const uint32_t image_bytes = LOAD_OFF + filesz;
    uint8_t *image = malloc(image_bytes);
    uint32_t offset;
    uint32_t passes = 0U;
    uint32_t max_work = 0U;
    uint32_t max_zero = 0U;
    int rc;

    assert(image != NULL);
    memset(image, 0, image_bytes);
    make_image(image);
    put32(image + PHOFF + 16U, filesz);
    put32(image + PHOFF + 20U, memsz);
    test_note_set(image + NOTE_OFF, TEST_NOTE_W_MIN_HEAP_MIB, 1U);
    put32(image + SHOFF + 4U, 0U);
    for (offset = 0U; offset < filesz; offset++)
        image[LOAD_OFF + offset] = (uint8_t)(offset * 29U + 17U);

    assert(zzapp_loader_begin() == AAR_OK);
    for (offset = 0U; offset < image_bytes;) {
        uint32_t chunk = image_bytes - offset;

        if (chunk > LOADER_UPLOAD_CHUNK_BYTES)
            chunk = LOADER_UPLOAD_CHUNK_BYTES;
        assert(test_loader_chunk(offset, image + offset, chunk) == AAR_OK);
        offset += chunk;
    }
    do {
        rc = zzapp_loader_end();
        if (rc == ZZAPP_LOADER_IN_PROGRESS) {
            assert_pass_work_bounded();
            if (zzapp_test_loader_work_last_bytes() > max_work)
                max_work = zzapp_test_loader_work_last_bytes();
            if (zzapp_test_loader_zero_last_bytes() > max_zero)
                max_zero = zzapp_test_loader_zero_last_bytes();
        }
        passes++;
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    assert(rc == AAR_OK);
    /* The per-pass budget splits this 2 MiB image with 1 MiB of .bss
     * across many passes of every phase. */
    assert(passes > 30U);
    assert(max_zero > LOADER_ZERO_CHUNK_BYTES / 2U);
    printf("large load: %u passes, max work %u bytes, max zero %u bytes\n",
           passes, max_work, max_zero);
    assert(memcmp(app_memory(0U, LOAD_OFF), image + LOAD_OFF, filesz) == 0);
    for (offset = 0U; offset < memsz - filesz; offset++)
        assert(app_memory(0U, LOAD_OFF + filesz)[offset] == 0U);
    zzapp_loader_release();
    free(image);
}

static void test_uniform_megabyte_segments_map_as_sections(void)
{
    const uint32_t text_bytes = 1U << 20;
    /* Inside the first segment and the loader's head buffer. */
    const uint32_t table_off = 0x400U;
    const uint32_t image_bytes = LOAD_OFF + text_bytes;
    const uint32_t section_memory = (7U << 12) | (1U << 16) |
                                    (1U << 3) | (1U << 2);
    uint8_t *image = calloc(1U, image_bytes);
    uint8_t *load;
    uint8_t *note;
    const uint32_t *l1;
    zzapp_proc_t *proc;
    uint32_t offset;
    int rc;

    assert(image != NULL);
    make_image(image);
    put32(image + 24U, 0U);
    load = grow_phdrs(image, table_off);
    put32(load + 8U, 0U);
    put32(load + 16U, text_bytes);
    put32(load + 20U, text_bytes);
    put32(load + 24U, 5U);
    load += 3U * 32U;
    put32(load + 0U, 1U);
    put32(load + 4U, 0U);
    put32(load + 8U, 1U << 20);
    put32(load + 16U, 0U);
    put32(load + 20U, 1U << 20);
    put32(load + 24U, 6U);
    note = image + NOTE_OFF;
    test_note_set(note, TEST_NOTE_W_MIN_HEAP_MIB, 1U);

    assert(zzapp_loader_begin() == AAR_OK);
    for (offset = 0U; offset < image_bytes;) {
        uint32_t count = image_bytes - offset;

        if (count > LOADER_UPLOAD_CHUNK_BYTES)
            count = LOADER_UPLOAD_CHUNK_BYTES;
        assert(test_loader_chunk(offset, image + offset, count) == AAR_OK);
        offset += count;
    }
    do {
        rc = zzapp_loader_end();
        if (rc == ZZAPP_LOADER_IN_PROGRESS)
            assert_pass_work_bounded();
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    assert(rc == AAR_OK);
    proc = zzapp_proc_slot(0U);
    l1 = zzapp_as_l1(&proc->as);
    assert((l1[ZZAPP_AS_WINDOW_BASE >> 20] & 3U) == 2U);
    assert((l1[(ZZAPP_AS_WINDOW_BASE >> 20) + 1U] & 3U) == 2U);
    assert((l1[ZZAPP_AS_WINDOW_BASE >> 20] & 0xfff00000U) ==
           proc->image_frames[0]);
    assert((l1[(ZZAPP_AS_WINDOW_BASE >> 20) + 1U] & 0xfff00000U) ==
           proc->image_frames[1]);
    assert((l1[ZZAPP_AS_WINDOW_BASE >> 20] & (3U << 10)) == (2U << 10));
    assert((l1[ZZAPP_AS_WINDOW_BASE >> 20] & (1U << 4)) == 0U);
    assert((l1[(ZZAPP_AS_WINDOW_BASE >> 20) + 1U] & (3U << 10)) ==
           (3U << 10));
    assert((l1[(ZZAPP_AS_WINDOW_BASE >> 20) + 1U] & (1U << 4)) != 0U);
    assert((l1[ZZAPP_AS_WINDOW_BASE >> 20] & (1U << 17)) != 0U);
    assert((l1[(ZZAPP_AS_WINDOW_BASE >> 20) + 1U] & (1U << 17)) != 0U);
    assert((l1[ZZAPP_AS_WINDOW_BASE >> 20] & section_memory) ==
           (0x15de6U & section_memory));
    assert((l1[(ZZAPP_AS_WINDOW_BASE >> 20) + 1U] & section_memory) ==
           (0x15de6U & section_memory));
    zzapp_loader_release();
    free(image);
}

static void test_page_mapped_flush_work_is_bounded(void)
{
    const uint32_t segment_bytes = 512U * 1024U;
    /* Inside the segment and the loader's head buffer, after the pattern
     * below is written. */
    const uint32_t table_off = LOAD_OFF + 0x1000U;
    const uint32_t image_bytes = LOAD_OFF + segment_bytes;
    uint8_t *image = malloc(image_bytes);
    const uint32_t *l1;
    uint32_t offset;
    uint32_t seen_flushes;
    int rc;

    assert(image != NULL);
    uint8_t *load;

    make_image(image);
    for (offset = 0U; offset < segment_bytes; offset++)
        image[LOAD_OFF + offset] = (uint8_t)(offset * 29U + 17U);
    load = grow_phdrs(image, table_off);
    put32(load + 8U, 0U);
    put32(load + 16U, segment_bytes);
    put32(load + 20U, segment_bytes);
    put32(load + 24U, 5U);
    load += 3U * 32U;
    put32(load + 0U, 1U);
    put32(load + 4U, 0U);
    put32(load + 8U, segment_bytes);
    put32(load + 16U, 0U);
    put32(load + 20U, segment_bytes);
    put32(load + 24U, 6U);

    assert(zzapp_loader_begin() == AAR_OK);
    for (offset = 0U; offset < image_bytes;) {
        uint32_t count = image_bytes - offset;

        if (count > LOADER_UPLOAD_CHUNK_BYTES)
            count = LOADER_UPLOAD_CHUNK_BYTES;
        assert(test_loader_chunk(offset, image + offset, count) == AAR_OK);
        offset += count;
    }
    seen_flushes = zzapp_test_loader_flush_count();
    do {
        uint32_t flushes;
        uint32_t flushed = 0U;
        uint32_t f;

        rc = zzapp_loader_end();
        flushes = zzapp_test_loader_flush_count();
        for (f = seen_flushes; f < flushes; f++) {
            uintptr_t addr;
            uint32_t bytes;

            assert(zzapp_test_loader_flush_range(f, &addr, &bytes));
            (void)addr;
            flushed += bytes;
        }
        assert(flushed <= LOADER_MAP_CHUNK_BYTES);
        if (flushed != 0U) {
            assert(zzapp_test_loader_work_last_kind() ==
                   TEST_WORK_KIND_MAP);
            assert(zzapp_test_loader_work_last_bytes() == flushed);
        }
        seen_flushes = flushes;
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    assert(rc == AAR_OK);
    assert(seen_flushes != 0U);
    assert(zzapp_test_loader_flush_dropped() == 0U);
    l1 = zzapp_as_l1(&zzapp_proc_slot(0U)->as);
    assert((l1[ZZAPP_AS_WINDOW_BASE >> 20] & 3U) == 1U);
    assert(memcmp(app_memory(0U, 0U), image + LOAD_OFF, segment_bytes) == 0);
    assert(app_memory(0U, segment_bytes)[0] == 0U);
    zzapp_loader_release();
    free(image);
}

/* Every relocation targets the word after the dynamic section, outside the
 * table. */
static void make_relocation_stress_image(uint8_t *image, uint32_t bytes,
                                         uint32_t relocation_count)
{
    uint32_t dyn_off = RELA_OFF + relocation_count * 12U;
    uint32_t i;

    assert(bytes >= dyn_off + 40U);
    make_image(image);
    memset(image + RELA_OFF, 0, relocation_count * 12U);
    memset(image + dyn_off, 0, 40U);
    load0_from_file_start(image, bytes, 3U << 20);
    for (i = 0U; i < relocation_count; i++) {
        uint8_t *rel = image + RELA_OFF + i * 12U;

        put32(rel + 0U, dyn_off + DT_BYTES);
        put32(rel + 4U, 23U);
        put32(rel + 8U, LOAD_OFF);
    }
    add_dynamic(image, dyn_off, RELA_OFF, relocation_count * 12U, 1);
}

static void test_relocation_allocation_and_zero_use_separate_passes(void)
{
    const uint32_t relocation_count = 1517U;
    const uint32_t bytes = RELA_OFF + relocation_count * 12U + 40U;
    uint8_t *image = malloc(bytes);
    uint32_t offset;
    uint32_t pass;
    int rc;

    assert(image != NULL);
    zzapp_boot_init();
    make_relocation_stress_image(image, bytes, relocation_count);
    assert(zzapp_loader_begin() == AAR_OK);
    for (offset = 0U; offset < bytes;) {
        uint32_t chunk = bytes - offset;

        if (chunk > LOADER_UPLOAD_CHUNK_BYTES)
            chunk = LOADER_UPLOAD_CHUNK_BYTES;
        assert(test_loader_chunk(offset, image + offset, chunk) == AAR_OK);
        offset += chunk;
    }

    for (pass = 0U; pass < 3U; pass++) {
        uint32_t entries = pass < 2U ? LOADER_RELOC_PREPARE_ENTRIES :
                           relocation_count -
                               2U * LOADER_RELOC_PREPARE_ENTRIES;

        rc = zzapp_loader_end();
        assert(rc == ZZAPP_LOADER_IN_PROGRESS);
        assert(zzapp_test_loader_work_last_kind() == TEST_WORK_KIND_RELOC);
        assert(zzapp_test_loader_work_last_bytes() == entries * 12U);
        assert(zzapp_test_loader_zero_last_bytes() == 0U);
    }

    rc = zzapp_loader_end();
    assert(rc == ZZAPP_LOADER_IN_PROGRESS);
    assert(zzapp_test_loader_work_last_kind() == TEST_WORK_KIND_ALLOC);
    assert(zzapp_test_loader_work_last_bytes() != 0U);
    assert(zzapp_test_loader_zero_last_bytes() == 0U);

    rc = zzapp_loader_end();
    assert(rc == ZZAPP_LOADER_IN_PROGRESS);
    assert(zzapp_test_loader_work_last_kind() == TEST_WORK_KIND_ZERO);
    assert(zzapp_test_loader_zero_last_bytes() == LOADER_ZERO_CHUNK_BYTES);

    assert(zzapp_loader_abort() == AAR_OK);
    free(image);
}

static void test_abort_releases_each_loader_slice(void)
{
    const uint32_t relocation_count = 2U * 4096U + 1U;
    const uint32_t bytes = RELA_OFF + relocation_count * 12U + 40U;
    uint8_t *image = malloc(bytes);
    uint32_t abort_after = 0U;
    uint32_t aborted = 0U;
    int rc = ZZAPP_LOADER_IN_PROGRESS;

    assert(image != NULL);
    while (rc == ZZAPP_LOADER_IN_PROGRESS && aborted < 512U) {
        uint32_t in_progress = 0U;
        uint32_t offset;

        zzapp_boot_init();
        make_relocation_stress_image(image, bytes, relocation_count);
        assert(zzapp_loader_begin() == AAR_OK);
        for (offset = 0U; offset < bytes;) {
            uint32_t chunk = bytes - offset;

            if (chunk > LOADER_UPLOAD_CHUNK_BYTES)
                chunk = LOADER_UPLOAD_CHUNK_BYTES;
            assert(test_loader_chunk(offset, image + offset, chunk) == AAR_OK);
            offset += chunk;
        }
        do {
            rc = zzapp_loader_end();
            if (rc == ZZAPP_LOADER_IN_PROGRESS &&
                in_progress++ == abort_after) {
                assert(zzapp_loader_abort() == AAR_OK);
                assert(zzapp_test_arena_mem() == NULL);
                assert(zzapp_proc_slot(0)->memory.committed == 0U);
                aborted++;
                break;
            }
        } while (rc == ZZAPP_LOADER_IN_PROGRESS);
        abort_after++;
    }
    /* Covers relocation extraction, frame zero/copy/map/cache and relocation
     * application slices; every interrupted load must release its arena. */
    assert(rc == AAR_OK);
    zzapp_loader_release();
    free(image);
}

static void test_relocation_validation_is_sliced(void)
{
    const uint32_t relocation_count = 2U * LOADER_RELOC_PREPARE_ENTRIES + 1U;
    const uint32_t bytes = RELA_OFF + relocation_count * 12U + 40U;
    uint8_t *image = malloc(bytes);
    unsigned unsupported;

    /* The malformed entry sits in the third extraction chunk: a loader
     * that validates every entry in parse_elf's single pass rejects the
     * image on the first zzapp_loader_end() call, before any relocation
     * work has been reported. */
    assert(image != NULL);
    make_relocation_stress_image(image, bytes, relocation_count);
    put32(image + RELA_OFF + (relocation_count - 1U) * 12U + 4U, 22U);
    for (unsupported = 0U; unsupported < 2U; unsupported++) {
        uint32_t in_progress = 0U;
        uint32_t offset;
        int rc;

        zzapp_boot_init();
        if (unsupported)
            test_note_set(image + NOTE_OFF, TEST_NOTE_W_API_MINOR,
                          AAR_API_MINOR + 1u);
        assert(zzapp_loader_begin() == AAR_OK);
        for (offset = 0U; offset < bytes;) {
            uint32_t chunk = bytes - offset;

            if (chunk > LOADER_UPLOAD_CHUNK_BYTES)
                chunk = LOADER_UPLOAD_CHUNK_BYTES;
            assert(test_loader_chunk(offset, image + offset, chunk) == AAR_OK);
            offset += chunk;
        }
        do {
            rc = zzapp_loader_end();
            if (rc == ZZAPP_LOADER_IN_PROGRESS)
                in_progress++;
        } while (rc == ZZAPP_LOADER_IN_PROGRESS);
        assert(rc == AAR_E_INVAL);
        assert(in_progress >= 2U);
        assert(zzapp_test_arena_mem() == NULL);
        assert(zzapp_loader_state() == ZZAPP_ST_IDLE);
    }
    free(image);
}

#define SPAN_PACKED_RELOCS 1600U
#define SPAN_STRIDED_RELOCS 448U
#define SPAN_RELOC_COUNT (SPAN_PACKED_RELOCS + SPAN_STRIDED_RELOCS)

/* Packed words past the table (which ends below 0x6100), strided ones from
 * 1 MiB. */
static uint32_t span_reloc_offset(uint32_t i)
{
    if (i < SPAN_PACKED_RELOCS)
        return 0x8000U + i * 8U;
    return (1U << 20) + (i - SPAN_PACKED_RELOCS) * 0x1000U;
}

static void make_span_relocation_image(uint8_t *image, uint32_t bytes)
{
    uint32_t dyn_off = RELA_OFF + SPAN_RELOC_COUNT * 12U;
    uint32_t i;

    assert(bytes >= dyn_off + 40U);
    make_image(image);
    load0_from_file_start(image, bytes, 3U << 20);
    for (i = 0U; i < SPAN_RELOC_COUNT; i++) {
        uint8_t *rel = image + RELA_OFF + i * 12U;
        uint32_t off = span_reloc_offset(i);

        put32(rel + 0U, off);
        put32(rel + 4U, 23U);
        put32(rel + 8U, off);
    }
    add_dynamic(image, dyn_off, RELA_OFF, SPAN_RELOC_COUNT * 12U, 1);
}

static void test_relocation_passes_are_bounded_and_flushed(void)
{
    const uint32_t bytes = RELA_OFF + SPAN_RELOC_COUNT * 12U + 40U;
    uint8_t *image = malloc(bytes);
    uint32_t applied_total = 0U;
    uint32_t apply_flushes = 0U;
    uint32_t seen_flushes = 0U;
    uint32_t max_entries = 0U;
    uint32_t max_span = 0U;
    uint32_t card;
    uint32_t offset;
    uint32_t i;
    int rc = ZZAPP_LOADER_IN_PROGRESS;

    assert(image != NULL);
    zzapp_boot_init();
    make_span_relocation_image(image, bytes);
    assert(zzapp_loader_begin() == AAR_OK);
    for (offset = 0U; offset < bytes;) {
        uint32_t chunk = bytes - offset;

        if (chunk > LOADER_UPLOAD_CHUNK_BYTES)
            chunk = LOADER_UPLOAD_CHUNK_BYTES;
        assert(test_loader_chunk(offset, image + offset, chunk) == AAR_OK);
        offset += chunk;
    }
    while (rc == ZZAPP_LOADER_IN_PROGRESS) {
        uint32_t entries;
        uint32_t flushes;
        uint32_t j;

        rc = zzapp_loader_end();
        entries = zzapp_test_loader_reloc_entries_last();
        flushes = zzapp_test_loader_flush_count();
        if (entries > max_entries)
            max_entries = entries;
        assert(entries <= LOADER_RELOC_APPLY_ENTRIES);
        if (entries != 0U) {
            /* Every word written this pass is flushed this pass, after
             * the write: the flush may not slip to a later pass, or the
             * app's I-side could read a stale word. */
            apply_flushes += flushes - seen_flushes;
            for (j = 0U; j < entries; j++) {
                uintptr_t word = (uintptr_t)app_memory(
                    0U, span_reloc_offset(applied_total + j));
                uint32_t f;
                int covered = 0;

                for (f = seen_flushes; f < flushes; f++) {
                    uintptr_t addr;
                    uint32_t len;

                    assert(zzapp_test_loader_flush_range(f, &addr, &len));
                    if (len > max_span)
                        max_span = len;
                    if (word >= addr && word + 4U <= addr + len)
                        covered = 1;
                }
                assert(covered);
            }
            applied_total += entries;
        }
        seen_flushes = flushes;
    }
    assert(rc == AAR_OK);
    assert(applied_total == SPAN_RELOC_COUNT);
    assert(zzapp_test_loader_flush_dropped() == 0U);
    assert(max_entries > 1U);
    /* Packed relocations share one flush per span instead of one per
     * word: fewer than half as many flush calls as relocated words. */
    assert(apply_flushes * 2U < SPAN_RELOC_COUNT);
    /* No span grew wider than one pass of packed words plus slack. */
    assert(max_span <= LOADER_RELOC_APPLY_ENTRIES * 8U + 64U);
    card = zzapp_test_arena_card();
    for (i = 0U; i < SPAN_RELOC_COUNT; i++) {
        uint32_t off = span_reloc_offset(i);

        assert(get32(app_memory(0U, off)) == card + off);
    }
    printf("span relocs: %u entries, %u flushes, max span %u bytes, "
           "max entries/pass %u\n",
           SPAN_RELOC_COUNT, apply_flushes, max_span, max_entries);
    zzapp_loader_release();
    free(image);
}

/* ---- Relocation tables of any size --------------------------------------- */

/* More relocations than a copy of the table would fit in the firmware heap
 * (16 bytes each, about 480000 at most): a REL table of 4.8 MB, as GNU ld
 * writes for A32, followed by the dynamic section and the relocated words.
 * Word i holds its own offset as the addend. */
#define BIG_RELOCS 600000U
#define BIG_DYN_OFF (RELA_OFF + BIG_RELOCS * 8U)
#define BIG_DATA_OFF ((BIG_DYN_OFF + DT_BYTES + 0xfffU) & ~0xfffU)
#define BIG_BYTES (BIG_DATA_OFF + BIG_RELOCS * 4U)

static uint32_t big_target(uint32_t i)
{
    return BIG_DATA_OFF + i * 4U;
}

static uint8_t *make_big_relocation_image(void)
{
    uint8_t *image = malloc(BIG_BYTES);
    uint32_t i;

    assert(image != NULL);
    memset(image, 0, BIG_BYTES);
    make_image(image);
    load0_from_file_start(image, BIG_BYTES, BIG_BYTES + (1U << 20));
    for (i = 0U; i < BIG_RELOCS; i++) {
        uint8_t *rel = image + RELA_OFF + i * 8U;

        put32(rel + 0U, big_target(i));
        put32(rel + 4U, 23U);
        put32(image + big_target(i), big_target(i));
    }
    add_dynamic(image, BIG_DYN_OFF, RELA_OFF, BIG_RELOCS * 8U, 0);
    return image;
}

/* LOAD_BEGIN and the file, then LOAD_END with the heap capped, each pass
 * bounded. With `abort_at_apply` nonzero, aborts in that relocation
 * application pass instead and returns ZZAPP_LOADER_IN_PROGRESS. */
static int big_load(const uint8_t *image, uint32_t abort_at_apply,
                    uint32_t *passes)
{
    uint32_t apply_passes = 0U;
    int rc;

    *passes = 0U;
    assert(zzapp_loader_begin() == AAR_OK);
    assert(test_loader_feed(image, BIG_BYTES) == AAR_OK);
    heap_capped = 1;
    do {
        rc = zzapp_loader_end();
        (*passes)++;
        if (rc != ZZAPP_LOADER_IN_PROGRESS)
            break;
        assert_pass_work_bounded();
        if (zzapp_test_loader_work_last_kind() == TEST_WORK_KIND_APPLY &&
            ++apply_passes == abort_at_apply) {
            assert(zzapp_test_loader_reloc_entries_last() ==
                   LOADER_RELOC_APPLY_ENTRIES);
            assert(zzapp_loader_abort() == AAR_OK);
            break;
        }
    } while (1);
    heap_capped = 0;
    return rc;
}

static void test_huge_relocation_table_loads(void)
{
    uint8_t *image = make_big_relocation_image();
    uint32_t card;
    uint32_t passes;
    uint32_t i;

    zzapp_boot_init();
    heap_refused = 0U;
    assert(big_load(image, 0U, &passes) == AAR_OK);
    assert(heap_refused == 0U);
    card = zzapp_test_arena_card();
    for (i = 0U; i < BIG_RELOCS; i++)
        assert(get32(app_memory(0U, big_target(i))) == card + big_target(i));
    /* The table is applied where it lies and is left as it was. */
    assert(get32(app_memory(0U, RELA_OFF + (BIG_RELOCS - 1U) * 8U)) ==
           big_target(BIG_RELOCS - 1U));
    printf("big relocation table: %u entries in %u LOAD_END passes\n",
           BIG_RELOCS, passes);
    zzapp_loader_release();
    free(image);
}

/* A bad entry first, in the middle or last of the table is refused before
 * any relocation is applied, and the load leaves nothing behind. */
static void test_bad_relocation_in_huge_table(void)
{
    static const uint32_t at[3] = { 0U, BIG_RELOCS / 2U + 1U,
                                    BIG_RELOCS - 1U };
    uint8_t *image = make_big_relocation_image();
    uint32_t p;
    uint32_t kind;

    for (p = 0U; p < 3U; p++) {
        for (kind = 0U; kind < 5U; kind++) {
            uint8_t *rel = image + RELA_OFF + at[p] * 8U;
            uint32_t roff = get32(rel);
            uint32_t info = get32(rel + 4U);
            uint32_t passes;

            switch (kind) {
            case 0:  /* R_ARM_JUMP24 */
                put32(rel + 4U, 29U);
                break;
            case 1:  /* a symbol */
                put32(rel + 4U, (1U << 8) | 23U);
                break;
            case 2:  /* unaligned */
                put32(rel, roff + 2U);
                break;
            case 3:  /* the word past the segment's memory */
                put32(rel, BIG_BYTES + (1U << 20));
                break;
            default: /* a word of the table */
                put32(rel, RELA_OFF + (BIG_RELOCS - 1U) * 8U);
                break;
            }
            zzapp_boot_init();
            assert(big_load(image, 0U, &passes) == AAR_E_INVAL);
            assert(zzapp_test_arena_mem() == NULL);
            assert(zzapp_loader_state() == ZZAPP_ST_IDLE);
            assert(zzapp_proc_slot(0)->memory.committed == 0U);
            put32(rel, roff);
            put32(rel + 4U, info);
        }
    }
    free(image);
}

/* An abort while the relocations are applied gives everything back, and
 * the next load of the image starts its tables from the first entry. */
static void test_abort_while_applying_huge_table(void)
{
    uint8_t *image = make_big_relocation_image();
    uint32_t card;
    uint32_t passes;

    zzapp_boot_init();
    assert(big_load(image, 100U, &passes) == ZZAPP_LOADER_IN_PROGRESS);
    assert(zzapp_test_arena_mem() == NULL);
    assert(zzapp_loader_state() == ZZAPP_ST_IDLE);
    assert(zzapp_proc_slot(0)->memory.committed == 0U);
    assert(big_load(image, 0U, &passes) == AAR_OK);
    card = zzapp_test_arena_card();
    assert(get32(app_memory(0U, big_target(0U))) == card + big_target(0U));
    assert(get32(app_memory(0U, big_target(BIG_RELOCS - 1U))) ==
           card + big_target(BIG_RELOCS - 1U));
    zzapp_loader_release();
    free(image);
}

/* Two PT_LOADs map the same file bytes, the first at 0 and the second at
 * 1 MiB, and DT_REL names the table in the second copy, past the head
 * buffer. Relocation 0 targets the first copy's word of entry 150 (a word
 * of a PT_LOAD, outside the table DT_REL names), so it is applied; entry
 * 150 is read later, from the second copy, and keeps its own target. */
#define DUP_BYTES 0x20000U
#define DUP_VA 0x100000U
#define DUP_TABLE 0x10000U
#define DUP_RELOCS 200U
#define DUP_DATA 0x18000U

static void test_relocation_table_of_a_second_mapping(void)
{
    uint8_t *image = calloc(1U, DUP_BYTES);
    uint8_t *load;
    uint32_t card;
    uint32_t i;
    int rc;

    assert(image != NULL);
    zzapp_boot_init();
    make_image(image);
    load = grow_phdrs(image, 0x400U);
    put32(load + 4U, 0U);
    put32(load + 8U, 0U);
    put32(load + 16U, DUP_BYTES);
    put32(load + 20U, DUP_BYTES);
    put32(load + 24U, 5U);                /* PF_R | PF_X */
    load += 3U * 32U;
    put32(load + 0U, 1U);                 /* PT_LOAD */
    put32(load + 4U, 0U);
    put32(load + 8U, DUP_VA);
    put32(load + 16U, DUP_BYTES);
    put32(load + 20U, DUP_BYTES);
    put32(load + 24U, 4U);                /* PF_R */
    for (i = 0U; i < DUP_RELOCS; i++) {
        uint8_t *rel = image + DUP_TABLE + i * 8U;
        uint32_t target = i == 0U ? DUP_TABLE + 150U * 8U :
                                    DUP_DATA + i * 4U;

        put32(rel + 0U, target);
        put32(rel + 4U, 23U);
        if (i != 0U)
            put32(image + target, target);
    }
    add_dynamic(image, DYN_OFF, DUP_VA + DUP_TABLE, DUP_RELOCS * 8U, 0);

    assert(zzapp_loader_begin() == AAR_OK);
    assert(test_loader_feed(image, DUP_BYTES) == AAR_OK);
    do {
        rc = zzapp_loader_end();
        if (rc == ZZAPP_LOADER_IN_PROGRESS)
            assert_pass_work_bounded();
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    assert(rc == AAR_OK);
    card = zzapp_test_arena_card();
    assert(get32(app_memory(0U, DUP_TABLE + 150U * 8U)) ==
           card + DUP_DATA + 150U * 4U);
    for (i = 1U; i < DUP_RELOCS; i++)
        assert(get32(app_memory(0U, DUP_DATA + i * 4U)) ==
               card + DUP_DATA + i * 4U);
    assert(get32(app_memory(0U, DUP_VA + DUP_TABLE + 150U * 8U)) ==
           DUP_DATA + 150U * 4U);
    zzapp_loader_release();
    free(image);
}

/* ---- RELR tables (API minor 8) ------------------------------------------- */

/* One PT_LOAD from file offset 0, PF_X, over RELR_BYTES of file and a page
 * more of memory. The dynamic section sits at RELR_DYN with room for eight
 * tags, a REL or RELA table at RELR_REL, the RELR table at RELR_TAB and the
 * relocated words from RELR_DATA; each holds its own offset, the addend. */
#define RELR_BYTES 0x4000U
#define RELR_MEM (RELR_BYTES + 0x1000U)
#define RELR_DYN 0x400U
#define RELR_REL 0x480U
#define RELR_TAB 0x500U
#define RELR_DATA 0x1000U

/* What sits beside the RELR table: nothing, one REL or one RELA entry that
 * relocates RELR_DATA + 0x800. */
enum relr_beside { RELR_ALONE, RELR_AFTER_REL, RELR_AFTER_RELA };

struct relr_case {
    const uint32_t *words;
    uint32_t nwords;
    enum relr_beside beside;
    uint32_t table_va;      /* DT_RELR, RELR_TAB unless a case moves it */
    uint32_t table_bytes;   /* DT_RELRSZ, 4 * nwords unless a case sets it */
    uint32_t entsize;       /* DT_RELRENT, 4 unless a case sets it */
    uint32_t tags;          /* RELR tags present: bit 0 DT_RELR, 1 SZ, 2 ENT */
    uint32_t minor;         /* the note's api_minor_required */
    uint32_t rel_target;    /* the REL/RELA entry's target */
};

static void relr_case_init(struct relr_case *c, const uint32_t *words,
                           uint32_t nwords)
{
    memset(c, 0, sizeof(*c));
    c->words = words;
    c->nwords = nwords;
    c->table_va = RELR_TAB;
    c->table_bytes = nwords * 4U;
    c->entsize = 4U;
    c->tags = 7U;
    c->minor = 8U;
    c->rel_target = RELR_DATA + 0x800U;
}

static uint8_t *make_relr_image(const struct relr_case *c)
{
    uint8_t *image = calloc(1U, RELR_BYTES);
    uint8_t *dyn;
    uint8_t *ph;
    uint32_t n = 0U;
    uint32_t i;

    assert(image != NULL);
    ph = image + PHOFF + 64U;
    make_image(image);
    load0_from_file_start(image, RELR_BYTES, RELR_MEM);
    test_note_set(image + NOTE_OFF, TEST_NOTE_W_API_MINOR, c->minor);
    for (i = RELR_DATA; i < RELR_BYTES; i += 4U)
        put32(image + i, i);
    for (i = 0U; i < c->nwords; i++)
        put32(image + RELR_TAB + i * 4U, c->words[i]);
    dyn = image + RELR_DYN;
    if (c->beside != RELR_ALONE) {
        int rela = c->beside == RELR_AFTER_RELA;

        put32(image + RELR_REL, c->rel_target);
        put32(image + RELR_REL + 4U, 23U);
        put32(image + RELR_REL + 8U, c->rel_target);   /* RELA addend */
        put32(dyn + 8U * n, rela ? 7U : 17U);
        put32(dyn + 8U * n++ + 4U, RELR_REL);
        put32(dyn + 8U * n, rela ? 8U : 18U);
        put32(dyn + 8U * n++ + 4U, rela ? 12U : 8U);
        put32(dyn + 8U * n, rela ? 9U : 19U);
        put32(dyn + 8U * n++ + 4U, rela ? 12U : 8U);
    }
    if (c->tags & 1U) {
        put32(dyn + 8U * n, 36U);                /* DT_RELR */
        put32(dyn + 8U * n++ + 4U, c->table_va);
    }
    if (c->tags & 2U) {
        put32(dyn + 8U * n, 35U);                /* DT_RELRSZ */
        put32(dyn + 8U * n++ + 4U, c->table_bytes);
    }
    if (c->tags & 4U) {
        put32(dyn + 8U * n, 37U);                /* DT_RELRENT */
        put32(dyn + 8U * n++ + 4U, c->entsize);
    }
    n++;                                         /* DT_NULL */
    put32(ph + 0, 2);                            /* PT_DYNAMIC */
    put32(ph + 4, RELR_DYN);
    put32(ph + 8, RELR_DYN);
    put32(ph + 16, 8U * n);
    put32(ph + 20, 8U * n);
    put32(ph + 24, 4);
    return image;
}

static int relr_load(const struct relr_case *c)
{
    uint8_t *image = make_relr_image(c);
    int rc;

    zzapp_boot_init();
    assert(zzapp_loader_begin() == AAR_OK);
    assert(test_loader_feed(image, RELR_BYTES) == AAR_OK);
    do {
        rc = zzapp_loader_end();
        if (rc == ZZAPP_LOADER_IN_PROGRESS)
            assert_pass_work_bounded();
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    if (rc != AAR_OK) {
        assert(zzapp_test_arena_mem() == NULL);
        assert(zzapp_loader_state() == ZZAPP_ST_IDLE);
        assert(zzapp_proc_slot(0)->memory.committed == 0U);
    }
    free(image);
    return rc;
}

/* The word at `off` was relocated exactly when `relocated`. */
static void expect_relr_word(uint32_t off, int relocated)
{
    uint32_t want = off + (relocated ? zzapp_test_arena_card() : 0U);

    assert(get32(app_memory(0U, off)) == want);
}

/* C-ELF.45: an address and a bitmap, alone and after the REL or RELA table.
 * The address relocates RELR_DATA; bits 1, 2 and 4 of the bitmap the words
 * 0, 1 and 3 after it, and bit 31 the word 30 after it. */
static void test_relr_tables_load(void)
{
    static const uint32_t words[] = {
        RELR_DATA, (1U << 31) | (1U << 4) | (1U << 2) | (1U << 1) | 1U,
    };
    static const uint32_t bitmap_words[] = { 0U, 1U, 3U, 30U };
    enum relr_beside beside;

    for (beside = RELR_ALONE; beside <= RELR_AFTER_RELA; beside++) {
        struct relr_case c;
        uint32_t i;
        uint32_t w;

        relr_case_init(&c, words, 2U);
        c.beside = beside;
        assert(relr_load(&c) == AAR_OK);
        expect_relr_word(RELR_DATA, 1);
        for (w = 0U; w < 31U; w++) {
            int set = 0;

            for (i = 0U; i < 4U; i++)
                set |= bitmap_words[i] == w;
            expect_relr_word(RELR_DATA + 4U + w * 4U, set);
        }
        expect_relr_word(RELR_DATA + 4U + 31U * 4U, 0);
        expect_relr_word(RELR_DATA + 0x800U, beside != RELR_ALONE);
        zzapp_loader_release();
    }
}

/* C-ELF.46 and C-ELF.20: every refusal is AAR_E_INVAL, and a minor above
 * this firmware's is AAR_E_VERSION after the table is checked. */
static void test_relr_tables_refused(void)
{
    static const uint32_t bitmap_first[] = { 3U, RELR_DATA };
    static const uint32_t misaligned[] = { RELR_DATA + 2U };
    static const uint32_t outside[] = { RELR_MEM + 0x10000U };
    static const uint32_t bitmap_outside[] = { RELR_MEM - 8U, 1U << 3 | 1U };
    static const uint32_t in_own_table[] = { RELR_TAB + 4U, RELR_DATA };
    static const uint32_t in_rel_table[] = { RELR_REL + 4U };
    static const uint32_t good[] = { RELR_DATA, RELR_DATA + 8U };
    struct relr_case c;

    relr_case_init(&c, bitmap_first, 2U);
    assert(relr_load(&c) == AAR_E_INVAL);
    relr_case_init(&c, misaligned, 1U);
    assert(relr_load(&c) == AAR_E_INVAL);
    relr_case_init(&c, outside, 1U);
    assert(relr_load(&c) == AAR_E_INVAL);
    /* A word near the end of memory by its address, then by bit 3 the
     * word past the end. */
    relr_case_init(&c, bitmap_outside, 2U);
    assert(relr_load(&c) == AAR_E_INVAL);
    relr_case_init(&c, in_own_table, 2U);
    assert(relr_load(&c) == AAR_E_INVAL);
    relr_case_init(&c, in_rel_table, 1U);
    c.beside = RELR_AFTER_REL;
    assert(relr_load(&c) == AAR_E_INVAL);
    /* A REL or RELA entry whose target is a word of the RELR table. */
    relr_case_init(&c, good, 2U);
    c.beside = RELR_AFTER_RELA;
    c.rel_target = RELR_TAB + 4U;
    assert(relr_load(&c) == AAR_E_INVAL);
    /* The tags. */
    relr_case_init(&c, good, 2U);
    c.entsize = 8U;
    assert(relr_load(&c) == AAR_E_INVAL);
    relr_case_init(&c, good, 2U);
    c.table_bytes = 6U;
    assert(relr_load(&c) == AAR_E_INVAL);
    relr_case_init(&c, good, 2U);
    c.table_va = RELR_TAB + 2U;
    assert(relr_load(&c) == AAR_E_INVAL);
    relr_case_init(&c, good, 2U);
    c.table_va = RELR_BYTES;                     /* past the file bytes */
    c.table_bytes = 4U;
    assert(relr_load(&c) == AAR_E_INVAL);
    relr_case_init(&c, good, 2U);
    c.tags = 3U;                                 /* no DT_RELRENT */
    assert(relr_load(&c) == AAR_E_INVAL);
    relr_case_init(&c, good, 2U);
    c.tags = 4U;                                 /* DT_RELRENT alone */
    assert(relr_load(&c) == AAR_E_INVAL);
    /* C-ELF.20: a RELR table needs minor 8, whatever the runtime's minor. */
    relr_case_init(&c, good, 2U);
    c.minor = 7U;
    assert(relr_load(&c) == AAR_E_INVAL);
    c.minor = 6U;
    assert(relr_load(&c) == AAR_E_INVAL);
    /* A good table in an image for a later minor: the API refuses it. */
    c.minor = AAR_API_MINOR + 1U;
    assert(relr_load(&c) == AAR_E_VERSION);
    relr_case_init(&c, bitmap_first, 2U);
    c.minor = AAR_API_MINOR + 1U;
    assert(relr_load(&c) == AAR_E_INVAL);
}

/* A RELR table of more than 600000 relocations, with a stretch of bitmaps
 * that relocate nothing: every pass checks or applies a bounded number of
 * relocations and reads a bounded number of words. */
#define HUGE_RELR_BITMAPS 19400U
#define HUGE_RELR_EMPTY 70000U
#define HUGE_RELR_WORDS (1U + HUGE_RELR_BITMAPS + HUGE_RELR_EMPTY + 1U)
#define HUGE_RELR_TAB 0x1000U
#define HUGE_RELR_DATA ((HUGE_RELR_TAB + HUGE_RELR_WORDS * 4U + 0xfffU) & \
                        ~0xfffU)
#define HUGE_RELR_TARGETS (1U + HUGE_RELR_BITMAPS * 31U)
#define HUGE_RELR_LAST (HUGE_RELR_DATA + HUGE_RELR_TARGETS * 4U)
#define HUGE_RELR_BYTES (HUGE_RELR_LAST + 4U)

static void test_huge_relr_table_is_sliced(void)
{
    uint8_t *image = calloc(1U, HUGE_RELR_BYTES);
    uint8_t *dyn;
    uint8_t *ph;
    uint32_t card;
    uint32_t passes = 0U;
    uint32_t check_passes = 0U;
    uint32_t apply_passes = 0U;
    uint32_t applied = 0U;
    uint32_t i;
    uint32_t w = 0U;
    int rc;

    assert(image != NULL);
    make_image(image);
    load0_from_file_start(image, HUGE_RELR_BYTES, HUGE_RELR_BYTES);
    for (i = HUGE_RELR_DATA; i < HUGE_RELR_BYTES; i += 4U)
        put32(image + i, i);
    put32(image + HUGE_RELR_TAB + 4U * w++, HUGE_RELR_DATA);
    for (i = 0U; i < HUGE_RELR_BITMAPS; i++)
        put32(image + HUGE_RELR_TAB + 4U * w++, 0xffffffffU);
    for (i = 0U; i < HUGE_RELR_EMPTY; i++)
        put32(image + HUGE_RELR_TAB + 4U * w++, 1U);
    put32(image + HUGE_RELR_TAB + 4U * w++, HUGE_RELR_LAST);
    assert(w == HUGE_RELR_WORDS);
    dyn = image + RELR_DYN;
    put32(dyn + 0U, 36U);
    put32(dyn + 4U, HUGE_RELR_TAB);
    put32(dyn + 8U, 35U);
    put32(dyn + 12U, HUGE_RELR_WORDS * 4U);
    put32(dyn + 16U, 37U);
    put32(dyn + 20U, 4U);
    ph = image + PHOFF + 64U;
    put32(ph + 0, 2);
    put32(ph + 4, RELR_DYN);
    put32(ph + 8, RELR_DYN);
    put32(ph + 16, 32U);
    put32(ph + 20, 32U);
    put32(ph + 24, 4);

    zzapp_boot_init();
    assert(zzapp_loader_begin() == AAR_OK);
    assert(test_loader_feed(image, HUGE_RELR_BYTES) == AAR_OK);
    do {
        uint32_t kind;
        uint32_t work;

        rc = zzapp_loader_end();
        passes++;
        if (rc != ZZAPP_LOADER_IN_PROGRESS && rc != AAR_OK)
            break;
        assert_pass_work_bounded();
        kind = zzapp_test_loader_work_last_kind();
        work = zzapp_test_loader_work_last_bytes();
        if (kind == TEST_WORK_KIND_RELOC) {
            assert(work <= LOADER_RELOC_PREPARE_ENTRIES * 4U);
            check_passes++;
        } else if (kind == TEST_WORK_KIND_APPLY && work != 0U) {
            assert(work <= LOADER_RELOC_APPLY_ENTRIES * 4U);
            applied += zzapp_test_loader_reloc_entries_last();
            apply_passes++;
        }
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    assert(rc == AAR_OK);
    assert(applied == HUGE_RELR_TARGETS + 1U);
    /* The empty bitmaps cost a pass slot each, so the check pass count is
     * at least the relocations and the empty words over the slice. */
    assert(check_passes >= (HUGE_RELR_TARGETS + HUGE_RELR_EMPTY) /
                               LOADER_RELOC_PREPARE_ENTRIES);
    assert(apply_passes >= (HUGE_RELR_TARGETS + HUGE_RELR_EMPTY) /
                               LOADER_RELOC_APPLY_ENTRIES);
    card = zzapp_test_arena_card();
    for (i = 0U; i < HUGE_RELR_TARGETS; i++)
        assert(get32(app_memory(0U, HUGE_RELR_DATA + i * 4U)) ==
               card + HUGE_RELR_DATA + i * 4U);
    assert(get32(app_memory(0U, HUGE_RELR_LAST)) == card + HUGE_RELR_LAST);
    printf("huge RELR table: %u words, %u relocations, %u LOAD_END passes\n",
           HUGE_RELR_WORDS, HUGE_RELR_TARGETS + 1U, passes);
    zzapp_loader_release();
    free(image);
}

/* One descriptor word changed in an otherwise valid image. */
static void expect_note_word(uint32_t word, uint32_t value, int expected)
{
    uint8_t image[IMAGE_BYTES];

    zzapp_boot_init();
    make_image(image);
    test_note_set(image + NOTE_OFF, word, value);
    if (load_end(image) != expected) {
        printf("note word %u = 0x%x: wanted %d\n", word, value, expected);
        assert(0 && "note word result");
    }
    if (expected == AAR_OK)
        zzapp_loader_release();
    else
        assert(zzapp_loader_state() == ZZAPP_ST_IDLE);
}

/* Spec 2.3, note version 1: what the loader accepts, and the code of every
 * refusal. */
static void test_note_v1_load_rules(void)
{
    const struct {
        uint32_t word;
        uint32_t value;
        int expected;
    } cases[] = {
        { TEST_NOTE_W_MAGIC, 0x4E524142u, AAR_E_INVAL },
        { TEST_NOTE_W_VERSION, 0u, AAR_E_INVAL },
        { TEST_NOTE_W_VERSION, 2u, AAR_E_INVAL },
        { TEST_NOTE_W_PROFILE, AAR_PROFILE_A64, AAR_E_PROFILE },
        { TEST_NOTE_W_PROFILE, 0u, AAR_E_PROFILE },
        { TEST_NOTE_W_API_MAJOR, AAR_API_MAJOR + 1u, AAR_E_VERSION },
        { TEST_NOTE_W_API_MINOR, AAR_API_MINOR + 1u, AAR_E_VERSION },
        { TEST_NOTE_W_API_MINOR, AAR_API_MINOR_OLDEST - 1u, AAR_E_VERSION },
        { TEST_NOTE_W_API_MINOR, 0u, AAR_E_VERSION },
        { TEST_NOTE_W_API_MINOR, AAR_API_MINOR_OLDEST, AAR_OK },
        { TEST_NOTE_W_STACK_BYTES, 16u, AAR_E_INVAL },
        { TEST_NOTE_W_STACK_BYTES, ZZAPP_STACK_MIN - 16u, AAR_E_INVAL },
        { TEST_NOTE_W_STACK_BYTES, ZZAPP_STACK_MIN + 8u, AAR_E_INVAL },
        { TEST_NOTE_W_STACK_BYTES, ZZAPP_STACK_MAX + 16u, AAR_E_INVAL },
        { TEST_NOTE_W_STACK_BYTES, ZZAPP_STACK_MIN, AAR_OK },
        { TEST_NOTE_W_STACK_BYTES, ZZAPP_STACK_MAX, AAR_OK },
        { TEST_NOTE_W_MIN_HEAP_MIB, 600u, AAR_E_NOMEM },
        { TEST_NOTE_W_RESERVED, 1u, AAR_E_INVAL },
        { TEST_NOTE_W_GROUPS_REQUIRED, 0x80000000u, AAR_E_NOGROUP },
        /* Every group the runtime declares; one it lacks is refused. */
        { TEST_NOTE_W_GROUPS_REQUIRED, zzapp_runtime_groups(), AAR_OK },
        { TEST_NOTE_W_GROUPS_REQUIRED, AAR_GROUPS_DEFINED,
          (zzapp_runtime_groups() & AAR_GROUPS_DEFINED) == AAR_GROUPS_DEFINED ?
              AAR_OK : AAR_E_NOGROUP },
        { TEST_NOTE_W_GROUPS_OPTIONAL, 0x80000000u, AAR_OK },
    };
    uint8_t image[IMAGE_BYTES];
    zzapp_proc_t *proc;
    uint8_t *note;
    unsigned i;

    /* AAR_NOTE(0, 0, 0, 0): the default stack, no private heap, no groups. */
    zzapp_boot_init();
    make_image(image);
    assert(load_end(image) == AAR_OK);
    proc = zzapp_proc_slot(0U);
    assert(proc->stack_bytes == ZZAPP_STACK_DEFAULT);
    assert(proc->heap_frame_count == 0U);
    assert(proc->memory.committed == (2u << 20));
    assert(zzapp_xport_cb_get(zzapp_rec_by_pid(0U), AAR_CB_FLAGS) == 0U);
    zzapp_loader_release();

    /* An explicit stack, a committed heap and groups. */
    zzapp_boot_init();
    make_image(image);
    note = image + NOTE_OFF;
    test_note_set(note, TEST_NOTE_W_STACK_BYTES, ZZAPP_STACK_MIN);
    test_note_set(note, TEST_NOTE_W_MIN_HEAP_MIB, 2u);
    test_note_set(note, TEST_NOTE_W_GROUPS_REQUIRED,
                  AAR_GROUP_DISPLAY | AAR_GROUP_INPUT);
    test_note_set(note, TEST_NOTE_W_GROUPS_OPTIONAL, AAR_GROUP_AUDIO);
    assert(load_end(image) == AAR_OK);
    proc = zzapp_proc_slot(0U);
    assert(proc->stack_bytes == ZZAPP_STACK_MIN);
    assert(proc->heap_frame_count == 2u);
    /* image frame, one stack frame (rounded up), two heap frames */
    assert(proc->memory.committed == (4u << 20));
    assert(zzapp_xport_cb_get(zzapp_rec_by_pid(0U), AAR_CB_FLAGS) ==
           (AAR_CBF_DISPLAY | AAR_CBF_AUDIO));
    zzapp_loader_release();

    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++)
        expect_note_word(cases[i].word, cases[i].value, cases[i].expected);

    /* A group the runtime does not offer: required is a refusal, optional a
     * hint. */
    zzapp_test_set_groups(AAR_GROUP_INPUT | AAR_GROUP_SERVICES, 1);
    expect_note_word(TEST_NOTE_W_GROUPS_REQUIRED, AAR_GROUP_DISPLAY,
                     AAR_E_NOGROUP);
    expect_note_word(TEST_NOTE_W_GROUPS_REQUIRED,
                     AAR_GROUP_AUDIO | AAR_GROUP_GL, AAR_E_NOGROUP);
    expect_note_word(TEST_NOTE_W_GROUPS_REQUIRED,
                     AAR_GROUP_INPUT | AAR_GROUP_DISPLAY, AAR_E_NOGROUP);
    expect_note_word(TEST_NOTE_W_GROUPS_REQUIRED, AAR_GROUP_INPUT, AAR_OK);
    expect_note_word(TEST_NOTE_W_GROUPS_REQUIRED, AAR_GROUP_NET, AAR_E_NOGROUP);
    expect_note_word(TEST_NOTE_W_GROUPS_OPTIONAL, AAR_GROUP_DISPLAY, AAR_OK);
    zzapp_test_set_groups(0u, 0);
    expect_note_word(TEST_NOTE_W_GROUPS_REQUIRED, AAR_GROUP_NET, AAR_OK);

    /* Exactly one AAR note. None: refused, whatever other notes say. */
    zzapp_boot_init();
    make_image(image);
    put32(image + PHOFF + 32U, 0U);                   /* PT_NOTE -> PT_NULL */
    assert(load_end(image) == AAR_E_INVAL);
    zzapp_boot_init();
    make_image(image);
    memcpy(image + NOTE_OFF + 12, "XYZ", 4);          /* not owner "AAR" */
    assert(load_end(image) == AAR_E_INVAL);
    zzapp_boot_init();
    make_image(image);
    put32(image + NOTE_OFF + 8, AAR_NOTE_TYPE + 1u);  /* not n_type 1 */
    assert(load_end(image) == AAR_E_INVAL);
    /* The old ZZAPP note, whatever it carries, is not an AAR note. */
    zzapp_boot_init();
    make_image(image);
    memset(image + NOTE_OFF, 0, TEST_NOTE_BYTES);
    put32(image + NOTE_OFF + 0, 6U);
    put32(image + NOTE_OFF + 4, 24U);
    put32(image + NOTE_OFF + 8, 1U);
    memcpy(image + NOTE_OFF + 12, "ZZAPP", 6);
    put32(image + NOTE_OFF + 20, 0x5a5a4150u);
    put32(image + PHOFF + 36U, 44U);
    assert(load_end(image) == AAR_E_INVAL);
    /* A descriptor that is not 40 bytes. */
    zzapp_boot_init();
    make_image(image);
    put32(image + NOTE_OFF + 4, AAR_NOTE_DESC_BYTES - 4u);
    assert(load_end(image) == AAR_E_INVAL);
    /* Two AAR notes (the same note named by two PT_NOTE segments). */
    zzapp_boot_init();
    make_image(image);
    memcpy(grow_phdrs(image, 0x120U) + 3U * 32U, image + PHOFF + 32U, 32U);
    assert(load_end(image) == AAR_E_INVAL);
    /* A note in a section header is not a note: spec 2.2.7 wants a PT_NOTE
     * segment. */
    zzapp_boot_init();
    make_image(image);
    put32(image + PHOFF + 32U, 0U);
    put32(image + SHOFF + 4U, 7U);                    /* SHT_NOTE */
    put16(image + 48U, 1U);                           /* one section header */
    put32(image + SHOFF + 16U, NOTE_OFF);
    put32(image + SHOFF + 20U, TEST_NOTE_BYTES);
    put32(image + SHOFF + 36U, 0U);
    assert(load_end(image) == AAR_E_INVAL);
}

static unsigned refusal_failures;

/* The image loads with `expected`; a refusal leaves the loader idle. */
static void expect_load(const char *what, uint8_t image[IMAGE_BYTES],
                        int expected)
{
    int rc;

    zzapp_boot_init();
    rc = load_end(image);
    if (rc != expected) {
        fprintf(stderr, "refusal case %s: got %d, wanted %d\n", what, rc, expected);
        refusal_failures++;
    }
    if (rc == AAR_OK)
        zzapp_loader_release();
    else if (zzapp_loader_state() != ZZAPP_ST_IDLE)
        refusal_failures++;
}

/* An incompatible API only explains the refusal if the image is valid. */
static void test_api_version_after_image_validation(void)
{
    uint8_t image[IMAGE_BYTES];
    uint8_t *note = image + NOTE_OFF;

    refusal_failures = 0U;
    make_reloc_image(image, 1);
    test_note_set(note, TEST_NOTE_W_API_MINOR, AAR_API_MINOR + 1u);
    expect_load("unsupported API with valid relocation", image, AAR_E_VERSION);

    make_image(image);
    test_note_set(note, TEST_NOTE_W_API_MINOR, AAR_API_MINOR + 1u);
    put32(image + 24u, LOAD_OFF + 1u);             /* odd A32 entry */
    expect_load("unsupported API with invalid entry", image, AAR_E_INVAL);
    put32(image + 24u, LOAD_OFF);
    memcpy(grow_phdrs(image, 0x120U) + 3U * 32U, image + PHOFF + 32U, 32U);
    expect_load("unsupported API with duplicate note", image, AAR_E_INVAL);

    make_image(image);
    test_note_set(note, TEST_NOTE_W_API_MINOR, AAR_API_MINOR + 1u);
    test_note_set(note, TEST_NOTE_W_STACK_BYTES, 16u);
    expect_load("unsupported API with invalid stack", image, AAR_E_INVAL);
    test_note_set(note, TEST_NOTE_W_STACK_BYTES, 0u);
    test_note_set(note, TEST_NOTE_W_RESERVED, 1u);
    expect_load("unsupported API with nonzero reserved word", image, AAR_E_INVAL);
    test_note_set(note, TEST_NOTE_W_RESERVED, 0u);
    test_note_set(note, TEST_NOTE_W_VERSION, AAR_NOTE_VERSION + 1u);
    expect_load("unsupported API with unknown note format", image, AAR_E_INVAL);
    test_note_set(note, TEST_NOTE_W_VERSION, AAR_NOTE_VERSION);
    test_note_set(note, TEST_NOTE_W_MAGIC, AAR_NOTE_MAGIC + 1u);
    expect_load("unsupported API with bad note magic", image, AAR_E_INVAL);
    assert(refusal_failures == 0U);
}

/* Spec 2.2 items 2, 5 and 6: e_flags, DT_RELR and the entry point. */
static void test_elf_header_dynamic_and_entry_rules(void)
{
    static const struct {
        const char *what;
        uint32_t flags;
        int expected;
    } flags_cases[] = {
        { "eabi5 hard", 0x05000400u, AAR_OK },
        { "eabi4 hard", 0x04000400u, AAR_E_INVAL },
        { "eabi0 hard", 0x00000400u, AAR_E_INVAL },
        { "eabi6 hard", 0x06000400u, AAR_E_INVAL },
        { "eabi5 soft", 0x05000200u, AAR_E_INVAL },
        { "eabi5 no float flag", 0x05000000u, AAR_E_INVAL },
        { "eabi5 soft and hard", 0x05000600u, AAR_E_INVAL },
    };
    static const uint32_t relr_tags[] = { 35u, 36u, 37u };
    uint8_t image[IMAGE_BYTES];
    unsigned i;

    refusal_failures = 0U;
    for (i = 0U; i < sizeof(flags_cases) / sizeof(flags_cases[0]); i++) {
        make_image(image);
        put32(image + 36, flags_cases[i].flags);
        expect_load(flags_cases[i].what, image, flags_cases[i].expected);
    }

    /* DT_RELR, DT_RELRSZ and DT_RELRENT each refuse, beside a valid REL. */
    for (i = 0U; i < sizeof(relr_tags) / sizeof(relr_tags[0]); i++) {
        make_reloc_image(image, 0);
        put32(image + DYN_OFF + 24, relr_tags[i]);
        put32(image + DYN_OFF + 28, 0U);
        expect_load("DT_RELR family", image, AAR_E_INVAL);
    }

    /* The entry must be in a PF_X segment, and A32 entries are even. */
    make_image(image);
    expect_load("entry at segment start", image, AAR_OK);
    make_image(image);
    put32(image + 24, LOAD_OFF + 0x40u);
    expect_load("entry past the segment", image, AAR_E_INVAL);
    make_image(image);
    put32(image + 24, LOAD_OFF - 4u);
    expect_load("entry before the segment", image, AAR_E_INVAL);
    make_image(image);
    put32(image + PHOFF + 24, 4u);                   /* PF_R only */
    expect_load("entry in a non-executable segment", image, AAR_E_INVAL);
    make_image(image);
    put32(image + 24, LOAD_OFF + 1u);
    expect_load("entry with bit 0 set", image, AAR_E_INVAL);
    make_image(image);
    put32(image + 24, LOAD_OFF + 2u);
    expect_load("entry at an even offset", image, AAR_OK);
    fprintf(stderr, "elf refusal rules: %u failures\n", refusal_failures);
    assert(refusal_failures == 0U);
}

/* A RELA relocation of the word at `target`; the segment is the one
 * make_reloc_image builds, with its memory size set to `memsz`. */
static void rela_target_image(uint8_t image[IMAGE_BYTES], uint32_t target,
                              uint32_t memsz)
{
    make_reloc_image(image, 1);
    put32(image + PHOFF + 20, memsz);
    put32(image + RELA_OFF + 0, target);
}

/* Spec 2.2 rules 4 and 5: exactly one PT_DYNAMIC even when the image has
 * no relocations, and every relocation target lies inside the memory of a
 * PT_LOAD segment, with room for the whole word. */
static void test_dynamic_presence_and_relocation_targets(void)
{
    static const struct {
        const char *what;
        uint32_t target;
        uint32_t memsz;
        int expected;
    } cases[] = {
        { "first word of the segment", 0u, LOAD_OFF + 8u, AAR_OK },
        { "last word of the file bytes", LOAD_OFF, LOAD_OFF + 8u, AAR_OK },
        { "word in the bss tail", LOAD_OFF + 4u, LOAD_OFF + 8u, AAR_OK },
        { "word just past the segment", LOAD_OFF + 8u, LOAD_OFF + 8u,
          AAR_E_INVAL },
        { "word far past the segment", LOAD_OFF + 0x40u, LOAD_OFF + 8u,
          AAR_E_INVAL },
        { "word straddling the segment end", LOAD_OFF + 4u, LOAD_OFF + 6u,
          AAR_E_INVAL },
        { "word outside the image frames", 0x300000u, LOAD_OFF + 8u,
          AAR_E_INVAL },
    };
    uint8_t image[IMAGE_BYTES];
    uint8_t *ph;
    unsigned i;

    refusal_failures = 0U;

    make_image(image);
    expect_load("empty PT_DYNAMIC", image, AAR_OK);
    make_image(image);
    put16(image + 44, 2);                     /* drop the PT_DYNAMIC header */
    expect_load("no PT_DYNAMIC", image, AAR_E_INVAL);
    make_image(image);
    put32(image + PHOFF + 64U, 0U);           /* PT_DYNAMIC -> PT_NULL */
    expect_load("PT_DYNAMIC turned into PT_NULL", image, AAR_E_INVAL);

    for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rela_target_image(image, cases[i].target, cases[i].memsz);
        expect_load(cases[i].what, image, cases[i].expected);
    }
    /* A REL entry: the target word is read from the image, so it must lie
     * in the segment too. */
    make_reloc_image(image, 0);
    put32(image + RELA_OFF + 0, LOAD_OFF + 8u);
    expect_load("REL word past the segment", image, AAR_E_INVAL);

    /* A gap between two PT_LOAD segments is inside the span of the image's
     * frames but in no segment. The first segment holds the relocation
     * table (file offsets 0 to 0xe0), the second the code. */
    for (i = 0U; i < 5U; i++) {
        static const struct {
            const char *what;
            uint32_t target;
            int expected;
        } gap[5] = {
            { "last word of the first segment", 0xdcu, AAR_OK },
            { "word in the code segment", LOAD_OFF, AAR_OK },
            { "first word of the gap", 0xe0u, AAR_E_INVAL },
            { "word in the middle of the gap", 0xf0u, AAR_E_INVAL },
            { "last word of the gap", 0xfcu, AAR_E_INVAL },
        };

        make_reloc_image(image, 1);
        ph = grow_phdrs(image, 0x120U);
        put32(ph + 16, 0xe0u);                /* first segment: R, to 0xe0 */
        put32(ph + 20, 0xe0u);
        put32(ph + 24, 4u);
        ph += 3U * 32U;
        put32(ph + 0, 1u);                    /* second segment: X at 0x100 */
        put32(ph + 4, LOAD_OFF);
        put32(ph + 8, LOAD_OFF);
        put32(ph + 16, 4u);
        put32(ph + 20, 8u);
        put32(ph + 24, 1u);
        put32(image + RELA_OFF + 0, gap[i].target);
        expect_load(gap[i].what, image, gap[i].expected);
    }
    fprintf(stderr, "pt_dynamic and relocation target rules: %u failures\n",
            refusal_failures);
    assert(refusal_failures == 0U);
}

/* ---- Streaming the file into the frames ---------------------------------- */

/* A byte of file offset `i` that differs between nearby megabytes. */
static uint8_t stream_byte(uint32_t i)
{
    return (uint8_t)((i * 2654435761U) >> 24);
}

/* The `bytes` app bytes from image offset `offset` equal `src`, read frame
 * by frame. */
static int app_equal(uint32_t offset, const uint8_t *src, uint32_t bytes)
{
    while (bytes) {
        uint32_t room = (1U << 20) - (offset & ((1U << 20) - 1U));
        uint32_t n = bytes < room ? bytes : room;

        if (memcmp(app_memory(0U, offset), src, n) != 0)
            return 0;
        offset += n;
        src += n;
        bytes -= n;
    }
    return 1;
}

/* LOAD_BEGIN, the file and LOAD_END to their end. Each LOAD_CHUNK pass that
 * copies copies at most one chunk. */
static int stream_load(const uint8_t *image, uint32_t bytes)
{
    uint32_t off;
    int rc;

    assert(zzapp_loader_begin() == AAR_OK);
    for (off = 0U; off < bytes;) {
        uint32_t n = bytes - off < LOADER_UPLOAD_CHUNK_BYTES ? bytes - off :
                     LOADER_UPLOAD_CHUNK_BYTES;

        do {
            rc = zzapp_loader_chunk(off, image + off, n);
            if (zzapp_test_loader_work_last_kind() == TEST_WORK_KIND_COPY)
                assert(zzapp_test_loader_work_last_bytes() <=
                       LOADER_UPLOAD_CHUNK_BYTES);
        } while (rc == ZZAPP_LOADER_IN_PROGRESS);
        if (rc != AAR_OK)
            return rc;
        off += n;
    }
    do {
        rc = zzapp_loader_end();
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    return rc;
}

/* A PT_LOAD whose file bytes run past 16 MiB, the old staging size: every
 * byte lands in its frame, across frame boundaries. */
static void test_load_past_16_mib(void)
{
    const uint32_t filesz = (17U << 20) + 4096U;
    const uint32_t bytes = LOAD_OFF + filesz;
    uint8_t *image = malloc(bytes);
    uint32_t i;

    assert(image != NULL);
    zzapp_boot_init();
    make_image(image);
    put32(image + PHOFF + 16U, filesz);
    put32(image + PHOFF + 20U, filesz + 64U);
    for (i = 0U; i < filesz; i++)
        image[LOAD_OFF + i] = stream_byte(i);
    assert(stream_load(image, bytes) == AAR_OK);
    assert(app_equal(LOAD_OFF, image + LOAD_OFF, filesz));
    for (i = 0U; i < 64U; i++)
        assert(app_memory(0U, LOAD_OFF + filesz + i)[0] == 0U);
    /* 18 image frames and the stack. */
    assert(zzapp_proc_slot(0U)->memory.committed == (19U << 20));
    zzapp_loader_release();
    free(image);
}

/* The chunks come in file order; one at another offset, or the same one
 * again, is refused and changes nothing. */
static void test_chunks_in_file_order(void)
{
    uint8_t image[IMAGE_BYTES];
    int rc;

    zzapp_boot_init();
    make_reloc_image(image, 1);
    assert(zzapp_loader_begin() == AAR_OK);
    assert(test_loader_chunk(0U, image, 0x80U) == AAR_OK);
    assert(test_loader_chunk(0x100U, image + 0x100U, 0x80U) == AAR_E_INVAL);
    assert(test_loader_chunk(0U, image, 0x80U) == AAR_E_INVAL);
    assert(test_loader_chunk(0x40U, image + 0x40U, 0x80U) == AAR_E_INVAL);
    assert(test_loader_chunk(0x80U, image + 0x80U, IMAGE_BYTES - 0x80U) ==
           AAR_OK);
    do {
        rc = zzapp_loader_end();
    } while (rc == ZZAPP_LOADER_IN_PROGRESS);
    assert(rc == AAR_OK);
    assert(get32(app_memory(0U, LOAD_OFF)) ==
           zzapp_test_arena_card() + LOAD_OFF);
    zzapp_loader_release();
}

/* Sections no PT_LOAD maps (debug data, a symbol table) cost nothing: a file
 * whose trailing 20 MiB are not loaded loads, and commits only the image
 * frame and the stack. */
static void test_large_trailing_section(void)
{
    const uint32_t bytes = IMAGE_BYTES + (20U << 20);
    uint8_t *image = malloc(bytes);
    uint32_t i;

    assert(image != NULL);
    zzapp_boot_init();
    make_reloc_image(image, 1);
    for (i = IMAGE_BYTES; i < bytes; i++)
        image[i] = stream_byte(i);
    assert(stream_load(image, bytes) == AAR_OK);
    assert(zzapp_proc_slot(0U)->memory.committed == (2U << 20));
    assert(get32(app_memory(0U, LOAD_OFF)) ==
           zzapp_test_arena_card() + LOAD_OFF);
    zzapp_loader_release();
    free(image);
}

/* LOAD_BEGIN, then `stop` loader calls (each LOAD_CHUNK or LOAD_END call,
 * IN_PROGRESS steps included), the first chunk `first` bytes long so the
 * headers complete in the second. Returns 1 when the load finished first. */
static int load_steps(const uint8_t *image, uint32_t bytes, uint32_t first,
                      uint32_t stop, uint32_t *chunk_steps)
{
    uint32_t steps = 0U;
    uint32_t off = 0U;
    int rc;

    *chunk_steps = 0U;
    assert(zzapp_loader_begin() == AAR_OK);
    while (off < bytes) {
        uint32_t n = off == 0U ? first : bytes - off;

        if (n > LOADER_UPLOAD_CHUNK_BYTES)
            n = LOADER_UPLOAD_CHUNK_BYTES;
        if (steps++ == stop)
            return 0;
        rc = zzapp_loader_chunk(off, image + off, n);
        if (rc == ZZAPP_LOADER_IN_PROGRESS) {
            (*chunk_steps)++;
            continue;
        }
        assert(rc == AAR_OK);
        off += n;
    }
    for (;;) {
        if (steps++ == stop)
            return 0;
        rc = zzapp_loader_end();
        if (rc != ZZAPP_LOADER_IN_PROGRESS)
            break;
    }
    assert(rc == AAR_OK);
    return 1;
}

/* An abort after any step of a load (before the headers are in, after the
 * frames are allocated, after the head bytes are copied, while chunks stream,
 * in every LOAD_END pass) gives back the pool, the ledger and the commit. */
static void test_abort_at_each_streaming_step(void)
{
    const uint32_t bytes = (2U << 20) + 0x200U;
    uint8_t *image = malloc(bytes);
    uint32_t stop;
    uint32_t most_chunk_steps = 0U;

    assert(image != NULL);
    memset(image, 0, bytes);
    make_reloc_image(image, 1);
    load0_from_file_start(image, bytes, bytes + (1U << 20));
    for (stop = 0U;; stop++) {
        uint32_t pool_used;
        uint32_t ledger_free;
        uint32_t chunk_steps;

        zzapp_boot_init();
        pool_used = host_card_pool_used();
        ledger_free = zzapp_loader_pool_free();
        if (load_steps(image, bytes, 40U, stop, &chunk_steps)) {
            zzapp_loader_release();
            break;
        }
        if (chunk_steps > most_chunk_steps)
            most_chunk_steps = chunk_steps;
        assert(zzapp_loader_abort() == AAR_OK);
        assert(zzapp_loader_state() == ZZAPP_ST_IDLE);
        assert(zzapp_proc_slot(0U)->memory.committed == 0U);
        assert(host_card_pool_used() == pool_used);
        assert(zzapp_loader_pool_free() == ledger_free);
        /* A new load on the same record starts clean. */
        assert(load_steps(image, bytes, 40U, UINT32_MAX, &chunk_steps));
        zzapp_loader_release();
        assert(host_card_pool_used() == pool_used);
    }
    /* The headers, the frame allocation and the head copy each took a
     * LOAD_CHUNK pass of their own. */
    assert(most_chunk_steps == 3U);
    free(image);
}

/* A PT_NOTE no PT_LOAD covers, past the head buffer: it is kept beside the
 * frames, and its descriptor (two MiB of heap) applies. */
static void test_note_beyond_head_outside_loads(void)
{
    const uint32_t note_off = 0x18000U;
    const uint32_t bytes = note_off + TEST_NOTE_BYTES + 0x1000U;
    uint8_t *image = calloc(1U, bytes);

    assert(image != NULL);
    zzapp_boot_init();
    make_image(image);
    memcpy(image + note_off, image + NOTE_OFF, TEST_NOTE_BYTES);
    memset(image + NOTE_OFF, 0, TEST_NOTE_BYTES);
    test_note_set(image + note_off, TEST_NOTE_W_MIN_HEAP_MIB, 2U);
    put32(image + PHOFF + 32U + 4U, note_off);
    assert(stream_load(image, bytes) == AAR_OK);
    assert(zzapp_proc_slot(0U)->heap_frame_count == 2U);
    zzapp_loader_release();
    free(image);
}

/* The program header table must end inside the head buffer. */
static void test_phdrs_beyond_head(void)
{
    const uint32_t bytes = 0x12000U;
    uint8_t *image = calloc(1U, bytes);

    assert(image != NULL);
    /* Inside the head the same headers load. */
    zzapp_boot_init();
    make_image(image);
    (void)grow_phdrs(image, ZZAPP_LOAD_HEAD_BYTES - 4U * 32U);
    assert(stream_load(image, bytes) == AAR_OK);
    zzapp_loader_release();
    zzapp_boot_init();
    make_image(image);
    (void)grow_phdrs(image, ZZAPP_LOAD_HEAD_BYTES - 4U * 32U + 4U);
    assert(stream_load(image, bytes) == AAR_E_INVAL);
    assert(zzapp_loader_state() == ZZAPP_ST_IDLE);
    assert(zzapp_proc_slot(0U)->memory.committed == 0U);
    free(image);
}

/* Segments that cannot be placed (two PT_LOADs overlap) leave nothing in the
 * frames, yet the note, inside a PT_LOAD and past the head buffer, is still
 * read: a note error is reported before the segment error, as the checks
 * have always run. */
static void test_note_error_with_unplaceable_segments(void)
{
    const uint32_t note_off = 0x18000U;
    const uint32_t bytes = note_off + 0x1000U;
    uint8_t *image = calloc(1U, bytes);
    uint8_t *note = image + note_off;
    uint8_t *ph;

    assert(image != NULL);
    make_image(image);
    memcpy(note, image + NOTE_OFF, TEST_NOTE_BYTES);
    memset(image + NOTE_OFF, 0, TEST_NOTE_BYTES);
    put32(image + PHOFF + 32U + 4U, note_off);
    load0_from_file_start(image, bytes, bytes + 8U);
    ph = grow_phdrs(image, 0x120U) + 3U * 32U;
    put32(ph + 0U, 1U);                   /* PT_LOAD over the first one */
    put32(ph + 8U, 0x80U);
    put32(ph + 20U, 0x100U);
    put32(ph + 24U, 6U);
    zzapp_boot_init();
    assert(stream_load(image, bytes) == AAR_E_INVAL);
    zzapp_boot_init();
    test_note_set(note, TEST_NOTE_W_PROFILE, AAR_PROFILE_A64);
    assert(stream_load(image, bytes) == AAR_E_PROFILE);
    zzapp_boot_init();
    test_note_set(note, TEST_NOTE_W_PROFILE, AAR_PROFILE_A32);
    test_note_set(note, TEST_NOTE_W_GROUPS_REQUIRED, 0x80000000U);
    assert(stream_load(image, bytes) == AAR_E_NOGROUP);
    assert(zzapp_proc_slot(0U)->memory.committed == 0U);
    free(image);
}

/* A 64 MiB stack loads; 16 bytes more is refused. The stack sits below the
 * code areas with an unmapped 1 MiB guard below it, and the heap stops at
 * the guard. */
static void test_large_stack_below_code_area(void)
{
    const uint32_t stack = 64U << 20;
    uint8_t image[IMAGE_BYTES];
    zzapp_proc_t *proc;
    uint32_t phys;
    uint32_t room;

    launcher_memory_limit = 0U;
    host_card_pool_reset(512U << 20);
    zzapp_boot_init();
    make_image(image);
    test_note_set(image + NOTE_OFF, TEST_NOTE_W_STACK_BYTES, stack + 16U);
    assert(load_end(image) == AAR_E_INVAL);

    zzapp_boot_init();
    make_image(image);
    test_note_set(image + NOTE_OFF, TEST_NOTE_W_STACK_BYTES, stack);
    assert(load_end(image) == AAR_OK);
    proc = zzapp_proc_slot(0U);
    assert(proc->stack_bytes == stack && proc->stack_frame_count == 64U);
    assert(proc->memory.committed == (65U << 20));
    assert(proc->stack_top == ZZAPP_CODE_RW_OFFSET);
    assert(proc->stack_base == ZZAPP_CODE_RW_OFFSET - stack);
    assert(proc->heap_limit == proc->stack_base - (1U << 20));
    /* Every stack frame is mapped, the guard below it is not. */
    assert(zzapp_as_user_phys(&proc->as, ZZAPP_AS_WINDOW_BASE +
                              proc->stack_base, &phys));
    assert(zzapp_as_user_phys(&proc->as, ZZAPP_AS_WINDOW_BASE +
                              proc->stack_top - 4U, &phys));
    assert(!zzapp_as_user_phys(&proc->as, ZZAPP_AS_WINDOW_BASE +
                               proc->heap_limit, &phys));
    /* The heap grows up to the guard and no further: the commit limit would
     * take another frame, the range does not. */
    room = proc->heap_limit - proc->heap_break;
    assert(zzapp_proc_heap_grow(room, NULL) == AAR_OK);
    assert(proc->heap_break == proc->heap_limit);
    assert(proc->memory.committed + (1U << 20) <= proc->memory.limit);
    assert(zzapp_proc_heap_grow(1U << 20, NULL) == AAR_E_NOMEM);
    /* The host build counts aar_heap_grow's commit without frames. Take it
     * back and map the frames the card's heap_grow maps: the last one ends
     * at the guard, which stays unmapped. */
    proc->memory.committed -= room;
    assert(zzapp_loader_heap_grow(room) == AAR_OK);
    assert(zzapp_as_user_phys(&proc->as, ZZAPP_AS_WINDOW_BASE +
                              proc->heap_limit - 4U, &phys));
    assert(!zzapp_as_user_phys(&proc->as, ZZAPP_AS_WINDOW_BASE +
                               proc->heap_limit, &phys));
    zzapp_loader_release();
    assert(zzapp_proc_slot(0U)->memory.committed == 0U);
    host_card_pool_reset(256U << 20);
}

/* An image whose one PT_LOAD maps the file from offset 0 and whose
 * PT_DYNAMIC (DT_NULL first) is `dyn_bytes` long at `dyn_off`. */
static uint8_t *make_dynamic_image(uint32_t bytes, uint32_t dyn_off,
                                   uint32_t dyn_bytes, uint32_t memsz)
{
    uint8_t *image = calloc(1U, bytes);

    assert(image != NULL);
    make_image(image);
    load0_from_file_start(image, bytes, memsz);
    put_dynamic_header(image, dyn_off);
    put32(image + PHOFF + 64U + 16U, dyn_bytes);
    put32(image + PHOFF + 64U + 20U, dyn_bytes);
    return image;
}

/* A side buffer overflow that comes only from frames the image cannot have
 * is refused for memory, the code and reason of the loader that staged the
 * file. Metadata too large outside every PT_LOAD stays AAR_E_INVAL. */
static void test_side_overflow_for_lack_of_frames(void)
{
    const uint32_t bytes = 0x8000U;
    const uint32_t dyn = ZZAPP_LOAD_SIDE_BYTES + 0x1000U;
    uint8_t *image;

    /* Inside the PT_LOAD, but its 3 MiB do not fit a 2 MiB limit. */
    image = make_dynamic_image(bytes, 0x1000U, dyn, 3U << 20);
    zzapp_boot_init();
    launcher_memory_limit = 2U << 20;
    last_refusal = 0U;
    assert(stream_load(image, bytes) == AAR_E_NOMEM);
    assert(last_refusal == AAR_REASON_MEMORY);
    launcher_memory_limit = 0U;
    free(image);
    /* Outside every PT_LOAD. */
    image = make_dynamic_image(bytes, 0x1000U, dyn, 3U << 20);
    load0_from_file_start(image, 0x1000U, 3U << 20);
    zzapp_boot_init();
    last_refusal = 0U;
    assert(stream_load(image, bytes) == AAR_E_INVAL);
    assert(last_refusal == 0U);
    free(image);
}

/* A PT_DYNAMIC above ZZAPP_LOAD_DYNAMIC_MAX, or PT_NOTE segments above
 * ZZAPP_LOAD_NOTES_MAX in all, is refused even inside a PT_LOAD: LOAD_END
 * reads them in one pass. */
static void test_dynamic_and_note_caps(void)
{
    const uint32_t bytes = 0x8000U;
    uint8_t *image;

    image = make_dynamic_image(bytes, 0x1000U, ZZAPP_LOAD_DYNAMIC_MAX,
                               bytes);
    zzapp_boot_init();
    assert(stream_load(image, bytes) == AAR_OK);
    zzapp_loader_release();
    free(image);
    image = make_dynamic_image(bytes, 0x1000U, ZZAPP_LOAD_DYNAMIC_MAX + 8U,
                               bytes);
    zzapp_boot_init();
    assert(stream_load(image, bytes) == AAR_E_INVAL);
    free(image);

    /* The AAR note followed by empty notes, up to the cap and past it. */
    image = make_dynamic_image(bytes, DYN_OFF, DT_BYTES, bytes);
    memcpy(image + 0x2000U, image + NOTE_OFF, TEST_NOTE_BYTES);
    put32(image + PHOFF + 32U + 4U, 0x2000U);
    put32(image + PHOFF + 32U + 16U, ZZAPP_LOAD_NOTES_MAX);
    zzapp_boot_init();
    assert(stream_load(image, bytes) == AAR_OK);
    zzapp_loader_release();
    put32(image + PHOFF + 32U + 16U, ZZAPP_LOAD_NOTES_MAX + 12U);
    zzapp_boot_init();
    assert(stream_load(image, bytes) == AAR_E_INVAL);
    free(image);
}

/* The dynamic section straddles the boundary between the first two image
 * frames and a RELA table the one between the second and third; both are
 * read through it. */
static void test_metadata_across_a_frame_boundary(void)
{
    const uint32_t edge = 1U << 20;
    const uint32_t dyn_off = edge - 16U;
    const uint32_t table = 2U * edge - 8U;  /* entry 0 straddles the edge */
    const uint32_t entries = 4U;
    const uint32_t bytes = 2U * edge + 0x1000U;
    uint8_t *image = make_dynamic_image(bytes, dyn_off, 32U, bytes);
    uint8_t small[IMAGE_BYTES];
    uint32_t holders[5];
    zzapp_proc_t *proc;
    uint32_t card;
    uint32_t i;

    /* Five other records take one image frame each, and every other one
     * gives it back: the ledger hands out the lowest free frames, so this
     * image's three frames are then apart. */
    zzapp_boot_init();
    make_image(small);
    for (i = 0U; i < 5U; i++) {
        holders[i] = zzapp_test_admit();
        selected_slot = holders[i];
        assert(zzapp_loader_begin() == AAR_OK);
        assert(test_loader_feed(small, IMAGE_BYTES) == AAR_OK);
        assert(zzapp_proc_slot(holders[i])->memory.committed == edge);
    }
    for (i = 0U; i < 5U; i += 2U) {
        selected_slot = holders[i];
        assert(zzapp_loader_abort() == AAR_OK);
    }
    selected_slot = 0U;
    for (i = 0U; i < entries; i++) {
        uint8_t *rel = image + table + i * 12U;

        put32(rel + 0U, LOAD_OFF + i * 4U);
        put32(rel + 4U, 23U);
        put32(rel + 8U, 0x40U * (i + 1U));
    }
    /* DT_RELA, DT_RELASZ, DT_RELAENT, DT_NULL. */
    memset(image + dyn_off, 0, 32U);
    put32(image + dyn_off + 0U, 7U);
    put32(image + dyn_off + 4U, table);
    put32(image + dyn_off + 8U, 8U);
    put32(image + dyn_off + 12U, entries * 12U);
    put32(image + dyn_off + 16U, 9U);
    put32(image + dyn_off + 20U, 12U);
    assert(stream_load(image, bytes) == AAR_OK);
    proc = zzapp_proc_slot(0U);
    /* The frames are apart, so a read that ran past a frame's end would
     * read some other memory. */
    assert(proc->image_frames[1] != proc->image_frames[0] + edge);
    assert(proc->image_frames[2] != proc->image_frames[1] + edge);
    card = zzapp_test_arena_card();
    for (i = 0U; i < entries; i++)
        assert(get32(app_memory(0U, LOAD_OFF + i * 4U)) ==
               card + 0x40U * (i + 1U));
    zzapp_loader_release();
    for (i = 1U; i < 5U; i += 2U) {
        selected_slot = holders[i];
        assert(zzapp_loader_abort() == AAR_OK);
    }
    selected_slot = 0U;
    free(image);
}

int main(void)
{
    uint8_t image[IMAGE_BYTES];
    uint32_t card;
    const aar_api *api;
    aar_heap_info mem;
    host_card_pool_reset(256U << 20);
    zzapp_boot_init();
    make_reloc_image(image, 1);
    assert(load_end(image) == AAR_OK);
    /* This host build uses the production address-space implementation. */
    card = zzapp_test_arena_card();
    assert(card == 0xc0000000u);
    assert(get32(app_memory(0U, LOAD_OFF)) == card + LOAD_OFF);
    assert(zzapp_proc_slot(0)->memory.committed == (2u << 20));
    zzapp_loader_release();
    zzapp_boot_init();
    test_uniform_megabyte_segments_map_as_sections();
    zzapp_boot_init();
    test_page_mapped_flush_work_is_bounded();
    zzapp_boot_init();
    test_large_load_is_bounded_and_exact();
    test_abort_releases_each_loader_slice();
    test_relocation_validation_is_sliced();
    test_relocation_allocation_and_zero_use_separate_passes();
    test_relocation_passes_are_bounded_and_flushed();
    test_huge_relocation_table_loads();
    test_bad_relocation_in_huge_table();
    test_abort_while_applying_huge_table();
    test_relocation_table_of_a_second_mapping();
    test_relr_tables_load();
    test_relr_tables_refused();
    test_huge_relr_table_is_sliced();
    test_elf_header_dynamic_and_entry_rules();
    test_dynamic_presence_and_relocation_targets();
    test_note_v1_load_rules();
    test_api_version_after_image_validation();
    test_load_past_16_mib();
    test_chunks_in_file_order();
    test_large_trailing_section();
    test_abort_at_each_streaming_step();
    test_note_beyond_head_outside_loads();
    test_phdrs_beyond_head();
    test_note_error_with_unplaceable_segments();
    test_side_overflow_for_lack_of_frames();
    test_dynamic_and_note_caps();
    test_metadata_across_a_frame_boundary();
    test_large_stack_below_code_area();
    zzapp_boot_init();
    make_image(image);
    assert(zzapp_loader_begin() == AAR_OK);
    assert(test_loader_chunk(0, image, IMAGE_BYTES) == AAR_OK);
    while (zzapp_loader_end() == ZZAPP_LOADER_IN_PROGRESS)
        ;
    assert(zzapp_loader_state() == ZZAPP_ST_LOADING);
    zzapp_loader_release();
    assert(zzapp_test_arena_mem() == NULL);
    assert(zzapp_proc_slot(0)->memory.committed == 0U);

    /* Every suspension point aborts cleanly, including the first. */
    zzapp_boot_init();
    make_image(image);
    assert(zzapp_loader_begin() == AAR_OK);
    assert(test_loader_chunk(0, image, IMAGE_BYTES) == AAR_OK);
    assert(zzapp_loader_end() == ZZAPP_LOADER_IN_PROGRESS);
    assert(zzapp_loader_abort() == AAR_OK);
    assert(zzapp_test_arena_mem() == NULL);
    assert(zzapp_proc_slot(0)->memory.committed == 0U);

    /* Stock GNU ld emits DT_REL: its addend is the target word, not a third
     * relocation field as in RELA. */
    zzapp_boot_init();
    make_reloc_image(image, 0);
    assert(load_end(image) == AAR_OK);
    card = zzapp_test_arena_card();
    assert(get32(app_memory(0U, LOAD_OFF)) == card + LOAD_OFF);
    zzapp_loader_release();
    /* REL's implicit addend is read from its virtual target after PT_LOAD
     * placement, not from the source-file offset: the segment sits 0x20 above
     * its file offsets, so the table, the dynamic section and the target all
     * move with it. */
    zzapp_boot_init();
    make_reloc_image(image, 0);
    put32(image + 24, LOAD_OFF + 0x20u);
    put32(image + PHOFF + 8, 0x20u);
    put32(image + RELA_OFF, LOAD_OFF + 0x20u);
    put32(image + DYN_OFF + 4, RELA_OFF + 0x20u);
    put32(image + LOAD_OFF, LOAD_OFF + 0x20u);
    assert(load_end(image) == AAR_OK);
    card = zzapp_test_arena_card();
    assert(get32(app_memory(0U, LOAD_OFF + 0x20u)) ==
           card + LOAD_OFF + 0x20u);
    zzapp_loader_release();

    zzapp_boot_init(); make_reloc_image(image, 0);
    put32(image + DYN_OFF + 20, 4u);       /* malformed entry size */
    assert(load_end(image) == AAR_E_INVAL);

    zzapp_boot_init(); make_reloc_image(image, 0);
    put32(image + RELA_OFF + 4, 2u);       /* unsupported relocation type */
    assert(load_end(image) == AAR_E_INVAL);

    zzapp_boot_init(); make_reloc_image(image, 1);
    put32(image + RELA_OFF + 4, 0x100u | 23u); /* nonzero symbol index */
    assert(load_end(image) == AAR_E_INVAL);

    zzapp_boot_init(); make_image(image);
    put32(image + 24, 0u);                 /* outside every PF_X segment */
    assert(load_end(image) == AAR_E_INVAL);

    zzapp_boot_init(); make_reloc_image(image, 1);
    put32(image + RELA_OFF + 4, 2);
    assert(load_end(image) == AAR_E_INVAL);

    zzapp_boot_init(); make_image(image);
    put32(image + PHOFF + 24, 3);
    assert(load_end(image) == AAR_E_INVAL);

    zzapp_boot_init(); make_image(image);
    assert(load_end(image) == AAR_OK);
    assert(zzapp_proc_slot(0)->memory.committed == (2u << 20));
    zzapp_proc_slot(0)->heap_base = 0x00100000u;
    zzapp_proc_slot(0)->heap_start = 0x00100000u;
    zzapp_proc_slot(0)->heap_break = 0x00100000u;
    zzapp_proc_slot(0)->heap_limit = 0x01000000u;
    api = zzapp_api_table();
    assert(api->heap_grow(3u << 20, NULL) == AAR_OK);
    assert(zzapp_proc_slot(0)->heap_break == 0x00400000u);
    assert(api->heap_info(&mem) == AAR_OK);
    assert(mem.committed == (5u << 20));
    assert(api->heap_shrink(2u << 20, NULL) == AAR_OK);
    assert(zzapp_proc_slot(0)->heap_break == 0x00200000u);
    zzapp_proc_slot(0)->heap_base = 0u;
    zzapp_proc_slot(0)->heap_start = 0u;
    zzapp_proc_slot(0)->heap_break = 0u;
    zzapp_proc_slot(0)->heap_limit = 32u << 20;
    zzapp_proc_slot(0)->memory.committed = 0u;
    zzapp_proc_slot(0)->memory.limit = 16u << 20;
    for (card = 0; card < 16u; card++)
        assert(api->heap_grow(1u << 20, NULL) == AAR_OK);
    assert(api->heap_grow(1u << 20, NULL) == AAR_E_NOMEM);
    assert(zzapp_proc_slot(0)->heap_break == (16u << 20));
    zzapp_loader_release();
    /*
     * A START can expire after the worker has claimed it.  The host must
     * validate the generation before publishing RUNNING or entering it.
     */
    zzapp_boot_init();
    make_image(image);
    assert(load_end(image) == AAR_OK);
    start_argc = 0U;
    rejected_started = 0;
    start_entered_result = AAR_E_IO;
    zzapp_test_set_entry(rejected_entry);
    start_pending = 1;
    zzapp_worker_hook();
    assert(!rejected_started);
    /* A raced, non-quarantined start rejection finishes in IDLE: the slot
     * reopens for the next claim instead of wedging in STOPPING. */
    assert(zzapp_runtime_state() == ZZAPP_ST_IDLE);
    assert(start_entered_generation == zzapp_current_generation());
    start_entered_result = AAR_OK;

    zzapp_boot_init();
    make_image(image);
    assert(load_end(image) == AAR_OK);
    set_argv("argv-test", 10u);
    start_argc = 1u;
    argv_started = 0;
    zzapp_test_set_entry(argv_entry);
    start_pending = 1;
    zzapp_worker_hook();
    assert(argv_started);

    zzapp_boot_init();
    make_image(image);
    assert(load_end(image) == AAR_OK);
    set_argv_full();
    start_argc = ZZAPP_ARGV_MAX;
    full_argv_started = 0;
    zzapp_test_set_entry(full_argv_entry);
    start_pending = 1;
    zzapp_worker_hook();
    assert(full_argv_started);

    /* The record of the first app was retired at its exit: the next app
     * claims a new one. */
    zzapp_boot_init();

    make_image(image);
    put32(image + PHOFF + 20u, (1u << 20) - LOAD_OFF);
    test_note_set(image + NOTE_OFF, TEST_NOTE_W_MIN_HEAP_MIB, 1u);
    set_argv("dynamic-argv", 13u);
    start_argc = 1u;
    assert(load_end(image) == AAR_OK);
    zzapp_test_set_entry(dynamic_entry);
    start_pending = 1;
    dynamic_started = 0;
    zzapp_worker_hook();
    assert(dynamic_started);

    zzapp_boot_init(); make_image(image);
    launcher_memory_limit = 16u << 20;
    assert(load_end(image) == AAR_OK);
    assert(zzapp_proc_slot(0)->memory.limit == launcher_memory_limit);
    zzapp_proc_slot(0)->heap_base = 0u;
    zzapp_proc_slot(0)->heap_start = 0u;
    zzapp_proc_slot(0)->heap_break = 0u;
    zzapp_proc_slot(0)->heap_limit = 32u << 20;
    api = zzapp_api_table();
    for (card = 0; card < 14u; card++)
        assert(api->heap_grow(1u << 20, NULL) == AAR_OK);
    assert(api->heap_grow(1u << 20, NULL) == AAR_E_NOMEM);
    zzapp_loader_release();
    launcher_memory_limit = 0u;

    zzapp_boot_init(); make_image(image);
    test_note_set(image + NOTE_OFF, TEST_NOTE_W_MIN_HEAP_MIB, 600u);
    assert(load_end(image) == AAR_E_NOMEM);
    assert(zzapp_loader_state() == ZZAPP_ST_IDLE);

    /* API 0.3 image ending on a frame with no reserved heap must still
     * start, including argc 0: the terminating argv pointer needs a frame. */
    zzapp_boot_init();
    make_image(image);
    put32(image + PHOFF + 20u, (1u << 20) - LOAD_OFF);
    test_note_set(image + NOTE_OFF, TEST_NOTE_W_MIN_HEAP_MIB, 0u);
    assert(load_end(image) == AAR_OK);
    assert(zzapp_proc_slot(0)->heap_frame_count == 0u);
    boundary_started = 0;
    start_argc = 0u;
    zzapp_test_set_entry(boundary_entry);
    start_pending = 1;
    zzapp_worker_hook();
    assert(boundary_started);
    assert(boundary_argc == 0);
    assert(boundary_argv0 == NULL);
    assert(boundary_frames >= 1u);

    /* An argv string that starts in one frame and ends in the next. */
    zzapp_boot_init();
    make_image(image);
    put32(image + PHOFF + 20u, 0xFFFE0u - LOAD_OFF);
    test_note_set(image + NOTE_OFF, TEST_NOTE_W_MIN_HEAP_MIB, 1u);
    assert(load_end(image) == AAR_OK);
    set_argv("frame-crossing-arg", 19u);
    boundary_started = 0;
    start_argc = 1u;
    zzapp_test_set_entry(crossing_entry);
    start_pending = 1;
    zzapp_worker_hook();
    assert(boundary_started);
    return 0;
}
