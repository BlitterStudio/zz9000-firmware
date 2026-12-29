/*
 * MNT ZZ9000 Amiga Graphics and Coprocessor Card Operating System (ZZ9000OS)
 *
 * Copyright (C) 2020-2026, Lucie L. Hartmann <lucie@mntre.com>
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

#ifndef ZZ_REGS_H
#define ZZ_REGS_H

#include "zz_custom_mode.h"

// Registers offsets relative to the register base, although the offset on the ARM side is always 0.
enum zz_reg_offsets {
  REG_ZZ_UNUSED_REG00   = 0x00,
  REG_ZZ_MODE           = 0x02,
  REG_ZZ_CONFIG         = 0x04,
  REG_ZZ_SPRITE_X       = 0x06,
  REG_ZZ_SPRITE_Y       = 0x08,
  REG_ZZ_PAN_HI         = 0x0A,
  REG_ZZ_PAN_LO         = 0x0C,
  REG_ZZ_VCAP_MODE      = 0x0E,
  
  REG_ZZ_X1             = 0x10,
  REG_ZZ_Y1             = 0x12,
  REG_ZZ_X2             = 0x14,
  REG_ZZ_Y2             = 0x16,
  REG_ZZ_ROW_PITCH      = 0x18,
  REG_ZZ_X3             = 0x1A,
  REG_ZZ_Y3             = 0x1C,
  REG_ZZ_RGB_HI         = 0x1E,

  REG_ZZ_RGB_LO         = 0x20,
  REG_ZZ_FILLRECT       = 0x22,
  REG_ZZ_COPYRECT       = 0x24,
  REG_ZZ_FILLTEMPLATE   = 0x26,
  REG_ZZ_BLIT_SRC_HI    = 0x28,
  REG_ZZ_BLIT_SRC_LO    = 0x2A,
  REG_ZZ_BLIT_DST_HI    = 0x2C,
  REG_ZZ_BLIT_DST_LO    = 0x2E,

  REG_ZZ_COLORMODE      = 0x30,
  REG_ZZ_SRC_PITCH      = 0x32,
  REG_ZZ_RGB2_HI        = 0x34,
  REG_ZZ_RGB2_LO        = 0x36,
  REG_ZZ_P2C            = 0x38,
  REG_ZZ_DRAWLINE       = 0x3A,
  REG_ZZ_P2D            = 0x3C,
  REG_ZZ_INVERTRECT     = 0x3E,

  REG_ZZ_USER1          = 0x40,
  REG_ZZ_USER2          = 0x42,
  REG_ZZ_USER3          = 0x44,
  REG_ZZ_USER4          = 0x46,
  REG_ZZ_SPRITE_BITMAP  = 0x48,
  REG_ZZ_SPRITE_COLORS  = 0x4A,
  REG_ZZ_VBLANK_STATUS  = 0x4C,
  REG_ZZ_VIDEOCAP_STATS = 0x4E,

  REG_ZZ_SCRATCH_COPY   = 0x50,
  REG_ZZ_CVMODE_PARAM   = 0x52,
  REG_ZZ_CVMODE_VAL     = 0x54,
  REG_ZZ_CVMODE_SEL     = 0x56,
  REG_ZZ_CVMODE         = 0x58,
  REG_ZZ_BLITTER_DMA_OP = 0x5A,
  REG_ZZ_ACC_OP         = 0x5C,
  REG_ZZ_SET_SPLIT_POS  = 0x5E,

  REG_ZZ_SET_FEATURE    = 0x60,
  REG_ZZ_UNUSED_REG62   = 0x62,
  /* write: output gamma in hundredths (20..500, 0 or 100 = off); read the
     applied value through ZZ_CONFIG_KEY_GAMMA. Needs MNTZORRO_CAP_GAMMA_LUT.
     The change lasts until the next Amiga reset, which restores the boot
     gamma (ZZ9000.CFG's gamma, else 100) that ZZ_CONFIG_KEY_GAMMA_BOOT
     reports. */
  REG_ZZ_GAMMA          = 0x64,
  /* write-only scan-out format override, 16 bits: ZZ_SCANOUT_FORMAT_NATIVE
     (0) shows the frame buffer in the current mode's own format,
     ZZ_SCANOUT_FORMAT_RGB4444_BE (1) shows a 16-bit 565 RTG screen as
     big-endian RGB 4-4-4-4. Other values are ignored. Detect it with
     ZZ_CONFIG_KEY_SCANOUT_FORMAT; docs/scanout-format.md has the rules. */
  REG_ZZ_SCANOUT_FORMAT = 0x66,
  /* read: asynchronous-send status, bit 15 = present, 14..0 frames done
     (ethernet.h ETH_TX_ASYNC).  Its own aligned register: the value is the
     high half of the longword the read switch answers with. */
  REG_ZZ_ETH_TX_STATUS  = 0x68,
  REG_ZZ_UNUSED_REG6A   = 0x6A,
  /* read: receive capacity, bit 15 = present, bits 14..0 = frames the
     firmware takes from the wire without dropping or pausing (ethernet.h
     ETH_RX_FRAMES_*).  Aligned register: the value is the high half. */
  REG_ZZ_ETH_RX_FRAMES  = 0x6C,
  REG_ZZ_UNUSED_REG6E   = 0x6E,

  REG_ZZ_AUDIO_SWAB     = 0x70,
  REG_ZZ_DECODER_FIFO   = 0x72,
  REG_ZZ_AUDIO_SCALE    = 0x74,
  REG_ZZ_AUDIO_PARAM    = 0x76,
  REG_ZZ_AUDIO_VAL      = 0x78,
  REG_ZZ_DECODER_PARAM  = 0x7A,
  REG_ZZ_DECODER_VAL    = 0x7C,
  REG_ZZ_DECODE         = 0x7E,

  REG_ZZ_ETH_TX         = 0x80,
  REG_ZZ_ETH_RX         = 0x82,
  REG_ZZ_ETH_MAC_HI     = 0x84,
  REG_ZZ_ETH_MAC_HI2    = 0x86,
  REG_ZZ_ETH_MAC_LO     = 0x88,
  /* Read: capability bits. Write: multicast hash set/clear/reset command. */
  REG_ZZ_ETH_CONFIG     = 0x8A,
  REG_ZZ_ETH_RX_STATUS  = 0x8C,
  REG_ZZ_ETH_RX_STATS   = 0x8E,

  REG_ZZ_ARM_RUN_HI     = 0x90,
  REG_ZZ_ARM_RUN_LO     = 0x92,
  REG_ZZ_ARM_ARGC       = 0x94,
  REG_ZZ_ARM_ARGV0      = 0x96,
  REG_ZZ_ARM_ARGV1      = 0x98,
  REG_ZZ_ARM_ARGV2      = 0x9A,
  REG_ZZ_ARM_ARGV3      = 0x9C,
  REG_ZZ_ARM_ARGV4      = 0x9E,

  REG_ZZ_ARM_ARGV5      = 0xA0,
  REG_ZZ_ARM_ARGV6      = 0xA2,
  REG_ZZ_ARM_ARGV7      = 0xA4,
  /* read: GEM checksum capabilities and the presented frame's RX verdict
     (ethernet.h ETH_RX_META_*); the low half of the 0xA4 longword. */
  REG_ZZ_ETH_RX_META    = 0xA6,
  /* write-only capture-window override (vcap_geometry_reg.h): WIDTH
     stages the width in captured words, COMMIT carries the height in
     source lines and applies the pair. Not blitter operands, unlike the
     REG_ZZ_USER2 + CARD_FEATURE_VIDEOCAP_GEOMETRY path kept for 2.9.0
     clients. Clients detect them with ZZ_CONFIG_KEY_VCAP_GEOMETRY_REGS. */
  REG_ZZ_VCAP_GEOMETRY_WIDTH  = 0xA8,
  REG_ZZ_VCAP_GEOMETRY_COMMIT = 0xAA,
  /* Write-only reboot sequence (host_reboot.h). Clients must first
     check ZZ_CONFIG_KEY_HOST_REBOOT. */
  REG_ZZ_HOST_REBOOT    = 0xAC,
  /* Write-only 32-bit CRC-32 of the next FWUP command's data, high then
     low word; the low word arms it (fw_update.h). Clients first check
     ZZ_CONFIG_KEY_FWUP_CRC. */
  REG_ZZ_FWUP_CRC_HI    = 0xAE,

  REG_ZZ_ARM_EV_SERIAL  = 0xB0,
  REG_ZZ_ARM_EV_CODE    = 0xB2,

  REG_ZZ_SDBLK_TX_HI    = 0xB4,
  REG_ZZ_SDBLK_TX_LO    = 0xB6,
  REG_ZZ_SDBLK_RX_HI    = 0xB8,
  REG_ZZ_SDBLK_RX_LO    = 0xBA,
  REG_ZZ_SD_STATUS       = 0xBC,
  REG_ZZ_FWUP_CRC_LO     = 0xBE,

  REG_ZZ_FW_VERSION     = 0xC0,
  REG_ZZ_SD_BOOT_CMD    = 0xC2,
  REG_ZZ_SD_BOOT_STATUS = 0xC4,
  REG_ZZ_SD_BOOT_INFO   = 0xC6,
  REG_ZZ_SD_CAPACITY    = 0xC8,
  REG_ZZ_FWUP_CMD       = 0xCA,
  REG_ZZ_FWUP_LEN       = 0xCC,
  REG_ZZ_FWUP_STATUS    = 0xCE,

  REG_ZZ_USBBLK_TX_HI   = 0xD0,
  REG_ZZ_USBBLK_TX_LO   = 0xD2,
  REG_ZZ_USBBLK_RX_HI   = 0xD4,
  REG_ZZ_USBBLK_RX_LO   = 0xD6,
  REG_ZZ_USB_STATUS     = 0xD8,
  REG_ZZ_USB_BUFSEL     = 0xDA,
  REG_ZZ_USB_CAPACITY   = 0xDC,
  REG_ZZ_USB_PROXY_CMD  = 0xDE,

  REG_ZZ_TEMPERATURE    = 0xE0,
  REG_ZZ_VOLTAGE_AUX    = 0xE2,
  REG_ZZ_VOLTAGE_INT    = 0xE4,
  /* The lower half of the voltage-int read group is a firmware-owned
   * capability bitmap. Old firmware returned zero here. */
  REG_ZZ_FW_CAPABILITIES = 0xE6,
  /* ZZ9000.CFG query: write a zz_config_key id, then read back the
   * 32-bit group at 0xE8 — value in the upper half (0xE8 on Z2),
   * present flag in the lower half (0xEA on Z2). */
  REG_ZZ_CONFIG_KEY     = 0xE8,
  REG_ZZ_CONFIG_PRESENT = 0xEA,
  /* ZZ9000.CFG raw file access: write 0 to reset status to IDLE
   * (0xFFFF), write 1 to stage the current file contents into the
   * shared buffer (card base + 0xA000). Then read back the 32-bit
   * group at 0xEC — zz_config_file_status in the upper half (0xEC on
   * Z2), staged byte count in the lower half (0xEE on Z2). Poll for
   * status != IDLE after issuing command 1. */
  REG_ZZ_CONFIG_FILE     = 0xEC,
  REG_ZZ_CONFIG_FILE_LEN = 0xEE,

  REG_ZZ_PRINT_CHR      = 0xF0,
  REG_ZZ_PRINT_HEX      = 0xF2,
  REG_ZZ_AUDIO_CONFIG   = 0xF4,
  REG_ZZ_AUDIO_RX_STATUS = 0xF6,
  REG_ZZ_AUDIO_TX_STATUS = 0xF8,
  /* Allocation-clear protocol handshake (firmware 2.8.1): the RTG
   * driver writes the token once at init; until then the firmware
   * zero-fills every ACC surface unconditionally (legacy drivers
   * leave stale DrawLine padding in u8_user[3] and must keep the
   * always-clear behavior their ABMA_Clear relies on). */
  REG_ZZ_ALLOC_CLEAR_PROTOCOL = 0xFA,
  REG_ZZ_DEBUG          = 0xFC,
  REG_ZZ_DEBUG_TIMER    = 0xFE,

  REG_ZZ_SDK_MAGIC      = 0x100,
  REG_ZZ_SDK_VERSION    = 0x102,
  REG_ZZ_SDK_MAILBOX_HI = 0x104,
  REG_ZZ_SDK_MAILBOX_LO = 0x106,
  REG_ZZ_SDK_DOORBELL   = 0x108,
  REG_ZZ_SDK_STATUS     = 0x10A,
  REG_ZZ_SDK_IRQ_ACK    = 0x10C,
  REG_ZZ_SDK_DIAG_WRITE = 0x110,
  REG_ZZ_SDK_DIAG_DATA  = 0x114,
  REG_ZZ_SDK_DIAG_ZADDR = 0x118,

  /* Private AAR window copy (Z3 firmware register page). */
  REG_ZZ_AAR_WINDOW_COPY_SRC_HI    = 0x11C,
  REG_ZZ_AAR_WINDOW_COPY_SRC_LO    = 0x11E,
  REG_ZZ_AAR_WINDOW_COPY_DST_HI    = 0x120,
  REG_ZZ_AAR_WINDOW_COPY_DST_LO    = 0x122,
  REG_ZZ_AAR_WINDOW_COPY_SRC_PITCH = 0x124,
  REG_ZZ_AAR_WINDOW_COPY_DST_PITCH = 0x126,
  REG_ZZ_AAR_WINDOW_COPY_ROW_BYTES = 0x128,
  REG_ZZ_AAR_WINDOW_COPY_ROWS      = 0x12A, /* commit */
  REG_ZZ_AAR_WINDOW_COPY_STATUS    = 0x12C, /* 32-bit read */
  /* Private AAR window display pacing: 32-bit read, Z3 only. */
  REG_ZZ_AAR_SCANOUT_BLANK         = 0x130,
  /* Private AAR scaled display: write 16-bit (the rectangle's rows; takes
   * the other fields from the window copy registers), read 32-bit status.
   * Z3 only. */
  REG_ZZ_AAR_SCALE_TARGET          = 0x134,
  /* RasterIX clock policy, write 16-bit: 0 = auto (the renderer clock stops
   * while idle), 1 = always on; other values are ignored. Z3 only. Check
   * ZZ_CONFIG_KEY_RASTERIX_CLOCK first; it also reads the state back. */
  REG_ZZ_RASTERIX_CLOCK            = 0x138,
  /* ARM CPU clock policy, write 16-bit: an enum cpu_clock_policy value
   * (0 = auto, 1 = performance, 2 = power saving); other values are
   * ignored. Check ZZ_CONFIG_KEY_CPU_CLOCK first; it also reads the state
   * back. */
  REG_ZZ_CPU_CLOCK                 = 0x13C,
  /* Zorro III bus level for card memory, write 16-bit: an enum zz_z3_write
   * value (0 = safe, 1 = fast, 3 = fastest; fastest selects fast on a
   * fabric without it); other values are ignored, except the diagnostic
   * form 0x8000 | bits (docs/zorro-bus-probe.md). It applies from the next
   * bus cycle and is not stored. Check ZZ_CONFIG_KEY_Z3_WRITE first; it
   * also reads the level back. */
  REG_ZZ_Z3_WRITE                  = 0x140,
  /* Drawing after the acknowledge (docs/async-blit.md). Write 16-bit:
   * 1 = on, 0 = off, other values are ignored. While on, the fill, copy,
   * invert and line ops of REG_ZZ_BLITTER_DMA_OP are queued and drawn after
   * their write is acknowledged. Off after power-up and an Amiga reset.
   * Read 32-bit: draws everything queued, then returns
   * ZZ_BLITTER_ASYNC_MAGIC | 1 (on) or | 0 (off). */
  REG_ZZ_BLITTER_ASYNC             = 0x144,
  /* Batched blits (docs/async-blit.md), Zorro III only. Write 16-bit:
   * ZZ_BLITTER_BATCH_ENABLE starts the ring over, ZZ_BLITTER_BATCH_KICK
   * takes the ready slots, other values are ignored. Read 32-bit: draws
   * everything queued, then returns ZZ_BLITTER_BATCH_MAGIC | 1 (active) or
   * | 0 (inactive), or 0 when unsupported. */
  REG_ZZ_BLITTER_BATCH             = 0x148,
};

