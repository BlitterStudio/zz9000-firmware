/*
 * MNT ZZ9000 Amiga Graphics and Coprocessor Card Operating System (ZZ9000OS)
 *
 * Copyright (C) 2019-2026, Lucie L. Hartmann <lucie@mntre.com>
 *                          MNT Research GmbH, Berlin
 *                          https://mntre.com
 * Copyright (C) 2026,      Dimitris Panokostas <midwan@gmail.com>
 *
 * More Info: https://mntre.com/zz9000
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 * GNU General Public License v3.0 or later
 *
 * https://spdx.org/licenses/GPL-3.0-or-later.html
 *
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <malloc.h>
#include <math.h>

#include "platform.h"
#include "xil_printf.h"
#include "xparameters.h"
#include "xil_io.h"
#include "xscugic.h"
#include "xgpiops.h"
#include "sleep.h"
#include "xil_cache.h"
#include "xil_cache_l.h"
#include "xil_exception.h"
#include "xclk_wiz.h"
#include "xtime_l.h"
#include "xi2stx.h"
#include "xi2srx.h"

// workaround for typo in xilinx C code
void Xil_AssertNonVoid() {}

#include "memorymap.h"
#include "cpu_tls.h"
#include "cpu_clock.h"
#include "mntzorro.h"
#include "video.h"
#include "gamma.h"
#include "vcap_geometry_reg.h"
#include "hdmi.h"
#include "gfx.h"
#include "ethernet.h"
#include "ethernet_irq_throttle.h"
#include "usb.h"
#include "sd_activity_led.h"
#include "block_store_job.h"
#include "sd_storage.h"
#include "sd_boot.h"
#include "fw_update.h"
#include "host_reboot.h"
#include "build_id.h"
#include "zzm_loader.h"
#ifdef ZZM_LOAD_BENCH
#include "zzm_load_bench.h"
#endif
#include "mailbox_poll_deadline.h"
#include "interrupt.h"
#include "bootrom.h"
#include "core2.h"
#include "core1_console.h"
#include "scheduler.h"
#include "sdk_smp_lock.h"
#include "zzapp_runtime.h"
#include "adc.h"
#include "ax.h"
#include "audio_capture.h"
#include "audio_scene.h"
#include "audio_fabric.h"
#include "audio_voice_session.h"
#include "watchdog.h"
#include "mp3/mp3.h"

#include "zz_regs.h"
#include "zz_video_modes.h"
#include "zz_config.h"
#include "usb_proxy.h"
#include "zorro_reset_watch.h"
#include "blitter_regs.h"
#include "sdk_mailbox.h"
#include "sdk_aperture_layout.h"
#include "sdk_palette.h"
#include "surface_allocator.h"
#include "aar_window_copy.h"
#include "mmu_page.h"
#include "minigl_ring_window.h"
#include "zzapp_as.h"
#include "zzapp_proto.h"
#include "zzapp_rec.h"
#include "zzapp_services.h"
#include "zzapp_xport.h"
#include "card_pool.h"
#include "rasterix_fence_guard.h"
#include "overlay.h"
#include "zzm_minigl_host.h"
#include "mw_service.h"
#include "newlib_heap.h"

extern uint32_t MMUTable;

/* 2.4: RTG surface allocator with a real free — ZZ9000.card gates the
 * P96 off-screen bitmap hooks on this revision (older firmware would
 * leak legacy surface heap on every bitmap free).
 * 2.5: OP_WRITE_YUV (packed 4:2:2 YUV→RGB rects) — ZZ9000.card gates
 * the P96 WriteYUVRect hook on this revision.
 * 2.6: OP_VIDEO_OVERLAY + shadow-scanout compositor — ZZ9000.card
 * gates the P96 video window (PIP) Features API on this revision.
 * 2.7: CARD_FEATURE_DPMS + formatter sync gating — ZZ9000.card gates
 * the P96 SetDPMSLevel hook on this revision.
 * 2.8: v2.8 release identity — MPEG-1 media sessions, hardware overlay
 * scaling, per-stage pipeline profiling (MEDIA_STATUS page 5), the
 * primary-CLUT query, atomic videocap_profile configuration, reliable
 * display-transmitter retraining during output-mode changes, the
 * host-visible firmware half of the matched live-videocap contract, the
 * A4000 C28 capture variants with runtime phase control, SANA-II
 * multicast hash programming, and the post-mix stereo audio limiter
 * with parity boot defaults.
 * Startup operation 16 enters the shared acknowledged RTL control engine;
 * live calibration also requires the bitstream's exact capability. Other
 * SDK additions use service flags and status pages that self-gate. */
#define REVISION_MAJOR 3
#define REVISION_MINOR 0
/* Third release-tag component. REG_ZZ_FW_VERSION reads major.minor at
 * 0xC0 and this at 0xC2 (ZZ_FW_CAP_FW_VERSION_PATCH); ZZTop compares the
 * three against the latest GitHub release, and util/check_release_version.sh
 * makes tag builds fail when they disagree with the tag. */
#define REVISION_PATCH 0

#ifndef ZZ9000_SKIP_INITIAL_MEDIA_INIT
#define ZZ9000_SKIP_INITIAL_MEDIA_INIT 0
#endif

#ifndef ENABLE_LEGACY_USB_BLOCK_STORAGE
#define ENABLE_LEGACY_USB_BLOCK_STORAGE 0
#endif

#define GPIO_DEVICE_ID	XPAR_XGPIOPS_0_DEVICE_ID

#if SDK_ENABLE_HDL_DOORBELL
static void mntzorro_pulse_control(uint32_t mask)
{
	mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG0, mask);
	mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG0, 0);
}
#endif

void disable_reset_out() {
	XGpioPs Gpio;
	XGpioPs_Config *ConfigPtr;
	ConfigPtr = XGpioPs_LookupConfig(GPIO_DEVICE_ID);
	XGpioPs_CfgInitialize(&Gpio, ConfigPtr, ConfigPtr->BaseAddr);
	int output_pin = 7;

	XGpioPs_SetDirectionPin(&Gpio, output_pin, 1);
	XGpioPs_SetOutputEnablePin(&Gpio, output_pin, 1);
	XGpioPs_WritePin(&Gpio, output_pin, 0);
	usleep(10000);
	XGpioPs_WritePin(&Gpio, output_pin, 1);
	print("[gpio] ethernet reset done.\r\n");

	// FIXME
	int adau_reset = 11;
	XGpioPs_SetDirectionPin(&Gpio, adau_reset, 1);
	XGpioPs_SetOutputEnablePin(&Gpio, adau_reset, 1);
	XGpioPs_WritePin(&Gpio, adau_reset, 0);
	usleep(10000);
	XGpioPs_WritePin(&Gpio, adau_reset, 1);

	print("[gpio] ADAU reset done.\r\n");
}

struct ZZ_VIDEO_STATE* video_state;

static char usb_storage_available = 0;
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
static uint32_t usb_storage_read_block = 0;
static uint32_t usb_storage_write_block = 0;
#endif

static char sd_storage_available_flag = 0;

static volatile int usb_proxy_pending = 0;
static volatile int usb_proxy_pending_v2 = 0;
static struct ZZUSBCommand usb_proxy_cmd_snapshot __attribute__((aligned(64)));
static struct ZZUSBProtocolExtension usb_proxy_ext_snapshot __attribute__((aligned(16)));
static uint8_t usb_proxy_data_snapshot[ZZUSB_MAX_XFER] __attribute__((aligned(64)));
static struct ZZUSBCommand usb_proxy_maint_cmd_snapshot
	__attribute__((aligned(64)));
static struct ZZUSBProtocolExtension usb_proxy_maint_ext_snapshot
	__attribute__((aligned(16)));
static uint8_t usb_proxy_maint_data_snapshot[ZZUSB_MAINT_DATA_MAX]
	__attribute__((aligned(64)));
enum usb_proxy_deferred_command {
	USB_PROXY_DEFERRED_NONE,
	USB_PROXY_DEFERRED_RESET_PORT,
	USB_PROXY_DEFERRED_SET_ADDRESS,
	USB_PROXY_DEFERRED_ASYNC_XFER
};

static enum usb_proxy_deferred_command usb_proxy_deferred_command;
static int usb_proxy_deferred_is_v2;
static uint32_t usb_proxy_deferred_request_id;
static uint32_t usb_proxy_deferred_request_epoch;
static uint32_t usb_proxy_deferred_controller_epoch;

static int usb_proxy_request_matches(
    volatile struct ZZUSBCommand *shared_cmd,
    volatile struct ZZUSBProtocolExtension *shared_ext,
    const struct ZZUSBCommand *snapshot,
    uint32_t request_id, uint32_t request_epoch, int is_v2)
{
    if (be16(&shared_cmd->cmd) != be16(&snapshot->cmd) ||
        be32(&shared_cmd->dev_addr) != be32(&snapshot->dev_addr) ||
        be16(&shared_cmd->endpoint) != be16(&snapshot->endpoint) ||
        be16(&shared_cmd->direction) != be16(&snapshot->direction) ||
        be32(&shared_cmd->data_length) != be32(&snapshot->data_length))
        return 0;

    if (is_v2 &&
        (be32(&shared_ext->request_id) != request_id ||
         be32(&shared_ext->controller_epoch) != request_epoch))
        return 0;
    return 1;
}

/* A reply length beyond the aperture becomes OVERRUN with no payload. */
static uint16_t usb_proxy_bound_reply(uint16_t result, int is_v2)
{
	if (be32(&usb_proxy_cmd_snapshot.actual_length) >
	    (is_v2 ? ZZUSB_V2_DATA_MAX : ZZUSB_MAX_XFER)) {
		put_be32(&usb_proxy_cmd_snapshot.actual_length, 0);
		return ZZUSB_STATUS_OVERRUN;
	}
	return result;
}

/* Copies a completed IN payload from the snapshot to the shared aperture. */
static void usb_proxy_publish_reply_payload(uint16_t result)
{
	uint8_t *proxy_data =
		(uint8_t *)USB_BLOCK_STORAGE_ADDRESS + ZZUSB_DATA_OFFSET;
	uint32_t actual_length = be32(&usb_proxy_cmd_snapshot.actual_length);
	uint16_t command = be16(&usb_proxy_cmd_snapshot.cmd);

	if (result == ZZUSB_STATUS_OK && actual_length != 0 &&
	    (be16(&usb_proxy_cmd_snapshot.direction) == 0x80 ||
	     command == ZZUSB_CMD_ENUMERATE ||
	     command == ZZUSB_CMD_ISO_REAP)) {
		memcpy(proxy_data, usb_proxy_data_snapshot, actual_length);
		Xil_DCacheFlushRange((u32)proxy_data, actual_length);
	}
}

static void usb_proxy_poll_deferred_command(void)
{
	volatile struct ZZUSBCommand *proxy_cmd =
		(volatile struct ZZUSBCommand *)USB_BLOCK_STORAGE_ADDRESS;
	volatile struct ZZUSBProtocolExtension *proxy_ext =
		(volatile struct ZZUSBProtocolExtension *)
			(USB_BLOCK_STORAGE_ADDRESS + ZZUSB_CMD_SIZE);
	uint16_t result;
	int request_matches;

	if (usb_proxy_deferred_controller_epoch !=
	    usb_proxy_get_controller_epoch()) {
		usb_proxy_deferred_command = USB_PROXY_DEFERRED_NONE;
		return;
	}

	switch (usb_proxy_deferred_command) {
	case USB_PROXY_DEFERRED_RESET_PORT:
		if (!usb_proxy_reset_port_pending()) {
			usb_proxy_deferred_command = USB_PROXY_DEFERRED_NONE;
			return;
		}
		result = usb_proxy_poll_reset_port(&usb_proxy_cmd_snapshot,
			&usb_proxy_ext_snapshot, usb_proxy_deferred_is_v2);
		break;
	case USB_PROXY_DEFERRED_SET_ADDRESS:
		if (!usb_proxy_set_address_recovery_pending()) {
			usb_proxy_deferred_command = USB_PROXY_DEFERRED_NONE;
			return;
		}
		result = usb_proxy_poll_set_address_recovery(&usb_proxy_cmd_snapshot,
			&usb_proxy_ext_snapshot, usb_proxy_deferred_is_v2);
		break;
	case USB_PROXY_DEFERRED_ASYNC_XFER:
		if (!usb_proxy_async_xfer_pending()) {
			usb_proxy_deferred_command = USB_PROXY_DEFERRED_NONE;
			return;
		}
		result = usb_proxy_poll_async_xfer(&usb_proxy_cmd_snapshot,
			&usb_proxy_ext_snapshot, usb_proxy_deferred_is_v2);
		if (result == ZZUSB_STATUS_PENDING) {
			/* A successful SET_ADDRESS continues as its recovery. */
			if (usb_proxy_set_address_recovery_pending())
				usb_proxy_deferred_command =
					USB_PROXY_DEFERRED_SET_ADDRESS;
			return;
		}
		result = usb_proxy_bound_reply(result, usb_proxy_deferred_is_v2);
		break;
	default:
		return;
	}
	if (result == ZZUSB_STATUS_PENDING)
		return;

	Xil_DCacheInvalidateRange((u32)proxy_cmd, ZZUSB_V2_HEADER_SIZE);
	__asm__ __volatile__("dsb" ::: "memory");
	request_matches = usb_proxy_request_matches(proxy_cmd, proxy_ext,
		&usb_proxy_cmd_snapshot, usb_proxy_deferred_request_id,
		usb_proxy_deferred_request_epoch, usb_proxy_deferred_is_v2);
	if (request_matches) {
		usb_proxy_publish_reply_payload(result);
		put_be16(&usb_proxy_cmd_snapshot.status, result);
		memcpy((void *)proxy_cmd, &usb_proxy_cmd_snapshot,
		       sizeof(usb_proxy_cmd_snapshot));
		if (usb_proxy_deferred_is_v2)
			memcpy((void *)proxy_ext, &usb_proxy_ext_snapshot,
			       sizeof(usb_proxy_ext_snapshot));
		Xil_DCacheFlushRange((u32)proxy_cmd, ZZUSB_V2_HEADER_SIZE);
		__asm__ __volatile__("dsb" ::: "memory");
		if (zzusb_wants_done_irq(&usb_proxy_cmd_snapshot,
		                         usb_proxy_deferred_is_v2))
			amiga_interrupt_set(AMIGA_INTERRUPT_USB_DONE);
	} else {
		usb_proxy_note_late_completion(&usb_proxy_cmd_snapshot,
			&usb_proxy_ext_snapshot, usb_proxy_deferred_is_v2);
		usb_proxy_advance_controller_epoch();
	}
	if (usb_proxy_deferred_is_v2)
		usb_proxy_publish_diagnostics(
			(volatile void *)USB_BLOCK_STORAGE_ADDRESS, 0U);
	usb_proxy_deferred_command = USB_PROXY_DEFERRED_NONE;
}

void usb_proxy_poll_maintenance(void)
{
	volatile struct ZZUSBCommand *shared_cmd =
		(volatile struct ZZUSBCommand *)(USB_BLOCK_STORAGE_ADDRESS +
		                                ZZUSB_MAINT_HEADER_OFFSET);
	volatile struct ZZUSBProtocolExtension *shared_ext =
		(volatile struct ZZUSBProtocolExtension *)
			(USB_BLOCK_STORAGE_ADDRESS + ZZUSB_MAINT_HEADER_OFFSET +
			 ZZUSB_CMD_SIZE);
	uint8_t *shared_data =
		(uint8_t *)USB_BLOCK_STORAGE_ADDRESS + ZZUSB_MAINT_DATA_OFFSET;
	uint32_t data_length;
	uint32_t actual_length;
	uint32_t request_id;
	uint32_t request_epoch;
	uint16_t command;
	uint16_t result;
	int request_matches;

	Xil_DCacheInvalidateRange((u32)shared_cmd, ZZUSB_V2_HEADER_SIZE);
	__asm__ __volatile__("dsb" ::: "memory");
	if (be16(&shared_cmd->status) != ZZUSB_STATUS_PENDING)
		return;

	memcpy(&usb_proxy_maint_cmd_snapshot, (const void *)shared_cmd,
	       sizeof(usb_proxy_maint_cmd_snapshot));
	memcpy(&usb_proxy_maint_ext_snapshot, (const void *)shared_ext,
	       sizeof(usb_proxy_maint_ext_snapshot));
	request_id = be32(&usb_proxy_maint_ext_snapshot.request_id);
	request_epoch = be32(&usb_proxy_maint_ext_snapshot.controller_epoch);
	command = be16(&usb_proxy_maint_cmd_snapshot.cmd);
	data_length = be32(&usb_proxy_maint_cmd_snapshot.data_length);

	result = zzusb_validate_command(
		&usb_proxy_maint_cmd_snapshot, &usb_proxy_maint_ext_snapshot, 1,
		usb_proxy_get_controller_epoch());
	if (result == ZZUSB_STATUS_OK &&
	    command != ZZUSB_CMD_QUERY_CAPS &&
	    command != ZZUSB_CMD_ISO_QUEUE &&
	    command != ZZUSB_CMD_ISO_REAP &&
	    command != ZZUSB_CMD_ISO_STOP)
		result = ZZUSB_STATUS_UNSUPPORTED;
	if (result == ZZUSB_STATUS_OK && data_length > ZZUSB_MAINT_DATA_MAX)
		result = ZZUSB_STATUS_BADPARAM;
	if (result == ZZUSB_STATUS_OK && data_length != 0 &&
	    command == ZZUSB_CMD_ISO_QUEUE) {
		Xil_DCacheInvalidateRange((u32)shared_data, data_length);
		__asm__ __volatile__("dsb" ::: "memory");
		memcpy(usb_proxy_maint_data_snapshot, shared_data, data_length);
	}
	if (result == ZZUSB_STATUS_OK)
		result = usb_proxy_handle_command(
			&usb_proxy_maint_cmd_snapshot, &usb_proxy_maint_ext_snapshot,
			usb_proxy_maint_data_snapshot, 1);

	actual_length = be32(&usb_proxy_maint_cmd_snapshot.actual_length);
	if (actual_length > ZZUSB_MAINT_DATA_MAX) {
		actual_length = 0;
		put_be32(&usb_proxy_maint_cmd_snapshot.actual_length, 0);
		result = ZZUSB_STATUS_OVERRUN;
	}

	Xil_DCacheInvalidateRange((u32)shared_cmd, ZZUSB_V2_HEADER_SIZE);
	__asm__ __volatile__("dsb" ::: "memory");
	request_matches = usb_proxy_request_matches(
		shared_cmd, shared_ext, &usb_proxy_maint_cmd_snapshot,
		request_id, request_epoch, 1);
	if (!request_matches) {
		usb_proxy_note_late_completion(
			&usb_proxy_maint_cmd_snapshot, &usb_proxy_maint_ext_snapshot,
			1);
		usb_proxy_advance_controller_epoch();
		return;
	}

	if (result == ZZUSB_STATUS_OK && actual_length != 0 &&
	    command == ZZUSB_CMD_ISO_REAP) {
		memcpy(shared_data, usb_proxy_maint_data_snapshot, actual_length);
		Xil_DCacheFlushRange((u32)shared_data, actual_length);
	}
	put_be16(&usb_proxy_maint_cmd_snapshot.status, result);
	memcpy((void *)shared_cmd, &usb_proxy_maint_cmd_snapshot,
	       sizeof(usb_proxy_maint_cmd_snapshot));
	memcpy((void *)shared_ext, &usb_proxy_maint_ext_snapshot,
	       sizeof(usb_proxy_maint_ext_snapshot));
	Xil_DCacheFlushRange((u32)shared_cmd, ZZUSB_V2_HEADER_SIZE);
	__asm__ __volatile__("dsb" ::: "memory");
}
static uint32_t sd_storage_read_block = 0;
static uint32_t sd_storage_write_block = 0;

#define ETH_IRQ_REPEAT_INTERVAL_TICKS \
	((COUNTS_PER_SECOND + 1999U) / 2000U)

// ethernet state
uint16_t ethernet_send_result = 0;
int interrupt_enabled_ethernet = 0;
static struct ethernet_irq_throttle eth_irq_throttle;

static uint32_t sdk_diag_last_reg_write_addr = 0;
static uint32_t sdk_diag_last_reg_write_raw_addr = 0;
static uint32_t sdk_diag_last_reg_write_data = 0;
static uint32_t sdk_diag_last_reg_write_ds = 0;
static uint32_t sdk_diag_doorbell_count = 0;
static uint32_t sdk_diag_irq_ack_count = 0;
static uint32_t sdk_diag_task_count = 0;
static volatile uint32_t sdk_mailbox_register_events = 0;

