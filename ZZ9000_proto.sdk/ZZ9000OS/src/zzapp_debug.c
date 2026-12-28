/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <aar/debug.h>

#include "sdk_smp_lock.h"
#include "zzapp_debug.h"
#include "zzapp_state.h"
#include "zzapp_step_a32.h"
#include "zzapp_xport.h"

#define ZZAPP_DEBUG_SIGNAL_INT 2U
#define ZZAPP_DEBUG_SIGNAL_TRAP 5U
#define PAGE_BYTES 4096U

_Static_assert(AAR_DBG_DATA_MAX <= PAGE_BYTES, "debug read spans at most two pages");
_Static_assert(AAR_DBG_A32_REG_BYTES == sizeof(zzapp_arm_frame_t),
               "debug register payload size");

/* Cortex-A9 TRM, chapter 10; ARMv7-A ARM, debug register reference.
 * The application CPU has Extended CP14. Never unlock external debug,
 * change authentication, request halting debug, or touch the other CPU's
 * bank. The host fixture substitutes just the CP14/IFSR registers. */
#if defined(ZZAPP_DEBUG_CP14_TEST)
uint32_t zzapp_test_cp14_read(unsigned n, unsigned m, unsigned op);
void zzapp_test_cp14_write(unsigned n, unsigned m, unsigned op, uint32_t val);
uint32_t zzapp_test_ifsr(void);
#define DBG_READ(n, m, op) zzapp_test_cp14_read(n, m, op)
#define DBG_WRITE(n, m, op, v) zzapp_test_cp14_write(n, m, op, v)
#elif defined(ZZAPP_HOST_TEST)
#define DBG_READ(n, m, op) 0U
#define DBG_WRITE(n, m, op, v) ((void)(v))
#else
#include "xil_cache.h"
#define DBG_READ(n, m, op) ({ uint32_t val; \
    __asm__ volatile("mrc p14, 0, %0, c" #n ", c" #m ", " #op \
                     : "=r"(val) :: "memory"); val; })
#define DBG_WRITE(n, m, op, v) \
    __asm__ volatile("mcr p14, 0, %0, c" #n ", c" #m ", " #op \
                     :: "r"((uint32_t)(v)) : "memory")
#endif

#define DBG_DSCR_MODE_BITS  ((1U << 15) | (1U << 14))
#define DBG_DSCR_MONITOR    (1U << 15)
#define DBG_DSCR_NS         (1U << 18)
#define DBG_DSCR_BUSY       (DBG_DSCR_MODE_BITS | (1U << 19) | \
                             (1U << 13) | (1U << 11) | (1U << 10))
#define DBG_DSCR_MOE_MASK   (0xfU << 2)
#define DBG_DSCR_MOE_BREAK  (1U << 2)
#define DBG_CLAIM_SELF      (1U << 1)
#define DBG_BCR_MATCH       ((0xfU << 5) | (2U << 1) | 1U)
#define DBG_BCR_MISMATCH    (DBG_BCR_MATCH | (4U << 20))
#define DBG_IFSR_STATUS     0x40fU /* short-descriptor FS[4] and FS[3:0] */
#define DBG_IFSR_DEBUG      0x002U

static unsigned monitor_users;
static uint32_t monitor_caps;
static const zzapp_rec_t *armed;
/* A CPU-only reset need not reset CP14. Persist intent before claiming the
 * bank, because a hard reset can lose dirty core-1 cache lines. */
static _Alignas(32) uint32_t monitor_owned;

static void debug_isb(void)
{
#ifndef ZZAPP_HOST_TEST
    __asm__ volatile("isb" ::: "memory");
#endif
}

static void journal_monitor(uint32_t owned)
{
    monitor_owned = owned;
#ifndef ZZAPP_HOST_TEST
    Xil_DCacheFlushRange((INTPTR)&monitor_owned, sizeof(monitor_owned));
#endif
}

static uint32_t read_bp(unsigned i, int control_reg)
{
#define BP_READ(n) case n: return control_reg ? DBG_READ(0, n, 5) : DBG_READ(0, n, 4)
    switch (i) {
    BP_READ(0); BP_READ(1); BP_READ(2); BP_READ(3); BP_READ(4); BP_READ(5);
    default: __builtin_unreachable();
    }
#undef BP_READ
}

