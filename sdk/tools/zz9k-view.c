/*
 * ZZ9000 picture viewer with an AmigaOS picture DataType fallback.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k-jpeg-view.h"
#include "zz9k-picture-viewer.h"
#include "zz9k-png-view.h"
#include "zz9k-webp-view.h"
#include "zz9k/caps.h"
#include "zz9k/image.h"
#include "zz9k/host.h"
#include "zz9k/image_geometry.h"
#include "zz9k/text.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if ZZ9K_IMAGE_WINDOW_AMIGA
#include "zz9k-view-controls.h"
#include "zz9k-view-datatype.h"
#include <graphics/gfxbase.h>
#include <graphics/clip.h>
#include <graphics/layers.h>
#include <proto/graphics.h>
#include <proto/layers.h>
#include <libraries/asl.h>
#include <libraries/Picasso96.h>
#include <proto/asl.h>
#include <proto/Picasso96.h>
#include <workbench/startup.h>

/* Explicit initializers keep libnix from auto-opening these viewer-owned
 * bases under -fcommon. ASL and DataTypes are only needed on demand. */
struct Library *AslBase = NULL;
struct Library *GadToolsBase = NULL;
struct Library *DataTypesBase = NULL;
struct Library *P96Base = NULL;
struct Library *LayersBase = NULL;
struct GfxBase *GfxBase = NULL;
/* ASL and picture classes run on the caller's stack. */
unsigned long __stack = 65536UL;
#endif

typedef struct ZZ9KViewFiles {
	ZZ9KPictureViewerArgs args;
	int owned; /* Shell paths borrow argv; ASL and Workbench paths are copied. */
} ZZ9KViewFiles;

typedef struct ZZ9KViewer {
	ZZ9KContext *ctx;
	ZZ9KSurface framebuffer;
	ZZ9KImageWindow ui;
	ZZ9KViewFiles files;
	uint32_t index;
	ZZ9KPictureViewerImage image;
	ZZ9KViewPort view;
#if ZZ9K_IMAGE_WINDOW_AMIGA
	ZZ9KViewControls controls;
	struct BitMap *cache;
	ZZ9KFbRect cached_inner;
	struct Window *windowed;
	struct FileRequester *requester;
#endif
} ZZ9KViewer;

static int zz9k_view_require_cap(uint32_t caps, uint32_t bit)
{
	const char *name;

	if (zz9k_has_capability(caps, bit))
		return 1;
	name = zz9k_capability_name(bit);
	printf("zz9k-view: missing required capability: %s\n",
	       name ? name : "unknown");
	return 0;
}

static int zz9k_view_require_caps(uint32_t caps)
{
	return zz9k_view_require_cap(caps, ZZ9K_CAP_SHARED_ALLOC) &&
	       zz9k_view_require_cap(caps, ZZ9K_CAP_SERVICE_DISCOVERY) &&
	       zz9k_view_require_cap(caps, ZZ9K_CAP_IMAGE_DECODE) &&
	       zz9k_view_require_cap(caps, ZZ9K_CAP_SURFACES) &&
	       zz9k_view_require_cap(caps, ZZ9K_CAP_FRAMEBUFFER_SURFACE) &&
	       zz9k_view_require_cap(caps, ZZ9K_CAP_IMAGE_SCALE) &&
	       zz9k_view_require_cap(caps, ZZ9K_CAP_SURFACE_OPS);
}

static int zz9k_view_require_image_service(ZZ9KContext *ctx,
                                           uint32_t framebuffer_format)
{
	ZZ9KServiceInfo service;
	int status;

	if (!ctx)
		return 0;
	memset(&service, 0, sizeof(service));
	status = zz9k_query_service(ctx, ZZ9K_SERVICE_IMAGE, &service);
	if (status != ZZ9K_STATUS_OK) {
		printf("zz9k-view: image service query failed: %s (%d)\n",
		       zz9k_status_name(status), status);
		return 0;
	}
	if (!zz9k_picture_viewer_image_service_supported(
		    service.opcode_count, service.flags, framebuffer_format)) {
		printf("zz9k-view: image service does not support clipped "
		       "bilinear scaling for this framebuffer format\n");
		return 0;
	}
	return 1;
}

