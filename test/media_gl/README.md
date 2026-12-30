# A film from a media session into MiniGL textures

`zz9k-media-gl` plays an MPEG-1 or MPEG-2 program stream on a MiniGL screen and
prints what each step takes. It is the program behind the figures in #548. It
follows "The picture as a MiniGL texture" in
[zz9k-media-output.md](../../sdk/docs/zz9k-media-output.md): the session writes
RGB565 pictures into a shared buffer with two slots, and `glTexSubImage2D` gets
a pointer into a slot, with mipmap generation off. Both texture filters use
`GL_NEAREST` so the picture edges never blend with unused black texels in
the last row or column of tiles.

It plays no sound and ignores the film's picture rate. It runs as fast as it
can, or at a fixed 25 pictures a second with `PACE`.

## Building

```sh
make -C test/media_gl MINIGL_SDK=/path/to/minigl-sdk
make -C test/media_gl film      # test.mpg: 640x360, 150 pictures, needs ffmpeg
```

Set `MINIGL_SDK` to the directory containing `minigl-shared-library/include/`
and `lib/libminigl.a`, such as
[RadeonGL's MiniGL 31 SDK](https://github.com/bubbob42/RadeonGL/tree/d09938ded9c5ee4501402117cad811c3a8b8d728/sdk/minigl-31).
This repository's CI does not include that SDK or build the program.

The Makefile keeps `-fcommon` for older SDKs. Without it, GCC 16 can build
an older `zz9k_host.c` that prevents libnix from opening `dos.library` and
crashes before `main()`. With the [SDK fix](https://github.com/BlitterStudio/zz9000-firmware/pull/571),
`-O2 -m68060 -m68881` also works without `-fcommon`. Use `make -B` when
changing compiler flags.

## Running

It needs Zorro III, minigl.library, firmware with shared-buffer output and
enough Fast RAM for one RGB565 picture.
Copy the program and the film to `RAM:`, so that no disk is measured.

```
Stack 100000
zz9k-media-gl FILE/A,COPY/S,SEQ/S,COUNT/K/N,SIZE/K,OVERLAY/S,PREFETCH/S,PACE/S,WORK/K/N,NEXT/S,AFTERSWAP/S,SMALL/S
```

- `SEQ` finishes every step before the next one starts, so each line is the
  time of that step alone. Compare firmware or library versions with this.
- Without `SEQ`, the picture before is shown while the card converts the next
  one into the other slot. This gives the pictures a second a program can reach.
  The work overlaps, so the time of a single line says little.
- `COPY` copies the slot to fast RAM and uploads from there.
- `COUNT` is the number of pictures, 150 if left out.
- `SIZE` is the size the card scales the picture to, for example `512x288`.
- `OVERLAY` draws 24 moving 64x64 sprites over the film before each swap.
  They share one 32x32 RGBA texture, uploaded once before playback. MiniGL
  blends the cyan centres at half opacity, with solid white rims and
  transparent corners. The sprites stay the same size with `SIZE`.
- `PREFETCH` tries to send input before the decoder asks for it. By default
  it tries up to 32 KiB once every two pictures. It checks after decode and
  any `SEQ` conversion wait. If 12 ms or more have passed since the interval
  began (after any pacing wait), it tries again on the next picture instead.
  The write normally comes before texture upload and can overlap colour
  conversion unless you use `SEQ`. Without `PREFETCH` the program sends
  input only on demand.
- `SMALL` requires `PREFETCH`. It tries up to 16 KiB every picture instead.
  Both schedules allow 32 KiB of speculative input over two pictures.
  `SMALL` also uses 16 KiB chunks for on-demand input, including pre-roll.
  The decoder can request more than one chunk per picture.
- `AFTERSWAP` requires `PREFETCH`. It keeps the same decision point but
  reads and sends the chunk after `mglSwitchDisplay`, before any `NEXT`
  work or `glFinish`. This lets input overlap rendering, but leaves less
  time for game logic. With unpaced, overlapped playback the first decode
  has no swap, so reading ahead starts no earlier than the second decode.
  Input the decoder asks for still goes through immediately.
- `PACE` plays at 25 pictures a second. See [Paced runs](#paced-runs).
- `WORK` adds CPU work to each picture of a paced run, from 0 to 40000
  microseconds nominal. It needs `PACE`.
- `NEXT` moves that work to just after `mglSwitchDisplay`. It needs `WORK`
  and `PACE`.

Compare the cost of the sprites, then try reading ahead with the same draw:
```
zz9k-media-gl test.mpg
zz9k-media-gl test.mpg OVERLAY
zz9k-media-gl test.mpg OVERLAY PREFETCH
```

The `PREFETCH` line counts writes accepted early (`ahead`), early writes
that returned `BUSY` (`busy`) and writes the decoder asked for (`on demand`).
The counts include the end-of-file marker. On `BUSY`, the program keeps
the unsent data and lets the decoder run before trying again.
`read + send film` includes all attempts. With `SEQ`, the decoder can ask
for the end-of-file marker after the last timed interval.

Without `PACE`, the `25 fps` line counts intervals longer than 40 ms, including
startup and the final wait. It prints the first and last times. With `COUNT 1`
they refer to the same interval. These are timings from the Amiga with sync
off, not a count of missed display refreshes.

## Paced runs

`PACE` uses 25 pictures a second whatever the film's rate, with sync off.
Before the clock starts, the program draws the initial black textures, with
the sprites if `OVERLAY` is set, calls `glFinish` and gets the first decoded
picture ready. This pre-roll is reported separately.

Each picture has a 40000 microsecond slot. All deadlines count from the
start of the clock: the first is 40000 microseconds after it, the second
80000, and so on. The program calls `glFinish` after every swap. In overlapped
playback it then checks that the next picture has finished converting, using
part of the spare time reported for the current picture. It waits with
timer.device only for the time left. If drawing or the check runs late, the
next slot starts without a wait. The program never skips a picture or moves
later deadlines.

These times show when `glFinish` returned. They do not prove when the display
scanned a picture out.

A paced run reports:

- the pre-roll time
- the elapsed time, including the waits
- the number of late pictures and the worst lateness
- the number of pictures a full 40000 microseconds or more behind
- the average spare time per picture in microseconds, with a late picture
  counted as 0

The step times for input, decode and conversion include the first picture.
Calibration runs before pre-roll and neither counts towards playback time.

`WORK` runs a fixed, calibrated number of integer movement updates for 64
objects in each picture. By default it runs before the texture updates and can overlap
a conversion that is still pending. The program reports the time the work
really took, including any time it was preempted, which can differ from the
number you asked for.

With `NEXT`, the 68k works on the next game update while the card can still
be rendering the current picture. The program does the same work even on the
last picture. A deadline now requires both the work and `glFinish` to finish
in time. This only helps if the game can do that work one picture ahead.

Run a baseline, then try a few budgets with the same draw:
```
zz9k-media-gl test.mpg OVERLAY PREFETCH PACE
zz9k-media-gl test.mpg OVERLAY PREFETCH PACE SMALL
zz9k-media-gl test.mpg OVERLAY PREFETCH PACE AFTERSWAP
zz9k-media-gl test.mpg OVERLAY PREFETCH PACE WORK 5000
zz9k-media-gl test.mpg OVERLAY PREFETCH PACE WORK 10000
zz9k-media-gl test.mpg OVERLAY PREFETCH PACE WORK 10000 NEXT
zz9k-media-gl test.mpg OVERLAY PREFETCH PACE WORK 10000 NEXT SMALL
zz9k-media-gl test.mpg OVERLAY PREFETCH PACE WORK 10000 NEXT AFTERSWAP
zz9k-media-gl test.mpg OVERLAY PREFETCH PACE WORK 20000
```

The spare time and the `WORK` runs show how much CPU headroom this program
has. The movement updates stand in for application logic. A real program uses
memory and the cache differently and may take uneven time from picture to
picture, so measure it with its own code.

## The output

| Line | What it covers |
|---|---|
| read + send film | reading the file and passing it to the session |
| decode call | the DECODE and PRESENT calls |
| wait for picture | from the PRESENT reply until the picture is complete |
| card: colours | the conversion as the card measured it |
| 68k work | elapsed time for the simulated game logic with a nonzero `WORK` budget |
| copy to fast RAM | `COPY` only |
| texture updates | all `glTexSubImage2D` calls, and `glFinish` with `SEQ` |
| draw + swap | the film, optional sprites and `mglSwitchDisplay`, plus `glFinish` on the last picture or on every picture with `SEQ` or `PACE`. Excludes `AFTERSWAP` input and `NEXT` work. |
| whole picture | time between swaps, from the start of playback for the first picture through the final `glFinish` for the last. With `PACE`, the active time through `glFinish`, excluding the subsequent conversion check and pacing wait |

At the end it draws the last picture from card memory and from Fast RAM.
It draws and reads back black textures before each upload. The two black
controls must match. The two pictures must also match byte for byte and
differ from the control. With `OVERLAY` the program then draws the last picture
again with the sprites and checks a centre, rim and corner pixel on each
against the film and expected colours. None of the checks count towards FPS.

Return codes: 0 all well, 5 a picture or sprite check failed, the check was
not possible or GL reported an error, 10 this system or file cannot run it,
20 a failure during playback or cleanup. If the session cannot close, the
program leaves both buffers allocated because the card may still write to them.
