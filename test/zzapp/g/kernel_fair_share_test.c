/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Weighted fair share of the core-1 scheduler: the runnable app with the
 * smallest virtual run time runs next, and every charged interval adds its
 * run time over the app's weight. The scenarios drive zzapp_kernel_switch_frame
 * the way the timer vector does, over an injected microsecond clock, with CPU-
 * bound apps that use whatever slice they are given.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "zzapp_kernel.h"
#include "zzapp_proto.h"
#include "zzapp_rec.h"

static uint64_t clock_us;
static uint64_t clock_read_step_us;

uint64_t zzapp_kernel_now_us(void)
{
	uint64_t now = clock_us;

	clock_us += clock_read_step_us;
	return now;
}

static int failures;
static unsigned checks;

#define CHECK(x) do { \
	checks++; \
	if (!(x)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
	} \
} while (0)

#define TEST_RECS 12u
#define TICK_US 1000u
#define QUANTUM_US (ZZAPP_KERNEL_QUANTUM_MS * 1000U)
/* The most a woken thread may be behind the floor: one quantum of run time at
 * weight 1, in virtual run time (the kernel's own constant is checked where
 * it exists). */
#define WAKE_CREDIT (5000ULL * ZZAPP_KERNEL_VRUNTIME_SCALE)
#ifdef ZZAPP_KERNEL_WAKE_CREDIT
_Static_assert(ZZAPP_KERNEL_WAKE_CREDIT == WAKE_CREDIT, "test credit");
#endif

static zzapp_rec_t g_recs[TEST_RECS];

#define THREAD(k, pid) (*zzapp_kernel_thread(&(k), (pid)))

typedef struct {
	zzapp_kernel_t kernel;
	zzapp_arm_frame_t frame;
	/* Microseconds each pid held the core, from the model's side. */
	uint64_t ran_us[TEST_RECS];
	uint64_t last_floor;
	/* The app that last held the core, and the changes of app since:
	 * all of them, and those that took the core from an app that was
	 * still runnable. */
	int last_app;
	uint64_t switches;
	uint64_t preemptions;
} sim_t;

static sim_t g_sim;

/* A scheduler over `count` records; apps 0..count-1 get the weights and
 * start. The first dispatch is made the way the system thread hands the core
 * to the first app. */
static void sim_boot(sim_t *sim, uint32_t records)
{
	memset(sim, 0, sizeof(*sim));
	sim->last_app = -1;
	clock_us = 0U;
	CHECK(zzapp_kernel_init(&sim->kernel, g_recs, sizeof(g_recs[0]),
				records) == 0);
	sim->frame.spsr = ZZAPP_KERNEL_APP_CPSR;
	zzapp_kernel_set_current_thread(-1);
}

static void sim_add(sim_t *sim, uint32_t pid, uint32_t weight)
{
	CHECK(zzapp_kernel_set_weight(&sim->kernel, pid, weight) == 0);
	CHECK(zzapp_kernel_start_app(&sim->kernel, pid) == 0);
}

static void sim_note_switch(sim_t *sim)
{
	int cur = zzapp_kernel_current_thread();

	if (cur < 0)
		return;
	if (sim->last_app >= 0 && sim->last_app != cur) {
		sim->switches++;
		if (THREAD(sim->kernel, (uint32_t)sim->last_app).state ==
		    ZZAPP_THREAD_RUNNABLE)
			sim->preemptions++;
	}
	sim->last_app = cur;
}

static void sim_first_dispatch(sim_t *sim)
{
	(void)zzapp_kernel_switch_frame(&sim->kernel, &sim->frame,
					ZZAPP_KERNEL_DISPATCH_VOLUNTARY, 0U);
	sim_note_switch(sim);
}

static void sim_start(sim_t *sim, const uint32_t *weights, uint32_t count)
{
	uint32_t i;

	sim_boot(sim, TEST_RECS);
	for (i = 0U; i < count; i++)
		sim_add(sim, i, weights[i]);
	sim_first_dispatch(sim);
}

/* `us` microseconds pass in the current context, then `source` switches. */
static void sim_step(sim_t *sim, uint64_t us, zzapp_kernel_dispatch_t source)
{
	int cur = zzapp_kernel_current_thread();

	if (cur >= 0)
		sim->ran_us[cur] += us;
	clock_us += us;
	/* The vector restores the next context into the frame; what ran just
	 * now ran in user mode. */
	sim->frame.spsr = ZZAPP_KERNEL_APP_CPSR;
	(void)zzapp_kernel_switch_frame(&sim->kernel, &sim->frame, source, 4U);
	sim_note_switch(sim);
	/* The floor never goes back. */
	CHECK(sim->kernel.vfloor >= sim->last_floor);
	sim->last_floor = sim->kernel.vfloor;
}

static void sim_run(sim_t *sim, uint64_t total_us, uint32_t tick_us)
{
	uint64_t done;

	for (done = 0U; done < total_us; done += tick_us)
		sim_step(sim, tick_us, ZZAPP_KERNEL_DISPATCH_TICK);
}

static void sim_clear(sim_t *sim)
{
	memset(sim->ran_us, 0, sizeof(sim->ran_us));
}

static uint64_t abs_diff(uint64_t a, uint64_t b)
{
	return a > b ? a - b : b - a;
}

/* Every app got its weight's share of `total_us` within 2 percent of that
 * share. */
static void check_proportional(const sim_t *sim, const uint32_t *weights,
			       uint32_t count, uint64_t total_us)
{
	uint64_t sum = 0U;
	uint64_t ran = 0U;
	uint32_t i;

	for (i = 0U; i < count; i++)
		sum += weights[i];
	for (i = 0U; i < count; i++) {
		uint64_t expect = total_us * weights[i] / sum;

		ran += sim->ran_us[i];
		if (abs_diff(sim->ran_us[i], expect) * 50U > expect) {
			printf("app %u weight %u: ran %llu us, expected %llu\n",
			       (unsigned)i, (unsigned)weights[i],
			       (unsigned long long)sim->ran_us[i],
			       (unsigned long long)expect);
			CHECK(0);
		}
	}
	CHECK(ran == total_us);
}

/* Within `slack_us` of the weight's share of `total_us`. */
static void check_share_within(const sim_t *sim, uint32_t pid, uint32_t weight,
			       uint32_t weight_sum, uint64_t total_us,
			       uint64_t slack_us)
{
	uint64_t expect = total_us * weight / weight_sum;

	if (abs_diff(sim->ran_us[pid], expect) > slack_us) {
		printf("app %u: ran %llu us, expected %llu +- %llu\n",
		       (unsigned)pid, (unsigned long long)sim->ran_us[pid],
		       (unsigned long long)expect, (unsigned long long)slack_us);
		CHECK(0);
	}
}

/* (a) CPU-bound apps converge to their weights. */
static void test_shares_follow_weights(void)
{
	static const uint32_t two[] = { 1U, 3U };
	static const uint32_t three[] = { 1U, 2U, 4U };
	static const uint32_t ten[] = { 1U, 1U, 2U, 2U, 3U, 4U, 5U, 8U, 16U, 32U };
	const uint64_t total = 120ULL * 1000000U;

	sim_start(&g_sim, two, 2U);
	sim_run(&g_sim, total, TICK_US);
	check_proportional(&g_sim, two, 2U, total);

	sim_start(&g_sim, three, 3U);
	sim_run(&g_sim, total, TICK_US);
	check_proportional(&g_sim, three, 3U, total);

	sim_start(&g_sim, ten, 10U);
	sim_run(&g_sim, total, TICK_US);
	check_proportional(&g_sim, ten, 10U, total);
}

/* The widest spread of weights the claim allows. */
static void test_weight_bounds(void)
{
	static const uint32_t wide[] = { 1U, ZZAPP_WEIGHT_MAX };
	const uint64_t total = 300ULL * 1000000U;
	zzapp_kernel_t kernel;

	sim_start(&g_sim, wide, 2U);
	sim_run(&g_sim, total, TICK_US);
	check_proportional(&g_sim, wide, 2U, total);

	/* 0 is the default of 1; nothing above the bound, no record past the
	 * capacity. */
	CHECK(zzapp_kernel_init(&kernel, g_recs, sizeof(g_recs[0]), 4U) == 0);
	CHECK(zzapp_kernel_set_weight(&kernel, 0U, 0U) == 0);
	CHECK(THREAD(kernel, 0).weight == 0U);
	CHECK(zzapp_kernel_set_weight(&kernel, 0U, ZZAPP_WEIGHT_MAX) == 0);
	CHECK(THREAD(kernel, 0).weight == ZZAPP_WEIGHT_MAX);
	CHECK(zzapp_kernel_set_weight(&kernel, 0U, ZZAPP_WEIGHT_MAX + 1U) == -1);
	CHECK(THREAD(kernel, 0).weight == ZZAPP_WEIGHT_MAX);
	CHECK(zzapp_kernel_set_weight(&kernel, 4U, 1U) == -1);
}