#define SDK_MAILBOX_EVENT_DOORBELL 1U
#define SDK_MAILBOX_EVENT_IRQ_ACK  2U
#define SDK_MAILBOX_EVENT_IRQ_ENABLE 4U
#define SDK_MAILBOX_EVENT_IRQ_DISABLE 8U

/*
 * Mailbox scan triggers. The request ring is read by sdk_mailbox_task from
 * three places in the main loop: a register event (IRQ ack and so on), every
 * 256th idle pass, and an idle pass that finds MAILBOX_POLL_DEADLINE_US
 * microseconds have passed since the last scan of any trigger. Every scan
 * restarts the deadline, so events and the periodic scan do not add deadline
 * scans. Idle passes are those with no Zorro read or write in service.
 *
 * MAILBOX_POLL_DEADLINE_US is on by default at 250. Override it at build time,
 * for example EXTRA_CFLAGS='-DMAILBOX_POLL_DEADLINE_US=500', or set it to 0
 * (-DMAILBOX_POLL_DEADLINE_US=0) to drop the deadline scan and keep only the
 * events and the every-256th-idle-pass scan.
 */
/* How often the service loop's housekeeping runs (see hk_last_run). */
#ifndef ZORRO_HK_US
#define ZORRO_HK_US 50
#endif
#define ZORRO_HK_TICKS (((uint64_t)ZORRO_HK_US * COUNTS_PER_SECOND) / 1000000U)

#ifndef MAILBOX_POLL_DEADLINE_US
#define MAILBOX_POLL_DEADLINE_US 250
#endif
#if MAILBOX_POLL_DEADLINE_US < 0
#error "MAILBOX_POLL_DEADLINE_US must be 0 (off) or a positive microsecond count"
#endif
#if MAILBOX_POLL_DEADLINE_US > 0
#define MAILBOX_POLL_DEADLINE_TICKS \
	(((uint64_t)MAILBOX_POLL_DEADLINE_US * COUNTS_PER_SECOND) / 1000000U)
#define SDK_MAILBOX_TASK() do { \
	sdk_mailbox_last_scan = module_now; \
	sdk_mailbox_task(); \
} while (0)
#else
#define SDK_MAILBOX_TASK() sdk_mailbox_task()
#endif

// usb state
// Protocol: 0 = idle/error, 0xFFFF = busy (transfer in progress), other = success (blocks transferred)
#define USB_STATUS_BUSY 0xFFFF
uint16_t usb_status = 0;
uint16_t usb_proxy_status = 0;
uint32_t usb_read_write_num_blocks = 1;
static volatile int usb_read_pending = 0;
static volatile int usb_write_pending = 0;

#define SD_STATUS_BUSY 0xFFFF
uint16_t sd_status = 0;
uint32_t sd_read_write_num_blocks = 1;
static volatile int sd_read_pending = 0;
static volatile int sd_write_pending = 0;

uint16_t sd_boot_status = 0;
static uint16_t sd_boot_pending;
static int config_file_pending;
static uint16_t config_file_status = ZZ_CONFIG_FILE_IDLE;
static uint32_t config_file_len;

/* Firmware-file push state (REG_ZZ_FWUP_*). Same BUSY-then-result
 * protocol as the SD block path: writing REG_ZZ_FWUP_CMD sets
 * fwup_pending + fwup_status = 0xFFFF; the main loop stages the command
 * and queues it on core 1 (inline only when core 1 is unavailable), and
 * the result goes to REG_ZZ_FWUP_STATUS and the status mirror once the
 * job retires. */
#define FWUP_STATUS_BUSY 0xFFFF
static uint16_t fwup_status = 0;
static uint16_t fwup_pending_cmd = 0;
static uint32_t fwup_pending_len = 0;
/* The CRC taken from REG_ZZ_FWUP_CRC_* when the command was written. */
static int fwup_pending_has_crc = 0;
static uint32_t fwup_pending_crc = 0;
static volatile int fwup_pending = 0;
/* The pending command's bytes are already copied out of the shared
 * buffer, which may hold another client's data by the next pass. */
static int fwup_staged = 0;

static struct host_reboot host_reboot_request;

/* The Amiga polls these status registers after its command write. Keep
 * answering the bus while core 1 owns the card. */
static void sd_aux_poll(void)
{
	if (sd_card_core1_owned())
		return;
	if (config_file_pending) {
		uint16_t status = zz_config_read_raw(
			(void *)USB_BLOCK_STORAGE_ADDRESS,
			ZZ_CONFIG_MAX_SIZE - 1, &config_file_len);

		Xil_DCacheFlushRange((UINTPTR)USB_BLOCK_STORAGE_ADDRESS,
				     ZZ_CONFIG_MAX_SIZE);
		config_file_status = status;
		config_file_pending = 0;
	}
	if (sd_boot_pending != 0U) {
		uint32_t cmd = sd_boot_pending & 0xFU;
		uint16_t status;

		if (cmd == 1U) {
			status = sd_boot_get_info((void *)USB_BLOCK_STORAGE_ADDRESS);
			Xil_DCacheFlushRange((UINTPTR)USB_BLOCK_STORAGE_ADDRESS,
					     24u * 1024u);
		} else {
			/* LOADFS streams a 16 KiB slice through the shared buffer. */
			uint32_t chunk_offset = (sd_boot_pending >> 4) * (16u * 1024u);
			uint32_t fs_size = 0U;

			status = sd_boot_load_fs_chunk(cmd - 2U, chunk_offset,
			                             16u * 1024u,
			                             (void *)USB_BLOCK_STORAGE_ADDRESS,
			                             &fs_size);
			Xil_DCacheFlushRange((UINTPTR)USB_BLOCK_STORAGE_ADDRESS,
					     16u * 1024u);
		}
		sd_boot_status = status;
		sd_boot_pending = 0U;
	}
}

/* Reset the Zynq PS so the BootROM and FSBL reload the SD card image. */
static void __attribute__((noreturn)) host_reboot_reset_ps(void)
{
	/* No interrupt may run once the reset is armed. */
	__asm__ volatile("cpsid if" ::: "memory");
	*(volatile uint32_t *)0xF8000008U = 0x0000DF0DU; /* SLCR unlock */
	*(volatile uint32_t *)0xF8000200U = 1U; /* PSS_RST_CTRL: soft reset */
	__asm__ volatile("dsb" ::: "memory");
	for (;;)
		__asm__ volatile("wfi");
}

static void host_reboot_step(int audio_scene_busy)
{
	XTime now;

	if (host_reboot_request.phase == HOST_REBOOT_IDLE)
		return;
	XTime_GetTime(&now);
	switch (host_reboot_poll(&host_reboot_request,
			(uint32_t)(now / (COUNTS_PER_SECOND / 1000U)),
			sd_read_pending || sd_write_pending || fwup_pending ||
			sd_boot_pending || config_file_pending ||
			sd_card_core1_owned() || audio_scene_busy)) {
	case HOST_REBOOT_START_DRAIN:
		printf("[boot] reboot requested by host\r\n");
		break;
	case HOST_REBOOT_STORAGE_IDLE:
		fw_update_reset(); /* drops an unfinished push transfer */
		break;
	case HOST_REBOOT_STORAGE_TIMEOUT:
		printf("[boot] reboot: SD work still pending after 3 s\r\n");
		break;
	case HOST_REBOOT_RESET_PS:
		host_reboot_reset_ps();
	case HOST_REBOOT_NONE:
		break;
	}
}

static void fwup_publish(uint16_t result) {
	fwup_status = result;
	fw_update_publish_status((volatile uint8_t *)
		(BOOT_ROM_ADDRESS + BOOT_ROM_FWUP_MIRROR_OFFSET), result);
}

/* During an Amiga reset, drain SD jobs before touching FatFs or tearing
 * down the task queue. One SD write measured 0.72 s; cap the reset wait
 * at 3 s. Live register handlers leave their commands pending instead. */
#define SD_CARD_WAIT_SPINS 30000u /* x 100 us */
static int sd_card_wait_idle(void) {
	uint32_t spins;

	for (spins = 0; sd_card_core1_owned() && spins < SD_CARD_WAIT_SPINS;
	     spins++) {
		/* Harvests the finished job, which retires it. */
		scheduler_core0_poll(1, 1);
		zzapp_core0_poll();
		if (sd_card_core1_owned())
			usleep(100);
	}
	if (sd_card_core1_owned()) {
		printf("[SD] core-1 job still running after 3 s\n");
		return 0;
	}
	return 1;
}

/* Core 1 serializes on-demand module loads with block-store jobs in its
 * worker. Core-0 probes require FatFs to be idle. */
static int zzm_storage_idle(void)
{
	return smp_cpu_id() == 1 ? !fw_update_busy() : !sd_card_core1_owned();
}

static void zzm_configure_v3_capabilities(void)
{
	const zzm_minigl_boot_caps_t *graphics = zzm_minigl_boot_caps();
	zzm_v3_capabilities_t caps;

	memset(&caps, 0, sizeof(caps));
	caps.image_flags = ZZM_IMAGE_NEEDS_CORE1 |
		ZZM_IMAGE_NEEDS_HOST_VISIBLE | ZZM_IMAGE_NEEDS_VFP_NEON;
	caps.wire_version = MW_SERVICE_WIRE_VER;
	caps.transport_descriptor_major = MW_TRANSPORT_DESCRIPTOR_VERSION;
	caps.host_window_layout_major = ZZM_HOST_WINDOW_LAYOUT_MAJOR;
	if (graphics && graphics->has_rasterix_ef) {
		caps.image_flags |= ZZM_IMAGE_NEEDS_RASTERIX_EF |
			ZZM_IMAGE_NEEDS_PL330;
		caps.rasterix_csr_abi_major = graphics->rasterix_csr_abi >> 16;
		caps.rasterix_csr_abi_minor = graphics->rasterix_csr_abi & 0xffffU;
	}
	zzm_loader_set_v3_capabilities(&caps);
}
// debug things like individual reads/writes, greatly slowing the system down
uint32_t debug_lowlevel = 0;

// audio state (ZZ9000AX)
static int audio_buffer_collision = 0;
static uint32_t audio_scale = 48000/50;
static uint32_t audio_offset = 0;
static int adau_enabled = 0;
int interrupt_enabled_vblank = 0;

enum amiga_reset_mode {
	AMIGA_RESET_FAST = 0,
	AMIGA_RESET_INIT_MEDIA = 1,
};

void handle_amiga_reset(enum amiga_reset_mode mode);

static void reset_storage_request_state() {
	usb_status = 0;
	usb_read_write_num_blocks = 1;
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
	usb_read_pending = 0;
	usb_write_pending = 0;
#endif
	usb_proxy_pending = 0;
	usb_proxy_pending_v2 = 0;
	usb_proxy_status = 0;

	sd_status = 0;
	sd_read_write_num_blocks = 1;
	sd_read_pending = 0;
	sd_write_pending = 0;
	sd_boot_status = 0;
	sd_boot_pending = 0U;
	config_file_pending = 0;
	config_file_status = ZZ_CONFIG_FILE_IDLE;
	config_file_len = 0;

	fw_update_reset();
	zz_config_save_reset();
	host_reboot_disarm(&host_reboot_request);
	fwup_status = 0;
	fwup_pending = 0;
	fwup_staged = 0;
	fwup_pending_cmd = 0;
	fwup_pending_len = 0;
	fwup_pending_has_crc = 0;
	fwup_pending_crc = 0;
}

static void init_storage_services() {
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
	usb_storage_available = zz_usb_init();
#else
	/* Keep the EHCI host initialized for the Poseidon proxy, but do not
	 * scan or expose the old USB mass-storage block device path. SD HDF
	 * boot is the supported autoboot storage path now. */
	zz_usb_host_init();
	usb_storage_available = 0;
	printf("[USB] legacy block storage disabled; using proxy/SD paths only.\r\n");
#endif

	// sd card
	sd_storage_available_flag = (sd_storage_init() == 0) ? 1 : 0;
	if (sd_storage_available_flag) {
		fw_update_cleanup_backups();
		sd_boot_init();
	}
}

static uint8_t *aar_window_copy_card_ptr(uint32_t address)
{
	return (uint8_t *)(uintptr_t)address;
}

typedef char z2_gfxdata_must_fit_template_scratch[
	(sizeof(struct GFXData) <= 0x00010000U) ? 1 : -1];

static int reserve_host_control_ranges(void)
{
#define RESERVE_HOST_CONTROL_RANGE(address, size) \
	&& surface_allocator_reserve((address), (size)) == 0
	return 1 Z3_HOST_CONTROL_RANGES(RESERVE_HOST_CONTROL_RANGE);
#undef RESERVE_HOST_CONTROL_RANGE
}

static void apply_aperture_framebuffer_limit(void)
{
	if ((sdk_aperture_runtime_flags() & SDK_APERTURE_FLAG_VALID) != 0U)
		set_fb_limit((uint8_t *)(uintptr_t)
			(FRAMEBUFFER_ADDRESS + sdk_aperture_framebuffer_size()));
	else
		/* RTG rect ops target P96 VRAM and firmware-allocated
		 * off-screen surfaces alike. */
		set_fb_limit((uint8_t *)(uintptr_t)HOST_VISIBLE_HEAP_END);
}

static void clear_runtime_gfxdata(void)
{
	u32 gfxdata = sdk_aperture_gfxdata_address(Z3_SCRATCH_ADDR);

	if (gfxdata != 0U)
		memset((void *)(uintptr_t)gfxdata, 0, sizeof(struct GFXData));
}

static void activate_aperture_layout_if_acknowledged(void)
{
	u32 aperture_flags = sdk_aperture_runtime_flags();

	if ((aperture_flags & SDK_APERTURE_FLAG_VALID) != 0U &&
	    (aperture_flags & SDK_APERTURE_FLAG_ACKED) == 0U &&
	    mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG6) ==
		MNTZORRO_APERTURE_ACK_STATUS &&
	    sdk_aperture_runtime_ack()) {
		apply_aperture_framebuffer_limit();
		sdk_mailbox_publish_after_aperture_ack();
	}
}

static uint8_t amiga_boot_reset_pass = 1;

/* ADAU write count when the last handle_amiga_reset() pass finished. */
static uint32_t adau_writes_after_reset_pass;

/* Capture-window request from either the dedicated registers or the
 * 2.9.0 CARD_FEATURE_VIDEOCAP_GEOMETRY sequence. 0/0 restores the
 * automatic window; an invalid pair is rejected without touching the
 * applied geometry. */
static void set_videocap_geometry(uint16_t width, uint16_t height)
{
	if (video_set_videocap_geometry(width, height))
		printf("[vcap] geometry: %ux%u\n",
		       (unsigned)width, (unsigned)height);
	else
		printf("[vcap] geometry rejected: %ux%u\n",
		       (unsigned)width, (unsigned)height);
}

static void print_memory_line(void)
{
	extern char _heap_start[], _heap_end[];
	uint32_t permanent = card_pool_range_free_bytes(
		&card_pool, CARD_POOL_RANGE_PERMANENT);
	uint32_t revocable = card_pool_range_free_bytes(
		&card_pool, CARD_POOL_RANGE_REVOCABLE);
	uint32_t heap_used;
	uint32_t heap_peak;

	newlib_heap_usage(&heap_used, &heap_peak);
	printf("[mem] newlib reserved=%lu break-used=%lu peak-since-boot=%lu "
	       "free=%lu; pool card-free=%lu revocable=%s:%lu\n",
	       (unsigned long)(_heap_end - _heap_start),
	       (unsigned long)heap_used, (unsigned long)heap_peak,
	       (unsigned long)((_heap_end - _heap_start) - heap_used),
	       (unsigned long)(permanent + revocable),
	       card_pool_has_lent(&card_pool) ? "open" : "fast-ram",
	       (unsigned long)revocable);
}

/*
 * Fast RAM changes the ARM's ownership of the revocable pool tail. A new
 * firmware must never advertise the 0x2fe00000 landing zone to an older
 * bitstream that still decodes a different address, even when configuration
 * requests it. REG7 is zero on older/Z2 variants, so this is fail closed.
 */
static int fastram_can_advertise(void)
{
	return zz_config_fastram_advertise() &&
	       (mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG7) &
	        MNTZORRO_CAP_Z3_FASTRAM_DDR_2FE00000) != 0U;
}

/* The card's status word and whether the Amiga is waiting for an answer, for
 * the blit queue (blit_queue.h). */
static uint32_t zorro_status_read(void)
{
	return mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG3);
}

static int zorro_request_pending(void)
{
	return (zorro_status_read() & ((1U << 31) | (1U << 30))) != 0U;
}

/* An image animation PRESENT that core 1 has or had: posting its completion
 * copies the frame into the P96 PIP source bitmap (sdk_mailbox.c). */
static int pip_present_task_queued(void)
{
	const taskq_t *q = &scheduler_shared()->queue;

	for (unsigned slot = 0; slot < TASKQ_CAPACITY; slot++) {
		if (q->descs[slot].state != TASK_FREE &&
		    q->descs[slot].opcode ==
		    SDK_OP_IMAGE_ANIMATION_FRAME_PRESENT)
			return 1;
	}
	return 0;
}

/* What the PS last wrote to REG6, which it cannot read back. */
static uint32_t mntzorro_ctrl6;

static void mntzorro_ctrl6_set(uint32_t bit, int on)
{
	if (on)
		mntzorro_ctrl6 |= bit;
	else
		mntzorro_ctrl6 &= ~bit;
	mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG6, mntzorro_ctrl6);
}

/* Zorro III bus level (enum zz_z3_write). The bitstream starts on the safe
 * path; without both write paths the bits and the key stay off. */
static uint16_t z3_write_level = ZZ_Z3_WRITE_SAFE;

static int z3_write_supported(void)
{
	return (mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG7) &
	        MNTZORRO_CAP_Z3_WRITE_PATHS) != 0U;
}

/* A REG_ZZ_Z3_WRITE value: a level, or the diagnostic form that sets the
 * fabric's three bits one by one (docs/zorro-bus-probe.md). */
static void z3_write_set(uint16_t value)
{
	uint32_t reg7 = mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG7);
	uint32_t bits = 0U;
	uint8_t path;
	uint16_t level;

	if (!zz_z3_write_select(value,
				(reg7 & MNTZORRO_CAP_Z3_WRITE_PATHS) != 0U,
				(reg7 & MNTZORRO_CAP_Z3_EARLY) != 0U,
				&path, &level))
		return;
	if ((path & ZZ_Z3_PATH_FAST) != 0U)
		bits |= MNTZORRO_CTRL6_Z3_WRITE_FAST;
	if ((path & ZZ_Z3_PATH_EARLY) != 0U)
		bits |= MNTZORRO_CTRL6_Z3_WRITE_EARLY;
	if ((path & ZZ_Z3_PATH_READ_AHEAD) != 0U)
		bits |= MNTZORRO_CTRL6_Z3_READ_AHEAD;
	/* One write, so the fabric never sees a mix of two levels. */
	mntzorro_ctrl6 = (mntzorro_ctrl6 &
		~(MNTZORRO_CTRL6_Z3_WRITE_FAST | MNTZORRO_CTRL6_Z3_WRITE_EARLY |
		  MNTZORRO_CTRL6_Z3_READ_AHEAD)) | bits;
	mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG6, mntzorro_ctrl6);
	z3_write_level = level;
}

static uint16_t z3_write_query(uint16_t *present)
{
	*present = z3_write_supported() ? 1U : 0U;
	return z3_write_level;
}

static void fastram_set_advertisement(int enabled)
{
	mntzorro_ctrl6_set(MNTZORRO_CTRL6_FASTRAM_READY, enabled);
	/* REG6 reads the aperture ACK, not the gate. A Zorro III bitstream
	 * without the current Fast RAM capability cannot prove that it
	 * withheld the Fast RAM PIC. Do not enable software reboot on it. */
	host_reboot_set_fastram_gate(&host_reboot_request,
		enabled ||
		((mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG3) & (1UL << 25)) &&
		 !(mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG7) &
		   MNTZORRO_CAP_Z3_FASTRAM_DDR_2FE00000)));
}

/* MiniGL's module reset has its own deadline. Pool safety polls the published
 * RasterIX fence directly, so reclamation does not depend on that reply. */
#define MINIGL_RESET_BUDGET_MS 150
#define MINIGL_FENCE_WAIT_MS 100

static int mgl_reset_posted;
static XTime mgl_reset_mark;

static int fastram_can_lend_to_amiga(void)
{
	return fastram_can_advertise() && card_pool_can_lend_to_amiga(&card_pool);
}


static void take_back_lent_card_pool(void)
{
	scheduler_quiesce_for_reset();
	if (scheduler_core1_clean_dcache() != 0)
		core1_cold_restart();
	card_pool_take_back_lent(&card_pool);
	Xil_DCacheFlush();
}

static void finish_amiga_reset_pool(void)
{
	card_pool_finish_amiga_reset(&card_pool,
		sdk_aperture_runtime_is_zorro3(), fastram_can_lend_to_amiga());
	print_memory_line();
}

