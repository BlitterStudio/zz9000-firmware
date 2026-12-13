/*
 * AmigaOS resident wrapper for zz9k.library.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k/library.h"
#include "zz9k/library_vectors.h"
#include <SDI_compiler.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/dostags.h>
#include <exec/execbase.h>
#include <exec/interrupts.h>
#include <exec/libraries.h>
#include <exec/memory.h>
#include <exec/nodes.h>
#include <exec/ports.h>
#include <exec/resident.h>
#include <exec/semaphores.h>
#include <exec/tasks.h>
#include <hardware/intbits.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <stdint.h>
#include <string.h>
#include "zz9k_library_task_stamp.h"
#include "../../host/src/zz9k_host_resident.h"

struct ExecBase *SysBase;
struct DosLibrary *DOSBase;
/* Defined by libnix next to the arithmetic helpers that use it. */
extern struct Library *UtilityBase;

#define ZZ9K_LIB_IRQ_WAIT_MICROS 10UL
struct ZZ9KOpener {
  struct ZZ9KOpener *next;
  struct Task *task;
  ZZ9KClientLease lease;
  uint32_t card_references;
  ZZ9KTaskStamp stamp;
  /* The task is gone, or its address now belongs to another task; the
   * service task releases the client id. */
  volatile UBYTE dead;
  /* Set under the lock when CloseLibrary takes the record to release it.
   * The service task leaves such a record alone, and CloseLibrary leaves a
   * record the service task already owns (dead) to it, so exactly one side
   * frees it. */
  volatile UBYTE closing;
};

struct ZZ9KBase {
  struct Library library;
  BPTR segment;
  struct SignalSemaphore lock;
  ZZ9KLibrary core;
  struct Interrupt irq;
  struct Interrupt vblank_irq;
  struct Task *irq_task;
  ULONG irq_signal_mask;
  ULONG irq_hits;
  ULONG irq_last_status;
  int irq_int_bit;
  BYTE irq_signal_bit;
  UBYTE irq_installed;
  UBYTE vblank_installed;
  UBYTE irq_enabled;
  struct Process *dispatcher_process;
  struct Task *dispatcher_task;
  struct Task *dispatcher_start_task;
  struct Task *dispatcher_stop_task;
  ULONG dispatcher_signal_mask;
  ULONG dispatcher_start_signal_mask;
  ULONG dispatcher_stop_signal_mask;
  int dispatcher_start_status;
  BYTE dispatcher_signal_bit;
  UBYTE dispatcher_running;
  UBYTE dispatcher_starting;
  UBYTE dispatcher_stop_requested;
  UBYTE dispatcher_start_failed;
  struct ZZ9KOpener *openers;
  uint16_t next_client_id;
  /* Vertical blanks counted by the VBlank interrupt, the clock of the
   * owner check, and what the service task last did with it. */
  volatile ULONG vblank_ticks;
  uint32_t reap_last_check;
  UBYTE reap_scan_pending;
  int last_open_status;
  UBYTE closing_core;
  /* Only the public base is registered with Exec. Each other base belongs
   * to that public base and uses the same service vectors on its own core. */
  struct ZZ9KBase *parent;
  struct ZZ9KBase *boards;
  struct ZZ9KBase *next_board;
  ZZ9KBoard selected_board;
};

struct ZZ9KTimerWait {
  struct MsgPort *port;
  struct timerequest *request;
  ULONG signal_mask;
  UBYTE device_open;
};

struct ZZ9KSyncCall {
  ZZ9KAsyncRequest async;
  const ZZ9KRequest *request;
  struct Task *task;
  struct ZZ9KTimerWait busy_timer;
  struct ZZ9KTimerWait deadline_timer;
  ULONG signal_mask;
  uint32_t timeout_ticks;
  uint32_t drained;
  uint32_t fallback_ticks;
  BYTE signal_bit;
  UBYTE busy_armed;
  UBYTE busy_done;
  UBYTE tick_armed;
  UBYTE deadline_armed;
};

static struct ZZ9KBase *zz9k_lib_open(REG(a6, struct ZZ9KBase *base));
static BPTR zz9k_lib_close(REG(a6, struct ZZ9KBase *base));
static BPTR zz9k_lib_expunge(REG(a6, struct ZZ9KBase *base));
static ULONG zz9k_lib_null(void);
static struct ZZ9KBase *zz9k_lib_init(REG(a0, BPTR segment));
static struct ZZ9KBase *zz9k_lib_make_base(void);
static int zz9k_lib_open_board(REG(a6, struct ZZ9KBase *base),
                               REG(d0, uint32_t address),
                               REG(a0, struct Library **card));
static int zz9k_lib_close_board(REG(a6, struct ZZ9KBase *base),
                                REG(a0, struct Library *card));
ULONG zz9k_lib_irq_isr(void);
ULONG zz9k_lib_vblank_isr(void);
static int zz9k_lib_wait_for_irq_event(ZZ9KLibrary *library,
                                       void *user_data);
static void zz9k_lib_dispatcher_proc(void);
static int zz9k_lib_sync_call_submit(void *opaque, void *record);
static int zz9k_lib_sync_call_poll(void *opaque, void *record);
static int zz9k_lib_sync_call_completed(void *record);
static int zz9k_lib_sync_call_status(void *record);
static int zz9k_lib_sync_call_cancel(void *opaque, void *record);
static int zz9k_lib_sync_call_wait(void *record);
static void zz9k_lib_sync_call_ensure_dispatcher(void *opaque);
static void zz9k_lib_timer_wait_arm(struct ZZ9KTimerWait *timer,
                                    uint32_t seconds, uint32_t micros);
static int zz9k_lib_sync_call_fallback(void *record);
static struct ZZ9KOpener *zz9k_lib_find_opener_locked(
    struct ZZ9KBase *base, struct Task *task, struct ZZ9KOpener **previous);
static void zz9k_lib_task_stamp_read(struct Task *task, ZZ9KTaskStamp *out);
static int zz9k_lib_task_lookup(const void *wanted, ZZ9KTaskStamp *out);
static int zz9k_lib_opener_reap_locked(struct ZZ9KBase *base,
                                        struct ZZ9KOpener *opener);
static void zz9k_lib_dispatcher_stop(struct ZZ9KBase *base);

/* Dead-owner check bindings; the logic is shared with the host test. */
#define ZZ9K_LIB_REAP_TASK_LOOKUP(base, task, out) \
  zz9k_lib_task_lookup((task), (out))
#define ZZ9K_LIB_REAP_CLOCK(base) (((struct ZZ9KBase *)(base))->vblank_ticks)
#define ZZ9K_LIB_REAP_LAST_CHECK(base) \
  (((struct ZZ9KBase *)(base))->reap_last_check)
#define ZZ9K_LIB_REAP_SCAN_PENDING(base) \
  (((struct ZZ9KBase *)(base))->reap_scan_pending)
#define ZZ9K_LIB_REAP_OPENERS_FIRST(base) \
  (((struct ZZ9KBase *)(base))->openers)
#define ZZ9K_LIB_REAP_OPENER_NEXT(opener) \
  (((struct ZZ9KOpener *)(opener))->next)
#define ZZ9K_LIB_REAP_OPENER_DEAD(opener) \
  (((struct ZZ9KOpener *)(opener))->dead)
#define ZZ9K_LIB_REAP_OPENER_STAMP(opener) \
  (&((struct ZZ9KOpener *)(opener))->stamp)
#define ZZ9K_LIB_REAP_OPENER_CLOSING(opener) \
  (((struct ZZ9KOpener *)(opener))->closing)
#define ZZ9K_LIB_REAP_NODE_SUCC(node) (((const struct Node *)(node))->ln_Succ)
#define ZZ9K_LIB_REAP_RELEASE_OPENER(base, opener) \
  zz9k_lib_opener_reap_locked((struct ZZ9KBase *)(base), \
                              (struct ZZ9KOpener *)(opener))
#define ZZ9K_LIB_REAP_LOCK(base) \
  ObtainSemaphore(&((struct ZZ9KBase *)(base))->lock)
#define ZZ9K_LIB_REAP_UNLOCK(base) \
  ReleaseSemaphore(&((struct ZZ9KBase *)(base))->lock)
#define ZZ9K_LIB_REAP_BACKOFF(base) do { \
  ZZ9K_LIB_REAP_UNLOCK(base); \
  Delay(1); \
  ZZ9K_LIB_REAP_LOCK(base); \
} while (0)
#define ZZ9K_LIB_REAP_STOP_DISPATCHER(base) \
  zz9k_lib_dispatcher_stop((struct ZZ9KBase *)(base))
#include "zz9k_library_owner_reap.h"


#define ZZ9K_LIB_SYNC_OBTAIN(lock) \
  ObtainSemaphore((struct SignalSemaphore *)(lock))
#define ZZ9K_LIB_SYNC_ATTEMPT(lock) \
  AttemptSemaphore((struct SignalSemaphore *)(lock))
#define ZZ9K_LIB_SYNC_RELEASE(lock) \
  ReleaseSemaphore((struct SignalSemaphore *)(lock))
#define ZZ9K_LIB_SYNC_REAP_SERVICE(base) zz9k_lib_reap_service((void *)(base))
#define ZZ9K_LIB_SYNC_REAP_RELEASE(base) zz9k_lib_reap_release((void *)(base))
#define ZZ9K_LIB_SYNC_CALL_SUBMIT(base, record) \
  zz9k_lib_sync_call_submit(base, record)
#define ZZ9K_LIB_SYNC_CALL_POLL(base, record) \
  zz9k_lib_sync_call_poll(base, record)
#define ZZ9K_LIB_SYNC_CALL_COMPLETED(record) \
  zz9k_lib_sync_call_completed(record)
#define ZZ9K_LIB_SYNC_CALL_DRAINED(record) \
  (((struct ZZ9KSyncCall *)(record))->drained != 0U)
#define ZZ9K_LIB_SYNC_CALL_STATUS(record) \
  zz9k_lib_sync_call_status(record)
#define ZZ9K_LIB_SYNC_CALL_CANCEL(base, record) \
  zz9k_lib_sync_call_cancel(base, record)
#define ZZ9K_LIB_SYNC_CALL_WAIT(record) zz9k_lib_sync_call_wait(record)
#define ZZ9K_LIB_SYNC_CALL_SIGNAL(task, signal_mask) \
  Signal((struct Task *)(task), signal_mask)
#define ZZ9K_LIB_SYNC_WAIT_BUSY_AVAILABLE(record) \
  (((struct ZZ9KSyncCall *)(record))->busy_timer.request != 0)
#define ZZ9K_LIB_SYNC_WAIT_BUSY_DONE(record) \
  (((struct ZZ9KSyncCall *)(record))->busy_done)
#define ZZ9K_LIB_SYNC_WAIT_MARK_BUSY_DONE(record) \
  (((struct ZZ9KSyncCall *)(record))->busy_done = 1U)
#define ZZ9K_LIB_SYNC_WAIT_START_BUSY(record, micros) do { \
  struct ZZ9KSyncCall *wait_call = (struct ZZ9KSyncCall *)(record); \
  if (!wait_call->busy_armed) { \
    zz9k_lib_timer_wait_arm(&wait_call->busy_timer, 0U, (micros)); \
    wait_call->busy_armed = 1U; \
  } \
} while (0)
#define ZZ9K_LIB_SYNC_WAIT_BUSY_EXPIRED(record) \
  CheckIO((struct IORequest *)((struct ZZ9KSyncCall *)(record))->busy_timer.request)
#define ZZ9K_LIB_SYNC_WAIT_FINISH_BUSY(record) do { \
  struct ZZ9KSyncCall *wait_call = (struct ZZ9KSyncCall *)(record); \
  WaitIO((struct IORequest *)wait_call->busy_timer.request); \
  wait_call->busy_armed = 0U; \
} while (0)
#define ZZ9K_LIB_SYNC_WAIT_TIMEOUT_ZERO(record) \
  (((struct ZZ9KSyncCall *)(record))->timeout_ticks == 0U)
