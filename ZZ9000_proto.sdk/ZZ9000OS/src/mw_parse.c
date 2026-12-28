/*
 * ZZ9000 MiniGL Wire Protocol v9 Packet Parser & Validator
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "mw_parse.h"
#include <math.h>

static int mw_isfinite(float f)
{
    return isfinite(f);
}

static int mw_finite(const uint8_t *p, size_t count)
{
    size_t i;
    for (i = 0; i < count; ++i) {
        if (!mw_isfinite(mw_bef(p + i * 4)))
            return 0;
    }
    return 1;
}

static int mw_compare(uint32_t v)
{
    return v >= 0x200 && v <= 0x207;
}

static int mw_factor(uint32_t v)
{
    return v <= 1 || (v >= 0x300 && v <= 0x308);
}

static int mw_buffer(uint32_t v)
{
    return v == 0 || v == 0x400 || v == 0x402 || v == 0x404 || v == 0x405 || v == 0x408;
}

static int mw_environment(uint32_t v)
{
    return v == 0x1e01 || v == 0x2100 || v == 0x2101 || v == 0xbe2 || v == 0x104 ||
           v == MW_GL_COMBINE;
}

static int mw_unit(uint32_t v)
{
    return v < MW_MAX_TEXTURE_UNITS;
}

static int mw_float_bits(const uint8_t *p, float lo, float hi)
{
    float f = mw_bef(p);

    return isfinite(f) && f >= lo && f <= hi;
}

/* GL 1.1 internal formats (base and sized) accepted for texture images. */
static int mw_internal_format(uint32_t v)
{
    return (v >= 1 && v <= 4) ||
           v == 0x1906 || v == 0x1907 || v == 0x1908 || v == 0x1909 || v == 0x190a ||
           (v >= 0x803b && v <= 0x805b && v != 0x804e) ||
           v == 0x2a10;
}

/* Bytes per pixel of a packed type and the formats GL 1.2 allows it with;
 * zero when the pair is not valid. */
static uint32_t mw_packed_pixel_bytes(uint32_t format, uint32_t type)
{
    switch (type) {
    case 0x8032: /* UNSIGNED_BYTE_3_3_2 */
    case 0x8362: /* UNSIGNED_BYTE_2_3_3_REV */
        return (format == 0x1907 || format == 0x80e0) ? 1U : 0U;
    case 0x8363: /* UNSIGNED_SHORT_5_6_5 */
    case 0x8364: /* UNSIGNED_SHORT_5_6_5_REV */
        return (format == 0x1907 || format == 0x80e0) ? 2U : 0U;
    case 0x8033: /* UNSIGNED_SHORT_4_4_4_4 */
    case 0x8365: /* UNSIGNED_SHORT_4_4_4_4_REV */
    case 0x8034: /* UNSIGNED_SHORT_5_5_5_1 */
    case 0x8366: /* UNSIGNED_SHORT_1_5_5_5_REV */
        return (format == 0x1908 || format == 0x80e1) ? 2U : 0U;
    case 0x8035: /* UNSIGNED_INT_8_8_8_8 */
    case 0x8367: /* UNSIGNED_INT_8_8_8_8_REV */
    case 0x8036: /* UNSIGNED_INT_10_10_10_2 */
    case 0x8368: /* UNSIGNED_INT_2_10_10_10_REV */
        return (format == 0x1908 || format == 0x80e1) ? 4U : 0U;
    default:
        return 0U;
    }
}

static int mw_raw_layout(uint32_t format, uint32_t type, uint32_t *pixel_bytes)
{
    uint32_t components;

    switch (format) {
    case MW_RAW_ARGB_4444:
        if (type == 0x8033) {
            *pixel_bytes = 2;
            return 1;
        }
        return 0;
    case MW_RAW_UBYTE_ARGB:
        components = 4;
        break;
    case 0x1900:
    case 0x1903:
    case 0x1906:
    case 0x1909:
    case 0x8049:
        components = 1;
        break;
    case 0x190a:
        components = 2;
        break;
    case 0x1907:
    case 0x80e0:
        components = 3;
        break;
    case 0x1908:
    case 0x80e1:
        components = 4;
        break;
    default:
        return 0;
    }

    if (type >= 0x8032 && type <= 0x8036) {
        *pixel_bytes = mw_packed_pixel_bytes(format, type);
        return *pixel_bytes != 0U;
    }
    if (type >= 0x8362 && type <= 0x8368) {
        *pixel_bytes = mw_packed_pixel_bytes(format, type);
        return *pixel_bytes != 0U;
    }

    switch (type) {
    case 0x1400:
    case 0x1401:
        *pixel_bytes = components;
        return 1;
    case 0x1402:
    case 0x1403:
        *pixel_bytes = components * 2;
        return 1;
    case 0x1404:
    case 0x1405:
    case 0x1406:
        *pixel_bytes = components * 4;
        return 1;
    default:
        return 0;
    }
}

static int mw_raw(const uint8_t *p, size_t bytes, int sub)
{
    const size_t header = sub ? 60 : 56;
    const size_t unpack = sub ? 32 : 28;
    uint32_t width, height, format, type, alignment, row_length;
    uint32_t skip_rows, skip_pixels, swap, lsb, source, pixel;
    uint64_t source_width, row, need;

    if (bytes < header)
        return 0;

    width = mw_be32(p + (sub ? 16 : 12));
    height = mw_be32(p + (sub ? 20 : 16));
    format = mw_be32(p + (sub ? 24 : 20));
    type = mw_be32(p + (sub ? 28 : 24));
    alignment = mw_be32(p + unpack);
    row_length = mw_be32(p + unpack + 4);
    skip_rows = mw_be32(p + unpack + 8);
    skip_pixels = mw_be32(p + unpack + 12);
    swap = mw_be32(p + unpack + 16);
    lsb = mw_be32(p + unpack + 20);
    source = mw_be32(p + header - 4);

    if (!width || !height || width > MW_MAX_DIMENSION || height > MW_MAX_DIMENSION ||
        !mw_raw_layout(format, type, &pixel) ||
        !(alignment == 1 || alignment == 2 || alignment == 4 || alignment == 8) ||
        swap > 1 || lsb > 1)
        return 0;

    source_width = row_length ? row_length : width;
    if (source_width < (uint64_t)skip_pixels + width)
        return 0;

    row = ((source_width * pixel + alignment - 1) / alignment) * alignment;
    need = (uint64_t)skip_rows * row + (uint64_t)skip_pixels * pixel +
           ((uint64_t)height - 1) * row + (uint64_t)width * pixel;

    return ((!sub && source == 0) || need == source) &&
           (header + (( (uint64_t)source + 3) & ~(uint64_t)3) == bytes);
}

