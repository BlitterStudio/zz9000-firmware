#!/bin/bash
# TextureTrilinearJoin against an integer model of the CPU renderer's mix.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="$ROOT/test/rasterix/build/texture_trilinear_join"
mkdir -p "$BUILD"

verilator --binary --timing -Wno-fatal -Wno-WIDTH -Wno-PINMISSING \
    -I"$ROOT/rtl/rasterix/RasterIX" \
    --top-module texture_trilinear_join_tb --Mdir "$BUILD" \
    "$ROOT/rtl/rasterix/RasterIX/TextureTrilinearJoin.v" \
    "$ROOT/test/rasterix/texture_trilinear_join_tb.v" > "$BUILD/build.log" 2>&1 || {
        cat "$BUILD/build.log"
        exit 1
    }

if ! "$BUILD/Vtexture_trilinear_join_tb" > "$BUILD/run.log" 2>&1; then
    cat "$BUILD/run.log"
    exit 1
fi
if ! grep -q '^RESULT PASS checks=200000$' "$BUILD/run.log" ||
   grep -q '^MISMATCH\|^RESULT FAIL' "$BUILD/run.log"; then
    cat "$BUILD/run.log"
    exit 1
fi
grep '^RESULT PASS checks=200000$' "$BUILD/run.log"
