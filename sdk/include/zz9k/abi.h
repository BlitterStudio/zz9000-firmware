/*
 * ZZ9000 SDK v2 shared ABI definitions.
 *
 * Copyright (C) 2024-2026 Dimitris Panokostas / BlitterStudio
 * SPDX-License-Identifier: MIT
 */

#ifndef ZZ9K_ABI_H
#define ZZ9K_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZZ9K_ABI_MAGIC              0x5a5a394bUL /* "ZZ9K" */
#define ZZ9K_ABI_VERSION_MAJOR      2U
#define ZZ9K_ABI_VERSION_MINOR      0U

#define ZZ9K_MAILBOX_ENTRY_SIZE     64U
#define ZZ9K_MAILBOX_DESCRIPTOR_SIZE 128U
#define ZZ9K_INVALID_HANDLE         0xffffffffUL
#define ZZ9K_SURFACE_HANDLE_FRAMEBUFFER 0x80000000UL
#define ZZ9K_MEDIA_NO_PTS           UINT64_C(0xffffffffffffffff)
#define ZZ9K_MEDIA_PTS_MODULUS      (UINT64_C(1) << 33)

typedef struct ZZ9KMediaClock {
  uint64_t ticks;
  uint64_t remainder;
} ZZ9KMediaClock;

#define ZZ9K_MNT_MANUFACTURER       0x6d6eU
#define ZZ9K_PRODUCT_Z2             3U
#define ZZ9K_PRODUCT_Z3             4U

#define ZZ9K_ARM_MEMORY_START       0x00200000UL
#define ZZ9K_AMIGA_MEMORY_OFFSET    0x00010000UL
#define ZZ9K_AMIGA_MEMORY_LIMIT     0x10000000UL
#define ZZ9K_ARM_MEMORY_VISIBLE_END \
  (ZZ9K_ARM_MEMORY_START + (ZZ9K_AMIGA_MEMORY_LIMIT - ZZ9K_AMIGA_MEMORY_OFFSET))

/*
 * Legacy firmware-serviced board window. The firmware maps board offsets
 * 0xa000..0xffff to this ARM buffer for SD/USB proxy and firmware-update I/O.
 * Current firmware never places the SDK v2 bootstrap mailbox here, because
 * storage staging overwrites this window: Zorro III uses the main board
 * aperture, and Zorro II uses its aperture once the RTG driver acknowledges
 * the generation-2 layout (until then it publishes address 0). Older Zorro II
 * firmware published board 0xd000 in this window, so clients still map it.
 * Clients must map the address published in ZZ9K_REG_SDK_MAILBOX_HI/LO and
 * size the rings from the descriptor, never assume a placement.
 */
#define ZZ9K_MAPPED_IO_ARM_START    0x3FF70000UL
#define ZZ9K_MAPPED_IO_BOARD_OFFSET 0x0000A000UL
#define ZZ9K_MAPPED_IO_WINDOW_SIZE  0x00006000UL

/*
 * SDK v2 bootstrap registers. Reads use the low board offsets below so older
 * firmware can expose the mailbox through the ARM-serviced request path.
 * Write doorbells must use the Z3 HDL register aperture when advertised.
 */
#define ZZ9K_Z3_REGISTER_WINDOW_OFFSET 0x00001000U
#define ZZ9K_REG_CONFIG             0x0004U
#define ZZ9K_REG_SDK_MAGIC          0x0100U
#define ZZ9K_REG_SDK_VERSION        0x0102U
#define ZZ9K_REG_SDK_MAILBOX_HI     0x0104U
#define ZZ9K_REG_SDK_MAILBOX_LO     0x0106U
#define ZZ9K_REG_SDK_DOORBELL       0x0108U
#define ZZ9K_REG_SDK_STATUS         0x010aU
#define ZZ9K_REG_SDK_IRQ_ACK        0x010cU
#define ZZ9K_REG_SDK_DIAG_WRITE     0x0110U
#define ZZ9K_REG_SDK_DIAG_DATA      0x0114U
#define ZZ9K_REG_SDK_DIAG_Z3ADDR    0x0118U
#define ZZ9K_REG_SDK_MAGIC_VALUE    0x5a39U

/* Direct FPGA bootstrap pair. Reads return the high/low halves of the
 * compile-time aperture descriptor. After reserving every advertised region,
 * the RTG driver writes the ACK token to the low half; SDK clients only read
 * and validate the acknowledged mailbox layout. Board offsets are 0x111c and
 * 0x111e once the 0x1000 direct-register window base is included. */
#define ZZ9K_REG_APERTURE_INFO_HI    0x011cU
#define ZZ9K_REG_APERTURE_INFO_LO_ACK 0x011eU
#define ZZ9K_APERTURE_ACK_TOKEN      0xa502U
#define ZZ9K_APERTURE_INFO_LEGACY    0x00000000UL
#define ZZ9K_APERTURE_INFO_2M        0x5a020502UL
#define ZZ9K_APERTURE_INFO_4M        0x5a020704UL
#define ZZ9K_APERTURE_INFO_8M        0x5a020708UL

/*
 * ZZ9000.CFG query interface (firmware ABI >= 2.3): write a key id to
 * CONFIG_KEY, then read the value back from CONFIG_KEY and the
 * "present in the config file" flag from CONFIG_PRESENT. On older
 * firmware the group reads as zero, so every key reports absent.
 */
#define ZZ9K_REG_CONFIG_KEY         0x00e8U
#define ZZ9K_REG_CONFIG_PRESENT     0x00eaU
#define ZZ9K_CFG_KEY_INT2           5U

/*
 * Firmware build id: three 16-bit words of one 48-bit number, most
 * significant first, printed as 12 hex digits. BUILD_DIRTY is 1 when the
 * image was built from a tree with local changes. These keys do not come
 * from the config file; firmware without them reports them absent.
 */
#define ZZ9K_CFG_KEY_BUILD_ID_HI    42U
#define ZZ9K_CFG_KEY_BUILD_ID_MID   43U
#define ZZ9K_CFG_KEY_BUILD_ID_LO    44U
#define ZZ9K_CFG_KEY_BUILD_DIRTY    45U

/*
 * Scroll copy profile, query only: how the firmware moves overlapping plain
 * blits. ZZ9K_SCROLL_COPY_PROFILE_BURST means 64-byte NEON bursts. Firmware
 * without the key reports it absent.
 */
#define ZZ9K_CFG_KEY_SCROLL_COPY_PROFILE 46U
#define ZZ9K_SCROLL_COPY_PROFILE_BURST   1U

/* Live RasterIX clock state. Only when the query reports present, write
 * AUTO or ON as a 16-bit word to the low board offset below. */
#define ZZ9K_CFG_KEY_RASTERIX_CLOCK       47U
#define ZZ9K_REG_RASTERIX_CLOCK           0x0138U
#define ZZ9K_RASTERIX_CLOCK_AUTO          0U
#define ZZ9K_RASTERIX_CLOCK_ON            1U
#define ZZ9K_RASTERIX_CLOCK_ASLEEP        2U
#define ZZ9K_RASTERIX_CLOCK_WAKES_SHIFT   2U

/*
 * Live ARM CPU clock state. Only when the query reports present, write
 * AUTO, PERFORMANCE or POWERSAVE as a 16-bit word to the low board offset
 * below. In the value, POLICY_MASK selects the policy. LOW is set while the
 * ARM runs at 500 or 400 MHz (clear at 667 MHz) and DEEP is also set at
 * 400 MHz; ignore the other bits. LOW and DEEP can settle after a write, so
 * confirm a write by the policy bits.
 */
#define ZZ9K_CFG_KEY_CPU_CLOCK            48U
/* Query only: the working clock in MHz while the card runs the
 * cpu_overclock plan of ZZ9000.CFG (683..1100), 0 at the 667 MHz boot
 * clock. Present on firmware that reads the cpu_overclock key. Only the
 * file changes it, at the next cold boot. */
#define ZZ9K_CFG_KEY_CPU_OVERCLOCK        52U
/* Query only, when present: bits 10:0 give actual MHz, including idle.
 * Bits 15:14 report a ceiling that reduces the working clock, even during
 * Auto idle. Zero means no reduction. Ignore bits 13:11. */
#define ZZ9K_CFG_KEY_CPU_THERMAL          53U
#define ZZ9K_CPU_THERMAL_MHZ_MASK         0x07ffU
#define ZZ9K_CPU_THERMAL_SHIFT            14U
#define ZZ9K_CPU_THERMAL_900              1U
#define ZZ9K_CPU_THERMAL_667              2U
#define ZZ9K_CPU_THERMAL_500              3U
#define ZZ9K_REG_CPU_CLOCK                0x013cU
#define ZZ9K_CPU_CLOCK_AUTO               0U
#define ZZ9K_CPU_CLOCK_PERFORMANCE        1U
#define ZZ9K_CPU_CLOCK_POWERSAVE          2U
#define ZZ9K_CPU_CLOCK_POLICY_MASK        3U
#define ZZ9K_CPU_CLOCK_LOW                4U
#define ZZ9K_CPU_CLOCK_DEEP               8U

/*
 * Zorro III bus level for card memory. Only when the query reports present,
 * the value is the level in use: SAFE, FAST or FASTEST. SAFE answers a
 * write to card memory after the card's memory port has taken it, which is
 * what firmware without this key does. FAST answers when the write is handed
 * to the port. FASTEST also answers before the data strobes and reads ahead;
 * it includes FAST (bit 0). Write one of the three as a 16-bit word to the
 * low board offset below. It applies from the next bus cycle and is not
 * stored; the ZZ9000.CFG key zorro3_write sets the level at boot. A card
 * that cannot do FASTEST does not report it after the write, so read the
 * level back.
 */
#define ZZ9K_CFG_KEY_Z3_WRITE             50U
#define ZZ9K_REG_Z3_WRITE                 0x0140U
#define ZZ9K_Z3_WRITE_SAFE                0U
#define ZZ9K_Z3_WRITE_FAST                1U
#define ZZ9K_Z3_WRITE_FASTEST             3U

#define ZZ9K_INTERRUPT_ETH          0x0001U
#define ZZ9K_INTERRUPT_AUDIO        0x0002U
#define ZZ9K_INTERRUPT_VBLANK       0x0004U
#define ZZ9K_INTERRUPT_SDK          0x0008U
#define ZZ9K_CONFIG_ACK_MODE        0x0008U
#define ZZ9K_CONFIG_ACK_ETH         0x0010U
#define ZZ9K_CONFIG_ACK_AUDIO       0x0020U
#define ZZ9K_CONFIG_ACK_VBLANK      0x0040U
#define ZZ9K_CONFIG_ACK_SDK         0x0080U

#define ZZ9K_SDK_IRQ_ACK_VALUE      0x0001U
#define ZZ9K_SDK_IRQ_ENABLE_VALUE   0x0002U
#define ZZ9K_SDK_IRQ_DISABLE_VALUE  0x0004U

enum ZZ9KStatus {
  ZZ9K_STATUS_OK = 0,
  ZZ9K_STATUS_QUEUED = 1,
  ZZ9K_STATUS_BUSY = 2,
  ZZ9K_STATUS_UNSUPPORTED = 3,
  ZZ9K_STATUS_BAD_REQUEST = 4,
  ZZ9K_STATUS_BAD_HANDLE = 5,
  ZZ9K_STATUS_NO_MEMORY = 6,
  ZZ9K_STATUS_TIMEOUT = 7,
  ZZ9K_STATUS_CANCELLED = 8,
  ZZ9K_STATUS_IO_ERROR = 9,
  ZZ9K_STATUS_NOT_FOUND = 10,
  ZZ9K_STATUS_MODULE_MISSING = 11,
  ZZ9K_STATUS_MODULE_MISMATCH = 12,
  ZZ9K_STATUS_LIBRARY_TOO_OLD = 13,
  ZZ9K_STATUS_INTERNAL_ERROR = 0xffff
};

enum ZZ9KEntryFlags {
  ZZ9K_ENTRY_INLINE_PAYLOAD = 1U << 0,
  ZZ9K_ENTRY_BUFFER_PAYLOAD = 1U << 1,
  ZZ9K_ENTRY_ASYNC = 1U << 2,
  ZZ9K_ENTRY_NEEDS_IRQ = 1U << 3,
  ZZ9K_ENTRY_CANCEL_REQUEST = 1U << 4,
  /*
   * A nonzero client id occupies the otherwise-reserved high eleven bits.
   * Untagged requests remain ABI-compatible unowned requests.
   */
  ZZ9K_ENTRY_CLIENT_ID_SHIFT = 5,
  ZZ9K_ENTRY_CLIENT_ID_MASK = 0xffe0U
};

enum ZZ9KService {
  ZZ9K_SERVICE_CORE = 0x0000,
  ZZ9K_SERVICE_MEMORY = 0x0100,
  ZZ9K_SERVICE_SURFACE = 0x0200,
  ZZ9K_SERVICE_GFX = 0x0300,
  ZZ9K_SERVICE_IMAGE = 0x0400,
  ZZ9K_SERVICE_AUDIO = 0x0500,
  ZZ9K_SERVICE_CODEC = 0x0600,
  ZZ9K_SERVICE_STORAGE = 0x0700,
  ZZ9K_SERVICE_CRYPTO = 0x0800,
  ZZ9K_SERVICE_DIAG = 0x0900,
  ZZ9K_SERVICE_MODULE = 0x0a00,
  ZZ9K_SERVICE_VIDEO = 0x0b00,
  ZZ9K_SERVICE_APP = 0x0c00,
  ZZ9K_SERVICE_VENDOR = 0x8000,
  /* Console encoder in the vendor range (AmiNetXDuo). */
  ZZ9K_SERVICE_CONSOLE = 0x8200
};

enum ZZ9KOpcode {
  ZZ9K_OP_NOP = ZZ9K_SERVICE_CORE + 0x00,
  ZZ9K_OP_QUERY_CAPS = ZZ9K_SERVICE_CORE + 0x01,
  ZZ9K_OP_PING = ZZ9K_SERVICE_CORE + 0x02,
  ZZ9K_OP_CANCEL = ZZ9K_SERVICE_CORE + 0x03,
  ZZ9K_OP_QUERY_SERVICE = ZZ9K_SERVICE_CORE + 0x04,
  ZZ9K_OP_QUERY_APERTURE_LAYOUT = ZZ9K_SERVICE_CORE + 0x05,
  /*
   * Reclaim every resource owned by the tagged client. The client id is in
   * ZZ9K_ENTRY_CLIENT_ID_MASK; no payload is carried.
   */
  ZZ9K_OP_CLIENT_RELEASE = ZZ9K_SERVICE_CORE + 0x06,

  ZZ9K_OP_ALLOC_SHARED = ZZ9K_SERVICE_MEMORY + 0x00,
  ZZ9K_OP_FREE_SHARED = ZZ9K_SERVICE_MEMORY + 0x01,
  ZZ9K_OP_MEM_FILL = ZZ9K_SERVICE_MEMORY + 0x02,
  ZZ9K_OP_MEM_COPY = ZZ9K_SERVICE_MEMORY + 0x03,

  ZZ9K_OP_ALLOC_SURFACE = ZZ9K_SERVICE_SURFACE + 0x00,
  ZZ9K_OP_FREE_SURFACE = ZZ9K_SERVICE_SURFACE + 0x01,
  ZZ9K_OP_MAP_FRAMEBUFFER_SURFACE = ZZ9K_SERVICE_SURFACE + 0x02,
  ZZ9K_OP_FILL_SURFACE = ZZ9K_SERVICE_SURFACE + 0x03,
  ZZ9K_OP_COPY_SURFACE = ZZ9K_SERVICE_SURFACE + 0x04,
  ZZ9K_OP_QUERY_PALETTE = ZZ9K_SERVICE_SURFACE + 0x05,

  ZZ9K_OP_SCALE_IMAGE = ZZ9K_SERVICE_IMAGE + 0x00,
  ZZ9K_OP_DECODE_JPEG = ZZ9K_SERVICE_IMAGE + 0x01,
  ZZ9K_OP_DECODE_PNG = ZZ9K_SERVICE_IMAGE + 0x02,
  ZZ9K_OP_DECODE_GIF = ZZ9K_SERVICE_IMAGE + 0x03,
  ZZ9K_OP_IMAGE_SESSION_BEGIN = ZZ9K_SERVICE_IMAGE + 0x04,
  ZZ9K_OP_IMAGE_SESSION_FEED = ZZ9K_SERVICE_IMAGE + 0x05,
  ZZ9K_OP_IMAGE_SESSION_CLOSE = ZZ9K_SERVICE_IMAGE + 0x06,
  ZZ9K_OP_SCALE_IMAGE_CLIPPED = ZZ9K_SERVICE_IMAGE + 0x07,
  ZZ9K_OP_IMAGE_ANIMATION_FRAME_NEXT = ZZ9K_SERVICE_IMAGE + 0x08,
  ZZ9K_OP_IMAGE_ANIMATION_FRAME_PRESENT = ZZ9K_SERVICE_IMAGE + 0x09,
  ZZ9K_OP_IMAGE_ANIMATION_FRAME_RETIRE = ZZ9K_SERVICE_IMAGE + 0x0a,
  ZZ9K_OP_IMAGE_ANIMATION_RESTART = ZZ9K_SERVICE_IMAGE + 0x0b,

  ZZ9K_OP_DECODE_MP3 = ZZ9K_SERVICE_AUDIO + 0x00,
  ZZ9K_OP_MIX_AUDIO = ZZ9K_SERVICE_AUDIO + 0x01,
  ZZ9K_OP_RESAMPLE_AUDIO = ZZ9K_SERVICE_AUDIO + 0x02,
  ZZ9K_OP_AUDIO_STREAM_BEGIN = ZZ9K_SERVICE_AUDIO + 0x03,
  ZZ9K_OP_AUDIO_STREAM_FEED = ZZ9K_SERVICE_AUDIO + 0x04,
  ZZ9K_OP_AUDIO_STREAM_READ = ZZ9K_SERVICE_AUDIO + 0x05,
  ZZ9K_OP_AUDIO_STREAM_CLOSE = ZZ9K_SERVICE_AUDIO + 0x06,
  ZZ9K_OP_AUDIO_STREAM_PLAY = ZZ9K_SERVICE_AUDIO + 0x07,
  ZZ9K_OP_AUDIO_STREAM_STOP = ZZ9K_SERVICE_AUDIO + 0x08,
  /* Firmware-authoritative audio control plane (scenes, trims, metering).
   * SHORT-task dispatch with 48-byte inline payloads; firmware without
   * these handlers completes ZZ9K_STATUS_UNSUPPORTED. Firmware that has
   * them advertises ZZ9K_CAP_AUDIO_CONTROL. */
  ZZ9K_OP_AUDIO_SCENE_SELECT = ZZ9K_SERVICE_AUDIO + 0x09,
  ZZ9K_OP_AUDIO_SCENE_WRITE = ZZ9K_SERVICE_AUDIO + 0x0a,
  ZZ9K_OP_AUDIO_TRIM_SUBMIT = ZZ9K_SERVICE_AUDIO + 0x0b,
  ZZ9K_OP_AUDIO_METER_READ = ZZ9K_SERVICE_AUDIO + 0x0c,
  ZZ9K_OP_AUDIO_SCENE_SAVE = ZZ9K_SERVICE_AUDIO + 0x0d,
  ZZ9K_OP_AUDIO_CONTROL_STATE_GET = ZZ9K_SERVICE_AUDIO + 0x0e,
  /* Audio fabric direct-ring producer plane (implemented in
   * firmware): producers acquire generation-bound host-visible PCM
   * rings and publish cursors through shared control lines, so the
   * steady data path needs no synchronous mailbox work. Firmware that
   * has the plane advertises ZZ9K_CAP_AUDIO_FABRIC. Values
   * 0x050f..0x0511 belonged to the retired copy-submit lease
   * transport and are never reused. */
  ZZ9K_OP_AUDIO_FABRIC_STATE_GET = ZZ9K_SERVICE_AUDIO + 0x12,
  ZZ9K_OP_AUDIO_RING_ACQUIRE = ZZ9K_SERVICE_AUDIO + 0x13,
  ZZ9K_OP_AUDIO_RING_RELEASE = ZZ9K_SERVICE_AUDIO + 0x14,
  ZZ9K_OP_AUDIO_STREAM_GAIN = ZZ9K_SERVICE_AUDIO + 0x15,
  ZZ9K_OP_AUDIO_STREAM_BEGIN_EX = ZZ9K_SERVICE_AUDIO + 0x16,
  /* Transmitter playback clock. Retired frames are DMA periods crossed
   * while a producer was live; lead frames are written to the TX ring
   * but not yet retired. output_rate is the formatter rate. */
  ZZ9K_OP_AUDIO_OUTPUT_CLOCK = ZZ9K_SERVICE_AUDIO + 0x17,
  /* Wavetable voice engine (zz9k/voice.h): a firmware-mixed slot of up to
   * 32 voices driven by timestamped records in a shared-memory ring. The
   * opcodes dispatch from firmware on both buses, which advertise them
   * with ZZ9K_SERVICE_FLAG_AUDIO_VOICE. */
  ZZ9K_OP_AUDIO_VOICE_OPEN = ZZ9K_SERVICE_AUDIO + 0x18,
  ZZ9K_OP_AUDIO_VOICE_CLOSE = ZZ9K_SERVICE_AUDIO + 0x19,
  ZZ9K_OP_AUDIO_VOICE_RESET = ZZ9K_SERVICE_AUDIO + 0x1a,
  ZZ9K_OP_AUDIO_VOICE_UPLOAD = ZZ9K_SERVICE_AUDIO + 0x1b,