#define ZZ9K_LIB_SYNC_WAIT_TIMERS_AVAILABLE(record) \
  (((struct ZZ9KSyncCall *)(record))->deadline_timer.request != 0 && \
   ((struct ZZ9KSyncCall *)(record))->busy_timer.request != 0)
#define ZZ9K_LIB_SYNC_WAIT_TICK_ARMED(record) \
  (((struct ZZ9KSyncCall *)(record))->tick_armed)
#define ZZ9K_LIB_SYNC_WAIT_ARM_TICK(record, micros) do { \
  struct ZZ9KSyncCall *wait_call = (struct ZZ9KSyncCall *)(record); \
  zz9k_lib_timer_wait_arm(&wait_call->busy_timer, 0U, (micros)); \
  wait_call->tick_armed = 1U; \
} while (0)
#define ZZ9K_LIB_SYNC_WAIT_OWNER_MASK(record) \
  (((struct ZZ9KSyncCall *)(record))->signal_mask)
#define ZZ9K_LIB_SYNC_WAIT_DEADLINE_MASK(record) \
  (((struct ZZ9KSyncCall *)(record))->deadline_timer.signal_mask)
#define ZZ9K_LIB_SYNC_WAIT_TICK_MASK(record) \
  (((struct ZZ9KSyncCall *)(record))->busy_timer.signal_mask)
#define ZZ9K_LIB_SYNC_WAIT_BREAK_MASK(record) SIGBREAKF_CTRL_C
#define ZZ9K_LIB_SYNC_WAIT_BLOCK(record, mask) Wait(mask)
#define ZZ9K_LIB_SYNC_WAIT_FINISH_TICK(record) do { \
  struct ZZ9KSyncCall *wait_call = (struct ZZ9KSyncCall *)(record); \
  WaitIO((struct IORequest *)wait_call->busy_timer.request); \
  wait_call->tick_armed = 0U; \
} while (0)
#define ZZ9K_LIB_SYNC_WAIT_FALLBACK(record) \
  zz9k_lib_sync_call_fallback(record)
#define ZZ9K_LIB_SYNC_DISPATCHER_STOP_REQUESTED(base) \
  (((struct ZZ9KBase *)(base))->dispatcher_stop_requested)
#define ZZ9K_LIB_SYNC_DISPATCHER_POLL(base, completed) \
  ZZ9KPoll(&((struct ZZ9KBase *)(base))->core, 16, (completed))
#define ZZ9K_LIB_SYNC_DISPATCHER_RESIGNAL(base) \
  Signal(((struct ZZ9KBase *)(base))->dispatcher_task, \
         ((struct ZZ9KBase *)(base))->dispatcher_signal_mask)
#define ZZ9K_LIB_SYNC_DISPATCHER_ENSURE(base) \
  zz9k_lib_sync_call_ensure_dispatcher(base)
#include "zz9k_library_resident_sync.h"
#undef ZZ9K_LIB_SYNC_OBTAIN
#undef ZZ9K_LIB_SYNC_ATTEMPT
#undef ZZ9K_LIB_SYNC_RELEASE
#undef ZZ9K_LIB_SYNC_REAP_SERVICE
#undef ZZ9K_LIB_SYNC_REAP_RELEASE
#undef ZZ9K_LIB_SYNC_CALL_SUBMIT
#undef ZZ9K_LIB_SYNC_CALL_POLL
#undef ZZ9K_LIB_SYNC_CALL_COMPLETED
#undef ZZ9K_LIB_SYNC_CALL_DRAINED
#undef ZZ9K_LIB_SYNC_CALL_STATUS
#undef ZZ9K_LIB_SYNC_CALL_CANCEL
#undef ZZ9K_LIB_SYNC_CALL_WAIT
#undef ZZ9K_LIB_SYNC_CALL_SIGNAL
#undef ZZ9K_LIB_SYNC_WAIT_BUSY_AVAILABLE
#undef ZZ9K_LIB_SYNC_WAIT_BUSY_DONE
#undef ZZ9K_LIB_SYNC_WAIT_MARK_BUSY_DONE
#undef ZZ9K_LIB_SYNC_WAIT_START_BUSY
#undef ZZ9K_LIB_SYNC_WAIT_BUSY_EXPIRED
#undef ZZ9K_LIB_SYNC_WAIT_FINISH_BUSY
#undef ZZ9K_LIB_SYNC_WAIT_TIMEOUT_ZERO
#undef ZZ9K_LIB_SYNC_WAIT_TIMERS_AVAILABLE
#undef ZZ9K_LIB_SYNC_WAIT_TICK_ARMED
#undef ZZ9K_LIB_SYNC_WAIT_ARM_TICK
#undef ZZ9K_LIB_SYNC_WAIT_OWNER_MASK
#undef ZZ9K_LIB_SYNC_WAIT_DEADLINE_MASK
#undef ZZ9K_LIB_SYNC_WAIT_TICK_MASK
#undef ZZ9K_LIB_SYNC_WAIT_BREAK_MASK
#undef ZZ9K_LIB_SYNC_WAIT_BLOCK
#undef ZZ9K_LIB_SYNC_WAIT_FINISH_TICK
#undef ZZ9K_LIB_SYNC_WAIT_FALLBACK
#undef ZZ9K_LIB_SYNC_DISPATCHER_STOP_REQUESTED
#undef ZZ9K_LIB_SYNC_DISPATCHER_POLL
#undef ZZ9K_LIB_SYNC_DISPATCHER_RESIGNAL
#undef ZZ9K_LIB_SYNC_DISPATCHER_ENSURE


static int zz9k_lib_query_caps(REG(a6, struct ZZ9KBase *base),
                               REG(a0, ZZ9KCaps *caps));
static int zz9k_lib_query_service(REG(a6, struct ZZ9KBase *base),
                                  REG(d0, uint32_t service_id),
                                  REG(a0, ZZ9KServiceInfo *service));
static int zz9k_lib_ping(REG(a6, struct ZZ9KBase *base),
                         REG(a0, const uint8_t *payload),
                         REG(d0, uint32_t payload_len),
                         REG(a1, uint8_t *reply_payload),
                         REG(a2, uint32_t *reply_len));
static int zz9k_lib_call(REG(a6, struct ZZ9KBase *base),
                         REG(a0, ZZ9KRequest *request),
                         REG(a1, ZZ9KMailboxEntry *reply),
                         REG(d0, uint32_t timeout_ticks));
static int zz9k_lib_call_async(REG(a6, struct ZZ9KBase *base),
                               REG(a0, ZZ9KAsyncRequest *async),
                               REG(a1, const ZZ9KRequest *request),
                               REG(a2, ZZ9KAsyncCallback callback),
                               REG(a3, void *user_data));
static int zz9k_lib_call_async_batch(REG(a6, struct ZZ9KBase *base),
                                     REG(a0, ZZ9KAsyncRequest *asyncs),
                                     REG(a1, const ZZ9KRequest *requests),
                                     REG(d0, uint32_t count),
                                     REG(a2, ZZ9KAsyncCallback callback),
                                     REG(a3, void *user_data),
                                     REG(a4, uint32_t *queued));
static int zz9k_lib_poll(REG(a6, struct ZZ9KBase *base),
                         REG(d0, uint32_t max_completions),
                         REG(a0, uint32_t *completed));
static int zz9k_lib_alloc_shared(REG(a6, struct ZZ9KBase *base),
                                 REG(d0, uint32_t length),
                                 REG(d1, uint32_t alignment),
                                 REG(d2, uint32_t flags),
                                 REG(a0, ZZ9KSharedBuffer *buffer));
static int zz9k_lib_free_shared(REG(a6, struct ZZ9KBase *base),
                                REG(d0, uint32_t handle));
static int zz9k_lib_mem_fill(REG(a6, struct ZZ9KBase *base),
                             REG(d0, uint32_t handle),
                             REG(d1, uint32_t offset),
                             REG(d2, uint32_t length),
                             REG(d3, uint8_t value));
static int zz9k_lib_mem_copy(REG(a6, struct ZZ9KBase *base),
                             REG(d0, uint32_t dst_handle),
                             REG(d1, uint32_t dst_offset),
                             REG(d2, uint32_t src_handle),
                             REG(d3, uint32_t src_offset),
                             REG(d4, uint32_t length));
static int zz9k_lib_alloc_surface(REG(a6, struct ZZ9KBase *base),
                                  REG(d0, uint32_t width),
                                  REG(d1, uint32_t height),
                                  REG(d2, uint32_t format),
                                  REG(d3, uint32_t flags),
                                  REG(a0, ZZ9KSurface *surface));
static int zz9k_lib_alloc_surface_ex(REG(a6, struct ZZ9KBase *base),
                                     REG(d0, uint32_t width),
                                     REG(d1, uint32_t height),
                                     REG(d2, uint32_t format),
                                     REG(d3, uint32_t flags),
                                     REG(d4, uint32_t pitch),
                                     REG(a0, ZZ9KSurface *surface));
static int zz9k_lib_free_surface(REG(a6, struct ZZ9KBase *base),
                                 REG(d0, uint32_t handle));
static int zz9k_lib_map_framebuffer_surface(REG(a6, struct ZZ9KBase *base),
                                            REG(a0, ZZ9KSurface *surface));
static int zz9k_lib_scale_image(REG(a6, struct ZZ9KBase *base),
                                REG(a0, const ZZ9KScaleImageDesc *desc));
static int zz9k_lib_scale_image_clipped(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KScaleImageClippedDesc *desc));
static int zz9k_lib_fill_surface(REG(a6, struct ZZ9KBase *base),
                                 REG(a0, const ZZ9KSurfaceFillDesc *desc));
static int zz9k_lib_copy_surface(REG(a6, struct ZZ9KBase *base),
                                 REG(a0, const ZZ9KSurfaceCopyDesc *desc));
static int zz9k_lib_read_diag(REG(a6, struct ZZ9KBase *base),
                              REG(a0, ZZ9KDiagInfo *diag));
static int zz9k_lib_call_async_msg(REG(a6, struct ZZ9KBase *base),
                                   REG(a0, ZZ9KAsyncRequest *async),
                                   REG(a1, const ZZ9KRequest *request),
                                   REG(a2, struct MsgPort *reply_port));
static int zz9k_lib_call_async_batch_msg(REG(a6, struct ZZ9KBase *base),
                                         REG(a0, ZZ9KAsyncRequest *asyncs),
                                         REG(a1, const ZZ9KRequest *requests),
                                         REG(d0, uint32_t count),
                                         REG(a2, struct MsgPort *reply_port),
                                         REG(a3, uint32_t *queued));
static int zz9k_lib_cancel_async(REG(a6, struct ZZ9KBase *base),
                                 REG(a0, ZZ9KAsyncRequest *async));
static int zz9k_lib_wait_async(REG(a6, struct ZZ9KBase *base),
                               REG(a0, ZZ9KAsyncRequest *async),
                               REG(d0, uint32_t timeout_polls),
                               REG(a1, uint32_t *polls_run));
static int zz9k_lib_wait_async_batch(REG(a6, struct ZZ9KBase *base),
                                     REG(a0, ZZ9KAsyncRequest *asyncs),
                                     REG(d0, uint32_t count),
                                     REG(d1, uint32_t timeout_polls),
                                     REG(a1, uint32_t *completed),
                                     REG(a2, uint32_t *polls_run));
static int zz9k_lib_decode_image(REG(a6, struct ZZ9KBase *base),
                                 REG(d0, uint32_t opcode),
                                 REG(a0, const ZZ9KImageDecodeDesc *desc),
                                 REG(a1, ZZ9KImageDecodeResult *result));
static int zz9k_lib_decode_jpeg(REG(a6, struct ZZ9KBase *base),
                                REG(a0, const ZZ9KImageDecodeDesc *desc),
                                REG(a1, ZZ9KImageDecodeResult *result));
