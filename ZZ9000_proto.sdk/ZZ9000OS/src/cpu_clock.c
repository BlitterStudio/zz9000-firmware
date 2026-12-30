/* SPDX-License-Identifier: GPL-3.0-or-later
 * Zynq-7000: both Cortex-A9s follow one clock. Only core 0 writes SLCR.
 */
#include "cpu_clock.h"
#include "adc.h"
#include "sdk_smp_lock.h"
#include "watchdog.h"
#include "zz_regs.h"
#ifdef CPU_CLOCK_HOST_TEST
#include "cpu_clock_test_hw.h"
#else
#include "xtime_l.h"
#include "xil_io.h"
#include "xiicps_hw.h"
#endif

#define SLCR_UNLOCK   0xf8000008U
#define SLCR_LOCK     0xf8000004U
#define ARM_PLL_CTRL  0xf8000100U
#define IO_PLL_CTRL   0xf8000108U
#define PLL_STATUS    0xf800010cU
#define ARM_PLL_CFG   0xf8000110U
#define PLL_CFG_MASK  0x003ffff0U
#define PLL_BYPASS    0x10U
#define PLL_RESET     1U
#define ARM_CLK_CTRL  0xf8000120U
#define CLK_621_TRUE  0xf80001c4U
#define CLK_SOURCE    0x30U
#define SOURCE_IO     0x30U
#define CLOCK_DIV2    0x200U
#define PLL_CONFIG    0x7f013U /* feedback divisor, bypass, power down, reset */
#define DEEP_TICKS    (5ULL * COUNTS_PER_SECOND)
#define LOCK_TICKS    (COUNTS_PER_SECOND / 5000U) /* 200 us */
#define QUIET_TICKS   ((COUNTS_PER_SECOND + 1U) / 2U)
#define SAMPLE_TICKS  (COUNTS_PER_SECOND / 1000U)
#define THERMAL_TICKS (COUNTS_PER_SECOND / 4U)

_Static_assert(COUNTS_PER_SECOND == 333333343U, "check the PS clock plan");

/* ARM PLL multipliers of the 33.33 MHz reference; the CPU runs at half the
 * PLL. 40 is the FSBL plan (667 MHz), 24 deep idle (400 MHz). The overclock
 * key asks for 41..66 (683..1100 MHz); UG585 table 25-6 ends at 66. */
#define BOOT_FDIV     40U
#define DEEP_FDIV     24U
#define MAX_FDIV      66U
#define LIMIT_900_FDIV 54U

/* FULL, IDLE and DEEP: extra logical thirds per raw timer tick (1, 4/3 and
 * 5/3 BSP ticks). Only IDLE uses the I/O PLL. TURBO and LIMITED both
 * scale raw time by 40/multiplier. Their distinct epoch tags keep both
 * cores on the right scale across a thermal transition. */
enum rate { FULL = 0, IDLE = 1, DEEP = 2, TURBO = 3, LIMITED = 4 };
static uint32_t pll_fdiv = BOOT_FDIV; /* what the ARM PLL is programmed to */
static uint32_t turbo_fdiv;           /* 0: no overclock */
static uint32_t turbo_hz;             /* private timer rate at TURBO */
static int deep_allowed, relocking;
static uint64_t lock_start;
static struct {
	uint32_t sequence;
	uint32_t rate;
	uint32_t carry;
	uint32_t mul;    /* TURBO: ceil(2^32 * 40 / multiplier), set before use */
	uint64_t offset; /* TURBO/LIMITED: logical time at start; else added to raw */
	uint64_t start;
} epoch __attribute__((aligned(32)));

/* floor(ticks * mul / 2^32) without a 64-bit division. */
static inline uint64_t scale_ticks(uint64_t ticks, uint32_t mul)
{
	return (ticks >> 32) * mul + (((ticks & 0xffffffffU) * mul) >> 32);
}

