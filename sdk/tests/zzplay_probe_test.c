/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "../tools/zzplay/zzplay-formats.h"
#include "../tools/zzplay/zzplay-probe.h"
#include "../tools/zzplay/zzplay-stats.h"
#include "../tools/zzplay/zzplay-stream.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int check_file_probe(void)
{
  uint8_t split[4105];
  static const uint8_t header[12] = {
    0x00U, 0x00U, 0x01U, 0xb3U, 0x14U, 0x00U, 0xf0U, 0x13U,
    0x00U, 0x00U, 0x00U, 0x00U
  };
  FILE *file;
  ZZPlayVideoInfo info;

  memset(split, 0x55, sizeof(split));
  memcpy(split + 4093U, header, sizeof(header));
  file = tmpfile();
  if (!file) {
    return 0;
  }
  if (fwrite(split, 1U, sizeof(split), file) != sizeof(split) ||
      fflush(file) != 0) {
    fclose(file);
    return 0;
  }
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_file(file, &info) || ftell(file) != 0L ||
      info.width != 320U || info.height != 240U ||
      info.frame_rate_milli != 25000U ||
      !zzplay_video_info_supported(&info)) {
    fclose(file);
    return 0;
  }
  fclose(file);

  file = tmpfile();
  if (!file) {
    return 0;
  }
  if (fwrite(header, 1U, 7U, file) != 7U || fflush(file) != 0 ||
      zzplay_probe_file(file, &info) || ftell(file) != 0L) {
    fclose(file);
    return 0;
  }
  fclose(file);

  info.width = 1920U;
  info.height = 1088U;
  info.frame_rate_milli = 25000U;
  if (!zzplay_video_info_supported(&info)) {
    return 0;
  }
  info.width = 1088U;
  info.height = 1920U;
  if (!zzplay_video_info_supported(&info)) {
    return 0;
  }
  info.width = 1920U;
  info.height = 1089U;
  if (zzplay_video_info_supported(&info)) {
    return 0;
  }
  info.width = 15U;
  info.height = 240U;
  return !zzplay_video_info_supported(&info);
}
static int check_program_probe(void)
{
  static const uint8_t program[] = {
    0x00U, 0x00U, 0x01U, 0xbaU,
    0x55U, 0x00U, 0x00U, 0x01U, 0xe0U,
    0x55U, 0x00U, 0x00U, 0x01U, 0xc0U
  };
  ZZPlayVideoInfo info;

  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(program, sizeof(program), &info);
  return info.is_program_stream && info.has_video_pes &&
         info.has_audio_pes;
}

/* Helpers to build MPEG-2 sequence headers, extensions and PES packets. */
static size_t probe_put_seq_header(uint8_t *dst, uint32_t w, uint32_t h,
                                   uint8_t aspect_code, uint8_t rate_code)
{
  dst[0] = 0x00; dst[1] = 0x00; dst[2] = 0x01; dst[3] = 0xb3;
  dst[4] = (uint8_t)(w >> 4);
  dst[5] = (uint8_t)(((w & 0x0fU) << 4) | (h >> 8));
  dst[6] = (uint8_t)(h & 0xffU);
  dst[7] = (uint8_t)((aspect_code << 4) | rate_code);
  dst[8] = 0x00; dst[9] = 0x00; dst[10] = 0x00; dst[11] = 0x00;
  return 12U;
}

static size_t probe_put_seq_ext(uint8_t *dst)
{
  dst[0] = 0x00; dst[1] = 0x00; dst[2] = 0x01; dst[3] = 0xb5;
  dst[4] = 0x18; /* extension id 1, profile/level high nibble */
  dst[5] = 0x14; /* progressive, chroma 4:2:0 */
  dst[6] = 0x80; /* h/v size extension 0, marker */
  dst[7] = 0x00;
  dst[8] = 0x00;
  dst[9] = 0x0b;
  return 10U;
}

static size_t probe_put_seq_display_ext(uint8_t *dst, uint32_t dw, uint32_t dh)
{
  dst[0] = 0x00; dst[1] = 0x00; dst[2] = 0x01; dst[3] = 0xb5;
  dst[4] = 0x22; /* extension id 2, video_format 1, no color description */
  dst[5] = (uint8_t)(dw >> 6);
  dst[6] = (uint8_t)(((dw & 0x3fU) << 2) | 0x02 | ((dh >> 13) & 1U));
  dst[7] = (uint8_t)((dh >> 5) & 0xffU);
  dst[8] = (uint8_t)((dh & 0x1fU) << 3);
  return 9U;
}

static size_t probe_put_pes(uint8_t *dst, uint8_t stream_id,
                            const uint8_t *payload, size_t payload_len)
{
  uint16_t pes_length = (uint16_t)(3U + payload_len);

  dst[0] = 0x00; dst[1] = 0x00; dst[2] = 0x01; dst[3] = stream_id;
  dst[4] = (uint8_t)(pes_length >> 8);
  dst[5] = (uint8_t)(pes_length & 0xffU);
  dst[6] = 0x80; dst[7] = 0x00; dst[8] = 0x00;
  memcpy(dst + 9U, payload, payload_len);
  return 9U + payload_len;
}

static int check_mpeg2_program_probe(void)
{
  uint8_t buf[256];
  uint8_t payload[8];
  size_t n = 0U;
  ZZPlayVideoInfo info;

  n += probe_put_seq_header(buf + n, 720U, 576U, 3U, 3U);
  n += probe_put_seq_ext(buf + n);
  buf[n++] = 0x00; buf[n++] = 0x00; buf[n++] = 0x01; buf[n++] = 0xe0;
  memset(payload, 0x11, sizeof(payload));
  payload[0] = 0x80;
  n += probe_put_pes(buf + n, 0xbdU, payload, sizeof(payload));

  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) ||
      !info.is_mpeg2 || info.width != 720U || info.height != 576U ||
      info.frame_rate_milli != 25000U) {
    return 0;
  }
  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(buf, n, &info);
  return info.is_program_stream == 0 && info.has_video_pes &&
         info.has_audio_pes &&
         info.audio_codec == ZZPLAY_MEDIA_AUDIO_AC3;
}

static int check_mpeg1_unchanged_probe(void)
{
  uint8_t buf[256];
  uint8_t payload[8];
  size_t n = 0U;
  ZZPlayVideoInfo info;

  n += probe_put_seq_header(buf + n, 352U, 288U, 1U, 3U);
  buf[n++] = 0x00; buf[n++] = 0x00; buf[n++] = 0x01; buf[n++] = 0xba;
  buf[n++] = 0x21; /* MPEG-1 pack: marker bits 0010 */
  buf[n++] = 0x00; buf[n++] = 0x00; buf[n++] = 0x01; buf[n++] = 0xc0;
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) || info.is_mpeg2) {
    return 0;
  }
  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(buf, n, &info);
  if (!info.is_program_stream || !info.has_audio_pes || info.is_mpeg2 ||
      info.audio_codec != ZZPLAY_MEDIA_AUDIO_MP2) {
    return 0;
  }

  /* MPEG-1 video in MPEG-2 packs (VCD remuxes, DVD MPEG-1 titles): the
   * pack syntax must not mark the video MPEG-2, so MP2 audio keeps the
   * release MPEG-1 backend, while AC-3 needs the MPEG-2 one. */
  n = 0U;
  buf[n++] = 0x00; buf[n++] = 0x00; buf[n++] = 0x01; buf[n++] = 0xba;
  buf[n++] = 0x44; /* MPEG-2 pack: marker bits 01 */
  n += probe_put_seq_header(buf + n, 352U, 288U, 1U, 3U);
  buf[n++] = 0x00; buf[n++] = 0x00; buf[n++] = 0x01; buf[n++] = 0xe0;
  memset(payload, 0x11, sizeof(payload));
  n += probe_put_pes(buf + n, 0xc0U, payload, 4U);
  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(buf, n, &info);
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) || info.is_mpeg2 ||
      !info.is_program_stream ||
      info.audio_codec != ZZPLAY_MEDIA_AUDIO_MP2 ||
      zzplay_mpeg_needs_mpeg2_backend(&info, 1)) {
    return 0;
  }
  payload[0] = 0x80;
  n += probe_put_pes(buf + n, 0xbdU, payload, sizeof(payload));
  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(buf, n, &info);
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) || info.is_mpeg2 ||
      info.audio_codec != ZZPLAY_MEDIA_AUDIO_AC3 ||
      !zzplay_mpeg_needs_mpeg2_backend(&info, 1)) {
    return 0;
  }
  /* Played without audio, AC-3 needs nothing beyond MPEG-1. */
  if (zzplay_mpeg_needs_mpeg2_backend(&info, 0)) {
    return 0;
  }
  /* MPEG-2 video needs the MPEG-2 backend whatever its audio. */
  info.is_mpeg2 = 1;
  info.audio_codec = ZZPLAY_MEDIA_AUDIO_MP2;
  return zzplay_mpeg_needs_mpeg2_backend(&info, 1) &&
         zzplay_mpeg_needs_mpeg2_backend(&info, 0);
}

