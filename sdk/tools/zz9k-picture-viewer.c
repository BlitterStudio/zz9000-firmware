/*
 * Shared picture viewer helpers for ZZ9000 SDK tools.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k-picture-viewer.h"

#include "zz9k/caps.h"
#include "zz9k/image.h"
#include "zz9k/image_geometry.h"
#include <stdio.h>
#include <string.h>
#if ZZ9K_IMAGE_WINDOW_AMIGA
#include <proto/graphics.h>
#endif

#define ZZ9K_VIEW_RAWKEY_BACKSPACE 0x41U
#define ZZ9K_VIEW_RAWKEY_RETURN 0x44U
#define ZZ9K_VIEW_RAWKEY_ESCAPE 0x45U
#define ZZ9K_VIEW_RAWKEY_UP 0x4cU
#define ZZ9K_VIEW_RAWKEY_DOWN 0x4dU
#define ZZ9K_VIEW_RAWKEY_RIGHT 0x4eU
#define ZZ9K_VIEW_RAWKEY_LEFT 0x4fU
#define ZZ9K_VIEW_SCROLL_MIN_PIXELS (828U * 526U)

ZZ9KPictureViewerCodec zz9k_picture_viewer_detect_codec(
	const uint8_t *bytes,
	uint32_t length)
{
	static const uint8_t png_signature[8] = {
		0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a
	};

	if (!bytes)
		return ZZ9K_PICTURE_VIEWER_CODEC_UNKNOWN;
	if (length >= 3U &&
	    bytes[0] == 0xffU && bytes[1] == 0xd8U && bytes[2] == 0xffU) {
		return ZZ9K_PICTURE_VIEWER_CODEC_JPEG;
	}
	if (length >= (uint32_t)sizeof(png_signature) &&
	    memcmp(bytes, png_signature, sizeof(png_signature)) == 0) {
		return ZZ9K_PICTURE_VIEWER_CODEC_PNG;
	}
	if (zz9k_webp_parse_header(bytes, length, NULL) == ZZ9K_WEBP_PARSE_READY) {
		return ZZ9K_PICTURE_VIEWER_CODEC_WEBP;
	}
	return ZZ9K_PICTURE_VIEWER_CODEC_UNKNOWN;
}

const char *zz9k_picture_viewer_codec_name(ZZ9KPictureViewerCodec codec)
{
	switch (codec) {
	case ZZ9K_PICTURE_VIEWER_CODEC_JPEG:
		return "JPEG";
	case ZZ9K_PICTURE_VIEWER_CODEC_PNG:
		return "PNG";
	case ZZ9K_PICTURE_VIEWER_CODEC_WEBP:
		return "WebP";
	case ZZ9K_PICTURE_VIEWER_CODEC_DATATYPE:
		return "DataType";
	default:
		return "unknown";
	}
}

int zz9k_picture_viewer_parse_args(int argc,
                                   char **argv,
                                   ZZ9KPictureViewerArgs *args)
{
	uint32_t i;

	if (!argv || !args || argc < 1)
		return 0;

	for (i = 1U; i < (uint32_t)argc; i++) {
		if (!argv[i] || argv[i][0] == '\0' || argv[i][0] == '-')
			return 0;
	}

	args->files = (const char **)&argv[1];
	args->file_count = (uint32_t)(argc - 1);
	return 1;
}

const char *zz9k_picture_viewer_basename(const char *path)
{
	const char *base;
	const char *cursor;

	if (!path)
		return "";

	base = path;
	for (cursor = path; *cursor; cursor++) {
		if (*cursor == '/' || *cursor == '\\' || *cursor == ':')
			base = cursor + 1;
	}
	return base;
}

int zz9k_picture_viewer_format_title(
	char *title,
	size_t title_capacity,
	uint32_t index,
	uint32_t count,
	const ZZ9KPictureViewerImage *image)
{
	int needed;

	if (!title || title_capacity == 0U || !image)
		return 0;

	needed = snprintf(title, title_capacity,
	                  "ZZ9000 View %lu/%lu %s %lu x %lu - %s",
	                  (unsigned long)index,
	                  (unsigned long)count,
	                  zz9k_picture_viewer_codec_name(image->codec),
	                  (unsigned long)image->width,
	                  (unsigned long)image->height,
	                  zz9k_picture_viewer_basename(image->path));
	return needed > 0 && (size_t)needed < title_capacity;
}

uint32_t zz9k_picture_viewer_next_index(uint32_t index, uint32_t count)
{
	if (count <= 1U)
		return 0U;
	if (index >= count - 1U)
		return 0U;
	return index + 1U;
}

uint32_t zz9k_picture_viewer_previous_index(uint32_t index, uint32_t count)
{
	if (count <= 1U)
		return 0U;
	if (index == 0U || index >= count)
		return count - 1U;
	return index - 1U;
}

ZZ9KPictureViewerAction zz9k_picture_viewer_action_from_keys(
	uint32_t vanilla_key,
	uint32_t raw_key)
{
	if (vanilla_key == 'q' || vanilla_key == 'Q' ||
	    vanilla_key == 0x1bU || raw_key == ZZ9K_VIEW_RAWKEY_ESCAPE) {
		return ZZ9K_PICTURE_VIEWER_ACTION_QUIT;
	}
	if (vanilla_key == ' ' || raw_key == ZZ9K_VIEW_RAWKEY_DOWN ||
	    raw_key == ZZ9K_VIEW_RAWKEY_RIGHT) {
		return ZZ9K_PICTURE_VIEWER_ACTION_NEXT;
	}
	if (vanilla_key == 0x08U || raw_key == ZZ9K_VIEW_RAWKEY_BACKSPACE ||
	    raw_key == ZZ9K_VIEW_RAWKEY_UP ||
	    raw_key == ZZ9K_VIEW_RAWKEY_LEFT) {
		return ZZ9K_PICTURE_VIEWER_ACTION_PREVIOUS;
	}
	if (vanilla_key == 'o' || vanilla_key == 'O')
		return ZZ9K_PICTURE_VIEWER_ACTION_OPEN;
	if (vanilla_key == 'f' || vanilla_key == 'F')
		return ZZ9K_PICTURE_VIEWER_ACTION_FIT;
	if (vanilla_key == '1')
		return ZZ9K_PICTURE_VIEWER_ACTION_ACTUAL;
	if (vanilla_key == 'r' || vanilla_key == 'R')
		return ZZ9K_PICTURE_VIEWER_ACTION_REDRAW;
	if (vanilla_key == '+' || vanilla_key == '=')
		return ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_IN;
	if (vanilla_key == '-')
		return ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_OUT;
	if (vanilla_key == '\r' || raw_key == ZZ9K_VIEW_RAWKEY_RETURN)
		return ZZ9K_PICTURE_VIEWER_ACTION_FULLSCREEN;
	if (vanilla_key == 's' || vanilla_key == 'S')
		return ZZ9K_PICTURE_VIEWER_ACTION_SLIDESHOW;

	return ZZ9K_PICTURE_VIEWER_ACTION_NONE;
}

uint32_t zz9k_picture_viewer_decode_format(void)
{
	return zz9k_surface_native_rtg_format();
}

int zz9k_picture_viewer_framebuffer_format_supported(uint32_t format)
{
	return format == zz9k_picture_viewer_decode_format() ||
	       format == ZZ9K_SURFACE_FORMAT_RGB565 ||
	       format == ZZ9K_SURFACE_FORMAT_RGB555;
}

int zz9k_picture_viewer_framebuffer_requires_conversion(uint32_t format)
{
	return zz9k_picture_viewer_framebuffer_format_supported(format) &&
	       format != zz9k_picture_viewer_decode_format();
}

int zz9k_picture_viewer_image_service_supported(uint32_t opcode_count,
                                                uint32_t service_flags,
                                                uint32_t framebuffer_format)
{
	if (!zz9k_picture_viewer_framebuffer_format_supported(
		    framebuffer_format) ||
	    !zz9k_image_service_supports_clipped_scale(
		    opcode_count, service_flags, ZZ9K_SCALE_BILINEAR)) {
		return 0;
	}
	return !zz9k_picture_viewer_framebuffer_requires_conversion(
		       framebuffer_format) ||
	       zz9k_has_service_flag(
		       service_flags,
		       ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BGRA_TO_RGB555_RGB565);
}

void zz9k_picture_viewer_image_init(ZZ9KPictureViewerImage *image)
{
	if (image)
		memset(image, 0, sizeof(*image));
}

void zz9k_picture_viewer_image_free(ZZ9KContext *ctx,
                                    ZZ9KPictureViewerImage *image)
{
	if (!image)
		return;
	if (ctx && image->surface_allocated && image->surface.handle != 0U &&
	    image->surface.handle != ZZ9K_INVALID_HANDLE)
		zz9k_free_surface(ctx, image->surface.handle);
	zz9k_picture_viewer_image_init(image);
}

/*
 * One axis of a zoomed view: the whole image pixels that fit in room screen
 * pixels, and the screen pixels they cover. Rounding down keeps the scale exact
 * and leaves a margin narrower than one magnified pixel.
 */