  ZZ9K_OP_DECOMPRESS = ZZ9K_SERVICE_CODEC + 0x00,
  ZZ9K_OP_DECOMPRESS_TEST = ZZ9K_SERVICE_CODEC + 0x01,
  ZZ9K_OP_DECOMPRESS_STREAM_BEGIN = ZZ9K_SERVICE_CODEC + 0x02,
  ZZ9K_OP_DECOMPRESS_STREAM_READ = ZZ9K_SERVICE_CODEC + 0x03,
  ZZ9K_OP_DECOMPRESS_STREAM_CLOSE = ZZ9K_SERVICE_CODEC + 0x04,
  ZZ9K_OP_DECOMPRESS_STREAM_FEED = ZZ9K_SERVICE_CODEC + 0x05,
  ZZ9K_OP_DECOMPRESS_BATCH = ZZ9K_SERVICE_CODEC + 0x06,

  ZZ9K_OP_CRYPTO_HASH = ZZ9K_SERVICE_CRYPTO + 0x00,
  ZZ9K_OP_CRYPTO_STREAM = ZZ9K_SERVICE_CRYPTO + 0x01,
  ZZ9K_OP_CRYPTO_AEAD = ZZ9K_SERVICE_CRYPTO + 0x02,
  ZZ9K_OP_CRYPTO_KX        = ZZ9K_SERVICE_CRYPTO + 0x03,
  ZZ9K_OP_CRYPTO_VERIFY    = ZZ9K_SERVICE_CRYPTO + 0x04,
  ZZ9K_OP_CRYPTO_MODPOW    = ZZ9K_SERVICE_CRYPTO + 0x05,

  /* 0x0b00..0x0b03 were the experimental video-session ops (begin, write,
   * decode, close). They are retired and stay reserved: firmware answers
   * them ZZ9K_STATUS_UNSUPPORTED and will not reuse the numbers. */
  ZZ9K_OP_MEDIA_SESSION_BEGIN = ZZ9K_SERVICE_VIDEO + 0x04,
  ZZ9K_OP_MEDIA_SESSION_WRITE = ZZ9K_SERVICE_VIDEO + 0x05,
  ZZ9K_OP_MEDIA_SESSION_DECODE = ZZ9K_SERVICE_VIDEO + 0x06,
  ZZ9K_OP_MEDIA_SESSION_AUDIO_READ = ZZ9K_SERVICE_VIDEO + 0x07,
  ZZ9K_OP_MEDIA_SESSION_PRESENT = ZZ9K_SERVICE_VIDEO + 0x08,
  ZZ9K_OP_MEDIA_SESSION_DISCARD = ZZ9K_SERVICE_VIDEO + 0x09,
  ZZ9K_OP_MEDIA_SESSION_STATUS = ZZ9K_SERVICE_VIDEO + 0x0a,
  ZZ9K_OP_MEDIA_SESSION_AUDIO_BIND = ZZ9K_SERVICE_VIDEO + 0x0b,
  ZZ9K_OP_MEDIA_SESSION_AUDIO_UNBIND = ZZ9K_SERVICE_VIDEO + 0x0c,
  ZZ9K_OP_MEDIA_SESSION_CLOSE = ZZ9K_SERVICE_VIDEO + 0x0d,
  ZZ9K_OP_MEDIA_SESSION_OUTPUT_CONFIG = ZZ9K_SERVICE_VIDEO + 0x0e,
  ZZ9K_OP_MEDIA_SESSION_SUBPICTURE = ZZ9K_SERVICE_VIDEO + 0x0f,
  ZZ9K_OP_MEDIA_SESSION_REFRESH = ZZ9K_SERVICE_VIDEO + 0x10,

  ZZ9K_OP_APP_QUERY = ZZ9K_SERVICE_APP + 0x00,
  ZZ9K_OP_APP_CLAIM = ZZ9K_SERVICE_APP + 0x01,
  ZZ9K_OP_APP_LOAD_BEGIN = ZZ9K_SERVICE_APP + 0x02,
  ZZ9K_OP_APP_LOAD_CHUNK = ZZ9K_SERVICE_APP + 0x03,
  ZZ9K_OP_APP_LOAD_END = ZZ9K_SERVICE_APP + 0x04,
  ZZ9K_OP_APP_START = ZZ9K_SERVICE_APP + 0x05,
  ZZ9K_OP_APP_STOP = ZZ9K_SERVICE_APP + 0x06,
  ZZ9K_OP_APP_LIST = ZZ9K_SERVICE_APP + 0x09,
  ZZ9K_OP_APP_RELEASE = ZZ9K_SERVICE_APP + 0x0a,
  ZZ9K_OP_APP_KICK = ZZ9K_SERVICE_APP + 0x0b,
  /* AAR block-store administration (zz9k-blockstore): no claim handle. */
  ZZ9K_OP_APP_BLOCK_LIST = ZZ9K_SERVICE_APP + 0x0c,
  ZZ9K_OP_APP_BLOCK_CREATE = ZZ9K_SERVICE_APP + 0x0d,
  ZZ9K_OP_APP_BLOCK_CREATE_STATUS = ZZ9K_SERVICE_APP + 0x0e,
  ZZ9K_OP_APP_BLOCK_DELETE = ZZ9K_SERVICE_APP + 0x0f,
  ZZ9K_OP_APP_BLOCK_PROTECT = ZZ9K_SERVICE_APP + 0x10,
  ZZ9K_OP_DIAG_READ = ZZ9K_SERVICE_DIAG + 0x00,
  ZZ9K_OP_DIAG_TIMING = ZZ9K_SERVICE_DIAG + 0x01,
  ZZ9K_OP_DIAG_SCHED = ZZ9K_SERVICE_DIAG + 0x02,
  ZZ9K_OP_DIAG_MEMORY = ZZ9K_SERVICE_DIAG + 0x03,

  ZZ9K_OP_MODULE_STATUS = ZZ9K_SERVICE_MODULE + 0x00,
  ZZ9K_OP_MINIGL_MODULE_ACQUIRE = ZZ9K_SERVICE_MODULE + 0x01,
  ZZ9K_OP_MINIGL_MODULE_RELEASE = ZZ9K_SERVICE_MODULE + 0x02,

  ZZ9K_OP_CONSOLE_ENCODE = ZZ9K_SERVICE_CONSOLE + 0x00
};

enum ZZ9KCapability {
  ZZ9K_CAP_MAILBOX = 1U << 0,
  ZZ9K_CAP_IRQ_COMPLETION = 1U << 1,
  ZZ9K_CAP_SHARED_ALLOC = 1U << 2,
  ZZ9K_CAP_SURFACES = 1U << 3,
  ZZ9K_CAP_FRAMEBUFFER_SURFACE = 1U << 4,
  ZZ9K_CAP_IMAGE_DECODE = 1U << 5,
  ZZ9K_CAP_IMAGE_SCALE = 1U << 6,
  ZZ9K_CAP_AUDIO_DECODE = 1U << 7,
  ZZ9K_CAP_CRYPTO = 1U << 8,
  ZZ9K_CAP_MODULES = 1U << 9,
  ZZ9K_CAP_MEMORY_OPS = 1U << 10,
  ZZ9K_CAP_DIAGNOSTICS = 1U << 11,
  ZZ9K_CAP_DOORBELL = 1U << 12,
  ZZ9K_CAP_POLLING_COMPLETION = 1U << 13,
  ZZ9K_CAP_SERVICE_DISCOVERY = 1U << 14,
  ZZ9K_CAP_SURFACE_OPS = 1U << 15,
  ZZ9K_CAP_COMPRESSION = 1U << 16,
  ZZ9K_CAP_GFX_OPS = 1U << 17,
  ZZ9K_CAP_STORAGE_OPS = 1U << 18,
  ZZ9K_CAP_AUDIO_PLAYBACK = 1U << 19,
  /* Firmware serves ZZ9K_ALLOC_HOST_WINDOW allocations from a small heap
   * that is reachable through the Zorro 2 board window. */
  ZZ9K_CAP_HOST_WINDOW_HEAP = 1U << 20,
  ZZ9K_CAP_VIDEO_DECODE = 1U << 21,
  ZZ9K_CAP_MEDIA_SESSION = 1U << 22,
  /* AUDIO_STREAM_FEED_DRAIN preserves partial compressed input while
   * draining complete frames and the bound playback tail. */
  ZZ9K_CAP_AUDIO_STREAM_DRAIN = 1U << 23,
  /* The firmware publishes an aperture-relative Zorro 2 memory layout; the
   * RTG driver acknowledges it before HOST_WINDOW becomes mappable. */
  ZZ9K_CAP_APERTURE_LAYOUT = 1U << 24,
  /* Audio control plane / metering (append-only). */
  ZZ9K_CAP_AUDIO_CONTROL = 1U << 25,
  ZZ9K_CAP_AUDIO_METERING = 1U << 26,
  /* Audio fabric compositor (direct-ring producer plane, opcodes
   * 0x0512+; append-only). */
  ZZ9K_CAP_AUDIO_FABRIC = 1U << 27,
  /* Codec capability flags for the FLAC and Vorbis audio-stream backends. */
  ZZ9K_CAP_AUDIO_FLAC = 1U << 28,
  ZZ9K_CAP_AUDIO_VORBIS = 1U << 29,
  /* Zorro III: card-only allocations for preloaded media input. */
  ZZ9K_CAP_MEDIA_INPUT = 1U << 30
};

enum ZZ9KModuleState {
  ZZ9K_MODULE_LOADED = 0,
  ZZ9K_MODULE_MISSING = 1,
  ZZ9K_MODULE_REJECTED_ABI = 2,
  ZZ9K_MODULE_REJECTED_HASH = 3,
  ZZ9K_MODULE_REJECTED_SLOT = 4,
  ZZ9K_MODULE_REJECTED_SERVICE = 5,
  ZZ9K_MODULE_FAULTED = 6,
  ZZ9K_MODULE_AVAILABLE = 7,
  ZZ9K_MODULE_LOADING = 8,
  ZZ9K_MODULE_LOAD_FAILED = 9
};

typedef struct ZZ9KModuleStatusRequestPayload {
  uint8_t index[4];
  uint8_t reserved[44];
} ZZ9KModuleStatusRequestPayload;

typedef struct ZZ9KModuleStatusPayload {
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
} ZZ9KModuleStatusPayload;

#define ZZ9K_APERTURE_LAYOUT_GENERATION_SHIFT 16U
#define ZZ9K_APERTURE_LAYOUT_GENERATION_MASK  0xffff0000UL
#define ZZ9K_APERTURE_LAYOUT_FLAGS_MASK       0x0000ffffUL
#define ZZ9K_APERTURE_LAYOUT_GENERATION_1     1U
#define ZZ9K_APERTURE_LAYOUT_GENERATION_2     2U
#define ZZ9K_APERTURE_PROFILE(generation, flags) \
  ((((uint32_t)(generation)) << ZZ9K_APERTURE_LAYOUT_GENERATION_SHIFT) | \
   ((uint32_t)(flags) & ZZ9K_APERTURE_LAYOUT_FLAGS_MASK))

enum ZZ9KApertureFlags {
  ZZ9K_APERTURE_FLAG_VALID = 1U << 0,
  ZZ9K_APERTURE_FLAG_ACKED = 1U << 1,
  ZZ9K_APERTURE_FLAG_HOST_WINDOW = 1U << 2,
  ZZ9K_APERTURE_FLAG_PIP = 1U << 3
};

enum ZZ9KApertureLayoutState {
  ZZ9K_APERTURE_LAYOUT_LEGACY = 0,
  ZZ9K_APERTURE_LAYOUT_UNACKNOWLEDGED = 1,
  ZZ9K_APERTURE_LAYOUT_ACTIVE = 2,
  ZZ9K_APERTURE_LAYOUT_INVALID = 3
};

/*
 * ZZ9K_OP_ALLOC_SHARED flag bits. HOST_WINDOW asks the firmware to place
 * the buffer in the board-window-reachable heap so a Zorro 2 host can map
 * it (the library strips the bit on Zorro 3, where the whole shared heap
 * is mappable). CARD_ONLY declares that the 68k never touches the buffer
 * contents: the library skips the board-window mapping and leaves
 * ZZ9KSharedBuffer.data NULL, so the buffer is usable by handle only.
 * MEDIA requires CARD_ONLY and asks firmware for owner-tracked storage from
 * the card pool's 64 MiB preload-input class rather than the small shared
 * heap.
 * Generation-1 firmware publishes a board-relative layout and requires a
 * bootstrap acknowledgement before the host heap becomes active. The
 * library accepts only the canonical 2, 4, and software-ready 8 MB profiles,
 * requires the AutoConfig size to match, and validates every returned range.
 * Firmware without ZZ9K_CAP_APERTURE_LAYOUT retains the historical fixed
 * 4 MB behavior; legacy 2 MB HOST_WINDOW requests remain unsupported.
 */
enum ZZ9KAllocFlags {
  ZZ9K_ALLOC_HOST_WINDOW = 1U << 0,
  ZZ9K_ALLOC_CARD_ONLY = 1U << 1,
  ZZ9K_ALLOC_MEDIA = 1U << 2
};

#define ZZ9K_HOST_WINDOW_MIN_BOARD_SIZE 0x00400000U /* legacy fixed profile */

enum ZZ9KServiceFlags {
  ZZ9K_SERVICE_FLAG_FIRMWARE = 1U << 0,
  ZZ9K_SERVICE_FLAG_MODULE = 1U << 1,
  ZZ9K_SERVICE_FLAG_ASYNC = 1U << 2,
  ZZ9K_SERVICE_FLAG_ZERO_COPY = 1U << 3,
  ZZ9K_SERVICE_FLAG_MEMORY_MEDIA_INPUT = 1U << 16,
  ZZ9K_SERVICE_FLAG_SURFACE_PALETTE_QUERY = 1U << 16,
  ZZ9K_SERVICE_FLAG_IMAGE_JPEG_BASELINE = 1U << 16,
  ZZ9K_SERVICE_FLAG_IMAGE_JPEG_PROGRESSIVE = 1U << 17,
  ZZ9K_SERVICE_FLAG_IMAGE_JPEG_DIRECT_BGRA = 1U << 18,
  ZZ9K_SERVICE_FLAG_IMAGE_JPEG_SCALING = 1U << 19,
  ZZ9K_SERVICE_FLAG_IMAGE_STREAMING_INPUT = 1U << 20,
  ZZ9K_SERVICE_FLAG_IMAGE_TILE_OUTPUT = 1U << 21,
  ZZ9K_SERVICE_FLAG_IMAGE_FRAMEBUFFER_OUTPUT = 1U << 22,
  ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BILINEAR = 1U << 23,
  ZZ9K_SERVICE_FLAG_IMAGE_SCALE_CLIPPED = 1U << 24,
  ZZ9K_SERVICE_FLAG_IMAGE_PNG_DIRECT_BGRA = 1U << 25,
  ZZ9K_SERVICE_FLAG_IMAGE_RGB888_OUTPUT = 1U << 26,
  ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BGRA_TO_RGB555_RGB565 = 1U << 27,
  ZZ9K_SERVICE_FLAG_IMAGE_WEBP = 1U << 28,
  ZZ9K_SERVICE_FLAG_IMAGE_WEBP_ANIMATION = 1U << 29,
  ZZ9K_SERVICE_FLAG_IMAGE_PNG_ONE_SHOT = 1U << 30,

  ZZ9K_SERVICE_FLAG_AUDIO_MP3_DECODE = 1U << 16,
  ZZ9K_SERVICE_FLAG_AUDIO_PCM_MIX = 1U << 17,
  ZZ9K_SERVICE_FLAG_AUDIO_RESAMPLE = 1U << 18,
  ZZ9K_SERVICE_FLAG_AUDIO_PCM16_STEREO = 1U << 19,
  ZZ9K_SERVICE_FLAG_AUDIO_MP3_STREAM = 1U << 20,
  /* Control-plane audio opcodes (0x0509+) are dispatchable. Reported in
   * the audio service flags. */
  ZZ9K_SERVICE_FLAG_AUDIO_CONTROL = 1U << 21,
  /* Direct-ring fabric opcodes (0x0512+) are dispatchable. Reported in
   * the audio service flags. */
  ZZ9K_SERVICE_FLAG_AUDIO_FABRIC = 1U << 22,
  /* Rate-bearing direct-ring leases (AHI migration): acquire may
   * carry ZZ9K_AUDIO_RING_ACQUIRE_FLAG_SOURCE_RATE and a source rate;
   * firmware converts per-slot with the qualified kernel. Reported in
   * the audio service flags. */
  ZZ9K_SERVICE_FLAG_AUDIO_FABRIC_RATE = 1U << 23,
  /* Per-session SDK stream attenuation through the fabric pump. */
  ZZ9K_SERVICE_FLAG_AUDIO_STREAM_GAIN = 1U << 24,
  /* Stream capability flags for the FLAC and Vorbis backends. */
  ZZ9K_SERVICE_FLAG_AUDIO_FLAC_STREAM = 1U << 25,
  ZZ9K_SERVICE_FLAG_AUDIO_VORBIS_STREAM = 1U << 26,
  /* AUDIO_STREAM_BEGIN and BEGIN_EX honour output_hz (a maximum rate:
   * the stream rate divided by 1, 2 or 4 through a low-pass decimator)
   * and output_channels (1 mixes stereo down, 2 duplicates mono). */
  ZZ9K_SERVICE_FLAG_AUDIO_STREAM_REDUCE = 1U << 27,
  /* The wavetable voice engine opcodes (ZZ9K_OP_AUDIO_VOICE_*) are
   * advertised. The firmware sets it on Zorro III and on Zorro II, where
   * the session's buffers must fit the host window, so an open can still
   * answer ZZ9K_STATUS_NO_MEMORY. */
  ZZ9K_SERVICE_FLAG_AUDIO_VOICE = 1U << 28,
  /* The voice engine accepts the stereo sample formats
   * ZZ9K_VOICE_FORMAT_S8S and ZZ9K_VOICE_FORMAT_S16S in an UPLOAD DEFINE
   * (interleaved left and right). Reported together with
   * ZZ9K_SERVICE_FLAG_AUDIO_VOICE. */
  ZZ9K_SERVICE_FLAG_AUDIO_VOICE_STEREO = 1U << 29,


  ZZ9K_SERVICE_FLAG_VIDEO_MPEG1 = 1U << 16,
  ZZ9K_SERVICE_FLAG_VIDEO_MPEG_PS = 1U << 17,
  ZZ9K_SERVICE_FLAG_VIDEO_DIRECT_OVERLAY = 1U << 18,
  ZZ9K_SERVICE_FLAG_VIDEO_STREAMING_INPUT = 1U << 19,
  ZZ9K_SERVICE_FLAG_VIDEO_CORE1 = 1U << 20,
  ZZ9K_SERVICE_FLAG_VIDEO_MEDIA_SESSION = 1U << 21,
  ZZ9K_SERVICE_FLAG_VIDEO_MEDIA_MP2 = 1U << 22,
  ZZ9K_SERVICE_FLAG_VIDEO_EXPLICIT_PRESENT = 1U << 23,
  ZZ9K_SERVICE_FLAG_VIDEO_TIMELINE_90KHZ = 1U << 24,
  ZZ9K_SERVICE_FLAG_VIDEO_PCM_RING_STATUS = 1U << 25,
  ZZ9K_SERVICE_FLAG_VIDEO_AUDIO_BIND = 1U << 26,
  /* WebM backends: VP8/VP9 video with Opus or Vorbis audio, also used for
   * those codecs in Matroska. */
  ZZ9K_SERVICE_FLAG_VIDEO_WEBM_VP8 = 1U << 27,
  ZZ9K_SERVICE_FLAG_VIDEO_WEBM_VP9 = 1U << 28,
  ZZ9K_SERVICE_FLAG_VIDEO_MEDIA_OPUS = 1U << 29,
  ZZ9K_SERVICE_FLAG_VIDEO_MEDIA_VORBIS = 1U << 30,

  ZZ9K_SERVICE_FLAG_CODEC_DEFLATE_RAW = 1U << 16,
  ZZ9K_SERVICE_FLAG_CODEC_ZLIB = 1U << 17,
  ZZ9K_SERVICE_FLAG_CODEC_GZIP = 1U << 18,
  ZZ9K_SERVICE_FLAG_CODEC_LZ4_BLOCK = 1U << 19,
  ZZ9K_SERVICE_FLAG_CODEC_LZMA_ALONE = 1U << 20,
  ZZ9K_SERVICE_FLAG_CODEC_CHECKSUM = 1U << 21,
  ZZ9K_SERVICE_FLAG_CODEC_DECOMPRESS_TEST = 1U << 22,
  ZZ9K_SERVICE_FLAG_CODEC_DECOMPRESS_STREAM = 1U << 23,
  ZZ9K_SERVICE_FLAG_CODEC_DECOMPRESS_FEED = 1U << 24,
  ZZ9K_SERVICE_FLAG_CODEC_DEFLATE_FEED = 1U << 25,
  ZZ9K_SERVICE_FLAG_CODEC_ZLIB_FEED = 1U << 26,
  ZZ9K_SERVICE_FLAG_CODEC_GZIP_FEED = 1U << 27,
  ZZ9K_SERVICE_FLAG_CODEC_LZMA2 = 1U << 28,
  ZZ9K_SERVICE_FLAG_CODEC_LZH = 1U << 29,
  ZZ9K_SERVICE_FLAG_CODEC_DECOMPRESS_BATCH = 1U << 30,