static int mw_color_table(const uint8_t *p, size_t bytes)
{
    uint32_t target, width, format, type, source, pixel;

    if (bytes < 28)
        return 0;

    target = mw_be32(p);
    width = mw_be32(p + 12);
    format = mw_be32(p + 16);
    type = mw_be32(p + 20);
    source = mw_be32(p + 24);

    /* A texture's own palette (target GL_TEXTURE_2D, the name in word 1) has
     * a power-of-two width; the shared tables keep any width up to 256. */
    return (target == MW_GL_COLOR_TABLE || target == MW_GL_SHARED_TEXTURE_PALETTE ||
            (target == MW_GL_TEXTURE_2D && width != 0U && (width & (width - 1U)) == 0U)) &&
           width <= 256 &&
           mw_raw_layout(format, type, &pixel) &&
           (format == 0x1907 || format == 0x1908) && type == 0x1401 &&
           source == (uint64_t)width * pixel &&
           (28 + (( (uint64_t)source + 3) & ~(uint64_t)3) == bytes);
}

/* A 3D image or sub-image record: tightly packed source rows. */
static int mw_raw_3d(const uint8_t *p, size_t bytes, int sub)
{
    const size_t header = sub ? MW_TEXTURE_3D_SUB_HEADER : MW_TEXTURE_3D_IMAGE_HEADER;
    const uint8_t *dims = p + (sub ? 20 : 12);
    uint32_t width, height, depth, pixel, source;
    uint64_t need;

    if (bytes < header || mw_be32(p + 4) > 12 ||
        (!sub && !mw_internal_format(mw_be32(p + 8))))
        return 0;
    width = mw_be32(dims);
    height = mw_be32(dims + 4);
    depth = mw_be32(dims + 8);
    source = mw_be32(p + header - 4);
    if (!width || !height || !depth || width > MW_LIMIT_MAX_3D_SIZE ||
        height > MW_LIMIT_MAX_3D_SIZE || depth > MW_LIMIT_MAX_3D_SIZE ||
        !mw_raw_layout(mw_be32(dims + 12), mw_be32(dims + 16), &pixel))
        return 0;
    if (sub && (mw_be32(p + 8) > MW_LIMIT_MAX_3D_SIZE - width ||
                mw_be32(p + 12) > MW_LIMIT_MAX_3D_SIZE - height ||
                mw_be32(p + 16) > MW_LIMIT_MAX_3D_SIZE - depth))
        return 0;
    need = (uint64_t)width * height * depth * pixel;
    return ((!sub && source == 0U) || need == source) &&
           header + (((uint64_t)source + 3U) & ~(uint64_t)3U) == bytes;
}

static int mw_draw_image(const uint8_t *p, size_t bytes)
{
    uint32_t kind, width, height;
    uint64_t row;

    if (bytes < MW_DRAW_IMAGE_HEADER)
        return 0;
    kind = mw_be32(p);
    width = mw_be32(p + 24);
    height = mw_be32(p + 28);
    if (kind > MW_DRAW_IMAGE_DEPTH || !mw_finite(p + 4, 5) || !mw_finite(p + 32, 4) ||
        !width || !height || width > MW_MAX_DIMENSION || height > MW_MAX_DIMENSION)
        return 0;
    row = kind == MW_DRAW_IMAGE_BITMAP ? 4U * (((uint64_t)width + 31U) / 32U) : 4U * (uint64_t)width;
    return MW_DRAW_IMAGE_HEADER + row * height == bytes;
}

static int mw_stencil_op(uint32_t v)
{
    return v == MW_GL_KEEP || v == MW_GL_ZERO || v == MW_GL_REPLACE ||
           v == MW_GL_INCR || v == MW_GL_DECR || v == MW_GL_INVERT;
}

static int mw_array_scalar(uint32_t type, uint32_t *bytes)
{
    switch (type) {
    case 0x1400:
    case 0x1401:
    case MW_RAW_UBYTE_ARGB:
    case MW_RAW_UBYTE_BGRA:
        *bytes = 1;
        return 1;
    case 0x1402:
    case 0x1403:
        *bytes = 2;
        return 1;
    case 0x1404:
    case 0x1405:
    case 0x1406:
        *bytes = 4;
        return 1;
    case 0x140a:
        *bytes = 8;
        return 1;
    default:
        return 0;
    }
}

