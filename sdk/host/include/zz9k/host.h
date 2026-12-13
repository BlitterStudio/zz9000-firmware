/*
 * ZZ9000 SDK v2 Amiga-side host API.
 *
 * Copyright (C) 2024-2026 Dimitris Panokostas / BlitterStudio
 * SPDX-License-Identifier: MIT
 */

#ifndef ZZ9K_HOST_H
#define ZZ9K_HOST_H

#include <stdint.h>
#include "zz9k/abi.h"
#include "zz9k/crypto.h"
#include "zz9k/text.h"
#include "zz9k/voice.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ZZ9KContext ZZ9KContext;

typedef int (*ZZ9KCompletionDispatcher)(void *user_data,
                                        const ZZ9KMailboxEntry *reply);
typedef struct ZZ9KBoard {
  uint32_t board_addr;
  uint32_t board_size;
  uint16_t product;
  uint16_t zorro_version;
  uint32_t firmware_version;
} ZZ9KBoard;

#define ZZ9K_BOARD_PROBED  0x01U /* the SDK magic register was read */
#define ZZ9K_BOARD_HAS_SDK 0x02U /* SDK magic matched; version and AX are known */
#define ZZ9K_BOARD_HAS_AX  0x04U /* AX hardware presence strap is set */

typedef struct ZZ9KBoardInfo {
  ZZ9KBoard board;
  uint32_t flags;
} ZZ9KBoardInfo;

typedef void (*ZZ9KBoardVisitor)(void *user, const ZZ9KBoardInfo *info);

typedef struct ZZ9KModuleStatus {
  uint32_t id;
  uint32_t version;
  uint32_t abi_version;
  uint32_t load_address;
  uint32_t image_size;
  uint32_t bss_size;
  uint32_t state;
  uint32_t detail; /* LOADED: refcount; other states: reason/missing service ID. */
  char name[16];
} ZZ9KModuleStatus;

typedef struct ZZ9KRequest {
  ZZ9KMailboxEntry entry;
} ZZ9KRequest;

typedef struct ZZ9KSharedBuffer {
  uint32_t handle;
  volatile void *data;
  uint32_t length;
} ZZ9KSharedBuffer;

typedef struct ZZ9KSurface {
  uint32_t handle;
  uint32_t arm_addr;
  volatile void *data;
  uint32_t width;
  uint32_t height;
  uint32_t pitch;
  uint32_t format;
  uint32_t flags;
  uint32_t length;
} ZZ9KSurface;

typedef struct ZZ9KDiagInfo {
  uint32_t requests_completed;
  uint32_t requests_failed;
  uint32_t last_status;
  uint32_t pending_requests;
  uint32_t shared_buffers_used;
  uint32_t shared_heap_total;
  uint32_t shared_heap_free;
  uint32_t shared_heap_largest_free;
  uint32_t mailbox_arm_addr;
  uint32_t mailbox_ring_entries;
  uint32_t surfaces_used;
  uint32_t allocator_invalid_slots;
} ZZ9KDiagInfo;

typedef struct ZZ9KDiagTimingInfo {
  uint32_t version;
  uint32_t timer_hz;
  uint32_t requests_timed;
  uint32_t total_us;
  uint32_t surface_requests;
  uint32_t surface_us;
  uint32_t audio_requests;
  uint32_t audio_us;
  uint32_t last_opcode;
  uint32_t last_us;
  uint32_t max_opcode;
  uint32_t max_us;
} ZZ9KDiagTimingInfo;

typedef struct ZZ9KDiagSchedInfo {
  uint32_t version;
  uint32_t core1_online;
  uint32_t tasks_on_core1;
  uint32_t tasks_on_core0;
  uint32_t decode_requests;  /* version 2+: decompress decode count; 0 on v1 firmware */
  uint32_t decode_us;        /* version 2+: cumulative decode microseconds; 0 on v1 firmware */
} ZZ9KDiagSchedInfo;

typedef struct ZZ9KApertureLayout {
  uint32_t profile;
  uint32_t aperture_size;
  uint32_t framebuffer_base;
  uint32_t framebuffer_size;
  uint32_t pip_base;
  uint32_t pip_size;
  uint32_t template_base;
  uint32_t template_size;
  uint32_t host_base;
  uint32_t host_size;
  uint32_t audio_base;
  uint32_t audio_size;
} ZZ9KApertureLayout;

