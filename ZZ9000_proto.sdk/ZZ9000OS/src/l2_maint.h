/* Shared PL310 maintenance serialization. */
#ifndef L2_MAINT_H
#define L2_MAINT_H

#include <stdint.h>

/*
 * Zynq's PL310 r3p2 TRM, "Background operations" (3.3.11): no maintenance
 * register may be written while a way operation is in progress.  All firmware
 * L2 maintenance therefore goes through these functions.  Core 1 holds the
 * lock for at most L2_MAINT_CHUNK_BYTES of line operations or one way
 * operation; a waiting core 0 takes priority at the next chunk or way, so
 * vblank waits for no more than one 4 KiB chunk or one 64 KiB way (about
 * 35 us on the A4000 card).
 *
 * The firmware link wraps the BSP entry points (-Wl,--wrap, see the
 * Makefile) so every caller lands here: firmware objects and the BSP's own
 * drivers alike (Xil_SetTlbAttributes flushes the whole cache, the SD and
 * USB drivers maintain their DMA buffers).  A source-level redirect cannot
 * reach the BSP archive.
 */
#define L2_MAINT_CHUNK_BYTES 4096U

/* Clean a scanout range to DDR while retaining its L1 and L2 cache lines. */
void l2_maint_dcache_clean_range(intptr_t address, uint32_t length);
/*
 * The same for a range the calling core has just written, such as a frame it
 * copied into the visible screen. From L2_MAINT_WAY_CLEAN_MIN_BYTES on, the
 * cost stops growing with the range: this core's whole L1 is cleaned by
 * set/way and the PL310 by way, one way per lock hold. On the A4000 card a
 * 600 KiB frame took 0.28 ms this way and 1.6 ms by address. Set/way
 * operations are not broadcast, so this is only for lines the calling core
 * wrote: a line another core dirtied afterwards can stay in that core's L1.
 */
#define L2_MAINT_WAY_CLEAN_MIN_BYTES (128U * 1024U)
void l2_maint_dcache_clean_written_range(intptr_t address, uint32_t length);
/*
 * Publish CPU stores in a range mapped outer non-cacheable (the MiniGL command
 * ring window) to DDR for a device that only reads it: clean the L1 lines by
 * address (they stay valid; the PL310 never allocated them), then one PL310
 * Cache Sync inside the shared lock so the posted writes the PL310 acknowledged
 * early reach DDR before the caller starts the reader. No per-line PL310
 * operation: the range cannot be in the PL310. Not for a range any other type
 * maps (a PL310 line would keep the old data), nor for a range the device writes.
 */
void l2_maint_dcache_clean_outer_nc_range(intptr_t address, uint32_t length);
/*
 * Publish CPU stores in a range mapped Normal inner AND outer non-cacheable
 * (the P96 scanout alias or an inner-NC MiniGL ring) to DDR for a device that only reads it:
 * the stores sit in the core's store buffer and the PL310's write buffer, no cache holds them, so
 * a DSB (stores complete at the PL310) then one PL310 Cache Sync inside the shared lock (the PL310
 * acknowledges early) is the whole job. No cache maintenance by address. Not for any cacheable
 * range (dirty L1 lines would stay behind) and not for a range the device writes.
 */
void l2_maint_dcache_publish_nc_range(intptr_t address, uint32_t length);
/* Core 0 only, before writing P96 VRAM through its NC alias. Retire
 * both cores' cached copies, preserving dirty bytes on partial lines.
 * The caller owns the destination until publication. */
void l2_maint_dcache_prepare_nc_range(intptr_t address, uint32_t length);
void l2_maint_dcache_flush_range(intptr_t address, uint32_t length);
void l2_maint_dcache_invalidate_range(intptr_t address, uint32_t length);
void l2_maint_dcache_flush(void);
void l2_maint_l2_flush(void);

/* L2-only invalidation for aligned DMA-owned lines. */
void l2_maint_l2_invalidate_range(intptr_t address, uint32_t length);

/*
 * Instruction-side invalidation after the caller has cleaned the code to
 * at least the point of unification (L1 D clean or a full D flush).  L2 is
 * unified, so only the executing core's L1 I-cache needs invalidating.  The
 * BSP's Xil_ICacheInvalidateRange also invalidates the L2 lines, unlocked:
 * that races core 0's vblank way flush and discards code still dirty in L2.
 */
void l2_maint_icache_invalidate_range(intptr_t address, uint32_t length);

/* Call only after core 1 is known halted during a cold restart. */
void l2_maint_reset_core1_lock(void);

/* One UART line: lock holder and PL310 way-operation/debug/error state.
 * For rare recovery paths only (the UART is shared and unarbitrated). */
void l2_maint_report(const char *tag);


#endif
