# A film from a media session into MiniGL textures

`zz9k-media-gl` plays an MPEG-1 or MPEG-2 program stream on a MiniGL screen and
prints what each step takes. It is the program behind the figures in #548. It
follows "The picture as a MiniGL texture" in
[zz9k-media-output.md](../../sdk/docs/zz9k-media-output.md): the session writes
RGB565 pictures into a shared buffer with two slots, and `glTexSubImage2D` gets
a pointer into a slot, with mipmap generation off. Both texture filters use
`GL_NEAREST` so the picture edges never blend with unused black texels in
the last row or column of tiles.

It plays no sound and does not keep the film's speed: it runs as fast as it can.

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
zz9k-media-gl FILE/A,COPY/S,SEQ/S,COUNT/K/N,SIZE/K,OVERLAY/S,PREFETCH/S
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
- `PREFETCH` tries to send up to 32 KiB of input before the decoder asks
  for it. It tries at most once every two pictures, and only if less than
  20 ms has passed since the last swap or the start of playback. The write
  can overlap colour conversion unless you use `SEQ`. Without `PREFETCH`
  the program sends input only when the decoder asks.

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

The `25 fps` line counts intervals longer than 40 ms, including startup and
the final wait. It prints the first and last times separately. With `COUNT 1`
they refer to the same interval. These are timings from the Amiga with sync
off, not a count of missed display refreshes.

## The output

| Line | What it covers |
|---|---|
| read + send film | reading the file and passing it to the session |
| decode call | the DECODE and PRESENT calls |
| wait for picture | from the PRESENT reply until the picture is complete |
| card: colours | the conversion as the card measured it |
| copy to fast RAM | `COPY` only |
| texture updates | all `glTexSubImage2D` calls, and `glFinish` with `SEQ` |
| draw + swap | the film, optional sprites and `mglSwitchDisplay`, plus `glFinish` on the last picture or every picture with `SEQ` |
| whole picture | time between swaps, from the start of playback for the first picture through the final `glFinish` for the last |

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
