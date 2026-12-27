/*
 * zz9k-busprobe: control and read the Zorro III bus probe of a ZZ9000
 * bitstream built with ZZ9000_BUS_PROBE=1 (docs/zorro-bus-probe.md).
 *
 *   zz9k-busprobe                      the probe's state
 *   zz9k-busprobe arm w|r|a [path...]  clear, then count memory writes,
 *                                      memory reads or every answered cycle
 *   zz9k-busprobe path [path...]       stop counting and set the write path
 *   zz9k-busprobe report               stop counting and print the figures
 *   zz9k-busprobe verify               write bytes, words and longwords, at
 *                                      every alignment, into a bitmap on the
 *                                      card and read them back
 *   zz9k-busprobe mode [safe|fast|fastest]
 *                                      show or set the firmware's Zorro III
 *                                      level (docs/configuration.md)
 *   zz9k-busprobe latency [n [max_gap_us [r]]]
 *                                      time n register accesses (2000), each
 *                                      after a random pause of up to
 *                                      max_gap_us (300): writes, or with r
 *                                      reads
 *   zz9k-busprobe poke offset value    write a 16-bit word to a board
 *                                      register, both in hexadecimal
 *
 * verify, mode, latency and poke need no probe. path words select the
 * experimental write paths: gate, early and delay=N (0 to 15 clocks). Without
 * one the card uses the path that mode shows.
 *
 * Build: m68k-amigaos-gcc -O2 -m68020 -noixemul -o zz9k-busprobe zz9k-busprobe.c
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <exec/types.h>
#include <intuition/screens.h>
#include <libraries/Picasso96.h>
#include <libraries/configvars.h>
#include <proto/exec.h>
#include <proto/expansion.h>
#include <proto/intuition.h>
#include <proto/Picasso96.h>
#include <devices/timer.h>
#include <proto/timer.h>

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
#define BP_GATE 0x0010
#define BP_EARLY 0x0040
#define BP_DELAY_SHIFT 8
#define BP_PATH 0x0f50

#define CLOCK_NS 10

/* firmware registers, at the start of the board */
#define REG_CONFIG_KEY 0xe8     /* write a key; read its value and present flag */
#define REG_Z3_WRITE 0x140
#define KEY_Z3_WRITE 50

struct ExpansionBase *ExpansionBase;
struct IntuitionBase *IntuitionBase;
struct Library *P96Base;
static volatile UBYTE *board;
static volatile UBYTE *regs;

static const char *mode_name(int level)
{
    return level == 3 ? "fastest" : level ? "fast" : "safe";
}

/* The level the firmware reports: 0 safe, 1 fast, 3 fastest, or -1 when the
 * card has one write path only. */
static int write_mode(void)
{
    ULONG v;

    Forbid();
    *(volatile UWORD *) (board + REG_CONFIG_KEY) = KEY_Z3_WRITE;
    v = *(volatile ULONG *) (board + REG_CONFIG_KEY);
    Permit();
    return (v & 0xffff) == 1 ? (int) ((v >> 16) & 3) : -1;
}

static int mode(const char *want)
{
    int now = write_mode();
    int level;

    if (now < 0)
    {
        printf("zz9k-busprobe: this firmware has one write path\n");
        return 10;
    }
    if (want)
    {
        if (!strcmp(want, "safe"))
            level = 0;
        else if (!strcmp(want, "fast"))
            level = 1;
        else if (!strcmp(want, "fastest"))
            level = 3;
        else
        {
            printf("usage: zz9k-busprobe mode [safe|fast|fastest]\n");
            return 10;
        }
        *(volatile UWORD *) (board + REG_Z3_WRITE) = (UWORD) level;
        now = write_mode();
        if (now != level)
        {
            printf("zz9k-busprobe: the card is at %s, not %s\n",
                   mode_name(now), want);
            return 5;
        }
    }
    printf("write path: %s\n", mode_name(now));
    return 0;
}

static ULONG rd(ULONG off);
static void print_control(ULONG c);

