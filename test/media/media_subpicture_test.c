/*
 * Subpicture engine: SPU and INDEX8 units, colours, timelines and selection,
 * RLE decode and the two blend kernels.
 *
 * The reference below follows the header's description one pixel at a time:
 * an RLE encoder that builds units from index rasters, a full-frame blend that
 * looks at every target pixel and knows nothing of extents or row ranges, and
 * its own colour arithmetic. The filtered reference computes each target
 * pixel's weights directly from the boundary function with 64-bit division and
 * sums them in 64 bits. It shares the specification with
 * sdk_media_subpicture.c and nothing else. Units are parsed and decoded from
 * buffers that end at an unreadable page, so any read past the unit faults.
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

#include "sdk_media_subpicture.h"

static int checks;
static int failures;

#define CHECK(expr) do { \
	checks++; \
	if (!(expr)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

/* ---- helpers ----------------------------------------------------------- */

static uint32_t rng_state = 0x12345678U;

static uint32_t rnd(uint32_t n)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 17;
	rng_state ^= rng_state << 5;
	return rng_state % n;
}

/* A copy of `src` that ends exactly at an unreadable page. */
static uint8_t *guarded(const void *src, size_t n)
{
	size_t pages = (n + 4095U) / 4096U;
	uint8_t *base, *p;

	if (pages == 0)
		pages = 1;
	base = mmap(0, (pages + 1) * 4096U, PROT_READ | PROT_WRITE,
	            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED) {
		printf("mmap failed\n");
		exit(2);
	}
	mprotect(base + pages * 4096U, 4096U, PROT_NONE);
	p = base + pages * 4096U - n;
	if (src)
		memcpy(p, src, n);
	return p;
}

