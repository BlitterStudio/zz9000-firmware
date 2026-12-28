/*
 * zz9k.library facade behavior checks.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k/library.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define TEST_SYNC_COOKIE_MASK 0x5aa55aa5UL

struct TestMailbox {
  ZZ9KMailboxDescriptor descriptor;
  ZZ9KMailboxWireEntry request_ring[4];
  ZZ9KMailboxWireEntry completion_ring[4];
};

#define DRAIN_TEST_RING_ENTRIES 512U
#define DRAIN_TEST_INITIAL_FOREIGN 300U
#define DRAIN_TEST_LATE_FOREIGN 3U
#define DRAIN_TEST_FOREIGN_TOTAL \
  (DRAIN_TEST_INITIAL_FOREIGN + DRAIN_TEST_LATE_FOREIGN)

struct DrainTestMailbox {
  ZZ9KMailboxDescriptor descriptor;
  ZZ9KMailboxWireEntry request_ring[DRAIN_TEST_RING_ENTRIES];
  ZZ9KMailboxWireEntry completion_ring[DRAIN_TEST_RING_ENTRIES];
};

struct CallbackState {
  int called;
  int status;
  uint32_t request_id;
};

struct EventWaitState {
  struct TestMailbox *mailbox;
  uint32_t request_id;
  uint32_t wait_calls;
  uint32_t complete_after_calls;
  uint32_t fail_after_calls;
  uint16_t opcode;
};

struct DrainEventState {
  struct DrainTestMailbox *mailbox;
  const ZZ9KAsyncRequest *asyncs;
  uint32_t request_id;
  uint32_t wait_calls;
  int waited_with_completion_queued;
};


struct BusyPollState {
  struct TestMailbox *mailbox;
  uint32_t now;
  uint32_t clock_calls;
  uint32_t wait_calls;
  int complete_during_poll;
  uint32_t complete_on_clock_call;
};

static void prepare_completion_at(struct TestMailbox *mailbox,
                                  uint32_t index, uint32_t request_id,
                                  uint16_t opcode, uint16_t status,
                                  uint16_t payload_len);
struct DeadlineDrainState {
  struct TestMailbox *mailbox;
  ZZ9KAsyncRequest *asyncs;
  uint32_t count;
  uint32_t now;
  uint32_t clock_calls;
  uint32_t wait_calls;
};

static struct DeadlineDrainState *deadline_drain_state;

static uint32_t deadline_drain_clock(void)
{
  struct DeadlineDrainState *state = deadline_drain_state;
  uint32_t i;

  state->clock_calls++;
  if (state->clock_calls == 4U) {
    for (i = 0; i < state->count; i++) {
      prepare_completion_at(state->mailbox, i, state->asyncs[i].request_id,
                            ZZ9K_OP_PING, ZZ9K_STATUS_OK, 0U);
    }
  }
  state->now += 100U;
  return state->now - 100U;
}

static int count_deadline_wait(ZZ9KLibrary *library, void *user_data)
{
  struct DeadlineDrainState *state = (struct DeadlineDrainState *)user_data;

  (void)library;
  state->wait_calls++;
  return ZZ9K_STATUS_OK;
}

void zz9k_set_busy_poll_clock_for_test(uint32_t (*clock_fn)(void));
void zz9k_set_busy_poll_available_for_test(int available);

static void prepare_completion(struct TestMailbox *mailbox,
                               uint32_t request_id, uint16_t opcode,
                               uint16_t status, uint16_t payload_len);
static struct BusyPollState *busy_poll_state;

static uint32_t busy_poll_clock(void)
{
  struct BusyPollState *state = busy_poll_state;

  state->clock_calls++;
  if ((state->complete_during_poll && state->clock_calls == 2U) ||
      (state->complete_on_clock_call != 0U &&
       state->clock_calls == state->complete_on_clock_call)) {
    prepare_completion(state->mailbox, 1U, ZZ9K_OP_PING, ZZ9K_STATUS_OK, 0U);
  }
  state->now += 100U;
  return state->now - 100U;
}

static int count_event_wait(ZZ9KLibrary *library, void *user_data)
{
  struct BusyPollState *state = (struct BusyPollState *)user_data;

  (void)library;
  state->wait_calls++;
  return ZZ9K_STATUS_OK;
}
static void init_mailbox(struct TestMailbox *mailbox)
{
  memset(mailbox, 0, sizeof(*mailbox));
  zz9k_put_be32(mailbox->descriptor.magic, ZZ9K_ABI_MAGIC);
  zz9k_put_be16(mailbox->descriptor.abi_major, ZZ9K_ABI_VERSION_MAJOR);
  zz9k_put_be16(mailbox->descriptor.abi_minor, ZZ9K_ABI_VERSION_MINOR);
  zz9k_put_be32(mailbox->descriptor.descriptor_size,
                (uint32_t)sizeof(mailbox->descriptor));
  zz9k_put_be32(mailbox->descriptor.request_ring_offset,
                (uint32_t)offsetof(struct TestMailbox, request_ring));
  zz9k_put_be32(mailbox->descriptor.request_ring_entries, 4);
  zz9k_put_be32(mailbox->descriptor.completion_ring_offset,
                (uint32_t)offsetof(struct TestMailbox, completion_ring));
  zz9k_put_be32(mailbox->descriptor.completion_ring_entries, 4);
  zz9k_put_be32(mailbox->descriptor.capability_bits,
                ZZ9K_CAP_MAILBOX | ZZ9K_CAP_IRQ_COMPLETION);
}

static void init_drain_mailbox(struct DrainTestMailbox *mailbox)
{
  memset(mailbox, 0, sizeof(*mailbox));
  zz9k_put_be32(mailbox->descriptor.magic, ZZ9K_ABI_MAGIC);
  zz9k_put_be16(mailbox->descriptor.abi_major, ZZ9K_ABI_VERSION_MAJOR);
  zz9k_put_be16(mailbox->descriptor.abi_minor, ZZ9K_ABI_VERSION_MINOR);
  zz9k_put_be32(mailbox->descriptor.descriptor_size,
                (uint32_t)sizeof(mailbox->descriptor));
  zz9k_put_be32(mailbox->descriptor.request_ring_offset,
                (uint32_t)offsetof(struct DrainTestMailbox, request_ring));
  zz9k_put_be32(mailbox->descriptor.request_ring_entries,
                DRAIN_TEST_RING_ENTRIES);
  zz9k_put_be32(mailbox->descriptor.completion_ring_offset,
                (uint32_t)offsetof(struct DrainTestMailbox, completion_ring));
  zz9k_put_be32(mailbox->descriptor.completion_ring_entries,
                DRAIN_TEST_RING_ENTRIES);
  zz9k_put_be32(mailbox->descriptor.capability_bits,
                ZZ9K_CAP_MAILBOX | ZZ9K_CAP_IRQ_COMPLETION);
}

static void prepare_drain_completion_at(struct DrainTestMailbox *mailbox,
                                        uint32_t index, uint32_t request_id)
{
  index %= DRAIN_TEST_RING_ENTRIES;
  zz9k_put_be32(mailbox->completion_ring[index].request_id, request_id);
  zz9k_put_be16(mailbox->completion_ring[index].opcode, ZZ9K_OP_PING);
  zz9k_put_be16(mailbox->completion_ring[index].status, ZZ9K_STATUS_OK);
  zz9k_put_be16(mailbox->completion_ring[index].payload_len, 0);
  zz9k_put_be32(mailbox->completion_ring[index].user_cookie,
                request_id ^ TEST_SYNC_COOKIE_MASK);
  zz9k_put_be32(mailbox->descriptor.completion_tail,
                (index + 1U) % DRAIN_TEST_RING_ENTRIES);
}

static void prepare_completion(struct TestMailbox *mailbox, uint32_t request_id,
                               uint16_t opcode, uint16_t status,
                               uint16_t payload_len)
{
  zz9k_put_be32(mailbox->completion_ring[0].request_id, request_id);
  zz9k_put_be16(mailbox->completion_ring[0].opcode, opcode);
  zz9k_put_be16(mailbox->completion_ring[0].status, status);
  zz9k_put_be16(mailbox->completion_ring[0].payload_len, payload_len);
  zz9k_put_be32(mailbox->completion_ring[0].user_cookie,
                request_id ^ TEST_SYNC_COOKIE_MASK);
  zz9k_put_be32(mailbox->descriptor.completion_tail, 1);
}

static void prepare_completion_at(struct TestMailbox *mailbox,
                                  uint32_t index, uint32_t request_id,
                                  uint16_t opcode, uint16_t status,
                                  uint16_t payload_len)
{
  zz9k_put_be32(mailbox->completion_ring[index].request_id, request_id);
  zz9k_put_be16(mailbox->completion_ring[index].opcode, opcode);
  zz9k_put_be16(mailbox->completion_ring[index].status, status);
  zz9k_put_be16(mailbox->completion_ring[index].payload_len, payload_len);
  zz9k_put_be32(mailbox->completion_ring[index].user_cookie,
                request_id ^ TEST_SYNC_COOKIE_MASK);
  zz9k_put_be32(mailbox->descriptor.completion_tail, index + 1U);
}

static void async_callback(ZZ9KAsyncRequest *async, void *user_data)
{
  struct CallbackState *state = (struct CallbackState *)user_data;

  state->called++;
  state->status = async->status;
  state->request_id = async->request_id;
}

static int prepare_completion_on_event(ZZ9KLibrary *library,
                                       void *user_data)
{
  struct EventWaitState *state;
  state = (struct EventWaitState *)user_data;
  (void)library;
  state->wait_calls++;
  if (state->fail_after_calls &&
      state->wait_calls >= state->fail_after_calls) {
    return ZZ9K_STATUS_TIMEOUT;
  }
  if (state->complete_after_calls != 0U &&
      state->wait_calls < state->complete_after_calls) {
    return ZZ9K_STATUS_OK;
  }

  prepare_completion(state->mailbox, state->request_id,
                     state->opcode ? state->opcode : ZZ9K_OP_PING,
                     ZZ9K_STATUS_OK, 4);
  memcpy((void *)state->mailbox->completion_ring[0].payload, "wake", 4);
  return ZZ9K_STATUS_OK;
}

static int prepare_drain_completions_on_event(ZZ9KLibrary *library,
                                              void *user_data)
{
  struct DrainEventState *state = (struct DrainEventState *)user_data;
  uint32_t head;
  uint32_t tail;
  uint32_t i;

  (void)library;
  head = zz9k_get_be32(state->mailbox->descriptor.completion_head);
  tail = zz9k_get_be32(state->mailbox->descriptor.completion_tail);
  state->wait_calls++;
  if (head != tail) {
    state->waited_with_completion_queued = 1;
  }
  if (state->wait_calls != 1U) {
    return ZZ9K_STATUS_OK;
  }

  for (i = 0; i < DRAIN_TEST_LATE_FOREIGN; i++) {
    prepare_drain_completion_at(
        state->mailbox, tail + i,
        state->asyncs[DRAIN_TEST_INITIAL_FOREIGN + i].request_id);
  }
  prepare_drain_completion_at(state->mailbox, tail + DRAIN_TEST_LATE_FOREIGN,
                              state->request_id);
  return ZZ9K_STATUS_OK;
}

static uint32_t count_pending(const ZZ9KLibrary *library)
{
  const ZZ9KAsyncRequest *async;
  uint32_t count;

  count = 0;
  async = library->pending_head;
  while (async) {
    count++;
    async = async->next;
  }

  return count;
}

static int attach_library(ZZ9KLibrary *library, struct TestMailbox *mailbox)
{
  ZZ9KContext *ctx;
  ZZ9KBoard board;

  memset(&board, 0, sizeof(board));
  if (zz9k_attach_mailbox(&ctx, &board, &mailbox->descriptor, 0, 0) !=
      ZZ9K_STATUS_OK) {
    return 1;
  }

  if (ZZ9KAttachContext(library, ctx, 1) != ZZ9K_STATUS_OK) {
    zz9k_close(ctx);
    return 2;
  }

  return 0;
}

static int attach_drain_library(ZZ9KLibrary *library,
                                struct DrainTestMailbox *mailbox)
{
  ZZ9KContext *ctx;
  ZZ9KBoard board;

  memset(&board, 0, sizeof(board));
  if (zz9k_attach_mailbox(&ctx, &board, &mailbox->descriptor, 0, 0) !=
      ZZ9K_STATUS_OK) {
    return 1;
  }

  if (ZZ9KAttachContext(library, ctx, 1) != ZZ9K_STATUS_OK) {
    zz9k_close(ctx);
    return 2;
  }

  return 0;
}

static int test_async_batch_queues_until_request_ring_fills(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest asyncs[4];
  ZZ9KRequest requests[4];
  uint32_t queued = 99;
  uint32_t i;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(asyncs, 0, sizeof(asyncs));
  memset(requests, 0, sizeof(requests));
  for (i = 0; i < 4U; i++) {
    requests[i].entry.opcode = ZZ9K_OP_PING;
    requests[i].entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
    requests[i].entry.payload_len = 1;
    requests[i].entry.payload.inline_data[0] = (uint8_t)('a' + i);
  }

  status = ZZ9KCallAsyncBatch(&library, asyncs, requests, 4, 0, 0,
                              &queued);
  if (status != ZZ9K_STATUS_QUEUED) return 2;
  if (queued != 3U) return 3;
  if (count_pending(&library) != 3U) return 4;
  if (zz9k_get_be32(mailbox.descriptor.request_tail) != 3U) return 5;
  if (!asyncs[0].queued || !asyncs[1].queued || !asyncs[2].queued) {
    return 6;
  }
  if (asyncs[3].queued || asyncs[3].request_id != 0) return 7;
  if (mailbox.request_ring[2].payload[0] != 'c') return 8;

  queued = 99;
  status = ZZ9KCallAsyncBatch(&library, &asyncs[3], &requests[3], 1,
                              0, 0, &queued);
  if (status != ZZ9K_STATUS_BUSY) return 9;
  if (queued != 0U) return 10;

  ZZ9KClose(&library);
  return 0;
}

static int test_query_caps_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KCaps caps;

  init_mailbox(&mailbox);
  prepare_completion(&mailbox, 1, ZZ9K_OP_QUERY_CAPS, ZZ9K_STATUS_OK, 36);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], ZZ9K_ABI_MAGIC);
  zz9k_put_be16(&mailbox.completion_ring[0].payload[4], ZZ9K_ABI_VERSION_MAJOR);
  zz9k_put_be16(&mailbox.completion_ring[0].payload[6], ZZ9K_ABI_VERSION_MINOR);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[8],
                ZZ9K_CAP_MAILBOX | ZZ9K_CAP_SHARED_ALLOC);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[12], 48);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[16], 32);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[20], 17);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[28], 64);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[32], 64);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&caps, 0, sizeof(caps));
  if (ZZ9KQueryCaps(&library, &caps) != ZZ9K_STATUS_OK) return 2;
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_QUERY_CAPS) {
    return 3;
  }
  if (caps.max_shared_buffers != 32) return 4;
  if (caps.max_surfaces != 17) return 5;

  ZZ9KClose(&library);
  return 0;
}

static int test_query_service_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KServiceInfo service;

  init_mailbox(&mailbox);
  prepare_completion(&mailbox, 1, ZZ9K_OP_QUERY_SERVICE,
                     ZZ9K_STATUS_OK, 48);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0],
                ZZ9K_SERVICE_MEMORY);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4], 0x00020000UL);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[8],
                ZZ9K_CAP_SHARED_ALLOC | ZZ9K_CAP_MEMORY_OPS);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[12],
                ZZ9K_SERVICE_FLAG_FIRMWARE);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[16],
                ZZ9K_SERVICE_MEMORY);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[20], 4);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[24], 48);
  memcpy(&mailbox.completion_ring[0].payload[28], "memory", 6);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&service, 0, sizeof(service));
  if (ZZ9KQueryService(&library, ZZ9K_SERVICE_MEMORY, &service) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_QUERY_SERVICE) {
    return 3;
  }
  if (service.service_id != ZZ9K_SERVICE_MEMORY) return 4;
  if (strcmp(service.name, "memory") != 0) return 5;

  ZZ9KClose(&library);
  return 0;
}

static int test_ping_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  uint8_t request_payload[4];
  uint8_t reply_payload[8];
  uint32_t reply_len;

  init_mailbox(&mailbox);
  request_payload[0] = 'p';
  request_payload[1] = 'i';
  request_payload[2] = 'n';
  request_payload[3] = 'g';
  prepare_completion(&mailbox, 1, ZZ9K_OP_PING, ZZ9K_STATUS_OK, 4);
  memcpy((void *)mailbox.completion_ring[0].payload, request_payload, 4);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(reply_payload, 0, sizeof(reply_payload));
  reply_len = sizeof(reply_payload);
  if (ZZ9KPing(&library, request_payload, 4, reply_payload, &reply_len) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) != ZZ9K_OP_PING) {
    return 3;
  }
  if (reply_len != 4) return 4;
  if (memcmp(reply_payload, request_payload, 4) != 0) return 5;

  ZZ9KClose(&library);
  return 0;
}

static int test_decode_image_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KImageDecodeDesc desc;
  ZZ9KImageDecodeResult result;

  init_mailbox(&mailbox);
  memset(&desc, 0, sizeof(desc));
  desc.src_handle = 0x40000040UL;
  desc.src_length = 2048;
  desc.dst_surface = 0x40000041UL;
  desc.dst_width = 64;
  desc.dst_height = 64;
  desc.output_format = ZZ9K_SURFACE_FORMAT_ARGB8888;
  prepare_completion(&mailbox, 1, ZZ9K_OP_DECODE_JPEG, ZZ9K_STATUS_OK,
                     sizeof(ZZ9KImageDecodeResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], 640);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4], 480);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[8],
                ZZ9K_SURFACE_FORMAT_ARGB8888);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[16], 16384);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&result, 0, sizeof(result));
  if (ZZ9KDecodeImage(&library, ZZ9K_OP_DECODE_JPEG, &desc, &result) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_DECODE_JPEG) {
    return 3;
  }
  if (result.width != 640 || result.height != 480) return 4;
  if (result.output_format != ZZ9K_SURFACE_FORMAT_ARGB8888 ||
      result.bytes_written != 16384) {
    return 5;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_decode_codec_wrappers_use_fixed_opcodes(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KImageDecodeDesc desc;
  ZZ9KImageDecodeResult result;

  init_mailbox(&mailbox);
  memset(&desc, 0, sizeof(desc));
  desc.src_handle = 0x40000100UL;
  desc.src_length = 4096U;
  desc.dst_surface = 0x40000101UL;
  desc.dst_width = 128U;
  desc.dst_height = 64U;
  desc.output_format = ZZ9K_SURFACE_FORMAT_BGRA8888;

  prepare_completion_at(&mailbox, 0, 1, ZZ9K_OP_DECODE_JPEG,
                        ZZ9K_STATUS_OK,
                        sizeof(ZZ9KImageDecodeResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], 128U);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4], 64U);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[8],
                ZZ9K_SURFACE_FORMAT_BGRA8888);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[16], 32768U);

  prepare_completion_at(&mailbox, 1, 2, ZZ9K_OP_DECODE_PNG,
                        ZZ9K_STATUS_OK,
                        sizeof(ZZ9KImageDecodeResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[1].payload[0], 128U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[4], 64U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[8],
                ZZ9K_SURFACE_FORMAT_BGRA8888);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[16], 32768U);

  prepare_completion_at(&mailbox, 2, 3, ZZ9K_OP_DECODE_GIF,
                        ZZ9K_STATUS_OK,
                        sizeof(ZZ9KImageDecodeResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[2].payload[0], 128U);
  zz9k_put_be32(&mailbox.completion_ring[2].payload[4], 64U);
  zz9k_put_be32(&mailbox.completion_ring[2].payload[8],
                ZZ9K_SURFACE_FORMAT_BGRA8888);
  zz9k_put_be32(&mailbox.completion_ring[2].payload[16], 32768U);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&result, 0, sizeof(result));
  if (ZZ9KDecodeJpeg(&library, &desc, &result) != ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_DECODE_JPEG) {
    return 3;
  }
  if (result.bytes_written != 32768U) return 4;

  memset(&result, 0, sizeof(result));
  if (ZZ9KDecodePng(&library, &desc, &result) != ZZ9K_STATUS_OK) {
    return 5;
  }
  if (zz9k_get_be16(mailbox.request_ring[1].opcode) !=
      ZZ9K_OP_DECODE_PNG) {
    return 6;
  }

  memset(&result, 0, sizeof(result));
  if (ZZ9KDecodeGif(&library, &desc, &result) != ZZ9K_STATUS_OK) {
    return 7;
  }
  if (zz9k_get_be16(mailbox.request_ring[2].opcode) !=
      ZZ9K_OP_DECODE_GIF) {
    return 8;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_image_session_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KImageSessionBeginDesc begin;
  ZZ9KImageSessionFeedDesc feed;
  ZZ9KImageSessionResult result;

  init_mailbox(&mailbox);
  prepare_completion_at(&mailbox, 0, 1, ZZ9K_OP_IMAGE_SESSION_BEGIN,
                        ZZ9K_STATUS_OK,
                        sizeof(ZZ9KImageSessionResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], 7U);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4],
                ZZ9K_IMAGE_SESSION_STATE_NEED_INPUT);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[16],
                ZZ9K_SURFACE_FORMAT_BGRA8888);

  prepare_completion_at(&mailbox, 1, 2, ZZ9K_OP_IMAGE_SESSION_FEED,
                        ZZ9K_STATUS_OK,
                        sizeof(ZZ9KImageSessionResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[1].payload[0], 7U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[4],
                ZZ9K_IMAGE_SESSION_STATE_COMPLETE);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[8], 320U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[12], 200U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[16],
                ZZ9K_SURFACE_FORMAT_BGRA8888);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[36], 2048U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[40], 256000U);

  prepare_completion_at(&mailbox, 2, 3, ZZ9K_OP_IMAGE_SESSION_CLOSE,
                        ZZ9K_STATUS_OK, 0);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&begin, 0, sizeof(begin));
  begin.codec = ZZ9K_IMAGE_CODEC_JPEG;
  begin.output_mode = ZZ9K_IMAGE_OUTPUT_FRAMEBUFFER;
  begin.dst_surface = ZZ9K_SURFACE_HANDLE_FRAMEBUFFER;
  begin.dst_width = 320U;
  begin.dst_height = 200U;
  begin.output_format = ZZ9K_SURFACE_FORMAT_BGRA8888;
  memset(&result, 0, sizeof(result));
  if (ZZ9KImageSessionBegin(&library, &begin, &result) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_IMAGE_SESSION_BEGIN) {
    return 3;
  }
  if (result.session != 7U ||
      result.state != ZZ9K_IMAGE_SESSION_STATE_NEED_INPUT) {
    return 4;
  }

  memset(&feed, 0, sizeof(feed));
  feed.session = 7U;
  feed.src_handle = 0x40000002UL;
  feed.src_length = 2048U;
  feed.flags = ZZ9K_IMAGE_SESSION_FEED_EOF;
  memset(&result, 0, sizeof(result));
  if (ZZ9KImageSessionFeed(&library, &feed, &result) != ZZ9K_STATUS_OK) {
    return 5;
  }
  if (zz9k_get_be16(mailbox.request_ring[1].opcode) !=
      ZZ9K_OP_IMAGE_SESSION_FEED) {
    return 6;
  }
  if (result.state != ZZ9K_IMAGE_SESSION_STATE_COMPLETE ||
      result.bytes_consumed != 2048U ||
      result.bytes_written != 256000U) {
    return 7;
  }

  if (ZZ9KImageSessionClose(&library, 7U, 0U) != ZZ9K_STATUS_OK) {
    return 8;
  }
  if (zz9k_get_be16(mailbox.request_ring[2].opcode) !=
      ZZ9K_OP_IMAGE_SESSION_CLOSE) {
    return 9;
  }

  ZZ9KClose(&library);
  return 0;
}
static int test_image_animation_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KImageAnimationFrameResult result;

  init_mailbox(&mailbox);
  prepare_completion_at(&mailbox, 0, 1, ZZ9K_OP_IMAGE_ANIMATION_FRAME_NEXT,
                        ZZ9K_STATUS_OK,
                        sizeof(ZZ9KImageAnimationFrameResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], 7U);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4],
                ZZ9K_IMAGE_SESSION_STATE_ANIMATION_READY);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[32], 42U);

  prepare_completion_at(&mailbox, 1, 2, ZZ9K_OP_IMAGE_ANIMATION_FRAME_PRESENT,
                        ZZ9K_STATUS_OK,
                        sizeof(ZZ9KImageAnimationFrameResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[1].payload[0], 7U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[4],
                ZZ9K_IMAGE_SESSION_STATE_ANIMATION_READY);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[32], 42U);

  prepare_completion_at(&mailbox, 2, 3, ZZ9K_OP_IMAGE_ANIMATION_FRAME_RETIRE,
                        ZZ9K_STATUS_OK,
                        sizeof(ZZ9KImageAnimationFrameResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[2].payload[0], 7U);
  zz9k_put_be32(&mailbox.completion_ring[2].payload[4],
                ZZ9K_IMAGE_SESSION_STATE_ANIMATION_READY);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&result, 0, sizeof(result));
  if (ZZ9KImageAnimationFrameNext(&library, 7U, 0U, &result) != ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) != ZZ9K_OP_IMAGE_ANIMATION_FRAME_NEXT) {
    return 3;
  }
  if (result.frame_token != 42U) return 4;

  if (ZZ9KImageAnimationFramePresent(&library, 7U, 42U, 0U, &result) != ZZ9K_STATUS_OK) {
    return 5;
  }
  if (zz9k_get_be16(mailbox.request_ring[1].opcode) != ZZ9K_OP_IMAGE_ANIMATION_FRAME_PRESENT) {
    return 6;
  }

  if (ZZ9KImageAnimationFrameRetire(&library, 7U, 42U, 0U, &result) != ZZ9K_STATUS_OK) {
    return 7;
  }
  if (zz9k_get_be16(mailbox.request_ring[2].opcode) != ZZ9K_OP_IMAGE_ANIMATION_FRAME_RETIRE) {
    return 8;
  }

  ZZ9KClose(&library);
  return 0;
}


static int test_surface_ops_use_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KSurfaceFillDesc fill;
  ZZ9KSurfaceCopyDesc copy;

  init_mailbox(&mailbox);
  memset(&fill, 0, sizeof(fill));
  fill.surface = ZZ9K_SURFACE_HANDLE_FRAMEBUFFER;
  fill.x = 1U;
  fill.y = 2U;
  fill.width = 3U;
  fill.height = 4U;
  fill.color = 0xff445566UL;
  prepare_completion(&mailbox, 1, ZZ9K_OP_FILL_SURFACE,
                     ZZ9K_STATUS_OK, 0);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  if (ZZ9KFillSurface(&library, &fill) != ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_FILL_SURFACE) {
    return 3;
  }
  if (zz9k_get_be32(&mailbox.request_ring[0].payload[20]) !=
      0xff445566UL) {
    return 4;
  }

  memset(&copy, 0, sizeof(copy));
  copy.src_surface = 0x40000001UL;
  copy.dst_surface = ZZ9K_SURFACE_HANDLE_FRAMEBUFFER;
  copy.width = 8U;
  copy.height = 9U;
  prepare_completion_at(&mailbox, 1, 2, ZZ9K_OP_COPY_SURFACE,
                        ZZ9K_STATUS_OK, 0);

  if (ZZ9KCopySurface(&library, &copy) != ZZ9K_STATUS_OK) {
    return 5;
  }
  if (zz9k_get_be16(mailbox.request_ring[1].opcode) !=
      ZZ9K_OP_COPY_SURFACE) {
    return 6;
  }
  if (zz9k_get_be32(&mailbox.request_ring[1].payload[24]) != 8U) {
    return 7;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_crypto_hash_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KCryptoHashDesc desc;
  ZZ9KCryptoResult result;

  init_mailbox(&mailbox);
  memset(&desc, 0, sizeof(desc));
  desc.algorithm = ZZ9K_CRYPTO_HASH_SHA512;
  desc.src_handle = 0x40000050UL;
  desc.src_length = 512;
  desc.dst_handle = 0x40000051UL;
  prepare_completion(&mailbox, 1, ZZ9K_OP_CRYPTO_HASH, ZZ9K_STATUS_OK,
                     sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], 64);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4],
                ZZ9K_CRYPTO_HASH_SHA512);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&result, 0, sizeof(result));
  if (ZZ9KCryptoHash(&library, &desc, &result) != ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_CRYPTO_HASH) {
    return 3;
  }
  if (result.bytes_written != 64 ||
      result.algorithm != ZZ9K_CRYPTO_HASH_SHA512) {
    return 4;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_crypto_hash_batch_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KCryptoHashDesc descs[2];
  ZZ9KCryptoResult results[2];
  ZZ9KAsyncRequest async;
  ZZ9KRequest async_request;
  struct CallbackState callback_state;

  init_mailbox(&mailbox);
  memset(descs, 0, sizeof(descs));
  descs[0].algorithm = ZZ9K_CRYPTO_HASH_SHA256;
  descs[0].flags = ZZ9K_CRYPTO_HASH_FLAG_HMAC;
  descs[0].src_handle = 0x40000060UL;
  descs[0].src_length = 0x4000UL;
  descs[0].key_handle = 0x40000061UL;
  descs[0].key_length = 64U;
  descs[0].dst_handle = 0x40000062UL;
  descs[1] = descs[0];
  descs[1].src_offset = 0x4000UL;
  descs[1].dst_offset = 32U;


  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&async_request, 0, sizeof(async_request));
  async_request.entry.opcode = ZZ9K_OP_PING;
  memset(&async, 0, sizeof(async));
  memset(&callback_state, 0, sizeof(callback_state));
  if (ZZ9KCallAsync(&library, &async, &async_request, async_callback,
                    &callback_state) != ZZ9K_STATUS_QUEUED) {
    return 2;
  }
  prepare_completion_at(&mailbox, 0U, async.request_id, ZZ9K_OP_PING,
                        ZZ9K_STATUS_OK, 0U);
  prepare_completion_at(&mailbox, 1U, 3U, ZZ9K_OP_CRYPTO_HASH,
                        ZZ9K_STATUS_OK, sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(mailbox.completion_ring[1].user_cookie, 1U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[0], 32U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[4],
                ZZ9K_CRYPTO_HASH_SHA256);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[8],
                ZZ9K_CRYPTO_HASH_FLAG_HMAC);
  prepare_completion_at(&mailbox, 2U, 2U, ZZ9K_OP_CRYPTO_HASH,
                        ZZ9K_STATUS_OK, sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(mailbox.completion_ring[2].user_cookie, 0U);
  zz9k_put_be32(&mailbox.completion_ring[2].payload[0], 32U);
  zz9k_put_be32(&mailbox.completion_ring[2].payload[4],
                ZZ9K_CRYPTO_HASH_SHA256);
  zz9k_put_be32(&mailbox.completion_ring[2].payload[8],
                ZZ9K_CRYPTO_HASH_FLAG_HMAC);

  memset(results, 0, sizeof(results));
  if (ZZ9KCryptoHashBatch(&library, descs, results, 2U, 2U,
                          ZZ9K_DEFAULT_TIMEOUT_TICKS) != ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[1].opcode) !=
      ZZ9K_OP_CRYPTO_HASH) {
    return 3;
  }
  if (zz9k_get_be32(mailbox.request_ring[2].user_cookie) != 1U) {
    return 4;
  }
  if (results[0].bytes_written != 32U ||
      results[1].bytes_written != 32U) {
    return 5;
  }
  if (!async.completed || async.status != ZZ9K_STATUS_OK ||
      callback_state.called != 1) {
    return 6;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_crypto_stream_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KCryptoStreamDesc desc;
  ZZ9KCryptoResult result;

  init_mailbox(&mailbox);
  memset(&desc, 0, sizeof(desc));
  desc.algorithm = ZZ9K_CRYPTO_STREAM_CHACHA20;
  desc.src_handle = 0x40000080UL;
  desc.src_length = 1024U;
  desc.dst_handle = 0x40000081UL;
  desc.key_handle = 0x40000082UL;
  desc.nonce_handle = 0x40000083UL;
  prepare_completion(&mailbox, 1, ZZ9K_OP_CRYPTO_STREAM, ZZ9K_STATUS_OK,
                     sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], desc.src_length);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4],
                ZZ9K_CRYPTO_STREAM_CHACHA20);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&result, 0, sizeof(result));
  if (ZZ9KCryptoStream(&library, &desc, &result) != ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_CRYPTO_STREAM) {
    return 3;
  }
  if (result.bytes_written != desc.src_length ||
      result.algorithm != ZZ9K_CRYPTO_STREAM_CHACHA20) {
    return 4;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_crypto_stream_batch_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KCryptoStreamDesc descs[2];
  ZZ9KCryptoResult results[2];

  init_mailbox(&mailbox);
  memset(descs, 0, sizeof(descs));
  descs[0].algorithm = ZZ9K_CRYPTO_STREAM_CHACHA20;
  descs[0].src_handle = 0x40000090UL;
  descs[0].src_length = 0x4000UL;
  descs[0].dst_handle = 0x40000091UL;
  descs[0].key_handle = 0x40000092UL;
  descs[0].nonce_handle = 0x40000093UL;
  descs[0].counter = 1U;
  descs[1] = descs[0];
  descs[1].src_offset = 0x4000UL;
  descs[1].dst_offset = 0x4000UL;
  descs[1].counter = 2U;

  prepare_completion_at(&mailbox, 0, 2, ZZ9K_OP_CRYPTO_STREAM,
                        ZZ9K_STATUS_OK, sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(mailbox.completion_ring[0].user_cookie, 1U);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], 0x4000U);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4],
                ZZ9K_CRYPTO_STREAM_CHACHA20);
  prepare_completion_at(&mailbox, 1, 1, ZZ9K_OP_CRYPTO_STREAM,
                        ZZ9K_STATUS_OK, sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(mailbox.completion_ring[1].user_cookie, 0U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[0], 0x4000U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[4],
                ZZ9K_CRYPTO_STREAM_CHACHA20);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(results, 0, sizeof(results));
  if (ZZ9KCryptoStreamBatch(&library, descs, results, 2U, 2U,
                            ZZ9K_DEFAULT_TIMEOUT_TICKS) != ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_CRYPTO_STREAM) {
    return 3;
  }
  if (zz9k_get_be32(mailbox.request_ring[1].user_cookie) != 1U) {
    return 4;
  }
  if (results[0].bytes_written != 0x4000U ||
      results[1].bytes_written != 0x4000U ||
      results[0].algorithm != ZZ9K_CRYPTO_STREAM_CHACHA20 ||
      results[1].algorithm != ZZ9K_CRYPTO_STREAM_CHACHA20) {
    return 5;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_crypto_aead_batch_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KCryptoAeadDesc descs[2];
  ZZ9KCryptoResult results[2];

  init_mailbox(&mailbox);
  memset(descs, 0, sizeof(descs));
  descs[0].src_handle = 0x400000a0UL;
  descs[0].src_length = 0x4000UL;
  descs[0].dst_handle = 0x400000a1UL;
  descs[0].aad_handle = 0x400000a2UL;
  descs[0].aad_length = 12U;
  descs[0].key_handle = 0x400000a3UL;
  descs[0].nonce_handle = 0x400000a4UL;
  descs[1] = descs[0];
  descs[1].src_offset = 0x4000UL;
  descs[1].dst_offset = 0x4010UL;

  prepare_completion_at(&mailbox, 0, 2, ZZ9K_OP_CRYPTO_AEAD,
                        ZZ9K_STATUS_OK, sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(mailbox.completion_ring[0].user_cookie, 1U);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], 0x4010U);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4],
                ZZ9K_CRYPTO_AEAD_CHACHA20_POLY1305);
  prepare_completion_at(&mailbox, 1, 1, ZZ9K_OP_CRYPTO_AEAD,
                        ZZ9K_STATUS_OK, sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(mailbox.completion_ring[1].user_cookie, 0U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[0], 0x4010U);
  zz9k_put_be32(&mailbox.completion_ring[1].payload[4],
                ZZ9K_CRYPTO_AEAD_CHACHA20_POLY1305);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(results, 0, sizeof(results));
  if (ZZ9KCryptoAeadBatch(&library, descs, results, 2U, 2U,
                          ZZ9K_DEFAULT_TIMEOUT_TICKS) != ZZ9K_STATUS_OK) {
    return 2;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_CRYPTO_AEAD) {
    return 3;
  }
  if (zz9k_get_be32(mailbox.request_ring[1].user_cookie) != 1U) {
    return 4;
  }
  if (results[0].bytes_written != 0x4010U ||
      results[1].bytes_written != 0x4010U ||
      results[0].algorithm != ZZ9K_CRYPTO_AEAD_CHACHA20_POLY1305 ||
      results[1].algorithm != ZZ9K_CRYPTO_AEAD_CHACHA20_POLY1305) {
    return 5;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_crypto_kx_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KCryptoKxDesc desc;
  ZZ9KCryptoResult result;

  init_mailbox(&mailbox);
  if (!zz9k_crypto_build_x25519_desc(&desc, 0x40000090UL, 0U,
                                     0x40000091UL, 0U,
                                     0x40000092UL, 0U)) {
    return 1;
  }
  prepare_completion(&mailbox, 1, ZZ9K_OP_CRYPTO_KX, ZZ9K_STATUS_OK,
                     sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0],
                ZZ9K_CRYPTO_X25519_SHARED_BYTES);
  zz9k_put_be32(&mailbox.completion_ring[0].payload[4],
                ZZ9K_CRYPTO_KX_X25519);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 2;

  memset(&result, 0, sizeof(result));
  if (ZZ9KCryptoKeyExchange(&library, &desc, &result) != ZZ9K_STATUS_OK) {
    return 3;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) != ZZ9K_OP_CRYPTO_KX) {
    return 4;
  }
  if (result.bytes_written != ZZ9K_CRYPTO_X25519_SHARED_BYTES ||
      result.algorithm != ZZ9K_CRYPTO_KX_X25519) {
    return 5;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_crypto_modpow_uses_library_context(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KCryptoModPowDesc desc;
  ZZ9KCryptoResult result;

  init_mailbox(&mailbox);
  if (!zz9k_crypto_build_modpow_desc(&desc, 0x40000090UL, 0U,
                                     0x40000091UL, 0U, 128U,
                                     0x40000092UL, 0U, 384U,
                                     0x40000093UL, 0U)) {
    return 1;
  }
  prepare_completion(&mailbox, 1, ZZ9K_OP_CRYPTO_MODPOW, ZZ9K_STATUS_OK,
                     sizeof(ZZ9KCryptoResultPayload));
  zz9k_put_be32(&mailbox.completion_ring[0].payload[0], 384U);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 2;

  memset(&result, 0, sizeof(result));
  if (ZZ9KCryptoModPow(&library, &desc, &result) != ZZ9K_STATUS_OK) {
    return 3;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].opcode) !=
      ZZ9K_OP_CRYPTO_MODPOW) {
    return 4;
  }
  if (zz9k_get_be16(mailbox.request_ring[0].payload_len) != 48U) return 5;
  if (zz9k_get_be32(&mailbox.request_ring[0].payload[16]) != 128U ||
      zz9k_get_be32(&mailbox.request_ring[0].payload[28]) != 384U) {
    return 6;
  }
  if (result.bytes_written != 384U || result.algorithm != 0U ||
      result.flags != 0U) {
    return 7;
  }

  ZZ9KClose(&library);
  return 0;
}

/* Core 1 may be unavailable: the card answers BUSY and the caller must see
 * that status, not a result. */
