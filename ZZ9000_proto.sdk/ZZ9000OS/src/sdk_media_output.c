/*
 * Shared-buffer output of a media session. See sdk_media_output.h.
 *
 * The conversion is specified in sdk/docs/zz9k-media-output.md: the scaler
 * works per axis on the three planes (vertical pass into a row, horizontal
 * pass into the output width), the colour matrix is BT.601 limited range with
 * the constants the overlay compositor uses, and the quantiser adds a 4x4
 * Bayer threshold per channel. Tables are cached across pictures keyed by the
 * geometry and format, so a picture costs the per-pixel work only.
 *
 * On ARM with NEON the two-tap passes of the scaler and the RGB565/RGB555
 * row conversion use NEON kernels, bit-exact with the scalar loops, which
 * stay as the tail handling, as the path for everything the kernels do not
 * cover and as the only path in builds without NEON (the host tests). An RGB
 * output as wide as the source, the usual video case, upsamples the chroma
 * inside the conversion pass. test/media_neon/run.sh compares both builds
 * under qemu-arm.
 *
 * Core 1 is the only caller at run time, so the scratch below is static and
 * unlocked. The host tests call it from one thread.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdk_media_output.h"

#include <string.h>

/* SDK_MEDIA_OUTPUT_NO_NEON builds the scalar reference on ARM, for the
 * comparison test. */
#if (defined(__ARM_NEON) || defined(__ARM_NEON__)) && \
	!defined(SDK_MEDIA_OUTPUT_NO_NEON)
#include <arm_neon.h>
#define OUTPUT_NEON 1
#endif

#define MAX_W SDK_MEDIA_OUTPUT_MAX_WIDTH
#define MAX_H SDK_MEDIA_OUTPUT_MAX_HEIGHT
#define MAX_CHROMA_W ((SDK_MEDIA_OUTPUT_MAX_SOURCE_WIDTH + 1U) / 2U)

static const uint8_t bayer4[4][4] = {
	{ 0U, 8U, 2U, 10U },
	{ 12U, 4U, 14U, 6U },
	{ 3U, 11U, 1U, 9U },
	{ 15U, 7U, 13U, 5U },
};

/* Cube geometry of the fixed palettes. Colour i of a cube palette is
 * (r * lg + g) * lb + b with r < lr, g < lg, b < lb; a gray palette has
 * 1 << depth levels. */
struct fixed_dims {
	uint8_t lr;
	uint8_t lg;
	uint8_t lb;
	uint8_t gray;
};

static const struct fixed_dims fixed_dims[9] = {
	{ 0U, 0U, 0U, 0U },
	{ 2U, 2U, 2U, 1U },
	{ 4U, 4U, 4U, 1U },
	{ 2U, 2U, 2U, 0U },
	{ 2U, 4U, 2U, 0U },
	{ 4U, 4U, 2U, 0U },
	{ 4U, 4U, 4U, 0U },
	{ 5U, 5U, 5U, 0U },
	{ 6U, 7U, 6U, 0U },
};

/* Bayer amplitude of a host palette, one cube step of an equivalent cube. */
static const uint8_t host_step[9] = {
	0U, 255U, 255U, 255U, 170U, 128U, 85U, 64U, 48U,
};

static uint32_t level_value(uint32_t i, uint32_t levels)
{
	if (levels <= 1U)
		return 0U;
	return (i * 255U + (levels - 1U) / 2U) / (levels - 1U);
}

uint32_t sdk_media_output_fixed_palette(uint32_t depth, uint32_t out[256])
{
	const struct fixed_dims *d;
	uint32_t i;
	uint32_t used;

	memset(out, 0, 256U * sizeof(out[0]));
	if (depth < 1U || depth > 8U)
		return 0U;
	d = &fixed_dims[depth];
	if (d->gray) {
		used = 1U << depth;
		for (i = 0U; i < used; i++) {
			uint32_t v = level_value(i, used);

			out[i] = (v << 16) | (v << 8) | v;
		}
		return used;
	}
	used = (uint32_t)d->lr * d->lg * d->lb;
	for (i = 0U; i < used; i++) {
		uint32_t b = i % d->lb;
		uint32_t g = (i / d->lb) % d->lg;
		uint32_t r = i / ((uint32_t)d->lb * d->lg);

		out[i] = (level_value(r, d->lr) << 16) |
		         (level_value(g, d->lg) << 8) | level_value(b, d->lb);
	}
	return used;
}

static uint32_t row_bytes_for(uint32_t format, uint32_t width)
{
	if (format == SDK_SURFACE_FORMAT_INDEX8)
		return width;
	if (format == SDK_SURFACE_FORMAT_PLANAR)
		return (width + 7U) / 8U;
	return width * 2U;
}

uint16_t sdk_media_output_check(const struct SDKMediaOutputConfig *cfg,
	                            struct SDKMediaOutputLayout *layout)
{
	struct SDKMediaOutputLayout out;
	uint32_t flags;
	uint64_t picture;
	uint64_t span;

	if (!cfg || !layout)
		return SDK_STATUS_BAD_REQUEST;
	flags = cfg->flags;
	if ((flags & ~SDK_MEDIA_OUTPUT_FLAGS_KNOWN) != 0U ||
	    cfg->width == 0U || cfg->width > SDK_MEDIA_OUTPUT_MAX_WIDTH ||
	    cfg->height == 0U || cfg->height > SDK_MEDIA_OUTPUT_MAX_HEIGHT ||
	    (cfg->buffer_offset & 3U) != 0U || (cfg->slot_stride & 3U) != 0U)
		return SDK_STATUS_BAD_REQUEST;
	if ((flags & SDK_MEDIA_OUTPUT_DITHER_ORDERED) != 0U &&
	    (flags & SDK_MEDIA_OUTPUT_DITHER_DIFFUSION) != 0U)
		return SDK_STATUS_BAD_REQUEST;

