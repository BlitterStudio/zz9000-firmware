/*
 * AAR block stores on the SD card (see block_store.h).
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "block_store.h"

#include <string.h>
#include <ff.h>
#include <diskio.h>
#include <xil_types.h>

#include "block_store_admin.h"
#include "fat_extent.h"
#include "zzapp_services.h" /* SDK_STATUS_* */

/* The BSP's cache maintenance (xil_cache.h, declared here so the host
 * suites can model it beside their own mocks). */
void Xil_DCacheFlushRange(INTPTR adr, u32 len);
void Xil_DCacheInvalidateRange(INTPTR adr, u32 len);

/* Offset of the attribute byte in a FAT directory entry. */
#define DIR_ENTRY_ATTR 11u
#define FAT_WIN_SECTORS 32u
/*
 * A create writes this many sectors of zeros per core-1 job (256 KiB), from
 * a 64 KiB buffer of zeros. A zzsd.device request waits for at most one
 * step: at the 4 to 10 MB/s that SD speed classes 4 to 10 guarantee for
 * writes, 26 to 66 ms. While apps run, core 1 runs one task per 5 ms app
 * tick, so a step is also the time an app loses per tick while a create
 * runs. Between steps core 0 only harvests one task and queues the next, in
 * one main-loop pass, so larger steps would buy little.
 */
#define CREATE_STEP_SECTORS 512u
#define CREATE_ZERO_SECTORS 128u

struct block_slot {
	uint8_t used;
	uint8_t readonly;
	uint8_t writer;
	uint32_t readers;
	uint32_t sclust;
	char name[BLOCK_STORE_NAME_BYTES];
	struct fat_extent extents[BLOCK_STORE_EXTENTS];
	struct fat_extent_map map;
};

static FATFS *volume;
static uint32_t hdf_cluster;
static struct block_slot slots[BLOCK_STORE_SLOTS];
static uint8_t fat_win[FAT_WIN_SECTORS * BLOCK_STORE_SECTOR_BYTES]
	__attribute__((aligned(64)));
static uint8_t zeros[CREATE_ZERO_SECTORS * BLOCK_STORE_SECTOR_BYTES]
	__attribute__((aligned(64)));
/* The chain check at the end of a create. */
static struct fat_extent check_extents[BLOCK_STORE_EXTENTS];

/* Core 1 owns the create. Core 0 reads `state` to queue the next step
 * and sets `abort` when a step faults. */
static struct {
	uint32_t state;
	uint32_t done;
	uint32_t total;
	int32_t result;
	uint32_t abort;
	char name[BLOCK_STORE_NAME_BYTES];
	FIL file;
} create;

static uint32_t create_state(void)
{
	return __atomic_load_n(&create.state, __ATOMIC_ACQUIRE);
}

static void create_set_state(uint32_t state)
{
	__atomic_store_n(&create.state, state, __ATOMIC_RELEASE);
}

int block_store_name_fits(const char *name)
{
	const char *dot;
	size_t n;

	if (!block_store_name_valid(name))
		return 0;
	n = strlen(name);
	dot = strchr(name, '.');
	if (!dot)
		return n <= 8u;
	if (strchr(dot + 1, '.'))
		return 0;
	return (size_t)(dot - name) <= 8u && n - (size_t)(dot - name) - 1u <= 3u &&
	       dot[1] != '\0';
}

