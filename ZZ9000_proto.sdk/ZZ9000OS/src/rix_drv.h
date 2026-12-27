/*
 * RasterIX EF FIFO transport driver for ZZ9000.
 * The command path follows librixgpu's bounded AXI-stream packets.  The
 * original chunk/fence discipline is 0BSD; this driver is GPL-3.0-or-later.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef RIX_DRV_H
#define RIX_DRV_H

#include <stddef.h>
#include <stdint.h>

#define RIX_DRV_IDENTITY_VALUE 0x52495831U
#define RIX_DRV_VERSION_VALUE  0x00020000U
#define RIX_DRV_VERSION_BUSY_CYCLES 0x00020001U

#define RIX_DRV_CSR_IDENTITY     0x00U
#define RIX_DRV_CSR_VERSION      0x04U
#define RIX_DRV_CSR_CONTROL      0x08U
#define RIX_DRV_CSR_STATUS       0x0cU
#define RIX_DRV_CSR_DBG_STREAM   0x10U
#define RIX_DRV_CSR_DBG_RESPONSE 0x14U
/* Available with CSR ABI 2.1 and newer; counts non-idle RasterIX cycles. */
#define RIX_DRV_CSR_DBG_BUSY_CYCLES 0x18U
#define RIX_DRV_CSR_DBG_AW       0x38U
#define RIX_DRV_CSR_DBG_W        0x3cU
#define RIX_DRV_CSR_DBG_B        0x40U
#define RIX_DRV_CSR_DBG_AR       0x44U
#define RIX_DRV_CSR_DBG_R        0x48U
#define RIX_DRV_CSR_DBG_LAST_AR  0x4cU
#define RIX_DRV_CSR_DBG_LAST_ARID 0x50U
/* Exact STN1 reports the EF 4-bit masked stencil path; unmapped reads zero. */
#define RIX_DRV_CSR_STENCIL_CAP  0x54U
#define RIX_DRV_STENCIL_CAP_VALUE 0x53544e31U
/* Read-only TEXTURE capability word; unmapped reads zero.  Bit 0 (WRAP) says
 * the TMU0 texture register honours the mirror and border bits.  An image
 * without it ignores them and would sample repeat or edge instead.  Bit 1
 * (LOD) says render-config register 19 sets the TMU0 level clamps and LOD
 * bias; an image without it has only 19 registers (0 to 18).  Bit 2
 * (COMBINE) says DOT3 rounds once, as GL computes it, and render-config
 * register 21 holds the combine3 functions and ZERO sources; an image without
 * it rounds every DOT3 product and has no register 21.  Bit 3 (TRILINEAR)
 * says bit 30 of register 19 samples two mip levels and mixes them by the
 * fraction of the level; an image without it chooses one level.  Bit 4
 * (TEXEL_LA) says pixel format 3 is LA88 (luminance in the high byte, alpha
 * in the low byte).  Bit 5 (BLEND_EQUATION) is not a texture capability: it
 * says bits 11:9 of the FEATURE_ENABLE register select the blend equation
 * (RIX_FEATURE_BLEND_EQUATION_*); an image without it always adds.  Bit 6
 * (COLOR_MASK) says the colour mask keeps red, green and blue one by one:
 * the fragment pipeline reads the destination and writes the whole pixel.
 * An image without it masks whole bytes of the RGB565 pixel, which is exact
 * only for all of red, green and blue or none of them. */
#define RIX_DRV_CSR_TEXTURE_CAP  0x58U
#define RIX_DRV_TEXTURE_CAP_WRAP 0x00000001U
#define RIX_DRV_TEXTURE_CAP_LOD  0x00000002U
#define RIX_DRV_TEXTURE_CAP_COMBINE 0x00000004U
#define RIX_DRV_TEXTURE_CAP_TRILINEAR 0x00000008U
#define RIX_DRV_TEXTURE_CAP_TEXEL_LA 0x00000010U
#define RIX_DRV_TEXTURE_CAP_BLEND_EQUATION 0x00000020U
#define RIX_DRV_TEXTURE_CAP_COLOR_MASK 0x00000040U

