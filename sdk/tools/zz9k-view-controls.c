/*
 * Menus and border scrollbars for the ZZ9000 picture viewer (AmigaOS 3).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k-view-controls.h"

#include <intuition/gadgetclass.h>
#include <intuition/icclass.h>
#include <libraries/gadtools.h>
#include <libraries/keymap.h>
#include <proto/exec.h>
#include <proto/gadtools.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/timer.h>

struct Device *TimerBase;

#define ZZ9K_VIEW_RAWKEY_ESCAPE 0x45U
#define ZZ9K_VIEW_RAWKEY_UP 0x4cU
#define ZZ9K_VIEW_RAWKEY_DOWN 0x4dU
#define ZZ9K_VIEW_RAWKEY_RIGHT 0x4eU
#define ZZ9K_VIEW_RAWKEY_LEFT 0x4fU

/* Menu positions, counting separator bars; they match zz9k_view_new_menu. */
#define ZZ9K_VIEW_MENU_PREVIOUS FULLMENUNUM(0, 2, NOSUB)
#define ZZ9K_VIEW_MENU_NEXT FULLMENUNUM(0, 3, NOSUB)
#define ZZ9K_VIEW_MENU_FIT FULLMENUNUM(1, 0, NOSUB)
#define ZZ9K_VIEW_MENU_ACTUAL FULLMENUNUM(1, 1, NOSUB)
#define ZZ9K_VIEW_MENU_WHEEL_ZOOM FULLMENUNUM(1, 5, NOSUB)
#define ZZ9K_VIEW_MENU_FULLSCREEN FULLMENUNUM(1, 7, NOSUB)
#define ZZ9K_VIEW_MENU_SLIDESHOW FULLMENUNUM(2, 0, NOSUB)
#define ZZ9K_VIEW_MENU_INTERVAL_2 FULLMENUNUM(2, 2, NOSUB)
#define ZZ9K_VIEW_MENU_INTERVAL_5 FULLMENUNUM(2, 3, NOSUB)
#define ZZ9K_VIEW_MENU_INTERVAL_10 FULLMENUNUM(2, 4, NOSUB)
#define ZZ9K_VIEW_MENU_INTERVAL_30 FULLMENUNUM(2, 5, NOSUB)

#define ZZ9K_VIEW_LABEL(text) ((STRPTR)(text))
#define ZZ9K_VIEW_ACTION(name) ((APTR)ZZ9K_PICTURE_VIEWER_ACTION_##name)

static const struct NewMenu zz9k_view_new_menu[] = {
	{ NM_TITLE, ZZ9K_VIEW_LABEL("Project"), 0, 0, 0, 0 },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Open..."), ZZ9K_VIEW_LABEL("O"), 0, 0,
	  ZZ9K_VIEW_ACTION(OPEN) },
	{ NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Previous"), 0, 0, 0,
	  ZZ9K_VIEW_ACTION(PREVIOUS) },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Next"), 0, 0, 0,
	  ZZ9K_VIEW_ACTION(NEXT) },
	{ NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Quit"), ZZ9K_VIEW_LABEL("Q"), 0, 0,
	  ZZ9K_VIEW_ACTION(QUIT) },
	{ NM_TITLE, ZZ9K_VIEW_LABEL("View"), 0, 0, 0, 0 },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Fit to Window"), ZZ9K_VIEW_LABEL("F"),
	  CHECKIT | CHECKED, 1L << 1, ZZ9K_VIEW_ACTION(FIT) },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Actual Size (1:1)"), ZZ9K_VIEW_LABEL("1"),
	  CHECKIT, 1L << 0, ZZ9K_VIEW_ACTION(ACTUAL) },
	{ NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Zoom In"), ZZ9K_VIEW_LABEL("+"), 0, 0,
	  ZZ9K_VIEW_ACTION(ZOOM_IN) },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Zoom Out"), ZZ9K_VIEW_LABEL("-"), 0, 0,
	  ZZ9K_VIEW_ACTION(ZOOM_OUT) },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Wheel Zoom"), 0,
	  CHECKIT | MENUTOGGLE | CHECKED, 0, 0 },
	{ NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Full Screen"), 0, CHECKIT | MENUTOGGLE, 0,
	  ZZ9K_VIEW_ACTION(FULLSCREEN) },
	{ NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Redraw"), ZZ9K_VIEW_LABEL("R"), 0, 0,
	  ZZ9K_VIEW_ACTION(REDRAW) },
	{ NM_TITLE, ZZ9K_VIEW_LABEL("Slideshow"), 0, 0, 0, 0 },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("Start/Stop"), ZZ9K_VIEW_LABEL("S"),
	  CHECKIT | MENUTOGGLE, 0, ZZ9K_VIEW_ACTION(SLIDESHOW) },
	{ NM_ITEM, NM_BARLABEL, 0, 0, 0, 0 },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("2 Seconds"), 0, CHECKIT, 0x38,
	  ZZ9K_VIEW_ACTION(INTERVAL_2) },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("5 Seconds"), 0, CHECKIT | CHECKED, 0x34,
	  ZZ9K_VIEW_ACTION(INTERVAL_5) },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("10 Seconds"), 0, CHECKIT, 0x2c,
	  ZZ9K_VIEW_ACTION(INTERVAL_10) },
	{ NM_ITEM, ZZ9K_VIEW_LABEL("30 Seconds"), 0, CHECKIT, 0x1c,
	  ZZ9K_VIEW_ACTION(INTERVAL_30) },
	{ NM_END, 0, 0, 0, 0, 0 }
};