typedef struct ZZ9KDiagMemoryInfo {
  uint32_t version;
  uint32_t layout_state;
  uint32_t aperture_size;
  uint32_t aperture_info;
  uint32_t host_board_base;
  uint32_t host_arm_base;
  uint32_t host_total;
  uint32_t host_free;
  uint32_t host_largest_free;
  uint32_t allocations;
  uint32_t allocator_invalid_slots;
  uint32_t reserved;
} ZZ9KDiagMemoryInfo;

typedef struct ZZ9KServiceInfo {
  uint32_t service_id;
  uint32_t version;
  uint32_t capability_bits;
  uint32_t flags;
  uint32_t opcode_base;
  uint32_t opcode_count;
  uint32_t max_inline_payload;
  char name[21];
} ZZ9KServiceInfo;

#define ZZ9K_DEFAULT_TIMEOUT_TICKS 250UL
/* Modular exponentiation takes about 0.3 s on the card for a 3072-bit modulus
 * with a 1024-bit exponent and grows with both lengths: 30 s covers the
 * 4096-bit limits with room to spare. */
#define ZZ9K_CRYPTO_MODPOW_TIMEOUT_TICKS 1500UL
#define ZZ9K_OFFLOAD_TIMEOUT_MS 250UL
#define ZZ9K_OFFLOAD_ITER_BACKSTOP 1000000UL
#define ZZ9K_CRYPTO_BATCH_MAX_IN_FLIGHT 16U

const char *zz9k_status_name(int status);
const char *zz9k_service_name(uint32_t service_id);
int zz9k_service_advertised_by_caps(uint32_t service_id,
                                    uint32_t capability_bits);

int zz9k_find_board(ZZ9KBoard *board);
/* AmigaOS only. Visit AutoConfig matches in Zorro III then Zorro II order,
 * without opening a mailbox. The record is valid for the duration of the
 * callback. An empty list succeeds; skipped probes have no flags. */
int zz9k_visit_boards(ZZ9KBoardVisitor visit, void *user);
int zz9k_open(ZZ9KContext **ctx);
int zz9k_attach_mailbox(ZZ9KContext **ctx, const ZZ9KBoard *board,
                        volatile ZZ9KMailboxDescriptor *mailbox,
                        volatile uint16_t *doorbell,
                        volatile uint16_t *irq_ack);
void zz9k_close(ZZ9KContext *ctx);
/* Enable a real-time timeout budget for unarmed polling calls on this context.
   0 disables the wall-clock budget and restores the legacy tick bound. */
void zz9k_set_offload_timeout_ms(ZZ9KContext *ctx, uint32_t timeout_ms);
/* Spin-count budget before unarmed completion poll number `ticks` (0-based).
 * The head stays fine-grained so short ops are discovered within ~1 ms on a
 * 68060; the tail keeps the pre-existing coarse cadence so long ops poll the
 * Zorro completion ring no more often than before. Pure; exposed so host
 * tests can pin the schedule. */
uint32_t zz9k_idle_backoff_limit(uint32_t ticks);
int zz9k_query_caps(ZZ9KContext *ctx, ZZ9KCaps *caps);
int zz9k_query_aperture_layout(ZZ9KContext *ctx,
                               ZZ9KApertureLayout *layout);
/* True when zz9k_alloc_shared() without ZZ9K_ALLOC_HOST_WINDOW or
 * ZZ9K_ALLOC_CARD_ONLY can return CPU-visible memory on this board. On
 * Zorro II the default shared heap lies outside the aperture, so such
 * allocations always fail with ZZ9K_STATUS_INTERNAL_ERROR after being
 * freed; diagnostic tools call this to explain the failure instead of
 * printing a bare status (see docs/zz9k-zorro2-services.md). */
int zz9k_shared_heap_board_visible(const ZZ9KContext *ctx);