/* An app never given a weight and an app with weight 1 share equally. */
static void test_unset_weight_counts_as_one(void)
{
	const uint64_t total = 20ULL * 1000000U;

	sim_boot(&g_sim, TEST_RECS);
	CHECK(zzapp_kernel_start_app(&g_sim.kernel, 0U) == 0);
	sim_add(&g_sim, 1U, 1U);
	sim_first_dispatch(&g_sim);
	sim_run(&g_sim, total, TICK_US);
	check_share_within(&g_sim, 0U, 1U, 2U, total, 2U * QUANTUM_US);
	check_share_within(&g_sim, 1U, 1U, 2U, total, 2U * QUANTUM_US);
}

/* Equal virtual run times take turns in pid order. */
static void test_equal_weights_rotate_in_pid_order(void)
{
	static const uint32_t same[] = { 1U, 1U, 1U };
	uint32_t round;
	uint32_t pid;

	sim_start(&g_sim, same, 3U);
	CHECK(zzapp_kernel_current_thread() == 0);
	for (round = 0U; round < 20U; round++) {
		for (pid = 0U; pid < 3U; pid++) {
			CHECK(zzapp_kernel_current_thread() == (int)pid);
			sim_step(&g_sim, QUANTUM_US, ZZAPP_KERNEL_DISPATCH_TICK);
		}
	}
}

static uint32_t weight_sum(const uint32_t *weights, uint32_t count)
{
	uint32_t sum = 0U;
	uint32_t i;

	for (i = 0U; i < count; i++)
		sum += weights[i];
	return sum;
}

/* Runs `window_us` and checks each app of `weights` is within `slack_us` of
 * its share. */
static void check_window(sim_t *sim, const uint32_t *weights, uint32_t count,
			 uint64_t window_us, uint64_t slack_us)
{
	uint32_t i;

	sim_clear(sim);
	sim_run(sim, window_us, TICK_US);
	for (i = 0U; i < count; i++)
		check_share_within(sim, i, weights[i], weight_sum(weights, count),
				   window_us, slack_us);
}

/* The window after a wake or a join, in which each other app has to run. */
static void check_others_run_early(sim_t *sim, uint32_t newcomer,
				   const uint32_t *weights, uint32_t count,
				   uint64_t early_us)
{
	uint32_t i;
	uint32_t sum = weight_sum(weights, count);

	sim_clear(sim);
	sim_run(sim, early_us, TICK_US);
	for (i = 0U; i < count; i++) {
		uint64_t wanted;

		if (i == newcomer)
			continue;
		/* Half of the share is enough to show the app was not
		 * starved; the newcomer's credit and the rotation cost the
		 * rest. */
		wanted = early_us * weights[i] / sum / 2U;
		if (sim->ran_us[i] < wanted) {
			printf("app %u starved after the newcomer: ran %llu us, "
			       "wanted %llu\n", (unsigned)i,
			       (unsigned long long)sim->ran_us[i],
			       (unsigned long long)wanted);
			CHECK(0);
		}
	}
}

/* (b) An app that was blocked for a minute comes back to its share, no more,
 * and the others keep theirs. */
static void test_wake_after_long_block(void)
{
	static const uint32_t equal[] = { 1U, 1U, 1U };
	static const uint32_t heavy[] = { 1U, 1U, 4U };
	const uint64_t window = 3ULL * 1000000U;
	const uint64_t slack = 3U * QUANTUM_US;

	sim_start(&g_sim, equal, 3U);
	sim_run(&g_sim, 1000000U, TICK_US);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 2U) == 0);
	sim_run(&g_sim, 60ULL * 1000000U, TICK_US);
	CHECK(THREAD(g_sim.kernel, 2U).state == ZZAPP_THREAD_BLOCKED);
	CHECK(zzapp_kernel_wake(&g_sim.kernel, 2U, ZZAPP_WAKE_READY) == 0);
	check_others_run_early(&g_sim, 2U, equal, 3U, 60000U);
	check_window(&g_sim, equal, 3U, window, slack);

	/* A heavier waker is held to its own share the same way. */
	sim_start(&g_sim, heavy, 3U);
	sim_run(&g_sim, 1000000U, TICK_US);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 2U) == 0);
	sim_run(&g_sim, 60ULL * 1000000U, TICK_US);
	CHECK(zzapp_kernel_wake(&g_sim.kernel, 2U, ZZAPP_WAKE_READY) == 0);
	check_others_run_early(&g_sim, 2U, heavy, 3U, 60000U);
	check_window(&g_sim, heavy, 3U, window, slack);
}

/* The same for a sleeper the timer wakes at its deadline. */
static void test_wake_after_long_sleep(void)
{
	static const uint32_t equal[] = { 1U, 1U, 1U };
	const uint64_t window = 3ULL * 1000000U;
	uint64_t guard;

	sim_start(&g_sim, equal, 3U);
	sim_run(&g_sim, 1000000U, TICK_US);
	CHECK(zzapp_kernel_sleep(&g_sim.kernel, 2U,
				 zzapp_kernel_now(&g_sim.kernel) + 60000U) == 0);
	for (guard = 0U; THREAD(g_sim.kernel, 2U).state == ZZAPP_THREAD_SLEEPING &&
	     guard < 100000U; guard++)
		sim_step(&g_sim, TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(THREAD(g_sim.kernel, 2U).state == ZZAPP_THREAD_RUNNABLE);
	CHECK(THREAD(g_sim.kernel, 2U).wake_reason == ZZAPP_WAKE_TIMEOUT);
	check_others_run_early(&g_sim, 2U, equal, 3U, 60000U);
	check_window(&g_sim, equal, 3U, window, 3U * QUANTUM_US);
}

/* However long it was away, and at whatever weight, a woken thread is never
 * more than one weight-1 quantum behind the floor, and a wake never lowers
 * its value: it takes the larger of its own and the floor less the credit. */
static void test_wake_never_leaves_more_than_the_credit(void)
{
	static const uint32_t weights[] = { 1U, 4U, ZZAPP_WEIGHT_MAX };
	static const uint64_t sleeps[] = { 10000ULL, 1000000ULL, 60000000ULL };
	unsigned wi;
	unsigned si;

	for (wi = 0U; wi < 3U; wi++) {
		for (si = 0U; si < 3U; si++) {
			uint32_t pair[2];
			uint64_t before;
			uint64_t floor_vr;
			uint64_t lowest;
			uint64_t after;

			pair[0] = 1U;
			pair[1] = weights[wi];
			sim_start(&g_sim, pair, 2U);
			sim_run(&g_sim, 1000000U, TICK_US);
			CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
			before = THREAD(g_sim.kernel, 1U).vruntime;
			sim_run(&g_sim, sleeps[si], TICK_US);
			floor_vr = THREAD(g_sim.kernel, 0U).vruntime;
			CHECK(zzapp_kernel_wake(&g_sim.kernel, 1U,
						ZZAPP_WAKE_READY) == 0);
			after = THREAD(g_sim.kernel, 1U).vruntime;
			lowest = floor_vr > WAKE_CREDIT ? floor_vr - WAKE_CREDIT : 0U;
			CHECK(after >= before);
			CHECK(after + WAKE_CREDIT >= floor_vr);
			CHECK(after == (before > lowest ? before : lowest));
		}
	}
}

/* A short sleeper keeps what it earned: waking brings it back no further
 * than where it left. */
static void test_wake_keeps_a_larger_virtual_time(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	uint64_t before;

	sim_start(&g_sim, pair, 2U);
	sim_run(&g_sim, 100000U, TICK_US);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
	THREAD(g_sim.kernel, 1U).vruntime += 500000ULL * ZZAPP_KERNEL_VRUNTIME_SCALE;
	before = THREAD(g_sim.kernel, 1U).vruntime;
	CHECK(zzapp_kernel_wake(&g_sim.kernel, 1U, ZZAPP_WAKE_READY) == 0);
	CHECK(THREAD(g_sim.kernel, 1U).vruntime == before);
}

/* (c) Parked and blocked apps are skipped: they run nothing and are charged
 * nothing. */
static void test_parked_apps_get_nothing(void)
{
	static const uint32_t three[] = { 1U, 1U, 1U };
	const uint64_t total = 10ULL * 1000000U;
	uint64_t blocked_vr;
	uint64_t sleeping_vr;

	sim_boot(&g_sim, TEST_RECS);
	sim_add(&g_sim, 0U, three[0]);
	sim_add(&g_sim, 1U, three[1]);
	sim_add(&g_sim, 2U, three[2]);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
	CHECK(zzapp_kernel_sleep(&g_sim.kernel, 2U,
				 zzapp_kernel_now(&g_sim.kernel) + 1000000U) == 0);
	blocked_vr = THREAD(g_sim.kernel, 1U).vruntime;
	sleeping_vr = THREAD(g_sim.kernel, 2U).vruntime;
	sim_first_dispatch(&g_sim);
	sim_run(&g_sim, total, TICK_US);
	CHECK(g_sim.ran_us[0] == total);
	CHECK(g_sim.ran_us[1] == 0U && g_sim.ran_us[2] == 0U);
	CHECK(THREAD(g_sim.kernel, 1U).user_ticks == 0U);
	CHECK(THREAD(g_sim.kernel, 2U).user_ticks == 0U);
	CHECK(THREAD(g_sim.kernel, 1U).vruntime == blocked_vr);
	CHECK(THREAD(g_sim.kernel, 2U).vruntime == sleeping_vr);
	/* A record that was never started is not on the run list. */
	CHECK(THREAD(g_sim.kernel, 3U).state == ZZAPP_THREAD_STOPPED);
	CHECK(THREAD(g_sim.kernel, 3U).user_ticks == 0U);
	CHECK(zzapp_kernel_run_count(&g_sim.kernel) == 3U);

	/* With every app parked the core idles. */
	CHECK(zzapp_kernel_block(&g_sim.kernel, 0U) == 0);
	sim_step(&g_sim, TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_apps_runnable(&g_sim.kernel) == 0);
}

/* (d) An app that starts late joins at the others' virtual time: it neither
 * waits for the others to catch up with an empty history nor runs alone to
 * make up for the time it was not there. */
static void test_late_join(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	static const uint32_t trio[] = { 1U, 1U, 1U };
	static const uint32_t heavy[] = { 1U, 1U, 2U };
	const uint64_t window = 3ULL * 1000000U;
	const uint64_t slack = 3U * QUANTUM_US;

	sim_start(&g_sim, pair, 2U);
	sim_run(&g_sim, 10ULL * 1000000U, TICK_US);
	sim_add(&g_sim, 2U, 1U);
	check_others_run_early(&g_sim, 2U, trio, 3U, 60000U);
	check_window(&g_sim, trio, 3U, window, slack);

	sim_start(&g_sim, pair, 2U);
	sim_run(&g_sim, 10ULL * 1000000U, TICK_US);
	sim_add(&g_sim, 2U, 2U);
	check_others_run_early(&g_sim, 2U, heavy, 3U, 60000U);
	check_window(&g_sim, heavy, 3U, window, slack);
}

/* With nothing runnable a new app starts at the floor the scheduler kept, and
 * not at zero. */
static void test_join_into_an_empty_run_set_starts_at_the_floor(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	uint64_t floor_vr;

	sim_start(&g_sim, pair, 2U);
	sim_run(&g_sim, 2ULL * 1000000U, TICK_US);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 0U) == 0);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
	sim_step(&g_sim, TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_apps_runnable(&g_sim.kernel) == 0);
	floor_vr = g_sim.kernel.vfloor;
	CHECK(floor_vr > 0U);
	sim_add(&g_sim, 2U, 1U);
	CHECK(THREAD(g_sim.kernel, 2U).vruntime == floor_vr);
}