static int zz9k_lib_decode_png(REG(a6, struct ZZ9KBase *base),
                               REG(a0, const ZZ9KImageDecodeDesc *desc),
                               REG(a1, ZZ9KImageDecodeResult *result));
static int zz9k_lib_decode_gif(REG(a6, struct ZZ9KBase *base),
                               REG(a0, const ZZ9KImageDecodeDesc *desc),
                               REG(a1, ZZ9KImageDecodeResult *result));
static int zz9k_lib_decode_mp3(REG(a6, struct ZZ9KBase *base),
                               REG(a0, const ZZ9KAudioDecodeDesc *desc),
                               REG(a1, ZZ9KAudioDecodeResult *result));
static int zz9k_lib_audio_stream_begin(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KAudioStreamBeginDesc *desc),
    REG(a1, ZZ9KAudioStreamResult *result));
static int zz9k_lib_audio_stream_feed(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KAudioStreamFeedDesc *desc),
    REG(a1, ZZ9KAudioStreamResult *result));
static int zz9k_lib_audio_stream_read(REG(a6, struct ZZ9KBase *base),
                                      REG(d0, uint32_t session),
                                      REG(d1, uint32_t pcm_read),
                                      REG(d2, uint32_t flags),
                                      REG(a0, ZZ9KAudioStreamResult *result));
static int zz9k_lib_audio_stream_close(REG(a6, struct ZZ9KBase *base),
                                       REG(d0, uint32_t session),
                                       REG(d1, uint32_t flags),
                                       REG(a0, ZZ9KAudioStreamResult *result));
static int zz9k_lib_image_session_begin(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KImageSessionBeginDesc *desc),
    REG(a1, ZZ9KImageSessionResult *result));
static int zz9k_lib_image_session_feed(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KImageSessionFeedDesc *desc),
    REG(a1, ZZ9KImageSessionResult *result));
static int zz9k_lib_image_session_close(REG(a6, struct ZZ9KBase *base),
                                        REG(d0, uint32_t session),
                                        REG(d1, uint32_t flags));
static int zz9k_lib_image_animation_frame_next(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t flags),
    REG(a0, ZZ9KImageAnimationFrameResult *result));
static int zz9k_lib_image_animation_frame_present(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t frame_token),
    REG(d2, uint32_t flags),
    REG(a0, ZZ9KImageAnimationFrameResult *result));
static int zz9k_lib_image_animation_frame_retire(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t frame_token),
    REG(d2, uint32_t flags),
    REG(a0, ZZ9KImageAnimationFrameResult *result));
static int zz9k_lib_image_animation_restart(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t flags),
    REG(a0, ZZ9KImageAnimationFrameResult *result));
static int zz9k_lib_audio_stream_begin_ex(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KAudioStreamBeginExDesc *desc),
    REG(a1, ZZ9KAudioStreamResult *result));
static int zz9k_lib_crypto_hash(REG(a6, struct ZZ9KBase *base),
                                REG(a0, const ZZ9KCryptoHashDesc *desc),
                                REG(a1, ZZ9KCryptoResult *result));
static int zz9k_lib_crypto_hash_batch(REG(a6, struct ZZ9KBase *base),
                                      REG(a0, const ZZ9KCryptoHashDesc *descs),
                                      REG(a1, ZZ9KCryptoResult *results),
                                      REG(d0, uint32_t count),
                                      REG(d1, uint32_t max_in_flight),
                                      REG(d2, uint32_t timeout_ticks));
static int zz9k_lib_crypto_stream(REG(a6, struct ZZ9KBase *base),
                                  REG(a0, const ZZ9KCryptoStreamDesc *desc),
                                  REG(a1, ZZ9KCryptoResult *result));
static int zz9k_lib_crypto_stream_batch(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KCryptoStreamDesc *descs),
    REG(a1, ZZ9KCryptoResult *results),
    REG(d0, uint32_t count),
    REG(d1, uint32_t max_in_flight),
    REG(d2, uint32_t timeout_ticks));
static int zz9k_lib_crypto_aead(REG(a6, struct ZZ9KBase *base),
                                REG(a0, const ZZ9KCryptoAeadDesc *desc),
                                REG(a1, ZZ9KCryptoResult *result));
static int zz9k_lib_crypto_aead_batch(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KCryptoAeadDesc *descs),
    REG(a1, ZZ9KCryptoResult *results),
    REG(d0, uint32_t count),
    REG(d1, uint32_t max_in_flight),
    REG(d2, uint32_t timeout_ticks));
static int zz9k_lib_crypto_kx(REG(a6, struct ZZ9KBase *base),
                              REG(a0, const ZZ9KCryptoKxDesc *desc),
                              REG(a1, ZZ9KCryptoResult *result));
static int zz9k_lib_crypto_verify(REG(a6, struct ZZ9KBase *base),
                                  REG(a0, const ZZ9KCryptoVerifyDesc *desc),
                                  REG(a1, int *valid));
static int zz9k_lib_audio_stream_play(REG(a6, struct ZZ9KBase *base),
                                      REG(d0, uint32_t session),
                                      REG(d1, uint32_t flags),
                                      REG(a0, ZZ9KAudioStreamResult *result));
static int zz9k_lib_audio_stream_stop(REG(a6, struct ZZ9KBase *base),
                                      REG(d0, uint32_t session),
                                      REG(d1, uint32_t flags),
                                      REG(a0, ZZ9KAudioStreamResult *result));
static int zz9k_lib_audio_stream_set_gain(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t gain),
    REG(d2, uint32_t flags),
    REG(a0, ZZ9KAudioStreamResult *result));
static int zz9k_lib_query_palette(REG(a6, struct ZZ9KBase *base),
                                  REG(a0, const ZZ9KPaletteQueryDesc *desc));
static int zz9k_lib_voice_open(REG(a6, struct ZZ9KBase *base),
                               REG(a0, const ZZ9KVoiceOpenDesc *desc),
                               REG(a1, ZZ9KVoiceSession *session));
static int zz9k_lib_voice_close(REG(a6, struct ZZ9KBase *base),
                                REG(a0, ZZ9KVoiceSession *session));
static int zz9k_lib_voice_reset(REG(a6, struct ZZ9KBase *base),
                                REG(a0, ZZ9KVoiceSession *session));
static int zz9k_lib_voice_upload(REG(a6, struct ZZ9KBase *base),
                                 REG(a0, ZZ9KVoiceSession *session),
                                 REG(a1, const ZZ9KVoiceUploadDesc *desc));
static uint32_t zz9k_lib_voice_write(REG(a6, struct ZZ9KBase *base),
                                     REG(a0, ZZ9KVoiceSession *session),
                                     REG(a1, const ZZ9KVoiceRecord *records),
                                     REG(d0, uint32_t count));
static int zz9k_lib_voice_get_status(REG(a6, struct ZZ9KBase *base),
                                     REG(a0, ZZ9KVoiceSession *session),
                                     REG(a1, ZZ9KVoiceStatus *status));
static int zz9k_lib_crypto_modpow(REG(a6, struct ZZ9KBase *base),
                                  REG(a0, const ZZ9KCryptoModPowDesc *desc),
                                  REG(a1, ZZ9KCryptoResult *result));

static const APTR zz9k_lib_vectors[] = {
  (APTR)zz9k_lib_open,
  (APTR)zz9k_lib_close,
  (APTR)zz9k_lib_expunge,
  (APTR)zz9k_lib_null,
  (APTR)zz9k_lib_query_caps,
  (APTR)zz9k_lib_query_service,
  (APTR)zz9k_lib_ping,
  (APTR)zz9k_lib_call,
  (APTR)zz9k_lib_call_async,
  (APTR)zz9k_lib_call_async_batch,
  (APTR)zz9k_lib_poll,
  (APTR)zz9k_lib_alloc_shared,
  (APTR)zz9k_lib_free_shared,
  (APTR)zz9k_lib_mem_fill,
  (APTR)zz9k_lib_mem_copy,
  (APTR)zz9k_lib_alloc_surface,
  (APTR)zz9k_lib_alloc_surface_ex,
  (APTR)zz9k_lib_free_surface,
  (APTR)zz9k_lib_map_framebuffer_surface,
  (APTR)zz9k_lib_scale_image,
  (APTR)zz9k_lib_read_diag,
  (APTR)zz9k_lib_call_async_msg,
  (APTR)zz9k_lib_call_async_batch_msg,
  (APTR)zz9k_lib_cancel_async,
  (APTR)zz9k_lib_wait_async,
  (APTR)zz9k_lib_wait_async_batch,
  (APTR)zz9k_lib_decode_image,
  (APTR)zz9k_lib_crypto_hash,
  (APTR)zz9k_lib_crypto_hash_batch,
  (APTR)zz9k_lib_crypto_stream,
  (APTR)zz9k_lib_crypto_stream_batch,
  (APTR)zz9k_lib_crypto_aead,
  (APTR)zz9k_lib_crypto_aead_batch,
  (APTR)zz9k_lib_fill_surface,
  (APTR)zz9k_lib_copy_surface,
  (APTR)zz9k_lib_image_session_begin,
  (APTR)zz9k_lib_image_session_feed,
  (APTR)zz9k_lib_image_session_close,
  (APTR)zz9k_lib_scale_image_clipped,
  (APTR)zz9k_lib_decode_jpeg,
  (APTR)zz9k_lib_decode_png,
  (APTR)zz9k_lib_decode_gif,
  (APTR)zz9k_lib_decode_mp3,
  (APTR)zz9k_lib_audio_stream_begin,
  (APTR)zz9k_lib_audio_stream_feed,
  (APTR)zz9k_lib_audio_stream_read,
  (APTR)zz9k_lib_audio_stream_close,
  (APTR)zz9k_lib_crypto_kx,
  (APTR)zz9k_lib_crypto_verify,
  (APTR)zz9k_lib_audio_stream_play,
  (APTR)zz9k_lib_audio_stream_stop,
  (APTR)zz9k_lib_query_palette,
  (APTR)zz9k_lib_audio_stream_set_gain,
  (APTR)zz9k_lib_image_animation_frame_next,
  (APTR)zz9k_lib_image_animation_frame_present,
  (APTR)zz9k_lib_image_animation_frame_retire,
  (APTR)zz9k_lib_image_animation_restart,
  (APTR)zz9k_lib_audio_stream_begin_ex,
  (APTR)zz9k_lib_voice_open,
  (APTR)zz9k_lib_voice_close,
  (APTR)zz9k_lib_voice_reset,
  (APTR)zz9k_lib_voice_upload,
  (APTR)zz9k_lib_voice_write,
  (APTR)zz9k_lib_voice_get_status,
  (APTR)zz9k_lib_crypto_modpow,
  (APTR)zz9k_lib_open_board,
  (APTR)zz9k_lib_close_board,
  (APTR)-1
};

static const struct Resident zz9k_romtag __attribute__((used)) = {
  RTC_MATCHWORD,
  (struct Resident *)&zz9k_romtag,
  (APTR)(&zz9k_romtag + 1),
  0,
  ZZ9K_LIBRARY_VERSION,
  NT_LIBRARY,
  0,
  (char *)ZZ9K_LIBRARY_NAME,
  (char *)ZZ9K_LIBRARY_ID_STRING,
  (APTR)zz9k_lib_init
};

/* Exec walks a server chain with `jsr (a5)` / `beq next`: it reads the Z
 * flag a server returns with, not D0. A C return cannot promise a flag
 * state, because restoring a saved data register after the result is set
 * changes Z. A server that looks "handled" by accident hides the card from
 * the servers behind it; the level then stays asserted and the machine
 * locks. Exec is therefore given these frames, which set Z from the result
 * of the C server. A1 (is_Data) passes through. */
#define ZZ9K_LIB_INT_SERVER_FRAME(entry, server) \
  __asm__("\t.even\n"                           \
          "_" #entry ":\n"                      \
          "\tjbsr\t_" #server "\n"              \
          "\ttst.l\td0\n"                       \
          "\trts\n")

