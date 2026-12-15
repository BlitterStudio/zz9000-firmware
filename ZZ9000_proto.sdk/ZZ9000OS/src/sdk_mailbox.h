/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 *
 * ZZ9000 SDK v2 mailbox dispatcher.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SDK_MAILBOX_H
#define SDK_MAILBOX_H

#include <stddef.h>
#include <stdint.h>
#include "audio_scene.h"
#include "scheduler.h"

#define SDK_MAILBOX_MAGIC              0x5a5a394bUL
#define SDK_MAILBOX_REG_MAGIC_VALUE    0x5a39U
#define SDK_MAILBOX_ABI_MAJOR          2U
#define SDK_MAILBOX_ABI_MINOR          0U
#define SDK_MAILBOX_ENTRY_SIZE         64U
#define SDK_MAILBOX_DESCRIPTOR_SIZE    128U
/* Ring entries of the Zorro III mailbox; Zorro II uses
 * SDK_MAILBOX_Z2_RING_ENTRIES (memorymap.h). */
#define SDK_MAILBOX_Z3_RING_ENTRIES    64U

#define SDK_STATUS_OK                  0U
#define SDK_STATUS_QUEUED              1U
#define SDK_STATUS_BUSY                2U
#define SDK_STATUS_UNSUPPORTED         3U
#define SDK_STATUS_BAD_REQUEST         4U
#define SDK_STATUS_BAD_HANDLE          5U
#define SDK_STATUS_NO_MEMORY           6U
#define SDK_STATUS_IO_ERROR            9U
#define SDK_STATUS_NOT_FOUND           10U
#define SDK_STATUS_MODULE_MISSING      11U
#define SDK_STATUS_MODULE_MISMATCH     12U
#define SDK_STATUS_INTERNAL_ERROR      0xffffU
/* Worker-private result: scheduler requeues the claimed descriptor and never
 * exposes this value to a mailbox client. */
#define SDK_TASK_IN_PROGRESS           0xfffeU

#define SDK_CAP_MAILBOX                (1U << 0)
#define SDK_CAP_IRQ_COMPLETION         (1U << 1)
#define SDK_CAP_SHARED_ALLOC           (1U << 2)
#define SDK_CAP_SURFACES               (1U << 3)
#define SDK_CAP_FRAMEBUFFER_SURFACE    (1U << 4)
#define SDK_CAP_IMAGE_DECODE           (1U << 5)
#define SDK_CAP_IMAGE_SCALE            (1U << 6)
#define SDK_CAP_AUDIO_DECODE           (1U << 7)
#define SDK_CAP_CRYPTO                 (1U << 8)
#define SDK_CAP_MODULES                (1U << 9)
#define SDK_CAP_AUDIO_PLAYBACK         (1U << 19)
#define SDK_CAP_MEMORY_OPS             (1U << 10)
#define SDK_CAP_DIAGNOSTICS            (1U << 11)
#define SDK_CAP_DOORBELL               (1U << 12)
#define SDK_CAP_POLLING_COMPLETION     (1U << 13)
#define SDK_CAP_SERVICE_DISCOVERY      (1U << 14)
#define SDK_CAP_SURFACE_OPS            (1U << 15)
#define SDK_CAP_COMPRESSION            (1U << 16)
// Firmware serves SDK_ALLOC_HOST_WINDOW allocations from the small
// board-window-reachable heap (Zorro 2 support; see memorymap.h).
#define SDK_CAP_HOST_WINDOW_HEAP       (1U << 20)
#define SDK_CAP_VIDEO_DECODE           (1U << 21)
#define SDK_CAP_MEDIA_SESSION          (1U << 22)
#define SDK_CAP_AUDIO_STREAM_DRAIN     (1U << 23)
/* QUERY_APERTURE_LAYOUT is available. HOST_WINDOW_HEAP is advertised on
 * generation-2 Z2 only after the driver acknowledges the exact contract. */
#define SDK_CAP_APERTURE_LAYOUT        (1U << 24)
/* Audio control plane / metering (append-only). Advertised in the audio
 * service word and the global capability set. */
#define SDK_CAP_AUDIO_CONTROL          (1U << 25)
#define SDK_CAP_AUDIO_METERING         (1U << 26)
/* Audio fabric direct-ring producer plane (opcodes 0x0512-0x0514). The
 * on-hardware qualification gate passed 2026-08-28
 * (docs/audio-fabric.md); now advertised in the audio service word and
 * the global capability set. */
#define SDK_CAP_AUDIO_FABRIC           (1U << 27)
#define SDK_CAP_AUDIO_FLAC             (1U << 28)
#define SDK_CAP_AUDIO_VORBIS           (1U << 29)
/* Zorro III: card-only allocations for preloaded media input. */
#define SDK_CAP_MEDIA_INPUT          (1U << 30)

// SDK_OP_ALLOC_SHARED flags. HOST_WINDOW places the buffer in the
// host-window heap so a Zorro 2 host can map it; CARD_ONLY is a
// host-side declaration ("the 68k never touches this buffer") that the
// firmware merely stores and echoes.
// Generation-2 Zorro 2 bitstreams require an exact layout acknowledgement
// before firmware advertises or honors HOST_WINDOW. Zorro 3 and bitstreams
// without the generation-tagged aperture register retain the legacy fixed
// heap; zz9k.library strips HOST_WINDOW on Z3 and rejects that legacy address
// on sub-4 MB Z2 boards.
#define SDK_ALLOC_HOST_WINDOW     (1U << 0)
#define SDK_ALLOC_CARD_ONLY       (1U << 1)
/* Requires CARD_ONLY; allocates from the owner-tracked MEDIA pool. */
#define SDK_ALLOC_MEDIA           (1U << 2)

#ifndef SDK_ENABLE_HDL_TRANSPORT
#define SDK_ENABLE_HDL_TRANSPORT       0
#endif

#ifndef SDK_ENABLE_HDL_DOORBELL
#define SDK_ENABLE_HDL_DOORBELL        0
#endif

#ifndef SDK_ENABLE_COMPLETION_IRQ
#define SDK_ENABLE_COMPLETION_IRQ      1
#endif

#if SDK_ENABLE_COMPLETION_IRQ
#define SDK_IRQ_CAPABILITY_BITS        SDK_CAP_IRQ_COMPLETION
#else
#define SDK_IRQ_CAPABILITY_BITS        0
#endif

#if SDK_ENABLE_HDL_DOORBELL
#define SDK_DOORBELL_CAPABILITY_BITS   SDK_CAP_DOORBELL
#else
#define SDK_DOORBELL_CAPABILITY_BITS   0
#endif

#define SDK_TRANSPORT_CAPABILITY_BITS \
	(SDK_CAP_POLLING_COMPLETION | SDK_IRQ_CAPABILITY_BITS | \
	 SDK_DOORBELL_CAPABILITY_BITS)

#define SDK_SERVICE_CORE               0x0000U
#define SDK_SERVICE_MEMORY             0x0100U
#define SDK_SERVICE_SURFACE            0x0200U
#define SDK_SERVICE_IMAGE              0x0400U
#define SDK_SERVICE_AUDIO              0x0500U
#define SDK_SERVICE_CODEC              0x0600U
#define SDK_SERVICE_CRYPTO             0x0800U
#define SDK_SERVICE_DIAG               0x0900U
#define SDK_SERVICE_VIDEO              0x0b00U
#define SDK_SERVICE_APP                0x0c00U
#define SDK_SERVICE_CONSOLE            0x8200U   /* AmiNetXDuo console encoder */

#define SDK_SERVICE_FLAG_FIRMWARE      (1U << 0)
#define SDK_SERVICE_FLAG_MODULE        (1U << 1)
#define SDK_SERVICE_FLAG_ASYNC         (1U << 2)
#define SDK_SERVICE_FLAG_ZERO_COPY     (1U << 3)
#define SDK_SERVICE_FLAG_MEMORY_MEDIA_INPUT (1U << 16)
#define SDK_SERVICE_FLAG_SURFACE_PALETTE_QUERY  (1U << 16)
#define SDK_SERVICE_FLAG_IMAGE_JPEG_BASELINE    (1U << 16)
#define SDK_SERVICE_FLAG_IMAGE_JPEG_PROGRESSIVE (1U << 17)
#define SDK_SERVICE_FLAG_IMAGE_JPEG_DIRECT_BGRA (1U << 18)
#define SDK_SERVICE_FLAG_IMAGE_JPEG_SCALING     (1U << 19)
#define SDK_SERVICE_FLAG_IMAGE_STREAMING_INPUT  (1U << 20)
#define SDK_SERVICE_FLAG_IMAGE_TILE_OUTPUT      (1U << 21)
#define SDK_SERVICE_FLAG_IMAGE_FRAMEBUFFER_OUTPUT (1U << 22)
#define SDK_SERVICE_FLAG_IMAGE_SCALE_BILINEAR   (1U << 23)
#define SDK_SERVICE_FLAG_IMAGE_SCALE_CLIPPED    (1U << 24)
#define SDK_SERVICE_FLAG_IMAGE_PNG_DIRECT_BGRA  (1U << 25)
#define SDK_SERVICE_FLAG_IMAGE_RGB888_OUTPUT    (1U << 26)
#define SDK_SERVICE_FLAG_IMAGE_SCALE_BGRA_TO_RGB555_RGB565 (1U << 27)
#define SDK_SERVICE_FLAG_IMAGE_WEBP             (1U << 28)
#define SDK_SERVICE_FLAG_IMAGE_WEBP_ANIMATION   (1U << 29)
/* One-shot DECODE_PNG (0x0402) decodes a PNG to a surface. DECODE_GIF
 * (0x0403) stays UNSUPPORTED: the firmware has no GIF decoder. */
#define SDK_SERVICE_FLAG_IMAGE_PNG_ONE_SHOT     (1U << 30)
#define SDK_SERVICE_FLAG_AUDIO_MP3_DECODE       (1U << 16)
#define SDK_SERVICE_FLAG_AUDIO_MP3_STREAM       (1U << 20)
/* Control-plane audio opcodes (0x0509+) are dispatchable. Reported in
 * the audio service flags. */
#define SDK_SERVICE_FLAG_AUDIO_CONTROL (1U << 21)
/* Fabric lease opcodes (0x0512+) are dispatchable. Reported in the
 * audio service flags. */
#define SDK_SERVICE_FLAG_AUDIO_FABRIC (1U << 22)
#define SDK_SERVICE_FLAG_AUDIO_FABRIC_RATE (1U << 23)
#define SDK_SERVICE_FLAG_AUDIO_STREAM_GAIN (1U << 24)
#define SDK_SERVICE_FLAG_AUDIO_FLAC_STREAM (1U << 25)
#define SDK_SERVICE_FLAG_AUDIO_VORBIS_STREAM (1U << 26)
/* AUDIO_STREAM_BEGIN and BEGIN_EX honour output_hz and output_channels
 * (audio_reduce.h). */
#define SDK_SERVICE_FLAG_AUDIO_STREAM_REDUCE (1U << 27)
/* Wavetable voice engine opcodes (0x0518..0x051b). Set at runtime by
 * sdk_service_bus_flags on both buses; the opcodes dispatch on both. On
 * Zorro II a session needs room in the host window, so an open can still
 * fail with SDK_STATUS_NO_MEMORY. */
#define SDK_SERVICE_FLAG_AUDIO_VOICE (1U << 28)
/* The voice engine plays the interleaved stereo sample formats S8S and
 * S16S (AUDIO_VOICE_FMT_S8S, AUDIO_VOICE_FMT_S16S). Set with
 * SDK_SERVICE_FLAG_AUDIO_VOICE by sdk_service_bus_flags. */
