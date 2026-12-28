#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "l2_maint.h"
#include "sdk_smp_lock.h"

typedef intptr_t INTPTR;
typedef uint32_t u32;

/*
 * A small write-back cache model: one L1 and one L2 copy per 32-byte line
 * in front of a DDR array.  CPU stores land dirty in L1, a device (DMA)
 * writes DDR directly.  The wrapper's platform hooks act on this model, so
 * the tests check what software actually observes afterwards, not which
 * hooks were called.
 */
#define LINE 32U
#define BASE 0x1000U
#define LINES 10240U
#define BYTES (LINES * LINE)

#define L2_REG_CACHE_SYNC       0x0730U
#define L2_REG_CACHE_INVLD_PA   0x0770U
#define L2_REG_CACHE_CLEAN_PA   0x07B0U
#define L2_REG_CACHE_CLEAN_WAY  0x07BCU
#define L2_REG_CACHE_INV_CLN_PA 0x07F0U
#define L2_REG_DEBUG_CTRL       0x0F40U
#define L2_WAYS                 8U
#define MAX_L2_WRITES (LINES + LINES / (L2_MAINT_CHUNK_BYTES / LINE) + 2U)

struct l2_write {
    u32 offset;
    u32 value;
};

struct line {
    int valid;
    int dirty;
    uint8_t data[LINE];
};

static uint8_t ddr[BYTES];
static struct line l1[LINES];
/* The handoff tests give each line one owner. A flush by address reaches
 * either core, while a set/way flush only reaches the named core. */
static uint8_t l1_owner[LINES];
static struct line l2[LINES];

static int test_cpu;
static uint32_t irq_masked;
static unsigned l2_clean_calls;
static unsigned l2_clean_inv_calls;
static unsigned l2_inv_calls;
static unsigned l2_syncs;
static unsigned l2_debug_writes;
static unsigned syncs_at_lock_acquire;
static struct l2_write l2_writes[MAX_L2_WRITES];
static unsigned l2_write_count;
static INTPTR l2_clean_addresses[LINES];
static INTPTR l2_inv_addresses[LINES];
static INTPTR l2_clean_inv_addresses[LINES];
static unsigned l2_ops_unlocked;
static unsigned lock_holds;
static unsigned max_bytes_per_hold;
static unsigned bytes_this_hold;
/* Ways are modelled as line index modulo L2_WAYS. */
static unsigned way_cleans_per_hold;
static unsigned max_way_cleans_per_hold;
static unsigned l1_clean_alls;
static unsigned l1_flush_alls;
static unsigned l1_flush_lines;
static unsigned max_l1_flush_bytes;
static unsigned core1_requests;
static int core1_ack;

int smp_cpu_id(void) { return test_cpu; }
uint32_t smp_local_irq_save(void)
{
    uint32_t previous = irq_masked;
    irq_masked = 1U;
    return previous;
}
void smp_local_irq_restore(uint32_t state) { irq_masked = state; }
void smp_raw_spin_lock(volatile uint32_t *word)
{
    assert(*word == 0U);
    *word = 1U;
    lock_holds++;
    bytes_this_hold = 0U;
    way_cleans_per_hold = 0U;
    syncs_at_lock_acquire = l2_syncs;
}
int smp_raw_spin_try_lock(volatile uint32_t *word)
{
    if (*word != 0U)
        return 0;
    *word = 1U;
    lock_holds++;
    bytes_this_hold = 0U;
    way_cleans_per_hold = 0U;
    syncs_at_lock_acquire = l2_syncs;
    return 1;
}
void smp_raw_spin_unlock(volatile uint32_t *word)
{
    assert(*word == 1U);
    if (bytes_this_hold != 0U || way_cleans_per_hold != 0U)
        assert(l2_syncs > syncs_at_lock_acquire);
    *word = 0U;
}

static unsigned index_of(INTPTR address)
{
    assert(address >= (INTPTR)BASE && address < (INTPTR)(BASE + BYTES));
    assert(((u32)address & (LINE - 1U)) == 0U);
    return (unsigned)(((u32)address - BASE) / LINE);
}

static void l2_op_locked(void)
{
    if (irq_masked == 0U)
        l2_ops_unlocked++;
    bytes_this_hold += LINE;
    if (bytes_this_hold > max_bytes_per_hold)
        max_bytes_per_hold = bytes_this_hold;
}

/* An outer non-cacheable range (the ring window): the PL310 neither fills nor allocates for it,
 * so an L1 refill reads DDR and an L1 clean/evict writes DDR directly. */
static u32 nc_lo;
static u32 nc_hi;

/* An inner+outer non-cacheable range (the opt-in ring window type): no cache ever holds a line of it; CPU stores
 * are posted (byte-granular) in the store buffer and reach DDR only when a DSB completes them; loads see the
 * store buffer, then DDR. */
static u32 inl_lo;
static u32 inl_hi;
static uint8_t sb_data[BYTES];
static uint8_t sb_valid[BYTES];
static unsigned dsb_calls;
static unsigned pending_at_last_sync;

static int is_inl(u32 a)
{
    return a >= inl_lo && a < inl_hi;
}

static unsigned pending_stores(void)
{
    unsigned i, n = 0U;

    for (i = 0U; i < BYTES; i++)
        n += sb_valid[i];
    return n;
}

static void drain_stores(void)
{
    unsigned i;

    for (i = 0U; i < BYTES; i++)
        if (sb_valid[i]) {
            ddr[i] = sb_data[i];
            sb_valid[i] = 0U;
        }
}

void l2_maint_platform_dsb(void)
{
    dsb_calls++;
    drain_stores();
}

