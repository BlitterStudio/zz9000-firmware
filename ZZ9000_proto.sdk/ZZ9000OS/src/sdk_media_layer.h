/*
 * Core-0 manager of a media session's subpicture layer. It owns the layer
 * state (queued units, CLUT and highlight timelines, the partial unit being
 * received, counters), the card-pool blocks behind it and the wire rules of
 * the SUBPICTURE commands. The pure engine in sdk_media_subpicture.c does the
 * parsing and the timeline arithmetic; this file adds ownership and memory.
 *
 * Everything here runs on core 0. The state is a single static instance
 * outside the coherent media session struct and belongs to one session at a
 * time: a command that names another session first throws the old state away.
 *
 * Command words are the ten argument words of the SUBPICTURE payload, already
 * decoded from big-endian. Buffer-backed commands (CLUT, UNIT) get the bytes
 * the words point at as a pointer the caller resolved and invalidated.
 *
 * Memory: every block belongs to one card-pool owner, SDK_MEDIA_LAYER_OWNER,
 * and is allocated on core 0 only. A unit block holds the unit as sent (the
 * SPU bytes, or the INDEX8 bitmap followed by its palette). The map-cache
 * block belongs to core 1: it decodes display states into it. The held block
 * holds the unblended copy of the last presented picture that REFRESH shows
 * again; core 1 writes it. Pool blocks are whole 64 KiB pages.
 *
 * Per picture: PRESENT and REFRESH resolve what the picture shows into a
 * private pending copy (no side effects), core 0 commits that copy into a
 * snapshot core 1 reads just before it queues the job, and only after the
 * job is queued are the all-ones latches consumed. A block the pending copy
 * or an in-flight snapshot names is not freed until the job retires.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SDK_MEDIA_LAYER_H
#define SDK_MEDIA_LAYER_H

#include <stdint.h>

#include "card_pool.h"
#include "sdk_media_subpicture.h"
#include "sdk_video_backend.h"

/* Card-pool owner instance of the layer: the MEDIA class instances 0xfffffe
 * (shared core-1 decode heap), 0xfffffd (core-0 audio ring decoders) and
 * 0xfffffc (shared) are taken, and video sessions and app decoders sit far
 * below this one. */
#define SDK_MEDIA_LAYER_INSTANCE 0x00FFFFFBU
#define SDK_MEDIA_LAYER_OWNER \
	CARD_POOL_OWNER(CARD_POOL_CLASS_MEDIA, SDK_MEDIA_LAYER_INSTANCE)

#define SDK_MEDIA_LAYER_MAX_UNITS SDK_SUBPIC_MAX_UNITS

/* Map-cache block layout. The 2-bit map of a 720x576 display area comes
 * first; the per-row extents follow at SDK_MEDIA_LAYER_ROWS_OFFSET and hold
 * the larger of 576 and the raster height entries, so an INDEX8 unit that
 * fills a tall raster fits too. A DVD state uses the map and the extents, an
 * INDEX8 unit only the extents. */
#define SDK_MEDIA_LAYER_MAP_BYTES \
	(((SDK_SUBPIC_DVD_MAX_WIDTH + 3U) / 4U) * SDK_SUBPIC_DVD_MAX_HEIGHT)
#define SDK_MEDIA_LAYER_ROWS_OFFSET SDK_MEDIA_LAYER_MAP_BYTES

/* ---- the snapshot core 1 reads ---------------------------------------- */

/* Snapshot flags. A snapshot without VALID belongs to a session with no
 * layer: core 1 reads nothing else and does no layer work. */
#define SDK_MEDIA_LAYER_SNAP_VALID 0x01U
#define SDK_MEDIA_LAYER_SNAP_UNIT 0x02U       /* a unit is selected and drawable */
#define SDK_MEDIA_LAYER_SNAP_HIGHLIGHT 0x04U  /* the highlight applies */
#define SDK_MEDIA_LAYER_SNAP_CAPTURE 0x08U    /* copy the decoder picture to the held block */
#define SDK_MEDIA_LAYER_SNAP_HELD_SOURCE 0x10U /* build the picture from the held block */
#define SDK_MEDIA_LAYER_SNAP_CLOCK 0x20U      /* `pts` is the picture's raw PTS */
#define SDK_MEDIA_LAYER_SNAP_UNIT_START 0x40U /* `unit_start` is known */
#define SDK_MEDIA_LAYER_SNAP_FILTER 0x80U     /* scale the layer by area averaging */