/* FIFO offsets are relative to the AXI4-Lite register window (0x83c70000).
 * TDFD is on the core's AXI4 data interface (PG080 C_DATA_INTERFACE_TYPE=1:
 * TDFD at C_AXI4_BASEADDR + 0x0000), whose 64 KiB window the block design
 * places directly above the register window.  The core decodes TDFD by an
 * exact AWADDR == C_AXI4_BASEADDR compare, so every single write and every
 * INCR burst MUST start at this offset; a burst then covers up to 4 KiB. */
#define RIX_DRV_FIFO_ISR         0x00U
#define RIX_DRV_FIFO_IER         0x04U
#define RIX_DRV_FIFO_TDFR        0x08U
#define RIX_DRV_FIFO_TDFV        0x0cU
#define RIX_DRV_FIFO_TLF         0x14U
#define RIX_DRV_FIFO_TDFD        0x10000U
#define RIX_DRV_FIFO_RESET_KEY   0xa5U
/* The 512-word FIFO's established packet size.  Keep it for old bitstreams,
 * whose full vacancy is 508 words, while newer FIFOs advertise their size
 * through TDFV after reset. */
#define RIX_DRV_FIFO_PACKET_WORDS 248U
#define RIX_DRV_FIFO_MAX_PACKET_WORDS 4090U
#define RIX_DRV_FIFO_LEGACY_VACANCY 508U

/* PG080 ISR bits.  A TLF value that differs from the bytes written to TDFD
 * since the last accepted TLF is dropped and sets TSE; the staged words then
 * never reach the stream, and every later TLF mismatches too. */
#define RIX_DRV_FIFO_ISR_TPOE    (1U << 28)
#define RIX_DRV_FIFO_ISR_TSE     (1U << 25)
#define RIX_DRV_FIFO_ISR_ERRORS  (RIX_DRV_FIFO_ISR_TPOE | RIX_DRV_FIFO_ISR_TSE)

/* FrameStreamingCore MEM -> ST1 envelopes.  Its linear reader always issues
 * complete 64-byte bursts, so every list address and byte count must share
 * that alignment.  Lists are fetched in 16 KiB envelopes, cut without regard
 * to command boundaries (the parser carries a command across envelopes). */
#define RIX_DRV_MEMFETCH_ENVELOPE 0xb0000000U
#define RIX_DRV_MEMFETCH_ALIGN_BYTES 64U
#define RIX_DRV_MEMFETCH_CHUNK_BYTES 0x00004000U
#define RIX_DRV_MEMFETCH_CHUNK_WORDS \
    (RIX_DRV_MEMFETCH_CHUNK_BYTES / sizeof(uint32_t))

#define RIX_DRV_CONTROL_ENABLE     (1U << 0)
#define RIX_DRV_CONTROL_SOFT_RESET (1U << 1)
#define RIX_DRV_CONTROL_COLOR_SWAP (1U << 2)

#define RIX_DRV_STATUS_IDLE        (1U << 1)
#define RIX_DRV_STATUS_BUSY        (1U << 2)
#define RIX_DRV_STATUS_STALL       (1U << 4)
#define RIX_DRV_STATUS_READS(s)    (((s) >> 16) & 0xffU)

enum rix_drv_result {
    RIX_DRV_OK = 0,
    RIX_DRV_UNAVAILABLE = -1,
    RIX_DRV_BAD_ARGUMENT = -2,
    RIX_DRV_TIMEOUT = -3,
    RIX_DRV_ERROR = -4
};

typedef uint32_t (*rix_drv_read_fn)(void *context, uint32_t offset);
typedef void (*rix_drv_write_fn)(void *context, uint32_t offset,
                                 uint32_t value);
typedef void (*rix_drv_cache_clean_fn)(void *context, uintptr_t address,
                                       size_t bytes);
typedef void (*rix_drv_fifo_words_fn)(void *context, const uint32_t *words,
                                      uint32_t count);
typedef void (*rix_drv_barrier_fn)(void *context);
typedef int (*rix_drv_dma_stream_fn)(void *context, uintptr_t source,
                                     uint32_t words, uint32_t burst_words);

