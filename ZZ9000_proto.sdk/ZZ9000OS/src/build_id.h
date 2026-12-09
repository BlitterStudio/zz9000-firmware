/*
 * Firmware build id for the config query interface.
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BUILD_ID_H
#define BUILD_ID_H

#include <stdint.h>

/* Answer ZZ_CONFIG_KEY_BUILD_ID_HI, _MID, _LO and ZZ_CONFIG_KEY_BUILD_DIRTY
 * (zz_config.h) from the two build strings the Makefile passes in as
 * ZZ9000_BUILD_GIT and ZZ9000_BUILD_DIRTY.
 *
 * build_git is a build id when it is exactly 12 hex digits. The three id
 * keys then return its 16-bit words, most significant first, with
 * *present = 1: "e584154ba767" gives 0xe584, 0x154b, 0xa767. Any other
 * string (a build outside a git checkout passes "unknown") gives value 0
 * and *present = 0 on all three.
 *
 * For ZZ_CONFIG_KEY_BUILD_DIRTY, build_dirty "clean" gives 0 and "dirty"
 * gives 1, both with *present = 1. Any other string gives value 0 and
 * *present = 0.
 *
 * Any other key gives value 0 and *present = 0. */
uint16_t build_id_query(uint16_t key, const char *build_git,
	const char *build_dirty, uint16_t *present);

#endif
