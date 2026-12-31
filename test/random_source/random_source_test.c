/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "random_source.h"
#include "vectors.h"

#define CHECK(c) do { if (!(c)) { \
	printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static uint32_t state, taken, bad_from, bad_count, bad_every;
static uint16_t bad_code;

/* The sequence of vectors.py, with one code forced for a stretch. */
static uint16_t sample(void)
{
	uint32_t i = taken++;

	state = state * 1103515245U + 12345U;
	if (i >= bad_from && i - bad_from < bad_count &&
	    (i - bad_from) % bad_every == 0)
		return bad_code;
	return (uint16_t)((2600U + ((state >> 16) & 15U)) << 4 |
	                  ((state >> 24) & 15U));
}

static uint16_t two_of_three(void)
{
	uint32_t i = taken++;

	state = state * 1103515245U + 12345U;
	if (i % 3U != 2U)
		return 100U << 4;
	return (uint16_t)((2600U + ((state >> 16) & 15U)) << 4);
}

static int seed(uint32_t from, uint32_t count, uint32_t every)
{
	state = 1U;
	taken = 0;
	bad_from = from;
	bad_count = count;
	bad_every = every;
	bad_code = 100U << 4;
	return random_source_seed(sample, "zz9000", 6U);
}

int main(void)
{
	uint8_t out[258], other[32], again[32];

	/* Nothing before a seed, and the buffer is left alone. */
	memset(out, 0xa5, sizeof(out));
	CHECK(!random_source_ready());
	CHECK(random_source_bytes(out, 32U) == -1 && out[0] == 0xa5);

	/* An independent implementation gives the same bytes. */
	CHECK(seed(0, 0, 1U) == 1 && random_source_ready());
	CHECK(taken == RANDOM_SOURCE_SAMPLES);
	CHECK(random_source_bytes(out + 1, 256U) == 0);
	CHECK(!memcmp(out + 1, first, 256U));
	CHECK(out[0] == 0xa5 && out[257] == 0xa5);
	CHECK(random_source_bytes(out, 1U) == 0 && out[0] == second[0]);
	CHECK(random_source_bytes(out, 33U) == 0 && !memcmp(out, third, 33U));

	/* A repeated code: 30 in a row pass, 31 fail, anywhere in the run. */
	CHECK(seed(1000U, 30U, 1U) == 1);
	CHECK(seed(1000U, 31U, 1U) == 0 && !random_source_ready());
	CHECK(random_source_bytes(out, 32U) == -1);
	CHECK(seed(RANDOM_SOURCE_SAMPLES - 31U, 31U, 1U) == 0);
	CHECK(seed(2033U, 31U, 1U) == 0);	/* across the two halves */
	CHECK(seed(0, RANDOM_SOURCE_SAMPLES, 1U) == 0);

	/* Every second sample equal passes both limits. Two of three do not:
	 * 341 of a window of 512, never 31 in a row. */
	CHECK(seed(0, RANDOM_SOURCE_SAMPLES, 2U) == 1);
	taken = 0;
	state = 1U;
	CHECK(random_source_seed(two_of_three, NULL, 0) == 0);

	/* One changed sample and a changed extra both change the output. */
	CHECK(seed(0, 0, 1U) == 1 && random_source_bytes(out, 32U) == 0);
	CHECK(seed(4095U, 1U, 1U) == 1 && random_source_bytes(other, 32U) == 0);
	CHECK(memcmp(out, other, 32U));
	state = 1U;
	taken = 0;
	bad_count = 0;
	CHECK(random_source_seed(sample, "zz9001", 6U) == 1);
	CHECK(random_source_bytes(again, 32U) == 0 && memcmp(out, again, 32U));
	CHECK(random_source_seed(sample, out, 33U) == 0);
	printf("random_source_test: ok\n");
	return 0;
}
