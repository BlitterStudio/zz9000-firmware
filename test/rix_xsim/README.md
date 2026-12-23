# RasterIX XSim scenes

`rix_xsim_gen.c` emits RasterIX EF command streams for
`tb_zz9k_rasterix.sv` and `run_xsim.bat`, and renders an analytic reference
frame per scene with the exact `Rasterizer.v` edge rules. `run_scenes.sh`
builds the generator in a `gcc:13` container, replays the scenes and gates
each replay on a full-image `compare_frames.py` comparison.

`run_scenes.sh [OUT] [LATENCY] [all|stream|fifo]` (defaults: `out/scenes`,
2, `all`) runs this matrix and fails on any mismatch:

1. Every scene inline over MMIO, then through FSC DDR memory fetch; each
   memory-fetch frame must equal its inline frame. `ef-stress` also runs with
   a parser command split between memory-fetch envelopes.
2. `ef-lm`, `ef-mask`, `ef-blendbe` and `ef-logicbe` with
   `COLOR_BYTE_SWAP=1`; each frame must equal its swap-off frame.
3. `ef-lm-tmu2` with `RASTERIX_TMU_COUNT=2`, inline and through memory fetch.
4. Every scene with `SHARED=1` and with `DMA_BURST=1`, and `ef-stress` with
   `SHARED=1` and four randomized seeds.
5. Every scene through the real FIFO command path with the `mmio`, `pl330`
   and `memfetch` transports, the `pl330-early` check per scene, and the
   `irq` check on `ef-s4`.

`stream` runs only steps 1 to 4. `fifo` (or `run_fifo_path.sh [OUT]
[LATENCY]`) runs only step 5.

`DISABLE_DURING_WORK=1 run_xsim.bat ROOT OUT ef-s1 2 ef` disables CSR
command intake only after the renderer is active. The run requires
STATUS.BUSY to stay asserted and STATUS.IDLE to stay clear until the
outstanding work drains. It is the regression for treating ENABLE as a drain
indication.

| Scene | Workload | TMU0 state |
| --- | --- | --- |
| `ef-s1` | Full color/depth clear | Enabled with an 8x8 white texture so the renderer configuration is consistent with draw scenes. |
| `ef-probe` | Asymmetric direct-DDR probe: right triangles in opposing corners and a one-pixel vertical line. | Enabled with the 8x8 white texture; texenv uses primary colour. |
| `ef-s2` | Flat-shaded green triangle | Enabled with the 8x8 white texture; texenv replaces with primary colour. |
| `ef-s3` | Textured triangle | Enabled with deterministic 8x8 white texture. |
| `ef-s4` | 48-triangle radial stress scene | Enabled with deterministic 8x8 white texture. |
| `ef-lm` | Two-pass lightmap: white textured base, then `ZERO,SRC_COLOR` with the uniform `0x8410` lightmap page | 8x8 white page, then the 8x8 lightmap page. |
| `ef-stress` | Read-channel stress: 40 large overlapping triangles in shuffled depth order (`LESS`, depth writes), then six disjoint `ZERO,SRC_COLOR` lightmap triangles with the depth test still on | 256x256 RGB565 texture of uniform 64x64 blocks (zero/full channels, UVs 4 texels inside each block) so the texture cache keeps missing; then the 8x8 lightmap page. |
| `ef-texenv` | TexEnv operand timing: one triangle with `MODULATE` (gradient texel x interpolated primary colour) under a second `INTERPOLATE` triangle using the constant env colour. | 64x64 RGB565 per-texel gradient page; reference frame is the committed RTL-derived baseline `refs/ef-texenv_ref.ppm.gz` (perspective texture-coordinate interpolation is not bit-exactly reproducible in C). |
| `ef-mask` | Directed partial colour masks: a G-only and a B-only colour mask over the byte-asymmetric red clear. The fragment pipeline keeps red and the other component from the destination and the pixel is written whole (strobes `11`); with the byte swap on it also covers the read unswap. Every scene fails if any write has the byte-granular strobes `01` or `10`. | Enabled with the 8x8 white texture; texenv uses primary colour. |
| `ef-blendbe` | Directed non-symmetric blend destination: flat `0x8410` base pass, then the `ZERO,SRC_COLOR` lightmap multiply against it; the regression for the read unswap (`color_axi_rdata`). | 8x8 white page for the base pass, then the 8x8 lightmap page. |
| `ef-logicbe` | Directed fragment logic op: flat `0x8410` base pass, then an XOR logic op (feature bit `RIX_FEATURE_LOGIC`, op 10) against it; also depends on the read unswap. | 8x8 white texture; texenv uses primary colour. |
| `ef-band` | The `ef-probe` and `ef-s4` geometry over two flat triangles that cover the target right of x = 16, sent the way the firmware sends a target above 0xfffff pixels: three 640x160 bands, each with its own resolution, colour and depth addresses and `MEMSET`, and every triangle moved into the bands it reaches by `rix_band_triangle()`. The frame must equal the analytic reference of the whole-target triangles. | Enabled with the 8x8 white texture; texenv uses primary colour. |
| `ef-lm-tmu2` | `ef-lm` for a two-TMU build (`RASTERIX_TMU_COUNT=2`): both passes enable TMU0 and TMU1 and send two-TMU triangles | Base pass: the 8x8 white page on TMU0 and TMU1; lightmap pass: the 8x8 lightmap page on both. |

Each scene sets the 640×480 RGB565 color target and Z16 depth target, then
performs a single full-target color/depth `MEMSET` and renders directly to
DDR.  `ef-band` instead sets a 640x160 target and `MEMSET` per band at the
band's address offset.  No scene emits IF bands, Y offsets, `READ`, or
`COMMIT`.
The testbench submits each DSE packet through the FIFO TX stream model; the
`DMA_BURST` plusarg uses the same committed packet boundaries as a PL330
producer.

TMU0 MUST remain enabled for every scene that reaches the pixel pipeline.
`TextureMappingUnit.v` always sends and joins the texture-read handshake
before final colour selection, while `RasterIXRenderCore.v` enables the
external `TextureReader` (`textureCacheEnableTmu0`) only when TMU0 and a
texture source are configured. A MiniGL state mapper therefore must provide a
valid texture state/page and keep a texture texenv source even for
flat-primary-colour rendering.

