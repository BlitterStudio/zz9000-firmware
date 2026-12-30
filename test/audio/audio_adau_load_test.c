/*
 * The ADAU1701 loader from the firmware, against a model of the chip's
 * control port. Only the I2C transport and board hooks are substituted.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "adau.h"
#include "adau_PARAM.h"
#include "limiter_parameter.h"
#include "ax.h"
#include "audio_adau_load.inc"

#define CHECK(condition)                                                     \
	do {                                                                  \
		if (!(condition)) {                                             \
			fprintf(stderr, "%s:%d: check failed: %s\n",            \
					__FILE__, __LINE__, #condition);             \
			exit(1);                                              \
		}                                                             \
	} while (0)

#define CORE_CONTROL    2076U
#define DAC_SETUP       2087U
#define SERIAL_OUTPUT   0x081eU
#define ALWAYS          1000000U

static struct {
	uint8_t mem[2100][5];
	int bulk;
	unsigned transfers;
	uint32_t longest;
	unsigned single_ram_writes;
	unsigned boot_defaults;
	int released_muted;
	/* Faults: readbacks covering corrupt_addr come back wrong. */
	uint16_t corrupt_addr;
	unsigned corrupt_skip;
	unsigned corrupt_reads;
	unsigned writes_at_corrupt_addr;
	int fail_writes;
} chip;

static uint32_t word_width(uint16_t addr)
{
	if (addr < 1024U)
		return 4U;
	if (addr < 2048U)
		return 5U;
	return addr == 0x0820U || addr == 0x0821U ? 3U : 2U;
}

static uint32_t stored(uint16_t addr)
{
	uint32_t value = 0U;
	uint32_t i;

	for (i = 0U; i < word_width(addr); ++i)
		value = (value << 8) | chip.mem[addr][i];
	return value;
}

static int covers(uint16_t addr, uint32_t len, uint16_t target)
{
	return target >= addr && target < addr + len / word_width(addr);
}

static int adau_write_burst(uint8_t i2c_addr, uint16_t addr,
	const uint8_t *data, uint32_t len)
{
	const uint32_t width = word_width(addr);
	uint32_t i;

	CHECK(i2c_addr == 0x34U);
	CHECK(len > 0U && len % width == 0U);
	chip.transfers++;
	if (chip.fail_writes)
		return -1;
	if (addr < 2048U) {
		/* RAM is only replaced while the core is held. */
		CHECK(stored(CORE_CONTROL) == ZZ_AUDIO_CODEC_CORE_LOADING);
		if (len > chip.longest)
			chip.longest = len;
		if (len == width) {
			chip.single_ram_writes++;
			/* Volume, limiter and fallback words. */
			CHECK(!chip.bulk);
		}
	} else {
		CHECK(!chip.bulk);
	}
	if (covers(addr, len, chip.corrupt_addr))
		chip.writes_at_corrupt_addr++;
	for (i = 0U; i < len; ++i)
		chip.mem[addr + i / width][i % width] = data[i];
	if (addr == CORE_CONTROL &&
			stored(CORE_CONTROL) == ZZ_AUDIO_CODEC_CORE_RUNNING)
		chip.released_muted =
			stored(MOD_VOLUME_ALG0_GAIN1940ALGNS1_ADDR) == 0U &&
			stored(MOD_VOLUME_ALG1_GAIN1940ALGNS2_ADDR) == 0U;
	return 0;
}

static int adau_read_burst(uint8_t i2c_addr, uint16_t addr, uint8_t *data,
	uint32_t len)
{
	const uint32_t width = word_width(addr);
	uint32_t i;

	CHECK(i2c_addr == 0x34U);
	chip.transfers++;
	for (i = 0U; i < len; ++i)
		data[i] = chip.mem[addr + i / width][i % width];
	if (chip.corrupt_reads > 0U && covers(addr, len, chip.corrupt_addr)) {
		if (chip.corrupt_skip > 0U) {
			chip.corrupt_skip--;
		} else {
			chip.corrupt_reads--;
			data[(chip.corrupt_addr - addr) * width] ^= 0x01U;
		}
	}
	return 0;
}

static int adau_load_bus_open(void)
{
	chip.bulk = 0;
	return 0;
}

static int adau_load_bus_bulk(void)
{
	chip.bulk = 1;
	return 0;
}

static int adau_load_bus_normal(void)
{
	chip.bulk = 0;
	return 0;
}

static int adau_load_boot_defaults(void)
{
	chip.boot_defaults++;
	return 0;
}

static uint32_t adau_load_limiter_threshold(void)
{
	return LIMITER_BOOT_THRESHOLD_Q23;
}

static void chip_reset(void)
{
	memset(&chip, 0, sizeof(chip));
}

/* Step a started load to its end, one transfer at most per step. */
static int finish_load(void)
{
	unsigned steps = 0U;
	int result;

	do {
		const unsigned before = chip.transfers;

		result = audio_adau_load_step();
		CHECK(chip.transfers - before <= 1U);
		CHECK(++steps < 100000U);
	} while (result == 0);
	return result;
}

static int runtime_load(void)
{
	audio_adau_load_begin();
	CHECK(chip.transfers == 0U);
	return finish_load();
}

static void check_program_ram(void)
{
	uint32_t i;

	for (i = 0U; i < sizeof(Program_Data_Normal_ADC_IC_1); ++i)
		CHECK(chip.mem[ADAU_PROGRAM_RAM_BASE + i / 5U][i % 5U] ==
			Program_Data_Normal_ADC_IC_1[i]);
}

