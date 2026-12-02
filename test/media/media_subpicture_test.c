/*
 * Subpicture engine: SPU and INDEX8 units, colours, timelines and selection,
 * RLE decode and the two blend kernels.
 *
 * The reference below follows the header's description one pixel at a time:
 * an RLE encoder that builds units from index rasters, a full-frame blend that
 * looks at every target pixel and knows nothing of extents or row ranges, and
 * its own colour arithmetic. It shares the specification with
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

struct picture {
	unsigned w, h;
	uint8_t yuy2[MAXW * 2 * MAXH];
	uint8_t py[MAXW * MAXH], pcb[MAXW * MAXH], pcr[MAXW * MAXH];
};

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

/* Runs both kernels over a copy of `pic` for every row the blend names, and
 * the reference over the whole picture; the three must agree everywhere. */
static void compare_blend(const struct SDKSubpicBlend *b, const struct rspec *r,
	                      const struct picture *pic, unsigned tw, unsigned th)
{
	static struct picture a, want;
	uint32_t first = 0, end = 0, ty;
	int any = sdk_subpic_blend_rows(b, &first, &end);

	a = *pic;
	want = *pic;
	ref_blend_yuy2(r, tw, th, want.yuy2);
	ref_blend_planes(r, tw, th, want.py, want.pcb, want.pcr);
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
}

/* Builds a spec and a decoded blend from a raster and parameters, then
 * compares. */
static void blend_case(const uint8_t *idx, unsigned aw, unsigned ah,
	                   unsigned ax, unsigned ay, unsigned colors,
	                   unsigned contrast, int hl_on, struct SDKSubpicHighlight hl,
	                   unsigned rw, unsigned rh, unsigned tw, unsigned th,
	                   int mode, int flat)
{
	static struct rspec r;
	static struct picture pic;
	struct build bd = { idx, aw, ah, ax, ay, colors, contrast, mode, 0, 0 };
	struct spu s;
	struct SDKSubpicUnit u;
	struct SDKSubpicSurface surf;
	struct SDKSubpicBlend b;
	struct SDKSubpicColor clut[16];
	uint32_t n = build_spu(&s, &bd);
	uint8_t *g = guarded(s.d, n);
	uint8_t *bits = guarded(0, sdk_subpic_map_bytes(aw, ah));
	struct SDKSubpicExtent *rows =
	    (struct SDKSubpicExtent *)guarded(0, ah * sizeof(*rows));
	unsigned i;

	memset(&r, 0, sizeof(r));
	for (i = 0; i < 16; i++) {
		struct rcol c = ref_ycc(rnd(256), rnd(256), rnd(256));

		r.clut[i] = c;
		clut[i] = to_color(c);
	}
	r.rw = rw;
	r.rh = rh;
	r.ax = ax;
	r.ay = ay;
	r.aw = aw;
	r.ah = ah;
	r.idx = (uint8_t *)idx;
	r.colors = colors;
	r.contrast = contrast;
	if (hl_on) {
		r.hl = 1;
		r.hx0 = hl.x0;
		r.hx1 = hl.x1;
		r.hy0 = hl.y0;
		r.hy1 = hl.y1;
		r.colcon = hl.colcon;
	}
	CHECK(sdk_subpic_parse_dvd(g, n, rw, rh, &u) == SDK_SUBPIC_OK);
	CHECK(sdk_subpic_decode(g, n, &u.states[0], bits, rows, &surf) == SDK_SUBPIC_OK);
	sdk_subpic_blend_init(&b, &surf, &u.states[0], clut, hl_on ? &hl : 0, rw, rh,
	                      tw, th);
	fill_picture(&pic, tw, th, flat);
	compare_blend(&b, &r, &pic, tw, th);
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
		           rh, tw, th, (int)mode, (int)rnd(2));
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
