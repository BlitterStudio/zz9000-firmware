/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 *
 * Host-side checks for SDK firmware image stream session state.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define main sdk_jpeg_vector_owner_main
#include "test_sdk_jpeg.c"
#undef main

#include "sdk_image_stream.h"
#include "png.h"
#include "jpeglib.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "memorymap.h"
#include "host_card_pool.h"
#include "sdk_smp_lock.h"

/*
 * The firmware places the session table in a fixed-address SCU-coherent
 * slab (SDK_IMAGE_SESSIONS_ADDRESS, memorymap.h); the host has no such
 * carve-out, so map it before the stream API runs.
 */
static int host_map_session_region(void)
{
	void *region = mmap((void *)SDK_IMAGE_SESSIONS_ADDRESS,
			    SDK_IMAGE_SESSIONS_MAX_BYTES,
			    PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

	if (region == MAP_FAILED) {
		printf("could not map host session region at 0x%lx\n",
		       (unsigned long)SDK_IMAGE_SESSIONS_ADDRESS);
		return 1;
	}

	return 0;
}

static int test_one_shot_jpeg_uses_decode_heap_owner(void)
{
	struct SDKJpegDecode decode;
	uint8_t dst[4U * 4U * 4U];
	void *allocation;
	size_t card_before = host_card_pool_used();

	sdk_jpeg_decode_init(&decode);
	if (!sdk_jpeg_decode_begin(&decode, jpeg_2x2, sizeof(jpeg_2x2),
	                           dst, 4U, 4U, 16U,
	                           SDK_SURFACE_FORMAT_BGRA8888, 0U, 0U))
		return 1;
	allocation = sdk_image_decode_alloc(decode.cinfo.client_data, 64U);
	if (!allocation || host_card_pool_used() != card_before) {
		sdk_image_decode_free(allocation);
		sdk_jpeg_decode_destroy(&decode);
		return 2;
	}
	sdk_image_decode_free(allocation);
	sdk_jpeg_decode_destroy(&decode);
	return 0;
}

/*
 * Host stand-ins for the SMP-lock platform primitives (weak in the
 * firmware's sdk_smp_lock_arm.c): the host test is single-threaded, so
 * the raw spinlock is a plain word and the IRQ save/restore are no-ops.
 * Every mock here is WEAK: if a host build links the real portable
 * state machine (sdk_smp_lock.c) or its own mocks, the strong
 * definitions win and these drop out; if it does not, these satisfy
 * the link so the file builds standalone.
 */
__attribute__((weak)) int smp_cpu_id(void)
{
	return 0;
}

__attribute__((weak)) uint32_t smp_local_irq_save(void)
{
	return 0U;
}

__attribute__((weak)) void smp_local_irq_restore(uint32_t saved)
{
	(void)saved;
}

__attribute__((weak)) void smp_raw_spin_lock(volatile uint32_t *word)
{
	*word = 1U;
}

__attribute__((weak)) void smp_raw_spin_unlock(volatile uint32_t *word)
{
	*word = 0U;
}

/*
 * Single-threaded stand-ins for the portable lock state machine (the
 * real one in sdk_smp_lock.c tracks owner/depth/IRQ state; nothing in
 * this test ever contends, so plain field writes are equivalent).
 */
__attribute__((weak)) void sdk_smp_lock_acquire(sdk_smp_lock_t *lock)
{
	if (lock->owner == smp_cpu_id()) {
		lock->depth++;
		return;
	}
	lock->raw = 1U;
	lock->owner = smp_cpu_id();
	lock->depth = 1U;
}

__attribute__((weak)) void sdk_smp_lock_release(sdk_smp_lock_t *lock)
{
	if (lock->depth == 0U)
		return;
	lock->depth--;
	if (lock->depth == 0U) {
		lock->owner = -1;
		lock->raw = 0U;
	}
}

__attribute__((weak)) void sdk_smp_lock_reset(sdk_smp_lock_t *lock)
{
	lock->raw = 0U;
	lock->owner = -1;
	lock->depth = 0U;
	lock->saved_irq = 0U;
}

/*
 * Host stand-ins for the decode-heap wrappers: the strong definitions in
 * sdk_compression.c route core-1 allocations through the decode-reclaim
 * table, but this host test links without that file. The test is
 * single-threaded on "core 0" (the smp_cpu_id mock below), where the real
 * wrappers reduce to plain malloc/free, so this matches them exactly.
 * WEAK: a build that links the real definitions drops this out.
 */
__attribute__((weak)) void *sdk_decode_heap_alloc(size_t size)
{
	return malloc(size);
}

__attribute__((weak)) void sdk_decode_heap_free(void *ptr)
{
	free(ptr);
}

static const uint8_t png_2x2[] = {
	0x89U, 0x50U, 0x4eU, 0x47U, 0x0dU, 0x0aU, 0x1aU, 0x0aU,
	0x00U, 0x00U, 0x00U, 0x0dU, 0x49U, 0x48U, 0x44U, 0x52U,
	0x00U, 0x00U, 0x00U, 0x02U, 0x00U, 0x00U, 0x00U, 0x02U,
	0x08U, 0x06U, 0x00U, 0x00U, 0x00U, 0x72U, 0xb6U, 0x0dU,
	0x24U, 0x00U, 0x00U, 0x00U, 0x13U, 0x49U, 0x44U, 0x41U,
	0x54U, 0x78U, 0x9cU, 0x63U, 0xf8U, 0xcfU, 0xc0U, 0xf0U,
	0x1fU, 0x0cU, 0x19U, 0x18U, 0xfeU, 0x83U, 0x01U, 0x00U,
	0x49U, 0xc8U, 0x09U, 0xf7U, 0x14U, 0x63U, 0x32U, 0x9dU,
	0x00U, 0x00U, 0x00U, 0x00U, 0x49U, 0x45U, 0x4eU, 0x44U,
	0xaeU, 0x42U, 0x60U, 0x82U
};

static const uint8_t png_2x2_rgb[] = {
	0x89U, 0x50U, 0x4eU, 0x47U, 0x0dU, 0x0aU, 0x1aU, 0x0aU,
	0x00U, 0x00U, 0x00U, 0x0dU, 0x49U, 0x48U, 0x44U, 0x52U,
	0x00U, 0x00U, 0x00U, 0x02U, 0x00U, 0x00U, 0x00U, 0x02U,
	0x08U, 0x02U, 0x00U, 0x00U, 0x00U, 0xfdU, 0xd4U, 0x9aU,
	0x73U, 0x00U, 0x00U, 0x00U, 0x14U, 0x49U, 0x44U, 0x41U,
	0x54U, 0x78U, 0xdaU, 0x63U, 0xf8U, 0xcfU, 0xc0U, 0xc0U,
	0x00U, 0xc2U, 0x0cU, 0xffU, 0xffU, 0xffU, 0xffU, 0x0fU,
	0x00U, 0x1fU, 0xeeU, 0x05U, 0xfbU, 0x60U, 0x6cU, 0x70U,
	0xf2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x49U, 0x45U, 0x4eU,
	0x44U, 0xaeU, 0x42U, 0x60U, 0x82U
};

static const uint8_t png_2x1_transparent[] = {
	0x89U, 0x50U, 0x4eU, 0x47U, 0x0dU, 0x0aU, 0x1aU, 0x0aU,
	0x00U, 0x00U, 0x00U, 0x0dU, 0x49U, 0x48U, 0x44U, 0x52U,
	0x00U, 0x00U, 0x00U, 0x02U, 0x00U, 0x00U, 0x00U, 0x01U,
	0x08U, 0x06U, 0x00U, 0x00U, 0x00U, 0xf4U, 0x22U, 0x7fU,
	0x8aU, 0x00U, 0x00U, 0x00U, 0x0eU, 0x49U, 0x44U, 0x41U,
	0x54U, 0x78U, 0xdaU, 0x63U, 0x60U, 0x00U, 0x81U, 0xffU,
	0x0cU, 0xffU, 0x01U, 0x04U, 0x05U, 0x01U, 0xffU, 0x3eU,
	0x68U, 0x83U, 0xa0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x49U,
	0x45U, 0x4eU, 0x44U, 0xaeU, 0x42U, 0x60U, 0x82U
};

void sdk_image_stream_scale_row_bilinear_4byte(uint8_t *dst,
                                               const uint8_t *src,
                                               uint32_t src_width,
                                               uint32_t dst_width);
void sdk_image_stream_scale_rows_bilinear_4byte(uint8_t *dst,
                                                const uint8_t *row0,
                                                const uint8_t *row1,
                                                uint32_t src_width,
                                                uint32_t dst_width,
                                                uint32_t y_weight);

static int make_solid_rgb_jpeg(uint32_t width, uint32_t height,
                               unsigned char **out,
                               unsigned long *out_size)
{
	struct jpeg_compress_struct cinfo;
	struct jpeg_error_mgr jerr;
	uint8_t *row;
	uint32_t x;

	if (!out || !out_size || width == 0U || height == 0U ||
	    width > (0xffffffffU / 3U)) {
		return 0;
	}
	*out = 0;
	*out_size = 0;
	row = (uint8_t *)malloc(width * 3U);
	if (!row)
		return 0;
	for (x = 0; x < width; x++) {
		row[(x * 3U) + 0U] = 0xa0U;
		row[(x * 3U) + 1U] = 0x40U;
		row[(x * 3U) + 2U] = 0x20U;
	}

	memset(&cinfo, 0, sizeof(cinfo));
	cinfo.err = jpeg_std_error(&jerr);
	jpeg_create_compress(&cinfo);
	jpeg_mem_dest(&cinfo, out, out_size);
	cinfo.image_width = width;
	cinfo.image_height = height;
	cinfo.input_components = 3;
	cinfo.in_color_space = JCS_RGB;
	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, 80, TRUE);
	jpeg_start_compress(&cinfo, TRUE);
	while (cinfo.next_scanline < cinfo.image_height) {
		JSAMPROW scanline = row;

		if (jpeg_write_scanlines(&cinfo, &scanline, 1U) != 1U) {
			jpeg_destroy_compress(&cinfo);
			free(row);
			free(*out);
			*out = 0;
			*out_size = 0;
			return 0;
		}
	}
	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);
	free(row);
	return *out != 0 && *out_size != 0UL;
}

