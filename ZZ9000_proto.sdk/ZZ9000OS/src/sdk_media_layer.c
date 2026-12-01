/*
 * Core-0 manager of a media session's subpicture layer. See the header.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "sdk_media_layer.h"

#include "sdk_mailbox.h"

#ifndef SDK_MEDIA_HOST_TEST
#include <xil_cache.h>
#endif

#include <string.h>

static struct SDKMediaLayer layer;

/* Arrival number of the last unit queued. It lives outside `layer` so that
 * no reset ever repeats one: core 1 keys its decoded-map cache on the
 * serial, and a repeated serial at a reused block address would skip the
 * decode and draw the old unit's map. */
static uint32_t unit_serials;

static uint8_t *block_bytes(uint32_t addr)
{
	return (uint8_t *)(uintptr_t)addr;
}

/* Whether a job could still read the block: the pending copy names it, or a
 * queued job's snapshot does. */
static int block_pinned(uint32_t addr)
{
	unsigned i;

	if (layer.pending.valid &&
	    (addr == layer.pending.snap.unit_addr ||
	     addr == layer.pending.snap.map_addr ||
	     addr == layer.pending.snap.held_addr))
		return 1;
	if (layer.pins.inflight) {
		for (i = 0; i < 3U; i++) {
			if (addr == layer.pins.flight[i])
				return 1;
		}
	}
	return 0;
}

/* Frees a block, or keeps it on the deferred list while a job may read it.
 * The list cannot overflow: at most six distinct blocks are pinned. */
static void block_free(uint32_t addr)
{
	unsigned i;

	if (addr == 0U)
		return;
	if (!block_pinned(addr)) {
		(void)card_pool_free(&card_pool, addr, SDK_MEDIA_LAYER_OWNER);
		return;
	}
	for (i = 0; i < layer.pins.n_deferred; i++) {
		if (layer.pins.deferred[i] == addr)
			return;
	}
	if (layer.pins.n_deferred < SDK_MEDIA_LAYER_DEFERRED_MAX)
		layer.pins.deferred[layer.pins.n_deferred++] = addr;
}

/* Frees the deferred blocks nothing names any more. */
static void deferred_flush(void)
{
	unsigned i = 0;

	while (i < layer.pins.n_deferred) {
		uint32_t addr = layer.pins.deferred[i];

		if (block_pinned(addr)) {
			i++;
			continue;
		}
		(void)card_pool_free(&card_pool, addr, SDK_MEDIA_LAYER_OWNER);
		layer.pins.n_deferred--;
		layer.pins.deferred[i] = layer.pins.deferred[layer.pins.n_deferred];
		layer.pins.deferred[layer.pins.n_deferred] = 0U;
	}
}

/* Core 0 wrote the block through its cache; core 1 reads DDR. */
static void block_flush(uint32_t addr, uint32_t length)
{
#ifndef SDK_MEDIA_HOST_TEST
	Xil_DCacheFlushRange((INTPTR)addr, length);
#else
	(void)addr;
	(void)length;
#endif
}

void sdk_media_layer_reset(void)
{
	(void)card_pool_release_owner(&card_pool, SDK_MEDIA_LAYER_OWNER);
	memset(&layer, 0, sizeof(layer));
}

/* A command for another session than the one the layer holds: that session
 * is gone, so its memory goes with it. Returns whether the layer now belongs
 * to `session` (it has a CONFIG). */
static int layer_ready(uint32_t session)
{
	if (layer.session != 0U && layer.session != session)
		sdk_media_layer_reset();
	return layer.session == session;
}

static int words_zero(const uint32_t arg[10], unsigned first)
{
	unsigned i;

	for (i = first; i < 10U; i++) {
		if (arg[i] != 0U)
			return 0;
	}
	return 1;
}

/* ---- units ------------------------------------------------------------ */

static void partial_drop(void)
{
	block_free(layer.partial.addr);
	memset(&layer.partial, 0, sizeof(layer.partial));
}

/* Removes unit `i` and frees its block. Units containing CHG_COLCON were
 * counted as dropped when they arrived. */
