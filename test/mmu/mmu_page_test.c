/*
 * Host tests for mmu_page.c: splitting one cached DDR section so a single
 * 4 KiB page is Normal non-cacheable (the Zorro II SDK mailbox page).
 *
 * Descriptors are decoded with the ARMv7 short-descriptor field positions,
 * independently of the encodings mmu_page.c writes, and compared with the
 * section attributes the BSP uses (translation_table.S, xil_mmu.h).
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mmu_page.h"
#include "xil_cache.h"

struct xil_cache_mock_state g_xil_cache_mock;

static int checks;
static int failures;

#define CHECK(expr) do { \
	checks++; \
	if (!(expr)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

/* translation_table.S DDR sections; xil_mmu.h NORM_NONCACHE/STRONG_ORDERED. */
#define BSP_DDR_WB      0x15de6U
#define BSP_NONCACHE    0x11de2U
#define BSP_STRONG      0x00c02U

struct mem_attr {
	uint32_t tex, c, b, ap, ap2, s, ng, xn;
};

static struct mem_attr section_attr(uint32_t d)
{
	struct mem_attr a;

	a.b = (d >> 2) & 1U;
	a.c = (d >> 3) & 1U;
	a.xn = (d >> 4) & 1U;
	a.ap = (d >> 10) & 3U;
	a.tex = (d >> 12) & 7U;
	a.ap2 = (d >> 15) & 1U;
	a.s = (d >> 16) & 1U;
	a.ng = (d >> 17) & 1U;
	return a;
}

static struct mem_attr small_page_attr(uint32_t d)
{
	struct mem_attr a;

	a.xn = d & 1U;
	a.b = (d >> 2) & 1U;
	a.c = (d >> 3) & 1U;
	a.ap = (d >> 4) & 3U;
	a.tex = (d >> 6) & 7U;
	a.ap2 = (d >> 9) & 1U;
	a.s = (d >> 10) & 1U;
	a.ng = (d >> 11) & 1U;
	return a;
}

static int same_attr(struct mem_attr x, struct mem_attr y)
{
	return memcmp(&x, &y, sizeof(x)) == 0;
}

static void set_section(uint32_t section, uint32_t attr)
{
	mmu_page_test_l1[section] = (section << 20) | attr;
}

static void test_refusals_change_nothing(void)
{
	set_section(0x005U, BSP_DDR_WB);
	g_xil_cache_mock.count = 0U;
	CHECK(!mmu_page_set_noncacheable(0x005df800U));   /* unaligned */
	mmu_page_test_l1[0x7c0U] = 0U;                     /* fault entry */
	CHECK(!mmu_page_set_noncacheable(0x7c000000U));
	mmu_page_test_l1[0x006U] = 0x00500000U | BSP_DDR_WB; /* not identity */
	CHECK(!mmu_page_set_noncacheable(0x006df000U));
	CHECK(mmu_page_test_l1[0x006U] == (0x00500000U | BSP_DDR_WB));
	set_section(0x00aU, BSP_DDR_WB | 0x40000U);         /* supersection */
	CHECK(!mmu_page_set_noncacheable(0x00adf000U));
	CHECK(mmu_page_test_l1[0x00aU] == (0x00a00000U | BSP_DDR_WB | 0x40000U));
	CHECK(mmu_page_test_l1[0x005U] == (0x00500000U | BSP_DDR_WB));
	CHECK(g_xil_cache_mock.count == 0U);
}

static void test_uncached_sections_are_accepted_as_is(void)
{
	set_section(0x3fcU, BSP_NONCACHE);
	set_section(0x3feU, BSP_STRONG);
	g_xil_cache_mock.count = 0U;
	CHECK(mmu_page_set_noncacheable(0x3fc28000U));
	CHECK(mmu_page_set_noncacheable(0x3fe43000U));
	CHECK(mmu_page_test_l1[0x3fcU] == (0x3fc00000U | BSP_NONCACHE));
	CHECK(mmu_page_test_l1[0x3feU] == (0x3fe00000U | BSP_STRONG));
	CHECK(g_xil_cache_mock.count == 0U);
}

