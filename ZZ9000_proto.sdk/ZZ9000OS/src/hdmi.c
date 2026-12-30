#include "xiicps.h"
#include "hdmi.h"
#include "cpu_clock.h"
#include "interrupt.h"
#include <stdio.h>
#include <sleep.h>

#define IIC_DEVICE_ID	XPAR_XIICPS_0_DEVICE_ID
#define HDMI_I2C_ADDR 	0x3b
#define IIC_SCLK_RATE	400000
#define I2C_PAUSE 10
#define SII9022_SYS_CTRL 0x1a
#define SII9022_SYS_CTRL_HDMI 0x01
#define SII9022_SYS_CTRL_PWR_DWN 0x10

// I2C controller instances
XIicPs Iic;

int i2c_write_byte(XIicPs* iic, u8 i2c_addr, u8 addr, u8 value) {
	u8 buffer[2];
	buffer[0] = addr;
	buffer[1] = value;
	int status;

	while (XIicPs_BusIsBusy(iic)) {};
	status = XIicPs_MasterSendPolled(iic, buffer, 2, i2c_addr);
	while (XIicPs_BusIsBusy(iic)) {};
	usleep(I2C_PAUSE);
	if (status != XST_SUCCESS)
		return status;

	status = XIicPs_MasterSendPolled(iic, buffer, 1, i2c_addr);
	if (status != XST_SUCCESS)
		return status;
	while (XIicPs_BusIsBusy(iic)) {};
	usleep(I2C_PAUSE);
	buffer[1] = 0xff;
	status = XIicPs_MasterRecvPolled(iic, buffer + 1, 1, i2c_addr);

	if (buffer[1] != value) {
		printf("[i2c:%x] new value of 0x%x: 0x%x (should be 0x%x)\n", i2c_addr, addr,
				buffer[1], value);
	}

	return status;
}

int i2c_read_byte(XIicPs* iic, u8 i2c_addr, u8 addr, u8* buffer) {
	buffer[0] = addr;
	buffer[1] = 0xff;
	while (XIicPs_BusIsBusy(iic)) {};
	int status = XIicPs_MasterSendPolled(iic, buffer, 1, i2c_addr);
	while (XIicPs_BusIsBusy(iic)) {};
	usleep(I2C_PAUSE);
	status = XIicPs_MasterRecvPolled(iic, buffer + 1, 1, i2c_addr);

	return status;
}

int hdmi_ctrl_write_byte(u8 addr, u8 value) {
	return i2c_write_byte(&Iic, HDMI_I2C_ADDR, addr, value);
}

int hdmi_ctrl_read_byte(u8 addr, u8* buffer) {
	return i2c_read_byte(&Iic, HDMI_I2C_ADDR, addr, buffer);
}

struct sii9022_reg {
	u8 addr;
	u8 value;
};

static const struct sii9022_reg sii9022_setup[] = {
	{ 0x1e, 0x00 }, /* TPI Device Power State Control Data */
	{ 0x09, 0x00 },
	{ 0x0a, 0x00 },
	{ 0x60, 0x04 }, /* TPI Interrupt Enable */
	{ 0x3c, 0x01 }
};

enum sii9022_mode_index {
	SII_MODE_PIXEL_CLOCK_LSB,
	SII_MODE_PIXEL_CLOCK_MSB,
	SII_MODE_REFRESH_LSB,
	SII_MODE_REFRESH_MSB,
	SII_MODE_HTOTAL_LSB,
	SII_MODE_HTOTAL_MSB,
	SII_MODE_VTOTAL_LSB,
	SII_MODE_VTOTAL_MSB,
	SII_MODE_PIXEL_REPEAT,
	SII_MODE_REG_COUNT
};

static struct sii9022_reg sii9022_mode[SII_MODE_REG_COUNT] = {
	{ 0x00, 0x4c },
	{ 0x01, 0x1d },
	{ 0x02, 0x70 },
	{ 0x03, 0x17 },
	{ 0x04, 0x70 },
	{ 0x05, 0x06 },
	{ 0x06, 0xee },
	{ 0x07, 0x02 },
	/* 1x, 24-bit RGB, EDGE=0: sample on IDCK falling edge. */
	{ 0x08, 0x60 }
};