/* True when [offset, offset+length) lies inside the layout's
 * aperture and intersects none of the five reported regions -- the
 * Zorro II direct-ring rule: a granted ring/control range may only
 * live in unreported firmware-reserved space (the direct-region gap
 * between the host window and audio base). Pure, so host tests can
 * pin the region math against any served layout. */
static inline int zz9k_aperture_range_free(
    const ZZ9KApertureLayout *layout,
    uint32_t offset,
    uint32_t length)
{
  uint32_t end = offset + length;

  if (!layout || length == 0U || end < offset ||
      end > layout->aperture_size) {
    return 0;
  }
  if (offset < layout->host_base + layout->host_size ||
      end > layout->audio_base) {
    return 0;
  }
  if (layout->framebuffer_size != 0U &&
      offset < layout->framebuffer_base + layout->framebuffer_size &&
      layout->framebuffer_base < end) {
    return 0;
  }
  if (layout->pip_size != 0U &&
      offset < layout->pip_base + layout->pip_size &&
      layout->pip_base < end) {
    return 0;
  }
  if (layout->template_size != 0U &&
      offset < layout->template_base + layout->template_size &&
      layout->template_base < end) {
    return 0;
  }
  if (layout->host_size != 0U &&
      offset < layout->host_base + layout->host_size &&
      layout->host_base < end) {
    return 0;
  }
  if (layout->audio_size != 0U &&
      offset < layout->audio_base + layout->audio_size &&
      layout->audio_base < end) {
    return 0;
  }
  return 1;
}
int zz9k_query_service(ZZ9KContext *ctx, uint32_t service_id,
                       ZZ9KServiceInfo *service);
/* True when `video` (the answer for ZZ9K_SERVICE_VIDEO) lists the
 * shared-buffer output opcode: opcode_count of 15 or more means
 * ZZ9K_OP_MEDIA_SESSION_OUTPUT_CONFIG exists. */
static inline int zz9k_video_shared_output_available(
    const ZZ9KServiceInfo *video)
{
  return video != 0 && video->service_id == ZZ9K_SERVICE_VIDEO &&
         video->opcode_count >= ZZ9K_VIDEO_OPCODE_COUNT_SHARED_OUTPUT;
}
/* True when `video` lists the subpicture opcodes: opcode_count of 17 or more
 * means ZZ9K_OP_MEDIA_SESSION_SUBPICTURE and ZZ9K_OP_MEDIA_SESSION_REFRESH
 * exist. */
static inline int zz9k_video_subpicture_available(
    const ZZ9KServiceInfo *video)
{
  return video != 0 && video->service_id == ZZ9K_SERVICE_VIDEO &&
         video->opcode_count >= ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE;
}
int zz9k_module_status(ZZ9KContext *ctx, uint32_t index,
                       ZZ9KModuleStatus *status);
int zz9k_ping(ZZ9KContext *ctx, const uint8_t *payload,
              uint32_t payload_len, uint8_t *reply_payload,
              uint32_t *reply_len);
int zz9k_alloc_shared(ZZ9KContext *ctx, uint32_t length, uint32_t alignment,
                      uint32_t flags, ZZ9KSharedBuffer *buffer);
int zz9k_free_shared(ZZ9KContext *ctx, uint32_t handle);
int zz9k_mem_fill(ZZ9KContext *ctx, uint32_t handle, uint32_t offset,
                  uint32_t length, uint8_t value);
int zz9k_mem_copy(ZZ9KContext *ctx, uint32_t dst_handle, uint32_t dst_offset,
                  uint32_t src_handle, uint32_t src_offset, uint32_t length);
int zz9k_alloc_surface(ZZ9KContext *ctx, uint32_t width, uint32_t height,
                       uint32_t format, uint32_t flags, ZZ9KSurface *surface);
int zz9k_alloc_surface_ex(ZZ9KContext *ctx, uint32_t width, uint32_t height,
                          uint32_t format, uint32_t flags, uint32_t pitch,
                          ZZ9KSurface *surface);
int zz9k_free_surface(ZZ9KContext *ctx, uint32_t handle);
int zz9k_map_framebuffer_surface(ZZ9KContext *ctx, ZZ9KSurface *surface);
int zz9k_scale_image(ZZ9KContext *ctx, const ZZ9KScaleImageDesc *desc);
int zz9k_scale_image_clipped(ZZ9KContext *ctx,
                             const ZZ9KScaleImageClippedDesc *desc);