static int test_crypto_modpow_reports_busy(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KCryptoModPowDesc desc;
  ZZ9KCryptoResult result;

  init_mailbox(&mailbox);
  if (!zz9k_crypto_build_modpow_desc(&desc, 0x40000090UL, 0U,
                                     0x40000091UL, 0U, 128U,
                                     0x40000092UL, 0U, 384U,
                                     0x40000093UL, 0U)) {
    return 1;
  }
  prepare_completion(&mailbox, 1, ZZ9K_OP_CRYPTO_MODPOW, ZZ9K_STATUS_BUSY, 0U);

  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 2;

  memset(&result, 0xA5, sizeof(result));
  if (ZZ9KCryptoModPow(&library, &desc, &result) != ZZ9K_STATUS_BUSY) {
    return 3;
  }
  if (result.bytes_written != 0U) return 4;

  ZZ9KClose(&library);
  return 0;
}

static int test_async_call_completes_matching_request(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest async;
  ZZ9KRequest request;
  struct CallbackState callback_state;
  uint32_t completed = 0;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  request.entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  request.entry.payload_len = 4;
  request.entry.payload.inline_data[0] = 'p';
  request.entry.payload.inline_data[1] = 'i';
  request.entry.payload.inline_data[2] = 'n';
  request.entry.payload.inline_data[3] = 'g';
  memset(&async, 0, sizeof(async));
  memset(&callback_state, 0, sizeof(callback_state));

  if (ZZ9KCallAsync(&library, &async, &request, async_callback,
                    &callback_state) != ZZ9K_STATUS_QUEUED) {
    return 2;
  }
  if (async.request_id == 0 || async.completed) return 3;
  if (zz9k_get_be32(mailbox.descriptor.request_tail) != 1) return 4;

  prepare_completion(&mailbox, async.request_id, ZZ9K_OP_PING,
                     ZZ9K_STATUS_OK, 4);
  mailbox.completion_ring[0].payload[0] = 'p';
  mailbox.completion_ring[0].payload[1] = 'o';
  mailbox.completion_ring[0].payload[2] = 'n';
  mailbox.completion_ring[0].payload[3] = 'g';

  if (ZZ9KPoll(&library, 4, &completed) != ZZ9K_STATUS_OK) return 5;
  if (completed != 1) return 6;
  if (!async.completed || async.status != ZZ9K_STATUS_OK) return 7;
  if (async.reply.payload.inline_data[1] != 'o') return 8;
  if (callback_state.called != 1) return 9;
  if (callback_state.request_id != async.request_id) return 10;
  if (zz9k_get_be32(mailbox.descriptor.completion_head) != 1) return 11;

  ZZ9KClose(&library);
  return 0;
}

