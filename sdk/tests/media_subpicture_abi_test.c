/*
 * Media session subpicture layer: ABI constants and layout, the request
 * builders and their checks, the reply decoders and the discovery helper.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "zz9k/media_subpicture.h"
#include "zz9k/reply.h"
#include "zz9k/request.h"

static int checks;
static int failures;

#define CHECK(expr) do { \
  checks++; \
  if (!(expr)) { \
    failures++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
  } \
} while (0)

#define ALL_ONES 0xffffffffU

static const ZZ9KMediaSessionSubpicturePayload *payload_of(
    const ZZ9KRequest *request)
{
  return (const ZZ9KMediaSessionSubpicturePayload *)
      request->entry.payload.inline_data;
}

static uint32_t arg(const ZZ9KRequest *request, unsigned index)
{
  return zz9k_get_be32(payload_of(request)->arg[index]);
}

/* Every word of the payload after the session and command, for the checks
 * that a builder leaves unused words zero. */
static int args_zero_from(const ZZ9KRequest *request, unsigned first)
{
  unsigned i;

  for (i = first; i < 10U; i++) {
    if (arg(request, i) != 0U) {
      return 0;
    }
  }
  return 1;
}

static void test_constants_and_layout(void)
{
  CHECK(ZZ9K_OP_MEDIA_SESSION_SUBPICTURE == ZZ9K_SERVICE_VIDEO + 0x0fU);
  CHECK(ZZ9K_OP_MEDIA_SESSION_SUBPICTURE == 0x0b0fU);
  CHECK(ZZ9K_OP_MEDIA_SESSION_REFRESH == ZZ9K_SERVICE_VIDEO + 0x10U);
  CHECK(ZZ9K_OP_MEDIA_SESSION_REFRESH == 0x0b10U);
  CHECK(ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE == 17U);
  CHECK(ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE ==
        ZZ9K_OP_MEDIA_SESSION_REFRESH - ZZ9K_SERVICE_VIDEO + 1U);

  CHECK(sizeof(ZZ9KMediaSessionSubpicturePayload) == 48U);
  CHECK(offsetof(ZZ9KMediaSessionSubpicturePayload, session) == 0U);
  CHECK(offsetof(ZZ9KMediaSessionSubpicturePayload, command) == 4U);
  CHECK(offsetof(ZZ9KMediaSessionSubpicturePayload, arg) == 8U);
  CHECK(sizeof(((ZZ9KMediaSessionSubpicturePayload *)0)->arg) == 40U);

  CHECK(ZZ9K_MEDIA_SUBPICTURE_CMD_CONFIG == 1U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_CMD_CLUT == 2U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_CMD_HIGHLIGHT == 3U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_CMD_UNIT == 4U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_CMD_CLEAR == 5U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SOURCE_OFF == 0U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SOURCE_STREAM == 1U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SOURCE_HOST == 2U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_FORMAT_DVD_SPU == 1U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_FORMAT_INDEX8 == 2U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_FORCED_ONLY == (1U << 0));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_HOLD_LAST == (1U << 1));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_FILTER == (1U << 2));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_HIGHLIGHT_OFF == 1U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_UNIT_REPLACE == 1U);

  CHECK(ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX == 65536U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SPU_MAX == 65536U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_CLUT_ENTRIES == 16U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_INDEX8_PALETTE_BYTES == 1024U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES == ~0ULL);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_PTS_MASK == (1ULL << 33) - 1ULL);

  CHECK(ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN == (1U << 17));
  CHECK(ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP == (1U << 18));
  CHECK(ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN >
        ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_PENDING);

  CHECK(ZZ9K_MEDIA_STATUS_SUBPICTURE == 7U);
  CHECK(ZZ9K_MEDIA_STATUS_SUBPICTURE == ZZ9K_MEDIA_STATUS_OUTPUT + 1U);
  CHECK(ZZ9K_MEDIA_SUBPICTURE_STATUS_CONFIGURED == (1U << 0));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_STATUS_SHOWING == (1U << 1));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_STATUS_HIGHLIGHT == (1U << 2));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_STATUS_HELD_COPY == (1U << 3));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_STATUS_NOT_DRAWN == (1U << 4));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_STATUS_NOMEM == (1U << 5));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN == (1U << 6));

  /* sources in bits 0-1, formats in bits 8-9, flags in bits 16-18 */
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SUPPORT_SOURCE_STREAM == (1U << 0));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SUPPORT_SOURCE_HOST == (1U << 1));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORMAT_DVD_SPU == (1U << 8));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8 == (1U << 9));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORCED_ONLY == (1U << 16));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SUPPORT_HOLD_LAST == (1U << 17));
  CHECK(ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FILTER == (1U << 18));
}

