CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra

SRC_DIR := ../../ZZ9000_proto.sdk/ZZ9000OS/src
BUILD_DIR := build
TARGET := $(BUILD_DIR)/scheduler_test

CPPFLAGS += -DTASKQ_HOST_TEST -DSCHEDULER_PUBLISH_HOST_TEST -DSCHEDULER_CLEAN_HOST_TEST -I$(SRC_DIR)

SOURCES := scheduler_test.c $(SRC_DIR)/scheduler.c $(SRC_DIR)/scheduler_arm.c
DEPS := $(SRC_DIR)/scheduler.h

HOST_TARGET := $(BUILD_DIR)/minigl_host_test
HOST_CPPFLAGS := -DTASKQ_HOST_TEST -I$(SRC_DIR)
HOST_SOURCES := minigl_host_test.c $(SRC_DIR)/zzm_minigl_host.c
HOST_DEPS := $(SRC_DIR)/zzm_minigl_host.h

FALLBACK_RECOVERY_TARGET := $(BUILD_DIR)/fallback_recovery_test
FALLBACK_RECOVERY_CPPFLAGS := -DTASKQ_HOST_TEST -I$(SRC_DIR)
FALLBACK_RECOVERY_SOURCES := fallback_recovery_test.c $(SRC_DIR)/scheduler.c
FALLBACK_RECOVERY_DEPS := $(SRC_DIR)/scheduler.h

QUIESCE_POST_TARGET := $(BUILD_DIR)/quiesce_post_test
QUIESCE_POST_CPPFLAGS := -DTASKQ_HOST_TEST -I$(SRC_DIR)
QUIESCE_POST_SOURCES := quiesce_post_test.c $(SRC_DIR)/scheduler.c
QUIESCE_POST_DEPS := $(SRC_DIR)/scheduler.h

SMP_LOCK_TARGET := $(BUILD_DIR)/smp_lock_test
SMP_LOCK_CPPFLAGS := -DSMP_LOCK_HOST_TEST -I$(SRC_DIR)
SMP_LOCK_SOURCES := smp_lock_test.c $(SRC_DIR)/sdk_smp_lock.c
SMP_LOCK_DEPS := $(SRC_DIR)/sdk_smp_lock.h
SMP_LOCK_LDLIBS := -lpthread

L2_MAINT_TARGET := $(BUILD_DIR)/l2_maint_test
L2_MAINT_CPPFLAGS := -DL2_MAINT_HOST_TEST -DSMP_LOCK_HOST_TEST -I$(SRC_DIR)
L2_MAINT_SOURCES := l2_maint_test.c $(SRC_DIR)/l2_maint.c $(SRC_DIR)/sdk_smp_lock.c
L2_MAINT_DEPS := $(SRC_DIR)/l2_maint.h $(SRC_DIR)/sdk_smp_lock.h $(SRC_DIR)/scheduler.h

OFFLOAD_PARAMS_TARGET := $(BUILD_DIR)/offload_params_test
OFFLOAD_PARAMS_CPPFLAGS := -DTASKQ_HOST_TEST -I$(SRC_DIR)
OFFLOAD_PARAMS_SOURCES := offload_params_test.c $(SRC_DIR)/scheduler.c
OFFLOAD_PARAMS_DEPS := $(SRC_DIR)/scheduler.h $(SRC_DIR)/sdk_offload_params.h

DECODE_RECLAIM_TARGET := $(BUILD_DIR)/decode_reclaim_test
DECODE_RECLAIM_CPPFLAGS := -I$(SRC_DIR)
DECODE_RECLAIM_SOURCES := decode_reclaim_test.c $(SRC_DIR)/sdk_decode_reclaim.c
DECODE_RECLAIM_DEPS := $(SRC_DIR)/sdk_decode_reclaim.h

LZH_DTEXT_RECLAIM_TARGET := $(BUILD_DIR)/lzh_dtext_reclaim_test
LZH_DTEXT_RECLAIM_CPPFLAGS := -I$(SRC_DIR)/lzh -DHAVE_CONFIG_H -I$(SRC_DIR)
LZH_DTEXT_RECLAIM_SOURCES := lzh_dtext_reclaim_test.c $(SRC_DIR)/lzh/zz9k_lzh_support.c
LZH_DTEXT_RECLAIM_DEPS := $(SRC_DIR)/lzh/zz9k_lzh.h

LZH_DECODE_CONTRACT_TARGET := $(BUILD_DIR)/lzh_decode_contract_test
LZH_DECODE_CONTRACT_CPPFLAGS := -I$(SRC_DIR)/lzh -DHAVE_CONFIG_H -I$(SRC_DIR)
LZH_DECODE_CONTRACT_SOURCES := lzh_decode_contract_test.c $(SRC_DIR)/lzh/sdk_decompress_lzh.c
LZH_DECODE_CONTRACT_DEPS := $(SRC_DIR)/lzh/zz9k_lzh.h

# The MAILBOX_POLL_DEADLINE_US decision, driven through a model of the poll site.
POLL_DEADLINE_TARGET := $(BUILD_DIR)/mailbox_poll_deadline_test
CPU_CLOCK_TARGET := $(BUILD_DIR)/cpu_clock_test

.PHONY: test clean host smp_lock l2_maint offload_params decode_reclaim lzh_dtext_reclaim lzh_decode_contract fallback_recovery quiesce_post poll_deadline

