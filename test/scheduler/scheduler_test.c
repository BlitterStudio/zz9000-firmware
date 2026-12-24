/*
 * Host unit tests for the ZZ9000 dual-core task scheduler (portable core).
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "scheduler.h"
#include <stdio.h>
#include <string.h>

static int failures;

#if ZZAPP_PERF_COUNTERS
static uint32_t enqueue_stamp;

uint32_t taskq_perf_enqueue_stamp(void)
{
  return enqueue_stamp;
}
#endif

static void expect_u32(const char *n, uint32_t a, uint32_t e)
{
  if (a != e) { printf("%s: got %u expected %u\n", n, a, e); failures++; }
}

static void expect_int(const char *n, int a, int e)
{
  if (a != e) { printf("%s: got %d expected %d\n", n, a, e); failures++; }
}

static void test_stress_fill_is_deterministic(void)
{
  expect_u32("fill_same", taskq_stress_fill(0x1234u, 7u),
             taskq_stress_fill(0x1234u, 7u));
}

static void test_stress_fill_varies_by_index(void)
{
  if (taskq_stress_fill(0x1234u, 7u) == taskq_stress_fill(0x1234u, 8u)) {
    printf("fill_index_collision\n");
    failures++;
  }
}

static void test_stress_check_matches_fill(void)
{
  uint32_t v = taskq_stress_fill(0xABCDu, 42u);
  expect_int("check_ok",  taskq_stress_check(0xABCDu, 42u, v), 1);
  expect_int("check_bad", taskq_stress_check(0xABCDu, 42u, v ^ 1u), 0);
}

static void test_init_marks_all_free(void)
{
  taskq_t q;
  uint32_t i;
  taskq_init(&q);
  for (i = 0; i < TASKQ_CAPACITY; i++) {
    expect_u32("init_free", q.descs[i].state, TASK_FREE);
  }
  expect_u32("init_cursor", q.enqueue_cursor, 0u);
}

static void test_boot_init_clears_dirty_doorbell(void)
{
  taskq_shared_t sh;
  uint32_t i;

  memset(&sh, 0xa5, sizeof(sh));
  sh.service_pending = 2U;
#if ZZAPP_PERF_COUNTERS
  sh.perf_work_publications = 4U;
  sh.perf_doorbell_stamp = 0xdeadbeefU;
  sh.perf_sgi_count = 9U;
#endif
  taskq_shared_boot_init(&sh);
  expect_u32("boot_pending", sh.service_pending, 0U);
  expect_u32("boot_doorbell", sh.minigl_doorbell, 0U);
  expect_u32("boot_park", sh.core1_park_request, 0U);
  expect_int("boot_slot", sh.core1_current_slot, -1);
#if ZZAPP_PERF_COUNTERS
  expect_u32("boot_perf_work", sh.perf_work_publications, 0U);
  expect_u32("boot_perf_stamp", sh.perf_doorbell_stamp, 0U);
  expect_u32("boot_perf_sgi", sh.perf_sgi_count, 0U);
#endif
  for (i = 0; i < TASKQ_CAPACITY; i++)
    expect_u32("boot_free", sh.queue.descs[i].state, TASK_FREE);
}
#if ZZAPP_PERF_COUNTERS
static void test_mixed_publications_coalesce_doorbells(void)
{
  taskq_shared_t sh;
  uint32_t doorbells;

  taskq_shared_boot_init(&sh);
  scheduler_core1_publish_host_test_bind(&sh);
  scheduler_core1_publish(); /* SDK task enqueue */
  scheduler_core1_publish(); /* deferred launcher operation */
  scheduler_core1_publish(); /* audio refill */
  scheduler_core1_publish(); /* quiesce request */
  doorbells = scheduler_core1_publish_host_test_doorbells();
  expect_u32("mixed_work_publications", sh.perf_work_publications, 4U);
  expect_int("mixed_doorbell_ratio_below_one",
             doorbells < sh.perf_work_publications, 1);
}
#endif
static void test_cache_clean_handshake(void)
{
  taskq_shared_t sh;
  unsigned cold_restarts = 0U;

  taskq_shared_boot_init(&sh);
  sh.core1_alive = 1U;
  sh.core1_current_slot = -1;
  scheduler_core1_clean_host_test_bind(&sh, 60000U, 1);
  expect_int("clean_after_60ms", scheduler_core1_clean_dcache(), 0);
  expect_u32("clean_elapsed_over_20ms",
             scheduler_core1_clean_host_test_elapsed(), 60000U);
  expect_u32("clean_done_after_delay", sh.core1_clean_done, 1U);

  taskq_shared_boot_init(&sh);
  sh.core1_alive = 1U;
  sh.core1_clean_request = 1U;
  sh.core1_current_slot = 0;
  scheduler_core1_clean_host_test_bind(&sh, 0U, 1);
  scheduler_core1_service_clean_request();
  expect_u32("clean_waits_for_task", sh.core1_clean_done, 0U);
  sh.core1_current_slot = -1;
  scheduler_core1_service_clean_request();
  expect_u32("clean_after_task", sh.core1_clean_done, 1U);

  taskq_shared_boot_init(&sh);
  sh.core1_alive = 1U;
  sh.core1_current_slot = -1;
  scheduler_core1_clean_host_test_bind(&sh, 0U, 0);
  if (scheduler_core1_clean_dcache() != 0)
    cold_restarts++;
  expect_u32("clean_timeout_cold_restart", cold_restarts, 1U);
}



