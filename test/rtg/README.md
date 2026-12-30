# RTG regression harness

This host-side harness compiles the production `gfx.c` and checks RTG drawing
operations against independent reference implementations on deterministic
buffers. It also checks the pitch contract used by the drawing code, the
AAR window copy (`aar_window_copy_test.c`, built with the firmware's
`surface_allocator.c` and `sdk_smp_lock.c`), the time to the next
vertical blank that the AAR window display reads (`scanout_blank_test.c`,
for `scanout_blank.h`) and the drawing queue. `blit_queue_test.c` checks
`blit_queue.h`, the Zorro III batch ring in `blit_batch.h` and the rectangle
size counted by `blitter_op_area` in `gfx.h`. The batch cases cover partial
batches, sequence wrap, ordering with mailbox draws, draws published just
before an SDK request and session resets.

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

## Check the linked NEON loops

After `./build_firmware.sh`, check both firmware images:

```sh
python3 test/rtg/check_neon_loops.py ZZ9000_proto.sdk/ZZ9000OS/build/ZZ9000OS*.elf
```

The mailbox and Zorro III batches share the same renderers. The linker
places the fill, invert, overlapping move, masked and transparent copy
loops, plus AAR scaling and window copies. Disjoint plain copies still
use `memcpy`. The check reports the address of each short vector store
loop and its byte offset within
a 32-byte instruction cache line. Check these addresses again after a
compiler or kernel change. The offset of a loop inside its function can
change even when the function starts at the same address.

On a ZZ9000, 100×100 32-bit solid fills took about 27 µs on the ARM when
the loop started at offset 0 or 16, versus about 24 µs at offset 12.
The difference was much smaller at 64×64. Treat a flagged address as a
reason to measure on the card, not as evidence of a slowdown in every
kernel. Adjust the corresponding offset in `src/lscript.ld` under
`ZZ9000_proto.sdk/ZZ9000OS`, not the alignment of the pixel buffers.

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
