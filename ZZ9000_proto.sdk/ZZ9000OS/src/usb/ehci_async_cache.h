/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef ZZ9000_EHCI_ASYNC_CACHE_H
#define ZZ9000_EHCI_ASYNC_CACHE_H

#include <stdint.h>

/*
 * Which persistent async queue head serves a control or bulk transfer.
 *
 * A queue head stays in the async schedule between transfers, so a transfer
 * only attaches its qTDs to it. The schedule never has to be stopped and
 * restarted, and a queue head leaves it, through the async advance doorbell,
 * only when it is replaced, after an error or a timeout, or when the table
 * is full and it is the least recently used.
 *
 * A queue head is identified by the two static endpoint words it was built
 * with: device address, endpoint, speed, maximum packet size, control flag,
 * hub address and port. Data toggles come from the qTDs, so a queue head
 * holds no state of the device and may serve a later device that reuses the
 * address with the same endpoint words.
 */

#define EHCI_ASYNC_QH_SLOTS 8

enum ehci_async_qh_state {
    EHCI_ASYNC_QH_FREE = 0,  /* not in the schedule; may be rebuilt */
    EHCI_ASYNC_QH_LINKED,    /* in the schedule and idle between transfers */
    EHCI_ASYNC_QH_DEAD       /* unlink not acknowledged: kept until reset */
};

struct ehci_async_qh_table {
    uint32_t endpt1[EHCI_ASYNC_QH_SLOTS];
    uint32_t endpt2[EHCI_ASYNC_QH_SLOTS];
    uint32_t last_use[EHCI_ASYNC_QH_SLOTS];
    uint8_t state[EHCI_ASYNC_QH_SLOTS];
    uint32_t clock;
};

/* A controller reset is the fence for every queue head, the dead ones too. */
static inline void ehci_async_qh_table_reset(struct ehci_async_qh_table *table)
{
    unsigned slot;

    for (slot = 0; slot < EHCI_ASYNC_QH_SLOTS; slot++)
        table->state[slot] = EHCI_ASYNC_QH_FREE;
}

/*
 * The slot for these endpoint words. *rebuild is cleared when a linked queue
 * head already has them; otherwise the caller unlinks the slot if it is still
 * linked and builds a new queue head there. A free slot is preferred to
 * evicting a linked one, and the least recently used linked one is evicted.
 * Returns -1 when every slot is dead.
 */
static inline int ehci_async_qh_pick(const struct ehci_async_qh_table *table,
                                     uint32_t endpt1, uint32_t endpt2,
                                     int *rebuild)
{
    int free_slot = -1;
    int victim = -1;
    unsigned slot;

    for (slot = 0; slot < EHCI_ASYNC_QH_SLOTS; slot++) {
        switch (table->state[slot]) {
        case EHCI_ASYNC_QH_LINKED:
            if (table->endpt1[slot] == endpt1 &&
                table->endpt2[slot] == endpt2) {
                *rebuild = 0;
                return (int)slot;
            }
            if (victim < 0 ||
                (int32_t)(table->last_use[slot] -
                          table->last_use[victim]) < 0)
                victim = (int)slot;
            break;
        case EHCI_ASYNC_QH_FREE:
            if (free_slot < 0)
                free_slot = (int)slot;
            break;
        default:
            break;
        }
    }
    *rebuild = 1;
    return free_slot >= 0 ? free_slot : victim;
}

static inline void ehci_async_qh_note_built(struct ehci_async_qh_table *table,
                                            int slot, uint32_t endpt1,
                                            uint32_t endpt2)
{
    table->endpt1[slot] = endpt1;
    table->endpt2[slot] = endpt2;
    table->state[slot] = EHCI_ASYNC_QH_LINKED;
}

static inline void ehci_async_qh_touch(struct ehci_async_qh_table *table,
                                       int slot)
{
    table->last_use[slot] = ++table->clock;
}

/*
 * A transfer may leave its queue head linked only when the last qTD retired
 * and the overlay is neither active nor halted. A last qTD that is still
 * active (deadline, abort) can be an overlay caught between two qTDs, and a
 * halted overlay must be scrubbed, so both take the queue head out of the
 * schedule first.
 */
static inline int ehci_async_qh_idle_after(uint8_t last_qtd_status,
                                           uint8_t overlay_status,
                                           uint8_t active_bit,
                                           uint8_t halted_bit)
{
    return !(last_qtd_status & active_bit) &&
           !(overlay_status & (active_bit | halted_bit));
}

#endif
