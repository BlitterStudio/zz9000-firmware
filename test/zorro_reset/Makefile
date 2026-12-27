# SPDX-License-Identifier: GPL-3.0-or-later

FIRMWARE = ../../ZZ9000_proto.sdk/ZZ9000OS
SRC = $(FIRMWARE)/src
CC ?= cc
CFLAGS ?= -O2
CFLAGS += -std=c99 -Wall -Wextra -Werror -I$(SRC)

TESTS = build/zorro_reset_watch_test build/blitter_regs_test

.PHONY: test clean

test: $(TESTS)
	./build/zorro_reset_watch_test
	./build/blitter_regs_test

build/zorro_reset_watch_test: zorro_reset_watch_test.c $(SRC)/zorro_reset_watch.h
	mkdir -p build
	$(CC) $(CFLAGS) $< -o $@

build/blitter_regs_test: blitter_regs_test.c $(SRC)/blitter_regs.h $(SRC)/zz_video_modes.h
	mkdir -p build
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f $(TESTS)
