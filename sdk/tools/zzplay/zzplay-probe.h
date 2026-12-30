/* MPEG sequence-header and input-file probing for zzplay.
 * SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef ZZPLAY_PROBE_H
#define ZZPLAY_PROBE_H

#include "zzplay-webm.h"
#include "zzplay-audio.h"

#include <stddef.h>
#include <stdint.h>
#include "zzplay-sys.h"

/* Video (MPEG, WebM): a 1920-pixel long side and 1920x1088 pixels, either
 * orientation. Animated WebP keeps its own landscape 1920x1080 bound. */
#define ZZPLAY_MAX_SIDE 1920U
#define ZZPLAY_MAX_PIXELS (1920U * 1088U)
#define ZZPLAY_WEBP_MAX_WIDTH 1920U
#define ZZPLAY_WEBP_MAX_HEIGHT 1080U

typedef struct ZZPlayVideoInfo {
  uint32_t width;
  uint32_t height;
  uint32_t frame_rate_milli;
  int is_program_stream;
  /* An MPEG Transport Stream (188-byte packets, or 192 with a timestamp
   * in front: M2TS). has_video_pes and has_audio_pes then describe the
   * video and MPEG audio PIDs its PMT names. */
  int is_transport_stream;
  int has_video_pes;
  int has_audio_pes;
  int is_mpeg2;
  int has_sequence_display_extension;
  uint32_t display_width;
  uint32_t display_height;
  ZZPlayMediaAudio audio_codec;
} ZZPlayVideoInfo;

typedef struct ZZPlayMP3Info {
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t bitrate_kbps;
  uint32_t frame_bytes;
  /* Frames the stream declares in a Xing, Info or VBRI header; 0 when
   * unknown. Only zzplay_probe_mp3() reads it. */
  uint32_t frame_count;
  /* MPEG stream bytes a Xing or VBRI header declares along with its frame
   * count; 0 when unknown. Only zzplay_probe_mp3() reads it. */
  uint32_t stream_bytes;
  uint8_t mpeg_version;
  /* Variable bitrate: a Xing or VBRI header says so, or the frames of an
   * untagged stream differ. Only zzplay_probe_mp3() sets it. */
  uint8_t vbr;
} ZZPlayMP3Info;

typedef struct ZZPlayFLACInfo {
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t bits_per_sample;
  uint64_t total_samples; /* 0 when STREAMINFO leaves it unknown */
  uint32_t max_block_size; /* samples per channel in the largest block */
  uint32_t max_frame_bytes; /* largest compressed frame (bound if unknown) */
} ZZPlayFLACInfo;

typedef struct ZZPlayVorbisInfo {
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t serial;          /* logical stream of the identification page */
  uint32_t nominal_bitrate; /* bits per second; 0 when unset */
  uint32_t max_block_samples; /* long-window size */
} ZZPlayVorbisInfo;

typedef struct ZZPlayWebPInfo {
  uint32_t width;
  uint32_t height;
  uint32_t format;
  int is_animated;
  int has_alpha;
} ZZPlayWebPInfo;

typedef enum ZZPlayMediaKind {
  ZZPLAY_MEDIA_KIND_UNSUPPORTED = 0,
  ZZPLAY_MEDIA_KIND_MPEG_PS,
  ZZPLAY_MEDIA_KIND_MP3,
  ZZPLAY_MEDIA_KIND_WEBP,
  ZZPLAY_MEDIA_KIND_FLAC,
  ZZPLAY_MEDIA_KIND_VORBIS,
  ZZPLAY_MEDIA_KIND_WEBM,
  ZZPLAY_MEDIA_KIND_MPEG_TS
} ZZPlayMediaKind;

typedef struct ZZPlayProbeInfo {
  ZZPlayMediaKind kind;
  ZZPlayVideoInfo video;
  ZZPlayMP3Info mp3;
  ZZPlayWebPInfo webp;
  ZZPlayFLACInfo flac;
  ZZPlayVorbisInfo vorbis;
  ZZPlayWebMInfo webm;
  /* A network source that starts like video (WebM, WebP, an MPEG Program
   * Stream or Transport Stream). Video plays only from files, so kind
   * stays UNSUPPORTED. */
  int network_video;
} ZZPlayProbeInfo;

uint32_t zzplay_mpeg_frame_rate_milli(uint8_t code);
int zzplay_probe_mpeg_sequence(const uint8_t *data,
                               size_t length,
                               ZZPlayVideoInfo *info);
void zzplay_probe_mpeg_program(const uint8_t *data,
                               size_t length,
                               ZZPlayVideoInfo *info);
/* Whether a probed Program Stream needs the MPEG-2 backend: MPEG-2 video,
 * or AC-3/LPCM audio that will be decoded. */
int zzplay_mpeg_needs_mpeg2_backend(const ZZPlayVideoInfo *info,
                                    int audio_decoded);
int zzplay_probe_file(ZZPlayFile *file, ZZPlayVideoInfo *info);
void zzplay_video_window_source(const ZZPlayVideoInfo *info,
                                uint32_t *width, uint32_t *height);
int zzplay_probe_mp3_frame(const uint8_t *data,
                           size_t length,
                           ZZPlayMP3Info *info);
int zzplay_probe_mp3(const uint8_t *data,
                     size_t length,
                     ZZPlayMP3Info *info);
int zzplay_probe_media_file(ZZPlayFile *file, ZZPlayProbeInfo *info);
int zzplay_video_info_supported(const ZZPlayVideoInfo *info);
int zzplay_probe_webp(const uint8_t *data,
                      size_t length,
                      ZZPlayWebPInfo *info);
int zzplay_webp_info_supported(const ZZPlayWebPInfo *info);
/* The granule position of the last Ogg page of logical stream `serial`
 * found in the final 64 KiB of `file` (for Vorbis, the stream's sample
 * count). Returns 0 when no such page is there, as with a chained file
 * whose last link has another serial. The file position is not restored. */
int zzplay_ogg_last_granule(ZZPlayFile *file, uint32_t serial, uint64_t *granule);
#endif /* ZZPLAY_PROBE_H */
