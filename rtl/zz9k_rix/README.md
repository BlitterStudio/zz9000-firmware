# RasterIX EF hardware contract

Zorro III release images include the external-framebuffer RasterIX EF renderer.
Other release images do not instantiate RasterIX or alter its ports. The
renderer is a 100 MHz FCLK0, one-TMU RGB565/Z16 core with a 64-bit AXI memory
master on its own PS port, HP3. HP0 carries scanout, HP1 MNTZorro and
capture, and audio TX/RX share an interconnect on HP2.

## Discovery and CSR (`0x83c60000`)

Firmware MUST read `IDENTITY` before any other access and require `RIX1`.
`CONTROL.ENABLE` MUST be set before committing a FIFO packet.  This CSR has no
separate command-buffer descriptor engine, completion queue, or interrupt.

| Offset | Name | Description |
| --- | --- | --- |
| `0x00` | `IDENTITY` | `0x52495831` (`RIX1`) |
| `0x04` | `VERSION` | `0x00020005` (EF FIFO transport). Minor 1 added `DBG_BUSY_CYCLES`, minor 2 `CONTROL.COLOR_SWAP`, minor 3 the `TEXTURE` capability, minor 4 its `COMBINE` bit, minor 5 `CLOCK`. `TEXEL_LA` is bit 4 of the `TEXTURE` register, not of this word. |
| `0x08` | `CONTROL` | bit 0 `ENABLE`; bit 1 W1P renderer soft reset; bit 2 `COLOR_SWAP`, swap the two bytes of every RGB565 colour-buffer access.  Reset discards in-flight renderer state; firmware MUST reset the FIFO separately before reuse. |
| `0x0c` | `STATUS` | bit 0 enabled; bit 1 idle; bit 2 renderer busy; bit 3 triangle active; bit 4 rasterizer stall; bits 15:8 outstanding writes; bits 23:16 outstanding reads. |
| `0x10` | `DBG_STREAM` | bit 0 command valid, bit 1 command ready, bit 2 RasterIX response valid, bit 3 response last. |
| `0x14` | `DBG_RESPONSE` | last live RasterIX response word (diagnostic only) |
| `0x18` | `DBG_BUSY_CYCLES` | renderer clocks while enabled and not idle; cleared by soft reset |
| `0x38` | `DBG_AW` | accepted memory write addresses since reset |
| `0x3c` | `DBG_W` | accepted memory write beats since reset |
| `0x40` | `DBG_B` | accepted memory write responses since reset |
| `0x44` | `DBG_AR` | accepted memory read addresses since reset |
| `0x48` | `DBG_R` | accepted memory read beats since reset |
| `0x4c` | `DBG_LAST_AR` | last renderer memory read address |
| `0x50` | `DBG_LAST_ARID` | low 6 bits: last renderer memory read ID |
| `0x54` | `STENCIL` | read-only capability: `0x53544e31` (`STN1`) in a build with the stencil option, 0 otherwise. Writes are ignored. |
| `0x58` | `TEXTURE` | read-only capability bits. Bit 0 `WRAP`: the TMU texture configuration accepts mirrored repeat and clamp to border. Bit 1 `LOD`: render-config register 19 sets mip level clamps and an LOD bias. Bit 2 `COMBINE`: DOT3 rounds once, and render-config register 21 adds the combine3 functions and ZERO sources. Bit 3 `TRILINEAR`: bit 30 of register 19 selects trilinear sampling. Bit 4 `TEXEL_LA`: pixel format 3 is LA88 (luminance in the high byte, alpha in the low byte, unpacked to R=G=B=L). Bit 5 `BLEND_EQUATION`: bits 11:9 of render-config register 0 (`FEATURE_ENABLE`) select the blend equation. Bit 6 `COLOR_MASK`: the colour mask keeps red, green and blue one by one. The register is named after its first bits; bits 5 and 6 are not texture capabilities. Images built before this register read 0. Writes are ignored. |

## Renderer clock

