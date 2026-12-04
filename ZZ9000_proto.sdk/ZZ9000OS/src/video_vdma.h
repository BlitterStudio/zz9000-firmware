#ifndef VIDEO_VDMA_H
#define VIDEO_VDMA_H

#include <stdint.h>
#include "zz_video_modes.h"

/* The sampler writes up to a 1280-word by 1024-row, 32-bit frame. Capture
 * backing is allocated from host-visible DDR and must meet the RTL's 64-byte
 * address-alignment requirement. */
#define VIDEO_VDMA_WORD_BYTES 4U
#define VIDEO_VIDEOCAP_MAX_WORDS          1280U
#define VIDEO_VIDEOCAP_MAX_ROWS           1024U
#define VIDEO_VIDEOCAP_BACKING_ALIGNMENT  64U
#define VIDEO_VIDEOCAP_BACKING_SIZE \
	(VIDEO_VIDEOCAP_MAX_WORDS * VIDEO_VDMA_WORD_BYTES * \
	 VIDEO_VIDEOCAP_MAX_ROWS)

/* PAL filtered 800x600 preserves its tuned pre-row scanout origin. This is
 * deliberately a delta from the runtime capture backing rather than a fixed
 * DDR address. */
#define VIDEO_VIDEOCAP_PAL_800X600_SCANOUT_DELTA 0x00000d08U
#define VIDEO_VIDEOCAP_BACKING_RESERVATION_SIZE \
	(VIDEO_VIDEOCAP_BACKING_SIZE + \
	 VIDEO_VIDEOCAP_PAL_800X600_SCANOUT_DELTA + \
	 VIDEO_VIDEOCAP_BACKING_ALIGNMENT - 1U)

static inline uint32_t video_vdma_line_bytes(uint32_t hsize, uint32_t hdiv)
{
	if (hdiv == 0U)
		return 0U;

	return (hsize * VIDEO_VDMA_WORD_BYTES) / hdiv;
}

static inline uint32_t video_vdma_native_row_start(uint32_t capture_address)
{
	return capture_address;
}

static inline uint32_t video_videocap_scanout_address(uint32_t capture_address,
		uint32_t ntsc, uint32_t full_width, uint32_t base_mode)
{
	if (ntsc != 0U || full_width != 0U ||
	    base_mode != ZZVMODE_800x600)
		return video_vdma_native_row_start(capture_address);

	return capture_address - VIDEO_VIDEOCAP_PAL_800X600_SCANOUT_DELTA;
}

/* The capture scan window can reach below the last row a field writes: the
 * PAL filtered profile scans 300 rows and a field writes 284 (field lines
 * minus crop minus 2). Those rows are cleared only when capture is
 * reprogrammed, so whatever a transient field wrote there stays on screen
 * (issue #179: after a cold start, a field taken as interlaced writes every
 * other row into them). Returns the length of that tail of the window
 * (scan_end exclusive) and sets *start to its first byte; returns 0 when the
 * written rows reach scan_end. field_rows is the completed post-crop row
 * count of one field. An interlaced frame weaves two fields at stride 2,
 * and the longer field and its parity add up to two rows. */
static inline uint32_t video_videocap_unwritten_tail(uint32_t capture_address,
		uint32_t scan_end, uint32_t pitch_bytes, uint32_t field_rows,
		uint32_t interlace, uint32_t *start)
{
	uint32_t rows = interlace != 0U ? 2U * field_rows + 2U : field_rows;
	uint32_t tail;

	*start = 0U;
	if (field_rows == 0U || pitch_bytes == 0U)
		return 0U;
	tail = capture_address + rows * pitch_bytes;
	if (tail >= scan_end)
		return 0U;
	*start = tail;
	return scan_end - tail;
}

static inline uint32_t video_vdma_stride_bytes(uint32_t hsize, uint32_t hdiv,
                                               uint32_t framebuffer_pan_width,
                                               uint32_t stride_div)
{
	if (hdiv == 0U)
		return 0U;

	if (framebuffer_pan_width != 0U &&
	    framebuffer_pan_width != (hsize / hdiv)) {
		return (framebuffer_pan_width * VIDEO_VDMA_WORD_BYTES *
		        stride_div) / hdiv;
	}

	return video_vdma_line_bytes(hsize, hdiv);
}

#endif
