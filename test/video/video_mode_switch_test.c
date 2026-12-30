/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Run the production mode transaction against simulated MMIO/I2C peripherals.
 * A same-timing RTG/native switch must not remove the monitor's signal; real
 * timing changes and a lost PLL lock must still take the retraining path.
 * The staged custom-modeline transaction (zz_custom_mode.h) is exercised
 * end to end: rejection paths leave the hardware untouched, a failed PLL
 * lock replays the previous output, and retries succeed.
 */
#include <assert.h>
#include <math.h>
#include <string.h>
#include "xparameters.h"
#include "xil_printf.h"
#include "xiicps.h"
#include "../../ZZ9000_proto.sdk/ZZ9000OS/src/video.c"

static unsigned clock_reloads, tmds_interruptions;
static unsigned delay_us;
static uint32_t clock_locked = 1, clock_load;
static uint32_t clock_mul_div, clock_div2;
static unsigned clock_fail_locks;
static uint8_t transmitter[256], i2c_register;
/* Ordered writes of the transmitter's output, power and audio mute state. */
static uint16_t output_events[16];
static unsigned output_event_count;
static uint32_t formatter_data, formatter_ops[32];
static unsigned gamma_writes;
static uint32_t gamma_words[GAMMA_LUT_ENTRIES];
static unsigned videocap_address_writes;
static uint32_t videocap_address_write;
static XAxiVdma_DmaSetup dma_setup;
static unsigned dma_configs, dma_starts;
static uint32_t video_irq_enabled = 1;
static unsigned inject_native_irq, deferred_native_irqs;
static uint32_t videocap_zstate;
static uint32_t reg7_value;
static unsigned colormode_writes;
static uint32_t videocap_live_geometry_reg;
static uint32_t zorro_ram_write_data;
static int mailbox_begin_result, mailbox_end_calls, mailbox_end_latched;
static uint32_t mailbox_scanout;

static uint32_t videocap_live_geometry(uint16_t words, uint16_t rows)
{
	return MNTZORRO_REG2_LIVE_GEOMETRY_MAGIC |
		(((uint32_t)words & MNTZORRO_REG2_LIVE_GEOMETRY_WORDS_MASK) <<
		 MNTZORRO_REG2_LIVE_GEOMETRY_WORDS_SHIFT) |
		((uint32_t)rows & MNTZORRO_REG2_LIVE_GEOMETRY_ROWS_MASK);
}
static int dma_cfg_initialize_status;
static int dma_config_status;
static int dma_address_status;
static int dma_start_status;
static uint32_t capture_framebuffer[6 * 1280 * 1024];
int interrupt_enabled_vblank;
static struct zz_config test_config = {
	.videocap_output_profile = ZZ_VIDEOCAP_OUTPUT_FULL_60,
};
const struct zz_config *zz_config_get(void)
{
	return &test_config;
}

uint32_t surface_allocator_alloc(uint32_t size)
{
	assert(size == VIDEO_VIDEOCAP_BACKING_RESERVATION_SIZE);
	return FRAMEBUFFER_ADDRESS;
}

int surface_allocator_free(uint32_t address)
{
	assert(address == FRAMEBUFFER_ADDRESS);
	return 0;
}
void Xil_L1DCacheFlush(void) {}
static unsigned l2_flushes;
void Xil_L2CacheFlush(void) { ++l2_flushes; }
uint32_t overlay_present_bufpos(struct ZZ_VIDEO_STATE *state)
{
	return (uint32_t)state->framebuffer + state->framebuffer_pan_offset;
}
int overlay_scanout_active(void) { return 0; }
void overlay_scanout_released(void) {}
void overlay_vblank_rearm(void) {}
void overlay_vblank_cache_flushed(void) {}
void native_present_reset(void) {}
int native_present_blank_begin(uint32_t normal_scanout, uint32_t *scanout)
{
	(void)normal_scanout;
	(void)scanout;
	return 0;
}
void native_present_blank_end(int ours) { (void)ours; }
void native_present_scanning(uint32_t address) { (void)address; }
int zzapp_services_display_mailbox_begin(uint32_t normal_scanout,
					 uint32_t *scanout)
{
	(void)normal_scanout;
	if (mailbox_begin_result)
		*scanout = mailbox_scanout;
	return mailbox_begin_result;
}
void zzapp_services_display_mailbox_end(int latched)
{
	++mailbox_end_calls;
	mailbox_end_latched = latched;
}
void zzapp_services_display_vblank(uint32_t scanout_address)
{
	(void)scanout_address;
}
void amiga_interrupt_set(uint32_t bit) { (void)bit; }
static XTime global_timer;
void XTime_GetTime(XTime *time) { *time = global_timer; }

void test_xil_out32(uintptr_t address, uint32_t value)
{
	if (address == XPAR_CLK_WIZ_0_BASEADDR + CLK_WIZ_RECONFIG_OFFSET) {
		++clock_reloads;
		if (clock_fail_locks > 0) {
			--clock_fail_locks;
			clock_locked = 0;
			clock_load = CLK_WIZ_RECONFIG_LOAD;
		} else {
			clock_locked = 1;
			clock_load = 0;
		}
	} else if (address == XPAR_CLK_WIZ_0_BASEADDR + 0x200) {
		clock_mul_div = value;
	} else if (address == XPAR_CLK_WIZ_0_BASEADDR + 0x208) {
		clock_div2 = value;
	} else if (address == MNTZ_BASE_ADDR + MNTZORRO_REG3) {
		formatter_data = value;
	} else if (address == MNTZ_BASE_ADDR + MNTZORRO_REG2 &&
	           (value & 0x80000000U)) {
		uint16_t op = (uint16_t)value;

		if (op == MNTVF_OP_GAMMA) {
			++gamma_writes;
			gamma_words[formatter_data & 0xffU] = formatter_data;
		} else {
			formatter_ops[op & 31U] = formatter_data;
		}
		if (op == MNTVF_OP_COLORMODE)
			++colormode_writes;
		if (op == MNTVF_OP_VIDEOCAP_ADDRESS) {
			++videocap_address_writes;
			videocap_address_write = formatter_data;
		}
	}
}

uint32_t test_xil_in32(uintptr_t address)
{
	if (address == XPAR_CLK_WIZ_0_BASEADDR + CLK_WIZ_STATUS_OFFSET)
		return clock_locked;
	if (address == XPAR_CLK_WIZ_0_BASEADDR + CLK_WIZ_RECONFIG_OFFSET)
		return clock_load;
	if (address == MNTZ_BASE_ADDR + MNTZORRO_REG3)
		return videocap_zstate;
	if (address == MNTZ_BASE_ADDR + MNTZORRO_REG7)
		return reg7_value;
	if (address == MNTZ_BASE_ADDR + MNTZORRO_REG2)
		return videocap_live_geometry_reg;
	if (address == MNTZ_BASE_ADDR + MNTZORRO_REG1)
		return zorro_ram_write_data;
	return 0;
}

uint32_t smp_local_irq_save(void) { return 0; }
void smp_local_irq_restore(uint32_t state) { (void)state; }
int videocap_stats_hw_present(void) { return 1; }
uint32_t video_interrupt_pause(void)
{
	uint32_t enabled = video_irq_enabled;
	video_irq_enabled = 0;
	return enabled;
}
void video_interrupt_restore(uint32_t enabled)
{
	if (enabled)
		video_irq_enabled = 1;
}
void usleep(unsigned long useconds)
{
	delay_us += useconds;
	if (inject_native_irq && clock_load &&
	    useconds == CLK_WIZ_LOCK_POLL_US) {
		inject_native_irq = 0;
		if (video_irq_enabled)
			init_videocap_video_mode(0, 1,
				ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60, 0);
		else
			++deferred_native_irqs;
	}
}

u32 XClk_Wiz_CfgInitialize(XClk_Wiz *instance, XClk_Wiz_Config *config,
		UINTPTR address)
{
	(void)instance; (void)config; (void)address;
	return XST_SUCCESS;
}

XAxiVdma_Config *XAxiVdma_LookupConfig(u16 id)
{
	static XAxiVdma_Config config;
	(void)id;
	return &config;
}
int XAxiVdma_CfgInitialize(XAxiVdma *instance, XAxiVdma_Config *config,
		UINTPTR address)
{
	(void)instance; (void)config; (void)address;
	return dma_cfg_initialize_status;
}
int XAxiVdma_DmaConfig(XAxiVdma *instance, u16 direction,
		XAxiVdma_DmaSetup *config)
{
	(void)instance; (void)direction;
	++dma_configs;
	dma_setup = *config;
	return dma_config_status;
}
static UINTPTR dma_buffer_address;
int XAxiVdma_DmaSetBufferAddr(XAxiVdma *instance, u16 direction,
		UINTPTR *addresses)
{
	(void)instance; (void)direction;
	dma_buffer_address = addresses[0];
	return dma_address_status;
}
int XAxiVdma_DmaStart(XAxiVdma *instance, u16 direction)
{
	(void)instance; (void)direction;
	++dma_starts;
	return dma_start_status;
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
/* hdmi.c computes its I2C dividers for the fastest CPU_1x clock of the
 * cpu_overclock plan. No overclock here: the BSP rate. */
uint32_t cpu_clock_apb_hz(uint32_t boot_hz) { return boot_hz; }
s32 XIicPs_BusIsBusy(XIicPs *instance) { (void)instance; return 0; }
s32 XIicPs_SelfTest(XIicPs *instance) { (void)instance; return XST_SUCCESS; }
s32 XIicPs_SetSClk(XIicPs *instance, u32 rate)
{
	(void)instance; (void)rate;
	return XST_SUCCESS;
}
s32 XIicPs_MasterSendPolled(XIicPs *instance, u8 *data, s32 count, u16 address)
{
	(void)instance; (void)address;
	i2c_register = data[0];
	for (s32 i = 1; i < count; ++i)
		transmitter[(uint8_t)(i2c_register + i - 1)] = data[i];
	if (count == 2) {
		if (i2c_register == 0x1a && (data[1] & 0x10))
			++tmds_interruptions;
		if ((i2c_register == 0x1a || i2c_register == 0x1e ||
		     i2c_register == 0x26) && output_event_count < 16U)
			output_events[output_event_count++] =
				(uint16_t)(i2c_register << 8 | data[1]);
	}
	return XST_SUCCESS;
}
s32 XIicPs_MasterRecvPolled(XIicPs *instance, u8 *data, s32 count, u16 address)
{
	(void)instance; (void)count; (void)address;
	data[0] = transmitter[i2c_register];
	return XST_SUCCESS;
}

/* Stage a valid 960x720 modeline (issue97 target) through the word
 * protocol: 53 MHz pixel clock from PLL 53/4/25 (VCO 1325 MHz), ~60 Hz.
 * One field id can be skipped to build an incomplete request. */
static void stage_custom_960(uint16_t hstart, uint16_t skip)
{
	static const struct { uint16_t param, value; } fields[] = {
		{ ZZ_CUSTOM_HRES, 960 },     { ZZ_CUSTOM_VRES, 720 },
		{ ZZ_CUSTOM_HSTART, 0 },     { ZZ_CUSTOM_HEND, 1040 },
		{ ZZ_CUSTOM_HTOTAL, 1188 },  { ZZ_CUSTOM_VSTART, 729 },
		{ ZZ_CUSTOM_VEND, 733 },     { ZZ_CUSTOM_VTOTAL, 746 },
		{ ZZ_CUSTOM_POLARITY, 0 },   { ZZ_CUSTOM_MUL, 53 },
		{ ZZ_CUSTOM_DIV, 4 },        { ZZ_CUSTOM_DIV2, 25 },
	};

	video_custom_select(ZZ_CUSTOM_MODE_SLOT);
	for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		if (fields[i].param == skip)
			continue;
		video_custom_set_param(fields[i].param);
		video_custom_set_value(
			fields[i].param == ZZ_CUSTOM_HSTART ? hstart :
			fields[i].value);
	}
}

