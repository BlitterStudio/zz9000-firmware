# Copyright (C) 2026, Dimitris Panokostas / BlitterStudio
# SPDX-License-Identifier: GPL-3.0-or-later
"""IFF ICON extension for the ZZ9000 tools' classic Workbench DiskObjects."""

import struct


def _chunk(tag, data):
    return tag + struct.pack('>I', len(data)) + data + bytes(len(data) & 1)


def _image(pixels, palette):
    # Transparent pen 0, private RGB palette, uncompressed chunky pixels.
    header = struct.pack('>6BHH', 0, len(palette) // 3 - 1, 3, 0, 0, 8,
                         len(pixels) - 1, len(palette) - 1)
    return _chunk(b'IMAG', header + pixels + palette)


def _glow(pixels, width, height, white):
    # White keyline, gold rim, then a dithered outer edge. Grow only into
    # the transparent background, never into the face of the object.
    selected = bytearray(pixels)
    for i, pixel in enumerate(pixels):
        if not pixel:
            continue
        y, x = divmod(i, width)
        for yy in range(max(0, y - 3), min(height, y + 4)):
            for xx in range(max(0, x - 3), min(width, x + 4)):
                distance = (xx - x) ** 2 + (yy - y) ** 2
                if distance > 10 or (distance > 5 and (xx + yy) % 2):
                    continue
                edge = white + (distance > 2) + (distance > 5)
                j = yy * width + xx
                if not selected[j] or selected[j] > edge:
                    selected[j] = edge
    return selected


def glowicon(path):
    """Read our one-character-per-pixel XPM2 artwork, transparent pen first."""
    magic, dimensions, *lines = path.read_text(encoding='ascii').splitlines()
    width, height, count, cpp = map(int, dimensions.split())
    if magic != '! XPM2' or cpp != 1 or lines[0] != '. c None':
        raise ValueError(f'Unsupported XPM2 format: {path}')
    rows = lines[count:]
    if len(rows) != height or any(len(row) != width for row in rows):
        raise ValueError(f'Wrong XPM2 dimensions: {path}')
    indices = {line[0]: i for i, line in enumerate(lines[:count])}
    pixels = bytes(indices[c] for row in rows for c in row)
    palette = bytes(3) + bytes.fromhex(''.join(line[5:] for line in lines[1:count]))
    # Depress the face on selection so the white and yellow outline stands out.
    pressed = bytes(value * 4 // 5 for value in palette) + bytes.fromhex('ffffff ffe324 ffb916')
    face = struct.pack('>4BH', width - 1, height - 1, 1, 0x11, len(pressed) - 1)
    return _chunk(b'FORM', b'ICON' + _chunk(b'FACE', face) +
                  _image(pixels, palette) + _image(_glow(pixels, width, height, count), pressed))
