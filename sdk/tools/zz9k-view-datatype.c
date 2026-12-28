/*
 * Amiga picture DataTypes back end for zz9k-view.
 *
 * picture.datatype loads the file and remaps it to the window's screen; the
 * resulting bitmap is kept and blitted (1:1) or scaled with BitMapScale (fit
 * and zoom).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k-view-datatype.h"

#include <clib/alib_protos.h>
#include <datatypes/datatypes.h>
#include <datatypes/datatypesclass.h>
#include <datatypes/pictureclass.h>
#include <exec/memory.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <graphics/scale.h>
#include <graphics/view.h>
#include <intuition/classusr.h>
#include <intuition/gadgetclass.h>
#include <proto/datatypes.h>
#include <proto/graphics.h>
#include <stdio.h>
#include <string.h>

#define ZZ9K_VIEW_DT_COPY 0xc0UL
#define ZZ9K_VIEW_DT_COOKIE_CUT 0xe0UL
/* Largest size or scale factor BitMapScale() accepts. */
#define ZZ9K_VIEW_DT_SCALE_MAX 16383U

typedef struct ZZ9KViewDatatype {
	Object *object;
	/* The picture to draw: owned by the object, or composite. */
	struct BitMap *bitmap;
	/* Transparent pictures flattened onto black. */
	struct BitMap *composite;
	struct BitMap *scaled;
	/* What scaled holds: this source rectangle at this size. */
	ZZ9KFbRect scaled_source;
	uint32_t scaled_width, scaled_height;
	struct ColorMap *colormap;
	LONG obtained_pen;
	UBYTE black_pen;
} ZZ9KViewDatatype;

static void zz9k_view_datatype_destroy(ZZ9KViewDatatype *datatype)
{
	if (datatype->bitmap)
		WaitBlit();
	if (datatype->scaled)
		FreeBitMap(datatype->scaled);
	if (datatype->composite)
		FreeBitMap(datatype->composite);
	if (datatype->object)
		DisposeDTObject(datatype->object);
	if (datatype->obtained_pen >= 0)
		ReleasePen(datatype->colormap, (ULONG)datatype->obtained_pen);
	FreeMem(datatype, sizeof(*datatype));
	CloseLibrary(DataTypesBase);
}

/* Flattening once at load keeps drawing free of mask scaling. */
static int zz9k_view_datatype_flatten(ZZ9KViewDatatype *datatype,
                                      PLANEPTR mask,
                                      uint32_t width,
                                      uint32_t height)
{
	struct RastPort rast_port;
	ULONG depth;

	depth = GetBitMapAttr(datatype->bitmap, BMA_DEPTH);
	datatype->composite = AllocBitMap(width, height, depth, BMF_CLEAR,
	                                  datatype->bitmap);
	if (!datatype->composite)
		return 0;

	InitRastPort(&rast_port);
	rast_port.BitMap = datatype->composite;
	/* A cleared deep bitmap is already black; a palette one holds pen 0. */
	if (depth <= 8U) {
		SetAPen(&rast_port, datatype->black_pen);
		RectFill(&rast_port, 0, 0, (LONG)width - 1, (LONG)height - 1);
	}
	BltMaskBitMapRastPort(datatype->bitmap, 0, 0, &rast_port, 0, 0,
	                      (LONG)width, (LONG)height,
	                      ZZ9K_VIEW_DT_COOKIE_CUT, mask);
	WaitBlit();
	datatype->bitmap = datatype->composite;
	return 1;
}

int zz9k_view_datatype_load(ZZ9KImageWindow *ui, const char *path,
                            ZZ9KPictureViewerImage *image)
{
	ZZ9KViewDatatype *datatype;
	struct Library *library;
	struct BitMapHeader *header = 0;
	PLANEPTR mask = 0;
	struct gpLayout layout;

	if (!ui || !ui->screen || !path || !image)
		return 0;

	library = OpenLibrary((CONST_STRPTR)"datatypes.library", 39L);
	if (!library) {
		printf("zz9k-view: open datatypes.library V39 failed\n");
		return 0;
	}
	DataTypesBase = library;

	datatype = (ZZ9KViewDatatype *)AllocMem(sizeof(*datatype), MEMF_CLEAR);
	if (!datatype) {
		printf("zz9k-view: out of memory loading '%s'\n", path);
		CloseLibrary(DataTypesBase);
		return 0;
	}

	/* Take black before the picture claims pens for its own colors. */
	datatype->colormap = ui->screen->ViewPort.ColorMap;
	datatype->obtained_pen = ObtainBestPenA(datatype->colormap,
	                                        0UL, 0UL, 0UL, 0);
	datatype->black_pen = (UBYTE)(datatype->obtained_pen >= 0 ?
		datatype->obtained_pen :
		FindColor(datatype->colormap, 0UL, 0UL, 0UL, -1L));

	datatype->object = NewDTObject(
		(APTR)path,
		DTA_SourceType, DTST_FILE,
		DTA_GroupID, GID_PICTURE,
		PDTA_Screen, (ULONG)ui->screen,
		PDTA_Remap, TRUE,
		PDTA_DestMode, PMODE_V43,
		PDTA_UseFriendBitMap, TRUE,
		PDTA_FreeSourceBitMap, TRUE,
		TAG_END);
	if (!datatype->object) {
		printf("zz9k-view: no picture datatype could load '%s' "
		       "(IoErr %ld)\n", path, (long)IoErr());
		zz9k_view_datatype_destroy(datatype);
		return 0;
	}

	memset(&layout, 0, sizeof(layout));
	layout.MethodID = DTM_PROCLAYOUT;
	layout.gpl_Initial = 1;
	(void)DoMethodA(datatype->object, (Msg)&layout);

	(void)GetDTAttrs(datatype->object,
	                 PDTA_BitMapHeader, (ULONG)&header,
	                 PDTA_DestBitMap, (ULONG)&datatype->bitmap,
	                 PDTA_MaskPlane, (ULONG)&mask,
	                 TAG_END);
	if (!datatype->bitmap) {
		(void)GetDTAttrs(datatype->object,
		                 PDTA_BitMap, (ULONG)&datatype->bitmap,
		                 TAG_END);
	}
	if (!header || header->bmh_Width == 0U || header->bmh_Height == 0U ||
	    !datatype->bitmap) {
		printf("zz9k-view: picture datatype produced no bitmap for "
		       "'%s'\n", path);
		zz9k_view_datatype_destroy(datatype);
		return 0;
	}
	if (mask && !zz9k_view_datatype_flatten(datatype, mask,
	                                        header->bmh_Width,
	                                        header->bmh_Height)) {
		printf("zz9k-view: out of bitmap memory loading '%s'\n", path);
		zz9k_view_datatype_destroy(datatype);
		return 0;
	}

	image->codec = ZZ9K_PICTURE_VIEWER_CODEC_DATATYPE;
	image->path = path;
	image->width = header->bmh_Width;
	image->height = header->bmh_Height;
	image->datatype = datatype;
	return 1;
}