static char upper(char c)
{
	return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

/* The FAT short name as FatFs reports it: upper case. */
static void canonical(const char *name, char out[BLOCK_STORE_NAME_BYTES])
{
	size_t i;

	for (i = 0u; name[i] != '\0' && i + 1u < BLOCK_STORE_NAME_BYTES; i++)
		out[i] = upper(name[i]);
	out[i] = '\0';
}

#define PATH_BYTES (sizeof(BLOCK_STORE_DIR) + BLOCK_STORE_NAME_BYTES)

/* path holds PATH_BYTES. */
static void store_path(const char *name, char *path)
{
	size_t dir = sizeof(BLOCK_STORE_DIR) - 1u;

	memcpy(path, BLOCK_STORE_DIR, dir);
	path[dir] = '/';
	canonical(name, path + dir + 1u);
}

void block_store_attach(void *fatfs, uint32_t hdf_sclust)
{
	volume = (FATFS *)fatfs;
	hdf_cluster = hdf_sclust;
}

int block_store_available(void)
{
	return volume != NULL;
}

static struct block_slot *slot_named(const char *canon)
{
	uint32_t i;

	for (i = 0u; i < BLOCK_STORE_SLOTS; i++)
		if (slots[i].used && strcmp(slots[i].name, canon) == 0)
			return &slots[i];
	return NULL;
}

static struct block_slot *slot_at(int slot)
{
	if (slot < 0 || (uint32_t)slot >= BLOCK_STORE_SLOTS || !slots[slot].used)
		return NULL;
	return &slots[slot];
}

uint32_t block_store_open_count(void)
{
	uint32_t i;
	uint32_t n = 0u;

	for (i = 0u; i < BLOCK_STORE_SLOTS; i++)
		n += slots[i].used;
	return n;
}

/* A file in the folder is a store when its size is whole sectors and it
 * is not the HDF. */
static int store_size_ok(FSIZE_t size)
{
	return size >= BLOCK_STORE_SECTOR_BYTES &&
	       (size % BLOCK_STORE_SECTOR_BYTES) == 0u &&
	       size / BLOCK_STORE_SECTOR_BYTES <= BLOCK_STORE_MAX_STORE_SECTORS;
}

/* The first cluster of a file, or 0. */
static uint32_t first_cluster(const char *path)
{
	FIL f;
	uint32_t sclust;

	if (f_open(&f, path, FA_READ | FA_OPEN_EXISTING) != FR_OK)
		return 0u;
	sclust = f.obj.sclust;
	(void)f_close(&f);
	return sclust;
}

/* f_stat of a store by name: AAR_OK with *fno filled, AAR_E_NOENT when no
 * store of that name exists (no file, a directory, a size that is not
 * whole sectors, the HDF), AAR_E_IO for a medium error. */
static int stat_store(const char *name, char *path, FILINFO *fno)
{
	FRESULT fr;

	if (!block_store_name_valid(name))
		return AAR_E_INVAL;
	if (!volume || !block_store_name_fits(name))
		return AAR_E_NOENT;
	store_path(name, path);
	fr = f_stat(path, fno);
	if (fr == FR_NO_FILE || fr == FR_NO_PATH || fr == FR_INVALID_NAME)
		return AAR_E_NOENT;
	if (fr != FR_OK)
		return AAR_E_IO;
	if ((fno->fattrib & AM_DIR) != 0u || !store_size_ok(fno->fsize))
		return AAR_E_NOENT;
	if (hdf_cluster != 0u && first_cluster(path) == hdf_cluster)
		return AAR_E_NOENT;
	return AAR_OK;
}

static void fill_info(aar_block_info *info, const char *name, FSIZE_t size,
		      uint32_t flags)
{
	memset(info, 0, sizeof(*info));
	info->sector_count = (uint64_t)size / BLOCK_STORE_SECTOR_BYTES;
	info->sector_size = BLOCK_STORE_SECTOR_BYTES;
	info->flags = flags;
	info->max_sectors = BLOCK_STORE_MAX_SECTORS;
	strncpy(info->name, name, sizeof(info->name) - 1u);
}

int block_store_list(uint32_t first, aar_block_info *out, uint32_t max,
		     uint32_t *total)
{
	DIR dir;
	FILINFO fno;
	char path[PATH_BYTES];
	uint32_t n = 0u;
	FRESULT fr;

	*total = 0u;
	if (!volume)
		return AAR_OK;
	fr = f_opendir(&dir, BLOCK_STORE_DIR);
	if (fr == FR_NO_PATH || fr == FR_NO_FILE)
		return AAR_OK;
	if (fr != FR_OK)
		return AAR_E_IO;
	for (;;) {
		struct block_slot *slot;
		uint32_t flags = 0u;

		fr = f_readdir(&dir, &fno);
		if (fr != FR_OK) {
			(void)f_closedir(&dir);
			return AAR_E_IO;
		}
		if (fno.fname[0] == '\0')
			break;
		if ((fno.fattrib & AM_DIR) != 0u ||
		    !block_store_name_valid(fno.fname) ||
		    !store_size_ok(fno.fsize))
			continue;
		if (hdf_cluster != 0u) {
			store_path(fno.fname, path);
			if (first_cluster(path) == hdf_cluster)
				continue;
		}
		if (n >= first && n - first < max) {
			if (fno.fattrib & AM_RDO)
				flags |= AAR_BLOCKF_READONLY;
			slot = slot_named(fno.fname);
			if (slot && slot->writer)
				flags |= AAR_BLOCKF_IN_USE;
			fill_info(&out[n - first], fno.fname, fno.fsize, flags);
		}
		n++;
	}
	(void)f_closedir(&dir);
	*total = n;
	return AAR_OK;
}

static int read_sectors(void *ctx, uint8_t *buf, uint32_t lba, uint32_t count)
{
	return disk_read(((FATFS *)ctx)->pdrv, buf, lba, count) == RES_OK ? 0 : -1;
}

static void geometry(struct fat_geometry *geo)
{
	geo->fat_bits = volume->fs_type == FS_FAT32 ? 32u :
			volume->fs_type == FS_FAT16 ? 16u : 0u;
	geo->fatbase = volume->fatbase;
	geo->fsize = volume->fsize;
	geo->n_fatent = volume->n_fatent;
	geo->database = volume->database;
	geo->csize = volume->csize;
}

/* The chain of an existing file into `map` (capacity set by the caller). */
static int map_file(const char *path, uint32_t blocks,
		    struct fat_extent_map *map, uint32_t *sclust)
{
	struct fat_geometry geo;

	*sclust = first_cluster(path);
	geometry(&geo);
	return fat_extent_build(map, &geo, *sclust, blocks, fat_win,
				FAT_WIN_SECTORS, read_sectors, volume);
}

int block_store_open(const char *name, uint32_t mode, aar_block_info *info)
{
	char canon[BLOCK_STORE_NAME_BYTES];
	char path[PATH_BYTES];
	struct block_slot *slot;
	FILINFO fno;
	uint32_t i;
	int write = (mode & AAR_BLOCK_WRITE) != 0u;
	int rc;

	if (mode != AAR_BLOCK_READ && mode != (AAR_BLOCK_READ | AAR_BLOCK_WRITE))
		return AAR_E_INVAL;
	rc = stat_store(name, path, &fno);
	if (rc != AAR_OK)
		return rc;
	canonical(name, canon);
	slot = slot_named(canon);
	if (slot) {
		if (write && slot->readonly)
			return AAR_E_ACCES;
		if (write || slot->writer)
			return AAR_E_BUSY;
		slot->readers++;
		rc = (int)(slot - slots);
		goto opened;
	}
	if (write && (fno.fattrib & AM_RDO))
		return AAR_E_ACCES;
	for (i = 0u; i < BLOCK_STORE_SLOTS && slots[i].used; i++)
		;
	if (i == BLOCK_STORE_SLOTS)
		return AAR_E_NOMEM;
	slot = &slots[i];
	memset(&slot->map, 0, sizeof(slot->map));
	slot->map.extents = slot->extents;
	slot->map.capacity = BLOCK_STORE_EXTENTS;
	if (map_file(path, (uint32_t)(fno.fsize / BLOCK_STORE_SECTOR_BYTES),
		     &slot->map, &slot->sclust) != 0)
		return AAR_E_IO;
	slot->used = 1u;
	slot->readonly = (fno.fattrib & AM_RDO) != 0u;
	slot->writer = (uint8_t)write;
	slot->readers = write ? 0u : 1u;
	memcpy(slot->name, canon, sizeof(slot->name));
	rc = (int)i;
opened:
	if (info)
		fill_info(info, slot->name,
			  (FSIZE_t)slot->map.blocks * BLOCK_STORE_SECTOR_BYTES,
			  (slot->readonly ? AAR_BLOCKF_READONLY : 0u) |
			  (slot->writer ? AAR_BLOCKF_IN_USE : 0u));
	return rc;
}

int block_store_flush(int slot)
{
	if (!slot_at(slot))
		return AAR_E_BADF;
	return disk_ioctl(volume->pdrv, CTRL_SYNC, NULL) == RES_OK ? AAR_OK :
								     AAR_E_IO;
}

int block_store_close(int slot, uint32_t mode)
{
	struct block_slot *s = slot_at(slot);
	int rc = AAR_OK;

	if (!s)
		return AAR_E_BADF;
	if (mode & AAR_BLOCK_WRITE) {
		if (!s->writer)
			return AAR_E_BADF;
		rc = block_store_flush(slot);
		s->writer = 0u;
	} else {
		if (s->readers == 0u)
			return AAR_E_BADF;
		s->readers--;
	}
	if (!s->writer && s->readers == 0u)
		memset(s, 0, sizeof(*s));
	return rc;
}

static int transfer(int slot, uint32_t sector, uint32_t count, uint8_t *buf,
		    int write)
{
	struct block_slot *s = slot_at(slot);

	if (!s || (write && !s->writer))
		return AAR_E_BADF;
	if (count == 0u || count > BLOCK_STORE_MAX_SECTORS ||
	    (uint64_t)sector + count > s->map.blocks)
		return AAR_E_INVAL;
	while (count != 0u) {
		uint32_t lba;
		uint32_t n = fat_extent_run(&s->map, sector, count, &lba);
		DRESULT dr;

		if (n == 0u)
			return AAR_E_INVAL;
		/* The SD controller DMAs `buf`, whole cache lines of it, on the
		 * core that runs this (core 1, in a block-store job). Before a
		 * write to the card the CPU's data is cleaned to memory; before a
		 * read nothing dirty may be left to be written back over the
		 * DMA's data, and after it the stale lines go. The CPU copies
		 * between the app and the bounce buffer need no maintenance: the
		 * SCU keeps the cores coherent. */
		Xil_DCacheFlushRange((INTPTR)buf, n * BLOCK_STORE_SECTOR_BYTES);
		if (write) {
			dr = disk_write(volume->pdrv, buf, lba, n);
		} else {
			dr = disk_read(volume->pdrv, buf, lba, n);
			Xil_DCacheInvalidateRange((INTPTR)buf,
						  n * BLOCK_STORE_SECTOR_BYTES);
		}
		if (dr != RES_OK)
			return AAR_E_IO;
		sector += n;
		count -= n;
		buf += n * BLOCK_STORE_SECTOR_BYTES;
	}
	return AAR_OK;
}

int block_store_read(int slot, uint32_t sector, uint32_t count, void *buf)
{
	return transfer(slot, sector, count, (uint8_t *)buf, 0);
}

int block_store_write(int slot, uint32_t sector, uint32_t count,
		      const void *buf)
{
	return transfer(slot, sector, count, (uint8_t *)(uintptr_t)buf, 1);
}

/* ---- Administration ---------------------------------------------------- */

static int ensure_dir(const char *path)
{
	FRESULT fr = f_mkdir(path);

	return fr == FR_OK || fr == FR_EXIST ? AAR_OK : AAR_E_IO;
}

int block_store_create_begin(const char *name, uint32_t sectors)
{
	char path[PATH_BYTES];
	FRESULT fr;

	if (!block_store_name_valid(name) || !block_store_name_fits(name) ||
	    sectors == 0u || sectors > BLOCK_STORE_MAX_STORE_SECTORS)
		return AAR_E_INVAL;
	if (!volume)
		return AAR_E_NOENT;
	if (create_state() == 1u)
		return AAR_E_BUSY;
	if (ensure_dir("0:/AAR") != AAR_OK || ensure_dir(BLOCK_STORE_DIR) != AAR_OK)
		return AAR_E_IO;
	store_path(name, path);
	fr = f_open(&create.file, path, FA_WRITE | FA_CREATE_NEW);
	if (fr == FR_EXIST)
		return AAR_E_EXIST;
	/* FatFs refuses a read-only file or a folder of that name with
	 * FR_DENIED before it checks FA_CREATE_NEW; a full folder gives
	 * FR_DENIED too, so only a name that is there is AAR_E_EXIST. */
	if (fr == FR_DENIED && f_stat(path, NULL) == FR_OK)
		return AAR_E_EXIST;
	if (fr != FR_OK)
		return AAR_E_IO;
	create.done = 0u;
	create.total = sectors;
	create.result = AAR_OK;
	create.abort = 0u;
	canonical(name, create.name);
	create_set_state(1u);
	return AAR_OK;
}

static void create_finish(int32_t result)
{
	char path[PATH_BYTES];

	store_path(create.name, path);
	if (f_close(&create.file) != FR_OK && result == AAR_OK)
		result = AAR_E_IO;
	if (result == AAR_OK) {
		/* The store must be mappable: the extent table holds the
		 * whole chain, contiguous or not. */
		struct fat_extent_map map = { check_extents, BLOCK_STORE_EXTENTS,
					      0u, 0u };
		uint32_t sclust;

		if (map_file(path, create.total, &map, &sclust) != 0)
			result = AAR_E_NOMEM;
	}
	if (result != AAR_OK)
		(void)f_unlink(path);
	create.result = result;
	create_set_state(2u);
}

int block_store_create_step(void)
{
	uint32_t left;

	if (create_state() != 1u)
		return 0;
	if (__atomic_load_n(&create.abort, __ATOMIC_ACQUIRE)) {
		create_finish(AAR_E_IO);
		return 0;
	}
	for (left = CREATE_STEP_SECTORS; left != 0u;) {
		uint32_t n = create.total - create.done;
		UINT written = 0u;

		if (n > CREATE_ZERO_SECTORS)
			n = CREATE_ZERO_SECTORS;
		if (n > left)
			n = left;
		if (f_write(&create.file, zeros, n * BLOCK_STORE_SECTOR_BYTES,
			    &written) != FR_OK) {
			create_finish(AAR_E_IO);
			return 0;
		}
		if (written != n * BLOCK_STORE_SECTOR_BYTES) {
			/* The volume is full. */
			create_finish(AAR_E_NOSPC);
			return 0;
		}
		create.done += n;
		left -= n;
		if (create.done == create.total) {
			create_finish(AAR_OK);
			return 0;
		}
	}
	return 1;
}

int block_store_create_running(void)
{
	return create_state() == 1u;
}

void block_store_create_abort(void)
{
	if (create_state() == 1u)
		__atomic_store_n(&create.abort, 1u, __ATOMIC_RELEASE);
}

void block_store_create_status(uint32_t *state, uint32_t *done,
			       uint32_t *total, int32_t *result, char *name)
{
	*state = create_state();
	*done = create.done;
	*total = create.total;
	*result = create.result;
	memcpy(name, create.name, BLOCK_STORE_NAME_BYTES);
}

/* A store the administration may change: it exists, is not open, and is
 * not the file a running create writes. */
static int admin_target(const char *name, char *path, FILINFO *fno)
{
	char canon[BLOCK_STORE_NAME_BYTES];
	int rc = stat_store(name, path, fno);

	if (rc != AAR_OK)
		return rc;
	canonical(name, canon);
	if (slot_named(canon) ||
	    (create_state() == 1u && strcmp(create.name, canon) == 0))
		return AAR_E_BUSY;
	return AAR_OK;
}

int block_store_delete(const char *name)
{
	char path[PATH_BYTES];
	FILINFO fno;
	int rc = admin_target(name, path, &fno);

	if (rc != AAR_OK)
		return rc;
	if (fno.fattrib & AM_RDO)
		return AAR_E_ACCES;
	return f_unlink(path) == FR_OK ? AAR_OK : AAR_E_IO;
}

/*
 * FatFs here is built without f_chmod (FF_USE_CHMOD 0, prebuilt
 * libxilffs), so the attribute byte is changed in the directory entry
 * itself. Right after f_open the volume window holds the entry's sector
 * (fp->dir_sect) and fp->dir_ptr points at the entry in it; the window is
 * clean, because FatFs writes it back before it moves. The byte is
 * changed in the window and the sector written out, so FatFs's cached copy
 * and the medium agree.
 */
int block_store_protect(const char *name, int readonly)
{
	char path[PATH_BYTES];
	FILINFO fno;
	FIL f;
	uint8_t *attr;
	uint8_t old;
	int rc = admin_target(name, path, &fno);

	if (rc != AAR_OK)
		return rc;
	if (f_open(&f, path, FA_READ | FA_OPEN_EXISTING) != FR_OK)
		return AAR_E_IO;
	if (volume->winsect != f.dir_sect || volume->wflag ||
	    f.dir_ptr < volume->win ||
	    f.dir_ptr >= volume->win + sizeof(volume->win)) {
		(void)f_close(&f);
		return AAR_E_IO;
	}
	attr = f.dir_ptr + DIR_ENTRY_ATTR;
	old = *attr;
	*attr = readonly ? (uint8_t)(old | AM_RDO) : (uint8_t)(old & ~AM_RDO);
	if (*attr != old &&
	    (disk_write(volume->pdrv, volume->win, volume->winsect, 1u) != RES_OK ||
	     disk_ioctl(volume->pdrv, CTRL_SYNC, NULL) != RES_OK)) {
		/* The cached sector keeps what the medium may still hold. */
		*attr = old;
		rc = AAR_E_IO;
	}
	(void)f_close(&f);
	return rc;
}

/* ---- The administration ops on the mailbox (block_store_admin.h) ------- */

static uint32_t get_be32(const volatile uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

_Static_assert(BLOCK_STORE_NAME_BYTES <= BLOCK_ADMIN_NAME_BYTES,
	       "an 8.3 name fits the wire field");

/* A NUL-terminated name from BLOCK_ADMIN_NAME_BYTES request bytes. */
static int admin_name(const volatile uint8_t *p, char *name)
{
	uint32_t i;

	for (i = 0u; i < BLOCK_ADMIN_NAME_BYTES; i++) {
		name[i] = (char)p[i];
		if (name[i] == '\0')
			return 1;
	}
	return 0;
}

static uint16_t admin_status(int rc)
{
	switch (rc) {
	case AAR_OK:
		return SDK_STATUS_OK;
	case AAR_E_INVAL:
		return SDK_STATUS_BAD_REQUEST;
	case AAR_E_NOENT:
		return SDK_STATUS_NOT_FOUND;
	case AAR_E_BUSY:
		return SDK_STATUS_BUSY;
	default:
		return SDK_STATUS_IO_ERROR;
	}
}

uint16_t block_store_admin_busy(uint8_t *reply, uint16_t *reply_len)
{
	memset(reply, 0, BLOCK_ADMIN_REPLY_BYTES);
	put_be32(reply, (uint32_t)AAR_E_BUSY);
	*reply_len = 4u;
	return admin_status(AAR_E_BUSY);
}

uint16_t block_store_admin(uint32_t op, const volatile uint8_t *req,
			   uint16_t req_len, uint8_t *reply,
			   uint16_t *reply_len)
{
	char name[BLOCK_ADMIN_NAME_BYTES];
	int rc;

	memset(reply, 0, BLOCK_ADMIN_REPLY_BYTES);
	*reply_len = 4u;
	if (op == BLOCK_ADMIN_LIST) {
		aar_block_info info;
		uint32_t total = 0u;

		if (req_len < 4u) {
			rc = AAR_E_INVAL;
		} else {
			rc = block_store_list(get_be32(req), &info, 1u, &total);
			if (rc == AAR_OK && get_be32(req) >= total) {
				put_be32(reply, total);
				return SDK_STATUS_NOT_FOUND;
			}
			if (rc == AAR_OK) {
				put_be32(reply, total);
				put_be32(reply + 4, (uint32_t)info.sector_count);
				put_be32(reply + 8, info.flags);
				put_be32(reply + 12, info.sector_size);
				memcpy(reply + 16, info.name, BLOCK_STORE_NAME_BYTES);
				*reply_len = 32u;
				return SDK_STATUS_OK;
			}
		}
	} else if (op == BLOCK_ADMIN_CREATE) {
		rc = req_len < 4u + BLOCK_ADMIN_NAME_BYTES ||
		     !admin_name(req + 4, name) ? AAR_E_INVAL :
		     block_store_create_begin(name, get_be32(req));
	} else if (op == BLOCK_ADMIN_CREATE_STATUS) {
		uint32_t state, done, total;
		int32_t result;

		block_store_create_status(&state, &done, &total, &result, name);
		put_be32(reply, state);
		put_be32(reply + 4, done);
		put_be32(reply + 8, total);
		put_be32(reply + 12, (uint32_t)result);
		memcpy(reply + 16, name, BLOCK_STORE_NAME_BYTES);
		*reply_len = 32u;
		return SDK_STATUS_OK;
	} else if (op == BLOCK_ADMIN_DELETE) {
		rc = req_len < BLOCK_ADMIN_NAME_BYTES || !admin_name(req, name) ?
		     AAR_E_INVAL : block_store_delete(name);
	} else if (op == BLOCK_ADMIN_PROTECT) {
		rc = req_len < 4u + BLOCK_ADMIN_NAME_BYTES ||
		     !admin_name(req + 4, name) || get_be32(req) > 1u ?
		     AAR_E_INVAL : block_store_protect(name, (int)get_be32(req));
	} else {
		rc = AAR_E_INVAL;
	}
	put_be32(reply, (uint32_t)rc);
	return admin_status(rc);
}
