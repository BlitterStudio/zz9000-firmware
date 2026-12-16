#!/bin/bash
# ColorBlender: every factor pair under ADD, SUBTRACT and REVERSE_SUBTRACT,
# MIN, MAX and blending off, against an integer model.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="$ROOT/test/rasterix/build/color_blender"
mkdir -p "$BUILD"

verilator --binary --timing -Wno-fatal -Wno-WIDTH \
    -I"$ROOT/rtl/rasterix/RasterIX" \
    -I"$ROOT/rtl/rasterix/Float/rtl/float" \
    --top-module color_blender_tb --Mdir "$BUILD" \
    "$ROOT/rtl/rasterix/RasterIX/ColorBlender.v" \
    "$ROOT/rtl/rasterix/Float/rtl/float/ValueDelay.v" \
    "$ROOT/test/rasterix/color_blender_tb.v" > "$BUILD/build.log" 2>&1 || {
        cat "$BUILD/build.log"
        exit 1
    }

if ! "$BUILD/Vcolor_blender_tb" > "$BUILD/run.log" 2>&1; then
    cat "$BUILD/run.log"
    exit 1
fi
if ! grep -q '^RESULT PASS checks=39680$' "$BUILD/run.log" ||
   grep -q '^MISMATCH\|^RESULT FAIL' "$BUILD/run.log"; then
    cat "$BUILD/run.log"
    exit 1
fi
grep '^RESULT PASS checks=39680$' "$BUILD/run.log"
