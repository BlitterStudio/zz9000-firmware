/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of blit_queue.h and blit_batch.h: what is drawn, when and from
 * which descriptor. Also the rectangle size the [blit] statistics count
 * (gfx.h). */
#include <stdio.h>
#include <string.h>

#include "blit_batch.h"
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
	CHECK(blit_queue_drain_status(&q, &status, sample_status, 0, slow_draw,
				      &drawn));
	check_drawn(1, 1);
	/* REG_ZZ_VBLANK_STATUS and REG_ZZ_AAR_SCANOUT_BLANK answer from it */
	CHECK((status & STATUS_VBLANK) == 0U);
	CHECK(scanout_blank_in_us(&clock, 0, (status & STATUS_VBLANK) != 0U,
				  card_now, 1000000) == 19000);

	/* nothing to draw: the first sample stands, the card is not read */
	samples = 0;
	status = STATUS_VBLANK;
	CHECK(!blit_queue_drain_status(&q, &status, sample_status, 0, slow_draw,
				       &drawn));
	CHECK(samples == 0 && status == STATUS_VBLANK);

	/* drawn since the sample with nothing left queued: read it again */
	CHECK(blit_queue_drain_status(&q, &status, sample_status, 1, slow_draw,
				      &drawn));
	CHECK(samples == 1 && status == card_status);
}

/* The batch ring in card memory and what the draw function got from it. */
static _Alignas(4) uint8_t ring[BLIT_BATCH_RING_BYTES];
static struct blit_queue batch_queue;
static struct blit_batch batch;

static struct {
	unsigned n;
	uint16_t op[600];
	struct GFXData data[600];
} batched;

static void batch_draw(void *ctx, uint16_t op, struct GFXData *data)
{
	(void)ctx;
	CHECK(batched.n < 600U);
	batched.op[batched.n] = op;
	memcpy(&batched.data[batched.n], data, BLIT_QUEUE_HEAD_BYTES);
	batched.n++;
}

static void batch_write(uint16_t value)
{
	/* As in the service loop, take earlier commands before the request. */
	(void)blit_batch_poll(&batch, &batch_queue, batch_draw, NULL);
	blit_batch_write(&batch, &batch_queue, value, ring, batch_draw, NULL);
}

static unsigned batch_poll(void)
{
	return blit_batch_poll(&batch, &batch_queue, batch_draw, NULL);
}

static void batch_drain(void)
{
	(void)blit_queue_drain(&batch_queue, batch_draw, NULL);
}

static void batch_start(void)
{
	blit_batch_reset(&batch);
	blit_queue_reset(&batch_queue);
	blit_queue_control(&batch_queue, 1, batch_draw, NULL);
	memset(ring, 0xa5, sizeof(ring));
	memset(&batched, 0, sizeof(batched));
	batch_write(ZZ_BLITTER_BATCH_ENABLE);
}

/* The descriptor of operation number n (1, 2, ...); offset[0] is n. */
static struct GFXData command(uint32_t n)
{
	struct GFXData d;
	uint8_t *p = (uint8_t *)&d;

	memset(&d, 0, sizeof(d));
	for (size_t i = 0; i < BLIT_QUEUE_HEAD_BYTES; i++)
		p[i] = (uint8_t)(n * 29U + i * 67U);
	d.offset[0] = n;
	return d;
}

/* One command as the driver writes it. */
struct wire {
	unsigned words; /* bit i: it writes payload word i */
	uint8_t tag[4];
	uint8_t payload[BLIT_BATCH_PAYLOAD_WORDS * 4U];
};

