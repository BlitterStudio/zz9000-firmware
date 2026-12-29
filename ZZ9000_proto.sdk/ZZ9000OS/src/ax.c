#include <stdio.h>
#include <string.h>

#include "platform.h"
#include "xparameters.h"
#include "adau.h"
#include "adau_PARAM.h"
#include "limiter_parameter.h"
#include "zz_config.h"
#include "xiicps.h"
#include "iicps_trace.h"
#include "xi2stx.h"
#include "xi2srx.h"
#include "xaudioformatter.h"
#include "xil_cache.h"
#include "xil_mmu.h"
#include "mntzorro.h"
#include "interrupt.h"
#include "sleep.h"
#include "stdlib.h"
#include "ax.h"
#include "audio_capture.h"
#include "audio_convert.h"
#include "audio_scene.h"
#include "audio_dsp_gain.h"
#include "audio_playback_rate.h"
#include "audio_fabric.h"
#include "memorymap.h"
#include "xtime_l.h"
#include "math.h"

#define IIC2_DEVICE_ID	XPAR_XIICPS_1_DEVICE_ID
#define IIC2_SCLK_RATE	100000
/* Bulk program/parameter RAM download only. A 400 kHz request selects
 * 388.5 kHz from the 111.11 MHz input (1.287 us SCL low, below 1.3 us).
 * 360000 selects 360.75 kHz with 1.386 us SCL low. */
#define IIC2_BULK_SCLK_RATE	360000

void adau_to_5_23(double param_dec, uint8_t *param_hex);
double flt_omega(double fs, double f0);
double flt_alpha(double fs, double f0);

XIicPs Iic2;
XI2s_Tx i2s;
XI2s_Rx i2srx;
XAudioFormatter audio_formatter;
XAudioFormatter audio_formatter_rx;

static uint8_t* audio_tx_buffer = (uint8_t*)AUDIO_TX_BUFFER_ADDRESS;
static uint8_t* audio_inited_tx_buffer = NULL;
static uint8_t* volatile audio_rx_buffer = (uint8_t*)AUDIO_RX_BUFFER_ADDRESS;
static volatile uint16_t audio_interrupt_mask = 0;
static volatile uint16_t audio_capture_frames = ZZ_AUDIO_CAPTURE_INPUT_FRAMES;
static volatile uint16_t audio_rx_status = ZZ_AUDIO_RX_STATUS_CAPABLE;
static volatile uint16_t audio_tx_status =
	ZZ_AUDIO_TX_STATUS_CAPABLE |
	((AUDIO_NUM_PERIODS - 1U) << ZZ_AUDIO_TX_STATUS_PERIOD_SHIFT);
static volatile uint8_t audio_codec_is_present = 0;
static volatile uint8_t audio_capture_ready = 0;
static volatile uint8_t audio_rx_last_completed_period =
    AUDIO_NUM_PERIODS - 1U;

/* U3 metering: register-fed (legacy AHI) producer heartbeat -- one
 * audio_swab() call per refilled TX period -- and the last TX period
 * whose peak was scanned (-1: not tracking, e.g. before the first
 * init or after a buffer reassignment). */
static volatile uint32_t audio_tx_producer_seq = 0;
static int8_t audio_tx_meter_last_period = -1;

#include "audio_dsp_watch.h"
static unsigned bench_fail, bench_serial, bench_banks;
#include "audio_adau_load.inc"

/* Every I2C write to the ADAU1701 goes through adau_send(); the count lets
 * the reset path tell whether anything has changed the DSP since it was
 * last programmed. */
static uint32_t adau_writes;

static int adau_send(XIicPs *iic, u8 *buffer, s32 len, u8 i2c_addr)
{
	adau_writes++;
	return XIicPs_MasterSendPolled(iic, buffer, len, i2c_addr);
}

uint32_t audio_adau_write_count(void)
{
	return adau_writes;
}

/* Wait for the previous STOP. A transfer leaves the bus idle within
 * microseconds; the 1 ms limit bounds what a stuck bus can take from the
 * main loop. */
static int adau_wait_idle(XIicPs *iic, const char *phase, u16 addr, u32 len)
{
	XTime start, now;

	if (!XIicPs_BusIsBusy(iic))
		return 0;
	XTime_GetTime(&start);
	do {
		usleep(1);
		if (!XIicPs_BusIsBusy(iic))
			return 0;
		XTime_GetTime(&now);
	} while (now - start < COUNTS_PER_SECOND / 1000U);

	iicps_report(iicps_snapshot(iic->Config.BaseAddress), phase, addr, len);
	return -1;
}

/* One write transfer. The ADAU1701 advances the subaddress after every
 * complete memory word, so it fills consecutive program/parameter words. */
static int adau_write_burst(uint8_t i2c_addr, uint16_t addr,
	const uint8_t *data, uint32_t len)
{
	XIicPs *iic = &Iic2;
	u8 buffer[2 + ADAU_BURST_MAX_BYTES];

	if (len == 0U || len > ADAU_BURST_MAX_BYTES)
		return -1;
	buffer[0] = addr >> 8;
	buffer[1] = addr & 0xff;
	memcpy(&buffer[2], data, len);
	if (adau_wait_idle(iic, "busy/write", addr, len) != 0)
		return -1;
	return adau_send(iic, buffer, (s32)(2U + len), i2c_addr);
}

/* One addressed read with a repeated start and the same auto-increment.
 * Nonzero if the address or the data phase failed. */
static int adau_read_burst(uint8_t i2c_addr, uint16_t addr, uint8_t *data,
	uint32_t len)
{
	XIicPs *iic = &Iic2;
	u8 abuffer[2];
	int status;

	if (len == 0U || len > ADAU_BURST_MAX_BYTES)
		return -1;
	abuffer[0] = addr >> 8;
	abuffer[1] = addr & 0xff;
	if (adau_wait_idle(iic, "busy/read", addr, len) != 0)
		return -1;
	XIicPs_SetOptions(iic, XIICPS_REP_START_OPTION);
	status = XIicPs_MasterSendPolled(iic, abuffer, 2, i2c_addr);
	XIicPs_ClearOptions(iic, XIICPS_REP_START_OPTION);
	if (status != 0)
		return status;
	status = XIicPs_MasterRecvPolled(iic, data, (s32)len, i2c_addr);
	if (status != 0)
		return status;
	return adau_wait_idle(iic, "busy/stop", addr, len);
}

int adau_write16(u8 i2c_addr, u16 addr, u16 value) {
	u8 data[2];
	data[0] = value>>8;
	data[1] = value&0xff;

	return adau_write_burst(i2c_addr, addr, data, sizeof(data));
}

// for storing 40 bit program words
int adau_write40(u8 i2c_addr, u16 addr, u8* data) {
	return adau_write_burst(i2c_addr, addr, data, 5U);
}

// for storing 32 bit parameter words
int adau_write32(u8 i2c_addr, u16 addr, u8* data) {
	return adau_write_burst(i2c_addr, addr, data,
			ADAU_PARAMETER_WORD_BYTES);
}

int adau_read16(u8 i2c_addr, u16 addr, u8* buffer) {
	return adau_read_burst(i2c_addr, addr, buffer, 2U);
}

// for verifying 32 bit parameter words
static int adau_read32(u8 i2c_addr, u16 addr, u8 *buffer) {
	return adau_read_burst(i2c_addr, addr, buffer,
			ADAU_PARAMETER_WORD_BYTES);
}

int audio_adau_core_running(void)
{
	u8 rbuf[2];

	return adau_read16(0x34, 2076, rbuf) == 0 &&
		rbuf[0] == (u8)(ZZ_AUDIO_CODEC_CORE_RUNNING >> 8) &&
		rbuf[1] == (u8)ZZ_AUDIO_CODEC_CORE_RUNNING;
}

static int adau_load_bus_normal(void)
{
	int status = XIicPs_SetSClk(&Iic2, IIC2_SCLK_RATE);

	if (status == 0)
		return 0;
	iicps_report(iicps_snapshot(Iic2.Config.BaseAddress), "clock", 0x34, 0);
	printf("[adau] restoring I2C clock failed: %d; resetting controller\n",
	       status);
	XIicPs_Reset(&Iic2);
	XIicPs_WriteReg(Iic2.Config.BaseAddress, XIICPS_TRANS_SIZE_OFFSET, 0U);
	status = XIicPs_SetSClk(&Iic2, IIC2_SCLK_RATE);
	if (status != 0)
		printf("[adau] restoring I2C clock after reset failed: %d\n",
		       status);
	return status;
}

static int adau_load_bus_bulk(void)
{
	return XIicPs_SetSClk(&Iic2, IIC2_BULK_SCLK_RATE);
}