static void check_split_section(uint32_t section, const uint32_t *nc_pages,
				unsigned nc_count)
{
	const uint32_t *table = mmu_page_test_page_table();
	struct mem_attr cached = section_attr(BSP_DDR_WB);
	struct mem_attr uncached = section_attr(BSP_NONCACHE);
	uint32_t l1 = mmu_page_test_l1[section];
	uint32_t i;

	CHECK((l1 & 3U) == 1U);                 /* page-table descriptor */
	/* The host build places the table so its base sets bit 18, which a
	 * supersection check must not misread on later calls. */
	CHECK((l1 & 0x40000U) != 0U);
	CHECK(((l1 >> 5) & 0xfU) ==
	      ((BSP_DDR_WB >> 5) & 0xfU));     /* same domain */
	for (i = 0U; i < 256U; i++) {
		uint32_t d = table[i];
		int nc = 0;
		unsigned k;

		for (k = 0U; k < nc_count; k++)
			if (nc_pages[k] == i)
				nc = 1;
		CHECK((d & 2U) == 2U);          /* small page */
		CHECK((d & 0xfffff000U) == ((section << 20) | (i << 12)));
		CHECK(same_attr(small_page_attr(d), nc ? uncached : cached));
	}
}

/* Every recorded flush sees the watched descriptor go old -> 0 -> new in
 * that order: nothing walks the new entry while the old one could still be
 * cached in a TLB. */
static void check_break_before_make(int page_level, uint32_t before,
				    uint32_t after)
{
	unsigned i;
	int phase = 0;
	int saw_break = 0;
	int ordered = 1;

	for (i = 0U; i < g_xil_cache_mock.count; i++) {
		const struct xil_cache_mock_flush *op = &g_xil_cache_mock.ops[i];
		uint32_t v = page_level ? op->page_entry : op->l1_entry;

		if (v == before && phase == 0)
			continue;
		if (v == 0U && phase <= 1) {
			phase = 1;
			saw_break = 1;
			continue;
		}
		if (v == after && phase >= 1) {
			phase = 2;
			continue;
		}
		ordered = 0;
	}
	CHECK(saw_break);
	CHECK(ordered);
	CHECK(phase == 2);
}

static void test_split_one_page(void)
{
	static const uint32_t nc[] = { 0xdfU };

	set_section(0x005U, BSP_DDR_WB);
	g_xil_cache_mock.count = 0U;
	g_xil_cache_mock.watch_section = 0x005U;
	g_xil_cache_mock.watch_page = 0xdfU;
	CHECK(mmu_page_set_noncacheable(0x005df000U));
	check_split_section(0x005U, nc, 1U);
	check_break_before_make(0, 0x00500000U | BSP_DDR_WB,
				mmu_page_test_l1[0x005U]);

	/* The page is cleaned and invalidated while its section entry still
	 * maps it cacheable, and again once the page table is live. */
	CHECK(g_xil_cache_mock.count >= 2U);
	CHECK(g_xil_cache_mock.ops[0].adr == 0x005df000U);
	CHECK(g_xil_cache_mock.ops[0].len == 0x1000U);
	CHECK(g_xil_cache_mock.ops[0].l1_entry ==
	      (0x00500000U | BSP_DDR_WB));
	CHECK(g_xil_cache_mock.ops[g_xil_cache_mock.count - 1U].adr ==
	      0x005df000U);
	CHECK(g_xil_cache_mock.ops[g_xil_cache_mock.count - 1U].len ==
	      0x1000U);
	CHECK(g_xil_cache_mock.ops[g_xil_cache_mock.count - 1U].l1_entry ==
	      mmu_page_test_l1[0x005U]);
}

static void test_repeat_and_second_page(void)
{
	static const uint32_t nc[] = { 0xdeU, 0xdfU };
	uint32_t l1 = mmu_page_test_l1[0x005U];
	uint32_t cached_de = mmu_page_test_page_table()[0xdeU];

	g_xil_cache_mock.count = 0U;
	CHECK(mmu_page_set_noncacheable(0x005df000U));
	CHECK(g_xil_cache_mock.count == 0U);    /* already done: no-op */

	g_xil_cache_mock.watch_page = 0xdeU;
	CHECK(mmu_page_set_noncacheable(0x005de000U));
	CHECK(mmu_page_test_l1[0x005U] == l1);
	check_split_section(0x005U, nc, 2U);
	check_break_before_make(1, cached_de,
				mmu_page_test_page_table()[0xdeU]);
}

/* Runs after the split tests: section 0x005 has its pages 0x5de and 0x5df
 * non-cacheable. */
