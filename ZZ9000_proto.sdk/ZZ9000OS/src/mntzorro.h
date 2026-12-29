/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MNTZORRO_H
#define MNTZORRO_H

#include <stdint.h>
#include "platform.h"
#include "memorymap.h"
#include "xil_io.h"

// FIXME!
#define MNTZ_BASE_ADDR 0x43C00000

#define MNTZORRO_REG0 0
#define MNTZORRO_REG1 4
#define MNTZORRO_REG2 8
#define MNTZORRO_REG3 12
#define MNTZORRO_REG4 16
#define MNTZORRO_REG5 20
#define MNTZORRO_REG6 24
#define MNTZORRO_REG7 28
/* REG1 read returns the 32-bit Zorro RAM write payload
 * (zorro_ram_write_data); REG1 write supplies the ARM Zorro-read reply. */

/* REG2 write direction remains the formatter strobe. Its read direction
 * publishes capture geometry: [31:21] is the marker, [20:10] is the
 * completed captured width in words, and [9:0] is the completed post-crop
 * field row count. Older bitstreams lack the marker, so both values fall
 * back to zero; width then retains its 1280-word default. */
#define MNTZORRO_REG2_LIVE_GEOMETRY_MAGIC       0x4ca00000U
#define MNTZORRO_REG2_LIVE_GEOMETRY_MASK        0xffe00000U
#define MNTZORRO_REG2_LIVE_GEOMETRY_ROWS_MASK   0x3ffU
#define MNTZORRO_REG2_LIVE_GEOMETRY_WORDS_MASK  0x7ffU
#define MNTZORRO_REG2_LIVE_GEOMETRY_WORDS_SHIFT 10U

/* Read direction of REG6: generation-2 host aperture acknowledgement. */
#define MNTZORRO_APERTURE_ACK_STATUS 0xa5020001UL

/* Write direction of REG6. The PS cannot read it back (the read direction
 * is the acknowledgement above), so the firmware keeps what it wrote.
 * Bit 0: the Zorro III Fast RAM DDR window is ready. Bit 1: Zorro III
 * memory writes take the fast path, DTACK with the AXI post; clear, they
 * wait for the AXI handshake. Bit 1 needs MNTZORRO_CAP_Z3_WRITE_PATHS,
 * bits 2 and 3 MNTZORRO_CAP_Z3_EARLY. On a Zorro II bitstream with
 * MNTZORRO_CAP_Z2_WRITE_PATHS, bits 2:1 select when a write to card memory
 * gets DTACK: 00 safe, 01 fast, 11 fastest (enum zz_z2_write). */
#define MNTZORRO_CTRL6_FASTRAM_READY (1UL << 0)
#define MNTZORRO_CTRL6_Z3_WRITE_FAST (1UL << 1)
#define MNTZORRO_CTRL6_Z3_WRITE_EARLY (1UL << 2)
#define MNTZORRO_CTRL6_Z3_READ_AHEAD (1UL << 3)
#define MNTZORRO_CTRL6_Z2_WRITE_SHIFT 1U
#define MNTZORRO_CTRL6_Z2_WRITE_MASK (3UL << MNTZORRO_CTRL6_Z2_WRITE_SHIFT)

/* Read direction of REG7: low bits retain the Z2 aperture byte count; the
 * high bits are capability flags. Bit 31 is set only by a Z3 Fast-RAM image
 * whose host PIC lands at DDR 0x2fe00000. Old bitstreams return zero on Z3;
 * firmware must withhold Fast RAM then. */
#define MNTZORRO_CAP_Z3_FASTRAM_DDR_2FE00000 0x80000000UL

/* REG7 bit 30: the video formatter carries the per-channel output gamma
 * LUT (MNTVF_OP_GAMMA). Every variant sets it, Z2 included. Older
 * bitstreams read zero here; firmware must keep the gamma feature off
 * instead of streaming LUT entries. */
#define MNTZORRO_CAP_GAMMA_LUT 0x40000000UL

