/*
 * The block-store administration of zz9k-blockstore on the mailbox: the
 * SDK_OP_APP_BLOCK_* ops (sdk_mailbox.h), served by block_store.c. Each op
 * is deferred to core 1 as a block-store job (block_store_job.h) and
 * completes when the job has run. CREATE_STATUS reads the create's state
 * between jobs. This header has no AAR or FatFs types.
 *
 * Every multi-byte field is big-endian; a name is NUL-padded in
 * BLOCK_ADMIN_NAME_BYTES. Each reply but LIST's and CREATE_STATUS's is the
 * AAR_E_* detail as an int32 at offset 0, and the status is OK,
 * BAD_REQUEST (AAR_E_INVAL), NOT_FOUND (AAR_E_NOENT), BUSY (AAR_E_BUSY) or
 * IO_ERROR (every other detail).
 *   LIST           req: index. reply: total, sector count, AAR_BLOCKF_*
 *                  flags, sector size, name at 16. NOT_FOUND with the
 *                  total alone once index >= total.
 *   CREATE         req: sectors, name at 4. Opens the file and starts the
 *                  create; the zeros are written later, in steps of core-1
 *                  jobs (block_store_create_step).
 *   CREATE_STATUS  reply: state (0 none, 1 running, 2 finished), sectors
 *                  done, sectors total, result, name at 16.
 *   DELETE         req: name.
 *   PROTECT        req: 1 to set, 0 to clear the read-only attribute; name
 *                  at 4.
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BLOCK_STORE_ADMIN_H
#define BLOCK_STORE_ADMIN_H

#include <stdint.h>

/* Offsets from SDK_OP_APP_BLOCK_LIST. */
#define BLOCK_ADMIN_LIST          0u
#define BLOCK_ADMIN_CREATE        1u
#define BLOCK_ADMIN_CREATE_STATUS 2u
#define BLOCK_ADMIN_DELETE        3u
#define BLOCK_ADMIN_PROTECT       4u
#define BLOCK_ADMIN_OPS           5u

#define BLOCK_ADMIN_NAME_BYTES    16u
#define BLOCK_ADMIN_REPLY_BYTES   48u

/* One op: `req` holds `req_len` payload bytes, the reply goes to `reply`
 * (BLOCK_ADMIN_REPLY_BYTES) with its length in *reply_len. Returns the
 * SDK_STATUS_* of the completion. Runs in a core-1 job. */
uint16_t block_store_admin(uint32_t op, const volatile uint8_t *req,
			   uint16_t req_len, uint8_t *reply,
			   uint16_t *reply_len);
/* The reply of an op that could not be queued for core 1: BUSY with
 * AAR_E_BUSY. */
uint16_t block_store_admin_busy(uint8_t *reply, uint16_t *reply_len);

#endif /* BLOCK_STORE_ADMIN_H */