static int adau_load_bus_open(void)
{
	XIicPs_Config *config = XIicPs_LookupConfig(IIC2_DEVICE_ID);
	int status = XIicPs_CfgInitialize(&Iic2, config, config->BaseAddress);

	if (status == 0)
		status = XIicPs_SelfTest(&Iic2);
	if (status == 0)
		status = adau_load_bus_normal();
	if (status != 0)
		printf("[adau] I2C instance 2 init failed: %d\n", status);
	return status;
}

int audio_adau_write_parameter(uint16_t address,
		const uint8_t value[ADAU_PARAMETER_WORD_BYTES])
{
	uint8_t wire_value[ADAU_PARAMETER_WORD_BYTES];
	uint8_t readback[ADAU_PARAMETER_WORD_BYTES] = { 0 };
	int attempt;
	int res = -1;

	if (value == NULL) {
		return -1;
	}
	memcpy(wire_value, value, sizeof(wire_value));
	/*
	 * Parameter RAM is 28 bits. SigmaStudio's C exports sign-extend
	 * negative values into the unused high nibble, while the ADAU1701
	 * control-port format requires that nibble to be zero padded.
	 */
	wire_value[0] &= 0x0fU;
	for (attempt = 0;
			attempt < ADAU_RAM_WRITE_RETRIES; ++attempt) {
		res = adau_write32(0x34, address, wire_value);
		if (res == 0) {
			res = adau_read32(0x34, address, readback);
		}
		if (res == 0 &&
				audio_adau_readback_matches(wire_value, readback,
						ADAU_PARAMETER_WORD_BYTES)) {
			return 0;
		}
		res = -1;
	}

	printf("[adau] parameter verify failed at 0x%03x: "
			"%02x%02x%02x%02x != %02x%02x%02x%02x\n",
			address,
			wire_value[0], wire_value[1],
			wire_value[2], wire_value[3],
			readback[0], readback[1], readback[2], readback[3]);
	return -1;
}

void audio_init_i2s() {
	/* Buffer setters run before this deferred reinitialization. Do not let
	 * either formatter's old IOC state publish through a new CPU pointer. */
	audio_capture_ready = 0;
	__asm__ __volatile__("dsb" ::: "memory");

	XI2stx_Config* i2s_config = XI2s_Tx_LookupConfig(XPAR_XI2STX_0_DEVICE_ID);
	int status = XI2s_Tx_CfgInitialize(&i2s, i2s_config, i2s_config->BaseAddress);

	printf("[adau] I2S_TX cfg status: %d\n", status);
	printf("[adau] I2S Dwidth: %d\n", i2s.Config.DWidth);
	printf("[adau] I2S MaxNumChannels: %d\n", i2s.Config.MaxNumChannels);

	XI2s_Tx_JustifyEnable(&i2s, 0);

	XAudioFormatter_Config* af_config = XAudioFormatter_LookupConfig(XPAR_XAUDIOFORMATTER_0_DEVICE_ID);
	audio_formatter.BaseAddress = af_config->BaseAddress;

	status = XAudioFormatter_CfgInitialize(&audio_formatter, af_config);

	//printf("[adau] AudioFormatter cfg status: %d\n", status);

	// reset the goddamn register
	XAudioFormatter_WriteReg(audio_formatter.BaseAddress,
			XAUD_FORMATTER_CTRL + XAUD_FORMATTER_MM2S_OFFSET, 0);

	XAudioFormatterHwParams af_params;
	af_params.buf_addr = (u32)audio_tx_buffer;
	af_params.bits_per_sample = BIT_DEPTH_16;
	af_params.periods = AUDIO_NUM_PERIODS; // 1 second = 192000 bytes
	af_params.active_ch = 2;
	// must be multiple of 32*channels = 64
	af_params.bytes_per_period = AUDIO_BYTES_PER_PERIOD;

	XAudioFormatterSetFsMultiplier(&audio_formatter, 48000*256, 48000); // mclk = 256 * Fs // this doesn't really seem to change anything?!
	XAudioFormatterSetHwParams(&audio_formatter, &af_params);
	XAudioFormatter_InterruptDisable(&audio_formatter, 1<<14); // timeout
	XAudioFormatter_InterruptDisable(&audio_formatter, 1<<13); // IOC

	// set up i2s receiver

	XAudioFormatter_Config* af_config_rx = XAudioFormatter_LookupConfig(XPAR_XAUDIOFORMATTER_1_DEVICE_ID);
	audio_formatter_rx.BaseAddress = af_config_rx->BaseAddress;

	status = XAudioFormatter_CfgInitialize(&audio_formatter_rx, af_config_rx);
	//printf("[adau] AudioFormatter RX cfg status: %d\n", status);

	XAudioFormatter_WriteReg(audio_formatter_rx.BaseAddress,
			XAUD_FORMATTER_CTRL + XAUD_FORMATTER_S2MM_OFFSET, 0);

	XAudioFormatterHwParams afrx_params;
	afrx_params.buf_addr = (u32)audio_rx_buffer;
	afrx_params.bits_per_sample = BIT_DEPTH_16;
	afrx_params.periods = AUDIO_NUM_PERIODS; // 1 second = 192000 bytes
	afrx_params.active_ch = 2;
	// must be multiple of 32*channels = 64
	afrx_params.bytes_per_period = AUDIO_BYTES_PER_PERIOD;

	XAudioFormatterSetFsMultiplier(&audio_formatter_rx, 48000*256, 48000);
	XAudioFormatterSetHwParams(&audio_formatter_rx, &afrx_params);

	XAudioFormatter_InterruptDisable(&audio_formatter_rx, 1<<14); // timeout
	XAudioFormatter_InterruptDisable(&audio_formatter_rx, 1<<13); // IOC

	XI2srx_Config* i2srx_config = XI2s_Rx_LookupConfig(XPAR_XI2SRX_0_DEVICE_ID);
	status = XI2s_Rx_CfgInitialize(&i2srx, i2srx_config, i2srx_config->BaseAddress);

	//printf("[adau] I2S_RX cfg status: %d\n", status);

	//printf("[adau] I2S_RX Dwidth: %d\n", i2srx.Config.DWidth);
	//printf("[adau] I2S_RX MaxNumChannels: %d\n", i2srx.Config.MaxNumChannels);

	XI2s_Rx_Enable(&i2srx, 1);
	audio_rx_last_completed_period = AUDIO_NUM_PERIODS - 1U;
	XAudioFormatter_WriteReg(audio_formatter_rx.BaseAddress,
		XAUD_FORMATTER_STS + XAUD_FORMATTER_S2MM_OFFSET, 1U<<31);
	XAudioFormatter_InterruptEnable(&audio_formatter_rx, 1<<13); // IOC
	XAudioFormatterDMAStart(&audio_formatter_rx);

	printf("[adau] XAudioFormatter_InterruptEnable...\n");

	XAudioFormatter_InterruptEnable(&audio_formatter, 1<<13); // IOC

	printf("[adau] XI2s_Tx_Enable...\n");
	XI2s_Tx_Enable(&i2s, 1);

	printf("[adau] XAudioFormatterDMAStart...\n");
	XAudioFormatterDMAStart(&audio_formatter);
	printf("[adau] XAudioFormatterDMAStart done.\n");

	audio_inited_tx_buffer = audio_tx_buffer;
	/* Preserve audio_rx_status across retargets so a driver that sampled the
	 * sequence before this deferred reinit observes exactly the next period. */
	__asm__ __volatile__("dsb" ::: "memory");
	audio_capture_ready = 1;
}

static void audio_adau_lpf_coefficients(int f0, double coefficients[5])
{
	const double fs = 48000.0;
	double omega = flt_omega(fs, (double)f0);
	double alpha = flt_alpha(fs, (double)f0);
	double a0 = 1.0 + alpha;
	double a1 = -2.0 * cos(omega);
	double a2 = 1.0 - alpha;
	double b0 = (1.0 - cos(omega)) / 2.0;
	double b1 = 1.0 - cos(omega);
	double b2 = b0;

	a1 /= a0;
	a2 /= a0;
	b0 /= a0;
	b1 /= a0;
	b2 /= a0;

	coefficients[0] = b0;
	coefficients[1] = b1;
	coefficients[2] = b2;
	coefficients[3] = -a1;
	coefficients[4] = -a2;
}

// The TX buffer address the audio formatter DMA was last INITIALIZED
// with. audio_set_tx_buffer() only moves the CPU-side pointer; the DMA
// keeps reading the buffer captured at the last audio_init_i2s(). An
// AHI session repoints the DMA at its own buffer (AP_TX_BUF_OFFS +
// re-init) and closing AHI does not restore it, so a consumer that
// needs the default ring must compare against this and re-init.
uint8_t* audio_get_inited_tx_buffer() {
	return audio_inited_tx_buffer;
}