static void unit_drop(unsigned i)
{
	unsigned j;

	block_free(layer.unit_addr[i]);
	if ((layer.units[i].flags & SDK_SUBPIC_UNIT_COLCON) == 0U &&
	    !layer.unit_shown[i])
		layer.dropped++;
	for (j = i; j + 1U < layer.n_units; j++) {
		layer.units[j] = layer.units[j + 1U];
		layer.unit_addr[j] = layer.unit_addr[j + 1U];
		layer.unit_shown[j] = layer.unit_shown[j + 1U];
	}
	layer.n_units--;
	memset(&layer.units[layer.n_units], 0, sizeof(layer.units[0]));
	layer.unit_addr[layer.n_units] = 0U;
	layer.unit_shown[layer.n_units] = 0U;
}

static void units_drop_all(void)
{
	while (layer.n_units != 0U)
		unit_drop(0U);
}

static uint32_t map_block_bytes(uint32_t raster_h)
{
	uint32_t rows = raster_h > SDK_SUBPIC_DVD_MAX_HEIGHT
		? raster_h : SDK_SUBPIC_DVD_MAX_HEIGHT;

	return SDK_MEDIA_LAYER_ROWS_OFFSET +
	       rows * (uint32_t)sizeof(struct SDKSubpicExtent);
}

/* The map cache is sized from the raster. A failed allocation leaves the
 * layer without it: pictures go out without the layer and page 7 says NOMEM.
 * Called again whenever a command could make room. */
static void map_ensure(void)
{
	uint32_t need = map_block_bytes(layer.raster_h);

	if (layer.map_addr != 0U && layer.map_bytes == need) {
		layer.map_nomem = 0U;
		return;
	}
	block_free(layer.map_addr);
	layer.map_addr = card_pool_alloc(&card_pool, need,
	                                 SDK_MEDIA_LAYER_OWNER);
	layer.map_bytes = layer.map_addr != 0U ? need : 0U;
	layer.map_nomem = layer.map_addr == 0U;
}

/* A queued unit takes its slot at the first fragment. A full queue gives up
 * its oldest stopped or superseded unit; with none, the host has to wait. */
static uint16_t unit_reserve_slot(void)
{
	int victim;

	if (layer.n_units < SDK_MEDIA_LAYER_MAX_UNITS)
		return SDK_STATUS_OK;
	victim = sdk_subpic_unit_victim(layer.units, layer.n_units,
	                                layer.clock_known, layer.clock_pts);
	if (victim < 0)
		return SDK_STATUS_BUSY;
	unit_drop((unsigned)victim);
	return SDK_STATUS_OK;
}

/* The last byte of the partial unit has arrived: parse it and queue it. On
 * failure the old queue is untouched. */
static uint16_t unit_complete(void)
{
	struct SDKMediaLayerPartial *p = &layer.partial;
	struct SDKSubpicUnit unit;
	int result;

	if (p->format == SDK_SUBPIC_FORMAT_DVD_SPU)
		result = sdk_subpic_parse_dvd(block_bytes(p->addr), p->total,
		                              layer.raster_w, layer.raster_h,
		                              &unit);
	else
		result = sdk_subpic_describe_index8(p->xy, p->wh, p->total,
		                                    layer.raster_w,
		                                    layer.raster_h, &unit);
	if (result != SDK_SUBPIC_OK) {
		partial_drop();
		return SDK_STATUS_BAD_REQUEST;
	}
	unit.serial = ++unit_serials;
	if (unit.serial == 0U)
		unit.serial = ++unit_serials;
	unit.start_kind = p->start_kind;
	unit.start = p->start;
	if (p->replace)
		units_drop_all();
	layer.units[layer.n_units] = unit;
	layer.unit_addr[layer.n_units] = p->addr;
	layer.n_units++;
	layer.received++;
	if ((unit.flags & SDK_SUBPIC_UNIT_COLCON) != 0U)
		layer.dropped++;
	memset(p, 0, sizeof(*p));
	return SDK_STATUS_OK;
}

/* Offset 0: validates the unit's description, finds it a slot and a block,
 * and starts receiving. */
