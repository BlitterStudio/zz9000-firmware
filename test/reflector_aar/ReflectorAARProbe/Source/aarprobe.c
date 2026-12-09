/*
 * aarprobe.c -- ReflectorAARProbe: renders one fixed Reflector scene on the
 * MNT ZZ9000 through reflectorzz.library, times it, and checks the
 * picture against the host's reference by its sum (a 32-bit FNV-1a over
 * the RGBE bytes). A Shell tool.
 *
 *   ReflectorAARProbe [RUNS <n>] [LOAD <label>] [IDLE <ms>] [TO <file.ppm>]
 *                     [STOP <ms>] [RESET START|VERIFY] [PING <bytes>] [LIB <path>]
 *                     [REF <file>] [RESIDENT]
 *
 * RUNS (3): renders the scene n times on one renderer, each timed by the
 *   E-clock from RZZ_StartRender() to the whole picture back; ends with a
 *   result row for a table (median, min, max; drop against IDLE).
 * LOAD: the label in that row ("Idle" when not given).
 * IDLE: the idle median in ms (from an idle row), for the row's drop.
 * TO: the card's picture as a PPM (the first one that differs, else the
 *   last whole one), toned as the reference PPM.
 * STOP: the stop check: a render, RZZ_StopRender() that many ms into it,
 *   the time until the library reports it STOPPED; then a whole render
 *   again, which must match. A render that ends DONE after the stop fails
 *   the check (the stop was not seen).
 * RESET START: renders again and again until the Amiga is reset (the
 *   operator resets it); leaves PROGDIR:ResetCheck.txt for VERIFY, and
 *   removes it again when it ends without a reset. RESET VERIFY, after the
 *   boot: needs that file; the renderer at once, one render, its timings
 *   from the probe's start and its picture. The file goes once the check
 *   has a result (a picture compared, or the card failing); a failure
 *   before that (another library in memory, no card) keeps it, so VERIFY
 *   can run again once the cause is fixed.
 * PING: the card's round trip instead of a render: RUNS (20) PINGs of that
 *   many bytes through the library's own path (RZZ_TestTagList), polled,
 *   and on the AAR backend signalled too; median, min, max. Only where the
 *   library offers the call.
 * LIB: the library (PROGDIR:Libs/reflectorzz.library). A library of that
 *   name already in memory is what OpenLibrary() returns, whatever the
 *   file: when its ident is not the file's, the probe stops (RC 10).
 * REF: the reference picture (PROGDIR:Reference/<scene>.rzzp), read only
 *   to describe a difference; every picture is checked by its sum.
 * RESIDENT: go on with a reflectorzz.library that was already in memory
 *   (to test that one on purpose; the result row says so).
 *
 * Return codes: 0 all well, 5 a picture differs, 10 this Amiga or card
 * cannot run it (no ZZ9000, no AAR runtime, a version mismatch, another
 * reflectorzz.library in memory), 20 a failure (a render failed, timed out
 * or ignored a stop, Ctrl-C, bad arguments, missing files).
 *
 * Uses only reflectorzz.library's public API. Builds with SAS/C 6.58 and
 * m68k-amigaos-gcc (libnix), 68000 and up.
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

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <dos/dos.h>
#include <dos/datetime.h>
#include <devices/timer.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/timer.h>

#include <libraries/reflectorzz.h>
#include <proto/reflectorzz.h>

#include "probecore.h"
#include "probescene.h"

#define PROBE_VERS  "ReflectorAARProbe 1.4 (09.12.2026)"
const char g_VerTag[] = "$VER: " PROBE_VERS;     /* (not static: kept) */

#define TEMPLATE    "RUNS/K/N,LOAD/K,IDLE/K/N,TO/K,STOP/K/N,RESET/K,PING/K/N,LIB/K,REF/K,RESIDENT/S"
enum { A_RUNS, A_LOAD, A_IDLE, A_TO, A_STOP, A_RESET, A_PING, A_LIB, A_REF, A_RESIDENT, A_COUNT };

#define DEF_LIB         "PROGDIR:Libs/reflectorzz.library"
#define DEF_RUNS        3
#define DEF_PINGS       20
#define RESET_FILE      "PROGDIR:ResetCheck.txt"
#define RENDER_LIMIT_MS 600000UL        /* a render that takes longer: stopped, failed */
#define STOP_LIMIT_MS   10000UL         /* a stop not acknowledged by then: failed */

#define MODE_RUNS       0
#define MODE_STOP       1
#define MODE_RESETSTART 2
#define MODE_RESETCHECK 3
#define MODE_PING       4

/* Reflector's picture (its picture.h), as RZZ_PollRender() fills it */
struct Picture
{
    LONG   w, h;
    UBYTE *rgbe;            /* w * h * 4: R, G, B mantissas, exponent */
};

/* GCC: libnix's 32-bit multiply and divide on a 68000 go through
 * UtilityBase, so it is opened first, before any of them */
struct Library *UtilityBase = NULL;
struct Library *ReflectorZZBase = NULL;
struct Device *TimerBase = NULL;

/* One render: what to do in it, and what came of it */
typedef struct RenderRun
{
    ULONG        stopAfterMs;   /* in: RZZ_StopRender() that long after the start; 0: never */
    LONG         state;         /* out: RZZST_...; RZZST_RUNNING when it was left running */
    LONG         error;         /* out: RZZERR_... */
    CONST_STRPTR text;          /* out: the library's text for it, or NULL */
    ULONG        firstMs;       /* out: start to the first rows back (0: none came first) */
    ULONG        wallMs;        /* out: start to the end seen */
    ULONG        stopAckMs;     /* out: RZZ_StopRender() to the end seen */
    ULONG        cardMs;        /* out: the card's own clock */
    ULONG        rays;          /* out */
    BOOL         stopSent;      /* out */
    BOOL         broke;         /* out: Ctrl-C */
    BOOL         timedOut;      /* out: no end within the limits */
} RenderRun;