The default DDR model accepts one render read or write transaction at a time.
It deasserts read-address readiness every fifth cycle, write-address
readiness every sixth, and write-data readiness every fourth; each read beat
has the selected `LATENCY` idle cycles before becoming valid.  Cycle reports
are at the 100 MHz renderer clock, so `LATENCY=2` is the nominal model and a
larger latency is a shared-DDR sensitivity bound, not a board bandwidth
measurement.

`SHARED=1` replaces the read model with the PS HP-port shape: up to 27
accepted read addresses queue in front of one response stream that never
interleaves bursts, so a crossbar port that refuses a beat blocks every
response behind it.  `RAND_SEED=n` (nonzero) adds 0..`RAND_LATENCY` (default
16) extra cycles before every beat and serves next the oldest queued request
with the ID of a randomly chosen one, reordering responses across IDs as AXI
allows.  EF command-list reads share the renderer's main AXI master; the
testbench ties only the unused legacy command-read test port idle and fails on
any unknown renderer AXI handshake.
When the renderer is busy and no memory or command handshake happens for
`DEADLOCK_LIMIT` cycles (default 200000; 0 disables), the run
prints the presented read beat's owning crossbar port, the queued responses,
the last 48 accepted read addresses and the per-port and fragment-pipeline
handshakes, then fails; the same dump accompanies a completion timeout.
`TRACE_AXI=1` adds a 250000-cycle counter heartbeat and `TRACE_AXI=2` prints
every accepted read address. All of these are `run_xsim.bat` environment
variables. The others are `RASTERIX_TMU_COUNT` (1 or 2, default 1),
`RASTERIX_STENCIL`, `COLOR_BYTE_SWAP`, `MEMFETCH` (`1` or `split`),
`POLL_LIMIT` (default 2000000) and `TRACE_PIPE` (default 0).

## DDR memory-fetch transport

For every scene the generator writes:

- `<scene>_memfetch.hex`: only two-word `MEM -> ST1` FSC envelopes;
- `<scene>_memfetch.ddr`: parser words at 64-byte-aligned DDR addresses,
  grouped into command-boundary chunks no larger than 1024 bytes and padded
  with parser NOPs to 64 bytes;
- `<scene>_memfetch.fifo`: the same envelopes as real FIFO packets, each with
  two `TDFD` words and `TLF=8`.

The intentionally short test chunks force multiple envelopes in `ef-s4` and
`ef-stress`; production may use 16 KiB chunks.  The testbench requires every
command-read AR to be a 64-byte-aligned, eight-beat, 64-bit INCR burst on
crossbar port 0.  It also requires at least one such read and reports the
number of command-read bursts.

`ef-stress_memfetch-split.*` instead uses consecutive 64-byte chunks without
inserting NOPs at command boundaries.  At least one envelope boundary is
inside a parser command, or generation fails.  This proves the parser retains
its command/argument counter across FSC `TLAST`; the split stream must render
the same frame bit for bit.

Run one boundary-aware replay with
`MEMFETCH=1 run_xsim.bat ROOT OUT SCENE 2`; use `MEMFETCH=split` for the
directed `ef-stress` split-command variant.

### Memory-fetch results (`LATENCY=2`, 2026-11-12)

All stream-level memory-fetch frames were byte-identical to their inline
MMIO frames:

| Scene | Inline words | Envelopes | Inline cycles | Memfetch cycles |
| --- | ---: | ---: | ---: | ---: |
| `ef-s1` | 23 | 1 | 307,294 | 307,339 |
| `ef-s2` | 63 | 1 | 330,238 | 330,315 |
| `ef-s3` | 63 | 1 | 330,238 | 330,315 |
| `ef-s4` | 1,943 | 9 | 380,566 | 382,868 |
| `ef-probe` | 143 | 1 | 313,251 | 313,407 |
| `ef-lm` | 109 | 1 | 356,190 | 356,303 |
| `ef-lm-tmu2` | 139 | 1 | 356,975 | 357,135 |
| `ef-stress` | 1,934 | 8 | 1,479,876 | 1,482,455 |
| `ef-texenv` | 110 | 1 | 423,897 | 424,035 |
| `ef-mask` | 107 | 1 | 338,530 | 338,635 |
| `ef-blendbe` | 113 | 1 | 356,194 | 356,335 |
| `ef-logicbe` | 109 | 1 | 356,114 | 356,215 |

This direct 100 MHz stream model intentionally has no 25 MHz GP1 command
cost, so memory reads add a small overhead.  The real-FIFO comparison below
measures the command-transport gain.  The 121-envelope split-command
`ef-stress` run completed in 1,483,419 cycles and was also byte-identical.

The real `axi_fifo_mm_s`/GP1 path gives the transport comparison.  For
`ef-stress`, inline MMIO used 4 FIFO packets and 1,940 FIFO words, while
memory-fetch used 8 packets and 16 FIFO words.  The byte-identical frames took
1,511,750 and 1,483,378 renderer cycles respectively: memory-fetch saved
28,372 cycles (1.88%, or 0.284 ms at 100 MHz).  The latter issued 122
eight-beat DDR command-read bursts.  This is a simulation estimate, not a
hardware frame-rate measurement.

## Coalescing cycle matrix (LATENCY=2, 2026-11-01)

Cycles to completion with the framebuffer coalescer bypassed vs enabled. Each
OFF/ON pair below was run from the same tree; every compared frame was
bit-exact (maximum channel delta 0 and coverage mismatches 0).

### Stream-level transports

| Scene | MMIO off | MMIO on | saving | SHARED off | SHARED on | saving | DMA off | DMA on | saving |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `ef-s1` | 384,082 | 307,282 | 20.0% | 384,082 | 307,282 | 20.0% | 384,082 | 307,282 | 20.0% |
| `ef-s2` | 412,053 | 330,230 | 19.9% | 412,057 | 330,230 | 19.9% | 412,053 | 330,230 | 19.9% |
| `ef-s3` | 412,053 | 330,230 | 19.9% | 412,057 | 330,230 | 19.9% | 412,053 | 330,230 | 19.9% |
| `ef-s4` | 465,121 | 380,558 | 18.2% | 465,121 | 380,558 | 18.2% | 465,121 | 380,558 | 18.2% |
| `ef-probe` | 390,347 | 313,239 | 19.8% | 390,348 | 313,239 | 19.8% | 390,347 | 313,239 | 19.8% |
| `ef-lm` | 446,882 | 356,177 | 20.3% | 445,495 | 355,801 | 20.1% | 446,882 | 356,177 | 20.3% |
| `ef-stress` | 2,130,632 | 1,479,957 | 30.5% | 2,089,551 | 1,479,241 | 29.2% | 2,130,632 | 1,479,957 | 30.5% |
| `ef-texenv` | 526,104 | 423,854 | 19.4% | 526,121 | 423,896 | 19.4% | 526,104 | 423,854 | 19.4% |

