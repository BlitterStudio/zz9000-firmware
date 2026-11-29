#!/bin/bash
# Functional simulation of video_formatter.v with Verilator, for the colour
# mode regression and the RGB 4-4-4-4 scan-out mode. The same testbench and
# reference model as run_formatter_sim.sh (xsim); the Xilinx XPM line buffer
# and CDC macros are replaced by the test-only models next to it. The overlay
# phases are skipped (+OVERLAY=0): the overlay line buffer needs a memory model
# this flow does not have; run_formatter_sim.sh (xsim) covers them.
# Usage: run_formatter_verilator_sim.sh
#   FORMATTER_DUT=<file>      formatter under test (default: working tree)
#   FORMATTER_CONFIGS="<rows>" override the case list; a row is
#                             CMODE SCALEX SCALEY WIDTH FBPATTERN
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
HERE="$ROOT/test/video"
BUILD="$HERE/build/verilator_formatter"
DUT="${FORMATTER_DUT:-$ROOT/video_formatter.v}"
mkdir -p "$BUILD"

CONFIGS="
0 0 0 64 0
1 0 0 64 0
2 0 0 64 0
3 0 0 64 0
0 1 0 64 0
1 1 0 64 0
2 1 0 64 0
3 1 0 64 0
1 0 1 64 0
1 0 0 62 0
1 0 0 64 1
3 0 0 64 1
4 0 0 64 0
4 0 0 64 1
4 1 0 64 0
4 1 0 64 1
4 0 1 64 1
4 0 0 62 1
"
if [ -n "${FORMATTER_CONFIGS:-}" ]; then
    CONFIGS="$FORMATTER_CONFIGS"
fi

verilator --binary --timing -Wno-fatal -Wno-WIDTH -Wno-PINMISSING \
    -Wno-INITIALDLY -Wno-CASEINCOMPLETE -Wno-LATCH \
    --top-module video_formatter_tb --Mdir "$BUILD" \
    -I"$HERE" +incdir+"$HERE" \
    "$DUT" \
    "$ROOT/video_source_sync.v" \
    "$ROOT/video_overlay_pixel.v" \
    "$ROOT/video_overlay_linebuffer.v" \
    "$ROOT/video_overlay_filter.v" \
    "$HERE/xpm_cdc_sim.sv" \
    "$HERE/xpm_memory_sim.sv" \
    "$HERE/video_formatter_tb.v" \
    > "$BUILD/build.log" 2>&1 || {
        cat "$BUILD/build.log"
        exit 1
    }

rm -f "$BUILD"/run_*.log
echo "$CONFIGS" | while read -r CM SX SY W FP; do
    [ -z "$CM" ] && continue
    log="$BUILD/run_${CM}_${SX}_${SY}_${W}_${FP}.log"
    timeout 300s "$BUILD/Vvideo_formatter_tb" \
        "+CMODE=$CM" "+SCALEX=$SX" "+SCALEY=$SY" "+WIDTH=$W" \
        "+FBPATTERN=$FP" "+OVERLAY=0" > "$log" 2>&1 || true
    grep -E "RESULT|MISMATCH row=[0-9]+ x=[0-7] " "$log" | head -8
done

expected=$(echo "$CONFIGS" | grep -c '[0-9]')
results=$(grep -h "^RESULT" "$BUILD"/run_*.log | wc -l)
echo "---- summary ----"
grep -h "^RESULT" "$BUILD"/run_*.log
if [ "$results" -ne "$expected" ]; then
    echo "SIM: MISSING RESULTS ($results of $expected configs reported)"
    exit 1
fi
if grep -h "^RESULT" "$BUILD"/run_*.log | grep -qv "MISMATCHES=0"; then
    echo "SIM: FAILURES PRESENT"
    exit 1
fi
echo "SIM: ALL PASS ($results/$expected configs)"
