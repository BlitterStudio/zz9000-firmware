/*
 * Core-0 subpicture layer manager: the SUBPICTURE commands, the unit queue,
 * fragments, pool ownership and status page 7, against the real card pool.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "card_pool.h"
#include "sdk_mailbox.h"
#include "sdk_media_layer.h"

static int checks;
static int failures;

#define CHECK(expr) do { \
	checks++; \
	if (!(expr)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

/* ---- platform seams of the card pool --------------------------------- */

int smp_cpu_id(void) { return 0; }
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t saved) { (void)saved; }
void smp_raw_spin_lock(volatile uint32_t *w) { *w = 1U; }
void smp_raw_spin_unlock(volatile uint32_t *w) { *w = 0U; }
int smp_raw_spin_try_lock(volatile uint32_t *w)
{
	if (*w != 0U)
		return 0;
	*w = 1U;
	return 1;
}

#define POOL_BASE 0x30000000U
#define POOL_SIZE 0x01000000U
#define SESSION 7U

#define FILLER_OWNER CARD_POOL_OWNER(CARD_POOL_CLASS_IMAGE, 1U)

static void pool_reset(void)
{
	card_pool_init(&card_pool);
	card_pool_add_range(&card_pool, POOL_BASE, POOL_BASE + POOL_SIZE, 0);
	card_pool_open_range(&card_pool, 0);
}

/* Fresh layer and pool. */
static void fresh(void)
{
	sdk_media_layer_reset();
	pool_reset();
}

static unsigned layer_blocks(void)
{
	unsigned i, n = 0;

	for (i = 0; i < card_pool.block_count; i++) {
		if (card_pool.blocks[i].owner == SDK_MEDIA_LAYER_OWNER)
			n++;
	}
	return n;
}

/* ---- command builders ------------------------------------------------- */

static struct SDKMediaLayer *mut(void)
{
	return (struct SDKMediaLayer *)sdk_media_layer_state();
}

static uint16_t config(uint32_t session, uint32_t source, uint32_t flags,
	                   uint32_t raster, uint32_t coded_w, uint32_t coded_h)
{
	uint32_t a[10] = { source, 0, flags, raster, 0, 0, 0, 0, 0, 0 };

	return sdk_media_layer_config(session, a, coded_w, coded_h);
}

static uint16_t config_host(uint32_t flags)
{
	return config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST, flags,
	              (720U << 16) | 576U, 352U, 288U);
}

static uint8_t clut_bytes[64];

static uint16_t clut(uint32_t hi, uint32_t lo)
{
	uint32_t a[10] = { 1, 0, hi, lo, 0, 0, 0, 0, 0, 0 };

	return sdk_media_layer_clut(SESSION, a, clut_bytes);
}

static uint16_t highlight(uint32_t xs, uint32_t xe, uint32_t ys, uint32_t ye,
	                      uint32_t colcon, uint32_t start_hi,
	                      uint32_t start_lo, uint32_t end_hi, uint32_t end_lo,
	                      uint32_t flags)
{
	uint32_t a[10] = { (xs << 16) | xe, (ys << 16) | ye, colcon, start_hi,
		               start_lo, end_hi, end_lo, flags, 0, 0 };

	return sdk_media_layer_highlight(SESSION, a);
}

static uint16_t clear(uint32_t session)
{
	uint32_t a[10] = { 0 };

	return sdk_media_layer_clear(session, a);
}

static void put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

/* A DVD SPU of `size` bytes (at least 64): a 16x4 display area at the raster
 * origin, shown from its first sequence, with placeholder RLE bytes after the
 * size and offset words. stop_units adds a second sequence with STP_DSP after
 * that many delay units. colcon adds a CHG_COLCON command. */
static uint8_t spu[70000];

static uint32_t make_spu(uint32_t size, unsigned forced, unsigned stop_units,
	                     int colcon)
{
	uint32_t s = size - 48U;
	uint32_t p = s + 4U;
	uint32_t seq1_len;

	memset(spu, 0, size);
	put16(spu, size);
	put16(spu + 2, s);
	spu[p++] = forced ? 0x00 : 0x01;
	spu[p++] = 0x03;
	put16(spu + p, 0x4321);
	p += 2;
	spu[p++] = 0x04;
	put16(spu + p, 0xFFFF);
	p += 2;
	spu[p++] = 0x05;	/* area x 0..15, y 0..3 */
	spu[p++] = 0x00;
	spu[p++] = 0x00;
	spu[p++] = 0x0F;
	spu[p++] = 0x00;
	spu[p++] = 0x00;
	spu[p++] = 0x03;
	spu[p++] = 0x06;	/* field offsets */
	put16(spu + p, 4);
	p += 2;
	put16(spu + p, 6);
	p += 2;
	if (colcon) {
		spu[p++] = 0x07;
		put16(spu + p, 2);
		p += 2;
	}
	spu[p++] = 0xFF;
	seq1_len = p - s;
	if (stop_units != 0U) {
		put16(spu + s + 2, s + seq1_len);
		put16(spu + s + seq1_len, stop_units);
		put16(spu + s + seq1_len + 2, s + seq1_len);
		spu[s + seq1_len + 4] = 0x02;
		spu[s + seq1_len + 5] = 0xFF;
	} else {
		put16(spu + s + 2, s);
	}
	return size;
}

static void unit_args(uint32_t a[10], uint32_t length, uint32_t pts_hi,
	                  uint32_t pts_lo, uint32_t offset, uint32_t flags)
{
	memset(a, 0, 10U * sizeof(a[0]));
	a[2] = length;
	a[3] = SDK_MEDIA_SUBPICTURE_FORMAT_DVD_SPU;
	a[4] = pts_hi;
	a[5] = pts_lo;
	a[8] = offset;
	a[9] = flags;
}

/* Sends one fragment of the unit in spu[]. */
static uint16_t send_spu(uint32_t offset, uint32_t length, uint32_t pts_lo,
	                     uint32_t flags)
{
	uint32_t a[10];

	unit_args(a, length, 0U, pts_lo, offset, flags);
	return sdk_media_layer_unit(SESSION, a, spu + offset);
}

/* A whole 100-byte unit. */
static uint16_t send_whole(uint32_t pts_lo, uint32_t flags, unsigned stop_units)
{
	make_spu(100U, 0U, stop_units, 0);
	return send_spu(0U, 100U, pts_lo, flags);
}

static uint8_t index8_buf[70000];

static uint16_t send_index8(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
	                        uint32_t offset, uint32_t length, uint32_t flags)
{
	uint32_t a[10] = { 0 };

	a[2] = length;
	a[3] = SDK_MEDIA_SUBPICTURE_FORMAT_INDEX8;
	a[4] = 0U;
	a[5] = 5000U;
	a[6] = (x << 16) | y;
	a[7] = (w << 16) | h;
	a[8] = offset;
	a[9] = flags;
	return sdk_media_layer_unit(SESSION, a, index8_buf + offset);
}

static void status(uint32_t session, uint32_t *flags, uint64_t v[4])
{
	sdk_media_layer_status(session, flags, v);
}

/* ---- tests ------------------------------------------------------------ */

