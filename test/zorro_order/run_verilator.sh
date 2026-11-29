#!/bin/bash
# Production mntzorro.v on the Zorro pins:
#   axi_order_tb         read-after-write ordering through m00
#   dtack_order_tb       DTACK must not lead the read data (AXI, receive
#                        window, register and ARM-answered reads)
#   command_publication_tb  a register request or SDK doorbell the ARM
#                        consumes waits for earlier m00 write responses
# ZORRO_RTL names another copy of mntzorro.v, to check a test against the
# RTL it is meant to fail on.  VARIANTS limits the publication test to z3
# or z2, one RTL copy at a time.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
RTL="${ZORRO_RTL:-$ROOT/mntzorro.v}"
BUILD="$ROOT/test/zorro_order/build"
PRIMITIVES=(
    "$ROOT/test/zorro_order/rtl_primitives_sim.v"
    "$ROOT/test/video/xpm_cdc_sim.sv"
    "$ROOT/videocap_clock_control.v"
    "$ROOT/videocap_calibration_capture.v"
    "$ROOT/videocap_writeback_layout.v"
    "$ROOT/videocap_sampler.v"
)

build() {
    local top="$1" dir="$2" rtl="$3"; shift 3
    mkdir -p "$dir"
    verilator --binary --timing -Wno-fatal -Wno-WIDTH -Wno-PINMISSING -Wno-INITIALDLY \
        --top-module "$top" --Mdir "$dir" \
        "${PRIMITIVES[@]}" "$rtl" "$@" \
        > "$dir/build.log" 2>&1 || {
            cat "$dir/build.log"
            exit 1
        }
}

run() {
    local dir="$1" log="$2" top="$3"; shift 3
    "$dir/V$top" "$@" > "$log" 2>&1 || {
        cat "$log"
        exit 1
    }
}

top=axi_order_tb
build "$top" "$BUILD/$top" "$RTL" "$ROOT/test/zorro_order/$top.v"
run "$BUILD/$top" "$BUILD/$top/red.log" "$top" +BYPASS_ORDERING
grep '^RESULT RED reproduced delayed-B stale read$' "$BUILD/$top/red.log"
run "$BUILD/$top" "$BUILD/$top/green.log" "$top"
grep '^RESULT PASS m00 write/read ordering$' "$BUILD/$top/green.log"

top=dtack_order_tb
build "$top" "$BUILD/$top" "$RTL" "$ROOT/test/zorro_order/$top.v"
run "$BUILD/$top" "$BUILD/$top/green.log" "$top"
grep '^RESULT PASS z3 read DTACK after data ' "$BUILD/$top/green.log"

# Z3 is the committed define block.  Z2 is the same RTL with the ZORRO2
# switch selected, the way build_variant_bitstreams.sh writes it.
top=command_publication_tb
for variant in ${VARIANTS:-z3 z2}; do
    dir="$BUILD/${top}_$variant"
    rtl="$RTL"
    if [ "$variant" = z2 ]; then
        rtl="$dir/mntzorro_z2.v"
        mkdir -p "$dir"
        sed -E -e 's|^//`define ZORRO2|`define ZORRO2|' \
               -e 's|^`define ZORRO3|//`define ZORRO3|' \
               -e 's|^`define VARIANT_SUPERDENISE|//`define VARIANT_SUPERDENISE|' \
               "$RTL" > "$rtl"
    fi
    build "$top" "$dir" "$rtl" "$ROOT/test/zorro_order/$top.sv"
    run "$dir" "$dir/$variant.log" "$top"
    grep "^RESULT PASS Z$([ "$variant" = z3 ] && echo 3 || echo 2) command, read and doorbell follow DDR write responses$" \
        "$dir/$variant.log"
done
