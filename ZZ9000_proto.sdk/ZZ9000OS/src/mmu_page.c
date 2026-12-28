/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include "mmu_page.h"
#include "minigl_ring_window.h"
#include "xil_cache.h"
#ifndef MMU_PAGE_HOST_TEST
#include "xil_types.h"
#include "xpseudo_asm.h"
#include "xreg_cortexa9.h"
#endif

#define MMU_SECTION_SHIFT      20U
#define MMU_SECTION_COUNT      4096U
#define MMU_PAGE_SHIFT         12U
#define MMU_PAGE_SIZE          (1U << MMU_PAGE_SHIFT)
#define MMU_PAGES_PER_SECTION  256U

/*
 * ARMv7 short-descriptor encodings. translation_table.S gives every DDR
 * section 0x15de6: Normal, inner and outer write-back write-allocate,
 * shareable, AP=11, domain 15. Firmware stamps whole sections with the
 * BSP's NORM_NONCACHE (0x11de2) or STRONG_ORDERED (0xc02). Bits [1:0]
 * give the descriptor type. Section descriptors (0b10) keep the
 * attributes in bits [19:0], with bit 18 set marking a supersection. In a
 * page-table descriptor (0b01) bit 18 is part of the table base.
 */
#define MMU_L1_TYPE_MASK       0x00000003U
#define MMU_L1_TYPE_SECTION    0x00000002U
#define MMU_L1_TYPE_PAGE_TABLE 0x00000001U
#define MMU_L1_SUPERSECTION    0x00040000U
#define MMU_L1_ATTR_MASK       0x000FFFFFU
#define MMU_SECTION_DDR_WB     0x00015DE6U
#define MMU_SECTION_DDR_OUTER_NC 0x00014DE6U /* DDR_WB with TEX 101 -> 100 */
#define MMU_SECTION_BYTES      (1U << MMU_SECTION_SHIFT)
#define MMU_SECTION_NONCACHE   0x00011DE2U
#define MMU_SECTION_STRONG     0x00000C02U

/* Small pages with the same memory types: S [10], TEX [8:6], AP [5:4],
 * C [3], B [2], type 0b1x [1], XN [0] clear. */
#define MMU_PAGE_DDR_WB        0x00000576U /* S=1 TEX=101 AP=11 C=0 B=1 */
#define MMU_PAGE_DDR_RO_X      0x00000756U /* S=1 TEX=101 privileged RO, X */
#define MMU_PAGE_NONCACHE      0x00000472U /* S=1 TEX=001 AP=11 C=0 B=0 */

/* Page-table descriptor: table base [31:10], domain [8:5], type 0b01. */
#define MMU_L1_TABLE_BASE_MASK 0xFFFFFC00U
#define MMU_L1_DOMAIN_15       (15U << 5)
/* Domain 14 is Client in DACR; AP bits therefore enforce firmware text RO. */
#define MMU_L1_DOMAIN_TEXT     (14U << 5)
#define PAGE_TABLE_BYTES (MMU_PAGES_PER_SECTION * sizeof(uint32_t))
/* One table: the split of the Z2 mailbox page. Nothing else splits a section
 * into non-cacheable pages (the app transport lives in cacheable memory). */
#define MMU_NONCACHE_PAGE_TABLE_COUNT 1U

#ifdef MMU_PAGE_HOST_TEST
/* Host tests place the tables where bit 18 of their addresses is set: in a
 * page-table descriptor that bit is table base, never a supersection flag. */
static uint32_t page_table_arena[MMU_NONCACHE_PAGE_TABLE_COUNT]
	[0x80000U / sizeof(uint32_t)] __attribute__((aligned(0x40000)));
#define page_table(index) \
	(page_table_arena[(index)] + \
	 ((((uintptr_t)page_table_arena[(index)] & 0x40000U) != 0U) ? \
	  0U : 0x40000U / sizeof(uint32_t)))