static void test_config_clut_unit(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint32_t flags;
	uint64_t v[4];

	fresh();
	status(SESSION, &flags, v);
	CHECK(flags == 0U && v[0] == 0U && v[1] == 0U && v[2] == 0U &&
	      v[3] == 0U);

	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(l->session == SESSION && l->raster_w == 720U &&
	      l->raster_h == 576U);
	/* The map cache is allocated at CONFIG and nothing else is. */
	CHECK(layer_blocks() == 1U && l->map_addr != 0U);
	CHECK(l->map_bytes == SDK_MEDIA_LAYER_ROWS_OFFSET + 576U * 4U);

	/* A CLUT with a start and one for the next picture. */
	memset(clut_bytes, 0, sizeof(clut_bytes));
	clut_bytes[1] = 235;	/* entry 0: Y */
	CHECK(clut(0U, 9000U) == SDK_STATUS_OK);
	CHECK(l->clut.pending[0].used && !l->clut.active.used &&
	      l->clut.pending[0].start == 9000U);
	CHECK(clut(0xFFFFFFFFU, 0xFFFFFFFFU) == SDK_STATUS_OK);
	CHECK(l->clut.pending[0].used &&
	      l->clut.pending[0].start_kind == SDK_SUBPIC_START_NEXT &&
	      !l->clut.pending[1].used);

	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->n_units == 1U && !l->partial.active);
	CHECK(l->units[0].serial == 1U && l->units[0].start == 1000U &&
	      l->units[0].start_kind == SDK_SUBPIC_START_TIMED &&
	      l->units[0].n_states == 1U && l->units[0].states[0].w == 16U &&
	      l->units[0].states[0].h == 4U);
	CHECK(layer_blocks() == 2U);

	status(SESSION, &flags, v);
	CHECK(flags == SDK_MEDIA_SUBPICTURE_STATUS_CONFIGURED);
	CHECK(v[0] == ((uint64_t)1U << 32));
	CHECK(v[1] == SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES);
	CHECK(v[2] == 0U);
	CHECK(v[3] == (SDK_MEDIA_SUBPICTURE_SUPPORT_SOURCE_HOST |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_FORMAT_DVD_SPU |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8 |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_FORCED_ONLY |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_HOLD_LAST |
	               SDK_MEDIA_SUBPICTURE_SUPPORT_FILTER));
	CHECK(v[3] == 0x70302U);
	/* Another session sees nothing. */
	status(SESSION + 1U, &flags, v);
	CHECK(flags == 0U && v[0] == 0U && v[3] == 0U);
}

static void test_config_rules(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint32_t flags;
	uint64_t v[4];

	fresh();
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_STREAM, 0U, 0U, 352U,
	             288U) == SDK_STATUS_UNSUPPORTED);
	CHECK(l->session == 0U && layer_blocks() == 0U);
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_STREAM,
	             SDK_MEDIA_SUBPICTURE_FILTER, 0U, 352U, 288U) ==
	      SDK_STATUS_UNSUPPORTED);
	CHECK(l->session == 0U && layer_blocks() == 0U);
	status(SESSION, &flags, v);
	CHECK(flags == 0U && v[3] == 0U);

	/* Malformed words. */
	CHECK(config(SESSION, 3U, 0U, 0U, 352U, 288U) == SDK_STATUS_BAD_REQUEST);
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 8U, 0U, 352U,
	             288U) == SDK_STATUS_BAD_REQUEST);
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U, 720U << 16,
	             352U, 288U) == SDK_STATUS_BAD_REQUEST);
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U, 0U, 0U, 0U) ==
	      SDK_STATUS_BAD_REQUEST);
	{
		uint32_t a[10] = { 2, 0, 0, 0, 1, 0, 0, 0, 0, 0 };

		CHECK(sdk_media_layer_config(SESSION, a, 352U, 288U) ==
		      SDK_STATUS_BAD_REQUEST);
	}
	CHECK(l->session == 0U && layer_blocks() == 0U);

	/* A raster of 0 is the coded size; flags are kept. */
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST,
	             SDK_MEDIA_SUBPICTURE_FORCED_ONLY |
	             SDK_MEDIA_SUBPICTURE_HOLD_LAST, 0U, 352U, 288U) ==
	      SDK_STATUS_OK);
	CHECK(l->raster_w == 352U && l->raster_h == 288U && l->forced_only &&
	      l->hold_last);
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U,
	             (720U << 16) | 480U, 352U, 288U) == SDK_STATUS_OK);
	CHECK(l->raster_w == 720U && l->raster_h == 480U && !l->forced_only &&
	      !l->hold_last);
	CHECK(layer_blocks() == 1U);

	/* Source off drops everything and releases the pool. */
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(layer_blocks() == 2U);
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_OFF, 0U, 0U, 352U,
	             288U) == SDK_STATUS_OK);
	CHECK(l->session == 0U && l->n_units == 0U && layer_blocks() == 0U);
	status(SESSION, &flags, v);
	CHECK(flags == 0U && v[0] == 0U && v[3] == 0U);
}

static void test_before_config(void)
{
	fresh();
	CHECK(clut(0U, 1U) == SDK_STATUS_BAD_REQUEST);
	CHECK(highlight(0, 10, 0, 10, 0, 0U, 1U, 0xFFFFFFFFU, 0xFFFFFFFFU, 0U) ==
	      SDK_STATUS_BAD_REQUEST);
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(clear(SESSION) == SDK_STATUS_BAD_REQUEST);
	CHECK(layer_blocks() == 0U && sdk_media_layer_state()->session == 0U);
}