static uint16_t commit_custom(uint32_t color)
{
	return video_custom_commit(
		ZZ_CUSTOM_MODE_SLOT | (uint16_t)(color << 8));
}

static void clear_measurements(void)
{
	clock_reloads = tmds_interruptions = delay_us = dma_configs = dma_starts = 0;
	dma_cfg_initialize_status = dma_config_status = dma_address_status =
		dma_start_status = XST_SUCCESS;
}
static void geometry_native_vblank(void)
{
	for (unsigned i = 0; i < VIDEO_VIDEOCAP_MODE_STABLE_VBLANKS; ++i)
		isr_video(NULL);
}

static void assert_geometry_pending(uint16_t request_serial)
{
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_STATUS, NULL) &
		ZZ_VCAP_GEOMETRY_STATUS_PENDING);
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_REQUEST_SERIAL, NULL) ==
		request_serial);
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_SERIAL, NULL) !=
		request_serial);
}

/* REG_ZZ_SCANOUT_FORMAT: the override reaches the formatter only with the
 * bitstream capability, an RTG screen and a 565 mode; every mode set and
 * an Amiga reset take it away again. */
static void test_scanout_format(void)
{
	static const int other_colors[] = {
		MNTVA_COLOR_8BIT, MNTVA_COLOR_15BIT, MNTVA_COLOR_32BIT,
	};
	unsigned writes;
	uint16_t present;

	/* ABI pins: drivers hard-code these values. */
	assert(REG_ZZ_SCANOUT_FORMAT == 0x66);
	assert(ZZ_CONFIG_KEY_SCANOUT_FORMAT == 39);
	assert(MNTZORRO_CAP_SCANOUT_FORMAT == 0x20000000UL);
	assert(MNTVF_CMODE_4444 == 4);
	assert(ZZ_SCANOUT_FORMAT_NATIVE == 0 && ZZ_SCANOUT_FORMAT_RGB4444_BE == 1);
	assert(ZZ_SCANOUT_FORMATS_RGB4444_BE == 1);

	vs.framebuffer = capture_framebuffer;
	assert(video_videocap_backing_reserve());
	assert(video_videocap_backing_arm());
	videocap_zstate = 1U << 21;
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_16BIT565);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_16BIT565);

	/* Bitstream without the capability bit (every older image, and the
	 * legacy-bitstream fallback build): the key reads absent and the
	 * write changes nothing, not even a redundant formatter write. */
	reg7_value = MNTZORRO_CAP_GAMMA_LUT;
	present = 0xffffU;
	assert(video_scanout_format_query(&present) == 0 && present == 0);
	writes = colormode_writes;
	assert(!video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
	assert(!video_set_scanout_format(ZZ_SCANOUT_FORMAT_NATIVE));
	assert(colormode_writes == writes);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_16BIT565);

	/* With the capability the key reports the supported-format mask. */
	reg7_value = MNTZORRO_CAP_GAMMA_LUT | MNTZORRO_CAP_SCANOUT_FORMAT;
	present = 0;
	assert(video_scanout_format_query(&present) ==
	       ZZ_SCANOUT_FORMATS_RGB4444_BE && present == 1);

	/* A 565 RTG screen takes the override; the firmware's own record of the
	 * colour format stays 565 for the blitter and everything else. */
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVF_CMODE_4444);
	assert(vs.colormode == MNTVA_COLOR_16BIT565);
	assert(video_geom_diag.colormode == MNTVA_COLOR_16BIT565);

	/* Unknown values are ignored and leave the override as it was. */
	writes = colormode_writes;
	assert(!video_set_scanout_format(2));
	assert(!video_set_scanout_format(0x8000U));
	assert(!video_set_scanout_format(0xffffU));
	assert(colormode_writes == writes);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVF_CMODE_4444);

	/* Value 0 goes back to the mode's own format, once. */
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_NATIVE));
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_16BIT565);
	writes = colormode_writes;
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_NATIVE));
	assert(colormode_writes == writes);

	/* A mode set clears it: the formatter gets the new mode's own colour
	 * mode, and a later value 0 has nothing left to undo. */
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_16BIT565);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_16BIT565);
	writes = colormode_writes;
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_NATIVE));
	assert(colormode_writes == writes);
	/* A custom-modeline commit is a mode set too. */
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
	stage_custom_960(1024, UINT16_MAX);
	assert(commit_custom(MNTVA_COLOR_16BIT565) == ZZ_CUSTOM_STATUS_OK);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_16BIT565);
	writes = colormode_writes;
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_NATIVE));
	assert(colormode_writes == writes);

	/* A mode that is not 16-bit 565 refuses it. */
	for (unsigned i = 0; i < sizeof(other_colors) / sizeof(other_colors[0]);
	     i++) {
		video_mode_init(ZZVMODE_1280x720, 0, other_colors[i]);
		writes = colormode_writes;
		assert(!video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
		assert(colormode_writes == writes);
		assert(formatter_ops[MNTVF_OP_COLORMODE] == (uint32_t)other_colors[i]);
	}

	/* So does a screen that native capture owns. */
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_16BIT565);
	videocap_zstate = (1U << 21) | MNTZORRO_STATUS_VCAP_ENABLED;
	writes = colormode_writes;
	assert(!video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
	assert(colormode_writes == writes);
	videocap_zstate = 1U << 21;

	/* An Amiga reset clears it. */
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVF_CMODE_4444);
	video_reset();
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_16BIT565);
	writes = colormode_writes;
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_NATIVE));
	assert(colormode_writes == writes);

	/* Native capture takes the output with its own mode set and so drops
	 * the override. RTG getting the output back does not reprogram the
	 * colour mode and the override is not restored, so the formatter and
	 * the firmware's record agree; a new RTG mode set allows it again. */
	vs.framebuffer = capture_framebuffer;
	assert(video_videocap_backing_reserve());
	assert(video_videocap_backing_arm());
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_16BIT565);
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVF_CMODE_4444);
	videocap_zstate = (1U << 21) | MNTZORRO_STATUS_VCAP_ENABLED;
	geometry_native_vblank();
	assert(vs.colormode == MNTVA_COLOR_32BIT);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_32BIT);
	videocap_zstate = 1U << 21;
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_32BIT);
	writes = colormode_writes;
	assert(!video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_NATIVE));
	assert(colormode_writes == writes);
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_16BIT565);
	assert(video_set_scanout_format(ZZ_SCANOUT_FORMAT_RGB4444_BE));
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVF_CMODE_4444);

	/* Leave the bitstream without the capability for the next tests. */
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_16BIT565);
	reg7_value = 0;
}

/* The output gamma an Amiga reset restores. The curve is read back from the
 * formatter writes, so a reset that skips the LUT load, loads the wrong
 * curve or touches a bitstream without the LUT stage shows. */
static int gamma_lut_loaded(uint16_t hundredths)
{
	uint8_t lut[GAMMA_LUT_ENTRIES];

	if (!gamma_table_build(lut, hundredths) ||
	    gamma_writes != GAMMA_LUT_ENTRIES)
		return 0;
	for (uint32_t i = 0; i < GAMMA_LUT_ENTRIES; i++) {
		uint32_t v = lut[i];

		if (gamma_words[i] != ((v << 24) | (v << 16) | (v << 8) | i))
			return 0;
	}
	return 1;
}

static void gamma_capture_clear(void)
{
	gamma_writes = 0;
	memset(gamma_words, 0xff, sizeof(gamma_words));
}

