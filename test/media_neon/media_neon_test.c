/*
 * NEON exactness of the shared-buffer media converter (sdk_media_output.c).
 *
 * run.sh links two builds of the converter for ARM: the one the firmware
 * uses, with the NEON kernels, and a scalar one with its symbols renamed to
 * *_scalar. Every case converts the same picture with both and compares the
 * whole destination. The source planes and the destinations end at an
 * unmapped page, so a kernel that reads or writes past them faults.
 *
 * The scalar build is itself compared with a literal reference by
 * test/media/media_output_test.c.
 *
 * The timings at the end are of emulated code. They say nothing about the
 * card.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "sdk_media_output.h"

uint16_t sdk_media_output_convert_scalar(
	const struct SDKMediaOutputJob *job,
	const struct SDKVideoDecodedFrame *frame, const uint8_t *palette,
	struct SDKMediaOutputLayer *layer);

static unsigned cases;
static unsigned failures;

static uint32_t rng = 0x2545f491U;

static uint32_t rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

/* ---- buffers that end at an unmapped page ---------------------------- */

struct guarded {
	uint8_t *base;
	size_t mapped;
	uint8_t *p;
};

static struct guarded guard_alloc(size_t bytes)
{
	size_t page = (size_t)sysconf(_SC_PAGESIZE);
	size_t data = (bytes + page - 1U) / page * page;
	struct guarded g;

