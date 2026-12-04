/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 *
 * Host-side checks for video VDMA sizing helpers.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "video_vdma.h"
#include "video_scale.h"
#include <stdint.h>
#include <stdio.h>

static int expect_u32(const char *label, uint32_t actual, uint32_t expected)
{
	if (actual != expected) {
		printf("%s: got %u expected %u\n", label, actual, expected);
		return 0;
	}

	return 1;
}

static int test_line_bytes_do_not_grow_with_stream_width(void)
{
	if (!expect_u32("1080p32 line bytes",
	                video_vdma_line_bytes(1920U, 1U), 7680U)) {
		return 1;
	}
	if (!expect_u32("1080p16 line bytes",
	                video_vdma_line_bytes(1920U, 2U), 3840U)) {
		return 2;
	}
	if (!expect_u32("1080p8 line bytes",
	                video_vdma_line_bytes(1920U, 4U), 1920U)) {
		return 3;
	}
	if (!expect_u32("2560x1440x32 line bytes",
	                video_vdma_line_bytes(2560U, 1U), 10240U)) {
		return 4;
	}
	if (!expect_u32("1280x1024x32 line bytes",
	                video_vdma_line_bytes(1280U, 1U), 5120U)) {
		return 5;
	}

	return 0;
}

static int test_pan_stride_uses_framebuffer_width(void)
{
	if (!expect_u32("unscaled 32-bit pan stride",
	                video_vdma_stride_bytes(1920U, 1U, 2048U, 1U),
	                8192U)) {
		return 1;
	}
	if (!expect_u32("scaled 32-bit pan stride",
	                video_vdma_stride_bytes(1280U, 2U, 800U, 2U),
	                3200U)) {
		return 2;
	}
	if (!expect_u32("16-bit pan stride",
	                video_vdma_stride_bytes(1920U, 2U, 2048U, 1U),
	                4096U)) {
		return 3;
	}
	if (!expect_u32("1280x1024x32 pan stride",
	                video_vdma_stride_bytes(1280U, 1U, 0U, 1U),
	                5120U)) {
		return 4;
	}

	return 0;
}

static int test_default_stride_matches_line_bytes(void)
{
	if (!expect_u32("default 32-bit stride",
	                video_vdma_stride_bytes(1920U, 1U, 0U, 1U), 7680U)) {
		return 1;
	}
	if (!expect_u32("matching pan width falls back to line bytes",
	                video_vdma_stride_bytes(1920U, 1U, 1920U, 1U), 7680U)) {
		return 2;
	}
	if (!expect_u32("matching scaled pan width falls back to line bytes",
	                video_vdma_stride_bytes(1280U, 2U, 640U, 2U), 2560U)) {
		return 3;
	}

	return 0;
}

static int test_native_scanout_uses_capture_backing(void)
{
	const uint32_t capture_base = 0x03400000U;
	const uint32_t alternate_base = 0x05200000U;

	if (!expect_u32("capture backing capacity",
	                VIDEO_VIDEOCAP_BACKING_SIZE, 5242880U)) {
		return 1;
	}
	if (!expect_u32("1280 native row-aligned start",
	                video_vdma_native_row_start(capture_base),
	                capture_base)) {
		return 2;
	}
	if (!expect_u32("ntsc filtered 800x600 uses backing",
	                video_videocap_scanout_address(capture_base, 1U, 0U,
	                ZZVMODE_800x600), capture_base)) {
		return 3;
	}
	if (!expect_u32("ntsc full width uses backing",
	                video_videocap_scanout_address(capture_base, 1U, 1U,
	                ZZVMODE_800x600), capture_base)) {
		return 4;
	}
	if (!expect_u32("pal filtered 720x576 uses backing",
	                video_videocap_scanout_address(capture_base, 0U, 0U,
	                ZZVMODE_720x576), capture_base)) {
		return 5;
	}
	if (!expect_u32("pal filtered 800x600 keeps relative origin",
	                video_videocap_scanout_address(capture_base, 0U, 0U,
	                ZZVMODE_800x600),
	                capture_base - VIDEO_VIDEOCAP_PAL_800X600_SCANOUT_DELTA)) {
		return 6;
	}
	if (!expect_u32("pal origin follows relocated backing",
	                video_videocap_scanout_address(alternate_base, 0U, 0U,
	                ZZVMODE_800x600),
	                alternate_base - VIDEO_VIDEOCAP_PAL_800X600_SCANOUT_DELTA)) {
		return 7;
	}

	return 0;
}