#else
static uint32_t page_tables[MMU_NONCACHE_PAGE_TABLE_COUNT]
	[MMU_PAGES_PER_SECTION] __attribute__((aligned(1024)));
#define page_table(index) page_tables[(index)]
#endif
static uint32_t page_table_section[MMU_NONCACHE_PAGE_TABLE_COUNT] = {
	MMU_SECTION_COUNT
};

/* Firmware text uses a separate L2 table from the mailbox page split. The
 * sections therefore coexist in the one translation table core 0 and core 1
 * share. The cores share one L1 table, so every changed mapping is global. */
#define MMU_RO_TEXT_SECTIONS 4U
static uint32_t ro_page_table[MMU_RO_TEXT_SECTIONS][MMU_PAGES_PER_SECTION]
	__attribute__((aligned(1024)));
static mmu_page_change_hook_t page_change_hook;

void mmu_page_set_change_hook(mmu_page_change_hook_t hook)
{
	page_change_hook = hook;
}

#ifdef MMU_PAGE_HOST_TEST
uint32_t mmu_page_test_l1[MMU_SECTION_COUNT];

const uint32_t *mmu_page_test_page_table(void)
{
	return page_table(0U);
}

static uint32_t *l1_table(void)
{
	return mmu_page_test_l1;
}

static void sync_translation(void)
{
}
#else
/* BSP flat 1 MB-section translation table (translation_table.S). */
extern u32 MMUTable;

static uint32_t *l1_table(void)
{
	return (uint32_t *)&MMUTable;
}

static void sync_translation(void)
{
	dsb();
	/* Inner-shareable: core 1 walks the same table. */
	mtcp(XREG_CP15_INVAL_TLB_IS, 0U);
	mtcp(XREG_CP15_INVAL_BRANCH_ARRAY_IS, 0U);
	dsb();
	isb();
}
#endif

static uint32_t page_table_descriptor_for(const uint32_t *table)
{
	return ((uint32_t)(uintptr_t)table & MMU_L1_TABLE_BASE_MASK) |
		MMU_L1_DOMAIN_15 | MMU_L1_TYPE_PAGE_TABLE;
}

static uint32_t text_page_table_descriptor_for(const uint32_t *table)
{
	return ((uint32_t)(uintptr_t)table & MMU_L1_TABLE_BASE_MASK) |
		MMU_L1_DOMAIN_TEXT | MMU_L1_TYPE_PAGE_TABLE;
}

static int page_table_index(uint32_t section, uint32_t descriptor)
{
	uint32_t table;

	for (table = 0U; table < MMU_NONCACHE_PAGE_TABLE_COUNT; table++)
		if (page_table_section[table] == section &&
		    descriptor == page_table_descriptor_for(page_table(table)))
			return (int)table;
	return -1;
}

static int free_page_table_index(void)
{
	uint32_t table;

	for (table = 0U; table < MMU_NONCACHE_PAGE_TABLE_COUNT; table++)
		if (page_table_section[table] == MMU_SECTION_COUNT)
			return (int)table;
	return -1;
}

