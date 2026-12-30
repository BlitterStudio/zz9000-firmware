/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "adc.h"
#include "cpu_clock.h"
#include "cpu_clock_test_hw.h"
#include "zz_regs.h"

static uint32_t clk = 0x1f000200U, locks = 0x3fU, ratio = 1U;
static uint32_t io_pll = 0x1e008U, i2c_status;
static uint32_t arm = 0x28008U, cfg = 0xfa220U, fclk, wdt_hz = COUNTS_PER_SECOND;
static int irq_masked, unlocked, busy, refuse, switches;
static uint32_t oc_arm, oc_cfg; /* overclock run: the PLL plan it may program */
static XTime raw, interrupt_at;
static float temperature = 45.0f;

float xadc_get_temperature(void) { return temperature; }

static uint32_t pll_cfg(uint32_t fdiv)
{
	return fdiv == 40U ? 0xfa220U : fdiv <= 47U ? 0xfa3c0U : 0xfa240U;
}

uint32_t Xil_In32(uint32_t addr)
{
	switch (addr) {
	case 0xf8000120U: return clk;
	case 0xf8000100U: return arm;
	case 0xf8000110U: return cfg;
	case 0xf8000170U: return fclk;
	case 0xf8000148U: return 0x3c21U; /* unwired SMC */
	case 0xf800014cU: return 0x2821U; /* unwired QSPI */
	case 0xf8000140U: case 0xf8000144U: case 0xf8000164U:
	case 0xf8000150U: case 0xf8000154U: case 0xf8000158U: case 0xf800015cU:
	case 0xf8000168U: case 0xf8000180U: case 0xf8000190U: case 0xf80001a0U:
		return 0;
	case 0xf8000108U: return io_pll;
	case 0xf800010cU: return locks;
	case 0xf80001c4U: return ratio;
	case 0xe0004004U: return 0;
	case 0xe0005004U: return i2c_status;
	default: assert(!"unexpected MMIO read"); return 0;
	}
}

void Xil_Out32(uint32_t addr, uint32_t value)
{
	assert(irq_masked);
	switch (addr) {
	case 0xf8000008U: assert(!unlocked && value == 0xdf0dU); unlocked = 1; break;
	case 0xf8000004U: assert(unlocked && value == 0x767bU); unlocked = 0; break;
	case 0xf8000110U:
		assert(unlocked && clk == 0x1f000230U);
		cfg = value;
		break;
	case 0xf8000100U:
		assert(unlocked && clk == 0x1f000230U);
		if (value & 1U) {
			assert(value & 16U);
			locks &= ~1U;
		} else if (arm & 1U) {
			assert((value == 0x18018U && cfg == 0x1902c0U) ||
			       (value == 0x28018U && cfg == 0xfa220U) ||
			       /* 900 MHz thermal ceiling, never above the user's plan */
			       (oc_arm > 0x36008U && value == 0x36018U && cfg == 0xfa240U) ||
			       (oc_arm && value == (oc_arm | 0x10U) && cfg == oc_cfg));
			locks |= 1U;
		}
		arm = value;
		break;
	case 0xf8000120U:
		assert(!i2c_status && (locks & 5U) == 5U && !(arm & 17U));
		assert(unlocked && (clk ^ value) == 0x30U);
		if (!refuse)
			clk = value;
		switches++;
		break;
	default: assert(!"unexpected MMIO write");
	}
}

uint32_t smp_local_irq_save(void)
{
	assert(!irq_masked);
	irq_masked = 1;
	return 0;
}

void smp_local_irq_restore(uint32_t flags)
{
	assert(!unlocked && irq_masked && !flags);
	irq_masked = 0;
}

int cpu_clock_services_busy(void) { return busy; }
void watchdog_set_clock(uint32_t hz) { wdt_hz = hz; }

void __real_XTime_GetTime(XTime *ticks)
{
	*ticks = raw;
	if (interrupt_at) {
		/* Core 1 sampled the old counter but has not read the epoch yet.
		 * Let core 0 change the rate before that read can finish. */
		XTime at = interrupt_at;
		interrupt_at = 0;
		raw += 9;
		cpu_clock_set(CPU_CLOCK_PERFORMANCE, at);
		cpu_clock_poll(at, 0);
	}
}

