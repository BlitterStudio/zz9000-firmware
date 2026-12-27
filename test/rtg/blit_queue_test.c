/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of blit_queue.h: what is drawn, when and from which descriptor.
 * Also the rectangle size the [blit] statistics count (gfx.h). */
#include <stdio.h>
#include <string.h>

#include "blit_queue.h"
#include "scanout_blank.h"

static int failures;

#define CHECK(cond) do { \
	if (!(cond)) { \
		printf("%s:%d: %s\n", __FILE__, __LINE__, #cond); \
		failures++; \
	} \
} while (0)

/* What the drawing function saw, in the order it was called. */
static struct {
	unsigned n;
	uint16_t op[64];
	uint32_t id[64];
	int intact[64];
} drawn;

/* A descriptor whose whole head depends on id. */
static struct GFXData make(uint32_t id)
{
	struct GFXData d;

	memset(&d, (int)(id & 0xff), sizeof(d));
	d.offset[0] = id;
	return d;
}

static void draw(void *ctx, uint16_t op, struct GFXData *data)
{
	struct GFXData expect = make(data->offset[0]);

	CHECK(ctx == &drawn);
	drawn.op[drawn.n] = op;
	drawn.id[drawn.n] = data->offset[0];
	drawn.intact[drawn.n] =
		memcmp(data, &expect, BLIT_QUEUE_HEAD_BYTES) == 0;
	drawn.n++;
	/* the renderer byte-swaps its descriptor in place */
	memset(data, 0x5a, BLIT_QUEUE_HEAD_BYTES);
}

/* The one descriptor in card memory, rewritten for every call. */
static struct GFXData mailbox;

static int submit(struct blit_queue *q, uint16_t op, uint32_t id)
{
	int queued;

	mailbox = make(id);
	queued = blit_queue_submit(q, op, &mailbox, draw, &drawn);
	memset(&mailbox, 0xee, sizeof(mailbox));
	return queued;
}

static void start(struct blit_queue *q)
{
	blit_queue_reset(q);
	blit_queue_control(q, 1, draw, &drawn);
	memset(&drawn, 0, sizeof(drawn));
}

/* Exactly the operations with ids first..first+n-1 were drawn, in order. */
static void check_drawn(uint32_t first, unsigned n)
{
	CHECK(drawn.n == n);
	for (unsigned i = 0; i < drawn.n && i < n; i++) {
		CHECK(drawn.id[i] == first + i);
		CHECK(drawn.intact[i]);
	}
}

static void test_off_by_default(void)
{
	static struct blit_queue q;

	memset(&drawn, 0, sizeof(drawn));
	CHECK(!submit(&q, OP_FILLRECT, 1));
	CHECK(blit_queue_empty(&q));
	CHECK(drawn.n == 0);
}

static void test_which_operations_queue(void)
{
	static struct blit_queue q;

	for (uint16_t op = 0; op < OP_NUM; op++) {
		int expect = op == OP_FILLRECT || op == OP_COPYRECT ||
			op == OP_COPYRECT_NOMASK || op == OP_INVERTRECT ||
			op == OP_DRAWLINE;

		start(&q);
		CHECK(submit(&q, op, 1) == expect);
		CHECK(blit_queue_empty(&q) == !expect);
		CHECK(drawn.n == 0);
	}
}

/* An operation the caller draws itself comes after everything queued. */
static void test_other_operation_drains(void)
{
	static struct blit_queue q;

	start(&q);
	CHECK(submit(&q, OP_FILLRECT, 1));
	CHECK(submit(&q, OP_COPYRECT, 2));
	CHECK(!submit(&q, OP_RECT_TEMPLATE, 3));
	check_drawn(1, 2);
	CHECK(drawn.op[0] == OP_FILLRECT && drawn.op[1] == OP_COPYRECT);
	CHECK(blit_queue_empty(&q));
}

static void test_order_copies_and_full_queue(void)
{
	static struct blit_queue q;

	start(&q);
	for (uint32_t id = 1; id <= BLIT_QUEUE_DEPTH; id++)
		CHECK(submit(&q, OP_DRAWLINE, id));
	CHECK(blit_queue_full(&q));
	CHECK(drawn.n == 0);
	/* one more: the oldest is drawn to make room, nothing else */
	CHECK(submit(&q, OP_INVERTRECT, BLIT_QUEUE_DEPTH + 1U));
	check_drawn(1, 1);
	CHECK(blit_queue_full(&q));
	CHECK(blit_queue_drain(&q, draw, &drawn));
	check_drawn(1, BLIT_QUEUE_DEPTH + 1U);
	CHECK(drawn.op[BLIT_QUEUE_DEPTH] == OP_INVERTRECT);
	CHECK(!blit_queue_drain(&q, draw, &drawn));
	CHECK(!blit_queue_run_one(&q, draw, &drawn));
}