`DMA_BURST=1` labels the same committed packet boundaries as a PL330
producer. The FIFO path below exercises the actual GP1 command ingress.

### Real FIFO command path

| Scene | FIFO MMIO off | on | saving | FIFO PL330 off | on | saving | FIFO burst16 off | on | saving |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `ef-s1` | 386,570 | 309,798 | 19.9% | 386,090 | 309,318 | 19.9% | 386,014 | 309,242 | 19.9% |
| `ef-s2` | 417,718 | 335,914 | 19.6% | 416,278 | 334,474 | 19.7% | 416,050 | 334,246 | 19.7% |
| `ef-s3` | 417,718 | 335,914 | 19.6% | 416,278 | 334,474 | 19.7% | 416,050 | 334,246 | 19.7% |
| `ef-s4` | 537,142 | 458,794 | 14.6% | 497,486 | 419,138 | 15.7% | 491,278 | 412,826 | 16.0% |
| `ef-probe` | 402,426 | 325,314 | 19.2% | 399,066 | 321,954 | 19.3% | 398,538 | 321,426 | 19.3% |
| `ef-lm` | 456,214 | 365,570 | 19.9% | 453,670 | 363,026 | 20.0% | 453,270 | 362,626 | 20.0% |
| `ef-stress` | 2,150,930 | 1,500,262 | 30.3% | 2,145,162 | 1,494,430 | 30.3% | 2,144,210 | 1,493,542 | 30.3% |
| `ef-texenv` | 535,582 | 433,310 | 19.1% | 533,014 | 430,742 | 19.2% | 532,610 | 430,338 | 19.2% |

These cycle counts predate the AXI4 TDFD data window; the FIFO PL330 and
burst16 columns used the AXI4-Lite `TDFD` (single-beat and 16-beat FIXED
stores).  The FIFO-path run also verified that each `pl330-early` submission
was rejected with `ISR.TSE` before any command word streamed.

### Randomized shared DDR (`ef-stress`)

| RAND_SEED | off | on | saving |
| ---: | ---: | ---: | ---: |
| 1 | 3,954,498 | 3,477,340 | 12.1% |
| 2 | 3,951,871 | 3,474,542 | 12.1% |
| 3 | 3,953,652 | 3,472,748 | 12.2% |
| 4 | 3,948,588 | 3,474,373 | 12.0% |

## Real FIFO command path

The stream-level harness feeds the RasterIX command stream directly.  With
`FIFO_PATH` defined, the testbench instead drives the real EF command ingress
from an AXI3 GP1 master: `ps7_0_axi_periph` (crossbar with AXI4-Lite
converters, and the clock converters to the 100 MHz RasterIX clock on
M07/M08/M09) and `gpu_cmd_fifo` (`axi_fifo_mm_s` with the AXI4 data
interface), whose TX stream feeds the wrapper.  GP1 runs at 25 MHz.
`fifo_path/fifo_path.tcl` builds that block design from `zz9000_project.tcl
--rasterix --rasterix-variant ef`, copying both cells from the real
`zz9000_ps` design; it fails unless the copied interconnect matches the real
one cell for cell and configuration for configuration, M08 feeds the FIFO's
AXI4-Lite `S_AXI` and M09 its AXI4 `S_AXI_FULL` at `0x83c80000`.  CSR accesses
go through M07 at the real `0x83c60000` window, FIFO register accesses
through M08 at `0x83c70000`, and every `TDFD` word through M09 at
`0x83c80000`.

The generator writes `<scene>.fifo`: the exact inline FIFO packets
`rix_drv.c` commits for the scene (`P <words> <dma-first> <dma-words>` plus
the TDFD words), including which payload the firmware hands to its PL330
callback.  It also writes `<scene>_memfetch.fifo`, containing one two-word
packet per DDR list.
The testbench waits for `TDFV`, stages each packet, commits it with `TLF`,
and fails if `ISR` then reports `TSE` or `TPOE`; it also checks every
accepted stream beat and its `TLAST` against the committed packets and that
every committed word streamed.  A monitor on the FIFO's `S_AXI_FULL` fails on
any write that does not start at `0x83c80000` as an INCR burst of 4-byte
beats, and reports the accepted bursts by length.  `FIFO_TRANSPORT` selects
how the payload reaches `TDFD`:

| Transport | GP1 traffic |
| --- | --- |
| `mmio` | One single-beat INCR store to `0x83c80000` per word, each waiting for its response (strongly ordered CPU stores). |
| `pl330` | The firmware's PL330 program: header words as CPU stores, then the payload as 16-beat INCR bursts of 4-byte beats (shorter tail), each from `0x83c80000`, posted back to back, then the DMAWMB wait before `TLF`. |
| `memfetch` | One two-word packet per DDR list: `0xb0000000 \| bytes`, address, then `TLF=8`.  The parser payload never crosses GP1. |
| `pl330-early` | The completion race: `TLF` written after the header words, before the DMA payload.  The run passes only if `ISR.TSE` is set and nothing streamed, the failure mode observed on hardware. |
| `irq` | Directed `gpu_cmd_fifo` interrupt check over the mmio transport (`FIFO_IRQ=1`, run as `run_fifo_scene ef-s4 irq`): enables the engine (CSR `0x0008`), then stages a 3520-word DSE packet of `OP_NOP_STREAM` words. The parser consumes each NOP in ~2 cycles, so the TX FIFO occupancy crosses the 1024-word programmable-empty threshold both ways quickly without framebuffer traffic.  Passes only if the interrupt line stays low with `IER=0` while `ISR.TFPE` is set, rises with `IER.TFPE` when the FIFO drains back to the threshold, and clears on the `ISR.TFPE` W1C. |