static int zz9k_view_open_menu(ZZ9KViewControls *controls)
{
	struct Window *window = controls->window;

	controls->visual_info = GetVisualInfo(window->WScreen, TAG_DONE);
	if (!controls->visual_info)
		return 0;
	controls->menu = CreateMenus(zz9k_view_new_menu, TAG_DONE);
	if (!controls->menu)
		return 0;
	return LayoutMenus(controls->menu, controls->visual_info,
	                   GTMN_NewLookMenus, TRUE, TAG_DONE) &&
	       SetMenuStrip(window, controls->menu);
}

/* The bars are sized from the window borders and follow window resizes. */
static int zz9k_view_open_bars(ZZ9KViewControls *controls)
{
	struct Window *window = controls->window;
	LONG left = window->BorderLeft;
	LONG top = window->BorderTop;
	LONG right = window->BorderRight;
	LONG bottom = window->BorderBottom;

	controls->bar[0] = (struct Gadget *)NewObject(
		NULL, (CONST_STRPTR)"propgclass",
		GA_Left, left,
		GA_RelBottom, 3 - bottom,
		GA_RelWidth, -(left + right + 2),
		GA_Height, bottom - 4,
		GA_BottomBorder, TRUE,
		PGA_Freedom, FREEHORIZ,
		PGA_NewLook, TRUE,
		PGA_Borderless, TRUE,
		GA_Immediate, TRUE,
		GA_RelVerify, TRUE,
		GA_FollowMouse, TRUE,
		PGA_Total, 1,
		PGA_Visible, 1,
		PGA_Top, 0,
		ICA_TARGET, ICTARGET_IDCMP,
		TAG_DONE);
	if (!controls->bar[0])
		return 0;
	controls->bar[1] = (struct Gadget *)NewObject(
		NULL, (CONST_STRPTR)"propgclass",
		GA_Previous, controls->bar[0],
		GA_RelRight, 5 - right,
		GA_Top, top + 1,
		GA_Width, right - 8,
		GA_RelHeight, -(top + bottom + 2),
		GA_RightBorder, TRUE,
		PGA_Freedom, FREEVERT,
		PGA_NewLook, TRUE,
		PGA_Borderless, TRUE,
		GA_Immediate, TRUE,
		GA_RelVerify, TRUE,
		GA_FollowMouse, TRUE,
		PGA_Total, 1,
		PGA_Visible, 1,
		PGA_Top, 0,
		ICA_TARGET, ICTARGET_IDCMP,
		TAG_DONE);
	if (!controls->bar[1])
		return 0;

	controls->total[0] = controls->total[1] = 1U;
	controls->visible[0] = controls->visible[1] = 1U;
	AddGList(window, controls->bar[0], (UWORD)~0, 2, NULL);
	RefreshGList(controls->bar[0], window, NULL, 2);
	return 1;
}