static int rasterix_fence_snapshot(void *context, uint32_t *address,
	uint32_t *sequence)
{
	(void)context;
	return zzm_minigl_fence_snapshot(address, sequence);
}

static uint16_t rasterix_fence_read(void *context, uint32_t address)
{
	(void)context;
	Xil_DCacheInvalidateRange((INTPTR)address, sizeof(uint16_t));
	return *(volatile uint16_t *)(uintptr_t)address;
}

static int rasterix_fence_engine_idle(void *context)
{
	(void)context;
	return zzm_minigl_rasterix_idle();
}

static uint32_t rasterix_fence_clock_ms(void *context)
{
	XTime now;

	(void)context;
	XTime_GetTime(&now);
	return (uint32_t)((uint64_t)now / (COUNTS_PER_SECOND / 1000U));
}

static void rasterix_fence_sleep(void *context, uint32_t milliseconds)
{
	(void)context;
	usleep(milliseconds * 1000U);
}

static void rasterix_fence_forget(void *context)
{
	(void)context;
	zzm_minigl_forget_fence();
}

static void protect_rasterix_card_pool(void)
{
	static const rasterix_fence_guard_hooks_t hooks = {
		.snapshot = rasterix_fence_snapshot,
		.read_fence = rasterix_fence_read,
		.engine_idle = rasterix_fence_engine_idle,
		.clock_ms = rasterix_fence_clock_ms,
		.sleep_ms = rasterix_fence_sleep,
		.forget = rasterix_fence_forget,
	};

	rasterix_fence_guard_pool(&card_pool, zzm_minigl_rasterix_active(), &hooks,
		MINIGL_FENCE_WAIT_MS);
}

static int mgl_reset_elapsed_ms(void)
{
	XTime now;
	uint64_t ms;

	XTime_GetTime(&now);
	ms = (uint64_t)(now - mgl_reset_mark) / (COUNTS_PER_SECOND / 1000U);
	return ms > 1000000ULL ? 1000000 : (int)ms;
}

static void minigl_reset_abort(void)
{
	/* A running core 1 is cold-restarted, and the restart aborts the module
	 * while that core is halted. Aborting again here would race the
	 * restarted worker, so only a core 1 that is not running leaves it to
	 * this core. */
	if (!scheduler_core1_available())
		zzm_minigl_abort_reset();
	scheduler_cancel_minigl_reset();
	mgl_reset_posted = 0;
}

static void minigl_reset_poll(void)
{
	taskq_shared_t *sh;
	sched_minigl_reset_phase_t phase;

	if (!mgl_reset_posted)
		return;
	sh = scheduler_shared();
	phase = sched_minigl_reset_phase(scheduler_core1_available(), 1,
	                                 sh->minigl_reset_ack,
	                                 mgl_reset_elapsed_ms(),
	                                 MINIGL_RESET_BUDGET_MS);
	if (phase == SCHED_MINIGL_RESET_ACKED) {
		mgl_reset_posted = 0;
	} else if (phase == SCHED_MINIGL_RESET_ABORT) {
		minigl_reset_abort();
	}
}

static void minigl_begin_amiga_reset(void)
{
	sched_minigl_reset_phase_t phase;
	uint32_t ack = 0U;
	zzapp_on_amiga_reset();
	sdk_mailbox_begin_amiga_reset();

	if (scheduler_core1_available() && zzm_minigl_worker_registered()) {
		scheduler_request_minigl_reset();
		mgl_reset_posted = 1;
		XTime_GetTime(&mgl_reset_mark);
		ack = scheduler_shared()->minigl_reset_ack;
	}
	handle_amiga_reset(AMIGA_RESET_FAST);
	sdk_mailbox_minigl_reset_release_all();
	phase = sched_minigl_reset_phase(scheduler_core1_available(),
	                                 mgl_reset_posted, ack, 0,
	                                 MINIGL_RESET_BUDGET_MS);
	if (phase == SCHED_MINIGL_RESET_LOCAL)
		minigl_reset_abort();
	else if (phase == SCHED_MINIGL_RESET_ACKED) {
		mgl_reset_posted = 0;
	} else if (phase == SCHED_MINIGL_RESET_ABORT)
		minigl_reset_abort();
}

/* Pulse the ADAU1701 RESET. */
static void audio_dsp_pulse_reset(void)
{
	mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG5, 8 | 0);
	// Hold RESET low long enough for the Audio card RC filter.
	usleep(1000);
	mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG5, 8 | 4);
	mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG5, 0);
}

/* Set while a runtime DSP reload has not completed. The watch retries it,
 * backing off from 1 s to 32 s so a dead chip costs little core-0 time;
 * an Amiga reset reloads the DSP itself and clears it. */
static int adau_recovery_pending;
static uint32_t adau_watch_interval_s = 1U;

/* Once a second, check that the ADAU1701 still runs its program. A glitch
 * on its RESET line (e.g. hot-plugging an audio jack) leaves it at
 * power-on defaults with every output silent; reload it then instead of
 * waiting for an Amiga reset. The reset before the reload silences a
 * running chip too, so a check that fails is repeated once and only two
 * failures in a row count. Runs only while no scene commit, save or
 * bench session is in flight, so the reapply starts from a settled state.
 * The reload reprograms the DSP only: the FPGA formatters and every
 * client-visible audio state keep running. */
static void audio_dsp_watch(void)
{
	static XTime last_check;
	XTime now;

	if ((!adau_enabled && !adau_recovery_pending) ||
			!audio_scene_quiescent())
		return;
	XTime_GetTime(&now);
	if (now - last_check <
			(XTime)adau_watch_interval_s * COUNTS_PER_SECOND)
		return;
	last_check = now;
	if (!adau_recovery_pending) {
		if (audio_adau_core_running())
			return;
		if (audio_adau_core_running()) {
			printf("[audio] DSP check failed once; "
			       "the program is running\n");
			return;
		}
		printf("[audio] DSP lost its program: reloading\n");
		adau_recovery_pending = 1;
	}

	audio_dsp_pulse_reset();
	adau_enabled = audio_adau_reload();
	audio_set_codec_present(adau_enabled);
	if (adau_enabled && audio_scene_reapply_after_dsp_reload() == 0) {
		adau_recovery_pending = 0;
		adau_watch_interval_s = 1U;
		printf("[audio] DSP reloaded\n");
		return;
	}
	if (adau_watch_interval_s < 32U)
		adau_watch_interval_s *= 2U;
	printf("[audio] DSP reload failed; retrying in %lu s\n",
	       (unsigned long)adau_watch_interval_s);
}

void handle_amiga_reset(enum amiga_reset_mode mode) {
	/* amiga_boot_reset_pass is consumed by the Fast-RAM step below. */
	const int boot_pass = amiga_boot_reset_pass;
	/* Drawing after the acknowledge is off until the next driver asks for
	 * it. The service loop empties the queue before it looks for a reset,
	 * so nothing is left that could be drawn into released memory. */
	blitter_async_reset();
	sdk_mailbox_begin_amiga_reset();

	/* A FWUP or block-store job on core 1 may still own FatFs and the SD
	 * card; the Fast-RAM re-read and the storage reset below use both,
	 * and the mailbox quiesce would cut a long SD write short. A job stuck
	 * past the wait means core 1 is wedged in the SD driver: stop it now,
	 * as the reset's own quiesce would, before core 0 touches the card. */
	if (!sd_card_wait_idle()) {
		scheduler_quiesce_for_reset();
		fw_update_forget_queued();
		block_store_jobs_forget();
	}
	/* Fast-Ram gate (fast-ram-cfg KTD4): close the gate the moment a
	 * reset is detected -- the fail-safe presentation -- then rederive
	 * the decision from the SD file with the same bounded, fail-closed
	 * loader as cold boot and reopen only on an enabling outcome. The
	 * RTL retains the gate across a warm reset and restarts autoconfig
	 * once reset releases, so this runs before any other reset work
	 * and before the banner. ZZTop saves travel the FWUP file-push
	 * path, so the file (not stale parsed state) is the authority; a
	 * warm reboot therefore applies a saved fast_ram change, and a
	 * failed or too-slow re-read boots without Fast RAM. */
	fastram_set_advertisement(0);
	/* Stop new module submissions before sampling its last committed fence.
	 * The direct poll below then covers a RasterIX fetch that outlives the
	 * worker, including the cold-restart safety path in the quiesce. */
	scheduler_quiesce_for_reset();
	/* Codec lease decoders hold pool memory, some of it possibly in the lent
	 * fast-RAM window taken back below: free it while the gate is closed and
	 * the window is still the card's. The leases themselves are dropped by
	 * sdk_mailbox_init() further down. */
	audio_fabric_codec_reset_quiesce();
	protect_rasterix_card_pool();
	/* Card pool range B is the fast-RAM window, lent to the ARM while fast
	 * RAM is not advertised. Take it back before the gate can reopen.
	 * Core 1 goes first: the quiesce stops any task still writing a block
	 * in the window, and core 1 cleans and invalidates its own L1. A core
	 * 1 that faulted (possibly holding the pool lock) or does not answer
	 * is cold-restarted instead, which also frees that lock, so the
	 * take-back below cannot spin on it. Core 0 then writes back and
	 * invalidates L1 and L2, so no dirty line for the window can reach
	 * DDR once the Amiga owns it. Skipped when the window was not lent,
	 * which keeps a fast-RAM board's reset as quick as before. */
	if (card_pool_has_lent(&card_pool))
		take_back_lent_card_pool();
	/* Cold boot reaches this handler right after main() decided the
	 * gate: as media init normally, and as a FAST reset in the
	 * ZZ9000_SKIP_INITIAL_MEDIA_INIT build where no volume is ever
	 * registered. Only a genuine later warm reset re-reads the file
	 * (through sd_storage's live volume -- a private remount would
	 * break every later SD user); the boot-pass call keeps main()'s
	 * decision instead of failing closed on an unmounted card. */
	if (mode != AMIGA_RESET_INIT_MEDIA && !amiga_boot_reset_pass)
		zz_config_fastram_reload_warm(ZZ_CONFIG_FASTRAM_DEADLINE_MS);
	amiga_boot_reset_pass = 0;
	fastram_set_advertisement(fastram_can_lend_to_amiga());

	/* The boot pass initialises card services; it is not an Amiga reset.
	 * A real reset finds the audio DSP exactly as the previous pass left
	 * it when nothing has written to it since (typically the reset right
	 * after power-on, before any host driver runs): a Zorro reset does not
	 * touch the audio path in the RTL. Keep it instead of reloading the
	 * program and scene a second time. */
	int keep_dsp = !boot_pass && adau_enabled &&
	               audio_adau_write_count() ==
	               adau_writes_after_reset_pass;
	const char *audio_dsp_reset_message = "";

	if (keep_dsp && !audio_adau_core_running()) {
		keep_dsp = 0;
		audio_dsp_reset_message =
			" (audio DSP lost its program: reloading)";
	}

	if (boot_pass) {
		printf("    _______________   ___   ___   ___  \n");
		printf("   |___  /___  / _ \\ / _ \\ / _ \\ / _ \\ \n");
		printf("      / /   / / (_) | | | | | | | | | |\n");
		printf("     / /   / / \\__, | | | | | | | | |\n");
		printf("    / /__ / /__  / /| |_| | |_| | |_| |\n");
		printf("   /_____/_____|/_/  \\___/ \\___/ \\___/ \n\n");
		printf("[boot] card services init (%s)\r\n",
		       mode == AMIGA_RESET_INIT_MEDIA ? "media" : "no media");
	} else {
		printf("[reset] Amiga reset%s\r\n",
		       keep_dsp ? " (audio DSP unchanged: kept)" :
		       audio_dsp_reset_message);
	}

	video_reset();

	// stop audio
	audio_set_tx_buffer((uint8_t*)AUDIO_TX_BUFFER_ADDRESS);
	audio_silence();
	audio_set_rx_buffer((uint8_t*)AUDIO_RX_BUFFER_ADDRESS);

	reset_storage_request_state();
	/*
	 * A warm Amiga reset abandons every host-owned USB request. Retire
	 * persistent EHCI work before a rebooted driver can negotiate, and
	 * move the epoch fence so no pre-reset completion can match it.
	 */
	usb_proxy_advance_controller_epoch();
	if (mode == AMIGA_RESET_INIT_MEDIA) {
		init_storage_services();
	}

	// ethernet
	ethernet_reset_for_amiga();
	ethernet_send_result = 0;
	ethernet_irq_throttle_reset(&eth_irq_throttle);
	interrupt_enabled_ethernet = 0;
	audio_set_interrupt_mask(0);
	interrupt_enabled_vblank = 0;

	// Drop all host-visible allocations; P96 and SDK clients re-allocate.
	surface_allocator_init(HOST_VISIBLE_HEAP_ADDRESS, HOST_VISIBLE_HEAP_SIZE);
	if (!reserve_host_control_ranges() || !video_videocap_backing_reserve())
		printf("[video] host-control or videocap backing unavailable after reset\n");
	// the app runtime's event block lived in it too
	(void)zzapp_xport_events_init();
	// the overlay shadows lived in that heap: drop the overlay too
	overlay_amiga_reset(video_state);

	/* The generation-2 Z2 command block is host-visible template scratch and
	 * must be acknowledged again after every Amiga reset. Z3 keeps its fixed
	 * command block. */
	sdk_aperture_runtime_init(MNTZORRO_REG7_APERTURE_SIZE(
			mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG7)),
		(mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG3) & (1UL << 25)) != 0U);
	/* A new Amiga session must not read the previous session's CLUT. */
	sdk_palette_reset();
	apply_aperture_framebuffer_limit();
	clear_runtime_gfxdata();
	/* The alloc-clear protocol handshake is driver-init state: a warm
	 * reboot re-runs InitCard, so drop the latch until the new driver
	 * generation announces itself again. */
	alloc_clear_protocol_v2 = 0;

	// clear audio buffer on reset
	memset((void*)AUDIO_TX_BUFFER_ADDRESS, 0, AUDIO_TX_BUFFER_SIZE);

	// FIXME test content for audio buffer
	/*int16_t* adata = (uint16_t*)(((void*)AUDIO_TX_BUFFER_ADDRESS));
	float f = 1;
	for (int i=0; i<AUDIO_TX_BUFFER_SIZE/2; i++) {
		adata[i] = (sin((float)i/200.0)*65536)*f;
		f-=0.0001;
	}*/

	if (!keep_dsp) {
		audio_dsp_pulse_reset();
		adau_enabled = audio_adau_init(1);
		audio_set_codec_present(adau_enabled);

		/* The DSP now holds power-on defaults; the control plane
		 * re-applies the active scene (R10) before the request loop
		 * below can service any owner. Cold boot reaches this through
		 * main() -> this handler, so boot and warm reset share the
		 * apply. A failed apply leaves the DSP at those defaults; one
		 * retry covers a transient write failure before owners can be
		 * serviced. */
		if (adau_enabled && audio_scene_apply_after_dsp_init() == -1) {
			printf("[scene] post-reset apply failed; DSP holds defaults\n");
			audio_scene_apply_after_dsp_init();
		}
	} else {
		/* The DSP is kept, but the formatters still have to follow the
		 * buffer pointers this pass moved back to the standard rings. A
		 * register-fed AHI session leaves their DMA on its own buffers,
		 * and audio_set_rx_buffer() holds capture off until they
		 * restart. */
		audio_init_i2s();
	}
	/* This pass reloaded the DSP or verified it running. */
	adau_recovery_pending = 0;
	adau_watch_interval_s = 1U;
	adau_writes_after_reset_pass = audio_adau_write_count();

	// clear interrupt holding amiga
	amiga_interrupt_clear(0xffffffff);

	sdk_mailbox_init();

	/* MiniGL transport is module-owned and is bound only by its successful
	 * on-demand acquire on core 1.  Reset never manufactures a descriptor. */
	sdk_diag_last_reg_write_addr = 0;
	sdk_diag_last_reg_write_raw_addr = 0;
	sdk_diag_last_reg_write_data = 0;
	sdk_diag_last_reg_write_ds = 0;
	sdk_diag_doorbell_count = 0;
	sdk_diag_irq_ack_count = 0;
	sdk_diag_task_count = 0;
	sdk_mailbox_register_events = 0;

	/* Pool reclamation stays synchronous. The direct RasterIX fence poll above
	 * either proved the last committed list complete or quarantined every
	 * MiniGL block before this reset releases ordinary allocations. */
	finish_amiga_reset_pool();
	scheduler_resume_minigl_submissions();

	// Used for testing the nonstandard VSync modes without the driver having to enable them.
	//card_feature_enabled[CARD_FEATURE_NONSTANDARD_VSYNC] = 1;
}


/* Core 0 samples these at most once per millisecond in Auto. Count actual
 * work, not an installed MiniGL worker, empty scans or status reads. */
/* SLCR REBOOT_STATUS bit 17: the BootROM sets it after a reset by the
 * CPU 0 private watchdog, the one watchdog.c arms. The bits survive every
 * reset but power-on until software clears them, so take the bit away
 * once read: it then stands for the reset before this boot only. */
static int last_reset_was_watchdog(void)
{
	uint32_t status = Xil_In32(0xF8000258U);

	if (!(status & (1U << 17)))
		return 0;
	Xil_Out32(0xF8000008U, 0x0000DF0DU);
	Xil_Out32(0xF8000258U, status & ~(1U << 17));
	Xil_Out32(0xF8000004U, 0x0000767BU);
	return 1;
}

/* The overclock is selected from cpu_clock_poll, some passes after boot.
 * Say once on the console whether it was. */
static uint8_t overclock_report_pending;

static void overclock_report(void)
{
	uint16_t present;

	(void)cpu_clock_query(&present);
	if (cpu_clock_timer_hz() > COUNTS_PER_SECOND) {
		printf("[clock] ARM CPU overclocked to %lu MHz\n",
		       (unsigned long)cpu_clock_overclock_mhz());
	} else if (!present) {
		printf("[clock] overclock not applied: CPU clock control stopped\n");
	} else if (!cpu_clock_overclock_mhz()) {
		printf("[clock] overclock not applied: this clock plan keeps 667 MHz\n");
	} else {
		return; /* still at 667 or 500 MHz on the way, or powersave */
	}
	overclock_report_pending = 0;
}

int cpu_clock_services_busy(void)
{
	taskq_shared_t *sh = scheduler_shared();
	static uint32_t previous_tasks, previous_gl, previous_requests;
	static uint32_t previous_gl_poll;
	static uint16_t previous_capture;
	uint32_t tasks = sh->tasks_on_core1;
	uint32_t gl = sh->minigl_packets_on_core1;
	uint32_t requests = sdk_mailbox_request_count();
	uint16_t capture = audio_get_rx_status();
	/* A packet drawn on the ARM can outlast the quiet period, and the packet
	 * count only moves when it ends. */
	int gl_running = scheduler_minigl_running(sh, &previous_gl_poll);
	int changed = tasks != previous_tasks || gl != previous_gl ||
		requests != previous_requests || capture != previous_capture;

	previous_tasks = tasks;
	previous_gl = gl;
	previous_requests = requests;
	previous_capture = capture;
	return changed || gl_running || taskq_has_active(&sh->queue) ||
		zzapp_rec_next_allocated(0U) < zzapp_rec_capacity() ||
		audio_fabric_ownership() != AUDIO_FABRIC_IDLE ||
		sd_card_core1_owned() || usb_proxy_async_xfer_pending();
}

/* Fetch two lines per L2 miss (double linefill) and prefetch 7 lines ahead.
 * Large screen-to-screen copies take about a quarter less time. The BSP turns
 * L2 on before main() and the setting must change with it off, so do it
 * before core 1, interrupts and DMA start. The second flush writes back lines
 * that L1 evicted into L2 between the first flush and the disable. */
#define PL310_PREFETCH_CTRL 0xF8F02F60U
#define PL310_PREFETCH_DOUBLE_LINEFILL_7 0x70000007U

static void l2_enable_double_linefill(void)
{
	Xil_L2CacheDisable();
	Xil_L2CacheFlush();
	*(volatile uint32_t *)PL310_PREFETCH_CTRL = PL310_PREFETCH_DOUBLE_LINEFILL_7;
	dsb();
	Xil_L2CacheEnable();
}

