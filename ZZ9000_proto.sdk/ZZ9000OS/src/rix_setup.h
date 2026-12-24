/*
 * RasterIX triangle setup for ZZ9000.
 * Derived from RasterIX by ToNi3141; SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef RIX_SETUP_H
#define RIX_SETUP_H

#include <stdint.h>

#define RIX_TRIANGLE_WORDS 39U

/* 32-bit word indices inside a triangle descriptor. */
enum {
    RIX_WORD_RESERVED = 0,
    RIX_WORD_BB_START = 1,
    RIX_WORD_BB_END = 2,
    RIX_WORD_W_INIT = 3,
    RIX_WORD_W_X = 6,
    RIX_WORD_W_Y = 9,
    RIX_WORD_COLOR = 12,
    RIX_WORD_COLOR_X = 16,
    RIX_WORD_COLOR_Y = 20,
    RIX_WORD_DEPTH = 24,
    RIX_WORD_DEPTH_X = 26,
    RIX_WORD_DEPTH_Y = 28,
    RIX_WORD_TEXTURE = 30,
    RIX_WORD_TEXTURE_X = 33,
    RIX_WORD_TEXTURE_Y = 36
};

/* x/y/z are screen-space post-viewport values; w is reciprocal clip-w.
 * rgba is 0xRRGGBBAA and s/t/q are post-clip texture coordinates. */
typedef struct RixVertex {
    float x, y, z, w;
    uint32_t rgba;
    float s, t, q;
} RixVertex;

typedef struct RixScissor {
    uint16_t start_x, start_y, end_x, end_y;
    uint8_t enabled;
} RixScissor;

typedef struct RixTriangle {
    uint32_t words[RIX_TRIANGLE_WORDS];
} RixTriangle;

int rix_setup_triangle(RixTriangle *triangle, const RixVertex *v0,
                       const RixVertex *v1, const RixVertex *v2,
                       const RixScissor *scissor);
/* Replaces just the texture planes in an already set-up descriptor. */
int rix_setup_texture(RixTriangle *triangle, const RixVertex *v0,
                      const RixVertex *v1, const RixVertex *v2);
/* Non-zero when a texture coordinate of the three vertices (`count` of them,
 * 1 to 3) is above `limit` in magnitude once the whole-tile adjustment of the
 * texture planes has been applied.  The planes hold s and t times w / |w|,
 * which is at most 1 in magnitude.  The TMU's S3.28 accumulators wrap at 8. */
int rix_setup_texture_exceeds(const RixVertex *v, unsigned count, float limit);
/* Replaces just the colour planes (the vertices' rgba) in an already set-up
 * descriptor. */
int rix_setup_color(RixTriangle *triangle, const RixVertex *v0,
                    const RixVertex *v1, const RixVertex *v2);

/* Attribute planes of a triangle whose three vertices carry identical
 * attributes: only plane values, as float bits.  Every gradient is a signed
 * zero fixed by the descriptor's edge increments, so these constants are all
 * the attribute state a descriptor needs. */
typedef struct RixConstAttrs {
    uint32_t color[4];
    uint32_t depth;
    uint32_t w;
    uint32_t texture[3];
} RixConstAttrs;

/* Derives the constants rix_setup_triangle would write for three copies of
 * `vertex`.  Returns 0 when that general computation would meet an infinity
 * or NaN (its zero differences become NaN); the caller then uses it. */
int rix_setup_constants(RixConstAttrs *attrs, const RixVertex *vertex);
/* Writes the descriptors rix_setup_triangle writes for the two triangles
 * (x0,y0) (x1,y0) (x1,y1) and (x0,y0) (x1,y1) (x0,y1), whose vertices all
 * carry the attributes of `attrs`, word for word.  Triangles it rejects are
 * skipped; returns the number written: the first accepted triangle goes to
 * `first`, the second accepted one to `second` (to `first` when the earlier
 * one was rejected). */
unsigned rix_setup_square_pair(RixTriangle *first, RixTriangle *second,
                               const RixConstAttrs *attrs,
                               float x0, float x1, float y0, float y1,
                               const RixScissor *scissor);
/* One descriptor for the sample square left..right-1 by bottom..top-1 (RasterIX
 * samples at integers, y up): a right triangle whose legs are twice the
 * square's, with its bounding box clipped to the square and the scissor so
 * that every sample of it is covered exactly once.  Returns 1 when written,
 * 0 when the clipped box is empty and -1 when the square is outside the
 * supported size, in which case nothing is written. */
int rix_setup_square(RixTriangle *out, const RixConstAttrs *attrs, int left,
                     int right, int bottom, int top, const RixScissor *scissor);

/* The descriptor `in`, set up for a whole target, moved into the band of
 * `rows` rows starting at row `offset` (both bottom-up like the descriptor):
 * its bounding box is clipped to the band and made band-relative, and when
 * the box started below the band, the edge functions and attribute planes
 * are advanced to the band's first row.  Returns 0, writing nothing, when
 * the box has no row in the band.  `in` must have a box inside the target,
 * as rix_setup_triangle writes with the target as scissor. */
int rix_band_triangle(RixTriangle *out, const RixTriangle *in, uint16_t offset,
                      uint16_t rows);

#endif
