#!/bin/bash
# NEON exactness test of the shared-buffer media converter
# (media_neon_test.c).
#
# The kernels only exist on ARM, so the test builds for armhf with the
# firmware's flags and runs under qemu-arm in Docker. It compares the NEON
# build of sdk_media_output.c with a scalar build of the same file, then runs
# the host suite test/media/media_output_test.c against the NEON build, whose
# reference shares no code with the converter.
#
# Usage: test/media_neon/run.sh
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
# The firmware flags of this file (ZZ9000OS/Makefile).
FW="-mcpu=cortex-a9 -marm -mfpu=neon -mfloat-abi=hard -O2 -fno-strict-aliasing"
CF="$FW -std=c99 -Wall -Wextra -Werror -I$F"
# A job holds a 32-bit card address, the width of a pointer on ARM.
mkdir -p /b && cd /b
$CC $CF -c $F/sdk_media_output.c -o neon.o
$CC $CF -c $F/sdk_media_subpicture.c -o subpicture.o
rename=
for f in check job_bytes fixed_palette convert; do
    rename="$rename -Dsdk_media_output_$f=sdk_media_output_${f}_scalar"
done
$CC $CF -DSDK_MEDIA_OUTPUT_NO_NEON $rename \
    -c $F/sdk_media_output.c -o scalar.o
# A NEON build that lost its kernels would compare scalar with scalar.
arm-linux-gnueabihf-objdump -d neon.o > neon.s
grep -q vqrshrun neon.s
$CC $CF -o media_neon_test /src/test/media_neon/media_neon_test.c \
    neon.o scalar.o subpicture.o -static
qemu-arm ./media_neon_test
$CC $CF -I/src/sdk/include -o media_output_test \
    /src/test/media/media_output_test.c neon.o subpicture.o -static
qemu-arm ./media_output_test
'
