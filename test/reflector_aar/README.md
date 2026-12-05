# Reflector's AAR render probe

For [#357](https://github.com/BlitterStudio/zz9000-firmware/issues/357)
(follow-up to #330): one fixed Reflector scene, rendered on the ZZ9000 through
reflectorzz.library's AAR backend, timed, and checked byte for byte against
the host's reference picture. It also covers the two separate checks: a stop
during a render and an Amiga reset during a render.

`ReflectorAARProbe/` is the drawer to copy to the Amiga, as it is. Nothing
needs installing. The probe opens the library from its own drawer.
`ReflectorAARProbe/ReadMe.txt` has every argument, the commands for the run
matrix (idle / MiniGL / card audio / both, stop, reset, PING) and what to
paste back.

## Contents

| Path | What |
|---|---|
| `ReflectorAARProbe/ReflectorAARProbe` | the probe, a Shell tool (68000 and up, built with m68k-amigaos-gcc) |
| `ReflectorAARProbe/Libs/reflectorzz.library` | Reflector's renderer library with its A32 app image inside (binary) |
| `ReflectorAARProbe/Scene/` | the scene as text (`Showcase.rsd`) and as the prepared stream the probe sends (`Showcase.rzzt`, also built into the probe) |
| `ReflectorAARProbe/Reference/` | the host's picture (`Showcase.rzzp` as the renderer makes it, `Showcase.ppm` as Reflector saves it) with sums and SHA-256s |
| `ReflectorAARProbe/Source/` | the probe's source, a Makefile for m68k-amigaos-gcc and SAS/C, and the library's public headers |

The scene is Showcase.rsd at 640 x 512, quality Good: 8,526,986 rays, about
19 s on the card.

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

- **The probe's source** (`Source/*.c`, `Source/*.h`, `Source/Makefile`) is
  MIT, as are the library headers in `Source/Include/`.
- **`Libs/reflectorzz.library`** is a binary build of Reflector's renderer
  (Reflector is MIT). Its source is not part of this change.
- **Relation to the firmware:** both programs use the card only through
  aar.library's public interface, as LICENSING.md describes.

Built from Reflector 0.15 (reflectorzz.library 1.1).
