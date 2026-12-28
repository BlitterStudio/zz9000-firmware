/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "build_id.h"

#include <string.h>

#include "zz_config.h"

#define BUILD_ID_DIGITS 12

static int hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* Split a 12-digit id into three words, most significant first. The
 * terminator is no hex digit, so a short string ends the loop early. */
static int build_id_words(const char *build_git, uint16_t words[3])
{
	int i;

	words[0] = words[1] = words[2] = 0;
	for (i = 0; i < BUILD_ID_DIGITS; i++) {
		int digit = hex_digit(build_git[i]);

		if (digit < 0)
			return 0;
		words[i / 4] = (uint16_t)((words[i / 4] << 4) | digit);
	}
	return build_git[BUILD_ID_DIGITS] == '\0';
}

uint16_t build_id_query(uint16_t key, const char *build_git,
	const char *build_dirty, uint16_t *present)
{
	uint16_t words[3];

	*present = 0;
	switch (key) {
	case ZZ_CONFIG_KEY_BUILD_ID_HI:
	case ZZ_CONFIG_KEY_BUILD_ID_MID:
	case ZZ_CONFIG_KEY_BUILD_ID_LO:
		if (!build_id_words(build_git, words))
			return 0;
		*present = 1;
		return words[key - ZZ_CONFIG_KEY_BUILD_ID_HI];
	case ZZ_CONFIG_KEY_BUILD_DIRTY:
		if (strcmp(build_dirty, "dirty") == 0) {
			*present = 1;
			return 1;
		}
		*present = strcmp(build_dirty, "clean") == 0;
		return 0;
	default:
		return 0;
	}
}