static int check_mpeg2_aspect_probe(void)
{
  uint8_t buf[128];
  size_t n;
  ZZPlayVideoInfo info;

  n = probe_put_seq_header(buf, 720U, 576U, 2U, 3U);
  n += probe_put_seq_ext(buf + n);
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) ||
      info.display_width != 768U || info.display_height != 576U) {
    return 0;
  }
  n = probe_put_seq_header(buf, 720U, 576U, 3U, 3U);
  n += probe_put_seq_ext(buf + n);
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) ||
      info.display_width != 1024U || info.display_height != 576U) {
    return 0;
  }
  n = probe_put_seq_header(buf, 720U, 576U, 4U, 3U);
  n += probe_put_seq_ext(buf + n);
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) ||
      info.display_width != 1272U || info.display_height != 576U) {
    return 0;
  }
  n = probe_put_seq_header(buf, 720U, 576U, 1U, 3U);
  n += probe_put_seq_ext(buf + n);
  n += probe_put_seq_display_ext(buf + n, 540U, 400U);
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) ||
      info.display_width != 720U || info.display_height != 576U) {
    return 0;
  }
  /* A sequence display extension sets the area the aspect applies to. */
  n = probe_put_seq_header(buf, 720U, 576U, 2U, 3U);
  n += probe_put_seq_ext(buf + n);
  n += probe_put_seq_display_ext(buf + n, 540U, 576U);
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) ||
      info.display_width != 1024U || info.display_height != 576U) {
    return 0;
  }
  return 1;
}

static int check_mpeg2_display_extension_regressions(void)
{
  uint8_t buf[256];
  uint8_t split[4101];
  size_t n;
  ZZPlayVideoInfo info;
  FILE *file;

  n = probe_put_seq_header(buf, 720U, 576U, 3U, 3U);
  buf[11] |= 0x02U;
  memset(buf + n, 0x55, 64U);
  buf[n + 63U] &= 0xfeU;
  n += 64U;
  n += probe_put_seq_ext(buf + n);
  n += probe_put_seq_display_ext(buf + n, 540U, 576U);
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) ||
      info.display_width != 1365U || info.display_height != 576U) {
    return 0;
  }

  n = probe_put_seq_header(buf, 720U, 576U, 3U, 3U);
  buf[11] |= 0x02U;
  memset(buf + n, 0, 64U);
  buf[n] = 0x10U;
  buf[n + 63U] |= 0x01U;
  n += 64U;
  memset(buf + n, 0x55, 64U);
  n += 64U;
  n += probe_put_seq_ext(buf + n);
  n += probe_put_seq_display_ext(buf + n, 540U, 576U);
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mpeg_sequence(buf, n, &info) ||
      info.display_width != 1365U || info.display_height != 576U) {
    return 0;
  }

  memset(split, 0x55, sizeof(split));
  n = 4096U - 12U - 10U - 4U;
  n += probe_put_seq_header(split + n, 720U, 576U, 3U, 3U);
  n += probe_put_seq_ext(split + n);
  n += probe_put_seq_display_ext(split + n, 540U, 576U);
  file = tmpfile();
  if (!file) {
    return 0;
  }
  if (fwrite(split, 1U, n, file) != n || fflush(file) != 0) {
    fclose(file);
    return 0;
  }
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_file(file, &info) ||
      info.display_width != 1365U || info.display_height != 576U) {
    fclose(file);
    return 0;
  }
  fclose(file);
  return 1;
}

static int check_mpeg2_audio_priority_probe(void)
{
  uint8_t buf[256];
  uint8_t payload[8];
  size_t n;
  ZZPlayVideoInfo info;

  /* MP2 + LPCM: MP2 wins. LPCM format byte 0x01: 16-bit 48 kHz stereo. */
  memset(payload, 0x55, sizeof(payload));
  n = probe_put_pes(buf, 0xc0U, payload, 4U);
  payload[0] = 0xa0;
  payload[5] = 0x01;
  n += probe_put_pes(buf + n, 0xbdU, payload, sizeof(payload));
  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(buf, n, &info);
  if (info.audio_codec != ZZPLAY_MEDIA_AUDIO_MP2) {
    return 0;
  }
  /* LPCM only. */
  n = probe_put_pes(buf, 0xbdU, payload, sizeof(payload));
  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(buf, n, &info);
  if (info.audio_codec != ZZPLAY_MEDIA_AUDIO_LPCM || !info.has_audio_pes) {
    return 0;
  }
  /* LPCM the firmware drops (24-bit 96 kHz, 20-bit 48 kHz, 16-bit 5.1)
   * is no audio, so playback falls back to video only. */
  {
    static const uint8_t unsupported[] = { 0x91U, 0x41U, 0x05U };
    size_t k;

    for (k = 0U; k < sizeof(unsupported); k++) {
      payload[5] = unsupported[k];
      n = probe_put_pes(buf, 0xbdU, payload, sizeof(payload));
      memset(&info, 0, sizeof(info));
      zzplay_probe_mpeg_program(buf, n, &info);
      if (info.has_audio_pes ||
          info.audio_codec != ZZPLAY_MEDIA_AUDIO_NONE) {
        return 0;
      }
    }
    payload[5] = 0x01;
  }
  /* An LPCM header the window cuts before its format byte decides
   * nothing yet. */
  n = probe_put_pes(buf, 0xbdU, payload, sizeof(payload));
  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(buf, 9U + 5U, &info);
  if (info.audio_codec != ZZPLAY_MEDIA_AUDIO_NONE) {
    return 0;
  }
  /* AC-3 + MP2 + LPCM: AC-3 wins. */
  payload[0] = 0x80;
  n = probe_put_pes(buf, 0xbdU, payload, sizeof(payload));
  n += probe_put_pes(buf + n, 0xc0U, payload, 4U);
  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(buf, n, &info);
  if (info.audio_codec != ZZPLAY_MEDIA_AUDIO_AC3) {
    return 0;
  }
  /* A probe window that ends inside an LPCM PES's MPEG-2 header: its
   * flags byte (0x84, data alignment) must not be read as an AC-3
   * substream id, or the LPCM seen once the window moves on is ignored. */
  payload[0] = 0xa0;
  n = probe_put_pes(buf, 0xbdU, payload, sizeof(payload));
  buf[6] = 0x84;
  memset(&info, 0, sizeof(info));
  zzplay_probe_mpeg_program(buf, 8U, &info);
  if (info.audio_codec != ZZPLAY_MEDIA_AUDIO_NONE) {
    return 0;
  }
  zzplay_probe_mpeg_program(buf, n, &info);
  if (info.audio_codec != ZZPLAY_MEDIA_AUDIO_LPCM) {
    return 0;
  }
  /* Video only. */
  memset(&info, 0, sizeof(info));
  n = probe_put_pes(buf, 0xe0U, payload, 4U);
  zzplay_probe_mpeg_program(buf, n, &info);
  return !info.has_audio_pes &&
         info.audio_codec == ZZPLAY_MEDIA_AUDIO_NONE;
}

static int check_mpeg2_file_probe(void)
{
  uint8_t buf[256];
  uint8_t payload[8];
  size_t n = 0U;
  ZZPlayVideoInfo info;
  FILE *file;

  /* MPEG-2 pack header (bits '01') followed by a video PES carrying the
   * sequence header + extensions, then an AC-3 PES. */
  buf[n++] = 0x00; buf[n++] = 0x00; buf[n++] = 0x01; buf[n++] = 0xba;
  buf[n++] = 0x44; buf[n++] = 0x00; buf[n++] = 0x04; buf[n++] = 0x00;
  buf[n++] = 0x04; buf[n++] = 0x01; buf[n++] = 0x00; buf[n++] = 0x89;
  buf[n++] = 0xc3; buf[n++] = 0xf8;
  {
    uint8_t video[64];
    size_t vn = 0U;

    vn += probe_put_seq_header(video + vn, 720U, 576U, 3U, 3U);
    vn += probe_put_seq_ext(video + vn);
    vn += probe_put_seq_display_ext(video + vn, 720U, 576U);
    n += probe_put_pes(buf + n, 0xe0U, video, vn);
  }
  memset(payload, 0x33, sizeof(payload));
  payload[0] = 0x81;
  n += probe_put_pes(buf + n, 0xbdU, payload, sizeof(payload));

  file = tmpfile();
  if (!file) {
    return 0;
  }
  if (fwrite(buf, 1U, n, file) != n || fflush(file) != 0) {
    fclose(file);
    return 0;
  }
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_file(file, &info)) {
    fclose(file);
    return 0;
  }
  fclose(file);
  return info.is_program_stream && info.has_video_pes &&
         info.has_audio_pes && info.is_mpeg2 &&
         info.width == 720U && info.height == 576U &&
         info.frame_rate_milli == 25000U &&
         info.audio_codec == ZZPLAY_MEDIA_AUDIO_AC3 &&
         info.display_width == 1024U && info.display_height == 576U;
}

/* A muxer may end a video PES inside the sequence header's extension run
 * and interleave other packets before the next video PES. The probe reads
 * the video payload, not the raw stream, so the extensions still count. */