static ULONG __attribute__((used))
zz9k_lib_irq_server(REG(a1, struct ZZ9KBase *base))
{
  uint16_t status;

  if (!base || !base->core.ctx ||
      zz9k_interrupt_status(base->core.ctx, &status) != ZZ9K_STATUS_OK ||
      (status & ZZ9K_INTERRUPT_SDK) == 0U) {
    return 0;
  }

  base->irq_last_status = status;
  base->irq_hits++;
  zz9k_completion_irq_ack(base->core.ctx);
  if (base->irq_task && base->irq_signal_mask) {
    Signal(base->irq_task, base->irq_signal_mask);
  }
  return 1;
}
ZZ9K_LIB_INT_SERVER_FRAME(zz9k_lib_irq_isr, zz9k_lib_irq_server);

/* INTB_VERTB is a real Amiga vblank source.  The board VBlank source is
 * optional and starts disabled, so it cannot drive the owner check. */
static ULONG __attribute__((used))
zz9k_lib_vblank_server(REG(a1, struct ZZ9KBase *base))
{
  if (!base) {
    return 0;
  }
  /* The service task turns these into the owner check; the interrupt
   * itself never walks a task list. */
  base->vblank_ticks++;
  if (base->irq_task && base->irq_signal_mask) {
    Signal(base->irq_task, base->irq_signal_mask);
  }
  return 0;
}
ZZ9K_LIB_INT_SERVER_FRAME(zz9k_lib_vblank_isr, zz9k_lib_vblank_server);

static void zz9k_lib_task_stamp_read(struct Task *task, ZZ9KTaskStamp *out)
{
  out->task = task;
  out->name = task->tc_Node.ln_Name;
  out->type = task->tc_Node.ln_Type;
  out->task_num = task->tc_Node.ln_Type == NT_PROCESS ?
      (uint32_t)((struct Process *)task)->pr_TaskNum : 0U;
}

/* Whether `wanted` is still on one of Exec's task lists (the running task
 * is on none), and if so what it looks like now. Exec moves a task between
 * its lists with interrupts disabled, for instance when an interrupt
 * signals it, so the walk disables them too; Forbid would let it follow a
 * node into the wrong list and miss a live task. Nothing blocks inside. */
static int zz9k_lib_task_lookup(const void *wanted, ZZ9KTaskStamp *out)
{
  int found;

  Disable();
  found = zz9k_lib_reap_task_listed(wanted, SysBase->ThisTask,
                                    SysBase->TaskReady.lh_Head,
                                    SysBase->TaskWait.lh_Head);
  if (found) {
    zz9k_lib_task_stamp_read((struct Task *)wanted, out);
  }
  Enable();
  return found;
}

static int zz9k_lib_irq_install_locked(struct ZZ9KBase *base)
{
  if (!base || !base->core.ctx) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  if (!zz9k_completion_irq_supported(base->core.ctx) || base->irq_installed) {
    return ZZ9K_STATUS_OK;
  }

  /* INT2 vs INT6: ENV:ZZ9K_INT2, then the ZZ9000.CFG `int2` key
   * (shared decision in zz9k_sdk_use_int2 so every SDK interrupt
   * consumer picks the same line). */
  base->irq_int_bit = zz9k_sdk_use_int2(base->core.ctx) ? INTB_PORTS
                                                        : INTB_EXTER;
  memset(&base->irq, 0, sizeof(base->irq));
  base->irq.is_Node.ln_Type = NT_INTERRUPT;
  base->irq.is_Node.ln_Pri = 0;
  base->irq.is_Node.ln_Name = (char *)"zz9k.library SDK IRQ";
  base->irq.is_Data = base;
  base->irq.is_Code = (void *)zz9k_lib_irq_isr;

  Forbid();
  AddIntServer(base->irq_int_bit, &base->irq);
  Permit();
  base->irq_installed = 1;
  return ZZ9K_STATUS_OK;
}

static void zz9k_lib_vblank_install_locked(struct ZZ9KBase *base)
{
  if (!base || base->vblank_installed) {
    return;
  }
  memset(&base->vblank_irq, 0, sizeof(base->vblank_irq));
  base->vblank_irq.is_Node.ln_Type = NT_INTERRUPT;
  base->vblank_irq.is_Node.ln_Pri = 0;
  base->vblank_irq.is_Node.ln_Name = (char *)"zz9k.library VBlank";
  base->vblank_irq.is_Data = base;
  base->vblank_irq.is_Code = (void *)zz9k_lib_vblank_isr;
  Forbid();
  AddIntServer(INTB_VERTB, &base->vblank_irq);
  Permit();
  base->vblank_installed = 1;
}

static void zz9k_lib_irq_disable_locked(struct ZZ9KBase *base)
{
  if (!base || !base->core.ctx || !base->irq_enabled) {
    return;
  }

  (void)zz9k_completion_irq_enable(base->core.ctx, 0);
  (void)zz9k_completion_irq_ack(base->core.ctx);
  base->irq_enabled = 0;
}

static void zz9k_lib_irq_remove_locked(struct ZZ9KBase *base)
{
  if (!base || !base->irq_installed) {
    return;
  }

  Forbid();
  RemIntServer(base->irq_int_bit, &base->irq);
  Permit();

  base->irq_installed = 0;
  base->irq_task = 0;
  base->irq_signal_mask = 0;
}

static void zz9k_lib_vblank_remove_locked(struct ZZ9KBase *base)
{
  if (!base || !base->vblank_installed) {
    return;
  }
  Forbid();
  RemIntServer(INTB_VERTB, &base->vblank_irq);
  Permit();
  base->vblank_installed = 0;
}

static void zz9k_lib_irq_stop_locked(struct ZZ9KBase *base)
{
  zz9k_lib_irq_disable_locked(base);
  zz9k_lib_irq_remove_locked(base);
  zz9k_lib_vblank_remove_locked(base);
}

static int zz9k_lib_prepare_irq_wait_locked(struct ZZ9KBase *base)
{
  BYTE signal_bit;
  int status;

  if (!base || !base->core.ctx) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  if (!zz9k_completion_irq_supported(base->core.ctx)) {
    return ZZ9K_STATUS_UNSUPPORTED;
  }

  signal_bit = AllocSignal(-1);
  if (signal_bit < 0) {
    return ZZ9K_STATUS_NO_MEMORY;
  }

  status = zz9k_lib_irq_install_locked(base);
  if (status != ZZ9K_STATUS_OK) {
    FreeSignal(signal_bit);
    return status;
  }

  base->irq_task = FindTask(0);
  base->irq_signal_bit = signal_bit;
  base->irq_signal_mask = 1UL << signal_bit;
  (void)SetSignal(0, base->irq_signal_mask);
  (void)zz9k_completion_irq_ack(base->core.ctx);

  status = zz9k_completion_irq_enable(base->core.ctx, 1);
  if (status != ZZ9K_STATUS_OK) {
    base->irq_task = 0;
    base->irq_signal_mask = 0;
    base->irq_signal_bit = -1;
    FreeSignal(signal_bit);
    return status;
  }

  base->irq_enabled = 1;
  return ZZ9K_STATUS_OK;
}

static void zz9k_lib_finish_irq_wait_locked(struct ZZ9KBase *base)
{
  BYTE signal_bit;

  if (!base) {
    return;
  }

  signal_bit = base->irq_signal_bit;
  zz9k_lib_irq_disable_locked(base);
  base->irq_task = 0;
  base->irq_signal_mask = 0;
  base->irq_signal_bit = -1;
  if (signal_bit >= 0) {
    FreeSignal(signal_bit);
  }
}

static int zz9k_lib_timer_wait_open(struct ZZ9KTimerWait *timer)
{
  if (!timer) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }

  memset(timer, 0, sizeof(*timer));
  timer->port = CreateMsgPort();
  if (!timer->port) {
    return ZZ9K_STATUS_NO_MEMORY;
  }

  timer->request = (struct timerequest *)CreateIORequest(
      timer->port, sizeof(struct timerequest));
  if (!timer->request) {
    DeleteMsgPort(timer->port);
    memset(timer, 0, sizeof(*timer));
    return ZZ9K_STATUS_NO_MEMORY;
  }

  if (OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_MICROHZ,
                 (struct IORequest *)timer->request, 0) != 0) {
    DeleteIORequest((struct IORequest *)timer->request);
    DeleteMsgPort(timer->port);
    memset(timer, 0, sizeof(*timer));
    return ZZ9K_STATUS_UNSUPPORTED;
  }

  timer->device_open = 1;
  timer->signal_mask = 1UL << timer->port->mp_SigBit;
  return ZZ9K_STATUS_OK;
}

static void zz9k_lib_timer_wait_close(struct ZZ9KTimerWait *timer)
{
  if (!timer) {
    return;
  }

  if (timer->device_open) {
    CloseDevice((struct IORequest *)timer->request);
  }
  if (timer->request) {
    DeleteIORequest((struct IORequest *)timer->request);
  }
  if (timer->port) {
    DeleteMsgPort(timer->port);
  }
  memset(timer, 0, sizeof(*timer));
}

static void zz9k_lib_timer_wait_arm(struct ZZ9KTimerWait *timer,
                                    uint32_t seconds, uint32_t micros)
{
  timer->request->tr_node.io_Command = TR_ADDREQUEST;
  timer->request->tr_time.tv_secs = seconds;
  timer->request->tr_time.tv_micro = micros;
  SendIO((struct IORequest *)timer->request);
}

static void zz9k_lib_timer_wait_disarm(struct ZZ9KTimerWait *timer,
                                       UBYTE *armed)
{
  if (!timer || !timer->request || !armed || !*armed) {
    return;
  }
  if (!CheckIO((struct IORequest *)timer->request)) {
    AbortIO((struct IORequest *)timer->request);
  }
  WaitIO((struct IORequest *)timer->request);
  *armed = 0;
}

static void zz9k_lib_sync_call_notify(ZZ9KAsyncRequest *async,
                                      void *user_data)
{
  struct ZZ9KSyncCall *call = (struct ZZ9KSyncCall *)user_data;

  (void)async;
  if (call && call->task && call->signal_mask) {
    zz9k_lib_sync_call_signal(call->task, call->signal_mask);
  }
}

static int zz9k_lib_sync_call_submit(void *opaque, void *record)
{
  struct ZZ9KBase *base = (struct ZZ9KBase *)opaque;
  struct ZZ9KSyncCall *call = (struct ZZ9KSyncCall *)record;
  struct ZZ9KOpener *opener;
  int status;

  opener = zz9k_lib_find_opener_locked(base, call->task, 0);
  status = ZZ9KSetClientId(&base->core,
                           opener ? opener->lease.client_id : 0U);
  if (status == ZZ9K_STATUS_OK) {
    status = ZZ9KCallAsync(&base->core, &call->async, call->request,
                           zz9k_lib_sync_call_notify, call);
    (void)ZZ9KSetClientId(&base->core, 0U);
  }
  if (status == ZZ9K_STATUS_QUEUED && call->deadline_timer.request &&
      call->timeout_ticks != 0U) {
    zz9k_lib_timer_wait_arm(&call->deadline_timer,
                            call->timeout_ticks / 50U,
                            (call->timeout_ticks % 50U) * 20000U);
    call->deadline_armed = 1U;
  }
  return status;
}

static int zz9k_lib_sync_call_poll(void *opaque, void *record)
{
  struct ZZ9KBase *base = (struct ZZ9KBase *)opaque;
  struct ZZ9KSyncCall *call = (struct ZZ9KSyncCall *)record;

  call->drained = 0U;
  return ZZ9KPoll(&base->core, 16U, &call->drained);
}

static int zz9k_lib_sync_call_completed(void *record)
{
  return ((struct ZZ9KSyncCall *)record)->async.completed != 0U;
}

static int zz9k_lib_sync_call_status(void *record)
{
  return ((struct ZZ9KSyncCall *)record)->async.status;
}