	memset(&out, 0, sizeof(out));
	switch (cfg->format) {
	case SDK_SURFACE_FORMAT_INDEX8:
	case SDK_SURFACE_FORMAT_PLANAR:
		out.depth = flags & SDK_MEDIA_OUTPUT_DEPTH_MASK;
		if (out.depth == 0U)
			out.depth = 8U;
		if (out.depth > 8U)
			return SDK_STATUS_BAD_REQUEST;
		if (cfg->format == SDK_SURFACE_FORMAT_INDEX8 &&
		    (flags & SDK_MEDIA_OUTPUT_PLANAR_INTERLEAVED) != 0U)
			return SDK_STATUS_BAD_REQUEST;
		break;
	case SDK_SURFACE_FORMAT_RGB565:
	case SDK_SURFACE_FORMAT_RGB555:
		if ((flags & (SDK_MEDIA_OUTPUT_DEPTH_MASK |
		              SDK_MEDIA_OUTPUT_PLANAR_INTERLEAVED |
		              SDK_MEDIA_OUTPUT_PALETTE_HOST)) != 0U)
			return SDK_STATUS_BAD_REQUEST;
		break;
	default:
		return SDK_STATUS_UNSUPPORTED;
	}
	if ((flags & SDK_MEDIA_OUTPUT_DITHER_DIFFUSION) != 0U)
		return SDK_STATUS_UNSUPPORTED;

	out.row_bytes = row_bytes_for(cfg->format, cfg->width);
	if (cfg->pitch < out.row_bytes)
		return SDK_STATUS_BAD_REQUEST;
	picture = (uint64_t)cfg->pitch * cfg->height;
	if (cfg->format == SDK_SURFACE_FORMAT_PLANAR)
		picture *= out.depth;
	out.slots = cfg->slot_stride != 0U ? 2U : 1U;
	span = picture;
	if (out.slots == 2U) {
		if (cfg->slot_stride < picture)
			return SDK_STATUS_BAD_REQUEST;
		span += cfg->slot_stride;
	}
	if (span > 0xffffffffU)
		return SDK_STATUS_BAD_REQUEST;
	out.picture_bytes = (uint32_t)picture;
	out.span_bytes = (uint32_t)span;
	*layout = out;
	return SDK_STATUS_OK;
}

uint32_t sdk_media_output_job_bytes(const struct SDKMediaOutputJob *job)
{
	uint32_t bytes = job->pitch * job->height;

	if (job->format == SDK_SURFACE_FORMAT_PLANAR)
		bytes *= job->depth;
	return bytes;
}

/* ---- scratch and caches --------------------------------------------- */

struct tap2 {
	uint16_t i0;
	uint16_t i1;
	uint16_t w;
	uint16_t pad;
};

/* One horizontal pass. Either two taps per output pixel (nearest and
 * bilinear: out = lerp(src[i0], src[i1], w / 256)) or an area average over
 * count[x] source pixels starting at first[x]. */
struct hplan {
	union {
		struct tap2 tap[MAX_W];
		struct {
			uint16_t first[MAX_W];
			uint16_t count[MAX_W];
			uint16_t weight[2U * MAX_W];
		} area;
	} u;
	uint32_t r24;
	uint8_t area;
	uint8_t identity;
};

static struct {
	uint32_t sw, sh, dw, dh;
	uint8_t nearest;
	uint8_t valid;
	struct hplan luma;
	struct hplan chroma;
	/* The vertical taps of each output row, for the axes that do not take
	 * the area average. tap_at() divides in 64 bits, which the Cortex-A9
	 * does in software: too slow to repeat for every row of every picture. */
	struct tap2 vluma[MAX_H];
	struct tap2 vchroma[MAX_H];
} plan;

static struct {
	uint32_t format, depth;
	uint8_t dither, host;
	uint8_t valid;
	uint16_t table[3][17][256];
} quant;

static struct {
	uint8_t pal[SDK_MEDIA_OUTPUT_PALETTE_BYTES];
	uint32_t depth;
	uint8_t valid;
	uint8_t lut[32768];
} inverse;

static struct {
	uint8_t vy[MAX_W];
	/* a chroma row starts at [1]: room for a repeated sample on each side */
	uint8_t vcb[MAX_CHROMA_W + 2U];
	uint8_t vcr[MAX_CHROMA_W + 2U];
	uint8_t hy[MAX_W];
	uint8_t hcb[MAX_W];
	uint8_t hcr[MAX_W];
	uint8_t index[MAX_W + 8U];
	uint32_t acc[MAX_W];
} row;

/* ---- scaler ---------------------------------------------------------- */

static uint32_t plane_size(uint32_t luma, int chroma)
{
	return chroma ? (luma + 1U) / 2U : luma;
}

static int use_area(uint32_t luma_src, uint32_t dst, int nearest)
{
	return !nearest && luma_src >= 2U * dst;
}

/* Two-tap position of output index i on an axis whose luma size is `sl`,
 * scaled to `d` output pixels. `chroma` selects the half-size chroma plane,
 * whose samples sit between pairs of luma pixels. */
static void tap_at(struct tap2 *t, uint32_t i, uint32_t sl, uint32_t d,
	               int chroma, int nearest)
{
	uint32_t size = plane_size(sl, chroma);
	int64_t pos;

	if (nearest) {
		uint32_t at = ((2U * i + 1U) * sl) / (2U * d);

		if (chroma)
			at >>= 1;
		if (at >= size)
			at = size - 1U;
		t->i0 = (uint16_t)at;
		t->i1 = (uint16_t)at;
		t->w = 0U;
		return;
	}
	pos = (int64_t)((((uint64_t)(2U * i + 1U) * sl) << (chroma ? 14 : 15)) /
	                d) - 32768;
	if (pos < 0 || size == 1U) {
		t->i0 = 0U;
		t->i1 = 0U;
		t->w = 0U;
		return;
	}
	if ((uint64_t)(pos >> 16) >= size - 1U) {
		t->i0 = (uint16_t)(size - 1U);
		t->i1 = (uint16_t)(size - 1U);
		t->w = 0U;
		return;
	}
	t->i0 = (uint16_t)(pos >> 16);
	t->i1 = (uint16_t)(t->i0 + 1U);
	t->w = (uint16_t)((pos >> 8) & 255);
}