/* The bootloader starts at full speed. Applying Auto starts the idle timer. */
static uint32_t policy = CPU_CLOCK_PERFORMANCE;
static int supported;
static uint64_t last_work;
static uint64_t last_sample;
static uint64_t last_thermal;
static unsigned thermal_stage;

static inline uint32_t tick_multiplier(uint32_t fdiv)
{
	return (uint32_t)((((uint64_t)BOOT_FDIV << 32) + fdiv - 1U) / fdiv);
}

static inline uint32_t epoch_multiplier(uint32_t rate)
{
	return rate == LIMITED ? tick_multiplier(LIMIT_900_FDIV) : epoch.mul;
}

void __real_XTime_GetTime(XTime *ticks);

/* Single writer, with local IRQs masked. Readers include IRQ handlers and
 * core 1, so a lock taken by a preempted or restarted worker is unsafe. */
void __wrap_XTime_GetTime(XTime *ticks)
{
	for (;;) {
		uint32_t seq = __atomic_load_n(&epoch.sequence, __ATOMIC_ACQUIRE);
		if (seq & 1U)
			continue;
		XTime raw;
		__real_XTime_GetTime(&raw);
		/* No epoch loads on an installation that stays at full speed. */
		uint64_t offset = seq ? __atomic_load_n(&epoch.offset, __ATOMIC_RELAXED) : 0;
		uint32_t rate = seq ? __atomic_load_n(&epoch.rate, __ATOMIC_RELAXED) : FULL;
		uint64_t start = rate ? __atomic_load_n(&epoch.start, __ATOMIC_RELAXED) : 0;
		uint32_t carry = rate ? __atomic_load_n(&epoch.carry, __ATOMIC_RELAXED) : 0;
		uint32_t mul = rate >= TURBO ? epoch_multiplier(rate) : 0;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&epoch.sequence, __ATOMIC_RELAXED) == seq) {
			if (rate >= TURBO)
				*ticks = offset + scale_ticks(raw - start, mul);
			else
				*ticks = raw + offset + (rate ? ((raw - start) * rate + carry) / 3U : 0);
			return;
		}
	}
}

uint32_t cpu_clock_timer_hz(void)
{
	uint32_t rate = __atomic_load_n(&epoch.rate, __ATOMIC_ACQUIRE);
	if (rate == LIMITED)
		return (uint32_t)((uint64_t)COUNTS_PER_SECOND * LIMIT_900_FDIV / BOOT_FDIV);
	return rate == TURBO ? turbo_hz : rate == DEEP ? 200000000U :
	       rate == IDLE ? 250000000U : COUNTS_PER_SECOND;
}

static uint32_t top_fdiv(void)
{
	return turbo_fdiv ? turbo_fdiv : BOOT_FDIV;
}

uint32_t cpu_clock_set_overclock(uint32_t mhz)
{
	/* 50/3 MHz per multiplier step, rounded to the nearest step. */
	uint32_t fdiv = mhz <= 2000U ? (mhz * 3U + 25U) / 50U : 0U;

	if (fdiv <= BOOT_FDIV || fdiv > MAX_FDIV || pll_fdiv != BOOT_FDIV ||
	    __atomic_load_n(&epoch.sequence, __ATOMIC_RELAXED)) {
		/* Not once the clock has moved: readers take mul without a lock. */
		return cpu_clock_overclock_mhz();
	}
	turbo_fdiv = fdiv;
	turbo_hz = (uint32_t)((uint64_t)COUNTS_PER_SECOND * fdiv / BOOT_FDIV);
	/* Rounded up: whole multiples of the multiplier scale exactly. */
	epoch.mul = tick_multiplier(fdiv);
	return cpu_clock_overclock_mhz();
}

uint32_t cpu_clock_overclock_mhz(void)
{
	return turbo_fdiv ? (turbo_fdiv * 50U + 1U) / 3U : 0U;
}

