/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The consumer of batched blits (REG_ZZ_BLITTER_BATCH, docs/async-blit.md).
 * The driver writes operations into a ring in card memory without a register
 * write for each one; the firmware takes them into the blit queue.
 *
 * Each slot holds up to nine payload words and, at its end, a tag, all big
 * endian. Writes to card memory can arrive in any order, the tag before the
 * payload, so every payload word of a command has bit 31 set and its other 31
 * bits as they are. The tag holds, from bit 31 down:
 *
 *   31..24  seq
 *   23      words 7 and 8 are written
 *   22..20  bit 31 of words 8, 7, 6
 *   19..16  op
 *   15..10  bit 31 of words 5..0
 *    9..8   colour mode
 *    7..0   minterm of OP_COPYRECT_NOMASK, mask of the other operations
 *
 * The words are these fields of struct GFXData:
 *
 *   0       x[0], x[1]
 *   1       y[0], y[1]
 *   2       fill, line: rgb[0]; copies: x[2], y[2]
 *   3       copies: offset[1]; line: rgb[1]
 *   4, 5    line: user[0..3]
 *   6       line: u8_user[0..3]
 *   7       offset[0]
 *   8       pitch[0], pitch[1]
 *
 * The firmware keeps words 7 and 8 for each slot, so a command with the same
 * destination as the slot's last one leaves them out.
 *
 * A slot is taken once its tag has the expected seq and each word of the
 * command has bit 31; the firmware then clears those words. The first
 * operation has seq 1, seq wraps through 0, and operation seq is in slot
 * (seq - 1) & 7. The driver writes a slot again only after a kick.
 *
 * No hardware dependencies: the caller passes the ring and the functions that
 * draw. test/rtg/blit_queue_test.c runs it on the host.
 */
#ifndef ZZ_BLIT_BATCH_H
#define ZZ_BLIT_BATCH_H

#include "blit_queue.h"

#define BLIT_BATCH_SLOTS 8U
#define BLIT_BATCH_SLOT_BYTES 64U
#define BLIT_BATCH_RING_BYTES (BLIT_BATCH_SLOTS * BLIT_BATCH_SLOT_BYTES)
/* The ring's place after the start of struct GFXData in card memory. */
#define BLIT_BATCH_RING_OFFSET 0x1000U
#define BLIT_BATCH_PAYLOAD_WORDS 9U
#define BLIT_BATCH_TARGET_WORDS 0x180U /* words 7 and 8, as a bit mask */
#define BLIT_BATCH_TAG_OFFSET (BLIT_BATCH_SLOT_BYTES - 4U)

_Static_assert(BLIT_BATCH_PAYLOAD_WORDS * 4U <= BLIT_BATCH_TAG_OFFSET,
	       "the payload ends before the tag");
_Static_assert(sizeof(struct GFXData) <= BLIT_BATCH_RING_OFFSET,
	       "the ring is past struct GFXData");

struct blit_batch {
	uint8_t *ring; /* NULL while inactive */
	uint8_t seq;   /* of the next operation */
	/* words 7 and 8 last written to each slot */
	uint8_t target[BLIT_BATCH_SLOTS][8];
};

