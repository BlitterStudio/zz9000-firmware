/*
 * test_probecore.c -- ReflectorAARProbe's portable parts on the host: the
 * scene stream's parser, the sum, the comparison, the numbers, the result
 * rows, the return code for every reflectorzz.library error, and the
 * probe's built-in data (probescene.c) against the files it was made from.
 * In Reflector's tree: gmake -f zz/zz.mk probe-test (part of its test);
 * in the probe's source drawer: make test.
 *
 *   test_probecore [<scene.rzzt> <reference.rzzp> [<Digests.txt> <reference.ppm>]]
 *
 * With the files: the probe's parser on the real scene, which must be
 * probe_rzzt[] word for word; its sum of the reference against an FNV-1a
 * done with a plain multiply and against probe_ref_sum; Digests.txt's two
 * sums; and the reference PPM, which the probe's toning of the reference
 * (what TO writes for a right picture) must give byte for byte.
 *
 * Copyright (c) 2026 Marcus Gerards. MIT licence: see probecore.h.
 */

#include "testkit.h"
#include "probecore.h"
#include "probescene.h"
#include <libraries/reflectorzz.h>

static ULONG be32(const unsigned char *p)
{
    return ((ULONG) p[0] << 24) | ((ULONG) p[1] << 16) | ((ULONG) p[2] << 8) | (ULONG) p[3];
}

/* FNV-1a the textbook way, to check the shifts against */
static ULONG fnv_mul(const unsigned char *p, ULONG n)
{
    ULONG h, i;

    h = 2166136261UL;
    for (i = 0; i < n; i++)
    {
        h ^= p[i];
        h *= 16777619UL;
    }
    return h;
}

static void test_sum(void)
{
    static unsigned char big[4096];
    ULONG i, h;

    CHECK(Probe_Sum((const UBYTE *) "", 0) == 0x811c9dc5UL);
    CHECK(Probe_Sum((const UBYTE *) "a", 1) == 0xe40c292cUL);
    CHECK(Probe_Sum((const UBYTE *) "foobar", 6) == 0xbf9cf968UL);
    for (i = 0; i < sizeof big; i++)
        big[i] = (unsigned char) (i * 7 + (i >> 5));
    CHECK(Probe_Sum(big, sizeof big) == fnv_mul(big, sizeof big));
    h = Probe_SumFrom(PROBE_SUM_START, big, 1000);
    CHECK(Probe_SumFrom(h, big + 1000, sizeof big - 1000) == Probe_Sum(big, sizeof big));
}

/* A stream: magic, version, frame, blob bytes, blob, picture count */
static ULONG g_words[64];

static ULONG make_stream(ULONG blobWords)
{
    ULONG i, n;

    n = 0;
    g_words[n++] = PROBE_RZZT_MAGIC;
    g_words[n++] = PROBE_RZZT_VERSION;
    for (i = 0; i < PROBE_FRAME_WORDS; i++)
        g_words[n++] = 0;
    g_words[2 + PROBE_FR_W] = 640;
    g_words[2 + PROBE_FR_H] = 512;
    g_words[n++] = blobWords * 4UL;
    for (i = 0; i < blobWords; i++)
        g_words[n++] = 0x11110000UL + i;
    g_words[n++] = 0;                   /* no pictures */
    return n;
}

