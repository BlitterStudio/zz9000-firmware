#!/bin/sh
# Differential Verilator test of the outside walk shortcut and the out-of-width pixel drop (rtl/rasterix/PATCHES.md,
# patches 0013 and 0014).
#   sh test/rasterix_walk/run.sh [--quick]     full set (8018 descriptors, about 4 minutes in Docker; with --quick
#                                              about 400, a CI smoke test; the hand-built corner cases and the
#                                              malformed bounding boxes are in every set)
#   XRES_MODE=1 sh test/rasterix_walk/run.sh   focused set of descriptors that straddle or lie right of x = 640
#                                              (also takes --quick)
# Verilator comes from the system when this is Linux and `verilator` is version 5 or newer (what CI installs);
# otherwise from a small local Docker image (ubuntu:24.04 + verilator, built on first use), which is the Windows
# path.  RIX_WALK_BACKEND=local|docker forces one.  PYTHON names the interpreter (default python3, then python).
# Output goes to $OUT.  Without OUT it is a new directory under ${TMPDIR:-/tmp} (%TEMP% on Windows), so nothing is
# written into the tree.  It is kept and its path is printed first.  Every run clears the previous results in $OUT.
# Builds three variants of Rasterizer.v against the real AttributeInterpolatorX:
#   base : the upstream Rasterizer.v, rebuilt in $OUT/base_rtl by reverting patches 0014 and 0013 on a copy of
#          the vendored tree (BASE_RTL overrides it with a directory that holds the original Rasterizer.v)
#   sc0  : vendored Rasterizer.v with ENABLE_OUTSIDE_WALK_SHORTCUT=0 (must equal base clock for clock)
#   sc1  : vendored Rasterizer.v with ENABLE_OUTSIDE_WALK_SHORTCUT=1 (the setting RasterIXRenderCore selects)
# Checks, per descriptor: accepted interpolator beats (all attributes, tspx/tspy/index, tkeep, tlast) of
# sc1 == base with no stall and with three random back-pressure patterns, except that sc1 drops the pixel beats of
# an out-of-width descriptor at x >= 640 (compare.py xdrop); per-clock Rasterizer stream of base/sc0/sc1 == the
# Python port; sc0 raw stream == base raw stream.  A failed build, a crashed simulation or one that does not print
# its "done N triangles" line (for instance a TIMEOUT) fails the run.
set -eu
export PYTHONDONTWRITEBYTECODE=1
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
CAND=${CAND_RTL:-$ROOT/rtl/rasterix/RasterIX}          # directory holding the candidate Rasterizer.v
if [ -z "${OUT:-}" ]; then OUT=$(mktemp -d "${TMPDIR:-${TEMP:-/tmp}}/rix-walk.XXXXXX"); fi
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
echo "rasterix_walk: output in $OUT"
rm -f "$OUT"/out_*.txt "$OUT"/raw_*.txt "$OUT"/clk_*.txt
QUICK=""; [ "${1:-}" = "--quick" ] && QUICK="--quick"
PY=${PYTHON:-python3}; "$PY" -c '' >/dev/null 2>&1 || PY=python
if [ -n "${BASE_RTL:-}" ]; then
  BASE=$BASE_RTL                                         # directory holding the original Rasterizer.v + all deps (parent has Float/)
else
  PAT=$ROOT/rtl/rasterix/patches
  rm -rf "$OUT/base_rtl" "$OUT/base_src"
  mkdir -p "$OUT/base_src/rtl/rasterix"
  cp -R "$ROOT/rtl/rasterix/RasterIX" "$ROOT/rtl/rasterix/Float" "$OUT/base_src/rtl/rasterix/"
  # a git root of its own: without one git apply can skip every path of the patch
  git -C "$OUT/base_src" init -q
  for p in 0014-rasterizer-drop-out-of-width-pixels 0013-rasterizer-outside-walk-shortcut; do
    git -C "$OUT/base_src" apply -R --include=rtl/rasterix/RasterIX/Rasterizer.v "$PAT/$p.patch"
  done
  mkdir -p "$OUT/base_rtl"
  mv "$OUT/base_src/rtl/rasterix/RasterIX" "$OUT/base_src/rtl/rasterix/Float" "$OUT/base_rtl/"
  rm -rf "$OUT/base_src"
  BASE=$OUT/base_rtl/RasterIX
fi
XR=""; [ -n "${XRES_MODE:-}" ] && XR="--xres"
"$PY" "$HERE/gen_tris.py" "$OUT/tris.txt" $QUICK $XR