int main() {
	init_platform();
	l2_enable_double_linefill();
	core1_console_init();
	/* The BSP leaves TPIDRURO at 0, which would put thread-local
	 * variables at physical address 0x8. */
	if (cpu_tls_init(0u) != 0)
		printf("[boot] TLS image larger than its block\r\n");
	Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_DATA_ABORT_INT,
		(Xil_ExceptionHandler)arm_exception_handler_id_data_abort, NULL);
	Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_PREFETCH_ABORT_INT,
		(Xil_ExceptionHandler)arm_exception_handler_id_prefetch_abort, NULL);
	Xil_ExceptionRegisterHandler(XIL_EXCEPTION_ID_UNDEFINED_INT,
		(Xil_ExceptionHandler)arm_exception_handler_illinst, NULL);

	/* Fast-Ram advertisement (fast-ram-cfg plan, KTD1/KTD6): the RTL
	 * withholds the second Z3 autoconfig PIC (256 MiB Fast RAM) until
	 * REG6 bit 0 is set (issue #25). The gate now opens only on a
	 * successful, bounded, fail-closed ZZ9000.CFG decision, and the
	 * CFG read runs before every other boot step so the decision
	 * lands as early as possible in the race against the Amiga's
	 * autoconfig pass. Every other condition -- key absent, off,
	 * malformed, truncated, unreadable, or past the deadline -- leaves
	 * the gate closed, so the card presents without Fast RAM (the old
	 * nofast behavior) rather than advertising RAM an early
	 * accelerator probe could mark defective. On Zorro II/A500
	 * bitstreams the write is inert. */
	XTime fastram_t0, fastram_t1;
	XTime_GetTime(&fastram_t0);
	zz_config_load_fastram(ZZ_CONFIG_FASTRAM_DEADLINE_MS, 1);
	XTime_GetTime(&fastram_t1);
	fastram_set_advertisement(fastram_can_advertise());
	{
		uint64_t load_counts = (uint64_t)(fastram_t1 - fastram_t0);
		uint32_t load_ms = (uint32_t)((load_counts * 1000U) /
			COUNTS_PER_SECOND);
		/* The one bounded boot-timing report (KTD5): printed after
		 * the gate write so it cannot delay the decision, and the
		 * only UART output this path produces before the service
		 * bring-up. */
		printf("[boot] fastram: %s rtl-2fe00000=%s advertised=%s "
		       "cfg=%lums diag=%u\n",
			zz_fastram_outcome_name((enum zz_fastram_outcome)
				zz_config_get()->fastram_outcome),
			(mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG7) &
			 MNTZORRO_CAP_Z3_FASTRAM_DDR_2FE00000) ? "yes" : "no",
			fastram_can_advertise() ? "yes" : "no",
			(unsigned long)load_ms, zz_config_diag_count());
	}

	sd_activity_led_init();

	sdk_aperture_runtime_init(MNTZORRO_REG7_APERTURE_SIZE(
			mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG7)),
		(mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG3) & (1UL << 25)) != 0U);
	/* The CLUT shadow behind SDK_OP_QUERY_PALETTE starts empty. */
	sdk_palette_reset();
	/* The host-written command region must be mapped before core 1 and
	 * interrupts run. Z2 keeps its existing mailbox page. */
	sdk_mailbox_map_z2_page();

	boot_rom_init();

	disable_reset_out();

	if (zz_config_get()->mac_present) {
		// seed the MAC before ethernet_init() programs the GEM; the
		// driver can still override it later via REG_ZZ_ETH_MAC_*
		memcpy(ethernet_get_mac_address_ptr(), zz_config_get()->mac, 6);
	}

#if defined(MINIGL_RASTERIX) && MINIGL_RASTERIX
	zzm_minigl_boot_caps_init(ZZM_MINIGL_IMAGE_RASTERIX_EF);
#else
	zzm_minigl_boot_caps_init(ZZM_MINIGL_IMAGE_STANDARD);
#endif

	if (zz_config_get()->rasterix_clock_present) {
		// After the boot caps probe, which tells whether the bitstream
		// has the clock control; without it nothing is written.
		const struct zz_config *cfg = zz_config_get();

		printf("[CFG] rasterix clock: %s%s\n",
		       cfg->rasterix_clock ? "on" : "auto",
		       zzm_minigl_rasterix_clock_set(cfg->rasterix_clock) ?
		       "" : " unsupported by bitstream");
	}

	// Read and clear on every boot, with or without the overclock key.
	int watchdog_reset = last_reset_was_watchdog();

	if (watchdog_reset)
		printf("[boot] the last run ended in a watchdog reset\n");
	if (zz_config_get()->cpu_overclock_present && watchdog_reset) {
		// A CPU that hangs at the overclock ends in this reset. Boot
		// once at 667 MHz, so that the card stays usable and the file
		// can be changed; the next power cycle or card reboot tries
		// the overclock again.
		printf("[CFG] cpu overclock: skipped for this boot after the watchdog reset\n");
	} else if (zz_config_get()->cpu_overclock_present) {
		// Before video_init and the audio set-up: the I2C dividers are
		// computed for the fastest APB clock. The clock itself changes
		// later, from cpu_clock_poll.
		uint32_t mhz = cpu_clock_set_overclock(zz_config_get()->cpu_overclock);

		overclock_report_pending = mhz != 0U;
		if (mhz)
			printf("[CFG] cpu overclock: %lu MHz asked, ARM PLL plan %lu MHz\n",
			       (unsigned long)zz_config_get()->cpu_overclock,
			       (unsigned long)mhz);
		else
			printf("[CFG] cpu overclock: %lu MHz is the boot clock, no change\n",
			       (unsigned long)zz_config_get()->cpu_overclock);
	}

	if (z3_write_supported()) {
		const struct zz_config *cfg = zz_config_get();
		uint16_t mode = zz_config_z3_write_boot();

		z3_write_set(mode);
		printf("[CFG] Zorro III memory writes: %s%s\n",
		       z3_write_level == ZZ_Z3_WRITE_FASTEST ? "fastest" :
		       z3_write_level == ZZ_Z3_WRITE_FAST ? "fast" : "safe",
		       mode != z3_write_level ?
		       " (fastest asked for, this bitstream lacks it)" :
		       mode == cfg->z3_write && cfg->z3_write_present &&
		       !cfg->z3_write_invalid ? "" :
		       mode == ZZ_Z3_WRITE_FAST ? " (default)" :
		       " (no valid setting read)");
	}

	video_state = video_init();

	if (zz_config_get()->scanline_mode_present ||
	    zz_config_get()->scanline_parity_present) {
		// Push scanline settings into the FPGA video-control block via
		// the ARM op path (snooped by mntzorro.v as MNTVF_OP_SCANLINES;
		// older bitstreams ignore the op). Safe here: the video ISR is
		// not connected yet, so nobody else drives the op interface.
		const struct zz_config *cfg = zz_config_get();
		video_formatter_write((cfg->scanline_parity & 1) << 2 |
		                      (cfg->scanline_mode & 3),
		                      MNTVF_OP_SCANLINES);
		printf("[CFG] scanlines: mode %d parity %d\n",
		       cfg->scanline_mode, cfg->scanline_parity);
	}

	if (zz_config_get()->gamma_present) {
		// Load the output gamma curve the same way as the scanline
		// options above: through the ARM formatter-op path. A
		// bitstream without the LUT stage (REG7 bit 30) rejects the
		// call and keeps its power-up identity table. A curve that
		// loads is also the boot gamma, which every Amiga reset
		// restores; without one the boot gamma stays identity.
		const struct zz_config *cfg = zz_config_get();

		if (video_set_gamma_boot(cfg->gamma)) {
			printf("[CFG] gamma: %u.%02u\n",
			       cfg->gamma / 100U, cfg->gamma % 100U);
		} else {
			printf("[CFG] gamma: %u.%02u unsupported by bitstream\n",
			       cfg->gamma / 100U, cfg->gamma % 100U);
		}
	}

	{
		// Push videocap sampler options through the existing ARM
		// video_formatter_write path. MNTVF_OP_VIDEOCAP enters the shared
		// acknowledged RTL control engine on live-capable bitstreams;
		// older bitstreams ignore it and advertise no live capability.
		// Safe here: the video ISR is not connected yet, so nobody else
		// drives the op interface.
		const struct zz_config *cfg = zz_config_get();
		uint32_t sample = cfg->videocap_sample_present ? cfg->videocap_sample : 0;
		uint32_t full = cfg->videocap_shres_present ? cfg->videocap_shres :
		                VIDEOCAP_FULL_WIDTH_DEFAULT;
		uint32_t crop_h = cfg->videocap_crop_h_present ? cfg->videocap_crop_h :
		                  VIDEOCAP_CROP_H_COMPAT;
		uint32_t crop_v = cfg->videocap_crop_v_present ? cfg->videocap_crop_v :
		                  VIDEOCAP_CROP_V_COMPAT;
		video_formatter_write(videocap_control_pack(
		                      sample, full,
		                      cfg->videocap_crop_h, cfg->videocap_crop_v,
		                      cfg->videocap_crop_h_present,
		                      cfg->videocap_crop_v_present),
		                      MNTVF_OP_VIDEOCAP);
		printf("[CFG] videocap: sample %lu shres %lu crop %lu,%lu auto %lu,%lu\n",
		       sample, full, crop_h, crop_v,
		       (uint32_t)!cfg->videocap_crop_h_present,
		       (uint32_t)!cfg->videocap_crop_v_present);
	}

	if (zz_config_get()->videocap_phase_present) {
		// Push the capture-phase offset through the same op path.
		// MNTVF_OP_VIDEOCAP_PHASE drives the MMCM fine phase shifter in
		// mntzorro.v; older bitstreams ignore the op. The offset persists
		// in the MMCM until power-off, so a single boot-time push is
		// enough. Safe here for the same reason as the ops above.
		const struct zz_config *cfg = zz_config_get();
		video_formatter_write((uint32_t)(uint16_t)cfg->videocap_phase,
		                      MNTVF_OP_VIDEOCAP_PHASE);
		printf("[CFG] videocap: phase %d steps\n", (int)cfg->videocap_phase);
	}
	if (zz_config_get()->videocap_c28_phase_present) {
		// Clock-specific op: only the C28 bitstream consumes these units.
		const struct zz_config *cfg = zz_config_get();
		video_formatter_write((uint32_t)(uint16_t)cfg->videocap_c28_phase,
		                      MNTVF_OP_VIDEOCAP_C28_PHASE);
		printf("[CFG] videocap: C28 phase %d steps\n",
		       (int)cfg->videocap_c28_phase);
	}
	{
		// Capture-window bounds ride the ARM scanout geometry at the
		// first stable detection (video_init seeds the overrides);
		// report them here so a calibration session starts from known
		// state.
		const struct zz_config *cfg = zz_config_get();

		if (cfg->videocap_width_present || cfg->videocap_height_present)
			printf("[CFG] videocap: window %s%u x %s%u\n",
			       cfg->videocap_width_present ? "" : "auto ",
			       (unsigned)(cfg->videocap_width_present ?
			                  cfg->videocap_width : 0),
			       cfg->videocap_height_present ? "" : "auto ",
			       (unsigned)(cfg->videocap_height_present ?
			                  cfg->videocap_height : 0));
	}

	// RTG rect operations can use the entire allocator-backed Z3 aperture.
	apply_aperture_framebuffer_limit();
	// Host-supplied blit and sprite sources are board offsets, so they must
	// stay inside the card memory the Zorro III board window maps
	// (ARM = board offset + ADDR_ADJ; Zorro II maps a prefix of it).
	set_src_window((void *)(uintptr_t)ADDR_ADJ,
		(void *)(uintptr_t)(ADDR_ADJ + Z3_MAIN_BOARD_WINDOW_SIZE));

	surface_allocator_init(HOST_VISIBLE_HEAP_ADDRESS, HOST_VISIBLE_HEAP_SIZE);
	if (!reserve_host_control_ranges() || !video_videocap_backing_reserve())
		printf("[video] host-control or videocap backing unavailable at boot\n");

	xadc_init();

	interrupt_configure();

	watchdog_init();

	ethernet_init();

	fpga_interrupt_connect(isr_video, isr_audio, isr_audio_rx);
	// The audio control plane owns the master DSP chain from boot on;
	// its defaults are applied after the ADAU init below, and the
	// legacy register path into those parameters stays closed from
	// that point (audio_scene_register_write_blocked, R2).
	audio_scene_init();
	// Connect the parsed ZZ9000.CFG audio keys (R10) into scene state
	// before the first apply inside handle_amiga_reset below: boot and
	// warm reset then share one apply of the persisted scene.
	audio_scene_load_config();

	card_pool_setup_card(&card_pool);
#if defined(MINIGL_RASTERIX) && MINIGL_RASTERIX && ZZ9000_MINIGL_RING_WINDOW_BYTES
	/* MiniGL command rings are written by the CPU and read by RasterIX.
	 * Reserve whole sections so their cache policy cannot affect other
	 * tenants in the card pool. Core 0 runs this before
	 * any pool block exists and before core 1 starts (the translation table
	 * template is copied after this). The range opens only once every section
	 * has the type; a failure leaves it closed and the module on the ordinary
	 * heap. */
	_Static_assert((ZZ9000_MINIGL_RING_WINDOW_BYTES % CARD_POOL_DEDICATED_ALIGN) == 0u,
		       "the ring window is whole 1 MiB sections");
	{
		uint32_t ring_base = 0U;
		int ring_range = card_pool_carve_dedicated(
			&card_pool, ZZ9000_MINIGL_RING_WINDOW_BYTES, &ring_base);
		uint32_t offset;
		int ring_ok = ring_range >= 0;

		for (offset = 0U; ring_ok && offset < ZZ9000_MINIGL_RING_WINDOW_BYTES;
		     offset += CARD_POOL_DEDICATED_ALIGN)
#if ZZ9000_MINIGL_RING_WINDOW_INNER_NC
			ring_ok = mmu_section_set_ddr_normal_noncacheable(
				(uintptr_t)(ring_base + offset));
#else
			ring_ok = mmu_section_set_ddr_outer_noncacheable(
				(uintptr_t)(ring_base + offset));
#endif
		if (ring_ok)
			card_pool_open_range(&card_pool, (uint32_t)ring_range);
		printf("[ring] MiniGL command window %s: %u KiB at 0x%08x\r\n",
#if ZZ9000_MINIGL_RING_WINDOW_INNER_NC
		       ring_ok ? "inner+outer non-cacheable" : "unavailable",
#else
		       ring_ok ? "outer non-cacheable" : "unavailable",
#endif
		       (unsigned)(ZZ9000_MINIGL_RING_WINDOW_BYTES >> 10),
		       (unsigned)ring_base);
	}
#endif
	/* Map the window and scaled present alias before core 1 starts
	 * and before the translation table template is copied. */
	struct aar_window_scanout scanout = { .nc_alias = 1 };
	for (uint32_t offset = 0U; offset < P96_VRAM_NC_ALIAS_BYTES; offset += 0x00100000U) {
		if (!mmu_section_alias_ddr_noncacheable(
			    (uintptr_t)(P96_VRAM_NC_ALIAS_ADDRESS + offset),
			    (uintptr_t)(Z3_P96_VRAM_ADDRESS + offset))) {
			scanout.nc_alias = 0;
			break;
		}
	}
	if (scanout.nc_alias)
		zzapp_services_vram_nc_alias_ready();
	else
		printf("[video] no non-cacheable P96 VRAM alias: window and "
		       "scaled presents write through the caches\r\n");
#if ZZ9000_SKIP_INITIAL_MEDIA_INIT
	handle_amiga_reset(AMIGA_RESET_FAST);
#else
	handle_amiga_reset(AMIGA_RESET_INIT_MEDIA);
	zzm_loader_set_storage_idle(zzm_storage_idle);
	zzm_configure_v3_capabilities();
	/* The initial media reset mounted SD. The scan validates headers only;
	 * payload reads and initialization run on core 1 at first use. */
	if (sd_storage_available_flag) {
		zzm_loader_boot_load();
	} else {
		printf("[ZZM] skipped: SD volume not mounted\n");
	}
#endif
	printf("[boot] build git=" ZZ9000_BUILD_GIT " dirty="
	       ZZ9000_BUILD_DIRTY " date=" ZZ9000_BUILD_DATE "\r\n");

	/* Build the core-1-only privileged template after every boot-time page
	 * split. Firmware text is already an L2 table before core 1 walks it,
	 * so the first app's text protection only rewrites page entries. */
	extern char __firmware_text_start[];
	extern char __firmware_text_end[];
	/* One block of the card pool holds every app L1 table, core-1 stack,
	 * process record and the L2 table pool, sized by memory. It must exist
	 * before the address-space layer, and nothing has taken an app extent
	 * yet, so it lands below them. */
	if (zzapp_rec_arena_carve(&card_pool,
				  CARD_POOL_PERMANENT_END -
				  CARD_POOL_PERMANENT_ADDRESS,
				  ZZAPP_MEM_SYSTEM_RESERVE_BYTES,
				  HOST_VISIBLE_HEAP_SIZE) == 0) {
		const zzapp_rec_layout_t *arena = zzapp_rec_layout();

		printf("[zzapp] record arena %u KiB at 0x%08x: %u records, "
		       "%u L2 tables (%u shared)\r\n",
		       (unsigned)(arena->bytes >> 10),
		       (unsigned)zzapp_rec_arena_base(), (unsigned)arena->apps,
		       (unsigned)arena->l2_total, (unsigned)arena->l2_shared);
	} else {
		printf("[zzapp] record arena: no memory, apps unavailable\r\n");
	}
	zzapp_as_set_firmware_text((uint32_t)(uintptr_t)__firmware_text_start,
				   (uint32_t)(uintptr_t)__firmware_text_end);
	zzapp_as_init(&MMUTable);

	// Mark the task-queue region shareable-cacheable in the shared MMU table
	// before core 1 starts, so the SCU keeps it coherent once core 1 brings up
	// its own MMU/D-cache. Must precede arm_app_init() (which launches core 1).
	scheduler_coherency_init_core0();
#ifdef SCHED_STRESS_TEST
	scheduler_stress_init();   // init the shared block before core 1 starts
#else
	scheduler_boot_init();     // init the task queue + watchdog before core 1 starts
#endif

	// ARM app run environment
	arm_app_init();
#ifdef SCHED_STRESS_TEST
	scheduler_stress_core0();  // Phase 0 two-core coherency torture; never returns
#else
	// Confirm core 1's scheduler worker checked in before trusting the async
	// offload path; if it never does, stay in single-core mode (all inline).
	scheduler_confirm_core1_boot();
	if (scheduler_core1_available()) {
		print("[sched] core 1 worker online\r\n");
	} else {
		print("[sched] core 1 offline - single-core fallback\r\n");
	}
	if (scheduler_core1_available())
		zzm_loader_set_load_dispatch(sdk_mailbox_load_module_core1);
#endif
	volatile struct ZZ9K_ENV* arm_run_env = arm_app_get_run_env();

	// graphics temporary registers, started over on an Amiga reset
	struct blitter_regs blit_regs;
	blitter_regs_init(&blit_regs);
	struct aar_window_copy_args aar_copy = {0};
	uint32_t aar_copy_status = ZZ_AAR_WINDOW_COPY_INVALID;
	uint32_t aar_scale_status = ZZ_AAR_SCALE_TARGET_INVALID;
	// REG_ZZ_VCAP_GEOMETRY_WIDTH, consumed by the next COMMIT
	struct vcap_geometry_reg vcap_geometry_reg = { 0, 0 };

	// custom video mode transaction state lives in video.c
	// (video_custom_select/param/value/commit)

	// key selected for REG_ZZ_CONFIG_KEY queries
	uint16_t config_query_key = ZZ_CONFIG_KEY_LOADED;

	// zorro state
	u32 zstate_raw = mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG3);
	struct zorro_reset_watch reset_watch;
	zorro_reset_watch_init(&reset_watch, zstate_raw);
	/* Evidence for an Amiga session that never shows its RTG screen (seen
	 * once after a card restart): when the session began (boot, or the
	 * reset that started it), the longest stretch between two reset-watch
	 * samples in it, the host's register writes in it and whether one of
	 * them set a video mode (REG_ZZ_MODE, which the RTG driver writes when
	 * it shows a screen). */
	XTime session_start;
	XTime_GetTime(&session_start);
	cpu_clock_init(zz_config_get()->cpu_clock, session_start);
	XTime watch_last = 0;
	XTime watch_gap_max = 0;
	XTime session_last_write = 0;
	uint32_t session_writes = 0U;
	int session_mode_set = 0;
	int session_reported = 0;
	int need_req_ack = 0;
	int videocap_backing_arm_pending = 1;

	// audio parameters (buffer locations)
	uint16_t audio_params[ZZ_NUM_AUDIO_PARAMS];
	int audio_param = 0; // selected parameter
	int audio_request_init = 0;
	memset(audio_params, 0, sizeof(audio_params));


	// last time the ethernet state machine was serviced
	XTime eth_task_last_run = 0;
	uint32_t sdk_mailbox_poll_divider = 0;
#if MAILBOX_POLL_DEADLINE_US > 0
	/* module_now of the pass whose scan was the latest, whatever triggered
	 * it. 0 makes the first idle pass scan once. */
	XTime sdk_mailbox_last_scan = 0;
