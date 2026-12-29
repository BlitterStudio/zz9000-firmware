#!/bin/bash
# Production mntzorro.v on the Zorro pins:
#   axi_order_tb         read-after-write ordering through m00
#   dtack_order_tb       DTACK must not lead the read data (AXI, receive
#                        window, register and ARM-answered reads), the bus
#                        drivers turn on ahead of it, and an abandoned read
#                        leaves them off in the next card's cycle
#   abandoned_cycle_tb   a Zorro III cycle the master gives up on gets no
#                        DTACK, drivers or writes in the cycle after it
#   command_publication_tb  a register request or SDK doorbell the ARM
#                        consumes waits for earlier m00 write responses
#   z2_window_write_tb   Zorro II writes to the Ethernet transmit and SD/USB
#                        windows go to DDR through m00, ahead of the command
#   z2_write_path_tb     the Zorro II memory write paths, safe, fast and
#                        early, with 68000 strobe timing: each write once, in
#                        order and on its byte lanes, when DTACK may come,
#                        abandoned cycles, AW and W backpressure, Amiga and
#                        fabric resets, ordering behind posted writes
#   write_path_tb        the two Zorro III memory write paths of a release
#                        build, safe and fast: each write once and in order,
#                        when DTACK may come, fabric resets, and the path
#                        changing under load; on the main board, on the Zorro
#                        III Fast RAM board, and between the two
#   bus_speed_tb         the early write path and the read-ahead line of a
#                        release build: each write once and in order, early
#                        DTACK only with the write port free, no read
#                        answered with data older than the line's contract
#                        allows, both under random storms; read data driven
#                        a clock before DTACK at the pins with any DOE
#                        timing; an Amiga reset around an early write, and
#                        strobe pairs behind a busy port.  Run three times:
#                        on the main board, with +FRAM on the Zorro III Fast
#                        RAM board, and with +BOARDS between the two
#   bus_probe_tb         the Zorro III bus probe of a ZORRO_BUS_PROBE build:
#                        its figures against the pins, and its experimental
#                        write paths, also with the release early write
#                        selected
# The Zorro III benches run on both write paths; +Z3_WRITE_FAST selects the
# fast one.  write_path_tb and bus_speed_tb switch the paths themselves.
# The Zorro II benches, the Zorro II publication test included, run on all
# three Zorro II paths; +Z2_WRITE_FAST and +Z2_WRITE_EARLY select two.
# ZORRO_RTL names another copy of mntzorro.v, to check a test against the
# RTL it is meant to fail on.  VARIANTS limits the publication test to z3
# or z2, one RTL copy at a time.  REFERENCE_RTL names a copy of mntzorro.v
# from before the fast write path: write_path_tb then also runs against it
# and the safe path must give every write its DTACK, and DDR every write, at
# the same times.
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

# the Zorro III and Zorro II memory write paths, as a log name and its plusarg
PATHS=(safe: fast:+Z3_WRITE_FAST)
Z2_PATHS=(safe: fast:+Z2_WRITE_FAST early:+Z2_WRITE_EARLY)

top=axi_order_tb
build "$top" "$BUILD/$top" "$RTL" "$ROOT/test/zorro_order/$top.v"
for path in "${PATHS[@]}"; do
    name="${path%%:*}"; arg="${path#*:}"
    run "$BUILD/$top" "$BUILD/$top/red_$name.log" "$top" +BYPASS_ORDERING $arg
    grep '^RESULT RED reproduced delayed-B stale read$' "$BUILD/$top/red_$name.log"
    run "$BUILD/$top" "$BUILD/$top/green_$name.log" "$top" $arg
    grep '^RESULT PASS m00 write/read ordering$' "$BUILD/$top/green_$name.log"
done

top=dtack_order_tb
build "$top" "$BUILD/$top" "$RTL" "$ROOT/test/zorro_order/$top.v"
for path in "${PATHS[@]}"; do
    name="${path%%:*}"; arg="${path#*:}"
    run "$BUILD/$top" "$BUILD/$top/green_$name.log" "$top" $arg
    grep '^RESULT PASS z3 read DTACK after data ' "$BUILD/$top/green_$name.log"
done

top=abandoned_cycle_tb
build "$top" "$BUILD/$top" "$RTL" "$ROOT/test/zorro_order/$top.sv"
for path in "${PATHS[@]}"; do
    name="${path%%:*}"; arg="${path#*:}"
    run "$BUILD/$top" "$BUILD/$top/green_$name.log" "$top" $arg
    grep '^RESULT PASS z3 abandoned cycles ' "$BUILD/$top/green_$name.log"
done

# Z3 is the committed define block.  Z2 is the same RTL with the ZORRO2
# switch selected, the way build_variant_bitstreams.sh writes it.
z2_rtl() {
    mkdir -p "$(dirname "$1")"
    sed -E -e 's|^//`define ZORRO2|`define ZORRO2|' \
           -e 's|^`define ZORRO3|//`define ZORRO3|' \
           -e 's|^`define VARIANT_SUPERDENISE|//`define VARIANT_SUPERDENISE|' \
           "$RTL" > "$1"
}