`run_scenes.sh` (or `run_fifo_path.sh`) builds the design once with
`fifo_path\run_fifo_path.bat build ROOT WORK` (Vivado 2018.3 batch, about
two minutes) into `OUT/fifo_path_work`, then runs `run_fifo_path.bat run
WORK OUT SCENE LATENCY TRANSPORT` for every scene and transport.  Frames land
in `OUT/<scene>_fifo-<transport>.ppm`; each must pass `compare_frames.py`
against the analytic reference and equal the `fifo-mmio` frame (and, in the
full matrix, the stream-level MMIO frame) byte for byte.

## Captured MiniGL scenes

Build real wire-v9 captures with `make -C test/minigl_v9 rix_v9_capture`, then
run `test/minigl_v9/rix_v9_capture OUT [SCENE...]`. It emits `blended_quad`,
`gears`, `textured_lightmap`, `plain_textured`, `secondary_light`,
`secondary_light_single`, `secondary_less`, `glquake_like`, `wrap_mirror`, `wrap_border`,
`lod_levels`, `mip_levels`, `combine_ext`, `texel_la`, `trilinear`, `trilinear_base`,
`cube_faces`, `flat_shading`, `replace_rgb_alpha`, `replace_rgb_border`, `blend_equation`,
`color_mask`, `wide_repeat`, `wide_texture` and `filter_split` directories (only the named ones
when scene names follow the output directory) containing `commands.hex`,
`ddr.hex`, and `cpu.ppm`; replay each directory with
`run_xsim.bat ROOT OUT SCENE LATENCY`.

`cube_faces` uploads six 8x8 faces with distinct gradients, draws a quad
looking straight at each, a perspective quad whose directions stay inside
+Z (w from 1 to 2.5), and one triangle whose vertices lie on +X, +Y and +Z.
The filter is nearest. The six straight-on quads match the CPU frame
exactly. The perspective quad and the face-crossing triangle differ only in
pixels that sit on a texel edge, where RasterIX's fixed-point interpolation
picks the neighbouring texel: in the last replay (latency 2) 134 of 307200
pixels (0.044%) were beyond one RGB565 LSB, 47 in the perspective quad and
87 on the triangle, each within 0.003 texel of a texel edge. The comparison
limit of one LSB still reports a failure for those pixels.

`flat_shading` draws a triangle strip, a fan and a two-triangle list under
`GL_FLAT` with a different colour at every vertex. Each triangle has the
colour of its last vertex, so the replay has no gradient anywhere. At latency
2 the frame matches `cpu.ppm` bit for bit. The scene is the regression for
flat colour: when RasterIX interpolated the vertex colours, 33.7% of the
pixels were beyond one LSB, up to 31, 63 and 31 steps in R5, G6 and B5.

`replace_rgb_alpha` blends two quads over a background with `GL_REPLACE`: the
left quad has an RGB texture and a fragment alpha of 0.5, the right an RGBA
texture (alpha `0x88`) and a fragment alpha of 0.25. The CPU keeps the
fragment alpha for the RGB texture and takes the texture's alpha for the RGBA
one. The replay is within one LSB of `cpu.ppm` everywhere (green is one step
off in every pixel of the RGBA quad, the usual RGB565 blend rounding), so the
comparison's mean limit still reports a failure. The scene is the regression
for an RGB quad that drew opaque, which put 32% of the pixels beyond one LSB,
red by up to 9 steps. `replace_rgb_border` is the RGB texture of
`wrap_border` with clamp to border on both axes, `GL_REPLACE`, blending and a
fragment alpha of 0.5. The replay is within one LSB everywhere, with green
one step off on 75% of the pixels.

`plain_textured` is one unit-0 texture draw. `textured_lightmap` is the
two-pass lightmap mapping (unit 0, then `GL_EQUAL` with `DST_COLOR,ZERO`).
Both use uniform non-white texels: RasterIX's fixed-point texture
interpolation differs from the float CPU reference by up to 0.083 texel, so
patterned nearest-filtered texels flip only in pixels whose centres lie that
close to a texel edge.  Uniform texels measure fetch, blend and coverage
without that edge band.  RasterIX stores textures as RGB565, so modulated
results can differ from the RGBA8888 CPU reference by one LSB.

`secondary_light` is lighting with `GL_SEPARATE_SPECULAR_COLOR` and the depth
test on (`LEQUAL`, writes): a smooth quad, a flat quad in front of its right
side, and a smooth quad under a `MODULATE` texture. Every corner has its own
normal, so the primary and the secondary colour both vary. The texel is one
value that RGB565 stores exactly. RasterIX draws each quad in two passes,
alternating per triangle, the quad and then its secondary colour with
`ONE, ONE` and `GL_EQUAL`. `LESS` with depth writes runs the passes the
other way round, which `secondary_less` covers. The CPU adds the colour once
and rounds once. The capture
asserts three RasterIX draws and no CPU draw. The first pass reaches RGB565
before the second adds to it, so the frames are not bit-exact.
On the 2026-12-04 replay (`LATENCY=2`) every channel was within one RGB565 step of the CPU frame with
no coverage mismatch. Of the 307,200 pixels, 52,464 (17.1%) differed by one
step in R5, 63,029 (20.5%) in G6 and 21,201 (6.9%) in B5, with means of
0.171, 0.205 and 0.069 steps. The one-step errors fall on both sides of the
CPU value; the flat quad's uniform triangle matched exactly. The report of
`compare_frames.py` also lists the per-channel histogram of the error.

`secondary_light_single` is the control: the same scene with
`GL_SINGLE_COLOR`, one pass, and no flat shading, because RasterIX draws a
draw without the secondary colour smooth whatever the shade model. It shows
what the frames differ by without the second pass: every channel within one
step, 3,041 pixels (1.0%) off by one in R5, 7,348 (2.4%) in G6 and 3,457
(1.1%) in B5, with means of 0.010, 0.024 and 0.011 steps. The mean limit of
`compare_frames.py` is 0.02, so its pass flag is false for G6 here and for
all three channels of `secondary_light`; the maximum stays at one step.
The 2026-12-16 replay of `secondary_light` gave the same counts.

