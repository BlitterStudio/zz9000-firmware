/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Run the SiI9022A driver against a recording I2C model and compare the exact
 * ordered writes: the default DVI stream, both boot orders, codec recovery and
 * failed sends. This proves register ordering only, not what a sink receives.
 */
#include <assert.h>
#include <string.h>
#include "xparameters.h"
#include "xil_printf.h"
#include "../../ZZ9000_proto.sdk/ZZ9000OS/src/hdmi.c"

/* Writes as length-prefixed records, including the register address. */
static u8 log_bytes[1024];
static unsigned log_len, writes, sends;
static int fail_write = -1;
static int bus_busy;
static u8 registers[256], pointer;
/* The video interrupt, and a mode set it wants to run during a send. */
static uint32_t video_irq_enabled = 1;
static int irq_deferred, irq_attempt_armed;
static unsigned irq_pauses;

static void video_irq(void);

uint32_t video_interrupt_pause(void)
{
	uint32_t enabled = video_irq_enabled;

	++irq_pauses;
	video_irq_enabled = 0;
	return enabled;
}

void video_interrupt_restore(uint32_t enabled)
{
	if (!enabled)
		return;
	video_irq_enabled = 1;
	if (irq_deferred) {
		irq_deferred = 0;
		video_irq();
	}
}

XIicPs_Config *XIicPs_LookupConfig(u16 id)
{
	static XIicPs_Config config;
	(void)id;
	return &config;
}
s32 XIicPs_CfgInitialize(XIicPs *instance, XIicPs_Config *config, u32 address)
{
	(void)instance; (void)config; (void)address;
	return XST_SUCCESS;
}
uint32_t cpu_clock_apb_hz(uint32_t boot_hz) { return boot_hz; }
s32 XIicPs_BusIsBusy(XIicPs *instance) { (void)instance; return bus_busy; }
s32 XIicPs_SelfTest(XIicPs *instance) { (void)instance; return XST_SUCCESS; }
s32 XIicPs_SetSClk(XIicPs *instance, u32 rate)
{
	(void)instance; (void)rate;
	return XST_SUCCESS;
}
s32 XIicPs_MasterSendPolled(XIicPs *instance, u8 *data, s32 count, u16 address)
{
	(void)instance;
	assert(address == HDMI_I2C_ADDR);
	++sends;
	pointer = data[0];
	if (count == 1) {
		/* Read-back pointer: never on InfoFrame, audio or indexed
		 * registers (0xc7 is the TPI reset, not part of them). */
		assert(!(data[0] >= 0x0c && data[0] <= 0x19));
		assert(!(data[0] >= 0x1f && data[0] <= 0x28));
		assert(data[0] == 0xc7 || data[0] < 0xbc || data[0] > 0xcd);
		return XST_SUCCESS;
	}
	assert(log_len + (unsigned)count + 1U <= sizeof(log_bytes));
	log_bytes[log_len++] = (u8)count;
	memcpy(log_bytes + log_len, data, (size_t)count);
	log_len += (unsigned)count;
	int status = (int)writes++ == fail_write ? XST_FAILURE : XST_SUCCESS;
	if (status == XST_SUCCESS) {
		for (s32 i = 1; i < count; ++i)
			registers[(u8)(data[0] + i - 1)] = data[i];
	}

	if (irq_attempt_armed) {
		irq_attempt_armed = 0;
		if (video_irq_enabled)
			video_irq();
		else
			irq_deferred = 1;
	}
	return status;
}
s32 XIicPs_MasterRecvPolled(XIicPs *instance, u8 *data, s32 count, u16 address)
{
	(void)instance; (void)count; (void)address;
	data[0] = registers[pointer];
	return XST_SUCCESS;
}
void usleep(unsigned long useconds) { (void)useconds; }

static struct zz_video_mode mode = {
	.hmax = 1056, .vmax = 628, .phz = 40000000, .vhz = 60,
};

#define INIT \
	2, 0xc7, 0x00, 2, 0x1e, 0x00, 2, 0x09, 0x00, 2, 0x0a, 0x00, \
	2, 0x60, 0x04, 2, 0x3c, 0x01
