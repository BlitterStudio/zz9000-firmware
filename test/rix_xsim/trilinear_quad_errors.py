#!/usr/bin/env python3
"""Per-quad RGB565 error histogram of the `trilinear` capture scene.

usage: trilinear_quad_errors.py cpu.ppm frame.ppm

The quads sit as rix_v9_capture.c draws them in the 640x480 frame: three
columns of 128 pixel squares at x = 32 + 208 * column and two rows at
y = 64 + 200 * row from the top of the frame, in the order of `tri_quads`.
The frames are written bottom row first, so the first row of quads is the
band that starts at line 288 of the file and the second the band at line
88.  For each quad the script counts pixels by the largest RGB565 channel
difference (red and blue in 5-bit steps, green in 6-bit steps) between the
CPU frame and the RasterIX replay.  The last row and column of a quad hold
pixels whose neighbour step reaches outside the quad; they are counted
apart.
"""
import sys
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from compare_frames import ppm  # noqa: E402

LEFT, TOP, COLUMN_STEP, ROW_STEP, SIZE = 32, 288, 208, 200, 128
QUADS = (
    "linear  lambda 0.50",
    "linear  lambda 1.75",
    "linear  lambda 3.25",
    "nearest lambda 0.75",
    "nearest lambda 2.50",
    "linear  lambda 3.50 bias -1.25",
)


def quantize(pixels, base):
    return (pixels[base] >> 3, pixels[base + 1] >> 2, pixels[base + 2] >> 3)


def main():
    width, height, cpu = ppm(sys.argv[1])
    frame_width, frame_height, frame = ppm(sys.argv[2])
    if (width, height) != (frame_width, frame_height):
        raise SystemExit("frame size mismatch")
    for index, name in enumerate(QUADS):
        x0 = LEFT + (index % 3) * COLUMN_STEP
        y0 = TOP - (index // 3) * ROW_STEP
        inner, edge = Counter(), Counter()
        for y in range(y0, y0 + SIZE):
            for x in range(x0, x0 + SIZE):
                base = (y * width + x) * 3
                a, b = quantize(cpu, base), quantize(frame, base)
                error = max(abs(a[c] - b[c]) for c in range(3))
                last = x == x0 + SIZE - 1 or y == y0 + SIZE - 1
                (edge if last else inner)[error] += 1
        print(f"quad {index} ({name})")
        print("  inner pixels, error: count   ", ", ".join(f"{e}: {inner[e]}" for e in sorted(inner)))
        print("  last row and column, error: count   ",
              ", ".join(f"{e}: {edge[e]}" for e in sorted(edge)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
