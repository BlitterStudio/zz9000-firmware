/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Run the BSP I2C master against a register model of the Zynq controller:
 * the HOLD bit around repeated starts (AMD AR 61664 / 75262), receive
 * faults, and a stopped FIFO or missing completion, which must fail quickly
 * even if the driver drops its deadline. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xiicps.h"
#include "xtime_l.h"
#include "sdk_smp_lock.h"

u32 Xil_AssertStatus;
void Xil_Assert(const char8 *file, s32 line)
{
	fprintf(stderr, "%s:%d: BSP assertion\n", file, (int)line);
	abort();
}
u32 XGetPlatform_Info(void) { return XPLAT_ZYNQ; }

enum fault { NO_FAULT, NACK, ROLLOVER, TIMEOUT, EXTRA_DATA };

static XIicPs bus = { .IsReady = XIL_COMPONENT_IS_READY };
static struct {
	u32 cr, isr, imr;
	u32 sr;			/* status while dead */
	int dead;		/* no data and no completion */
	enum fault fault;
	int rx, completed;
	u32 len, taken;		/* programmed and consumed receive bytes */
	u32 wire, fifo;		/* bytes still on the bus and in the RX FIFO */
	int atomic_release;	/* a final read owes a HOLD release, IRQs off */
	int unflushed;		/* that release has not been read back */
	unsigned reads;
} hw = { .imr = XIICPS_IXR_ALL_INTR_MASK };

static uint32_t irq_off;	/* CPSR I bit, as smp_local_irq_save returns it */
static unsigned irq_depth;
static XTime ticks;
static XTime byte_ticks, next_byte;
static u8 data[256];
static u32 events;

void XTime_GetTime(XTime *now) { *now = ticks; }

uint32_t smp_local_irq_save(void)
{
	uint32_t prior = irq_off;

	irq_off = 0x80;
	irq_depth++;
	return prior;
}

void smp_local_irq_restore(uint32_t prior)
{
	assert(irq_depth);
	/* IRQs may not return before a due HOLD release is posted. */
	assert(!hw.atomic_release && !hw.unflushed);
	irq_depth--;
	irq_off = prior;
}

/* The controller fills the FIFO at once; HOLD stretches SCL when it is full. */
static void receive(void)
{
	if (!hw.rx || hw.dead)
		return;
	while (hw.wire && hw.fifo < XIICPS_FIFO_DEPTH) {
		if (byte_ticks && ticks < next_byte)
			break;
		next_byte += byte_ticks;
		hw.wire--;
		hw.fifo++;
	}
	if (hw.wire && hw.fifo == XIICPS_FIFO_DEPTH && !(hw.cr & XIICPS_CR_HOLD_MASK))
		hw.isr |= XIICPS_IXR_RX_OVR_MASK;
	if (hw.fifo >= XIICPS_DATA_INTR_DEPTH)
		hw.isr |= XIICPS_IXR_DATA_MASK;
	if (!hw.wire && !hw.completed) {
		hw.completed = 1;
		hw.isr |= XIICPS_IXR_COMP_MASK;
	}
}

uint32_t test_xil_in32(uintptr_t reg)
{
	assert(++hw.reads < 5000);
	/* Resolve the 32-poll deadline check well within one wire byte. */
	ticks += COUNTS_PER_SECOND / 1000000U;
	switch (reg) {
	case XIICPS_CR_OFFSET:
		hw.unflushed = 0;
		return hw.cr;
	case XIICPS_SR_OFFSET:
		if (hw.dead)
			return hw.sr;
		receive();
		return hw.fifo ? XIICPS_SR_RXDV_MASK : 0;
	case XIICPS_ISR_OFFSET:
		receive();
		return hw.isr;
	case XIICPS_IMR_OFFSET:
		return hw.imr;
	case XIICPS_TRANS_SIZE_OFFSET:
		/* Bytes still to come: zero once the receive completes. */
		if (!hw.rx)
			return 0;	/* TX FIFO drains at once */
		receive();
		if (hw.fault == ROLLOVER && hw.taken == hw.len)
			return 0xff;
		return hw.wire;
	case XIICPS_DATA_OFFSET:
		assert(hw.fifo && !hw.atomic_release);
		/* Only the byte leaving a FIFO-full is read with IRQs masked,
		 * and HOLD drops straight after it. */
		if (hw.len - hw.taken == XIICPS_FIFO_DEPTH + 1 &&
		    (hw.cr & XIICPS_CR_HOLD_MASK) && !bus.IsRepeatedStart) {
			assert(irq_off);
			hw.atomic_release = 1;
		} else {
			assert(!irq_depth);
		}
		hw.fifo--;
		return (u8)(hw.len - hw.taken++);
	default:
		return 0;
	}
}

