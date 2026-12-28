/*
 * ZZ9000 dual-core task scheduler -- portable core interface.
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This header and scheduler.c are deliberately free of xil_ and firmware
 * includes so the queue/claim/harvest/policy/watchdog state machine is unit-tested
 * off-target (system cc, -DTASKQ_HOST_TEST). ARM-only glue lives in
 * scheduler_arm.c / scheduler_stress.c.
 */
#ifndef ZZ9K_SCHEDULER_H
#define ZZ9K_SCHEDULER_H

#include <stdint.h>

#ifndef ZZAPP_PERF_COUNTERS
#define ZZAPP_PERF_COUNTERS 1
#endif

#define TASKQ_CAPACITY         16u
#define TASKQ_SHORT_MAX_BYTES  4096u
#define TASKQ_RESULT_PAYLOAD   48u
#define TASKQ_OP_PARAM_BYTES   48u   /* opaque per-task input params (firmware) */

/* Crypto opcodes mirrored from sdk_mailbox.h. scheduler_arm.c carries
 * _Static_assert drift guards proving these match the firmware definitions. */
#define TASKQ_OP_CRYPTO_HASH   0x0800u
#define TASKQ_OP_CRYPTO_STREAM 0x0801u
#define TASKQ_OP_CRYPTO_AEAD   0x0802u
#define TASKQ_OP_CRYPTO_KX     0x0803u
#define TASKQ_OP_CRYPTO_VERIFY 0x0804u
#define TASKQ_OP_CRYPTO_MODPOW 0x0805u

/* Decompress opcode mirrored from sdk_mailbox.h (SDK_OP_DECOMPRESS); same
 * value, two namespaces, matching the crypto pattern above. */
#define TASKQ_OP_DECOMPRESS    0x0600u

/* Image-service opcodes mirrored from sdk_mailbox.h (SDK_OP_SCALE_IMAGE /
 * SDK_OP_SCALE_IMAGE_CLIPPED / SDK_OP_DECODE_JPEG); drift guards in
 * scheduler_arm.c. */
#define TASKQ_OP_SCALE_IMAGE         0x0400u
#define TASKQ_OP_SCALE_IMAGE_CLIPPED 0x0407u
#define TASKQ_OP_DECODE_JPEG         0x0401u
#define TASKQ_OP_DECODE_PNG          0x0402u

/* Audio-service opcode mirrored from sdk_mailbox.h (SDK_OP_DECODE_MP3);
 * drift guard in scheduler_arm.c. */
#define TASKQ_OP_DECODE_MP3          0x0500u

/* Image-session opcodes mirrored from sdk_mailbox.h. These run the
 * session's libjpeg/libpng/libwebp objects, whose heap blocks live in the
 * owning core's cache: a core-1-affine session's feed/close must ONLY ever
 * execute on core 1, so both classify TASK_LONG unconditionally (LONG is
 * never drained by core 0). */
#define TASKQ_OP_IMAGE_SESSION_FEED  0x0405u
#define TASKQ_OP_IMAGE_SESSION_CLOSE 0x0406u
#define TASKQ_OP_IMAGE_ANIMATION_FRAME_NEXT    0x0408u
#define TASKQ_OP_IMAGE_ANIMATION_FRAME_PRESENT 0x0409u
#define TASKQ_OP_IMAGE_ANIMATION_FRAME_RETIRE  0x040au
#define TASKQ_OP_IMAGE_ANIMATION_RESTART       0x040bu

/* Audio-stream opcodes mirrored from sdk_mailbox.h. A core-1-affine
 * stream's mp3 staging ring is cache-owned by core 1, so feed/read (both
 * run the decoder) must ONLY execute there: TASK_LONG unconditionally.
 * CLOSE is only an internal task (request_id 0) that releases a closed FLAC
 * or Vorbis stream's decoder heap (libFLAC / the Tremor arena), which is
 * core-1 owned and tracked; it must likewise never drain on core 0. */
#define TASKQ_OP_AUDIO_STREAM_FEED   0x0504u
#define TASKQ_OP_AUDIO_STREAM_READ   0x0505u
#define TASKQ_OP_AUDIO_STREAM_CLOSE  0x0506u

/* Media-session worker opcodes. Decoder state and its tracked heap graph are
 * core-1-owned, so WRITE/DECODE/AUDIO_READ/CLOSE are always TASK_LONG. */
