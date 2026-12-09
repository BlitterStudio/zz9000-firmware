/*
 * probecore.c -- ReflectorAARProbe: the parts that need no AmigaOS
 * (probecore.h). C89, no library calls at all.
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

#include "probecore.h"

/* ---- the scene ---------------------------------------------------------- */

LONG Probe_ParseScene(const ULONG *words, ULONG nwords, ProbeScene *ps)
{
    ULONG bytes, blobWords;

    if (nwords < 2)
        return PROBE_SCENE_LENGTH;
    if (words[0] != PROBE_RZZT_MAGIC)
        return PROBE_SCENE_MAGIC;
    if (words[1] != PROBE_RZZT_VERSION)
        return PROBE_SCENE_VERSION;
    if (nwords < 2UL + PROBE_FRAME_WORDS + 2UL)
        return PROBE_SCENE_LENGTH;
    bytes = words[2 + PROBE_FRAME_WORDS];
    if (bytes & 3UL)
        return PROBE_SCENE_LENGTH;
    blobWords = bytes / 4UL;
    if (blobWords > nwords - (3UL + PROBE_FRAME_WORDS + 1UL)
        || nwords != 3UL + PROBE_FRAME_WORDS + blobWords + 1UL)
        return PROBE_SCENE_LENGTH;
    if (words[3 + PROBE_FRAME_WORDS + blobWords] != 0)
        return PROBE_SCENE_PICTURES;
    ps->frame = words + 2;
    ps->blob = words + 3 + PROBE_FRAME_WORDS;
    ps->blobBytes = bytes;
    ps->look = (LONG) ps->frame[PROBE_FR_LOOK];
    ps->w = (LONG) ps->frame[PROBE_FR_W];
    ps->h = (LONG) ps->frame[PROBE_FR_H];
    if (ps->frame[PROBE_FR_W] < 8 || ps->frame[PROBE_FR_W] > 4096
        || ps->frame[PROBE_FR_H] < 8 || ps->frame[PROBE_FR_H] > 4096
        || ps->frame[PROBE_FR_BANDH] != 0 || bytes == 0)
        return PROBE_SCENE_SIZE;
    return PROBE_SCENE_OK;
}

/* ---- pictures ------------------------------------------------------------ */

ULONG Probe_SumFrom(ULONG h, const UBYTE *p, ULONG n)
{
    ULONG i;

    for (i = 0; i < n; i++)
    {
        h ^= p[i];
        /* h *= 16777619 (2^24 + 403), as shifts: no 32-bit multiply,
         * which a 68000 would call a library for */
        h += (h << 1) + (h << 4) + (h << 7) + (h << 8) + (h << 24);
        h &= 0xFFFFFFFFUL;              /* (a host ULONG may be wider) */
    }
    return h;
}

ULONG Probe_Sum(const UBYTE *p, ULONG n)
{
    return Probe_SumFrom(PROBE_SUM_START, p, n);
}

/* Pixel i of t shown: RGBE to three bytes, as Reflector's Tone_Convert */
static void tone_px(const ProbeTone *t, LONG i)
{
    LONG e;
    const UBYTE *row, *src;
    UBYTE *dst;

    src = t->rgbe + (ULONG) i * 4UL;
    dst = t->rgb + (ULONG) i * 3UL;
    e = src[3];
    if (e < PROBE_TONE_EMIN)
        dst[0] = dst[1] = dst[2] = 0;
    else if (e > PROBE_TONE_EMAX)
        dst[0] = dst[1] = dst[2] = 255;
    else
    {
        row = t->lut + (ULONG) (e - PROBE_TONE_EMIN) * 256UL;
        dst[0] = row[src[0]];
        dst[1] = row[src[1]];
        dst[2] = row[src[2]];
    }
}

void Probe_ToneRow(const ProbeTone *t)
{
    LONG i;

    for (i = 0; i < t->n; i++)
        tone_px(t, i);
}

static LONG absdiff(LONG a, LONG b)
{
    return a > b ? a - b : b - a;
}