/* An app rendering the next page won't reach WFE. Even with a normal
 * work notification pending, each new ticket needs its own interrupt. */
static void test_scanout_wakes_rendering_app(void)
{
  taskq_shared_t sh;

  taskq_shared_boot_init(&sh);
  sh.core1_alive = 1U;
  scheduler_core1_publish_host_test_bind(&sh);
  scheduler_core1_clean_host_test_bind(&sh, 10U, 1);
  sh.service_pending = 1U;
  expect_int("scanout_during_render", scheduler_core1_try_clean_dcache(), 1);
  expect_u32("scanout_interrupt", scheduler_core1_publish_host_test_doorbells(), 1U);
  expect_u32("queued_work_preserved", sh.service_pending, 1U);
  sh.service_pending = 0U;
  expect_int("next_render", scheduler_core1_try_clean_dcache(), 1);
  expect_u32("fresh_interrupt", scheduler_core1_publish_host_test_doorbells(), 2U);
  expect_u32("no_spurious_work", sh.service_pending, 0U);

  /* The first interrupt can land after the worker checked the ticket.
   * Waking it again must not advance the ticket or extend the deadline. */
  scheduler_core1_clean_host_test_bind(&sh, 150U, 1);
  expect_int("late_worker", scheduler_core1_try_clean_dcache(), 1);
  expect_u32("second_wake", scheduler_core1_publish_host_test_doorbells(), 4U);
  expect_u32("same_ticket", sh.core1_clean_done, 3U);
  expect_int("reset_clean", scheduler_core1_clean_dcache(), 0);
  expect_u32("reset_no_interrupt", scheduler_core1_publish_host_test_doorbells(), 4U);
}

static void test_scanout_clean_handshake(void)
{
  taskq_shared_t sh;

  taskq_shared_boot_init(&sh);
  scheduler_core1_clean_host_test_bind(&sh, 0U, 1);
  expect_int("absent_worker_requires_range", scheduler_core1_try_clean_dcache(), 0);
  expect_int("absent_worker_needs_no_reset", scheduler_core1_clean_dcache(), 0);
  sh.core1_alive = 1U;
  sh.core1_current_slot = 0;
  expect_int("task_requires_range", scheduler_core1_try_clean_dcache(), 0);
  sh.core1_current_slot = -1;
  sh.core1_restart_request = 1U;
  expect_int("restart_requires_range", scheduler_core1_try_clean_dcache(), 0);
  sh.core1_restart_request = 0U;
  sh.core1_park_request = 1U;
  expect_int("park_requires_range", scheduler_core1_try_clean_dcache(), 0);
  sh.core1_park_request = 0U;
  expect_u32("busy_worker_no_wait", scheduler_core1_clean_host_test_elapsed(), 0U);

  scheduler_core1_clean_host_test_bind(&sh, 0U, 0);
  expect_int("no_reply_requires_range", scheduler_core1_try_clean_dcache(), 0);
  expect_u32("scanout_wait_bounded", scheduler_core1_clean_host_test_elapsed(),
             SCHED_SCANOUT_CLEAN_WAIT_US);
  /* The first reply arrives on the last poll of the second frame. It
   * cannot cover dirty data written between the two frames. */
  scheduler_core1_clean_host_test_bind(&sh, SCHED_SCANOUT_CLEAN_WAIT_US, 1);
  expect_int("late_reply_requires_range", scheduler_core1_try_clean_dcache(), 0);
  scheduler_core1_clean_host_test_bind(&sh, SCHED_SCANOUT_CLEAN_WAIT_US, 1);
  expect_int("fresh_reply_at_deadline", scheduler_core1_try_clean_dcache(), 1);
  expect_u32("two_flushes", sh.core1_clean_done, 2U);

  sh.core1_clean_request = sh.core1_clean_done = UINT32_MAX;
  scheduler_core1_clean_host_test_bind(&sh, 0U, 1);
  expect_int("ticket_wrap", scheduler_core1_try_clean_dcache(), 1);
  expect_u32("wrapped_reply", sh.core1_clean_done, 0U);
  scheduler_core1_clean_host_test_bind(&sh, 0U, 0);
  expect_int("late_before_reset", scheduler_core1_try_clean_dcache(), 0);
  scheduler_core1_clean_host_test_bind(&sh, 20U, 1);
  expect_int("reset_needs_fresh_flush", scheduler_core1_clean_dcache(), 0);
  expect_u32("reset_acknowledged", sh.core1_clean_done, 2U);
}

static void test_enqueue_fills_and_queues(void)
{
  taskq_t q;
  int s;
  taskq_init(&q);
#if ZZAPP_PERF_COUNTERS
  enqueue_stamp = 0x12345678u;
#endif
  s = taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT,
                    0x100u, 32u, 0x200u, 64u, 0xAAu, 0xBBu, NULL, 0u);
  expect_int("enq_slot0", s, 0);
  expect_u32("enq_state", q.descs[0].state, TASK_QUEUED);
  expect_u32("enq_opcode", q.descs[0].opcode, TASKQ_OP_CRYPTO_KX);
  expect_u32("enq_in_addr", q.descs[0].in_addr, 0x100u);
  expect_u32("enq_cookie", q.descs[0].user_cookie, 0xBBu);
#if ZZAPP_PERF_COUNTERS
  expect_u32("enq_stamp_before_publish", q.descs[0].perf_enqueue_stamp,
             0x12345678u);
#endif
  expect_u32("enq_cursor", q.enqueue_cursor, 1u);
}