/* Bit 1 causes two purple columns on DVI monitors, so keep DVI/HDMI
 * selection explicit instead of hiding it in a packed register table. */
static u8 sii9022_output_ctrl;

static int hdmi_ctrl_write_regs(const struct sii9022_reg *regs, int count) {
	int i, status = XST_SUCCESS;

	for (i = 0; i < count; i++) {
		status |= hdmi_ctrl_write_byte(regs[i].addr, regs[i].value);
		usleep(1);
	}
	return status;
}

static void hdmi_set_video_mode(u16 htotal, u16 vtotal, u32 pixelclock_hz,
		u16 vhz, u8 hdmi) {
	/*
	 * SII9022 registers
	 *
	 0x00, 0x4c,	// PixelClock/10000 - LSB
	 0x01, 0x1d,	// PixelClock/10000 - MSB
	 0x02, 0x70,	// Frequency in HZ - LSB
	 0x03, 0x17,	// Vertical Frequency in HZ - MSB
	 0x04, 0x70,	// Total Pixels per line - LSB
	 0x05, 0x06,	// Total Pixels per line - MSB
	 0x06, 0xEE,	// Total Lines - LSB
	 0x07, 0x02,	// Total Lines - MSB
	 0x08, 0x70, // pixel repeat rate?
	 0x1a, 0x00, // 0: DVI, 1: HDMI
	 */

	// see also https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/bridge/sii902x.c#L358
	sii9022_mode[SII_MODE_PIXEL_CLOCK_LSB].value = pixelclock_hz / 10000;
	sii9022_mode[SII_MODE_PIXEL_CLOCK_MSB].value = (pixelclock_hz / 10000) >> 8;
	sii9022_mode[SII_MODE_REFRESH_LSB].value = vhz * 100;
	sii9022_mode[SII_MODE_REFRESH_MSB].value = (vhz * 100) >> 8;
	sii9022_mode[SII_MODE_HTOTAL_LSB].value = htotal;
	sii9022_mode[SII_MODE_HTOTAL_MSB].value = htotal >> 8;
	sii9022_mode[SII_MODE_VTOTAL_LSB].value = vtotal;
	sii9022_mode[SII_MODE_VTOTAL_MSB].value = vtotal >> 8;
	sii9022_output_ctrl = hdmi;
}

static int hdmi_initialized = 0;

/* Only a completed HDMI video transaction may be rearmed after a DSP
 * reload. A failed PLL lock can leave a prepared mode with TMDS down. */
static int audio_requested;
static int audio_codec_is_ready;
static int audio_output;
static int video_prepared;
static int audio_armed;
static unsigned int rearm_offset;

/* TPI 0x26: I2S input, two-channel layout, PCM; bit 4 mutes. */
static const u8 sii9022_audio_mute[] = { 0x26, 0x91 };
static const u8 sii9022_audio_unmute[] = { 0x26, 0x81 };

/* The muted audio setup as length-prefixed I2C writes, in the order of
 * Linux sii902x_audio_hw_params(), for 48 kHz 16-bit stereo on SD0.
 * 0x20: sample on SCK rising, standard I2S, left while WS is low (TPI
 * Programmer's Reference; Linux sets the opposite WS bit). Only SCK, WS and
 * SD0 are driven: the data sheet allows an internally generated audio master
 * clock instead of MCLK but names no register for it, so the MCLK multiplier
 * stays zero. The InfoFrame follows the Programmer's Reference, where 0xBF
 * selects the buffer and repeat mode and the frame starts at 0xC0. */
