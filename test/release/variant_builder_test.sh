#!/bin/bash
# Check default builder arguments and explicit overrides for every release
# variant, using stand-in builder commands on a scratch copy of the
# files the script edits. A wrong pick (e.g. the E7M RasterIX builder for the
# C28 zorro3-aga image) writes a wrong image to a release path.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/bootimage_work/variants"
cp "$ROOT/build_variant_bitstreams.sh" "$ROOT/mntzorro.v" "$WORK/"
cp "$ROOT/bootimage_work/variants/variant-matrix.sh" "$WORK/bootimage_work/variants/"
: > "$WORK/bootimage_work/zz9000_ps_wrapper.bit"

LOG="$WORK/builders.log"
cat > "$WORK/stub.sh" <<'EOF'
#!/bin/bash
# $1 = builder name, $2 = output path (absent for the canonical builder)
echo "$1 ${2:-canonical}" >> "$BUILDER_LOG"
[ -n "${2:-}" ] && : > "$2"
exit 0
EOF
chmod +x "$WORK/stub.sh"

cat > "$WORK/build_bitstream.sh" <<'EOF'
#!/bin/bash
{
    printf 'default'
    if [ "$#" -gt 0 ]; then
        printf ' %q' "$@"
    fi
    printf '\n'
} >> "$BUILDER_LOG"
if [ "$#" -ge 2 ] && [ "${@: -2:1}" = --output ]; then
    : > "${@: -1}"
fi
EOF
chmod +x "$WORK/build_bitstream.sh"

export BUILDER_LOG="$LOG"
unset BITSTREAM_BUILDER C28_BITSTREAM_BUILDER RASTERIX_BITSTREAM_BUILDER RASTERIX_C28_BITSTREAM_BUILDER

source "$ROOT/bootimage_work/variants/variant-matrix.sh"

failures=0
check_variants() {
    local mode=$1 variant bitstream capture_c28 elf_set expected actual
    while IFS='|' read -r variant bitstream _ _ _ _ _ _ _ capture_c28 elf_set; do
        case "$mode:$elf_set:$capture_c28" in
            default:rasterix:1) expected="default --rasterix --capture-c28 --rasterix-stencil --output $bitstream" ;;
            default:rasterix:0) expected="default --rasterix --rasterix-stencil --output $bitstream" ;;
            default::1) expected="default --capture-c28 --output $bitstream" ;;
            default:*) expected="default" ;;
            override:rasterix:1) expected="rasterix-c28 $bitstream" ;;
            override:rasterix:0) expected="rasterix $bitstream" ;;
            override::1) expected="c28 $bitstream" ;;
            override:*) expected="standard canonical" ;;
        esac
        : > "$LOG"
        (cd "$WORK" && ./build_variant_bitstreams.sh "$variant" > /dev/null)
        actual=$(cat "$LOG")
        if [ "$actual" != "$expected" ]; then
            echo "FAIL $mode $variant: expected '$expected', builder log '$actual'" >&2
            failures=$((failures + 1))
        else
            echo "PASS $mode $variant: $actual"
        fi
    done < <(variant_matrix_rows)
}

check_variants default
export BITSTREAM_BUILDER="./stub.sh standard"
export C28_BITSTREAM_BUILDER="./stub.sh c28"
export RASTERIX_BITSTREAM_BUILDER="./stub.sh rasterix"
export RASTERIX_C28_BITSTREAM_BUILDER="./stub.sh rasterix-c28"
check_variants override

if ! cmp -s "$ROOT/mntzorro.v" "$WORK/mntzorro.v"; then
    echo "FAIL mntzorro.v was not restored after the run" >&2
    failures=$((failures + 1))
fi

[ "$failures" -eq 0 ] || exit 1
echo "variant builder selection: all variants pass"
