/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZZUSB_EHCI_PERIODIC_H
#define ZZUSB_EHCI_PERIODIC_H

#include <stdint.h>

#define EHCI_PERIODIC_SPEED_LOW  1U
#define EHCI_PERIODIC_SPEED_FULL 2U
#define EHCI_PERIODIC_SPEED_HIGH 3U

struct ehci_periodic_plan {
    uint32_t interval_microframes;
    uint16_t frame_interval;
    uint16_t frame_phase;
    uint8_t start_mask;
    uint8_t complete_mask;
};

/*
 * A timed-out transient QH can still reference its endpoint-owned buffer
 * until controller recovery removes every quarantined descriptor.
 */
static inline int ehci_periodic_buffer_reclaimable(
    int controller_recovery_pending)
{
    return !controller_recovery_pending;
}

/*
 * EHCI reports a missed periodic opportunity in the qTD status byte. It is
 * not a packet CRC failure: no transaction completed, so the interrupt
 * request must remain pending and be scheduled again.
 */
static inline int ehci_periodic_qtd_missed(uint8_t status)
{
    const uint8_t halted = 0x40U;
    const uint8_t missed = 0x04U;
    const uint8_t non_error_state = 0x03U;
    uint8_t normalized = (uint8_t)(status & (uint8_t)~non_error_state);

    return normalized == missed || normalized == (halted | missed);
}

static inline int ehci_qtd_idle_active(uint8_t status)
{
    const uint8_t active = 0x80U;
    const uint8_t non_error_state = 0x03U;

    return (uint8_t)(status & (uint8_t)~non_error_state) == active;
}

static inline uint16_t ehci_periodic_normalize_hs_binterval(
    uint16_t interval)
{
    if (interval == 0 || interval > 16U)
        return 0;
    return (uint16_t)(1U << (interval - 1U));
}

static inline uint16_t ehci_periodic_hardware_frame_interval(
    const struct ehci_periodic_plan *plan)
{
    if (!plan || plan->frame_interval == 0)
        return 1U;
    return plan->frame_interval > 1024U ? 1024U :
                                             plan->frame_interval;
}

static inline int ehci_periodic_frame_due(
    const struct ehci_periodic_plan *plan, uint16_t frame)
{
    uint16_t interval = ehci_periodic_hardware_frame_interval(plan);
    uint16_t phase = plan ? (uint16_t)(plan->frame_phase % interval) : 0;

    return (uint16_t)((frame + interval - phase) % interval) == 0;
}

/*
 * Persistent QHs have only been hardware-verified for sub-frame high-speed
 * cadence. Sparse high-speed endpoints use bounded one-shot transactions so
 * a hub's long status interval cannot destabilize the periodic frame list.
 */
static inline int ehci_periodic_use_software_poll(
    unsigned speed, const struct ehci_periodic_plan *plan)
{
    return speed == EHCI_PERIODIC_SPEED_HIGH && plan &&
           plan->interval_microframes > 8U;
}

static inline void ehci_periodic_prepare_bandwidth_plan(
    unsigned speed, struct ehci_periodic_plan *plan)
{
    if (!plan)
        return;
    if (ehci_periodic_use_software_poll(speed, plan)) {
        /*
         * A one-shot QH is placed relative to the live frame counter, not at
         * the endpoint's descriptor phase. Reserve its microframes in every
         * frame so ISO admission cannot overlap a dynamically chosen poll.
         */
        plan->frame_interval = 1U;
        plan->frame_phase = 0;
    } else if (plan->frame_interval > 1024U) {
        plan->frame_interval = 1024U;
        plan->frame_phase %= 1024U;
    }
}

static inline int ehci_periodic_build_plan(
    unsigned speed, unsigned interval, int split,
    int multi_tt, unsigned slot_seed,
    struct ehci_periodic_plan *plan)
{
    uint32_t microframes;
    uint8_t start = 0;

    if (!plan || interval == 0)
        return 0;
    plan->frame_phase = 0;

    if (speed == EHCI_PERIODIC_SPEED_HIGH) {
        if (interval > 32768U || (interval & (interval - 1U)) != 0 ||
            split)
            return 0;
        microframes = interval;
        plan->interval_microframes = microframes;
        plan->frame_interval = (uint16_t)(
            microframes > 8U ? microframes / 8U : 1U);
        plan->complete_mask = 0;
        if (microframes >= 8U) {
            plan->start_mask = 0x01U;
        } else {
            uint8_t mask = 0;
            for (unsigned uframe = 0; uframe < 8U;
                 uframe += microframes)
                mask |= (uint8_t)(1U << uframe);
            plan->start_mask = mask;
        }
        return 1;
    }

    if ((speed != EHCI_PERIODIC_SPEED_LOW &&
         speed != EHCI_PERIODIC_SPEED_FULL) || interval > 255U)
        return 0;

    plan->frame_interval = 1U;
    while ((uint32_t)plan->frame_interval * 2U <= interval &&
           plan->frame_interval < 1024U)
        plan->frame_interval = (uint16_t)(plan->frame_interval * 2U);
    plan->interval_microframes =
        (uint32_t)plan->frame_interval * 8U;
    plan->complete_mask = 0;
    if (!split) {
        plan->start_mask = 0x01U;
        return 1;
    }
    /*
     * The complete-splits follow the start-split by two microframes
     * (EHCI 1.0 section 4.12.2). The hub's TT think time does not move
     * them.
     */
    if (multi_tt)
        start = (uint8_t)(slot_seed & 1U);
    plan->start_mask = (uint8_t)(1U << start);
    plan->complete_mask = (uint8_t)(0x07U << (start + 2U));
    return 1;
}

#endif