static void sim_run_for(sim_t *sim, uint64_t us);

/* (e) A yield sends the app behind a runnable peer that is entitled to the
 * core, for the next pick, even when the yielder's virtual run time is the
 * smallest. A peer is entitled when its value is not above the yielder's by
 * more than the wake granularity at the peer's weight. */
static void test_yield_goes_behind_peers(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	int i;

	sim_start(&g_sim, pair, 2U);
	/* The peer is a little ahead, within the granularity: it gets the core
	 * although the yielder's value is the smaller. */
	THREAD(g_sim.kernel, 1U).vruntime = 500ULL * ZZAPP_KERNEL_VRUNTIME_SCALE;
	CHECK(zzapp_kernel_current_thread() == 0);
	zzapp_kernel_yield(&g_sim.kernel);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 1U);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 1);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 0U);
	/* Without a yield the smallest runs again. */
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 0);
	/* Yielders in a row alternate, and neither spins on the core. */
	for (i = 0; i < 10; i++) {
		int cur = zzapp_kernel_current_thread();

		zzapp_kernel_yield(&g_sim.kernel);
		sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
		CHECK(zzapp_kernel_current_thread() == 1 - cur);
	}
	/* A yield with no peer runnable keeps the core. */
	CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 0);
	zzapp_kernel_yield(&g_sim.kernel);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 0U);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 0);
}

/* A peer that is not entitled does not get the core from a yield: the yielder
 * is not skipped and keeps its quantum. The limit is the granularity at the
 * peer's weight, in the scale of the lag rule. */
static void test_yield_to_a_peer_that_is_not_entitled_is_nothing(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	static const uint32_t heavy[] = { 1U, 8U };
	uint32_t quantum;

	sim_start(&g_sim, pair, 2U);
	THREAD(g_sim.kernel, 1U).vruntime = 1000000ULL * ZZAPP_KERNEL_VRUNTIME_SCALE;
	quantum = THREAD(g_sim.kernel, 0U).quantum_left;
	zzapp_kernel_yield(&g_sim.kernel);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 0U);
	CHECK(zzapp_kernel_current_thread() == 0);
	CHECK(THREAD(g_sim.kernel, 0U).quantum_left == quantum);
	/* Exactly the granularity ahead still counts, one more does not. */
	THREAD(g_sim.kernel, 1U).vruntime = THREAD(g_sim.kernel, 0U).vruntime +
					    1000ULL * ZZAPP_KERNEL_VRUNTIME_SCALE;
	zzapp_kernel_yield(&g_sim.kernel);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 1U);
	THREAD(g_sim.kernel, 0U).yield_pending = 0U;
	THREAD(g_sim.kernel, 1U).vruntime += 1U;
	zzapp_kernel_yield(&g_sim.kernel);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 0U);

	/* At weight 8 the peer's limit is an eighth of that. */
	sim_start(&g_sim, heavy, 2U);
	THREAD(g_sim.kernel, 1U).vruntime = THREAD(g_sim.kernel, 0U).vruntime +
					    125ULL * ZZAPP_KERNEL_VRUNTIME_SCALE;
	zzapp_kernel_yield(&g_sim.kernel);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 1U);
	THREAD(g_sim.kernel, 0U).yield_pending = 0U;
	THREAD(g_sim.kernel, 1U).vruntime += ZZAPP_KERNEL_VRUNTIME_SCALE;
	zzapp_kernel_yield(&g_sim.kernel);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 0U);
}

/* An app that yields after every millisecond goes behind its peer each time,
 * so it runs less than the peer, but it keeps running and the peer is not
 * starved either. */
static void test_yielding_peer_does_not_starve_the_other(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	const uint64_t total = 10ULL * 1000000U;
	uint64_t done;

	sim_start(&g_sim, pair, 2U);
	for (done = 0U; done < total; done += TICK_US) {
		/* App 0 gives the core back after every millisecond, app 1
		 * runs its quantum. */
		if (zzapp_kernel_current_thread() == 0) {
			zzapp_kernel_yield(&g_sim.kernel);
			sim_step(&g_sim, TICK_US, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
		} else {
			sim_step(&g_sim, TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
		}
	}
	CHECK(g_sim.ran_us[0] >= total / 10U);
	CHECK(g_sim.ran_us[1] >= total / 2U);
	CHECK(g_sim.ran_us[0] + g_sim.ran_us[1] == total);
}

/* Apps that run for a while and yield: `run0`/`run1` microseconds of the
 * run and then a yield, 0 for an app that never yields. */
static void run_yielders(sim_t *sim, uint64_t total_us, uint32_t run0,
			 uint32_t run1)
{
	uint64_t done = 0U;

	while (done < total_us) {
		int cur = zzapp_kernel_current_thread();
		uint32_t us = cur == 0 ? run0 : run1;

		if (us == 0U) {
			sim_step(sim, TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
			done += TICK_US;
		} else {
			sim_run_for(sim, us);
			zzapp_kernel_yield(&sim->kernel);
			sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
			done += us;
		}
	}
}

/* A weight-8 app that runs 1.5 ms and yields, next to a weight-1 spin, keeps
 * its 8/9 share: a yield that goes to a peer far behind its entitlement is
 * not a gift of a quantum. Equal yielders alternate, and a 1:3 pair that
 * both yield keeps its shares. */
static void test_yielding_heavy_app_keeps_its_share(void)
{
	static const uint32_t heavy[] = { 1U, 8U };
	static const uint32_t equal[] = { 1U, 1U };
	static const uint32_t third[] = { 1U, 3U };
	const uint64_t total = 20ULL * 1000000U;
	uint32_t i;

	sim_start(&g_sim, heavy, 2U);
	run_yielders(&g_sim, total, 0U, 1500U);
	if (g_sim.ran_us[1] * 100U < clock_us * 87U)
		printf("weight 8 yielder: ran %llu of %llu us\n",
		       (unsigned long long)g_sim.ran_us[1],
		       (unsigned long long)clock_us);
	CHECK(g_sim.ran_us[1] * 100U >= clock_us * 87U);

	/* Two equal yielders take one pick each. */
	sim_start(&g_sim, equal, 2U);
	for (i = 0U; i < 40U; i++) {
		int cur = zzapp_kernel_current_thread();

		CHECK(cur == (int)(i & 1U));
		sim_run_for(&g_sim, 1000U);
		zzapp_kernel_yield(&g_sim.kernel);
		sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	}

	/* The pair 1:3 with a yield on both sides. */
	sim_start(&g_sim, third, 2U);
	run_yielders(&g_sim, 60ULL * 1000000U, 1000U, 1000U);
	check_proportional(&g_sim, third, 2U, clock_us);
}

/* A yield is spent by the first pick that gives the core to an app, whichever
 * context made the pick. The timer comes between the yield and the SVC return
 * that would dispatch it, the system thread takes the core and then picks the
 * peer: the yielder must be eligible again at once, for the lag rule and the
 * minimum pick, and get its share over a long run. */
static void test_yield_is_spent_across_the_system_thread(void)
{
	static const uint32_t equal[] = { 1U, 1U };
	const uint64_t total = 20ULL * 1000000U;

	sim_start(&g_sim, equal, 2U);
	CHECK(zzapp_kernel_current_thread() == 0);
	zzapp_kernel_yield(&g_sim.kernel);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 1U);
	zzapp_kernel_service_due(&g_sim.kernel);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == -1);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 1);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 0U);
	/* The peer has run for 2 ms: the yielder lags it and takes the core. */
	sim_step(&g_sim, 2000U, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == 0);
	CHECK(THREAD(g_sim.kernel, 0U).yield_pending == 0U);
	sim_clear(&g_sim);
	sim_run(&g_sim, total, TICK_US);
	check_proportional(&g_sim, equal, 2U, total);
}