static void test_parse(void)
{
    ProbeScene ps;
    ULONG n;

    n = make_stream(5);
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_OK);
    CHECK_INT(ps.w, 640);
    CHECK_INT(ps.h, 512);
    CHECK_INT(ps.look, 0);
    CHECK_INT(ps.blobBytes, 20);
    CHECK(ps.blob == g_words + 3 + PROBE_FRAME_WORDS);
    CHECK(ps.blob[4] == 0x11110004UL);
    CHECK(ps.frame == g_words + 2);
    CHECK_INT(Probe_ParseScene(g_words, n - 1, &ps), PROBE_SCENE_LENGTH);
    CHECK_INT(Probe_ParseScene(g_words, n + 1, &ps), PROBE_SCENE_LENGTH);
    CHECK_INT(Probe_ParseScene(g_words, 1, &ps), PROBE_SCENE_LENGTH);
    CHECK_INT(Probe_ParseScene(g_words, 0, &ps), PROBE_SCENE_LENGTH);
    g_words[n - 1] = 1;
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_PICTURES);
    n = make_stream(5);
    g_words[0] ^= 1;
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_MAGIC);
    n = make_stream(5);
    g_words[1] = 4;
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_VERSION);
    n = make_stream(5);
    g_words[2 + PROBE_FRAME_WORDS] = 21;        /* not a word count */
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_LENGTH);
    n = make_stream(5);
    g_words[2 + PROBE_FRAME_WORDS] = 0xFFFFFFFCUL;  /* past the end, wrapping */
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_LENGTH);
    n = make_stream(5);
    g_words[2 + PROBE_FR_W] = 7;
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_SIZE);
    n = make_stream(5);
    g_words[2 + PROBE_FR_H] = 4097;
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_SIZE);
    n = make_stream(5);
    g_words[2 + PROBE_FR_BANDH] = 16;
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_SIZE);
    n = make_stream(0);
    CHECK_INT(Probe_ParseScene(g_words, n, &ps), PROBE_SCENE_SIZE);
}

static UBYTE g_lut[PROBE_TONE_ROWS * 256];

static void test_compare(void)
{
    UBYTE card[4 * 3 * 4], ref[4 * 3 * 4], rgb[3 * 3];
    ProbeCmp c;
    ProbeDiff d;
    ProbeTone t;
    LONG i, r;

    /* a tone map that shows the mantissa, plus the row (to tell rows apart) */
    for (r = 0; r < PROBE_TONE_ROWS; r++)
        for (i = 0; i < 256; i++)
            g_lut[r * 256 + i] = (UBYTE) ((i + r) > 255 ? 255 : i + r);
    for (i = 0; i < (LONG) sizeof card; i += 4)
    {
        ref[i] = (UBYTE) (10 + i);
        ref[i + 1] = 20;
        ref[i + 2] = 30;
        ref[i + 3] = 128;
    }
    memcpy(card, ref, sizeof card);
    c.card = card;
    c.ref = ref;
    c.lut = g_lut;
    c.w = 4;
    c.h = 3;
    Probe_Compare(&c, &d);
    CHECK_INT(d.pixels, 0);
    CHECK_INT(d.bytes, 0);
    CHECK_INT(d.firstX, -1);
    CHECK_INT(d.maxShown, 0);

    card[(1 * 4 + 2) * 4 + 1] = 23;             /* (2,1): G 20 -> 23 */
    Probe_Compare(&c, &d);
    CHECK_INT(d.pixels, 1);
    CHECK_INT(d.bytes, 1);
    CHECK_INT(d.maxRgbe, 3);
    CHECK_INT(d.maxShown, 3);
    CHECK_INT(d.firstX, 2);
    CHECK_INT(d.firstY, 1);
    CHECK_INT(d.firstCard[1], 23);
    CHECK_INT(d.firstRef[1], 20);
    CHECK_INT(d.x0, 2);
    CHECK_INT(d.x1, 2);

    card[(0 * 4 + 3) * 4 + 3] = 129;            /* (3,0): the exponent, a row up */
    card[(2 * 4 + 0) * 4 + 3] = 100;            /* (0,2): below the map: black */
    Probe_Compare(&c, &d);
    CHECK_INT(d.pixels, 3);
    CHECK_INT(d.bytes, 3);
    CHECK_INT(d.firstX, 3);                     /* the first in reading order */
    CHECK_INT(d.firstY, 0);
    CHECK_INT(d.x0, 0);
    CHECK_INT(d.y0, 0);
    CHECK_INT(d.x1, 3);
    CHECK_INT(d.y1, 2);
    CHECK_INT(d.maxRgbe, 28);
    CHECK_INT(d.maxShown, 62);                  /* (0,2): R 42 + 20 shown, against black */

    t.lut = g_lut;
    t.rgbe = card + 2 * 4 * 4;                  /* row 2: black, then two as the reference */
    t.rgb = rgb;
    t.n = 3;
    Probe_ToneRow(&t);
    CHECK_INT(rgb[0], 0);
    CHECK_INT(rgb[2], 0);
    CHECK_INT(rgb[3], ref[2 * 16 + 4] + 20);
    CHECK_INT(rgb[5], 30 + 20);
}