#define SDK_SERVICE_FLAG_AUDIO_VOICE_STEREO (1U << 29)
#define SDK_SERVICE_FLAG_CODEC_DEFLATE_RAW      (1U << 16)
#define SDK_SERVICE_FLAG_CODEC_ZLIB             (1U << 17)
#define SDK_SERVICE_FLAG_CODEC_GZIP             (1U << 18)
#define SDK_SERVICE_FLAG_CODEC_LZ4_BLOCK        (1U << 19)
#define SDK_SERVICE_FLAG_CODEC_LZMA_ALONE       (1U << 20)
#define SDK_SERVICE_FLAG_CODEC_CHECKSUM         (1U << 21)
#define SDK_SERVICE_FLAG_CODEC_DECOMPRESS_TEST  (1U << 22)
#define SDK_SERVICE_FLAG_CODEC_DECOMPRESS_STREAM (1U << 23)
#define SDK_SERVICE_FLAG_CODEC_DECOMPRESS_FEED  (1U << 24)
#define SDK_SERVICE_FLAG_CODEC_DEFLATE_FEED     (1U << 25)
#define SDK_SERVICE_FLAG_CODEC_ZLIB_FEED        (1U << 26)
#define SDK_SERVICE_FLAG_CODEC_GZIP_FEED        (1U << 27)
#define SDK_SERVICE_FLAG_CODEC_LZMA2            (1U << 28)
#define SDK_SERVICE_FLAG_CODEC_LZH              (1U << 29)
#define SDK_SERVICE_FLAG_CODEC_DECOMPRESS_BATCH (1U << 30)
#define SDK_SERVICE_FLAG_CRYPTO_X25519          (1U << 16)
#define SDK_SERVICE_FLAG_VIDEO_MPEG1            (1U << 16)
#define SDK_SERVICE_FLAG_VIDEO_MPEG_PS          (1U << 17)
#define SDK_SERVICE_FLAG_VIDEO_DIRECT_OVERLAY   (1U << 18)
#define SDK_SERVICE_FLAG_VIDEO_STREAMING_INPUT  (1U << 19)
#define SDK_SERVICE_FLAG_VIDEO_CORE1            (1U << 20)
#define SDK_SERVICE_FLAG_VIDEO_MEDIA_SESSION    (1U << 21)
#define SDK_SERVICE_FLAG_VIDEO_MEDIA_MP2        (1U << 22)
#define SDK_SERVICE_FLAG_VIDEO_EXPLICIT_PRESENT (1U << 23)
#define SDK_SERVICE_FLAG_VIDEO_TIMELINE_90KHZ   (1U << 24)
#define SDK_SERVICE_FLAG_VIDEO_PCM_RING_STATUS  (1U << 25)
#define SDK_SERVICE_FLAG_VIDEO_AUDIO_BIND       (1U << 26)
#define SDK_SERVICE_FLAG_VIDEO_WEBM_VP8         (1U << 27)
#define SDK_SERVICE_FLAG_VIDEO_WEBM_VP9         (1U << 28)
#define SDK_SERVICE_FLAG_VIDEO_MEDIA_OPUS       (1U << 29)
#define SDK_SERVICE_FLAG_VIDEO_MEDIA_VORBIS     (1U << 30)
/* MPEG-2 video in Program Stream, Transport Stream and Matroska files; AC-3,
 * LPCM, MP2, or no audio (a Transport Stream carries MP2 or none). */
#define SDK_SERVICE_FLAG_VIDEO_MPEG2            (1U << 31)

#define SDK_OP_NOP                     0x0000U
#define SDK_OP_QUERY_CAPS              0x0001U
#define SDK_OP_PING                    0x0002U
#define SDK_OP_QUERY_SERVICE           0x0004U
#define SDK_OP_QUERY_APERTURE_LAYOUT   0x0005U

/* A nonzero client id uses the otherwise-reserved high eleven entry-flag
 * bits. Requests without one are legacy unowned requests. */
#define SDK_ENTRY_CLIENT_ID_SHIFT       5U
#define SDK_ENTRY_CLIENT_ID_MASK        0xffe0U
#define SDK_ENTRY_CLIENT_ID_MAX \
	(SDK_ENTRY_CLIENT_ID_MASK >> SDK_ENTRY_CLIENT_ID_SHIFT)

#define SDK_OP_CLIENT_RELEASE           0x0006U
#define SDK_OP_CONSOLE_ENCODE          0x8200U

#define SDK_OP_ALLOC_SHARED            0x0100U
#define SDK_OP_FREE_SHARED             0x0101U
#define SDK_OP_MEM_FILL                0x0102U
#define SDK_OP_MEM_COPY                0x0103U

#define SDK_OP_ALLOC_SURFACE           0x0200U
#define SDK_OP_FREE_SURFACE            0x0201U
#define SDK_OP_MAP_FRAMEBUFFER_SURFACE 0x0202U
#define SDK_OP_FILL_SURFACE            0x0203U
#define SDK_OP_COPY_SURFACE            0x0204U
#define SDK_OP_QUERY_PALETTE           0x0205U

#define SDK_OP_SCALE_IMAGE             0x0400U
#define SDK_OP_DECODE_JPEG             0x0401U
#define SDK_OP_DECODE_PNG              0x0402U
#define SDK_OP_DECODE_GIF              0x0403U
#define SDK_OP_IMAGE_SESSION_BEGIN     0x0404U
#define SDK_OP_IMAGE_SESSION_FEED      0x0405U
#define SDK_OP_IMAGE_SESSION_CLOSE     0x0406U
#define SDK_OP_SCALE_IMAGE_CLIPPED     0x0407U
#define SDK_OP_IMAGE_ANIMATION_FRAME_NEXT 0x0408U
#define SDK_OP_IMAGE_ANIMATION_FRAME_PRESENT 0x0409U
#define SDK_OP_IMAGE_ANIMATION_FRAME_RETIRE 0x040aU
#define SDK_OP_IMAGE_ANIMATION_RESTART 0x040bU

#define SDK_OP_DECODE_MP3              0x0500U
#define SDK_OP_AUDIO_STREAM_BEGIN      0x0503U
#define SDK_OP_AUDIO_STREAM_FEED       0x0504U
#define SDK_OP_AUDIO_STREAM_READ       0x0505U
#define SDK_OP_AUDIO_STREAM_CLOSE      0x0506U
#define SDK_OP_AUDIO_STREAM_PLAY       0x0507U
#define SDK_OP_AUDIO_STREAM_STOP       0x0508U
/* Firmware-authoritative audio control plane (scenes, trims, metering).
 * SHORT-task dispatch with 48-byte inline payloads; the payloads mirror
 * the SDK ZZ9KAudio*Payload structs below byte-for-byte. Advertised
 * as SDK_CAP_AUDIO_CONTROL (sdk_service_catalog.h). */
#define SDK_OP_AUDIO_SCENE_SELECT      0x0509U
#define SDK_OP_AUDIO_SCENE_WRITE       0x050aU
#define SDK_OP_AUDIO_TRIM_SUBMIT       0x050bU
#define SDK_OP_AUDIO_METER_READ        0x050cU
#define SDK_OP_AUDIO_SCENE_SAVE        0x050dU
#define SDK_OP_AUDIO_CONTROL_STATE_GET 0x050eU
/* Audio fabric direct-ring producer plane (implemented in firmware
 * U3): the payloads mirror the SDK ZZ9KAudio*Payload structs below
 * byte-for-byte. Producers acquire generation-bound host-visible PCM
 * rings and publish cursors through shared control lines, so the
 * steady data path needs no synchronous mailbox work. Values
 * 0x050f..0x0511 belonged to the retired copy-submit lease
 * transport and are never reused. The on-hardware qualification gate
 * passed 2026-08-28 (docs/audio-fabric.md): the plane is now
 * advertised via SDK_CAP_AUDIO_FABRIC and
 * SDK_SERVICE_FLAG_AUDIO_FABRIC. */
#define SDK_OP_AUDIO_FABRIC_STATE_GET  0x0512U
#define SDK_OP_AUDIO_RING_ACQUIRE      0x0513U
#define SDK_OP_AUDIO_RING_RELEASE      0x0514U
#define SDK_OP_AUDIO_STREAM_GAIN       0x0515U
#define SDK_OP_AUDIO_STREAM_BEGIN_EX   0x0516U
#define SDK_OP_AUDIO_OUTPUT_CLOCK      0x0517U

/* Mirrors ZZ9KAudioOutputClockResultPayload. Retired and lead are
 * stereo transmitter frames; output_rate is the formatter rate. */
struct SDKAudioOutputClockResultPayload {
	uint8_t retired_hi[4];
	uint8_t retired_lo[4];
	uint8_t lead_hi[4];
	uint8_t lead_lo[4];
	uint8_t output_rate[4];
	uint8_t flags[4];
	uint8_t reserved[24];
};

/*
 * Wavetable voice engine (audio_voice_session.h). OPEN names three shared
 * buffers the caller owns (command ring, status block, upload staging) and
 * pins them for the life of the session. All fields are big-endian.
 * Mirrors the ZZ9KAudioVoice*Payload structs.
 */
#define SDK_OP_AUDIO_VOICE_OPEN        0x0518U
#define SDK_OP_AUDIO_VOICE_CLOSE       0x0519U
#define SDK_OP_AUDIO_VOICE_RESET       0x051AU
#define SDK_OP_AUDIO_VOICE_UPLOAD      0x051BU

struct SDKAudioVoiceOpenPayload {
	uint8_t ring_handle[4];
	uint8_t status_handle[4];
	uint8_t staging_handle[4];
	uint8_t bank_bytes[4];
	uint8_t lead_frames[4];
	uint8_t flags[4];
	uint8_t voices[4];
	uint8_t reserved[20];
};

struct SDKAudioVoiceOpenResultPayload {
	uint8_t session[4];
	uint8_t voices[4];
	uint8_t bank_bytes[4];
	uint8_t lead_frames[4];
	uint8_t lead_floor_frames[4];
	uint8_t lead_max_frames[4];
	uint8_t ring_records[4];
	uint8_t output_rate[4];
	uint8_t max_samples[4];
	uint8_t reserved[12];
};

/* CLOSE and RESET. */
struct SDKAudioVoiceSessionPayload {
	uint8_t session[4];
	uint8_t reserved[44];
};

struct SDKAudioVoiceUploadPayload {
	uint8_t session[4];
	uint8_t flags[4];
	uint8_t staging_offset[4];
	uint8_t bank_offset[4];
	uint8_t length[4];
	uint8_t sample_id[4];
	uint8_t sample_offset[4];
	uint8_t sample_length[4];
	uint8_t format[4];
	uint8_t reserved[12];
};

typedef char SDKAudioVoiceOpenPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioVoiceOpenPayload) == 48U) ? 1 : -1];
typedef char SDKAudioVoiceOpenResultPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioVoiceOpenResultPayload) == 48U) ? 1 : -1];
typedef char SDKAudioVoiceSessionPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioVoiceSessionPayload) == 48U) ? 1 : -1];
typedef char SDKAudioVoiceUploadPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioVoiceUploadPayload) == 48U) ? 1 : -1];

#define SDK_OP_DECOMPRESS              0x0600U
#define SDK_OP_DECOMPRESS_TEST         0x0601U
#define SDK_OP_DECOMPRESS_STREAM_BEGIN 0x0602U
#define SDK_OP_DECOMPRESS_STREAM_READ  0x0603U
#define SDK_OP_DECOMPRESS_STREAM_CLOSE 0x0604U
#define SDK_OP_DECOMPRESS_STREAM_FEED  0x0605U
#define SDK_OP_DECOMPRESS_BATCH        0x0606U

#define SDK_OP_CRYPTO_HASH             0x0800U
#define SDK_OP_CRYPTO_STREAM           0x0801U
#define SDK_OP_CRYPTO_AEAD             0x0802U
#define SDK_OP_CRYPTO_KX               0x0803U
#define SDK_CRYPTO_KX_X25519           1U
#define SDK_CRYPTO_KX_P256             2U

/* KX flags word. KEYGEN turns a P-256 request into scalar*G: `scalar` is the
 * private key, the peer point is ignored, and `dst` receives the full 65-byte
 * uncompressed public point. Any other flag value is rejected (UNSUPPORTED). */
#define SDK_CRYPTO_KX_FLAG_KEYGEN      1U

#define SDK_OP_CRYPTO_VERIFY           0x0804U
#define SDK_CRYPTO_VERIFY_ECDSA_P256_SHA256        1U
#define SDK_CRYPTO_VERIFY_RSA_PKCS1_2048_SHA256    2U

#define SDK_SERVICE_FLAG_CRYPTO_X25519     (1U << 16)
#define SDK_SERVICE_FLAG_CRYPTO_P256       (1U << 17)
#define SDK_SERVICE_FLAG_CRYPTO_ECDSA_P256 (1U << 18)
#define SDK_SERVICE_FLAG_CRYPTO_RSA_2048   (1U << 19)
#define SDK_SERVICE_FLAG_CRYPTO_AES_GCM    (1U << 20)
/* P-256 keygen (scalar*G -> full point) via the KX KEYGEN flag. Distinct from
 * CRYPTO_P256 (derive only), which shipped without keygen. */
#define SDK_SERVICE_FLAG_CRYPTO_P256_KEYGEN (1U << 21)
/* Modular exponentiation (SDK_OP_CRYPTO_MODPOW) for moduli up to
 * SDK_MODPOW_MAX_BYTES. */
#define SDK_SERVICE_FLAG_CRYPTO_MODPOW      (1U << 22)

/* Crypto verify payload: 48 bytes to match the inline mailbox entry size and
 * the SDK ZZ9KCryptoVerifyPayload byte-for-byte. All fields are big-endian
 * uint32_t encoded as byte arrays. The caller supplies a precomputed SHA-256
 * digest (hash_*), the signature (sig_*), and the public key (key_*). For
 * ECDSA-P256 the key buffer is the 65-byte uncompressed point and the
 * signature is raw r||s (64 bytes); for RSA-PKCS1-2048 the key buffer is the
 * 256-byte modulus followed by the 4-byte big-endian public exponent and the
 * signature is 256 bytes. */
