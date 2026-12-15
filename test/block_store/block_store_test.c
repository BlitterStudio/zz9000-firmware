/*
 * AAR block stores on the SD card: block_store.c and fat_extent.c over the
 * firmware's FatFs, with a RAM disk where the SD card would be.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ff.h>
#include <diskio.h>

#include "block_store.h"
#include "block_store_admin.h"
#include "zzapp_services.h"
#include "fat_extent.h"
#include "ramdisk.h"

static unsigned failures;

#define CHECK(cond)                                                          \
	do {                                                                 \
		if (!(cond)) {                                               \
			failures++;                                          \
			fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, \
				__LINE__, #cond);                            \
		}                                                            \
	} while (0)

static FATFS fs;
static uint8_t work[4096];
static uint8_t buf[BLOCK_STORE_MAX_SECTORS * 512u] __attribute__((aligned(64)));
static uint8_t chk[BLOCK_STORE_MAX_SECTORS * 512u];
/* A buffer the SD DMA sees through the RAM disk's cache model. */
static uint8_t dma[4u * 512u] __attribute__((aligned(64)));

/* A fresh FAT32 volume, mounted and handed to the stores. */
static void fresh_volume(void)
{
	ramdisk_init(0xA5u);
	if (f_mkfs("0:", FM_FAT32, 512u, work, sizeof(work)) != FR_OK ||
	    f_mount(&fs, "0:", 1) != FR_OK) {
		fprintf(stderr, "cannot make the RAM volume\n");
		exit(1);
	}
	block_store_attach(&fs, 0u);
}

static void remount(void)
{
	(void)f_mount(NULL, "0:", 0);
	CHECK(f_mount(&fs, "0:", 1) == FR_OK);
	block_store_attach(&fs, 0u);
}

static uint8_t pattern(uint32_t sector, uint32_t i, uint8_t seed)
{
	return (uint8_t)(sector * 7u + i * 13u + seed);
}