#define TIMING \
	2, 0x00, 0xa0, 2, 0x01, 0x0f, 2, 0x02, 0x70, 2, 0x03, 0x17, \
	2, 0x04, 0x20, 2, 0x05, 0x04, 2, 0x06, 0x74, 2, 0x07, 0x02, \
	2, 0x08, 0x60
#define AVI 15, 0x0c, 0x6f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
#define MUTE 2, 0x26, 0x91
#define UNMUTE 2, 0x26, 0x81
#define AUDIO \
	MUTE, 2, 0x20, 0x80, 2, 0x1f, 0x80, 2, 0x27, 0x58, \
	6, 0x21, 0x04, 0x00, 0x00, 0x02, 0x02, \
	16, 0xbf, 0xc2, 0x84, 0x01, 0x0a, 0x70, 0x01, \
		0, 0, 0, 0, 0, 0, 0, 0, 0, \
	2, 0xbc, 0x02, 2, 0xbd, 0x24, 2, 0xbe, 0x02
#define HDMI_DOWN 2, 0x1a, 0x11
#define HDMI_UP 2, 0x1e, 0x00, 2, 0x1a, 0x01

static const u8 dvi_first[] = { INIT, 2, 0x1a, 0x10, TIMING, 2, 0x1a, 0x00 };
static const u8 dvi_change[] = { 2, 0x1a, 0x10, TIMING, 2, 0x1a, 0x00 };
static const u8 video_first[] = {
	INIT, HDMI_DOWN, TIMING, AVI, MUTE, HDMI_UP
};
static const u8 codec_first[] = {
	INIT, HDMI_DOWN, TIMING, AVI, AUDIO, HDMI_UP, UNMUTE
};
static const u8 muted_change[] = { HDMI_DOWN, TIMING, AVI, MUTE, HDMI_UP };
static const u8 ready_change[] = {
	HDMI_DOWN, TIMING, AVI, AUDIO, HDMI_UP, UNMUTE
};
static const u8 rearm[] = { AUDIO, UNMUTE };
static const u8 mute_only[] = { MUTE };

static void clear_log(void)
{
	log_len = writes = sends = 0;
	fail_write = -1;
}

static void power_on(void)
{
	hdmi_initialized = 0;
	audio_requested = audio_codec_is_ready = 0;
	audio_output = video_prepared = audio_armed = 0;
	video_irq_enabled = 1;
	irq_deferred = irq_attempt_armed = 0;
	irq_pauses = 0;
	clear_log();
}

static void set_mode(void)
{
	hdmi_ctrl_prepare_mode(&mode);
	hdmi_ctrl_enable_output();
}

static void video_irq(void)
{
	set_mode();
}

#define ASSERT_LOG(expected) do { \
	assert(log_len == sizeof(expected)); \
	assert(memcmp(log_bytes, expected, sizeof(expected)) == 0); \
	clear_log(); \
} while (0)

static int logged(u8 reg, u8 value)
{
	for (unsigned i = 0; i < log_len; i += log_bytes[i] + 1U)
		if (log_bytes[i] == 2 && log_bytes[i + 1] == reg &&
		    log_bytes[i + 2] == value)
			return 1;
	return 0;
}

static void test_default_output_unchanged(void)
{
	power_on();
	hdmi_audio_codec_ready(1);
	assert(sends == 0);
	set_mode();
	ASSERT_LOG(dvi_first);
	hdmi_audio_codec_ready(0);
	hdmi_audio_codec_ready(1);
	assert(sends == 0 && irq_pauses == 0);
	set_mode();
	ASSERT_LOG(dvi_change);
}

static void test_video_first_and_recovery(void)
{
	power_on();
	hdmi_audio_configure(1);
	set_mode();
	ASSERT_LOG(video_first);
	hdmi_audio_codec_ready(1);
	ASSERT_LOG(rearm);

	/* Codec reset: mute, stay muted through a mode change, then restore
	 * without touching the video. */
	hdmi_audio_codec_ready(0);
	ASSERT_LOG(mute_only);
	set_mode();
	ASSERT_LOG(muted_change);
	hdmi_audio_codec_ready(1);
	ASSERT_LOG(rearm);
	set_mode();
	ASSERT_LOG(ready_change);
}

/* A mode set from the video interrupt waits for a foreground re-arm, so the
 * two register sequences never interleave. */