	g.mapped = data + page;
	g.base = mmap(0, g.mapped, PROT_READ | PROT_WRITE,
	              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (g.base == MAP_FAILED ||
	    mprotect(g.base + data, page, PROT_NONE) != 0) {
		printf("cannot map a guarded buffer\n");
		exit(2);
	}
	g.p = g.base + data - bytes;
	return g;
}

static void guard_free(struct guarded *g)
{
	munmap(g->base, g->mapped);
}

/* ---- pictures -------------------------------------------------------- */

struct picture {
	struct SDKVideoDecodedFrame f;
	struct guarded y, cb, cr;
};

/* Planes with a pitch of exactly their width, filled with random bytes. */
static void picture_alloc(struct picture *p, unsigned w, unsigned h)
{
	unsigned cw = (w + 1U) / 2U, ch = (h + 1U) / 2U;
	size_t i;

	memset(p, 0, sizeof(*p));
	p->y = guard_alloc((size_t)w * h);
	p->cb = guard_alloc((size_t)cw * ch);
	p->cr = guard_alloc((size_t)cw * ch);
	for (i = 0; i < (size_t)w * h; i++)
		p->y.p[i] = (uint8_t)rnd();
	for (i = 0; i < (size_t)cw * ch; i++) {
		p->cb.p[i] = (uint8_t)rnd();
		p->cr.p[i] = (uint8_t)rnd();
	}
	p->f.width = w;
	p->f.height = h;
	p->f.y_pitch = w;
	p->f.chroma_pitch = cw;
	p->f.y = p->y.p;
	p->f.cb = p->cb.p;
	p->f.cr = p->cr.p;
}

static void picture_free(struct picture *p)
{
	guard_free(&p->y);
	guard_free(&p->cb);
	guard_free(&p->cr);
}

struct variant {
	uint32_t format;
	uint32_t flags;
};

static const struct variant variants[] = {
	{ SDK_SURFACE_FORMAT_RGB565, 0 },
	{ SDK_SURFACE_FORMAT_RGB565, SDK_MEDIA_OUTPUT_DITHER_ORDERED },
	{ SDK_SURFACE_FORMAT_RGB555, 0 },
	{ SDK_SURFACE_FORMAT_RGB555, SDK_MEDIA_OUTPUT_DITHER_ORDERED },
	{ SDK_SURFACE_FORMAT_RGB565, SDK_MEDIA_OUTPUT_SCALE_NEAREST },
	{ SDK_SURFACE_FORMAT_RGB555, SDK_MEDIA_OUTPUT_SCALE_NEAREST |
	                             SDK_MEDIA_OUTPUT_DITHER_ORDERED },
	{ SDK_SURFACE_FORMAT_INDEX8, 8 | SDK_MEDIA_OUTPUT_DITHER_ORDERED },
	{ SDK_SURFACE_FORMAT_INDEX8, 2 },
	{ SDK_SURFACE_FORMAT_INDEX8, 8 | SDK_MEDIA_OUTPUT_PALETTE_HOST |
	                             SDK_MEDIA_OUTPUT_DITHER_ORDERED },
	{ SDK_SURFACE_FORMAT_PLANAR, 5 | SDK_MEDIA_OUTPUT_DITHER_ORDERED },
	{ SDK_SURFACE_FORMAT_PLANAR, 8 | SDK_MEDIA_OUTPUT_PLANAR_INTERLEAVED },
};

#define VARIANTS (sizeof(variants) / sizeof(variants[0]))

static uint8_t host_palette[SDK_MEDIA_OUTPUT_PALETTE_BYTES];

/* A job for `dw` x `dh` with `padding` spare bytes after each row. */
static void make_job(struct SDKMediaOutputJob *job, unsigned dw, unsigned dh,
	                 const struct variant *v, unsigned padding)
{
	struct SDKMediaOutputConfig cfg;
	struct SDKMediaOutputLayout layout;

	memset(&cfg, 0, sizeof(cfg));
	cfg.width = dw;
	cfg.height = dh;
	cfg.format = v->format;
	cfg.flags = v->flags;
	cfg.pitch = (v->format == SDK_SURFACE_FORMAT_INDEX8 ? dw
	             : v->format == SDK_SURFACE_FORMAT_PLANAR ? (dw + 7U) / 8U
	             : 2U * dw) + padding;
	if (sdk_media_output_check(&cfg, &layout) != SDK_STATUS_OK) {
		printf("config rejected: %u x %u format %u flags %x\n", dw, dh,
		       (unsigned)v->format, (unsigned)v->flags);
		exit(2);
	}
	memset(job, 0, sizeof(*job));
	job->pitch = cfg.pitch;
	job->width = (uint16_t)dw;
	job->height = (uint16_t)dh;
	job->flags = (uint16_t)v->flags;
	job->format = (uint8_t)v->format;
	job->depth = (uint8_t)layout.depth;
}

/* Converts `pic` with both builds; returns 1 when the destinations match. */
static int compare(const struct picture *pic, struct SDKMediaOutputJob *job)
{
	size_t bytes = sdk_media_output_job_bytes(job);
	struct guarded want = guard_alloc(bytes);
	struct guarded got = guard_alloc(bytes);
	const uint8_t *palette =
		(job->flags & SDK_MEDIA_OUTPUT_PALETTE_HOST) != 0U
		? host_palette : 0;
	uint16_t sw, sn;
	int same;

	memset(want.p, 0xa5, bytes);
	memset(got.p, 0xa5, bytes);
	job->dst_addr = (uint32_t)(uintptr_t)want.p;
	sw = sdk_media_output_convert_scalar(job, &pic->f, palette, 0);
	job->dst_addr = (uint32_t)(uintptr_t)got.p;
	sn = sdk_media_output_convert(job, &pic->f, palette, 0);
	same = sw == SDK_STATUS_OK && sn == SDK_STATUS_OK &&
	       memcmp(want.p, got.p, bytes) == 0;
	cases++;
	if (!same) {
		size_t i = 0;

		while (i < bytes && want.p[i] == got.p[i])
			i++;
		if (failures < 10U)
			printf("MISMATCH %lux%lu -> %ux%u format %u flags %x at byte "
			       "%zu: scalar %02x neon %02x (status %u %u)\n",
			       (unsigned long)pic->f.width,
			       (unsigned long)pic->f.height, job->width, job->height,
			       job->format, job->flags, i, i < bytes ? want.p[i] : 0,
			       i < bytes ? got.p[i] : 0, sw, sn);
		failures++;
	}
	guard_free(&want);
	guard_free(&got);
	return same;
}

static void run_geometry(unsigned sw, unsigned sh, unsigned dw, unsigned dh)
{
	struct picture pic;
	unsigned v;

	picture_alloc(&pic, sw, sh);
	for (v = 0; v < VARIANTS; v++) {
		struct SDKMediaOutputJob job;

		/* no padding puts the last row against the unmapped page; an odd
		 * pitch leaves the 16-bit rows unaligned */
		make_job(&job, dw, dh, &variants[v], v & 1U ? 3U : 0U);
		(void)compare(&pic, &job);
	}
	picture_free(&pic);
}

static void test_edge_sizes(void)
{
	static const struct {
		unsigned w, h;
	} sizes[] = {
		{ 1, 1 }, { 2, 2 }, { 3, 3 }, { 5, 1 }, { 1, 5 }, { 7, 9 },
		{ 8, 8 }, { 9, 7 }, { 15, 15 }, { 16, 16 }, { 17, 13 }, { 31, 3 },
		{ 33, 25 }, { 63, 5 }, { 640, 360 }, { 641, 361 }, { 720, 576 },
		{ 1920, 1088 },
	};
	static const struct {
		unsigned sw, sh, dw, dh;
	} scaled[] = {
		{ 320, 180, 640, 360 },     /* twice the size */
		{ 640, 360, 640, 480 },     /* rows only */
		{ 640, 360, 720, 360 },     /* columns only */
		{ 720, 576, 640, 360 },     /* shrink below two */
		{ 640, 360, 639, 359 },
		{ 320, 240, 1920, 1088 },
		{ 1920, 1088, 640, 360 },   /* area on both axes */
		{ 640, 480, 320, 240 },
		{ 96, 64, 33, 64 },         /* point sampling, taps far apart */
		{ 200, 8, 96, 8 },
	};
	unsigned i, w;

	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
		run_geometry(sizes[i].w, sizes[i].h, sizes[i].w, sizes[i].h);
	for (i = 0; i < sizeof(scaled) / sizeof(scaled[0]); i++)
		run_geometry(scaled[i].sw, scaled[i].sh, scaled[i].dw, scaled[i].dh);
	/* every row length around the block sizes of the kernels */
	for (w = 1; w <= 48; w++) {
		/* as wide as the source, where the RGB rows upsample the chroma
		 * themselves: the source's height, odd, enlarged and averaged */
		run_geometry(w, 6, w, 6);
		run_geometry(w, 7, w, 7);
		run_geometry(w, 6, w, 11);
		run_geometry(w, 12, w, 5);
		run_geometry(40, 12, w, 9);
		run_geometry(w, 6, 47, 11);
	}
}

static void test_random_geometries(void)
{
	unsigned i;

	for (i = 0; i < 400; i++) {
		unsigned sw = 1U + rnd() % 130U, sh = 1U + rnd() % 40U;
		unsigned dw = 1U + rnd() % 130U, dh = 1U + rnd() % 40U;
		struct picture pic;
		struct SDKMediaOutputJob job;
		unsigned k;

		if (i & 1U) {
			/* sizes close to each other: the bilinear kernels */
			dw = sw + rnd() % 9U;
			dh = sh + rnd() % 9U;
		}
		if (i % 3U == 0U)
			dw = sw;
		picture_alloc(&pic, sw, sh);
		for (k = 0; k < 4U; k++) {
			make_job(&job, dw, dh, &variants[rnd() % VARIANTS], rnd() % 5U);
			(void)compare(&pic, &job);
		}
		picture_free(&pic);
	}
}

/* Every (Y, Cb, Cr) through the colour matrix and the quantiser, both RGB
 * formats with and without dither: 64 pictures of 512x512 at their own size,
 * each chroma sample covering a 2x2 block of luma. Point sampling gives that
 * by definition and takes the rows with separate passes. Bilinear gives the
 * same values from these chroma ramps of step one and takes the rows that
 * upsample as they convert. */
static void test_all_colours(void)
{
	struct picture pic;
	unsigned frame, x, y, v;

	picture_alloc(&pic, 512, 512);
	for (y = 0; y < 256U; y++) {
		for (x = 0; x < 256U; x++) {
			pic.cb.p[y * 256U + x] = (uint8_t)x;
			pic.cr.p[y * 256U + x] = (uint8_t)y;
		}
	}
	for (frame = 0; frame < 64U; frame++) {
		for (y = 0; y < 512U; y++)
			for (x = 0; x < 512U; x++)
				pic.y.p[y * 512U + x] =
					(uint8_t)(4U * frame + (x & 1U) + 2U * (y & 1U));
		for (v = 0; v < 8U; v++) {
			struct variant var = variants[v & 3U];
			struct SDKMediaOutputJob job;

			if (v >= 4U)
				var.flags |= SDK_MEDIA_OUTPUT_SCALE_NEAREST;
			make_job(&job, 512, 512, &var, 0U);
			if (!compare(&pic, &job)) {
				picture_free(&pic);
				return;
			}
		}
	}
	picture_free(&pic);
}

/* ---- cost under emulation -------------------------------------------- */

typedef uint16_t convert_fn(const struct SDKMediaOutputJob *,
	                        const struct SDKVideoDecodedFrame *,
	                        const uint8_t *, struct SDKMediaOutputLayer *);

static double best_ms(convert_fn *convert, const struct SDKMediaOutputJob *job,
	                  const struct SDKVideoDecodedFrame *frame)
{
	double best = 1e12;
	unsigned i;

	(void)convert(job, frame, 0, 0);
	for (i = 0; i < 10U; i++) {
		struct timespec a, b;
		double ms;

		clock_gettime(CLOCK_MONOTONIC, &a);
		(void)convert(job, frame, 0, 0);
		clock_gettime(CLOCK_MONOTONIC, &b);
		ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
		if (ms < best)
			best = ms;
	}
	return best;
}

static void bench(void)
{
	struct picture pic;
	unsigned v;

	picture_alloc(&pic, 640, 360);
	printf("EMULATED (qemu-arm) cost of one 640x360 -> 640x360 frame, best "
	       "of 10;\nnot a timing of the card:\n");
	for (v = 0; v < 2U; v++) {
		struct SDKMediaOutputJob job;
		struct guarded dst;

		make_job(&job, 640, 360, &variants[v], 0U);
		dst = guard_alloc(sdk_media_output_job_bytes(&job));
		job.dst_addr = (uint32_t)(uintptr_t)dst.p;
		printf("  RGB565 %-9s scalar %7.2f ms   NEON %7.2f ms\n",
		       v ? "dithered" : "plain",
		       best_ms(sdk_media_output_convert_scalar, &job, &pic.f),
		       best_ms(sdk_media_output_convert, &job, &pic.f));
		guard_free(&dst);
	}
	picture_free(&pic);
}

int main(void)
{
	unsigned i;

	for (i = 0; i < sizeof(host_palette); i++)
		host_palette[i] = (uint8_t)rnd();
	test_edge_sizes();
	test_random_geometries();
	test_all_colours();
	if (failures != 0U) {
		printf("media_neon_test: %u of %u conversions differ\n", failures,
		       cases);
		return 1;
	}
	printf("media_neon_test: %u conversions identical\n", cases);
	bench();
	return 0;
}
