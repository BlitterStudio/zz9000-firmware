#!/bin/bash
# Verify TextureSampler wrap modes (repeat, edge, mirrored repeat, border)
# against GL's texel-index rules.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="$ROOT/test/rasterix/build/texture_sampler_wrap"
mkdir -p "$BUILD"

verilator --binary --timing -Wno-fatal -Wno-WIDTH -Wno-PINMISSING \
    -I"$ROOT/rtl/rasterix/RasterIX" \
    --top-module texture_sampler_wrap_tb --Mdir "$BUILD" \
    "$ROOT/rtl/rasterix/RasterIX/TextureSampler.v" \
    "$ROOT/test/rasterix/texture_sampler_wrap_tb.v" > "$BUILD/build.log" 2>&1 || {
        cat "$BUILD/build.log"
        exit 1
    }

if ! "$BUILD/Vtexture_sampler_wrap_tb" > "$BUILD/run.log" 2>&1; then
    cat "$BUILD/run.log"
    exit 1
fi
if ! grep -q '^RESULT PASS checks=' "$BUILD/run.log" ||
   grep -q '^MISMATCH\|^RESULT FAIL' "$BUILD/run.log"; then
    cat "$BUILD/run.log"
    exit 1
fi
grep '^RESULT PASS checks=' "$BUILD/run.log"