uint32_t cpu_clock_apb_hz(uint32_t boot_hz)
{
	return (uint32_t)((uint64_t)boot_hz * top_fdiv() / BOOT_FDIV);
}

/* UG585 table 25-6: FDIV 40 (FSBL, 1333 MHz), 24 (800 MHz), and the two
 * rows above 40: 41..47 and 48..66 (up to 2200 MHz).
 * CFG fields are LOCK_CNT, PLL_CP and PLL_RES. CPU divider stays at 2,
 * so even in deep idle CPU_1x is 66.7 MHz, above the 60 MHz ULPI clock. */
static uint32_t arm_cfg(uint32_t fdiv)
{
	return fdiv == DEEP_FDIV ? 0x001902c0U : fdiv <= BOOT_FDIV ? 0x000fa220U :
	       fdiv <= 47U ? 0x000fa3c0U : 0x000fa240U;
}

static uint32_t arm_div(uint32_t fdiv)
{
	return fdiv << 12;
}

static int clock_plan_valid(uint32_t clk)
{
	return (clk & 0x3f00U) == CLOCK_DIV2 &&
	       (Xil_In32(CLK_621_TRUE) & 1U) &&
	       (Xil_In32(PLL_STATUS) & 5U) == 5U &&
	       (Xil_In32(ARM_PLL_CTRL) & PLL_CONFIG) == arm_div(pll_fdiv) &&
	       (Xil_In32(IO_PLL_CTRL) & PLL_CONFIG) == (30U << 12);
}

static int arm_pll_private(void)
{
	/* Check GEM, SDIO, UART, SPI, CAN, debug, PCAP and PL clocks.
	 * UG585: SMC and QSPI select ARM at reset (0x3c21 and 0x2821).
	 * Neither interface is wired on ZZ9000 (PCW_MIO_TREE_PERIPHERALS)
	 * or used by the firmware. Their reset selectors are not live users. */
	static const uint16_t muxes[] = {
		0x140, 0x144, 0x150, 0x154, 0x158, 0x15c, 0x164,
		0x168, 0x170, 0x180, 0x190, 0x1a0
	};
	for (unsigned i = 0; i < sizeof(muxes) / sizeof(muxes[0]); ++i)
		if ((Xil_In32(0xf8000000U + muxes[i]) & CLK_SOURCE) == 0x20U)
			return 0;
	return 1;
}

/* Called only on I/O PLL / 2. Follow the FSBL programming sequence and
 * leave the unused PLL bypassed while the main loop services requests. */
static void start_relock(uint32_t target)
{
	uint32_t irq = smp_local_irq_save();
	uint32_t clk = Xil_In32(ARM_CLK_CTRL);
	uint32_t cfg = Xil_In32(ARM_PLL_CFG);
	if ((clk & CLK_SOURCE) != SOURCE_IO || !clock_plan_valid(clk)) {
		supported = 0;
	} else if ((cfg & PLL_CFG_MASK) != arm_cfg(pll_fdiv) || !arm_pll_private()) {
		/* Keep the original two speeds on other clock plans. */
		deep_allowed = 0;
		turbo_fdiv = 0;
		if (pll_fdiv != BOOT_FDIV)
			supported = 0;
	} else {
		uint32_t ctrl = (Xil_In32(ARM_PLL_CTRL) & ~0x7f000U) | arm_div(target);
		Xil_Out32(SLCR_UNLOCK, 0xdf0dU);
		Xil_Out32(ARM_PLL_CFG, (cfg & ~PLL_CFG_MASK) | arm_cfg(target));
		Xil_Out32(ARM_PLL_CTRL, ctrl);
		Xil_Out32(ARM_PLL_CTRL, ctrl | PLL_BYPASS);
		Xil_Out32(ARM_PLL_CTRL, ctrl | PLL_BYPASS | PLL_RESET);
		dsb();
		Xil_Out32(ARM_PLL_CTRL, ctrl | PLL_BYPASS);
		dsb();
		Xil_Out32(SLCR_LOCK, 0x767bU);
		pll_fdiv = target;
		__wrap_XTime_GetTime(&lock_start);
		relocking = 1;
	}
	smp_local_irq_restore(irq);
}

