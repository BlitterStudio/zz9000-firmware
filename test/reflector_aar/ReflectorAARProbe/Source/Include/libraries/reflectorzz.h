#ifndef LIBRARIES_REFLECTORZZ_H
#define LIBRARIES_REFLECTORZZ_H

/*
 * reflectorzz.library -- Reflector's tracer on the MNT ZZ9000's ARM.
 *
 * Reflector builds and prepares the scene as always; the library writes it
 * onto the card, where Reflector's own core (the same one: RZZA_CoreID)
 * renders it and hands the picture back row by row. A Zorro III board is
 * needed. RZZ_AllocRenderer() picks one of two backends by what the card
 * offers (RZZA_Info's ri_Backend and RZZRA_Backend say which):
 *
 *  - RZZBE_KERNEL, MNT firmware 1.x with ZZ9000.card 1.x: the library
 *    launches its resident bare-metal kernel on ARM core 1 (REG_ZZ_ARM_RUN).
 *  - RZZBE_AAR, BlitterStudio firmware with the AAR runtime (API 0.6:
 *    master 7122879f or later) and its aar.library: the library loads its
 *    A32 app image through aar.library (AARLoadMemory, AARStart) and talks
 *    to it by AAR messages and shared blocks. One owner process per
 *    renderer ("reflectorzz card") holds the aar.library handle.
 *
 * BlitterStudio firmware without the AAR runtime has no launcher for the
 * kernel either: RZZERR_NOAAR.
 *
 *   r = RZZ_AllocRendererTags(RZZA_CoreID, RZZ_CORE_ID, RZZA_Error, &err, TAG_DONE);
 *   RZZ_SetSceneTags(r, &scene, RZZA_Look, RZZ_LOOK_MODERN, TAG_DONE);
 *   RZZ_StartRenderTags(r, RZZA_Tracer, &tracer, RZZA_RenderSpec, &spec, TAG_DONE);
 *   while (RZZ_PollRender(r, &picture, &progress) == RZZST_RUNNING)
 *       Delay(6);                   (the picture fills row by row)
 *   RZZ_FreeRenderer(r);
 *
 * The library is passive: the caller polls. One renderer at a time
 * system-wide (there is one ARM core). Call from a process.
 * RZZ_StartRender() while a render runs stops it and starts the new one
 * (the latest wins: a drag's frames).
 *
 * The kernel backend (MNT 1.x) only, from here to the end of this note:
 * after RZZ_FreeRenderer() core 1 stays PARKED in the kernel (a WFE loop,
 * MMU and caches off) until the next renderer or until the card restarts:
 * a launch into a parked core comes up at once, while firmware 1.13 loses
 * most launches from its own idle loop. MEASURED on the A4000T: after a
 * cold start the first launch comes up at once (core 1 is not in that loop
 * yet), and into a parked core every time; only after another program
 * stopped core 1 (ARM_RUN 0) do launches race -- up to RZZA_MaxLaunches
 * tries, a minute or more, then RZZERR_LAUNCH. A core that does not answer
 * at all fails at once with RZZERR_NOCORE. Allocate from a task that may
 * wait.
 * Scene and frame structures are Reflector's core's (scene.h, dat87.h,
 * trace.h, look87.h, render.h, picture.h).
 */

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif
#ifndef UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif

#define REFLECTORZZNAME         "reflectorzz.library"
#define REFLECTORZZ_VERSION     1

struct RZZRenderer;                     /* opaque */
struct Picture;                         /* Reflector's (picture.h) */

/* ---- tags ---- */
#define RZZA_Dummy              (TAG_USER + 0x52A0000)
#define RZZA_CoreID             (RZZA_Dummy + 1)    /* ULONG: the caller's RZZ_CORE_ID (required
                                                       by Alloc; checked by Available if given) */
#define RZZA_Error              (RZZA_Dummy + 2)    /* LONG *: RZZERR_... when a call fails */
#define RZZA_Look               (RZZA_Dummy + 3)    /* SetScene: RZZ_LOOK_MODERN (scene = const
                                                       Scene *) or RZZ_LOOK_1987 (const Dat87 *) */
#define RZZA_Tracer             (RZZA_Dummy + 4)    /* StartRender, modern look: const Tracer *
                                                       (w, h, pixAspect, q) */
#define RZZA_Look87             (RZZA_Dummy + 5)    /* StartRender, 1987 look: const Look87 *
                                                       (w, h, flat) */
