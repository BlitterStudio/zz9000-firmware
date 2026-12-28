ReflectorAARProbe -- Reflector's renderer on the ZZ9000's AAR runtime
=====================================================================

For BlitterStudio/zz9000-firmware#357 (follow-up to #330): one fixed
Reflector scene rendered on the ZZ9000 through reflectorzz.library, timed,
and checked against the host's reference picture by its sum: a 32-bit
FNV-1a over the picture's RGBE bytes, against the reference's (the
reference file itself is read only to describe a difference). Plus the two
separate checks: stopping a render, and resetting the Amiga during one.


What is in this drawer
----------------------

  ReflectorAARProbe          the probe (a Shell tool; 68000 and up)
  Libs/reflectorzz.library   the renderer's library, with its ARM app image
                             inside; the probe opens THIS one, from its own
                             drawer -- nothing needs installing
  Reference/Showcase.ppm     the host's reference picture, as Reflector
                             saves it (its default tone map)
  Reference/Showcase.rzzp    the same picture as the renderer makes it
                             (RGBE: "RZZP", width, height, then 4 bytes a
                             pixel); the probe reads it to describe a
                             difference
  Reference/Digests.txt      the reference's sums and SHA-256s, and the
                             SHA-256s of the probe and the library with
                             the Reflector commit they were built from
  Scene/Showcase.rsd         the scene, as text (what is being rendered)
  Scene/Showcase.rzzt        the prepared scene exactly as the probe sends
                             it (it is also built into the probe)
  Source/                    the probe's source (MIT licence), a Makefile
                             for m68k-amigaos-gcc and SAS/C, and the
                             library's public headers it uses (Include/)
  Source/Test/               the host test of the probe's portable parts
                             and its data: "make test" in Source/
  Source/Generator/          the two programs that make probescene.c and
                             the reference (they build only in Reflector's
                             own tree; their ReadMe says how they work)

The scene: Showcase.rsd at 640 x 512, quality Good -- a checker floor, a
glass sphere, mirror disc, gold sphere, copper cylinder, a box and a chain,
soft sun shadows and a point light; 8,526,986 rays. Measured on our A4000D
(68060, ZZ9000 Zorro III, aar.library 0.2): 18.95 s idle on firmware master
7122879f (median of 3, card clock 18.71 s), 18.96-18.99 s on 64949f00,
18.97 s on c9f897b9 (card clock 18.72 s); every picture the reference.

The source goes to you under the MIT licence. The library, with
Reflector's renderer and its ARM app image, is a binary for this test.


What it needs
-------------

  - A ZZ9000 on Zorro III, with a BlitterStudio firmware that has the AAR
    runtime (API 0.6: firmware master 7122879f or later), and its
    aar.library (firmware SDK, Libs/aar.library), with the zz9k.library and
    mmu.library aar.library needs.
  - Nothing else. If another reflectorzz.library is already in memory (a
    Reflector run since the boot), OpenLibrary() returns that one, not the
    drawer's; the probe notices, says so and stops with return code 10.
    'Avail FLUSH' (or a reboot) and start it again -- or add RESIDENT to
    test the library in memory on purpose.

Without a ZZ9000, without aar.library, or with an AAR runtime whose API
minor the library's app image does not take, the probe says so and ends
with return code 10.