`blend_equation` runs under an image that reports `BLEND_EQUATION` (CSR
`0x58` bit 5). A smooth opaque quad covers the middle of a coloured clear,
then five vertical strips with their own colour and alpha at every corner
blend over it: `GL_FUNC_ADD` (`SRC_ALPHA`, `ONE_MINUS_SRC_ALPHA`),
`GL_FUNC_SUBTRACT` (`SRC_ALPHA`, `ONE`), `GL_FUNC_REVERSE_SUBTRACT`,
`GL_MIN` and `GL_MAX` (all three `ONE`, `ONE`). A last quad is drawn with
blending off and `GL_MAX` still set. The capture asserts seven RasterIX draws
and no CPU draw. On the 2026-12-16 replay (`LATENCY=2`) every channel was
within one RGB565 step of the CPU frame except in 4 pixels (0.0013%), two G6
steps off in the subtract strip: the strip subtracts the destination, which
RasterIX reads back as RGB565 and the CPU keeps at 8 bits. One-step
differences: 19,030 pixels (6.2%) in R5, 18,774 (6.1%) in G6 and 17,836
(5.8%) in B5, means 0.062, 0.061 and 0.058 steps; 1,059, 1,625 and 839 of
them lie outside the strips, in the unblended base quad, where only colour
interpolation differs. `compare_frames.py` also counts 6 coverage
mismatches; they are pixels at the right edge of the base quad whose colour
is one step from the clear colour, not missing or extra pixels.
`blended_quad` on the same RTL is still bit-exact.

`color_mask` runs under an image that reports `COLOR_MASK` (CSR `0x58` bit
6). A smooth opaque quad covers the middle of a coloured clear, then eight
vertical strips with their own colour and alpha at every corner are drawn
over it, each with a colour mask: red, green or blue alone, red and green,
green and blue, red and blue without blending, then red and blue, and green
alone, with `SRC_ALPHA`, `ONE_MINUS_SRC_ALPHA` blending. A last quad is
drawn with the full mask. The capture asserts ten RasterIX draws and no CPU
draw. On the 2026-12-16 replay (`LATENCY=2`) every channel was within one
RGB565 step of the CPU frame: 9,461 pixels (3.1%) one step off in R5, 12,385
(4.0%) in G6 and 8,573 (2.8%) in B5, means 0.031, 0.040 and 0.028 steps.
`compare_frames.py` counts 581 coverage
mismatches; each is one step in a single channel that decides whether a
pixel equals the clear colour, 560 of them green, mostly in the blended
green-only strip where it covers the clear.

`wide_repeat` is GLBench 1.0's lake: one receding quad (w from 1 near to 20
far) whose texture repeats 24 times across and 40 times into the distance,
more than the TMU can interpolate in one triangle. The texture is one period
of a smooth pattern on both axes, filtered linearly, so a sample a little off
its place changes the colour a little and a wrong repeat would show. The
backend draws each triangle as several descriptors, each cut to a rectangle
of its bounding box with the coordinates centred there; the capture asserts
one RasterIX draw and no CPU draw. On the 2026-12-17 replay (`LATENCY=2`)
every channel was within one RGB565 step of the CPU frame, with no coverage
mismatch: 26,386 pixels (8.6%) one step off in R5, 32,640 (10.6%) in G6 and
12,672 (4.1%) in B5, means 0.086, 0.106 and 0.041 steps.

`wide_texture` draws textures above 256 texels from tiles. A 1024 x 32 band of
single texels (GLBench 1.0's `tex.wide`: yellow and blue alternating on both
axes under a gradient that differs per column) is drawn 1:1 from texel 200 on,
nearest and clamped. Three quads in one draw sample a 1024 x 32 texture with
its whole chain, each level its own smooth pattern and blue tint,
`GL_LINEAR_MIPMAP_NEAREST` with `GL_LINEAR`, repeating: magnified (level 0,
from windows), at about 2.6 texels a pixel (level 1, from windows of the
512-texel level) and at about 10 (level 3, from the tile of the whole texture
at level 2). The quads are not in perspective: the CPU renderer takes the
level from its texture gradient along the pixel axes and RasterIX from the step
to the diagonal neighbour, and on a receding floor the two pick different
levels in places, with tiles or without. The capture asserts two
RasterIX draws and no CPU draw. On the 2026-12-17 replay (`LATENCY=2`) every
channel was within one RGB565 step of the CPU frame, with no coverage mismatch
and B5, which carries the level, exact everywhere: 53,280 pixels (17.3%) one
step off in R5 and 73,232 (23.8%) in G6, from the linear filtering of the
quads.

`filter_split` is GLBench's `tex.filter.nearest` floor: a 64 x 64 texture
with its whole chain, every texel of level 0 its own colour on a checkerboard
of blue, `GL_NEAREST` minification and `GL_LINEAR` magnification, repeating,
on a quad that fills the target with w 1 at the bottom and 8 at the top. The
CPU renderer magnifies over most of it and minifies near the top, so RasterIX
draws it in rectangles of either filter. The capture asserts one RasterIX draw
and no CPU draw. The 2026-12-19 replay (`LATENCY=2`) was compared with the
same floor drawn with `GL_LINEAR` alone and with `GL_NEAREST` alone, both
replayed that day. In the CPU frame, 303,398 pixels are those of the
`GL_LINEAR` floor and the other 3,802, the minified rows, those of the
`GL_NEAREST` floor. The differences between the RasterIX and CPU frames are
those of the single-filter floors: 3,703 pixels two RGB565 steps off from
bilinear weights on the blue checkerboard (3,692 on the `GL_LINEAR` floor),
and 61 pixels in the minified rows where RasterIX took the neighbouring texel
at a texel edge (63 in those rows on the `GL_NEAREST` floor, 50 of them the
same pixels). The script's coverage count does not apply, since the floor
covers the target.

`secondary_less` is `secondary_light` with `LESS` and depth writes, plus the
flat quad drawn a second time where it already is, untextured. Every
fragment of that draw ties with the stored depth and fails `LESS`, so it must
leave the frame unchanged. A second pass with `GL_EQUAL` would pass those
fragments and add the secondary colour, which is why such draws stayed on the
CPU before. RasterIX now draws each triangle's secondary colour first,
unblended and without depth writes, and then the quad added with
`ONE, ONE`, both with `LESS` against the same stored depth. The capture
asserts four RasterIX draws and no CPU draw. On the 2026-12-16 replay
(`LATENCY=2`) no pixel's coverage differed from the CPU frame, so the tied
draw changed nothing. 62,893 pixels (20.5%) differed by one step in R5,
99,509 (32.4%) in G6 and 63,152 (20.6%) in B5, and 35 pixels (0.011%) by two
steps (2 in R5, 25 in G6, 8 in B5), with means of 0.205, 0.324 and 0.206
steps. Almost all of the errors are below the CPU value (in G6, 98,408
pixels one step below and 1,101 above): this order rounds the secondary
colour to RGB565 before the primary colour is added. The flat quad, which
matches exactly in `secondary_light`, is one step low in part of its
pixels here. That is why the firmware uses this order only for `LESS`,
`GREATER`, `NOTEQUAL` and `NEVER` with depth writes.