static void write_bp(unsigned i, int control_reg, uint32_t val)
{
#define BP_WRITE(n) case n: \
        if (control_reg) { DBG_WRITE(0, n, 5, val); } \
        else { DBG_WRITE(0, n, 4, val); } \
        break
    switch (i) {
    BP_WRITE(0); BP_WRITE(1); BP_WRITE(2); BP_WRITE(3); BP_WRITE(4); BP_WRITE(5);
    default: __builtin_unreachable();
    }
#undef BP_WRITE
}

static void monitor_release(void)
{
    uint32_t claims;
    unsigned i;

    armed = NULL;
    monitor_caps = 0U;
    if (!monitor_owned)
        return;
    claims = DBG_READ(7, 9, 6);
    if (claims & DBG_CLAIM_SELF) {
        for (i = 0U; i <= ZZAPP_DEBUG_BREAK_MAX; i++) {
            write_bp(i, 1, 0U);
            write_bp(i, 0, 0U);
        }
        debug_isb();
        if (claims == DBG_CLAIM_SELF) {
            uint32_t dscr = DBG_READ(0, 2, 2);

            if ((dscr & DBG_DSCR_MODE_BITS) == DBG_DSCR_MONITOR)
                DBG_WRITE(0, 2, 2, dscr & ~DBG_DSCR_MONITOR);
        }
        DBG_WRITE(7, 9, 6, DBG_CLAIM_SELF);
        debug_isb();
    }
    journal_monitor(0U);
}

void zzapp_debug_core1_reset(void)
{
    monitor_release();
    monitor_users = 0U;
}

/* Check that CP14 accepts both words without enabling the comparator. */
static int probe_comparator(unsigned slot, uint32_t config)
{
    int ok;

    config &= ~1U;
    write_bp(slot, 0, ZZAPP_AS_WINDOW_BASE);
    write_bp(slot, 1, config);
    debug_isb();
    ok = read_bp(slot, 0) == ZZAPP_AS_WINDOW_BASE &&
         read_bp(slot, 1) == config;
    write_bp(slot, 1, 0U);
    write_bp(slot, 0, 0U);
    debug_isb();
    return ok;
}

static int monitor_acquire(void)
{
    uint32_t didr, dscr, auth;
    unsigned i;

    if (monitor_users)
        return 1;
    didr = DBG_READ(0, 0, 0);
    /* ARMv7.0 Extended CP14 (3) or ARMv7.1 (5), with the A9 bank size. */
    if ((didr & 0xff000000U) != 0x35000000U ||
        ((didr & 0x000f0000U) != 0x00030000U &&
         (didr & 0x000f0000U) != 0x00050000U))
        return 0;
    dscr = DBG_READ(0, 1, 0);
    auth = DBG_READ(7, 14, 6);
    if (!(auth & ((dscr & DBG_DSCR_NS) ? 1U : 1U << 4)) ||
        (dscr & DBG_DSCR_BUSY) || DBG_READ(7, 9, 6) ||
        !(DBG_READ(7, 8, 6) & DBG_CLAIM_SELF) || DBG_READ(0, 7, 0))
        return 0;
    /* A9 can reset with nonzero BVR and BCR contents in disabled slots. */
    for (i = 0U; i <= ZZAPP_DEBUG_BREAK_MAX; i++)
        if (read_bp(i, 1) & 1U)
            return 0;
    if ((DBG_READ(0, 0, 7) | DBG_READ(0, 1, 7) |
         DBG_READ(0, 2, 7) | DBG_READ(0, 3, 7)) & 1U)
        return 0;

    journal_monitor(1U);
    DBG_WRITE(7, 8, 6, DBG_CLAIM_SELF);
    debug_isb();
    if (DBG_READ(7, 9, 6) != DBG_CLAIM_SELF) {
        DBG_WRITE(7, 9, 6, DBG_CLAIM_SELF);
        debug_isb();
        journal_monitor(0U);
        return 0;
    }
    dscr = DBG_READ(0, 2, 2);
    DBG_WRITE(0, 2, 2, dscr | DBG_DSCR_MONITOR);
    debug_isb();
    if ((DBG_READ(0, 1, 0) & DBG_DSCR_MODE_BITS) != DBG_DSCR_MONITOR) {
        monitor_release();
        return 0;
    }
    if (!probe_comparator(0U, DBG_BCR_MATCH)) {
        monitor_release();
        return 0;
    }
    monitor_caps = AAR_DBG_CAP_BREAK;
    if (probe_comparator(ZZAPP_DEBUG_BREAK_MAX, DBG_BCR_MISMATCH))
        monitor_caps |= AAR_DBG_CAP_STEP;
    return 1;
}

