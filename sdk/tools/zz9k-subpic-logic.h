/*
 * zz9k-subpic logic: the units, palettes, patterns, fragments and scripted
 * scenarios the subpicture test tool sends to a media session. Header-only
 * and free of Amiga includes so the host suite can test it without a card.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ZZ9K_SUBPIC_LOGIC_H
#define ZZ9K_SUBPIC_LOGIC_H

#include "zz9k/media_subpicture.h"
#include "zz9k/abi.h"
#include <stdint.h>
#include <string.h>

/* The largest bitmap the tool generates (one byte per pixel) and the largest
 * unit it builds: an INDEX8 unit of that many pixels plus its palette. Every
 * buffer for them is static: a program started from a Shell gets a 4 KiB
 * stack unless the user raises it. */
#define ZZ9K_SUBPIC_PIXELS_MAX 65536U
#define ZZ9K_SUBPIC_UNIT_MAX \
  (ZZ9K_SUBPIC_PIXELS_MAX + (uint32_t)ZZ9K_MEDIA_SUBPICTURE_INDEX8_PALETTE_BYTES)
#define ZZ9K_SUBPIC_FRAGMENT_MAX ((uint32_t)ZZ9K_MEDIA_SUBPICTURE_FRAGMENT_MAX)

/* ---- stream time ------------------------------------------------------ */

/* A raw PTS plus ticks of the 90 kHz clock, modulo 2^33. */
static inline uint64_t zz9k_subpic_pts_add(uint64_t pts, uint32_t ticks)
{
  return (pts + ticks) & ZZ9K_MEDIA_SUBPICTURE_PTS_MASK;
}

/* The 33-bit PTS in the five bytes of a PES header. */
static inline uint64_t zz9k_subpic_pes_pts(const uint8_t *p)
{
  return ((uint64_t)((p[0] >> 1) & 7U) << 30) | ((uint64_t)p[1] << 22) |
         ((uint64_t)(p[2] >> 1) << 15) | ((uint64_t)p[3] << 7) |
         (uint64_t)(p[4] >> 1);
}

/* PTS of the first video PES packet in the data (MPEG-1 or MPEG-2 header
 * syntax). Returns 0 when the data holds no video packet with a PTS. */
static inline int zz9k_subpic_first_video_pts(const uint8_t *data,
                                              uint32_t length, uint64_t *pts)
{
  uint32_t i;

  if (!data || !pts) {
    return 0;
  }
  for (i = 0U; i + 9U <= length; i++) {
    uint32_t p;

    if (data[i] != 0U || data[i + 1U] != 0U || data[i + 2U] != 1U ||
        (data[i + 3U] & 0xf0U) != 0xe0U) {
      continue;
    }
    p = i + 6U;
    if ((data[p] & 0xc0U) == 0x80U) {
      /* MPEG-2: flags byte, header length byte, then the PTS */
      if ((data[p + 1U] & 0x80U) == 0U) {
        continue;
      }
      if (p + 8U > length) {
        return 0;
      }
      *pts = zz9k_subpic_pes_pts(data + p + 3U);
      return 1;
    }
    /* MPEG-1: stuffing, an optional STD field, then the PTS */
    while (p < length && data[p] == 0xffU) {
      p++;
    }
    if (p < length && (data[p] & 0xc0U) == 0x40U) {
      p += 2U;
    }
    if (p + 5U > length) {
      return 0;
    }
    if ((data[p] & 0xf0U) == 0x20U || (data[p] & 0xf0U) == 0x30U) {
      *pts = zz9k_subpic_pes_pts(data + p);
      return 1;
    }
  }
  return 0;
}

/* Ticks of the 90 kHz clock in one picture, from the frame rate code of the
 * first MPEG sequence header in the data; 3003 (29.97 pictures/s) when there
 * is none. */
static inline uint32_t zz9k_subpic_frame_ticks(const uint8_t *data,
                                               uint32_t length)
{
  static const uint16_t ticks[9] = {
    0U, 3754U, 3750U, 3600U, 3003U, 3000U, 1800U, 1502U, 1500U
  };
  uint32_t i;

  if (!data) {
    return 3003U;
  }
  for (i = 0U; i + 8U <= length; i++) {
    if (data[i] == 0U && data[i + 1U] == 0U && data[i + 2U] == 1U &&
        data[i + 3U] == 0xb3U) {
      uint32_t code = data[i + 7U] & 15U;

      return code >= 1U && code <= 8U ? ticks[code] : 3003U;
    }
  }
  return 3003U;
}

/* Delay units of 1024 ticks that cover `pictures` pictures of `frame_ticks`
 * ticks, rounded up and capped at the 16 bits a control sequence has. */
static inline uint32_t zz9k_subpic_delay_units(uint32_t pictures,
                                               uint32_t frame_ticks)
{
  uint64_t ticks = (uint64_t)pictures * frame_ticks;
  uint64_t units = (ticks + 1023U) / 1024U;

  return units > 0xffffU ? 0xffffU : (uint32_t)units;
}

/* ---- colours ---------------------------------------------------------- */

/* One CLUT entry: 0x00YYCrCb. */
static inline uint32_t zz9k_subpic_ycc_word(uint32_t y, uint32_t cr,
                                            uint32_t cb)
{
  return ((y & 255U) << 16) | ((cr & 255U) << 8) | (cb & 255U);
}

/* 0x00RRGGBB to a CLUT entry with the BT.601 limited-range constants the
 * card uses. */
