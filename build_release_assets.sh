#!/bin/bash
#
# Build release-ready firmware archives.
#
# Each archive mirrors the public firmware ZIP shape:
#   zz9000-firmware-<tag>-<variant>/BOOT.bin
#   zz9000-firmware-<tag>-<variant>/ZZ9000.CFG
#   zz9000-firmware-<tag>-<variant>/ZZ9K/*.ZZM
# CI can only package variants that already have a committed bitstream.
# Five release bitstreams use the standard firmware ELF. The two RasterIX
# images use the RasterIX-enabled ELF selected by their matrix column.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"
source bootimage_work/variants/variant-matrix.sh
PYTHON=${PYTHON:-python3}
QUALIFICATION_RECORD=${ZZ9000_QUALIFICATION_RECORD:-bootimage_work/variants/timing-qualification.json}

usage() {
    cat >&2 <<'EOF'
Usage: ./build_release_assets.sh [--tag TAG] [--output DIR] [--require-all]
                                 [--elf-set standard|rasterix]
                                 [--firmware-flavor SUFFIX]
                                 [--minigl-kit DIRECTORY]

Options:
  --tag TAG               Release/build label used in archive names
                          (default: local)
  --output DIR            Directory to write release assets into
                          (default: release)
  --require-all           Fail unless every release bitstream has a matching
                          passing timing qualification record
  --check-qualification   Validate all qualification records and exit
  --elf-set SET           Package rows requiring SET (default: standard).
                          Supported sets are standard and rasterix. The
                          RasterIX set requires ./build_firmware.sh --rasterix.
  --firmware-flavor SUFFIX
                          Append SUFFIX to each archive name, e.g. "diag"
                          produces zz9000-firmware-<tag>-<variant>-diag.zip.
                          This changes archive names only; it does not select
                          a firmware ELF or matrix rows.
                          CI should not use this for PAL/native-video
                          defaults; use ZZ9000.CFG instead.
  --minigl-kit DIRECTORY  Verified module-release directory containing
                          MINIGL.ZZM, MINIGL.KIT.json, and its source tarball.
EOF
}

TAG=local
OUT_DIR=release
REQUIRE_ALL=0
CHECK_QUALIFICATION=0
ELF_SET=standard
FIRMWARE_FLAVOR=
MINIGL_KIT_DIR=

while [ "$#" -gt 0 ]; do
    case "$1" in
        --tag)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --tag needs a value." >&2
                usage
                exit 1
            fi
            TAG=$2
            shift 2
            ;;
        --output)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --output needs a directory." >&2
                usage
                exit 1
            fi
            OUT_DIR=$2
            shift 2
            ;;
        --require-all)
            REQUIRE_ALL=1
            shift
            ;;
        --check-qualification)
            CHECK_QUALIFICATION=1
            shift
            ;;
        --elf-set)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --elf-set needs a value." >&2
                usage
                exit 1
            fi
            ELF_SET=$2
            shift 2
            ;;
        --firmware-flavor)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --firmware-flavor needs a value." >&2
                usage
                exit 1
            fi
            FIRMWARE_FLAVOR=$2
            shift 2
            ;;
        --minigl-kit)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --minigl-kit needs a directory." >&2
                usage
                exit 1
            fi
            MINIGL_KIT_DIR=$2
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            usage
            exit 1
            ;;
    esac
done

case "$ELF_SET" in
    standard|rasterix) ;;
    *)
        echo "ERROR: unknown firmware ELF set: $ELF_SET" >&2
        usage
        exit 1
        ;;
esac

