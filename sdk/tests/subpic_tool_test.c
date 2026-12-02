/*
 * zz9k-subpic on a constrained host window: the tool's own main loop runs
 * against a mock card whose shared heap is 16 KiB (a generation-2 Zorro II
 * layout) and whose media WRITE takes only part of what it is offered or
 * answers BUSY. The mock checks that every WRITE and palette reads the
 * staging buffer from offset 0 and that every UNIT fragment holds the bytes
 * it announces, and it rebuilds the compressed stream from what the WRITEs
 * took.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The tool's output goes to a buffer the test can search. */
static char log_text[65536];
static size_t log_length;

static int quiet_printf(const char *format, ...)
{
  char line[512];
  va_list args;
  int n;

  va_start(args, format);
  n = vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  if (n > 0 && log_length + (size_t)n < sizeof(log_text)) {
    memcpy(log_text + log_length, line, (size_t)n + 1U);
    log_length += (size_t)n;
  }
  return n;
}

#define printf quiet_printf
#define main subpic_tool_main
#include "zz9k-subpic.c"
#undef main
#undef printf

static int checks;
static int failures;

#define CHECK(expr) do { \
  checks++; \
  if (!(expr)) { \
    failures++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
  } \
} while (0)

/* ---- mock card --------------------------------------------------------- */

#define MOCK_BLOCKS 8U
#define MOCK_STREAM_MAX 400000U

typedef struct MockBlock {
  uint32_t handle;
  uint32_t length;
  uint8_t *memory;
  int live;
  unsigned frees;
} MockBlock;

static struct {
  /* knobs */
  uint32_t heap_bytes;
  uint32_t write_take;       /* most bytes one WRITE takes */
  uint32_t busy_every;       /* every n-th WRITE answers BUSY (0: never) */
  uint32_t frame_bytes;      /* input that makes one picture */
  uint32_t jump_a;           /* pictures that carry the timeline jump flag */
  uint32_t jump_b;
  /* heap */
  MockBlock blocks[MOCK_BLOCKS];
  unsigned block_count;
  uint32_t used;
  unsigned live_now;
  unsigned live_peak;
  unsigned double_frees;
  uint32_t first_alloc;      /* length of the first allocation */
  uint32_t stage_length;     /* length of the last allocation that fit */
  /* stream */
  uint8_t received[MOCK_STREAM_MAX];
  uint32_t received_length;
  unsigned writes;
  unsigned partial_writes;
  unsigned busy_writes;
  uint32_t fed_since_frame;
  uint32_t frames;
  int eof_seen;
  unsigned violations;       /* a command that read the stage the wrong way */
  /* CONFIG commands in the order sent */
  unsigned config_count;
  uint32_t config_flags[8];
  /* commands between input */
  unsigned commands_mid_input;
  unsigned unit_fragments;
  unsigned bad_requests;
  uint32_t unit_next;
  unsigned unit_mismatch;
  uint32_t last_stage_handle;
} mock;

static int dummy_context;

static void mock_reset(uint32_t heap_bytes)
{
  unsigned i;

  for (i = 0U; i < mock.block_count; i++) {
    free(mock.blocks[i].memory);
  }
  memset(&mock, 0, sizeof(mock));
  mock.heap_bytes = heap_bytes;
  mock.write_take = 1000U;
  mock.busy_every = 3U;
  mock.frame_bytes = 3500U;
  log_length = 0U;
  log_text[0] = '\0';
}

static MockBlock *mock_find(uint32_t handle)
{
  unsigned i;

  for (i = 0U; i < mock.block_count; i++) {
    if (mock.blocks[i].handle == handle && mock.blocks[i].live) {
      return &mock.blocks[i];
    }
  }
  return 0;
}

const char *zz9k_status_name(int status)
{
  return status == ZZ9K_STATUS_OK ? "OK" : "status";
}

int zz9k_open(ZZ9KContext **ctx)
{
  *ctx = (ZZ9KContext *)&dummy_context;
  return ZZ9K_STATUS_OK;
}

void zz9k_close(ZZ9KContext *ctx)
{
  (void)ctx;
}