static int mw_raw_array(const uint8_t *p, size_t bytes)
{
    uint32_t mode, count, group, flags, streams, index_type, index_bytes;
    size_t offset;
    uint32_t seen, i, index_scalar;

    if (bytes < 32)
        return 0;

    mode = mw_be32(p);
    count = mw_be32(p + 4);
    group = mw_be32(p + 8);
    flags = mw_be32(p + 12);
    streams = mw_be32(p + 16);
    index_type = mw_be32(p + 20);
    index_bytes = mw_be32(p + 24);

    if (mode > 6 || !count || count > MW_MAX_VERTICES || (mode == 1 && (count % 2)) ||
        (mode == 4 && (count % 3)) || group > 2 || flags || !streams || streams > 5 ||
        mw_be32(p + 28))
        return 0;

    offset = 32;
    seen = 0;
    for (i = 0; i < streams; ++i) {
        uint32_t slot, components, type, element, data, scalar, allowed;

        if (bytes - offset < 20)
            return 0;

        slot = mw_be32(p + offset);
        components = mw_be32(p + offset + 4);
        type = mw_be32(p + offset + 8);
        element = mw_be32(p + offset + 12);
        data = mw_be32(p + offset + 16);
        scalar = 0;

        allowed = (slot == 0) ? 0x1c : (slot == 1) ? 0x18 :
                  (slot == 4 || slot == 5) ? 0x1e : (slot == 6) ? 0x08 : 0;

        if (!allowed || (seen & (1U << slot)) || components > 4 || !(allowed & (1U << components)) ||
            !mw_array_scalar(type, &scalar) || element != components * scalar ||
            (slot == 6 && !(type == 0x1400 || type == 0x1402 || type == 0x1404 ||
                             type == 0x1406 || type == 0x140a)))
            return 0;

        if ((type == MW_RAW_UBYTE_ARGB || type == MW_RAW_UBYTE_BGRA) &&
            (slot != 1 || components != 4))
            return 0;

        seen |= (1U << slot);
        offset += 20;

        if (data == 0) {
            if ((type == MW_RAW_UBYTE_ARGB || type == MW_RAW_UBYTE_BGRA) || bytes - offset < 16)
                return 0;
            offset += 16;
        } else {
            if (data != (uint64_t)count * element || data > bytes - offset)
                return 0;
            offset += ((size_t)data + 3) & ~(size_t)3;
            if (offset > bytes)
                return 0;
        }
    }

    index_scalar = 0;
    if (!(seen & 1U) || (index_type == 0 && index_bytes) ||
        (index_type && (!(index_type == 0x1401 || index_type == 0x1403 || index_type == 0x1405) ||
                        !mw_array_scalar(index_type, &index_scalar) ||
                        index_bytes != (uint64_t)count * index_scalar)))
        return 0;

    if (offset + (((size_t)index_bytes + 3) & ~(size_t)3) != bytes)
        return 0;

    for (i = 0; i < count && index_type; ++i) {
        uint32_t index = index_type == 0x1401 ? p[offset + i] :
                         index_type == 0x1403 ? mw_be16(p + offset + i * 2U) :
                                                mw_be32(p + offset + i * 4U);

        if (index >= count)
            return 0;
    }
    return 1;
}

static int mw_rgba(const uint8_t *p, size_t bytes, size_t header, size_t dim_offset)
{
    uint32_t w, h;
    if (bytes < header)
        return 0;
    w = mw_be32(p + dim_offset);
    h = mw_be32(p + dim_offset + 4);
    return w && h && w <= MW_MAX_DIMENSION && h <= MW_MAX_DIMENSION &&
           header + (uint64_t)w * h * 4 == bytes;
}

static int mw_combine_mode(uint32_t v, int rgb)
{
    switch (v) {
    case 0x1e01: /* GL_REPLACE */
    case 0x2100: /* GL_MODULATE */
    case 0x0104: /* GL_ADD */
    case MW_GL_ADD_SIGNED:
    case MW_GL_INTERPOLATE:
    case MW_GL_SUBTRACT:
    case MW_GL_MODULATE_ADD_ATI:
    case MW_GL_MODULATE_SIGNED_ADD_ATI:
    case MW_GL_MODULATE_SUBTRACT_ATI:
        return 1;
    case MW_GL_DOT3_RGB:
    case MW_GL_DOT3_RGBA:
    case MW_GL_DOT3_RGB_EXT:
    case MW_GL_DOT3_RGBA_EXT:
        return rgb;
    default:
        return 0;
    }
}

static int mw_combine_source(uint32_t v)
{
    return v == 0x1702 || /* GL_TEXTURE */
           v == MW_GL_CONSTANT || v == MW_GL_PRIMARY_COLOR || v == MW_GL_PREVIOUS ||
           v == MW_GL_ZERO || v == MW_GL_ONE ||
           (v >= MW_GL_TEXTURE0 && v < MW_GL_TEXTURE0 + MW_MAX_TEXTURE_UNITS);
}

static int mw_combine_operand(uint32_t v, int rgb)
{
    return v == MW_GL_SRC_ALPHA || v == MW_GL_ONE_MINUS_SRC_ALPHA ||
           (rgb && (v == MW_GL_SRC_COLOR || v == MW_GL_ONE_MINUS_SRC_COLOR));
}

static int mw_combine_scale(const uint8_t *p)
{
    float f = mw_bef(p);

    return f == 1.0f || f == 2.0f || f == 4.0f;
}

static int mw_valid_combine(const uint8_t *v)
{
    uint32_t i;

    if (!mw_unit(mw_be32(v)) || !mw_combine_mode(mw_be32(v + 4), 1) ||
        !mw_combine_mode(mw_be32(v + 8), 0))
        return 0;
    for (i = 0; i < 3; ++i) {
        if (!mw_combine_source(mw_be32(v + 12 + i * 4)) ||
            !mw_combine_source(mw_be32(v + 24 + i * 4)) ||
            !mw_combine_operand(mw_be32(v + 36 + i * 4), 1) ||
            !mw_combine_operand(mw_be32(v + 48 + i * 4), 0))
            return 0;
    }
    return mw_combine_scale(v + 60) && mw_combine_scale(v + 64);
}

static int mw_valid_texgen_unit(const uint8_t *v)
{
    uint32_t i;

    if (!mw_unit(mw_be32(v)))
        return 0;
    for (i = 0; i < 4; ++i) {
        uint32_t mode = mw_be32(v + 20 + i * 4);

        if (mw_be32(v + 4 + i * 4) > 1)
            return 0;
        if (!(mode == MW_GL_EYE_LINEAR || mode == MW_GL_OBJECT_LINEAR ||
              (i < 2 && mode == MW_GL_SPHERE_MAP) ||
              (i < 3 && (mode == MW_GL_NORMAL_MAP || mode == MW_GL_REFLECTION_MAP))))
            return 0;
    }
    return mw_finite(v + 36, 32);
}