static int adau_load_boot_defaults(void)
{
	if (audio_adau_set_lpf_params(23900) != 0 ||
			audio_adau_set_mixer_vol(
				AUDIO_SCENE_DEFAULT_BASELINE_PAULA,
				AUDIO_SCENE_DEFAULT_BASELINE_AX) != 0)
		return -1;
	return audio_adau_set_separation((int)AUDIO_SCENE_DEFAULT_SEPARATION);
}

/* Power-on limiter engagement defaults to 0.47 FS so the operator-kept
 * boost baseline stays protected without a bench session. A valid
 * audio_limiter config key overrides it. Every load writes it while the
 * DSP core is still held, where a direct write plus readback is the
 * correct (non-safeload) path; runtime changes keep using safeload. */
static uint32_t adau_load_limiter_threshold(void)
{
	const struct zz_config *cfg = zz_config_get();

	return cfg->audio_limiter_present ?
		LIMITER_THRESHOLD_Q23_FROM_HUNDREDTHS(cfg->audio_limiter) :
		LIMITER_BOOT_THRESHOLD_Q23;
}

// returns 1 if adau1701 found, otherwise 0
// set audio_tx_buffer and audio_rx_buffer before!
int audio_adau_init(void) {
	/*
	 * main() releases the ADAU1701 reset immediately before calling us.
	 * At a 12.288 MHz MCLK the datasheet gives approximately 21 ms for
	 * PLL startup plus the internal boot-ROM copy, and forbids control-port
	 * accesses during that interval.  The former 10 ms delay could let the
	 * first program-RAM words race the device's own initialization.
	 */
	usleep(25000);
	if (!adau_load_run())
		return 0;
	audio_init_i2s();
	return 1;
}

XTime debug_time_start = 0;

void audio_debug_timer(int zdata) {
	if (zdata == 0) {
		XTime_GetTime(&debug_time_start);
	} else {
		XTime debug_time_stop;
		XTime_GetTime(&debug_time_stop);
		printf("%x;%09.2f us\n", (uint8_t)zdata,
				1.0 * (debug_time_stop-debug_time_start) / (COUNTS_PER_SECOND/1000000));
		XTime_GetTime(&debug_time_start);
	}
}

int isra_count = 0;

// Audio fabric compositor TX tick (audio_fabric.c); ISR-safe.

// audio formatter interrupt, triggered whenever a period is completed
void isr_audio(void *dummy) {
	uint32_t transfer_count;
	uint8_t completed_period;
	uint16_t sequence;
	uint32_t val = XAudioFormatter_ReadReg(XPAR_XAUDIOFORMATTER_0_BASEADDR, XAUD_FORMATTER_STS + XAUD_FORMATTER_MM2S_OFFSET);
	val |= (1<<31); // clear irq
	XAudioFormatter_WriteReg(XPAR_XAUDIOFORMATTER_0_BASEADDR,
		XAUD_FORMATTER_STS + XAUD_FORMATTER_MM2S_OFFSET, val);

	/*
	 * XFER_COUNT points into the period currently being read. Publish the
	 * period immediately behind it so an Amiga-side producer never has to
	 * guess which ring slot is safe to refill at startup or after latency.
	 */
	transfer_count = XAudioFormatterGetDMATransferCount(&audio_formatter);
	completed_period = zz_audio_capture_completed_period(
	    transfer_count, AUDIO_BYTES_PER_PERIOD);
	sequence = (audio_tx_status + 1U) &
	    ZZ_AUDIO_TX_STATUS_SEQUENCE_MASK;
	audio_tx_status = zz_audio_tx_status_pack(completed_period, sequence);

	if (isra_count++>100) {
		isra_count = 0;
	}

	// Keep the TX ring filled on a guaranteed 20 ms cadence: the
	// fabric compositor is the sole TX-ring writer while any SDK
	// producer is bound (main-loop passes stretched by RTG or network
	// load previously let the DMA overrun the fill frontier and
	// glitch MP3 playback). No-op when no producer is live.
	audio_fabric_isr();

	/* U3 metering: bounded per-period peak scan (960 frames) of
	 * every TX period completed since the previous IRQ -- normally
	 * exactly one, bounded by the ring when IRQs were delayed. The
	 * scan runs over the buffer the formatter DMA was initialized
	 * with, so it measures what actually played regardless of
	 * producer (legacy window writes or pump fills). Skipped while
	 * no producer owns the output. The ISR cost of this loop must
	 * be measured on hardware before the design is final (plan
	 * risk; fallback is producer-side peak accumulation). */
	if (audio_inited_tx_buffer != NULL &&
	    (audio_legacy_output_active() ||
	     audio_fabric_output_busy())) {
		if (audio_tx_meter_last_period < 0) {
			audio_tx_meter_last_period = (int8_t)completed_period;
		} else {
			uint32_t distance = zz_audio_capture_period_distance(
			    completed_period,
			    (uint8_t)audio_tx_meter_last_period);

			while (distance-- > 0U) {
				audio_tx_meter_last_period = (int8_t)(
				    (audio_tx_meter_last_period + 1) %
				    AUDIO_NUM_PERIODS);
				audio_scene_meter_output_period(
				    (const int16_t *)
				    (audio_inited_tx_buffer +
				     (uint32_t)audio_tx_meter_last_period *
				     AUDIO_BYTES_PER_PERIOD),
				    AUDIO_BYTES_PER_PERIOD / 4U);
			}
		}
	} else {
		audio_tx_meter_last_period = -1;
	}

	/* Register-fed (legacy AHI) playback underruns: the producer
	 * advances audio_tx_producer_seq once per refilled period
	 * (audio_swab); a completed period with an unchanged sequence
	 * played unfilled audio. */
	if (audio_legacy_output_active() &&
	    !audio_fabric_output_busy())
		audio_scene_meter_output_producer_tick(
			audio_tx_producer_seq);

	if (audio_interrupt_mask & ZZ_AUDIO_CONFIG_PLAY) {
		amiga_interrupt_set(AMIGA_INTERRUPT_AUDIO);
	}
}

int israrx_count = 0;

// audio formatter interrupt, triggered whenever a period is completed
void isr_audio_rx(void *dummy) {
	uint32_t transfer_count;
	uint8_t newest_period;
	uint8_t completed_count;
	uint8_t index;
	uint32_t val = XAudioFormatter_ReadReg(XPAR_XAUDIOFORMATTER_1_BASEADDR, XAUD_FORMATTER_STS + XAUD_FORMATTER_S2MM_OFFSET);
	val |= (1<<31); // clear irq
	XAudioFormatter_WriteReg(XPAR_XAUDIOFORMATTER_1_BASEADDR,
		XAUD_FORMATTER_STS + XAUD_FORMATTER_S2MM_OFFSET, val);

	/* The CPU-side pointer may already name a pending ring while the
	 * formatter is still being retargeted. Only acknowledge in that state. */
	if (!audio_capture_ready)
		return;

	/* The transfer counter points into the period currently being written.
	 * Derive the newest complete period from it instead of assuming that
	 * every edge reached the CPU separately. */
	transfer_count = XAudioFormatterGetDMATransferCount(&audio_formatter_rx);
	newest_period = zz_audio_capture_completed_period(transfer_count,
	                                                 AUDIO_BYTES_PER_PERIOD);
	completed_count = zz_audio_capture_period_distance(
	    newest_period, audio_rx_last_completed_period);
	/* IOC means at least one period completed. Equal cursors mean the CPU
	 * was delayed for at least one full ring. Keep only seven periods: the
	 * eighth slot is already the formatter's active write target. */
	if (completed_count == 0U) {
		completed_count = ZZ_AUDIO_CAPTURE_RESIDENT_PERIODS;
		/* A full ring elapsed before the CPU acknowledged: the
		 * oldest periods were overwritten before publication --
		 * one capture overrun (U3 metering). */
		audio_scene_meter_capture_overrun();
	}

	if (israrx_count++>1000) {
		israrx_count = 0;
	}

	if (zz_audio_capture_can_publish(audio_interrupt_mask,
	                                 audio_capture_ready)) {
		uint8_t first_period =
		    (newest_period + AUDIO_NUM_PERIODS - completed_count + 1U) %
		    AUDIO_NUM_PERIODS;

		for (index = 0U; index < completed_count; index++) {
			uint8_t completed_period =
			    (first_period + index) % AUDIO_NUM_PERIODS;
			uint8_t *period = audio_rx_buffer +
			    completed_period * AUDIO_BYTES_PER_PERIOD;
			uint16_t sequence =
			    (audio_rx_status + 1U) &
			    ZZ_AUDIO_RX_STATUS_SEQUENCE_MASK;
			uint16_t output_frames;

			/* The S2MM port is non-coherent, while Amiga Zorro accesses use
			 * the ACP. Pull the completed DMA period into the ARM coherency
			 * domain, then publish the converted bytes back to DDR/L2. */
			Xil_DCacheInvalidateRange((INTPTR)period,
			                          AUDIO_BYTES_PER_PERIOD);
			output_frames = zz_audio_capture_convert(
			    period, audio_capture_frames);
			/* U3 metering: bounded peak/clip scan of the
			 * published (converted S16BE) period, cache-warm
			 * before the write-back flush. */
			audio_scene_meter_capture_period(
			    period, output_frames);
			Xil_DCacheFlushRange((INTPTR)period, output_frames * 4U);
			__asm__ __volatile__("dsb" ::: "memory");

			audio_rx_status = zz_audio_rx_status_pack(
			    completed_period, sequence);
		}
		amiga_interrupt_set(AMIGA_INTERRUPT_AUDIO);
	}

	audio_rx_last_completed_period = newest_period;
}

