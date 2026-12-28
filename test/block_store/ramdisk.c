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
#include <xil_types.h>

#include "block_store.h"

void Xil_DCacheFlushRange(INTPTR adr, u32 len);
void Xil_DCacheInvalidateRange(INTPTR adr, u32 len);

#define CACHE_LINE 32u
#define CACHE_WATCHES 8u

uint8_t *ramdisk;
struct ramdisk_stats ramdisk_stats;
int ramdisk_fail_writes;
int ramdisk_core = -1;

static void count_core(void)
{
	if (ramdisk_core == 0)
		ramdisk_stats.core0++;
	else if (ramdisk_core == 1)
		ramdisk_stats.core1++;
}

struct cache_watch {
	uint8_t *cpu;
	uint8_t *mem;
	uint32_t bytes;
};

static struct cache_watch watches[CACHE_WATCHES];

void ramdisk_cache_watch(void *buf, uint32_t bytes)
{
	uint32_t i;

	for (i = 0u; i < CACHE_WATCHES && watches[i].cpu; i++)
		;
	if (i == CACHE_WATCHES)
		abort();
	watches[i].cpu = buf;
	watches[i].mem = malloc(bytes);
	watches[i].bytes = bytes;
	memcpy(watches[i].mem, buf, bytes);
}

/* The memory behind [p, p + n), or NULL when it is not watched. */
static uint8_t *cache_memory(const void *p, uint32_t n)
{
	uint32_t i;

	for (i = 0u; i < CACHE_WATCHES; i++) {
		const uint8_t *b = watches[i].cpu;

		if (b && (const uint8_t *)p >= b &&
		    (const uint8_t *)p + n <= b + watches[i].bytes)
			return watches[i].mem + ((const uint8_t *)p - b);
	}
	return NULL;
}

/* Whole lines from adr to adr + len, in a watched buffer. */
static uint8_t *cache_lines(INTPTR adr, u32 len, uint8_t **cpu, uint32_t *n)
{
	uintptr_t lo = (uintptr_t)adr & ~(uintptr_t)(CACHE_LINE - 1u);
	uintptr_t hi = ((uintptr_t)adr + len + CACHE_LINE - 1u) &
		       ~(uintptr_t)(CACHE_LINE - 1u);

	*cpu = (uint8_t *)lo;
	*n = (uint32_t)(hi - lo);
	return cache_memory(*cpu, *n);
}

void Xil_DCacheFlushRange(INTPTR adr, u32 len)
{
	uint8_t *cpu;
	uint32_t n;
	uint8_t *mem = cache_lines(adr, len, &cpu, &n);

	if (mem)
		memcpy(mem, cpu, n);
}

void Xil_DCacheInvalidateRange(INTPTR adr, u32 len)
{
	uint8_t *cpu;
	uint32_t n;
	uint8_t *mem = cache_lines(adr, len, &cpu, &n);

	if (mem)
		memcpy(cpu, mem, n);
}

void ramdisk_init(uint8_t fill)
{
	uint32_t i;

	for (i = 0u; i < CACHE_WATCHES; i++) {
		free(watches[i].mem);
		memset(&watches[i], 0, sizeof(watches[i]));
	}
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
	uint8_t *mem;

	if (pdrv != 0u || (uint64_t)sector + count > RAMDISK_SECTORS)
		return RES_PARERR;
	count_core();
	ramdisk_stats.reads++;
	mem = cache_memory(buff, count * 512u);
	memcpy(mem ? mem : buff, ramdisk + (size_t)sector * 512u,
	       (size_t)count * 512u);
	return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, DWORD sector, UINT count)
{
	const uint8_t *mem;

	if (pdrv != 0u || (uint64_t)sector + count > RAMDISK_SECTORS)
		return RES_PARERR;
	count_core();
	if (ramdisk_fail_writes)
		return RES_ERROR;
	ramdisk_stats.writes++;
	if (sector < ramdisk_stats.write_lo)
		ramdisk_stats.write_lo = sector;
	if (sector + count - 1u > ramdisk_stats.write_hi)
		ramdisk_stats.write_hi = sector + count - 1u;
	mem = cache_memory(buff, count * 512u);
	memcpy(ramdisk + (size_t)sector * 512u, mem ? mem : buff,
	       (size_t)count * 512u);
	return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
	if (pdrv != 0u)
		return RES_PARERR;
	switch (cmd) {
	case CTRL_SYNC:
		count_core();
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