top=command_publication_tb
for variant in ${VARIANTS:-z3 z2}; do
    dir="$BUILD/${top}_$variant"
    rtl="$RTL"
    if [ "$variant" = z2 ]; then
        rtl="$dir/mntzorro_z2.v"
        z2_rtl "$rtl"
    fi
    build "$top" "$dir" "$rtl" "$ROOT/test/zorro_order/$top.sv"
    if [ "$variant" = z3 ]; then
        paths=("${PATHS[@]}")
    else
        paths=("${Z2_PATHS[@]}")
    fi
    for path in "${paths[@]}"; do
        name="${path%%:*}"; arg="${path#*:}"
        run "$dir" "$dir/${variant}_$name.log" "$top" $arg
        grep "^RESULT PASS Z${variant#z} command, read and doorbell follow DDR write responses$" \
            "$dir/${variant}_$name.log"
    done
done

top=z2_window_write_tb
z2_rtl "$BUILD/$top/mntzorro_z2.v"
build "$top" "$BUILD/$top" "$BUILD/$top/mntzorro_z2.v" "$ROOT/test/zorro_order/$top.sv"
for path in "${Z2_PATHS[@]}"; do
    name="${path%%:*}"; arg="${path#*:}"
    run "$BUILD/$top" "$BUILD/$top/green_$name.log" "$top" $arg
    grep '^RESULT PASS Z2 transmit and SD/USB window writes reach DDR before the command$' \
        "$BUILD/$top/green_$name.log"
done

top=z2_write_path_tb
z2_rtl "$BUILD/$top/mntzorro_z2.v"
build "$top" "$BUILD/$top" "$BUILD/$top/mntzorro_z2.v" "$ROOT/test/zorro_order/$top.sv"
for path in "${Z2_PATHS[@]}"; do
    name="${path%%:*}"; arg="${path#*:}"
    run "$BUILD/$top" "$BUILD/$top/green_$name.log" "$top" $arg
    grep "^RESULT PASS z2 $name write path:" "$BUILD/$top/green_$name.log"
done

top=write_path_tb
build "$top" "$BUILD/$top" "$RTL" "$ROOT/test/zorro_order/$top.sv"
run "$BUILD/$top" "$BUILD/$top/green.log" "$top" +TRACE
for line in 'z3 write paths,' 'z3 Fast RAM write paths,' 'z3 write paths with both boards'; do
    grep "^RESULT PASS $line" "$BUILD/$top/green.log"
done
if [ -n "${REFERENCE_RTL:-}" ]; then
    build "$top" "$BUILD/${top}_reference" "$REFERENCE_RTL" "$ROOT/test/zorro_order/$top.sv" \
        +define+WRITE_PATH_REFERENCE
    run "$BUILD/${top}_reference" "$BUILD/${top}_reference/reference.log" "$top" +TRACE
    grep '^RESULT REFERENCE safe path' "$BUILD/${top}_reference/reference.log"
    grep '^T ' "$BUILD/$top/green.log" > "$BUILD/$top/trace.txt"
    grep '^T ' "$BUILD/${top}_reference/reference.log" > "$BUILD/${top}_reference/trace.txt"
    cmp "$BUILD/$top/trace.txt" "$BUILD/${top}_reference/trace.txt"
    echo "RESULT PASS z3 safe write path matches the reference RTL in $(wc -l < "$BUILD/$top/trace.txt") trace lines"
fi

top=bus_speed_tb
build "$top" "$BUILD/$top" "$RTL" "$ROOT/test/zorro_order/$top.sv"
# the main board, then the same cases on the Fast RAM board
for part in main: fram:+FRAM; do
    log="$BUILD/$top/${part%%:*}.log"
    board=""
    if [ -n "${part#*:}" ]; then board="Fast RAM "; fi
    run "$BUILD/$top" "$log" "$top" ${part#*:}
    for line in 'early write path' 'read-ahead line' 'Amiga reset after an early DTACK' \
        'write behind a busy port' 'DTACK at the pins' 'DTACK stays at the pin' \
        'an early write retires the receive line' 'retire beats a hit on the same edge'; do
        grep "^RESULT PASS z3 $board$line" "$log"
    done
done
run "$BUILD/$top" "$BUILD/$top/boards.log" "$top" +BOARDS
grep '^RESULT PASS z3 both boards' "$BUILD/$top/boards.log"
grep '^RESULT PASS z3 Fast RAM program traffic' "$BUILD/$top/boards.log"

top=bus_probe_tb
build "$top" "$BUILD/$top" "$RTL" "$ROOT/test/zorro_order/$top.sv" +define+ZORRO_BUS_PROBE
run "$BUILD/$top" "$BUILD/$top/green.log" "$top"
grep '^RESULT PASS z3 bus probe,' "$BUILD/$top/green.log"
grep '^RESULT PASS z3 bus probe paths decide' "$BUILD/$top/green.log"