static struct wire encode(const struct GFXData *d, uint32_t n, uint8_t op,
			  int target)
{
	struct wire w;
	uint8_t *p = w.payload;
	uint32_t high = 0, tag;

	memset(&w, 0, sizeof(w));
	memcpy(p, &d->x[0], 4);
	memcpy(p + 4, &d->y[0], 4);
	switch (op) {
	case OP_INVERTRECT:
		w.words = 0x03U;
		break;
	case OP_FILLRECT:
		w.words = 0x07U;
		memcpy(p + 8, &d->rgb[0], 4);
		break;
	case OP_COPYRECT:
	case OP_COPYRECT_NOMASK:
		w.words = 0x0fU;
		memcpy(p + 8, &d->x[2], 2);
		memcpy(p + 10, &d->y[2], 2);
		memcpy(p + 12, &d->offset[1], 4);
		break;
	case OP_DRAWLINE:
		w.words = 0x7fU;
		memcpy(p + 8, &d->rgb[0], 8);
		memcpy(p + 16, &d->user[0], 8);
		memcpy(p + 25, &d->u8_user[1], 3);
		break;
	default: /* a broken driver may write anything */
		w.words = 0x7fU;
		break;
	}
	memcpy(p + 28, &d->offset[0], 4);
	memcpy(p + 32, &d->pitch[0], 4);
	if (target)
		w.words |= 0x180U;
	for (unsigned i = 0; i < BLIT_BATCH_PAYLOAD_WORDS; i++) {
		if (!(w.words & (1U << i)))
			continue;
		high |= (uint32_t)(p[4U * i] >> 7) << i;
		p[4U * i] |= 0x80U;
	}
	tag = n << 24 | (uint32_t)(target != 0) << 23 | (high >> 6) << 20 |
		(uint32_t)(op & 0x0fU) << 16 | (high & 0x3fU) << 10 |
		((n + 1U) & 3U) << 8 | (uint8_t)(n + 0x81U);
	for (unsigned i = 0; i < 4U; i++)
		w.tag[i] = (uint8_t)(tag >> (24U - 8U * i));
	return w;
}

static uint8_t *slot_of(uint32_t n)
{
	return ring + ((n - 1U) % 8U) * 64U;
}

static void post_word(const struct wire *w, uint32_t n, unsigned i)
{
	memcpy(slot_of(n) + 4U * i, w->payload + 4U * i, 4);
}

static void post_words(const struct wire *w, uint32_t n)
{
	for (unsigned i = 0; i < BLIT_BATCH_PAYLOAD_WORDS; i++)
		if (w->words & (1U << i))
			post_word(w, n, i);
}

static void post_tag(const struct wire *w, uint32_t n)
{
	memcpy(slot_of(n) + 60, w->tag, 4);
}

static void post(const struct wire *w, uint32_t n)
{
	post_words(w, n);
	post_tag(w, n);
}

/* What the driver does for operation n, its destination included. */
static void produce(uint32_t n, uint8_t op)
{
	struct GFXData d = command(n);
	struct wire w = encode(&d, n, op, 1);

	post(&w, n);
}

/* The words in mask are zero in operation n's slot. */
static void check_cleared(uint32_t n, unsigned mask)
{
	static const uint8_t zero[4];

	for (unsigned i = 0; i < BLIT_BATCH_PAYLOAD_WORDS; i++)
		if (mask & (1U << i))
			CHECK(memcmp(slot_of(n) + 4U * i, zero, 4) == 0);
}

/* got holds every field of sent that operation n carries. */
static void check_fields(const struct GFXData *got, const struct GFXData *sent,
			 uint32_t n, uint8_t op)
{
	CHECK(got->x[0] == sent->x[0] && got->x[1] == sent->x[1]);
	CHECK(got->y[0] == sent->y[0] && got->y[1] == sent->y[1]);
	CHECK(got->offset[0] == sent->offset[0]);
	CHECK(got->pitch[0] == sent->pitch[0]);
	CHECK(got->pitch[1] == sent->pitch[1]);
	CHECK(got->u8_user[GFXDATA_U8_COLORMODE] == ((n + 1U) & 3U));
	CHECK((op == OP_COPYRECT_NOMASK ? got->minterm : got->mask) ==
	      (uint8_t)(n + 0x81U));
	if (op == OP_FILLRECT)
		CHECK(got->rgb[0] == sent->rgb[0]);
	if (op == OP_COPYRECT || op == OP_COPYRECT_NOMASK) {
		CHECK(got->x[2] == sent->x[2] && got->y[2] == sent->y[2]);
		CHECK(got->offset[1] == sent->offset[1]);
	}
	if (op == OP_DRAWLINE) {
		CHECK(memcmp(got->rgb, sent->rgb, sizeof(got->rgb)) == 0);
		CHECK(memcmp(got->user, sent->user, sizeof(got->user)) == 0);
		CHECK(memcmp(got->u8_user + 1, sent->u8_user + 1, 3) == 0);
	}
}

/* Exactly the operations first..first+count-1 were drawn, in order. */
static void check_batched(uint32_t first, unsigned count)
{
	CHECK(batched.n == count);
	for (unsigned i = 0; i < batched.n && i < count; i++)
		CHECK(batched.data[i].offset[0] == first + i);
}

static const uint8_t batch_ops[] = { OP_FILLRECT, OP_INVERTRECT, OP_COPYRECT,
				     OP_COPYRECT_NOMASK, OP_DRAWLINE };