static int zz9k_lib_sync_call_cancel(void *opaque, void *record)
{
  struct ZZ9KBase *base = (struct ZZ9KBase *)opaque;
  struct ZZ9KSyncCall *call = (struct ZZ9KSyncCall *)record;

  return ZZ9KCancelAsync(&base->core, &call->async);
}

static int zz9k_lib_sync_call_fallback(void *record)
{
  struct ZZ9KSyncCall *call = (struct ZZ9KSyncCall *)record;

  Delay(1);
  call->fallback_ticks++;
  return call->fallback_ticks >= call->timeout_ticks
             ? ZZ9K_STATUS_TIMEOUT
             : ZZ9K_STATUS_OK;
}

static int zz9k_lib_sync_call_wait(void *record)
{
  return zz9k_lib_sync_call_wait_step(record);
}

static int zz9k_lib_wait_for_irq_event(ZZ9KLibrary *library,
                                       void *user_data)
{
  struct ZZ9KBase *base;
  struct ZZ9KTimerWait timer;
  ULONG wait_mask;
  ULONG signals;
  int timer_ok;

  (void)library;
  base = (struct ZZ9KBase *)user_data;
  if (!base || !base->irq_signal_mask) {
    return ZZ9K_STATUS_OK;
  }

  timer_ok = zz9k_lib_timer_wait_open(&timer) == ZZ9K_STATUS_OK;
  wait_mask = base->irq_signal_mask | SIGBREAKF_CTRL_C;
  if (timer_ok) {
    timer.request->tr_node.io_Command = TR_ADDREQUEST;
    timer.request->tr_time.tv_secs = 0;
    timer.request->tr_time.tv_micro = ZZ9K_LIB_IRQ_WAIT_MICROS;
    SendIO((struct IORequest *)timer.request);
    wait_mask |= timer.signal_mask;
  }

  signals = Wait(wait_mask);

  if (timer_ok) {
    if (!CheckIO((struct IORequest *)timer.request)) {
      AbortIO((struct IORequest *)timer.request);
    }
    WaitIO((struct IORequest *)timer.request);
    zz9k_lib_timer_wait_close(&timer);
  }

  if (signals & SIGBREAKF_CTRL_C) {
    return ZZ9K_STATUS_CANCELLED;
  }

  return ZZ9K_STATUS_OK;
}

static void zz9k_lib_signal_dispatcher_start_locked(struct ZZ9KBase *base,
                                                    int status)
{
  base->dispatcher_start_status = status;
  if (base->dispatcher_start_task && base->dispatcher_start_signal_mask) {
    Signal(base->dispatcher_start_task, base->dispatcher_start_signal_mask);
  }
}

static void zz9k_lib_signal_dispatcher_stop(struct Task *task,
                                            ULONG signal_mask)
{
  if (task && signal_mask) {
    Signal(task, signal_mask);
  }
}

static void zz9k_lib_dispatcher_proc(void)
{
  struct Process *process;
  struct ZZ9KBase *base;
  struct Task *stop_task;
  BYTE signal_bit;
  ULONG signal_mask;
  ULONG stop_signal_mask;
  int status;
  unsigned int lock_misses = 0U;

  process = (struct Process *)FindTask(0);
  base = (struct ZZ9KBase *)process->pr_Task.tc_UserData;
  signal_bit = AllocSignal(-1);
  if (!base || signal_bit < 0) {
    if (base) {
      ObtainSemaphore(&base->lock);
      base->dispatcher_process = 0;
      base->dispatcher_starting = 0;
      zz9k_lib_signal_dispatcher_start_locked(base,
          ZZ9K_STATUS_NO_MEMORY);
      stop_task = base->dispatcher_stop_task;
      stop_signal_mask = base->dispatcher_stop_signal_mask;
      base->dispatcher_stop_task = 0;
      base->dispatcher_stop_signal_mask = 0;
      ReleaseSemaphore(&base->lock);
      zz9k_lib_signal_dispatcher_stop(stop_task, stop_signal_mask);
    }
    return;
  }

  signal_mask = 1UL << signal_bit;
  ObtainSemaphore(&base->lock);
  if (base->dispatcher_stop_requested) {
    base->dispatcher_process = 0;
    base->dispatcher_starting = 0;
    zz9k_lib_signal_dispatcher_start_locked(base,
        ZZ9K_STATUS_CANCELLED);
    stop_task = base->dispatcher_stop_task;
    stop_signal_mask = base->dispatcher_stop_signal_mask;
    base->dispatcher_stop_task = 0;
    base->dispatcher_stop_signal_mask = 0;
    ReleaseSemaphore(&base->lock);
    zz9k_lib_signal_dispatcher_stop(stop_task, stop_signal_mask);
    FreeSignal(signal_bit);
    return;
  }

  base->dispatcher_task = (struct Task *)process;
  base->dispatcher_signal_bit = signal_bit;
  base->dispatcher_signal_mask = signal_mask;
  base->irq_task = (struct Task *)process;
  base->irq_signal_mask = signal_mask;
  zz9k_lib_vblank_install_locked(base);
  status = zz9k_lib_irq_install_locked(base);
  if (status == ZZ9K_STATUS_OK &&
      zz9k_completion_irq_supported(base->core.ctx)) {
    (void)zz9k_completion_irq_ack(base->core.ctx);
    status = zz9k_completion_irq_enable(base->core.ctx, 1);
    if (status == ZZ9K_STATUS_OK) {
      base->irq_enabled = 1;
    }
  }
  if (status != ZZ9K_STATUS_OK) {
    zz9k_lib_irq_remove_locked(base);
    zz9k_lib_vblank_remove_locked(base);
    base->dispatcher_process = 0;
    base->dispatcher_task = 0;
    base->dispatcher_signal_bit = -1;
    base->dispatcher_signal_mask = 0;
    base->dispatcher_starting = 0;
    base->irq_task = 0;
    base->irq_signal_mask = 0;
    zz9k_lib_signal_dispatcher_start_locked(base, status);
    ReleaseSemaphore(&base->lock);
    FreeSignal(signal_bit);
    return;
  }
  base->dispatcher_running = 1;
  base->dispatcher_starting = 0;
  zz9k_lib_signal_dispatcher_start_locked(base, ZZ9K_STATUS_OK);
  ReleaseSemaphore(&base->lock);

  Signal((struct Task *)process, signal_mask);

  for (;;) {
    ULONG signals;

    signals = Wait(signal_mask | SIGBREAKF_CTRL_C);
    if (signals & SIGBREAKF_CTRL_C) {
      break;
    }
    if (zz9k_lib_dispatcher_wake(base, &base->lock, &lock_misses)) {
      break;
    }
  }

  ObtainSemaphore(&base->lock);
  zz9k_lib_irq_disable_locked(base);
  zz9k_lib_irq_remove_locked(base);
  zz9k_lib_vblank_remove_locked(base);
  base->dispatcher_process = 0;
  base->dispatcher_task = 0;
  base->dispatcher_signal_bit = -1;
  base->dispatcher_signal_mask = 0;
  base->dispatcher_running = 0;
  base->dispatcher_starting = 0;
  base->dispatcher_stop_requested = 0;
  stop_task = base->dispatcher_stop_task;
  stop_signal_mask = base->dispatcher_stop_signal_mask;
  base->dispatcher_stop_task = 0;
  base->dispatcher_stop_signal_mask = 0;
  ReleaseSemaphore(&base->lock);

  zz9k_lib_signal_dispatcher_stop(stop_task, stop_signal_mask);
  FreeSignal(signal_bit);
}

static int zz9k_lib_dispatcher_ensure(struct ZZ9KBase *base)
{
  struct Process *process;
  BYTE signal_bit;
  ULONG signal_mask;
  int status;

  if (!base) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }

  signal_bit = AllocSignal(-1);
  if (signal_bit < 0) {
    return ZZ9K_STATUS_NO_MEMORY;
  }
  signal_mask = 1UL << signal_bit;

  ObtainSemaphore(&base->lock);
  if (base->dispatcher_process || base->dispatcher_running ||
      base->dispatcher_starting) {
    ReleaseSemaphore(&base->lock);
    FreeSignal(signal_bit);
    return ZZ9K_STATUS_OK;
  }

  if (!base->core.ctx) {
    ReleaseSemaphore(&base->lock);
    FreeSignal(signal_bit);
    return ZZ9K_STATUS_UNSUPPORTED;
  }

  base->dispatcher_start_task = FindTask(0);
  base->dispatcher_start_signal_mask = signal_mask;
  base->dispatcher_start_status = ZZ9K_STATUS_BUSY;
  base->dispatcher_starting = 1;
  base->dispatcher_stop_requested = 0;

  Forbid();
  process = CreateNewProcTags(NP_Entry, (ULONG)zz9k_lib_dispatcher_proc,
                              NP_Name,
                              (ULONG)"zz9k.library dispatcher",
                              NP_Priority, 0, TAG_DONE);
  if (process) {
    process->pr_Task.tc_UserData = base;
  }
  Permit();

  if (!process) {
    base->dispatcher_start_task = 0;
    base->dispatcher_start_signal_mask = 0;
    base->dispatcher_start_status = ZZ9K_STATUS_NO_MEMORY;
    base->dispatcher_starting = 0;
    ReleaseSemaphore(&base->lock);
    FreeSignal(signal_bit);
    return ZZ9K_STATUS_NO_MEMORY;
  }

  base->dispatcher_process = process;
  ReleaseSemaphore(&base->lock);

  Wait(signal_mask);

  ObtainSemaphore(&base->lock);
  status = base->dispatcher_start_status;
  base->dispatcher_start_task = 0;
  base->dispatcher_start_signal_mask = 0;
  if (status != ZZ9K_STATUS_OK && !base->dispatcher_running) {
    base->dispatcher_process = 0;
  }
  ReleaseSemaphore(&base->lock);

  FreeSignal(signal_bit);
  return status;
}

/* Called by a synchronous caller about to sleep, with the transport lock
 * released. The first one starts the dispatcher, so the completion
 * interrupt can drain the ring and signal the owner; the owner's tick stays
 * the fallback. A dispatcher that cannot start is not retried on every
 * call. */
static void zz9k_lib_sync_call_ensure_dispatcher(void *opaque)
{
  struct ZZ9KBase *base = (struct ZZ9KBase *)opaque;

  if (base->dispatcher_running || base->dispatcher_start_failed) {
    return;
  }
  if (zz9k_lib_dispatcher_ensure(base) != ZZ9K_STATUS_OK) {
    base->dispatcher_start_failed = 1;
  }
}

static void zz9k_lib_dispatcher_stop(struct ZZ9KBase *base)
{
  BYTE signal_bit;
  ULONG signal_mask;
  int should_wait;

  if (!base) {
    return;
  }

  signal_bit = AllocSignal(-1);
  signal_mask = signal_bit >= 0 ? (1UL << signal_bit) : 0;
  if (signal_mask) (void)SetSignal(0, signal_mask);
  should_wait = 0;

  ObtainSemaphore(&base->lock);
  if (base->dispatcher_process || base->dispatcher_running ||
      base->dispatcher_starting) {
    base->dispatcher_stop_requested = 1;
    should_wait = 1;
    if (signal_bit >= 0) {
      base->dispatcher_stop_task = FindTask(0);
      base->dispatcher_stop_signal_mask = signal_mask;
    }
    if (base->dispatcher_task) {
      Signal(base->dispatcher_task, SIGBREAKF_CTRL_C);
    }
  }
  ReleaseSemaphore(&base->lock);

  if (should_wait && signal_bit >= 0) {
    Wait(signal_mask);
  } else if (should_wait) {
    /* No spare signal. Wait for the worker to detach before closing its
     * transport, without holding the semaphore it needs to exit. */
    for (;;) {
      ObtainSemaphore(&base->lock);
      should_wait = base->dispatcher_process != 0;
      ReleaseSemaphore(&base->lock);
      if (!should_wait) break;
      Delay(1);
    }
  }
  if (signal_bit >= 0) {
    FreeSignal(signal_bit);
  }
}

