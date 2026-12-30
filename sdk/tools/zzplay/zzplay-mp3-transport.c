/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "zzplay-mp3-transport.h"
#include "zzplay-probe.h"

uint32_t zzplay_mp3_pcm_ack_batch_bytes(uint32_t pcm_capacity)
{
  if (pcm_capacity < 2U) {
    return 0U;
  }
  if (pcm_capacity < ZZPLAY_MP3_DEFAULT_PCM_CAPACITY) {
    return (pcm_capacity / 2U) & ~1UL;
  }
  return 192UL * 1024UL;
}

int zzplay_mp3_pcm_ack_due(uint32_t pending_ack,
                           uint32_t pcm_capacity,
                           int force)
{
  if (pending_ack == 0U) {
    return 0;
  }
  return force || pending_ack >=
                      zzplay_mp3_pcm_ack_batch_bytes(pcm_capacity);
}

/* Batching decides when PCM credit is worth returning, but a forced read is
 * also the client's only way to make a backpressured firmware consume
 * compressed input: it skips decoding on the rejected feed, so nothing moves
 * until a read arrives. Send that read even with no credit pending. */
int zzplay_mp3_pcm_read_due(uint32_t pending_ack,
                            uint32_t pcm_capacity,
                            int force)
{
  return force || zzplay_mp3_pcm_ack_due(pending_ack, pcm_capacity, 0);
}

/* The accelerated AHI pass hands PCM to AHI from the thread that waits out
 * each synchronous decode call and copies PCM back across the bus. A local
 * file is read ahead by a child process (zzplay-reader.c), but a network
 * source is still read on this thread. None of that services AHI, so
 * whatever is already queued is the only thing covering those stalls, and
 * the queue has to outlast the longest of them rather than the average.
 * 400 ms across the buffers is double what the hardware-qualified MPEG/AHI
 * path queues, which is the right side to err on: the only cost is start-up
 * latency and a little MEMF_PUBLIC, and standalone MP3 has no interactive
 * control surface to make that latency visible. */
#define ZZPLAY_MP3_AHI_QUEUE_MS 400U

uint32_t zzplay_mp3_ahi_period_frames(uint32_t sample_rate,
                                      uint32_t buffer_count)
{
  uint32_t frames;

  if (sample_rate == 0U || buffer_count == 0U) {
    return 0U;
  }
  frames = (uint32_t)(((uint64_t)sample_rate * ZZPLAY_MP3_AHI_QUEUE_MS) /
                      (1000U * (uint64_t)buffer_count));
  return frames != 0U ? frames : 1U;
}

uint32_t zzplay_mp3_decode_quantum_bytes(uint32_t requested,
                                         uint32_t pcm_capacity)
{
  uint32_t quantum;

  if (pcm_capacity < 2U || requested == 0U) {
    return 0U;
  }
  quantum = requested & ~1UL;
  return quantum != 0U && quantum < pcm_capacity ? quantum : 0U;
}

uint32_t zzplay_mp3_feed_chunk_bytes(uint32_t requested,
                                     uint32_t decode_quantum)
{
  uint32_t chunk;

  if (requested != 0U) {
    chunk = requested & ~1UL;
  } else if (decode_quantum == 0U) {
    chunk = ZZPLAY_MP3_FEED_MAX_BYTES;
  } else {
    chunk = (decode_quantum / 4U) & ~1UL;
    if (chunk < ZZPLAY_MP3_FEED_MIN_BYTES) {
      chunk = ZZPLAY_MP3_FEED_MIN_BYTES;
    }
  }
  return chunk != 0U && chunk <= ZZPLAY_MP3_FEED_MAX_BYTES
             ? chunk
             : 0U;
}

uint32_t zzplay_mp3_ring_advance(uint32_t offset,
                                 uint32_t bytes,
                                 uint32_t capacity)
{
  if (capacity == 0U) {
    return offset;
  }
  bytes %= capacity;
  if (bytes >= capacity - offset) {
    return bytes - (capacity - offset);
  }
  return offset + bytes;
}