/* The differences of one pixel (it differs) into d */
static void note_pixel(const ProbeCmp *c, ProbeDiff *d, ULONG i)
{
    const UBYTE *a, *b;
    UBYTE ra[3], rb[3];
    ProbeTone t;
    LONG k, x, y, v;

    a = c->card + i * 4UL;
    b = c->ref + i * 4UL;
    x = (LONG) (i % (ULONG) c->w);
    y = (LONG) (i / (ULONG) c->w);
    if (d->pixels == 0)
    {
        d->firstX = x;
        d->firstY = y;
        for (k = 0; k < 4; k++)
        {
            d->firstCard[k] = a[k];
            d->firstRef[k] = b[k];
        }
        d->x0 = d->x1 = x;
        d->y0 = d->y1 = y;
    }
    d->pixels++;
    for (k = 0; k < 4; k++)
        if (a[k] != b[k])
        {
            d->bytes++;
            v = absdiff(a[k], b[k]);
            if (v > d->maxRgbe)
                d->maxRgbe = v;
        }
    t.lut = c->lut;
    t.n = 1;
    t.rgbe = a;
    t.rgb = ra;
    tone_px(&t, 0);
    t.rgbe = b;
    t.rgb = rb;
    tone_px(&t, 0);
    for (k = 0; k < 3; k++)
    {
        v = absdiff(ra[k], rb[k]);
        if (v > d->maxShown)
            d->maxShown = v;
    }
    if (x < d->x0) d->x0 = x;
    if (x > d->x1) d->x1 = x;
    if (y < d->y0) d->y0 = y;
    if (y > d->y1) d->y1 = y;
}

void Probe_Compare(const ProbeCmp *c, ProbeDiff *d)
{
    ULONG i, n;
    const UBYTE *a, *b;

    d->pixels = d->bytes = 0;
    d->maxRgbe = d->maxShown = 0;
    d->firstX = d->firstY = -1;
    d->x0 = d->y0 = d->x1 = d->y1 = -1;
    for (i = 0; i < 4; i++)
        d->firstCard[i] = d->firstRef[i] = 0;
    n = (ULONG) c->w * (ULONG) c->h;
    for (i = 0; i < n; i++)
    {
        a = c->card + i * 4UL;
        b = c->ref + i * 4UL;
        if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2] || a[3] != b[3])
            note_pixel(c, d, i);
    }
}

/* ---- numbers --------------------------------------------------------------- */

ULONG Probe_Median(const ULONG *v, LONG n)
{
    ULONG s[PROBE_MAXRUNS], t, a, b;
    LONG i, j;

    if (n <= 0)
        return 0;
    if (n > PROBE_MAXRUNS)
        n = PROBE_MAXRUNS;
    for (i = 0; i < n; i++)
    {
        t = v[i];
        for (j = i; j > 0 && s[j - 1] > t; j--)
            s[j] = s[j - 1];
        s[j] = t;
    }
    if (n & 1)
        return s[n / 2];
    a = s[n / 2 - 1];
    b = s[n / 2];
    return a / 2UL + b / 2UL + (a & b & 1UL);
}

ULONG Probe_TicksToMs(ULONG ticks, ULONG freq)
{
    if (freq == 0)
        return 0;
    return (ticks / freq) * 1000UL + ((ticks % freq) * 1000UL) / freq;
}

/* ---- text ------------------------------------------------------------------ */

void Probe_LineStart(ProbeLine *l, char *buf)
{
    l->buf = buf;
    l->len = 0;
    buf[0] = 0;
}

void Probe_Append(ProbeLine *l, const char *s)
{
    while (*s && l->len < PROBE_LINEMAX - 1)
        l->buf[l->len++] = *s++;
    l->buf[l->len] = 0;
}

void Probe_AppendNum(ProbeLine *l, ULONG v)
{
    char d[12];
    LONG n;

    n = 0;
    do
    {
        d[n++] = (char) ('0' + (int) (v % 10UL));
        v /= 10UL;
    } while (v);
    while (n > 0 && l->len < PROBE_LINEMAX - 1)
        l->buf[l->len++] = d[--n];
    l->buf[l->len] = 0;
}