uint32_t audio_get_dma_transfer_count() {
	return XAudioFormatterGetDMATransferCount(&audio_formatter);
}

uint16_t audio_get_tx_status(void) {
	return audio_tx_status;
}

void audio_set_codec_present(int present) {
	audio_codec_is_present = present ? 1U : 0U;
}

int audio_codec_present(void) {
	return audio_codec_is_present != 0U;
}

void audio_set_interrupt_mask(uint16_t mask) {
	uint16_t old_mask = audio_interrupt_mask;

	mask &= ZZ_AUDIO_CONFIG_MASK;
	printf("[audio] irq mask: %u\n", mask);

	/* Reset BEFORE publishing the RECORD bit: isr_audio_rx can fire
	 * between these statements, and a period converted in that window
	 * would filter through the previous session's history and publish
	 * it as the new recording's first period (KTD5). */
	if ((mask & ZZ_AUDIO_CONFIG_RECORD) &&
	    !(old_mask & ZZ_AUDIO_CONFIG_RECORD))
		zz_audio_capture_reset();

	audio_interrupt_mask = mask;

	if (!mask) {
		amiga_interrupt_clear(AMIGA_INTERRUPT_AUDIO);
	}

	if ((old_mask ^ mask) & ZZ_AUDIO_CONFIG_PLAY) {
		audio_silence();
		/* Re-arm the producer-stagnation underrun detector for
		 * the playback transition (U3 metering): the producer's
		 * first refill after this enables stagnation counting. */
		audio_scene_meter_output_producer_arm(
			audio_tx_producer_seq);
	}
}

void audio_set_capture_frames(uint16_t frames) {
	if (frames == 0U || frames > ZZ_AUDIO_CAPTURE_INPUT_FRAMES)
		frames = ZZ_AUDIO_CAPTURE_INPUT_FRAMES;

	/* The AHI driver writes this register on every playback period;
	 * same-value writes must not reset the capture converter or a
	 * full-duplex recording never reaches steady state (KTD5). */
	if (frames != audio_capture_frames) {
		/* Reset first, then publish the new count, so the RX ISR
		 * cannot convert one period at the new count against the
		 * old ratio and phase. */
		zz_audio_capture_reset();
		audio_capture_frames = frames;
	}
}

uint16_t audio_get_rx_status(void) {
	return audio_rx_status;
}

// Whether a legacy/AHI client currently drives the audio output: those
// clients enable the per-period Amiga interrupt (REG_ZZ_AUDIO_CONFIG=1)
// for the duration of playback. The SDK playback binding must not
// steal the formatter while this is set.
int audio_legacy_output_active() {
	return (audio_interrupt_mask & ZZ_AUDIO_CONFIG_PLAY) != 0;
}


/* Private converter instance for the legacy/AHI per-period path. The
 * rate is re-derived on every audio_swab call; a change re-initializes
 * the instance exactly once (KTD5), and reset_resampling() clears both
 * on silence/buffer reassignment. */
static struct zz_audio_convert audio_playback_convert;
static uint32_t audio_playback_last_rate;
static int16_t audio_playback_scratch[AUDIO_BYTES_PER_PERIOD / 2];
// offset = offset from audio tx buffer
// returns audio_buffer_collision (1 or 0)
int audio_swab(uint16_t audio_buf_samples, uint32_t offset, int byteswap) {
	int audio_buffer_collision = 0;
	uint16_t* data = (uint16_t*)(audio_tx_buffer + offset);
	uint32_t audio_freq = zz_audio_playback_rate(audio_buf_samples);

	/* U3 metering: the register-fed producer's heartbeat -- one
	 * call per refilled TX period. */
	audio_tx_producer_seq++;

	//printf("[audio:%d] play: %d +%lu\n", byteswap, audio_freq, offset);

	// byteswap
	if (byteswap) {
		for (int i=0; i < audio_buf_samples * 2; i++) {
			data[i] = __builtin_bswap16(data[i]);
		}
	}

	// Qualified conversion through the shared fixed-point kernel.
	// 48 kHz stays a byte-identical bypass.
	if (audio_freq != 48000U && audio_buf_samples != 0U) {
		if (audio_freq != audio_playback_last_rate) {
			audio_playback_last_rate = audio_freq;
			zz_audio_convert_init(&audio_playback_convert,
			                      audio_freq, 48000U);
		}
		if (audio_playback_convert.ratio == NULL) {
			/* Off-table rate (not one of the six advertised):
			 * no honest conversion exists, so emit a silent
			 * period rather than wrong-speed audio with a
			 * stale tail. */
			memset(audio_tx_buffer + offset, 0,
			       AUDIO_BYTES_PER_PERIOD);
		} else {
			/* The FIR is backward-looking (output m reads
			 * inputs at or below its base), so it must not
			 * convert in place: stage the source frames in a
			 * scratch copy first. */
			memcpy(audio_playback_scratch,
			       audio_tx_buffer + offset,
			       (size_t)audio_buf_samples * 4U);
			zz_audio_convert_stream(&audio_playback_convert,
				audio_playback_scratch,
				(int16_t *)(audio_tx_buffer + offset),
				audio_buf_samples,
				AUDIO_BYTES_PER_PERIOD / 4);
		}
	} else if (audio_freq == 48000U) {
		/* 48 kHz is a byte-identical bypass, but a converted-rate
		 * session that passes through it must not resume with
		 * history from before the detour: record the transition
		 * and retire the converter so returning to a converted
		 * rate re-initializes it (44.1 -> 48 -> 44.1 kHz). */
		if (audio_playback_last_rate != 48000U) {
			audio_playback_last_rate = 48000U;
			zz_audio_convert_reset(&audio_playback_convert);
		}
	} else {
		/* A zero frame count is a client error path; silence the
		 * period instead of converting stale bytes. */
		memset(audio_tx_buffer + offset, 0,
		       AUDIO_BYTES_PER_PERIOD);
	}

	u32 txcount = audio_get_dma_transfer_count();

	// is the distance of reader (audio dma) and writer (amiga) in the ring buffer too small?
	// then signal this condition so amiga can adjust
	if (abs(txcount-offset) < AUDIO_BYTES_PER_PERIOD) {
		audio_buffer_collision = 1;
		//printf("[aswap] ring collision %d\n", abs(txcount-offset));
	} else {
		audio_buffer_collision = 0;
	}

	if (audio_buffer_collision) {
		printf("[aswap] d-a: %ld\n",txcount-offset);
	}

	return audio_buffer_collision;
}

void reset_resampling() {
	audio_playback_last_rate = 0U;
	zz_audio_convert_reset(&audio_playback_convert);
}

void audio_set_tx_buffer(uint8_t* addr) {
	printf("[audio] set tx buffer: %p\n", addr);
	audio_tx_buffer = addr;
	/*
	 * The audio/fabric 1-MiB section at 0x3FE00000 holds the formatter TX
	 * and RX rings, both direct-lease PCM rings, and their control lines.
	 * The formatter's DMA reads and writes these rings through an HP port,
	 * which does not snoop the ARM caches (the 68k's Zorro accesses use
	 * the coherent ACP); map the section non-cacheable so stale L1/L2
	 * lines cannot enter the mix.
	 */
	{
		static uint8_t audio_section_remapped;

		if (!audio_section_remapped) {
			audio_section_remapped = 1U;
			Xil_DCacheFlushRange((INTPTR)addr,
				AUDIO_TX_BUFFER_SIZE);
			Xil_SetTlbAttributes((UINTPTR)addr, NORM_NONCACHE);
			/* The direct-lease PCM rings and control lines on
			 * Zorro III live in the SDK low-DDR section
			 * (0x08100000: reserve 0x081C0000-0x081E0000 plus
			 * the Z3 audio scratch). That section holds nothing
			 * the CPU touches cached (the local surface heap
			 * ends at 0x08000000), so mapping it non-cacheable
			 * removes the same stale-line class for the lease
			 * plane at no cost (PR #88 review: the TX remap
			 * alone never covered the grants). On Zorro II the
			 * grant sits inside the aperture window beside
			 * PIP/framebuffer regions the CPU writes cached,
			 * so it keeps the qualified per-range invalidates
			 * instead of a whole-section remap. */
			Xil_SetTlbAttributes(
				(UINTPTR)0x08100000UL, NORM_NONCACHE);
			printf("[audio] audio + direct-ring sections mapped "
			       "non-cacheable\r\n");
		}
	}
	reset_resampling();
	/* U3 metering: a buffer reassignment breaks TX period
	 * continuity; resume peak scanning at the next completed
	 * period instead of scanning stale ring contents. */
	audio_tx_meter_last_period = -1;
}

