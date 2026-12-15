#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "usb/ehci_async_cache.h"

#define ACTIVE 0x80
#define HALTED 0x40

static int use(struct ehci_async_qh_table *table, uint32_t endpt1,
               uint32_t endpt2, int *rebuild)
{
    int slot = ehci_async_qh_pick(table, endpt1, endpt2, rebuild);

    assert(slot >= 0);
    if (*rebuild)
        ehci_async_qh_note_built(table, slot, endpt1, endpt2);
    ehci_async_qh_touch(table, slot);
    return slot;
}

int main(void)
{
    struct ehci_async_qh_table table;
    int rebuild;
    int first, again, slot;
    unsigned i;

    memset(&table, 0, sizeof(table));

    /* The first transfer builds a queue head; the next one to the same
     * endpoint reuses it without touching the schedule. */
    first = use(&table, 0x1001, 0x40000000, &rebuild);
    assert(rebuild);
    again = use(&table, 0x1001, 0x40000000, &rebuild);
    assert(!rebuild && again == first);

    /* The same device and endpoint with other fields (a new device on the
     * address, another speed or hub port) gets a queue head of its own. */
    slot = use(&table, 0x1001, 0x40020000, &rebuild);
    assert(rebuild && slot != first);
    slot = use(&table, 0x2001, 0x40000000, &rebuild);
    assert(rebuild && slot != first);

    /* Free slots are used before any linked queue head is evicted. */
    memset(&table, 0, sizeof(table));
    for (i = 0; i < EHCI_ASYNC_QH_SLOTS; i++) {
        slot = use(&table, 0x100 + i, 0, &rebuild);
        assert(rebuild && slot == (int)i);
    }
    /* Keep slot 0 busy: the least recently used is then slot 1. */
    assert(use(&table, 0x100, 0, &rebuild) == 0 && !rebuild);
    slot = ehci_async_qh_pick(&table, 0x999, 0, &rebuild);
    assert(rebuild && slot == 1);

    /* A slot freed after an error is preferred to an eviction. */
    table.state[5] = EHCI_ASYNC_QH_FREE;
    slot = ehci_async_qh_pick(&table, 0x999, 0, &rebuild);
    assert(rebuild && slot == 5);
    /* A freed slot is never matched, even with its old fields. */
    slot = ehci_async_qh_pick(&table, 0x105, 0, &rebuild);
    assert(rebuild && slot == 5);

    /* Dead slots are neither matched nor evicted; with all dead there is
     * no queue head until the reset, which frees every slot. */
    for (i = 0; i < EHCI_ASYNC_QH_SLOTS; i++)
        table.state[i] = EHCI_ASYNC_QH_DEAD;
    assert(ehci_async_qh_pick(&table, 0x100, 0, &rebuild) == -1);
    table.state[3] = EHCI_ASYNC_QH_LINKED;
    slot = ehci_async_qh_pick(&table, 0x100, 0, &rebuild);
    assert(rebuild && slot == 3);
    ehci_async_qh_table_reset(&table);
    for (i = 0; i < EHCI_ASYNC_QH_SLOTS; i++)
        assert(table.state[i] == EHCI_ASYNC_QH_FREE);

    /* Eviction order survives a wrap of the use clock. */
    memset(&table, 0, sizeof(table));
    table.clock = 0xfffffffcU;
    for (i = 0; i < EHCI_ASYNC_QH_SLOTS; i++)
        use(&table, 0x100 + i, 0, &rebuild);
    slot = ehci_async_qh_pick(&table, 0x999, 0, &rebuild);
    assert(rebuild && slot == 0);

    /* Only a retired last qTD over a quiet overlay keeps the queue head
     * linked. */
    assert(ehci_async_qh_idle_after(0, 0, ACTIVE, HALTED));
    assert(!ehci_async_qh_idle_after(ACTIVE, 0, ACTIVE, HALTED));
    assert(!ehci_async_qh_idle_after(0, ACTIVE, ACTIVE, HALTED));
    assert(!ehci_async_qh_idle_after(HALTED, HALTED, ACTIVE, HALTED));
    assert(!ehci_async_qh_idle_after(0, HALTED, ACTIVE, HALTED));

    puts("EHCI persistent async queue head selection satisfied");
    return 0;
}
