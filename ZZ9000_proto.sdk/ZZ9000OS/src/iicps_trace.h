/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef IICPS_TRACE_H
#define IICPS_TRACE_H

#include <stdio.h>
#include "xiicps.h"

/* Snapshot before abort/reset clears the evidence. Never read the FIFO. */
struct iicps_snapshot {
	u32 control, status, irq, size;
};

static inline struct iicps_snapshot iicps_snapshot(u32 base)
{
	struct iicps_snapshot s;
	s.control = XIicPs_ReadReg(base, XIICPS_CR_OFFSET);
	s.status = XIicPs_ReadReg(base, XIICPS_SR_OFFSET);
	s.irq = XIicPs_ReadReg(base, XIICPS_ISR_OFFSET);
	s.size = XIicPs_ReadReg(base, XIICPS_TRANS_SIZE_OFFSET);
	return s;
}

static inline void iicps_report(struct iicps_snapshot s, const char *phase,
	unsigned address, unsigned bytes)
{
	printf("[i2c] %s addr=%03x len=%u cr=%04x sr=%03x isr=%03x size=%02x\n",
		phase, address, bytes, (unsigned)s.control, (unsigned)s.status,
		(unsigned)s.irq, (unsigned)s.size);
}

#endif
