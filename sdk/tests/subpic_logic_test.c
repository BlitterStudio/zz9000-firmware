/*
 * zz9k-subpic logic: control sequences of generated units, run-length codes,
 * fragments, colours and the scripted scenarios.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k-subpic-logic.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

#define CHECK(expr) do { \
  checks++; \
  if (!(expr)) { \
    failures++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
  } \
} while (0)

static uint8_t unit[ZZ9K_SUBPIC_UNIT_MAX];
static uint8_t pixels[ZZ9K_SUBPIC_PIXELS_MAX];

static uint32_t be16(const uint8_t *p)
{
  return ((uint32_t)p[0] << 8) | p[1];
}

/* A 16x4 pattern of pixel values, one character per pixel. */
static void load_rows(const char *const *rows, uint32_t count, uint32_t width,
                      uint8_t *out)
{
  uint32_t y;
  uint32_t x;

  for (y = 0U; y < count; y++) {
    for (x = 0U; x < width; x++) {
      out[y * width + x] = (uint8_t)(rows[y][x] - '0');
    }
  }
}

static ZZ9KSubpicUnitSpec make_spec(uint32_t stop_delay, int forced)
{
  ZZ9KSubpicUnitSpec spec;

  memset(&spec, 0, sizeof(spec));
  spec.format = ZZ9K_MEDIA_SUBPICTURE_FORMAT_DVD_SPU;
  spec.pattern = ZZ9K_SUBPIC_PATTERN_TEXT;
  spec.x = 100U;
  spec.y = 300U;
  spec.w = 64U;
  spec.h = 16U;
  spec.colors[0] = 0U;
  spec.colors[1] = 1U;
  spec.colors[2] = 2U;
  spec.colors[3] = 3U;
  spec.contrast[0] = 0U;
  spec.contrast[1] = 15U;
  spec.contrast[2] = 15U;
  spec.contrast[3] = 7U;
  spec.stop_delay = stop_delay;
  spec.forced = forced;
  return spec;
}

/* The control sequences carry the delays in units of 1024 ticks, the forced
 * flag as FSTA_DSP, and the area and colours that were asked for. */
static void test_control_sequences(void)
{
  ZZ9KSubpicUnitSpec spec = make_spec(176U, 0);
  uint32_t length;
  uint32_t seq;
  uint32_t next;
  const uint8_t *p;

  CHECK(zz9k_subpic_delay_units(60U, 3003U) == 176U);
  CHECK(176U * 1024U == 180224U);

  length = zz9k_subpic_unit_build(&spec, unit, sizeof(unit), pixels);
  CHECK(length != 0U);
  CHECK(be16(unit) == length);
  seq = be16(unit + 2);
  CHECK(seq >= 4U && seq + ZZ9K_SPU_START_SEQUENCE_BYTES +
                             ZZ9K_SPU_STOP_SEQUENCE_BYTES == length);

  /* first sequence: date 0, next at the stop sequence */
  p = unit + seq;
  CHECK(be16(p) == 0U);
  next = be16(p + 2);
  CHECK(next == seq + ZZ9K_SPU_START_SEQUENCE_BYTES);
  CHECK(p[4] == ZZ9K_SPU_STA_DSP);
  CHECK(p[5] == ZZ9K_SPU_SET_COLOR && p[6] == 0x32U && p[7] == 0x10U);
  CHECK(p[8] == ZZ9K_SPU_SET_CONTR && p[9] == 0x7fU && p[10] == 0xf0U);
  /* area x 100..163, y 300..315 in 12-bit fields */
  CHECK(p[11] == ZZ9K_SPU_SET_DAREA);
  CHECK((((uint32_t)p[12] << 4) | (p[13] >> 4)) == 100U);
  CHECK(((((uint32_t)p[13] & 15U) << 8) | p[14]) == 163U);
  CHECK((((uint32_t)p[15] << 4) | (p[16] >> 4)) == 300U);
  CHECK(((((uint32_t)p[16] & 15U) << 8) | p[17]) == 315U);
  CHECK(p[18] == ZZ9K_SPU_SET_DSPXA);
  CHECK(be16(p + 19) == 4U && be16(p + 21) > 4U && be16(p + 21) < seq);
  CHECK(p[23] == ZZ9K_SPU_CMD_END);

  /* second sequence: 176 delay units, refers to itself, stops the display */
  p = unit + next;
  CHECK(be16(p) == 176U);
  CHECK(be16(p + 2) == next);
  CHECK(p[4] == ZZ9K_SPU_STP_DSP && p[5] == ZZ9K_SPU_CMD_END);

  /* forced: the first command is FSTA_DSP */
  spec = make_spec(176U, 1);
  length = zz9k_subpic_unit_build(&spec, unit, sizeof(unit), pixels);
  CHECK(length != 0U);
  CHECK(unit[be16(unit + 2) + 4U] == ZZ9K_SPU_FSTA_DSP);

  /* no stop: one sequence that refers to itself */
  spec = make_spec(0U, 0);
  length = zz9k_subpic_unit_build(&spec, unit, sizeof(unit), pixels);
  seq = be16(unit + 2);
  CHECK(length == seq + ZZ9K_SPU_START_SEQUENCE_BYTES);
  CHECK(be16(unit + seq + 2) == seq);

  /* a start delay lands in the first sequence's date */
  spec = make_spec(10U, 0);
  spec.start_delay = 5U;
  length = zz9k_subpic_unit_build(&spec, unit, sizeof(unit), pixels);
  CHECK(length != 0U && be16(unit + be16(unit + 2)) == 5U);
}