static uint16_t unit_first(const uint32_t arg[10], const uint8_t *data)
{
	struct SDKMediaLayerPartial p;
	struct SDKSubpicUnit probe;
	uint32_t length = arg[2];
	uint32_t format = arg[3];
	uint8_t kind;
	uint64_t pts;
	uint16_t status;

	if ((arg[9] & ~SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) != 0U ||
	    length == 0U || length > SDK_MEDIA_LAYER_FRAGMENT_MAX ||
	    sdk_subpic_pts_from_words(arg[4], arg[5], &kind, &pts) !=
	        SDK_SUBPIC_OK)
		return SDK_STATUS_BAD_REQUEST;
	memset(&p, 0, sizeof(p));
	p.format = (uint8_t)format;
	p.replace = (arg[9] & SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) != 0U;
	p.start_kind = kind;
	p.start = pts;
	if (format == SDK_MEDIA_SUBPICTURE_FORMAT_DVD_SPU) {
		/* The unit's size is its first word. */
		if (arg[6] != 0U || arg[7] != 0U || length < 2U)
			return SDK_STATUS_BAD_REQUEST;
		p.total = ((uint32_t)data[0] << 8) | data[1];
		if (p.total < 6U)
			return SDK_STATUS_BAD_REQUEST;
	} else if (format == SDK_MEDIA_SUBPICTURE_FORMAT_INDEX8) {
		uint32_t w = arg[7] >> 16;
		uint32_t h = arg[7] & 0xFFFFU;

		p.xy = arg[6];
		p.wh = arg[7];
		/* At most 0xffff * 0xffff + 1024, which fits 32 bits. */
		p.total = w * h + SDK_SUBPIC_INDEX8_PALETTE_BYTES;
		if (sdk_subpic_describe_index8(p.xy, p.wh, p.total,
		                               layer.raster_w, layer.raster_h,
		                               &probe) != SDK_SUBPIC_OK)
			return SDK_STATUS_BAD_REQUEST;
	} else {
		return SDK_STATUS_BAD_REQUEST;
	}
	if (length > p.total)
		return SDK_STATUS_BAD_REQUEST;

	if (!p.replace) {
		status = unit_reserve_slot();
		if (status != SDK_STATUS_OK)
			return status;
	}
	map_ensure();
	p.addr = card_pool_alloc(&card_pool, p.total, SDK_MEDIA_LAYER_OWNER);
	if (p.addr == 0U)
		return SDK_STATUS_NO_MEMORY;
	memcpy(block_bytes(p.addr), data, length);
	block_flush(p.addr, length);
	p.received = length;
	p.active = 1U;
	layer.partial = p;
	if (p.received == p.total)
		return unit_complete();
	return SDK_STATUS_OK;
}

/* Offset above 0: the next piece of the partial unit. */
static uint16_t unit_next(const uint32_t arg[10], const uint8_t *data)
{
	struct SDKMediaLayerPartial *p = &layer.partial;
	uint32_t length = arg[2];

	if (!p->active || arg[8] != p->received || length == 0U ||
	    length > SDK_MEDIA_LAYER_FRAGMENT_MAX ||
	    length > p->total - p->received) {
		partial_drop();
		return SDK_STATUS_BAD_REQUEST;
	}
	memcpy(block_bytes(p->addr) + p->received, data, length);
	block_flush(p->addr + p->received, length);
	p->received += length;
	if (p->received == p->total)
		return unit_complete();
	return SDK_STATUS_OK;
}

uint16_t sdk_media_layer_unit(uint32_t session, const uint32_t arg[10],
	                          const uint8_t *data)
{
	if (!layer_ready(session))
		return SDK_STATUS_BAD_REQUEST;
	if (arg[8] != 0U)
		return unit_next(arg, data);
	/* A unit that starts over abandons the one being received. */
	partial_drop();
	return unit_first(arg, data);
}

void sdk_media_layer_drop_partial(uint32_t session)
{
	if (layer.session == session)
		partial_drop();
}

/* ---- the other commands ----------------------------------------------- */

static void held_release(void)
{
	block_free(layer.held_addr);
	layer.held_addr = 0U;
	layer.held_bytes = 0U;
	layer.held_w = 0U;
	layer.held_h = 0U;
	layer.held_valid = 0U;
	layer.held_known = 0U;
	layer.held_pts = 0U;
}

