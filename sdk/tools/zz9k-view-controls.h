/*
 * Menus and border scrollbars for the ZZ9000 picture viewer (AmigaOS 3).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ZZ9K_VIEW_CONTROLS_H
#define ZZ9K_VIEW_CONTROLS_H

#include "zz9k-picture-viewer.h"
#include "zz9k-view-pan.h"

#include <exec/types.h>
#include <devices/timer.h>
#include <intuition/intuition.h>
#include <stdint.h>

/* Must be zeroed before zz9k_view_controls_open(). Index 0 of each pair is
 * the horizontal scrollbar, index 1 the vertical one. */
typedef struct ZZ9KViewControls {
	struct Window *window; /* The one with the menus and the input */
	struct MsgPort *timer_port;
	TimeRequest_Type timer;
	APTR visual_info;
	struct Menu *menu;
	struct Gadget *bar[2];
	/* Scrollbar values last exchanged with the caller, in image pixels. */
	uint32_t total[2];
	uint32_t visible[2];
	uint32_t top[2];
	ZZ9KViewPan pan[2];
	ZZ9KFbRect draw;
	struct {
		int active, moved;
		WORD start_x, start_y, x, y;
		uint32_t left, top;
	} drag;
	uint32_t last_frame_us;
	ZZ9KPictureViewerAction action;
	/* Intuition can chain several menu choices in one MENUPICK. */
	UBYTE picks[32];
	unsigned pick, pick_count;
	int pending_zoom;
	int zoom;      /* view->zoom at the last sync */
	int zoom_steps; /* Signed steps in the queued zoom action */
	ZZ9KViewAnchor zoom_anchor;
	int navigable;
	int scrolled;
	int redraw;
	int held;      /* A scrollbar knob is held */
	int timer_pending;
	int slideshow;
	int menu_dirty;
	int interval;  /* Seconds per picture */
	int fullscreen;
} ZZ9KViewControls;

/* The window must be resizable with its size gadget in both borders, and
 * opened without WA_RMBTrap. Returns 0 on failure with nothing left over. */
int zz9k_view_controls_open(ZZ9KViewControls *controls, ZZ9KImageWindow *ui);

/* Call before closing the window. */
void zz9k_view_controls_close(ZZ9KViewControls *controls);

/* Call after each render; width and height are the full image size. */
void zz9k_view_controls_sync(ZZ9KViewControls *controls,
                             const ZZ9KViewPort *view,
                             uint32_t width,
                             uint32_t height,
                             uint32_t file_count);

/* Move the menus and input to another window on the same screen. The
 * scrollbars stay on the normal window: switch back to it before closing the
 * fullscreen one or calling controls_close(). Returns 0 only if fullscreen
 * could not be entered, leaving the normal window in use. */
int zz9k_view_controls_window(ZZ9KViewControls *controls,
                              struct Window *window,
                              int fullscreen);

/* Blocks until there is something to do. *x and *y (source pixel offsets)
 * are written only when the user scrolled; REDRAW is returned then. ADVANCE
 * means the slideshow interval ran out. */
ZZ9KPictureViewerAction zz9k_view_wait(ZZ9KViewControls *controls,
                                       uint32_t *x,
                                       uint32_t *y);

#endif