#define ZZ_BLITTER_ASYNC_MAGIC 0x42410000U
#define ZZ_BLITTER_BATCH_MAGIC 0x5A420100U
#define ZZ_BLITTER_BATCH_ENABLE 0xB101U
#define ZZ_BLITTER_BATCH_KICK   0U

#define ZZ_AAR_WINDOW_COPY_MAGIC   0x41520000U
#define ZZ_AAR_WINDOW_COPY_OK      0U
#define ZZ_AAR_WINDOW_COPY_INVALID 1U

/* REG_ZZ_AAR_SCALE_TARGET read: the magic in the upper word, the result of
 * the last scale target command in the lower word. */
#define ZZ_AAR_SCALE_TARGET_MAGIC   0x53540000U
#define ZZ_AAR_SCALE_TARGET_OK      0U
#define ZZ_AAR_SCALE_TARGET_INVALID 1U

/* REG_ZZ_AAR_SCANOUT_BLANK: the magic in the upper word; in the lower word
 * 0 while the RTG output is in its vertical blank, else the microseconds
 * until the next blank starts, or ZZ_AAR_SCANOUT_BLANK_UNKNOWN. */
#define ZZ_AAR_SCANOUT_BLANK_MAGIC   0x56420000U
#define ZZ_AAR_SCANOUT_BLANK_UNKNOWN 0xFFFFU