#define TASKQ_OP_MEDIA_SESSION_WRITE  0x0b05u
#define TASKQ_OP_MEDIA_SESSION_DECODE 0x0b06u
#define TASKQ_OP_MEDIA_SESSION_AUDIO_READ 0x0b07u
#define TASKQ_OP_MEDIA_SESSION_CLOSE  0x0b0du

/* Internal (never client-visible) opcode: composite one P96 video
 * overlay frame into a shadow buffer. Full-frame work: classifies
 * TASK_LONG via the default case in taskq_class_for_opcode. */
#define TASKQ_OP_VIDEO_COMPOSE       0x0700u

/* Internal opcode: scale and convert one decoded media-session picture into
 * a client shared buffer (SDK_VIDEO_OUTPUT_SHARED_BUFFER). Queued behind the
 * session's DECODE on core 1, so it reads the decoder-owned planes before
 * the next decode can reuse them. TASK_LONG via the default case. */
#define TASKQ_OP_MEDIA_OUTPUT        0x0701u

/* Internal opcode: run the staged firmware-file push command
 * (fw_update_run_staged) on core 1, so its FatFs and SD work never stalls
 * the core-0 Zorro service. TASK_LONG via the default case. */
#define TASKQ_OP_FWUP                0x0c00u
/* Internal on-demand module image load.  It is a LONG task so FatFs runs on
 * core 1 with FWUP and never in a core-0 mailbox handler. */
#define TASKQ_OP_ZZM_LOAD            0x0c01u
/* Internal opcode: one AAR block-store job (block_store_job.h), the SD and
 * FatFs work of the block stores, on core 1 like FWUP. Its slot gives the
 * card back when core 0 harvests it (block_store_job_done). TASK_LONG via
 * the default case. */
#define TASKQ_OP_BSTORE              0x0c02u

typedef enum {
  TASK_FREE    = 0,
  TASK_QUEUED  = 1,
  TASK_CLAIMED = 2,
  TASK_DONE    = 3,
  TASK_FAILED  = 4
} taskq_state_t;

typedef enum {
  TASK_SHORT = 0,
  TASK_LONG  = 1
} taskq_class_t;

typedef struct {
  volatile uint32_t state;      /* taskq_state_t; CAS target */
  uint32_t cls;                 /* taskq_class_t */
  uint32_t opcode;
  uint32_t in_addr;             /* card DDR address of input buffer */
  uint32_t in_len;
  uint32_t out_addr;            /* card DDR address of output buffer */
  uint32_t out_cap;
  uint32_t request_id;
  uint32_t user_cookie;
#if ZZAPP_PERF_COUNTERS
  uint32_t perf_enqueue_stamp;  /* set before TASK_QUEUED is published */
#endif
  uint16_t result_status;       /* SDK_STATUS_* to post on completion */
  uint16_t result_len;          /* completion payload length */
  uint8_t  result_payload[TASKQ_RESULT_PAYLOAD];
  uint8_t  op_params[TASKQ_OP_PARAM_BYTES]; /* producer-filled input params */

} taskq_desc_t;

typedef struct {
  taskq_desc_t descs[TASKQ_CAPACITY];
  uint32_t     enqueue_cursor;      /* single-producer hint (core 0 only) */
  uint32_t     claim_cursor;        /* core-1 task rotation */
  uint32_t     short_claim_cursor;  /* core-0 short-task rotation */
} taskq_t;