/* Growable in-memory PNG writer: solid-color interlaced sources for the
 * decode-state budget tests (the content is irrelevant, only the IHDR
 * fields matter). */
struct png_mem_ctx {
	uint8_t *data;
	uint32_t size;
	uint32_t cap;
};

static void png_mem_write(png_structp png, png_bytep data, png_size_t size)
{
	struct png_mem_ctx *ctx = (struct png_mem_ctx *)png_get_io_ptr(png);
	uint32_t need;

	need = ctx->size + (uint32_t)size;
	if (need > ctx->cap) {
		uint32_t grow = ctx->cap;

		while (grow < need)
			grow *= 2U;
		ctx->data = (uint8_t *)realloc(ctx->data, grow);
		if (!ctx->data)
			return;
		ctx->cap = grow;
	}
	memcpy(ctx->data + ctx->size, data, size);
	ctx->size += (uint32_t)size;
}

static void png_mem_flush(png_structp png)
{
	(void)png;
}

static void png_mem_error(png_structp png, const char *message)
{
	(void)png;
	(void)message;
}

static int make_solid_rgba_png(uint32_t width, uint32_t height,
                               uint8_t **out, uint32_t *out_len)
{
	struct png_mem_ctx ctx;
	png_structp png;
	png_infop info;
	uint8_t *row;
	uint32_t x;
	uint32_t y;
	uint32_t pass;
	int passes;
	row = 0;
	int ok = 0;

	if (!out || !out_len || width == 0U || height == 0U)
		return 0;
	*out = 0;
	*out_len = 0;

	ctx.data = (uint8_t *)malloc(1U << 20U);
	ctx.size = 0U;
	ctx.cap = 1U << 20U;
	if (!ctx.data)
		return 0;

	png = png_create_write_struct(PNG_LIBPNG_VER_STRING, &ctx,
	                               png_mem_error, 0);
	if (!png)
		goto out;
	png_set_write_fn(png, &ctx, png_mem_write, png_mem_flush);
	info = png_create_info_struct(png);
	if (!info) {
		png_destroy_write_struct(&png, 0);
		goto out;
	}
	png_set_IHDR(png, info, width, height, 8,
	               PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_ADAM7,
	               PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_write_info(png, info);
	passes = png_set_interlace_handling(png);
	/* Interlaced writing goes through the same row-conversion path as
	 * the single-pass case, so the row bytes come from the
	 * post-conversion layout. */
	row = (uint8_t *)malloc(png_get_rowbytes(png, info));
	if (!row) {
		png_destroy_write_struct(&png, &info);
		goto out;
	}
	for (x = 0U; x < width; x++) {
		row[x * 4U + 0U] = 0x10U;
		row[x * 4U + 1U] = 0x20U;
		row[x * 4U + 2U] = 0x30U;
		row[x * 4U + 3U] = 0xffU;
	}
	for (pass = 0U; pass < (uint32_t)passes; pass++)
		for (y = 0U; y < height; y++)
			png_write_row(png, row);
	png_write_end(png, info);
	png_destroy_write_struct(&png, &info);
	if (ctx.size > 0U) {
		*out = ctx.data;
		*out_len = ctx.size;
		ok = 1;
		ctx.data = 0;
	}
out:
	if (ctx.data)
		free(ctx.data);
	free(row);
	return ok;
}

static int test_direct_scale_row_uses_bilinear_filter(void)
{
	static const uint8_t src[] = {
		0x00, 0x0a, 0x14, 0xff,
		0x64, 0x6e, 0x78, 0xff,
		0xc8, 0xd2, 0xdc, 0xff
	};
	static const uint8_t expected[] = {
		0x00, 0x0a, 0x14, 0xff,
		0x32, 0x3c, 0x46, 0xff,
		0x64, 0x6e, 0x78, 0xff,
		0x96, 0xa0, 0xaa, 0xff,
		0xc8, 0xd2, 0xdc, 0xff
	};
	static const uint8_t thirds[] = {0, 33, 66, 100, 133, 166, 200};
	uint8_t fractional[sizeof(thirds) * 4U];
	uint8_t dst[sizeof(expected)];

	memset(dst, 0, sizeof(dst));
	sdk_image_stream_scale_row_bilinear_4byte(dst, src, 3U, 5U);
	if (memcmp(dst, expected, sizeof(expected)) != 0) {
		printf("bilinear row scale output mismatch\n");
		return 1;
	}

	sdk_image_stream_scale_row_bilinear_4byte(fractional, src, 3U, 7U);
	for (unsigned i = 0; i < sizeof(thirds); i++) {
		if (fractional[4U * i] != thirds[i]) {
			printf("bilinear row drift at column %u\n", i);
			return 2;
		}
	}

	return 0;
}

static int test_direct_scale_rows_use_vertical_bilinear_filter(void)
{
	static const uint8_t row0[] = {
		0x00, 0x00, 0x00, 0xff,
		0x64, 0x00, 0x00, 0xff
	};
	static const uint8_t row1[] = {
		0x00, 0x64, 0x00, 0xff,
		0x64, 0x64, 0x00, 0xff
	};
	static const uint8_t expected[] = {
		0x00, 0x32, 0x00, 0xff,
		0x32, 0x32, 0x00, 0xff,
		0x64, 0x32, 0x00, 0xff
	};
	uint8_t dst[sizeof(expected)];

	memset(dst, 0, sizeof(dst));
	sdk_image_stream_scale_rows_bilinear_4byte(dst, row0, row1,
	                                           2U, 3U, 128U);
	if (memcmp(dst, expected, sizeof(expected)) != 0) {
		printf("vertical bilinear row scale output mismatch\n");
		return 1;
	}

	return 0;
}

static int test_begin_feed_and_close_lifecycle(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t chunk[2];
	uint8_t tile[16U * 1280U];
	uint32_t session;

	sdk_image_stream_init();
	if (sdk_image_stream_active_count() != 0U)
		return 1;

	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.output_mode = SDK_IMAGE_OUTPUT_TILE_BUFFER;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.tile_handle = 0x40000001UL;
	begin.tile_stride = 1280U;
	begin.tile_rows = 16U;
	begin.tile_address = (uintptr_t)tile;
	begin.tile_length = sizeof(tile);

	memset(&result, 0xff, sizeof(result));
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 2;
	if (result.session == 0U)
		return 3;
	if (result.state != SDK_IMAGE_SESSION_STATE_NEED_INPUT)
		return 4;
	if (result.output_format != SDK_SURFACE_FORMAT_BGRA8888)
		return 5;
	if (sdk_image_stream_active_count() != 1U)
		return 6;

	session = result.session;
	chunk[0] = 0xffU;
	chunk[1] = 0xd8U;
	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.src_length = sizeof(chunk);

	memset(&result, 0, sizeof(result));
	if (sdk_image_stream_feed(&feed, chunk, &result) != SDK_STATUS_OK)
		return 7;
	if (result.session != session)
		return 8;
	if (result.state != SDK_IMAGE_SESSION_STATE_NEED_INPUT)
		return 9;
	if (result.bytes_consumed != sizeof(chunk))
		return 10;

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 11;
	if (sdk_image_stream_active_count() != 0U)
		return 12;

	return 0;
}

static int test_validation_and_capacity(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamResult result;
	uint8_t tile[16U * 1280U];
	uint32_t sessions[SDK_MAX_IMAGE_SESSIONS];
	uint32_t i;

	sdk_image_stream_init();
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_GIF;
	begin.output_mode = SDK_IMAGE_OUTPUT_TILE_BUFFER;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.tile_handle = 0x40000001UL;
	begin.tile_stride = 1280U;
	begin.tile_rows = 16U;
	begin.tile_address = (uintptr_t)tile;
	begin.tile_length = sizeof(tile);
	if (sdk_image_stream_begin(&begin, &result) !=
	    SDK_STATUS_UNSUPPORTED) {
		return 1;
	}

	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.tile_rows = 0U;
	if (sdk_image_stream_begin(&begin, &result) !=
	    SDK_STATUS_BAD_REQUEST) {
		return 2;
	}

	begin.tile_rows = 16U;
	for (i = 0; i < SDK_MAX_IMAGE_SESSIONS; i++) {
		if (sdk_image_stream_begin(&begin, &result) !=
		    SDK_STATUS_OK) {
			return 3;
		}
		sessions[i] = result.session;
	}
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_NO_MEMORY)
		return 4;

	for (i = 0; i < SDK_MAX_IMAGE_SESSIONS; i++) {
		if (sdk_image_stream_close(sessions[i]) != SDK_STATUS_OK)
			return 5;
	}

	if (sdk_image_stream_close(0x12345678UL) != SDK_STATUS_BAD_HANDLE)
		return 6;

	return 0;
}

