/*
 * A RAM disk behind FatFs's diskio calls: the SD card of the block-store
 * host suites. It counts every access so a test can show what reached the
 * medium, and can fail the next write.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef RAMDISK_H
#define RAMDISK_H

#include <stdint.h>

#define RAMDISK_SECTORS 81920u /* 40 MiB: FAT32 with 512-byte clusters */

struct ramdisk_stats {
	uint32_t reads;
	uint32_t writes;
	uint32_t syncs;
	uint32_t write_lo;  /* lowest sector written since the reset */
	uint32_t write_hi;  /* highest sector written, inclusive */
};

extern uint8_t *ramdisk;
extern struct ramdisk_stats ramdisk_stats;
extern int ramdisk_fail_writes;

void ramdisk_init(uint8_t fill);

/*
 * A write-back data cache over watched buffers, as the SD DMA sees them: the
 * buffer itself is the CPU's view and the model keeps the memory behind it.
 * Xil_DCacheFlushRange writes the CPU's lines to memory; a bare
 * Xil_DCacheInvalidateRange replaces them with memory, dropping whatever the
 * CPU wrote and did not clean. The DMA of disk_read and disk_write moves
 * memory, not the CPU's view. Unwatched buffers (the FatFs window) have no
 * cache. ramdisk_init drops every watch.
 */
void ramdisk_cache_watch(void *buf, uint32_t bytes);
void ramdisk_reset_stats(void);

/* For suites that cannot include ff.h beside their own mocks: a fresh FAT32
 * volume on the disk (filled with `fill` first), mounted and attached to
 * the block stores; a file of `sectors` sectors of `fill` bytes; one sector
 * of a file read back through FatFs. 0 on success. */
int ramdisk_volume(uint8_t fill);
int ramdisk_make_file(const char *path, uint32_t sectors, uint8_t fill);
int ramdisk_read_sector(const char *path, uint32_t sector, uint8_t *out);

#endif