static void zz9k_picture_viewer_layout_axis(uint32_t room, uint32_t size,
                                            uint32_t zoom, uint32_t position,
                                            uint32_t *source_position,
                                            uint32_t *source_length,
                                            uint32_t *draw_length)
{
	uint32_t length = room * 100U / zoom;
	uint32_t drawn;

	if (length == 0U)
		length = 1U;
	if (length > size)
		length = size;
	drawn = length * zoom / 100U;
	*source_length = length;
	*source_position = position < size - length ? position : size - length;
	*draw_length = drawn == 0U ? 1U : drawn < room ? drawn : room;
}

int zz9k_picture_viewer_layout(ZZ9KViewPort *view, const ZZ9KFbRect *inner,
                               uint32_t width, uint32_t height,
                               int zoom, uint32_t x, uint32_t y)
{
	ZZ9KFbRect *src;

	if (!view || !inner || !inner->w || !inner->h || !width || !height ||
	    zoom < 0)
		return 0;
	view->zoom = zoom;
	view->fit_by_width = !zoom && (uint64_t)width * inner->h >= (uint64_t)height * inner->w;
	view->reusable = 0;
	src = &view->source;
	if (!zoom) {
		*src = (ZZ9KFbRect){0, 0, width, height};
		return zz9k_image_window_choose_draw_rect_in_area(
			inner, width, height, &view->draw);
	}

	zz9k_picture_viewer_layout_axis(inner->w, width, (uint32_t)zoom, x,
	                                &src->x, &src->w, &view->draw.w);
	zz9k_picture_viewer_layout_axis(inner->h, height, (uint32_t)zoom, y,
	                                &src->y, &src->h, &view->draw.h);
	view->draw.x = inner->x + (inner->w - view->draw.w) / 2U;
	view->draw.y = inner->y + (inner->h - view->draw.h) / 2U;
	return 1;
}