int zz9k_view_controls_open(ZZ9KViewControls *controls, ZZ9KImageWindow *ui)
{
	if (!controls || !ui || !ui->window)
		return 0;
	GadToolsBase = OpenLibrary((CONST_STRPTR)"gadtools.library", 39L);
	if (!GadToolsBase)
		return 0;
	controls->window = ui->window;
	controls->navigable = 1;
	controls->interval = 5;

	/* One request serves GetSysTime and the one-shot slideshow delay. */
	controls->timer_port = CreateMsgPort();
	if (!controls->timer_port) {
		zz9k_view_controls_close(controls);
		return 0;
	}
	controls->timer.tr_node.io_Message.mn_ReplyPort = controls->timer_port;
	controls->timer.tr_node.io_Message.mn_Length = sizeof(controls->timer);
	if (OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_MICROHZ,
	               (struct IORequest *)&controls->timer, 0) != 0) {
		zz9k_view_controls_close(controls);
		return 0;
	}
	TimerBase = controls->timer.tr_node.io_Device;
	if (!zz9k_view_open_menu(controls) ||
	    !zz9k_view_open_bars(controls)) {
		zz9k_view_controls_close(controls);
		return 0;
	}
	if (!ModifyIDCMP(ui->window, ui->window->IDCMPFlags | IDCMP_MENUPICK |
	                 (((struct Library *)IntuitionBase)->lib_Version >= 47 ?
	                  IDCMP_EXTENDEDMOUSE : 0) |
	                 IDCMP_IDCMPUPDATE | IDCMP_CHANGEWINDOW |
	                 IDCMP_MOUSEBUTTONS | IDCMP_INACTIVEWINDOW |
	                 IDCMP_GADGETDOWN | IDCMP_MOUSEMOVE | IDCMP_GADGETUP)) {
		zz9k_view_controls_close(controls);
		return 0;
	}
	return 1;
}

static void zz9k_view_cancel_timer(ZZ9KViewControls *controls)
{
	struct IORequest *io = (struct IORequest *)&controls->timer;

	if (!controls->timer_pending)
		return;
	if (!CheckIO(io))
		AbortIO(io);
	WaitIO(io);
	controls->timer_pending = 0;
}

void zz9k_view_controls_close(ZZ9KViewControls *controls)
{
	if (!controls || !controls->window)
		return;
	if (controls->bar[1])
		RemoveGList(controls->window, controls->bar[0], 2);
	DisposeObject(controls->bar[1]);
	DisposeObject(controls->bar[0]);
	if (controls->menu && controls->window->MenuStrip == controls->menu)
		ClearMenuStrip(controls->window);
	if (controls->menu)
		FreeMenus(controls->menu);
	if (controls->visual_info)
		FreeVisualInfo(controls->visual_info);
	if (TimerBase) {
		zz9k_view_cancel_timer(controls);
		CloseDevice((struct IORequest *)&controls->timer);
		TimerBase = NULL;
	}
	if (controls->timer_port)
		DeleteMsgPort(controls->timer_port);
	controls->timer_port = 0;
	CloseLibrary(GadToolsBase);
	GadToolsBase = 0;
	controls->window = 0;
	controls->visual_info = 0;
	controls->menu = 0;
	controls->bar[0] = controls->bar[1] = 0;
}

static void zz9k_view_refresh_bar(ZZ9KViewControls *controls, int axis)
{
	SetGadgetAttrs(controls->bar[axis], controls->window, NULL,
	               PGA_Total, (ULONG)controls->total[axis],
	               PGA_Visible, (ULONG)controls->visible[axis],
	               PGA_Top, (ULONG)controls->top[axis],
	               TAG_DONE);
}

/* Leave an unchanged bar alone, so a knob being dragged is not moved. In
 * fullscreen only the values are kept; the bars catch up on the way back. */