static void test_queue_full(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint32_t serials[4];
	unsigned i;
	unsigned blocks;

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	for (i = 0; i < 4U; i++)
		CHECK(send_whole(1000U * (i + 1U), 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->n_units == 4U);
	for (i = 0; i < 4U; i++)
		serials[i] = l->units[i].serial;
	blocks = layer_blocks();
	CHECK(blocks == 5U);

	/* The fifth has no slot: BUSY on its first fragment, nothing changed. */
	CHECK(send_whole(9000U, 0U, 0U) == SDK_STATUS_BUSY);
	CHECK(l->n_units == 4U && !l->partial.active && layer_blocks() == blocks);
	for (i = 0; i < 4U; i++)
		CHECK(l->units[i].serial == serials[i]);
	CHECK(l->received == 4U && l->dropped == 0U);

	/* CLEAR empties the queue and counts the units as dropped. */
	CHECK(clear(SESSION) == SDK_STATUS_OK);
	CHECK(l->n_units == 0U && layer_blocks() == 1U && l->dropped == 4U);
}

static void test_reclaim(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint32_t flags;
	uint64_t v[4];

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	/* Unit 1 stops 2 delay units (2048 ticks) after its start at 1000; the
	 * others show on. */
	CHECK(send_whole(1000U, 0U, 2U) == SDK_STATUS_OK);
	CHECK(send_whole(2000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(send_whole(3000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(send_whole(4000U, 0U, 0U) == SDK_STATUS_OK);
	/* No clock yet: nothing can be told to be over. */
	CHECK(send_whole(5000U, 0U, 0U) == SDK_STATUS_BUSY);
	/* Before the stop time: still showing. */
	sdk_media_layer_set_clock(1, 1000U + 2047U);
	CHECK(send_whole(5000U, 0U, 0U) == SDK_STATUS_BUSY);
	/* At the stop time the oldest stopped unit is reclaimed. */
	sdk_media_layer_set_clock(1, 1000U + 2048U);
	{
		uint32_t serial = l->units[0].serial;

		/* Even a reclaimable unit stays until the new one parses. */
		make_spu(100U, 0U, 0U, 0);
		spu[2] = 0xFF;
		CHECK(send_spu(0U, 50U, 5000U, 0U) == SDK_STATUS_OK);
		CHECK(l->n_units == 4U && l->partial.active && l->dropped == 0U &&
		      l->units[0].serial == serial && layer_blocks() == 6U);
		CHECK(send_spu(50U, 50U, 5000U, 0U) == SDK_STATUS_BAD_REQUEST);
		CHECK(l->n_units == 4U && !l->partial.active && l->dropped == 0U &&
		      l->units[0].serial == serial && layer_blocks() == 5U);

		/* If the clock jumps back during receipt, no unit can be evicted. */
		make_spu(100U, 0U, 0U, 0);
		CHECK(send_spu(0U, 50U, 5000U, 0U) == SDK_STATUS_OK);
		sdk_media_layer_set_clock(1, 2000U);
		CHECK(send_spu(50U, 50U, 5000U, 0U) == SDK_STATUS_BUSY);
		CHECK(l->n_units == 4U && !l->partial.active && l->dropped == 0U &&
		      l->units[0].serial == serial && layer_blocks() == 5U);
		sdk_media_layer_set_clock(1, 1000U + 2048U);
	}
	CHECK(send_whole(5000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->n_units == 4U && l->units[0].start == 2000U &&
	      l->units[3].start == 5000U &&
	      l->units[3].serial == l->units[2].serial + 1U);
	CHECK(layer_blocks() == 5U);
	CHECK(l->received == 5U && l->dropped == 1U);
	status(SESSION, &flags, v);
	CHECK((v[0] >> 32) == 5U && (uint32_t)v[2] == 1U);

	/* A superseded unit is a victim too, without any clock. */
	sdk_media_layer_set_clock(0, 0U);
	mut()->units[1].flags |= SDK_SUBPIC_UNIT_SUPERSEDED;
	CHECK(send_whole(6000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->n_units == 4U && l->units[0].start == 2000U &&
	      l->units[1].start == 4000U && l->units[3].start == 6000U);
	CHECK(layer_blocks() == 5U && l->dropped == 2U);
}

static void test_replace(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint32_t old_serial_last;
	unsigned i;

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	for (i = 0; i < 4U; i++)
		CHECK(send_whole(1000U * (i + 1U), 0U, 0U) == SDK_STATUS_OK);
	old_serial_last = l->units[3].serial;

	/* A replace-flagged unit needs no free slot; the old queue stays until
	 * its last fragment arrives. */
	make_spu(40000U, 0U, 0U, 0);
	CHECK(send_spu(0U, 16384U, 7000U, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) ==
	      SDK_STATUS_OK);
	CHECK(l->partial.active && l->n_units == 4U && l->dropped == 0U);
	CHECK(send_spu(16384U, 16384U, 7000U, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) ==
	      SDK_STATUS_OK);
	CHECK(l->n_units == 4U);
	CHECK(send_spu(32768U, 7232U, 7000U, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) ==
	      SDK_STATUS_OK);
	CHECK(!l->partial.active && l->n_units == 1U &&
	      l->units[0].start == 7000U && l->units[0].serial == old_serial_last + 1U);
	CHECK(l->dropped == 4U && l->received == 5U);
	CHECK(layer_blocks() == 2U);

	/* A replace unit that does not parse leaves the old queue alone. */
	for (i = 0; i < 3U; i++)
		CHECK(send_whole(8000U + 100U * i, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->n_units == 4U);
	{
		uint32_t serial[4];

		for (i = 0; i < 4U; i++)
			serial[i] = l->units[i].serial;
		make_spu(100U, 0U, 0U, 0);
		spu[2] = 0xFF;	/* the sequence table lies outside the unit */
		CHECK(send_spu(0U, 100U, 9000U, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) ==
		      SDK_STATUS_BAD_REQUEST);
		CHECK(l->n_units == 4U && !l->partial.active &&
		      layer_blocks() == 5U);
		for (i = 0; i < 4U; i++)
			CHECK(l->units[i].serial == serial[i]);
	}
	/* The same unit without the replace flag leaves the queue as well. */
	CHECK(clear(SESSION) == SDK_STATUS_OK);
	CHECK(send_whole(8000U, 0U, 0U) == SDK_STATUS_OK);
	make_spu(100U, 0U, 0U, 0);
	spu[2] = 0xFF;
	CHECK(send_spu(0U, 100U, 9000U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(l->n_units == 1U && l->units[0].start == 8000U &&
	      !l->partial.active && layer_blocks() == 2U);
}

static void test_fragments(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	make_spu(40960U, 0U, 0U, 0);

	/* 16 KiB windows (Zorro II), a 40 KiB unit. */
	CHECK(send_spu(0U, 16384U, 1000U, 0U) == SDK_STATUS_OK);
	CHECK(l->partial.active && l->n_units == 0U && l->partial.received == 16384U);
	CHECK(send_spu(16384U, 16384U, 1000U, 0U) == SDK_STATUS_OK);
	CHECK(l->partial.active && l->n_units == 0U);
	CHECK(send_spu(32768U, 8192U, 1000U, 0U) == SDK_STATUS_OK);
	CHECK(!l->partial.active && l->n_units == 1U && l->units[0].length == 40960U);
	/* The block holds the unit as sent. */
	CHECK(memcmp((const void *)(uintptr_t)mut()->unit_addr[0], spu, 40960U) == 0);
	CHECK(layer_blocks() == 2U);

	/* A fragment at a wrong offset answers BAD_REQUEST and drops the partial
	 * and its block; the queued unit stays. */
	CHECK(send_spu(0U, 16384U, 2000U, 0U) == SDK_STATUS_OK);
	CHECK(l->partial.active && layer_blocks() == 3U);
	CHECK(send_spu(20000U, 8192U, 2000U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(!l->partial.active && l->n_units == 1U && layer_blocks() == 2U);
	/* The continuation that was meant now has no unit to belong to. */
	CHECK(send_spu(16384U, 16384U, 2000U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(l->n_units == 1U);

	/* A fragment beyond 64 KiB, and one that runs past the unit's end. */
	CHECK(send_spu(0U, 16384U, 2000U, 0U) == SDK_STATUS_OK);
	{
		uint32_t a[10];

		unit_args(a, 65537U, 0U, 2000U, 16384U, 0U);
		CHECK(sdk_media_layer_unit(SESSION, a, spu) == SDK_STATUS_BAD_REQUEST);
	}
	CHECK(!l->partial.active && layer_blocks() == 2U);
	CHECK(send_spu(0U, 16384U, 2000U, 0U) == SDK_STATUS_OK);
	CHECK(send_spu(16384U, 30000U, 2000U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(!l->partial.active && l->n_units == 1U);
	/* A first fragment longer than the unit, and of length 0. */
	CHECK(send_spu(0U, 40961U, 2000U, 0U) == SDK_STATUS_BAD_REQUEST);
	{
		uint32_t a[10];

		unit_args(a, 0U, 0U, 2000U, 0U, 0U);
		CHECK(sdk_media_layer_unit(SESSION, a, spu) == SDK_STATUS_BAD_REQUEST);
	}
	CHECK(l->n_units == 1U && layer_blocks() == 2U);

	/* CLEAR in the middle of a unit drops the partial. */
	CHECK(send_spu(0U, 16384U, 2000U, 0U) == SDK_STATUS_OK);
	CHECK(l->partial.active);
	CHECK(clear(SESSION) == SDK_STATUS_OK);
	CHECK(!l->partial.active && l->n_units == 0U && layer_blocks() == 1U);
	CHECK(send_spu(16384U, 16384U, 2000U, 0U) == SDK_STATUS_BAD_REQUEST);

	/* A first fragment abandons the unit before it, and the partial of a
	 * refused fragment is dropped by the caller. */
	CHECK(send_spu(0U, 16384U, 2000U, 0U) == SDK_STATUS_OK);
	CHECK(send_spu(0U, 16384U, 3000U, 0U) == SDK_STATUS_OK);
	CHECK(l->partial.active && l->partial.start == 3000U &&
	      layer_blocks() == 2U);
	sdk_media_layer_drop_partial(SESSION);
	CHECK(!l->partial.active && layer_blocks() == 1U);

	/* The partial does not use one of the four slots. */
	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	{
		unsigned i;

		for (i = 0; i < 4U; i++)
			CHECK(send_whole(1000U * (i + 1U), 0U, 0U) == SDK_STATUS_OK);
	}
	make_spu(40960U, 0U, 0U, 0);
	CHECK(send_spu(0U, 16384U, 9000U, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) ==
	      SDK_STATUS_OK);
	CHECK(send_spu(0U, 16384U, 9000U, 0U) == SDK_STATUS_BUSY);
	CHECK(!l->partial.active && l->n_units == 4U);
}

static void test_unit_words(void)
{
	uint32_t a[10];

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	make_spu(100U, 0U, 0U, 0);
	/* Unknown flag, unknown format, PTS hi with other bits, words that are
	 * only for INDEX8, a size word that cannot be a unit. */
	unit_args(a, 100U, 0U, 1000U, 0U, 2U);
	CHECK(sdk_media_layer_unit(SESSION, a, spu) == SDK_STATUS_BAD_REQUEST);
	unit_args(a, 100U, 0U, 1000U, 0U, 0U);
	a[3] = 3U;
	CHECK(sdk_media_layer_unit(SESSION, a, spu) == SDK_STATUS_BAD_REQUEST);
	unit_args(a, 100U, 2U, 1000U, 0U, 0U);
	CHECK(sdk_media_layer_unit(SESSION, a, spu) == SDK_STATUS_BAD_REQUEST);
	unit_args(a, 100U, 0U, 1000U, 0U, 0U);
	a[6] = 1U;
	CHECK(sdk_media_layer_unit(SESSION, a, spu) == SDK_STATUS_BAD_REQUEST);
	unit_args(a, 100U, 0U, 1000U, 0U, 0U);
	put16(spu, 5U);
	CHECK(sdk_media_layer_unit(SESSION, a, spu) == SDK_STATUS_BAD_REQUEST);
	CHECK(sdk_media_layer_state()->n_units == 0U && layer_blocks() == 1U);
	/* All-ones start. */
	make_spu(100U, 0U, 0U, 0);
	unit_args(a, 100U, 0xFFFFFFFFU, 0xFFFFFFFFU, 0U, 0U);
	CHECK(sdk_media_layer_unit(SESSION, a, spu) == SDK_STATUS_OK);
	CHECK(sdk_media_layer_state()->units[0].start_kind == SDK_SUBPIC_START_NEXT);
	/* A 33-bit start. */
	unit_args(a, 100U, 1U, 5U, 0U, 0U);
	CHECK(sdk_media_layer_unit(SESSION, a, spu) == SDK_STATUS_OK);
	CHECK(sdk_media_layer_state()->units[1].start == 0x100000005ULL);
}

static void test_dvd_flags(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint32_t flags;
	uint64_t v[4];

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	make_spu(100U, 1U, 0U, 0);
	CHECK(send_spu(0U, 100U, 1000U, 0U) == SDK_STATUS_OK);
	CHECK((l->units[0].flags & SDK_SUBPIC_UNIT_FORCED) != 0U);
	/* A unit with CHG_COLCON is accepted and counted as dropped. */
	make_spu(100U, 0U, 0U, 1);
	CHECK(send_spu(0U, 100U, 2000U, 0U) == SDK_STATUS_OK);
	CHECK((l->units[1].flags & SDK_SUBPIC_UNIT_COLCON) != 0U);
	status(SESSION, &flags, v);
	CHECK((v[0] >> 32) == 2U && (uint32_t)v[2] == 1U);
	/* Dropping it later does not count it again. */
	CHECK(clear(SESSION) == SDK_STATUS_OK);
	status(SESSION, &flags, v);
	CHECK((uint32_t)v[2] == 2U);
}

static void test_index8(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	unsigned i;

	fresh();
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U,
	             (64U << 16) | 32U, 352U, 288U) == SDK_STATUS_OK);
	for (i = 0; i < sizeof(index8_buf); i++)
		index8_buf[i] = (uint8_t)(i * 7U);

	/* 20 x 10 bitmap plus palette in one go. */
	CHECK(send_index8(4U, 2U, 20U, 10U, 0U, 200U + 1024U, 0U) == SDK_STATUS_OK);
	CHECK(l->n_units == 1U && l->units[0].format == SDK_SUBPIC_FORMAT_INDEX8 &&
	      l->units[0].length == 1224U && l->units[0].states[0].x == 4U &&
	      l->units[0].states[0].w == 20U && l->units[0].states[0].h == 10U &&
	      l->units[0].start == 5000U);
	CHECK(memcmp((const void *)(uintptr_t)l->unit_addr[0], index8_buf,
	             1224U) == 0);

	/* In two fragments: the second names the same unit and its offset. */
	CHECK(send_index8(0U, 0U, 30U, 20U, 0U, 700U, 0U) == SDK_STATUS_OK);
	CHECK(l->partial.active && l->partial.total == 1624U);
	CHECK(send_index8(0U, 0U, 30U, 20U, 700U, 924U, 0U) == SDK_STATUS_OK);
	CHECK(!l->partial.active && l->n_units == 2U);
	CHECK(memcmp((const void *)(uintptr_t)l->unit_addr[1], index8_buf,
	             1624U) == 0);

	/* The area must lie inside the raster; a fragment past the unit's end
	 * is refused. */
	CHECK(send_index8(50U, 0U, 20U, 10U, 0U, 1224U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(send_index8(0U, 30U, 20U, 10U, 0U, 1224U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(send_index8(0U, 0U, 0U, 10U, 0U, 1024U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(send_index8(0U, 0U, 20U, 10U, 0U, 1225U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(l->n_units == 2U && !l->partial.active && layer_blocks() == 3U);

	/* The largest bitmap the words can name does not fit the pool; the
	 * answer is NO_MEMORY, not a fault. */
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U,
	             (65535U << 16) | 65535U, 352U, 288U) == SDK_STATUS_OK);
	CHECK(l->n_units == 0U);
	CHECK(send_index8(0U, 0U, 65535U, 65535U, 0U, 65536U, 0U) ==
	      SDK_STATUS_NO_MEMORY);
	CHECK(!l->partial.active && l->n_units == 0U);
	/* The map cache follows the raster height, for INDEX8 extents. */
	CHECK(l->map_addr != 0U &&
	      l->map_bytes == SDK_MEDIA_LAYER_ROWS_OFFSET + 65535U * 4U);
}

static void test_clut_timeline(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	memset(clut_bytes, 0, sizeof(clut_bytes));
	clut_bytes[1] = 100;
	CHECK(clut(0U, 1000U) == SDK_STATUS_OK);
	CHECK(clut(0U, 2000U) == SDK_STATUS_OK);
	/* Both pending slots are taken: BUSY and nothing changes. */
	clut_bytes[1] = 200;
	CHECK(clut(0U, 3000U) == SDK_STATUS_BUSY);
	CHECK(l->clut.pending[0].start == 1000U && l->clut.pending[1].start == 2000U &&
	      l->clut.pending[0].colors[0].y == 100U);
	/* Entry 0: 0x00YYCrCb as sent, converted to colours. */
	CHECK(l->clut.pending[0].colors[0].a == 255U);
	/* Malformed: start words, alignment, other words. */
	CHECK(clut(2U, 5U) == SDK_STATUS_BAD_REQUEST);
	{
		uint32_t a[10] = { 1, 2, 0, 5, 0, 0, 0, 0, 0, 0 };

		CHECK(sdk_media_layer_clut(SESSION, a, clut_bytes) ==
		      SDK_STATUS_BAD_REQUEST);
		a[1] = 4;
		a[9] = 1;
		CHECK(sdk_media_layer_clut(SESSION, a, clut_bytes) ==
		      SDK_STATUS_BAD_REQUEST);
	}
	CHECK(l->clut.pending[0].used && l->clut.pending[1].used);
	/* All ones drops the pending ones. */
	CHECK(clut(0xFFFFFFFFU, 0xFFFFFFFFU) == SDK_STATUS_OK);
	CHECK(l->clut.pending[0].start_kind == SDK_SUBPIC_START_NEXT &&
	      !l->clut.pending[1].used);
}

static void test_highlight(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	unsigned i;

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(highlight(10, 50, 20, 40, 0x1234ABCDU, 0U, 1000U, 0U, 5000U, 0U) ==
	      SDK_STATUS_OK);
	CHECK(l->highlight.pending[0].used && l->highlight.pending[0].h.x0 == 10U &&
	      l->highlight.pending[0].h.x1 == 50U && l->highlight.pending[0].h.y0 == 20U &&
	      l->highlight.pending[0].h.y1 == 40U &&
	      l->highlight.pending[0].h.colcon == 0x1234ABCDU &&
	      l->highlight.pending[0].start == 1000U &&
	      l->highlight.pending[0].end == 5000U &&
	      l->highlight.pending[0].end_kind == SDK_SUBPIC_END_TIMED);
	/* End all ones: until replaced. */
	CHECK(highlight(1, 2, 3, 4, 0, 0U, 2000U, 0xFFFFFFFFU, 0xFFFFFFFFU, 0U) ==
	      SDK_STATUS_OK);
	CHECK(l->highlight.pending[1].end_kind == SDK_SUBPIC_END_NEVER);
	for (i = 0; i < 2U; i++)
		CHECK(highlight(1, 2, 3, 4, 0, 0U, 3000U + i, 0U, 9000U, 0U) ==
		      SDK_STATUS_OK);
	CHECK(highlight(1, 2, 3, 4, 0, 0U, 4000U, 0U, 9000U, 0U) ==
	      SDK_STATUS_BUSY);
	/* Malformed: inverted rectangle, flags, PTS words, unused words. */
	CHECK(highlight(5, 4, 3, 4, 0, 0U, 1U, 0U, 2U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(highlight(1, 2, 3, 4, 0, 0U, 1U, 0U, 2U, 2U) == SDK_STATUS_BAD_REQUEST);
	CHECK(highlight(1, 2, 3, 4, 0, 2U, 1U, 0U, 2U, 0U) == SDK_STATUS_BAD_REQUEST);
	CHECK(highlight(1, 2, 3, 4, 0, 0U, 1U, 2U, 2U, 0U) == SDK_STATUS_BAD_REQUEST);
	{
		uint32_t a[10] = { 2, 4, 0, 0, 1, 0, 2, 0, 1, 0 };

		CHECK(sdk_media_layer_highlight(SESSION, a) == SDK_STATUS_BAD_REQUEST);
	}
	/* Flag 1 removes the highlight, active and pending. */
	CHECK(highlight(0, 0, 0, 0, 0, 0U, 0U, 0U, 0U, 1U) == SDK_STATUS_OK);
	for (i = 0; i < 4U; i++)
		CHECK(!l->highlight.pending[i].used);
	/* All-ones start drops the pending ones. */
	CHECK(highlight(1, 2, 3, 4, 0, 0U, 3000U, 0U, 9000U, 0U) == SDK_STATUS_OK);
	CHECK(highlight(1, 2, 3, 4, 0, 0xFFFFFFFFU, 0xFFFFFFFFU, 0U, 9000U, 0U) ==
	      SDK_STATUS_OK);
	CHECK(l->highlight.pending[0].start_kind == SDK_SUBPIC_START_NEXT &&
	      !l->highlight.pending[1].used);
	/* With no unit the highlight has nothing to recolour: the picture is
	 * not predicted to show the layer and core 1 gets no highlight. */
	{
		struct SDKMediaLayerSnapshot snap;

		memset(&snap, 0, sizeof(snap));
		CHECK(sdk_media_layer_resolve_present(SESSION, 1, 5000U, 352U,
		                                      288U, 1) == 0);
		(void)sdk_media_layer_commit(SESSION, 0U, &snap);
		CHECK((snap.flags & SDK_MEDIA_LAYER_SNAP_VALID) != 0U &&
		      (snap.flags & SDK_MEDIA_LAYER_SNAP_HIGHLIGHT) == 0U);
	}
}

static void test_clear(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint32_t a[10] = { 1, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
	uint32_t cleared_serial;

	fresh();
	CHECK(config_host(SDK_MEDIA_SUBPICTURE_FORCED_ONLY) == SDK_STATUS_OK);
	CHECK(clut(0U, 1000U) == SDK_STATUS_OK);
	CHECK(highlight(1, 2, 3, 4, 0, 0U, 1U, 0U, 2U, 0U) == SDK_STATUS_OK);
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(send_spu(0U, 100U, 1000U, 0U) == SDK_STATUS_OK);
	/* An active CLUT, as a presented picture would have left it. */
	mut()->clut.active.used = 1U;
	mut()->clut.active.colors[3].y = 77U;
	make_spu(40000U, 0U, 0U, 0);
	CHECK(send_spu(0U, 16384U, 2000U, 0U) == SDK_STATUS_OK);

	/* Unused words are zero. */
	CHECK(sdk_media_layer_clear(SESSION, a) == SDK_STATUS_BAD_REQUEST);
	CHECK(l->n_units == 2U);
	cleared_serial = l->units[1].serial;

	CHECK(clear(SESSION) == SDK_STATUS_OK);
	CHECK(l->n_units == 0U && !l->partial.active && layer_blocks() == 1U);
	CHECK(!l->clut.pending[0].used && !l->highlight.pending[0].used);
	/* CONFIG and the active CLUT stay. */
	CHECK(l->session == SESSION && l->forced_only && l->raster_w == 720U);
	CHECK(l->clut.active.used && l->clut.active.colors[3].y == 77U);
	CHECK(l->map_addr != 0U);
	/* The next unit does not reuse a serial. */
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->units[0].serial > cleared_serial);
}

static void test_clear_reaches_active_highlight(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	mut()->highlight.active.used = 1U;
	CHECK(clear(SESSION) == SDK_STATUS_OK);
	CHECK(!l->highlight.active.used);
}

static void test_lazy_reset(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint32_t flags;
	uint64_t v[4];
	uint32_t first_serial;

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(layer_blocks() == 2U);
	first_serial = l->units[0].serial;

	/* A command for another session: the old one is gone with its memory. */
	CHECK(clear(SESSION + 1U) == SDK_STATUS_BAD_REQUEST);
	CHECK(l->session == 0U && l->n_units == 0U && layer_blocks() == 0U);

	/* CONFIG of the new session starts from nothing, but unit serials keep
	 * rising: core 1 keys its decoded-map cache on them, and a block address
	 * can come back for a different unit. */
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->n_units == 1U && l->units[0].serial > first_serial);
	CHECK(config(SESSION + 1U, SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U,
	             (720U << 16) | 576U, 352U, 288U) == SDK_STATUS_OK);
	CHECK(l->session == SESSION + 1U && l->n_units == 0U &&
	      l->received == 0U && layer_blocks() == 1U);
	status(SESSION, &flags, v);
	CHECK(flags == 0U && v[3] == 0U);
	status(SESSION + 1U, &flags, v);
	CHECK(flags == SDK_MEDIA_SUBPICTURE_STATUS_CONFIGURED && v[0] == 0U);
}

static void test_raster_change(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);
	make_spu(40000U, 0U, 0U, 0);
	CHECK(send_spu(0U, 16384U, 2000U, 0U) == SDK_STATUS_OK);
	/* The same CONFIG again keeps what is held. */
	CHECK(config_host(SDK_MEDIA_SUBPICTURE_FORCED_ONLY) == SDK_STATUS_OK);
	CHECK(l->n_units == 1U && l->partial.active);
	/* Units were checked against the old raster, so a new one drops them. */
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U,
	             (720U << 16) | 480U, 352U, 288U) == SDK_STATUS_OK);
	CHECK(l->n_units == 0U && !l->partial.active && l->raster_h == 480U &&
	      layer_blocks() == 1U);
}

static void test_memory(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	uint32_t flags;
	uint64_t v[4];
	uint32_t addr;

	fresh();
	/* Take all of the pool. */
	while ((addr = card_pool_alloc(&card_pool, CARD_POOL_PAGE_BYTES,
	                               FILLER_OWNER)) != 0U)
		;
	/* Without the map cache CONFIG still succeeds; the picture goes out
	 * without the layer and page 7 says so. */
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(l->map_addr == 0U && l->map_nomem);
	status(SESSION, &flags, v);
	CHECK(flags == (SDK_MEDIA_SUBPICTURE_STATUS_CONFIGURED |
	                SDK_MEDIA_SUBPICTURE_STATUS_NOMEM));
	/* A unit that cannot be allocated answers NO_MEMORY on its first
	 * fragment and changes nothing. */
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_NO_MEMORY);
	CHECK(l->n_units == 0U && !l->partial.active && l->received == 0U);
	/* Space comes back; the next unit also retries the map cache. */
	(void)card_pool_release_owner(&card_pool, FILLER_OWNER);
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);
	CHECK(l->map_addr != 0U && !l->map_nomem && l->n_units == 1U);
	status(SESSION, &flags, v);
	CHECK(flags == SDK_MEDIA_SUBPICTURE_STATUS_CONFIGURED);
	CHECK(layer_blocks() == 2U);

	/* A replace unit that cannot get its block leaves the queue. */
	while ((addr = card_pool_alloc(&card_pool, CARD_POOL_PAGE_BYTES,
	                               FILLER_OWNER)) != 0U)
		;
	CHECK(send_whole(2000U, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE, 0U) ==
	      SDK_STATUS_NO_MEMORY);
	CHECK(l->n_units == 1U && l->units[0].start == 1000U);
	(void)card_pool_release_owner(&card_pool, FILLER_OWNER);
}

/* ---- per picture: held block, pending copy, snapshot, pins ------------- */

static uint32_t held_bytes_352x288(void)
{
	return 352U * 288U + 2U * 176U * 144U;
}

/* A whole 100-byte unit that starts at the next picture. */
static uint16_t send_next(uint32_t flags)
{
	uint32_t a[10];

	make_spu(100U, 0U, 0U, 0);
	unit_args(a, 100U, 0xFFFFFFFFU, 0xFFFFFFFFU, 0U, flags);
	return sdk_media_layer_unit(SESSION, a, spu);
}

static void test_held_block(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	struct SDKMediaLayerSnapshot snap;
	uint32_t flags;
	uint64_t v[4];
	uint32_t addr;

	CHECK(sdk_media_layer_held_bytes(352U, 288U) == held_bytes_352x288());
	CHECK(sdk_media_layer_held_bytes(15U, 7U) == 15U * 7U + 2U * 8U * 4U);
	CHECK(sdk_media_layer_held_bytes(0U, 0U) == 0U);

	fresh();
	memset(&snap, 0, sizeof(snap));
	CHECK(config_host(SDK_MEDIA_SUBPICTURE_HOLD_LAST) == SDK_STATUS_OK);
	/* Nothing is allocated for a held copy until a PRESENT needs it. */
	CHECK(l->held_addr == 0U && layer_blocks() == 1U);
	CHECK(!sdk_media_layer_refresh_ready(SESSION));
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);

	/* The first PRESENT allocates it, sized from the picture, and flags the
	 * capture; the unit has not started yet. */
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 500U, 352U, 288U, 1) == 0);
	CHECK(l->held_addr != 0U && l->held_bytes == held_bytes_352x288() &&
	      layer_blocks() == 3U);
	CHECK(card_pool_block_owned(&card_pool, l->held_addr, held_bytes_352x288(),
	                            SDK_MEDIA_LAYER_OWNER));
	/* Committing twice (a retried enqueue) writes the same snapshot. */
	CHECK(sdk_media_layer_commit(SESSION, 0U, &snap) ==
	      SDK_MEDIA_LAYER_SNAP_CAPTURE);
	CHECK(snap.flags == (SDK_MEDIA_LAYER_SNAP_VALID | SDK_MEDIA_LAYER_SNAP_CLOCK |
	                     SDK_MEDIA_LAYER_SNAP_CAPTURE));
	CHECK(snap.held_addr == l->held_addr && snap.unit_addr == 0U &&
	      snap.map_addr == 0U && snap.pts == 500U);
	CHECK(sdk_media_layer_commit(SESSION, 0U, &snap) ==
	      SDK_MEDIA_LAYER_SNAP_CAPTURE);
	CHECK(!l->held_valid && l->pins.session == 0U);
	sdk_media_layer_enqueued();
	CHECK(l->held_valid && l->held_pts == 500U && l->held_known &&
	      l->pins.session == SESSION && !l->pending.valid);
	status(SESSION, &flags, v);
	CHECK((flags & SDK_MEDIA_SUBPICTURE_STATUS_HELD_COPY) != 0U);
	CHECK(sdk_media_layer_refresh_ready(SESSION));
	sdk_media_layer_retire(1);
	CHECK(l->pins.session == 0U);

	/* The picture size changes: the old block goes at once when no job
	 * reads it, and the new one is not yet a copy. */
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 1000U, 176U, 144U, 1) == 1);
	CHECK(l->held_bytes == sdk_media_layer_held_bytes(176U, 144U) &&
	      !l->held_valid && layer_blocks() == 3U);
	(void)sdk_media_layer_commit(SESSION, 0U, &snap);
	CHECK((snap.flags & SDK_MEDIA_LAYER_SNAP_UNIT) != 0U &&
	      snap.held_w == 176U && snap.held_h == 144U);
	sdk_media_layer_enqueued();
	CHECK(l->held_valid && l->shown == 1U);

	/* A change while that job is in flight keeps the old block until it
	 * retires. */
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 1100U, 352U, 288U, 1) == 1);
	CHECK(layer_blocks() == 4U);
	sdk_media_layer_dropped();
	CHECK(layer_blocks() == 4U);
	sdk_media_layer_retire(1);
	CHECK(layer_blocks() == 3U);

	/* HOLD_LAST off frees the held block. */
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(l->held_addr == 0U && !l->held_valid && layer_blocks() == 2U);
	CHECK(!sdk_media_layer_refresh_ready(SESSION));
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 1200U, 352U, 288U, 1) == 1);
	CHECK(sdk_media_layer_commit(SESSION, 0U, &snap) == 0U);
	sdk_media_layer_dropped();

	/* A held block that cannot be allocated skips only the capture. */
	CHECK(config_host(SDK_MEDIA_SUBPICTURE_HOLD_LAST) == SDK_STATUS_OK);
	while ((addr = card_pool_alloc(&card_pool, CARD_POOL_PAGE_BYTES,
	                               FILLER_OWNER)) != 0U)
		;
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 1300U, 352U, 288U, 1) == 1);
	CHECK(l->held_addr == 0U && l->held_nomem);
	CHECK(sdk_media_layer_commit(SESSION, 0U, &snap) == 0U &&
	      (snap.flags & SDK_MEDIA_LAYER_SNAP_UNIT) != 0U);
	sdk_media_layer_enqueued();
	CHECK(!l->held_valid);
	status(SESSION, &flags, v);
	CHECK((flags & SDK_MEDIA_SUBPICTURE_STATUS_NOMEM) != 0U);
	sdk_media_layer_retire(1);
	(void)card_pool_release_owner(&card_pool, FILLER_OWNER);
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 1400U, 352U, 288U, 1) == 1);
	CHECK(l->held_addr != 0U && !l->held_nomem);
	sdk_media_layer_dropped();
}

/* The snapshot's filter flag follows the last CONFIG and is set when a
 * picture resolves. */
static void test_filter_flag(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	struct SDKMediaLayerSnapshot snap;
	uint32_t flags;
	uint64_t v[4];

	fresh();
	memset(&snap, 0, sizeof(snap));
	/* HOST accepts FILTER. */
	CHECK(config_host(SDK_MEDIA_SUBPICTURE_FILTER) == SDK_STATUS_OK);
	CHECK(l->session == SESSION && layer_blocks() >= 1U);
	status(SESSION, &flags, v);
	CHECK(v[3] == 0x70302U);
	CHECK(clut(0xFFFFFFFFU, 0xFFFFFFFFU) == SDK_STATUS_OK);
	CHECK(send_next(0U) == SDK_STATUS_OK);

	/* A picture resolved after the CONFIG carries the flag, with a unit and
	 * without one. */
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 100U, 16U, 16U, 1) == 1);
	(void)sdk_media_layer_commit(SESSION, 0U, &snap);
	CHECK((snap.flags & SDK_MEDIA_LAYER_SNAP_VALID) != 0U &&
	      (snap.flags & SDK_MEDIA_LAYER_SNAP_UNIT) != 0U &&
	      (snap.flags & SDK_MEDIA_LAYER_SNAP_FILTER) != 0U);
	sdk_media_layer_enqueued();
	sdk_media_layer_retire(1);
	CHECK(clear(SESSION) == SDK_STATUS_OK);
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 200U, 16U, 16U, 1) == 0);
	(void)sdk_media_layer_commit(SESSION, 0U, &snap);
	CHECK((snap.flags & SDK_MEDIA_LAYER_SNAP_UNIT) == 0U &&
	      (snap.flags & SDK_MEDIA_LAYER_SNAP_FILTER) != 0U);
	sdk_media_layer_enqueued();
	sdk_media_layer_retire(1);

	/* A raster change keeps it. */
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_HOST,
	             SDK_MEDIA_SUBPICTURE_FILTER, (720U << 16) | 480U, 352U,
	             288U) == SDK_STATUS_OK);
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 300U, 16U, 16U, 1) == 0);
	(void)sdk_media_layer_commit(SESSION, 0U, &snap);
	CHECK(snap.raster_h == 480U &&
	      (snap.flags & SDK_MEDIA_LAYER_SNAP_FILTER) != 0U);
	sdk_media_layer_enqueued();
	sdk_media_layer_retire(1);

	/* A CONFIG without FILTER clears it. */
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 400U, 16U, 16U, 1) == 0);
	(void)sdk_media_layer_commit(SESSION, 0U, &snap);
	CHECK((snap.flags & SDK_MEDIA_LAYER_SNAP_FILTER) == 0U);
	sdk_media_layer_enqueued();
	sdk_media_layer_retire(1);

	/* CONFIG off clears the layer, and the next CONFIG without FILTER
	 * starts clear. */
	CHECK(config_host(SDK_MEDIA_SUBPICTURE_FILTER) == SDK_STATUS_OK);
	CHECK(config(SESSION, SDK_MEDIA_SUBPICTURE_SOURCE_OFF, 0U, 0U, 352U,
	             288U) == SDK_STATUS_OK);
	CHECK(l->session == 0U && l->filter == 0U);
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 500U, 16U, 16U, 1) == 0);
	(void)sdk_media_layer_commit(SESSION, 0U, &snap);
	CHECK((snap.flags & SDK_MEDIA_LAYER_SNAP_VALID) != 0U &&
	      (snap.flags & SDK_MEDIA_LAYER_SNAP_FILTER) == 0U);
	sdk_media_layer_enqueued();
	sdk_media_layer_retire(1);

	/* A snapshot resolved before the CONFIG keeps the flag clear in the
	 * committed copy; the next resolve sets it. */
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 600U, 16U, 16U, 1) == 0);
	CHECK(config_host(SDK_MEDIA_SUBPICTURE_FILTER) == SDK_STATUS_OK);
	(void)sdk_media_layer_commit(SESSION, 0U, &snap);
	CHECK((snap.flags & SDK_MEDIA_LAYER_SNAP_VALID) != 0U &&
	      (snap.flags & SDK_MEDIA_LAYER_SNAP_FILTER) == 0U);
	sdk_media_layer_enqueued();
	sdk_media_layer_retire(1);
	(void)sdk_media_layer_commit(SESSION, 0U, &snap);
	CHECK((snap.flags & SDK_MEDIA_LAYER_SNAP_FILTER) != 0U);
	sdk_media_layer_enqueued();
	sdk_media_layer_retire(1);
}

