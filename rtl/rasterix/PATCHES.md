# Local RasterIX patches

The vendored tree is RasterIX `3e2ee5aa5214b829c2a824250c445ce799ac8dc0` with the Float submodule at
`83485654e380392a726ee67f8e5d2f4f8f73dd32`. The files below intentionally differ from the upstream blobs; every other
file in `RasterIX`, `Float`, and `3rdParty` remains byte-identical and is checked by `test/rasterix/run.sh`.

The patch files in `patches/` are unified diffs against the upstream files. A file that several changes touch appears
whole in one patch file (named in its section); the patch files are not an ordered series except `0013` and
`0014`, which reverse-apply to the upstream `Rasterizer.v` in that order. Sections without a patch file are changes
that live only in the tree.

| File | Upstream blob | Local blob |
| --- | --- | --- |
| `Float/rtl/float/FloatToInt.v` | `f9cb6366` | `523b3b5f` |
| `RasterIX/CoalesceAddrGen.v` | `dd50ac29` | `1c6c4f17` |
| `RasterIX/CoalesceFiFo.v` | `d0edf59f` | `3ca9d08d` |
| `RasterIX/ColorBlender.v` | `4d72c911` | `b81d30f1` |
| `RasterIX/ColorMixerSigned.v` | `c0d932e6` | `dcb169a4` |
| `RasterIX/CommandParser.v` | `939e2779` | `412a2c11` |
| `RasterIX/FramebufferClear.v` | `5f189720` | `cff4d84c` |
| `RasterIX/InternalFramebufferCommandHandler.v` | `a65aa6d8` | `158a2588` |
| `RasterIX/LodCalculator.v` | `044708b6` | `dba8994f` |
| `RasterIX/PerFragmentPipeline.v` | `c97d4567` | `bc1cb09c` |
| `RasterIX/PixelPipeline.v` | `1762a567` | `5c449df9` |
| `RasterIX/RasterIXCoreEF.v` | `39e661ff` | `61e12742` |
| `RasterIX/RasterIXCoreIF.v` | `7577ff5d` | `6bdfd23c` |
| `RasterIX/RasterIXRenderCore.v` | `90d769cf` | `75aa633d` |
| `RasterIX/RasterIX_EF.v` | `262c31ce` | `4132273f` |
| `RasterIX/Rasterizer.v` | `e4b674ec` | `2c2c667e` |
| `RasterIX/RegisterAndDescriptorDefines.vh` | `43d99e63` | `cbbcb24d` |
| `RasterIX/RegisterBank.v` | `80adf2e8` | `abb13ab7` |
| `RasterIX/StencilClearMerge.v` | `none` | `0a1b37f8` |
| `RasterIX/StencilOp.v` | `8ca44eb2` | `765f50b0` |
| `RasterIX/StreamConcatFifo.v` | `6cd71f10` | `0bc60fd6` |
| `RasterIX/TexEnv.v` | `20ee2a24` | `79f05a40` |
| `RasterIX/TexelColorUnpack.v` | `97dae33c` | `5dab53d1` |
| `RasterIX/TextureCacheDirectMapped.v` | `c94cf214` | `7f6015ef` |
| `RasterIX/TextureCacheDirectMappedContext.v` | `9c4e7a01` | `99b082bd` |
| `RasterIX/TextureCacheDirectMappedController.v` | `084acf24` | `3d855ffb` |
| `RasterIX/TextureMappingUnit.v` | `604b3ccc` | `3fe749a4` |
| `RasterIX/TextureReader.v` | `dd41a7f5` | `56ed61d8` |
| `RasterIX/TextureReaderContext.v` | `3b40bd0e` | `89649375` |
| `RasterIX/TextureReaderController.v` | `fdc43678` | `038a6a99` |
| `RasterIX/TextureSampler.v` | `58dc15c9` | `e4758f29` |
| `RasterIX/TextureTrilinearJoin.v` | `none` | `f94ebe33` |
| `RasterIX/XACPCommandReadCredit.v` | `none` | `ac1c2ecf` |

`RasterIX/StencilClearMerge.v`, `RasterIX/TextureTrilinearJoin.v` and `RasterIX/XACPCommandReadCredit.v` have no upstream
counterpart.

## FloatToInt zero-shift rounding

- File: `Float/rtl/float/FloatToInt.v`
- Patch: `patches/0001-floattoint-zero-shift-rounding.patch`
- Evidence: real MiniGL gears capture had known fractional primary colours, but the `attr_color` signal was unknown. `shiftSize == 0` selected `number[-1]`; the xsim run then propagated X through pixel output. The patched run produced known primary colour values.
- Synthesis safety: this is a combinational condition within the existing clocked assignment and preserves all `shiftSize > 0` behavior. A no-shift conversion has no discarded rounding bit, so zero is the defined rounding input.

## TexEnv only accepts valid input

- File: `RasterIX/TexEnv.v`
- Patch: the whole diff of `TexEnv.v` is in `patches/0018-texenv-dot3-combine3.patch` (formerly patch 0002).
- Evidence: after the FloatToInt correction, sparse texture-cache response bubbles overwrote TexEnv operand registers with unknown values, even though `m_valid` was delayed from `s_valid`. Real gears capture then failed before framebuffer completion.
- Pipeline semantics: `ce` is `m_ready`, `s_ready` is also `m_ready`, and `m_valid` is `s_valid` delayed by the module's depth in enabled cycles. The operand registers are the payload of that valid token. A non-valid transfer has no output token and no payload that may legitimately replace them; gating only prevents payload mutation on bubbles and leaves every valid-cycle datapath unchanged. Since patch 0018 the argument stage is gated on `s_valid` and the parameter stage on the same valid one cycle later.
- Synthesis safety: this adds `s_valid` to the existing clock enable; it does not change latency, ready propagation, or any valid-cycle expression.

## Texture-reader reset initialization

- File: `RasterIX/TextureReaderContext.v`
- Patch: none. The reset values of all four lanes are part of
  `patches/0011-texture-reader-lane-forwarding.patch`; the former patch 0003 is not a separate file any more.
- Evidence: nearest filtering populates texel 00 only while the registered sample has four lanes. Before a linear request, uninitialized neighbour lanes propagated X through the real MiniGL capture path.
- Synthesis safety: adds reset values only; normal request, cache, and sampling behavior is unchanged.

## Disabled depth/stencil ports are idle

- File: `RasterIX/RasterIXCoreIF.v`
- Patch: `patches/0004-idle-disabled-depth-stencil-ports.patch`
- Evidence: the real gears capture stalled with crossbar port 2 selected and
  its adapter streaming forever at 8,192 beats. With
  `ENABLE_STENCIL_BUFFER=0`, the upstream else branch assigned undeclared
  `m_stencil_*` names, leaving the actual `m_stencilbuffer_*` port-2 signals
  undriven. The disabled depth branch had the equivalent error.
- Synthesis safety: every external disabled-buffer port is now tied to its
  defined idle value; enabled-buffer generate branches are unchanged.

## Internal framebuffer stream length is clamped

- File: `RasterIX/InternalFramebufferCommandHandler.v` (upstream 3e2ee5a rounds the transfer up to whole AXI bursts and keeps the exact pixel count in `pixelOffset`; the clamp is applied to that beat count)
- Patch: `patches/0005-clamp-internal-framebuffer-streams.patch`
- Evidence: with 16,384 pixels of internal color memory and two pixels per
  stream beat, a 307,200-pixel COMMIT advertised 153,600 beats to the
  `AxisToAxiAdapter` but the truncated handler limit stopped at 6,144 beats.
  The adapter then held the command open indefinitely. The same mismatch
  occurs whenever the requested length does not fit the internal address
  width.
- Stream semantics: the command size is converted once to beats, clamped to
  the 8,192-beat internal memory capacity, and used both for the external
  address transfer (COMMIT and READ) and the internal COMMIT/MEMSET terminal
  condition. The one-bit-wider terminal count explicitly represents a full
  band, rather than overloading zero after address wrap.
- Synthesis safety: this changes only command-length bookkeeping and terminal
  comparison widths; the framebuffer datapath, RAM addressing, and valid/ready
  timing are unchanged.

## Command-parser reset initialization

- File: `RasterIX/CommandParser.v` (the file diff in `patches/0006-command-parser-reset-initialization.patch` also holds the stencil ordering of the stencil section below)
- Patch: `patches/0006-command-parser-reset-initialization.patch`
- Evidence: `colorBufferApply`, `depthBufferApply`, `stencilBufferApply`, and
  related command registers were uninitialized on reset. In simulation, their
  undetermined `1'bx` state propagated through `colorBufferApplied` and
  `framebufferFinished`, stalling the parser in `WAIT_FOR_IDLE` with
  `s_cmd_axis_tready = 0` and deadlocking the initial DMA stream.
- Synthesis safety: adds defined reset values (0) to output registers; command
  decoding and execution cycles are unchanged.

## EF framebuffer addresses are zero-extended

- File: `RasterIX/RasterIXCoreEF.v`
- Patch: `patches/0007-ef-zero-extend-framebuffer-addresses.patch` (the file diff of `RasterIXCoreEF.v`; it also holds the stencil wiring and the colour byte swap described below)
- Evidence: `m_color_araddr`/`m_color_waddr` (and depth/stencil equivalents)
  are `FRAMEBUFFER_SIZE_IN_PIXEL_LG` bits wide while the `StreamFramebuffer`
  fragment ports are `ADDR_WIDTH` bits. Passing the narrow vector undriven the
  upper bits, which simulated as `Z`; `FramebufferMMU`'s
  `(addr << PIXEL_WIDTH_LG) + confAddr` then produced `X` addresses, so every
  rasterized fragment write was dropped and the EF triangle scenes rendered an
  all-clear framebuffer. Zero-extending the pixel index first makes the same
  scenes pass pixel checks.