void Probe_AppendSigned(ProbeLine *l, LONG v)
{
    if (v < 0)
    {
        Probe_Append(l, "-");
        Probe_AppendNum(l, (ULONG) -v);
    }
    else
        Probe_AppendNum(l, (ULONG) v);
}

void Probe_AppendHex(ProbeLine *l, ULONG v)
{
    static const char hex[] = "0123456789abcdef";
    char d[9];
    LONG i;

    for (i = 7; i >= 0; i--)
    {
        d[i] = hex[v & 15UL];
        v >>= 4;
    }
    d[8] = 0;
    Probe_Append(l, d);
}

void Probe_AppendFixed(ProbeLine *l, ULONG v, LONG places)
{
    ULONG div, frac;
    LONG i;
    char d[8];

    div = 1;
    for (i = 0; i < places; i++)
        div *= 10UL;
    Probe_AppendNum(l, v / div);
    if (places <= 0)
        return;
    frac = v % div;
    for (i = places - 1; i >= 0; i--)
    {
        d[i] = (char) ('0' + (int) (frac % 10UL));
        frac /= 10UL;
    }
    d[places] = 0;
    Probe_Append(l, ".");
    Probe_Append(l, d);
}

void Probe_AppendVersion(ProbeLine *l, ULONG v)
{
    Probe_AppendNum(l, v >> 16);
    Probe_Append(l, ".");
    Probe_AppendNum(l, v & 0xFFFFUL);
}

void Probe_AppendMiB(ProbeLine *l, ULONG bytes)
{
    /* tenths of a MiB, rounded, through KiB (no overflow below 4 GiB) */
    Probe_AppendFixed(l, ((bytes >> 10) * 10UL + 512UL) / 1024UL, 1);
    Probe_Append(l, " MiB");
}

void Probe_TableHead(char *buf, LONG line)
{
    ProbeLine l;

    Probe_LineStart(&l, buf);
    if (line == 0)
        Probe_Append(&l, "| Load | Runs | Median render (s) | Min (s) | Max (s) | Card clock (s) "
                         "| Drop vs. idle | M rays/s | Pictures |");
    else
        Probe_Append(&l, "|---|---:|---:|---:|---:|---:|---:|---:|---|");
}

/* The throughput lost against the idle median, in hundredths of a per
 * cent: (t - idle) / t, signed */
static void append_drop(ProbeLine *l, const ProbeRow *row)
{
    ULONG diff, pct, rest, frac;
    BOOL neg;

    if (row->idleMs == 0 || row->medianMs == 0)
    {
        Probe_Append(l, "--");
        return;
    }
    neg = (BOOL) (row->medianMs < row->idleMs);
    diff = neg ? row->idleMs - row->medianMs : row->medianMs - row->idleMs;
    pct = (diff * 100UL) / row->medianMs;       /* (diff < 2^32 / 100: 497 days) */
    rest = (diff * 100UL) % row->medianMs;
    frac = (rest * 100UL) / row->medianMs;
    if (neg && (pct || frac))
        Probe_Append(l, "-");
    Probe_AppendFixed(l, pct * 100UL + frac, 2);
    Probe_Append(l, "%");
}