struct SDKCryptoVerifyPayload {
	uint8_t algorithm[4];
	uint8_t hash_handle[4];
	uint8_t hash_offset[4];
	uint8_t hash_length[4];
	uint8_t sig_handle[4];
	uint8_t sig_offset[4];
	uint8_t sig_length[4];
	uint8_t key_handle[4];
	uint8_t key_offset[4];
	uint8_t key_length[4];
	uint8_t reserved[8];
};

/* Modular exponentiation: dst = base^exp mod m. base and dst are mod_length
 * bytes and exp is exp_length bytes, all big-endian unsigned; the modulus
 * must be odd and greater than 1 and the base lower than the modulus. It
 * runs only on core 1 (TASK_LONG): when core 1 cannot take it the front
 * answers BUSY instead of computing on core 0. 48 bytes, matching the SDK
 * ZZ9KCryptoModPowPayload byte for byte; flags must be 0. */
#define SDK_OP_CRYPTO_MODPOW           0x0805U

struct SDKCryptoModPowPayload {
	uint8_t base_handle[4];
	uint8_t base_offset[4];
	uint8_t exp_handle[4];
	uint8_t exp_offset[4];
	uint8_t exp_length[4];
	uint8_t mod_handle[4];
	uint8_t mod_offset[4];
	uint8_t mod_length[4];
	uint8_t dst_handle[4];
	uint8_t dst_offset[4];
	uint8_t flags[4];
	uint8_t reserved[4];
};

#define SDK_OP_DIAG_READ               0x0900U
#define SDK_OP_DIAG_TIMING             0x0901U
#define SDK_OP_DIAG_SCHED              0x0902U
#define SDK_OP_DIAG_MEMORY             0x0903U

#define SDK_OP_MODULE_STATUS           0x0a00U
#define SDK_OP_MINIGL_MODULE_ACQUIRE   0x0a01U
#define SDK_OP_MINIGL_MODULE_RELEASE   0x0a02U
#define SDK_MODULE_LOADED               0U
#define SDK_MODULE_MISSING              1U
#define SDK_MODULE_REJECTED_ABI         2U
#define SDK_MODULE_REJECTED_HASH        3U
#define SDK_MODULE_REJECTED_SLOT        4U
#define SDK_MODULE_REJECTED_SERVICE     5U
#define SDK_MODULE_FAULTED              6U
#define SDK_MODULE_AVAILABLE            7U
#define SDK_MODULE_LOADING              8U
#define SDK_MODULE_LOAD_FAILED          9U

struct SDKModuleStatusRequestPayload {
	uint8_t index[4];
	uint8_t reserved[44];
};

struct SDKModuleStatusPayload {
	uint8_t id[4];
	uint8_t version[4];
	uint8_t abi_version[4];
	uint8_t load_address[4];
	uint8_t image_size[4];
	uint8_t bss_size[4];
	uint8_t state[4];
	char name[16];
	/* LOADED: strong reference count. Other states: reason/missing service ID. */
	uint8_t detail[4];
};

/* 0x0b00..0x0b03 were the experimental legacy video-session ops (begin,
 * write, decode, close). They are retired and stay reserved: the firmware
 * answers them SDK_STATUS_UNSUPPORTED and never reuses the numbers. */
#define SDK_OP_MEDIA_SESSION_BEGIN     0x0b04U
#define SDK_OP_MEDIA_SESSION_WRITE     0x0b05U
#define SDK_OP_MEDIA_SESSION_DECODE    0x0b06U
#define SDK_OP_MEDIA_SESSION_AUDIO_READ 0x0b07U
#define SDK_OP_MEDIA_SESSION_PRESENT   0x0b08U
#define SDK_OP_MEDIA_SESSION_DISCARD   0x0b09U
#define SDK_OP_MEDIA_SESSION_STATUS    0x0b0aU
#define SDK_OP_MEDIA_SESSION_AUDIO_BIND 0x0b0bU
#define SDK_OP_MEDIA_SESSION_AUDIO_UNBIND 0x0b0cU
#define SDK_OP_MEDIA_SESSION_CLOSE     0x0b0dU
/* Binds a shared-buffer output (SDK_VIDEO_OUTPUT_SHARED_BUFFER) to a media
 * session. The video service advertises it with opcode_count >=
 * SDK_VIDEO_OPCODE_COUNT_SHARED_OUTPUT. */
#define SDK_OP_MEDIA_SESSION_OUTPUT_CONFIG 0x0b0eU
#define SDK_VIDEO_OPCODE_COUNT_SHARED_OUTPUT 15U

/* Subpicture layer of a media session, and the command that presents the
 * held copy of the last picture again. The video service advertises both
 * with opcode_count >= SDK_VIDEO_OPCODE_COUNT_SUBPICTURE. */
#define SDK_OP_MEDIA_SESSION_SUBPICTURE 0x0b0fU
#define SDK_OP_MEDIA_SESSION_REFRESH   0x0b10U
#define SDK_VIDEO_OPCODE_COUNT_SUBPICTURE 17U

#define SDK_OP_APP_QUERY               0x0c00U
#define SDK_OP_APP_CLAIM               0x0c01U
#define SDK_OP_APP_LOAD_BEGIN          0x0c02U
#define SDK_OP_APP_LOAD_CHUNK          0x0c03U
#define SDK_OP_APP_LOAD_END            0x0c04U
#define SDK_OP_APP_START               0x0c05U
#define SDK_OP_APP_STOP                0x0c06U
/* 0x0c07 and 0x0c08 are retired (the client reads the control block and
 * binds the display by completing AAR_OP_DISPLAY_OPEN). */
#define SDK_OP_APP_LIST                0x0c09U
#define SDK_OP_APP_RELEASE             0x0c0aU
#define SDK_OP_APP_KICK                0x0c0bU
/* AAR block-store administration for zz9k-blockstore. They follow the claim
 * ops in the app range, name no claim, and run inline on core 0; a firmware
 * update that owns the SD card makes them BUSY. Payloads and replies are in
 * block_store_admin.h. */
#define SDK_OP_APP_BLOCK_LIST          0x0c0cU
#define SDK_OP_APP_BLOCK_CREATE        0x0c0dU
#define SDK_OP_APP_BLOCK_CREATE_STATUS 0x0c0eU
#define SDK_OP_APP_BLOCK_DELETE        0x0c0fU
#define SDK_OP_APP_BLOCK_PROTECT       0x0c10U

struct SDKMediaSessionBeginPayload {
	uint8_t video_codec[4];
	uint8_t container[4];
	uint8_t width[4];
	uint8_t height[4];
	uint8_t output_format[4];
	uint8_t audio_codec[4];
	uint8_t pcm_ring_handle[4];
	uint8_t pcm_ring_capacity[4];
	uint8_t pcm_low_water_bytes[4];
	uint8_t pcm_high_water_bytes[4];
	uint8_t flags[4];
	uint8_t reserved[4];
};

struct SDKMediaSessionWritePayload {
	uint8_t session[4];
	uint8_t src_handle[4];
	uint8_t src_offset[4];
	uint8_t src_length[4];
	uint8_t flags[4];
	uint8_t reserved[28];
};

struct SDKMediaSessionCommandPayload {
	uint8_t session[4];
	uint8_t value_hi[4];
	uint8_t value_lo[4];
	uint8_t flags[4];
	uint8_t reserved[32];
};

struct SDKMediaSessionStatusPayload {
	uint8_t session[4];
	uint8_t page[4];
	uint8_t flags[4];
	uint8_t reserved[36];
};

struct SDKMediaSessionMainResultPayload {
	uint8_t session[4];
	uint8_t state[4];
	uint8_t width[4];
	uint8_t height[4];
	uint8_t frame_rate_num[4];
	uint8_t frame_rate_den[4];
	uint8_t frame_number[4];
	uint8_t video_pts_hi[4];
	uint8_t video_pts_lo[4];
	uint8_t bytes_accepted[4];
	uint8_t bytes_written[4];
	uint8_t flags[4];
};

struct SDKMediaSessionAudioResultPayload {
	uint8_t session[4];
	uint8_t state[4];
	uint8_t sample_rate[4];
	uint8_t channels[4];
	uint8_t sample_format[4];
	uint8_t pcm_produced_hi[4];
	uint8_t pcm_produced_lo[4];
	uint8_t pcm_acknowledged_hi[4];
	uint8_t pcm_acknowledged_lo[4];
	uint8_t audio_pts_hi[4];
	uint8_t audio_pts_lo[4];
	uint8_t flags[4];
};

struct SDKMediaSessionOutputPayload {
	uint8_t session[4];
	uint8_t buffer_handle[4];
	uint8_t buffer_offset[4];
	uint8_t slot_stride[4];
	uint8_t width[4];
	uint8_t height[4];
	uint8_t format[4];
	uint8_t pitch[4];
	uint8_t flags[4];
	uint8_t palette_handle[4];
	uint8_t palette_offset[4];
	uint8_t reserved[4];
};

/* command selects the meaning of the ten argument words; see
 * SDK_MEDIA_SUBPICTURE_CMD_*. A 64-bit PTS takes two words, hi then lo. */
struct SDKMediaSessionSubpicturePayload {
	uint8_t session[4];
	uint8_t command[4];
	uint8_t arg[10][4];
};

struct SDKMediaSessionStatusResultPayload {
	uint8_t session[4];
	uint8_t state[4];
	uint8_t page[4];
	uint8_t flags[4];
	uint8_t value0_hi[4];
	uint8_t value0_lo[4];
	uint8_t value1_hi[4];
	uint8_t value1_lo[4];
	uint8_t value2_hi[4];
	uint8_t value2_lo[4];
	uint8_t value3_hi[4];
	uint8_t value3_lo[4];
};

typedef char SDKMediaSessionBeginPayload_must_be_48_bytes[
	(sizeof(struct SDKMediaSessionBeginPayload) == 48U) ? 1 : -1];
typedef char SDKMediaSessionWritePayload_must_be_48_bytes[
	(sizeof(struct SDKMediaSessionWritePayload) == 48U) ? 1 : -1];
typedef char SDKMediaSessionCommandPayload_must_be_48_bytes[
	(sizeof(struct SDKMediaSessionCommandPayload) == 48U) ? 1 : -1];
typedef char SDKMediaSessionStatusPayload_must_be_48_bytes[
	(sizeof(struct SDKMediaSessionStatusPayload) == 48U) ? 1 : -1];
typedef char SDKMediaSessionMainResultPayload_must_be_48_bytes[
	(sizeof(struct SDKMediaSessionMainResultPayload) == 48U) ? 1 : -1];
typedef char SDKMediaSessionAudioResultPayload_must_be_48_bytes[
	(sizeof(struct SDKMediaSessionAudioResultPayload) == 48U) ? 1 : -1];
typedef char SDKMediaSessionOutputPayload_must_be_48_bytes[
	(sizeof(struct SDKMediaSessionOutputPayload) == 48U) ? 1 : -1];
typedef char SDKMediaSessionSubpicturePayload_must_be_48_bytes[
	(sizeof(struct SDKMediaSessionSubpicturePayload) == 48U) ? 1 : -1];
typedef char SDKMediaSessionStatusResultPayload_must_be_48_bytes[
	(sizeof(struct SDKMediaSessionStatusResultPayload) == 48U) ? 1 : -1];

/* Firmware-authoritative audio control plane vocabulary and payloads
 * (opcodes 0x0509+). All payload fields big-endian, 48 bytes to match
 * the inline mailbox entry size and the SDK ZZ9KAudio*Payload structs
 * byte-for-byte. Advertised as SDK_CAP_AUDIO_CONTROL and
 * SDK_SERVICE_FLAG_AUDIO_CONTROL. */

#define SDK_AUDIO_SCENE_COUNT        8U

/* SDK_OP_AUDIO_SCENE_WRITE stages one parameter per call; the param id
 * fixes the value word's semantics. Pair values pack like the historical
 * AP_DSP_SET_VOLUMES register convention: low byte = channel 1,
 * high byte = channel 2. */
#define SDK_AUDIO_SCENE_PARAM_LPF        1U  /* cutoff, Hz */
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_1  2U  /* gain 0..100, 50 = 0 dB */
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_2  3U
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_3  4U
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_4  5U
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_5  6U
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_6  7U
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_7  8U
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_8  9U
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_9  10U
#define SDK_AUDIO_SCENE_PARAM_EQ_BAND_10 11U
#define SDK_AUDIO_SCENE_PARAM_PREFACTOR  12U
#define SDK_AUDIO_SCENE_PARAM_VOLUME     13U /* 0..100, 100 = 0 dB
                                               * (audio_adau_set_vol_pan
                                               * range; the pair params
                                               * BASELINE/trim use the
                                               * 0..255 mixer scale) */