- Synthesis safety: only the constant-zero upper address bits change; the
  pixel index and byte address arithmetic are unchanged.

## StreamConcatFifo holds drained output data

- File: `RasterIX/StreamConcatFifo.v`
- Patch: `patches/0008-streamconcatfifo-hold-drained-output.patch`
- Evidence: the wire-v9 MiniGL blended_quad capture (two triangles with
  blending over a shared diagonal) committed unknown bytes to the framebuffer
  and aborted with "framebuffer contains unknown byte". Tracing the first X
  showed the joined stream's registered-read sfifo outputs go undefined once a
  fifo drains (unwritten BRAM slots); the per-fragment pipeline latches its
  input lines every ready cycle, so an idle gap inside the blended triangle
  stream contaminated the color blender's factor registers and produced X
  fragment colors on the first beats after the gap. The patched run renders
  the full 640x480 frame with zero coverage mismatches and zero pixels beyond
  one LSB (bit-exact against the CPU reference), and gears, textured_lightmap
  and the synthetic probe/s1-s4 scenes are unchanged.
- Stream semantics: AXIS requires stable data only during transfers. While a
  transfer is accepted the beat is steered combinationally from the fifo
  outputs as before; between transfers the last accepted beat is held on the
  lines instead of exposing the drained fifo's undefined BRAM read. Valid
  generation, the pop condition, and every per-stream fifo are unchanged.
- Synthesis safety: adds one hold register with reset and an output mux; no
  timing, latency, or handshake change on any accepted transfer.

## ColorBlender select stage is nonblocking

- File: `RasterIX/ColorBlender.v`
- Patch: the whole diff of `ColorBlender.v` is in `patches/0020-blend-equations.patch` (formerly patch 0009). Since
  that patch the mix stage is inlined in `ColorBlender`; it samples `v00..v33` as `ColorMixer` did.
- Evidence: the `ef-stress` xsim scene (overlapping depth-tested block-
  textured triangles, then a `ZERO,SRC_COLOR` lightmap pass) rendered 1,756
  pixels with the destination colour of the pixel to their right, all along
  colour edges and never at `x % 4 == 3`.  The fragment/destination join was
  correct (`StreamConcatFifo` output pairs index 216477 with its own
  `0xffff` read), but the blended result for that fragment used the next
  fragment's destination.  The `Select` stage writes the module-level
  `v00..v33` with blocking assignments while `ColorMixer` samples them on the
  same edge, so in simulation the select and first multiply stages collapse
  into one and back-to-back fragments read their successor's operands; the
  last fragment of each 4-pixel read burst is followed by a gap and is
  correct.  The same race made drained-FIFO X reach the blender before
  patch 0008.
- Synthesis safety: `v00..v33` are only written in this block and only read
  by `ColorMixer`, so they were already inferred as the stage's registers;
  nonblocking assignment makes simulation match that 3-cycle netlist and does
  not change any synthesized logic.  With the patch `ef-stress` and `ef-lm`
  are bit-exact.

## XACP G4C EF comparison and adopted read-credit fix

On 2026-10-29 the EF-sensitive files were blob-compared with Xanxi-Amiga's
published `XACP-ZZ9000` `2646a23` tree.  The local/XACP SHA-256 pairs are:

| File | Local | XACP |
| --- | --- | --- |
| `RasterIX_EF.v` | `fcbce77fdd3b93b8c2369fd1c9bf6917ce582b4683a6d200e16942c423573e5f` | `91336062f48183e099bacd2121884cf6ffffc952d159fa7cbf24ff6d1e7354de` |
| `RasterIXCoreEF.v` | `8e0efe4ba93ceb4c6c47fc5f2f957705c49fcf01aa366faffca34401fd232c7f` | `10023fbce176daad34860ee74bbff61bad3a7ec194dee2dc0aaf1ffbc769d8d0` |
| `FrameStreamingCore.v` | `6a2bf1948292b728f2bd0d7b8c7a0d5ffc759a8bbd5f261182c1e26c2bea0941` | `ce8fcfd492f36760540a35cc9e8cc936319ec37d779a90e6dc032198d05a3a51` |
| `CommandParser.v` | `6aa12d1d8104a08e4b0ac9d81616a0d9640b1448b47812fe442127cde1337220` | `2882f15f99d764d9b1392839bca98aecb489facfda70fccf14e97f2056866429` |
| `InternalFramebufferCommandHandler.v` | `bcf8757757b89d3f115c926818389172b00b89d26b55c5ecc0480e461239652f` | `853cee9950255486feb95cdf51c00e9ce9d58cd12b6cfb212a431840b2dd4419` |
| `AxisToAxiAdapter.v` | `03c93b8345ca5cc5c893943cd5c8ee0bb38e2e529ac7dc5da091866e4b435adc` | `686f4b2ab13ded10d7e61a571e46989c419ff61f6451966e46017dea03c2dc30` |

XACP is an older RasterIX snapshot and lacks this tree's external-texture
cache family, so its divergent EF files were not copied wholesale.  The
verified independent change is `RasterIX/XACPCommandReadCredit.v`
(`b80c25957169593eed5cb3270dad52cd1af2582ff7db53d4a69b00827dcb10be`
in XACP): it is GPL-3.0-or-later and is inserted after the 64-bit
FrameStreamingCore `commonAxiAdapter` and before crossbar port 0.  Its
64-beat reserved-response queue keeps list-read backpressure from holding the
fragment-memory read channel.  This preserves the newer external texture
cache and all local fixes above while taking the specific silicon-proven fix.

## Every read master reserves its responses

- Files: `RasterIX/RasterIX_EF.v`, `RasterIX/XACPCommandReadCredit.v`
  (generalized from the command port to any read master; GPL-3.0-or-later
  header and XACP/BigMig attribution kept, modification notice added).
- Hazard: `mainXBar` has one master, PS7 `S_AXI_HP3`, whose read data
  returns in order through the AFI read FIFO and is routed per beat to the
  issuing port by RID.  A port that withholds RREADY stalls the crossbar's
  master R channel and every response queued behind it.  Before this change
  only the command port reserved space.  Colour and depth readers accept a
  beat only as fragments drain into `StreamConcatFifo`, and the TMU only
  while its 32-entry R FIFO has room.  The concat semaphore keeps that
  acyclic today, but nothing at the AXI boundary guaranteed it.
- Change: a `readReservation` generate installs `XACPCommandReadCredit` in
  front of every crossbar read port (command 64 beats, colour/depth/stencil
  16, TMU0/TMU1 32).  An AR is issued only once its whole burst fits, and R
  is accepted unconditionally, so `m_axi_rready` never depends on a client.
  Depths cover `M_ISSUE` (8) single-beat framebuffer reads and 8 four-beat
  texture lines; idle stencil/TMU1 ports have constant-zero AR and trim away.
- Write side: `FramebufferPacker` raises AWVALID and WVALID together from a
  registered line with BREADY tied high and the coalescer is bypassed, so no
  framebuffer AW waits for data.  Only the DSE memory-write operation (not
  used by the EF FIFO contract) issues AW ahead of W.  Its W data comes from
  the committed FIFO packet or port 0's reserved read buffer, never from a
  response a client could refuse.
- The earlier xsim "ef-s3 SHARED deadlock" (STATUS `0x401d`) was a testbench
  artefact, not this hazard.  EF has no command-read master, so the
  testbench's `m_cmd_axi_arvalid` floated, `m_axi_arready` was X except on
  cycles divisible by 7, and the shared queue count never decremented.  The
  model then replayed a stale zero-length entry as RID 0 (port 0, which
  always accepts) forever: two ARs, 249,859 R beats, the TMU's second line
  never returned.  STATUS also packed the outstanding counters at bits
  13:6/21:14 instead of the documented 15:8/23:16 (that read as 64 writes
  outstanding) and dropped an increment when an address and a completion
  coincided.  Both are fixed in `rtl/zz9k_rix/zz9k_rasterix.v`.  With the
  testbench fixed, the unreserved RTL also passes every scene, so the
  reservation is a guarantee, not a fix for an observed hang.
- Cost (xsim, `LATENCY=2`, cycles to completion, unreserved -> reserved;
  every frame bit-exact against its analytic reference, DMA frames
  byte-identical to MMIO):

| Scene | MMIO | `SHARED=1` | `SHARED=1 RAND_SEED=1..4` |
| --- | --- | --- | --- |
| `ef-s1` | 384,082 -> 384,082 | 384,082 -> 384,082 | |
| `ef-s2` | 412,053 -> 412,053 | 412,053 -> 412,057 | |
| `ef-s3` | 412,053 -> 412,053 | 412,053 -> 412,057 | |
| `ef-s4` | 465,121 -> 465,121 | 465,121 -> 465,121 | |
| `ef-probe` | 390,346 -> 390,347 | 390,347 -> 390,348 | |
| `ef-lm` | 446,881 -> 446,882 | 445,494 -> 445,495 | |
| `ef-stress` | 2,130,582 -> 2,130,632 | 2,089,514 -> 2,089,551 | 3,954,218 / 3,951,971 / 3,954,161 / 3,948,128 -> 3,954,498 / 3,951,871 / 3,953,652 / 3,948,588 |

## EF memory coalescing enabled

The EF wrapper instantiates RasterIX with `ENABLE_MEMORY_COALESCING(1)`
(`rtl/zz9k_rix/zz9k_rasterix.v`). `Coalescer`, `FramebufferAdapter`, `FramebufferPacker` and `StreamFramebuffer` are the upstream files; the `active` outputs of upstream 3e2ee5a report held and outstanding writes.  `FramebufferAdapter` issues only
single-beat AR/AW transactions, and `CoalesceAddrGen` merges runs of
consecutive ones into INCR bursts of up to `NR_OF_COALESCED_BEATS_*` beats
(colour 4, depth 4, stencil 2 at `DATA_WIDTH=64`), which `CoalesceFiFo`
replays on the write channel beat-exact (wlast on the final beat of each
merged burst).