static int mw_valid_state(const uint8_t *p, size_t bytes)
{
    static const unsigned char counts[] = {
        0, 1, 1, 1, 2, 1, 4, 1, 1, 2, 1, 1, 1,
        1, 4, 4, 0, 2, 1, 1, 1, 1, 1, 1, 1, 1,
        3, 4, 4, 1, 1, 1, 1, 4, 1, 1,
        16, 16, 0, 16, 16, 20, 20, 0, /* key 38 and key 43 retired */
        1, 26, 6, 18, 3, 1, 5,
        17, 2, 17, 41, 1, 5, /* keys 51..56 */
        6, 1, 3, 3, 1, 1, 2, 33, 4, 1, /* keys 57..66 */
        2, 17, 17 /* keys 67..69 */
    };
    uint32_t key, n;
    const uint8_t *v;

    if (bytes < 8)
        return 0;

    key = mw_be32(p);
    n = mw_be32(p + 4);

    if (!key || key >= sizeof(counts) || n != counts[key] || bytes != 8 + n * 4)
        return 0;

    v = p + 8;
    switch (key) {
    case MW_DEPTH_TEST:
    case MW_DEPTH_MASK:
    case MW_BLEND:
    case MW_ALPHA_TEST:
    case MW_CULL:
    case MW_SCISSOR:
    case MW_OFFSET_FILL:
    case MW_OFFSET_LINE:
    case MW_OFFSET_POINT:
    case MW_FOG:
    case MW_DITHER:
    case MW_POINT_SMOOTH:
    case MW_PERSPECTIVE:
        return mw_be32(v) <= 1;
    case MW_DEPTH_FUNC:
        return mw_compare(mw_be32(v));
    case MW_DEPTH_RANGE:
        return mw_finite(v, 2) && mw_bef(v) >= 0.0f && mw_bef(v) <= 1.0f &&
               mw_bef(v + 4) >= 0.0f && mw_bef(v + 4) <= 1.0f;
    case MW_BLEND_FACTORS:
        return mw_factor(mw_be32(v)) && mw_factor(mw_be32(v + 4)) &&
               mw_factor(mw_be32(v + 8)) && mw_factor(mw_be32(v + 12)) &&
               mw_be32(v + 4) != 0x308 && mw_be32(v + 12) != 0x308;
    case MW_BLEND_EQUATION:
        return mw_be32(v) == 0x8006 || mw_be32(v) == 0x8007 || mw_be32(v) == 0x8008 ||
               mw_be32(v) == 0x800a || mw_be32(v) == 0x800b;
    case MW_ALPHA_FUNC:
        return mw_compare(mw_be32(v)) && mw_finite(v + 4, 1) &&
               mw_bef(v + 4) >= 0.0f && mw_bef(v + 4) <= 1.0f;
    case MW_CULL_FACE:
        return mw_be32(v) == 0x404 || mw_be32(v) == 0x405 || mw_be32(v) == 0x408;
    case MW_FRONT_FACE:
        return mw_be32(v) == 0x900 || mw_be32(v) == 0x901;
    case MW_SCISSOR_BOX:
    case MW_VIEWPORT:
        return mw_be32(v + 8) <= 0x7fffffff && mw_be32(v + 12) <= 0x7fffffff;
    case MW_COLOR_MASK:
        return mw_be32(v) <= 1 && mw_be32(v + 4) <= 1 &&
               mw_be32(v + 8) <= 1 && mw_be32(v + 12) <= 1;
    case MW_POLYGON_OFFSET:
        return mw_finite(v, 2);
    case MW_LINE_WIDTH:
    case MW_POINT_SIZE:
        return mw_finite(v, 1) && mw_bef(v) > 0.0f;
    case MW_SHADE_MODEL:
        return mw_be32(v) == 0x1d00 || mw_be32(v) == 0x1d01;
    case MW_FOG_MODE:
        return mw_be32(v) == 0x800 || mw_be32(v) == 0x801 || mw_be32(v) == 0x2601;
    case MW_FOG_PARAMS:
        return mw_finite(v, 3) && mw_bef(v) >= 0.0f;
    case MW_FOG_COLOR:
        return mw_finite(v, 4);
    case MW_TEXTURE_STAGE:
        return mw_unit(mw_be32(v)) && mw_be32(v + 8) <= 3 && mw_environment(mw_be32(v + 12));
    case MW_DRAW_BUFFER:
    case MW_READ_BUFFER:
        return mw_buffer(mw_be32(v));
    case MW_Z_OFFSET:
        return mw_finite(v, 1);
    case MW_MODELVIEW:
    case MW_PROJECTION:
    case MW_TEXTURE_MATRIX0:
    case MW_TEXTURE_MATRIX1:
        return mw_finite(v, 16);
    case MW_TEXGEN0:
    case MW_TEXGEN1:
        return mw_be32(v) <= 1 && mw_be32(v + 4) <= 1 &&
               (mw_be32(v + 8) == 0x2400 || mw_be32(v + 8) == 0x2401 || mw_be32(v + 8) == 0x2402) &&
               (mw_be32(v + 12) == 0x2400 || mw_be32(v + 12) == 0x2401 || mw_be32(v + 12) == 0x2402) &&
               mw_finite(v + 16, 16);
    case MW_LIGHTING:
        return mw_be32(v) <= 1;
    case MW_LIGHT: {
        float exponent, cutoff;
        if (!(mw_be32(v) < 8 && mw_be32(v + 4) <= 1 && mw_finite(v + 8, 24)))
            return 0;
        exponent = mw_bef(v + 21 * 4);
        cutoff = mw_bef(v + 22 * 4);
        return exponent >= 0.0f && exponent <= 128.0f &&
               ((cutoff >= 0.0f && cutoff <= 90.0f) || cutoff == 180.0f) &&
               mw_bef(v + 23 * 4) >= 0.0f && mw_bef(v + 24 * 4) >= 0.0f &&
               mw_bef(v + 25 * 4) >= 0.0f;
    }
    case MW_LIGHT_MODEL:
        return mw_finite(v, 4) && mw_be32(v + 16) <= 1 && mw_be32(v + 20) <= 1;
    case MW_MATERIAL:
        return mw_be32(v) <= 1 && mw_finite(v + 4, 17) &&
               mw_bef(v + 17 * 4) >= 0.0f && mw_bef(v + 17 * 4) <= 128.0f;
    case MW_COLOR_MATERIAL:
        return mw_be32(v) <= 1 &&
               (mw_be32(v + 4) == 0x404 || mw_be32(v + 4) == 0x405 || mw_be32(v + 4) == 0x408) &&
               (mw_be32(v + 8) == 0x1200 || mw_be32(v + 8) == 0x1201 || mw_be32(v + 8) == 0x1202 ||
                mw_be32(v + 8) == 0x1600 || mw_be32(v + 8) == 0x1602);
    case MW_NORMALIZE:
        return mw_be32(v) <= 1;
    case MW_TEXTURE_ENV_COLOR:
        return mw_unit(mw_be32(v)) && mw_finite(v + 4, 4);
    case MW_TEXTURE_COMBINE:
        return mw_valid_combine(v);
    case MW_TEXTURE_LOD_BIAS:
        return mw_unit(mw_be32(v)) &&
               mw_float_bits(v + 4, -MW_GL13_VALID_LOD_BIAS, MW_GL13_VALID_LOD_BIAS);
    case MW_TEXTURE_MATRIX_UNIT:
        return mw_unit(mw_be32(v)) && mw_finite(v + 4, 16);
    case MW_TEXGEN_UNIT:
        return mw_valid_texgen_unit(v);
    case MW_LIGHT_MODEL_COLOR_CONTROL:
        return mw_be32(v) == MW_GL_SINGLE_COLOR || mw_be32(v) == MW_GL_SEPARATE_SPECULAR_COLOR;
    case MW_TEXCOORD_CURRENT:
        return mw_unit(mw_be32(v)) && mw_finite(v + 4, 4);
    case MW_CLIP_PLANE:
        return mw_be32(v) < MW_LIMIT_CLIP_PLANES && mw_be32(v + 4) <= 1 && mw_finite(v + 8, 4);
    case MW_STENCIL_TEST:
    case MW_POLYGON_STIPPLE:
    case MW_SHARED_PALETTE:
        return mw_be32(v) <= 1;
    case MW_STENCIL_FUNC:
        return mw_compare(mw_be32(v));
    case MW_STENCIL_OP:
        return mw_stencil_op(mw_be32(v)) && mw_stencil_op(mw_be32(v + 4)) &&
               mw_stencil_op(mw_be32(v + 8));
    case MW_STENCIL_WRITEMASK:
    case MW_STENCIL_CLEAR:
        return 1;
    case MW_LOGIC_OP:
        return mw_be32(v) <= 1 && mw_be32(v + 4) >= MW_GL_LOGIC_CLEAR &&
               mw_be32(v + 4) <= MW_GL_LOGIC_SET;
    case MW_ACCUM_CLEAR:
        return mw_finite(v, 4);
    case MW_VERTEX_BLEND:
        return mw_be32(v) >= 1U && mw_be32(v) <= MW_VERTEX_UNITS && mw_be32(v + 4) <= 1U;
    case MW_BLEND_MODELVIEW:
        return mw_be32(v) >= 1U && mw_be32(v) < MW_VERTEX_UNITS && mw_finite(v + 4, 16);
    case MW_PALETTE_MATRIX:
        return mw_be32(v) < MW_PALETTE_MATRICES && mw_finite(v + 4, 16);
    default:
        return 0;
    }
}

