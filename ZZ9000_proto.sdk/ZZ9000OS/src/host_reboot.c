/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "host_reboot.h"

void host_reboot_set_fastram_gate(struct host_reboot *reboot, int may_expose)
{
	if (may_expose) {
		reboot->fastram = HOST_REBOOT_FASTRAM_POSSIBLE;
		reboot->phase = HOST_REBOOT_IDLE;
		host_reboot_disarm(reboot);
	} else if (reboot->fastram == HOST_REBOOT_FASTRAM_UNKNOWN) {
		reboot->fastram = HOST_REBOOT_FASTRAM_OFF;
	}
}

uint16_t host_reboot_query(const struct host_reboot *reboot, uint16_t *present)
{
	*present = reboot->fastram == HOST_REBOOT_FASTRAM_OFF;
	return *present ? HOST_REBOOT_ABI : 0;
}

void host_reboot_write(struct host_reboot *reboot, uint16_t value)
{
	if (reboot->phase != HOST_REBOOT_IDLE ||
	    reboot->fastram != HOST_REBOOT_FASTRAM_OFF)
		return;
	if (reboot->armed && value == HOST_REBOOT_GO_WORD)
		reboot->phase = HOST_REBOOT_REQUESTED;
	reboot->armed = (value == HOST_REBOOT_ARM_WORD);
}

enum host_reboot_event host_reboot_poll(struct host_reboot *reboot,
	uint32_t now_ms, int storage_busy)
{
	switch (reboot->phase) {
	case HOST_REBOOT_IDLE:
		break;
	case HOST_REBOOT_REQUESTED:
		reboot->deadline_ms = now_ms + HOST_REBOOT_DRAIN_MS;
		reboot->phase = HOST_REBOOT_DRAINING;
		return HOST_REBOOT_START_DRAIN;
	case HOST_REBOOT_DRAINING:
		if (storage_busy && (int32_t)(now_ms - reboot->deadline_ms) < 0)
			break;
		reboot->deadline_ms = now_ms + HOST_REBOOT_SETTLE_MS;
		reboot->phase = HOST_REBOOT_SETTLING;
		return storage_busy ? HOST_REBOOT_STORAGE_TIMEOUT :
			HOST_REBOOT_STORAGE_IDLE;
	case HOST_REBOOT_SETTLING:
		if ((int32_t)(now_ms - reboot->deadline_ms) >= 0)
			return HOST_REBOOT_RESET_PS;
		break;
	}
	return HOST_REBOOT_NONE;
}
