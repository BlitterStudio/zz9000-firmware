# Planar-to-direct blits with a mask plane

`OP_P2D` draws an Amiga planar bitmap into a 15-, 16- or 32-bit RTG
bitmap, converting each pixel through a palette. `OP_P2D_MASK` does the
same with one more plane, the mask: a destination pixel is written only
where its mask bit is 1. That is what `BltMaskBitMapRastPort` needs for
icons and other shaped images, so a driver can send the image in one call
instead of cutting it into rows that P2D can draw and rows the CPU draws.

Both ops go through the GFXData mailbox and `REG_ZZ_BLITTER_DMA_OP`, like
the other DMA RTG ops. The write of the opcode completes once the firmware
has drawn the blit.

## Detection

Write key 41 (`ZZ_CONFIG_KEY_P2D_MASK`) as a 16-bit word to
`REG_ZZ_CONFIG_KEY` (0xE8). Read the value at 0xE8 and the presence flag at
0xEA. When the flag is 1, the firmware has `OP_P2D_MASK` and the value is
the layout revision, 1 (`ZZ_P2D_MASK_ABI`). Older firmware reports the key
as absent and ignores the opcode without drawing anything.

## Opcodes

| Op | Value |
| --- | --- |
| `OP_P2D` | 8 |
| `OP_P2D_MASK` | 20 |

## GFXData fields

The 68k writes each field big-endian. The firmware byte-swaps the fields in
place while it reads them, so a driver writes every field again before each
op. Offsets are bytes from the start of GFXData; addresses in the card's
memory are offsets from MemoryBase (board base + 0x10000).

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `offset[0]` | Destination bitmap: its first pixel, from MemoryBase. |
| 4 | `offset[1]` | Source block (below), from MemoryBase. |
| 8 | `rgb[0]` | Value the `INVERT` minterm XORs into the destination. |
| 16 | `x[0]` | Position of the first source pixel in the first byte of each plane row, counted from bit 7. |
| 18 | `x[1]` | Destination x. |
| 20 | `x[2]` | Width in pixels. |
| 26 | `y[1]` | Destination y. |
| 28 | `y[2]` | Height in rows; also the number of rows in each plane. |
| 32 | `user[0]` | Plane mask: bit n set uses plane n. |
| 34 | `user[1]` | Number of source planes, 1 to 8. |
| 40 | `pitch[0]` | Destination row length in 32-bit words. |
| 42 | `pitch[1]` | Bytes per plane row. |
| 48 | `u8_user[0]` | Destination colour mode: 1 RGB565, 2 32-bit, 3 RGB555. |
| 58 | `minterm` | Picasso96 minterm as `gfx_minterm_modes` numbers it: 12 `SRC`, 3 `NOTSRC`, and so on. |

## Source block

1. The palette: 256 entries of 4 bytes. Each entry holds the destination
   pixel in the byte order the 68k writes it, all 4 bytes at 32 bits and
   the first 2 at 15 and 16 bits. The stock `ZZ9000.card` copies Picasso96's
   `ColorIndexMapping.Colors` here.
2. The source planes, one after the other, each `y[2]` rows of `pitch[1]`
   bytes.
3. `OP_P2D_MASK` only: the mask plane, laid out like a source plane and
   placed after the source planes. If `user[1]` is larger than 8, the mask
   still follows the eighth plane.

The mask uses the same bit positions as the source planes, including the
`x[0]` offset. It applies to every minterm, `INVERT` included: where the
mask bit is 0 the destination pixel is left as it was.

## Limits

The destination rectangle is clipped to the RTG framebuffer. A source block
that would reach past the memory the firmware accepts as a source,
counting the mask plane, draws nothing. The `DST` minterm draws nothing, as
for `OP_P2D`.

## Cost

On an A4000/68060 with a 64x32, 8-plane source, the firmware takes about
40 µs to draw it and the op round trip is about 18 µs. Copying the source
block to the card takes most of the time: about 100 µs for the palette and
about 590 µs for 2 KB of planes read from chip RAM. A mask plane adds a
ninth plane of the same size.