static void zz9k_view_set_bar(ZZ9KViewControls *controls, int axis,
                              uint32_t total, uint32_t visible, uint32_t top)
{
	if (controls->total[axis] == total &&
	    controls->visible[axis] == visible &&
	    controls->top[axis] == top) {
		return;
	}
	if (controls->total[axis] != total || controls->visible[axis] != visible)
		controls->pan[axis] = (ZZ9KViewPan){0};
	controls->total[axis] = total;
	controls->visible[axis] = visible;
	controls->top[axis] = top;
	if (!controls->fullscreen)
		zz9k_view_refresh_bar(controls, axis);
}

/* ResetMenuStrip is enough when only CHECKED or ITEMENABLED change. */
static void zz9k_view_set_item(ZZ9KViewControls *controls, UWORD number,
                               UWORD flag, int on)
{
	struct MenuItem *item = ItemAddress(controls->menu, number);
	UWORD flags = (UWORD)(on ? item->Flags | flag : item->Flags & ~flag);

	if (flags == item->Flags)
		return;
	ClearMenuStrip(controls->window);
	item->Flags = flags;
	ResetMenuStrip(controls->window, controls->menu);
}

/* Also undoes a checkmark Intuition set for a request that didn't happen. */
static void zz9k_view_sync_menu(ZZ9KViewControls *controls)
{
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_PREVIOUS, ITEMENABLED,
	                   controls->navigable);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_NEXT, ITEMENABLED,
	                   controls->navigable);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_FIT, CHECKED,
	                   controls->zoom == 0);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_ACTUAL, CHECKED,
	                   controls->zoom == 100);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_FULLSCREEN, CHECKED,
	                   controls->fullscreen);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_SLIDESHOW, ITEMENABLED,
	                   controls->navigable);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_SLIDESHOW, CHECKED,
	                   controls->slideshow);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_INTERVAL_2, CHECKED,
	                   controls->interval == 2);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_INTERVAL_5, CHECKED,
	                   controls->interval == 5);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_INTERVAL_10, CHECKED,
	                   controls->interval == 10);
	zz9k_view_set_item(controls, ZZ9K_VIEW_MENU_INTERVAL_30, CHECKED,
	                   controls->interval == 30);
}

void zz9k_view_controls_sync(ZZ9KViewControls *controls,
                             const ZZ9KViewPort *view,
                             uint32_t width,
                             uint32_t height,
                             uint32_t file_count)
{
	if (!controls || !controls->window || !view)
		return;
	controls->draw = view->draw;
	zz9k_view_set_bar(controls, 0, width, view->source.w, view->source.x);
	zz9k_view_set_bar(controls, 1, height, view->source.h, view->source.y);
	/* Panning needs only the bars, not a walk of the menu tree per frame. */
	if (!controls->menu_dirty && controls->zoom == view->zoom &&
	    controls->navigable == (file_count > 1U))
		return;
	controls->menu_dirty = 0;
	controls->zoom = view->zoom;
	controls->navigable = file_count > 1U;
	if (!controls->navigable) {
		controls->slideshow = 0;
		zz9k_view_cancel_timer(controls);
	}
	zz9k_view_sync_menu(controls);
}

int zz9k_view_controls_window(ZZ9KViewControls *controls,
                              struct Window *window,
                              int fullscreen)
{
	struct Window *previous;

	if (!controls || !controls->window || !window)
		return 0;
	previous = controls->window;
	ClearMenuStrip(previous);
	/* Going back always succeeds, so the caller can close the other window. */
	if (!SetMenuStrip(window, controls->menu) && fullscreen) {
		SetMenuStrip(previous, controls->menu);
		return 0;
	}
	controls->window = window;
	controls->fullscreen = fullscreen != 0;
	controls->pan[0] = controls->pan[1] = (ZZ9KViewPan){0};
	controls->held = 0;
	controls->scrolled = 0;
	controls->redraw = 0; /* The caller draws immediately after switching. */
	if (!controls->fullscreen) {
		zz9k_view_refresh_bar(controls, 0);
		zz9k_view_refresh_bar(controls, 1);
	}
	return 1;
}