static void test_enqueue_full_returns_minus1(void)
{
  taskq_t q;
  uint32_t i;
  int s;
  taskq_init(&q);
  for (i = 0; i < TASKQ_CAPACITY; i++) {
    (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, i, i, NULL, 0u);
  }
  s = taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 99, 99, NULL, 0u);
  expect_int("enq_full", s, -1);
}

static void test_enqueue_copies_op_params(void)
{
  taskq_t q;
  uint8_t params[TASKQ_OP_PARAM_BYTES];
  uint32_t i;
  int s;
  for (i = 0; i < TASKQ_OP_PARAM_BYTES; i++) params[i] = (uint8_t)(i + 1);
  taskq_init(&q);
  s = taskq_enqueue(&q, TASKQ_OP_CRYPTO_AEAD, TASK_LONG, 0, 0, 0, 0, 1, 1, params,
                    TASKQ_OP_PARAM_BYTES);
  expect_int("enq_params_slot", s, 0);
  for (i = 0; i < TASKQ_OP_PARAM_BYTES; i++) {
    expect_u32("enq_params_byte", q.descs[0].op_params[i], (uint8_t)(i + 1));
  }
}

static void test_enqueue_null_params_zeroes(void)
{
  taskq_t q;
  uint32_t i;
  taskq_init(&q);
  /* pre-dirty the slot's params, then enqueue with NULL: must be zeroed */
  for (i = 0; i < TASKQ_OP_PARAM_BYTES; i++) q.descs[0].op_params[i] = 0xEE;
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u);
  for (i = 0; i < TASKQ_OP_PARAM_BYTES; i++) {
    expect_u32("enq_null_params", q.descs[0].op_params[i], 0u);
  }
}

static void test_enqueue_param_len_bounds_copy(void)
{
  taskq_t q;
  uint8_t src[TASKQ_OP_PARAM_BYTES];
  uint32_t i;
  taskq_init(&q);
  for (i = 0; i < TASKQ_OP_PARAM_BYTES; i++) src[i] = 0xC0;  /* all non-zero */
  /* Copy only the first 8 bytes; the rest must be zero-filled, not leaked from
   * the source past param_len (the callers pass structs < 48 bytes). */
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, src, 8u);
  for (i = 0; i < 8u; i++) {
    expect_u32("param_copied", q.descs[0].op_params[i], 0xC0u);
  }
  for (i = 8u; i < TASKQ_OP_PARAM_BYTES; i++) {
    expect_u32("param_zerofill", q.descs[0].op_params[i], 0u);
  }
}

static void test_claim_any_returns_queued_and_marks_claimed(void)
{
  taskq_t q;
  int s;
  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u);
  s = taskq_claim_any(&q);
  expect_int("claim_slot0", s, 0);
  expect_u32("claim_state", q.descs[0].state, TASK_CLAIMED);
  expect_int("claim_again_empty", taskq_claim_any(&q), -1);
}

static void test_two_claims_never_collide(void)
{
  taskq_t q;
  int a, b;
  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 2, 2, NULL, 0u);
  a = taskq_claim_any(&q);
  b = taskq_claim_any(&q);
  if (a == b) { printf("claim_collision %d\n", a); failures++; }
}

static void test_long_codec_tasks_interleave_after_completion(void)
{
  taskq_t q;
  int audio_slot;
  int video_slot;

  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_AUDIO_STREAM_FEED, TASK_LONG,
                      0, 0, 0, 0, 1, 1, NULL, 0u);
  (void)taskq_enqueue(&q, TASKQ_OP_MEDIA_SESSION_DECODE, TASK_LONG,
                      0, 0, 0, 0, 2, 2, NULL, 0u);
  audio_slot = taskq_claim_any(&q);
  expect_int("codec_interleave_audio_first", audio_slot, 0);
  taskq_complete(&q, audio_slot, 0, NULL, 0u);
  video_slot = taskq_claim_any(&q);
  expect_int("codec_interleave_video_next", video_slot, 1);
}

static void test_requeued_slice_yields_to_next_task(void)
{
  taskq_t q;
  int jpeg_slot;
  int crypto_slot;
  int audio_slot;

  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_DECODE_JPEG, TASK_LONG,
                      0, 0, 0, 0, 1, 1, NULL, 0u);
  (void)taskq_enqueue(&q, TASKQ_OP_AUDIO_STREAM_FEED, TASK_LONG,
                      0, 0, 0, 0, 2, 2, NULL, 0u);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT,
                      0, 0, 0, 0, 3, 3, NULL, 0u);
  jpeg_slot = taskq_claim_any(&q);
  expect_int("slice_claims_jpeg", jpeg_slot, 0);
  crypto_slot = taskq_claim_short(&q);
  expect_int("slice_core0_claims_crypto", crypto_slot, 2);
  taskq_requeue(&q, jpeg_slot);
  audio_slot = taskq_claim_any(&q);
  expect_int("slice_yields_to_audio", audio_slot, 1);
}

static void test_claim_advances_past_lost_cas(void)
{
  taskq_t q;
  int s;
  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u); /* slot0 */
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 2, 2, NULL, 0u); /* slot1 */
  taskq_test_force_cas_fail = 1;    /* lose the race on the first CAS (slot0) */
  s = taskq_claim_any(&q);
  expect_int("claim_after_lost", s, 1);
  taskq_test_force_cas_fail = 0;
}

