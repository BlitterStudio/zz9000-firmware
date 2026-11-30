#!/bin/bash
# Exercise the production sampler's recovery gate, control handshake and
# two-field line-class hysteresis with Verilator; the xsim twin is
# run_videocap_recovery_sim.py. Test-only CDC behavior replaces XPM;
# Vivado still owns CDC and I/O timing.
# SAMPLER_RTL names another copy of videocap_sampler.v, to check the test
# against the RTL it is meant to fail on.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
RTL="${SAMPLER_RTL:-$ROOT/videocap_sampler.v}"
BUILD="$ROOT/test/video/build/verilator_recovery"
mkdir -p "$BUILD"

verilator --binary --timing -Wno-fatal -Wno-WIDTH -Wno-PINMISSING \
    -Wno-INITIALDLY --top-module videocap_recovery_tb --Mdir "$BUILD" \
    "$RTL" \
    "$ROOT/videocap_calibration_capture.v" \
    "$ROOT/videocap_writeback_layout.v" \
    "$ROOT/test/video/xpm_cdc_sim.sv" \
    "$ROOT/test/video/videocap_recovery_tb.v" \
    > "$BUILD/build.log" 2>&1 || {
        cat "$BUILD/build.log"
        exit 1
    }

if ! timeout 300s "$BUILD/Vvideocap_recovery_tb" > "$BUILD/run.log" 2>&1; then
    cat "$BUILD/run.log"
    exit 1
fi
grep -E '^(CASE|PIXEL|MISMATCH|RESULT) ' "$BUILD/run.log"
if ! grep -q '^RESULT PASS recovery:' "$BUILD/run.log" ||
   grep -q '^RESULT FAIL\|^MISMATCH' "$BUILD/run.log"; then
    exit 1
fi
