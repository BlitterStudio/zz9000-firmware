/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>

#include "host_reboot.h"
#include "zz_config.h"
#include "zz_regs.h"

/* The native ZZCardReboot command uses these literal values. */
_Static_assert(REG_ZZ_CONFIG_KEY == 0xE8, "config query offset");
_Static_assert(REG_ZZ_CONFIG_PRESENT == 0xEA, "config presence offset");
_Static_assert(REG_ZZ_HOST_REBOOT == 0xAC, "reboot register offset");
_Static_assert(ZZ_CONFIG_KEY_HOST_REBOOT == 37, "config key");
_Static_assert(HOST_REBOOT_ABI == 1, "reboot ABI");
_Static_assert(HOST_REBOOT_ARM_WORD == 0xC0DE, "arm word");
_Static_assert(HOST_REBOOT_GO_WORD == 0xB007, "go word");

static unsigned failures;

#define CHECK(expr) do { \
	if (!(expr)) { \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
		++failures; \
	} \
} while (0)

static void test_sequence(void)
{
	struct host_reboot reboot = { 0 };

	host_reboot_set_fastram_gate(&reboot, 0);

	/* No single word requests a reboot. Any intervening word except
	 * another ARM disarms, and GO without ARM does not queue a reboot. */
	for (uint32_t value = 0; value <= UINT16_MAX; ++value) {
		struct host_reboot idle = { 0 };

		host_reboot_set_fastram_gate(&idle, 0);
		host_reboot_write(&idle, (uint16_t)value);
		CHECK(host_reboot_poll(&idle, 0, 0) == HOST_REBOOT_NONE);

		if (value == HOST_REBOOT_ARM_WORD || value == HOST_REBOOT_GO_WORD)
			continue;
		host_reboot_write(&idle, HOST_REBOOT_ARM_WORD);
		host_reboot_write(&idle, (uint16_t)value);
		host_reboot_write(&idle, HOST_REBOOT_GO_WORD);
		CHECK(host_reboot_poll(&idle, 0, 0) == HOST_REBOOT_NONE);
	}

	host_reboot_write(&reboot, HOST_REBOOT_ARM_WORD);
	host_reboot_disarm(&reboot);
	host_reboot_write(&reboot, HOST_REBOOT_GO_WORD);
	CHECK(host_reboot_poll(&reboot, 0, 0) == HOST_REBOOT_NONE);

	host_reboot_write(&reboot, HOST_REBOOT_ARM_WORD);
	host_reboot_write(&reboot, HOST_REBOOT_ARM_WORD);
	host_reboot_write(&reboot, HOST_REBOOT_GO_WORD);
	host_reboot_disarm(&reboot);
	CHECK(host_reboot_poll(&reboot, 0, 0) == HOST_REBOOT_START_DRAIN);
}

static void test_drain(void)
{
	struct host_reboot reboot = { 0 };

	host_reboot_set_fastram_gate(&reboot, 0);
	host_reboot_write(&reboot, HOST_REBOOT_ARM_WORD);
	host_reboot_write(&reboot, HOST_REBOOT_GO_WORD);
	CHECK(host_reboot_poll(&reboot, 0, 1) == HOST_REBOOT_START_DRAIN);
	CHECK(host_reboot_poll(&reboot, 2998, 1) == HOST_REBOOT_NONE);
	CHECK(host_reboot_poll(&reboot, 2999, 0) == HOST_REBOOT_STORAGE_IDLE);
	CHECK(host_reboot_poll(&reboot, 3098, 0) == HOST_REBOOT_NONE);
	CHECK(host_reboot_poll(&reboot, 3099, 0) == HOST_REBOOT_RESET_PS);
}

static void test_drain_timeout_at_wrap(void)
{
	struct host_reboot reboot = { 0 };
	const uint32_t start_ms = UINT32_MAX - 2999U;

	host_reboot_set_fastram_gate(&reboot, 0);
	host_reboot_write(&reboot, HOST_REBOOT_ARM_WORD);
	host_reboot_write(&reboot, HOST_REBOOT_GO_WORD);
	CHECK(host_reboot_poll(&reboot, start_ms, 1) == HOST_REBOOT_START_DRAIN);

	/* A second valid request must not extend the original drain limit. */
	host_reboot_write(&reboot, HOST_REBOOT_ARM_WORD);
	host_reboot_write(&reboot, HOST_REBOOT_GO_WORD);
	CHECK(host_reboot_poll(&reboot, UINT32_MAX, 1) == HOST_REBOOT_NONE);
	CHECK(host_reboot_poll(&reboot, 0, 1) == HOST_REBOOT_STORAGE_TIMEOUT);
	CHECK(host_reboot_poll(&reboot, 99, 1) == HOST_REBOOT_NONE);
	CHECK(host_reboot_poll(&reboot, 100, 1) == HOST_REBOOT_RESET_PS);
}

static void test_fastram_guard(void)
{
	struct host_reboot undecided = { 0 };
	uint16_t present = 1;

	/* Before the FPGA gate is set, neither the query nor the write path
	 * may enable reboot. A rejected ARM must not leak into ready state. */
	CHECK(host_reboot_query(&undecided, &present) == 0 && present == 0);
	host_reboot_write(&undecided, HOST_REBOOT_ARM_WORD);
	host_reboot_set_fastram_gate(&undecided, 0);
	CHECK(host_reboot_query(&undecided, &present) == 1 && present == 1);
	host_reboot_write(&undecided, HOST_REBOOT_GO_WORD);
	CHECK(host_reboot_poll(&undecided, 0, 0) == HOST_REBOOT_NONE);

	/* Reopening the gate during warm reset cancels a partial, queued,
	 * draining or settling request. Closing it again cannot re-enable
	 * software reboot while the Amiga may still own the memory. */
	for (unsigned stage = 0; stage < 4; ++stage) {
		struct host_reboot reboot = { 0 };

		host_reboot_set_fastram_gate(&reboot, 0);
		host_reboot_write(&reboot, HOST_REBOOT_ARM_WORD);
		if (stage > 0)
			host_reboot_write(&reboot, HOST_REBOOT_GO_WORD);
		if (stage > 1)
			CHECK(host_reboot_poll(&reboot, 0, 0) == HOST_REBOOT_START_DRAIN);
		if (stage > 2)
			CHECK(host_reboot_poll(&reboot, 1, 0) == HOST_REBOOT_STORAGE_IDLE);

		host_reboot_set_fastram_gate(&reboot, 1);
		CHECK(host_reboot_query(&reboot, &present) == 0 && present == 0);
		host_reboot_write(&reboot, HOST_REBOOT_GO_WORD);
		CHECK(host_reboot_poll(&reboot, 4000, 0) == HOST_REBOOT_NONE);

		host_reboot_set_fastram_gate(&reboot, 0);
		CHECK(host_reboot_query(&reboot, &present) == 0 && present == 0);
		host_reboot_write(&reboot, HOST_REBOOT_ARM_WORD);
		host_reboot_write(&reboot, HOST_REBOOT_GO_WORD);
		CHECK(host_reboot_poll(&reboot, 4000, 0) == HOST_REBOOT_NONE);
	}
}

int main(void)
{
	test_sequence();
	test_drain();
	test_drain_timeout_at_wrap();
	test_fastram_guard();
	if (failures == 0)
		puts("host_reboot_test: ok");
	return failures != 0;
}