static XTime now(void)
{
	XTime result;
	__wrap_XTime_GetTime(&result);
	return result;
}

static void check(uint16_t expected)
{
	uint16_t present;
	assert(cpu_clock_query(&present) == expected && present);
	if (expected & CPU_CLOCK_DEEP) {
		assert(clk == 0x1f000200U && arm == 0x18008U && wdt_hz == 200000000U);
	} else if (expected & CPU_CLOCK_LOW) {
		assert(clk == 0x1f000230U && wdt_hz == 250000000U);
	} else {
		assert(clk == 0x1f000200U && arm == 0x28008U && wdt_hz == COUNTS_PER_SECOND);
	}
	assert(cpu_clock_timer_hz() == wdt_hz && !irq_masked && !unlocked);
}

static void unsupported(void)
{
	uint16_t present;
	cpu_clock_init(CPU_CLOCK_POWERSAVE, now());
	cpu_clock_poll(now(), 1);
	assert(cpu_clock_query(&present) == 0 && !present && switches == 0);
	(void)cpu_clock_thermal_query(&present);
	assert(!present);
}

static void set(uint32_t mode)
{
	XTime t = now();
	cpu_clock_set(mode, t);
	cpu_clock_poll(t, 0);
	assert(now() == t);
}

static void step(uint64_t delta, int work)
{
	raw += delta;
	XTime before = now();
	cpu_clock_poll(before, work);
	assert(before == now());
}

static void enter_idle(void)
{
	step(0, 1);
	check(CPU_CLOCK_AUTO);
	step(COUNTS_PER_SECOND, 0);
	check(CPU_CLOCK_LOW);
	/* Just short of five seconds since the last work, not since 500 MHz. */
	step(999500000U, 0);
	check(CPU_CLOCK_LOW);
	assert(arm == 0x28008U);
	step(500100U, 0);
	check(CPU_CLOCK_LOW);
}

static void deep_cycles(void)
{
	set(CPU_CLOCK_AUTO);
	for (int n = 0; n < 1000; n++) {
		enter_idle();
		assert(arm == 0x18018U);
		step(30000U, 0);
		check(CPU_CLOCK_LOW);
		i2c_status = 0x100;
		step(30000U, 0);
		check(CPU_CLOCK_LOW);
		i2c_status = 0;
		step(250001U, 0);
		check(CPU_CLOCK_LOW | CPU_CLOCK_DEEP);
		XTime t = now();
		step(600000003U, 0);
		assert(now() - t == 1000000005U);
		busy = n & 1;
		step(200001U, !busy);
		check(CPU_CLOCK_LOW);
		busy = 0;
		step(60000U, 0);
		check(CPU_CLOCK_AUTO);
	}

	/* A long request still gets the full hold after acknowledgement. */
	enter_idle();
	step(60000U, 0);
	check(CPU_CLOCK_LOW | CPU_CLOCK_DEEP);
	XTime started = now();
	raw += 150000000U; /* 750 ms at 400 MHz */
	cpu_clock_poll(started, 1);
	step(60000U, 0);
	check(CPU_CLOCK_AUTO);
	step(COUNTS_PER_SECOND / 3, 0);
	check(CPU_CLOCK_AUTO);

	/* A request during the lock wait must cancel entry, not get lost. */
	enter_idle();
	step(10000U, 1);
	step(50000U, 0);
	check(CPU_CLOCK_LOW);
	assert(arm == 0x28018U);
	step(60000U, 0);
	check(CPU_CLOCK_AUTO);

	enter_idle();
	step(60000U, 0);
	check(CPU_CLOCK_LOW | CPU_CLOCK_DEEP);
	set(CPU_CLOCK_POWERSAVE);
	step(60000U, 0);
	step(10ULL * COUNTS_PER_SECOND, 0);
	check(CPU_CLOCK_POWERSAVE | CPU_CLOCK_LOW);
	assert(arm == 0x28008U);
	set(CPU_CLOCK_PERFORMANCE);
	check(CPU_CLOCK_PERFORMANCE);
}