#define SDK_AUDIO_SCENE_PARAM_PAN        14U
#define SDK_AUDIO_SCENE_PARAM_BASELINE   15U /* operator Paula/AX pair;
                                               * scene index is ignored */
#define SDK_AUDIO_SCENE_PARAM_NAME       16U /* scene name chunk: bits
                                               * 15..8 = first char,
                                               * 7..0 = second char,
                                               * both printable ASCII
                                               * (0x20-0x7E) or 0x00;
                                               * a 0x0000 chunk is the
                                               * terminator. A rename
                                               * stages the complete
                                               * name as up to 8
                                               * chunks (16 chars
                                               * incl. the NUL), then
                                               * commits ONCE: the
                                               * first NAME chunk of
                                               * a draft clears the
                                               * name and lands at
                                               * chunk 0, extra
                                               * terminator chunks
                                               * after the first are
                                               * ignored (zero-padding
                                               * is safe), and a
                                               * non-terminator chunk
                                               * after the terminator
                                               * restarts at chunk 0.
                                               * A NAME-only commit
                                               * issues zero DSP
                                               * writes. */
#define SDK_AUDIO_SCENE_PARAM_CALIBRATION 17U /* per-card measured clean
                                               * ceilings: Paula low 16,
                                               * AX high 16; scene ignored */
#define SDK_AUDIO_SCENE_PARAM_SEPARATION  18U /* stereo separation, 0..100
                                               * percent: 100 is full
                                               * stereo, 0 is mono. The
                                               * operator setting for the
                                               * whole card output (Paula
                                               * and AX); scene index is
                                               * ignored */

#define SDK_AUDIO_SEPARATION_MAX 100U

#define SDK_AUDIO_CEILING_MIN 1U
#define SDK_AUDIO_CEILING_MAX 4095U
#define SDK_AUDIO_CALIBRATION_PAULA(w) ((uint32_t)(w) & 0xffffU)
#define SDK_AUDIO_CALIBRATION_AX(w) (((uint32_t)(w) >> 16) & 0xffffU)
#define SDK_AUDIO_CALIBRATION_PACK(paula, ax) \
	((uint32_t)((uint32_t)(uint16_t)(paula) | \
	 ((uint32_t)(uint16_t)(ax) << 16)))

/* Staged edits accumulate firmware-side; COMMIT asks for one atomic
 * glitch-free commit (fade -> ordered verified writes -> restore) of
 * everything staged for that scene. */
#define SDK_AUDIO_SCENE_WRITE_FLAG_COMMIT (1U << 0)

/* Balance words: two 0..255 volumes (127 = 0 dB each) in one word,
 * AP_DSP_SET_VOLUMES packing (low byte = Paula/ch1, high = AX/ch2). */
#define SDK_AUDIO_BALANCE_NEUTRAL    0x7f7fU
#define SDK_AUDIO_BALANCE_CH1(w)     ((uint32_t)(w) & 0xffU)
#define SDK_AUDIO_BALANCE_CH2(w)     (((uint32_t)(w) >> 8) & 0xffU)
#define SDK_AUDIO_BALANCE_PACK(ch1, ch2) \
	((uint32_t)((uint32_t)(uint8_t)(ch1) | \
	 ((uint32_t)(uint8_t)(ch2) << 8)))

/* SDK_OP_AUDIO_TRIM_SUBMIT result flag: the requested balance was
 * bounded by scene policy; balance_bound carries the bound applied. */
#define SDK_AUDIO_TRIM_RESULT_BOUNDED (1U << 0)

#define SDK_AUDIO_METER_DIRECTION_OUTPUT  1U
#define SDK_AUDIO_METER_DIRECTION_CAPTURE 2U

/* Active source identity per direction; 0 is the legacy/unknown default
 * for owners that predate the control plane. */
#define SDK_AUDIO_METER_IDENTITY_UNKNOWN    0U
#define SDK_AUDIO_METER_IDENTITY_AHI        1U
#define SDK_AUDIO_METER_IDENTITY_MEDIA      2U
#define SDK_AUDIO_METER_IDENTITY_SDK_STREAM 3U

/* This meter read reset the per-direction peak-hold (read-and-clear). */
#define SDK_AUDIO_METER_RESULT_HOLD_RESET (1U << 0)

/* SDK_OP_AUDIO_SCENE_SAVE result status word. The save runs as a
 * non-blocking machine: QUEUED means it started (possibly waiting for
 * a DSP commit to settle) -- poll SDK_OP_AUDIO_CONTROL_STATE_GET's
 * save_status for the final outcome. BUSY means a previous save is
 * still running and this one was not started. */
#define SDK_AUDIO_SCENE_SAVE_OK       0U
#define SDK_AUDIO_SCENE_SAVE_REJECTED 1U /* failed boundary validation */
#define SDK_AUDIO_SCENE_SAVE_IO_ERROR 2U /* temp-then-replace failed */
#define SDK_AUDIO_SCENE_SAVE_QUEUED   3U /* started; watch state save_status */
#define SDK_AUDIO_SCENE_SAVE_BUSY     4U /* refused: a save is running */

/* SDK_OP_AUDIO_CONTROL_STATE_GET result flags: the current trim was
 * bounded by scene policy, and the separation word is valid (firmware
 * that predates stereo separation reports zero there with the flag
 * clear). */
#define SDK_AUDIO_CONTROL_FLAG_TRIM_BOUNDED (1U << 0)
#define SDK_AUDIO_CONTROL_FLAG_SEPARATION   (1U << 1)

struct SDKAudioSceneSelectPayload {
	uint8_t scene[4];
	uint8_t flags[4];
	uint8_t reserved[40];
};

/* Stage one parameter of one scene; firmware accumulates. COMMIT asks
 * for one atomic glitch-free commit of the staged group. */
struct SDKAudioSceneWritePayload {
	uint8_t scene[4];
	uint8_t param[4];
	uint8_t value[4];
	uint8_t flags[4];
	uint8_t reserved[32];
};

/* Owner source trim on top of the operator baseline. */
struct SDKAudioTrimSubmitPayload {
	uint8_t balance[4];
	uint8_t flags[4];
	uint8_t reserved[40];
};

struct SDKAudioTrimResultPayload {
	uint8_t balance_applied[4];
	uint8_t balance_bound[4];
	uint8_t flags[4];
	uint8_t reserved[36];
};

struct SDKAudioMeterReadPayload {
	uint8_t direction[4];
	uint8_t flags[4];
	uint8_t reserved[40];
};

/* One framed, non-tearing snapshot of one direction. All frames of a
 * snapshot carry the same generation; differing generations across
 * frames mean the read tore and must be retried. Peaks are unsigned
 * 16.16 (0x00010000 = digital full scale); counters saturate, never
 * wrap. frame_count is 1 while the whole state fits here; future
 * extensions raise it and append frames. */
struct SDKAudioMeterResultPayload {
	uint8_t direction[4];
	uint8_t generation[4];
	uint8_t frame[4];
	uint8_t frame_count[4];
	uint8_t flags[4];
	uint8_t identity[4];
	uint8_t clip_count[4];
	uint8_t underrun_count[4];
	uint8_t overrun_count[4];
	uint8_t gain_reduction_events[4];
	uint8_t peak_hold_ch1[4];
	uint8_t peak_hold_ch2[4];
};

struct SDKAudioSceneSavePayload {
	uint8_t scene[4];
	uint8_t flags[4];
	uint8_t reserved[40];
};

struct SDKAudioSceneSaveResultPayload {
	uint8_t status[4];
	uint8_t scene[4];
	uint8_t flags[4];
	uint8_t reserved[36];
};

struct SDKAudioControlStateGetPayload {
	uint8_t flags[4];
	uint8_t reserved[44];
};

/* active_scene is the current index; baseline and trim are packed
 * balance words. ceiling is the enforced boundary in AX-equivalent
 * mixer units. ceiling_paula and ceiling_ax are persisted measured
 * clean ceilings. separation is the stereo separation percent
 * (0..100), valid when SDK_AUDIO_CONTROL_FLAG_SEPARATION is set;
 * save_status remains the append-only tail word. */
struct SDKAudioControlStateResultPayload {
	uint8_t active_scene[4];
	uint8_t scene_count[4];
	uint8_t baseline[4];
	uint8_t trim[4];
	uint8_t ceiling[4];
	uint8_t flags[4];
	uint8_t ceiling_paula[4];
	uint8_t ceiling_ax[4];
	uint8_t separation[4];
	uint8_t reserved[8];
	uint8_t save_status[4];
};

typedef char SDKAudioSceneSelectPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioSceneSelectPayload) == 48U) ? 1 : -1];
typedef char SDKAudioSceneWritePayload_must_be_48_bytes[
	(sizeof(struct SDKAudioSceneWritePayload) == 48U) ? 1 : -1];
typedef char SDKAudioTrimSubmitPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioTrimSubmitPayload) == 48U) ? 1 : -1];
typedef char SDKAudioTrimResultPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioTrimResultPayload) == 48U) ? 1 : -1];
typedef char SDKAudioMeterReadPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioMeterReadPayload) == 48U) ? 1 : -1];
typedef char SDKAudioMeterResultPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioMeterResultPayload) == 48U) ? 1 : -1];
typedef char SDKAudioSceneSavePayload_must_be_48_bytes[
	(sizeof(struct SDKAudioSceneSavePayload) == 48U) ? 1 : -1];
typedef char SDKAudioSceneSaveResultPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioSceneSaveResultPayload) == 48U) ? 1 : -1];
typedef char SDKAudioControlStateGetPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioControlStateGetPayload) == 48U) ? 1 : -1];
typedef char SDKAudioControlStateResultPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioControlStateResultPayload) == 48U) ? 1 : -1];
typedef char SDKAudioControlStateSaveStatus_must_be_at_offset_44[
	(offsetof(struct SDKAudioControlStateResultPayload, save_status) == 44U) ?
		1 : -1];

/* Firmware-authoritative audio fabric direct-ring plane vocabulary
 * and payloads (opcodes 0x0512+). All mailbox payload fields are
 * big-endian, 48 bytes to match the inline mailbox entry size and
 * the SDK ZZ9KAudio*Payload structs byte-for-byte. The control lines
 * below are NOT mailbox payloads: they live in board-visible shared
 * memory beside the granted PCM ring and mirror ZZ9KAudioRingProducer
 * Line / ZZ9KAudioRingFirmwareLine byte-for-byte. The plane is
 * advertised as SDK_CAP_AUDIO_FABRIC and SDK_SERVICE_FLAG_AUDIO_FABRIC. */

/* Control-block geometry (KTD1): two ownership-separated 64-byte
 * lines, each occupying one cache line at
 * SDK_AUDIO_RING_CONTROL_ALIGN. The producer line is written only by
 * the producer, the firmware line only by firmware. Every field is a
 * big-endian 32-bit word; the 64-bit cursors are hi/lo word pairs
 * covered by the line's seqlock. The producer line sits at control
 * offset +0, the firmware line at +64. */
#define SDK_AUDIO_RING_CONTROL_LINE_SIZE 64U
#define SDK_AUDIO_RING_CONTROL_SIZE      128U
#define SDK_AUDIO_RING_CONTROL_ALIGN     64U

/* Fixed period geometry of the bypass compositor: one 20-ms period
 * of 48 kHz stereo S16LE is 3840 bytes. Firmware consumes complete
 * periods only (R7), and a granted ring capacity is a whole number
 * of periods. */
#define SDK_AUDIO_RING_PERIOD_BYTES 3840U
#define SDK_AUDIO_RING_PERIOD_US    20000U

/* Sample contract of a granted ring. The bypass path consumes 48 kHz
 * stereo S16LE only; the enumerated word leaves room for future
 * conversion-bearing contracts without moving any field. */
#define SDK_AUDIO_RING_CONTRACT_NONE             0U
#define SDK_AUDIO_RING_CONTRACT_48K_STEREO_S16LE 1U
#define SDK_AUDIO_RING_CONTRACT_SOURCE_RATE_STEREO_S16LE 2U
#define SDK_AUDIO_RING_CONTRACT_SOURCE_RATE_STEREO_S16BE 4U
/* Compressed-stream contract of a CODEC lease (flag bit 3): the ring
 * bytes are a file stream, not PCM, and the card decodes them. */
#define SDK_AUDIO_RING_CONTRACT_CODEC_STREAM 8U