static void test_discovery(void)
{
  ZZ9KServiceInfo video;

  memset(&video, 0, sizeof(video));
  video.service_id = ZZ9K_SERVICE_VIDEO;
  video.opcode_count = 15U;
  CHECK(!zz9k_video_subpicture_available(&video));
  CHECK(zz9k_video_shared_output_available(&video));
  video.opcode_count = 16U;
  CHECK(!zz9k_video_subpicture_available(&video));
  video.opcode_count = 17U;
  CHECK(zz9k_video_subpicture_available(&video));
  video.opcode_count = 40U;
  CHECK(zz9k_video_subpicture_available(&video));
  video.service_id = ZZ9K_SERVICE_AUDIO;
  CHECK(!zz9k_video_subpicture_available(&video));
  CHECK(!zz9k_video_subpicture_available(0));
}

static void test_pts_check(void)
{
  CHECK(zz9k_media_subpicture_pts_valid(0U));
  CHECK(zz9k_media_subpicture_pts_valid(ZZ9K_MEDIA_SUBPICTURE_PTS_MASK));
  CHECK(zz9k_media_subpicture_pts_valid(1ULL << 32));
  CHECK(!zz9k_media_subpicture_pts_valid(2ULL << 32));
  CHECK(!zz9k_media_subpicture_pts_valid(1ULL << 33));
  CHECK(zz9k_media_subpicture_pts_valid(ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES));
  /* hi all ones with a lo word that is not all ones is not the sentinel */
  CHECK(!zz9k_media_subpicture_pts_valid(0xffffffff00000001ULL));
  CHECK(!zz9k_media_subpicture_pts_valid(0x2ffffffffULL));
}