validate_qualifications() {
    local args=("$QUALIFICATION_RECORD") row variant bitstream
    while IFS= read -r row; do
        IFS='|' read -r variant bitstream _ <<< "$row"
        args+=("$variant" "$bitstream" "${row##*|}")
    done < <(variant_matrix_rows)

    "$PYTHON" - "${args[@]}" <<'PY'
import hashlib
import json
from pathlib import Path
import sys

record_path = Path(sys.argv[1])
try:
    record = json.loads(record_path.read_text(encoding="utf-8"))
except (OSError, json.JSONDecodeError) as error:
    raise SystemExit(f"[release] invalid qualification record {record_path}: {error}")

if record.get("schema_version") != 1 or not isinstance(record.get("variants"), dict):
    raise SystemExit(f"[release] invalid qualification record schema: {record_path}")

errors = []
for index in range(2, len(sys.argv), 3):
    variant, bitstream_path, elf_set = sys.argv[index:index + 3]
    bitstream = Path(bitstream_path)
    entry = record["variants"].get(variant)
    if not bitstream.is_file():
        errors.append(f"{variant}: missing bitstream {bitstream_path}")
        continue
    if not isinstance(entry, dict):
        errors.append(f"{variant}: missing qualification record")
        continue
    required = (
        "bitstream", "sha256", "source_revision", "build_id",
        "placement_directive", "pixel_slack_ns", "overall_slack_ns",
        "i2s_slack_ns", "sii9022_slack_ns", "gate_passed",
    )
    missing = [field for field in required if field not in entry]
    if missing:
        errors.append(f"{variant}: qualification record missing {', '.join(missing)}")
        continue
    if entry["bitstream"] != bitstream_path:
        errors.append(f"{variant}: qualification bitstream path does not match release matrix")
        continue
    if entry["gate_passed"] is not True:
        errors.append(f"{variant}: qualification gate did not pass")
        continue
    if entry.get("rasterix_stencil", False) is not (elf_set == "rasterix"):
        errors.append(f"{variant}: stencil qualification does not match release matrix")
        continue
    actual = hashlib.sha256(bitstream.read_bytes()).hexdigest()
    if entry["sha256"] != actual:
        errors.append(f"{variant}: bitstream SHA256 does not match passing qualification")

if errors:
    print("[release] qualification failures:", file=sys.stderr)
    for error in errors:
        print(f"  - {error}", file=sys.stderr)
    raise SystemExit(1)
PY
}

if [ "$REQUIRE_ALL" -eq 1 ] || [ "$CHECK_QUALIFICATION" -eq 1 ]; then
    validate_qualifications
fi
if [ "$CHECK_QUALIFICATION" -eq 1 ]; then
    echo "[release] all release bitstreams match passing timing qualifications."
    exit 0
fi

FIRMWARE_ELF=ZZ9000_proto.sdk/ZZ9000OS/build/ZZ9000OS.elf
if [ "$ELF_SET" = rasterix ]; then
    EXPECTED_RASTERIX_STAMP=1
    EXPECTED_BUILD_COMMAND='./build_firmware.sh --rasterix'
else
    EXPECTED_RASTERIX_STAMP=0
    EXPECTED_BUILD_COMMAND='./build_firmware.sh'
fi
if [ ! -f ZZ9000_proto.sdk/ZZ9000OS/build/.minigl-rasterix ] ||
   [ "$(cat ZZ9000_proto.sdk/ZZ9000OS/build/.minigl-rasterix)" != "$EXPECTED_RASTERIX_STAMP" ]; then
    echo "ERROR: $ELF_SET package requires $EXPECTED_BUILD_COMMAND." >&2
    exit 1
fi

if ! command -v zip >/dev/null 2>&1; then
    echo "ERROR: zip not found on PATH." >&2
    exit 1
fi

if [ ! -f "$FIRMWARE_ELF" ]; then
    echo "ERROR: missing ZZ9000OS.elf; run ./build_firmware.sh first." >&2
    exit 1
fi

bash ./util/check_elf_vectors.sh "$FIRMWARE_ELF"

MODULE_DIR=ZZ9000_proto.sdk/ZZ9000OS/build/modules
make -C ZZ9000_proto.sdk/ZZ9000OS modules
for spec in "MPEG2 1 MPEG2 0x09000000 0x00200000" \
            "WEBM 2 WEBM 0x09200000 0x00400000" \
            "WEBP 3 WEBP 0x09600000 0x00200000"; do
    set -- $spec
    READELF=arm-none-eabi-readelf bash util/check_zzm_conformance.sh \
        "$MODULE_DIR/$(printf '%s' "$1" | tr A-Z a-z)/$1.elf" "$2" "$3" "$4" "$5"
done
for module in MPEG2.ZZM WEBM.ZZM WEBP.ZZM; do
    if [ ! -f "$MODULE_DIR/$module" ]; then
        echo "ERROR: missing built module $MODULE_DIR/$module." >&2
        exit 1
    fi
done

