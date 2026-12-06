CC ?= cc
CFLAGS ?= -O2 -g
PYTHON ?= python3

SRC_DIR := ../../ZZ9000_proto.sdk/ZZ9000OS/src
BUILD_DIR := build
TARGET := $(BUILD_DIR)/rtg_regression
WINDOW_COPY_TARGET := $(BUILD_DIR)/aar_window_copy_test
WINDOW_COPY_SRCS := aar_window_copy_test.c $(SRC_DIR)/surface_allocator.c $(SRC_DIR)/sdk_smp_lock.c
WINDOW_COPY_HEADERS := aar_window_copy.h memorymap.h surface_allocator.h sdk_smp_lock.h

CPPFLAGS += -D_POSIX_C_SOURCE=200809L -I$(SRC_DIR)
WARNINGS := -Wall -Wextra -Wno-int-to-pointer-cast -Wno-unused-parameter
WARNINGS += -Wno-implicit-fallthrough -Wno-type-limits -Wno-unused-but-set-variable
LDLIBS := -lm

.PHONY: test bench window-copy clean

test: $(TARGET) window-copy
	$(TARGET)
	$(PYTHON) pitch_contract_test.py

bench: $(TARGET)
	$(TARGET) --bench

$(TARGET): rtg_regression.c $(SRC_DIR)/gfx.c $(SRC_DIR)/gfx.h $(SRC_DIR)/video.h $(SRC_DIR)/zz_video_modes.h
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) -o $@ rtg_regression.c $(SRC_DIR)/gfx.c $(LDLIBS)

window-copy: $(WINDOW_COPY_TARGET)
	$(WINDOW_COPY_TARGET)

$(WINDOW_COPY_TARGET): $(WINDOW_COPY_SRCS) $(addprefix $(SRC_DIR)/,$(WINDOW_COPY_HEADERS))
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -o $@ $(WINDOW_COPY_SRCS)

clean:
	rm -rf $(BUILD_DIR)