/* REG7 bit 29: the video formatter decodes colour mode MNTVF_CMODE_4444
 * (scan-out only big-endian RGB 4-4-4-4, see video.h). Every variant sets
 * it. Older bitstreams read zero here; firmware must not send that mode and
 * keeps ZZ_CONFIG_KEY_SCANOUT_FORMAT absent. */
#define MNTZORRO_CAP_SCANOUT_FORMAT 0x20000000UL

/* REG7 bit 28: the bitstream has both Zorro III memory write paths and
 * REG6 bit 1 (MNTZORRO_CTRL6_Z3_WRITE_FAST) selects one. Zorro III variants
 * set it. Zorro II variants and older bitstreams read zero here;
 * firmware keeps ZZ_CONFIG_KEY_Z3_WRITE absent. */
#define MNTZORRO_CAP_Z3_WRITE_PATHS 0x10000000UL

/* REG7 bit 27: REG6 bit 2 (MNTZORRO_CTRL6_Z3_WRITE_EARLY) adds the early
 * write path for card memory, DTACK before the data strobes, and REG6 bit 3
 * (MNTZORRO_CTRL6_Z3_READ_AHEAD) the read-ahead line for card memory. Zorro
 * III variants set it. */
#define MNTZORRO_CAP_Z3_EARLY 0x08000000UL

/* REG7 bit 26: REG6 bits 2:1 (MNTZORRO_CTRL6_Z2_WRITE_MASK) select the
 * experimental early DTACK for Zorro II writes to card memory. Zorro II
 * variants set it. Zorro III variants and older bitstreams read zero here. */
#define MNTZORRO_CAP_Z2_WRITE_PATHS 0x04000000UL

/* Every REG7 capability bit. Add new REG7 capabilities here so they never
 * leak into the aperture size. */
#define MNTZORRO_REG7_CAPABILITY_MASK \
	(MNTZORRO_CAP_Z3_FASTRAM_DDR_2FE00000 | MNTZORRO_CAP_GAMMA_LUT | \
	 MNTZORRO_CAP_SCANOUT_FORMAT | MNTZORRO_CAP_Z3_WRITE_PATHS | \
	 MNTZORRO_CAP_Z3_EARLY | MNTZORRO_CAP_Z2_WRITE_PATHS)

/* The Z2 aperture byte count carried in a REG7 read (zero on Z3 and on
 * pre-generation-2 Z2 bitstreams). */
#define MNTZORRO_REG7_APERTURE_SIZE(reg7) \
	((uint32_t)(reg7) & ~(uint32_t)MNTZORRO_REG7_CAPABILITY_MASK)

/* The REG6 write word with the Zorro II write level (enum zz_z2_write, whose
 * values are bits 2:1 as they stand) for the bitstream reg7 describes.
 * Every other bit of ctrl6 is kept, and without MNTZORRO_CAP_Z2_WRITE_PATHS
 * ctrl6 comes back unchanged. */
static inline uint32_t mntzorro_ctrl6_with_z2_write(uint32_t ctrl6,
		uint32_t reg7, uint16_t level)
{
	if ((reg7 & MNTZORRO_CAP_Z2_WRITE_PATHS) == 0U)
		return ctrl6;
	return (ctrl6 & ~(uint32_t)MNTZORRO_CTRL6_Z2_WRITE_MASK) |
		(((uint32_t)level << MNTZORRO_CTRL6_Z2_WRITE_SHIFT) &
		 (uint32_t)MNTZORRO_CTRL6_Z2_WRITE_MASK);
}

#define MNTZORRO_STATUS_SDK_IRQ_ACK     (1UL << 18)
#define MNTZORRO_STATUS_SDK_DOORBELL    (1UL << 19)
#define MNTZORRO_STATUS_VCAP_VIEWPORT   (1UL << 15)

/* REG3 bit 14: the loaded bitstream carries the source-sync output
 * controller (delay-locked output cadence from the measured capture
 * anchor). Old bitstreams keep bits [14:8] zero. */
#define MNTZORRO_STATUS_VCAP_SOURCE_SYNC (1UL << 14)
#define MNTZORRO_STATUS_VCAP_FULLRATE   (1UL << 16)
/* REG3 bit 23: native video capture owns the scan-out (isr_video's
 * `videocap_enabled`). */
