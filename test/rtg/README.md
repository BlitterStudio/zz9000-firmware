# RTG regression harness

This host-side harness compiles the production `gfx.c` and checks RTG drawing
operations against independent reference implementations on deterministic
buffers. It also checks the pitch contract used by the drawing code, the
AAR window copy (`aar_window_copy_test.c`, built with the firmware's
`surface_allocator.c` and `sdk_smp_lock.c`), the time to the next
vertical blank that the AAR window display reads (`scanout_blank_test.c`,
for `scanout_blank.h`) and the queue of operations drawn after their
acknowledge, with the rectangle size its statistics count
(`blit_queue_test.c`, for `blit_queue.h` and `blitter_op_area` in `gfx.h`).

## Run

Run the checks from the repository root:

```sh
make -C test/rtg test
```

Run the host micro-benchmark with:

```sh
make -C test/rtg bench
```

`test` runs the regression executable, the window-copy test, the
scanout-blank test, the blit-queue test and `pitch_contract_test.py`.
`bench` runs the regression executable with `--bench`.

The host build compiles only the scalar paths in `gfx.c`. To run the same
checks on the NEON paths, built for the Cortex-A9 with the firmware's CPU
flags and run under `qemu-arm` in Docker:

```sh
test/rtg/neon_run.sh
```

## Native Picasso96 scroll benchmark

Build from the repository root:

```sh
mkdir -p build
docker run --rm -v "$PWD/test/rtg:/src:ro" -v "$PWD/build:/out" \
  amigadev/crosstools:m68k-amigaos m68k-amigaos-gcc -m68030 -O2 -noixemul \
  /src/scroll_amiga.c -o /out/scroll_amiga
```

Copy `build/scroll_amiga` to `RAM:` on a 68030 or newer Amiga with a
Picasso96 Workbench and `Picasso96API.library` v2 or newer. Run in Shell:

```text
RAM:scroll_amiga >RAM:scroll.csv
RAM:scroll_amiga 16 >RAM:scroll16.csv
```

Omit the depth to match Workbench, or request `8`, `15`, `16` or `32`.
The test copies pixels in an offscreen bitmap. If Workbench cannot supply
a matching bitmap, it opens a temporary screen in the requested format
and closes it after the run. `depth` is the depth reported by Picasso96,
which can be 24 for a 32-bit bitmap.
It stops with return code 20 if the format cannot be allocated, the bitmap
is off the card at verification, or a pixel check fails.

Each CSV row times a batch of overlapping copies through `BltBitMap`,
including the final `WaitBlit`. `pitch` is in bytes. `dx` and `dy` give
the signed displacement in pixels. Divide `ticks` by `hz * reps` for
seconds per copy. Before each batch, an untimed copy checks the first,
middle and last destination rows and the surrounding borders. The
1280-pixel-wide vertical moves also test contiguous rows when the pitch
matches the row size.

## Benchmark limits

Compare benchmark results only between firmware revisions on the same host.
Validate any performance change on a card before treating it as hardware
performance.