int zz9k_fill_surface(ZZ9KContext *ctx, const ZZ9KSurfaceFillDesc *desc);
int zz9k_copy_surface(ZZ9KContext *ctx, const ZZ9KSurfaceCopyDesc *desc);
/* Reads `count` primary-CLUT entries from index `start` into the caller's
 * shared buffer as 0x00RRGGBB words. Requires firmware advertising
 * ZZ9K_SERVICE_FLAG_SURFACE_PALETTE_QUERY on the surface service. */
int zz9k_query_palette(ZZ9KContext *ctx, const ZZ9KPaletteQueryDesc *desc);
int zz9k_decode_image(ZZ9KContext *ctx, uint32_t opcode,
                      const ZZ9KImageDecodeDesc *desc,
                      ZZ9KImageDecodeResult *result);
int zz9k_decode_jpeg(ZZ9KContext *ctx, const ZZ9KImageDecodeDesc *desc,
                     ZZ9KImageDecodeResult *result);
int zz9k_decode_png(ZZ9KContext *ctx, const ZZ9KImageDecodeDesc *desc,
                    ZZ9KImageDecodeResult *result);
int zz9k_decode_gif(ZZ9KContext *ctx, const ZZ9KImageDecodeDesc *desc,
                    ZZ9KImageDecodeResult *result);
int zz9k_decode_mp3(ZZ9KContext *ctx, const ZZ9KAudioDecodeDesc *desc,
                    ZZ9KAudioDecodeResult *result);
int zz9k_audio_stream_begin(ZZ9KContext *ctx,
                            const ZZ9KAudioStreamBeginDesc *desc,
                            ZZ9KAudioStreamResult *result);
int zz9k_audio_stream_begin_ex(ZZ9KContext *ctx,
                               const ZZ9KAudioStreamBeginExDesc *desc,
                               ZZ9KAudioStreamResult *result);
int zz9k_audio_stream_feed(ZZ9KContext *ctx,
                           const ZZ9KAudioStreamFeedDesc *desc,
                           ZZ9KAudioStreamResult *result);
int zz9k_audio_stream_read(ZZ9KContext *ctx, uint32_t session,
                           uint32_t pcm_read, uint32_t flags,
                           ZZ9KAudioStreamResult *result);
int zz9k_audio_stream_close(ZZ9KContext *ctx, uint32_t session,
                            uint32_t flags,
                            ZZ9KAudioStreamResult *result);
int zz9k_audio_stream_play(ZZ9KContext *ctx, uint32_t session,
                           uint32_t flags,
                           ZZ9KAudioStreamResult *result);
int zz9k_audio_stream_set_gain(ZZ9KContext *ctx, uint32_t session,
                               uint32_t gain, uint32_t flags,
                               ZZ9KAudioStreamResult *result);
int zz9k_audio_stream_stop(ZZ9KContext *ctx, uint32_t session,
                           uint32_t flags,
                           ZZ9KAudioStreamResult *result);

/* Audio fabric direct-ring plane (ZZ9K_OP_AUDIO_RING_*,
 * ZZ9K_OP_AUDIO_FABRIC_STATE_GET): producers acquire generation-bound
 * host-visible rings and publish cursors through shared control
 * lines -- see the fabric section of docs/zz9k-library.md. */
int zz9k_audio_ring_acquire(ZZ9KContext *ctx,
                            const ZZ9KAudioRingAcquireDesc *desc,
                            ZZ9KAudioRingAcquireResult *result);
int zz9k_audio_ring_release(ZZ9KContext *ctx, uint32_t slot,
                            uint32_t generation, uint32_t flags);
int zz9k_audio_fabric_state_get(
    ZZ9KContext *ctx, const ZZ9KAudioFabricStateDesc *desc,
    ZZ9KAudioFabricStateResult *result);
int zz9k_audio_output_clock_get(ZZ9KContext *ctx,
                                ZZ9KAudioOutputClockResult *result);

