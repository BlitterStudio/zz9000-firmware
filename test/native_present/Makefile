CC ?= cc
CFLAGS ?= -O2 -g
SRC := ../../ZZ9000_proto.sdk/ZZ9000OS/src
BUILD := build

.PHONY: test clean

test: $(BUILD)/native_present_test
	$(BUILD)/native_present_test

$(BUILD)/native_present_test: native_present_test.c $(SRC)/native_present.c \
		$(SRC)/native_present.h $(SRC)/card_pool.h $(SRC)/sdk_smp_lock.h
	@mkdir -p $(BUILD)
	$(CC) -Wall -Wextra -Werror $(CFLAGS) -DNATIVE_PRESENT_HOST_TEST -DSMP_LOCK_HOST_TEST \
		-I$(SRC) -o $@ native_present_test.c $(SRC)/native_present.c

clean:
	rm -rf $(BUILD)
