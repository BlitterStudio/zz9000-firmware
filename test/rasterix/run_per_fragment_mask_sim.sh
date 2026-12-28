#!/bin/bash
# PerFragmentPipeline: every colour mask under blending off, ONE/ZERO and
# ONE/ONE adds, MIN, MAX and the XOR logic op, against an integer model.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="$ROOT/test/rasterix/build/per_fragment_mask"
RIX="$ROOT/rtl/rasterix/RasterIX"
mkdir -p "$BUILD"

verilator --binary --timing -Wno-fatal -Wno-WIDTH \
    -I"$RIX" \
    -I"$ROOT/rtl/rasterix/Float/rtl/float" \
    --top-module per_fragment_mask_tb --Mdir "$BUILD" \
    "$RIX/PerFragmentPipeline.v" \
    "$RIX/ColorBlender.v" \
    "$RIX/LogicOp.v" \
    "$RIX/TestFunc.v" \
    "$RIX/StencilOp.v" \
    "$ROOT/rtl/rasterix/Float/rtl/float/ValueDelay.v" \
    "$ROOT/test/rasterix/per_fragment_mask_tb.v" > "$BUILD/build.log" 2>&1 || {
        cat "$BUILD/build.log"
        exit 1
    }

if ! "$BUILD/Vper_fragment_mask_tb" > "$BUILD/run.log" 2>&1; then
    cat "$BUILD/run.log"
    exit 1
fi
if ! grep -q '^RESULT PASS checks=6144$' "$BUILD/run.log" ||
   grep -q '^MISMATCH\|^RESULT FAIL' "$BUILD/run.log"; then
    cat "$BUILD/run.log"
    exit 1
fi
grep '^RESULT PASS checks=6144$' "$BUILD/run.log"