static void test_numbers(void)
{
    ULONG v[6];

    CHECK_INT(Probe_Median(v, 0), 0);
    v[0] = 7;
    CHECK_INT(Probe_Median(v, 1), 7);
    v[0] = 5; v[1] = 1; v[2] = 3;
    CHECK_INT(Probe_Median(v, 3), 3);
    CHECK_INT(v[0], 5);                         /* (the caller's order kept) */
    v[0] = 4; v[1] = 1; v[2] = 3; v[3] = 2;
    CHECK_INT(Probe_Median(v, 4), 2);           /* (2 + 3) / 2, down */
    v[0] = 0xFFFFFFFFUL; v[1] = 0xFFFFFFFFUL;
    CHECK(Probe_Median(v, 2) == 0xFFFFFFFFUL);
    v[0] = 18512; v[1] = 18498;
    CHECK_INT(Probe_Median(v, 2), 18505);

    CHECK_INT(Probe_TicksToMs(709379, 709379), 1000);
    CHECK_INT(Probe_TicksToMs(0, 709379), 0);
    CHECK_INT(Probe_TicksToMs(709, 709379), 0);
    CHECK_INT(Probe_TicksToMs(710, 709379), 1);
    CHECK(Probe_TicksToMs(0xFFFFFFFFUL, 709379) == (ULONG) (4294967295.0 * 1000.0 / 709379.0));
    CHECK_INT(Probe_TicksToMs(5, 0), 0);
}

static void test_text(void)
{
    char buf[PROBE_LINEMAX], big[400];
    ProbeLine l;
    ProbeRow row;
    ProbePing ping;
    LONG i;

    Probe_LineStart(&l, buf);
    Probe_AppendFixed(&l, 18512, 3);
    Probe_Append(&l, " ");
    Probe_AppendFixed(&l, 5, 3);
    Probe_Append(&l, " ");
    Probe_AppendFixed(&l, 7, 0);
    Probe_Append(&l, " ");
    Probe_AppendVersion(&l, 6);
    Probe_Append(&l, " ");
    Probe_AppendVersion(&l, (2UL << 16) | 44);
    Probe_Append(&l, " ");
    Probe_AppendMiB(&l, 78UL * 1048576UL);
    Probe_Append(&l, " ");
    Probe_AppendMiB(&l, 1048576UL + 104858UL);
    Probe_Append(&l, " ");
    Probe_AppendHex(&l, 0xa13b517fUL);
    Probe_Append(&l, " ");
    Probe_AppendSigned(&l, -42);
    Probe_Append(&l, " ");
    Probe_AppendNum(&l, 4294967295UL);
    CHECK(strcmp(buf, "18.512 0.005 7 0.6 2.44 78.0 MiB 1.1 MiB a13b517f -42 4294967295") == 0);

    for (i = 0; i < (LONG) sizeof big - 1; i++)
        big[i] = 'x';
    big[sizeof big - 1] = 0;
    Probe_LineStart(&l, buf);
    Probe_Append(&l, big);
    Probe_AppendNum(&l, 123);
    CHECK_INT(l.len, PROBE_LINEMAX - 1);
    CHECK_INT((LONG) strlen(buf), PROBE_LINEMAX - 1);

    Probe_TableHead(buf, 0);
    CHECK(strcmp(buf, "| Load | Runs | Median render (s) | Min (s) | Max (s) | Card clock (s) "
                      "| Drop vs. idle | M rays/s | Pictures |") == 0);
    Probe_TableHead(buf, 1);
    CHECK(strcmp(buf, "|---|---:|---:|---:|---:|---:|---:|---:|---|") == 0);

    row.load = "Idle";
    row.runs = 3;
    row.matched = 3;
    row.medianMs = 18512;
    row.minMs = 18498;
    row.maxMs = 18530;
    row.cardMs = 18401;
    row.idleMs = 0;
    row.rays = 8526986;
    Probe_TableRow(&row, buf);
    CHECK(strcmp(buf, "| Idle | 3 | 18.512 | 18.498 | 18.530 | 18.401 | -- | 0.460 | 3 of 3 match |") == 0);

    row.load = "MiniGL";
    row.runs = 2;
    row.matched = 1;
    row.medianMs = 21000;
    row.idleMs = 18700;
    row.cardMs = 0;
    Probe_TableRow(&row, buf);
    CHECK(strcmp(buf, "| MiniGL | 2 | 21.000 | 18.498 | 18.530 | -- | 10.95% | 0.406 | 1 of 2 match: DIFFERENT |") == 0);

    row.load = "Idle";
    row.matched = 2;
    row.medianMs = 18600;
    Probe_TableRow(&row, buf);
    CHECK(strstr(buf, "| -0.53% |") != NULL);
    row.medianMs = 18700;
    Probe_TableRow(&row, buf);
    CHECK(strstr(buf, "| 0.00% |") != NULL);

    Probe_PingHead(buf, 1);
    CHECK(strcmp(buf, "|---|---:|---:|---:|---:|---:|---:|---|") == 0);
    ping.way = "polled";
    ping.bytes = 1048576;
    ping.runs = 20;
    ping.ok = 20;
    ping.medianUs = 228512;
    ping.minUs = 227001;
    ping.maxUs = 240000;
    ping.cardUs = 0;
    Probe_PingRow(&ping, buf);
    CHECK(strcmp(buf, "| polled | 1048576 | 20 | 228.512 | 227.001 | 240.000 | -- | 20 of 20 right |") == 0);

    CHECK(strcmp(Probe_ErrName(2), "no ZZ9000 found") == 0);
    CHECK(strcmp(Probe_ErrName(99), "an error this probe does not know") == 0);
    CHECK(strcmp(Probe_ErrName(-1), "an error this probe does not know") == 0);
}

