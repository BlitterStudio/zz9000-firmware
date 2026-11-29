/*
 * Test controls for the in-memory FatFs mock.
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef FATFS_MOCK_H
#define FATFS_MOCK_H

#include "ff.h"

/* Wipe the in-memory volume and clear any injected faults. */
void mock_reset(void);

/* Add a file at `path` carrying an opaque `tag` (used by tests to track
 * which firmware image ended up where). Returns 1 on success. */
int mock_add_file(const char *path, const char *tag);

/* 1 if `path` currently exists on the mock volume. */
int mock_exists(const char *path);

/* The tag of `path`, or "" if it does not exist. */
const char *mock_tag(const char *path);

/* Make the `nth` (1-based) subsequent f_rename call fail with FR_DISK_ERR.
 * 0 disables fault injection. Reset by mock_reset(). */
void mock_fail_rename_at(int nth);

/* Make the next f_write append only its first `bytes` bytes and report
 * that count, as FatFs does when the volume fills up. One write only. */
void mock_short_write_next(unsigned bytes);

/* Bytes written to `path` through f_write since it was opened: *len is
 * the total, and up to MOCK_DATA_MAX of them are kept. NULL if absent. */
#define MOCK_DATA_MAX 512
const unsigned char *mock_data(const char *path, unsigned *len);

#endif /* FATFS_MOCK_H */