/* (f) A slice shorter than a millisecond is charged. */
static void test_sub_millisecond_slices_are_charged(void)
{
	static const uint32_t pair[] = { 1U, 3U };
	const uint64_t total = 60ULL * 1000000U;
	uint64_t third;

	sim_start(&g_sim, pair, 2U);
	CHECK(zzapp_kernel_current_thread() == 0);
	sim_step(&g_sim, 400U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(THREAD(g_sim.kernel, 0U).vruntime == 400ULL * ZZAPP_KERNEL_VRUNTIME_SCALE);
	/* No whole millisecond went by: nothing for the tick counters. */
	CHECK(THREAD(g_sim.kernel, 0U).user_ticks == 0U);
	CHECK(zzapp_kernel_current_thread() == 1);
	sim_step(&g_sim, 250U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	third = 250ULL * ZZAPP_KERNEL_VRUNTIME_SCALE / 3U;
	CHECK(THREAD(g_sim.kernel, 1U).vruntime == third);
	CHECK(THREAD(g_sim.kernel, 1U).user_ticks == 0U);

	/* Many slices of a quarter millisecond, as a pair of apps that call the
	 * API all the time make: the shares still follow the weights. */
	sim_start(&g_sim, pair, 2U);
	for (clock_us = 0U; clock_us < total;)
		sim_step(&g_sim, 250U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(g_sim.ran_us[0] + g_sim.ran_us[1] == clock_us);
	check_proportional(&g_sim, pair, 2U, clock_us);

	/* The tick counters still count whole milliseconds across slices. */
	CHECK(THREAD(g_sim.kernel, 0U).user_ticks +
	      THREAD(g_sim.kernel, 1U).user_ticks == clock_us / 1000U);
}

/* (g) The system thread still comes first and the apps keep their shares with
 * service due at every tick. */
static void test_system_thread_first_and_shares_hold(void)
{
	static const uint32_t pair[] = { 1U, 3U };
	const uint64_t total = 60ULL * 1000000U;
	uint64_t done;
	unsigned system_turns = 0U;

	sim_start(&g_sim, pair, 2U);
	for (done = 0U; done < total; done += 5000U) {
		zzapp_kernel_service_due(&g_sim.kernel);
		sim_step(&g_sim, 5000U, ZZAPP_KERNEL_DISPATCH_TICK);
		CHECK(zzapp_kernel_current_thread() == -1);
		if (zzapp_kernel_current_thread() != -1)
			return;
		system_turns++;
		sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
		CHECK(zzapp_kernel_current_thread() >= 0);
	}
	CHECK(system_turns == total / 5000U);
	check_proportional(&g_sim, pair, 2U, total);
}

/* The card's timer tick, and the wake granularity as a run time. The kernel's
 * own constant is checked where it exists. */
#define CARD_TICK_US 5000U
#define GRAN_US 1000U
#ifdef ZZAPP_KERNEL_WAKE_GRAN_US
_Static_assert(ZZAPP_KERNEL_WAKE_GRAN_US == GRAN_US, "test granularity");
#endif

/* A service pass: a tick or the doorbell puts the system thread on the core,
 * it wakes `wake` (a pid, or -1) the way completion service does, and it
 * hands the core back, which is where the next pick is made. */
static void sim_service(sim_t *sim, int wake)
{
	zzapp_kernel_service_due(&sim->kernel);
	sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == -1);
	if (wake >= 0)
		CHECK(zzapp_kernel_wake(&sim->kernel, (uint32_t)wake,
					ZZAPP_WAKE_READY) == 0);
	sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
}

/* The model of an app that calls the API all the time: every
 * g_api_every-th pass finds app g_api_who (-1: whoever has the core) inside
 * an API body, holding the API lock. The pass interrupts it: the scheduler
 * must keep the owner on the core until the call ends, the call ends, and
 * the pending service runs at that SVC exit. g_pass_us is the time between
 * passes. */
static unsigned g_api_every;
static int g_api_who = -1;
static unsigned g_pass_count;
static uint64_t g_pass_us = CARD_TICK_US;

static void sim_pass(sim_t *sim, int wake)
{
	int cur = zzapp_kernel_current_thread();

	g_pass_count++;
	if (g_api_every != 0U && cur >= 0 && (g_api_who < 0 || g_api_who == cur) &&
	    g_pass_count % g_api_every == 0U) {
		CHECK(zzapp_kernel_api_lock(&sim->kernel, (uint32_t)cur) == 0);
		zzapp_kernel_service_due(&sim->kernel);
		sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_TICK);
		CHECK(zzapp_kernel_current_thread() == cur);
		CHECK(zzapp_kernel_api_unlock(&sim->kernel, (uint32_t)cur) == 0);
		sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
		CHECK(zzapp_kernel_current_thread() == -1);
		if (wake >= 0)
			CHECK(zzapp_kernel_wake(&sim->kernel, (uint32_t)wake,
						ZZAPP_WAKE_READY) == 0);
		sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
		return;
	}
	sim_service(sim, wake);
}

/* `us` microseconds pass in the current context; the switch comes later. */
static void sim_run_for(sim_t *sim, uint64_t us)
{
	int cur = zzapp_kernel_current_thread();

	if (cur >= 0)
		sim->ran_us[cur] += us;
	clock_us += us;
}

static uint64_t g_ia_max_delay;
static uint64_t g_ia_wakes;

/* App 0 is CPU-bound at weight 1. App 1, of weight `i_weight`, is the
 * interactive one: it runs `run_us`, blocks on a client, and is woken `gap_us`
 * later by a service pass, over and over. The time from each wake to the
 * app's next run is kept in g_ia_max_delay, the wakes in g_ia_wakes. Time
 * moves in 100 us steps, with a tick every CARD_TICK_US. */
static void run_interactive(sim_t *sim, uint32_t i_weight, uint32_t run_us,
			    uint32_t gap_us, uint64_t total_us)
{
	const uint32_t dt = 100U;
	uint32_t weights[2];
	uint32_t left = run_us;
	uint64_t wake_at = 0U;
	uint64_t woke_at = 0U;
	uint64_t done;
	int blocked = 0;
	int waiting = 0;

	weights[0] = 1U;
	weights[1] = i_weight;
	sim_start(sim, weights, 2U);
	g_ia_max_delay = 0U;
	g_ia_wakes = 0U;
	for (done = 0U; done < total_us; done += dt) {
		if (waiting && zzapp_kernel_current_thread() == 1) {
			if (clock_us - woke_at > g_ia_max_delay)
				g_ia_max_delay = clock_us - woke_at;
			waiting = 0;
		}
		sim_run_for(sim, dt);
		if (zzapp_kernel_current_thread() == 1) {
			left -= left < dt ? left : dt;
			if (left == 0U) {
				CHECK(zzapp_kernel_block(&sim->kernel, 1U) == 0);
				blocked = 1;
				wake_at = clock_us + gap_us;
				left = run_us;
				/* The blocking call hands the core on. */
				sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
			}
		}
		if (blocked && clock_us >= wake_at) {
			blocked = 0;
			sim_pass(sim, 1);
			waiting = 1;
			woke_at = clock_us;
			g_ia_wakes++;
		} else if (clock_us % g_pass_us == 0U) {
			sim_pass(sim, -1);
		}
	}
}

/* What the interactive app asks for is its run time per cycle; what it can
 * have is its weight's share. It gets at least nine tenths of the smaller,
 * and its wake-to-run delay stays within `delay_us`. */
static void check_interactive(uint32_t i_weight, uint32_t run_us,
			      uint32_t gap_us, uint64_t delay_us)
{
	const uint64_t total = 2000000U;
	uint64_t ideal;
	uint64_t share;
	uint64_t demand;

	run_interactive(&g_sim, i_weight, run_us, gap_us, total);
	ideal = total * run_us / (run_us + gap_us);
	share = total * i_weight / (i_weight + 1U);
	demand = ideal < share ? ideal : share;
	if (g_sim.ran_us[1] * 10U < demand * 9U || g_ia_max_delay > delay_us)
		printf("weight %u run %u gap %u: ran %llu us of %llu, delay %llu us, "
		       "preemptions %llu\n", (unsigned)i_weight, (unsigned)run_us,
		       (unsigned)gap_us, (unsigned long long)g_sim.ran_us[1],
		       (unsigned long long)demand,
		       (unsigned long long)g_ia_max_delay,
		       (unsigned long long)g_sim.preemptions);
	CHECK(g_sim.ran_us[1] * 10U >= demand * 9U);
	CHECK(g_ia_max_delay <= delay_us);
	CHECK(g_sim.ran_us[0] + g_sim.ran_us[1] == total);
	/* The spinner keeps what the interactive app cannot have. */
	if (ideal >= share)
		CHECK(g_sim.ran_us[0] * 10U >= (total - share) * 9U);
}

/* An app that blocks on its client several times a frame gets the core back
 * when its wake is served, not after the rest of the spinner's quantum. */
static void test_interactive_app_runs_when_woken(void)
{
	/* Wants 91 percent of the core, can have half of it. */
	check_interactive(1U, 1000U, 100U, CARD_TICK_US);
	/* Wants 91 percent, can have eight ninths of it. */
	check_interactive(8U, 1000U, 100U, CARD_TICK_US);
	/* Wants a sixth of the core: all of it, and at once. */
	check_interactive(1U, 200U, 1000U, 100U);
	check_interactive(8U, 200U, 1000U, 100U);
}

/* App 1 loops on synchronous block-store calls (issues #464, #469): it runs
 * 100 us, posts a request and parks. 100 us later (core 0's poll) the
 * doorbell asks for the system thread, which, once on the core, does job_us
 * of work for app 1 between zzapp_kernel_work_begin and _end and wakes it.
 * A tick every CARD_TICK_US marks service due, as the card's timer does; a
 * service pass outside the work takes no time. App 0 spins. Time moves in
 * 100 us steps. While each job runs, app 1's virtual run time grows by the
 * job's own run time and nothing else: the time app 0 ran in between is
 * app 0's. Returns app 0's run during the jobs and the jobs' wall time. */
static void run_block_io(sim_t *sim, uint64_t total_us, uint64_t job_us,
			 uint64_t *a_in_jobs, uint64_t *job_wall,
			 uint64_t *job_run)
{
	static const uint32_t pair[] = { 1U, 1U };
	const uint64_t dt = 100U;
	uint64_t b_left = 100U;
	uint64_t post_at = 0U;
	uint64_t work_left = 0U;
	uint64_t job_start = 0U;
	uint64_t vr_start = 0U;
	int parked = 0;
	int pending = 0;
	int in_work = 0;

	sim_start(sim, pair, 2U);
	*a_in_jobs = 0U;
	*job_wall = 0U;
	*job_run = 0U;
	while (clock_us < total_us) {
		int cur = zzapp_kernel_current_thread();

		sim_run_for(sim, dt);
		if (in_work && cur == 0)
			*a_in_jobs += dt;
		if (cur == 1) {
			b_left -= dt;
			if (b_left == 0U) {
				CHECK(zzapp_kernel_block(&sim->kernel, 1U) == 0);
				sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
				parked = 1;
				post_at = clock_us + 100U;
				b_left = 100U;
			}
		} else if (cur == -1 && in_work) {
			*job_run += dt;
			work_left -= dt;
			if (work_left == 0U) {
				zzapp_kernel_work_end(&sim->kernel);
				CHECK(THREAD(sim->kernel, 1U).vruntime - vr_start ==
				      job_us * ZZAPP_KERNEL_VRUNTIME_SCALE);
				*job_wall += clock_us - job_start;
				in_work = 0;
				CHECK(zzapp_kernel_wake(&sim->kernel, 1U,
							ZZAPP_WAKE_READY) == 0);
				sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
			}
		}
		if (parked && clock_us >= post_at) {
			parked = 0;
			pending = 1;
			sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_DOORBELL);
		}
		if (clock_us % CARD_TICK_US == 0U) {
			zzapp_kernel_service_due(&sim->kernel);
			sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_TICK);
		}
		if (zzapp_kernel_current_thread() == -1 && !in_work) {
			if (pending) {
				pending = 0;
				in_work = 1;
				work_left = job_us;
				job_start = clock_us;
				vr_start = THREAD(sim->kernel, 1U).vruntime;
				zzapp_kernel_work_begin(&sim->kernel, 1U);
			} else {
				sim_step(sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
			}
		}
	}
}