/* A unit that does not fit its parts is refused instead of truncated. */
static void test_build_limits(void)
{
  ZZ9KSubpicUnitSpec spec = make_spec(0U, 0);

  CHECK(zz9k_subpic_unit_build(&spec, unit, 8U, pixels) == 0U);
  spec.h = 15U;
  CHECK(zz9k_subpic_unit_build(&spec, unit, sizeof(unit), pixels) == 0U);
  spec = make_spec(0U, 0);
  spec.x = 4090U;
  CHECK(zz9k_subpic_unit_build(&spec, unit, sizeof(unit), pixels) == 0U);
}

/* A 40 KiB unit in 16 KiB windows arrives as three fragments. */
static void test_fragments(void)
{
  uint32_t offset = 99U;
  uint32_t length = 99U;
  uint32_t sum = 0U;
  uint32_t i;
  static const uint32_t offsets[3] = { 0U, 16384U, 32768U };
  static const uint32_t lengths[3] = { 16384U, 16384U, 8192U };

  CHECK(zz9k_subpic_fragment_count(40960U, 16384U) == 3U);
  for (i = 0U; i < 3U; i++) {
    CHECK(zz9k_subpic_fragment(40960U, 16384U, i, &offset, &length));
    CHECK(offset == offsets[i] && length == lengths[i]);
    sum += length;
  }
  CHECK(sum == 40960U);
  CHECK(!zz9k_subpic_fragment(40960U, 16384U, 3U, &offset, &length));

  /* a unit that fits the window is one fragment */
  CHECK(zz9k_subpic_fragment_count(16384U, 16384U) == 1U);
  CHECK(zz9k_subpic_fragment(16384U, 16384U, 0U, &offset, &length) &&
        offset == 0U && length == 16384U);
  CHECK(zz9k_subpic_fragment_count(0U, 16384U) == 0U);
  CHECK(zz9k_subpic_fragment_count(100U, 0U) == 0U);

  /* a window larger than a UNIT command carries is cut to 64 KiB */
  CHECK(zz9k_subpic_fragment_count(100000U, 1000000U) == 2U);
  CHECK(zz9k_subpic_fragment(100000U, 1000000U, 0U, &offset, &length) &&
        length == 65536U);
  CHECK(zz9k_subpic_fragment(100000U, 1000000U, 1U, &offset, &length) &&
        offset == 65536U && length == 34464U);

  /* the scenario's INDEX8 unit is about 40 KiB and needs several */
  {
    ZZ9KSubpicUnitSpec spec;
    uint32_t total;

    CHECK(zz9k_subpic_unit_spec(ZZ9K_SUBPIC_UNIT_BIG, 720U, 480U, 3003U, 0U,
                                &spec));
    total = zz9k_subpic_unit_build(&spec, unit, sizeof(unit), pixels);
    CHECK(total == 200U * 200U + 1024U);
    CHECK(zz9k_subpic_fragment_count(total, 16384U) == 3U);
    /* the palette follows the bitmap: index 0 transparent, 255 opaque */
    CHECK(unit[200U * 200U] == 0U && unit[200U * 200U + 255U * 4U] == 255U);
  }
}

/* Run-length codes of a known bitmap, worked out by hand from the DVD
 * format: a run is its length shifted left twice with the pixel value in the
 * low bits, in 1, 2, 3 or 4 nibbles for 1..3, 4..15, 16..63 and 64..255
 * pixels; a run to the end of the line is length 0 in 4 nibbles; each line
 * pads to a byte; the top field holds rows 0 and 2, the bottom rows 1 and 3. */