/* Every operation's fields arrive as the driver had them. */
static void test_batch_descriptor(void)
{
	batch_start();
	for (uint32_t n = 1; n <= 5; n++)
		produce(n, batch_ops[n - 1U]);
	CHECK(batch_poll() == 5U);
	batch_drain();
	check_batched(1, 5);
	for (uint32_t n = 1; n <= 5; n++) {
		struct GFXData sent = command(n);

		CHECK(batched.op[n - 1U] == batch_ops[n - 1U]);
		check_fields(&batched.data[n - 1U], &sent, n,
			     batch_ops[n - 1U]);
	}
}

static void round_trip(const struct GFXData *sent, uint8_t op)
{
	struct wire w = encode(sent, 1, op, 1);

	batch_start();
	post(&w, 1);
	CHECK(batch_poll() == 1U);
	batch_drain();
	CHECK(batched.n == 1U && batched.op[0] == op);
	check_fields(&batched.data[0], sent, 1, op);
}

/* Bit 31 of every word, which the marker takes over, comes back. */
static void test_batch_high_bits(void)
{
	static const size_t first_byte[] = {
		offsetof(struct GFXData, x), offsetof(struct GFXData, y),
		offsetof(struct GFXData, rgb[0]),
		offsetof(struct GFXData, rgb[1]),
		offsetof(struct GFXData, user[0]),
		offsetof(struct GFXData, user[2]),
		offsetof(struct GFXData, offset),
		offsetof(struct GFXData, pitch),
	};
	struct GFXData d;

	for (unsigned i = 0; i < sizeof(batch_ops); i++) {
		memset(&d, 0, sizeof(d));
		round_trip(&d, batch_ops[i]);
		memset(&d, 0xff, sizeof(d));
		round_trip(&d, batch_ops[i]);
	}
	/* one at a time, so that each comes back to its own word */
	for (unsigned i = 0; i < sizeof(first_byte) / sizeof(first_byte[0]);
	     i++) {
		memset(&d, 0, sizeof(d));
		((uint8_t *)&d)[first_byte[i]] = 0x80U;
		round_trip(&d, OP_DRAWLINE);
	}
}

/* A tag that arrives first is not taken until every word is there, and the
 * slot is not written to meanwhile. */
static void test_batch_tag_before_data(void)
{
	uint8_t before[BLIT_BATCH_RING_BYTES];
	struct GFXData d = command(1);

	for (unsigned op = 0; op < sizeof(batch_ops); op++) {
		struct wire w = encode(&d, 1, batch_ops[op], 1);

		/* the words one by one, the last first */
		batch_start();
		post_tag(&w, 1);
		for (unsigned i = BLIT_BATCH_PAYLOAD_WORDS; i-- > 0U;) {
			if (!(w.words & (1U << i)))
				continue;
			CHECK(batch_poll() == 0U);
			post_word(&w, 1, i);
		}
		CHECK(batch_poll() == 1U);
		batch_drain();
		check_fields(&batched.data[0], &d, 1, batch_ops[op]);

		/* all but one, whichever it is */
		for (unsigned late = 0; late < BLIT_BATCH_PAYLOAD_WORDS;
		     late++) {
			if (!(w.words & (1U << late)))
				continue;
			batch_start();
			post_tag(&w, 1);
			for (unsigned i = 0; i < BLIT_BATCH_PAYLOAD_WORDS; i++)
				if (i != late && (w.words & (1U << i)))
					post_word(&w, 1, i);
			memcpy(before, ring, sizeof(ring));
			CHECK(batch_poll() == 0U);
			CHECK(memcmp(before, ring, sizeof(ring)) == 0);
			post_word(&w, 1, late);
			CHECK(batch_poll() == 1U);
			batch_drain();
			CHECK(batched.n == 1U);
			check_fields(&batched.data[0], &d, 1, batch_ops[op]);
		}
	}
}

/* Taking a slot clears its words and not its tag, so the next command in it
 * is not completed by what the last one left. */
static void test_batch_words_cleared(void)
{
	struct GFXData d = command(9);
	struct wire w = encode(&d, 9, OP_DRAWLINE, 1);

	batch_start();
	for (uint32_t n = 1; n <= 8; n++)
		produce(n, OP_DRAWLINE);
	CHECK(batch_poll() == 8U);
	for (uint32_t n = 1; n <= 8; n++) {
		check_cleared(n, 0x1ffU);
		CHECK(slot_of(n)[60] == n);
	}
	post_tag(&w, 9);
	CHECK(batch_poll() == 0U);
	post_words(&w, 9);
	CHECK(batch_poll() == 1U);
}

/* A slot keeps its own destination for any later operation that leaves it
 * out, until one brings another. */