static void test_irq_held_off(void)
{
	static const u8 rearm_then_change[] = {
		AUDIO, UNMUTE,
		HDMI_DOWN, TIMING, AVI, AUDIO, HDMI_UP, UNMUTE
	};

	power_on();
	hdmi_audio_configure(1);
	set_mode();
	clear_log();
	irq_attempt_armed = 1;
	hdmi_audio_codec_ready(1);
	assert(irq_pauses == 1 && !irq_deferred && video_irq_enabled == 1);
	ASSERT_LOG(rearm_then_change);

	/* A caller that already holds the interrupt off keeps it that way. */
	video_irq_enabled = 0;
	hdmi_audio_codec_ready(0);
	assert(video_irq_enabled == 0);
}

static void test_codec_first(void)
{
	power_on();
	hdmi_audio_configure(1);
	hdmi_audio_codec_ready(1);
	assert(sends == 0); /* the I2C controller is not set up yet */
	set_mode();
	ASSERT_LOG(codec_first);
	unsigned avi_sum = 0x82 + 2 + 13, audio_sum = 0;
	for (unsigned i = 0x0c; i <= 0x19; ++i)
		avi_sum += registers[i];
	for (unsigned i = 0xc0; i <= 0xcd; ++i)
		audio_sum += registers[i];
	assert((avi_sum & 255) == 0 && (audio_sum & 255) == 0);
}

static void test_failed_sends(void)
{
	/* Every write of a re-arm but the unmute itself. */
	for (int i = 0; i < 9; ++i) {
		power_on();
		hdmi_audio_configure(1);
		set_mode();
		clear_log();
		fail_write = i;
		hdmi_audio_codec_ready(1);
		assert(writes == (unsigned)i + 1U);
		assert(!logged(0x26, 0x81));
		clear_log();
		hdmi_audio_codec_ready(1);
		ASSERT_LOG(rearm);
	}

	/* A mode change: power down (0), AVI (10), audio setup (11..19), D0
	 * (20) and TMDS up (21). Writes 1..9 are the unchanged video timing.
	 * Video still comes up and audio stays muted. */
	for (int i = 0; i <= 21; ++i) {
		power_on();
		hdmi_audio_configure(1);
		hdmi_audio_codec_ready(1);
		set_mode();
		assert(registers[0x26] == 0x81);
		clear_log();
		fail_write = i;
		set_mode();
		assert(logged(0x1a, 0x01));
		assert(!logged(0x26, 0x81));
		assert(registers[0x26] == 0x91);
		clear_log();
		set_mode();
		ASSERT_LOG(ready_change);
		assert(registers[0x26] == 0x81);
	}
}

static void test_incremental_rearm(void)
{
	power_on();
	assert(hdmi_audio_rearm_step() && sends == 0);
	hdmi_audio_configure(1);
	set_mode();
	clear_log();
	hdmi_audio_codec_ready(0);
	ASSERT_LOG(mute_only);
	/* A video IRQ lands partway through the indexed writes. The next
	 * pass must start from mute, not send a stale register or data. */
	for (unsigned i = 0; i < 7; ++i)
		assert(!hdmi_audio_rearm_step() && writes == i + 1);
	clear_log();
	irq_attempt_armed = 1;
	assert(!hdmi_audio_rearm_step());
	assert(!irq_deferred && video_irq_enabled && !logged(0x26, 0x81));
	clear_log();
	for (unsigned i = 0; i < 10; ++i) {
		assert(hdmi_audio_rearm_step() == (i == 9));
		assert(writes == i + 1);
	}
	ASSERT_LOG(rearm);

	hdmi_audio_codec_ready(0);
	clear_log();
	fail_write = 1;
	assert(!hdmi_audio_rearm_step());
	assert(hdmi_audio_rearm_step() && !logged(0x26, 0x81));
	clear_log();
	bus_busy = 1;
	hdmi_audio_codec_ready(0);
	assert(hdmi_audio_rearm_step() && !sends && video_irq_enabled);
	bus_busy = 0;
	set_mode();
	ASSERT_LOG(ready_change);
}

int main(void)
{
	test_default_output_unchanged();
	test_video_first_and_recovery();
	test_irq_held_off();
	test_codec_first();
	test_failed_sends();
	test_incremental_rearm();
	puts("hdmi audio: PASS");
	return 0;
}