/* CONFIG off: the content and the memory of the layer go, except what a job
 * already queued still reads, which is freed when that job retires. */
static void layer_off(void)
{
	struct SDKMediaLayerPins pins;

	partial_drop();
	units_drop_all();
	block_free(layer.map_addr);
	held_release();
	pins = layer.pins;
	memset(&layer, 0, sizeof(layer));
	layer.pins = pins;
	deferred_flush();
}

uint16_t sdk_media_layer_config(uint32_t session, const uint32_t arg[10],
	                            uint32_t coded_w, uint32_t coded_h)
{
	uint32_t source = arg[0];
	uint32_t flags = arg[2];
	uint32_t raster_w = arg[3] >> 16;
	uint32_t raster_h = arg[3] & 0xFFFFU;

	if (!words_zero(arg, 4U) || source > SDK_MEDIA_SUBPICTURE_SOURCE_HOST ||
	    (flags & ~(SDK_MEDIA_SUBPICTURE_FORCED_ONLY |
	               SDK_MEDIA_SUBPICTURE_HOLD_LAST |
	               SDK_MEDIA_SUBPICTURE_FILTER)) != 0U ||
	    (raster_w == 0U) != (raster_h == 0U))
		return SDK_STATUS_BAD_REQUEST;
	if (source == SDK_MEDIA_SUBPICTURE_SOURCE_STREAM ||
	    (flags & SDK_MEDIA_SUBPICTURE_FILTER) != 0U)
		return SDK_STATUS_UNSUPPORTED;
	if (source == SDK_MEDIA_SUBPICTURE_SOURCE_OFF) {
		layer_off();
		return SDK_STATUS_OK;
	}
	if (raster_w == 0U) {
		raster_w = coded_w;
		raster_h = coded_h;
	}
	if (raster_w == 0U || raster_h == 0U || raster_w > 0xFFFFU ||
	    raster_h > 0xFFFFU)
		return SDK_STATUS_BAD_REQUEST;

	(void)layer_ready(session);
	/* Units are checked against the raster when they arrive, so a different
	 * raster invalidates the ones held. */
	if (layer.session == session &&
	    (layer.raster_w != raster_w || layer.raster_h != raster_h)) {
		partial_drop();
		units_drop_all();
	}
	layer.session = session;
	layer.forced_only = (flags & SDK_MEDIA_SUBPICTURE_FORCED_ONLY) != 0U;
	layer.hold_last = (flags & SDK_MEDIA_SUBPICTURE_HOLD_LAST) != 0U;
	if (!layer.hold_last && layer.held_addr != 0U)
		held_release();
	layer.raster_w = (uint16_t)raster_w;
	layer.raster_h = (uint16_t)raster_h;
	map_ensure();
	return SDK_STATUS_OK;
}

uint16_t sdk_media_layer_clut(uint32_t session, const uint32_t arg[10],
	                          const uint8_t *data)
{
	struct SDKSubpicColor colors[16];
	uint8_t kind;
	uint64_t pts;

	if (!words_zero(arg, 4U) || (arg[1] & 3U) != 0U ||
	    sdk_subpic_pts_from_words(arg[2], arg[3], &kind, &pts) !=
	        SDK_SUBPIC_OK)
		return SDK_STATUS_BAD_REQUEST;
	if (!layer_ready(session))
		return SDK_STATUS_BAD_REQUEST;
	sdk_subpic_clut_from_bytes(data, colors);
	if (sdk_subpic_clut_add(&layer.clut, colors, kind, pts) !=
	    SDK_SUBPIC_OK)
		return SDK_STATUS_BUSY;
	return SDK_STATUS_OK;
}

