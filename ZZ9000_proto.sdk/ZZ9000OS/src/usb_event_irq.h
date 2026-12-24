/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZZUSB_EVENT_IRQ_H
#define ZZUSB_EVENT_IRQ_H

#include <stdint.h>

/* Periodic completions and ready ISO batches. */
#define ZZUSB_EVENT_INTERRUPT_BIT (1U << 4)
/* A primary request that set ZZUSB_FLAG_DONE_IRQ has completed. */
#define ZZUSB_DONE_INTERRUPT_BIT  (1U << 5)
#define ZZUSB_EVENT_ACK_GATE      (1U << 3)
#define ZZUSB_EVENT_ACK_USB       (1U << 8)
#define ZZUSB_EVENT_ACK_DONE      (1U << 9)

/* The USB sources a REG_ZZ_CONFIG write acknowledges. Each needs the gate
 * bit, and one write can acknowledge both. */
static inline uint32_t zzusb_event_ack_mask(uint16_t write_value)
{
    uint32_t mask = 0;

    if (!(write_value & ZZUSB_EVENT_ACK_GATE))
        return 0;
    if (write_value & ZZUSB_EVENT_ACK_USB)
        mask |= ZZUSB_EVENT_INTERRUPT_BIT;
    if (write_value & ZZUSB_EVENT_ACK_DONE)
        mask |= ZZUSB_DONE_INTERRUPT_BIT;
    return mask;
}

#endif