static uint32_t reciprocal24(uint32_t size)
{
	return (uint32_t)(((1ULL << 24) + size / 2U) / size);
}

static uint8_t area_round(uint32_t sum, uint32_t r24)
{
	return (uint8_t)(((uint64_t)sum * r24 + (1ULL << 23)) >> 24);
}

static void build_hplan(struct hplan *p, uint32_t sl, uint32_t d, int chroma,
	                    int nearest)
{
	uint32_t size = plane_size(sl, chroma);
	uint32_t x;

	/* At exactly twice the output size a chroma plane already has it. Every
	 * average would be of one sample, and the two-tap positions are the
	 * samples themselves, so the pass is skipped. */
	p->area = (uint8_t)(use_area(sl, d, nearest) && size != d);
	p->identity = 0U;
	if (p->area) {
		uint32_t total = 0U;

		p->r24 = reciprocal24(size);
		for (x = 0U; x < d; x++) {
			uint32_t s0 = x * size;
			uint32_t s1 = s0 + size;
			uint32_t j0 = s0 / d;
			uint32_t j1 = (s1 + d - 1U) / d;
			uint32_t j;

			if (j1 > size)
				j1 = size;
			p->u.area.first[x] = (uint16_t)j0;
			p->u.area.count[x] = (uint16_t)(j1 - j0);
			for (j = j0; j < j1; j++) {
				uint32_t lo = j * d > s0 ? j * d : s0;
				uint32_t hi = (j + 1U) * d < s1 ? (j + 1U) * d : s1;

				p->u.area.weight[total++] = (uint16_t)(hi - lo);
			}
		}
		return;
	}
	for (x = 0U; x < d; x++)
		tap_at(&p->u.tap[x], x, sl, d, chroma, nearest);
	p->identity = 1U;
	for (x = 0U; x < d; x++) {
		if (p->u.tap[x].i0 != x || p->u.tap[x].w != 0U) {
			p->identity = 0U;
			break;
		}
	}
}

static void ensure_plan(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh,
	                    int nearest)
{
	if (plan.valid && plan.sw == sw && plan.sh == sh && plan.dw == dw &&
	    plan.dh == dh && plan.nearest == (uint8_t)nearest)
		return;
	build_hplan(&plan.luma, sw, dw, 0, nearest);
	build_hplan(&plan.chroma, sw, dw, 1, nearest);
	for (uint32_t y = 0U; y < dh; y++) {
		tap_at(&plan.vluma[y], y, sh, dh, 0, nearest);
		tap_at(&plan.vchroma[y], y, sh, dh, 1, nearest);
	}
	plan.sw = sw;
	plan.sh = sh;
	plan.dw = dw;
	plan.dh = dh;
	plan.nearest = (uint8_t)nearest;
	plan.valid = 1U;
}

#ifdef OUTPUT_NEON
/* The blend of two source rows, sixteen pixels at a time, for w in 1..255.
 * Returns the number of pixels written; the caller finishes the rest. */
static uint32_t blend_rows_neon(uint8_t *dst, const uint8_t *a,
	                            const uint8_t *b, uint32_t w, uint32_t n)
{
	const uint8x8_t wa = vdup_n_u8((uint8_t)(256U - w));
	const uint8x8_t wb = vdup_n_u8((uint8_t)w);
	uint32_t x;

	for (x = 0U; x + 16U <= n; x += 16U) {
		uint8x16_t va = vld1q_u8(a + x);
		uint8x16_t vb = vld1q_u8(b + x);
		uint16x8_t lo = vmull_u8(vget_low_u8(va), wa);
		uint16x8_t hi = vmull_u8(vget_high_u8(va), wa);

		lo = vmlal_u8(lo, vget_low_u8(vb), wb);
		hi = vmlal_u8(hi, vget_high_u8(vb), wb);
		vst1q_u8(dst + x, vcombine_u8(vrshrn_n_u16(lo, 8),
		                              vrshrn_n_u16(hi, 8)));
	}
	return x;
}

/* The two-tap horizontal pass, eight output pixels at a time. The taps of a
 * block are gathered from a 16-byte window of the source row, which covers
 * every bilinear ratio (an axis that shrinks by two or more takes the area
 * path instead). The window never leaves the `size` pixels of the row.
 * Returns the number of pixels written: it stops at the first block whose
 * taps do not fit a window (point sampling of a strong shrink) and writes
 * nothing for a row narrower than the window. */
static uint32_t horizontal_taps_neon(const struct tap2 *tap,
	                                 const uint8_t *src, uint32_t size,
	                                 uint8_t *dst, uint32_t dw)
{
	uint32_t x;

	if (size < 16U)
		return 0U;
	for (x = 0U; x + 8U <= dw; x += 8U) {
		uint32_t base = tap[x].i0;
		uint16x8x4_t t; /* i0, i1, w, pad */
		uint16x8_t first, sum;
		uint8x8x2_t window;
		uint8x8_t a, b, w;

		if (base > size - 16U)
			base = size - 16U;
		if ((uint32_t)tap[x + 7U].i1 - base > 15U)
			break;
		t = vld4q_u16(&tap[x].i0);
		first = vdupq_n_u16((uint16_t)base);
		window.val[0] = vld1_u8(src + base);
		window.val[1] = vld1_u8(src + base + 8U);
		a = vtbl2_u8(window, vmovn_u16(vsubq_u16(t.val[0], first)));
		b = vtbl2_u8(window, vmovn_u16(vsubq_u16(t.val[1], first)));
		w = vmovn_u16(t.val[2]);
		/* a * (256 - w) + b * w; the steps may wrap, the result fits */
		sum = vshll_n_u8(a, 8);
		sum = vmlsl_u8(sum, a, w);
		sum = vmlal_u8(sum, b, w);
		vst1_u8(dst + x, vrshrn_n_u16(sum, 8));
	}
	return x;
}
#endif