int zz9k_query_service(ZZ9KContext *ctx, uint32_t service_id,
                       ZZ9KServiceInfo *service)
{
  (void)ctx;
  memset(service, 0, sizeof(*service));
  service->service_id = service_id;
  service->flags = ZZ9K_SERVICE_FLAG_VIDEO_MEDIA_SESSION |
                   ZZ9K_SERVICE_FLAG_VIDEO_DIRECT_OVERLAY;
  service->opcode_count = ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE;
  return ZZ9K_STATUS_OK;
}

/* A first-fit heap of `heap_bytes` that serves host-window allocations only,
 * in units of 16 bytes. */
int zz9k_alloc_shared(ZZ9KContext *ctx, uint32_t length, uint32_t alignment,
                      uint32_t flags, ZZ9KSharedBuffer *buffer)
{
  uint32_t need = (length + 15U) & ~15U;
  MockBlock *block;

  (void)ctx;
  (void)alignment;
  if ((flags & ZZ9K_ALLOC_HOST_WINDOW) == 0U || mock.block_count >= MOCK_BLOCKS) {
    return ZZ9K_STATUS_INTERNAL_ERROR;
  }
  if (mock.first_alloc == 0U) {
    mock.first_alloc = length;
  }
  if (mock.used + need > mock.heap_bytes) {
    return ZZ9K_STATUS_NO_MEMORY;
  }
  block = &mock.blocks[mock.block_count++];
  block->handle = mock.block_count;
  block->length = length;
  block->memory = (uint8_t *)calloc(1U, length);
  block->live = 1;
  mock.used += need;
  mock.live_now++;
  if (mock.live_now > mock.live_peak) {
    mock.live_peak = mock.live_now;
  }
  mock.stage_length = length;
  buffer->handle = block->handle;
  buffer->data = block->memory;
  buffer->length = length;
  return ZZ9K_STATUS_OK;
}

int zz9k_free_shared(ZZ9KContext *ctx, uint32_t handle)
{
  unsigned i;

  (void)ctx;
  for (i = 0U; i < mock.block_count; i++) {
    if (mock.blocks[i].handle == handle) {
      mock.blocks[i].frees++;
      if (!mock.blocks[i].live) {
        mock.double_frees++;
        return ZZ9K_STATUS_BAD_HANDLE;
      }
      mock.blocks[i].live = 0;
      mock.live_now--;
      mock.used -= (mock.blocks[i].length + 15U) & ~15U;
      return ZZ9K_STATUS_OK;
    }
  }
  mock.double_frees++;
  return ZZ9K_STATUS_BAD_HANDLE;
}

int zz9k_media_session_begin(ZZ9KContext *ctx,
                             const ZZ9KMediaSessionBeginDesc *desc,
                             ZZ9KMediaSessionMainResult *result)
{
  (void)ctx;
  (void)desc;
  memset(result, 0, sizeof(*result));
  result->session = 1U;
  return ZZ9K_STATUS_OK;
}

int zz9k_media_session_output(ZZ9KContext *ctx,
                              const ZZ9KMediaSessionOutputDesc *desc,
                              ZZ9KMediaSessionMainResult *result)
{
  (void)ctx;
  (void)desc;
  memset(result, 0, sizeof(*result));
  return ZZ9K_STATUS_OK;
}

/* Reads the staging buffer the way the card does: the handle must be a live
 * buffer, the range inside it, and the bytes are taken now. */
int zz9k_media_session_write(ZZ9KContext *ctx,
                             const ZZ9KMediaSessionWriteDesc *desc,
                             ZZ9KMediaSessionMainResult *result)
{
  MockBlock *block = mock_find(desc->src_handle);
  uint32_t take;

  (void)ctx;
  memset(result, 0, sizeof(*result));
  mock.writes++;
  if (!block || desc->src_offset != 0U ||
      desc->src_length > block->length) {
    mock.violations++;
    return ZZ9K_STATUS_BAD_HANDLE;
  }
  if (mock.busy_every != 0U && mock.writes % mock.busy_every == 0U) {
    /* Whatever the host left in the buffer does not survive a BUSY. */
    memset(block->memory, 0xee, block->length);
    mock.busy_writes++;
    return ZZ9K_STATUS_BUSY;
  }
  if ((desc->flags & ZZ9K_MEDIA_SESSION_WRITE_EOF) != 0U) {
    mock.eof_seen = 1;
    return ZZ9K_STATUS_OK;
  }
  take = desc->src_length < mock.write_take ? desc->src_length
                                            : mock.write_take;
  if (take < desc->src_length) {
    mock.partial_writes++;
  }
  if (mock.received_length + take > MOCK_STREAM_MAX) {
    mock.violations++;
    return ZZ9K_STATUS_NO_MEMORY;
  }
  memcpy(mock.received + mock.received_length, block->memory, take);
  mock.received_length += take;
  mock.fed_since_frame += take;
  result->bytes_written = take;
  result->bytes_accepted = take;
  /* The host reuses the buffer at once. */
  memset(block->memory, 0xdd, block->length);
  return ZZ9K_STATUS_OK;
}