static uint32_t zz9k_view_bar_top(const ZZ9KViewControls *controls, int axis)
{
	ULONG top = controls->top[axis];

	GetAttr(PGA_Top, controls->bar[axis], &top);
	return (uint32_t)top;
}

static uint32_t zz9k_view_now_us(void)
{
	TimeVal_Type now;

	/* Intuition's CurrentTime can stay unchanged between input events. */
	GetSysTime(&now);
	return now.tv_secs * 1000000UL + now.tv_micro;
}

static void zz9k_view_pan(ZZ9KViewControls *controls, int axis, int delta)
{
	int forward = delta > 0;
	int count = forward ? delta : -delta;
	uint32_t now = zz9k_view_now_us();

	while (count--)
		zz9k_view_pan_key(&controls->pan[axis], controls->top[axis],
		                  controls->total[axis], controls->visible[axis],
		                  forward, now);
}

static void zz9k_view_stop_pan(ZZ9KViewControls *controls)
{
	controls->pan[0] = controls->pan[1] = (ZZ9KViewPan){0};
}

static void zz9k_view_end_drag(ZZ9KViewControls *controls)
{
	if (controls->drag.active) {
		ReportMouse(FALSE, controls->window);
		controls->drag.active = 0;
	}
}

static void zz9k_view_begin_drag(ZZ9KViewControls *controls,
                                 const struct IntuiMessage *message)
{
	uint32_t x = controls->window->LeftEdge + message->MouseX;
	uint32_t y = controls->window->TopEdge + message->MouseY;

	if (controls->held || !controls->zoom ||
	    (controls->total[0] == controls->visible[0] &&
	     controls->total[1] == controls->visible[1]) ||
	    x - controls->draw.x >= controls->draw.w ||
	    y - controls->draw.y >= controls->draw.h)
		return;
	zz9k_view_stop_pan(controls);
	controls->drag.start_x = message->MouseX;
	controls->drag.start_y = message->MouseY;
	controls->drag.left = controls->top[0];
	controls->drag.top = controls->top[1];
	controls->drag.active = 1;
	ReportMouse(TRUE, controls->window);
}

static void zz9k_view_set_interval(ZZ9KViewControls *controls, int seconds)
{
	controls->interval = seconds;
	zz9k_view_cancel_timer(controls);
	zz9k_view_sync_menu(controls);
}

/* Combine notches that arrived during a draw. Scale only the final view. */
static void zz9k_view_zoom(ZZ9KViewControls *controls, int steps,
                           const struct IntuiMessage *wheel)
{
	controls->pending_zoom += steps;
	/* Copy before replying. The pointer can move during a slow decode. */
	controls->zoom_anchor.at_pointer = wheel != NULL;
	if (wheel) {
		controls->zoom_anchor.x = controls->window->LeftEdge + wheel->MouseX;
		controls->zoom_anchor.y = controls->window->TopEdge + wheel->MouseY;
	}
}

static void zz9k_view_wheel(ZZ9KViewControls *controls, int dy,
                            const struct IntuiMessage *message)
{
	if (!dy || controls->held || controls->drag.active)
		return;
	if (ItemAddress(controls->menu, ZZ9K_VIEW_MENU_WHEEL_ZOOM)->Flags & CHECKED)
		zz9k_view_zoom(controls, -dy, message);
	else if (controls->zoom)
		zz9k_view_pan(controls, 1, dy);
}