/* Pushing and popping far past the end of the ring keeps the order. */
static void test_wrap_around(void)
{
	static struct blit_queue q;
	uint32_t id = 1;

	start(&q);
	for (unsigned round = 0; round < 12; round++) {
		CHECK(submit(&q, OP_FILLRECT, id++));
		CHECK(submit(&q, OP_FILLRECT, id++));
		CHECK(submit(&q, OP_FILLRECT, id++));
		CHECK(blit_queue_run_one(&q, draw, &drawn));
		CHECK(blit_queue_run_one(&q, draw, &drawn));
	}
	blit_queue_drain(&q, draw, &drawn);
	check_drawn(1, id - 1U);
}

static void test_register(void)
{
	static struct blit_queue q;

	start(&q);
	submit(&q, OP_FILLRECT, 1);
	submit(&q, OP_FILLRECT, 2);
	CHECK(blit_queue_sync(&q, draw, &drawn) == 0x42410001U);
	check_drawn(1, 2);

	/* another value draws what is queued and leaves the setting */
	start(&q);
	submit(&q, OP_FILLRECT, 1);
	blit_queue_control(&q, 2, draw, &drawn);
	check_drawn(1, 1);
	CHECK(submit(&q, OP_FILLRECT, 2));

	/* turning off with entries queued draws them first */
	start(&q);
	submit(&q, OP_COPYRECT, 1);
	submit(&q, OP_COPYRECT, 2);
	submit(&q, OP_COPYRECT, 3);
	blit_queue_control(&q, 0, draw, &drawn);
	check_drawn(1, 3);
	CHECK(blit_queue_empty(&q));
	CHECK(!submit(&q, OP_COPYRECT, 4));
	CHECK(blit_queue_sync(&q, draw, &drawn) == 0x42410000U);
}

/* After an Amiga reset the feature is off and nothing is drawn later. */
static void test_reset(void)
{
	static struct blit_queue q;

	start(&q);
	submit(&q, OP_FILLRECT, 1);
	submit(&q, OP_FILLRECT, 2);
	blit_queue_reset(&q);
	CHECK(!blit_queue_drain(&q, draw, &drawn));
	CHECK(drawn.n == 0);
	CHECK(!submit(&q, OP_FILLRECT, 3));
	CHECK(blit_queue_sync(&q, draw, &drawn) == 0x42410000U);
}

/* The Amiga asks for something again once `after` operations are drawn. */
static unsigned request_after;

static int request_pending(void)
{
	return drawn.n >= request_after;
}

/* Work of the service loop that reads a bitmap comes after the queue, even
 * with the Amiga already asking for the next thing. */
static void test_bitmap_work_waits_for_queue(void)
{
	static struct blit_queue q;

	start(&q);
	submit(&q, OP_FILLRECT, 1);
	submit(&q, OP_COPYRECT, 2);
	submit(&q, OP_FILLRECT, 3);
	request_after = 0;
	CHECK(blit_queue_run_after_ack(&q, 1, request_pending, draw, &drawn));
	check_drawn(1, 3);
	CHECK(blit_queue_empty(&q));
}

/* Without such work the request is served first. */
static void test_request_stops_drawing(void)
{
	static struct blit_queue q;

	start(&q);
	submit(&q, OP_FILLRECT, 1);
	submit(&q, OP_FILLRECT, 2);
	submit(&q, OP_FILLRECT, 3);
	request_after = 0;
	CHECK(!blit_queue_run_after_ack(&q, 0, request_pending, draw, &drawn));
	CHECK(drawn.n == 0);
	request_after = 2;
	CHECK(blit_queue_run_after_ack(&q, 0, request_pending, draw, &drawn));
	check_drawn(1, 2);
	CHECK(!blit_queue_empty(&q));
	request_after = 100;
	CHECK(blit_queue_run_after_ack(&q, 0, request_pending, draw, &drawn));
	check_drawn(1, 3);
	CHECK(!blit_queue_run_after_ack(&q, 1, request_pending, draw, &drawn));
}