static int mw_valid_packed_indexed(const uint8_t *p, size_t bytes, int cached)
{
    uint32_t mode, v_count, idx_count, constants, words, prefix, vertices, total, i;
    const uint8_t *indices;
    if (cached) {
        if (bytes < MW_DRAW_CACHE_HEADER + 16U || !mw_be32(p) ||
            mw_be32(p + 4U) >= MW_DRAW_CACHE_SLOTS || !mw_be32(p + 8U))
            return 0;
        p += MW_DRAW_CACHE_HEADER;
        bytes -= MW_DRAW_CACHE_HEADER;
    } else if (bytes < 16U) {
        return 0;
    }

    mode = mw_be32(p);
    v_count = mw_be32(p + 4U);
    idx_count = mw_be32(p + 8U);
    if (!v_count || v_count > MW_MAX_VERTICES || !idx_count || idx_count > MW_MAX_VERTICES ||
        mode > 6U || (mode == 1U && idx_count % 2U) || (mode == 4U && idx_count % 3U) ||
        (cached && (mw_be32(p + 12U) >> MW_PACK_TEX2) != 0U) ||
        !mw_packed_layout(mw_be32(p + 12U), &constants, &words))
        return 0;
    prefix = 16U + 4U * constants;
    vertices = 4U * v_count * words;
    total = prefix + vertices + ((idx_count * 2U + 3U) & ~3U);
    if (cached && total > MW_DRAW_CACHE_SLOT_BYTES)
        return 0;
    if (cached && bytes == prefix)
        return 1; /* geometry was validated when stored */
    if (bytes != total)
        return 0;
    indices = p + prefix + vertices;
    for (i = 0U; i < idx_count; ++i) {
        if (mw_be16(indices + i * 2U) >= v_count)
            return 0;
    }
    return 1;
}

static int mw_valid_resident_indexed(const uint8_t *p, size_t bytes, int both)
{
    uint32_t action, base, serial, format, vertices, count, prefix, stride, geometry, padded, i;
    const uint32_t header = both ? MW_DRAW_RESIDENT_BOTH_HEADER : MW_DRAW_RESIDENT_HEADER;
    uint32_t index_action = MW_DRAW_RESIDENT_STORE;

    if (bytes < header + 16U || !mw_be32(p) ||
        mw_be32(p + 4U) >= MW_DRAW_RESIDENT_SLOTS)
        return 0;
    serial = mw_be32(p + 8U);
    action = mw_be32(p + 12U);
    base = mw_be32(p + 16U);
    if (mw_be32(p + 20U) >= serial ||
        (action != MW_DRAW_RESIDENT_STORE && action != MW_DRAW_RESIDENT_REUSE) ||
        base > UINT16_MAX)
        return 0;
    if (both) {
        index_action = mw_be32(p + 32U);
        if (mw_be32(p + 24U) >= MW_DRAW_RESIDENT_INDEX_SLOTS ||
            mw_be32(p + 36U) >= mw_be32(p + 28U) ||
            (index_action != MW_DRAW_RESIDENT_STORE && index_action != MW_DRAW_RESIDENT_REUSE))
            return 0;
    }
    p += header;
    bytes -= header;
    vertices = mw_be32(p + 4U);
    count = mw_be32(p + 8U);
    format = mw_be32(p + 12U);
    if (mw_be32(p) != 4U || !vertices || vertices > MW_MAX_VERTICES ||
        vertices > 0x10000U - base || !count ||
        count > (both ? MW_DRAW_RESIDENT_INDEX_MAX : MW_MAX_VERTICES) ||
        count % 3U || !mw_resident_layout(format, &prefix, &stride))
        return 0;
    geometry = vertices * stride;
    padded = (count * 2U + 3U) & ~3U;
    if (prefix + geometry + padded > mw_resident_slot_bytes(format) ||
        bytes != prefix + (action == MW_DRAW_RESIDENT_STORE ? geometry : 0U) +
                          (index_action == MW_DRAW_RESIDENT_STORE ? padded : 0U))
        return 0;
    if (index_action == MW_DRAW_RESIDENT_REUSE)
        return 1; /* The original list was range-checked on STORE. */
    p += bytes - padded;
    for (i = 0U; i < count; ++i) {
        if (mw_be16(p + i * 2U) >= vertices)
            return 0;
    }
    return !(count & 1U) || !mw_be16(p + count * 2U);
}