static void test_gamma_boot(void)
{
	uint16_t present;

	/* ABI pins: drivers hard-code these values. */
	assert(REG_ZZ_GAMMA == 0x64);
	assert(ZZ_CONFIG_KEY_GAMMA == 35);
	assert(ZZ_CONFIG_KEY_GAMMA_BOOT == 40);

	/* Bitstream without the LUT stage: nothing is applied, the boot gamma
	 * stays identity (a failed CFG apply must not record 1.80), both keys
	 * read absent, and a reset writes nothing. */
	reg7_value = 0;
	gamma_capture_clear();
	assert(!video_set_gamma(200));
	assert(!video_set_gamma_boot(180));
	present = 0xffffU;
	assert(video_gamma_boot_query(&present) == 0 && present == 0);
	present = 0xffffU;
	assert(video_gamma_query(&present) == 0 && present == 0);
	video_reset();
	assert(gamma_writes == 0);

	/* LUT stage, no CFG gamma: the boot gamma is identity. A runtime change
	 * survives until the Amiga reset, which puts the identity curve back. */
	reg7_value = MNTZORRO_CAP_GAMMA_LUT;
	present = 0;
	assert(video_gamma_boot_query(&present) == 100 && present == 1);
	gamma_capture_clear();
	video_reset();
	assert(gamma_writes == 0);
	assert(video_set_gamma(200));
	assert(gamma_lut_loaded(200));
	assert(video_gamma_query(NULL) == 200);
	assert(video_gamma_boot_query(NULL) == 100);
	gamma_capture_clear();
	video_reset();
	assert(gamma_lut_loaded(100));
	assert(video_gamma_query(NULL) == 100);
	assert(video_gamma_boot_query(NULL) == 100);

	/* CFG gamma 1.80: it is applied at boot and is what a reset restores,
	 * whatever the runtime value was, 0 (identity) included. */
	gamma_capture_clear();
	assert(video_set_gamma_boot(180));
	assert(gamma_lut_loaded(180));
	assert(video_gamma_query(NULL) == 180);
	assert(video_gamma_boot_query(NULL) == 180);
	gamma_capture_clear();
	video_reset();
	assert(gamma_writes == 0);
	assert(video_set_gamma(250));
	assert(video_gamma_query(NULL) == 250);
	gamma_capture_clear();
	video_reset();
	assert(gamma_lut_loaded(180));
	assert(video_gamma_query(NULL) == 180);
	assert(video_gamma_boot_query(NULL) == 180);
	assert(video_set_gamma(0));
	assert(video_gamma_query(NULL) == 100);
	gamma_capture_clear();
	video_reset();
	assert(gamma_lut_loaded(180));

	/* A rejected value neither changes the LUT nor the boot gamma. */
	gamma_capture_clear();
	assert(!video_set_gamma_boot(GAMMA_HUNDREDTHS_MAX + 1));
	assert(gamma_writes == 0);
	assert(video_gamma_boot_query(NULL) == 180);

	/* Back to identity for the tests that follow. */
	assert(video_set_gamma_boot(100));
	reg7_value = 0;
}

static void test_rtg_handoff_and_sprite_requests(void)
{
	const uint32_t vblank = 1U << 21;
	const uint32_t offscreen_xy = (2000U << 16) | 2000U;
	const uint32_t host_pan = 0x00800000U;
	const uint32_t host_width = 832U;
	const uint32_t page_size = host_width * 600U;
	uint8_t *page = (uint8_t *)capture_framebuffer + host_pan;

	/* Model SetSwitch(TRUE) immediately followed by SetGC, before an
	 * IRQ has seen the capture-off bit. Do not send another pan. */
	vs.host_pan_offset = host_pan;
	vs.host_pan_width = host_width;
	memset(page, 0x6c, page_size);
	videocap_zstate = vblank | (1U << 23);
	geometry_native_vblank();
	assert(vs.videocap_enabled_old && vs.framebuffer_pan_offset != host_pan);
	assert(formatter_ops[MNTVF_OP_SPRITE_XY] == offscreen_xy);
	videocap_zstate = vblank;
	video_mode_init(ZZVMODE_800x600, 0, MNTVA_COLOR_8BIT);
	assert(dma_buffer_address ==
	       (UINTPTR)((uint32_t)(uintptr_t)vs.framebuffer + host_pan));
	assert(dma_setup.HoriSizeInput == 800U && dma_setup.Stride == host_width &&
	       dma_setup.VertSizeInput == 600U);
	/* Window copies must see the panned RTG surface, including the
	 * stride gaps but not padding after the last visible pixel. */
	uint32_t address, bytes, other;
	video_get_scanout_span(&address, &bytes, &other);
	assert(address == dma_buffer_address && bytes == 599U * host_width + 800U);
	assert(other == 0U);

	/* Enable and position can arrive before the same sprite service IRQ. */
	vs.sprite_x_offset = 0;
	vs.sprite_y_offset = 0;
	hw_sprite_show(1);
	vs.sprite_x_base = 42;
	vs.sprite_y_base = 24;
	update_hw_sprite_pos();
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_SPRITE_XY] == ((25U << 16) | 45U));

	/* The latest visibility request wins in either order. Hiding must
	 * not discard a position, or later showing again needs a new move. */
	hw_sprite_show(1);
	hw_sprite_show(0);
	vs.sprite_x_base = 50;
	vs.sprite_y_base = 30;
	update_hw_sprite_pos();
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_SPRITE_XY] == offscreen_xy);
	vs.sprite_x_base = 60;
	vs.sprite_y_base = 35;
	update_hw_sprite_pos();
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_SPRITE_XY] == offscreen_xy);

	hw_sprite_show(0);
	hw_sprite_show(1);
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_SPRITE_XY] == ((36U << 16) | 63U));
	for (uint32_t i = 0; i < page_size; ++i)
		assert(page[i] == 0x6cU);
}

/* REG_ZZ_AAR_SCANOUT_BLANK times the next blank from the RTG vblank
 * interrupt of the mode the driver set. That interrupt comes after the
 * front porch and the visible part of the vsync line; the split-line
 * interrupt, inside the picture, does not move the blank. */
static void test_scanout_blank(void)
{
	const struct zz_video_mode *m = &preset_video_modes[ZZVMODE_800x600];
	const double frame_us = (double)m->hmax * m->vmax * 1e6 / m->phz;
	const double delay_us = ((double)(m->vstart - m->vres) * m->hmax +
				 m->hres) * 1e6 / m->phz;
	const XTime irq = 1000ULL * COUNTS_PER_SECOND;
	const struct zz_video_mode *s = &preset_video_modes[ZZVMODE_640x480];
	const double short_frame_us = (double)s->hmax * s->vmax * 1e6 / s->phz;
	const double short_delay_us = ((double)(s->vstart - s->vres) * s->hmax +
				       s->hres) * 1e6 / s->phz;

	vs.split_request_pos = 0;
	global_timer = irq;
	video_mode_init(ZZVMODE_800x600, 0, MNTVA_COLOR_8BIT);
	assert(video_scanout_blank_in_us(0) == ZZ_AAR_SCANOUT_BLANK_UNKNOWN);
	assert(video_scanout_blank_in_us(1U << 21) == 0);

	videocap_zstate = 1U << 21;
	isr_video(NULL);
	global_timer = irq + COUNTS_PER_SECOND / 1000U;
	assert(fabs(video_scanout_blank_in_us(0) -
		    (frame_us - delay_us - 1000.0)) <= 1.0);
	assert(video_scanout_blank_in_us(1U << 21) == 0);
	assert(video_scanout_blank_in_us(1U << 23) ==
	       ZZ_AAR_SCANOUT_BLANK_UNKNOWN);

	/* The next vblank programs a split line; its interrupt comes 10 ms
	 * into the following frame and takes the line out again. */
	vs.split_request_pos = 300;
	global_timer = irq + (XTime)(frame_us * COUNTS_PER_SECOND / 1e6);
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 300U);
	vs.split_request_pos = 0;
	videocap_zstate = 0;
	global_timer += COUNTS_PER_SECOND / 100U;
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 0);
	assert(fabs(video_scanout_blank_in_us(0) -
		    (frame_us - delay_us - 10000.0)) <= 1.0);
	videocap_zstate = 1U << 21;

	/* A new mode has a new phase: unknown until its first blank. A split
	 * line set in the taller mode is below the new picture: its interrupt
	 * comes inside the blank and reads as vblank, so the value stays
	 * unknown until the frame work takes the line out. */
	vs.split_request_pos = 590;
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 590U);
	video_mode_init(ZZVMODE_640x480, 0, MNTVA_COLOR_8BIT);
	assert(video_scanout_blank_in_us(0) == ZZ_AAR_SCANOUT_BLANK_UNKNOWN);
	global_timer += COUNTS_PER_SECOND;
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 0 && vs.split_pos == 0);
	global_timer += COUNTS_PER_SECOND / 1000U;
	assert(video_scanout_blank_in_us(0) == ZZ_AAR_SCANOUT_BLANK_UNKNOWN);
	global_timer += COUNTS_PER_SECOND / 100U;
	isr_video(NULL);
	global_timer += COUNTS_PER_SECOND / 1000U;
	assert(fabs(video_scanout_blank_in_us(0) -
		    (short_frame_us - short_delay_us - 1000.0)) <= 1.0);
	vs.split_request_pos = 0;
}

/* One output frame as the video interrupt sees it: the split-line
 * interrupt arrives only when the programmed line is inside the picture. */
static void split_test_frame(uint32_t picture_lines)
{
	uint32_t line = formatter_ops[MNTVF_OP_REPORT_LINE];

	if (line != 0 && line < picture_lines) {
		videocap_zstate = 0;
		isr_video(NULL);
	}
	videocap_zstate = 1U << 21;
	isr_video(NULL);
}

/* A screen pulled down sets a split line. The per-frame work (cache flush,
 * pointer, split position) moves to the split-line interrupt and has to
 * keep running when a mode set leaves that line outside the picture. */
