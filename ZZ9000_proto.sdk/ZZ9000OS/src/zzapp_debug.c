/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <aar/debug.h>

#include "sdk_smp_lock.h"
#include "zzapp_debug.h"
#include "zzapp_state.h"
#include "zzapp_xport.h"

#define ZZAPP_DEBUG_SIGNAL_INT 2U
#define PAGE_BYTES 4096U

_Static_assert(AAR_DBG_DATA_MAX <= PAGE_BYTES, "debug read spans at most two pages");
_Static_assert(AAR_DBG_A32_REG_BYTES == sizeof(zzapp_arm_frame_t),
               "debug register payload size");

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

static void resume(zzapp_rec_t *rec, zzapp_kernel_t *kernel,
                   volatile uint8_t *cb, uint64_t now)
{
    if (rec->thread.debug_paused) {
        /* The first timer tick after resume cannot inherit the pause's age. */
        rec->coh.progress = now;
        rec->host.api_entered = now;
    }
    set_stop(rec, cb, 0U);
    zzapp_kernel_debug_resume(kernel, rec->hdr.pid);
}

void zzapp_debug_clear(zzapp_rec_t *rec, zzapp_kernel_t *kernel, uint64_t now)
{
    uint32_t irq;

    if (!rec->thread.debug_halt && !rec->thread.debug_paused && !rec->debug_stop)
        return;
    irq = smp_local_irq_save();
    resume(rec, kernel, control(rec), now);
    smp_local_irq_restore(irq);
}

static void try_hold(zzapp_rec_t *rec, zzapp_kernel_t *kernel,
                     volatile uint8_t *cb)
{
    uint32_t pid = rec->hdr.pid;

    if (rec->coh.running && rec->thread.debug_halt &&
        zzapp_kernel_current_thread() != (int)pid && user_frame(rec))
        (void)zzapp_kernel_debug_hold(kernel, pid);
    /* switch_frame already saved and normalized its outgoing user frame. */
    if (rec->thread.debug_paused)
        set_stop(rec, cb, ZZAPP_DEBUG_SIGNAL_INT);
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
    case AAR_DBG_BREAK_ADD:
    case AAR_DBG_BREAK_REMOVE:
        /* No monitor debug or external debug resources are enabled. */
        result = AAR_E_NOSYS;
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
