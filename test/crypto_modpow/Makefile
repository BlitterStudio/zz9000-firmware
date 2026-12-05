CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra

SRC_DIR := ../../ZZ9000_proto.sdk/ZZ9000OS/src
BUILD_DIR := build
TARGET := $(BUILD_DIR)/sdk_modpow_test

# sdk_crypto.c with the BearSSL i31 big-integer code; --gc-sections drops
# the rest of sdk_crypto.c, whose other BearSSL modules are not linked.
SOURCES := sdk_modpow_test.c $(SRC_DIR)/sdk_crypto.c $(wildcard $(SRC_DIR)/bearssl/i31_*.c) \
	$(SRC_DIR)/bearssl/ccopy.c $(SRC_DIR)/bearssl/i32_div32.c
DEPS := modpow_vectors.h $(SRC_DIR)/sdk_crypto.h

.PHONY: test clean

test: $(TARGET)
	$(TARGET)

$(TARGET): $(SOURCES) $(DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) -I$(SRC_DIR) $(CFLAGS) -Werror -ffunction-sections -fdata-sections \
		-Wl,--gc-sections -o $@ $(SOURCES)

clean:
	rm -rf $(BUILD_DIR)