static void test_rle(void)
{
  static const char *const rows[4] = {
    "0000000000000000",
    "1122222300000000",
    "3333333333333333",
    "0002222222222222"
  };
  /* row 0: 16 x 0 to the end of line: 0 0 0 0
   * row 2: 16 x 3 to the end of line: 0 0 0 3 */
  static const uint8_t top[4] = { 0x00U, 0x00U, 0x00U, 0x03U };
  /* row 1: 2 x 1 = 9, 5 x 2 = 1 6, 1 x 3 = 7, 8 x 0 to the end: 0 0 0 0
   * row 3: 3 x 0 = C, 13 x 2 to the end: 0 0 0 2, padded with 0 */
  static const uint8_t bottom[7] = {
    0x91U, 0x67U, 0x00U, 0x00U, 0xc0U, 0x00U, 0x20U
  };
  uint8_t out[16];

  load_rows(rows, 4U, 16U, pixels);
  CHECK(zz9k_subpic_rle_field(pixels, 16U, 4U, 0U, out, sizeof(out)) == 4U);
  CHECK(memcmp(out, top, sizeof(top)) == 0);
  CHECK(zz9k_subpic_rle_field(pixels, 16U, 4U, 1U, out, sizeof(out)) == 7U);
  CHECK(memcmp(out, bottom, sizeof(bottom)) == 0);

  /* an output that is one byte short is refused */
  CHECK(zz9k_subpic_rle_field(pixels, 16U, 4U, 1U, out, 6U) == 0U);

  /* the same bitmap as a whole unit: the fields sit one after the other
   * behind the 4-byte header, and SET_DSPXA names them */
  {
    ZZ9KSubpicUnitSpec spec = make_spec(0U, 0);
    uint32_t length;
    uint32_t seq;

    spec.w = 16U;
    spec.h = 4U;
    length = zz9k_subpic_spu_build(&spec, pixels, unit, sizeof(unit));
    CHECK(length == 4U + 4U + 7U + ZZ9K_SPU_START_SEQUENCE_BYTES);
    CHECK(memcmp(unit + 4, top, sizeof(top)) == 0);
    CHECK(memcmp(unit + 8, bottom, sizeof(bottom)) == 0);
    seq = be16(unit + 2);
    CHECK(seq == 15U);
    CHECK(be16(unit + seq + 19U) == 4U && be16(unit + seq + 21U) == 8U);
  }

  /* 20 pixels of 1 then 60 of 0 (a 12-bit code 0 5 1, then to the end of
   * the line), and 70 of 2 then 10 of 3 (a 16-bit code 0 1 1 A, then to the
   * end of the line) */
  {
    static const uint8_t wide_top[4] = { 0x05U, 0x10U, 0x00U, 0x00U };
    static const uint8_t wide_bottom[4] = { 0x01U, 0x1aU, 0x00U, 0x03U };
    uint32_t x;

    for (x = 0U; x < 80U; x++) {
      pixels[x] = (uint8_t)(x < 20U ? 1U : 0U);
      pixels[80U + x] = (uint8_t)(x < 70U ? 2U : 3U);
    }
    CHECK(zz9k_subpic_rle_field(pixels, 80U, 2U, 0U, out, sizeof(out)) == 4U);
    CHECK(memcmp(out, wide_top, sizeof(wide_top)) == 0);
    CHECK(zz9k_subpic_rle_field(pixels, 80U, 2U, 1U, out, sizeof(out)) == 4U);
    CHECK(memcmp(out, wide_bottom, sizeof(wide_bottom)) == 0);
  }

  /* a run of 300 that does not reach the end of the line is cut into 255 and
   * 45: the 16-bit code 0 3 F D for 255 x 1 (255 << 2 | 1 = 0x3FD), the
   * 12-bit code 0 B 5 for 45 x 1 (45 << 2 | 1 = 0xB5), then 5 x 0 to the end
   * of the line as 0 0 0 0, padded with 0 */
  {
    static const uint8_t cut[6] = { 0x03U, 0xfdU, 0x0bU, 0x50U, 0x00U, 0x00U };
    uint32_t x;

    for (x = 0U; x < 305U; x++) {
      pixels[x] = (uint8_t)(x < 300U ? 1U : 0U);
    }
    /* a single-row field is the top field of a 2-row bitmap */
    memset(pixels + 305U, 0, 305U);
    CHECK(zz9k_subpic_rle_field(pixels, 305U, 2U, 0U, out, sizeof(out)) ==
          6U);
    CHECK(memcmp(out, cut, sizeof(cut)) == 0);
  }
}