static void check_parameter_ram(int muted)
{
	uint32_t word;
	uint32_t i;

	for (word = 0U; word < sizeof(Param_Data_Normal_ADC_IC_1) / 4U;
			++word) {
		uint32_t expected = 0U;

		for (i = 0U; i < 4U; ++i)
			expected = (expected << 8) |
				Param_Data_Normal_ADC_IC_1[word * 4U + i];
		expected &= 0x0fffffffU;
		if (word == LIMITER_THRESHOLD_ADDR)
			expected = LIMITER_BOOT_THRESHOLD_Q23;
		if (muted &&
		    (word == MOD_VOLUME_ALG0_GAIN1940ALGNS1_ADDR ||
		     word == MOD_VOLUME_ALG1_GAIN1940ALGNS2_ADDR))
			expected = 0U;
		CHECK(stored((uint16_t)word) == expected);
	}
}

static void check_released(uint16_t serial)
{
	CHECK(stored(CORE_CONTROL) == ZZ_AUDIO_CODEC_CORE_RUNNING);
	CHECK(stored(SERIAL_OUTPUT) == serial);
	CHECK(stored(0x0820U) == ZZ_AUDIO_CODEC_MP_CONTROL);
	CHECK(stored(0x0821U) == ZZ_AUDIO_CODEC_MP_CONTROL);
	CHECK(stored(DAC_SETUP) == 1U);
	CHECK(!chip.bulk);
}

static void test_runtime_load_is_short_and_muted(void)
{
	/* Exercise a sign-extended export even with a zero-padded image. */
	uint8_t original = Param_Data_Normal_ADC_IC_1[11U * 4U];
	Param_Data_Normal_ADC_IC_1[11U * 4U] = 0xffU;
	chip_reset();
	audio_set_ax_stereo(1);
	CHECK(runtime_load() == 1);
	check_released(ZZ_AUDIO_CODEC_SERIAL_I2S_STEREO);
	check_program_ram();
	check_parameter_ram(1);
	CHECK(chip.longest == 40U);
	CHECK(chip.released_muted);
	CHECK(chip.boot_defaults == 0U);
	Param_Data_Normal_ADC_IC_1[11U * 4U] = original;
}

static void test_boot_load_uses_long_bursts_and_defaults(void)
{
	chip_reset();
	audio_set_ax_stereo(0);
	CHECK(adau_load_run() == 1);
	check_released(ZZ_AUDIO_CODEC_SERIAL_TDM8_SLOT01);
	check_program_ram();
	check_parameter_ram(0);
	CHECK(chip.longest == 200U);
	CHECK(chip.boot_defaults == 1U);
}

/* One bad burst readback restarts the image word by word; a word then
 * survives two more bad readbacks within its three attempts. */
static void test_bad_readback_falls_back_to_words(void)
{
	chip_reset();
	chip.corrupt_addr = ADAU_PROGRAM_RAM_BASE + 17U;
	chip.corrupt_reads = 3U;
	CHECK(runtime_load() == 1);
	check_program_ram();
	check_parameter_ram(1);
	CHECK(chip.corrupt_reads == 0U);
	/* 1024 program words, two retried, plus limiter and volumes. */
	CHECK(chip.single_ram_writes == 1024U + 2U + 3U);
	CHECK(!chip.bulk);
}

static void test_dead_word_fails_with_core_held(void)
{
	chip_reset();
	chip.corrupt_addr = 40U;
	chip.corrupt_reads = ALWAYS;
	CHECK(runtime_load() == -1);
	/* The burst and three single-word attempts. */
	CHECK(chip.writes_at_corrupt_addr == 4U);
	CHECK(stored(CORE_CONTROL) == ZZ_AUDIO_CODEC_CORE_LOADING);
	CHECK(!chip.bulk);
	CHECK(audio_adau_load_step() == -1);
}

static void test_wrong_serial_format_fails_before_upload(void)
{
	for (int stereo = 0; stereo <= 1; ++stereo) {
		chip_reset();
		audio_set_ax_stereo(stereo);
		chip.corrupt_addr = SERIAL_OUTPUT;
		chip.corrupt_reads = 1U;
		CHECK(runtime_load() == -1);
		CHECK(!chip.longest && !chip.bulk);
		CHECK(stored(CORE_CONTROL) == ZZ_AUDIO_CODEC_CORE_LOADING);
	}
}

static void test_unverified_release_fails(void)
{
	chip_reset();
	chip.corrupt_addr = CORE_CONTROL;
	chip.corrupt_skip = 1U; /* the hold before loading verifies */
	chip.corrupt_reads = ALWAYS;
	CHECK(runtime_load() == -1);
	CHECK(!chip.bulk);
}

static void test_absent_card_fails_on_first_write(void)
{
	chip_reset();
	chip.fail_writes = 1;
	CHECK(runtime_load() == -1);
	CHECK(chip.transfers == 1U);
}

static void test_cancel_restores_clock_and_allows_reload(void)
{
	unsigned steps;

	chip_reset();
	audio_adau_load_begin();
	for (steps = 0U; !chip.bulk && steps < 100U; ++steps)
		CHECK(audio_adau_load_step() == 0);
	CHECK(chip.bulk);
	audio_adau_load_cancel();
	CHECK(!chip.bulk);
	CHECK(audio_adau_load_step() == -1);

	chip_reset();
	CHECK(runtime_load() == 1);
	check_program_ram();
	check_parameter_ram(1);
}

int main(void)
{
	test_runtime_load_is_short_and_muted();
	test_boot_load_uses_long_bursts_and_defaults();
	test_bad_readback_falls_back_to_words();
	test_dead_word_fails_with_core_held();
	test_wrong_serial_format_fails_before_upload();
	test_unverified_release_fails();
	test_absent_card_fails_on_first_write();
	test_cancel_restores_clock_and_allows_reload();
	printf("audio_adau_load_test: all tests passed\n");
	return 0;
}
