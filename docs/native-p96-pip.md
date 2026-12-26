# Native P96 PIP (video overlay)

The ZZ9000 shows Picasso96 PIP windows with a dedicated overlay plane in the
FPGA. The PL fetches the YUV source straight from DDR, converts it to RGB, and
composites it into the display while scanning out. The ARM only programs the
plane and hands over new frames at vblank. When the PL plane can't handle a
window, the ARM software compositor draws it instead.

Applications don't need to change. Programs that call `p96PIP_*` directly,
and programs that go through cgxvideo, use the same driver path.

## How a frame reaches the screen

```mermaid
flowchart LR
  App["App / cgxvideo"] -->|p96PIP_*| Card["ZZ9000.card"]
  Card -->|OP_VIDEO_OVERLAY| FW["ARM firmware<br/>overlay.c"]
  FW -->|eligible, packed 4:2:2| HW["overlay_hw.c<br/>VDMA + formatter ops"]
  FW -->|eligible, planar 4:2:0| PACK["Core 1 packs into staging"] --> HW
  FW -->|not eligible| SW["ARM compositor<br/>RGB shadow buffers"]
  HW --> VDMA["Overlay MM2S VDMA"] --> LB["Line buffer"] --> PX["YUV→RGB, colour key"] --> OUT["video_formatter scanout"]
  SW --> OUT
```

The driver sends `OP_VIDEO_OVERLAY` with:

- the P96-managed source bitmap and its actual pitch
- the source layout: one of the YUV422 orders, or planar 4:2:0 with the
  addresses of all three planes
- the destination rectangle
- the active flag and the colour key

The firmware checks this against the current screen mode and picks a path.

For a P96 source, the VDMA reads the packed YUV422 bitmap that P96 owns. It
rescans that bitmap every frame, so a new picture written by the application
appears without any work from the ARM. `ZZ9000.card` sizes that bitmap from
the friend bitmap's bytes per pixel and reserves a complete final YUV pair for
odd widths, so the packed-YUV pitch is right at every screen depth.

### Planar 4:2:0 sources

Picasso96 3.7 added `RGBFB_YUV420P`: a full-size Y plane and quarter-size U
and V planes. A picture is 12 bits per pixel instead of 16, so a program sends
a quarter less data over the Zorro bus. On an A4000 with a 68060, copying
frames from Fast RAM into the PIP bitmap ran at these rates:

| Source | YUV422 | YUV420P |
| --- | ---: | ---: |
| 320x240 | 48.9 fps | 63.6 fps |
| 640x480 | 11.6 fps | 16.0 fps |
| 720x576 | 8.6 fps | 11.9 fps |

It needs a Zorro III card, Picasso96 3.7 or newer, and a firmware and
`ZZ9000.card` that both know the format. Older firmware refuses the window,
and `p96PIP_OpenTags()` returns an error. The width and height of the source
must be even.

The plane in the PL reads packed YUV only, so core 1 packs the three planes
into one of the staging buffers described below. The application does not say
when a picture is complete. The firmware therefore packs the source again and
again, once every two display refreshes on the native plane: 30 times a second
on a 60 Hz screen. The plane starts with the first packed picture; until then,
for a few refreshes, the window shows its key colour. A card that runs without
its second ARM core refuses the format.

A program opens the PIP with `P96PIP_SourceFormat, RGBFB_YUV420P` and gets the
planes by passing an array of three `RenderInfo` structures to
`p96LockBitMap()`. Use the `BytesPerRow` of each one: rows can be padded. Do
not ask `p96GetBitMapAttr()` for `P96BMA_WIDTH` of such a bitmap. In
Picasso96 3.7.0 (`Picasso96API.library` 3.10) that call divides by zero and
crashes the Amiga.

### Media sessions

SDK video sessions with overlay output come from ZZPlay and other
`zz9k.library` players. A session with shared-buffer output never reaches the
plane (see [zz9k-media-output.md](../sdk/docs/zz9k-media-output.md)). The
decoder outputs planar 4:2:0. Core 1 packs each frame into one of two
packed-YUV422 staging buffers that are not being scanned and writes it back to
DDR. At the next vblank, core 0 points the VDMA at the new buffer, so the plane
can show a new picture at every refresh. Frames larger than
1280x720 are packed at half size, and the plane scales them back up. This lets
a 1080p stream play natively in a 1280x720 window.

A session that sent subpicture commands has its layer blended into the staging
buffer after the pack, so the plane scans the subtitles and highlights with the
picture. The ARM compositor does not draw the layer
(see [zz9k-media-subpicture.md](../sdk/docs/zz9k-media-subpicture.md)).