static inline uint32_t zz9k_subpic_rgb_word(uint32_t rgb)
{
  int32_t r = (int32_t)((rgb >> 16) & 255U);
  int32_t g = (int32_t)((rgb >> 8) & 255U);
  int32_t b = (int32_t)(rgb & 255U);
  int32_t y = 16 + ((66 * r + 129 * g + 25 * b + 128) >> 8);
  int32_t cb = (-38 * r - 74 * g + 112 * b + 128 + 32768) >> 8;
  int32_t cr = (112 * r - 94 * g - 18 * b + 128 + 32768) >> 8;

  return zz9k_subpic_ycc_word((uint32_t)y, (uint32_t)cr, (uint32_t)cb);
}

/* The 16 words as the 64 big-endian bytes of a CLUT command's buffer. */
static inline void zz9k_subpic_clut_bytes(const uint32_t words[16],
                                          uint8_t out[64])
{
  uint32_t i;

  for (i = 0U; i < 16U; i++) {
    zz9k_put_be32(out + i * 4U, words[i]);
  }
}

/* The two palettes the scenarios use. The film palette colours subtitles;
 * the menu palette gives every entry another colour, so a menu shown with
 * the film's palette (or the other way round) is visible at a glance. */
enum ZZ9KSubpicClutId {
  ZZ9K_SUBPIC_CLUT_FILM = 0,
  ZZ9K_SUBPIC_CLUT_MENU = 1
};

static inline void zz9k_subpic_clut_build(uint32_t id, uint32_t words[16])
{
  static const uint32_t film[16] = {
    0x000000UL, 0xffffffUL, 0xffe000UL, 0xe02020UL,
    0x20e0e0UL, 0x20e020UL, 0x2020e0UL, 0xe020e0UL,
    0x202020UL, 0x404040UL, 0x606060UL, 0x808080UL,
    0xa0a0a0UL, 0xc0c0c0UL, 0xe0e0e0UL, 0xf0f0f0UL
  };
  static const uint32_t menu[16] = {
    0x000000UL, 0xffffffUL, 0xff8000UL, 0x80ff00UL,
    0x0080ffUL, 0xff0080UL, 0x00ff80UL, 0x8000ffUL,
    0x808000UL, 0xc00000UL, 0x00a000UL, 0x0000d0UL,
    0x008080UL, 0x800080UL, 0x404080UL, 0xc0c000UL
  };
  const uint32_t *rgb = id == ZZ9K_SUBPIC_CLUT_MENU ? menu : film;
  uint32_t i;

  for (i = 0U; i < 16U; i++) {
    words[i] = zz9k_subpic_rgb_word(rgb[i]);
  }
}

/* A highlight's colour and contrast word: the CLUT entry of each pixel value
 * 0..3 in the nibbles of the upper half (pixel 0 lowest), the contrast of
 * each in the lower half. */
static inline uint32_t zz9k_subpic_colcon(const uint8_t colors[4],
                                          const uint8_t contrast[4])
{
  uint32_t word = 0U;
  uint32_t i;

  for (i = 0U; i < 4U; i++) {
    word |= (uint32_t)(colors[i] & 15U) << (16U + 4U * i);
    word |= (uint32_t)(contrast[i] & 15U) << (4U * i);
  }
  return word;
}

/* ---- DVD subpicture units --------------------------------------------- */

/* Control sequence commands of a DVD SPU unit. */
#define ZZ9K_SPU_FSTA_DSP 0x00U
#define ZZ9K_SPU_STA_DSP 0x01U
#define ZZ9K_SPU_STP_DSP 0x02U
#define ZZ9K_SPU_SET_COLOR 0x03U
#define ZZ9K_SPU_SET_CONTR 0x04U
#define ZZ9K_SPU_SET_DAREA 0x05U
#define ZZ9K_SPU_SET_DSPXA 0x06U
#define ZZ9K_SPU_CMD_END 0xffU

/* Bytes of the first control sequence: date, next, STA_DSP, SET_COLOR,
 * SET_CONTR, SET_DAREA, SET_DSPXA and CMD_END. The stop sequence is date,
 * next, STP_DSP and CMD_END. */
#define ZZ9K_SPU_START_SEQUENCE_BYTES 24U
#define ZZ9K_SPU_STOP_SEQUENCE_BYTES 6U

typedef struct ZZ9KSubpicNibbles {
  uint8_t *out;
  uint32_t size;
  uint32_t pos;     /* in nibbles */
  int overflow;
} ZZ9KSubpicNibbles;

static inline void zz9k_subpic_put_nibble(ZZ9KSubpicNibbles *n, uint32_t value)
{
  uint32_t index = n->pos >> 1;

  if (index >= n->size) {
    n->overflow = 1;
    return;
  }
  if ((n->pos & 1U) == 0U) {
    n->out[index] = (uint8_t)(value << 4);
  } else {
    n->out[index] = (uint8_t)(n->out[index] | (value & 15U));
  }
  n->pos++;
}

/* One run code: the length shifted left twice with the pixel value in the
 * low bits, in 1 nibble for 1..3 pixels, 2 for 4..15, 3 for 16..63 and 4 for
 * 64..255. Length 0 is the 4-nibble code that runs to the end of the line. */
static inline void zz9k_subpic_put_run(ZZ9KSubpicNibbles *n, uint32_t length,
                                       uint32_t color)
{
  uint32_t code = (length << 2) | color;

  if (length == 0U || length >= 64U) {
    zz9k_subpic_put_nibble(n, (code >> 12) & 15U);
  }
  if (length == 0U || length >= 16U) {
    zz9k_subpic_put_nibble(n, (code >> 8) & 15U);
  }
  if (length == 0U || length >= 4U) {
    zz9k_subpic_put_nibble(n, (code >> 4) & 15U);
  }
  zz9k_subpic_put_nibble(n, code & 15U);
}