void audio_set_rx_buffer(uint8_t* addr) {
	printf("[audio] set rx buffer: %p\n", addr);
	/* The formatter keeps writing its active ring until audio_init_i2s().
	 * Block the ISR before exposing the pending CPU-side pointer. */
	audio_capture_ready = 0;
	__asm__ __volatile__("dsb" ::: "memory");
	audio_rx_buffer = addr;
	zz_audio_capture_reset();
}
void audio_silence() {
	memset(audio_tx_buffer, 0, AUDIO_TX_BUFFER_SIZE);
	// TX buffers live in plain cacheable DDR and the formatter DMA does
	// not snoop; push the silence to DRAM so it takes effect this
	// period rather than on eventual eviction.
	Xil_DCacheFlushRange((INTPTR)audio_tx_buffer, AUDIO_TX_BUFFER_SIZE);
	reset_resampling();
}

// sources:
// https://webaudio.github.io/Audio-EQ-Cookbook/audio-eq-cookbook.html
// https://wiki.analog.com/resources/tools-software/sigmastudio/usingsigmastudio/systemimplementation
// https://ez.analog.com/dsp/sigmadsp/f/q-a/104470/nth-order-filter-coefficient-calculations
// https://wiki.analog.com/resources/tools-software/sigmastudio/toolbox/filters/general2ndorder
// https://ez.analog.com/dsp/sigmadsp/f/q-a/65510/parameters-with-adau1701

void adau_to_5_23(double param_dec, uint8_t* param_hex) {
	long param223;
	long param227;

	// multiply decimal number by 2^23
	param223 = param_dec * (1 << 23);

	// convert to positive binary
	param227 = param223 + (1 << 27);

	param_hex[3] = (uint8_t) param227;
	param_hex[2] = (uint8_t) (param227 >> 8);
	param_hex[1] = (uint8_t) (param227 >> 16);
	param_hex[0] = (uint8_t) (param227 >> 24);

	// invert sign bit to get correct sign
	param_hex[0] = param_hex[0] ^ 0x08;
}

double flt_omega(double fs, double f0) {
	return 2.0 * M_PI * (f0 / fs);
}

double flt_alpha(double fs, double f0) {
	double omega = flt_omega(fs, f0);
	double Q = 1.0 / sqrt(2.0);
	return sin(omega) / (2.0 * Q);
}

int audio_adau_set_lpf_params(int f0) {
	double coefficients[5];
	double b0;
	double b1;
	double b2;
	double a1;
	double a2;
	uint8_t buf[4];

	printf("[lpf] f0: %d\n", f0);
	audio_adau_lpf_coefficients(f0, coefficients);
	b0 = coefficients[0];
	b1 = coefficients[1];
	b2 = coefficients[2];
	a1 = coefficients[3];
	a2 = coefficients[4];

	adau_to_5_23(b0, buf);
	if (audio_adau_write_parameter(
			MOD_GENFILTER1_ALG0_STAGE0_B0_ADDR, buf) != 0) {
		return -1;
	}
	printf("[lpf] b0: %f\t%02x %02x %02x %02x\n", b0, buf[0], buf[1], buf[2], buf[3]);
	adau_to_5_23(b1, buf);
	if (audio_adau_write_parameter(
			MOD_GENFILTER1_ALG0_STAGE0_B1_ADDR, buf) != 0) {
		return -1;
	}
	printf("[lpf] b1: %f\t%02x %02x %02x %02x\n", b1, buf[0], buf[1], buf[2], buf[3]);
	adau_to_5_23(b2, buf);
	if (audio_adau_write_parameter(
			MOD_GENFILTER1_ALG0_STAGE0_B2_ADDR, buf) != 0) {
		return -1;
	}
	printf("[lpf] b2: %f\t%02x %02x %02x %02x\n", b2, buf[0], buf[1], buf[2], buf[3]);
	adau_to_5_23(a1, buf);
	if (audio_adau_write_parameter(
			MOD_GENFILTER1_ALG0_STAGE0_A1_ADDR, buf) != 0) {
		return -1;
	}
	printf("[lpf] a1: %f\t%02x %02x %02x %02x\n", a1, buf[0], buf[1], buf[2], buf[3]);
	adau_to_5_23(a2, buf);
	if (audio_adau_write_parameter(
			MOD_GENFILTER1_ALG0_STAGE0_A2_ADDR, buf) != 0) {
		return -1;
	}
	printf("[lpf] a2: %f\t%02x %02x %02x %02x\n\n", a2, buf[0], buf[1], buf[2], buf[3]);
	return 0;
}
/* A live LPF edit must not expose a half-updated biquad to the DSP.
 * Stage all five words into the ADAU1701 safeload slots, latch once at
 * a sample boundary, then verify. One substep per service-loop poll
 * keeps I2C off the blocking mailbox path. The full faded scene
 * assignment uses the original direct setter while output is muted. */
int audio_adau_lpf_substep(int f0, int substep)
{
	static const uint16_t addresses[5] = {
		MOD_GENFILTER1_ALG0_STAGE0_B0_ADDR,
		MOD_GENFILTER1_ALG0_STAGE0_B1_ADDR,
		MOD_GENFILTER1_ALG0_STAGE0_B2_ADDR,
		MOD_GENFILTER1_ALG0_STAGE0_A1_ADDR,
		MOD_GENFILTER1_ALG0_STAGE0_A2_ADDR
	};
	static struct {
		int cutoff;
		uint8_t expected[5][ADAU_PARAMETER_WORD_BYTES];
		int valid;
	} ctx;
	double coefficients[5];
	uint8_t buf[5];
	uint8_t readback[ADAU_PARAMETER_WORD_BYTES];
	int i;

	if (substep < 0 || substep > 10)
		return -1;
	if (substep == 0) {
		audio_adau_lpf_coefficients(f0, coefficients);
		for (i = 0; i < 5; i++)
			adau_to_5_23(coefficients[i], ctx.expected[i]);
		ctx.cutoff = f0;
		ctx.valid = 1;
	}
	if (!ctx.valid || ctx.cutoff != f0)
		return -1;
	if (substep < 5) {
		buf[0] = 0;
		memcpy(&buf[1], ctx.expected[substep],
			ADAU_PARAMETER_WORD_BYTES);
		if (adau_write40(0x34, 0x0810 + substep, buf) != 0 ||
				adau_write16(0x34, 0x0815 + substep,
					addresses[substep]) != 0)
			return -1;
		return 0;
	}
	if (substep == 5)
		return (adau_write16(0x34, 0x081C, 0x003C) != 0) ? -1 : 0;
	i = substep - 6;
	if (adau_read32(0x34, addresses[i], readback) != 0 ||
			!audio_adau_readback_matches(ctx.expected[i], readback,
				ADAU_PARAMETER_WORD_BYTES))
		return -1;
	if (substep == 10) {
		ctx.valid = 0;
		return 1;
	}
	return 0;
}


// vol range: 0-255. 127 = 0db
// vol1: paula
// vol2: i2s
int audio_adau_set_mixer_vol(int vol1, int vol2) {
	double v1 = ((double)vol1)/127.0;
	double v2 = ((double)vol2)/127.0;

	printf("[vol] v1: %f v2: %f\n", v1, v2);

	uint8_t buf[4];
	adau_to_5_23(v1, buf);
	if (audio_adau_write_parameter(
			MOD_STMIXER1_ALG0_STAGE0_VOLUME_ADDR, buf) != 0) {
		return -1;
	}
	adau_to_5_23(v2, buf);
	if (audio_adau_write_parameter(
			MOD_STMIXER1_ALG0_STAGE1_VOLUME_ADDR, buf) != 0) {
		return -1;
	}
	return 0;
}

double eq_omega(double fs, double f0);

/* A reload must verify the gains just as a cold load does. Ordinary
 * edits finish at the latch to keep their existing control latency. */
static int adau_gain_latch(void)
{
	int result = audio_adau_safeload_latch_result(
		adau_write16(0x34, 0x081C, 0x003C));

	return result > 0 && audio_scene_reload_claimed() ? 0 : result;
}