/* Direct-ring client session (plan U4): acquire one slot, validate
 * the grant, and map the granted ring and control block into the
 * active board aperture -- the session's data-path helpers in
 * zz9k/audio.h never touch the mailbox again (R5). The returned
 * status is the acquire's: a refusal (bus policy or occupied slot)
 * fails cleanly and leaves the session zeroed. */
int zz9k_audio_ring_session_begin(ZZ9KContext *ctx,
                                  const ZZ9KAudioRingAcquireDesc *desc,
                                  ZZ9KAudioRingSession *session);
/* Release the session's slot under its generation (idempotent for a
 * stale generation) and zero the session. Passing a session that
 * never began is BAD_REQUEST; the release status is returned. */
int zz9k_audio_ring_session_end(ZZ9KContext *ctx,
                                ZZ9KAudioRingSession *session);

/* Wavetable voice engine session (ZZ9K_OP_AUDIO_VOICE_*, zz9k/voice.h).
 *
 * zz9k_voice_open allocates the command ring, status block and staging
 * buffer in the host window (ZZ9K_ALLOC_HOST_WINDOW), sends OPEN, and fills
 * *session with the grant and the Amiga-visible pointers. A refused open, or
 * any failure after the first allocation, frees everything it took and
 * leaves *session zeroed. Zorro II only has the 16 KiB host window, so the
 * default 2 KiB ring and 4 KiB staging buffer keep it usable next to AHI. */
int zz9k_voice_open(ZZ9KContext *ctx, const ZZ9KVoiceOpenDesc *desc,
                    ZZ9KVoiceSession *session);
/* Closes the session and frees its three buffers, whatever the close status;
 * *session is zeroed. Returns the close status, or the first free failure. */
int zz9k_voice_close(ZZ9KContext *ctx, ZZ9KVoiceSession *session);
/* Drops every queued record and silences all voices; samples, master gain
 * and the timeline stay. */
int zz9k_voice_reset(ZZ9KContext *ctx, ZZ9KVoiceSession *session);
/* Copies desc->length bytes through the staging buffer into the bank at
 * desc->bank_offset in staging-sized COPY requests, then defines the sample
 * with one DEFINE. The caller must not rewrite bytes a voice is playing. */
int zz9k_voice_upload(ZZ9KContext *ctx, ZZ9KVoiceSession *session,
                      const ZZ9KVoiceUploadDesc *desc);
/* Writes up to count records into the ring, never more than the free space
 * (read cursor taken from the status block), then publishes the write cursor
 * with one 16-bit store. Returns the number of records written. No mailbox
 * call: pure shared-memory work, safe next to a blocked synchronous call. */
uint32_t zz9k_voice_write(ZZ9KVoiceSession *session,
                          const ZZ9KVoiceRecord *records, uint32_t count);
/* Reads the status block and refreshes the session heartbeat by bumping the
 * ring heartbeat word; call it at least every ZZ9K_VOICE_HEARTBEAT_MS
 * (500 ms). The card closes the session after 2 s without it or a voice
 * mailbox call (upload and reset count as liveness too; write does not).
 * No mailbox call. */
int zz9k_voice_status(ZZ9KVoiceSession *session, ZZ9KVoiceStatus *status);
int zz9k_media_session_begin(ZZ9KContext *ctx,
                             const ZZ9KMediaSessionBeginDesc *desc,
                             ZZ9KMediaSessionMainResult *result);
int zz9k_media_session_write(ZZ9KContext *ctx,
                             const ZZ9KMediaSessionWriteDesc *desc,
                             ZZ9KMediaSessionMainResult *result);
/* Binds the picture buffer and format of a session begun with
 * ZZ9K_VIDEO_OUTPUT_SHARED_BUFFER. Send it after BEGIN and before the first
 * PRESENT; it may be sent again between pictures. It answers
 * ZZ9K_STATUS_BUSY while a picture is being written. The video service
 * advertises it with opcode_count >= ZZ9K_VIDEO_OPCODE_COUNT_SHARED_OUTPUT. */
int zz9k_media_session_output(ZZ9KContext *ctx,
                              const ZZ9KMediaSessionOutputDesc *desc,
                              ZZ9KMediaSessionMainResult *result);