static void test_checksum(void)
{
  /* published FNV-1a 32-bit test vectors */
  CHECK(zz9k_subpic_fnv1a(ZZ9K_SUBPIC_FNV_SEED, (const uint8_t *)"", 0U) ==
        0x811c9dc5UL);
  CHECK(zz9k_subpic_fnv1a(ZZ9K_SUBPIC_FNV_SEED, (const uint8_t *)"a", 1U) ==
        0xe40c292cUL);
  CHECK(zz9k_subpic_fnv1a(ZZ9K_SUBPIC_FNV_SEED, (const uint8_t *)"foobar",
                          6U) == 0xbf9cf968UL);
}

static void test_colours(void)
{
  uint32_t words[16];
  uint8_t bytes[64];
  uint8_t colors[4] = { 9U, 1U, 2U, 3U };
  uint8_t contrast[4] = { 8U, 15U, 15U, 15U };

  /* limited-range BT.601: white is Y 235, black Y 16, both neutral chroma */
  CHECK(zz9k_subpic_rgb_word(0xffffffUL) == 0x00eb8080UL);
  CHECK(zz9k_subpic_rgb_word(0x000000UL) == 0x00108080UL);
  CHECK(zz9k_subpic_ycc_word(235U, 128U, 128U) == 0x00eb8080UL);

  zz9k_subpic_clut_build(ZZ9K_SUBPIC_CLUT_FILM, words);
  CHECK(words[0] == 0x00108080UL && words[1] == 0x00eb8080UL);
  zz9k_subpic_clut_bytes(words, bytes);
  CHECK(bytes[0] == 0x00U && bytes[1] == 0x10U && bytes[2] == 0x80U &&
        bytes[3] == 0x80U && bytes[4] == 0x00U && bytes[5] == 0xebU);
  /* the menu palette differs from the film palette */
  {
    uint32_t menu[16];

    zz9k_subpic_clut_build(ZZ9K_SUBPIC_CLUT_MENU, menu);
    CHECK(menu[2] != words[2] && menu[9] != words[9]);
  }

  /* colours in the upper half (pixel 0 lowest), contrast in the lower */
  CHECK(zz9k_subpic_colcon(colors, contrast) == 0x3219fff8UL);
}

static void be_pts(uint8_t *p, uint32_t marker, uint64_t pts)
{
  p[0] = (uint8_t)((marker << 4) | (((pts >> 30) & 7U) << 1) | 1U);
  p[1] = (uint8_t)(pts >> 22);
  p[2] = (uint8_t)((((pts >> 15) & 0x7fU) << 1) | 1U);
  p[3] = (uint8_t)(pts >> 7);
  p[4] = (uint8_t)(((pts & 0x7fU) << 1) | 1U);
}

static void test_stream_time(void)
{
  uint8_t data[64];
  uint64_t pts = 0U;
  static const uint64_t value = 0x123456789ULL & 0x1ffffffffULL;

  /* MPEG-2 PES: flags 0x80 0x80, header length 5, PTS */
  memset(data, 0, sizeof(data));
  data[2] = 1U;
  data[3] = 0xbaU;                  /* a pack header start comes first */
  data[20] = 0U; data[21] = 0U; data[22] = 1U; data[23] = 0xe0U;
  data[26] = 0x80U; data[27] = 0x80U; data[28] = 5U;
  be_pts(data + 29, 2U, value);
  CHECK(zz9k_subpic_first_video_pts(data, sizeof(data), &pts) &&
        pts == value);

  /* MPEG-1 PES: stuffing, then a PTS field marked 0010 */
  memset(data, 0, sizeof(data));
  data[0] = 0U; data[1] = 0U; data[2] = 1U; data[3] = 0xe0U;
  data[6] = 0xffU; data[7] = 0xffU;
  be_pts(data + 8, 2U, value);
  pts = 0U;
  CHECK(zz9k_subpic_first_video_pts(data, sizeof(data), &pts) &&
        pts == value);

  /* a video packet without a PTS, and no packet at all */
  memset(data, 0, sizeof(data));
  data[2] = 1U; data[3] = 0xe0U; data[6] = 0x80U; data[7] = 0x00U;
  CHECK(!zz9k_subpic_first_video_pts(data, sizeof(data), &pts));
  CHECK(!zz9k_subpic_first_video_pts(data, 4U, &pts));

  /* modulo 2^33 */
  CHECK(zz9k_subpic_pts_add(0x1ffffffffULL, 2U) == 1U);

  /* frame rate code 4 is 29.97 pictures/s, 3 is 25, none falls back */
  memset(data, 0, sizeof(data));
  data[2] = 1U; data[3] = 0xb3U; data[7] = 0x33U;
  CHECK(zz9k_subpic_frame_ticks(data, sizeof(data)) == 3600U);
  data[7] = 0x14U;
  CHECK(zz9k_subpic_frame_ticks(data, sizeof(data)) == 3003U);
  CHECK(zz9k_subpic_frame_ticks(data, 4U) == 3003U);
}

