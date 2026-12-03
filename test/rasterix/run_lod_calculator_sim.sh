#!/bin/bash
# Verify LodCalculator level selection: the previous table without a bias,
# and the biased, clamped level with the LOD register.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="$ROOT/test/rasterix/build/lod_calculator"
mkdir -p "$BUILD"

verilator --binary --timing -Wno-fatal -Wno-WIDTH -Wno-PINMISSING \
    -I"$ROOT/rtl/rasterix/RasterIX" \
    --top-module lod_calculator_tb --Mdir "$BUILD" \
    "$ROOT/rtl/rasterix/RasterIX/LodCalculator.v" \
    "$ROOT/test/rasterix/lod_calculator_tb.v" > "$BUILD/build.log" 2>&1 || {
        cat "$BUILD/build.log"
        exit 1
    }

if ! "$BUILD/Vlod_calculator_tb" > "$BUILD/run.log" 2>&1; then
    cat "$BUILD/run.log"
    exit 1
fi
if ! grep -q '^RESULT PASS checks=' "$BUILD/run.log" ||
   grep -q '^MISMATCH\|^RESULT FAIL' "$BUILD/run.log"; then
    cat "$BUILD/run.log"
    exit 1
fi
grep '^RESULT PASS checks=' "$BUILD/run.log"