static void program_breakpoints(const zzapp_rec_t *next)
{
    unsigned i;

    if (armed == next)
        return;
    if (armed) {
        for (i = 0U; i < armed->debug_break_count; i++)
            write_bp(i, 1, 0U);
        if (armed->claim.debug_step_pc)
            write_bp(ZZAPP_DEBUG_BREAK_MAX, 1, 0U);
        debug_isb();
    }
    if (next) {
        for (i = 0U; i < next->debug_break_count; i++) {
            uint32_t pc = next->claim.debug_break_pc[i];

            if (pc != next->claim.debug_step_pc) {
                write_bp(i, 0, pc);
                write_bp(i, 1, DBG_BCR_MATCH);
            }
        }
        if (next->claim.debug_step_pc) {
            write_bp(ZZAPP_DEBUG_BREAK_MAX, 0, next->claim.debug_step_pc);
            write_bp(ZZAPP_DEBUG_BREAK_MAX, 1, DBG_BCR_MISMATCH);
        }
        debug_isb();
    }
    armed = next;
}

zzapp_arm_frame_t *zzapp_debug_switch_frame(zzapp_kernel_t *kernel,
    zzapp_arm_frame_t *frame, zzapp_kernel_dispatch_t source, uint32_t adjust)
{
    frame = zzapp_kernel_switch_frame(kernel, frame, source, adjust);
    if (monitor_users) {
        int pid = zzapp_kernel_current_thread();
        const zzapp_rec_t *next = pid >= 0 ? zzapp_rec_by_pid((uint32_t)pid) : NULL;

        /* A selected SYS continuation can return directly to its app. The
         * comparator itself excludes privileged instructions on that path. */
        program_breakpoints(next && (next->debug_break_count || next->claim.debug_step_pc) &&
            !__atomic_load_n(&next->host.stop_requested, __ATOMIC_ACQUIRE)
            ? next : NULL);
    }
    return frame;
}

static uint32_t read_ifsr(void)
{
#if defined(ZZAPP_DEBUG_CP14_TEST)
    return zzapp_test_ifsr();
#elif defined(ZZAPP_HOST_TEST)
    return 0U;
#else
    uint32_t ifsr;
    __asm__ volatile("mrc p15, 0, %0, c5, c0, 1" : "=r"(ifsr));
    return ifsr;
#endif
}

zzapp_arm_frame_t *zzapp_debug_prefetch(zzapp_kernel_t *kernel,
    zzapp_arm_frame_t *frame)
{
    zzapp_rec_t *rec;
    unsigned i;
    uint32_t pc;
    int pid = zzapp_kernel_current_thread();

    if (!armed || pid != (int)armed->hdr.pid ||
        (frame->spsr & 0x3fU) != ZZAPP_KERNEL_APP_CPSR ||
        (read_ifsr() & DBG_IFSR_STATUS) != DBG_IFSR_DEBUG ||
        (DBG_READ(0, 1, 0) & DBG_DSCR_MOE_MASK) != DBG_DSCR_MOE_BREAK)
        return NULL;
    pc = frame->exception_lr - 4U;
    for (i = 0U; i < armed->debug_break_count; i++)
        if (armed->claim.debug_break_pc[i] == pc &&
            armed->claim.debug_step_pc != pc)
            break;
    if ((i == armed->debug_break_count &&
         (!armed->claim.debug_step_pc || armed->claim.debug_step_pc == pc)) ||
        !zzapp_kernel_debug_hold(kernel, (uint32_t)pid))
        return NULL;
    rec = zzapp_rec_by_pid((uint32_t)pid);
    rec->debug_pending_stop = ZZAPP_DEBUG_SIGNAL_TRAP;
    return zzapp_debug_switch_frame(kernel, frame,
        ZZAPP_KERNEL_DISPATCH_INTERRUPT, 4U);
}

static volatile uint8_t *control(const zzapp_rec_t *rec)
{
    zzapp_xport_buf_t pair;

    return zzapp_xport_live(rec) &&
           zzapp_xport_block_get(rec, ZZAPP_XPORT_BLOCK_PAIR, &pair) ?
           pair.ptr : NULL;
}