#define RZZA_RenderSpec         (RZZA_Dummy + 6)    /* StartRender: const RenderSpec * */
#define RZZA_MaxLaunches        (RZZA_Dummy + 7)    /* Alloc: ULONG, launches to try (default 300) */
#define RZZA_Camera             (RZZA_Dummy + 8)    /* StartRender, modern look: const Camera *
                                                       -- replaces the scene's camera, for this and
                                                       later renders (a drag's frames: no scene
                                                       sent again) */
#define RZZA_Sketch             (RZZA_Dummy + 9)    /* StartRender, modern look: RZZSK_..., the
                                                       sketch instead of rays (sketch.h) */
#define RZZA_Fast               (RZZA_Dummy + 10)   /* Alloc: BOOL, try the fast path (default
                                                       TRUE; it is used only where its self-check
                                                       passes: RZZRA_Fast) */
#define RZZA_Whole              (RZZA_Dummy + 11)   /* StartRender: BOOL, the picture comes back
                                                       once, whole, when the render is done, not
                                                       row by row (a drag's frame, shown whole:
                                                       its earlier passes are never copied); a
                                                       stopped one copies nothing */
#define RZZA_Resume             (RZZA_Dummy + 12)   /* StartRender: const RenderPlace * (render.h):
                                                       take a stopped render up there (a place
                                                       RZZRA_Place gave, its marks with it);
                                                       needs RZZA_ResumePicture */
#define RZZA_ResumePicture      (RZZA_Dummy + 13)   /* StartRender: const struct Picture *, the
                                                       picture so far (the frame's size) */
#define RZZA_BandTop            (RZZA_Dummy + 14)   /* StartRender: ULONG, a band of the frame
                                                       alone (the render farm's pieces): its
                                                       first row ... */
#define RZZA_BandRows           (RZZA_Dummy + 15)   /* ... and its rows (0: the whole frame,
                                                       the default). The caller's picture is
                                                       then the band's: W x rows, row 0 the
                                                       band's first; Render_Band's pixels, the
                                                       whole frame's rows byte for byte when
                                                       the band has a row more above and below
                                                       than it keeps (render.h). Not with
                                                       RZZA_Resume or RZZA_Sketch. An older
                                                       library ignores these two tags: ask
                                                       RZZRA_Bands first */
#define RZZA_SceneBytes         (RZZA_Dummy + 16)   /* SetScene: ULONG, n > 0: `scene` is a
                                                       prepared scene's wire blob of n bytes (as
                                                       an RZZT file holds it after the frame:
                                                       big-endian words, made for the core
                                                       RZZRA_CoreID names), not a Scene / Dat87
                                                       -- a recorded scene replayed with no
                                                       tracer in the caller. RZZA_Look names its
                                                       look. Its pictures do not come with it: a
                                                       blob that names pictures fails at
                                                       StartRender (RZZERR_NOSCENE) */
#define RZZA_Frame              (RZZA_Dummy + 17)   /* StartRender: const ULONG *, the frame's
                                                       RZZ_FRAME_WORDS words as an RZZT file
                                                       holds them, instead of RZZA_Tracer /
                                                       RZZA_Look87 / RZZA_RenderSpec. Not with
                                                       RZZA_Camera, RZZA_Sketch, RZZA_Band... or
                                                       RZZA_Resume (RZZERR_ARGS) */
#define RZZA_ErrorText          (RZZA_Dummy + 18)   /* Available, Alloc, SetScene, StartRender:
                                                       CONST_STRPTR *: on failure, the library's
                                                       own one-line text for it (static, valid
                                                       while the library is open), else left
                                                       alone -- an older library never touches
                                                       it: set it to NULL first */
#define RZZA_Info               (RZZA_Dummy + 19)   /* Available, Alloc: struct RZZInfo *, filled
                                                       (up to its ri_Size) whether or not the
                                                       call succeeds; an older library leaves it
                                                       alone: clear it first */

/* RZZA_Frame's length: the frame words of an RZZT file (version 5) */
#define RZZ_FRAME_WORDS         24

#define RZZSK_NONE              0
#define RZZSK_SOLID             1       /* = 1 + SKETCH_SOLID */
#define RZZSK_WIRE              2       /* = 1 + SKETCH_WIRE */

#define RZZ_LOOK_MODERN         0
#define RZZ_LOOK_1987           1