static ZZ9KContext *zz9k_view_open_card(ZZ9KSurface *framebuffer)
{
	ZZ9KContext *ctx;
	ZZ9KCaps caps;

	int status = zz9k_open(&ctx);

	if (status != ZZ9K_STATUS_OK) {
		printf("zz9k-view: SDK open failed: %s (%d)\n",
		       zz9k_status_name(status), status);
		return NULL;
	}
	if (zz9k_query_caps(ctx, &caps) == ZZ9K_STATUS_OK &&
	    zz9k_view_require_caps(caps.capability_bits) &&
	    zz9k_map_framebuffer_surface(ctx, framebuffer) == ZZ9K_STATUS_OK &&
	    zz9k_picture_viewer_framebuffer_format_supported(framebuffer->format) &&
	    zz9k_view_require_image_service(ctx, framebuffer->format))
		return ctx;

	zz9k_close(ctx);
	return NULL;
}

static int zz9k_view_read_header(const char *path,
                                 uint8_t *header,
                                 uint32_t header_capacity,
                                 uint32_t *bytes_read)
{
	FILE *file;
	size_t read_count;

	if (!path || !header || header_capacity == 0U || !bytes_read)
		return 0;

	file = fopen(path, "rb");
	if (!file) {
		printf("zz9k-view: failed to open '%s'\n", path);
		return 0;
	}
	read_count = fread(header, 1U, (size_t)header_capacity, file);
	if (ferror(file)) {
		printf("zz9k-view: failed to read '%s'\n", path);
		fclose(file);
		return 0;
	}
	fclose(file);
	*bytes_read = (uint32_t)read_count;
	return 1;
}

static int zz9k_view_decode_card(ZZ9KViewer *app, const char *path, int actual,
                                 ZZ9KPictureViewerImage *image)
{
	uint8_t header[ZZ9K_WEBP_HEADER_MIN_BYTES];
	uint32_t bytes_read;

	if (!app->ctx || !zz9k_view_read_header(path, header, sizeof(header), &bytes_read))
		return 0;
	switch (zz9k_picture_viewer_detect_codec(header, bytes_read)) {
	case ZZ9K_PICTURE_VIEWER_CODEC_JPEG:
		return zz9k_jpeg_decode_viewer_image(
			app->ctx, &app->framebuffer, path, actual, image);
	case ZZ9K_PICTURE_VIEWER_CODEC_PNG:
		return zz9k_png_decode_viewer_image(
			app->ctx, &app->framebuffer, path, image);
	case ZZ9K_PICTURE_VIEWER_CODEC_WEBP:
		return zz9k_webp_decode_viewer_image(
			app->ctx, &app->framebuffer, path, image);
	default:
		return 0;
	}
}

static int zz9k_view_format_window_title(
	char *title,
	size_t title_capacity,
	uint32_t index,
	uint32_t count,
	const ZZ9KPictureViewerImage *image)
{
	const char *codec;
	const char *base;
	int needed;

	if (!title || title_capacity == 0U || !image)
		return 0;
	if (zz9k_picture_viewer_format_title(
		    title, title_capacity, index + 1U, count, image)) {
		return 1;
	}

	codec = zz9k_picture_viewer_codec_name(image->codec);
	base = zz9k_picture_viewer_basename(image->path);
	needed = snprintf(title, title_capacity, "ZZ9000 View %lu/%lu %s - %s",
	                  (unsigned long)(index + 1U),
	                  (unsigned long)count, codec, base);
	if (needed > 0 && (size_t)needed < title_capacity)
		return 1;

	needed = snprintf(title, title_capacity, "ZZ9000 View %lu/%lu %s",
	                  (unsigned long)(index + 1U),
	                  (unsigned long)count, codec);
	return needed > 0 && (size_t)needed < title_capacity;
}

static void zz9k_view_free_image(ZZ9KViewer *app, ZZ9KPictureViewerImage *image)
{
#if ZZ9K_IMAGE_WINDOW_AMIGA
	if (image->datatype)
		zz9k_view_datatype_free(image);
#endif
	zz9k_picture_viewer_image_free(app->ctx, image);
}