static void publish(volatile uint8_t *word, uint32_t value)
{
    aar_barrier_run(zzapp_xport_env()->release_barrier);
    __atomic_store_n((volatile uint32_t *)word, __builtin_bswap32(value),
                     __ATOMIC_RELEASE);
}

static void set_stop(zzapp_rec_t *rec, volatile uint8_t *cb, uint8_t signal)
{
    if (rec->debug_stop == signal)
        return;
    rec->debug_stop = signal;
    if (cb) {
        publish(cb + AAR_CB_DBG_STOP, signal);
        zzapp_xport_event_post(rec);
    }
}

/* A parked app still owns its SVC continuation. Its user snapshot is the
 * state at the call instruction, not the SYS state of that continuation. */
static const zzapp_arm_frame_t *user_frame(const zzapp_rec_t *rec)
{
    const zzapp_thread_t *thread = &rec->thread;
    const zzapp_arm_frame_t *frame = &thread->context.frame;
    if ((frame->spsr & 0x1fU) == ZZAPP_KERNEL_APP_CPSR)
        return frame;
    if ((frame->spsr & 0x1fU) == 0x1fU &&
        (thread->debug_paused || thread->state == ZZAPP_THREAD_SLEEPING ||
         thread->state == ZZAPP_THREAD_BLOCKED) &&
        (thread->context.debug_svc.spsr & 0x1fU) == ZZAPP_KERNEL_APP_CPSR)
        return &thread->context.debug_svc;
    return NULL;
}

static volatile uint8_t *put_le32(volatile uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
    dst[2] = (uint8_t)(value >> 16);
    dst[3] = (uint8_t)(value >> 24);
    return dst + 4;
}

static void write_regs(volatile uint8_t *dst, const zzapp_arm_frame_t *frame)
{
    unsigned i;

    for (i = 0U; i < 13U; i++)
        dst = put_le32(dst, frame->r[i]);
    dst = put_le32(dst, frame->user_sp);
    dst = put_le32(dst, frame->user_lr);
    dst = put_le32(dst, frame->exception_lr);
    dst = put_le32(dst, frame->spsr);
    /* The vector spills d16-d31 first; GDB wants d0-d31. */
    for (i = 0U; i < 64U; i++)
        dst = put_le32(dst, frame->vfp[i ^ 32U]);
    put_le32(dst, frame->fpscr);
}

static void copy_bytes(volatile uint8_t *dst, uint32_t phys, uint32_t bytes)
{
    const uint8_t *src = (const uint8_t *)(uintptr_t)phys;
    uint32_t i;

    for (i = 0U; i < bytes; i++)
        dst[i] = src[i];
}

static int read_mem(const zzapp_as_t *as, volatile uint8_t *dst,
                    uint32_t address, uint32_t bytes)
{
    uint32_t first = PAGE_BYTES - (address & (PAGE_BYTES - 1U));
    uint32_t phys, next;

    if (bytes > AAR_DBG_DATA_MAX)
        return AAR_E_INVAL;
    if (bytes == 0U)
        return AAR_OK;
    if (bytes - 1U > UINT32_MAX - address ||
        !zzapp_as_user_phys(as, address, &phys))
        return AAR_E_FAULT;
    if (bytes <= first) {
        copy_bytes(dst, phys, bytes);
        return AAR_OK;
    }
    if (!zzapp_as_user_phys(as, address + first, &next))
        return AAR_E_FAULT;
    copy_bytes(dst, phys, first);
    copy_bytes(dst + first, next, bytes - first);
    return AAR_OK;
}

/* The user window maps card memory, not SoC registers. A single aligned
 * load samples a word shared with another bus master without tearing. */
static int step_word(void *ctx, uint32_t address, uint32_t *out)
{
    uint32_t phys;

    if ((address & 3U) || !zzapp_as_user_phys(ctx, address, &phys))
        return 0;
    *out = __atomic_load_n((const uint32_t *)(uintptr_t)phys, __ATOMIC_RELAXED);
    return 1;
}

static void drop_monitor(zzapp_rec_t *rec, volatile uint8_t *cb)
{
    int local = smp_cpu_id() == 1;

    if (local && armed == rec)
        program_breakpoints(NULL);
    rec->debug_break_count = 0U;
    rec->claim.debug_step_pc = 0U;
    if (!rec->debug_monitor)
        return;
    rec->debug_monitor = 0U;
    if (cb)
        publish(cb + AAR_CB_DBG_CAPS, 0U);
    /* Core 0 also retires records with core 1 held in reset. CP14 is local;
     * the restarted core clears its debug bank before running any app. */
    if (local && --monitor_users == 0U)
        monitor_release();
}