typedef struct Probe
{
    LONG                args[A_COUNT];
    struct RDArgs      *rda;
    LONG                mode;
    LONG                runs;
    ULONG               pingBytes;
    ProbeScene          sc;
    struct timerequest  treq;
    BOOL                timerOpen;
    ULONG               efreq;          /* E-clock ticks a second */
    ULONG               t0;             /* the probe's start (E-clock) */
    struct RZZRenderer *r;
    struct RZZInfo      info;
    LONG                err;            /* the last call's RZZERR_... */
    CONST_STRPTR        errText;        /* ... and the library's text, or NULL */
    ULONG               openMs, allocMs, sceneMs;
    struct Picture      pic;
    UBYTE              *ref;            /* the reference's RGBE, once read */
    BOOL                refTried;
    UBYTE              *rgbRow;         /* a PPM row */
    BOOL                ppmWritten;
    BOOL                wrongLib;       /* the opened library is not the file's */
    BOOL                hadResident;    /* one was in memory before */
    char                libId[96];      /* the opened library's ident */
    char                fileId[96];     /* the file's $VER */
    char                resetText[96];  /* RESET VERIFY: ResetCheck.txt's line */
    BOOL                verdict;        /* RESET VERIFY: the check has a result */
    ULONG               wall[PROBE_MAXRUNS], card[PROBE_MAXRUNS];
    UBYTE               io[1024];
    char                line[PROBE_LINEMAX];
    ProbeLine           l;
} Probe;

/* ---- small things ------------------------------------------------------- */

static void say(const char *s)
{
    PutStr(s);
}

/* p->l begun on p->line */
static ProbeLine *line(Probe *p)
{
    Probe_LineStart(&p->l, p->line);
    return &p->l;
}

/* p->line out, with a new line */
static void say_line(Probe *p)
{
    say(p->line);
    say("\n");
}

static BOOL same_text(const char *a, const char *b)
{
    while (*a && *a == *b)
    {
        a++;
        b++;
    }
    return (BOOL) (*a == 0 && *b == 0);
}

/* s's first word, any case, is w */
static BOOL is_word(const char *s, const char *w)
{
    while (*s && *w && ((*s | 0x20) == (*w | 0x20)))
    {
        s++;
        w++;
    }
    return (BOOL) (*s == 0 && *w == 0);
}

/* An ident into buf (max bytes) without its CR/LF */
static void copy_ident(char *buf, const char *s)
{
    LONG n;

    n = 0;
    while (s && s[n] && s[n] != '\r' && s[n] != '\n' && n < 95)
    {
        buf[n] = s[n];
        n++;
    }
    buf[n] = 0;
}

static ULONG eclock(void)
{
    struct EClockVal ev;

    ReadEClock(&ev);
    return ev.ev_lo;            /* (differences below 2^32 ticks: 100 minutes) */
}

static ULONG ms_since(const Probe *p, ULONG then)
{
    return Probe_TicksToMs(eclock() - then, p->efreq);
}

static BOOL ctrl_c(void)
{
    return (BOOL) ((SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) != 0);
}

/* Between the library's calls: the library takes no break of its own, so a
 * Ctrl-C while it allocates the renderer or takes the scene is acted on as
 * soon as that call returns */
static LONG check_break(void)
{
    if (!ctrl_c())
        return RETURN_OK;
    PutStr("*** Break\n");
    return RETURN_FAIL;
}

/* The last failure: what failed, the library's text or the probe's name
 * for the code */
static void say_failure(Probe *p, const char *what)
{
    ProbeLine *l;

    l = line(p);
    Probe_Append(l, "*** ");
    Probe_Append(l, what);
    Probe_Append(l, ": ");
    if (p->errText)
        Probe_Append(l, p->errText);
    else
        Probe_Append(l, Probe_ErrName(p->err));
    Probe_Append(l, " (RZZERR ");
    Probe_AppendSigned(l, p->err);
    Probe_Append(l, ")");
    say_line(p);
}

/* ---- the library ------------------------------------------------------- */

/* The file's "$VER: " string into p->fileId ("" when none or unreadable) */
static void file_version(Probe *p, CONST_STRPTR path)
{
    static const char pat[] = "$VER: ";
    BPTR fh;
    LONG n, i, k, got, matched;
    BOOL done;

    p->fileId[0] = 0;
    fh = Open(path, MODE_OLDFILE);
    if (!fh)
        return;
    matched = 0;
    got = -1;                   /* copying: the next byte's place in fileId */
    done = FALSE;
    while (!done && (n = Read(fh, p->io, sizeof(p->io))) > 0)
        for (i = 0; i < n && !done; i++)
        {
            k = p->io[i];
            if (got >= 0)
            {
                if (k == 0 || k == '\r' || k == '\n' || got >= 95)
                    done = TRUE;
                else
                    p->fileId[got++] = (char) k;
            }
            else if (k == pat[matched])
            {
                if (pat[++matched] == 0)
                    got = 0;
            }
            else
                matched = (k == pat[0]) ? 1 : 0;
        }
    p->fileId[got > 0 ? got : 0] = 0;
    Close(fh);
}

/* OpenLibrary() by the path, and whether it is the drawer's: an OpenLibrary
 * with a path returns a library of that name already in memory, whatever
 * the file holds */
static LONG open_library(Probe *p)
{
    CONST_STRPTR path;
    struct Node *res;
    ULONG t;
    ProbeLine *l;

    path = p->args[A_LIB] ? (CONST_STRPTR) p->args[A_LIB] : (CONST_STRPTR) DEF_LIB;
    Forbid();
    res = FindName(&SysBase->LibList, REFLECTORZZNAME);
    p->hadResident = (BOOL) (res != NULL);
    Permit();
    t = eclock();
    ReflectorZZBase = OpenLibrary(path, 1);
    p->openMs = ms_since(p, t);
    if (!ReflectorZZBase)
    {
        l = line(p);
        Probe_Append(l, "*** cannot open ");
        Probe_Append(l, path);
        Probe_Append(l, " (the drawer's Libs/reflectorzz.library, or LIB <path>)");
        say_line(p);
        return RETURN_FAIL;
    }
    copy_ident(p->libId, ReflectorZZBase->lib_IdString);
    file_version(p, path);
    p->wrongLib = (BOOL) (p->fileId[0] && !same_text(p->libId, p->fileId));
    l = line(p);
    Probe_Append(l, "library : ");
    Probe_Append(l, p->libId[0] ? p->libId : "(no ident)");
    if (!p->fileId[0])
        Probe_Append(l, " (the file's version could not be read: not checked)");
    else if (!p->wrongLib)
        Probe_Append(l, ", the drawer's");
    say_line(p);
    if (p->wrongLib)
    {
        l = line(p);
        if (p->hadResident)
        {
            Probe_Append(l, "*** WARNING: a reflectorzz.library was already in memory, and OpenLibrary() "
                            "returned it, not ");
            Probe_Append(l, path);
        }
        else
        {
            Probe_Append(l, "*** WARNING: the opened library is not ");
            Probe_Append(l, path);
        }
        Probe_Append(l, " (");
        Probe_Append(l, p->fileId[0] ? p->fileId : "no version string");
        Probe_Append(l, ").");
        say_line(p);
        if (!p->args[A_RESIDENT])
        {
            say("*** Run 'Avail FLUSH' (or reboot) and start the probe again, or add RESIDENT to\n"
                "    test the library in memory on purpose.\n");
            return RETURN_ERROR;
        }
        say("          RESIDENT: going on with the library in memory\n");
    }
    return RETURN_OK;
}