typedef struct {                /* coherent control block at the queue region */
  taskq_t          queue;
  volatile int32_t  core1_current_slot;     /* slot core 1 is running; -1 idle */
  volatile uint32_t core1_restart_request;  /* core 1 sets on fault; core 0 clears */
  volatile uint32_t core1_fault_code;       /* last fault code */
  volatile uint32_t core1_alive;            /* worker sets 1 on entry */
  volatile uint32_t tasks_on_core1;         /* core-1 worker: tasks it executed */
  volatile uint32_t tasks_on_core0;         /* core-0: inline dispatch + drains  */
  /* Cold-restart handshake: core 0 sets park_request; core 1, when idle or
   * parked after a fault, cleans its L1 D-cache and sets parked. Holding a
   * core in reset drops its dirty L1 lines (the SCU cannot snoop a stopped
   * core), so without this core 0's reclaim reads stale heap metadata. */
  volatile uint32_t core1_park_request;
  volatile uint32_t core1_parked;
  /* Reset-time reclaim without a CPU reset: core 0 sets reclaim_request on
   * an idle, healthy core 1, which frees its own tracked decode blocks and
   * sets reclaim_done. Only a faulted or stuck worker is cold-restarted. */
  volatile uint32_t core1_reclaim_request;
  volatile uint32_t core1_reclaim_done;
  /* Core 0 advances the request number. Core 1 echoes it only after
   * cleaning and invalidating its private L1. A timed-out scanout
   * request may finish late, even during the next request. */
  volatile uint32_t core1_clean_request;
  volatile uint32_t core1_clean_done;
  /* MiniGL dual-core coordination */
  volatile uint32_t minigl_doorbell;        /* core 0 sets 1 on doorbell; core 1 clears 0 */
  volatile uint32_t minigl_reset_request;   /* core 0 sets 1 on Amiga reset; core 1 clears 0 */
  volatile uint32_t minigl_reset_ack;       /* core 1 sets SCHED_MINIGL_RESET_ACK_* */
  volatile uint32_t minigl_in_flight;       /* nonzero while core 1 polls or runs MiniGL, new for each poll */
  /* Core 0 closes admission before reset reclamation. Core 1 acknowledges
   * only after its final submission check, so a selected-but-not-yet-running
   * packet cannot appear after the fence snapshot. */
  volatile uint32_t minigl_submission_admission;
  volatile uint32_t minigl_submission_generation;
  volatile uint32_t minigl_submission_ack;
  volatile uint32_t minigl_packets_on_core1;/* observability counter */
  volatile uint32_t minigl_packets_on_core0;/* observability counter (fallback) */
  /* Seqlock protects the address/sequence pair sampled by core 0. */
  volatile uint32_t minigl_rix_fence_epoch;
  volatile uint32_t minigl_rix_fence_sequence;
  volatile uint32_t minigl_rix_fence_address;
  /* Core 0 raises the doorbell SGI only when this changes from zero to one. */
  volatile uint32_t service_pending;
#if ZZAPP_PERF_COUNTERS
  /* Counts every core-0 work publication that may wake core 1. */
  volatile uint32_t perf_work_publications;
  /* Core 0 publishes the coalesced doorbell stamp before its release count;
   * core 1 acquires that count before sampling the low 32-bit timestamp. */
  volatile uint32_t perf_doorbell_stamp;
  volatile uint32_t perf_sgi_count;
#endif
} taskq_shared_t;

typedef struct {
  uint32_t consecutive_faults;
  uint32_t fault_threshold;
  int      core1_enabled;
} taskq_watchdog_t;

typedef void (*taskq_doorbell_send_fn)(void *context);
typedef uint32_t (*taskq_doorbell_drain_fn)(void *context, uint32_t batch);
typedef int (*taskq_doorbell_more_fn)(void *context);

/* ---- queue lifecycle (portable) ---- */
void taskq_init(taskq_t *q);
/* Zero the coherent control block, including the doorbell word. The block
 * lives in uninitialised DDR, so a leftover 2 strands the worker. */
void taskq_shared_boot_init(taskq_shared_t *sh);
int  taskq_enqueue(taskq_t *q, uint32_t opcode, taskq_class_t cls,
                   uint32_t in_addr, uint32_t in_len,
                   uint32_t out_addr, uint32_t out_cap,
                   uint32_t request_id, uint32_t user_cookie,
                   const void *op_params, uint32_t param_len);
int  taskq_claim_any(taskq_t *q);
int  taskq_claim_short(taskq_t *q);
/* A bounded task slice finished without a client-visible result. */
void taskq_requeue(taskq_t *q, int slot);
void taskq_complete(taskq_t *q, int slot, uint16_t status,
                    const uint8_t *payload, uint16_t payload_len);
void taskq_fail(taskq_t *q, int slot, uint16_t status);
/* Core 1 is halted before this call. Every task it could no longer run is
 * made harvestable so its client receives an error completion. */
void taskq_abort_active(taskq_t *q, uint16_t status);
int  taskq_harvest(taskq_t *q);
void taskq_release(taskq_t *q, int slot);
/* Coalesced producer-to-core-1 notification. The producer sends only when it
 * changes pending from zero to one; the consumer clears only after rechecking
 * its work source. */
int taskq_doorbell_request(volatile uint32_t *pending,
			   taskq_doorbell_send_fn send, void *context);
uint32_t taskq_doorbell_drain(volatile uint32_t *pending,
			      taskq_doorbell_drain_fn drain,
			      taskq_doorbell_more_fn more, void *context,
			      uint32_t batch);
/* Core 0 samples this at least 1 ms apart. The same poll in two samples is a
 * packet that runs for long, such as one drawn on the ARM. An empty poll is
 * over by then, so a waiting worker does not count. */