static void test_range_is_write_back(void)
{
	set_section(0x080U, BSP_DDR_WB);
	set_section(0x081U, BSP_NONCACHE);
	set_section(0x082U, BSP_DDR_WB);
	g_xil_cache_mock.count = 0U;

	CHECK(mmu_range_is_write_back(0x08000000U, 0x00100000U));
	CHECK(mmu_range_is_write_back(0x08001004U, 460800U));
	/* one byte into the non-cacheable section, and out of it again */
	CHECK(!mmu_range_is_write_back(0x080fff00U, 0x101U));
	CHECK(!mmu_range_is_write_back(0x08110000U, 460800U));
	CHECK(!mmu_range_is_write_back(0x081fffffU, 2U));
	CHECK(mmu_range_is_write_back(0x08200000U, 1U));
	CHECK(!mmu_range_is_write_back(0x08000000U, 0U));

	/* the pages of a split section answer one by one */
	CHECK(mmu_range_is_write_back(0x00500000U, 0x000de000U));
	CHECK(!mmu_range_is_write_back(0x00500000U, 0x000de001U));
	CHECK(mmu_range_is_write_back(0x005e0000U, 0x1000U));

	set_section(0x081U, BSP_STRONG);
	CHECK(!mmu_range_is_write_back(0x08100000U, 4U));
	mmu_page_test_l1[0x081U] = 0U; /* unmapped */
	CHECK(!mmu_range_is_write_back(0x08100000U, 4U));
	/* outer non-cacheable: write-back bypasses the PL310 here too */
	set_section(0x081U, BSP_DDR_WB);
	CHECK(mmu_section_set_ddr_outer_noncacheable(0x08100000U));
	CHECK(!mmu_range_is_write_back(0x08100000U, 4U));
}

/* The pool holds the one split the Z2 mailbox page needs. The app transport
 * lives in cacheable memory, so no other section is ever split: a second
 * section is refused and left as the BSP mapped it, and the split section
 * keeps working. */
static void test_pool_holds_one_split_only(void)
{
	static const uint32_t nc[] = { 0xdeU, 0xdfU };
	uint32_t section;

	for (section = 0x07eU; section <= 0x080U; section++) {
		set_section(section, BSP_DDR_WB);
		CHECK(!mmu_page_set_noncacheable(section << 20));
		CHECK(mmu_page_test_l1[section] == ((section << 20) | BSP_DDR_WB));
	}
	/* The section split by the earlier tests is still served. */
	CHECK(mmu_page_set_noncacheable(0x005de000U));
	check_split_section(0x005U, nc, 2U);
}


/* ---- whole-section "inner write-back write-allocate, outer non-cacheable" (MiniGL ring window) ---- */
static unsigned hook_calls;
static uint32_t hook_section, hook_descriptor;
static const uint32_t *hook_pages;

static void record_hook(uint32_t section, uint32_t descriptor, const uint32_t *pages)
{
	hook_calls++;
	hook_section = section;
	hook_descriptor = descriptor;
	hook_pages = pages;
}