static void test_claim_short_skips_long(void)
{
  taskq_t q;
  int s;
  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_AEAD, TASK_LONG, 0, 8192, 0, 0, 1, 1, NULL, 0u); /* slot0 LONG */
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 2, 2, NULL, 0u);     /* slot1 SHORT */
  s = taskq_claim_short(&q);
  expect_int("claim_short_slot1", s, 1);
  expect_u32("claim_short_left_long", q.descs[0].state, TASK_QUEUED);
}

static void test_complete_sets_done_and_payload(void)
{
  taskq_t q;
  uint8_t pay[3] = {7, 8, 9};
  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u);
  (void)taskq_claim_any(&q);
  taskq_complete(&q, 0, 0 /*OK*/, pay, 3);
  expect_u32("done_state", q.descs[0].state, TASK_DONE);
  expect_u32("done_len", q.descs[0].result_len, 3u);
  expect_u32("done_pay1", q.descs[0].result_payload[1], 8u);
}

static void test_complete_clamps_payload(void)
{
  taskq_t q;
  uint8_t big[64];
  uint32_t i;
  taskq_init(&q);
  for (i = 0; i < 64; i++) big[i] = (uint8_t)i;
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u);
  (void)taskq_claim_any(&q);
  taskq_complete(&q, 0, 0, big, 64);
  expect_u32("clamp_len", q.descs[0].result_len, TASKQ_RESULT_PAYLOAD);
}

static void test_fail_sets_failed(void)
{
  taskq_t q;
  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u);
  (void)taskq_claim_any(&q);
  taskq_fail(&q, 0, 5 /*err*/);
  expect_u32("fail_state", q.descs[0].state, TASK_FAILED);
  expect_u32("fail_status", q.descs[0].result_status, 5u);
}

static void test_worker_interrupt_fails_deferred_audio(void)
{
  taskq_t q;
  int slot;

  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_AUDIO_STREAM_FEED, TASK_LONG,
                      0, 4096u, 0, 0, 71u, 19u, NULL, 0u);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_HASH, TASK_LONG,
                      0, 8192u, 0, 0, 72u, 20u, NULL, 0u);
  expect_int("interrupt_claims_audio", taskq_claim_any(&q), 0);

  taskq_abort_active(&q, 0x55u);
  expect_u32("interrupt_audio_failed", q.descs[0].state, TASK_FAILED);
  expect_u32("interrupt_audio_status", q.descs[0].result_status, 0x55u);
  expect_u32("interrupt_queued_failed", q.descs[1].state, TASK_FAILED);
  expect_u32("interrupt_queued_status", q.descs[1].result_status, 0x55u);

  slot = taskq_harvest(&q);
  expect_int("interrupt_harvest_audio", slot, 0);
  taskq_release(&q, slot);
  slot = taskq_harvest(&q);
  expect_int("interrupt_harvest_queued", slot, 1);
  taskq_release(&q, slot);
  expect_int("interrupt_slot_reusable",
             taskq_enqueue(&q, TASKQ_OP_AUDIO_STREAM_FEED, TASK_LONG,
                           0, 4096u, 0, 0, 73u, 21u, NULL, 0u) >= 0,
             1);
}

static void test_harvest_finds_done_then_release(void)
{
  taskq_t q;
  int h;
  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u);
  expect_int("harvest_none", taskq_harvest(&q), -1);
  (void)taskq_claim_any(&q);
  taskq_complete(&q, 0, 0, 0, 0);
  h = taskq_harvest(&q);
  expect_int("harvest_slot0", h, 0);
  taskq_release(&q, 0);
  expect_u32("release_free", q.descs[0].state, TASK_FREE);
  expect_int("harvest_after_release", taskq_harvest(&q), -1);
}

static void test_has_active_tracks_queued_and_claimed(void)
{
  taskq_t q;
  taskq_init(&q);
  expect_int("active_empty", taskq_has_active(&q), 0);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u);
  expect_int("active_queued", taskq_has_active(&q), 1);   /* QUEUED counts */
  (void)taskq_claim_any(&q);
  expect_int("active_claimed", taskq_has_active(&q), 1);  /* CLAIMED counts */
  taskq_complete(&q, 0, 0, 0, 0);
  expect_int("active_done", taskq_has_active(&q), 0);     /* DONE does not */
  taskq_release(&q, 0);
  expect_int("active_free", taskq_has_active(&q), 0);     /* FREE does not */
}

static void test_has_active_ignores_failed(void)
{
  taskq_t q;
  taskq_init(&q);
  (void)taskq_enqueue(&q, TASKQ_OP_CRYPTO_KX, TASK_SHORT, 0, 0, 0, 0, 1, 1, NULL, 0u);
  (void)taskq_claim_any(&q);
  taskq_fail(&q, 0, 5);
  expect_int("active_failed", taskq_has_active(&q), 0);   /* FAILED does not */
}

static void test_class_kx_verify_always_short(void)
{
  expect_int("kx_short", taskq_class_for_opcode(TASKQ_OP_CRYPTO_KX, 999999u), TASK_SHORT);
  expect_int("verify_short", taskq_class_for_opcode(TASKQ_OP_CRYPTO_VERIFY, 999999u), TASK_SHORT);
}

static void test_class_modpow_always_long(void)
{
  /* even a tiny modulus never drains on core 0 */
  expect_int("modpow_long_small", taskq_class_for_opcode(TASKQ_OP_CRYPTO_MODPOW, 1u), TASK_LONG);
  expect_int("modpow_long_large", taskq_class_for_opcode(TASKQ_OP_CRYPTO_MODPOW, 512u), TASK_LONG);
}

