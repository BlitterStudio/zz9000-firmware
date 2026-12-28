/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZORRO_RESET_WATCH_H_
#define ZORRO_RESET_WATCH_H_

#include <stdint.h>

/*
 * Amiga reset detection from the Zorro state the FPGA reports in the low
 * byte of MNTZORRO_REG3 (zorro_state in mntzorro.v).
 *
 * The state reads RESET only while the bus reset line is low. A reset made
 * by the CPU's RESET instruction (ColdReboot, C:Reboot) lasts 512 CPU
 * clocks, and the service loop samples the state once per pass. A pass that
 * runs a USB transfer or another long request steps over the whole pulse.
 * The FPGA resets itself either way and then waits for autoconfig, so a
 * card that was configured and is waiting for configuration again has been
 * reset, whether or not the pulse was sampled. Without that second test the
 * firmware keeps its interrupt enables and can hold the card's interrupt
 * line asserted into a boot that has no server for it.
 */
#define ZORRO_STATE_RESET          0U
#define ZORRO_STATE_Z2_CONFIGURING 1U
#define ZORRO_STATE_Z2_IDLE        2U
#define ZORRO_STATE_DECIDE_Z2_Z3   11U
#define ZORRO_STATE_Z3_IDLE        12U
#define ZORRO_STATE_Z3_CONFIGURING 24U

enum zorro_reset_event {
	ZORRO_RESET_NONE = 0,
	/* The state read RESET and this level has not been reported yet. */
	ZORRO_RESET_SAMPLED,
	/* The pulse was not sampled: a configured card is unconfigured again. */
	ZORRO_RESET_INFERRED,
	/*
	 * Not a reset to handle, a fact to log: the card waited for autoconfig
	 * when the watch started and is now configured, and no reset was
	 * reported in between. After a card restart (ZZCardReboot) the Amiga
	 * resets only once the card is running, so this is a reset pulse the
	 * service loop missed; the configured-to-unconfigured inference cannot
	 * see it, because the card was never configured before it. At power-on
	 * it can also be the Amiga's own reset ending before the watch started.
	 * The boot pass already reset the card's services either way.
	 */
	ZORRO_RESET_CONFIGURED_UNSEEN
};

struct zorro_reset_watch {
	/* The RESET level being read now has already been reported. */
	uint8_t in_reset;
	/* An idle state was read since the last reported reset. */
	uint8_t configured;
	/* The watch started with the card waiting for autoconfig and has not
	 * reported anything since. */
	uint8_t boot_unconfigured;
};

static inline void zorro_reset_watch_init(struct zorro_reset_watch *watch,
                                          uint32_t zstate)
{
	uint32_t state = zstate & 0xffU;

	watch->in_reset = state == ZORRO_STATE_RESET;
	watch->configured = 0U;
	watch->boot_unconfigured = state == ZORRO_STATE_Z2_CONFIGURING ||
				   state == ZORRO_STATE_DECIDE_Z2_Z3 ||
				   state == ZORRO_STATE_Z3_CONFIGURING;
}

/* One service-loop pass. The idle states are reached only after autoconfig
 * and are where the state machine rests between bus cycles; the configuring
 * states are entered only from RESET. Every other state (a bus cycle or an
 * autoconfig access in progress) changes nothing. */
static inline enum zorro_reset_event zorro_reset_watch_step(
	struct zorro_reset_watch *watch, uint32_t zstate)
{
	uint32_t state = zstate & 0xffU;

	if (state == ZORRO_STATE_RESET) {
		watch->configured = 0U;
		if (watch->in_reset)
			return ZORRO_RESET_NONE;
		watch->in_reset = 1U;
		watch->boot_unconfigured = 0U;
		return ZORRO_RESET_SAMPLED;
	}
	watch->in_reset = 0U;

	if (state == ZORRO_STATE_Z2_IDLE || state == ZORRO_STATE_Z3_IDLE) {
		watch->configured = 1U;
		if (watch->boot_unconfigured) {
			watch->boot_unconfigured = 0U;
			return ZORRO_RESET_CONFIGURED_UNSEEN;
		}
		return ZORRO_RESET_NONE;
	}
	if ((state == ZORRO_STATE_Z2_CONFIGURING ||
	     state == ZORRO_STATE_DECIDE_Z2_Z3 ||
	     state == ZORRO_STATE_Z3_CONFIGURING) && watch->configured) {
		watch->configured = 0U;
		return ZORRO_RESET_INFERRED;
	}
	return ZORRO_RESET_NONE;
}

#endif