/* The working clock is the overclocked ARM PLL. */
static void check_turbo(uint16_t expected, uint32_t hz)
{
	uint16_t present;
	assert(cpu_clock_query(&present) == expected && present);
	assert(clk == 0x1f000200U && arm == oc_arm && cfg == oc_cfg);
	assert(wdt_hz == hz && cpu_clock_timer_hz() == hz && !irq_masked && !unlocked);
}

/* overclock <MHz> [lock-failure | shared-pll] */
static int overclock(int argc, char **argv)
{
	uint32_t mhz = (uint32_t)atoi(argv[2]);
	uint32_t fdiv = (mhz * 3U + 25U) / 50U;
	uint32_t hz = (uint32_t)((uint64_t)COUNTS_PER_SECOND * fdiv / 40U);
	uint16_t present;
	XTime t;

	raw = 0xfffffff0ULL;
	/* Out of range, or the boot clock itself: no overclock. */
	assert(cpu_clock_set_overclock(0) == 0 && cpu_clock_set_overclock(667) == 0);
	assert(cpu_clock_set_overclock(674) == 0 && cpu_clock_set_overclock(1109) == 0);
	assert(cpu_clock_set_overclock(5000000U) == 0);
	assert(cpu_clock_apb_hz(111111115U) == 111111115U);
	assert(cpu_clock_set_overclock(mhz) == (fdiv * 50U + 1U) / 3U);
	assert(cpu_clock_overclock_mhz() == (fdiv * 50U + 1U) / 3U);
	assert(cpu_clock_apb_hz(111111115U) ==
	       (uint32_t)(111111115ULL * fdiv / 40U));
	oc_arm = (fdiv << 12) | 8U;
	oc_cfg = pll_cfg(fdiv);

	/* Boot: 667 MHz until the first poll moves to I/O and relocks. */
	cpu_clock_init(CPU_CLOCK_PERFORMANCE, now());
	assert(now() == raw && cpu_clock_timer_hz() == COUNTS_PER_SECOND);
	if (argc > 3 && argv[3][0] == 's') {
		/* A PL clock on the ARM PLL: the plan is refused, 667 MHz stays. */
		fclk = 0x20U;
		step(1000U, 0);
		check(CPU_CLOCK_PERFORMANCE);
		assert(cpu_clock_overclock_mhz() == 0);
		set(CPU_CLOCK_AUTO);
		enter_idle();
		step(COUNTS_PER_SECOND, 1);
		check(CPU_CLOCK_AUTO);
		puts("Overclock: refused on a shared ARM PLL, 667 MHz kept");
		return 0;
	}
	step(1000U, 0);
	assert(clk == 0x1f000230U && arm == (oc_arm | 0x10U) && cfg == oc_cfg);
	assert(cpu_clock_timer_hz() == 250000000U);
	/* The clock cannot change again once it has moved. */
	assert(cpu_clock_set_overclock(700) == cpu_clock_overclock_mhz());
	if (argc > 3 && argv[3][0] == 'l') {
		locks &= ~1U;
		step(60000U, 0);
		step(COUNTS_PER_SECOND, 1);
		assert(cpu_clock_query(&present) == 0 && !present);
		assert(clk == 0x1f000230U && cpu_clock_timer_hz() == 250000000U);
		puts("Overclock: PLL lock failure, parked on I/O");
		return 0;
	}
	step(30000U, 0); /* 160 us: still waiting for lock */
	assert(clk == 0x1f000230U);
	step(30000U, 0);
	check_turbo(CPU_CLOCK_PERFORMANCE, hz);

	/* Logical time: 40 ticks per <multiplier> raw ticks, one second per second. */
	t = now();
	raw += fdiv;
	assert(now() == t + 40U);
	raw += 1000U * fdiv - fdiv;
	assert(now() == t + 40000U);
	raw += hz;
	assert(now() - t - 40000U >= COUNTS_PER_SECOND - 2U &&
	       now() - t - 40000U <= COUNTS_PER_SECOND + 2U);
	t = now();
	for (unsigned n = 0; n < 100000U; n++) {
		XTime before = now();
		raw += 1U + n % 7U;
		assert(now() >= before && now() - before <= 1U + n % 7U);
	}
	/* A week stays within a millisecond. Divide last: hz is truncated, and
	 * a week of its lost fraction can exceed the tolerance. */
	t = now();
	raw += 604800ULL * COUNTS_PER_SECOND * fdiv / 40U;
	assert(now() - t > 604800ULL * COUNTS_PER_SECOND - 333333U &&
	       now() - t < 604800ULL * COUNTS_PER_SECOND + 333333U);

	/* Auto: work keeps the overclock, idle steps down as without it. */
	set(CPU_CLOCK_AUTO);
	for (int n = 0; n < 200; n++) {
		step(hz / 4U, 1);
		check_turbo(CPU_CLOCK_AUTO, hz);
		step(hz, 0); /* a second without work */
		assert(cpu_clock_query(&present) == (CPU_CLOCK_AUTO | CPU_CLOCK_LOW));
		assert(clk == 0x1f000230U && arm == oc_arm && wdt_hz == 250000000U);
		step(999500000U, 0);
		assert(arm == oc_arm);
		step(500100U, 0); /* five seconds: relock for 400 MHz */
		assert(arm == 0x18018U && clk == 0x1f000230U);
		step(60000U, 0);
		check(CPU_CLOCK_LOW | CPU_CLOCK_DEEP);
		t = now();
		step(600000003U, 0);
		assert(now() - t == 1000000005U);
		step(200001U, 1); /* wake: I/O, then back to the overclock plan */
		assert(clk == 0x1f000230U && arm == (oc_arm | 0x10U) && cfg == oc_cfg);
		step(60000U, 0);
		check_turbo(CPU_CLOCK_AUTO, hz);
	}

	/* Powersave from deep idle: 500 MHz, with the overclock plan restored. */
	step(hz, 0);
	step(999500000U, 0);
	step(500100U, 0);
	step(60000U, 0);
	check(CPU_CLOCK_LOW | CPU_CLOCK_DEEP);
	set(CPU_CLOCK_POWERSAVE);
	step(60000U, 0);
	step(10ULL * COUNTS_PER_SECOND, 0);
	assert(cpu_clock_query(&present) == (CPU_CLOCK_POWERSAVE | CPU_CLOCK_LOW));
	assert(clk == 0x1f000230U && arm == oc_arm && cfg == oc_cfg && wdt_hz == 250000000U);
	set(CPU_CLOCK_PERFORMANCE);
	check_turbo(CPU_CLOCK_PERFORMANCE, hz);
	t = now();
	for (unsigned n = 0; n < 300; n++) {
		set(CPU_CLOCK_POWERSAVE);
		raw += 3U;
		set(CPU_CLOCK_PERFORMANCE);
		raw += fdiv;
	}
	assert(now() - t >= 300U * 44U - 300U && now() - t <= 300U * 44U);
	/* A switch in the middle of a read must retry with a fresh sample. */
	set(CPU_CLOCK_POWERSAVE);
	interrupt_at = now();
	t = now();
	check_turbo(CPU_CLOCK_PERFORMANCE, hz);
	raw += fdiv;
	assert(now() == t + 40U);
	printf("Overclock %u MHz: plan, time base, idle steps and wake passed\n",
	       (unsigned)cpu_clock_overclock_mhz());
	return 0;
}