/* Token written by the RTG driver to REG_ZZ_ALLOC_CLEAR_PROTOCOL at
 * init to activate the conditional ACC surface clear. */
#define ZZ_REG_ZZ_ALLOC_CLEAR_TOKEN 0x5AC1U

/* Values of REG_ZZ_SCANOUT_FORMAT, and the bit of the value of
 * ZZ_CONFIG_KEY_SCANOUT_FORMAT that reports each format as supported. */
#define ZZ_SCANOUT_FORMAT_NATIVE      0U
#define ZZ_SCANOUT_FORMAT_RGB4444_BE  1U
#define ZZ_SCANOUT_FORMATS_RGB4444_BE (1U << 0)

#define ZZ_FW_CAP_VIDEOCAP_PROFILE (1U << 0)
#define ZZ_FW_CAP_VIDEOCAP_LIVE    (1U << 1)
#define ZZ_FW_CAP_Z2_APERTURE_LAYOUT (1U << 2)
#define ZZ_FW_CAP_VIDEOCAP_CENTERED_1080P (1U << 3)
#define ZZ_FW_CAP_VIDEOCAP_CENTERED_1080P_50 (1U << 4)
#define ZZ_FW_CAP_VIDEOCAP_SOURCE_SYNC (1U << 5)
#define ZZ_FW_CAP_VIDEOCAP_SCANOUT_ORIGIN (1U << 6)
#define ZZ_FW_CAP_VIDEOCAP_GEOMETRY (1U << 8)
#define ZZ_FW_CAP_VIDEOCAP_STATS (1U << 9)
#define ZZ_FW_CAP_VIDEOCAP_GEOMETRY_ACK (1U << 10)
#define ZZ_FW_CAP_FWUP_STATUS_MIRROR (1U << 11)
#define ZZ_FW_CAP_FW_VERSION_PATCH (1U << 12)
/* Bit 13 is reserved for the shared-heap prototype. */
#define ZZ_FW_CAP_FWUP_MODULE_DIR (1U << 14)
#define ZZ_FW_CAP_FIRMWARE_MODULES (1U << 15)
/* The centered 1080p profiles are intentionally excluded here: firmware
 * advertises them dynamically only when the loaded bitstream exposes both
 * required paths (viewport layout AND full-rate capture). Bit 3 stays the
 * 60 Hz variant; bit 4 is the 50 Hz variant on the same eligibility. Bit 5
 * (the source-locked match pair: profile + virtual mode 0x100) additionally
 * requires the source-sync controller (REG3 bit 14) on top of bits 3/4.
 *
 * Bit 6 is static: the ISR re-derives the capture-area scanout origin and
 * clears the RTG pan width at every capture VDMA restart, so a driver's
 * legacy native-pan write can no longer displace or skew the picture
 * (zz9000-drivers #84). Drivers gate the raw 0x00e00000 native pan on
 * this bit; without it they keep writing the legacy tuned constant.
 *
 * Bit 7 is the staged custom-modeline transaction (contract in
 * zz_custom_mode.h): SELECT 0x56 with slot 20 begins a transaction,
 * PARAM 0x52 / VALUE 0x54 stage one 16-bit word at a time, COMMIT 0x58
 * carries slot | (color << 8) with no scale, and the commit status
 * (IDLE/OK/INVALID/CLOCK_FAILED) reads back from the 0x58 group's
 * upper half. Older firmware reports 0 here: drivers without the bit
 * must stay on the preset-only path.
 *
 * Bits 8 and 10 are dynamic, like the centered profiles: firmware
 * advertises the capture-window override and its ACK only when the
 * loaded bitstream exposes the viewport path. A legacy image keeps
 * REG3 bit 15 clear and must not be told that a narrowed window will
 * be applied. Drivers require bits 8 and 10 together.
 *
 * Bit 8 is the capture-window override (videocap_width / videocap_height):
 * the caller stages the width (captured words) in
 * REG_ZZ_VCAP_GEOMETRY_WIDTH, then writes the height to
 * REG_ZZ_VCAP_GEOMETRY_COMMIT when ZZ_CONFIG_KEY_VCAP_GEOMETRY_REGS is
 * present; 2.9.0 firmware only has the CARD_FEATURE_VIDEOCAP_GEOMETRY
 * sequence (width in REG_ZZ_USER2, height as the feature value). The
 * pair applies at the next stable frame boundary and the scanout
 * letterboxes the smaller window. Older firmware ignores the feature;
 * drivers gate the calibration UI on it.
 *
 * Bit 9 is live videocap stats: REG_ZZ_VIDEOCAP_STATS (0x4E) returns
 * {12'h0, cap_ymax[9:0]}; the low ten bits are the live line count and
 * bits[15:10] are reserved. Older firmware, and the legacy-bitstream
 * image, return REVISION here, so drivers gate the readout on this bit.
 * The current-bitstream image ORs it at runtime; it is not part of the
 * unconditional mask. Bit 10 adds the native-vblank ACK contract:
 * queries 28--34 report requested and successfully applied VDMA
 * geometry, serials, and status.
 *
 * Bit 11 is static: every completed FWUP command is mirrored into the
 * last longword of the boot ROM window (fw_update.h), which a client can
 * poll without waiting on the ARM main loop.
 *
 * Bit 12 is static: a 16-bit read of 0xC2 (the low half of the
 * REG_ZZ_FW_VERSION longword; 0xC2 is REG_ZZ_SD_BOOT_CMD only for writes)
 * returns the release patch number. Older firmware reads 0 there, so
 * clients treat the patch level as unknown without this bit.
 *
 * Bit 14 is static: FWUP accepts the bounded `ZZ9K/<8.3>` module
 * destination and keeps its backup and discard files in that directory.
 * Bit 15 is set only after the module runtime is linked into this image.
 */