uint32_t zzplay_mp3_input_buffered(uint32_t bytes_fed,
                                   uint32_t bytes_consumed)
{
  return bytes_consumed >= bytes_fed
             ? 0U
             : bytes_fed - bytes_consumed;
}

int zzplay_mp3_input_room_low(uint32_t bytes_fed,
                              uint32_t bytes_consumed,
                              uint32_t capacity,
                              uint32_t next_feed_bytes)
{
  uint32_t buffered;

  if (capacity == 0U || next_feed_bytes == 0U ||
      next_feed_bytes > capacity) {
    return 0;
  }
  buffered = zzplay_mp3_input_buffered(bytes_fed, bytes_consumed);
  return buffered > capacity - next_feed_bytes;
}

int zzplay_mp3_partial_flush_due(uint32_t unsent_bytes,
                                 uint32_t capacity,
                                 uint32_t unit_bytes)
{
  if (unsent_bytes == 0U) {
    return 0;
  }
  return unsent_bytes >= capacity || capacity - unsent_bytes < unit_bytes;
}

static uint64_t zzplay_mp3_samples(const ZZPlayMP3Info *info)
{
  return (uint64_t)info->frame_count *
         (info->mpeg_version == 1U ? 1152U : 576U);
}

uint32_t zzplay_mp3_display_kbps(uint64_t audio_bytes,
                                 const ZZPlayMP3Info *info)
{
  uint64_t denominator;
  uint64_t kbps;

  if (!info->vbr) {
    return info->bitrate_kbps;
  }
  if (!info->frame_count) {
    return 0U;
  }
  /* The header can supply the size even on a non-seekable stream. */
  if (info->stream_bytes) {
    audio_bytes = info->stream_bytes;
  }
  if (!audio_bytes || audio_bytes > UINT32_MAX) {
    return 0U;
  }
  /* Round once, without truncating the duration to milliseconds. */
  denominator = zzplay_mp3_samples(info) * 1000U;
  kbps = (audio_bytes * 8U * info->sample_rate + denominator / 2U) /
         denominator;
  if (info->mpeg_version == 1U ? (kbps < 32U || kbps > 320U)
                               : (kbps < 8U || kbps > 160U)) {
    return 0U;
  }
  return (uint32_t)kbps;
}

uint32_t zzplay_mp3_duration_ms(uint64_t audio_bytes,
                                const ZZPlayMP3Info *info)
{
  uint64_t milliseconds;

  if (info->frame_count != 0U) {
    return zzplay_mp3_presented_ms(zzplay_mp3_samples(info),
                                   info->sample_rate, 0U);
  }
  if (info->bitrate_kbps == 0U) {
    return 0U;
  }
  milliseconds = (audio_bytes * 8ULL) / info->bitrate_kbps;
  if (milliseconds > 0xffffffffULL) {
    return 0xffffffffU;
  }
  return (uint32_t)milliseconds;
}

uint32_t zzplay_mp3_presented_ms(uint64_t frames, uint32_t sample_rate,
                                 uint32_t base_ms)
{
  uint64_t milliseconds;

  if (sample_rate == 0U) {
    return base_ms;
  }
  milliseconds = frames * 1000ULL / sample_rate;
  if (milliseconds > 0xffffffffULL - base_ms) {
    return 0xffffffffU;
  }
  return base_ms + (uint32_t)milliseconds;
}

uint64_t zzplay_mp3_seek_offset(uint64_t audio_start,
                                uint64_t audio_end,
                                uint64_t total_ms,
                                uint64_t target_ms)
{
  if (total_ms == 0U || audio_end <= audio_start) {
    return audio_start;
  }
  if (target_ms > total_ms) {
    target_ms = total_ms;
  }
  return audio_start +
         ((audio_end - audio_start) * target_ms) / total_ms;
}