test: $(TARGET) $(HOST_TARGET) $(L2_MAINT_TARGET) $(FALLBACK_RECOVERY_TARGET) $(QUIESCE_POST_TARGET) $(POLL_DEADLINE_TARGET) $(CPU_CLOCK_TARGET)
	$(TARGET)
	$(HOST_TARGET)
	$(L2_MAINT_TARGET)
	$(FALLBACK_RECOVERY_TARGET)
	$(QUIESCE_POST_TARGET)
	$(POLL_DEADLINE_TARGET)
	$(CPU_CLOCK_TARGET)
	$(CPU_CLOCK_TARGET) entry-lock-failure
	$(CPU_CLOCK_TARGET) wake-lock-failure
	fdiv=41; while [ $$fdiv -le 66 ]; do \
		$(CPU_CLOCK_TARGET) overclock $$(( (fdiv * 50 + 1) / 3 )) || exit 1; \
		fdiv=$$((fdiv + 1)); \
	done
	$(CPU_CLOCK_TARGET) overclock 1100 lock-failure
	$(CPU_CLOCK_TARGET) overclock 1100 shared-pll
	for mhz in 667 683 900 1100; do \
		$(CPU_CLOCK_TARGET) thermal $$mhz || exit 1; \
	done

$(CPU_CLOCK_TARGET): cpu_clock_test.c cpu_clock_test_hw.h $(SRC_DIR)/cpu_clock.c \
		$(SRC_DIR)/cpu_clock.h $(SRC_DIR)/cpu_clock_policy.h $(SRC_DIR)/zz_regs.h $(SRC_DIR)/watchdog.h \
		$(SRC_DIR)/adc.h
	@mkdir -p $(BUILD_DIR)
	$(CC) -I. -I$(SRC_DIR) $(CFLAGS) -Werror -DCPU_CLOCK_HOST_TEST -o $@ cpu_clock_test.c $(SRC_DIR)/cpu_clock.c

poll_deadline: $(POLL_DEADLINE_TARGET)
	$(POLL_DEADLINE_TARGET)

$(POLL_DEADLINE_TARGET): mailbox_poll_deadline_test.c $(SRC_DIR)/mailbox_poll_deadline.h
	@mkdir -p $(BUILD_DIR)
	$(CC) -I$(SRC_DIR) $(CFLAGS) -Werror -o $@ mailbox_poll_deadline_test.c

fallback_recovery: $(FALLBACK_RECOVERY_TARGET)
	$(FALLBACK_RECOVERY_TARGET)

$(FALLBACK_RECOVERY_TARGET): $(FALLBACK_RECOVERY_SOURCES) $(FALLBACK_RECOVERY_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(FALLBACK_RECOVERY_CPPFLAGS) $(CFLAGS) -o $@ $(FALLBACK_RECOVERY_SOURCES)

quiesce_post: $(QUIESCE_POST_TARGET)
	$(QUIESCE_POST_TARGET)

$(QUIESCE_POST_TARGET): $(QUIESCE_POST_SOURCES) $(QUIESCE_POST_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(QUIESCE_POST_CPPFLAGS) $(CFLAGS) -o $@ $(QUIESCE_POST_SOURCES)

$(TARGET): $(SOURCES) $(DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $(SOURCES)

host: $(HOST_TARGET)
	$(HOST_TARGET)

$(HOST_TARGET): $(HOST_SOURCES) $(HOST_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(HOST_CPPFLAGS) $(CFLAGS) -o $@ $(HOST_SOURCES)


smp_lock: $(SMP_LOCK_TARGET)
	$(SMP_LOCK_TARGET)

$(SMP_LOCK_TARGET): $(SMP_LOCK_SOURCES) $(SMP_LOCK_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(SMP_LOCK_CPPFLAGS) $(CFLAGS) -o $@ $(SMP_LOCK_SOURCES) $(SMP_LOCK_LDLIBS)

l2_maint: $(L2_MAINT_TARGET)
	$(L2_MAINT_TARGET)

$(L2_MAINT_TARGET): $(L2_MAINT_SOURCES) $(L2_MAINT_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(L2_MAINT_CPPFLAGS) $(CFLAGS) -o $@ $(L2_MAINT_SOURCES)

offload_params: $(OFFLOAD_PARAMS_TARGET)
	$(OFFLOAD_PARAMS_TARGET)

$(OFFLOAD_PARAMS_TARGET): $(OFFLOAD_PARAMS_SOURCES) $(OFFLOAD_PARAMS_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(OFFLOAD_PARAMS_CPPFLAGS) $(CFLAGS) -o $@ $(OFFLOAD_PARAMS_SOURCES)

decode_reclaim: $(DECODE_RECLAIM_TARGET)
	$(DECODE_RECLAIM_TARGET)

$(DECODE_RECLAIM_TARGET): $(DECODE_RECLAIM_SOURCES) $(DECODE_RECLAIM_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(DECODE_RECLAIM_CPPFLAGS) $(CFLAGS) -o $@ $(DECODE_RECLAIM_SOURCES)

lzh_dtext_reclaim: $(LZH_DTEXT_RECLAIM_TARGET)
	$(LZH_DTEXT_RECLAIM_TARGET)

$(LZH_DTEXT_RECLAIM_TARGET): $(LZH_DTEXT_RECLAIM_SOURCES) $(LZH_DTEXT_RECLAIM_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(LZH_DTEXT_RECLAIM_CPPFLAGS) $(CFLAGS) -o $@ $(LZH_DTEXT_RECLAIM_SOURCES)

lzh_decode_contract: $(LZH_DECODE_CONTRACT_TARGET)
	$(LZH_DECODE_CONTRACT_TARGET)

$(LZH_DECODE_CONTRACT_TARGET): $(LZH_DECODE_CONTRACT_SOURCES) $(LZH_DECODE_CONTRACT_DEPS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(LZH_DECODE_CONTRACT_CPPFLAGS) $(CFLAGS) -o $@ $(LZH_DECODE_CONTRACT_SOURCES)

clean:
	rm -rf $(BUILD_DIR)