static void test_outer_nc_section(void)
{
	struct mem_attr ddr = section_attr(BSP_DDR_WB);
	struct mem_attr nc;
	uint32_t before = 0x0c000000U | BSP_DDR_WB;
	uint32_t after = 0x0c000000U | 0x14de6U;

	mmu_page_set_change_hook(record_hook);
	set_section(0x0bfU, BSP_DDR_WB);
	set_section(0x0c0U, BSP_DDR_WB);
	set_section(0x0c1U, BSP_DDR_WB);
	g_xil_cache_mock.count = 0U;
	g_xil_cache_mock.watch_section = 0x0c0U;
	CHECK(mmu_section_set_ddr_outer_noncacheable(0x0c000000U));
	CHECK(mmu_page_test_l1[0x0c0U] == after);
	/* decoded independently: the BSP DDR type with only the outer policy changed */
	nc = section_attr(mmu_page_test_l1[0x0c0U]);
	CHECK(nc.tex == 4U && nc.c == 0U && nc.b == 1U);       /* TEX=100, C=0, B=1: inner WBWA, outer NC */
	CHECK(ddr.tex == 5U && ddr.c == 0U && ddr.b == 1U);
	ddr.tex = nc.tex;
	CHECK(same_attr(nc, ddr));                              /* S, AP, XN, nG, AP2 unchanged */
	CHECK(((mmu_page_test_l1[0x0c0U] >> 5) & 0xfU) == ((BSP_DDR_WB >> 5) & 0xfU)); /* domain */
	CHECK((mmu_page_test_l1[0x0c0U] & 3U) == 2U);           /* still a section */
	CHECK((mmu_page_test_l1[0x0c0U] & 0x40000U) == 0U);     /* not a supersection */
	/* neighbours untouched */
	CHECK(mmu_page_test_l1[0x0bfU] == (0x0bf00000U | BSP_DDR_WB));
	CHECK(mmu_page_test_l1[0x0c1U] == (0x0c100000U | BSP_DDR_WB));
	/* cleaned and invalidated while cacheable, break before make, cleaned again once new */
	check_break_before_make(0, before, after);
	CHECK(g_xil_cache_mock.count >= 2U);
	CHECK(g_xil_cache_mock.ops[0].adr == 0x0c000000U && g_xil_cache_mock.ops[0].len == 0x100000U);
	CHECK(g_xil_cache_mock.ops[0].l1_entry == before);
	CHECK(g_xil_cache_mock.ops[g_xil_cache_mock.count - 1U].adr == 0x0c000000U);
	CHECK(g_xil_cache_mock.ops[g_xil_cache_mock.count - 1U].len == 0x100000U);
	CHECK(g_xil_cache_mock.ops[g_xil_cache_mock.count - 1U].l1_entry == after);
	/* the translation change hook sees the live descriptor, as a section (no page table) */
	CHECK(hook_calls == 1U && hook_section == 0x0c0U && hook_descriptor == after && hook_pages == NULL);

	/* repeat: nothing to do */
	g_xil_cache_mock.count = 0U;
	hook_calls = 0U;
	CHECK(mmu_section_set_ddr_outer_noncacheable(0x0c000000U));
	CHECK(g_xil_cache_mock.count == 0U && hook_calls == 0U && mmu_page_test_l1[0x0c0U] == after);
	/* the next section works the same */
	CHECK(mmu_section_set_ddr_outer_noncacheable(0x0c100000U));
	CHECK(mmu_page_test_l1[0x0c1U] == (0x0c100000U | 0x14de6U));
	hook_calls = 0U;
	mmu_page_set_change_hook(NULL);
}

static void test_nc_alias(void)
{
	const uint32_t va = 0x60000000U, pa = 0x00200000U;
	const uint32_t want = pa | BSP_NONCACHE;

	mmu_page_set_change_hook(record_hook);
	hook_calls = 0U;
	mmu_page_test_l1[va >> 20] = va | BSP_STRONG;
	set_section(pa >> 20, BSP_DDR_WB);
	CHECK(mmu_section_alias_ddr_noncacheable(va, pa));
	CHECK(mmu_page_test_l1[va >> 20] == want);
	CHECK(mmu_page_test_l1[pa >> 20] == (pa | BSP_DDR_WB)); /* identity kept */
	CHECK(hook_calls == 1U && hook_section == (va >> 20) && hook_descriptor == want &&
	      hook_pages == NULL);
	/* again: already there, nothing to do */
	hook_calls = 0U;
	CHECK(mmu_section_alias_ddr_noncacheable(va, pa));
	CHECK(hook_calls == 0U);

	/* refused, nothing changes: a VA section in use, a PA section that is
	 * not the BSP's write-back mapping, unaligned addresses */
	mmu_page_test_l1[(va >> 20) + 1U] = (va + 0x100000U) | BSP_DDR_WB;
	set_section((pa >> 20) + 1U, BSP_DDR_WB);
	CHECK(!mmu_section_alias_ddr_noncacheable(va + 0x100000U, pa + 0x100000U));
	CHECK(mmu_page_test_l1[(va >> 20) + 1U] == ((va + 0x100000U) | BSP_DDR_WB));
	mmu_page_test_l1[(va >> 20) + 2U] = (va + 0x200000U) | BSP_STRONG;
	set_section((pa >> 20) + 2U, BSP_NONCACHE);
	CHECK(!mmu_section_alias_ddr_noncacheable(va + 0x200000U, pa + 0x200000U));
	CHECK(mmu_page_test_l1[(va >> 20) + 2U] == ((va + 0x200000U) | BSP_STRONG));
	CHECK(!mmu_section_alias_ddr_noncacheable(va + 0x1000U, pa));
	CHECK(!mmu_section_alias_ddr_noncacheable(va, pa + 0x1000U));
	CHECK(hook_calls == 0U);
	mmu_page_set_change_hook(NULL);
}