uint16_t sdk_media_layer_highlight(uint32_t session, const uint32_t arg[10])
{
	struct SDKSubpicHighlight h;
	uint8_t start_kind;
	uint8_t end_kind;
	uint64_t start;
	uint64_t end;
	int result;

	if (!words_zero(arg, 8U) ||
	    (arg[7] & ~SDK_MEDIA_SUBPICTURE_HIGHLIGHT_OFF) != 0U)
		return SDK_STATUS_BAD_REQUEST;
	if (!layer_ready(session))
		return SDK_STATUS_BAD_REQUEST;
	if ((arg[7] & SDK_MEDIA_SUBPICTURE_HIGHLIGHT_OFF) != 0U) {
		sdk_subpic_highlight_clear(&layer.highlight);
		return SDK_STATUS_OK;
	}
	if (sdk_subpic_pts_from_words(arg[3], arg[4], &start_kind, &start) !=
	        SDK_SUBPIC_OK ||
	    sdk_subpic_pts_from_words(arg[5], arg[6], &end_kind, &end) !=
	        SDK_SUBPIC_OK)
		return SDK_STATUS_BAD_REQUEST;
	h.x0 = (uint16_t)(arg[0] >> 16);
	h.x1 = (uint16_t)(arg[0] & 0xFFFFU);
	h.y0 = (uint16_t)(arg[1] >> 16);
	h.y1 = (uint16_t)(arg[1] & 0xFFFFU);
	h.colcon = arg[2];
	result = sdk_subpic_highlight_add(
		&layer.highlight, &h, start_kind, start,
		end_kind == SDK_SUBPIC_START_NEXT ? SDK_SUBPIC_END_NEVER
		                                  : SDK_SUBPIC_END_TIMED,
		end);
	if (result == SDK_SUBPIC_BAD)
		return SDK_STATUS_BAD_REQUEST;
	if (result != SDK_SUBPIC_OK)
		return SDK_STATUS_BUSY;
	return SDK_STATUS_OK;
}

uint16_t sdk_media_layer_clear(uint32_t session, const uint32_t arg[10])
{
	if (!words_zero(arg, 0U))
		return SDK_STATUS_BAD_REQUEST;
	if (!layer_ready(session))
		return SDK_STATUS_BAD_REQUEST;
	partial_drop();
	units_drop_all();
	sdk_subpic_clut_drop_pending(&layer.clut);
	sdk_subpic_highlight_clear(&layer.highlight);
	return SDK_STATUS_OK;
}

/* ---- clock, status, state --------------------------------------------- */

void sdk_media_layer_set_clock(int known, uint64_t pts)
{
	layer.clock_known = known != 0;
	layer.clock_pts = known ? pts & SDK_SUBPIC_PTS_MASK : 0U;
}

void sdk_media_layer_status(uint32_t session, uint32_t *flags,
	                        uint64_t value[4])
{
	unsigned i;

	*flags = 0U;
	for (i = 0U; i < 4U; i++)
		value[i] = 0U;
	if (layer.session == 0U || layer.session != session)
		return;
	*flags = SDK_MEDIA_SUBPICTURE_STATUS_CONFIGURED |
	         ((layer.map_nomem || layer.held_nomem)
	              ? SDK_MEDIA_SUBPICTURE_STATUS_NOMEM : 0U) |
	         (layer.held_valid ? SDK_MEDIA_SUBPICTURE_STATUS_HELD_COPY : 0U);
	value[0] = ((uint64_t)layer.received << 32) | layer.shown;
	value[1] = SDK_MEDIA_SUBPICTURE_PTS_ALL_ONES;
	value[2] = layer.dropped;
	value[3] = SDK_MEDIA_SUBPICTURE_SUPPORT_SOURCE_HOST |
	           SDK_MEDIA_SUBPICTURE_SUPPORT_FORMAT_DVD_SPU |
	           SDK_MEDIA_SUBPICTURE_SUPPORT_FORMAT_INDEX8 |
	           SDK_MEDIA_SUBPICTURE_SUPPORT_FORCED_ONLY |
	           SDK_MEDIA_SUBPICTURE_SUPPORT_HOLD_LAST;
}

const struct SDKMediaLayer *sdk_media_layer_state(void)
{
	return &layer;
}

/* ---- per picture ------------------------------------------------------- */

uint32_t sdk_media_layer_held_bytes(uint32_t w, uint32_t h)
{
	uint32_t cw = (w + 1U) / 2U;
	uint32_t ch = (h + 1U) / 2U;

	return w * h + 2U * cw * ch;
}

static void pending_clear(void)
{
	memset(&layer.pending, 0, sizeof(layer.pending));
}