static int is_nc(unsigned i)
{
    u32 a = BASE + i * LINE;

    return a >= nc_lo && a < nc_hi;
}

/* CPU view: L1, then L2, then DDR, with line fills on a miss. */
static struct line *cpu_line(u32 address)
{
    unsigned i = index_of((INTPTR)(address & ~(LINE - 1U)));

    if (!l1[i].valid)
        l1_owner[i] = (uint8_t)test_cpu;
    if (!l1[i].valid && is_nc(i)) {
        memcpy(l1[i].data, &ddr[i * LINE], LINE);
        l1[i].valid = 1;
        l1[i].dirty = 0;
    }
    if (!l1[i].valid) {
        if (!l2[i].valid) {
            memcpy(l2[i].data, &ddr[i * LINE], LINE);
            l2[i].valid = 1;
            l2[i].dirty = 0;
        }
        memcpy(l1[i].data, l2[i].data, LINE);
        l1[i].valid = 1;
        l1[i].dirty = 0;
    }
    return &l1[i];
}

static void cpu_store(u32 address, uint8_t value)
{
    struct line *line;

    if (is_inl(address)) {
        sb_data[address - BASE] = value;
        sb_valid[address - BASE] = 1U;
        return;
    }
    line = cpu_line(address);

    line->data[address & (LINE - 1U)] = value;
    line->dirty = 1;
}

static uint8_t cpu_load(u32 address)
{
    if (is_inl(address))
        return sb_valid[address - BASE] ? sb_data[address - BASE] : ddr[address - BASE];
    return cpu_line(address)->data[address & (LINE - 1U)];
}

static void l1_clean_inv(unsigned i)
{
    if (is_nc(i) && l1[i].valid && l1[i].dirty)
        memcpy(&ddr[i * LINE], l1[i].data, LINE);
    else if (l1[i].valid && l1[i].dirty) {
        memcpy(l2[i].data, l1[i].data, LINE);
        l2[i].valid = 1;
        l2[i].dirty = 1;
    }
    l1[i].valid = 0;
    l1[i].dirty = 0;
}

static void l2_clean_inv(unsigned i)
{
    if (l2[i].valid && l2[i].dirty)
        memcpy(&ddr[i * LINE], l2[i].data, LINE);
    l2[i].valid = 0;
    l2[i].dirty = 0;
}

static void l1_clean(unsigned i)
{
    if (is_nc(i) && l1[i].valid && l1[i].dirty)
        memcpy(&ddr[i * LINE], l1[i].data, LINE);
    else if (l1[i].valid && l1[i].dirty) {
        memcpy(l2[i].data, l1[i].data, LINE);
        l2[i].valid = 1;
        l2[i].dirty = 1;
    }
    l1[i].dirty = 0;
}

void l2_maint_platform_l1_flush_range(INTPTR address, u32 length)
{
    u32 a = (u32)address & ~(LINE - 1U);
    u32 end = (u32)address + length;

    if (length > max_l1_flush_bytes)
        max_l1_flush_bytes = length;
    for (; a < end; a += LINE) {
        l1_clean_inv(index_of((INTPTR)a));
        l1_flush_lines++;
    }
    drain_stores();                         /* the BSP's flush by address ends in a DSB */
}
void l2_maint_platform_l1_clean_range(INTPTR address, u32 length)
{
    u32 a = (u32)address & ~(LINE - 1U);
    u32 end = (u32)address + length;

    for (; a < end; a += LINE)
        l1_clean(index_of((INTPTR)a));
    drain_stores();
}

void l2_maint_platform_l1_clean_all(void)
{
    unsigned i;

    for (i = 0U; i < LINES; i++)
        l1_clean(i);
    drain_stores();
    l1_clean_alls++;
}

static void flush_local_l1(int cpu)
{
    for (unsigned i = 0U; i < LINES; i++)
        if (l1_owner[i] == cpu)
            l1_clean_inv(i);
}

void l2_maint_platform_l1_flush(void)
{
    l1_flush_alls++;
    flush_local_l1(test_cpu);
}

int scheduler_core1_try_clean_dcache(void)
{
    /* Core 0 must be interruptible and must not have taken the PL310 lock
     * or flushed its own L1 before waiting for core 1. */
    assert(test_cpu == 0 && irq_masked == 0U);
    assert(lock_holds == 0U && l1_flush_alls == 0U);
    core1_requests++;
    if (core1_ack)
        flush_local_l1(1);
    return core1_ack;
}

void l2_maint_platform_l1_clean_inv_line(INTPTR address)
{
    l1_clean_inv(index_of(address));
}
void l2_maint_platform_l1_inv_line(INTPTR address)
{
    unsigned i = index_of(address);

    l1[i].valid = 0;
    l1[i].dirty = 0;
}
static void l2_clean(unsigned i)
{
    if (l2[i].valid && l2[i].dirty)
        memcpy(&ddr[i * LINE], l2[i].data, LINE);
    l2[i].dirty = 0;
}