static void test_outer_nc_section_refusals(void)
{
	static const struct { uint32_t section; uint32_t entry; const char *what; } cases[] = {
		{ 0x0d0U, 0x00d00000U | BSP_NONCACHE, "non-cacheable" },
		{ 0x0d1U, 0x00d10000U | BSP_STRONG, "strongly ordered" },
		{ 0x0d2U, 0x00d20000U | BSP_DDR_WB | 0x40000U, "supersection" },
		{ 0x0d3U, 0x00500000U | BSP_DDR_WB, "not identity" },
		{ 0x0d4U, 0U, "fault" },
		{ 0x0d5U, 0x00d50000U | 0x15de6U | 0x10U, "execute-never" },
		{ 0x0d6U, 0x00d60000U | 0x15de6U | 0x400U, "other access permission" },
		{ 0x0d7U, 0x00d70001U, "page table" },
		{ 0x0d8U, 0x00d80000U | 0x15dc6U, "other bufferable/cacheable bits" },
	};
	unsigned i;

	mmu_page_set_change_hook(record_hook);
	hook_calls = 0U;
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		mmu_page_test_l1[cases[i].section] = cases[i].entry;
		g_xil_cache_mock.count = 0U;
		CHECK(!mmu_section_set_ddr_outer_noncacheable((uintptr_t)cases[i].section << 20));
		CHECK(mmu_page_test_l1[cases[i].section] == cases[i].entry);
		CHECK(g_xil_cache_mock.count == 0U);
	}
	/* a section that mmu_page_set_noncacheable() already split is a page table: refused */
	g_xil_cache_mock.count = 0U;
	CHECK(!mmu_section_set_ddr_outer_noncacheable(0x00500000U));
	CHECK((mmu_page_test_l1[0x005U] & 3U) == 1U && g_xil_cache_mock.count == 0U);
	/* unaligned and out of range */
	set_section(0x0e0U, BSP_DDR_WB);
	CHECK(!mmu_section_set_ddr_outer_noncacheable(0x0e000000U + 0x1000U));
	CHECK(!mmu_section_set_ddr_outer_noncacheable(0x0e000000U + 0x80000U));
	CHECK(!mmu_section_set_ddr_outer_noncacheable((uintptr_t)4096U << 20));
	CHECK(mmu_page_test_l1[0x0e0U] == (0x0e000000U | BSP_DDR_WB));
	CHECK(g_xil_cache_mock.count == 0U && hook_calls == 0U);
	mmu_page_set_change_hook(NULL);
}

/* The opt-in inner+outer non-cacheable window type: the BSP's NORM_NONCACHE (TEX=001 C=0 B=0), everything else
 * (S, AP, domain, XN) the DDR section's. */