/* A file of `sectors` sectors whose bytes follow pattern(seed). */
static void make_file(const char *path, uint32_t sectors, uint8_t seed)
{
	FIL f;
	UINT bw;
	uint32_t s;
	uint32_t i;

	(void)f_mkdir("0:/AAR");
	(void)f_mkdir("0:/AAR/BLOCK");
	CHECK(f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
	for (s = 0u; s < sectors; s++) {
		for (i = 0u; i < 512u; i++)
			buf[i] = pattern(s, i, seed);
		CHECK(f_write(&f, buf, 512u, &bw) == FR_OK && bw == 512u);
	}
	CHECK(f_close(&f) == FR_OK);
}

/* Two files grown one cluster at a time in turn: each chain alternates
 * with the other's, so both are fragmented into `sectors` extents. */
static void make_interleaved(const char *a, const char *b, uint32_t sectors)
{
	FIL fa;
	FIL fb;
	UINT bw;
	uint32_t s;
	uint32_t i;

	(void)f_mkdir("0:/AAR");
	(void)f_mkdir("0:/AAR/BLOCK");
	CHECK(f_open(&fa, a, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
	CHECK(f_open(&fb, b, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
	for (s = 0u; s < sectors; s++) {
		for (i = 0u; i < 512u; i++)
			buf[i] = pattern(s, i, 1u);
		CHECK(f_write(&fa, buf, 512u, &bw) == FR_OK && bw == 512u);
		for (i = 0u; i < 512u; i++)
			buf[i] = pattern(s, i, 2u);
		CHECK(f_write(&fb, buf, 512u, &bw) == FR_OK && bw == 512u);
	}
	CHECK(f_close(&fa) == FR_OK && f_close(&fb) == FR_OK);
}

/* The file's bytes as FatFs reads them, compared with pattern(seed) except
 * for `n` sectors from `from`, which must hold `fill`. */
static int file_matches(const char *path, uint32_t sectors, uint8_t seed,
			uint32_t from, uint32_t n, uint8_t fill)
{
	FIL f;
	UINT br;
	uint32_t s;
	uint32_t i;
	int ok = 1;

	if (f_open(&f, path, FA_READ) != FR_OK)
		return 0;
	for (s = 0u; s < sectors; s++) {
		if (f_read(&f, chk, 512u, &br) != FR_OK || br != 512u) {
			ok = 0;
			break;
		}
		for (i = 0u; i < 512u; i++) {
			uint8_t want = (s >= from && s - from < n) ? fill :
				       pattern(s, i, seed);
			if (chk[i] != want)
				ok = 0;
		}
	}
	(void)f_close(&f);
	return ok;
}

static FSIZE_t file_size(const char *path)
{
	FILINFO fno;

	return f_stat(path, &fno) == FR_OK ? fno.fsize : (FSIZE_t)-1;
}

static void test_names(void)
{
	char long_name[80];

	CHECK(block_store_name_valid("DOS.IMG"));
	CHECK(block_store_name_valid("a-b_c.1"));
	CHECK(!block_store_name_valid(""));
	CHECK(!block_store_name_valid(NULL));
	CHECK(!block_store_name_valid(".hidden"));
	CHECK(!block_store_name_valid("has space"));
	CHECK(!block_store_name_valid("a/b"));
	CHECK(!block_store_name_valid("a:b"));
	memset(long_name, 'x', 63u);
	long_name[63] = '\0';
	CHECK(block_store_name_valid(long_name));
	long_name[63] = 'x';
	long_name[64] = '\0';
	CHECK(!block_store_name_valid(long_name));

	CHECK(block_store_name_fits("DOS.IMG"));
	CHECK(block_store_name_fits("ABCDEFGH.XYZ"));
	CHECK(block_store_name_fits("disk"));
	CHECK(!block_store_name_fits("ABCDEFGHI"));
	CHECK(!block_store_name_fits("a.b.c"));
	CHECK(!block_store_name_fits("disk.imag"));
	CHECK(!block_store_name_fits("disk."));
	printf("names: ok\n");
}

/* fat_extent_run hands out only sectors inside the file. */
static void test_extent_bounds(void)
{
	struct fat_extent ext[2] = {
		{ 0u, 1000u, 8u }, { 8u, 5000u, 8u }
	};
	struct fat_extent_map map = { ext, 2u, 2u, 14u };
	uint32_t lba = 0u;

	CHECK(fat_extent_run(&map, 0u, 3u, &lba) == 3u && lba == 1000u);
	CHECK(fat_extent_run(&map, 6u, 5u, &lba) == 2u && lba == 1006u);
	CHECK(fat_extent_run(&map, 8u, 5u, &lba) == 5u && lba == 5000u);
	CHECK(fat_extent_run(&map, 13u, 1u, &lba) == 1u && lba == 5005u);
	/* The rest of the last cluster is not the file's. */
	CHECK(fat_extent_run(&map, 14u, 1u, &lba) == 0u);
	CHECK(fat_extent_run(&map, 13u, 2u, &lba) == 0u);
	CHECK(fat_extent_run(&map, 0xFFFFFFFFu, 2u, &lba) == 0u);
	CHECK(fat_extent_run(&map, 0u, 0u, &lba) == 0u);
	map.count = 0u;
	CHECK(fat_extent_run(&map, 0u, 1u, &lba) == 0u);
	printf("extent bounds: ok\n");
}

/* The map of a fragmented file finds every sector where FatFs has it. */
static void test_fragmented_map_and_io(void)
{
	aar_block_info info;
	uint32_t fat_lo;
	uint32_t data_lo;
	int a;
	uint32_t i;

	fresh_volume();
	make_interleaved("0:/AAR/BLOCK/FRAG.IMG", "0:/AAR/BLOCK/PAD.IMG", 40u);
	a = block_store_open("frag.img", AAR_BLOCK_READ | AAR_BLOCK_WRITE, &info);
	CHECK(a >= 0);
	CHECK(info.sector_count == 40u && info.sector_size == 512u &&
	      info.max_sectors == BLOCK_STORE_MAX_SECTORS);
	CHECK(strcmp(info.name, "FRAG.IMG") == 0);
	CHECK((info.flags & AAR_BLOCKF_IN_USE) != 0u);

	CHECK(block_store_read(a, 0u, 40u, buf) == AAR_OK);
	for (i = 0u; i < 40u * 512u; i++)
		if (buf[i] != pattern(i / 512u, i % 512u, 1u))
			break;
	CHECK(i == 40u * 512u);

	/* A write across many fragments lands in the file and nowhere
	 * else: not in the other file, the FAT or the directory. */
	fat_lo = fs.fatbase;
	data_lo = fs.database;
	ramdisk_reset_stats();
	memset(buf, 0x3Cu, 30u * 512u);
	CHECK(block_store_write(a, 5u, 30u, buf) == AAR_OK);
	CHECK(ramdisk_stats.write_lo >= data_lo);
	CHECK(ramdisk_stats.write_lo > fat_lo);
	CHECK(block_store_close(a, AAR_BLOCK_READ | AAR_BLOCK_WRITE) == AAR_OK);
	CHECK(ramdisk_stats.syncs >= 1u);
	CHECK(file_matches("0:/AAR/BLOCK/FRAG.IMG", 40u, 1u, 5u, 30u, 0x3Cu));
	CHECK(file_matches("0:/AAR/BLOCK/PAD.IMG", 40u, 2u, 0u, 0u, 0u));
	CHECK(file_size("0:/AAR/BLOCK/FRAG.IMG") == 40u * 512u);
	CHECK(block_store_open_count() == 0u);
	printf("fragmented map and I/O: ok\n");
}

/* A request outside the store never reaches the medium. */
static void test_bounds(void)
{
	int a;

	fresh_volume();
	make_file("0:/AAR/BLOCK/SMALL.IMG", 10u, 4u);
	make_file("0:/AAR/BLOCK/NEXT.IMG", 10u, 5u);
	a = block_store_open("SMALL.IMG", AAR_BLOCK_READ | AAR_BLOCK_WRITE, NULL);
	CHECK(a >= 0);
	ramdisk_reset_stats();
	memset(buf, 0x77u, sizeof(buf));
	CHECK(block_store_write(a, 9u, 2u, buf) == AAR_E_INVAL);
	CHECK(block_store_write(a, 10u, 1u, buf) == AAR_E_INVAL);
	CHECK(block_store_read(a, 0xFFFFFFFFu, 2u, buf) == AAR_E_INVAL);
	CHECK(block_store_read(a, 0u, 0u, buf) == AAR_E_INVAL);
	CHECK(block_store_read(a, 0u, BLOCK_STORE_MAX_SECTORS + 1u, buf) ==
	      AAR_E_INVAL);
	CHECK(ramdisk_stats.reads == 0u && ramdisk_stats.writes == 0u);
	CHECK(block_store_write(a, 9u, 1u, buf) == AAR_OK);
	CHECK(block_store_read(-1, 0u, 1u, buf) == AAR_E_BADF);
	CHECK(block_store_read(BLOCK_STORE_SLOTS, 0u, 1u, buf) == AAR_E_BADF);
	CHECK(block_store_close(a, AAR_BLOCK_READ | AAR_BLOCK_WRITE) == AAR_OK);
	CHECK(file_matches("0:/AAR/BLOCK/SMALL.IMG", 10u, 4u, 9u, 1u, 0x77u));
	CHECK(file_matches("0:/AAR/BLOCK/NEXT.IMG", 10u, 5u, 0u, 0u, 0u));
	CHECK(file_size("0:/AAR/BLOCK/SMALL.IMG") == 10u * 512u);
	printf("bounds: ok\n");
}

/* Spec 8.11: readers share, a writer excludes everybody. */
static void test_exclusivity(void)
{
	int r1;
	int r2;
	int w;

	fresh_volume();
	make_file("0:/AAR/BLOCK/SHARED.IMG", 8u, 1u);
	r1 = block_store_open("shared.img", AAR_BLOCK_READ, NULL);
	r2 = block_store_open("SHARED.IMG", AAR_BLOCK_READ, NULL);
	CHECK(r1 >= 0 && r2 == r1);
	CHECK(block_store_open("Shared.Img", AAR_BLOCK_READ | AAR_BLOCK_WRITE,
			       NULL) == AAR_E_BUSY);
	CHECK(block_store_write(r1, 0u, 1u, buf) == AAR_E_BADF);
	CHECK(block_store_delete("SHARED.IMG") == AAR_E_BUSY);
	CHECK(block_store_protect("SHARED.IMG", 1) == AAR_E_BUSY);
	CHECK(block_store_close(r1, AAR_BLOCK_READ) == AAR_OK);
	CHECK(block_store_close(r2, AAR_BLOCK_READ) == AAR_OK);
	CHECK(block_store_close(r2, AAR_BLOCK_READ) == AAR_E_BADF);

	w = block_store_open("SHARED.IMG", AAR_BLOCK_READ | AAR_BLOCK_WRITE, NULL);
	CHECK(w >= 0);
	CHECK(block_store_open("SHARED.IMG", AAR_BLOCK_READ, NULL) == AAR_E_BUSY);
	CHECK(block_store_open("SHARED.IMG", AAR_BLOCK_READ | AAR_BLOCK_WRITE,
			       NULL) == AAR_E_BUSY);
	CHECK(block_store_close(w, AAR_BLOCK_READ | AAR_BLOCK_WRITE) == AAR_OK);
	CHECK(block_store_open_count() == 0u);

	CHECK(block_store_open("SHARED.IMG", AAR_BLOCK_WRITE, NULL) == AAR_E_INVAL);
	CHECK(block_store_open("SHARED.IMG", 0u, NULL) == AAR_E_INVAL);
	CHECK(block_store_open("bad name", AAR_BLOCK_READ, NULL) == AAR_E_INVAL);
	CHECK(block_store_open("NOSUCH.IMG", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	/* Valid, but not an 8.3 name: no store can have it here. */
	CHECK(block_store_open("long-store-name.img", AAR_BLOCK_READ, NULL) ==
	      AAR_E_NOENT);
	printf("exclusivity: ok\n");
}

static void test_open_limit(void)
{
	char name[16];
	int slots[BLOCK_STORE_SLOTS];
	uint32_t i;

	fresh_volume();
	for (i = 0u; i <= BLOCK_STORE_SLOTS; i++) {
		char path[40];

		snprintf(path, sizeof(path), "0:/AAR/BLOCK/S%u.IMG", (unsigned)i);
		make_file(path, 2u, (uint8_t)i);
	}
	for (i = 0u; i < BLOCK_STORE_SLOTS; i++) {
		snprintf(name, sizeof(name), "S%u.IMG", (unsigned)i);
		slots[i] = block_store_open(name, AAR_BLOCK_READ, NULL);
		CHECK(slots[i] >= 0);
	}
	snprintf(name, sizeof(name), "S%u.IMG", (unsigned)BLOCK_STORE_SLOTS);
	CHECK(block_store_open(name, AAR_BLOCK_READ, NULL) == AAR_E_NOMEM);
	for (i = 0u; i < BLOCK_STORE_SLOTS; i++)
		CHECK(block_store_close(slots[i], AAR_BLOCK_READ) == AAR_OK);
	printf("open limit: ok\n");
}

/* The read-only attribute: set and cleared by the administration, on the
 * medium (a remount sees it), and a write open is refused while set. */
static void test_readonly(void)
{
	aar_block_info info[4];
	uint32_t n = 0u;
	FILINFO fno;
	int r;

	fresh_volume();
	make_file("0:/AAR/BLOCK/RO.IMG", 4u, 9u);
	CHECK(block_store_protect("RO.IMG", 1) == AAR_OK);
	remount();
	CHECK(f_stat("0:/AAR/BLOCK/RO.IMG", &fno) == FR_OK &&
	      (fno.fattrib & AM_RDO) != 0u);
	CHECK(block_store_open("RO.IMG", AAR_BLOCK_READ | AAR_BLOCK_WRITE, NULL) ==
	      AAR_E_ACCES);
	r = block_store_open("RO.IMG", AAR_BLOCK_READ, &info[0]);
	CHECK(r >= 0 && (info[0].flags & AAR_BLOCKF_READONLY) != 0u);
	/* Readers of a protected store: a write open is still ACCES. */
	CHECK(block_store_open("RO.IMG", AAR_BLOCK_READ | AAR_BLOCK_WRITE, NULL) ==
	      AAR_E_ACCES);
	CHECK(block_store_close(r, AAR_BLOCK_READ) == AAR_OK);
	CHECK(block_store_list(0u, info, 4u, &n) == AAR_OK && n == 1u &&
	      (info[0].flags & AAR_BLOCKF_READONLY) != 0u);
	CHECK(block_store_delete("RO.IMG") == AAR_E_ACCES);
	CHECK(block_store_protect("RO.IMG", 0) == AAR_OK);
	remount();
	CHECK(f_stat("0:/AAR/BLOCK/RO.IMG", &fno) == FR_OK &&
	      (fno.fattrib & AM_RDO) == 0u);
	r = block_store_open("RO.IMG", AAR_BLOCK_READ | AAR_BLOCK_WRITE, NULL);
	CHECK(r >= 0);
	CHECK(block_store_close(r, AAR_BLOCK_READ | AAR_BLOCK_WRITE) == AAR_OK);
	CHECK(file_matches("0:/AAR/BLOCK/RO.IMG", 4u, 9u, 0u, 0u, 0u));
	printf("read-only: ok\n");
}

static void test_list(void)
{
	aar_block_info info[8];
	FIL f;
	UINT bw;
	uint32_t n = 0u;
	int w;

	fresh_volume();
	CHECK(block_store_list(0u, info, 8u, &n) == AAR_OK && n == 0u);
	make_file("0:/AAR/BLOCK/A.IMG", 3u, 1u);
	make_file("0:/AAR/BLOCK/B.IMG", 5u, 1u);
	/* Not stores: a directory, a size that is not whole sectors, an
	 * empty file, and files outside the folder. */
	CHECK(f_mkdir("0:/AAR/BLOCK/SUB") == FR_OK);
	CHECK(f_open(&f, "0:/AAR/BLOCK/ODD.BIN", FA_WRITE | FA_CREATE_ALWAYS) ==
	      FR_OK);
	CHECK(f_write(&f, buf, 100u, &bw) == FR_OK && bw == 100u);
	CHECK(f_close(&f) == FR_OK);
	CHECK(f_open(&f, "0:/AAR/BLOCK/EMPTY.IMG", FA_WRITE | FA_CREATE_ALWAYS) ==
	      FR_OK && f_close(&f) == FR_OK);
	make_file("0:/OUTSIDE.IMG", 4u, 1u);
	make_file("0:/AAR/ALSO.IMG", 4u, 1u);

	w = block_store_open("B.IMG", AAR_BLOCK_READ | AAR_BLOCK_WRITE, NULL);
	CHECK(block_store_list(0u, NULL, 0u, &n) == AAR_OK && n == 2u);
	memset(info, 0, sizeof(info));
	CHECK(block_store_list(0u, info, 8u, &n) == AAR_OK && n == 2u);
	CHECK(strcmp(info[0].name, "A.IMG") == 0 && info[0].sector_count == 3u &&
	      info[0].flags == 0u);
	CHECK(strcmp(info[1].name, "B.IMG") == 0 && info[1].sector_count == 5u &&
	      info[1].flags == AAR_BLOCKF_IN_USE);
	memset(info, 0, sizeof(info));
	CHECK(block_store_list(1u, info, 1u, &n) == AAR_OK && n == 2u &&
	      strcmp(info[0].name, "B.IMG") == 0);
	CHECK(block_store_open("ODD.BIN", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	CHECK(block_store_open("EMPTY.IMG", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	CHECK(block_store_open("SUB", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	CHECK(block_store_open("OUTSIDE.IMG", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	CHECK(block_store_open("ALSO.IMG", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	CHECK(block_store_close(w, AAR_BLOCK_READ | AAR_BLOCK_WRITE) == AAR_OK);

	/* No volume: no stores. */
	block_store_attach(NULL, 0u);
	CHECK(!block_store_available());
	CHECK(block_store_list(0u, info, 8u, &n) == AAR_OK && n == 0u);
	CHECK(block_store_open("A.IMG", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	printf("list: ok\n");
}

/* The HDF zzsd.device serves is never a store, even inside the folder. */
static void test_hdf_excluded(void)
{
	aar_block_info info[4];
	FIL f;
	uint32_t n = 0u;

	fresh_volume();
	make_file("0:/AAR/BLOCK/BOOT.HDF", 16u, 3u);
	make_file("0:/AAR/BLOCK/DATA.IMG", 4u, 1u);
	CHECK(f_open(&f, "0:/AAR/BLOCK/BOOT.HDF", FA_READ) == FR_OK);
	block_store_attach(&fs, f.obj.sclust);
	(void)f_close(&f);
	CHECK(block_store_list(0u, info, 4u, &n) == AAR_OK && n == 1u &&
	      strcmp(info[0].name, "DATA.IMG") == 0);
	CHECK(block_store_open("BOOT.HDF", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	CHECK(block_store_delete("BOOT.HDF") == AAR_E_NOENT);
	CHECK(block_store_protect("BOOT.HDF", 1) == AAR_E_NOENT);
	CHECK(file_matches("0:/AAR/BLOCK/BOOT.HDF", 16u, 3u, 0u, 0u, 0u));
	printf("HDF excluded: ok\n");
}

/* A chain the extent table cannot hold is refused at open. */
static void test_too_fragmented(void)
{
	fresh_volume();
	make_interleaved("0:/AAR/BLOCK/MANY.IMG", "0:/AAR/BLOCK/OTHER.IMG",
			 BLOCK_STORE_EXTENTS + 8u);
	CHECK(block_store_open("MANY.IMG", AAR_BLOCK_READ, NULL) == AAR_E_IO);
	CHECK(block_store_open_count() == 0u);
	printf("too fragmented: ok\n");
}

static int run_create(void)
{
	int steps = 0;

	while (block_store_poll())
		steps++;
	return steps;
}

static void test_create_delete(void)
{
	uint32_t state;
	uint32_t done;
	uint32_t total;
	int32_t result;
	char name[BLOCK_STORE_NAME_BYTES];
	int a;
	uint32_t i;

	fresh_volume();
	/* The folder is made by the first create, not by mounting. */
	CHECK(f_stat("0:/AAR", NULL) == FR_NO_FILE);
	CHECK(block_store_create_begin("new.img", 300u) == AAR_OK);
	CHECK(block_store_create_begin("two.img", 4u) == AAR_E_BUSY);
	block_store_create_status(&state, &done, &total, &result, name);
	CHECK(state == 1u && done == 0u && total == 300u &&
	      strcmp(name, "NEW.IMG") == 0);
	/* Not a store until it is complete. */
	CHECK(block_store_open("NEW.IMG", AAR_BLOCK_READ, NULL) == AAR_E_NOENT);
	CHECK(block_store_delete("NEW.IMG") == AAR_E_NOENT);
	CHECK(run_create() >= 2);
	block_store_create_status(&state, &done, &total, &result, name);
	CHECK(state == 2u && done == 300u && result == AAR_OK);
	CHECK(file_size("0:/AAR/BLOCK/NEW.IMG") == 300u * 512u);
	/* Zeros, where the medium held 0xA5. */
	a = block_store_open("NEW.IMG", AAR_BLOCK_READ, NULL);
	CHECK(a >= 0);
	CHECK(block_store_read(a, 172u, 128u, buf) == AAR_OK);
	for (i = 0u; i < 128u * 512u && buf[i] == 0u; i++)
		;
	CHECK(i == 128u * 512u);
	CHECK(block_store_delete("NEW.IMG") == AAR_E_BUSY);
	CHECK(block_store_close(a, AAR_BLOCK_READ) == AAR_OK);

	CHECK(block_store_create_begin("NEW.IMG", 4u) == AAR_E_EXIST);
	CHECK(block_store_create_begin("a.b.c", 4u) == AAR_E_INVAL);
	CHECK(block_store_create_begin("ok.img", 0u) == AAR_E_INVAL);
	CHECK(block_store_delete("NEW.IMG") == AAR_OK);
	CHECK(file_size("0:/AAR/BLOCK/NEW.IMG") == (FSIZE_t)-1);
	CHECK(block_store_delete("NEW.IMG") == AAR_E_NOENT);

	/* Larger than the volume: the partial file goes again. */
	CHECK(block_store_create_begin("HUGE.IMG", RAMDISK_SECTORS) == AAR_OK);
	run_create();
	block_store_create_status(&state, &done, &total, &result, name);
	CHECK(state == 2u && result == AAR_E_NOSPC);
	CHECK(file_size("0:/AAR/BLOCK/HUGE.IMG") == (FSIZE_t)-1);
	printf("create and delete: ok\n");
}

/* A medium error is AAR_E_IO, and the store stays usable after it. */
static void test_medium_error(void)
{
	int a;

	fresh_volume();
	make_file("0:/AAR/BLOCK/ERR.IMG", 4u, 1u);
	a = block_store_open("ERR.IMG", AAR_BLOCK_READ | AAR_BLOCK_WRITE, NULL);
	CHECK(a >= 0);
	ramdisk_fail_writes = 1;
	CHECK(block_store_write(a, 0u, 1u, buf) == AAR_E_IO);
	ramdisk_fail_writes = 0;
	CHECK(block_store_write(a, 0u, 1u, buf) == AAR_OK);
	CHECK(block_store_close(a, AAR_BLOCK_READ | AAR_BLOCK_WRITE) == AAR_OK);
	printf("medium error: ok\n");
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}

static uint16_t admin(uint32_t op, uint32_t word, const char *name, int busy,
		      uint8_t *reply, uint16_t *len)
{
	uint8_t req[48];
	uint16_t req_len = 0u;

	memset(req, 0, sizeof(req));
	if (op != BLOCK_ADMIN_DELETE) {
		req[0] = (uint8_t)(word >> 24);
		req[1] = (uint8_t)(word >> 16);
		req[2] = (uint8_t)(word >> 8);
		req[3] = (uint8_t)word;
		req_len = 4u;
	}
	if (name) {
		memcpy(req + req_len, name, strlen(name));
		req_len = (uint16_t)(req_len + BLOCK_ADMIN_NAME_BYTES);
	}
	return block_store_admin(op, req, req_len, busy, reply, len);
}

/* The mailbox ops zz9k-blockstore sends, payloads as on the wire. */
static void test_admin_wire(void)
{
	uint8_t reply[BLOCK_ADMIN_REPLY_BYTES];
	uint16_t len = 0u;

	fresh_volume();
	CHECK(admin(BLOCK_ADMIN_LIST, 0u, NULL, 0, reply, &len) ==
	      SDK_STATUS_NOT_FOUND && len == 4u && be32(reply) == 0u);
	CHECK(admin(BLOCK_ADMIN_CREATE, 8u, "wire.img", 0, reply, &len) ==
	      SDK_STATUS_OK && be32(reply) == 0u);
	CHECK(admin(BLOCK_ADMIN_CREATE, 8u, "two.img", 0, reply, &len) ==
	      SDK_STATUS_BUSY && (int32_t)be32(reply) == AAR_E_BUSY);
	CHECK(admin(BLOCK_ADMIN_CREATE_STATUS, 0u, NULL, 0, reply, &len) ==
	      SDK_STATUS_OK && len == 32u && be32(reply) == 1u &&
	      be32(reply + 8) == 8u && strcmp((char *)reply + 16, "WIRE.IMG") == 0);
	while (block_store_poll())
		;
	CHECK(admin(BLOCK_ADMIN_CREATE_STATUS, 0u, NULL, 0, reply, &len) ==
	      SDK_STATUS_OK && be32(reply) == 2u && be32(reply + 4) == 8u &&
	      be32(reply + 12) == 0u);
	CHECK(admin(BLOCK_ADMIN_LIST, 0u, NULL, 0, reply, &len) == SDK_STATUS_OK &&
	      len == 32u && be32(reply) == 1u && be32(reply + 4) == 8u &&
	      be32(reply + 8) == 0u && be32(reply + 12) == 512u &&
	      strcmp((char *)reply + 16, "WIRE.IMG") == 0);
	CHECK(admin(BLOCK_ADMIN_LIST, 1u, NULL, 0, reply, &len) ==
	      SDK_STATUS_NOT_FOUND && be32(reply) == 1u);
	CHECK(admin(BLOCK_ADMIN_PROTECT, 1u, "wire.img", 0, reply, &len) ==
	      SDK_STATUS_OK);
	CHECK(admin(BLOCK_ADMIN_LIST, 0u, NULL, 0, reply, &len) == SDK_STATUS_OK &&
	      be32(reply + 8) == AAR_BLOCKF_READONLY);
	CHECK(admin(BLOCK_ADMIN_DELETE, 0u, "wire.img", 0, reply, &len) ==
	      SDK_STATUS_IO_ERROR && (int32_t)be32(reply) == AAR_E_ACCES);
	CHECK(admin(BLOCK_ADMIN_PROTECT, 2u, "wire.img", 0, reply, &len) ==
	      SDK_STATUS_BAD_REQUEST);
	CHECK(admin(BLOCK_ADMIN_PROTECT, 0u, "wire.img", 0, reply, &len) ==
	      SDK_STATUS_OK);
	/* A firmware update owns the card: nothing reaches it. */
	ramdisk_reset_stats();
	CHECK(admin(BLOCK_ADMIN_DELETE, 0u, "wire.img", 1, reply, &len) ==
	      SDK_STATUS_BUSY && (int32_t)be32(reply) == AAR_E_BUSY);
	CHECK(ramdisk_stats.reads == 0u && ramdisk_stats.writes == 0u);
	CHECK(admin(BLOCK_ADMIN_DELETE, 0u, "wire.img", 0, reply, &len) ==
	      SDK_STATUS_OK);
	CHECK(admin(BLOCK_ADMIN_DELETE, 0u, "wire.img", 0, reply, &len) ==
	      SDK_STATUS_NOT_FOUND && (int32_t)be32(reply) == AAR_E_NOENT);
	CHECK(admin(BLOCK_ADMIN_CREATE, 8u, "bad name", 0, reply, &len) ==
	      SDK_STATUS_BAD_REQUEST);
	/* A name without its NUL inside the field. */
	CHECK(admin(BLOCK_ADMIN_DELETE, 0u, "ABCDEFGHIJKLMNOPQ", 0, reply, &len) ==
	      SDK_STATUS_BAD_REQUEST);
	CHECK(admin(BLOCK_ADMIN_OPS, 0u, NULL, 0, reply, &len) ==
	      SDK_STATUS_BAD_REQUEST);
	printf("admin wire: ok\n");
}

/* The cache maintenance around the SD DMA is block_store.c's: data the CPU
 * wrote reaches the card, and data the card wrote reaches the CPU, even
 * where the cache still holds the CPU's lines. */
static void test_dma_cache(void)
{
	int a;
	uint32_t i;

	fresh_volume();
	ramdisk_cache_watch(dma, sizeof(dma));
	make_file("0:/AAR/BLOCK/DMA.IMG", 4u, 6u);
	a = block_store_open("DMA.IMG", AAR_BLOCK_READ | AAR_BLOCK_WRITE, NULL);
	CHECK(a >= 0);
	/* CPU stores, never cleaned by the caller. */
	memset(dma, 0x5E, 2u * 512u);
	CHECK(block_store_write(a, 0u, 2u, dma) == AAR_OK);
	CHECK(file_matches("0:/AAR/BLOCK/DMA.IMG", 4u, 6u, 0u, 2u, 0x5Eu));
	/* Dirty CPU lines over the buffer must not hide or overwrite what
	 * the card reads into it. */
	memset(dma, 0, sizeof(dma));
	CHECK(block_store_read(a, 2u, 2u, dma) == AAR_OK);
	for (i = 0u; i < 2u * 512u; i++)
		if (dma[i] != pattern(2u + i / 512u, i % 512u, 6u))
			break;
	CHECK(i == 2u * 512u);
	CHECK(block_store_close(a, AAR_BLOCK_READ | AAR_BLOCK_WRITE) == AAR_OK);
	printf("DMA cache maintenance: ok\n");
}

int main(void)
{
	test_names();
	test_extent_bounds();
	test_fragmented_map_and_io();
	test_bounds();
	test_exclusivity();
	test_open_limit();
	test_readonly();
	test_list();
	test_hdf_excluded();
	test_too_fragmented();
	test_create_delete();
	test_medium_error();
	test_admin_wire();
	test_dma_cache();
	if (failures) {
		printf("block_store_test: %u failures\n", failures);
		return 1;
	}
	printf("block_store_test: ok\n");
	return 0;
}