int mmu_page_set_noncacheable(uintptr_t page_addr)
{
	uint32_t *l1 = l1_table();
	uint32_t *table;
	uint32_t section;
	uint32_t index;
	uint32_t entry;
	uint32_t noncache_page;
	int table_index;
	int install = 0;

	if ((page_addr & (MMU_PAGE_SIZE - 1U)) != 0U ||
	    (page_addr >> MMU_SECTION_SHIFT) >= MMU_SECTION_COUNT)
		return 0;
	section = (uint32_t)(page_addr >> MMU_SECTION_SHIFT);
	index = (uint32_t)(page_addr >> MMU_PAGE_SHIFT) &
		(MMU_PAGES_PER_SECTION - 1U);
	noncache_page = (uint32_t)page_addr | MMU_PAGE_NONCACHE;
	entry = l1[section];

	if ((entry & MMU_L1_TYPE_MASK) == MMU_L1_TYPE_PAGE_TABLE) {
		table_index = page_table_index(section, entry);
		if (table_index < 0)
			return 0;
		table = page_table((uint32_t)table_index);
		if (table[index] == noncache_page)
			return 1;
	} else {
		uint32_t attr = entry & MMU_L1_ATTR_MASK;
		uint32_t i;

		if ((entry & MMU_L1_TYPE_MASK) != MMU_L1_TYPE_SECTION ||
		    (entry & MMU_L1_SUPERSECTION) != 0U ||
		    (entry >> MMU_SECTION_SHIFT) != section)
			return 0;
		if (attr == MMU_SECTION_NONCACHE || attr == MMU_SECTION_STRONG)
			return 1;
		if (attr != MMU_SECTION_DDR_WB)
			return 0;
		table_index = free_page_table_index();
		if (table_index < 0)
			return 0;
		table = page_table((uint32_t)table_index);
		for (i = 0U; i < MMU_PAGES_PER_SECTION; i++)
			table[i] = (section << MMU_SECTION_SHIFT) |
				(i << MMU_PAGE_SHIFT) | MMU_PAGE_DDR_WB;
		install = 1;
	}

	/* Write back and drop the page while it is still cacheable: once it is
	 * not, a dirty line evicted later would overwrite host writes. */
	Xil_DCacheFlushRange((INTPTR)page_addr, MMU_PAGE_SIZE);
	if (install) {
		/* Break before make: changing a section to pages changes the
		 * mapping size, so no TLB may hold the section entry once a
		 * page entry for the same range can be walked. */
		table[index] = noncache_page;
		Xil_DCacheFlushRange((INTPTR)(uintptr_t)table, PAGE_TABLE_BYTES);
		l1[section] = 0U;
		Xil_DCacheFlushRange((INTPTR)(uintptr_t)&l1[section],
		                     sizeof(l1[section]));
		sync_translation();
		l1[section] = page_table_descriptor_for(table);
		Xil_DCacheFlushRange((INTPTR)(uintptr_t)&l1[section],
		                     sizeof(l1[section]));
		page_table_section[table_index] = section;
	} else {
		/* Break before make on the page entry: it changes memory type. */
		table[index] = 0U;
		Xil_DCacheFlushRange((INTPTR)(uintptr_t)&table[index],
		                     sizeof(table[index]));
		sync_translation();
		table[index] = noncache_page;
		Xil_DCacheFlushRange((INTPTR)(uintptr_t)&table[index],
		                     sizeof(table[index]));
	}
	sync_translation();
	if (page_change_hook)
		page_change_hook(section, l1[section], table);
	/* Drop any clean line a speculative fill brought in under the old
	 * cacheable entry before the TLB invalidate took effect. */
	Xil_DCacheFlushRange((INTPTR)page_addr, MMU_PAGE_SIZE);
	return 1;
}

int mmu_range_is_write_back(uintptr_t addr, uint32_t length)
{
	const uint32_t *l1 = l1_table();
	uintptr_t page, last;

	if (length == 0U)
		return 0;
	last = (addr + length - 1U) >> MMU_PAGE_SHIFT;
	for (page = addr >> MMU_PAGE_SHIFT; page <= last; page++) {
		uint32_t section = (uint32_t)(page /
			MMU_PAGES_PER_SECTION);
		uint32_t entry;

		if (section >= MMU_SECTION_COUNT)
			return 0;
		entry = l1[section];
		if ((entry & MMU_L1_TYPE_MASK) == MMU_L1_TYPE_PAGE_TABLE) {
			int table = page_table_index(section, entry);

			if (table < 0 ||
			    (page_table((uint32_t)table)[page %
			     MMU_PAGES_PER_SECTION] & (MMU_PAGE_SIZE - 1U)) !=
			    MMU_PAGE_DDR_WB)
				return 0;
		} else if ((entry & MMU_L1_TYPE_MASK) != MMU_L1_TYPE_SECTION ||
		           (entry & MMU_L1_ATTR_MASK) != MMU_SECTION_DDR_WB) {
			return 0;
		}
	}
	return 1;
}