/* Run-length codes one field of a width x height bitmap (one byte per pixel,
 * values 0..3): the rows first_row, first_row + 2, and so on. Every row ends
 * with the run-to-end-of-line code and is padded to a whole byte. Returns the
 * bytes written, 0 when `out` is too small. */
static inline uint32_t zz9k_subpic_rle_field(const uint8_t *pixels,
                                             uint32_t width, uint32_t height,
                                             uint32_t first_row, uint8_t *out,
                                             uint32_t out_size)
{
  ZZ9KSubpicNibbles n;
  uint32_t y;

  n.out = out;
  n.size = out_size;
  n.pos = 0U;
  n.overflow = 0;
  for (y = first_row; y < height; y += 2U) {
    const uint8_t *row = pixels + (size_t)y * width;
    uint32_t x = 0U;

    while (x < width) {
      uint32_t color = row[x] & 3U;
      uint32_t run = 1U;

      while (x + run < width && (row[x + run] & 3U) == color) {
        run++;
      }
      if (x + run == width) {
        zz9k_subpic_put_run(&n, 0U, color);
      } else {
        uint32_t left = run;

        while (left != 0U) {
          uint32_t part = left > 255U ? 255U : left;

          zz9k_subpic_put_run(&n, part, color);
          left -= part;
        }
      }
      x += run;
    }
    if ((n.pos & 1U) != 0U) {
      n.pos++;
    }
  }
  return n.overflow ? 0U : n.pos >> 1;
}

enum ZZ9KSubpicPattern {
  ZZ9K_SUBPIC_PATTERN_TEXT = 1,   /* framed bar with blocks of pixel value 2 */
  ZZ9K_SUBPIC_PATTERN_ALT = 2,    /* the same with blocks of pixel value 3 */
  ZZ9K_SUBPIC_PATTERN_MARK = 3,   /* filled box of diagonal stripes */
  ZZ9K_SUBPIC_PATTERN_MENU = 4,   /* three framed buttons with empty insides */
  ZZ9K_SUBPIC_PATTERN_SOFT = 5    /* INDEX8: soft edge and half-alpha stripes */
};

/* A unit to build. DVD_SPU units use the area, colours, contrast, delays and
 * forced flag; INDEX8 units use the area and the pattern only. */
typedef struct ZZ9KSubpicUnitSpec {
  uint32_t format;      /* ZZ9K_MEDIA_SUBPICTURE_FORMAT_* */
  uint32_t pattern;     /* ZZ9KSubpicPattern */
  uint32_t x;           /* area on the raster */
  uint32_t y;
  uint32_t w;
  uint32_t h;
  uint8_t colors[4];    /* CLUT entry of each pixel value 0..3 */
  uint8_t contrast[4];  /* contrast 0..15 of each pixel value */
  uint32_t start_delay; /* delay of the first control sequence, 1024 ticks */
  uint32_t stop_delay;  /* delay of the STP_DSP sequence; 0 for none */
  int forced;           /* FSTA_DSP instead of STA_DSP */
} ZZ9KSubpicUnitSpec;

/* Buttons of the menu pattern: three of 100 x 60 pixels, 20 pixels apart,
 * starting 20 pixels in and 30 down. */
#define ZZ9K_SUBPIC_MENU_WIDTH 380U
#define ZZ9K_SUBPIC_MENU_HEIGHT 120U
#define ZZ9K_SUBPIC_MENU_BUTTONS 3U
#define ZZ9K_SUBPIC_BUTTON_WIDTH 100U
#define ZZ9K_SUBPIC_BUTTON_HEIGHT 60U
#define ZZ9K_SUBPIC_BUTTON_X0 20U
#define ZZ9K_SUBPIC_BUTTON_Y0 30U
#define ZZ9K_SUBPIC_BUTTON_PITCH (ZZ9K_SUBPIC_BUTTON_WIDTH + 20U)

/* Pixel value 0..3 at (x, y) of the menu pattern: a one-value frame around
 * each button, a bar of value 2 across its middle, the inside empty. */
static inline uint32_t zz9k_subpic_menu_pixel(uint32_t x, uint32_t y)
{
  uint32_t b;

  for (b = 0U; b < ZZ9K_SUBPIC_MENU_BUTTONS; b++) {
    uint32_t bx = ZZ9K_SUBPIC_BUTTON_X0 + b * ZZ9K_SUBPIC_BUTTON_PITCH;
    uint32_t by = ZZ9K_SUBPIC_BUTTON_Y0;

    if (x < bx || x >= bx + ZZ9K_SUBPIC_BUTTON_WIDTH || y < by ||
        y >= by + ZZ9K_SUBPIC_BUTTON_HEIGHT) {
      continue;
    }
    if (x < bx + 2U || x >= bx + ZZ9K_SUBPIC_BUTTON_WIDTH - 2U ||
        y < by + 2U || y >= by + ZZ9K_SUBPIC_BUTTON_HEIGHT - 2U) {
      return 1U;
    }
    if (y >= by + 28U && y < by + 32U && x >= bx + 10U &&
        x < bx + ZZ9K_SUBPIC_BUTTON_WIDTH - 10U) {
      return 2U;
    }
    return 0U;
  }
  return 0U;
}

