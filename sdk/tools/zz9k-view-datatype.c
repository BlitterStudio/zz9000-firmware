/*
 * Amiga picture DataTypes back end for zz9k-view.
 *
 * picture.datatype loads the file and remaps it to the window's screen; the
 * resulting bitmap is kept and blitted (1:1) or scaled with BitMapScale (fit
 * and zoom). When the card can draw the window, an opaque picture is also read
 * back with PDTM_READPIXELARRAY into a card surface, which the caller draws
 * like a card-decoded picture. That waits for the first draw that gains from
 * it: a 1:1 blit of a bitmap already in card memory needs no copy. The bitmap
 * stays as the fallback.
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
#include <proto/Picasso96.h>
#include <proto/datatypes.h>
#include <proto/graphics.h>
#include <stdio.h>
#include <string.h>

#define ZZ9K_VIEW_DT_COPY 0xc0UL
#define ZZ9K_VIEW_DT_COOKIE_CUT 0xe0UL
/* Largest size or scale factor BitMapScale() accepts. */
#define ZZ9K_VIEW_DT_SCALE_MAX 16383U
/* CPU-visible surface the pixels pass through on their way to card memory. */
#define ZZ9K_VIEW_DT_BAND_BYTES (128U * 1024U)

typedef struct ZZ9KViewDatatype {
	Object *object;
	struct BitMap *bitmap; /* Borrowed until the next readback. */
	/* Transparent pictures flattened onto black. */
	struct BitMap *composite;
	struct BitMap *scaled;
	/* What scaled holds: this source rectangle at this size. */
	ZZ9KFbRect scaled_source;
	uint32_t scaled_width, scaled_height;
	struct ColorMap *colormap;
	LONG obtained_pen;
	UBYTE black_pen;
	int can_upload;
} ZZ9KViewDatatype;

static struct BitMap *zz9k_view_datatype_bitmap(ZZ9KViewDatatype *datatype)
{
	struct BitMap *bitmap = datatype->bitmap;

	if (datatype->composite)
		return datatype->composite;

	if (!bitmap)
		(void)GetDTAttrs(datatype->object,
		                 PDTA_DestBitMap, (ULONG)&bitmap,
		                 TAG_END);
	if (!bitmap)
		(void)GetDTAttrs(datatype->object,
		                 PDTA_BitMap, (ULONG)&bitmap,
		                 TAG_END);
	datatype->bitmap = bitmap;
	return bitmap;
}

static void zz9k_view_datatype_destroy(ZZ9KViewDatatype *datatype)
{
	if (datatype->object)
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
                                      struct BitMap *source,
                                      PLANEPTR mask,
                                      uint32_t width,
                                      uint32_t height)
{
	struct RastPort rast_port;
	ULONG depth;

	depth = GetBitMapAttr(source, BMA_DEPTH);
	datatype->composite = AllocBitMap(width, height, depth, BMF_CLEAR,
	                                  source);
	if (!datatype->composite)
		return 0;

	InitRastPort(&rast_port);
	rast_port.BitMap = datatype->composite;
	/* A cleared deep bitmap is already black; a palette one holds pen 0. */
	if (depth <= 8U) {
		SetAPen(&rast_port, datatype->black_pen);
		RectFill(&rast_port, 0, 0, (LONG)width - 1, (LONG)height - 1);
	}
	BltMaskBitMapRastPort(source, 0, 0, &rast_port, 0, 0,
	                      (LONG)width, (LONG)height,
	                      ZZ9K_VIEW_DT_COOKIE_CUT, mask);
	WaitBlit();
	return 1;
}

/* The SDK draws into the card's framebuffer and the band must be writable by
 * the CPU, which Zorro II cannot do for surfaces. A screen of another depth
 * or size is not the one the framebuffer describes. */
static int zz9k_view_datatype_card_draws(const ZZ9KContext *ctx,
                                         const ZZ9KSurface *framebuffer,
                                         struct Screen *screen)
{
	return ctx && P96Base && zz9k_shared_heap_board_visible(ctx) &&
	       GetBitMapAttr(screen->RastPort.BitMap, BMA_DEPTH) > 8UL &&
	       (uint32_t)screen->Width == framebuffer->width &&
	       (uint32_t)screen->Height == framebuffer->height;
}