The corruption that kept coalescing disabled was not in the coalescer.
Instrumented counters prove the merge pipeline lossless (ef-s1 clear:
76,800 single writes in, 19,200 four-beat AW + 76,800 W beats + 19,200
wlast out).  The xsim memory model computed each W beat's address as
`write_addr + (1 << m_axi_awsize)` while a burst was in flight; AWSIZE is
only defined during the AW handshake, and between handshakes the
crossbar's bypassed M-side register slice follows the write arbiter, so
a stray size 0 advanced the model's address by one byte per beat.  The
testbench now latches the beat stride on the AW handshake (like the read
model always latched `render_read_size`), and every scene is bit-exact
with coalescing on.

`CoalesceAddrGen` additionally carries the group's first AXI ID onto the
merged burst and closes the group when the ID changes, so a merged burst
never answers with a foreign ID (the EF framebuffer masters drive ID 0, so
this is inert here but keeps the module correct for other integrations).
The read path keeps `s_mem_axi_rlast = 1`: every merged read beat completes
one of the client's single-beat AR transactions, so each beat is its own
last beat; `FramebufferSerializer` consumes one beat per vector fetch.

Reservation interaction: the per-port `XACPCommandReadCredit` buffers
reserve `ARLEN+1` beats per accepted AR and issue an AR only when the whole
merged burst fits, so merged 4-beat colour/depth (2-beat stencil) bursts
need 4 of the 16 reserved beats and can never wedge the shared HP3 read
channel; the reservation accepts R unconditionally while the serializer
drains its buffer one beat per vector fetch.

Cycles to completion, LATENCY=2, coalescing off -> on (2026-10-29): see
the matrix in `test/rix_xsim/README.md`; every frame is bit-exact against
its reference in MMIO, DMA_BURST and SHARED (including randomized
reordering, seeds 1-4).

## TexEnv select stage is nonblocking

- File: `RasterIX/TexEnv.v`
- Hazard: the same class as the ColorBlender select stage (patch 0009).
  `v00..v33` are the select stage's operand registers, written with
  blocking assignments inside `always @(posedge aclk) if (ce && s_valid)`,
  while the `ColorMixerSigned` instance samples them as its colorA..D
  inputs on the same edge.  In simulation the select stage and the mixer's
  first multiply stage collapse into one, so back-to-back fragments can be
  blended with their successor's operands; synthesis builds the registers
  and samples the previous cycle's values.
- Evidence: the new `ef-texenv` scene (64x64 per-texel gradient texture,
  MODULATE with per-vertex interpolated primary colour, then INTERPOLATE
  with the constant env colour) renders 13,114 differing bytes (454 pixels
  beyond one LSB, channel deltas up to full scale) between the blocking
  and nonblocking versions of the stage.  Earlier scenes could not expose
  it: they use REPLACE with uniform textures, so every fragment presents
  identical operands.  The committed reference frame
  (`test/rix_xsim/refs/ef-texenv_ref.ppm.gz`) is the post-fix frame, i.e.
  the synthesized semantics.
- Change: the 120 `v00..v33` assignments take `<=`; the block-local
  operand temporaries keep blocking assignment.  No synthesized logic
  changes: `v00..v33` were already the stage's registers.
- Audit: the rest of `rtl/rasterix` was scanned for module-level
  registers blocking-written inside clocked blocks and read by another
  clocked block, a submodule port, or an assign.  `TextureSampler.v`'s
  `step1_texelU*` blocking writes are read only later inside the same
  block (same-edge semantics identical in simulation and synthesis), and
  no other module in `RasterIX`, `Float` or `3rdParty` has the pattern;
  the remaining hits (`sfifo.v`, `skidbuffer.v`) are `initial`-block
  initializers of registers whose clocked writes are nonblocking.

## Mip level selection rounds near OpenGL

- File: `RasterIX/LodCalculator.v`
- Hazard: upstream measures the screen-space texel step in whole texels and
  maps a step of one texel to level 1, so every mipmapped texture is sampled
  one level too coarse. Text drawn 1:1 came from its half-size level.
- Change: the step keeps half a texel, the larger of the two axes is used
  instead of their OR, and log2 rounds at 1.5 * 2^k (OpenGL: sqrt(2) * 2^k).
  A step of one texel selects level 0, 1.5 texels level 1, 3 texels level 2.
  The wider compare left the 100 MHz domain at 0.080 ns setup slack, so the
  step is registered before the level is chosen. Valid, user data and the
  enable pass through the same register: the module is two cycles deep
  instead of one, and the handshake-driven TMU pipeline sees nothing else.
  Patch 0016 (below) keeps this selection and makes the module three cycles
  deep; the trilinear patch makes it four.

## Coalescer simulation assertions

- Files: `RasterIX/CoalesceAddrGen.v`, `RasterIX/CoalesceFiFo.v`
- Patch: `patches/0010-coalescer-simulation-assertions.patch`
- Hazard: the upstream AXI contract diagnostics call `$error` and `$finish`
  from live clocked paths. Vivado 2018.3 rejects those system tasks during
  out-of-context coalescer synthesis, leaving the parent `synth_1` run in
  `Scripts Generated` state and preventing timing qualification.
- Change: `synthesis translate_off/on` preserves the diagnostics in XSim while
  excluding only the unsupported-request checks from synthesized hardware.
  The accepted single-beat INCR transaction datapath and all valid-cycle
  assignments are unchanged.

## Texture reader: lane forwarding and two texel loads per cycle

- Files: `RasterIX/TextureReaderController.v`, `TextureReaderContext.v`,
  `TextureReader.v`, `TextureCacheDirectMapped.v`,
  `TextureCacheDirectMappedController.v`, `TextureCacheDirectMappedContext.v`
- Patch: `patches/0011-texture-reader-lane-forwarding.patch` (all six files). It also carries the lane reset that
  the former patch 0003 added to `TextureReaderContext.v`.
- Evidence: measured on the card (640x480), bilinear sampling at about one
  texel step per pixel cost 40-43 ns per pixel against 10.3 ns for a flat
  fill. The controller compared each requested address only with the address
  of the same lane, so a unit step in s (new 00 = old 01, new 10 = old 11) made
  all four lanes miss and cost four cycles. In xsim (`tp-*` scenes, LATENCY=2)
  the reader cost per fragment drops from 4.22 to 1.29 cycles (256x256
  GL_LINEAR, 1 texel per pixel), 2.60 to 1.11 (0.5 texel per pixel), 4.10 to
  1.11 (mipmap minified) and 1.22 to 1.03 (16x magnified); the remainder is
  cache line fills. `tb_texture_reader.sv` (ideal memory) measures 4.0 to 1.0
  cycles per fragment for unit steps in s, half steps and back steps, 4.05 to
  2.06 for four arbitrary cache-resident addresses.
  Every frame of the pre-existing and new scenes is byte identical to the frame
  of the previous RTL (`test/rix_xsim/refs/frames.sha256`).
- Change: (1) the controller keeps the address held in each lane and forwards
  the lane contents between lanes when a requested address is held in any
  lane; (2) a fragment needs at most two loaded texels per command, so the
  controller issues one command when at most two texels are missing and two
  otherwise; every command carries per-lane selects (hold, copy lane j, load
  slot A, load slot B) that the context applies to all lanes at once; (3) the
  cache serves two slots per request: the tag memory and the data memory exist
  twice, so two texels are read in one cycle. If either slot misses, the cache
  controller serves the slots one after the other (load, read, load, read), so
  two slots with the same index cannot evict each other; (4) the data memory is
  read with a registered output (block RAM, was distributed RAM) and the texel
  is selected in a second stage; (5) tag updates of a miss are written one
  cycle later; (6) the controller skid copy and the fill-wait compare are
  narrowed for timing; (7) the XSim-only edits of `TextureReader.v` and
  `TextureCacheDirectMappedContext.v` are no longer needed (declaration order and
  output-port connection are written legally in the source).
  Module ports: the reader's own ports are unchanged; the internal controller,
  cache and context interfaces carry two slots (`m_trc_*`, `s_tc_*`, `m_tc_texel`).
- Synthesis safety: Vivado 2018.3 maps `rCacheMemoryA/B` to four RAMB36 (READ_FIRST
  write port, registered read port, no async set/reset on the enables) and the
  tag memories to RAM64M; the cache data memory leaves distributed RAM, so the
  reader shrinks from 2503 to 1273 LUTs in out-of-context synthesis. A word is
  never read in the cycle it is written: a read only passes while the fill
  pointer is above its word. `ENABLE_EARLY_FETCH` keeps its meaning.
- Not changed: the 256-cycle cache invalidation sweep. In `tp-alt` (eight page
  table writes) the sweep is about 2k of the 29k extra cycles; the rest is the
  refill of the invalidated cache, which an epoch scheme would not avoid.

## EF four-bit stencil writes and clears (optional)

- Files: `RasterIX/PerFragmentPipeline.v`, `StencilOp.v`, `CommandParser.v`, `FramebufferClear.v`,
  `RasterIXRenderCore.v`, `RasterIXCoreEF.v`, and the new `StencilClearMerge.v` (no upstream counterpart).
- Patch: `patches/0012-ef-stencil-write-mask.patch` (`PerFragmentPipeline.v`, `StencilOp.v`, `FramebufferClear.v`,
  `RasterIXRenderCore.v`); the diffs of `CommandParser.v` and `RasterIXCoreEF.v` are in patches 0006 and 0007, and
  `StencilClearMerge.v` is a new file like `XACPCommandReadCredit.v`.