void l2_maint_platform_l2_write(u32 offset, u32 value)
{
    unsigned i;

    assert(l2_write_count < MAX_L2_WRITES);
    l2_writes[l2_write_count++] = (struct l2_write){ offset, value };
    switch (offset) {
    case L2_REG_CACHE_CLEAN_PA:
        i = index_of((INTPTR)value);
        l2_op_locked();
        l2_clean_addresses[l2_clean_calls++] = (INTPTR)value;
        l2_clean(i);
        break;
    case L2_REG_CACHE_INV_CLN_PA:
        i = index_of((INTPTR)value);
        l2_op_locked();
        l2_clean_inv_addresses[l2_clean_inv_calls++] = (INTPTR)value;
        l2_clean_inv(i);
        break;
    case L2_REG_CACHE_INVLD_PA:
        i = index_of((INTPTR)value);
        l2_op_locked();
        l2_inv_addresses[l2_inv_calls++] = (INTPTR)value;
        l2[i].valid = 0;
        l2[i].dirty = 0;
        break;
    case L2_REG_CACHE_CLEAN_WAY:
        if (irq_masked == 0U)
            l2_ops_unlocked++;
        assert(bytes_this_hold == 0U);
        if (++way_cleans_per_hold > max_way_cleans_per_hold)
            max_way_cleans_per_hold = way_cleans_per_hold;
        for (i = 0U; i < LINES; i++)
            if ((value & (1U << (i % L2_WAYS))) != 0U)
                l2_clean(i);
        break;
    case L2_REG_CACHE_SYNC:
        pending_at_last_sync = pending_stores();   /* a publish whose Cache Sync ran with stores still in the core is the bug */
        if (irq_masked == 0U)
            l2_ops_unlocked++;
        l2_syncs++;
        break;
    case L2_REG_DEBUG_CTRL:
        l2_debug_writes++;
        break;
    default:
        assert(0);
    }
}

/* The model completes a way operation as soon as it is written. */
u32 l2_maint_platform_l2_read(u32 offset)
{
    assert(offset == L2_REG_CACHE_CLEAN_WAY);
    return 0U;
}

void l2_maint_platform_l2_flush(void)
{
    unsigned i;

    if (irq_masked == 0U)
        l2_ops_unlocked++;
    for (i = 0U; i < LINES; i++)
        l2_clean_inv(i);
}

/* The model has no separate I-cache: invalidating the core's L1 I-side
 * only has to leave L1 D and L2 untouched. */
static unsigned l1_icache_invalidates;
void l2_maint_platform_l1_icache_invalidate_range(INTPTR address, u32 length)
{
    (void)address;
    (void)length;
    l1_icache_invalidates++;
}

/* An instruction fetch after an L1 I-cache miss reads the unified L2,
 * then DDR. */
static uint8_t fetch(u32 address)
{
    unsigned i = index_of((INTPTR)(address & ~(LINE - 1U)));

    if (l2[i].valid)
        return l2[i].data[address & (LINE - 1U)];
    return ddr[address - BASE];
}

static void reset_model(void)
{
    memset(ddr, 0, sizeof(ddr));
    memset(l1, 0, sizeof(l1));
    memset(l2, 0, sizeof(l2));
    l2_clean_calls = 0U;
    l2_clean_inv_calls = 0U;
    l2_inv_calls = 0U;
    l2_syncs = 0U;
    l2_debug_writes = 0U;
    l2_ops_unlocked = 0U;
    lock_holds = 0U;
    max_bytes_per_hold = 0U;
    bytes_this_hold = 0U;
    syncs_at_lock_acquire = 0U;
    l2_write_count = 0U;
    nc_lo = 0U;
    nc_hi = 0U;
    inl_lo = 0U;
    inl_hi = 0U;
    memset(sb_valid, 0, sizeof(sb_valid));
    dsb_calls = 0U;
    pending_at_last_sync = 0U;
    way_cleans_per_hold = 0U;
    max_way_cleans_per_hold = 0U;
    l1_clean_alls = 0U;
    l1_flush_alls = 0U;
    l1_flush_lines = 0U;
    max_l1_flush_bytes = 0U;
    core1_requests = 0U;
    core1_ack = 0;
}

/* Each 4 KiB serialized PL310 batch covers every line, then syncs once. */
static void test_invalidate_batches_sync(void)
{
    const u32 buf = 0x1000U;
    const u32 len = L2_MAINT_CHUNK_BYTES * 2U + LINE;
    unsigned i;

    reset_model();
    l2_maint_dcache_invalidate_range((INTPTR)buf, len);
    assert(l2_clean_inv_calls == 0U);
    assert(l2_inv_calls == len / LINE);
    for (i = 0U; i < l2_inv_calls; i++)
        assert(l2_inv_addresses[i] == (INTPTR)(buf + i * LINE));
    assert(l2_syncs == 3U);
    assert(max_bytes_per_hold <= L2_MAINT_CHUNK_BYTES);
    assert(irq_masked == 0U);
}

/* A DMA receive buffer that starts and ends mid-line, with CPU-owned dirty
 * data in the same lines just outside it (the boot-time SD fault: a static
 * next to a buffer reverted to power-on DDR contents). */
static void test_invalidate_keeps_neighbours(void)
{
    const u32 buf = 0x2011U;
    const u32 len = 0x1FC0U;    /* ends mid-line at 0x3FD1 */
    const u32 before = buf - 1U;
    const u32 after = buf + len;
    u32 a;

    reset_model();
    /* Stale cached copies of the whole region, plus dirty neighbours. */
    for (a = buf - 0x11U; a < after + 0x2FU; a++)
        (void)cpu_load(a);
    cpu_store(before, 0xA5U);
    cpu_store(after, 0x5AU);
    /* Some lines also sit dirty-but-evicted in L2 only. */
    l1_clean_inv(index_of(0x2400));
    /* The device writes the whole lines inside the buffer to DDR. */
    for (a = (buf + LINE - 1U) & ~(LINE - 1U); a < (after & ~(LINE - 1U)); a++)
        ddr[a - BASE] = (uint8_t)(a * 7U);

    l2_maint_dcache_invalidate_range((INTPTR)buf, len);
    assert(cpu_load(before) == 0xA5U);
    assert(cpu_load(after) == 0x5AU);
    for (a = (buf + LINE - 1U) & ~(LINE - 1U); a < (after & ~(LINE - 1U)); a++)
        assert(cpu_load(a) == (uint8_t)(a * 7U));
    assert(l2_clean_inv_calls == 2U);
    assert(l2_clean_inv_addresses[0] == (INTPTR)0x2000U);
    assert(l2_clean_inv_addresses[1] == (INTPTR)0x3FC0U);
    assert(l2_syncs == 4U);
    assert(l2_ops_unlocked == 0U);
    assert(max_bytes_per_hold <= L2_MAINT_CHUNK_BYTES);
    assert(irq_masked == 0U);
}