Arguments
---------

  ReflectorAARProbe [RUNS <n>] [LOAD <label>] [IDLE <ms>] [TO <file.ppm>]
                    [STOP <ms>] [RESET START|VERIFY] [PING <bytes>]
                    [LIB <path>] [REF <file>] [RESIDENT]

  RUNS <n>     renders the scene n times (default 3) on one renderer. Each
               is timed with timer.device's E-clock from the start of the
               render to the whole picture back in Amiga memory, polled
               every tick (20 ms). Every picture's sum is checked against
               the reference's. Ends with a result row to paste.
  LOAD <label> the row's label: Idle (default), MiniGL, "Card audio", Both
  IDLE <ms>    the Idle row's median in ms: the row then shows the drop
               against it, (t - idle) / t, as throughput, like #330
  TO <file>    writes the card's picture as a PPM (the first one that
               differed, else the last whole one), toned like
               Reference/Showcase.ppm, and prints its pixel sum against the
               reference PPM's. A run that did not finish leaves no picture:
               then nothing is written, and the probe says so
  STOP <ms>    the stop check: starts a render, calls RZZ_StopRender() that
               many ms into it, and measures until the library reports it
               STOPPED (polled every tick); then renders the whole picture
               again on the same renderer and checks it. A render that runs
               to its end after the stop fails the check (return code 20):
               give a STOP well before the end (the render takes ~19 s)
  RESET START  the reset check, first half: renders again and again until
               you reset the Amiga. Leaves PROGDIR:ResetCheck.txt for
               VERIFY; when it ends without a reset (Ctrl-C, a failed
               render) it removes the file again
  RESET VERIFY the second half, right after the boot: needs that file
               (without it: return code 20, nothing rendered); allocates
               the renderer at once, renders, checks the picture, and
               reports how long each step took from the probe's start.
               The file is removed once the check has a result (the
               picture compared, or the card failing). When the probe
               stops before that (another library in memory, no card,
               Ctrl-C), or Amiga memory runs out, the file stays: fix the
               cause and run RESET VERIFY again
  PING <bytes> the card's round trip instead of a render: RUNS (default 20)
               PINGs of that many bytes through the library's own path,
               polled, and on the AAR backend also signalled; median, min,
               max. Only where the library offers it (else it says so)
  LIB <path>   another library than Libs/reflectorzz.library
  REF <file>   another reference than Reference/Showcase.rzzp
  RESIDENT     go on with a reflectorzz.library that was already in memory
               (otherwise the probe stops there with return code 10)

Return codes: 0 all well, 5 a picture differs from the reference, 10 this
Amiga or card cannot run it (no ZZ9000, no AAR runtime, a version
mismatch, another reflectorzz.library in memory), 20 a failure (the render
failed, timed out or ran on after a stop, Ctrl-C, bad arguments, missing
files such as ResetCheck.txt for RESET VERIFY, a ResetCheck.txt that
cannot be written, read or removed, a requested picture that could not be
written).


The runs, in order
------------------

Keep the firmware, this drawer and the scene the same throughout. With the
counters-enabled firmware the [app] sched records come in its log as in
#330.

  1. Idle -- nothing else running on the card:

       CD <this drawer>
       ReflectorAARProbe RUNS 3 LOAD Idle TO RAM:idle.ppm

     Note the row's "Median render (s)" as ms (18.512 -> 18512).

  2. MiniGL -- start your MiniGL load first (as in #330: 320 x 240 RGB565
     textured quads), then:

       ReflectorAARProbe RUNS 3 LOAD MiniGL IDLE <idle ms>

  3. Card audio -- start the card-audio stream (22.05 kHz stereo), then:

       ReflectorAARProbe RUNS 3 LOAD "Card audio" IDLE <idle ms>

  4. Both loads:

       ReflectorAARProbe RUNS 3 LOAD Both IDLE <idle ms>

  5. The stop check (no load):

       ReflectorAARProbe STOP 5000

  6. The reset check (no load):

       ReflectorAARProbe RESET START

     When it says "RESET THE AMIGA NOW", wait a few seconds into a render,
     then press Ctrl-Amiga-Amiga. After the boot, as soon as you can:

       CD <this drawer>
       ReflectorAARProbe RESET VERIFY

  7. Optional, the card's round trip of a 1 MiB chunk:

       ReflectorAARProbe PING 1048576

A run of 3 takes about a minute. Ctrl-C stops the probe: in a render, the
render is stopped and the renderer freed. While the library allocates the
renderer or takes the scene, it cannot be interrupted; the probe acts on a
Ctrl-C as soon as that call returns (on the AAR runtime the allocation
took 140-230 ms here; reflectorzz.library's 1.13 kernel path can take a
minute or more).


What to paste back
------------------

  - The whole Shell output of each command above: the header lines
    (library, card, renderer, scene) say which library, backend, firmware,
    AAR API and free host-visible memory were in play; then the runs and
    the result row. The rows of steps 1-4 make the table:

      | Load | Runs | Median render (s) | Min (s) | Max (s) | Card clock (s) | Drop vs. idle | M rays/s | Pictures |

    "Card clock" is the renderer's own time on the card; "Median render"
    is the Amiga's, start to the whole picture back.
  - Each command's return code (Echo $RC after it).
  - The scheduler counters and any audio underruns from your side.
  - Any picture that differed (TO's PPM), and the DIFFERENT lines.

On a difference the probe prints how many pixels differ, the largest
difference in a shown 8-bit channel and in an RGBE byte, the first pixel
that differs with both values, and the box round all of them.
