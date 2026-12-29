/* Shared accelerated MP3 streaming/backpressure calculations.
 * SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef ZZPLAY_MP3_TRANSPORT_H
#define ZZPLAY_MP3_TRANSPORT_H

#include <stdint.h>

#define ZZPLAY_MP3_INPUT_CAPACITY (128UL * 1024UL)
#define ZZPLAY_MP3_FEED_MAX_BYTES (64UL * 1024UL)
#define ZZPLAY_MP3_FEED_MIN_BYTES (4UL * 1024UL)
#define ZZPLAY_MP3_DEFAULT_PCM_CAPACITY (256UL * 1024UL)

uint32_t zzplay_mp3_pcm_ack_batch_bytes(uint32_t pcm_capacity);
int zzplay_mp3_pcm_ack_due(uint32_t pending_ack,
                           uint32_t pcm_capacity,
                           int force);
int zzplay_mp3_pcm_read_due(uint32_t pending_ack,
                            uint32_t pcm_capacity,
                            int force);
uint32_t zzplay_mp3_ahi_period_frames(uint32_t sample_rate,
                                      uint32_t buffer_count);
uint32_t zzplay_mp3_decode_quantum_bytes(uint32_t requested,
                                         uint32_t pcm_capacity);
uint32_t zzplay_mp3_feed_chunk_bytes(uint32_t requested,
                                     uint32_t decode_quantum);
uint32_t zzplay_mp3_ring_advance(uint32_t offset,
                                 uint32_t bytes,
                                 uint32_t capacity);
uint32_t zzplay_mp3_input_buffered(uint32_t bytes_fed,
                                   uint32_t bytes_consumed);
int zzplay_mp3_input_room_low(uint32_t bytes_fed,
                              uint32_t bytes_consumed,
                              uint32_t capacity,
                              uint32_t next_feed_bytes);

/* Whether `unsent_bytes` of decoded PCM, less than one AHI period, must go
 * to AHI before a forced Read under backpressure. It must only when the
 * ring, after that Read returns everything AHI took, cannot hold one more
 * `unit_bytes` decoder unit; otherwise the decoder can still progress and
 * the remainder waits to fill a whole period. */
int zzplay_mp3_partial_flush_due(uint32_t unsent_bytes,
                                 uint32_t capacity,
                                 uint32_t unit_bytes);

struct ZZPlayMP3Info;

/* Prefer the declared frame count. Without it, estimate from the audio
 * payload (excluding ID3 tags) and the probed bitrate. */
uint32_t zzplay_mp3_duration_ms(uint64_t audio_bytes,
                                const struct ZZPlayMP3Info *info);

/* Zero means to show just "VBR", not the first frame's bitrate. */
uint32_t zzplay_mp3_display_kbps(uint64_t audio_bytes,
                                 const struct ZZPlayMP3Info *info);

/* Presented PCM frames to a bounded millisecond position. */
uint32_t zzplay_mp3_presented_ms(uint64_t frames, uint32_t sample_rate,
                                 uint32_t base_ms);

/* Byte offset to restart a CBR pass at `target_ms`, proportionally inside
 * the audio range [audio_start, audio_end] of a `total_ms` stream. Always
 * clamped into that range: target 0 restarts, a target at or past the end
 * returns audio_end, and a degenerate range (unknown duration, tag-only
 * file) restarts at audio_start. The decoder resyncs on the next frame
 * header at the returned offset. */
uint64_t zzplay_mp3_seek_offset(uint64_t audio_start,
                                uint64_t audio_end,
                                uint64_t total_ms,
                                uint64_t target_ms);

#endif /* ZZPLAY_MP3_TRANSPORT_H */