/* What core 1 needs to draw one picture. Core 0 writes it into the coherent
 * media session struct before it queues the job and does not touch it again
 * until the job retires. Addresses are zero when the snapshot does not use
 * the block. For a DVD unit, `state` is the selected display state and
 * `clut` the colour table sdk_subpic_blend_init takes; for INDEX8 the palette
 * is the last SDK_SUBPIC_INDEX8_PALETTE_BYTES of the unit block. The held
 * block is tightly packed planar 4:2:0 (see sdk_media_layer_held_bytes). */
struct SDKMediaLayerSnapshot {
	uint32_t flags;
	uint32_t unit_serial;  /* key of the map cache, with state_index */
	uint32_t unit_addr;    /* unit block, `unit_length` bytes */
	uint32_t unit_length;
	uint32_t state_index;
	uint32_t map_addr;     /* map-cache block */
	uint32_t map_bytes;
	uint32_t held_addr;    /* held block, `held_bytes` bytes */
	uint32_t held_bytes;
	uint16_t raster_w;
	uint16_t raster_h;
	uint16_t held_w;       /* picture size the held block was sized for */
	uint16_t held_h;
	uint8_t format;        /* SDK_SUBPIC_FORMAT_* of the unit */
	uint8_t reserved[3];
	uint64_t pts;          /* raw PTS of the picture (CLOCK) */
	uint64_t unit_start;   /* effective raw start of the unit (UNIT_START) */
	struct SDKSubpicState state;
	struct SDKSubpicColor clut[16];
	struct SDKSubpicHighlight highlight;
};

/* Bytes of the held block for a picture of w x h: the Y plane (w x h), then
 * the Cb and Cr planes, each ((w + 1) / 2) x ((h + 1) / 2), no padding.
 * Zero for a zero size. */
uint32_t sdk_media_layer_held_bytes(uint32_t w, uint32_t h);

/* What core 1 reports back after it drew (or could not draw) a picture. */
#define SDK_MEDIA_LAYER_SHOWN_UNIT 0x01U
#define SDK_MEDIA_LAYER_SHOWN_HIGHLIGHT 0x02U
#define SDK_MEDIA_LAYER_SHOWN_NOT_DRAWN 0x04U /* software compositor */

/* ---- reading a snapshot (core 1) --------------------------------------- */

/* The decoded surface of the display state the snapshot selects. Decodes it
 * into the snapshot's map block unless that unit and state are the ones last
 * decoded, flushing what it wrote so no dirty line lands on a block core 0
 * reallocates. Returns NULL when the snapshot names no usable unit or map
 * block; a unit whose data does not decode gives a surface that draws
 * nothing. The surface stays valid until the next call with another state. */
const struct SDKSubpicSurface *sdk_media_layer_surface(
	const struct SDKMediaLayerSnapshot *snap);

/* The held block as a decoder frame (tightly packed, so the pitches equal the
 * widths). Returns 0 when the snapshot has no held block of its size. */
int sdk_media_layer_held_frame(const struct SDKMediaLayerSnapshot *snap,
	                           struct SDKVideoDecodedFrame *frame);

/* Copies the unblended planes of `frame` into the held block, tightly
 * packed. Returns 0 when the frame does not have the size the block was
 * made for or its pitches are shorter than its widths. It does not flush:
 * the caller flushes the block. */
int sdk_media_layer_capture(const struct SDKMediaLayerSnapshot *snap,
	                        const struct SDKVideoDecodedFrame *frame);

/* The SHOWN_* flags for a picture on which the snapshot's unit (and its
 * highlight, when the snapshot has one) was drawn. */
uint32_t sdk_media_layer_drawn_flags(const struct SDKMediaLayerSnapshot *snap);

/* The unit start to report with `shown` flags: the snapshot's when a unit
 * was drawn and its start is known, else SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES. */