static void test_split_line_frame_work(void)
{
	const uint32_t offscreen_xy = (2000U << 16) | 2000U;

	video_mode_init(ZZVMODE_800x600, 0, MNTVA_COLOR_8BIT);
	vs.split_request_pos = 0;
	split_test_frame(600);
	assert(vs.split_pos == 0);

	/* The split line takes the work, once per frame. */
	vs.bgbuf_offset = 0x00400000U;
	vs.split_request_pos = 590;
	split_test_frame(600);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 590U);
	l2_flushes = 0;
	split_test_frame(600);
	split_test_frame(600);
	assert(l2_flushes == 2);

	uint32_t address, bytes, other;
	uint32_t front = dma_buffer_address;
	uint32_t back = (uint32_t)(uintptr_t)vs.framebuffer + vs.bgbuf_offset;
	video_get_scanout_span(&address, &bytes, &other);
	assert(address == front && other == back && front != back);
	videocap_zstate = 0;
	isr_video(NULL);
	video_get_scanout_span(&address, &bytes, &other);
	assert(address == back && other == front);
	videocap_zstate = 1U << 21;
	isr_video(NULL);

	/* A lower mode has no line 590. The next vblank still flushes,
	 * serves the pointer and takes the line out of the formatter. */
	video_mode_init(ZZVMODE_640x480, 0, MNTVA_COLOR_8BIT);
	vs.sprite_x_offset = 0;
	vs.sprite_y_offset = 0;
	hw_sprite_show(1);
	vs.sprite_x_base = 42;
	vs.sprite_y_base = 24;
	update_hw_sprite_pos();
	l2_flushes = 0;
	split_test_frame(480);
	assert(l2_flushes == 1);
	assert(formatter_ops[MNTVF_OP_SPRITE_XY] == ((25U << 16) | 45U));
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 0 && vs.split_pos == 0);
	split_test_frame(480);
	assert(l2_flushes == 2);

	/* The driver's request survives and applies again where it fits. */
	video_mode_init(ZZVMODE_800x600, 0, MNTVA_COLOR_8BIT);
	split_test_frame(600);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 590U);

	/* The line follows the vertical scale of the mode. */
	vs.split_request_pos = 100;
	split_test_frame(600);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 100U);
	video_mode_init(ZZVMODE_800x600, 2, MNTVA_COLOR_8BIT);
	split_test_frame(600);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 200U);
	video_mode_init(ZZVMODE_800x600, 0, MNTVA_COLOR_8BIT);
	split_test_frame(600);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 100U);

	/* A request made while native video is shown must not be scaled by
	 * the capture mode: 300 lines times two is the last line of this
	 * mode, where the interrupt would read as vblank from then on. */
	vs.split_request_pos = 0;
	split_test_frame(600);
	videocap_zstate = (1U << 21) | (1U << 23);
	geometry_native_vblank();
	assert(vs.videocap_enabled_old &&
	       video_vertical_scale_factor((uint32_t)vs.scalemode) > 1U);
	vs.split_request_pos = 300;
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 0);
	videocap_zstate = 1U << 21;
	video_mode_init(ZZVMODE_800x600, 0, MNTVA_COLOR_8BIT);
	split_test_frame(600);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 300U);
	l2_flushes = 0;
	split_test_frame(600);
	assert(l2_flushes == 1);

	/* An Amiga reset drops the split and hides the pointer on the next
	 * interrupt, whichever of the two it is. The Zorro FSM reports
	 * capture enabled while it holds reset. */
	vs.split_request_pos = 590;
	split_test_frame(600);
	video_mode_init(ZZVMODE_640x480, 0, MNTVA_COLOR_8BIT);
	video_reset();
	videocap_zstate = (1U << 21) | (1U << 23);
	isr_video(NULL);
	assert(formatter_ops[MNTVF_OP_SPRITE_XY] == offscreen_xy);
	assert(formatter_ops[MNTVF_OP_REPORT_LINE] == 0 && vs.split_pos == 0);
	videocap_zstate = 1U << 21;
}

#define ASSERT_OUTPUT_EVENTS(...) do { \
	static const uint16_t expected[] = { __VA_ARGS__ }; \
	assert(output_event_count == sizeof(expected) / sizeof(expected[0])); \
	assert(memcmp(output_events, expected, sizeof(expected)) == 0); \
	output_event_count = 0; \
} while (0)

/* A custom mode that fails before any mode was ever programmed has nothing
 * to restore: TMDS stays down and nothing unmutes. Runs first, while the
 * output has no previous mode. */
static void test_hdmi_audio_without_previous_mode(void)
{
	hdmi_audio_configure(1);
	hdmi_audio_codec_ready(1);
	stage_custom_960(1024, UINT16_MAX);
	clock_fail_locks = 1;
	assert(commit_custom(MNTVA_COLOR_32BIT) ==
	       ZZ_CUSTOM_STATUS_CLOCK_FAILED);
	/* 0x1e00 is the one-time transmitter setup. */
	ASSERT_OUTPUT_EVENTS(0x1e00, 0x1a11, 0x2691);
	assert(transmitter[0x1a] & 0x10);

	hdmi_audio_codec_ready(0);
	hdmi_audio_codec_ready(1);
	assert(output_event_count == 0);
	hdmi_audio_codec_ready(0);
	hdmi_audio_configure(0);
	output_event_count = 0;
	memset(&custom_txn, 0, sizeof(custom_txn));
	clock_locked = 1;
	clock_load = 0;
}

/* HDMI audio follows the video transaction: a retrain reloads it, an
 * unchanged signal leaves it playing and a failed custom mode restores it
 * with the previous output. */
static void test_hdmi_audio_transaction(void)
{
	hdmi_audio_configure(1);
	hdmi_audio_codec_ready(1);
	video_mode_init(ZZVMODE_800x600, 0, MNTVA_COLOR_8BIT);
	output_event_count = 0;
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_16BIT565);
	ASSERT_OUTPUT_EVENTS(0x1a11, 0x2691, 0x1e00, 0x1a01, 0x2681);
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_32BIT);
	assert(output_event_count == 0);

	stage_custom_960(1024, UINT16_MAX);
	clock_fail_locks = 1;
	assert(commit_custom(MNTVA_COLOR_32BIT) ==
	       ZZ_CUSTOM_STATUS_CLOCK_FAILED);
	ASSERT_OUTPUT_EVENTS(0x1a11, 0x2691, 0x1a11, 0x2691,
			     0x1e00, 0x1a01, 0x2681);
	assert(transmitter[0x04] ==
	       (uint8_t)preset_video_modes[ZZVMODE_1280x720].hmax);

	hdmi_audio_codec_ready(0);
	hdmi_audio_configure(0);
}