int zz9k_media_session_decode(ZZ9KContext *ctx, uint32_t session,
                              uint32_t flags,
                              ZZ9KMediaSessionMainResult *result);
int zz9k_media_session_present(ZZ9KContext *ctx, uint32_t session,
                               uint32_t flags,
                               ZZ9KMediaSessionMainResult *result);
int zz9k_media_session_discard(ZZ9KContext *ctx, uint32_t session,
                               uint32_t flags,
                               ZZ9KMediaSessionMainResult *result);
int zz9k_media_session_status(ZZ9KContext *ctx, uint32_t session,
                              uint32_t page, uint32_t flags,
                              ZZ9KMediaSessionStatusResult *result);
int zz9k_media_session_audio_read(ZZ9KContext *ctx, uint32_t session,
                                  uint64_t acknowledged, uint32_t flags,
                                  ZZ9KMediaSessionAudioResult *result);
int zz9k_media_session_audio_bind(ZZ9KContext *ctx, uint32_t session,
                                  uint32_t flags,
                                  ZZ9KMediaSessionAudioResult *result);
int zz9k_media_session_audio_unbind(ZZ9KContext *ctx, uint32_t session,
                                    uint32_t flags,
                                    ZZ9KMediaSessionAudioResult *result);
int zz9k_media_session_close(ZZ9KContext *ctx, uint32_t session,
                             uint32_t flags,
                             ZZ9KMediaSessionMainResult *result);
/* Subpicture layer commands of a media session (ZZ9K_OP_MEDIA_SESSION_
 * SUBPICTURE). The first four check the descriptor with
 * zz9k_media_subpicture_check_* and return ZZ9K_STATUS_BAD_REQUEST without
 * calling the card when it is malformed. The video service advertises the
 * opcode with opcode_count >= ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE; firmware
 * without it answers ZZ9K_STATUS_UNSUPPORTED. A unit that arrives with the
 * queue full answers ZZ9K_STATUS_BUSY. */
int zz9k_media_session_subpicture_config(
    ZZ9KContext *ctx, const ZZ9KMediaSubpictureConfigDesc *desc,
    ZZ9KMediaSessionMainResult *result);
int zz9k_media_session_subpicture_clut(
    ZZ9KContext *ctx, const ZZ9KMediaSubpictureClutDesc *desc,
    ZZ9KMediaSessionMainResult *result);
int zz9k_media_session_subpicture_highlight(
    ZZ9KContext *ctx, const ZZ9KMediaSubpictureHighlightDesc *desc,
    ZZ9KMediaSessionMainResult *result);
int zz9k_media_session_subpicture_unit(
    ZZ9KContext *ctx, const ZZ9KMediaSubpictureUnitDesc *desc,
    ZZ9KMediaSessionMainResult *result);
int zz9k_media_session_subpicture_clear(
    ZZ9KContext *ctx, uint32_t session,
    ZZ9KMediaSessionMainResult *result);
/* Presents the held copy of the last picture again with the current layer
 * (ZZ9K_OP_MEDIA_SESSION_REFRESH). Needs ZZ9K_MEDIA_SUBPICTURE_HOLD_LAST. */
int zz9k_media_session_refresh(ZZ9KContext *ctx, uint32_t session,
                               ZZ9KMediaSessionMainResult *result);
int zz9k_image_session_begin(ZZ9KContext *ctx,
                             const ZZ9KImageSessionBeginDesc *desc,
                             ZZ9KImageSessionResult *result);
int zz9k_image_session_feed(ZZ9KContext *ctx,
                            const ZZ9KImageSessionFeedDesc *desc,
                            ZZ9KImageSessionResult *result);
int zz9k_image_session_close(ZZ9KContext *ctx, uint32_t session,
                             uint32_t flags);
int zz9k_image_animation_frame_next(ZZ9KContext *ctx, uint32_t session,
                                    uint32_t flags,
                                    ZZ9KImageAnimationFrameResult *result);
int zz9k_image_animation_frame_present(ZZ9KContext *ctx, uint32_t session,
                                       uint32_t frame_token, uint32_t flags,
                                       ZZ9KImageAnimationFrameResult *result);