uint64_t sdk_media_layer_shown_pts(const struct SDKMediaLayerSnapshot *snap,
	                               uint32_t shown);

/* ---- core-0 state ------------------------------------------------------ */

/* The unit being received in fragments. */
struct SDKMediaLayerPartial {
	uint8_t active;
	uint8_t format;
	uint8_t replace;
	uint8_t start_kind;
	uint64_t start;
	uint32_t xy;       /* INDEX8 area, wire words */
	uint32_t wh;
	uint32_t total;    /* bytes the whole unit has */
	uint32_t received; /* bytes copied so far */
	uint32_t addr;     /* card-pool block, at least `total` bytes */
};

#define SDK_MEDIA_LAYER_KIND_PRESENT 1U
#define SDK_MEDIA_LAYER_KIND_REFRESH 2U
#define SDK_MEDIA_LAYER_KIND_RECOMPOSE 3U

/* A picture's resolved selection, waiting for its job to be queued. */
struct SDKMediaLayerPending {
	uint8_t valid;
	uint8_t kind;       /* SDK_MEDIA_LAYER_KIND_* */
	uint8_t committed;  /* the snapshot was written for the job */
	uint8_t shown;      /* SUBPICTURE_SHOWN: selected and the output can draw */
	struct SDKSubpicSelection sel;
	struct SDKMediaLayerSnapshot snap;
};

#define SDK_MEDIA_LAYER_DEFERRED_MAX 8U

/* Blocks a queued job may still read, and frees waiting for it. These
 * survive CONFIG off, which drops the layer but not a job already queued. */
struct SDKMediaLayerPins {
	uint32_t session;     /* owns `flight` while queued, or zero */
	uint8_t capture;      /* that job writes the held block */
	uint8_t n_deferred;
	uint32_t flight[3];   /* unit, map and held block of the snapshot */
	uint32_t deferred[SDK_MEDIA_LAYER_DEFERRED_MAX];
};

struct SDKMediaLayer {
	uint32_t session;         /* 0: no layer; all other fields are zero */
	uint8_t forced_only;
	uint8_t hold_last;
	uint8_t filter;           /* CONFIG asked for filtered scaling */
	uint8_t map_nomem;        /* the map cache could not be allocated */
	uint8_t held_nomem;       /* the held block could not be allocated */
	uint8_t clock_known;      /* the raw PTS of the last presented picture */
	uint16_t raster_w;        /* the raster coordinates live in */
	uint16_t raster_h;
	uint32_t received;        /* units queued, ever */
	uint32_t dropped;         /* units replaced or reclaimed before showing, or with CHG_COLCON */
	uint32_t shown;           /* units that showed on a picture */
	uint64_t clock_pts;
	uint32_t map_addr;        /* map-cache block, 0 when none */
	uint32_t map_bytes;
	uint32_t held_addr;       /* held block, 0 when none */
	uint32_t held_bytes;
	uint16_t held_w;
	uint16_t held_h;
	uint8_t held_valid;       /* a capture was queued and has not failed */
	uint8_t held_known;       /* the held picture's raw PTS is known */
	uint64_t held_pts;
	uint8_t last_known;       /* the last presented picture's raw PTS */
	uint8_t last_held_source; /* the last compose came from the held block */
	uint64_t last_pts;
	uint8_t n_units;
	struct SDKSubpicUnit units[SDK_MEDIA_LAYER_MAX_UNITS];
	uint32_t unit_addr[SDK_MEDIA_LAYER_MAX_UNITS];
	uint8_t unit_shown[SDK_MEDIA_LAYER_MAX_UNITS];
	struct SDKMediaLayerPartial partial;
	struct SDKSubpicClutTimeline clut;
	struct SDKSubpicHighlightTimeline highlight;
	struct SDKMediaLayerPending pending;
	struct SDKMediaLayerPins pins;
};

/* Releases every card-pool block of the layer owner and zeroes the state.
 * Safe to call at any time and any number of times. Use it only when no
 * core-1 job can still read a block (session end, core-1 fault, mailbox
 * re-initialisation). */
void sdk_media_layer_reset(void);