static int check_mpeg2_split_pes_probe(void)
{
  static const uint8_t pack[] = {
    0x00, 0x00, 0x01, 0xba, 0x44, 0x00, 0x04, 0x00,
    0x04, 0x01, 0x00, 0x89, 0xc3, 0xf9, 0xff /* one stuffing byte */
  };
  uint8_t buf[512];
  uint8_t video[64];
  uint8_t audio[200];
  size_t n = 0U;
  size_t vn = 0U;
  ZZPlayVideoInfo info;
  FILE *file;

  vn += probe_put_seq_header(video + vn, 720U, 576U, 3U, 3U);
  vn += probe_put_seq_ext(video + vn);
  vn += probe_put_seq_display_ext(video + vn, 540U, 576U);
  memcpy(buf + n, pack, sizeof(pack));
  n += sizeof(pack);
  /* First video PES: the sequence header and the extension start code's
   * first two bytes. */
  n += probe_put_pes(buf + n, 0xe0U, video, 14U);
  memset(audio, 0x33, sizeof(audio));
  n += probe_put_pes(buf + n, 0xc0U, audio, sizeof(audio));
  memcpy(buf + n, pack, sizeof(pack));
  n += sizeof(pack);
  n += probe_put_pes(buf + n, 0xe0U, video + 14U, vn - 14U);

  file = tmpfile();
  if (!file) {
    return 0;
  }
  if (fwrite(buf, 1U, n, file) != n || fflush(file) != 0) {
    fclose(file);
    return 0;
  }
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_file(file, &info)) {
    fclose(file);
    return 0;
  }
  fclose(file);
  return info.is_program_stream && info.is_mpeg2 &&
         info.width == 720U && info.height == 576U &&
         info.audio_codec == ZZPLAY_MEDIA_AUDIO_MP2 &&
         info.display_width == 1365U && info.display_height == 576U;
}

/* A PES header may carry 255 header-data bytes. An LPCM packet whose
 * header straddles the probe's 4 KiB window edge must still be read whole
 * from the bytes carried into the next window. */
static int check_long_pes_header_across_windows(void)
{
  static uint8_t buf[8192];
  size_t n = 0U;
  size_t pad;
  size_t start;
  uint8_t video[16];
  ZZPlayVideoInfo info;
  FILE *file;

  memset(buf, 0, sizeof(buf));
  buf[n++] = 0x00; buf[n++] = 0x00; buf[n++] = 0x01; buf[n++] = 0xba;
  buf[n++] = 0x44; buf[n++] = 0x00; buf[n++] = 0x04; buf[n++] = 0x00;
  buf[n++] = 0x04; buf[n++] = 0x01; buf[n++] = 0x00; buf[n++] = 0x89;
  buf[n++] = 0xc3; buf[n++] = 0xf8;
  n += probe_put_pes(buf + n, 0xe0U, video,
                     probe_put_seq_header(video, 720U, 576U, 3U, 3U));
  /* A padding packet places the LPCM start code 230 bytes before the
   * window edge: its substream byte lands 34 bytes past it. */
  start = 4096U - 230U;
  pad = start - n - 6U;
  buf[n++] = 0x00; buf[n++] = 0x00; buf[n++] = 0x01; buf[n++] = 0xbe;
  buf[n++] = (uint8_t)(pad >> 8);
  buf[n++] = (uint8_t)(pad & 0xffU);
  memset(buf + n, 0xff, pad);
  n += pad;
  buf[n++] = 0x00; buf[n++] = 0x00; buf[n++] = 0x01; buf[n++] = 0xbd;
  buf[n++] = (uint8_t)((3U + 255U + 64U) >> 8);
  buf[n++] = (uint8_t)((3U + 255U + 64U) & 0xffU);
  buf[n++] = 0x80; buf[n++] = 0x00; buf[n++] = 255U;
  memset(buf + n, 0xff, 255U);
  n += 255U;
  memset(buf + n, 0x00, 64U);
  buf[n] = 0xa0;       /* LPCM substream */
  buf[n + 5U] = 0x01;  /* 16-bit 48 kHz stereo */
  n += 64U;

  file = tmpfile();
  if (!file) {
    return 0;
  }
  if (fwrite(buf, 1U, n, file) != n || fflush(file) != 0) {
    fclose(file);
    return 0;
  }
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_file(file, &info)) {
    fclose(file);
    return 0;
  }
  fclose(file);
  return info.has_audio_pes &&
         info.audio_codec == ZZPLAY_MEDIA_AUDIO_LPCM;
}

/* With two video streams the probe follows the first stream ID, as the
 * firmware demux does, so the second stream's MPEG-2 headers cannot
 * relabel an MPEG-1 first stream. */
static int check_second_video_stream_ignored(void)
{
  static const uint8_t pack[] = {
    0x00, 0x00, 0x01, 0xba, 0x44, 0x00, 0x04, 0x00,
    0x04, 0x01, 0x00, 0x89, 0xc3, 0xf8
  };
  uint8_t buf[256];
  uint8_t video[64];
  size_t n = 0U;
  size_t vn;
  ZZPlayVideoInfo info;
  FILE *file;

  memcpy(buf + n, pack, sizeof(pack));
  n += sizeof(pack);
  vn = probe_put_seq_header(video, 352U, 288U, 1U, 3U);
  n += probe_put_pes(buf + n, 0xe0U, video, vn);
  vn = probe_put_seq_header(video, 720U, 576U, 3U, 3U);
  vn += probe_put_seq_ext(video + vn);
  n += probe_put_pes(buf + n, 0xe1U, video, vn);

  file = tmpfile();
  if (!file) {
    return 0;
  }
  if (fwrite(buf, 1U, n, file) != n || fflush(file) != 0) {
    fclose(file);
    return 0;
  }
  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_file(file, &info)) {
    fclose(file);
    return 0;
  }
  fclose(file);
  return !info.is_mpeg2 && info.width == 352U && info.height == 288U;
}

static int check_video_window_source(void)
{
  ZZPlayVideoInfo info;
  uint32_t w;
  uint32_t h;

  memset(&info, 0, sizeof(info));
  info.width = 720U;
  info.height = 576U;
  info.display_width = 1024U;
  info.display_height = 576U;
  zzplay_video_window_source(&info, &w, &h);
  if (w != 1024U || h != 576U) {
    return 0;
  }
  /* 4:3 PAL square-pixel size: also at or above the coded frame. */
  info.display_width = 768U;
  info.display_height = 576U;
  zzplay_video_window_source(&info, &w, &h);
  if (w != 768U || h != 576U) {
    return 0;
  }
  info.display_width = 0U;
  info.display_height = 0U;
  zzplay_video_window_source(&info, &w, &h);
  return w == 720U && h == 576U;
}

static int check_mp3_probe(void)
{
  /* MPEG-1 Layer III, 128 kbps, 44.1 kHz. Channel mode is the only
   * difference between the two valid headers. */
  static const uint8_t stereo[] = {0xffU, 0xfbU, 0x90U, 0x00U};
  static const uint8_t mono[] = {0xffU, 0xfbU, 0x90U, 0xc0U};
  static const uint8_t vbr_second[] = {0xffU, 0xfbU, 0xb0U, 0x00U};
  static const uint8_t mpeg2[] = {0xffU, 0xf3U, 0x80U, 0x00U};
  static const uint8_t mpeg25[] = {0xffU, 0xe3U, 0x80U, 0xc0U};
  static const uint8_t invalid_layer[] = {0xffU, 0xfdU, 0x90U, 0x00U};
  static const uint8_t free_format[] = {0xffU, 0xfbU, 0x00U, 0x00U};
  uint8_t tagged[24];
  ZZPlayMP3Info info;

  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mp3_frame(stereo, sizeof(stereo), &info) ||
      info.sample_rate != 44100U || info.channels != 2U ||
      info.bitrate_kbps != 128U || info.frame_bytes != 417U) {
    return 0;
  }
  if (!zzplay_probe_mp3_frame(mono, sizeof(mono), &info) ||
      info.channels != 1U ||
      !zzplay_probe_mp3_frame(vbr_second, sizeof(vbr_second), &info) ||
      info.bitrate_kbps != 192U ||
      !zzplay_probe_mp3_frame(mpeg2, sizeof(mpeg2), &info) ||
      info.sample_rate != 22050U || info.mpeg_version != 2U ||
      !zzplay_probe_mp3_frame(mpeg25, sizeof(mpeg25), &info) ||
      info.sample_rate != 11025U || info.mpeg_version != 25U ||
      info.channels != 1U ||
      zzplay_probe_mp3_frame(invalid_layer, sizeof(invalid_layer), &info) ||
      zzplay_probe_mp3_frame(free_format, sizeof(free_format), &info) ||
      zzplay_probe_mp3_frame(stereo, 3U, &info)) {
    return 0;
  }

  memset(tagged, 0, sizeof(tagged));
  memcpy(tagged, "ID3\004\000\000\000\000\000\006", 10U);
  memcpy(tagged + 16U, stereo, sizeof(stereo));
  return zzplay_probe_mp3(tagged, sizeof(tagged), &info) &&
         info.sample_rate == 44100U && info.channels == 2U;
}

/* A converted stream starts with a 32 kbps Info frame; the bitrate the
 * position and format line use is the 192 kbps of the audio after it. */