static int mw_framebuffer_size(const uint8_t *p)
{
    uint32_t w = mw_be32(p), h = mw_be32(p + 4);
    return w > 0U && h > 0U && w <= MW_MAX_DIMENSION && h <= MW_MAX_DIMENSION;
}

static int mw_valid_draw_blended(const uint8_t *p, size_t bytes)
{
    uint32_t count, flags, words, i, u;

    if (bytes < 12U)
        return 0;
    count = mw_be32(p + 4);
    flags = mw_be32(p + 8);
    words = MW_OBJECT_WORDS + ((flags & MW_LOWERED_UNITS) ? MW_OBJECT_VERTEX_UNITS_WORDS : 0U);
    if (mw_be32(p) > 9U || !count || count > MW_MAX_VERTICES ||
        (flags & ~0xfdU) ||
        ((flags >> MW_LOWERED_FRONT_SHIFT) & 3U) > 2U ||
        ((flags >> MW_LOWERED_BACK_SHIFT) & 3U) > 2U ||
        bytes != 12U + 4U * count * (words + MW_VERTEX_UNITS + 1U) +
                 ((flags & MW_LOWERED_EDGE_MASK) ? 4U * ((count + 31U) / 32U) : 0U))
        return 0;
    p += 12U;
    for (i = 0U; i < count; ++i, p += 4U * (words + MW_VERTEX_UNITS + 1U)) {
        const uint8_t *indices = p + 4U * (words + MW_VERTEX_UNITS);
        if (!mw_finite(p, words + MW_VERTEX_UNITS))
            return 0;
        for (u = 0U; u < MW_VERTEX_UNITS; ++u)
            if (indices[u] >= MW_PALETTE_MATRICES)
                return 0;
    }
    return 1;
}