/* The commands. Each returns an SDK_STATUS_* value; BUSY always means a
 * timeline or the unit queue is full and nothing was changed. `session` has
 * been checked by the caller to be the active media session.
 * config needs the coded size of the video for a raster word of 0. CONFIG
 * with source off drops the layer; blocks a queued job may still read are
 * freed when it retires. */
uint16_t sdk_media_layer_config(uint32_t session, const uint32_t arg[10],
	                            uint32_t coded_w, uint32_t coded_h);
/* `data` holds the 64 bytes the buffer words name. */
uint16_t sdk_media_layer_clut(uint32_t session, const uint32_t arg[10],
	                          const uint8_t *data);
uint16_t sdk_media_layer_highlight(uint32_t session, const uint32_t arg[10]);
/* `data` holds the fragment: arg[2] bytes. */
uint16_t sdk_media_layer_unit(uint32_t session, const uint32_t arg[10],
	                          const uint8_t *data);
uint16_t sdk_media_layer_clear(uint32_t session, const uint32_t arg[10]);
/* Drops the partial unit of `session`, if any (a UNIT fragment the caller
 * refused before it reached sdk_media_layer_unit). */
void sdk_media_layer_drop_partial(uint32_t session);

/* The raw PTS of the last presented picture, for reclaiming stopped units.
 * Not known until the session has presented a picture with a PTS. */
void sdk_media_layer_set_clock(int known, uint64_t pts);

/* Status page 7 for `session`: everything zero unless it sent a CONFIG. Fills
 * what core 0 knows (CONFIGURED, HELD_COPY, NOMEM, units received and shown,
 * units dropped); the session adds what core 1 reports. */
void sdk_media_layer_status(uint32_t session, uint32_t *flags,
	                        uint64_t value[4]);

/* The state, read only. */
const struct SDKMediaLayer *sdk_media_layer_state(void);

/* ---- per picture (core 0) ---------------------------------------------- */

/* Resolves what a PRESENTed picture of coded size w x h with raw PTS `pts`
 * (when `known`) shows, into the pending copy. Allocates or resizes the held
 * block when HOLD_LAST is set (a failure only skips the capture) and sets
 * the capture flag then. Nothing is consumed. `can_draw` is the output's
 * prediction that the layer can be drawn. Returns 1 when the picture shows a
 * unit or highlight and can draw it (SUBPICTURE_SHOWN), 0 otherwise, also for
 * a session without a layer. */
int sdk_media_layer_resolve_present(uint32_t session, int known, uint64_t pts,
	                                uint32_t w, uint32_t h, int can_draw);

/* The same for a REFRESH of the held picture: it takes the PTS of the
 * capture and sets the held-source flag instead of capture. */
int sdk_media_layer_resolve_refresh(uint32_t session, int can_draw);

/* Whether REFRESH has a held picture to show: HOLD_LAST is set and a capture
 * was queued. */
int sdk_media_layer_refresh_ready(uint32_t session);

/* Writes the snapshot for the job about to be queued and returns its
 * SDK_MEDIA_LAYER_SNAP_CAPTURE and SDK_MEDIA_LAYER_SNAP_HELD_SOURCE bits.
 * Call it again if the enqueue fails and is retried. Without a pending copy
 * the snapshot is resolved for the last presented picture with capture off
 * and no latch to consume (a recompose); `want_kind` then says which source
 * a waiting PRESENT or REFRESH needs (0: keep the last compose's source). A
 * session without a layer gets a snapshot with no flags set, written only if
 * it held some. */
uint32_t sdk_media_layer_commit(uint32_t session, unsigned want_kind,
	                            struct SDKMediaLayerSnapshot *snap);

/* The job was queued: applies the latches the pending copy resolved, counts
 * the shown unit, notes the capture and marks the snapshot's blocks in
 * flight. A pending copy that was never committed is dropped instead. */
void sdk_media_layer_enqueued(void);

/* The picture was released without a job: clears the pending copy, consumes
 * nothing and captures nothing. */
void sdk_media_layer_dropped(void);

/* The queued job finished, ok or not: ends the in-flight marking and frees
 * what was waiting for it. A failed capture loses the held picture. Does
 * nothing when no job is in flight. */
void sdk_media_layer_retire(int ok);

#endif /* SDK_MEDIA_LAYER_H */
