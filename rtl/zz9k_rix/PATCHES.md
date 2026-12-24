# RasterIX local patches

## XSim declaration-order compatibility

`test/rix_xsim/prepare_xsim_sources.py` copies `rtl/rasterix/` into the
simulation output directory. In the copy it names the depth-framebuffer
generate block in `RasterIXCoreIF.v` and moves declarations before their uses
in `FloatAdd.v`, `IntToFloat.v` and `RasterIXRenderCore.v`, because Vivado
2018.3's Verilog parser requires that order. `TextureCacheDirectMappedContext.v`
and `TextureReader.v` need no XSim-only edit: the lane-forwarding patch 0011
already has the declaration order and a legal output-port connection.

The edits do not change widths, expressions, parameters or sequential
behaviour. Only the XSim runner compiles the copied files, so that the
integration simulation runs on Vivado 2018.3. Synthesis uses `rtl/rasterix/`
as documented in `rtl/rasterix/PATCHES.md`.

## Optional stencil capability

`zz9k_rasterix.v` has the integer parameter `ENABLE_STENCIL` (default 0). When
it is 1 the wrapper passes `ENABLE_STENCIL_BUFFER(1)` to `RasterIX_EF` and the
read-only CSR `0x54` returns `0x53544e31` (`STN1`). With the default it passes
0, and `0x54` reads zero like every unmapped offset. The
`zz9k_rasterix_v1_0` IP (`ip_repo/zz9k_rasterix_1.0/core/component.xml` and
`xgui/zz9k_rasterix_v1_0.tcl`) exposes the parameter, and `zz9000_project.tcl`
sets it from `--rasterix-stencil`. The renderer changes behind it are
`patches/0012-ef-stencil-write-mask.patch` in `rtl/rasterix/PATCHES.md`.

## RasterIX idle output and fence command

`RasterIX_EF` has an `idle` output (command stream executed, no AXI
transaction outstanding), and its command stream has a `FENCE` operation that
waits for the same condition. The wrapper uses `idle` for [clock
gating](README.md#renderer-clock). `STATUS.IDLE` keeps its own definition
and the colour swap is not delayed. A
driver that wants a frame fence can send `FENCE` before the swap command, or
the wrapper can gate `swap_fb` on `idle`. Either change alters swap timing on
the card. The firmware sends no `FENCE` command.
