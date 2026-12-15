/*
 * Public zz9k.library identity and LVO layout.
 *
 * Copyright (C) 2024-2026 Dimitris Panokostas / BlitterStudio
 * SPDX-License-Identifier: MIT
 */

#ifndef ZZ9K_LIBRARY_VECTORS_H
#define ZZ9K_LIBRARY_VECTORS_H

#define ZZ9K_LIBRARY_NAME "zz9k.library"
#define ZZ9K_LIBRARY_VERSION 2
#define ZZ9K_LIBRARY_REVISION 47
#define ZZ9K_LIBRARY_ID_STRING "zz9k.library 2.47 (13.12.2026)"
/* Static clients proxy async completions through the resident library.
 * Revision 36 routes a foreign completion seen during a synchronous call
 * into the pending-request registry. Revisions 34 and 35 drop it, so a
 * proxied request can stay pending forever. */
#define ZZ9K_LIBRARY_MIN_REVISION_STATIC_PROXY 36
/* Revision 37 releases the resident transport lock while a synchronous
 * caller waits, so another task can submit and route its completion. */
#define ZZ9K_LIBRARY_MIN_REVISION_SYNC_CONCURRENT 37
/* Revision 38 tags each resident opener's resource allocations and releases
 * them after that opener's final CloseLibrary(). */
#define ZZ9K_LIBRARY_MIN_REVISION_CLIENT_RECLAIM 38
#define ZZ9K_LIBRARY_MIN_REVISION_CALL_ASYNC_BATCH_MSG 1
#define ZZ9K_LIBRARY_MIN_REVISION_CANCEL_ASYNC 2
#define ZZ9K_LIBRARY_MIN_REVISION_WAIT_ASYNC 3
#define ZZ9K_LIBRARY_MIN_REVISION_WAIT_ASYNC_BATCH 4
#define ZZ9K_LIBRARY_MIN_REVISION_ACCEL_JOB_WRAPPERS 5
#define ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_HASH_BATCH 6
#define ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_STREAM 7
#define ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_STREAM_BATCH 8
#define ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_AEAD 9
#define ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_AEAD_BATCH 10
#define ZZ9K_LIBRARY_MIN_REVISION_SURFACE_OPS 11
#define ZZ9K_LIBRARY_MIN_REVISION_DIAG_SURFACES 12
#define ZZ9K_LIBRARY_MIN_REVISION_IMAGE_SESSIONS 13
#define ZZ9K_LIBRARY_MIN_REVISION_SCALE_IMAGE_CLIPPED 14
#define ZZ9K_LIBRARY_MIN_REVISION_TYPED_IMAGE_DECODE 15
#define ZZ9K_LIBRARY_MIN_REVISION_IRQ_WAIT 16
#define ZZ9K_LIBRARY_MIN_REVISION_EVENT_DISPATCHER 17
#define ZZ9K_LIBRARY_MIN_REVISION_AUDIO_DECODE 21
#define ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM 22
#define ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_KX 23
#define ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_VERIFY 24
#define ZZ9K_LIBRARY_MIN_REVISION_AUDIO_PLAYBACK 25
/* ZZ9KAllocShared honors ZZ9K_ALLOC_HOST_WINDOW / ZZ9K_ALLOC_CARD_ONLY
 * (no new vector; gate on ZZ9K_CAP_HOST_WINDOW_HEAP for firmware support) */
#define ZZ9K_LIBRARY_MIN_REVISION_ALLOC_FLAGS 26
/* Request validation accepts the resumable AUDIO_STREAM_FEED_DRAIN flag
 * (no new vector; firmware support is gated by the matching capability). */
#define ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM_DRAIN 27
#define ZZ9K_LIBRARY_MIN_REVISION_QUERY_PALETTE 28
#define ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM_GAIN 31
#define ZZ9K_LIBRARY_MIN_REVISION_IMAGE_ANIMATION 32
#define ZZ9K_LIBRARY_MIN_REVISION_AUDIO_STREAM_EX 33
/* Revision 42 adds the wavetable voice engine calls ZZ9KVoiceOpen through
 * ZZ9KVoiceGetStatus, at the vectors from -354 up to ZZ9KVoiceGetStatus
 * (-384). */
#define ZZ9K_LIBRARY_MIN_REVISION_AUDIO_VOICE 42
/* Revision 43 accepts ZZ9K_VOICE_OPEN_FLAG_LOW_LATENCY in ZZ9KVoiceOpen().
 * It adds no calls. Revision 42 refuses the flag as an unknown bit. */
#define ZZ9K_LIBRARY_MIN_REVISION_VOICE_LOW_LATENCY 43
/* Revision 44 tags every request an opener's task makes with the opener's
 * client id. Before it, ZZ9KVoiceOpen, Close and Reset and the other host
 * helpers that wait for their reply sent client 0, so a voice session and
 * its buffers were owned by client 0 whoever opened them, and a client
 * release never ended them. It adds no calls. A task that never opened the
 * library still sends 0. */
#define ZZ9K_LIBRARY_MIN_REVISION_VOICE_CLIENT_ID 44
/* Revision 45 adds ZZ9KCryptoModPow at -390, the constant-time modular
 * exponentiation call. The library only forwards the request, so also gate
 * on ZZ9K_SERVICE_FLAG_CRYPTO_MODPOW, which firmware advertises when it
 * implements the op. */