/* A range inside a single line must clean it, not drop the neighbours. */
static void test_invalidate_within_one_line(void)
{
    reset_model();
    cpu_store(0x5000U, 0x11U);
    cpu_store(0x5004U, 0x22U);
    cpu_store(0x501FU, 0x33U);
    l2_maint_dcache_invalidate_range((INTPTR)0x5004U, 4U);
    assert(cpu_load(0x5000U) == 0x11U);
    assert(cpu_load(0x501FU) == 0x33U);
    assert(l2_clean_inv_calls == 1U);
    assert(l2_clean_inv_addresses[0] == (INTPTR)0x5000U);
    assert(l2_inv_calls == 0U);
    assert(l2_syncs == 1U);
    assert(l2_ops_unlocked == 0U);
}

/* The L2-only variant used for DMA lines has the same edge rule. */
static void test_l2_invalidate_keeps_neighbours(void)
{
    reset_model();
    cpu_store(0x6008U, 0x77U);
    l1_clean_inv(index_of(0x6000));
    l2_maint_l2_invalidate_range((INTPTR)0x6010U, 0x30U);
    assert(cpu_load(0x6008U) == 0x77U);
    assert(l2_clean_inv_calls == 1U);
    assert(l2_clean_inv_addresses[0] == (INTPTR)0x6000U);
    assert(l2_inv_calls == 1U);
    assert(l2_inv_addresses[0] == (INTPTR)0x6020U);
    assert(l2_syncs == 2U);
    assert(l2_ops_unlocked == 0U);
}

/*
 * Scanout consumes DDR through the HP port, so L1 and L2 clean is sufficient:
 * the surface stays resident in both caches, without sacrificing display
 * coherency.  One 640x480 CLUT8 frame must not add per-line debug writes or
 * more than one serialized batch per 4 KiB.
 */
static void test_present_clean_reaches_ddr(void)
{
    const u32 buf = BASE;
    const u32 len = 640U * 480U;
    const unsigned batches = len / L2_MAINT_CHUNK_BYTES;
    u32 a;
    unsigned i;
    unsigned clean_writes = 0U;
    unsigned sync_writes = 0U;

    reset_model();
    for (a = buf; a < buf + len; a++)
        cpu_store(a, (uint8_t)(a * 5U));
    l2_maint_dcache_clean_range((INTPTR)buf, len);
    for (a = buf; a < buf + len; a++)
        assert(ddr[a - BASE] == (uint8_t)(a * 5U));
    assert(l2_clean_calls == len / LINE);
    assert(l2_clean_inv_calls == 0U);
    assert(l2_inv_calls == 0U);
    for (i = 0U; i < l2_write_count; i++) {
        if (l2_writes[i].offset == L2_REG_CACHE_CLEAN_PA) {
            assert(l2_writes[i].value == buf + clean_writes * LINE);
            clean_writes++;
        } else if (l2_writes[i].offset == L2_REG_CACHE_SYNC) {
            assert(l2_writes[i].value == 0U);
            sync_writes++;
        } else {
            assert(0);
        }
    }
    assert(clean_writes == len / LINE);
    assert(sync_writes <= batches);
    assert(l2_syncs <= batches);
    assert(l2_debug_writes == 0U);
    assert(lock_holds <= batches);
    assert(max_bytes_per_hold <= L2_MAINT_CHUNK_BYTES);
    assert(l2_ops_unlocked == 0U);
    assert(irq_masked == 0U);
}

/* A written frame of at least L2_MAINT_WAY_CLEAN_MIN_BYTES reaches DDR through
 * one L1 set/way clean and one clean per PL310 way, each in its own lock hold
 * with a sync, and stays cached. */
static void test_written_range_cleans_by_way(void)
{
    const u32 buf = BASE + 0x20U;
    const u32 len = L2_MAINT_WAY_CLEAN_MIN_BYTES + 3U * LINE;
    u32 a;
    unsigned i, ways = 0U;

    reset_model();
    for (a = buf; a < buf + len; a++)
        cpu_store(a, (uint8_t)(a * 7U));
    l2_maint_dcache_clean_written_range((INTPTR)buf, len);
    for (a = buf; a < buf + len; a++)
        assert(ddr[a - BASE] == (uint8_t)(a * 7U));
    for (i = index_of((INTPTR)buf); i <= index_of((INTPTR)((buf + len - 1U) & ~(LINE - 1U))); i++)
        assert(l1[i].valid && !l1[i].dirty);
    for (i = 0U; i < l2_write_count; i++) {
        if (l2_writes[i].offset == L2_REG_CACHE_CLEAN_WAY) {
            assert(l2_writes[i].value == 1U << ways);
            ways++;
        } else {
            assert(l2_writes[i].offset == L2_REG_CACHE_SYNC);
        }
    }
    assert(ways == L2_WAYS);
    assert(l1_clean_alls == 1U);
    assert(l2_clean_calls == 0U);
    assert(l2_syncs == L2_WAYS);
    assert(lock_holds == L2_WAYS);
    assert(max_way_cleans_per_hold == 1U);
    assert(l2_ops_unlocked == 0U);
    assert(irq_masked == 0U);
}