## When the native plane is used

The native plane is used when all of these are true:

- The firmware was built with the hardware backend (not
  `ZZ9000OS-legacy-bitstream.elf`).
- The window is active, has a positive size, and at least part of it is on
  screen. The window may extend past any screen edge; the PL clips it.
- The scanned source is at most 1.5 times the window size in each direction.
  A packed P96 source is scanned at full size. An SDK frame is scanned at half size
  when it is over 1280x720, or when its window is too small for the
  full-size frame but not for the half-size one.
- The source is no larger than 2560x4095.

A planar 4:2:0 source follows the SDK rule: it is packed at half size when it
is over 1280x720 or when only the half-size picture fits the window.

Everything else goes to the ARM compositor: in practice, a window less than
two thirds of its scanned source in width or height.

Both paths reject a PIP when the screen uses scan-doubled modes (`scalemode`
≠ 0) or an 8-bit CLUT depth. In that case the PIP fails to open; the firmware
doesn't show an invisible overlay.

Switching between paths drops any staged frames. The hardware path stages
packed YUV and the software path stages full RGB screens, so a frame staged
for one path is never shown on the other.

## Hardware

- An MM2S VDMA for the overlay shares HP0 with the main scanout through a
  two-input AXI interconnect. Main scanout has AXI priority 15 and the overlay
  has 0, so a busy overlay can't starve the desktop. The overlay reads DDR 64
  bits at a time.
- `video_overlay_linebuffer.v` holds eight source rows in eight BRAM banks:
  the two rows the filter is blending and up to six after them. Each row is
  stored twice, split into even and odd macropixel words, so one pixel clock
  reads two neighbouring macropixels from both rows. The formatter's fetch
  stepper requests every source row from the window's first in order,
  whenever a bank is empty or holds a row above the top row on display, so
  fetching runs ahead of the display. A downscaled window blends more than
  one new source row per raster line on average; running ahead spreads that
  over the window instead of needing two whole rows inside one raster line.
  If a row is still late, the stepper skips the rows the display has
  already passed. One request is outstanding at a time. Fetch requests,
  completed-row tags, and generation acknowledgements cross between the
  100 MHz AXI clock and the pixel clock through three `xpm_cdc_handshake`
  instances.
- `video_overlay_filter.v` scales bilinearly. Luma blends pixels i and i+1,
  chroma blends macropixels k and k+1 at half the luma position, and the two
  row results are blended with the row weight. Weights have 8 bits. A 1:1
  window has zero weights everywhere, so its pixels pass through unchanged.
  The line-buffer read and the filter add nine pixel-clock stages.
- `video_overlay_pixel.v` converts YUV to RGB using CCIR601 coefficients and
  compares each pixel with the RGB colour key. The filter unpacks all five
  packed YUV422 layouts before it.
- `video_formatter.v` maps destination pixels and rows to 16.16 fixed-point
  source positions, centre-aligned: pixel d samples
  `d * step + step / 2 - 0.5`, with `step = (source << 16) / destination`. It
  computes the steps and the start position of a clipped window outside the
  pixel critical path. The overlay is composited before the sprite and
  scanline post-processing, so the hardware pointer stays on top.

The firmware programs the formatter through video-control ops 22–27, defined
in `video.h`:

| Op | Name | Data |
|---|---|---|
| 22 | `MNTVF_OP_OVERLAY_CTRL` | enable, key enable, source mode, YUV422 layout |
| 23 | `MNTVF_OP_OVERLAY_POS` | signed destination Y:X |
| 24 | `MNTVF_OP_OVERLAY_SIZE` | destination H:W |
| 25 | `MNTVF_OP_OVERLAY_KEY` | colour key as RGB888 |
| 26 | `MNTVF_OP_OVERLAY_SOURCE_SIZE` | source H:W |
| 27 | `MNTVF_OP_OVERLAY_FRAME` | frame generation token |

The VDMA address, pitch, HSIZE and VSIZE are AXI-Lite registers, written by
`overlay_hw.c`. Geometry and control changes take effect at vblank.

### Frame handoff

The handoff runs in this order:

1. The picture is in DDR first. Core 1 writes a staged picture back when it has
   packed it. A packed P96 source, which the host writes, waits for the full
   L1+L2 cache flush of the vblank.
2. It resets the overlay VDMA, which stops the stream, and reprograms it,
   writing `START_ADDR` first and `VSIZE` last. A running AXI VDMA only uses
   a new start address after `VSIZE` is written (AMD PG020).
3. It advances the frame generation. If the fetcher is still reading a late
   row of the old frame when the restarted stream presents its first beat,
   it holds that start-of-frame beat instead of taking it as part of the old
   frame. The new generation's search for the frame start then takes the
   same beat.