static int adau_gain_verify(uint16_t address, const uint8_t *expected)
{
	uint8_t actual[ADAU_PARAMETER_WORD_BYTES];

	return adau_read32(0x34, address, actual) == 0 &&
		audio_adau_readback_matches(expected, actual, sizeof(actual)) ?
		1 : -1;
}

/* Resumable single-parameter safeload (click-free runtime writes):
 * the ADAU1701 appnote requires safeload for parameter changes while
 * the core is streaming; a direct param-RAM write can collide with a
 * sample boundary and pop even when the parameter is outside the
 * audible path. Substeps: 0 = stage value, 1 = stage target address,
 * 2 = latch, 3 = verify on reload. Returns 0 to continue, 1 complete,
 * -1 failure. */
static struct {
	uint8_t value[ADAU_PARAMETER_WORD_BYTES];
	uint16_t address;
	int valid;
} safe1_ctx;

int audio_adau_safe_param_substep(uint16_t address,
	const uint8_t value[ADAU_PARAMETER_WORD_BYTES], int substep)
{
	uint8_t buf[5];

	if (substep < 0 || substep > 3)
		return -1;
	if (substep == 0) {
		safe1_ctx.address = address;
		memcpy(safe1_ctx.value, value, ADAU_PARAMETER_WORD_BYTES);
		safe1_ctx.valid = 1;
		buf[0] = 0;
		memcpy(&buf[1], safe1_ctx.value,
			ADAU_PARAMETER_WORD_BYTES);
		return (adau_write40(0x34, 0x0810, buf) != 0) ? -1 : 0;
	}
	if (!safe1_ctx.valid)
		return -1;
	if (substep == 1)
		return (adau_write16(0x34, 0x0815,
				safe1_ctx.address) != 0) ? -1 : 0;
	if (substep == 2)
		return adau_gain_latch();
	return adau_gain_verify(safe1_ctx.address, safe1_ctx.value);
}

/* Safeload equivalents of the single-param setters used by the
 * differential commit path; each computes then drives the same
 * value the direct setter would write, via safe_param_substep. */
int audio_adau_safe_mixer_leg(int leg, int value, int substep)
{
	double g = ((double)value) / 127.0;
	uint8_t buf[ADAU_PARAMETER_WORD_BYTES];

	adau_to_5_23(g, buf);
	return audio_adau_safe_param_substep(
		(leg == 0) ? MOD_STMIXER1_ALG0_STAGE0_VOLUME_ADDR
			   : MOD_STMIXER1_ALG0_STAGE1_VOLUME_ADDR,
		buf, substep);
}

int audio_adau_safe_vol_pan_side(int side, int vol, int pan, int substep)
{
	LONG v = vol;
	double g;
	uint8_t buf[ADAU_PARAMETER_WORD_BYTES];

	if (side == 0) {
		if (pan > 50) v -= 2 * (pan - 50);
	} else {
		if (pan < 50) v -= 2 * (50 - pan);
	}
	if (v > 100) v = 100;
	if (v < 0) v = 0;
	g = .01f * (double)v;
	adau_to_5_23(g, buf);
	return audio_adau_safe_param_substep(
		(side == 0) ? MOD_VOLUME_ALG0_GAIN1940ALGNS1_ADDR
			    : MOD_VOLUME_ALG1_GAIN1940ALGNS2_ADDR,
		buf, substep);
}

int audio_adau_safe_prefactor(int pre, int substep)
{
	/* The prefactor writes two parameter words (ALG0/ALG1):
	 * substeps 0/1 stage slot 0 value/address, 2/3 stage slot 1,
	 * and substep 4 latches both. */
	static struct {
		uint8_t buf[ADAU_PARAMETER_WORD_BYTES];
	} ctx;
	uint8_t buf5[5];

	if (substep == 0) {
		adau_to_5_23(audio_adau_prefactor_gain(pre), ctx.buf);
		buf5[0] = 0;
		memcpy(&buf5[1], ctx.buf, ADAU_PARAMETER_WORD_BYTES);
		return (adau_write40(0x34, 0x0810, buf5) != 0) ? -1 : 0;
	}
	if (substep == 1)
		return (adau_write16(0x34, 0x0815,
			MOD_PREFACTOR_ALG0_GAIN1940ALGNS3_ADDR) != 0)
			? -1 : 0;
	if (substep == 2) {
		buf5[0] = 0;
		memcpy(&buf5[1], ctx.buf, ADAU_PARAMETER_WORD_BYTES);
		return (adau_write40(0x34, 0x0811, buf5) != 0) ? -1 : 0;
	}
	if (substep == 3)
		return (adau_write16(0x34, 0x0816,
			MOD_PREFACTOR_ALG1_GAIN1940ALGNS4_ADDR) != 0)
			? -1 : 0;
	if (substep == 4)
		return adau_gain_latch();
	if (substep == 5)
		return adau_gain_verify(MOD_PREFACTOR_ALG0_GAIN1940ALGNS3_ADDR,
			ctx.buf) < 0 ? -1 : 0;
	if (substep == 6)
		return adau_gain_verify(MOD_PREFACTOR_ALG1_GAIN1940ALGNS4_ADDR,
			ctx.buf);
	return -1;
}

/*
 * Stereo separation crossfeed (issue #255): the SepMixL/SepMixR 2x2
 * matrix ahead of the master filter. Parameter order is the compiled
 * contiguous group: own L, cross L, own R, cross R. The DSP image
 * ships cross = -30 dB (the SigmaStudio knob floor), so the load
 * path writes the exact value for the configured separation.
 */
static const uint16_t separation_addresses[4] = {
	MOD_SEPMIXL_ALG0_STAGE0_VOLONE_ADDR,
	MOD_SEPMIXL_ALG0_STAGE0_VOLTWO_ADDR,
	MOD_SEPMIXR_ALG0_STAGE0_VOLONE_ADDR,
	MOD_SEPMIXR_ALG0_STAGE0_VOLTWO_ADDR
};

static void audio_adau_separation_words(int percent,
	uint8_t words[4][ADAU_PARAMETER_WORD_BYTES])
{
	unsigned p = (percent < 0) ? 0U : (unsigned)percent;
	uint32_t own = audio_separation_own_q23(p);
	uint32_t cross = audio_separation_cross_q23(p);

	audio_q23_to_param_bytes(own, words[0]);
	audio_q23_to_param_bytes(cross, words[1]);
	audio_q23_to_param_bytes(own, words[2]);
	audio_q23_to_param_bytes(cross, words[3]);
}

int audio_adau_set_separation(int percent)
{
	uint8_t words[4][ADAU_PARAMETER_WORD_BYTES];
	int i;

	printf("[sep] separation: %d%%\n", percent);
	audio_adau_separation_words(percent, words);
	for (i = 0; i < 4; i++) {
		if (audio_adau_write_parameter(separation_addresses[i],
				words[i]) != 0)
			return -1;
	}
	return 0;
}

/* Live separation edit: stage all four words, latch once at a sample
 * boundary so L' and R' never see a half-updated matrix, then verify.
 * Substeps 0..3 stage word + address, 4 latches, 5..8 read back; one
 * per service-loop poll. Returns 0 to continue, 1 when complete, -1
 * on failure. */
int audio_adau_separation_substep(int percent, int substep)
{
	static uint8_t expected[4][ADAU_PARAMETER_WORD_BYTES];
	static int valid;
	uint8_t buf[5];
	uint8_t readback[ADAU_PARAMETER_WORD_BYTES];

	if (substep < 0 || substep > 8)
		return -1;
	if (substep == 0) {
		audio_adau_separation_words(percent, expected);
		valid = 1;
	} else if (!valid) {
		return -1;
	}
	if (substep < 4) {
		buf[0] = 0;
		memcpy(&buf[1], expected[substep], ADAU_PARAMETER_WORD_BYTES);
		if (adau_write40(0x34, 0x0810 + substep, buf) != 0 ||
				adau_write16(0x34, 0x0815 + substep,
					separation_addresses[substep]) != 0)
			return -1;
		return 0;
	}
	if (substep == 4)
		return (adau_write16(0x34, 0x081C, 0x003C) != 0) ? -1 : 0;
	if (adau_read32(0x34, separation_addresses[substep - 5],
			readback) != 0 ||
			!audio_adau_readback_matches(expected[substep - 5],
				readback, ADAU_PARAMETER_WORD_BYTES))
		return -1;
	if (substep == 8) {
		printf("[sep] separation: %d%% (live edit verified)\n", percent);
		valid = 0;
		return 1;
	}
	return 0;
}

double eq_alpha(double fs, double f0);

