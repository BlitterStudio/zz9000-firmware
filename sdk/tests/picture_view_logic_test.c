/*
 * Logic checks for shared zz9k-view picture viewer helpers.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "../tools/zz9k-picture-viewer.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_file(const char *path)
{
	FILE *file;
	long length;
	char *data;

	file = fopen(path, "rb");
	if (!file)
		return 0;
	if (fseek(file, 0, SEEK_END) != 0) {
		fclose(file);
		return 0;
	}
	length = ftell(file);
	if (length < 0) {
		fclose(file);
		return 0;
	}
	if (fseek(file, 0, SEEK_SET) != 0) {
		fclose(file);
		return 0;
	}

	data = (char *)malloc((size_t)length + 1U);
	if (!data) {
		fclose(file);
		return 0;
	}
	if (fread(data, 1U, (size_t)length, file) != (size_t)length) {
		free(data);
		fclose(file);
		return 0;
	}

	data[length] = '\0';
	fclose(file);
	return data;
}

static int expect_contains(const char *source, const char *needle)
{
	if (strstr(source, needle))
		return 1;

	printf("missing %s\n", needle);
	return 0;
}

static int expect_not_contains(const char *source, const char *needle)
{
	if (!strstr(source, needle))
		return 1;

	printf("unexpected %s\n", needle);
	return 0;
}

int main(int argc, char **argv)
{
	uint8_t jpeg_header[4] = {0xff, 0xd8, 0xff, 0xe0};
	uint8_t png_header[8] = {
		0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a
	};
	static const uint8_t webp_lossy_header[30] = {
		'R', 'I', 'F', 'F', 0x64, 0x00, 0x00, 0x00, 'W', 'E', 'B', 'P',
		'V', 'P', '8', ' ', 0x58, 0x00, 0x00, 0x00, 0xf0, 0x02, 0x00,
		0x9d, 0x01, 0x2a, 0x03, 0x00, 0x05, 0x00
	};
	static const uint8_t webp_lossless_header[30] = {
		'R', 'I', 'F', 'F', 0x62, 0x00, 0x00, 0x00, 'W', 'E', 'B', 'P',
		'V', 'P', '8', 'L', 0x55, 0x00, 0x00, 0x00, 0x2f, 0x02, 0xc0,
		0x00, 0x10, 0x57, 0x40, 0x20, 0x40, 0x91
	};
	static const uint8_t webp_anim_header[30] = {
		'R', 'I', 'F', 'F', 0x84, 0x00, 0x00, 0x00, 'W', 'E', 'B', 'P',
		'V', 'P', '8', 'X', 0x0a, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00,
		0x00, 0x05, 0x00, 0x00, 0x03, 0x00, 0x00
	};
	static const uint8_t wave_header[30] = {
		'R', 'I', 'F', 'F', 0x64, 0x00, 0x00, 0x00, 'W', 'A', 'V', 'E',
		'f', 'm', 't', ' ', 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x02,
		0x00, 0x44, 0xac, 0x00, 0x00, 0x10, 0x00
	};
	static const uint8_t avi_header[30] = {
		'R', 'I', 'F', 'F', 0x64, 0x00, 0x00, 0x00, 'A', 'V', 'I', ' ',
		'L', 'I', 'S', 'T', 0x10, 0x00, 0x00, 0x00, 0x68, 0x64, 0x72,
		0x6c, 0x61, 0x76, 0x69, 0x68, 0x38, 0x00
	};
	uint8_t unknown_header[8] = {0};
	char *viewer_argv[4] = {
		"zz9k-view",
		"Work:Pictures/test.jpg",
		"Work:Pictures/alpha test.png",
		"RAM:bad.bin"
	};
	char *empty_argv[1] = {"zz9k-view"};
	char *option_argv[2] = {"zz9k-view", "--resize"};
	char *null_file_argv[2] = {"zz9k-view", 0};
	char *empty_file_argv[2] = {"zz9k-view", ""};
	ZZ9KPictureViewerArgs args;
	ZZ9KPictureViewerImage image;
	char title[128];
	char *source;
	int ok;

	if (argc != 2) {
		printf("usage: %s <tools/zz9k-view.c>\n", argv[0]);
		return 2;
	}

	if (zz9k_picture_viewer_detect_codec(jpeg_header, sizeof(jpeg_header)) !=
	    ZZ9K_PICTURE_VIEWER_CODEC_JPEG) {
		printf("did not detect JPEG header\n");
		return 1;
	}
	if (zz9k_picture_viewer_detect_codec(png_header, sizeof(png_header)) !=
	    ZZ9K_PICTURE_VIEWER_CODEC_PNG) {
		printf("did not detect PNG header\n");
		return 2;
	}
	if (zz9k_picture_viewer_detect_codec(unknown_header,
	                                     sizeof(unknown_header)) !=
	    ZZ9K_PICTURE_VIEWER_CODEC_UNKNOWN) {
		printf("accepted unknown picture header\n");
		return 3;
	}
	if (zz9k_picture_viewer_detect_codec(webp_lossy_header,
	                                     sizeof(webp_lossy_header)) !=
	        ZZ9K_PICTURE_VIEWER_CODEC_WEBP ||
	    zz9k_picture_viewer_detect_codec(webp_lossless_header,
	                                     sizeof(webp_lossless_header)) !=
	        ZZ9K_PICTURE_VIEWER_CODEC_WEBP ||
	    zz9k_picture_viewer_detect_codec(webp_anim_header,
	                                     sizeof(webp_anim_header)) !=
	        ZZ9K_PICTURE_VIEWER_CODEC_WEBP) {
		printf("did not detect WebP header\n");
		return 50;
	}
	if (zz9k_picture_viewer_detect_codec(wave_header, sizeof(wave_header)) !=
	    ZZ9K_PICTURE_VIEWER_CODEC_UNKNOWN) {
		printf("accepted WAVE header as picture\n");
		return 51;
	}
	if (zz9k_picture_viewer_detect_codec(avi_header, sizeof(avi_header)) !=
	    ZZ9K_PICTURE_VIEWER_CODEC_UNKNOWN) {
		printf("accepted AVI header as picture\n");
		return 52;
	}
	if (zz9k_picture_viewer_detect_codec(webp_lossy_header, 12U) !=
	        ZZ9K_PICTURE_VIEWER_CODEC_UNKNOWN ||
	    zz9k_picture_viewer_detect_codec(webp_lossy_header, 20U) !=
	        ZZ9K_PICTURE_VIEWER_CODEC_UNKNOWN) {
		printf("accepted truncated WebP header\n");
		return 53;
	}

	memset(&args, 0, sizeof(args));
	if (!zz9k_picture_viewer_parse_args(4, viewer_argv, &args) ||
	    args.file_count != 3U ||
	    strcmp(args.files[1], "Work:Pictures/alpha test.png") != 0) {
		printf("did not parse viewer file list\n");
		return 4;
	}
	if (!zz9k_picture_viewer_parse_args(1, empty_argv, &args) ||
	    args.file_count != 0U) {
		printf("could not start viewer with the requester\n");
		return 5;
	}
	if (zz9k_picture_viewer_parse_args(2, option_argv, &args)) {
		printf("accepted unsupported viewer option\n");
		return 6;
	}
	if (zz9k_picture_viewer_parse_args(2, 0, &args)) {
		printf("accepted null viewer argv\n");
		return 11;
	}
	if (zz9k_picture_viewer_parse_args(4, viewer_argv, 0)) {
		printf("accepted null viewer args output\n");
		return 12;
	}
	if (zz9k_picture_viewer_parse_args(2, null_file_argv, &args)) {
		printf("accepted null viewer file arg\n");
		return 13;
	}
	if (zz9k_picture_viewer_parse_args(2, empty_file_argv, &args)) {
		printf("accepted empty viewer file arg\n");
		return 14;
	}
	if (zz9k_picture_viewer_decode_format() !=
	        ZZ9K_SURFACE_FORMAT_BGRA8888 ||
	    !zz9k_picture_viewer_framebuffer_format_supported(
	        ZZ9K_SURFACE_FORMAT_BGRA8888) ||
	    !zz9k_picture_viewer_framebuffer_format_supported(
	        ZZ9K_SURFACE_FORMAT_RGB565) ||
	    !zz9k_picture_viewer_framebuffer_format_supported(
	        ZZ9K_SURFACE_FORMAT_RGB555) ||
	    zz9k_picture_viewer_framebuffer_format_supported(
	        ZZ9K_SURFACE_FORMAT_INDEX8) ||
	    zz9k_picture_viewer_framebuffer_format_supported(
	        ZZ9K_SURFACE_FORMAT_ARGB8888)) {
		printf("did not classify viewer framebuffer formats\n");
		return 15;
	}
	if (zz9k_picture_viewer_framebuffer_requires_conversion(
	        ZZ9K_SURFACE_FORMAT_BGRA8888) ||
	    !zz9k_picture_viewer_framebuffer_requires_conversion(
	        ZZ9K_SURFACE_FORMAT_RGB565) ||
	    !zz9k_picture_viewer_framebuffer_requires_conversion(
	        ZZ9K_SURFACE_FORMAT_RGB555) ||
	    zz9k_picture_viewer_framebuffer_requires_conversion(
	        ZZ9K_SURFACE_FORMAT_INDEX8)) {
		printf("did not classify viewer framebuffer conversion\n");
		return 16;
	}
	{
		uint32_t scale_flags =
			ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BILINEAR |
			ZZ9K_SERVICE_FLAG_IMAGE_SCALE_CLIPPED;

		if (!zz9k_picture_viewer_image_service_supported(
		        8U, scale_flags, ZZ9K_SURFACE_FORMAT_BGRA8888) ||
		    zz9k_picture_viewer_image_service_supported(
		        8U, scale_flags, ZZ9K_SURFACE_FORMAT_RGB565) ||
		    zz9k_picture_viewer_image_service_supported(
		        8U, scale_flags, ZZ9K_SURFACE_FORMAT_RGB555) ||
		    !zz9k_picture_viewer_image_service_supported(
		        8U,
		        scale_flags |
		        ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BGRA_TO_RGB555_RGB565,
		        ZZ9K_SURFACE_FORMAT_RGB565) ||
		    !zz9k_picture_viewer_image_service_supported(
		        8U,
		        scale_flags |
		        ZZ9K_SERVICE_FLAG_IMAGE_SCALE_BGRA_TO_RGB555_RGB565,
		        ZZ9K_SURFACE_FORMAT_RGB555) ||
		    zz9k_picture_viewer_image_service_supported(
		        7U, scale_flags, ZZ9K_SURFACE_FORMAT_BGRA8888) ||
		    zz9k_picture_viewer_image_service_supported(
		        8U, 0U, ZZ9K_SURFACE_FORMAT_BGRA8888) ||
		    zz9k_picture_viewer_image_service_supported(
		        8U, scale_flags, ZZ9K_SURFACE_FORMAT_INDEX8)) {
			printf("did not gate viewer image service by format\n");
			return 17;
		}
	}

	if (strcmp(zz9k_picture_viewer_basename("Work:Pictures/test.jpg"),
	           "test.jpg") != 0 ||
	    strcmp(zz9k_picture_viewer_basename("SYS:Prefs/alpha test.png"),
	           "alpha test.png") != 0 ||
	    strcmp(zz9k_picture_viewer_basename(
		           "Work:Pictures\\nested\\test.png"),
	           "test.png") != 0 ||
	    strcmp(zz9k_picture_viewer_basename("plain.jpg"),
	           "plain.jpg") != 0) {
		printf("did not format viewer basenames\n");
		return 7;
	}

	zz9k_picture_viewer_image_init(&image);
	image.codec = ZZ9K_PICTURE_VIEWER_CODEC_PNG;
	image.path = "Work:Pictures/alpha test.png";
	image.width = 640U;
	image.height = 480U;
	if (!zz9k_picture_viewer_format_title(title, sizeof(title), 2U, 3U,
	                                      &image) ||
	    strcmp(title,
	           "ZZ9000 View 2/3 PNG 640 x 480 - alpha test.png") != 0) {
		printf("did not format viewer title: %s\n", title);
		return 8;
	}

	zz9k_picture_viewer_image_init(&image);
	image.codec = ZZ9K_PICTURE_VIEWER_CODEC_WEBP;
	image.path = "Work:Pictures/test.webp";
	image.width = 640U;
	image.height = 480U;
	if (!zz9k_picture_viewer_format_title(title, sizeof(title), 2U, 3U,
	                                      &image) ||
	    strcmp(title,
	           "ZZ9000 View 2/3 WebP 640 x 480 - test.webp") != 0) {
		printf("did not format WebP viewer title: %s\n", title);
		return 54;
	}

	if (zz9k_picture_viewer_next_index(2U, 3U) != 0U ||
	    zz9k_picture_viewer_previous_index(0U, 3U) != 2U ||
	    zz9k_picture_viewer_next_index(0U, 0U) != 0U ||
	    zz9k_picture_viewer_previous_index(0U, 0U) != 0U ||
	    zz9k_picture_viewer_next_index(0U, 1U) != 0U ||
	    zz9k_picture_viewer_previous_index(0U, 1U) != 0U) {
		printf("did not wrap viewer navigation\n");
		return 9;
	}

	if (zz9k_picture_viewer_action_from_keys('q', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_QUIT ||
	    zz9k_picture_viewer_action_from_keys('Q', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_QUIT ||
	    zz9k_picture_viewer_action_from_keys(0x1bU, 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_QUIT ||
	    zz9k_picture_viewer_action_from_keys(0U, 0x45U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_QUIT ||
	    zz9k_picture_viewer_action_from_keys(' ', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_NEXT ||
	    zz9k_picture_viewer_action_from_keys(0U, 0x4dU) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_NEXT ||
	    zz9k_picture_viewer_action_from_keys(0U, 0x4eU) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_NEXT ||
	    zz9k_picture_viewer_action_from_keys(0x08U, 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_PREVIOUS ||
	    zz9k_picture_viewer_action_from_keys(0U, 0x41U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_PREVIOUS ||
	    zz9k_picture_viewer_action_from_keys(0U, 0x4cU) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_PREVIOUS ||
	    zz9k_picture_viewer_action_from_keys(0U, 0x4fU) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_PREVIOUS ||
	    zz9k_picture_viewer_action_from_keys('r', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_REDRAW ||
	    zz9k_picture_viewer_action_from_keys('R', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_REDRAW ||
	    zz9k_picture_viewer_action_from_keys('o', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_OPEN ||
	    zz9k_picture_viewer_action_from_keys('F', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_FIT ||
	    zz9k_picture_viewer_action_from_keys('1', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_ACTUAL ||
	    zz9k_picture_viewer_action_from_keys('+', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_IN ||
	    zz9k_picture_viewer_action_from_keys('=', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_IN ||
	    zz9k_picture_viewer_action_from_keys('-', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_ZOOM_OUT ||
	    zz9k_picture_viewer_action_from_keys('\r', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_FULLSCREEN ||
	    zz9k_picture_viewer_action_from_keys(0U, 0x44U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_FULLSCREEN ||
	    zz9k_picture_viewer_action_from_keys('s', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_SLIDESHOW ||
	    zz9k_picture_viewer_action_from_keys('S', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_SLIDESHOW ||
	    zz9k_picture_viewer_action_from_keys('x', 0U) !=
	        ZZ9K_PICTURE_VIEWER_ACTION_NONE) {
		printf("did not map viewer keys\n");
		return 10;
	}

	{
		ZZ9KFbRect inner = {19, 47, 320, 201};
		ZZ9KViewPort view;

		if (!zz9k_picture_viewer_layout(&view, &inner, 1000, 500, 100, 680, 299) ||
		    view.source.x != 680 || view.source.y != 299 ||
		    view.source.w != 320 || view.source.h != 201 ||
		    view.draw.x != 19 || view.draw.y != 47 ||
		    view.draw.w != 320 || view.draw.h != 201) {
			printf("actual size lost the bottom-right pixels\n");
			return 55;
		}
		inner.w = 420;
		if (!zz9k_picture_viewer_layout(&view, &inner, 1000, 500, 100, 680, 135) ||
		    view.source.x != 580 || view.source.y != 135 ||
		    view.draw.w != 420 || view.source.w != 420) {
			printf("resize did not clamp the horizontal scroll position\n");
			return 56;
		}
		if (!zz9k_picture_viewer_layout(&view, &inner, 111, 500, 100, 99, 50) ||
		    view.source.x || view.source.y != 50 ||
		    view.draw.x != 173 || view.draw.y != 47 ||
		    view.draw.w != 111 || view.draw.h != 201) {
			printf("actual size did not center the shorter axis\n");
			return 57;
		}
		if (!zz9k_picture_viewer_layout(&view, &inner, 1000, 500, 0, 580, 135) ||
		    view.source.x || view.source.y ||
		    view.source.w != 1000 || view.source.h != 500 ||
		    view.draw.x != 28 || view.draw.y != 47 ||
		    view.draw.w != 402 || view.draw.h != 201) {
			printf("fit did not restore the full image and aspect ratio\n");
			return 58;
		}
	}

	{
		ZZ9KFbRect inner = {19, 47, 320, 201};
		ZZ9KViewPort view;

		if (!zz9k_picture_viewer_layout(&view, &inner, 1000, 500, 200, 999, 999) ||
		    view.source.x != 840 || view.source.y != 400 ||
		    view.source.w != 160 || view.source.h != 100 ||
		    view.draw.x != 19 || view.draw.y != 47 ||
		    view.draw.w != 320 || view.draw.h != 200) {
			printf("magnified view did not end at the last pixel\n");
			return 68;
		}
		if (!zz9k_picture_viewer_layout(&view, &inner, 1000, 500, 50, 999, 999) ||
		    view.source.x != 360 || view.source.y != 98 ||
		    view.source.w != 640 || view.source.h != 402 ||
		    view.draw.w != 320 || view.draw.h != 201) {
			printf("reduced view did not map the viewport to the image\n");
			return 69;
		}
		if (!zz9k_picture_viewer_layout(&view, &inner, 10, 5, 1600, 3, 3) ||
		    view.source.x || view.source.y ||
		    view.source.w != 10 || view.source.h != 5 ||
		    view.draw.x != 99 || view.draw.y != 107 ||
		    view.draw.w != 160 || view.draw.h != 80) {
			printf("small magnified picture was not centered\n");
			return 70;
		}
		if (!zz9k_picture_viewer_layout(&view, &inner, 1, 1, 1, 0, 0) ||
		    view.source.w != 1 || view.source.h != 1 ||
		    view.draw.w != 1 || view.draw.h != 1 ||
		    zz9k_picture_viewer_layout(&view, &inner, 1, 1, -1, 0, 0)) {
			printf("accepted an empty or negative zoom\n");
			return 71;
		}
	}

	{
		ZZ9KFbRect inner = {0, 0, 320, 200};
		ZZ9KViewPort view;
		int zoom = 100, steps = 0;

		/* Fit is 32% here, between two levels. */
		if (!zz9k_picture_viewer_layout(&view, &inner, 1000, 500, 0, 0, 0) ||
		    zz9k_picture_viewer_zoom_steps(&view, 1) != 33 ||
		    zz9k_picture_viewer_zoom_steps(&view, -1) != 25) {
			printf("zoom did not start from the fitted scale\n");
			return 72;
		}
		/* A fit which is exactly a level must still move. */
		if (!zz9k_picture_viewer_layout(&view, &inner, 640, 400, 0, 0, 0) ||
		    zz9k_picture_viewer_zoom_steps(&view, 1) != 67 ||
		    zz9k_picture_viewer_zoom_steps(&view, -1) != 33) {
			printf("zoom stuck on a fitted level\n");
			return 73;
		}
		/* A one-pixel minimum on the short side must not turn a zoom
		 * out into a zoom in. Both pictures are fitted at 20%. */
		if (!zz9k_picture_viewer_layout(&view, &inner, 1600, 2, 0, 0, 0) ||
		    zz9k_picture_viewer_zoom_steps(&view, -1) != 16 ||
		    zz9k_picture_viewer_zoom_steps(&view, 1) != 25 ||
		    !zz9k_picture_viewer_layout(&view, &inner, 2, 1000, 0, 0, 0) ||
		    zz9k_picture_viewer_zoom_steps(&view, -1) != 16 ||
		    zz9k_picture_viewer_zoom_steps(&view, 1) != 25) {
			printf("zoom followed the clamped dimension of a thin picture\n");
			return 97;
		}
		/* Beyond the last level zooming in stays fitted. */
		if (!zz9k_picture_viewer_layout(&view, &inner, 1, 1, 0, 0, 0) ||
		    zz9k_picture_viewer_zoom_steps(&view, 1) != 0 ||
		    zz9k_picture_viewer_zoom_steps(&view, -1) != 1600) {
			printf("zooming in on a tiny picture shrank it\n");
			return 74;
		}
		view.zoom = 100;
		if (zz9k_picture_viewer_zoom_steps(&view, 3) != 200 ||
		    zz9k_picture_viewer_zoom_steps(&view, -3) != 50 ||
		    zz9k_picture_viewer_zoom_steps(&view, 0) != 100 ||
		    zz9k_picture_viewer_zoom_steps(&view, 40) != 1600 ||
		    zz9k_picture_viewer_zoom_steps(&view, -40) != 1) {
			printf("batched wheel steps lost movement or overshot a zoom limit\n");
			return 79;
		}
		view.zoom = 90;
		if (zz9k_picture_viewer_zoom_steps(&view, 1) != 100 ||
		    zz9k_picture_viewer_zoom_steps(&view, -1) != 75) {
			printf("zoom did not snap to the neighbouring level\n");
			return 75;
		}
		for (view.zoom = 100;
		     zz9k_picture_viewer_zoom_steps(&view, 1) != view.zoom; ++steps)
			view.zoom = zz9k_picture_viewer_zoom_steps(&view, 1);
		zoom = view.zoom;
		while (steps--)
			view.zoom = zz9k_picture_viewer_zoom_steps(&view, -1);
		if (zoom != 1600 || view.zoom != 100) {
			printf("zoom in and out did not return to actual size\n");
			return 76;
		}
		view.zoom = 1;
		if (zz9k_picture_viewer_zoom_steps(&view, -1) != 1) {
			printf("zoomed out past the smallest level\n");
			return 77;
		}
	}

	{
		ZZ9KFbRect inner = {0, 0, 320, 201};
		ZZ9KViewPort fit, old, next;
		const ZZ9KViewAnchor center = {0};

		if (!zz9k_picture_viewer_layout(&old, &inner, 1000, 500, 100, 200, 100) ||
		    !zz9k_picture_viewer_layout(&next, &inner, 1000, 500, 200, 0, 0)) {
			printf("could not lay out views to center\n");
			return 78;
		}
		zz9k_picture_viewer_anchor(&next, &old, 1000, 500, &center);
		if (next.source.x != 280 || next.source.y != 150) {
			printf("zoom in moved the center\n");
			return 79;
		}
		if (!zz9k_picture_viewer_layout(&old, &inner, 1000, 500, 100, 0, 0)) {
			printf("could not lay out views to center\n");
			return 78;
		}
		zz9k_picture_viewer_anchor(&old, &next, 1000, 500, &center);
		if (old.source.x != 200 || old.source.y != 100) {
			printf("zoom out did not return to the same place\n");
			return 80;
		}
		if (!zz9k_picture_viewer_layout(&fit, &inner, 1000, 500, 0, 0, 0)) {
			printf("could not lay out views to center\n");
			return 78;
		}
		zz9k_picture_viewer_anchor(&old, &fit, 1000, 500, &center);
		if (old.source.x != 340 || old.source.y != 150) {
			printf("zoom from fit did not use the middle of the picture\n");
			return 81;
		}
		/* Near a corner the new view stays inside the picture. */
		next.source.x = 840;
		next.source.y = 0;
		zz9k_picture_viewer_anchor(&old, &next, 1000, 500, &center);
		if (old.source.x != 680 || old.source.y != 0) {
			printf("centering left the picture\n");
			return 82;
		}
	}

	{
		ZZ9KFbRect inner = {47, 33, 320, 200};
		ZZ9KViewPort old, next, fit;
		ZZ9KViewAnchor pointer = {1, 100, 206};

		if (!zz9k_picture_viewer_layout(&old, &inner, 1000, 500, 100, 200, 80) ||
		    !zz9k_picture_viewer_layout(&next, &inner, 1000, 500, 200, 0, 0) ||
		    !zz9k_picture_viewer_layout(&fit, &inner, 1000, 500, 0, 0, 0))
			return 83;
		/* The pointer is 53,173 in a panned view: image pixel 253,253. */
		zz9k_picture_viewer_anchor(&next, &old, 1000, 500, &pointer);
		if (next.source.x != 227 || next.source.y != 167) {
			printf("zoom moved the pixel under the pointer\n");
			return 84;
		}
		zz9k_picture_viewer_anchor(&old, &next, 1000, 500, &pointer);
		if (old.source.x != 200 || old.source.y != 80) {
			printf("wheel round trip changed the scroll position\n");
			return 85;
		}
		/* Fit draws at (47,53) with a 20 pixel margin on either side. */
		pointer.x = 127;
		pointer.y = 93;
		zz9k_picture_viewer_anchor(&old, &fit, 1000, 500, &pointer);
		if (old.source.x != 171 || old.source.y != 66) {
			printf("wheel ignored Fit margins or original image dimensions\n");
			return 86;
		}
		pointer.y = 52;
		zz9k_picture_viewer_anchor(&old, &fit, 1000, 500, &pointer);
		if (old.source.x != 340 || old.source.y != 150) {
			printf("wheel over a margin did not fall back to the center\n");
			return 87;
		}
		next.source.x = 840;
		next.source.y = 0;
		pointer.y = 155;
		zz9k_picture_viewer_anchor(&old, &next, 1000, 500, &pointer);
		if (old.source.x != 680 || old.source.y != 0) {
			printf("pointer zoom exposed pixels beyond the picture\n");
			return 88;
		}
	}

	{
		ZZ9KFbRect clip = {12, 8, 41, 30}, visible = {17, 15, 23, 16};
		ZZ9KFbRect margins[4];
		unsigned i, x, y;
		unsigned count = zz9k_picture_viewer_margins(&clip, &visible, margins);

		/* Every background pixel must be cleared once, no image pixel twice. */
		for (y = 0; y < 40; ++y) {
			for (x = 0; x < 60; ++x) {
				unsigned fills = 0;
				int background = x >= 12 && x < 53 && y >= 8 && y < 38 &&
				                 !(x >= 17 && x < 40 && y >= 15 && y < 31);
				for (i = 0; i < count; ++i) {
					if (x - margins[i].x < margins[i].w &&
					    y - margins[i].y < margins[i].h)
						++fills;
				}
				if (fills != (unsigned)background) {
					printf("incorrect background at %u,%u\n", x, y);
					return 59;
				}
			}
		}
	}

	{
		ZZ9KFbRect area = {20, 42, 1866, 996}, from, to, strips[4];
		ZZ9KViewPort old, next;

		if (!zz9k_picture_viewer_layout(&old, &area, 4000, 2000, 100, 0, 16) ||
		    !zz9k_picture_viewer_layout(&next, &area, 4000, 2000, 100, 32, 0) ||
		    zz9k_picture_viewer_scroll_rects(&old, &next, &from, &to)) {
			printf("reused a view with missing screen pixels\n");
			return 64;
		}
		old.reusable = 1;
		if (!zz9k_picture_viewer_scroll_rects(&old, &next, &from, &to) ||
		    from.x != 52 || from.y != 42 || to.x != 20 || to.y != 58 ||
		    to.w != 1834 || to.h != 980 ||
		    zz9k_picture_viewer_margins(&area, &to, strips) != 2 ||
		    strips[0].x != 20 || strips[0].y != 42 ||
		    strips[0].w != 1866 || strips[0].h != 16 ||
		    strips[1].x != 1854 || strips[1].y != 58 ||
		    strips[1].w != 32 || strips[1].h != 980) {
			printf("diagonal pan left a hole or painted the corner twice\n");
			return 65;
		}
		next.reusable = 1;
		if (!zz9k_picture_viewer_scroll_rects(&next, &old, &from, &to) ||
		    from.x != 20 || from.y != 58 || to.x != 52 || to.y != 42 ||
		    zz9k_picture_viewer_scroll_rects(&old, &old, &from, &to)) {
			printf("reverse scroll or stationary redraw reused wrong pixels\n");
			return 66;
		}
		next.draw.x++;
		if (zz9k_picture_viewer_scroll_rects(&old, &next, &from, &to) ||
		    !zz9k_picture_viewer_layout(&next, &area, 4000, 2000, 100, 1866, 16) ||
		    zz9k_picture_viewer_scroll_rects(&old, &next, &from, &to)) {
			printf("reused pixels after moving the window or jumping a page\n");
			return 67;
		}
	}

	{
		ZZ9KFbRect area = {20, 42, 828, 526}, from, to, strips[4];
		ZZ9KViewPort old, next;
		if (!zz9k_picture_viewer_layout(&old, &area, 2160, 1260, 200, 0, 24) ||
		    !zz9k_picture_viewer_layout(&next, &area, 2160, 1260, 200, 16, 8))
			return 89;
		old.reusable = 1;
		if (!zz9k_picture_viewer_scroll_rects(&old, &next, &from, &to) ||
		    from.x != 52 || from.y != 42 || to.x != 20 || to.y != 74 ||
		    from.w != 796 || from.h != 494 || to.w != 796 || to.h != 494 ||
		    zz9k_picture_viewer_margins(&area, &to, strips) != 2 ||
		    strips[0].w * strips[0].h + strips[1].w * strips[1].h !=
		    828 * 32 + 494 * 32) {
			printf("2x pan did not preserve the screen overlap\n");
			return 90;
		}
		/* Identical screen extents do not imply the same scale. */
		if (!zz9k_picture_viewer_layout(&next, &area, 2160, 1260, 100, 8, 8) ||
		    zz9k_picture_viewer_scroll_rects(&old, &next, &from, &to))
			return 91;

		/* At 150%, two source columns shift exactly three pixels, one
		 * column changes the sample phase and cannot be blitted. */
		if (!zz9k_picture_viewer_layout(&old, &area, 2160, 1260, 150, 2, 0) ||
		    !zz9k_picture_viewer_layout(&next, &area, 2160, 1260, 150, 0, 0))
			return 92;
		old.reusable = 1;
		if (!zz9k_picture_viewer_scroll_rects(&old, &next, &from, &to) ||
		    to.x != 23 || from.x != 20 || to.w != 825 || to.h != 525)
			return 93;
		next.source.x = 1;
		if (zz9k_picture_viewer_scroll_rects(&old, &next, &from, &to)) {
			printf("fractional pan reused pixels on the wrong sample grid\n");
			return 94;
		}
		/* At 125% this width draws 662 columns into 827 pixels, so
		 * even a four-column shift is not exactly five pixels. */
		if (!zz9k_picture_viewer_layout(&old, &area, 2160, 1260, 125, 4, 0) ||
		    !zz9k_picture_viewer_layout(&next, &area, 2160, 1260, 125, 0, 0))
			return 95;
		old.reusable = 1;
		if (zz9k_picture_viewer_scroll_rects(&old, &next, &from, &to))
			return 96;
	}

	{
		ZZ9KFbRect inner = {19, 47, 320, 201};
		ZZ9KFbRect visible = {59, 77, 50, 40};
		ZZ9KSurface framebuffer;
		ZZ9KSurfaceCopyDesc copy;
		ZZ9KViewPort view;

		memset(&framebuffer, 0, sizeof(framebuffer));
		framebuffer.handle = ZZ9K_SURFACE_HANDLE_FRAMEBUFFER;
		framebuffer.format = ZZ9K_SURFACE_FORMAT_BGRA8888;
		zz9k_picture_viewer_image_init(&image);
		image.surface.handle = 0x40000001UL;
		image.surface.format = ZZ9K_SURFACE_FORMAT_BGRA8888;

		if (!zz9k_picture_viewer_layout(&view, &inner, 1000, 500, 100, 100, 60) ||
		    !zz9k_picture_viewer_build_copy_desc(&copy, &framebuffer, &image,
		                                         &view, &visible) ||
		    copy.src_surface != 0x40000001UL ||
		    copy.dst_surface != ZZ9K_SURFACE_HANDLE_FRAMEBUFFER ||
		    copy.src_x != 140 || copy.src_y != 90 ||
		    copy.dst_x != 59 || copy.dst_y != 77 ||
		    copy.width != 50 || copy.height != 40 || copy.flags != 0) {
			printf("clipped copy did not follow the scroll position\n");
			return 60;
		}
		framebuffer.format = ZZ9K_SURFACE_FORMAT_RGB565;
		if (zz9k_picture_viewer_build_copy_desc(&copy, &framebuffer, &image,
		                                        &view, &visible)) {
			printf("copied a picture which needs conversion\n");
			return 61;
		}
		framebuffer.format = ZZ9K_SURFACE_FORMAT_BGRA8888;
		image.preview_width = 500U;
		image.preview_height = 250U;
		if (zz9k_picture_viewer_build_copy_desc(&copy, &framebuffer, &image,
		                                        &view, &visible)) {
			printf("copied a reduced preview\n");
			return 62;
		}
		image.preview_width = 0U;
		image.preview_height = 0U;
		if (!zz9k_picture_viewer_layout(&view, &inner, 1000, 500, 0, 0, 0) ||
		    zz9k_picture_viewer_build_copy_desc(&copy, &framebuffer, &image,
		                                        &view, &visible)) {
			printf("copied a picture which needs fitting\n");
			return 63;
		}
		if (!zz9k_picture_viewer_layout(&view, &inner, 1000, 500, 200, 0, 0) ||
		    zz9k_picture_viewer_build_copy_desc(&copy, &framebuffer, &image,
		                                        &view, &visible)) {
			printf("copied a picture which needs zooming\n");
			return 83;
		}
	}

	source = read_file(argv[1]);
	if (!source) {
		printf("failed to read %s\n", argv[1]);
		return 22;
	}

	ok = 1;
	ok &= expect_not_contains(source, "system(");
	ok &= expect_not_contains(source, "zz9k_view_build_command");
	ok &= expect_not_contains(source, "zz9k-jpeg --view");
	ok &= expect_not_contains(source, "zz9k-png --view");
	ok &= expect_not_contains(source, "zz9k-webp --view");
	ok &= expect_contains(source, "zz9k_jpeg_decode_viewer_image");
	ok &= expect_contains(source, "zz9k_png_decode_viewer_image");
	ok &= expect_contains(source, "zz9k_webp_decode_viewer_image");
	ok &= expect_contains(source, "zz9k_picture_viewer_render_image");
	ok &= expect_contains(source, "zz9k_image_window_set_title");
	ok &= expect_contains(source, "zz9k_view_format_window_title");
	ok &= expect_contains(source, "ZZ9000 View %lu/%lu %s");
	ok &= expect_contains(
		source, "zz9k_picture_viewer_framebuffer_format_supported");
	ok &= expect_contains(
		source, "zz9k_picture_viewer_image_service_supported");

	free(source);
	if (!ok)
		return 23;

	return 0;
}