- Hazard: the EF core treated a stencil byte as one unit, so GL `glStencilMask` and a masked `glClear(GL_STENCIL_BUFFER_BIT)`
  could not be honoured per bit. The fragment stage read the old stencil value before the previous triangle's write
  reached DDR, and a clear could be acknowledged before its writes were visible.
- Upstream: the render core clears all buffers through the fragment stream (`FramebufferClear`, `StreamMux2`), applies the
  stencil write mask as one strobe bit per stencil bit and reports pending writes through the `active` outputs. The EF
  core writes a stencil byte only when every strobe bit is set, so a partial mask drops the write.
- Change: `PerFragmentPipeline` merges the selected operation's result with the old nibble fetched for the fragment, so
  only the configured mask bits change; a zero mask, KEEP (`StencilOp`) or a failed alpha test performs no write. The
  render core sends a `m_stencil_wclear` flag with every fragment of a clear (the flag travels through mux, scissor and
  broadcast with the data). `StencilClearMerge` sits between the render core and the stencil `StreamFramebuffer`: a
  clear fragment with a partial mask reads the stored byte through the framebuffer read channel, replaces the masked
  bits and writes the byte; every other write passes (any set strobe bit writes the merged byte, a zero strobe writes
  nothing). `CommandParser` does not take the triangle fast path while the stencil test is active
  (`serializeTriangles`), and after a clear that selects the stencil buffer, or a triangle while the stencil test is
  active, the next command waits until no pixel is in the pipeline and the stencil buffer reports no pending write
  (`stencilWritesPending`, upstream `active`). `pixelInPipeline` alone ends when the fragment is handed to the write
  path, before the memory has acknowledged it. The clear
  scan takes `EXACT_SCAN` (below). A clear that selects the stencil buffer also does not start until no pixel is in the
  pipeline and the stencil buffer has no write pending (`framebufferClearMayStart` in the render core), because a partial
  mask clear reads the stored byte and must see the writes of the preceding triangle.
- Default build: `ENABLE_STENCIL_ORDERING` (render core and parser, 0 unless the wrapper builds with `ENABLE_STENCIL=1`)
  gates `serializeTriangles`, the fence and `EXACT_SCAN`; with it unset, and with the stencil buffer disabled, the
  elaboration is the upstream one apart from the scissor change below.

## Clear scan stays inside the framebuffer (EXACT_SCAN)

- File: `RasterIX/FramebufferClear.v` (parameter `EXACT_SCAN`, default 0; the render core sets it to `ENABLE_STENCIL_ORDERING`).
- Patch: `patches/0012-ef-stencil-write-mask.patch`
- Hazard: upstream scans the scissor rectangle as configured. A rectangle that reaches beyond the resolution writes
  pixel indices that wrap into the next row, an empty rectangle still emits one pixel, and a one pixel wide rectangle
  emits one extra pixel in the row after the last. The stencil build clipped such clears to the framebuffer and the
  scissor before this port, and `ef-stencil-mask` checks scissored, empty and unaligned clears.
- Change: with `EXACT_SCAN` the scissor end is cut at the resolution, an empty or fully outside rectangle emits nothing,
  and the last flag of one pixel and one column wide rectangles is exact. With the parameter at 0 the module is clock for
  clock identical to upstream (checked against the upstream module in Verilator).

## Scissor result is applied to framebuffer writes

- File: `RasterIX/RasterIXRenderCore.v`
- Patch: `patches/0012-ef-stencil-write-mask.patch`
- Hazard: upstream 3e2ee5a moved the scissor test into the render core but leaves the `Scissor` strobe output
  unconnected, so out-of-scissor fragments are written. The EF stencil scene relies on the hardware scissor
  (triangles with a larger bounding box than the scissor).
- Change: the scissor pass flag gates the colour, depth and stencil strobes before the fragment broadcast. This also holds
  for the clear, which scans the scissor rectangle.

## Colour byte swap and declared swap wire

- Files: `RasterIX/RasterIX_EF.v`, `RasterIX/RasterIXCoreEF.v`
- Patch: none (the diff of `RasterIXCoreEF.v` is in patch 0007).
- The port `color_byte_swap` swaps the two bytes of every RGB565 pixel on the colour write data and strobes and on the colour
  read data (wrapper CSR `0x08` bit 2). `colorBufferCmdSwapEnableVsync` is declared explicitly; upstream relies on an
  implicit net.

## EF colour writes keep byte strobes

