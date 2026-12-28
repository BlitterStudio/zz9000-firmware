/*
 * probegen.c -- makes ReflectorAARProbe's fixed scene (host only, not
 * shipped; zz/tools/probe_scene.sh runs it): the RZZT stream host_wire
 * wrote and the reference picture rzzhost rendered from it become
 *
 *   <out>/probescene.c   the stream, the core it was made for, the
 *                        reference's sums and Reflector's default tone map
 *                        (filmic, 0 EV) as C data for the probe;
 *   <out>/<name>.ppm     the reference as Reflector saves it (that tone
 *                        map: what the probe's TO= writes for the card).
 *
 *   probegen <scene.rzzt> <reference.rzzp> <rays> <name> <description> <out>
 *
 * The probe's own toning (probecore.c) is checked here against Reflector's
 * Tone_Convert on every pixel of the reference: the PPMs must be the same
 * bytes on both sides. Prints "rgbe-sum 0x...", "ppm-sum 0x...".
 */

#include "testkit.h"
#include "picture.h"
#include "probecore.h"
#include "rzzcore.h"

static ULONG be32(const unsigned char *p)
{
    return ((ULONG) p[0] << 24) | ((ULONG) p[1] << 16) | ((ULONG) p[2] << 8) | (ULONG) p[3];
}

