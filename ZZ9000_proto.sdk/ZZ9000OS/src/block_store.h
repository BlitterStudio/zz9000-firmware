/*
 * AAR block stores on the SD card (AAR_GROUP_BLOCK, spec 8.11).
 *
 * A store is a preallocated image file in 0:/AAR/BLOCK on the SD card's
 * FAT volume; its name is the file's 8.3 name. Opening one resolves its
 * cluster chain into an extent map, and every read and write after that is
 * raw sector I/O inside the map: no write reaches FAT metadata, another
 * file or BOOT.bin, and a store never grows. The HDF that zzsd.device
 * serves is never a store, wherever ZZ9000.CFG puts it.
 *
 * Core 0 only. FatFs is built without reentrancy, so every call here runs
 * in core 0's main loop (or its mailbox dispatch) beside zzsd, the
 * firmware update and the configuration writer, never while a firmware
 * update job owns the card. Apps reach the stores through the request
 * channels of zzapp_services.c; the SDK tool zz9k-blockstore reaches the
 * administration calls through the mailbox.
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BLOCK_STORE_H
#define BLOCK_STORE_H

#include <stdint.h>

#include "aar/app.h"

#define BLOCK_STORE_DIR          "0:/AAR/BLOCK"
#define BLOCK_STORE_SECTOR_BYTES 512u
/* aar_block_info.max_sectors: one bounce buffer of a request channel. */
#define BLOCK_STORE_MAX_SECTORS  128u
/* Stores open at once, over all apps. */
#define BLOCK_STORE_SLOTS        8u
/* Extents per open store: a file whose chain needs more is refused. */
#define BLOCK_STORE_EXTENTS      512u
/* An 8.3 name and its NUL. */
#define BLOCK_STORE_NAME_BYTES   13u
/* Largest store: the FAT file size limit, in whole sectors. */
#define BLOCK_STORE_MAX_STORE_SECTORS (0xFFFFFFFFu / BLOCK_STORE_SECTOR_BYTES)

/* Spec 8.11 name syntax: 1..63 bytes of [A-Za-z0-9._-], not starting with
 * a dot. Both cores check it. */
static inline int block_store_name_valid(const char *name)
{
	uint32_t n;

	if (!name || name[0] == '\0' || name[0] == '.')
		return 0;
	for (n = 0u; name[n] != '\0'; n++) {
		char c = name[n];

		if (n >= AAR_BLOCK_NAME_MAX ||
		    !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		      (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
			return 0;
	}
	return 1;
}
/* A valid name this platform can hold: an 8.3 FAT short name (at most 8
 * characters, one optional dot and at most 3 more). Other valid names are
 * simply not found. */
int block_store_name_fits(const char *name);

/* The FatFs FATFS the stores live on, mounted by sd_storage; NULL when
 * there is none. `hdf_sclust` is the first cluster of the HDF zzsd.device
 * serves (0: none), which is never opened, listed, changed or deleted. */
void block_store_attach(void *fatfs, uint32_t hdf_sclust);
int block_store_available(void);

/* Stores in directory order: *total is their number, and the records from
 * index `first` are written to out[0..max-1]. */
int block_store_list(uint32_t first, aar_block_info *out, uint32_t max,
		     uint32_t *total);
/* A slot number >= 0 for the open, or AAR_E_*. Readers share a slot; a
 * write open is exclusive against every other open of the store. */
int block_store_open(const char *name, uint32_t mode, aar_block_info *info);
/* Undoes one open made with `mode`; a write open is flushed first. */
int block_store_close(int slot, uint32_t mode);
/* `count` sectors from `sector`; AAR_E_INVAL outside the store, AAR_E_IO
 * on a medium error. `buf` is DMA-able and cache-line aligned; the cache
 * maintenance around the SD DMA is done here, on core 0. */
int block_store_read(int slot, uint32_t sector, uint32_t count, void *buf);
int block_store_write(int slot, uint32_t sector, uint32_t count,
		      const void *buf);
int block_store_flush(int slot);
/* Open slots, for the tests and the administration refusals. */
uint32_t block_store_open_count(void);

/* Administration (zz9k-blockstore). A create runs in steps from
 * block_store_poll() so the main loop keeps serving the Amiga while the
 * file is written with zeros; block_store_create_status() reports it. */
int block_store_create_begin(const char *name, uint32_t sectors);
/* One step of a running create: 1 while it runs, 0 when idle. */
int block_store_poll(void);
/* state: 0 none since boot, 1 running, 2 finished with *result. */
void block_store_create_status(uint32_t *state, uint32_t *done,
			       uint32_t *total, int32_t *result, char *name);
int block_store_delete(const char *name);
int block_store_protect(const char *name, int readonly);

#endif /* BLOCK_STORE_H */