CSR `CLOCK` at `0x5c` reads `0x5243` in bits 31:16. Bit 0 selects Auto
(0, reset default) or Always on (1). Bit 1 reads 1 while the clock is
stopped. Bits 15:2 count restarts modulo 16384, including restarts for
soft reset and Always on. Only bit 0 is writable. Renderer soft reset
preserves the policy and count. Older images lack this register.

Auto stops the 100 MHz renderer clock after 65536 consecutive idle cycles
(about 0.66 ms). The command processor, pixel pipeline and memory requests
must all have drained. A command at the FIFO output restarts the clock
before the FIFO releases its first word. The renderer retains its state.
Reading the CSRs does not wake it. `CONTROL.ENABLE` still controls command
intake independently of clock policy.

## Completion

`STATUS.IDLE` is a liveness/drain observation only.  It is not a frame fence:
the command FIFO can contain a not-yet-started packet and neither a CSR counter
nor an IRQ replaces a rendered-pixel fence.  Firmware MUST use the RasterIX
`MEMSET` fence-pixel convention in a non-scanned row, then poll that RGB565
pixel after cache maintenance.  The renderer's `fb_swapped` acknowledgement is
held high; streams MUST NOT request `OP_FRAMEBUFFER SWAP`.

## Command FIFO (registers `0x83c70000`, data `0x83c80000`)

The command ingress is Xilinx `axi_fifo_mm_s` TX-only, depth 4096 words.  Its
`AXI_STR_TXD` connects directly to RasterIX `s_cmd_axis` (FrameStreamingCore
ST0).  The FIFO is the only command ingress: `zz9k_cmd_fetcher.v` is not
instantiated, and there is no `CMD_ADDR`/`CMD_WORDS`/`CMD_START` protocol.
The FrameStreamingCore either forwards inline words from ST0 to the parser on
ST1 or fetches parser words from DDR through RasterIX's HP3 AXI master; memory
fetch needs no additional top-level port.

The FIFO uses the AXI4 data interface (`C_DATA_INTERFACE_TYPE=1`): its
registers stay on the AXI4-Lite `S_AXI` at `0x83c70000` (GP1 `M08`), while
`TDFD` moves to the AXI4 `S_AXI_FULL` window at `0x83c80000` (GP1 `M09`), which
accepts INCR bursts.  The core decodes `TDFD` by comparing each write's
`AWADDR` with the window base exactly, so every single store and every burst
MUST start at `0x83c80000`; an INCR burst then covers its beats.

| Address | Name | Usage |
| --- | --- | --- |
| `0x83c70000` | `ISR` | W1C FIFO completion/error state; not wired to a PS IRQ |
| `0x83c70004` | `IER` | Leave zero; completion is polled |
| `0x83c70008` | `TDFR` | Write `0xa5` to reset/discard staged TX words |
| `0x83c7000c` | `TDFV` | Vacancy in 32-bit words; reset reserves four words, so maximum is 508 on legacy 512-word cores and 4092 on the 4096-word core |
| `0x83c70014` | `TLF` | Commit packet length in bytes; this starts stream delivery |
| `0x83c80000` | `TDFD` | 32-bit little-endian FIFO word write port (single stores or INCR bursts starting here) |

`rix_drv.h` expresses `TDFD` as offset `0x10000` from the register window.

An inline packet is one complete FrameStreamingCore ST0 sequence: write its
`0x90000000 | payload_bytes` header, unused address word, and parser payload
words to `TDFD`, execute the required ARM barrier, then write the total packet
byte count to `TLF`.  Producers MUST wait until `TDFV` covers the full packet
and never overrun the FIFO.  Firmware samples reset `TDFV`: legacy 512-word
cores retain 248-word payload packets, while the 4096-word core uses up to
4090 payload words plus the two-word header.

A memory-fetch packet contains only two FIFO words:

1. `0xb0000000 | list_bytes` (`out=ST1`, `in=MEM`, byte count in bits 27:0);
2. the exact 32-bit DDR byte address of the parser command list.