/* Fills width x height pixel values 0..3 for a pattern. */
static inline void zz9k_subpic_pattern_2bit(uint32_t pattern, uint32_t width,
                                            uint32_t height, uint8_t *pixels)
{
  uint32_t x;
  uint32_t y;

  for (y = 0U; y < height; y++) {
    for (x = 0U; x < width; x++) {
      uint32_t v = 0U;

      if (pattern == ZZ9K_SUBPIC_PATTERN_MARK) {
        v = ((x + y) / 4U) % 2U != 0U ? 3U : 1U;
      } else if (pattern == ZZ9K_SUBPIC_PATTERN_MENU) {
        v = zz9k_subpic_menu_pixel(x, y);
      } else if (x < 2U || y < 2U || x + 2U >= width || y + 2U >= height) {
        v = 1U;
      } else if (y >= height / 3U && y < height - height / 3U && x >= 8U &&
                 x + 8U < width && ((x - 8U) % 16U) < 10U) {
        v = pattern == ZZ9K_SUBPIC_PATTERN_ALT ? 3U : 2U;
      }
      pixels[(size_t)y * width + x] = (uint8_t)v;
    }
  }
}

/* The INDEX8 pattern: palette index 0 is transparent, indices 1..241 rise in
 * alpha with the distance from the edge of the area (a soft edge), and
 * diagonal stripes inside have half alpha. */
static inline void zz9k_subpic_pattern_index8(uint32_t width, uint32_t height,
                                              uint8_t *bitmap)
{
  uint32_t x;
  uint32_t y;

  for (y = 0U; y < height; y++) {
    for (x = 0U; x < width; x++) {
      uint32_t d = x;

      if (y < d) {
        d = y;
      }
      if (width - 1U - x < d) {
        d = width - 1U - x;
      }
      if (height - 1U - y < d) {
        d = height - 1U - y;
      }
      if (d >= 15U) {
        bitmap[(size_t)y * width + x] =
            (uint8_t)(((x + y) / 16U) % 2U != 0U ? 129U : 241U);
      } else {
        bitmap[(size_t)y * width + x] = (uint8_t)(1U + d * 16U);
      }
    }
  }
}

/* The 256 big-endian 0xAARRGGBB words that follow the INDEX8 bitmap: alpha
 * equals the index, so index 0 is transparent and 255 opaque. */
static inline void zz9k_subpic_index8_palette(uint8_t *bytes)
{
  uint32_t i;

  for (i = 0U; i < 256U; i++) {
    bytes[i * 4U] = (uint8_t)i;
    bytes[i * 4U + 1U] = (uint8_t)(255U - i / 2U);
    bytes[i * 4U + 2U] = (uint8_t)(128U + i / 4U);
    bytes[i * 4U + 3U] = 48U;
  }
}

/* Builds a DVD SPU unit: the size word, the offset of the control sequences,
 * the top and bottom field data, a first control sequence (start display,
 * colours, contrast, display area, field offsets, end) with the delay
 * spec->start_delay, and when spec->stop_delay is set a second one that
 * stops the display after that delay. `pixels` holds the w x h bitmap of
 * values 0..3. Returns the unit's bytes, 0 when it does not fit `out`, the
 * 16-bit size word or the 12-bit display area. */
static inline uint32_t zz9k_subpic_spu_build(const ZZ9KSubpicUnitSpec *spec,
                                             const uint8_t *pixels,
                                             uint8_t *out, uint32_t out_size)
{
  uint32_t top;
  uint32_t bottom;
  uint32_t seq;
  uint32_t total;
  uint32_t x2;
  uint32_t y2;
  uint8_t *p;

  if (!spec || spec->w == 0U || spec->h < 2U || (spec->h & 1U) != 0U ||
      spec->x + spec->w > 4096U || spec->y + spec->h > 4096U ||
      spec->start_delay > 0xffffU || spec->stop_delay > 0xffffU ||
      out_size < 4U) {
    return 0U;
  }
  top = zz9k_subpic_rle_field(pixels, spec->w, spec->h, 0U, out + 4U,
                              out_size - 4U);
  if (top == 0U) {
    return 0U;
  }
  bottom = zz9k_subpic_rle_field(pixels, spec->w, spec->h, 1U,
                                 out + 4U + top, out_size - 4U - top);
  if (bottom == 0U) {
    return 0U;
  }
  seq = 4U + top + bottom;
  total = seq + ZZ9K_SPU_START_SEQUENCE_BYTES +
          (spec->stop_delay != 0U ? ZZ9K_SPU_STOP_SEQUENCE_BYTES : 0U);
  if (total > 0xffffU || total > out_size) {
    return 0U;
  }
  x2 = spec->x + spec->w - 1U;
  y2 = spec->y + spec->h - 1U;

  zz9k_put_be16(out, (uint16_t)total);
  zz9k_put_be16(out + 2U, (uint16_t)seq);
  p = out + seq;
  zz9k_put_be16(p, (uint16_t)spec->start_delay);
  zz9k_put_be16(p + 2U, (uint16_t)(spec->stop_delay != 0U
                                       ? seq + ZZ9K_SPU_START_SEQUENCE_BYTES
                                       : seq));
  p += 4U;
  *p++ = (uint8_t)(spec->forced ? ZZ9K_SPU_FSTA_DSP : ZZ9K_SPU_STA_DSP);
  *p++ = ZZ9K_SPU_SET_COLOR;
  *p++ = (uint8_t)(((spec->colors[3] & 15U) << 4) | (spec->colors[2] & 15U));
  *p++ = (uint8_t)(((spec->colors[1] & 15U) << 4) | (spec->colors[0] & 15U));
  *p++ = ZZ9K_SPU_SET_CONTR;
  *p++ = (uint8_t)(((spec->contrast[3] & 15U) << 4) |
                   (spec->contrast[2] & 15U));
  *p++ = (uint8_t)(((spec->contrast[1] & 15U) << 4) |
                   (spec->contrast[0] & 15U));
  *p++ = ZZ9K_SPU_SET_DAREA;
  *p++ = (uint8_t)(spec->x >> 4);
  *p++ = (uint8_t)(((spec->x & 15U) << 4) | (x2 >> 8));
  *p++ = (uint8_t)x2;
  *p++ = (uint8_t)(spec->y >> 4);
  *p++ = (uint8_t)(((spec->y & 15U) << 4) | (y2 >> 8));
  *p++ = (uint8_t)y2;
  *p++ = ZZ9K_SPU_SET_DSPXA;
  zz9k_put_be16(p, 4U);
  zz9k_put_be16(p + 2U, (uint16_t)(4U + top));
  p += 4U;
  *p++ = ZZ9K_SPU_CMD_END;
  if (spec->stop_delay != 0U) {
    zz9k_put_be16(p, (uint16_t)spec->stop_delay);
    zz9k_put_be16(p + 2U, (uint16_t)(seq + ZZ9K_SPU_START_SEQUENCE_BYTES));
    p += 4U;
    *p++ = ZZ9K_SPU_STP_DSP;
    *p++ = ZZ9K_SPU_CMD_END;
  }
  return total;
}

