/*
 * ZZ9000 ARM CPU clock policy values
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef CPU_CLOCK_POLICY_H
#define CPU_CLOCK_POLICY_H

/* Values of the ZZ9000.CFG key cpu_clock, of REG_ZZ_CPU_CLOCK writes and of
 * the low two bits of ZZ_CONFIG_KEY_CPU_CLOCK. */
enum cpu_clock_policy {
	CPU_CLOCK_AUTO = 0,        /* default: working clock, then 500 and 400 MHz */
	CPU_CLOCK_PERFORMANCE = 1, /* working clock */
	CPU_CLOCK_POWERSAVE = 2,   /* 500 MHz */
};

/* Key 48: older clients still see a reduced clock during deep idle. */
#define CPU_CLOCK_LOW  4U  /* 500 or 400 MHz */
#define CPU_CLOCK_DEEP 8U  /* 400 MHz */

/* Key 53: live MHz and the active working-clock ceiling, if any. */
#define CPU_THERMAL_MHZ_MASK 0x07ffU
#define CPU_THERMAL_SHIFT    14U
#define CPU_THERMAL_900      1U
#define CPU_THERMAL_667      2U
#define CPU_THERMAL_500      3U

#endif