static int check_mp3_info_frame(void)
{
  static const uint8_t info32[] = {0xffU, 0xfbU, 0x10U, 0x00U};
  static const uint8_t audio192[] = {0xffU, 0xfbU, 0xb0U, 0x00U};
  static uint8_t stream[104U + 626U + 4U];
  ZZPlayMP3Info info;

  memset(stream, 0, sizeof(stream));
  memcpy(stream, info32, sizeof(info32));
  memcpy(stream + 104U, audio192, sizeof(audio192));
  memcpy(stream + 104U + 626U, audio192, sizeof(audio192));
  /* Without the tag the first frame is audio and keeps its own rate. */
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.bitrate_kbps != 32U || info.frame_bytes != 104U) {
    return 0;
  }
  memcpy(stream + 4U + 32U, "Info", 4U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.bitrate_kbps != 192U || info.vbr != 0U) {
    return 0;
  }
  memcpy(stream + 4U + 32U, "Xing", 4U);
  return zzplay_probe_mp3(stream, sizeof(stream), &info) &&
         info.bitrate_kbps == 192U && info.vbr == 1U;
}

static void put_be32(uint8_t *at, uint32_t value)
{
  at[0] = (uint8_t)(value >> 24);
  at[1] = (uint8_t)(value >> 16);
  at[2] = (uint8_t)(value >> 8);
  at[3] = (uint8_t)value;
}

static void put_xing(uint8_t *at, const char *id, uint32_t flags,
                     uint32_t frames)
{
  memcpy(at, id, 4U);
  put_be32(at + 4U, flags);
  put_be32(at + 8U, frames);
}

static void put_vbri(uint8_t *at, uint8_t version, uint32_t frames)
{
  memcpy(at, "VBRI", 4U);
  at[4] = 0U;
  at[5] = version;
  put_be32(at + 14U, frames);
}

/* Xing, Info and VBRI headers give the stream's frame count, read only from
 * inside the first frame and the probed bytes. */
static int check_mp3_frame_count(void)
{
  static const uint8_t mpeg1[] = {0xffU, 0xfbU, 0x90U, 0x00U};
  static const uint8_t mpeg2_mono[] = {0xffU, 0xf3U, 0x80U, 0xc0U};
  /* MPEG-2 mono at 8 kbps and 24 kHz: a 24-byte frame. */
  static const uint8_t small[] = {0xffU, 0xf3U, 0x14U, 0xc0U};
  static uint8_t stream[417U + 4U];
  ZZPlayMP3Info info;

  memset(stream, 0, sizeof(stream));
  memcpy(stream, mpeg1, sizeof(mpeg1));
  memcpy(stream + 417U, mpeg1, sizeof(mpeg1));
  put_xing(stream + 36U, "Xing", 0x0fU, 0x01020304U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.frame_count != 0x01020304U ||
      !zzplay_probe_mp3(stream, 48U, &info) ||
      info.frame_count != 0x01020304U ||
      !zzplay_probe_mp3(stream, 47U, &info) || info.frame_count != 0U) {
    return 0;
  }
  put_xing(stream + 36U, "Info", 0x0eU, 100U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.frame_count != 0U) {
    return 0;
  }
  put_xing(stream + 36U, "Info", 1U, 0U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.frame_count != 0U) {
    return 0;
  }
  put_xing(stream + 36U, "Info", 1U, UINT32_MAX);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.frame_count != 0U) {
    return 0;
  }

  memset(stream, 0, sizeof(stream));
  memcpy(stream, mpeg2_mono, sizeof(mpeg2_mono));
  memcpy(stream + 208U, mpeg2_mono, sizeof(mpeg2_mono));
  put_xing(stream + 13U, "Info", 1U, 1000U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.frame_count != 1000U) {
    return 0;
  }

  /* VBRI sits at the same place whatever the version and channels. */
  memset(stream, 0, sizeof(stream));
  memcpy(stream, mpeg2_mono, sizeof(mpeg2_mono));
  memcpy(stream + 208U, mpeg2_mono, sizeof(mpeg2_mono));
  put_vbri(stream + 36U, 1U, 2000U);
  if (!zzplay_probe_mp3(stream, 54U, &info) || info.frame_count != 2000U ||
      !zzplay_probe_mp3(stream, 53U, &info) || info.frame_count != 0U) {
    return 0;
  }
  put_vbri(stream + 36U, 2U, 2000U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.frame_count != 0U) {
    return 0;
  }

  /* The next frame's sync byte would complete this count. */
  memset(stream, 0, sizeof(stream));
  memcpy(stream, small, sizeof(small));
  put_xing(stream + 13U, "Info", 1U, 0U);
  memcpy(stream + 24U, small, sizeof(small));
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.frame_count != 0U) {
    return 0;
  }
  memset(stream + 4U, 0, 20U);
  put_vbri(stream + 36U, 1U, 2000U);
  return zzplay_probe_mp3(stream, sizeof(stream), &info) &&
         info.frame_bytes == 24U && info.frame_count == 0U;
}

/* VBR marking, and the stream byte count of Xing and VBRI headers. */
static int check_mp3_vbr(void)
{
  static const uint8_t audio128[] = {0xffU, 0xfbU, 0x90U, 0x00U};
  static const uint8_t audio192[] = {0xffU, 0xfbU, 0xb0U, 0x00U};
  /* 192 kbps at 48 kHz: not the same stream as the 44.1 kHz frames. */
  static const uint8_t other_rate[] = {0xffU, 0xfbU, 0xb4U, 0x00U};
  static uint8_t stream[3U * 417U + 4U];
  ZZPlayMP3Info info;

  memset(stream, 0, sizeof(stream));
  memcpy(stream, audio128, sizeof(audio128));
  memcpy(stream + 417U, audio128, sizeof(audio128));
  memcpy(stream + 834U, audio128, sizeof(audio128));
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) || info.vbr != 0U) {
    return 0;
  }
  memcpy(stream + 834U, audio192, sizeof(audio192));
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) || info.vbr != 1U ||
      info.bitrate_kbps != 128U) {
    return 0;
  }
  memcpy(stream + 417U, other_rate, sizeof(other_rate));
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) || info.vbr != 0U) {
    return 0;
  }

  /* From here the frame after the tag has another bitrate. */
  memcpy(stream + 417U, audio192, sizeof(audio192));
  put_xing(stream + 36U, "Info", 3U, 100U);
  put_be32(stream + 48U, 0x01020304U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) || info.vbr != 0U ||
      info.stream_bytes != 0U) {
    return 0;
  }
  memcpy(stream + 36U, "Xing", 4U);
  if (!zzplay_probe_mp3(stream, 52U, &info) || info.vbr != 1U ||
      info.stream_bytes != 0x01020304U ||
      !zzplay_probe_mp3(stream, 51U, &info) || info.vbr != 1U ||
      info.stream_bytes != 0U) {
    return 0;
  }
  put_be32(stream + 48U, UINT32_MAX);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.stream_bytes != 0U) {
    return 0;
  }
  put_be32(stream + 48U, 5000U);
  put_xing(stream + 36U, "Xing", 3U, 0U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.stream_bytes != 0U) {
    return 0;
  }
  /* Flags without a frame count: the word after them is the byte count. */
  put_xing(stream + 36U, "Xing", 2U, 5000U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) || info.vbr != 1U ||
      info.stream_bytes != 0U) {
    return 0;
  }
  put_xing(stream + 36U, "Xing", 1U, 100U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.stream_bytes != 0U) {
    return 0;
  }

  put_vbri(stream + 36U, 1U, 100U);
  put_be32(stream + 46U, 0x01020304U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) || info.vbr != 1U ||
      info.stream_bytes != 0x01020304U) {
    return 0;
  }
  put_vbri(stream + 36U, 1U, 0U);
  if (!zzplay_probe_mp3(stream, sizeof(stream), &info) ||
      info.stream_bytes != 0U) {
    return 0;
  }
  put_vbri(stream + 36U, 2U, 100U);
  return zzplay_probe_mp3(stream, sizeof(stream), &info) && info.vbr == 0U &&
         info.stream_bytes == 0U;
}

static int check_mp3_file_probe(void)
{
  static const uint8_t header[] = {0xffU, 0xfbU, 0x90U, 0x00U};
  uint8_t frames[834];
  ZZPlayProbeInfo probe;
  FILE *file;

  memset(frames, 0, sizeof(frames));
  memcpy(frames, header, sizeof(header));
  memcpy(frames + 417U, header, sizeof(header));
  file = tmpfile();
  if (!file || fwrite(frames, 1U, sizeof(frames), file) !=
                   sizeof(frames) || fflush(file) != 0) {
    if (file) fclose(file);
    return 0;
  }
  memset(&probe, 0, sizeof(probe));
  if (!zzplay_probe_media_file(file, &probe) || ftell(file) != 0L ||
      probe.kind != ZZPLAY_MEDIA_KIND_MP3 ||
      probe.mp3.sample_rate != 44100U || probe.mp3.channels != 2U) {
    fclose(file);
    return 0;
  }
  fclose(file);
  return 1;
}

/* A native FLAC file is classified with its STREAMINFO geometry; the same
 * bytes behind an Ogg page header are not claimed. */