/* Builds the unit a spec describes into `unit`: an SPU unit through the
 * scratch `pixels` (ZZ9K_SUBPIC_PIXELS_MAX bytes), or an INDEX8 unit, the
 * bitmap rows followed by the palette. Returns the unit's bytes, 0 on a size
 * that does not fit. */
static inline uint32_t zz9k_subpic_unit_build(const ZZ9KSubpicUnitSpec *spec,
                                              uint8_t *unit,
                                              uint32_t unit_size,
                                              uint8_t *pixels)
{
  uint32_t count;

  if (!spec || spec->w == 0U || spec->h == 0U ||
      spec->w > ZZ9K_SUBPIC_PIXELS_MAX ||
      spec->h > ZZ9K_SUBPIC_PIXELS_MAX / spec->w) {
    return 0U;
  }
  count = spec->w * spec->h;
  if (spec->format == ZZ9K_MEDIA_SUBPICTURE_FORMAT_INDEX8) {
    uint32_t total = zz9k_media_subpicture_index8_bytes(spec->w, spec->h);

    if (total > unit_size) {
      return 0U;
    }
    zz9k_subpic_pattern_index8(spec->w, spec->h, unit);
    zz9k_subpic_index8_palette(unit + count);
    return total;
  }
  if (spec->format != ZZ9K_MEDIA_SUBPICTURE_FORMAT_DVD_SPU) {
    return 0U;
  }
  zz9k_subpic_pattern_2bit(spec->pattern, spec->w, spec->h, pixels);
  return zz9k_subpic_spu_build(spec, pixels, unit, unit_size);
}

/* ---- fragments -------------------------------------------------------- */

/* The host window capped at the 64 KiB a UNIT command carries. */
static inline uint32_t zz9k_subpic_window(uint32_t window)
{
  return window > ZZ9K_SUBPIC_FRAGMENT_MAX ? ZZ9K_SUBPIC_FRAGMENT_MAX : window;
}

/* Fragments of a unit of `total` bytes when the host window holds `window`
 * bytes: none when either is 0, otherwise ceil(total / window). */
static inline uint32_t zz9k_subpic_fragment_count(uint32_t total,
                                                  uint32_t window)
{
  window = zz9k_subpic_window(window);
  if (total == 0U || window == 0U) {
    return 0U;
  }
  return (total + window - 1U) / window;
}

/* Offset and length of fragment `index`. Returns 0 past the last one. */
static inline int zz9k_subpic_fragment(uint32_t total, uint32_t window,
                                       uint32_t index, uint32_t *offset,
                                       uint32_t *length)
{
  window = zz9k_subpic_window(window);
  if (index >= zz9k_subpic_fragment_count(total, window)) {
    return 0;
  }
  *offset = index * window;
  *length = total - *offset < window ? total - *offset : window;
  return 1;
}

/* The next smaller size to try for the staging buffer when `window` did not
 * fit: half of it, but never under `minimum`. 0 once `minimum` itself failed. */
static inline uint32_t zz9k_subpic_smaller_window(uint32_t window,
                                                  uint32_t minimum)
{
  if (window <= minimum) {
    return 0U;
  }
  return window / 2U > minimum ? window / 2U : minimum;
}

/* ---- scenario units ---------------------------------------------------- */

enum ZZ9KSubpicUnitId {
  ZZ9K_SUBPIC_UNIT_SUB_A = 1,     /* subtitle bar, white frame, yellow text */
  ZZ9K_SUBPIC_UNIT_SUB_B = 2,     /* the same bar in another language's colours */
  ZZ9K_SUBPIC_UNIT_FORCED = 3,    /* small mark that starts with FSTA_DSP */
  ZZ9K_SUBPIC_UNIT_MENU = 4,      /* three buttons */
  ZZ9K_SUBPIC_UNIT_BIG = 5        /* INDEX8, about 40 KiB */
};

#define ZZ9K_SUBPIC_BIG_SIZE 200U
#define ZZ9K_SUBPIC_RASTER_MIN_WIDTH 400U
#define ZZ9K_SUBPIC_RASTER_MIN_HEIGHT 300U