/* Asynchronous DMA transport: start launches the transfer and returns once
 * the channel is running; retire waits for it to finish and proves the
 * byte count.  With only these, one transfer is in flight at a time and the
 * caller defers the packet boundary (TLF) until retire. */
typedef int (*rix_drv_dma_start_async_fn)(void *context, uintptr_t source,
                                          uint32_t words, uint32_t burst_words);
typedef int (*rix_drv_dma_retire_fn)(void *context);
/* One nonblocking PL330 channel-state observation. */
typedef int (*rix_drv_dma_complete_fn)(void *context);
/* Attempts one launch handshake observation; does not wait for DMAGO. */
typedef int (*rix_drv_dma_start_nonblocking_fn)(void *context, uintptr_t source,
                                                 uint32_t words, uint32_t burst_words);
/* Verifies that the channel was claimed before FIFO data is admitted. */
typedef int (*rix_drv_dma_ready_fn)(void *context);
/* Advances an in-flight DMA abort through launch completion and quiescence. */
typedef int (*rix_drv_dma_abort_fn)(void *context);

enum rix_drv_dma_state {
    RIX_DRV_DMA_PENDING = 0,
    RIX_DRV_DMA_COMPLETE = 1,
    RIX_DRV_DMA_ERROR = -1
};

enum rix_drv_submit_mode {
    RIX_DRV_SUBMIT_INLINE = 0,
    RIX_DRV_SUBMIT_MEMFETCH = 1
};

/* The caller must set hardware_present from its build-time capability gate.
 * When it is zero, rix_drv_init() does not access the CSR window. */
struct rix_drv_config {
    void *context;
    rix_drv_read_fn read;
    rix_drv_write_fn write;
    rix_drv_read_fn fifo_read;
    rix_drv_write_fn fifo_write;
    rix_drv_fifo_words_fn fifo_write_words;
    rix_drv_barrier_fn fifo_drain;
    rix_drv_cache_clean_fn clean_dcache;
    rix_drv_dma_stream_fn dma_stream;
    rix_drv_dma_start_async_fn dma_start_async;
    rix_drv_dma_retire_fn dma_retire;
    rix_drv_dma_complete_fn dma_complete;
    rix_drv_dma_start_nonblocking_fn dma_start_nonblocking;
    rix_drv_dma_ready_fn dma_ready;
    rix_drv_dma_abort_fn dma_abort;
    uint8_t submit_mode;
    int hardware_present;
};

struct rix_drv {
    void *context;
    rix_drv_read_fn read;
    rix_drv_write_fn write;
    rix_drv_read_fn fifo_read;
    rix_drv_write_fn fifo_write;
    rix_drv_fifo_words_fn fifo_write_words;
    rix_drv_barrier_fn fifo_drain;
    rix_drv_cache_clean_fn clean_dcache;
    rix_drv_dma_stream_fn dma_stream;
    rix_drv_dma_start_async_fn dma_start_async;
    rix_drv_dma_retire_fn dma_retire;
    rix_drv_dma_complete_fn dma_complete;
    rix_drv_dma_start_nonblocking_fn dma_start_nonblocking;
    rix_drv_dma_ready_fn dma_ready;
    rix_drv_dma_abort_fn dma_abort;
    /* DMA transfer launched whose payload is in the FIFO but whose packet
     * boundary (TLF) is not written yet: retired before the next packet's
     * boundary so the parser still sees packets in order. */
    uint32_t pending_bytes;
    int pending_dma;
    uint32_t last_status;
    /* FIFO ISR after a rejected packet commit, else zero. */
    uint32_t last_error_status;
    /* Source address of the rejected packet, else zero. */
    uint32_t last_error_address;
    uint32_t submitted_target;
    /* Transport record of the last packet started, for diagnostics. */
    uint32_t last_packet_bytes;
    uint32_t packets;
    uint32_t dma_packets;
    int last_packet_dma;
    /* Set after the first DDR envelope reaches the FIFO. A later error cannot
     * revoke RasterIX's read of that source list. */
    uint8_t memfetch_committed;
    /* Monotonic count of DDR envelopes accepted by TLF. The ISR reports
     * acceptance errors after that boundary, so callers use this to retain
     * ownership even when a feed step returns ERROR. */
    uint32_t memfetch_commit_count;
    /* Payload words per synchronous packet and usable FIFO capacity sampled
     * from TDFV after the FIFO reset. */
    uint32_t packet_words;
    uint32_t fifo_capacity;
    uint8_t submit_mode;
    /* Lower bound of free FIFO words: read from TDFV, decremented by every
     * staged word, re-read only when it cannot hold the next packet. */
    uint32_t fifo_vacancy_estimate;
    /* Device accesses (CSR/FIFO reads, DMA status observations) made by
     * this driver; feed telemetry samples it per step. */
    uint32_t device_reads;
    int available;
    int enabled;
    uint8_t color_byte_swap;
    /* Cached by rix_drv_init(): 4 for STN1, otherwise 0. */
    uint8_t stencil_bits;
    /* Cached by rix_drv_init(): the TEXTURE capability word, 0 when unmapped. */
    uint32_t texture_cap;
};