static int fdiv(int a, int b)
{
	int q = a / b;

	if ((a % b) != 0 && ((a < 0) != (b < 0)))
		q--;
	return q;
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* ---- reference colours and pixels -------------------------------------- */

struct rcol {
	int y, cb, cr;
};

static struct rcol ref_ycc(unsigned r, unsigned g, unsigned b)
{
	struct rcol c;
	int ri = (int)r, gi = (int)g, bi = (int)b;

	c.y = 16 + fdiv(66 * ri + 129 * gi + 25 * bi + 128, 256);
	c.cb = 128 + fdiv(-38 * ri - 74 * gi + 112 * bi + 128, 256);
	c.cr = 128 + fdiv(112 * ri - 94 * gi - 18 * bi + 128, 256);
	return c;
}

static unsigned ref_weight(unsigned a)
{
	return a ? a + 1U : 0U;
}

static unsigned ref_dvd_alpha(unsigned c)
{
	return c ? c * 16U + 15U : 0U;
}

static unsigned ref_mix(unsigned p, unsigned s, unsigned w)
{
	return (p * (256U - w) + s * w + 128U) >> 8;
}

/* One unit as the reference sees it: every pixel of the area. */
struct rspec {
	unsigned rw, rh;
	unsigned ax, ay, aw, ah;
	int index8;
	uint8_t *idx;          /* aw * ah values */
	struct rcol clut[16];
	unsigned colors, contrast;
	struct rcol pal[256];
	unsigned pal_a[256];
	int hl;
	unsigned hx0, hx1, hy0, hy1, colcon;
};

/* Colour and weight of raster pixel (rx, ry). */
static unsigned ref_pixel(const struct rspec *s, unsigned rx, unsigned ry,
	                      struct rcol *col)
{
	unsigned v, a, shift;

	if (rx < s->ax || rx >= s->ax + s->aw || ry < s->ay || ry >= s->ay + s->ah)
		return 0;
	v = s->idx[(ry - s->ay) * s->aw + (rx - s->ax)];
	if (s->index8) {
		*col = s->pal[v];
		return ref_weight(s->pal_a[v]);
	}
	shift = 4U * v;
	if (s->hl && rx >= s->hx0 && rx <= s->hx1 && ry >= s->hy0 && ry <= s->hy1) {
		*col = s->clut[(s->colcon >> (16 + shift)) & 15U];
		a = ref_dvd_alpha((s->colcon >> shift) & 15U);
	} else {
		*col = s->clut[(s->colors >> shift) & 15U];
		a = ref_dvd_alpha((s->contrast >> shift) & 15U);
	}
	return ref_weight(a);
}

static unsigned ref_srcx(unsigned tx, unsigned rw, unsigned tw)
{
	return ((2U * tx + 1U) * rw) / (2U * tw);
}

/* Blends into a YUY2 picture of tw x th, every pixel, chroma from the even
 * pixel of a pair. */
static void ref_blend_yuy2(const struct rspec *s, unsigned tw, unsigned th,
	                       uint8_t *pic)
{
	unsigned ty, tx;

	for (ty = 0; ty < th; ty++) {
		unsigned ry = ref_srcx(ty, s->rh, th);
		uint8_t *row = pic + (size_t)ty * tw * 2U;

		for (tx = 0; tx < tw; tx += 2) {
			struct rcol ce, co;
			unsigned we = ref_pixel(s, ref_srcx(tx, s->rw, tw), ry, &ce);
			unsigned wo = 0;
			uint8_t *p = row + tx * 2U;

			if (tx + 1U < tw)
				wo = ref_pixel(s, ref_srcx(tx + 1U, s->rw, tw), ry, &co);
			if (we) {
				p[0] = (uint8_t)ref_mix(p[0], (unsigned)ce.y, we);
				p[1] = (uint8_t)ref_mix(p[1], (unsigned)ce.cb, we);
				p[3] = (uint8_t)ref_mix(p[3], (unsigned)ce.cr, we);
			}
			if (wo)
				p[2] = (uint8_t)ref_mix(p[2], (unsigned)co.y, wo);
		}
	}
}

/* Blends into three planes of tw x th, each pixel on its own. */
static void ref_blend_planes(const struct rspec *s, unsigned tw, unsigned th,
	                         uint8_t *py, uint8_t *pcb, uint8_t *pcr)
{
	unsigned ty, tx;

	for (ty = 0; ty < th; ty++) {
		unsigned ry = ref_srcx(ty, s->rh, th);

		for (tx = 0; tx < tw; tx++) {
			struct rcol c;
			unsigned w = ref_pixel(s, ref_srcx(tx, s->rw, tw), ry, &c);
			size_t i = (size_t)ty * tw + tx;

			if (!w)
				continue;
			py[i] = (uint8_t)ref_mix(py[i], (unsigned)c.y, w);
			pcb[i] = (uint8_t)ref_mix(pcb[i], (unsigned)c.cb, w);
			pcr[i] = (uint8_t)ref_mix(pcr[i], (unsigned)c.cr, w);
		}
	}
}

/* ---- reference: filtered scaling --------------------------------------- */

/* On an axis of rs raster pixels shown at ts output pixels, raster boundary
 * b lies at G(b) = floor(256 * b * ts / rs) in 1/256 output pixels. Output
 * pixel t spans [256 t, 256 (t + 1)) and raster pixel i spans
 * [G(i), G(i + 1)); the weight of i for t is the length of their overlap. */
static uint64_t ref_boundary(unsigned b, unsigned rs, unsigned ts)
{
	return 256ULL * b * ts / rs;
}

struct ref_axis {
	unsigned *start; /* ts + 1 entries: output pixel t owns start[t] .. start[t + 1] - 1 */
	unsigned *idx;   /* raster pixel of an entry */
	unsigned *w;     /* its weight */
};

static unsigned long ref_axis_bad; /* output pixels whose weights do not add to 256 */
static unsigned long ref_over32;   /* numerators that do not fit 32 bits */

/* Lists, for every output pixel, each raster pixel with a non-zero overlap.
 * Every raster pixel is looked at for every output pixel. */
static void ref_axis_build(struct ref_axis *a, unsigned rs, unsigned ts)
{
	unsigned t, i, n = 0;

	a->start = malloc((ts + 1U) * sizeof(*a->start));
	a->idx = malloc((rs + ts + 1U) * sizeof(*a->idx));
	a->w = malloc((rs + ts + 1U) * sizeof(*a->w));
	for (t = 0; t < ts; t++) {
		unsigned sum = 0;
		uint64_t lo = 0;

		a->start[t] = n;
		for (i = 0; i < rs; i++) {
			uint64_t from = lo, to = ref_boundary(i + 1U, rs, ts);

			lo = to;
			if (from < 256ULL * t)
				from = 256ULL * t;
			if (to > 256ULL * (t + 1U))
				to = 256ULL * (t + 1U);
			if (to > from) {
				a->idx[n] = i;
				a->w[n] = (unsigned)(to - from);
				sum += a->w[n];
				n++;
			}
		}
		if (sum != 256U)
			ref_axis_bad++;
	}
	a->start[ts] = n;
}

static void ref_axis_free(struct ref_axis *a)
{
	free(a->start);
	free(a->idx);
	free(a->w);
}

/* A = sum of wx * wy * W over the footprint of output pixel (tx, ty), c[k] the
 * same sum with each raster pixel's channel k (Y, Cb, Cr) as a factor. */
static uint64_t ref_fsum(const struct rspec *s, const struct ref_axis *ax,
	                     const struct ref_axis *ay, unsigned tx, unsigned ty,
	                     uint64_t c[3])
{
	uint64_t a = 0;
	unsigned jx, jy;

	c[0] = c[1] = c[2] = 0;
	for (jy = ay->start[ty]; jy < ay->start[ty + 1U]; jy++) {
		for (jx = ax->start[tx]; jx < ax->start[tx + 1U]; jx++) {
			struct rcol col;
			unsigned w = ref_pixel(s, ax->idx[jx], ay->idx[jy], &col);
			uint64_t m;

			if (!w)
				continue;
			m = (uint64_t)ax->w[jx] * ay->w[jy] * w;
			a += m;
			c[0] += m * (unsigned)col.y;
			c[1] += m * (unsigned)col.cb;
			c[2] += m * (unsigned)col.cr;
		}
	}
	return a;
}

/* The picture value p blended with the averaged colour: (p * (2^24 - A) + C +
 * 2^23) >> 24, in 64 bits so that a result outside 32 bits is noticed. */
static unsigned ref_fmix(unsigned p, uint64_t a, uint64_t c)
{
	uint64_t n = (uint64_t)p * ((1ULL << 24) - a) + c + (1ULL << 23);

	if (n > 0xFFFFFFFFULL)
		ref_over32++;
	return (unsigned)(n >> 24);
}

/* Filtered blend into a YUY2 picture and three planes of tw x th, every
 * output pixel, written only where A > 0; the pair's chroma comes from the
 * even pixel. tw must be even. */
static void ref_blend_filtered(const struct rspec *s, unsigned tw, unsigned th,
	                           uint8_t *yuy2, uint8_t *py, uint8_t *pcb,
	                           uint8_t *pcr)
{
	struct ref_axis ax, ay;
	unsigned tx, ty;

	ref_axis_build(&ax, s->rw, tw);
	ref_axis_build(&ay, s->rh, th);
	for (ty = 0; ty < th; ty++) {
		for (tx = 0; tx < tw; tx++) {
			uint64_t c[3], a = ref_fsum(s, &ax, &ay, tx, ty, c);
			size_t i = (size_t)ty * tw + tx;
			uint8_t *p = yuy2 + ((size_t)ty * tw + (tx & ~1U)) * 2U;

			if (!a)
				continue;
			py[i] = (uint8_t)ref_fmix(py[i], a, c[0]);
			pcb[i] = (uint8_t)ref_fmix(pcb[i], a, c[1]);
			pcr[i] = (uint8_t)ref_fmix(pcr[i], a, c[2]);
			if (tx & 1U) {
				p[2] = (uint8_t)ref_fmix(p[2], a, c[0]);
			} else {
				p[0] = (uint8_t)ref_fmix(p[0], a, c[0]);
				p[1] = (uint8_t)ref_fmix(p[1], a, c[1]);
				p[3] = (uint8_t)ref_fmix(p[3], a, c[2]);
			}
		}
	}
	ref_axis_free(&ax);
	ref_axis_free(&ay);
}

/* ---- unit builder and RLE encoder -------------------------------------- */

struct spu {
	uint8_t d[70000];
	uint32_t n;
	uint32_t prev;
};

static void put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void spu_init(struct spu *s)
{
	memset(s->d, 0, sizeof(s->d));
	s->n = 4;
	s->prev = 0;
}

static uint32_t spu_data(struct spu *s, const uint8_t *bytes, unsigned n)
{
	uint32_t off = s->n;

	memcpy(s->d + off, bytes, n);
	s->n += n;
	return off;
}

/* Appends a control sequence with `cmds` and a CMD_END; the previous
 * sequence (or the header) points to it and it points to itself. */
static uint32_t spu_seq(struct spu *s, unsigned delay_units,
	                    const uint8_t *cmds, unsigned ncmd)
{
	uint32_t off = s->n;

	put16(s->d + (s->prev ? s->prev + 2U : 2U), off);
	put16(s->d + off, delay_units);
	put16(s->d + off + 2U, off);
	memcpy(s->d + off + 4U, cmds, ncmd);
	s->d[off + 4U + ncmd] = 0xFF;
	s->n = off + 5U + ncmd;
	s->prev = off;
	return off;
}

static uint32_t spu_finish(struct spu *s)
{
	put16(s->d, s->n);
	return s->n;
}

struct nibbles {
	uint8_t b[70000];
	uint32_t n; /* nibbles */
};

static void nib_put(struct nibbles *w, unsigned v, unsigned count)
{
	while (count--) {
		unsigned nib = (v >> (4U * count)) & 15U;

		if (w->n & 1U)
			w->b[w->n / 2U] |= (uint8_t)nib;
		else
			w->b[w->n / 2U] = (uint8_t)(nib << 4);
		w->n++;
	}
}

/* One row of indices; `eol` ends the last run with the to-end-of-line code. */
static void encode_row(struct nibbles *w, const uint8_t *row, unsigned aw,
	                   int eol)
{
	unsigned x = 0;

	while (x < aw) {
		unsigned c = row[x], n = 1;

		while (x + n < aw && row[x + n] == c)
			n++;
		x += n;
		if (x == aw && eol) {
			nib_put(w, c, 4);
			break;
		}
		while (n) {
			unsigned k = n > 255U ? 255U : n, v = (k << 2) | c;

			nib_put(w, v, k <= 3U ? 1U : k <= 15U ? 2U : k <= 63U ? 3U : 4U);
			n -= k;
		}
	}
	if (w->n & 1U)
		nib_put(w, 0, 1);
}

/* Encodes rows first, first + step, ... of an aw x ah raster into the unit. */
static uint32_t spu_field(struct spu *s, const uint8_t *idx, unsigned aw,
	                      unsigned ah, unsigned first, unsigned step)
{
	static struct nibbles w;
	unsigned r;

	w.n = 0;
	for (r = first; r < ah; r += step)
		encode_row(&w, idx + (size_t)r * aw, aw, (int)rnd(2));
	return spu_data(s, w.b, w.n / 2U);
}

static unsigned cmd_area(uint8_t *p, unsigned x1, unsigned x2, unsigned y1,
	                     unsigned y2)
{
	p[0] = 0x05;
	p[1] = (uint8_t)(x1 >> 4);
	p[2] = (uint8_t)(((x1 & 15U) << 4) | (x2 >> 8));
	p[3] = (uint8_t)x2;
	p[4] = (uint8_t)(y1 >> 4);
	p[5] = (uint8_t)(((y1 & 15U) << 4) | (y2 >> 8));
	p[6] = (uint8_t)y2;
	return 7;
}

static unsigned cmd_word(uint8_t *p, unsigned cmd, unsigned v)
{
	p[0] = (uint8_t)cmd;
	put16(p + 1, v);
	return 3;
}

static unsigned cmd_xa(uint8_t *p, unsigned top, unsigned bottom)
{
	p[0] = 0x06;
	put16(p + 1, top);
	put16(p + 3, bottom);
	return 5;
}

/* A unit from an index raster. mode 0: interlaced fields, 1: equal field
 * pointers (rows 2k and 2k + 1 of `idx` must match). stop_delay (units) adds a
 * second sequence with STP_DSP when non-zero. */
struct build {
	const uint8_t *idx;
	unsigned aw, ah, ax, ay;
	unsigned colors, contrast;
	int mode, forced;
	unsigned stop_delay;
};

static uint32_t build_spu(struct spu *s, const struct build *b)
{
	uint8_t cmds[32];
	unsigned n = 0, top, bottom;

	spu_init(s);
	if (b->mode == 1) {
		top = bottom = spu_field(s, b->idx, b->aw, b->ah, 0, 2);
	} else {
		top = spu_field(s, b->idx, b->aw, b->ah, 0, 2);
		bottom = spu_field(s, b->idx, b->aw, b->ah, 1, 2);
	}
	cmds[n++] = b->forced ? 0x00 : 0x01;
	n += cmd_word(cmds + n, 0x03, b->colors);
	n += cmd_word(cmds + n, 0x04, b->contrast);
	n += cmd_area(cmds + n, b->ax, b->ax + b->aw - 1U, b->ay,
	              b->ay + b->ah - 1U);
	n += cmd_xa(cmds + n, top, bottom);
	spu_seq(s, 0, cmds, n);
	if (b->stop_delay) {
		cmds[0] = 0x02;
		spu_seq(s, b->stop_delay, cmds, 1);
	}
	return spu_finish(s);
}

/* ---- units for the timing tests ---------------------------------------- */

static uint8_t flat_idx[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };

/* A 4x2 unit at (10, 10). */
static void timing_unit(struct SDKSubpicUnit *u, uint32_t serial,
	                    uint8_t kind, uint64_t start, unsigned stop_delay,
	                    int forced)
{
	struct spu s;
	struct build b = { flat_idx, 4, 2, 10, 10, 0x3210, 0xFFF0, 0, 0, 0 };
	uint32_t n;
	uint8_t *g;

	b.forced = forced;
	b.stop_delay = stop_delay;
	n = build_spu(&s, &b);
	g = guarded(s.d, n);
	CHECK(sdk_subpic_parse_dvd(g, n, 720, 480, u) == SDK_SUBPIC_OK);
	u->serial = serial;
	u->start_kind = kind;
	u->start = start;
}

static struct SDKSubpicSelection select_at(const struct SDKSubpicUnit *units,
	                                       unsigned n,
	                                       const struct SDKSubpicClutTimeline *c,
	                                       const struct SDKSubpicHighlightTimeline *h,
	                                       int known, uint64_t pts, int forced)
{
	struct SDKSubpicSelection sel;

	sdk_subpic_select(units, n, c, h, known, pts, forced, &sel);
	return sel;
}

/* ---- tests: words, colours --------------------------------------------- */

static void test_pts_words(void)
{
	uint8_t kind = 9;
	uint64_t pts = 7;

	CHECK(sdk_subpic_pts_from_words(1, 0x12345678U, &kind, &pts) == SDK_SUBPIC_OK);
	CHECK(kind == SDK_SUBPIC_START_TIMED && pts == 0x112345678ULL);
	CHECK(sdk_subpic_pts_from_words(0, 0xFFFFFFFFU, &kind, &pts) == SDK_SUBPIC_OK);
	CHECK(kind == SDK_SUBPIC_START_TIMED && pts == 0xFFFFFFFFULL);
	CHECK(sdk_subpic_pts_from_words(0xFFFFFFFFU, 0xFFFFFFFFU, &kind, &pts) == SDK_SUBPIC_OK);
	CHECK(kind == SDK_SUBPIC_START_NEXT);
	CHECK(sdk_subpic_pts_from_words(2, 0, &kind, &pts) == SDK_SUBPIC_BAD);
	CHECK(sdk_subpic_pts_from_words(0xFFFFFFFFU, 0, &kind, &pts) == SDK_SUBPIC_BAD);
}

static void test_colours(void)
{
	struct SDKSubpicColor clut[16], out[4];
	uint8_t be[SDK_SUBPIC_CLUT_BYTES];
	uint8_t pal[SDK_SUBPIC_INDEX8_PALETTE_BYTES];
	struct SDKSubpicColor pc[256];
	unsigned i;

	/* contrast to alpha */
	CHECK(sdk_subpic_contrast_alpha(0) == 0);
	CHECK(sdk_subpic_contrast_alpha(15) == 255);
	CHECK(ref_weight(sdk_subpic_contrast_alpha(7)) == 128U);
	for (i = 1; i < 16; i++)
		CHECK(ref_weight(sdk_subpic_contrast_alpha(i)) == (i + 1U) * 16U);

	/* grey ramp until a CLUT is set */
	sdk_subpic_grey_ramp(clut);
	for (i = 0; i < 16; i++) {
		CHECK(clut[i].y == 16U + i * 219U / 15U);
		CHECK(clut[i].cb == 128 && clut[i].cr == 128);
	}
	CHECK(clut[0].y == 16 && clut[15].y == 235);

	/* 0x00YYCrCb words, big endian */
	for (i = 0; i < 16; i++) {
		be[i * 4] = 0;
		be[i * 4 + 1] = (uint8_t)(20 + i);
		be[i * 4 + 2] = (uint8_t)(200 - i);
		be[i * 4 + 3] = (uint8_t)(90 + i * 3);
	}
	sdk_subpic_clut_from_bytes(be, clut);
	for (i = 0; i < 16; i++) {
		CHECK(clut[i].y == 20 + i);
		CHECK(clut[i].cr == 200 - i);
		CHECK(clut[i].cb == 90 + i * 3);
	}

	/* four-value tables: SET_COLOR / SET_CONTR and btn_coli nibble order */
	sdk_subpic_resolve_colors(clut, 0x3210, 0x07FF, out);
	CHECK(out[0].y == clut[0].y && out[0].a == 255);
	CHECK(out[1].y == clut[1].y && ref_weight(out[1].a) == 256U);
	CHECK(out[2].y == clut[2].y && ref_weight(out[2].a) == 128U);
	CHECK(out[3].y == clut[3].y && out[3].a == 0);
	sdk_subpic_resolve_colcon(clut, 0xDCBA0F70U, out);
	CHECK(out[0].y == clut[10].y && out[0].a == 0);
	CHECK(out[1].y == clut[11].y && ref_weight(out[1].a) == 128U);
	CHECK(out[2].y == clut[12].y && out[2].a == 255);
	CHECK(out[3].y == clut[13].y && out[3].a == 0);
	sdk_subpic_resolve_colcon(clut, 0x01234321U, out);
	CHECK(out[0].y == clut[3].y && out[3].y == clut[0].y);
	CHECK(ref_weight(out[0].a) == 32U && ref_weight(out[3].a) == 80U);

	/* ARGB to YCbCr against the reference, corners and random */
	{
		uint32_t corners[] = { 0xFF000000U, 0xFFFFFFFFU, 0xFFFF0000U,
		                       0xFF00FF00U, 0xFF0000FFU, 0x80808080U,
		                       0x00FFFF00U, 0xFF00FFFFU, 0xFFFF00FFU };

		for (i = 0; i < sizeof(corners) / sizeof(corners[0]) + 2000U; i++) {
			uint32_t argb = i < sizeof(corners) / sizeof(corners[0]) ?
			                corners[i] : (rnd(65536) << 16) | rnd(65536);
			struct SDKSubpicColor c = sdk_subpic_argb_to_ycc(argb);
			struct rcol r = ref_ycc((argb >> 16) & 255U, (argb >> 8) & 255U,
			                        argb & 255U);

			CHECK(c.y == r.y && c.cb == r.cb && c.cr == r.cr);
			CHECK(c.a == (argb >> 24));
		}
	}
	CHECK(sdk_subpic_argb_to_ycc(0xFF000000U).y == 16);
	CHECK(sdk_subpic_argb_to_ycc(0xFFFFFFFFU).y == 235);
	CHECK(sdk_subpic_argb_to_ycc(0xFFFFFFFFU).cb == 128);

	/* palette of 256 words */
	for (i = 0; i < 256; i++) {
		pal[i * 4] = (uint8_t)i;
		pal[i * 4 + 1] = (uint8_t)(i * 3);
		pal[i * 4 + 2] = (uint8_t)(255 - i);
		pal[i * 4 + 3] = (uint8_t)(i * 7);
	}
	sdk_subpic_index8_palette(pal, pc);
	for (i = 0; i < 256; i++) {
		struct rcol r = ref_ycc((i * 3U) & 255U, 255U - i, (i * 7U) & 255U);

		CHECK(pc[i].a == i && pc[i].y == r.y && pc[i].cb == r.cb &&
		      pc[i].cr == r.cr);
	}
}

/* ---- tests: parsing ---------------------------------------------------- */

static void test_parse_units(void)
{
	struct spu s;
	struct SDKSubpicUnit u;
	struct build b = { flat_idx, 4, 2, 10, 20, 0x3210, 0xFF70, 0, 0, 200 };
	uint32_t n = build_spu(&s, &b);
	uint8_t *g = guarded(s.d, n);

	/* one sequence with every display command, then STP_DSP after 200 units */
	CHECK(sdk_subpic_parse_dvd(g, n, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK(u.format == SDK_SUBPIC_FORMAT_DVD_SPU);
	CHECK(u.length == n && u.n_states == 2);
	CHECK(u.states[0].delay == 0 && u.states[0].shown == 1);
	CHECK(u.states[0].x == 10 && u.states[0].y == 20);
	CHECK(u.states[0].w == 4 && u.states[0].h == 2);
	CHECK(u.states[0].colors == 0x3210 && u.states[0].contrast == 0xFF70);
	CHECK(u.states[0].top >= 4 && u.states[0].top < n);
	CHECK(u.states[0].bottom >= 4 && u.states[0].bottom < n);
	CHECK(u.states[1].delay == 204800U && u.states[1].shown == 0);
	CHECK(u.states[1].w == 4 && u.states[1].colors == 0x3210);
	CHECK(!(u.flags & SDK_SUBPIC_UNIT_FORCED));
	CHECK(!(u.flags & SDK_SUBPIC_UNIT_COLCON));

	/* FSTA_DSP marks the unit forced */
	b.forced = 1;
	b.stop_delay = 0;
	n = build_spu(&s, &b);
	g = guarded(s.d, n);
	CHECK(sdk_subpic_parse_dvd(g, n, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK((u.flags & SDK_SUBPIC_UNIT_FORCED) && u.n_states == 1);

	/* CHG_COLCON is skipped and flagged; the commands after it apply */
	{
		uint8_t cmds[40];
		unsigned k = 0, top, bottom;
		static const uint8_t colcon[8] = { 0, 8, 1, 2, 3, 4, 5, 6 };

		spu_init(&s);
		top = spu_field(&s, flat_idx, 4, 2, 0, 2);
		bottom = spu_field(&s, flat_idx, 4, 2, 1, 2);
		cmds[k++] = 0x01;
		cmds[k++] = 0x07;
		memcpy(cmds + k, colcon, sizeof(colcon));
		k += sizeof(colcon);
		k += cmd_area(cmds + k, 5, 8, 6, 7);
		k += cmd_xa(cmds + k, top, bottom);
		spu_seq(&s, 0, cmds, k);
		n = spu_finish(&s);
		g = guarded(s.d, n);
		CHECK(sdk_subpic_parse_dvd(g, n, 720, 480, &u) == SDK_SUBPIC_OK);
		CHECK(u.flags & SDK_SUBPIC_UNIT_COLCON);
		CHECK(u.states[0].x == 5 && u.states[0].w == 4 && u.states[0].y == 6);
		CHECK(u.states[0].shown == 1);
	}

	/* a size word below the data length is honoured (trailing bytes ignored) */
	b.forced = 0;
	n = build_spu(&s, &b);
	g = guarded(s.d, n + 9U);
	CHECK(sdk_subpic_parse_dvd(g, n + 9U, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK(u.length == n);

	/* INDEX8 */
	CHECK(sdk_subpic_describe_index8((5U << 16) | 6U, (10U << 16) | 4U,
	                                 40U + 1024U, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK(u.format == SDK_SUBPIC_FORMAT_INDEX8 && u.n_states == 1);
	CHECK(u.length == 40U + 1024U && u.states[0].shown == 1);
	CHECK(u.states[0].x == 5 && u.states[0].y == 6);
	CHECK(u.states[0].w == 10 && u.states[0].h == 4);
	CHECK(sdk_subpic_describe_index8(0, (10U << 16) | 4U, 40U + 1023U, 720,
	                                 480, &u) == SDK_SUBPIC_BAD);
	CHECK(sdk_subpic_describe_index8(0, (10U << 16) | 4U, 40U + 1025U, 720,
	                                 480, &u) == SDK_SUBPIC_BAD);
	CHECK(sdk_subpic_describe_index8(0, (0U << 16) | 4U, 1024U, 720, 480,
	                                 &u) == SDK_SUBPIC_BAD);
	CHECK(sdk_subpic_describe_index8((715U << 16), (10U << 16) | 1U,
	                                 10U + 1024U, 720, 480, &u) == SDK_SUBPIC_BAD);
	CHECK(sdk_subpic_describe_index8(479U, (10U << 16) | 2U, 20U + 1024U, 720,
	                                 480, &u) == SDK_SUBPIC_BAD);
}

static int parse_copy(const uint8_t *d, uint32_t len, uint32_t rw, uint32_t rh)
{
	struct SDKSubpicUnit u;
	uint8_t *g = guarded(d, len);

	return sdk_subpic_parse_dvd(g, len, rw, rh, &u);
}

static void test_parse_malformed(void)
{
	struct spu s, t;
	struct build b = { flat_idx, 4, 2, 10, 20, 0x3210, 0xFFF0, 0, 0, 200 };
	uint32_t n = build_spu(&s, &b), seq0, seq1, i;
	uint8_t cmds[16];
	unsigned k;

	CHECK(parse_copy(s.d, n, 720, 480) == SDK_SUBPIC_OK);
	/* the two sequences sit at the end: seq1 is 5 bytes + STP, seq0 before */
	seq1 = n - 6U;
	seq0 = (unsigned)(s.d[2] << 8 | s.d[3]);
	CHECK(seq0 < seq1);

	/* size word larger than the data */
	t = s;
	put16(t.d, n + 1U);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	/* size word too small to hold a header */
	t = s;
	put16(t.d, 5);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	/* control-sequence table past the end, and inside the header */
	t = s;
	put16(t.d + 2, n - 3U);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	put16(t.d + 2, n + 100U);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	put16(t.d + 2, 2);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	/* next offset loops back, and next offset past the end */
	t = s;
	put16(t.d + seq1 + 2U, seq0);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	t = s;
	put16(t.d + seq1 + 2U, n + 4U);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	t = s;
	put16(t.d + seq0 + 2U, seq0);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_OK); /* stops early */
	/* area wider than the raster, and taller */
	CHECK(parse_copy(s.d, n, 13, 480) == SDK_SUBPIC_BAD);
	CHECK(parse_copy(s.d, n, 720, 21) == SDK_SUBPIC_BAD);
	CHECK(parse_copy(s.d, n, 0, 480) == SDK_SUBPIC_BAD);
	{
		struct build big = { flat_idx, 4, 2, 10, 20, 0x3210, 0xFFF0, 0, 0, 0 };
		static uint8_t wide[721];
		struct spu w;

		memset(wide, 1, sizeof(wide));
		big.idx = wide;
		big.aw = 721;
		big.ah = 1;
		big.ax = 0;
		n = build_spu(&w, &big);
		CHECK(parse_copy(w.d, n, 1000, 1000) == SDK_SUBPIC_BAD);
		n = build_spu(&s, &b);
	}
	/* field offsets: past the unit, and inside the header */
	{
		uint32_t xa = seq0 + 4U + 1U + 3U + 3U + 7U; /* 0x06 command */

		CHECK(s.d[xa] == 0x06);
		t = s;
		put16(t.d + xa + 1U, n);
		CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
		t = s;
		put16(t.d + xa + 3U, n + 50U);
		CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
		t = s;
		put16(t.d + xa + 1U, 3);
		CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	}
	/* a command that runs off the end of the unit, an unknown command, a
	 * missing CMD_END and a CHG_COLCON larger than the unit */
	t = s;
	t.d[seq1 + 4U] = 0x7E;
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	t = s;
	t.d[n - 1U] = 0x02; /* last sequence loses CMD_END */
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	spu_init(&t);
	k = 0;
	cmds[k++] = 0x01;
	cmds[k++] = 0x07;
	put16(cmds + k, 400);
	k += 2;
	spu_seq(&t, 0, cmds, k);
	n = spu_finish(&t);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	k = 0;
	spu_init(&t);
	cmds[k++] = 0x05; /* SET_DAREA with 2 of 6 bytes before the unit ends */
	cmds[k++] = 0;
	cmds[k++] = 0;
	spu_seq(&t, 0, cmds, k);
	n = spu_finish(&t);
	t.d[n - 1U] = 0; /* no CMD_END, and the area runs on past the end */
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	/* more sequences than the module keeps */
	spu_init(&t);
	for (i = 0; i <= SDK_SUBPIC_MAX_STATES; i++) {
		cmds[0] = 0x02;
		spu_seq(&t, i, cmds, 1);
	}
	n = spu_finish(&t);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);
	spu_init(&t);
	for (i = 0; i < SDK_SUBPIC_MAX_STATES; i++) {
		cmds[0] = 0x02;
		spu_seq(&t, i, cmds, 1);
	}
	n = spu_finish(&t);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_OK);
	/* a shown state without area or field offsets */
	spu_init(&t);
	cmds[0] = 0x01;
	spu_seq(&t, 0, cmds, 1);
	n = spu_finish(&t);
	CHECK(parse_copy(t.d, n, 720, 480) == SDK_SUBPIC_BAD);

	/* every truncation of a valid unit, with the size word cut to match,
	 * parses or fails without reading past the end */
	n = build_spu(&s, &b);
	for (i = 0; i <= n; i++) {
		t = s;
		if (i >= 2)
			put16(t.d, i);
		(void)parse_copy(t.d, i, 720, 480);
	}
	/* random byte damage to a valid unit */
	for (i = 0; i < 2000; i++) {
		t = s;
		t.d[rnd(n)] = (uint8_t)rnd(256);
		t.d[rnd(n)] = (uint8_t)rnd(256);
		(void)parse_copy(t.d, n, 720, 480);
	}
	CHECK(parse_copy(s.d, 0, 720, 480) == SDK_SUBPIC_BAD);
	CHECK(parse_copy(s.d, 5, 720, 480) == SDK_SUBPIC_BAD);
}

/* ---- tests: selection and timelines ------------------------------------ */

static void test_select_timing(void)
{
	struct SDKSubpicUnit u[SDK_SUBPIC_MAX_UNITS];
	struct SDKSubpicClutTimeline clut;
	struct SDKSubpicHighlightTimeline hl;
	struct SDKSubpicSelection sel;
	struct SDKSubpicColor ramp[16];

	memset(&clut, 0, sizeof(clut));
	memset(&hl, 0, sizeof(hl));
	sdk_subpic_grey_ramp(ramp);

	/* a unit starting at PTS 1000 whose second sequence is STP_DSP after 176
	 * delay units: pictures at 900, 1000 and 1000 + 180224 select nothing, the
	 * unit, nothing */
	timing_unit(&u[0], 1, SDK_SUBPIC_START_TIMED, 1000, 176, 0);
	CHECK(u[0].states[1].delay == 180224U);
	sel = select_at(u, 1, &clut, &hl, 1, 900, 0);
	CHECK(!sel.has_unit);
	sel = select_at(u, 1, &clut, &hl, 1, 1000, 0);
	CHECK(sel.has_unit && sel.unit == 0 && sel.state == 0);
	CHECK(sel.unit_serial == 1 && sel.unit_start == 1000 && sel.unit_start_known);
	sel = select_at(u, 1, &clut, &hl, 1, 1000 + 180223U, 0);
	CHECK(sel.has_unit);
	sel = select_at(u, 1, &clut, &hl, 1, 1000 + 180224U, 0);
	CHECK(!sel.has_unit);
	/* the grey ramp applies until a CLUT is set */
	sel = select_at(u, 1, &clut, &hl, 1, 1000, 0);
	CHECK(sel.clut && memcmp(sel.clut, ramp, sizeof(ramp)) == 0);
	CHECK(sel.clut_src == SDK_SUBPIC_SRC_NONE && !sel.has_highlight);

	/* 33-bit wrap */
	timing_unit(&u[0], 1, SDK_SUBPIC_START_TIMED, 0x1FFFFFF00ULL, 0, 0);
	sel = select_at(u, 1, &clut, &hl, 1, 0x100, 0);
	CHECK(sel.has_unit);
	sel = select_at(u, 1, &clut, &hl, 1, 0x1FFFFFEFFULL, 0);
	CHECK(!sel.has_unit);
	sel = select_at(u, 1, &clut, &hl, 1, 0x1FFFFFF00ULL, 0);
	CHECK(sel.has_unit);

	/* raw clock unknown: a timed unit is not selected, an all-ones unit shows
	 * its first display state */
	timing_unit(&u[0], 1, SDK_SUBPIC_START_TIMED, 0, 0, 0);
	sel = select_at(u, 1, &clut, &hl, 0, 12345, 0);
	CHECK(!sel.has_unit);
	timing_unit(&u[0], 2, SDK_SUBPIC_START_NEXT, 0, 3, 0);
	sel = select_at(u, 1, &clut, &hl, 0, 99999, 0);
	CHECK(sel.has_unit && sel.state == 0 && !sel.unit_start_known);
	CHECK(sel.n_latch_units == 1 && sel.latch_units[0] == 2);
	sdk_subpic_update(u, 1, &clut, &hl, &sel);
	CHECK(u[0].start_kind == SDK_SUBPIC_START_UNKNOWN);
	sel = select_at(u, 1, &clut, &hl, 1, 777777, 0);
	CHECK(sel.has_unit && sel.state == 0);
	sel = select_at(u, 1, &clut, &hl, 0, 0, 0);
	CHECK(sel.has_unit && sel.state == 0 && sel.n_latch_units == 0);
}

static void test_select_latch(void)
{
	struct SDKSubpicUnit u[SDK_SUBPIC_MAX_UNITS];
	struct SDKSubpicClutTimeline clut;
	struct SDKSubpicHighlightTimeline hl;
	struct SDKSubpicSelection sel;

	memset(&clut, 0, sizeof(clut));
	memset(&hl, 0, sizeof(hl));

	/* an all-ones unit latched at PTS 5000 stops at 5000 plus its STP delay */
	timing_unit(&u[0], 1, SDK_SUBPIC_START_NEXT, 0, 3, 0);
	sel = select_at(u, 1, &clut, &hl, 1, 5000, 0);
	CHECK(sel.has_unit && sel.n_latch_units == 1 && sel.latch_units[0] == 1);
	CHECK(sel.unit_start == 5000 && sel.unit_start_known);
	CHECK(u[0].start_kind == SDK_SUBPIC_START_NEXT); /* select changes nothing */
	sdk_subpic_update(u, 1, &clut, &hl, &sel);
	CHECK(u[0].start_kind == SDK_SUBPIC_START_TIMED && u[0].start == 5000);
	sel = select_at(u, 1, &clut, &hl, 1, 5000 + 3071U, 0);
	CHECK(sel.has_unit && sel.n_latch_units == 0);
	sel = select_at(u, 1, &clut, &hl, 1, 5000 + 3072U, 0);
	CHECK(!sel.has_unit);

	/* it does not touch units already queued: a later timed unit stays
	 * selectable and unmarked; the all-ones unit wins at its latch picture */
	timing_unit(&u[0], 1, SDK_SUBPIC_START_TIMED, 9000, 0, 0);
	timing_unit(&u[1], 2, SDK_SUBPIC_START_NEXT, 0, 0, 0);
	sel = select_at(u, 2, &clut, &hl, 1, 5000, 0);
	CHECK(sel.has_unit && sel.unit_serial == 2);
	sdk_subpic_update(u, 2, &clut, &hl, &sel);
	CHECK(u[0].start_kind == SDK_SUBPIC_START_TIMED && u[0].start == 9000);
	CHECK(!(u[0].flags & SDK_SUBPIC_UNIT_SUPERSEDED));
	sel = select_at(u, 2, &clut, &hl, 1, 9000, 0);
	CHECK(sel.has_unit && sel.unit_serial == 1);
	sdk_subpic_update(u, 2, &clut, &hl, &sel);
	CHECK(u[1].flags & SDK_SUBPIC_UNIT_SUPERSEDED);

	/* equal starts: the later arrival wins */
	timing_unit(&u[0], 1, SDK_SUBPIC_START_TIMED, 100, 0, 0);
	timing_unit(&u[1], 2, SDK_SUBPIC_START_TIMED, 100, 0, 0);
	sel = select_at(u, 2, &clut, &hl, 1, 100, 0);
	CHECK(sel.has_unit && sel.unit_serial == 2);
	/* the latest start wins even when it arrived first */
	timing_unit(&u[0], 5, SDK_SUBPIC_START_TIMED, 200, 0, 0);
	timing_unit(&u[1], 6, SDK_SUBPIC_START_TIMED, 100, 0, 0);
	sel = select_at(u, 2, &clut, &hl, 1, 300, 0);
	CHECK(sel.has_unit && sel.unit_serial == 5);
	/* the order of starts follows the 33-bit wrap: a start just after the
	 * wrap is later than one just before it, whatever the arrival order */
	timing_unit(&u[0], 7, SDK_SUBPIC_START_TIMED, 0x100, 0, 0);
	timing_unit(&u[1], 3, SDK_SUBPIC_START_TIMED, 0x1FFFFFF00ULL, 0, 0);
	sel = select_at(u, 2, &clut, &hl, 1, 0x200, 0);
	CHECK(sel.has_unit && sel.unit_serial == 7);
}

static void test_select_forced(void)
{
	struct SDKSubpicUnit u[2];
	struct SDKSubpicClutTimeline clut;
	struct SDKSubpicHighlightTimeline hl;
	struct SDKSubpicSelection sel;

	memset(&clut, 0, sizeof(clut));
	memset(&hl, 0, sizeof(hl));

	timing_unit(&u[0], 1, SDK_SUBPIC_START_TIMED, 100, 0, 0);
	sel = select_at(u, 1, &clut, &hl, 1, 200, 1);
	CHECK(!sel.has_unit);
	sel = select_at(u, 1, &clut, &hl, 1, 200, 0);
	CHECK(sel.has_unit);
	timing_unit(&u[0], 1, SDK_SUBPIC_START_TIMED, 100, 0, 1);
	sel = select_at(u, 1, &clut, &hl, 1, 200, 1);
	CHECK(sel.has_unit);
	/* toggling affects units already queued: both kinds in one list, the
	 * forced one is older, the unforced one starts later */
	timing_unit(&u[0], 1, SDK_SUBPIC_START_TIMED, 100, 0, 1);
	timing_unit(&u[1], 2, SDK_SUBPIC_START_TIMED, 150, 0, 0);
	sel = select_at(u, 2, &clut, &hl, 1, 200, 1);
	CHECK(sel.has_unit && sel.unit_serial == 1);
	sel = select_at(u, 2, &clut, &hl, 1, 200, 0);
	CHECK(sel.has_unit && sel.unit_serial == 2);
	/* INDEX8 is not filtered */
	CHECK(sdk_subpic_describe_index8(0, (4U << 16) | 4U, 16U + 1024U, 720,
	                                 480, &u[1]) == SDK_SUBPIC_OK);
	u[1].serial = 3;
	u[1].start_kind = SDK_SUBPIC_START_TIMED;
	u[1].start = 120;
	sel = select_at(&u[1], 1, &clut, &hl, 1, 200, 1);
	CHECK(sel.has_unit && sel.unit_serial == 3);
}

static void test_supersede(void)
{
	struct SDKSubpicUnit u[2];
	struct SDKSubpicClutTimeline clut;
	struct SDKSubpicHighlightTimeline hl;
	struct SDKSubpicSelection sel;

	memset(&clut, 0, sizeof(clut));
	memset(&hl, 0, sizeof(hl));

	/* A has no STP_DSP, B starts later and stops: after B stops A does not
	 * reappear */
	timing_unit(&u[0], 1, SDK_SUBPIC_START_TIMED, 1000, 0, 0);
	timing_unit(&u[1], 2, SDK_SUBPIC_START_TIMED, 2000, 1, 0);
	sel = select_at(u, 2, &clut, &hl, 1, 1500, 0);
	CHECK(sel.has_unit && sel.unit_serial == 1);
	sdk_subpic_update(u, 2, &clut, &hl, &sel);
	CHECK(!(u[0].flags & SDK_SUBPIC_UNIT_SUPERSEDED));
	sel = select_at(u, 2, &clut, &hl, 1, 2500, 0);
	CHECK(sel.has_unit && sel.unit_serial == 2);
	sdk_subpic_update(u, 2, &clut, &hl, &sel);
	CHECK(u[0].flags & SDK_SUBPIC_UNIT_SUPERSEDED);
	sel = select_at(u, 2, &clut, &hl, 1, 2000 + 1024U, 0);
	CHECK(!sel.has_unit);
	sdk_subpic_update(u, 2, &clut, &hl, &sel);
	sel = select_at(u, 2, &clut, &hl, 1, 9000, 0);
	CHECK(!sel.has_unit);
	/* a picture before A's start, then one at A's start, shows A again */
	sel = select_at(u, 2, &clut, &hl, 1, 500, 0);
	CHECK(!sel.has_unit);
	sdk_subpic_update(u, 2, &clut, &hl, &sel);
	CHECK(!(u[0].flags & SDK_SUBPIC_UNIT_SUPERSEDED));
	sel = select_at(u, 2, &clut, &hl, 1, 1000, 0);
	CHECK(sel.has_unit && sel.unit_serial == 1);

	/* reclaim candidates: superseded or stopped, oldest first */
	CHECK(sdk_subpic_unit_victim(u, 2, 1, 1500) == -1);
	CHECK(sdk_subpic_unit_victim(u, 2, 1, 2000 + 1024U) == 1);
	u[0].flags |= SDK_SUBPIC_UNIT_SUPERSEDED;
	CHECK(sdk_subpic_unit_victim(u, 2, 1, 1500) == 0);
	CHECK(sdk_subpic_unit_victim(u, 2, 1, 2000 + 1024U) == 0);
	CHECK(sdk_subpic_unit_victim(u, 2, 0, 0) == 0);
}

static void test_clut_timeline(void)
{
	struct SDKSubpicClutTimeline t;
	struct SDKSubpicUnit u[1];
	struct SDKSubpicHighlightTimeline hl;
	struct SDKSubpicColor a[16], b[16], c[16], ramp[16];
	struct SDKSubpicSelection sel;
	unsigned i;

	memset(&t, 0, sizeof(t));
	memset(&hl, 0, sizeof(hl));
	sdk_subpic_grey_ramp(ramp);
	for (i = 0; i < 16; i++) {
		a[i].y = (uint8_t)(30 + i);
		b[i].y = (uint8_t)(60 + i);
		c[i].y = (uint8_t)(90 + i);
		a[i].cb = b[i].cb = c[i].cb = 100;
		a[i].cr = b[i].cr = c[i].cr = 150;
		a[i].a = b[i].a = c[i].a = 255;
	}

	/* a CLUT with a start leaves earlier pictures on the previous one */
	CHECK(sdk_subpic_clut_add(&t, a, SDK_SUBPIC_START_TIMED, 100) == SDK_SUBPIC_OK);
	sel = select_at(u, 0, &t, &hl, 1, 50, 0);
	CHECK(memcmp(sel.clut, ramp, sizeof(ramp)) == 0);
	sel = select_at(u, 0, &t, &hl, 1, 150, 0);
	CHECK(sel.clut_src == SDK_SUBPIC_SRC_PENDING && sel.clut[0].y == 30);
	sdk_subpic_update(u, 0, &t, &hl, &sel);
	CHECK(t.active.used && !t.pending[0].used);
	CHECK(sdk_subpic_clut_add(&t, b, SDK_SUBPIC_START_TIMED, 1000) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_clut_add(&t, c, SDK_SUBPIC_START_TIMED, 2000) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_clut_add(&t, c, SDK_SUBPIC_START_TIMED, 3000) == SDK_SUBPIC_FULL);
	sel = select_at(u, 0, &t, &hl, 1, 500, 0);
	CHECK(sel.clut_src == SDK_SUBPIC_SRC_ACTIVE && sel.clut[0].y == 30);
	sel = select_at(u, 0, &t, &hl, 1, 1500, 0);
	CHECK(sel.clut_src == SDK_SUBPIC_SRC_PENDING && sel.clut[0].y == 60);
	sel = select_at(u, 0, &t, &hl, 1, 2500, 0); /* both started: latest wins */
	CHECK(sel.clut[0].y == 90);
	sdk_subpic_update(u, 0, &t, &hl, &sel);
	CHECK(t.active.colors[0].y == 90 && !t.pending[0].used && !t.pending[1].used);
	/* unknown clock: timed pending is not applied; active stays */
	CHECK(sdk_subpic_clut_add(&t, b, SDK_SUBPIC_START_TIMED, 9000) == SDK_SUBPIC_OK);
	sel = select_at(u, 0, &t, &hl, 0, 0, 0);
	CHECK(sel.clut[0].y == 90);

	/* an all-ones CLUT drops pending entries and applies at the next picture */
	CHECK(sdk_subpic_clut_add(&t, a, SDK_SUBPIC_START_NEXT, 0) == SDK_SUBPIC_OK);
	CHECK(!t.pending[1].used);
	sel = select_at(u, 0, &t, &hl, 1, 10, 0);
	CHECK(sel.clut[0].y == 30 && sel.n_latch_clut == 1);
	sdk_subpic_update(u, 0, &t, &hl, &sel);
	CHECK(t.active.colors[0].y == 30 && t.active.start == 10 &&
	      t.active.start_kind == SDK_SUBPIC_START_TIMED);
	/* CLEAR keeps the active one */
	CHECK(sdk_subpic_clut_add(&t, b, SDK_SUBPIC_START_TIMED, 5000) == SDK_SUBPIC_OK);
	sdk_subpic_clut_drop_pending(&t);
	CHECK(t.active.used && !t.pending[0].used && !t.pending[1].used);
	/* a latched all-ones CLUT with no clock cannot lose to nothing but loses to
	 * a started timed one */
	CHECK(sdk_subpic_clut_add(&t, b, SDK_SUBPIC_START_NEXT, 0) == SDK_SUBPIC_OK);
	sel = select_at(u, 0, &t, &hl, 0, 0, 0);
	sdk_subpic_update(u, 0, &t, &hl, &sel);
	CHECK(t.active.start_kind == SDK_SUBPIC_START_UNKNOWN && t.active.colors[0].y == 60);
	CHECK(sdk_subpic_clut_add(&t, c, SDK_SUBPIC_START_TIMED, 100) == SDK_SUBPIC_OK);
	sel = select_at(u, 0, &t, &hl, 1, 200, 0);
	CHECK(sel.clut[0].y == 90);
}

static struct SDKSubpicHighlight hl_rect(unsigned x0, unsigned x1, unsigned y0,
	                                     unsigned y1, uint32_t colcon)
{
	struct SDKSubpicHighlight h;

	h.x0 = (uint16_t)x0;
	h.x1 = (uint16_t)x1;
	h.y0 = (uint16_t)y0;
	h.y1 = (uint16_t)y1;
	h.colcon = colcon;
	return h;
}

static void test_highlight_timeline(void)
{
	struct SDKSubpicHighlightTimeline t;
	struct SDKSubpicClutTimeline clut;
	struct SDKSubpicUnit u[1];
	struct SDKSubpicSelection sel;
	struct SDKSubpicHighlight h1 = hl_rect(1, 2, 3, 4, 0x11),
	                          h2 = hl_rect(5, 6, 7, 8, 0x22),
	                          h3 = hl_rect(9, 9, 9, 9, 0x33),
	                          bad = hl_rect(5, 4, 1, 1, 0);

	memset(&t, 0, sizeof(t));
	memset(&clut, 0, sizeof(clut));

	CHECK(sdk_subpic_highlight_add(&t, &bad, SDK_SUBPIC_START_TIMED, 1,
	                               SDK_SUBPIC_END_NEVER, 0) == SDK_SUBPIC_BAD);
	bad = hl_rect(1, 1, 8, 7, 0);
	CHECK(sdk_subpic_highlight_add(&t, &bad, SDK_SUBPIC_START_TIMED, 1,
	                               SDK_SUBPIC_END_NEVER, 0) == SDK_SUBPIC_BAD);

	/* two queued highlights with future starts: a picture between the starts
	 * selects the first */
	CHECK(sdk_subpic_highlight_add(&t, &h1, SDK_SUBPIC_START_TIMED, 1000,
	                               SDK_SUBPIC_END_NEVER, 0) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_highlight_add(&t, &h2, SDK_SUBPIC_START_TIMED, 2000,
	                               SDK_SUBPIC_END_NEVER, 0) == SDK_SUBPIC_OK);
	sel = select_at(u, 0, &clut, &t, 1, 500, 0);
	CHECK(!sel.has_highlight);
	sel = select_at(u, 0, &clut, &t, 1, 1500, 0);
	CHECK(sel.has_highlight && sel.highlight.colcon == 0x11);
	CHECK(sel.highlight.x0 == 1 && sel.highlight.y1 == 4);
	sdk_subpic_update(u, 0, &clut, &t, &sel);
	CHECK(t.active.used && t.active.h.colcon == 0x11);
	sel = select_at(u, 0, &clut, &t, 1, 2500, 0);
	CHECK(sel.has_highlight && sel.highlight.colcon == 0x22);
	/* an all-ones highlight drops both pending ones */
	CHECK(sdk_subpic_highlight_add(&t, &h3, SDK_SUBPIC_START_NEXT, 0,
	                               SDK_SUBPIC_END_NEVER, 0) == SDK_SUBPIC_OK);
	{
		unsigned used = 0, i;

		for (i = 0; i < SDK_SUBPIC_HIGHLIGHT_PENDING; i++)
			used += t.pending[i].used;
		CHECK(used == 1);
	}
	sel = select_at(u, 0, &clut, &t, 1, 2500, 0);
	CHECK(sel.has_highlight && sel.highlight.colcon == 0x33);
	CHECK(sel.n_latch_highlight == 1);
	sdk_subpic_update(u, 0, &clut, &t, &sel);
	CHECK(t.active.h.colcon == 0x33 && t.active.start == 2500);
	sel = select_at(u, 0, &clut, &t, 1, 100000, 0);
	CHECK(sel.has_highlight && sel.highlight.colcon == 0x33 && sel.n_latch_highlight == 0);

	/* the end time: not shown at its end PTS */
	sdk_subpic_highlight_clear(&t);
	CHECK(!t.active.used);
	CHECK(sdk_subpic_highlight_add(&t, &h1, SDK_SUBPIC_START_TIMED, 100,
	                               SDK_SUBPIC_END_TIMED, 3000) == SDK_SUBPIC_OK);
	sel = select_at(u, 0, &clut, &t, 1, 2999, 0);
	CHECK(sel.has_highlight);
	sel = select_at(u, 0, &clut, &t, 1, 3000, 0);
	CHECK(!sel.has_highlight);
	sel = select_at(u, 0, &clut, &t, 0, 0, 0);
	CHECK(!sel.has_highlight);

	/* a full pending list refuses a timed start and changes nothing */
	sdk_subpic_highlight_clear(&t);
	{
		unsigned i;

		for (i = 0; i < SDK_SUBPIC_HIGHLIGHT_PENDING; i++)
			CHECK(sdk_subpic_highlight_add(&t, &h1, SDK_SUBPIC_START_TIMED,
			                               1000 + i, SDK_SUBPIC_END_NEVER, 0) ==
			      SDK_SUBPIC_OK);
		CHECK(sdk_subpic_highlight_add(&t, &h2, SDK_SUBPIC_START_TIMED, 9000,
		                               SDK_SUBPIC_END_NEVER, 0) == SDK_SUBPIC_FULL);
		sel = select_at(u, 0, &clut, &t, 1, 1100, 0);
		CHECK(sel.has_highlight && sel.highlight.colcon == 0x11);
	}
	/* an all-ones highlight latched with an unknown clock */
	sdk_subpic_highlight_clear(&t);
	CHECK(sdk_subpic_highlight_add(&t, &h2, SDK_SUBPIC_START_NEXT, 0,
	                               SDK_SUBPIC_END_NEVER, 0) == SDK_SUBPIC_OK);
	sel = select_at(u, 0, &clut, &t, 0, 0, 0);
	CHECK(sel.has_highlight);
	sdk_subpic_update(u, 0, &clut, &t, &sel);
	CHECK(t.active.start_kind == SDK_SUBPIC_START_UNKNOWN);
	sel = select_at(u, 0, &clut, &t, 1, 5, 0);
	CHECK(sel.has_highlight);

	/* a looping menu: a highlight that started partway through a pass is
	 * not on the earlier pictures of the next pass; one sent again with an
	 * all-ones start on the jump replaces it for the whole pass */
	sdk_subpic_highlight_clear(&t);
	CHECK(sdk_subpic_highlight_add(&t, &h1, SDK_SUBPIC_START_NEXT, 0,
	                               SDK_SUBPIC_END_NEVER, 0) == SDK_SUBPIC_OK);
	sel = select_at(u, 0, &clut, &t, 1, 5000, 0);
	CHECK(sel.has_highlight && sel.highlight.colcon == 0x11);
	sdk_subpic_update(u, 0, &clut, &t, &sel);
	CHECK(t.active.start == 5000);
	sel = select_at(u, 0, &clut, &t, 1, 1000, 0);
	CHECK(!sel.has_highlight);
	CHECK(sdk_subpic_highlight_add(&t, &h3, SDK_SUBPIC_START_NEXT, 0,
	                               SDK_SUBPIC_END_NEVER, 0) == SDK_SUBPIC_OK);
	sel = select_at(u, 0, &clut, &t, 1, 1000, 0);
	CHECK(sel.has_highlight && sel.highlight.colcon == 0x33);
	sdk_subpic_update(u, 0, &clut, &t, &sel);
	CHECK(t.active.h.colcon == 0x33 && t.active.start == 1000);
	sel = select_at(u, 0, &clut, &t, 1, 6000, 0);
	CHECK(sel.has_highlight && sel.highlight.colcon == 0x33);
}

/* ---- tests: decode ----------------------------------------------------- */

/* A random index raster of aw x ah, made of runs; mode 1 repeats rows in
 * pairs. */
static void random_raster(uint8_t *idx, unsigned aw, unsigned ah, int pairs)
{
	unsigned x, y;

	for (y = 0; y < ah; y++) {
		if (pairs && (y & 1U)) {
			memcpy(idx + (size_t)y * aw, idx + (size_t)(y - 1U) * aw, aw);
			continue;
		}
		for (x = 0; x < aw;) {
			unsigned n = 1U + rnd(rnd(4) == 0 ? 80U : 6U);
			unsigned v = rnd(3) == 0 ? 0U : rnd(4);

			if (x + n > aw)
				n = aw - x;
			memset(idx + (size_t)y * aw + x, (int)v, n);
			x += n;
		}
	}
}

/* Expected extents of a raster: pixel values 1..3, plus 0 when c0 > 0. */
static void expect_extent(const uint8_t *idx, unsigned aw, unsigned y,
	                      int zero_present, unsigned *x0, unsigned *x1)
{
	unsigned x;

	*x0 = *x1 = 0;
	for (x = 0; x < aw; x++) {
		if (idx[(size_t)y * aw + x] == 0 && !zero_present)
			continue;
		if (*x1 == 0)
			*x0 = x;
		*x1 = x + 1U;
	}
}

static int map_value(const struct SDKSubpicSurface *s, unsigned x, unsigned y)
{
	unsigned stride = (s->w + 3U) / 4U;

	return (s->pixels[y * stride + (x >> 2)] >> (6U - 2U * (x & 3U))) & 3U;
}

/* Decodes the first state of a built unit and checks every pixel and extent
 * against the raster it was built from. Returns the result code. */
static void check_decode(const struct build *b, unsigned raster_w,
	                     unsigned raster_h)
{
	struct spu s;
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	uint32_t n = build_spu(&s, b);
	uint8_t *g = guarded(s.d, n);
	uint32_t map_n;
	uint8_t *bits;
	struct SDKSubpicExtent *rows;
	unsigned x, y, zero_present = (b->contrast & 15U) != 0;

	CHECK(sdk_subpic_parse_dvd(g, n, raster_w, raster_h, &u) == SDK_SUBPIC_OK);
	map_n = sdk_subpic_map_bytes(b->aw, b->ah);
	CHECK(map_n == ((b->aw + 3U) / 4U) * b->ah);
	bits = guarded(0, map_n);
	memset(bits, 0xA5, map_n); /* decode must clear what it does not set */
	rows = (struct SDKSubpicExtent *)guarded(0, sizeof(*rows) * b->ah);
	CHECK(sdk_subpic_decode(g, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	CHECK(surf.drawable && surf.w == b->aw && surf.h == b->ah);
	CHECK(surf.x == b->ax && surf.y == b->ay && surf.format == SDK_SUBPIC_FORMAT_DVD_SPU);
	for (y = 0; y < b->ah; y++) {
		unsigned e0, e1;

		for (x = 0; x < b->aw; x++)
			CHECK(map_value(&surf, x, y) == b->idx[(size_t)y * b->aw + x]);
		expect_extent(b->idx, b->aw, y, zero_present, &e0, &e1);
		if (e1 == 0)
			CHECK(rows[y].x1 <= rows[y].x0);
		else
			CHECK(rows[y].x0 == e0 && rows[y].x1 == e1);
	}
}

static void test_decode_random(void)
{
	unsigned i;

	for (i = 0; i < 400; i++) {
		unsigned aw = 1U + rnd(i % 7 == 0 ? 300U : 40U);
		unsigned ah = 1U + rnd(i % 5 == 0 ? 60U : 12U);
		static uint8_t idx[300 * 60];
		struct build b;

		b.mode = (int)rnd(2);
		random_raster(idx, aw, ah, b.mode);
		b.idx = idx;
		b.aw = aw;
		b.ah = ah;
		b.ax = rnd(50);
		b.ay = rnd(50);
		b.colors = rnd(65536);
		b.contrast = rnd(4) == 0 ? (rnd(65536) & 0xFFF0U) : rnd(65536);
		b.forced = 0;
		b.stop_delay = 0;
		check_decode(&b, 400, 150);
	}
}

static void test_decode_fields(void)
{
	/* a unit whose top field is index 1 and bottom field index 2 alternates
	 * rows; equal field pointers repeat each decoded row */
	static uint8_t idx[16 * 8];
	struct build b = { idx, 16, 8, 0, 0, 0x4321, 0xFFFF, 0, 0, 0 };
	struct spu s;
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	uint8_t bits[4 * 8];
	struct SDKSubpicExtent rows[8];
	unsigned x, y;
	uint32_t n;

	for (y = 0; y < 8; y++)
		memset(idx + y * 16U, (y & 1U) ? 2 : 1, 16);
	n = build_spu(&s, &b);
	CHECK(sdk_subpic_parse_dvd(s.d, n, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK(u.states[0].top != u.states[0].bottom);
	CHECK(sdk_subpic_decode(s.d, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	for (y = 0; y < 8; y++)
		for (x = 0; x < 16; x++)
			CHECK(map_value(&surf, x, y) == ((y & 1U) ? 2 : 1));

	for (y = 0; y < 8; y++)
		memset(idx + y * 16U, (int)(y / 2U) % 3 + 1, 16);
	b.mode = 1;
	n = build_spu(&s, &b);
	CHECK(sdk_subpic_parse_dvd(s.d, n, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK(u.states[0].top == u.states[0].bottom);
	CHECK(sdk_subpic_decode(s.d, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	for (y = 0; y < 8; y++)
		for (x = 0; x < 16; x++)
			CHECK(map_value(&surf, x, y) == (int)(y / 2U) % 3 + 1);
	/* an odd height: the repeated last row has no second copy */
	b.ah = 5;
	n = build_spu(&s, &b);
	CHECK(sdk_subpic_parse_dvd(s.d, n, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(s.d, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	for (y = 0; y < 5; y++)
		CHECK(map_value(&surf, 3, y) == (int)(y / 2U) % 3 + 1);
}

/* A unit with one shown state over an aw x ah area whose field data is given
 * bytes placed at the very end of the unit, so that decoding past them leaves
 * the unit. The field offsets come back in *top and *bottom; equal when
 * `bottom_data` is NULL. */
static uint32_t build_raw(struct spu *s, const uint8_t *top_data, unsigned ntop,
	                      const uint8_t *bottom_data, unsigned nbottom,
	                      unsigned aw, unsigned ah, uint32_t *top,
	                      uint32_t *bottom)
{
	uint8_t cmds[32];
	unsigned k = 0;

	spu_init(s);
	cmds[k++] = 0x01;
	k += cmd_word(cmds + k, 0x03, 0x4321);
	k += cmd_word(cmds + k, 0x04, 0xFFFF);
	k += cmd_area(cmds + k, 0, aw - 1U, 0, ah - 1U);
	k += cmd_xa(cmds + k, 0, 0);
	spu_seq(s, 0, cmds, k);
	*top = spu_data(s, top_data, ntop);
	*bottom = bottom_data ? spu_data(s, bottom_data, nbottom) : *top;
	/* the SET_DSPXA command starts after the 4 header bytes of the sequence,
	 * STA_DSP, SET_COLOR, SET_CONTR and SET_DAREA */
	put16(s->d + 4U + 4U + 1U + 3U + 3U + 7U + 1U, *top);
	put16(s->d + 4U + 4U + 1U + 3U + 3U + 7U + 3U, *bottom);
	return spu_finish(s);
}

static void test_decode_bounds(void)
{
	struct spu s;
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	struct SDKSubpicExtent *rows;
	uint8_t *bits, *g;
	unsigned y;
	uint32_t n, top, bottom, i;
	/* 8 pixels wide. A row of 8 pixels of value 1 is 8 << 2 | 1 = 0x21 in
	 * two nibbles. */
	static const uint8_t good_row[1] = { 0x21 };
	static const uint8_t long_run[2] = { 0x05, 0x10 }; /* 20 << 2 | 1 in three nibbles */
	static const uint8_t half_row[2] = { 0x21, 0x11 }; /* the last byte is 4 pixels */

	bits = guarded(0, sdk_subpic_map_bytes(8, 4));
	rows = (struct SDKSubpicExtent *)guarded(0, 4 * sizeof(*rows));

	/* data that ends early: one row exists, four are needed (equal field
	 * pointers: two decoded rows) */
	n = build_raw(&s, good_row, 1, 0, 0, 8, 4, &top, &bottom);
	g = guarded(s.d, n);
	CHECK(sdk_subpic_parse_dvd(g, n, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(g, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_DATA);
	CHECK(!surf.drawable);
	for (y = 0; y < 4; y++)
		CHECK(rows[y].x1 <= rows[y].x0);
	for (i = 0; i < sdk_subpic_map_bytes(8, 4); i++)
		CHECK(bits[i] == 0);

	/* a run longer than the rest of the row */
	n = build_raw(&s, long_run, 2, 0, 0, 8, 4, &top, &bottom);
	g = guarded(s.d, n);
	CHECK(sdk_subpic_parse_dvd(g, n, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(g, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_DATA);
	CHECK(!surf.drawable);
	for (y = 0; y < 4; y++)
		CHECK(rows[y].x1 <= rows[y].x0);

	/* a field pointer whose data runs past the unit end: the bottom field
	 * starts at the last byte, which holds half a row */
	n = build_raw(&s, half_row, 2, 0, 0, 8, 2, &top, &bottom);
	g = guarded(s.d, n);
	CHECK(sdk_subpic_parse_dvd(g, n, 720, 480, &u) == SDK_SUBPIC_OK);
	{
		struct SDKSubpicState st = u.states[0];

		/* the top field is one good row; the bottom field starts at the last
		 * byte (0x21 of half_row is the top row, 0x11 the half row) */
		st.top = (uint16_t)top;
		st.bottom = (uint16_t)(n - 1U);
		CHECK(sdk_subpic_decode(g, n, &st, bits, rows, &surf) == SDK_SUBPIC_DATA);
		CHECK(!surf.drawable);
		/* offsets outside the unit are refused by the decoder itself */
		st.bottom = (uint16_t)n;
		CHECK(sdk_subpic_decode(g, n, &st, bits, rows, &surf) == SDK_SUBPIC_DATA);
		st.bottom = (uint16_t)(n + 1000U);
		CHECK(sdk_subpic_decode(g, n, &st, bits, rows, &surf) == SDK_SUBPIC_DATA);
		st.top = (uint16_t)(n + 1000U);
		st.bottom = (uint16_t)top;
		CHECK(sdk_subpic_decode(g, n, &st, bits, rows, &surf) == SDK_SUBPIC_DATA);
	}

	/* random garbage as RLE data never reads or writes outside its buffers */
	for (i = 0; i < 500; i++) {
		uint8_t junk[40];
		unsigned j;
		struct SDKSubpicState st;
		uint8_t *gj;

		for (j = 0; j < sizeof(junk); j++)
			junk[j] = (uint8_t)rnd(256);
		gj = guarded(junk, sizeof(junk));
		memset(&st, 0, sizeof(st));
		st.w = 1U + rnd(30);
		st.h = 1U + rnd(9);
		st.top = (uint16_t)rnd(40);
		st.bottom = rnd(3) ? (uint16_t)rnd(40) : st.top;
		st.contrast = (uint16_t)rnd(65536);
		bits = guarded(0, sdk_subpic_map_bytes(st.w, st.h));
		rows = (struct SDKSubpicExtent *)guarded(0, st.h * sizeof(*rows));
		(void)sdk_subpic_decode(gj, sizeof(junk), &st, bits, rows, &surf);
	}
}

/* ---- tests: blend ------------------------------------------------------ */

#define MAXW 128
#define MAXH 100

/* Room for the filtered cases: 720-wide rasters onto 352-wide outputs. */
#define PICW 360
#define PICH 144

struct picture {
	unsigned w, h;
	uint8_t yuy2[PICW * 2 * PICH];
	uint8_t py[PICW * PICH], pcb[PICW * PICH], pcr[PICW * PICH];
};

/* Runs both kernels over a copy of `pic` for every row the blend names, and
 * the reference over the whole picture; the three must agree everywhere. */
static void compare_blend(const struct SDKSubpicBlend *b, const struct rspec *r,
	                      const struct picture *pic, unsigned tw, unsigned th)
{
	static struct picture a, want, nearest;
	uint32_t first = 0, end = 0, ty;
	int any = sdk_subpic_blend_rows(b, &first, &end);

	a = *pic;
	want = *pic;
	if (b->filter) {
		ref_blend_filtered(r, tw, th, want.yuy2, want.py, want.pcb, want.pcr);
		if (r->rw == tw && r->rh == th) {
			/* at the raster's own size each footprint is one raster pixel */
			nearest = *pic;
			ref_blend_yuy2(r, tw, th, nearest.yuy2);
			ref_blend_planes(r, tw, th, nearest.py, nearest.pcb, nearest.pcr);
			CHECK(memcmp(nearest.yuy2, want.yuy2, (size_t)tw * th * 2U) == 0);
			CHECK(memcmp(nearest.py, want.py, (size_t)tw * th) == 0);
			CHECK(memcmp(nearest.pcb, want.pcb, (size_t)tw * th) == 0);
			CHECK(memcmp(nearest.pcr, want.pcr, (size_t)tw * th) == 0);
		}
	} else {
		ref_blend_yuy2(r, tw, th, want.yuy2);
		ref_blend_planes(r, tw, th, want.py, want.pcb, want.pcr);
	}
	if (any) {
		CHECK(first < end && end <= th);
		for (ty = first; ty < end; ty++) {
			sdk_subpic_blend_yuy2_row(b, ty, a.yuy2 + (size_t)ty * tw * 2U);
			sdk_subpic_blend_ycc_row(b, ty, a.py + (size_t)ty * tw,
			                         a.pcb + (size_t)ty * tw,
			                         a.pcr + (size_t)ty * tw);
		}
	}
	CHECK(memcmp(a.yuy2, want.yuy2, (size_t)tw * th * 2U) == 0);
	CHECK(memcmp(a.py, want.py, (size_t)tw * th) == 0);
	CHECK(memcmp(a.pcb, want.pcb, (size_t)tw * th) == 0);
	CHECK(memcmp(a.pcr, want.pcr, (size_t)tw * th) == 0);
	/* rows outside the named range are not written, the kernels included */
	for (ty = 0; ty < th; ty++) {
		if (any && ty >= first && ty < end)
			continue;
		sdk_subpic_blend_yuy2_row(b, ty, a.yuy2 + (size_t)ty * tw * 2U);
		sdk_subpic_blend_ycc_row(b, ty, a.py + (size_t)ty * tw,
		                         a.pcb + (size_t)ty * tw, a.pcr + (size_t)ty * tw);
	}
	CHECK(memcmp(a.yuy2, want.yuy2, (size_t)tw * th * 2U) == 0);
	CHECK(memcmp(a.py, want.py, (size_t)tw * th) == 0);
	CHECK(memcmp(a.pcb, want.pcb, (size_t)tw * th) == 0);
	CHECK(memcmp(a.pcr, want.pcr, (size_t)tw * th) == 0);
}

static void fill_picture(struct picture *p, unsigned w, unsigned h, int flat)
{
	unsigned i;

	p->w = w;
	p->h = h;
	for (i = 0; i < w * h; i++) {
		p->py[i] = flat ? 128 : (uint8_t)rnd(256);
		p->pcb[i] = flat ? 128 : (uint8_t)rnd(256);
		p->pcr[i] = flat ? 128 : (uint8_t)rnd(256);
	}
	for (i = 0; i < w * h; i += 2) {
		p->yuy2[i * 2U] = p->py[i];
		p->yuy2[i * 2U + 1U] = p->pcb[i];
		p->yuy2[i * 2U + 2U] = p->py[i + 1U];
		p->yuy2[i * 2U + 3U] = p->pcr[i];
	}
}

static struct SDKSubpicColor to_color(struct rcol c)
{
	struct SDKSubpicColor o;

	o.y = (uint8_t)c.y;
	o.cb = (uint8_t)c.cb;
	o.cr = (uint8_t)c.cr;
	o.a = 255;
	return o;
}

/* A decoded DVD unit as the engine and as the reference see it. */
struct dvdcase {
	struct rspec r;
	struct SDKSubpicBlend b;
};

/* Builds a unit from a raster, decodes it from guarded buffers and fills the
 * blend and the reference spec. `fixed` holds the 16 CLUT colours, or is 0
 * for random ones. */
static void dvd_prepare(struct dvdcase *d, const uint8_t *idx, unsigned aw,
	                    unsigned ah, unsigned ax, unsigned ay, unsigned colors,
	                    unsigned contrast, int hl_on,
	                    struct SDKSubpicHighlight hl, unsigned rw, unsigned rh,
	                    unsigned tw, unsigned th, int mode,
	                    const struct rcol *fixed, int filter)
{
	struct build bd = { idx, aw, ah, ax, ay, colors, contrast, mode, 0, 0 };
	struct spu s;
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	struct SDKSubpicColor clut[16];
	uint32_t n = build_spu(&s, &bd);
	uint8_t *g = guarded(s.d, n);
	uint8_t *bits = guarded(0, sdk_subpic_map_bytes(aw, ah));
	struct SDKSubpicExtent *rows =
	    (struct SDKSubpicExtent *)guarded(0, ah * sizeof(*rows));
	struct rspec *r = &d->r;
	unsigned i;

	memset(r, 0, sizeof(*r));
	for (i = 0; i < 16; i++) {
		struct rcol c = fixed ? fixed[i] : ref_ycc(rnd(256), rnd(256), rnd(256));

		r->clut[i] = c;
		clut[i] = to_color(c);
	}
	r->rw = rw;
	r->rh = rh;
	r->ax = ax;
	r->ay = ay;
	r->aw = aw;
	r->ah = ah;
	r->idx = (uint8_t *)idx;
	r->colors = colors;
	r->contrast = contrast;
	if (hl_on) {
		r->hl = 1;
		r->hx0 = hl.x0;
		r->hx1 = hl.x1;
		r->hy0 = hl.y0;
		r->hy1 = hl.y1;
		r->colcon = hl.colcon;
	}
	CHECK(sdk_subpic_parse_dvd(g, n, rw, rh, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(g, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	sdk_subpic_blend_init(&d->b, &surf, &u.states[0], clut, hl_on ? &hl : 0, rw,
	                      rh, tw, th);
	d->b.filter = (uint8_t)filter;
}

/* Builds a spec and a decoded blend from a raster and parameters, then
 * compares. */
static void blend_case(const uint8_t *idx, unsigned aw, unsigned ah,
	                   unsigned ax, unsigned ay, unsigned colors,
	                   unsigned contrast, int hl_on, struct SDKSubpicHighlight hl,
	                   unsigned rw, unsigned rh, unsigned tw, unsigned th,
	                   int mode, int flat, int filter, const struct rcol *fixed)
{
	static struct dvdcase d;
	static struct picture pic;

	dvd_prepare(&d, idx, aw, ah, ax, ay, colors, contrast, hl_on, hl, rw, rh, tw,
	            th, mode, fixed, filter);
	fill_picture(&pic, tw, th, flat);
	compare_blend(&d.b, &d.r, &pic, tw, th);
}

static void test_blend_exact(void)
{
	/* a 16x4 unit with all four indices at full contrast over mid grey gives
	 * the CLUT colours exactly at 1:1 */
	static uint8_t idx[16 * 4];
	static struct picture pic, orig;
	struct SDKSubpicColor clut[16];
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	struct SDKSubpicBlend b;
	struct build bd = { idx, 16, 4, 0, 0, 0x3210, 0xFFFF, 0, 0, 0 };
	struct spu s;
	uint8_t bits[4 * 4];
	struct SDKSubpicExtent rows[4];
	unsigned x, y, i;
	uint32_t n;

	for (i = 0; i < 16; i++) {
		clut[i].y = (uint8_t)(20 + i * 13);
		clut[i].cb = (uint8_t)(40 + i * 11);
		clut[i].cr = (uint8_t)(220 - i * 9);
		clut[i].a = 255;
	}
	for (y = 0; y < 4; y++)
		for (x = 0; x < 16; x++)
			idx[y * 16 + x] = (uint8_t)((x + y) & 3U);
	n = build_spu(&s, &bd);
	CHECK(sdk_subpic_parse_dvd(s.d, n, 16, 4, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(s.d, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, 0, 16, 4, 16, 4);
	fill_picture(&pic, 16, 4, 1);
	orig = pic;
	for (y = 0; y < 4; y++) {
		sdk_subpic_blend_yuy2_row(&b, y, pic.yuy2 + y * 32U);
		sdk_subpic_blend_ycc_row(&b, y, orig.py + y * 16U, orig.pcb + y * 16U,
		                         orig.pcr + y * 16U);
	}
	for (y = 0; y < 4; y++) {
		for (x = 0; x < 16; x++) {
			unsigned v = idx[y * 16 + x];
			unsigned ve = idx[y * 16 + (x & ~1U)];
			const uint8_t *px = pic.yuy2 + y * 32U + (x & ~1U) * 2U;

			/* colour nibble of value v is v (SET_COLOR 0x3210) */
			CHECK(px[(x & 1U) ? 2 : 0] == clut[v].y);
			CHECK(px[1] == clut[ve].cb && px[3] == clut[ve].cr);
			CHECK(orig.py[y * 16 + x] == clut[v].y);
			CHECK(orig.pcb[y * 16 + x] == clut[v].cb);
			CHECK(orig.pcr[y * 16 + x] == clut[v].cr);
		}
	}

	/* at contrast 7 the result is the rounded midpoint of picture and colour */
	bd.contrast = 0x7777;
	n = build_spu(&s, &bd);
	CHECK(sdk_subpic_parse_dvd(s.d, n, 16, 4, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(s.d, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, 0, 16, 4, 16, 4);
	fill_picture(&pic, 16, 4, 1);
	for (y = 0; y < 4; y++)
		sdk_subpic_blend_ycc_row(&b, y, pic.py + y * 16U, pic.pcb + y * 16U,
		                         pic.pcr + y * 16U);
	for (y = 0; y < 4; y++) {
		for (x = 0; x < 16; x++) {
			unsigned v = idx[y * 16 + x];

			CHECK(pic.py[y * 16 + x] == (128U + clut[v].y + 1U) / 2U);
			CHECK(pic.pcb[y * 16 + x] == (128U + clut[v].cb + 1U) / 2U);
			CHECK(pic.pcr[y * 16 + x] == (128U + clut[v].cr + 1U) / 2U);
		}
	}
	/* contrast 0 draws nothing at all */
	bd.contrast = 0x0000;
	n = build_spu(&s, &bd);
	CHECK(sdk_subpic_parse_dvd(s.d, n, 16, 4, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(s.d, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, 0, 16, 4, 16, 4);
	fill_picture(&pic, 16, 4, 1);
	orig = pic;
	for (y = 0; y < 4; y++)
		sdk_subpic_blend_yuy2_row(&b, y, pic.yuy2 + y * 32U);
	CHECK(memcmp(pic.yuy2, orig.yuy2, 16U * 4U * 2U) == 0);
}

static void test_blend_highlight(void)
{
	/* background pixels with contrast 0 in the unit and 15 in colcon become
	 * visible inside the highlight rectangle only */
	static uint8_t idx[32 * 8];
	static struct picture pic;
	struct SDKSubpicColor clut[16];
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	struct SDKSubpicBlend b;
	struct build bd = { idx, 32, 8, 0, 0, 0x3210, 0xFFF0, 0, 0, 0 };
	struct SDKSubpicHighlight hl = hl_rect(8, 15, 2, 5, 0x5555FFFFU);
	struct spu s;
	uint8_t bits[8 * 8];
	struct SDKSubpicExtent rows[8];
	unsigned x, y, i;
	uint32_t n;

	for (i = 0; i < 16; i++) {
		clut[i].y = (uint8_t)(30 + i * 10);
		clut[i].cb = 100;
		clut[i].cr = 150;
		clut[i].a = 255;
	}
	memset(idx, 0, sizeof(idx));
	for (x = 20; x < 24; x++)
		for (y = 1; y < 3; y++)
			idx[y * 32 + x] = 1; /* a button outside the rectangle */
	idx[3 * 32 + 10] = 2;        /* a pixel inside it */
	n = build_spu(&s, &bd);
	CHECK(sdk_subpic_parse_dvd(s.d, n, 720, 480, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(s.d, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	CHECK(rows[0].x1 <= rows[0].x0 && rows[4].x1 <= rows[4].x0);
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, &hl, 32, 8, 32, 8);
	fill_picture(&pic, 32, 8, 1);
	for (y = 0; y < 8; y++)
		sdk_subpic_blend_ycc_row(&b, y, pic.py + y * 32U, pic.pcb + y * 32U,
		                         pic.pcr + y * 32U);
	for (y = 0; y < 8; y++) {
		for (x = 0; x < 32; x++) {
			unsigned v = idx[y * 32 + x];
			int in = x >= 8 && x <= 15 && y >= 2 && y <= 5;
			unsigned expect_y = 128;

			if (in) {
				expect_y = clut[5].y; /* colcon colour nibble 5, contrast 15 */
			} else if (v == 1) {
				expect_y = clut[1].y; /* unit colour nibble 1, contrast 15 */
			}
			CHECK(pic.py[y * 32 + x] == expect_y);
		}
	}
	/* without the highlight the background stays invisible */
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, 0, 32, 8, 32, 8);
	fill_picture(&pic, 32, 8, 1);
	for (y = 0; y < 8; y++)
		sdk_subpic_blend_ycc_row(&b, y, pic.py + y * 32U, pic.pcb + y * 32U,
		                         pic.pcr + y * 32U);
	CHECK(pic.py[2 * 32 + 9] == 128 && pic.py[3 * 32 + 10] == clut[2].y);
	/* a highlight that hides a pixel: contrast 0 for value 2 */
	hl = hl_rect(8, 15, 2, 5, 0x5555F0FFU);
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, &hl, 32, 8, 32, 8);
	fill_picture(&pic, 32, 8, 1);
	for (y = 0; y < 8; y++)
		sdk_subpic_blend_ycc_row(&b, y, pic.py + y * 32U, pic.pcb + y * 32U,
		                         pic.pcr + y * 32U);
	CHECK(pic.py[3 * 32 + 10] == 128);
}

static void test_blend_scaling(void)
{
	/* a 2-pixel mark at raster x = 360 shows first at target x = 176 on a
	 * 352-wide picture and at 180 on a 360-wide one */
	static uint8_t idx[2 * 8];
	static struct picture pic;
	struct SDKSubpicColor clut[16];
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	struct SDKSubpicBlend b;
	struct build bd = { idx, 2, 8, 360, 0, 0x3210, 0xFFFF, 0, 0, 0 };
	struct spu s;
	uint8_t bits[2 * 8];
	struct SDKSubpicExtent rows[8];
	static const unsigned widths[2] = { 352, 360 };
	static const unsigned firsts[2] = { 176, 180 };
	unsigned i, x, k;
	uint32_t n;

	for (i = 0; i < 16; i++) {
		clut[i].y = 200;
		clut[i].cb = 128;
		clut[i].cr = 128;
		clut[i].a = 255;
	}
	memset(idx, 3, sizeof(idx));
	n = build_spu(&s, &bd);
	CHECK(sdk_subpic_parse_dvd(s.d, n, 720, 8, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(s.d, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	for (k = 0; k < 2; k++) {
		unsigned first = 9999, last = 0, count = 0;

		sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, 0, 720, 8,
		                      widths[k], 8);
		fill_picture(&pic, widths[k], 8, 1);
		for (i = 0; i < 8; i++)
			sdk_subpic_blend_ycc_row(&b, i, pic.py + i * widths[k],
			                         pic.pcb + i * widths[k],
			                         pic.pcr + i * widths[k]);
		for (x = 0; x < widths[k]; x++) {
			if (pic.py[3 * widths[k] + x] != 128) {
				if (x < first)
					first = x;
				last = x;
				count++;
			}
		}
		CHECK(first == firsts[k] && last == firsts[k] && count == 1);
	}
}

static void test_blend_guard(void)
{
	/* nothing outside the covered rows and columns is written */
	static uint8_t idx[8 * 4];
	static uint8_t pic[32 * 2 * 10];
	struct SDKSubpicColor clut[16];
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	struct SDKSubpicBlend b;
	struct build bd = { idx, 8, 4, 8, 2, 0x3210, 0xFFFF, 0, 0, 0 };
	struct spu s;
	uint8_t bits[2 * 4];
	struct SDKSubpicExtent rows[4];
	unsigned x, y, i;
	uint32_t n, first, end;

	for (i = 0; i < 16; i++) {
		clut[i].y = 235;
		clut[i].cb = 16;
		clut[i].cr = 240;
		clut[i].a = 255;
	}
	memset(idx, 3, sizeof(idx));
	n = build_spu(&s, &bd);
	CHECK(sdk_subpic_parse_dvd(s.d, n, 32, 10, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(s.d, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, 0, 32, 10, 32, 10);
	CHECK(sdk_subpic_blend_rows(&b, &first, &end) == 1);
	CHECK(first == 2 && end == 6);
	memset(pic, 0xA5, sizeof(pic));
	for (y = 0; y < 10; y++)
		sdk_subpic_blend_yuy2_row(&b, y, pic + y * 64U);
	for (y = 0; y < 10; y++) {
		for (x = 0; x < 64; x++) {
			int inside = y >= 2 && y < 6 && x >= 16 && x < 32;

			CHECK(inside ? pic[y * 64 + x] != 0xA5 : pic[y * 64 + x] == 0xA5);
		}
	}
	/* a surface that is not drawable draws nothing */
	surf.drawable = 0;
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, 0, 32, 10, 32, 10);
	CHECK(sdk_subpic_blend_rows(&b, &first, &end) == 0);
	memset(pic, 0xA5, sizeof(pic));
	for (y = 0; y < 10; y++)
		sdk_subpic_blend_yuy2_row(&b, y, pic + y * 64U);
	for (i = 0; i < sizeof(pic); i++)
		CHECK(pic[i] == 0xA5);
	/* zero sizes draw nothing */
	surf.drawable = 1;
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, 0, 0, 10, 32, 10);
	CHECK(sdk_subpic_blend_rows(&b, &first, &end) == 0);
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, 0, 32, 10, 32, 0);
	CHECK(sdk_subpic_blend_rows(&b, &first, &end) == 0);
}

static void test_index8(void)
{
	/* alpha 0, 128 and 255 give the picture, the midpoint and the palette
	 * colour */
	static struct picture pic;
	uint8_t data[4 + SDK_SUBPIC_INDEX8_PALETTE_BYTES];
	struct SDKSubpicColor pal[256];
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	struct SDKSubpicBlend b;
	struct SDKSubpicExtent rows[1];
	unsigned i;
	struct rcol red = ref_ycc(200, 40, 60);

	memset(data, 0, sizeof(data));
	data[0] = 0;
	data[1] = 1;
	data[2] = 2;
	data[3] = 3;
	for (i = 0; i < 4; i++) {
		static const uint8_t alpha[4] = { 0, 128, 255, 0 };
		uint8_t *w = data + 4 + i * 4U;

		w[0] = alpha[i];
		w[1] = 200;
		w[2] = 40;
		w[3] = 60;
	}
	CHECK(sdk_subpic_describe_index8(0, (4U << 16) | 1U, sizeof(data), 4, 1,
	                                 &u) == SDK_SUBPIC_OK);
	sdk_subpic_index8_palette(data + 4, pal);
	sdk_subpic_index8_surface(&u.states[0], data, pal, rows, &surf);
	CHECK(surf.drawable && surf.format == SDK_SUBPIC_FORMAT_INDEX8);
	CHECK(rows[0].x0 == 1 && rows[0].x1 == 3); /* alpha above 0 only */
	sdk_subpic_blend_init(&b, &surf, 0, 0, 0, 4, 1, 4, 1);
	fill_picture(&pic, 4, 1, 1);
	sdk_subpic_blend_ycc_row(&b, 0, pic.py, pic.pcb, pic.pcr);
	CHECK(pic.py[0] == 128 && pic.pcb[0] == 128 && pic.pcr[0] == 128);
	CHECK(pic.py[3] == 128 && pic.pcb[3] == 128 && pic.pcr[3] == 128);
	CHECK(pic.py[2] == red.y && pic.pcb[2] == red.cb && pic.pcr[2] == red.cr);
	/* weight 129 of 256: within one of the exact midpoint */
	CHECK(pic.py[1] == ref_mix(128, (unsigned)red.y, 129));
	CHECK(abs((int)pic.py[1] - (128 + red.y) / 2) <= 1);
	CHECK(abs((int)pic.pcb[1] - (128 + red.cb) / 2) <= 1);

	/* a highlight and a forced-only choice do not apply to INDEX8 */
	{
		struct SDKSubpicHighlight hl = hl_rect(0, 3, 0, 0, 0xFFFFFFFFU);

		sdk_subpic_blend_init(&b, &surf, 0, 0, &hl, 4, 1, 4, 1);
		fill_picture(&pic, 4, 1, 1);
		sdk_subpic_blend_ycc_row(&b, 0, pic.py, pic.pcb, pic.pcr);
		CHECK(pic.py[0] == 128 && pic.py[3] == 128 && pic.py[2] == red.y);
	}
}

static void test_blend_random(void)
{
	unsigned i;

	for (i = 0; i < 700; i++) {
		static uint8_t idx[100 * 60];
		unsigned rw = 8U + rnd(i % 3 ? 90U : 600U);
		unsigned rh = 4U + rnd(60U);
		unsigned aw = 1U + rnd(rw > 100U ? 100U : rw);
		unsigned ah = 1U + rnd(rh);
		unsigned ax = rnd(rw - aw + 1U), ay = rnd(rh - ah + 1U);
		unsigned tw, th, mode = rnd(2), kind = rnd(4);
		struct SDKSubpicHighlight hl;
		int hl_on = (int)rnd(2);

		if (aw > 100U)
			aw = 100U;
		if (ah > 60U)
			ah = 60U;
		/* targets: the raster itself, half of it, or something else */
		if (kind == 0) {
			tw = rw & ~1U;
			th = rh;
			if (tw < 2)
				tw = 2;
		} else if (kind == 1) {
			tw = (rw / 2U) & ~1U;
			th = rh / 2U;
			if (tw < 2)
				tw = 2;
			if (th < 1)
				th = 1;
		} else {
			tw = 2U + 2U * rnd(60U);
			th = 1U + rnd(90U);
		}
		if (tw > MAXW)
			tw = MAXW;
		if (th > MAXH)
			th = MAXH;
		random_raster(idx, aw, ah, (int)mode);
		hl.x0 = (uint16_t)rnd(rw);
		hl.x1 = (uint16_t)(hl.x0 + rnd(rw - hl.x0));
		hl.y0 = (uint16_t)rnd(rh);
		hl.y1 = (uint16_t)(hl.y0 + rnd(rh - hl.y0));
		hl.colcon = (rnd(65536) << 16) | rnd(65536);
		blend_case(idx, aw, ah, ax, ay, rnd(65536),
		           rnd(3) ? rnd(65536) : (rnd(65536) & 0xFFF0U), hl_on, hl, rw,
		           rh, tw, th, (int)mode, (int)rnd(2), 0, 0);
	}
}

static void test_index8_random(void)
{
	unsigned i;

	for (i = 0; i < 300; i++) {
		static struct rspec r;
		static struct picture pic;
		static uint8_t data[40 * 30 + SDK_SUBPIC_INDEX8_PALETTE_BYTES];
		struct SDKSubpicColor pal[256];
		struct SDKSubpicUnit u;
		struct SDKSubpicSurface surf;
		struct SDKSubpicBlend b;
		struct SDKSubpicExtent rows[30];
		unsigned rw = 8U + rnd(80U), rh = 4U + rnd(50U);
		unsigned aw = 1U + rnd(rw > 40U ? 40U : rw), ah = 1U + rnd(rh > 30U ? 30U : rh);
		unsigned ax = rnd(rw - aw + 1U), ay = rnd(rh - ah + 1U);
		unsigned tw = 2U + 2U * rnd(60U), th = 1U + rnd(80U), p, v;
		uint8_t *g;
		uint32_t len = aw * ah + SDK_SUBPIC_INDEX8_PALETTE_BYTES;

		for (p = 0; p < aw * ah; p++)
			data[p] = (uint8_t)rnd(rnd(2) ? 4 : 256);
		for (v = 0; v < 256; v++) {
			unsigned a = rnd(3) == 0 ? 0 : rnd(2) ? 255 : rnd(256);

			data[aw * ah + v * 4U] = (uint8_t)a;
			data[aw * ah + v * 4U + 1U] = (uint8_t)rnd(256);
			data[aw * ah + v * 4U + 2U] = (uint8_t)rnd(256);
			data[aw * ah + v * 4U + 3U] = (uint8_t)rnd(256);
		}
		g = guarded(data, len);
		CHECK(sdk_subpic_describe_index8((ax << 16) | ay, (aw << 16) | ah, len,
		                                 rw, rh, &u) == SDK_SUBPIC_OK);
		sdk_subpic_index8_palette(g + aw * ah, pal);
		sdk_subpic_index8_surface(&u.states[0], g, pal, rows, &surf);
		memset(&r, 0, sizeof(r));
		r.index8 = 1;
		r.rw = rw;
		r.rh = rh;
		r.ax = ax;
		r.ay = ay;
		r.aw = aw;
		r.ah = ah;
		r.idx = data;
		for (v = 0; v < 256; v++) {
			r.pal[v] = ref_ycc(data[aw * ah + v * 4U + 1U],
			                   data[aw * ah + v * 4U + 2U],
			                   data[aw * ah + v * 4U + 3U]);
			r.pal_a[v] = data[aw * ah + v * 4U];
		}
		sdk_subpic_blend_init(&b, &surf, 0, 0, 0, rw, rh, tw, th);
		fill_picture(&pic, tw, th, (int)rnd(2));
		compare_blend(&b, &r, &pic, tw, th);
	}
}

/* ---- tests: filtered scaling ------------------------------------------- */

/* Runs both kernels over every row of the picture. */
static void run_rows(const struct SDKSubpicBlend *b, struct picture *p)
{
	unsigned ty;

	for (ty = 0; ty < p->h; ty++) {
		sdk_subpic_blend_yuy2_row(b, ty, p->yuy2 + (size_t)ty * p->w * 2U);
		sdk_subpic_blend_ycc_row(b, ty, p->py + (size_t)ty * p->w,
		                         p->pcb + (size_t)ty * p->w,
		                         p->pcr + (size_t)ty * p->w);
	}
}

static void fill_const(struct picture *p, unsigned w, unsigned h, unsigned v)
{
	p->w = w;
	p->h = h;
	memset(p->yuy2, (int)v, (size_t)w * h * 2U);
	memset(p->py, (int)v, (size_t)w * h);
	memset(p->pcb, (int)v, (size_t)w * h);
	memset(p->pcr, (int)v, (size_t)w * h);
}

/* Raster and output sizes: half-D1, other reductions, enlargements, one axis
 * each way, equal sizes and ratios above 256:1. Output widths are even. */
static void filter_sizes(unsigned *rw, unsigned *rh, unsigned *tw, unsigned *th)
{
	switch (rnd(7)) {
	case 0:
		*rw = 720;
		*tw = 352;
		break;
	case 1:
		*rw = 720;
		*tw = 2U + 2U * rnd(180U);
		break;
	case 2:
		*rw = 8U + rnd(80U);
		*tw = (*rw + 2U + rnd(360U - *rw - 1U)) & ~1U;
		break;
	case 3:
		*rw = 8U + rnd(713U);
		*tw = 2U + 2U * rnd(180U);
		break;
	case 4:
		*rw = 720;
		*tw = 2;
		break;
	case 5:
		*tw = 8U + 2U * rnd(176U);
		*rw = *tw;
		break;
	default:
		*rw = 8U + rnd(300U);
		*tw = (*rw / 2U) & ~1U;
		break;
	}
	switch (rnd(6)) {
	case 0:
		*th = 1U + rnd(72U);
		*rh = 2U * *th;
		break;
	case 1:
		*rh = rnd(2) ? 480U : 576U;
		*th = 1U + rnd(PICH);
		break;
	case 2:
		*rh = 4U + rnd(140U);
		*th = 1U + rnd(PICH);
		break;
	case 3:
		*rh = 4U + rnd(40U);
		*th = *rh + 1U + rnd(PICH - *rh - 1U);
		break;
	case 4:
		*th = 1U + rnd(PICH);
		*rh = *th;
		break;
	default:
		*rh = 576;
		*th = 1U + rnd(2U);
		break;
	}
}

/* An area of at most 720 x 96 inside the raster, often touching an edge. */
static void filter_area(unsigned rw, unsigned rh, unsigned *aw, unsigned *ah,
	                    unsigned *ax, unsigned *ay)
{
	unsigned wmax = rw < 160U ? rw : 160U, hmax = rh < 96U ? rh : 96U;

	*aw = rnd(4) == 0 ? rw : 1U + rnd(wmax);
	*ah = 1U + rnd(hmax);
	switch (rnd(3)) {
	case 0:
		*ax = 0;
		break;
	case 1:
		*ax = rw - *aw;
		break;
	default:
		*ax = rnd(rw - *aw + 1U);
		break;
	}
	switch (rnd(3)) {
	case 0:
		*ay = 0;
		break;
	case 1:
		*ay = rh - *ah;
		break;
	default:
		*ay = rnd(rh - *ah + 1U);
		break;
	}
}

/* A highlight rectangle, half the time starting inside the area. */
static struct SDKSubpicHighlight random_hl(unsigned rw, unsigned rh,
	                                       unsigned ax, unsigned ay,
	                                       unsigned aw, unsigned ah)
{
	struct SDKSubpicHighlight hl;
	unsigned hi, lo;

	if (rnd(2)) {
		hl.x0 = (uint16_t)(ax + rnd(aw));
		hl.y0 = (uint16_t)(ay + rnd(ah));
	} else {
		hl.x0 = (uint16_t)rnd(rw);
		hl.y0 = (uint16_t)rnd(rh);
	}
	hl.x1 = (uint16_t)(hl.x0 + rnd(rw - hl.x0));
	hl.y1 = (uint16_t)(hl.y0 + rnd(rh - hl.y0));
	hi = rnd(65536);
	lo = rnd(65536);
	hl.colcon = (hi << 16) | lo;
	return hl;
}

/* An INDEX8 unit: bitmap, then palette, in one buffer. */
struct i8case {
	uint8_t data[720 * 96 + SDK_SUBPIC_INDEX8_PALETTE_BYTES];
	unsigned aw, ah, ax, ay, rw, rh;
	struct SDKSubpicColor pal[256];
	struct SDKSubpicSurface surf;
	struct rspec r;
};

/* Palette entry v from ARGB bytes; aw and ah must be set. */
static void i8_entry(struct i8case *c, unsigned v, unsigned a, unsigned r,
	                 unsigned g, unsigned b)
{
	uint8_t *w = c->data + c->aw * c->ah + v * 4U;

	w[0] = (uint8_t)a;
	w[1] = (uint8_t)r;
	w[2] = (uint8_t)g;
	w[3] = (uint8_t)b;
}

static void i8_random(struct i8case *c)
{
	unsigned p, v, n = c->aw * c->ah;

	for (p = 0; p < n; p++)
		c->data[p] = (uint8_t)rnd(rnd(2) ? 4 : 256);
	for (v = 0; v < 256; v++) {
		unsigned a = rnd(3) == 0 ? 0 : rnd(2) ? 255 : rnd(256);
		unsigned r = rnd(256), g = rnd(256), b = rnd(256);

		i8_entry(c, v, a, r, g, b);
	}
}

/* Decodes the unit in c->data from guarded buffers and fills the surface and
 * the reference spec. */
static void i8_prepare(struct i8case *c)
{
	struct SDKSubpicUnit u;
	struct SDKSubpicExtent *rows;
	uint32_t n = c->aw * c->ah, len = n + SDK_SUBPIC_INDEX8_PALETTE_BYTES;
	uint8_t *g = guarded(c->data, len);
	unsigned v;

	CHECK(sdk_subpic_describe_index8((c->ax << 16) | c->ay,
	                                 (c->aw << 16) | c->ah, len, c->rw, c->rh,
	                                 &u) == SDK_SUBPIC_OK);
	sdk_subpic_index8_palette(g + n, c->pal);
	rows = (struct SDKSubpicExtent *)guarded(0, c->ah * sizeof(*rows));
	sdk_subpic_index8_surface(&u.states[0], g, c->pal, rows, &c->surf);
	memset(&c->r, 0, sizeof(c->r));
	c->r.index8 = 1;
	c->r.rw = c->rw;
	c->r.rh = c->rh;
	c->r.ax = c->ax;
	c->r.ay = c->ay;
	c->r.aw = c->aw;
	c->r.ah = c->ah;
	c->r.idx = c->data;
	for (v = 0; v < 256; v++) {
		c->r.pal[v] = ref_ycc(c->data[n + v * 4U + 1U], c->data[n + v * 4U + 2U],
		                      c->data[n + v * 4U + 3U]);
		c->r.pal_a[v] = c->data[n + v * 4U];
	}
}

static void i8_blend(const struct i8case *c, unsigned tw, unsigned th,
	                 int filter, struct SDKSubpicBlend *b)
{
	sdk_subpic_blend_init(b, &c->surf, 0, 0, 0, c->rw, c->rh, tw, th);
	b->filter = (uint8_t)filter;
}

static void test_filter_random(void)
{
	static uint8_t idx[720 * 96];
	unsigned i;

	for (i = 0; i < 450; i++) {
		unsigned rw, rh, tw, th, aw, ah, ax, ay, mode = rnd(2), colors, contrast;
		unsigned flat;
		struct SDKSubpicHighlight hl;
		int hl_on = (int)rnd(2);

		filter_sizes(&rw, &rh, &tw, &th);
		filter_area(rw, rh, &aw, &ah, &ax, &ay);
		random_raster(idx, aw, ah, (int)mode);
		hl = random_hl(rw, rh, ax, ay, aw, ah);
		colors = rnd(65536);
		contrast = rnd(3) ? rnd(65536) : (rnd(65536) & 0xFFF0U);
		flat = rnd(2);
		blend_case(idx, aw, ah, ax, ay, colors, contrast, hl_on, hl, rw, rh, tw,
		           th, (int)mode, (int)flat, 1, 0);
	}
}

static void test_filter_index8_random(void)
{
	static struct i8case c;
	static struct picture pic;
	unsigned i;

	for (i = 0; i < 250; i++) {
		struct SDKSubpicBlend b;
		unsigned tw, th;

		filter_sizes(&c.rw, &c.rh, &tw, &th);
		filter_area(c.rw, c.rh, &c.aw, &c.ah, &c.ax, &c.ay);
		i8_random(&c);
		i8_prepare(&c);
		i8_blend(&c, tw, th, 1, &b);
		fill_picture(&pic, tw, th, (int)rnd(2));
		compare_blend(&b, &c.r, &pic, tw, th);
	}
}

/* At exactly 2:1 on both axes each output pixel averages a 2 x 2 block with
 * weights 128 and 128. */
static void test_filter_two_to_one(void)
{
	static struct i8case c;
	static struct picture pic, orig;
	static const unsigned alpha[4] = { 0, 255, 128, 77 };
	struct SDKSubpicBlend b;
	unsigned x, y, v, k;

	c.aw = c.rw = 64;
	c.ah = c.rh = 32;
	c.ax = c.ay = 0;
	memset(c.data, 0, sizeof(c.data));
	for (x = 0; x < 64U * 32U; x++)
		c.data[x] = (uint8_t)rnd(4);
	for (v = 0; v < 4; v++) {
		unsigned r = rnd(256), g = rnd(256), bl = rnd(256);

		i8_entry(&c, v, alpha[v], r, g, bl);
	}
	i8_prepare(&c);
	i8_blend(&c, 32, 16, 1, &b);
	fill_picture(&pic, 32, 16, 0);
	orig = pic;
	run_rows(&b, &pic);
	for (y = 0; y < 16; y++) {
		for (x = 0; x < 32; x++) {
			uint64_t a = 0, cs[3] = { 0, 0, 0 };
			size_t i = (size_t)y * 32U + x;
			unsigned dy, dx;

			for (dy = 0; dy < 2; dy++) {
				for (dx = 0; dx < 2; dx++) {
					unsigned val = c.data[(2U * y + dy) * 64U + 2U * x + dx];
					unsigned w = ref_weight(c.r.pal_a[val]);
					uint64_t m = 128ULL * 128ULL * w;

					a += m;
					cs[0] += m * (unsigned)c.r.pal[val].y;
					cs[1] += m * (unsigned)c.r.pal[val].cb;
					cs[2] += m * (unsigned)c.r.pal[val].cr;
				}
			}
			if (a) {
				CHECK(pic.py[i] == ref_fmix(orig.py[i], a, cs[0]));
				CHECK(pic.pcb[i] == ref_fmix(orig.pcb[i], a, cs[1]));
				CHECK(pic.pcr[i] == ref_fmix(orig.pcr[i], a, cs[2]));
			} else {
				CHECK(pic.py[i] == orig.py[i] && pic.pcb[i] == orig.pcb[i] &&
				      pic.pcr[i] == orig.pcr[i]);
			}
			/* the YUY2 row agrees with the planes: luma per pixel, chroma of
			 * the even pixel of each pair */
			k = (size_t)y * 64U + 2U * x;
			CHECK(pic.yuy2[k] == pic.py[i]);
			if (!(x & 1U)) {
				CHECK(pic.yuy2[k + 1U] == pic.pcb[i]);
				CHECK(pic.yuy2[k + 3U] == pic.pcr[i]);
			}
		}
	}
}

/* Half-D1: raster 720 to output 352. G(b) = floor(256 * b * 352 / 720) puts
 * boundaries 0, 125, 250, 375, ..., so output pixel 0 takes raster pixels 0,
 * 1 and 2 with weights 125, 125 and 6, and output pixel 1 takes 119 of pixel
 * 2 and 125 of pixel 3. */
static void test_filter_half_d1(void)
{
	static struct i8case c;
	static struct picture pic, orig;
	struct SDKSubpicBlend b;
	struct rcol col[3];
	uint8_t *pl[3] = { pic.py, pic.pcb, pic.pcr };
	uint8_t *ol[3] = { orig.py, orig.pcb, orig.pcr };
	unsigned k, x;

	col[0] = ref_ycc(200, 40, 60);
	col[1] = ref_ycc(30, 220, 90);
	col[2] = ref_ycc(120, 120, 250);
	c.aw = 3;
	c.ah = 1;
	c.ax = c.ay = 0;
	c.rw = 720;
	c.rh = 1;
	memset(c.data, 0, sizeof(c.data));
	c.data[0] = 1;
	c.data[1] = 2;
	c.data[2] = 3;
	i8_entry(&c, 1, 255, 200, 40, 60);
	i8_entry(&c, 2, 255, 30, 220, 90);
	i8_entry(&c, 3, 255, 120, 120, 250);
	i8_prepare(&c);
	i8_blend(&c, 352, 1, 1, &b);
	fill_picture(&pic, 352, 1, 0);
	orig = pic;
	run_rows(&b, &pic);
	for (k = 0; k < 3; k++) {
		int v0 = k == 0 ? col[0].y : k == 1 ? col[0].cb : col[0].cr;
		int v1 = k == 0 ? col[1].y : k == 1 ? col[1].cb : col[1].cr;
		int v2 = k == 0 ? col[2].y : k == 1 ? col[2].cb : col[2].cr;
		uint64_t s0 = 65536ULL * (125U * (unsigned)v0 + 125U * (unsigned)v1 +
		                          6U * (unsigned)v2);
		uint64_t s1 = 65536ULL * 119U * (unsigned)v2;

		CHECK(pl[k][0] == ref_fmix(ol[k][0], 256ULL * 65536ULL, s0));
		CHECK(pl[k][1] == ref_fmix(ol[k][1], 119ULL * 65536ULL, s1));
		for (x = 2; x < 352; x++)
			CHECK(pl[k][x] == ol[k][x]);
	}
	/* the pair keeps the even pixel's chroma */
	CHECK(pic.yuy2[0] == pic.py[0] && pic.yuy2[2] == pic.py[1]);
	CHECK(pic.yuy2[1] == pic.pcb[0] && pic.yuy2[3] == pic.pcr[0]);
}

/* The rows a filtered blend can write: floor(y * T / R) up to
 * ceil((y + h) * T / R), clipped to the output. */
static void test_filter_rows(void)
{
	static struct i8case c;
	static const struct {
		unsigned ay, ah, th, first, end;
	} want[5] = {
		{ 100, 40, 240, 50, 70 },
		{ 100, 40, 288, 60, 84 },
		{ 100, 40, 7, 1, 3 },
		{ 100, 40, 960, 200, 280 },
		{ 470, 10, 7, 6, 7 },
	};
	unsigned k;

	for (k = 0; k < 5; k++) {
		struct SDKSubpicBlend b;
		uint32_t first = 0, end = 0;

		c.aw = 4;
		c.ah = want[k].ah;
		c.ax = 10;
		c.ay = want[k].ay;
		c.rw = 720;
		c.rh = 480;
		i8_random(&c);
		i8_prepare(&c);
		i8_blend(&c, 352, want[k].th, 1, &b);
		CHECK(sdk_subpic_blend_rows(&b, &first, &end) == 1);
		CHECK(first == want[k].first && end == want[k].end);
	}
}

/* One opaque white pixel at raster column x of a one-row raster. */
static void i8_stroke(struct i8case *c, unsigned x, unsigned rw)
{
	c->aw = c->ah = 1;
	c->ax = x;
	c->ay = 0;
	c->rw = rw;
	c->rh = 1;
	memset(c->data, 0, sizeof(c->data));
	c->data[0] = 1;
	i8_entry(c, 1, 255, 255, 255, 255);
	i8_prepare(c);
}

/* A one-pixel opaque vertical stroke: at 2:1 it lands in output column x / 2
 * at weight 128 of 256, where nearest sampling drops the even columns; at
 * 720 to 352 it shows in every position and only in the columns it touches. */
static void test_filter_stroke(void)
{
	static struct i8case c;
	static struct picture pic;
	struct SDKSubpicBlend b;
	struct rcol white = ref_ycc(255, 255, 255);
	unsigned x, t, lost = 0;

	for (x = 0; x < 16; x++) {
		i8_stroke(&c, x, 16);
		i8_blend(&c, 8, 1, 1, &b);
		fill_picture(&pic, 8, 1, 1);
		run_rows(&b, &pic);
		for (t = 0; t < 8; t++) {
			unsigned want = t == x / 2U ?
			    ref_fmix(128, 1ULL << 23, (1ULL << 23) * (unsigned)white.y) : 128U;

			CHECK(pic.py[t] == want);
		}
		i8_blend(&c, 8, 1, 0, &b);
		fill_picture(&pic, 8, 1, 1);
		run_rows(&b, &pic);
		for (t = 0; t < 8; t++)
			CHECK(pic.py[t] == ((x & 1U) && t == x / 2U ? (unsigned)white.y : 128U));
	}
	for (x = 0; x < 720; x++) {
		unsigned lo = (x * 352U) / 720U, hi = ((x + 1U) * 352U + 719U) / 720U;
		unsigned changed = 0, nearest_changed = 0;

		i8_stroke(&c, x, 720);
		i8_blend(&c, 352, 1, 1, &b);
		fill_picture(&pic, 352, 1, 1);
		run_rows(&b, &pic);
		for (t = 0; t < 352; t++) {
			if (pic.py[t] != 128) {
				changed++;
				CHECK(t >= lo && t < hi);
			}
		}
		CHECK(changed >= 1);
		i8_blend(&c, 352, 1, 0, &b);
		fill_picture(&pic, 352, 1, 1);
		run_rows(&b, &pic);
		for (t = 0; t < 352; t++)
			nearest_changed += pic.py[t] != 128;
		if (nearest_changed == 0)
			lost++;
	}
	CHECK(lost == 720U - 352U);
}

/* The sums stay inside 32 bits at their extremes: the largest numerator is
 * 255 * 2^24 + 2^23, and the reference counts any that exceeds it. */
static void test_filter_bound(void)
{
	static uint8_t idx[64 * 16];
	static struct dvdcase d;
	static struct picture pic, orig;
	static struct rcol white[16], black[16];
	struct SDKSubpicHighlight none = hl_rect(0, 0, 0, 0, 0);
	static const struct {
		const struct rcol *clut;
		unsigned p, want;
	} k[3] = { { white, 255, 255 }, { white, 0, 255 }, { black, 255, 0 } };
	unsigned i, j;

	CHECK(255ULL * (1ULL << 24) + (1ULL << 23) == 4286578688ULL);
	CHECK(4286578688ULL <= 0xFFFFFFFFULL);
	for (i = 0; i < 16; i++) {
		white[i].y = white[i].cb = white[i].cr = 255;
		black[i].y = black[i].cb = black[i].cr = 0;
	}
	/* every pixel opaque: 255 or 0 comes out exactly */
	for (i = 0; i < 3; i++) {
		random_raster(idx, 64, 16, 0);
		dvd_prepare(&d, idx, 64, 16, 0, 0, 0x0000, 0xFFFF, 0, none, 64, 16, 30,
		            7, 0, k[i].clut, 1);
		fill_const(&pic, 30, 7, k[i].p);
		compare_blend(&d.b, &d.r, &pic, 30, 7);
		run_rows(&d.b, &pic);
		for (j = 0; j < 30U * 7U; j++)
			CHECK(pic.py[j] == k[i].want && pic.pcb[j] == k[i].want &&
			      pic.pcr[j] == k[i].want);
		for (j = 0; j < 30U * 7U * 2U; j++)
			CHECK(pic.yuy2[j] == k[i].want);
	}
	/* fully transparent: nothing is written */
	random_raster(idx, 64, 16, 0);
	dvd_prepare(&d, idx, 64, 16, 0, 0, 0x3210, 0x0000, 0, none, 64, 16, 30, 7, 0,
	            0, 1);
	fill_picture(&pic, 30, 7, 0);
	orig = pic;
	compare_blend(&d.b, &d.r, &pic, 30, 7);
	run_rows(&d.b, &pic);
	CHECK(memcmp(pic.yuy2, orig.yuy2, 30U * 7U * 2U) == 0);
	CHECK(memcmp(pic.py, orig.py, 30U * 7U) == 0);
	CHECK(memcmp(pic.pcb, orig.pcb, 30U * 7U) == 0);
	CHECK(memcmp(pic.pcr, orig.pcr, 30U * 7U) == 0);
}

/* A highlight edge inside an output pixel: raster 6 to output 4 puts the
 * boundaries at 0, 170, 341, 512, 682, 853, 1024, so output pixel 0 takes 170
 * of raster pixel 0 (unit colours) and 86 of pixel 1 (highlight colours). */
static void test_filter_highlight(void)
{
	static uint8_t idx[6] = { 1, 1, 1, 1, 1, 1 };
	static struct dvdcase d;
	static struct picture pic, orig;
	struct rcol clut[16];
	struct SDKSubpicHighlight hl = hl_rect(1, 5, 0, 0, 0x5555FFFFU);
	uint8_t *pl[3] = { pic.py, pic.pcb, pic.pcr };
	uint8_t *ol[3] = { orig.py, orig.pcb, orig.pcr };
	unsigned i, k, x;

	for (i = 0; i < 16; i++) {
		clut[i].y = (int)(20 + 13 * i);
		clut[i].cb = (int)(100 + i);
		clut[i].cr = (int)(200 - i);
	}
	/* colour nibble 1 for the unit's pixels, 5 inside the highlight */
	dvd_prepare(&d, idx, 6, 1, 0, 0, 0x3210, 0xFFFF, 1, hl, 6, 1, 4, 1, 0, clut,
	            1);
	fill_picture(&pic, 4, 1, 0);
	orig = pic;
	run_rows(&d.b, &pic);
	for (k = 0; k < 3; k++) {
		int u = k == 0 ? clut[1].y : k == 1 ? clut[1].cb : clut[1].cr;
		int h = k == 0 ? clut[5].y : k == 1 ? clut[5].cb : clut[5].cr;
		uint64_t mixed = 65536ULL * (170U * (unsigned)u + 86U * (unsigned)h);

		CHECK(pl[k][0] == ref_fmix(ol[k][0], 1ULL << 24, mixed));
		CHECK(pl[k][0] != u && pl[k][0] != h);
		for (x = 1; x < 4; x++)
			CHECK(pl[k][x] == h);
	}
	/* without the highlight every output pixel shows the unit colour */
	dvd_prepare(&d, idx, 6, 1, 0, 0, 0x3210, 0xFFFF, 0, hl, 6, 1, 4, 1, 0, clut,
	            1);
	fill_picture(&pic, 4, 1, 0);
	run_rows(&d.b, &pic);
	for (x = 0; x < 4; x++)
		CHECK(pic.py[x] == clut[1].y && pic.pcb[x] == clut[1].cb &&
		      pic.pcr[x] == clut[1].cr);
}

/* YUY2 pairs: raster 8 to output 4 gives each output pixel two raster pixels
 * at weight 128. The chroma of a pair follows its even pixel; an odd pixel
 * with weight but an even one without changes only the odd luma. */
static void test_filter_yuy2_pair(void)
{
	static struct i8case c;
	static struct picture pic, orig;
	static const uint8_t bitmap[3][8] = {
		{ 0, 0, 1, 0, 0, 0, 0, 0 },
		{ 1, 0, 0, 0, 0, 0, 0, 0 },
		{ 1, 0, 2, 0, 0, 0, 0, 0 },
	};
	struct rcol c1 = ref_ycc(200, 40, 60), c2 = ref_ycc(30, 220, 90);
	struct SDKSubpicBlend b;
	unsigned k, i;

#define HALF(p, ch) ref_fmix((p), 1ULL << 23, (1ULL << 23) * (unsigned)(ch))
	for (k = 0; k < 3; k++) {
		c.aw = 8;
		c.ah = 1;
		c.ax = c.ay = 0;
		c.rw = 8;
		c.rh = 1;
		memset(c.data, 0, sizeof(c.data));
		memcpy(c.data, bitmap[k], 8);
		i8_entry(&c, 1, 255, 200, 40, 60);
		i8_entry(&c, 2, 255, 30, 220, 90);
		i8_prepare(&c);
		i8_blend(&c, 4, 1, 1, &b);
		fill_picture(&pic, 4, 1, 0);
		orig = pic;
		run_rows(&b, &pic);
		for (i = 4; i < 8; i++)
			CHECK(pic.yuy2[i] == orig.yuy2[i]);
		if (k == 0) {
			/* only the odd pixel has weight: luma of byte 2 changes */
			CHECK(pic.yuy2[0] == orig.yuy2[0] && pic.yuy2[1] == orig.yuy2[1]);
			CHECK(pic.yuy2[3] == orig.yuy2[3]);
			CHECK(pic.yuy2[2] == HALF(orig.yuy2[2], c1.y));
		} else {
			CHECK(pic.yuy2[0] == HALF(orig.yuy2[0], c1.y));
			CHECK(pic.yuy2[1] == HALF(orig.yuy2[1], c1.cb));
			CHECK(pic.yuy2[3] == HALF(orig.yuy2[3], c1.cr));
			if (k == 1)
				CHECK(pic.yuy2[2] == orig.yuy2[2]);
			else
				CHECK(pic.yuy2[2] == HALF(orig.yuy2[2], c2.y));
		}
	}
#undef HALF
}

/* In an enlargement an output pixel whose footprint lies inside one raster
 * pixel equals the nearest result. */
static void test_filter_single_footprint(void)
{
	static struct i8case c;
	static struct picture pa, pb;
	unsigned i, checked = 0;

	for (i = 0; i < 60; i++) {
		struct SDKSubpicBlend bn, bf;
		struct ref_axis ax, ay;
		unsigned tw, th, tx, ty;

		c.rw = 8U + rnd(80U);
		c.rh = 4U + rnd(40U);
		tw = (c.rw + 2U + rnd(300U - c.rw)) & ~1U;
		th = c.rh + 1U + rnd(PICH - c.rh - 1U);
		filter_area(c.rw, c.rh, &c.aw, &c.ah, &c.ax, &c.ay);
		i8_random(&c);
		i8_prepare(&c);
		i8_blend(&c, tw, th, 0, &bn);
		i8_blend(&c, tw, th, 1, &bf);
		fill_picture(&pa, tw, th, 0);
		pb = pa;
		run_rows(&bn, &pa);
		run_rows(&bf, &pb);
		ref_axis_build(&ax, c.rw, tw);
		ref_axis_build(&ay, c.rh, th);
		for (ty = 0; ty < th; ty++) {
			for (tx = 0; tx < tw; tx++) {
				size_t p = (size_t)ty * tw + tx;
				size_t y2 = p * 2U;

				if (ax.start[tx + 1U] - ax.start[tx] != 1U ||
				    ay.start[ty + 1U] - ay.start[ty] != 1U)
					continue;
				checked++;
				CHECK(pa.py[p] == pb.py[p] && pa.pcb[p] == pb.pcb[p] &&
				      pa.pcr[p] == pb.pcr[p]);
				CHECK(pa.yuy2[y2] == pb.yuy2[y2]);
				if (!(tx & 1U))
					CHECK(pa.yuy2[y2 + 1U] == pb.yuy2[y2 + 1U] &&
					      pa.yuy2[y2 + 3U] == pb.yuy2[y2 + 3U]);
			}
		}
		ref_axis_free(&ax);
		ref_axis_free(&ay);
	}
	CHECK(checked > 0);
}

/* Raster equal to the output on both axes: the filter changes nothing. */
static void test_filter_identity(void)
{
	static uint8_t idx[720 * 96];
	static struct dvdcase d;
	static struct i8case c;
	static struct picture pa, pb;
	unsigned i;

	for (i = 0; i < 160; i++) {
		struct SDKSubpicBlend bf;
		unsigned tw = 8U + 2U * rnd(176U), th = 1U + rnd(PICH);
		unsigned aw, ah, ax, ay, mode = rnd(2), colors, contrast;
		struct SDKSubpicHighlight hl;

		filter_area(tw, th, &aw, &ah, &ax, &ay);
		if (i & 1U) {
			random_raster(idx, aw, ah, (int)mode);
			hl = random_hl(tw, th, ax, ay, aw, ah);
			colors = rnd(65536);
			contrast = rnd(65536);
			dvd_prepare(&d, idx, aw, ah, ax, ay, colors, contrast, (int)rnd(2),
			            hl, tw, th, tw, th, (int)mode, 0, 0);
			bf = d.b;
			bf.filter = 1;
			fill_picture(&pa, tw, th, 0);
			pb = pa;
			run_rows(&d.b, &pa);
		} else {
			c.aw = aw;
			c.ah = ah;
			c.ax = ax;
			c.ay = ay;
			c.rw = tw;
			c.rh = th;
			i8_random(&c);
			i8_prepare(&c);
			i8_blend(&c, tw, th, 0, &d.b);
			i8_blend(&c, tw, th, 1, &bf);
			fill_picture(&pa, tw, th, 0);
			pb = pa;
			run_rows(&d.b, &pa);
		}
		run_rows(&bf, &pb);
		CHECK(memcmp(pa.yuy2, pb.yuy2, (size_t)tw * th * 2U) == 0);
		CHECK(memcmp(pa.py, pb.py, (size_t)tw * th) == 0);
		CHECK(memcmp(pa.pcb, pb.pcb, (size_t)tw * th) == 0);
		CHECK(memcmp(pa.pcr, pb.pcr, (size_t)tw * th) == 0);
	}
}

/* Rows of a picture of any width through buffers that end at an unreadable
 * page: a YUY2 row has room for the odd pixel's slot and not a byte more, a
 * planar row has exactly tw samples. Each byte is checked against the
 * reference, every row of the picture, rows outside the range included. */
static void check_rows_guarded(const struct rspec *r,
	                           const struct SDKSubpicBlend *b, unsigned tw,
	                           unsigned th)
{
	struct ref_axis ax, ay;
	unsigned stride = 2U * ((tw + 1U) & ~1U);
	uint8_t *y2 = guarded(0, stride), *py = guarded(0, tw);
	uint8_t *pcb = guarded(0, tw), *pcr = guarded(0, tw);
	uint8_t o_y2[2U * PICW + 4U], e_y2[2U * PICW + 4U];
	uint8_t o_py[PICW], o_pcb[PICW], o_pcr[PICW];
	uint8_t e_py[PICW], e_pcb[PICW], e_pcr[PICW];
	unsigned ty, tx, k;

	ref_axis_build(&ax, r->rw, tw);
	ref_axis_build(&ay, r->rh, th);
	for (ty = 0; ty < th; ty++) {
		for (k = 0; k < stride; k++)
			o_y2[k] = (uint8_t)rnd(256);
		for (tx = 0; tx < tw; tx++) {
			o_py[tx] = (uint8_t)rnd(256);
			o_pcb[tx] = (uint8_t)rnd(256);
			o_pcr[tx] = (uint8_t)rnd(256);
		}
		memcpy(y2, o_y2, stride);
		memcpy(py, o_py, tw);
		memcpy(pcb, o_pcb, tw);
		memcpy(pcr, o_pcr, tw);
		sdk_subpic_blend_yuy2_row(b, ty, y2);
		sdk_subpic_blend_ycc_row(b, ty, py, pcb, pcr);
		memcpy(e_y2, o_y2, stride);
		memcpy(e_py, o_py, tw);
		memcpy(e_pcb, o_pcb, tw);
		memcpy(e_pcr, o_pcr, tw);
		for (tx = 0; tx < tw; tx++) {
			uint64_t c[3], a = ref_fsum(r, &ax, &ay, tx, ty, c);

			if (!a)
				continue;
			e_py[tx] = (uint8_t)ref_fmix(o_py[tx], a, c[0]);
			e_pcb[tx] = (uint8_t)ref_fmix(o_pcb[tx], a, c[1]);
			e_pcr[tx] = (uint8_t)ref_fmix(o_pcr[tx], a, c[2]);
			if (tx & 1U) {
				e_y2[2U * tx] = (uint8_t)ref_fmix(o_y2[2U * tx], a, c[0]);
			} else {
				e_y2[2U * tx] = (uint8_t)ref_fmix(o_y2[2U * tx], a, c[0]);
				e_y2[2U * tx + 1U] = (uint8_t)ref_fmix(o_y2[2U * tx + 1U], a, c[1]);
				e_y2[2U * tx + 3U] = (uint8_t)ref_fmix(o_y2[2U * tx + 3U], a, c[2]);
			}
		}
		CHECK(memcmp(y2, e_y2, stride) == 0);
		CHECK(memcmp(py, e_py, tw) == 0);
		CHECK(memcmp(pcb, e_pcb, tw) == 0);
		CHECK(memcmp(pcr, e_pcr, tw) == 0);
	}
	ref_axis_free(&ax);
	ref_axis_free(&ay);
}

/* Output sizes of half a coded size, floored: odd widths and a one-pixel-wide
 * output, where the last YUY2 pair has no odd pixel. */
static void test_filter_odd_width(void)
{
	static uint8_t idx[720 * 96];
	static struct dvdcase d;
	static const unsigned coded_w[5] = { 3, 5, 351, 353, 705 };
	static const unsigned coded_h[4] = { 3, 479, 480, 575 };
	unsigned i, j;

	for (i = 0; i < 5; i++) {
		for (j = 0; j < 4; j++) {
			unsigned tw = coded_w[i] / 2U, th = coded_h[j] / 2U;
			unsigned aw, ah, ax, ay, mode = rnd(2);
			struct SDKSubpicHighlight hl;

			filter_area(720, 480, &aw, &ah, &ax, &ay);
			random_raster(idx, aw, ah, (int)mode);
			hl = random_hl(720, 480, ax, ay, aw, ah);
			dvd_prepare(&d, idx, aw, ah, ax, ay, 0x3210, 0xFFF0, (int)rnd(2), hl,
			            720, 480, tw, th, (int)mode, 0, 1);
			check_rows_guarded(&d.r, &d.b, tw, th);
		}
	}
}

/* Reductions above 256:1 sample instead of averaging; the kernel still
 * matches the reference. */
static void test_filter_extreme(void)
{
	static uint8_t idx[720 * 96];
	struct SDKSubpicHighlight hl = hl_rect(0, 0, 0, 0, 0);
	unsigned k;

	for (k = 0; k < 4; k++) {
		random_raster(idx, 720, 96, 0);
		blend_case(idx, 720, 96, 0, 100, 0x3210, 0xFFF0, 0, hl, 720, 480,
		           2U + 2U * (k >> 1), 1U + (k & 1U), 0, 0, 1, 0);
	}
}

/* A unit whose raster rows all quantise to weight zero at the output is in
 * the row range but draws nothing: the row kernels report that they wrote
 * no pixel, so the outputs do not report the unit as shown. */
static void test_filter_quantised_away(void)
{
	static uint8_t idx[720];
	static struct dvdcase d;
	static struct picture pic;
	struct SDKSubpicHighlight hl = hl_rect(0, 0, 0, 0, 0);
	uint32_t first, end;
	int wrote = 0;

	/* a 1 x 240 unit at the top left of a 720x480 raster onto a 2x1 output:
	 * output row 0 is in range (rows 240 and up carry weight), but its only
	 * raster column has weight 0, since columns 0 to 359 share the 256 units
	 * of output column 0 */
	memset(idx, 1, sizeof(idx));
	dvd_prepare(&d, idx, 1, 240, 0, 0, 0x3210, 0xFFF0, 0, hl, 720, 480,
	            2, 1, 0, 0, 1);
	fill_picture(&pic, 2, 1, 0);
	CHECK(sdk_subpic_blend_rows(&d.b, &first, &end) == 1 && end > first);
	for (; first < end; first++)
		wrote |= sdk_subpic_blend_yuy2_row(&d.b, first,
		                                   pic.yuy2 + (size_t)first * 4U);
	CHECK(wrote == 0);
	wrote = 0;
	CHECK(sdk_subpic_blend_rows(&d.b, &first, &end) == 1);
	for (; first < end; first++)
		wrote |= sdk_subpic_blend_ycc_row(&d.b, first, pic.py, pic.pcb,
		                                  pic.pcr);
	CHECK(wrote == 0);
}

/* Best of 20 runs of one kernel over the rows the blend names. */
static double bench_rows(const struct SDKSubpicBlend *b, int planar,
	                     uint8_t *yuy2, uint8_t *py, uint8_t *pcb, uint8_t *pcr)
{
	double best = 1e9;
	unsigned i;

	for (i = 0; i < 20; i++) {
		uint32_t first, end, ty;
		double t0 = now_ms(), t;

		if (sdk_subpic_blend_rows(b, &first, &end)) {
			for (ty = first; ty < end; ty++) {
				if (planar)
					sdk_subpic_blend_ycc_row(b, ty, py + (size_t)ty * b->target_w,
					                         pcb + (size_t)ty * b->target_w,
					                         pcr + (size_t)ty * b->target_w);
				else
					sdk_subpic_blend_yuy2_row(b, ty,
					                          yuy2 + (size_t)ty * b->target_w * 2U);
			}
		}
		t = now_ms() - t0;
		if (t < best)
			best = t;
	}
	return best;
}

/* ---- bench ------------------------------------------------------------- */

static void bench(void)
{
	static uint8_t idx[720 * 480];
	static uint8_t yuy2[720 * 2 * 576], py[720 * 576], pcb[720 * 576], pcr[720 * 576];
	static struct spu sp;
	struct SDKSubpicColor clut[16];
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	struct SDKSubpicBlend b;
	struct SDKSubpicHighlight hl = hl_rect(100, 300, 200, 260, 0x1234FFFFU);
	static uint8_t bits[720 * 480 / 4];
	static struct SDKSubpicExtent rows[480];
	unsigned i, x, y, c;
	static const struct {
		const char *name;
		unsigned w, h, y;
		int menu;
	} cases[2] = {
		{ "720x80 subtitle", 720, 80, 400, 0 },
		{ "720x480 menu", 720, 480, 0, 1 },
	};

	for (i = 0; i < 16; i++) {
		clut[i].y = (uint8_t)(16 + i * 14);
		clut[i].cb = 128;
		clut[i].cr = 128;
		clut[i].a = 255;
	}
	printf("subpicture engine cost on this host (best of 20):\n");
	for (c = 0; c < 2; c++) {
		struct build bd;
		uint32_t n;
		uint8_t *g;
		double best_dec = 1e9, best_y = 1e9, best_p = 1e9;

		memset(idx, 0, sizeof(idx));
		for (y = 0; y < cases[c].h; y++) {
			for (x = 0; x < cases[c].w; x++) {
				if (cases[c].menu)
					idx[y * cases[c].w + x] =
					    (uint8_t)((((x / 90U) + (y / 60U)) & 1U) ? 1U + (x / 90U) % 3U : 0U);
				else
					idx[y * cases[c].w + x] = (uint8_t)(((x / 6U) % 5U == 0 && y > 20 && y < 60) ? 1U + (x % 3U) : 0U);
			}
		}
		bd.idx = idx;
		bd.aw = cases[c].w;
		bd.ah = cases[c].h;
		bd.ax = 0;
		bd.ay = cases[c].y;
		bd.colors = 0x3210;
		bd.contrast = 0xFFF0;
		bd.mode = 0;
		bd.forced = 0;
		bd.stop_delay = 0;
		n = build_spu(&sp, &bd);
		g = sp.d;
		if (sdk_subpic_parse_dvd(g, n, 720, 576, &u) != SDK_SUBPIC_OK) {
			printf("  %-20s: unit did not parse\n", cases[c].name);
			continue;
		}
		for (i = 0; i < 20; i++) {
			double t0 = now_ms(), t;

			(void)sdk_subpic_decode(g, n, &u.states[0], bits, rows, &surf);
			t = now_ms() - t0;
			if (t < best_dec)
				best_dec = t;
		}
		sdk_subpic_blend_init(&b, &surf, &u.states[0], clut,
		                      cases[c].menu ? &hl : 0, 720, 576, 720, 576);
		for (i = 0; i < 20; i++) {
			uint32_t first, end, ty;
			double t0 = now_ms(), t;

			if (sdk_subpic_blend_rows(&b, &first, &end))
				for (ty = first; ty < end; ty++)
					sdk_subpic_blend_yuy2_row(&b, ty, yuy2 + (size_t)ty * 1440U);
			t = now_ms() - t0;
			if (t < best_y)
				best_y = t;
			t0 = now_ms();
			if (sdk_subpic_blend_rows(&b, &first, &end))
				for (ty = first; ty < end; ty++)
					sdk_subpic_blend_ycc_row(&b, ty, py + (size_t)ty * 720U,
					                         pcb + (size_t)ty * 720U,
					                         pcr + (size_t)ty * 720U);
			t = now_ms() - t0;
			if (t < best_p)
				best_p = t;
		}
		printf("  %-16s decode %6.3f ms   YUY2 blend %6.3f ms   planar blend %6.3f ms\n",
		       cases[c].name, best_dec, best_y, best_p);
		/* the same unit onto a half-D1 output, nearest against filtered */
		{
			double ny, np, fy, fp;

			sdk_subpic_blend_init(&b, &surf, &u.states[0], clut,
			                      cases[c].menu ? &hl : 0, 720, 576, 352, 288);
			ny = bench_rows(&b, 0, yuy2, py, pcb, pcr);
			np = bench_rows(&b, 1, yuy2, py, pcb, pcr);
			b.filter = 1;
			fy = bench_rows(&b, 0, yuy2, py, pcb, pcr);
			fp = bench_rows(&b, 1, yuy2, py, pcb, pcr);
			printf("  %-16s onto 352x288: nearest YUY2 %6.3f ms planar %6.3f ms   filtered YUY2 %6.3f ms planar %6.3f ms\n",
			       cases[c].name, ny, np, fy, fp);
		}
	}
}

int main(int argc, char **argv)
{
	test_pts_words();
	test_colours();
	test_parse_units();
	test_parse_malformed();
	test_select_timing();
	test_select_latch();
	test_select_forced();
	test_supersede();
	test_clut_timeline();
	test_highlight_timeline();
	test_decode_random();
	test_decode_fields();
	test_decode_bounds();
	test_blend_exact();
	test_blend_highlight();
	test_blend_scaling();
	test_blend_guard();
	test_index8();
	test_blend_random();
	test_index8_random();
	test_filter_random();
	test_filter_index8_random();
	test_filter_two_to_one();
	test_filter_half_d1();
	test_filter_rows();
	test_filter_stroke();
	test_filter_bound();
	test_filter_highlight();
	test_filter_yuy2_pair();
	test_filter_single_footprint();
	test_filter_identity();
	test_filter_odd_width();
	test_filter_extreme();
	test_filter_quantised_away();
	CHECK(ref_axis_bad == 0);
	CHECK(ref_over32 == 0);
	if (argc > 1 && strcmp(argv[1], "--bench") == 0)
		bench();
	if (failures != 0) {
		printf("media_subpicture_test: %d failure(s) of %d checks\n", failures,
		       checks);
		return 1;
	}
	printf("media_subpicture_test: %d checks passed\n", checks);
	return 0;
}