/* Below the threshold the written-range clean is the clean by address. */
static void test_written_range_small_uses_lines(void)
{
    const u32 buf = BASE;
    const u32 len = L2_MAINT_WAY_CLEAN_MIN_BYTES - LINE;
    u32 a;

    reset_model();
    for (a = buf; a < buf + len; a++)
        cpu_store(a, (uint8_t)(a * 11U));
    l2_maint_dcache_clean_written_range((INTPTR)buf, len);
    for (a = buf; a < buf + len; a++)
        assert(ddr[a - BASE] == (uint8_t)(a * 11U));
    assert(l2_clean_calls == len / LINE);
    assert(l1_clean_alls == 0U);
    assert(max_way_cleans_per_hold == 0U);
    assert(max_bytes_per_hold <= L2_MAINT_CHUNK_BYTES);
    assert(l2_ops_unlocked == 0U);
}

/* Flush pushes every dirty byte of the range to DDR, in bounded chunks. */
static void test_flush_reaches_ddr(void)
{
    const u32 buf = 0x1003U;
    const u32 len = 9000U;
    u32 a;

    reset_model();
    for (a = buf; a < buf + len; a++)
        cpu_store(a, (uint8_t)(a * 3U));
    l2_maint_dcache_flush_range((INTPTR)buf, len);
    for (a = buf; a < buf + len; a++)
        assert(ddr[a - BASE] == (uint8_t)(a * 3U));
    assert(l2_clean_inv_calls == (len + (buf & (LINE - 1U)) + LINE - 1U) / LINE);
    assert(l2_inv_calls == 0U);
    assert(l2_syncs == 3U);
    assert(l2_debug_writes == 0U);
    assert(l2_ops_unlocked == 0U);
    assert(max_bytes_per_hold <= L2_MAINT_CHUNK_BYTES);
    assert(lock_holds >= (len + L2_MAINT_CHUNK_BYTES - 1U) / L2_MAINT_CHUNK_BYTES);
    assert(irq_masked == 0U);
}

static void check_nc_handoff(u32 len, int ack)
{
    const u32 buf = BASE + 13U;
    const u32 end = buf + len;
    const unsigned lines = (end - BASE + LINE - 1U) / LINE;
    const int large = len >= L2_MAINT_WAY_CLEAN_MIN_BYTES;

    reset_model();
    core1_ack = ack;
    /* Core 0 owns the first partial line, core 1 the rest, including
     * the dirty neighbour after the last pixel. */
    for (u32 a = buf - 1U; a <= end; ++a) {
        test_cpu = a >= BASE + LINE;
        cpu_store(a, test_cpu ? 0x82U : 0x71U);
    }
    test_cpu = 0;
    l2_maint_dcache_prepare_nc_range((INTPTR)buf, len);
    assert(core1_requests == (large ? 1U : 0U));
    assert(l1_flush_alls == (large && ack ? 1U : 0U));
    assert(l1_flush_lines == (large && ack ? 0U : lines));
    assert(max_l1_flush_bytes <= L2_MAINT_CHUNK_BYTES);
    if (large)
        assert(lock_holds == 1U && l2_write_count == 0U);
    else
        assert(l2_clean_inv_calls == lines);
    assert(l2_ops_unlocked == 0U && irq_masked == 0U);
    assert(ddr[buf - 1U - BASE] == 0x71U && ddr[end - BASE] == 0x82U);

    /* After the NC write, neither owner may read cached old pixels. */
    memset(ddr + (buf - BASE), 0x35, len);
    for (u32 a = buf; a < end; ++a) {
        test_cpu = a >= BASE + LINE;
        assert(cpu_load(a) == 0x35U);
    }
}

static void test_nc_handoff_preserves_neighbours(void)
{
    test_cpu = 0;
    reset_model();
    cpu_store(BASE + 13U, 0x71U);
    l2_maint_dcache_prepare_nc_range((INTPTR)(BASE + 13U), 0U);
    assert(core1_requests == 0U && lock_holds == 0U);
    assert(l1_flush_alls == 0U && l1_flush_lines == 0U && l1[0].dirty);

    check_nc_handoff(41U, 1);
    check_nc_handoff(L2_MAINT_WAY_CLEAN_MIN_BYTES, 1);
    check_nc_handoff(L2_MAINT_WAY_CLEAN_MIN_BYTES + 2U, 0);
    test_cpu = 1;
}

static void test_whole_cache_flush(void)
{
    reset_model();
    test_cpu = 0;
    cpu_store(0x7000U, 0x42U);
    l2_maint_dcache_flush();
    assert(ddr[0x7000U - BASE] == 0x42U);
    l2_maint_l2_flush();
    assert(l2_ops_unlocked == 0U);
    assert(irq_masked == 0U);
    test_cpu = 1;
}

/* The app loader: copy code on core 1, clean L1 to the unified L2 only,
 * then invalidate the I-side.  The fetched code must be what was written
 * (the BSP's Xil_ICacheInvalidateRange also invalidated L2 and fetched
 * power-on DDR instead). */