static void zz9k_view_free_files(ZZ9KViewFiles *files)
{
	if (files->owned) {
		uint32_t i;
		for (i = 0; i < files->args.file_count; ++i)
			free((void *)files->args.files[i]);
		free(files->args.files);
	}
	memset(files, 0, sizeof(*files));
}

static void zz9k_view_title(ZZ9KViewer *app, uint32_t count)
{
	char title[ZZ9K_IMAGE_WINDOW_TITLE_MAX];
	int zoom = app->view.zoom;

#if ZZ9K_IMAGE_WINDOW_AMIGA
	/* The borderless window has no title. Its return refreshes the old one. */
	if (app->windowed)
		return;
#endif
	if (!zz9k_view_format_window_title(title, sizeof(title) - (zoom ? 10U : 0U),
	                                   app->index, count, &app->image))
		return;
	if (zoom) {
		size_t used = strlen(title);
		snprintf(title + used, sizeof(title) - used, "  [%d%%]", zoom);
	}
	zz9k_image_window_set_title(&app->ui, title);
}

#if ZZ9K_IMAGE_WINDOW_AMIGA
/* The framebuffer handle follows the current scanout, not our public
 * screen. Another screen of the same size can be in front during a slide. */
static int zz9k_view_owns_framebuffer(ZZ9KViewer *app)
{
	struct BitMap *bitmap = app->ui.screen->RastPort.BitMap;
	ZZ9KSurface live;

	return P96Base && p96GetBitMapAttr(bitmap, P96BMA_ISONBOARD) &&
	       zz9k_map_framebuffer_surface(app->ctx, &live) == ZZ9K_STATUS_OK &&
	       live.data && p96GetBitMapAttr(bitmap, P96BMA_MEMORY) == (ULONG)live.data &&
	       p96GetBitMapAttr(bitmap, P96BMA_BYTESPERROW) == live.pitch &&
	       live.width == app->framebuffer.width &&
	       live.height == app->framebuffer.height &&
	       live.format == app->framebuffer.format;
}

static void zz9k_view_drop_cache(ZZ9KViewer *app)
{
	if (app->cache) {
		WaitBlit();
		p96FreeBitMap(app->cache);
		app->cache = NULL;
	}
}

static int zz9k_view_cache_fits(ZZ9KViewer *app)
{
	const ZZ9KFbRect *inner = &app->ui.inner;
	struct Screen *screen = app->ui.screen;
	ULONG bpp = p96GetBitMapAttr(screen->RastPort.BitMap, P96BMA_BYTESPERPIXEL);
	ULONG bytes, board, largest = 0;
	struct TagItem tags[] = {
		{P96BD_LargestFreeMemory, (ULONG)&largest}, {TAG_DONE, 0}
	};

	/* Allow for P96's Fast RAM backing store as well as the board copy. */
	if (!bpp)
		return 0;
	bytes = ((inner->w * bpp + 63U) & ~63U) * inner->h;
	if (bytes > 8U * 1024U * 1024U ||
	    AvailMem(MEMF_FAST) < bytes + 4U * 1024U * 1024U ||
	    AvailMem(MEMF_FAST | MEMF_LARGEST) < bytes)
		return 0;

	board = p96GetModeIDAttr(GetVPModeID(&screen->ViewPort), P96IDA_BOARDNUMBER);
	return p96GetBoardDataTagList(board, tags) == 1 && largest >= bytes;
}

static int zz9k_view_fully_visible(const ZZ9KImageWindow *ui)
{
	ZZ9KFbRect visible;
	uint32_t count;

	return zz9k_image_window_visible_clips(ui, &ui->inner, &visible, 1, &count) &&
	       count == 1 && !memcmp(&visible, &ui->inner, sizeof(visible));
}

