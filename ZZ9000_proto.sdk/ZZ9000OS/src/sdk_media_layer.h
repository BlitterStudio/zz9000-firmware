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
 * block belongs to core 1: it decodes display states into it. Pool blocks are
 * whole 64 KiB pages.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef SDK_MEDIA_LAYER_H
#define SDK_MEDIA_LAYER_H

#include <stdint.h>

#include "card_pool.h"
#include "sdk_media_subpicture.h"

/* Card-pool owner instance of the layer: the MEDIA class instances 0xfffffe
 * (shared core-1 decode heap), 0xfffffd (core-0 audio ring decoders) and
 * 0xfffffc (shared) are taken, and video sessions and app decoders sit far
 * below this one. */
#define SDK_MEDIA_LAYER_INSTANCE 0x00FFFFFBU
#define SDK_MEDIA_LAYER_OWNER \
	CARD_POOL_OWNER(CARD_POOL_CLASS_MEDIA, SDK_MEDIA_LAYER_INSTANCE)

#define SDK_MEDIA_LAYER_MAX_UNITS SDK_SUBPIC_MAX_UNITS
#define SDK_MEDIA_LAYER_FRAGMENT_MAX 65536U

/* Map-cache block layout. The 2-bit map of a 720x576 display area comes
 * first; the per-row extents follow at SDK_MEDIA_LAYER_ROWS_OFFSET and hold
 * the larger of 576 and the raster height entries, so an INDEX8 unit that
 * fills a tall raster fits too. A DVD state uses the map and the extents, an
 * INDEX8 unit only the extents. */
#define SDK_MEDIA_LAYER_MAP_BYTES \
	(((SDK_SUBPIC_DVD_MAX_WIDTH + 3U) / 4U) * SDK_SUBPIC_DVD_MAX_HEIGHT)
#define SDK_MEDIA_LAYER_ROWS_OFFSET SDK_MEDIA_LAYER_MAP_BYTES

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

struct SDKMediaLayer {
	uint32_t session;         /* 0: no layer; all other fields are zero */
	uint8_t forced_only;
	uint8_t hold_last;
	uint8_t map_nomem;        /* the map cache could not be allocated */
	uint8_t clock_known;      /* the raw PTS of the last presented picture */
	uint16_t raster_w;        /* the raster coordinates live in */
	uint16_t raster_h;
	uint32_t serial;          /* last unit arrival number */
	uint32_t received;        /* units queued, ever */
	uint32_t dropped;         /* units replaced or reclaimed, or with CHG_COLCON */
	uint64_t clock_pts;
	uint32_t map_addr;        /* map-cache block, 0 when none */
	uint32_t map_bytes;
	uint8_t n_units;
	struct SDKSubpicUnit units[SDK_MEDIA_LAYER_MAX_UNITS];
	uint32_t unit_addr[SDK_MEDIA_LAYER_MAX_UNITS];
	struct SDKMediaLayerPartial partial;
	struct SDKSubpicClutTimeline clut;
	struct SDKSubpicHighlightTimeline highlight;
};

/* Releases every card-pool block of the layer owner and zeroes the state.
 * Safe to call at any time and any number of times. */
void sdk_media_layer_reset(void);

/* The commands. Each returns an SDK_STATUS_* value; BUSY always means a
 * timeline or the unit queue is full and nothing was changed. `session` has
 * been checked by the caller to be the active media session.
 * config needs the coded size of the video for a raster word of 0. */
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

/* Status page 7 for `session`: everything zero unless it sent a CONFIG. */
void sdk_media_layer_status(uint32_t session, uint32_t *flags,
	                        uint64_t value[4]);

/* The state, read only. */
const struct SDKMediaLayer *sdk_media_layer_state(void);

#endif /* SDK_MEDIA_LAYER_H */