int  scheduler_minigl_running(const taskq_shared_t *shared, uint32_t *previous);
int  taskq_has_active(taskq_t *q);         /* any slot still QUEUED or CLAIMED */

/* ---- dispatch policy (portable) ---- */
taskq_class_t taskq_class_for_opcode(uint32_t opcode, uint32_t in_len);
int  taskq_should_drain(int zorro_pending, int display_pending, int core1_enabled);
typedef enum {
  SCHED_WORKER_ACTION_RESET,      /* reset requested: execute minigl reset */
  SCHED_WORKER_ACTION_TASK,       /* queued task available: claim and run task */
  SCHED_WORKER_ACTION_MINIGL,     /* MiniGL packet available: execute packet slice */
  SCHED_WORKER_ACTION_POLL_IDLE,  /* no task, MiniGL bound, idle: poll heartbeat + pause */
  SCHED_WORKER_ACTION_WFE         /* no task, MiniGL not bound: sleep on WFE */
} sched_worker_action_t;

sched_worker_action_t sched_worker_decide(int reset_requested, int task_available,
                                          int minigl_work_available, int minigl_bound);
/* Pace whole MiniGL turns, not individual packets or reset steps. */
int sched_worker_minigl_ready(uint64_t *resume, uint64_t now, int apps_runnable);
uint64_t sched_worker_minigl_resume(uint64_t start, uint64_t end,
                                   uint64_t max_delay);
/* Whether the worker may WFE after running `action`.  A MiniGL step that
 * made no progress (a full FIFO or a DMA in flight, and no app parked in a
 * GL call) is not retried at once; the next tick or SEV resumes it.  The
 * caller still prefers a runnable app and keeps polling for registered
 * app waits. */
int sched_worker_may_wfe(sched_worker_action_t action, int minigl_progress,
                         int task_active, int reset_requested, int doorbell,
                         int minigl_registered);

typedef void (*scheduler_core1_recovery_step_t)(void);
/* Execute the halt fence before resetting locks that core 1 could hold. */
void scheduler_core1_halt_before_recover(
    scheduler_core1_recovery_step_t halt,
    scheduler_core1_recovery_step_t recover);
typedef void (*scheduler_core1_queue_reclaim_fn)(taskq_t *queue);
typedef void (*scheduler_core1_module_quarantine_fn)(uint32_t module);
/* Single-core fallback recovery, in the one order every halt path keeps:
 * halt fence, locks, queue reclaim, audio contexts, module quarantine,
 * liveness flag. The ARM glue (scheduler_arm.c) supplies the production
 * steps; the host test drives this seam directly. */
void scheduler_core1_fallback_recover_with(
    scheduler_core1_recovery_step_t halt,
    scheduler_core1_recovery_step_t recover,
    scheduler_core1_queue_reclaim_fn reclaim_after_halt, taskq_t *queue,
    scheduler_core1_recovery_step_t reclaim_audio,
    scheduler_core1_module_quarantine_fn quarantine_module, uint32_t module,
    volatile uint32_t *core1_started);

/* minigl_reset_ack values.  FAILED: core 1 could not stop the module's
 * engines; core 0 then stops them and drops the module with core 1 halted. */
#define SCHED_MINIGL_RESET_ACK_DONE 1U
#define SCHED_MINIGL_RESET_ACK_FAILED 2U

/* Core 0's Amiga-reset decision for MiniGL. Core 0 must not free command
 * or present buffers while core 1 may still be streaming them. The caller
 * posts the request and polls this; it does not spin. */
typedef enum {
  SCHED_MINIGL_RESET_IDLE = 0,  /* nothing posted */
  SCHED_MINIGL_RESET_WAIT,      /* core 1 will free after its current packet */
  SCHED_MINIGL_RESET_ACKED,     /* core 1 already freed; do not free again */
  SCHED_MINIGL_RESET_LOCAL,     /* no core 1; caller frees now */
  SCHED_MINIGL_RESET_ABORT      /* deadline or dead worker: stop engines, then free */
} sched_minigl_reset_phase_t;

/* `ack` is the raw minigl_reset_ack value. */
sched_minigl_reset_phase_t sched_minigl_reset_phase(int core1_up, int posted,
                                                    uint32_t ack, int elapsed_ms,
                                                    int budget_ms);
/* Core-0 reset quiesce holds its admission barrier for this long. */
#define SCHED_QUIESCE_SPINS 15000U
#define SCHED_QUIESCE_US 10U