`glquake_like` is one frame: an accelerated two-pass lightmapped world, then
an opaque alias model with polygon offset, alpha-blended particles with
depth writes off, and an alpha-tested HUD.  The alias fallback holds the rest
of the frame on the CPU.  The capture asserts one RasterIX submission, one
hardware and three software draws, with fog as the first reason: the scene
loads no projection, which is orthographic, and the model's centre lies at
another eye distance than its rim.
The EF replay ends at the CPU hand-off, so compare `frame.ppm` with
`cpu_world.ppm`.  Then run `rix_v9_capture --compose OUT/glquake_like`: it
loads the replayed `frame.ppm` into the live RGB565 target and finishes the
frame through the production drain/convert and CPU fallback path into
`composite.ppm`, which is compared with `cpu.ppm`.

`wrap_mirror`, `wrap_border`, `lod_levels` and the trilinear scenes run with
the texture capability word (CSR `0x58`) the image reports: `WRAP` for the
first two, `WRAP|LOD` for the third, `WRAP|LOD|COMBINE|TRILINEAR` for the
trilinear scenes (and `combine_ext` its own), and 0 for every other scene, so
those scenes' streams match the streams for an image without these
capabilities. The wrap scenes draw a
4x4 texture of distinct colours with texture coordinates from -1.25 to 2.25,
one quad nearest and one linear: mirrored repeat on both axes, and clamp to
border with an RGB (RGB565-stored) and an RGBA (RGBA4444-stored, blended)
texture; in `wrap_border` only the RGBA quad blends. `replace_rgb_border`
blends the RGB quads too (see above).
Every colour component is a
multiple of 17, so RGBA4444 holds it exactly.  On the 2026-12-03 replay
(`LATENCY=2`) every pixel was within 2 LSB of the CPU reference with no
coverage mismatch: a tap that read the wrong texel or missed the border
would differ by 8 LSB or more.  The remaining differences are uniform per
texel colour (RasterIX's conversion to RGB565, as in `textured_lightmap`) and
the bilinear weights of the linear quad.

`lod_levels` uploads a 64x64 texture whose seven levels are solid,
different colours and draws five axis-aligned quads: a base level without
mipmapping, a minimum LOD, a maximum LOD, and a negative and a positive
fractional bias, each scaled so the level is at least 0.2 away from both the
CPU's and RasterIX's rounding points.  The capture checks the register-19
word of each quad and the CPU level colours. `mip_levels` draws the same five
quads without LOD controls: no register 19 and texture capability 0. The
footprints are 2.1, 4.3, 7.5, 14.9 and 29.9 level 0 texels per pixel (log2
1.1, 2.1, 2.9, 3.9 and 4.9), so the quads show levels 1 to 5.

Both scenes are the regression for large texture-coordinate ranges. The quads
span 26 and 52 repeats (30 and 15 for the two biased quads of `lod_levels`).
When setup subtracted only whole tiles, planes of up to 26 repeats remained.
The TMU's S3.28 accumulators wrap at 8, and the ratio its perspective unit
computes wraps at 27.7 repeats when w is equal, so the texture jumped part way
across the quad and the pixel before the jump read a step of 28 repeats
(accumulators) or 55 (ratio). `LodCalculator` keeps 15 bits of that step and
picked a coarser level (a finer one where both axes wrapped at once): one full
row and one full column in each biased quad of `lod_levels` (446 pixels), and
in `mip_levels` a row and a column of level 5 in the level 4 quad (223 pixels)
and four single pixels of level 4 in the level 5 quad. The firmware subtracts
the integer repeats of the triangle's centre and scales S, T and Q together
(`backend_tile_texcoords` in `minigl_rix_backend.c`). The replays of both
scenes on 2026-12-04 show every pixel at its CPU level.

`combine_ext` runs with `WRAP|LOD|COMBINE` and draws five quads with
`GL_COMBINE` on unit 0 over textures whose texels RGB565 holds exactly:
`DOT3_RGB` against `GL_CONSTANT` at scale 1 and 2, `DOT3_RGBA_EXT` against the
primary colour with a scale of 4 that the EXT variant ignores,
`MODULATE_ADD_ATI` with a `ONE_MINUS_SRC_COLOR` operand, and a blended quad
with `MODULATE_SIGNED_ADD_ATI` (RGB) and `MODULATE_SUBTRACT_ATI` (alpha) that
take a `GL_ONE` source next to `GL_CONSTANT`. The capture checks each quad's
register 21 word and that every quad is a RasterIX draw. On the 2026-12-04
replay the DOT3 quads matched the CPU frame exactly at RGB565 and the combine3
quads within 1 LSB.

`texel_la` runs with TEXTURE bit 4 (`TEXEL_LA`) and no other capability bit,
so its stream is the only one that stores luminance, luminance-alpha and
intensity as LA88 (pixel format 3). It draws 8x8 gradients whose values
RGB565 cannot hold: luminance nearest MODULATE and linear REPLACE, intensity
nearest MODULATE and linear REPLACE, luminance-alpha nearest REPLACE, and one
blended linear MODULATE of the luminance-alpha texture. The capture checks
six hardware draws, no CPU draw, and at least one texture word with format 3.
Replay with `run_xsim.bat ROOT OUT texel_la 2` and compare `cpu.ppm` with
`frame.ppm`. A run of the capture tool can name the scene:
`rix_v9_capture OUT texel_la`.

`trilinear` draws the 64x64 texture of `lod_levels`, its seven levels solid
colours, as six axis-aligned 128-pixel quads at fractional levels: three
`GL_LINEAR_MIPMAP_LINEAR` quads with `GL_LINEAR` magnification at 0.5, 1.75
and 3.25, two `GL_NEAREST_MIPMAP_LINEAR` quads with `GL_NEAREST` at 0.75 and
2.5, and a linear quad whose footprint of 3.5 a unit bias of -1.25 lowers to
2.25.  The footprint is the same on both axes, so the CPU's Euclidean
footprint and RasterIX's larger-axis step agree, and the colour of a pixel
names the weight between two levels.  `trilinear_base` draws the same quads
with `GL_LINEAR_MIPMAP_NEAREST` and `GL_NEAREST_MIPMAP_NEAREST`, which take
one level and one fetch.  The capture checks that all six quads are card
draws and that register 19 carries bit 30 in `trilinear` and not in
`trilinear_base`.  `trilinear_quad_errors.py cpu.ppm frame.ppm` prints the
error histogram of each quad (largest RGB565 channel difference per pixel).

On the 2026-12-04 replay (`LATENCY=2`) `trilinear`
ran to completion and gave these counts of pixels per quad and error (largest
RGB565 channel difference to the CPU frame), each quad being 16,384 pixels:

| Quad | Level | Errors |
| --- | --- | --- |
| 0 linear | 0.50 | 0: 300, 1: 15,856, 2: 228 |
| 1 linear | 1.75 | 0: 8,464, 1: 7,920 |
| 2 linear | 3.25 | 0: 15,759, 1: 625 |
| 3 nearest | 0.75 | 0: 12,100, 2: 4,284 |
| 4 nearest | 2.50 | 1: 16,384 |
| 5 linear, bias | 2.25 | 0: 16,263, 1: 121 |

Every pixel of the six quads is within 2 LSB of the CPU frame.
`trilinear_base` is exact in four
quads and one whole level off in the two quads where the CPU's rounding of
the level falls on the other side (0.5 and 2.5).  The remaining error is the
weight.  In quads 0 and 3 the frame holds two colours: the weight is the
exact 192/256 in 12,100 pixels of quad 3 and 5 to 8/256 higher in the other
4,284, in a regular pattern (one column in seven in quad 3, one in 3.8 in
quad 0).  That is a step 1.5 to 2% too long in those columns.  The pattern
is the same with the rasterizer's float format widened from 24 to 32 bits
(`RASTERIZER_FLOAT_PRECISION`), so the float width of the interpolator is not
the cause; the cause is not found.  The 128-bin table adds at most 3/256, and
the 565 truncation of the frame the rest.

The same scenes give the cost of the second fetch.  `trilinear` ends at
cycle 668,209 and `trilinear_base` at 450,397 (the clear takes the first
307,410).  The texture reader saw 196,632 requests against 98,316, its
`span` (first to last request) was 360,659 cycles against 142,847, and it
filled the texture cache 2,242 times against 372: 3.7 cycles per pixel
against 1.5.

`run_xsim.bat ROOT OUT SCENE LATENCY` automatically selects capture mode when
`OUT\SCENE\commands.hex` (or the singular `command.hex`) and `ddr.hex` exist.
It passes `CMDS`, `DDR`, `PPM`, and `SCENE` to the testbench; the output is
`OUT\SCENE\frame.ppm`. For example:

```bat
run_xsim.bat D:\Github\zz9000-firmware D:\captures gears 2
```

`commands.hex` contains one little-endian 32-bit DSE word per line. It may
concatenate submissions: every buffer starts with
`90000000 | parser_byte_count`, followed by its zero address word and parser
words. The harness loads the words contiguously from `0x00100000` and submits
each buffer in order after the prior completion.

`ddr.hex` is a sparse, `$readmemh`-style byte file. Use `@` plus an eight-digit
physical byte address on its own line, then one two-digit byte value per line;
the address advances after each value. Unspecified bytes are zero:

```text
@00380000
ff
00
```

The host capture serialiser rewrites only RasterIX color/depth register
operands from host heap pointers to the harness's `0x07820000` color and
`0x07b20000` depth aliases, retaining the backend's commands and per-band
offsets unchanged. The harness maps those targets to compact backing arrays
and maps the capture's 24 MiB texture pool from `0x00380000`; the sparse
preload represents omitted bytes as zero. It writes the PPM from the physical
color location. The synthetic `ef-*` scenes use the direct single-buffer
`CMD`/`TEXTURE` operation.
For a mixed CPU/FPGA frame with RasterIX work after a CPU hand-off, an
optional `handoff.ddr` is a sparse target snapshot written by the CPU
fallback. The launcher applies it after captured submission 1 and before
submission 2, preserving the real target hand-off.
`compare_frames.py cpu.ppm frame.ppm diff.png comparison.json` quantizes the
CPU RGBA reference to RGB565 before comparing it. Its pass limits are a
one-LSB channel maximum, mean at most 0.02 LSB, and at most 0.25% of pixels
either beyond one LSB or coverage mismatches. RGB565 quantization itself is
lossless under this comparison; the nonzero aggregate allowance is reserved
for a one-pixel raster edge band, not broad state, texture, or byte-order
errors.

## Texture-reader and conversion regressions

The captured MiniGL scenes exercise three RTL boundary cases that the
synthetic `ef-*` scenes do not. `TextureReaderContext` emits a four-texel sample
even when nearest filtering loaded only texel 00; all lanes are reset so
unused neighbours cannot become unknown pipeline data. `TexEnv` advances its
operand registers only on a valid input transfer, preserving data alignment
through sparse texture-cache response streams. `FloatToInt` treats a zero
right shift as having no discarded rounding bit rather than indexing bit `-1`;
this occurs when converting normalized colour values in the `[0.5, 1.0)`
range. The full-frame capture mode rejects any framebuffer unknowns, so all
three regressions are covered by the real service streams.

## Texture reader throughput scenes

`rix_xsim_gen` also writes ten `tp-*` scenes (textures at pages 70..341 of
`textures.hex`). Each draws a 608x448 textured area inside a clear margin, with
TMU0 `REPLACE`, so the frame shows exactly which texel reached the filter. They
have no analytic reference. `refs/frames.sha256` holds the SHA-256 of the
frame of every `tp-*` scene and every `ef-*` scene except `ef-lm-tmu2`, as
rendered by the RTL before the texture reader lane forwarding, except
`ef-mask`: since the colour mask keeps the destination's components (see
`rtl/rasterix/PATCHES.md`), its digest is the frame that equals its analytic
reference; `run_tp_scenes.py --expect refs/frames.sha256` requires
byte-identical frames.

