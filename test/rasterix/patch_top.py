#!/usr/bin/env python3
"""Apply the ZZ9000 simulation parameters to RasterIX's upstream Verilator top."""
import argparse
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("input", type=Path)
parser.add_argument("output", type=Path)
parser.add_argument("--tmu-count", type=int, choices=(1, 2), required=True)
parser.add_argument("--band-lg", type=int, required=True)
parser.add_argument("--framebuffer-sub-pixel-width", type=int, choices=(5, 6), required=True)
parser.add_argument("--stencil", type=int, choices=(0, 1), required=True)
args = parser.parse_args()

source = args.input.read_text()
replacements = {
    ".IF_FRAMEBUFFER_SIZE_IN_PIXEL_LG(IF_FRAMEBUFFER_SIZE_IN_PIXEL_LG),": f".IF_FRAMEBUFFER_SIZE_IN_PIXEL_LG({args.band_lg}),",
    ".IF_FRAMEBUFFER_SUB_PIXEL_WIDTH(6),": f".IF_FRAMEBUFFER_SUB_PIXEL_WIDTH({args.framebuffer_sub_pixel_width}),",
    ".ENABLE_STENCIL_BUFFER(1),": f".ENABLE_STENCIL_BUFFER({args.stencil}),",
    ".ENABLE_TEXTURE_FILTERING(1),": ".ENABLE_TEXTURE_FILTERING(1),",
    ".TEXTURE_BUFFER_MAX_TEXTURE_SIZE(TEXTURE_BUFFER_MAX_TEXTURE_SIZE),": ".TEXTURE_BUFFER_MAX_TEXTURE_SIZE(256),",
    ".TMU_COUNT(2),": f".TMU_COUNT({args.tmu_count}),",
    # The historical IF baseline keeps textures in the on-chip texture buffer.
    "parameter ENABLE_TEXTURE_CACHE = 1": "parameter ENABLE_TEXTURE_CACHE = 0",
}
for old, new in replacements.items():
    if source.count(old) != 1:
        raise SystemExit(f"expected one upstream top.v occurrence: {old}")
    source = source.replace(old, new)
args.output.write_text(source)
print(
    f"RasterIX RTL: variant=if, band_lg={args.band_lg}, color=RGB{args.framebuffer_sub_pixel_width * 3}, depth=Z16, stencil={'on' if args.stencil else 'off'}, "
    f"texture_filtering=on, max_texture=256, tmu={args.tmu_count}, "
)
