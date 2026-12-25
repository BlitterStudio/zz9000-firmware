/*
 * zz9k-busprobe: control and read the Zorro III bus probe of a ZZ9000
 * bitstream built with ZZ9000_BUS_PROBE=1 (docs/zorro-bus-probe.md).
 *
 *   zz9k-busprobe                      the probe's state
 *   zz9k-busprobe arm w|r|a [path...]  clear, then count memory writes,
 *                                      memory reads or every answered cycle
 *   zz9k-busprobe path [path...]       stop counting and set the write path
 *   zz9k-busprobe report               stop counting and print the figures
 *
 * path words select the experimental write paths: skip, post, early and
 * delay=N (0 to 15 clocks). Without one the card uses its stock path.
 *
 * Build: m68k-amigaos-gcc -O2 -m68020 -noixemul -o zz9k-busprobe zz9k-busprobe.c
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <exec/types.h>
#include <libraries/configvars.h>
#include <proto/exec.h>
#include <proto/expansion.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MNT_MANUFACTURER 0x6d6e
#define PRODUCT_Z3 4
#define HDL_REGISTERS 0x1000   /* the fabric's register window in the board */

#define BP_CAPABILITY 0x500
#define BP_CONTROL 0x504
#define BP_CYCLES 0x508
#define BP_GAPS 0x50c
#define BP_SUM_STROBE 0x510
#define BP_SUM_DTACK 0x514
#define BP_SUM_LOW 0x518
#define BP_SUM_GAP 0x51c
#define BP_MIN 0x520
#define BP_MAX 0x524
#define BP_HIST 0x800
#define BP_MAGIC 0x5a425001UL

#define BP_RUN 0x0001
#define BP_CLEAR 0x0002
#define BP_CLASS_SHIFT 2
#define BP_SKIP 0x0010
#define BP_POST 0x0020
#define BP_EARLY 0x0040
#define BP_DELAY_SHIFT 8
#define BP_PATH 0x0f70

#define CLOCK_NS 10

struct ExpansionBase *ExpansionBase;
static volatile UBYTE *regs;

static ULONG rd(ULONG off)
{
    return *(volatile ULONG *) (regs + off);
}

static void control(UWORD value)
{
    *(volatile UWORD *) (regs + BP_CONTROL) = value;
}

static const char *const class_names[4] = { "memory writes", "memory reads", "every answered cycle", "reserved" };

static void print_control(ULONG c)
{
    printf("counting: %s%s, class: %s\n", (c & BP_RUN) ? "yes" : "no", (c & 0x10000) ? " (clearing)" : "",
           class_names[(c >> BP_CLASS_SHIFT) & 3]);
    printf("write path:%s%s%s", (c & BP_SKIP) ? " skip" : "", (c & BP_POST) ? " post" : "",
           (c & BP_EARLY) ? " early" : "");
    if ((c >> BP_DELAY_SHIFT) & 15)
        printf(" delay=%lu", (c >> BP_DELAY_SHIFT) & 15);
    if (!(c & BP_PATH))
        printf(" stock");
    printf("\n");
}

static int path_words(int argc, char **argv, int first, UWORD *bits)
{
    int i;

    *bits = 0;
    for (i = first; i < argc; i++)
    {
        if (!strcmp(argv[i], "skip"))
            *bits |= BP_SKIP;
        else if (!strcmp(argv[i], "post"))
            *bits |= BP_POST;
        else if (!strcmp(argv[i], "early"))
            *bits |= BP_EARLY;
        else if (!strncmp(argv[i], "delay=", 6) && atoi(argv[i] + 6) >= 0 && atoi(argv[i] + 6) <= 15)
            *bits |= (UWORD) (atoi(argv[i] + 6) << BP_DELAY_SHIFT);
        else
        {
            printf("zz9k-busprobe: unknown path word %s\n", argv[i]);
            return 0;
        }
    }
    return 1;
}

/* sum of clocks over count cycles as nanoseconds with one decimal */
static void mean(const char *name, ULONG sum, ULONG count, ULONG lo, ULONG hi)
{
    unsigned long long tenths = count ? (unsigned long long) sum * CLOCK_NS * 10 / count : 0;

    printf("%-18s %5lu.%lu", name, (ULONG) (tenths / 10), (ULONG) (tenths % 10));
    if (lo <= hi)
        printf(" %7lu %7lu", lo * CLOCK_NS, hi * CLOCK_NS);
    printf("\n");
}

static void histogram(const char *name, ULONG first)
{
    ULONG i;
    ULONG v;

    printf("%s (ns: cycles)\n", name);
    for (i = 0; i < 64; i++)
    {
        v = rd(BP_HIST + (first + i) * 4);
        if (v)
            printf("  %s%lu: %lu\n", i == 63 ? ">=" : "", i * CLOCK_NS, v);
    }
}

