/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of blit_queue.h: what is drawn, when and from which descriptor. */
#include <stdio.h>
#include <string.h>

#include "blit_queue.h"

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

int main(void)
{
	test_off_by_default();
	test_which_operations_queue();
	test_other_operation_drains();
	test_order_copies_and_full_queue();
	test_wrap_around();
	test_register();
	test_reset();
	if (failures) {
		printf("blit_queue_test: %d failure(s)\n", failures);
		return 1;
	}
	printf("blit_queue_test: passed\n");
	return 0;
}