static void finish_relock(void)
{
	uint32_t irq = smp_local_irq_save();
	uint32_t ctrl = Xil_In32(ARM_PLL_CTRL);
	uint32_t clk = Xil_In32(ARM_CLK_CTRL);
	/* Never switch to a failed PLL. Leave the CPU on I/O until reboot. */
	if ((clk & CLK_SOURCE) != SOURCE_IO || !(Xil_In32(PLL_STATUS) & 1U) ||
	    (ctrl & PLL_CONFIG) != (arm_div(pll_fdiv) | PLL_BYPASS) ||
	    (Xil_In32(ARM_PLL_CFG) & PLL_CFG_MASK) != arm_cfg(pll_fdiv)) {
		supported = 0;
	} else {
		Xil_Out32(SLCR_UNLOCK, 0xdf0dU);
		Xil_Out32(ARM_PLL_CTRL, ctrl & ~PLL_BYPASS);
		dsb();
		Xil_Out32(SLCR_LOCK, 0x767bU);
		supported = clock_plan_valid(clk);
	}
	relocking = 0;
	smp_local_irq_restore(irq);
}

static void select_source(enum rate target)
{
	uint32_t irq = smp_local_irq_save();
	uint32_t clk = Xil_In32(ARM_CLK_CTRL);
	uint32_t next = (clk & ~CLK_SOURCE) | (target == IDLE ? SOURCE_IO : 0U);
	uint32_t old = __atomic_load_n(&epoch.rate, __ATOMIC_RELAXED);
	if (!clock_plan_valid(clk) ||
	    (clk & CLK_SOURCE) != (old == IDLE ? SOURCE_IO : 0U)) {
		supported = 0;
		goto done;
	}
	/* The I2C divisors remain set for the fastest APB clock. A slower
	 * bus is safe, but don't change SCL in the middle of a transaction. */
	if ((Xil_In32(XPAR_PS7_I2C_0_BASEADDR + XIICPS_SR_OFFSET) |
	     Xil_In32(XPAR_PS7_I2C_1_BASEADDR + XIICPS_SR_OFFSET)) & XIICPS_SR_BA_MASK)
		goto done;

	uint32_t seq = __atomic_load_n(&epoch.sequence, __ATOMIC_RELAXED);
	__atomic_store_n(&epoch.sequence, seq + 1U, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	Xil_Out32(SLCR_UNLOCK, 0xdf0dU);
	Xil_Out32(ARM_CLK_CTRL, next);
	dsb();
	isb();
	XTime raw;
	__real_XTime_GetTime(&raw);
	uint32_t actual = Xil_In32(ARM_CLK_CTRL);
	Xil_Out32(SLCR_LOCK, 0x767bU);
	if ((actual & CLK_SOURCE) != (next & CLK_SOURCE)) {
		/* A refused write has not changed either timer rate. */
		supported = 0;
	} else {
		uint64_t elapsed = raw - __atomic_load_n(&epoch.start, __ATOMIC_RELAXED);
		uint64_t offset = __atomic_load_n(&epoch.offset, __ATOMIC_RELAXED);
		if (old >= TURBO) {
			/* Back to the form that adds to raw. The thirds carry
			 * of the last slow epoch is still in place. */
			offset += scale_ticks(elapsed, epoch_multiplier(old)) - raw;
		} else {
			uint64_t thirds = elapsed * old + __atomic_load_n(&epoch.carry, __ATOMIC_RELAXED);
			offset += thirds / 3U;
			__atomic_store_n(&epoch.carry, thirds % 3U, __ATOMIC_RELAXED);
		}
		if (target >= TURBO)
			offset += raw; /* logical time at the start of the epoch */
		__atomic_store_n(&epoch.offset, offset, __ATOMIC_RELAXED);
		__atomic_store_n(&epoch.start, raw, __ATOMIC_RELAXED);
		__atomic_store_n(&epoch.rate, target, __ATOMIC_RELEASE);
		watchdog_set_clock(cpu_clock_timer_hz());
	}
	/* Zero is reserved for the original, identity timebase. */
	__atomic_store_n(&epoch.sequence, seq == UINT32_MAX - 1U ? 2U : seq + 2U,
	                 __ATOMIC_RELEASE);
done:
	smp_local_irq_restore(irq);
}

void cpu_clock_init(uint32_t mode, uint64_t now)
{
	uint32_t clk = Xil_In32(ARM_CLK_CTRL);
	supported = (clk & CLK_SOURCE) == 0U && clock_plan_valid(clk);
	deep_allowed = supported;
	last_thermal = now - THERMAL_TICKS; /* sample before the first boost */
	cpu_clock_set(mode, now);
}

void cpu_clock_set(uint32_t mode, uint64_t now)
{
	if (!supported || mode > CPU_CLOCK_POWERSAVE || mode == policy)
		return;
	policy = mode;
	last_work = now;
	last_sample = now - SAMPLE_TICKS;
}

uint16_t cpu_clock_query(uint16_t *present)
{
	*present = supported;
	uint32_t rate = __atomic_load_n(&epoch.rate, __ATOMIC_RELAXED);
	return supported ? (uint16_t)(policy |
		(rate == IDLE || rate == DEEP ? CPU_CLOCK_LOW : 0U) |
		(rate == DEEP ? CPU_CLOCK_DEEP : 0U)) : 0U;
}

static void sample_temperature(void)
{
	static const float trips[] = {70.0f, 75.0f, 80.0f};
	float t = xadc_get_temperature();
	__wrap_XTime_GetTime(&last_thermal);
	if (!(t >= -40.0f)) {
		thermal_stage = CPU_THERMAL_500;
		return;
	}
	while (thermal_stage < CPU_THERMAL_500 && t >= trips[thermal_stage])
		++thermal_stage;
	while (thermal_stage && t < trips[thermal_stage - 1U] - 5.0f)
		--thermal_stage;
}

static unsigned thermal_limit(void)
{
	if (thermal_stage == CPU_THERMAL_500)
		return CPU_THERMAL_500;
	if (thermal_stage == CPU_THERMAL_667 && turbo_fdiv)
		return CPU_THERMAL_667;
	if (thermal_stage == CPU_THERMAL_900 && turbo_fdiv > LIMIT_900_FDIV)
		return CPU_THERMAL_900;
	return 0;
}

int cpu_clock_relocking(void)
{
	return relocking;
}

uint16_t cpu_clock_thermal_query(uint16_t *present)
{
	*present = supported;
	if (!supported)
		return 0;
	uint32_t rate = __atomic_load_n(&epoch.rate, __ATOMIC_RELAXED);
	uint32_t mhz = rate == DEEP ? 400U : rate == IDLE ? 500U :
		rate == LIMITED ? 900U : rate == TURBO ? cpu_clock_overclock_mhz() : 667U;
	unsigned limit = policy == CPU_CLOCK_POWERSAVE ? 0 : thermal_limit();
	return (uint16_t)(mhz | (limit << CPU_THERMAL_SHIFT));
}

/* Count commits, not parameter setup, status selectors, vblank/IRQ
 * acknowledgements or periodic USB maintenance. */
int cpu_clock_work_register(uint32_t reg, uint64_t now)
{
	static uint64_t burst_start;
	static unsigned frames;

	switch (reg) {
	case REG_ZZ_ETH_TX:
	case REG_ZZ_ETH_RX:
		/* Count each TX or consumed RX once. A few background packets
		 * per second would otherwise keep restarting the 5 s dwell. */
		if (!frames || now - burst_start >= COUNTS_PER_SECOND / 20U) {
			burst_start = now;
			frames = 0;
		}
		if (++frames < 8)
			return 0;
		frames = 0;
		return 1;
	case REG_ZZ_MODE:
	case REG_ZZ_CVMODE:
	case REG_ZZ_ACC_OP:
	case REG_ZZ_BLITTER_DMA_OP:
	case REG_ZZ_FILLRECT:
	case REG_ZZ_COPYRECT:
	case REG_ZZ_FILLTEMPLATE:
	case REG_ZZ_SCRATCH_COPY:
	case REG_ZZ_P2C:
	case REG_ZZ_P2D:
	case REG_ZZ_DRAWLINE:
	case REG_ZZ_INVERTRECT:
	case REG_ZZ_AAR_WINDOW_COPY_ROWS:
	case REG_ZZ_AAR_SCALE_TARGET:
	case REG_ZZ_SDBLK_TX_LO:
	case REG_ZZ_SDBLK_RX_LO:
	case REG_ZZ_FWUP_CMD:
	case REG_ZZ_AUDIO_SWAB:
	case REG_ZZ_SDK_DOORBELL:
		return 1;
	default:
		return 0;
	}
}

void cpu_clock_poll(uint64_t now, int work)
{
	if (!supported)
		return;
	/* Latch work even during a relock. A wake can cancel deep idle before
	 * we ever select 400 MHz. Never wait for PLL lock in the Zorro loop. */
	if (work) {
		/* A synchronous SD request can outlast both the temperature
		 * interval and the Auto hold. Time both from the ACK. */
		__wrap_XTime_GetTime(&now);
		if (policy == CPU_CLOCK_AUTO)
			last_work = now;
	}
	int sample_due = now - last_thermal >= THERMAL_TICKS;
	if (sample_due)
		sample_temperature();
	if (relocking) {
		if (now - lock_start < LOCK_TICKS)
			return;
		finish_relock();
		if (!supported)
			return;
	} else if (policy == CPU_CLOCK_AUTO && !work && !sample_due &&
	           now - last_sample < SAMPLE_TICKS) {
		return;
	}

	/* Under the 500 MHz ceiling leave the unused ARM PLL at the boot rate. */
	unsigned limit = thermal_limit();
	uint32_t needed = limit == CPU_THERMAL_900 ? LIMIT_900_FDIV :
	                  limit ? BOOT_FDIV : top_fdiv();
	enum rate target = turbo_fdiv ? TURBO : FULL;
	if (policy == CPU_CLOCK_POWERSAVE || limit == CPU_THERMAL_500)
		target = IDLE;
	else if (limit == CPU_THERMAL_667)
		target = FULL;
	else if (limit == CPU_THERMAL_900)
		target = LIMITED;
	if (policy == CPU_CLOCK_AUTO) {
		if (!work && cpu_clock_services_busy())
			last_work = now;
		last_sample = now;
		uint64_t quiet = now - last_work;
		if (deep_allowed && quiet >= DEEP_TICKS)
			target = DEEP;
		else if (quiet >= QUIET_TICKS)
			target = IDLE;
	}

	if (target == DEEP)
		needed = DEEP_FDIV;
	enum rate current = __atomic_load_n(&epoch.rate, __ATOMIC_RELAXED);
	if (current == target && (current != IDLE || pll_fdiv == needed))
		return;
	if (current != IDLE) {
		select_source(IDLE);
		if (!supported || __atomic_load_n(&epoch.rate, __ATOMIC_RELAXED) != IDLE)
			return;
	}
	/* Restore the working PLL even if a fixed 500 MHz policy cancels sleep. */
	if (pll_fdiv != needed) {
		start_relock(needed);
		/* A clock plan that refuses the overclock keeps 667 MHz. */
		if (supported && !relocking && target >= TURBO && !turbo_fdiv)
			select_source(FULL);
	} else if (target != IDLE) {
		select_source(target);
	}
}