static int check_flac_file_probe(void)
{
  uint8_t stream[64];
  ZZPlayProbeInfo probe;
  FILE *file;
  int ok;

  memset(stream, 0, sizeof(stream));
  memcpy(stream, "fLaC", 4U);
  stream[4] = 0x80U;            /* last block, STREAMINFO */
  stream[7] = 34U;
  stream[8] = 0x10U;            /* 4096-sample blocks */
  stream[10] = 0x10U;
  stream[18] = 0x17U;           /* 96000 Hz, stereo, 24-bit */
  stream[19] = 0x70U;
  stream[20] = 0x03U;
  stream[21] = 0x70U;
  stream[23] = 0x01U;           /* 96000 samples */
  stream[24] = 0x77U;
  file = tmpfile();
  if (!file || fwrite(stream, 1U, sizeof(stream), file) != sizeof(stream) ||
      fflush(file) != 0) {
    if (file) fclose(file);
    return 0;
  }
  memset(&probe, 0, sizeof(probe));
  ok = zzplay_probe_media_file(file, &probe) && ftell(file) == 0L &&
       probe.kind == ZZPLAY_MEDIA_KIND_FLAC &&
       probe.flac.sample_rate == 96000U && probe.flac.channels == 2U &&
       probe.flac.bits_per_sample == 24U &&
       probe.flac.total_samples == 96000U;
  fclose(file);
  if (!ok) {
    return 0;
  }
  memcpy(stream, "OggS", 4U);
  file = tmpfile();
  if (!file || fwrite(stream, 1U, sizeof(stream), file) != sizeof(stream) ||
      fflush(file) != 0) {
    if (file) fclose(file);
    return 0;
  }
  ok = !zzplay_probe_media_file(file, &probe) &&
       probe.kind == ZZPLAY_MEDIA_KIND_UNSUPPORTED;
  fclose(file);
  return ok && zzplay_format_for_path("Work:a.FLAC") &&
         zzplay_format_for_path("Work:a.FLAC")->kind ==
             ZZPLAY_MEDIA_KIND_FLAC;
}

/* First page of a libvorbis (ffmpeg) stereo 44.1 kHz stream, verbatim. */
static const uint8_t vorbis_first_page[58] = {
  0x4f, 0x67, 0x67, 0x53, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x12, 0xea, 0x84, 0x19, 0x00, 0x00, 0x00, 0x00, 0xa6, 0xe9,
  0x8d, 0xe1, 0x01, 0x1e, 0x01, 0x76, 0x6f, 0x72, 0x62, 0x69, 0x73, 0x00,
  0x00, 0x00, 0x00, 0x02, 0x44, 0xac, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x80, 0xb5, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0xb8, 0x01
};

/* Appends a minimal Ogg page header (one empty segment) for `serial` with
 * the given granule position. */
static size_t put_ogg_page(uint8_t *out, uint32_t serial, uint64_t granule)
{
  int b;

  memset(out, 0, 28U);
  memcpy(out, "OggS", 4U);
  for (b = 0; b < 8; b++) {
    out[6 + b] = (uint8_t)(granule >> (8 * b));
  }
  for (b = 0; b < 4; b++) {
    out[14 + b] = (uint8_t)(serial >> (8 * b));
  }
  out[26] = 1U;
  return 28U;
}

static FILE *temp_with(const uint8_t *data, size_t length)
{
  FILE *file = tmpfile();

  if (!file || fwrite(data, 1U, length, file) != length ||
      fflush(file) != 0) {
    if (file) fclose(file);
    return 0;
  }
  return file;
}

/* An Ogg Vorbis file is classified from its identification page and its
 * duration comes from the last page of the same logical stream; Ogg Opus
 * is not claimed, and a tail holding only another stream's pages leaves
 * the duration unknown. */
static int check_vorbis_file_probe(void)
{
  uint8_t stream[256];
  ZZPlayProbeInfo probe;
  uint64_t granule = 0U;
  size_t length = sizeof(vorbis_first_page);
  FILE *file;
  int ok;

  memcpy(stream, vorbis_first_page, length);
  length += put_ogg_page(stream + length, 0x1984ea12UL, 0U);
  length += put_ogg_page(stream + length, 0x1984ea12UL, 44100U);
  length += put_ogg_page(stream + length, 0x1984ea12UL, UINT64_MAX);
  length += put_ogg_page(stream + length, 0x0badf00dUL, 99999U);
  file = temp_with(stream, length);
  if (!file) {
    return 0;
  }
  memset(&probe, 0, sizeof(probe));
  ok = zzplay_probe_media_file(file, &probe) && ftell(file) == 0L &&
       probe.kind == ZZPLAY_MEDIA_KIND_VORBIS &&
       probe.vorbis.sample_rate == 44100U && probe.vorbis.channels == 2U &&
       probe.vorbis.serial == 0x1984ea12UL &&
       probe.vorbis.nominal_bitrate == 112000U &&
       zzplay_ogg_last_granule(file, probe.vorbis.serial, &granule) &&
       granule == 44100U;
  granule = 7U;
  ok = ok && !zzplay_ogg_last_granule(file, 0x12345678UL, &granule) &&
       granule == 7U;
  fclose(file);
  if (!ok) {
    return 0;
  }
  memcpy(stream, vorbis_first_page, sizeof(vorbis_first_page));
  memcpy(stream + 28, "\x13OpusHead", 9U);
  stream[27] = 0x13U;
  file = temp_with(stream, sizeof(vorbis_first_page));
  if (!file) {
    return 0;
  }
  ok = !zzplay_probe_media_file(file, &probe) &&
       probe.kind == ZZPLAY_MEDIA_KIND_UNSUPPORTED;
  fclose(file);
  return ok && zzplay_format_for_path("Work:a.oga") &&
         zzplay_format_for_path("Work:a.oga")->kind ==
             ZZPLAY_MEDIA_KIND_VORBIS &&
         zzplay_format_for_path("Work:a.OGG") &&
         zzplay_format_for_path("Work:a.OGG")->kind ==
             ZZPLAY_MEDIA_KIND_VORBIS;
}

static int check_stats_and_transport(void)
{
  ZZPlayStatsCore stats;
  ZZPlayTransport transport;

  zzplay_stats_reset(&stats);
  zzplay_stats_record_frame(&stats, 40000U, 12000U);
  zzplay_stats_record_frame(&stats, 40000U, 10000U);
  if (stats.total_frames != 2U || stats.report_frames != 2U ||
      stats.wall_us != 80000U || stats.decode_us != 22000U ||
      stats.report_decode_us != 22000U) {
    return 0;
  }
  zzplay_stats_reset_report(&stats);
  if (stats.total_frames != 2U || stats.report_frames != 0U ||
      stats.report_decode_us != 0U) {
    return 0;
  }
  zzplay_stats_record_sync(&stats, ZZPLAY_SYNC_HOLD, 1801);
  zzplay_stats_record_sync(&stats, ZZPLAY_SYNC_PRESENT, -200);
  zzplay_stats_record_sync(&stats, ZZPLAY_SYNC_DISCARD, -4000);
  if (stats.hold_events != 1U || stats.presented_frames != 1U ||
      stats.discarded_frames != 1U || stats.late_frames != 1U ||
      stats.current_drift_pts != -4000 ||
      stats.max_abs_drift_pts != 4000U) {
    return 0;
  }
  zzplay_stats_record_profile(
      &stats, ZZPLAY_PROFILE_AUDIO_READ, 6000U);
  zzplay_stats_record_profile(
      &stats, ZZPLAY_PROFILE_AUDIO_READ, 4000U);
  zzplay_stats_record_profile(
      &stats, ZZPLAY_PROFILE_PCM_COPY, 1250U);
  zzplay_stats_record_profile(
      &stats, ZZPLAY_PROFILE_INPUT_WAIT, 7000U);
  zzplay_stats_record_profile(
      &stats, ZZPLAY_PROFILE_SDK_WRITE, 2000U);
  zzplay_stats_record_profile(
      &stats, ZZPLAY_PROFILE_AHI_SUBMIT, 3000U);
  if (stats.profile[ZZPLAY_PROFILE_AUDIO_READ].calls != 2U ||
      stats.profile[ZZPLAY_PROFILE_AUDIO_READ].elapsed_us != 10000U ||
      zzplay_stats_profile_average_us(
          &stats, ZZPLAY_PROFILE_AUDIO_READ) != 5000U ||
      stats.profile[ZZPLAY_PROFILE_INPUT_WAIT].calls != 1U ||
      stats.profile[ZZPLAY_PROFILE_SDK_WRITE].calls != 1U ||
      stats.profile[ZZPLAY_PROFILE_AHI_SUBMIT].calls != 1U ||
      zzplay_stats_profile_total_us(&stats) != 23250U) {
    return 0;
  }

  zzplay_transport_init(&transport);
  zzplay_transport_set_chunk(&transport, 8192U, 4096U, 0);
  if (zzplay_transport_write_flags(&transport) != 0U ||
      !zzplay_transport_advance(&transport, 1024U) ||
      transport.pending_offset != 9216U ||
      transport.pending_length != 3072U) {
    return 0;
  }
  zzplay_transport_set_chunk(&transport, 0U, 0U, 1);
  if (zzplay_transport_write_flags(&transport) !=
      ZZ9K_VIDEO_SESSION_WRITE_EOF) {
    return 0;
  }
  transport.eof_sent = 1;
  return zzplay_transport_write_flags(&transport) == 0U;
}
static int check_webp_probe(void)
{
  static const uint8_t webp_lossy[] = {
    0x52, 0x49, 0x46, 0x46, 0x64, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x20, 0x58, 0x00, 0x00, 0x00, 0xf0, 0x02, 0x00, 0x9d,
    0x01, 0x2a, 0x03, 0x00, 0x05, 0x00, 0x02, 0x00, 0x34, 0x25, 0xb0, 0x02
  };
  static const uint8_t webp_alpha[] = {
    0x52, 0x49, 0x46, 0x46, 0x62, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x4c, 0x55, 0x00, 0x00, 0x00, 0x2f, 0x02, 0xc0, 0x00,
    0x10, 0x57, 0x40, 0x20, 0x40, 0x91
  };
  static const uint8_t webp_anim[] = {
    0x52, 0x49, 0x46, 0x46, 0x84, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x58, 0x0a, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x05, 0x00, 0x00, 0x03, 0x00, 0x00
  };
  static const uint8_t wave_riff[] = {
    0x52, 0x49, 0x46, 0x46, 0x24, 0x00, 0x00, 0x00, 0x57, 0x41, 0x56, 0x45,
    0x66, 0x6d, 0x74, 0x20, 0x10, 0x00, 0x00, 0x00
  };
  static const uint8_t avi_riff[] = {
    0x52, 0x49, 0x46, 0x46, 0x24, 0x00, 0x00, 0x00, 0x41, 0x56, 0x49, 0x20,
    0x4c, 0x49, 0x53, 0x54, 0x10, 0x00, 0x00, 0x00
  };
  ZZPlayWebPInfo info;

  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_webp(webp_anim, sizeof(webp_anim), &info)) {
    return 0;
  }
  if (!info.is_animated || info.width != 6U || info.height != 4U) {
    return 0;
  }

  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_webp(webp_lossy, sizeof(webp_lossy), &info)) {
    return 0;
  }
  if (info.is_animated != 0 || info.width != 3U || info.height != 5U) {
    return 0;
  }

  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_webp(webp_alpha, sizeof(webp_alpha), &info)) {
    return 0;
  }
  if (info.is_animated != 0 || info.has_alpha == 0) {
    return 0;
  }

  if (zzplay_probe_webp(wave_riff, sizeof(wave_riff), &info)) {
    return 0;
  }

  if (zzplay_probe_webp(avi_riff, sizeof(avi_riff), &info)) {
    return 0;
  }

  if (zzplay_probe_webp(webp_anim, 10U, &info) ||
      zzplay_probe_webp(webp_anim, 29U, &info)) {
    return 0;
  }

  if (zzplay_probe_webp(NULL, sizeof(webp_anim), &info) ||
      zzplay_probe_webp(webp_anim, 0U, &info)) {
    return 0;
  }

  info.width = 6U;
  info.height = 4U;
  info.is_animated = 1;
  if (zzplay_webp_info_supported(&info)) return 0;
  info.width = 320U;
  info.height = 240U;
  info.is_animated = 1;
  if (!zzplay_webp_info_supported(&info)) return 0;
  /* The WebP bound is landscape 1920x1080, not the video envelope. */
  info.width = 1920U;
  info.height = 1080U;
  if (!zzplay_webp_info_supported(&info)) return 0;
  info.width = 1088U;
  info.height = 1920U;
  if (zzplay_webp_info_supported(&info)) return 0;
  info.width = 1920U;
  info.height = 1088U;
  if (zzplay_webp_info_supported(&info)) return 0;
  info.width = 320U;
  info.height = 240U;
  info.is_animated = 0;
  if (zzplay_webp_info_supported(&info)) return 0;
  if (zzplay_webp_info_supported(NULL)) return 0;

  return 1;
}

