/*
 * ADAU1701 load as a resumable state machine. One step issues at most one
 * I2C burst write or addressed read, so a runtime reload returns to Zorro
 * service between short transfers. Cold boot and Amiga reset run the same
 * machine to completion with longer bursts.
 *
 * Included by ax.c and by its host test. The includer provides the adau.h,
 * adau_PARAM.h, limiter_parameter.h and ax.h declarations, and defines the
 * transport and board hooks declared below.
 */

/* Data bytes per transfer. Reads stay below the PS I2C 255-byte transfer
 * size; the runtime limit keeps one bulk-clock transfer near 1 ms. Both are
 * whole numbers of program (5 byte) and parameter (4 byte) words. */
#define ADAU_BURST_MAX_BYTES            200U
#define ADAU_RUNTIME_BURST_BYTES        40U
#define ADAU_PROGRAM_RAM_BASE           1024U
#define ADAU_PROGRAM_WORD_BYTES         5U
#define ADAU_PARAMETER_RAM_BASE         0U
#define ADAU_PARAMETER_WORD_BYTES       4
#define ADAU_RAM_WRITE_RETRIES          3
#define ADAU_CONTROL_WRITE_RETRIES      3U

/* Both transfers return 0 on success. */
static int adau_write_burst(uint8_t i2c_addr, uint16_t addr,
	const uint8_t *data, uint32_t len);
static int adau_read_burst(uint8_t i2c_addr, uint16_t addr, uint8_t *data,
	uint32_t len);
/* Controller ready at the normal 100 kHz clock. */
static int adau_load_bus_open(void);
/* Select the RAM download clock, and return to 100 kHz. */
static int adau_load_bus_bulk(void);
static int adau_load_bus_normal(void);
/* Power-on LPF, mixer and separation for cold boot and Amiga reset. */
static int adau_load_boot_defaults(void);
/* Limiter threshold in q23. */
static uint32_t adau_load_limiter_threshold(void);

/* In load order; each phase is one or more transfers. */
enum adau_load_phase {
	ADAU_LOAD_IDLE, /* not started, cancelled or failed */
	ADAU_LOAD_OPEN,
	ADAU_LOAD_HOLD,
	ADAU_LOAD_DAC,
	ADAU_LOAD_SERIAL,
	ADAU_LOAD_MP0,
	ADAU_LOAD_MP1,
	ADAU_LOAD_PROGRAM,
	ADAU_LOAD_PARAMETERS,
	ADAU_LOAD_DEFAULTS,
	ADAU_LOAD_LIMITER,
	ADAU_LOAD_MUTE_LEFT,
	ADAU_LOAD_MUTE_RIGHT,
	ADAU_LOAD_RELEASE,
	ADAU_LOAD_DONE
};

static struct {
	uint32_t offset;    /* into the RAM image being loaded */
	uint8_t phase;
	uint8_t reading;    /* the next transfer is the readback */
	uint8_t attempts;
	uint8_t bulk;       /* the bus runs at the bulk clock */
	uint8_t word_mode;  /* a burst failed: single words at 100 kHz */
	uint8_t runtime;
} adau_load;

static uint8_t audio_ax_stereo;

void audio_set_ax_stereo(int enabled)
{
	audio_ax_stereo = enabled ? 1U : 0U;
}

static int adau_load_release_bus(void)
{
	if (!adau_load.bulk)
		return 0;
	adau_load.bulk = 0U;
	return adau_load_bus_normal();
}

/* One transfer of a write and its readback. Returns 1 once the readback
 * matches, 0 while transfers remain, -1 after the last attempt failed. */
static int adau_load_verified(uint16_t addr, const uint8_t *value,
	uint32_t len, uint8_t attempts)
{
	uint8_t actual[ADAU_BURST_MAX_BYTES];

	if (!adau_load.reading) {
		if (adau_write_burst(0x34, addr, value, len) == 0) {
			adau_load.reading = 1U;
			return 0;
		}
	} else {
		adau_load.reading = 0U;
		if (adau_read_burst(0x34, addr, actual, len) == 0 &&
				audio_adau_readback_matches(value, actual, len)) {
			adau_load.attempts = 0U;
			return 1;
		}
	}
	if (++adau_load.attempts < attempts)
		return 0;
	adau_load.attempts = 0U;
	printf("[adau] verify failed at 0x%03x (%lu bytes)\n", addr,
		(unsigned long)len);
	return -1;
}

/* A big-endian control register or parameter word. */
static int adau_load_value(uint16_t addr, uint32_t value, uint32_t len,
	uint8_t attempts)
{
	uint8_t bytes[4];
	uint32_t i;

	for (i = 0U; i < len; ++i)
		bytes[i] = (uint8_t)(value >> (8U * (len - 1U - i)));
	return adau_load_verified(addr, bytes, len, attempts);
}