#define RIX_DRV_FEED_MAX_WORDS 1024U

enum rix_drv_feed_source {
    RIX_DRV_FEED_SOURCE_SVC = 0U,
    RIX_DRV_FEED_SOURCE_SCHEDULER,
    RIX_DRV_FEED_SOURCE_PARKED,
    RIX_DRV_FEED_SOURCE_SWAP,
    RIX_DRV_FEED_SOURCE_COUNT
};

enum rix_drv_feed_result {
    RIX_DRV_FEED_ERROR = RIX_DRV_ERROR,
    RIX_DRV_FEED_BLOCKED = 0,
    RIX_DRV_FEED_PROGRESS = 1,
    RIX_DRV_FEED_DONE = 2
};

/* Opt-in single-flight feed state.  The buffer remains owned by the caller
 * until this state reaches DONE or is reset after hardware recovery. */
struct rix_drv_feed {
    const uint32_t *commands;
    uintptr_t command_address;
    uint32_t command_words;
    uint32_t command_offset;
    uint32_t staged_bytes;
    uint32_t source;
    int pending_dma;
    int pending_launch;
    int active;
};

int rix_drv_init(struct rix_drv *driver, const struct rix_drv_config *config);
int rix_drv_enable(struct rix_drv *driver);
/* Change the DDR colour layout only after the backend has drained. */
int rix_drv_set_color_byte_swap(struct rix_drv *driver, int enabled);
/* Submits parser words inline or by bounded DDR fetch. `command_address` is
 * the physical DDR source; clean_dcache publishes a cached source at seal. */
int rix_drv_submit(struct rix_drv *driver, const uint32_t *commands,
                   uintptr_t command_address, uint32_t command_words,
                   uint32_t timeout);
int rix_drv_feed_begin(struct rix_drv_feed *feed, const uint32_t *commands,
                       uintptr_t command_address, uint32_t command_words,
                       uint32_t source);
/* Does at most one nonblocking DMA/FIFO step or one two-word DDR envelope. */
int rix_drv_try_feed(struct rix_drv *driver, struct rix_drv_feed *feed);
/* Quiesces pending DMA before resetting the FIFO and clearing the feed.  In
 * memfetch mode an envelope cannot be recalled: it finishes pushing the list
 * (BLOCKED until done) and the caller must wait for the list's fence and
 * idle before reusing its memory. */
int rix_drv_feed_abort(struct rix_drv *driver, struct rix_drv_feed *feed);
/* Reset only after the caller has quiesced DMA and reset the FIFO hardware. */
void rix_drv_feed_reset(struct rix_drv_feed *feed);
/* Waits for the renderer to become idle after a pixel fence has passed. */
/* Liveness: the hook runs for every list or envelope RasterIX accepts, and
 * wherever a long loop of the backend calls rix_drv_progress(). */
void rix_drv_set_progress_hook(void (*hook)(void));
void rix_drv_progress(void);
int rix_drv_poll(struct rix_drv *driver, uint32_t timeout);
int rix_drv_recover(struct rix_drv *driver, uint32_t timeout, int soft_reset);
int rix_drv_disable(struct rix_drv *driver, uint32_t timeout);

#endif /* RIX_DRV_H */