4. The line-buffer side acknowledges the new generation and the formatter
   restarts its fetch stepper at the first visible source row. The fetcher
   stops requesting rows once the raster leaves the visible frame.

Keep this order. Committing the generation before restarting the VDMA, as a
fix for the late row, showed a few top rows and then black on every frame on
an A4000 after a shrunk window went fullscreen; the cause is unknown and the
bench does not reproduce it. The order above depends on the held frame start:
without it, simulation of a 720p window on an overlay stream slowed to about
a third of its rate lost every frame, because the late row took the frame
start and the new generation waited one full stream frame for the next one.

The VDMA is connected directly to the line fetcher with no FIFO in between, so
no data from the old frame can survive the reset.

## Firmware and bitstream must match

The firmware and the bitstream share an ABI, and release packages have to pair
them. The default firmware expects formatter RTL that includes the overlay
plane. `ZZ9000OS-legacy-bitstream.elf` is built with the hardware backend
switched off at compile time. It runs on older bitstreams and always uses the
ARM compositor.

## Status

### Hardware results on default `zorro3`

- 640x480@30 MPEG-1 at exact size shows correct video with no flicker. Paced
  playback runs at about 27–28 fps. Uncapped, it reaches 69.1 fps playback and
  93.1 fps decode-call. A 318x240 clip, whose width is an odd number of
  macroblocks, runs at 23 fps playback and 209 fps decode-call.
- Moving, partial clipping and obscuring, resizing, closing and reopening
  produce no artifacts.
- The PIP is correct at 1280x1024 in both 16-bit and 32-bit.
- RiVA works through native P96 PIP and also through cgxvideo.
- DPMS, the live scanline modes off/classic/soft/gradient, and taking over
  native video or videocap and returning all work. The scanline result shows
  that changing the control doesn't disturb the PIP. It doesn't show visible
  shading drawn together with the PIP, because high-resolution RTG suppresses
  shading and P96 modes scaled down to low resolution can't show an overlay.
- Planar 4:2:0 PIPs were checked on an A4000 (`zorro3-aga`) on a 1920x1080
  32-bit screen by reading the staging buffers back over the bus. Every byte
  was correct for 320x240 enlarged to 640x480, 640x480 and 720x576 at exact
  size, 642x362 (a padded pitch) enlarged to 960x540, and 1280x720 and 720x576
  packed at half size for small windows.
- After closing, core 1 stays online, there are no failed requests and no live
  buffers or surfaces, and all 4,128,768 bytes of the shared heap are free.

Upscaling was measured with the same 640x480@30 clip and direct AX audio, at
exact size and in an enlarged window:

| Metric | Exact size | Enlarged |
| --- | ---: | ---: |
| Decoded frames | 4,405 | 4,405 |
| Presented frames | 4,379 | 4,374 |
| Discarded or late frames | 26 | 31 |
| Average playback | 29.916 fps | 29.925 fps |
| Audio underruns | 13 | 10 |

The presented-ratio difference (0.0011) is under the 0.002 noise threshold,
and the two runs looked the same.

### Simulation and timing

- `video_overlay_pixel` simulation covers layout, luma, clamping and the key
  for all five layouts.
- The formatter xsim sweep passes 31 of 31 configurations, with zero pixel
  mismatches. The sweep covers:
  - 32/16/15-bit base modes
  - odd widths
  - a 1920-pixel full-width line
  - non-integer up- and downscaling
  - negative-edge clipping
- The line-buffer xsim covers:
  - stalls and resync after an unexpected SOF
  - bank wrap
  - disable and source-generation invalidation
  - a generation programmed while the overlay is disabled
  - filling all banks ahead of the display, reusing only passed rows, and
    one outstanding request
  - reading two rows at once, and holding a row pair back until both rows
    are loaded
- `test/video/run_overlay_scale_sim.sh` checks every pixel of complete
  windows against a bit-exact bilinear reference (`overlay_bilinear_ref.vh`),
  with luma and chroma varying per pixel and per row. It covers downscales,
  upscales, 1:1, an odd source width, windows clipped at each edge
  (including rows that fall into vertical blanking), the fullscreen toggle
  with and without a mode change, and an overlay stream that delivers a
  source row in about 60% of a raster line. That last case needs eight banks
  with bilinear filtering; four left late rows.
- The bilinear `zorro3-aga` build meets timing in Vivado 2018.3: +0.162 ns
  setup and +0.026 ns hold on the 150 MHz pixel clock, and uses 56.5 of 140
  BRAM tiles and 19 DSPs. The BRAM read addresses, sample geometry and bank
  selection are registered, and reads use the BRAM output register. The
  overlay crosses clock domains only through its three XPM handshakes.