/* Every scenario unit builds, fits a 720x480 raster and parses back to its
 * own size; every step names a unit or palette that exists. */
static void test_scenarios(void)
{
  uint32_t id;
  uint32_t i;

  CHECK(zz9k_subpic_scenario_find("timed") == ZZ9K_SUBPIC_SCN_TIMED);
  CHECK(zz9k_subpic_scenario_find("abort") == ZZ9K_SUBPIC_SCN_ABORT);
  CHECK(zz9k_subpic_scenario_find("nothing") == ZZ9K_SUBPIC_SCN_COUNT);

  for (id = 0U; id < ZZ9K_SUBPIC_SCN_COUNT; id++) {
    const ZZ9KSubpicScenario *scn = zz9k_subpic_scenario(id);

    CHECK(scn && scn->name && scn->event_count != 0U && scn->pictures != 0U);
    for (i = 0U; scn && i < scn->event_count; i++) {
      const ZZ9KSubpicEvent *ev = &scn->events[i];

      if (ev->action == ZZ9K_SUBPIC_ACT_UNIT) {
        ZZ9KSubpicUnitSpec spec;

        CHECK(zz9k_subpic_unit_spec(ev->what, 720U, 480U, 3003U, ev->length,
                                    &spec));
        CHECK(zz9k_subpic_unit_build(&spec, unit, sizeof(unit), pixels) != 0U);
        CHECK(spec.x + spec.w <= 720U && spec.y + spec.h <= 480U);
      }
      if (i != 0U) {
        CHECK(ev->after >= scn->events[i - 1U].after);
      }
    }
  }
  /* only the scenarios that loop the input have a jump protocol */
  CHECK(zz9k_subpic_scenario(ZZ9K_SUBPIC_SCN_JUMP)->jump_event_count == 4U);
  CHECK(zz9k_subpic_scenario(ZZ9K_SUBPIC_SCN_JUMP)->jump_events[0].action ==
        ZZ9K_SUBPIC_ACT_CLEAR);
  CHECK(zz9k_subpic_scenario(ZZ9K_SUBPIC_SCN_TIMED)->jump_event_count == 0U);
  CHECK(zz9k_subpic_scenario_timed(zz9k_subpic_scenario(ZZ9K_SUBPIC_SCN_TIMED)));
  CHECK(!zz9k_subpic_scenario_timed(zz9k_subpic_scenario(ZZ9K_SUBPIC_SCN_MENU)));
  /* a raster below the minimum is refused */
  {
    ZZ9KSubpicUnitSpec spec;

    CHECK(!zz9k_subpic_unit_spec(ZZ9K_SUBPIC_UNIT_MENU, 352U, 288U, 3003U, 0U,
                                 &spec));
  }
  /* the buttons of the menu lie inside its unit */
  {
    ZZ9KSubpicUnitSpec spec;
    uint32_t b;

    CHECK(zz9k_subpic_unit_spec(ZZ9K_SUBPIC_UNIT_MENU, 720U, 480U, 3003U, 0U,
                                &spec));
    for (b = 0U; b < ZZ9K_SUBPIC_MENU_BUTTONS; b++) {
      uint32_t x0, x1, y0, y1;

      zz9k_subpic_button_rect(720U, 480U, b, &x0, &x1, &y0, &y1);
      CHECK(x0 >= spec.x && x1 < spec.x + spec.w);
      CHECK(y0 >= spec.y && y1 < spec.y + spec.h);
    }
  }
}

int main(void)
{
  test_control_sequences();
  test_build_limits();
  test_fragments();
  test_rle();
  test_checksum();
  test_colours();
  test_stream_time();
  test_scenarios();
  if (failures != 0) {
    printf("%d of %d checks failed\n", failures, checks);
    return 1;
  }
  printf("subpic_logic_test: %d checks passed\n", checks);
  return 0;
}