/* The card surface is drawn without blending, so anything that may be
 * transparent stays in software. HAM and halfbrite sources hold pixel codes
 * rather than colours. */
static int zz9k_view_datatype_opaque(Object *object,
                                     const struct BitMapHeader *header,
                                     PLANEPTR mask)
{
	ULONG alpha = FALSE, mode = 0UL;

	(void)GetDTAttrs(object,
	                 PDTA_AlphaChannel, (ULONG)&alpha,
	                 PDTA_ModeID, (ULONG)&mode,
	                 TAG_END);
	return !mask && header->bmh_Masking == mskNone && !alpha &&
	       !(header->bmh_Depth <= 8U && (mode & (HAM | EXTRA_HALFBRITE)));
}

/* Fills image->surface, or leaves image untouched and returns 0. Only the band
 * is in the CPU-visible heap: the card invalidates a copy or scale source of
 * that kind in full on every request. */
static int zz9k_view_datatype_upload(ZZ9KContext *ctx, Object *object,
                                     ZZ9KPictureViewerImage *image)
{
	ZZ9KSurface surface, band;
	uint32_t width = image->width, height = image->height;
	uint32_t format = zz9k_picture_viewer_decode_format();
	uint32_t row_bytes = width * 3U;
	uint32_t rows = ZZ9K_VIEW_DT_BAND_BYTES / (width * 4U);
	uint32_t x, y = 0U, r, n;
	UBYTE *rgb;

	if (rows == 0U)
		rows = 1U;
	if (rows > height)
		rows = height;
	rgb = (UBYTE *)AllocMem(rows * row_bytes, MEMF_ANY);
	if (!rgb)
		return 0;
	if (zz9k_alloc_surface(ctx, width, height, format,
	                       ZZ9K_SURFACE_FLAG_ARM_LOCAL,
	                       &surface) != ZZ9K_STATUS_OK) {
		FreeMem(rgb, rows * row_bytes);
		return 0;
	}
	if (zz9k_alloc_surface(ctx, width, rows, format, 0U,
	                       &band) == ZZ9K_STATUS_OK) {
		for (; y < height; y += n) {
			struct pdtBlitPixelArray pixels;
			ZZ9KSurfaceCopyDesc copy;

			n = height - y < rows ? height - y : rows;
			memset(&pixels, 0, sizeof(pixels));
			pixels.MethodID = PDTM_READPIXELARRAY;
			pixels.pbpa_PixelData = rgb;
			pixels.pbpa_PixelFormat = PBPAFMT_RGB;
			pixels.pbpa_PixelArrayMod = row_bytes;
			pixels.pbpa_Top = y;
			pixels.pbpa_Width = width;
			pixels.pbpa_Height = n;
			if (!DoMethodA(object, (Msg)&pixels))
				break;
			for (r = 0; r < n; ++r) {
				const UBYTE *from = rgb + r * row_bytes;
				volatile uint32_t *to = (volatile uint32_t *)
					((volatile UBYTE *)band.data + r * band.pitch);

				/* BGRA in memory, stored as one big-endian word. */
				for (x = 0; x < width; ++x, from += 3)
					to[x] = ((uint32_t)from[2] << 24) |
					        ((uint32_t)from[1] << 16) |
					        ((uint32_t)from[0] << 8) | 0xffU;
			}
			copy = (ZZ9KSurfaceCopyDesc){
				.src_surface = band.handle,
				.dst_surface = surface.handle,
				.dst_y = y,
				.width = width,
				.height = n,
			};
			if (zz9k_copy_surface(ctx, &copy) != ZZ9K_STATUS_OK)
				break;
		}
		zz9k_free_surface(ctx, band.handle);
	}
	FreeMem(rgb, rows * row_bytes);
	if (y < height) {
		zz9k_free_surface(ctx, surface.handle);
		return 0;
	}
	image->surface = surface;
	image->surface_allocated = 1;
	return 1;
}