/* "card    : ..." from what the library found */
static void say_card(Probe *p)
{
    ProbeLine *l;
    ULONG backend, fw;

    backend = p->info.ri_Backend;
    if (!backend && p->r)
        backend = RZZ_GetRendererAttr(p->r, RZZRA_Backend);
    fw = p->info.ri_Firmware;
    if (!fw && p->r)
        fw = RZZ_GetRendererAttr(p->r, RZZRA_Firmware);
    l = line(p);
    Probe_Append(l, "card    : backend ");
    if (backend == RZZBE_AAR)
        Probe_Append(l, "AAR app");
    else if (backend == RZZBE_KERNEL)
        Probe_Append(l, "1.13 kernel");
    else if (p->r && (fw >> 8) == 1)
        Probe_Append(l, "1.13 kernel (from firmware 1.x; the library does not say)");
    else
        Probe_Append(l, "unknown (the library does not say)");
    Probe_Append(l, ", firmware ");
    if (fw)
    {
        Probe_AppendNum(l, fw >> 8);
        Probe_Append(l, ".");
        Probe_AppendNum(l, fw & 0xFFUL);
    }
    else
        Probe_Append(l, "unknown");
    Probe_Append(l, ", aar.library ");
    if (p->info.ri_AARLib)
        Probe_AppendVersion(l, p->info.ri_AARLib);
    else
        Probe_Append(l, "unknown");
    say_line(p);
    l = line(p);
    Probe_Append(l, "          AAR API: card ");
    if (p->info.ri_AARCard)
        Probe_AppendVersion(l, p->info.ri_AARCard);
    else
        Probe_Append(l, "unknown");
    Probe_Append(l, ", the library's image needs ");
    if (p->info.ri_AARImage)
        Probe_AppendVersion(l, p->info.ri_AARImage);
    else
        Probe_Append(l, "unknown");
    Probe_Append(l, "; host-visible heap ");
    if (p->info.ri_HostFree)
    {
        Probe_AppendMiB(l, p->info.ri_HostFree);
        Probe_Append(l, " free, largest block ");
        Probe_AppendMiB(l, p->info.ri_HostLargest);
    }
    else
        Probe_Append(l, "unknown");
    say_line(p);
}

static LONG alloc_renderer(Probe *p)
{
    ULONG t;
    ProbeLine *l;

    p->info.ri_Size = sizeof(p->info);
    p->err = RZZERR_OK;
    p->errText = NULL;
    t = eclock();
    p->r = RZZ_AllocRendererTags(RZZA_CoreID, probe_core_id, RZZA_Error, (ULONG) &p->err,
                                 RZZA_ErrorText, (ULONG) &p->errText, RZZA_Info, (ULONG) &p->info,
                                 TAG_DONE);
    p->allocMs = ms_since(p, t);
    say_card(p);
    if (!p->r)
    {
        if (p->err == RZZERR_COREID)
        {
            l = line(p);
            Probe_Append(l, "*** the probe's scene was made for core ");
            Probe_AppendHex(l, probe_core_id);
            Probe_Append(l, ", the library renders with core ");
            if (p->info.ri_CoreID)
                Probe_AppendHex(l, p->info.ri_CoreID);
            else
                Probe_Append(l, "(it does not say)");
            Probe_Append(l, ": the probe and the library are from different builds");
            say_line(p);
        }
        say_failure(p, "the card's renderer is not available");
        return p->err ? Probe_ErrRc(p->err) : RETURN_FAIL;
    }
    if (!RZZ_GetRendererAttr(p->r, RZZRA_Replay))
    {
        say("*** this reflectorzz.library is too old for the probe: it cannot take a recorded scene\n");
        return RETURN_ERROR;
    }
    l = line(p);
    Probe_Append(l, "renderer: allocated in ");
    Probe_AppendNum(l, p->allocMs);
    Probe_Append(l, " ms");
    say_line(p);
    return RETURN_OK;
}

static LONG send_scene(Probe *p)
{
    ULONG t;
    ProbeLine *l;

    p->err = RZZERR_OK;
    p->errText = NULL;
    t = eclock();
    if (!RZZ_SetSceneTags(p->r, (APTR) p->sc.blob, RZZA_SceneBytes, p->sc.blobBytes,
                          RZZA_Look, (ULONG) p->sc.look, RZZA_Error, (ULONG) &p->err,
                          RZZA_ErrorText, (ULONG) &p->errText, TAG_DONE))
    {
        say_failure(p, "the scene was not taken");
        return p->err ? Probe_ErrRc(p->err) : RETURN_FAIL;
    }
    p->sceneMs = ms_since(p, t);
    l = line(p);
    Probe_Append(l, "scene   : ");
    Probe_Append(l, probe_scene_desc);
    Probe_Append(l, ", ");
    Probe_AppendNum(l, p->sc.blobBytes);
    Probe_Append(l, " bytes, sent in ");
    Probe_AppendNum(l, p->sceneMs);
    Probe_Append(l, " ms; the host cast ");
    Probe_AppendNum(l, probe_ref_rays);
    Probe_Append(l, " rays, picture sum ");
    Probe_AppendHex(l, probe_ref_sum);
    say_line(p);
    return RETURN_OK;
}

/* ---- a render ------------------------------------------------------------ */

