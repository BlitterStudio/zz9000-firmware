# Building the ZZ9000 firmware

Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
SPDX-License-Identifier: GPL-3.0-or-later

The normal build produces an ARM firmware ELF and packages it with the
committed FPGA bitstream and FSBL into a BOOT image for the ZZ9000 SD card.
Run every command in this guide from the repository root.

## Build a BOOT image

Install the official Arm GNU Toolchain with newlib (15.3.rel2, the version CI
uses; [Arm's GitLab releases](https://gitlab.arm.com/tooling/gnu-toolchains-for-arm/-/releases))
so that `arm-none-eabi-gcc` and `arm-none-eabi-objcopy` are on `PATH`. Install a host
C compiler as `cc` (or set `CC_FOR_BUILD`), plus `git`, `cmake`, `make`,
`wget`, and `7z`, `7za`, or `7zr`. The firmware build fetches and builds its
pinned codec dependencies when they are absent.

Firmware and module sources build with `-Werror`, and the build has no
warnings with 15.3.rel2. Another compiler version may report new ones; fix
them, or build anyway with `WERROR= ./build_firmware.sh`.

```bash
./build_firmware.sh --rasterix
./build_bootimage.sh
```

App SVC and GL performance counters are off in the normal firmware build.
For a diagnostic build, enable the firmware counters explicitly:

```bash
ZZAPP_PERF_COUNTERS=1 ./build_firmware.sh --rasterix
```

The commands create these files:

| File | Purpose |
|---|---|
| `ZZ9000_proto.sdk/ZZ9000OS/build/ZZ9000OS.elf` | Firmware for the selected build (standard, or RasterIX with `--rasterix`) |
| `ZZ9000_proto.sdk/ZZ9000OS/build/ZZ9000OS-legacy-bitstream.elf` | Firmware for legacy bitstreams |
| `bootimage_work/BOOT.bin` | Image for the `zorro3` bitstream to copy to the ZZ9000 SD card |
| `bootimage_work/bootrom.bin` | Generated 8 KiB autoboot ROM data partition |

`build_firmware.sh` runs the dependency builders for libjpeg-turbo, libpng
(and zlib), the LZMA SDK, libwebp, libmpeg2/liba52, libFLAC, Tremor/libogg,
libvpx, and libopus before it runs `make -C ZZ9000_proto.sdk/ZZ9000OS`.
Their sources and outputs are cached below
`ZZ9000_proto.sdk/ZZ9000OS/build/deps/`.

`build_firmware.sh` stamps the firmware with the Git revision and checkout
status at build start. The UART boot banner reports `dirty=dirty` if Git
sees tracked changes or non-ignored untracked files. CI keeps its toolchain,
bootgen checkout and release archives under the ignored `build/ci/` tree and
checks that each packaged `BOOT.bin` reports the expected clean revision.

The ARM app SDK that the firmware and `test/zzapp` build against lives in
[BlitterStudio/aar](https://github.com/BlitterStudio/aar), the Amiga ARM
Runtime. `sdk/AAR_REF` pins the commit. `build_firmware.sh` runs
`sh sdk/scripts/fetch-aar.sh`, which clones the repository into `sdk/aar/`
(gitignored) or moves an existing checkout to that commit. It refuses to
touch a checkout with local changes. Run the script yourself before
`make -C test/zzapp test` or any direct
`make -C ZZ9000_proto.sdk/ZZ9000OS`. `AAR_REPO` overrides the repository URL
and may be a local path.

The SDK m68k build (`sdk/scripts/build-m68k-amigaos.sh`) compiles `aar-run`
and `libaarserve.a` from the same checkout, next to `aar.library`.

To build against your own aar checkout, set `AAR_DIR` to it. Make and
`build_firmware.sh` then skip the fetch:

```bash
AAR_DIR=$HOME/src/aar ./build_firmware.sh
AAR_DIR=$HOME/src/aar make -C test/zzapp test
```

Without a checkout, the makefiles stop with an error that names the missing
`include/aar/app.h`.

The firmware reports its AAR API version in the mailbox `QUERY`. The pinned
AAR headers supply the application interfaces and error codes. The
hardware-facing `ZZ_*` names in the firmware are separate. See
[docs/app-runtime.md](docs/app-runtime.md#app-interface) for the choices the
firmware makes where the standard leaves room.

To remove the firmware build tree before rebuilding, run:

```bash
./build_firmware.sh clean
./build_firmware.sh --rasterix
./build_bootimage.sh
```

`build_bootimage.sh` packages `bootimage_work/FSBL_exec.elf`,
`bootimage_work/zz9000_ps_wrapper.bit`, and the selected firmware ELF. Override
an input or output only when preparing a separate image:

```bash
./build_bootimage.sh --bitstream path/to/zz9000_ps_wrapper.bit \
  --firmware path/to/ZZ9000OS.elf --output path/to/BOOT.bin
```

The boot ROM data partition is included by default. Use
`--no-preload-bootrom` only for diagnostics.

Copy `bootimage_work/BOOT.bin` to the ZZ9000 SD card, then power-cycle the
Amiga. Put `ZZ9000.CFG` beside `BOOT.bin` on the card to select supported
runtime settings.
See [Restarting the card after an update](docs/modules.md#restarting-the-card-after-an-update)
for the guarded reboot protocol used by Amiga tools.

## Build with Docker

Use the Docker wrappers when the Arm toolchain is unavailable locally. Both
use `debian:bookworm-slim` by default, cache the Arm GNU Toolchain and bootgen
in the `zz9000-arm-toolchain` and `zz9000-bootgen` Docker volumes, build the
standard firmware (without `--rasterix`), and write
`bootimage_work/BOOT-sdk-docker.bin` by default.

From a POSIX shell:

```bash
./build_firmware_docker.sh
```

From PowerShell:

```powershell
.\build_firmware_docker.ps1
```

The POSIX wrapper accepts `--no-clean`, `--no-bootimage`, `--fsbl`, and
`--output PATH`. The PowerShell wrapper accepts `-NoClean`, `-NoBootimage`,
`-Image`, `-Output`, and `-ExtraCFlags`. `--fsbl` rebuilds the FSBL in the
container but does not replace `bootimage_work/FSBL_exec.elf`.

## Rebuild the FPGA bitstream

Rebuild the bitstream after RTL, constraint, IP, or Vivado-project changes.
The Linux and Windows builders recreate `ZZ9000_proto` from
`zz9000_project.tcl`, run synthesis, implementation, and `write_bitstream`,
then copy the generated bitstream into `bootimage_work/`.

Use Vivado 2018.3. On Linux, the default installation is
`/opt/Xilinx/Vivado/2018.3`; set `VIVADO_DIR` to another Vivado 2018.3
installation. On Windows, pass `-VivadoBat` or set `VIVADO_BAT` or
`VIVADO_DIR` if Vivado is not at one of the script's default locations.

For a local E7M build with RasterIX and stencil, pass both switches. A
RasterIX build requires an explicit output path. On Linux:

```bash
./build_bitstream.sh --rasterix --rasterix-stencil --output /tmp/zz9000-e7m-stencil.bit
./build_firmware.sh --rasterix
./build_bootimage.sh --bitstream /tmp/zz9000-e7m-stencil.bit --output /tmp/BOOT-e7m-stencil.bin
```

On Windows:

```powershell
.\build_bitstream.ps1 -RasterIX -RasterIXStencil `
  -OutputBitstream D:\scratch\zz9000-e7m-stencil.bit
```

The generated project targets `xc7z020clg400-1`. A standalone E7M build
without RasterIX defaults to `bootimage_work/zz9000_ps_wrapper.bit`, so pass a
separate output path for diagnostics. CI packages committed bitstreams and
does not run Vivado. Use the [timing sweep](#sweep-placement-directives-for-a-timing-qualified-variant)
to qualify a release bitstream before committing it.

Implementation uses Vivado's `Default` placement directive. Three
environment variables change the implementation run:

| Variable | Effect |
|---|---|
| `ZZ9000_PLACE_DIRECTIVE` | Placement directive; the timing sweep sets it for each attempt. |
| `ZZ9000_ROUTE_DIRECTIVE` | Vivado routing directive, for example when the default route misses the release floor. |
| `ZZ9000_INCREMENTAL_CHECKPOINT` | Absolute path to a routed `.dcp` from the same hardware variant, for an incremental implementation. |

None of them bypasses the placement, CDC or timing checks.

`ZZ9000_BUS_PROBE=1` adds the [Zorro III bus probe](docs/zorro-bus-probe.md)
to a Zorro III bitstream. Such an image is for measurements, not for release.

`ZZ9000_AX_PROBE=1` adds the [AX capture recorder](zz9000ax/README.md#capture-timing-probe)
to a diagnostic bitstream. Select an output outside `bootimage_work/` and clear
the variable before building release images.

`build_bitstream.ps1 -AllowMarginalTiming` lowers the release slack floors to
zero for a diagnostic bitstream; every path must still close. It requires
`-OutputBitstream` outside `bootimage_work/`.

Run the RasterIX walker stream check with
`sh test/rasterix_walk/run.sh --quick`. Set `XRES_MODE=1` for the focused
framebuffer-width test. Both compare emitted pixels and interpolated
attributes with the unmodified walker.

Build a diagnostic bitstream without the Zorro autoboot ROM advertisement:

```bash
./build_bitstream.sh --no-autoboot --output /tmp/zz9000-no-autoboot.bit
```

```powershell
.\build_bitstream.ps1 -NoAutoboot -OutputBitstream D:\scratch\zz9000-no-autoboot.bit
```

Build a standalone A4000 C28 capture diagnostic without RasterIX or stencil.
Its default output is `bootimage_work/capture-c28/zz9000_ps_wrapper.bit`;
it must not replace the default E7M bitstream.

```bash
./build_bitstream.sh --capture-c28
```

```powershell
.\build_bitstream.ps1 -CaptureC28
```

The synthesis flow runs these gates, and a failure stops the build:
`verify_formatter_ooc_timing.tcl` after the formatter's out-of-context
synthesis, `verify_i2s_tx_wiring.tcl` after synthesis, and
`verify_vcap_iob_placement.tcl`, `verify_vcap_cdc_timing.tcl` and
`verify_runtime_pixel_timing.tcl` after implementation, before
`write_bitstream`. The final bitstream is written under
`ZZ9000_proto/ZZ9000_proto.runs/impl_1/` before the builder copies it to its
requested output.

The pixel timing gate checks setup and hold on all 27 SiI9022 video outputs
at both 75 MHz (power-on) and 150 MHz (runtime). The sweep records the
worst setup and hold slack across both clocks.

The I2S wiring gate checks that capture and playback use the stereo bridge
in `audio_clock_0`. [I2S LRCLK timing](docs/testing/pixel-retiming.md#i2s-lrclk-timing)
covers the codec clocks, the simulated sample checks and the paths that
must pass after routing.

### Sweep placement directives for a timing-qualified variant

Use the Windows sweep driver to build one variant serially through
`Default`, `Explore`, `ExtraTimingOpt`, `ExtraNetDelay_high`, and
`AltSpreadLogic_high`. It starts each clean implementation with
`NUMBER_OF_PROCESSORS=4` and embeds an eight-digit `VCAP_DIAG_BUILD_ID`: the
short hash of the current commit, or the value of `-BuildId`. It stops on the
first implementation that passes every gate, including the pixel, overall,
and I2S timing floors.

```powershell
.\build_timing_sweep.ps1 -Variant zorro3-aga
```

The sweep builds both Zorro III variants with RasterIX and stencil from their
matrix entries. The Zorro II and A500 variants build without either feature.

The driver writes the selected bitstream, final timing reports, per-attempt
logs and reports, `SHA256SUMS`, and `sweep-summary.json` below
`build/timing/<variant>/`. It also refreshes
`build/timing/timing-sweep-summary.md` and updates the selected variant entry
in `bootimage_work/variants/timing-qualification.json`. It never copies a
selected bitstream to `bootimage_work/`. If every directive fails, it keeps
the attempt with the largest minimum margin, each margin normalised to its
floor, together with its post-route physical-optimization checkpoint for
diagnosis. The command then exits nonzero and does not update the
qualification record.

For a release, copy only timing-qualified selected results into
`bootimage_work/`, then commit the matching bitstream and qualification record
together. `build_release_assets.sh --require-all` checks every release-matrix
bitstream against that passing record before it packages anything.

## Build hardware variants

`build_variant_bitstreams.sh` changes the release-variant define block in
`mntzorro.v` for each build, restores that file afterward, and writes the
bitstreams below `bootimage_work/`.

Build every release variant on the Linux Vivado host:

```bash
./build_variant_bitstreams.sh
```

Build selected variants:

```bash
./build_variant_bitstreams.sh zorro2 zorro3-aga
```

The supported variant names are `zorro3`, `zorro3-aga`, `zorro2`,
`zorro2-2mb`, `a500`, `a500-2mb`, and `a500plus`. The standard `zorro3` build
writes `bootimage_work/zz9000_ps_wrapper.bit`; the other outputs are under
`bootimage_work/variants/`. The canonical matrix is
`bootimage_work/variants/variant-matrix.sh`; both build drivers and release
packaging read it. [bootimage_work/variants/README.md](bootimage_work/variants/README.md)
lists each variant's hardware, capture clock and firmware ELF set.

From Git Bash on Windows, use the PowerShell builder. Both RasterIX commands
must include `-RasterIXStencil` and end with `-OutputBitstream`, so the
variant builder can append the output path. Use `-CaptureC28` for `zorro3-aga`:

```bash
BITSTREAM_BUILDER="powershell -NoProfile -ExecutionPolicy Bypass -File ./build_bitstream.ps1" \
RASTERIX_BITSTREAM_BUILDER="powershell -NoProfile -ExecutionPolicy Bypass -File ./build_bitstream.ps1 -RasterIX -RasterIXStencil -OutputBitstream" \
RASTERIX_C28_BITSTREAM_BUILDER="powershell -NoProfile -ExecutionPolicy Bypass -File ./build_bitstream.ps1 -RasterIX -RasterIXStencil -CaptureC28 -OutputBitstream" \
  ./build_variant_bitstreams.sh
```

### RasterIX stencil

The four-bit stencil buffer supports per-bit write masking. Release builders
enable it on both RasterIX variants. In standalone builds, stencil defaults
to off. For a stencil diagnostic, pass `-RasterIXStencil` with `-RasterIX`
to `build_bitstream.ps1`, or `--rasterix-stencil` with `--rasterix` to
`build_bitstream.sh`. `zz9000_project.tcl` accepts the same long options.
Write the diagnostic bitstream outside `bootimage_work/`, for example:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File ./build_bitstream.ps1 `
  -CaptureC28 -RasterIX -RasterIXStencil -OutputBitstream D:\scratch\zorro3-aga-stencil.bit
```

The option sets the `ENABLE_STENCIL` parameter of the `zz9k_rasterix` wrapper.
Without it the bitstream has no stencil buffer and the wrapper's read-only
CSR `0x54` reads 0. With it, CSR `0x54` reads `0x53544e31` (`STN1`), which
firmware must check before it enables the stencil test.

The stencil target is one byte per pixel and only the low four bits hold the
stencil value; the renderer writes the upper four bits as zero. Fragment
writes and masked stencil clears apply the write mask per bit; a clear is
clipped to the framebuffer and scissor. The register and target rules are in
`rtl/zz9k_rix/README.md`, the RTL changes in `rtl/rasterix/PATCHES.md`.

Only stencil-enabled builds define `VIDEO_FORMATTER_OVERLAY_FLOOR_STAGE`.
It makes `video_formatter.v` register the overlay source-position floors in
the cycle that already stages the position. This adds 24 flip-flops without
changing latency or pixel output. Builds without stencil keep the original
formatter.

When the stage was added, the stencil image used about 97.5% of the slices.
Without the stage, Explore placement left the overlay sample-weight path at
+0.054 ns of setup slack, below the +0.100 ns pixel-clock floor. That path
runs from the position register through the floor compare and edge decode to
the weight registers' synchronous reset pins. In a stencil-off comparison
with Default placement, the stage gave +0.077 ns on a different path, from
the line-wrap compare in `video_source_sync.v` to the reset pins of
`bound_max_raw`, while the original formatter passed at +0.176 ns.

The directed XSim proof of the masked writes and clears, the scissor bounds,
the neighbouring DDR bytes and the write ordering runs with
`py -3 test/rix_xsim/run_stencil_mask.py --root . --out <scratch>`; see
[test/rix_xsim/README.md](test/rix_xsim/README.md#stencil-proof).

## Package release assets

Build the firmware and the required variant bitstreams before packaging a
release. `build_release_assets.sh` needs `zip` and writes ZIP files to
`release/` by default (`--output DIR` changes it). Each archive directory is
named `zz9000-firmware-<tag>-<variant>` and contains `BOOT.bin`, the sample
`ZZ9000.CFG`, and the `ZZ9K/*.ZZM` optional codec modules. Install every file
in `ZZ9K/` before `BOOT.bin`; do not overwrite `ZZ9000.CFG`.

```bash
./build_firmware.sh
./build_release_assets.sh --tag vX.Y.Z --require-all --elf-set standard
./build_firmware.sh --rasterix
./build_release_assets.sh --tag vX.Y.Z --require-all --elf-set rasterix
```

The two packaging passes produce the seven unsuffixed release archives. The
matrix selects the required firmware ELF set; `--firmware-flavor SUFFIX` only
adds a diagnostic archive-name suffix. Only the unsuffixed `zorro3` package
updates `bootimage_work/BOOT.bin`. `--require-all` verifies every
release-matrix bitstream against its passing SHA-256 entry in
`bootimage_work/variants/timing-qualification.json`;
`--check-qualification` runs only that check and exits.

Every release variant uses the same guarded host-reboot code. Both the
standard and RasterIX builds link it into their current and legacy-bitstream
ELFs. The shared linker script requires the reboot write handler, poll and
query, and the Fast RAM interlock.

### Stage the Aminet packages

After both GitHub releases are public under the same `vX.Y.Z` tag, run this
from the firmware checkout with Python 3 and an authenticated `gh`. Staging
uses LHa for UNIX (`lha`) if installed, or the `amigadev/crosstools:m68k-amigaos`
Docker image to write the firmware archive.

```sh
python3 util/stage_aminet_release.py vX.Y.Z \
    --uploader "$AMINET_EMAIL" \
    --firmware-highlights firmware-highlights.txt \
    --drivers-highlights drivers-highlights.txt \
    --output release/aminet
```

Set `AMINET_EMAIL` to the maintainer's Aminet contact address. From the final
release notes, prepare a plain ASCII highlights file for each package, with
one concrete change per line and no bullet markers. Each file must have at
least one highlight. Each readme starts with an overview of what the
package does, followed by `What's new in X.Y.Z` and installation
instructions. The script writes printable ASCII with LF line endings and
at most 78 characters per line.

The output directory must be new. The script checks the drivers' SDK pin
against the firmware tag and stages four files:

| Archive | Aminet readme | Contents |
|---|---|---|
| `zz9000-firmware.lha` | `zz9000-firmware.readme` | One drawer per board variant under `zz9000-firmware/`, each with `BOOT.bin`, `ZZ9000.CFG` and its `ZZ9K/` modules. |
| `zz9000-drivers.lha` | `zz9000-drivers.readme` | The GitHub installer LHA, unchanged except for its filename. |

The firmware LhA contains no nested ZIPs. Staging copies each variant's
payload files unchanged and rejects ZIPs containing MiniGL files.

Use the [stack release checklist](https://github.com/BlitterStudio/zz9000-drivers/blob/master/RELEASING.md#submit-to-aminet)
to verify and submit both pairs.

## Rebuild the FSBL

The committed `bootimage_work/FSBL_exec.elf` is the default FSBL input for
`build_bootimage.sh`. Rebuild it only after a Vivado build when the PS
configuration has changed:

```bash
util/refresh_ps7_init.sh
./build_fsbl.sh
```

The FSBL ELF is written to
`ZZ9000_proto.sdk/ZZ9000FSBL/build/ZZ9000FSBL.elf`. `./build_fsbl.sh --install`
copies it to `bootimage_work/FSBL_exec.elf`. A stale FSBL can program PS
registers for a different bitstream configuration, and a broken one stops
the card from booting. Follow
[ZZ9000_proto.sdk/ZZ9000FSBL/README.md](ZZ9000_proto.sdk/ZZ9000FSBL/README.md)
to compare, test and install a rebuilt FSBL.

## Targeted checks

Run the host checks for the area you changed before building the BOOT image.

| Change area | Command |
|---|---|
| USB proxy | `make -C test/usb test` |
| RTG | `make -C test/rtg test` |
| Video firmware | `make -C test/video test` |
| JPEG, PNG, or WebP decoder | `make -C test/image test` |
| FLAC decoder | `make -C test/flac test` |
| Ogg Vorbis decoder | `make -C test/vorbis test` |
| ARM app runtime | `make -C test/zzapp test` (needs the AAR checkout, see above) |
| MiniGL module and app GL glue | `make -C test/minigl_module test MINIGL_LIB_DIR=<amiberry-minigl-library checkout>` (also needs the AAR checkout) |
| AAR display-list fixture | `make -C test/minigl_module test-display-lists MINIGL_LIB_DIR=<amiberry-minigl-library checkout>` (also needs the AAR checkout) |
| AAR pixel transfer fixture | `make -C test/minigl_module test-pixels MINIGL_LIB_DIR=<amiberry-minigl-library checkout>` (also needs the AAR checkout) |

The WebP CI job and the AmiSSL toolchain image use Ubuntu's Azure mirror
for 24.04 packages. They keep the standard Ubuntu suites and signing key.

The image, FLAC, and Vorbis suites also provide a `sanitize` target:

```bash
make -C test/image sanitize
make -C test/flac sanitize
make -C test/vorbis sanitize
```

For USB proxy ISO protocol changes, also check the matching driver checkout:

```bash
python3 ../zz9000-drivers/tools/check-usb-proxy-contract.py "$PWD"
```

Keep firmware and driver constants synchronized. Physical Poseidon
qualification remains separate from the host checks; record it in
`zz9000-drivers/docs/usb-qualification-matrix.md`.

For FPGA changes, run the relevant simulation on the Vivado host. The
formatter simulation accepts the working tree or the committed baseline; the
overlay scaling simulation covers the PIP line fetcher and scaler; the
receive-window read-ahead bench runs in xsim:

```bash
test/video/run_formatter_sim.sh current
test/video/run_formatter_sim.sh master
test/video/run_overlay_scale_sim.sh
test/rxpf/run.sh
python3 test/video/run_videocap_phase_sim.py
python3 test/video/run_variant_elaboration.py
```

The formatter, overlay scaling and source-sync simulations also instantiate
`test/video/overlay_floor_check.v`. It compares the registered overlay floors
of the [stencil-only stage](#rasterix-stencil) with the combinational
expression on every cycle and fails the run on any difference;
without the stage it checks the combinational wires. To run the three
simulations with the stage, copy the tree and put this line first in the
copy's `video_formatter.v`:

```verilog
`define VIDEO_FORMATTER_OVERLAY_FLOOR_STAGE
```

The Zorro III bus bench runs in Verilator and the workflow runs it. It checks
read-after-write ordering through the AXI port, that DTACK never leads the
read data, the two Zorro III memory write paths, and the bus probe of a
`ZORRO_BUS_PROBE` build:

```bash
bash test/zorro_order/run_verilator.sh
```

The video formatter's colour modes, including the RGB 4-4-4-4 scan-out mode,
also run in Verilator and the workflow runs them. The run uses the xsim
testbench with test-only models of the XPM macros and skips the overlay
phases, which only the xsim run covers:

```bash
bash test/video/run_formatter_verilator_sim.sh
```

The native capture sampler's recovery gate and two-field line-class hysteresis
run in Verilator on the xsim recovery testbench, and the workflow runs them:

```bash
bash test/video/run_videocap_recovery_verilator.sh
```

## Tool lookup and CI

`build_bootimage.sh` locates bootgen in this order: `BOOTGEN`, `bootgen` on
`PATH`, `bootgen/bootgen`, `bootgen/build/bin/bootgen`, then
`/Users/midwan/Gitlab/bootgen/bootgen`. Build bootgen from
<https://github.com/Xilinx/bootgen> if none of those locations contains it.

GitHub Actions builds `ZZ9000OS.elf` and packages release assets from the
committed bitstreams. It does not run Vivado. Tagged builds require every
listed variant bitstream; branch and pull-request builds package the variants
that are present.

## Additional host checks

The workflow also runs these host suites. Run the suites that cover the code
you changed.

| Area | Command |
|---|---|
| Video codecs | `make -C test/video_codec test` |
| Media sessions | `make -C test/media test` |
| Palette shadow state | `make -C test/palette test` |
| SDK service catalog and mailbox handlers (discovery, palette query, retired video-session opcodes) | `make -C test/sdk_service test` |
| Output gamma LUT | `make -C test/gamma test` |
| Audio capture, fabric and voice engine | `make -C test/audio test` |
| `ZZ9000.CFG` parser and loader | `make -C test/config test` |
| Dual-core scheduler | `make -C test/scheduler test` |
| Surface allocator | `make -C test/allocator test` |
| Zorro II aperture layout | `make -C test/aperture test` |
| Firmware-file push (including the CRC check), restore and guarded reboot | `make -C test/fwupdate test` (needs the zlib development headers) |
| SD activity LED | `make -C test/sd_activity_led test` |
| Ethernet IRQ re-raise throttle | `make -C test/eth_irq_throttle test` |
| Amiga reset detection from the Zorro state | `make -C test/zorro_reset test` |
| SD boot metadata | `make -C test/sd_boot test` |
| AAR block stores and FAT extent maps, over the firmware's FatFs and a RAM disk | `make -C test/block_store test` (builds for i386: needs `gcc-multilib` on x86-64) |

`make -C test/rtg bench` runs the RTG comparative micro-benchmarks; the
workflow does not run it. See [test/rtg/README.md](test/rtg/README.md).

Hardware validation remains necessary before treating bus-timing or performance
changes as proven.

## Publish a release

Set `REVISION_MAJOR`, `REVISION_MINOR`, and `REVISION_PATCH` in
`ZZ9000_proto.sdk/ZZ9000OS/src/main.c` to the release version first. The card
reports these numbers, and ZZTop compares them with the latest release tag
when it checks for updates. Tag builds run `util/check_release_version.sh`,
which fails when the tag (ignoring any `-rc1` style suffix) and the
`REVISION_*` values differ.

Once the firmware and all release bitstreams are committed and the matching
drivers installer has passed CI, push the approved annotated `v*` tag.
GitHub Actions builds both firmware configurations, packages every required
variant, and attaches the ZIPs to a GitHub release. Tags with a suffix, such
as `vX.Y.Z-rc1`, publish as prereleases with generated notes. Stable tags
create drafts whose notes hold only a compare link to the previous stable
release. ZZTop 3.2 and older read the latest release through the GitHub API
and stop with "Release information is too large" when that object reaches
64 KiB, so keep the stable page to the hand-written notes and that link.
Keep the stable firmware draft unpublished until the qualified matching
drivers installer is public. See the [paired release procedure](https://github.com/BlitterStudio/zz9000-drivers/blob/master/RELEASING.md).

Firmware release ZIPs include the MPEG-2, WebM and WebP modules. The two
Zorro III archives carry the RasterIX firmware and bitstreams. The [MiniGL
distribution notes](docs/minigl-module.md#build-and-distribution) cover the
separate module and library.

```bash
sh util/check_release_version.sh vX.Y.Z
git tag -a vX.Y.Z -m "Firmware X.Y.Z"
git push origin vX.Y.Z
```

ZZTop downloads `zz9000-firmware-<tag>-<variant>.zip` from the latest
published stable release and installs the `BOOT.bin` inside it. Keep the
asset names and archive layout stable so older ZZTop versions can still
find the correct image.

Use `ZZ9000.CFG` to select PAL or native-video defaults. Do not publish a
separate `ns-pal` firmware flavor.
