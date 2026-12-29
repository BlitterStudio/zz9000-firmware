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
 */
int zz9k_view_datatype_load(ZZ9KImageWindow *ui, const char *path,
                            ZZ9KPictureViewerImage *image);
int zz9k_view_datatype_draw(ZZ9KImageWindow *ui,
                            const ZZ9KPictureViewerImage *image,
                            const ZZ9KViewPort *view);
void zz9k_view_datatype_free(ZZ9KPictureViewerImage *image);

#endif
