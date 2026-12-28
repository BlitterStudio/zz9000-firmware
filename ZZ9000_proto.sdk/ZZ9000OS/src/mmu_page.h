/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MMU_PAGE_H
#define MMU_PAGE_H

#include <stdint.h>

/*
 * Map one 4 KiB DDR page Normal non-cacheable while the rest of its 1 MB
 * section keeps the BSP's cached attributes. The BSP translation table maps
 * DDR in 1 MB sections only, so the first call for a cached section swaps
 * that section for one of the available page tables.
 *
 * The change is break-before-make: the section (or page) is unmapped while
 * the TLBs are invalidated, so any access to it in that window faults.
 * Call only while nothing else can touch the section: on core 0 before
 * core 1 starts and before interrupts are enabled. The TLB invalidate is
 * inner-shareable because core 1 later walks the same table.
 *
 * Returns 1 when the page is non-cacheable on return: newly split, already
 * split, or inside a section firmware already mapped non-cacheable or
 * strongly ordered. Returns 0 (and changes nothing) for an unaligned
 * address, a section with any other mapping, or no available page table.
 */
int mmu_page_set_noncacheable(uintptr_t page_addr);
/*
 * Give one whole 1 MB DDR section the memory type "Normal, inner write-back
 * write-allocate, outer non-cacheable" (section TEX=100 C=0 B=1: the BSP's DDR
 * type with only the outer policy changed, so the shareable bit, AP, domain and
 * execute permissions stay exactly the BSP's). The PL310 then neither allocates
 * nor holds lines for the section; the L1 data cache works as before.
 *
 * The section must still be the BSP's unmodified DDR mapping (not split, not
 * non-cacheable, not firmware text) and its owner must be the caller alone:
 * boot, core 0, before core 1 starts, nothing else touching it. It is cleaned
 * and invalidated while still cacheable, switched break-before-make with an
 * inner-shareable TLB invalidate, and the change hook is told. Returns 1 when
 * the section has the type on return (also when it already had), 0 and no
 * change for an unaligned address or any other mapping.
 */
int mmu_section_set_ddr_outer_noncacheable(uintptr_t section_addr);
/*
 * Same contract for the memory type "Normal, inner and outer non-cacheable" (the BSP's NORM_NONCACHE:
 * section TEX=001 C=0 B=0; S, AP, domain and XN stay the BSP's DDR values). The section must be the
 * BSP's unmodified DDR mapping (an outer-NC or any other mapping is refused; a section that already
 * has this type returns 1). It is cleaned and invalidated while still cacheable, switched break-before-make
 * and cleaned/invalidated again, exactly like the outer variant, and the change hook is told. Only
 * compiled when ZZ9000_MINIGL_RING_WINDOW_INNER_NC is set (and always in the host test).
 */
int mmu_section_set_ddr_normal_noncacheable(uintptr_t section_addr);
/*
 * Map the 1 MB DDR section at pa a second time at va, as "Normal, inner and
 * outer non-cacheable" (the BSP's NORM_NONCACHE). va must be a section of
 * the PL window that still has the BSP's strongly ordered mapping (nothing
 * uses it), and pa a section the BSP still maps itself, write-back; that
 * identity mapping stays as it is. Stores through the alias go to DDR in
 * program order and never enter a cache, so a caller that writes a range
 * through it must first make sure no dirty line of that range is left in
 * the caches through the identity mapping. Same calling rules as above:
 * boot, core 0, before core 1 starts. The change hook is told. Returns 1
 * when va has the alias on return (also when it already had), 0 and no
 * change otherwise.
 */
int mmu_section_alias_ddr_noncacheable(uintptr_t va, uintptr_t pa);
/*
 * 1 when every byte of [addr, addr + length) is mapped Normal, inner and
 * outer write-back: the BSP's DDR section, or such a page of a section
 * mmu_page_set_noncacheable() split. 0 for every other mapping and for a
 * length of 0. Reads the translation table and changes nothing.
 */
int mmu_range_is_write_back(uintptr_t addr, uint32_t length);
/* Change whole 4 KiB pages of firmware code to privileged read-only,
 * executable mappings. start/end must be page aligned. */
int mmu_page_set_readonly_executable(uintptr_t start, uintptr_t end);
/* Receive a completed BSP mapping change so app tables remain in sync. */
typedef void (*mmu_page_change_hook_t)(uint32_t section, uint32_t descriptor,
				       const uint32_t *pages);
void mmu_page_set_change_hook(mmu_page_change_hook_t hook);

#ifdef MMU_PAGE_HOST_TEST
/* Host tests supply the L1 table and read back the page table. */
extern uint32_t mmu_page_test_l1[4096];
const uint32_t *mmu_page_test_page_table(void);
#endif

#endif