/* Applies the worker's final MiniGL admission gate to a selected action. */
sched_worker_action_t scheduler_minigl_submission_action(
    taskq_shared_t *shared, sched_worker_action_t action);
/* True only after the worker has acknowledged closed admission and stopped
 * every MiniGL submission and queued task. */
int scheduler_minigl_quiesce_done(taskq_shared_t *shared);
typedef int (*taskq_slot_gen_ok_fn)(int slot);
typedef int (*taskq_slot_post_fn)(int slot, uint32_t request_id,
                                  uint32_t user_cookie, uint16_t opcode,
                                  uint16_t status, const uint8_t *payload,
                                  uint16_t payload_len);
typedef void (*taskq_slot_forget_fn)(int slot);
typedef void (*scheduler_quiesce_step_fn)(void);
/* Harvest every DONE/FAILED task and hand it to `post` (which reports each
 * client completion): FAILED tasks carry `failed_status`, DONE tasks their
 * own result. A slot whose generation check fails is dropped via `forget`
 * so a stale request id never reaches the current mailbox. Stops early
 * (task left harvested) when `post` reports the completion ring full; the
 * next core-0 poll retries. `watchdog` may be NULL. */
void scheduler_harvest_post_with(taskq_t *q, taskq_watchdog_t *watchdog,
                                 uint16_t failed_status,
                                 taskq_slot_gen_ok_fn gen_ok,
                                 taskq_slot_post_fn post,
                                 taskq_slot_forget_fn forget);
/* Teardown after the quiesce wait: on timeout cold-restart core 1 (which
 * marks its in-flight tasks FAILED), then post those failures to their
 * clients BEFORE the queue is reinitialised -- afterwards the request ids
 * are gone and the clients would wait out the mailbox timeout. Finally
 * re-init the queue so no descriptor survives into the next lifetime. */
void scheduler_quiesce_finish(taskq_shared_t *shared, int timed_out,
                              scheduler_quiesce_step_fn cold_restart,
                              scheduler_quiesce_step_fn post_completions);


/* ---- fault watchdog (portable) ---- */
void taskq_watchdog_init(taskq_watchdog_t *w, uint32_t threshold);
void taskq_watchdog_on_fault(taskq_watchdog_t *w);
void taskq_watchdog_on_success(taskq_watchdog_t *w);
int  taskq_watchdog_core1_enabled(const taskq_watchdog_t *w);

/* ---- coherency stress model (portable; Phase 0 harness uses these) ---- */
uint32_t taskq_stress_fill(uint32_t seed, uint32_t index);
int      taskq_stress_check(uint32_t seed, uint32_t index, uint32_t value);
/* Returns zero after acknowledging that this worker will make no further
 * MiniGL submissions for the current admission generation. */
int scheduler_minigl_submission_admit(taskq_shared_t *shared);

/* ---- atomic primitive seam ---- */
int taskq_cas_u32(volatile uint32_t *p, uint32_t expected, uint32_t desired);
#if ZZAPP_PERF_COUNTERS
void scheduler_perf_work_published(taskq_shared_t *shared);
#endif
typedef void (*scheduler_core1_wake_fn)(taskq_shared_t *shared);
void scheduler_core1_publish_work(taskq_shared_t *shared,
				  scheduler_core1_wake_fn wake);
#define SCHED_CORE1_CLEAN_WAIT_US 150000U
#define SCHED_CORE1_CLEAN_POLL_US 10U
#define SCHED_SCANOUT_CLEAN_WAIT_US 200U
/* Core 0, before taking the PL310 lock. Only an acknowledged flush
 * returns 1. Otherwise use broadcast maintenance by address. */
int scheduler_core1_try_clean_dcache(void);

typedef int (*scheduler_core1_available_fn)(void *context);
typedef void (*scheduler_core1_clean_publish_fn)(void *context);
typedef void (*scheduler_core1_clean_wait_fn)(void *context, uint32_t usecs);
typedef void (*scheduler_core1_clean_cache_fn)(void *context);
void scheduler_core1_service_clean_request_with(
    taskq_shared_t *shared, scheduler_core1_clean_cache_fn clean_cache,
    scheduler_core1_clean_publish_fn publish, void *context);
int scheduler_core1_clean_dcache_wait(taskq_shared_t *shared,
				      scheduler_core1_available_fn available,
				      scheduler_core1_clean_publish_fn publish,
				      scheduler_core1_clean_wait_fn wait,
				      void *context, int scanout);