static void zz9k_view_cache_drawn(ZZ9KViewer *app)
{
	struct Window *w = app->ui.window;
	struct BitMap *screen = w->RPort->BitMap;
	const ZZ9KFbRect *inner = &app->ui.inner;
	ZZ9KFbRect current;
	int copied = 0;

	if (!LayersBase || !zz9k_view_cache_fits(app))
		return;

	app->cache = p96AllocBitMap(inner->w, inner->h, GetBitMapAttr(screen, BMA_DEPTH),
	                            BMF_LOADBITMAP, screen, p96GetBitMapAttr(screen, P96BMA_RGBFORMAT));
	if (!app->cache)
		return;

	/* The render may have taken several ticks. Never save a window that
	 * moved, was damaged or became covered while we were scaling. */
	if (p96GetBitMapAttr(app->cache, P96BMA_ISONBOARD) &&
	    zz9k_view_owns_framebuffer(app)) {
		LockLayer(0, w->WLayer);
		if (!(w->WLayer->Flags & LAYERREFRESH) &&
		    zz9k_image_window_inner_rect(&app->framebuffer, &app->ui, &current) &&
		    !memcmp(&current, inner, sizeof(current)) &&
		    zz9k_view_fully_visible(&app->ui)) {
			copied = BltBitMap(screen, inner->x, inner->y, app->cache,
			                   0, 0, inner->w, inner->h, 0xc0, 0xff, NULL) > 0;
			app->cached_inner = *inner;
		}
		UnlockLayer(w->WLayer);
	}
	if (!copied)
		zz9k_view_drop_cache(app);
}

static int zz9k_view_restore_cache(ZZ9KViewer *app, const ZZ9KViewPort *view)
{
	struct Window *w = app->ui.window;
	const ZZ9KFbRect *inner = &app->ui.inner;

	if (!app->cache || app->view.zoom != view->zoom ||
	    memcmp(&app->view.source, &view->source, sizeof(view->source)) ||
	    memcmp(&app->view.draw, &view->draw, sizeof(view->draw)) ||
	    memcmp(&app->cached_inner, inner, sizeof(*inner)) ||
	    !p96GetBitMapAttr(app->cache, P96BMA_ISONBOARD))
		return 0;

	/* The RastPort clips to the window even on a partial exposure. */
	BltBitMapRastPort(app->cache, 0, 0, w->RPort, w->BorderLeft, w->BorderTop,
	                  inner->w, inner->h, 0xc0);
	app->view.reusable = view->zoom > 100 && zz9k_view_fully_visible(&app->ui);
	return 1;
}
#endif

static int zz9k_view_layout(ZZ9KViewer *app, const ZZ9KPictureViewerImage *image,
                            int zoom, uint32_t x, uint32_t y,
                            const ZZ9KViewAnchor *anchor, ZZ9KViewPort *view)
{
	if (!zz9k_image_window_inner_rect(&app->framebuffer, &app->ui, &app->ui.inner) ||
	    !zz9k_picture_viewer_layout(view, &app->ui.inner, image->width,
	                                image->height, zoom, x, y))
		return 0;
	if (anchor && zoom)
		zz9k_picture_viewer_anchor(view, &app->view, image->width, image->height,
		                           anchor);
	return 1;
}