static int zz9k_view_datatype_scale(ZZ9KViewDatatype *datatype,
                                    const ZZ9KViewPort *view)
{
	struct BitScaleArgs scale;
	struct BitMap *bitmap = datatype->bitmap;
	int same_size = datatype->scaled &&
	                datatype->scaled_width == view->draw.w &&
	                datatype->scaled_height == view->draw.h;

	if (same_size && !memcmp(&datatype->scaled_source, &view->source,
	                         sizeof(view->source)))
		return 1;

	if (view->source.x + view->source.w > ZZ9K_VIEW_DT_SCALE_MAX ||
	    view->source.y + view->source.h > ZZ9K_VIEW_DT_SCALE_MAX ||
	    view->draw.w > ZZ9K_VIEW_DT_SCALE_MAX ||
	    view->draw.h > ZZ9K_VIEW_DT_SCALE_MAX) {
		printf("zz9k-view: picture too large to scale\n");
		return 0;
	}

	/* BitMapScale() ignores layers, so scale off screen, then blit. Panning
	 * keeps the size and so the bitmap. */
	if (datatype->scaled)
		WaitBlit();
	if (!same_size) {
		if (datatype->scaled)
			FreeBitMap(datatype->scaled);
		datatype->scaled = AllocBitMap(view->draw.w, view->draw.h,
		                               GetBitMapAttr(bitmap, BMA_DEPTH),
		                               0UL, bitmap);
		if (!datatype->scaled) {
			printf("zz9k-view: out of bitmap memory scaling picture\n");
			return 0;
		}
	}

	memset(&scale, 0, sizeof(scale));
	scale.bsa_SrcX = (UWORD)view->source.x;
	scale.bsa_SrcY = (UWORD)view->source.y;
	scale.bsa_SrcWidth = (UWORD)view->source.w;
	scale.bsa_SrcHeight = (UWORD)view->source.h;
	scale.bsa_XSrcFactor = (UWORD)view->source.w;
	scale.bsa_YSrcFactor = (UWORD)view->source.h;
	scale.bsa_XDestFactor = (UWORD)view->draw.w;
	scale.bsa_YDestFactor = (UWORD)view->draw.h;
	scale.bsa_SrcBitMap = bitmap;
	scale.bsa_DestBitMap = datatype->scaled;
	BitMapScale(&scale);
	datatype->scaled_source = view->source;
	datatype->scaled_width = view->draw.w;
	datatype->scaled_height = view->draw.h;
	return 1;
}

int zz9k_view_datatype_draw(ZZ9KImageWindow *ui,
                            const ZZ9KPictureViewerImage *image,
                            const ZZ9KViewPort *view)
{
	ZZ9KViewDatatype *datatype = image->datatype;
	struct BitMap *bitmap = datatype->bitmap;
	struct RastPort *rp = ui->window->RPort;
	ZZ9KFbRect margins[4];
	unsigned i, count;
	LONG dx = (LONG)ui->window->BorderLeft - (LONG)ui->inner.x;
	LONG dy = (LONG)ui->window->BorderTop - (LONG)ui->inner.y;
	/* The scaled bitmap already starts at the source rectangle. */
	LONG source_x = (LONG)view->source.x;
	LONG source_y = (LONG)view->source.y;

	if (view->source.w != view->draw.w || view->source.h != view->draw.h) {
		if (!zz9k_view_datatype_scale(datatype, view))
			return 0;
		bitmap = datatype->scaled;
		source_x = source_y = 0;
	}
	count = zz9k_picture_viewer_margins(&ui->inner, &view->draw, margins);
	if (count)
		SetAPen(rp, datatype->black_pen);
	for (i = 0; i < count; ++i) {
		LONG x = dx + (LONG)margins[i].x;
		LONG y = dy + (LONG)margins[i].y;
		RectFill(rp, x, y, x + (LONG)margins[i].w - 1, y + (LONG)margins[i].h - 1);
	}
	BltBitMapRastPort(bitmap, source_x, source_y,
	                  rp, dx + (LONG)view->draw.x, dy + (LONG)view->draw.y,
	                  (LONG)view->draw.w, (LONG)view->draw.h, ZZ9K_VIEW_DT_COPY);
	return 1;
}

void zz9k_view_datatype_free(ZZ9KPictureViewerImage *image)
{
	if (!image || !image->datatype)
		return;
	zz9k_view_datatype_destroy((ZZ9KViewDatatype *)image->datatype);
	image->datatype = 0;
}