/* Acquire-request flags. SOURCE_RATE makes the carved
 * source_rate_hz word meaningful: the lease delivers stereo S16 at
 * that rate and the compositor converts per-slot with the qualified
 * kernel (AHI migration). SOURCE_S16BE names m68k-native order; the
 * firmware swaps before the FIR. Without that bit the source is
 * S16LE. Accepted rates (fabric_rate_known):
 * 8000/12000/16000/22050/24000/32000/44100/48000 Hz. Advertised through
 * SDK_SERVICE_FLAG_AUDIO_FABRIC_RATE; firmware without it still
 * rejects any nonzero flags word with SDK_STATUS_BAD_REQUEST. */
#define SDK_AUDIO_RING_ACQUIRE_FLAG_SOURCE_RATE (1U << 0)
#define SDK_AUDIO_RING_ACQUIRE_FLAG_SOURCE_S16BE (1U << 1)
/* IDLE_PAUSED: the heartbeat timeout does not run while the producer
 * line carries PAUSED. For a client that cannot publish while the host
 * operating system is active (a WHDLoad audio plugin), which pauses its
 * lease before the host leaves it. The lease still ends on release, on
 * a cursor fault, on an Amiga reset, and 2000 ms after the producer
 * clears PAUSED without a heartbeat. Valid with or without SOURCE_RATE;
 * firmware without it answers BAD_REQUEST. */
#define SDK_AUDIO_RING_ACQUIRE_FLAG_IDLE_PAUSED (1U << 2)
/* CODEC: the ring carries a compressed elementary file stream (MP3, FLAC,
 * Ogg Vorbis) or raw PCM that the card decodes, resamples to the 48 kHz
 * output domain and mixes into the lease's slot. The producer announces
 * each stream with a start marker in the producer line (stream_seq and
 * the words after it) and firmware reports decode progress in the
 * firmware line. Valid alone or with IDLE_PAUSED; combining it with
 * SOURCE_RATE or SOURCE_S16BE, or a nonzero source_rate_hz, is
 * BAD_REQUEST. Firmware without it answers BAD_REQUEST. The layout is in
 * docs/audio-fabric.md. */
#define SDK_AUDIO_RING_ACQUIRE_FLAG_CODEC (1U << 3)
#define SDK_AUDIO_RING_ACQUIRE_FLAG_KNOWN \
	(SDK_AUDIO_RING_ACQUIRE_FLAG_SOURCE_RATE | \
	 SDK_AUDIO_RING_ACQUIRE_FLAG_SOURCE_S16BE | \
	 SDK_AUDIO_RING_ACQUIRE_FLAG_IDLE_PAUSED | \
	 SDK_AUDIO_RING_ACQUIRE_FLAG_CODEC)

/* Highest leaseable direct-ring slot index. Slot 0 is the firmware
 * pump and is never granted; the acquire result's slot_count reports
 * the actual leaseable count for the active bus mode (two on Zorro
 * III, one on Zorro II). */
#define SDK_AUDIO_RING_SLOT_MAX 2U

/* Producer-line flags. PAUSED suppresses cursor progress but never
 * suspends the heartbeat (R12). Firmware rejects lines carrying
 * unknown flag bits. */
#define SDK_AUDIO_RING_PRODUCER_FLAG_PAUSED (1U << 0)
#define SDK_AUDIO_RING_PRODUCER_FLAG_KNOWN \
	SDK_AUDIO_RING_PRODUCER_FLAG_PAUSED

/* Firmware-line status. REVOKED_HEARTBEAT and FAULT_CURSOR both
 * invalidate the generation: consumption stops and the slot may be
 * re-acquired without a card reset (R13, KTD4). */
#define SDK_AUDIO_RING_STATUS_OK                0U
#define SDK_AUDIO_RING_STATUS_REVOKED_HEARTBEAT 1U
#define SDK_AUDIO_RING_STATUS_FAULT_CURSOR      2U

/* Stream codec ids of the producer line's stream_codec word. PCM is
 * stereo S16LE at stream_param Hz (0 means 44100). MP3, FLAC and VORBIS
 * equal SDK_AUDIO_CODEC_*. NONE flushes and leaves the lease idle. */
#define SDK_AUDIO_RING_CODEC_PCM    0U
#define SDK_AUDIO_RING_CODEC_MP3    1U
#define SDK_AUDIO_RING_CODEC_FLAC   2U
#define SDK_AUDIO_RING_CODEC_VORBIS 3U
#define SDK_AUDIO_RING_CODEC_NONE   0xffffffffU

/* Producer-line stream_flags. APPEND continues the running stream without
 * flushing: it ends at stream_start and the new stream follows with no
 * dropped audio. END says the stream's last byte is write_cursor - 1. */
#define SDK_AUDIO_RING_STREAM_FLAG_APPEND (1U << 0)
#define SDK_AUDIO_RING_STREAM_FLAG_END    (1U << 1)
#define SDK_AUDIO_RING_STREAM_FLAG_KNOWN \
	(SDK_AUDIO_RING_STREAM_FLAG_APPEND | SDK_AUDIO_RING_STREAM_FLAG_END)

/* Firmware-line decode_state of a CODEC lease. */
#define SDK_AUDIO_RING_DECODE_IDLE    0U
#define SDK_AUDIO_RING_DECODE_RUNNING 1U
#define SDK_AUDIO_RING_DECODE_DRAINED 2U
#define SDK_AUDIO_RING_DECODE_ERROR   3U

/* Firmware-line decode_error of a CODEC lease in the ERROR state. */
#define SDK_AUDIO_RING_DECODE_ERR_NONE        0U
#define SDK_AUDIO_RING_DECODE_ERR_BAD_CODEC   1U
#define SDK_AUDIO_RING_DECODE_ERR_BAD_MARKER  2U
#define SDK_AUDIO_RING_DECODE_ERR_UNSUPPORTED 3U
#define SDK_AUDIO_RING_DECODE_ERR_CORRUPT     4U
#define SDK_AUDIO_RING_DECODE_ERR_NO_MEMORY   5U
#define SDK_AUDIO_RING_DECODE_ERR_EMPTY       6U

/* Heartbeat age reported by FABRIC_STATE_GET when firmware has no
 * measurement for the slot (free, or not yet wired by the
 * direct-ring lifecycle). */
#define SDK_AUDIO_RING_HEARTBEAT_UNKNOWN 0xffffffffU

/* Per-slot status reported by SDK_OP_AUDIO_FABRIC_STATE_GET. */
#define SDK_AUDIO_FABRIC_SLOT_FREE    0U
#define SDK_AUDIO_FABRIC_SLOT_LEASED  1U
#define SDK_AUDIO_FABRIC_SLOT_ACTIVE  2U
#define SDK_AUDIO_FABRIC_SLOT_REVOKED 3U

/* Producer-owned control line. sequence is the even/odd seqlock
 * (even = a stable snapshot, odd = an update in flight). generation
 * must match the active lease or firmware ignores the line (R4).
 * write_cursor is the monotonic 64-bit count of PCM bytes made
 * visible to firmware, published only after the matching PCM bytes
 * are committed (R6). heartbeat is a producer-refreshed liveness
 * token: any change refreshes it, and firmware measures its age
 * against its own clock (R11). flags carries
 * SDK_AUDIO_RING_PRODUCER_FLAG_*.
 *
 * The words from stream_seq on are the stream marker. Every lease honours
 * a changed stream_seq as a flush mark; a CODEC lease also starts the
 * announced stream. stream_seq 0 is no marker. stream_start is the byte
 * cursor of the stream's first byte (the producer's write cursor when it
 * began the stream); bytes below it are discarded unread. It must lie
 * between the credit cursor the lease publishes and the write cursor,
 * whatever PCM is staged but not yet credited. stream_param is
 * the PCM sample rate for SDK_AUDIO_RING_CODEC_PCM (0 means 44100) and
 * zero for the other codecs. */
struct SDKAudioRingProducerLine {
	uint8_t sequence[4];
	uint8_t generation[4];
	uint8_t write_cursor_hi[4];
	uint8_t write_cursor_lo[4];
	uint8_t heartbeat[4];
	uint8_t flags[4];
	uint8_t stream_seq[4];
	uint8_t stream_codec[4];
	uint8_t stream_start_hi[4];
	uint8_t stream_start_lo[4];
	uint8_t stream_flags[4];
	uint8_t stream_param[4];
	uint8_t stream_gain[4];
	uint8_t reserved[12];
};

/* Firmware-owned control line. sequence is the even/odd seqlock.
 * generation mirrors the lease the credits belong to: a differing
 * generation means the lease was revoked and the credits are void.
 * consumed_cursor is the monotonic 64-bit count of PCM bytes
 * firmware has consumed -- ring credit the producer may overwrite
 * (R7). status is a SDK_AUDIO_RING_STATUS_* value.
 *
 * On a CODEC lease consumed_cursor counts the compressed bytes the decoder
 * has taken from the ring. stream_seq is the marker the firmware has
 * latched (a plain lease echoes its last flush mark). decode_state,
 * decode_error, decoded_rate and decoded_channels describe the latched
 * stream; they stay zero on a plain lease. */
struct SDKAudioRingFirmwareLine {
	uint8_t sequence[4];
	uint8_t generation[4];
	uint8_t consumed_cursor_hi[4];
	uint8_t consumed_cursor_lo[4];
	uint8_t status[4];
	uint8_t stream_seq[4];
	uint8_t decode_state[4];
	uint8_t decode_error[4];
	uint8_t decoded_rate[4];
	uint8_t decoded_channels[4];
	uint8_t reserved[24];
};

/* Producer intent for one direct-ring slot (SDK_OP_AUDIO_RING_ACQUIRE).
 * identity reuses the meter vocabulary (SDK_AUDIO_METER_IDENTITY_*);
 * gain is the single 0..255 mixer scale (128 = unity). flags carries
 * SDK_AUDIO_RING_ACQUIRE_FLAG_*: zero is the original bypass acquire
 * (48 kHz stereo S16LE), SOURCE_RATE names a conversion-bearing
 * source rate in the carved word. Unknown bits, an off-vocabulary
 * rate, or a rate without the flag are rejected
 * SDK_STATUS_BAD_REQUEST. */
struct SDKAudioRingAcquirePayload {
	uint8_t slot[4];
	uint8_t identity[4];
	uint8_t gain[4];
	uint8_t flags[4];
	uint8_t source_rate_hz[4];
	uint8_t reserved[28];
};

/* The generation-bound grant (R1, R3): every address and capacity
 * the producer may use is derived from this result -- clients never
 * hard-code board offsets or ring sizes. ring_offset and
 * control_offset are board-visible offsets of the PCM ring and the
 * 128-byte control block, both inside the active board aperture and
 * non-overlapping with every other granted range (R2). ring_capacity
 * is a whole number of periods. period_bytes/period_us pin the
 * 3840-byte 20-ms geometry; sample_contract is a
 * SDK_AUDIO_RING_CONTRACT_* value. gain_applied is the
 * scene-composed scale the lease actually runs at: a reduced request
 * is REPORTED -- with SDK_AUDIO_RING_RESULT_GAIN_BOUNDED in flags --
 * never silently clamped (the trim-bound pattern). slot_count is the
 * actual leaseable slot count for the active bus mode (R10), and
 * flags names the bus so Zorro II compact grants are visible as
 * such. generation is the revocation token: release and every
 * control-line publication carry it, and firmware rejects state
 * whose generation differs (R4). */
struct SDKAudioRingAcquireResultPayload {
	uint8_t slot[4];
	uint8_t generation[4];
	uint8_t ring_offset[4];
	uint8_t ring_capacity[4];
	uint8_t control_offset[4];
	uint8_t period_bytes[4];
	uint8_t period_us[4];
	uint8_t sample_contract[4];
	uint8_t gain_applied[4];
	uint8_t slot_count[4];
	uint8_t flags[4];
	uint8_t source_rate[4];
};

/* Surrender a direct-ring slot (SDK_OP_AUDIO_RING_RELEASE). slot +
 * generation identify the grant exactly as acquired; releasing a
 * stale generation is idempotent (the slot may already have been
 * revoked). flags is REQUIRED ZERO. No result payload is reserved:
 * the completion status is the whole contract. */
struct SDKAudioRingReleasePayload {
	uint8_t slot[4];
	uint8_t generation[4];
	uint8_t flags[4];
	uint8_t reserved[36];
};

/* Request one slot's fabric state; slot selects the compositor slot
 * to report (0 = the pump). */
struct SDKAudioFabricStateGetPayload {
	uint8_t slot[4];
	uint8_t flags[4];
	uint8_t reserved[40];
};