/* Short jobs, as 4 KiB transfers make: the spinner keeps half of the core,
 * and the block app with its transfers the other half (issue #464). */
static void test_block_io_app_does_not_starve_a_spinner(void)
{
	const uint64_t total = 4ULL * 1000000U;
	uint64_t a_in_jobs;
	uint64_t job_wall;
	uint64_t job_run;
	uint64_t b_share;

	run_block_io(&g_sim, total, 1700U, &a_in_jobs, &job_wall, &job_run);
	b_share = g_sim.ran_us[1] + job_run;
	if (g_sim.ran_us[0] * 100U < clock_us * 45U ||
	    b_share * 100U < clock_us * 45U)
		printf("spinner %llu us, block app %llu us + %llu us of jobs, "
		       "of %llu us\n", (unsigned long long)g_sim.ran_us[0],
		       (unsigned long long)g_sim.ran_us[1],
		       (unsigned long long)job_run,
		       (unsigned long long)clock_us);
	CHECK(g_sim.ran_us[0] * 100U >= clock_us * 45U);
	CHECK(b_share * 100U >= clock_us * 45U);
}

/* One job that takes a second, as an SD card does now and then: the spinner
 * still gets its half while it runs, not the service floor (issue #469). */
static void test_long_block_job_shares_the_core(void)
{
	uint64_t a_in_jobs;
	uint64_t job_wall;
	uint64_t job_run;

	run_block_io(&g_sim, 6ULL * 1000000U, 1000000U, &a_in_jobs, &job_wall,
		     &job_run);
	if (a_in_jobs * 100U < job_wall * 40U)
		printf("spinner %llu us of %llu us of jobs\n",
		       (unsigned long long)a_in_jobs,
		       (unsigned long long)job_wall);
	CHECK(job_wall != 0U);
	CHECK(a_in_jobs * 100U >= job_wall * 40U);
	/* Work for nobody charges nobody and gives way to nobody. */
	CHECK(THREAD(g_sim.kernel, 5U).vruntime == 0U);
}

/* A thread kept off the core by the API lock is owed that time: its wake
 * keeps its virtual run time. A block on anything else is clamped. */
static void test_lock_wait_keeps_its_credit(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	uint64_t vr;
	int i;

	sim_start(&g_sim, pair, 2U);
	CHECK(zzapp_kernel_current_thread() == 0);
	CHECK(zzapp_kernel_api_lock(&g_sim.kernel, 0U) == 0);
	CHECK(zzapp_kernel_api_lock(&g_sim.kernel, 1U) == -1);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
	vr = THREAD(g_sim.kernel, 1U).vruntime;
	for (i = 0; i < 200; i++)
		sim_step(&g_sim, CARD_TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == 0);
	CHECK(zzapp_kernel_api_unlock(&g_sim.kernel, 0U) == 0);
	CHECK(THREAD(g_sim.kernel, 1U).state == ZZAPP_THREAD_RUNNABLE);
	CHECK(THREAD(g_sim.kernel, 1U).vruntime == vr);
	CHECK(THREAD(g_sim.kernel, 0U).vruntime - vr >=
	      900000ULL * ZZAPP_KERNEL_VRUNTIME_SCALE);
	/* The waiter has the lock next. */
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 1);
	CHECK(zzapp_kernel_api_lock(&g_sim.kernel, 1U) == 0);
	CHECK(zzapp_kernel_api_unlock(&g_sim.kernel, 1U) == 0);

	sim_start(&g_sim, pair, 2U);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
	for (i = 0; i < 200; i++)
		sim_step(&g_sim, CARD_TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_wake(&g_sim.kernel, 1U, ZZAPP_WAKE_READY) == 0);
	CHECK(THREAD(g_sim.kernel, 1U).vruntime ==
	      THREAD(g_sim.kernel, 0U).vruntime - WAKE_CREDIT);
}

/* Runnable peers do not swap faster than the granularity: with a service pass
 * every 100 us, two CPU-bound apps change places at most once per millisecond
 * of run time, and keep their shares. */
static void test_runnable_peers_swap_once_per_granularity(void)
{
	static const uint32_t equal[] = { 1U, 1U };
	static const uint32_t unequal[] = { 1U, 8U };
	const uint64_t total = 4ULL * 1000000U;
	uint64_t done;

	sim_start(&g_sim, equal, 2U);
	for (done = 0U; done < total; done += 100U) {
		sim_run_for(&g_sim, 100U);
		sim_service(&g_sim, -1);
	}
	CHECK(g_sim.preemptions <= total / GRAN_US + 1U);
	check_proportional(&g_sim, equal, 2U, total);

	sim_start(&g_sim, unequal, 2U);
	for (done = 0U; done < total; done += 100U) {
		sim_run_for(&g_sim, 100U);
		sim_service(&g_sim, -1);
	}
	CHECK(g_sim.preemptions <= total / GRAN_US + 1U);
	check_proportional(&g_sim, unequal, 2U, total);
}