static int check_webp_file_probe(void)
{
  static const uint8_t webp_anim[] = {
    0x52, 0x49, 0x46, 0x46, 0x84, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x58, 0x0a, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x05, 0x00, 0x00, 0x03, 0x00, 0x00
  };
  static const uint8_t webp_lossy[] = {
    0x52, 0x49, 0x46, 0x46, 0x64, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
    0x56, 0x50, 0x38, 0x20, 0x58, 0x00, 0x00, 0x00, 0xf0, 0x02, 0x00, 0x9d,
    0x01, 0x2a, 0x03, 0x00, 0x05, 0x00, 0x02, 0x00, 0x34, 0x25, 0xb0, 0x02
  };
  static const uint8_t wave_riff[] = {
    0x52, 0x49, 0x46, 0x46, 0x24, 0x00, 0x00, 0x00, 0x57, 0x41, 0x56, 0x45,
    0x66, 0x6d, 0x74, 0x20, 0x10, 0x00, 0x00, 0x00
  };
  FILE *file;
  ZZPlayProbeInfo pinfo;

  file = tmpfile();
  if (!file) return 0;
  if (fwrite(webp_anim, 1U, sizeof(webp_anim), file) != sizeof(webp_anim) ||
      fflush(file) != 0 || fseek(file, 0L, SEEK_SET) != 0) {
    fclose(file);
    return 0;
  }
  memset(&pinfo, 0, sizeof(pinfo));
  if (!zzplay_probe_media_file(file, &pinfo) ||
      pinfo.kind != ZZPLAY_MEDIA_KIND_WEBP ||
      !pinfo.webp.is_animated ||
      pinfo.webp.width != 6U ||
      pinfo.webp.height != 4U ||
      ftell(file) != 0L) {
    fclose(file);
    return 0;
  }
  fclose(file);

  file = tmpfile();
  if (!file) return 0;
  if (fwrite(webp_lossy, 1U, sizeof(webp_lossy), file) != sizeof(webp_lossy) ||
      fflush(file) != 0 || fseek(file, 0L, SEEK_SET) != 0) {
    fclose(file);
    return 0;
  }
  memset(&pinfo, 0, sizeof(pinfo));
  if (zzplay_probe_media_file(file, &pinfo) ||
      pinfo.kind != ZZPLAY_MEDIA_KIND_UNSUPPORTED ||
      ftell(file) != 0L) {
    fclose(file);
    return 0;
  }
  fclose(file);

  file = tmpfile();
  if (!file) return 0;
  if (fwrite(wave_riff, 1U, sizeof(wave_riff), file) != sizeof(wave_riff) ||
      fflush(file) != 0 || fseek(file, 0L, SEEK_SET) != 0) {
    fclose(file);
    return 0;
  }
  memset(&pinfo, 0, sizeof(pinfo));
  if (zzplay_probe_media_file(file, &pinfo) ||
      pinfo.kind != ZZPLAY_MEDIA_KIND_UNSUPPORTED ||
      ftell(file) != 0L) {
    fclose(file);
    return 0;
  }
  fclose(file);

  file = tmpfile();
  if (!file) return 0;
  if (fwrite(webp_anim, 1U, 14U, file) != 14U ||
      fflush(file) != 0 || fseek(file, 0L, SEEK_SET) != 0) {
    fclose(file);
    return 0;
  }
  memset(&pinfo, 0, sizeof(pinfo));
  if (zzplay_probe_media_file(file, &pinfo) ||
      pinfo.kind != ZZPLAY_MEDIA_KIND_UNSUPPORTED ||
      ftell(file) != 0L) {
    fclose(file);
    return 0;
  }
  fclose(file);

  return 1;
}

/* ---- MPEG Transport Stream ------------------------------------------ */

typedef struct TsBuild {
  uint8_t data[8192];
  size_t len;
  uint32_t stride;
  uint8_t cc[0x2000];
} TsBuild;

typedef struct TsEs {
  uint8_t type;
  uint16_t pid;
} TsEs;

static uint32_t ts_crc32(const uint8_t *p, size_t n)
{
  uint32_t crc = 0xffffffffU;
  size_t i;
  int bit;

  for (i = 0U; i < n; i++) {
    crc ^= (uint32_t)p[i] << 24;
    for (bit = 0; bit < 8; bit++) {
      crc = (crc & 0x80000000U) != 0U ? (crc << 1) ^ 0x04c11db7U : crc << 1;
    }
  }
  return crc;
}

static void ts_put(TsBuild *b, uint32_t pid, int pusi, const uint8_t *payload,
                   size_t n)
{
  uint8_t *p = b->data + b->len;
  size_t at = 4U;

  memset(p, 0, b->stride);
  if (b->stride == 192U) {
    p[1] = 0x01U;
    p += 4;
  }
  p[0] = 0x47U;
  p[1] = (uint8_t)((pusi ? 0x40U : 0U) | (pid >> 8));
  p[2] = (uint8_t)pid;
  if (n < 184U) {
    size_t field = 183U - n;

    p[3] = (uint8_t)(0x30U | (b->cc[pid] & 15U));
    p[4] = (uint8_t)field;
    if (field != 0U) {
      memset(p + 6, 0xff, field - 1U);
    }
    at = 5U + field;
  } else {
    p[3] = (uint8_t)(0x10U | (b->cc[pid] & 15U));
  }
  b->cc[pid]++;
  memcpy(p + at, payload, n);
  b->len += b->stride;
}

static void ts_section(TsBuild *b, uint32_t pid, uint8_t *sec, size_t body)
{
  uint8_t buf[184];
  uint32_t crc;

  sec[1] = (uint8_t)(0xb0U | (((body + 4U - 3U) >> 8) & 15U));
  sec[2] = (uint8_t)(body + 4U - 3U);
  crc = ts_crc32(sec, body);
  sec[body] = (uint8_t)(crc >> 24);
  sec[body + 1U] = (uint8_t)(crc >> 16);
  sec[body + 2U] = (uint8_t)(crc >> 8);
  sec[body + 3U] = (uint8_t)crc;
  buf[0] = 0U;
  memcpy(buf + 1, sec, body + 4U);
  ts_put(b, pid, 1, buf, body + 5U);
}