int mmu_section_set_ddr_outer_noncacheable(uintptr_t section_addr)
{
	uint32_t *l1 = l1_table();
	uint32_t section;
	uint32_t wanted;

	if ((section_addr & (MMU_SECTION_BYTES - 1U)) != 0U ||
	    (section_addr >> MMU_SECTION_SHIFT) >= MMU_SECTION_COUNT)
		return 0;
	section = (uint32_t)(section_addr >> MMU_SECTION_SHIFT);
	wanted = (uint32_t)section_addr | MMU_SECTION_DDR_OUTER_NC;
	if (l1[section] == wanted)
		return 1;
	/* Exactly the BSP's DDR section: not a page table, supersection,
	 * non-cacheable, strongly ordered or read-only text mapping. */
	if (l1[section] != ((uint32_t)section_addr | MMU_SECTION_DDR_WB))
		return 0;

	/* Write back and drop every line while the section is cacheable: a
	 * dirty line evicted later would bypass the PL310 and could overwrite. */
	Xil_DCacheFlushRange((INTPTR)section_addr, MMU_SECTION_BYTES);
	/* Break before make: the memory type changes. */
	l1[section] = 0U;
	Xil_DCacheFlushRange((INTPTR)(uintptr_t)&l1[section], sizeof(l1[section]));
	sync_translation();
	l1[section] = wanted;
	Xil_DCacheFlushRange((INTPTR)(uintptr_t)&l1[section], sizeof(l1[section]));
	sync_translation();
	if (page_change_hook)
		page_change_hook(section, l1[section], 0);
	/* Drop a clean line a speculative fill brought in before the TLB
	 * invalidate took effect. */
	Xil_DCacheFlushRange((INTPTR)section_addr, MMU_SECTION_BYTES);
	return 1;
}

int mmu_section_alias_ddr_noncacheable(uintptr_t va, uintptr_t pa)
{
	uint32_t *l1 = l1_table();
	uint32_t va_section;
	uint32_t pa_section;
	uint32_t wanted;

	if (((va | pa) & (MMU_SECTION_BYTES - 1U)) != 0U ||
	    (va >> MMU_SECTION_SHIFT) >= MMU_SECTION_COUNT ||
	    (pa >> MMU_SECTION_SHIFT) >= MMU_SECTION_COUNT)
		return 0;
	va_section = (uint32_t)(va >> MMU_SECTION_SHIFT);
	pa_section = (uint32_t)(pa >> MMU_SECTION_SHIFT);
	wanted = (uint32_t)pa | MMU_SECTION_NONCACHE;
	if (l1[va_section] == wanted)
		return 1;
	/* The alias takes a PL section the BSP left strongly ordered, and
	 * names a DDR section the BSP still maps itself, write-back. */
	if (l1[va_section] != ((uint32_t)va | MMU_SECTION_STRONG) ||
	    l1[pa_section] != ((uint32_t)pa | MMU_SECTION_DDR_WB))
		return 0;

	/* Break before make: the memory type changes. Nothing has used the
	 * strongly ordered section, so no line of it is cached. */
	l1[va_section] = 0U;
	Xil_DCacheFlushRange((INTPTR)(uintptr_t)&l1[va_section], sizeof(l1[va_section]));
	sync_translation();
	l1[va_section] = wanted;
	Xil_DCacheFlushRange((INTPTR)(uintptr_t)&l1[va_section], sizeof(l1[va_section]));
	sync_translation();
	if (page_change_hook)
		page_change_hook(va_section, l1[va_section], 0);
	return 1;
}