The list address and byte count MUST be 64-byte aligned.  The FSC converts the
byte count to 32-bit beats and its linear address generator issues complete
64-byte INCR transfers; a short final transfer would leave unread response
beats.  Consequently lists MUST be padded with parser NOP words to a 64-byte
boundary.  The largest encodable aligned list is `0x0fffffc0` bytes; 16 KiB
ring chunks are a practical software limit, not a hardware limit.  A fetch
envelope is itself a complete FIFO packet, so its `TLF` is exactly 8 bytes.
Multiple envelopes may be queued in order.  The command parser ignores FSC
`TLAST` and retains its command/argument state across envelopes, so an
envelope boundary may split a parser command; ending chunks at command
boundaries is nevertheless RECOMMENDED for diagnostics and independent
validation.

`TLF` MUST equal the bytes written to `TDFD` since the last accepted `TLF`,
header words included.  The FIFO drops any other value and sets `ISR.TSE`
(bit 25); the staged words then never reach RasterIX and every later `TLF`
mismatches too, until `TDFR`.  Firmware reads `ISR` after each `TLF` and
fails the packet on `TSE` or `TPOE` (bit 28).  `TDFR` leaves `ISR` intact, so
enable clears stale error bits (W1C).

Firmware may submit parser words inline or place them in DDR and submit
memory-fetch envelopes.  Inline MMIO and PL330 transport use the `TDFD` data
window; PL330 uses a non-cacheable DDR source with no peripheral handshake.
Firmware MUST first run an integrity/count self-test.  It MUST wait for DMA
completion and only then write `TLF`.  FIFO reset is separate from CSR soft
reset.

The DDR list MUST be visible to HP3 before its envelope is committed.  A
non-cacheable list ring needs only the ordering barrier; a cacheable list MUST
be cleaned to the point of coherency first.  Software MUST NOT overwrite a
ring chunk until an in-order rendered-pixel fence after that chunk has passed.

## EF target rules

EF color and depth buffers are direct DDR render targets and the color target
may be the presented RTG surface: no band binning, `READ`, segment `MEMSET`,
`COMMIT`, or present copy is valid in this contract.  Color is RGB565; depth is
Z16.  Target base addresses and texture pages MUST be 2048-byte aligned, and
surface pitch/extent MUST keep every accessed byte inside the allocated target.
The command stream sets resolution and target addresses, clears with full
color/depth `MEMSET`, and then submits triangles.  A one-TMU lightmapped draw
is two passes: base texture, then lightmap with `ZERO,SRC_COLOR` blending.

Texture configuration bits 16 and 17 select mirrored repeat on S and T, bits
18 and 19 clamp to border.  Mirror applies only on an axis whose clamp bit is
clear and border only on an axis whose clamp bit is set.  Wrapping is applied
to each filter tap at every mip level; a border tap reads the stored texel
value zero, which unpacks to (0, 0, 0, 1) for RGB565 and (0, 0, 0, 0) for
RGBA4444, RGBA5551 and LA88.  An image without the `WRAP` capability ignores bits
16-19 and samples with repeat or clamp to edge, so firmware MUST NOT set them
unless CSR `0x58` bit 0 is set.

Pixel format values are 0 RGBA4444, 1 RGBA5551, 2 RGB565 and 3 LA88. Firmware
sends 3 only when bit 4 is set, and only for a luminance, luminance-alpha or
intensity texture. The storage and DDR cost of a 32-bit texel, which this
image does not implement, is in `rtl/rasterix/PATCHES.md`.

Render-config register 19 (`TMU0_TEXTURE_LOD`, register 20 for TMU1 in a
two-TMU build) sets level clamps and an LOD bias.  Bit 31 enables it; while it
is clear, which is the state after configuration, the clamps and bias do not
apply.  Bits 3:0 are the minimum level, bits 7:4 the maximum level, bits 15:8
a bias mantissa `m` and bits 21:16 a signed bias exponent `e`, so the bias `b`
is given by 2^b = 2^e * m / 128 (`m` from 128 to 255 covers a whole step).
The TMU's texel step `s` is the larger change of the S and T coordinates, in
level-0 texels, between a pixel and its diagonal neighbour.  The selected
level is the largest `k` with `s * 2^b >= 1.5 * 2^(k - 1)`, or 0 when there
is none, clamped to the minimum and maximum level.  Without mipmapping
(min-filter bit clear) the level is the minimum level.  A base level is
expressed as the minimum level.  Firmware MUST NOT write registers 19 and 20
unless CSR `0x58` bit 1 is set: an older image has 19 render-config registers.