static void test_class_data_ops_size_threshold(void)
{
  expect_int("aead_small", taskq_class_for_opcode(TASKQ_OP_CRYPTO_AEAD, 4096u), TASK_SHORT);
  expect_int("aead_big",   taskq_class_for_opcode(TASKQ_OP_CRYPTO_AEAD, 4097u), TASK_LONG);
  expect_int("hash_big",   taskq_class_for_opcode(TASKQ_OP_CRYPTO_HASH, 65536u), TASK_LONG);
  expect_int("stream_small", taskq_class_for_opcode(TASKQ_OP_CRYPTO_STREAM, 16u), TASK_SHORT);
}

static void test_class_unknown_is_long(void)
{
  expect_int("unknown_long", taskq_class_for_opcode(0x9999u, 0u), TASK_LONG);
}

static void test_class_media_sessions_are_core1_long(void)
{
  uint32_t retired;

  /* The retired video-session opcodes 0x0b00..0x0b03 have no case any
   * more: they fall to the unknown/heavy default and never drain on core 0. */
  for (retired = 0x0b00u; retired <= 0x0b03u; retired++)
    expect_int("retired_video_long",
               taskq_class_for_opcode(retired, 0u), TASK_LONG);
  expect_int("media_write_long",
             taskq_class_for_opcode(TASKQ_OP_MEDIA_SESSION_WRITE, 1u),
             TASK_LONG);
  expect_int("media_decode_long",
             taskq_class_for_opcode(TASKQ_OP_MEDIA_SESSION_DECODE, 0u),
             TASK_LONG);
  expect_int("media_audio_read_long",
             taskq_class_for_opcode(
                 TASKQ_OP_MEDIA_SESSION_AUDIO_READ, 0u),
             TASK_LONG);
  expect_int("media_close_long",
             taskq_class_for_opcode(TASKQ_OP_MEDIA_SESSION_CLOSE, 0u),
             TASK_LONG);
}

static void test_should_drain_gates(void)
{
  expect_int("drain_idle",     taskq_should_drain(0, 0, 1), 1);
  expect_int("drain_zorro",    taskq_should_drain(1, 0, 1), 0);
  expect_int("drain_display",  taskq_should_drain(0, 1, 1), 0);
  expect_int("drain_no_core1", taskq_should_drain(0, 0, 0), 0);
}

static int recovery_step;
static int recovery_calls;

static void halt_core1(void)
{
  recovery_step = 1;
}

static void reset_core1_locks(void)
{
  expect_int("fallback_halts_before_lock_reset", recovery_step, 1);
  recovery_calls++;
  recovery_step = 2;
}

static void test_fallback_halts_before_lock_recovery(void)
{
  recovery_step = 0;
  recovery_calls = 0;
  scheduler_core1_halt_before_recover(halt_core1, reset_core1_locks);
  expect_int("fallback_recovery_runs", recovery_step, 2);
  expect_int("fallback_recovers_once", recovery_calls, 1);
}

static void test_watchdog_trips_at_threshold(void)
{
  taskq_watchdog_t w;
  taskq_watchdog_init(&w, 3);
  expect_int("wd_enabled0", taskq_watchdog_core1_enabled(&w), 1);
  taskq_watchdog_on_fault(&w);
  taskq_watchdog_on_fault(&w);
  expect_int("wd_enabled2", taskq_watchdog_core1_enabled(&w), 1);
  taskq_watchdog_on_fault(&w);
  expect_int("wd_disabled3", taskq_watchdog_core1_enabled(&w), 0);
}

static void test_watchdog_success_resets_counter(void)
{
  taskq_watchdog_t w;
  taskq_watchdog_init(&w, 3);
  taskq_watchdog_on_fault(&w);
  taskq_watchdog_on_fault(&w);
  taskq_watchdog_on_success(&w);
  taskq_watchdog_on_fault(&w);
  taskq_watchdog_on_fault(&w);
  expect_int("wd_still_enabled", taskq_watchdog_core1_enabled(&w), 1);
}

static void test_sched_worker_decide_priorities(void)
{
  /* Reset preempts queued tasks, MiniGL work, and idle polling */
  expect_int("decide_reset_only", sched_worker_decide(1, 0, 0, 0), SCHED_WORKER_ACTION_RESET);
  expect_int("decide_reset_over_task", sched_worker_decide(1, 1, 0, 0), SCHED_WORKER_ACTION_RESET);
  expect_int("decide_reset_over_mgl", sched_worker_decide(1, 0, 1, 0), SCHED_WORKER_ACTION_RESET);
  expect_int("decide_reset_over_bound", sched_worker_decide(1, 0, 0, 1), SCHED_WORKER_ACTION_RESET);
  expect_int("decide_reset_over_all", sched_worker_decide(1, 1, 1, 1), SCHED_WORKER_ACTION_RESET);

  /* Task preempts MiniGL work when no reset requested */
  expect_int("decide_task_only", sched_worker_decide(0, 1, 0, 0), SCHED_WORKER_ACTION_TASK);
  expect_int("decide_task_over_mgl", sched_worker_decide(0, 1, 1, 1), SCHED_WORKER_ACTION_TASK);

  /* MiniGL packet slice executes when no reset and no queued task */
  expect_int("decide_mgl_only", sched_worker_decide(0, 0, 1, 1), SCHED_WORKER_ACTION_MINIGL);

  /* When idle with MiniGL bound: poll heartbeat + pause, do NOT WFE */
  expect_int("decide_poll_idle_bound", sched_worker_decide(0, 0, 0, 1), SCHED_WORKER_ACTION_POLL_IDLE);

  /* WFE only when idle and MiniGL is NOT bound */
  expect_int("decide_wfe_unbound", sched_worker_decide(0, 0, 0, 0), SCHED_WORKER_ACTION_WFE);
}