int zz9k_image_animation_frame_retire(ZZ9KContext *ctx, uint32_t session,
                                      uint32_t frame_token, uint32_t flags,
                                      ZZ9KImageAnimationFrameResult *result);
int zz9k_image_animation_restart(ZZ9KContext *ctx, uint32_t session,
                                 uint32_t flags,
                                 ZZ9KImageAnimationFrameResult *result);
int zz9k_crypto_hash(ZZ9KContext *ctx, const ZZ9KCryptoHashDesc *desc,
                     ZZ9KCryptoResult *result);
int zz9k_crypto_hash_batch(ZZ9KContext *ctx,
                           const ZZ9KCryptoHashDesc *descs,
                           ZZ9KCryptoResult *results,
                           uint32_t count,
                           uint32_t max_in_flight,
                           uint32_t timeout_ticks);
int zz9k_crypto_stream(ZZ9KContext *ctx,
                       const ZZ9KCryptoStreamDesc *desc,
                       ZZ9KCryptoResult *result);
int zz9k_crypto_stream_batch(ZZ9KContext *ctx,
                             const ZZ9KCryptoStreamDesc *descs,
                             ZZ9KCryptoResult *results,
                             uint32_t count,
                             uint32_t max_in_flight,
                             uint32_t timeout_ticks);
int zz9k_crypto_aead(ZZ9KContext *ctx, const ZZ9KCryptoAeadDesc *desc,
                     ZZ9KCryptoResult *result);
int zz9k_crypto_kx(ZZ9KContext *ctx, const ZZ9KCryptoKxDesc *desc,
                   ZZ9KCryptoResult *result);
int zz9k_crypto_modpow(ZZ9KContext *ctx, const ZZ9KCryptoModPowDesc *desc,
                       ZZ9KCryptoResult *result);
int zz9k_crypto_verify(ZZ9KContext *ctx, const ZZ9KCryptoVerifyDesc *desc,
                       int *valid);
int zz9k_crypto_aead_batch(ZZ9KContext *ctx,
                           const ZZ9KCryptoAeadDesc *descs,
                           ZZ9KCryptoResult *results,
                           uint32_t count,
                           uint32_t max_in_flight,
                           uint32_t timeout_ticks);
int zz9k_decompress(ZZ9KContext *ctx, const ZZ9KDecompressDesc *desc,
                    ZZ9KDecompressResult *result);
int zz9k_decompress_batch(ZZ9KContext *ctx,
                          const ZZ9KDecompressBatchDesc *desc,
                          ZZ9KDecompressBatchResult *result);
int zz9k_decompress_test(ZZ9KContext *ctx,
                         const ZZ9KDecompressTestDesc *desc,
                         ZZ9KDecompressResult *result);
int zz9k_decompress_stream_begin(
    ZZ9KContext *ctx,
    const ZZ9KDecompressStreamBeginDesc *desc,
    ZZ9KDecompressStreamResult *result);
int zz9k_decompress_stream_feed(
    ZZ9KContext *ctx,
    const ZZ9KDecompressStreamFeedDesc *desc,
    ZZ9KDecompressStreamResult *result);
int zz9k_decompress_stream_read(
    ZZ9KContext *ctx,
    const ZZ9KDecompressStreamReadDesc *desc,
    ZZ9KDecompressStreamResult *result);
int zz9k_decompress_stream_close(ZZ9KContext *ctx, uint32_t session,
                                 uint32_t flags);
int zz9k_read_diag(ZZ9KContext *ctx, ZZ9KDiagInfo *diag);
int zz9k_read_diag_timing(ZZ9KContext *ctx, ZZ9KDiagTimingInfo *timing);
int zz9k_read_diag_sched(ZZ9KContext *ctx, ZZ9KDiagSchedInfo *sched);
int zz9k_read_diag_memory(ZZ9KContext *ctx, ZZ9KDiagMemoryInfo *memory);
int zz9k_completion_irq_supported(ZZ9KContext *ctx);
int zz9k_uses_library_transport(const ZZ9KContext *ctx);
int zz9k_completion_irq_enable(ZZ9KContext *ctx, int enable);

