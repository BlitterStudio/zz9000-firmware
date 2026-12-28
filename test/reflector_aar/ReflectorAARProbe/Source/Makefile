# Makefile -- ReflectorAARProbe from its source, with either compiler, and
# its host test.
#
#   make gcc     m68k-amigaos-gcc (libnix): ReflectorAARProbe
#   make sasc    SAS/C 6.58, on the Amiga: ReflectorAARProbe_sasc
#                (the same as typing the sc line below in a Shell)
#   make test    the host's cc: Test/test_probecore -- the probe's portable
#                parts (probecore.c: the scene parser, the sum, the
#                comparison, the numbers, the rows, the return code for
#                every library error) and its data (probescene.c) against
#                ../Scene, ../Reference and Reference/Digests.txt
#
# Include/ holds reflectorzz.library's public headers, the only API the
# probe uses. probescene.c is the fixed scene and its reference sums: data,
# made from Reflector's renderer by its own build (Generator/ has the two
# programs that make it; they build only in Reflector's tree).
#
# Copyright (c) 2026 Marcus Gerards. MIT licence: see probecore.h.

CC      = m68k-amigaos-gcc
CFLAGS  = -m68000 -Os -std=gnu99 -noixemul -msasregparm -fno-peephole2 -fomit-frame-pointer \
          -Wall -Wextra -Wno-pointer-sign -Wno-int-conversion -IInclude -I.
SC      = sc
SRCS    = aarprobe.c probecore.c probescene.c
HDRS    = probecore.h probescene.h Include/libraries/reflectorzz.h Include/proto/reflectorzz.h

HOSTCC     = cc
HOSTCFLAGS = -O2 -std=c89 -Wall -Wextra -Wno-unused-parameter -ITest/shim -ITest -IInclude -I.
TESTSRCS   = Test/test_probecore.c probecore.c probescene.c
TESTHDRS   = Test/testkit.h Test/shim/exec/types.h Test/shim/utility/tagitem.h probecore.h \
             probescene.h Include/libraries/reflectorzz.h

.PHONY: gcc sasc test clean

gcc: ReflectorAARProbe

ReflectorAARProbe: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) $(SRCS) -s -o $@ -lamiga

sasc:
	$(SC) NOVERSION NOICONS NOSTACKCHECK PARAMETERS=REGISTERS DATA=FAR STRMERGE OPTIMIZE \
		IDIR=Include/ $(SRCS) LINK PROGRAMNAME=ReflectorAARProbe_sasc

test: test_probecore
	./test_probecore ../Scene/Showcase.rzzt ../Reference/Showcase.rzzp \
		../Reference/Digests.txt ../Reference/Showcase.ppm

test_probecore: $(TESTSRCS) $(TESTHDRS)
	$(HOSTCC) $(HOSTCFLAGS) $(TESTSRCS) -o $@

clean:
	rm -f ReflectorAARProbe ReflectorAARProbe_sasc test_probecore *.o *.lnk