int zz9k_media_session_decode(ZZ9KContext *ctx, uint32_t session,
                              uint32_t flags,
                              ZZ9KMediaSessionMainResult *result)
{
  (void)ctx;
  (void)session;
  (void)flags;
  memset(result, 0, sizeof(*result));
  result->session = 1U;
  if (mock.eof_seen) {
    result->state = ZZ9K_MEDIA_SESSION_STATE_DONE;
    result->flags = ZZ9K_MEDIA_SESSION_RESULT_DONE;
    return ZZ9K_STATUS_OK;
  }
  if (mock.fed_since_frame >= mock.frame_bytes) {
    mock.fed_since_frame = 0U;
    mock.frames++;
    result->state = ZZ9K_MEDIA_SESSION_STATE_FRAME_HELD;
    result->flags = ZZ9K_MEDIA_SESSION_RESULT_FRAME_HELD;
    result->video_pts = (uint64_t)mock.frames * 3003U;
    if (mock.frames == mock.jump_a || mock.frames == mock.jump_b) {
      result->flags |= ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP;
    }
    return ZZ9K_STATUS_OK;
  }
  result->state = ZZ9K_MEDIA_SESSION_STATE_NEED_INPUT;
  result->flags = ZZ9K_MEDIA_SESSION_RESULT_NEED_INPUT;
  return ZZ9K_STATUS_OK;
}

int zz9k_media_session_present(ZZ9KContext *ctx, uint32_t session,
                               uint32_t flags,
                               ZZ9KMediaSessionMainResult *result)
{
  (void)ctx;
  (void)session;
  (void)flags;
  memset(result, 0, sizeof(*result));
  result->video_pts = (uint64_t)mock.frames * 3003U;
  result->flags = ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_PENDING |
                  ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN;
  return ZZ9K_STATUS_OK;
}

int zz9k_media_session_refresh(ZZ9KContext *ctx, uint32_t session,
                               ZZ9KMediaSessionMainResult *result)
{
  return zz9k_media_session_present(ctx, session, 0U, result);
}

int zz9k_media_session_status(ZZ9KContext *ctx, uint32_t session,
                              uint32_t page, uint32_t flags,
                              ZZ9KMediaSessionStatusResult *result)
{
  (void)ctx;
  (void)session;
  (void)flags;
  memset(result, 0, sizeof(*result));
  result->page = page;
  if (page == ZZ9K_MEDIA_STATUS_OUTPUT) {
    result->flags = ZZ9K_MEDIA_OUTPUT_STATUS_COMPLETE;
  } else {
    result->flags = ZZ9K_MEDIA_SUBPICTURE_STATUS_CONFIGURED;
  }
  return ZZ9K_STATUS_OK;
}

int zz9k_media_session_close(ZZ9KContext *ctx, uint32_t session,
                             uint32_t flags,
                             ZZ9KMediaSessionMainResult *result)
{
  (void)ctx;
  (void)session;
  (void)flags;
  memset(result, 0, sizeof(*result));
  return ZZ9K_STATUS_OK;
}

/* A command that was sent while the host still held input the card has not
 * taken, so the staging buffer was reused in between. */
static void mock_note_command(void)
{
  if (mock.writes != 0U && !mock.eof_seen && mock.received_length != 0U &&
      (mock.received_length % SUBPIC_CHUNK_BYTES) != 0U) {
    mock.commands_mid_input++;
  }
}

