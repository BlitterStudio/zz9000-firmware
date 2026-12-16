# AAR block stores (block_store.c, block_store_job.c) and FAT extent maps
# (fat_extent.c) over the firmware's own FatFs sources, with a RAM disk in
# place of the SD card.
# FatFs here assumes 32-bit DWORDs, so the suite is built for i386.
#
# SPDX-License-Identifier: GPL-3.0-or-later

CC ?= cc
include ../../sdk/aar.mk
SRC_DIR := ../../ZZ9000_proto.sdk/ZZ9000OS/src
BSP := ../../ZZ9000_proto.sdk/zz9000_bsp_new/ps7_cortexa9_0
BUILD_DIR := build
TARGET := $(BUILD_DIR)/block_store_test

ARCH := -m32
CPPFLAGS := -I. -I$(SRC_DIR) -I$(BSP)/include -I$(AAR_DIR)/include
CFLAGS := $(ARCH) -std=c11 -O2 -g -Wall -Wextra
WERROR := -Werror

SOURCES := block_store_test.c ramdisk.c $(SRC_DIR)/block_store.c \
	$(SRC_DIR)/block_store_job.c $(SRC_DIR)/fat_extent.c
DEPS := ramdisk.h $(SRC_DIR)/block_store.h $(SRC_DIR)/block_store_admin.h \
	$(SRC_DIR)/block_store_job.h $(SRC_DIR)/fat_extent.h

.PHONY: test clean

test: $(TARGET)
	$(TARGET)

# The vendor FatFs source is built as shipped, without -Werror.
$(BUILD_DIR)/ff.o: $(BSP)/libsrc/xilffs_v4_0/src/ff.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -w -c -o $@ $<

$(TARGET): $(SOURCES) $(DEPS) $(BUILD_DIR)/ff.o
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WERROR) -o $@ $(SOURCES) $(BUILD_DIR)/ff.o

clean:
	rm -rf $(BUILD_DIR)
