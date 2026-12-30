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
uint16_t cpu_clock_thermal_query(uint16_t *present);
int cpu_clock_relocking(void);
int cpu_clock_work_register(uint32_t reg, uint64_t now);
void cpu_clock_poll(uint64_t now, int work);

/* Overclock: run the working clock above the boot plan's 667 MHz. Takes the
 * CPU clock in MHz and rounds it to the nearest ARM PLL step (16.67 MHz,
 * 683..1100 MHz); anything else leaves the boot plan. Call once, before
 * cpu_clock_init, before core 1 starts and before the I2C buses are set up.
 * Returns the overclock in MHz, 0 for none. Auto and Performance then work
 * at up to this clock, subject to the thermal ceiling. The plan stays
 * unchanged so I2C divisors remain safe when the card cools down. */
uint32_t cpu_clock_set_overclock(uint32_t mhz);
uint32_t cpu_clock_overclock_mhz(void);

/* CPU_1x (APB) clock at the fastest working clock, for a peripheral whose
 * BSP input clock is boot_hz. */
uint32_t cpu_clock_apb_hz(uint32_t boot_hz);

/* Main-loop activity probe, sampled only in Auto. */
int cpu_clock_services_busy(void);

/* The banked private timers count physical ticks, unlike XTime. */
uint32_t cpu_clock_timer_hz(void);

#endif