int zz9k_media_session_subpicture_config(
    ZZ9KContext *ctx, const ZZ9KMediaSubpictureConfigDesc *desc,
    ZZ9KMediaSessionMainResult *result)
{
  (void)ctx;
  if (mock.config_count < sizeof(mock.config_flags) /
                              sizeof(mock.config_flags[0])) {
    mock.config_flags[mock.config_count] = desc->flags;
  }
  mock.config_count++;
  memset(result, 0, sizeof(*result));
  return ZZ9K_STATUS_OK;
}

int zz9k_media_session_subpicture_clut(
    ZZ9KContext *ctx, const ZZ9KMediaSubpictureClutDesc *desc,
    ZZ9KMediaSessionMainResult *result)
{
  MockBlock *block = mock_find(desc->buffer_handle);

  (void)ctx;
  memset(result, 0, sizeof(*result));
  if (!block || desc->buffer_offset != 0U || block->length < 64U) {
    mock.violations++;
    return ZZ9K_STATUS_BAD_HANDLE;
  }
  mock_note_command();
  return ZZ9K_STATUS_OK;
}

int zz9k_media_session_subpicture_highlight(
    ZZ9KContext *ctx, const ZZ9KMediaSubpictureHighlightDesc *desc,
    ZZ9KMediaSessionMainResult *result)
{
  (void)ctx;
  (void)desc;
  memset(result, 0, sizeof(*result));
  return ZZ9K_STATUS_OK;
}

/* Fragments must continue the unit; one that does not drops it. Each one is
 * compared with the bytes of the unit the tool built. */