| Scene | Workload |
| --- | --- |
| `tp-lin1` | 256x256 GL_LINEAR, 1 texel per pixel, repeat |
| `tp-lin-half` | same, 0.5 texel per pixel |
| `tp-mag16` | same, 16x magnified |
| `tp-nearest` | same as `tp-lin1`, GL_NEAREST |
| `tp-mip-min` | mipmapped 256x256, 2 and 1.5 texels per pixel (level 1) |
| `tp-mip-persp` | mipmapped perspective floor, LOD 2 at the top to 0 at the bottom |
| `tp-alt` | eight bands alternating two textures (page-table write, cache invalidation per band) |
| `tp-rot30` | `tp-lin1` rotated by 30 degrees |
| `tp-rot-mix` | four quadrants: 45/135/200/300 degrees, scales 0.5..1.3, one mirrored, two textures plus the mip texture |
| `tp-rand` | 28 random triangles: random texture (plain, mipmapped, 1x1, 2x2, 4x256, 256x4, 64x64, 32x128), nearest/linear, clamp/repeat, rotation, scale, mirroring or random per-vertex coordinates |

The testbench prints `TEXPERF scene frags first last span stall fills texels`:
fragments accepted by the TMU0 reader, first accepted and last returned cycle,
cycles a fragment waited for the reader, line fills on the TMU0 AXI port.
`run_tp_scenes.py --root ROOT --scenes SCENES --out OUT [scene ...]` compiles
once, runs the scenes in parallel and writes `OUT/summary-TAG.json` (`--tag`,
default `base`). It also takes `--latency`, `--jobs`, `--tmu`, `--stencil`
(the stencil build), `--no-compile` and `--env VAR=value` for the
`run_xsim.bat` variables.
`compare_tp_frames.py before.json after.json` prints frame identity and cost.