/* Two apps that wake each other: each runs 100 us, blocks and has the other
 * woken by the service pass. Every change of app is the blocking one: the
 * wake takes the core from nobody, so there is no extra switch. */
static void test_mutual_wake_does_not_ping_pong(void)
{
	const uint32_t cycles = 5000U;
	uint32_t i;

	sim_boot(&g_sim, TEST_RECS);
	sim_add(&g_sim, 0U, 1U);
	sim_add(&g_sim, 1U, 1U);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
	sim_first_dispatch(&g_sim);
	CHECK(zzapp_kernel_current_thread() == 0);
	for (i = 0U; i < cycles; i++) {
		int cur = zzapp_kernel_current_thread();
		int other = 1 - cur;

		CHECK(cur == (int)(i & 1U));
		sim_run_for(&g_sim, 100U);
		CHECK(zzapp_kernel_block(&g_sim.kernel, (uint32_t)cur) == 0);
		sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
		sim_service(&g_sim, other);
	}
	CHECK(g_sim.preemptions == 0U);
	CHECK(g_sim.switches == cycles);
	CHECK(g_sim.ran_us[0] + g_sim.ran_us[1] == (uint64_t)cycles * 100U);
}

/* A chatty app next to a spinner takes the core at its wakes and nowhere
 * else: it never causes more switches than it has wakes. */
static void test_chatty_app_preempts_once_per_wake(void)
{
	run_interactive(&g_sim, 1U, 100U, 100U, 2000000U);
	CHECK(g_ia_wakes > 1000U);
	CHECK(g_sim.preemptions <= g_ia_wakes + 1U);
	CHECK(g_sim.switches <= 2U * g_ia_wakes + 2U);
	CHECK(g_ia_max_delay <= CARD_TICK_US);
}

/* The time from a wake until each other app has the core again. Apps 0 and 1
 * are CPU-bound at weight 1, app 2 has weight `w`, sleeps while they run, and
 * is woken by a service pass. The first of the others to run has been at the
 * floor, the waker comes back at most one weight-1 quantum below it and its
 * value rises 1/w as fast, so the others wait for w * 5 ms of the waker's run
 * time, plus the pick that ends its quantum. An app that was a quantum ahead
 * of the floor waits for another w * 5 ms. */
static void measure_wake_delays(uint32_t w, uint64_t *first_us, uint64_t *second_us)
{
	uint32_t weights[3];
	uint64_t t0;
	uint64_t seen_at[2] = { 0U, 0U };
	int seen[2] = { 0, 0 };
	int waker_ran = 0;
	uint64_t i;

	weights[0] = 1U;
	weights[1] = 1U;
	weights[2] = w;
	sim_start(&g_sim, weights, 3U);
	sim_run(&g_sim, 2000000U, TICK_US);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 2U) == 0);
	sim_run(&g_sim, 4000000U, TICK_US);
	t0 = clock_us;
	sim_service(&g_sim, 2);
	for (i = 0U; i < 4000U && !(seen[0] && seen[1]); i++) {
		int cur = zzapp_kernel_current_thread();

		if (cur == 2)
			waker_ran = 1;
		else if (cur >= 0 && waker_ran && !seen[cur]) {
			seen[cur] = 1;
			seen_at[cur] = clock_us - t0;
		}
		sim_step(&g_sim, TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
	}
	CHECK(waker_ran && seen[0] && seen[1]);
	*first_us = seen_at[0] < seen_at[1] ? seen_at[0] : seen_at[1];
	*second_us = seen_at[0] < seen_at[1] ? seen_at[1] : seen_at[0];
}

/* After a weight-w app wakes, the app at the floor runs again within
 * w * 5 ms + one quantum, and any other CPU-bound weight-1 app within
 * 2 * w * 5 ms + one quantum and one tick. At weight 256 that is 1.28 s for
 * the first, which is its 99.6 % share at work: measured 1280 ms and 1542 ms. */
static void test_heavy_wake_returns_the_core_in_bounded_time(void)
{
	static const uint32_t weights[] = { 1U, 2U, 8U, 64U, ZZAPP_WEIGHT_MAX };
	unsigned i;

	for (i = 0U; i < 5U; i++) {
		uint32_t w = weights[i];
		uint64_t first;
		uint64_t second;

		measure_wake_delays(w, &first, &second);
		if (w == ZZAPP_WEIGHT_MAX)
			printf("weight %u waker: first other runs after %llu us, "
			       "second after %llu us\n", (unsigned)w,
			       (unsigned long long)first, (unsigned long long)second);
		CHECK(first <= (uint64_t)w * QUANTUM_US + QUANTUM_US);
		CHECK(second <= 2ULL * w * QUANTUM_US + QUANTUM_US + TICK_US);
	}
}

