/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The queue of blitter operations that the firmware draws after it has
 * acknowledged their register write (REG_ZZ_BLITTER_ASYNC,
 * docs/async-blit.md). Each entry holds its own copy of the head of struct
 * GFXData, so the driver may write the next call's descriptor at once.
 *
 * No hardware dependencies: the caller passes the functions that draw and
 * that look at the card. test/rtg/blit_queue_test.c runs it on the host.
 */
#ifndef ZZ_BLIT_QUEUE_H
#define ZZ_BLIT_QUEUE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "gfx.h"
#include "zz_regs.h"

#define BLIT_QUEUE_DEPTH 8U
/* The queued operations read nothing of struct GFXData past this. */
#define BLIT_QUEUE_HEAD_BYTES offsetof(struct GFXData, clut1)

/* Draws one operation; it may change the descriptor head it is given. */
typedef void (*blit_queue_draw_fn)(void *ctx, uint16_t op,
				   struct GFXData *data);

struct blit_queue_entry {
	_Alignas(4) uint8_t head[BLIT_QUEUE_HEAD_BYTES];
	uint16_t op;
};

struct blit_queue {
	struct blit_queue_entry entry[BLIT_QUEUE_DEPTH];
	uint8_t first; /* the oldest entry */
	uint8_t count;
	uint8_t on;
};

static inline int blit_queue_op_qualifies(uint16_t op)
{
	switch (op) {
	case OP_FILLRECT:
	case OP_COPYRECT:
	case OP_COPYRECT_NOMASK:
	case OP_INVERTRECT:
	case OP_DRAWLINE:
		return 1;
	default:
		return 0;
	}
}

static inline int blit_queue_empty(const struct blit_queue *q)
{
	return q->count == 0U;
}

static inline int blit_queue_full(const struct blit_queue *q)
{
	return q->count == BLIT_QUEUE_DEPTH;
}

/* Draw the oldest entry. Returns 0 when there was none. */
static inline int blit_queue_run_one(struct blit_queue *q,
				     blit_queue_draw_fn draw, void *ctx)
{
	struct blit_queue_entry *e;

	if (blit_queue_empty(q))
		return 0;
	e = &q->entry[q->first];
	draw(ctx, e->op, (struct GFXData *)(void *)e->head);
	q->first = (uint8_t)((q->first + 1U) % BLIT_QUEUE_DEPTH);
	q->count--;
	return 1;
}

/* Draw everything queued, in order. Returns 0 when there was nothing. */
static inline int blit_queue_drain(struct blit_queue *q,
				   blit_queue_draw_fn draw, void *ctx)
{
	int drew = 0;

	while (blit_queue_run_one(q, draw, ctx))
		drew = 1;
	return drew;
}

/* Add an entry for op and return its descriptor head for the caller to fill;
 * a full queue draws its oldest entry first to make room. */
static inline uint8_t *blit_queue_push(struct blit_queue *q, uint16_t op,
				       blit_queue_draw_fn draw, void *ctx)
{
	struct blit_queue_entry *e;

	if (blit_queue_full(q))
		(void)blit_queue_run_one(q, draw, ctx);
	e = &q->entry[(q->first + q->count) % BLIT_QUEUE_DEPTH];
	e->op = op;
	q->count++;
	return e->head;
}

/* An operation written to REG_ZZ_BLITTER_DMA_OP. Returns 1 when it is
 * queued. Returns 0 when the caller has to draw it now, after everything
 * queued, which has been drawn by then. */
static inline int blit_queue_submit(struct blit_queue *q, uint16_t op,
				    const void *gfxdata,
				    blit_queue_draw_fn draw, void *ctx)
{
	if (!q->on || !blit_queue_op_qualifies(op)) {
		(void)blit_queue_drain(q, draw, ctx);
		return 0;
	}
	memcpy(blit_queue_push(q, op, draw, ctx), gfxdata,
	       BLIT_QUEUE_HEAD_BYTES);
	return 1;
}

/* After the acknowledge: draw the oldest entries until the Amiga asks for
 * something again. bitmap_work says that the rest of this pass of the service
 * loop reads or writes a bitmap with no request behind it; everything queued
 * comes before that, so it is all drawn then, whatever the Amiga asks for
 * meanwhile. Returns 1 when something was drawn. */
static inline int blit_queue_run_after_ack(struct blit_queue *q,
					   int bitmap_work,
					   int (*request_pending)(void),
					   blit_queue_draw_fn draw, void *ctx)
{
	int drew = 0;

	while (!blit_queue_empty(q) && (bitmap_work || !request_pending())) {
		(void)blit_queue_run_one(q, draw, ctx);
		drew = 1;
	}
	return drew;
}

/* Draw everything queued ahead of a request that may be answered from the
 * card's status word. Drawing takes time and the word carries the vertical
 * blank bit, so *status is sampled again when anything was drawn, here or,
 * as drawn says, since it was read. Returns 0 when nothing was. */
static inline int blit_queue_drain_status(struct blit_queue *q,
					  uint32_t *status,
					  uint32_t (*sample)(void), int drawn,
					  blit_queue_draw_fn draw, void *ctx)
{
	if (!blit_queue_drain(q, draw, ctx) && !drawn)
		return 0;
	*status = sample();
	return 1;
}

/* A write to REG_ZZ_BLITTER_ASYNC: 1 on, 0 off, other values ignored. */
static inline void blit_queue_control(struct blit_queue *q, uint16_t value,
				      blit_queue_draw_fn draw, void *ctx)
{
	(void)blit_queue_drain(q, draw, ctx);
	if (value <= 1U)
		q->on = (uint8_t)value;
}

/* A read of REG_ZZ_BLITTER_ASYNC: nothing is left to draw when it returns. */
static inline uint32_t blit_queue_sync(struct blit_queue *q,
				       blit_queue_draw_fn draw, void *ctx)
{
	(void)blit_queue_drain(q, draw, ctx);
	return ZZ_BLITTER_ASYNC_MAGIC | q->on;
}

/* Amiga reset: off, and nothing left that could be drawn later. */
static inline void blit_queue_reset(struct blit_queue *q)
{
	q->first = 0U;
	q->count = 0U;
	q->on = 0U;
}

#endif