static ULONG rd(ULONG off)
{
    return *(volatile ULONG *) (regs + off);
}

static void control(UWORD value)
{
    *(volatile UWORD *) (regs + BP_CONTROL) = value;
}

struct Device *TimerBase;

/* How long a register access that the ARM answers takes, n times with a
 * pause of up to max_gap_us without bus traffic before each: a write to the
 * debug register, which does nothing, or a read of the firmware version. */
static int latency(ULONG n, ULONG max_gap_us, int read)
{
    static const ULONG edges[11] = { 3, 5, 10, 20, 40, 80, 160, 320, 640, 1280, 2560 };
    struct timerequest tr;
    struct EClockVal a, b;
    ULONG hist[12];
    ULONG freq, i, k, us, gap, seed = 20261227, lo = ~0UL, hi = 0, calib = ~0UL;
    unsigned long long sum = 0;
    volatile UWORD sink;

    if (OpenDevice((CONST_STRPTR) TIMERNAME, UNIT_ECLOCK, (struct IORequest *) &tr, 0))
    {
        printf("zz9k-busprobe: no timer.device\n");
        return 10;
    }
    TimerBase = tr.tr_node.io_Device;
    memset(hist, 0, sizeof(hist));
    freq = ReadEClock(&a);
    Forbid();
    for (i = 0; i < 64; i++)
    {
        ReadEClock(&a);
        ReadEClock(&b);
        if (b.ev_lo - a.ev_lo < calib)
            calib = b.ev_lo - a.ev_lo;
    }
    for (i = 0; i < n; i++)
    {
        seed = seed * 1103515245UL + 12345UL;
        gap = (ULONG) ((unsigned long long) ((seed >> 8) % (max_gap_us + 1)) * freq / 1000000UL);
        ReadEClock(&a);
        do
            ReadEClock(&b);
        while (b.ev_lo - a.ev_lo < gap);
        ReadEClock(&a);
        if (read)
            sink = *(volatile UWORD *) (board + 0xc0);
        else
            *(volatile UWORD *) (board + 0xfc) = 0;
        ReadEClock(&b);
        us = (ULONG) ((unsigned long long) (b.ev_lo - a.ev_lo - calib) * 1000000UL / freq);
        sum += us;
        if (us < lo)
            lo = us;
        if (us > hi)
            hi = us;
        for (k = 0; k < 11 && us >= edges[k]; k++)
            ;
        hist[k]++;
    }
    Permit();
    (void) sink;
    CloseDevice((struct IORequest *) &tr);
    printf("%lu register %s, a pause of up to %lu us before each\n", n, read ? "reads" : "writes", max_gap_us);
    printf("us: mean %lu, shortest %lu, longest %lu (timer step %lu ns)\n", n ? (ULONG) (sum / n) : 0, lo, hi,
           1000000000UL / freq);
    for (k = 0; k < 12; k++)
        if (hist[k])
        {
            if (k < 11)
                printf("  under %4lu us: %lu\n", edges[k], hist[k]);
            else
                printf("  longer:        %lu\n", hist[k]);
        }
    return 0;
}

static const char *const class_names[4] = { "memory writes", "memory reads", "every answered cycle", "reserved" };

static void print_control(ULONG c)
{
    printf("counting: %s%s, class: %s\n", (c & BP_RUN) ? "yes" : "no", (c & 0x10000) ? " (clearing)" : "",
           class_names[(c >> BP_CLASS_SHIFT) & 3]);
    printf("write path:%s%s", (c & BP_GATE) ? " gate" : "", (c & BP_EARLY) ? " early" : "");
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
        if (!strcmp(argv[i], "gate"))
            *bits |= BP_GATE;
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
    if (c & (BP_EARLY | BP_GATE))
        printf("On this path DTACK follows DOE or the strobes at the pin: its figures are exact to 10 ns.\n");
    else
        printf("At the pins DTACK comes about 15 ns later than the card sees it here.\n");
    histogram("/FCS low", 0);
    histogram("/FCS to DTACK", 64);
    histogram("DTACK to the end", 128);
    histogram("gap", 192);
}