static int zz9k_view_draw(ZZ9KViewer *app, ZZ9KPictureViewerImage *image,
                          int zoom, uint32_t x, uint32_t y,
                          const ZZ9KViewAnchor *anchor)
{
	ZZ9KViewPort view;
	int card = 1;
	int status;

#if ZZ9K_IMAGE_WINDOW_AMIGA
	/* Even a simultaneous scrollbar or drag update must repaint damage.
	 * A failed attempt must not make the old screen pixels reusable. */
	if (app->controls.redraw || image != &app->image) {
		app->view.reusable = 0;
		app->controls.redraw = 0;
	}
#endif
	if (!zz9k_view_layout(app, image, zoom, x, y, anchor, &view))
		return 0;

#if ZZ9K_IMAGE_WINDOW_AMIGA
	card = (!image->datatype || zz9k_view_datatype_can_upload(image)) &&
	       zz9k_view_owns_framebuffer(app);
	if (card && image == &app->image && zz9k_view_restore_cache(app, &view))
		return 1;
	zz9k_view_drop_cache(app);
	if (card && image->datatype) {
		int uploaded = image->surface_allocated;
		card = zz9k_view_datatype_use_surface(app->ctx, image, &view);
		/* Readback can take seconds. The window or front screen may
		 * have changed since we chose the surface. */
		if (!uploaded && (card || !zz9k_view_datatype_can_upload(image))) {
			if (!zz9k_view_layout(app, image, zoom, x, y, anchor, &view))
				return 0;
			card = card && zz9k_view_owns_framebuffer(app);
		}
	}
	if (!card && !image->datatype) {
		app->view.reusable = 0;
		return 0;
	}
#endif
	if (card) {
		const ZZ9KViewPort *previous = NULL;
#if ZZ9K_IMAGE_WINDOW_AMIGA
		if (image == &app->image)
			previous = &app->view;
#endif
		status = zz9k_picture_viewer_render_image(app->ctx, &app->framebuffer,
		                                          &app->ui, image, previous, &view);
		if (status != ZZ9K_STATUS_OK) {
			app->view.reusable = 0;
			printf("zz9k-view: render failed for '%s': %s (%d)\n",
			       image->path, zz9k_status_name(status), status);
#if ZZ9K_IMAGE_WINDOW_AMIGA
			if (!image->datatype)
				return 0;
			/* Draw this picture from its DataType bitmap from now on. */
			zz9k_free_surface(app->ctx, image->surface.handle);
			image->surface_allocated = 0;
			zz9k_view_datatype_disable_upload(image);
			card = 0;
#else
			return 0;
#endif
		}
	}
#if ZZ9K_IMAGE_WINDOW_AMIGA
	if (!card) {
		view.reusable = 0;
		if (!zz9k_view_datatype_draw(&app->ui, image, &view))
			return 0;
	} else if (view.reusable && zoom != 100 &&
	           (image != &app->image || zoom != app->view.zoom ||
	            (view.source.x == app->view.source.x && view.source.y == app->view.source.y))) {
		/* Don't allocate and copy a new bitmap on every step of a pan. */
		zz9k_view_cache_drawn(app);
	}
#endif
	app->view = view;
	return 1;
}

/* Commit a replacement only after its first successful draw. */
static int zz9k_view_show(ZZ9KViewer *app, const ZZ9KPictureViewerArgs *args,
                          uint32_t index, int zoom, const ZZ9KViewAnchor *anchor)
{
	const char *path = args->files[index];
	ZZ9KPictureViewerImage candidate;

#if ZZ9K_IMAGE_WINDOW_AMIGA
	zz9k_view_drop_cache(app);
#endif
	zz9k_picture_viewer_image_init(&candidate);
	if (!zz9k_view_decode_card(app, path, zoom != 0, &candidate) ||
	    !zz9k_view_draw(app, &candidate, zoom, 0, 0, anchor)) {
		zz9k_view_free_image(app, &candidate);
#if ZZ9K_IMAGE_WINDOW_AMIGA
		if (!zz9k_view_datatype_load(app->ctx, &app->framebuffer, &app->ui,
		                             path, &candidate))
			return 0;
		if (!zz9k_view_draw(app, &candidate, zoom, 0, 0, anchor)) {
			zz9k_view_free_image(app, &candidate);
			return 0;
		}
#else
		return 0;
#endif
	}

	zz9k_view_free_image(app, &app->image);
	app->image = candidate;
	app->index = index;
	zz9k_view_title(app, args->file_count);
	return 1;
}

static int zz9k_view_open_files(ZZ9KViewer *app, ZZ9KViewFiles *files)
{
	uint32_t i;

	for (i = 0; i < files->args.file_count; ++i) {
		if (zz9k_view_show(app, &files->args, i, app->view.zoom, NULL)) {
			zz9k_view_free_files(&app->files);
			app->files = *files;
			memset(files, 0, sizeof(*files));
			return 1;
		}
	}
	return 0;
}

#if ZZ9K_IMAGE_WINDOW_AMIGA
static void zz9k_view_error(ZZ9KViewer *app, const char *message)
{
	struct EasyStruct request = {
		sizeof(struct EasyStruct), 0, (STRPTR)"ZZ9000 View",
		(STRPTR)message, (STRPTR)"OK"
	};
	EasyRequestArgs(app->ui.window, &request, NULL, NULL);
}

