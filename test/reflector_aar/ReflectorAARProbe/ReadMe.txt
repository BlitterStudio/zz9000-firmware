ReflectorAARProbe -- Reflector's renderer on the ZZ9000's AAR runtime
=====================================================================

For BlitterStudio/zz9000-firmware#357 (follow-up to #330): one fixed
Reflector scene rendered on the ZZ9000 through reflectorzz.library, timed,
and checked against the host's reference picture, byte for byte. Plus the
two separate checks: stopping a render, and resetting the Amiga during one.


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
  Reference/Digests.txt      the reference's sums and SHA-256s
  Scene/Showcase.rsd         the scene, as text (what is being rendered)
  Scene/Showcase.rzzt        the prepared scene exactly as the probe sends
                             it (it is also built into the probe)
  Source/                    the probe's source (MIT licence), a Makefile
                             for m68k-amigaos-gcc and SAS/C, and the
                             library's public headers it uses (Include/)

The scene: Showcase.rsd at 640 x 512, quality Good -- a checker floor, a
glass sphere, mirror disc, gold sphere, copper cylinder, a box and a chain,
soft sun shadows and a point light; 8,526,986 rays. Measured on our A4000D
(68060, ZZ9000 Zorro III, aar.library 0.2): 18.95 s idle on firmware master
7122879f (median of 3, card clock 18.71 s), 18.96-18.99 s on 64949f00;
every picture the reference.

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
    drawer's; the probe notices, says so, and asks for 'Avail FLUSH' or a
    reboot.

Without a ZZ9000, without aar.library, or with an AAR runtime whose API
minor the library's app image does not take, the probe says so and ends
with return code 10.


Arguments
---------

  ReflectorAARProbe [RUNS <n>] [LOAD <label>] [IDLE <ms>] [TO <file.ppm>]
                    [STOP <ms>] [RESET START|VERIFY] [PING <bytes>]
                    [LIB <path>] [REF <file>]

  RUNS <n>     renders the scene n times (default 3) on one renderer. Each
               is timed with timer.device's E-clock from the start of the
               render to the whole picture back in Amiga memory, polled
               every tick (20 ms). Every picture is checked against the
               reference. Ends with a result row to paste.
  LOAD <label> the row's label: Idle (default), MiniGL, "Card audio", Both
  IDLE <ms>    the Idle row's median in ms: the row then shows the drop
               against it, (t - idle) / t, as throughput, like #330
  TO <file>    writes the card's picture as a PPM (the first one that
               differed, else the last), toned like Reference/Showcase.ppm,
               and prints its pixel sum against the reference PPM's
  STOP <ms>    the stop check: starts a render, calls RZZ_StopRender() that
               many ms into it, and measures until the library reports it
               stopped (polled every tick); then renders the whole picture
               again on the same renderer and checks it
  RESET START  the reset check, first half: renders again and again until
               you reset the Amiga (leaves PROGDIR:ResetCheck.txt behind)
  RESET VERIFY the second half, right after the boot: allocates the renderer
               at once, renders, checks the picture, and reports how long
               each step took from the probe's start
  PING <bytes> the card's round trip instead of a render: RUNS (default 20)
               PINGs of that many bytes through the library's own path,
               polled, and on the AAR backend also signalled; median, min,
               max. Only where the library offers it (else it says so)
  LIB <path>   another library than Libs/reflectorzz.library
  REF <file>   another reference than Reference/Showcase.rzzp

Return codes: 0 all well, 5 a picture differs from the reference, 10 this
Amiga or card cannot run it (no ZZ9000, no AAR runtime, a version
mismatch), 20 a failure (the render failed or timed out, Ctrl-C, bad
arguments, missing files).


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

A run of 3 takes about a minute. Ctrl-C stops the probe at any time (the
render it was in is stopped and the renderer freed).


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