static int mw_valid_command(uint32_t opcode, const uint8_t *p, size_t bytes)
{
    switch (opcode) {
    case MW_CLEAR:
        return bytes == 24 && !(mw_be32(p) & ~15U) && mw_finite(p + 4, 5);

    case MW_ACCUM:
        return bytes == 8 && mw_be32(p) >= MW_GL_ACCUM && mw_be32(p) <= MW_GL_ACCUM_ADD &&
               mw_finite(p + 4, 1);

    case MW_TEXTURE_3D_IMAGE_RAW:
    case MW_TEXTURE_3D_SUB_RAW:
        return mw_raw_3d(p, bytes, opcode == MW_TEXTURE_3D_SUB_RAW);

    case MW_DRAW_IMAGE:
        return mw_draw_image(p, bytes);

    case MW_TEXTURE_BORDER_COLOR:
        return bytes == 20U && mw_float_bits(p + 4, 0.0f, 1.0f) &&
               mw_float_bits(p + 8, 0.0f, 1.0f) &&
               mw_float_bits(p + 12, 0.0f, 1.0f) &&
               mw_float_bits(p + 16, 0.0f, 1.0f);

    case MW_RENDERBUFFER: {
        uint32_t internal;
        if (bytes != 16U || !mw_be32(p))
            return 0;
        internal = mw_be32(p + 4);
        return internal == 0U ||
               ((internal == 0x81a5U || internal == 0x81a6U ||
                 internal == 0x8058U || internal == 0x8051U) &&
                mw_framebuffer_size(p + 8));
    }

    case MW_FRAMEBUFFER:
        if (bytes != 28U || mw_be32(p + 8) || mw_be32(p + 12))
            return 0;
        if (mw_be32(p) == 0U)
            return !mw_be32(p + 4) && !mw_be32(p + 16) && !mw_be32(p + 20) && !mw_be32(p + 24);
        return mw_be32(p) <= 2U && mw_be32(p + 4) && mw_framebuffer_size(p + 20);

    case MW_GENERATE_MIPMAP:
        return bytes == 8U &&
               (mw_be32(p + 4) == MW_GL_TEXTURE_2D || mw_be32(p + 4) == MW_GL_TEXTURE_CUBE_MAP);

    case MW_DRAW_BLENDED:
        return mw_valid_draw_blended(p, bytes);

    case MW_DRAW_CACHE_INDEXED:
    case MW_DRAW_PACKED_INDEXED:
        return mw_valid_packed_indexed(p, bytes, opcode == MW_DRAW_CACHE_INDEXED);

    case MW_DRAW_RESIDENT_INDEXED:
    case MW_DRAW_RESIDENT_BOTH:
        return mw_valid_resident_indexed(p, bytes, opcode == MW_DRAW_RESIDENT_BOTH);

    case MW_DRAW_OBJECT:
    case MW_DRAW_PACKED: {
        uint32_t mode, count;
        uint64_t expected;

        if (bytes < 8)
            return 0;
        mode = mw_be32(p);

        count = mw_be32(p + 4);

        if (opcode == MW_DRAW_PACKED) {
            uint32_t constants, words;
            if (bytes < 12 || !mw_packed_layout(mw_be32(p + 8), &constants, &words))
                return 0;
            expected = 12 + 4 * ((uint64_t)constants + (uint64_t)count * words);
        } else {
            expected = 8 + (uint64_t)count * MW_OBJECT_BYTES;
        }

        return mode <= 6 && count <= MW_MAX_VERTICES && count &&
               (mode != 1 || count % 2 == 0) && (mode != 4 || count % 3 == 0) &&
               bytes == expected;
    }

    case MW_DRAW_LOWERED: {
        uint32_t mode, count, flags;
        uint64_t mask_words;

        if (bytes < 16)
            return 0;
        mode = mw_be32(p);
        count = mw_be32(p + 4);
        flags = mw_be32(p + 12);
        mask_words = ((uint64_t)count + 31U) / 32U;

        return mode <= 9 && count && count <= MW_MAX_VERTICES &&
               mw_be32(p + 8) <= 2 && !(flags & ~0xfdU) &&
               ((flags >> MW_LOWERED_FRONT_SHIFT) & 3U) <= 2 &&
               ((flags >> MW_LOWERED_BACK_SHIFT) & 3U) <= 2 &&
               bytes == 16 + (uint64_t)count * (MW_OBJECT_BYTES +
                        ((flags & MW_LOWERED_UNITS) ? 4U * MW_OBJECT_VERTEX_UNITS_WORDS : 0U)) +
                        ((flags & MW_LOWERED_EDGE_MASK) ? 4 * mask_words : 0);
    }

    case MW_DRAW_ARRAY_RAW:
        return mw_raw_array(p, bytes);

    case MW_UPLOAD:
        return mw_rgba(p, bytes, 16, 8);

    case MW_STATE:
        return mw_valid_state(p, bytes);

    case MW_TEXTURE_IMAGE_RAW:
        return bytes >= 56 && mw_be32(p + 4) <= 12 &&
               mw_internal_format(mw_be32(p + 8)) && mw_raw(p, bytes, 0);

    case MW_TEXTURE_SUB_RAW:
        return bytes >= 60 && mw_be32(p + 4) <= 12 && mw_raw(p, bytes, 1);

    case MW_TEXTURE_CUBE_IMAGE_RAW:
        /* The words after the face are an MW_TEXTURE_IMAGE_RAW record whose
         * first word is the face. Faces are square and at most the cube limit. */
        return bytes >= 60 && mw_be32(p + 4) <= 5 && mw_be32(p + 8) <= 12 &&
               mw_internal_format(mw_be32(p + 12)) &&
               mw_be32(p + 16) == mw_be32(p + 20) &&
               mw_be32(p + 16) <= MW_GL13_MAX_CUBE_SIZE &&
               mw_raw(p + 4, bytes - 4, 0);

    case MW_TEXTURE_CUBE_SUB_RAW:
        return bytes >= 64 && mw_be32(p + 4) <= 5 && mw_be32(p + 8) <= 12 &&
               mw_be32(p + 20) <= MW_GL13_MAX_CUBE_SIZE &&
               mw_be32(p + 24) <= MW_GL13_MAX_CUBE_SIZE &&
               mw_raw(p + 4, bytes - 4, 1);

    case MW_COLOR_TABLE:
        return mw_color_table(p, bytes);

    case MW_TEXTURE_DELETE:
        return bytes == 4;

    case MW_TEXTURE_PARAM: {
        uint32_t pname, value;
        if (bytes != 12)
            return 0;
        pname = mw_be32(p + 4);
        value = mw_be32(p + 8);
        if (pname == 0x2800)
            return value == 0x2600 || value == 0x2601;
        if (pname == 0x2801)
            return value == 0x2600 || value == 0x2601 || value == 0x2700 ||
                   value == 0x2701 || value == 0x2702 || value == 0x2703;
        if (pname == 0x2802 || pname == 0x2803 || pname == MW_GL_TEXTURE_WRAP_R)
            return value == 0x2900 || value == 0x2901 || value == MW_GL_CLAMP_TO_BORDER ||
                   value == MW_GL_CLAMP_TO_EDGE || value == MW_GL_MIRRORED_REPEAT;
        if (pname == MW_GL_TEXTURE_BASE_LEVEL || pname == MW_GL_TEXTURE_MAX_LEVEL)
            return value <= MW_GL13_VALID_LEVEL;
        if (pname == MW_GL_TEXTURE_MIN_LOD || pname == MW_GL_TEXTURE_MAX_LOD)
            return mw_finite(p + 8, 1);
        if (pname == MW_GL_TEXTURE_MAX_ANISOTROPY)
            return mw_float_bits(p + 8, 1.0f, MW_GL13_VALID_ANISOTROPY);
        if (pname == 0x8191)
            return value <= 1;
        return pname == 0x8066 && mw_finite(p + 8, 1);
    }

    case MW_TEXTURE_COPY:
        return bytes == 40 && mw_be32(p + 4) <= 12 &&
               mw_internal_format(mw_be32(p + 8)) &&
               mw_be32(p + 28) <= MW_MAX_DIMENSION &&
               mw_be32(p + 32) <= MW_MAX_DIMENSION &&
               mw_be32(p + 36) <= 1;

    case MW_TEXTURE_CUBE_COPY:
        return bytes == 44 && mw_be32(p + 4) <= 5 && mw_be32(p + 8) <= 12 &&
               mw_internal_format(mw_be32(p + 12)) &&
               mw_be32(p + 32) <= MW_GL13_MAX_CUBE_SIZE &&
               mw_be32(p + 36) <= MW_GL13_MAX_CUBE_SIZE &&
               (mw_be32(p + 40) == 0 || mw_be32(p + 32) == mw_be32(p + 36)) &&
               mw_be32(p + 40) <= 1;

    case MW_SYNC:
        return bytes == 4 && mw_be32(p) <= 1;

    case MW_TARGET:
        return bytes == 24 &&
               mw_be32(p) > 0 && mw_be32(p) <= MW_MAX_DIMENSION &&
               mw_be32(p + 4) > 0 && mw_be32(p + 4) <= MW_MAX_DIMENSION &&
               mw_be32(p + 8) >= 1 && mw_be32(p + 8) <= 3 &&
               (mw_be32(p + 12) == 16 || mw_be32(p + 12) == 24 || mw_be32(p + 12) == 32) &&
               mw_be32(p + 16) > 0 && mw_be32(p + 16) <= MW_MAX_DIMENSION &&
               mw_be32(p + 20) > 0 && mw_be32(p + 20) <= MW_MAX_DIMENSION;

    case MW_PRESENT:
        return bytes == 0;

    case MW_PRESENT_SPAN:
        /* Nested MW_BLIT request (six header words plus clip rectangles)
         * followed by card offset and span length. */
        return bytes >= 32U &&
               (mw_be32(p) & ~(uint32_t)(MW_PRESENT_SPAN_SYNC |
                                         MW_PRESENT_SPAN_DEFER)) == MW_BLIT &&
               mw_be32(p + 4) >= 1U && mw_be32(p + 4) <= 13U &&
               mw_be32(p + 8) != 0U && mw_be32(p + 20) >= 1U &&
               mw_be32(p + 20) <= MW_BLIT_MAX_RECTS &&
               bytes == 32U + 16U * mw_be32(p + 20) &&
               mw_be32(p + bytes - 4U) != 0U;

    default:
        return 0;
    }
}

