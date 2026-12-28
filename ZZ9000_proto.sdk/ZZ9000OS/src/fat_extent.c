/*
 * Extent maps of FAT files (see fat_extent.h).
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "fat_extent.h"

#include <stddef.h>

struct fat_window {
	uint8_t *buf;
	uint32_t sectors;
	uint32_t first;   /* first FAT sector held */
	uint32_t count;   /* sectors held, 0: empty */
	fat_extent_read_fn read;
	void *ctx;
};

/* The FAT entry of `clst`. One window read covers many entries, so the
 * walk of a large file costs a handful of reads. */
static int fat_next(const struct fat_geometry *geo, struct fat_window *w,
		    uint32_t clst, uint32_t *next)
{
	uint32_t entry_bytes = geo->fat_bits == 32u ? 4u : 2u;
	uint32_t byte_off = clst * entry_bytes;
	uint32_t sect = geo->fatbase + byte_off / FAT_EXTENT_SECTOR_BYTES;
	const uint8_t *p;

	if (w->count == 0u || sect < w->first || sect >= w->first + w->count) {
		uint32_t fat_end = geo->fatbase + geo->fsize;
		uint32_t n = w->sectors;

		if (sect >= fat_end)
			return -1;
		if (sect + n > fat_end)
			n = fat_end - sect;
		if (w->read(w->ctx, w->buf, sect, n) != 0)
			return -1;
		w->first = sect;
		w->count = n;
	}
	p = w->buf + (sect - w->first) * FAT_EXTENT_SECTOR_BYTES +
	    byte_off % FAT_EXTENT_SECTOR_BYTES;
	if (geo->fat_bits == 32u)
		*next = ((uint32_t)p[0] | (uint32_t)p[1] << 8 |
			 (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24) &
			0x0FFFFFFFu;
	else
		*next = (uint32_t)p[0] | (uint32_t)p[1] << 8;
	return 0;
}

static int push_extent(struct fat_extent_map *map,
		       const struct fat_geometry *geo, uint32_t run_first,
		       uint32_t run_len, uint32_t *covered)
{
	struct fat_extent *e;

	if (map->count >= map->capacity)
		return -1;
	e = &map->extents[map->count++];
	e->vblock = *covered;
	e->lba = geo->database + (run_first - 2u) * geo->csize;
	e->count = run_len * geo->csize;
	*covered += e->count;
	return 0;
}

int fat_extent_build(struct fat_extent_map *map, const struct fat_geometry *geo,
		     uint32_t sclust, uint32_t blocks, uint8_t *win,
		     uint32_t win_sectors, fat_extent_read_fn read, void *ctx)
{
	struct fat_window w = { win, win_sectors, 0u, 0u, read, ctx };
	uint32_t covered = 0u;
	uint32_t clst = sclust;
	uint32_t run_first = sclust;
	uint32_t run_len = 1u;

	map->count = 0u;
	map->blocks = 0u;
	/* FAT12 entries straddle bytes; such volumes stay on FatFs I/O. */
	if ((geo->fat_bits != 16u && geo->fat_bits != 32u) || geo->csize == 0u ||
	    win_sectors == 0u || blocks == 0u || sclust < 2u ||
	    sclust >= geo->n_fatent)
		return -1;

	while ((uint64_t)covered + (uint64_t)run_len * geo->csize < blocks) {
		uint32_t next;

		if (fat_next(geo, &w, clst, &next) != 0)
			goto fail;
		if (next == clst + 1u && next < geo->n_fatent) {
			run_len++;
			clst = next;
			continue;
		}
		if (push_extent(map, geo, run_first, run_len, &covered) != 0)
			goto fail;
		/* The file size says more clusters follow. */
		if (next < 2u || next >= geo->n_fatent)
			goto fail;
		run_first = next;
		run_len = 1u;
		clst = next;
	}
	if (push_extent(map, geo, run_first, run_len, &covered) != 0)
		goto fail;
	map->blocks = blocks;
	return 0;
fail:
	map->count = 0u;
	return -1;
}

uint32_t fat_extent_run(const struct fat_extent_map *map, uint32_t block,
			uint32_t want, uint32_t *lba)
{
	const struct fat_extent *e;
	uint32_t lo = 0u;
	uint32_t hi;
	uint32_t off;
	uint32_t n;

	if (want == 0u || map->count == 0u ||
	    (uint64_t)block + want > map->blocks)
		return 0u;
	/* Extents are sorted by vblock and cover the file without gaps. */
	hi = map->count - 1u;
	while (lo < hi) {
		uint32_t mid = (lo + hi + 1u) / 2u;

		if (map->extents[mid].vblock <= block)
			lo = mid;
		else
			hi = mid - 1u;
	}
	e = &map->extents[lo];
	off = block - e->vblock;
	if (off >= e->count)
		return 0u;
	n = e->count - off;
	if (n > want)
		n = want;
	*lba = e->lba + off;
	return n;
}