/* The long-run shares do not move for the credit. */
static void test_shares_hold_with_a_heavy_sleeper(void)
{
	static const uint32_t weights[] = { 1U, 1U, 8U };
	const uint64_t total = 120ULL * 1000000U;
	uint64_t done;

	sim_start(&g_sim, weights, 3U);
	for (done = 0U; done < total; done += TICK_US) {
		/* The heavy app blocks for 2 ms every 100 ms. */
		if (done % 100000U == 0U && done != 0U &&
		    THREAD(g_sim.kernel, 2U).state == ZZAPP_THREAD_RUNNABLE)
			CHECK(zzapp_kernel_block(&g_sim.kernel, 2U) == 0);
		if (done % 100000U == 2000U &&
		    THREAD(g_sim.kernel, 2U).state == ZZAPP_THREAD_BLOCKED)
			sim_service(&g_sim, 2);
		sim_step(&g_sim, TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
	}
	/* It was parked 2 % of the time, so its share is its demand. */
	CHECK(abs_diff(g_sim.ran_us[2], total * 8U / 10U * 98U / 100U) * 50U <=
	      total * 8U / 10U);
	CHECK(abs_diff(g_sim.ran_us[0], g_sim.ran_us[1]) <= 2U * QUANTUM_US);
	CHECK(g_sim.ran_us[0] + g_sim.ran_us[1] + g_sim.ran_us[2] == total);
}

/* An interactive weight-8 app (runs 5 ms, blocks 0.1 ms, woken by a doorbell
 * pass) next to a weight-1 spin gets its 8/9 share; the wake no longer clamps
 * away what the spin's quantum overran. At weight 1 it keeps half. */
static void test_heavy_interactive_app_gets_its_share(void)
{
	const uint64_t total = 20ULL * 1000000U;

	run_interactive(&g_sim, 8U, 5000U, 100U, total);
	if (g_sim.ran_us[1] * 100U < total * 87U)
		printf("weight 8: ran %llu of %llu us\n",
		       (unsigned long long)g_sim.ran_us[1],
		       (unsigned long long)total);
	CHECK(g_sim.ran_us[1] * 100U >= total * 87U);
	CHECK(g_ia_max_delay <= CARD_TICK_US);
#if ZZAPP_PERF_COUNTERS
	{
		zzapp_sched_acct_t a;

		CHECK(zzapp_kernel_sched_snapshot(&g_sim.kernel, 1U, &a) == 0);
		CHECK(a.wakes > 1000U && a.clamps * 100U <= a.wakes);
	}
#endif
	run_interactive(&g_sim, 1U, 5000U, 100U, total);
	CHECK(g_sim.ran_us[1] * 100U >= total * 45U &&
	      g_sim.ran_us[1] * 100U <= total * 55U);
}

static void api_model_begin(unsigned every, int who, uint64_t pass_us)
{
	g_api_every = every;
	g_api_who = who;
	g_pass_count = 0U;
	g_pass_us = pass_us;
}

static void api_model_end(void)
{
	g_api_every = 0U;
	g_api_who = -1;
	g_pass_us = CARD_TICK_US;
}

/* A spin that is inside an API body (lock held) at a quarter of the passes,
 * with a pass every millisecond, does not take more than its share: the
 * scheduler keeps it on the core to finish the call, the call ends within
 * the pass, and the pick after it follows the virtual run time. A weight-8
 * compute app and a weight-8 interactive app keep 87 %, and two CPU-bound
 * apps that both call the API keep their 1:3 shares. */
static void test_api_calling_spin_does_not_take_the_core(void)
{
	static const uint32_t pair[] = { 1U, 3U };
	const uint64_t total = 20ULL * 1000000U;
	uint64_t done;

	api_model_begin(4U, 0, 1000U);
	run_interactive(&g_sim, 8U, 2000000000U, 100U, total);
	if (g_sim.ran_us[1] * 100U < total * 87U)
		printf("weight 8 compute: ran %llu of %llu us\n",
		       (unsigned long long)g_sim.ran_us[1], (unsigned long long)total);
	CHECK(g_sim.ran_us[1] * 100U >= total * 87U);
#if ZZAPP_PERF_COUNTERS
	{
		zzapp_sched_acct_t spin;

		CHECK(zzapp_kernel_sched_snapshot(&g_sim.kernel, 0U, &spin) == 0);
		/* The model does put the spin inside API bodies at passes. */
		CHECK(spin.why[ZZAPP_PICK_OWNER] > 100U);
	}
#endif

	api_model_begin(4U, 0, 1000U);
	run_interactive(&g_sim, 8U, 5000U, 100U, total);
	if (g_sim.ran_us[1] * 100U < total * 87U)
		printf("weight 8 interactive: ran %llu of %llu us\n",
		       (unsigned long long)g_sim.ran_us[1], (unsigned long long)total);
	CHECK(g_sim.ran_us[1] * 100U >= total * 87U);

	api_model_begin(4U, -1, 1000U);
	sim_start(&g_sim, pair, 2U);
	for (done = 0U; done < total; done += 100U) {
		sim_run_for(&g_sim, 100U);
		if (clock_us % g_pass_us == 0U)
			sim_pass(&g_sim, -1);
	}
	check_proportional(&g_sim, pair, 2U, total);
	api_model_end();
}

#if ZZAPP_PERF_COUNTERS
static zzapp_sched_acct_t sched_of(sim_t *sim, uint32_t pid)
{
	zzapp_sched_acct_t a;

	CHECK(zzapp_kernel_sched_snapshot(&sim->kernel, pid, &a) == 0);
	return a;
}

static uint64_t sched_total(const zzapp_sched_acct_t *a)
{
	uint64_t total = a->run_us + a->wait_sys_us + a->wait_app_us;
	uint32_t kind;

	for (kind = 0U; kind < ZZAPP_KERNEL_PARK_KINDS; kind++)
		total += a->park_us[kind];
	return total;
}

/* A scripted run of two apps with every split known (times in us):
 *   0..5000      A runs its quantum, B waits behind it
 *   5000..7000   B runs, then the tick calls the system thread
 *   7000..8500   system pass: both apps wait behind it
 *   8500..11500  B finishes its quantum, A waits behind it
 *   11500..12500 A runs, then parks on a file
 *   12500..24500 B runs alone; A is parked
 *   24500        a pass wakes A, 12 ms behind B: the wake raises its virtual
 *                run time by 6 ms, and A takes the core from B
 *   24500..27500 A runs.
 * Every app's time is in exactly one of run, wait or park. */
static void test_sched_counters_split_the_time(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	zzapp_sched_acct_t a, b;

	sim_start(&g_sim, pair, 2U);
	sim_step(&g_sim, 5000U, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == 1);
	zzapp_kernel_service_due(&g_sim.kernel);
	sim_step(&g_sim, 2000U, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == -1);
	sim_step(&g_sim, 1500U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 1);
	sim_step(&g_sim, 3000U, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == 0);
	sim_run_for(&g_sim, 1000U);
	zzapp_kernel_park_kind(&g_sim.kernel, 0U, 1U);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 0U) == 0);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 1);
	sim_run(&g_sim, 12000U, TICK_US);
	sim_service(&g_sim, 0);
	CHECK(zzapp_kernel_current_thread() == 0);
	sim_step(&g_sim, 3000U, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == 0);
	CHECK(clock_us == 27500U);

	a = sched_of(&g_sim, 0U);
	CHECK(a.run_us == 9000U);
	CHECK(a.wait_sys_us == 1500U && a.wait_app_us == 5000U);
	CHECK(a.picks == 3U);
	CHECK(a.preempt[ZZAPP_PREEMPT_SYSTEM] == 0U &&
	      a.preempt[ZZAPP_PREEMPT_LAG] == 0U &&
	      a.preempt[ZZAPP_PREEMPT_QUANTUM] == 1U &&
	      a.preempt[ZZAPP_PREEMPT_OTHER] == 0U);
	CHECK(a.park_us[1] == 12000U && a.park_n[1] == 1U);
	CHECK(a.park_n[0] == 0U && a.park_n[ZZAPP_KERNEL_PARK_SLEEP] == 0U);
	CHECK(a.wakes == 1U && a.clamps == 1U);
	CHECK(a.clamp_vr == 6000ULL * ZZAPP_KERNEL_VRUNTIME_SCALE);
	CHECK(a.deferrals == 0U);
	CHECK(sched_total(&a) == clock_us);

	b = sched_of(&g_sim, 1U);
	CHECK(b.run_us == 17000U);
	CHECK(b.wait_sys_us == 1500U && b.wait_app_us == 9000U);
	CHECK(b.picks == 3U);
	CHECK(b.preempt[ZZAPP_PREEMPT_SYSTEM] == 2U &&
	      b.preempt[ZZAPP_PREEMPT_LAG] == 1U &&
	      b.preempt[ZZAPP_PREEMPT_QUANTUM] == 1U &&
	      b.preempt[ZZAPP_PREEMPT_OTHER] == 0U);
	CHECK(b.wakes == 0U && b.clamps == 0U && b.clamp_vr == 0U);
	CHECK(b.park_n[1] == 0U);
	CHECK(sched_total(&b) == clock_us);
	/* The counters start over with the app. */
	CHECK(zzapp_kernel_start_app(&g_sim.kernel, 2U) == 0);
	b = sched_of(&g_sim, 2U);
	CHECK(b.run_us == 0U && b.picks == 0U && b.wakes == 0U);
}

/* The park causes: a wait kind the services named, a block with none (the API
 * lock) and a sleep, each with its own total and count. The kind is used by
 * one block only. */
static void test_sched_counters_split_parks_by_cause(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	zzapp_sched_acct_t a;
	int guard;

	sim_start(&g_sim, pair, 2U);
	sim_run_for(&g_sim, 1000U);
	zzapp_kernel_park_kind(&g_sim.kernel, 0U, 5U);		/* flip */
	CHECK(zzapp_kernel_block(&g_sim.kernel, 0U) == 0);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	sim_step(&g_sim, 3000U, ZZAPP_KERNEL_DISPATCH_TICK);
	sim_service(&g_sim, 0);					/* t = 4000 */
	CHECK(zzapp_kernel_current_thread() == 0);
	sim_run_for(&g_sim, 1000U);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 0U) == 0);	/* no kind: lock */
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	sim_step(&g_sim, 2000U, ZZAPP_KERNEL_DISPATCH_TICK);
	sim_service(&g_sim, 0);					/* t = 7000 */
	CHECK(zzapp_kernel_current_thread() == 0);
	sim_run_for(&g_sim, 500U);
	CHECK(zzapp_kernel_sleep(&g_sim.kernel, 0U,
				 zzapp_kernel_now(&g_sim.kernel) + 3U) == 0);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);	/* t = 7500 */
	for (guard = 0; guard < 100 &&
	     THREAD(g_sim.kernel, 0U).state == ZZAPP_THREAD_SLEEPING; guard++)
		sim_step(&g_sim, TICK_US, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(clock_us == 10500U);

	a = sched_of(&g_sim, 0U);
	CHECK(a.park_us[5] == 3000U && a.park_n[5] == 1U);
	CHECK(a.park_us[0] == 2000U && a.park_n[0] == 1U);
	CHECK(a.park_us[ZZAPP_KERNEL_PARK_SLEEP] == 3000U &&
	      a.park_n[ZZAPP_KERNEL_PARK_SLEEP] == 1U);
	CHECK(a.wakes == 3U);
	CHECK(sched_total(&a) == clock_us);
}

/* Timeout wakes found by a dispatch have the same timestamp as the pick.
 * Let time pass between clock reads inside the switch, as on the card. */