static inline const char *zz9k_subpic_unit_name(uint32_t id)
{
  switch (id) {
  case ZZ9K_SUBPIC_UNIT_SUB_A:
    return "subtitle A";
  case ZZ9K_SUBPIC_UNIT_SUB_B:
    return "subtitle B";
  case ZZ9K_SUBPIC_UNIT_FORCED:
    return "forced mark";
  case ZZ9K_SUBPIC_UNIT_MENU:
    return "menu";
  case ZZ9K_SUBPIC_UNIT_BIG:
    return "big INDEX8";
  default:
    return "?";
  }
}

/* The spec of a scenario unit on a raster of raster_w x raster_h (at least
 * ZZ9K_SUBPIC_RASTER_MIN_WIDTH x _HEIGHT). `pictures` is how long it stays on
 * screen, 0 for until replaced. Returns 0 for an unknown id or a raster that
 * is too small. */
static inline int zz9k_subpic_unit_spec(uint32_t id, uint32_t raster_w,
                                        uint32_t raster_h,
                                        uint32_t frame_ticks,
                                        uint32_t pictures,
                                        ZZ9KSubpicUnitSpec *spec)
{
  if (!spec || raster_w < ZZ9K_SUBPIC_RASTER_MIN_WIDTH ||
      raster_h < ZZ9K_SUBPIC_RASTER_MIN_HEIGHT) {
    return 0;
  }
  memset(spec, 0, sizeof(*spec));
  spec->format = ZZ9K_MEDIA_SUBPICTURE_FORMAT_DVD_SPU;
  spec->stop_delay = pictures != 0U
                         ? zz9k_subpic_delay_units(pictures, frame_ticks) : 0U;
  spec->contrast[1] = 15U;
  spec->contrast[2] = 15U;
  spec->contrast[3] = 15U;
  switch (id) {
  case ZZ9K_SUBPIC_UNIT_SUB_A:
  case ZZ9K_SUBPIC_UNIT_SUB_B:
    spec->pattern = id == ZZ9K_SUBPIC_UNIT_SUB_A ? ZZ9K_SUBPIC_PATTERN_TEXT
                                                  : ZZ9K_SUBPIC_PATTERN_ALT;
    spec->w = 320U;
    spec->h = 48U;
    spec->x = (raster_w - spec->w) / 2U;
    spec->y = raster_h - spec->h - 32U;
    spec->colors[1] = id == ZZ9K_SUBPIC_UNIT_SUB_A ? 1U : 4U;
    spec->colors[2] = 2U;
    spec->colors[3] = 5U;
    return 1;
  case ZZ9K_SUBPIC_UNIT_FORCED:
    spec->pattern = ZZ9K_SUBPIC_PATTERN_MARK;
    spec->w = 64U;
    spec->h = 32U;
    spec->x = raster_w - spec->w - 32U;
    spec->y = 32U;
    spec->colors[1] = 1U;
    spec->colors[3] = 3U;
    spec->forced = 1;
    return 1;
  case ZZ9K_SUBPIC_UNIT_MENU:
    spec->pattern = ZZ9K_SUBPIC_PATTERN_MENU;
    spec->w = ZZ9K_SUBPIC_MENU_WIDTH;
    spec->h = ZZ9K_SUBPIC_MENU_HEIGHT;
    spec->x = (raster_w - spec->w) / 2U;
    spec->y = (raster_h - spec->h) / 2U;
    spec->colors[1] = 1U;
    spec->colors[2] = 2U;
    spec->colors[3] = 3U;
    return 1;
  case ZZ9K_SUBPIC_UNIT_BIG:
    spec->format = ZZ9K_MEDIA_SUBPICTURE_FORMAT_INDEX8;
    spec->pattern = ZZ9K_SUBPIC_PATTERN_SOFT;
    spec->w = ZZ9K_SUBPIC_BIG_SIZE;
    spec->h = ZZ9K_SUBPIC_BIG_SIZE;
    spec->x = (raster_w - spec->w) / 2U;
    spec->y = (raster_h - spec->h) / 2U;
    spec->stop_delay = 0U;
    return 1;
  default:
    return 0;
  }
}

/* Rectangle of menu button `button` (0..2) on the raster, edges inclusive,
 * for a menu unit built by zz9k_subpic_unit_spec. */
static inline void zz9k_subpic_button_rect(uint32_t raster_w,
                                           uint32_t raster_h, uint32_t button,
                                           uint32_t *x_start, uint32_t *x_end,
                                           uint32_t *y_start, uint32_t *y_end)
{
  uint32_t menu_x = (raster_w - ZZ9K_SUBPIC_MENU_WIDTH) / 2U;
  uint32_t menu_y = (raster_h - ZZ9K_SUBPIC_MENU_HEIGHT) / 2U;

  *x_start = menu_x + ZZ9K_SUBPIC_BUTTON_X0 +
             button * ZZ9K_SUBPIC_BUTTON_PITCH;
  *x_end = *x_start + ZZ9K_SUBPIC_BUTTON_WIDTH - 1U;
  *y_start = menu_y + ZZ9K_SUBPIC_BUTTON_Y0;
  *y_end = *y_start + ZZ9K_SUBPIC_BUTTON_HEIGHT - 1U;
}

/* The colour and contrast word of button `button`: its background pixels get
 * their own CLUT entry (9..11 of the menu palette) at half contrast, so they
 * show inside the rectangle only; the other pixel values keep the unit's
 * entries at full contrast. */
static inline uint32_t zz9k_subpic_button_colcon(uint32_t button)
{
  uint8_t colors[4];
  uint8_t contrast[4];

  colors[0] = (uint8_t)(9U + button % 3U);
  colors[1] = 1U;
  colors[2] = 2U;
  colors[3] = 3U;
  contrast[0] = 8U;
  contrast[1] = 15U;
  contrast[2] = 15U;
  contrast[3] = 15U;
  return zz9k_subpic_colcon(colors, contrast);
}

