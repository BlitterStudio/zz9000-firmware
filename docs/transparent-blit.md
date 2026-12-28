# Transparent blits

`OP_COPYRECT_TRANSPARENT` copies a rectangle between two RTG bitmaps of the
same pixel format and skips the source pixels of one colour. The destination
keeps its pixels there. It is the operation behind Picasso96 3.7's
`p96BlitBitMapTransparentRastPort()`.

It goes through the GFXData mailbox and `REG_ZZ_BLITTER_DMA_OP`, like the
other DMA RTG ops. The write of the opcode completes once the firmware has
drawn the blit.

## Detection

Write key 49 (`ZZ_CONFIG_KEY_TRANSPARENT_BLIT`) as a 16-bit word to
`REG_ZZ_CONFIG_KEY` (0xE8). Read the value at 0xE8 and the presence flag at
0xEA. When the flag is 1, the firmware has the op and the value is its
revision, 1 (`ZZ_TRANSPARENT_BLIT_ABI`). Older firmware reports the key as
absent and ignores the opcode without drawing anything.

## GFXData fields

The opcode is 21. The 68k writes each field big-endian and writes every
field again before each op, because the firmware byte-swaps them in place.
Offsets are bytes from the start of GFXData; bitmap addresses are offsets
from MemoryBase (board base + 0x10000).

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `offset[0]` | Destination bitmap. |
| 4 | `offset[1]` | Source bitmap. |
| 8 | `rgb[0]` | The transparent colour, in the layout of `OP_FILLRECT`'s pen. |
| 16 | `x[0]`, `x[1]`, `x[2]` | Destination x, width, source x. |
| 24 | `y[0]`, `y[1]`, `y[2]` | Destination y, height, source y. |
| 40 | `pitch[0]`, `pitch[1]` | Destination and source row length in 32-bit words. |
| 48 | `u8_user[0]` | Colour mode: 0 8-bit, 1 RGB565, 2 32-bit, 3 RGB555. |

The rectangles may overlap in the same bitmap. All bits of a pixel are
compared, at 32 bits including the unused byte.