int main(int argc, char **argv)
{
    char *rzzt, *ref, path[1024];
    long nt, nr, i, w, h;
    ULONG nwords, *words, rgbeSum, ppmSum, rays;
    ProbeScene ps;
    ToneSpec spec;
    static ToneLut lut;
    ToneIO tio;
    ProbeTone pt;
    unsigned char *rgb, *rgb2, *ppm;
    long ppmHead, ppmBytes;
    FILE *f;
    LONG err;

    if (argc != 7)
    {
        printf("usage: probegen <scene.rzzt> <reference.rzzp> <rays> <name> <description> <out>\n");
        return 2;
    }
    nt = tk_read_file(argv[1], &rzzt);
    nr = tk_read_file(argv[2], &ref);
    rays = (ULONG) strtoul(argv[3], NULL, 10);
    if (nt < 8 || (nt & 3) || nr < 12 || be32((unsigned char *) ref) != 0x525A5A50UL)
    {
        printf("FAIL probegen: %s or %s is not what it should be\n", argv[1], argv[2]);
        return 1;
    }
    nwords = (ULONG) nt / 4UL;
    words = (ULONG *) malloc(nwords * sizeof(ULONG));
    for (i = 0; i < (long) nwords; i++)
        words[i] = be32((unsigned char *) rzzt + 4 * i);
    err = Probe_ParseScene(words, nwords, &ps);
    if (err != PROBE_SCENE_OK)
    {
        printf("FAIL probegen: the probe refuses %s (%ld)\n", argv[1], (long) err);
        return 1;
    }
    w = (long) be32((unsigned char *) ref + 4);
    h = (long) be32((unsigned char *) ref + 8);
    if (w != ps.w || h != ps.h || nr != 12 + w * h * 4)
    {
        printf("FAIL probegen: the reference is %ld x %ld, the scene %ld x %ld\n", w, h, (long) ps.w,
               (long) ps.h);
        return 1;
    }
    rgbeSum = Probe_Sum((const UBYTE *) ref + 12, (ULONG) (w * h * 4));

    /* Reflector's default tone map for the modern look (Job_Save) */
    spec.mode = TONE_FILMIC;
    spec.ev = 0.0f;
    Tone_Build(&lut, &spec);
    rgb = (unsigned char *) malloc((size_t) (w * 3));
    rgb2 = (unsigned char *) malloc((size_t) (w * 3));
    ppmHead = 0;
    ppm = (unsigned char *) malloc((size_t) (64 + w * h * 3));
    ppmHead = sprintf((char *) ppm, "P6\n%ld %ld\n255\n", w, h);
    for (i = 0; i < h; i++)
    {
        tio.rgbe = (const UBYTE *) ref + 12 + i * w * 4;
        tio.rgb = rgb;
        tio.n = (LONG) w;
        Tone_Convert(&lut, &tio);
        pt.lut = &lut.map[0][0];
        pt.rgbe = tio.rgbe;
        pt.rgb = rgb2;
        pt.n = (LONG) w;
        Probe_ToneRow(&pt);
        if (memcmp(rgb, rgb2, (size_t) (w * 3)) != 0)
        {
            printf("FAIL probegen: the probe's toning differs from Reflector's in row %ld\n", i);
            return 1;
        }
        memcpy(ppm + ppmHead + i * w * 3, rgb, (size_t) (w * 3));
    }
    ppmBytes = ppmHead + w * h * 3;
    ppmSum = Probe_Sum(ppm + ppmHead, (ULONG) (w * h * 3));

    snprintf(path, sizeof path, "%s/%s.ppm", argv[6], argv[4]);
    f = fopen(path, "wb");
    if (!f || fwrite(ppm, 1, (size_t) ppmBytes, f) != (size_t) ppmBytes || fclose(f) != 0)
    {
        printf("FAIL probegen: cannot write %s\n", path);
        return 1;
    }

    snprintf(path, sizeof path, "%s/probescene.c", argv[6]);
    f = fopen(path, "w");
    if (!f)
    {
        printf("FAIL probegen: cannot write %s\n", path);
        return 1;
    }
    fprintf(f, "/*\n * probescene.c -- ReflectorAARProbe's fixed scene: %s.\n", argv[5]);
    fprintf(f, " * Made by Reflector's build, do not edit: zz/tools/probe_scene.sh runs\n"
               " * zz/probe/probegen.c (both are in the probe source's Generator/; they\n"
               " * build only inside Reflector's own tree, github.com/bubbob42/Reflector,\n"
               " * a private repository). Reference/Digests.txt names the Reflector\n"
               " * commit, and Test/test_probecore.c checks this data against the\n"
               " * scene and reference files.\n"
               " *\n"
               " * The scene is a prepared Reflector scene as an RZZT stream (the\n"
               " * frame and the scene's blob for reflectorzz.library, opaque here);\n"
               " * the reference is the host's render of exactly that stream with the\n"
               " * card kernel's own code (rzzhost).\n"
               " *\n"
               " * Copyright (c) 2026 Marcus Gerards. MIT licence: see probecore.h.\n"
               " */\n\n#include \"probescene.h\"\n\n");
    fprintf(f, "const char probe_scene_name[] = \"%s\";\n", argv[4]);
    fprintf(f, "const char probe_scene_desc[] = \"%s\";\n", argv[5]);
    fprintf(f, "const ULONG probe_core_id = 0x%08lxUL;\n", (unsigned long) RZZ_CORE_ID);
    fprintf(f, "const ULONG probe_ref_sum = 0x%08lxUL;      /* FNV-1a over the RGBE bytes */\n",
            (unsigned long) rgbeSum);
    fprintf(f, "const ULONG probe_ref_ppm_sum = 0x%08lxUL;  /* FNV-1a over the PPM's pixel bytes */\n",
            (unsigned long) ppmSum);
    fprintf(f, "const ULONG probe_ref_rays = %luUL;\n", (unsigned long) rays);
    fprintf(f, "const ULONG probe_rzzt_words = %luUL;\n\n", (unsigned long) nwords);
    fprintf(f, "const ULONG probe_rzzt[%lu] =\n{", (unsigned long) nwords);
    for (i = 0; i < (long) nwords; i++)
        fprintf(f, "%s0x%08lxUL%s", (i % 6) ? " " : "\n    ", (unsigned long) words[i],
                i + 1 < (long) nwords ? "," : "");
    fprintf(f, "\n};\n\n/* Reflector's default tone map (filmic, 0 EV): exponents %d .. %d */\n",
            PROBE_TONE_EMIN, PROBE_TONE_EMAX);
    fprintf(f, "const UBYTE probe_tone[PROBE_TONE_ROWS * 256] =\n{");
    for (i = 0; i < PROBE_TONE_ROWS * 256; i++)
        fprintf(f, "%s%3u%s", (i % 16) ? "," : "\n    ", (unsigned) lut.map[i / 256][i % 256],
                (i + 1 < PROBE_TONE_ROWS * 256 && i % 16 == 15) ? "," : "");
    fprintf(f, "\n};\n");
    if (fclose(f) != 0)
    {
        printf("FAIL probegen: cannot write %s\n", path);
        return 1;
    }
    printf("probegen: %s, %ld x %ld, %lu words, core 0x%08lx\n", argv[4], w, h, (unsigned long) nwords,
           (unsigned long) RZZ_CORE_ID);
    printf("rgbe-sum 0x%08lx\nppm-sum 0x%08lx\n", (unsigned long) rgbeSum, (unsigned long) ppmSum);
    free(words);
    free(rzzt);
    free(ref);
    free(rgb);
    free(rgb2);
    free(ppm);
    return 0;
}