/*
 * Should the SDK completion interrupt attach to INT2 (INTB_PORTS)
 * instead of the INT6 default? True when ENV:ZZ9K_INT2 exists, else
 * when the SD card's ZZ9000.CFG has `int2 = on` (firmware ABI >= 2.3;
 * older firmware reports the key absent). Amiga-only; the shared
 * decision point for zz9k.library and the SDK tools so all ZZ9000
 * interrupt consumers pick the same line.
 */
int zz9k_sdk_use_int2(const ZZ9KContext *ctx);

/*
 * Arm this context to block on the SDK completion IRQ inside zz9k_call()
 * instead of busy-polling. Amiga-only; returns ZZ9K_STATUS_UNSUPPORTED on the
 * host or when the firmware does not advertise ZZ9K_CAP_IRQ_COMPLETION. On any
 * failure the context is left unarmed and zz9k_call keeps the poll/spin path.
 * The arming task is captured as the wake target, so arm and every subsequent
 * zz9k_call on this context must run on the same task. Idempotent.
 * While a zz9k_call on an armed context is blocked it holds the shared
 * mailbox lock, so a slow or wedged operation serializes all mailbox
 * clients until it completes or times out. The hard bound is the context's
 * wall-clock offload budget when set (zz9k_set_offload_timeout_ms);
 * otherwise ENV:ZZ9K_SYNC_WAIT_TIMEOUT_MS (default 5s), read once per
 * context.
 * Raw contexts returned by zz9k_open and zz9k_attach_mailbox remain unarmed
 * by default. Call this function explicitly only when one task owns the
 * context for its entire armed lifetime. Shared library/provider contexts
 * whose calls may arrive from different tasks must keep the polling path.
 */
int zz9k_arm_completion_irq(ZZ9KContext *ctx);

/* Reverse of zz9k_arm_completion_irq. Safe on an unarmed context. */
void zz9k_disarm_completion_irq(ZZ9KContext *ctx);

/* Mark that a cancelled request is still running on the board and will
 * post its completion (and assert the SDK IRQ) later. Disarm then keeps
 * its handler-removal watcher running until that assert is observed and
 * acked (or its bounded window expires) instead of exiting on a short
 * quiet period -- an unobserved late assert with no handler installed
 * crashes the machine until reboot.
 */
void zz9k_expect_late_completion_irq(ZZ9KContext *ctx);

int zz9k_completion_irq_ack(ZZ9KContext *ctx);
int zz9k_interrupt_status(ZZ9KContext *ctx, uint16_t *status);
/*
 * Registers the owner that consumes asynchronous replies encountered by a
 * synchronous ring consumer. The caller must serialize dispatch with the
 * owner's pending-request state.
 */
void zz9k_set_completion_dispatcher(ZZ9KContext *ctx,
                                    ZZ9KCompletionDispatcher dispatcher,
                                    void *user_data);

/*
 * Tags every later request this context puts on the mailbox ring, from
 * zz9k_submit(), zz9k_call() and the Voice API alike. A zero id leaves
 * requests unowned, preserving direct-mailbox client behavior.
 */
int zz9k_set_client_id(ZZ9KContext *ctx, uint16_t client_id);

int zz9k_submit(ZZ9KContext *ctx, ZZ9KRequest *request,
                uint32_t *request_id);
int zz9k_submit_batch(ZZ9KContext *ctx, ZZ9KRequest *requests,
                      uint32_t count, uint32_t *request_ids,
                      uint32_t *submitted);
int zz9k_poll(ZZ9KContext *ctx, ZZ9KMailboxEntry *reply);
int zz9k_poll_batch(ZZ9KContext *ctx, ZZ9KMailboxEntry *replies,
                    uint32_t capacity, uint32_t *completed);
int zz9k_call(ZZ9KContext *ctx, ZZ9KRequest *request, ZZ9KMailboxEntry *reply,
              uint32_t timeout_ticks);

/* Read a positive decimal environment variable (AmigaOS: GetVar on ENV:;
   host: getenv). Returns `fallback` when unset, non-numeric, or <= 0. */
uint32_t zz9k_env_u32(const char *name, uint32_t fallback);

#ifdef __cplusplus
}
#endif

#endif /* ZZ9K_HOST_H */