static void test_batch_slot_reuse(void)
{
	batch_start();
	for (uint32_t n = 1; n <= 24U; n++) {
		uint8_t op = batch_ops[(n + n / 8U) % sizeof(batch_ops)];
		struct GFXData d = command(n);
		struct wire w = encode(&d, n, op, n <= 8U || n == 11U);

		post(&w, n);
		if (n % 8U)
			continue;
		CHECK(batch_poll() == 8U);
		batch_drain();
	}
	CHECK(batched.n == 24U);
	for (uint32_t n = 1; n <= 24U; n++) {
		uint8_t op = batch_ops[(n + n / 8U) % sizeof(batch_ops)];
		/* the command that last gave this slot its destination */
		uint32_t from = n <= 8U ? n :
			n >= 11U && (n - 11U) % 8U == 0U ? 11U :
			(n - 1U) % 8U + 1U;
		struct GFXData sent = command(n), target = command(from);

		sent.offset[0] = target.offset[0];
		memcpy(sent.pitch, target.pitch, sizeof(sent.pitch));
		CHECK(batched.op[n - 1U] == op);
		check_fields(&batched.data[n - 1U], &sent, n, op);
	}
}

/* Operations are taken as they appear, without waiting for a full ring, and a
 * kick leaves them queued. A slot without its tag is not taken, nor is one
 * past it. */
static void test_batch_partial_and_tail(void)
{
	batch_start();
	CHECK(batch_poll() == 0U);
	for (uint32_t n = 1; n <= 3; n++)
		produce(n, OP_FILLRECT);
	CHECK(batch_poll() == 3U);
	CHECK(batched.n == 0);
	/* the fourth operation's words, its tag still to come */
	struct GFXData d = command(4);
	struct wire w = encode(&d, 4, OP_FILLRECT, 1);
	post_words(&w, 4);
	CHECK(batch_poll() == 0U);
	produce(5, OP_FILLRECT);
	CHECK(batch_poll() == 0U);
	post_tag(&w, 4);
	batch_write(ZZ_BLITTER_BATCH_KICK);
	CHECK(batched.n == 0);
	CHECK(batch_poll() == 0U);
	batch_drain();
	check_batched(1, 5);
}

static void test_batch_before_sdk_request(void)
{
	batch_start();
	CHECK(batch_poll() == 0U); /* service loop saw an idle bus */
	produce(1, OP_FILLRECT);
	produce(2, OP_COPYRECT_NOMASK);
	/* The SDK sees a new request before the next service-loop pass.
	 * Its framebuffer read must see both draws, without a batch kick. */
	blit_batch_drain(&batch, &batch_queue, batch_draw, NULL);
	check_batched(1, 2);
	CHECK(batched.op[0] == OP_FILLRECT);
	CHECK(batched.op[1] == OP_COPYRECT_NOMASK);
	CHECK(batch_poll() == 0U);
}

/* Many times round the ring, past seq 0. A slot keeps its old tag until the
 * driver writes it again, so nothing is taken twice. */
static void test_batch_rollover(void)
{
	uint32_t n = 1;

	batch_start();
	while (n <= 528U) {
		for (unsigned i = 0; i < 8U; i++, n++)
			produce(n, OP_DRAWLINE);
		CHECK(batch_poll() == 8U);
		CHECK(batch_poll() == 0U);
		batch_drain();
	}
	check_batched(1, 528);

	/* and in steps that do not line up with the slots */
	batch_start();
	for (n = 1; n <= 525U; n++) {
		produce(n, OP_FILLRECT);
		if (n % 5U == 0U) {
			CHECK(batch_poll() == 5U);
			CHECK(batch_poll() == 0U);
		}
	}
	batch_drain();
	check_batched(1, 525);
}

/* Operations from the ring and from the register share one queue, and a full
 * one draws its oldest first. */
static void test_batch_order_and_full_queue(void)
{
	batch_start();
	for (uint32_t n = 1; n <= 8; n++)
		produce(n, OP_FILLRECT);
	CHECK(batch_poll() == 8U);
	CHECK(batched.n == 0);
	produce(9, OP_FILLRECT);
	CHECK(batch_poll() == 1U);
	check_batched(1, 1);
	mailbox = make(10);
	CHECK(blit_queue_submit(&batch_queue, OP_COPYRECT, &mailbox, batch_draw,
				NULL));
	check_batched(1, 2);
	batch_drain();
	check_batched(1, 10);
	CHECK(batched.op[9] == OP_COPYRECT);
}

/* A tag whose operation the queue does not take draws nothing, and the
 * operations after it still arrive. Its slot is cleared whole. */