static void test_loader_code_visible(void)
{
    u32 a;

    reset_model();
    for (a = 0x8000U; a < 0x8100U; a++)
        cpu_store(a, (uint8_t)(a ^ 0x5AU));
    l2_maint_platform_l1_flush_range((INTPTR)0x8000U, 0x100U);
    l2_maint_icache_invalidate_range((INTPTR)0x8000U, 0x100U);
    for (a = 0x8000U; a < 0x8100U; a++)
        assert(fetch(a) == (uint8_t)(a ^ 0x5AU));
    assert(l1_icache_invalidates == 1U);
    assert(l2_ops_unlocked == 0U);
}


/* ---- outer non-cacheable ring window: CPU stores, device (HP/PL330) reads DDR only ---- */
static void nc_range(u32 lo, u32 hi)
{
    nc_lo = lo;
    nc_hi = hi;
}

static unsigned l2_valid_lines(void)
{
    unsigned i, n = 0U;

    for (i = 0U; i < LINES; i++)
        n += l2[i].valid != 0;
    return n;
}

static unsigned pa_ops(void)
{
    return l2_clean_calls + l2_clean_inv_calls + l2_inv_calls;
}

/* The published bytes reach DDR (partial first/last lines, dirty unrelated neighbours included),
 * with no per-line PL310 operation, exactly one Cache Sync and one lock hold, L1 lines retained. */
static void test_outer_nc_publish_partial_lines(void)
{
    const u32 base = BASE + 0x10000U;
    const u32 buf = base + 7U;
    const u32 len = 60000U - 11U;             /* a full command buffer's worth, ends mid-line */
    const u32 head = buf & ~(LINE - 1U);
    const u32 tail = (buf + len) & ~(LINE - 1U);
    u32 a;

    reset_model();
    nc_range(base, base + 0x20000U);
    for (a = head; a < buf; a++) cpu_store(a, (uint8_t)(0x40U + a));
    for (a = buf; a < buf + len; a++) cpu_store(a, (uint8_t)(a * 7U));
    for (a = buf + len; a < tail + LINE; a++) cpu_store(a, (uint8_t)(0x90U + a));
    l2_maint_dcache_clean_outer_nc_range((INTPTR)buf, len);
    for (a = head; a < buf; a++) assert(ddr[a - BASE] == (uint8_t)(0x40U + a));
    for (a = buf; a < buf + len; a++) assert(ddr[a - BASE] == (uint8_t)(a * 7U));
    for (a = buf + len; a < tail + LINE; a++) assert(ddr[a - BASE] == (uint8_t)(0x90U + a));
    assert(pa_ops() == 0U && l2_debug_writes == 0U);
    assert(l2_syncs == 1U && lock_holds == 1U);
    assert(l2_ops_unlocked == 0U && irq_masked == 0U);
    assert(l2_valid_lines() == 0U);                              /* the PL310 never held a line */
    for (a = head; a < tail + LINE; a += LINE) {
        unsigned i = index_of((INTPTR)a);

        assert(l1[i].valid && !l1[i].dirty);                     /* retained, clean */
    }
    /* the next write of the ring needs no fill: it hits the retained L1 line */
    for (a = buf; a < buf + 64U; a++) assert(cpu_load(a) == (uint8_t)(a * 7U));
    assert(l2_valid_lines() == 0U);
    /* nothing published outside what the CPU wrote: DDR beyond the range is untouched */
    assert(ddr[tail + LINE - BASE] == 0U);
    l2_maint_dcache_clean_outer_nc_range((INTPTR)buf, 0U);       /* empty: no hold at all */
    assert(l2_syncs == 1U && lock_holds == 1U);
}

/* The legacy clean-and-invalidate path stays correct on the window (the 2-byte fence clear uses it),
 * and the fence protocol is unchanged: clear = flush, poll = invalidate then read. A clean-only clear
 * followed by the device write reads stale, which is why polls invalidate. */
static void test_outer_nc_fence_protocol(void)
{
    const u32 cmd = BASE + 0x10000U;
    const u32 fence = (cmd + 63488U) & ~(LINE - 1U);
    u32 a;

    reset_model();
    nc_range(cmd, cmd + 0x20000U);
    for (a = cmd; a < cmd + 4096U; a++) cpu_store(a, (uint8_t)a);
    cpu_store(fence, 0U);
    l2_maint_dcache_clean_outer_nc_range((INTPTR)cmd, 4096U);
    l2_maint_dcache_flush_range((INTPTR)fence, 2U);          /* the fence clear, legacy path */
    assert(ddr[fence - BASE] == 0U);
    assert(cpu_load(fence) == 0U);                           /* a poll before the device wrote */
    ddr[fence - BASE] = 0xA5U;                               /* HP writes the fence */
    assert(cpu_load(fence) == 0U);                           /* stale until invalidated */
    l2_maint_dcache_invalidate_range((INTPTR)fence, 2U);     /* unchanged invalidate path */
    assert(cpu_load(fence) == 0xA5U);
    assert(l2_valid_lines() == 0U);
    for (a = cmd; a < cmd + 4096U; a += LINE) {
        unsigned i = index_of((INTPTR)a);

        assert(l1[i].valid && !l1[i].dirty);                 /* the command lines stay retained */
    }
    /* negative control: a clean-only clear leaves the stale line */
    reset_model();
    nc_range(cmd, cmd + 0x20000U);
    cpu_store(fence, 0U);
    l2_maint_dcache_clean_outer_nc_range((INTPTR)fence, 2U);
    ddr[fence - BASE] = 0xA5U;
    assert(cpu_load(fence) == 0U);
}

