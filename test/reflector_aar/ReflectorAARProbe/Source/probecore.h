/*
 * probecore.h -- ReflectorAARProbe: the parts that need no AmigaOS (the
 * scene stream, the comparison, the numbers and the result rows), so a
 * host test runs them as they run on the Amiga: Test/test_probecore.c,
 * "make test" in the probe's source drawer (in Reflector's tree:
 * zz/probe/test_probecore.c, gmake -f zz/zz.mk probe-test). C89.
 *
 * Copyright (c) 2026 Marcus Gerards
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef PROBECORE_H
#define PROBECORE_H

#include <exec/types.h>

/* ---- the scene: an RZZT stream ------------------------------------------
 * "RZZT", 5, the frame's PROBE_FRAME_WORDS words, the blob's bytes, the
 * blob (a prepared scene, opaque here), the pictures' count (must be 0),
 * big-endian 32-bit words throughout. The probe hands the frame and the
 * blob to reflectorzz.library as they are (RZZA_Frame, RZZA_SceneBytes). */
#define PROBE_RZZT_MAGIC    0x525A5A54UL    /* "RZZT" */
#define PROBE_RZZT_VERSION  5UL
#define PROBE_FRAME_WORDS   24
#define PROBE_FR_LOOK       0               /* frame word: the look */
#define PROBE_FR_W          1               /* ... the width */
#define PROBE_FR_H          2               /* ... the height */
#define PROBE_FR_BANDH      21              /* ... a band's rows (0: the whole frame) */

#define PROBE_SCENE_OK          0
#define PROBE_SCENE_LENGTH      1           /* cut off, or longer than it says */
#define PROBE_SCENE_MAGIC       2           /* not RZZT */
#define PROBE_SCENE_VERSION     3           /* another version */
#define PROBE_SCENE_PICTURES    4           /* it names pictures */
#define PROBE_SCENE_SIZE        5           /* a size out of bounds */

typedef struct ProbeScene
{
    const ULONG *frame;     /* PROBE_FRAME_WORDS words */
    const ULONG *blob;      /* blobBytes / 4 words */
    ULONG        blobBytes;
    LONG         look;
    LONG         w, h;
} ProbeScene;

/* Splits the stream (words, nwords long) into ps: PROBE_SCENE_... */
LONG Probe_ParseScene(const ULONG *words, ULONG nwords, ProbeScene *ps);

/* ---- pictures ------------------------------------------------------------ */

/* FNV-1a over n bytes (as rzzhost and RZZTest print a picture's sum);
 * Probe_SumFrom carries a sum on over more bytes (from PROBE_SUM_START) */
#define PROBE_SUM_START     2166136261UL
ULONG Probe_Sum(const UBYTE *p, ULONG n);
ULONG Probe_SumFrom(ULONG h, const UBYTE *p, ULONG n);

/* The tone map: TONE_ROWS rows of 256, for the RGBE exponents
 * PROBE_TONE_EMIN .. PROBE_TONE_EMAX (Reflector's default: filmic, 0 EV);
 * below is black, above white. */
#define PROBE_TONE_EMIN     108
#define PROBE_TONE_EMAX     136
#define PROBE_TONE_ROWS     (PROBE_TONE_EMAX - PROBE_TONE_EMIN + 1)

typedef struct ProbeTone
{
    const UBYTE *lut;       /* PROBE_TONE_ROWS * 256 */
    const UBYTE *rgbe;      /* n pixels */
    UBYTE       *rgb;       /* n * 3 bytes out */
    LONG         n;
} ProbeTone;

void Probe_ToneRow(const ProbeTone *t);

/* The card's picture against the reference: both w x h RGBE. */
typedef struct ProbeCmp
{
    const UBYTE *card;
    const UBYTE *ref;
    const UBYTE *lut;       /* the tone map, for the shown channels */
    LONG         w, h;
} ProbeCmp;

typedef struct ProbeDiff
{
    ULONG pixels;           /* pixels that differ (any RGBE byte) */
    ULONG bytes;            /* RGBE bytes that differ */
    LONG  maxRgbe;          /* the largest difference of an RGBE byte */
    LONG  maxShown;         /* ... of a shown 8-bit channel (the PPM's) */
    LONG  firstX, firstY;   /* the first pixel that differs; -1 when none */
    UBYTE firstCard[4];     /* its RGBE, the card's */
    UBYTE firstRef[4];      /* ... and the reference's */
    LONG  x0, y0, x1, y1;   /* the box round them all */
} ProbeDiff;

void Probe_Compare(const ProbeCmp *c, ProbeDiff *d);

/* ---- numbers --------------------------------------------------------------- */

#define PROBE_MAXRUNS       64

/* The median of n values (n <= PROBE_MAXRUNS; an even count: the mean of
 * the two middle ones, rounded down); 0 for n = 0. */
ULONG Probe_Median(const ULONG *v, LONG n);

/* E-clock ticks to milliseconds, without 64-bit arithmetic */
ULONG Probe_TicksToMs(ULONG ticks, ULONG freq);

/* ---- text ------------------------------------------------------------------ */

#define PROBE_LINEMAX       320     /* a buffer for any line below */

/* A growing line: the Append calls never write past PROBE_LINEMAX - 1. */
typedef struct ProbeLine
{
    char *buf;
    LONG  len;
} ProbeLine;

void Probe_LineStart(ProbeLine *l, char *buf);
void Probe_Append(ProbeLine *l, const char *s);
void Probe_AppendNum(ProbeLine *l, ULONG v);
void Probe_AppendSigned(ProbeLine *l, LONG v);
void Probe_AppendHex(ProbeLine *l, ULONG v);                    /* 8 digits */
void Probe_AppendFixed(ProbeLine *l, ULONG v, LONG places);     /* v / 10^places */
void Probe_AppendVersion(ProbeLine *l, ULONG v);                /* major << 16 | minor */
void Probe_AppendMiB(ProbeLine *l, ULONG bytes);                /* "70.2 MiB" */

/* One row of the result table (#330's style), and its header lines */
typedef struct ProbeRow
{
    const char *load;       /* "Idle", "MiniGL", ... */
    LONG  runs;
    LONG  matched;          /* pictures equal to the reference */
    ULONG medianMs;         /* 68k-timed, start to the whole picture */
    ULONG minMs, maxMs;
    ULONG cardMs;           /* the median of the card's own clock */
    ULONG idleMs;           /* the idle median to compare with; 0: none */
    ULONG rays;             /* rays a render casts */
} ProbeRow;

void Probe_TableHead(char *buf, LONG line);     /* line 0 or 1 */
void Probe_TableRow(const ProbeRow *row, char *buf);

/* One row of the round-trip table (PING): a way of waiting, its times in
 * microseconds */
typedef struct ProbePing
{
    const char *way;        /* "polled", "signalled" */
    ULONG bytes;            /* the PING's size */
    LONG  runs;
    LONG  ok;               /* echoes and sums right */
    ULONG medianUs, minUs, maxUs;
    ULONG cardUs;           /* the median of the library's own (owner-side) time */
} ProbePing;

void Probe_PingHead(char *buf, LONG line);      /* line 0 or 1 */
void Probe_PingRow(const ProbePing *row, char *buf);

/* reflectorzz.library's RZZERR_... codes: a short name, and the return
 * code the probe ends with (10: this Amiga or card cannot run it; 20: a
 * failure) */
const char *Probe_ErrName(LONG err);
LONG Probe_ErrRc(LONG err);

#endif /* PROBECORE_H */