/* Stores to the ring are complete before anything that follows. */
static inline void blit_batch_dsb(void)
{
#ifdef __arm__
	__asm__ __volatile__("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

/* The words an operation writes without a destination; 0 for an operation
 * that cannot be queued. */
static inline uint32_t blit_batch_op_words(uint8_t op)
{
	switch (op) {
	case OP_INVERTRECT:
		return 0x03U;
	case OP_FILLRECT:
		return 0x07U;
	case OP_COPYRECT:
	case OP_COPYRECT_NOMASK:
		return 0x0fU;
	case OP_DRAWLINE:
		return 0x7fU;
	default:
		return 0U;
	}
}

/* Put words 0..6 of a command where struct GFXData has them. */
static inline void blit_batch_unpack(uint8_t *head, uint8_t op,
				     const uint8_t *payload)
{
	memcpy(head + offsetof(struct GFXData, x), payload, 4U);
	memcpy(head + offsetof(struct GFXData, y), payload + 4U, 4U);
	switch (op) {
	case OP_FILLRECT:
		memcpy(head + offsetof(struct GFXData, rgb), payload + 8U, 4U);
		break;
	case OP_COPYRECT:
	case OP_COPYRECT_NOMASK:
		memcpy(head + offsetof(struct GFXData, x[2]), payload + 8U, 2U);
		memcpy(head + offsetof(struct GFXData, y[2]), payload + 10U, 2U);
		memcpy(head + offsetof(struct GFXData, offset[1]),
		       payload + 12U, 4U);
		break;
	case OP_DRAWLINE:
		memcpy(head + offsetof(struct GFXData, rgb), payload + 8U, 8U);
		memcpy(head + offsetof(struct GFXData, user), payload + 16U, 8U);
		memcpy(head + offsetof(struct GFXData, u8_user), payload + 24U,
		       4U);
		break;
	}
}

/* Amiga reset: inactive. The ring is not touched again. */
static inline void blit_batch_reset(struct blit_batch *b)
{
	b->ring = NULL;
	b->seq = 0U;
}

/* A read of REG_ZZ_BLITTER_BATCH. supported: the whole Zorro III scratch area
 * is there to hold the ring. */
static inline uint32_t blit_batch_status(const struct blit_batch *b,
					 int supported)
{
	if (!supported)
		return 0U;
	return ZZ_BLITTER_BATCH_MAGIC | (b->ring != NULL);
}

/* Take the ready slots, in order, into the queue; with the queue off each is
 * drawn here. A tag with an operation that cannot be queued uses up its seq
 * and draws nothing. Returns how many slots were taken. */
static inline unsigned blit_batch_poll(struct blit_batch *b,
				       struct blit_queue *q,
				       blit_queue_draw_fn draw, void *ctx)
{
	unsigned taken;

	if (b->ring == NULL)
		return 0U;
#ifdef __arm__
	/* Read the tag after the Zorro status or SDK request tail that
	 * ordered this poll, even if the CPU speculates a DDR load. */
	__asm__ __volatile__("dmb sy" ::: "memory");
#endif
	for (taken = 0U; taken < BLIT_BATCH_SLOTS; taken++) {
		unsigned index = (b->seq - 1U) % BLIT_BATCH_SLOTS;
		uint8_t *slot = b->ring + index * BLIT_BATCH_SLOT_BYTES;
		uint8_t payload[BLIT_BATCH_PAYLOAD_WORDS * 4U];
		uint32_t word = *(const volatile uint32_t *)(const void *)
			(slot + BLIT_BATCH_TAG_OFFSET);
		uint8_t tag[4];
		uint32_t high, words, clear;
		uint8_t op, *head;

		memcpy(tag, &word, sizeof(tag));
		if (tag[0] != b->seq)
			break;
		op = tag[1] & 0x0fU;
		/* bit i is bit 31 of word i */
		high = (uint32_t)(tag[2] >> 2) | (uint32_t)(tag[1] & 0x70U) << 2;
		words = blit_batch_op_words(op);
		if (words != 0U && (tag[1] & 0x80U) != 0U)
			words |= BLIT_BATCH_TARGET_WORDS;

		/* One load for each word: its bit 31 says that the rest of it
		 * is there, in whatever order the writes arrived. */
		for (unsigned i = 0U; i < BLIT_BATCH_PAYLOAD_WORDS; i++) {
			uint8_t *p = payload + 4U * i;

			if ((words & (1U << i)) == 0U)
				continue;
			word = *(const volatile uint32_t *)(const void *)
				(slot + 4U * i);
			memcpy(p, &word, sizeof(word));
			if ((p[0] & 0x80U) == 0U)
				return taken;
			p[0] = (uint8_t)((p[0] & 0x7fU) |
					 ((high >> i) & 1U) << 7);
		}
		/* An unknown command may have written any of them. */
		clear = words != 0U ? words :
			(1U << BLIT_BATCH_PAYLOAD_WORDS) - 1U;
		for (unsigned i = 0U; i < BLIT_BATCH_PAYLOAD_WORDS; i++)
			if ((clear & (1U << i)) != 0U)
				*(volatile uint32_t *)(void *)(slot + 4U * i) =
					0U;
		b->seq++;
		if (words == 0U)
			continue;

		if ((words & BLIT_BATCH_TARGET_WORDS) != 0U)
			memcpy(b->target[index], payload + 28U, 8U);
		head = blit_queue_push(q, op, draw, ctx);
		blit_batch_unpack(head, op, payload);
		memcpy(head + offsetof(struct GFXData, offset),
		       b->target[index], 4U);
		memcpy(head + offsetof(struct GFXData, pitch),
		       b->target[index] + 4U, 4U);
		head[offsetof(struct GFXData, u8_user[GFXDATA_U8_COLORMODE])] =
			tag[2] & 3U;
		head[op == OP_COPYRECT_NOMASK ?
		     offsetof(struct GFXData, minterm) :
		     offsetof(struct GFXData, mask)] = tag[3];
		if (!q->on)
			(void)blit_queue_drain(q, draw, ctx);
	}
	return taken;
}

/* An SDK request can arrive after the service loop's first poll.
 * Include the commands published in the meantime, even without a kick. */
static inline void blit_batch_drain(struct blit_batch *b, struct blit_queue *q,
				    blit_queue_draw_fn draw, void *ctx)
{
	(void)blit_batch_poll(b, q, draw, ctx);
	(void)blit_queue_drain(q, draw, ctx);
}

/* A write to REG_ZZ_BLITTER_BATCH, after this pass's blit_batch_poll.
 * Only ENABLE needs the ring address (NULL if unsupported). */
static inline void blit_batch_write(struct blit_batch *b, struct blit_queue *q,
				    uint16_t value, uint8_t *ring,
				    blit_queue_draw_fn draw, void *ctx)
{
	if (value == ZZ_BLITTER_BATCH_KICK) {
		/* The words are cleared before the MMIO acknowledge lets the
		 * 68k write the slots again: a later clear would wipe a new
		 * word. The operations need not be drawn yet. */
		blit_batch_dsb();
		return;
	}
	if (value != ZZ_BLITTER_BATCH_ENABLE || ring == NULL)
		return;
	(void)blit_queue_drain(q, draw, ctx);
	blit_batch_reset(b);
	if (!q->on)
		return;
	for (unsigned i = 0U; i < BLIT_BATCH_RING_BYTES; i += 4U)
		*(volatile uint32_t *)(void *)(ring + i) = 0U;
	/* The ring is clear before the driver can write into it. */
	blit_batch_dsb();
	b->ring = ring;
	b->seq = 1U;
}

#endif