static int zz9k_view_collect_files(ZZ9KViewFiles *files, const struct WBArg *args,
                                   uint32_t count, const char *drawer)
{
	char path[1024];
	uint32_t i;

	files->args.files = calloc(count, sizeof(*files->args.files));
	if (!files->args.files)
		return 0;
	files->owned = 1;
	for (i = 0; i < count; ++i) {
		char *copy;
		if (args[i].wa_Lock) {
			if (!NameFromLock(args[i].wa_Lock, (STRPTR)path, sizeof(path)))
				continue;
		} else {
			if (strlen(drawer) >= sizeof(path))
				continue;
			strcpy(path, drawer);
		}
		if (!args[i].wa_Name || !args[i].wa_Name[0] ||
		    !AddPart((STRPTR)path, args[i].wa_Name, sizeof(path)))
			continue;
		copy = malloc(strlen(path) + 1U);
		if (!copy) {
			zz9k_view_free_files(files);
			return 0;
		}
		files->args.files[files->args.file_count++] = strcpy(copy, path);
	}
	return files->args.file_count != 0;
}

/* 0 means cancelled, -1 means the request or load failed. */
static int zz9k_view_request(ZZ9KViewer *app)
{
	ZZ9KViewFiles selection = {0};
	struct FileRequester *fr;
	struct WBArg single;
	struct TagItem parent[] = {
		{ASLFR_Window, (ULONG)app->ui.window}, {TAG_DONE, 0}
	};
	int opened;

	if (!AslBase)
		AslBase = OpenLibrary((CONST_STRPTR)"asl.library", 39);
	if (AslBase && !app->requester) {
		app->requester = AllocAslRequestTags(
			ASL_FileRequest,
			ASLFR_SleepWindow, TRUE, ASLFR_TitleText, (ULONG)"Open Picture",
			ASLFR_DoMultiSelect, TRUE, ASLFR_DoPatterns, TRUE, TAG_DONE);
	}
	fr = app->requester;
	if (!fr) {
		zz9k_view_error(app, "Cannot open the ASL file requester.");
		return -1;
	}
	if (!AslRequest(fr, parent))
		return 0;

	single.wa_Lock = 0;
	single.wa_Name = fr->fr_File;
	opened = zz9k_view_collect_files(&selection,
		fr->fr_NumArgs ? fr->fr_ArgList : &single,
		fr->fr_NumArgs ? fr->fr_NumArgs : 1, (const char *)fr->fr_Drawer) &&
		zz9k_view_open_files(app, &selection);
	zz9k_view_free_files(&selection);
	if (!opened) {
		zz9k_view_error(app, "No pictures in this selection could be displayed.");
		return -1;
	}
	return 1;
}

static int zz9k_view_navigate(ZZ9KViewer *app, int previous)
{
	const ZZ9KPictureViewerArgs *args = &app->files.args;
	uint32_t index = app->index;

	for (;;) {
		index = previous ? zz9k_picture_viewer_previous_index(index, args->file_count)
		                 : zz9k_picture_viewer_next_index(index, args->file_count);
		if (index == app->index)
			return 0;
		if (zz9k_view_show(app, args, index, app->view.zoom, NULL))
			return 1;
	}
}

/* Stay on the public screen: the SDK framebuffer and remapped DataType
 * bitmaps still belong to it. Keep the original window and its gadgets. */