/* what byte i of the test area holds after pass p */
static UBYTE want(ULONG i, ULONG p)
{
    return (UBYTE) ((i * 167 + (i >> 8) * 59 + p * 101 + 29) ^ (i >> 3));
}

#define VERIFY_BYTES 0x10000UL

static ULONG check(volatile UBYTE *m, ULONG p, const char *what)
{
    ULONG i;
    ULONG bad = 0;
    ULONG first = 0;

    for (i = 0; i < VERIFY_BYTES; i++)
        if (m[i] != want(i, p) && !bad++)
            first = i;
    if (bad)
        printf("%-32s FAIL: %lu wrong bytes, the first at %lu (0x%02x, want 0x%02x)\n", what, bad, first,
               (unsigned) m[first], (unsigned) want(first, p));
    else
        printf("%-32s ok\n", what);
    return bad;
}

/* Every write is one or more bus cycles of its own: nothing here may be
 * merged or reordered, so the pointers are volatile. Sizes 1, 2 and 4 at
 * every start address modulo 4; a 68060 splits the unaligned ones. */
static ULONG verify_area(volatile UBYTE *m)
{
    ULONG i;
    ULONG p = 0;
    ULONG bad = 0;
    ULONG off;

    for (i = 0; i < VERIFY_BYTES; i += 4)
        *(volatile ULONG *) (m + i) = ((ULONG) want(i, p) << 24) | ((ULONG) want(i + 1, p) << 16) |
                                      ((ULONG) want(i + 2, p) << 8) | want(i + 3, p);
    bad += check(m, p, "longwords");
    p++;
    for (i = 0; i < VERIFY_BYTES; i++)
        m[i] = want(i, p);
    bad += check(m, p, "bytes, upwards");
    p++;
    for (i = VERIFY_BYTES; i-- > 0;)
        m[i] = want(i, p);
    bad += check(m, p, "bytes, downwards");
    for (off = 0; off < 2; off++)
    {
        p++;
        m[0] = want(0, p);
        m[VERIFY_BYTES - 1] = want(VERIFY_BYTES - 1, p);
        for (i = off; i + 2 <= VERIFY_BYTES; i += 2)
            *(volatile UWORD *) (m + i) = (UWORD) ((want(i, p) << 8) | want(i + 1, p));
        bad += check(m, p, off ? "words at odd addresses" : "words");
    }
    for (off = 1; off < 4; off++)
    {
        p++;
        for (i = 0; i < 4; i++)
        {
            m[i] = want(i, p);
            m[VERIFY_BYTES - 1 - i] = want(VERIFY_BYTES - 1 - i, p);
        }
        for (i = off; i + 4 <= VERIFY_BYTES; i += 4)
            *(volatile ULONG *) (m + i) = ((ULONG) want(i, p) << 24) | ((ULONG) want(i + 1, p) << 16) |
                                          ((ULONG) want(i + 2, p) << 8) | want(i + 3, p);
        bad += check(m, p, off == 1 ? "longwords at address 1 mod 4" :
                           off == 2 ? "longwords at address 2 mod 4" : "longwords at address 3 mod 4");
    }
    p++;
    /* a byte, a word and a longword in turn, 7 bytes a round */
    for (i = 0; i + 7 <= VERIFY_BYTES; i += 7)
    {
        m[i] = want(i, p);
        *(volatile UWORD *) (m + i + 1) = (UWORD) ((want(i + 1, p) << 8) | want(i + 2, p));
        *(volatile ULONG *) (m + i + 3) = ((ULONG) want(i + 3, p) << 24) | ((ULONG) want(i + 4, p) << 16) |
                                          ((ULONG) want(i + 5, p) << 8) | want(i + 6, p);
    }
    for (; i < VERIFY_BYTES; i++)
        m[i] = want(i, p);
    bad += check(m, p, "byte, word, longword in turn");
    return bad;
}

