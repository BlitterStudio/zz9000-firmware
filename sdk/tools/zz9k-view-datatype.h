/*
 * Amiga picture DataTypes back end for zz9k-view (AmigaOS only).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ZZ9K_VIEW_DATATYPE_H
#define ZZ9K_VIEW_DATATYPE_H

#include "zz9k-picture-viewer.h"

/*
 * The caller keeps graphics.library V39 open. ui->screen must be locked
 * before loading and stay locked until the image is freed. image->path
 * borrows the path argument. A failed load leaves image untouched.
 *
 * ctx may be NULL. A load copies nothing to the card; see
 * zz9k_view_datatype_use_surface().
 */
int zz9k_view_datatype_load(ZZ9KContext *ctx, const ZZ9KSurface *framebuffer,
                            ZZ9KImageWindow *ui, const char *path,
                            ZZ9KPictureViewerImage *image);
int zz9k_view_datatype_draw(ZZ9KImageWindow *ui,
                            const ZZ9KPictureViewerImage *image,
                            const ZZ9KViewPort *view);
void zz9k_view_datatype_free(ZZ9KPictureViewerImage *image);

/*
 * The three calls below need an image loaded by zz9k_view_datatype_load().
 *
 * zz9k_view_datatype_can_upload() is true while the picture may be drawn from
 * a card surface, whether or not that surface exists yet.
 *
 * zz9k_view_datatype_use_surface() may only be called while it is true and the
 * window's screen owns the framebuffer. It returns 1 when the caller should
 * draw image->surface for this view, copying the picture there first if needed;
 * zz9k_picture_viewer_image_free() releases the surface. It returns 0 when
 * zz9k_view_datatype_draw() should draw the view: a 1:1 view of a bitmap in
 * card memory, or a failed copy, after which the picture stays ineligible.
 *
 * A caller that frees a surface which failed to draw clears
 * image->surface_allocated and calls zz9k_view_datatype_disable_upload().
 */
int zz9k_view_datatype_can_upload(const ZZ9KPictureViewerImage *image);
int zz9k_view_datatype_use_surface(ZZ9KContext *ctx,
                                   ZZ9KPictureViewerImage *image,
                                   const ZZ9KViewPort *view);
void zz9k_view_datatype_disable_upload(ZZ9KPictureViewerImage *image);

#endif
