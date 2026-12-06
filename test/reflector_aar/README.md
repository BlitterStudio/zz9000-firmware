# Reflector's AAR render probe

For [#357](https://github.com/BlitterStudio/zz9000-firmware/issues/357)
(follow-up to #330): one fixed Reflector scene, rendered on the ZZ9000
through reflectorzz.library's AAR backend and timed. Each picture is
checked against the host's reference by its sum: a 32-bit FNV-1a over the
picture's RGBE bytes, compared with the reference's. The reference file is
read only to describe a difference. The probe also covers the two separate
checks: a stop during a render and an Amiga reset during a render.

`ReflectorAARProbe/` is the drawer to copy to the Amiga, as it is. Nothing
needs installing. The probe opens the library from its own drawer.
`ReflectorAARProbe/ReadMe.txt` has every argument, the commands for the run
matrix (idle / MiniGL / card audio / both, stop, reset, PING) and what to
paste back.

`make -C test/reflector_aar test` runs the probe's host test with the host's
`cc`.

## Contents

| Path | What |
|---|---|
| `ReflectorAARProbe/ReflectorAARProbe` | the probe, a Shell tool (68000 and up, built with m68k-amigaos-gcc) |
| `ReflectorAARProbe/Libs/reflectorzz.library` | Reflector's renderer library with its A32 app image inside (binary) |
| `ReflectorAARProbe/Scene/` | the scene as text (`Showcase.rsd`) and as the prepared stream the probe sends (`Showcase.rzzt`, also built into the probe) |
| `ReflectorAARProbe/Reference/` | the host's picture (`Showcase.rzzp` as the renderer makes it, `Showcase.ppm` as Reflector saves it); `Digests.txt` has their sums and SHA-256s, plus the SHA-256s of the two binaries with the Reflector commit and compiler they were built with |
| `ReflectorAARProbe/Source/` | the probe's source, a Makefile for m68k-amigaos-gcc and SAS/C, and the library's public headers |
| `ReflectorAARProbe/Source/Test/` | the host test (`make test` in `Source/`, or the target above) |
| `ReflectorAARProbe/Source/Generator/` | the two programs that make `probescene.c` and the reference; see below |

The scene is Showcase.rsd at 640 x 512, quality Good: 8,526,986 rays, about
19 s on the card.

## Host test

`Test/test_probecore.c` runs the probe's portable parts (`probecore.c`) on
the host, as they run on the Amiga, and checks the probe's built-in data
(`probescene.c`) against the files. It covers:

- **Error codes:** every `RZZERR_` code in the library's header gets its
  return code (10: this Amiga or card can't run it; 20: a failure) and a
  name of its own, so a renumbered header fails the test.
- **Comparison:** pictures that match, a one-pixel mismatch, and
  differences spread out (first pixel, bounding box, largest RGBE and shown
  difference).
- **Numbers and the result row:** odd and even medians, the E-clock
  conversion, and the drop vs. idle with its sign.
- **The scene stream:** bad RZZT streams (length, magic, version, pictures,
  size) and the real one.
- **The data:** `probe_rzzt[]` against `Scene/Showcase.rzzt`, word for word.
  `Probe_Sum` over `Reference/Showcase.rzzp` against `probe_ref_sum` and a
  plain FNV-1a. `Digests.txt`'s RGBE sum, PPM sum and core id.
- **The PPM:** the probe's toning of the reference (what `TO` writes for a
  right picture) must give `Reference/Showcase.ppm`, byte for byte.

## Generator

`probescene.c` and `Reference/` are made by Reflector's build:
`Generator/probe_scene.sh` runs Reflector's host tools and
`Generator/probegen.c`. Both are here so it's clear what the data is.
They build only inside Reflector's own tree, which is a private repository
(github.com/bubbob42/Reflector). `Generator/ReadMe.txt` describes the
steps, and `Reference/Digests.txt` names the commit.

## The app

- **Toolchain:** built with clang (`armv7a-none-eabihf`, Cortex-A9, VFP only)
  and linked with `pielink.py`, the same combination as
  `tests/data/aar-clang-fixture` in the aar repository. No newlib and no
  libaar.
- **Note:** `AAR_NOTE(0, 8, 0, 0)`. The heap starts at 8 MiB and grows on
  demand. A failed grow comes back as "not enough card memory".
- **Validation:** the image passes `aar-check` and the reference loader at aar
  21fecd39 (API 0.6).
- **Library side:** the library opens aar.library with `OpenLibrary()` and
  calls it only through the MIT client headers. One owner process per
  renderer holds the handle.

## Licences

- **The probe's source** (`Source/*.c`, `Source/*.h`, `Source/Makefile`,
  `Source/Test/`, `Source/Generator/`) is MIT, as are the library headers in
  `Source/Include/`.
- **`Libs/reflectorzz.library`** is a binary build of Reflector's renderer
  (Reflector is MIT). Its source is not part of this change. `Digests.txt`
  ties it to its Reflector commit.
- **Relation to the firmware:** both programs use the card only through
  aar.library's public interface, as LICENSING.md describes.

Built from Reflector 0.15 (reflectorzz.library 1.1, unchanged) with
ReflectorAARProbe 1.2.
