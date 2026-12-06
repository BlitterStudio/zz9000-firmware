/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AAR_WINDOW_COPY_H
#define AAR_WINDOW_COPY_H

#include <stdint.h>
#include <string.h>

#include "memorymap.h"
#include "surface_allocator.h"

struct aar_window_copy_args {
	uint32_t src_offset;
	uint32_t dst_offset;
	uint16_t src_pitch;
	uint16_t dst_pitch;
	uint16_t row_bytes;
};

static inline int aar_window_copy_heap_owns(uint64_t start, uint64_t end)
{
	if (start < HOST_VISIBLE_HEAP_ADDRESS || end > HOST_VISIBLE_HEAP_END)
		return 0;

	/* The allocator tracks fixed reservations as blocks too. They are
	 * not client allocations and must not be used by this command. */
#define IS_CONTROL_BASE(address, size) || start == (address)
	if (0 Z3_HOST_CONTROL_RANGES(IS_CONTROL_BASE))
		return 0;
#undef IS_CONTROL_BASE

	return surface_allocator_owns((uint32_t)start, (uint32_t)(end - start));
}

/* The caller keeps both buffers live through the synchronous copy.
 * card_ptr maps a physical address only after both spans are validated. */
static inline int aar_window_copy_rows(const struct aar_window_copy_args *args,
				       uint16_t rows, uint8_t *(*card_ptr)(uint32_t))
{
	if (rows == 0 || rows > 4096 || args->row_bytes == 0 ||
	    args->row_bytes > 16384 || args->src_pitch < args->row_bytes ||
	    args->dst_pitch < args->row_bytes)
		return 0;

	uint64_t src = (uint64_t)args->src_offset + ADDR_ADJ;
	uint64_t dst = (uint64_t)args->dst_offset + ADDR_ADJ;
	uint64_t src_end = src + (uint64_t)(rows - 1U) * args->src_pitch + args->row_bytes;
	uint64_t dst_end = dst + (uint64_t)(rows - 1U) * args->dst_pitch + args->row_bytes;

	if ((src < dst_end && dst < src_end) ||
	    !aar_window_copy_heap_owns(src, src_end) ||
	    (!(dst >= Z3_P96_VRAM_ADDRESS && dst_end <= Z3_P96_VRAM_END) &&
	     !aar_window_copy_heap_owns(dst, dst_end)))
		return 0;

	const uint8_t *src_ptr = card_ptr((uint32_t)src);
	uint8_t *dst_ptr = card_ptr((uint32_t)dst);
	if (args->src_pitch == args->row_bytes && args->dst_pitch == args->row_bytes) {
		memcpy(dst_ptr, src_ptr, (size_t)(src_end - src));
	} else {
		for (uint32_t row = 0; row < rows; ++row)
			memcpy(dst_ptr + row * args->dst_pitch,
			       src_ptr + row * args->src_pitch, args->row_bytes);
	}
	return 1;
}

#endif
