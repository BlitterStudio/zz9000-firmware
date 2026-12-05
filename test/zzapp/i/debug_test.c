/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include <aar/debug.h>

#include "host_card_pool.h"
#include "xil_cache.h"
#include "zzapp_debug.h"
#include "zzapp_state.h"
#include "zzapp_xport.h"

#define VA ZZAPP_AS_WINDOW_BASE
#define PAGE 4096U

struct xil_cache_mock_state g_xil_cache_mock;
int smp_cpu_id(void) { return 1; }
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t state) { (void)state; }
void smp_raw_spin_lock(volatile uint32_t *word) { assert(!*word); *word = 1U; }
int smp_raw_spin_try_lock(volatile uint32_t *word)
{
    if (*word)
        return 0;
    *word = 1U;
    return 1;
}
void smp_raw_spin_unlock(volatile uint32_t *word) { *word = 0U; }
uint64_t zzapp_kernel_now_us(void) { return 1000U; }

static zzapp_kernel_t kernel;
static uint32_t bsp[4096];
static _Alignas(PAGE) uint8_t pages[4][PAGE];
static unsigned acquisitions;

static int pair_alloc(void *ctx, uint32_t size, uint32_t align, uint32_t lo,
                      uint32_t hi, void **ptr, uint32_t *card)
{
    static uint32_t next = 0x08200000U;

    (void)ctx;
    (void)lo;
    (void)hi;
    *card = next;
    next += size;
    *ptr = aligned_alloc(align, size);
    return *ptr ? 0 : -1;
}

static int pair_release(void *ctx, void *ptr, uint32_t card)
{
    (void)ctx;
    (void)card;
    free(ptr);
    return 0;
}

static void acquire(void) { acquisitions++; }

static void setup(void)
{
    const zzapp_xport_env_t env = { .alloc = pair_alloc,
        .release = pair_release, .acquire = acquire };
    zzapp_rec_layout_t layout;
    uint32_t arena;
    unsigned i;

    host_card_pool_reset(128U << 20);
    zzapp_rec_layout_for(8U, 78U << 20, &layout);
    arena = card_pool_alloc_aligned(&card_pool, layout.bytes,
                                    ZZAPP_REC_ARENA_ALIGN,
                                    CARD_POOL_OWNER(CARD_POOL_CLASS_APP_ARENA, 0));
    assert(arena != 0U);
    assert(zzapp_rec_arena_init((void *)(uintptr_t)arena, &layout) == 0);
    for (i = 0U; i < 0x400U; i++)
        bsp[i] = (i << 20) | 0x15de6U;
    zzapp_as_init(bsp);
    zzapp_xport_init(&env);
    assert(zzapp_kernel_init(&kernel, zzapp_rec_by_pid(0), ZZAPP_REC_RECORD_BYTES,
                             layout.apps) == 0);
}

static zzapp_rec_t *claim(void)
{
    zzapp_rec_t *rec;
    uint32_t handle;

    assert(zzapp_rec_admit(&handle, &rec) == AAR_REASON_NONE);
    assert(zzapp_xport_admit(rec) == AAR_REASON_NONE);
    assert(zzapp_rec_set_state(rec, ZZAPP_REC_LIVE) == 0);
    assert(zzapp_as_create(&rec->proc.as, rec->hdr.pid) == 0);
    return rec;
}

static void prepare(zzapp_rec_t *rec, uint32_t entry)
{
    assert(zzapp_kernel_prepare_app(&kernel, rec->hdr.pid, entry, 0xaabbccddU,
                                    2U, VA + PAGE, VA + 16 * PAGE) == 0);
    assert(zzapp_kernel_start_app(&kernel, rec->hdr.pid) == 0);
    rec->coh.running = 1U;
    rec->host.state = ZZAPP_ST_RUNNING;
}

static uint32_t word(zzapp_rec_t *rec, unsigned off)
{
    return zzapp_xport_cb_get(rec, off);
}

static void post(zzapp_rec_t *rec, uint32_t seq, uint32_t op,
                 uint32_t address, uint32_t arg)
{
    zzapp_xport_cb_put(rec, AAR_CB_DBG_OP, op);
    zzapp_xport_cb_put(rec, AAR_CB_DBG_ADDRESS, address);
    zzapp_xport_cb_put(rec, AAR_CB_DBG_ARG, arg);
    zzapp_xport_cb_put(rec, AAR_CB_DBG_COMMAND, seq);
}

static void cmd(zzapp_rec_t *rec, uint32_t seq, uint32_t op,
                uint32_t address, uint32_t arg, int result, uint32_t bytes)
{
    unsigned before = acquisitions;

    post(rec, seq, op, address, arg);
    zzapp_debug_poll(rec, &kernel, 500U);
    assert(acquisitions == before + 1U);
    assert(word(rec, AAR_CB_DBG_REPLY) == seq);
    assert((int32_t)word(rec, AAR_CB_DBG_RESULT) == result);
    assert(word(rec, AAR_CB_DBG_BYTES) == bytes);
}

