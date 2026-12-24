/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "native_present.h"

#include <string.h>

#include "card_pool.h"
#include "sdk_smp_lock.h"

#ifdef NATIVE_PRESENT_HOST_TEST
uint64_t native_present_test_time_us(void);
#define present_time_us() native_present_test_time_us()
#define present_clean(address, bytes) ((void)(address), (void)(bytes))
#define present_wake_core1() ((void)0)
#else
#include "l2_maint.h"
#include "xtime_l.h"
static uint64_t present_time_us(void)
{
    XTime now;

    XTime_GetTime(&now);
    return (uint64_t)now / (COUNTS_PER_SECOND / 1000000U);
}
#define present_clean(address, bytes) \
    l2_maint_dcache_clean_written_range((intptr_t)(address), bytes)
#define present_wake_core1() __asm__ volatile("dsb\n\tsev" ::: "memory")
#endif

#define PRESENT_PAGES 3U
#define PRESENT_OWNER CARD_POOL_OWNER(CARD_POOL_CLASS_MINIGL, 0xfffff1U)
/* Frames closer together than this are an animation. The first few still go
 * to the visible bitmap, so a program that draws one picture never flips. */
#define PRESENT_STREAM_US 500000U
#define PRESENT_STREAM_FRAMES 4U
/* Vertical blanks without a new frame before the P96 bitmap is updated. At
 * 60 Hz this is longer than PRESENT_STREAM_US, so slow games keep flipping. */
#define PRESENT_IDLE_BLANKS 40U
#define PRESENT_DETACH_WAIT_US 50000U

static struct {
    sdk_smp_lock_t lock;
    volatile uint32_t active;
    uint32_t page[PRESENT_PAGES]; /* page[0] is the P96 bitmap */
    uint32_t bytes;
    uint32_t hidden_bytes;        /* size of the two allocated pages */
    uint32_t shown;
    uint32_t pending;
    volatile uint32_t blanks;
    uint32_t idle_blanks;
    volatile uint32_t settle_request;
    /* Core 1 only */
    uint64_t last_us;
    uint32_t streak;
} present = { .lock = SDK_SMP_LOCK_INIT };

static void present_free_pages(void)
{
    uint32_t i;

    for (i = 1U; i < PRESENT_PAGES; ++i) {
        (void)card_pool_free(&card_pool, present.page[i], PRESENT_OWNER);
        present.page[i] = 0U;
    }
    present.hidden_bytes = 0U;
}

static int present_have_pages(uint32_t bytes)
{
    uint32_t i;

    /* A reset can revoke the memory, and a core-1 fault can quarantine it. */
    if (present.hidden_bytes >= bytes &&
        card_pool_block_owned(&card_pool, present.page[1], bytes, PRESENT_OWNER) &&
        card_pool_block_owned(&card_pool, present.page[2], bytes, PRESENT_OWNER))
        return 1;
    present_free_pages();
    for (i = 1U; i < PRESENT_PAGES; ++i) {
        present.page[i] = card_pool_alloc(&card_pool, bytes, PRESENT_OWNER);
        if (!present.page[i]) {
            present_free_pages();
            return 0;
        }
    }
    present.hidden_bytes = bytes;
    return 1;
}

static void present_settle(void);

uint32_t native_present_begin(uint32_t front, uint32_t bytes)
{
    uint64_t now = present_time_us();
    uint32_t visible, visible_bytes, page = 0U, i;

    if (now - present.last_us > PRESENT_STREAM_US)
        present.streak = 0U;
    present.last_us = now;
    if (!video_native_front(&visible, &visible_bytes) || visible != front ||
        visible_bytes != bytes ||
        (present.active && (present.page[0] != front || present.bytes != bytes))) {
        present_settle();
        present.streak = 0U;
        return 0U;
    }
    if (!present.active) {
        if (++present.streak <= PRESENT_STREAM_FRAMES || !present_have_pages(bytes))
            return 0U;
        present.page[0] = front;
        present.bytes = bytes;
        sdk_smp_lock_acquire(&present.lock);
        present.shown = front;
        present.pending = 0U;
        present.idle_blanks = 0U;
        present.settle_request = 0U;
        present.active = 1U;
        sdk_smp_lock_release(&present.lock);
    }
    sdk_smp_lock_acquire(&present.lock);
    for (i = 0U; i < PRESENT_PAGES && !page; ++i)
        if (present.page[i] != present.shown && present.page[i] != present.pending)
            page = present.page[i];
    sdk_smp_lock_release(&present.lock);
    return page;
}

void native_present_submit(uint32_t page)
{
    present_clean(page, present.bytes);
    sdk_smp_lock_acquire(&present.lock);
    if (present.active) {
        present.pending = page;
        present.idle_blanks = 0U;
        present.settle_request = 0U;
    }
    sdk_smp_lock_release(&present.lock);
}

static void present_settle(void)
{
    uint32_t newest;

    if (!present.active)
        return;
    sdk_smp_lock_acquire(&present.lock);
    newest = present.pending ? present.pending : present.shown;
    sdk_smp_lock_release(&present.lock);
    /* Unless the bitmap itself is the newest page, the display may still be
     * scanning it for one more frame. That repeats a finished picture. */
    if (newest != present.page[0]) {
        memcpy((void *)(uintptr_t)present.page[0],
               (const void *)(uintptr_t)newest, present.bytes);
        present_clean(present.page[0], present.bytes);
    }
    sdk_smp_lock_acquire(&present.lock);
    present.active = 0U;
    present.pending = 0U;
    present.settle_request = 0U;
    sdk_smp_lock_release(&present.lock);
}

void native_present_settle(uint32_t address, uint32_t bytes)
{
    uint32_t front = present.page[0];

    if (present.active && address < front + present.bytes && front < address + bytes)
        present_settle();
}

void native_present_end(void)
{
    uint32_t blank = present.blanks;
    uint64_t started;

    present_settle();
    if (!present.hidden_bytes)
        return;
    /* The VDMA scans the old page until the next blank. */
    started = present_time_us();
    while (present.blanks == blank &&
           present_time_us() - started < PRESENT_DETACH_WAIT_US) { }
    present_free_pages();
    present.streak = 0U;
}

void native_present_service(void)
{
    if (present.settle_request) {
        present_settle();
        present.streak = 0U;
    }
}

int native_present_blank_begin(uint32_t normal_scanout, uint32_t *scanout)
{
    present.blanks++;
    if (!present.active)
        return 0;
    sdk_smp_lock_acquire(&present.lock);
    if (!present.active || normal_scanout != present.page[0]) {
        sdk_smp_lock_release(&present.lock);
        return 0;
    }
    *scanout = present.pending ? present.pending : present.shown;
    return 1;
}

void native_present_blank_end(int latched)
{
    int wake = 0;

    if (latched && present.pending) {
        present.shown = present.pending;
        present.pending = 0U;
    }
    if (++present.idle_blanks == PRESENT_IDLE_BLANKS) {
        present.settle_request = 1U;
        wake = 1;
    }
    sdk_smp_lock_release(&present.lock);
    if (wake)
        present_wake_core1();
}

void native_present_reset(void)
{
    sdk_smp_lock_acquire(&present.lock);
    present.active = 0U;
    present.pending = 0U;
    present.settle_request = 0U;
    sdk_smp_lock_release(&present.lock);
}

void native_present_reset_core1_lock(void)
{
    sdk_smp_lock_reset(&present.lock);
    present.active = 0U;
}