static void test_batch_invalid_op(void)
{
	batch_start();
	produce(1, OP_FILLRECT);
	produce(2, OP_RECT_TEMPLATE);
	produce(3, OP_NONE);
	produce(4, 15);
	produce(5, OP_FILLRECT);
	CHECK(batch_poll() == 5U);
	for (uint32_t n = 2; n <= 4; n++)
		check_cleared(n, 0x1ffU);
	batch_drain();
	CHECK(batched.n == 2U);
	CHECK(batched.data[0].offset[0] == 1U);
	CHECK(batched.data[1].offset[0] == 5U);
}

/* Turning the queue off leaves the ring served: each operation is drawn as it
 * is taken. */
static void test_batch_queue_turned_off(void)
{
	batch_start();
	produce(1, OP_FILLRECT);
	CHECK(batch_poll() == 1U);
	blit_queue_control(&batch_queue, 0, batch_draw, NULL);
	check_batched(1, 1);
	produce(2, OP_INVERTRECT);
	produce(3, OP_COPYRECT);
	CHECK(batch_poll() == 2U);
	check_batched(1, 3);
	CHECK(blit_queue_empty(&batch_queue));
	check_cleared(2, 0x1ffU);
	check_cleared(3, 0x1ffU);
	CHECK(blit_batch_status(&batch, 1) == 0x5A420101U);
}

/* Enabling again draws the old session's work, clears every slot and starts at
 * seq 1. */
static void test_batch_enable_again(void)
{
	uint8_t expect[BLIT_BATCH_RING_BYTES];

	batch_start();
	for (uint32_t n = 1; n <= 8; n++)
		produce(n, OP_FILLRECT);
	CHECK(batch_poll() == 8U);
	produce(9, OP_FILLRECT);
	/* words of a command whose tag never came */
	struct GFXData d = command(10);
	struct wire w = encode(&d, 10, OP_DRAWLINE, 1);
	post_words(&w, 10);
	memset(expect, 0, sizeof(expect));
	batch_write(ZZ_BLITTER_BATCH_ENABLE);
	check_batched(1, 9);
	CHECK(memcmp(expect, ring, sizeof(ring)) == 0);
	CHECK(batch_poll() == 0U);
	produce(1, OP_FILLRECT);
	CHECK(batch_poll() == 1U);
}

/* Without an enable, on an unsupported card, with the queue off, for other
 * values and after a reset, the ring is left alone. */
static void test_batch_disabled_and_reset(void)
{
	uint8_t before[BLIT_BATCH_RING_BYTES];

	batch_start();
	blit_batch_reset(&batch);
	produce(1, OP_FILLRECT);
	memcpy(before, ring, sizeof(ring));
	CHECK(batch_poll() == 0U);
	batch_write(ZZ_BLITTER_BATCH_KICK);
	batch_write(1);
	batch_write(0xB100);
	blit_batch_write(&batch, &batch_queue, ZZ_BLITTER_BATCH_ENABLE, NULL,
			 batch_draw, NULL);
	CHECK(blit_batch_status(&batch, 1) == 0x5A420100U);
	CHECK(blit_batch_status(&batch, 0) == 0U);
	blit_queue_control(&batch_queue, 0, batch_draw, NULL);
	batch_write(ZZ_BLITTER_BATCH_ENABLE);
	CHECK(blit_batch_status(&batch, 1) == 0x5A420100U);
	CHECK(batch_poll() == 0U);
	CHECK(batched.n == 0);
	CHECK(memcmp(before, ring, sizeof(ring)) == 0);

	/* a reset ends an active session; a later tag is not taken */
	batch_start();
	produce(1, OP_FILLRECT);
	CHECK(batch_poll() == 1U);
	batch_drain();
	blit_batch_reset(&batch);
	blit_queue_reset(&batch_queue);
	produce(2, OP_FILLRECT);
	CHECK(batch_poll() == 0U);
	batch_drain();
	check_batched(1, 1);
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
	test_batch_descriptor();
	test_batch_high_bits();
	test_batch_tag_before_data();
	test_batch_words_cleared();
	test_batch_slot_reuse();
	test_batch_partial_and_tail();
	test_batch_before_sdk_request();
	test_batch_rollover();
	test_batch_order_and_full_queue();
	test_batch_invalid_op();
	test_batch_queue_turned_off();
	test_batch_enable_again();
	test_batch_disabled_and_reset();
	if (failures) {
		printf("blit_queue_test: %d failure(s)\n", failures);
		return 1;
	}
	printf("blit_queue_test: passed\n");
	return 0;
}