static void zz9k_view_queue(ZZ9KViewControls *controls,
                            ZZ9KPictureViewerAction action)
{
	switch (action) {
	case ZZ9K_PICTURE_VIEWER_ACTION_NONE:
		break;
	case ZZ9K_PICTURE_VIEWER_ACTION_REDRAW:
		controls->redraw = 1;
		break;
	case ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_IN:
	case ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_OUT:
		zz9k_view_zoom(controls, action == ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_IN ? 1 : -1,
		               NULL);
		break;
	case ZZ9K_PICTURE_VIEWER_ACTION_SLIDESHOW:
		controls->slideshow = !controls->slideshow && controls->navigable;
		zz9k_view_cancel_timer(controls);
		zz9k_view_sync_menu(controls);
		break;
	case ZZ9K_PICTURE_VIEWER_ACTION_INTERVAL_2:
		zz9k_view_set_interval(controls, 2);
		break;
	case ZZ9K_PICTURE_VIEWER_ACTION_INTERVAL_5:
		zz9k_view_set_interval(controls, 5);
		break;
	case ZZ9K_PICTURE_VIEWER_ACTION_INTERVAL_10:
		zz9k_view_set_interval(controls, 10);
		break;
	case ZZ9K_PICTURE_VIEWER_ACTION_INTERVAL_30:
		zz9k_view_set_interval(controls, 30);
		break;
	default:
		controls->action = action;
		break;
	}
}

static void zz9k_view_key(ZZ9KViewControls *controls, uint32_t vanilla,
                          uint32_t raw)
{
	/* Esc leaves fullscreen before it quits. */
	if (controls->fullscreen &&
	    (vanilla == 0x1bU || raw == ZZ9K_VIEW_RAWKEY_ESCAPE)) {
		zz9k_view_queue(controls, ZZ9K_PICTURE_VIEWER_ACTION_FULLSCREEN);
		return;
	}
	zz9k_view_queue(controls,
	                zz9k_picture_viewer_action_from_keys(vanilla, raw));
}

static void zz9k_view_raw_key(ZZ9KViewControls *controls,
                              const struct IntuiMessage *message)
{
	uint32_t code = message->Code;

	if (code & IECODE_UP_PREFIX)
		return;
	/* Older Intuition and NewMouse drivers send wheel notches as keys. */
	if (code == RAWKEY_WHEEL_UP || code == RAWKEY_WHEEL_DOWN) {
		zz9k_view_wheel(controls, code == RAWKEY_WHEEL_UP ? -1 : 1, message);
		return;
	}
	if (controls->zoom) {
		if (controls->drag.active && code >= ZZ9K_VIEW_RAWKEY_UP &&
		    code <= ZZ9K_VIEW_RAWKEY_LEFT)
			return;
		switch (code) {
		case ZZ9K_VIEW_RAWKEY_LEFT:
			zz9k_view_pan(controls, 0, -1);
			return;
		case ZZ9K_VIEW_RAWKEY_RIGHT:
			zz9k_view_pan(controls, 0, 1);
			return;
		case ZZ9K_VIEW_RAWKEY_UP:
			zz9k_view_pan(controls, 1, -1);
			return;
		case ZZ9K_VIEW_RAWKEY_DOWN:
			zz9k_view_pan(controls, 1, 1);
			return;
		default:
			break;
		}
	}
	zz9k_view_key(controls, 0U, code);
}

static void zz9k_view_menu_pick(ZZ9KViewControls *controls, UWORD number)
{
	/* Copy the chain before replying. Later menu use can change NextSelect. */
	controls->pick = controls->pick_count = 0;
	while (number != MENUNULL && controls->pick_count < sizeof(controls->picks)) {
		struct MenuItem *item = ItemAddress(controls->menu, number);

		if (!item)
			break;
		controls->picks[controls->pick_count++] = (UBYTE)(ULONG)GTMENUITEM_USERDATA(item);
		number = item->NextSelect;
	}
}