/* Match the scaler: nearest uses the full extents, while bilinear maps
 * the first and last screen pixels onto the first and last source pixels. */
static uint32_t zz9k_view_sample(uint32_t pixel, uint32_t origin,
                                 uint32_t drawn, uint32_t length, int zoom)
{
	if (pixel <= origin || drawn == 1U)
		return 0;
	if (pixel - origin >= drawn)
		return length - 1U;
	if (zoom >= 100)
		return (uint32_t)((uint64_t)(pixel - origin) * length / drawn);
	return (uint32_t)(((uint64_t)(pixel - origin) * (length - 1U) +
	                   (drawn - 1U) / 2U) / (drawn - 1U));
}

static uint32_t zz9k_view_origin(uint32_t target, uint32_t offset, uint32_t limit)
{
	if (target <= offset)
		return 0;
	return target - offset < limit ? target - offset : limit;
}

void zz9k_picture_viewer_anchor(ZZ9KViewPort *view,
                                const ZZ9KViewPort *previous,
                                uint32_t width, uint32_t height,
                                const ZZ9KViewAnchor *anchor)
{
	const ZZ9KFbRect *old = &previous->source, *before = &previous->draw;
	const ZZ9KFbRect *after = &view->draw;
	ZZ9KFbRect *src = &view->source;
	uint32_t x = old->w / 2U, y = old->h / 2U;
	uint32_t dx = src->w / 2U, dy = src->h / 2U;

	/* The black margins have no image pixel to follow. */
	if (anchor->at_pointer && anchor->x - before->x < before->w &&
	    anchor->y - before->y < before->h) {
		x = zz9k_view_sample(anchor->x, before->x, before->w, old->w, previous->zoom);
		y = zz9k_view_sample(anchor->y, before->y, before->h, old->h, previous->zoom);
		dx = zz9k_view_sample(anchor->x, after->x, after->w, src->w, view->zoom);
		dy = zz9k_view_sample(anchor->y, after->y, after->h, src->h, view->zoom);
	}
	src->x = zz9k_view_origin(old->x + x, dx, width - src->w);
	src->y = zz9k_view_origin(old->y + y, dy, height - src->h);
}