/* One transfer of a program or parameter image. A failed burst restores
 * 100 kHz and reloads the whole image word by word. */
static int adau_load_image(const uint8_t *image, uint32_t size,
	uint16_t base, uint32_t word_bytes)
{
	uint8_t wire[ADAU_BURST_MAX_BYTES];
	const uint8_t *data = image + adau_load.offset;
	uint32_t chunk;
	uint32_t i;
	int result;

	if (!adau_load.word_mode && !adau_load.bulk) {
		adau_load.bulk = 1U;
		if (adau_load_bus_bulk() != 0) {
			if (adau_load_release_bus() != 0)
				return -1;
			adau_load.word_mode = 1U;
		}
	}
	chunk = adau_load.word_mode ? word_bytes :
		adau_load.runtime ? ADAU_RUNTIME_BURST_BYTES :
		ADAU_BURST_MAX_BYTES;
	if (chunk > size - adau_load.offset)
		chunk = size - adau_load.offset;
	/*
	 * Parameter RAM is 28 bits. SigmaStudio's C exports sign-extend
	 * negative values into the unused high nibble, while the ADAU1701
	 * control-port format requires that nibble to be zero padded.
	 */
	if (word_bytes == ADAU_PARAMETER_WORD_BYTES) {
		memcpy(wire, data, chunk);
		for (i = 0U; i < chunk; i += word_bytes)
			wire[i] &= 0x0fU;
		data = wire;
	}

	result = adau_load_verified(
		(uint16_t)(base + adau_load.offset / word_bytes), data, chunk,
		adau_load.word_mode ? ADAU_RAM_WRITE_RETRIES : 1);
	if (result == 0)
		return 0;
	if (result > 0) {
		adau_load.offset += chunk;
		if (adau_load.offset < size)
			return 0;
		if (adau_load_release_bus() != 0)
			return -1;
		if (!adau_load.runtime)
			printf("[adau] verified %lu words at 0x%03x\n",
				(unsigned long)(size / word_bytes), base);
		else if (size / word_bytes == 1024U)
			bench_banks |= base == ADAU_PROGRAM_RAM_BASE ? 1U : 2U;
		adau_load.offset = 0U;
		adau_load.word_mode = 0U;
		return 1;
	}
	if (adau_load.word_mode || adau_load_release_bus() != 0)
		return -1;
	printf("[adau] burst load at 0x%03x failed; reloading word by word\n",
		base);
	adau_load.word_mode = 1U;
	adau_load.offset = 0U;
	return 0;
}

/* One transfer of the current phase: 1 phase complete, 0 more transfers,
 * -1 failed. */