### Not yet qualified on hardware

- The six non-default board variants. Their bitstreams pass synthesis,
  implementation, DRC, bus-skew and timing. Hardware acceptance has been
  recorded only for default `zorro3`.
- Wider clipping and scale-ratio coverage, which is part of the release
  matrix.
- Bilinear scaling and the eight-bank fetcher, which have passed simulation
  only. An earlier nearest-neighbour four-bank build showed resized windows
  down to the 1.5x limit correctly on an A4000 (`zorro3-aga`).

## Known limitations

- Colour-key occlusion is opportunistic: other windows on top of the PIP hide
  it only where the colour key matches.
- Planar 4:2:0 PIPs are not offered on Zorro II.
- SDK frames and planar P96 sources need a pack step. Core 1 converts each
  planar 4:2:0 frame to packed YUV422 before the plane can read it. A planar
  4:2:0 fetch would
  remove that step: the plane would read Y, Cb and Cr directly, with explicit
  fences between the display and decode buffers, so the decoder could not
  reuse a displayed frame until the PL had passed its last visible overlay
  line. P96 would still own the window geometry and lifetime. The planar
  fetch is not implemented.

## Design rules from bring-up

The 1:1 plane needed nine hardware revisions (r3–r9b) before it showed
correct video. These rules came out of them, and the design still follows
each one:

- Main scanout has AXI priority over the overlay on HP0, and the overlay reads
  64 bits at a time. Without that, main scanout starved on the shared port and
  the output flickered and broke up around the PIP. Staging buffers use the
  P96 pitch, and the ARM's formatter register writes are IRQ-atomic.
- A new VDMA `START_ADDR` takes effect only after `VSIZE` is written.
  Otherwise the VDMA keeps scanning the old (cleared) P96 source.
- The formatter waits for the acknowledged generation handoff, the VDMA is
  reset every frame, and there is no overlay FIFO. Starting line zero at
  vblank, before the ARM's cache flush and address commit, showed two frames
  superimposed.
- Fetching and displaying a row are separate steps, so row N+1 is fetched
  while row N is shown. A full-width row cannot load in horizontal blanking
  alone.
- Row numbers, tags and valid flags cross clock domains as bundled
  `xpm_cdc_handshake` transfers, not bit by bit.

Downscaled windows need a fetcher that runs ahead of the display. A two-bank
fetcher could only start a row once the previous one was on display, so each
skipped source row put two rows inside one raster line, and a late row was
dropped. On an A4000 every downscaled window then showed the first rows of
the frame and then black, for example a 1920x1080 window and a 720x576
MPEG-2 frame letterboxed to 720x405, while 1:1 and enlarged windows of the
same clips were correct. Simulation shows late and dropped rows only when the
stream is slow, as when the desktop scanout competes for HP0. It does not
reproduce the 720x405 failure at that mode's 27 MHz pixel clock, so the cause
of that case is unconfirmed. The current fetcher holds eight rows and runs
ahead of the display (see [Hardware](#hardware)).

## Comparison with Z3660

The [Z3660](https://github.com/shanshe/Z3660) design was reviewed at `main`
`1dddf79` (2026-07-22). It also uses a second VDMA, but has a single line
buffer and fetches the next row at the visible-line boundary. Its own
formatter source notes a VDMA switch timing window that causes a flickering
line. It has no generation acknowledgement or ready tags, so ZZ9000 has
nothing to take from it here; the fetch/display split described above
handles the same problem.

Its MPEG-1 player does more of the work on the ARM. It buffers up to 1 MiB,
copies FIFO data through a temporary allocation, converts planar output to
RGB32 on the ARM, and flushes the full RGB surface. ZZ9000 streams straight
into the demuxer, keeps decoder-owned planar frames, writes only the packed
YUY2 staging buffer, and does YUV-to-RGB conversion and composition in the PL.

The NEON motion-compensation and IDCT experiments in Z3660's vendored
`pl_mpeg.h` are not bit-exact, so they can't be copied over:

- Its nested rounded averages don't always match MPEG's four-sample formula.
- Several IDCT expressions apply the rounding bias twice: once explicitly,
  then again through a rounding shift.

ZZ9000 decodes MPEG-1 and MPEG-2 with libmpeg2. Its NEON kernels in
`sdk_mpeg2_neon.c` compute the same results as the C code. The card runs a
one-off comparison against the C code before installing them and keeps using
C if they differ. `test/mpeg2_neon/run.sh` runs the same comparison under
qemu-arm.
