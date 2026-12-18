#!/bin/sh
# Build and run the m68k-only picture DataType staging harness.
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

SDK_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OUTPUT_DIR=${ZZ9K_DATATYPE_STAGING_OUTPUT:-"$SDK_ROOT/build/datatype-verification"}
IMAGE=${ZZ9K_M68K_IMAGE:-amigadev/crosstools:m68k-amigaos@sha256:433c4ea5dd3a90a478b2040d70c9276b3199fe637083a03a24c2ca5faf6d450e}

mkdir -p "$OUTPUT_DIR"
OUTPUT_DIR=$(CDPATH= cd -- "$OUTPUT_DIR" && pwd)
MSYS_NO_PATHCONV=1 docker run --rm \
  -v "$SDK_ROOT:/src/sdk:ro" \
  -v "$OUTPUT_DIR:/out" \
  -w /work "$IMAGE" sh -c '
set -eu
mkdir -p /work/source/sdk
tar -C /src/sdk --exclude=build -cf - . | tar -C /work/source/sdk -xf -
cd /work/source/sdk
m68k-amigaos-gcc -fcommon -noixemul -nostartfiles -Os \
  -ffunction-sections -fdata-sections \
  -Iinclude -Ihost/include -Iamiga/include -Itools \
  tests/picture_datatype_staging_start.S \
  tests/picture_datatype_staging_test.c \
  -Wl,--gc-sections -o /out/picture_datatype_staging_test
'

# Use a relative program name: Vamos interprets drive-letter paths as Amiga volumes.
cd "$OUTPUT_DIR"
if command -v py >/dev/null 2>&1; then
  py -3 -m amitools.tools.vamos ./picture_datatype_staging_test
else
  python3 -m amitools.tools.vamos ./picture_datatype_staging_test
fi
