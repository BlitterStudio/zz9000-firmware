CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra

SRC_DIR := ../../ZZ9000_proto.sdk/ZZ9000OS/src
MOCK_DIR := mock
BUILD_DIR := build
TARGET := $(BUILD_DIR)/fwupdate_test
REBOOT_TARGET := $(BUILD_DIR)/host_reboot_test

CPPFLAGS += -I$(MOCK_DIR) -I$(SRC_DIR)
# fw_update.c uses zlib's crc32(), as the firmware does.
LDLIBS := -lz

SOURCES := fwupdate_test.c fatfs_mock.c $(SRC_DIR)/fw_update.c
DEPS := fatfs_mock.h $(MOCK_DIR)/ff.h $(MOCK_DIR)/xil_cache.h $(SRC_DIR)/fw_update.h
REBOOT_SOURCES := host_reboot_test.c $(SRC_DIR)/host_reboot.c
REBOOT_DEPS := $(SRC_DIR)/host_reboot.h $(SRC_DIR)/zz_config.h $(SRC_DIR)/zz_regs.h

.PHONY: test clean

test: $(TARGET) $(REBOOT_TARGET)
	$(TARGET)
	$(REBOOT_TARGET)

$(TARGET): $(SOURCES) $(DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(SOURCES) $(LDLIBS)

$(REBOOT_TARGET): $(REBOOT_SOURCES) $(REBOOT_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Werror -o $@ $(REBOOT_SOURCES)

clean:
	rm -rf $(BUILD_DIR)