static void render_once(Probe *p, RenderRun *rr)
{
    struct RZZProgress prog;
    ULONG t0, tStop, tPoll, n, i, el;
    ULONG *w;
    LONG st;

    n = (ULONG) p->pic.w * (ULONG) p->pic.h;
    w = (ULONG *) p->pic.rgbe;
    for (i = 0; i < n; i++)
        w[i] = 0;               /* (no row of an earlier picture can pass) */
    rr->state = RZZST_FAILED;
    rr->error = RZZERR_OK;
    rr->text = NULL;
    rr->firstMs = rr->wallMs = rr->stopAckMs = rr->cardMs = rr->rays = 0;
    rr->stopSent = rr->broke = rr->timedOut = FALSE;
    t0 = eclock();
    tStop = t0;
    if (!RZZ_StartRenderTags(p->r, RZZA_Frame, (ULONG) p->sc.frame, RZZA_Error, (ULONG) &rr->error,
                             RZZA_ErrorText, (ULONG) &rr->text, TAG_DONE))
        return;
    do
    {
        st = RZZ_PollRender(p->r, &p->pic, &prog);
        tPoll = eclock();
        el = Probe_TicksToMs(tPoll - t0, p->efreq);
        if (st != RZZST_RUNNING)
            break;
        if (prog.bandBottom > prog.bandTop && rr->firstMs == 0)
            rr->firstMs = el ? el : 1;
        if (!rr->stopSent && ((rr->stopAfterMs && el >= rr->stopAfterMs) || el > RENDER_LIMIT_MS))
        {
            rr->timedOut = (BOOL) (el > RENDER_LIMIT_MS && !rr->stopAfterMs);
            tStop = tPoll;              /* (this poll's time: tPoll - tStop never goes negative) */
            RZZ_StopRender(p->r);
            rr->stopSent = TRUE;
        }
        if (!rr->broke && ctrl_c())
        {
            rr->broke = TRUE;
            if (!rr->stopSent)
            {
                tStop = tPoll;
                RZZ_StopRender(p->r);
                rr->stopSent = TRUE;
            }
        }
        if (rr->stopSent && Probe_TicksToMs(tPoll - tStop, p->efreq) > STOP_LIMIT_MS)
        {
            rr->timedOut = TRUE;
            break;              /* (left running: RZZ_FreeRenderer() ends it) */
        }
        Delay(1);
    } while (st == RZZST_RUNNING);
    rr->state = st;
    rr->wallMs = el;
    if (rr->stopSent)
        rr->stopAckMs = Probe_TicksToMs(tPoll - tStop, p->efreq);
    rr->cardMs = prog.millis;
    rr->rays = prog.rays;
    /* (a Ctrl-C that came during the last Delay or poll was not sampled
     * above: the loop left on the state before it asked) */
    if (!rr->broke && ctrl_c())
        rr->broke = TRUE;
    if (st == RZZST_FAILED)
    {
        rr->error = prog.error;
        rr->text = (CONST_STRPTR) RZZ_GetRendererAttr(p->r, RZZRA_ErrorText);
    }
}

/* A render that did not end as asked: said, and the return code */
static LONG render_failed(Probe *p, const RenderRun *rr)
{
    if (rr->broke)
    {
        say("*** Break\n");
        return RETURN_FAIL;
    }
    if (rr->timedOut)
    {
        say(rr->state == RZZST_RUNNING ? "*** the render did not stop within 10 s of RZZ_StopRender()\n"
                                       : "*** the render took longer than 600 s: stopped\n");
        return RETURN_FAIL;
    }
    p->err = rr->error;
    p->errText = rr->text;
    say_failure(p, "the render failed");
    return p->err ? Probe_ErrRc(p->err) : RETURN_FAIL;
}

/* ---- the picture ------------------------------------------------------------ */

/* The reference's RGBE into p->ref (once): RZZP, width, height, the bytes */
static void read_reference(Probe *p)
{
    CONST_STRPTR path;
    char name[128];
    ULONG head[3], bytes;
    BPTR fh;
    ProbeLine nl;

    p->refTried = TRUE;
    if (p->args[A_REF])
        path = (CONST_STRPTR) p->args[A_REF];
    else
    {
        Probe_LineStart(&nl, p->line);
        Probe_Append(&nl, "PROGDIR:Reference/");
        Probe_Append(&nl, probe_scene_name);
        Probe_Append(&nl, ".rzzp");
        copy_ident(name, p->line);
        path = name;
    }
    bytes = (ULONG) p->pic.w * (ULONG) p->pic.h * 4UL;
    fh = Open(path, MODE_OLDFILE);
    if (!fh)
        return;
    if (Read(fh, head, 12) == 12 && head[0] == 0x525A5A50UL
        && head[1] == (ULONG) p->pic.w && head[2] == (ULONG) p->pic.h)
    {
        p->ref = (UBYTE *) AllocVec(bytes, MEMF_ANY);
        if (p->ref && (ULONG) Read(fh, p->ref, (LONG) bytes) != bytes)
        {
            FreeVec(p->ref);
            p->ref = NULL;
        }
    }
    Close(fh);
    if (p->ref && Probe_Sum(p->ref, bytes) != probe_ref_sum)
    {
        say("    (the reference file is not this scene's: no pixel details)\n");
        FreeVec(p->ref);
        p->ref = NULL;
    }
}

/* TRUE when the picture is the reference's; else what differs, said */
static BOOL check_picture(Probe *p)
{
    ULONG sum;
    ProbeCmp c;
    ProbeDiff d;
    ProbeLine *l;
    LONG k;

    sum = Probe_Sum(p->pic.rgbe, (ULONG) p->pic.w * (ULONG) p->pic.h * 4UL);
    if (sum == probe_ref_sum)
        return TRUE;
    if (!p->refTried)
        read_reference(p);
    l = line(p);
    Probe_Append(l, "    DIFFERENT: sum ");
    Probe_AppendHex(l, sum);
    Probe_Append(l, ", the reference's ");
    Probe_AppendHex(l, probe_ref_sum);
    say_line(p);
    if (!p->ref)
    {
        say("    (no reference picture to read: no pixel details)\n");
        return FALSE;
    }
    c.card = p->pic.rgbe;
    c.ref = p->ref;
    c.lut = probe_tone;
    c.w = p->pic.w;
    c.h = p->pic.h;
    Probe_Compare(&c, &d);
    l = line(p);
    Probe_Append(l, "    ");
    Probe_AppendNum(l, d.pixels);
    Probe_Append(l, " of ");
    Probe_AppendNum(l, (ULONG) p->pic.w * (ULONG) p->pic.h);
    Probe_Append(l, " pixels differ (");
    Probe_AppendNum(l, d.bytes);
    Probe_Append(l, " RGBE bytes); largest difference ");
    Probe_AppendNum(l, (ULONG) d.maxShown);
    Probe_Append(l, " in a shown 8-bit channel, ");
    Probe_AppendNum(l, (ULONG) d.maxRgbe);
    Probe_Append(l, " in an RGBE byte");
    say_line(p);
    l = line(p);
    Probe_Append(l, "    first at ");
    Probe_AppendSigned(l, d.firstX);
    Probe_Append(l, ",");
    Probe_AppendSigned(l, d.firstY);
    Probe_Append(l, ": card RGBE");
    for (k = 0; k < 4; k++)
    {
        Probe_Append(l, " ");
        Probe_AppendNum(l, d.firstCard[k]);
    }
    Probe_Append(l, ", reference");
    for (k = 0; k < 4; k++)
    {
        Probe_Append(l, " ");
        Probe_AppendNum(l, d.firstRef[k]);
    }
    Probe_Append(l, "; all within ");
    Probe_AppendSigned(l, d.x0);
    Probe_Append(l, ",");
    Probe_AppendSigned(l, d.y0);
    Probe_Append(l, " .. ");
    Probe_AppendSigned(l, d.x1);
    Probe_Append(l, ",");
    Probe_AppendSigned(l, d.y1);
    say_line(p);
    return FALSE;
}