static int zz9k_lib_open_core_locked(struct ZZ9KBase *base)
{
  int status;

  if (base->core.ctx) {
    return ZZ9K_STATUS_OK;
  }

  ZZ9KInit(&base->core);
  if (base->parent) {
    ZZ9KContext *ctx;

    status = zz9k_resident_open_board(&ctx, &base->selected_board);
    if (status == ZZ9K_STATUS_OK) {
      status = ZZ9KAttachContext(&base->core, ctx, 1);
    }
  } else {
    status = ZZ9KOpen(&base->core);
  }
  base->last_open_status = status;
  return status;
}

static struct ZZ9KOpener *zz9k_lib_find_opener_locked(
    struct ZZ9KBase *base, struct Task *task, struct ZZ9KOpener **previous);

static int zz9k_lib_enter(struct ZZ9KBase *base)
{
  struct ZZ9KOpener *opener;
  int status;

  if (!base) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }

  ObtainSemaphore(&base->lock);
  status = zz9k_lib_open_core_locked(base);
  if (status == ZZ9K_STATUS_OK) {
    opener = zz9k_lib_find_opener_locked(base, FindTask(0), 0);
    status = ZZ9KSetClientId(&base->core,
                             opener ? opener->lease.client_id : 0U);
  }
  if (status != ZZ9K_STATUS_OK) {
    ReleaseSemaphore(&base->lock);
  }

  return status;
}

static void zz9k_lib_leave(struct ZZ9KBase *base)
{
  if (base) {
    (void)ZZ9KSetClientId(&base->core, 0U);
    ReleaseSemaphore(&base->lock);
  }
}

static struct ZZ9KOpener *zz9k_lib_find_opener_locked(
    struct ZZ9KBase *base, struct Task *task, struct ZZ9KOpener **previous)
{
  struct ZZ9KOpener *opener;
  struct ZZ9KOpener *prior = 0;

  for (opener = base->openers; opener; opener = opener->next) {
    if (opener->task == task) {
      if (previous) *previous = prior;
      return opener;
    }
    prior = opener;
  }
  if (previous) *previous = prior;
  return 0;
}

static uint16_t zz9k_lib_allocate_client_id_locked(
    struct ZZ9KBase *base);

static int zz9k_lib_retain(struct ZZ9KBase *base)
{
  struct ZZ9KOpener *opener;
  struct Task *task = FindTask(0);
  ZZ9KTaskStamp stamp;
  int status = ZZ9K_STATUS_OK;

  zz9k_lib_task_stamp_read(task, &stamp);
  ObtainSemaphore(&base->lock);
  if (base->closing_core || base->library.lib_OpenCnt == UINT16_MAX) {
    status = ZZ9K_STATUS_BUSY;
    goto done;
  }

  opener = zz9k_lib_find_opener_locked(base, task, 0);
  if (opener && zz9k_lib_opener_stale(opener->dead, &opener->stamp, &stamp)) {
    /* Exec reused the address. Leave the old lease for the reaper. */
    opener->task = 0;
    opener->dead = 1U;
    opener = 0;
  }
  if (opener) {
    status = ZZ9KClientLeaseRetain(&opener->lease);
  } else {
    uint16_t client_id = zz9k_lib_allocate_client_id_locked(base);

    if (client_id == 0U) {
      status = ZZ9K_STATUS_BUSY;
      goto done;
    }
    opener = (struct ZZ9KOpener *)AllocVec(sizeof(*opener),
                                            MEMF_PUBLIC | MEMF_CLEAR);
    if (!opener) {
      status = ZZ9K_STATUS_NO_MEMORY;
      goto done;
    }
    opener->task = task;
    opener->stamp = stamp;
    ZZ9KClientLeaseInit(&opener->lease, client_id);
    opener->next = base->openers;
    base->openers = opener;
  }
  if (status == ZZ9K_STATUS_OK) {
    base->library.lib_OpenCnt++;
    base->library.lib_Flags &= (uint8_t)~LIBF_DELEXP;
  }
done:
  ReleaseSemaphore(&base->lock);
  return status;
}

static struct ZZ9KBase *zz9k_lib_open(REG(a6, struct ZZ9KBase *base))
{
  return base && zz9k_lib_retain(base) == ZZ9K_STATUS_OK ? base : 0;
}

static uint16_t zz9k_lib_allocate_client_id_locked(struct ZZ9KBase *base)
{
  uint16_t candidate;
  uint16_t attempts;

  for (attempts = 0U;
       attempts < (ZZ9K_ENTRY_CLIENT_ID_MASK >> ZZ9K_ENTRY_CLIENT_ID_SHIFT);
       attempts++) {
    struct ZZ9KOpener *opener;

    candidate = base->next_client_id;
    if (candidate == 0U ||
        candidate > (ZZ9K_ENTRY_CLIENT_ID_MASK >>
                     ZZ9K_ENTRY_CLIENT_ID_SHIFT)) {
      candidate = 1U;
    }
    base->next_client_id = (uint16_t)(candidate + 1U);
    for (opener = base->openers; opener; opener = opener->next) {
      if (opener->lease.client_id == candidate) {
        break;
      }
    }
    if (!opener) {
      return candidate;
    }
  }
  return 0U;
}

static BPTR zz9k_lib_close(REG(a6, struct ZZ9KBase *base))
{
  BPTR segment;
  struct ZZ9KOpener *opener;
  struct ZZ9KOpener *previous;
  struct Task *task;
  int release_opener;
  int action;
  int last;

  if (!base || base->library.lib_OpenCnt == 0) return 0;
  task = FindTask(0);
  ObtainSemaphore(&base->lock);
  opener = zz9k_lib_find_opener_locked(base, task, &previous);
  if (!opener) {
    ReleaseSemaphore(&base->lock);
    return 0;
  }
  action = zz9k_lib_opener_close_action(opener->dead,
                                        opener->lease.references);
  release_opener = action == ZZ9K_OPENER_CLOSE_RELEASE;
  if (action == ZZ9K_OPENER_CLOSE_LEAVE_TO_REAPER) {
    /* The service task already took this record, for instance because the
     * task changed its own name. It releases the client id and frees it. */
    opener->lease.references = 0U;
  } else if (!release_opener) {
    opener->lease.references--;
  } else {
    opener->closing = 1U;
    /*
     * Keep the closing opener linked until the firmware has quiesced its
     * resources, but never hold the transport lock over a BUSY retry.  Each
     * zz9k_lib_call submits, polls, and waits with the lock released.
     */
    opener->lease.references = 0U;
    ReleaseSemaphore(&base->lock);
    if (base->core.ctx) {
      ZZ9KRequest request;
      ZZ9KMailboxEntry reply;
      int status;

      memset(&request, 0, sizeof(request));
      request.entry.opcode = ZZ9K_OP_CLIENT_RELEASE;
      request.entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
      do {
        status = zz9k_lib_call(base, &request, &reply,
                               ZZ9K_DEFAULT_TIMEOUT_TICKS);
      } while (status == ZZ9K_STATUS_BUSY);
    }
    ObtainSemaphore(&base->lock);
  }
  if (release_opener) {
    /* The list may have gained openers while the lock was released for
     * the BUSY retries; unlink through a fresh predecessor. */
    if (zz9k_lib_find_opener_locked(base, task, &previous) == opener) {
      if (previous) previous->next = opener->next;
      else base->openers = opener->next;
    }
  }
  last = --base->library.lib_OpenCnt == 0;
  if (last) base->closing_core = 1U;
  ReleaseSemaphore(&base->lock);
  if (release_opener) FreeVec(opener);
  if (last) {
    zz9k_lib_reap_final_close(base);
    ObtainSemaphore(&base->lock);
    zz9k_lib_irq_stop_locked(base);
    ZZ9KClose(&base->core);
    base->closing_core = 0U;
    ReleaseSemaphore(&base->lock);
    if (!base->parent && (base->library.lib_Flags & LIBF_DELEXP)) {
      segment = zz9k_lib_expunge(base);
      return segment;
    }
  }
  return 0;
}

static void zz9k_lib_free_base(struct ZZ9KBase *base)
{
  FreeMem((uint8_t *)base - base->library.lib_NegSize,
          base->library.lib_NegSize + base->library.lib_PosSize);
}

static BPTR zz9k_lib_expunge(REG(a6, struct ZZ9KBase *base))
{
  BPTR segment;

  if (!base || base->parent) {
    return 0;
  }
  if (base->library.lib_OpenCnt != 0 || base->closing_core) {
    base->library.lib_Flags |= LIBF_DELEXP;
    return 0;
  }

  Remove((struct Node *)base);
  while (base->boards) {
    struct ZZ9KBase *board = base->boards;

    base->boards = board->next_board;
    zz9k_lib_free_base(board);
  }
  if (DOSBase) {
    CloseLibrary((struct Library *)DOSBase);
    DOSBase = 0;
  }
  if (UtilityBase) {
    CloseLibrary(UtilityBase);
    UtilityBase = 0;
  }
  segment = base->segment;
  zz9k_lib_free_base(base);
  return segment;
}

static ULONG zz9k_lib_null(void)
{
  return 0;
}

static struct ZZ9KBase *zz9k_lib_init(REG(a0, BPTR segment))
{
  struct ZZ9KBase *base;

  SysBase = *(struct ExecBase **)4;
  DOSBase = (struct DosLibrary *)OpenLibrary((CONST_STRPTR)"dos.library",
                                             36);
  if (!DOSBase) {
    return 0;
  }
  /* GCC's 32-bit multiply and divide helpers (___udivsi3 and friends) jump
   * through UtilityBase. -nostartfiles skips the startup code that opens it,
   * so without this a plain division in the library jumps to 0xffffff63. */
  UtilityBase = OpenLibrary((CONST_STRPTR)"utility.library", 37);
  if (!UtilityBase) {
    CloseLibrary((struct Library *)DOSBase);
    DOSBase = 0;
    return 0;
  }

  base = zz9k_lib_make_base();
  if (!base) {
    CloseLibrary(UtilityBase);
    UtilityBase = 0;
    CloseLibrary((struct Library *)DOSBase);
    DOSBase = 0;
    return 0;
  }
  base->segment = segment;
  AddLibrary((struct Library *)base);
  return base;
}

static struct ZZ9KBase *zz9k_lib_make_base(void)
{
  struct ZZ9KBase *base = (struct ZZ9KBase *)MakeLibrary(
      (CONST_APTR)zz9k_lib_vectors, 0, 0, sizeof(*base), 0);

  if (!base) return 0;
  base->library.lib_Node.ln_Type = NT_LIBRARY;
  base->library.lib_Node.ln_Name = (char *)ZZ9K_LIBRARY_NAME;
  base->library.lib_Flags = LIBF_CHANGED | LIBF_SUMUSED;
  base->library.lib_Version = ZZ9K_LIBRARY_VERSION;
  base->library.lib_Revision = ZZ9K_LIBRARY_REVISION;
  base->library.lib_IdString = (APTR)ZZ9K_LIBRARY_ID_STRING;
  base->last_open_status = ZZ9K_STATUS_OK;
  base->irq_signal_bit = -1;
  base->dispatcher_signal_bit = -1;
  InitSemaphore(&base->lock);
  ZZ9KInit(&base->core);
  return base;
}