static const uint8_t *data(zzapp_rec_t *rec)
{
    zzapp_xport_buf_t pair;

    assert(zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_PAIR, &pair));
    return (const uint8_t *)pair.ptr + AAR_CB_DBG_DATA;
}

static uint32_t le(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int main(void)
{
    zzapp_rec_t *app, *peer;
    zzapp_arm_frame_t frame = { 0 };
    const uint8_t *out;
    uint32_t id, other;
    unsigned i;

    setup();
    app = claim();
    peer = claim();
    id = app->hdr.pid;
    other = peer->hdr.pid;
    app->host.state = ZZAPP_ST_LOADING;
    app->host.image_loaded = 1;
    assert(word(app, AAR_CB_DBG_VERSION) == AAR_DBG_VERSION_A32);
    cmd(app, 1U, AAR_DBG_READ_REGS, 0, 0, AAR_E_BUSY, 0);
    cmd(app, 2U, AAR_DBG_HALT, 0, 0, AAR_OK, 0);
    assert(word(app, AAR_CB_DBG_STOP) == 0U);
    prepare(app, VA + 0x100U);
    prepare(peer, VA + 0x200U);
    zzapp_debug_poll(app, &kernel, 500U);
    assert(word(app, AAR_CB_DBG_STOP) == 2U);
    assert(zzapp_kernel_schedule(&kernel, 0U) == (int)other);
    assert(word(peer, AAR_CB_DBG_STOP) == 0U);
    cmd(app, 3U, AAR_DBG_READ_REGS, 0, 0, AAR_OK, 328);
    out = data(app);
    assert(le(out + 0) == 0xaabbccddU);
    assert(le(out + 4) == 2U);
    assert(le(out + 52) == VA + 16 * PAGE);
    assert(le(out + 60) == VA + 0x100U);
    assert(le(out + 64) == ZZAPP_KERNEL_APP_CPSR);
    post(app, 3U, AAR_DBG_CONTINUE, 0, 0);
    zzapp_debug_poll(app, &kernel, 500U);
    assert(word(app, AAR_CB_DBG_STOP) == 2U);
    assert(word(app, AAR_CB_DBG_BYTES) == 328U);

    /* Adjacent VAs resolve to nonadjacent backing pages, and an address
     * mapped only in the peer must stay inaccessible. */
    for (i = 0U; i < PAGE; i++) {
        pages[0][i] = 0x42U;
        pages[2][i] = 0x9bU;
    }
    assert(zzapp_as_map_image(&app->proc.as, VA, (uintptr_t)pages[0], PAGE,
                              ZZAPP_AS_IMAGE_RX) == 0);
    assert(zzapp_as_map_image(&app->proc.as, VA + PAGE, (uintptr_t)pages[2], PAGE,
                              ZZAPP_AS_IMAGE_RW) == 0);
    assert(zzapp_as_map_image(&peer->proc.as, VA + 2 * PAGE, (uintptr_t)pages[3],
                              PAGE, ZZAPP_AS_IMAGE_RW) == 0);
    cmd(app, 4U, AAR_DBG_READ_MEM, VA + PAGE - 1, 512, AAR_OK, 512);
    assert(out[0] == 0x42U);
    for (i = 1U; i < 512U; i++)
        assert(out[i] == 0x9bU);
    cmd(app, 5U, AAR_DBG_READ_MEM, VA + 2 * PAGE - 1, 2, AAR_E_FAULT, 0);
    assert(out[0] == 0x42U);
    cmd(app, 6U, AAR_DBG_READ_MEM, VA + 2 * PAGE, 1, AAR_E_FAULT, 0);
    cmd(app, 7U, AAR_DBG_READ_MEM, (uintptr_t)pages[0], 1, AAR_E_FAULT, 0);
    cmd(app, 8U, AAR_DBG_READ_MEM, UINT32_MAX, 2, AAR_E_FAULT, 0);
    cmd(app, 9U, AAR_DBG_READ_MEM, VA, 513, AAR_E_INVAL, 0);
    cmd(app, 10U, AAR_DBG_STEP, 0, 0, AAR_E_NOSYS, 0);
    cmd(app, 11U, AAR_DBG_BREAK_ADD, VA, 4, AAR_E_NOSYS, 0);
    cmd(app, 12U, AAR_DBG_BREAK_REMOVE, VA, 4, AAR_E_NOSYS, 0);
    assert(word(app, AAR_CB_DBG_STOP) == 2U);
    cmd(app, 13U, AAR_DBG_CONTINUE, 0, 0, AAR_OK, 0);
    assert(word(app, AAR_CB_DBG_STOP) == 0U && app->coh.progress == 500U);

    /* A pending interrupt can see SYS first. The next genuine user frame
     * supplies the PC adjusted by the IRQ return offset. */
    zzapp_kernel_set_current_thread((int)id);
    cmd(app, 14U, AAR_DBG_HALT, 0, 0, AAR_OK, 0);
    frame.spsr = 0x1fU;
    frame.exception_lr = 0x1234U;
    (void)zzapp_kernel_switch_frame(&kernel, &frame, ZZAPP_KERNEL_DISPATCH_INTERRUPT, 4U);
    assert(word(app, AAR_CB_DBG_STOP) == 0U && !app->thread.debug_paused);
    zzapp_kernel_set_current_thread((int)id);
    frame.spsr = 0xa0000030U; /* Thumb user mode and flag bits */
    frame.exception_lr = VA + 0x248U;
    frame.user_lr = VA + 0x599U;
    frame.vfp[0] = 0x11223344U;
    frame.vfp[32] = 0x55667788U;
    frame.vfp[63] = 0x99aabbccU;
    frame.fpscr = 0x12345678U;
    (void)zzapp_kernel_switch_frame(&kernel, &frame, ZZAPP_KERNEL_DISPATCH_INTERRUPT, 4U);
    zzapp_kernel_set_current_thread(ZZAPP_KERNEL_SYSTEM);
    cmd(app, 15U, AAR_DBG_READ_REGS, 0, 0, AAR_OK, 328);
    assert(word(app, AAR_CB_DBG_STOP) == 2U);
    assert(le(out + 56) == VA + 0x599U);
    assert(le(out + 60) == VA + 0x244U);
    assert(le(out + 64) == 0xa0000030U);
    assert(le(out + 68) == 0x55667788U);
    assert(le(out + 68 + 31 * 4) == 0x99aabbccU);
    assert(le(out + 68 + 32 * 4) == 0x11223344U);
    assert(le(out + 324) == 0x12345678U);
    cmd(app, 16U, AAR_DBG_DETACH, 0, 0, AAR_OK, 0);

    /* The vector, replaced here by an input frame, records user state
     * independently of the wait's saved SYS continuation. Waking registers
     * a lock waiter but must not run or hand off the lock to a held app. */
    zzapp_kernel_set_current_thread((int)id);
    assert(zzapp_kernel_api_lock(&kernel, id) == 0);
    assert(zzapp_kernel_api_sleep(&kernel, id, 1000000U) == 0);
    app->thread.context.debug_svc = (zzapp_arm_frame_t){ .spsr = 0x30U,
        .exception_lr = VA + 0x302U, .r = { 0x89abcdefU } };
    frame.spsr = 0x1fU;
    frame.exception_lr = 0x3458U;
    (void)zzapp_kernel_switch_frame(&kernel, &frame, ZZAPP_KERNEL_DISPATCH_VOLUNTARY, 0U);
    zzapp_kernel_set_current_thread(ZZAPP_KERNEL_SYSTEM);
    cmd(app, 17U, AAR_DBG_HALT, 0, 0, AAR_OK, 0);
    assert(word(app, AAR_CB_DBG_STOP) == 2U);
    assert(app->thread.state == ZZAPP_THREAD_SLEEPING);
    assert(zzapp_kernel_wake(&kernel, id, ZZAPP_WAKE_READY) == 0);
    assert(zzapp_kernel_schedule(&kernel, 0U) == (int)other);
    cmd(app, 18U, AAR_DBG_READ_REGS, 0, 0, AAR_OK, 328);
    assert(le(out) == 0x89abcdefU);
    assert(le(out + 60) == VA + 0x302U);
    cmd(app, 19U, AAR_DBG_CONTINUE, 0, 0, AAR_OK, 0);
    assert(zzapp_kernel_schedule(&kernel, 0U) == (int)id);
    (void)zzapp_kernel_switch_frame(&kernel, &frame, ZZAPP_KERNEL_DISPATCH_VOLUNTARY, 0U);
    assert(frame.spsr == 0x1fU && frame.exception_lr == 0x3458U);
    assert(app->thread.wake_reason == ZZAPP_WAKE_READY);

    /* Stop discards the hold even when there is no debugger left to detach.
     * A stale shell cannot execute a posted command. */
    assert(zzapp_kernel_api_lock(&kernel, id) == 0);
    assert(zzapp_kernel_api_unlock(&kernel, id) == 0);
    zzapp_kernel_set_current_thread(ZZAPP_KERNEL_SYSTEM);
    app->thread.context.frame.spsr = 0x10U;
    cmd(app, 20U, AAR_DBG_HALT, 0, 0, AAR_OK, 0);
    app->host.stop_requested = 1U;
    zzapp_debug_clear(app, &kernel, 600U);
    app->host.stop_requested = 0U;
    assert(word(app, AAR_CB_DBG_STOP) == 0U);
    zzapp_kernel_stop_app(&kernel, id);
    assert(zzapp_rec_set_state(app, ZZAPP_REC_RETIRING) == 0);
    post(app, 21U, AAR_DBG_HALT, 0, 0);
    zzapp_debug_poll(app, &kernel, 700U);
    assert(word(app, AAR_CB_DBG_REPLY) == 20U);
    assert(word(app, AAR_CB_DBG_STOP) == 0U);
    assert(zzapp_xport_release(app) == AAR_OK);
    assert(zzapp_xport_release(peer) == AAR_OK);
    puts("debug_test: ok");
    return 0;
}