static int test_centered_output_keeps_native_content_geometry(uint32_t profile)
{
	struct video_videocap_geometry full =
		video_videocap_output_geometry(ZZ_VIDEOCAP_OUTPUT_FULL_60);
	struct video_videocap_geometry centered =
		video_videocap_output_geometry(profile);

	if (!expect_u32("full canvas width", full.canvas_width, 1280U) ||
	    !expect_u32("full canvas height", full.canvas_height, 1024U) ||
	    !expect_u32("full content width", full.content_width, 1280U) ||
	    !expect_u32("full content height", full.content_height, 1024U) ||
	    !expect_u32("centered canvas width", centered.canvas_width, 1920U) ||
	    !expect_u32("centered canvas height", centered.canvas_height, 1080U) ||
	    !expect_u32("centered content width", centered.content_width, 1280U) ||
	    !expect_u32("centered content height", centered.content_height, 1024U) ||
	    !expect_u32("centered viewport x", centered.viewport_x, 320U) ||
	    !expect_u32("centered viewport y", centered.viewport_y, 28U)) {
		return 1;
	}

	if (!expect_u32("centered VDMA line bytes",
	                video_vdma_line_bytes(centered.content_width, 1U),
	                5120U) ||
	    !expect_u32("centered VDMA pitch",
	                video_vdma_stride_bytes(centered.content_width, 1U,
	                                        0U, 1U), 5120U) ||
	    !expect_u32("centered progressive capture rows",
	                centered.content_height /
	                video_vertical_scale_factor(
	                    video_videocap_scalemode(1U, 0U, 0U)), 256U) ||
	    !expect_u32("centered interlaced capture rows",
	                centered.content_height /
	                video_vertical_scale_factor(
	                    video_videocap_scalemode(1U, 1U, 0U)), 512U)) {
		return 2;
	}

	return 0;
}

/* PAL filtered 800x600: the VDMA scans 300 rows (600 interlaced) of 3200
 * bytes from 834 words before the backing, and a field writes 284 rows. */
static int test_unwritten_tail_is_below_written_rows(void)
{
	const uint32_t backing = 0x03400000U;
	const uint32_t pitch = 3200U;
	const uint32_t origin = backing - VIDEO_VIDEOCAP_PAL_800X600_SCANOUT_DELTA;
	uint32_t start;

	if (!expect_u32("progressive tail length",
	                video_videocap_unwritten_tail(backing,
	                origin + 300U * pitch, pitch, 284U, 0U, &start),
	                origin + 300U * pitch - (backing + 284U * pitch)) ||
	    !expect_u32("progressive tail starts after row 283",
	                start, backing + 284U * pitch)) {
		return 1;
	}
	/* Woven fields of 285 and 284 rows: the A4000 wrote up to row 568, and
	 * a 285-row field on odd rows would end at 569. */
	if (!expect_u32("interlaced tail length",
	                video_videocap_unwritten_tail(backing,
	                origin + 600U * pitch, pitch, 285U, 1U, &start),
	                origin + 600U * pitch - (backing + 570U * pitch)) ||
	    !expect_u32("interlaced tail starts after the woven rows",
	                start, backing + 570U * pitch)) {
		return 2;
	}
	/* Full width scans 256 rows of 5120 bytes: the field covers them. */
	if (!expect_u32("no tail when the field fills the window",
	                video_videocap_unwritten_tail(backing,
	                backing + 256U * 5120U, 5120U, 284U, 0U, &start), 0U) ||
	    !expect_u32("no tail start", start, 0U)) {
		return 3;
	}
	if (!expect_u32("no tail before a row count is published",
	                video_videocap_unwritten_tail(backing,
	                origin + 300U * pitch, pitch, 0U, 0U, &start), 0U)) {
		return 4;
	}

	return 0;
}

static int test_tail_rows_wait_for_agreeing_fields(void)
{
	uint32_t seen[VIDEO_VIDEOCAP_TAIL_SAMPLES];
	uint32_t i;

	for (i = 0U; i < VIDEO_VIDEOCAP_TAIL_SAMPLES; i++)
		seen[i] = 284U;
	if (!expect_u32("steady progressive", video_videocap_tail_rows(seen, 0U),
	                284U))
		return 1;
	seen[3] = 285U;
	if (!expect_u32("one odd progressive field",
	                video_videocap_tail_rows(seen, 0U), 0U))
		return 2;
	if (!expect_u32("interlaced N/N+1 takes the larger",
	                video_videocap_tail_rows(seen, 1U), 285U))
		return 3;
	seen[5] = 300U;
	if (!expect_u32("interlaced jump of more than a row",
	                video_videocap_tail_rows(seen, 1U), 0U))
		return 4;
	for (i = 0U; i < VIDEO_VIDEOCAP_TAIL_SAMPLES; i++)
		seen[i] = 284U;
	seen[7] = 0U;
	if (!expect_u32("no count published yet",
	                video_videocap_tail_rows(seen, 0U), 0U))
		return 5;

	return 0;
}

int main(void)
{
	int result;

	result = test_line_bytes_do_not_grow_with_stream_width();
	if (result)
		return 10 + result;

	result = test_pan_stride_uses_framebuffer_width();
	if (result)
		return 30 + result;

	result = test_default_stride_matches_line_bytes();
	if (result)
		return 50 + result;

	result = test_native_scanout_uses_capture_backing();
	if (result)
		return 70 + result;

	result = test_unwritten_tail_is_below_written_rows();
	if (result)
		return 80 + result;

	result = test_tail_rows_wait_for_agreeing_fields();
	if (result)
		return 85 + result;

	result = test_centered_output_keeps_native_content_geometry(
		ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60);
	if (result)
		return 90 + result;
	result = test_centered_output_keeps_native_content_geometry(
		ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_50);
	if (result)
		return 100 + result;
	result = test_centered_output_keeps_native_content_geometry(
		ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_MATCH);
	if (result)
		return 110 + result;

	return 0;
}
