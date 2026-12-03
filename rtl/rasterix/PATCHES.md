# Local RasterIX patches

The files below intentionally differ from those blobs; every other file in `RasterIX`, `Float`, and `3rdParty` remains byte-identical and is checked by `test/rasterix/run.sh`.

## FloatToInt zero-shift rounding

- File: `Float/rtl/float/FloatToInt.v`
- Upstream blob: `f9cb6366`
- Local blob: `523b3b5f`
- Patch: `patches/0001-floattoint-zero-shift-rounding.patch`
- Evidence: real MiniGL gears capture had known fractional primary colours, but the `attr_color` signal was unknown. `shiftSize == 0` selected `number[-1]`; the xsim run then propagated X through pixel output. The patched run produced known primary colour values.
- Synthesis safety: this is a combinational condition within the existing clocked assignment and preserves all `shiftSize > 0` behavior. A no-shift conversion has no discarded rounding bit, so zero is the defined rounding input.

## TexEnv only accepts valid input

- File: `RasterIX/TexEnv.v`
- Upstream blob: `20ee2a24`
- Local blob: `46f98da3`
- Patch: `patches/0002-texenv-gate-select-on-valid.patch`
- Evidence: after the FloatToInt correction, sparse texture-cache response bubbles overwrote TexEnv operand registers with unknown values, even though `m_valid` was delayed from `s_valid`. Real gears capture then failed before framebuffer completion.
- Pipeline semantics: `ce` is `m_ready`, `s_ready` is also `m_ready`, and `m_valid` is `s_valid` delayed four enabled cycles. The SelectColor registers are the stage-0 payload for that valid token. A non-valid transfer has no output token and no payload that may legitimately replace them; gating only prevents payload mutation on bubbles and leaves every valid-cycle datapath unchanged.
- Synthesis safety: this adds `s_valid` to the existing clock enable; it does not change latency, ready propagation, or any valid-cycle expression.

## Texture-reader reset initialization

- File: `RasterIX/TextureReaderContext.v`
- Upstream blob: `3b40bd0e`
- Local blob: `0a0442a8`
- Patch: `patches/0003-texture-reader-reset-all-lanes.patch`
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

- File: `RasterIX/InternalFramebufferCommandHandler.v`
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

- File: `RasterIX/CommandParser.v`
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
- Patch: `patches/0007-ef-zero-extend-framebuffer-addresses.patch`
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
- Upstream blob: `7805a39c`
- Local blob: `f0023cf6`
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
- Upstream blob: `4d72c911`
- Local blob: `1d78b4c2`
- Patch: `patches/0009-colorblender-nonblocking-select-stage.patch`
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
(`rtl/zz9k_rix/zz9k_rasterix.v`).  `FramebufferAdapter` issues only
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
  deep.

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
- Upstream blobs: `fdc43678` (Controller), `3b40bd0e` (Context, before patch
  0003), `442d1348`, `23d476e9`, `084acf24`, `5c0fa312`; local blobs are those
  of the files in this tree.
- Patch: `patches/0011-texture-reader-lane-forwarding.patch` (diff against the
  tree with patches 0001-0010; supersedes the lane reset of patch 0003, which the
  new `TextureReaderContext.v` keeps).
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

- Files: `RasterIX/CoalesceAddrGen.v`, `Coalescer.v`, `CommandParser.v`,
  `FramebufferAdapter.v`, `FramebufferPacker.v`, `FramebufferWriterClear.v`,
  `PerFragmentPipeline.v`, `RasterIXCoreEF.v`, `RasterIXRenderCore.v`,
  `StencilOp.v`, `StreamFramebuffer.v`
- Blobs before the patch (this tree with patches 0001-0011) and after:
  `6bf42072`/`4d18323c`, `658d2440`/`731133a9`, `0af3b9ea`/`7052c829`,
  `b3dbebe1`/`42cade5f`, `d47e0802`/`23af98b0`, `f719e052`/`00bbd009`,
  `44597853`/`043fa7a5`, `b5f216db`/`c5d1ab8c`, `90f98b4f`/`a12e6739`,
  `8ca44eb2`/`765f50b0`, `5eac15ca`/`965d68d5`, in the order of the files.
- Patch: `patches/0012-ef-stencil-write-mask.patch`
- Hazard: the EF core treated a stencil byte as one unit: its write mask was
  a single on/off bit per byte, so GL `glStencilMask` and a masked
  `glClear(GL_STENCIL_BUFFER_BIT)` could not be honoured per bit. The fragment stage
  read the old stencil value before the previous triangle's write reached DDR,
  and `applied` for a clear could rise before the clear's writes were visible.
