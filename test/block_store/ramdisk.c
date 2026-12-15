/*
 * RAM disk for the block-store host suites (see ramdisk.h).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "ramdisk.h"

#include <stdlib.h>
#include <string.h>
#include <ff.h>
#include <diskio.h>

#include "block_store.h"

uint8_t *ramdisk;
struct ramdisk_stats ramdisk_stats;
int ramdisk_fail_writes;

void ramdisk_init(uint8_t fill)
{
	if (!ramdisk)
		ramdisk = malloc((size_t)RAMDISK_SECTORS * 512u);
	memset(ramdisk, fill, (size_t)RAMDISK_SECTORS * 512u);
	ramdisk_fail_writes = 0;
	ramdisk_reset_stats();
}

void ramdisk_reset_stats(void)
{
	memset(&ramdisk_stats, 0, sizeof(ramdisk_stats));
	ramdisk_stats.write_lo = UINT32_MAX;
}

DSTATUS disk_initialize(BYTE pdrv)
{
	return pdrv == 0u ? 0u : STA_NOINIT;
}

DSTATUS disk_status(BYTE pdrv)
{
	return pdrv == 0u ? 0u : STA_NOINIT;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, DWORD sector, UINT count)
{
	if (pdrv != 0u || (uint64_t)sector + count > RAMDISK_SECTORS)
		return RES_PARERR;
	ramdisk_stats.reads++;
	memcpy(buff, ramdisk + (size_t)sector * 512u, (size_t)count * 512u);
	return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, DWORD sector, UINT count)
{
	if (pdrv != 0u || (uint64_t)sector + count > RAMDISK_SECTORS)
		return RES_PARERR;
	if (ramdisk_fail_writes)
		return RES_ERROR;
	ramdisk_stats.writes++;
	if (sector < ramdisk_stats.write_lo)
		ramdisk_stats.write_lo = sector;
	if (sector + count - 1u > ramdisk_stats.write_hi)
		ramdisk_stats.write_hi = sector + count - 1u;
	memcpy(ramdisk + (size_t)sector * 512u, buff, (size_t)count * 512u);
	return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
	if (pdrv != 0u)
		return RES_PARERR;
	switch (cmd) {
	case CTRL_SYNC:
		ramdisk_stats.syncs++;
		return RES_OK;
	case GET_SECTOR_COUNT:
		*(DWORD *)buff = RAMDISK_SECTORS;
		return RES_OK;
	case GET_SECTOR_SIZE:
		*(WORD *)buff = 512u;
		return RES_OK;
	case GET_BLOCK_SIZE:
		*(DWORD *)buff = 1u;
		return RES_OK;
	default:
		return RES_PARERR;
	}
}

DWORD get_fattime(void)
{
	return ((DWORD)(2026u - 1980u) << 25) | (12u << 21) | (15u << 16);
}

static FATFS volume;
static uint8_t mkfs_work[4096];

int ramdisk_volume(uint8_t fill)
{
	ramdisk_init(fill);
	if (f_mkfs("0:", FM_FAT32, 512u, mkfs_work, sizeof(mkfs_work)) != FR_OK ||
	    f_mount(&volume, "0:", 1) != FR_OK)
		return -1;
	block_store_attach(&volume, 0u);
	return 0;
}

int ramdisk_make_file(const char *path, uint32_t sectors, uint8_t fill)
{
	static uint8_t sector[512];
	FIL f;
	UINT bw;
	uint32_t s;

	(void)f_mkdir("0:/AAR");
	(void)f_mkdir("0:/AAR/BLOCK");
	memset(sector, fill, sizeof(sector));
	if (f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
		return -1;
	for (s = 0u; s < sectors; s++)
		if (f_write(&f, sector, 512u, &bw) != FR_OK || bw != 512u)
			break;
	return f_close(&f) == FR_OK && s == sectors ? 0 : -1;
}

int ramdisk_read_sector(const char *path, uint32_t sector, uint8_t *out)
{
	FIL f;
	UINT br = 0u;
	int rc = -1;

	if (f_open(&f, path, FA_READ) != FR_OK)
		return -1;
	if (f_lseek(&f, (FSIZE_t)sector * 512u) == FR_OK &&
	    f_read(&f, out, 512u, &br) == FR_OK && br == 512u)
		rc = 0;
	(void)f_close(&f);
	return rc;
}