static int test_two_boards_isolate_mailboxes(void)
{
  struct TestMailbox mailbox[2];
  ZZ9KLibrary library[2];
  ZZ9KAsyncRequest cancelled[2] = {{0}};
  ZZ9KAsyncRequest pending[2] = {{0}};
  ZZ9KRequest request = {0};
  uint32_t done;
  unsigned i;

  request.entry.opcode = ZZ9K_OP_PING;
  request.entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  request.entry.payload_len = 1U;
  for (i = 0; i < 2; ++i) {
    request.entry.payload.inline_data[0] = (uint8_t)('A' + i);
    init_mailbox(&mailbox[i]);
    ZZ9KInit(&library[i]);
    if (attach_library(&library[i], &mailbox[i]) != 0) return 1;
    if (ZZ9KCallAsync(&library[i], &cancelled[i], &request, 0, 0) !=
        ZZ9K_STATUS_QUEUED) return 2;
    if (ZZ9KCallAsync(&library[i], &pending[i], &request, 0, 0) !=
        ZZ9K_STATUS_QUEUED) return 3;
    if (mailbox[i].request_ring[1].payload[0] != (uint8_t)('A' + i)) return 4;
  }
  if (cancelled[0].request_id != cancelled[1].request_id ||
      pending[0].request_id != pending[1].request_id) return 5;
  if (ZZ9KCancelAsync(&library[0], &cancelled[1]) != ZZ9K_STATUS_NOT_FOUND ||
      ZZ9KCancelAsync(&library[0], &cancelled[0]) != ZZ9K_STATUS_OK) return 6;

  /* A late completion of A's cancelled ID must not touch B's open call. */
  prepare_completion_at(&mailbox[0], 0, cancelled[0].request_id,
                        ZZ9K_OP_PING, ZZ9K_STATUS_OK, 1U);
  if (ZZ9KPoll(&library[0], 4, &done) != ZZ9K_STATUS_OK ||
      cancelled[0].status != ZZ9K_STATUS_CANCELLED ||
      !cancelled[1].queued) return 7;
  ZZ9KClose(&library[0]);
  if (!pending[0].completed || pending[0].status != ZZ9K_STATUS_CANCELLED ||
      !pending[1].queued || !cancelled[1].queued) return 8;

  /* B works after A closes, even when the requests completed out of order. */
  prepare_completion_at(&mailbox[1], 0, pending[1].request_id,
                        ZZ9K_OP_PING, ZZ9K_STATUS_OK, 1U);
  mailbox[1].completion_ring[0].payload[0] = 'b';
  prepare_completion_at(&mailbox[1], 1, cancelled[1].request_id,
                        ZZ9K_OP_PING, ZZ9K_STATUS_OK, 1U);
  mailbox[1].completion_ring[1].payload[0] = 'c';
  if (ZZ9KPoll(&library[1], 4, &done) != ZZ9K_STATUS_OK || done != 2U ||
      !pending[1].completed || pending[1].reply.payload.inline_data[0] != 'b' ||
      !cancelled[1].completed || cancelled[1].reply.payload.inline_data[0] != 'c') {
    return 9;
  }
  ZZ9KClose(&library[1]);
  return 0;
}