static void test_minigl_shares_core_with_runnable_app(void)
{
  uint64_t now = 0;
  uint64_t resume = 0;
  uint32_t app_us = 0;
  uint32_t polls = 0;

  /* Backlogged MiniGL takes 13 ms per poll, like a console redraw.
   * On each return to the worker, the app has run for one 5 ms quantum. */
  while (now < 280000U) {
    if (sched_worker_minigl_ready(&resume, now, 1)) {
      resume = sched_worker_minigl_resume(now, now + 13000U, 20000U);
      now += 13000U;
      polls++;
    }
    now += 5000U;
    app_us += 5000U;
  }
  expect_u32("busy_app_gets_half_the_core", app_us, 150000U);
  expect_u32("backlogged_host_still_gets_turns", polls, 10U);

  /* A slow turn doesn't hold the next host operation for its full cost,
   * and a parked app shouldn't throttle MiniGL at all. */
  resume = sched_worker_minigl_resume(now, now + 120000U, 20000U);
  now += 120000U;
  expect_int("long_turn_yields_to_app",
             sched_worker_minigl_ready(&resume, now + 19999U, 1), 0);
  expect_int("next_turn_after_bounded_delay",
             sched_worker_minigl_ready(&resume, now + 20000U, 1), 1);
  expect_int("parked_app_does_not_delay_host",
             sched_worker_minigl_ready(&resume, now, 0), 1);
  expect_int("newly_runnable_app_inherits_no_debt",
             sched_worker_minigl_ready(&resume, now, 1), 1);
}

static void test_reset_admission_blocks_selected_submission(void)
{
  taskq_shared_t shared = { 0 };

  shared.minigl_submission_admission = 1U;
  expect_int("admission_initial",
             scheduler_minigl_submission_action(&shared,
                                                SCHED_WORKER_ACTION_MINIGL),
             SCHED_WORKER_ACTION_MINIGL);
  /* The worker selected a packet. Core 0 closes admission before the worker
   * marks it in-flight, so the production action gate must suppress it. */
  shared.minigl_submission_admission = 0U;
  shared.minigl_submission_generation = 7U;
  expect_int("admission_blocks_selected_submission",
             scheduler_minigl_submission_action(&shared,
                                                SCHED_WORKER_ACTION_MINIGL),
             SCHED_WORKER_ACTION_WFE);
  expect_u32("admission_acknowledges_generation",
             shared.minigl_submission_ack, 7U);
}

static void test_reset_admission_acks_after_reset_step(void)
{
  taskq_shared_t shared = { 0 };

  shared.minigl_submission_admission = 0U;
  shared.minigl_submission_generation = 9U;
  /* The worker selected MiniGL just before it observed the reset request.
   * A reset step can abort a feed after accepting its RasterIX envelope, so
   * this stale selection must not acknowledge the quiesce guard. */
  shared.minigl_reset_request = 1U;
  expect_int("reset_admission_blocks_stale_submission",
             scheduler_minigl_submission_action(&shared,
                                                SCHED_WORKER_ACTION_MINIGL),
             SCHED_WORKER_ACTION_WFE);
  expect_u32("reset_admission_waits_for_reset_step",
             shared.minigl_submission_ack, 0U);
  expect_int("reset_admission_keeps_guard_closed",
             scheduler_minigl_quiesce_done(&shared), 0);

  expect_int("reset_admission_runs_reset",
             scheduler_minigl_submission_action(&shared,
                                                SCHED_WORKER_ACTION_RESET),
             SCHED_WORKER_ACTION_RESET);
  /* zzm_minigl_reset_step completed and cleared the request. The next
   * selection acknowledges closed admission and cannot submit MiniGL work. */
  shared.minigl_reset_request = 0U;
  expect_int("reset_admission_blocks_post_reset_submission",
             scheduler_minigl_submission_action(&shared,
                                                SCHED_WORKER_ACTION_MINIGL),
             SCHED_WORKER_ACTION_WFE);
  expect_u32("reset_admission_acknowledges_after_reset",
             shared.minigl_submission_ack, 9U);
  expect_int("reset_admission_allows_guard_after_reset",
             scheduler_minigl_quiesce_done(&shared), 1);
}

static void test_minigl_reset_handshake_flow(void)
{
  taskq_shared_t sh;
  sh.minigl_reset_request = 0;
  sh.minigl_reset_ack = 0;

  /* Core 0 initiates reset */
  sh.minigl_reset_request = 1;
  expect_int("hs_c0_req", sh.minigl_reset_request, 1);
  expect_int("hs_c0_ack", sh.minigl_reset_ack, 0);

  /* Worker policy responds with RESET action */
  expect_int("hs_worker_action", sched_worker_decide(sh.minigl_reset_request, 0, 1, 1),
             SCHED_WORKER_ACTION_RESET);

  /* Core 1 executes reset and acknowledges */
  sh.minigl_reset_request = 0;
  sh.minigl_reset_ack = 1;

  /* Core 0 observes ack */
  expect_int("hs_done_req", sh.minigl_reset_request, 0);
  expect_int("hs_done_ack", sh.minigl_reset_ack, 1);

  /* Next worker decision is now MiniGL work, not reset */
  expect_int("hs_next_action", sched_worker_decide(sh.minigl_reset_request, 0, 1, 1),
             SCHED_WORKER_ACTION_MINIGL);

  /* When ring is empty and MiniGL bound: next action is POLL_IDLE */
  expect_int("hs_idle_action", sched_worker_decide(sh.minigl_reset_request, 0, 0, 1),
             SCHED_WORKER_ACTION_POLL_IDLE);
}