/* The row of a plane that output row y reads: a source row when it needs no
 * blending, else `tmp` holding the vertical pass. */
static const uint8_t *vertical_row(const uint8_t *src, uint32_t pitch,
	                               uint32_t width, uint32_t sl_height,
	                               uint32_t dh, uint32_t y, int chroma,
	                               int nearest, uint8_t *tmp)
{
	uint32_t ph = plane_size(sl_height, chroma);
	uint32_t x;

	/* A plane of the output height is not averaged: see build_hplan(). */
	if (use_area(sl_height, dh, nearest) && ph != dh) {
		uint32_t s0 = y * ph;
		uint32_t s1 = s0 + ph;
		uint32_t j0 = s0 / dh;
		uint32_t j1 = (s1 + dh - 1U) / dh;
		uint32_t r24 = reciprocal24(ph);
		uint32_t j;

		if (j1 > ph)
			j1 = ph;
		memset(row.acc, 0, width * sizeof(row.acc[0]));
		for (j = j0; j < j1; j++) {
			uint32_t lo = j * dh > s0 ? j * dh : s0;
			uint32_t hi = (j + 1U) * dh < s1 ? (j + 1U) * dh : s1;
			uint32_t w = hi - lo;
			const uint8_t *r = src + (size_t)j * pitch;

			for (x = 0U; x < width; x++)
				row.acc[x] += w * r[x];
		}
		for (x = 0U; x < width; x++)
			tmp[x] = area_round(row.acc[x], r24);
		return tmp;
	} else {
		const struct tap2 *t = chroma ? &plan.vchroma[y] : &plan.vluma[y];
		const uint8_t *a = src + (size_t)t->i0 * pitch;
		const uint8_t *b;

		if (t->w == 0U)
			return a;
		b = src + (size_t)t->i1 * pitch;
		x = 0U;
#ifdef OUTPUT_NEON
		x = blend_rows_neon(tmp, a, b, t->w, width);
#endif
		for (; x < width; x++)
			tmp[x] = (uint8_t)((a[x] * (256U - t->w) + b[x] * t->w + 128U) >> 8);
		return tmp;
	}
}

/* `size` is the number of pixels in the source row. */
static void horizontal_row(const struct hplan *p, const uint8_t *src,
	                       uint32_t size, uint8_t *dst, uint32_t dw)
{
	uint32_t x;

	if (p->area) {
		const uint16_t *weight = p->u.area.weight;

		for (x = 0U; x < dw; x++) {
			const uint8_t *s = src + p->u.area.first[x];
			uint32_t n = p->u.area.count[x];
			uint32_t sum = 0U;
			uint32_t k;

			for (k = 0U; k < n; k++)
				sum += (uint32_t)weight[k] * s[k];
			weight += n;
			dst[x] = area_round(sum, p->r24);
		}
		return;
	}
	x = 0U;
#ifdef OUTPUT_NEON
	x = horizontal_taps_neon(p->u.tap, src, size, dst, dw);
#else
	(void)size;
#endif
	for (; x < dw; x++) {
		const struct tap2 *t = &p->u.tap[x];
		uint32_t a = src[t->i0];
		uint32_t b = src[t->i1];

		dst[x] = (uint8_t)((a * (256U - t->w) + b * t->w + 128U) >> 8);
	}
}

/* ---- quantiser ------------------------------------------------------- */

/* Level of value v on a channel of `levels` levels with Bayer threshold
 * (2 * t + 1) / 32: floor(v * (levels - 1) / 255 + (2t + 1) / 32), capped.
 * Row 16 is the plain rounding threshold of one half. */
static uint32_t level_for(uint32_t v, uint32_t levels, uint32_t row)
{
	uint32_t thr = row < 16U ? 2U * row + 1U : 16U;
	uint32_t q = (v * (levels - 1U) * 32U + thr * 255U) / (255U * 32U);

	return q > levels - 1U ? levels - 1U : q;
}

static void build_quant(uint32_t format, uint32_t depth, int dither, int host)
{
	static const uint32_t shift565[3] = { 11U, 5U, 0U };
	static const uint32_t shift555[3] = { 10U, 5U, 0U };
	static const uint32_t shift_cell[3] = { 10U, 5U, 0U };
	uint32_t ch, r, v;

	if (quant.valid && quant.format == format && quant.depth == depth &&
	    quant.dither == (uint8_t)dither && quant.host == (uint8_t)host)
		return;
	for (ch = 0U; ch < 3U; ch++) {
		for (r = 0U; r < 17U; r++) {
			for (v = 0U; v < 256U; v++) {
				uint32_t entry;

				if (format == SDK_SURFACE_FORMAT_RGB565) {
					entry = level_for(v, ch == 1U ? 64U : 32U, r)
					        << shift565[ch];
				} else if (format == SDK_SURFACE_FORMAT_RGB555) {
					entry = level_for(v, 32U, r) << shift555[ch];
				} else if (host) {
					int32_t off = r < 16U
						? ((2 * (int32_t)r - 15) *
						   (int32_t)host_step[depth]) / 32 : 0;
					int32_t w = (int32_t)v + off;
					uint32_t cell;

					w = w < 0 ? 0 : w > 255 ? 255 : w;
					cell = ((uint32_t)w * 31U + 127U) / 255U;
					entry = cell << shift_cell[ch];
				} else {
					const struct fixed_dims *d = &fixed_dims[depth];

					if (d->gray) {
						entry = ch == 1U
							? level_for(v, 1U << depth, r) : 0U;
					} else {
						uint32_t levels = ch == 0U ? d->lr
							: ch == 1U ? d->lg : d->lb;
						uint32_t mult = ch == 0U
							? (uint32_t)d->lg * d->lb
							: ch == 1U ? d->lb : 1U;

						entry = level_for(v, levels, r) * mult;
					}
				}
				quant.table[ch][r][v] = (uint16_t)entry;
			}
		}
	}
	quant.format = format;
	quant.depth = depth;
	quant.dither = (uint8_t)dither;
	quant.host = (uint8_t)host;
	quant.valid = 1U;
}