static int zz9k_view_toggle_fullscreen(ZZ9KViewer *app)
{
	ZZ9KImageWindow *ui = &app->ui;
	struct Window *full;

	if (app->windowed) {
		full = ui->window;
		zz9k_view_controls_window(&app->controls, app->windowed, 0);
		ui->window = app->windowed;
		app->windowed = NULL;
		CloseWindow(full);
		WindowToFront(ui->window);
		ActivateWindow(ui->window);
	} else {
		full = OpenWindowTags(NULL,
			WA_PubScreen, (ULONG)ui->screen,
			WA_Left, 0, WA_Top, 0,
			WA_Width, ui->screen->Width, WA_Height, ui->screen->Height,
			WA_Borderless, TRUE, WA_Activate, TRUE,
			WA_SimpleRefresh, TRUE, WA_NewLookMenus, TRUE,
			WA_IDCMP, IDCMP_REFRESHWINDOW | IDCMP_CHANGEWINDOW |
			          IDCMP_RAWKEY | IDCMP_VANILLAKEY | IDCMP_MENUPICK |
			          IDCMP_MOUSEBUTTONS | IDCMP_MOUSEMOVE | IDCMP_INACTIVEWINDOW |
			          (ui->window->IDCMPFlags & IDCMP_EXTENDEDMOUSE),
			TAG_DONE);
		if (!full)
			return 0;
		if (!zz9k_view_controls_window(&app->controls, full, 1)) {
			CloseWindow(full);
			return 0;
		}
		app->windowed = ui->window;
		ui->window = full;
	}
	app->view.reusable = 0;
	return 1;
}

static void zz9k_view_run(ZZ9KViewer *app)
{
	ZZ9KViewControls *controls = &app->controls;
	int draw_failed = 0;

	for (;;) {
		uint32_t x = app->view.source.x, y = app->view.source.y;
		int zoom = app->view.zoom;
		const ZZ9KViewAnchor center = {0};
		const ZZ9KViewAnchor *anchor = NULL;
		ZZ9KPictureViewerAction action;

		zz9k_view_controls_sync(controls, &app->view, app->image.width,
		                        app->image.height, app->files.args.file_count);
		action = zz9k_view_wait(controls, &x, &y);
		if (action != ZZ9K_PICTURE_VIEWER_ACTION_REDRAW)
			draw_failed = 0;
		switch (action) {
		case ZZ9K_PICTURE_VIEWER_ACTION_QUIT:
			return;
		case ZZ9K_PICTURE_VIEWER_ACTION_OPEN:
			if (zz9k_view_request(app) < 0)
				controls->redraw = 1;
			continue;
		case ZZ9K_PICTURE_VIEWER_ACTION_ADVANCE:
		case ZZ9K_PICTURE_VIEWER_ACTION_PREVIOUS:
		case ZZ9K_PICTURE_VIEWER_ACTION_NEXT:
			if (app->files.args.file_count > 1 &&
			    !zz9k_view_navigate(app, action == ZZ9K_PICTURE_VIEWER_ACTION_PREVIOUS)) {
				controls->slideshow = 0;
				controls->redraw = 1;
			}
			continue;
		case ZZ9K_PICTURE_VIEWER_ACTION_FULLSCREEN:
			if (!zz9k_view_toggle_fullscreen(app)) {
				zz9k_view_error(app, "Cannot open the fullscreen window.");
				continue;
			}
			anchor = &center;
			break;
		case ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_IN:
		case ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_OUT:
			zoom = zz9k_picture_viewer_zoom_steps(&app->view, controls->zoom_steps);
			if (zoom == app->view.zoom)
				continue;
			anchor = &controls->zoom_anchor;
			break;
		case ZZ9K_PICTURE_VIEWER_ACTION_ACTUAL:
			zoom = 100;
			if (app->view.zoom)
				anchor = &center;
			break;
		case ZZ9K_PICTURE_VIEWER_ACTION_FIT:
			zoom = 0;
			break;
		case ZZ9K_PICTURE_VIEWER_ACTION_REDRAW:
			break;
		default:
			continue;
		}
		if (zoom && app->image.preview_width) {
			if (!zz9k_view_show(app, &app->files.args, app->index, zoom, anchor)) {
				controls->redraw = 1;
				zz9k_view_error(app, "Cannot load this picture at full resolution.");
			}
			continue;
		}
		if (!zz9k_view_draw(app, &app->image, zoom, x, y, anchor)) {
			if (action == ZZ9K_PICTURE_VIEWER_ACTION_FULLSCREEN && app->windowed) {
				zz9k_view_toggle_fullscreen(app);
				controls->redraw = 1;
			}
			/* Dismissing a requester exposes a SimpleRefresh window.
			 * Don't open another requester if that repaint fails too. */
			if (!draw_failed)
				zz9k_view_error(app, "Cannot redraw this picture.");
			draw_failed = 1;
			if (action != ZZ9K_PICTURE_VIEWER_ACTION_REDRAW)
				controls->redraw = 1;
			continue;
		}
		draw_failed = 0;
		if (action != ZZ9K_PICTURE_VIEWER_ACTION_REDRAW)
			zz9k_view_title(app, app->files.args.file_count);
	}
}
#endif