static int test_png_stream_decodes_to_tile_buffer(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t tile[2U * 2U * 3U];
	uint32_t offset = 0U;
	uint32_t session;
	uint32_t tiles_seen = 0U;
	uint32_t guard = 0U;

	sdk_image_stream_init();
	memset(tile, 0, sizeof(tile));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_PNG;
	begin.output_mode = SDK_IMAGE_OUTPUT_TILE_BUFFER;
	begin.output_format = SDK_SURFACE_FORMAT_RGB888;
	begin.tile_handle = 0x40000001UL;
	begin.tile_stride = 2U * 3U;
	begin.tile_rows = 2U;
	begin.tile_address = (uintptr_t)tile;
	begin.tile_length = sizeof(tile);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	while (result.state != SDK_IMAGE_SESSION_STATE_COMPLETE) {
		uint32_t remaining = (uint32_t)sizeof(png_2x2) - offset;
		uint16_t status;

		memset(&feed, 0, sizeof(feed));
		feed.session = session;
		feed.src_handle = 0x40000002UL;
		feed.src_length = remaining;
		feed.flags = SDK_IMAGE_SESSION_FEED_EOF;
		memset(&result, 0, sizeof(result));
		status = sdk_image_stream_feed(&feed,
		                               remaining != 0U ?
		                               &png_2x2[offset] : 0,
		                               &result);
		if (status != SDK_STATUS_OK) {
			return 2;
		}
		if (result.bytes_consumed > remaining)
			return 3;
		offset += result.bytes_consumed;
		if (result.state == SDK_IMAGE_SESSION_STATE_TILE_READY) {
			if (result.output_format != SDK_SURFACE_FORMAT_RGB888 ||
			    result.tile_width != 2U ||
			    result.tile_height != 2U ||
			    result.bytes_written != sizeof(tile)) {
				return 4;
			}
			if (result.tile_y != 0U ||
			    !dominant_red_rgb888(&tile[0]) ||
			    !dominant_green_rgb888(&tile[3]) ||
			    !dominant_blue_rgb888(&tile[6]) ||
			    !near_white_rgb888(&tile[9])) {
				return 5;
			}
			tiles_seen++;
		} else if (result.state != SDK_IMAGE_SESSION_STATE_COMPLETE &&
		           result.state != SDK_IMAGE_SESSION_STATE_NEED_INPUT &&
		           result.state != SDK_IMAGE_SESSION_STATE_HEADER_READY) {
			return 8;
		}
		if (++guard > 8U)
			return 9;
	}
	if (tiles_seen != 1U ||
	    result.image_width != 2U ||
	    result.image_height != 2U ||
	    result.output_format != SDK_SURFACE_FORMAT_RGB888) {
		return 10;
	}
	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 11;
	return 0;
}