/* Random ring traffic: the DDR image the device reads is byte-identical to the legacy flush path. */
static uint64_t nc_ring_run(int nc, unsigned seed, unsigned *pa)
{
    const u32 buffers = 8U, stride = 16U * 1024U, base = BASE + 0x8000U;
    uint64_t sum = 1469598103934665603ULL;
    unsigned s, ops = 0U;

    reset_model();
    nc_range(base, base + buffers * stride);
    srand(seed);
    for (s = 0U; s < 160U; s++) {
        u32 b = s % buffers, start = base + b * stride;
        u32 off = (u32)(rand() % 64U), len = 512U + (u32)(rand() % 9000U), a, i;

        for (a = start + off; a < start + off + len; a++)
            cpu_store(a, (uint8_t)rand());
        if (nc) l2_maint_dcache_clean_outer_nc_range((INTPTR)(start + off), len);
        else l2_maint_dcache_flush_range((INTPTR)(start + off), len);
        ops += pa_ops();
        l2_write_count = 0U; l2_clean_calls = 0U; l2_clean_inv_calls = 0U; l2_inv_calls = 0U;
        for (i = 0U; i < stride; i++) sum = (sum ^ ddr[start - BASE + i]) * 1099511628211ULL;
    }
    *pa = ops;
    return sum;
}

static void test_outer_nc_matches_legacy_ddr_image(void)
{
    unsigned seed;

    for (seed = 1U; seed <= 20U; seed++) {
        unsigned legacy_ops, nc_ops;
        uint64_t a = nc_ring_run(0, seed, &legacy_ops);
        uint64_t b = nc_ring_run(1, seed, &nc_ops);

        assert(a == b);
        assert(nc_ops == 0U && legacy_ops > 0U);
    }
}

static void test_outer_nc_multicore(void)
{
    int cpu;

    for (cpu = 0; cpu < 2; cpu++) {
        const u32 base = BASE + 0x4000U;
        u32 a;

        test_cpu = cpu;
        reset_model();
        nc_range(base, base + 0x20000U);
        for (a = base + 13U; a < base + 13U + 40000U; a++) cpu_store(a, (uint8_t)(a + cpu));
        l2_maint_dcache_clean_outer_nc_range((INTPTR)(base + 13U), 40000U);
        for (a = base + 13U; a < base + 13U + 40000U; a++) assert(ddr[a - BASE] == (uint8_t)(a + cpu));
        assert(lock_holds == 1U && l2_syncs == 1U && l2_ops_unlocked == 0U && irq_masked == 0U);
        assert(max_bytes_per_hold == 0U);                          /* no PL310 line op under the lock */
    }
    test_cpu = 1;
}

static void inner_range(u32 lo, u32 hi)
{
    inl_lo = lo;
    inl_hi = hi;
}

static unsigned inner_lines_in_l1(u32 lo, u32 hi)
{
    u32 a;
    unsigned n = 0U;

    for (a = lo & ~(LINE - 1U); a < hi; a += LINE)
        n += l1[index_of((INTPTR)a)].valid != 0;
    return n;
}

/* The published bytes reach DDR only through the DSB: partial first/last lines, no per-line PL310 operation, one
 * Cache Sync, one lock hold, no L1 or L2 line ever, and a dirty write-back line elsewhere is not touched. */
static void test_inner_nc_publish_partial_lines(void)
{
    const u32 base = BASE + 0x10000U;
    const u32 buf = base + 7U;
    const u32 len = 60000U - 11U;
    const u32 head = buf & ~(LINE - 1U);
    const u32 tail = (buf + len) & ~(LINE - 1U);
    const u32 other = BASE + 0x100U;
    u32 a;

    reset_model();
    inner_range(base, base + 0x20000U);
    cpu_store(other, 0x77U);                                      /* ordinary write-back memory, dirty in L1 */
    for (a = head; a < buf; a++) cpu_store(a, (uint8_t)(0x40U + a));
    for (a = buf; a < buf + len; a++) cpu_store(a, (uint8_t)(a * 7U));
    for (a = buf + len; a < tail + LINE; a++) cpu_store(a, (uint8_t)(0x90U + a));
    /* negative control: without the DSB nothing is in DDR (a publish that forgot it would leave this) */
    assert(ddr[buf - BASE] == 0U && ddr[buf + len - 1U - BASE] == 0U && pending_stores() > 0U);
    l2_maint_dcache_publish_nc_range((INTPTR)buf, len);
    for (a = head; a < buf; a++) assert(ddr[a - BASE] == (uint8_t)(0x40U + a));
    for (a = buf; a < buf + len; a++) assert(ddr[a - BASE] == (uint8_t)(a * 7U));
    for (a = buf + len; a < tail + LINE; a++) assert(ddr[a - BASE] == (uint8_t)(0x90U + a));
    assert(pending_stores() == 0U && dsb_calls == 1U && pending_at_last_sync == 0U);
    assert(pa_ops() == 0U && l2_debug_writes == 0U);
    assert(l2_syncs == 1U && lock_holds == 1U);
    assert(l2_ops_unlocked == 0U && irq_masked == 0U);
    assert(l2_valid_lines() == 1U);                               /* only the write-back line elsewhere, none of the window */
    assert(inner_lines_in_l1(head, tail + LINE) == 0U);
    assert(l1[index_of((INTPTR)other)].valid && l1[index_of((INTPTR)other)].dirty);   /* no handling of other memory */
    assert(ddr[other - BASE] == 0U);
    assert(ddr[tail + LINE - BASE] == 0U);
    l2_maint_dcache_publish_nc_range((INTPTR)buf, 0U);            /* empty: no DSB, no hold */
    assert(l2_syncs == 1U && lock_holds == 1U && dsb_calls == 1U);
}

