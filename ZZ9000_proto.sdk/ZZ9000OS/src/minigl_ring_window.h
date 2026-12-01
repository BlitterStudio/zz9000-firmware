/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef MINIGL_RING_WINDOW_H
#define MINIGL_RING_WINDOW_H

/* By default, the command window uses the BSP's Normal inner and outer
 * non-cacheable type. Stores are published with a DSB and PL310 Cache Sync.
 * Set to 0 to retain inner write-back and clean L1 by address before sync. */
#ifndef ZZ9000_MINIGL_RING_WINDOW_INNER_NC
#define ZZ9000_MINIGL_RING_WINDOW_INNER_NC 1
#endif

#endif
