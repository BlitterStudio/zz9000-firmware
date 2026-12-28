# test/media_gl -- a film from a media session into MiniGL textures (README.md).
#
#   make -C test/media_gl MINIGL_SDK=<dir>   zz9k-media-gl, for the Amiga
#   make -C test/media_gl film               test.mpg, with ffmpeg
#
# MINIGL_SDK is a MiniGL client SDK: minigl-shared-library/include/ with
# proto/minigl.h, and lib/libminigl.a. It is not part of this repository, so
# the CI does not build this program.

# The settings of the SDK tools. Do not change them without a test: built with
# GCC 16.2 and "-O2 -m68060 -m68881" instead, the program reset the test machine
# (A4000, 68060). The cause is not known.
CC         = m68k-amigaos-gcc
CFLAGS     = -Os -fcommon -noixemul -std=gnu99 -Wall
MINIGL_SDK =
SDK        = ../../sdk
INCLUDES   = -I$(SDK)/include -I$(SDK)/host/include -I$(SDK)/amiga/include -I$(SDK)/tools

.PHONY: all film clean

all: zz9k-media-gl

zz9k-media-gl: zz9k-media-gl.c $(SDK)/host/src/zz9k_host.c $(SDK)/tools/zz9k-mediaout-logic.h
	@test -n "$(MINIGL_SDK)" || { echo "set MINIGL_SDK, see README.md"; exit 1; }
	$(CC) $(CFLAGS) $(INCLUDES) \
	  -I$(MINIGL_SDK)/minigl-shared-library/include \
	  zz9k-media-gl.c $(SDK)/host/src/zz9k_host.c -s -o $@ \
	  -L$(MINIGL_SDK)/lib -lminigl -lm -lamiga

film: test.mpg

test.mpg:
	ffmpeg -v error -f lavfi -i testsrc2=size=640x360:rate=25:duration=6 -an \
	  -c:v mpeg1video -b:v 2500k -maxrate 4000k -bufsize 1000k -g 12 -bf 2 \
	  -pix_fmt yuv420p -f mpeg $@

clean:
	rm -f zz9k-media-gl test.mpg