# The simulation steps, run by bash either here or in the container.  Inputs: RTL (holds RasterIX/ and Float/ of the
# base), CAND, T (this directory), O (output directory), JOBS.  Results are written to $O; objects stay in $O/work.
cat > "$OUT/sim.sh" <<'SIM'
set -eu
W=$O/work; rm -rf "$W"; mkdir -p "$W"; cd "$W"
cp "$T/tb.sv" "$T"/attr_*.svh "$O/tris.txt" .
# the candidate directory shadows the base one for Rasterizer.v only: build with the file listed explicitly
build() { # name rtl_file defines...
  n=$1; f=$2; shift 2
  verilator --binary --timing -Wno-fatal -Wno-lint -Wno-style -O1 -j "$JOBS" -I"$RTL/RasterIX" -y "$RTL/RasterIX" -y "$RTL/Float/rtl/float" \
    --top-module tb -Mdir "obj_$n" "$@" tb.sv "$f" -o "tb_$n" > "build_$n.log" 2>&1 || { echo "build $n failed"; tail -40 "build_$n.log"; return 1; }
  [ -x "obj_$n/tb_$n" ] || { echo "build $n made no binary"; tail -20 "build_$n.log"; return 1; }
}
run() { # name stall stride
  n=$1; stall=$2; stride=$3; log=run_${n}_s$stall.log
  "./obj_$n/tb_$n" +TRIS=tris.txt +OUT="$O/out_${n}_s$stall.txt" +RAW="$O/raw_${n}.txt" +CLK="$O/clk_${n}_s$stall.txt" \
    +STALL="$stall" +STRIDE="$stride" > "$log" 2>&1 || { echo "run $n stall $stall failed"; tail -20 "$log"; return 1; }
  grep -v '^- tb.sv' "$log" || true
  grep -q '^done ' "$log" || { echo "run $n stall $stall did not finish"; tail -20 "$log"; return 1; }
}
# wait for every pid: a plain `wait` hides a failed job
waitall() { rc=0; for p in "$@"; do wait "$p" || rc=1; done; return $rc; }
build base "$RTL/RasterIX/Rasterizer.v" & P1=$!
build sc0 "$CAND/Rasterizer.v" -DCAND -GSC=0 & P2=$!
build sc1 "$CAND/Rasterizer.v" -DCAND -GSC=1 & P3=$!
waitall $P1 $P2 $P3
run base 0 1 & P1=$!; run sc0 0 1 & P2=$!; run sc1 0 1 & P3=$!
waitall $P1 $P2 $P3
run base 1 5 & P1=$!; run sc1 1 5 & P2=$!; run base 2 5 & P3=$!; run sc1 2 5 & P4=$!
waitall $P1 $P2 $P3 $P4
run base 3 23 & P1=$!; run sc1 3 23 & P2=$!
waitall $P1 $P2
SIM

local_ok() {
  [ "$(uname -s)" = Linux ] && command -v verilator >/dev/null 2>&1 &&
    verilator --version | awk '{ split($2, v, "."); exit !(v[1] >= 5) }'
}
BACKEND=${RIX_WALK_BACKEND:-auto}
if [ "$BACKEND" = auto ]; then
  if local_ok; then BACKEND=local; else BACKEND=docker; fi
fi
if [ "$BACKEND" = local ]; then
  command -v verilator >/dev/null 2>&1 || { echo "rasterix_walk: RIX_WALK_BACKEND=local needs verilator 5 or newer" >&2; exit 2; }
  RTL=$(cd "$(dirname "$BASE")" && pwd) CAND=$CAND T=$HERE O=$OUT JOBS=$(nproc 2>/dev/null || echo 4) \
    timeout 3000 bash "$OUT/sim.sh"
else
  command -v docker >/dev/null 2>&1 || { echo "rasterix_walk: needs Verilator 5 on Linux or Docker" >&2; exit 2; }
  to_host() { if command -v cygpath >/dev/null 2>&1; then cygpath -m "$1"; else printf '%s' "$1"; fi; }
  IMG=rix-walk-verilator
  if ! docker image inspect $IMG >/dev/null 2>&1; then
    printf 'FROM ubuntu:24.04\nRUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends verilator g++ make libc6-dev >/dev/null\n' | docker build -q -t $IMG - >/dev/null
  fi
  export MSYS_NO_PATHCONV=1
  timeout 3000 docker run --rm -v "$(to_host "$(dirname "$BASE")"):/rtl:ro" -v "$(to_host "$CAND"):/cand:ro" -v "$(to_host "$HERE"):/t:ro" \
    -v "$(to_host "$OUT"):/out" -e RTL=/rtl -e CAND=/cand -e T=/t -e O=/out -e JOBS=5 $IMG bash /out/sim.sh
fi
cd "$HERE"
fail=0
SAMPLE=${SAMPLE:-9}
MODE=xdrop
$PY compare.py diff "$OUT/out_base_s0.txt" "$OUT/out_sc0_s0.txt" || fail=1
for s in 0 1 2 3; do $PY compare.py xdrop "$OUT/out_base_s$s.txt" "$OUT/out_sc1_s$s.txt" "$OUT/tris.txt" || fail=1; done
if cmp -s "$OUT/raw_base.txt" "$OUT/raw_sc0.txt"; then
  echo "raw per-clock stream: sc0 == base (byte identical)"
else
  echo "raw per-clock stream: sc0 != base"; fail=1
fi
$PY compare.py raw "$OUT/raw_base.txt" "$OUT/tris.txt" base --sample "$SAMPLE" || fail=1
$PY compare.py raw "$OUT/raw_sc1.txt" "$OUT/tris.txt" "$MODE" --sample "$SAMPLE" || fail=1
$PY compare.py perf "$OUT/clk_base_s0.txt" "$OUT/clk_sc1_s0.txt"
[ -n "${XRES_MODE:-}" ] || $PY compare.py stats "$OUT/tris.txt" --sample $((SAMPLE * 3))

if [ "$fail" -eq 0 ]; then echo "RESULT: PASS"; else echo "RESULT: FAIL"; exit 1; fi
