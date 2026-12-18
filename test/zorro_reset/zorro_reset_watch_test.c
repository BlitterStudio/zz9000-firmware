// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>
#include <stdio.h>

#include "zorro_reset_watch.h"

static int failures;

#define CHECK(cond, msg) do { \
	if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); failures++; } \
} while (0)

/* zorro_state values of bus cycles and autoconfig accesses (mntzorro.v). */
#define ST_CONFIGURED       9U
#define ST_CONFIGURED_CLEAR 10U
#define ST_Z3_WRITE_UPPER   13U
#define ST_Z3_DTACK         23U
#define ST_REGWRITE         26U
#define ST_Z3_AUTOCONF_READ 45U

/* The upper bits of the register carry request and video flags. */
#define FLAGS 0xc0a51200U

static enum zorro_reset_event step(struct zorro_reset_watch *watch,
                                   uint32_t state)
{
	return zorro_reset_watch_step(watch, FLAGS | state);
}

static int last_unseen;

/* Runs both autoconfig boards of a Zorro III card up to the idle state and
 * counts the resets reported; last_unseen says whether the idle state was
 * reported as a configuration with no reset seen. */
static int configure_z3(struct zorro_reset_watch *watch)
{
	static const uint32_t states[] = {
		ZORRO_STATE_Z3_CONFIGURING, ST_Z3_AUTOCONF_READ, ST_Z3_DTACK,
		ZORRO_STATE_Z3_CONFIGURING, ST_Z3_DTACK, ST_CONFIGURED,
		ZORRO_STATE_Z3_CONFIGURING, ST_Z3_AUTOCONF_READ, ST_Z3_DTACK,
		ST_CONFIGURED, ST_CONFIGURED_CLEAR, ZORRO_STATE_Z3_IDLE
	};
	unsigned i;
	int events = 0;

	last_unseen = 0;
	for (i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
		enum zorro_reset_event e = step(watch, states[i]);

		if (e == ZORRO_RESET_CONFIGURED_UNSEEN)
			last_unseen++;
		else
			events += e != ZORRO_RESET_NONE;
	}
	return events;
}

static void power_on_autoconfig_is_not_a_reset(void)
{
	struct zorro_reset_watch watch;

	zorro_reset_watch_init(&watch, FLAGS | ZORRO_STATE_Z3_CONFIGURING);
	CHECK(configure_z3(&watch) == 0,
	      "the first autoconfig after card boot reports no reset");
	CHECK(last_unseen == 1,
	      "it is reported once as a configuration with no reset seen");
	CHECK(step(&watch, ZORRO_STATE_Z3_CONFIGURING) == ZORRO_RESET_INFERRED,
	      "the next missed pulse is inferred as before");
	CHECK(configure_z3(&watch) == 0 && last_unseen == 0,
	      "and its autoconfig is no unseen configuration");

	zorro_reset_watch_init(&watch, FLAGS | ZORRO_STATE_RESET);
	CHECK(step(&watch, ZORRO_STATE_RESET) == ZORRO_RESET_NONE,
	      "a reset level present at card boot is not reported");
	CHECK(configure_z3(&watch) == 0 && last_unseen == 0,
	      "autoconfig after that level reports nothing");

	zorro_reset_watch_init(&watch, FLAGS | ZORRO_STATE_Z3_IDLE);
	CHECK(step(&watch, ZORRO_STATE_Z3_IDLE) == ZORRO_RESET_NONE,
	      "a card configured when the watch starts reports nothing");
}

/* After a card restart the card waits for autoconfig while the Amiga still
 * runs; its reset pulse can fall into a long service pass. */
static void card_restart_reset(void)
{
	struct zorro_reset_watch watch;

	zorro_reset_watch_init(&watch, FLAGS | ZORRO_STATE_Z3_CONFIGURING);
	CHECK(step(&watch, ZORRO_STATE_RESET) == ZORRO_RESET_SAMPLED,
	      "a sampled pulse after a card restart is a reset");
	CHECK(configure_z3(&watch) == 0 && last_unseen == 0,
	      "its autoconfig is not reported again");

	zorro_reset_watch_init(&watch, FLAGS | ZORRO_STATE_Z3_CONFIGURING);
	CHECK(step(&watch, ZORRO_STATE_Z3_CONFIGURING) == ZORRO_RESET_NONE,
	      "waiting for the Amiga's reset reports nothing");
	CHECK(configure_z3(&watch) == 0 && last_unseen == 1,
	      "a missed pulse shows as a configuration with no reset seen");
}