/* ---- errors ---- */
#define RZZERR_OK               0
#define RZZERR_NOMEM            1       /* Amiga memory */
#define RZZERR_NOCARD           2       /* no ZZ9000 */
#define RZZERR_ZORRO2           3       /* a Zorro II board: not supported */
#define RZZERR_FIRMWARE         4       /* kernel backend: not firmware 1.x (no ARM
                                           launcher); see also RZZERR_NOAAR */
#define RZZERR_DRIVER           5       /* ZZ9000.card not 1.x (its memory may reach ours) */
#define RZZERR_BUSY             6       /* another renderer has the ARM core */
#define RZZERR_COREID           7       /* the caller's core is not the kernel's / app's */
#define RZZERR_LAUNCH           8       /* the kernel (the AAR app) did not come up */
#define RZZERR_MEMORY           9       /* kernel: a Fast RAM board lands on its memory;
                                           AAR: not enough card memory for the app */
#define RZZERR_KERNEL           10      /* the kernel failed (an exception); AAR: the
                                           app failed or the runtime refused its image */
#define RZZERR_TIMEOUT          11      /* the kernel stopped answering */
#define RZZERR_ARGS             12      /* missing or wrong tags */
#define RZZERR_TOOBIG           13      /* the scene or the picture does not fit */
#define RZZERR_SCENE            14      /* the kernel refused the scene */
#define RZZERR_FRAME            15      /* the kernel refused the frame */
#define RZZERR_NOSCENE          16      /* StartRender before a scene */
#define RZZERR_STATE            17      /* not now (a render runs, or none does) */
#define RZZERR_NOCORE           18      /* the ARM core does not answer at all: switch
                                           the Amiga off and on (a warm reboot does
                                           not restart the card) */
#define RZZERR_NOAAR            19      /* a firmware without the launcher, and no
                                           AAR runtime to use instead (no aar.library,
                                           or it finds none) */
#define RZZERR_VERSION          20      /* the card's AAR runtime does not take the
                                           library's app image (its API minor is older
                                           or newer than the image's: RZZA_ErrorText
                                           says which side to update) */

/* ---- RZZA_Info ---- */
#define RZZBE_NONE              0       /* no backend found */
#define RZZBE_KERNEL            1       /* MNT firmware 1.x: the bare-metal kernel */
#define RZZBE_AAR               2       /* BlitterStudio firmware: the AAR app */

/* What the library found on the card. The caller sets ri_Size (and clears
 * the rest); the library fills the fields that fit in it. 0: unknown or
 * none. */
struct RZZInfo
{
    ULONG ri_Size;          /* in: sizeof(struct RZZInfo) */
    ULONG ri_Backend;       /* RZZBE_... */
    ULONG ri_Firmware;      /* the card's firmware version word: major << 8 | minor */
    ULONG ri_AARLib;        /* aar.library's version << 16 | revision */
    ULONG ri_AARCard;       /* the AAR API the card's runtime reports: major << 16 | minor */
    ULONG ri_AARImage;      /* the AAR API the library's app image needs: major << 16 | minor */
    ULONG ri_HostFree;      /* bytes of the card's host-visible heap free */
    ULONG ri_HostLargest;   /* ... and its largest free block */
    ULONG ri_CoreID;        /* the core the kernel / app renders with (RZZRA_CoreID) */
};

/* ---- RZZ_PollRender() states ---- */
#define RZZST_RUNNING           0
#define RZZST_DONE              1       /* the picture is whole */
#define RZZST_STOPPED           2       /* RZZ_StopRender(): the rows so far */
#define RZZST_FAILED            3       /* progress->error says why */

/* What RZZ_PollRender() reports: Render's own fields (render.h), so the
 * caller's progress code works on them unchanged, and the rows it copied. */
struct RZZProgress
{
    LONG  state;            /* RZZST_... */
    LONG  error;            /* RZZERR_... when FAILED */
    LONG  phase;            /* Render.phase */
    LONG  block, y;         /* Render.block, Render.y */
    LONG  markRow, edgeRow; /* Render.markRow, Render.edgeRow */
    LONG  edges;            /* Render.edges */
    ULONG samples;          /* Render.samples */
    ULONG rays;             /* every ray cast */
    ULONG steps;            /* rows stepped so far */
    ULONG millis;           /* render time on the card so far */
    LONG  bandTop;          /* the rows this call copied: [bandTop, bandBottom) */
    LONG  bandBottom;
};