- File: `RasterIX/RasterIXCoreEF.v` (in patch 0007's diff of that file).
- Upstream `3e2ee5a` masks fragment colour writes in the render core, and its EF core then writes the RGB565
  pixel only when every colour component is enabled (`&` of the reduced mask). Before, a partial mask wrote the
  bytes whose components were enabled.
- Change: the EF core drives the write strobes from the reduced per-component strobe, G for the high byte and B
  for the low byte, as the EF did before. A mask without R, G and B still writes nothing.
- Since the colour mask change below, the render core sets every component's strobe when any of red, green and
  blue is enabled, so the two byte strobes of a pixel are always equal and a partial mask no longer writes one
  byte. The EF core's wiring is unchanged.

## Upstream changes of 3e2ee5a that replace local changes

- `FramebufferWriterClear.v`, `FramebufferScissor.v`, `FramebufferWriterStrobeGen.v` and
  `InternalFramebufferScissorFunc.vh` are gone upstream (clear and scissor moved into the render core as
  `FramebufferClear.v`, `Scissor.v`); the former stencil clear logic is re-applied as described above.
- The `write_pending` outputs of `FramebufferPacker`, `FramebufferAdapter`, `Coalescer` and `CoalesceAddrGen` are replaced by the upstream
  `active` outputs (with `TRACK_WRITE_RESPONSES`); `StreamFramebuffer` carries no local change.
- `Float/rtl/float/ValueTrack.v` initialises `valueInPipeline` upstream (Float 83485654); the local file equals it.
- `TextureCacheDirectMappedContext.v`: upstream now reads the cache memory through a registered output for one slot.
  Patch 0011 already did this for two slots, so the upstream edit of that file is not taken.
- `StreamConcatFifo.v`, `TextureCacheDirectMapped.v`: the upstream `OPT_READ_BYPASS` and full-flag changes are taken on top of
  patches 0008 and 0011.
- Cost of the move, 2026-12-04 stencil builds of master `75648628` (old pin with patches 0001 to 0017) against
  this tree, same strategies (Vivado 2018.3). The C28 row is the final tree; the E7M row was built one commit
  earlier, before the stencil fence between triangles (a parser condition, 2 LUTs in the C28 build):

  | Build | LUTs | Registers | Slices | DSPs | Block RAM | `clk_fpga_0` setup | Overall setup |
  | --- | --- | --- | --- | --- | --- | --- | --- |
  | C28 old pin | 33,969 | 46,265 | 12,887 (96.89%) | 85 | 77.5 | 0.208 ns | 0.208 ns |
  | C28 `3e2ee5a` | 33,531 | 45,608 | 12,908 (97.05%) | 83 | 79 | 0.203 ns | 0.156 ns |
  | E7M old pin | 34,081 | 46,265 | 12,940 (97.29%) | 85 | 77.5 | 0.180 ns | 0.180 ns |
  | E7M `3e2ee5a` | 33,434 | 45,608 | 12,860 (96.69%) | 83 | 79 | 0.201 ns | 0.201 ns |

  The RasterIX instance goes from 12,652 to 12,125 LUTs, 13,666 to 13,009 registers, 66 to 64 DSPs and 5 to 8
  RAMB18 (C28); LUT memory drops from 2,708 to 2,577. The slice count barely moves. The C28 overall slack is set
  by the 150 MHz pixel clock, which this change does not touch.

## Rasterizer: outside walk shortcut and out-of-width pixel drop (fixed-point interpolation only)

- Files: `RasterIX/Rasterizer.v` and `RasterIX/RasterIXRenderCore.v`.
- Patches: `patches/0013-rasterizer-outside-walk-shortcut.patch` (`Rasterizer.v`), then
  `patches/0014-rasterizer-drop-out-of-width-pixels.patch` (`Rasterizer.v`, applies on top of 0013). Both reverse-apply
  to the upstream `Rasterizer.v`. The `defparam` in `RasterIXRenderCore.v` is part of `patches/0012-ef-stencil-write-mask.patch`,
  which holds the whole diff of that file.
- Hazard: after a row the edge walker steps one pixel per clock in both directions even when every pixel it
  visits is provably outside the triangle. A row that has no pixel, or whose pixels lie on the other side of the
  start position, makes `SEARCH_LEFT_EDGE` sweep to `bbEnd`, turn, and `SEARCH_RIGHT_EDGE` sweep back. Every one
  of those steps is a stream beat, a pipeline slot and a clock.
- Change: new parameter `ENABLE_OUTSIDE_WALK_SHORTCUT` (module default 0: with it unset the walk is clock-for-clock
  identical to upstream). When set, an
  edge function with `wIncX <= 0` that is outside at the current x (`rightClear`) proves that nothing at
  `x' >= x` is inside, because W only falls towards the right; `wIncX >= 0` gives `leftClear` towards the left.
  `SEARCH_LEFT_EDGE` and `WALK_OUT` that see `rightClear` continue as `SEARCH_RIGHT_EDGE` from the current x
  instead of sweeping to `bbEnd` and back; `SEARCH_RIGHT_EDGE` that sees `leftClear` ends the row with the
  existing `Y_INC` instead of walking to `bbStart`. No new command reaches the interpolators.
- Exactness: the proof is used only when every `|wIncX| < 2^(30 - X_BIT_WIDTH)` (static, checked at
  `RASTERIZER_INIT`) and all three W registers are inside +-2^30 (checked every clock), so no W can wrap within
  the `2^X_BIT_WIDTH - 1` steps x can take; a malformed bounding box (`bbEnd.x <= bbStart.x`) falls back to the
  original walk. Emitted pixels, their order, `tkeep`/`tlast` and every interpolated attribute at each pixel are
  unchanged (fixed-point interpolation adds modulo 2^32, so a skipped excursion that returns to its start, or a
  row that ends where it stands, leaves the same values). The float interpolator is not associative, so
  `RasterIXRenderCore` sets the parameter itself (`defparam rasterizer.ENABLE_OUTSIDE_WALK_SHORTCUT`) only for
  `ENABLE_RASTERIZER_FLOAT_INTERPOLATION == 0` and `LINE_MODE == 0`; every other configuration keeps the upstream
  walk. `RasterIXRenderCore` and `RasterIXCoreEF` default the float parameter to 1, which leaves the shortcut off.
  The ZZ9000 renderer turns it on: `rtl/zz9k_rix/zz9k_rasterix.v` instantiates `RasterIX_EF` with
  `ENABLE_RASTERIZER_FLOAT_INTERPOLATION(0)` (`RasterIX_EF` and `RasterIX_IF` also default it to 0), so every
  `zz9k_rasterix` build, with or without stencil, runs the shortcut and the pixel drop below.
- Out-of-width pixels (patch 0014): with the parameter set, a pixel beat at `x >= xResolution` (only possible for a
  descriptor whose `bbEnd.x` exceeds the framebuffer width, e.g. built by `rix_setup_triangle` with a NULL scissor)
  is emitted as a non-pixel beat (`m_rr_tpixel` low). Stepping, commands and the tlast flush beat are unchanged, so
  the interpolators see the same stream. Upstream emits such a beat with the previous in-range `m_rr_tindex` (the
  index only updates while `x < xResolution`) and, unless the scissor feature is on and stops it, writes there;
  which pixel that is depends on the walk and on the preceding triangle, so it cannot be kept exact. Non-pixel
  beats never reach the texture, depth/colour read or write stages. Descriptors with `bbEnd.x <= xResolution`
  are unaffected. With the parameter at 0 `pixelWidthOk` is constant 1 and nothing changes.
- Timing: the walk logic sits in the clock-sensitive rasterizer path and the result depends on placement and
  routing. The constraints are unchanged and the release floors stay at 0.100 ns for runtime pixel and overall
  setup (0.000 ns hold), checked by the `TIMING_GATE` lines of the Vivado 2018.3 run. Patch 0013 alone failed the
  default implementation (overall setup 0.063 ns) and passed with `ExtraTimingOpt` placement and `Explore`
  routing (overall 0.112/0.051 ns, runtime pixel 0.143/0.051 ns setup/hold). With patch 0014 the same two
  directives gave overall +0.079 ns and failed; rerouting the identical synthesized checkpoint with the earlier
  qualified routed checkpoint as the incremental reference (default placement, `Explore` routing) passed at
  overall and runtime pixel 0.212 ns setup, 0.016 ns hold, i2s 1.099 ns. A build of this RTL needs one of these
  implementation recipes; the plain flow is not known to meet the floor.
- Verification: `test/rasterix_walk/run.sh` (Verilator, real `AttributeInterpolatorX`, random back-pressure,
  seeded synthetic descriptors only; the upstream `Rasterizer.v` it compares against is rebuilt from the vendored one
  by reverting patches 0014 and 0013). `XRES_MODE=1 test/rasterix_walk/run.sh` runs the focused set of raw
  out-of-width descriptors.

## Texture wrap: mirrored repeat and clamp to border

- Files: `RasterIX/RegisterAndDescriptorDefines.vh`, `TextureSampler.v`,
  `TextureMappingUnit.v`.
- Patch: `patches/0015-texture-wrap-mirror-border.patch` (`TextureSampler.v`; the diffs of `TextureMappingUnit.v` and
  `RegisterAndDescriptorDefines.vh` are in patches 0017 and 0016, which hold the whole file diffs)
- Hazard: the TMU had one clamp bit per axis, so a texture using
  `GL_MIRRORED_REPEAT` or `GL_CLAMP_TO_BORDER` had to be drawn by the CPU.
- Change: texture-config bits 16 and 17 select mirrored repeat on S and T,
  bits 18 and 19 clamp to border. Mirror applies when the axis clamp bit is
  clear: a tap coordinate with an odd integer part has its 15 fraction bits
  inverted, which maps texel `i` of `n` to `n - 1 - i` at every mip level.
  Border applies when the clamp bit is set: `TextureSampler` flags each of the
  four taps whose coordinate lies outside [0, 1) and `TextureMappingUnit`
  carries the flags with the filter weights and replaces a flagged tap's
  stored texel with zero before format unpack. A border tap therefore reads as
  (0, 0, 0, 1) from RGB565 storage and (0, 0, 0, 0) from RGBA4444 and
  RGBA5551. Wrapping is decided per tap in the unwrapped texel grid and the
  bilinear weights are those of the unwrapped coordinate, as GL defines.
- Default behaviour: with bits 16-19 clear, every address, weight and texel is
  that of the tree before this patch. Firmware sets the bits only when the
  wrapper's CSR `0x58` reports `WRAP` (see `rtl/zz9k_rix/README.md`).
- Timing: the tap coordinates (the coordinate plus or minus half a texel, or
  plus one texel without filtering) are added in the first stage, where the
  LOD offset is computed, and registered. The second stage only wraps,
  shifts and adds the level offset. With the adders there too, the path from
  the coordinate to the texel address had 18 logic levels and was the worst
  `clk_fpga_0` path of the E7M build of the TexEnv argument stage (0.086 ns in the timing gate, under the
  0.100 ns floor).
  The sampler is still two cycles deep.
- Verification: `test/rasterix/run_texture_sampler_wrap_sim.sh` (Verilator)
  compares the four tap addresses and border flags of `TextureSampler` with
  GL's texel-index rules for repeat, clamp to edge, mirrored repeat and clamp
  to border on each axis, nearest and linear, sizes 2 to 256 and mip levels 0
  to 2, including the coordinates on either side of every period edge.

## TMU level clamps and LOD bias

- Files: `RasterIX/LodCalculator.v`, `PixelPipeline.v`,
  `RasterIXRenderCore.v` (diff in patch 0012), `RegisterAndDescriptorDefines.vh`,
  `RegisterBank.v`, `TextureMappingUnit.v` (diff in patch 0017).
- Patch: `patches/0016-tmu-lod-clamp-bias.patch`
- Hazard: the TMU chose the mip level from the texel step alone, so a texture
  with a base or maximum level, minimum or maximum LOD, or an LOD bias had to
  be drawn by the CPU.
- Change: render-config registers 19 and 20 (`TMU0_TEXTURE_LOD`,
  `TMU1_TEXTURE_LOD`; the bank grows from 19 to 21 registers) hold an enable
  bit, minimum and maximum level and a bias as an 8-bit mantissa `m` and a
  signed 6-bit exponent `e` (2^b = 2^e * m / 128). A bias adds to log2 of the
  step, so it enters level selection as a scale of the step before the
  threshold compare; no log2 unit is needed. The step keeps every bit of the
  coordinate difference (2^-15 texel) instead of half a texel, so a positive
  bias still selects the right level for a strongly magnified texture whose
  step is a small fraction of a texel. The second stage multiplies the larger
  step by `m`, the third finds the leading one `p` of the product `X` and
  takes `p - 2 + X[p - 1]` (floor of log2(X / 3)), adds `e - 20` and clamps
  to the minimum and maximum level. Without mipmapping the level is the minimum
  level. Every unbiased threshold is a whole number of half texels, so with
  the register disabled (`m` 128, `e` 0, levels 0 to 15) the selection
  equals the half-texel table it replaces.
- Default behaviour: the registers start at zero, so the enable bit is clear
  until firmware writes it, and the TMU selects levels as before. In
  hardware every bank register already configures to zero; `RegisterBank`
  now also initialises them in simulation, where an unwritten register 19
  read as unknown and stalled the texture reader in the capture replays. The
  extra register stage makes the TMU fourteen cycles deep; the
  handshake-driven pipeline sees nothing else. Firmware writes the registers
  only when the wrapper's CSR `0x58` reports `LOD`.
- Verification: `test/rasterix/run_lod_calculator_sim.sh` (Verilator) checks
  400,000 random steps and texture sizes: with no bias and no clamp against
  the previous half-texel table, and with random biases from -20 to +20 and
  random clamps against an integer reference that compares
  `step * m * 2^e` with `3 * 2^(k + 20)` for each level `k`, the step taken
  exactly from the coordinate difference.

## TMU: registered border texels

- Files: `RasterIX/TextureMappingUnit.v`.
- Patch: `patches/0017-tmu-register-border-texels.patch` (whole file diff, which includes the border handling of patch 0015 and the LOD plumbing of patch 0016)
- Hazard: patch 0015 put the border select between the block RAM of
  `textureReadConcat` and the multipliers of `texFilter`. Once patch 0016
  carried the full texel step, a C28 build placed that path at 0.009 ns
  setup slack, under the 0.100 ns floor of the timing gate.
- Change: the border-zeroed raw texels, the sub-texel coordinates and the
  colours and user data that travel with them are registered before format
  unpack. The stage runs on the filter's clock enable like the rest of the
  pipeline, and its valid bit resets. The TMU becomes fifteen cycles deep.
- Default behaviour: every texel, weight and colour is the one before this
  patch, one cycle later.
- Verification: the capture replays in `test/rix_xsim/README.md` and
  `run_tp_scenes.py --expect refs/frames.sha256`.
- Cost of patches 0015 to 0017 together, 2026-12-03 stencil builds of
  master `a2997c41` against this branch, same strategies (Vivado 2018.3):

  | Build | LUTs | Registers | Slices | DSPs | `clk_fpga_0` setup | Overall setup |
  | --- | --- | --- | --- | --- | --- | --- |
  | C28 master | 34,069 | 46,175 | 12,940 (97.29%) | 84 | 0.316 ns | 0.161 ns |
  | C28 patched | 33,969 | 46,265 | 12,887 (96.89%) | 85 | 0.208 ns | 0.208 ns |
  | E7M master | 34,128 | 46,179 | 12,952 (97.38%) | 84 | 0.206 ns | 0.206 ns |
  | E7M patched | 34,081 | 46,265 | 12,940 (97.29%) | 85 | 0.180 ns | 0.180 ns |

  In the C28 build TMU0 grows from 1,655 to 1,727 LUTs, 1,623 to 1,757
  registers and 32 to 33 DSPs. `lodCalculator` grows from 80 to 143 LUTs and
  from 23 to 52 registers and takes the DSP for the mantissa product;
  `textureSampler` goes from 445 to 433 LUTs. Block RAM stays at 77.5 tiles,
  and the device LUT and slice totals move by placement noise. Both patched
  images pass the timing gate. In both, as in the C28 master build, the worst
  `clk_fpga_0` path runs from register 12 of the render-config bank into the
  texture-environment multiplier, which these patches do not change.

## TexEnv: argument stage, DOT3 rounding, combine3 and ZERO sources

- Files: `RasterIX/TexEnv.v`, `ColorMixerSigned.v`, `RegisterAndDescriptorDefines.vh`, `RegisterBank.v` (bank size),
  `TextureMappingUnit.v`, `PixelPipeline.v`, `RasterIXRenderCore.v`.
- Patch: `patches/0018-texenv-dot3-combine3.patch` (`ColorMixerSigned.v` and the whole diff of `TexEnv.v`); the
  register plumbing is in the file diffs of patches 0012 (`RasterIXRenderCore.v`), 0016 (`PixelPipeline.v`,
  `RegisterAndDescriptorDefines.vh`) and 0017 (`TextureMappingUnit.v`).
- Hazard: `ColorMixerSigned` rounds each (x0 - 0.5) * (x1 - 0.5) product (with a bias of one 8-bit step towards
  positive) before `TexEnv` sums the three and multiplies by four, so DOT3 is off by up to 12 steps: two arguments
  of (128, 128, 128) give 12 where GL gives 0. The ATI combine3 functions and ZERO or ONE sources next to a live
  `GL_CONSTANT` had no encoding: the combine fields are three bits with all eight values taken, and the source
  fields select only texture, constant, primary or previous colour.
- Change: (1) DOT3 loads (2 * x - 255) for both arguments of each channel, which are exact nine-bit values, and
  `ColorMixerSigned` reports the unrounded sum of the three products (`rgbProductSum`, registered with
  `mixedColor`). The last stage scales it, divides by 255 with (y + 1 + (y >> 8)) >> 8 for y = scaled + 127,
  exact below 255 * 256, and saturates above, so the result is GL's value rounded half up, as the CPU renderer
  computes it. (2) Render-config registers 21 and 22 (`TMU0_TEX_ENV_EXT`, `TMU1_TEX_ENV_EXT`; the bank grows from 21
  to 23 registers) carry a combine3 function for RGB and for alpha, which replaces the TEX_ENV function as
  (x0 * x2) + (x1 * 1.0), (x0 * x2) + ((x1 - 0.5) * 1.0) or (x0 * x2) + (x1 * -1.0) on the existing multipliers,
  and a ZERO bit per argument that replaces the selected source with zero before the operand. (3) The source and
  operand selection is registered in a stage of its own in front of the combine-function stage. Before, a texel
  went from the texture-config register through format unpack, source, operand and function muxes into the DSP
  inputs in one clock: the worst `clk_fpga_0` path of the #369 and #370 builds. `TexEnv` is five cycles deep
  instead of four and the TMU sixteen; the handshake-driven pipeline sees nothing else. (4) `PixelPipeline`
  registers the configuration words of both TMUs once before the TMUs. The command parser applies a
  render-config write only while no fragment is in the pipeline, so no fragment sees the cycle of delay. With
  (3) alone, the worst E7M `clk_fpga_0` path started at the same texture-config register and ran through its
  148-load net into the texel address adders of `TextureSampler` (0.032 ns setup, under the 0.100 ns floor).
- Default behaviour: register 21 is zero after configuration, and every function except DOT3 computes what it did
  before, one cycle later. DOT3 results change: they are now exact. Firmware routes DOT3 and writes register 21
  only when the wrapper's CSR `0x58` reports `COMBINE` (see `rtl/zz9k_rix/README.md`).
- Verification: `test/rasterix/run_texenv_combine_sim.sh` (Verilator) streams fragments under random
  back-pressure through every combine function, combine3 function and ZERO mask with random sources, operands
  and scales, and over a grid of DOT3 arguments with every scale, against an integer model (51,270 fragments,
  including the (128, 128, 128) vector). Deliberate mutations of the DOT3 rounding, the product sum, a combine3
  sign, a combine3 alpha function and the ZERO gating each fail it. `run_texenv_modulate_sim.sh` still passes,
  and so does `run_tp_scenes.py --expect refs/frames.sha256`.
- Cost, 2026-12-04 stencil builds of this tree against the `3e2ee5a` builds of #370, same strategies
  (Vivado 2018.3); the rows include the sampler change of patch 0015 above:

  | Build | LUTs | Registers | Slices | DSPs | Block RAM | `clk_fpga_0` setup | Overall setup |
  | --- | --- | --- | --- | --- | --- | --- | --- |
  | C28 `3e2ee5a` | 33,531 | 45,608 | 12,908 (97.05%) | 83 | 79 | 0.203 ns | 0.156 ns |
  | C28 this tree | 33,769 | 46,076 | 12,790 (96.17%) | 83 | 79 | 0.231 ns | 0.167 ns |
  | E7M `3e2ee5a` | 33,434 | 45,608 | 12,860 (96.69%) | 83 | 79 | 0.201 ns | 0.201 ns |
  | E7M this tree | 33,814 | 46,054 | 12,945 (97.33%) | 83 | 79 | 0.243 ns | 0.178 ns |

  The RasterIX instance goes from 12,125 to 12,294 LUTs and from 13,009 to 13,438 registers (C28); DSPs stay at
  64. In both builds the overall slack is set by the 150 MHz pixel clock, and the worst `clk_fpga_0` path lies in
  the rasterizer (edge-function and position registers), which this patch does not touch.

## LA88 texel format

- Files: `RasterIX/TexelColorUnpack.v`. The format constant is in
  `RegisterAndDescriptorDefines.vh`, which belongs to patch 0016.
- Patch: `patches/0019-texel-la88.patch` (the whole diff of `TexelColorUnpack.v`).
- Change: pixel format 3 unpacks a 16-bit texel as alpha in bits 7:0 and
  luminance in bits 15:8, and replicates luminance into R, G and B. That is
  the byte order `rix_texture.c` writes (little-endian, alpha in the first
  byte) and the order `GetTexel` returns (bit 0 is the first memory byte).
  Formats 0, 1 and 2 are unchanged. A format other than 0, 1, 2 or 3 still
  unpacks as RGBA4444.
- Default behaviour: the wrapper reports bit 4 (`TEXEL_LA`) of CSR `0x58`.
  Firmware sends format 3 only when that bit is set, and only for luminance,
  luminance-alpha and intensity. An image without the bit never sends format
  3, so formats 0-2 unpack as they did before this patch. Bit 3 of the
  capability word is the trilinear capability of the section below.
- Cost: LA88 is still 16 bits, so storage, the page table and the DDR fetch
  width do not change. A native 32-bit texel and a packed 8-bit luminance
  texel do not fit this path. The numbers below are from the current RTL and
  the firmware constants, not from a synthesis run.

  A texel address in `TextureSampler` is a 17-bit index of 16-bit words
  (`ADDR_WIDTH = 17`, "texture word addresses"). `TextureReader` turns that
  into a byte address by appending one zero (`{addr, 1'b0}`,
  `BYTE_ADDR_WIDTH = TEX_ADDR_WIDTH + 1` = 18). 2^18 is 262144 bytes, which
  is `MINIGL_RIX_TEXTURE_VIRTUAL_BYTES` (256 x 256 x 2 x 2): a 256x256 level
  0 is 131072 bytes, and the mip tail uses the other half. The page is 2048
  bytes, so the table has 2^(18-11) = 128 entries. Firmware strides are the
  same 2 bytes (`byte_offset = offset * 2`, and `texture_page_count`
  multiplies the texel end by 2).

  The wrapper cache is 8192 bytes with a 32-byte line (`CACHE_LINE_SIZE` is
  the module default; `TEXTURE_CACHE_SIZE(8192)` and `DATA_WIDTH(64)` are the
  wrapper). A line holds 16 texels. A miss is one INCR of
  `(32 / 8) - 1` = 3, so 4 beats of 8 bytes, 32 bytes. A bilinear sample is
  four texel addresses. The reader loads at most two per command and issues
  another command when more than two are missing. Each miss fetches one
  32-byte line. The four texels are 8 bytes of payload. They sit on two rows,
  so a cold quad that stays inside a line on each row moves 64 bytes, and one
  that crosses a line on both rows moves 128 bytes.

  `TEXEL_WIDTH` 32 doubles the payload (16 bytes for the same four texels)
  and halves the texels in a 32-byte line (8 instead of 16), so the 8192-byte
  cache holds 2048 texels instead of 4096 and the 128-byte quad is the common
  case rather than the line-crossing case. The line fetch stays 32 bytes.
  What doubles in the datapath is the texel port (`m_tc_texel` is
  `2 * TEXEL_WIDTH`), the four reader lanes, the `2 * TEXEL_WIDTH` skid and
  FIFO, the unpack input, and the texels selected out of `TextureBuffer`
  (its memory width stays 64, so a word holds 2 texels instead of 4). The
  cache RAM is sized in bytes (8192, stored twice, once per read slot), so
  it grows only if it is enlarged to hold the same number of texels.
  `TextureBuffer`'s address space is `$clog2(256*256)+1` = 17 bits, 128 KiB,
  which is the 16-bit 256x256 image; a 32-bit 256x256 image is 256 KiB and
  does not fit. The byte address would also need a 2-bit shift, so
  `BYTE_ADDR_WIDTH` becomes 19 and the virtual space becomes 524288 bytes.
  The current 18-bit byte address holds only 65536 of those texels, which is
  exactly one 256x256 level and no mip tail. The hardcoded `{addr, 1'b0}`
  does not become that shift by itself.

  A packed 8-bit luminance texel in the existing 16-bit slot saves nothing:
  the stride, the line and the page table are all 16-bit words. A real
  `TEXEL_WIDTH` of 8 would halve storage (a 256x256 level 0 is 65536 bytes)
  and put 32 texels in a 32-byte line, so the same cache holds 8192 texels
  and a row crosses a line half as often. The fetch unit would still be 32
  bytes. That width does not match the sampler, which counts 16-bit words,
  or the reader, which appends one zero, or the firmware stride of 2. LA88
  keeps the 16-bit word, the 16 texels per line and the 256 KiB virtual
  space, and holds L and A at 8 bits.
- Verification: `test/rasterix/run_texel_unpack_sim.sh` checks all four
  formats, including that a format other than 0-3 still unpacks as RGBA4444.
  The `texel_la` capture replay compares the CPU frame with the xsim frame.
- Measured cost, 2026-12-04 stencil builds against the TexEnv tree (the
  previous section), same strategies (Vivado 2018.3):

  | Build | LUTs | Registers | Slices | DSPs | Block RAM | `clk_fpga_0` setup | Overall setup |
  | --- | --- | --- | --- | --- | --- | --- | --- |
  | C28 TexEnv tree | 33,769 | 46,076 | 12,790 (96.17%) | 83 | 79 | 0.231 ns | 0.167 ns |
  | C28 with LA88 | 33,803 | 46,059 | 12,866 (96.74%) | 83 | 79 | 0.138 ns | 0.138 ns |
  | E7M TexEnv tree | 33,814 | 46,054 | 12,945 (97.33%) | 83 | 79 | 0.243 ns | 0.178 ns |
  | E7M with LA88 | 33,847 | 46,060 | 12,842 (96.56%) | 83 | 79 | 0.580 ns | 0.194 ns |

  The RasterIX instance grows by 38 to 40 LUTs (C28 12,294 to 12,334). Both
  images pass the timing gate; the slack and slice differences are placement
  noise of this size.

## TMU: trilinear filtering

- Files: `RasterIX/LodCalculator.v`, `TextureMappingUnit.v`, `TextureTrilinearJoin.v` (new),
  `RegisterAndDescriptorDefines.vh`.
- Patch: `patches/0016-tmu-lod-clamp-bias.patch` (the whole file diffs of `LodCalculator.v` and
  `RegisterAndDescriptorDefines.vh`) and `patches/0017-tmu-register-border-texels.patch` (the whole file diff of
  `TextureMappingUnit.v`). `TextureTrilinearJoin.v` has no upstream counterpart, like `StencilClearMerge.v`; the IP
  file list `ip_repo/zz9k_rasterix_1.0/core/component.xml` names it in both file sets, without a checksum.
- Hazard: `GL_NEAREST_MIPMAP_LINEAR` and `GL_LINEAR_MIPMAP_LINEAR` mix two mip levels, and `LodCalculator` selected
  one integer level, so both ran on the CPU.
- Change: (1) Bit 30 of the TMU LOD registers (19 and 20) is `TRILINEAR`; it acts with the enable bit 31 and gives
  `LodCalculator` the input `confTrilinear`. (2) `LodCalculator` gains a stage after the biased step: it finds the
  leading one `p` of `X` (the step in 2^-22 texel at mantissa 128) and the seven bits `j` below it. The selection
  of patch 0016 is `p - 2 + X[p - 1] + e - 20`; it is now `p + X[p - 1] + e - 22` over the same bits. The trilinear
  selection is `p + carry + e - 22` with `carry = (j == 127)`, and the weight `m_lodFraction` comes from a 128-entry
  table of 256 * log2(1 + (j + 0.5) / 128): bin 0 is 0, and bin 127 is 0 with the carry, so a step within 1/128 of a
  power of two takes one level instead of two (axis-aligned quads at whole mip ratios are the common case). A level
  below the minimum, a zero step or no mipmapping gives the minimum level, and a level at or above the maximum the
  maximum level, with weight 0 and `m_lodTwoLevels` clear. With `confTrilinear` clear the outputs are the previous
  selection, weight 0 and one level. The valid bits of the module reset now: the fork below holds the module on its
  own output, and an undefined valid bit would hold it for good in simulation. The module is four cycles deep.
  (3) `TextureMappingUnit` forks between `LodCalculator` and `TextureSampler` without a data register. For a
  two-level fragment it presents the same calculator output twice, first with level L and then with L + 1, and holds
  the calculator's `m_ready` low during the first presentation; one flip-flop tells the presentations apart. Each
  token carries its kind (single, first, second) and the weight through the sampler, the reader context FIFO
  (10 bits wider) and the filter. (4) `TextureTrilinearJoin` follows `TextureFilter`: a first token's texel is kept
  and not output; a second token outputs `(a * 256 + (b - a) * w + 128) >> 8` per channel (the rounding of the CPU
  renderer's `mix_texel` for a weight of w / 256), one registered stage; a single token takes the same path with a
  weight of 256. The colours and user data of the fragment travel in a five-deep shift register beside the filter
  and the join instead of through the filter's own delay and a register stage behind the join: the same shift-register
  bits as before plus a few, where registers of the fragment's width would have cost hundreds of flip-flops.
  The TMU is eighteen cycles deep, twenty for a trilinear fragment. (5) The wrapper's CSR `0x58` reports bit 3
  `TRILINEAR`; `VERSION` stays `0x00020004`, since the bit is read, not assumed.
- Default behaviour: bit 30 is clear after configuration, every level, texel and fragment is that of the tree before
  this patch, a few cycles later. Firmware sets the bit only when CSR `0x58` reports `TRILINEAR` and `LOD`.
- Verification: `test/rasterix/run_lod_calculator_sim.sh` (Verilator) checks the level, the weight and the
  second-level flag against a model that takes the logarithm from real arithmetic: 300,000 random steps, biases,
  clamps and texture sizes in trilinear mode, 100,000 steps at and next to powers of two, and the 400,000 checks of
  patch 0016 with the weight and flag required to be 0 (800,000 checks in all). Mutations of one table entry, of the
  first table entry, of the carry, of the maximum-level comparison, of the minimum clamp, of the bias offset and
  of the two-level flag each fail it. `test/rasterix/run_texture_trilinear_join_sim.sh` streams 200,000 fragments
  (single tokens, first and second pairs, bubbles, random back-pressure) through the join against an integer model
  of the mix; mutations of the rounding, of the single weight, of the valid bit of a first token and of the weight
  bits fail it. `run_texenv_combine_sim.sh`, `run_texture_sampler_wrap_sim.sh` and `run_texenv_modulate_sim.sh` still
  pass. The `trilinear` capture scene replays in xsim with every pixel of the six quads within 2 LSB of the CPU
  frame (see `test/rix_xsim/README.md`; the row and column outliers of the earlier tree are gone with the mip-edge
  fix).
  A first xsim run, before the valid bits reset, deadlocked at the first fragment of a draw: the fork's hold input
  was undefined. After the fix `run_tp_scenes.py` (6 jobs, latency 2) passed all 21 scenes and every frame equals
  its digest in `refs/frames.sha256`. Before the rebase onto the mip-edge fix, the `trilinear` scene with random read latency, reordered shared reads
  (`SHARED=1 RAND_LATENCY=6 RAND_SEED=11`, `LATENCY=3`) gives a frame byte-identical to the one at `LATENCY=2`.
- Cost, 2026-12-04 stencil builds of this tree (with LA88) against the LA88 tree, Vivado 2018.3. The C28 row is
  the `ExtraTimingOpt` attempt of `build_timing_sweep.ps1 -Variant zorro3-aga -RasterIX`; the default placement
  left 0.073 ns (an earlier build, before the LA88 rebase) and 0.077 ns of pixel-clock setup, under the 0.100 ns
  floor, in the 150 MHz video formatter. The E7M row uses the default strategies:

  | Build | LUTs | Registers | Slices | DSPs | Block RAM | `clk_fpga_0` setup | Overall setup |
  | --- | --- | --- | --- | --- | --- | --- | --- |
  | C28 LA88 tree | 33,803 | 46,059 | 12,866 (96.74%) | 83 | 79 | 0.138 ns | 0.138 ns |
  | C28 with trilinear (`ExtraTimingOpt`) | 33,750 | 46,320 | 12,663 (95.21%) | 87 | 79.5 | 0.265 ns | 0.208 ns |
  | E7M LA88 tree | 33,847 | 46,060 | 12,842 (96.56%) | 83 | 79 | 0.580 ns | 0.194 ns |
  | E7M with trilinear | 33,809 | 46,318 | 12,927 (97.20%) | 87 | 79.5 | 0.322 ns | 0.157 ns |

  In the E7M build TMU0 holds `lodCalculator` at 485 LUTs (142 in a C28 build of the TexEnv tree), `trilinearJoin` at 36 LUTs, 65 registers
  and 4 DSPs, and the RasterIX instance grows from 12,332 to 12,485 LUTs and from 13,442 to 13,719 registers.
  Device LUT totals move by placement noise of this size. Both images pass the timing gate.
- On the card (A4000/68060, C28 image of this tree) a 16-quad probe at fractional LODs, eight with
  `LINEAR_MIPMAP_LINEAR` and eight with `NEAREST_MIPMAP_LINEAR`, matched the CPU frame within one RGB565 step in
  all 256 samples (see `docs/minigl-module.md`).

## Blend equations

- Files: `RasterIX/ColorBlender.v`, `PerFragmentPipeline.v`, `RegisterAndDescriptorDefines.vh`.
- Patch: `patches/0020-blend-equations.patch` (the whole diff of `ColorBlender.v`, which also holds the nonblocking
  select stage of the former patch 0009). `PerFragmentPipeline.v` is in patch 0012 and
  `RegisterAndDescriptorDefines.vh` in patch 0016, which hold their whole file diffs.
- Hazard: upstream blends only with `GL_FUNC_ADD`. GL 1.4 (and `EXT_blend_minmax`, `EXT_blend_subtract`) adds
  `GL_FUNC_SUBTRACT`, `GL_FUNC_REVERSE_SUBTRACT`, `GL_MIN` and `GL_MAX`, so every draw that blends with one of them
  ran on the CPU. GLBench's Demo Party draws seven such quads a frame (copper bars with `GL_MAX`, dark glass with
  `GL_FUNC_REVERSE_SUBTRACT`), and they cost most of its card CPU time at 1920x1080.
- Change: (1) Bits 11:9 of the `FEATURE_ENABLE` render config are the equation (`BLEND_EQUATION_*`: 0 `ADD`, 1
  `SUBTRACT`, 2 `REVERSE_SUBTRACT`, 3 `MIN`, 4 `MAX`; 5 to 7 add). The register already reaches the fragment
  pipeline, so no register or command word is added. (2) `ColorBlender` inlines the two stages of `ColorMixer`
  (products, then the sum) and keeps its formula for the sum, `(A * B + C * D + 255) >> 8` saturated at 255.
  `SUBTRACT` takes `(A * B - C * D + 255) >> 8`, or 0 when `C * D > A * B`, and `REVERSE_SUBTRACT` exchanges the
  two products; the operation travels with the fragment through the product stage. (3) For `MIN` and `MAX` the
  select stage sets A to 1.0, B to the smaller or larger of source and destination per channel and C to zero, so
  the sum gives that value exactly; the factors are not used, as in GL. The module stays three cycles deep and
  `ColorMixer` is unchanged (`ColorInterpolator` still uses it).
- Default behaviour: the bits are zero after configuration, which is `ADD`, and `ADD` computes what it did before:
  `test/rasterix/run_color_blender_sim.sh` run against the previous `ColorBlender` (with an unused equation port
  added) finds no difference in any `ADD` case. The wrapper reports bit 5 (`BLEND_EQUATION`) of CSR `0x58`; firmware
  sets the bits only then, and only while blending is enabled.
- Verification: `test/rasterix/run_color_blender_sim.sh` (Verilator) streams 39,680 fragments with random
  clock-enable gaps through every valid factor pair under `ADD`, `SUBTRACT` and `REVERSE_SUBTRACT`, through `MIN`,
  `MAX`, the unused codes 5 to 7 and blending off, against an integer model. Mutations that compute
  `REVERSE_SUBTRACT` as `SUBTRACT`, swap `MIN` for `MAX`, drop the clamp at zero or drop the rounding constant of a
  difference each fail it. The `blend_equation` capture scene replays in xsim within one RGB565 step of the CPU frame
  except 4 pixels (see `test/rix_xsim/README.md`), and `blended_quad` stays bit-exact. `run_tp_scenes.py --expect
  refs/frames.sha256` (latency 2) passes all 22 scenes; the 21 with a digest render exactly that frame.
- Cost: the timing sweep of `5e064172` (Vivado 2018.3, stencil builds) passed for zorro3-aga (C28) on `Default`
  and for zorro3 (E7M) on `Explore` (`Default` missed the pixel-clock floor at -0.071 ns there). The trilinear rows
  are the E7M and C28 builds of the section above:

  | Build | LUTs | Registers | Slices | DSPs | Block RAM | `clk_fpga_0` setup | Pixel setup | Overall setup |
  | --- | --- | --- | --- | --- | --- | --- | --- | --- |
  | C28 with trilinear (`ExtraTimingOpt`) | 33,750 | 46,320 | 12,663 (95.21%) | 87 | 79.5 | 0.265 ns | | 0.208 ns |
  | C28 with blend equations (`Default`) | 33,983 | 46,352 | 12,939 (97.29%) | 87 | 79.5 | 0.100 ns | 0.177 ns | 0.100 ns |
  | E7M with trilinear | 33,809 | 46,318 | 12,927 (97.20%) | 87 | 79.5 | 0.322 ns | | 0.157 ns |
  | E7M with blend equations (`Explore`) | 33,904 | 46,358 | 12,818 (96.38%) | 87 | 79.5 | 0.261 ns | 0.112 ns | 0.112 ns |

  `ColorBlender` is 212 LUTs, 60 registers and 6 DSPs in both builds, and the RasterIX instance is 12,582 LUTs and
  13,753 registers (C28; 12,485 and 13,719 in the E7M trilinear build). The worst `clk_fpga_0` path of the C28
  build lies in the AXI protocol converter between `S_AXI_HP3` and the interconnect (`axi_interconnect_4`), not
  in RasterIX; the blender's longest path ends at its select-stage registers and comes from the fragment FIFO's
  ready logic, as before.


## Colour mask per component

- Files: `RasterIX/PerFragmentPipeline.v`, `RasterIX/RasterIXRenderCore.v`.
- Patch: `patches/0012-ef-stencil-write-mask.patch`, which holds the whole diffs of both files.
- Hazard: the render core turned the colour mask into one write strobe per component, and the EF core writes the
  RGB565 pixel with two byte strobes: green's for the high byte and blue's for the low byte (see "EF colour writes
  keep byte strobes"). Red, green and blue share those bytes, so a mask that keeps some of them and writes others
  is not exact: with green masked, red was not written either, and with only red enabled nothing was. MiniGL kept
  every draw with such a mask on the CPU; GLBench's `fill.colormask` (green off) and the red/cyan glasses of its
  swarm scene are such draws.
- Change: (1) The per-fragment pipeline keeps the destination colour beside the blend (a three-cycle delay of
  the colour the pipeline already reads) and, in its write-back stage, takes each component the mask disables from
  the destination and each one it enables from the blended or logic-op result. (2) The render core reads the
  destination when blending is on, as before, or when the mask enables some of red, green and blue but not all of
  them. (3) Every component's write strobe is set when any of red, green and blue is enabled, so the pixel is
  written whole or not at all. The alpha bit does not count: RGB565 stores no alpha. RGB565 expands to the
  pipeline's 8 bits by repeating the high bits and narrows by truncation, so a kept component returns to the
  framebuffer unchanged.
- Default behaviour: a mask with red, green and blue all on or all off writes what it did before, and reads the
  destination only when blending is on. Clears do not go through the per-fragment pipeline: one with a partial
  mask now writes the whole pixel instead of the strobe bytes, and MiniGL keeps such clears on the CPU as before.
  The wrapper reports bit 6 (`COLOR_MASK`) of CSR `0x58`; MiniGL sends a partial mask only then.
- Verification: `test/rasterix/run_per_fragment_mask_sim.sh` (Verilator) streams 6,144 fragments with random
  clock-enable gaps through all sixteen masks under blending off, `ONE, ZERO` and `ONE, ONE` adds, `MIN`, `MAX`
  and the `XOR` logic op, against an integer model; the previous `PerFragmentPipeline.v` fails 3,484 of them. The
  `ef-mask` scene (green alone and blue alone over the byte-asymmetric clear) matches its analytic reference, now
  written for kept components, in every pixel, and every scene fails if a colour write has the byte strobes `01`
  or `10`. Under `run_tp_scenes.py --expect refs/frames.sha256` the other 20 scenes with a digest render their
  frames unchanged. The
  `color_mask` capture scene replays within one RGB565 step of the CPU frame (see `test/rix_xsim/README.md`).
- Cost: the timing sweep of `c4f42ed2` (Vivado 2018.3, stencil builds) passed for zorro3-aga (C28) on
  `ExtraNetDelay_high` (`Default`, `Explore` and `ExtraTimingOpt` missed the pixel-clock floor) and for zorro3 (E7M)
  on `Explore`. The blend-equation rows are the builds of the section above:

  | Build | LUTs | Registers | Slices | DSPs | Block RAM | `clk_fpga_0` setup | Pixel setup | Overall setup |
  | --- | --- | --- | --- | --- | --- | --- | --- | --- |
  | C28 with blend equations (`Default`) | 33,983 | 46,352 | 12,939 (97.29%) | 87 | 79.5 | 0.100 ns | 0.177 ns | 0.100 ns |
  | C28 with the colour mask (`ExtraNetDelay_high`) | 33,890 | 46,351 | 12,921 (97.15%) | 87 | 79.5 | 0.467 ns | 0.136 ns | 0.136 ns |
  | E7M with blend equations (`Explore`) | 33,904 | 46,358 | 12,818 (96.38%) | 87 | 79.5 | 0.261 ns | 0.112 ns | 0.112 ns |
  | E7M with the colour mask (`Explore`) | 33,856 | 46,356 | 12,801 (96.25%) | 87 | 79.5 | 0.292 ns | 0.158 ns | 0.158 ns |

  The RasterIX instance is 12,550 LUTs and 13,751 registers in the C28 build (12,582 and 13,753 with blend
  equations): the destination delay costs no measurable logic, and the totals move by placement noise.