/* The return code with a requested picture that could not be written: 20,
 * unless the pictures differ (5 says more) */
static LONG pic_rc(LONG rc, LONG pic)
{
    return pic == RETURN_OK || rc == RETURN_WARN ? rc : pic;
}

/* The picture as TO's PPM, toned as the reference's. RETURN_OK when it was
 * written and closed, RETURN_FAIL otherwise */
static LONG write_ppm(Probe *p)
{
    CONST_STRPTR path;
    BPTR fh;
    ProbeLine *l;
    ProbeTone t;
    LONG y, rowBytes;
    ULONG sum;
    BOOL ok;

    path = (CONST_STRPTR) p->args[A_TO];
    p->ppmWritten = TRUE;
    rowBytes = p->pic.w * 3;
    fh = Open(path, MODE_NEWFILE);
    ok = (BOOL) (fh != 0);
    if (ok)
    {
        l = line(p);
        Probe_Append(l, "P6\n");
        Probe_AppendNum(l, (ULONG) p->pic.w);
        Probe_Append(l, " ");
        Probe_AppendNum(l, (ULONG) p->pic.h);
        Probe_Append(l, "\n255\n");
        ok = (BOOL) (Write(fh, p->line, l->len) == l->len);
    }
    sum = PROBE_SUM_START;
    t.lut = probe_tone;
    t.rgb = p->rgbRow;
    t.n = p->pic.w;
    for (y = 0; ok && y < p->pic.h; y++)
    {
        t.rgbe = p->pic.rgbe + (ULONG) y * (ULONG) p->pic.w * 4UL;
        Probe_ToneRow(&t);
        sum = Probe_SumFrom(sum, p->rgbRow, (ULONG) rowBytes);
        ok = (BOOL) (Write(fh, p->rgbRow, rowBytes) == rowBytes);
    }
    if (fh && !Close(fh))
        ok = FALSE;
    l = line(p);
    if (ok)
    {
        Probe_Append(l, "picture : written to ");
        Probe_Append(l, path);
        Probe_Append(l, ", PPM pixel sum ");
        Probe_AppendHex(l, sum);
        Probe_Append(l, sum == probe_ref_ppm_sum ? " (the reference PPM's)" : " (the reference PPM's: ");
        if (sum != probe_ref_ppm_sum)
        {
            Probe_AppendHex(l, probe_ref_ppm_sum);
            Probe_Append(l, ")");
        }
    }
    else
    {
        Probe_Append(l, "*** cannot write ");
        Probe_Append(l, path);
    }
    say_line(p);
    return ok ? RETURN_OK : RETURN_FAIL;
}

/* ---- the modes ------------------------------------------------------------- */

static void say_run(Probe *p, const RenderRun *rr, LONG n)
{
    ProbeLine *l;

    l = line(p);
    Probe_Append(l, "run ");
    Probe_AppendNum(l, (ULONG) n);
    Probe_Append(l, " of ");
    Probe_AppendNum(l, (ULONG) p->runs);
    Probe_Append(l, ": ");
    Probe_AppendNum(l, rr->wallMs);
    Probe_Append(l, " ms (card clock ");
    Probe_AppendNum(l, rr->cardMs);
    Probe_Append(l, " ms), first rows after ");
    Probe_AppendNum(l, rr->firstMs);
    Probe_Append(l, " ms, ");
    Probe_AppendNum(l, rr->rays);
    Probe_Append(l, " rays");
    say_line(p);
}

static LONG do_runs(Probe *p)
{
    RenderRun rr;
    ProbeRow row;
    LONG i, matched, done, rc;
    BOOL same, failed;
    ULONG rays, minMs, maxMs;
    char head[PROBE_LINEMAX];

    rc = RETURN_OK;
    matched = 0;
    rays = 0;
    failed = FALSE;
    rr.stopAfterMs = 0;
    for (i = 0; i < p->runs; i++)
    {
        render_once(p, &rr);
        /* (a Ctrl-C or a timeout whose next poll says DONE ended the run) */
        if (rr.state != RZZST_DONE || rr.broke || rr.timedOut)
        {
            rc = render_failed(p, &rr);
            failed = TRUE;
            break;
        }
        p->wall[i] = rr.wallMs;
        p->card[i] = rr.cardMs;
        rays = rr.rays;
        say_run(p, &rr, i + 1);
        same = check_picture(p);
        if (same)
            matched++;
        else
        {
            rc = RETURN_WARN;
            if (p->args[A_TO] && !p->ppmWritten)
                rc = pic_rc(rc, write_ppm(p));
        }
    }
    done = i;
    /* the last whole picture; a run that did not finish cleared p->pic at
     * its start, so after one there is none left to write */
    if (p->args[A_TO] && !p->ppmWritten && done > 0)
    {
        if (failed)
            say("picture : not written (the last run did not finish, and its picture is gone)\n");
        else
            rc = pic_rc(rc, write_ppm(p));
    }
    if (done == 0)
        return rc;
    minMs = maxMs = p->wall[0];
    for (i = 1; i < done; i++)
    {
        if (p->wall[i] < minMs) minMs = p->wall[i];
        if (p->wall[i] > maxMs) maxMs = p->wall[i];
    }
    row.load = p->args[A_LOAD] ? (const char *) p->args[A_LOAD] : "Idle";
    row.runs = done;
    row.matched = matched;
    row.medianMs = Probe_Median(p->wall, done);
    row.minMs = minMs;
    row.maxMs = maxMs;
    row.cardMs = Probe_Median(p->card, done);
    row.idleMs = p->args[A_IDLE] ? (ULONG) *(LONG *) p->args[A_IDLE] : 0;
    row.rays = rays;
    say("\n");
    if (p->wrongLib)
        say("*** WARNING: not the drawer's reflectorzz.library (RESIDENT, see above)\n");
    Probe_TableHead(head, 0);
    say(head);
    say("\n");
    Probe_TableHead(head, 1);
    say(head);
    say("\n");
    Probe_TableRow(&row, head);
    say(head);
    say("\n");
    if (done < p->runs)
        say("(the row holds only the runs that finished)\n");
    return rc;
}

