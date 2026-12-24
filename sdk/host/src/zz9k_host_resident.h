/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZZ9K_HOST_RESIDENT_H
#define ZZ9K_HOST_RESIDENT_H

#include "zz9k/host.h"

/* The resident registry is the sole owner of these raw transports. */
int zz9k_resident_find_board(uint32_t address, ZZ9KBoard *board,
                             int *is_default);
int zz9k_resident_open_board(ZZ9KContext **ctx, const ZZ9KBoard *board);

#endif