static void test_config(void)
{
  ZZ9KRequest request;
  ZZ9KMediaSubpictureConfigDesc desc;

  memset(&desc, 0, sizeof(desc));
  desc.session = 9U;
  desc.source = ZZ9K_MEDIA_SUBPICTURE_SOURCE_HOST;
  desc.stream_id = 0xe0U;
  desc.flags = ZZ9K_MEDIA_SUBPICTURE_FORCED_ONLY |
               ZZ9K_MEDIA_SUBPICTURE_HOLD_LAST;
  desc.raster_width = 720U;
  desc.raster_height = 576U;
  CHECK(zz9k_request_media_session_subpicture_config(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(request.entry.opcode == ZZ9K_OP_MEDIA_SESSION_SUBPICTURE);
  CHECK(request.entry.payload_len == 48U);
  CHECK(zz9k_get_be32(payload_of(&request)->session) == 9U);
  CHECK(zz9k_get_be32(payload_of(&request)->command) ==
        ZZ9K_MEDIA_SUBPICTURE_CMD_CONFIG);
  CHECK(arg(&request, 0) == ZZ9K_MEDIA_SUBPICTURE_SOURCE_HOST);
  CHECK(arg(&request, 1) == 0xe0U);
  CHECK(arg(&request, 2) == 3U);
  CHECK(arg(&request, 3) == ((720U << 16) | 576U));
  CHECK(args_zero_from(&request, 4));
  /* big-endian on the wire: session 9 */
  CHECK(request.entry.payload.inline_data[3] == 9 &&
        request.entry.payload.inline_data[0] == 0);

  /* 0 x 0 is the coded size; source off is a plain CONFIG */
  desc.source = ZZ9K_MEDIA_SUBPICTURE_SOURCE_OFF;
  desc.flags = 0U;
  desc.raster_width = 0U;
  desc.raster_height = 0U;
  CHECK(zz9k_request_media_session_subpicture_config(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(arg(&request, 0) == 0U && arg(&request, 3) == 0U);

  /* The builder passes STREAM and FILTER through; the card decides. */
  desc.source = ZZ9K_MEDIA_SUBPICTURE_SOURCE_STREAM;
  desc.flags = ZZ9K_MEDIA_SUBPICTURE_FILTER;
  CHECK(zz9k_request_media_session_subpicture_config(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(arg(&request, 0) == ZZ9K_MEDIA_SUBPICTURE_SOURCE_STREAM &&
        arg(&request, 2) == ZZ9K_MEDIA_SUBPICTURE_FILTER);

  desc.flags = 0U;
  desc.source = ZZ9K_MEDIA_SUBPICTURE_SOURCE_HOST;
  desc.session = 0U;
  CHECK(zz9k_request_media_session_subpicture_config(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.session = 9U;
  desc.source = 3U;
  CHECK(zz9k_request_media_session_subpicture_config(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.source = ZZ9K_MEDIA_SUBPICTURE_SOURCE_HOST;
  desc.flags = 1U << 3;
  CHECK(zz9k_request_media_session_subpicture_config(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.flags = 0U;
  desc.raster_width = 720U;
  desc.raster_height = 0U;
  CHECK(zz9k_request_media_session_subpicture_config(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.raster_width = 0x10000U;
  desc.raster_height = 576U;
  CHECK(zz9k_request_media_session_subpicture_config(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.raster_width = 720U;
  CHECK(zz9k_request_media_session_subpicture_config(0, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  CHECK(zz9k_request_media_session_subpicture_config(&request, 0) ==
        ZZ9K_STATUS_BAD_REQUEST);
}

static void test_clut(void)
{
  ZZ9KRequest request;
  ZZ9KMediaSubpictureClutDesc desc;

  memset(&desc, 0, sizeof(desc));
  desc.session = 9U;
  desc.buffer_handle = 0x40000001U;
  desc.buffer_offset = 64U;
  desc.start_pts = 0x1000000a0ULL;
  CHECK(zz9k_request_media_session_subpicture_clut(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(request.entry.opcode == ZZ9K_OP_MEDIA_SESSION_SUBPICTURE);
  CHECK(request.entry.payload_len == 48U);
  CHECK(zz9k_get_be32(payload_of(&request)->session) == 9U);
  CHECK(zz9k_get_be32(payload_of(&request)->command) ==
        ZZ9K_MEDIA_SUBPICTURE_CMD_CLUT);
  CHECK(arg(&request, 0) == 0x40000001U);
  CHECK(arg(&request, 1) == 64U);
  CHECK(arg(&request, 2) == 1U);       /* PTS bit 32 */
  CHECK(arg(&request, 3) == 0xa0U);
  CHECK(args_zero_from(&request, 4));

  /* "from the next picture" */
  desc.start_pts = ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES;
  CHECK(zz9k_request_media_session_subpicture_clut(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(arg(&request, 2) == ALL_ONES && arg(&request, 3) == ALL_ONES);

  desc.start_pts = 0U;
  desc.buffer_offset = 2U;
  CHECK(zz9k_request_media_session_subpicture_clut(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.buffer_offset = 66U;
  CHECK(zz9k_request_media_session_subpicture_clut(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.buffer_offset = 0U;
  CHECK(zz9k_request_media_session_subpicture_clut(&request, &desc) ==
        ZZ9K_STATUS_OK);
  desc.start_pts = 2ULL << 32;
  CHECK(zz9k_request_media_session_subpicture_clut(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.start_pts = 0U;
  desc.buffer_handle = 0U;
  CHECK(zz9k_request_media_session_subpicture_clut(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.buffer_handle = ZZ9K_INVALID_HANDLE;
  CHECK(zz9k_request_media_session_subpicture_clut(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.buffer_handle = 0x40000001U;
  desc.session = 0U;
  CHECK(zz9k_request_media_session_subpicture_clut(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
}

static void test_highlight(void)
{
  ZZ9KRequest request;
  ZZ9KMediaSubpictureHighlightDesc desc;

  memset(&desc, 0, sizeof(desc));
  desc.session = 9U;
  desc.x_start = 100U;
  desc.x_end = 300U;
  desc.y_start = 200U;
  desc.y_end = 260U;
  desc.colcon = 0x0123fedcU;
  desc.start_pts = ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES;
  desc.end_pts = 0x100000005ULL;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(request.entry.opcode == ZZ9K_OP_MEDIA_SESSION_SUBPICTURE);
  CHECK(request.entry.payload_len == 48U);
  CHECK(zz9k_get_be32(payload_of(&request)->command) ==
        ZZ9K_MEDIA_SUBPICTURE_CMD_HIGHLIGHT);
  CHECK(arg(&request, 0) == ((100U << 16) | 300U));
  CHECK(arg(&request, 1) == ((200U << 16) | 260U));
  CHECK(arg(&request, 2) == 0x0123fedcU);
  CHECK(arg(&request, 3) == ALL_ONES && arg(&request, 4) == ALL_ONES);
  CHECK(arg(&request, 5) == 1U && arg(&request, 6) == 5U);
  CHECK(arg(&request, 7) == 0U);
  CHECK(args_zero_from(&request, 8));

  /* a one-pixel rectangle and the off flag */
  desc.x_end = desc.x_start;
  desc.y_end = desc.y_start;
  desc.flags = ZZ9K_MEDIA_SUBPICTURE_HIGHLIGHT_OFF;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(arg(&request, 7) == 1U);
  desc.flags = 0U;
  desc.x_end = 300U;
  desc.y_end = 260U;

  desc.x_start = 301U;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.x_start = 100U;
  desc.y_start = 261U;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.y_start = 200U;
  desc.x_end = 0x10000U;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.x_end = 300U;
  desc.y_end = 0x10000U;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.y_end = 260U;
  desc.start_pts = 2ULL << 32;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.start_pts = 0U;
  desc.end_pts = 2ULL << 32;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.end_pts = ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_OK);
  desc.flags = 2U;
  CHECK(zz9k_request_media_session_subpicture_highlight(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
}

static ZZ9KMediaSubpictureUnitDesc spu_desc(void)
{
  ZZ9KMediaSubpictureUnitDesc desc;

  memset(&desc, 0, sizeof(desc));
  desc.session = 9U;
  desc.buffer_handle = 0x40000001U;
  desc.buffer_offset = 16U;
  desc.length = 16384U;
  desc.format = ZZ9K_MEDIA_SUBPICTURE_FORMAT_DVD_SPU;
  desc.pts = 90000U;
  desc.unit_offset = 16384U;
  desc.flags = ZZ9K_MEDIA_SUBPICTURE_UNIT_REPLACE;
  return desc;
}

static ZZ9KMediaSubpictureUnitDesc index8_desc(void)
{
  ZZ9KMediaSubpictureUnitDesc desc = spu_desc();

  desc.format = ZZ9K_MEDIA_SUBPICTURE_FORMAT_INDEX8;
  desc.x = 10U;
  desc.y = 20U;
  desc.width = 64U;
  desc.height = 32U;
  desc.length = 3072U;   /* 64 x 32 bitmap and the 1024-byte palette */
  desc.unit_offset = 0U;
  desc.flags = 0U;
  return desc;
}

static void test_unit(void)
{
  ZZ9KRequest request;
  ZZ9KMediaSubpictureUnitDesc desc = spu_desc();

  /* the second 16 KiB fragment of a DVD_SPU unit */
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(request.entry.opcode == ZZ9K_OP_MEDIA_SESSION_SUBPICTURE);
  CHECK(request.entry.payload_len == 48U);
  CHECK(zz9k_get_be32(payload_of(&request)->session) == 9U);
  CHECK(zz9k_get_be32(payload_of(&request)->command) ==
        ZZ9K_MEDIA_SUBPICTURE_CMD_UNIT);
  CHECK(arg(&request, 0) == 0x40000001U);
  CHECK(arg(&request, 1) == 16U);
  CHECK(arg(&request, 2) == 16384U);
  CHECK(arg(&request, 3) == ZZ9K_MEDIA_SUBPICTURE_FORMAT_DVD_SPU);
  CHECK(arg(&request, 4) == 0U && arg(&request, 5) == 90000U);
  CHECK(arg(&request, 6) == 0U && arg(&request, 7) == 0U);
  CHECK(arg(&request, 8) == 16384U);
  CHECK(arg(&request, 9) == 1U);

  /* the INDEX8 area words are not sent for a DVD_SPU unit */
  desc.x = 5U;
  desc.width = 7U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(arg(&request, 6) == 0U && arg(&request, 7) == 0U);

  /* a whole 64 KiB unit in one fragment fits, one byte more does not */
  desc = spu_desc();
  desc.unit_offset = 0U;
  desc.length = ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_OK);
  desc.length = ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX + 1U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.length = 0U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  /* a DVD_SPU unit is at most 64 KiB in all */
  desc.length = 2U;
  desc.unit_offset = ZZ9K_MEDIA_SUBPICTURE_SPU_MAX - 1U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.length = 1U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_OK);
  /* an offset that wraps 32 bits must not pass */
  desc.unit_offset = 0xffffffffU;
  desc.length = 2U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);

  /* INDEX8: area words and the size they imply */
  desc = index8_desc();
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(arg(&request, 3) == ZZ9K_MEDIA_SUBPICTURE_FORMAT_INDEX8);
  CHECK(arg(&request, 6) == ((10U << 16) | 20U));
  CHECK(arg(&request, 7) == ((64U << 16) | 32U));
  CHECK(arg(&request, 8) == 0U && arg(&request, 9) == 0U);
  CHECK(zz9k_media_subpicture_index8_bytes(64U, 32U) == 3072U);

  desc.length = 3073U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.length = 1024U;
  desc.unit_offset = 2048U;          /* ends exactly at the unit's end */
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_OK);
  desc.unit_offset = 2049U;          /* one byte past it */
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);

  /* a 640 x 480 unit arrives in fragments of at most 64 KiB */
  desc = index8_desc();
  desc.width = 640U;
  desc.height = 480U;
  desc.unit_offset = 4U * ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX;
  desc.length = 640U * 480U + 1024U - desc.unit_offset;
  CHECK(desc.length == 46080U);
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_OK);
  desc.length++;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.unit_offset = 0U;
  desc.length = ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX + 1U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);

  desc = index8_desc();
  desc.width = 0U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc = index8_desc();
  desc.height = 0x10000U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc = index8_desc();
  desc.x = 0x10000U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);

  desc = spu_desc();
  desc.format = 0U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.format = 3U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc = spu_desc();
  desc.flags = 2U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc = spu_desc();
  desc.pts = 2ULL << 32;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.pts = ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_OK);
  CHECK(arg(&request, 4) == ALL_ONES && arg(&request, 5) == ALL_ONES);
  desc = spu_desc();
  desc.buffer_handle = 0U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc.buffer_handle = ZZ9K_INVALID_HANDLE;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
  desc = spu_desc();
  desc.session = 0U;
  CHECK(zz9k_request_media_session_subpicture_unit(&request, &desc) ==
        ZZ9K_STATUS_BAD_REQUEST);
}

static void test_clear_and_refresh(void)
{
  ZZ9KRequest request;
  const ZZ9KMediaSessionCommandPayload *command;

  CHECK(zz9k_request_media_session_subpicture_clear(&request, 9U) ==
        ZZ9K_STATUS_OK);
  CHECK(request.entry.opcode == ZZ9K_OP_MEDIA_SESSION_SUBPICTURE);
  CHECK(request.entry.payload_len == 48U);
  CHECK(zz9k_get_be32(payload_of(&request)->session) == 9U);
  CHECK(zz9k_get_be32(payload_of(&request)->command) ==
        ZZ9K_MEDIA_SUBPICTURE_CMD_CLEAR);
  CHECK(args_zero_from(&request, 0));
  CHECK(zz9k_request_media_session_subpicture_clear(&request, 0U) ==
        ZZ9K_STATUS_BAD_REQUEST);
  CHECK(zz9k_request_media_session_subpicture_clear(0, 9U) ==
        ZZ9K_STATUS_BAD_REQUEST);

  /* REFRESH is the existing command payload with value and flags zero */
  CHECK(zz9k_request_media_session_refresh(&request, 9U) == ZZ9K_STATUS_OK);
  CHECK(request.entry.opcode == ZZ9K_OP_MEDIA_SESSION_REFRESH);
  CHECK(request.entry.payload_len == 48U);
  command = (const ZZ9KMediaSessionCommandPayload *)
      request.entry.payload.inline_data;
  CHECK(zz9k_get_be32(command->session) == 9U);
  CHECK(zz9k_get_be32(command->value_hi) == 0U &&
        zz9k_get_be32(command->value_lo) == 0U);
  CHECK(zz9k_get_be32(command->flags) == 0U);
  CHECK(zz9k_request_media_session_refresh(&request, 0U) ==
        ZZ9K_STATUS_BAD_REQUEST);
  CHECK(zz9k_request_media_session_refresh(0, 9U) == ZZ9K_STATUS_BAD_REQUEST);
  /* the generic builder knows the opcode but refuses a flag on it */
  CHECK(zz9k_request_media_session_command(
            &request, ZZ9K_OP_MEDIA_SESSION_REFRESH, 9U, 0U) ==
        ZZ9K_STATUS_OK);
  CHECK(zz9k_request_media_session_command(
            &request, ZZ9K_OP_MEDIA_SESSION_REFRESH, 9U, 1U) ==
        ZZ9K_STATUS_BAD_REQUEST);
  /* SUBPICTURE has its own payload, not the command shape */
  CHECK(zz9k_request_media_session_command(
            &request, ZZ9K_OP_MEDIA_SESSION_SUBPICTURE, 9U, 0U) ==
        ZZ9K_STATUS_BAD_REQUEST);
}

static void fill_main_reply(ZZ9KMailboxEntry *reply, uint16_t opcode,
                            uint32_t flags)
{
  memset(reply, 0, sizeof(*reply));
  reply->opcode = opcode;
  reply->status = ZZ9K_STATUS_OK;
  reply->payload_len = 48U;
  zz9k_put_be32(&reply->payload.inline_data[0], 9U);
  zz9k_put_be32(&reply->payload.inline_data[4],
                ZZ9K_MEDIA_SESSION_STATE_READY);
  zz9k_put_be32(&reply->payload.inline_data[44], flags);
}

static void test_reply_decoders(void)
{
  ZZ9KMailboxEntry reply;
  ZZ9KMediaSessionMainResult main_result;
  ZZ9KMediaSessionStatusResult status_result;
  static const uint16_t opcodes[] = {
    ZZ9K_OP_MEDIA_SESSION_DECODE, ZZ9K_OP_MEDIA_SESSION_PRESENT,
    ZZ9K_OP_MEDIA_SESSION_REFRESH, ZZ9K_OP_MEDIA_SESSION_SUBPICTURE
  };
  unsigned i;

  /* SHOWN on a PRESENT reply, with PRESENTED */
  fill_main_reply(&reply, ZZ9K_OP_MEDIA_SESSION_PRESENT,
                  ZZ9K_MEDIA_SESSION_RESULT_PRESENTED |
                      ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN);
  CHECK(zz9k_reply_media_session_main(
            &reply, ZZ9K_OP_MEDIA_SESSION_PRESENT, &main_result) ==
        ZZ9K_STATUS_OK);
  CHECK((main_result.flags & ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) !=
        0U);
  /* SHOWN on a REFRESH reply */
  fill_main_reply(&reply, ZZ9K_OP_MEDIA_SESSION_REFRESH,
                  ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN);
  CHECK(zz9k_reply_media_session_main(
            &reply, ZZ9K_OP_MEDIA_SESSION_REFRESH, &main_result) ==
        ZZ9K_STATUS_OK);
  CHECK(main_result.session == 9U &&
        (main_result.flags & ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) !=
            0U);
  /* PTS_JUMP on a DECODE reply */
  fill_main_reply(&reply, ZZ9K_OP_MEDIA_SESSION_DECODE,
                  ZZ9K_MEDIA_SESSION_RESULT_FRAME_HELD |
                      ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP);
  CHECK(zz9k_reply_media_session_main(
            &reply, ZZ9K_OP_MEDIA_SESSION_DECODE, &main_result) ==
        ZZ9K_STATUS_OK);
  CHECK((main_result.flags & ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP) !=
        0U);
  /* the SUBPICTURE reply is a main result too, BACKPRESSURE included */
  fill_main_reply(&reply, ZZ9K_OP_MEDIA_SESSION_SUBPICTURE,
                  ZZ9K_MEDIA_SESSION_RESULT_BACKPRESSURE);
  CHECK(zz9k_reply_media_session_main(
            &reply, ZZ9K_OP_MEDIA_SESSION_SUBPICTURE, &main_result) ==
        ZZ9K_STATUS_OK);
  CHECK((main_result.flags & ZZ9K_MEDIA_SESSION_RESULT_BACKPRESSURE) != 0U);

  /* the first bit above the new flags is still unknown, on every opcode */
  for (i = 0U; i < sizeof(opcodes) / sizeof(opcodes[0]); i++) {
    fill_main_reply(&reply, opcodes[i], 1U << 19);
    CHECK(zz9k_reply_media_session_main(&reply, opcodes[i], &main_result) ==
          ZZ9K_STATUS_INTERNAL_ERROR);
  }

  /* page 7 owns its flag namespace */
  memset(&reply, 0, sizeof(reply));
  reply.opcode = ZZ9K_OP_MEDIA_SESSION_STATUS;
  reply.status = ZZ9K_STATUS_OK;
  reply.payload_len = 48U;
  zz9k_put_be32(&reply.payload.inline_data[0], 9U);
  zz9k_put_be32(&reply.payload.inline_data[4], ZZ9K_MEDIA_SESSION_STATE_READY);
  zz9k_put_be32(&reply.payload.inline_data[8], ZZ9K_MEDIA_STATUS_SUBPICTURE);
  zz9k_put_be32(&reply.payload.inline_data[12],
                ZZ9K_MEDIA_SUBPICTURE_STATUS_CONFIGURED |
                    ZZ9K_MEDIA_SUBPICTURE_STATUS_SHOWING |
                    ZZ9K_MEDIA_SUBPICTURE_STATUS_HIGHLIGHT |
                    ZZ9K_MEDIA_SUBPICTURE_STATUS_HELD_COPY |
                    ZZ9K_MEDIA_SUBPICTURE_STATUS_NOT_DRAWN |
                    ZZ9K_MEDIA_SUBPICTURE_STATUS_NOMEM |
                    ZZ9K_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN);
  zz9k_put_be32(&reply.payload.inline_data[16], 5U);      /* received */
  zz9k_put_be32(&reply.payload.inline_data[20], 3U);      /* shown */
  zz9k_put_be32(&reply.payload.inline_data[24], ALL_ONES);/* PTS: none */
  zz9k_put_be32(&reply.payload.inline_data[28], ALL_ONES);
  zz9k_put_be32(&reply.payload.inline_data[32], 1234U);   /* microseconds */
  zz9k_put_be32(&reply.payload.inline_data[36], 2U);      /* dropped */
  zz9k_put_be32(&reply.payload.inline_data[40], 0U);
  zz9k_put_be32(&reply.payload.inline_data[44],
                ZZ9K_MEDIA_SUBPICTURE_SUPPORT_SOURCE_HOST |
                    ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORMAT_DVD_SPU |
                    ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8 |
                    ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORCED_ONLY |
                    ZZ9K_MEDIA_SUBPICTURE_SUPPORT_HOLD_LAST |
                    ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FILTER);
  CHECK(zz9k_reply_media_session_status(&reply, &status_result) ==
        ZZ9K_STATUS_OK);
  CHECK(status_result.page == ZZ9K_MEDIA_STATUS_SUBPICTURE);
  CHECK(status_result.flags == 0x7fU);
  CHECK(status_result.value[0] == ((5ULL << 32) | 3ULL));
  CHECK(status_result.value[1] == ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES);
  CHECK(status_result.value[2] == ((1234ULL << 32) | 2ULL));
  CHECK(status_result.value[3] == 0x70302U);

  zz9k_put_be32(&reply.payload.inline_data[12], 1U << 7);
  CHECK(zz9k_reply_media_session_status(&reply, &status_result) ==
        ZZ9K_STATUS_INTERNAL_ERROR);
  /* a session-result bit is not a page-7 bit */
  zz9k_put_be32(&reply.payload.inline_data[12],
                ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN);
  CHECK(zz9k_reply_media_session_status(&reply, &status_result) ==
        ZZ9K_STATUS_INTERNAL_ERROR);
  /* page 8 does not exist */
  zz9k_put_be32(&reply.payload.inline_data[12], 0U);
  zz9k_put_be32(&reply.payload.inline_data[8],
                ZZ9K_MEDIA_STATUS_SUBPICTURE + 1U);
  CHECK(zz9k_reply_media_session_status(&reply, &status_result) ==
        ZZ9K_STATUS_INTERNAL_ERROR);
}

static void test_status_request(void)
{
  ZZ9KRequest request;

  CHECK(zz9k_request_media_session_status(&request, 9U,
                                          ZZ9K_MEDIA_STATUS_SUBPICTURE, 0U) ==
        ZZ9K_STATUS_OK);
  CHECK(zz9k_get_be32(((const ZZ9KMediaSessionStatusPayload *)
                       request.entry.payload.inline_data)->page) == 7U);
  CHECK(zz9k_request_media_session_status(
            &request, 9U, ZZ9K_MEDIA_STATUS_SUBPICTURE + 1U, 0U) ==
        ZZ9K_STATUS_BAD_REQUEST);
}

int main(void)
{
  test_constants_and_layout();
  test_discovery();
  test_pts_check();
  test_config();
  test_clut();
  test_highlight();
  test_unit();
  test_clear_and_refresh();
  test_reply_decoders();
  test_status_request();
  if (failures != 0) {
    printf("media_subpicture_abi_test: %d failure(s) of %d checks\n",
           failures, checks);
    return 1;
  }
  printf("media_subpicture_abi_test: %d checks passed\n", checks);
  return 0;
}