static int test_cancel_async_completes_locally_and_ignores_late_reply(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest async;
  ZZ9KRequest request;
  struct CallbackState callback_state;
  uint32_t completed = 99;
  uint32_t request_id;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  request.entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  request.entry.payload_len = 4;
  memcpy(request.entry.payload.inline_data, "stop", 4);
  memset(&async, 0, sizeof(async));
  memset(&callback_state, 0, sizeof(callback_state));

  status = ZZ9KCallAsync(&library, &async, &request, async_callback,
                         &callback_state);
  if (status != ZZ9K_STATUS_QUEUED) return 2;
  request_id = async.request_id;
  if (count_pending(&library) != 1U) return 3;

  status = ZZ9KCancelAsync(&library, &async);
  if (status != ZZ9K_STATUS_OK) return 4;
  if (count_pending(&library) != 0U) return 5;
  if (!async.completed || async.queued) return 6;
  if (async.status != ZZ9K_STATUS_CANCELLED) return 7;
  if (async.request_id != request_id) return 8;
  if (callback_state.called != 1) return 9;
  if (callback_state.status != ZZ9K_STATUS_CANCELLED) return 10;

  prepare_completion(&mailbox, request_id, ZZ9K_OP_PING, ZZ9K_STATUS_OK, 4);
  memcpy((void *)mailbox.completion_ring[0].payload, "stop", 4);

  status = ZZ9KPoll(&library, 4, &completed);
  if (status != ZZ9K_STATUS_OK) return 11;
  if (completed != 1U) return 12;
  if (callback_state.called != 1) return 13;
  if (zz9k_get_be32(mailbox.descriptor.completion_head) != 1U) return 14;

  ZZ9KClose(&library);
  return 0;
}
static int test_completion_before_cancel_is_reclaimable(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest async;
  ZZ9KRequest request;
  uint32_t completed;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  memset(&async, 0, sizeof(async));
  status = ZZ9KCallAsync(&library, &async, &request, 0, 0);
  if (status != ZZ9K_STATUS_QUEUED) return 2;
  prepare_completion(&mailbox, async.request_id, ZZ9K_OP_PING,
                     ZZ9K_STATUS_OK, 0);
  completed = 0;
  status = ZZ9KPoll(&library, 1U, &completed);
  if (status != ZZ9K_STATUS_OK || completed != 1U || !async.completed ||
      async.queued) {
    return 3;
  }
  status = ZZ9KCancelAsync(&library, &async);
  if (status != ZZ9K_STATUS_BAD_REQUEST || !async.completed) return 4;
  ZZ9KClose(&library);
  return 0;
}