#endif
	uint8_t aperture_ack_poll_divider = 0;
	uint32_t core1_fault_reported = CORE_FAULT_NONE;
	/* The housekeeping at the top and bottom of a pass runs on a timer, not
	 * on every pass. A Zorro register access waits for the pass it lands in,
	 * and with the housekeeping in every pass that was 6.7 us for a plain
	 * register read on an A4000/68060 (2.5 us on firmware 2.9.1). Passes in
	 * between only read the Zorro state and serve the request. */
	XTime hk_last_run = 0;
	int hk_saw_request = 0;
	/* Set by a timed pass and cleared by the idle pass that has run the
	 * background work: a timed pass that serves a request leaves it to the
	 * next idle pass, not to the next timed one. */
	int bg_due = 0;

	while (1) {
		/* Timer read of this pass, taken once at the top; the module
		 * loader and the mailbox poll deadline use it. */
		XTime module_now;
		int audio_scene_busy = 0;
		int clock_work = 0;
		int hk_due;

		XTime_GetTime(&module_now);
		hk_due = (module_now - hk_last_run) >= ZORRO_HK_TICKS;
		if (hk_due) {
		bg_due = 1;
		hk_last_run = module_now;
		watchdog_kick();
		core1_console_drain();
		sd_activity_led_poll();
		{
			XTime_GetTime(&module_now);
			zzm_loader_poll((uint64_t)module_now * 1000U / COUNTS_PER_SECOND);
			sdk_mailbox_poll_module_load();
		}
		usb_proxy_periodic_pump();
		usb_proxy_iso_pump();
#ifdef AUDIO_FABRIC_BENCH
		/* Instrument build: one aggregate cost report per second on
		 * the console; compiles away entirely in production builds.
		 * The report's console output holds this loop for longer than
		 * a voice session keeps audio in hand, which starved the
		 * voice slot once a second (about 180 underruns per
		 * session), so it is skipped while a session is open. */
		if (!audio_voice_session_active())
			audio_fabric_bench_poll();
#endif
#ifdef ZZM_LOAD_BENCH
		/* Instrument build: the longest module load step per phase,
		 * printed when it changes, at most once per second and never
		 * while a voice session is open (console output starves it). */
		if (!audio_voice_session_active())
			zzm_load_bench_poll();
#endif
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
		if (usb_read_pending) {
			usb_status = zz_usb_read_blocks(0, usb_storage_read_block, usb_read_write_num_blocks, (void*)USB_BLOCK_STORAGE_ADDRESS);
			usb_read_pending = 0;
			usb_proxy_aperture_written(usb_read_write_num_blocks * 512U);
		}
		if (usb_write_pending) {
			usb_status = zz_usb_write_blocks(0, usb_storage_write_block, usb_read_write_num_blocks, (void*)USB_BLOCK_STORAGE_ADDRESS);
			usb_write_pending = 0;
			usb_proxy_aperture_written(usb_read_write_num_blocks * 512U);
		}
#endif

		/* While a FWUP or block-store job runs on core 1 it owns FatFs
		 * and the SD card; SD-drive requests wait (the Amiga keeps
		 * reading BUSY). A block-store job is one bounded unit, and no
		 * new one starts while a request waits here. Their blocks
		 * share the USB aperture. */
		if (sd_read_pending && !sd_card_core1_owned()) {
			sd_status = sd_storage_read_blocks(sd_storage_read_block, sd_read_write_num_blocks, (void*)USB_BLOCK_STORAGE_ADDRESS);
			sd_read_pending = 0;
			usb_proxy_aperture_written(sd_read_write_num_blocks * 512U);
		}
		if (sd_write_pending && !sd_card_core1_owned()) {
			sd_status = sd_storage_write_blocks(sd_storage_write_block, sd_read_write_num_blocks, (void*)USB_BLOCK_STORAGE_ADDRESS);
			sd_write_pending = 0;
			usb_proxy_aperture_written(sd_read_write_num_blocks * 512U);
		}
		if (sd_boot_pending || config_file_pending)
			sd_aux_poll();

		{
			uint16_t result;

			/* A job retired (scheduler_core0_poll harvested it). A
			 * command written meanwhile supersedes it, and only that
			 * one's result is published. */
			if (fw_update_take_result(&result) && !fwup_pending)
				fwup_publish(result);
		}
		if (fwup_pending && !sd_card_core1_owned()) {
			/* Copy the command's bytes before the shared buffer is
			 * reused, then let core 1 do the FatFs work: one SD write
			 * has taken 0.72 s, and on this loop that holds every
			 * Zorro register access (and with it the Amiga). */
			if (!fwup_staged) {
				fw_update_stage(fwup_pending_cmd,
				                (const void *)USB_BLOCK_STORAGE_ADDRESS,
				                fwup_pending_len,
				                fwup_pending_has_crc, fwup_pending_crc);
				fwup_staged = 1;
			}
			if (sdk_mailbox_enqueue_internal(TASKQ_OP_FWUP, 0, 0)) {
				fw_update_mark_queued();
				fwup_pending = 0;
				fwup_staged = 0;
			} else if (!scheduler_core1_available()) {
				/* No core 1 (absent, or switched off after
				 * faults): run inline as before, since a
				 * firmware update is how such a card is fixed. */
				fwup_publish(fw_update_run_staged());
				fwup_pending = 0;
				fwup_staged = 0;
			}
			/* Otherwise all task slots are busy: the staged command
			 * stays pending and is queued on a later pass, never run
			 * here. */
		}

		/* Scene commit machine (P1): one verified-I2C setter step per
		 * service-loop pass, here where the Zorro register service
		 * runs, so a scene/equalizer commit's ~170-transaction
		 * sequence interleaves with the per-period AHI traffic and
		 * never blocks the mailbox dispatch below. */
		/* Its scene saves write ZZ9000.CFG, so it waits out a core-1
		 * job that owns the SD card. */
		if (!sd_card_core1_owned()) {
			audio_scene_busy = audio_scene_poll();
			audio_dsp_watch();
		}
		host_reboot_step(audio_scene_busy);
		/* AAR block stores: the next job for core 1 (an app's request,
		 * an ended app's closes, a create step), queued last so that
		 * zzsd, a firmware update and the scene saves above get the
		 * card first whenever it comes free. Core 0 itself never
		 * touches the card for a store; a pending reboot drains. */
		if (!sd_read_pending && !sd_write_pending && !fwup_pending &&
		    host_reboot_request.phase == HOST_REBOOT_IDLE)
			block_store_jobs_poll();
		} /* hk_due */
		/* MiniGL packet polling is core-1-only. */
		u32 zstate = mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG3);
		u32 aperture_flags = sdk_aperture_runtime_flags();
		/* Acknowledge late: firmware normally boots before the RTG driver.
		 * Poll at a bounded cadence so an older driver on a new FPGA does not
		 * add an AXI read to every service-loop pass indefinitely. Aperture-
		 * backed commands also sample the ACK synchronously before dispatch. */
		if ((aperture_flags & SDK_APERTURE_FLAG_VALID) != 0U &&
		    (aperture_flags & SDK_APERTURE_FLAG_ACKED) == 0U &&
		    aperture_ack_poll_divider++ == 0U)
			activate_aperture_layout_if_acknowledged();
		if (debug_lowlevel && (zstate_raw&0xff)!=(zstate&0xff)) {
			printf("ZSTATE: %lx\n", zstate);
		}
		zstate_raw = zstate;
		u32 writereq = (zstate & (1 << 31));
		u32 readreq = (zstate & (1 << 30));

		/* Batched blits (REG_ZZ_BLITTER_BATCH) are taken on every pass.
		 * This comes after the state sample: everything the Amiga wrote
		 * before a request the sample shows is in card memory, so it is
		 * taken before that request is served. */
		int batched = blitter_batch_poll(video_state);
		clock_work |= batched;

		/* Operations queued for drawing after their acknowledge
		 * (REG_ZZ_BLITTER_ASYNC) are drawn before the ARM does anything
		 * else the Amiga asks for: here for reads and for everything an
		 * idle pass serves (mailbox, doorbells, the reset watch), and
		 * in the write branch for every write that is not itself
		 * queued. A read is answered with the status sampled after the
		 * drawing. */
		if (!writereq) {
			uint32_t status = zstate_raw;

			clock_work |= blitter_queue_drain_status(video_state,
					&status, zorro_status_read, batched);
			zstate_raw = status;
		}

		if (writereq) {
			u32 zaddr = mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG0);
			u32 zdata = mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG1);

			u32 ds3 = (zstate_raw & (1 << 29));
			u32 ds2 = (zstate_raw & (1 << 28));
			u32 ds1 = (zstate_raw & (1 << 27));
			u32 ds0 = (zstate_raw & (1 << 26));

			if (debug_lowlevel) {
				printf("WRTE: %08lx <- %08lx [%d%d%d%d]\n",zaddr,zdata,!!ds3,!!ds2,!!ds1,!!ds0);
			}

			if (zaddr > 0x10000000) {
				printf("ERRW illegal address %08lx\n", zaddr);
			} else if (zaddr >= MNT_FB_BASE || zaddr >= MNT_REG_BASE + 0x2000) {
				u8* ptr = (u8*)FRAMEBUFFER_ADDRESS;

				if (zaddr >= MNT_FB_BASE) {
					ptr = ptr + zaddr - MNT_FB_BASE;
				} else if (zaddr < MNT_REG_BASE + 0x8000) {
					// 0x2000 - 0x7fff RX frames and boot ROM: read-only
					ptr = NULL;
				} else if (zaddr < MNT_REG_BASE + 0xa000) {
					// 0x8000 - 0x9fff ETH TX frame. The FPGA writes this
					// window and the next one to DDR itself; only a
					// bitstream without that path sends them here.
					ptr = (u8*)TX_FRAME_ADDRESS + zaddr - MNT_REG_BASE - 0x8000;
				} else if (zaddr < MNT_REG_BASE + 0x10000) {
					// 0xa000 - 0xffff USB block storage
					ptr = (u8*)USB_BLOCK_STORAGE_ADDRESS + zaddr - MNT_REG_BASE - 0xa000;
				}

				// FIXME cache this
				u32 z3 = (zstate_raw & (1 << 25));

				clock_work |= blitter_queue_drain(video_state);
				if (ptr == NULL) {
					// read-only window: nothing to store
				} else if (z3) {
					if (ds3) ptr[0] = zdata >> 24;
					if (ds2) ptr[1] = zdata >> 16;
					if (ds1) ptr[2] = zdata >> 8;
					if (ds0) ptr[3] = zdata;
				} else {
					// swap bytes
					if (ds1) ptr[0] = zdata >> 8;
					if (ds0) ptr[1] = zdata;
				}
			} else if (zaddr >= MNT_REG_BASE && zaddr < MNT_FB_BASE) {
				// register area
				//printf("REGW: %08lx <- %08lx [%d%d%d%d]\n",zaddr,zdata,!!ds3,!!ds2,!!ds1,!!ds0);

				u32 z3 = (zstate_raw & (1 << 25));
				u32 raw_zaddr = zaddr;
				if (z3) {
					// convert 32bit to 16bit addresses
					if (ds3 && ds2) {
						zdata = zdata >> 16;
					} else if (ds1 && ds0) {
						zdata = zdata & 0xffff;
						zaddr += 2;
					} else {
						zaddr = 0; // cancel
					}
				}
				//printf("CONV: %08lx <- %08lx\n",zaddr,zdata);
				/* REG_ZZ_BLITTER_DMA_OP and REG_ZZ_BLITTER_BATCH decide
				 * for themselves below. */
				if (zaddr != REG_ZZ_BLITTER_DMA_OP &&
				    zaddr != REG_ZZ_BLITTER_BATCH)
					clock_work |= blitter_queue_drain(video_state);
				clock_work |= cpu_clock_work_register(zaddr, module_now);
				sdk_diag_last_reg_write_addr = zaddr;
				session_writes++;
				session_last_write = module_now;
				sdk_diag_last_reg_write_raw_addr = raw_zaddr;
				sdk_diag_last_reg_write_data = zdata & 0xffff;
				sdk_diag_last_reg_write_ds =
					(!!ds3 << 3) | (!!ds2 << 2) | (!!ds1 << 1) | !!ds0;

				switch (zaddr) {
				// Various blitter/video registers
				case REG_ZZ_PAN_HI:
					blit_regs.pan_hi = zdata << 16;
					break;
				case REG_ZZ_PAN_LO: {
					u32 raw_pan = blit_regs.pan_hi | zdata;

					/* The native-display switch names the old fixed
					 * capture area; capture derives its own origin, and
					 * the RTG screen's pan must survive the switch. */
					if (raw_pan == VIDEOCAP_NATIVE_PAN_LEGACY_BASE ||
					    raw_pan == VIDEOCAP_NATIVE_PAN_LEGACY_TUNED)
						break;

					// cursor offset support for p96 panning
					video_state->sprite_x_offset = blit_regs.x1;
					video_state->sprite_y_offset = blit_regs.y1;

					// FIXME: document/comment this. x1/x2/y1 are used for panning inside of a screen
					// together with the colour mode
					// TODO: rework to dedicated registers because this makes it hard to debug

					video_state->framebuffer_pan_width = blit_regs.x2;
					video_state->framebuffer_pan_offset =
							blitter_regs_pan_offset(&blit_regs, raw_pan);
					video_state->host_pan_offset = video_state->framebuffer_pan_offset;
					video_state->host_pan_width = video_state->framebuffer_pan_width;
					break;
				}

				case REG_ZZ_BLIT_SRC_HI:
					blit_regs.src_offset = zdata << 16;
					break;
				case REG_ZZ_BLIT_SRC_LO:
					blit_regs.src_offset |= zdata;
					break;
				case REG_ZZ_BLIT_DST_HI:
					blit_regs.dst_offset = zdata << 16;
					break;
				case REG_ZZ_BLIT_DST_LO:
					blit_regs.dst_offset |= zdata;
					break;

				case REG_ZZ_COLORMODE:
					blit_regs.colormode = zdata & 0x0f;
					blit_regs.colormode_hibyte = zdata >> 8;
					break;
			case REG_ZZ_CONFIG:
				// enable/disable INT6 for ethernet, audio, and vblank
				if (zdata & 8) {
					// clear/ack
					if (zdata & 16) {
						amiga_interrupt_clear(AMIGA_INTERRUPT_ETH);
					}
					if (zdata & 32) {
						amiga_interrupt_clear(AMIGA_INTERRUPT_AUDIO);
					}
					if (zdata & 64) {
						amiga_interrupt_clear(AMIGA_INTERRUPT_VBLANK);
					}
					if (zdata & 128) {
						amiga_interrupt_clear(AMIGA_INTERRUPT_SDK);
					}
					if (zzusb_event_ack_mask(zdata))
						amiga_interrupt_clear(zzusb_event_ack_mask(zdata));
				} else {
					if (zdata & 128) {
						// bit 7 = vblank-only mode, only modify vblank enable
						interrupt_enabled_vblank = (zdata >> 1) & 1;
						if (!interrupt_enabled_vblank) {
							amiga_interrupt_clear(AMIGA_INTERRUPT_VBLANK);
						}
					} else {
						//printf("[enable] eth: %d\n", (int)zdata);
						interrupt_enabled_ethernet = zdata & 1;
						ethernet_irq_throttle_reset(&eth_irq_throttle);
						if (!interrupt_enabled_ethernet) {
							amiga_interrupt_clear(AMIGA_INTERRUPT_ETH);
						}
					}
				}
					break;
				case REG_ZZ_MODE: {
					int mode = zdata & 0xff;
					int colormode = (zdata & 0xf00) >> 8;
					int scalemode = (zdata & 0xf000) >> 12;

					session_mode_set = 1;
					video_mode_init(mode, scalemode, colormode);

					// FIXME
					// remember selected video mode
					// video_mode = zdata;
					break;
				}
				case REG_ZZ_VCAP_MODE:
					printf("videocap default mode select: %lx\n", zdata);
					/* Full 16-bit register value: bit 8 and
					 * up carry virtual ids (currently
					 * ZZVMODE_CENTERED_1080P_MATCH
					 * 0x100), which the sanitizer maps to
					 * output profiles rather than preset
					 * rows. Unknown values stay rejected. */
					video_set_videocap_video_mode(zdata & 0xffffU);
					break;
				//case REG_ZZ_SPRITE_X:
				case REG_ZZ_SPRITE_Y:
					video_state->sprite_x_base = (int16_t)blit_regs.x1;
					video_state->sprite_y_base = (int16_t)blit_regs.y1;
					update_hw_sprite_pos();

					break;
				case REG_ZZ_SPRITE_BITMAP: {
					if (zdata == 1) { // Hardware sprite enabled
						hw_sprite_show(1);
						break;
					}
					else if (zdata == 2) { // Hardware sprite disabled
						hw_sprite_show(0);
						break;
					}

					uint8_t* bmp_data = (uint8_t*) ((u32) video_state->framebuffer
							+ blit_regs.src_offset);

					video_state->sprite_x_offset = blit_regs.x1;
					video_state->sprite_y_offset = blit_regs.y1;

					int double_sprite = (blit_regs.x2 >> 8) & 1;
					int hires_sprite = (blit_regs.y2 >> 8) & 1;

					video_state->sprite_width  = blit_regs.x2;
					video_state->sprite_height = blit_regs.y2;

					clear_hw_sprite();
					update_hw_sprite(bmp_data, double_sprite, hires_sprite);
					update_hw_sprite_pos();
					break;
				}
				case REG_ZZ_SPRITE_COLORS: {
					video_state->sprite_colors[zdata] = (blit_regs.user1 << 16) | blit_regs.user2;
					if (zdata != 0 && video_state->sprite_colors[zdata] == 0xff00ff)
						video_state->sprite_colors[zdata] = 0xfe00fe;
					break;
				}
				case REG_ZZ_SRC_PITCH:
					blit_regs.src_pitch = zdata;
					break;

				case REG_ZZ_X1:
					blit_regs.x1 = zdata;
					break;
				case REG_ZZ_Y1:
					blit_regs.y1 = zdata;
					break;
				case REG_ZZ_X2:
					blit_regs.x2 = zdata;
					break;
				case REG_ZZ_Y2:
					blit_regs.y2 = zdata;
					break;
				case REG_ZZ_ROW_PITCH:
					blit_regs.dst_pitch = zdata;
					break;
				case REG_ZZ_X3:
					blit_regs.x3 = zdata;
					break;
				case REG_ZZ_Y3:
					blit_regs.y3 = zdata;
					break;

				case REG_ZZ_USER1:
					blit_regs.user1 = zdata;
					break;
				case REG_ZZ_USER2:
					blit_regs.user2 = zdata;
					break;
				case REG_ZZ_USER3:
					blit_regs.user3 = (int16_t)zdata;
					break;
				case REG_ZZ_USER4:
					// FIXME unused
					break;

				case REG_ZZ_RGB_HI:
					blit_regs.rgb &= 0xffff0000;
					blit_regs.rgb |= (((zdata & 0xff) << 8) | zdata >> 8);
					break;
				case REG_ZZ_RGB_LO:
					blit_regs.rgb &= 0x0000ffff;
					blit_regs.rgb |= (((zdata & 0xff) << 8) | zdata >> 8) << 16;
					break;
				case REG_ZZ_RGB2_HI:
					blit_regs.rgb2 &= 0xffff0000;
					blit_regs.rgb2 |= (((zdata & 0xff) << 8) | zdata >> 8);
					break;
				case REG_ZZ_RGB2_LO:
					blit_regs.rgb2 &= 0x0000ffff;
					blit_regs.rgb2 |= (((zdata & 0xff) << 8) | zdata >> 8) << 16;
					break;

				// Generic acceleration ops
				case REG_ZZ_ACC_OP: {
					activate_aperture_layout_if_acknowledged();
					handle_acc_op(zdata);
					break;
				}

				// DMA RTG rendering
				case REG_ZZ_BLITTER_DMA_OP: {
					activate_aperture_layout_if_acknowledged();
					if (!blitter_queue_submit(video_state, zdata))
						handle_blitter_dma_op(video_state, zdata);
					break;
				}

				case REG_ZZ_BLITTER_ASYNC:
					blitter_async_write(video_state, (uint16_t)zdata);
					break;

				case REG_ZZ_BLITTER_BATCH:
					blitter_batch_write(video_state, (uint16_t)zdata, z3 != 0);
					break;

				// RTG rendering
				case REG_ZZ_FILLRECT:
					set_fb_words((uint32_t*) ((u32)video_state->framebuffer + blit_regs.dst_offset),
							blit_regs.dst_pitch);
					uint8_t mask = zdata;

					if (mask == 0xFF)
						fill_rect_solid(blit_regs.x1, blit_regs.y1, blit_regs.x2, blit_regs.y2,
								blit_regs.rgb, blit_regs.colormode);
					else
						fill_rect(blit_regs.x1, blit_regs.y1, blit_regs.x2, blit_regs.y2, blit_regs.rgb,
								blit_regs.colormode, mask);
					break;

				case REG_ZZ_COPYRECT: {
					mask = blit_regs.colormode_hibyte;
					set_fb_words((uint32_t*) ((u32)video_state->framebuffer + blit_regs.dst_offset),
							blit_regs.dst_pitch);

					switch (zdata) {
					case 1: // Regular BlitRect
						if (mask == 0xFF || (mask != 0xFF && (blit_regs.colormode != MNTVA_COLOR_8BIT)))
							copy_rect_nomask(blit_regs.x1, blit_regs.y1, blit_regs.x2, blit_regs.y2, blit_regs.x3,
											blit_regs.y3, blit_regs.colormode,
											(uint32_t*) ((u32)video_state->framebuffer
													+ blit_regs.dst_offset),
											blit_regs.dst_pitch, MINTERM_SRC);
						else
							copy_rect(blit_regs.x1, blit_regs.y1, blit_regs.x2, blit_regs.y2, blit_regs.x3,
									blit_regs.y3, blit_regs.colormode,
									(uint32_t*) ((u32)video_state->framebuffer
											+ blit_regs.dst_offset),
									blit_regs.dst_pitch, mask);
						break;
					case 2: // BlitRectNoMaskComplete
						copy_rect_nomask(blit_regs.x1, blit_regs.y1, blit_regs.x2, blit_regs.y2, blit_regs.x3,
										blit_regs.y3, blit_regs.colormode,
										(uint32_t*) ((u32)video_state->framebuffer
												+ blit_regs.src_offset),
										blit_regs.src_pitch, mask); // Mask in this case is minterm/opcode.
						break;
					}

					break;
				}

				case REG_ZZ_FILLTEMPLATE: {
					uint8_t draw_mode = blit_regs.colormode_hibyte;
					uint8_t* tmpl_data = (uint8_t*) ((u32)video_state->framebuffer
							+ blit_regs.src_offset);
					set_fb_bytes((uint32_t*) ((u32)video_state->framebuffer + blit_regs.dst_offset),
							blit_regs.dst_pitch);

					uint8_t bpp = 2 * blit_regs.colormode;
					if (bpp == 0)
						bpp = 1;
					uint16_t loop_rows = 0;
					mask = zdata;

					if (zdata & 0x8000) {
						// pattern mode
						loop_rows = zdata & 0xff;
						mask = blit_regs.user1;
						blit_regs.src_pitch = 16;
						pattern_fill_rect(blit_regs.colormode, blit_regs.x1,
								blit_regs.y1, blit_regs.x2, blit_regs.y2, draw_mode, mask,
								blit_regs.rgb, blit_regs.rgb2, blit_regs.x3, blit_regs.y3, tmpl_data,
								blit_regs.src_pitch, loop_rows);
					}
					else {
						template_fill_rect(blit_regs.colormode, blit_regs.x1,
								blit_regs.y1, blit_regs.x2, blit_regs.y2, draw_mode, mask,
								blit_regs.rgb, blit_regs.rgb2, blit_regs.x3, blit_regs.y3, tmpl_data,
								blit_regs.src_pitch);
					}

					break;
				}

				case REG_ZZ_SCRATCH_COPY: { // Copy from scratch area
					// FIXME for what?
					for (int i = 0; i < blit_regs.y1; i++) {
						memcpy	((uint32_t*) ((u32)video_state->framebuffer + video_state->framebuffer_pan_offset + (i * blit_regs.x1)),
								 (uint32_t*) ((u32)Z3_SCRATCH_ADDR + (i * blit_regs.x1)),
								 blit_regs.x1);
					}
					break;
				}

				case REG_ZZ_CVMODE_PARAM:
					// staged custom modeline: field select
					video_custom_set_param((uint16_t)zdata);
					break;

				case REG_ZZ_CVMODE_VAL:
					// staged custom modeline: 16-bit field word
					video_custom_set_value((uint16_t)zdata);
					break;

				case REG_ZZ_CVMODE_SEL:
					/* staged custom modeline: only the custom
					 * slot may begin a transaction; any other
					 * value poisons it, so raw writes can no
					 * longer mutate a preset row. */
					video_custom_select((uint16_t)zdata);
					break;

				case REG_ZZ_CVMODE:
					/* staged custom modeline commit:
					 * slot | (color << 8), no scale. The
					 * result reads back from this group. */
					video_custom_commit((uint16_t)zdata);
					break;

				case REG_ZZ_GAMMA:
					/* Runtime output gamma (ZZGamma, ZZTop slider): gamma in
					 * hundredths, 0 or 100 = off. Its own register, not a
					 * card feature: the feature selector is REG_ZZ_USER1,
					 * which the RTG driver caches as a blitter operand, so a
					 * tool writing it would leave the driver's cache wrong.
					 * The ZZTop slider writes at up to 10 Hz, so success
					 * is silent; read back through ZZ_CONFIG_KEY_GAMMA. An
					 * Amiga reset (video_reset) puts the boot gamma back,
					 * which ZZ_CONFIG_KEY_GAMMA_BOOT reports. */
					if (zdata != 0U && (zdata < GAMMA_HUNDREDTHS_MIN ||
					    zdata > GAMMA_HUNDREDTHS_MAX)) {
						printf("[gamma] rejected: %lu\n",
						       (unsigned long)zdata);
						break;
					}
					(void)video_set_gamma((uint16_t)zdata);
					break;

				case REG_ZZ_SCANOUT_FORMAT:
					/* Scan-out format override (docs/scanout-format.md).
					 * Ignored, with the output unchanged, unless the
					 * bitstream supports it, RTG owns the scan-out and the
					 * mode is 16-bit 565. Clients detect support through
					 * ZZ_CONFIG_KEY_SCANOUT_FORMAT. */
					(void)video_set_scanout_format((uint16_t)zdata);
					break;

				case REG_ZZ_SET_FEATURE:
					switch (blit_regs.user1) {
						case CARD_FEATURE_SECONDARY_PALETTE:
							printf("[feature] SECONDARY_PALETTE: %lu\n",zdata);
							// Enables/disables the secondary palette on screen split with P96 3.10+
							video_state->card_feature_enabled[CARD_FEATURE_SECONDARY_PALETTE] = zdata;
							break;
						case CARD_FEATURE_NONSTANDARD_VSYNC:
							printf("[feature] NONSTANDARD_VSYNC: %lu\n",zdata);
							// Enables/disables the nonstandard refresh rates for scandoubled PAL/NTSC HDMI output modes.
							video_set_videocap_vsync(zdata);
							break;
						case CARD_FEATURE_VIDEO_OVERLAY:
							printf("[feature] VIDEO_OVERLAY: %lu\n",zdata);
							// Master gate for the P96 video window (PIP)
							// shadow-scanout compositor.
							video_state->card_feature_enabled[CARD_FEATURE_VIDEO_OVERLAY] = zdata;
							break;
						case CARD_FEATURE_DPMS:
							if (zdata <= ZZ_DPMS_OFF) {
								printf("[feature] DPMS: %lu\n", zdata);
								video_set_dpms((uint8_t)zdata);
							}
							break;
						case CARD_FEATURE_VIDEOCAP_GEOMETRY:
							/* 2.9.0 ZZTop: REG_ZZ_USER2 stages the
							 * width, this write carries the height.
							 * Kept for old clients; it leaves the RTG
							 * driver's USER1/USER2 cache stale. */
							set_videocap_geometry(blit_regs.user2,
								(uint16_t)zdata);
							break;
						default:
							break;
					}
					break;

				case REG_ZZ_VCAP_GEOMETRY_WIDTH:
					vcap_geometry_reg_stage(&vcap_geometry_reg,
						(uint16_t)zdata);
					break;

				case REG_ZZ_VCAP_GEOMETRY_COMMIT: {
					uint16_t width;

					if (vcap_geometry_reg_commit(&vcap_geometry_reg,
							&width)) {
						set_videocap_geometry(width, (uint16_t)zdata);
					} else {
						video_reject_videocap_geometry();
						printf("[vcap] geometry rejected: height %u without a staged width\n",
						       (unsigned)(zdata & 0xffffU));
					}
					break;
				}

				case REG_ZZ_CONFIG_KEY:
					// select which ZZ9000.CFG value a read of this
					// register group returns (see zz_config.h)
					config_query_key = zdata;
					break;

				case REG_ZZ_HOST_REBOOT:
					/* The main loop reboots after the write is acknowledged. */
					host_reboot_write(&host_reboot_request, (uint16_t)zdata);
					break;

				case REG_ZZ_CONFIG_FILE:
					/* RESET cancels a pending read; READ stages the
					 * file when the card is available. */
					if (zdata <= 1U) {
						config_file_status = ZZ_CONFIG_FILE_IDLE;
						config_file_len = 0U;
						config_file_pending = (zdata == 1U);
					}
					break;

				case REG_ZZ_P2C: {
					uint8_t draw_mode = blit_regs.colormode_hibyte;
					uint8_t planes = (zdata & 0xFF00) >> 8;
					uint8_t mask = (zdata & 0xFF);
					uint8_t layer_mask = blit_regs.user2;
					uint8_t* bmp_data = (uint8_t*) ((u32)video_state->framebuffer
							+ blit_regs.src_offset);

					set_fb_words((uint32_t*) ((u32)video_state->framebuffer + blit_regs.dst_offset),
							blit_regs.dst_pitch);

					p2c_rect(blit_regs.x1, 0, blit_regs.x2, blit_regs.y2, blit_regs.x3,
							blit_regs.y3, draw_mode, planes, mask,
							layer_mask, blit_regs.src_pitch, bmp_data);
					break;
				}

				case REG_ZZ_P2D: {
					uint8_t draw_mode = blit_regs.colormode_hibyte;
					uint8_t planes = (zdata & 0xFF00) >> 8;
					uint8_t mask = (zdata & 0xFF);
					uint8_t layer_mask = blit_regs.user2;
					uint8_t* bmp_data = (uint8_t*) ((u32)video_state->framebuffer
							+ blit_regs.src_offset);

					set_fb_words((uint32_t*) ((u32)video_state->framebuffer + blit_regs.dst_offset),
							blit_regs.dst_pitch);
					p2d_rect(blit_regs.x1, 0, blit_regs.x2, blit_regs.y2, blit_regs.x3,
							blit_regs.y3, draw_mode, planes, mask, layer_mask, blit_regs.rgb,
							blit_regs.src_pitch, bmp_data, blit_regs.colormode);
					break;
				}

				case REG_ZZ_DRAWLINE: {
					uint8_t draw_mode = blit_regs.colormode_hibyte;
					set_fb_words((uint32_t*) ((u32)video_state->framebuffer + blit_regs.dst_offset),
							blit_regs.dst_pitch);

					// blit_regs.x3 contains the pattern. if all bits are set for both the mask and the pattern,
					// there's no point in passing non-essential data to the pattern/mask aware function.

					if (line_uses_solid_path(blit_regs.x3, zdata, draw_mode))
						draw_line_solid(blit_regs.x1, blit_regs.y1, blit_regs.x2, blit_regs.y2,
								blit_regs.user1, blit_regs.user3, blit_regs.rgb,
								blit_regs.colormode);
					else
						draw_line(blit_regs.x1, blit_regs.y1, blit_regs.x2, blit_regs.y2,
								blit_regs.user1, blit_regs.user3, blit_regs.x3, blit_regs.y3, blit_regs.rgb,
								blit_regs.rgb2, blit_regs.colormode, zdata,
								draw_mode);
					break;
				}

				case REG_ZZ_INVERTRECT:
					set_fb_words((uint32_t*) ((u32)video_state->framebuffer + blit_regs.dst_offset),
							blit_regs.dst_pitch);
					invert_rect(blit_regs.x1, blit_regs.y1, blit_regs.x2, blit_regs.y2,
							zdata & 0xFF, blit_regs.colormode);
					break;

				case REG_ZZ_SET_SPLIT_POS:
					video_state->bgbuf_offset = blit_regs.src_offset;
					video_state->split_request_pos = zdata;
					break;

				// Ethernet
				case REG_ZZ_ETH_TX:
					if (zdata & ETH_TX_ASYNC) {
						/* the bus is given back before the GEM has sent;
						 * completion is counted in REG_ZZ_ETH_TX_STATUS */
						ethernet_send_frame_async((zdata >> ETH_TX_SLOT_SHIFT) & ETH_TX_FIELD_MASK,
						                          zdata & ETH_TX_LEN_MASK);
					} else {
						ethernet_send_result = ethernet_send_frame(zdata);
					}
					//printf("SEND frame sz: %ld res: %d\n",zdata,ethernet_send_result);
					break;
				case REG_ZZ_ETH_RX: {
					//printf("RECV eth frame sz: %ld\n",zdata);
					/* zdata carries the serial of the frame the Amiga consumed
					 * (legacy drivers write a constant 1). issue #29: the RX
					 * handshake validates it before advancing. */
					int frfb = ethernet_receive_frame((u16)zdata);
					mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG4, frfb);
					break;
				}
				case REG_ZZ_ETH_MAC_HI: {
					uint8_t* mac = ethernet_get_mac_address_ptr();
					mac[0] = (zdata & 0xff00) >> 8;
					mac[1] = (zdata & 0x00ff);
					break;
				}
				case REG_ZZ_ETH_MAC_HI2: {
					uint8_t* mac = ethernet_get_mac_address_ptr();
					mac[2] = (zdata & 0xff00) >> 8;
					mac[3] = (zdata & 0x00ff);
					break;
				}
				case REG_ZZ_ETH_MAC_LO: {
					uint8_t* mac = ethernet_get_mac_address_ptr();
					mac[4] = (zdata & 0xff00) >> 8;
					mac[5] = (zdata & 0x00ff);
					ethernet_update_mac_address();
					break;
				}
				case REG_ZZ_ETH_CONFIG:
					if (((u16)zdata & 0xf000) == ETH_CONFIG_RX_OFFSET2)
						ethernet_set_rx_offset2((u16)zdata & 1);
					else
						ethernet_set_multicast_hash((u16)zdata);
					break;
				case REG_ZZ_USBBLK_TX_HI: {
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
					usb_storage_write_block = ((u32) zdata) << 16;
#else
					usb_status = 0;
#endif
					break;
				}
			case REG_ZZ_USBBLK_TX_LO: {
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
				usb_storage_write_block |= zdata;
				if (usb_storage_available) {
					usb_status = USB_STATUS_BUSY;
					usb_write_pending = 1;
				} else {
					usb_status = 0;
					printf("[USB] TX but no storage available!\n");
				}
#else
				usb_status = 0;
#endif
				break;
			}
				case REG_ZZ_USBBLK_RX_HI: {
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
					usb_storage_read_block = ((u32) zdata) << 16;
#else
					usb_status = 0;
#endif
					break;
				}
			case REG_ZZ_USBBLK_RX_LO: {
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
				usb_storage_read_block |= zdata;
				if (usb_storage_available) {
					usb_status = USB_STATUS_BUSY;
					usb_read_pending = 1;
				} else {
					usb_status = 0;
					printf("[USB] RX but no storage available!\n");
				}
#else
				usb_status = 0;
#endif
				break;
			}
				case REG_ZZ_USB_STATUS: {
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
					//printf("[USB] write to status/blocknum register: %d\n", zdata);
					if (zdata==0) {
						// reset USB
						// FIXME memory leaks?
						//usb_storage_available = zz_usb_init();
					} else {
						// set number of blocks to read/write at once
						usb_read_write_num_blocks = zdata;
					}
#else
					usb_status = 0;
#endif
					break;
				}
				case REG_ZZ_USB_BUFSEL: {
					// FIXME: obsolete!
					break;
				}
				case REG_ZZ_USB_PROXY_CMD: {
					usb_proxy_status = 1;
					usb_proxy_pending_v2 =
						(zdata & ZZUSB_DOORBELL_V2) ? 1 : 0;
					usb_proxy_pending = 1;
					break;
				}
				case REG_ZZ_SDBLK_TX_HI: {
					sd_storage_write_block = ((u32) zdata) << 16;
					break;
				}
			case REG_ZZ_SDBLK_TX_LO: {
				sd_storage_write_block |= zdata;
				/* Always dispatch — sd_storage_write_blocks() returns
				 * 0xFF when the HDF is not open (no card, or closed
				 * after an f_sync failure), which the m68k driver then
				 * surfaces as an I/O error. The old "silently succeed"
				 * fallback when the availability flag was clear left
				 * the guest consuming whatever stale bytes were in the
				 * shared buffer. */
				sd_status = SD_STATUS_BUSY;
				sd_write_pending = 1;
				break;
			}
				case REG_ZZ_SDBLK_RX_HI: {
					sd_storage_read_block = ((u32) zdata) << 16;
					break;
				}
			case REG_ZZ_SDBLK_RX_LO: {
				sd_storage_read_block |= zdata;
				/* See REG_ZZ_SDBLK_TX_LO above: always dispatch so the
				 * read function can surface 0xFF for a closed HDF. */
				sd_status = SD_STATUS_BUSY;
				sd_read_pending = 1;
				break;
			}
				case REG_ZZ_SD_STATUS: {
					if (zdata == 0) {
						// TODO: implement SD reset/reinit
					} else {
						sd_read_write_num_blocks = zdata;
					}
					break;
				}
				case REG_ZZ_FWUP_LEN: {
					/* Length of the next WRITE chunk, in bytes. Latched
					 * separately so the m68k driver can stage data,
					 * write LEN, then write CMD = WRITE in one go. */
					fwup_pending_len = zdata & 0xFFFF;
					break;
				}
				case REG_ZZ_FWUP_CRC_HI:
					fw_update_crc_write_hi((uint16_t)zdata);
					break;
				case REG_ZZ_FWUP_CRC_LO:
					fw_update_crc_write_lo((uint16_t)zdata);
					break;
				case REG_ZZ_FWUP_CMD: {
					/* CMD register write triggers the operation. We
					 * defer the actual FatFs call to the main loop so
					 * the Zorro request can be ack'd promptly; the
					 * driver polls REG_ZZ_FWUP_STATUS for completion. */
					fwup_pending_cmd = zdata & 0xFFFF;
					/* Its chunk was staged in the USB aperture. */
					usb_proxy_aperture_written(ZZUSB_APERTURE_SIZE);
					/* The CRC armed for this command goes with it and is
					 * disarmed, so a later command never inherits it. */
					fwup_pending_has_crc = fw_update_crc_take(&fwup_pending_crc);
					fwup_status = FWUP_STATUS_BUSY;
					/* A new command replaces one not yet queued. */
					fwup_staged = 0;
					fwup_pending = 1;
					break;
				}
				case REG_ZZ_SD_BOOT_CMD: {
					/* BOOT_CMD encoding: bits [3:0] = cmd, [15:4] = chunk.
					 * Single 16-bit register write from the m68k driver. */
					uint16_t cmd_word = (uint16_t)zdata;
					uint32_t cmd = cmd_word & 0xFU;
					if (cmd >= 1U && cmd < 10U) {
						sd_boot_status = SD_STATUS_BUSY;
						sd_boot_pending = cmd_word;
					} else {
						printf("[SD] BOOT_CMD: cmd %lu out of range\n",
						       (unsigned long)cmd);
					}
					break;
				}
				case REG_ZZ_DEBUG: {
					//debug_lowlevel = zdata;
					break;
				}
				case REG_ZZ_DEBUG_TIMER: {
					if (!blitter_stats_control(zdata))
						audio_debug_timer(zdata);
					break;
				}
				case REG_ZZ_PRINT_CHR: {
					printf("%c",(int)(zdata&0xff));
					break;
				}
				case REG_ZZ_PRINT_HEX: {
					// print zdata has hex (follow up by \n via chr!)
					printf("%04x", (unsigned int)(zdata&0xffff));
					break;
				}
				case REG_ZZ_ALLOC_CLEAR_PROTOCOL: {
					/* Driver init handshake: only after this token
					 * does the ACC surface allocator honor
					 * u8_user[3] as a no-clear flag. Any other
					 * value drops back to always-clear. */
					alloc_clear_protocol_v2 =
						(zdata == ZZ_REG_ZZ_ALLOC_CLEAR_TOKEN);
					break;
				}
				case REG_ZZ_AUDIO_CONFIG: {
					// audio config
					uint16_t mask = (uint16_t)zdata;

					/* The audio fabric owns the formatter
					 * TX target from the first SDK
					 * producer bind (stream or media
					 * session, U2). Legacy/AHI register
					 * writes have no reply channel for
					 * BUSY, so reject their PLAY bit
					 * here rather than silently
					 * retargeting live fabric audio.
					 * Capture remains independently
					 * usable. */
					if (audio_fabric_output_busy())
						mask &= ~ZZ_AUDIO_CONFIG_PLAY;
					audio_set_interrupt_mask(mask);
					break;
				}
				case REG_ZZ_AAR_WINDOW_COPY_SRC_HI:
					if (z3)
						aar_copy.src_offset = (aar_copy.src_offset & 0xffffU) |
							((uint32_t)zdata << 16);
					break;
				case REG_ZZ_AAR_WINDOW_COPY_SRC_LO:
					if (z3)
						aar_copy.src_offset = (aar_copy.src_offset & 0xffff0000U) |
							(uint16_t)zdata;
					break;
				case REG_ZZ_AAR_WINDOW_COPY_DST_HI:
					if (z3)
						aar_copy.dst_offset = (aar_copy.dst_offset & 0xffffU) |
							((uint32_t)zdata << 16);
					break;
				case REG_ZZ_AAR_WINDOW_COPY_DST_LO:
					if (z3)
						aar_copy.dst_offset = (aar_copy.dst_offset & 0xffff0000U) |
							(uint16_t)zdata;
					break;
				case REG_ZZ_AAR_WINDOW_COPY_SRC_PITCH:
					if (z3)
						aar_copy.src_pitch = (uint16_t)zdata;
					break;
				case REG_ZZ_AAR_WINDOW_COPY_DST_PITCH:
					if (z3)
						aar_copy.dst_pitch = (uint16_t)zdata;
					break;
				case REG_ZZ_AAR_WINDOW_COPY_ROW_BYTES:
					if (z3)
						aar_copy.row_bytes = (uint16_t)zdata;
					break;
				case REG_ZZ_AAR_WINDOW_COPY_ROWS:
					if (z3) {
						aar_copy_status = ZZ_AAR_WINDOW_COPY_INVALID;
						video_get_scanout_span(&scanout.address, &scanout.bytes,
								       &scanout.split_address);
						if (aar_window_copy_rows(&aar_copy, (uint16_t)zdata,
									 &scanout, aar_window_copy_card_ptr)) {
							/* Order cached staging stores before the Zorro ACK too. */
							__asm__ volatile("dsb st" ::: "memory");
							aar_copy_status = ZZ_AAR_WINDOW_COPY_OK;
						}
					}
					break;
				case REG_ZZ_CPU_CLOCK:
					cpu_clock_set(zdata, module_now);
					break;
				case REG_ZZ_Z3_WRITE:
					/* Live bus level, read back through
					 * ZZ_CONFIG_KEY_Z3_WRITE. */
					z3_write_set((uint16_t)zdata);
					break;
				case REG_ZZ_RASTERIX_CLOCK:
					/* Live clock policy, read back through
					 * ZZ_CONFIG_KEY_RASTERIX_CLOCK. */
					if (z3)
						(void)zzm_minigl_rasterix_clock_set(zdata);
					break;

				case REG_ZZ_AAR_SCALE_TARGET:
					if (z3) {
						struct aar_scale_target target;

						aar_scale_status = ZZ_AAR_SCALE_TARGET_INVALID;
						if (aar_scale_target_from_args(&aar_copy, (uint16_t)zdata,
									       &target) &&
						    zzapp_services_scale_target(&target))
							aar_scale_status = ZZ_AAR_SCALE_TARGET_OK;
					}
					break;
				case REG_ZZ_SDK_DOORBELL:
					sdk_mailbox_register_events |= SDK_MAILBOX_EVENT_DOORBELL;
					sdk_diag_doorbell_count++;
					break;
				case REG_ZZ_SDK_IRQ_ACK:
					if (zdata & 1) {
						sdk_mailbox_register_events |=
							SDK_MAILBOX_EVENT_IRQ_ACK;
						sdk_diag_irq_ack_count++;
					}
					if (zdata & 2) {
						sdk_mailbox_register_events |=
							SDK_MAILBOX_EVENT_IRQ_ENABLE;
					}
					if (zdata & 4) {
						sdk_mailbox_register_events |=
							SDK_MAILBOX_EVENT_IRQ_DISABLE;
					}
					break;

				// ARM core 1 execution: the pre-v2.x REG_ZZ_ARM_RUN "upload a
				// raw ARM blob and run it on core 1" launch has been removed
				// (core 1 is the dual-core scheduler worker). The argv/event
				// registers below are inert with no app to launch.
				case REG_ZZ_ARM_ARGC:
					arm_run_env->argc = zdata;
					break;
				case REG_ZZ_ARM_ARGV0:
					arm_run_env->argv[0] = ((u32) zdata) << 16;
					break;
				case REG_ZZ_ARM_ARGV1:
					arm_run_env->argv[0] |= zdata;
					break;
				case REG_ZZ_ARM_ARGV2:
					arm_run_env->argv[1] = ((u32) zdata) << 16;
					break;
				case REG_ZZ_ARM_ARGV3:
					arm_run_env->argv[1] |= zdata;
					break;
				case REG_ZZ_ARM_ARGV4:
					arm_run_env->argv[2] = ((u32) zdata) << 16;
					break;
				case REG_ZZ_ARM_ARGV5:
					arm_run_env->argv[2] |= zdata;
					break;
				case REG_ZZ_ARM_ARGV6:
					arm_run_env->argv[3] = ((u32) zdata) << 16;
					break;
				case REG_ZZ_ARM_ARGV7:
					arm_run_env->argv[3] |= zdata;
					break;
				case REG_ZZ_ARM_EV_CODE:
					arm_app_input_event(zdata);
					break;
				case REG_ZZ_AUDIO_SWAB:
					{
						int byteswap = 1;
						if (zdata&(1<<15)) byteswap = 0;
						audio_offset = (zdata&0x7fff)<<8; // *256
						/* Fabric-owned output: the
						 * compositor is the sole TX
						 * writer; the legacy window
						 * write is dropped. */
						if (!audio_fabric_output_busy())
							audio_buffer_collision = audio_swab(
								audio_scale, audio_offset, byteswap);

						break;
					}
				case REG_ZZ_AUDIO_SCALE:
					audio_scale = zdata;
					audio_set_capture_frames((uint16_t)zdata);
					break;
				case REG_ZZ_AUDIO_PARAM:
					printf("[REG_ZZ_AUDIO_PARAM] %lx\n", zdata);

					if (zdata<ZZ_NUM_AUDIO_PARAMS) {
						audio_param = zdata;
					} else {
						audio_param = 0;
					}
					break;
				case REG_ZZ_AUDIO_VAL:
					printf("[REG_ZZ_AUDIO_VAL] %lx\n", zdata);

					audio_params[audio_param] = zdata;
					if (audio_param == AP_TX_BUF_OFFS_LO) {
						uint8_t* addr = (uint8_t*)video_state->framebuffer +
								((audio_params[AP_TX_BUF_OFFS_HI]<<16)|audio_params[AP_TX_BUF_OFFS_LO]);
						if (audio_fabric_output_busy()) {
							printf("[audio] TX owner busy\n");
						} else if (((uint32_t)addr-(uint32_t)video_state->framebuffer)<0x100000*128) {
							audio_set_tx_buffer(addr);
							audio_request_init = 1;
						} else {
							printf("[audio] illegal tx address: 0x%p\n", addr);
						}
					} else if (audio_param == AP_RX_BUF_OFFS_LO) {
						uint8_t* addr = (uint8_t*)video_state->framebuffer +
								((audio_params[AP_RX_BUF_OFFS_HI]<<16)|audio_params[AP_RX_BUF_OFFS_LO]);
						if (((uint32_t)addr-(uint32_t)video_state->framebuffer)<0x100000*128) {
							audio_set_rx_buffer(addr);
							audio_request_init = 1;
						} else {
							printf("[audio] illegal tx address: 0x%p\n", addr);
						}
					} else if (audio_scene_register_write_blocked(
							(uint32_t)audio_param)) {
						/* R2: master-chain params 9-22
						 * are only writable through
						 * scene operations, and the raw
						 * DSP upload stays closed
						 * behind the same authority. */
						printf("[audio] param %d rejected: scene module owns the master chain\n",
							audio_param);
					}
					/* AP_DSP_UPLOAD and the master-chain setters
					 * (params 8-22) never reach a live branch
					 * here: audio_scene_init() claims authority
					 * before the request loop starts, so the
					 * gate above rejects them unconditionally.
					 * The scene module is the only DSP writer. */
					break;
				// REG_ZZ_DECODER_PARAM / _VAL / _FIFO and REG_ZZ_DECODE:
				// the legacy register-driven MP3 decoder was removed with
				// the MHI modernization (its only consumer). MP3 decode
				// runs through the SDK audio-stream sessions on core 1,
				// with SDK_OP_AUDIO_STREAM_PLAY binding a session to the
				// AX output. Writes to those registers are ignored.
				}
			}

			// ack the write, set bit 31 in register 0
			mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG0, (1 << 31));
			need_req_ack = 1;
		} else if (readreq) {
			uint32_t zaddr = mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG0);

			if (debug_lowlevel) {
				printf("READ: %08lx\n",zaddr);
			}
			u32 z3 = (zstate_raw & (1 << 25));

			if (zaddr >= MNT_FB_BASE || zaddr >= MNT_REG_BASE + 0x2000) {
				u8* ptr = (u8*) FRAMEBUFFER_ADDRESS;

				if (zaddr >= MNT_FB_BASE) {
					// read from framebuffer / generic memory
					ptr = ptr + zaddr - MNT_FB_BASE;
				} else if (zaddr < MNT_REG_BASE + 0x6000) {
					// 0x0000-0x1fff: read from ethernet RX frame
					// used by Z2
					ptr = (u8*) (ethernet_current_receive_ptr() + zaddr - (MNT_REG_BASE + 0x2000));
				} else if (zaddr < MNT_REG_BASE + 0x6000 + BOOT_ROM_SIZE) {
					// 0x6000..(0x6000+BOOT_ROM_SIZE): boot ROM.
					// Must clamp to BOOT_ROM_SIZE — boot_rom_init() only
					// initializes/flushes that many bytes, and the FPGA
					// maps the rest of the pre-framebuffer window to
					// other DDR regions (ethernet TX frame etc.), so
					// reads past here would expose uninitialized memory.
					ptr = (u8*) (BOOT_ROM_ADDRESS + zaddr - (MNT_REG_BASE + 0x6000));
				} else if (zaddr < MNT_REG_BASE + 0xa000) {
					// 0x8000..0x9fff: ethernet TX frame (matches the
					// FPGA's AXI-DMA mapping so both bulk-path and
					// ARM-serviced accesses see the same bytes).
					ptr = (u8*) ((UINTPTR)TX_FRAME_ADDRESS + zaddr - (MNT_REG_BASE + 0x8000));
				} else if (zaddr < MNT_REG_BASE + 0x10000) {
					ptr = (u8*) (USB_BLOCK_STORAGE_ADDRESS + zaddr - (MNT_REG_BASE + 0xa000));
				}

				if (z3) {
					u32 b1 = ptr[0] << 24;
					u32 b2 = ptr[1] << 16;
					u32 b3 = ptr[2] << 8;
					u32 b4 = ptr[3];
					mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG1,
							b1 | b2 | b3 | b4);
				} else {
					if (zaddr >= MNT_REG_BASE + 0x6000 && zaddr < MNT_REG_BASE + 0x8000) {
						// autoboot rom
						u16 ubyte = ptr[0] << 8;
						u16 lbyte = ptr[1];
						mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG1, ubyte | lbyte);
					} else {
						u16 ubyte = ptr[0] << 8;
						u16 lbyte = ptr[1];
						mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG1, ubyte | lbyte);
					}
				}
			} else if (zaddr >= MNT_REG_BASE) {
				// read ARM "register"
				uint32_t data = 0;
				uint32_t zaddr32 = zaddr & 0xffffffc;

				//printf("REGR: %lx (%d)\n", zaddr, zaddr & 2);

				switch (zaddr32) {
					case REG_ZZ_VBLANK_STATUS:
						data = (zstate_raw & (1 << 21));
						break;
					case REG_ZZ_BLITTER_ASYNC:
						/* the driver's WaitBlitter: the queue
						 * is empty by now */
						data = blitter_async_read(video_state);
						break;
					case REG_ZZ_BLITTER_BATCH:
						/* everything queued is drawn by now */
						data = blitter_batch_read(z3 != 0);
						break;
					case REG_ZZ_ARM_EV_SERIAL:
						data = arm_app_output_event();
						break;
					case REG_ZZ_ETH_MAC_HI: {
						uint8_t* mac = ethernet_get_mac_address_ptr();
						data = mac[0] << 24 | mac[1] << 16 | mac[2] << 8 | mac[3];
						break;
					}
					case REG_ZZ_ETH_MAC_LO: {
						uint8_t* mac = ethernet_get_mac_address_ptr();
						data = ethernet_mac_lo_word(mac);
						break;
					}
					case REG_ZZ_ETH_RX_FRAMES:
						/* aligned: the value is the high half */
						data = (u32)ethernet_get_rx_frames() << 16;
						break;
					case REG_ZZ_ETH_TX_STATUS:
						/* aligned: the status is the high half */
						data = (u32)ethernet_get_tx_status() << 16;
						break;
					case REG_ZZ_ETH_TX:
						// FIXME this is probably wrong (doesn't need swapping?)
						data = (ethernet_send_result & 0xff) << 24
								| (ethernet_send_result & 0xff00) << 16;
						break;
					case REG_ZZ_FW_VERSION:
						data = (REVISION_MAJOR << 24 | REVISION_MINOR << 16 |
						        REVISION_PATCH);
						break;
					case REG_ZZ_SDK_MAGIC:
						/* The Zorro II mailbox appears with the
						 * aperture ACK: sample it now rather than
						 * waiting for the main-loop poll. */
						activate_aperture_layout_if_acknowledged();
						sdk_mailbox_activate();
						data = (SDK_MAILBOX_REG_MAGIC_VALUE << 16)
						     | ((SDK_MAILBOX_ABI_MAJOR << 8) | SDK_MAILBOX_ABI_MINOR);
						break;
					case REG_ZZ_SDK_MAILBOX_HI:
						activate_aperture_layout_if_acknowledged();
						sdk_mailbox_activate();
						data = sdk_mailbox_address();
						break;
					case REG_ZZ_SDK_DOORBELL:
						sdk_mailbox_activate();
						data = sdk_mailbox_status();
						break;
					case REG_ZZ_SDK_DIAG_WRITE:
						data = ((sdk_diag_last_reg_write_addr & 0xffff) << 16)
						     | ((sdk_diag_last_reg_write_ds & 0xf) << 12)
						     | ((sdk_diag_task_count & 0xff) << 4)
						     | (sdk_mailbox_register_events & 0xf);
						break;
					case REG_ZZ_SDK_DIAG_DATA:
						data = ((sdk_diag_last_reg_write_data & 0xffff) << 16)
						     | ((sdk_diag_irq_ack_count & 0xff) << 8)
						     | (sdk_diag_doorbell_count & 0xff);
						break;
					case REG_ZZ_SDK_DIAG_ZADDR:
						data = sdk_diag_last_reg_write_raw_addr;
						break;
					case REG_ZZ_AAR_WINDOW_COPY_STATUS:
						if (z3)
							data = ZZ_AAR_WINDOW_COPY_MAGIC | aar_copy_status;
						break;
					case REG_ZZ_AAR_SCALE_TARGET:
						if (z3)
							data = ZZ_AAR_SCALE_TARGET_MAGIC | aar_scale_status;
						break;
					case REG_ZZ_AAR_SCANOUT_BLANK:
						if (z3)
							data = ZZ_AAR_SCANOUT_BLANK_MAGIC |
								video_scanout_blank_in_us(zstate_raw);
						break;
					case REG_ZZ_USB_STATUS:
						data = usb_status << 16;
						break;
					case REG_ZZ_USB_CAPACITY: {
#if ENABLE_LEGACY_USB_BLOCK_STORAGE
						if (usb_storage_available) {
							data = zz_usb_storage_capacity(0);
						} else {
							data = 0;
						}
#else
						data = 0;
#endif
						data |= usb_proxy_status;
						break;
					}
					case REG_ZZ_TEMPERATURE: {
						// includes REG_ZZ_VOLTAGE_AUX in lower 16 bits
						data = (((uint32_t)(xadc_get_temperature()*10.0)) << 16) | ((uint32_t)(xadc_get_aux_voltage()*100.0));
						break;
					}
					case REG_ZZ_VOLTAGE_INT: {
						data = ((int16_t)(xadc_get_int_voltage()*100.0)) << 16;
						data |= video_firmware_capabilities();
						break;
					}
				case REG_ZZ_CONFIG_KEY: {
					// value of the selected ZZ9000.CFG key in the
					// upper half, present flag in the lower half
					// (REG_ZZ_CONFIG_PRESENT on Z2)
					uint16_t present = 0;
					uint16_t value;
					if (config_query_key >= ZZ_CONFIG_KEY_RTG_GEOM_LINE &&
					    config_query_key <= ZZ_CONFIG_KEY_RTG_GEOM_MODESEL) {
						value = video_rtg_diag_value(
							config_query_key, &present);
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_GAMMA) {
						/* Runtime applied gamma, not the raw
						 * file value: 0 means the loaded
						 * bitstream has no LUT stage. */
						value = video_gamma_query(&present);
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_GAMMA_BOOT) {
						/* The gamma an Amiga reset restores, same
						 * 0 = no LUT stage convention as key 35. */
						value = video_gamma_boot_query(&present);
					} else if (config_query_key == ZZ_CONFIG_KEY_CPU_CLOCK) {
						value = cpu_clock_query(&present);
					} else if (config_query_key == ZZ_CONFIG_KEY_Z3_WRITE) {
						value = z3_write_query(&present);
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_CPU_OVERCLOCK) {
						/* 0 at the boot clock and once clock
						 * control stopped: the card is then
						 * at 667 or parked at 500 MHz. */
						uint16_t control;

						(void)cpu_clock_query(&control);
						value = control ?
							(uint16_t)cpu_clock_overclock_mhz() : 0;
						present = 1;
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_RASTERIX_CLOCK) {
						/* live CSR state, Zorro III only */
						value = 0;
						if (z3)
							value = zzm_minigl_rasterix_clock_query(
								&present);
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_P2D_MASK) {
						/* OP_P2D_MASK is in this image. */
						value = ZZ_P2D_MASK_ABI;
						present = 1;
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_TRANSPARENT_BLIT) {
						value = ZZ_TRANSPARENT_BLIT_ABI;
						present = 1;
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_SCROLL_COPY_PROFILE) {
						/* gfx.c in this image has the burst scroll copy */
						value = ZZ_SCROLL_COPY_PROFILE;
						present = 1;
					} else if (config_query_key >=
					           ZZ_CONFIG_KEY_VCAP_GEOMETRY_REQUEST_WIDTH &&
					           config_query_key <=
					           ZZ_CONFIG_KEY_VCAP_GEOMETRY_STATUS) {
						value = video_videocap_geometry_value(
							config_query_key, &present);
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_VCAP_GEOMETRY_REGS) {
						/* the dedicated geometry registers exist */
						value = VCAP_GEOMETRY_REGS_ABI;
						present = 1;
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_HOST_REBOOT) {
						value = host_reboot_query(
							&host_reboot_request, &present);
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_FWUP_CRC) {
						value = fw_update_crc_query(&present);
					} else if (config_query_key ==
					           ZZ_CONFIG_KEY_SCANOUT_FORMAT) {
						/* runtime bitstream capability, not file content */
						value = video_scanout_format_query(&present);
					} else if (config_query_key >=
					           ZZ_CONFIG_KEY_BUILD_ID_HI &&
					           config_query_key <=
					           ZZ_CONFIG_KEY_BUILD_DIRTY) {
						/* which build this image is, not file content */
						value = build_id_query(config_query_key,
							ZZ9000_BUILD_GIT, ZZ9000_BUILD_DIRTY,
							&present);
					} else {
						value = zz_config_query(
							config_query_key, &present);
					}
					data = ((uint32_t)value << 16) | present;
					break;
				}
					case REG_ZZ_CONFIG_FILE: {
						// status in the upper half, staged byte count
						// in the lower half (REG_ZZ_CONFIG_FILE_LEN on Z2)
						data = ((uint32_t)config_file_status << 16)
						     | (config_file_len & 0xffff);
						break;
					}
					case REG_ZZ_CONFIG: {
						data = (amiga_interrupt_get())<<16;
						break;
					}
					case REG_ZZ_AUDIO_SWAB: {
						// misc status bits (low word was the legacy MP3
						// FIFO read index; that decoder is gone)
						data = (audio_buffer_collision)<<16;
						break;
					}
					case REG_ZZ_AUDIO_CONFIG: {
						/* F4 and F6 share this 32-bit read group: codec
						 * presence is the F4 word and RX status is F6. */
						data = zz_audio_config_read_pack(
						    (uint16_t)adau_enabled |
						        ZZ_AUDIO_CONFIG_TX_STATUS_CAPABLE,
						    audio_get_rx_status());
						break;
					}
					case REG_ZZ_CVMODE: {
						/* Custom modeline commit status
						 * (IDLE/OK/INVALID/CLOCK_FAILED)
						 * in the upper half: a Z2 word read
						 * of 0x58 and a Z3 group read both
						 * resolve it. */
						data = ((uint32_t)video_custom_status()) << 16;
						break;
					}
					case REG_ZZ_AUDIO_TX_STATUS: {
						data = ((uint32_t)audio_get_tx_status()) << 16;
						break;
					}
					case REG_ZZ_DECODER_VAL: {
						// legacy MP3 decoder removed; reads as 0
						data = 0;
						break;
					}
					/* 0xa6 is the low word of the 0xa4 group; 0xa4 itself is
					 * the write-only ARM argv interface and reads 0. */
					case REG_ZZ_ARM_ARGV7: {
						data = ethernet_get_rx_meta();
						break;
					}
					case REG_ZZ_ETH_RX_STATUS: {
						data = ((uint32_t)ethernet_get_rx_status() << 16)
						     | ethernet_get_rx_stats();
						break;
					}
					case REG_ZZ_SD_STATUS: {
						data = sd_status << 16;
						break;
					}
					case REG_ZZ_SD_CAPACITY: {
						if (sd_storage_available_flag) {
							data = sd_storage_capacity();
						} else {
							data = 0;
						}
						break;
					}
					case REG_ZZ_SD_BOOT_STATUS: {
						data = sd_boot_status << 16;
						break;
					}
					case REG_ZZ_FWUP_LEN: {
						/* REG_ZZ_FWUP_STATUS (0xCE) shares its 4-byte
						 * read group with REG_ZZ_FWUP_LEN (0xCC): the
						 * switch key above is zaddr & 0xfffffffc, so a
						 * read of 0xCE lands on this case. Put status
						 * in the low 16 bits — a Z2 read of 0xCE then
						 * picks the lower half, and a Z3 read of 0xCC
						 * picks the full word with status in the low
						 * half (LEN is write-only, upper half ignored). */
						data = fwup_status;
						break;
					}
				}

				if (z3) {
					mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG1, data);
				} else {
					mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG1,
						ethernet_zorro16(data, zaddr));
				}
			}

			// ack the read, set bit 30 in register 0
			mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG0, (1 << 30));
			need_req_ack = 2;
		} else {
			// there are no read/write requests, we can do other housekeeping

			if (usb_proxy_deferred_command != USB_PROXY_DEFERRED_NONE)
				usb_proxy_poll_deferred_command();
			/* Sideband ISO/QUERY_CAPS commands also run while a control or
			 * bulk transfer is in flight, as realtime audio needs them. */
			if (bg_due &&
			    ((!usb_proxy_pending &&
			      usb_proxy_deferred_command == USB_PROXY_DEFERRED_NONE) ||
			     usb_proxy_deferred_command ==
				USB_PROXY_DEFERRED_ASYNC_XFER))
				usb_proxy_poll_maintenance();
			if (usb_proxy_pending &&
			    usb_proxy_deferred_command == USB_PROXY_DEFERRED_NONE) {
				volatile struct ZZUSBCommand *proxy_cmd =
					(volatile struct ZZUSBCommand *)USB_BLOCK_STORAGE_ADDRESS;
				volatile struct ZZUSBProtocolExtension *proxy_ext =
					(volatile struct ZZUSBProtocolExtension *)
						(USB_BLOCK_STORAGE_ADDRESS + ZZUSB_CMD_SIZE);
				uint8_t *proxy_data =
					(uint8_t *)USB_BLOCK_STORAGE_ADDRESS + ZZUSB_DATA_OFFSET;
				uint32_t data_length;
				uint32_t request_id;
				uint32_t request_epoch;
				uint16_t command;
				uint16_t direction;
				uint16_t result;
				int is_v2 = usb_proxy_pending_v2;
				int request_matches;

				usb_proxy_pending = 0;
				usb_proxy_pending_v2 = 0;
				/* The header now, the payload once its length is
				 * checked: invalidating the whole 24 KiB aperture
				 * through L1 and L2 cost about 70 us a request. */
				Xil_DCacheInvalidateRange((u32)proxy_cmd,
				                          ZZUSB_V2_HEADER_SIZE);
				__asm__ __volatile__("dsb" ::: "memory");

				memcpy(&usb_proxy_cmd_snapshot, (const void *)proxy_cmd,
				       sizeof(usb_proxy_cmd_snapshot));
				if (is_v2) {
					memcpy(&usb_proxy_ext_snapshot, (const void *)proxy_ext,
					       sizeof(usb_proxy_ext_snapshot));
					request_id =
						be32(&usb_proxy_ext_snapshot.request_id);
					request_epoch =
						be32(&usb_proxy_ext_snapshot.controller_epoch);
				} else {
					memset(&usb_proxy_ext_snapshot, 0,
					       sizeof(usb_proxy_ext_snapshot));
					request_id = 0;
					request_epoch = 0;
					/* Version 1 payloads reach the diagnostic page. */
					usb_proxy_aperture_written(ZZUSB_APERTURE_SIZE);
				}

				result = zzusb_validate_command(
					&usb_proxy_cmd_snapshot, &usb_proxy_ext_snapshot,
					is_v2, usb_proxy_get_controller_epoch());
				data_length = be32(&usb_proxy_cmd_snapshot.data_length);
				direction = be16(&usb_proxy_cmd_snapshot.direction);
				command = be16(&usb_proxy_cmd_snapshot.cmd);
				clock_work |= result == ZZUSB_STATUS_OK &&
					(command == ZZUSB_CMD_CONTROL_XFER ||
					 command == ZZUSB_CMD_BULK_XFER ||
					 command == ZZUSB_CMD_ISO_XFER ||
					 command == ZZUSB_CMD_ISO_QUEUE);
				if (result == ZZUSB_STATUS_OK &&
				    usb_proxy_can_stage_payload() && data_length != 0 &&
				    (direction == 0 ||
				     command == ZZUSB_CMD_ISO_QUEUE)) {
					Xil_DCacheInvalidateRange((u32)proxy_data,
					                          data_length);
					__asm__ __volatile__("dsb" ::: "memory");
					memcpy(usb_proxy_data_snapshot, proxy_data, data_length);
				}

				if (result == ZZUSB_STATUS_OK) {
					result = usb_proxy_handle_command(
						&usb_proxy_cmd_snapshot, &usb_proxy_ext_snapshot,
						usb_proxy_data_snapshot, is_v2);
				}
				result = usb_proxy_bound_reply(result, is_v2);

				Xil_DCacheInvalidateRange((u32)proxy_cmd,
				                         ZZUSB_V2_HEADER_SIZE);
				__asm__ __volatile__("dsb" ::: "memory");
				request_matches = usb_proxy_request_matches(
					proxy_cmd, proxy_ext, &usb_proxy_cmd_snapshot,
					request_id, request_epoch, is_v2);

				if (request_matches) {
					if (command == ZZUSB_CMD_DIAG_SNAPSHOT &&
					    result == ZZUSB_STATUS_OK)
						usb_proxy_publish_diagnostics(
							(volatile void *)USB_BLOCK_STORAGE_ADDRESS, 0U);
					usb_proxy_publish_reply_payload(result);
					if (result == ZZUSB_STATUS_PENDING) {
						if (usb_proxy_async_xfer_pending())
							usb_proxy_deferred_command =
								USB_PROXY_DEFERRED_ASYNC_XFER;
						else if (command == ZZUSB_CMD_RESET_PORT)
							usb_proxy_deferred_command =
								USB_PROXY_DEFERRED_RESET_PORT;
						usb_proxy_deferred_is_v2 = is_v2;
						usb_proxy_deferred_request_id = request_id;
						usb_proxy_deferred_request_epoch = request_epoch;
						usb_proxy_deferred_controller_epoch =
							usb_proxy_get_controller_epoch();
					}
					put_be16(&usb_proxy_cmd_snapshot.status, result);
					memcpy((void *)proxy_cmd, &usb_proxy_cmd_snapshot,
					       sizeof(usb_proxy_cmd_snapshot));
					if (is_v2) {
						memcpy((void *)proxy_ext, &usb_proxy_ext_snapshot,
						       sizeof(usb_proxy_ext_snapshot));
					}
					Xil_DCacheFlushRange((u32)proxy_cmd,
					                     ZZUSB_V2_HEADER_SIZE);
					__asm__ __volatile__("dsb" ::: "memory");
					if (result != ZZUSB_STATUS_PENDING &&
					    zzusb_wants_done_irq(&usb_proxy_cmd_snapshot,
					                         is_v2))
						amiga_interrupt_set(AMIGA_INTERRUPT_USB_DONE);
				} else {
					usb_proxy_note_late_completion(
						&usb_proxy_cmd_snapshot, &usb_proxy_ext_snapshot,
						is_v2);
					usb_proxy_advance_controller_epoch();
				}

				usb_proxy_status = 0;
				if (is_v2 && command != ZZUSB_CMD_DIAG_SNAPSHOT)
					usb_proxy_publish_diagnostics(
						(volatile void *)USB_BLOCK_STORAGE_ADDRESS, 0U);
			}

			/* Background work of an idle pass, once per run of the
			 * housekeeping timer: an idle pass that only looks for events
			 * is over before the next Zorro request has to wait for it. */
			if (bg_due) {
			bg_due = 0;
			{
				// service the ethernet state machine every 10 ms; the old
				// idle-iteration counter left it starved for seconds
				XTime eth_now;
				XTime_GetTime(&eth_now);
				if (eth_now - eth_task_last_run > (COUNTS_PER_SECOND / 100)) {
					ethernet_task();
					eth_task_last_run = eth_now;
				}
			}

			// keep the AX TX ring fed from a bound audio-stream session
			// (SDK_OP_AUDIO_STREAM_PLAY); no-op when nothing is bound
			sdk_mailbox_audio_playback_pump();
			// finish client-closed FLAC/Vorbis streams whose decoder
			// heap is released on core 1; no-op when none is closing
			sdk_mailbox_audio_stream_reap();
			// Decode codec leases and convert source periods on the
			// main loop so the fabric ISR only copies staged periods.
			audio_fabric_lease_poll();
			// render the wavetable voice engine into its fabric slot
			// and drain its command ring; no-op without a session
			audio_voice_session_poll();
			} /* bg_due */

			if (sdk_mailbox_register_events) {
				uint32_t events = sdk_mailbox_register_events;
				sdk_mailbox_register_events = 0;
				if (events & SDK_MAILBOX_EVENT_IRQ_DISABLE)
					sdk_mailbox_irq_disable();
				if (events & SDK_MAILBOX_EVENT_IRQ_ACK)
					sdk_mailbox_ack_irq();
				if (events & SDK_MAILBOX_EVENT_IRQ_ENABLE)
					sdk_mailbox_irq_enable();
				SDK_MAILBOX_TASK();
				if (events & SDK_MAILBOX_EVENT_DOORBELL) {
					sdk_mailbox_doorbell();
					zzm_minigl_doorbell();
				}
				sdk_diag_task_count++;
			}

#if SDK_ENABLE_HDL_DOORBELL
			if (zstate & MNTZORRO_STATUS_SDK_IRQ_ACK) {
				sdk_mailbox_ack_irq();
				mntzorro_pulse_control(MNTZORRO_CTRL_SDK_IRQ_ACK_CLEAR);
				SDK_MAILBOX_TASK();
				sdk_diag_task_count++;
			}
			if (zstate & MNTZORRO_STATUS_SDK_DOORBELL) {
				clock_work = 1;
				sdk_mailbox_doorbell();
				zzm_minigl_doorbell();
				mntzorro_pulse_control(MNTZORRO_CTRL_SDK_DOORBELL_CLEAR);
				/* Core 0 records the doorbell and wakes core 1; it never
				 * parses wire packets, including after a core-1 fault. */
				SDK_MAILBOX_TASK();
				sdk_diag_task_count++;
			}
#endif
			sdk_mailbox_poll_divider++;
#if MAILBOX_POLL_DEADLINE_US > 0
			/* A scan is also due once MAILBOX_POLL_DEADLINE_US has passed
			 * since the last one, whatever triggered it, so a request waits
			 * for the first idle pass after that and not for the 256th.
			 * Only idle passes (no Zorro read or write in service) check
			 * it. Both ends of the interval are top-of-pass timer reads
			 * (module_now), so the scan comes after DEADLINE give or take
			 * one pass, plus any long work in the passes between; this is
			 * not a hard real-time bound. The periodic pass is not counted
			 * here: its scan below restarts the deadline too. */
			if (mailbox_poll_deadline_due(sdk_mailbox_poll_divider,
			                              module_now, sdk_mailbox_last_scan,
			                              MAILBOX_POLL_DEADLINE_TICKS)) {
				SDK_MAILBOX_TASK();
				sdk_diag_task_count++;
			}
#endif
			if ((sdk_mailbox_poll_divider & 0xffU) == 0) {
				SDK_MAILBOX_TASK();
				sdk_diag_task_count++;

				// surface coprocessor (core1) crashes; the slot owns its
				// cache line, so the invalidate cannot drop core0 data
				Xil_DCacheInvalidateRange((INTPTR)&core1_fault,
						sizeof(core1_fault));
				if (core1_fault.code != CORE_FAULT_NONE &&
				    core1_fault.code != core1_fault_reported) {
					printf("[core2] coprocessor core FAULT, code %lu\n",
					       (unsigned long)core1_fault.code);
					core1_fault_reported = core1_fault.code;
				}
			}

			minigl_reset_poll();
			{
				enum zorro_reset_event reset_event =
					zorro_reset_watch_step(&reset_watch, zstate);

				if (watch_last != 0U && module_now - watch_last > watch_gap_max)
					watch_gap_max = module_now - watch_last;
				watch_last = module_now;
				if (reset_event == ZORRO_RESET_CONFIGURED_UNSEEN) {
					/* The boot pass already reset the services; this
					 * only records that a pulse went unseen. */
					printf("[reset] Amiga configured the card %lu ms into "
					       "this session, no reset sampled (longest watch "
					       "gap %lu us)\r\n",
					       (unsigned long)((module_now - session_start) /
							       (COUNTS_PER_SECOND / 1000U)),
					       (unsigned long)(watch_gap_max /
							       (COUNTS_PER_SECOND / 1000000U)));
					session_start = module_now;
					session_writes = 0U;
					session_mode_set = 0;
					session_reported = 0;
					watch_gap_max = 0;
				} else if (reset_event != ZORRO_RESET_NONE) {
					if (reset_event == ZORRO_RESET_INFERRED)
						printf("[reset] pulse not sampled; card is unconfigured again\r\n");
					session_start = module_now;
					session_writes = 0U;
					session_mode_set = 0;
					session_reported = 0;
					watch_gap_max = 0;
					clock_work = 1;
					minigl_begin_amiga_reset();
					aar_copy = (struct aar_window_copy_args){0};
					aar_copy_status = ZZ_AAR_WINDOW_COPY_INVALID;
					aar_scale_status = ZZ_AAR_SCALE_TARGET_INVALID;
					zzapp_services_scale_targets_drop();
					blitter_regs_init(&blit_regs);
					videocap_backing_arm_pending = 1;
				}
				/* Once per session: 90 s without a mode set. Says
				 * whether the Amiga still talked to the card, and what
				 * it wrote last. */
				if (!session_mode_set && !session_reported &&
				    module_now - session_start > (XTime)90U * COUNTS_PER_SECOND) {
					printf("[reset] no RTG mode set 90 s into this Amiga "
					       "session: %lu register writes, the last at "
					       "0x%03lx %lu ms ago\r\n",
					       (unsigned long)session_writes,
					       (unsigned long)sdk_diag_last_reg_write_addr,
					       session_writes == 0U ? 0UL :
					       (unsigned long)((module_now - session_last_write) /
							       (COUNTS_PER_SECOND / 1000U)));
					session_reported = 1;
				}
			}
			if ((zstate & 0xff) != ZORRO_STATE_RESET &&
			    videocap_backing_arm_pending) {
				if (!video_videocap_backing_arm())
					printf("[video] videocap backing unavailable after reset\n");
				videocap_backing_arm_pending = 0;
			}

			if (audio_request_init) {
				audio_debug_timer(0);
				audio_init_i2s();
				audio_request_init = 0;
				audio_debug_timer(1);
			}

			// Check queued Ethernet frames and signal the Amiga.
			if (interrupt_enabled_ethernet) {
				int backlog = ethernet_get_backlog();

				if (backlog > 0 &&
				    !(amiga_interrupt_get() & AMIGA_INTERRUPT_ETH)) {
					XTime eth_irq_now;

					XTime_GetTime(&eth_irq_now);
					if (ethernet_irq_throttle_should_raise(
							&eth_irq_throttle, interrupt_enabled_ethernet,
							(uint16_t)backlog, get_frames_received(), 0,
							(uint32_t)eth_irq_now,
							ETH_IRQ_REPEAT_INTERVAL_TICKS)) {
						amiga_interrupt_set(AMIGA_INTERRUPT_ETH);
					}
				} else if (backlog == 0) {
					ethernet_irq_throttle_reset(&eth_irq_throttle);
				}
			}
		}

		if (need_req_ack) {
			u32 ack_spins = 0;
			while (1) {
				// 1. fpga needs to respond to flag bit 31 or 30 going high (signals request fulfilled)
				// 2. it does that by clearing the request bit
				// 3. we read register 3 until request bit (31:write, 30:read) goes to 0 again
				//
				u32 zstate = mntzorro_read(MNTZ_BASE_ADDR, MNTZORRO_REG3);
				u32 writereq = (zstate & (1 << 31));
				u32 readreq = (zstate & (1 << 30));
				if (need_req_ack == 1 && !writereq) // no more write request?
					break;
				if (need_req_ack == 2 && !readreq) // no more read request?
					break;
				if ((zstate & 0xff) == 0)
					break; // reset
				if (++ack_spins > 10000000) {
					printf("[zorro] request ack timeout (state %08lx)\n",
					       (unsigned long)zstate);
					break;
				}
			}
			mntzorro_write(MNTZ_BASE_ADDR, MNTZORRO_REG0, 0);
			need_req_ack = 0;
		}
		/* The Amiga has its acknowledge: draw what is queued, oldest
		 * first, until it asks for something again. The rest of this
		 * pass may touch a bitmap on its own account (the overlay poll
		 * of a housekeeping pass hands the desktop to core 1, and
		 * posting a PRESENT completion writes the PIP source); then
		 * everything queued is drawn here first. */
		if (blitter_queue_pending())
			clock_work |= blitter_queue_run_after_ack(video_state,
					hk_due || pip_present_task_queued(),
					zorro_request_pending);
		cpu_clock_poll(module_now, clock_work || audio_scene_busy);
		if (overclock_report_pending)
			overclock_report();

		/*
		 * Dual-core scheduler service. Harvest tasks core 1 finished and post
		 * their deferred completions on every pass, whether or not the pass
		 * served a request -- so results reach the Amiga promptly even while
		 * display-load Zorro traffic keeps core 0 in the write/read branches
		 * (exactly the contention case we offload for). Clients wait for
		 * these: on the housekeeping timer the display flip of a full-screen
		 * AAR app took 2.00 ms against 1.79 ms (FBNeo at 640x480 on an
		 * A4000/68060).
		 * The queue is opcode-agnostic; Phase 1 feeds it the crypto service,
		 * later phases add image/compression and MP3. The opportunistic inline
		 * SHORT-drain is gated on no Zorro request having been serviced this
		 * iteration. Dormant (a cheap empty-queue scan) until core 1 is enabled.
		 */
		scheduler_core0_poll((writereq || readreq) ? 1 : 0, 0);
		if (writereq || readreq)
			hk_saw_request = 1;
		if (hk_due) {
		/* The app records' leases and watchdog: 3.3 us with no app on
		 * the card, so on the timer. */
		zzapp_core0_poll();
		/* The voice poll only runs when no request was pending (see
		 * above): under steady Zorro traffic it polls here, rate
		 * limited to once per 2 ms. */
		if (hk_saw_request) {
			audio_fabric_lease_poll_busy();
			audio_voice_session_poll_busy();
		}

		/* P96 video overlay: enqueue the ISR-requested compose frame
		 * (the ISR itself must not touch the single-producer queue)
		 * and service deferred shadow frees. */
		overlay_main_poll(video_state);
		hk_saw_request = 0;
		} /* hk_due */
	}

	cleanup_platform();
	return 0;
}