static int test_png_rgb_stream_copies_rgb888_tile_rows(void)
{
	static const uint8_t expected[] = {
		0xffU, 0x00U, 0x00U,
		0x00U, 0xffU, 0x00U,
		0x00U, 0x00U, 0xffU,
		0xffU, 0xffU, 0xffU
	};
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t tile[2U * 2U * 3U];
	uint32_t session;

	sdk_image_stream_init();
	memset(tile, 0, sizeof(tile));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_PNG;
	begin.output_mode = SDK_IMAGE_OUTPUT_TILE_BUFFER;
	begin.output_format = SDK_SURFACE_FORMAT_RGB888;
	begin.tile_handle = 0x40000001UL;
	begin.tile_stride = 2U * 3U;
	begin.tile_rows = 2U;
	begin.tile_address = (uintptr_t)tile;
	begin.tile_length = sizeof(tile);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.src_length = (uint32_t)sizeof(png_2x2_rgb);
	feed.flags = SDK_IMAGE_SESSION_FEED_EOF;
	memset(&result, 0, sizeof(result));
	if (sdk_image_stream_feed(&feed, png_2x2_rgb, &result) != SDK_STATUS_OK)
		return 2;
	if (result.session != session ||
	    result.state != SDK_IMAGE_SESSION_STATE_TILE_READY) {
		return 3;
	}
	if (result.image_width != 2U || result.image_height != 2U ||
	    result.output_format != SDK_SURFACE_FORMAT_RGB888 ||
	    result.tile_width != 2U || result.tile_height != 2U ||
	    result.bytes_written != sizeof(tile)) {
		return 4;
	}
	if (memcmp(tile, expected, sizeof(expected)) != 0)
		return 5;

	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.flags = SDK_IMAGE_SESSION_FEED_EOF;
	memset(&result, 0, sizeof(result));
	if (sdk_image_stream_feed(&feed, 0, &result) != SDK_STATUS_OK)
		return 6;
	if (result.state != SDK_IMAGE_SESSION_STATE_COMPLETE)
		return 7;

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 8;

	return 0;
}

