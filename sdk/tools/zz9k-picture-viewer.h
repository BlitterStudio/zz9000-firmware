/*
 * Shared picture viewer helpers for ZZ9000 SDK tools.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ZZ9K_PICTURE_VIEWER_H
#define ZZ9K_PICTURE_VIEWER_H

#include "zz9k-image-window.h"
#include "zz9k/host.h"
#include "zz9k/surface.h"
#include <stddef.h>
#include <stdint.h>

typedef enum ZZ9KPictureViewerCodec {
	ZZ9K_PICTURE_VIEWER_CODEC_UNKNOWN = 0,
	ZZ9K_PICTURE_VIEWER_CODEC_JPEG,
	ZZ9K_PICTURE_VIEWER_CODEC_PNG,
	ZZ9K_PICTURE_VIEWER_CODEC_WEBP,
	ZZ9K_PICTURE_VIEWER_CODEC_DATATYPE
} ZZ9KPictureViewerCodec;

typedef enum ZZ9KPictureViewerAction {
	ZZ9K_PICTURE_VIEWER_ACTION_NONE = 0,
	ZZ9K_PICTURE_VIEWER_ACTION_QUIT,
	ZZ9K_PICTURE_VIEWER_ACTION_NEXT,
	ZZ9K_PICTURE_VIEWER_ACTION_PREVIOUS,
	ZZ9K_PICTURE_VIEWER_ACTION_REDRAW,
	ZZ9K_PICTURE_VIEWER_ACTION_OPEN,
	ZZ9K_PICTURE_VIEWER_ACTION_FIT,
	ZZ9K_PICTURE_VIEWER_ACTION_ACTUAL,
	ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_IN,
	ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_OUT,
	ZZ9K_PICTURE_VIEWER_ACTION_FULLSCREEN,
	ZZ9K_PICTURE_VIEWER_ACTION_SLIDESHOW,
	ZZ9K_PICTURE_VIEWER_ACTION_ADVANCE,
	ZZ9K_PICTURE_VIEWER_ACTION_INTERVAL_2,
	ZZ9K_PICTURE_VIEWER_ACTION_INTERVAL_5,
	ZZ9K_PICTURE_VIEWER_ACTION_INTERVAL_10,
	ZZ9K_PICTURE_VIEWER_ACTION_INTERVAL_30
} ZZ9KPictureViewerAction;

typedef struct ZZ9KPictureViewerArgs {
	const char **files;
	uint32_t file_count;
} ZZ9KPictureViewerArgs;

typedef struct ZZ9KPictureViewerImage {
	ZZ9KPictureViewerCodec codec;
	const char *path;
	uint32_t width;
	uint32_t height;
	ZZ9KSurface surface;
	int surface_allocated;
	/* A reduced JPEG has fewer decoded pixels than the original. */
	uint32_t preview_width;
	uint32_t preview_height;
	void *datatype;
} ZZ9KPictureViewerImage;

typedef struct ZZ9KViewPort {
	int zoom;          /* 0 = Fit, otherwise percent; 100 = Actual Size */
	int fit_by_width;  /* The other axis may have been clamped to one pixel. */
	ZZ9KFbRect source; /* Image pixels */
	ZZ9KFbRect draw;   /* Screen pixels */
	int reusable;      /* Last draw produced a fully visible, reusable picture. */
} ZZ9KViewPort;

typedef struct ZZ9KViewAnchor {
	int at_pointer; /* Otherwise keep the center of the previous view. */
	uint32_t x, y;  /* Screen coordinates at the time of the wheel event. */
} ZZ9KViewAnchor;

/* x and y request the top left image pixel and are clamped to the picture. */
int zz9k_picture_viewer_layout(ZZ9KViewPort *view, const ZZ9KFbRect *inner,
                               uint32_t width, uint32_t height,
                               int zoom, uint32_t x, uint32_t y);

/* Keep the same image pixel at the anchor, subject to the scroll limits. */
void zz9k_picture_viewer_anchor(ZZ9KViewPort *view,
                                const ZZ9KViewPort *previous,
                                uint32_t width, uint32_t height,
                                const ZZ9KViewAnchor *anchor);
/* Signed steps from the current or fitted scale. Positive zooms in. */
int zz9k_picture_viewer_zoom_steps(const ZZ9KViewPort *view, int steps);

/* Split the part of a clip outside its intersection with the picture. */
unsigned zz9k_picture_viewer_margins(const ZZ9KFbRect *clip,
                                     const ZZ9KFbRect *visible,
                                     ZZ9KFbRect margins[4]);

ZZ9KPictureViewerCodec zz9k_picture_viewer_detect_codec(
	const uint8_t *bytes,
	uint32_t length);
const char *zz9k_picture_viewer_codec_name(ZZ9KPictureViewerCodec codec);
int zz9k_picture_viewer_parse_args(int argc,
                                   char **argv,
                                   ZZ9KPictureViewerArgs *args);
const char *zz9k_picture_viewer_basename(const char *path);
int zz9k_picture_viewer_format_title(
	char *title,
	size_t title_capacity,
	uint32_t index,
	uint32_t count,
	const ZZ9KPictureViewerImage *image);
uint32_t zz9k_picture_viewer_next_index(uint32_t index, uint32_t count);
uint32_t zz9k_picture_viewer_previous_index(uint32_t index, uint32_t count);
ZZ9KPictureViewerAction zz9k_picture_viewer_action_from_keys(
	uint32_t vanilla_key,
	uint32_t raw_key);
uint32_t zz9k_picture_viewer_decode_format(void);
int zz9k_picture_viewer_framebuffer_format_supported(uint32_t format);
int zz9k_picture_viewer_framebuffer_requires_conversion(uint32_t format);
int zz9k_picture_viewer_image_service_supported(uint32_t opcode_count,
                                                uint32_t service_flags,
                                                uint32_t framebuffer_format);
void zz9k_picture_viewer_image_init(ZZ9KPictureViewerImage *image);
void zz9k_picture_viewer_image_free(ZZ9KContext *ctx,
                                    ZZ9KPictureViewerImage *image);
/*
 * Build the unscaled blit for a visible part of view->draw. Returns 0 when the
 * picture needs the scaler: Fit, a zoom other than 100%, a reduced preview or a
 * format conversion.
 */
int zz9k_picture_viewer_build_copy_desc(ZZ9KSurfaceCopyDesc *desc,
                                        const ZZ9KSurface *framebuffer,
                                        const ZZ9KPictureViewerImage *image,
                                        const ZZ9KViewPort *view,
                                        const ZZ9KFbRect *visible);
/* Map the pixels common to two views of the same image to screen coordinates. */
int zz9k_picture_viewer_scroll_rects(const ZZ9KViewPort *previous,
                                     const ZZ9KViewPort *view,
                                     ZZ9KFbRect *from, ZZ9KFbRect *to);
int zz9k_picture_viewer_render_image(ZZ9KContext *ctx,
                                     const ZZ9KSurface *framebuffer,
                                     const ZZ9KImageWindow *ui,
                                     const ZZ9KPictureViewerImage *image,
                                     const ZZ9KViewPort *previous,
                                     ZZ9KViewPort *view);

#endif