To check RGB565 byte order on the RasterIX colour AXI port, run the same
scenes twice: `--tag off`, then `--tag on --env COLOR_BYTE_SWAP=1`. Use
`--expect refs/frames.sha256` on both runs. Include `ef-stress`, `ef-blendbe`,
`ef-logicbe` and `ef-mask` to exercise destination reads and masked writes.
Run `python check_byteswap.py OUT/summary-off.json OUT/summary-on.json`.
It checks the logical frame, the stored byte order and the depth buffer
for every scene.

`tb_texture_reader.sv` (`run_tr_unit.py --root ROOT --out OUT [--cache N]
[--perf] [--seed N] [--sequences N] [--fragments N]`) tests `TextureReader`
alone against a scoreboard: traversal patterns, random gaps, back pressure,
AXI latency, page-table rewrites with new page permutations, cache sizes from
256 bytes to 8 KiB. `--perf` prints cycles per fragment for ideal memory.

## Clock gating proof

`run_stencil_mask.py --root ROOT --out OUT --only clock` elaborates the stencil
build of the wrapper and runs the `ef-stencil-mask` stream with `CLOCK_GATE=1`.
It watches `dut.renderer_clk`, the output of the wrapper's `BUFGCE` (the unisim
model), and CSR `0x5C`: magic `0x5243` in bits 31:16, bits 15:2 the wake count
since hard reset, bit 1 asleep, bit 0 always on (the only writable bit). The
run passes on `PASS clock gate` and fails if

- the clock misses a cycle within 65536 cycles of the last command or memory
  handshake, or a handshake happens while it is stopped;
- an idle renderer is still clocked 65536 + 4096 cycles into a sleep wait, or a
  stopped clock moves while the host reads the CSRs;
- the first FIFO word does not wake a sleeping renderer exactly once, or any
  replay of the stream leaves other bytes in DDR than the scene's literal ones;
- the clock stops while a write response or read data is withheld for 69632
  cycles;
- a soft reset written while asleep is not clocked into the renderer, or clears
  the wake count or the always-on setting;
- the clock stops while always on is set, or does not stop again after it is
  cleared.

The run is about 600,000 simulated cycles, most of them idle. It does not cover
the 14-bit wrap of the wake count.

## Stencil proof

`run_stencil_mask.py --root ROOT --out OUT [--cc GCC] [--only off|on]` is the
directed proof of the optional four-bit stencil (`rtl/rasterix/PATCHES.md`,
patch 0012). It builds `stencil_mask_scene.c` against the firmware
`rix_cmd.c` and `rix_setup.c`, writes one inline command stream (266 words,
no host wait between commands) and elaborates `tb_zz9k_rasterix.sv` twice,
with and without `RIX_XSIM_ENABLE_STENCIL` (wrapper parameter
`ENABLE_STENCIL=1`). `--only` runs one of the two builds.

- Default build, scene `ef-stencil-csr`: CSR `0x54` reads 0 and ignores a write.
- Stencil build, scene `ef-stencil-mask`: CSR `0x54` reads `0x53544e31` and
  ignores a write. The scene uses a 64x32 target with 8-bit stencil bytes seeded
  with an alternating pattern, and checks the literal final bytes: a full-mask
  full-screen clear, unaligned scissored clears with full, partial and zero
  masks, empty X and Y scissors, stencil-only and depth-failing triangles with
  per-bit masks, and a draw that reads the byte a clear has just written.
  It also checks the colour pixels, the depth buffer (seeded, must not change),
  guard bytes on both sides of both stencil buffers, and that every stencil
  AXI burst is 64-bit INCR and inside its buffer.

The stencil build runs four memory models:

1. ideal (`LATENCY=0`);
2. randomized, reordered shared reads (`LATENCY=2 RAND_SEED=137
   RAND_LATENCY=16`);
3. a write channel that accepts writes in only 16 of every 112 cycles
   (`WRITE_STALL_CYCLES=96`), so a command that reads before the previous
   command's writes have landed returns stale data;
4. the same with 600 stalled cycles (`WRITE_STALL_CYCLES=600`), long enough
   that the stencil read of a triangle can overtake the write of the triangle
   before it.

The scene ends with six back-to-back INCR triangles over the same two pixels,
expected stencil +6. Plusargs `CMD`, `SCENE`, `SHARED`, `LATENCY` and the
others are those of `run_xsim.bat`.

The existing regressions also run against the stencil build: pass `--stencil`
to `run_tp_scenes.py` (or set `RASTERIX_STENCIL=1` for `run_xsim.bat`) and use
`--expect refs/frames.sha256`; scenes that do not use stencil must render the
same frames as the default build.