  ZZ9K_SERVICE_FLAG_CRYPTO_X25519     = 1U << 16,
  ZZ9K_SERVICE_FLAG_CRYPTO_P256       = 1U << 17,
  ZZ9K_SERVICE_FLAG_CRYPTO_ECDSA_P256 = 1U << 18,
  ZZ9K_SERVICE_FLAG_CRYPTO_RSA_2048   = 1U << 19,
  ZZ9K_SERVICE_FLAG_CRYPTO_AES_GCM    = 1U << 20,
  /* P-256 keygen (scalar*G -> full 65-byte point) via the KX op's KEYGEN flag.
   * Distinct from CRYPTO_P256 (derive only): v2.2.0 advertises derive without
   * keygen, so the provider must gate ECDHE keygen offload on this bit. */
  ZZ9K_SERVICE_FLAG_CRYPTO_P256_KEYGEN = 1U << 21,
  /* Constant-time modular exponentiation (ZZ9K_OP_CRYPTO_MODPOW), up to a
   * 4096-bit modulus. Run on ARM core 1 only; callers must gate on this bit. */
  ZZ9K_SERVICE_FLAG_CRYPTO_MODPOW = 1U << 22
};

/* MPEG-2 video in Program Stream (.mpg/.vob), Transport Stream (.ts) and
 * Matroska files, with AC-3, LPCM or MP2 audio decoded on the card (a
 * Transport Stream carries MP2 only). Bit 31 does not fit an int
 * enumerator in strict C, so it is a macro. */
#define ZZ9K_SERVICE_FLAG_VIDEO_MPEG2 0x80000000UL

enum ZZ9KAudioSampleFormat {
  ZZ9K_AUDIO_SAMPLE_FORMAT_NONE = 0,
  ZZ9K_AUDIO_SAMPLE_FORMAT_S16LE = 1,
  ZZ9K_AUDIO_SAMPLE_FORMAT_S16BE = 2,
  /* 32-bit container formats: signed 32-bit linear PCM.
   * When decoding 24-bit sources into a 32-bit container, samples are
   * left-aligned (shifted left by 8 bits, occupying bits 31..8, with bits 7..0
   * zeroed) to preserve unity scale / full dynamic range. */
  ZZ9K_AUDIO_SAMPLE_FORMAT_S32LE = 3,
  ZZ9K_AUDIO_SAMPLE_FORMAT_S32BE = 4
};

/* DECODE_MP3 flags.
 *
 * EXPECT_END says the source range is a complete MP3 stream. The firmware
 * then fails the call with ZZ9K_STATUS_BAD_REQUEST when the decode stops
 * before the end of the stream (a cut-off last frame, bytes after the last
 * frame that are no tag, fewer samples than a Xing or Info header declares,
 * a stream the decoder cannot continue). Whole frames missing from a stream
 * without such a header are not detectable. A
 * trailing ID3v1 or APEv2 tag is not a fault. Running out of output space is
 * not a fault either: the call succeeds with bytes_consumed short of the
 * source length and ZZ9K_AUDIO_DECODE_RESULT_END clear. The contents of the
 * output are undefined after BAD_REQUEST.
 *
 * Without the flag the same damage decodes what it can and succeeds. */
enum ZZ9KAudioDecodeFlags {
  ZZ9K_AUDIO_DECODE_FLAG_EXPECT_END = 1U << 0
};

/* END is set when the decoder used all the source bytes. Once all the audio is
 * decoded, a trailing ID3v1 or APEv2 tag counts as used, so a complete decode
 * reports bytes_consumed equal to the source length. Without EXPECT_END a
 * damaged end also sets END (the decoder skips what it cannot decode), so END
 * alone does not prove the last frame was decoded. */
enum ZZ9KAudioDecodeResultFlags {
  ZZ9K_AUDIO_DECODE_RESULT_END = 1U << 0
};

typedef struct ZZ9KBufferPayload {
  uint32_t handle;
  uint32_t offset;
  uint32_t length;
  uint32_t aux[9];
} ZZ9KBufferPayload;

/*
 * Inline service payloads are stored as big-endian byte arrays. This keeps
 * the mailbox wire format identical on m68k, ARM, and native test hosts.
 */
typedef struct ZZ9KAllocSharedPayload {
  uint8_t length[4];
  uint8_t alignment[4];
  uint8_t flags[4];
  uint8_t reserved[36];
} ZZ9KAllocSharedPayload;

typedef struct ZZ9KSharedBufferInfoPayload {
  uint8_t handle[4];
  uint8_t arm_addr[4];
  uint8_t length[4];
  uint8_t flags[4];
  uint8_t reserved[32];
} ZZ9KSharedBufferInfoPayload;

typedef struct ZZ9KFreeSharedPayload {
  uint8_t handle[4];
  uint8_t reserved[44];
} ZZ9KFreeSharedPayload;

typedef struct ZZ9KMemFillPayload {
  uint8_t handle[4];
  uint8_t offset[4];
  uint8_t length[4];
  uint8_t value;
  uint8_t reserved[35];
} ZZ9KMemFillPayload;

typedef struct ZZ9KMemCopyPayload {
  uint8_t dst_handle[4];
  uint8_t dst_offset[4];
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t length[4];
  uint8_t flags[4];
  uint8_t reserved[24];
} ZZ9KMemCopyPayload;

typedef struct ZZ9KDiagPayload {
  uint8_t requests_completed[4];
  uint8_t requests_failed[4];
  uint8_t last_status[4];
  uint8_t pending_requests[4];
  uint8_t shared_buffers_used[4];
  uint8_t shared_heap_total[4];
  uint8_t shared_heap_free[4];
  uint8_t shared_heap_largest_free[4];
  uint8_t mailbox_arm_addr[4];
  uint8_t mailbox_ring_entries[4];
  uint8_t surfaces_used[4];
  uint8_t allocator_invalid_slots[4];
} ZZ9KDiagPayload;

typedef struct ZZ9KDiagMemoryPayload {
  uint8_t version[4];
  uint8_t layout_state[4];
  uint8_t aperture_size[4];
  uint8_t aperture_info[4];
  uint8_t host_board_base[4];
  uint8_t host_arm_base[4];
  uint8_t host_total[4];
  uint8_t host_free[4];
  uint8_t host_largest_free[4];
  uint8_t allocations[4];
  uint8_t allocator_invalid_slots[4];
  uint8_t reserved[4];
} ZZ9KDiagMemoryPayload;

typedef struct ZZ9KApertureLayoutPayload {
  uint8_t profile[4];
  uint8_t aperture_size[4];
  uint8_t framebuffer_base[4];
  uint8_t framebuffer_size[4];
  uint8_t pip_base[4];
  uint8_t pip_size[4];
  uint8_t template_base[4];
  uint8_t template_size[4];
  uint8_t host_base[4];
  uint8_t host_size[4];
  uint8_t audio_base[4];
  uint8_t audio_size[4];
} ZZ9KApertureLayoutPayload;

typedef struct ZZ9KDiagTimingPayload {
  uint8_t version[4];
  uint8_t timer_hz[4];
  uint8_t requests_timed[4];
  uint8_t total_us[4];
  uint8_t surface_requests[4];
  uint8_t surface_us[4];
  uint8_t audio_requests[4];
  uint8_t audio_us[4];
  uint8_t last_opcode[4];
  uint8_t last_us[4];
  uint8_t max_opcode[4];
  uint8_t max_us[4];
} ZZ9KDiagTimingPayload;

/* DIAG_SCHED (0x0902): dual-core scheduler observability. core1_online is 1 when
 * the core-1 worker is up (else single-core fallback); tasks_on_core{1,0} count
 * crypto tasks executed on each core (actual execution core, not dispatch). */
typedef struct ZZ9KDiagSchedPayload {
  uint8_t version[4];
  uint8_t core1_online[4];
  uint8_t tasks_on_core1[4];
  uint8_t tasks_on_core0[4];
  uint8_t decode_requests[4];  /* version 2+: decompress decode count */
  uint8_t decode_us[4];        /* version 2+: cumulative decode microseconds */
} ZZ9KDiagSchedPayload;

/* The version-1 base payload (core1_online + tasks_on_core{1,0}). Firmware that
 * predates the decode-timing counters sends exactly this; version 2+ appends the
 * decode_* fields. Decoders require the base and read the extension when present. */
#define ZZ9K_DIAG_SCHED_PAYLOAD_V1_BYTES 16U

typedef char ZZ9KDiagSchedPayload_must_be_24_bytes[
  (sizeof(ZZ9KDiagSchedPayload) == 24U) ? 1 : -1];

typedef struct ZZ9KQueryServicePayload {
  uint8_t service_id[4];
  uint8_t reserved[44];
} ZZ9KQueryServicePayload;

typedef struct ZZ9KServiceInfoPayload {
  uint8_t service_id[4];
  uint8_t version[4];
  uint8_t capability_bits[4];
  uint8_t flags[4];
  uint8_t opcode_base[4];
  uint8_t opcode_count[4];
  uint8_t max_inline_payload[4];
  uint8_t name[20];
} ZZ9KServiceInfoPayload;

/* Console encoder request (ZZ9K_OP_CONSOLE_ENCODE).
 *
 * The card encodes the tile rows from ty0 up to, but not including, ty1 of
 * surface_handle as an RFB stream into the shared buffer out_handle, which
 * holds out_capacity bytes. width, height, bytes_per_row, depth, tile_w,
 * tile_h and format describe the client's encoder and have to agree with the
 * surface; an RGB565 format on a BGRA8888 surface is converted while encoding.
 * The card begins a new session, and sends the first band as a keyframe, when
 * the output handle, the geometry or enc_flags change, or when flags has
 * ZZ9K_CONSOLE_ENCODE_RESET. Multi-byte fields are big-endian. */
#define ZZ9K_CONSOLE_ENCODE_RESET          0x0001U /* request flags */
#define ZZ9K_CONSOLE_ENCODE_RESULT_KEYFRAME 0x0001U /* reply flags */
#define ZZ9K_CONSOLE_CODEC_NONE            0U

typedef struct ZZ9KConsoleEncodePayload {
  uint8_t surface_handle[4]; /* offset 0 */
  uint8_t out_handle[4];     /* 4 */
  uint8_t out_capacity[4];   /* 8 */
  uint8_t enc_flags[4];      /* 12 */
  uint8_t width[2];          /* 16 */
  uint8_t height[2];         /* 18 */
  uint8_t bytes_per_row[2];  /* 20 */
  uint8_t ty0[2];            /* 22 */
  uint8_t ty1[2];            /* 24 */
  uint8_t flags[2];          /* 26 */
  uint8_t codec[2];          /* 28 */
  uint8_t depth;             /* 30 */
  uint8_t tile_w;            /* 31 */
  uint8_t tile_h;            /* 32 */
  uint8_t format;            /* 33 */
  uint8_t reserved[14];
} ZZ9KConsoleEncodePayload;

/* Console encoder reply: bytes written to the output buffer, the codec used,
 * and the reply flags. */
typedef struct ZZ9KConsoleEncodeResultPayload {
  uint8_t out_len[4];        /* offset 0 */
  uint8_t codec[2];          /* 4 */
  uint8_t flags[2];          /* 6 */
  uint8_t reserved[40];
} ZZ9KConsoleEncodeResultPayload;

typedef struct ZZ9KSurfaceInfoPayload {
  uint8_t handle[4];
  uint8_t arm_addr[4];
  uint8_t width[4];
  uint8_t height[4];
  uint8_t pitch[4];
  uint8_t format[4];
  uint8_t flags[4];
  uint8_t length[4];
  uint8_t reserved[16];
} ZZ9KSurfaceInfoPayload;

typedef struct ZZ9KAllocSurfacePayload {
  uint8_t width[4];
  uint8_t height[4];
  uint8_t format[4];
  uint8_t flags[4];
  uint8_t pitch[4];
  uint8_t reserved[28];
} ZZ9KAllocSurfacePayload;

typedef struct ZZ9KQueryPalettePayload {
  uint8_t surface[4];
  uint8_t start[4];
  uint8_t count[4];
  uint8_t dst_handle[4];
  uint8_t dst_offset[4];
  uint8_t flags[4];
  uint8_t reserved[24];
} ZZ9KQueryPalettePayload;

typedef struct ZZ9KFreeSurfacePayload {
  uint8_t handle[4];
  uint8_t reserved[44];
} ZZ9KFreeSurfacePayload;

typedef struct ZZ9KScaleImagePayload {
  uint8_t src_surface[4];
  uint8_t dst_surface[4];
  uint8_t src_x[4];
  uint8_t src_y[4];
  uint8_t src_w[4];
  uint8_t src_h[4];
  uint8_t dst_x[4];
  uint8_t dst_y[4];
  uint8_t dst_w[4];
  uint8_t dst_h[4];
  uint8_t filter[4];
  uint8_t flags[4];
} ZZ9KScaleImagePayload;

typedef struct ZZ9KScaleImageClippedPayload {
  uint8_t src_surface[4];
  uint8_t dst_surface[4];
  uint8_t src_x[2];
  uint8_t src_y[2];
  uint8_t src_w[2];
  uint8_t src_h[2];
  uint8_t dst_x[2];
  uint8_t dst_y[2];
  uint8_t dst_w[2];
  uint8_t dst_h[2];
  uint8_t clip_x[2];
  uint8_t clip_y[2];
  uint8_t clip_w[2];
  uint8_t clip_h[2];
  uint8_t filter[4];
  uint8_t flags[4];
  uint8_t reserved[8];
} ZZ9KScaleImageClippedPayload;

typedef struct ZZ9KSurfaceFillPayload {
  uint8_t surface[4];
  uint8_t x[4];
  uint8_t y[4];
  uint8_t width[4];
  uint8_t height[4];
  uint8_t color[4];
  uint8_t flags[4];
  uint8_t reserved[20];
} ZZ9KSurfaceFillPayload;

typedef struct ZZ9KSurfaceCopyPayload {
  uint8_t src_surface[4];
  uint8_t dst_surface[4];
  uint8_t src_x[4];
  uint8_t src_y[4];
  uint8_t dst_x[4];
  uint8_t dst_y[4];
  uint8_t width[4];
  uint8_t height[4];
  uint8_t flags[4];
  uint8_t reserved[12];
} ZZ9KSurfaceCopyPayload;

typedef struct ZZ9KImageDecodePayload {
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t dst_surface[4];
  uint8_t dst_x[4];
  uint8_t dst_y[4];
  uint8_t dst_width[4];
  uint8_t dst_height[4];
  uint8_t output_format[4];
  uint8_t flags[4];
  uint8_t reserved[8];
} ZZ9KImageDecodePayload;

typedef struct ZZ9KImageDecodeResultPayload {
  uint8_t width[4];
  uint8_t height[4];
  uint8_t output_format[4];
  uint8_t flags[4];
  uint8_t bytes_written[4];
  uint8_t reserved[28];
} ZZ9KImageDecodeResultPayload;

typedef struct ZZ9KImageSessionBeginPayload {
  uint8_t codec[4];
  uint8_t output_mode[4];
  uint8_t dst_surface[4];
  uint8_t dst_x[4];
  uint8_t dst_y[4];
  uint8_t dst_width[4];
  uint8_t dst_height[4];
  uint8_t output_format[4];
  uint8_t tile_handle[4];
  uint8_t tile_stride[4];
  uint8_t tile_rows[4];
  uint8_t flags[4];
} ZZ9KImageSessionBeginPayload;

typedef struct ZZ9KImageSessionFeedPayload {
  uint8_t session[4];
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t flags[4];
  uint8_t reserved[28];
} ZZ9KImageSessionFeedPayload;

typedef struct ZZ9KImageSessionResultPayload {
  uint8_t session[4];
  uint8_t state[4];
  uint8_t image_width[4];
  uint8_t image_height[4];
  uint8_t output_format[4];
  uint8_t tile_x[4];
  uint8_t tile_y[4];
  uint8_t tile_width[4];
  uint8_t tile_height[4];
  uint8_t bytes_consumed[4];
  uint8_t bytes_written[4];
  uint8_t flags[4];
} ZZ9KImageSessionResultPayload;