static LONG do_stop(Probe *p)
{
    RenderRun rr;
    ProbeLine *l;
    LONG rc;
    BOOL same;

    rr.stopAfterMs = (ULONG) *(LONG *) p->args[A_STOP];
    render_once(p, &rr);
    if (rr.broke || rr.timedOut || rr.state == RZZST_FAILED)
        return render_failed(p, &rr);
    if (!rr.stopSent)
    {
        l = line(p);
        Probe_Append(l, "*** the render was done after ");
        Probe_AppendNum(l, rr.wallMs);
        Probe_Append(l, " ms, before the stop: give a smaller STOP");
        say_line(p);
        return RETURN_FAIL;
    }
    l = line(p);
    Probe_Append(l, "stop    : RZZ_StopRender() ");
    Probe_AppendNum(l, rr.wallMs - rr.stopAckMs);
    Probe_Append(l, " ms into the render; ");
    Probe_Append(l, rr.state == RZZST_STOPPED ? "STOPPED" : "DONE");
    Probe_Append(l, " after ");
    Probe_AppendNum(l, rr.stopAckMs);
    Probe_Append(l, " ms (polled every tick)");
    say_line(p);
    if (rr.state != RZZST_STOPPED)
    {
        /* it ran to its end after the stop: the stop was not seen (or came
         * as the last rows were done; a STOP well before the end tells) */
        say("*** the render ran to its end after RZZ_StopRender(): the stop was not seen\n"
            "    (give a STOP well before the render's end: the check counts only STOPPED)\n");
        return RETURN_FAIL;
    }
    rr.stopAfterMs = 0;
    render_once(p, &rr);
    if (rr.state != RZZST_DONE || rr.broke || rr.timedOut)
        return render_failed(p, &rr);
    same = check_picture(p);
    rc = same ? RETURN_OK : RETURN_WARN;
    l = line(p);
    Probe_Append(l, "again   : the next render ");
    Probe_AppendNum(l, rr.wallMs);
    Probe_Append(l, " ms, picture ");
    Probe_Append(l, same ? "matches" : "DIFFERENT");
    say_line(p);
    if (p->args[A_TO])
        rc = pic_rc(rc, write_ppm(p));
    return rc;
}

/* ResetCheck.txt removed; when it cannot be, the reason and what to do */
static BOOL remove_reset_marker(const char *byHand)
{
    if (DeleteFile(RESET_FILE))
        return TRUE;
    PrintFault(IoErr(), "*** cannot remove " RESET_FILE);
    say(byHand);
    return FALSE;
}

/* RESET START: the marker for VERIFY, then renders until the reset */
static LONG do_reset_start(Probe *p)
{
    RenderRun rr;
    struct DateTime dt;
    char day[LEN_DATSTRING], date[LEN_DATSTRING], tim[LEN_DATSTRING];
    BPTR fh;
    ProbeLine *l;
    LONG n, rc;
    BOOL same, ok;

    DateStamp(&dt.dat_Stamp);
    dt.dat_Format = FORMAT_DOS;
    dt.dat_Flags = 0;
    dt.dat_StrDay = day;
    dt.dat_StrDate = date;
    dt.dat_StrTime = tim;
    DateToStr(&dt);
    l = line(p);
    Probe_Append(l, "RESET START at ");
    Probe_Append(l, date);
    Probe_Append(l, " ");
    Probe_Append(l, tim);
    Probe_Append(l, "\n");
    fh = Open(RESET_FILE, MODE_NEWFILE);
    ok = (BOOL) (fh != 0);
    if (ok)
    {
        ok = (BOOL) (Write(fh, p->line, l->len) == l->len);
        if (!Close(fh))
            ok = FALSE;
    }
    if (!ok)
    {
        PrintFault(IoErr(), "*** cannot write " RESET_FILE " (RESET VERIFY needs it)");
        if (fh && !DeleteFile(RESET_FILE))
        {
            PrintFault(IoErr(), "*** cannot remove the part written of " RESET_FILE);
            say("    Delete it by hand before a RESET VERIFY.\n");
        }
        return RETURN_FAIL;
    }
    say("reset   : the scene now renders again and again. RESET THE AMIGA NOW (Ctrl-Amiga-Amiga)\n"
        "          while it renders; after the boot run: ReflectorAARProbe RESET VERIFY\n");
    rr.stopAfterMs = 0;
    n = 0;
    do
    {
        render_once(p, &rr);
        if (rr.state == RZZST_DONE && !rr.broke && !rr.timedOut)
        {
            n++;
            same = check_picture(p);
            l = line(p);
            Probe_Append(l, "          render ");
            Probe_AppendNum(l, (ULONG) n);
            Probe_Append(l, " done in ");
            Probe_AppendNum(l, rr.wallMs);
            Probe_Append(l, " ms, picture ");
            Probe_Append(l, same ? "matches" : "DIFFERENT");
            Probe_Append(l, "; again (still waiting for the reset)");
            say_line(p);
        }
    } while (rr.state == RZZST_DONE && !rr.broke && !rr.timedOut);
    /* here only without a reset (a reset never comes back): a Break, a
     * render that failed or timed out -- nothing for VERIFY to check */
    rc = render_failed(p, &rr);
    if (remove_reset_marker("    Delete it by hand: no reset came, and a VERIFY must not take it for one.\n"))
        say("          (" RESET_FILE " removed: no reset came)\n");
    else
        rc = RETURN_FAIL;
    return rc;
}

/* RESET VERIFY, first: RESET START's marker, read before the library is
 * opened, and kept; settle_reset_marker() removes it once the check has a
 * result (one VERIFY per reset). Without it there was no reset to check:
 * RC 20, as when it cannot be read */