static void check_thermal(unsigned code, uint32_t mhz)
{
	uint16_t present;
	assert(cpu_clock_thermal_query(&present) == (code << 14 | mhz) && present);
}

/* The user's working clock under a thermal stage, and the hardware behind it. */
static void check_stage(unsigned stage, uint32_t user, uint32_t policy)
{
	static const uint32_t ceiling[] = { 2000, 900, 667, 500 };
	uint32_t mhz = user < ceiling[stage] ? user : ceiling[stage];
	uint16_t present;

	check_thermal(ceiling[stage] < user ? stage : 0U, mhz);
	assert(cpu_clock_query(&present) ==
	       (policy | (mhz == 500U ? CPU_CLOCK_LOW : 0U)) && present);
	if (mhz == 500U) {
		assert(clk == 0x1f000230U && wdt_hz == 250000000U);
	} else {
		uint32_t fdiv = (mhz * 3U + 25U) / 50U;
		assert(clk == 0x1f000200U && arm == ((fdiv << 12) | 8U));
		assert(cfg == pll_cfg(fdiv));
		assert(wdt_hz == (uint64_t)COUNTS_PER_SECOND * fdiv / 40U);
	}
	assert(cpu_clock_timer_hz() == wdt_hz && !irq_masked && !unlocked);
}

