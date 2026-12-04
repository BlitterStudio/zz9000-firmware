#!/bin/bash
# TexelColorUnpack: RGBA4444, RGBA5551, RGB565 and LA88 against the expansion model.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="$ROOT/test/rasterix/build/texel_unpack"
mkdir -p "$BUILD"

verilator --binary -Wno-fatal -Wno-WIDTH \
    -I"$ROOT/rtl/rasterix/RasterIX" \
    --top-module texel_unpack_tb --Mdir "$BUILD" \
    "$ROOT/rtl/rasterix/RasterIX/TexelColorUnpack.v" \
    "$ROOT/test/rasterix/texel_unpack_tb.v" > "$BUILD/build.log" 2>&1 || {
        cat "$BUILD/build.log"
        exit 1
    }

if ! "$BUILD/Vtexel_unpack_tb" > "$BUILD/run.log" 2>&1; then
    cat "$BUILD/run.log"
    exit 1
fi
if ! grep -q '^RESULT PASS checks=1037$' "$BUILD/run.log" ||
   grep -q '^MISMATCH\|^RESULT FAIL' "$BUILD/run.log"; then
    cat "$BUILD/run.log"
    exit 1
fi
grep '^RESULT PASS checks=1037$' "$BUILD/run.log"
