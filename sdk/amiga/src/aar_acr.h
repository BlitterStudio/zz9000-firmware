/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 *
 * Which access control register keeps the card's window out of the data cache
 * of a 68EC030. Only the choice is here, so the host test can run it;
 * aar_zz9000.c reads and writes the registers.
 *
 * The 68EC030 has the transparent translation registers TT0 and TT1 of the
 * 68030 under the names AC0 and AC1. Each covers a block of 16 MiB or more, a
 * power of two, by the top address byte:
 *
 *   31-24 address base, 23-16 address mask (a 1 ignores the bit), 15 enable,
 *   10 cache inhibit, 9 R/W, 8 ignore R/W, 6-4 function code base,
 *   2-0 function code mask
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef AAR_ACR_H
#define AAR_ACR_H

#include <stdint.h>

#define ZZ_ACR_ENABLE       0x00008000UL
#define ZZ_ACR_MIN_BLOCK    0x01000000UL
/* Enabled for user and supervisor data, reads and writes, cache-inhibited. */
#define ZZ_ACR_INHIBIT      0x00008514UL

enum zz_acr_plan {
	ZZ_ACR_REFUSED = -1,        /* no register can cover the window */
	ZZ_ACR_COVERED = 0,         /* one already does: nothing to write */
	ZZ_ACR_WRITE = 1            /* write both registers back */
};

/* The register value that inhibits [base, base + size), or 0 when one
 * register cannot cover exactly that range. */
static inline uint32_t zz_acr_value(uint32_t base, uint32_t size)
{
	if (size < ZZ_ACR_MIN_BLOCK || (size & (size - 1u)) != 0u ||
	    (base & (size - 1u)) != 0u)
		return 0u;
	return base | (((size - 1u) >> 8) & 0x00ff0000UL) | ZZ_ACR_INHIBIT;
}

/* Whether an enabled register inhibits every data access in its block. */
static inline int zz_acr_inhibits(uint32_t reg)
{
	uint32_t fc_base = (reg >> 4) & 7u, fc_care = ~reg & 7u;

	return (reg & 0x0500UL) == 0x0500UL &&
	       ((fc_base ^ 1u) & fc_care) == 0u &&
	       ((fc_base ^ 5u) & fc_care) == 0u;
}

/* Places `want` (from zz_acr_value) in one of the two registers, regs[0]
 * first. A register that is enabled belongs to someone else and keeps its
 * value. If one covers part of the window and lets it be cached, whoever set
 * it wanted that: the plan is refused. */
static inline enum zz_acr_plan zz_acr_place(uint32_t want, uint32_t regs[2])
{
	uint32_t want_mask = (want >> 16) & 0xffu;
	int i, covered = 0;

	if (want == 0u)
		return ZZ_ACR_REFUSED;
	for (i = 0; i < 2; i++) {
		uint32_t mask = (regs[i] >> 16) & 0xffu;

		if (!(regs[i] & ZZ_ACR_ENABLE) ||
		    (((regs[i] ^ want) >> 24) & ~(mask | want_mask)) != 0u)
			continue;
		if (!zz_acr_inhibits(regs[i]))
			return ZZ_ACR_REFUSED;
		if ((want_mask & ~mask) == 0u)
			covered = 1;
	}
	if (covered)
		return ZZ_ACR_COVERED;
	for (i = 0; i < 2; i++)
		if (!(regs[i] & ZZ_ACR_ENABLE)) {
			regs[i] = want;
			return ZZ_ACR_WRITE;
		}
	return ZZ_ACR_REFUSED;
}

#endif /* AAR_ACR_H */