/* ---- RZZ_GetRendererAttr() ---- */
#define RZZRA_State             1       /* RZZST_... of the last poll */
#define RZZRA_Error             2       /* the last RZZERR_... */
#define RZZRA_Rays              3
#define RZZRA_Millis            4
#define RZZRA_Launches          5       /* launches it took (the 1.13 launch race) */
#define RZZRA_Firmware          6       /* major << 8 | minor */
#define RZZRA_PictureMax        7       /* bytes of picture area (smaller with a ZZ9000AX) */
#define RZZRA_CoreID            8       /* the kernel's core */
#define RZZRA_KernelState       9       /* the kernel's own state word (diagnostics) */
#define RZZRA_FaultPC           10      /* after RZZERR_KERNEL */
#define RZZRA_Fast              11      /* TRUE: the card reads at once (the self-check at
                                           RZZ_AllocRenderer passed): no 40 ms waits */
#define RZZRA_Place             12      /* after RZZST_STOPPED: const RenderPlace * where it
                                           stopped (its marks the renderer's, valid until
                                           the next StartRender), or NULL (none kept) */
#define RZZRA_Bands             13      /* TRUE: it renders a band alone (RZZA_BandTop,
                                           RZZA_BandRows; protocol 7). An older library
                                           answers 0 */
#define RZZRA_L2Aux             14      /* the card's L2 (PL310) aux control word, as the
                                           kernel read it (diagnostics; bit 22, Shared
                                           Override, set: no fast path). An older
                                           library answers 0 */
#define RZZRA_ErrorText         15      /* CONST_STRPTR: the library's text for the last
                                           RZZERR_... (NULL: none; an older library
                                           answers 0) */
#define RZZRA_Backend           16      /* RZZBE_...: the path this renderer runs on (an
                                           older library answers 0) */
#define RZZRA_Replay            17      /* TRUE: it takes a recorded scene and frame
                                           (RZZA_SceneBytes, RZZA_Frame). An older
                                           library answers 0 -- and would take the blob
                                           for a Scene: ask first */
#define RZZRA_Generation        18      /* the AAR backend's picture block: its generation
                                           (1, 2, ...: it grows by AAR's retire handshake;
                                           0: none yet). The kernel backend and an older
                                           library answer 0 */

/* ---- RZZ_TestTagList(): DIAGNOSTICS ONLY (Reflector's card test tools,
 * e.g. ReflectorAARProbe's PING) ----
 * One check on the card through the renderer's own path, timed: a PING (the
 * caller's staging bytes read back by the card, their echo and sum) or a
 * FILL (a pattern the card writes into the picture area, read back and
 * compared). Not for renderers in use: call it between renders. RZZERR_...
 * (RZZERR_STATE while a render runs). An older library has no such vector:
 * call it only where ReflectorZZBase->lib_NegSize >= RZZ_TEST_NEGSIZE. */
#define RZZ_TEST_NEGSIZE        78      /* the vector table reaches RZZ_TestTagList (-78) */
#define RZZTA_Ping              (RZZA_Dummy + 0x101)  /* ULONG: a PING of that many bytes
                                                         (at most the staging area) */
#define RZZTA_Fill              (RZZA_Dummy + 0x102)  /* ULONG: a FILL of that many words
                                                         (it may grow the AAR picture block) */
#define RZZTA_Signalled         (RZZA_Dummy + 0x103)  /* BOOL: AAR only -- the owner waits for
                                                         the answer on the runtime's signal (the
                                                         vertical blank), not by polling */
#define RZZTA_Result            (RZZA_Dummy + 0x104)  /* struct RZZTest *: what came back */

struct RZZTest
{
    ULONG rt_Size;          /* in: sizeof(struct RZZTest); filled up to it */
    ULONG rt_Micros;        /* the whole call, E-clock microseconds */
    ULONG rt_CardMicros;    /* AAR: the DOORBELL's send to its answer inside the owner
                               process; the kernel backend: the command to its answer */
    ULONG rt_Ok;            /* TRUE: the echo and the sum (PING), the pattern (FILL) right */
    ULONG rt_EchoTicks;     /* the card's timer at its answer, low word (333.33 MHz) */
    ULONG rt_Generation;    /* RZZRA_Generation after it */
};

#endif /* LIBRARIES_REFLECTORZZ_H */
