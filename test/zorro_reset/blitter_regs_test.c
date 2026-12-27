/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The blitter operand registers across an Amiga reset (blitter_regs.h). */

#include <stdio.h>
#include <string.h>

#include "blitter_regs.h"

/* The state comparison below is over the raw bytes. */
_Static_assert(sizeof(struct blitter_regs) == 6 * 4 + 12 * 2,
	       "struct blitter_regs has padding or a field this test misses");

static int failures;

#define CHECK(cond) do { \
	if (!(cond)) { \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		failures++; \
	} \
} while (0)

/* What main() does with the operands when the reset watch reports a reset. */
static void amiga_reset(struct blitter_regs *regs)
{
	blitter_regs_init(regs);
}

static void reset_restores_the_start_values(void)
{
	struct blitter_regs fresh;
	struct blitter_regs used;

	memset(&fresh, 0, sizeof(fresh));
	blitter_regs_init(&fresh);

	memset(&used, 0xA5, sizeof(used));
	amiga_reset(&used);
	CHECK(memcmp(&used, &fresh, sizeof(used)) == 0);

	/* The values a freshly loaded Zorro II driver assumes the card holds
	 * (the register caches in its mntgfx-gcc.c; 2 is its
	 * MNTVA_COLOR_32BIT). */
	CHECK(used.src_offset == 0 && used.dst_offset == 0);
	CHECK(used.rgb == 0 && used.dst_pitch == 0);
	CHECK(used.colormode == 2 && used.colormode_hibyte == 0);
	CHECK(used.x1 == 0 && used.y1 == 0);
	CHECK(used.x2 == 0 && used.y2 == 0);
	CHECK(used.x3 == 0 && used.y3 == 0);
}

static void first_pan_after_reset_has_no_old_offset(void)
{
	struct blitter_regs regs;

	/* The last session left a 16-bit screen panned by (300, 200). */
	blitter_regs_init(&regs);
	regs.x1 = 300;
	regs.y1 = 200;
	regs.x2 = 1024;
	regs.colormode = MNTVA_COLOR_16BIT565;
	CHECK(blitter_regs_pan_offset(&regs, 0x10000) ==
	      0x10000 + 300 * 2 + 200 * 1024 * 2);

	amiga_reset(&regs);

	/* SetPanning(0, 0) on a 32-bit screen: the new driver writes only
	 * the width, it believes X1, Y1 and the colour mode are in place. */
	regs.x2 = 640;
	CHECK(blitter_regs_pan_offset(&regs, 0x10000) == 0x10000);
}

int main(void)
{
	reset_restores_the_start_values();
	first_pan_after_reset_has_no_old_offset();

	if (failures) {
		printf("%d blitter register test(s) failed\n", failures);
		return 1;
	}
	printf("blitter register tests passed\n");
	return 0;
}