static void write_cr(u32 value)
{
	int release = (hw.cr & XIICPS_CR_HOLD_MASK) &&
		!(value & XIICPS_CR_HOLD_MASK);

	if (value & XIICPS_CR_CLR_FIFO_MASK) {
		/* Setup keeps HOLD; only an abort drops it with the FIFO. */
		if (release) {
			hw.atomic_release = 0;
			hw.unflushed = 0;
		}
		hw.rx = 0;
		hw.fifo = hw.wire = 0;
	} else if (release && hw.rx) {
		/* Right after the address for a short read, else as soon as
		 * the rest fits the FIFO. */
		assert(!bus.IsRepeatedStart);
		assert(hw.atomic_release && irq_off);
		assert(hw.len - hw.taken == (hw.len < XIICPS_FIFO_DEPTH ?
					     hw.len : XIICPS_FIFO_DEPTH));
		hw.atomic_release = 0;
		hw.unflushed = 1;
	}
	hw.cr = value & ~XIICPS_CR_CLR_FIFO_MASK;
}

static void start_transfer(void)
{
	hw.rx = !!(hw.cr & XIICPS_CR_RD_WR_MASK);
	if (!hw.rx) {
		if (!hw.dead)
			hw.isr |= XIICPS_IXR_COMP_MASK;
		if (hw.fault == NACK)
			hw.isr |= XIICPS_IXR_NACK_MASK | XIICPS_IXR_COMP_MASK;
		return;
	}
	hw.taken = hw.fifo = 0;
	hw.completed = 0;
	hw.wire = hw.len + (hw.fault == EXTRA_DATA);
	next_byte = ticks + 2 * byte_ticks; /* address, then first byte */
	if (hw.fault == TIMEOUT)
		hw.isr |= XIICPS_IXR_TO_MASK;
	if (hw.len > XIICPS_FIFO_DEPTH) {
		assert(hw.cr & XIICPS_CR_HOLD_MASK);
	} else if ((hw.cr & XIICPS_CR_HOLD_MASK) && !bus.IsRepeatedStart) {
		assert(irq_off);
		hw.atomic_release = 1;
	}
}

void test_xil_out32(uintptr_t reg, uint32_t value)
{
	switch (reg) {
	case XIICPS_CR_OFFSET: write_cr(value); break;
	case XIICPS_ADDR_OFFSET: start_transfer(); break;
	case XIICPS_ISR_OFFSET: hw.isr &= ~value; break;
	case XIICPS_IER_OFFSET: hw.imr &= ~value; break;
	case XIICPS_IDR_OFFSET: hw.imr |= value; break;
	case XIICPS_TRANS_SIZE_OFFSET: hw.len = value; break;
	default: break;
	}
}

static int held(void) { return !!(hw.cr & XIICPS_CR_HOLD_MASK); }

static s32 send(s32 len)
{
	hw.reads = 0;
	return XIicPs_MasterSendPolled(&bus, data, len, 0x34);
}

/* Select a register the way ax.c does; the final read inherits HOLD. */
static void select_register(void)
{
	XIicPs_SetOptions(&bus, XIICPS_REP_START_OPTION);
	assert(send(2) == XST_SUCCESS);
	XIicPs_ClearOptions(&bus, XIICPS_REP_START_OPTION);
	assert(held());
}

static s32 receive_polled(s32 len)
{
	uint32_t entry = irq_off;
	s32 result;

	memset(data, 0xa5, sizeof(data));
	hw.reads = 0;
	result = XIicPs_MasterRecvPolled(&bus, data, len, 0x34);
	assert(irq_off == entry && !irq_depth && !hw.atomic_release);
	assert(data[len] == 0xa5);
	return result;
}

static void check_data(s32 len)
{
	for (s32 i = 0; i < len; i++)
		assert(data[i] == (u8)(len - i));
	assert(data[len] == 0xa5);
}

static void on_event(void *ref, u32 event)
{
	(void)ref;
	events |= event;
}

