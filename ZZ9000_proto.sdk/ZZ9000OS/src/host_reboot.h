/*
 * Guarded host request to reboot the card.
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef HOST_REBOOT_H
#define HOST_REBOOT_H

#include <stdint.h>

/* Value of ZZ_CONFIG_KEY_HOST_REBOOT when reboot is available. */
#define HOST_REBOOT_ABI      1U

#define HOST_REBOOT_ARM_WORD 0xC0DEU
#define HOST_REBOOT_GO_WORD  0xB007U

/* Storage drain limit and UART settle time, in milliseconds. */
#define HOST_REBOOT_DRAIN_MS  3000U
#define HOST_REBOOT_SETTLE_MS  100U

enum host_reboot_phase {
	HOST_REBOOT_IDLE,
	HOST_REBOOT_REQUESTED,
	HOST_REBOOT_DRAINING,
	HOST_REBOOT_SETTLING,
};

enum host_reboot_fastram_state {
	HOST_REBOOT_FASTRAM_UNKNOWN,
	HOST_REBOOT_FASTRAM_OFF,
	HOST_REBOOT_FASTRAM_POSSIBLE,
};

struct host_reboot {
	uint32_t deadline_ms;
	enum host_reboot_phase phase;
	enum host_reboot_fastram_state fastram;
	uint8_t armed;
};

enum host_reboot_event {
	HOST_REBOOT_NONE,
	HOST_REBOOT_START_DRAIN,
	HOST_REBOOT_STORAGE_IDLE,
	HOST_REBOOT_STORAGE_TIMEOUT,
	HOST_REBOOT_RESET_PS,
};

/* Record the effective FPGA advertisement gate, never the CFG request.
 * Once Fast RAM might have been exposed to the Amiga, closing the gate
 * later is not proof that the Amiga has stopped using those addresses. */
void host_reboot_set_fastram_gate(struct host_reboot *reboot, int may_expose);

uint16_t host_reboot_query(const struct host_reboot *reboot, uint16_t *present);

/* Feed one write to REG_ZZ_HOST_REBOOT. Only ARM followed by GO queues
 * a reboot. Any other word except ARM clears a partially sent request. */
void host_reboot_write(struct host_reboot *reboot, uint16_t value);

/* An Amiga reset discards a half-sent sequence, not a queued reboot. */
static inline void host_reboot_disarm(struct host_reboot *reboot)
{
	reboot->armed = 0;
}

/* Advance once from the main loop. When RESET_PS is returned, the caller
 * resets the card without returning to the loop. */
enum host_reboot_event host_reboot_poll(struct host_reboot *reboot,
	uint32_t now_ms, int storage_busy);

#endif