static void zz9k_view_message(ZZ9KViewControls *controls,
                              const struct IntuiMessage *message)
{
	switch (message->Class) {
	case IDCMP_CLOSEWINDOW:
		zz9k_view_queue(controls, ZZ9K_PICTURE_VIEWER_ACTION_QUIT);
		break;
	case IDCMP_REFRESHWINDOW:
		BeginRefresh(controls->window);
		EndRefresh(controls->window, TRUE);
		controls->redraw = 1;
		break;
	case IDCMP_NEWSIZE:
	case IDCMP_CHANGEWINDOW:
		zz9k_view_end_drag(controls);
		controls->redraw = 1;
		break;
	case IDCMP_INACTIVEWINDOW:
		zz9k_view_end_drag(controls);
		controls->held = 0;
		break;
	case IDCMP_MOUSEBUTTONS:
		if (message->Code == SELECTDOWN) {
			zz9k_view_begin_drag(controls, message);
		} else if (message->Code == SELECTUP && controls->drag.active) {
			/* The last move may have been dropped by Intuition's mouse queue. */
			controls->drag.x = message->MouseX;
			controls->drag.y = message->MouseY;
			controls->drag.moved = 1;
			zz9k_view_end_drag(controls);
		}
		break;
	case IDCMP_GADGETDOWN:
		zz9k_view_end_drag(controls);
		/* Stop updating the knob as soon as the user grabs it. */
		zz9k_view_stop_pan(controls);
		controls->held = 1;
		controls->scrolled = 1;
		break;
	case IDCMP_GADGETUP:
		controls->held = 0;
		controls->scrolled = 1;
		break;
	case IDCMP_MOUSEMOVE:
		if (controls->drag.active) {
			controls->drag.x = message->MouseX;
			controls->drag.y = message->MouseY;
			controls->drag.moved = 1;
		} else if (controls->held) {
			controls->scrolled = 1;
		}
		break;
	case IDCMP_IDCMPUPDATE:
		/* Read the bars once, after the queue has been emptied. */
		controls->scrolled = 1;
		break;
	case IDCMP_MENUPICK:
		/* The menu button can end a drag without a GADGETUP. */
		zz9k_view_end_drag(controls);
		controls->held = 0;
		zz9k_view_menu_pick(controls, message->Code);
		break;
	case IDCMP_VANILLAKEY:
		zz9k_view_key(controls, (uint32_t)message->Code, 0U);
		break;
	case IDCMP_EXTENDEDMOUSE:
		if (message->Code == IMSGCODE_INTUIWHEELDATA) {
			const struct IntuiWheelData *wheel = message->IAddress;
			zz9k_view_wheel(controls, wheel->WheelY, message);
		}
		break;
	case IDCMP_RAWKEY:
		zz9k_view_raw_key(controls, message);
		break;
	default:
		break;
	}
}

/* Arm the one-shot delay while idle; returns 1 when it has run out. */
static int zz9k_view_tick(ZZ9KViewControls *controls)
{
	struct IORequest *io = (struct IORequest *)&controls->timer;

	if (!controls->slideshow || controls->drag.active) {
		zz9k_view_cancel_timer(controls);
		return 0;
	}
	if (controls->timer_pending) {
		if (!CheckIO(io))
			return 0;
		controls->timer_pending = 0;
		if (WaitIO(io) != 0) {
			controls->slideshow = 0;
			zz9k_view_sync_menu(controls);
			return 0;
		}
		/* Don't change pictures under an open menu or a held knob. */
		if (!controls->held &&
		    !(controls->window->Flags & WFLG_MENUSTATE))
			return 1;
	}
	io->io_Error = 0;
	(void)SetSignal(0, 1UL << controls->timer_port->mp_SigBit);
	controls->timer.tr_node.io_Command = TR_ADDREQUEST;
	controls->timer.tr_time.tv_secs = (ULONG)controls->interval;
	controls->timer.tr_time.tv_micro = 0;
	SendIO(io);
	controls->timer_pending = 1;
	return 0;
}