With the `TRILINEAR` capability (CSR `0x58` bit 3), bit 30 of register 19 or 20
selects trilinear sampling.  It acts only while bit 31 (enable) is set and
the texture is mipmapped (min-filter bit set).  The TMU forms `X = s * m` (`s`
the texel step in 2^-15 texel, `m` the bias mantissa) and takes the position
`p` of its leading one and the seven bits `j` below it.  The level is
`k = p + e - 22`, which is floor(log2(s * 2^b)).  The weight `w`, in 1/256,
comes from a table of 256 * log2(1 + (j + 0.5) / 128) for the 128 values of
`j`.  The first entry (`j` = 0) is 0 and the last (`j` = 127) is 0 with `k` + 1,
so a step within 1/128 of a power of two takes that one level.  The TMU
samples level `k` and level `k` + 1 with the same filter, bilinear when the
mag-filter bit is set and nearest when it is clear, and outputs for each
channel `a + (b - a) * w / 256` rounded half up, `a` being the texel of
level `k`.  A `k` below the minimum level selects the minimum level, and a
`k` at or above the maximum level selects the maximum level, each with one
sample; so does a step of zero.  The maximum level MUST NOT be above the
last level of the stored chain.  A fragment with two samples occupies the
texture sampler for two cycles.  Because the mag-filter bit also sets the
filter at both levels and for magnification, the setting matches
`GL_LINEAR_MIPMAP_LINEAR` with `GL_LINEAR` magnification and
`GL_NEAREST_MIPMAP_LINEAR` with `GL_NEAREST` magnification.  With bit 30
clear, which is the state after configuration, the TMU selects one level as
described above.  Firmware MUST NOT set bit 30 unless CSR `0x58` bit 3 is set.

With the `COMBINE` capability, the DOT3 functions of the texture environment
(combine RGB 6 `DOT3_RGB` and 7 `DOT3_RGBA`) compute GL's 4 * ((r0 - 0.5) *
(r1 - 0.5) + (g0 - 0.5) * (g1 - 0.5) + (b0 - 0.5) * (b1 - 0.5)) from the
exact products, scale it by the RGB shift and round once, so the result is the
nearest 8-bit value.  An image without the capability rounds each product
before the sum, which can be off by more than ten 8-bit steps: two arguments
of (128, 128, 128) give 12 instead of 0.

Render-config register 21 (`TMU0_TEX_ENV_EXT`, register 22 for TMU1 in a
two-TMU build) extends the environment of register 10 (13 for TMU1).  Bits
1:0 replace the RGB combine function and bits 3:2 the alpha function when
nonzero: 1 is `MODULATE_ADD_ATI` (arg0 * arg2 + arg1), 2
`MODULATE_SIGNED_ADD_ATI` (arg0 * arg2 + arg1 - 0.5) and 3
`MODULATE_SUBTRACT_ATI` (arg0 * arg2 - arg1).  Bits 6:4 make RGB arguments
0 to 2 read zero instead of their source, and bits 9:7 do the same for the
alpha arguments; the operand still applies, so `ONE_MINUS_SRC_COLOR` or
`ONE_MINUS_SRC_ALPHA` of such an argument is one.  The register is zero after
configuration, which leaves the environment of register 10 unchanged.
Firmware MUST NOT write registers 21 and 22 unless CSR `0x58` bit 2 is set:
an older image has fewer render-config registers.

With the `BLEND_EQUATION` capability (CSR `0x58` bit 5), bits 11:9 of
render-config register 0 (`FEATURE_ENABLE`) select the blend equation while
blending is enabled: 0 `ADD`, 1 `SUBTRACT`, 2 `REVERSE_SUBTRACT`, 3 `MIN`, 4
`MAX`; 5 to 7 act as `ADD`. One equation applies to all four channels. With
the source term `S = s * sf` and the destination term `D = d * df`, in 8-bit
fixed point (255 is 1.0), `ADD` gives `min(255, (S + D + 255) >> 8)` as
before, `SUBTRACT` gives `(S - D + 255) >> 8`, or 0 when `D > S`, and
`REVERSE_SUBTRACT` the same with `S` and `D` exchanged. `MIN` and `MAX` give
the smaller or the larger of `s` and `d` per channel and ignore the factors,
as GL does. The field is zero after configuration, which is `ADD`. An image
without the capability ignores the bits and always adds, so firmware MUST NOT
set them unless CSR `0x58` bit 5 is set.