static int change_breakpoint(zzapp_rec_t *rec, uint32_t op,
                             uint32_t pc, uint32_t kind)
{
    unsigned i;

    if (!rec->debug_monitor)
        return AAR_E_NOSYS;
    if (!rec->thread.debug_paused)
        return AAR_E_BUSY;
    if (kind != 4U || (pc & 3U) != 0U)
        return AAR_E_INVAL;
    for (i = 0; i < rec->debug_break_count; i++)
        if (rec->claim.debug_break_pc[i] == pc)
            break;
    if (op == AAR_DBG_BREAK_REMOVE) {
        if (i < rec->debug_break_count)
            rec->claim.debug_break_pc[i] =
                rec->claim.debug_break_pc[--rec->debug_break_count];
    } else if (i == rec->debug_break_count) {
        /* Remove remains valid after an executable mapping is gone. */
        if (!zzapp_as_user_executable(&rec->proc.as, pc))
            return AAR_E_FAULT;
        if (i == ZZAPP_DEBUG_BREAK_MAX)
            return AAR_E_NOMEM;
        rec->claim.debug_break_pc[rec->debug_break_count++] = pc;
    }
    return AAR_OK;
}

static void resume(zzapp_rec_t *rec, zzapp_kernel_t *kernel,
                   volatile uint8_t *cb, uint64_t now)
{
    if (rec->thread.debug_paused) {
        /* The first timer tick after resume cannot inherit the pause's age. */
        rec->coh.progress = now;
        rec->host.api_entered = now;
    }
    rec->debug_pending_stop = 0U;
    set_stop(rec, cb, 0U);
    zzapp_kernel_debug_resume(kernel, rec->hdr.pid);
}

static int step(zzapp_rec_t *rec, zzapp_kernel_t *kernel,
                volatile uint8_t *cb, uint64_t now)
{
    const zzapp_arm_frame_t *user = user_frame(rec);
    uint32_t pc, insn;
    int emulated;

    if (!rec->debug_monitor || !(monitor_caps & AAR_DBG_CAP_STEP))
        return AAR_E_NOSYS;
    if (!rec->thread.debug_paused)
        return AAR_E_BUSY;
    if (!user || (user->spsr & 0x0100003fU) != ZZAPP_KERNEL_APP_CPSR)
        return AAR_E_INVAL;
    pc = user->exception_lr;
    /* A saved SYS continuation still owes the SVC's result. Let it return
     * to the next user instruction rather than replaying the call. */
    if (user == &rec->thread.context.frame &&
        zzapp_as_user_executable(&rec->proc.as, pc) &&
        step_word(&rec->proc.as, pc, &insn)) {
        /* BXJ acts as BX when Jazelle is disabled. A Jazelle-enabled
         * thread is outside the A32 debugger's supported execution state. */
        if ((insn & 0x0ffffff0U) == 0x012fff20U) {
#ifndef ZZAPP_HOST_TEST
            uint32_t jmcr;
            __asm__ volatile("mrc p14, 7, %0, c2, c0, 0" : "=r"(jmcr));
            if (jmcr & 1U)
                return AAR_E_NOSYS;
#endif
            insn ^= 0x30U;
        }
        emulated = zzapp_step_a32(insn, &rec->thread.context.frame,
                                 step_word, &rec->proc.as);
        if (emulated < 0)
            return AAR_E_INVAL;
        if (emulated > 0) {
            set_stop(rec, cb, ZZAPP_DEBUG_SIGNAL_TRAP);
            return AAR_OK;
        }
    }
    rec->claim.debug_step_pc = pc;
    resume(rec, kernel, cb, now);
    return AAR_OK;
}

void zzapp_debug_clear(zzapp_rec_t *rec, zzapp_kernel_t *kernel, uint64_t now)
{
    volatile uint8_t *cb;
    uint32_t irq;

    if (!rec->thread.debug_halt && !rec->thread.debug_paused &&
        !rec->debug_stop && !rec->debug_monitor)
        return;
    irq = smp_local_irq_save();
    cb = control(rec);
    drop_monitor(rec, cb);
    resume(rec, kernel, cb, now);
    smp_local_irq_restore(irq);
}

