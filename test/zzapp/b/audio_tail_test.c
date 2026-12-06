/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The card route's bookkeeping for an app audio ring: audio_tail_hand_over
 * with the stage and retire cursors. The compositor pulls whole periods, so
 * a tail shorter than a period waits while the app keeps writing, and once a
 * whole period passed without a write it is handed over as done for that one
 * period. The catch-up fill snapshots the same period again, and that second
 * look must not count as a period that passed.
 */
#define ZZAPP_SERVICES_STANDALONE_TEST
#include "zzapp_services.c"
#include "svc_env.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define RING_FRAMES 2048U

static int16_t g_samples[RING_FRAMES * 2U];
static uint32_t g_read_frame;
static uint32_t g_write_frame;
static struct zzapp_service_runtime g_state;

static uint32_t period_bytes(uint32_t rate)
{
    return rate / 50U * 4U;
}

static void ring_open(uint32_t rate)
{
    memset(&g_state, 0, sizeof(g_state));
    memset(g_samples, 0, sizeof(g_samples));
    g_read_frame = 0U;
    g_write_frame = 0U;
    g_state.audio_rate = (uint16_t)rate;
    g_state.audio_frames = RING_FRAMES;
    g_state.audio_samples = g_samples;
    g_state.audio_read_frame = &g_read_frame;
    g_state.audio_write_frame = &g_write_frame;
}

/* The app publishes count frames. */
static void publish(uint32_t count)
{
    g_write_frame += count;
}

static uint32_t queued_bytes(void)
{
    return ((uint32_t)g_write_frame - g_read_frame) * 4U;
}

/* One compositor period: the refresh decides whether the tail is handed
 * over, then comes the pull the fill asks for (a whole period, or the tail
 * when it is handed over) and the retirement of what was staged. Returns
 * the refresh's decision. */
static int period(uint32_t seq, uint32_t pull, int *staged)
{
    uint64_t produced = audio_produced_frames(g_write_frame,
                                              g_state.audio_staged) * 4U;
    int done = audio_tail_hand_over(&g_state, produced, g_state.audio_staged,
                                    seq);

    *staged = audio_ring_stage(&g_state, pull);
    if (*staged)
        audio_ring_retire(&g_state, pull);
    return done;
}

/* A sound shorter than a period: silent while its period could still fill,
 * handed over as done after one period without a write, and owed silence
 * again afterwards. */
static void test_short_sound(void)
{
    uint32_t whole = period_bytes(44100U);
    int done, staged;

    ring_open(44100U);
    assert(whole == 3528U);
    publish(400U); /* 9 ms */
    done = period(1U, whole, &staged);
    assert(done == 0 && staged == 0);
    done = period(2U, whole, &staged);
    assert(done == 1 && staged == 0); /* the pull asks for a whole period */
    assert(audio_ring_stage(&g_state, queued_bytes()) == 1);
    audio_ring_retire(&g_state, queued_bytes());
    assert(g_read_frame == 400U);
    done = period(3U, whole, &staged);
    assert(done == 0 && staged == 0); /* the silence after the sound is owed */
}

/* A stream that writes less than a period at a time but writes in every
 * period is never handed over: its periods fill up and play whole. */
static void test_stream_filling_its_period(void)
{
    uint32_t whole = period_bytes(44100U);
    uint32_t tick;
    int done, staged;

    ring_open(44100U);
    for (tick = 1U; tick <= 12U; tick++) {
        publish(441U); /* 10 ms, twice per period */
        done = period(tick, whole, &staged);
        assert(done == 0);
        /* Periods 2, 4, 6 ... hold two writes and are pulled whole. */
        assert(staged == (tick % 2U == 0U));
    }
    assert(g_read_frame == 6U * 882U);
}

static void test_priming_before_interrupt(void)
{
    uint32_t whole = period_bytes(48000U);
    int done, staged;

    ring_open(48000U);
    publish(480U);
    done = period(0U, whole, &staged); /* main-loop priming */
    assert(done == 0 && staged == 0);
    done = period(101U, whole, &staged); /* first IRQ, no elapsed period */
    assert(done == 0 && staged == 0);
    publish(480U);
    done = period(102U, whole, &staged);
    assert(done == 0 && staged == 1 && g_read_frame == 960U);
}

/* The catch-up fill snapshots the same period again: that is not a period
 * that passed. */
static void test_same_period_snapshots(void)
{
    uint32_t whole = period_bytes(44100U);
    uint32_t look;
    int done, staged;

    ring_open(44100U);
    publish(400U);
    for (look = 0U; look < 5U; look++) {
        done = period(7U, whole, &staged);
        assert(done == 0 && staged == 0);
    }
    done = period(8U, whole, &staged);
    assert(done == 1);
}

/* After a flush the next sound starts over. A tail that a pull leaves behind
 * counts from the app's last write too: it waits one more period, then goes. */
static void test_sound_after_sound(void)
{
    uint32_t whole = period_bytes(44100U);
    int done, staged;

    ring_open(44100U);
    publish(400U);
    (void)period(1U, whole, &staged);
    done = period(2U, queued_bytes(), &staged);
    assert(done == 1 && staged == 1 && g_read_frame == 400U);

    publish(1000U);
    done = period(3U, whole, &staged);
    assert(done == 0 && staged == 1 && g_read_frame == 400U + 882U);
    done = period(4U, queued_bytes(), &staged);
    assert(done == 1 && staged == 1 && g_read_frame == 1400U);
    assert(queued_bytes() == 0U);
}

/* The write cursor wraps inside a waiting tail. */
static void test_wrap_in_the_tail(void)
{
    uint32_t whole = period_bytes(22050U);
    int done, staged;

    ring_open(22050U);
    assert(whole == 1764U);
    g_write_frame = 0xFFFFFF00U;
    g_read_frame = g_write_frame - 200U;
    g_state.audio_staged = (uint64_t)g_read_frame * 4U;
    done = period(20U, whole, &staged);
    assert(done == 0 && staged == 0);
    publish(300U);
    done = period(21U, whole, &staged);
    assert(done == 0 && staged == 1); /* 500 frames: one period and a tail */
    assert(g_read_frame == 0xFFFFFFF1U);
    done = period(22U, queued_bytes(), &staged);
    assert(done == 1 && staged == 1);
    assert(g_read_frame == 44U && g_write_frame == 44U && queued_bytes() == 0U);
}

int main(void)
{
    svc_env_init(8U, 0U, NULL);
    test_short_sound();
    test_stream_filling_its_period();
    test_priming_before_interrupt();
    test_same_period_snapshots();
    test_sound_after_sound();
    test_wrap_in_the_tail();
    puts("audio_tail_test: ok");
    return 0;
}