/* PAT naming PMT PID 0x100 for program 1, and that PMT, its program
 * descriptors `info`. */
static void ts_psi_info(TsBuild *b, const TsEs *es, size_t n,
                        const uint8_t *info, size_t info_len)
{
  uint8_t sec[128];
  size_t at = 12U + info_len;
  size_t i;

  memset(sec, 0, sizeof(sec));
  sec[3] = 0x00U; sec[4] = 0x01U; sec[5] = 0xc1U;
  sec[8] = 0x00U; sec[9] = 0x01U; sec[10] = 0xe1U; sec[11] = 0x00U;
  ts_section(b, 0U, sec, 12U);
  memset(sec, 0, sizeof(sec));
  sec[0] = 0x02U;
  sec[3] = 0x00U; sec[4] = 0x01U; sec[5] = 0xc1U;
  sec[8] = 0xe1U; sec[9] = 0x01U; sec[10] = 0xf0U;
  sec[11] = (uint8_t)info_len;
  if (info_len != 0U) {
    memcpy(sec + 12, info, info_len);
  }
  for (i = 0U; i < n; i++) {
    sec[at++] = es[i].type;
    sec[at++] = (uint8_t)(0xe0U | (es[i].pid >> 8));
    sec[at++] = (uint8_t)es[i].pid;
    sec[at++] = 0xf0U;
    sec[at++] = 0x00U;
  }
  ts_section(b, 0x100U, sec, at);
}

static void ts_psi(TsBuild *b, const TsEs *es, size_t n)
{
  ts_psi_info(b, es, n, NULL, 0U);
}

/* A PES over packets, the first carrying `first` bytes of it. */
static void ts_pes(TsBuild *b, uint32_t pid, uint8_t stream_id,
                   const uint8_t *payload, size_t n, size_t first)
{
  uint8_t pes[512];
  size_t total = probe_put_pes(pes, stream_id, payload, n);
  size_t sent = 0U;

  while (sent < total) {
    size_t chunk = sent == 0U ? first : 184U;

    if (chunk > total - sent) {
      chunk = total - sent;
    }
    ts_put(b, pid, sent == 0U, pes + sent, chunk);
    sent += chunk;
  }
}

static size_t ts_video_payload(uint8_t *dst)
{
  size_t n = 0U;

  n += probe_put_seq_header(dst + n, 720U, 576U, 3U, 3U);
  n += probe_put_seq_ext(dst + n);
  n += probe_put_seq_display_ext(dst + n, 720U, 576U);
  return n;
}

static int ts_probe_media(const TsBuild *b, ZZPlayProbeInfo *probe)
{
  FILE *file = tmpfile();
  int ok;

  if (!file) {
    return -1;
  }
  if (fwrite(b->data, 1U, b->len, file) != b->len || fflush(file) != 0 ||
      fseek(file, 0L, SEEK_SET) != 0) {
    fclose(file);
    return -1;
  }
  memset(probe, 0, sizeof(*probe));
  ok = zzplay_probe_media_file(file, probe);
  if (ftell(file) != 0L) {
    ok = -1;
  }
  fclose(file);
  return ok;
}

static int check_transport_probe(void)
{
  static const TsEs both[] = {{0x02U, 0x101U}, {0x03U, 0x102U}};
  uint8_t video[64];
  uint8_t audio[16];
  size_t vn = ts_video_payload(video);
  TsBuild *b = (TsBuild *)calloc(1U, sizeof(*b));
  ZZPlayProbeInfo probe;
  uint32_t stride;
  size_t first;
  int ok = 1;

  if (!b) {
    return 0;
  }
  memset(audio, 0x55, sizeof(audio));
  /* Plain and M2TS; the sequence header whole in the first packet, and
   * split at every offset across the second, which must not matter. */
  for (stride = 188U; stride <= 192U; stride += 4U) {
    for (first = 9U; first <= 9U + vn; first++) {
      memset(b, 0, sizeof(*b));
      b->stride = stride;
      ts_psi(b, both, 2U);
      ts_pes(b, 0x101U, 0xe0U, video, vn, first);
      ts_pes(b, 0x102U, 0xc0U, audio, sizeof(audio), 184U);
      if (ts_probe_media(b, &probe) != 1 ||
          probe.kind != ZZPLAY_MEDIA_KIND_MPEG_TS ||
          !probe.video.is_transport_stream ||
          probe.video.is_program_stream || !probe.video.has_video_pes ||
          !probe.video.has_audio_pes || !probe.video.is_mpeg2 ||
          probe.video.width != 720U || probe.video.height != 576U ||
          probe.video.frame_rate_milli != 25000U ||
          probe.video.audio_codec != ZZPLAY_MEDIA_AUDIO_MP2 ||
          probe.video.display_width != 1024U ||
          probe.video.display_height != 576U ||
          !zzplay_video_info_supported(&probe.video)) {
        printf("transport probe: stride %u first %u failed\n",
               (unsigned)stride, (unsigned)first);
        ok = 0;
      }
    }
  }
  free(b);
  return ok;
}

static int check_transport_probe_edges(void)
{
  uint8_t video[64];
  uint8_t audio[16];
  size_t vn = ts_video_payload(video);
  TsBuild *b = (TsBuild *)calloc(1U, sizeof(*b));
  ZZPlayProbeInfo probe;
  int ok = 1;

  if (!b) {
    return 0;
  }
  memset(audio, 0x55, sizeof(audio));

  /* Video only: no audio is reported. */
  {
    static const TsEs es[] = {{0x02U, 0x101U}};

    b->stride = 188U;
    ts_psi(b, es, 1U);
    ts_pes(b, 0x101U, 0xe0U, video, vn, 184U);
    ts_pes(b, 0x102U, 0xc0U, audio, sizeof(audio), 184U);
    if (ts_probe_media(b, &probe) != 1 ||
        probe.kind != ZZPLAY_MEDIA_KIND_MPEG_TS ||
        probe.video.has_audio_pes) {
      printf("transport probe: video-only failed\n");
      ok = 0;
    }
  }
  /* Types the firmware does not demux come first; the first MPEG video
   * and audio PIDs win, not the first PES seen. */
  {
    static const TsEs es[] = {{0x1bU, 0x200U}, {0x0fU, 0x201U},
                              {0x01U, 0x101U}, {0x04U, 0x102U},
                              {0x02U, 0x103U}, {0x03U, 0x104U}};
    uint8_t other[64];
    size_t on = probe_put_seq_header(other, 320U, 240U, 3U, 3U);

    memset(b, 0, sizeof(*b));
    b->stride = 188U;
    ts_psi(b, es, 6U);
    ts_pes(b, 0x103U, 0xe0U, other, on, 184U);
    ts_pes(b, 0x200U, 0xe0U, other, on, 184U);
    ts_pes(b, 0x101U, 0xe0U, video, vn, 184U);
    /* The PMT's first audio is 0x102; audio only on the later 0x104 is not
     * followed. */
    ts_pes(b, 0x104U, 0xc0U, audio, sizeof(audio), 184U);
    if (ts_probe_media(b, &probe) != 1 ||
        probe.kind != ZZPLAY_MEDIA_KIND_MPEG_TS ||
        probe.video.width != 720U || probe.video.height != 576U ||
        probe.video.has_audio_pes) {
      printf("transport probe: PID choice failed\n");
      ok = 0;
    }
  }
  /* H.264 only: a Transport Stream, but not one the card can play. */
  {
    static const TsEs es[] = {{0x1bU, 0x101U}, {0x03U, 0x102U}};

    memset(b, 0, sizeof(*b));
    b->stride = 188U;
    ts_psi(b, es, 2U);
    ts_pes(b, 0x101U, 0xe0U, video, vn, 184U);
    ts_pes(b, 0x102U, 0xc0U, audio, sizeof(audio), 184U);
    if (ts_probe_media(b, &probe) == 1 ||
        probe.kind != ZZPLAY_MEDIA_KIND_UNSUPPORTED) {
      printf("transport probe: unsupported video accepted\n");
      ok = 0;
    }
  }
  /* A damaged PMT (bad CRC) names no PIDs. */
  {
    static const TsEs es[] = {{0x02U, 0x101U}};

    memset(b, 0, sizeof(*b));
    b->stride = 188U;
    ts_psi(b, es, 1U);
    b->data[2U * 188U - 1U] ^= 0x01U;
    ts_pes(b, 0x101U, 0xe0U, video, vn, 184U);
    if (ts_probe_media(b, &probe) == 1 ||
        probe.kind != ZZPLAY_MEDIA_KIND_UNSUPPORTED) {
      printf("transport probe: bad PMT accepted\n");
      ok = 0;
    }
  }
  /* No PAT or PMT at all. */
  {
    memset(b, 0, sizeof(*b));
    b->stride = 188U;
    ts_pes(b, 0x101U, 0xe0U, video, vn, 184U);
    ts_pes(b, 0x101U, 0xe0U, video, vn, 184U);
    ts_pes(b, 0x101U, 0xe0U, video, vn, 184U);
    if (ts_probe_media(b, &probe) == 1 ||
        probe.kind != ZZPLAY_MEDIA_KIND_UNSUPPORTED) {
      printf("transport probe: stream without PMT accepted\n");
      ok = 0;
    }
  }
  /* One sync byte is not a Transport Stream. */
  {
    memset(b->data, 0x55, sizeof(b->data));
    b->data[0] = 0x47U;
    b->len = 1024U;
    if (ts_probe_media(b, &probe) == 1 ||
        probe.kind != ZZPLAY_MEDIA_KIND_UNSUPPORTED ||
        probe.video.is_transport_stream) {
      printf("transport probe: lone sync byte accepted\n");
      ok = 0;
    }
  }
  free(b);
  return ok;
}