#if defined(MMU_PAGE_HOST_TEST) || ZZ9000_MINIGL_RING_WINDOW_INNER_NC
int mmu_section_set_ddr_normal_noncacheable(uintptr_t section_addr)
{
	uint32_t *l1 = l1_table();
	uint32_t section;
	uint32_t wanted;

	if ((section_addr & (MMU_SECTION_BYTES - 1U)) != 0U ||
	    (section_addr >> MMU_SECTION_SHIFT) >= MMU_SECTION_COUNT)
		return 0;
	section = (uint32_t)(section_addr >> MMU_SECTION_SHIFT);
	wanted = (uint32_t)section_addr | MMU_SECTION_NONCACHE;
	if (l1[section] == wanted)
		return 1;
	/* Exactly the BSP's DDR section: not a page table, supersection, outer-NC,
	 * strongly ordered or read-only text mapping. */
	if (l1[section] != ((uint32_t)section_addr | MMU_SECTION_DDR_WB))
		return 0;

	/* Write back and drop every line while the section is cacheable: a dirty
	 * line evicted later would bypass the PL310 and could overwrite. */
	Xil_DCacheFlushRange((INTPTR)section_addr, MMU_SECTION_BYTES);
	/* Break before make: the memory type changes. */
	l1[section] = 0U;
	Xil_DCacheFlushRange((INTPTR)(uintptr_t)&l1[section], sizeof(l1[section]));
	sync_translation();
	l1[section] = wanted;
	Xil_DCacheFlushRange((INTPTR)(uintptr_t)&l1[section], sizeof(l1[section]));
	sync_translation();
	if (page_change_hook)
		page_change_hook(section, l1[section], 0);
	/* Drop a clean line a speculative fill brought in before the TLB
	 * invalidate took effect. */
	Xil_DCacheFlushRange((INTPTR)section_addr, MMU_SECTION_BYTES);
	return 1;
}
#endif

int mmu_page_set_readonly_executable(uintptr_t start, uintptr_t end)
{
	uint32_t *l1 = l1_table();
	uint32_t first_section;
	uint32_t last_section;
	uint32_t section;
	uint32_t table_index;

	if ((start & (MMU_PAGE_SIZE - 1U)) != 0U ||
	    (end & (MMU_PAGE_SIZE - 1U)) != 0U || end <= start)
		return 0;

	first_section = (uint32_t)(start >> MMU_SECTION_SHIFT);
	last_section = (uint32_t)((end - 1U) >> MMU_SECTION_SHIFT);
	if (last_section >= MMU_SECTION_COUNT ||
	    last_section - first_section + 1U > MMU_RO_TEXT_SECTIONS)
		return 0;

	for (section = first_section, table_index = 0U;
	     section <= last_section; section++, table_index++) {
		uint32_t *table = ro_page_table[table_index];
		uint32_t entry = l1[section];
		uint32_t i;

		if ((entry & MMU_L1_TYPE_MASK) != MMU_L1_TYPE_SECTION ||
		    (entry & MMU_L1_SUPERSECTION) != 0U ||
		    (entry >> MMU_SECTION_SHIFT) != section ||
		    (entry & MMU_L1_ATTR_MASK) != MMU_SECTION_DDR_WB)
			return 0;

		for (i = 0U; i < MMU_PAGES_PER_SECTION; i++) {
			uintptr_t page = ((uintptr_t)section << MMU_SECTION_SHIFT) |
				((uintptr_t)i << MMU_PAGE_SHIFT);
			uint32_t attr = (page >= start && page < end) ?
				MMU_PAGE_DDR_RO_X : MMU_PAGE_DDR_WB;

			table[i] = (uint32_t)page | attr;
		}
		Xil_DCacheFlushRange((INTPTR)(uintptr_t)table, PAGE_TABLE_BYTES);

		/* The table is complete and clean before replacing the section.
		 * Never expose an unmapped executable page while switching it. */
		l1[section] = text_page_table_descriptor_for(table);
		Xil_DCacheFlushRange((INTPTR)(uintptr_t)&l1[section],
		                     sizeof(l1[section]));
		sync_translation();
		if (page_change_hook)
			page_change_hook(section, l1[section], table);
	}
	return 1;
}