/* One framed, non-tearing snapshot of one slot (R16): all words of a
 * read carry the same generation; a differing generation across
 * reads means the snapshot tore and must be retried. state is a
 * SDK_AUDIO_FABRIC_SLOT_* value (REVOKED = the generation was
 * invalidated by heartbeat expiry or a cursor fault). heartbeat_ms
 * is the firmware-measured age of the producer's heartbeat token
 * (SDK_AUDIO_RING_HEARTBEAT_UNKNOWN while free or unmeasured).
 * cursor_write/cursor_read are the full 64-bit monotonic
 * produced/consumed byte cursors of the slot's ring.
 * starvation_count saturates, never wraps. peak is the slot's source
 * peak-hold, unsigned 16.16 (0x00010000 = digital full scale),
 * consumed by a SDK_AUDIO_FABRIC_STATE_HOLD_RESET read per the
 * scene-meter convention (the next compositor source read opens a
 * fresh window); clip counts at-rail source regions and is monotonic
 * within the lease. */
struct SDKAudioFabricStateResultPayload {
	uint8_t slot[4];
	uint8_t generation[4];
	uint8_t state[4];
	uint8_t heartbeat_ms[4];
	uint8_t cursor_write_hi[4];
	uint8_t cursor_write_lo[4];
	uint8_t cursor_read_hi[4];
	uint8_t cursor_read_lo[4];
	uint8_t starvation_count[4];
	uint8_t flags[4];
	uint8_t peak[4];
	uint8_t clip[4];
};

/* Acquire-result flags: the scene composition reduced the requested
 * gain (see gain_applied), and the grant lives on the Zorro II
 * single-slot compact geometry. */
#define SDK_AUDIO_RING_RESULT_GAIN_BOUNDED (1U << 0)
#define SDK_AUDIO_RING_RESULT_BUS_ZORRO2   (1U << 1)

/* FABRIC_STATE_GET request flag: consume the slot's peak-hold
 * window on this read (mirrors SDK_AUDIO_METER_RESULT_HOLD_RESET);
 * the result's flags word echoes it when the read consumed it. */
#define SDK_AUDIO_FABRIC_STATE_HOLD_RESET (1U << 0)

typedef char SDKAudioRingAcquirePayload_must_be_48_bytes[
	(sizeof(struct SDKAudioRingAcquirePayload) == 48U) ? 1 : -1];
typedef char SDKAudioRingAcquireResultPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioRingAcquireResultPayload) == 48U) ? 1 : -1];
typedef char SDKAudioRingReleasePayload_must_be_48_bytes[
	(sizeof(struct SDKAudioRingReleasePayload) == 48U) ? 1 : -1];
typedef char SDKAudioFabricStateGetPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioFabricStateGetPayload) == 48U) ? 1 : -1];
typedef char SDKAudioFabricStateResultPayload_must_be_48_bytes[
	(sizeof(struct SDKAudioFabricStateResultPayload) == 48U) ? 1 : -1];
typedef char SDKAudioRingProducerLineIsOneCacheLine[
	(sizeof(struct SDKAudioRingProducerLine) ==
	 SDK_AUDIO_RING_CONTROL_LINE_SIZE) ? 1 : -1];
typedef char SDKAudioRingFirmwareLineIsOneCacheLine[
	(sizeof(struct SDKAudioRingFirmwareLine) ==
	 SDK_AUDIO_RING_CONTROL_LINE_SIZE) ? 1 : -1];
typedef char SDKAudioRingProducerLineFieldOffsets[
	(offsetof(struct SDKAudioRingProducerLine, generation) == 4U &&
	 offsetof(struct SDKAudioRingProducerLine, write_cursor_hi) == 8U &&
	 offsetof(struct SDKAudioRingProducerLine, write_cursor_lo) == 12U &&
	 offsetof(struct SDKAudioRingProducerLine, heartbeat) == 16U &&
	 offsetof(struct SDKAudioRingProducerLine, flags) == 20U) ? 1 : -1];
typedef char SDKAudioRingFirmwareLineFieldOffsets[
	(offsetof(struct SDKAudioRingFirmwareLine, generation) == 4U &&
	 offsetof(struct SDKAudioRingFirmwareLine, consumed_cursor_hi) == 8U &&
	 offsetof(struct SDKAudioRingFirmwareLine, consumed_cursor_lo) == 12U &&
	 offsetof(struct SDKAudioRingFirmwareLine, status) == 16U) ? 1 : -1];
typedef char SDKAudioRingProducerLineStreamOffsets[
	(offsetof(struct SDKAudioRingProducerLine, stream_seq) == 24U &&
	 offsetof(struct SDKAudioRingProducerLine, stream_codec) == 28U &&
	 offsetof(struct SDKAudioRingProducerLine, stream_start_hi) == 32U &&
	 offsetof(struct SDKAudioRingProducerLine, stream_start_lo) == 36U &&
	 offsetof(struct SDKAudioRingProducerLine, stream_flags) == 40U &&
	 offsetof(struct SDKAudioRingProducerLine, stream_param) == 44U &&
	 offsetof(struct SDKAudioRingProducerLine, stream_gain) == 48U) ?
		1 : -1];
typedef char SDKAudioRingFirmwareLineStreamOffsets[
	(offsetof(struct SDKAudioRingFirmwareLine, stream_seq) == 20U &&
	 offsetof(struct SDKAudioRingFirmwareLine, decode_state) == 24U &&
	 offsetof(struct SDKAudioRingFirmwareLine, decode_error) == 28U &&
	 offsetof(struct SDKAudioRingFirmwareLine, decoded_rate) == 32U &&
	 offsetof(struct SDKAudioRingFirmwareLine, decoded_channels) == 36U) ?
		1 : -1];
typedef char SDKAudioRingControlBlockIsTwoLines[
	(SDK_AUDIO_RING_CONTROL_SIZE ==
	 2U * SDK_AUDIO_RING_CONTROL_LINE_SIZE &&
	 SDK_AUDIO_RING_CONTROL_ALIGN ==
	 SDK_AUDIO_RING_CONTROL_LINE_SIZE) ? 1 : -1];
typedef char SDKAudioFabricStateTailIsAppendOnly[
	(offsetof(struct SDKAudioFabricStateResultPayload,
	          starvation_count) == 32U &&
	 offsetof(struct SDKAudioFabricStateResultPayload, flags) == 36U &&
	 offsetof(struct SDKAudioFabricStateResultPayload, peak) == 40U &&
	 offsetof(struct SDKAudioFabricStateResultPayload, clip) == 44U) ?
		1 : -1];

/* Non-volatile big-endian word accessors shared by the control-plane
 * dispatch and any payload pack/unpack that reads plain buffers. */
static inline uint32_t sdk_get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void sdk_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static inline void sdk_meter_put_word(volatile uint8_t *dst, uint32_t v)
{
	dst[0] = (uint8_t)(v >> 24);
	dst[1] = (uint8_t)(v >> 16);
	dst[2] = (uint8_t)(v >> 8);
	dst[3] = (uint8_t)v;
}

/*
 * Pack one framed meter snapshot (U3, KTD3). The whole state fits a
 * single frame, so frame is 0 (the 0-based index of this frame; the
 * SDK client counts frames from 0) and frame_count is 1; all frames
 * of a logical read carry the snapshot's generation so a client can
 * detect a torn multi-frame read. flags are the RESULT flags: pass
 * SDK_AUDIO_METER_RESULT_HOLD_RESET when the serving read consumed
 * the peak-hold window. Fields are big-endian words, mirroring the
 * SDK ZZ9KAudioMeterResultPayload layout byte-for-byte.
 */

static inline void sdk_audio_meter_result_pack(
	volatile struct SDKAudioMeterResultPayload *out,
	const struct audio_meter_snapshot *snapshot, uint32_t flags)
{
	sdk_meter_put_word(out->direction, snapshot->direction);
	sdk_meter_put_word(out->generation, snapshot->generation);
	sdk_meter_put_word(out->frame, 0U);
	sdk_meter_put_word(out->frame_count, 1U);
	sdk_meter_put_word(out->flags, flags);
	sdk_meter_put_word(out->identity, snapshot->identity);
	sdk_meter_put_word(out->clip_count, snapshot->clip_count);
	sdk_meter_put_word(out->underrun_count, snapshot->underrun_count);
	sdk_meter_put_word(out->overrun_count, snapshot->overrun_count);
	sdk_meter_put_word(out->gain_reduction_events,
		snapshot->gain_reduction_events);
	sdk_meter_put_word(out->peak_hold_ch1, snapshot->peak_hold_ch1);
	sdk_meter_put_word(out->peak_hold_ch2, snapshot->peak_hold_ch2);
}

#define SDK_MAX_SHARED_BUFFERS         32U
#define SDK_MAX_SURFACES               16U
#define SDK_SURFACE_HANDLE_FRAMEBUFFER 0x80000000UL
#define SDK_SURFACE_HANDLE_BASE        0x40000000UL

#define SDK_SURFACE_FORMAT_UNKNOWN     0U
#define SDK_SURFACE_FORMAT_RGB565      1U
#define SDK_SURFACE_FORMAT_ARGB8888    2U
#define SDK_SURFACE_FORMAT_RGBA8888    3U
#define SDK_SURFACE_FORMAT_INDEX8      4U
#define SDK_SURFACE_FORMAT_PLANAR      5U
#define SDK_SURFACE_FORMAT_RGB555      6U
#define SDK_SURFACE_FORMAT_BGRA8888    7U
#define SDK_SURFACE_FORMAT_RGB888      8U
#define SDK_SURFACE_FORMAT_YUV422CGX   9U

#define SDK_SURFACE_FLAG_CPU_VISIBLE   (1U << 0)
#define SDK_SURFACE_FLAG_FRAMEBUFFER   (1U << 1)
#define SDK_SURFACE_FLAG_DISPLAYED     (1U << 2)
#define SDK_SURFACE_FLAG_SHARED_BUFFER (1U << 3)
#define SDK_SURFACE_FLAG_ARM_LOCAL     (1U << 4)

#define SDK_SCALE_NEAREST              0U
#define SDK_SCALE_BILINEAR             1U
#define SDK_SCALE_BICUBIC              2U
#define SDK_SCALE_LANCZOS3             3U

#define SDK_INVALID_HANDLE             0xffffffffUL

#define SDK_MAX_IMAGE_SESSIONS         4U

#define SDK_IMAGE_CODEC_JPEG           1U
#define SDK_IMAGE_CODEC_PNG            2U
#define SDK_IMAGE_CODEC_GIF            3U
#define SDK_IMAGE_CODEC_WEBP           4U
#define SDK_IMAGE_OUTPUT_SURFACE       1U
#define SDK_IMAGE_OUTPUT_FRAMEBUFFER   2U
#define SDK_IMAGE_OUTPUT_TILE_BUFFER   3U

#define SDK_IMAGE_DECODE_FLAG_FIT             (1U << 0)
#define SDK_IMAGE_DECODE_FLAG_PRESERVE_ASPECT (1U << 1)
#define SDK_IMAGE_DECODE_FLAG_DITHER          (1U << 2)

#define SDK_IMAGE_SESSION_BEGIN_ANIMATION (1U << 3)

#define SDK_IMAGE_SESSION_FEED_EOF     (1U << 0)

#define SDK_IMAGE_SESSION_STATE_NEED_INPUT   1U
#define SDK_IMAGE_SESSION_STATE_HEADER_READY 2U
#define SDK_IMAGE_SESSION_STATE_TILE_READY   3U
#define SDK_IMAGE_SESSION_STATE_COMPLETE     4U
#define SDK_IMAGE_SESSION_STATE_ERROR        5U
#define SDK_IMAGE_SESSION_STATE_ANIMATION_READY 6U
#define SDK_IMAGE_SESSION_STATE_ANIMATION_ENDED 7U

#define SDK_IMAGE_SESSION_RESULT_HEADER_READY (1U << 0)
#define SDK_IMAGE_SESSION_RESULT_PARTIAL      (1U << 1)
#define SDK_IMAGE_SESSION_RESULT_SCALED       (1U << 2)

#define SDK_IMAGE_ANIMATION_FRAME_FLAG_FRAME_READY (1U << 0)
#define SDK_IMAGE_ANIMATION_FRAME_FLAG_LAST_FRAME  (1U << 1)
#define SDK_IMAGE_ANIMATION_FRAME_FLAG_PRESENTED   (1U << 2)
#define SDK_IMAGE_ANIMATION_FRAME_FLAG_ENDED       (1U << 3)

#define SDK_AUDIO_SAMPLE_FORMAT_NONE   0U
#define SDK_AUDIO_SAMPLE_FORMAT_S16LE  1U
#define SDK_AUDIO_SAMPLE_FORMAT_S16BE  2U
#define SDK_AUDIO_SAMPLE_FORMAT_S32LE  3U
#define SDK_AUDIO_SAMPLE_FORMAT_S32BE  4U