/* Every RZZERR_... of the library's header: its return code (10: this
 * Amiga or card cannot run the probe; 20: a failure) and a name of its own */
static void test_errors(void)
{
    static const struct { LONG err; LONG rc; } t[] =
    {
        { RZZERR_OK, 0 },        { RZZERR_NOMEM, 20 },    { RZZERR_NOCARD, 10 },
        { RZZERR_ZORRO2, 10 },   { RZZERR_FIRMWARE, 10 }, { RZZERR_DRIVER, 10 },
        { RZZERR_BUSY, 10 },     { RZZERR_COREID, 10 },   { RZZERR_LAUNCH, 20 },
        { RZZERR_MEMORY, 10 },   { RZZERR_KERNEL, 20 },   { RZZERR_TIMEOUT, 20 },
        { RZZERR_ARGS, 20 },     { RZZERR_TOOBIG, 20 },   { RZZERR_SCENE, 20 },
        { RZZERR_FRAME, 20 },    { RZZERR_NOSCENE, 20 },  { RZZERR_STATE, 20 },
        { RZZERR_NOCORE, 20 },   { RZZERR_NOAAR, 10 },    { RZZERR_VERSION, 10 }
    };
    static const char unknown[] = "an error this probe does not know";
    LONG i, j, n;

    n = (LONG) (sizeof t / sizeof t[0]);
    for (i = 0; i < n; i++)
    {
        CHECK_INT(t[i].err, i);                 /* the table covers 0 .. RZZERR_VERSION */
        CHECK_INT(Probe_ErrRc(t[i].err), t[i].rc);
        CHECK(strcmp(Probe_ErrName(t[i].err), unknown) != 0);
        for (j = 0; j < i; j++)
            CHECK(strcmp(Probe_ErrName(t[i].err), Probe_ErrName(t[j].err)) != 0);
    }
    CHECK_INT(Probe_ErrRc(RZZERR_VERSION + 1), 20);
    CHECK(strcmp(Probe_ErrName(RZZERR_VERSION + 1), unknown) == 0);
    CHECK_INT(Probe_ErrRc(-1), 20);
}

/* "<key> 0x<hex>" in Digests.txt's text: the number, or 0 */
static ULONG digest_hex(const char *text, const char *key)
{
    const char *p;

    p = strstr(text, key);
    if (!p)
        return 0;
    p = strstr(p, "0x");
    return p ? (ULONG) strtoul(p + 2, NULL, 16) : 0;
}