static LONG read_reset_marker(Probe *p)
{
    BPTR fh;
    LONG n, ioerr;
    ProbeLine *l;

    fh = Open(RESET_FILE, MODE_OLDFILE);
    if (!fh)
    {
        ioerr = IoErr();
        if (ioerr != ERROR_OBJECT_NOT_FOUND)
        {
            PrintFault(ioerr, "*** cannot open " RESET_FILE);
            return RETURN_FAIL;
        }
        say("*** no " RESET_FILE ": RESET VERIFY checks a reset made during RESET START.\n"
            "    Run ReflectorAARProbe RESET START, reset the Amiga while it renders, then VERIFY.\n");
        return RETURN_FAIL;
    }
    n = Read(fh, p->io, sizeof(p->io) - 1);
    ioerr = IoErr();
    Close(fh);
    if (n < 0)
    {
        PrintFault(ioerr, "*** cannot read " RESET_FILE);
        return RETURN_FAIL;
    }
    p->io[n] = 0;
    while (n > 0 && (p->io[n - 1] == '\n' || p->io[n - 1] == '\r'))
        p->io[--n] = 0;
    copy_ident(p->resetText, (const char *) p->io);
    l = line(p);
    Probe_Append(l, "verify  : after ");
    Probe_Append(l, p->resetText[0] ? p->resetText : "a RESET START (its file is empty)");
    say_line(p);
    return RETURN_OK;
}

/* RESET VERIFY, last: the marker goes once the check has a result (a
 * picture compared, or the card failing); a failure before that (another
 * library in memory, no card, Ctrl-C) keeps it for the next VERIFY. A
 * marker that cannot be removed is a failure: it would let a VERIFY
 * without a reset pass for one */
static LONG settle_reset_marker(Probe *p, LONG rc)
{
    if (!p->verdict)
    {
        say("          (" RESET_FILE " kept: run RESET VERIFY again once the above is fixed)\n");
        return rc;
    }
    if (!remove_reset_marker("    Delete it by hand: its reset has been checked, and the next VERIFY needs a\n"
                             "    new RESET START.\n"))
        return RETURN_FAIL;
    return rc;
}

/* A card call that failed in RESET VERIFY: a failure of the card (RC 20
 * with the library's code) is the check's result; one that says this Amiga
 * or card cannot run the probe (RC 10) is not. Out of Amiga memory is not
 * a card failure either: nothing was rendered, so the marker stays for a
 * VERIFY after memory was freed */
static void card_verdict(Probe *p, LONG rc)
{
    if (rc == RETURN_FAIL && p->err != RZZERR_OK && p->err != RZZERR_NOMEM)
        p->verdict = TRUE;
}

/* RESET VERIFY: the renderer at once after the boot */
static LONG do_reset_verify(Probe *p)
{
    RenderRun rr;
    ULONG tDone;
    LONG rc;
    BOOL same;
    ProbeLine *l;

    rr.stopAfterMs = 0;
    render_once(p, &rr);
    tDone = eclock();        /* (before the comparison and the output) */
    p->verdict = (BOOL) !rr.broke;      /* (a Ctrl-C is no result; a timeout is) */
    if (rr.state != RZZST_DONE || rr.broke || rr.timedOut)
        return render_failed(p, &rr);
    same = check_picture(p);
    rc = same ? RETURN_OK : RETURN_WARN;
    l = line(p);
    Probe_Append(l, "verify  : library opened in ");
    Probe_AppendNum(l, p->openMs);
    Probe_Append(l, " ms, renderer in ");
    Probe_AppendNum(l, p->allocMs);
    Probe_Append(l, " ms, scene in ");
    Probe_AppendNum(l, p->sceneMs);
    Probe_Append(l, " ms; first rows ");
    Probe_AppendNum(l, rr.firstMs);
    Probe_Append(l, " ms and the whole picture ");
    Probe_AppendNum(l, rr.wallMs);
    Probe_Append(l, " ms after the start");
    say_line(p);
    l = line(p);
    Probe_Append(l, "verify  : from the probe's start to the first whole picture ");
    Probe_AppendNum(l, Probe_TicksToMs(tDone - p->t0, p->efreq));
    Probe_Append(l, " ms; picture ");
    Probe_Append(l, same ? "matches" : "DIFFERENT");
    say_line(p);
    if (p->args[A_TO])
        rc = pic_rc(rc, write_ppm(p));
    return rc;
}

/* PING: RUNS round trips one way (polled or signalled), and its row */
static LONG ping_way(Probe *p, BOOL signalled)
{
    struct RZZTest t;
    ProbePing row;
    LONG i, ok, err;
    char buf[PROBE_LINEMAX];

    ok = 0;
    for (i = 0; i < p->runs; i++)
    {
        t.rt_Size = sizeof(t);
        t.rt_Micros = t.rt_CardMicros = t.rt_Ok = 0;
        p->errText = NULL;
        err = RZZ_TestTags(p->r, RZZTA_Ping, p->pingBytes, RZZTA_Signalled, (ULONG) signalled,
                           RZZTA_Result, (ULONG) &t, RZZA_ErrorText, (ULONG) &p->errText, TAG_DONE);
        if (err != RZZERR_OK)
        {
            p->err = err;
            say_failure(p, signalled ? "a signalled PING failed" : "a polled PING failed");
            return Probe_ErrRc(err);
        }
        p->wall[i] = t.rt_Micros;
        p->card[i] = t.rt_CardMicros;
        if (t.rt_Ok)
            ok++;
        if (ctrl_c())
        {
            say("*** Break\n");
            return RETURN_FAIL;
        }
    }
    row.way = signalled ? "signalled" : "polled";
    row.bytes = p->pingBytes;
    row.runs = p->runs;
    row.ok = ok;
    row.medianUs = Probe_Median(p->wall, p->runs);
    row.minUs = row.maxUs = p->wall[0];
    for (i = 1; i < p->runs; i++)
    {
        if (p->wall[i] < row.minUs) row.minUs = p->wall[i];
        if (p->wall[i] > row.maxUs) row.maxUs = p->wall[i];
    }
    row.cardUs = Probe_Median(p->card, p->runs);
    Probe_PingRow(&row, buf);
    say(buf);
    say("\n");
    return ok == p->runs ? RETURN_OK : RETURN_WARN;
}

static LONG do_ping(Probe *p)
{
    ULONG backend;
    LONG rc, rc2;
    char buf[PROBE_LINEMAX];

    if (ReflectorZZBase->lib_NegSize < RZZ_TEST_NEGSIZE)
    {
        say("ping    : not offered by this library (it has no RZZ_TestTagList)\n");
        return RETURN_ERROR;
    }
    backend = p->info.ri_Backend ? p->info.ri_Backend : RZZ_GetRendererAttr(p->r, RZZRA_Backend);
    say("\n");
    Probe_PingHead(buf, 0);
    say(buf);
    say("\n");
    Probe_PingHead(buf, 1);
    say(buf);
    say("\n");
    rc = ping_way(p, FALSE);
    if (rc > RETURN_WARN)
        return rc;
    if (backend != RZZBE_AAR)
    {
        say("(signalled: on the AAR backend only)\n");
        return rc;
    }
    rc2 = ping_way(p, TRUE);
    return rc2 > rc ? rc2 : rc;
}