static void test_sched_counters_timestamp_timeout_wakes(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	uint64_t run_us = 0U, park_us = 0U, peer_us = 0U;
	unsigned i;

	sim_start(&g_sim, pair, 2U);
	for (i = 1U; i <= 8U; i++) {
		zzapp_sched_acct_t a, b;
		uint64_t start_us = g_sim.kernel.slice_started_us;
		uint64_t park_start_us, wake_us;

		sim_run_for(&g_sim, 137U);
		park_start_us = clock_us;
		CHECK(zzapp_kernel_sleep(&g_sim.kernel, 0U,
					 g_sim.kernel.now + 2U) == 0);
		sim_step(&g_sim, 11U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
		CHECK(zzapp_kernel_current_thread() == 1);
		CHECK(THREAD(g_sim.kernel, 0U).state == ZZAPP_THREAD_SLEEPING);
		wake_us = clock_us + 2000U;
		clock_read_step_us = 7U;
		sim_step(&g_sim, 2000U, ZZAPP_KERNEL_DISPATCH_TICK);
		clock_read_step_us = 0U;
		CHECK(zzapp_kernel_current_thread() == 0);
		CHECK(THREAD(g_sim.kernel, 0U).wake_reason == ZZAPP_WAKE_TIMEOUT);

		run_us += park_start_us - start_us;
		park_us += wake_us - park_start_us;
		peer_us += 2000U;
		a = sched_of(&g_sim, 0U);
		CHECK(a.run_us == run_us + clock_us - wake_us);
		CHECK(a.wait_app_us == 0U && a.wait_sys_us == 0U);
		CHECK(a.park_us[ZZAPP_KERNEL_PARK_SLEEP] == park_us);
		CHECK(a.park_n[ZZAPP_KERNEL_PARK_SLEEP] == i && a.wakes == i);
		CHECK(sched_total(&a) == clock_us);
		b = sched_of(&g_sim, 1U);
		CHECK(b.run_us == peer_us);
		CHECK(b.wait_app_us == clock_us - peer_us && b.wait_sys_us == 0U);
		CHECK(sched_total(&b) == clock_us);
	}
}

/* A stop between dispatches closes the live wait, park or run, and later
 * dispatches must not add time to the stopped app. */
static void test_sched_counters_close_at_stop(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	zzapp_sched_acct_t a;

	sim_start(&g_sim, pair, 2U);
	sim_run_for(&g_sim, 700U);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
	sim_run_for(&g_sim, 300U);
	CHECK(zzapp_kernel_wake(&g_sim.kernel, 1U, ZZAPP_WAKE_READY) == 0);
	sim_run_for(&g_sim, 200U);
	zzapp_kernel_stop_app(&g_sim.kernel, 1U);
	a = sched_of(&g_sim, 1U);
	CHECK(a.wait_app_us == 900U && a.park_us[0] == 300U);
	CHECK(sched_total(&a) == 1200U);

	CHECK(zzapp_kernel_block(&g_sim.kernel, 0U) == 0);
	sim_run_for(&g_sim, 100U);
	CHECK(zzapp_kernel_wake(&g_sim.kernel, 0U, ZZAPP_WAKE_READY) == 0);
	sim_run_for(&g_sim, 300U);
	zzapp_kernel_stop_app(&g_sim.kernel, 0U);
	sim_step(&g_sim, 50U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	a = sched_of(&g_sim, 0U);
	CHECK(a.run_us == 1500U && a.park_us[0] == 100U);
	CHECK(a.wait_app_us == 0U && sched_total(&a) == 1600U);

	sim_start(&g_sim, pair, 2U);
	sim_run_for(&g_sim, 100U);
	CHECK(zzapp_kernel_block(&g_sim.kernel, 1U) == 0);
	sim_run_for(&g_sim, 200U);
	zzapp_kernel_stop_app(&g_sim.kernel, 1U);
	sim_run_for(&g_sim, 50U);
	a = sched_of(&g_sim, 1U);
	CHECK(a.wait_app_us == 100U && a.park_us[0] == 200U);
	CHECK(sched_total(&a) == 300U);
}

/* A pick that gives the core to an app while service is due and its window
 * budget is spent counts against that app. */
static void test_sched_counters_count_service_deferrals(void)
{
	static const uint32_t pair[] = { 1U, 1U };

	sim_start(&g_sim, pair, 2U);
	g_sim.kernel.service_in_window = ZZAPP_KERNEL_SERVICE_LIMIT_MS + 1U;
	zzapp_kernel_service_due(&g_sim.kernel);
	sim_step(&g_sim, 1000U, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == 0);
	CHECK(g_sim.kernel.overload_count == 1U);
	CHECK(sched_of(&g_sim, 0U).deferrals == 1U);
	CHECK(sched_of(&g_sim, 1U).deferrals == 0U);
}
#endif
#if ZZAPP_PERF_COUNTERS
/* The pick-reason counters: the active app keeping the core (sticky), the API
 * lock owner finishing its call (owner), the smallest virtual run time (min),
 * the passes that held a thread behind the active one by less than the wake
 * granularity (hold) and a yield that went past the app with the smallest
 * value (yield skip). */
static void test_sched_counters_name_the_picks(void)
{
	static const uint32_t pair[] = { 1U, 1U };
	zzapp_sched_acct_t a, b;

	sim_start(&g_sim, pair, 2U);
	/* A starts: smallest value, nobody active. */
	sim_step(&g_sim, 1000U, ZZAPP_KERNEL_DISPATCH_TICK);
	/* One quantum not over: A stays, B is behind by exactly the granularity,
	 * which is not enough to take the core. */
	CHECK(zzapp_kernel_current_thread() == 0);
	/* A is inside an API body when the next tick comes. */
	CHECK(zzapp_kernel_api_lock(&g_sim.kernel, 0U) == 0);
	zzapp_kernel_service_due(&g_sim.kernel);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_TICK);
	CHECK(zzapp_kernel_current_thread() == 0);
	CHECK(zzapp_kernel_api_unlock(&g_sim.kernel, 0U) == 0);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == -1);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 1);
	/* B has the smallest value and yields: A is picked though B is behind. */
	zzapp_kernel_yield(&g_sim.kernel);
	sim_step(&g_sim, 0U, ZZAPP_KERNEL_DISPATCH_VOLUNTARY);
	CHECK(zzapp_kernel_current_thread() == 0);

	a = sched_of(&g_sim, 0U);
	b = sched_of(&g_sim, 1U);
	CHECK(a.why[ZZAPP_PICK_MIN] == 2U && a.why[ZZAPP_PICK_STICKY] == 1U &&
	      a.why[ZZAPP_PICK_OWNER] == 1U && a.why[ZZAPP_PICK_LAG] == 0U &&
	      a.why[ZZAPP_PICK_HANDOFF] == 0U);
	CHECK(a.yields == 0U && a.yield_skips == 0U && a.hold_skips == 0U);
	CHECK(b.why[ZZAPP_PICK_MIN] == 1U && b.why[ZZAPP_PICK_STICKY] == 0U &&
	      b.why[ZZAPP_PICK_OWNER] == 0U);
	CHECK(b.hold_skips == 1U);
	CHECK(b.yields == 1U && b.yield_skips == 1U);
}
#endif

static void run_case(const char *name, void (*fn)(void), int argc, char **argv)
{
	unsigned before = (unsigned)failures;

	if (argc > 1 && strcmp(argv[1], name) != 0)
		return;
	fn();
	printf("%s: %s\n", name, (unsigned)failures == before ? "ok" : "FAILED");
}

int main(int argc, char **argv)
{
	run_case("weights", test_shares_follow_weights, argc, argv);
	run_case("bounds", test_weight_bounds, argc, argv);
	run_case("unset", test_unset_weight_counts_as_one, argc, argv);
	run_case("rotate", test_equal_weights_rotate_in_pid_order, argc, argv);
	run_case("wake_block", test_wake_after_long_block, argc, argv);
	run_case("wake_sleep", test_wake_after_long_sleep, argc, argv);
	run_case("wake_credit", test_wake_never_leaves_more_than_the_credit, argc,
		 argv);
	run_case("wake_keeps", test_wake_keeps_a_larger_virtual_time, argc, argv);
	run_case("parked", test_parked_apps_get_nothing, argc, argv);
	run_case("join", test_late_join, argc, argv);
	run_case("join_empty", test_join_into_an_empty_run_set_starts_at_the_floor,
		 argc, argv);
	run_case("yield", test_yield_goes_behind_peers, argc, argv);
	run_case("yield_peer", test_yielding_peer_does_not_starve_the_other, argc,
		 argv);
	run_case("yield_entitled", test_yield_to_a_peer_that_is_not_entitled_is_nothing,
		 argc, argv);
	run_case("yield_heavy", test_yielding_heavy_app_keeps_its_share, argc, argv);
	run_case("yield_system", test_yield_is_spent_across_the_system_thread, argc,
		 argv);
	run_case("submillisecond", test_sub_millisecond_slices_are_charged, argc,
		 argv);
	run_case("system", test_system_thread_first_and_shares_hold, argc, argv);
	run_case("interactive", test_interactive_app_runs_when_woken, argc, argv);
	run_case("heavy_wake", test_heavy_wake_returns_the_core_in_bounded_time,
		 argc, argv);
	run_case("heavy_shares", test_shares_hold_with_a_heavy_sleeper, argc, argv);
	run_case("heavy_interactive", test_heavy_interactive_app_gets_its_share,
		 argc, argv);
	run_case("peers", test_runnable_peers_swap_once_per_granularity, argc, argv);
	run_case("mutual", test_mutual_wake_does_not_ping_pong, argc, argv);
	run_case("api_spin", test_api_calling_spin_does_not_take_the_core, argc,
		 argv);
	run_case("chatty", test_chatty_app_preempts_once_per_wake, argc, argv);
	run_case("block_io", test_block_io_app_does_not_starve_a_spinner, argc,
		 argv);
	run_case("block_long", test_long_block_job_shares_the_core, argc, argv);
	run_case("lock_wait", test_lock_wait_keeps_its_credit, argc, argv);
#if ZZAPP_PERF_COUNTERS
	run_case("sched_split", test_sched_counters_split_the_time, argc, argv);
	run_case("sched_park", test_sched_counters_split_parks_by_cause, argc,
		 argv);
	run_case("sched_timeout", test_sched_counters_timestamp_timeout_wakes,
		 argc, argv);
	run_case("sched_stop", test_sched_counters_close_at_stop, argc, argv);
	run_case("sched_defer", test_sched_counters_count_service_deferrals, argc,
		 argv);
	run_case("sched_why", test_sched_counters_name_the_picks, argc, argv);
#endif
	printf("kernel_fair_share_test: %u checks, %d failures\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