static void report(void)
{
    ULONG c = rd(BP_CONTROL);
    ULONG cycles;
    ULONG gaps;
    ULONG s_strobe;
    ULONG s_dtack;
    ULONG s_low;
    ULONG s_gap;
    ULONG lo;
    ULONG hi;
    unsigned long long cycle_ps;

    control((UWORD) (c & ~(BP_RUN | BP_CLEAR)));   /* this cycle counts the last one */
    c = rd(BP_CONTROL);
    cycles = rd(BP_CYCLES);
    gaps = rd(BP_GAPS);
    s_strobe = rd(BP_SUM_STROBE);
    s_dtack = rd(BP_SUM_DTACK);
    s_low = rd(BP_SUM_LOW);
    s_gap = rd(BP_SUM_GAP);
    lo = rd(BP_MIN);
    hi = rd(BP_MAX);

    print_control(c);
    printf("cycles: %lu%s, with a gap under 2550 ns after them: %lu\n", cycles,
           cycles >= 0x1000000UL ? " (full)" : "", gaps);
    if (!cycles)
        return;
    printf("%-18s %7s %7s %7s\n", "ns as the card sees", "mean", "min", "max");
    mean("/FCS to strobes", s_strobe, cycles, lo >> 24, hi >> 24);
    mean("/FCS to DTACK", s_dtack, cycles, (lo >> 16) & 255, (hi >> 16) & 255);
    mean("/FCS low", s_low, cycles, (lo >> 8) & 255, (hi >> 8) & 255);
    mean("DTACK to the end", s_low - s_dtack, cycles, 1, 0);
    if (gaps)
    {
        mean("gap", s_gap, gaps, lo & 255, hi & 255);
        cycle_ps = (unsigned long long) s_low * CLOCK_NS * 1000 / cycles +
                   (unsigned long long) s_gap * CLOCK_NS * 1000 / gaps;
        printf("cycle: %lu.%lu ns, at four bytes a cycle %lu KB/s\n", (ULONG) (cycle_ps / 1000),
               (ULONG) (cycle_ps % 1000 / 100), (ULONG) (4000000000ULL / cycle_ps));
    }
    if (c & BP_EARLY)
        printf("With the early path DTACK follows DOE at the pin: its figures are exact to 10 ns.\n");
    else
        printf("At the pins DTACK comes about 15 ns later than the card sees it here.\n");
    histogram("/FCS low", 0);
    histogram("/FCS to DTACK", 64);
    histogram("DTACK to the end", 128);
    histogram("gap", 192);
}

int main(int argc, char **argv)
{
    struct ConfigDev *cd;
    UWORD bits;
    int rc = 0;

    ExpansionBase = (struct ExpansionBase *) OpenLibrary((CONST_STRPTR) "expansion.library", 0);
    if (!ExpansionBase)
        return 20;
    cd = FindConfigDev(NULL, MNT_MANUFACTURER, PRODUCT_Z3);
    CloseLibrary((struct Library *) ExpansionBase);
    if (!cd)
    {
        printf("zz9k-busprobe: no ZZ9000 on Zorro III\n");
        return 10;
    }
    regs = (volatile UBYTE *) cd->cd_BoardAddr + HDL_REGISTERS;
    if (rd(BP_CAPABILITY) != BP_MAGIC)
    {
        printf("zz9k-busprobe: this bitstream has no bus probe (0x%08lx)\n", rd(BP_CAPABILITY));
        return 10;
    }

    if (argc < 2)
        print_control(rd(BP_CONTROL));
    else if (!strcmp(argv[1], "arm") && argc >= 3 && strchr("wra", argv[2][0]) && argv[2][0] && !argv[2][1])
    {
        if (!path_words(argc, argv, 3, &bits))
            return 10;
        bits |= (UWORD) ((argv[2][0] == 'w' ? 0 : argv[2][0] == 'r' ? 1 : 2) << BP_CLASS_SHIFT);
        control(bits | BP_RUN | BP_CLEAR);
        print_control(rd(BP_CONTROL));
    }
    else if (!strcmp(argv[1], "path"))
    {
        if (!path_words(argc, argv, 2, &bits))
            return 10;
        control((UWORD) ((rd(BP_CONTROL) & (3 << BP_CLASS_SHIFT)) | bits));
        print_control(rd(BP_CONTROL));
    }
    else if (!strcmp(argv[1], "report"))
        report();
    else
    {
        printf("usage: zz9k-busprobe [arm w|r|a [path...] | path [path...] | report]\n"
               "path: skip post early delay=0..15\n");
        rc = 10;
    }
    return rc;
}