int zz9k_view_datatype_load(ZZ9KContext *ctx, const ZZ9KSurface *framebuffer,
                            ZZ9KImageWindow *ui, const char *path,
                            ZZ9KPictureViewerImage *image)
{
	ZZ9KViewDatatype *datatype;
	struct Library *library;
	struct BitMapHeader *header = 0;
	struct BitMap *bitmap;
	PLANEPTR mask = 0;
	struct gpLayout layout;
	int card;

	if (!framebuffer || !ui || !ui->screen || !path || !image)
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

	card = zz9k_view_datatype_card_draws(ctx, framebuffer, ui->screen);
	datatype->object = NewDTObject(
		(APTR)path,
		DTA_SourceType, DTST_FILE,
		DTA_GroupID, GID_PICTURE,
		PDTA_Screen, (ULONG)ui->screen,
		PDTA_Remap, TRUE,
		PDTA_DestMode, PMODE_V43,
		PDTA_UseFriendBitMap, TRUE,
		/* PDTM_READPIXELARRAY may need the source of an indexed picture. */
		PDTA_FreeSourceBitMap, card ? FALSE : TRUE,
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
	                 PDTA_MaskPlane, (ULONG)&mask,
	                 TAG_END);
	bitmap = zz9k_view_datatype_bitmap(datatype);
	if (!header || header->bmh_Width == 0U || header->bmh_Height == 0U ||
	    !bitmap) {
		printf("zz9k-view: picture datatype produced no bitmap for "
		       "'%s'\n", path);
		zz9k_view_datatype_destroy(datatype);
		return 0;
	}
	if (mask && !zz9k_view_datatype_flatten(datatype, bitmap, mask,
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
	datatype->can_upload = card &&
		zz9k_view_datatype_opaque(datatype->object, header, mask);
	return 1;
}

int zz9k_view_datatype_can_upload(const ZZ9KPictureViewerImage *image)
{
	return ((const ZZ9KViewDatatype *)image->datatype)->can_upload;
}

void zz9k_view_datatype_disable_upload(ZZ9KPictureViewerImage *image)
{
	((ZZ9KViewDatatype *)image->datatype)->can_upload = 0;
}

int zz9k_view_datatype_use_surface(ZZ9KContext *ctx,
                                   ZZ9KPictureViewerImage *image,
                                   const ZZ9KViewPort *view)
{
	ZZ9KViewDatatype *datatype = image->datatype;

	/* P96 can move a bitmap in or out of card memory, so ask every time. */
	if (view->source.w == view->draw.w && view->source.h == view->draw.h) {
		struct BitMap *bitmap = zz9k_view_datatype_bitmap(datatype);
		if (bitmap && p96GetBitMapAttr(bitmap, P96BMA_ISONBOARD))
			return 0;
	}
	if (image->surface_allocated)
		return 1;

	/* Ask the object again if we need its bitmap after readback. */
	datatype->bitmap = NULL;
	if (!zz9k_view_datatype_upload(ctx, datatype->object, image)) {
		datatype->can_upload = 0;
		printf("zz9k-view: cannot copy '%s' to the card, drawing it in "
		       "software\n", image->path);
		return 0;
	}
	return 1;
}

static int zz9k_view_datatype_scale(ZZ9KViewDatatype *datatype,
                                    struct BitMap *bitmap,
                                    const ZZ9KViewPort *view)
{
	struct BitScaleArgs scale;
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
	struct BitMap *bitmap = zz9k_view_datatype_bitmap(datatype);
	struct RastPort *rp = ui->window->RPort;
	ZZ9KFbRect margins[4];
	unsigned i, count;
	LONG dx = (LONG)ui->window->BorderLeft - (LONG)ui->inner.x;
	LONG dy = (LONG)ui->window->BorderTop - (LONG)ui->inner.y;
	/* The scaled bitmap already starts at the source rectangle. */
	LONG source_x = (LONG)view->source.x;
	LONG source_y = (LONG)view->source.y;

	if (!bitmap)
		return 0;
	if (view->source.w != view->draw.w || view->source.h != view->draw.h) {
		if (!zz9k_view_datatype_scale(datatype, bitmap, view))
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