int mw_command_valid(uint32_t opcode, const uint8_t *payload, uint32_t bytes)
{
    return (bytes & 3U) == 0U && mw_valid_command(opcode, payload, bytes);
}

static uint32_t mw_validate_packet_impl(const uint8_t *packet, uint32_t bytes,
                                        uint32_t *failed_opcode, int *has_resident_draw)
{
    uint32_t count, i;
    size_t offset;

    if (failed_opcode)
        *failed_opcode = 0U;
    if (has_resident_draw)
        *has_resident_draw = 0;
    if (!packet || bytes < 16 || bytes > MW_MAX_PACKET_BYTES || (bytes & 3) != 0 ||
        mw_be32(packet) != MW_MAGIC || mw_be32(packet + 8) != bytes)
        return MW_STATUS_INVALID;
    if (mw_be32(packet + 4) != MW_VERSION)
        return MW_STATUS_INVALID;
    count = mw_be32(packet + 12);
    if (!count || count > MW_MAX_COMMANDS)
        return MW_STATUS_INVALID;

    offset = 16;
    for (i = 0; i < count; ++i) {
        uint32_t opcode, cmd_bytes;

        if (bytes - offset < 8)
            return MW_STATUS_INVALID;
        opcode = mw_be32(packet + offset);
        cmd_bytes = mw_be32(packet + offset + 4);
        offset += 8;
        if (cmd_bytes > bytes - offset || (cmd_bytes & 3) != 0 ||
            !mw_valid_command(opcode, packet + offset, cmd_bytes)) {
            if (failed_opcode)
                *failed_opcode = opcode;
            return MW_STATUS_INVALID;
        }
        if (has_resident_draw &&
            (opcode == MW_DRAW_RESIDENT_INDEXED || opcode == MW_DRAW_RESIDENT_BOTH))
            *has_resident_draw = 1;
        offset += cmd_bytes;
    }
    return (offset == bytes) ? MW_STATUS_OK : MW_STATUS_INVALID;
}

uint32_t mw_validate_packet(const uint8_t *packet, uint32_t bytes)
{
    return mw_validate_packet_impl(packet, bytes, NULL, NULL);
}

uint32_t mw_validate_packet_report(const uint8_t *packet, uint32_t bytes,
                                   uint32_t *failed_opcode)
{
    return mw_validate_packet_impl(packet, bytes, failed_opcode, NULL);
}

uint32_t mw_validate_wire_packet_report(const uint8_t *packet, uint32_t bytes,
                                        uint32_t *failed_opcode, int *has_resident_draw)
{
    return mw_validate_packet_impl(packet, bytes, failed_opcode, has_resident_draw);
}

static uint32_t mw_visit_packet_commands(const uint8_t *packet, uint32_t bytes,
                                         mw_command_visitor visitor, void *user,
                                         uint32_t *failed_opcode, int check_framing)
{
    uint32_t count = mw_be32(packet + 12), i;
    size_t offset = 16;

    if (failed_opcode)
        *failed_opcode = 0U;
    if (!visitor)
        return MW_STATUS_OK;

    for (i = 0; i < count; ++i) {
        mw_command cmd;

        if (check_framing && bytes - offset < 8U)
            return MW_STATUS_INVALID;
        cmd.opcode = mw_be32(packet + offset);
        cmd.bytes = mw_be32(packet + offset + 4);
        offset += 8U;
        if (check_framing &&
            ((cmd.bytes & 3U) != 0U || cmd.bytes > bytes - offset)) {
            if (failed_opcode)
                *failed_opcode = cmd.opcode;
            return MW_STATUS_INVALID;
        }
        cmd.payload = packet + offset;
        offset += cmd.bytes;

        if (!visitor(user, &cmd)) {
            if (failed_opcode)
                *failed_opcode = cmd.opcode;
            return MW_STATUS_FAILED;
        }
    }

    return (!check_framing || offset == bytes) ? MW_STATUS_OK : MW_STATUS_INVALID;
}

uint32_t mw_parse_packet_validated_report(const uint8_t *packet, uint32_t bytes,
                                          mw_command_visitor visitor, void *user,
                                          uint32_t *failed_opcode)
{
    (void)bytes;
    return mw_visit_packet_commands(packet, bytes, visitor, user, failed_opcode, 0);
}

uint32_t mw_parse_packet_trusted_report(const uint8_t *packet, uint32_t bytes,
                                        mw_command_visitor visitor, void *user,
                                        uint32_t *failed_opcode)
{
    uint32_t count;

    if (failed_opcode)
        *failed_opcode = 0U;
    if (!packet || bytes < 16U || bytes > MW_MAX_PACKET_BYTES ||
        (bytes & 3U) != 0U || mw_be32(packet) != MW_MAGIC ||
        mw_be32(packet + 4) != MW_VERSION || mw_be32(packet + 8) != bytes)
        return MW_STATUS_INVALID;
    count = mw_be32(packet + 12);
    if (!count || count > MW_MAX_COMMANDS)
        return MW_STATUS_INVALID;
    return mw_visit_packet_commands(packet, bytes, visitor, user, failed_opcode, 1);
}

uint32_t mw_parse_packet_report(const uint8_t *packet, uint32_t bytes,
                                mw_command_visitor visitor, void *user,
                                uint32_t *failed_opcode)
{
    uint32_t val_status;

    val_status = mw_validate_packet_report(packet, bytes, failed_opcode);
    if (val_status != MW_STATUS_OK)
        return val_status;
    return mw_parse_packet_validated_report(packet, bytes, visitor, user,
                                            failed_opcode);
}

uint32_t mw_parse_packet(const uint8_t *packet, uint32_t bytes,
                         mw_command_visitor visitor, void *user)
{
    return mw_parse_packet_report(packet, bytes, visitor, user, NULL);
}
