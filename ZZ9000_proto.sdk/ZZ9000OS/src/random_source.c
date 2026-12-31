/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <string.h>

#include "random_source.h"
#include "sdk_crypto.h"

#define DIGEST SDK_SHA256_DIGEST_SIZE
#define EXTRA_MAX 32U
#define SEED_MAX (2U * DIGEST + EXTRA_MAX)

/* SP 800-90B 4.4 at 1 bit per sample, false alarm rate 2^-30: the same code
 * 31 times in a row, or 325 times in a window of 512. */
#define REPEAT_LIMIT 31U
#define WINDOW 512U
#define WINDOW_LIMIT 325U

static struct {
	uint8_t key[DIGEST];
	uint8_t v[DIGEST];
	int ready;
} drbg;

struct health {
	uint16_t last, reference;
	uint32_t repeats, seen, matches;
	int failed;
};

static void wipe(void *p, uint32_t length)
{
	memset(p, 0, length);
	__asm__ __volatile__("" : : "r"(p) : "memory");
}

static void health_add(struct health *h, uint16_t code)
{
	h->repeats = h->repeats && code == h->last ? h->repeats + 1U : 1U;
	h->last = code;
	if (h->repeats >= REPEAT_LIMIT)
		h->failed = 1;
	if (h->seen == 0) {
		h->reference = code;
		h->matches = 0;
	}
	if (code == h->reference && ++h->matches >= WINDOW_LIMIT)
		h->failed = 1;
	h->seen = (h->seen + 1U) % WINDOW;
}

/* key = HMAC(key, v || tag || data); v = HMAC(key, v) */
static void drbg_mix(uint8_t tag, const uint8_t *data, uint32_t length)
{
	uint8_t message[DIGEST + 1U + SEED_MAX];
	uint8_t next[DIGEST];

	memcpy(message, drbg.v, DIGEST);
	message[DIGEST] = tag;
	if (length)
		memcpy(message + DIGEST + 1U, data, length);
	sdk_hmac_sha256(drbg.key, DIGEST, message, DIGEST + 1U + length, next);
	memcpy(drbg.key, next, DIGEST);
	sdk_hmac_sha256(drbg.key, DIGEST, drbg.v, DIGEST, next);
	memcpy(drbg.v, next, DIGEST);
	wipe(message, sizeof(message));
	wipe(next, sizeof(next));
}

static void drbg_update(const uint8_t *data, uint32_t length)
{
	drbg_mix(0x00, data, length);
	if (length)
		drbg_mix(0x01, data, length);
}

int random_source_seed(uint16_t (*sample)(void), const void *extra,
                       uint32_t extra_length)
{
	struct health health = { 0 };
	sdk_sha256_context_t hash;
	uint8_t seed[SEED_MAX];
	uint32_t half, i;

	drbg.ready = 0;
	if (extra_length > EXTRA_MAX)
		return 0;
	for (half = 0; half < 2U; half++) {
		sdk_sha256_init(&hash);
		for (i = 0; i < RANDOM_SOURCE_SAMPLES / 2U; i++) {
			uint16_t raw = sample();
			uint8_t bytes[2] = { (uint8_t)raw, (uint8_t)(raw >> 8) };

			health_add(&health, raw >> 4);
			sdk_sha256_update(&hash, bytes, sizeof(bytes));
		}
		sdk_sha256_final(&hash, seed + half * DIGEST);
	}
	if (!health.failed) {
		if (extra_length)
			memcpy(seed + 2U * DIGEST, extra, extra_length);
		memset(drbg.key, 0x00, DIGEST);
		memset(drbg.v, 0x01, DIGEST);
		drbg_update(seed, 2U * DIGEST + extra_length);
		drbg.ready = 1;
	}
	wipe(&hash, sizeof(hash));
	wipe(seed, sizeof(seed));
	return drbg.ready;
}

int random_source_ready(void)
{
	return drbg.ready;
}

int random_source_bytes(void *out, uint32_t length)
{
	uint8_t *p = out;
	uint8_t next[DIGEST];

	if (!drbg.ready)
		return -1;
	while (length) {
		uint32_t n = length < DIGEST ? length : DIGEST;

		sdk_hmac_sha256(drbg.key, DIGEST, drbg.v, DIGEST, next);
		memcpy(drbg.v, next, DIGEST);
		memcpy(p, next, n);
		p += n;
		length -= n;
	}
	/* A later look at the state does not give these bytes away. */
	drbg_update(NULL, 0);
	wipe(next, sizeof(next));
	return 0;
}
