#!/bin/bash
# NEON exactness tests for MiniGL GL_MODULATE and RGB565 texture uploads.
#
# The NEON branch only exists on ARM, so the test builds for armhf with the
# module's CPU flags and runs under qemu-arm in Docker.
#
# Usage: test/minigl_neon/run.sh
set -euo pipefail

repo="$(cd "$(dirname "$0")/../.." && pwd)"

MSYS_NO_PATHCONV=1 docker run --rm -v "$repo:/src:ro" ubuntu:24.04 bash -c '
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq >/dev/null
apt-get install -y -qq gcc-arm-linux-gnueabihf libc6-dev-armhf-cross \
    qemu-user >/dev/null
F=/src/ZZ9000_proto.sdk/ZZ9000OS/src
CC=arm-linux-gnueabihf-gcc
CF="-mcpu=cortex-a9 -marm -mfpu=neon -mfloat-abi=hard -O2 -fno-strict-aliasing
    -std=c99 -Wall -Wextra -Werror -DMINIGL_HOST_TEST -I$F"
mkdir -p /b && cd /b
$CC $CF -o modulate_neon_test /src/test/minigl_neon/modulate_neon_test.c \
    $F/minigl_raster.c $F/minigl_lighting.c $F/minigl_platform.c \
    $F/mw_draw.c $F/minigl_rix_backend.c $F/rix_cmd.c $F/rix_texture.c \
    $F/rix_setup.c $F/rix_drv.c $F/minigl_present.c -lm -static
qemu-arm ./modulate_neon_test
$CC $CF -o test_mw_texture /src/test/minigl_v9/test_mw_texture.c \
    $F/mw_texture.c -lm -static
qemu-arm ./test_mw_texture
'