#define SDK_AUDIO_CODEC_UNKNOWN        0U
#define SDK_AUDIO_CODEC_MP3            1U
#define SDK_AUDIO_CODEC_FLAC           2U
#define SDK_AUDIO_CODEC_VORBIS         3U
/* DECODE_MP3: EXPECT_END makes a decode that stops short of the end of the
 * stream BAD_REQUEST (mp3_expect_end_ok in mp3/decode_mp3.c); RESULT_END is
 * set when all source bytes are used. See ZZ9KAudioDecodeFlags in
 * sdk/include/zz9k/abi.h. */
#define SDK_AUDIO_DECODE_FLAG_EXPECT_END (1U << 0)
#define SDK_AUDIO_DECODE_RESULT_END    (1U << 0)
#define SDK_MAX_AUDIO_STREAMS          4U
#define SDK_AUDIO_STREAM_FEED_EOF      (1U << 0)
#define SDK_AUDIO_STREAM_FEED_DRAIN    (1U << 1)
#define SDK_AUDIO_STREAM_STATE_NEED_INPUT 1U
#define SDK_AUDIO_STREAM_STATE_STREAMING  2U
#define SDK_AUDIO_STREAM_STATE_DONE       3U
#define SDK_AUDIO_STREAM_STATE_ERROR      4U
#define SDK_AUDIO_STREAM_RESULT_NEED_INPUT (1U << 0)
#define SDK_AUDIO_STREAM_RESULT_PCM_READY  (1U << 1)
#define SDK_AUDIO_STREAM_RESULT_DONE       (1U << 2)
#define SDK_AUDIO_STREAM_RESULT_BACKPRESSURE (1U << 3)
#define SDK_AUDIO_STREAM_RESULT_DRAINED    (1U << 4)

/* Direct-overlay output has one display binding. Multiple decoder sessions
 * would race to own that plane until the ABI grows an explicit binding. */
#define SDK_MAX_VIDEO_SESSIONS         1U
#define SDK_VIDEO_CODEC_MPEG1          1U
#define SDK_VIDEO_CODEC_MPEG2          2U
#define SDK_VIDEO_CODEC_VP8            3U
#define SDK_VIDEO_CODEC_VP9            4U
#define SDK_VIDEO_CONTAINER_MPEG_PS    1U
#define SDK_VIDEO_CONTAINER_WEBM       2U
#define SDK_VIDEO_CONTAINER_MPEG_TS    3U
#define SDK_VIDEO_OUTPUT_DIRECT_OVERLAY 1U
#define SDK_VIDEO_OUTPUT_SHARED_BUFFER 2U
#define SDK_VIDEO_SESSION_WRITE_EOF    (1U << 0)
#define SDK_VIDEO_SESSION_STATE_NEED_INPUT  1U
#define SDK_VIDEO_SESSION_STATE_READY       2U
#define SDK_VIDEO_SESSION_STATE_FRAME_READY 3U
#define SDK_VIDEO_SESSION_STATE_DONE        4U
#define SDK_VIDEO_SESSION_STATE_ERROR       5U
#define SDK_VIDEO_SESSION_RESULT_HEADER_READY (1U << 0)
#define SDK_VIDEO_SESSION_RESULT_NEED_INPUT   (1U << 1)
#define SDK_VIDEO_SESSION_RESULT_FRAME_READY  (1U << 2)
#define SDK_VIDEO_SESSION_RESULT_DONE         (1U << 3)

#define SDK_MEDIA_NO_PTS UINT64_C(0xffffffffffffffff)
#define SDK_MEDIA_AUDIO_NONE 0U
#define SDK_MEDIA_AUDIO_MP2 1U
#define SDK_MEDIA_AUDIO_LPCM 2U
#define SDK_MEDIA_AUDIO_AC3 3U
#define SDK_MEDIA_AUDIO_OPUS 4U
#define SDK_MEDIA_AUDIO_VORBIS 5U
#define SDK_MEDIA_DECODE_SKIP_TO_KEYFRAME (1U << 0)
#define SDK_MEDIA_DECODE_SKIP_TO_I_PICTURE (1U << 1)
#define SDK_MEDIA_SESSION_WRITE_EOF (1U << 0)
#define SDK_MEDIA_AUDIO_BIND_PAUSE (1U << 0)
#define SDK_MEDIA_SESSION_STATE_NEED_INPUT 1U
#define SDK_MEDIA_SESSION_STATE_READY 2U
#define SDK_MEDIA_SESSION_STATE_FRAME_HELD 3U
#define SDK_MEDIA_SESSION_STATE_DONE 4U
#define SDK_MEDIA_SESSION_STATE_ERROR 5U
#define SDK_MEDIA_SESSION_RESULT_HEADER_READY (1U << 0)
#define SDK_MEDIA_SESSION_RESULT_NEED_INPUT (1U << 1)
#define SDK_MEDIA_SESSION_RESULT_FRAME_HELD (1U << 2)
#define SDK_MEDIA_SESSION_RESULT_DONE (1U << 3)
#define SDK_MEDIA_SESSION_RESULT_DERIVED_TIME (1U << 4)
#define SDK_MEDIA_SESSION_RESULT_DISCONTINUITY (1U << 5)
#define SDK_MEDIA_SESSION_RESULT_REBASED (1U << 6)
#define SDK_MEDIA_SESSION_RESULT_AUDIO_READY (1U << 7)
#define SDK_MEDIA_SESSION_RESULT_BACKPRESSURE (1U << 8)
#define SDK_MEDIA_SESSION_RESULT_PRESENTED (1U << 9)
#define SDK_MEDIA_SESSION_RESULT_DISCARDED (1U << 10)
#define SDK_MEDIA_SESSION_RESULT_AUDIO_BOUND (1U << 11)
#define SDK_MEDIA_SESSION_RESULT_AUDIO_PLAYING (1U << 12)
#define SDK_MEDIA_SESSION_RESULT_AUDIO_DRAINED (1U << 13)
#define SDK_MEDIA_SESSION_RESULT_AUDIO_UNDERRUN (1U << 14)
/* PRESENT replies of a shared-buffer session. */
#define SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1 (1U << 15)
#define SDK_MEDIA_SESSION_RESULT_OUTPUT_PENDING (1U << 16)
/* PRESENT and REFRESH replies of a session that sent a subpicture CONFIG:
 * a unit or highlight is selected and the output can draw it. */
#define SDK_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN (1U << 17)
/* DECODE replies of a session that sent a subpicture CONFIG: the raw PTS of
 * the decoded picture does not follow on from the previous picture's. */
#define SDK_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP (1U << 18)
#define SDK_MEDIA_STATUS_TIMING 0U
#define SDK_MEDIA_STATUS_AUDIO 1U
#define SDK_MEDIA_STATUS_COUNTERS 2U
#define SDK_MEDIA_STATUS_AUDIO_OUTPUT 3U
/* Overlay presentation path and geometry. Firmware older than this page
 * rejects it with BAD_REQUEST, which is the intended capability gate: a
 * client that gets BAD_REQUEST reports the path as unavailable. */
#define SDK_MEDIA_STATUS_PRESENTATION 4U
/* Per-stage pipeline timing (U7). Each value packs one stage as
 * (microseconds << 32) | calls, in SDK_MEDIA_PROFILE_* order. Firmware
 * older than this page rejects it with BAD_REQUEST, so a client reports
 * profiling as unavailable rather than failing. */
#define SDK_MEDIA_STATUS_PROFILE 5U
/* Set in the profile page's flags when the NEON YUY2 pack is the live
 * kernel, so a before/after comparison names what it measured. */
#define SDK_MEDIA_PROFILE_FLAG_NEON_PACK (1U << 0)

/* Shared-buffer output state. An overlay session answers this page with
 * every field zero. value[0] counts pictures written, value[1] pictures
 * presented, value[2] is the conversion time of the newest written picture
 * in microseconds and value[3] is the mask of SDK_MEDIA_OUTPUT_* flags the
 * firmware accepts. */
#define SDK_MEDIA_STATUS_OUTPUT 6U
#define SDK_MEDIA_OUTPUT_STATUS_CONFIGURED (1U << 0)
#define SDK_MEDIA_OUTPUT_STATUS_COMPLETE (1U << 1)
#define SDK_MEDIA_OUTPUT_STATUS_SLOT1 (1U << 2)
#define SDK_MEDIA_OUTPUT_STATUS_PENDING (1U << 3)

/* SDKMediaSessionOutputPayload.flags. */
#define SDK_MEDIA_OUTPUT_DEPTH_MASK 0x0fU
#define SDK_MEDIA_OUTPUT_PLANAR_INTERLEAVED (1U << 4)
#define SDK_MEDIA_OUTPUT_DITHER_ORDERED (1U << 5)
#define SDK_MEDIA_OUTPUT_DITHER_DIFFUSION (1U << 6)
#define SDK_MEDIA_OUTPUT_PALETTE_HOST (1U << 7)
#define SDK_MEDIA_OUTPUT_SCALE_NEAREST (1U << 8)

/* Subpicture layer state. value[0] = (units received << 32) | units shown,
 * value[1] is the raw PTS of the unit on the last picture or all ones,
 * value[2] = (layer microseconds << 32) | units dropped, value[3] is the
 * mask of SDK_MEDIA_SUBPICTURE_SUPPORT_* bits the firmware accepts. */
#define SDK_MEDIA_STATUS_SUBPICTURE 7U
#define SDK_MEDIA_SUBPICTURE_STATUS_CONFIGURED (1U << 0)
#define SDK_MEDIA_SUBPICTURE_STATUS_SHOWING (1U << 1)
#define SDK_MEDIA_SUBPICTURE_STATUS_HIGHLIGHT (1U << 2)
#define SDK_MEDIA_SUBPICTURE_STATUS_HELD_COPY (1U << 3)
#define SDK_MEDIA_SUBPICTURE_STATUS_NOT_DRAWN (1U << 4)
#define SDK_MEDIA_SUBPICTURE_STATUS_NOMEM (1U << 5)
#define SDK_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN (1U << 6)

/* SDKMediaSessionSubpicturePayload.command. */
#define SDK_MEDIA_SUBPICTURE_CMD_CONFIG 1U
#define SDK_MEDIA_SUBPICTURE_CMD_CLUT 2U
#define SDK_MEDIA_SUBPICTURE_CMD_HIGHLIGHT 3U
#define SDK_MEDIA_SUBPICTURE_CMD_UNIT 4U
#define SDK_MEDIA_SUBPICTURE_CMD_CLEAR 5U

/* CONFIG source, UNIT format and flags. */
#define SDK_MEDIA_SUBPICTURE_SOURCE_OFF 0U
#define SDK_MEDIA_SUBPICTURE_SOURCE_STREAM 1U
#define SDK_MEDIA_SUBPICTURE_SOURCE_HOST 2U
#define SDK_MEDIA_SUBPICTURE_FORMAT_DVD_SPU 1U
#define SDK_MEDIA_SUBPICTURE_FORMAT_INDEX8 2U
#define SDK_MEDIA_SUBPICTURE_FORCED_ONLY (1U << 0)
#define SDK_MEDIA_SUBPICTURE_HOLD_LAST (1U << 1)
#define SDK_MEDIA_SUBPICTURE_FILTER (1U << 2)
#define SDK_MEDIA_SUBPICTURE_HIGHLIGHT_OFF (1U << 0)
#define SDK_MEDIA_SUBPICTURE_UNIT_REPLACE (1U << 0)

/* Limits: one UNIT fragment, a whole DVD_SPU unit, an INDEX8 palette. */
#define SDK_MEDIA_SUBPICTURE_FRAGMENT_MAX 65536U
#define SDK_MEDIA_SUBPICTURE_SPU_MAX 65536U
#define SDK_MEDIA_SUBPICTURE_CLUT_ENTRIES 16U
#define SDK_MEDIA_SUBPICTURE_INDEX8_PALETTE_BYTES 1024U

/* The "from the next picture" / "until replaced" PTS sentinel and the 33
 * bits of a stream PTS. */
#define SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES 0xffffffffffffffffULL
#define SDK_MEDIA_SUBPICTURE_PTS_MASK 0x1ffffffffULL

/* Bits of the status page's supported mask: sources in bits 0-1, formats in
 * bits 8-9, CONFIG flags in bits 16-18. */
#define SDK_MEDIA_SUBPICTURE_SUPPORT_SOURCE_STREAM (1U << 0)
#define SDK_MEDIA_SUBPICTURE_SUPPORT_SOURCE_HOST (1U << 1)
#define SDK_MEDIA_SUBPICTURE_SUPPORT_FORMAT_DVD_SPU (1U << 8)
#define SDK_MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8 (1U << 9)
#define SDK_MEDIA_SUBPICTURE_SUPPORT_FORCED_ONLY (1U << 16)
#define SDK_MEDIA_SUBPICTURE_SUPPORT_HOLD_LAST (1U << 17)
#define SDK_MEDIA_SUBPICTURE_SUPPORT_FILTER (1U << 18)