# Keep the modules alongside the archives for CI consumers that install a
# firmware artifact directly rather than unpacking a release ZIP.
mkdir -p "$OUT_DIR/ZZ9K"
cp "$MODULE_DIR"/*.ZZM "$OUT_DIR/ZZ9K/"
if [ -n "$MINIGL_KIT_DIR" ]; then
    sh ./util/stage_minigl_kit.sh "$MINIGL_KIT_DIR" "$OUT_DIR" --require-source
fi

variant_defs=()
while IFS= read -r def; do
    variant_defs+=("$def")
done < <(variant_matrix_release_rows "$ELF_SET")

mkdir -p "$OUT_DIR"
# Each pass deletes only the exact archive names it's about to (re)write,
# so other-flavor passes in the same output dir aren't disturbed.
for def in "${variant_defs[@]}"; do
    IFS='|' read -r variant _ _ _ <<< "$def"
    if [ -n "$FIRMWARE_FLAVOR" ]; then
        rm -f "$OUT_DIR/zz9000-firmware-${TAG}-${variant}-${FIRMWARE_FLAVOR}.zip"
    else
        rm -f "$OUT_DIR/zz9000-firmware-${TAG}-${variant}.zip"
    fi
done
TMP_DIR="$OUT_DIR/.tmp"
rm -rf "$TMP_DIR"
mkdir -p "$TMP_DIR"
trap 'rm -rf "$TMP_DIR"' EXIT

created=()
missing=()

for def in "${variant_defs[@]}"; do
    IFS='|' read -r variant bitstream label _ <<< "$def"

    if [ ! -f "$bitstream" ]; then
        missing+=("$variant ($bitstream)")
        continue
    fi

    if [ -n "$FIRMWARE_FLAVOR" ]; then
        archive_dir="zz9000-firmware-${TAG}-${variant}-${FIRMWARE_FLAVOR}"
        flavor_label=" [${FIRMWARE_FLAVOR}]"
    else
        archive_dir="zz9000-firmware-${TAG}-${variant}"
        flavor_label=""
    fi
    archive_root="$TMP_DIR/$archive_dir"
    boot_bin="$archive_root/BOOT.bin"
    zip_path="$OUT_DIR/${archive_dir}.zip"

    echo "[release] building $variant${flavor_label}: $label"
    mkdir -p "$archive_root"
    ./build_bootimage.sh --bitstream "$bitstream" --firmware "$FIRMWARE_ELF" \
        --output "$boot_bin"
    # Ship the (all-commented) sample config next to BOOT.bin so users
    # discover it; copying it to the SD card as-is changes nothing.
    cp ZZ9000.CFG "$archive_root/ZZ9000.CFG"
    mkdir -p "$archive_root/ZZ9K"
    if [ -n "$MINIGL_KIT_DIR" ]; then
        cp "$OUT_DIR/ZZ9K/MINIGL.ZZM" "$archive_root/ZZ9K/MINIGL.ZZM"
        cp "$OUT_DIR/ZZ9K/MINIGL.KIT.json" "$archive_root/ZZ9K/MINIGL.KIT.json"
    fi
    cp "$MODULE_DIR"/*.ZZM "$archive_root/ZZ9K/"

    rm -f "$zip_path"
    (
        cd "$TMP_DIR"
        zip -qr "../$(basename "$zip_path")" "$archive_dir"
    )
    created+=("$zip_path")

    # Only the unsuffixed zorro3 package refreshes the canonical local
    # BOOT.bin. The selected matrix row determines which ELF set produces it.
    if [ "$variant" = zorro3 ] && [ -z "$FIRMWARE_FLAVOR" ]; then
        cp "$boot_bin" bootimage_work/BOOT.bin
    fi
done

if [ "${#missing[@]}" -gt 0 ]; then
    if [ "$REQUIRE_ALL" -eq 1 ]; then
        echo "[release] missing required variant bitstreams:" >&2
    else
        echo "[release] missing optional variant bitstreams:" >&2
    fi
    printf '  - %s\n' "${missing[@]}" >&2
    if [ "$REQUIRE_ALL" -eq 1 ]; then
        exit 1
    fi
fi

if [ "${#created[@]}" -eq 0 ]; then
    echo "ERROR: no release archives created." >&2
    exit 1
fi

echo "[release] assets:"
while IFS= read -r asset; do
    ls -lh "$asset"
done < <(find "$OUT_DIR" -maxdepth 1 -type f -print | sort)