static void test_minigl_reset_phase_keeps_inflight_buffers(void)
{
  /* Core 1 owns the packet: do not free while it can still be in PL330 or a present. */
  expect_int("phase_wait", sched_minigl_reset_phase(1, 1, 0, 0, 50),
             SCHED_MINIGL_RESET_WAIT);
  expect_int("phase_wait_late", sched_minigl_reset_phase(1, 1, 0, 49, 50),
             SCHED_MINIGL_RESET_WAIT);
  /* Ack means core 1 already freed. A second free would be a double release. */
  expect_int("phase_acked", sched_minigl_reset_phase(1, 1, SCHED_MINIGL_RESET_ACK_DONE, 10, 50),
             SCHED_MINIGL_RESET_ACKED);
  /* Core 1 could not stop the engines and said so: core 0 aborts at once,
   * before the deadline, rather than treating the module as freed. */
  expect_int("phase_failed_ack_aborts",
             sched_minigl_reset_phase(1, 1, SCHED_MINIGL_RESET_ACK_FAILED, 0, 50),
             SCHED_MINIGL_RESET_ABORT);
  /* Deadline or a dead worker: stop the engines, then the caller may free. */
  expect_int("phase_abort_deadline", sched_minigl_reset_phase(1, 1, 0, 50, 50),
             SCHED_MINIGL_RESET_ABORT);
  expect_int("phase_abort_dead", sched_minigl_reset_phase(0, 1, 0, 0, 50),
             SCHED_MINIGL_RESET_ABORT);
  /* No worker was ever running this service. */
  expect_int("phase_local", sched_minigl_reset_phase(0, 0, 0, 0, 50),
             SCHED_MINIGL_RESET_LOCAL);
  expect_int("phase_idle", sched_minigl_reset_phase(1, 0, 0, 0, 50),
             SCHED_MINIGL_RESET_IDLE);
}
static void test_minigl_running_needs_the_same_poll_twice(void)
{
  taskq_shared_t shared = { 0 };
  uint32_t previous = 0U;

  expect_int("no_poll", scheduler_minigl_running(&shared, &previous), 0);
  expect_int("still_no_poll", scheduler_minigl_running(&shared, &previous), 0);
  /* Samples that hit two different empty polls do not keep the card awake. */
  shared.minigl_in_flight = 7U;
  expect_int("first_poll", scheduler_minigl_running(&shared, &previous), 0);
  shared.minigl_in_flight = 8U;
  expect_int("another_poll", scheduler_minigl_running(&shared, &previous), 0);
  expect_int("long_packet", scheduler_minigl_running(&shared, &previous), 1);
  expect_int("long_packet_goes_on", scheduler_minigl_running(&shared, &previous), 1);
  shared.minigl_in_flight = 0U;
  expect_int("packet_done", scheduler_minigl_running(&shared, &previous), 0);
}

static void test_minigl_reset_quiesce_allows_120ms_drain(void)
{
  taskq_shared_t shared = { 0 };
  uint32_t spins;
  int cold_restarted = 0;
  int quarantined = 0;

  shared.minigl_submission_generation = 1U;
  shared.minigl_in_flight = 1U;
  for (spins = 0U; spins < SCHED_QUIESCE_SPINS; ++spins) {
    if (spins == 12000U) {
      shared.minigl_submission_ack = shared.minigl_submission_generation;
      shared.minigl_in_flight = 0U;
    }
    if (scheduler_minigl_quiesce_done(&shared))
      break;
  }
  if (!scheduler_minigl_quiesce_done(&shared)) {
    cold_restarted = 1;
    quarantined = 1;
  }
  expect_int("120ms_minigl_drain_completes", scheduler_minigl_quiesce_done(&shared), 1);
  expect_int("120ms_minigl_drain_no_cold_restart", cold_restarted, 0);
  expect_int("120ms_minigl_drain_no_quarantine", quarantined, 0);
}


static void test_worker_idles_only_on_a_stalled_minigl_step(void)
{
  /* A feed step blocked on a full FIFO or a DMA in flight is not retried
   * at once. */
  expect_int("wfe_stalled_feed",
             sched_worker_may_wfe(SCHED_WORKER_ACTION_MINIGL, 0, 0, 0, 0, 1), 1);
  expect_int("no_wfe_after_progress",
             sched_worker_may_wfe(SCHED_WORKER_ACTION_MINIGL, 1, 0, 0, 0, 1), 0);
  /* Other work pending wins over the stall. */
  expect_int("no_wfe_task_queued",
             sched_worker_may_wfe(SCHED_WORKER_ACTION_MINIGL, 0, 1, 0, 0, 1), 0);
  expect_int("no_wfe_reset_requested",
             sched_worker_may_wfe(SCHED_WORKER_ACTION_MINIGL, 0, 0, 1, 0, 1), 0);
  expect_int("no_wfe_doorbell",
             sched_worker_may_wfe(SCHED_WORKER_ACTION_MINIGL, 0, 0, 0, 1, 1), 0);
  /* A bound worker with nothing to do keeps polling the 68k ring. */
  expect_int("no_wfe_bound_idle",
             sched_worker_may_wfe(SCHED_WORKER_ACTION_POLL_IDLE, 0, 0, 0, 0, 1), 0);
  expect_int("wfe_unbound_idle",
             sched_worker_may_wfe(SCHED_WORKER_ACTION_WFE, 0, 0, 0, 0, 0), 1);
  expect_int("no_wfe_after_reset_step",
             sched_worker_may_wfe(SCHED_WORKER_ACTION_RESET, 0, 0, 0, 0, 1), 0);
}