/* SDK_MEDIA_STATUS_PRESENTATION flag bits (status result `flags`). */
#define SDK_MEDIA_PRESENT_CONFIGURED (1U << 0)
#define SDK_MEDIA_PRESENT_ACTIVE (1U << 1)
#define SDK_MEDIA_PRESENT_NATIVE (1U << 2)
#define SDK_MEDIA_PRESENT_OWNED (1U << 3)

/* Each presentation value carries two 16-bit halves: width/height, or x/y.
 * Signed coordinates travel as their two's-complement 16-bit pattern and are
 * sign-extended by the reader. Mirrored as ZZ9K_MEDIA_PACK_PAIR in the SDK. */
#define SDK_MEDIA_PACK_PAIR(hi, lo) \
	(((uint64_t)(uint16_t)(hi) << 16) | (uint64_t)(uint16_t)(lo))

/* SDK_OP_QUERY_PALETTE flags. Bit 0 is reserved for the secondary (HI) CLUT,
 * which is not shadowed; queries setting it get UNSUPPORTED. */
#define SDK_PALETTE_QUERY_FLAG_SECONDARY  (1U << 0)

#define SDK_CRYPTO_HASH_NONE           0U
#define SDK_CRYPTO_HASH_SHA1           1U
#define SDK_CRYPTO_HASH_SHA256         2U
#define SDK_CRYPTO_HASH_POLY1305       6U
#define SDK_CRYPTO_HASH_FLAG_HMAC      (1U << 0)
#define SDK_CRYPTO_STREAM_NONE         0U
#define SDK_CRYPTO_STREAM_CHACHA20     1U
#define SDK_CRYPTO_AEAD_NONE           0U
#define SDK_CRYPTO_AEAD_CHACHA20_POLY1305 1U
#define SDK_CRYPTO_AEAD_AES128_GCM     2U
#define SDK_CRYPTO_AEAD_AES256_GCM     3U
#define SDK_CRYPTO_AEAD_FLAG_DECRYPT   (1U << 0)

/* The AEAD payload has no algorithm field, so the AEAD algorithm rides in the
 * flags field at bits 8-15. A zero algorithm nibble means the legacy default,
 * ChaCha20-Poly1305, so existing callers stay byte-compatible. */
#define SDK_CRYPTO_AEAD_ALG_SHIFT      8
#define SDK_CRYPTO_AEAD_ALG_MASK       (0xFFU << 8)
#define SDK_CRYPTO_AEAD_FLAG_GET_ALG(flags) \
	(((flags) & SDK_CRYPTO_AEAD_ALG_MASK) >> SDK_CRYPTO_AEAD_ALG_SHIFT)

#define SDK_COMPRESSION_NONE           0U
#define SDK_COMPRESSION_DEFLATE_RAW    1U
#define SDK_COMPRESSION_ZLIB           2U
#define SDK_COMPRESSION_GZIP           3U
#define SDK_COMPRESSION_LZ4_BLOCK      4U
#define SDK_COMPRESSION_LZMA_ALONE     5U
#define SDK_COMPRESSION_LZMA2          6U
#define SDK_COMPRESSION_LH1            7U
#define SDK_COMPRESSION_LH5            8U
#define SDK_COMPRESSION_LH6            9U
#define SDK_COMPRESSION_LH7            10U

/* ABI contract for single-op SDK_OP_DECOMPRESS with LH1/LH5/LH6/LH7: LZH
 * streams carry no end-of-stream marker, so dst_capacity IS the decode
 * length -- it must equal the member's EXACT uncompressed size. A larger
 * capacity decodes garbage past the real end and still reports OK (with a
 * wrong CRC), because the decoder has no other way to know where the
 * stream ends. The CRC-16 is returned in the completion's checksum field so
 * the client can verify. This does not apply to zlib/gzip/LZMA, which are
 * self-terminating. */

/* Batched LZH decode arena (SDK_OP_DECOMPRESS_BATCH). All fields
 * big-endian; offsets relative to the arena base (arena_handle's buffer +
 * arena_offset). Layout: header / desc[N] / compressed blob / output
 * region (EXTRACT only) / result[N]. Mirrors ZZ9K_BATCH_* in the SDK's
 * include/zz9k/abi.h.
 *
 * Arena v1 CRC contract: the per-member EXPECTED_CRC / FLAG_HAVE_CRC fields
 * are ADVISORY -- the firmware does NOT compare them. Each result row
 * carries the computed LHA CRC-16 in its checksum word, and the CLIENT
 * must verify it (the reply's members_ok/members_failed counts reflect
 * decode completion only, not CRC correctness). */
#define SDK_BATCH_ARENA_MAGIC          0x5A424154UL /* 'ZBAT' */
#define SDK_BATCH_ARENA_VERSION        1U
#define SDK_BATCH_MODE_TEST            0U
#define SDK_BATCH_MODE_EXTRACT         1U
#define SDK_BATCH_HEADER_SIZE          48U
#define SDK_BATCH_DESC_SIZE            32U
#define SDK_BATCH_RESULT_SIZE          16U
#define SDK_BATCH_MEMBER_LIMIT         1024U
#define SDK_BATCH_MEMBER_FLAG_HAVE_CRC (1U << 0)

/* TEST-mode members decode-and-discard, so uncompressed_size is not
 * bounded by any arena region. Cap it so a corrupt descriptor cannot pin
 * the core-1 worker for minutes producing discarded output. Mirrors
 * ZZ9K_BATCH_TEST_MAX_EXPECTED in the SDK's abi.h. */
#define SDK_BATCH_TEST_MAX_EXPECTED    0x04000000UL /* 64 MB */

#define SDK_BATCH_HDR_MAGIC            0U
#define SDK_BATCH_HDR_VERSION          4U  /* u16 */
#define SDK_BATCH_HDR_MODE             6U  /* u16 */
#define SDK_BATCH_HDR_MEMBER_COUNT     8U
#define SDK_BATCH_HDR_DESC_OFFSET      12U
#define SDK_BATCH_HDR_BLOB_OFFSET      16U
#define SDK_BATCH_HDR_BLOB_LENGTH      20U
#define SDK_BATCH_HDR_OUTPUT_OFFSET    24U
#define SDK_BATCH_HDR_OUTPUT_CAPACITY  28U
#define SDK_BATCH_HDR_RESULT_OFFSET    32U

#define SDK_BATCH_DESC_ALGORITHM       0U
#define SDK_BATCH_DESC_SRC_OFFSET      4U
#define SDK_BATCH_DESC_SRC_LENGTH      8U
#define SDK_BATCH_DESC_DST_OFFSET      12U
#define SDK_BATCH_DESC_UNCOMP_SIZE     16U
#define SDK_BATCH_DESC_EXPECTED_CRC    20U
#define SDK_BATCH_DESC_FLAGS           24U

#define SDK_BATCH_RESULT_STATUS        0U
#define SDK_BATCH_RESULT_BYTES_WRITTEN 4U
#define SDK_BATCH_RESULT_CHECKSUM      8U
#define SDK_BATCH_RESULT_RESERVED      12U

#define SDK_DECOMPRESS_FLAG_EXPECT_END (1U << 0)
#define SDK_DECOMPRESS_FLAG_FEED_INPUT (1U << 1)

#define SDK_DECOMPRESS_STREAM_FEED_EOF (1U << 0)

#define SDK_DECOMPRESS_RESULT_STREAM_END      (1U << 0)
#define SDK_DECOMPRESS_RESULT_CHECKSUM_VALID  (1U << 1)
#define SDK_DECOMPRESS_RESULT_NEED_INPUT      (1U << 2)

void sdk_mailbox_init(void);
/* Close MiniGL acquires before reset quiesces core 1; non-blocking. */
void sdk_mailbox_begin_amiga_reset(void);
void sdk_mailbox_finish_amiga_reset(void);
int sdk_mailbox_minigl_acquire_cancelled(void);
int sdk_mailbox_minigl_release_on_owner(void);
void sdk_mailbox_minigl_reset_release_all(void);
/* Core-1 completion of a deferred MiniGL acquire. */
uint16_t sdk_mailbox_minigl_acquire_on_owner(uint8_t *result_payload,
                                             uint32_t *result_len);
/* Map the Zorro II mailbox page non-cacheable. Boot only, after
 * sdk_aperture_runtime_init() and before core 1 or interrupts start:
 * splitting the section is break-before-make (mmu_page.h). */
void sdk_mailbox_map_z2_page(void);
/* Publish the Zorro II mailbox once the host acknowledges the generation-2
 * aperture contract; Zorro II has no mailbox before that. */
void sdk_mailbox_publish_after_aperture_ack(void);
void sdk_mailbox_activate(void);
void sdk_mailbox_doorbell(void);
void sdk_mailbox_ack_irq(void);
void sdk_mailbox_irq_enable(void);
void sdk_mailbox_irq_disable(void);
void sdk_mailbox_task(void);
uint16_t sdk_mailbox_status(void);
/* ARM address of the live mailbox, 0 while none is published. */
uint32_t sdk_mailbox_address(void);
/* After a core-1 fault: mark core-1-affine audio streams faulted so their
 * feeds/reads fail cleanly (the embedded decoder may be mid-frame). */
void sdk_mailbox_poison_core1_audio_streams(void);
/* Enqueue an internal (request_id 0, no client completion) core-1 task.
 * Core-0 main-loop context ONLY (single-producer queue). Returns 1 if
 * queued. */
int sdk_mailbox_enqueue_internal(uint32_t opcode, const void *params,
                                 uint32_t params_len);
int sdk_mailbox_load_module_core1(uint32_t module_id);
void sdk_mailbox_poll_module_load(void);
/* AX playback pump, core-1 refill kick: call from the core-0 main
 * loop every pass. No-op when nothing is bound. The TX-fill half is
 * the audio fabric compositor (audio_fabric_isr, audio_fabric.h)
 * since U2. */
void sdk_mailbox_audio_playback_pump(void);
/* Background close of FLAC/Vorbis streams whose decoder heap belongs to
 * core 1 (audio_stream_close.h): queue the core-1 release and clear the
 * slot afterwards. Call from the core-0 main loop every pass; no-op when
 * no stream is closing. */
void sdk_mailbox_audio_stream_reap(void);

/*
 * Run a crypto task's compute on the calling core. op_params points at one of
 * the crypto_*_params structs packed by the core-0 fronts; result_payload is a
 * 48-byte SDKCryptoResultPayload buffer written by the compute. Returns an
 * SDK_STATUS_* code. Shared by the dual-core scheduler's core-1 worker and the
 * core-0 inline/fallback path (see scheduler.h). Cache maintenance for the data
 * buffers is done inside, on whichever core runs it.
 */
uint16_t sdk_mailbox_run_crypto_task(uint16_t opcode, const void *op_params,
                                     uint8_t *result_payload);

/*
 * Opcode-dispatched offload executor: routes a claimed taskq_desc_t (see
 * scheduler.h) to its service handler on the calling core, filling
 * result_payload (a TASKQ_RESULT_PAYLOAD-byte buffer) and *result_len.
 * Both the crypto opcode class and SDK_OP_DECOMPRESS are wired up, each
 * byte-identical to the pre-extraction inline dispatch: full result-payload
 * length (SDKCryptoResultPayload or SDKDecompressResultPayload) on
 * SDK_STATUS_OK, zero otherwise. Used by the dual-core scheduler's core-1
 * worker and core-0 inline/fallback path (scheduler_arm.c: scheduler_run_slot).
 */
uint16_t sdk_mailbox_run_offload_task(const taskq_desc_t *d,
                                      uint8_t *result_payload,
                                      uint32_t *result_len);
/* Core-1 restart drops resumable JPEG task contexts after their tracked heap
 * allocations have been reclaimed. */
void sdk_mailbox_reset_jpeg_tasks(void);

/*
 * Post a deferred completion for a task the core-1 scheduler finished (see
 * scheduler_core0_poll). Returns 1 if posted, 0 if the completion ring is full
 * (retry) or the mailbox is inactive. `slot` releases the descriptor's
 * mailbox-side lifetime pins only after the completion is committed.
 */
int sdk_mailbox_post_deferred(int slot, uint32_t request_id,
                              uint32_t user_cookie, uint16_t opcode,
                              uint16_t status, const uint8_t *payload,
                              uint16_t payload_len);

/*
 * True while a harvested task's slot still belongs to the current mailbox
 * lifetime. scheduler_core0_poll drops (releases without posting) a task for
 * which this returns 0, so a task that outlived the mailbox it was submitted
 * under never posts a stale request_id/user_cookie into the new completion ring.
 */
int sdk_mailbox_task_gen_ok(int slot);

/* Drops the mailbox-side lifetime pins of a stale task before its descriptor
 * is released without a completion. */
void sdk_mailbox_task_forget(int slot);

#endif /* SDK_MAILBOX_H */