/* ---- scenarios -------------------------------------------------------- */

enum ZZ9KSubpicAction {
  ZZ9K_SUBPIC_ACT_CONFIG = 1,     /* what: CONFIG flags */
  ZZ9K_SUBPIC_ACT_CLUT = 2,       /* what: ZZ9KSubpicClutId */
  ZZ9K_SUBPIC_ACT_UNIT = 3,       /* what: ZZ9KSubpicUnitId */
  ZZ9K_SUBPIC_ACT_HIGHLIGHT = 4,  /* what: button 0..2 */
  ZZ9K_SUBPIC_ACT_CLEAR = 5,
  ZZ9K_SUBPIC_ACT_REFRESH = 6
};

enum ZZ9KSubpicEventFlags {
  ZZ9K_SUBPIC_EV_REPLACE = 1,     /* UNIT: replace the queue */
  ZZ9K_SUBPIC_EV_OFF = 2,         /* HIGHLIGHT: remove it */
  ZZ9K_SUBPIC_EV_ABORT = 4        /* UNIT: send a fragment out of order first */
};

/* A start of ZZ9K_SUBPIC_START_NEXT is the all-ones PTS; any other start is
 * a number of pictures after the first picture of the stream. */
#define ZZ9K_SUBPIC_START_NEXT (-1)

/* One step of a scenario, sent once `after` pictures have been presented. */
typedef struct ZZ9KSubpicEvent {
  uint16_t after;
  uint8_t action;
  uint8_t what;
  uint8_t flags;
  int16_t start;
  uint16_t length;      /* UNIT: pictures on screen, 0 for until replaced */
} ZZ9KSubpicEvent;

typedef struct ZZ9KSubpicScenario {
  const char *name;
  const char *text;
  uint32_t pictures;    /* pictures presented unless the command line says */
  int loop_input;       /* start the input over at its end */
  const ZZ9KSubpicEvent *events;
  uint32_t event_count;
  /* sent on a decoded picture whose DECODE reply has SUBPICTURE_PTS_JUMP,
   * before that picture is presented */
  const ZZ9KSubpicEvent *jump_events;
  uint32_t jump_event_count;
} ZZ9KSubpicScenario;

enum ZZ9KSubpicScenarioId {
  ZZ9K_SUBPIC_SCN_TIMED = 0,
  ZZ9K_SUBPIC_SCN_FORCED,
  ZZ9K_SUBPIC_SCN_LANGUAGE,
  ZZ9K_SUBPIC_SCN_MENU,
  ZZ9K_SUBPIC_SCN_JUMP,
  ZZ9K_SUBPIC_SCN_LOOP,
  ZZ9K_SUBPIC_SCN_FRAGMENTS,
  ZZ9K_SUBPIC_SCN_ABORT,
  ZZ9K_SUBPIC_SCN_COUNT
};

#define ZZ9K_SUBPIC_ARRAY(a) (uint32_t)(sizeof(a) / sizeof((a)[0]))