typedef struct ZZ9KImageSessionClosePayload {
  uint8_t session[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KImageSessionClosePayload;
typedef struct ZZ9KImageAnimationFrameRequestPayload {
  uint8_t session[4];
  uint8_t frame_token[4];
  uint8_t flags[4];
  uint8_t reserved[36];
} ZZ9KImageAnimationFrameRequestPayload;

typedef struct ZZ9KImageAnimationFrameResultPayload {
  uint8_t session[4];
  uint8_t state[4];
  uint8_t canvas_width[4];
  uint8_t canvas_height[4];
  uint8_t frame_index[4];
  uint8_t frame_duration_ms[4];
  uint8_t loop_index[4];
  uint8_t loop_count[4];
  uint8_t frame_token[4];
  uint8_t output_format[4];
  uint8_t flags[4];
  uint8_t reserved[4];
} ZZ9KImageAnimationFrameResultPayload;

typedef struct ZZ9KAudioDecodePayload {
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t dst_handle[4];
  uint8_t dst_offset[4];
  uint8_t dst_capacity[4];
  uint8_t output_hz[4];
  uint8_t output_channels[4];
  uint8_t output_format[4];
  uint8_t flags[4];
  uint8_t reserved[8];
} ZZ9KAudioDecodePayload;

typedef struct ZZ9KAudioDecodeResultPayload {
  uint8_t bytes_consumed[4];
  uint8_t bytes_written[4];
  uint8_t sample_rate[4];
  uint8_t channels[4];
  uint8_t sample_format[4];
  uint8_t frames_written[4];
  uint8_t flags[4];
  uint8_t reserved[20];
} ZZ9KAudioDecodeResultPayload;

typedef struct ZZ9KAudioStreamBeginPayload {
  uint8_t mp3_ring_handle[4];
  uint8_t mp3_ring_capacity[4];
  uint8_t pcm_ring_handle[4];
  uint8_t pcm_ring_capacity[4];
  uint8_t output_hz[4];
  uint8_t output_channels[4];
  uint8_t output_format[4];
  uint8_t low_water_bytes[4];
  uint8_t high_water_bytes[4];
  uint8_t flags[4];
  uint8_t reserved[8];
} ZZ9KAudioStreamBeginPayload;

/* Codec-aware stream begin payload (48 bytes inline).
 * Replaces MP3-only Begin with generic codec and input ring fields. */
typedef struct ZZ9KAudioStreamBeginExPayload {
  uint8_t codec[4];
  uint8_t input_ring_handle[4];
  uint8_t input_ring_capacity[4];
  uint8_t pcm_ring_handle[4];
  uint8_t pcm_ring_capacity[4];
  uint8_t output_hz[4];
  uint8_t output_channels[4];
  uint8_t output_format[4];
  uint8_t low_water_bytes[4];
  uint8_t high_water_bytes[4];
  uint8_t flags[4];
  uint8_t reserved[4];
} ZZ9KAudioStreamBeginExPayload;

typedef struct ZZ9KAudioStreamFeedPayload {
  uint8_t session[4];
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t flags[4];
  uint8_t reserved[28];
} ZZ9KAudioStreamFeedPayload;

typedef struct ZZ9KAudioStreamReadPayload {
  uint8_t session[4];
  uint8_t pcm_read[4];
  uint8_t flags[4];
  uint8_t reserved[36];
} ZZ9KAudioStreamReadPayload;

typedef struct ZZ9KAudioStreamClosePayload {
  uint8_t session[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KAudioStreamClosePayload;

typedef struct ZZ9KAudioStreamPlayPayload {
  uint8_t session[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KAudioStreamPlayPayload;

typedef struct ZZ9KAudioStreamStopPayload {
  uint8_t session[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KAudioStreamStopPayload;
/* Per-session stream attenuation: gain is 0..128, where 128 preserves
 * the scene level; flags must be zero. The reply is
 * ZZ9KAudioStreamResultPayload for the requested session. */
typedef struct ZZ9KAudioStreamGainPayload {
  uint8_t session[4];
  uint8_t gain[4];
  uint8_t flags[4];
  uint8_t reserved[36];
} ZZ9KAudioStreamGainPayload;

typedef struct ZZ9KAudioStreamResultPayload {
  uint8_t session[4];
  uint8_t state[4];
  uint8_t sample_rate[4];
  uint8_t channels[4];
  uint8_t sample_format[4];
  uint8_t mp3_read[4];
  uint8_t pcm_write[4];
  uint8_t pcm_read[4];
  uint8_t frames_decoded[4];
  uint8_t bytes_consumed[4];
  uint8_t bytes_produced[4];
  uint8_t flags[4];
} ZZ9KAudioStreamResultPayload;

/* --------------------------------------------------------------------
 * Firmware-authoritative audio control plane (opcodes 0x0509+).
 * All payload fields are big-endian, 48 bytes per the inline-payload
 * convention. Advertised as ZZ9K_CAP_AUDIO_CONTROL,
 * ZZ9K_CAP_AUDIO_METERING and ZZ9K_SERVICE_FLAG_AUDIO_CONTROL.
 * ------------------------------------------------------------------ */

#define ZZ9K_AUDIO_SCENE_COUNT        8U

/* ZZ9K_OP_AUDIO_SCENE_WRITE stages one parameter per call; the param id
 * fixes the value word's semantics. Pair values pack like the historical
 * AP_DSP_SET_VOLUMES register convention: low byte = channel 1,
 * high byte = channel 2. */
#define ZZ9K_AUDIO_SCENE_PARAM_LPF        1U  /* cutoff, Hz */
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_1  2U  /* gain 0..100, 50 = 0 dB */
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_2  3U
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_3  4U
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_4  5U
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_5  6U
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_6  7U
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_7  8U
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_8  9U
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_9  10U
#define ZZ9K_AUDIO_SCENE_PARAM_EQ_BAND_10 11U
#define ZZ9K_AUDIO_SCENE_PARAM_PREFACTOR  12U
#define ZZ9K_AUDIO_SCENE_PARAM_VOLUME     13U /* 0..100, 100 = 0 dB
                                               * (audio_adau_set_vol_pan
                                               * range; the pair params
                                               * BASELINE/trim use the
                                               * 0..255 mixer scale) */
#define ZZ9K_AUDIO_SCENE_PARAM_PAN        14U
#define ZZ9K_AUDIO_SCENE_PARAM_BASELINE   15U /* operator Paula/AX pair;
                                               * scene index is ignored */
#define ZZ9K_AUDIO_SCENE_PARAM_NAME       16U /* scene name chunk: bits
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
#define ZZ9K_AUDIO_SCENE_PARAM_CALIBRATION 17U /* per-card measured clean
                                                * ceilings: Paula low 16,
                                                * AX high 16; scene ignored */
#define ZZ9K_AUDIO_SCENE_PARAM_SEPARATION 18U /* stereo separation, 0..100
                                               * percent: 100 is full
                                               * stereo, 0 is mono. The
                                               * operator setting for the
                                               * whole card output (Paula
                                               * and AX); scene index is
                                               * ignored */

#define ZZ9K_AUDIO_SEPARATION_MAX 100U

#define ZZ9K_AUDIO_CEILING_MIN 1U
#define ZZ9K_AUDIO_CEILING_MAX 4095U
#define ZZ9K_AUDIO_CALIBRATION_PAULA(w) ((uint32_t)(w) & 0xffffU)
#define ZZ9K_AUDIO_CALIBRATION_AX(w) (((uint32_t)(w) >> 16) & 0xffffU)
#define ZZ9K_AUDIO_CALIBRATION_PACK(paula, ax) \
  ((uint32_t)((uint32_t)(uint16_t)(paula) | \
              ((uint32_t)(uint16_t)(ax) << 16)))

/* Staged edits accumulate firmware-side; COMMIT asks for one atomic
 * glitch-free commit (fade -> ordered verified writes -> restore) of
 * everything staged for that scene. */
#define ZZ9K_AUDIO_SCENE_WRITE_FLAG_COMMIT (1U << 0)

/* Balance words: two 0..255 volumes (127 = 0 dB each) in one word,
 * AP_DSP_SET_VOLUMES packing (low byte = Paula/ch1, high = AX/ch2).
 * ZZ9K_AUDIO_BALANCE_NEUTRAL (0x7f7f) is RESERVED as keep-baseline:
 * submitting it for a trim means "no trim from this owner" -- the
 * firmware answers with the operator baseline pair as applied,
 * unbounded, without restaging the mixer. An absolute 127/127 trim
 * request is therefore not expressible. */
#define ZZ9K_AUDIO_BALANCE_NEUTRAL    0x7f7fU
#define ZZ9K_AUDIO_BALANCE_CH1(w)     ((uint32_t)(w) & 0xffU)
#define ZZ9K_AUDIO_BALANCE_CH2(w)     (((uint32_t)(w) >> 8) & 0xffU)
#define ZZ9K_AUDIO_BALANCE_PACK(ch1, ch2) \
  ((uint32_t)((uint32_t)(uint8_t)(ch1) | \
              ((uint32_t)(uint8_t)(ch2) << 8)))

/* ZZ9K_OP_AUDIO_TRIM_SUBMIT result flag: the requested balance was
 * bounded by scene policy; balance_bound carries the bound applied. */
#define ZZ9K_AUDIO_TRIM_RESULT_BOUNDED (1U << 0)

#define ZZ9K_AUDIO_METER_DIRECTION_OUTPUT  1U
#define ZZ9K_AUDIO_METER_DIRECTION_CAPTURE 2U

/* Active source identity per direction; 0 is the legacy/unknown default
 * for owners that predate the control plane. */
#define ZZ9K_AUDIO_METER_IDENTITY_UNKNOWN    0U
#define ZZ9K_AUDIO_METER_IDENTITY_AHI        1U
#define ZZ9K_AUDIO_METER_IDENTITY_MEDIA      2U
#define ZZ9K_AUDIO_METER_IDENTITY_SDK_STREAM 3U

/* This meter read reset the per-direction peak-hold (read-and-clear). */
#define ZZ9K_AUDIO_METER_RESULT_HOLD_RESET (1U << 0)

/* ZZ9K_OP_AUDIO_SCENE_SAVE result status word. The save runs as a
 * non-blocking machine: QUEUED means it started (possibly waiting for
 * a DSP commit to settle) -- poll ZZ9K_OP_AUDIO_CONTROL_STATE_GET's
 * save_status for the final outcome. BUSY means a previous save is
 * still running and this one was not started. */
#define ZZ9K_AUDIO_SCENE_SAVE_OK       0U
#define ZZ9K_AUDIO_SCENE_SAVE_REJECTED 1U /* failed boundary validation */
#define ZZ9K_AUDIO_SCENE_SAVE_IO_ERROR 2U /* temp-then-replace failed */
#define ZZ9K_AUDIO_SCENE_SAVE_QUEUED   3U /* started; watch state save_status */
#define ZZ9K_AUDIO_SCENE_SAVE_BUSY     4U /* refused: a save is running */

/* ZZ9K_OP_AUDIO_CONTROL_STATE_GET result flags: the current trim was
 * bounded by scene policy, and the separation word is valid (firmware
 * that predates stereo separation reports zero there with the flag
 * clear). */
#define ZZ9K_AUDIO_CONTROL_FLAG_TRIM_BOUNDED (1U << 0)
#define ZZ9K_AUDIO_CONTROL_FLAG_SEPARATION   (1U << 1)

typedef struct ZZ9KAudioSceneSelectPayload {
  uint8_t scene[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KAudioSceneSelectPayload;

/* Stage one parameter of one scene; firmware accumulates. COMMIT asks
 * for one atomic glitch-free commit of the staged group. */
typedef struct ZZ9KAudioSceneWritePayload {
  uint8_t scene[4];
  uint8_t param[4];
  uint8_t value[4];
  uint8_t flags[4];
  uint8_t reserved[32];
} ZZ9KAudioSceneWritePayload;

/* Owner source trim on top of the operator baseline. balance is the
 * requested absolute composed pair (a plain balance word per the
 * packing above); the reserved ZZ9K_AUDIO_BALANCE_NEUTRAL word is the
 * keep-baseline release -- "no trim from this owner", answered with
 * the baseline pair applied and no mixer restage. */
typedef struct ZZ9KAudioTrimSubmitPayload {
  uint8_t balance[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KAudioTrimSubmitPayload;

typedef struct ZZ9KAudioTrimResultPayload {
  uint8_t balance_applied[4];
  uint8_t balance_bound[4];
  uint8_t flags[4];
  uint8_t reserved[36];
} ZZ9KAudioTrimResultPayload;

typedef struct ZZ9KAudioMeterReadPayload {
  uint8_t direction[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KAudioMeterReadPayload;

/* One framed, non-tearing snapshot of one direction. All frames of a
 * snapshot carry the same generation; differing generations across
 * frames mean the read tore and must be retried. Peaks are unsigned
 * 16.16 (0x00010000 = digital full scale); counters saturate, never
 * wrap. frame is the 0-based index of the frame within the snapshot
 * (single-frame reads carry frame 0); frame_count is 1 while the
 * whole state fits here; future extensions raise it and append
 * frames. */
typedef struct ZZ9KAudioMeterResultPayload {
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
} ZZ9KAudioMeterResultPayload;

typedef struct ZZ9KAudioSceneSavePayload {
  uint8_t scene[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KAudioSceneSavePayload;

typedef struct ZZ9KAudioSceneSaveResultPayload {
  uint8_t status[4];
  uint8_t scene[4];
  uint8_t flags[4];
  uint8_t reserved[36];
} ZZ9KAudioSceneSaveResultPayload;

typedef struct ZZ9KAudioControlStateGetPayload {
  uint8_t flags[4];
  uint8_t reserved[44];
} ZZ9KAudioControlStateGetPayload;

/* active_scene is the current index; baseline and trim are packed
 * balance words. ceiling is the enforced boundary in AX-equivalent
 * mixer units. ceiling_paula and ceiling_ax are the persisted per-card
 * clean ceilings; firmware derives Paula weight as ceiling_ax /
 * ceiling_paula and the boundary as ceiling_paula * weight + ceiling_ax,
 * which is 2 * ceiling_ax. separation is the
 * stereo separation percent (0..100), valid when
 * ZZ9K_AUDIO_CONTROL_FLAG_SEPARATION is set. save_status stays the
 * append-only tail word and reports the save machine outcome. */
typedef struct ZZ9KAudioControlStateResultPayload {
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
} ZZ9KAudioControlStateResultPayload;

/* --------------------------------------------------------------------
 * Audio fabric direct-ring producer plane (opcodes 0x0512+), advertised
 * as ZZ9K_CAP_AUDIO_FABRIC. Mailbox payload fields are big-endian, 48
 * bytes per the inline-payload convention. The control lines below
 * are NOT mailbox payloads: they live in board-visible shared memory
 * beside the granted PCM ring and are accessed through the seqlock
 * helpers in zz9k/audio.h.
 * ------------------------------------------------------------------ */

/* Control-block geometry (KTD1): two ownership-separated 64-byte
 * lines, each occupying one cache line at
 * ZZ9K_AUDIO_RING_CONTROL_ALIGN. The producer line is written only by
 * the producer, the firmware line only by firmware. Every field is a
 * big-endian 32-bit word; the 64-bit cursors are hi/lo word pairs
 * covered by the line's seqlock. The producer line sits at control
 * offset +0, the firmware line at +64. */
#define ZZ9K_AUDIO_RING_CONTROL_LINE_SIZE 64U
#define ZZ9K_AUDIO_RING_CONTROL_SIZE      128U
#define ZZ9K_AUDIO_RING_CONTROL_ALIGN     64U

/* Fixed period geometry of the bypass compositor: one 20-ms period of
 * 48 kHz stereo S16LE is 3840 bytes. Firmware consumes complete
 * periods only (R7), and a granted ring capacity is a whole number
 * of periods. */
#define ZZ9K_AUDIO_RING_PERIOD_BYTES 3840U
#define ZZ9K_AUDIO_RING_PERIOD_US    20000U

/* Sample contract of a granted ring. The bypass path consumes 48 kHz
 * stereo S16LE only; the enumerated word leaves room for future
 * conversion-bearing contracts without moving any field. */
#define ZZ9K_AUDIO_RING_CONTRACT_NONE             0U
#define ZZ9K_AUDIO_RING_CONTRACT_48K_STEREO_S16LE 1U
#define ZZ9K_AUDIO_RING_CONTRACT_SOURCE_RATE_STEREO_S16LE 2U
#define ZZ9K_AUDIO_RING_CONTRACT_CODEC_STREAM 8U


/* Highest leaseable direct-ring slot index. Slot 0 is the firmware
 * pump and is never granted; the acquire result's slot_count reports
 * the actual leaseable count for the active bus mode (two on Zorro
 * III, one on Zorro II). */
#define ZZ9K_AUDIO_RING_SLOT_MAX 2U

/* Producer-line flags. PAUSED suppresses cursor progress but never
 * suspends the heartbeat (R12). Firmware rejects lines carrying
 * unknown flag bits. */
#define ZZ9K_AUDIO_RING_PRODUCER_FLAG_PAUSED (1U << 0)
#define ZZ9K_AUDIO_RING_PRODUCER_FLAG_KNOWN \
  ZZ9K_AUDIO_RING_PRODUCER_FLAG_PAUSED

/* Acquire-request flags. SOURCE_RATE makes the carved
 * source_rate_hz word meaningful: the lease delivers stereo S16LE at
 * that rate and firmware converts to the 48-kHz output domain with
 * the qualified per-slot kernel. Accepted rates:
 * 8000/12000/16000/22050/24000/32000/44100/48000 Hz. Firmware without
 * ZZ9K_SERVICE_FLAG_AUDIO_FABRIC_RATE rejects any nonzero flags word
 * with BAD_REQUEST -- that refusal is the client's fallback signal. */
#define ZZ9K_AUDIO_RING_ACQUIRE_FLAG_SOURCE_RATE (1U << 0)
/* IDLE_PAUSED (bit 2, with or without SOURCE_RATE): the firmware's
 * 2,000 ms heartbeat timeout does not run while the producer line
 * carries PAUSED. For a client that cannot publish while the host
 * operating system is active, such as a WHDLoad audio plugin. The lease
 * still ends on release, a cursor fault, an Amiga reset, and the timeout
 * after an unpaused stretch. Not advertised in a service flag: firmware
 * without it answers BAD_REQUEST, the client's fallback signal. Bit 1
 * is reserved for a firmware-side source byte order flag the SDK does
 * not define. */
#define ZZ9K_AUDIO_RING_ACQUIRE_FLAG_IDLE_PAUSED (1U << 2)
/* A file stream decoded and mixed on the card. Valid alone or with
 * IDLE_PAUSED: no SOURCE_RATE and source_rate_hz must be zero.
 * The grant reports CODEC_STREAM and source_rate zero. Older firmware
 * answers BAD_REQUEST. See docs/audio-fabric.md for the wire protocol. */
#define ZZ9K_AUDIO_RING_ACQUIRE_FLAG_CODEC (1U << 3)
#define ZZ9K_AUDIO_RING_ACQUIRE_FLAG_KNOWN \
  (ZZ9K_AUDIO_RING_ACQUIRE_FLAG_SOURCE_RATE | \
   ZZ9K_AUDIO_RING_ACQUIRE_FLAG_IDLE_PAUSED | \
   ZZ9K_AUDIO_RING_ACQUIRE_FLAG_CODEC)

/* Firmware-line status. REVOKED_HEARTBEAT and FAULT_CURSOR both
 * invalidate the generation: consumption stops and the slot may be
 * re-acquired without a card reset (R13, KTD4). */
#define ZZ9K_AUDIO_RING_STATUS_OK                0U
#define ZZ9K_AUDIO_RING_STATUS_REVOKED_HEARTBEAT 1U
#define ZZ9K_AUDIO_RING_STATUS_FAULT_CURSOR      2U

/* stream_codec: NONE stops, PCM is raw S16LE stereo at stream_param
 * Hz (zero means 44100), and the others take file bytes from byte zero. */
#define ZZ9K_AUDIO_RING_CODEC_PCM    0U
#define ZZ9K_AUDIO_RING_CODEC_MP3    1U
#define ZZ9K_AUDIO_RING_CODEC_FLAC   2U
#define ZZ9K_AUDIO_RING_CODEC_VORBIS 3U
#define ZZ9K_AUDIO_RING_CODEC_NONE   0xffffffffU

/* APPEND ends the current stream at stream_start without dropping its
 * queued output. END says no more bytes follow this write_cursor. */
#define ZZ9K_AUDIO_RING_STREAM_FLAG_APPEND (1U << 0)
#define ZZ9K_AUDIO_RING_STREAM_FLAG_END    (1U << 1)
#define ZZ9K_AUDIO_RING_STREAM_FLAG_KNOWN \
  (ZZ9K_AUDIO_RING_STREAM_FLAG_APPEND | ZZ9K_AUDIO_RING_STREAM_FLAG_END)

#define ZZ9K_AUDIO_RING_DECODE_IDLE    0U
#define ZZ9K_AUDIO_RING_DECODE_RUNNING 1U
#define ZZ9K_AUDIO_RING_DECODE_DRAINED 2U
#define ZZ9K_AUDIO_RING_DECODE_ERROR   3U

#define ZZ9K_AUDIO_RING_DECODE_ERR_NONE        0U
#define ZZ9K_AUDIO_RING_DECODE_ERR_BAD_CODEC   1U
#define ZZ9K_AUDIO_RING_DECODE_ERR_BAD_MARKER  2U
#define ZZ9K_AUDIO_RING_DECODE_ERR_UNSUPPORTED 3U
#define ZZ9K_AUDIO_RING_DECODE_ERR_CORRUPT     4U
#define ZZ9K_AUDIO_RING_DECODE_ERR_NO_MEMORY   5U
#define ZZ9K_AUDIO_RING_DECODE_ERR_EMPTY       6U

/* Heartbeat age reported by FABRIC_STATE_GET when firmware has no
 * measurement for the slot (free, or not yet wired by the
 * direct-ring lifecycle). */
#define ZZ9K_AUDIO_RING_HEARTBEAT_UNKNOWN 0xffffffffU

/* Per-slot status reported by ZZ9K_OP_AUDIO_FABRIC_STATE_GET. */
#define ZZ9K_AUDIO_FABRIC_SLOT_FREE    0U
#define ZZ9K_AUDIO_FABRIC_SLOT_LEASED  1U
#define ZZ9K_AUDIO_FABRIC_SLOT_ACTIVE  2U
#define ZZ9K_AUDIO_FABRIC_SLOT_REVOKED 3U

/* Producer-owned control line. sequence is the even/odd seqlock
 * (even = a stable snapshot, odd = an update in flight). generation
 * must match the active lease or firmware ignores the line (R4).
 * write_cursor is the monotonic 64-bit count of PCM bytes made
 * visible to firmware, published only after the matching PCM bytes
 * are committed (R6). heartbeat is a producer-refreshed liveness
 * token: any change refreshes it, and firmware measures its age
 * against its own clock (R11). flags carries
 * ZZ9K_AUDIO_RING_PRODUCER_FLAG_*.
 *
 * A changed nonzero stream_seq marks stream_start (the write cursor before
 * the first byte of the new stream). Firmware drops queued periods and
 * discards bytes below that cursor, unless a codec lease uses APPEND. The
 * start must lie between the credit cursor the lease publishes and the
 * write cursor, whatever PCM is staged but not yet credited.
 * Leave the marker words zero for the original PCM lease behavior.
 * stream_param is zero except for raw PCM. stream_gain is 0..32767
 * (mute to unity) for MP3, FLAC, and Vorbis. */
typedef struct ZZ9KAudioRingProducerLine {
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
} ZZ9KAudioRingProducerLine;

/* Firmware-owned control line. sequence is the even/odd seqlock.
 * generation mirrors the lease the credits belong to: a differing
 * generation means the lease was revoked and the credits are void.
 * consumed_cursor is the monotonic 64-bit count of PCM bytes
 * firmware has consumed -- ring credit the producer may overwrite
 * (R7). status is a ZZ9K_AUDIO_RING_STATUS_* value.
 *
 * In a codec lease consumed_cursor is the credit for input taken from the
 * ring, independent of PCM retirement. stream_seq identifies the active
 * stream (or last accepted plain-PCM flush). decoders report DRAINED or
 * ERROR once their queued output finishes playing. decoded_rate and
 * decoded_channels describe the input's native PCM format once known. */
typedef struct ZZ9KAudioRingFirmwareLine {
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
} ZZ9KAudioRingFirmwareLine;

/* Producer intent for one direct-ring slot
 * (ZZ9K_OP_AUDIO_RING_ACQUIRE). identity reuses the meter vocabulary
 * (ZZ9K_AUDIO_METER_IDENTITY_*); gain is the single 0..255 mixer
 * scale (128 = unity). flags zero requests the 48-kHz stereo S16LE
 * bypass contract and requires source_rate_hz zero. The
 * ZZ9K_AUDIO_RING_ACQUIRE_FLAG_SOURCE_RATE flag instead requests
 * stereo S16LE at a qualified nonzero source rate for firmware-side
 * conversion. Unknown flag bits, an unsupported rate, or a nonzero
 * bypass rate is rejected with ZZ9K_STATUS_BAD_REQUEST. */
typedef struct ZZ9KAudioRingAcquirePayload {
  uint8_t slot[4];
  uint8_t identity[4];
  uint8_t gain[4];
  uint8_t flags[4];
  /* Carved from reserved (AHI migration): active only when flags
   * carries ZZ9K_AUDIO_RING_ACQUIRE_FLAG_SOURCE_RATE; zero
   * otherwise so bypass acquisitions stay byte-identical to the
   * original 48-kHz-only ABI. */
  uint8_t source_rate_hz[4];
  uint8_t reserved[28];
} ZZ9KAudioRingAcquirePayload;

/* The generation-bound grant (R1, R3): every address and capacity
 * the producer may use is derived from this result -- clients never
 * hard-code board offsets or ring sizes. ring_offset and
 * control_offset are board-visible offsets of the PCM ring and the
 * 128-byte control block, both inside the active board aperture and
 * non-overlapping with every other granted range (R2). ring_capacity
 * is a whole number of periods. period_bytes/period_us pin the
 * 3840-byte 20-ms geometry; sample_contract is a
 * ZZ9K_AUDIO_RING_CONTRACT_* value. gain_applied is the
 * scene-composed scale the lease actually runs at: a reduced request
 * is REPORTED -- with ZZ9K_AUDIO_RING_RESULT_GAIN_BOUNDED in flags --
 * never silently clamped (the trim-bound pattern). slot_count is the
 * actual leaseable slot count for the active bus mode (R10), and
 * flags names the bus so Zorro II compact grants are visible as
 * such. generation is the revocation token: release and every
 * control-line publication carry it, and firmware rejects state
 * whose generation differs (R4). */
typedef struct ZZ9KAudioRingAcquireResultPayload {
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
  /* 48000 for bypass, the requested rate for SOURCE_RATE, and zero
   * for CODEC. period_bytes/period_us describe the mixer geometry. */
  uint8_t source_rate[4];
} ZZ9KAudioRingAcquireResultPayload;

/* Surrender a direct-ring slot (ZZ9K_OP_AUDIO_RING_RELEASE). slot +
 * generation identify the grant exactly as acquired; releasing a
 * stale generation is idempotent (the slot may already have been
 * revoked). flags is REQUIRED ZERO. No result payload is reserved:
 * the completion status is the whole contract. */
typedef struct ZZ9KAudioRingReleasePayload {
  uint8_t slot[4];
  uint8_t generation[4];
  uint8_t flags[4];
  uint8_t reserved[36];
} ZZ9KAudioRingReleasePayload;

/* Request one slot's fabric state; slot selects the compositor slot
 * to report (0 = the pump). */
typedef struct ZZ9KAudioFabricStateGetPayload {
  uint8_t slot[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KAudioFabricStateGetPayload;

/* One framed, non-tearing snapshot of one slot (R16): all words of a
 * read carry the same generation; a differing generation across reads
 * means the snapshot tore and must be retried. state is a
 * ZZ9K_AUDIO_FABRIC_SLOT_* value (REVOKED = the generation was
 * invalidated by heartbeat expiry or a cursor fault). heartbeat_ms is
 * the firmware-measured age of the producer's heartbeat token
 * (ZZ9K_AUDIO_RING_HEARTBEAT_UNKNOWN while free or unmeasured).
 * cursor_write/cursor_read are the full 64-bit monotonic
 * produced/consumed byte cursors of the slot's ring.
 * starvation_count saturates, never wraps. peak is the slot's source
 * peak-hold, unsigned 16.16 (0x00010000 = digital full scale),
 * consumed by a ZZ9K_AUDIO_FABRIC_STATE_HOLD_RESET read per the
 * scene-meter convention (the next compositor source read opens a
 * fresh window); clip counts at-rail source regions and is monotonic
 * within the lease. */
typedef struct ZZ9KAudioFabricStateResultPayload {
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
} ZZ9KAudioFabricStateResultPayload;

/* Acquire-result flags: the scene composition reduced the requested
 * gain (see gain_applied), and the grant lives on the Zorro II
 * single-slot compact geometry. */
#define ZZ9K_AUDIO_RING_RESULT_GAIN_BOUNDED (1U << 0)
#define ZZ9K_AUDIO_RING_RESULT_BUS_ZORRO2   (1U << 1)

/* FABRIC_STATE_GET request flag: consume the slot's peak-hold
 * window on this read (mirrors ZZ9K_AUDIO_METER_RESULT_HOLD_RESET);
 * the result's flags word echoes it when the read consumed it. */
#define ZZ9K_AUDIO_FABRIC_STATE_HOLD_RESET (1U << 0)

/* ZZ9K_OP_AUDIO_OUTPUT_CLOCK. flags must be zero. */
typedef struct ZZ9KAudioOutputClockPayload {
  uint8_t flags[4];
  uint8_t reserved[44];
} ZZ9KAudioOutputClockPayload;

/* retired is DMA frames since the last fabric reset. lead is the
 * current TX fill ahead of that DMA position, in the same frames.
 * output_rate is 48000. Played frames are retired - origin, and the
 * lead is subtracted only when the caller passes the write cursor
 * as retired plus lead. */
typedef struct ZZ9KAudioOutputClockResultPayload {
  uint8_t retired_hi[4];
  uint8_t retired_lo[4];
  uint8_t lead_hi[4];
  uint8_t lead_lo[4];
  uint8_t output_rate[4];
  uint8_t flags[4];
  uint8_t reserved[24];
} ZZ9KAudioOutputClockResultPayload;

/* Media sessions. The MP2/ring fields are reserved in U2 so later firmware
 * can enable them without changing BEGIN; requesting MP2 from U2 firmware
 * returns UNSUPPORTED and its service flags remain clear. */
typedef struct ZZ9KMediaSessionBeginPayload {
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
} ZZ9KMediaSessionBeginPayload;

typedef struct ZZ9KMediaSessionWritePayload {
  uint8_t session[4];
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t flags[4];
  uint8_t reserved[28];
} ZZ9KMediaSessionWritePayload;

/* DECODE/PRESENT/DISCARD/CLOSE and the future AUDIO_READ/ACK and bind
 * operations share this fixed command shape. value is an operation-specific
 * unsigned 64-bit cursor; it is zero for the U2 video-only operations. */
typedef struct ZZ9KMediaSessionCommandPayload {
  uint8_t session[4];
  uint8_t value_hi[4];
  uint8_t value_lo[4];
  uint8_t flags[4];
  uint8_t reserved[32];
} ZZ9KMediaSessionCommandPayload;

typedef struct ZZ9KMediaSessionStatusPayload {
  uint8_t session[4];
  uint8_t page[4];
  uint8_t flags[4];
  uint8_t reserved[36];
} ZZ9KMediaSessionStatusPayload;

typedef struct ZZ9KMediaSessionOutputPayload {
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
} ZZ9KMediaSessionOutputPayload;

/* ZZ9K_OP_MEDIA_SESSION_SUBPICTURE. command selects what the ten argument
 * words mean (ZZ9KMediaSubpictureCommand); the layout of each command is
 * documented at ZZ9KMediaSubpictureConfigDesc and the descriptors after it.
 * Unused words are zero. A 64-bit PTS takes two words, hi then lo. */
typedef struct ZZ9KMediaSessionSubpicturePayload {
  uint8_t session[4];
  uint8_t command[4];
  uint8_t arg[10][4];
} ZZ9KMediaSessionSubpicturePayload;

typedef struct ZZ9KMediaSessionMainResultPayload {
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
} ZZ9KMediaSessionMainResultPayload;

typedef struct ZZ9KMediaSessionAudioResultPayload {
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
} ZZ9KMediaSessionAudioResultPayload;

/* STATUS is paged so future counters do not grow the 48-byte mailbox entry.
 * The timing page exposes, in order: first valid PTS origin, current video
 * PTS, current audio PTS, and the most recently observed raw 33-bit PTS. */
typedef struct ZZ9KMediaSessionStatusResultPayload {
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
} ZZ9KMediaSessionStatusResultPayload;

typedef struct ZZ9KCryptoHashPayload {
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t dst_handle[4];
  uint8_t dst_offset[4];
  uint8_t key_handle[4];
  uint8_t key_offset[4];
  uint8_t key_length[4];
  uint8_t algorithm[4];
  uint8_t flags[4];
  uint8_t reserved[8];
} ZZ9KCryptoHashPayload;

typedef struct ZZ9KCryptoStreamPayload {
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t dst_handle[4];
  uint8_t dst_offset[4];
  uint8_t key_handle[4];
  uint8_t key_offset[4];
  uint8_t nonce_handle[4];
  uint8_t nonce_offset[4];
  uint8_t counter[4];
  uint8_t algorithm[4];
  uint8_t flags[4];
} ZZ9KCryptoStreamPayload;

typedef struct ZZ9KCryptoAeadPayload {
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t dst_handle[4];
  uint8_t dst_offset[4];
  uint8_t aad_handle[4];
  uint8_t aad_offset[4];
  uint8_t aad_length[4];
  uint8_t key_handle[4];
  uint8_t key_offset[4];
  uint8_t nonce_handle[4];
  uint8_t flags[4];
} ZZ9KCryptoAeadPayload;

typedef struct ZZ9KCryptoResultPayload {
  uint8_t bytes_written[4];
  uint8_t algorithm[4];
  uint8_t flags[4];
  uint8_t reserved[36];
} ZZ9KCryptoResultPayload;

struct ZZ9KCryptoKxPayload {
  uint8_t scalar_handle[4];
  uint8_t scalar_offset[4];
  uint8_t point_handle[4];
  uint8_t point_offset[4];
  uint8_t dst_handle[4];
  uint8_t dst_offset[4];
  uint8_t algorithm[4];
  uint8_t flags[4];
  uint8_t reserved[16];
};

/* ZZ9K_OP_CRYPTO_MODPOW: dst = base^exp mod modulus. Twelve big-endian u32
 * fields fill the 48-byte inline payload exactly. */
typedef struct ZZ9KCryptoModPowPayload {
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
} ZZ9KCryptoModPowPayload;

typedef struct ZZ9KCryptoVerifyPayload {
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
} ZZ9KCryptoVerifyPayload;

typedef struct ZZ9KDecompressPayload {
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t dst_handle[4];
  uint8_t dst_offset[4];
  uint8_t dst_capacity[4];
  uint8_t algorithm[4];
  uint8_t flags[4];
  uint8_t reserved[16];
} ZZ9KDecompressPayload;

typedef struct ZZ9KDecompressTestPayload {
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t output_limit[4];
  uint8_t algorithm[4];
  uint8_t flags[4];
  uint8_t reserved[24];
} ZZ9KDecompressTestPayload;

typedef struct ZZ9KDecompressStreamBeginPayload {
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t output_limit[4];
  uint8_t algorithm[4];
  uint8_t flags[4];
  uint8_t reserved[24];
} ZZ9KDecompressStreamBeginPayload;

typedef struct ZZ9KDecompressStreamReadPayload {
  uint8_t session[4];
  uint8_t dst_handle[4];
  uint8_t dst_offset[4];
  uint8_t dst_capacity[4];
  uint8_t flags[4];
  uint8_t reserved[28];
} ZZ9KDecompressStreamReadPayload;

typedef struct ZZ9KDecompressStreamFeedPayload {
  uint8_t session[4];
  uint8_t src_handle[4];
  uint8_t src_offset[4];
  uint8_t src_length[4];
  uint8_t flags[4];
  uint8_t reserved[28];
} ZZ9KDecompressStreamFeedPayload;

typedef struct ZZ9KDecompressStreamClosePayload {
  uint8_t session[4];
  uint8_t flags[4];
  uint8_t reserved[40];
} ZZ9KDecompressStreamClosePayload;

typedef struct ZZ9KDecompressResultPayload {
  uint8_t bytes_consumed[4];
  uint8_t bytes_written[4];
  uint8_t checksum[4];
  uint8_t algorithm[4];
  uint8_t flags[4];
  uint8_t reserved[28];
} ZZ9KDecompressResultPayload;

typedef struct ZZ9KDecompressStreamResultPayload {
  uint8_t session[4];
  uint8_t bytes_consumed[4];
  uint8_t bytes_written[4];
  uint8_t checksum[4];
  uint8_t algorithm[4];
  uint8_t flags[4];
  uint8_t reserved[24];
} ZZ9KDecompressStreamResultPayload;

/* Batched LZH decode: the 48-byte inline payload only references the
   self-describing arena (one shared buffer); everything else -- the
   member table, compressed blob, optional output region, and per-member
   results -- lives inside the arena itself (see the ZZ9K_BATCH_* layout
   constants). */
typedef struct ZZ9KDecompressBatchPayload {
  uint8_t arena_handle[4];
  uint8_t arena_offset[4];
  uint8_t arena_length[4];
  uint8_t reserved[36];
} ZZ9KDecompressBatchPayload;

typedef struct ZZ9KDecompressBatchResultPayload {
  uint8_t members_total[4];
  uint8_t members_ok[4];
  uint8_t members_failed[4];
  uint8_t flags[4];
  uint8_t reserved[32];
} ZZ9KDecompressBatchResultPayload;

typedef char ZZ9KAllocSharedPayload_must_be_48_bytes[
  (sizeof(ZZ9KAllocSharedPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KSharedBufferInfoPayload_must_be_48_bytes[
  (sizeof(ZZ9KSharedBufferInfoPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KFreeSharedPayload_must_be_48_bytes[
  (sizeof(ZZ9KFreeSharedPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMemFillPayload_must_be_48_bytes[
  (sizeof(ZZ9KMemFillPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMemCopyPayload_must_be_48_bytes[
  (sizeof(ZZ9KMemCopyPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDiagPayload_must_be_48_bytes[
  (sizeof(ZZ9KDiagPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDiagMemoryPayload_must_be_48_bytes[
  (sizeof(ZZ9KDiagMemoryPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KApertureLayoutPayload_must_be_48_bytes[
  (sizeof(ZZ9KApertureLayoutPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDiagTimingPayload_must_be_48_bytes[
  (sizeof(ZZ9KDiagTimingPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KQueryServicePayload_must_be_48_bytes[
  (sizeof(ZZ9KQueryServicePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KServiceInfoPayload_must_be_48_bytes[
  (sizeof(ZZ9KServiceInfoPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KSurfaceInfoPayload_must_be_48_bytes[
  (sizeof(ZZ9KSurfaceInfoPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KAllocSurfacePayload_must_be_48_bytes[
  (sizeof(ZZ9KAllocSurfacePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KConsoleEncodePayload_must_be_48_bytes[
  (sizeof(ZZ9KConsoleEncodePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KConsoleEncodeResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KConsoleEncodeResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KQueryPalettePayload_must_be_48_bytes[
  (sizeof(ZZ9KQueryPalettePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KFreeSurfacePayload_must_be_48_bytes[
  (sizeof(ZZ9KFreeSurfacePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KScaleImagePayload_must_be_48_bytes[
  (sizeof(ZZ9KScaleImagePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KScaleImageClippedPayload_must_be_48_bytes[
  (sizeof(ZZ9KScaleImageClippedPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KSurfaceFillPayload_must_be_48_bytes[
  (sizeof(ZZ9KSurfaceFillPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KSurfaceCopyPayload_must_be_48_bytes[
  (sizeof(ZZ9KSurfaceCopyPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KImageDecodePayload_must_be_48_bytes[
  (sizeof(ZZ9KImageDecodePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KImageDecodeResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KImageDecodeResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KImageSessionBeginPayload_must_be_48_bytes[
  (sizeof(ZZ9KImageSessionBeginPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KImageSessionFeedPayload_must_be_48_bytes[
  (sizeof(ZZ9KImageSessionFeedPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KImageSessionResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KImageSessionResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KImageSessionClosePayload_must_be_48_bytes[
  (sizeof(ZZ9KImageSessionClosePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KImageAnimationFrameRequestPayload_must_be_48_bytes[
  (sizeof(ZZ9KImageAnimationFrameRequestPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KImageAnimationFrameResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KImageAnimationFrameResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KAudioDecodePayload_must_be_48_bytes[
  (sizeof(ZZ9KAudioDecodePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KAudioDecodeResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KAudioDecodeResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMediaSessionBeginPayload_must_be_48_bytes[
  (sizeof(ZZ9KMediaSessionBeginPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMediaSessionWritePayload_must_be_48_bytes[
  (sizeof(ZZ9KMediaSessionWritePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMediaSessionCommandPayload_must_be_48_bytes[
  (sizeof(ZZ9KMediaSessionCommandPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMediaSessionStatusPayload_must_be_48_bytes[
  (sizeof(ZZ9KMediaSessionStatusPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMediaSessionMainResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KMediaSessionMainResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMediaSessionAudioResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KMediaSessionAudioResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMediaSessionStatusResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KMediaSessionStatusResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMediaSessionOutputPayload_must_be_48_bytes[
  (sizeof(ZZ9KMediaSessionOutputPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KMediaSessionSubpicturePayload_must_be_48_bytes[
  (sizeof(ZZ9KMediaSessionSubpicturePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KCryptoHashPayload_must_be_48_bytes[
  (sizeof(ZZ9KCryptoHashPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KCryptoStreamPayload_must_be_48_bytes[
  (sizeof(ZZ9KCryptoStreamPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KCryptoAeadPayload_must_be_48_bytes[
  (sizeof(ZZ9KCryptoAeadPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KCryptoResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KCryptoResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KCryptoVerifyPayload_must_be_48_bytes[
  (sizeof(ZZ9KCryptoVerifyPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDecompressPayload_must_be_48_bytes[
  (sizeof(ZZ9KDecompressPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDecompressTestPayload_must_be_48_bytes[
  (sizeof(ZZ9KDecompressTestPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDecompressResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KDecompressResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDecompressStreamBeginPayload_must_be_48_bytes[
  (sizeof(ZZ9KDecompressStreamBeginPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDecompressStreamReadPayload_must_be_48_bytes[
  (sizeof(ZZ9KDecompressStreamReadPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDecompressStreamFeedPayload_must_be_48_bytes[
  (sizeof(ZZ9KDecompressStreamFeedPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDecompressStreamClosePayload_must_be_48_bytes[
  (sizeof(ZZ9KDecompressStreamClosePayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDecompressStreamResultPayload_must_be_48_bytes[
  (sizeof(ZZ9KDecompressStreamResultPayload) == 48U) ? 1 : -1
];
typedef char ZZ9KDecompressBatchPayload_must_be_48_bytes[
    (sizeof(ZZ9KDecompressBatchPayload) == 48U) ? 1 : -1];
typedef char ZZ9KDecompressBatchResultPayload_must_be_48_bytes[
    (sizeof(ZZ9KDecompressBatchResultPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioSceneSelectPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioSceneSelectPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioSceneWritePayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioSceneWritePayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioTrimSubmitPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioTrimSubmitPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioTrimResultPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioTrimResultPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioMeterReadPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioMeterReadPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioMeterResultPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioMeterResultPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioSceneSavePayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioSceneSavePayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioSceneSaveResultPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioSceneSaveResultPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioControlStateGetPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioControlStateGetPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioControlStateResultPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioControlStateResultPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioRingAcquirePayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioRingAcquirePayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioRingAcquireResultPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioRingAcquireResultPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioRingReleasePayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioRingReleasePayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioFabricStateGetPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioFabricStateGetPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioFabricStateResultPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioFabricStateResultPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioOutputClockPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioOutputClockPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioOutputClockResultPayload_must_be_48_bytes[
    (sizeof(ZZ9KAudioOutputClockResultPayload) == 48U) ? 1 : -1];
typedef char ZZ9KAudioRingProducerLine_is_one_cache_line[
    (sizeof(ZZ9KAudioRingProducerLine) ==
     ZZ9K_AUDIO_RING_CONTROL_LINE_SIZE) ? 1 : -1];
typedef char ZZ9KAudioRingFirmwareLine_is_one_cache_line[
    (sizeof(ZZ9KAudioRingFirmwareLine) ==
     ZZ9K_AUDIO_RING_CONTROL_LINE_SIZE) ? 1 : -1];
typedef char ZZ9KAudioRingProducerLine_field_offsets[
    (offsetof(ZZ9KAudioRingProducerLine, generation) == 4U &&
     offsetof(ZZ9KAudioRingProducerLine, write_cursor_hi) == 8U &&
     offsetof(ZZ9KAudioRingProducerLine, write_cursor_lo) == 12U &&
     offsetof(ZZ9KAudioRingProducerLine, heartbeat) == 16U &&
     offsetof(ZZ9KAudioRingProducerLine, flags) == 20U) ? 1 : -1];
typedef char ZZ9KAudioRingFirmwareLine_field_offsets[
    (offsetof(ZZ9KAudioRingFirmwareLine, generation) == 4U &&
     offsetof(ZZ9KAudioRingFirmwareLine, consumed_cursor_hi) == 8U &&
     offsetof(ZZ9KAudioRingFirmwareLine, consumed_cursor_lo) == 12U &&
     offsetof(ZZ9KAudioRingFirmwareLine, status) == 16U) ? 1 : -1];
typedef char ZZ9KAudioRingProducerLine_stream_offsets[
    (offsetof(ZZ9KAudioRingProducerLine, stream_seq) == 24U &&
     offsetof(ZZ9KAudioRingProducerLine, stream_codec) == 28U &&
     offsetof(ZZ9KAudioRingProducerLine, stream_start_hi) == 32U &&
     offsetof(ZZ9KAudioRingProducerLine, stream_start_lo) == 36U &&
     offsetof(ZZ9KAudioRingProducerLine, stream_flags) == 40U &&
     offsetof(ZZ9KAudioRingProducerLine, stream_param) == 44U &&
     offsetof(ZZ9KAudioRingProducerLine, stream_gain) == 48U) ? 1 : -1];
typedef char ZZ9KAudioRingFirmwareLine_stream_offsets[
    (offsetof(ZZ9KAudioRingFirmwareLine, stream_seq) == 20U &&
     offsetof(ZZ9KAudioRingFirmwareLine, decode_state) == 24U &&
     offsetof(ZZ9KAudioRingFirmwareLine, decode_error) == 28U &&
     offsetof(ZZ9KAudioRingFirmwareLine, decoded_rate) == 32U &&
     offsetof(ZZ9KAudioRingFirmwareLine, decoded_channels) == 36U) ? 1 : -1];
typedef char ZZ9KAudioRingControlBlock_is_two_lines[
    (ZZ9K_AUDIO_RING_CONTROL_SIZE ==
     2U * ZZ9K_AUDIO_RING_CONTROL_LINE_SIZE) ? 1 : -1];
typedef char ZZ9KAudioFabricStateTailIsAppendOnly[
    (offsetof(ZZ9KAudioFabricStateResultPayload, starvation_count) ==
         32U &&
     offsetof(ZZ9KAudioFabricStateResultPayload, flags) == 36U &&
     offsetof(ZZ9KAudioFabricStateResultPayload, peak) == 40U &&
     offsetof(ZZ9KAudioFabricStateResultPayload, clip) == 44U) ? 1 : -1];

typedef union ZZ9KEntryPayload {
  uint8_t inline_data[48];
  ZZ9KBufferPayload buffer;
} ZZ9KEntryPayload;

static inline uint16_t zz9k_get_be16(const volatile void *p)
{
  const volatile uint8_t *b = (const volatile uint8_t *)p;
  return (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
}

static inline uint32_t zz9k_get_be32(const volatile void *p)
{
  const volatile uint8_t *b = (const volatile uint8_t *)p;
  return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
         ((uint32_t)b[2] << 8) | b[3];
}

static inline void zz9k_put_be16(volatile void *p, uint16_t value)
{
  volatile uint8_t *b = (volatile uint8_t *)p;
  b[0] = (uint8_t)((value >> 8) & 0xffU);
  b[1] = (uint8_t)(value & 0xffU);
}

static inline void zz9k_put_be32(volatile void *p, uint32_t value)
{
  volatile uint8_t *b = (volatile uint8_t *)p;
  b[0] = (uint8_t)((value >> 24) & 0xffU);
  b[1] = (uint8_t)((value >> 16) & 0xffU);
  b[2] = (uint8_t)((value >> 8) & 0xffU);
  b[3] = (uint8_t)(value & 0xffU);
}

static inline uint64_t zz9k_media_u64_from_be(const volatile void *hi,
                                               const volatile void *lo)
{
  return ((uint64_t)zz9k_get_be32(hi) << 32) | zz9k_get_be32(lo);
}

static inline void zz9k_media_u64_to_be(volatile void *hi,
                                        volatile void *lo,
                                        uint64_t value)
{
  zz9k_put_be32(hi, (uint32_t)(value >> 32));
  zz9k_put_be32(lo, (uint32_t)value);
}

/* Convert arbitrary clock units to the unwrapped 90 kHz media timeline while
 * retaining the division remainder. This prevents cumulative drift for rates
 * such as 44.1 kHz and 30000/1001. */
static inline uint64_t zz9k_media_clock_advance(ZZ9KMediaClock *clock,
                                                uint64_t units,
                                                uint32_t units_per_second)
{
  uint64_t scaled;

  if (!clock || units_per_second == 0U) {
    return ZZ9K_MEDIA_NO_PTS;
  }
  scaled = units * UINT64_C(90000) + clock->remainder;
  clock->ticks += scaled / units_per_second;
  clock->remainder = scaled % units_per_second;
  return clock->ticks;
}

/* Map a raw MPEG 33-bit PTS to the epoch nearest the prior unwrapped value. */
static inline uint64_t zz9k_media_pts_unwrap(uint64_t previous,
                                             uint64_t raw_pts)
{
  const uint64_t mask = ZZ9K_MEDIA_PTS_MODULUS - 1U;
  const uint64_t half = ZZ9K_MEDIA_PTS_MODULUS >> 1;
  uint64_t candidate;

  raw_pts &= mask;
  if (previous == ZZ9K_MEDIA_NO_PTS) {
    return raw_pts;
  }
  candidate = (previous & ~mask) | raw_pts;
  if (candidate < previous && previous - candidate > half) {
    candidate += ZZ9K_MEDIA_PTS_MODULUS;
  } else if (candidate > previous && candidate - previous > half &&
             candidate >= ZZ9K_MEDIA_PTS_MODULUS) {
    candidate -= ZZ9K_MEDIA_PTS_MODULUS;
  }
  return candidate;
}

typedef struct ZZ9KMailboxEntry {
  uint32_t request_id;
  uint16_t opcode;
  uint16_t status;
  uint16_t flags;
  uint16_t payload_len;
  uint32_t user_cookie;
  ZZ9KEntryPayload payload;
} ZZ9KMailboxEntry;

typedef char ZZ9KMailboxEntry_must_be_64_bytes[
  (sizeof(ZZ9KMailboxEntry) == ZZ9K_MAILBOX_ENTRY_SIZE) ? 1 : -1
];

/*
 * Wire entries are always big-endian so the m68k host, ARM firmware, and
 * native tooling can share exactly one representation.
 */
typedef struct ZZ9KMailboxWireEntry {
  uint8_t request_id[4];
  uint8_t opcode[2];
  uint8_t status[2];
  uint8_t flags[2];
  uint8_t payload_len[2];
  uint8_t user_cookie[4];
  uint8_t payload[48];
} ZZ9KMailboxWireEntry;

typedef char ZZ9KMailboxWireEntry_must_be_64_bytes[
  (sizeof(ZZ9KMailboxWireEntry) == ZZ9K_MAILBOX_ENTRY_SIZE) ? 1 : -1
];

typedef struct ZZ9KMailboxDescriptor {
  uint8_t magic[4];
  uint8_t abi_major[2];
  uint8_t abi_minor[2];
  uint8_t descriptor_size[4];
  uint8_t request_ring_offset[4];
  uint8_t request_ring_entries[4];
  uint8_t request_head[4];
  uint8_t request_tail[4];
  uint8_t completion_ring_offset[4];
  uint8_t completion_ring_entries[4];
  uint8_t completion_head[4];
  uint8_t completion_tail[4];
  uint8_t capability_bits[4];
  uint8_t reserved[80];
} ZZ9KMailboxDescriptor;

typedef char ZZ9KMailboxDescriptor_must_be_128_bytes[
  (sizeof(ZZ9KMailboxDescriptor) == ZZ9K_MAILBOX_DESCRIPTOR_SIZE) ? 1 : -1
];

typedef struct ZZ9KCaps {
  uint32_t magic;
  uint16_t abi_major;
  uint16_t abi_minor;
  uint32_t capability_bits;
  uint32_t max_inline_payload;
  uint32_t max_shared_buffers;
  uint32_t max_surfaces;
  uint32_t firmware_version;
  uint32_t request_ring_entries;
  uint32_t completion_ring_entries;
  uint32_t host_window_heap_size;
  uint32_t reserved[5];
} ZZ9KCaps;

typedef struct ZZ9KQueryCapsPayload {
  uint32_t magic;
  uint16_t abi_major;
  uint16_t abi_minor;
  uint32_t capability_bits;
  uint32_t max_inline_payload;
  uint32_t max_shared_buffers;
  uint32_t max_surfaces;
  uint32_t firmware_version;
  uint32_t request_ring_entries;
  uint32_t completion_ring_entries;
  uint32_t host_window_heap_size;
  uint8_t reserved[8];
} ZZ9KQueryCapsPayload;

typedef char ZZ9KQueryCapsPayload_must_fit_inline[
  (sizeof(ZZ9KQueryCapsPayload) <= 48U) ? 1 : -1
];

typedef struct ZZ9KSurfaceDesc {
  uint32_t width;
  uint32_t height;
  uint32_t pitch;
  uint32_t format;
  uint32_t flags;
  uint32_t handle;
  uint32_t offset;
  uint32_t reserved[5];
} ZZ9KSurfaceDesc;

typedef struct ZZ9KScaleImageDesc {
  uint32_t src_surface;
  uint32_t dst_surface;
  uint32_t src_x;
  uint32_t src_y;
  uint32_t src_w;
  uint32_t src_h;
  uint32_t dst_x;
  uint32_t dst_y;
  uint32_t dst_w;
  uint32_t dst_h;
  uint32_t filter;
  uint32_t flags;
} ZZ9KScaleImageDesc;

typedef struct ZZ9KScaleImageClippedDesc {
  uint32_t src_surface;
  uint32_t dst_surface;
  uint32_t src_x;
  uint32_t src_y;
  uint32_t src_w;
  uint32_t src_h;
  uint32_t dst_x;
  uint32_t dst_y;
  uint32_t dst_w;
  uint32_t dst_h;
  uint32_t clip_x;
  uint32_t clip_y;
  uint32_t clip_w;
  uint32_t clip_h;
  uint32_t filter;
  uint32_t flags;
} ZZ9KScaleImageClippedDesc;

typedef struct ZZ9KSurfaceFillDesc {
  uint32_t surface;
  uint32_t x;
  uint32_t y;
  uint32_t width;
  uint32_t height;
  uint32_t color;
  uint32_t flags;
} ZZ9KSurfaceFillDesc;

typedef struct ZZ9KSurfaceCopyDesc {
  uint32_t src_surface;
  uint32_t dst_surface;
  uint32_t src_x;
  uint32_t src_y;
  uint32_t dst_x;
  uint32_t dst_y;
  uint32_t width;
  uint32_t height;
  uint32_t flags;
} ZZ9KSurfaceCopyDesc;

typedef struct ZZ9KImageDecodeDesc {
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t dst_surface;
  uint32_t dst_x;
  uint32_t dst_y;
  uint32_t dst_width;
  uint32_t dst_height;
  uint32_t output_format;
  uint32_t flags;
} ZZ9KImageDecodeDesc;

typedef struct ZZ9KImageDecodeResult {
  uint32_t width;
  uint32_t height;
  uint32_t output_format;
  uint32_t flags;
  uint32_t bytes_written;
} ZZ9KImageDecodeResult;

typedef struct ZZ9KImageSessionBeginDesc {
  uint32_t codec;
  uint32_t output_mode;
  uint32_t dst_surface;
  uint32_t dst_x;
  uint32_t dst_y;
  uint32_t dst_width;
  uint32_t dst_height;
  uint32_t output_format;
  uint32_t tile_handle;
  uint32_t tile_stride;
  uint32_t tile_rows;
  uint32_t flags;
} ZZ9KImageSessionBeginDesc;

typedef struct ZZ9KImageSessionFeedDesc {
  uint32_t session;
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t flags;
} ZZ9KImageSessionFeedDesc;

typedef struct ZZ9KImageSessionResult {
  uint32_t session;
  uint32_t state;
  uint32_t image_width;
  uint32_t image_height;
  uint32_t output_format;
  uint32_t tile_x;
  uint32_t tile_y;
  uint32_t tile_width;
  uint32_t tile_height;
  uint32_t bytes_consumed;
  uint32_t bytes_written;
  uint32_t flags;
} ZZ9KImageSessionResult;
typedef struct ZZ9KImageAnimationFrameResult {
  uint32_t session;
  uint32_t state;
  uint32_t canvas_width;
  uint32_t canvas_height;
  uint32_t frame_index;
  uint32_t frame_duration_ms;
  uint32_t loop_index;
  uint32_t loop_count;
  uint32_t frame_token;
  uint32_t output_format;
  uint32_t flags;
  uint32_t reserved;
} ZZ9KImageAnimationFrameResult;

typedef struct ZZ9KAudioDecodeDesc {
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t dst_handle;
  uint32_t dst_offset;
  uint32_t dst_capacity;
  uint32_t output_hz;
  uint32_t output_channels;
  uint32_t output_format;
  uint32_t flags;
} ZZ9KAudioDecodeDesc;

typedef struct ZZ9KAudioDecodeResult {
  uint32_t bytes_consumed;
  uint32_t bytes_written;
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t sample_format;
  uint32_t frames_written;
  uint32_t flags;
} ZZ9KAudioDecodeResult;

typedef struct ZZ9KAudioStreamBeginDesc {
  uint32_t mp3_ring_handle;
  uint32_t mp3_ring_capacity;
  uint32_t pcm_ring_handle;
  uint32_t pcm_ring_capacity;
  uint32_t output_hz;
  uint32_t output_channels;
  uint32_t output_format;
  uint32_t low_water_bytes;
  uint32_t high_water_bytes;
  uint32_t flags;
} ZZ9KAudioStreamBeginDesc;

typedef struct ZZ9KAudioStreamBeginExDesc {
  uint32_t codec;
  uint32_t input_ring_handle;
  uint32_t input_ring_capacity;
  uint32_t pcm_ring_handle;
  uint32_t pcm_ring_capacity;
  uint32_t output_hz;
  uint32_t output_channels;
  uint32_t output_format;
  uint32_t low_water_bytes;
  uint32_t high_water_bytes;
  uint32_t flags;
} ZZ9KAudioStreamBeginExDesc;

typedef struct ZZ9KAudioStreamFeedDesc {
  uint32_t session;
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t flags;
} ZZ9KAudioStreamFeedDesc;

typedef struct ZZ9KAudioStreamResult {
  uint32_t session;
  uint32_t state;
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t sample_format;
  uint32_t mp3_read;
  uint32_t pcm_write;
  uint32_t pcm_read;
  uint32_t frames_decoded;
  uint32_t bytes_consumed;
  uint32_t bytes_produced;
  uint32_t flags;
} ZZ9KAudioStreamResult;

/* Fabric direct-ring plane: typed client descriptors and results for
 * ZZ9K_OP_AUDIO_RING_ACQUIRE / RELEASE and
 * ZZ9K_OP_AUDIO_FABRIC_STATE_GET. gain is the requested 0..255
 * producer scale (128 = unity); firmware composes it against the
 * enforced ceiling and reports the applied value back. */
typedef struct ZZ9KAudioRingAcquireDesc {
  uint32_t slot;
  uint32_t identity;
  uint32_t gain;
  uint32_t flags;
  uint32_t source_rate_hz; /* 0 unless flags carries SOURCE_RATE */
} ZZ9KAudioRingAcquireDesc;

typedef struct ZZ9KAudioRingAcquireResult {
  uint32_t slot;
  uint32_t generation;
  uint32_t ring_offset;
  uint32_t ring_capacity;
  uint32_t control_offset;
  uint32_t period_bytes;
  uint32_t period_us;
  uint32_t sample_contract;
  uint32_t gain_applied;
  uint32_t slot_count;
  uint32_t flags;
  uint32_t source_rate;
} ZZ9KAudioRingAcquireResult;

typedef struct ZZ9KAudioRingReleaseDesc {
  uint32_t slot;
  uint32_t generation;
  uint32_t flags;
} ZZ9KAudioRingReleaseDesc;

typedef struct ZZ9KAudioFabricStateDesc {
  uint32_t slot;
  uint32_t flags;
} ZZ9KAudioFabricStateDesc;

/* Client-side producer session over one granted ring (plan U4).
 * Hosted with the typed descriptors because the host API's session
 * begin/end signatures name it; the pure data-path helpers that
 * operate on it live in zz9k/audio.h. All members are public so
 * tests and custom mappings can drive a session by hand. */
typedef struct ZZ9KAudioRingSession {
  ZZ9KAudioRingAcquireResult grant;    /* generation-bound grant (R1) */
  volatile uint8_t *ring;              /* mapped PCM ring */
  volatile ZZ9KAudioRingProducerLine *producer_line; /* control +0 */
  volatile ZZ9KAudioRingFirmwareLine *firmware_line; /* control +64 */
  uint64_t write_cursor;    /* PCM bytes staged so far (monotonic) */
  uint64_t consumed_cursor; /* last validated firmware credit */
  uint32_t heartbeat;       /* liveness token; any change refreshes */
  uint32_t flags;           /* ZZ9K_AUDIO_RING_PRODUCER_FLAG_* */
  uint32_t mapped;          /* begin() succeeded; helpers are live */
} ZZ9KAudioRingSession;

/* Outcome of one firmware-credit snapshot (zz9k/audio.h helpers):
 * OK adopts the consumed cursor as ring credit; RETRY means the
 * firmware line stayed unstable for the whole bounded attempt;
 * REVOKED means the snapshot proves this generation is dead. */
enum ZZ9KAudioRingCreditResult {
  ZZ9K_AUDIO_RING_CREDIT_OK = 0,
  ZZ9K_AUDIO_RING_CREDIT_RETRY = 1,
  ZZ9K_AUDIO_RING_CREDIT_REVOKED = 2
};

typedef struct ZZ9KAudioFabricStateResult {
  uint32_t slot;
  uint32_t generation;
  uint32_t state;
  uint32_t heartbeat_ms;
  uint64_t cursor_write;
  uint64_t cursor_read;
  uint32_t starvation_count;
  uint32_t flags;
  uint32_t peak;
  uint32_t clip;
} ZZ9KAudioFabricStateResult;

typedef struct ZZ9KAudioOutputClockResult {
  uint64_t retired_frames;
  uint64_t lead_frames;
  uint32_t output_rate;
  uint32_t flags;
} ZZ9KAudioOutputClockResult;

typedef struct ZZ9KMediaSessionBeginDesc {
  uint32_t video_codec;
  uint32_t container;
  uint32_t width;
  uint32_t height;
  uint32_t output_format;
  uint32_t audio_codec;
  uint32_t pcm_ring_handle;
  uint32_t pcm_ring_capacity;
  uint32_t pcm_low_water_bytes;
  uint32_t pcm_high_water_bytes;
  uint32_t flags;
} ZZ9KMediaSessionBeginDesc;

typedef struct ZZ9KMediaSessionWriteDesc {
  uint32_t session;
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t flags;
} ZZ9KMediaSessionWriteDesc;

/* ZZ9K_OP_MEDIA_SESSION_OUTPUT_CONFIG. buffer_handle names the picture
 * buffer: on Zorro III any shared buffer that is not card-only (a plain
 * allocation works for slots beyond the 64 KiB host window), on Zorro II a
 * ZZ9K_ALLOC_HOST_WINDOW buffer. Slot 0 starts at buffer_offset, slot 1 at
 * buffer_offset + slot_stride; slot_stride 0 means one slot. Both are
 * multiples of 4, and slot_stride is at least the size of one picture.
 * palette_handle and palette_offset name the host palette (1024 bytes) when
 * ZZ9K_MEDIA_OUTPUT_PALETTE_HOST is set, and are 0 otherwise. */
typedef struct ZZ9KMediaSessionOutputDesc {
  uint32_t session;
  uint32_t buffer_handle;
  uint32_t buffer_offset;
  uint32_t slot_stride;
  uint32_t width;
  uint32_t height;
  uint32_t format;
  uint32_t pitch;
  uint32_t flags;
  uint32_t palette_handle;
  uint32_t palette_offset;
} ZZ9KMediaSessionOutputDesc;

/* Subpicture layer commands. A PTS is raw 33-bit stream time in a uint64_t:
 * a value up to ZZ9K_MEDIA_SUBPICTURE_PTS_MASK, or
 * ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES. On the wire a PTS is a hi word (bit 0
 * is PTS bit 32, the rest zero) followed by a lo word. The all-ones value
 * means "from the next picture presented" for a start and "until replaced"
 * for an end.
 *
 * CONFIG (arg0..3): source, stream_id, flags, raster as (width << 16) |
 * height. raster_width and raster_height are both 0 for "the coded size of
 * the video". stream_id is carried for the STREAM source and ignored for
 * HOST. */
typedef struct ZZ9KMediaSubpictureConfigDesc {
  uint32_t session;
  uint32_t source;
  uint32_t stream_id;
  uint32_t flags;
  uint32_t raster_width;
  uint32_t raster_height;
} ZZ9KMediaSubpictureConfigDesc;

/* CLUT (arg0..3): buffer_handle, buffer_offset (a multiple of 4), start PTS.
 * The buffer holds 16 big-endian 0x00YYCrCb words; the card copies them
 * during the call. */
typedef struct ZZ9KMediaSubpictureClutDesc {
  uint32_t session;
  uint32_t buffer_handle;
  uint32_t buffer_offset;
  uint64_t start_pts;
} ZZ9KMediaSubpictureClutDesc;

/* HIGHLIGHT (arg0..7): (x_start << 16) | x_end, (y_start << 16) | y_end,
 * colcon, start PTS, end PTS, flags. The rectangle is in the raster named
 * by CONFIG and the edges are inclusive. */
typedef struct ZZ9KMediaSubpictureHighlightDesc {
  uint32_t session;
  uint32_t x_start;
  uint32_t x_end;
  uint32_t y_start;
  uint32_t y_end;
  uint32_t colcon;
  uint64_t start_pts;
  uint64_t end_pts;
  uint32_t flags;
} ZZ9KMediaSubpictureHighlightDesc;

/* UNIT (arg0..9): buffer_handle, buffer_offset, length of this fragment,
 * format, PTS, INDEX8 (x << 16) | y, INDEX8 (width << 16) | height,
 * unit_offset, flags. buffer_handle and buffer_offset name this fragment's
 * bytes; unit_offset is where they sit inside the whole unit, and the unit is
 * queued when its last byte arrives. A fragment carries at most
 * ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX bytes. A DVD_SPU unit is a whole SPU
 * unit of at most ZZ9K_MEDIA_SUBPICTURE_SPU_MAX bytes. An INDEX8 unit is
 * width x height bytes of packed rows followed by 1024 bytes of palette
 * (256 words of 0xAARRGGBB). x, y, width and height are used and sent only
 * for INDEX8. */
typedef struct ZZ9KMediaSubpictureUnitDesc {
  uint32_t session;
  uint32_t buffer_handle;
  uint32_t buffer_offset;
  uint32_t length;
  uint32_t format;
  uint64_t pts;
  uint32_t x;
  uint32_t y;
  uint32_t width;
  uint32_t height;
  uint32_t unit_offset;
  uint32_t flags;
} ZZ9KMediaSubpictureUnitDesc;

typedef struct ZZ9KMediaSessionMainResult {
  uint32_t session;
  uint32_t state;
  uint32_t width;
  uint32_t height;
  uint32_t frame_rate_num;
  uint32_t frame_rate_den;
  uint32_t frame_number;
  uint64_t video_pts;
  uint32_t bytes_accepted;
  uint32_t bytes_written;
  uint32_t flags;
} ZZ9KMediaSessionMainResult;

typedef struct ZZ9KMediaSessionAudioResult {
  uint32_t session;
  uint32_t state;
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t sample_format;
  uint64_t pcm_produced;
  uint64_t pcm_acknowledged;
  uint64_t audio_pts;
  uint32_t flags;
} ZZ9KMediaSessionAudioResult;

typedef struct ZZ9KMediaSessionStatusResult {
  uint32_t session;
  uint32_t state;
  uint32_t page;
  uint32_t flags;
  uint64_t value[4];
} ZZ9KMediaSessionStatusResult;

typedef struct ZZ9KCryptoHashDesc {
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t dst_handle;
  uint32_t dst_offset;
  uint32_t key_handle;
  uint32_t key_offset;
  uint32_t key_length;
  uint32_t algorithm;
  uint32_t flags;
} ZZ9KCryptoHashDesc;

typedef struct ZZ9KCryptoStreamDesc {
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t dst_handle;
  uint32_t dst_offset;
  uint32_t key_handle;
  uint32_t key_offset;
  uint32_t nonce_handle;
  uint32_t nonce_offset;
  uint32_t counter;
  uint32_t algorithm;
  uint32_t flags;
} ZZ9KCryptoStreamDesc;

typedef struct ZZ9KCryptoAeadDesc {
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t dst_handle;
  uint32_t dst_offset;
  uint32_t aad_handle;
  uint32_t aad_offset;
  uint32_t aad_length;
  uint32_t key_handle;
  uint32_t key_offset;
  uint32_t nonce_handle;
  uint32_t flags;
} ZZ9KCryptoAeadDesc;

typedef struct ZZ9KCryptoResult {
  uint32_t bytes_written;
  uint32_t algorithm;
  uint32_t flags;
} ZZ9KCryptoResult;

typedef struct ZZ9KDecompressDesc {
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t dst_handle;
  uint32_t dst_offset;
  uint32_t dst_capacity;
  uint32_t algorithm;
  uint32_t flags;
} ZZ9KDecompressDesc;

typedef struct ZZ9KDecompressTestDesc {
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t output_limit;
  uint32_t algorithm;
  uint32_t flags;
} ZZ9KDecompressTestDesc;

typedef struct ZZ9KDecompressStreamBeginDesc {
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t output_limit;
  uint32_t algorithm;
  uint32_t flags;
} ZZ9KDecompressStreamBeginDesc;

typedef struct ZZ9KDecompressStreamReadDesc {
  uint32_t session;
  uint32_t dst_handle;
  uint32_t dst_offset;
  uint32_t dst_capacity;
  uint32_t flags;
} ZZ9KDecompressStreamReadDesc;

typedef struct ZZ9KDecompressStreamFeedDesc {
  uint32_t session;
  uint32_t src_handle;
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t flags;
} ZZ9KDecompressStreamFeedDesc;

typedef struct ZZ9KDecompressResult {
  uint32_t bytes_consumed;
  uint32_t bytes_written;
  uint32_t checksum;
  uint32_t algorithm;
  uint32_t flags;
} ZZ9KDecompressResult;

typedef struct ZZ9KDecompressStreamResult {
  uint32_t session;
  uint32_t bytes_consumed;
  uint32_t bytes_written;
  uint32_t checksum;
  uint32_t algorithm;
  uint32_t flags;
} ZZ9KDecompressStreamResult;

/* Batch arena wire format (all fields big-endian, offsets relative to the
   arena base = arena_handle's buffer + arena_offset):
     [0, 48)                          header
     [desc_offset, +N*32)             member descriptors
     [blob_offset, +blob_length)      concatenated compressed members
     [output_offset, +output_capacity) decoded output (EXTRACT mode only)
     [result_offset, +N*16)           per-member results (firmware-written)
 */
#define ZZ9K_BATCH_ARENA_MAGIC 0x5A424154UL /* 'ZBAT' */
#define ZZ9K_BATCH_ARENA_VERSION 1U
#define ZZ9K_BATCH_MODE_TEST 0U    /* decode-and-discard, CRC only */
#define ZZ9K_BATCH_MODE_EXTRACT 1U /* decode into the output region */
#define ZZ9K_BATCH_HEADER_SIZE 48U
#define ZZ9K_BATCH_DESC_SIZE 32U
#define ZZ9K_BATCH_RESULT_SIZE 16U
#define ZZ9K_BATCH_MEMBER_LIMIT 1024U
#define ZZ9K_BATCH_MEMBER_FLAG_HAVE_CRC (1U << 0)

/* TEST-mode members decode-and-discard, so uncompressed_size is not
   bounded by any arena region. Cap it so a corrupt descriptor cannot pin
   the firmware worker for minutes producing discarded output. Mirrored as
   SDK_BATCH_TEST_MAX_EXPECTED in the firmware. */
#define ZZ9K_BATCH_TEST_MAX_EXPECTED 0x04000000UL /* 64 MB */

/* Header field byte offsets. */
#define ZZ9K_BATCH_HDR_MAGIC 0U
#define ZZ9K_BATCH_HDR_VERSION 4U /* u16 */
#define ZZ9K_BATCH_HDR_MODE 6U    /* u16 */
#define ZZ9K_BATCH_HDR_MEMBER_COUNT 8U
#define ZZ9K_BATCH_HDR_DESC_OFFSET 12U
#define ZZ9K_BATCH_HDR_BLOB_OFFSET 16U
#define ZZ9K_BATCH_HDR_BLOB_LENGTH 20U
#define ZZ9K_BATCH_HDR_OUTPUT_OFFSET 24U
#define ZZ9K_BATCH_HDR_OUTPUT_CAPACITY 28U
#define ZZ9K_BATCH_HDR_RESULT_OFFSET 32U

/* Member descriptor field byte offsets (relative to each 32-byte entry).
   src_offset is relative to blob_offset; dst_offset (EXTRACT only) is
   relative to output_offset. */
#define ZZ9K_BATCH_DESC_ALGORITHM 0U
#define ZZ9K_BATCH_DESC_SRC_OFFSET 4U
#define ZZ9K_BATCH_DESC_SRC_LENGTH 8U
#define ZZ9K_BATCH_DESC_DST_OFFSET 12U
#define ZZ9K_BATCH_DESC_UNCOMPRESSED_SIZE 16U
#define ZZ9K_BATCH_DESC_EXPECTED_CRC 20U
#define ZZ9K_BATCH_DESC_FLAGS 24U

/* Member result field byte offsets (relative to each 16-byte entry). */
#define ZZ9K_BATCH_RESULT_STATUS 0U
#define ZZ9K_BATCH_RESULT_BYTES_WRITTEN 4U
#define ZZ9K_BATCH_RESULT_CHECKSUM 8U

typedef struct ZZ9KBatchMemberDesc {
  uint32_t algorithm; /* ZZ9K_COMPRESSION_LH1/LH5/LH6/LH7 */
  uint32_t src_offset;
  uint32_t src_length;
  uint32_t dst_offset;
  uint32_t uncompressed_size; /* exact expected decoded size */
  uint32_t expected_crc;      /* LHA CRC-16 in the low 16 bits. ADVISORY in
                                 arena v1: the firmware does NOT compare it;
                                 verify the result row's checksum yourself
                                 (members_ok reflects decode completion
                                 only, not CRC correctness). */
  uint32_t flags;             /* ZZ9K_BATCH_MEMBER_FLAG_* */
} ZZ9KBatchMemberDesc;

typedef struct ZZ9KBatchMemberResult {
  uint32_t status; /* ZZ9K_STATUS_* for this member */
  uint32_t bytes_written;
  uint32_t checksum; /* computed CRC-16 in the low 16 bits */
} ZZ9KBatchMemberResult;

typedef struct ZZ9KDecompressBatchDesc {
  uint32_t arena_handle;
  uint32_t arena_offset;
  uint32_t arena_length;
} ZZ9KDecompressBatchDesc;

typedef struct ZZ9KDecompressBatchResult {
  uint32_t members_total;
  uint32_t members_ok;
  uint32_t members_failed;
  uint32_t flags;
} ZZ9KDecompressBatchResult;

enum ZZ9KSurfaceFormat {
  ZZ9K_SURFACE_FORMAT_UNKNOWN = 0,
  ZZ9K_SURFACE_FORMAT_RGB565 = 1,
  ZZ9K_SURFACE_FORMAT_ARGB8888 = 2,
  ZZ9K_SURFACE_FORMAT_RGBA8888 = 3,
  ZZ9K_SURFACE_FORMAT_INDEX8 = 4,
  ZZ9K_SURFACE_FORMAT_PLANAR = 5,
  ZZ9K_SURFACE_FORMAT_RGB555 = 6,
  ZZ9K_SURFACE_FORMAT_BGRA8888 = 7,
  ZZ9K_SURFACE_FORMAT_RGB888 = 8,
  ZZ9K_SURFACE_FORMAT_YUV422CGX = 9
};

enum ZZ9KSurfaceFlags {
  ZZ9K_SURFACE_FLAG_CPU_VISIBLE = 1U << 0,
  ZZ9K_SURFACE_FLAG_FRAMEBUFFER = 1U << 1,
  ZZ9K_SURFACE_FLAG_DISPLAYED = 1U << 2,
  ZZ9K_SURFACE_FLAG_SHARED_BUFFER = 1U << 3,
  ZZ9K_SURFACE_FLAG_ARM_LOCAL = 1U << 4
};

enum ZZ9KScaleFilter {
  ZZ9K_SCALE_NEAREST = 0,
  ZZ9K_SCALE_BILINEAR = 1,
  ZZ9K_SCALE_BICUBIC = 2,
  ZZ9K_SCALE_LANCZOS3 = 3
};

enum ZZ9KImageDecodeFlags {
  ZZ9K_IMAGE_DECODE_FLAG_FIT = 1U << 0,
  ZZ9K_IMAGE_DECODE_FLAG_PRESERVE_ASPECT = 1U << 1,
  ZZ9K_IMAGE_DECODE_FLAG_DITHER = 1U << 2
};

enum ZZ9KImageDecodeResultFlags {
  ZZ9K_IMAGE_DECODE_RESULT_ALPHA = 1U << 0,
  ZZ9K_IMAGE_DECODE_RESULT_ANIMATED = 1U << 1,
  ZZ9K_IMAGE_DECODE_RESULT_PARTIAL = 1U << 2
};

enum ZZ9KImageCodec {
  ZZ9K_IMAGE_CODEC_JPEG = 1U,
  ZZ9K_IMAGE_CODEC_PNG = 2U,
  ZZ9K_IMAGE_CODEC_GIF = 3U,
  ZZ9K_IMAGE_CODEC_WEBP = 4U
};

enum ZZ9KImageOutputMode {
  ZZ9K_IMAGE_OUTPUT_SURFACE = 1U,
  ZZ9K_IMAGE_OUTPUT_FRAMEBUFFER = 2U,
  ZZ9K_IMAGE_OUTPUT_TILE_BUFFER = 3U
};

enum ZZ9KImageSessionBeginFlags {
  ZZ9K_IMAGE_SESSION_BEGIN_ANIMATION = 1U << 3
};

enum ZZ9KImageSessionFeedFlags {
  ZZ9K_IMAGE_SESSION_FEED_EOF = 1U << 0
};

enum ZZ9KImageSessionState {
  ZZ9K_IMAGE_SESSION_STATE_NEED_INPUT = 1U,
  ZZ9K_IMAGE_SESSION_STATE_HEADER_READY = 2U,
  ZZ9K_IMAGE_SESSION_STATE_TILE_READY = 3U,
  ZZ9K_IMAGE_SESSION_STATE_COMPLETE = 4U,
  ZZ9K_IMAGE_SESSION_STATE_ERROR = 5U,
  ZZ9K_IMAGE_SESSION_STATE_ANIMATION_READY = 6U,
  ZZ9K_IMAGE_SESSION_STATE_ANIMATION_ENDED = 7U
};

enum ZZ9KImageSessionResultFlags {
  ZZ9K_IMAGE_SESSION_RESULT_HEADER_READY = 1U << 0,
  ZZ9K_IMAGE_SESSION_RESULT_PARTIAL = 1U << 1,
  ZZ9K_IMAGE_SESSION_RESULT_SCALED = 1U << 2
};
enum ZZ9KImageAnimationFrameFlags {
  ZZ9K_IMAGE_ANIMATION_FRAME_FLAG_FRAME_READY = 1U << 0,
  ZZ9K_IMAGE_ANIMATION_FRAME_FLAG_LAST_FRAME = 1U << 1,
  ZZ9K_IMAGE_ANIMATION_FRAME_FLAG_PRESENTED = 1U << 2,
  ZZ9K_IMAGE_ANIMATION_FRAME_FLAG_ENDED = 1U << 3
};


enum ZZ9KAudioStreamFeedFlags {
  ZZ9K_AUDIO_STREAM_FEED_EOF = 1U << 0,
  /* Resumable starvation boundary: decode every complete frame currently
   * buffered, retain any incomplete compressed frame, and drain PCM/output. */
  ZZ9K_AUDIO_STREAM_FEED_DRAIN = 1U << 1
};

enum ZZ9KAudioStreamState {
  ZZ9K_AUDIO_STREAM_STATE_NEED_INPUT = 1U,
  ZZ9K_AUDIO_STREAM_STATE_STREAMING = 2U,
  ZZ9K_AUDIO_STREAM_STATE_DONE = 3U,
  ZZ9K_AUDIO_STREAM_STATE_ERROR = 4U
};

enum ZZ9KAudioStreamResultFlags {
  ZZ9K_AUDIO_STREAM_RESULT_NEED_INPUT = 1U << 0,
  ZZ9K_AUDIO_STREAM_RESULT_PCM_READY = 1U << 1,
  ZZ9K_AUDIO_STREAM_RESULT_DONE = 1U << 2,
  ZZ9K_AUDIO_STREAM_RESULT_BACKPRESSURE = 1U << 3,
  /* The most recent resumable drain reached the real output frontier. */
  ZZ9K_AUDIO_STREAM_RESULT_DRAINED = 1U << 4
};

enum ZZ9KAudioCodec {
  ZZ9K_AUDIO_CODEC_UNKNOWN = 0,
  ZZ9K_AUDIO_CODEC_MP3 = 1,
  ZZ9K_AUDIO_CODEC_FLAC = 2,
  ZZ9K_AUDIO_CODEC_VORBIS = 3
};

enum ZZ9KVideoCodec {
  ZZ9K_VIDEO_CODEC_MPEG1 = 1U,
  ZZ9K_VIDEO_CODEC_MPEG2 = 2U,
  ZZ9K_VIDEO_CODEC_VP8 = 3U,
  ZZ9K_VIDEO_CODEC_VP9 = 4U
};

enum ZZ9KVideoContainer {
  ZZ9K_VIDEO_CONTAINER_MPEG_PS = 1U,
  ZZ9K_VIDEO_CONTAINER_WEBM = 2U,
  ZZ9K_VIDEO_CONTAINER_MPEG_TS = 3U
};

enum ZZ9KVideoOutputFormat {
  ZZ9K_VIDEO_OUTPUT_DIRECT_OVERLAY = 1U,
  /* Each presented picture is scaled, converted and written into a shared
   * buffer bound with ZZ9K_OP_MEDIA_SESSION_OUTPUT_CONFIG. The overlay is
   * not used. Needs a video service with opcode_count of at least
   * ZZ9K_VIDEO_OPCODE_COUNT_SHARED_OUTPUT; older firmware answers BEGIN
   * with this value with ZZ9K_STATUS_BAD_REQUEST. */
  ZZ9K_VIDEO_OUTPUT_SHARED_BUFFER = 2U
};

/* The video service advertises OUTPUT_CONFIG through its opcode_count: 15 or
 * more means ZZ9K_OP_MEDIA_SESSION_OUTPUT_CONFIG (0x0b0e) exists. The
 * service flags word has no free bit left. */
#define ZZ9K_VIDEO_OPCODE_COUNT_SHARED_OUTPUT 15U

/* The video service advertises SUBPICTURE and REFRESH through opcode_count
 * too: 17 or more means ZZ9K_OP_MEDIA_SESSION_SUBPICTURE (0x0b0f) and
 * ZZ9K_OP_MEDIA_SESSION_REFRESH (0x0b10) exist. Firmware without them
 * answers both with ZZ9K_STATUS_UNSUPPORTED. */
#define ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE 17U

/* The VIDEO_SESSION_* flag, state and result names below date from the
 * retired video-session ops. ZZPlay still uses them. */
enum ZZ9KVideoSessionWriteFlags {
  ZZ9K_VIDEO_SESSION_WRITE_EOF = 1U << 0
};

enum ZZ9KVideoSessionState {
  ZZ9K_VIDEO_SESSION_STATE_NEED_INPUT = 1U,
  ZZ9K_VIDEO_SESSION_STATE_READY = 2U,
  ZZ9K_VIDEO_SESSION_STATE_FRAME_READY = 3U,
  ZZ9K_VIDEO_SESSION_STATE_DONE = 4U,
  ZZ9K_VIDEO_SESSION_STATE_ERROR = 5U
};

enum ZZ9KVideoSessionResultFlags {
  ZZ9K_VIDEO_SESSION_RESULT_HEADER_READY = 1U << 0,
  ZZ9K_VIDEO_SESSION_RESULT_NEED_INPUT = 1U << 1,
  ZZ9K_VIDEO_SESSION_RESULT_FRAME_READY = 1U << 2,
  ZZ9K_VIDEO_SESSION_RESULT_DONE = 1U << 3
};

enum ZZ9KMediaAudioCodec {
  ZZ9K_MEDIA_AUDIO_NONE = 0U,
  ZZ9K_MEDIA_AUDIO_MP2 = 1U,
  ZZ9K_MEDIA_AUDIO_LPCM = 2U,
  ZZ9K_MEDIA_AUDIO_AC3 = 3U,
  ZZ9K_MEDIA_AUDIO_OPUS = 4U,
  ZZ9K_MEDIA_AUDIO_VORBIS = 5U
};

enum ZZ9KMediaSessionWriteFlags {
  ZZ9K_MEDIA_SESSION_WRITE_EOF = 1U << 0
};

/* DECODE command flags (ZZ9KMediaSessionCommandPayload.flags). The 64-bit
 * value cursor stays zero. Other codecs ignore these flags. */
enum ZZ9KMediaDecodeFlags {
  /* Existing late-frame gate: WebM skips to a keyframe; MPEG skips B pictures. */
  ZZ9K_MEDIA_DECODE_SKIP_TO_KEYFRAME = 1U << 0,
  /* MPEG far-lag recovery: discard dependent pictures until an I picture. */
  ZZ9K_MEDIA_DECODE_SKIP_TO_I_PICTURE = 1U << 1
};

enum ZZ9KMediaAudioBindFlags {
  ZZ9K_MEDIA_AUDIO_BIND_PAUSE = 1U << 0
};

enum ZZ9KMediaSessionState {
  ZZ9K_MEDIA_SESSION_STATE_NEED_INPUT = 1U,
  ZZ9K_MEDIA_SESSION_STATE_READY = 2U,
  ZZ9K_MEDIA_SESSION_STATE_FRAME_HELD = 3U,
  ZZ9K_MEDIA_SESSION_STATE_DONE = 4U,
  ZZ9K_MEDIA_SESSION_STATE_ERROR = 5U
};

enum ZZ9KMediaSessionResultFlags {
  ZZ9K_MEDIA_SESSION_RESULT_HEADER_READY = 1U << 0,
  ZZ9K_MEDIA_SESSION_RESULT_NEED_INPUT = 1U << 1,
  ZZ9K_MEDIA_SESSION_RESULT_FRAME_HELD = 1U << 2,
  ZZ9K_MEDIA_SESSION_RESULT_DONE = 1U << 3,
  ZZ9K_MEDIA_SESSION_RESULT_DERIVED_TIME = 1U << 4,
  ZZ9K_MEDIA_SESSION_RESULT_DISCONTINUITY = 1U << 5,
  ZZ9K_MEDIA_SESSION_RESULT_REBASED = 1U << 6,
  ZZ9K_MEDIA_SESSION_RESULT_AUDIO_READY = 1U << 7,
  ZZ9K_MEDIA_SESSION_RESULT_BACKPRESSURE = 1U << 8,
  ZZ9K_MEDIA_SESSION_RESULT_PRESENTED = 1U << 9,
  ZZ9K_MEDIA_SESSION_RESULT_DISCARDED = 1U << 10,
  ZZ9K_MEDIA_SESSION_RESULT_AUDIO_BOUND = 1U << 11,
  ZZ9K_MEDIA_SESSION_RESULT_AUDIO_PLAYING = 1U << 12,
  ZZ9K_MEDIA_SESSION_RESULT_AUDIO_DRAINED = 1U << 13,
  ZZ9K_MEDIA_SESSION_RESULT_AUDIO_UNDERRUN = 1U << 14,
  /* PRESENT replies of a shared-buffer session. SLOT1: the picture goes to
   * slot 1 (clear: slot 0). PENDING: it was still being written when the
   * reply was sent; poll ZZ9K_MEDIA_STATUS_OUTPUT for the end. */
  ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_SLOT1 = 1U << 15,
  ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_PENDING = 1U << 16,
  /* PRESENT and REFRESH replies of a session that sent a subpicture CONFIG:
   * a unit or highlight is selected for that picture and the output can draw
   * it. */
  ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN = 1U << 17,
  /* DECODE replies of a session that sent a subpicture CONFIG: the raw PTS
   * of the decoded picture does not follow on from the previous picture's.
   * Send CLEAR and the new segment's commands before presenting it. */
  ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP = 1U << 18
};

/* Palette (CLUT) limits for ZZ9K_OP_QUERY_PALETTE. The INDEX8 table has 256
 * entries, each returned as one 0x00RRGGBB word. */
enum ZZ9KPaletteLimits {
  ZZ9K_PALETTE_MAX_ENTRIES = 256,
  ZZ9K_PALETTE_ENTRY_BYTES = 4
};

/* Bit 0 is reserved for the secondary (HI) CLUT, which firmware does not
 * shadow; queries that set it get ZZ9K_STATUS_UNSUPPORTED rather than a
 * silently wrong answer. */
enum ZZ9KPaletteQueryFlags {
  ZZ9K_PALETTE_QUERY_FLAG_SECONDARY = 1U << 0
};

/* ZZ9K_OP_QUERY_PALETTE reads the display CLUT into a caller shared buffer.
 * The 256-entry table cannot fit the fixed 48-byte reply, so - as the crypto
 * hash op does - the result is written to dst_handle/dst_offset as `count`
 * consecutive 0x00RRGGBB words starting at palette index `start`. The palette
 * is display-global: `surface` is carried for future per-surface tables but
 * does not select one, and this op implies nothing about 8-bit overlay
 * composition being available. Zorro III only: a Zorro II card does not
 * advertise ZZ9K_SERVICE_FLAG_SURFACE_PALETTE_QUERY and answers
 * ZZ9K_STATUS_UNSUPPORTED. */
typedef struct ZZ9KPaletteQueryDesc {
  uint32_t surface;
  uint32_t start;
  uint32_t count;
  uint32_t dst_handle;
  uint32_t dst_offset;
  uint32_t flags;
} ZZ9KPaletteQueryDesc;

enum ZZ9KMediaStatusPage {
  ZZ9K_MEDIA_STATUS_TIMING = 0U,
  ZZ9K_MEDIA_STATUS_AUDIO = 1U,
  ZZ9K_MEDIA_STATUS_COUNTERS = 2U,
  /* DMA-retired frames, DMA-queued frames, staged source frames, underruns. */
  ZZ9K_MEDIA_STATUS_AUDIO_OUTPUT = 3U,
  /* Overlay presentation path and geometry: source size, destination size,
   * destination origin, screen size. Firmware that predates this page
   * answers ZZ9K_STATUS_BAD_REQUEST, which is the intended capability gate —
   * a client seeing that reports the presentation path as unavailable rather
   * than failing playback. */
  ZZ9K_MEDIA_STATUS_PRESENTATION = 4U,
  /* Per-stage pipeline timing (U7). Each value packs one stage as
   * (microseconds << 32) | calls, indexed by ZZ9KMediaProfileStage.
   * Firmware without the page answers BAD_REQUEST, so a client reports
   * profiling as unavailable rather than failing. */
  ZZ9K_MEDIA_STATUS_PROFILE = 5U,
  /* Shared-buffer output state (ZZ9K_VIDEO_OUTPUT_SHARED_BUFFER). flags are
   * ZZ9KMediaOutputStatusFlags. value[0] counts the pictures written,
   * value[1] the pictures presented, value[2] is the conversion time of the
   * newest written picture in microseconds and value[3] is the mask of
   * ZZ9KMediaOutputFlags the firmware accepts. An overlay session answers
   * with everything zero. Firmware without the page answers BAD_REQUEST. */
  ZZ9K_MEDIA_STATUS_OUTPUT = 6U,
  /* Subpicture layer state. flags are ZZ9KMediaSubpictureStatusFlags.
   * value[0] = (units received << 32) | units shown. value[1] is the raw PTS
   * of the unit on the last picture, or ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES.
   * value[2] = (layer microseconds << 32) | units dropped, where layer
   * microseconds is the capture plus blend time of the last picture.
   * value[3] is the mask of ZZ9KMediaSubpictureSupport bits this firmware
   * accepts. Firmware without the page answers BAD_REQUEST. */
  ZZ9K_MEDIA_STATUS_SUBPICTURE = 7U
};

/* ZZ9K_MEDIA_STATUS_OUTPUT `flags` bits. PENDING is set between a PRESENT
 * and the moment its picture is complete. SLOT1 says the newest complete
 * picture is in slot 1 (clear: slot 0). COMPLETE is cleared again by
 * OUTPUT_CONFIG: the slots then hold pictures of the old layout. */
enum ZZ9KMediaOutputStatusFlags {
  ZZ9K_MEDIA_OUTPUT_STATUS_CONFIGURED = 1U << 0,
  ZZ9K_MEDIA_OUTPUT_STATUS_COMPLETE = 1U << 1,
  ZZ9K_MEDIA_OUTPUT_STATUS_SLOT1 = 1U << 2,
  ZZ9K_MEDIA_OUTPUT_STATUS_PENDING = 1U << 3
};

/* ZZ9KMediaSessionOutputPayload.flags. The depth field is the number of
 * bits of an INDEX8 or PLANAR picture (0 means 8) and must be 0 for RGB.
 * PLANAR_INTERLEAVED selects the BMF_INTERLEAVED layout. DITHER_ORDERED is
 * a 4x4 Bayer threshold that does not change from picture to picture.
 * DITHER_DIFFUSION (error diffusion) is not implemented: firmware answers
 * ZZ9K_STATUS_UNSUPPORTED and leaves it clear in the mask on the output
 * status page. PALETTE_HOST makes the card read 256 big-endian 0x00RRGGBB
 * words from the named palette buffer at every picture, instead of using
 * the fixed palette of the depth. SCALE_NEAREST selects point sampling; the
 * default is bilinear, and an exact box average on an axis that shrinks by
 * a factor of two or more. */
enum ZZ9KMediaOutputFlags {
  ZZ9K_MEDIA_OUTPUT_DEPTH_MASK = 0x0fU,
  ZZ9K_MEDIA_OUTPUT_PLANAR_INTERLEAVED = 1U << 4,
  ZZ9K_MEDIA_OUTPUT_DITHER_ORDERED = 1U << 5,
  ZZ9K_MEDIA_OUTPUT_DITHER_DIFFUSION = 1U << 6,
  ZZ9K_MEDIA_OUTPUT_PALETTE_HOST = 1U << 7,
  ZZ9K_MEDIA_OUTPUT_SCALE_NEAREST = 1U << 8
};
#define ZZ9K_MEDIA_OUTPUT_DEPTH(n) \
  ((uint32_t)(n) & ZZ9K_MEDIA_OUTPUT_DEPTH_MASK)

/* Limits of a shared-buffer output. */
enum ZZ9KMediaOutputLimits {
  ZZ9K_MEDIA_OUTPUT_MAX_WIDTH = 1920,
  ZZ9K_MEDIA_OUTPUT_MAX_HEIGHT = 1088,
  ZZ9K_MEDIA_OUTPUT_PALETTE_BYTES = 1024
};

/* ZZ9K_OP_MEDIA_SESSION_SUBPICTURE commands. */
enum ZZ9KMediaSubpictureCommand {
  ZZ9K_MEDIA_SUBPICTURE_CMD_CONFIG = 1U,
  ZZ9K_MEDIA_SUBPICTURE_CMD_CLUT = 2U,
  ZZ9K_MEDIA_SUBPICTURE_CMD_HIGHLIGHT = 3U,
  ZZ9K_MEDIA_SUBPICTURE_CMD_UNIT = 4U,
  ZZ9K_MEDIA_SUBPICTURE_CMD_CLEAR = 5U
};

/* CONFIG source. OFF drops all layer state. STREAM is not implemented and
 * answers ZZ9K_STATUS_UNSUPPORTED. */
enum ZZ9KMediaSubpictureSource {
  ZZ9K_MEDIA_SUBPICTURE_SOURCE_OFF = 0U,
  ZZ9K_MEDIA_SUBPICTURE_SOURCE_STREAM = 1U,
  ZZ9K_MEDIA_SUBPICTURE_SOURCE_HOST = 2U
};

/* UNIT format. */
enum ZZ9KMediaSubpictureFormat {
  ZZ9K_MEDIA_SUBPICTURE_FORMAT_DVD_SPU = 1U,
  ZZ9K_MEDIA_SUBPICTURE_FORMAT_INDEX8 = 2U
};

/* CONFIG flags. FORCED_ONLY shows only DVD_SPU units whose display starts
 * with a forced start. HOLD_LAST keeps an unblended copy of the last
 * presented picture for REFRESH. FILTER scales the layer with area averaging
 * instead of nearest pixel; a layer drawn at its own size is unaffected. */
enum ZZ9KMediaSubpictureConfigFlags {
  ZZ9K_MEDIA_SUBPICTURE_FORCED_ONLY = 1U << 0,
  ZZ9K_MEDIA_SUBPICTURE_HOLD_LAST = 1U << 1,
  ZZ9K_MEDIA_SUBPICTURE_FILTER = 1U << 2
};

/* HIGHLIGHT flags: OFF removes the highlight. */
enum ZZ9KMediaSubpictureHighlightFlags {
  ZZ9K_MEDIA_SUBPICTURE_HIGHLIGHT_OFF = 1U << 0
};

/* UNIT flags: REPLACE drops the queued units before this one is queued. */
enum ZZ9KMediaSubpictureUnitFlags {
  ZZ9K_MEDIA_SUBPICTURE_UNIT_REPLACE = 1U << 0
};

/* Subpicture limits. */
enum ZZ9KMediaSubpictureLimits {
  ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX = 65536,
  ZZ9K_MEDIA_SUBPICTURE_SPU_MAX = 65536,
  ZZ9K_MEDIA_SUBPICTURE_CLUT_ENTRIES = 16,
  ZZ9K_MEDIA_SUBPICTURE_INDEX8_PALETTE_BYTES = 1024
};

/* Subpicture PTS values: ALL_ONES is the "next picture" / "until replaced"
 * sentinel, MASK keeps the 33 bits of a stream PTS. */
#define ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES 0xffffffffffffffffULL
#define ZZ9K_MEDIA_SUBPICTURE_PTS_MASK 0x1ffffffffULL

/* ZZ9K_MEDIA_STATUS_SUBPICTURE `flags` bits. CONFIGURED: a CONFIG with a
 * source is active. SHOWING: the last picture carried the layer (written by
 * the core that blends, so it is authoritative where the reply flag is a
 * prediction). HIGHLIGHT: the last picture carried a highlight. HELD_COPY:
 * a HOLD_LAST copy exists. NOT_DRAWN: the output cannot draw the layer (the
 * overlay's software compositor). NOMEM: a held copy or decode cache could
 * not be allocated.
 * PTS_UNKNOWN: the card has no raw PTS for the last picture. */
enum ZZ9KMediaSubpictureStatusFlags {
  ZZ9K_MEDIA_SUBPICTURE_STATUS_CONFIGURED = 1U << 0,
  ZZ9K_MEDIA_SUBPICTURE_STATUS_SHOWING = 1U << 1,
  ZZ9K_MEDIA_SUBPICTURE_STATUS_HIGHLIGHT = 1U << 2,
  ZZ9K_MEDIA_SUBPICTURE_STATUS_HELD_COPY = 1U << 3,
  ZZ9K_MEDIA_SUBPICTURE_STATUS_NOT_DRAWN = 1U << 4,
  ZZ9K_MEDIA_SUBPICTURE_STATUS_NOMEM = 1U << 5,
  ZZ9K_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN = 1U << 6
};

/* Bits of ZZ9K_MEDIA_STATUS_SUBPICTURE value[3]: sources in bits 0-1 (STREAM,
 * HOST), formats in bits 8-9 (DVD_SPU, INDEX8), CONFIG flags in bits 16-18
 * (FORCED_ONLY, HOLD_LAST, FILTER). */
enum ZZ9KMediaSubpictureSupport {
  ZZ9K_MEDIA_SUBPICTURE_SUPPORT_SOURCE_STREAM = 1U << 0,
  ZZ9K_MEDIA_SUBPICTURE_SUPPORT_SOURCE_HOST = 1U << 1,
  ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORMAT_DVD_SPU = 1U << 8,
  ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8 = 1U << 9,
  ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FORCED_ONLY = 1U << 16,
  ZZ9K_MEDIA_SUBPICTURE_SUPPORT_HOLD_LAST = 1U << 17,
  ZZ9K_MEDIA_SUBPICTURE_SUPPORT_FILTER = 1U << 18
};

enum ZZ9KMediaProfileStage {
  ZZ9K_MEDIA_PROFILE_VIDEO_DECODE = 0,
  ZZ9K_MEDIA_PROFILE_YUY2_PACK = 1,
  ZZ9K_MEDIA_PROFILE_PRESENT = 2,
  ZZ9K_MEDIA_PROFILE_AUDIO_DECODE = 3,
  ZZ9K_MEDIA_PROFILE_STAGES = 4
};

/* Profile-page flags: names the live YUY2 pack kernel, so a before/after
 * comparison states what it measured rather than assuming. */
enum ZZ9KMediaProfileFlags {
  ZZ9K_MEDIA_PROFILE_FLAG_NEON_PACK = 1U << 0
};

#define ZZ9K_MEDIA_PROFILE_US(v) ((uint32_t)((v) >> 32))
#define ZZ9K_MEDIA_PROFILE_CALLS(v) ((uint32_t)((v) & 0xffffffffU))

/* ZZ9K_MEDIA_STATUS_PRESENTATION `flags` bits. NATIVE distinguishes the FPGA
 * overlay plane from the card-local ARM shadow compositor; OWNED says the
 * queried session is the one feeding that overlay. */
enum ZZ9KMediaPresentFlags {
  ZZ9K_MEDIA_PRESENT_CONFIGURED = 1U << 0,
  ZZ9K_MEDIA_PRESENT_ACTIVE = 1U << 1,
  ZZ9K_MEDIA_PRESENT_NATIVE = 1U << 2,
  ZZ9K_MEDIA_PRESENT_OWNED = 1U << 3
};

/* Each presentation value carries two 16-bit halves: width/height, or x/y.
 * Signed coordinates travel as their two's-complement 16-bit pattern.
 * Mirrored as SDK_MEDIA_PACK_PAIR in the firmware. */
#define ZZ9K_MEDIA_PACK_PAIR(hi, lo) \
  (((uint64_t)(uint16_t)(hi) << 16) | (uint64_t)(uint16_t)(lo))
#define ZZ9K_MEDIA_PAIR_HI(v) ((uint16_t)(((v) >> 16) & 0xffffU))
#define ZZ9K_MEDIA_PAIR_LO(v) ((uint16_t)((v) & 0xffffU))
#define ZZ9K_MEDIA_PAIR_HI_S(v) ((int16_t)ZZ9K_MEDIA_PAIR_HI(v))
#define ZZ9K_MEDIA_PAIR_LO_S(v) ((int16_t)ZZ9K_MEDIA_PAIR_LO(v))

enum ZZ9KCryptoHashAlgorithm {
  ZZ9K_CRYPTO_HASH_NONE = 0,
  ZZ9K_CRYPTO_HASH_SHA1 = 1,
  ZZ9K_CRYPTO_HASH_SHA256 = 2,
  ZZ9K_CRYPTO_HASH_SHA384 = 3,
  ZZ9K_CRYPTO_HASH_SHA512 = 4,
  ZZ9K_CRYPTO_HASH_BLAKE2S = 5,
  ZZ9K_CRYPTO_HASH_POLY1305 = 6
};

enum ZZ9KCryptoHashFlags {
  ZZ9K_CRYPTO_HASH_FLAG_HMAC = 1U << 0
};

enum ZZ9KCryptoStreamAlgorithm {
  ZZ9K_CRYPTO_STREAM_NONE = 0,
  ZZ9K_CRYPTO_STREAM_CHACHA20 = 1
};

enum ZZ9KCryptoAeadAlgorithm {
  ZZ9K_CRYPTO_AEAD_NONE = 0,
  ZZ9K_CRYPTO_AEAD_CHACHA20_POLY1305 = 1,
  ZZ9K_CRYPTO_AEAD_AES128_GCM = 2,
  ZZ9K_CRYPTO_AEAD_AES256_GCM = 3
};

typedef enum ZZ9KCryptoKxAlgorithm {
  ZZ9K_CRYPTO_KX_NONE    = 0,
  ZZ9K_CRYPTO_KX_X25519  = 1U,
  ZZ9K_CRYPTO_KX_P256    = 2U
} ZZ9KCryptoKxAlgorithm;

/* KX descriptor flags. KEYGEN turns a P-256 KX request into a base-point
 * multiply: `scalar` is the private key, `point` is unused, and `dst` receives
 * the full uncompressed public point (ZZ9K_CRYPTO_P256_POINT_BYTES). Firmware
 * that predates the keygen primitive rejects a non-zero flags word with
 * UNSUPPORTED, so callers must gate on ZZ9K_SERVICE_FLAG_CRYPTO_P256_KEYGEN. */
#define ZZ9K_CRYPTO_KX_FLAG_KEYGEN 1U

typedef enum ZZ9KCryptoVerifyAlgorithm {
  ZZ9K_CRYPTO_VERIFY_NONE                     = 0,
  ZZ9K_CRYPTO_VERIFY_ECDSA_P256_SHA256        = 1U,
  ZZ9K_CRYPTO_VERIFY_RSA_PKCS1_2048_SHA256    = 2U
} ZZ9KCryptoVerifyAlgorithm;

#define ZZ9K_CRYPTO_X25519_KEY_BYTES    32U
#define ZZ9K_CRYPTO_X25519_SHARED_BYTES 32U

/* Largest modulus (and so base and result) and exponent ZZ9K_OP_CRYPTO_MODPOW
 * takes, in bytes: 4096 bits. */
#define ZZ9K_CRYPTO_MODPOW_MAX_BYTES 512U

/* P-256 public point is the uncompressed SEC1 form: 0x04 || X(32) || Y(32). */
#define ZZ9K_CRYPTO_P256_POINT_BYTES   65U
#define ZZ9K_CRYPTO_P256_PRIVATE_BYTES 32U
#define ZZ9K_CRYPTO_P256_SHARED_BYTES  32U

/* AES-GCM (reuses the AEAD op): 96-bit nonce, 128-bit tag, key 16 or 32. */
#define ZZ9K_CRYPTO_AES128_KEY_BYTES    16U
#define ZZ9K_CRYPTO_AES256_KEY_BYTES    32U
#define ZZ9K_CRYPTO_AES_GCM_NONCE_BYTES 12U
#define ZZ9K_CRYPTO_AES_GCM_TAG_BYTES   16U

/* The AEAD payload has no algorithm field, so the AEAD algorithm is carried in
 * the flags field at bits 8-15. A zero algorithm nibble means the legacy
 * default, ChaCha20-Poly1305, so existing callers stay byte-compatible. */
enum ZZ9KCryptoAeadFlags {
  ZZ9K_CRYPTO_AEAD_FLAG_DECRYPT = 1U << 0,
  ZZ9K_CRYPTO_AEAD_ALG_SHIFT = 8,
  ZZ9K_CRYPTO_AEAD_ALG_MASK = 0xFFU << 8
};

/* Encode/decode the AEAD algorithm in the flags field. */
#define ZZ9K_CRYPTO_AEAD_FLAG_ALG(alg) \
  (((uint32_t)(alg) << ZZ9K_CRYPTO_AEAD_ALG_SHIFT) & ZZ9K_CRYPTO_AEAD_ALG_MASK)
#define ZZ9K_CRYPTO_AEAD_FLAG_GET_ALG(flags) \
  (((flags) & ZZ9K_CRYPTO_AEAD_ALG_MASK) >> ZZ9K_CRYPTO_AEAD_ALG_SHIFT)

enum ZZ9KCompressionAlgorithm {
  ZZ9K_COMPRESSION_NONE = 0,
  ZZ9K_COMPRESSION_DEFLATE_RAW = 1,
  ZZ9K_COMPRESSION_ZLIB = 2,
  ZZ9K_COMPRESSION_GZIP = 3,
  ZZ9K_COMPRESSION_LZ4_BLOCK = 4,
  ZZ9K_COMPRESSION_LZMA_ALONE = 5,
  ZZ9K_COMPRESSION_LZMA2 = 6,
  ZZ9K_COMPRESSION_LH1 = 7,
  ZZ9K_COMPRESSION_LH5 = 8,
  ZZ9K_COMPRESSION_LH6 = 9,
  ZZ9K_COMPRESSION_LH7 = 10
};

enum ZZ9KDecompressFlags {
  ZZ9K_DECOMPRESS_FLAG_EXPECT_END = 1U << 0,
  ZZ9K_DECOMPRESS_FLAG_FEED_INPUT = 1U << 1
};

enum ZZ9KDecompressStreamFeedFlags {
  ZZ9K_DECOMPRESS_STREAM_FEED_EOF = 1U << 0
};

enum ZZ9KDecompressResultFlags {
  ZZ9K_DECOMPRESS_RESULT_STREAM_END = 1U << 0,
  ZZ9K_DECOMPRESS_RESULT_CHECKSUM_VALID = 1U << 1,
  ZZ9K_DECOMPRESS_RESULT_NEED_INPUT = 1U << 2
};

#ifdef __cplusplus
}
#endif

#endif /* ZZ9K_ABI_H */