/* The held block for a picture of w x h: kept while the size stays the same,
 * replaced when it changes. A failed allocation leaves none and says NOMEM
 * (only the capture is skipped). */
static void held_ensure(uint32_t w, uint32_t h)
{
	uint32_t need = sdk_media_layer_held_bytes(w, h);

	if (layer.held_addr != 0U && layer.held_w == w && layer.held_h == h) {
		layer.held_nomem = 0U;
		return;
	}
	held_release();
	if (need == 0U)
		return;
	layer.held_addr = card_pool_alloc(&card_pool, need,
	                                  SDK_MEDIA_LAYER_OWNER);
	layer.held_nomem = layer.held_addr == 0U;
	if (layer.held_addr != 0U) {
		layer.held_bytes = need;
		layer.held_w = (uint16_t)w;
		layer.held_h = (uint16_t)h;
	}
}

static void snapshot_held(struct SDKMediaLayerSnapshot *s)
{
	s->held_addr = layer.held_addr;
	s->held_bytes = layer.held_bytes;
	s->held_w = layer.held_w;
	s->held_h = layer.held_h;
}

/* Resolves the selection for one picture into the pending copy: no latch is
 * consumed and nothing is freed. A missing map cache (NOMEM) leaves the
 * unit and highlight out of the snapshot, so the picture goes out without
 * the layer. */
static int resolve(unsigned kind, int known, uint64_t pts, uint32_t w,
	               uint32_t h, int can_draw, int held_source)
{
	struct SDKMediaLayerPending *p = &layer.pending;
	struct SDKSubpicSelection *sel = &p->sel;
	struct SDKMediaLayerSnapshot *s = &p->snap;

	pending_clear();
	deferred_flush();
	p->valid = 1U;
	p->kind = (uint8_t)kind;
	sdk_subpic_select(layer.units, layer.n_units, &layer.clut,
	                  &layer.highlight, known, pts, layer.forced_only, sel);
	s->flags = SDK_MEDIA_LAYER_SNAP_VALID |
	           (sel->clock_known ? SDK_MEDIA_LAYER_SNAP_CLOCK : 0U);
	s->raster_w = layer.raster_w;
	s->raster_h = layer.raster_h;
	s->pts = sel->pts;
	memcpy(s->clut, sel->clut, sizeof(s->clut));
	if (layer.map_addr == 0U)
		map_ensure();
	if (layer.map_addr != 0U) {
		const struct SDKSubpicUnit *u = sel->has_unit
			? &layer.units[sel->unit] : 0;

		if (u) {
			s->flags |= SDK_MEDIA_LAYER_SNAP_UNIT |
			            (sel->unit_start_known
			                 ? SDK_MEDIA_LAYER_SNAP_UNIT_START : 0U);
			s->unit_serial = u->serial;
			s->unit_addr = layer.unit_addr[sel->unit];
			s->unit_length = u->length;
			s->state_index = sel->state;
			s->state = u->states[sel->state];
			s->format = u->format;
			s->unit_start = sel->unit_start;
			s->map_addr = layer.map_addr;
			s->map_bytes = layer.map_bytes;
		}
		/* A highlight recolours DVD pixels; INDEX8 units ignore it. */
		if (sel->has_highlight &&
		    (!u || u->format == SDK_SUBPIC_FORMAT_DVD_SPU)) {
			s->flags |= SDK_MEDIA_LAYER_SNAP_HIGHLIGHT;
			s->highlight = sel->highlight;
		}
	}
	if (kind == SDK_MEDIA_LAYER_KIND_PRESENT) {
		if (layer.hold_last) {
			held_ensure(w, h);
			if (layer.held_addr != 0U) {
				s->flags |= SDK_MEDIA_LAYER_SNAP_CAPTURE;
				snapshot_held(s);
			}
		}
	} else if (held_source && layer.held_addr != 0U && layer.held_valid) {
		s->flags |= SDK_MEDIA_LAYER_SNAP_HELD_SOURCE;
		snapshot_held(s);
	}
	p->shown = can_draw && (s->flags & (SDK_MEDIA_LAYER_SNAP_UNIT |
	                                    SDK_MEDIA_LAYER_SNAP_HIGHLIGHT)) != 0U;
	return p->shown;
}