/* Core 1's last record/heap writes precede this handshake. clean_cache must
 * complete a local L1 writeback (including DSB) before returning. On success
 * the caller must park without touching record or heap state again. */
int scheduler_core1_service_park_request_with(
    taskq_shared_t *shared, scheduler_core1_clean_cache_fn clean_cache,
    scheduler_core1_clean_publish_fn publish, void *context);


#if defined(TASKQ_HOST_TEST) && defined(SCHEDULER_PUBLISH_HOST_TEST)
void scheduler_core1_publish(void);
void scheduler_core1_publish_host_test_bind(taskq_shared_t *shared);
uint32_t scheduler_core1_publish_host_test_doorbells(void);
#endif
#if defined(TASKQ_HOST_TEST) && defined(SCHEDULER_CLEAN_HOST_TEST)
int scheduler_core1_clean_dcache(void);
void scheduler_core1_service_clean_request(void);
void scheduler_core1_clean_host_test_bind(taskq_shared_t *shared,
					 uint32_t delay_us, int acknowledge);
uint32_t scheduler_core1_clean_host_test_elapsed(void);
#endif


#ifdef TASKQ_HOST_TEST
extern int taskq_test_force_cas_fail;  /* >0: force the next N CAS calls to fail */
#endif
#if defined(MINIGL_HOST_TEST)
/* Exercises the exact core-1 MiniGL initialization shared with the worker. */
void scheduler_core1_host_test_init(taskq_shared_t *sh);
#endif

#ifndef TASKQ_HOST_TEST
/* ARM-only glue (scheduler_arm.c). Not visible to the host test build. */
void scheduler_coherency_init_core0(void); /* core 0: mark region shareable */
void scheduler_coherency_init_core1(void); /* core 1: full MMU/cache/SMP bring-up */
taskq_shared_t *scheduler_shared(void);    /* the coherent control block */
void scheduler_core1_enable_doorbell(void); /* core 1: install SGI 15 */
uint32_t scheduler_core1_stack_high_water(uint32_t slot);
void *scheduler_core1_app_stack_top(uint32_t slot);
void scheduler_boot_init(void);            /* core 0: init queue + watchdog at boot */
int  scheduler_core1_available(void);      /* core 1 started and not watchdog-disabled */
void scheduler_core1_publish(void);        /* core 0: only work-publication entry */
#if ZZAPP_PERF_COUNTERS
uint32_t scheduler_perf_stamp(void);
#endif
void scheduler_confirm_core1_boot(void);   /* core 0: bounded wait for worker liveness at boot */
void scheduler_core1_worker(void);         /* core 1: dedicated task worker; never returns */
void scheduler_core1_park_if_requested(void); /* core 1: clean L1 + park for a cold restart */
void scheduler_core0_poll(int zorro_pending, int display_pending); /* core 0: harvest+post+drain */
void scheduler_quiesce_for_reset(void);    /* core 0: drain in-flight core-1 tasks + reset queue before a mailbox teardown */
void scheduler_resume_minigl_submissions(void);
/* Post the MiniGL reset and wake core 1. It runs after the current packet,
 * including an in-flight PL330 stream or present blit. */
void scheduler_request_minigl_reset(void);
/* Drop the request and cold-restart core 1 so it cannot also free. */
void scheduler_cancel_minigl_reset(void);
/* core 0, after the quiesce: have the idle core 1 free its tracked decode
 * blocks itself. 0 on success; nonzero means the caller must cold-restart. */
int  scheduler_core1_reclaim(void);
/* core 0, after the quiesce: have the idle core 1 clean and invalidate its
 * L1 D-cache. 0 on success or when core 1 is not running; nonzero means
 * the caller must cold-restart it. */
int  scheduler_core1_clean_dcache(void);
/* Core 1: acknowledge a pending clean only while no worker task is active. */
void scheduler_core1_service_clean_request(void);
#endif

#if defined(SCHED_STRESS_TEST) && !defined(TASKQ_HOST_TEST)
/* Phase 0 coherency torture harness (scheduler_stress.c). Turns the whole
 * firmware into a two-core stress test; none of these return. */
void scheduler_stress_init(void);   /* core 0: init the shared block (pre core-1) */
void scheduler_stress_core0(void);  /* core 0: producer + drain + verify + report */
void scheduler_stress_core1(void);  /* core 1: dedicated consumer */
#endif

#endif /* ZZ9K_SCHEDULER_H */
