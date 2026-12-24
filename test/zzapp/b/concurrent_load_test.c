/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Several claims load at the same time over the real runtime. A load streams
 * its file into the app's own frames and holds no card-pool block besides
 * them, so more loads in flight than the old 16 MiB staging blocks allowed
 * within the 96 MiB APP class all go on: none answers BUSY or is refused,
 * each holds its image frame, and a claim released in the middle of its
 * load gives back everything. */
#ifndef ZZAPP_HOST_DEFERRED_TEST
#define ZZAPP_HOST_DEFERRED_TEST
#endif
#include "zzapp_services.c"
#include "rt_env.h"

/* More than the six 16 MiB staging blocks the APP class held. */
#define CLAIMS 10U

static uint16_t begin_and_chunk(uint32_t n)
{
    uint8_t image[RT_IMAGE_BYTES];

    rt_image(image, 1);
    return rt_load_image(n, image);
}

static void finish(uint32_t n)
{
    assert(rt_simple(n, ZZAPP_OP_LOAD_END) == SDK_STATUS_OK);
    assert(rt_start(n) == SDK_STATUS_OK);
}

static void all_in_flight(void)
{
    struct rt_counts start;
    uint32_t i;

    rt_boot(RT_MB(512), RT_MAX_APPS);
    start = rt_counts();
    for (i = 0U; i < CLAIMS; i++)
        rt_claim(i);
    /* All claims send LOAD_BEGIN, LOAD_CHUNK close together, before any of
     * them reaches LOAD_END. */
    for (i = 0U; i < CLAIMS; i++) {
        zzapp_rec_t *rec;

        assert(begin_and_chunk(i) == SDK_STATUS_OK);
        rec = rt_rec(i);
        assert(rec && rec->claim.state == ZZAPP_ST_LOADING);
        assert(rec->proc.memory.committed == RT_MB(1));
    }
    assert(card_pool.class_used[CARD_POOL_CLASS_APP] == 0U);
    for (i = 0U; i < CLAIMS; i++)
        finish(i);
    for (i = 0U; i < CLAIMS; i++) {
        zzapp_rec_t *rec = rt_rec(i);

        assert(rec && rec->coh.running);
        assert(RT_STATE(i) == AAR_STATE_RUNNING);
    }
    for (i = 0U; i < CLAIMS; i++)
        assert(rt_simple(i, ZZAPP_OP_RELEASE) == SDK_STATUS_OK);
    zzapp_test_set_xtime(1);
    rt_settle(CLAIMS);
    zzapp_test_set_xtime(10000000);
    rt_settle(CLAIMS);
    rt_assert_back(start);
    zzapp_on_amiga_reset();
}

/* Claims released between their upload and LOAD_END leave nothing. */
static void release_mid_load(void)
{
    struct rt_counts start;
    uint32_t i;

    rt_boot(RT_MB(512), RT_MAX_APPS);
    start = rt_counts();
    for (i = 0U; i < CLAIMS; i++) {
        rt_claim(i);
        assert(begin_and_chunk(i) == SDK_STATUS_OK);
    }
    for (i = 0U; i < CLAIMS; i++)
        assert(rt_simple(i, ZZAPP_OP_RELEASE) == SDK_STATUS_OK);
    rt_settle(2U * CLAIMS);
    rt_assert_back(start);
    zzapp_on_amiga_reset();
}

int main(void)
{
    all_in_flight();
    release_mid_load();
    puts("concurrent_load_test: ok (loads in flight hold only their frames)");
    return 0;
}