int main(void)
{
	test_hdmi_audio_without_previous_mode();

	/* The persisted boot override follows the viewport bit: a legacy
	 * bitstream keeps the automatic window. */
	test_config.videocap_width = 640;
	test_config.videocap_height = 240;
	test_config.videocap_width_present = 1;
	test_config.videocap_height_present = 1;
	video_init();
	assert(vs.videocap_width_override == 0 &&
	       vs.videocap_height_override == 0);
	assert(vs.videocap_geometry_requested_width == 0 &&
	       vs.videocap_geometry_requested_height == 0);
	videocap_zstate = MNTZORRO_STATUS_VCAP_VIEWPORT;
	video_init();
	assert(vs.videocap_width_override == 640 &&
	       vs.videocap_height_override == 240);
	assert(vs.videocap_geometry_requested_width == 640 &&
	       vs.videocap_geometry_requested_height == 240);
	assert(vs.videocap_geometry_request_serial == 1);
	/* Leave the automatic window and the empty config for the rest. */
	test_config.videocap_width_present = 0;
	test_config.videocap_height_present = 0;
	videocap_zstate = 0;
	video_init();
	/* The geometry section below counts setter calls from a boot that
	 * never carried an override. */
	vs.videocap_geometry_request_serial = 0;

	/* An idle VDMA must stay idle before a host mode exists. */
	clear_measurements();
	videocap_zstate = 1U << 21;
	isr_video(NULL);
	assert(dma_configs == 0 && dma_starts == 0);
	videocap_zstate = 0;

	/* Native capture must initialize the output without first loading the
	 * RTG driver. The backing is armed after the Zorro reset releases,
	 * then stable capture vblanks select the default native mode. */
	clear_measurements();
	vs.framebuffer = capture_framebuffer;
	assert(video_videocap_backing_reserve());
	assert(video_videocap_backing_arm());
	videocap_zstate = (1U << 21) | (1U << 23);
	geometry_native_vblank();
	assert(formatter_ops[MNTVF_OP_DIMENSIONS & 31U] == (600U << 16 | 800U));
	assert(vs.vmode_hsize != 0U && vs.vmode_vdma_rows != 0U &&
	       vs.vmode_hdiv != 0U);
	assert(dma_configs == 1 && dma_starts == 1);

	/* Reset leaves the VDMA scanning its current capture backing until the
	 * rearmed capture path reaches stable timing. Clear that old scanout,
	 * but never clear a reserved backing while RTG owns scanout. */
	UINTPTR capture_scanout = dma_buffer_address;
	uint32_t capture_scanout_word;
	assert(vs.framebuffer_pan_offset ==
		vs.videocap_backing_address -
		VIDEO_VIDEOCAP_PAL_800X600_SCANOUT_DELTA - FRAMEBUFFER_ADDRESS);
	assert(capture_scanout == (UINTPTR)((uint32_t)(uintptr_t)capture_framebuffer +
		vs.framebuffer_pan_offset));
	capture_scanout_word = vs.framebuffer_pan_offset /
		sizeof(capture_framebuffer[0]);
	capture_framebuffer[capture_scanout_word] = 0xa5a5a5a5U;
	formatter_ops[MNTVF_OP_DPMS] = 0x5aU;
	video_reset();
	assert(capture_framebuffer[capture_scanout_word] == 0U);
	assert(dma_buffer_address == capture_scanout);
	assert(formatter_ops[MNTVF_OP_DPMS] == 0x5aU);
	/* While the Zorro FSM holds reset it reports capture enabled, but the
	 * backing is not armed yet. Those vblanks must leave the VDMA on the
	 * cleared capture origin instead of falling back to the RTG scanout
	 * at the framebuffer base, and so must the first vblank after the
	 * backing is armed again, before detection is stable. */
	clear_measurements();
	videocap_zstate = (1U << 21) | (1U << 23);
	isr_video(NULL);
	isr_video(NULL);
	assert(dma_configs == 0 && dma_starts == 0);
	assert(dma_buffer_address == capture_scanout);
	assert(video_videocap_backing_reserve());
	assert(video_videocap_backing_arm());
	isr_video(NULL);
	assert(dma_configs == 0 && dma_starts == 0);
	assert(dma_buffer_address == capture_scanout);
	videocap_zstate = 0;
	/* A reset taken while RTG owns the output blanks the frame the VDMA
	 * keeps scanning, exactly that frame, and never the reserved capture
	 * backing. */
	assert(video_videocap_backing_reserve());
	capture_scanout_word = (vs.videocap_backing_address -
		VIDEO_VIDEOCAP_PAL_800X600_SCANOUT_DELTA - FRAMEBUFFER_ADDRESS) /
		sizeof(capture_framebuffer[0]);
	capture_framebuffer[capture_scanout_word] = 0xa5a5a5a5U;
	{
		const uint32_t rtg_offset = 0x00800000U;
		const uint32_t rtg_first = rtg_offset / sizeof(capture_framebuffer[0]);
		const uint32_t rtg_end = rtg_first + 1280U * 720U;

		vs.framebuffer_pan_width = 0;
		assert(init_vdma(1280, 720, 1,
			(uint32_t)(uintptr_t)capture_framebuffer + rtg_offset) ==
			XST_SUCCESS);
		capture_framebuffer[rtg_first] = 0xa5a5a5a5U;
		capture_framebuffer[rtg_end - 1U] = 0xa5a5a5a5U;
		capture_framebuffer[rtg_end] = 0xa5a5a5a5U;
		formatter_ops[MNTVF_OP_PALETTE] = 0x00aaaaaaU;
		formatter_ops[MNTVF_OP_PALETTE_HI] = 0x00aaaaaaU;
		vs.videocap_enabled_old = 0;
		video_reset();
		assert(capture_framebuffer[rtg_first] == 0U);
		assert(capture_framebuffer[rtg_end - 1U] == 0U);
		assert(capture_framebuffer[rtg_end] == 0xa5a5a5a5U);
		/* An 8-bit screen shows that frame as palette entry 0. */
		assert(formatter_ops[MNTVF_OP_PALETTE] == 0U);
		assert(formatter_ops[MNTVF_OP_PALETTE_HI] == 0U);
	}
	assert(capture_framebuffer[capture_scanout_word] == 0xa5a5a5a5U);

	/* A PAL/NTSC transition keeps scanning the old PAL origin while
	 * detection settles. Blank it on the first changed candidate, then
	 * leave a stable capture frame untouched. */
	vs.framebuffer = capture_framebuffer;
	assert(video_videocap_backing_reserve());
	assert(video_videocap_backing_arm());
	videocap_zstate = (1U << 21) | (1U << 23);
	geometry_native_vblank();
	capture_scanout = dma_buffer_address;
	assert(capture_scanout == (UINTPTR)((uint32_t)(uintptr_t)capture_framebuffer +
		vs.framebuffer_pan_offset));
	capture_scanout_word = vs.framebuffer_pan_offset /
		sizeof(capture_framebuffer[0]);
	capture_framebuffer[capture_scanout_word] = 0xa5a5a5a5U;
	clear_measurements();
	videocap_zstate |= 1U << 22;
	isr_video(NULL);
	assert(dma_starts == 0);
	assert(dma_buffer_address == capture_scanout);
	assert(capture_framebuffer[capture_scanout_word] == 0U);
	isr_video(NULL);
	capture_framebuffer[capture_scanout_word] = 0xa5a5a5a5U;
	clear_measurements();
	isr_video(NULL);
	assert(dma_starts == 0);
	assert(capture_framebuffer[capture_scanout_word] == 0xa5a5a5a5U);

	/* The RTG driver writes the vsync setting when it loads. The value
	 * already in effect leaves a stable picture alone; a new one restarts
	 * it. */
	assert(vs.card_feature_enabled[CARD_FEATURE_NONSTANDARD_VSYNC] == 0);
	assert(video_set_videocap_vsync(0));
	clear_measurements();
	geometry_native_vblank();
	assert(dma_starts == 0);
	assert(capture_framebuffer[capture_scanout_word] == 0xa5a5a5a5U);
	assert(video_set_videocap_vsync(1));
	geometry_native_vblank();
	assert(capture_framebuffer[capture_scanout_word] == 0U);
	assert(video_set_videocap_vsync(0));
	geometry_native_vblank();

	clear_measurements();
	videocap_zstate = 0;

	/* Cold start must initialize the physical output. */
	video_mode_init(ZZVMODE_1920x1080_60, 0, MNTVA_COLOR_16BIT565);
	assert(clock_reloads == 1 && tmds_interruptions == 1);

	/* Native has the same 1080p canvas, but a centered x4 capture layout. */
	clear_measurements();
	init_videocap_video_mode(0, 1, ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60, 0);
	printf("RTG -> native, same timing: PLL reloads=%u TMDS interruptions=%u explicit waits=%u us\n",
		clock_reloads, tmds_interruptions, delay_us);
	fflush(stdout);
	assert(clock_reloads == 0 && tmds_interruptions == 0);
	assert(vs.vmode_hsize == 1280 && vs.vmode_vsize == 1024 &&
	       vs.vmode_vdma_rows == 256);
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] == (1024U << 16 | 1280U));

	clear_measurements();
	init_videocap_video_mode(0, 1, ZZ_VIDEOCAP_OUTPUT_FULL_60,
		VIDEO_VIDEOCAP_SOURCE_SHORT |
		VIDEO_VIDEOCAP_SOURCE_DOUBLED |
		VIDEO_VIDEOCAP_ROWS_CLASS_2);
	assert(vs.vmode_hsize == 1280 && vs.vmode_vsize == 1024 &&
	       vs.vmode_hdiv == 1 && vs.vmode_vdma_rows == 512);
	assert(formatter_ops[MNTVF_OP_SCALE] ==
	       video_formatter_scale_control(3U));

	init_videocap_video_mode(0, 1, ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60, 0);
	/* A native geometry ACK follows the successful VDMA programming, not the
	 * accepted feature write. Every VDMA failure leaves the request pending;
	 * the unchanged serial mismatch retries on the next stable vblank. */
	videocap_address_writes = 0;
	videocap_address_write = 0;
	video_reset();
	vs.framebuffer = capture_framebuffer;
	/* Reset may reserve the backing but must not enable writeback while the
	 * Zorro FSM still holds reset. Arming after reset releases programs the
	 * backing exactly once and lets capture become active. */
	assert(vs.videocap_backing_address == 0U);
	assert(vs.videocap_backing_programmed == 0U);
	assert(vs.videocap_enabled_old == 0);
	assert(video_videocap_backing_reserve());
	assert(vs.videocap_backing_address != 0U);
	assert(vs.videocap_backing_programmed == 0U);
	assert(videocap_address_writes == 0U);
	assert(video_videocap_backing_arm());
	assert(videocap_address_writes == 1U);
	assert(videocap_address_write == vs.videocap_backing_address);
	assert(vs.videocap_backing_programmed == 1U);
	assert(video_videocap_backing_arm());
	assert(videocap_address_writes == 1U);
	vs.framebuffer_pan_offset = 0;
	vs.videocap_enabled_old = 1;
	vs.videocap_video_mode = ZZVMODE_800x600;
	vs.videocap_video_mode_applied = ZZVMODE_800x600;
	vs.videocap_output_profile_requested = ZZ_VIDEOCAP_OUTPUT_FULL_60;
	vs.videocap_output_profile_applied = ZZ_VIDEOCAP_OUTPUT_FULL_60;
	vs.videocap_full_width_applied = 0;
	vs.videocap_ntsc_old = vs.videocap_shres_old = 0;
	vs.videocap_source_class_old = vs.interlace_old = 0;
	vs.vmode_hsize = 800;
	vs.vmode_vsize = 600;
	videocap_detection_reset();
	videocap_zstate = (1U << 21) | (1U << 23);
	assert((video_firmware_capabilities() &
		(ZZ_FW_CAP_VIDEOCAP_GEOMETRY |
		 ZZ_FW_CAP_VIDEOCAP_GEOMETRY_ACK)) == 0U);
	assert(!video_set_videocap_geometry(640, 400));
	videocap_zstate |= MNTZORRO_STATUS_VCAP_VIEWPORT;
	assert(video_set_videocap_geometry(640, 400));
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_REQUEST_WIDTH, NULL) == 640);
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_STATUS, NULL) ==
		ZZ_VCAP_GEOMETRY_STATUS_PENDING);
	dma_cfg_initialize_status = XST_FAILURE;
	geometry_native_vblank();
	assert_geometry_pending(1);
	dma_cfg_initialize_status = XST_SUCCESS;
	geometry_native_vblank();
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_STATUS, NULL) ==
		ZZ_VCAP_GEOMETRY_STATUS_APPLIED_VALID);
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_WIDTH, NULL) == 640);
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_HEIGHT, NULL) ==
		(uint16_t)vs.vmode_vdma_rows);
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_HEIGHT, NULL) != 400);
	assert(dma_setup.HoriSizeInput == 640 * 4);
	assert(dma_setup.Stride == 800 * 4);
	assert(vs.framebuffer_pan_width == 0);
	assert(video_set_videocap_geometry(656, 416));
	dma_config_status = XST_FAILURE;
	geometry_native_vblank();
	assert_geometry_pending(2);
	dma_config_status = XST_SUCCESS;
	geometry_native_vblank();
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_SERIAL, NULL) == 2);

	assert(video_set_videocap_geometry(672, 432));
	dma_address_status = XST_FAILURE;
	geometry_native_vblank();
	assert_geometry_pending(3);
	dma_address_status = XST_SUCCESS;
	geometry_native_vblank();
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_SERIAL, NULL) == 3);

	assert(video_set_videocap_geometry(688, 448));
	dma_start_status = XST_FAILURE;
	geometry_native_vblank();
	assert_geometry_pending(4);
	dma_start_status = XST_SUCCESS;
	geometry_native_vblank();
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_SERIAL, NULL) == 4);

	/* Each axis independently accepts automatic geometry; an invalid request
	 * does not perturb the accepted pair or serial. */
	assert(video_set_videocap_geometry(0, 400));
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_REQUEST_WIDTH, NULL) == 0);
	geometry_native_vblank();
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_WIDTH, NULL) == 800);
	/* A width override larger than the active mode pitch is clamped
	 * to vs.vmode_hsize to protect VDMA stride integrity. */
	assert(video_set_videocap_geometry(1280, 400));
	geometry_native_vblank();
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_WIDTH, NULL) == 800);
	assert(dma_setup.HoriSizeInput == 800 * 4);
	assert(dma_setup.Stride == 800 * 4);

	assert(!video_set_videocap_geometry(255, 400));
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_REQUEST_SERIAL, NULL) == 6);
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_STATUS, NULL) ==
		(ZZ_VCAP_GEOMETRY_STATUS_APPLIED_VALID |
		 ZZ_VCAP_GEOMETRY_STATUS_REJECTED));
	assert((video_firmware_capabilities() &
		(ZZ_FW_CAP_VIDEOCAP_GEOMETRY |
		 ZZ_FW_CAP_VIDEOCAP_GEOMETRY_ACK |
		 ZZ_FW_CAP_VIDEOCAP_STATS)) ==
		(ZZ_FW_CAP_VIDEOCAP_GEOMETRY |
		 ZZ_FW_CAP_VIDEOCAP_GEOMETRY_ACK |
		 ZZ_FW_CAP_VIDEOCAP_STATS));
	/* An accepted request invalidates the ACK even when the 16-bit
	 * serial wraps onto the applied value. */
	vs.videocap_geometry_applied_serial = 0xffff;
	vs.videocap_geometry_request_serial = 0xffff;
	assert(video_set_videocap_geometry(640, 400));
	assert(vs.videocap_geometry_request_serial == 0);
	assert(!vs.videocap_geometry_applied_valid);
	assert(video_videocap_geometry_value(
		ZZ_CONFIG_KEY_VCAP_GEOMETRY_STATUS, NULL) &
		ZZ_VCAP_GEOMETRY_STATUS_PENDING);
	/* The viewport and VDMA must agree on the active filtered canvas,
	 * including restoring Automatic without an output-mode transition. */
	assert(video_set_videocap_geometry(640, 240));
	geometry_native_vblank();
	assert(formatter_ops[MNTVF_OP_VIEWPORT_POS] == (60U << 16 | 80U));
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] == (480U << 16 | 640U));
	assert(dma_setup.HoriSizeInput == 640 * 4 &&
	       dma_setup.Stride == 800 * 4 && dma_setup.VertSizeInput == 240);
	assert(video_set_videocap_geometry(0, 0));
	geometry_native_vblank();
	assert(formatter_ops[MNTVF_OP_VIEWPORT_POS] == 0);
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] == (600U << 16 | 800U));
	/* A geometry commit with no staged width is reported as REJECTED and
	 * leaves the accepted request, its ACK and the window alone. */
	{
		uint16_t serial = video_videocap_geometry_value(
			ZZ_CONFIG_KEY_VCAP_GEOMETRY_REQUEST_SERIAL, NULL);

		video_reject_videocap_geometry();
		assert(video_videocap_geometry_value(
			ZZ_CONFIG_KEY_VCAP_GEOMETRY_STATUS, NULL) ==
			(ZZ_VCAP_GEOMETRY_STATUS_APPLIED_VALID |
			 ZZ_VCAP_GEOMETRY_STATUS_REJECTED));
		assert(video_videocap_geometry_value(
			ZZ_CONFIG_KEY_VCAP_GEOMETRY_REQUEST_SERIAL, NULL) == serial);
		assert(video_videocap_geometry_value(
			ZZ_CONFIG_KEY_VCAP_GEOMETRY_APPLIED_SERIAL, NULL) == serial);
		assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] ==
			(600U << 16 | 800U));
	}
	/* PAL filtered 800x600 keeps its tuned origin relative to the
	 * dynamically allocated capture backing. A short-line PAL field on
	 * that same configured base is shown on 720x576 and starts at the
	 * capture row. */
	assert((vs.videocap_backing_address &
		(VIDEO_VIDEOCAP_BACKING_ALIGNMENT - 1U)) == 0U);
	assert(videocap_address_write == vs.videocap_backing_address);
	assert(vs.framebuffer_pan_offset ==
		vs.videocap_backing_address -
		VIDEO_VIDEOCAP_PAL_800X600_SCANOUT_DELTA -
		FRAMEBUFFER_ADDRESS);
	videocap_zstate |= 1U << 11;
	assert(video_set_videocap_geometry(0, 0));
	geometry_native_vblank();
	assert(vs.framebuffer_pan_offset ==
		vs.videocap_backing_address - FRAMEBUFFER_ADDRESS);
	assert(dma_setup.Stride == 720 * 4);
	videocap_zstate &= ~(1U << 11);
	vs.videocap_source_class_old = 0;

	videocap_zstate |= 1U << 22;
	assert(video_set_videocap_geometry(640, 200));
	geometry_native_vblank();
	assert(formatter_ops[MNTVF_OP_VIEWPORT_POS] == (40U << 16 | 40U));
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] == (400U << 16 | 640U));
	assert(dma_setup.Stride == 720 * 4 && dma_setup.VertSizeInput == 200);

	/* Euro72 / DblNTSC class-2 NTSC keeps all 512 scanout rows at x2,
	 * not the 400 rows consumed by a legacy 800-line letterbox. */
	vs.videocap_output_profile_requested = ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60;
	videocap_zstate |= MNTZORRO_STATUS_VCAP_FULLRATE |
	                  MNTZORRO_STATUS_VCAP_VIEWPORT |
	                  (1U << 11) | (1U << 12) | (2U << 8);
	assert(video_set_videocap_geometry(0, 0));
	geometry_native_vblank();
	assert(formatter_ops[MNTVF_OP_VIEWPORT_POS] == (28U << 16 | 320U));
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] == (1024U << 16 | 1280U));
	assert(dma_setup.VertSizeInput == 512);
	/* Same class, smaller published field: DMA and viewport follow the
	 * count, or the bucket tail keeps the previous source. */
	videocap_live_geometry_reg = videocap_live_geometry(1280U, 427U);
	isr_video(NULL);
	assert(dma_setup.VertSizeInput == 427);
	assert(formatter_ops[MNTVF_OP_VIEWPORT_POS] == (113U << 16 | 320U));
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] ==
	       (854U << 16 | 1280U));
	videocap_live_geometry_reg = 0;
	/* DblPAL fields alternate 287/288. Both clamp to the class-2
	 * bucket, so the second field must not restart VDMA. */
	videocap_zstate |= 1U << 24;
	videocap_live_geometry_reg = videocap_live_geometry(1280U, 287U);
	geometry_native_vblank();
	assert(dma_setup.VertSizeInput == 512);
	clear_measurements();
	videocap_live_geometry_reg = videocap_live_geometry(1280U, 288U);
	isr_video(NULL);
	assert(dma_starts == 0);
	assert(dma_setup.VertSizeInput == 512);
	/* Euro72 fields alternate 213/214: post-crop published counts
	 * 195/196 double to 390/392, both below the class-2 bucket, so the
	 * delta must not restart VDMA either. */
	videocap_live_geometry_reg = videocap_live_geometry(1280U, 195U);
	geometry_native_vblank();
	assert(dma_setup.VertSizeInput == 390);
	clear_measurements();
	videocap_live_geometry_reg = videocap_live_geometry(1280U, 196U);
	isr_video(NULL);
	assert(dma_starts == 0);
	assert(dma_setup.VertSizeInput == 390);
	videocap_zstate &= ~(1U << 24);
	videocap_live_geometry_reg = 0;
	/* Super72 completes its lines before the 1280-word pitch: the
	 * measured width bounds the fetch and the shown viewport, and an
	 * unchanged width must not restart VDMA. REG1 holds a pending host
	 * payload, so capture geometry must come only from the packed REG2 read. */
	videocap_zstate &= ~(1U << 12);
	zorro_ram_write_data = 0x00ca0000U;
	videocap_live_geometry_reg = videocap_live_geometry(1008U, 0U);
	geometry_native_vblank();
	assert(dma_setup.HoriSizeInput == 1008 * 4);
	assert(dma_setup.VertSizeInput == 512);
	assert(formatter_ops[MNTVF_OP_VIEWPORT_POS] == (28U << 16 | 456U));
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] ==
	       (1024U << 16 | 1008U));
	clear_measurements();
	isr_video(NULL);
	assert(dma_starts == 0);
	videocap_live_geometry_reg = 0;
	videocap_zstate |= 1U << 12;
	printf("Native geometry: PAL 640x480@(80,60), NTSC 640x400@(40,40), "
	       "Automatic restored, short NTSC retains 512 rows\n");
	/* Restore the pre-regression centered native state for the independent
	 * mode-switch transaction cases below. */
	vs.videocap_width_override = 0;
	vs.videocap_height_override = 0;
	init_videocap_video_mode(0, 1, ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60, 0);

	/* DPMS is formatter-owned: the fast path must still restore syncs. */
	video_set_dpms(ZZ_DPMS_OFF);
	assert(formatter_ops[MNTVF_OP_DPMS] == ZZ_DPMS_OFF);
	clear_measurements();
	video_mode_init(ZZVMODE_1920x1080_60, 0, MNTVA_COLOR_16BIT565);
	assert(clock_reloads == 0 && tmds_interruptions == 0);
	assert(dma_starts == 1 && dma_setup.VertSizeInput == 1080 &&
	       dma_setup.HoriSizeInput == 1920 * 2);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_16BIT565);
	assert(formatter_ops[MNTVF_OP_DPMS] == ZZ_DPMS_ON);

	/* An identical custom mode is also safe, regardless of its mode ID. */
	preset_video_modes[ZZVMODE_CUSTOM] = preset_video_modes[ZZVMODE_1920x1080_60];
	clear_measurements();
	video_mode_init(ZZVMODE_CUSTOM, 0, MNTVA_COLOR_32BIT);
	assert(clock_reloads == 0 && tmds_interruptions == 0);

	/* Editing a live custom slot must not mutate the applied snapshot. */
	++preset_video_modes[ZZVMODE_CUSTOM].hstart;
	clear_measurements();
	video_mode_init(ZZVMODE_CUSTOM, 0, MNTVA_COLOR_32BIT);
	assert(clock_reloads == 0 && tmds_interruptions == 1);

	/* 1080p50 has the same PLL as 1080p60, but different line timing. */
	clear_measurements();
	video_mode_init(ZZVMODE_1920x1080_50, 0, MNTVA_COLOR_32BIT);
	assert(clock_reloads == 0 && tmds_interruptions == 1);
	assert(formatter_ops[MNTVF_OP_MAX] == (1125U << 16 | 2640U));

	/* A failed/lost PLL must not be hidden by a matching software cache. */
	clock_locked = 0;
	clear_measurements();
	video_mode_init(ZZVMODE_1920x1080_50, 0, MNTVA_COLOR_32BIT);
	assert(clock_reloads == 1 && tmds_interruptions == 1);
	clock_load = CLK_WIZ_RECONFIG_LOAD;
	clear_measurements();
	video_mode_init(ZZVMODE_1920x1080_50, 0, MNTVA_COLOR_32BIT);
	assert(clock_reloads == 1 && tmds_interruptions == 1);

	clear_measurements();
	video_mode_init(ZZVMODE_800x600, 2, MNTVA_COLOR_32BIT);
	assert(clock_reloads == 1 && tmds_interruptions == 1);

	/* ------- staged custom modeline transaction (issue97) ------- */
	struct zz_video_mode slot_saved;
	uint32_t max_saved, dims_saved, hs_saved;

	/* A commit without SELECT is rejected and leaves hardware untouched. */
	clear_measurements();
	max_saved = formatter_ops[MNTVF_OP_MAX];
	dims_saved = formatter_ops[MNTVF_OP_DIMENSIONS];
	hs_saved = formatter_ops[MNTVF_OP_HS];
	assert(commit_custom(MNTVA_COLOR_16BIT565) ==
	       ZZ_CUSTOM_STATUS_INVALID);
	assert(video_custom_status() == ZZ_CUSTOM_STATUS_INVALID);
	assert(clock_reloads == 0 && tmds_interruptions == 0 &&
	       dma_starts == 0);
	assert(vs.video_mode == ZZVMODE_800x600);
	assert(formatter_ops[MNTVF_OP_MAX] == max_saved &&
	       formatter_ops[MNTVF_OP_DIMENSIONS] == dims_saved &&
	       formatter_ops[MNTVF_OP_HS] == hs_saved);

	/* An incomplete request (one field missing) stays INVALID. */
	clear_measurements();
	stage_custom_960(1024, ZZ_CUSTOM_VTOTAL);
	assert(commit_custom(MNTVA_COLOR_16BIT565) ==
	       ZZ_CUSTOM_STATUS_INVALID);
	assert(clock_reloads == 0 && tmds_interruptions == 0 &&
	       dma_starts == 0);
	assert(vs.video_mode == ZZVMODE_800x600);

	/* Malformed geometry (hsync inside the active area) is rejected. */
	clear_measurements();
	stage_custom_960(100, UINT16_MAX);
	assert(commit_custom(MNTVA_COLOR_16BIT565) ==
	       ZZ_CUSTOM_STATUS_INVALID);
	assert(clock_reloads == 0 && tmds_interruptions == 0 &&
	       dma_starts == 0);

	/* Mixed H/V polarity has no hardware representation: rejected. */
	clear_measurements();
	stage_custom_960(1024, ZZ_CUSTOM_POLARITY);
	video_custom_set_param(ZZ_CUSTOM_POLARITY);
	video_custom_set_value(3);
	assert(commit_custom(MNTVA_COLOR_16BIT565) ==
	       ZZ_CUSTOM_STATUS_INVALID);
	assert(clock_reloads == 0 && tmds_interruptions == 0 &&
	       dma_starts == 0);

	/* An unknown param id poisons the transaction until a new SELECT. */
	stage_custom_960(1024, UINT16_MAX);
	video_custom_set_param(9); /* MHZ-style word: not a protocol field */
	video_custom_set_value(999);
	assert(commit_custom(MNTVA_COLOR_16BIT565) ==
	       ZZ_CUSTOM_STATUS_INVALID);
	/* VALUE writes after the poison must not heal or apply anything. */
	video_custom_set_param(ZZ_CUSTOM_HTOTAL);
	video_custom_set_value(1188);
	assert(commit_custom(MNTVA_COLOR_16BIT565) ==
	       ZZ_CUSTOM_STATUS_INVALID);
	assert(vs.video_mode == ZZVMODE_800x600);

	/* Wrong slot and scale bits in the commit word are rejected, without
	 * consuming the staged transaction. */
	stage_custom_960(1024, UINT16_MAX);
	assert(video_custom_commit(19U | (MNTVA_COLOR_16BIT565 << 8)) ==
	       ZZ_CUSTOM_STATUS_INVALID);
	assert(video_custom_commit(ZZ_CUSTOM_MODE_SLOT | 0x1000U) ==
	       ZZ_CUSTOM_STATUS_INVALID);

	/* Valid 960x720 commit: timing, clock, DMA and metadata all applied. */
	clear_measurements();
	assert(commit_custom(MNTVA_COLOR_16BIT565) == ZZ_CUSTOM_STATUS_OK);
	assert(video_custom_status() == ZZ_CUSTOM_STATUS_OK);
	assert(vs.video_mode == ZZVMODE_CUSTOM &&
	       vs.colormode == MNTVA_COLOR_16BIT565 && vs.scalemode == 0);
	assert(vs.vmode_hsize == 960 && vs.vmode_vsize == 720 &&
	       vs.vmode_hdiv == 2 && vs.vmode_vdma_rows == 720);
	assert(formatter_ops[MNTVF_OP_MAX] == (746U << 16 | 1188U));
	assert(formatter_ops[MNTVF_OP_DIMENSIONS] == (720U << 16 | 960U));
	assert(formatter_ops[MNTVF_OP_HS] == (1024U << 16 | 1040U));
	assert(formatter_ops[MNTVF_OP_VS] == (729U << 16 | 733U));
	assert(formatter_ops[MNTVF_OP_POLARITY] == 0);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_16BIT565);
	assert(formatter_ops[MNTVF_OP_SCALE] ==
	       video_formatter_scale_control(0));
	assert(clock_reloads == 1 && tmds_interruptions == 1 && dma_starts == 1);
	assert(dma_setup.VertSizeInput == 720);
	assert(dma_setup.HoriSizeInput == 960 * 4 / 2); /* 16-bit color */
	assert(clock_mul_div == (53U << 8 | 4U) && clock_div2 == 25U);
	slot_saved = preset_video_modes[ZZVMODE_CUSTOM];
	assert(slot_saved.phz == 53000000 && slot_saved.vhz == 60 &&
	       slot_saved.mhz == 53 && slot_saved.hdmi == 0);

	/* Re-commit of the identical modeline keeps the fast same-timing path. */
	clear_measurements();
	stage_custom_960(1024, UINT16_MAX);
	assert(commit_custom(MNTVA_COLOR_16BIT565) == ZZ_CUSTOM_STATUS_OK);
	assert(clock_reloads == 0 && tmds_interruptions == 0 && dma_starts == 1);

	/* Staging words alone never mutate the applied slot or the output. */
	clear_measurements();
	stage_custom_960(1030, ZZ_CUSTOM_HSTART);
	assert(preset_video_modes[ZZVMODE_CUSTOM].hstart == 1024);
	assert(vs.video_mode == ZZVMODE_CUSTOM);
	assert(clock_reloads == 0 && tmds_interruptions == 0 &&
	       dma_starts == 0);
	/* Completing and committing the changed sync does take effect. */
	video_custom_set_param(ZZ_CUSTOM_HSTART);
	video_custom_set_value(1030);
	assert(commit_custom(MNTVA_COLOR_16BIT565) == ZZ_CUSTOM_STATUS_OK);
	assert(formatter_ops[MNTVF_OP_HS] == (1030U << 16 | 1040U));
	assert(clock_reloads == 0 && tmds_interruptions == 1);

	/* custom -> native -> custom round trip. */
	init_videocap_video_mode(0, 1, ZZ_VIDEOCAP_OUTPUT_FULL_60, 0);
	assert(vs.video_mode == ZZVMODE_1280x1024_NATIVE_60);
	assert(formatter_ops[MNTVF_OP_MAX] == (1066U << 16 | 1688U));
	clear_measurements();
	stage_custom_960(1024, UINT16_MAX);
	assert(commit_custom(MNTVA_COLOR_32BIT) == ZZ_CUSTOM_STATUS_OK);
	assert(vs.video_mode == ZZVMODE_CUSTOM);
	assert(dma_setup.VertSizeInput == 720);
	assert(dma_setup.HoriSizeInput == 960 * 4); /* 32-bit color */
	assert(clock_reloads == 1 && tmds_interruptions == 1);
	assert(clock_mul_div == (53U << 8 | 4U) && clock_div2 == 25U);

	/* Native output is the rollback target for a failed custom lock. */
	init_videocap_video_mode(0, 1, ZZ_VIDEOCAP_OUTPUT_FULL_60, 0);
	assert(vs.video_mode == ZZVMODE_1280x1024_NATIVE_60);
	/* Model a detected progressive NTSC field: rollback must retain both
	 * its 200-row VDMA contract and the formatter's fractional scale word. */
	vs.scalemode = (int)video_videocap_scalemode(1, 0, 0);
	vs.vmode_vdma_rows =
		video_videocap_source_rows(vs.vmode_vsize, 1, 1, 0, 0, 0, 0);
	vs.interlace_old = 0;
	video_formatter_write(video_videocap_scale_control(1, 1, 0, 0),
	                      MNTVF_OP_SCALE);
	init_vdma(vs.vmode_hsize, vs.vmode_vdma_rows, 1, 0);
	/* A native letterbox written after mode init must be the rollback
	 * target, not the viewport mode init cached. */
	video_formatter_write((112U << 16) | 0U, MNTVF_OP_VIEWPORT_POS);
	video_formatter_write((800U << 16) | 1280U, MNTVF_OP_VIEWPORT_SIZE_COMMIT);
	slot_saved = preset_video_modes[ZZVMODE_CUSTOM];

	/* PLL lock failure: CLOCK_FAILED, old output replayed exactly. */
	video_set_dpms(ZZ_DPMS_OFF);
	clear_measurements();
	clock_fail_locks = 1;
	assert(commit_custom(MNTVA_COLOR_32BIT) ==
	       ZZ_CUSTOM_STATUS_CLOCK_FAILED);
	assert(video_custom_status() == ZZ_CUSTOM_STATUS_CLOCK_FAILED);
	assert(clock_reloads == 2); /* failed attempt + restore */
	assert(tmds_interruptions == 2); /* prepare(new) + prepare(old) */
	assert(dma_starts == 0); /* VDMA never left the old geometry */
	assert(formatter_ops[MNTVF_OP_MAX] == (1066U << 16 | 1688U));
	assert(formatter_ops[MNTVF_OP_DIMENSIONS] == (1024U << 16 | 1280U));
	assert(formatter_ops[MNTVF_OP_HS] == (1328U << 16 | 1440U));
	assert(formatter_ops[MNTVF_OP_SCALE] ==
	       video_videocap_scale_control(1, 1, 0, 0));
	assert(formatter_ops[MNTVF_OP_VIEWPORT_POS] == (112U << 16));
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] ==
	       (800U << 16 | 1280U));
	assert(delay_us > CLK_WIZ_LOCK_TIMEOUT_US / 2U); /* bounded poll ran */
	assert(memcmp(&preset_video_modes[ZZVMODE_CUSTOM], &slot_saved,
	       sizeof(slot_saved)) == 0);
	assert(vs.card_feature_enabled[CARD_FEATURE_DPMS] == ZZ_DPMS_OFF);
	assert(formatter_ops[MNTVF_OP_DPMS] == ZZ_DPMS_OFF);

	/* Successful retry without re-staging: the failed commit kept the
	 * staged words, so one commit word is enough. */
	clear_measurements();
	assert(commit_custom(MNTVA_COLOR_32BIT) == ZZ_CUSTOM_STATUS_OK);
	assert(vs.video_mode == ZZVMODE_CUSTOM &&
	       vs.colormode == MNTVA_COLOR_32BIT && vs.scalemode == 0);
	assert(dma_setup.VertSizeInput == 720);
	assert(dma_setup.HoriSizeInput == 960 * 4);
	assert(formatter_ops[MNTVF_OP_COLORMODE] == MNTVA_COLOR_32BIT);
	assert(formatter_ops[MNTVF_OP_SCALE] ==
	       video_formatter_scale_control(0));
	assert(clock_reloads == 1 && tmds_interruptions == 1);
	assert(clock_mul_div == (53U << 8 | 4U) && clock_div2 == 25U);
	assert(vs.card_feature_enabled[CARD_FEATURE_DPMS] == ZZ_DPMS_ON);
	assert(formatter_ops[MNTVF_OP_DPMS] == ZZ_DPMS_ON);

	/* An IRQ must not replace a failed requested PLL with a locked native
	 * clock, or mutate centered viewport state underneath rollback. */
	init_videocap_video_mode(0, 1,
		ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_MATCH, 0);
	uint32_t saved_formatter[32];
	memcpy(saved_formatter, formatter_ops, sizeof(saved_formatter));
	XAxiVdma_DmaSetup saved_dma = dma_setup;
	clear_measurements();
	clock_fail_locks = 1;
	inject_native_irq = 1;
	assert(commit_custom(MNTVA_COLOR_16BIT565) ==
	       ZZ_CUSTOM_STATUS_CLOCK_FAILED);
	assert(deferred_native_irqs == 1 && video_irq_enabled == 1);
	assert(formatter_ops[MNTVF_OP_DIMENSIONS] ==
	       saved_formatter[MNTVF_OP_DIMENSIONS]);
	assert(formatter_ops[MNTVF_OP_VIEWPORT_POS] ==
	       saved_formatter[MNTVF_OP_VIEWPORT_POS]);
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] ==
	       saved_formatter[MNTVF_OP_VIEWPORT_SIZE_COMMIT]);
	assert(formatter_ops[MNTVF_OP_SOURCE_SYNC] ==
	       saved_formatter[MNTVF_OP_SOURCE_SYNC]);
	assert(memcmp(&dma_setup, &saved_dma, sizeof(saved_dma)) == 0);
	/* Once capture has enabled source locking, rollback preserves it too.
	 * Capture may have changed from progressive to woven NTSC after init. */
	vs.scalemode = (int)video_videocap_scalemode(1, 1, 0);
	vs.vmode_vdma_rows =
		video_videocap_source_rows(vs.vmode_vsize, 1, 1, 1, 0, 0, 0);
	vs.interlace_old = 1;
	video_formatter_write(video_videocap_scale_control(1, 1, 1, 0),
	                      MNTVF_OP_SCALE);
	init_vdma(vs.vmode_hsize, vs.vmode_vdma_rows, 1, 0);
	saved_dma = dma_setup;
	video_formatter_write(1, MNTVF_OP_SOURCE_SYNC);
	clock_fail_locks = 1;
	assert(commit_custom(MNTVA_COLOR_16BIT565) ==
	       ZZ_CUSTOM_STATUS_CLOCK_FAILED);
	assert(formatter_ops[MNTVF_OP_SOURCE_SYNC] == 1);
	assert(formatter_ops[MNTVF_OP_SCALE] ==
	       video_videocap_scale_control(1, 1, 1, 0));
	assert(vs.interlace_old == 1);
	assert(memcmp(&dma_setup, &saved_dma, sizeof(saved_dma)) == 0);

	/* A caller that already disabled video IRQs retains that state. */
	video_irq_enabled = 0;
	assert(commit_custom(MNTVA_COLOR_16BIT565) == ZZ_CUSTOM_STATUS_OK);
	assert(video_irq_enabled == 0);
	video_irq_enabled = 1;

	/* A new SELECT resets the reported status to IDLE. */
	video_custom_select(ZZ_CUSTOM_MODE_SLOT);
	assert(video_custom_status() == ZZ_CUSTOM_STATUS_IDLE);

	/* Ordinary RTG never installed a viewport. A failed custom lock must
	 * not write a stale native rectangle over the restored canvas. */
	video_mode_init(ZZVMODE_1920x1080_60, 0, MNTVA_COLOR_16BIT565);
	formatter_ops[MNTVF_OP_VIEWPORT_POS] = 0xA5A5A5A5U;
	formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] = 0xA5A5A5A5U;
	stage_custom_960(1024, UINT16_MAX);
	clock_fail_locks = 1;
	assert(commit_custom(MNTVA_COLOR_32BIT) ==
	       ZZ_CUSTOM_STATUS_CLOCK_FAILED);
	assert(formatter_ops[MNTVF_OP_VIEWPORT_POS] == 0xA5A5A5A5U);
	assert(formatter_ops[MNTVF_OP_VIEWPORT_SIZE_COMMIT] == 0xA5A5A5A5U);
	assert(formatter_ops[MNTVF_OP_DIMENSIONS] ==
	       (((uint32_t)preset_video_modes[ZZVMODE_1920x1080_60].vres << 16) |
	        (uint32_t)preset_video_modes[ZZVMODE_1920x1080_60].hres));

	/* P96 pans its RTG screen while the monitor still shows capture,
	 * then switches back to RTG without panning again. Capture's own
	 * origin must not replace that pan, or the RTG display scans the
	 * capture buffer (black screen on hardware). */
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_32BIT);
	videocap_zstate = (1U << 21) | (1U << 23);
	vs.videocap_enabled_old = 0;
	isr_video(NULL);
	vs.host_pan_offset = 0x00123400U;
	vs.host_pan_width = 1280U;
	vs.framebuffer_pan_offset = vs.host_pan_offset;
	vs.framebuffer_pan_width = vs.host_pan_width;
	for (unsigned i = 0; i < VIDEO_VIDEOCAP_MODE_STABLE_VBLANKS + 2U; ++i)
		isr_video(NULL);
	assert(vs.framebuffer_pan_offset != 0x00123400U);
	videocap_zstate = 1U << 21;
	isr_video(NULL);
	assert(vs.framebuffer_pan_offset == 0x00123400U);
	assert(vs.framebuffer_pan_width == 1280U);
	assert(dma_buffer_address ==
	       (UINTPTR)((uint32_t)(uintptr_t)vs.framebuffer + 0x00123400U));
	/* Mailbox ownership crosses the vblank VDMA transaction: a successful
	 * program latches the pending page, while a failed program returns it. */
	video_mode_init(ZZVMODE_1280x720, 0, MNTVA_COLOR_32BIT);
	videocap_zstate = 1U << 21;
	mailbox_begin_result = 1;
	mailbox_scanout = 0x00400000U;
	mailbox_end_calls = 0;
	dma_start_status = XST_SUCCESS;
	isr_video(NULL);
	assert(mailbox_end_calls == 1 && mailbox_end_latched == 1);
	dma_start_status = XST_FAILURE;
	isr_video(NULL);
	assert(mailbox_end_calls == 2 && mailbox_end_latched == 0);
	dma_start_status = XST_SUCCESS;
	mailbox_begin_result = 0;

	test_scanout_format();
	test_rtg_handoff_and_sprite_requests();
	test_split_line_frame_work();
	test_scanout_blank();
	test_gamma_boot();
	test_hdmi_audio_transaction();

	puts("video mode switch: PASS");
	return 0;
}