#define ZZ_FW_CAPABILITIES \
  (ZZ_FW_CAP_VIDEOCAP_PROFILE | ZZ_FW_CAP_VIDEOCAP_LIVE | \
   ZZ_FW_CAP_Z2_APERTURE_LAYOUT | ZZ_FW_CAP_VIDEOCAP_SCANOUT_ORIGIN | \
   ZZ_FW_CAP_CUSTOM_MODE | ZZ_FW_CAP_FWUP_STATUS_MIRROR | \
   ZZ_FW_CAP_FW_VERSION_PATCH | ZZ_FW_CAP_FWUP_MODULE_DIR | \
   ZZ_FW_CAP_FIRMWARE_MODULES)

enum zz9k_card_features {
  CARD_FEATURE_NONE,
  CARD_FEATURE_SECONDARY_PALETTE,
  CARD_FEATURE_NONSTANDARD_VSYNC,
  CARD_FEATURE_VIDEO_OVERLAY,
  CARD_FEATURE_DPMS,
  /* Capture-window override from 2.9.0 ZZTop: REG_ZZ_USER2 stages
   * the width and the feature value carries the height, both in
   * captured words / source lines and validated by video_scale.h;
   * 0/0 restores the automatic window. Gated by
   * ZZ_FW_CAP_VIDEOCAP_GEOMETRY. Newer clients use
   * REG_ZZ_VCAP_GEOMETRY_WIDTH/COMMIT, which leave the RTG driver's
   * cached USER1/USER2 operands alone. */
  CARD_FEATURE_VIDEOCAP_GEOMETRY,
  CARD_FEATURE_NUM,
};

_Static_assert((REG_ZZ_ETH_RX_FRAMES & 3) == 0,
               "REG_ZZ_ETH_RX_FRAMES has its own read case: keep it aligned");
_Static_assert((REG_ZZ_ETH_TX_STATUS & 3) == 0,
               "REG_ZZ_ETH_TX_STATUS has its own read case: keep it aligned");

#endif