/* FFmpeg's -mpegts_m2ts_mode 1 lists MPEG-1 and MP2 as private data
 * (stream type 0x06) under an HDMV registration. Only that M2TS layout
 * takes its codecs from the PES payload. */
static int check_transport_probe_private(void)
{
  static const uint8_t hdmv[] = {0x05U, 0x04U, 'H', 'D', 'M', 'V'};
  TsEs es[] = {{0x06U, 0x1011U}, {0x06U, 0x1100U}};
  static const uint8_t video[] = {0x00U, 0x00U, 0x01U, 0xb3U,
                                  0x16U, 0x01U, 0x20U, 0x13U,
                                  0xffU, 0xffU, 0xe0U, 0x48U};
  static const uint8_t mp2[] = {0xffU, 0xfdU, 0x80U, 0x04U};
  static const uint8_t adts[] = {0xffU, 0xf1U, 0x50U, 0x80U};
  static const struct {
    const char *name;
    uint32_t stride;
    size_t info_len;
    uint8_t video_type;
    const uint8_t *audio;
    int playable;
    int has_audio;
  } cases[] = {
    {"HDMV MPEG-1 + MP2", 192U, sizeof(hdmv), 0x06U, mp2, 1, 1},
    {"typed video + private MP2", 192U, sizeof(hdmv), 0x01U, mp2, 1, 1},
    {"HDMV MPEG-1 + AAC", 192U, sizeof(hdmv), 0x06U, adts, 1, 0},
    {"private without HDMV", 192U, 0U, 0x06U, mp2, 0, 0},
    {"private in 188-byte TS", 188U, sizeof(hdmv), 0x06U, mp2, 0, 0}
  };
  TsBuild *b = (TsBuild *)calloc(1U, sizeof(*b));
  ZZPlayProbeInfo probe;
  size_t i;
  int ok = 1;

  if (!b) {
    return 0;
  }
  for (i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
    int result;
    int pass;

    memset(b, 0, sizeof(*b));
    b->stride = cases[i].stride;
    es[0].type = cases[i].video_type;
    ts_psi_info(b, es, 2U, hdmv, cases[i].info_len);
    ts_pes(b, 0x1011U, 0xe0U, video, sizeof(video), 184U);
    ts_pes(b, 0x1100U, 0xc0U, cases[i].audio, sizeof(mp2), 184U);
    result = ts_probe_media(b, &probe);
    if (cases[i].playable) {
      pass = result == 1 && probe.kind == ZZPLAY_MEDIA_KIND_MPEG_TS &&
             probe.video.has_video_pes && !probe.video.is_mpeg2 &&
             probe.video.width == 352U && probe.video.height == 288U &&
             probe.video.frame_rate_milli == 25000U &&
             probe.video.has_audio_pes == cases[i].has_audio &&
             (!cases[i].has_audio ||
              probe.video.audio_codec == ZZPLAY_MEDIA_AUDIO_MP2);
    } else {
      pass = result == 0 && probe.kind == ZZPLAY_MEDIA_KIND_UNSUPPORTED;
    }
    if (!pass) {
      printf("transport probe: %s failed\n", cases[i].name);
      ok = 0;
    }
  }
  free(b);
  return ok;
}


int main(void)
{
  static const uint8_t sequence[] = {
    0xaa, 0x00, 0x00, 0x01, 0xb3, 0x13, 0xe0, 0xf3, 0x13,
    0x00, 0x00, 0x00, 0x00
  };
  ZZPlayVideoInfo info;
  uint32_t accepted_total;
  uint32_t offset;
  uint32_t remaining;

  memset(&info, 0, sizeof(info));
  if (!zzplay_probe_mpeg_sequence(sequence, sizeof(sequence), &info)) {
    return 1;
  }
  if (info.width != 318U || info.height != 243U ||
      info.frame_rate_milli != 25000U) {
    return 2;
  }
  if (zzplay_probe_mpeg_sequence(sequence, 7U, &info)) {
    return 3;
  }
  if (zzplay_mpeg_frame_rate_milli(4U) != 29970U ||
      zzplay_mpeg_frame_rate_milli(9U) != 0U) {
    return 4;
  }
  if (zzplay_fps_milli(50U, 2000000U) != 25000U ||
      zzplay_fps_milli(60U, 2002002U) != 29970U ||
      zzplay_fps_milli(0U, 1000000U) != 0U ||
      zzplay_fps_milli(1U, 0U) != 0U) {
    return 5;
  }
  if (!zzplay_video_backend_available(ZZPLAY_REQUIRED_VIDEO_FLAGS) ||
      zzplay_video_backend_available(
          ZZPLAY_REQUIRED_VIDEO_FLAGS &
          ~ZZ9K_SERVICE_FLAG_VIDEO_STREAMING_INPUT)) {
    return 6;
  }
  accepted_total = 0U;
  offset = 0U;
  remaining = 65536U;
  if (!zzplay_advance_input(&offset, &remaining, &accepted_total, 16384U) ||
      offset != 16384U || remaining != 49152U ||
      accepted_total != 16384U ||
      !zzplay_advance_input(&offset, &remaining, &accepted_total, 65536U) ||
      offset != 65536U || remaining != 0U || accepted_total != 65536U) {
    return 7;
  }
  accepted_total = 4096U;
  offset = 1024U;
  remaining = 2048U;
  if (zzplay_advance_input(&offset, &remaining, &accepted_total, 6145U) ||
      offset != 1024U || remaining != 2048U || accepted_total != 4096U) {
    return 8;
  }
  if (zzplay_video_result_action(ZZ9K_VIDEO_SESSION_RESULT_HEADER_READY) !=
          ZZPLAY_VIDEO_RESULT_CONTINUE ||
      zzplay_video_result_action(ZZ9K_VIDEO_SESSION_RESULT_FRAME_READY |
                                 ZZ9K_VIDEO_SESSION_RESULT_NEED_INPUT) !=
          ZZPLAY_VIDEO_RESULT_NEED_INPUT ||
      !zzplay_video_result_has_frame(
          ZZ9K_VIDEO_SESSION_RESULT_FRAME_READY |
          ZZ9K_VIDEO_SESSION_RESULT_NEED_INPUT) ||
      zzplay_video_result_action(ZZ9K_VIDEO_SESSION_RESULT_FRAME_READY |
                                 ZZ9K_VIDEO_SESSION_RESULT_DONE) !=
          ZZPLAY_VIDEO_RESULT_DONE ||
      !zzplay_video_result_has_frame(
          ZZ9K_VIDEO_SESSION_RESULT_FRAME_READY |
          ZZ9K_VIDEO_SESSION_RESULT_DONE) ||
      zzplay_video_result_action(0U) != ZZPLAY_VIDEO_RESULT_INVALID) {
    return 9;
  }
  if (!check_file_probe()) {
    return 10;
  }
  if (!check_stats_and_transport()) {
    return 11;
  }
  if (!check_program_probe()) {
    return 12;
  }
  if (!check_mpeg2_program_probe()) {
    return 19;
  }
  if (!check_mpeg1_unchanged_probe()) {
    return 20;
  }
  if (!check_mpeg2_aspect_probe()) {
    return 21;
  }
  if (!check_mpeg2_display_extension_regressions()) {
    return 25;
  }
  if (!check_mpeg2_audio_priority_probe()) {
    return 22;
  }
  if (!check_mpeg2_file_probe()) {
    return 23;
  }
  if (!check_mpeg2_split_pes_probe()) {
    return 26;
  }
  if (!check_second_video_stream_ignored()) {
    return 27;
  }
  if (!check_long_pes_header_across_windows()) {
    return 28;
  }
  if (!check_video_window_source()) {
    return 24;
  }
  if (!check_mp3_probe()) {
    return 13;
  }
  if (!check_mp3_info_frame()) {
    return 37;
  }
  if (!check_mp3_frame_count()) {
    return 41;
  }
  if (!check_mp3_vbr()) {
    return 42;
  }
  if (!check_mp3_file_probe()) {
    return 14;
  }
  if (!check_flac_file_probe()) {
    return 17;
  }
  if (!check_vorbis_file_probe()) {
    return 18;
  }
  if (!check_webp_probe()) {
    return 15;
  }
  if (!check_webp_file_probe()) {
    return 16;
  }
  if (!check_transport_probe()) {
    return 38;
  }
  if (!check_transport_probe_edges()) {
    return 39;
  }
  if (!check_transport_probe_private()) {
    return 40;
  }
  return 0;
}