int zz9k_media_session_subpicture_unit(
    ZZ9KContext *ctx, const ZZ9KMediaSubpictureUnitDesc *desc,
    ZZ9KMediaSessionMainResult *result)
{
  MockBlock *block = mock_find(desc->buffer_handle);

  (void)ctx;
  memset(result, 0, sizeof(*result));
  if (!block || desc->buffer_offset != 0U || desc->length > block->length) {
    mock.violations++;
    return ZZ9K_STATUS_BAD_HANDLE;
  }
  mock_note_command();
  if (desc->unit_offset != 0U && desc->unit_offset != mock.unit_next) {
    mock.unit_next = 0U;
    mock.bad_requests++;
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  if (memcmp(block->memory, unit_bytes + desc->unit_offset, desc->length)
      != 0) {
    mock.unit_mismatch++;
  }
  mock.unit_next = desc->unit_offset + desc->length;
  mock.unit_fragments++;
  return ZZ9K_STATUS_OK;
}

int zz9k_media_session_subpicture_clear(
    ZZ9KContext *ctx, uint32_t session,
    ZZ9KMediaSessionMainResult *result)
{
  (void)ctx;
  (void)session;
  memset(result, 0, sizeof(*result));
  return ZZ9K_STATUS_OK;
}

/* ---- the stream and the runs ------------------------------------------- */

static const char *stream_path = "subpic_tool_test.mpg";
static uint8_t *stream;
static uint32_t stream_length;

/* An MPEG-2 program stream header, a sequence header of 160x96 and bytes that
 * never form a start code, so every offset of the stream is distinguishable. */
static int make_stream(uint32_t length)
{
  static const uint8_t head[] = {
    0x00, 0x00, 0x01, 0xba, 0x44, 0x00, 0x04, 0x00, 0x04, 0x01, 0x01, 0x89,
    0xc3, 0xf8,
    0x00, 0x00, 0x01, 0xb3, 0x0a, 0x00, 0x60, 0x14, 0xff, 0xff, 0xe0, 0x18,
    0x00, 0x00, 0x01, 0xb5, 0x14, 0x8a, 0x00, 0x01, 0x00, 0x00
  };
  FILE *file;
  uint32_t i;

  free(stream);
  stream = (uint8_t *)malloc(length);
  if (!stream) {
    return 0;
  }
  stream_length = length;
  memcpy(stream, head, sizeof(head));
  for (i = (uint32_t)sizeof(head); i < length; i++) {
    stream[i] = (uint8_t)(1U + (i * 131U + (i >> 8)) % 250U);
  }
  file = fopen(stream_path, "wb");
  if (!file || fwrite(stream, 1U, length, file) != length) {
    return 0;
  }
  fclose(file);
  return 1;
}

static int run_tool(const char *const *args, unsigned count)
{
  char *argv[16];
  unsigned i;
  int exit_code;

  argv[0] = (char *)"zz9k-subpic";
  argv[1] = (char *)stream_path;
  for (i = 0U; i < count; i++) {
    argv[2U + i] = (char *)args[i];
  }
  exit_code = subpic_tool_main((int)(2U + count), argv);
  if (getenv("SUBPIC_TOOL_TEST_LOG")) {
    fputs(log_text, stderr);
  }
  return exit_code;
}

static void check_clean_heap(void)
{
  unsigned i;

  CHECK(mock.violations == 0U);
  CHECK(mock.double_frees == 0U);
  CHECK(mock.live_now == 0U);
  for (i = 0U; i < mock.block_count; i++) {
    CHECK(mock.blocks[i].frees == 1U);
  }
}

/* A language switch after 16 pictures on a 16 KiB heap: the pictures leave
 * room for half of the 16 KiB default, and the replacement unit is sent while
 * the host still holds input the card has not taken. */
static void test_constrained_window(void)
{
  static const char *const args[] = { "-S", "language", "-c", "20", "-s",
                                      "40x24", "-x", "-p", "0" };
  ZZ9KMediaOutOptions o;
  ZZ9KMediaOutPlan plan;
  int exit_code;

  memset(&o, 0, sizeof(o));
  o.format = ZZ9K_SURFACE_FORMAT_RGB565;
  o.depth = 8U;
  o.width = 40U;
  o.height = 24U;
  o.flags = ZZ9K_MEDIA_OUTPUT_SCALE_NEAREST;
  CHECK(zz9k_mediaout_plan(&o, 160U, 96U, &plan) == ZZ9K_STATUS_OK);

  CHECK(make_stream(130000U));
  mock_reset(16384U);
  exit_code = run_tool(args, sizeof(args) / sizeof(args[0]));
  CHECK(exit_code == 0);
  /* Pictures first, then one staging buffer that is the largest of 16 KiB,
   * 8 KiB, ... that fits beside them. */
  CHECK(mock.first_alloc == plan.buffer_bytes);
  CHECK(mock.block_count == 2U);
  CHECK(mock.live_peak == 2U);
  CHECK(mock.blocks[1].length == 8192U);
  CHECK(strstr(log_text, "window 8192 bytes") != 0);
  CHECK(strstr(log_text, "-W 16384 did not fit") != 0);
  /* The card took part of what it was offered and answered BUSY, yet the
   * stream it received is the file, byte for byte. */
  CHECK(mock.partial_writes > 10U);
  CHECK(mock.busy_writes > 10U);
  CHECK(mock.frames >= 20U);
  CHECK(mock.received_length >= 20U * mock.frame_bytes);
  CHECK(mock.received_length <= stream_length);
  CHECK(memcmp(mock.received, stream, mock.received_length) == 0);
  /* The palette and unit sends in between reused the staging buffer while
   * input was pending. */
  CHECK(mock.commands_mid_input >= 1U);
  CHECK(mock.unit_fragments >= 2U);
  CHECK(mock.unit_mismatch == 0U);
  check_clean_heap();
}

/* The input loops with timeline jumps: CLEAR, a palette and a unit go out in
 * the middle of a chunk, and the next pass starts over at the file's start. */
static void test_loop_and_jump(void)
{
  static const char *const args[] = { "-S", "jump", "-c", "14", "-s",
                                      "40x24", "-x", "-p", "0" };
  uint32_t i;
  int bad = 0;

  CHECK(make_stream(20000U));
  mock_reset(16384U);
  mock.jump_a = 5U;
  mock.jump_b = 10U;
  CHECK(run_tool(args, sizeof(args) / sizeof(args[0])) == 0);
  CHECK(mock.received_length > 2U * stream_length);
  for (i = 0U; i < mock.received_length; i++) {
    if (mock.received[i] != stream[i % stream_length]) {
      bad++;
    }
  }
  CHECK(bad == 0);
  CHECK(mock.commands_mid_input >= 2U);
  CHECK(mock.unit_mismatch == 0U);
  check_clean_heap();
}

/* -W is a cap: the abort scenario goes through 4 KiB fragments, the stale
 * fragments answer BAD_REQUEST, and the unit is sent again from offset 0. */
static void test_window_cap_and_abort(void)
{
  static const char *const args[] = { "-S", "abort", "-c", "2", "-s",
                                      "40x24", "-x", "-W", "4096" };
  int exit_code;

  CHECK(make_stream(20000U));
  mock_reset(16384U);
  exit_code = run_tool(args, sizeof(args) / sizeof(args[0]));
  CHECK(exit_code == 0);
  CHECK(mock.blocks[1].length == 4096U);
  CHECK(strstr(log_text, "did not fit") == 0);
  CHECK(mock.bad_requests == 2U);
  CHECK(mock.unit_mismatch == 0U);
  /* One fragment of the aborted attempt, then the whole unit again. */
  CHECK(mock.unit_fragments ==
        1U + (ZZ9K_SUBPIC_BIG_SIZE * ZZ9K_SUBPIC_BIG_SIZE + 1024U + 4095U) /
                 4096U);
  check_clean_heap();
}

/* Pictures that leave no room for even a palette: the run stops, and both
 * buffers it allocated are freed once. */
static void test_no_room_for_stage(void)
{
  static const char *const args[] = { "-S", "language", "-c", "2", "-s",
                                      "40x24", "-x", "-p", "0" };
  ZZ9KMediaOutOptions o;
  ZZ9KMediaOutPlan plan;

  memset(&o, 0, sizeof(o));
  o.format = ZZ9K_SURFACE_FORMAT_RGB565;
  o.depth = 8U;
  o.width = 40U;
  o.height = 24U;
  o.flags = ZZ9K_MEDIA_OUTPUT_SCALE_NEAREST;
  CHECK(zz9k_mediaout_plan(&o, 160U, 96U, &plan) == ZZ9K_STATUS_OK);
  CHECK(make_stream(20000U));
  mock_reset(((plan.buffer_bytes + 15U) & ~15U) + 32U);
  CHECK(run_tool(args, sizeof(args) / sizeof(args[0])) == 1);
  CHECK(mock.block_count == 1U);
  CHECK(mock.writes == 0U);
  CHECK(strstr(log_text, "no room in the host window") != 0);
  check_clean_heap();
}

/* The forced scenario sends CONFIG twice, first with FORCED_ONLY and then
 * with no flags. -F adds filtered scaling to both and leaves the rest of the
 * flags alone; without it neither carries it. */
static void test_filter_option(void)
{
  static const char *const plain[] = { "-S", "forced", "-c", "40", "-s",
                                       "40x24", "-x", "-p", "0" };
  static const char *const filtered[] = { "-S", "forced", "-c", "40", "-s",
                                          "40x24", "-x", "-p", "0", "-F" };

  CHECK(make_stream(200000U));
  mock_reset(16384U);
  CHECK(run_tool(plain, sizeof(plain) / sizeof(plain[0])) == 0);
  CHECK(mock.config_count == 2U);
  CHECK(mock.config_flags[0] == ZZ9K_MEDIA_SUBPICTURE_FORCED_ONLY);
  CHECK(mock.config_flags[1] == 0U);
  CHECK(strstr(log_text, "flags 0x1 raster") != 0);
  check_clean_heap();

  mock_reset(16384U);
  CHECK(run_tool(filtered, sizeof(filtered) / sizeof(filtered[0])) == 0);
  CHECK(mock.config_count == 2U);
  CHECK(mock.config_flags[0] ==
        (ZZ9K_MEDIA_SUBPICTURE_FORCED_ONLY | ZZ9K_MEDIA_SUBPICTURE_FILTER));
  CHECK(mock.config_flags[1] == ZZ9K_MEDIA_SUBPICTURE_FILTER);
  CHECK(strstr(log_text, "flags 0x5 raster") != 0);
  CHECK(strstr(log_text, "flags 0x4 raster") != 0);
  check_clean_heap();
}

int main(void)
{
  test_filter_option();
  test_constrained_window();
  test_loop_and_jump();
  test_window_cap_and_abort();
  test_no_room_for_stage();
  remove(stream_path);
  free(stream);
  if (failures != 0) {
    fprintf(stderr, "%d of %d checks failed\n", failures, checks);
    return 1;
  }
  printf("subpic_tool_test: %d checks passed\n", checks);
  return 0;
}
