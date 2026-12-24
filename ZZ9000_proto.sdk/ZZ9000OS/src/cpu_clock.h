/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZZ_CPU_CLOCK_H
#define ZZ_CPU_CLOCK_H

#include <stdint.h>
#include "cpu_clock_policy.h"

/* Core 0 owns policy and clock selection. Poll after releasing the Zorro
 * request. The timestamps are logical XTime ticks, never hardware ticks. */
void cpu_clock_init(uint32_t policy, uint64_t now);
void cpu_clock_set(uint32_t policy, uint64_t now);
uint16_t cpu_clock_query(uint16_t *present);
int cpu_clock_work_register(uint32_t reg, uint64_t now);
void cpu_clock_poll(uint64_t now, int work);

/* Main-loop activity probe, sampled only in Auto. */
int cpu_clock_services_busy(void);

/* The banked private timers count physical ticks, unlike XTime. */
uint32_t cpu_clock_timer_hz(void);

#endif