static int test_png_stream_decodes_to_direct_framebuffer(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t framebuffer[2U * 2U * 4U];
	uint32_t session;

	sdk_image_stream_init();
	memset(framebuffer, 0, sizeof(framebuffer));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_PNG;
	begin.output_mode = SDK_IMAGE_OUTPUT_FRAMEBUFFER;
	begin.dst_surface = SDK_SURFACE_HANDLE_FRAMEBUFFER;
	begin.dst_width = 2U;
	begin.dst_height = 2U;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.dst_address = (uintptr_t)framebuffer;
	begin.dst_pitch = 2U * 4U;
	begin.dst_length = sizeof(framebuffer);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.src_length = (uint32_t)sizeof(png_2x2);
	feed.flags = SDK_IMAGE_SESSION_FEED_EOF;
	memset(&result, 0, sizeof(result));
	if (sdk_image_stream_feed(&feed, png_2x2, &result) != SDK_STATUS_OK)
		return 2;
	if (result.session != session ||
	    result.state != SDK_IMAGE_SESSION_STATE_COMPLETE) {
		return 3;
	}
	if (result.image_width != 2U || result.image_height != 2U ||
	    result.tile_width != 2U || result.tile_height != 2U ||
	    result.bytes_written != sizeof(framebuffer)) {
		return 4;
	}
	if (!dominant_red(&framebuffer[0]) ||
	    !dominant_green(&framebuffer[4]) ||
	    !dominant_blue(&framebuffer[8]) ||
	    !near_white(&framebuffer[12])) {
		return 5;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 6;

	return 0;
}

static int test_png_stream_decodes_to_rgb888_surface(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t surface[2U * 2U * 3U];
	uint32_t session;

	sdk_image_stream_init();
	memset(surface, 0, sizeof(surface));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_PNG;
	begin.output_mode = SDK_IMAGE_OUTPUT_SURFACE;
	begin.dst_surface = 0x40000003UL;
	begin.dst_width = 2U;
	begin.dst_height = 2U;
	begin.output_format = SDK_SURFACE_FORMAT_RGB888;
	begin.dst_address = (uintptr_t)surface;
	begin.dst_pitch = 2U * 3U;
	begin.dst_length = sizeof(surface);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.src_length = (uint32_t)sizeof(png_2x2);
	feed.flags = SDK_IMAGE_SESSION_FEED_EOF;
	memset(&result, 0, sizeof(result));
	if (sdk_image_stream_feed(&feed, png_2x2, &result) != SDK_STATUS_OK)
		return 2;
	if (result.session != session ||
	    result.state != SDK_IMAGE_SESSION_STATE_COMPLETE) {
		return 3;
	}
	if (result.image_width != 2U || result.image_height != 2U ||
	    result.output_format != SDK_SURFACE_FORMAT_RGB888 ||
	    result.tile_width != 2U || result.tile_height != 2U ||
	    result.bytes_written != sizeof(surface)) {
		return 4;
	}
	if (!dominant_red_rgb888(&surface[0]) ||
	    !dominant_green_rgb888(&surface[3]) ||
	    !dominant_blue_rgb888(&surface[6]) ||
	    !near_white_rgb888(&surface[9])) {
		return 5;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 6;

	return 0;
}

static int test_png_stream_preserves_bgra_alpha(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t surface[2U * 1U * 4U];
	uint32_t session;

	sdk_image_stream_init();
	memset(surface, 0xff, sizeof(surface));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_PNG;
	begin.output_mode = SDK_IMAGE_OUTPUT_SURFACE;
	begin.dst_surface = 0x40000003UL;
	begin.dst_width = 2U;
	begin.dst_height = 1U;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.dst_address = (uintptr_t)surface;
	begin.dst_pitch = 2U * 4U;
	begin.dst_length = sizeof(surface);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.src_length = (uint32_t)sizeof(png_2x1_transparent);
	feed.flags = SDK_IMAGE_SESSION_FEED_EOF;
	memset(&result, 0, sizeof(result));
	if (sdk_image_stream_feed(&feed, png_2x1_transparent,
	                          &result) != SDK_STATUS_OK)
		return 2;
	if (result.session != session ||
	    result.state != SDK_IMAGE_SESSION_STATE_COMPLETE) {
		return 3;
	}
	if (result.image_width != 2U || result.image_height != 1U ||
	    result.output_format != SDK_SURFACE_FORMAT_BGRA8888 ||
	    result.bytes_written != sizeof(surface)) {
		return 4;
	}
	if (surface[0] != 0U || surface[1] != 0U ||
	    surface[2] != 0U || surface[3] != 0U ||
	    !dominant_green(&surface[4])) {
		return 5;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 6;

	return 0;
}

static int test_png_stream_accepts_sdk_staging_feed_limit(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t framebuffer[2U * 2U * 4U];
	static uint8_t max_input[256U * 1024U];
	static uint8_t oversized_input[(256U * 1024U) + 1U];
	uint32_t session;
	uint16_t status;

	if (SDK_IMAGE_STREAM_PNG_MAX_FEED_BYTES != (256U * 1024U))
		return 1;

	sdk_image_stream_init();
	memset(framebuffer, 0, sizeof(framebuffer));
	memset(max_input, 0, sizeof(max_input));
	memset(oversized_input, 0, sizeof(oversized_input));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_PNG;
	begin.output_mode = SDK_IMAGE_OUTPUT_FRAMEBUFFER;
	begin.dst_surface = SDK_SURFACE_HANDLE_FRAMEBUFFER;
	begin.dst_width = 2U;
	begin.dst_height = 2U;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.dst_address = (uintptr_t)framebuffer;
	begin.dst_pitch = 2U * 4U;
	begin.dst_length = sizeof(framebuffer);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.src_length = (uint32_t)sizeof(max_input);
	status = sdk_image_stream_feed(&feed, max_input, &result);
	if (status == SDK_STATUS_BAD_REQUEST) {
		sdk_image_stream_close(session);
		return 2;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 3;

	sdk_image_stream_init();
	memset(framebuffer, 0, sizeof(framebuffer));
	memset(&result, 0, sizeof(result));
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 4;
	session = result.session;

	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.src_length = (uint32_t)sizeof(oversized_input);
	status = sdk_image_stream_feed(&feed, oversized_input, &result);
	if (status != SDK_STATUS_BAD_REQUEST) {
		sdk_image_stream_close(session);
		return 5;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 6;

	return 0;
}

static int test_jpeg_stream_decodes_to_tile_buffer(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t tile[2U * 2U * 4U];
	uint32_t consumed;
	uint32_t session;

	sdk_image_stream_init();
	memset(tile, 0, sizeof(tile));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.output_mode = SDK_IMAGE_OUTPUT_TILE_BUFFER;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.tile_handle = 0x40000001UL;
	begin.tile_stride = 2U * 4U;
	begin.tile_rows = 2U;
	begin.tile_address = (uintptr_t)tile;
	begin.tile_length = sizeof(tile);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.src_length = (uint32_t)sizeof(jpeg_2x2);
	feed.flags = SDK_IMAGE_SESSION_FEED_EOF;
	memset(&result, 0, sizeof(result));
	{
		uint16_t feed_status = sdk_image_stream_feed(&feed, jpeg_2x2,
		                                             &result);

		if (feed_status != SDK_STATUS_OK) {
			printf("tile feed status: %u\n", feed_status);
			return 2;
		}
	}
	if (result.session != session ||
	    result.state != SDK_IMAGE_SESSION_STATE_TILE_READY) {
		return 3;
	}
	if (result.image_width != 2U || result.image_height != 2U ||
	    result.tile_width != 2U || result.tile_height != 2U) {
		return 4;
	}
	if (!dominant_red(&tile[0]) || !dominant_green(&tile[4]) ||
	    !dominant_blue(&tile[8]) || !near_white(&tile[12])) {
		return 5;
	}

	consumed = result.bytes_consumed;
	if (consumed > sizeof(jpeg_2x2))
		return 6;
	feed.src_offset = consumed;
	feed.src_length = (uint32_t)sizeof(jpeg_2x2) - consumed;
	memset(&result, 0, sizeof(result));
	if (sdk_image_stream_feed(&feed,
	                          feed.src_length != 0U ?
	                          &jpeg_2x2[consumed] : 0,
	                          &result) != SDK_STATUS_OK) {
		return 7;
	}
	if (result.state != SDK_IMAGE_SESSION_STATE_COMPLETE ||
	    result.image_width != 2U || result.image_height != 2U) {
		return 8;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 9;

	return 0;
}

static int test_jpeg_stream_decodes_rgb888_to_tile_buffer(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t tile[2U * 2U * 3U];
	uint32_t session;

	sdk_image_stream_init();
	memset(tile, 0, sizeof(tile));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.output_mode = SDK_IMAGE_OUTPUT_TILE_BUFFER;
	begin.output_format = SDK_SURFACE_FORMAT_RGB888;
	begin.tile_handle = 0x40000001UL;
	begin.tile_stride = 2U * 3U;
	begin.tile_rows = 2U;
	begin.tile_address = (uintptr_t)tile;
	begin.tile_length = sizeof(tile);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	memset(&feed, 0, sizeof(feed));
	feed.session = session;
	feed.src_handle = 0x40000002UL;
	feed.src_length = (uint32_t)sizeof(jpeg_2x2);
	feed.flags = SDK_IMAGE_SESSION_FEED_EOF;
	memset(&result, 0, sizeof(result));
	if (sdk_image_stream_feed(&feed, jpeg_2x2, &result) != SDK_STATUS_OK)
		return 2;
	if (result.session != session ||
	    result.state != SDK_IMAGE_SESSION_STATE_TILE_READY) {
		return 3;
	}
	if (result.output_format != SDK_SURFACE_FORMAT_RGB888 ||
	    result.tile_width != 2U || result.tile_height != 2U ||
	    result.bytes_written != sizeof(tile)) {
		return 4;
	}
	if (!dominant_red_rgb888(&tile[0])) {
		return 5;
	}

	{
		uint32_t consumed = result.bytes_consumed;

		if (consumed > sizeof(jpeg_2x2))
			return 6;
		feed.src_offset = consumed;
		feed.src_length = (uint32_t)sizeof(jpeg_2x2) - consumed;
		memset(&result, 0, sizeof(result));
		if (sdk_image_stream_feed(&feed,
		                          feed.src_length != 0U ?
		                          &jpeg_2x2[consumed] : 0,
		                          &result) != SDK_STATUS_OK) {
			return 7;
		}
		if (result.state != SDK_IMAGE_SESSION_STATE_COMPLETE ||
		    result.output_format != SDK_SURFACE_FORMAT_RGB888 ||
		    result.bytes_written != sizeof(tile)) {
			return 8;
		}
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 9;

	return 0;
}

static int feed_stream_with_sliding_buffer(uint32_t session,
                                           const uint8_t *jpeg,
                                           uint32_t jpeg_length,
                                           uint32_t chunk_size,
                                           struct SDKImageStreamResult *result,
                                           uint32_t *states_seen)
{
	struct SDKImageStreamFeed feed;
	uint8_t staging[512U];
	uint32_t file_offset = 0U;
	uint32_t buffered = 0U;
	uint32_t guard = 0U;
	uint32_t consumed;
	int eof;

	memset(result, 0, sizeof(*result));
	if (states_seen)
		*states_seen = 0U;

	while (result->state != SDK_IMAGE_SESSION_STATE_COMPLETE) {
		while (file_offset < jpeg_length && buffered < sizeof(staging)) {
			uint32_t want = jpeg_length - file_offset;
			uint32_t room = (uint32_t)sizeof(staging) - buffered;

			if (want > chunk_size)
				want = chunk_size;
			if (want > room)
				want = room;
			memcpy(&staging[buffered], &jpeg[file_offset], want);
			file_offset += want;
			buffered += want;
		}
		eof = file_offset == jpeg_length;

		memset(&feed, 0, sizeof(feed));
		feed.session = session;
		feed.src_handle = 0x40000002UL;
		feed.src_length = buffered;
		feed.flags = eof ? SDK_IMAGE_SESSION_FEED_EOF : 0U;

		if (sdk_image_stream_feed(&feed,
		                          buffered != 0U ? staging : 0,
		                          result) != SDK_STATUS_OK) {
			return 1;
		}
		if (states_seen && result->state < 32U)
			*states_seen |= (1UL << result->state);
		if (result->bytes_consumed > buffered)
			return 2;

		consumed = result->bytes_consumed;
		if (consumed != 0U) {
			buffered -= consumed;
			if (buffered != 0U)
				memmove(staging, &staging[consumed], buffered);
		} else if (result->state != SDK_IMAGE_SESSION_STATE_COMPLETE &&
		           result->bytes_written == 0U) {
			if (eof || buffered == sizeof(staging))
				return 3;
		}

		if (++guard > 512U)
			return 4;
	}

	return 0;
}

static int feed_stream_with_full_buffer(uint32_t session,
                                        const uint8_t *jpeg,
                                        uint32_t jpeg_length,
                                        struct SDKImageStreamResult *result,
                                        uint32_t *direct_progress_count)
{
	struct SDKImageStreamFeed feed;
	uint32_t offset = 0U;
	uint32_t guard = 0U;

	memset(result, 0, sizeof(*result));
	if (direct_progress_count)
		*direct_progress_count = 0U;

	while (result->state != SDK_IMAGE_SESSION_STATE_COMPLETE) {
		uint32_t remaining = jpeg_length - offset;

		memset(&feed, 0, sizeof(feed));
		feed.session = session;
		feed.src_handle = 0x40000002UL;
		feed.src_length = remaining;
		feed.flags = SDK_IMAGE_SESSION_FEED_EOF;

		if (sdk_image_stream_feed(&feed,
		                          remaining != 0U ? &jpeg[offset] : 0,
		                          result) != SDK_STATUS_OK) {
			return 1;
		}
		if (result->bytes_consumed > remaining)
			return 2;

		offset += result->bytes_consumed;
		if (result->state == SDK_IMAGE_SESSION_STATE_NEED_INPUT &&
		    result->bytes_written != 0U) {
			if (direct_progress_count)
				(*direct_progress_count)++;
		} else if (result->state != SDK_IMAGE_SESSION_STATE_COMPLETE &&
		           result->bytes_consumed == 0U &&
		           result->bytes_written == 0U) {
			return 3;
		}

		if (++guard > 512U)
			return 4;
	}

	return 0;
}

static int test_jpeg_stream_decodes_chunked_to_tile_buffer(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamResult result;
	uint8_t tile[2U * 2U * 4U];
	uint32_t states_seen;
	uint32_t session;

	sdk_image_stream_init();
	memset(tile, 0, sizeof(tile));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.output_mode = SDK_IMAGE_OUTPUT_TILE_BUFFER;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.tile_handle = 0x40000001UL;
	begin.tile_stride = 2U * 4U;
	begin.tile_rows = 2U;
	begin.tile_address = (uintptr_t)tile;
	begin.tile_length = sizeof(tile);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	result = (struct SDKImageStreamResult){0};
	{
		int feed_result;

		feed_result = feed_stream_with_sliding_buffer(
			session, jpeg_2x2, (uint32_t)sizeof(jpeg_2x2),
			17U, &result, &states_seen);
		if (feed_result != 0)
			return 20 + feed_result;
	}
	if ((states_seen & (1UL << SDK_IMAGE_SESSION_STATE_TILE_READY)) == 0U)
		return 3;
	if (result.image_width != 2U || result.image_height != 2U ||
	    result.bytes_written != sizeof(tile)) {
		return 4;
	}
	if (!dominant_red(&tile[0]) || !dominant_green(&tile[4]) ||
	    !dominant_blue(&tile[8]) || !near_white(&tile[12])) {
		return 5;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 6;

	return 0;
}

static int test_jpeg_stream_decodes_chunked_to_direct_framebuffer(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamResult result;
	uint8_t framebuffer[2U * 2U * 4U];
	uint32_t session;

	sdk_image_stream_init();
	memset(framebuffer, 0, sizeof(framebuffer));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.output_mode = SDK_IMAGE_OUTPUT_FRAMEBUFFER;
	begin.dst_surface = SDK_SURFACE_HANDLE_FRAMEBUFFER;
	begin.dst_width = 2U;
	begin.dst_height = 2U;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.dst_address = (uintptr_t)framebuffer;
	begin.dst_pitch = 2U * 4U;
	begin.dst_length = sizeof(framebuffer);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	result = (struct SDKImageStreamResult){0};
	{
		int feed_result;

		feed_result = feed_stream_with_sliding_buffer(
			session, jpeg_2x2, (uint32_t)sizeof(jpeg_2x2),
			17U, &result, 0);
		if (feed_result != 0)
			return 20 + feed_result;
	}
	if (result.image_width != 2U || result.image_height != 2U ||
	    result.bytes_written != sizeof(framebuffer)) {
		return 3;
	}
	if (!dominant_red(&framebuffer[0]) ||
	    !dominant_green(&framebuffer[4]) ||
	    !dominant_blue(&framebuffer[8]) ||
	    !near_white(&framebuffer[12])) {
		return 4;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 5;

	return 0;
}

static int test_jpeg_stream_dct_scales_direct_framebuffer_to_fit(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamResult result;
	uint8_t framebuffer[1U * 1U * 4U];
	uint32_t session;

	sdk_image_stream_init();
	memset(framebuffer, 0, sizeof(framebuffer));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.output_mode = SDK_IMAGE_OUTPUT_FRAMEBUFFER;
	begin.dst_surface = SDK_SURFACE_HANDLE_FRAMEBUFFER;
	begin.dst_width = 1U;
	begin.dst_height = 1U;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.flags = SDK_IMAGE_DECODE_FLAG_FIT |
	              SDK_IMAGE_DECODE_FLAG_PRESERVE_ASPECT;
	begin.dst_address = (uintptr_t)framebuffer;
	begin.dst_pitch = 1U * 4U;
	begin.dst_length = sizeof(framebuffer);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		return 1;
	session = result.session;

	result = (struct SDKImageStreamResult){0};
	{
		int feed_result;

		feed_result = feed_stream_with_sliding_buffer(
			session, jpeg_2x2, (uint32_t)sizeof(jpeg_2x2),
			17U, &result, 0);
		if (feed_result != 0)
			return 20 + feed_result;
	}
	if (result.image_width != 2U || result.image_height != 2U ||
	    result.tile_width != 1U || result.tile_height != 1U ||
	    result.bytes_written != sizeof(framebuffer)) {
		return 3;
	}
	if ((result.flags & SDK_IMAGE_SESSION_RESULT_SCALED) == 0U)
		return 4;
	if (framebuffer[3] != 0xffU)
		return 5;

	if (sdk_image_stream_close(session) != SDK_STATUS_OK)
		return 6;

	return 0;
}

static int test_jpeg_stream_fit_accepts_oversized_source_dimensions(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamResult result;
	uint8_t framebuffer[1024U * 16U * 4U];
	unsigned char *jpeg = 0;
	unsigned long jpeg_size = 0UL;
	uint32_t session;

	if (!make_solid_rgb_jpeg(4097U, 2U, &jpeg, &jpeg_size))
		return 1;

	sdk_image_stream_init();
	memset(framebuffer, 0, sizeof(framebuffer));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.output_mode = SDK_IMAGE_OUTPUT_FRAMEBUFFER;
	begin.dst_surface = SDK_SURFACE_HANDLE_FRAMEBUFFER;
	begin.dst_width = 1024U;
	begin.dst_height = 16U;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.flags = SDK_IMAGE_DECODE_FLAG_FIT |
	              SDK_IMAGE_DECODE_FLAG_PRESERVE_ASPECT;
	begin.dst_address = (uintptr_t)framebuffer;
	begin.dst_pitch = 1024U * 4U;
	begin.dst_length = sizeof(framebuffer);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK) {
		free(jpeg);
		return 2;
	}
	session = result.session;

	result = (struct SDKImageStreamResult){0};
	{
		int feed_result;

		feed_result = feed_stream_with_sliding_buffer(
			session, jpeg, (uint32_t)jpeg_size, 257U, &result, 0);
		if (feed_result != 0) {
			sdk_image_stream_close(session);
			free(jpeg);
			return 20 + feed_result;
		}
	}
	if (result.image_width != 4097U || result.image_height != 2U ||
	    result.tile_width == 0U || result.tile_width > 1024U ||
	    result.tile_height == 0U || result.tile_height > 16U ||
	    result.bytes_written != result.tile_width * result.tile_height * 4U) {
		sdk_image_stream_close(session);
		free(jpeg);
		return 3;
	}
	if ((result.flags & SDK_IMAGE_SESSION_RESULT_SCALED) == 0U) {
		sdk_image_stream_close(session);
		free(jpeg);
		return 4;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK) {
		free(jpeg);
		return 5;
	}
	free(jpeg);
	return 0;
}

static int test_jpeg_stream_fit_scales_beyond_libjpeg_eighth_limit(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamResult result;
	uint8_t framebuffer[1024U * 16U * 4U];
	unsigned char *jpeg = 0;
	unsigned long jpeg_size = 0UL;
	uint32_t session;

	if (!make_solid_rgb_jpeg(20000U, 2U, &jpeg, &jpeg_size))
		return 1;

	sdk_image_stream_init();
	memset(framebuffer, 0, sizeof(framebuffer));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.output_mode = SDK_IMAGE_OUTPUT_FRAMEBUFFER;
	begin.dst_surface = SDK_SURFACE_HANDLE_FRAMEBUFFER;
	begin.dst_width = 1024U;
	begin.dst_height = 16U;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.flags = SDK_IMAGE_DECODE_FLAG_FIT |
	              SDK_IMAGE_DECODE_FLAG_PRESERVE_ASPECT;
	begin.dst_address = (uintptr_t)framebuffer;
	begin.dst_pitch = 1024U * 4U;
	begin.dst_length = sizeof(framebuffer);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK) {
		free(jpeg);
		return 2;
	}
	session = result.session;

	result = (struct SDKImageStreamResult){0};
	{
		int feed_result;

		feed_result = feed_stream_with_sliding_buffer(
			session, jpeg, (uint32_t)jpeg_size, 1024U, &result, 0);
		if (feed_result != 0) {
			sdk_image_stream_close(session);
			free(jpeg);
			return 20 + feed_result;
		}
	}
	if (result.image_width != 20000U || result.image_height != 2U ||
	    result.tile_width != 1024U || result.tile_height != 1U ||
	    result.bytes_written != 1024U * 4U) {
		sdk_image_stream_close(session);
		free(jpeg);
		return 3;
	}
	if ((result.flags & SDK_IMAGE_SESSION_RESULT_SCALED) == 0U) {
		sdk_image_stream_close(session);
		free(jpeg);
		return 4;
	}
	if (framebuffer[3] != 0xffU) {
		sdk_image_stream_close(session);
		free(jpeg);
		return 5;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK) {
		free(jpeg);
		return 6;
	}
	free(jpeg);
	return 0;
}

static int test_jpeg_stream_direct_scaled_output_is_sliced(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamResult result;
	uint8_t framebuffer[128U * 96U * 4U];
	unsigned char *jpeg = 0;
	unsigned long jpeg_size = 0UL;
	uint32_t direct_progress_count = 0U;
	uint32_t session;

	if (!make_solid_rgb_jpeg(300U, 200U, &jpeg, &jpeg_size))
		return 1;

	sdk_image_stream_init();
	memset(framebuffer, 0, sizeof(framebuffer));
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.output_mode = SDK_IMAGE_OUTPUT_FRAMEBUFFER;
	begin.dst_surface = SDK_SURFACE_HANDLE_FRAMEBUFFER;
	begin.dst_width = 128U;
	begin.dst_height = 96U;
	begin.output_format = SDK_SURFACE_FORMAT_BGRA8888;
	begin.flags = SDK_IMAGE_DECODE_FLAG_FIT |
	              SDK_IMAGE_DECODE_FLAG_PRESERVE_ASPECT;
	begin.dst_address = (uintptr_t)framebuffer;
	begin.dst_pitch = 128U * 4U;
	begin.dst_length = sizeof(framebuffer);
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK) {
		free(jpeg);
		return 2;
	}
	session = result.session;

	result = (struct SDKImageStreamResult){0};
	if (feed_stream_with_full_buffer(session, jpeg, (uint32_t)jpeg_size,
	                                 &result,
	                                 &direct_progress_count) != 0) {
		sdk_image_stream_close(session);
		free(jpeg);
		return 3;
	}
	if (direct_progress_count == 0U) {
		sdk_image_stream_close(session);
		free(jpeg);
		return 4;
	}
	if (result.image_width != 300U || result.image_height != 200U ||
	    result.tile_width != 128U || result.tile_height != 85U ||
	    result.bytes_written != 128U * 85U * 4U) {
		sdk_image_stream_close(session);
		free(jpeg);
		return 5;
	}
	if ((result.flags & SDK_IMAGE_SESSION_RESULT_SCALED) == 0U) {
		sdk_image_stream_close(session);
		free(jpeg);
		return 6;
	}

	if (sdk_image_stream_close(session) != SDK_STATUS_OK) {
		free(jpeg);
		return 7;
	}
	free(jpeg);
	return 0;
}

/*
 * Regression for the whole-image decode-state budget lifecycle (PR #107
 * findings 2/3/5/6): the aggregate charge is enforced across live
 * sessions, a baseline single-scan JPEG commits 0 decode state (not the
 * full-image coefficient estimate), and the core-1 poison path releases
 * the charges of the faulted sessions so the budget stays usable.
 *
 * 4096x3200 RGBA interlaced source with an RGB888 tile destination: the
 * rows keep the RGBA layout (an RGB888 surface cannot take them straight
 * in), so the whole-image interlace buffer is 3200 x (4096 x 4) =
 * 48 MiB per session. The charge commits at the header stage and lives
 * until the interlace buffer is freed, so a half-fed session still
 * holds it: two such sessions (96 MiB) exceed the 72 MiB budget while
 * one fits.
 */
static int test_decode_state_budget_charge_lifecycle(void)
{
	struct SDKImageStreamBegin begin;
	struct SDKImageStreamFeed feed;
	struct SDKImageStreamResult result;
	uint8_t *png_data = 0;
	uint32_t png_len = 0;
	uint8_t *jpg_data = 0;
	unsigned long jpg_len = 0;
	uint8_t *tile_a = 0, *tile_c = 0, *tile_d = 0;
	uint32_t tile_bytes = 4096U * 3200U * 3U;
	uint32_t session_a = 0, session_c = 0, session_j = 0, session_d = 0;
	uint32_t prefix_len;
	uint16_t status;
	int step;

	sdk_image_stream_init();
	if (!make_solid_rgba_png(4096U, 3200U, &png_data, &png_len) ||
	    !make_solid_rgb_jpeg(4096U, 3200U, &jpg_data, &jpg_len))
		return 1;
	tile_a = (uint8_t *)malloc(tile_bytes);
	tile_c = (uint8_t *)malloc(tile_bytes);
	tile_d = (uint8_t *)malloc(tile_bytes);
	if (!tile_a || !tile_c || !tile_d)
		return 2;

	/* A stream prefix that holds the IHDR but stops before the
	 * IEND: the decode stays mid-image, so the charge stays live. */
	prefix_len = png_len / 2U;

	/* A: core-1-affine session; the 48 MiB charge commits at the
	 * header stage, and the prefix-only feed leaves the decode
	 * mid-image so the charge stays live through the C/J checks
	 * and the simulated poison. */
	memset(&begin, 0, sizeof(begin));
	begin.codec = SDK_IMAGE_CODEC_PNG;
	begin.output_mode = SDK_IMAGE_OUTPUT_TILE_BUFFER;
	begin.output_format = SDK_SURFACE_FORMAT_RGB888;
	begin.tile_handle = 0x40000001UL;
	begin.tile_stride = 4096U * 3U;
	begin.tile_rows = 3200U;
	begin.tile_address = (uintptr_t)tile_a;
	begin.tile_length = tile_bytes;
	begin.core1_affine = 1U;
	step = 3;
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		goto out;
	session_a = result.session;

	step = 4;
	memset(&feed, 0, sizeof(feed));
	feed.session = session_a;
	feed.src_handle = 0x40000002UL;
	feed.src_length = prefix_len;
	memset(&result, 0, sizeof(result));
	status = sdk_image_stream_feed(&feed, png_data, &result);
	if (status != SDK_STATUS_OK)
		goto out;

	/* C: a second same-sized session must be rejected by the
	 * aggregate budget (48 + 48 MiB > 72 MiB) while A is
	 * mid-decode. */
	step = 5;
	begin.tile_handle = 0x40000002UL;
	begin.tile_address = (uintptr_t)tile_c;
	begin.core1_affine = 0U;
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		goto out;
	session_c = result.session;

	step = 6;
	memset(&feed, 0, sizeof(feed));
	feed.session = session_c;
	feed.src_handle = 0x40000003UL;
	feed.src_length = prefix_len;
	memset(&result, 0, sizeof(result));
	status = sdk_image_stream_feed(&feed, png_data, &result);
	if (status != SDK_STATUS_BAD_REQUEST)
		goto out;
	step = 7;
	if (sdk_image_stream_close(session_c) != SDK_STATUS_OK)
		goto out;

	/* J: a baseline single-scan JPEG commits 0 decode state, so it
	 * must be accepted even while A holds 48 MiB of the 72 MiB
	 * budget (a charged 4096x3200x3 coefficient pool would not fit
	 * and the reservation would reject it). */
	step = 8;
	begin.codec = SDK_IMAGE_CODEC_JPEG;
	begin.tile_handle = 0x40000003UL;
	begin.tile_address = (uintptr_t)tile_c;
	begin.core1_affine = 0U;
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		goto out;
	session_j = result.session;

	step = 9;
	memset(&feed, 0, sizeof(feed));
	feed.session = session_j;
	feed.src_handle = 0x40000004UL;
	feed.src_length = (uint32_t)jpg_len;
	feed.flags = SDK_IMAGE_SESSION_FEED_EOF;
	memset(&result, 0, sizeof(result));
	status = sdk_image_stream_feed(&feed, jpg_data, &result);
	if (status != SDK_STATUS_OK ||
	    result.image_width != 4096U ||
	    result.image_height != 3200U ||
	    result.state == SDK_IMAGE_SESSION_STATE_ERROR)
		goto out;
	step = 10;
	if (sdk_image_stream_close(session_j) != SDK_STATUS_OK)
		goto out;

	/* Simulate the core-1 fault recovery: A is still mid-decode
	 * and charged; the poison path drops the dangling session
	 * references WITHOUT running the destructors, so it must also
	 * release A's charge (the blocks themselves were freed by the
	 * decode-reclaim pass). */
	sdk_image_stream_poison_core1_sessions();

	/* D: the budget must be usable again: the session shape that
	 * was rejected while A was charged now fits. The 48 MiB
	 * reservation happens at the header stage, so an accepted feed
	 * proves the poisoned charge was released. */
	step = 11;
	begin.codec = SDK_IMAGE_CODEC_PNG;
	begin.tile_handle = 0x40000004UL;
	begin.tile_address = (uintptr_t)tile_d;
	begin.core1_affine = 0U;
	if (sdk_image_stream_begin(&begin, &result) != SDK_STATUS_OK)
		goto out;
	session_d = result.session;

	step = 12;
	memset(&feed, 0, sizeof(feed));
	feed.session = session_d;
	feed.src_handle = 0x40000005UL;
	feed.src_length = prefix_len;
	memset(&result, 0, sizeof(result));
	status = sdk_image_stream_feed(&feed, png_data, &result);
	if (status != SDK_STATUS_OK)
		goto out;
	step = 13;
	if (sdk_image_stream_close(session_d) != SDK_STATUS_OK)
		goto out;

	/* A was poisoned: closing it must reduce to a plain slot reset. */
	step = 14;
	if (sdk_image_stream_close(session_a) != SDK_STATUS_OK)
		goto out;
	step = 0;
out:
	if (step)
		printf("decode-state budget charge lifecycle failed at step %d\n",
		       step);
	free(tile_a);
	free(tile_c);
	free(tile_d);
	free(jpg_data);
	free(png_data);
	return step;
}


int main(void)
{
	int result;

	if (host_map_session_region() != 0)
		return 1;

	result = test_one_shot_jpeg_uses_decode_heap_owner();
	if (result) {
		printf("one-shot JPEG allocator ownership failed: %d\n", result);
		return 2 + result;
	}
	result = sdk_jpeg_vector_owner_main();
	if (result) {
		printf("JPEG slice vector failed: %d\n", result);
		return 4 + result;
	}

	result = test_direct_scale_row_uses_bilinear_filter();
	if (result) {
		printf("direct row scaler failed: %d\n", result);
		return 5 + result;
	}

	result = test_direct_scale_row_uses_bilinear_filter();
	if (result) {
		printf("direct row scaler failed: %d\n", result);
		return 5 + result;
	}

	result = test_direct_scale_rows_use_vertical_bilinear_filter();
	if (result) {
		printf("direct two-row scaler failed: %d\n", result);
		return 7 + result;
	}

	result = test_begin_feed_and_close_lifecycle();
	if (result) {
		printf("lifecycle failed: %d\n", result);
		return 10 + result;
	}

	result = test_validation_and_capacity();
	if (result) {
		printf("validation failed: %d\n", result);
		return 40 + result;
	}

	result = test_jpeg_stream_decodes_to_tile_buffer();
	if (result) {
		printf("jpeg stream failed: %d\n", result);
		return 70 + result;
	}

	result = test_jpeg_stream_decodes_rgb888_to_tile_buffer();
	if (result) {
		printf("rgb888 tile jpeg stream failed: %d\n", result);
		return 75 + result;
	}

	result = test_png_stream_decodes_to_tile_buffer();
	if (result) {
		printf("png tile stream failed: %d\n", result);
		return 80 + result;
	}

	result = test_png_rgb_stream_copies_rgb888_tile_rows();
	if (result) {
		printf("png rgb888 tile stream failed: %d\n", result);
		return 82 + result;
	}

	result = test_png_stream_decodes_to_direct_framebuffer();
	if (result) {
		printf("png direct stream failed: %d\n", result);
		return 85 + result;
	}

	result = test_png_stream_decodes_to_rgb888_surface();
	if (result) {
		printf("png rgb888 surface stream failed: %d\n", result);
		return 87 + result;
	}

	result = test_png_stream_preserves_bgra_alpha();
	if (result) {
		printf("png bgra alpha preservation failed: %d\n", result);
		return 89 + result;
	}

	result = test_png_stream_accepts_sdk_staging_feed_limit();
	if (result) {
		printf("png feed limit failed: %d\n", result);
		return 91 + result;
	}

	result = test_jpeg_stream_decodes_chunked_to_tile_buffer();
	if (result) {
		printf("chunked tile jpeg stream failed: %d\n", result);
		return 90 + result;
	}

	result = test_jpeg_stream_decodes_chunked_to_direct_framebuffer();
	if (result) {
		printf("chunked framebuffer jpeg stream failed: %d\n", result);
		return 110 + result;
	}

	result = test_jpeg_stream_dct_scales_direct_framebuffer_to_fit();
	if (result) {
		printf("scaled framebuffer jpeg stream failed: %d\n", result);
		return 130 + result;
	}

	result = test_jpeg_stream_fit_accepts_oversized_source_dimensions();
	if (result) {
		printf("oversized fit jpeg stream failed: %d\n", result);
		return 150 + result;
	}

	result = test_jpeg_stream_fit_scales_beyond_libjpeg_eighth_limit();
	if (result) {
		printf("eighth-limit fit jpeg stream failed: %d\n", result);
		return 180 + result;
	}

	result = test_jpeg_stream_direct_scaled_output_is_sliced();
	if (result) {
		printf("sliced direct scaled jpeg stream failed: %d\n", result);
		return 200 + result;
	}

	result = test_decode_state_budget_charge_lifecycle();
	if (result) {
		printf("decode-state budget charge lifecycle failed: %d\n", result);
		return 210 + result;
	}

	return 0;
}
