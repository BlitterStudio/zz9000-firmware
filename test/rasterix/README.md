# RasterIX Verilator performance harness

Run from Git Bash on the Windows workstation:

```bash
test/rasterix/run.sh
```

The script runs Ubuntu 24.04 in Docker, installs its packaged compiler, CMake and
Verilator, and prints their actual versions. The observed container versions are
GCC 13.3.0, CMake 3.28.3, and Verilator 5.020 (Debian package `5.020-1`). A named
Docker volume (`zz9000-rasterix-harness-cache`) retains only the disposable clone
and compiled model between runs; the worktree remains mounted read-only. The script
clones RasterIX at `9269a01c9bd4c3342bfa70ef8e3cdd751c15c6d0` with submodules, and
compares the vendored `rtl/rasterix/{RasterIX,Float,3rdParty}` dependency closure
byte for byte against that checkout, except for the files named in
[`rtl/rasterix/PATCHES.md`](../../rtl/rasterix/PATCHES.md). It substitutes the
vendored closure into the container build. The rest of the upstream tree
supplies the Verilator top, display support and C++17 GL frontend. A temporary
copy of `rtl/top/Verilator/top.v` applies the historical ZZ9000 IF baseline:
`RasterIX_IF`, 640x480, 16,384-pixel internal RGB555/Z16 bands, RGB565
scanout, stencil disabled, bilinear filtering, 256-pixel maximum textures,
25-bit fixed-point interpolation, and either one or two TMUs. No vendored
RTL is modified.
For the fixed-point walker itself, `sh test/rasterix_walk/run.sh --quick`
compares accepted pixels and attributes against the original walker under
back-pressure. Set `XRES_MODE=1` to exercise raw descriptors that reach
outside the framebuffer width.

For regression triage only, `RASTERIX_PROFILE=upstream-verilator` selects
upstream's unpatched Verilator top and matching historical library settings.
`RASTERIX_REVISION=<commit>` with an upstream profile checks out an older
revision without applying the vendored RTL or frontend patch. The `zz9000`
profile and the `verify` backend require the pinned revision.
The historical IF-read bisect found `5b4c171` good and `73c309a` bad. The
crossbar's widened, explicitly wrapped `portSelect` was one relevant change; the
same commit also makes `RasterIX_IF` route colour, depth and stencil through
three framebuffer streams, implements depth/stencil `cmdRead` in
`RasterIXCoreIF`, and changes the library renderer's intermediate upload/load
framebuffer behaviour. It is therefore not a crossbar-only attribution.
`RASTERIX_BACKEND` selects the workload. `gl` (default) runs the benchmark
scenes through upstream's C++ OpenGL frontend. `clear` requests a black clear
at the profile's normal dimensions. For a separate bounded smoke that builds
and runs both TMU configurations, use:

```bash
RASTERIX_BACKEND=smoke test/rasterix/run.sh
```

The smoke clears color and depth in a 128x128 target that fits in one IF band.
It requires a complete framebuffer stream with every RGB pixel red and writes
`results-smoke-tmu*.json` without PNG frames. The pinned top emits one RGB565
pixel per framebuffer beat; older tops may emit two. The firmware's own
command encoder (`rix_cmd.c`, `rix_setup.c`) is not driven here. This model is
the `RasterIX_IF` band renderer, which the card no longer uses
(`rtl/zz9k_rix/zz9k_rasterix.v` instantiates `RasterIX_EF`, and the band
binning sources `rix_bin.c`/`rix_bin.h` were removed in 998433dc). The encoder
is checked against the pinned upstream sources by `make -C test/minigl
differential`, and its EF command streams are replayed on the wrapper by
`test/rix_xsim`.

The pinned one-TMU `gl` run previously stopped in `mipmapped_floor` at the
200,000-cycle command limit. A focused replay showed that the model had accepted
a word only 23 cycles before the limit. The command timeout now counts cycles
without accepting a word; this failure was separate from the historical
IF-read stall. The one-band smoke does not qualify the full scene benchmark.

The pinned frontend originally divided 480 rows evenly into 19 bands of 25
rows and omitted the last five rows. The harness patches the frontend in its
disposable clone to dispatch exact full-width row ranges. Each band has a
separate color and depth address, and the final swap reads the full frame.
At 640x480, a band holds at most 25 complete rows, so the renderer uses 19
bands of 25 rows and one band of five rows.

For a full-size correctness check without running the benchmark scenes:

```bash
RASTERIX_BACKEND=verify test/rasterix/run.sh
```

This checks every RGB pixel of a solid red frame, overlapping depth-tested
quads that cross the band boundaries, and a scissored clear that reloads
the earlier red frame. The checks include the five-row partial band and
write `results-verify-tmu*.json` only if all expected pixels match.

Results and PNG frames are written to `test/rasterix/out/` by default (pass a
different directory as the sole argument). Each `results-tmu*.json` contains
Verilator clock cycles, fps calculated at exactly 100 MHz, command-stream bytes,
x86 container frontend/display-list time, the calculated band count, average
cycles per band, and an RGB-frame FNV-1a-64 hash. The script prints the same
per-scene, per-TMU table. PNGs use those exact hashed RGB bytes.

The benchmark checks checker colors across the fill frame. For `particles_hud`,
it checks a seeded sprite's blended center and clear corner, plus both HUD quads.

## Workload model

All scenes use RasterIX's own C++ OpenGL frontend and Verilator bus connector
protocol; they do not feed private triangle descriptors.

| Scene | Workload |
| --- | --- |
| `fill` | One full-screen bilinear-textured quad, the fill-rate ceiling. |
| `quake_world` | 2,048 deterministic depth-tested textured triangles. Their isosceles screen-space bases/heights are uniformly 16..40 pixels, giving approximately 384 covered pixels each before clipping, or approximately 2.56x 640x480 screen coverage. This is the explicit [INFERENCE] GLQuake `timedemo demo1` world-pass model: a few thousand mostly small BSP triangles plus lightmaps. One TMU renders base then a `GL_EQUAL`/`GL_DST_COLOR,GL_ZERO` lightmap pass; two TMUs use one modulate pass. |
| `particles_hud` | 256 alpha-blended 6..23-pixel sprite quads plus two alpha HUD quads. |
| `mipmapped_floor` | A perspective 32x32 grid (2,048 triangles) with repeating trilinear-mipmapped texture coordinates. |

`band_count` is the number of row bands the dispatcher uses.
`average_cycles_per_band` divides elapsed frame cycles by that count; it does
not isolate time spent processing a band or switching bands.

## Model boundary

This is a cycle model of the pinned IF RTL and C++17 GL frontend.
`frontend_ms_x86` covers GL submission, vertex transformation and display-list
dispatch in the x86 container; it excludes time spent clocking Verilator.
The model uses in-simulation AXI RAM. It excludes
real DDR arbitration/contention, ARM cache maintenance, the Zynq HP-port AXI
latency, Zorro DMA/control-ring delivery, ZZ9000 scanout/capture/audio traffic,
or post-route timing.