/* an off-screen bitmap on the board, as GLBench's card tests allocate one */
static int verify(void)
{
    struct Screen *scr;
    struct BitMap *bm;
    struct RenderInfo ri;
    volatile UBYTE *m;
    LONG lock;
    ULONG bpr;
    ULONG bad = 0;
    int rc = 10;

    IntuitionBase = (struct IntuitionBase *) OpenLibrary((CONST_STRPTR) "intuition.library", 39);
    P96Base = OpenLibrary((CONST_STRPTR) "Picasso96API.library", 2);
    scr = (IntuitionBase && P96Base) ? LockPubScreen(NULL) : NULL;
    if (!scr || !p96GetBitMapAttr(scr->RastPort.BitMap, P96BMA_ISP96))
        printf("zz9k-busprobe: the default public screen is no Picasso96 screen\n");
    else if ((bm = p96AllocBitMap(1024, 128, p96GetBitMapAttr(scr->RastPort.BitMap, P96BMA_DEPTH), 0,
                                  scr->RastPort.BitMap,
                                  (RGBFTYPE) p96GetBitMapAttr(scr->RastPort.BitMap, P96BMA_RGBFORMAT))) == NULL)
        printf("zz9k-busprobe: Picasso96 gave no bitmap\n");
    else
    {
        lock = p96LockBitMap(bm, (UBYTE *) &ri, sizeof(ri));
        m = (volatile UBYTE *) p96GetBitMapAttr(bm, P96BMA_MEMORY);
        bpr = p96GetBitMapAttr(bm, P96BMA_BYTESPERROW);
        if (!lock || !m || !p96GetBitMapAttr(bm, P96BMA_ISONBOARD) || bpr * 128 < VERIFY_BYTES)
            printf("zz9k-busprobe: the bitmap is not on the board\n");
        else
        {
            if (write_mode() >= 0)
                printf("write path: %s\n", mode_name(write_mode()));
            /* a probe experiment replaces or delays that path */
            if (rd(BP_CAPABILITY) == BP_MAGIC && (rd(BP_CONTROL) & BP_PATH))
                print_control(rd(BP_CONTROL));
            printf("64 KB at 0x%08lx\n", (ULONG) m);
            bad = verify_area(m);
            printf(bad ? "verify: FAILED\n" : "verify: every write read back\n");
            rc = bad ? 5 : 0;
        }
        if (lock)
            p96UnlockBitMap(bm, lock);
        p96FreeBitMap(bm);
    }
    if (scr)
        UnlockPubScreen(NULL, scr);
    if (P96Base)
        CloseLibrary(P96Base);
    if (IntuitionBase)
        CloseLibrary((struct Library *) IntuitionBase);
    return rc;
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
    board = (volatile UBYTE *) cd->cd_BoardAddr;
    regs = board + HDL_REGISTERS;
    if (argc >= 2 && !strcmp(argv[1], "verify"))
        return verify();            /* any bitstream: it tests the path in use */
    if (argc >= 2 && !strcmp(argv[1], "mode"))
        return mode(argc >= 3 ? argv[2] : NULL);
    if (argc >= 2 && !strcmp(argv[1], "latency"))
        return latency(argc >= 3 ? strtoul(argv[2], NULL, 10) : 2000, argc >= 4 ? strtoul(argv[3], NULL, 10) : 300,
                       argc >= 5 && argv[4][0] == 'r');
    if (argc == 4 && !strcmp(argv[1], "poke"))
    {
        /* a 16-bit write to a card register, for firmware diagnostics */
        *(volatile UWORD *) (board + strtoul(argv[2], NULL, 16)) = (UWORD) strtoul(argv[3], NULL, 16);
        return 0;
    }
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
        printf("usage: zz9k-busprobe [arm w|r|a [path...] | path [path...] | report | verify |\n"
               "       mode [safe|fast|fastest]]\n"
               "path: gate early delay=0..15\n");
        rc = 10;
    }
    return rc;
}
