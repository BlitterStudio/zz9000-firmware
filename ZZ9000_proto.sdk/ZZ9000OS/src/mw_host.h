/*
 * ZZ9000 MiniGL Wire Protocol v9 Host Interface
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef MW_HOST_H
#define MW_HOST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mw_ctx mw_ctx;

/* Allocates a new renderer context (NULL on failure). */
mw_ctx  *mw_host_create(uint32_t width, uint32_t height);
/* Firmware service variant with a stable card-pool owner.  rix_async selects
 * the asynchronous RasterIX feed ring for this context only. */
mw_ctx  *mw_host_create_owned(uint32_t width, uint32_t height, uint32_t owner,
                              int rix_async);
/* The context whose RasterIX platform is registered with the raster service
 * (NULL when none): its ring entries are the outstanding work. */
const mw_ctx *mw_host_rix_platform_context(void);
/* Binds two or three physical RGB565 P96 targets (spare == 0 for two).
 * CPU fallbacks move the current target to its private colour buffer. */
int mw_host_bind_direct_rgb565(mw_ctx *c, uint32_t front, uint32_t back,
                               uint32_t spare, uint32_t bytes);

/* Submits a wire-v9 command packet.
 * Status: 0 ok, 0xfffffffe INVALID, 0xfffffffd CAPACITY,
 *         0xfffffffc LOST, 0xfffffffb FAILED. */
uint32_t mw_host_submit(mw_ctx *c, const uint8_t *packet, uint32_t bytes);
/*
 * Submits a packet emitted by the linked ARM MiniGL front end.  It retains
 * header and command framing checks but skips the wire payload validation
 * required for 68k-owned transport memory.
 */
uint32_t mw_host_submit_trusted(mw_ctx *c, const uint8_t *packet, uint32_t bytes);
/* As mw_host_submit(), also returns the command that failed execution or
 * validation (zero only when framing fails before an opcode is available). */
uint32_t mw_host_submit_report(mw_ctx *c, const uint8_t *packet, uint32_t bytes,
                               uint32_t *failed_opcode);

/* Executes a synchronous request. */
uint32_t mw_host_request(mw_ctx *c, const uint8_t *request, uint32_t bytes,
                         uint8_t *reply, uint32_t reply_capacity, uint32_t *reply_bytes);
/* Executes MW_TEXTURE_SPAN. `span` is the source, which the caller has checked
 * against the card memory the transport may read; mw_host_request refuses the
 * id, so no other buffer is ever taken for a source. */
uint32_t mw_host_texture_span(mw_ctx *c, const uint8_t *request, uint32_t bytes,
                              const uint8_t *span, uint32_t span_bytes);
/* Configures the board-relative VRAM mapping used by MW_PRESENT_SPAN. On
 * hardware base is NULL and the fixed ARM mapping is used; host tests pass
 * their in-memory board aperture. */
void mw_host_set_present_vram(uint8_t *base, uint32_t limit_arm);
/* Executes a capability-gated direct-card presentation embedded in a packet. */
uint32_t mw_host_present_span(mw_ctx *c, const uint8_t *payload, uint32_t bytes);

/* The ring service's mw_host_submit_report(): an eligible MW_PRESENT_SPAN
 * carrying MW_PRESENT_SPAN_DEFER is copied and left pending instead of run.
 * Anything that could tell the difference runs it first: a later command of
 * the context that is not on the short list in mw_ctx.c, another context
 * taking the rasterizer, and destroy. */
uint32_t mw_host_submit_ring(mw_ctx *c, const uint8_t *packet, uint32_t bytes,
                             uint32_t *failed_opcode);
/* Runs the pending present, if there is one; a failure is its context's GL
 * error. */
void mw_host_present_complete(void);
/* Forgets it without writing card memory: reset, transport teardown and a
 * stopped engine. */
void mw_host_present_drop(void);
int mw_host_present_pending(void);

/* Reads back latest presented frame as top-row-first RGBA8. */
uint32_t mw_host_readback_rgba8(mw_ctx *c, uint8_t *out, uint32_t capacity);
/* Reads rows [first_row, first_row + row_count) of the latest frame as
 * top-row-first RGBA8. */
uint32_t mw_host_readback_latest_rows(mw_ctx *c, uint8_t *out,
                                      uint32_t capacity, uint32_t first_row,
                                      uint32_t row_count);

/* Destroys renderer context and frees allocated memory. */
void     mw_host_destroy(mw_ctx *c);

#ifdef __cplusplus
}
#endif

#endif /* MW_HOST_H */