static void test_normal_nc_section(void)
{
	struct mem_attr ddr = section_attr(BSP_DDR_WB);
	struct mem_attr nc;
	uint32_t before = 0x0c000000U | BSP_DDR_WB;
	uint32_t after = 0x0c000000U | BSP_NONCACHE;

	mmu_page_set_change_hook(record_hook);
	set_section(0x0bfU, BSP_DDR_WB);
	set_section(0x0c0U, BSP_DDR_WB);
	set_section(0x0c1U, BSP_DDR_WB);
	g_xil_cache_mock.count = 0U;
	g_xil_cache_mock.watch_section = 0x0c0U;
	hook_calls = 0U;
	CHECK(mmu_section_set_ddr_normal_noncacheable(0x0c000000U));
	CHECK(mmu_page_test_l1[0x0c0U] == after);
	nc = section_attr(mmu_page_test_l1[0x0c0U]);
	CHECK(nc.tex == 1U && nc.c == 0U && nc.b == 0U);       /* TEX=001 C=0 B=0: Normal, inner and outer non-cacheable */
	CHECK(nc.s == 1U);                                      /* shareable, as the BSP's NC and DDR types */
	ddr.tex = nc.tex; ddr.c = nc.c; ddr.b = nc.b;
	CHECK(same_attr(nc, ddr));                              /* S, AP, XN, nG, AP2 unchanged */
	CHECK(((mmu_page_test_l1[0x0c0U] >> 5) & 0xfU) == ((BSP_DDR_WB >> 5) & 0xfU)); /* domain */
	CHECK((mmu_page_test_l1[0x0c0U] & 3U) == 2U && (mmu_page_test_l1[0x0c0U] & 0x40000U) == 0U);
	CHECK(mmu_page_test_l1[0x0bfU] == (0x0bf00000U | BSP_DDR_WB));        /* neighbours untouched */
	CHECK(mmu_page_test_l1[0x0c1U] == (0x0c100000U | BSP_DDR_WB));
	/* the initial clean+invalidate while cacheable, break before make, cleaned again once new */
	check_break_before_make(0, before, after);
	CHECK(g_xil_cache_mock.count >= 2U);
	CHECK(g_xil_cache_mock.ops[0].adr == 0x0c000000U && g_xil_cache_mock.ops[0].len == 0x100000U);
	CHECK(g_xil_cache_mock.ops[0].l1_entry == before);      /* the whole section is flushed BEFORE the type changes */
	CHECK(g_xil_cache_mock.ops[g_xil_cache_mock.count - 1U].adr == 0x0c000000U);
	CHECK(g_xil_cache_mock.ops[g_xil_cache_mock.count - 1U].len == 0x100000U);
	CHECK(g_xil_cache_mock.ops[g_xil_cache_mock.count - 1U].l1_entry == after);
	CHECK(hook_calls == 1U && hook_section == 0x0c0U && hook_descriptor == after && hook_pages == NULL);
	/* repeat: nothing to do */
	g_xil_cache_mock.count = 0U;
	hook_calls = 0U;
	CHECK(mmu_section_set_ddr_normal_noncacheable(0x0c000000U));
	CHECK(g_xil_cache_mock.count == 0U && hook_calls == 0U && mmu_page_test_l1[0x0c0U] == after);
	CHECK(mmu_section_set_ddr_normal_noncacheable(0x0c100000U));
	CHECK(mmu_page_test_l1[0x0c1U] == (0x0c100000U | BSP_NONCACHE));
	mmu_page_set_change_hook(NULL);
}

static void test_normal_nc_section_refusals(void)
{
	static const struct { uint32_t section; uint32_t entry; const char *what; } cases[] = {
		{ 0x0d1U, 0x00d10000U | BSP_STRONG, "strongly ordered" },
		{ 0x0d2U, 0x00d20000U | BSP_DDR_WB | 0x40000U, "supersection" },
		{ 0x0d3U, 0x00500000U | BSP_DDR_WB, "not identity" },
		{ 0x0d4U, 0U, "fault" },
		{ 0x0d5U, 0x00d50000U | 0x15de6U | 0x10U, "execute-never" },
		{ 0x0d6U, 0x00d60000U | 0x15de6U | 0x400U, "other access permission" },
		{ 0x0d7U, 0x00d70001U, "page table" },
		{ 0x0d8U, 0x00d80000U | 0x15dc6U, "other bufferable/cacheable bits" },
		{ 0x0d9U, 0x00d90000U | 0x14de6U, "the outer-NC window type (not mixed)" },
	};
	unsigned i;

	mmu_page_set_change_hook(record_hook);
	hook_calls = 0U;
	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		mmu_page_test_l1[cases[i].section] = cases[i].entry;
		g_xil_cache_mock.count = 0U;
		CHECK(!mmu_section_set_ddr_normal_noncacheable((uintptr_t)cases[i].section << 20));
		CHECK(mmu_page_test_l1[cases[i].section] == cases[i].entry);
		CHECK(g_xil_cache_mock.count == 0U);
	}
	set_section(0x0e0U, BSP_DDR_WB);
	CHECK(!mmu_section_set_ddr_normal_noncacheable(0x0e000000U + 0x1000U));
	CHECK(!mmu_section_set_ddr_normal_noncacheable(0x0e000000U + 0x80000U));
	CHECK(!mmu_section_set_ddr_normal_noncacheable((uintptr_t)4096U << 20));
	CHECK(mmu_page_test_l1[0x0e0U] == (0x0e000000U | BSP_DDR_WB));
	CHECK(g_xil_cache_mock.count == 0U && hook_calls == 0U);
	mmu_page_set_change_hook(NULL);
}

int main(void)
{
	test_refusals_change_nothing();
	test_uncached_sections_are_accepted_as_is();
	test_split_one_page();
	test_repeat_and_second_page();
	test_range_is_write_back();
	test_pool_holds_one_split_only();
	test_outer_nc_section();
	test_outer_nc_section_refusals();
	test_nc_alias();
	test_normal_nc_section();
	test_normal_nc_section_refusals();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