/* A card whose vertical blank ends while it draws. The mode and timer are
 * those of scanout_blank_test.c: a 25000 us frame, 5000 us of it blank. */
#define STATUS_VBLANK (1U << 21)
static const uint64_t blank_start = 1000000;
static uint32_t card_status;
static uint64_t card_now;
static unsigned samples;

static void slow_draw(void *ctx, uint16_t op, struct GFXData *data)
{
	draw(ctx, op, data);
	card_now = blank_start + 6000;
	card_status &= ~STATUS_VBLANK;
}

static uint32_t sample_status(void)
{
	samples++;
	return card_status;
}

static void test_status_is_sampled_after_drawing(void)
{
	static struct blit_queue q;
	struct scanout_blank_clock clock = {0};
	uint32_t status;

	scanout_blank_set_timing(&clock, 100, 100, 200, 110, 125, 1000000,
				 1000000);
	scanout_blank_seen(&clock, blank_start + 2100);
	card_now = blank_start + 3000;
	card_status = STATUS_VBLANK;
	samples = 0;
	start(&q);
	submit(&q, OP_FILLRECT, 1);

	/* the word read when the request arrived */
	status = card_status;
	CHECK(blit_queue_drain_status(&q, &status, sample_status, slow_draw,
				      &drawn));
	check_drawn(1, 1);
	/* REG_ZZ_VBLANK_STATUS and REG_ZZ_AAR_SCANOUT_BLANK answer from it */
	CHECK((status & STATUS_VBLANK) == 0U);
	CHECK(scanout_blank_in_us(&clock, 0, (status & STATUS_VBLANK) != 0U,
				  card_now, 1000000) == 19000);

	/* nothing to draw: the first sample stands, the card is not read */
	samples = 0;
	status = STATUS_VBLANK;
	CHECK(!blit_queue_drain_status(&q, &status, sample_status, slow_draw,
				       &drawn));
	CHECK(samples == 0 && status == STATUS_VBLANK);
}

/* Planar and YUV writes carry the size in x[2], y[2]; x[1], y[1] is where
 * they draw, here the top left corner or elsewhere. */
static void test_operation_area(void)
{
	struct GFXData d;

	memset(&d, 0, sizeof(d));
	d.x[2] = 640;
	d.y[2] = 480;
	CHECK(blitter_op_area(OP_P2C, &d) == 640U * 480U);
	CHECK(blitter_op_area(OP_P2D, &d) == 640U * 480U);
	CHECK(blitter_op_area(OP_P2D_MASK, &d) == 640U * 480U);
	CHECK(blitter_op_area(OP_WRITE_YUV, &d) == 640U * 480U);
	d.x[1] = 3;
	d.y[1] = 5;
	CHECK(blitter_op_area(OP_P2C, &d) == 640U * 480U);

	/* the size of the others is x[1], y[1]; x[2], y[2] is a source */
	CHECK(blitter_op_area(OP_FILLRECT, &d) == 15U);
	CHECK(blitter_op_area(OP_INVERTRECT, &d) == 15U);
	CHECK(blitter_op_area(OP_COPYRECT, &d) == 15U);
	CHECK(blitter_op_area(OP_COPYRECT_NOMASK, &d) == 15U);
	CHECK(blitter_op_area(OP_COPYRECT_TRANSPARENT, &d) == 15U);
	CHECK(blitter_op_area(OP_RECT_TEMPLATE, &d) == 15U);
	CHECK(blitter_op_area(OP_RECT_PATTERN, &d) == 15U);

	/* no rectangle */
	CHECK(blitter_op_area(OP_DRAWLINE, &d) == 0U);
	CHECK(blitter_op_area(OP_SET_PALETTE, &d) == 0U);
}

int main(void)
{
	test_off_by_default();
	test_which_operations_queue();
	test_other_operation_drains();
	test_order_copies_and_full_queue();
	test_wrap_around();
	test_register();
	test_reset();
	test_bitmap_work_waits_for_queue();
	test_request_stops_drawing();
	test_status_is_sampled_after_drawing();
	test_operation_area();
	if (failures) {
		printf("blit_queue_test: %d failure(s)\n", failures);
		return 1;
	}
	printf("blit_queue_test: passed\n");
	return 0;
}