void Probe_TableRow(const ProbeRow *row, char *buf)
{
    ProbeLine l;

    Probe_LineStart(&l, buf);
    Probe_Append(&l, "| ");
    Probe_Append(&l, row->load);
    Probe_Append(&l, " | ");
    Probe_AppendNum(&l, (ULONG) row->runs);
    Probe_Append(&l, " | ");
    Probe_AppendFixed(&l, row->medianMs, 3);
    Probe_Append(&l, " | ");
    Probe_AppendFixed(&l, row->minMs, 3);
    Probe_Append(&l, " | ");
    Probe_AppendFixed(&l, row->maxMs, 3);
    Probe_Append(&l, " | ");
    if (row->cardMs)
        Probe_AppendFixed(&l, row->cardMs, 3);
    else
        Probe_Append(&l, "--");
    Probe_Append(&l, " | ");
    append_drop(&l, row);
    Probe_Append(&l, " | ");
    if (row->medianMs)
        Probe_AppendFixed(&l, row->rays / row->medianMs, 3);    /* rays a ms = k rays/s */
    else
        Probe_Append(&l, "--");
    Probe_Append(&l, " | ");
    Probe_AppendNum(&l, (ULONG) row->matched);
    Probe_Append(&l, " of ");
    Probe_AppendNum(&l, (ULONG) row->runs);
    Probe_Append(&l, row->matched == row->runs ? " match |" : " match: DIFFERENT |");
}

void Probe_PingHead(char *buf, LONG line)
{
    ProbeLine l;

    Probe_LineStart(&l, buf);
    if (line == 0)
        Probe_Append(&l, "| Round trip | Bytes | Runs | Median (ms) | Min (ms) | Max (ms) "
                         "| Owner side, median (ms) | Echoes |");
    else
        Probe_Append(&l, "|---|---:|---:|---:|---:|---:|---:|---|");
}

void Probe_PingRow(const ProbePing *row, char *buf)
{
    ProbeLine l;

    Probe_LineStart(&l, buf);
    Probe_Append(&l, "| ");
    Probe_Append(&l, row->way);
    Probe_Append(&l, " | ");
    Probe_AppendNum(&l, row->bytes);
    Probe_Append(&l, " | ");
    Probe_AppendNum(&l, (ULONG) row->runs);
    Probe_Append(&l, " | ");
    Probe_AppendFixed(&l, row->medianUs, 3);
    Probe_Append(&l, " | ");
    Probe_AppendFixed(&l, row->minUs, 3);
    Probe_Append(&l, " | ");
    Probe_AppendFixed(&l, row->maxUs, 3);
    Probe_Append(&l, " | ");
    if (row->cardUs)
        Probe_AppendFixed(&l, row->cardUs, 3);
    else
        Probe_Append(&l, "--");
    Probe_Append(&l, " | ");
    Probe_AppendNum(&l, (ULONG) row->ok);
    Probe_Append(&l, " of ");
    Probe_AppendNum(&l, (ULONG) row->runs);
    Probe_Append(&l, row->ok == row->runs ? " right |" : " right: WRONG ECHOES |");
}

static const char *const g_ErrNames[] =
{
    "no error",
    "out of Amiga memory",
    "no ZZ9000 found",
    "a Zorro II ZZ9000 (not supported)",
    "the firmware has no ARM launcher",
    "ZZ9000.card is not 1.x",
    "another program is using the card's renderer",
    "the library renders with another core than the probe's scene",
    "the renderer did not come up on the card",
    "a Fast RAM board lands on the renderer's memory",
    "the renderer failed on the card",
    "the renderer stopped answering",
    "missing or wrong arguments",
    "the scene or the picture does not fit",
    "the renderer refused the scene",
    "the renderer refused the frame",
    "no scene",
    "not now",
    "the ARM core does not answer: switch the Amiga off and on",
    "no AAR runtime (aar.library) to use",
    "the card's AAR runtime does not take the library's app image"
};

const char *Probe_ErrName(LONG err)
{
    if (err < 0 || err >= (LONG) (sizeof(g_ErrNames) / sizeof(g_ErrNames[0])))
        return "an error this probe does not know";
    return g_ErrNames[err];
}

LONG Probe_ErrRc(LONG err)
{
    switch (err)
    {
        case 0:  return 0;
        case 2:                 /* NOCARD */
        case 3:                 /* ZORRO2 */
        case 4:                 /* FIRMWARE */
        case 5:                 /* DRIVER */
        case 6:                 /* BUSY */
        case 7:                 /* COREID */
        case 9:                 /* MEMORY */
        case 19:                /* NOAAR */
        case 20:                /* VERSION */
            return 10;
    }
    return 20;
}