static int adau_load_transfer(void)
{
	int result;

	switch (adau_load.phase) {
	case ADAU_LOAD_OPEN:
		return adau_load_bus_open() == 0 ? 1 : -1;
	case ADAU_LOAD_HOLD:
		/* Hold the DSP data path clear while its program and
		 * parameters are replaced, as SigmaStudio's download sequence
		 * does: ADM|DAM stay enabled, CR stays low. */
		result = adau_load_value(2076U, ZZ_AUDIO_CODEC_CORE_LOADING,
			2U, 1U);
		if (result > 0 && !adau_load.runtime)
			printf("\n[adau] ~~~~ ZZ9000AX detected. ~~~~\n\n");
		else if (result < 0)
			printf("[adau] ZZ9000AX not detected.\n");
		return result;
	case ADAU_LOAD_DAC:
		/* DAC setup DS = 01. A mismatch is logged, not fatal. */
		return adau_load_value(2087U, 1U, 2U, 1U) != 0;
	case ADAU_LOAD_SERIAL:
		/*
		 * The codec is the clock master for the FPGA audio bridge, so
		 * its serial output format follows the bitstream. Capture
		 * takes ADC left/right from DIG0/1 on SDATA_OUT0 in both
		 * formats: TDM8 slots 0/1, or the stereo I2S pair, which also
		 * puts DIG2/3 on SDATA_OUT1.
		 */
		result = adau_load_value(0x081eU,
			audio_adau_serial_output_control(audio_ax_stereo),
			2U, 1U);
		if (result > 0 && !adau_load.runtime)
			printf("[adau] verified serial output control: %04x\n",
				audio_adau_serial_output_control(audio_ax_stereo));
		if (result > 0 && adau_load.runtime)
			bench_serial = audio_adau_serial_output_control(audio_ax_stereo);
		return result;
	case ADAU_LOAD_MP0:
		return adau_load_value(0x0820U, ZZ_AUDIO_CODEC_MP_CONTROL, 3U,
			ADAU_CONTROL_WRITE_RETRIES);
	case ADAU_LOAD_MP1:
		return adau_load_value(0x0821U, ZZ_AUDIO_CODEC_MP_CONTROL, 3U,
			ADAU_CONTROL_WRITE_RETRIES);
	case ADAU_LOAD_PROGRAM:
		if (adau_load.runtime && bench_fail) {
			u8 z[5] = {0};
			if (bench_fail == 1) {
				bench_fail = 2;
				return adau_write_burst(0x34,1024,z,5) ? -1 : 0;
			}
			bench_fail = 0;
			if (!adau_read_burst(0x34,1024,z,5) && !memcmp(z,"\0\0\0\0",5))
				printf("[bench] word0 cleared and verified; withholding upload once\n");
			return -1;
		}
		return adau_load_image(Program_Data_Normal_ADC_IC_1,
			sizeof(Program_Data_Normal_ADC_IC_1),
			ADAU_PROGRAM_RAM_BASE, ADAU_PROGRAM_WORD_BYTES);
	case ADAU_LOAD_PARAMETERS:
		return adau_load_image(Param_Data_Normal_ADC_IC_1,
			sizeof(Param_Data_Normal_ADC_IC_1),
			ADAU_PARAMETER_RAM_BASE, ADAU_PARAMETER_WORD_BYTES);
	case ADAU_LOAD_DEFAULTS:
		/* A runtime reload leaves these to the scene replay. */
		return adau_load.runtime || adau_load_boot_defaults() == 0 ?
			1 : -1;
	case ADAU_LOAD_LIMITER:
		result = adau_load_value(LIMITER_THRESHOLD_ADDR,
			adau_load_limiter_threshold() & 0x0fffffffU,
			ADAU_PARAMETER_WORD_BYTES,
			ADAU_RAM_WRITE_RETRIES);
		if (result > 0 && !adau_load.runtime)
			printf("[adau] limiter threshold set: q23 %lu\n",
				(unsigned long)adau_load_limiter_threshold());
		return result;
	case ADAU_LOAD_MUTE_LEFT:
		/* The image's master volume must not play while the scene is
		 * replayed over several main-loop passes. */
		if (!adau_load.runtime)
			return 1;
		return adau_load_value(MOD_VOLUME_ALG0_GAIN1940ALGNS1_ADDR, 0U,
			ADAU_PARAMETER_WORD_BYTES,
			ADAU_RAM_WRITE_RETRIES);
	case ADAU_LOAD_MUTE_RIGHT:
		if (!adau_load.runtime)
			return 1;
		return adau_load_value(MOD_VOLUME_ALG1_GAIN1940ALGNS2_ADDR, 0U,
			ADAU_PARAMETER_WORD_BYTES,
			ADAU_RAM_WRITE_RETRIES);
	case ADAU_LOAD_RELEASE:
		return adau_load_value(2076U, ZZ_AUDIO_CODEC_CORE_RUNNING, 2U,
			1U);
	default:
		return -1;
	}
}

void audio_adau_load_begin(void)
{
	memset(&adau_load, 0, sizeof(adau_load));
	adau_load.phase = ADAU_LOAD_OPEN;
	adau_load.runtime = 1U;
}

int audio_adau_load_step(void)
{
	int result;

	if (adau_load.phase == ADAU_LOAD_DONE)
		return 1;
	if (adau_load.phase == ADAU_LOAD_IDLE)
		return -1;
	result = adau_load_transfer();
	if (result == 0)
		return 0;
	if (result < 0) {
		(void)adau_load_release_bus();
		adau_load.phase = ADAU_LOAD_IDLE;
		printf("[adau] DSP load failed; capture remains unavailable.\n");
		return -1;
	}
	adau_load.phase++;
	if (adau_load.phase != ADAU_LOAD_DONE)
		return 0;
	if (!adau_load.runtime)
		printf("[adau] capture build %04x: %s active\n",
			ZZ_AUDIO_CAPTURE_CANDIDATE_BUILD_ID,
			audio_ax_stereo ? "stereo I2S" : "TDM8 slots 0/1");
	return 1;
}

void audio_adau_load_cancel(void)
{
	(void)adau_load_release_bus();
	adau_load.phase = ADAU_LOAD_IDLE;
}

/* Cold boot and Amiga reset: run the whole load now. Returns 1 on
 * success. */
static int adau_load_run(void)
{
	int result;

	audio_adau_load_begin();
	adau_load.runtime = 0U;
	do {
		result = audio_adau_load_step();
	} while (result == 0);
	return result > 0;
}