static const u8 sii9022_audio_setup[] = {
	2, 0x26, 0x91,
	2, 0x20, 0x80,
	2, 0x1f, 0x80,			/* SD0 to FIFO 0 */
	2, 0x27, 0x58,			/* 16 bit, 48 kHz */
	6, 0x21, 0x04, 0x00, 0x00, 0x02, 0x02,	/* IEC 60958 status */
	16, 0xbf, 0xc2, 0x84, 0x01, 0x0a, 0x70, 0x01,	/* two channels */
		0, 0, 0, 0, 0, 0, 0, 0, 0,
	2, 0xbc, 0x02,			/* page 2 register 0x24: */
	2, 0xbd, 0x24,			/* 16-bit I2S input words */
	2, 0xbe, 0x02,
};

/* AVI InfoFrame for HDMI mode: checksum, then RGB with no VIC or aspect. */
static const u8 sii9022_avi_infoframe[] = {
	0x0c, 0x6f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

/* A stuck transmitter must not stop Zorro service during DSP recovery. */
static int sii9022_idle(void)
{
	for (unsigned int i = 0; i < 1000; ++i) {
		if (!XIicPs_BusIsBusy(&Iic))
			return 1;
		usleep(1);
	}
	return 0;
}

/* One write without read-back, for InfoFrame and indexed registers that
 * must not be read back. Returns the status of the send itself. */
static int sii9022_send(const u8 *data, int count)
{
	int status;

	if (!sii9022_idle())
		return XST_FAILURE;
	status = XIicPs_MasterSendPolled(&Iic, (u8 *)data, count, HDMI_I2C_ADDR);
	if (!sii9022_idle())
		return XST_FAILURE;
	usleep(I2C_PAUSE);
	if (status != XST_SUCCESS)
		printf("[hdmi] write to 0x%x failed\n", data[0]);
	return status;
}

static int sii9022_audio_write(unsigned int *offset)
{
	unsigned int i = *offset;
	unsigned int len = sii9022_audio_setup[i];

	*offset += len + 1U;
	return sii9022_send(&sii9022_audio_setup[i + 1U], len);
}

static int sii9022_audio_load(void)
{
	unsigned int i = 0;

	while (i < sizeof(sii9022_audio_setup)) {
		int status = sii9022_audio_write(&i);

		if (status != XST_SUCCESS)
			return status;
	}
	return XST_SUCCESS;
}

void hdmi_audio_configure(int requested) {
	audio_requested = requested != 0;
}

void hdmi_audio_codec_ready(int ready) {
	uint32_t video_irq_enabled;

	if (!audio_requested) {
		audio_codec_is_ready = ready;
		return;
	}

	/* A mode set from the video interrupt writes the same registers. */
	video_irq_enabled = video_interrupt_pause();
	rearm_offset = 0;
	audio_codec_is_ready = ready;
	/* Before the first HDMI mode, prepare_mode() picks the state up. */
	if (audio_output) {
		if (!ready)
			sii9022_send(sii9022_audio_mute,
				sizeof(sii9022_audio_mute));
		else if (sii9022_audio_load() == XST_SUCCESS)
			sii9022_send(sii9022_audio_unmute,
				sizeof(sii9022_audio_unmute));
	}
	video_interrupt_restore(video_irq_enabled);
}

int hdmi_audio_rearm_step(void)
{
	uint32_t enabled;
	int done = 1;

	if (!audio_requested) {
		audio_codec_is_ready = 1;
		return 1;
	}
	enabled = video_interrupt_pause();
	if (audio_output) {
		if (rearm_offset < sizeof(sii9022_audio_setup))
			done = sii9022_audio_write(&rearm_offset) != XST_SUCCESS;
		else
			sii9022_send(sii9022_audio_unmute, sizeof(sii9022_audio_unmute));
	}
	/* An HDMI failure does not invalidate the DSP. A later mode set
	 * retries the setup; never unmute a partial setup here. */
	if (done) {
		rearm_offset = 0;
		audio_codec_is_ready = 1;
	}
	video_interrupt_restore(enabled);
	return done;
}

static void hdmi_ctrl_initialize(void) {
	XIicPs_Config *config;
	config = XIicPs_LookupConfig(IIC_DEVICE_ID);
	int status = XIicPs_CfgInitialize(&Iic, config, config->BaseAddress);
	//printf("XIicPs_CfgInitialize: %d\n", status);
	/* SCL follows CPU_1x: keep it within the rate at an overclocked CPU. */
	Iic.Config.InputClockHz = cpu_clock_apb_hz(config->InputClockHz);
	usleep(10000);
	//printf("XIicPs is ready: %lx\n", Iic.IsReady);

	status = XIicPs_SelfTest(&Iic);
	//printf("XIicPs_SelfTest: %x\n", status);

	status = XIicPs_SetSClk(&Iic, IIC_SCLK_RATE);
	//printf("XIicPs_SetSClk: %x\n", status);

	usleep(2500);

	// reset
	status = hdmi_ctrl_write_byte(0xc7, 0);

	u8 buffer[2];
	status = hdmi_ctrl_read_byte(0x1b, buffer);
	//printf("[%d] TPI device id: 0x%x\n", status, buffer[1]);
	status = hdmi_ctrl_read_byte(0x1c, buffer);
	//printf("[%d] TPI revision 1: 0x%x\n",status,buffer[1]);

	(void)status;
	hdmi_initialized = 1;
}

void hdmi_ctrl_prepare_mode(struct zz_video_mode *mode) {
	int status = XST_SUCCESS;

	if (!hdmi_initialized) {
		hdmi_ctrl_initialize();
		hdmi_ctrl_write_regs(sii9022_setup,
			sizeof(sii9022_setup) / sizeof(sii9022_setup[0]));
	}
	audio_output = 0;
	/* A video IRQ may have interrupted a foreground rearm between
	 * writes, including the indexed page, register and data writes. */
	rearm_offset = 0;

	/* A real TMDS clock loss gives displays an unambiguous retraining
	 * event. Merely changing the live input clock can leave some receivers
	 * latched in "out of range" until their input is toggled. */
	if (audio_requested) {
		static const u8 hdmi_power_down[] = { SII9022_SYS_CTRL,
			SII9022_SYS_CTRL_PWR_DWN | SII9022_SYS_CTRL_HDMI };

		status = sii9022_send(hdmi_power_down, sizeof(hdmi_power_down));
	} else {
		hdmi_ctrl_write_byte(SII9022_SYS_CTRL, SII9022_SYS_CTRL_PWR_DWN);
	}
	hdmi_set_video_mode(mode->hmax, mode->vmax, mode->phz, mode->vhz,
		mode->hdmi);
	status |= hdmi_ctrl_write_regs(sii9022_mode, SII_MODE_REG_COUNT);

	if (!audio_requested)
		return;
	status |= sii9022_send(sii9022_avi_infoframe,
		sizeof(sii9022_avi_infoframe));
	video_prepared = status == XST_SUCCESS;
	audio_armed = audio_codec_is_ready && video_prepared &&
		sii9022_audio_load() == XST_SUCCESS;
	/* If the first setup write failed, the previous mode's unmute
	 * can still be latched when TMDS comes back up. */
	if (!audio_armed)
		sii9022_send(sii9022_audio_mute, sizeof(sii9022_audio_mute));
}

void hdmi_ctrl_enable_output(void) {
	static const u8 power_d0[] = { 0x1e, 0x00 };
	static const u8 hdmi_on[] = { SII9022_SYS_CTRL, SII9022_SYS_CTRL_HDMI };
	int status;

	if (!hdmi_initialized)
		return;

	/* hdmi_set_video_mode() prepared the DVI/HDMI selection while leaving
	 * the power-down bit clear. */
	if (!audio_requested) {
		hdmi_ctrl_write_byte(SII9022_SYS_CTRL, sii9022_output_ctrl);
		return;
	}

	/* The chip takes DVI or HDMI from 0x1a bit 0 only when D0 is written. */
	status = sii9022_send(power_d0, sizeof(power_d0));
	status |= sii9022_send(hdmi_on, sizeof(hdmi_on));
	audio_output = video_prepared && status == XST_SUCCESS;
	if (audio_output && audio_armed && audio_codec_is_ready)
		sii9022_send(sii9022_audio_unmute, sizeof(sii9022_audio_unmute));
}