/* ---- set-up and clean-up ----------------------------------------------------- */

static LONG parse_args(Probe *p)
{
    p->rda = ReadArgs(TEMPLATE, p->args, NULL);
    if (!p->rda)
    {
        PrintFault(IoErr(), "ReflectorAARProbe");
        return RETURN_FAIL;
    }
    p->mode = MODE_RUNS;
    p->runs = p->args[A_RUNS] ? *(LONG *) p->args[A_RUNS] : DEF_RUNS;
    if (p->runs < 1 || p->runs > PROBE_MAXRUNS)
    {
        say("ReflectorAARProbe: RUNS must be 1 to 64\n");
        return RETURN_FAIL;
    }
    if (p->args[A_STOP])
    {
        p->mode = MODE_STOP;
        if (*(LONG *) p->args[A_STOP] < 1)
        {
            say("ReflectorAARProbe: STOP needs a time in ms\n");
            return RETURN_FAIL;
        }
    }
    if (p->args[A_RESET])
    {
        if (p->mode != MODE_RUNS)
        {
            say("ReflectorAARProbe: one of STOP, RESET, PING\n");
            return RETURN_FAIL;
        }
        if (is_word((const char *) p->args[A_RESET], "START"))
            p->mode = MODE_RESETSTART;
        else if (is_word((const char *) p->args[A_RESET], "VERIFY"))
            p->mode = MODE_RESETCHECK;
        else
        {
            say("ReflectorAARProbe: RESET START or RESET VERIFY\n");
            return RETURN_FAIL;
        }
    }
    if (p->args[A_PING])
    {
        if (p->mode != MODE_RUNS || *(LONG *) p->args[A_PING] < 4)
        {
            say("ReflectorAARProbe: PING <bytes> (4 or more), not with STOP or RESET\n");
            return RETURN_FAIL;
        }
        p->mode = MODE_PING;
        p->pingBytes = (ULONG) *(LONG *) p->args[A_PING];
        if (!p->args[A_RUNS])
            p->runs = DEF_PINGS;
    }
    return RETURN_OK;
}

static LONG open_timer(Probe *p)
{
    struct EClockVal ev;

    if (OpenDevice(TIMERNAME, UNIT_ECLOCK, (struct IORequest *) &p->treq, 0) != 0)
    {
        say("ReflectorAARProbe: cannot open timer.device\n");
        return RETURN_FAIL;
    }
    p->timerOpen = TRUE;
    TimerBase = p->treq.tr_node.io_Device;
    p->efreq = ReadEClock(&ev);
    p->t0 = ev.ev_lo;
    return RETURN_OK;
}

/* The scene, the library, the renderer, then the mode */
static LONG probe_card(Probe *p)
{
    LONG rc, err;
    ULONG bytes;
    ProbeLine *l;

    err = Probe_ParseScene(probe_rzzt, probe_rzzt_words, &p->sc);
    if (err != PROBE_SCENE_OK)
    {
        l = line(p);
        Probe_Append(l, "*** the probe's own scene is damaged (");
        Probe_AppendSigned(l, err);
        Probe_Append(l, ")");
        say_line(p);
        return RETURN_FAIL;
    }
    rc = open_library(p);
    if (rc != RETURN_OK)
        return rc;
    rc = alloc_renderer(p);
    card_verdict(p, rc);
    if (rc == RETURN_OK)
        rc = check_break();             /* (a Ctrl-C during the allocation) */
    if (rc == RETURN_OK && p->mode == MODE_PING)
        return do_ping(p);
    if (rc != RETURN_OK)
        return rc;
    rc = send_scene(p);
    card_verdict(p, rc);
    if (rc == RETURN_OK)
        rc = check_break();
    if (rc != RETURN_OK)
        return rc;
    p->pic.w = p->sc.w;
    p->pic.h = p->sc.h;
    bytes = (ULONG) p->sc.w * (ULONG) p->sc.h * 4UL;
    p->pic.rgbe = (UBYTE *) AllocVec(bytes, MEMF_ANY);
    p->rgbRow = (UBYTE *) AllocVec((ULONG) p->sc.w * 3UL, MEMF_ANY);
    if (!p->pic.rgbe || !p->rgbRow)
    {
        say("*** out of memory for the picture\n");
        return RETURN_FAIL;
    }
    if (p->mode == MODE_STOP)
        return do_stop(p);
    if (p->mode == MODE_RESETSTART)
        return do_reset_start(p);
    if (p->mode == MODE_RESETCHECK)
        return do_reset_verify(p);
    return do_runs(p);
}

static LONG run(Probe *p)
{
    LONG rc;

    rc = parse_args(p);
    if (rc != RETURN_OK)
        return rc;
    rc = open_timer(p);
    if (rc != RETURN_OK)
        return rc;
    say(PROBE_VERS "\n");
    if (p->mode != MODE_RESETCHECK)
        return probe_card(p);
    rc = read_reset_marker(p);
    if (rc != RETURN_OK)
        return rc;
    rc = probe_card(p);
    return settle_reset_marker(p, rc);
}

static void cleanup(Probe *p)
{
    if (p->r)
        RZZ_FreeRenderer(p->r);     /* (stops a render left running) */
    p->r = NULL;
    FreeVec(p->ref);
    FreeVec(p->rgbRow);
    FreeVec(p->pic.rgbe);
    if (ReflectorZZBase)
        CloseLibrary(ReflectorZZBase);
    ReflectorZZBase = NULL;
    if (p->timerOpen)
        CloseDevice((struct IORequest *) &p->treq);
    TimerBase = NULL;
    if (p->rda)
        FreeArgs(p->rda);
}

int main(void)
{
    static Probe probe;         /* (zeroed; off the Shell's stack) */
    LONG rc;

    UtilityBase = OpenLibrary("utility.library", 37);
    if (!UtilityBase)
    {
        PutStr("ReflectorAARProbe needs utility.library 37\n");
        return RETURN_FAIL;
    }
    rc = run(&probe);
    cleanup(&probe);
    CloseLibrary(UtilityBase);
    UtilityBase = NULL;
    return (int) rc;
}