static inline const ZZ9KSubpicScenario *zz9k_subpic_scenario(uint32_t id)
{
  /* after, action, what, flags, start, length */
  static const ZZ9KSubpicEvent timed[] = {
    { 0, ZZ9K_SUBPIC_ACT_CONFIG, 0, 0, 0, 0 },
    { 0, ZZ9K_SUBPIC_ACT_CLUT, ZZ9K_SUBPIC_CLUT_FILM, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_SUB_A, 0, 8, 20 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_SUB_B, 0, 36, 16 }
  };
  static const ZZ9KSubpicEvent forced[] = {
    { 0, ZZ9K_SUBPIC_ACT_CONFIG, ZZ9K_MEDIA_SUBPICTURE_FORCED_ONLY, 0, 0, 0 },
    { 0, ZZ9K_SUBPIC_ACT_CLUT, ZZ9K_SUBPIC_CLUT_FILM, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_SUB_A, 0, 4, 12 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_FORCED, 0, 20, 12 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_SUB_B, 0, 40, 8 },
    { 34, ZZ9K_SUBPIC_ACT_CONFIG, 0, 0, 0, 0 }
  };
  static const ZZ9KSubpicEvent language[] = {
    { 0, ZZ9K_SUBPIC_ACT_CONFIG, 0, 0, 0, 0 },
    { 0, ZZ9K_SUBPIC_ACT_CLUT, ZZ9K_SUBPIC_CLUT_FILM, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_SUB_A, 0, 4, 0 },
    { 16, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_SUB_B,
      ZZ9K_SUBPIC_EV_REPLACE, ZZ9K_SUBPIC_START_NEXT, 0 }
  };
  static const ZZ9KSubpicEvent menu[] = {
    { 0, ZZ9K_SUBPIC_ACT_CONFIG, ZZ9K_MEDIA_SUBPICTURE_HOLD_LAST, 0, 0, 0 },
    { 0, ZZ9K_SUBPIC_ACT_CLUT, ZZ9K_SUBPIC_CLUT_MENU, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_MENU, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 1, ZZ9K_SUBPIC_ACT_HIGHLIGHT, 0, 0, ZZ9K_SUBPIC_START_NEXT, 0 },
    { 1, ZZ9K_SUBPIC_ACT_REFRESH, 0, 0, 0, 0 },
    { 1, ZZ9K_SUBPIC_ACT_HIGHLIGHT, 1, 0, ZZ9K_SUBPIC_START_NEXT, 0 },
    { 1, ZZ9K_SUBPIC_ACT_REFRESH, 0, 0, 0, 0 },
    { 1, ZZ9K_SUBPIC_ACT_HIGHLIGHT, 2, 0, ZZ9K_SUBPIC_START_NEXT, 0 },
    { 1, ZZ9K_SUBPIC_ACT_REFRESH, 0, 0, 0, 0 },
    { 1, ZZ9K_SUBPIC_ACT_HIGHLIGHT, 2, ZZ9K_SUBPIC_EV_OFF,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 1, ZZ9K_SUBPIC_ACT_REFRESH, 0, 0, 0, 0 }
  };
  static const ZZ9KSubpicEvent jump[] = {
    { 0, ZZ9K_SUBPIC_ACT_CONFIG, 0, 0, 0, 0 },
    { 0, ZZ9K_SUBPIC_ACT_CLUT, ZZ9K_SUBPIC_CLUT_FILM, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_SUB_A, 0, 2, 0 }
  };
  static const ZZ9KSubpicEvent jump_menu[] = {
    { 0, ZZ9K_SUBPIC_ACT_CLEAR, 0, 0, 0, 0 },
    { 0, ZZ9K_SUBPIC_ACT_CLUT, ZZ9K_SUBPIC_CLUT_MENU, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_MENU, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 0, ZZ9K_SUBPIC_ACT_HIGHLIGHT, 0, 0, ZZ9K_SUBPIC_START_NEXT, 0 }
  };
  static const ZZ9KSubpicEvent loop[] = {
    { 0, ZZ9K_SUBPIC_ACT_CONFIG, 0, 0, 0, 0 },
    { 0, ZZ9K_SUBPIC_ACT_CLUT, ZZ9K_SUBPIC_CLUT_FILM, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_MENU, 0, 0, 24 }
  };
  static const ZZ9KSubpicEvent fragments[] = {
    { 0, ZZ9K_SUBPIC_ACT_CONFIG, 0, 0, 0, 0 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_BIG, 0,
      ZZ9K_SUBPIC_START_NEXT, 0 }
  };
  static const ZZ9KSubpicEvent abort_events[] = {
    { 0, ZZ9K_SUBPIC_ACT_CONFIG, 0, 0, 0, 0 },
    { 0, ZZ9K_SUBPIC_ACT_UNIT, ZZ9K_SUBPIC_UNIT_BIG, ZZ9K_SUBPIC_EV_ABORT,
      ZZ9K_SUBPIC_START_NEXT, 0 }
  };
  static const ZZ9KSubpicScenario table[ZZ9K_SUBPIC_SCN_COUNT] = {
    { "timed",
      "two subtitles at timed starts, each stopped by its own STP_DSP delay",
      60U, 0, timed, ZZ9K_SUBPIC_ARRAY(timed), 0, 0U },
    { "forced",
      "FORCED_ONLY hides the plain subtitles, then is switched off",
      52U, 0, forced, ZZ9K_SUBPIC_ARRAY(forced), 0, 0U },
    { "language",
      "a subtitle is replaced by another language with the replace flag",
      40U, 0, language, ZZ9K_SUBPIC_ARRAY(language), 0, 0U },
    { "menu",
      "a menu still with HOLD_LAST: highlight each button, REFRESH, "
      "highlight off",
      1U, 0, menu, ZZ9K_SUBPIC_ARRAY(menu), 0, 0U },
    { "jump",
      "the input loops; on each timeline jump CLEAR and send a menu "
      "with all-ones starts",
      90U, 1, jump, ZZ9K_SUBPIC_ARRAY(jump), jump_menu,
      ZZ9K_SUBPIC_ARRAY(jump_menu) },
    { "loop",
      "the input loops under a menu unit that is shown again on each pass",
      120U, 1, loop, ZZ9K_SUBPIC_ARRAY(loop), 0, 0U },
    { "fragments",
      "a 40 KiB INDEX8 unit sent in fragments of the window size",
      4U, 0, fragments, ZZ9K_SUBPIC_ARRAY(fragments), 0, 0U },
    { "abort",
      "a fragment at the wrong offset drops the partial unit, then the "
      "unit is sent again from offset 0 in fragments",
      4U, 0, abort_events, ZZ9K_SUBPIC_ARRAY(abort_events), 0, 0U }
  };

  return id < ZZ9K_SUBPIC_SCN_COUNT ? &table[id] : 0;
}

/* Index of the scenario with this name, or ZZ9K_SUBPIC_SCN_COUNT. */
static inline uint32_t zz9k_subpic_scenario_find(const char *name)
{
  uint32_t i;

  for (i = 0U; name && i < ZZ9K_SUBPIC_SCN_COUNT; i++) {
    if (strcmp(zz9k_subpic_scenario(i)->name, name) == 0) {
      return i;
    }
  }
  return ZZ9K_SUBPIC_SCN_COUNT;
}

/* True when a step of the scenario names a time after the first picture, so
 * the tool must know the stream's first PTS. */
static inline int zz9k_subpic_scenario_timed(const ZZ9KSubpicScenario *s)
{
  uint32_t i;

  for (i = 0U; i < s->event_count; i++) {
    if (s->events[i].start != ZZ9K_SUBPIC_START_NEXT &&
        (s->events[i].action == ZZ9K_SUBPIC_ACT_UNIT ||
         s->events[i].action == ZZ9K_SUBPIC_ACT_CLUT ||
         s->events[i].action == ZZ9K_SUBPIC_ACT_HIGHLIGHT)) {
      return 1;
    }
  }
  return 0;
}

#endif /* ZZ9K_SUBPIC_LOGIC_H */