static void test_pending_and_pins(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	struct SDKMediaLayerSnapshot snap;
	uint32_t old_unit;

	fresh();
	memset(&snap, 0, sizeof(snap));
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(clut(0xFFFFFFFFU, 0xFFFFFFFFU) == SDK_STATUS_OK);
	CHECK(send_next(0U) == SDK_STATUS_OK);

	/* A session without a layer: no snapshot content, and the flags it had
	 * are cleared. */
	CHECK(sdk_media_layer_resolve_present(SESSION + 1U, 1, 0U, 16U, 16U, 1) == 0);
	snap.flags = 0x55U;
	CHECK(sdk_media_layer_commit(SESSION + 1U, 0U, &snap) == 0U &&
	      snap.flags == 0U);

	/* A resolve that is never committed consumes nothing; enqueued drops it. */
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 9000U, 16U, 16U, 1) == 1);
	CHECK(l->pending.valid && !l->pending.committed);
	sdk_media_layer_enqueued();
	CHECK(!l->pending.valid && l->pins.session == 0U &&
	      l->units[0].start_kind == SDK_SUBPIC_START_NEXT &&
	      l->clut.pending[0].used);

	/* Committed and queued: the latches apply at the picture's PTS. */
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 9000U, 16U, 16U, 1) == 1);
	old_unit = l->unit_addr[0];
	(void)sdk_media_layer_commit(SESSION, 0U, &snap);
	CHECK(snap.unit_addr == old_unit && snap.map_addr == l->map_addr);
	sdk_media_layer_enqueued();
	CHECK(l->units[0].start_kind == SDK_SUBPIC_START_TIMED &&
	      l->units[0].start == 9000U && l->clut.active.used &&
	      !l->clut.pending[0].used);

	/* A shown unit that is replaced does not count as dropped; its block
	 * stays while the job is in flight, failed or not. */
	CHECK(send_whole(0U, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE, 0U) ==
	      SDK_STATUS_OK);
	CHECK(l->dropped == 0U && l->shown == 1U && layer_blocks() == 3U);
	sdk_media_layer_retire(0);
	CHECK(layer_blocks() == 2U);
	sdk_media_layer_retire(0);
	CHECK(layer_blocks() == 2U);

	/* The replacement was never shown: replacing it counts. */
	CHECK(send_whole(0U, SDK_MEDIA_SUBPICTURE_UNIT_REPLACE, 0U) ==
	      SDK_STATUS_OK);
	CHECK(l->dropped == 1U);

	/* A recompose with nothing pending resolves afresh for the last
	 * presented picture and shows no unit twice. */
	CHECK(sdk_media_layer_commit(SESSION, 0U, &snap) == 0U);
	CHECK((snap.flags & SDK_MEDIA_LAYER_SNAP_UNIT) != 0U &&
	      snap.unit_addr == l->unit_addr[0] && snap.pts == 9000U);
	CHECK(l->pending.kind == SDK_MEDIA_LAYER_KIND_RECOMPOSE);
	sdk_media_layer_enqueued();
	CHECK(l->shown == 1U && l->pins.session == SESSION);
	sdk_media_layer_retire(1);
}