static void sampled_reset_is_reported_once(void)
{
	struct zorro_reset_watch watch;

	zorro_reset_watch_init(&watch, FLAGS | ZORRO_STATE_Z3_CONFIGURING);
	(void)configure_z3(&watch);

	CHECK(step(&watch, ZORRO_STATE_RESET) == ZORRO_RESET_SAMPLED,
	      "a sampled reset level is reported");
	CHECK(step(&watch, ZORRO_STATE_RESET) == ZORRO_RESET_NONE,
	      "the same level is not reported again");
	CHECK(step(&watch, ZORRO_STATE_RESET) == ZORRO_RESET_NONE,
	      "a long keyboard reset stays one reset");
	CHECK(configure_z3(&watch) == 0,
	      "autoconfig after a sampled reset is not a second reset");

	CHECK(step(&watch, ZORRO_STATE_RESET) == ZORRO_RESET_SAMPLED,
	      "the next reset is reported");
	CHECK(step(&watch, ZORRO_STATE_Z3_CONFIGURING) == ZORRO_RESET_NONE,
	      "leaving the level reports nothing");
	CHECK(step(&watch, ZORRO_STATE_RESET) == ZORRO_RESET_SAMPLED,
	      "a second pulse before autoconfig is reported like before");
}

static void missed_pulse_is_inferred_once(void)
{
	struct zorro_reset_watch watch;

	zorro_reset_watch_init(&watch, FLAGS | ZORRO_STATE_Z3_CONFIGURING);
	(void)configure_z3(&watch);

	/* A long request ran over the whole pulse: the next sample already
	 * shows the card waiting for autoconfig. */
	CHECK(step(&watch, ST_REGWRITE) == ZORRO_RESET_NONE,
	      "a bus cycle is not a reset");
	CHECK(step(&watch, ZORRO_STATE_Z3_CONFIGURING) == ZORRO_RESET_INFERRED,
	      "a configured card that waits for autoconfig was reset");
	CHECK(configure_z3(&watch) == 0,
	      "the autoconfig that follows is not a second reset");

	CHECK(step(&watch, ZORRO_STATE_Z3_CONFIGURING) == ZORRO_RESET_INFERRED,
	      "the next missed pulse is inferred too");
	CHECK(step(&watch, ZORRO_STATE_RESET) == ZORRO_RESET_SAMPLED,
	      "a level sampled after an inferred reset is a new reset");
}

static void bus_cycles_keep_the_configured_state(void)
{
	struct zorro_reset_watch watch;
	static const uint32_t cycles[] = {
		ST_Z3_WRITE_UPPER, ST_Z3_DTACK, ST_REGWRITE, ST_CONFIGURED,
		ST_CONFIGURED_CLEAR
	};
	unsigned i;

	zorro_reset_watch_init(&watch, FLAGS | ZORRO_STATE_Z3_CONFIGURING);
	(void)configure_z3(&watch);
	for (i = 0; i < sizeof(cycles) / sizeof(cycles[0]); i++)
		CHECK(step(&watch, cycles[i]) == ZORRO_RESET_NONE,
		      "states of a running card report nothing");
	CHECK(step(&watch, ZORRO_STATE_Z3_CONFIGURING) == ZORRO_RESET_INFERRED,
	      "a missed pulse is still inferred after bus cycles");
}

static void zorro2_card_is_covered(void)
{
	struct zorro_reset_watch watch;

	zorro_reset_watch_init(&watch, FLAGS | ZORRO_STATE_DECIDE_Z2_Z3);
	CHECK(step(&watch, ZORRO_STATE_DECIDE_Z2_Z3) == ZORRO_RESET_NONE,
	      "a Zorro II card waiting at power-on reports nothing");
	CHECK(step(&watch, ZORRO_STATE_Z2_CONFIGURING) == ZORRO_RESET_NONE,
	      "its first autoconfig reports nothing");
	CHECK(step(&watch, ZORRO_STATE_Z2_IDLE) == ZORRO_RESET_CONFIGURED_UNSEEN,
	      "reaching idle reports no reset, only that none was seen");
	CHECK(step(&watch, ZORRO_STATE_DECIDE_Z2_Z3) == ZORRO_RESET_INFERRED,
	      "a configured Zorro II card back at the decide state was reset");
	CHECK(step(&watch, ZORRO_STATE_Z2_CONFIGURING) == ZORRO_RESET_NONE,
	      "its autoconfig is not a second reset");
}

int main(void)
{
	power_on_autoconfig_is_not_a_reset();
	card_restart_reset();
	sampled_reset_is_reported_once();
	missed_pulse_is_inferred_once();
	bus_cycles_keep_the_configured_state();
	zorro2_card_is_covered();

	if (failures) {
		printf("zorro_reset_watch_test: %d failure(s)\n", failures);
		return 1;
	}
	printf("zorro_reset_watch_test: ok\n");
	return 0;
}
