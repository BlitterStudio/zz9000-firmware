/*
 * Header-only checks for the subpicture layer commands of a media session
 * (ZZ9K_OP_MEDIA_SESSION_SUBPICTURE). Each check rejects what the firmware
 * would answer BAD_REQUEST for without needing the buffers or the session
 * state, so the request builders never send a malformed command.
 *
 * Copyright (C) 2024-2026 Dimitris Panokostas / BlitterStudio
 * SPDX-License-Identifier: MIT
 */

#ifndef ZZ9K_MEDIA_SUBPICTURE_H
#define ZZ9K_MEDIA_SUBPICTURE_H

#include "zz9k/abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A 16-bit coordinate or size: the wire packs two of them into one word. */
#define ZZ9K_MEDIA_SUBPICTURE_FIELD_MAX 0xffffU

/* True for a raw 33-bit PTS or the all-ones sentinel. */
static inline int zz9k_media_subpicture_pts_valid(uint64_t pts)
{
  return pts == ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES ||
         (pts & ~ZZ9K_MEDIA_SUBPICTURE_PTS_MASK) == 0U;
}

/* Bytes of an INDEX8 unit of width x height pixels: the packed bitmap rows
 * followed by the 256-word palette. Both sizes are at most 16 bits, so the
 * result fits 32 bits. */
static inline uint32_t zz9k_media_subpicture_index8_bytes(uint32_t width,
                                                          uint32_t height)
{
  return width * height + ZZ9K_MEDIA_SUBPICTURE_INDEX8_PALETTE_BYTES;
}

/* True when a buffer handle names a buffer. */
static inline int zz9k_media_subpicture_handle_valid(uint32_t handle)
{
  return handle != 0U && handle != ZZ9K_INVALID_HANDLE;
}

static inline int zz9k_media_subpicture_check_config(
    const ZZ9KMediaSubpictureConfigDesc *desc)
{
  if (!desc || desc->session == 0U ||
      desc->source > ZZ9K_MEDIA_SUBPICTURE_SOURCE_HOST ||
      (desc->flags & ~(ZZ9K_MEDIA_SUBPICTURE_FORCED_ONLY |
                       ZZ9K_MEDIA_SUBPICTURE_HOLD_LAST |
                       ZZ9K_MEDIA_SUBPICTURE_FILTER)) != 0U ||
      desc->raster_width > ZZ9K_MEDIA_SUBPICTURE_FIELD_MAX ||
      desc->raster_height > ZZ9K_MEDIA_SUBPICTURE_FIELD_MAX ||
      (desc->raster_width == 0U) != (desc->raster_height == 0U)) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  return ZZ9K_STATUS_OK;
}

static inline int zz9k_media_subpicture_check_clut(
    const ZZ9KMediaSubpictureClutDesc *desc)
{
  if (!desc || desc->session == 0U ||
      !zz9k_media_subpicture_handle_valid(desc->buffer_handle) ||
      (desc->buffer_offset & 3U) != 0U ||
      !zz9k_media_subpicture_pts_valid(desc->start_pts)) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  return ZZ9K_STATUS_OK;
}

static inline int zz9k_media_subpicture_check_highlight(
    const ZZ9KMediaSubpictureHighlightDesc *desc)
{
  if (!desc || desc->session == 0U ||
      desc->x_start > desc->x_end ||
      desc->x_end > ZZ9K_MEDIA_SUBPICTURE_FIELD_MAX ||
      desc->y_start > desc->y_end ||
      desc->y_end > ZZ9K_MEDIA_SUBPICTURE_FIELD_MAX ||
      (desc->flags & ~ZZ9K_MEDIA_SUBPICTURE_HIGHLIGHT_OFF) != 0U ||
      !zz9k_media_subpicture_pts_valid(desc->start_pts) ||
      !zz9k_media_subpicture_pts_valid(desc->end_pts)) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  return ZZ9K_STATUS_OK;
}

/* A fragment must lie inside the unit it belongs to: a DVD_SPU unit is at
 * most ZZ9K_MEDIA_SUBPICTURE_SPU_MAX bytes, an INDEX8 unit is the size its
 * width and height imply. Whether the offset continues the previous
 * fragment is the card's to check. */
static inline int zz9k_media_subpicture_check_unit(
    const ZZ9KMediaSubpictureUnitDesc *desc)
{
  uint64_t unit_bytes;

  if (!desc || desc->session == 0U ||
      !zz9k_media_subpicture_handle_valid(desc->buffer_handle) ||
      (desc->flags & ~ZZ9K_MEDIA_SUBPICTURE_UNIT_REPLACE) != 0U ||
      !zz9k_media_subpicture_pts_valid(desc->pts) ||
      desc->length == 0U ||
      desc->length > ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  if (desc->format == ZZ9K_MEDIA_SUBPICTURE_FORMAT_DVD_SPU) {
    unit_bytes = ZZ9K_MEDIA_SUBPICTURE_SPU_MAX;
  } else if (desc->format == ZZ9K_MEDIA_SUBPICTURE_FORMAT_INDEX8) {
    if (desc->x > ZZ9K_MEDIA_SUBPICTURE_FIELD_MAX ||
        desc->y > ZZ9K_MEDIA_SUBPICTURE_FIELD_MAX ||
        desc->width == 0U || desc->width > ZZ9K_MEDIA_SUBPICTURE_FIELD_MAX ||
        desc->height == 0U ||
        desc->height > ZZ9K_MEDIA_SUBPICTURE_FIELD_MAX) {
      return ZZ9K_STATUS_BAD_REQUEST;
    }
    unit_bytes = zz9k_media_subpicture_index8_bytes(desc->width,
                                                    desc->height);
  } else {
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  if ((uint64_t)desc->unit_offset + desc->length > unit_bytes) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  return ZZ9K_STATUS_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* ZZ9K_MEDIA_SUBPICTURE_H */
