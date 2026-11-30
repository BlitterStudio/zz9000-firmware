/*
 * MiniGL getter output sizes shared by the frontend and SVC boundary.
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef ZZAPP_GL_CONTRACT_H
#define ZZAPP_GL_CONTRACT_H

#include <stdint.h>

/* Accept the native opt-in even when building against an older AAR header. */
#define ZZAPP_GL_BIND_STENCIL4 16U

/* These tokens and input extents must agree at the SVC and list recorder. */
#define ZZAPP_GL_COMPILE 0x1300U
#define ZZAPP_GL_COMPILE_AND_EXECUTE 0x1301U
#define ZZAPP_GL_LAST_PRIMITIVE 0x0009U /* GL_POLYGON */

static inline uint32_t zzapp_gl_list_element_bytes(uint32_t type)
{
    switch (type) {
    case 0x1400U: case 0x1401U: return 1U; /* BYTE, UNSIGNED_BYTE */
    case 0x1402U: case 0x1403U: case 0x1407U: return 2U; /* SHORT, UNSIGNED_SHORT, 2_BYTES */
    case 0x1408U: return 3U; /* 3_BYTES */
    case 0x1404U: case 0x1405U: case 0x1406U: case 0x1409U: return 4U;
    default: return 0U;
    }
}

static inline uint32_t zzapp_gl_vector_values(uint32_t pname)
{
    switch (pname) {
    case 0x1204U: /* spot direction */
        return 3U;
    case 0x1200U: case 0x1201U: case 0x1202U: case 0x1203U:
    case 0x1600U: case 0x1602U: /* AMBIENT..POSITION, EMISSION, AMBIENT_AND_DIFFUSE */
    case 0x0b53U: case 0x0b66U: case 0x2201U: /* model ambient, fog/texenv color */
        return 4U;
    default:
        return 1U;
    }
}

/* Includes the legacy component counts and MiniGL's source format aliases. */
static inline uint32_t zzapp_gl_pixel_size(uint32_t format, uint32_t type)
{
    uint32_t components;

    switch (format) {
    case 1U: case 0x1900U: case 0x1902U: case 0x1903U: case 0x1906U:
    case 0x1909U: case 0x8049U: components = 1U; break;
    case 2U: case 0x190aU: case 0x701aU: case 0x701bU: components = 2U; break;
    case 3U: case 0x1907U: case 0x80e0U: components = 3U; break;
    case 4U: case 0x1908U: case 0x80e1U: case 0x7018U: case 0x7019U:
        components = 4U; break;
    default: return 0U;
    }
    switch (type) {
    case 0x1400U: case 0x1401U: return components;
    case 0x1402U: case 0x1403U: return components * 2U;
    case 0x1404U: case 0x1405U: case 0x1406U: return components * 4U;
    case 0x701aU: case 0x701bU: case 0x8033U: case 0x8363U: return 2U;
    case 0x8034U: case 0x8035U: case 0x8367U: return 4U;
    default: return 0U;
    }
}

typedef struct {
    uint32_t offset, stride, row_bytes, extent;
} zzapp_gl_pixel_layout_t;

/* Call with positive dimensions and the effective (validated) pixel store. */
static inline int zzapp_gl_pixel_layout(uint32_t width, uint32_t height,
                                       uint32_t pixel, uint32_t alignment,
                                       uint32_t row_length, uint32_t skip_rows,
                                       uint32_t skip_pixels,
                                       zzapp_gl_pixel_layout_t *out)
{
    uint64_t stride = (uint64_t)(row_length ? row_length : width) * pixel;
    uint64_t rows = (uint64_t)skip_rows + height - 1U;
    uint64_t extent;

    if (!pixel || !alignment)
        return 0;
    stride = (stride + alignment - 1U) & ~(uint64_t)(alignment - 1U);
    if (stride > UINT32_MAX || rows > UINT32_MAX ||
        (extent = rows * stride) > UINT32_MAX)
        return 0;
    extent += ((uint64_t)skip_pixels + width) * pixel;
    if (extent > UINT32_MAX)
        return 0;
    out->offset = (uint32_t)(skip_rows * stride + (uint64_t)skip_pixels * pixel);
    out->stride = (uint32_t)stride;
    out->row_bytes = width * pixel;
    out->extent = (uint32_t)extent;
    return 1;
}

/* The DrawPixels subset is narrower than the texture upload formats. */
static inline uint32_t zzapp_gl_draw_pixel_size(uint32_t format, uint32_t type)
{
    if (type == 0x1401U) {
        if (format == 0x1908U) return 4U; /* RGBA */
        if (format == 0x1909U) return 1U; /* LUMINANCE */
    }
    return format == 0x1902U && type == 0x1403U ? 2U : 0U;
}

/* Bitmap row length/skip pixels are in bits, alignment is in bytes.
 * offset points at the first containing byte; bit is the index in it. */
static inline int zzapp_gl_bitmap_layout(uint32_t width, uint32_t height,
                                       uint32_t alignment, uint32_t row_length,
                                       uint32_t skip_rows, uint32_t skip_pixels,
                                       zzapp_gl_pixel_layout_t *out)
{
    uint64_t stride = ((uint64_t)(row_length ? row_length : width) + 7U) / 8U;
    uint64_t rows = (uint64_t)skip_rows + height - 1U;
    uint64_t row_end = ((uint64_t)skip_pixels + width + 7U) / 8U;
    uint64_t extent;

    if (!alignment)
        return 0;
    stride = (stride + alignment - 1U) & ~(uint64_t)(alignment - 1U);
    if (stride > UINT32_MAX || rows > UINT32_MAX ||
        (extent = rows * stride) > UINT32_MAX ||
        extent + row_end > UINT32_MAX)
        return 0;
    out->offset = (uint32_t)(skip_rows * stride + skip_pixels / 8U);
    out->stride = (uint32_t)stride;
    out->row_bytes = (uint32_t)row_end - skip_pixels / 8U;
    out->extent = (uint32_t)(extent + row_end);
    return 1;
}

static inline uint32_t zzapp_gl_get_values(uint32_t pname)
{
    switch (pname) {
    case 0x0b02U:
        return 3U;
    case 0x0b00U: case 0x0b03U: case 0x0b04U: case 0x0b06U:
    case 0x0b07U: case 0x0b53U: case 0x0b66U: case 0x0ba2U:
    case 0x0c10U: case 0x0c22U: case 0x0c23U: case 0x8005U:
        return 4U;
    case 0x0b40U: case 0x0b70U: case 0x0d3aU:
    case 0x846dU: case 0x846eU: case 0x846fU:
        return 2U;
    case 0x0ba6U: case 0x0ba7U: case 0x0ba8U:
        return 16U;
    default:
        return 1U;
    }
}

#endif
