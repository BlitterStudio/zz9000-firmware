/*
 * AAR block-store work as core-1 jobs (see block_store_job.h).
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "block_store_job.h"

#include <string.h>

#include "block_store.h"
#include "block_store_admin.h"
#include "fw_update.h"
#include "zzapp_services.h"

_Static_assert(sizeof(struct block_store_admin_job) <= 48u,
	       "an administration request fits the task params");

/* Core 0 only. Task slots whose block-store job holds the card, and the one
 * internal job core 0 queued itself (the administration ops are the
 * client's and need nothing at retirement). */
static uint32_t card_slots;
static int inflight_slot = -1;
static struct block_store_job inflight;

int sd_card_core1_owned(void)
{
	return fw_update_busy() || card_slots != 0u;
}

void block_store_job_queued(int slot)
{
	if (slot >= 0 && slot < 32)
		card_slots |= 1u << slot;
}

void block_store_jobs_poll(void)
{
	struct block_store_job job;
	int slot;

	if (sd_card_core1_owned())
		return;
	if (!zzapp_services_block_next(&job.kind, &job.channel)) {
		if (!block_store_create_running())
			return;
		job.kind = BLOCK_JOB_CREATE_STEP;
		job.channel = 0u;
	}
	slot = block_store_job_submit(&job);
	if (slot < 0)
		return;
	block_store_job_queued(slot);
	inflight = job;
	inflight_slot = slot;
}

void block_store_job_done(int slot, int ok)
{
	if (slot < 0 || slot >= 32 || (card_slots & (1u << slot)) == 0u)
		return;
	card_slots &= ~(1u << slot);
	if (slot != inflight_slot)
		return;
	inflight_slot = -1;
	if (ok)
		return;
	/* Core 1 faulted in the job. The app's request ends with an I/O
	 * error instead of being run again; a create stops at its next step.
	 * A release is simply queued again. */
	if (inflight.kind == BLOCK_JOB_CHANNEL)
		zzapp_services_block_fail(inflight.channel);
	else if (inflight.kind == BLOCK_JOB_CREATE_STEP)
		block_store_create_abort();
}

void block_store_jobs_forget(void)
{
	card_slots = 0u;
	inflight_slot = -1;
}

uint16_t block_store_job_run(const void *params, uint8_t *result,
			     uint32_t *result_len)
{
	struct block_store_job job;

	(void)result;
	memcpy(&job, params, sizeof(job));
	*result_len = 0u;
	switch (job.kind) {
	case BLOCK_JOB_CHANNEL:
		zzapp_services_block_execute(job.channel);
		break;
	case BLOCK_JOB_RELEASE:
		zzapp_services_block_release(job.channel);
		break;
	case BLOCK_JOB_CREATE_STEP:
		(void)block_store_create_step();
		break;
	default:
		return SDK_STATUS_BAD_REQUEST;
	}
	return SDK_STATUS_OK;
}

uint16_t block_store_job_admin_run(uint32_t op, const void *params,
				   uint8_t *result, uint32_t *result_len)
{
	const struct block_store_admin_job *job = params;
	uint16_t len = 0u;
	uint16_t status;

	status = block_store_admin(op, job->payload,
				   (uint16_t)(job->len < BLOCK_JOB_ADMIN_BYTES ?
					      job->len : BLOCK_JOB_ADMIN_BYTES),
				   result, &len);
	*result_len = len;
	return status;
}