/* Nearest palette entry (squared RGB distance, lowest index on a tie) for
 * every 5-5-5 cell, measured at the cell's replicated centre colour. */
static void build_inverse(const uint8_t *palette, uint32_t depth)
{
	uint8_t cc[32];
	uint32_t entries = depth >= 8U ? 256U : 1U << depth;
	uint32_t rg, i;

	if (inverse.valid && inverse.depth == depth &&
	    memcmp(inverse.pal, palette, entries * 4U) == 0)
		return;
	for (i = 0U; i < 32U; i++)
		cc[i] = (uint8_t)((i << 3) | (i >> 2));
	for (rg = 0U; rg < 1024U; rg++) {
		uint32_t best_d[32];
		uint8_t best[32];
		uint32_t p, b;

		for (b = 0U; b < 32U; b++) {
			best_d[b] = 0xffffffffU;
			best[b] = 0U;
		}
		for (p = 0U; p < entries; p++) {
			int32_t dr = (int32_t)cc[rg >> 5] - palette[p * 4U + 1U];
			int32_t dg = (int32_t)cc[rg & 31U] - palette[p * 4U + 2U];
			int32_t pb = palette[p * 4U + 3U];
			uint32_t base = (uint32_t)(dr * dr + dg * dg);

			for (b = 0U; b < 32U; b++) {
				int32_t db = (int32_t)cc[b] - pb;
				uint32_t d = base + (uint32_t)(db * db);

				if (d < best_d[b]) {
					best_d[b] = d;
					best[b] = (uint8_t)p;
				}
			}
		}
		memcpy(&inverse.lut[rg * 32U], best, 32U);
	}
	memcpy(inverse.pal, palette, entries * 4U);
	inverse.depth = depth;
	inverse.valid = 1U;
}

/* ---- per-row conversion ---------------------------------------------- */