int main(int argc, char **argv)
{
	ZZ9KViewer app = {0};
	ZZ9KViewFiles initial = {0};
	ZZ9KImageWindowConfig config;
	int rc = 1;

#if ZZ9K_IMAGE_WINDOW_AMIGA
	if (!argc) {
		struct WBStartup *wb = (struct WBStartup *)argv;
		if (wb->sm_NumArgs > 1 &&
		    !zz9k_view_collect_files(&initial, wb->sm_ArgList + 1,
		                             wb->sm_NumArgs - 1, ""))
			goto cleanup;
	} else
#endif
	if (!zz9k_picture_viewer_parse_args(argc, argv, &initial.args)) {
		printf("usage: zz9k-view [picture ...]\n");
		return 2;
	}

	app.ctx = zz9k_view_open_card(&app.framebuffer);
	if (!app.ctx)
		printf("zz9k-view: using installed picture DataTypes only\n");
	zz9k_image_window_config_init(&config, "ZZ9000 View", 180, 120, 1, 1,
	                              180, 120, 32, 48);
	config.menus = 1;
	/* Card draws skip covered pixels. Ask for a redraw on exposure rather
	 * than restoring the stale pixels saved before a pan or file change. */
	config.simple_refresh = 1;
	if (!zz9k_image_window_open(app.ctx ? &app.framebuffer : NULL, &config, &app.ui))
		goto cleanup;
#if ZZ9K_IMAGE_WINDOW_AMIGA
	if (!app.ctx) {
		app.framebuffer.width = app.ui.screen->Width;
		app.framebuffer.height = app.ui.screen->Height;
	}
	GfxBase = (struct GfxBase *)OpenLibrary((CONST_STRPTR)"graphics.library", 39);
	if (!GfxBase || !zz9k_view_controls_open(&app.controls, &app.ui))
		goto cleanup;
	if (app.ctx)
		P96Base = OpenLibrary((CONST_STRPTR)"Picasso96API.library", 2U);
	if (P96Base)
		LayersBase = OpenLibrary((CONST_STRPTR)"layers.library", 39);

	if (!initial.args.file_count) {
		int result = zz9k_view_request(&app);
		if (result <= 0) {
			rc = result < 0;
			goto cleanup;
		}
	} else
#endif
	if (!zz9k_view_open_files(&app, &initial)) {
		printf("zz9k-view: no displayable images found\n");
#if ZZ9K_IMAGE_WINDOW_AMIGA
		zz9k_view_error(&app, "No pictures in this selection could be displayed.");
#endif
		goto cleanup;
	}

#if ZZ9K_IMAGE_WINDOW_AMIGA
	zz9k_view_run(&app);
#endif
	rc = 0;
cleanup:
#if ZZ9K_IMAGE_WINDOW_AMIGA
	zz9k_view_drop_cache(&app);
	if (LayersBase)
		CloseLibrary(LayersBase);
#endif
	zz9k_view_free_image(&app, &app.image);
	zz9k_view_free_files(&app.files);
	zz9k_view_free_files(&initial);
#if ZZ9K_IMAGE_WINDOW_AMIGA
	if (app.requester)
		FreeAslRequest(app.requester);
	if (AslBase)
		CloseLibrary(AslBase);
	if (app.windowed)
		zz9k_view_toggle_fullscreen(&app);
	zz9k_view_controls_close(&app.controls);
	if (P96Base)
		CloseLibrary(P96Base);
	if (GfxBase)
		CloseLibrary((struct Library *)GfxBase);
#endif
	zz9k_image_window_close(&app.ui);
	zz9k_close(app.ctx);
	return rc;
}
