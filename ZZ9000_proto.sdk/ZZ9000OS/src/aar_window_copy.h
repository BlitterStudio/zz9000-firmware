/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AAR_WINDOW_COPY_H
#define AAR_WINDOW_COPY_H

#include <stdint.h>
#include <string.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "aar_card_scale.h"
#include "l2_maint.h"
#include "memorymap.h"
#include "surface_allocator.h"

struct aar_window_copy_args {
	uint32_t src_offset;
	uint32_t dst_offset;
	uint16_t src_pitch;
	uint16_t dst_pitch;
	uint16_t row_bytes;
};

struct aar_window_scanout {
	uint32_t address;
	uint32_t bytes;
	uint32_t split_address;
	int nc_alias;
};

/* Whether one client allocation holds [start, end). The span may begin
 * anywhere inside it. */
static inline int aar_window_copy_heap_owns(uint64_t start, uint64_t end)
{
	if (start < HOST_VISIBLE_HEAP_ADDRESS || end > HOST_VISIBLE_HEAP_END)
		return 0;

	/* The allocator tracks fixed reservations as blocks too. They are
	 * not client allocations and must not be used by this command. */
#define OVERLAPS_CONTROL(address, size) || (start < (uint64_t)(address) + (size) && end > (address))
	if (0 Z3_HOST_CONTROL_RANGES(OVERLAPS_CONTROL))
		return 0;
#undef OVERLAPS_CONTROL

	return surface_allocator_contains((uint32_t)start, (uint32_t)(end - start));
}

static inline void aar_window_copy_row(uint8_t *dst, const uint8_t *src, size_t bytes,
				       int noncacheable)
{
#ifdef __ARM_NEON
	/* The A9 needs both 32-byte source lines in flight for each burst.
	 * Leave short rows and cached blitter sources to memcpy. */
	if (noncacheable && bytes >= 1024U) {
		while (bytes >= 64U) {
			if (bytes > 544U) {
				__builtin_prefetch(src + 512);
				__builtin_prefetch(src + 544);
			}
			uint8x16_t v0 = vld1q_u8(src);
			uint8x16_t v1 = vld1q_u8(src + 16);
			uint8x16_t v2 = vld1q_u8(src + 32);
			uint8x16_t v3 = vld1q_u8(src + 48);
			vst1q_u8(dst, v0);
			vst1q_u8(dst + 16, v1);
			vst1q_u8(dst + 32, v2);
			vst1q_u8(dst + 48, v3);
			dst += 64;
			src += 64;
			bytes -= 64;
		}
	}
#else
	(void)noncacheable;
#endif
	memcpy(dst, src, bytes);
}

/* The caller keeps both buffers live and the destination bitmap locked
 * through the synchronous copy. Validate physical spans before translating
 * either one to a CPU address. Keep the whole copy out of main so that
 * the linker can place the burst loop without a call on every row. */
static __attribute__((noinline))
int aar_window_copy_rows(const struct aar_window_copy_args *args, uint16_t rows,
			 const struct aar_window_scanout *scanout,
			 uint8_t *(*card_ptr)(uint32_t))
{
	if (rows == 0 || rows > 4096 || args->row_bytes == 0 ||
	    args->row_bytes > 16384 || args->src_pitch < args->row_bytes ||
	    args->dst_pitch < args->row_bytes)
		return 0;

	uint64_t src = (uint64_t)args->src_offset + ADDR_ADJ;
	uint64_t dst = (uint64_t)args->dst_offset + ADDR_ADJ;
	uint64_t src_end = src + (uint64_t)(rows - 1U) * args->src_pitch + args->row_bytes;
	uint64_t dst_end = dst + (uint64_t)(rows - 1U) * args->dst_pitch + args->row_bytes;
	int vram = dst >= Z3_P96_VRAM_ADDRESS && dst_end <= Z3_P96_VRAM_END;

	if ((src < dst_end && dst < src_end) ||
	    !aar_window_copy_heap_owns(src, src_end) ||
	    (!vram && !aar_window_copy_heap_owns(dst, dst_end)))
		return 0;

	/* Staging bitmaps can also be in P96 VRAM. Keep them cached for
	 * the blitter; only the VDMA reads pixels directly from DDR. */
	int visible = vram && scanout->bytes &&
		((dst_end > scanout->address && dst < (uint64_t)scanout->address + scanout->bytes) ||
		 (scanout->split_address && dst_end > scanout->split_address &&
		  dst < (uint64_t)scanout->split_address + scanout->bytes));
	uint32_t address = (uint32_t)dst;
	uint32_t bytes = (uint32_t)(dst_end - dst);
	int noncacheable = visible && scanout->nc_alias;
	if (noncacheable) {
		/* P96 can redraw between any two copies. */
		l2_maint_dcache_prepare_nc_range(address, bytes);
		address = P96_VRAM_NC_ALIAS(address);
	}

	const uint8_t *src_ptr = card_ptr((uint32_t)src);
	uint8_t *dst_ptr = card_ptr(address);
	if (args->src_pitch == args->row_bytes && args->dst_pitch == args->row_bytes) {
		memcpy(dst_ptr, src_ptr, (size_t)(src_end - src));
	} else {
		for (uint32_t row = 0; row < rows; ++row)
			aar_window_copy_row(dst_ptr + row * args->dst_pitch,
					    src_ptr + row * args->src_pitch,
					    args->row_bytes, noncacheable);
	}
	if (visible) {
		if (scanout->nc_alias)
			l2_maint_dcache_publish_nc_range(address, bytes);
		else
			l2_maint_dcache_clean_written_range(address, bytes);
	}
	return 1;
}

/*
 * The scale target command (REG_ZZ_AAR_SCALE_TARGET) reuses the copy's
 * source, destination, destination pitch and row bytes; `rows` is the
 * rectangle's height. The source must start a live host-heap allocation (the
 * runtime checks at bind that it is the display's surface); the rectangle
 * must lie in Picasso96 VRAM, the screen's bitmap. Rows 0 names no rectangle:
 * it drops whatever is recorded for the source, live or already freed.
 */
static inline int aar_scale_target_from_args(const struct aar_window_copy_args *args,
					     uint16_t rows,
					     struct aar_scale_target *out)
{
	uint64_t src = (uint64_t)args->src_offset + ADDR_ADJ;
	uint64_t dst = (uint64_t)args->dst_offset + ADDR_ADJ;
	uint64_t dst_end;

	if (rows > 4096 || src > UINT32_MAX)
		return 0;
	memset(out, 0, sizeof(*out));
	out->src = (uint32_t)src;
	if (rows == 0)
		return 1;
	if (!aar_window_copy_heap_owns(src, src + 1U) ||
	    !surface_allocator_owns((uint32_t)src, 1U) ||
	    args->row_bytes == 0 || args->row_bytes > 16384 ||
	    args->dst_pitch < args->row_bytes)
		return 0;
	dst_end = dst + (uint64_t)(rows - 1U) * args->dst_pitch + args->row_bytes;
	if (dst < Z3_P96_VRAM_ADDRESS || dst_end > Z3_P96_VRAM_END)
		return 0;
	out->dst = (uint32_t)dst;
	out->dst_pitch = args->dst_pitch;
	out->row_bytes = args->row_bytes;
	out->rows = rows;
	return 1;
}

#endif