#define MNTZORRO_STATUS_VCAP_ENABLED    (1UL << 23)

/* REG3 bit 13: the bitstream exposes the source-sync diagnostic bus on
 * the REG4/REG5 read direction (see MNTZORRO_REG4_RD_SOURCE_SYNC_DIAG_LO
 * below). Non-diagnostic bitstreams keep bit 13 clear; only use the
 * readback when this capability is set. */
#define MNTZORRO_STATUS_VCAP_SOURCE_SYNC_DIAG (1UL << 13)

/* Read direction of REG4/REG5 (their write meanings are unchanged:
 * ethernet RX-buffer return on REG4, interrupt/codec control on REG5).
 * A REG4 read returns the low 32 bits of the coherent source-sync
 * diagnostic snapshot and latches all 64 bits; the immediately
 * following REG5 read returns the latched high 32 bits. Layout, from
 * the sync controller:
 *   [63:48] last completed anchor interval (output lines)
 *   [47:32] anchor age at last frame wrap (output lines; pre-edge:
 *           sampled before the wrap update)
 *   [31:20] last completed raster frame total (raster_y + 1 at wrap)
 *   [19:16] rejected anchor interval count (saturates at 15)
 *   [15:12] cfg_changed_d1 cycle count (saturates at 15)
 *   [11:8]  anchor event count (modulo 16)
 *   [7] most recent wrap was max-forced  [6] current raw interlace
 *   [5] sticky source watchdog fired     [4] bounds_valid
 *   [3] video_hidden                     [2] picture_ok
 *   [1] locked                           [0] enable
 */
#define MNTZORRO_REG4_RD_SOURCE_SYNC_DIAG_LO MNTZORRO_REG4
#define MNTZORRO_REG5_RD_SOURCE_SYNC_DIAG_HI MNTZORRO_REG5

#define MNTZORRO_CTRL_SDK_IRQ_ACK_CLEAR  (1UL << 28)
#define MNTZORRO_CTRL_SDK_DOORBELL_CLEAR (1UL << 29)

#define mntzorro_read(BaseAddress, RegOffset) \
  Xil_In32((BaseAddress) + (RegOffset))

#define mntzorro_write(BaseAddress, RegOffset, Data) \
  	Xil_Out32((BaseAddress) + (RegOffset), (u32)(Data))


/*const char* zstates[53] = { "RESET   ", "Z2_CONF ", "Z2_IDLE ", "WAIT_WRI",
			"WAIT_WR2", "Z2WRIFIN", "WAIT_RD ", "WAIT_RD2", "WAIT_RD3",
			"CONFIGED", "CONF_CLR", "D_Z2_Z3 ", "Z3_IDLE ", "Z3_WRITE_UPP",
			"Z3_WRITE_LOW", "Z3_READ_UP", "Z3_READ_LOW", "Z3_READ_DLY",
			"Z3_READ_DLY1", "Z3_READ_DLY2", "Z3_WRITE_PRE", "Z3_WRITE_FIN",
			"Z3_ENDCYCLE", "Z3_DTACK", "Z3_CONFIG", "Z2_REGWRITE", "REGWRITE",
			"REGREAD", "Z2_REGR_POST", "Z3_REGR_POST", "Z3_REGWRITE",
			"Z2_REGREAD", "Z3_REGREAD", "NONE_33", "Z2_PRE_CONF", "Z2_ENDCYCLE",
			"NONE_36", "NONE_37", "NONE_38", "RESET_DVID", "COLD", "WR2B",
			"WR2C", "Z3DMA1", "Z3DMA2", "Z3_AUTOCONF_RD", "Z3_AUTOCONF_WR",
			"Z3_AUTOCONF_RD_DLY", "Z3_AUTOCONF_RD_DLY2", "Z3_REGWRITE_PRE",
			"Z3_REGREAD_PRE", "Z3_WRITE_PRE2", "UNDEF", };*/

#endif /* MNTZORRO_H */