static int32_t clamp8(int32_t v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

#define YUV_TO_RGB(Y, CB, CR, R, G, B) \
	do { \
		int32_t c_ = 298 * ((int32_t)(Y) - 16); \
		int32_t d_ = (int32_t)(CB) - 128; \
		int32_t e_ = (int32_t)(CR) - 128; \
		(R) = clamp8((c_ + 409 * e_ + 128) >> 8); \
		(G) = clamp8((c_ - 100 * d_ - 208 * e_ + 128) >> 8); \
		(B) = clamp8((c_ + 516 * d_ + 128) >> 8); \
	} while (0)

#define ROW_LOOP(STORE) \
	for (; x < w; x++) { \
		uint32_t k_ = x & 3U; \
		int32_t r_, g_, b_; \
		YUV_TO_RGB(yl[x], cbl[x], crl[x], r_, g_, b_); \
		STORE; \
	}

enum row_kind {
	ROW_CUBE,
	ROW_GRAY,
	ROW_HOST,
	ROW_RGB,
};

#ifdef OUTPUT_NEON
/* The RGB kernels are inlined into loops that pass the format and the dither
 * flag as constants, for the common case at least, so that the tests on them
 * drop out and the constants stay in registers. */
#define NEON_INLINE static inline __attribute__((always_inline))

/* What the NEON RGB kernels need of a row besides its samples. */
struct rgb_neon {
	int16x4_t k;     /* 42, 103, 100, 48: see rgb_block_neon() */
	uint16x8_t bias; /* dither: floor(threshold * 255 / 32) by column */
};

static struct rgb_neon rgb_neon_setup(int dither, uint32_t y)
{
	static const int16_t matrix[4] = { 42, 103, 100, 48 };
	struct rgb_neon q;
	uint16_t phase[8];
	uint32_t k;

	for (k = 0U; k < 8U; k++) {
		uint32_t thr = dither ? 2U * bayer4[y & 3U][k & 3U] + 1U : 16U;

		phase[k] = (uint16_t)(thr * 255U / 32U);
	}
	q.k = vld1_s16(matrix);
	q.bias = vld1q_u16(phase);
	return q;
}

/* level_for() of eight values. `top` is levels - 1 and `bias` is
 * floor(threshold * 255 / 32), so the level is floor(m / 255) of
 * m = v * top + bias, which is (m + (m >> 8) + 1) >> 8 for m below 65535
 * and never exceeds `top`. */
static inline uint8x8_t level_neon(uint8x8_t v, uint8x8_t top, uint16x8_t bias)
{
	uint16x8_t m = vmlal_u8(bias, v, top);

	return vaddhn_u16(vsraq_n_u16(m, m, 8), vdupq_n_u16(1U));
}

/* One channel of eight pixels quantised to 5 or 6 bits, in the top bits of
 * 16; the packing drops what is below. Without dither level_for() rounds
 * v * (levels - 1) / 255, which is (v * 249 + 1014) >> 11 for 32 levels and
 * (v * 253 + 505) >> 10 for 64, for every v. */
NEON_INLINE uint16x8_t quantise_neon(const struct rgb_neon *q, int dither,
	                                 int six_bits, uint8x8_t v)
{
	if (dither) {
		uint8x8_t level = level_neon(v, vdup_n_u8(six_bits ? 63U : 31U),
		                             q->bias);

		level = six_bits ? vshl_n_u8(level, 2) : vshl_n_u8(level, 3);
		return vshll_n_u8(level, 8);
	}
	if (six_bits)
		return vmlal_u8(vdupq_n_u16(505U), v, vdup_n_u8(253U));
	return vmlal_u8(vdupq_n_u16(1014U), v, vdup_n_u8(249U));
}

/* YUV_TO_RGB of eight pixels, exact in 16-bit arithmetic, then the quantiser
 * and the big-endian words. 298 = 256 + 42, 409 = 512 - 103, 208 = 256 - 48
 * and 516 = 512 + 4: the multiples of 256 pass the >> 8 unchanged, and each
 * remainder with its rounding 128 stays within int16. */
NEON_INLINE void rgb_block_neon(const struct rgb_neon *q, int rgb565,
	                            int dither, uint8x8_t y, uint8x8_t cb,
	                            uint8x8_t cr, uint8_t *out)
{
	int16x8_t c = vreinterpretq_s16_u16(vsubl_u8(y, vdup_n_u8(16U)));
	int16x8_t d = vreinterpretq_s16_u16(vsubl_u8(cb, vdup_n_u8(128U)));
	int16x8_t e = vreinterpretq_s16_u16(vsubl_u8(cr, vdup_n_u8(128U)));
	int16x8_t c42 = vmulq_lane_s16(c, q->k, 0);
	uint8x8_t r, g, b;
	uint16x8_t word;

	r = vqmovun_s16(vrsraq_n_s16(vaddq_s16(c, vaddq_s16(e, e)),
	                             vmlsq_lane_s16(c42, e, q->k, 1), 8));
	g = vqmovun_s16(vrsraq_n_s16(
		vsubq_s16(c, e),
		vmlaq_lane_s16(vmlsq_lane_s16(c42, d, q->k, 2), e, q->k, 3), 8));
	b = vqmovun_s16(vrsraq_n_s16(vaddq_s16(c, vaddq_s16(d, d)),
	                             vaddq_s16(c42, vshlq_n_s16(d, 2)), 8));

	word = quantise_neon(q, dither, 0, r);
	if (rgb565)
		word = vsriq_n_u16(word, quantise_neon(q, dither, 1, g), 5);
	else
		word = vsriq_n_u16(vshrq_n_u16(word, 1),
		                   quantise_neon(q, dither, 0, g), 6);
	word = vsriq_n_u16(word, quantise_neon(q, dither, 0, b), 11);
	/* byte stores: the pitch need not be even */
	vst1q_u8(out, vrev16q_u8(vreinterpretq_u8_u16(word)));
}

NEON_INLINE uint32_t rgb_blocks_neon(const struct rgb_neon *q, int rgb565,
	                                 int dither, uint32_t w,
	                                 const uint8_t *yl, const uint8_t *cbl,
	                                 const uint8_t *crl, uint8_t *out)
{
	uint32_t x;

	for (x = 0U; x + 8U <= w; x += 8U)
		rgb_block_neon(q, rgb565, dither, vld1_u8(yl + x), vld1_u8(cbl + x),
		               vld1_u8(crl + x), out + 2U * x);
	return x;
}

/* An RGB565/RGB555 row from full-width Y, Cb and Cr rows. Returns the number
 * of pixels written, a multiple of eight; the caller finishes the row, with
 * the same dither phase. */
static uint32_t rgb_row_neon(uint32_t format, int dither, uint32_t y,
	                         uint32_t w, const uint8_t *yl,
	                         const uint8_t *cbl, const uint8_t *crl,
	                         uint8_t *out)
{
	const struct rgb_neon q = rgb_neon_setup(dither, y);
	const int rgb565 = format == SDK_SURFACE_FORMAT_RGB565;

	if (rgb565 && !dither)
		return rgb_blocks_neon(&q, 1, 0, w, yl, cbl, crl, out);
	return rgb_blocks_neon(&q, rgb565, dither, w, yl, cbl, crl, out);
}

/* Chroma samples m .. m + 7 upsampled to the pixels 2m .. 2m + 15 with the
 * taps tap_at() gives an axis at its own size: pixel 2m is
 * (c[m - 1] + 3 c[m] + 2) >> 2 and pixel 2m + 1 is
 * (3 c[m] + c[m + 1] + 2) >> 2. `c` points at sample m; c[-1] to c[8] are
 * read. */
static inline uint8x8x2_t upsample_neon(const uint8_t *c)
{
	uint16x8_t three = vmull_u8(vld1_u8(c), vdup_n_u8(3U));

	return vzip_u8(vrshrn_n_u16(vaddw_u8(three, vld1_u8(c - 1)), 2),
	               vrshrn_n_u16(vaddw_u8(three, vld1_u8(c + 1)), 2));
}

/* Upsampling and conversion of a row, sixteen pixels at a time. `cb` and
 * `cr` are padded as convert_row_1to1() leaves them. Returns the number of
 * pixels written. */
NEON_INLINE uint32_t rgb_pairs_neon(const struct rgb_neon *q, int rgb565,
	                                int dither, uint32_t w,
	                                const uint8_t *yl, const uint8_t *cb,
	                                const uint8_t *cr, uint8_t *out)
{
	uint32_t x;

	for (x = 0U; x + 16U <= w; x += 16U) {
		uint8x8x2_t u = upsample_neon(cb + x / 2U);
		uint8x8x2_t v = upsample_neon(cr + x / 2U);

		rgb_block_neon(q, rgb565, dither, vld1_u8(yl + x), u.val[0], v.val[0],
		               out + 2U * x);
		rgb_block_neon(q, rgb565, dither, vld1_u8(yl + x + 8U), u.val[1],
		               v.val[1], out + 2U * x + 16U);
	}
	return x;
}

/* One pixel of upsample_neon(), for the end of a row. */
static uint8_t upsample_pixel(const uint8_t *c, uint32_t x)
{
	const uint8_t *m = c + (x >> 1);
	uint32_t other = (x & 1U) != 0U ? m[1] : m[-1];

	return (uint8_t)((3U * m[0] + other + 2U) >> 2);
}
#endif

static void convert_row(enum row_kind kind, int dither, uint32_t y,
	                    uint32_t w, const uint8_t *yl, const uint8_t *cbl,
	                    const uint8_t *crl, uint8_t *out)
{
	const uint16_t *tr[4];
	const uint16_t *tg[4];
	const uint16_t *tb[4];
	uint32_t k, x;

	for (k = 0U; k < 4U; k++) {
		uint32_t t = dither ? bayer4[y & 3U][k] : 16U;

		tr[k] = quant.table[0][t];
		tg[k] = quant.table[1][t];
		tb[k] = quant.table[2][t];
	}
	x = 0U;
	switch (kind) {
	case ROW_CUBE:
		ROW_LOOP(out[x] = (uint8_t)(tr[k_][r_] + tg[k_][g_] + tb[k_][b_]));
		break;
	case ROW_GRAY:
		ROW_LOOP(out[x] = (uint8_t)tg[k_][(77 * r_ + 150 * g_ + 29 * b_ + 128) >> 8]);
		break;
	case ROW_HOST:
		ROW_LOOP(out[x] = inverse.lut[tr[k_][r_] + tg[k_][g_] + tb[k_][b_]]);
		break;
	default:
#ifdef OUTPUT_NEON
		x = rgb_row_neon(quant.format, dither, y, w, yl, cbl, crl, out);
#endif
		ROW_LOOP({
			uint32_t v_ = (uint32_t)(tr[k_][r_] + tg[k_][g_] + tb[k_][b_]);

			out[2U * x] = (uint8_t)(v_ >> 8);
			out[2U * x + 1U] = (uint8_t)v_;
		});
		break;
	}
}

#ifdef OUTPUT_NEON
/* An RGB row as wide as the source, scaled bilinearly: chroma upsampling,
 * colour matrix, quantiser and store in one pass, sixteen pixels at a time,
 * in place of the tap plan and its rows. `vcb` and `vcr` are the row's
 * vertically scaled chroma, `cw` samples: a source row, or the scratch at
 * row.vcb + 1 and row.vcr + 1. */
static void convert_row_1to1(int dither, uint32_t y, uint32_t w, uint32_t cw,
	                         const uint8_t *yl, const uint8_t *vcb,
	                         const uint8_t *vcr, uint8_t *out)
{
	const struct rgb_neon q = rgb_neon_setup(dither, y);
	const int rgb565 = quant.format == SDK_SURFACE_FORMAT_RGB565;
	uint8_t *cb = row.vcb + 1;
	uint8_t *cr = row.vcr + 1;
	uint32_t x, i;

	if (vcb != cb)
		memcpy(cb, vcb, cw);
	if (vcr != cr)
		memcpy(cr, vcr, cw);
	/* the first and last samples repeat beyond the ends */
	row.vcb[0] = cb[0];
	row.vcr[0] = cr[0];
	cb[cw] = cb[cw - 1U];
	cr[cw] = cr[cw - 1U];
	if (rgb565 && !dither)
		x = rgb_pairs_neon(&q, 1, 0, w, yl, cb, cr, out);
	else
		x = rgb_pairs_neon(&q, rgb565, dither, w, yl, cb, cr, out);
	for (i = x; i < w; i++) {
		row.hcb[i] = upsample_pixel(cb, i);
		row.hcr[i] = upsample_pixel(cr, i);
	}
	/* x is a multiple of 16, so the dither phase of the tail holds */
	convert_row(ROW_RGB, dither, y, w - x, yl + x, row.hcb + x, row.hcr + x,
	            out + 2U * x);
}
#endif

/* Splits `w` indices (already padded with zeros to a multiple of 8) into
 * `depth` plane bytes per eight pixels, leftmost pixel in the top bit. */
static void pack_planes(const uint8_t *index, uint32_t w, uint32_t depth,
	                    uint8_t *const plane[8])
{
	uint32_t groups = (w + 7U) / 8U;
	uint32_t g, p;

	for (g = 0U; g < groups; g++) {
		const uint8_t *s = index + 8U * g;
		uint32_t x = ((uint32_t)s[0] << 24) | ((uint32_t)s[1] << 16) |
		             ((uint32_t)s[2] << 8) | s[3];
		uint32_t y = ((uint32_t)s[4] << 24) | ((uint32_t)s[5] << 16) |
		             ((uint32_t)s[6] << 8) | s[7];
		uint32_t t;

		/* 8x8 bit-matrix transpose (Hacker's Delight 7-3): afterwards
		 * byte 7 - p of the pair holds bit p of every index. */
		t = (x ^ (x >> 7)) & 0x00aa00aaU;
		x = x ^ t ^ (t << 7);
		t = (y ^ (y >> 7)) & 0x00aa00aaU;
		y = y ^ t ^ (t << 7);
		t = (x ^ (x >> 14)) & 0x0000ccccU;
		x = x ^ t ^ (t << 14);
		t = (y ^ (y >> 14)) & 0x0000ccccU;
		y = y ^ t ^ (t << 14);
		t = (x & 0xf0f0f0f0U) | ((y >> 4) & 0x0f0f0f0fU);
		y = ((x << 4) & 0xf0f0f0f0U) | (y & 0x0f0f0f0fU);
		x = t;
		for (p = 0U; p < depth; p++) {
			uint32_t b = 7U - p;
			uint32_t word = b < 4U ? x : y;

			plane[p][g] = (uint8_t)(word >> (8U * (3U - (b & 3U))));
		}
	}
}

uint16_t sdk_media_output_convert(const struct SDKMediaOutputJob *job,
	                              const struct SDKVideoDecodedFrame *frame,
	                              const uint8_t *palette,
	                              struct SDKMediaOutputLayer *layer)
{
	uint32_t sw, sh, dw, dh, cw, depth, y;
	uint32_t blend_first = 0U, blend_end = 0U;
	uint8_t *dst;
	int nearest, dither, host, planar, interleaved;
	enum row_kind kind;

	if (!job || !frame || job->dst_addr == 0U)
		return SDK_STATUS_BAD_REQUEST;
	sw = frame->width;
	sh = frame->height;
	dw = job->width;
	dh = job->height;
	cw = (sw + 1U) / 2U;
	if (sw == 0U || sh == 0U || sw > SDK_MEDIA_OUTPUT_MAX_SOURCE_WIDTH ||
	    dw == 0U || dh == 0U || dw > SDK_MEDIA_OUTPUT_MAX_WIDTH ||
	    dh > SDK_MEDIA_OUTPUT_MAX_HEIGHT || !frame->y || !frame->cb ||
	    !frame->cr || frame->y_pitch < sw || frame->chroma_pitch < cw)
		return SDK_STATUS_BAD_REQUEST;

	nearest = (job->flags & SDK_MEDIA_OUTPUT_SCALE_NEAREST) != 0U;
	dither = (job->flags & SDK_MEDIA_OUTPUT_DITHER_ORDERED) != 0U;
	host = (job->flags & SDK_MEDIA_OUTPUT_PALETTE_HOST) != 0U;
	depth = job->depth;
	planar = job->format == SDK_SURFACE_FORMAT_PLANAR;
	interleaved = (job->flags & SDK_MEDIA_OUTPUT_PLANAR_INTERLEAVED) != 0U;
	if (job->format == SDK_SURFACE_FORMAT_INDEX8 || planar) {
		if (depth < 1U || depth > 8U || (host && !palette))
			return SDK_STATUS_BAD_REQUEST;
		kind = host ? ROW_HOST
		            : fixed_dims[depth].gray ? ROW_GRAY : ROW_CUBE;
	} else if (job->format == SDK_SURFACE_FORMAT_RGB565 ||
	           job->format == SDK_SURFACE_FORMAT_RGB555) {
		host = 0;
		depth = 0U;
		kind = ROW_RGB;
	} else {
		return SDK_STATUS_BAD_REQUEST;
	}
	if (layer) {
		layer->blend_us = 0U;
		layer->drawn = 0U;
		if (layer->blend) {
			if (layer->blend->target_w != dw || layer->blend->target_h != dh)
				return SDK_STATUS_BAD_REQUEST;
			if (!sdk_subpic_blend_rows(layer->blend, &blend_first,
			                           &blend_end))
				blend_first = blend_end = 0U;
		}
	}
	dst = (uint8_t *)(uintptr_t)job->dst_addr;

	ensure_plan(sw, sh, dw, dh, nearest);
	build_quant(job->format, depth, dither, host);
	if (host)
		build_inverse(palette, depth);

	memset(&row.index[dw], 0, 8U);
	for (y = 0U; y < dh; y++) {
		const uint8_t *vy = vertical_row(frame->y, frame->y_pitch, sw, sh,
			dh, y, 0, nearest, row.vy);
		const uint8_t *vcb = vertical_row(frame->cb, frame->chroma_pitch,
			cw, sh, dh, y, 1, nearest, row.vcb + 1);
		const uint8_t *vcr = vertical_row(frame->cr, frame->chroma_pitch,
			cw, sh, dh, y, 1, nearest, row.vcr + 1);
		const uint8_t *yl = vy;
		const uint8_t *cbl = vcb;
		const uint8_t *crl = vcr;
		uint8_t *out;

#ifdef OUTPUT_NEON
		/* A row the subpicture blends takes the general path, which has
		 * the upsampled chroma rows the blend writes. */
		if (kind == ROW_RGB && dw == sw && !nearest &&
		    (y < blend_first || y >= blend_end)) {
			convert_row_1to1(dither, y, dw, cw, vy, vcb, vcr,
			                 dst + (size_t)y * job->pitch);
			continue;
		}
#endif
		if (!plan.luma.identity) {
			horizontal_row(&plan.luma, vy, sw, row.hy, dw);
			yl = row.hy;
		}
		if (!plan.chroma.identity) {
			horizontal_row(&plan.chroma, vcb, cw, row.hcb, dw);
			horizontal_row(&plan.chroma, vcr, cw, row.hcr, dw);
			cbl = row.hcb;
			crl = row.hcr;
		}
		if (y >= blend_first && y < blend_end) {
			uint32_t t0 = layer->now_us ? layer->now_us() : 0U;

			/* An identity plan hands back the decoder's own row (or the
			 * vertical pass scratch); the blend writes a copy. */
			if (yl != row.hy) {
				memcpy(row.hy, yl, dw);
				yl = row.hy;
			}
			if (cbl != row.hcb) {
				memcpy(row.hcb, cbl, dw);
				memcpy(row.hcr, crl, dw);
				cbl = row.hcb;
				crl = row.hcr;
			}
			if (sdk_subpic_blend_ycc_row(layer->blend, y, row.hy,
			                             row.hcb, row.hcr))
				layer->drawn = 1U;
			if (layer->now_us)
				layer->blend_us += layer->now_us() - t0;
		}
		if (planar) {
			uint8_t *plane[8];
			uint32_t p;

			convert_row(kind, dither, y, dw, yl, cbl, crl, row.index);
			for (p = 0U; p < depth; p++)
				plane[p] = dst + ((size_t)(interleaved
					? (size_t)y * depth + p
					: (size_t)p * job->height + y) * job->pitch);
			pack_planes(row.index, dw, depth, plane);
		} else {
			out = dst + (size_t)y * job->pitch;
			convert_row(kind, dither, y, dw, yl, cbl, crl, out);
		}
	}
	return SDK_STATUS_OK;
}