static void receive_interrupt(s32 len)
{
	uint32_t entry = irq_off;

	memset(data, 0xa5, sizeof(data));
	hw.reads = 0;
	hw.isr = 0;
	events = 0;
	XIicPs_MasterRecv(&bus, data, len, 0x34);
	assert(irq_off == entry && !irq_depth && !hw.atomic_release);
	for (unsigned i = 0; !events && i < 8; i++)
		XIicPs_MasterInterruptHandler(&bus);
	assert(events == XIICPS_EVENT_COMPLETE_RECV);
	assert(!held());
	check_data(len);
}

static void test_deadlines(void)
{
	/* No FIFO space, no completion after the last byte, no RX data. */
	hw.dead = 1;
	hw.sr = XIICPS_SR_TXDV_MASK;
	assert(send(42) == XST_FAILURE);
	assert(!held());
	hw.sr = 0;
	bus.IsRepeatedStart = 1;
	assert(send(2) == XST_FAILURE);
	assert(!held());
	bus.IsRepeatedStart = 0;
	assert(receive_polled(40) == XST_FAILURE);
	assert(!held());
	assert(ticks < COUNTS_PER_SECOND / 50U);
	hw.dead = 0;

	/* A NACK and completion together must not report a good address. */
	hw.fault = NACK;
	bus.IsRepeatedStart = 1;
	assert(send(2) == XST_FAILURE);
	assert(!held());
	hw.fault = NO_FAULT;
	assert(send(2) == XST_SUCCESS);
	assert(held());
	bus.IsRepeatedStart = 0;
	assert(receive_polled(40) == XST_SUCCESS);
	assert(!held());
	check_data(40);
}

static void test_deep_idle_read(void)
{
	/* A4000 trace: CR=370f. CPU_1x is 66.67 MHz at 400 MHz, so
	 * 20 bytes plus the address need 3.49 ms, not the old 3 ms. */
	hw.cr = 55U << XIICPS_CR_DIV_B_SHIFT;
	byte_ticks = COUNTS_PER_SECOND * 9ULL * 22U * 56U * 3U / 200000000U;
	select_register();
	assert(receive_polled(20) == XST_SUCCESS);
	check_data(20);
	assert(!held());
	hw.dead = 1;
	XTime start = ticks;
	assert(receive_polled(20) == XST_FAILURE);
	assert(ticks - start < COUNTS_PER_SECOND / 160U);
	hw.dead = 0;
	byte_ticks = 0;
	hw.cr = 0;
}

int main(void)
{
	static const s32 lengths[] = { 1, 2, 4, 5, 16, 17, 40, 200 };
	static const enum fault faults[] = { ROLLOVER, TIMEOUT, EXTRA_DATA };
	static const s32 fault_lengths[] = { 4, 16, 40 };

	bus.StatusHandler = on_event;
	test_deadlines();
	test_deep_idle_read();

	for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		s32 len = lengths[i];

		for (uint32_t off = 0; off <= 0x80; off += 0x80) {
			irq_off = off;

			select_register();
			assert(receive_polled(len) == XST_SUCCESS);
			assert(!held());
			check_data(len);

			/* Standalone read. */
			assert(receive_polled(len) == XST_SUCCESS);
			assert(!held());
			check_data(len);

			/* A repeated start stays open until the final read. */
			XIicPs_SetOptions(&bus, XIICPS_REP_START_OPTION);
			assert(receive_polled(len) == XST_SUCCESS);
			assert(held());
			check_data(len);
			XIicPs_ClearOptions(&bus, XIICPS_REP_START_OPTION);
			assert(receive_polled(len) == XST_SUCCESS);
			assert(!held());
			check_data(len);

			select_register();
			receive_interrupt(len);
			receive_interrupt(len);
		}
	}
	irq_off = 0;

	for (unsigned f = 0; f < sizeof(faults) / sizeof(faults[0]); f++) {
		for (unsigned i = 0; i < sizeof(fault_lengths) /
				sizeof(fault_lengths[0]); i++) {
			s32 len = fault_lengths[i];

			for (int inherited = 0; inherited <= 1; inherited++) {
				if (inherited)
					select_register();
				hw.fault = faults[f];
				assert(receive_polled(len) == XST_FAILURE);
				assert(!held());
				hw.fault = NO_FAULT;

				/* The next transfer recovers. */
				select_register();
				assert(receive_polled(len) == XST_SUCCESS);
				assert(!held());
				check_data(len);
			}
		}
	}
	puts("iicps_poll_test: all tests passed");
	return 0;
}
