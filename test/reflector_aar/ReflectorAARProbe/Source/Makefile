# Makefile -- ReflectorAARProbe from its source, with either compiler.
#
#   make gcc     m68k-amigaos-gcc (libnix): ReflectorAARProbe
#   make sasc    SAS/C 6.58, on the Amiga: ReflectorAARProbe_sasc
#                (the same as typing the sc line below in a Shell)
#
# Include/ holds reflectorzz.library's public headers, the only API the
# probe uses. probescene.c is the fixed scene and its reference sums: data,
# made from Reflector's renderer by its own build.
#
# Copyright (c) 2026 Marcus Gerards. MIT licence: see probecore.h.

CC      = m68k-amigaos-gcc
CFLAGS  = -m68000 -Os -std=gnu99 -noixemul -msasregparm -fno-peephole2 -fomit-frame-pointer \
          -Wall -Wextra -Wno-pointer-sign -Wno-int-conversion -IInclude -I.
SC      = sc
SRCS    = aarprobe.c probecore.c probescene.c
HDRS    = probecore.h probescene.h Include/libraries/reflectorzz.h Include/proto/reflectorzz.h

.PHONY: gcc sasc clean

gcc: ReflectorAARProbe

ReflectorAARProbe: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) $(SRCS) -s -o $@ -lamiga

sasc:
	$(SC) NOVERSION NOICONS NOSTACKCHECK PARAMETERS=REGISTERS DATA=FAR STRMERGE OPTIMIZE \
		IDIR=Include/ $(SRCS) LINK PROGRAMNAME=ReflectorAARProbe_sasc

clean:
	rm -f ReflectorAARProbe ReflectorAARProbe_sasc *.o *.lnk