static ZZ9KPictureViewerAction zz9k_view_next(ZZ9KViewControls *controls,
                                              uint32_t *x,
                                              uint32_t *y)
{
	struct MsgPort *port = controls->window->UserPort;
	int waited = 0;

	for (;;) {
		struct IntuiMessage *message;
		ZZ9KPictureViewerAction action;

		/* Leave later commands on the port until this one has run.
		 * Wheel notches and pointer motion still coalesce during a draw. */
		while (controls->action == ZZ9K_PICTURE_VIEWER_ACTION_NONE) {
			if (controls->pick < controls->pick_count) {
				zz9k_view_queue(controls, controls->picks[controls->pick++]);
				continue;
			}
			message = (struct IntuiMessage *)GetMsg(port);
			if (!message)
				break;
			zz9k_view_message(controls, message);
			ReplyMsg((struct Message *)message);
			if (controls->drag.moved && !controls->drag.active)
				break; /* Commit the release before another press. */
		}

		action = controls->action;
		if (action == ZZ9K_PICTURE_VIEWER_ACTION_QUIT)
			return action;
		if (controls->drag.moved) {
			/* Draw only the last position in the batch. Leave top[] alone
			 * until sync so both scrollbar knobs follow the picture. */
			controls->drag.moved = 0;
			*x = zz9k_view_drag_position(controls->drag.left,
				controls->drag.x - controls->drag.start_x,
				controls->total[0], controls->visible[0], controls->draw.w);
			*y = zz9k_view_drag_position(controls->drag.top,
				controls->drag.y - controls->drag.start_y,
				controls->total[1], controls->visible[1], controls->draw.h);
			if (*x != controls->top[0] || *y != controls->top[1])
				return ZZ9K_PICTURE_VIEWER_ACTION_REDRAW;
			if (!controls->drag.active)
				continue; /* Release at the edge: finish draining the port. */
		}
		/* Report a scroll first; a queued action waits for the next
		 * call. */
		if (controls->scrolled) {
			uint32_t left = zz9k_view_bar_top(controls, 0);
			uint32_t top = zz9k_view_bar_top(controls, 1);

			controls->scrolled = 0;
			if (left != controls->top[0] ||
			    top != controls->top[1]) {
				/* The knob takes over immediately, without easing or feedback. */
				zz9k_view_stop_pan(controls);
				*x = controls->top[0] = left;
				*y = controls->top[1] = top;
				return ZZ9K_PICTURE_VIEWER_ACTION_REDRAW;
			}
		}
		if (controls->pending_zoom || action != ZZ9K_PICTURE_VIEWER_ACTION_NONE) {
			zz9k_view_end_drag(controls);
			zz9k_view_stop_pan(controls);
			if (controls->pending_zoom) {
				controls->zoom_steps = controls->pending_zoom;
				controls->pending_zoom = 0;
				return controls->zoom_steps > 0 ? ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_IN
				                                : ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_OUT;
			}
			controls->action = ZZ9K_PICTURE_VIEWER_ACTION_NONE;
			return action;
		}
		if (controls->redraw)
			return ZZ9K_PICTURE_VIEWER_ACTION_REDRAW;
		if (zz9k_view_panning(&controls->pan[0]) ||
		    zz9k_view_panning(&controls->pan[1])) {
			uint32_t now = zz9k_view_now_us();

			/* Wait at most one retrace for a quick draw, even above
			 * 60 Hz. Drain input again after waiting. Large copies
			 * already take a frame or more, so don't delay them. */
			if (!waited && now - controls->last_frame_us < 15000U) {
				WaitTOF();
				waited = 1;
				continue;
			}
			waited = 0;
			controls->last_frame_us = now;
			*x = zz9k_view_pan_position(&controls->pan[0], controls->top[0], now);
			*y = zz9k_view_pan_position(&controls->pan[1], controls->top[1], now);
			if (*x != controls->top[0] || *y != controls->top[1])
				return ZZ9K_PICTURE_VIEWER_ACTION_REDRAW;
			continue;
		}
		/* Input was drained first, so a tick never starves it. */
		if (zz9k_view_tick(controls))
			return ZZ9K_PICTURE_VIEWER_ACTION_ADVANCE;
		Wait((1UL << port->mp_SigBit) |
		     (1UL << controls->timer_port->mp_SigBit));
	}
}

ZZ9KPictureViewerAction zz9k_view_wait(ZZ9KViewControls *controls,
                                       uint32_t *x,
                                       uint32_t *y)
{
	ZZ9KPictureViewerAction action;

	if (!controls || !controls->window || !x || !y)
		return ZZ9K_PICTURE_VIEWER_ACTION_QUIT;
	action = zz9k_view_next(controls, x, y);
	/* Start a full interval after drawing, not while decoding or in ASL. */
	zz9k_view_cancel_timer(controls);
	controls->menu_dirty = action != ZZ9K_PICTURE_VIEWER_ACTION_REDRAW;
	return action;
}