/* The real scene and reference, as the probe will see them; with Digests
 * and the PPM, those too */
static void test_files(const char *rzzt, const char *rzzp, const char *digests, const char *ppmPath)
{
    char *buf, *ref, *dig, *ppm;
    long n, m, i, k, head;
    ULONG *words;
    ProbeScene ps;
    ProbeTone t;
    unsigned char *rgb;

    n = tk_read_file(rzzt, &buf);
    m = tk_read_file(rzzp, &ref);
    CHECK(n > 0 && (n & 3) == 0);
    CHECK(m > 12);
    if (n <= 0 || m <= 12)
        return;
    words = (ULONG *) malloc((size_t) n);
    for (i = 0; i < n / 4; i++)
        words[i] = be32((unsigned char *) buf + 4 * i);
    CHECK_INT(Probe_ParseScene(words, (ULONG) (n / 4), &ps), PROBE_SCENE_OK);
    CHECK_INT(ps.w, (long) be32((unsigned char *) ref + 4));
    CHECK_INT(ps.h, (long) be32((unsigned char *) ref + 8));
    CHECK_INT(m, 12 + (long) ps.w * ps.h * 4);
    CHECK(Probe_Sum((const UBYTE *) ref + 12, (ULONG) (m - 12))
          == fnv_mul((const unsigned char *) ref + 12, (ULONG) (m - 12)));
    /* the probe's built-in data is these files */
    CHECK_INT(probe_rzzt_words, n / 4);
    k = 0;
    for (i = 0; i < n / 4 && i < (long) probe_rzzt_words; i++)
        if (words[i] != probe_rzzt[i])
            k++;
    CHECK_INT(k, 0);
    CHECK(Probe_Sum((const UBYTE *) ref + 12, (ULONG) (m - 12)) == probe_ref_sum);
    CHECK_INT(ps.w * ps.h, 640L * 512L);
    if (digests && ppmPath)
    {
        CHECK(tk_read_file(digests, &dig) > 0);
        if (dig)
        {
            CHECK(digest_hex(dig, "RGBE sum") == probe_ref_sum);
            CHECK(digest_hex(dig, "PPM sum") == probe_ref_ppm_sum);
            CHECK(digest_hex(dig, "core id") == probe_core_id);
            free(dig);
        }
        k = tk_read_file(ppmPath, &ppm);
        head = 0;
        if (k > 0)
        {
            /* "P6\n<w> <h>\n255\n": three lines */
            for (i = 0; i < k && head < 3; i++)
                if (ppm[i] == '\n')
                    head++;
            head = i;
        }
        CHECK_INT(k - head, (long) ps.w * ps.h * 3);
        if (k - head == (long) ps.w * ps.h * 3)
        {
            CHECK(Probe_Sum((const UBYTE *) ppm + head, (ULONG) (k - head)) == probe_ref_ppm_sum);
            /* the probe's toning of the reference = the reference PPM, byte for byte */
            rgb = (unsigned char *) malloc((size_t) ps.w * 3);
            t.lut = probe_tone;
            t.rgb = rgb;
            t.n = ps.w;
            k = 0;
            for (i = 0; i < ps.h; i++)
            {
                t.rgbe = (const UBYTE *) ref + 12 + (long) i * ps.w * 4;
                Probe_ToneRow(&t);
                if (memcmp(rgb, ppm + head + (long) i * ps.w * 3, (size_t) ps.w * 3) != 0)
                    k++;
            }
            CHECK_INT(k, 0);
            free(rgb);
        }
        free(ppm);
    }
    free(words);
    free(buf);
    free(ref);
}

int main(int argc, char **argv)
{
    test_sum();
    test_parse();
    test_compare();
    test_numbers();
    test_text();
    test_errors();
    if (argc == 3 || argc == 5)
        test_files(argv[1], argv[2], argc == 5 ? argv[3] : NULL, argc == 5 ? argv[4] : NULL);
    else if (argc != 1)
    {
        printf("usage: test_probecore [<scene.rzzt> <reference.rzzp> [<Digests.txt> <reference.ppm>]]\n");
        return 2;
    }
    return tk_done("test_probecore");
}
