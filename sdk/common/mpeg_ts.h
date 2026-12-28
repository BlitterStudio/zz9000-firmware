/* MPEG Transport Stream track selection shared by ZZPlay and MPEG2.ZZM.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZZ_MPEG_TS_H
#define ZZ_MPEG_TS_H

#include <stdint.h>
#include <string.h>

struct MPEGTSProgram {
  uint16_t video; /* PID 0 belongs to the PAT and cannot carry a track. */
  uint16_t audio;
  uint16_t private_count;
};

static inline uint16_t mpeg_ts_u16(const uint8_t *p)
{
  return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline int mpeg_ts_hdmv(const uint8_t *p, uint32_t length)
{
  while (length >= 2U && 2U + p[1] <= length) {
    uint32_t bytes = 2U + p[1];

    if (p[0] == 0x05U && p[1] >= 4U && memcmp(p + 2, "HDMV", 4U) == 0)
      return 1;
    p += bytes;
    length -= bytes;
  }
  return 0;
}

/* The caller has verified the current program and CRC. Compact eligible
 * private PIDs into the consumed part of the section, two bytes per entry
 * of at least five. No extra PID table is needed on the Amiga stack. */
static inline struct MPEGTSProgram mpeg_ts_program(uint8_t *section,
                                                   uint32_t end,
                                                   uint16_t pmt_pid,
                                                   int m2ts)
{
  struct MPEGTSProgram tracks = {0, 0, 0};
  uint32_t at = 12U + (mpeg_ts_u16(section + 10U) & 0x0fffU);
  int hdmv = m2ts && at <= end && mpeg_ts_hdmv(section + 12U, at - 12U);

  while (at + 5U <= end) {
    uint8_t type = section[at];
    uint16_t pid = mpeg_ts_u16(section + at + 1U) & 0x1fffU;
    uint32_t info = mpeg_ts_u16(section + at + 3U) & 0x0fffU;

    at += 5U + info;
    if (at > end)
      break;
    if (pid == 0U || pid == 0x1fffU || pid == pmt_pid)
      continue;
    if (!tracks.video && (type == 0x01U || type == 0x02U)) {
      tracks.video = pid;
    } else if (!tracks.audio && (type == 0x03U || type == 0x04U)) {
      tracks.audio = pid;
    } else if (hdmv && type == 0x06U) {
      section[2U * tracks.private_count] = (uint8_t)(pid >> 8);
      section[2U * tracks.private_count + 1U] = (uint8_t)pid;
      tracks.private_count++;
    }
  }
  return tracks;
}

enum MPEGTSKind { MPEG_TS_UNKNOWN, MPEG_TS_VIDEO, MPEG_TS_AUDIO };

/* FFmpeg's HDMV muxer can label MPEG-1 video and MPEG audio as private
 * PES. Require the matching stream id and a complete elementary header
 * at a PES start. A short packet can try again at the next PES start. */
static inline enum MPEGTSKind mpeg_ts_private(const uint8_t *pids,
                                             uint16_t count, uint16_t pid,
                                             const uint8_t *pes, uint32_t len)
{
  uint32_t i, header, size;
  const uint8_t *es;

  for (i = 0; i < count; i++) {
    if (mpeg_ts_u16(pids + 2U * i) == pid)
      break;
  }
  if (i == count || len < 9U || pes[0] || pes[1] || pes[2] != 1U ||
      (pes[6] & 0xf0U) != 0x80U)
    return MPEG_TS_UNKNOWN;
  header = 9U + pes[8];
  size = mpeg_ts_u16(pes + 4U);
  if (size && len > size + 6U)
    len = size + 6U;
  if (len < header + 4U)
    return MPEG_TS_UNKNOWN;
  es = pes + header;
  if ((pes[3] & 0xf0U) == 0xe0U && len >= header + 12U &&
      es[0] == 0U && es[1] == 0U && es[2] == 1U && es[3] == 0xb3U &&
      (mpeg_ts_u16(es + 4U) >> 4) && (mpeg_ts_u16(es + 5U) & 0xfffU) &&
      (es[7] & 15U) >= 1U && (es[7] & 15U) <= 8U && (es[10] & 0x20U))
    return MPEG_TS_VIDEO;
  /* ADTS also starts with sync bits, but its layer bits are zero. */
  if ((pes[3] & 0xe0U) == 0xc0U && es[0] == 0xffU &&
      (es[1] & 0xe0U) == 0xe0U && (es[1] & 0x18U) != 0x08U &&
      (es[1] & 0x06U) && (es[2] & 0xf0U) != 0xf0U &&
      (es[2] & 0x0cU) != 0x0cU)
    return MPEG_TS_AUDIO;
  return MPEG_TS_UNKNOWN;
}

#endif