int sdk_media_layer_resolve_present(uint32_t session, int known, uint64_t pts,
	                                uint32_t w, uint32_t h, int can_draw)
{
	if (layer.session == 0U || layer.session != session)
		return 0;
	return resolve(SDK_MEDIA_LAYER_KIND_PRESENT, known, pts, w, h, can_draw,
	               0);
}

int sdk_media_layer_resolve_refresh(uint32_t session, int can_draw)
{
	if (layer.session == 0U || layer.session != session)
		return 0;
	return resolve(SDK_MEDIA_LAYER_KIND_REFRESH, layer.held_known,
	               layer.held_pts, 0U, 0U, can_draw, 1);
}

int sdk_media_layer_refresh_ready(uint32_t session)
{
	return layer.session != 0U && layer.session == session &&
	       layer.hold_last && layer.held_valid && layer.held_addr != 0U;
}

uint32_t sdk_media_layer_commit(uint32_t session, unsigned want_kind,
	                            struct SDKMediaLayerSnapshot *snap)
{
	struct SDKMediaLayerPending *p = &layer.pending;

	if (layer.session == 0U || layer.session != session) {
		if (snap->flags != 0U)
			snap->flags = 0U;
		return 0U;
	}
	if (!p->valid) {
		int held_source = want_kind == SDK_MEDIA_LAYER_KIND_REFRESH ? 1
			: want_kind == SDK_MEDIA_LAYER_KIND_PRESENT ? 0
			: layer.last_held_source;

		(void)resolve(SDK_MEDIA_LAYER_KIND_RECOMPOSE, layer.last_known,
		              layer.last_pts, 0U, 0U, 0, held_source);
	}
	p->committed = 1U;
	*snap = p->snap;
	return snap->flags & (SDK_MEDIA_LAYER_SNAP_CAPTURE |
	                      SDK_MEDIA_LAYER_SNAP_HELD_SOURCE);
}

static void unit_mark_shown(uint32_t serial)
{
	unsigned i;

	for (i = 0; i < layer.n_units; i++) {
		if (layer.units[i].serial == serial && !layer.unit_shown[i]) {
			layer.unit_shown[i] = 1U;
			layer.shown++;
		}
	}
}

void sdk_media_layer_enqueued(void)
{
	struct SDKMediaLayerPending *p = &layer.pending;

	if (!p->valid)
		return;
	if (!p->committed) {
		pending_clear();
		deferred_flush();
		return;
	}
	layer.pins.flight[0] = p->snap.unit_addr;
	layer.pins.flight[1] = p->snap.map_addr;
	layer.pins.flight[2] = p->snap.held_addr;
	layer.pins.inflight = 1U;
	layer.pins.capture = (p->snap.flags & SDK_MEDIA_LAYER_SNAP_CAPTURE) != 0U;
	if (p->kind != SDK_MEDIA_LAYER_KIND_RECOMPOSE) {
		sdk_subpic_update(layer.units, layer.n_units, &layer.clut,
		                  &layer.highlight, &p->sel);
		layer.last_known = p->sel.clock_known;
		layer.last_pts = p->sel.pts;
		layer.last_held_source = p->kind == SDK_MEDIA_LAYER_KIND_REFRESH;
		sdk_media_layer_set_clock(p->sel.clock_known, p->sel.pts);
		if (layer.pins.capture) {
			layer.held_valid = 1U;
			layer.held_known = p->sel.clock_known;
			layer.held_pts = p->sel.pts;
		}
		if (p->shown && (p->snap.flags & SDK_MEDIA_LAYER_SNAP_UNIT) != 0U)
			unit_mark_shown(p->sel.unit_serial);
	}
	pending_clear();
}

void sdk_media_layer_dropped(void)
{
	pending_clear();
	deferred_flush();
}

void sdk_media_layer_retire(int ok)
{
	if (layer.pins.inflight) {
		/* A capture that failed may have left the block half written. */
		if (!ok && layer.pins.capture)
			layer.held_valid = 0U;
		layer.pins.inflight = 0U;
		layer.pins.capture = 0U;
		memset(layer.pins.flight, 0, sizeof(layer.pins.flight));
	}
	deferred_flush();
}