typedef struct {
  uint32_t queued;
  uint32_t sends;
  uint32_t rechecks;
  int inject_after_drain;
} doorbell_test_t;

static void doorbell_send(void *context)
{
  ((doorbell_test_t *)context)->sends++;
}

static uint32_t doorbell_drain(void *context, uint32_t batch)
{
  doorbell_test_t *test = context;
  uint32_t drained = test->queued < batch ? test->queued : batch;

  test->queued -= drained;
  return drained;
}

static int doorbell_more(void *context)
{
  doorbell_test_t *test = context;

  if (test->inject_after_drain && test->rechecks++ == 0U)
    test->queued++;
  return test->queued != 0U;
}

static uint32_t doorbell_drain_all(volatile uint32_t *pending,
                                   doorbell_test_t *test)
{
  uint32_t total = 0;

  while (*pending)
    total += taskq_doorbell_drain(pending, doorbell_drain, doorbell_more,
                                  test, 16U);
  return total;
}

static void test_doorbell_coalesces_and_drains(void)
{
  volatile uint32_t pending = 0;
  doorbell_test_t test = { 1000U, 0U, 0U, 0 };

  expect_int("doorbell_first", taskq_doorbell_request(&pending, doorbell_send, &test), 1);
  expect_int("doorbell_repeat", taskq_doorbell_request(&pending, doorbell_send, &test), 0);
  expect_u32("doorbell_one_sgi", test.sends, 1U);
  expect_u32("doorbell_all_drained", doorbell_drain_all(&pending, &test),
             1000U);
  expect_u32("doorbell_cleared", pending, 0U);
}

static void test_doorbell_clears_after_exact_final_batch(void)
{
  volatile uint32_t pending = 1;
  doorbell_test_t test = { 8U, 0U, 0U, 0 };

  expect_u32("doorbell_exact_drained",
             taskq_doorbell_drain(&pending, doorbell_drain, doorbell_more,
                                  &test, 8U), 8U);
  expect_u32("doorbell_exact_empty", test.queued, 0U);
  expect_u32("doorbell_exact_clear", pending, 0U);
}

static void test_doorbell_rechecks_before_clear(void)
{
  volatile uint32_t pending = 1;
  doorbell_test_t test = { 2U, 0U, 0U, 1 };

  expect_u32("doorbell_race_drained", doorbell_drain_all(&pending, &test),
             3U);
  expect_u32("doorbell_race_empty", test.queued, 0U);
  expect_u32("doorbell_race_clear", pending, 0U);
}

int main(void)
{
  test_stress_fill_is_deterministic();
  test_stress_fill_varies_by_index();
  test_stress_check_matches_fill();
  test_init_marks_all_free();
  test_boot_init_clears_dirty_doorbell();
#if ZZAPP_PERF_COUNTERS
  test_mixed_publications_coalesce_doorbells();
#endif
  test_cache_clean_handshake();
  test_scanout_clean_handshake();
  test_scanout_wakes_rendering_app();
  test_enqueue_fills_and_queues();
  test_enqueue_full_returns_minus1();
  test_enqueue_copies_op_params();
  test_enqueue_null_params_zeroes();
  test_enqueue_param_len_bounds_copy();
  test_claim_any_returns_queued_and_marks_claimed();
  test_two_claims_never_collide();
  test_long_codec_tasks_interleave_after_completion();
  test_requeued_slice_yields_to_next_task();
  test_claim_advances_past_lost_cas();
  test_claim_short_skips_long();
  test_complete_sets_done_and_payload();
  test_complete_clamps_payload();
  test_fail_sets_failed();
  test_worker_interrupt_fails_deferred_audio();
  test_harvest_finds_done_then_release();
  test_has_active_tracks_queued_and_claimed();
  test_has_active_ignores_failed();
  test_class_kx_verify_always_short();
  test_class_modpow_always_long();
  test_class_data_ops_size_threshold();
  test_class_unknown_is_long();
  test_class_media_sessions_are_core1_long();
  test_should_drain_gates();
  test_fallback_halts_before_lock_recovery();
  test_watchdog_trips_at_threshold();
  test_watchdog_success_resets_counter();
  test_sched_worker_decide_priorities();
  test_minigl_shares_core_with_runnable_app();
  test_reset_admission_blocks_selected_submission();
  test_reset_admission_acks_after_reset_step();
  test_minigl_reset_handshake_flow();
  test_minigl_reset_phase_keeps_inflight_buffers();
  test_minigl_reset_quiesce_allows_120ms_drain();
  test_minigl_running_needs_the_same_poll_twice();
  test_worker_idles_only_on_a_stalled_minigl_step();
  test_doorbell_coalesces_and_drains();
  test_doorbell_clears_after_exact_final_batch();
  test_doorbell_rechecks_before_clear();

  if (failures) {
    printf("scheduler_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("scheduler_test: all checks passed\n");
  return 0;
}