#define ZZ9K_LIBRARY_MIN_REVISION_CRYPTO_MODPOW 45
#define ZZ9K_LIBRARY_MIN_REVISION_BOARD_CONTEXT 47

#define ZZ9K_LVO_OPEN (-6)
#define ZZ9K_LVO_CLOSE (-12)
#define ZZ9K_LVO_EXPUNGE (-18)
#define ZZ9K_LVO_EXTFUNC (-24)

#define ZZ9K_LVO_QUERY_CAPS (-30)
#define ZZ9K_LVO_QUERY_SERVICE (-36)
#define ZZ9K_LVO_PING (-42)
#define ZZ9K_LVO_CALL (-48)
#define ZZ9K_LVO_CALL_ASYNC (-54)
#define ZZ9K_LVO_CALL_ASYNC_BATCH (-60)
#define ZZ9K_LVO_POLL (-66)
#define ZZ9K_LVO_ALLOC_SHARED (-72)
#define ZZ9K_LVO_FREE_SHARED (-78)
#define ZZ9K_LVO_MEM_FILL (-84)
#define ZZ9K_LVO_MEM_COPY (-90)
#define ZZ9K_LVO_ALLOC_SURFACE (-96)
#define ZZ9K_LVO_ALLOC_SURFACE_EX (-102)
#define ZZ9K_LVO_FREE_SURFACE (-108)
#define ZZ9K_LVO_MAP_FRAMEBUFFER_SURFACE (-114)
#define ZZ9K_LVO_SCALE_IMAGE (-120)
#define ZZ9K_LVO_READ_DIAG (-126)
#define ZZ9K_LVO_CALL_ASYNC_MSG (-132)
#define ZZ9K_LVO_CALL_ASYNC_BATCH_MSG (-138)
#define ZZ9K_LVO_CANCEL_ASYNC (-144)
#define ZZ9K_LVO_WAIT_ASYNC (-150)
#define ZZ9K_LVO_WAIT_ASYNC_BATCH (-156)
#define ZZ9K_LVO_DECODE_IMAGE (-162)
#define ZZ9K_LVO_CRYPTO_HASH (-168)
#define ZZ9K_LVO_CRYPTO_HASH_BATCH (-174)
#define ZZ9K_LVO_CRYPTO_STREAM (-180)
#define ZZ9K_LVO_CRYPTO_STREAM_BATCH (-186)
#define ZZ9K_LVO_CRYPTO_AEAD (-192)
#define ZZ9K_LVO_CRYPTO_AEAD_BATCH (-198)
#define ZZ9K_LVO_FILL_SURFACE (-204)
#define ZZ9K_LVO_COPY_SURFACE (-210)
#define ZZ9K_LVO_IMAGE_SESSION_BEGIN (-216)
#define ZZ9K_LVO_IMAGE_SESSION_FEED (-222)
#define ZZ9K_LVO_IMAGE_SESSION_CLOSE (-228)
#define ZZ9K_LVO_SCALE_IMAGE_CLIPPED (-234)
#define ZZ9K_LVO_DECODE_JPEG (-240)
#define ZZ9K_LVO_DECODE_PNG (-246)
#define ZZ9K_LVO_DECODE_GIF (-252)
#define ZZ9K_LVO_DECODE_MP3 (-258)
#define ZZ9K_LVO_AUDIO_STREAM_BEGIN (-264)
#define ZZ9K_LVO_AUDIO_STREAM_FEED (-270)
#define ZZ9K_LVO_AUDIO_STREAM_READ (-276)
#define ZZ9K_LVO_AUDIO_STREAM_CLOSE (-282)
#define ZZ9K_LVO_CRYPTO_KEY_EXCHANGE (-288)
#define ZZ9K_LVO_CRYPTO_VERIFY (-294)
#define ZZ9K_LVO_AUDIO_STREAM_PLAY (-300)
#define ZZ9K_LVO_AUDIO_STREAM_STOP (-306)
/* The historical palette branch allocated -300, which current master uses for
 * AUDIO_STREAM_PLAY. Taking the next free vector instead; merging that branch
 * as-is would have aliased two calls onto one entry. */
#define ZZ9K_LVO_QUERY_PALETTE (-312)
#define ZZ9K_LVO_AUDIO_STREAM_SET_GAIN (-318)
#define ZZ9K_LVO_IMAGE_ANIMATION_FRAME_NEXT (-324)
#define ZZ9K_LVO_IMAGE_ANIMATION_FRAME_PRESENT (-330)
#define ZZ9K_LVO_IMAGE_ANIMATION_FRAME_RETIRE (-336)
#define ZZ9K_LVO_IMAGE_ANIMATION_RESTART (-342)
#define ZZ9K_LVO_AUDIO_STREAM_BEGIN_EX (-348)
#define ZZ9K_LVO_VOICE_OPEN (-354)
#define ZZ9K_LVO_VOICE_CLOSE (-360)
#define ZZ9K_LVO_VOICE_RESET (-366)
#define ZZ9K_LVO_VOICE_UPLOAD (-372)
#define ZZ9K_LVO_VOICE_WRITE (-378)
#define ZZ9K_LVO_VOICE_GET_STATUS (-384)
#define ZZ9K_LVO_CRYPTO_MODPOW (-390)
#define ZZ9K_LVO_OPEN_BOARD (-396)
#define ZZ9K_LVO_CLOSE_BOARD (-402)
#define ZZ9K_LVO_FUNCTION_COUNT 63

#endif /* ZZ9K_LIBRARY_VECTORS_H */
