# Shared-buffer output of a media session

A media session can write each presented picture into memory the Amiga can
read, instead of showing it on the ZZ9000 display. The card scales the picture
to the size the client asks for and converts it to INDEX8, bitplanes, RGB565
or RGB555. A program can draw the result itself, copy it into a native AGA
screen, or hand it to another graphics card. Timing, audio and the decode
loop are those of the media session described in
[zz9k-library.md](zz9k-library.md#streaming-video-sessions).

Both outputs can also draw DVD subtitles and menu highlights over each
picture. The commands, the REFRESH call that redraws a still into the next
slot, and status page 7 are in
[zz9k-media-subpicture.md](zz9k-media-subpicture.md).

The design follows the proposal by luvwagn in issue 238.

## Discovery

The video service flags word has no free bit. Firmware that has the output
lists at least 15 opcodes (17 with the subpicture layer):
`opcode_count >= ZZ9K_VIDEO_OPCODE_COUNT_SHARED_OUTPUT` means
`ZZ9K_OP_MEDIA_SESSION_OUTPUT_CONFIG` (`0x0b0e`) exists.
`zz9k_video_shared_output_available()` in `zz9k/host.h` tests it.

Firmware without the output answers a BEGIN with `output_format = 2` with
`ZZ9K_STATUS_BAD_REQUEST`. Treat that and `ZZ9K_STATUS_UNSUPPORTED` as "not
available". Status page 6 reports the output flags the firmware accepts in
`value[3]`, so a client can check a flag before it asks for it. The current
mask leaves out `ZZ9K_MEDIA_OUTPUT_DITHER_DIFFUSION`.

## Calls

1. `zz9k_media_session_begin()` with
   `output_format = ZZ9K_VIDEO_OUTPUT_SHARED_BUFFER`. The session does not use
   the overlay: presentation page 4 reports it as not `OWNED`, and PRESENT never
   waits for an overlay. `width` and `height` are the size of the stream, as
   for an overlay session.
2. `zz9k_media_session_output()` (`ZZ9K_OP_MEDIA_SESSION_OUTPUT_CONFIG`,
   `ZZ9KMediaSessionOutputDesc`) after BEGIN and before the first PRESENT. It
   may be sent again between pictures, for example after a resize. It answers
   `ZZ9K_STATUS_BUSY` while a picture is being written, and
   `ZZ9K_STATUS_UNSUPPORTED` for an overlay session. The reply is the main
   result with `bytes_written` set to the size of one picture. After a new
   configuration no picture counts as complete and the next picture goes to
   slot 0.
3. DECODE and PRESENT as for an overlay session. A PRESENT before OUTPUT_CONFIG
   answers `ZZ9K_STATUS_BAD_REQUEST`.

PRESENT queues the conversion on core 1, behind the session's DECODE, and
releases the decoder frame at once. The reply carries `PRESENTED`,
`ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_PENDING` and, when the picture goes to slot 1,
`ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_SLOT1`. `bytes_written` is the size of one
picture. The picture is complete when status page 6
(`ZZ9K_MEDIA_STATUS_OUTPUT`) no longer has `ZZ9K_MEDIA_OUTPUT_STATUS_PENDING`.
Core 0 publishes the slot at that point, after core 1 has written it back from
the L1 and L2 caches to memory, so a client that reads a slot only after it is
complete sees every byte of the picture. PRESENT answers `BUSY` while the
previous picture is still being written, and CLOSE answers `BUSY` for the same
reason.

With `PENDING` on the status page a client does not have to count its own
PRESENT calls. The page also carries counters and the conversion time:

| Page 6 field | Meaning |
| --- | --- |
| `flags` | `CONFIGURED`, `COMPLETE` (a picture of the current layout is written), `SLOT1` (the newest complete picture is in slot 1), `PENDING` |
| `value[0]` | Pictures written since BEGIN |
| `value[1]` | Pictures presented since BEGIN |
| `value[2]` | Conversion time of the newest written picture, in microseconds, as core 1 measured it |
| `value[3]` | Mask of `ZZ9KMediaOutputFlags` the firmware accepts |

An overlay session answers the page with every field zero.

## Slots

Slot 0 starts at `buffer_offset` in the buffer named by `buffer_handle`. Slot 1
starts at `buffer_offset + slot_stride`; `slot_stride = 0` means one slot. Both
are multiples of 4, and the stride is at least the size of one picture. With
two slots the pictures alternate 0, 1, 0, 1 from the first picture after a
configuration, so the client can read the newest complete slot while the card
writes the other. With one slot the card overwrites it, and the client must not
read while `PENDING` is set.

The buffer must be readable by the 68k:

| Bus | Buffer |
| --- | --- |
| Zorro III | Any shared buffer that is not `ZZ9K_ALLOC_CARD_ONLY`. `zz9k_alloc_shared()` drops `ZZ9K_ALLOC_HOST_WINDOW` on Zorro III, so a plain allocation comes from the mapped shared heap and slots larger than the 64 KiB host window work. A firmware allocation that does ask for the window gets at most those 64 KiB. |
| Zorro II | A `ZZ9K_ALLOC_HOST_WINDOW` buffer. The generation-2 window is 16 KiB on the 2 MiB and 4 MiB layouts and 80 KiB on the 8 MiB layout (see [zz9k-zorro2-services.md](zz9k-zorro2-services.md)), shared with every other client. 160x100 in 5 planes is 10,000 bytes a slot, so one slot fits the 16 KiB window and two do not. |

The firmware answers `ZZ9K_STATUS_BAD_REQUEST` for a buffer that is card-only
or media-class, on Zorro II for one that is not in the host window, and for a
range that does not hold `buffer_offset` plus the slots. The buffer and the
palette buffer stay pinned until the output is bound again or the session
closes, so `FREE_SHARED` answers `BUSY` for them. The Zorro II path has not been
run on hardware.

## Formats

| Format | One picture | Layout |
| --- | --- | --- |
| `ZZ9K_SURFACE_FORMAT_INDEX8` | `pitch * height` | One pen per byte, below `1 << depth` |
| `ZZ9K_SURFACE_FORMAT_PLANAR` | `pitch * height * depth` | The leftmost pixel is the top bit of a byte. Separate planes (default): plane p, row y at `(p * height + y) * pitch`, a normal BitMap. Interleaved: row y, plane p at `(y * depth + p) * pitch`, a BMF_INTERLEAVED BitMap |
| `ZZ9K_SURFACE_FORMAT_RGB565`, `_RGB555` | `pitch * height` | Big-endian 16-bit words |

`pitch` is in bytes; for PLANAR it is the pitch of one plane row. It must be at
least `width` (INDEX8), `(width + 7) / 8` (PLANAR) or `2 * width` (RGB). Bytes
between the end of a row and the pitch are not written. The bits of the last
byte of a PLANAR row beyond `width` are written as zero. The output is at most
1920x1088; the stream may be scaled up or down freely.

`ZZ9KMediaOutputFlags`:

| Flag | Meaning |
| --- | --- |
| `ZZ9K_MEDIA_OUTPUT_DEPTH_MASK` (`0x0f`) | INDEX8 and PLANAR: 1 to 8 bits, 0 means 8. Must be 0 for RGB. |
| `ZZ9K_MEDIA_OUTPUT_PLANAR_INTERLEAVED` | The interleaved layout. PLANAR only. |
| `ZZ9K_MEDIA_OUTPUT_DITHER_ORDERED` | 4x4 Bayer threshold, anchored to the output pixel grid, so it does not change from picture to picture. Any format. |
| `ZZ9K_MEDIA_OUTPUT_DITHER_DIFFUSION` | Floyd-Steinberg. Not implemented: firmware answers `ZZ9K_STATUS_UNSUPPORTED`. It stays clear in the mask on status page 6. With `ORDERED` it is `BAD_REQUEST`. |
| `ZZ9K_MEDIA_OUTPUT_PALETTE_HOST` | The card reads the palette from `palette_handle` and `palette_offset`. INDEX8 and PLANAR only. |
| `ZZ9K_MEDIA_OUTPUT_SCALE_NEAREST` | Point sampling. The default is bilinear, and a box average on an axis that shrinks by a factor of two or more. |

Error diffusion is not implemented because it needs a second quantiser with its
own error rows, and its output changes from picture to picture. The ordered
dither covers the 25 fps case. A client can see that diffusion is missing
before it asks, through the mask on page 6.

## Palettes

Without `PALETTE_HOST` the card uses a fixed palette that depends on the depth.
`zz9k_media_output_fixed_palette()` in `zz9k/media_output.h` builds it; load it
into the screen before you show the pictures.

| Depth | Colours | Layout |
| --- | --- | --- |
| 1, 2 | 2, 4 | Gray ramp, the colour of a pixel is its luma |
| 3 | 8 | 2x2x2 cube |
| 4 | 16 | 2x4x2 |
| 5 | 32 | 4x4x2 |
| 6 | 64 | 4x4x4 |
| 7 | 125 | 5x5x5 |
| 8 | 252 | 6x7x6 |

A cube of R x G x B levels has colour `(r * G + g) * B + b`. A channel with L
levels puts level k at `round(k * 255 / (L - 1))`. Entries beyond the colours in
use are black and are never produced. Depth 8 uses 6x7x6 rather than 8x8x4,
which would give blue only four levels.

With `PALETTE_HOST` the palette is 256 big-endian `0x00RRGGBB` words (1024
bytes, the layout `ZZ9K_OP_QUERY_PALETTE` writes); only the first `1 << depth`
words are used. The card reads it at every picture, so a client may change it
without reconfiguring. The card maps colours to the nearest entry by squared
RGB distance (lowest index on a tie), through a table of 5-5-5 cells it builds
when the palette changes. Building it takes about 3 ms on a PC for 256 colours.
There is no adaptive palette per picture and no palette per slot.

## Scaling and conversion

`test/media/media_output_test.c` defines the result: it compares the firmware
code with a plain scalar reference. In order:

1. Each plane is scaled to the output size, vertically first, rounded to 8 bits,
   then horizontally. Chroma is scaled from its own half-size plane, its samples
   taken as sitting between pairs of luma pixels.
2. Bilinear: sample position `(i + 1/2) * src / dst - 1/2`, weights in 1/256.
   Nearest: sample `floor((i + 1/2) * src / dst)`. On an axis where
   `src >= 2 * dst` bilinear becomes an exact box average with a 24-bit
   reciprocal.
3. With a subpicture layer, the rows the layer covers are blended into the
   scaled Y, Cb and Cr rows in YCbCr, before the colour conversion. Without a
   layer this step does nothing and the output is the one the other steps
   give. See [zz9k-media-subpicture.md](zz9k-media-subpicture.md).
4. BT.601 limited range, the constants of the overlay compositor:
   `r = (298 (y - 16) + 409 (cr - 128) + 128) >> 8`, `g = (298 (y - 16) -
   100 (cb - 128) - 208 (cr - 128) + 128) >> 8`, `b = (298 (y - 16) + 516
   (cb - 128) + 128) >> 8`, clamped to 0..255.
5. Each channel is quantised to L levels as
   `min(L - 1, floor(v * (L - 1) / 255 + t))`, with `t = (2 * bayer + 1) / 32`
   when `DITHER_ORDERED` is set and `t = 1/2` (plain rounding) when it is not.
   RGB565 uses 32, 64 and 32 levels, RGB555 32 each. The Bayer matrix is
   `0 8 2 10 / 12 4 14 6 / 3 11 1 9 / 15 7 13 5`, indexed by output x and y
   modulo 4. Gray palettes quantise `(77 r + 150 g + 29 b + 128) >> 8`.
6. With a host palette the dither adds `(2 * bayer - 15) * step / 32` to each
   channel before the lookup, `step` being 255, 255, 255, 170, 128, 85, 64, 48
   for depths 1 to 8.

## Cost

Measured with `build/media_output_test --bench` on a PC (x86-64, `-O2`, one
picture, best of 20). The PC build has no NEON, so this is the scalar code. The
table says nothing about the card.

| Picture | PC |
| --- | ---: |
| 320x240 to 320x240, RGB565, INDEX8 or 8 planes | 0.27 to 0.32 ms |
| 352x288 to 320x240, 8 planes, bilinear | 0.39 ms |
| 320x240 to 640x480, RGB565 | 1.25 ms |
| 640x480 to 640x480, RGB565 or 8 planes | 1.1 to 1.3 ms |
| 640x480 to 320x240, 8 planes, box average | 0.62 ms |

On the card, parts of the loop are NEON, bit-exact with the scalar code:

| Step | NEON | Scalar |
| --- | --- | --- |
| RGB565 and RGB555 as wide as the stream, bilinear: chroma upsampling, colour matrix and quantiser in one pass | 16 pixels at a time | the last `width % 16` pixels of a row |
| RGB565 and RGB555 otherwise: colour matrix and quantiser | 8 pixels at a time | the last `width % 8` pixels of a row |
| Vertical blend of two source rows, any format | 16 pixels at a time | the last pixels of a row |
| Horizontal two-tap pass, any format: every bilinear case (enlarging, shrinking by less than two) and point sampling that shrinks by less than about two | 8 pixels at a time | the last pixels of a row, source planes narrower than 16 pixels, stronger point-sampled shrinks |
| Box average (an axis that shrinks by two or more) | no | all of it |
| INDEX8 and bitplane quantiser, subpicture blend | no | all of it |

The one-pass row needs an output as wide as the stream and no
`SCALE_NEAREST`; the height is free. Rows a subpicture covers take the separate
passes. With or without dither, RGB565 and RGB555 use it.

`value[2]` of status page 6 and `zz9k-mediaout` give the time on the card. It
covers the whole job: conversion and writing the slot back from the caches.
For a 640x360 RGB565 picture the reporter of issue 548 measured about 28 ms
with scalar code and 9.1 ms with firmware 3.0.0-rc3. I have not timed the
current code on a card. For scalar code on core 1 the estimates were about 6 to
9 ms for 320x240 and 25 to 35 ms for 640x480. [INFERENCE] INDEX8 and bitplane
output spend most of their time in the scalar quantiser, so those estimates
still apply to them: at 25 fps (40 ms a picture) 320x240 output leaves room for
the decode and 640x480 does not.

The first picture with a 256-colour host palette also pays for building its
colour table. The conversion tables are static data on core 1: about 124 KB of
BSS (`sdk_media_output.o`).

A subpicture layer adds the time to blend it, and the time to copy the picture
when `HOLD_LAST` is set, to `value[2]` of page 6
([zz9k-media-subpicture.md](zz9k-media-subpicture.md)).

## The picture as a MiniGL texture

A program can put the video under its own MiniGL graphics without the pixels
crossing the Zorro bus. This depends on the MiniGL library and module parts of
issue 548. Without them the calls below are ordinary texture uploads.

Use `ZZ9K_SURFACE_FORMAT_RGB565` output with two slots on Zorro III. PRESENT N
answers OK only after picture N-1 has been written, so after that reply the
other slot holds picture N-1 complete. "The other slot" is the one the reply
does not name: PRESENT N goes to slot 1 when the reply has
`ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_SLOT1`. The first PRESENT after a
configuration has no earlier picture. The complete slot stays as it is until the
next PRESENT or REFRESH.

Pass a pointer into that slot to `glTexSubImage2D` with `GL_RGB` and
`GL_UNSIGNED_SHORT_5_6_5`; the big-endian words of the slot are what these
arguments describe. With a MiniGL library and module that support card-memory
texture sources, the library sends the card a reference and the card reads its
own memory. Otherwise the pixels are copied as before. Either way the call is
done with the slot when it returns.

On the RasterIX renderer a texture side is at most 256 texels, so a 640x360
picture is drawn from a grid of six textures: columns 256, 256 and 128 wide,
rows 256 and 128 high, with 104 rows of the lower ones used. With the output
configured at 640x360 and a pitch of 1280 bytes:

```c
static const int tile_x[3] = { 0, 256, 512 }, tile_w[3] = { 256, 256, 128 };
static const int tile_y[2] = { 0, 256 }, tile_h[2] = { 256, 104 };

glPixelStorei(GL_UNPACK_ROW_LENGTH, 640);
for (row = 0; row < 2; row++) {
    for (col = 0; col < 3; col++) {
        glBindTexture(GL_TEXTURE_2D, texture[row][col]);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, tile_x[col]);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, tile_y[row]);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tile_w[col], tile_h[row],
                        GL_RGB, GL_UNSIGNED_SHORT_5_6_5, slot);
    }
}
```

Create the textures once, with `GL_NEAREST` for both filters and
`GL_GENERATE_MIPMAP` set to `GL_FALSE`, and draw each tile 1:1: the lower row
uses texture coordinates up to 104/128. Reset the three unpack values
afterwards if other uploads depend on them.

The card has a direct path for a texture that is `GL_RGB`, has power-of-two
sides up to 256, has level 0 only, has `GL_GENERATE_MIPMAP` off and is not a
framebuffer attachment: it swaps the bytes of the slot straight into the
texture memory the renderer reads. The six textures above qualify. MiniGL
turns mipmap generation on for a new texture, so it has to be switched off
explicitly. Any other texture still works, but the card then makes three passes
over the pixels, and more with mipmaps to build.

## Testing

`make -C test/media test` runs the converter against the reference (geometries
from 1:1 to 1x1, every depth, both planar layouts, odd widths, host palettes),
the slot, pending and BUSY state machine, and the firmware and SDK mirrors.
`sdk/tests/media_output_abi_test.c` and `sdk/tests/mediaout_logic_test.c` cover
the request builder, the reply decoders and the tool logic.

`test/media_neon/run.sh` needs Docker. It builds the converter for ARM twice,
with and without the NEON kernels, compares the two under qemu-arm and runs
`media_output_test` against the NEON build. The times it prints are of emulated
code and do not describe the card.

### Card test with zz9k-mediaout

`zz9k-mediaout FILE.mpg [options]` plays a video-only MPEG-1 or MPEG-2 program
stream into a shared buffer. For every picture it prints the slot, the card's
conversion time, the time until the picture was complete and an FNV-1a checksum
of the slot's active bytes (the padding between a row and its pitch is left
out). The input buffer is the largest of 16, 8, 4 and 2 KiB that the host
window still has room for. Options: `-f rgb565|rgb555|index8|planar`, `-s WxH`,
`-d DEPTH`, `-i` (interleaved), `-o` (ordered dither), `-n` (nearest), `-H`
(gray ramp as host palette), `-1` (one slot), `-c N`, `-x` (no checksum), `-w`
(window, needs cybergraphics).

1. Check the service: `zz9k-services` lists the video service with at least 15
   opcodes.
2. `zz9k-mediaout test.mpg -c 25`: expect `slot 0` and `slot 1` alternating, no
   `note:` line, `average card conversion` of a few ms and `run checksum`.
3. Repeat for `-f planar -d 8 -o`, `-f planar -d 5 -i`, `-f index8 -d 6 -H`,
   `-s 160x100` and `-1`. The run must end with `pictures in` and exit code 0.
4. Run a configuration twice and compare the per-picture sums: they must match.
5. `-w` shows the pictures in a window; an 8-plane picture should look like the
   stream in the fixed palette colours.
6. Zorro II (not run yet): `-f planar -d 5 -s 160x100 -1 -x`.

## Not implemented

Error-diffusion dither, HAM output, an adaptive palette per picture, NEON
kernels for the INDEX8 and bitplane quantiser and the box average, and audio in
`zz9k-mediaout`.
