# SPDX-License-Identifier: GPL-3.0-or-later
CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra

SRC_DIR := ../../ZZ9000_proto.sdk/ZZ9000OS/src
BUILD_DIR := build
TARGET := $(BUILD_DIR)/random_source_test

# --gc-sections drops the parts of sdk_crypto.c that need BearSSL.
SOURCES := random_source_test.c $(SRC_DIR)/random_source.c $(SRC_DIR)/sdk_crypto.c
DEPS := vectors.h $(SRC_DIR)/random_source.h $(SRC_DIR)/sdk_crypto.h

.PHONY: test clean

test: $(TARGET)
	$(TARGET)

$(TARGET): $(SOURCES) $(DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) -I$(SRC_DIR) $(CFLAGS) -Werror -ffunction-sections -fdata-sections \
		-Wl,--gc-sections -o $@ $(SOURCES)

clean:
	rm -rf $(BUILD_DIR)
