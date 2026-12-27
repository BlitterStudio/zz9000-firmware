/*
 * zz9k-gfxbench: time single graphics.library calls on a Picasso96 screen,
 * in microseconds a call. For finding out where the time of an accelerated
 * call goes: run it with the firmware's blitter timing (REG_ZZ_DEBUG_TIMER)
 * or the bus probe and subtract.
 *
 *   zz9k-gfxbench [depth] [test...]    depth 8 (default), 16 or 32
 *
 * Tests: rect1 rectn rect100 rect400 hline text1 text text60 tmpl blt64
 *        scroll chunky
 *
 * Build: m68k-amigaos-gcc -O2 -m68020 -noixemul -o zz9k-gfxbench zz9k-gfxbench.c
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <devices/timer.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <intuition/screens.h>
#include <libraries/Picasso96.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/Picasso96.h>
#include <proto/timer.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Device *TimerBase;
struct Library *P96Base;
struct IntuitionBase *IntuitionBase;
struct GfxBase *GfxBase;

static ULONG eclock_hz;
static struct RastPort *rp;
static struct BitMap *off64;
static UBYTE *tmpl;
static UBYTE *chunky;
static ULONG seed = 1;

static ULONG rnd(ULONG n)
{
    seed = seed * 1103515245UL + 12345UL;
    return (seed >> 8) % n;
}

static void t_rect1(void)   { ULONG x = rnd(640), y = rnd(480); SetAPen(rp, rnd(255) + 1); RectFill(rp, x, y, x, y); }
static void t_rectn(void)   { RectFill(rp, 100, 100, 100, 100); }
static void t_text1(void)   { Move(rp, rnd(480), 8 + rnd(470)); Text(rp, (CONST_STRPTR) "T", 1); }
static void t_text60(void)  { Move(rp, rnd(150), 8 + rnd(470)); Text(rp, (CONST_STRPTR) "The quick brown fox jumps over the lazy dog, again and again", 60); }
static void t_rect100(void) { ULONG x = rnd(540), y = rnd(380); SetAPen(rp, rnd(255) + 1); RectFill(rp, x, y, x + 99, y + 99); }
static void t_rect400(void) { ULONG x = rnd(240), y = rnd(180); SetAPen(rp, rnd(255) + 1); RectFill(rp, x, y, x + 399, y + 299); }
static void t_hline(void)   { ULONG x = rnd(240), y = rnd(480); Move(rp, x, y); Draw(rp, x + 399, y); }
static void t_text(void)    { Move(rp, rnd(480), 8 + rnd(470)); Text(rp, (CONST_STRPTR) "The quick brown fox", 19); }
static void t_tmpl(void)    { BltTemplate((PLANEPTR) tmpl, 0, 20, rp, rnd(480), rnd(470), 152, 8); }
static void t_blt64(void)   { BltBitMapRastPort(off64, 0, 0, rp, rnd(576), rnd(416), 64, 64, 0xc0); }
static void t_scroll(void)  { ScrollRaster(rp, 0, 1, 0, 0, 639, 479); }
static void t_chunky(void)  { WriteChunkyPixels(rp, 0, 0, 319, 199, chunky, 320); }

static const struct
{
    const char *name;
    void (*fn)(void);
    ULONG calls;
} tests[] = {
    { "rect1", t_rect1, 4000 },   { "rectn", t_rectn, 4000 },     { "rect100", t_rect100, 4000 },
    { "rect400", t_rect400, 2000 },
    { "hline", t_hline, 4000 },   { "text1", t_text1, 2000 },     { "text", t_text, 2000 },
    { "text60", t_text60, 1000 }, { "tmpl", t_tmpl, 2000 },
    { "blt64", t_blt64, 4000 },   { "scroll", t_scroll, 300 },    { "chunky", t_chunky, 40 },
};

static void run(unsigned i)
{
    struct EClockVal a, b;
    ULONG n;
    unsigned long long ticks;

    seed = 1;
    for (n = 0; n < 8; n++)
        tests[i].fn();
    WaitBlit();
    ReadEClock(&a);
    for (n = 0; n < tests[i].calls; n++)
        tests[i].fn();
    WaitBlit();
    ReadEClock(&b);
    ticks = (((unsigned long long) b.ev_hi << 32) | b.ev_lo) - (((unsigned long long) a.ev_hi << 32) | a.ev_lo);
    printf("%-8s %8lu.%lu us a call\n", tests[i].name,
           (ULONG) (ticks * 1000000ULL / eclock_hz / tests[i].calls),
           (ULONG) (ticks * 10000000ULL / eclock_hz / tests[i].calls % 10));
}

int main(int argc, char **argv)
{
    struct timerequest tr;
    struct EClockVal now;
    struct Screen *scr;
    ULONG depth = 8;
    unsigned i;
    int first = 1, k, any = 0;

    if (argc > 1 && atoi(argv[1]) > 0)
    {
        depth = (ULONG) atoi(argv[1]);
        first = 2;
    }
    IntuitionBase = (struct IntuitionBase *) OpenLibrary((CONST_STRPTR) "intuition.library", 39);
    GfxBase = (struct GfxBase *) OpenLibrary((CONST_STRPTR) "graphics.library", 40);
    P96Base = OpenLibrary((CONST_STRPTR) "Picasso96API.library", 2);
    if (!IntuitionBase || !GfxBase || !P96Base || OpenDevice((CONST_STRPTR) TIMERNAME, UNIT_ECLOCK, (struct IORequest *) &tr, 0))
    {
        printf("zz9k-gfxbench: libraries or timer.device missing\n");
        return 10;
    }
    TimerBase = tr.tr_node.io_Device;
    eclock_hz = ReadEClock(&now);
    scr = p96OpenScreenTags(P96SA_Width, 640, P96SA_Height, 480, P96SA_Depth, depth, P96SA_Quiet, TRUE,
                            P96SA_AutoScroll, FALSE, TAG_DONE);
    tmpl = AllocVec(20 * 8, MEMF_FAST);
    chunky = AllocVec(320 * 200, MEMF_FAST);
    if (!scr || !tmpl || !chunky)
    {
        printf("zz9k-gfxbench: no screen or no memory\n");
    }
    else
    {
        rp = &scr->RastPort;
        off64 = AllocBitMap(64, 64, depth, BMF_MINPLANES, rp->BitMap);
        for (i = 0; i < 160; i++)
            tmpl[i] = (UBYTE) (0x5a ^ (i * 37));
        for (i = 0; i < 64000; i++)
            chunky[i] = (UBYTE) i;
        SetDrMd(rp, JAM1);
        SetAPen(rp, 1);
        printf("%lux480x%lu, %s\n", 640UL, depth,
               off64 && p96GetBitMapAttr(off64, P96BMA_ISONBOARD) ? "off-screen bitmap on the board"
                                                                 : "off-screen bitmap NOT on the board");
        for (k = first; k < argc; k++)
            for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
                if (!strcmp(argv[k], tests[i].name))
                {
                    run(i);
                    any = 1;
                }
        if (!any && off64)
            for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
                run(i);
        if (off64)
            FreeBitMap(off64);
    }
    if (scr)
        p96CloseScreen(scr);
    FreeVec(tmpl);
    FreeVec(chunky);
    CloseDevice((struct IORequest *) &tr);
    return 0;
}
