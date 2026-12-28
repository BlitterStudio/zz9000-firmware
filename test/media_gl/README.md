# A film from a media session into MiniGL textures

`zz9k-media-gl` plays an MPEG-1 or MPEG-2 program stream on a MiniGL screen and
prints what each step takes. It is the program behind the figures in #548. It
follows "The picture as a MiniGL texture" in
[zz9k-media-output.md](../../sdk/docs/zz9k-media-output.md): the session writes
RGB565 pictures into a shared buffer with two slots, and `glTexSubImage2D` gets
a pointer into a slot, with mipmap generation off.

It plays no sound and does not keep the film's speed: it runs as fast as it can.

## Building

```sh
make -C test/media_gl MINIGL_SDK=/path/to/minigl-sdk
make -C test/media_gl film      # test.mpg: 640x360, 150 pictures, needs ffmpeg
```

`MINIGL_SDK` is a MiniGL client SDK with `minigl-shared-library/include/` and
`lib/libminigl.a`. It is not part of this repository, so the CI does not build
the program. Keep the compiler settings in the Makefile: with GCC 16.2 and
`-O2 -m68060 -m68881` the program reset an A4000/060, and why is not known.

## Running

It needs Zorro III, minigl.library, and firmware with shared-buffer output.
Copy the program and the film to `RAM:`, so that no disk is measured.

```
Stack 100000
zz9k-media-gl FILE/A,COPY/S,SEQ/S,COUNT/K/N,SIZE/K
```

- `SEQ` finishes every step before the next one starts, so each line is the
  time of that step alone. Compare firmware or library versions with this.
- Without `SEQ`, the picture before is shown while the card converts the next
  one into the other slot. This gives the pictures a second a program can reach.
  The work overlaps, so the time of a single line says little.
- `COPY` copies the slot to fast RAM and uploads from there.
- `COUNT` is the number of pictures, 150 if left out.
- `SIZE` is the size the card scales the picture to, for example `512x288`.

## The output

| Line | What it covers |
|---|---|
| read + send film | reading the file and passing it to the session |
| decode call | the DECODE and PRESENT calls |
| wait for picture | from the PRESENT reply until the picture is complete |
| card: colours | the conversion as the card measured it |
| copy to fast RAM | `COPY` only |
| texture updates | all `glTexSubImage2D` calls, and `glFinish` with `SEQ` |
| draw + swap | the quads and `mglSwitchDisplay`, and `glFinish` with `SEQ` |
| whole picture | everything for one picture |

At the end it draws the last picture from card memory and from fast RAM, reads
both back and counts the bytes that differ. It should be 0. The control, a
drawing with black textures, must differ, or the comparison says nothing.

Return codes: 0 all well, 5 the pictures differ, the check was not possible or
GL reported an error, 10 this system or file cannot run it, 20 a failure.