/* A missing map cache leaves the unit and highlight out of the picture. */
static void test_no_map_no_layer(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	struct SDKMediaLayerSnapshot snap;
	uint32_t hl[10] = { (2U << 16) | 9U, (1U << 16) | 3U, 0x12345678U,
		                0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU,
		                0U, 0U, 0U };
	uint32_t addr;

	fresh();
	memset(&snap, 0, sizeof(snap));
	while ((addr = card_pool_alloc(&card_pool, CARD_POOL_PAGE_BYTES,
	                               FILLER_OWNER)) != 0U)
		;
	CHECK(config_host(0U) == SDK_STATUS_OK && l->map_nomem);
	CHECK(sdk_media_layer_highlight(SESSION, hl) == SDK_STATUS_OK);
	CHECK(sdk_media_layer_resolve_present(SESSION, 1, 100U, 352U, 288U, 1) == 0);
	CHECK(sdk_media_layer_commit(SESSION, 0U, &snap) == 0U);
	CHECK((snap.flags & (SDK_MEDIA_LAYER_SNAP_UNIT |
	                     SDK_MEDIA_LAYER_SNAP_HIGHLIGHT)) == 0U);
	sdk_media_layer_enqueued();
	/* The latch still applied: the layer's state is the host's. */
	CHECK(l->highlight.active.used);
	sdk_media_layer_retire(1);
	(void)card_pool_release_owner(&card_pool, FILLER_OWNER);
}