With the `COLOR_MASK` capability (CSR `0x58` bit 6), a colour mask in the
fragment pipeline register that enables some of red, green and blue but not
all of them makes the render core read the destination, as for blending. The
fragment pipeline then keeps the destination's value in every component the
mask disables and the pixel is written whole. The alpha bit does not count,
since RGB565 stores no alpha. A clear does not go through the fragment
pipeline and writes its colour to the whole pixel whenever any of red, green
and blue is enabled. An image without the capability writes the bytes of the
RGB565 pixel whose strobe component is enabled (green for the high byte, blue
for the low byte), which is exact only when red, green and blue are all on or
all off.

A build with the stencil option (`--rasterix-stencil`, see `BUILD.md`) also
accepts a stencil target: one byte per pixel, `width` bytes per row, in the
same row order as the colour target.  Its base address
(`RIX_REG_STENCIL_BUFFER_ADDR`) follows the 2048-byte alignment rule.  Only the
low four bits of a byte are a stencil value; the renderer reads them and writes
the upper four bits as zero.  The stencil write mask applies per bit, both to
fragment writes and to the `MEMSET` stencil clear, which is clipped to the
framebuffer and the scissor.  A zero mask suppresses the write.  Firmware MUST
read CSR `0x54` and require `0x53544e31` before it enables the stencil test: a
build without the option has no stencil buffer.

`XACPCommandReadCredit.v` is GPL-3.0-or-later and is installed in front of
every RasterIX crossbar read port: port 0 command-list reads, ports 1-3
colour/depth/stencil, and ports 4-5 the two TMUs.  All six ports arbitrate
through one AXI crossbar output dedicated to HP3; the crossbar permits at most
eight issued reads.  Each port reserves response space for a complete burst
before its AR is issued and accepts R unconditionally, so one client cannot
stall the single shared response channel behind it.  Reservation depths are
64 beats for command lists, 16 for each framebuffer port, and 32 for each TMU.
Framebuffer writes present W together with AW.  These credits protect both
inline and memory-fetch command transport.

## Two-TMU builds

`build_bitstream.ps1 -RasterIXTMUCount 2` (`--rasterix-tmu-count 2` for
`zz9000_project.tcl`) builds the core with a second TMU. The firmware does
not drive it: it builds one-TMU triangle descriptors (`RIX_TRIANGLE_WORDS`
in `rix_setup.h`) and draws a second texture unit as a second pass. A
two-TMU image needs firmware support for the second TMU's descriptor planes
and render-config registers before it can be used.

Stencil builds of 2026-12-04 (after #379), Vivado 2018.3, default strategies:

| Build | LUTs | Registers | Slices | DSPs | Block RAM | `clk_fpga_0` setup | Pixel setup |
| --- | --- | --- | --- | --- | --- | --- | --- |
| C28 one TMU | 33,769 | 46,076 | 12,790 (96.17%) | 83 | 79 | 0.231 ns | 0.167 ns |
| C28 two TMUs | 38,563 | 50,698 | 13,217 (99.38%) | 132 | 90.5 | 0.217 ns | 0.065 ns |
| E7M one TMU | 33,814 | 46,054 | 12,945 (97.33%) | 83 | 79 | 0.243 ns | 0.178 ns |
| E7M two TMUs | 38,623 | 50,699 | 13,124 (98.68%) | 132 | 90.5 | 0.422 ns | 0.186 ns |

The second TMU adds about 4,800 LUTs, 4,600 registers, 49 DSPs and 11.5
block RAM tiles. The two-TMU E7M build passes the timing gate. The two-TMU
C28 build misses the 0.100 ns floor only in the 150 MHz video formatter, by
placement. Either two-TMU image leaves under 1.4% of the slices free.