static void try_hold(zzapp_rec_t *rec, zzapp_kernel_t *kernel,
                     volatile uint8_t *cb)
{
    uint32_t pid = rec->hdr.pid;

    if (rec->coh.running && rec->thread.debug_halt &&
        zzapp_kernel_current_thread() != (int)pid && user_frame(rec))
        (void)zzapp_kernel_debug_hold(kernel, pid);
    /* A switch has already saved and normalized its outgoing user frame. */
    if (rec->thread.debug_paused && !rec->debug_stop) {
        uint8_t signal = rec->debug_pending_stop;
        rec->claim.debug_step_pc = 0U;

        if (!signal) {
            signal = ZZAPP_DEBUG_SIGNAL_INT;
            if (!rec->debug_monitor && monitor_acquire()) {
                monitor_users++;
                rec->debug_monitor = 1U;
                publish(cb + AAR_CB_DBG_CAPS, monitor_caps);
            }
        }
        set_stop(rec, cb, signal);
    }
}

void zzapp_debug_poll(zzapp_rec_t *rec, zzapp_kernel_t *kernel, uint64_t now)
{
    volatile uint8_t *cb;
    uint32_t seq, op, bytes = 0U;
    uint32_t irq;
    int result;

    if (zzapp_rec_state(rec->hdr.pid) != ZZAPP_REC_LIVE ||
        rec->coh.reset_request ||
        __atomic_load_n(&rec->host.stop_requested, __ATOMIC_ACQUIRE))
        return;
    if (!rec->coh.running &&
        !(rec->host.state == ZZAPP_ST_LOADING && rec->host.image_loaded))
        return;
    cb = control(rec);
    if (!cb)
        return;

    seq = aar_get_be32(cb + AAR_CB_DBG_COMMAND);
    if ((!seq || seq == rec->debug_reply) && !rec->thread.debug_halt &&
        (!rec->thread.debug_paused || rec->debug_stop))
        return;
    irq = smp_local_irq_save();
    try_hold(rec, kernel, cb);
    if (!seq || seq == rec->debug_reply)
        goto done;
    aar_barrier_run(zzapp_xport_env()->acquire);
    op = aar_get_be32(cb + AAR_CB_DBG_OP);
    result = AAR_OK;
    switch (op) {
    case AAR_DBG_HALT:
        if (!rec->thread.debug_paused) {
            rec->thread.debug_halt = 1U;
            try_hold(rec, kernel, cb);
        }
        break;
    case AAR_DBG_CONTINUE:
        if (!rec->thread.debug_paused) {
            result = AAR_E_BUSY;
            break;
        }
        resume(rec, kernel, cb, now);
        break;
    case AAR_DBG_DETACH:
        drop_monitor(rec, cb);
        resume(rec, kernel, cb, now);
        break;
    case AAR_DBG_READ_REGS:
        if (!rec->thread.debug_paused) {
            result = AAR_E_BUSY;
            break;
        }
        write_regs(cb + AAR_CB_DBG_DATA, user_frame(rec));
        bytes = AAR_DBG_A32_REG_BYTES;
        break;
    case AAR_DBG_READ_MEM:
        if (!rec->thread.debug_paused) {
            result = AAR_E_BUSY;
            break;
        }
        bytes = aar_get_be32(cb + AAR_CB_DBG_ARG);
        result = read_mem(&rec->proc.as, cb + AAR_CB_DBG_DATA,
                          aar_get_be32(cb + AAR_CB_DBG_ADDRESS), bytes);
        if (result != AAR_OK)
            bytes = 0U;
        break;
    case AAR_DBG_STEP:
        result = step(rec, kernel, cb, now);
        break;
    case AAR_DBG_BREAK_ADD:
    case AAR_DBG_BREAK_REMOVE:
        result = change_breakpoint(rec, op, aar_get_be32(cb + AAR_CB_DBG_ADDRESS),
                                   aar_get_be32(cb + AAR_CB_DBG_ARG));
        break;
    default:
        result = AAR_E_NOSYS;
        break;
    }
    aar_put_be32(cb + AAR_CB_DBG_RESULT, (uint32_t)result);
    aar_put_be32(cb + AAR_CB_DBG_BYTES, bytes);
    rec->debug_reply = seq;
    publish(cb + AAR_CB_DBG_REPLY, seq);
    zzapp_xport_event_post(rec);

done:
    smp_local_irq_restore(irq);
}