- Change: the fragment stage merges the selected stencil operation's result
  with the old nibble fetched for that fragment. Only the configured
  write-mask bits change; a zero mask, KEEP, or a failed alpha test performs
  no write. The stencil clear clips to the framebuffer and scissor. A partial
  clear reads the affected bytes through the stencil reader and merges before
  packing; a full mask writes directly and a zero mask is a no-op. One byte
  still represents each stencil pixel and only the low four bits are used.
  The stencil `StreamFramebuffer` acknowledges a command only after the
  packer, the coalescer and the AXI write-response channel have drained
  (`write_pending` outputs on `FramebufferPacker`, `FramebufferAdapter`,
  `Coalescer` and `CoalesceAddrGen`), and `CommandParser` does not take the
  triangle fast path while stencil tests are active
  (`serializeTriangles`).
- Default build: `RasterIXRenderCore` gets `ENABLE_STENCIL_ORDERING` (0 unless
  the wrapper builds with `ENABLE_STENCIL=1`) and `StreamFramebuffer` gets
  `STENCIL_BITS` (0 except on the stencil buffer instance).
  `FramebufferWriterClear` keeps the previous scan and
  completion logic in a `legacy` generate branch for every buffer that is not
  the stencil buffer (`STENCIL_CLEAR=0`), so the colour and depth clears, the
  stencil-disabled elaboration and the `serializeTriangles` input (tied low)
  keep the behaviour of the tree before this patch. The new `write_pending`
  outputs are unused then.

## Rasterizer: outside walk shortcut and out-of-width pixel drop (fixed-point interpolation only)

- Files: `RasterIX/Rasterizer.v` (upstream blob `e4b674ec`; local blob `6a87d891` after patch 0013, `d5b77cd3` after
  patch 0014) and `RasterIX/RasterIXRenderCore.v` (local blob before `a12e6739`, after `6c7aeb4a`).
- Patches: `patches/0013-rasterizer-outside-walk-shortcut.patch` (both files), then
  `patches/0014-rasterizer-drop-out-of-width-pixels.patch` (`Rasterizer.v`, applies on top of 0013).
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
  `RASTERIZER_ENABLE_FLOAT_INTERPOLATION == 0` and `LINE_MODE == 0`; every other configuration keeps the upstream
  walk. `RasterIXRenderCore` and `RasterIXCoreEF` default the float parameter to 1, which leaves the shortcut off.
  The ZZ9000 renderer turns it on: `rtl/zz9k_rix/zz9k_rasterix.v` instantiates `RasterIX_EF` with
  `RASTERIZER_ENABLE_FLOAT_INTERPOLATION(0)` (`RasterIX_EF` and `RasterIX_IF` also default it to 0), so every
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
  `TextureMappingUnit.v`. Upstream blobs `ca565326`, `58dc15c9`, `604b3ccc`;
  local blobs `66aea9fd`, `feaa79ad`, `3da1a3ab`, in the order of the files.
- Patch: `patches/0015-texture-wrap-mirror-border.patch`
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
- Verification: `test/rasterix/run_texture_sampler_wrap_sim.sh` (Verilator)
  compares the four tap addresses and border flags of `TextureSampler` with
  GL's texel-index rules for repeat, clamp to edge, mirrored repeat and clamp
  to border on each axis, nearest and linear, sizes 2 to 256 and mip levels 0
  to 2, including the coordinates on either side of every period edge.

## TMU level clamps and LOD bias

- Files: `RasterIX/LodCalculator.v`, `PixelPipeline.v`,
  `RasterIXRenderCore.v`, `RegisterAndDescriptorDefines.vh`,
  `RegisterBank.v`, `TextureMappingUnit.v`. Blobs after patch 0015 and after
  this patch: `d1c64522`/`cc0362dd`, `1762a567`/`4c6abb6b`,
  `6c7aeb4a`/`15f669cd`, `66aea9fd`/`04132617`, `de990b25`/`201a9023`,
  `3da1a3ab`/`34bd7cba`, in the order of the files.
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

- Files: `RasterIX/TextureMappingUnit.v` (blob `34bd7cba` after patch 0016,
  `a85c92b0` after this patch).
- Patch: `patches/0017-tmu-register-border-texels.patch`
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
