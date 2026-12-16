/*
 * AAR block-store work as core-1 jobs, and the one owner of the SD card.
 *
 * Core 0 answers every Zorro register cycle of the Amiga, and the FPGA holds
 * the cycle (DTACK) until it does, with no timeout. An SD write can take a
 * large part of a second, so core 0 never does the block stores' FatFs or SD
 * work: it decides what runs next and queues it on core 1's task queue, and
 * core 1 runs it. From that enqueue until core 0 harvests the completion,
 * the card and FatFs are core 1's (sd_card_core1_owned()), and core 0's own
 * users of the card (zzsd.device, the scene and configuration saves, the
 * boot loader's reads) wait; zzsd.device reads BUSY meanwhile.
 *
 * A job is one bounded unit: one request of an app's channel, the closes of
 * an ended app's channel, one step of a running create (TASKQ_OP_BSTORE), or
 * one administration op of zz9k-blockstore (its SDK_OP_APP_BLOCK_* op,
 * deferred to core 1 with the client's request id). Core 0 queues the next
 * internal job only once the card is free again, after zzsd.device, a
 * firmware update and the scene saves had their turn.
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef BLOCK_STORE_JOB_H
#define BLOCK_STORE_JOB_H

#include <stdint.h>

enum block_store_job_kind {
	BLOCK_JOB_CHANNEL = 1,  /* the posted request of app channel `channel` */
	BLOCK_JOB_RELEASE,      /* the stores of an ended app's channel */
	BLOCK_JOB_CREATE_STEP   /* one step of the running create */
};

/* The params of a TASKQ_OP_BSTORE task. */
struct block_store_job {
	uint32_t kind;
	uint32_t channel;
};

/* The params of a deferred administration op: its request payload. */
#define BLOCK_JOB_ADMIN_BYTES 44u
struct block_store_admin_job {
	uint32_t len;
	uint8_t payload[BLOCK_JOB_ADMIN_BYTES];
};

/* ---- Core 0 ------------------------------------------------------------- */

/* 1 while core 1 owns the SD card and FatFs: a firmware update job or a
 * block-store job is queued, running, or finished and not yet harvested. */
int sd_card_core1_owned(void);

/* The main loop, when zzsd.device has nothing pending: queues the next
 * internal job (a posted channel request, then an ended app's release, then
 * a create step) if the card is free. Never touches the card. */
void block_store_jobs_poll(void);

/* A job was queued in task slot `slot` (block_store_jobs_poll, or the
 * mailbox for an administration op): the card is core 1's until
 * block_store_job_done(slot). */
void block_store_job_queued(int slot);

/* Core 0 harvested task slot `slot`: `ok` is 0 when the task failed (core 1
 * faulted in it). A slot that holds no block-store job is ignored, and a
 * second call for the same slot does nothing. */
void block_store_job_done(int slot, int ok);

/* The task queue was dropped (Amiga reset): no job holds the card. A channel
 * request still posted is queued again by the next poll. */
void block_store_jobs_forget(void);

/* Queues `job` as a TASK_LONG TASKQ_OP_BSTORE task for core 1: the slot, or
 * -1 when the queue is full or core 1 is not running. Provided by the task
 * queue's owner (sdk_mailbox.c); the host suites bring their own. */
int block_store_job_submit(const struct block_store_job *job);

/* ---- Core 1 ------------------------------------------------------------- */

/* Runs a TASKQ_OP_BSTORE task; the result is in the channel or the create
 * state, so the completion carries none. A channel request, a create step
 * and an administration op run through scheduler_core1_run_unlocked; the
 * release of an ended app's channel lets its record go and keeps the lock. */
uint16_t block_store_job_run(const void *params, uint8_t *result,
			     uint32_t *result_len);

/* No app: the work of a create step or an administration op. */
#define BLOCK_JOB_NO_OWNER 0xffffffffu

/* Core 1, in a job, which holds the kernel's system lock: runs fn(arg)
 * without the lock and takes it back. The SD card can take most of a second
 * for one operation, and an app's API call must not wait for that. The work
 * touches only the channel's request and reply (its app leaves them alone
 * until DONE), the stores and FatFs, which nothing but these jobs uses on
 * core 1. `owner` is the app the work is for: its run time is charged to
 * that app, and it takes its turn against the other apps as that app would
 * (zzapp_kernel_work_begin). BLOCK_JOB_NO_OWNER is ZZAPP_PID_NONE. The
 * firmware's is in scheduler_arm.c; without it fn just runs. */
void scheduler_core1_run_unlocked(uint32_t owner, void (*fn)(void *),
				  void *arg);

/* Runs administration op `op` (BLOCK_ADMIN_*) from its params and writes
 * the reply (BLOCK_ADMIN_REPLY_BYTES at most). Returns the SDK_STATUS_*. */
uint16_t block_store_job_admin_run(uint32_t op, const void *params,
				   uint8_t *result, uint32_t *result_len);

#endif /* BLOCK_STORE_JOB_H */