static int zz9k_lib_open_board(REG(a6, struct ZZ9KBase *base),
                               REG(d0, uint32_t address),
                               REG(a0, struct Library **card))
{
  struct ZZ9KBase *target;
  ZZ9KBoard board;
  int is_default;
  int status;

  if (!card) return ZZ9K_STATUS_BAD_REQUEST;
  *card = 0;
  if (!base || base->parent || address == 0U) return ZZ9K_STATUS_BAD_REQUEST;

  status = zz9k_resident_find_board(address, &board, &is_default);
  if (status != ZZ9K_STATUS_OK) return status;

  /* Pin the public resident while a private base is in use. */
  status = zz9k_lib_retain(base);
  if (status != ZZ9K_STATUS_OK) return status;

  target = base;
  if (!is_default) {
    ObtainSemaphore(&base->lock);
    for (target = base->boards; target; target = target->next_board) {
      if (target->selected_board.board_addr == address) break;
    }
    if (!target) {
      target = zz9k_lib_make_base();
      if (target) {
        target->parent = base;
        target->selected_board = board;
        target->next_board = base->boards;
        base->boards = target;
      }
    }
    ReleaseSemaphore(&base->lock);
    if (!target) {
      (void)zz9k_lib_close(base);
      return ZZ9K_STATUS_NO_MEMORY;
    }
    status = zz9k_lib_retain(target);
    if (status != ZZ9K_STATUS_OK) {
      (void)zz9k_lib_close(base);
      return status;
    }
  }

  /* Attaching a second board must not touch the default mailbox. */
  ObtainSemaphore(&target->lock);
  status = zz9k_lib_open_core_locked(target);
  if (status == ZZ9K_STATUS_OK) {
    struct ZZ9KOpener *opener = zz9k_lib_find_opener_locked(target, FindTask(0), 0);

    opener->card_references++;
  }
  ReleaseSemaphore(&target->lock);
  if (status != ZZ9K_STATUS_OK) {
    if (target != base) (void)zz9k_lib_close(target);
    (void)zz9k_lib_close(base);
    return status;
  }

  *card = &target->library;
  return ZZ9K_STATUS_OK;
}

static int zz9k_lib_close_board(REG(a6, struct ZZ9KBase *base),
                                REG(a0, struct Library *card))
{
  struct ZZ9KBase *target;
  struct ZZ9KOpener *opener;
  struct Task *task;
  ZZ9KTaskStamp stamp;
  int opened;

  if (!base || base->parent || !card) return ZZ9K_STATUS_BAD_REQUEST;

  if (card == &base->library) {
    target = base;
  } else {
    ObtainSemaphore(&base->lock);
    for (target = base->boards; target; target = target->next_board) {
      if (&target->library == card) break;
    }
    ReleaseSemaphore(&base->lock);
    if (!target) return ZZ9K_STATUS_NOT_FOUND;
  }

  task = FindTask(0);
  zz9k_lib_task_stamp_read(task, &stamp);
  ObtainSemaphore(&target->lock);
  opener = zz9k_lib_find_opener_locked(target, task, 0);
  opened = opener && zz9k_lib_card_close_reference(
      &opener->card_references, opener->dead, opener->closing,
      &opener->stamp, &stamp);
  ReleaseSemaphore(&target->lock);
  if (!opened) return ZZ9K_STATUS_NOT_FOUND;

  if (target != base) (void)zz9k_lib_close(target);
  (void)zz9k_lib_close(base);
  return ZZ9K_STATUS_OK;
}

static int zz9k_lib_query_caps(REG(a6, struct ZZ9KBase *base),
                               REG(a0, ZZ9KCaps *caps))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KQueryCaps(&base->core, caps);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_query_service(REG(a6, struct ZZ9KBase *base),
                                  REG(d0, uint32_t service_id),
                                  REG(a0, ZZ9KServiceInfo *service))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KQueryService(&base->core, service_id, service);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_ping(REG(a6, struct ZZ9KBase *base),
                         REG(a0, const uint8_t *payload),
                         REG(d0, uint32_t payload_len),
                         REG(a1, uint8_t *reply_payload),
                         REG(a2, uint32_t *reply_len))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KPing(&base->core, payload, payload_len, reply_payload,
                    reply_len);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_call(REG(a6, struct ZZ9KBase *base),
                         REG(a0, ZZ9KRequest *request),
                         REG(a1, ZZ9KMailboxEntry *reply),
                         REG(d0, uint32_t timeout_ticks))
{
  struct ZZ9KSyncCall call;
  int status;

  if (!base || !request || !reply) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }

  memset(&call, 0, sizeof(call));
  call.signal_bit = -1;
  call.request = request;
  call.task = FindTask(0);
  call.timeout_ticks = timeout_ticks;
  call.signal_bit = AllocSignal(-1);
  if (call.signal_bit < 0) {
    return ZZ9K_STATUS_NO_MEMORY;
  }
  call.signal_mask = 1UL << call.signal_bit;
  (void)SetSignal(0, call.signal_mask);
  (void)zz9k_lib_timer_wait_open(&call.busy_timer);
  (void)zz9k_lib_timer_wait_open(&call.deadline_timer);

  status = zz9k_lib_enter(base);
  if (status == ZZ9K_STATUS_OK) {
    zz9k_lib_leave(base);
    status = zz9k_lib_sync_call(base, &base->lock, &call);
  }
  if (call.async.completed) {
    *reply = call.async.reply;
  }

  zz9k_lib_timer_wait_disarm(&call.busy_timer, &call.busy_armed);
  zz9k_lib_timer_wait_disarm(&call.busy_timer, &call.tick_armed);
  zz9k_lib_timer_wait_disarm(&call.deadline_timer, &call.deadline_armed);
  zz9k_lib_timer_wait_close(&call.busy_timer);
  zz9k_lib_timer_wait_close(&call.deadline_timer);
  FreeSignal(call.signal_bit);
  return status;
}

static int zz9k_lib_call_async(REG(a6, struct ZZ9KBase *base),
                               REG(a0, ZZ9KAsyncRequest *async),
                               REG(a1, const ZZ9KRequest *request),
                               REG(a2, ZZ9KAsyncCallback callback),
                               REG(a3, void *user_data))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCallAsync(&base->core, async, request, callback, user_data);
  zz9k_lib_leave(base);
  if (status == ZZ9K_STATUS_QUEUED) {
    (void)zz9k_lib_dispatcher_ensure(base);
  }
  return status;
}

static int zz9k_lib_call_async_batch(REG(a6, struct ZZ9KBase *base),
                                     REG(a0, ZZ9KAsyncRequest *asyncs),
                                     REG(a1, const ZZ9KRequest *requests),
                                     REG(d0, uint32_t count),
                                     REG(a2, ZZ9KAsyncCallback callback),
                                     REG(a3, void *user_data),
                                     REG(a4, uint32_t *queued))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCallAsyncBatch(&base->core, asyncs, requests, count,
                              callback, user_data, queued);
  zz9k_lib_leave(base);
  if (status == ZZ9K_STATUS_QUEUED) {
    (void)zz9k_lib_dispatcher_ensure(base);
  }
  return status;
}

static int zz9k_lib_poll(REG(a6, struct ZZ9KBase *base),
                         REG(d0, uint32_t max_completions),
                         REG(a0, uint32_t *completed))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KPoll(&base->core, max_completions, completed);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_alloc_shared(REG(a6, struct ZZ9KBase *base),
                                 REG(d0, uint32_t length),
                                 REG(d1, uint32_t alignment),
                                 REG(d2, uint32_t flags),
                                 REG(a0, ZZ9KSharedBuffer *buffer))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAllocShared(&base->core, length, alignment, flags, buffer);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_free_shared(REG(a6, struct ZZ9KBase *base),
                                REG(d0, uint32_t handle))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KFreeShared(&base->core, handle);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_mem_fill(REG(a6, struct ZZ9KBase *base),
                             REG(d0, uint32_t handle),
                             REG(d1, uint32_t offset),
                             REG(d2, uint32_t length),
                             REG(d3, uint8_t value))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KMemFill(&base->core, handle, offset, length, value);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_mem_copy(REG(a6, struct ZZ9KBase *base),
                             REG(d0, uint32_t dst_handle),
                             REG(d1, uint32_t dst_offset),
                             REG(d2, uint32_t src_handle),
                             REG(d3, uint32_t src_offset),
                             REG(d4, uint32_t length))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KMemCopy(&base->core, dst_handle, dst_offset, src_handle,
                       src_offset, length);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_alloc_surface(REG(a6, struct ZZ9KBase *base),
                                  REG(d0, uint32_t width),
                                  REG(d1, uint32_t height),
                                  REG(d2, uint32_t format),
                                  REG(d3, uint32_t flags),
                                  REG(a0, ZZ9KSurface *surface))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAllocSurface(&base->core, width, height, format, flags,
                            surface);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_alloc_surface_ex(REG(a6, struct ZZ9KBase *base),
                                     REG(d0, uint32_t width),
                                     REG(d1, uint32_t height),
                                     REG(d2, uint32_t format),
                                     REG(d3, uint32_t flags),
                                     REG(d4, uint32_t pitch),
                                     REG(a0, ZZ9KSurface *surface))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAllocSurfaceEx(&base->core, width, height, format, flags,
                              pitch, surface);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_free_surface(REG(a6, struct ZZ9KBase *base),
                                 REG(d0, uint32_t handle))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KFreeSurface(&base->core, handle);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_map_framebuffer_surface(REG(a6,
                                                struct ZZ9KBase *base),
                                            REG(a0, ZZ9KSurface *surface))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KMapFramebufferSurface(&base->core, surface);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_scale_image(REG(a6, struct ZZ9KBase *base),
                                REG(a0, const ZZ9KScaleImageDesc *desc))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KScaleImage(&base->core, desc);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_scale_image_clipped(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KScaleImageClippedDesc *desc))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KScaleImageClipped(&base->core, desc);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_fill_surface(REG(a6, struct ZZ9KBase *base),
                                 REG(a0, const ZZ9KSurfaceFillDesc *desc))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KFillSurface(&base->core, desc);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_copy_surface(REG(a6, struct ZZ9KBase *base),
                                 REG(a0, const ZZ9KSurfaceCopyDesc *desc))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCopySurface(&base->core, desc);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_read_diag(REG(a6, struct ZZ9KBase *base),
                              REG(a0, ZZ9KDiagInfo *diag))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KReadDiag(&base->core, diag);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_call_async_msg(REG(a6, struct ZZ9KBase *base),
                                   REG(a0, ZZ9KAsyncRequest *async),
                                   REG(a1, const ZZ9KRequest *request),
                                   REG(a2, struct MsgPort *reply_port))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCallAsyncMsg(&base->core, async, request, reply_port);
  zz9k_lib_leave(base);
  if (status == ZZ9K_STATUS_QUEUED) {
    (void)zz9k_lib_dispatcher_ensure(base);
  }
  return status;
}

static int zz9k_lib_call_async_batch_msg(REG(a6, struct ZZ9KBase *base),
                                         REG(a0, ZZ9KAsyncRequest *asyncs),
                                         REG(a1, const ZZ9KRequest *requests),
                                         REG(d0, uint32_t count),
                                         REG(a2, struct MsgPort *reply_port),
                                         REG(a3, uint32_t *queued))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCallAsyncBatchMsg(&base->core, asyncs, requests, count,
                                 reply_port, queued);
  zz9k_lib_leave(base);
  if (status == ZZ9K_STATUS_QUEUED) {
    (void)zz9k_lib_dispatcher_ensure(base);
  }
  return status;
}

