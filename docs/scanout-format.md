# Scan-out format override

A 16-bit RTG screen can be shown as big-endian RGB 4-4-4-4 instead of RGB565.
The host opens a normal 16-bit 565 screen through Picasso96 and writes one
register. Resolution, timings, pitch and frame buffer address stay as the
driver set them. It exists for software that keeps a fixed 4-4-4-4 frame
buffer, such as OPENSTEP, so that it can draw straight into video memory.

The override changes what the video formatter does with the fetched pixels
and nothing else. The firmware keeps treating the screen as RGB565.

## Pixel layout

Each pixel is a 68k `UWORD` stored big-endian:

```
bit  15..12  11..8  7..4  3..0
     red     green  blue  ignored
```

Each 4-bit channel `n` becomes the 8-bit value `n * 17`, which is the nibble
repeated (`0xF` becomes `0xFF`, `0x8` becomes `0x88`). Bits 3 to 0 never reach
the output. In memory the first byte is `RRRRGGGG` and the second is
`BBBBxxxx`.

| `UWORD` | Bytes at A, A+1 | Output R, G, B |
| --- | --- | --- |
| `0xF000` | `F0 00` | `FF 00 00` |
| `0x0F00` | `0F 00` | `00 FF 00` |
| `0x00F0` | `00 F0` | `00 00 FF` |
| `0x8000` | `80 00` | `88 00 00` |
| `0xF830` | `F8 30` | `FF 88 33` |
| `0xF83F` | `F8 3F` | `FF 88 33` |
| `0x000F` | `00 0F` | `00 00 00` |

The row pitch is the width times 2 bytes, the same as the 565 mode the screen
was opened in.

## Register

`REG_ZZ_SCANOUT_FORMAT` (0x66) is write-only and takes 16 bits.

| Value | Effect |
| --- | --- |
| 0 | Scan out in the format of the current mode (the default). |
| 1 | Scan out as big-endian RGB 4-4-4-4. |

Other values are ignored.

A write of 1 is accepted only when all of these hold. Otherwise the write is
ignored and the output stays as it was.

- The bitstream supports the format (see Detection).
- RTG owns the scan-out. Native video capture is not active.
- The current mode is 16-bit RGB565.

Writing 0 restores the mode's own format when the override is set and does
nothing otherwise.

## What clears it

- Every mode set: a write to `REG_ZZ_MODE`, and a committed custom modeline,
  including one whose pixel clock failed to lock. A custom modeline the
  firmware rejects before touching the output leaves the override in place.
- An Amiga reset.

After a mode set the screen is back in the format of the new mode, so
AmigaOS and Picasso96 never see the override. A client that reopens a 565
screen writes the register again.

## Native video capture

Native video capture takes the output with a mode set of its own, which
clears the override. It is not restored when the output returns to RTG: the
formatter keeps the capture's colour mode until the next mode set, and the
firmware's record of the formatter state matches it. Write the register again
once a 565 screen is showing.

## What it does not cover

The firmware keeps treating the screen as RGB565, so the blitter and the
Picasso96 draw operations the card accelerates write 565 pixels. Draw into the
frame buffer with the CPU while the override is set. The overlay plane, native
capture and RasterIX are not supported with this format.

The hardware sprite works as it does in 565 mode. Picasso96 controls it, and
its colours are not affected by the format. The output gamma filter applies
after the format is unpacked, as it does for every format.

## Detection

Write key 39 (`ZZ_CONFIG_KEY_SCANOUT_FORMAT`) as a 16-bit word to
`REG_ZZ_CONFIG_KEY` (0xE8). Read the value at 0xE8 and the presence flag at
0xEA. When the flag is 1 the value is a bit mask of the supported formats.
Bit 0 is big-endian RGB 4-4-4-4 (`ZZ_SCANOUT_FORMATS_RGB4444_BE`). Firmware
without the register, and firmware running on a bitstream without the formatter
mode, report the key as absent.

The formatter mode is advertised by bit 29 of `MNTZORRO_REG7`
(`MNTZORRO_CAP_SCANOUT_FORMAT`). The firmware also runs on older bitstreams,
and without that bit it never sends the mode to the formatter.

## Formatter

`OP_COLORMODE` of `video_formatter.v` decodes three bits. Values 0 to 3 are
the 8-bit palette, 16-bit 565, 32-bit and 15-bit modes, and value 4 selects
this format. Value 4 fetches pixels like 565 and only replaces the unpack, so
sprite, overlay and gamma see the same 24-bit pixel path.
`test/video/run_formatter_verilator_sim.sh` simulates it against the existing
colour modes.