/* The next sensor sample, then any PLL lock it started. */
static void heat(float celsius, int work)
{
	temperature = celsius;
	step(COUNTS_PER_SECOND / 2U, work);
	step(60000U, 0);
}

/* thermal <MHz>: throttling below the user's working clock; 667 is stock. */
static int thermal(uint32_t mhz)
{
	static const struct { float celsius; unsigned stage; } edges[] = {
		{69.9f, 0}, {70, 1}, {74.9f, 1}, {75, 2}, {79.9f, 2}, {80, 3},
		{75, 3}, {74.9f, 2}, {70, 2}, {69.9f, 1}, {65, 1}, {64.9f, 0},
		/* Several stages at once, both ways. */
		{85, 3}, {69.9f, 1}, {85, 3}, {74.9f, 2}, {64.9f, 0}, {75, 2},
		{45, 0}, {80, 3}, {45, 0},
		/* A failed conversion (raw zero) fails safe, then recovers. */
		{-273.15f, 3}, {45, 0},
	};
	uint32_t overclock, user;
	uint16_t present;

	raw = 0xfffffff0ULL;
	overclock = cpu_clock_set_overclock(mhz);
	user = overclock ? overclock : 667U;
	if (overclock) {
		uint32_t fdiv = (user * 3U + 25U) / 50U;
		oc_arm = (fdiv << 12) | 8U;
		oc_cfg = pll_cfg(fdiv);
	}

	/* Hot at boot. At 500 MHz the timer advances 62,500,000 raw ticks
	 * per quarter second; the sample deadline is in logical time. */
	temperature = 85;
	cpu_clock_init(CPU_CLOCK_PERFORMANCE, now());
	step(1000U, 0);
	check_stage(3, user, CPU_CLOCK_PERFORMANCE);
	temperature = 45;
	step(62499000U, 0);
	check_thermal(3, 500);
	/* A synchronous transfer crosses the deadline before the ACK. */
	XTime start = now();
	raw += 2000U;
	cpu_clock_poll(start, 1);
	assert(cpu_clock_relocking() == (overclock != 0));
	step(60000U, 0);
	assert(!cpu_clock_relocking());
	check_stage(0, user, CPU_CLOCK_PERFORMANCE);

	for (unsigned i = 0; i < sizeof(edges) / sizeof(edges[0]); i++) {
		heat(edges[i].celsius, 0);
		check_stage(edges[i].stage, user, CPU_CLOCK_PERFORMANCE);
		/* One second stays one second at every ceiling. */
		XTime t = now();
		raw += wdt_hz;
		assert(now() - t >= COUNTS_PER_SECOND - 16U &&
		       now() - t <= COUNTS_PER_SECOND + 16U);
	}

	/* No new sample, and so no change, before 250 ms have passed. */
	heat(45, 0);
	temperature = 85;
	step(COUNTS_PER_SECOND / 8U, 0);
	check_stage(0, user, CPU_CLOCK_PERFORMANCE);
	/* A busy I2C bus delays the switch; a later pass makes it. */
	i2c_status = 0x100;
	heat(85, 0);
	assert((cpu_clock_thermal_query(&present) & 0x7ffU) == user);
	i2c_status = 0;
	step(1000U, 0);
	step(60000U, 0);
	check_stage(3, user, CPU_CLOCK_PERFORMANCE);

	heat(45, 0);
	temperature = 70;
	step(COUNTS_PER_SECOND / 2U, 0);
	if (user > 900U)
		check_thermal(1, 500); /* relocking on the I/O PLL */
	step(60000U, 0);
	check_stage(1, user, CPU_CLOCK_PERFORMANCE);

	/* Auto idles below the ceiling and wakes straight back to it. */
	set(CPU_CLOCK_AUTO);
	step(COUNTS_PER_SECOND, 0);
	check_thermal(user > 900U, 500);
	step(6ULL * COUNTS_PER_SECOND, 0);
	step(60000U, 0);
	check_thermal(user > 900U, 400);
	step(200001U, 1);
	step(60000U, 0);
	check_stage(1, user, CPU_CLOCK_AUTO);

	/* Heating while idle: wake no higher than the new ceiling. */
	step(COUNTS_PER_SECOND, 0);
	temperature = 85;
	step(6ULL * COUNTS_PER_SECOND, 0);
	step(60000U, 0);
	check_thermal(3, 400);
	step(200001U, 1);
	step(60000U, 0);
	check_stage(3, user, CPU_CLOCK_AUTO);
	heat(45, 1);
	check_stage(0, user, CPU_CLOCK_AUTO);

	/* Powersave stays at 500 MHz and reports no reduction. The sensor is
	 * still followed, so leaving it while hot does not boost. */
	set(CPU_CLOCK_POWERSAVE);
	heat(85, 0);
	check_thermal(0, 500);
	set(CPU_CLOCK_PERFORMANCE);
	step(60000U, 0);
	check_stage(3, user, CPU_CLOCK_PERFORMANCE);
	set(CPU_CLOCK_POWERSAVE);
	heat(45, 0);
	check_thermal(0, 500);
	set(CPU_CLOCK_PERFORMANCE);
	step(60000U, 0);
	check_stage(0, user, CPU_CLOCK_PERFORMANCE);
	assert(cpu_clock_overclock_mhz() == overclock);

	printf("Thermal %u MHz: ceilings, hysteresis, idle and wake passed\n",
	       (unsigned)user);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 2 && argv[1][0] == 't')
		return thermal((uint32_t)atoi(argv[2]));
	if (argc > 2 && argv[1][0] == 'o')
		return overclock(argc, argv);
	raw = 0xfffffff0ULL;
	assert(now() == raw);
	locks = 1U; unsupported(); locks = 0x3fU;
	ratio = 0; unsupported(); ratio = 1;
	io_pll = 0x1e018U; unsupported(); io_pll = 0x1e008U;
	clk = 0x1f000400U; unsupported(); clk = 0x1f000200U;
	cpu_clock_init(CPU_CLOCK_PERFORMANCE, now());
	raw += 2ULL * COUNTS_PER_SECOND;
	cpu_clock_poll(now(), 0);
	check(CPU_CLOCK_PERFORMANCE);
	assert(!cpu_clock_work_register(REG_ZZ_CONFIG_KEY, now()));
	assert(!cpu_clock_work_register(REG_ZZ_CONFIG, now()));
	assert(!cpu_clock_work_register(REG_ZZ_CPU_CLOCK, now()));
	assert(!cpu_clock_work_register(REG_ZZ_SDK_IRQ_ACK, now()));
	assert(cpu_clock_work_register(REG_ZZ_SDK_DOORBELL, now()));
	assert(cpu_clock_work_register(REG_ZZ_COPYRECT, now()));
	assert(cpu_clock_work_register(REG_ZZ_SDBLK_RX_LO, now()));

	set(CPU_CLOCK_AUTO);
	busy = 1;
	raw += COUNTS_PER_SECOND;
	cpu_clock_poll(now(), 0);
	check(CPU_CLOCK_AUTO);
	busy = 0;
	raw += 166000000U;
	cpu_clock_poll(now(), 0);
	check(CPU_CLOCK_AUTO);
	/* Reapplying Auto (or an invalid value) cannot restart the dwell. */
	set(CPU_CLOCK_AUTO);
	set(3U);
	i2c_status = 0x100;
	raw += 666672U;
	cpu_clock_poll(now(), 0);
	check(CPU_CLOCK_AUTO);
	i2c_status = 0;
	raw += 333334U;
	cpu_clock_poll(now(), 0);
	check(CPU_CLOCK_AUTO | CPU_CLOCK_LOW);
	XTime t = now();
	raw += 3U;
	cpu_clock_poll(now(), 1);
	check(CPU_CLOCK_AUTO);
	assert(now() == t + 4U);
	raw += COUNTS_PER_SECOND;
	cpu_clock_poll(now(), 0);
	check(CPU_CLOCK_AUTO | CPU_CLOCK_LOW);
	busy = 1;
	raw += 250001U;
	cpu_clock_poll(now(), 0);
	check(CPU_CLOCK_AUTO);
	busy = 0;

	set(CPU_CLOCK_POWERSAVE);
	t = now();
	raw += 3ULL << 33;
	cpu_clock_poll(now(), 1);
	check(CPU_CLOCK_POWERSAVE | CPU_CLOCK_LOW);
	assert(now() - t == (4ULL << 33));
	/* A switch in the middle of a read must retry with a fresh sample. */
	interrupt_at = now();
	assert(now() == t + (4ULL << 33) + 12U);
	check(CPU_CLOCK_PERFORMANCE);
	t = now();
	for (unsigned n = 0; n < 300; n++) {
		set(CPU_CLOCK_POWERSAVE);
		raw++;
		set(CPU_CLOCK_PERFORMANCE);
		raw++;
	}
	assert(now() - t == 700U);

	deep_cycles();
	/* Scattered RX/TX permits deep idle. A burst wakes it via I/O. */
	set(CPU_CLOCK_AUTO);
	for (int i = 0; i < 30; ++i) {
		step(50000000U, 0);
		cpu_clock_poll(now(), cpu_clock_work_register(REG_ZZ_ETH_RX, now()));
		cpu_clock_poll(now(), cpu_clock_work_register(REG_ZZ_ETH_TX, now()));
	}
	check(CPU_CLOCK_LOW | CPU_CLOCK_DEEP);
	step(20000000U, 0);
	for (int i = 0; i < 8; ++i)
		cpu_clock_poll(now(), cpu_clock_work_register(REG_ZZ_ETH_RX, now()));
	check(CPU_CLOCK_LOW);
	step(60000U, 0);
	check(CPU_CLOCK_AUTO);
	if (argc > 1) {
		set(CPU_CLOCK_AUTO);
		enter_idle();
		if (argv[1][0] == 'w') {
			step(60000U, 0);
			check(CPU_CLOCK_LOW | CPU_CLOCK_DEEP);
			step(1, 1);
		}
		locks &= ~1U;
		step(60000U, 0);
		step(COUNTS_PER_SECOND, 1);
		uint16_t present;
		assert(cpu_clock_query(&present) == 0 && !present);
		assert(clk == 0x1f000230U && cpu_clock_timer_hz() == 250000000U);
		puts("PLL lock failure: parked on I/O");
		return 0;
	}
	fclk = 0x20U;
	set(CPU_CLOCK_AUTO);
	enter_idle();
	step(COUNTS_PER_SECOND, 0);
	check(CPU_CLOCK_LOW);
	assert(arm == 0x28008U);
	set(CPU_CLOCK_PERFORMANCE);
	check(CPU_CLOCK_PERFORMANCE);
	refuse = 1;
	set(CPU_CLOCK_POWERSAVE);
	uint16_t present;
	assert(cpu_clock_query(&present) == 0 && !present);
	t = now();
	raw += 300U;
	assert(now() == t + 300U && wdt_hz == COUNTS_PER_SECOND && !unlocked && !irq_masked);
	puts("CPU clock: policy, idle, wake, readback and continuous time passed");
	return 0;
}
