# Release variant bitstreams

These seven FPGA bitstreams select the card's hardware and autoconfig variant.
Both Zorro III variants build with RasterIX and four-bit stencil and pair
their bitstreams with the RasterIX-enabled firmware ELF. The other five
variants have neither RasterIX nor stencil and use the standard `ZZ9000OS.elf`.
`ZZ9000.CFG` controls runtime choices such as video capture settings,
scanlines, INT2, MAC address, HDF selection, and Zorro III Fast RAM.

## Variants

| Variant | Bitstream | Hardware |
|---|---|---|
| `zorro3` | `bootimage_work/zz9000_ps_wrapper.bit` | Zorro III, A3000/A4000, E7M capture, RasterIX |
| `zorro3-aga` | `bootimage_work/variants/zz9000_ps_wrapper-zorro3-aga.bit` | A4000/A4000T AGA video-slot capture (C28), Zorro III Fast RAM, RasterIX |
| `zorro2` | `bootimage_work/variants/zz9000_ps_wrapper-zorro2.bit` | Zorro II 4 MB, A2000 |
| `zorro2-2mb` | `bootimage_work/variants/zz9000_ps_wrapper-zorro2-2mb.bit` | Zorro II 2 MB, A2000 |
| `a500` | `bootimage_work/variants/zz9000_ps_wrapper-a500.bit` | A500 4 MB, ZZ9500CX Denise adapter |
| `a500-2mb` | `bootimage_work/variants/zz9000_ps_wrapper-a500-2mb.bit` | A500 2 MB, ZZ9500CX Denise adapter |
| `a500plus` | `bootimage_work/variants/zz9000_ps_wrapper-a500plus.bit` | A500+ or Super Denise, ZZ9500CX Denise adapter |

`variant-matrix.sh` is the canonical release matrix. The shell variant
builder, the release packager and the PowerShell timing sweep read it.
Update it before adding, removing, or changing a release variant.

## Build

Build all variants on the Vivado host from the repository root:

```sh
./build_variant_bitstreams.sh
```

Pass one or more variant names to rebuild only those images:

```sh
./build_variant_bitstreams.sh zorro2 a500plus
```

The script writes the canonical `zorro3` image to
`bootimage_work/zz9000_ps_wrapper.bit` and writes the other images to this
directory. For PowerShell builder overrides from Git Bash, see the
[Windows commands in BUILD.md](../../BUILD.md#build-hardware-variants).

## Release requirements

CI packages the bitstreams present in the tree in two ELF-set passes. Tagged
releases pass `--require-all`, which requires every image in the table to have
a matching passing SHA-256 entry in `timing-qualification.json`. The timing
sweep updates that record with its selected result; copy the selected bitstream
into the listed release path and commit both changes together. CI also checks
the `zorro3-aga` image in the release ZIPs against `a4000-c28-builds.json`
(`test/release/verify_a4000_c28_assets.py`); update its routed bitstream and
that record together after a C28 rebuild.

The no-USB-autoboot images, the `zorro3-nofast` images, and the `ns-pal`
firmware flavor are not part of the release matrix.