int zz9k_picture_viewer_zoom_steps(const ZZ9KViewPort *view, int steps)
{
	static const uint16_t levels[] = {
		1, 2, 5, 10, 12, 16, 25, 33, 50, 67, 75,
		100, 125, 150, 200, 300, 400, 600, 800, 1200, 1600
	};
	const unsigned count = sizeof(levels) / sizeof(levels[0]);
	/* The current percentage is scale / pixels, compared without rounding. */
	uint32_t scale = (uint32_t)view->zoom;
	uint32_t pixels = 1U;
	unsigned i;

	if (!view->zoom) {
		/* The unconstrained axis may have rounded either down or up. */
		if (view->fit_by_width) {
			scale = view->draw.w * 100U;
			pixels = view->source.w;
		} else {
			scale = view->draw.h * 100U;
			pixels = view->source.h;
		}
	}
	if (steps > 0) {
		for (i = 0; i < count; ++i) {
			if (levels[i] * pixels > scale &&
			    (--steps == 0 || i == count - 1))
				return levels[i];
		}
	} else if (steps < 0) {
		for (i = count; i-- > 0U;) {
			if (levels[i] * pixels < scale &&
			    (++steps == 0 || i == 0))
				return levels[i];
		}
	}
	return view->zoom;
}

unsigned zz9k_picture_viewer_margins(const ZZ9KFbRect *clip,
                                     const ZZ9KFbRect *visible,
                                     ZZ9KFbRect margins[4])
{
	unsigned n = 0;
	uint32_t right, bottom;

	if (!visible) {
		margins[0] = *clip;
		return 1;
	}

	right = visible->x + visible->w;
	bottom = visible->y + visible->h;
	if (visible->y > clip->y)
		margins[n++] = (ZZ9KFbRect){clip->x, clip->y, clip->w, visible->y - clip->y};
	if (bottom < clip->y + clip->h)
		margins[n++] = (ZZ9KFbRect){clip->x, bottom, clip->w, clip->y + clip->h - bottom};
	if (visible->x > clip->x)
		margins[n++] = (ZZ9KFbRect){clip->x, visible->y, visible->x - clip->x, visible->h};
	if (right < clip->x + clip->w)
		margins[n++] = (ZZ9KFbRect){right, visible->y, clip->x + clip->w - right, visible->h};
	return n;
}

static int zz9k_picture_viewer_can_copy(const ZZ9KSurface *framebuffer,
                                        const ZZ9KPictureViewerImage *image,
                                        const ZZ9KViewPort *view)
{
	/* A reduced preview has to be scaled even at Actual Size. */
	return view->zoom == 100 && !image->preview_width &&
	       image->surface.format == framebuffer->format;
}

int zz9k_picture_viewer_build_copy_desc(ZZ9KSurfaceCopyDesc *desc,
                                        const ZZ9KSurface *framebuffer,
                                        const ZZ9KPictureViewerImage *image,
                                        const ZZ9KViewPort *view,
                                        const ZZ9KFbRect *visible)
{
	if (!zz9k_picture_viewer_can_copy(framebuffer, image, view))
		return 0;

	*desc = (ZZ9KSurfaceCopyDesc){
		.src_surface = image->surface.handle,
		.dst_surface = framebuffer->handle,
		.src_x = view->source.x + (visible->x - view->draw.x),
		.src_y = view->source.y + (visible->y - view->draw.y),
		.dst_x = visible->x,
		.dst_y = visible->y,
		.width = visible->w,
		.height = visible->h,
	};
	return 1;
}

/* A nearest-neighbour pan can reuse pixels only when the sample grid
 * shifts by a whole number of screen pixels. Use the actual extents,
 * not the nominal zoom: rounding a window dimension changes the ratio. */
static int zz9k_view_scroll_axis(uint32_t old, uint32_t next, uint32_t length,
                                 uint32_t drawn, uint32_t *from, uint32_t *to)
{
	uint32_t shift = old < next ? next - old : old - next;

	if (shift >= length)
		return 0;
	if (shift && length != drawn) {
		/* At or above 1:1 both extents fit in a window dimension. */
		uint32_t scaled = shift * drawn;
		shift = scaled / length;
		if (shift * length != scaled)
			return 0;
	}
	if (old < next)
		*from += shift;
	else
		*to += shift;
	return 1;
}

int zz9k_picture_viewer_scroll_rects(const ZZ9KViewPort *previous,
                                     const ZZ9KViewPort *view,
                                     ZZ9KFbRect *from, ZZ9KFbRect *to)
{
	const ZZ9KFbRect *src = &view->source, *draw = &view->draw;

	if (!previous || !previous->reusable || view->zoom < 100 ||
	    previous->zoom != view->zoom ||
	    previous->source.w != src->w || previous->source.h != src->h ||
	    memcmp(&previous->draw, draw, sizeof(*draw)) ||
	    (previous->source.x == src->x && previous->source.y == src->y))
		return 0;

	*from = *to = *draw;
	if (!zz9k_view_scroll_axis(previous->source.x, src->x, src->w, draw->w,
	                            &from->x, &to->x) ||
	    !zz9k_view_scroll_axis(previous->source.y, src->y, src->h, draw->h,
	                            &from->y, &to->y))
		return 0;
	from->w = to->w = draw->w - (from->x - draw->x) - (to->x - draw->x);
	from->h = to->h = draw->h - (from->y - draw->y) - (to->y - draw->y);
	return 1;
}

