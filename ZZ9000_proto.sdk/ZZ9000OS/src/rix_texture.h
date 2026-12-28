/*
 * RasterIX external texture upload conversion for ZZ9000.
 * Derived from RasterIX by ToNi3141; SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef RIX_TEXTURE_H
#define RIX_TEXTURE_H

#include <stddef.h>
#include <stdint.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "rix_cmd.h"

/* The RGBA8 texel the card's CPU copies hold for an R5G6B5 value: field * 255
 * / max rounded down, alpha 255.  Its RGB565 conversion gives the value
 * back. */
static inline uint32_t rix_texture_expand_565(uint32_t v)
{
    return (((v >> 11) * 255U / 31U) << 24) | ((((v >> 5) & 63U) * 255U / 63U) << 16) |
           (((v & 31U) * 255U / 31U) << 8) | 255U;
}

#if defined(__ARM_NEON)
/* The same for eight values: (v * 2106) >> 8 is v * 255 / 31 for every 5-bit v
 * and (v * 1036 + 12) >> 8 is v * 255 / 63 for every 6-bit v. */
static inline void rix_texture_expand_565x8(uint32_t *rgba, uint16x8_t v)
{
    uint16x8_t r = vshrq_n_u16(v, 11);
    uint16x8_t g = vandq_u16(vshrq_n_u16(v, 5), vdupq_n_u16(63U));
    uint16x8_t b = vandq_u16(v, vdupq_n_u16(31U));
    uint8x8x4_t out;

    /* A texel word is 0xRRGGBBAA: A is its first byte in memory. */
    out.val[0] = vdup_n_u8(255U);
    out.val[1] = vshrn_n_u16(vmulq_n_u16(b, 2106U), 8);
    out.val[2] = vshrn_n_u16(vmlaq_n_u16(vdupq_n_u16(12U), g, 1036U), 8);
    out.val[3] = vshrn_n_u16(vmulq_n_u16(r, 2106U), 8);
    vst4_u8((uint8_t *)rgba, out);
}
#endif

/* Converts RRGGBBAA client texels to the RasterIX device format.  The output
 * is explicitly little-endian, so it is suitable for the ARM's DDR upload.
 * LA88 stores alpha in the first byte and luminance (the red channel) in the
 * second. */
int rix_texture_convert_rgba8_le(uint8_t *destination, size_t destination_size,
                                 const uint32_t *rgba, size_t texel_count,
                                 enum RixTextureFormat format);
/* TextureSampler's sparse mip layout, in texels, for power-of-two dimensions
 * no larger than 256.  A full virtual texture is 128 2 KiB pages. */
uint32_t rix_texture_mip_offset(uint8_t width_log2, uint8_t height_log2,
                                uint8_t level);

#endif