/* The fence protocol is unchanged: the 2-byte clear takes the legacy flush path (which ends in a DSB, so the posted
 * clear is in DDR before the device can write the fence), the poll's invalidate stays harmless, and the device's
 * word is simply read from DDR (no stale line can exist). */
static void test_inner_nc_fence_protocol(void)
{
    const u32 cmd = BASE + 0x10000U;
    const u32 fence = (cmd + 63488U) & ~(LINE - 1U);
    u32 a;

    reset_model();
    inner_range(cmd, cmd + 0x20000U);
    for (a = cmd; a < cmd + 4096U; a++) cpu_store(a, (uint8_t)a);
    ddr[fence - BASE] = 0x11U;
    cpu_store(fence, 0U);
    assert(ddr[fence - BASE] == 0x11U && pending_stores() > 0U);   /* posted, not yet visible */
    l2_maint_dcache_flush_range((INTPTR)fence, 2U);                /* the fence clear, legacy path */
    assert(ddr[fence - BASE] == 0U);                               /* the DSB inside it completed the clear */
    assert(pending_stores() == 0U);                                /* a DSB completes every earlier store, ring included */
    ddr[fence - BASE] = 0xA5U;                                     /* HP writes the fence */
    assert(cpu_load(fence) == 0xA5U);                              /* no cache: no stale value */
    l2_maint_dcache_invalidate_range((INTPTR)fence, 2U);           /* unchanged invalidate path */
    assert(cpu_load(fence) == 0xA5U);
    l2_maint_dcache_publish_nc_range((INTPTR)cmd, 4096U);
    for (a = cmd; a < cmd + 4096U; a++) assert(ddr[a - BASE] == (uint8_t)a);
    assert(ddr[fence - BASE] == 0xA5U);                            /* the device's word is not overwritten */
    assert(pending_at_last_sync == 0U);
    assert(l2_valid_lines() == 0U && inner_lines_in_l1(cmd, cmd + 0x20000U) == 0U);
}

/* Random ring traffic: the DDR image the device reads is byte-identical to the legacy write-back flush path. */
static uint64_t inner_ring_run(int inner, unsigned seed, unsigned *pa)
{
    const u32 buffers = 8U, stride = 16U * 1024U, base = BASE + 0x8000U;
    uint64_t sum = 1469598103934665603ULL;
    unsigned s, ops = 0U;

    reset_model();
    if (inner) inner_range(base, base + buffers * stride);
    srand(seed);
    for (s = 0U; s < 160U; s++) {
        u32 b = s % buffers, start = base + b * stride;
        u32 off = (u32)(rand() % 64U), len = 512U + (u32)(rand() % 9000U), a, i;

        for (a = start + off; a < start + off + len; a++)
            cpu_store(a, (uint8_t)rand());
        if (inner) l2_maint_dcache_publish_nc_range((INTPTR)(start + off), len);
        else l2_maint_dcache_flush_range((INTPTR)(start + off), len);
        ops += pa_ops();
        l2_write_count = 0U; l2_clean_calls = 0U; l2_clean_inv_calls = 0U; l2_inv_calls = 0U;
        for (i = 0U; i < stride; i++) sum = (sum ^ ddr[start - BASE + i]) * 1099511628211ULL;
    }
    *pa = ops;
    return sum;
}

static void test_inner_nc_matches_legacy_ddr_image(void)
{
    unsigned seed;

    for (seed = 1U; seed <= 20U; seed++) {
        unsigned legacy_ops, inner_ops;
        uint64_t a = inner_ring_run(0, seed, &legacy_ops);
        uint64_t b = inner_ring_run(1, seed, &inner_ops);

        assert(a == b);
        assert(inner_ops == 0U && legacy_ops > 0U);
    }
}

static void test_inner_nc_multicore(void)
{
    int cpu;

    for (cpu = 0; cpu < 2; cpu++) {
        const u32 base = BASE + 0x4000U;
        u32 a;

        test_cpu = cpu;
        reset_model();
        inner_range(base, base + 0x20000U);
        for (a = base + 13U; a < base + 13U + 40000U; a++) cpu_store(a, (uint8_t)(a + cpu));
        l2_maint_dcache_publish_nc_range((INTPTR)(base + 13U), 40000U);
        for (a = base + 13U; a < base + 13U + 40000U; a++) assert(ddr[a - BASE] == (uint8_t)(a + cpu));
        assert(lock_holds == 1U && l2_syncs == 1U && l2_ops_unlocked == 0U && irq_masked == 0U);
        assert(max_bytes_per_hold == 0U && dsb_calls == 1U && pending_at_last_sync == 0U);
    }
    test_cpu = 1;
}

int main(void)
{
    test_cpu = 1;
    test_invalidate_batches_sync();
    test_invalidate_keeps_neighbours();
    test_invalidate_within_one_line();
    test_l2_invalidate_keeps_neighbours();
    test_present_clean_reaches_ddr();
    test_written_range_cleans_by_way();
    test_written_range_small_uses_lines();
    test_flush_reaches_ddr();
    test_nc_handoff_preserves_neighbours();
    test_whole_cache_flush();
    test_loader_code_visible();
    test_outer_nc_publish_partial_lines();
    test_outer_nc_fence_protocol();
    test_outer_nc_matches_legacy_ddr_image();
    test_outer_nc_multicore();
    test_inner_nc_publish_partial_lines();
    test_inner_nc_fence_protocol();
    test_inner_nc_matches_legacy_ddr_image();
    test_inner_nc_multicore();
    puts("l2 maintenance tests passed");
    return 0;
}
