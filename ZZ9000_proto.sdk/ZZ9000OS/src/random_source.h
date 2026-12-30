/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Random bytes for keys: an HMAC-DRBG with SHA-256 (NIST SP 800-90A), seeded
 * once at boot from converter noise. Core 0 seeds it before core 1 starts;
 * after that only the app API uses it, under the API lock.
 */
#ifndef RANDOM_SOURCE_H
#define RANDOM_SOURCE_H

#include <stdint.h>

/* 4096 samples: two halves of 2048, and each half fills a 256-bit digest. The
 * health tests assume at least 1 bit of min-entropy per sample; the
 * temperature channel measured 1.87 (docs/app-runtime.md). */
#define RANDOM_SOURCE_SAMPLES 4096U

/* `sample` returns one 16-bit XADC conversion with the 12-bit code on top.
 * `extra` (at most 32 bytes) separates boots and cards and counts for no
 * entropy. Returns 1 when the noise passed the health tests and the generator
 * is ready, 0 when it stays unavailable. */
int random_source_seed(uint16_t (*sample)(void), const void *extra,
                       uint32_t extra_length);

int random_source_ready(void);

/* Fills out with length bytes. Returns 0, or -1 without a seed. */
int random_source_bytes(void *out, uint32_t length);

#endif