static int test_wait_async_times_out_without_consuming_request(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest async;
  ZZ9KRequest request;
  uint32_t polls = 99;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  request.entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  request.entry.payload_len = 4;
  memcpy(request.entry.payload.inline_data, "wait", 4);
  memset(&async, 0, sizeof(async));

  status = ZZ9KCallAsync(&library, &async, &request, 0, 0);
  if (status != ZZ9K_STATUS_QUEUED) return 2;

  status = ZZ9KWaitAsync(&library, &async, 3, &polls);
  if (status != ZZ9K_STATUS_TIMEOUT) return 3;
  if (polls != 3U) return 4;
  if (!async.queued || async.completed) return 5;
  if (count_pending(&library) != 1U) return 6;

  ZZ9KClose(&library);
  return 0;
}

static int test_sync_call_busy_polls_before_waiting(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KRequest request;
  ZZ9KMailboxEntry reply;
  struct BusyPollState state;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  state.complete_during_poll = 1;
  busy_poll_state = &state;
  zz9k_set_busy_poll_clock_for_test(busy_poll_clock);
  if (ZZ9KSetEventWaiter(&library, count_event_wait, &state) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }

  status = ZZ9KCall(&library, &request, &reply, 2U);
  if (status != ZZ9K_STATUS_OK || reply.request_id != 1U ||
      state.wait_calls != 0U || state.clock_calls < 2U) {
    return 3;
  }

  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  busy_poll_state = &state;
  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  status = ZZ9KCall(&library, &request, &reply, 2U);
  zz9k_set_busy_poll_clock_for_test(0);
  busy_poll_state = 0;
  if (status != ZZ9K_STATUS_TIMEOUT || state.wait_calls != 2U) {
    return 4;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_async_waits_busy_poll_before_slow_wait(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest async;
  ZZ9KRequest request;
  struct BusyPollState state;
  uint32_t polls;
  uint32_t completed;
  uint32_t queued;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  memset(&async, 0, sizeof(async));
  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  state.complete_during_poll = 1;
  busy_poll_state = &state;
  zz9k_set_busy_poll_clock_for_test(busy_poll_clock);
  if (ZZ9KSetEventWaiter(&library, count_event_wait, &state) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }

  status = ZZ9KCallAsync(&library, &async, &request, 0, 0);
  if (status != ZZ9K_STATUS_QUEUED) return 3;
  status = ZZ9KWaitAsync(&library, &async, 2U, &polls);
  if (status != ZZ9K_STATUS_OK || polls != 1U || state.wait_calls != 0U) {
    return 4;
  }

  ZZ9KClose(&library);
  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 5;
  memset(&async, 0, sizeof(async));
  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  state.complete_during_poll = 1;
  busy_poll_state = &state;
  if (ZZ9KSetEventWaiter(&library, count_event_wait, &state) !=
      ZZ9K_STATUS_OK) {
    return 6;
  }
  status = ZZ9KCallAsyncBatch(&library, &async, &request, 1U, 0, 0,
                              &queued);
  if (status != ZZ9K_STATUS_QUEUED || queued != 1U) return 7;
  status = ZZ9KWaitAsyncBatch(&library, &async, 1U, 2U, &completed, &polls);
  zz9k_set_busy_poll_clock_for_test(0);
  busy_poll_state = 0;
  if (status != ZZ9K_STATUS_OK || completed != 1U || polls != 1U ||
      state.wait_calls != 0U) {
    return 8;
  }
  ZZ9KClose(&library);
  return 0;
}

static int test_async_wait_drains_deadline_completions(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest asyncs[3];
  ZZ9KRequest request;
  ZZ9KRequest batch_requests[3];
  struct DeadlineDrainState state;
  uint32_t completed;
  uint32_t polls;
  uint32_t queued;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  memset(asyncs, 0, sizeof(asyncs));
  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  state.asyncs = asyncs;
  state.count = 1U;
  deadline_drain_state = &state;
  zz9k_set_busy_poll_clock_for_test(deadline_drain_clock);
  if (ZZ9KSetEventWaiter(&library, count_deadline_wait, &state) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }
  if (ZZ9KCallAsync(&library, &asyncs[0], &request, 0, 0) !=
      ZZ9K_STATUS_QUEUED) {
    return 3;
  }
  status = ZZ9KWaitAsync(&library, &asyncs[0], 2U, &polls);
  if (status != ZZ9K_STATUS_OK || polls != 1U || state.wait_calls != 0U ||
      !asyncs[0].completed) {
    return 4;
  }

  ZZ9KClose(&library);
  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 5;
  memset(asyncs, 0, sizeof(asyncs));
  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  state.asyncs = asyncs;
  state.count = 3U;
  deadline_drain_state = &state;
  if (ZZ9KSetEventWaiter(&library, count_deadline_wait, &state) !=
      ZZ9K_STATUS_OK) {
    return 6;
  }
  batch_requests[0] = request;
  batch_requests[1] = request;
  batch_requests[2] = request;
  status = ZZ9KCallAsyncBatch(&library, asyncs, batch_requests, 3U, 0, 0,
                              &queued);
  if (status != ZZ9K_STATUS_QUEUED || queued != 3U) return 7;
  status = ZZ9KWaitAsyncBatch(&library, asyncs, 3U, 2U, &completed, &polls);
  zz9k_set_busy_poll_clock_for_test(0);
  deadline_drain_state = 0;
  if (status != ZZ9K_STATUS_OK || completed != 3U || polls != 1U ||
      state.wait_calls != 0U) {
    return 8;
  }
  ZZ9KClose(&library);
  return 0;
}

static int test_sync_call_rechecks_ring_at_busy_poll_expiry(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KRequest request;
  ZZ9KMailboxEntry reply;
  struct BusyPollState state;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  /* Clock call 1 starts the busy poll at 0; call 4 reads 300 us, past the
   * 250 us budget, and the reply lands during that same read. */
  state.complete_on_clock_call = 4U;
  busy_poll_state = &state;
  zz9k_set_busy_poll_clock_for_test(busy_poll_clock);
  if (ZZ9KSetEventWaiter(&library, count_event_wait, &state) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }
  status = ZZ9KCall(&library, &request, &reply, 2U);
  zz9k_set_busy_poll_clock_for_test(0);
  busy_poll_state = 0;
  if (status != ZZ9K_STATUS_OK || state.wait_calls != 0U ||
      state.clock_calls != 4U) {
    return 3;
  }
  ZZ9KClose(&library);
  return 0;
}

static int test_busy_poll_wrap_and_zero_timeout(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KRequest request;
  ZZ9KMailboxEntry reply;
  struct BusyPollState state;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  state.now = UINT32_MAX - 100U;
  busy_poll_state = &state;
  zz9k_set_busy_poll_clock_for_test(busy_poll_clock);
  if (ZZ9KSetEventWaiter(&library, count_event_wait, &state) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }
  status = ZZ9KCall(&library, &request, &reply, 1U);
  if (status != ZZ9K_STATUS_TIMEOUT || state.wait_calls != 1U ||
      (uint32_t)(state.now - (UINT32_MAX - 100U)) < 250U) {
    return 3;
  }

  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  busy_poll_state = &state;
  status = ZZ9KCall(&library, &request, &reply, 0U);
  zz9k_set_busy_poll_clock_for_test(0);
  busy_poll_state = 0;
  if (status != ZZ9K_STATUS_TIMEOUT || state.wait_calls != 0U ||
      state.clock_calls != 0U) {
    return 4;
  }
  ZZ9KClose(&library);
  return 0;
}

static int test_busy_poll_timer_failure_uses_slow_wait(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KRequest request;
  ZZ9KMailboxEntry reply;
  struct BusyPollState state;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  memset(&state, 0, sizeof(state));
  state.mailbox = &mailbox;
  if (ZZ9KSetEventWaiter(&library, count_event_wait, &state) !=
      ZZ9K_STATUS_OK) {
    return 2;
  }
  zz9k_set_busy_poll_available_for_test(0);
  status = ZZ9KCall(&library, &request, &reply, 1U);
  zz9k_set_busy_poll_available_for_test(1);
  if (status != ZZ9K_STATUS_TIMEOUT || state.wait_calls != 1U) return 3;
  ZZ9KClose(&library);
  return 0;
}

static int test_call_waits_for_late_completion(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KRequest request;
  ZZ9KMailboxEntry reply;
  struct EventWaitState event_state;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  request.entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  memset(&event_state, 0, sizeof(event_state));
  event_state.mailbox = &mailbox;
  event_state.request_id = 1U;
  event_state.complete_after_calls = 3U;
  if (ZZ9KSetEventWaiter(&library, prepare_completion_on_event,
                         &event_state) != ZZ9K_STATUS_OK) return 2;

  status = ZZ9KCall(&library, &request, &reply, 3U);
  if (status != ZZ9K_STATUS_OK) return 3;
  if (event_state.wait_calls != 3U) return 4;
  if (reply.request_id != 1U || reply.status != ZZ9K_STATUS_OK) return 5;
  ZZ9KClose(&library);
  return 0;
}

static int test_call_drains_foreign_completions_before_waiting(void)
{
  struct DrainTestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest asyncs[DRAIN_TEST_FOREIGN_TOTAL];
  ZZ9KRequest request;
  ZZ9KMailboxEntry reply;
  struct CallbackState callback_state;
  struct DrainEventState event_state;
  uint32_t i;
  int status;

  init_drain_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_drain_library(&library, &mailbox) != 0) return 1;

  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  memset(asyncs, 0, sizeof(asyncs));
  memset(&callback_state, 0, sizeof(callback_state));
  for (i = 0; i < DRAIN_TEST_FOREIGN_TOTAL; i++) {
    status = ZZ9KCallAsync(&library, &asyncs[i], &request, async_callback,
                           &callback_state);
    if (status != ZZ9K_STATUS_QUEUED) {
      ZZ9KClose(&library);
      return 2;
    }
  }
  for (i = 0; i < DRAIN_TEST_INITIAL_FOREIGN; i++) {
    prepare_drain_completion_at(&mailbox, i, asyncs[i].request_id);
  }

  memset(&event_state, 0, sizeof(event_state));
  event_state.mailbox = &mailbox;
  event_state.asyncs = asyncs;
  event_state.request_id = 0x7f000001UL;
  if (ZZ9KSetEventWaiter(&library, prepare_drain_completions_on_event,
                         &event_state) != ZZ9K_STATUS_OK) {
    ZZ9KClose(&library);
    return 3;
  }

  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  request.entry.request_id = event_state.request_id;
  status = ZZ9KCall(&library, &request, &reply, 250U);
  if (status != ZZ9K_STATUS_OK || reply.request_id != event_state.request_id) {
    ZZ9KClose(&library);
    return 4;
  }
  if (event_state.wait_calls != 1U ||
      event_state.waited_with_completion_queued) {
    ZZ9KClose(&library);
    return 5;
  }
  if (callback_state.called != (int)DRAIN_TEST_FOREIGN_TOTAL) {
    ZZ9KClose(&library);
    return 6;
  }
  for (i = 0; i < DRAIN_TEST_FOREIGN_TOTAL; i++) {
    if (!asyncs[i].completed || asyncs[i].queued ||
        asyncs[i].status != ZZ9K_STATUS_OK) {
      ZZ9KClose(&library);
      return 7;
    }
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_raw_call_routes_foreign_async_completion(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest async;
  ZZ9KRequest async_request;
  ZZ9KRequest raw_request;
  ZZ9KMailboxEntry reply;
  struct CallbackState callback_state;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;
  memset(&async_request, 0, sizeof(async_request));
  async_request.entry.opcode = ZZ9K_OP_PING;
  memset(&async, 0, sizeof(async));
  memset(&callback_state, 0, sizeof(callback_state));
  if (ZZ9KCallAsync(&library, &async, &async_request, async_callback,
                    &callback_state) != ZZ9K_STATUS_QUEUED) {
    return 2;
  }
  prepare_completion_at(&mailbox, 0U, async.request_id, ZZ9K_OP_PING,
                        ZZ9K_STATUS_OK, 0U);
  memset(&raw_request, 0, sizeof(raw_request));
  raw_request.entry.opcode = ZZ9K_OP_PING;
  raw_request.entry.request_id = async.request_id + 1U;
  prepare_completion_at(&mailbox, 1U, raw_request.entry.request_id,
                        ZZ9K_OP_PING, ZZ9K_STATUS_OK, 0U);

  status = zz9k_call(library.ctx, &raw_request, &reply, 2U);
  if (status != ZZ9K_STATUS_OK ||
      reply.request_id != raw_request.entry.request_id || !async.completed ||
      async.status != ZZ9K_STATUS_OK || callback_state.called != 1 ||
      zz9k_get_be32(mailbox.descriptor.completion_head) != 2U) {
    return 3;
  }

  ZZ9KClose(&library);
  return 0;
}
static int test_wait_async_uses_event_waiter_between_polls(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest async;
  ZZ9KRequest request;
  struct EventWaitState event_state;
  uint32_t polls = 99;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  request.entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  request.entry.payload_len = 4;
  memcpy(request.entry.payload.inline_data, "wait", 4);
  memset(&async, 0, sizeof(async));

  status = ZZ9KCallAsync(&library, &async, &request, 0, 0);
  if (status != ZZ9K_STATUS_QUEUED) return 2;

  memset(&event_state, 0, sizeof(event_state));
  event_state.mailbox = &mailbox;
  event_state.request_id = async.request_id;
  status = ZZ9KSetEventWaiter(&library, prepare_completion_on_event,
                              &event_state);
  if (status != ZZ9K_STATUS_OK) return 3;

  status = ZZ9KWaitAsync(&library, &async, 4, &polls);
  if (status != ZZ9K_STATUS_OK) return 4;
  if (polls != 2U) return 5;
  if (event_state.wait_calls != 1U) return 6;
  if (!async.completed || async.queued) return 7;
  if (memcmp(async.reply.payload.inline_data, "wake", 4) != 0) {
    return 8;
  }
  if (zz9k_get_be32(mailbox.descriptor.completion_head) != 1U) return 9;

  ZZ9KClose(&library);
  return 0;
}

static int test_wait_async_returns_event_waiter_error(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest async;
  ZZ9KRequest request;
  struct EventWaitState event_state;
  uint32_t polls = 99;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(&request, 0, sizeof(request));
  request.entry.opcode = ZZ9K_OP_PING;
  request.entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  request.entry.payload_len = 4;
  memcpy(request.entry.payload.inline_data, "wait", 4);
  memset(&async, 0, sizeof(async));

  status = ZZ9KCallAsync(&library, &async, &request, 0, 0);
  if (status != ZZ9K_STATUS_QUEUED) return 2;

  memset(&event_state, 0, sizeof(event_state));
  event_state.mailbox = &mailbox;
  event_state.request_id = async.request_id;
  event_state.fail_after_calls = 1U;
  status = ZZ9KSetEventWaiter(&library, prepare_completion_on_event,
                              &event_state);
  if (status != ZZ9K_STATUS_OK) return 3;

  status = ZZ9KWaitAsync(&library, &async, 4, &polls);
  if (status != ZZ9K_STATUS_TIMEOUT) return 4;
  if (polls != 1U) return 5;
  if (event_state.wait_calls != 1U) return 6;
  if (!async.queued || async.completed) return 7;
  if (count_pending(&library) != 1U) return 8;

  ZZ9KClose(&library);
  return 0;
}

static int test_wait_async_ignores_other_completion_until_target_finishes(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest asyncs[2];
  ZZ9KRequest requests[2];
  struct CallbackState callback_state;
  uint32_t polls = 99;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  memset(requests, 0, sizeof(requests));
  requests[0].entry.opcode = ZZ9K_OP_PING;
  requests[0].entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  requests[0].entry.payload_len = 4;
  memcpy(requests[0].entry.payload.inline_data, "one!", 4);
  requests[1].entry.opcode = ZZ9K_OP_PING;
  requests[1].entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  requests[1].entry.payload_len = 4;
  memcpy(requests[1].entry.payload.inline_data, "two!", 4);
  memset(asyncs, 0, sizeof(asyncs));
  memset(&callback_state, 0, sizeof(callback_state));

  status = ZZ9KCallAsync(&library, &asyncs[0], &requests[0],
                         async_callback, &callback_state);
  if (status != ZZ9K_STATUS_QUEUED) return 2;
  status = ZZ9KCallAsync(&library, &asyncs[1], &requests[1], 0, 0);
  if (status != ZZ9K_STATUS_QUEUED) return 3;

  prepare_completion_at(&mailbox, 0, asyncs[1].request_id, ZZ9K_OP_PING,
                        ZZ9K_STATUS_OK, 4);
  memcpy((void *)mailbox.completion_ring[0].payload, "two!", 4);
  prepare_completion_at(&mailbox, 1, asyncs[0].request_id, ZZ9K_OP_PING,
                        ZZ9K_STATUS_OK, 4);
  memcpy((void *)mailbox.completion_ring[1].payload, "one!", 4);

  status = ZZ9KWaitAsync(&library, &asyncs[0], 4, &polls);
  if (status != ZZ9K_STATUS_OK) return 4;
  if (polls != 2U) return 5;
  if (!asyncs[0].completed || asyncs[0].queued) return 6;
  if (!asyncs[1].completed || asyncs[1].queued) return 7;
  if (callback_state.called != 1) return 8;
  if (callback_state.request_id != asyncs[0].request_id) return 9;
  if (memcmp(asyncs[0].reply.payload.inline_data, "one!", 4) != 0) {
    return 10;
  }
  if (memcmp(asyncs[1].reply.payload.inline_data, "two!", 4) != 0) {
    return 11;
  }
  if (zz9k_get_be32(mailbox.descriptor.completion_head) != 2U) return 12;

  ZZ9KClose(&library);
  return 0;
}

static void build_batch_ping(ZZ9KRequest *request, char tag)
{
  memset(request, 0, sizeof(*request));
  request->entry.opcode = ZZ9K_OP_PING;
  request->entry.flags = ZZ9K_ENTRY_INLINE_PAYLOAD;
  request->entry.payload_len = 4;
  request->entry.payload.inline_data[0] = 'b';
  request->entry.payload.inline_data[1] = tag;
  request->entry.payload.inline_data[2] = '!';
  request->entry.payload.inline_data[3] = '!';
}

static int test_wait_async_batch_completes_all_requests(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest asyncs[3];
  ZZ9KRequest requests[3];
  uint32_t completed = 99;
  uint32_t polls = 99;
  uint32_t queued = 99;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  build_batch_ping(&requests[0], '0');
  build_batch_ping(&requests[1], '1');
  build_batch_ping(&requests[2], '2');
  memset(asyncs, 0, sizeof(asyncs));

  status = ZZ9KCallAsyncBatch(&library, asyncs, requests, 3, 0, 0,
                              &queued);
  if (status != ZZ9K_STATUS_QUEUED || queued != 3U) return 2;

  prepare_completion_at(&mailbox, 0, asyncs[2].request_id, ZZ9K_OP_PING,
                        ZZ9K_STATUS_OK, 4);
  memcpy((void *)mailbox.completion_ring[0].payload, "b2!!", 4);
  prepare_completion_at(&mailbox, 1, asyncs[0].request_id, ZZ9K_OP_PING,
                        ZZ9K_STATUS_OK, 4);
  memcpy((void *)mailbox.completion_ring[1].payload, "b0!!", 4);
  prepare_completion_at(&mailbox, 2, asyncs[1].request_id, ZZ9K_OP_PING,
                        ZZ9K_STATUS_OK, 4);
  memcpy((void *)mailbox.completion_ring[2].payload, "b1!!", 4);

  status = ZZ9KWaitAsyncBatch(&library, asyncs, 3, 4, &completed, &polls);
  if (status != ZZ9K_STATUS_OK) return 3;
  if (completed != 3U) return 4;
  if (polls != 3U) return 5;
  if (count_pending(&library) != 0U) return 6;
  if (!asyncs[0].completed || !asyncs[1].completed ||
      !asyncs[2].completed) {
    return 7;
  }
  if (asyncs[0].queued || asyncs[1].queued || asyncs[2].queued) return 8;
  if (memcmp(asyncs[0].reply.payload.inline_data, "b0!!", 4) != 0) {
    return 9;
  }
  if (memcmp(asyncs[1].reply.payload.inline_data, "b1!!", 4) != 0) {
    return 10;
  }
  if (memcmp(asyncs[2].reply.payload.inline_data, "b2!!", 4) != 0) {
    return 11;
  }

  ZZ9KClose(&library);
  return 0;
}

static int test_wait_async_batch_times_out_with_partial_completion(void)
{
  struct TestMailbox mailbox;
  ZZ9KLibrary library;
  ZZ9KAsyncRequest asyncs[3];
  ZZ9KRequest requests[3];
  uint32_t completed = 99;
  uint32_t polls = 99;
  uint32_t queued = 99;
  int status;

  init_mailbox(&mailbox);
  ZZ9KInit(&library);
  if (attach_library(&library, &mailbox) != 0) return 1;

  build_batch_ping(&requests[0], '0');
  build_batch_ping(&requests[1], '1');
  build_batch_ping(&requests[2], '2');
  memset(asyncs, 0, sizeof(asyncs));

  status = ZZ9KCallAsyncBatch(&library, asyncs, requests, 3, 0, 0,
                              &queued);
  if (status != ZZ9K_STATUS_QUEUED || queued != 3U) return 2;

  prepare_completion_at(&mailbox, 0, asyncs[0].request_id, ZZ9K_OP_PING,
                        ZZ9K_STATUS_OK, 4);
  memcpy((void *)mailbox.completion_ring[0].payload, "b0!!", 4);

  status = ZZ9KWaitAsyncBatch(&library, asyncs, 3, 2, &completed, &polls);
  if (status != ZZ9K_STATUS_TIMEOUT) return 3;
  if (completed != 1U) return 4;
  if (polls != 2U) return 5;
  if (!asyncs[0].completed || asyncs[0].queued) return 6;
  if (asyncs[1].completed || !asyncs[1].queued) return 7;
  if (asyncs[2].completed || !asyncs[2].queued) return 8;
  if (count_pending(&library) != 2U) return 9;

  ZZ9KClose(&library);
  return 0;
}

int main(void)
{
  int result;

  result = test_query_caps_uses_library_context();
  if (result) return 10 + result;

  result = test_query_service_uses_library_context();
  if (result) return 20 + result;

  result = test_ping_uses_library_context();
  if (result) return 25 + result;

  result = test_decode_image_uses_library_context();
  if (result) return 26 + result;

  result = test_decode_codec_wrappers_use_fixed_opcodes();
  if (result) return 260 + result;

  result = test_image_session_uses_library_context();
  if (result) return 261 + result;

  result = test_image_animation_uses_library_context();
  if (result) return 263 + result;

  result = test_surface_ops_use_library_context();
  if (result) return 265 + result;

  result = test_crypto_hash_uses_library_context();
  if (result) return 27 + result;

  result = test_crypto_hash_batch_uses_library_context();
  if (result) return 28 + result;

  result = test_crypto_stream_uses_library_context();
  if (result) return 29 + result;

  result = test_crypto_stream_batch_uses_library_context();
  if (result) return 30 + result;

  result = test_crypto_aead_batch_uses_library_context();
  if (result) return 31 + result;

  result = test_crypto_kx_uses_library_context();
  if (result) return 300 + result;

  result = test_crypto_modpow_uses_library_context();
  if (result) return 310 + result;

  result = test_crypto_modpow_reports_busy();
  if (result) return 320 + result;

  result = test_async_batch_queues_until_request_ring_fills();
  if (result) return 32 + result;

  result = test_async_call_completes_matching_request();
  if (result) return 33 + result;

  result = test_two_boards_isolate_mailboxes();
  if (result) return 160 + result;

  result = test_cancel_async_completes_locally_and_ignores_late_reply();
  if (result) return 50 + result;
  result = test_completion_before_cancel_is_reclaimable();
  if (result) return 55 + result;

  result = test_wait_async_times_out_without_consuming_request();
  if (result) return 70 + result;
  result = test_sync_call_busy_polls_before_waiting();
  if (result) return 75 + result;
  result = test_async_waits_busy_poll_before_slow_wait();
  if (result) return 76 + result;
  result = test_async_wait_drains_deadline_completions();
  if (result) return 77 + result;
  result = test_busy_poll_wrap_and_zero_timeout();
  if (result) return 78 + result;
  result = test_busy_poll_timer_failure_uses_slow_wait();
  if (result) return 79 + result;
  result = test_call_waits_for_late_completion();
  if (result) return 80 + result;

  result = test_call_drains_foreign_completions_before_waiting();
  if (result) return 77 + result;
  result = test_raw_call_routes_foreign_async_completion();
  if (result) return 78 + result;

  result = test_wait_async_uses_event_waiter_between_polls();
  if (result) return 80 + result;

  result = test_wait_async_returns_event_waiter_error();
  if (result) return 85 + result;

  result = test_wait_async_ignores_other_completion_until_target_finishes();
  if (result) return 90 + result;

  result = test_wait_async_batch_completes_all_requests();
  if (result) return 110 + result;

  result = test_sync_call_rechecks_ring_at_busy_poll_expiry();
  if (result) return 120 + result;

  result = test_wait_async_batch_times_out_with_partial_completion();
  if (result) return 130 + result;

  return 0;
}