static int zz9k_lib_cancel_async(REG(a6, struct ZZ9KBase *base),
                                 REG(a0, ZZ9KAsyncRequest *async))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCancelAsync(&base->core, async);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_wait_async(REG(a6, struct ZZ9KBase *base),
                               REG(a0, ZZ9KAsyncRequest *async),
                               REG(d0, uint32_t timeout_polls),
                               REG(a1, uint32_t *polls_run))
{
  int irq_wait;
  int status;

  if (polls_run) {
    *polls_run = 0;
  }

  status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }

  irq_wait = !base->dispatcher_running && !base->dispatcher_starting &&
             zz9k_lib_prepare_irq_wait_locked(base) == ZZ9K_STATUS_OK;
  if (irq_wait) {
    (void)ZZ9KSetEventWaiter(&base->core, zz9k_lib_wait_for_irq_event,
                             base);
  }

  status = ZZ9KWaitAsync(&base->core, async, timeout_polls, polls_run);

  if (irq_wait) {
    (void)ZZ9KSetEventWaiter(&base->core, 0, 0);
    zz9k_lib_finish_irq_wait_locked(base);
  }

  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_wait_async_batch(REG(a6, struct ZZ9KBase *base),
                                     REG(a0, ZZ9KAsyncRequest *asyncs),
                                     REG(d0, uint32_t count),
                                     REG(d1, uint32_t timeout_polls),
                                     REG(a1, uint32_t *completed),
                                     REG(a2, uint32_t *polls_run))
{
  int irq_wait;
  int status;

  if (completed) {
    *completed = 0;
  }
  if (polls_run) {
    *polls_run = 0;
  }

  status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }

  irq_wait = !base->dispatcher_running && !base->dispatcher_starting &&
             zz9k_lib_prepare_irq_wait_locked(base) == ZZ9K_STATUS_OK;
  if (irq_wait) {
    (void)ZZ9KSetEventWaiter(&base->core, zz9k_lib_wait_for_irq_event,
                             base);
  }

  status = ZZ9KWaitAsyncBatch(&base->core, asyncs, count, timeout_polls,
                              completed, polls_run);

  if (irq_wait) {
    (void)ZZ9KSetEventWaiter(&base->core, 0, 0);
    zz9k_lib_finish_irq_wait_locked(base);
  }

  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_decode_image(REG(a6, struct ZZ9KBase *base),
                                 REG(d0, uint32_t opcode),
                                 REG(a0, const ZZ9KImageDecodeDesc *desc),
                                 REG(a1, ZZ9KImageDecodeResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KDecodeImage(&base->core, opcode, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_decode_jpeg(REG(a6, struct ZZ9KBase *base),
                                REG(a0, const ZZ9KImageDecodeDesc *desc),
                                REG(a1, ZZ9KImageDecodeResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KDecodeJpeg(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_decode_png(REG(a6, struct ZZ9KBase *base),
                               REG(a0, const ZZ9KImageDecodeDesc *desc),
                               REG(a1, ZZ9KImageDecodeResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KDecodePng(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_decode_gif(REG(a6, struct ZZ9KBase *base),
                               REG(a0, const ZZ9KImageDecodeDesc *desc),
                               REG(a1, ZZ9KImageDecodeResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KDecodeGif(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_decode_mp3(REG(a6, struct ZZ9KBase *base),
                               REG(a0, const ZZ9KAudioDecodeDesc *desc),
                               REG(a1, ZZ9KAudioDecodeResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KDecodeMp3(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_audio_stream_begin(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KAudioStreamBeginDesc *desc),
    REG(a1, ZZ9KAudioStreamResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAudioStreamBegin(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_audio_stream_feed(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KAudioStreamFeedDesc *desc),
    REG(a1, ZZ9KAudioStreamResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAudioStreamFeed(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_audio_stream_read(REG(a6, struct ZZ9KBase *base),
                                      REG(d0, uint32_t session),
                                      REG(d1, uint32_t pcm_read),
                                      REG(d2, uint32_t flags),
                                      REG(a0, ZZ9KAudioStreamResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAudioStreamRead(&base->core, session, pcm_read, flags, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_audio_stream_close(REG(a6, struct ZZ9KBase *base),
                                       REG(d0, uint32_t session),
                                       REG(d1, uint32_t flags),
                                       REG(a0, ZZ9KAudioStreamResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAudioStreamClose(&base->core, session, flags, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_image_session_begin(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KImageSessionBeginDesc *desc),
    REG(a1, ZZ9KImageSessionResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KImageSessionBegin(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_image_session_feed(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KImageSessionFeedDesc *desc),
    REG(a1, ZZ9KImageSessionResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KImageSessionFeed(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_image_session_close(REG(a6, struct ZZ9KBase *base),
                                        REG(d0, uint32_t session),
                                        REG(d1, uint32_t flags))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KImageSessionClose(&base->core, session, flags);
  zz9k_lib_leave(base);
  return status;
}
static int zz9k_lib_image_animation_frame_next(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t flags),
    REG(a0, ZZ9KImageAnimationFrameResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KImageAnimationFrameNext(&base->core, session, flags, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_image_animation_frame_present(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t frame_token),
    REG(d2, uint32_t flags),
    REG(a0, ZZ9KImageAnimationFrameResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KImageAnimationFramePresent(
      &base->core, session, frame_token, flags, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_image_animation_frame_retire(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t frame_token),
    REG(d2, uint32_t flags),
    REG(a0, ZZ9KImageAnimationFrameResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KImageAnimationFrameRetire(
      &base->core, session, frame_token, flags, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_image_animation_restart(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t flags),
    REG(a0, ZZ9KImageAnimationFrameResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KImageAnimationRestart(&base->core, session, flags, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_audio_stream_begin_ex(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KAudioStreamBeginExDesc *desc),
    REG(a1, ZZ9KAudioStreamResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAudioStreamBeginEx(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_voice_open(REG(a6, struct ZZ9KBase *base),
                               REG(a0, const ZZ9KVoiceOpenDesc *desc),
                               REG(a1, ZZ9KVoiceSession *session))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KVoiceOpen(&base->core, desc, session);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_voice_close(REG(a6, struct ZZ9KBase *base),
                                REG(a0, ZZ9KVoiceSession *session))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KVoiceClose(&base->core, session);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_voice_reset(REG(a6, struct ZZ9KBase *base),
                                REG(a0, ZZ9KVoiceSession *session))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KVoiceReset(&base->core, session);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_voice_upload(REG(a6, struct ZZ9KBase *base),
                                 REG(a0, ZZ9KVoiceSession *session),
                                 REG(a1, const ZZ9KVoiceUploadDesc *desc))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KVoiceUpload(&base->core, session, desc);
  zz9k_lib_leave(base);
  return status;
}

/* Write and GetStatus touch only the session's shared buffers and never the
 * mailbox, so they skip the resident transport lock: a task blocked in a
 * synchronous call must not stall a player that is feeding the ring. */
static uint32_t zz9k_lib_voice_write(REG(a6, struct ZZ9KBase *base),
                                     REG(a0, ZZ9KVoiceSession *session),
                                     REG(a1, const ZZ9KVoiceRecord *records),
                                     REG(d0, uint32_t count))
{
  return ZZ9KVoiceWrite(&base->core, session, records, count);
}

static int zz9k_lib_voice_get_status(REG(a6, struct ZZ9KBase *base),
                                     REG(a0, ZZ9KVoiceSession *session),
                                     REG(a1, ZZ9KVoiceStatus *status))
{
  return ZZ9KVoiceGetStatus(&base->core, session, status);
}


static int zz9k_lib_crypto_hash(REG(a6, struct ZZ9KBase *base),
                                REG(a0, const ZZ9KCryptoHashDesc *desc),
                                REG(a1, ZZ9KCryptoResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCryptoHash(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_crypto_hash_batch(REG(a6, struct ZZ9KBase *base),
                                      REG(a0, const ZZ9KCryptoHashDesc *descs),
                                      REG(a1, ZZ9KCryptoResult *results),
                                      REG(d0, uint32_t count),
                                      REG(d1, uint32_t max_in_flight),
                                      REG(d2, uint32_t timeout_ticks))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCryptoHashBatch(&base->core, descs, results, count,
                               max_in_flight, timeout_ticks);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_crypto_stream(REG(a6, struct ZZ9KBase *base),
                                  REG(a0, const ZZ9KCryptoStreamDesc *desc),
                                  REG(a1, ZZ9KCryptoResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCryptoStream(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_crypto_stream_batch(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KCryptoStreamDesc *descs),
    REG(a1, ZZ9KCryptoResult *results),
    REG(d0, uint32_t count),
    REG(d1, uint32_t max_in_flight),
    REG(d2, uint32_t timeout_ticks))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCryptoStreamBatch(&base->core, descs, results, count,
                                 max_in_flight, timeout_ticks);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_crypto_aead(REG(a6, struct ZZ9KBase *base),
                                REG(a0, const ZZ9KCryptoAeadDesc *desc),
                                REG(a1, ZZ9KCryptoResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCryptoAead(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_crypto_aead_batch(
    REG(a6, struct ZZ9KBase *base),
    REG(a0, const ZZ9KCryptoAeadDesc *descs),
    REG(a1, ZZ9KCryptoResult *results),
    REG(d0, uint32_t count),
    REG(d1, uint32_t max_in_flight),
    REG(d2, uint32_t timeout_ticks))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCryptoAeadBatch(&base->core, descs, results, count,
                               max_in_flight, timeout_ticks);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_crypto_kx(REG(a6, struct ZZ9KBase *base),
                              REG(a0, const ZZ9KCryptoKxDesc *desc),
                              REG(a1, ZZ9KCryptoResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCryptoKeyExchange(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_crypto_modpow(REG(a6, struct ZZ9KBase *base),
                                  REG(a0, const ZZ9KCryptoModPowDesc *desc),
                                  REG(a1, ZZ9KCryptoResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCryptoModPow(&base->core, desc, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_crypto_verify(REG(a6, struct ZZ9KBase *base),
                                  REG(a0, const ZZ9KCryptoVerifyDesc *desc),
                                  REG(a1, int *valid))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KCryptoVerify(&base->core, desc, valid);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_audio_stream_play(REG(a6, struct ZZ9KBase *base),
                                      REG(d0, uint32_t session),
                                      REG(d1, uint32_t flags),
                                      REG(a0, ZZ9KAudioStreamResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAudioStreamPlay(&base->core, session, flags, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_audio_stream_stop(REG(a6, struct ZZ9KBase *base),
                                      REG(d0, uint32_t session),
                                      REG(d1, uint32_t flags),
                                      REG(a0, ZZ9KAudioStreamResult *result))
{
  int status = zz9k_lib_enter(base);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAudioStreamStop(&base->core, session, flags, result);
  zz9k_lib_leave(base);
  return status;
}

static int zz9k_lib_audio_stream_set_gain(
    REG(a6, struct ZZ9KBase *base),
    REG(d0, uint32_t session),
    REG(d1, uint32_t gain),
    REG(d2, uint32_t flags),
    REG(a0, ZZ9KAudioStreamResult *result))
{
  int status = zz9k_lib_enter(base);

  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KAudioStreamSetGain(&base->core, session, gain, flags, result);
  zz9k_lib_leave(base);
  return status;
}
static int zz9k_lib_query_palette(REG(a6, struct ZZ9KBase *base),
                                  REG(a0, const ZZ9KPaletteQueryDesc *desc))
{
  int status = zz9k_lib_enter(base);

  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  status = ZZ9KQueryPalette(&base->core, desc);
  zz9k_lib_leave(base);
  return status;
}

/* Releases the client id of an opener whose task is gone, as the final
 * CloseLibrary would, but without lowering the library's open count: that
 * count was raised by the dead task and no CloseLibrary will lower it, and
 * lowering it here could reach zero while this task still runs. Returns 1
 * once the record is gone, 0 while the firmware still answers BUSY. */
static int zz9k_lib_opener_reap_locked(struct ZZ9KBase *base,
                                        struct ZZ9KOpener *opener)
{
  struct ZZ9KOpener **link;

  if (base->core.ctx) {
    ZZ9KRequest request;
    ZZ9KMailboxEntry reply;
    int status;

    memset(&request, 0, sizeof(request));
    request.entry.opcode = ZZ9K_OP_CLIENT_RELEASE;
    request.entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
    (void)ZZ9KSetClientId(&base->core, opener->lease.client_id);
    status = ZZ9KCall(&base->core, &request, &reply,
                      ZZ9K_DEFAULT_TIMEOUT_TICKS);
    (void)ZZ9KSetClientId(&base->core, 0U);
    /* The firmware still has worker activity for this client; the service
     * task offers the release again, and the last close retries it. */
    if (status == ZZ9K_STATUS_BUSY) return 0;
  }
  for (link = &base->openers; *link; link = &(*link)->next) {
    if (*link == opener) {
      *link = opener->next;
      FreeVec(opener);
      return 1;
    }
  }
  return 1;
}