/* Resumable EQ safeload: the commit machine drives one sub-step per
 * service-loop pass (~1ms I2C) instead of the ~11ms monolithic
 * sequence, so Zorro per-period service never starves during an EQ
 * drag. Safeload atomicity is preserved: coefficients live in the
 * safeload registers until the latch, so the DSP never applies a
 * partial biquad. The caller sequences: EQ_SUB_COEF_0..4 (stage each
 * coefficient + its target address), EQ_SUB_LATCH, EQ_SUB_VERIFY_0..4.
 * Returns 0 to continue, 1 = sequence complete, -1 = hard failure. */
int audio_adau_eq_substep(int band, int gain, int substep)
{
	static const double BandFreqs[10] = {
		31.25, 62.5, 125.0, 250.0, 500.0, 1000.0, 2000.0,
		4000.0, 8000.0, 16000.0
	};
	static struct {
		int band;
		int gain;
		uint8_t expected[5][ADAU_PARAMETER_WORD_BYTES];
		uint16_t addresses[5];
		int valid;
	} eq_ctx;

	double dBBoost, A, fs, f0, omega, alpha, a0, a1, a2, b0, b1, b2;
	double coefficients[5];
	uint8_t buf[5];
	uint8_t readback[ADAU_PARAMETER_WORD_BYTES];
	int index;

	if (band < 0 || band > 9)
		return -1;
	if (!eq_ctx.valid || eq_ctx.band != band || eq_ctx.gain != gain) {
		/* (Re)compute the biquad for this band/gain. */
		dBBoost = ((float)gain - 50.0f) * 12.0 / 50.0;
		A = pow(10.0, dBBoost / 40.0);
		fs = 48000.0f;
		f0 = BandFreqs[band];
		omega = eq_omega(fs, f0);
		alpha = eq_alpha(fs, f0);
		a0 = 1.0 + alpha / A;
		a1 = -2.0 * cos(omega);
		a2 = 1.0 - alpha / A;
		b0 = (1 + alpha * A);
		b1 = -(2.0 * cos(omega));
		b2 = (1 - alpha * A);
		a1 /= a0; a2 /= a0; b0 /= a0; b1 /= a0; b2 /= a0;
		a1 = -a1; a2 = -a2;
		coefficients[0] = b0; coefficients[1] = b1;
		coefficients[2] = b2; coefficients[3] = a1;
		coefficients[4] = a2;
		eq_ctx.addresses[0] =
			MOD_EQUALIZER_ALG0_STAGE0_B0_ADDR + band * 5;
		eq_ctx.addresses[1] =
			MOD_EQUALIZER_ALG0_STAGE0_B1_ADDR + band * 5;
		eq_ctx.addresses[2] =
			MOD_EQUALIZER_ALG0_STAGE0_B2_ADDR + band * 5;
		eq_ctx.addresses[3] =
			MOD_EQUALIZER_ALG0_STAGE0_A0_ADDR + band * 5;
		eq_ctx.addresses[4] =
			MOD_EQUALIZER_ALG0_STAGE0_A1_ADDR + band * 5;
		for (index = 0; index < 5; ++index)
			adau_to_5_23(coefficients[index],
				eq_ctx.expected[index]);
		eq_ctx.band = band;
		eq_ctx.gain = gain;
		eq_ctx.valid = 1;
	}

	if (substep >= 0 && substep < 5) {
		/* Stage coefficient substep + its target address. */
		buf[0] = 0;
		memcpy(&buf[1], eq_ctx.expected[substep],
			ADAU_PARAMETER_WORD_BYTES);
		if (adau_write40(0x34, 0x0810 + substep, buf) != 0 ||
				adau_write16(0x34, 0x0815 + substep,
						eq_ctx.addresses[substep]) != 0)
			return -1;
		return 0;
	}
	if (substep == 5) {
		/* Latch. */
		if (adau_write16(0x34, 0x081C, 0x003C) != 0)
			return -1;
		return 0;
	}
	if (substep >= 6 && substep < 11) {
		/* Verify (with the post-latch settle already elapsed). */
		index = substep - 6;
		if (adau_read32(0x34, eq_ctx.addresses[index],
				readback) != 0 ||
				!audio_adau_readback_matches(
					eq_ctx.expected[index], readback,
					ADAU_PARAMETER_WORD_BYTES))
			return -1;
		return (substep == 10) ? 1 : 0;
	}
	eq_ctx.valid = 0;
	return -1;
}

int audio_adau_set_mixer_leg(int leg, int value) {
	double g = ((double)value)/127.0;
	uint8_t buf[4];

	adau_to_5_23(g, buf);
	return audio_adau_write_parameter(
		(leg == 0) ? MOD_STMIXER1_ALG0_STAGE0_VOLUME_ADDR
			   : MOD_STMIXER1_ALG0_STAGE1_VOLUME_ADDR,
		buf);
}

int audio_adau_set_prefactor(int pre) {
	double p = audio_adau_prefactor_gain(pre);

	uint8_t buf[4];
	adau_to_5_23(p, buf);
	if (audio_adau_write_parameter(
			MOD_PREFACTOR_ALG0_GAIN1940ALGNS3_ADDR, buf) != 0 ||
			audio_adau_write_parameter(
			MOD_PREFACTOR_ALG1_GAIN1940ALGNS4_ADDR, buf) != 0) {
		return -1;
	}
	return 0;
}

int audio_adau_set_vol_pan(int vol, int pan) {
	LONG VolL, VolR;
	double vl, vr;

	VolL = vol;
	if(pan > 50) VolL -= 2*(pan-50);
	VolR = vol;
	if(pan < 50) VolR -= 2*(50-pan);

	if(VolL > 100) VolL = 100;
	if(VolR > 100) VolR = 100;
	if(VolL <   0) VolL =   0;
	if(VolR <   0) VolR =   0;

	vl = .01f * (double)VolL;
	vr = .01f * (double)VolR;

	uint8_t buf[4];
	adau_to_5_23(vl, buf);
	if (audio_adau_write_parameter(
			MOD_VOLUME_ALG0_GAIN1940ALGNS1_ADDR, buf) != 0) {
		return -1;
	}
	adau_to_5_23(vr, buf);
	if (audio_adau_write_parameter(
			MOD_VOLUME_ALG1_GAIN1940ALGNS2_ADDR, buf) != 0) {
		return -1;
	}
	return 0;
}

/* Per-side variants for the differential commit path: one verified
 * parameter write each, so a live edit step blocks the service loop
 * for half the time of the paired setter. */
int audio_adau_set_vol_pan_side(int side, int vol, int pan) {
	LONG v;
	double g;
	uint8_t buf[4];

	v = vol;
	if (side == 0) {
		if (pan > 50) v -= 2 * (pan - 50);
	} else {
		if (pan < 50) v -= 2 * (50 - pan);
	}
	if (v > 100) v = 100;
	if (v < 0) v = 0;
	g = .01f * (double)v;
	adau_to_5_23(g, buf);
	return audio_adau_write_parameter(
		(side == 0) ? MOD_VOLUME_ALG0_GAIN1940ALGNS1_ADDR
			    : MOD_VOLUME_ALG1_GAIN1940ALGNS2_ADDR,
		buf);
}

double eq_omega(double fs, double f0) {
	return 2.0 * M_PI * (f0 / fs);
}

double eq_alpha(double fs, double f0) {
	double omega = eq_omega(fs, f0);
	double Q = 1.2247449;
	return sin(omega) / (2.0 * Q);
}