static void test_reset(void)
{
	const struct SDKMediaLayer *l = sdk_media_layer_state();

	fresh();
	CHECK(config_host(0U) == SDK_STATUS_OK);
	CHECK(send_whole(1000U, 0U, 0U) == SDK_STATUS_OK);
	make_spu(40000U, 0U, 0U, 0);
	CHECK(send_spu(0U, 16384U, 2000U, 0U) == SDK_STATUS_OK);
	CHECK(layer_blocks() == 3U);
	sdk_media_layer_reset();
	CHECK(layer_blocks() == 0U && l->session == 0U && l->n_units == 0U &&
	      !l->partial.active && l->map_addr == 0U && l->received == 0U);
	/* Twice is harmless. */
	sdk_media_layer_reset();
	CHECK(layer_blocks() == 0U && card_pool.block_count == 0U);
	/* Other owners' blocks are left alone. */
	CHECK(card_pool_alloc(&card_pool, CARD_POOL_PAGE_BYTES, FILLER_OWNER) != 0U);
	sdk_media_layer_reset();
	CHECK(card_pool.block_count == 1U);
}

int main(void)
{
	CHECK(mmap((void *)(uintptr_t)POOL_BASE, POOL_SIZE,
	           PROT_READ | PROT_WRITE,
	           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
	           0) != MAP_FAILED);
	if (failures != 0)
		return 1;
	test_config_clut_unit();
	test_config_rules();
	test_before_config();
	test_queue_full();
	test_reclaim();
	test_replace();
	test_fragments();
	test_unit_words();
	test_dvd_flags();
	test_index8();
	test_clut_timeline();
	test_highlight();
	test_clear();
	test_clear_reaches_active_highlight();
	test_lazy_reset();
	test_raster_change();
	test_memory();
	test_held_block();
	test_filter_flag();
	test_pending_and_pins();
	test_no_map_no_layer();
	test_reset();
	if (failures != 0) {
		printf("media_layer_test: %d of %d checks FAILED\n", failures,
		       checks);
		return 1;
	}
	printf("media_layer_test: %d checks passed\n", checks);
	return 0;
}