int zz9k_picture_viewer_render_image(ZZ9KContext *ctx,
                                     const ZZ9KSurface *framebuffer,
                                     const ZZ9KImageWindow *ui,
                                     const ZZ9KPictureViewerImage *image,
                                     const ZZ9KViewPort *previous,
                                     ZZ9KViewPort *view)
{
	ZZ9KSurfaceCopyDesc copy;
	ZZ9KSurfaceFillDesc fill;
	int copy_supported = 1;
	ZZ9KFbRect clips[ZZ9K_IMAGE_WINDOW_MAX_VISIBLE_CLIPS];
	ZZ9KFbRect visible, margins[4], source;
	uint32_t clip_count;
	uint32_t i;
	int status;

	if (!ctx || !framebuffer || !ui || !image || !view ||
	    !image->surface.handle ||
	    image->surface.handle == ZZ9K_INVALID_HANDLE) {
		return ZZ9K_STATUS_BAD_REQUEST;
	}
	if (!zz9k_image_window_visible_clips(
		    ui, &ui->inner, clips, ZZ9K_IMAGE_WINDOW_MAX_VISIBLE_CLIPS,
		    &clip_count)) {
		return ZZ9K_STATUS_INTERNAL_ERROR;
	}

#if ZZ9K_IMAGE_WINDOW_AMIGA
	/* A cached redraw or pan must start with a complete view. */
	if (clip_count == 1 && !memcmp(&clips[0], &ui->inner, sizeof(ui->inner))) {
		ZZ9KFbRect from, to;

		view->reusable = view->zoom != 100 ||
		                 (view->draw.w * view->draw.h >= ZZ9K_VIEW_SCROLL_MIN_PIXELS &&
		                  !memcmp(&ui->inner, &view->draw, sizeof(view->draw)) &&
		                  zz9k_picture_viewer_can_copy(framebuffer, image, view));
		if (view->reusable && !image->preview_width &&
		    zz9k_picture_viewer_scroll_rects(previous, view, &from, &to)) {
			struct Window *w = ui->window;

			/* P96 moves the overlap. Finish it before the SDK overwrites
			 * its source with the newly exposed row and/or column strip. */
			ClipBlit(w->RPort, from.x - w->LeftEdge, from.y - w->TopEdge,
			         w->RPort, to.x - w->LeftEdge, to.y - w->TopEdge,
			         to.w, to.h, 0xc0);
			WaitBlit();
			clip_count = zz9k_picture_viewer_margins(&ui->inner, &to, clips);
		}
	}
#else
	(void)previous;
#endif

	source = view->source;
	if (image->preview_width) {
		/* Only Fit retains a reduced JPEG. Explicit zoom reloads the original. */
		source.w = image->preview_width;
		source.h = image->preview_height;
	}

	for (i = 0U; i < clip_count; i++) {
		int intersects = zz9k_image_window_intersect_rect(
			&clips[i], &view->draw, &visible);
		unsigned j, count = zz9k_picture_viewer_margins(
			&clips[i], intersects ? &visible : NULL, margins);

		for (j = 0; j < count; ++j) {
			if (!zz9k_image_window_build_framebuffer_fill_desc(
				    &fill, &margins[j], zz9k_surface_color_rgb(0U, 0U, 0U), 0U))
				return ZZ9K_STATUS_BAD_REQUEST;
			status = zz9k_fill_surface(ctx, &fill);
			if (status != ZZ9K_STATUS_OK)
				return status;
		}
		if (!intersects)
			continue;
		if (copy_supported &&
		    zz9k_picture_viewer_build_copy_desc(&copy, framebuffer, image,
		                                        view, &visible)) {
			status = zz9k_copy_surface(ctx, &copy);
			if (status == ZZ9K_STATUS_OK)
				continue;
			if (status != ZZ9K_STATUS_UNSUPPORTED)
				return status;
			copy_supported = 0;
		}
		status = zz9k_image_window_scale_sliced(
			ctx, image->surface.handle, &source,
			&view->draw, &visible,
			view->zoom >= 100 ? ZZ9K_SCALE_NEAREST : ZZ9K_SCALE_BILINEAR);
		if (status != ZZ9K_STATUS_OK)
			return status;
	}

	return ZZ9K_STATUS_OK;
}
