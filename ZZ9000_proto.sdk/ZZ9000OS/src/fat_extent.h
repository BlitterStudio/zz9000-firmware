/*
 * Extent maps of FAT files: a file's cluster chain resolved into runs of
 * physical sectors, so block I/O can go straight to the medium without
 * FatFs walking the chain on every seek.
 *
 * The unit knows the FAT layout only through struct fat_geometry and reads
 * FAT sectors through a callback, so the same code maps the HDF that
 * zzsd.device serves (sd_storage.c) and the AAR block stores
 * (block_store.c). An extent map is the only way either of them reaches
 * the medium: fat_extent_run() refuses every range outside the file.
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef FAT_EXTENT_H
#define FAT_EXTENT_H

#include <stdint.h>

#define FAT_EXTENT_SECTOR_BYTES 512u

/* What the chain walk needs from the mounted volume (FatFs FATFS fields). */
struct fat_geometry {
	uint8_t fat_bits;   /* 16 or 32; FAT12 and exFAT are not mapped */
	uint32_t fatbase;   /* first sector of the FAT */
	uint32_t fsize;     /* sectors per FAT */
	uint32_t n_fatent;  /* clusters + 2 */
	uint32_t database;  /* first sector of cluster 2 */
	uint32_t csize;     /* sectors per cluster */
};

struct fat_extent {
	uint32_t vblock;    /* first logical sector of the run in the file */
	uint32_t lba;       /* first physical sector of the run */
	uint32_t count;     /* sectors in the run */
};

/* A map over caller-owned storage. `blocks` is the file's length in
 * sectors; the extents may cover a little more (the rest of the last
 * cluster), which fat_extent_run never hands out. */
struct fat_extent_map {
	struct fat_extent *extents;
	uint32_t capacity;
	uint32_t count;
	uint32_t blocks;
};

/* Reads `count` sectors at `lba` into `buf`: 0 on success. */
typedef int (*fat_extent_read_fn)(void *ctx, uint8_t *buf, uint32_t lba,
				  uint32_t count);

/*
 * Walks the chain that starts at `sclust` until it covers `blocks`
 * sectors. `win` is a scratch window of `win_sectors` sectors for FAT
 * reads (aligned for the medium's DMA). Returns 0 and fills map->count,
 * or -1 when the volume is FAT12, the chain is shorter than the file or
 * corrupt, or it needs more extents than map->capacity. On failure the
 * map is empty.
 */
int fat_extent_build(struct fat_extent_map *map, const struct fat_geometry *geo,
		     uint32_t sclust, uint32_t blocks, uint8_t *win,
		     uint32_t win_sectors, fat_extent_read_fn read, void *ctx);

/*
 * The physical run for `want` sectors from logical sector `block`: returns
 * how many of them are contiguous from *lba (at least 1), or 0 when
 * `want` is 0 or any sector of block..block+want-1 lies outside the file.
 * Callers loop until the request is done; a 0 means nothing may be read or
 * written.
 */
uint32_t fat_extent_run(const struct fat_extent_map *map, uint32_t block,
			uint32_t want, uint32_t *lba);

#endif /* FAT_EXTENT_H */