// gain range: 0 = -12dB .. 50 = 0dB .. 100 = 12 dB
int audio_adau_set_eq_gain(int band, int gain) {
	if(band < 0 || band > 9) {
		return -1;
	}
	// These are the classic 
	static const double BandFreqs[10] = {
		31.25, 62.5, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0
	};
	double dBBoost = ((float)gain-50.0f)*12.0/50.0;
	double gainLinear = 1.0;
	double A= pow(10.0, dBBoost / 40.0);
	double fs = 48000.0f;
	double f0 = BandFreqs[band];

	double omega = eq_omega(fs, f0);
	double alpha = eq_alpha(fs, f0);
	
	double a0 = 1.0 + alpha/A;
	double a1 = -2.0 * cos(omega);
	double a2 = 1.0 - alpha/A;
	double b0 = (1 + alpha*A) * gainLinear;
	double b1 = -(2.0 * cos(omega)) * gainLinear;
	double b2 = (1.0 - alpha*A) * gainLinear;

	a1 /= a0;
	a2 /= a0;
	b0 /= a0;
	b1 /= a0;
	b2 /= a0;

	a1 = -a1;
	a2 = -a2;	

	printf("[equ] band: %d dB: %.1lf\n", band, dBBoost);

	// https://ez.analog.com/dsp/sigmadsp/w/documents/5182/implementing-safeload-writes-on-the-adau1701
	uint8_t buf[5];
	uint8_t expected[5][ADAU_PARAMETER_WORD_BYTES];
	uint8_t readback[ADAU_PARAMETER_WORD_BYTES];
	const uint16_t addresses[5] = {
		MOD_EQUALIZER_ALG0_STAGE0_B0_ADDR + band*5,
		MOD_EQUALIZER_ALG0_STAGE0_B1_ADDR + band*5,
		MOD_EQUALIZER_ALG0_STAGE0_B2_ADDR + band*5,
		MOD_EQUALIZER_ALG0_STAGE0_A0_ADDR + band*5,
		MOD_EQUALIZER_ALG0_STAGE0_A1_ADDR + band*5
	};
	const double coefficients[5] = { b0, b1, b2, a1, a2 };
	int index;

	buf[0] = 0;

	for (index = 0; index < 5; ++index) {
		adau_to_5_23(coefficients[index], expected[index]);
		memcpy(&buf[1], expected[index], ADAU_PARAMETER_WORD_BYTES);
		if (adau_write40(0x34, 0x0810 + index, buf) != 0 ||
				adau_write16(0x34, 0x0815 + index,
						addresses[index]) != 0) {
			printf("[equ] safeload staging failed at index %d\n",
					index);
			return -1;
		}
	}

	// Initiate safeload transfer bit, address 0x081C
	if (adau_write16(0x34, 0x081C, 0x003C) != 0) {
		printf("[equ] safeload transfer trigger failed\n");
		return -1;
	}

	usleep(25);

	for (index = 0; index < 5; ++index) {
		if (adau_read32(0x34, addresses[index], readback) != 0 ||
				!audio_adau_readback_matches(expected[index],
						readback,
						ADAU_PARAMETER_WORD_BYTES)) {
			printf("[equ] safeload verify failed at parameter "
					"0x%03x\n", addresses[index]);
			return -1;
		}
	}
	return 0;
}

int audio_adau_limiter_verify(uint16_t address, uint32_t expected)
{
	uint8_t bytes[4];
	bytes[0] = (uint8_t)(expected >> 24) & 0x0fU;
	bytes[1] = (uint8_t)(expected >> 16);
	bytes[2] = (uint8_t)(expected >> 8);
	bytes[3] = (uint8_t)expected;
	return adau_gain_verify(address, bytes) < 0 ? -1 : 0;
}

/* Live threshold read for the bench BEGIN snapshot: one bounded I2C
 * read in the mailbox handler, serialized with poll-side I2C by the
 * single-threaded service loop. */
int audio_adau_limiter_threshold_get(uint32_t *value)
{
	uint8_t actual[ADAU_PARAMETER_WORD_BYTES];

	if (value == 0)
		return -1;
	if (adau_read32(0x34, LIMITER_THRESHOLD_ADDR, actual) != 0)
		return -1;
	*value = ((uint32_t)(actual[0] & 0x0fU) << 24) |
		((uint32_t)actual[1] << 16) |
		((uint32_t)actual[2] << 8) | (uint32_t)actual[3];
	return 0;
}

#include "../../../test/audio/ax_probe.h"
#include "xuartps_hw.h"

static unsigned trace_pending, trace_age;

static void bench_trace_drain(void)
{
	int rc;

	/* One row fits the empty 64-byte FIFO. No UART wait on the Zorro path. */
	if (!trace_pending || audio_interrupt_mask || audio_fabric_output_busy() ||
	    !(XUartPs_ReadReg(STDOUT_BASEADDRESS, XUARTPS_SR_OFFSET) & XUARTPS_SR_TXEMPTY))
		return;
	rc = ax_probe_print_next(&trace_age);
	if (rc > 0) return;
	ax_probe_arm();
	xil_printf("[axprobe] end cmd=%x rows=%u status=%d\r\n", trace_pending, trace_age, rc);
	trace_pending = 0;
}

unsigned bench_command, bench_acks;
static enum { PRE, LOW, WAIT_PLL, CHECK, RECOVER, POST, DELAYED, LATER } bench_state;
static XTime pulse, edge, peak;
static unsigned sample, first_ack, polls;

void bench_cancel(void)
{
	bench_command = bench_fail = sample = 0;
	bench_state = PRE;
}

void bench_event(int done)
{
	XTime t;
	if (bench_state != RECOVER) return;
	XTime_GetTime(&t);
	printf("[bench] %s ms=%lu\n", done ? "restored" : "attempt",
		(unsigned long)((t-pulse)*1000/COUNTS_PER_SECOND));
	if (done) {
		edge = t;
		bench_state = POST;
	} else {
		bench_acks = first_ack = 0;
	}
}

static int snapshot(const char *point)
{
	static const u16 params[] = { MOD_STMIXER1_ALG0_STAGE0_VOLUME_ADDR,
		MOD_STMIXER1_ALG0_STAGE1_VOLUME_ADDR, MOD_VOLUME_ALG0_GAIN1940ALGNS1_ADDR,
		MOD_VOLUME_ALG1_GAIN1940ALGNS2_ADDR, MOD_EQUALIZER_ALG0_STAGE0_B0_ADDR+15,
		MOD_GENFILTER1_ALG0_STAGE0_B0_ADDR, LIMITER_THRESHOLD_ADDR };
	static u8 ctrl[2], word[5], p[7][4];
	uint64_t retired;
	unsigned i;
	if (!sample) {
		if (adau_read_burst(0x34,2076,ctrl,2)) goto bad;
		++sample;
		return 0;
	}
	if (sample == 1) {
		if (adau_read_burst(0x34,1024,word,5)) goto bad;
		audio_fabric_output_clock(&retired, NULL, NULL);
		printf("[bench] %s mask=%u producer=%lu tx=%04x rx=%04x core=%02x%02x word0=%02x%02x%02x%02x%02x\n",
			point, audio_interrupt_mask | (audio_fabric_output_busy()?ZZ_AUDIO_CONFIG_PLAY:0U),
			(unsigned long)retired, audio_tx_status, audio_rx_status, ctrl[0],ctrl[1],
			word[0],word[1],word[2],word[3],word[4]);
		if (bench_state == CHECK) { sample=0; return 1; }
		++sample;
		return 0;
	}
	i = sample - 2;
	if (adau_read32(0x34,params[i],p[i])) goto bad;
	if (++sample < 9) return 0;
	printf("[bench] %s params",point);
	for (i=0;i<7;++i)
		printf(" %u:%02x%02x%02x%02x",params[i],p[i][0],p[i][1],p[i][2],p[i][3]);
	printf("\n");
	sample=0;
	return 1;
bad:
	printf("[bench] %s read failed\n",point);
	bench_cancel();
	return 0;
}

void bench_poll(void)
{
	XTime t, end;
	if (!bench_command) {
		audio_dsp_watch_poll();
		bench_trace_drain();
		return;
	}
	XTime_GetTime(&t);
	switch (bench_state) {
	case PRE:
		if (trace_pending || !audio_codec_present() || !audio_scene_quiescent() ||
		    (!audio_interrupt_mask && !audio_fabric_output_busy())) {
			printf("[bench] rejected\n");
			bench_cancel();
			return;
		}
		if (!snapshot("before")) return;
		bench_fail = bench_command==0xad52;
		polls=peak=bench_banks=bench_serial=0;
		printf("[bench] pulse %04x\n",bench_command);
		audio_dsp_reset_line(1);
		XTime_GetTime(&pulse);
		bench_state=LOW;
		return;
	case LOW:
		if (t-pulse < (COUNTS_PER_SECOND+999)/1000) return;
		audio_dsp_reset_line(0);
		XTime_GetTime(&edge);
		bench_state=WAIT_PLL;
		return;
	case WAIT_PLL:
		if (t-edge >= (COUNTS_PER_SECOND+39)/40) bench_state=CHECK;
		return;
	case CHECK:
		if (snapshot("reset")) bench_state=RECOVER;
		return;
	case RECOVER:
		audio_dsp_watch_poll();
		XTime_GetTime(&end);
		if (end-t>peak) peak=end-t;
		++polls;
		if (bench_state == POST) {
			printf("[bench] polls=%u max_us=%lu acks=%u banks=%u serial=%04x\n",
				polls,(unsigned long)(peak*1000000/COUNTS_PER_SECOND),
				bench_acks-first_ack,bench_banks,bench_serial);
		}
		return;
	case POST:
		if (snapshot("after")) bench_state=DELAYED;
		return;
	case DELAYED:
		if (t-edge >= COUNTS_PER_SECOND*3/4) {
			ax_probe_freeze();
			trace_pending = bench_command;
			trace_age = 0;
			bench_state=LATER;
			printf("[axprobe] frozen cmd=%04x ms=%lu\n", bench_command,
				(unsigned long)((t-pulse)*1000/COUNTS_PER_SECOND));
		}
		else audio_dsp_watch_poll();
		return;
	case LATER:
		if (snapshot("later")) bench_cancel();
		return;
	}
}
