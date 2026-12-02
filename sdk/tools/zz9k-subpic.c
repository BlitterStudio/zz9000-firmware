/*
 * Subpicture layer of a media session, on hardware.
 *
 * Opens an MPEG-1 or MPEG-2 program stream, begins a media session on the
 * shared-buffer output or the overlay, and plays it while sending the
 * session's SUBPICTURE commands for a chosen scenario, with units the tool
 * builds itself: timed subtitles, FORCED_ONLY, a language switch with
 * replace, a menu still with highlights and REFRESH, a timeline jump, a
 * looping menu, a unit in fragments and a fragment abort. On the shared
 * buffer it prints the slot, the card's conversion time, whether the layer
 * was drawn and a checksum of the bytes in the slot for every picture; on the
 * overlay it prints whether the layer was drawn. At the end it prints status
 * page 7 (SUBPICTURE). No DVD with subtitles is needed.
 *
 * Video only: it binds no audio. The jump and loop scenarios start the input
 * over at its end, so any clip supplies the timeline jump they need.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k-mediaout-logic.h"
#include "zz9k-subpic-logic.h"
#include "zz9k/host.h"
#include "zz9k/request.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__amigaos__) || defined(__amiga__) || defined(__AMIGA__) || \
    defined(__VBCC__)
#define ZZ9K_SUBPIC_AMIGA 1
#include <exec/types.h>
#include <intuition/intuition.h>
#include <libraries/Picasso96.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/Picasso96.h>
#include <utility/tagitem.h>
#endif

#define SUBPIC_CHUNK_BYTES 16384U
#define SUBPIC_RETRIES 4000U
#define SUBPIC_POLLS 100U
#define SUBPIC_DEFAULT_WINDOW 16384U
#define SUBPIC_MIN_WINDOW 64U
#define SUBPIC_DEFAULT_RASTER_WIDTH 720U
#define SUBPIC_DEFAULT_RASTER_HEIGHT 480U

/* Large buffers are static: a program started from a Shell gets a 4 KiB
 * stack unless the user raises it, and no function here may need more than
 * 1 KiB of it. */
static uint8_t header_buffer[SUBPIC_CHUNK_BYTES];
static uint8_t row_scratch[ZZ9K_MEDIAOUT_ROW_SCRATCH];
static uint8_t unit_bytes[ZZ9K_SUBPIC_UNIT_MAX];
static uint8_t pixel_bytes[ZZ9K_SUBPIC_PIXELS_MAX];

#if ZZ9K_SUBPIC_AMIGA
/* Keep libnix from auto-opening libraries needed only by -O. */
struct IntuitionBase *IntuitionBase = 0;
struct Library *P96Base = 0;
#endif

typedef struct SubpicOptions {
  const char *path;
  uint32_t scenario;
  uint32_t count;           /* pictures to present; 0 takes the scenario's */
  uint32_t window;          /* bytes of the host window for fragments */
  uint32_t raster_width;
  uint32_t raster_height;
  uint64_t base_pts;        /* PTS of the first picture, when given */
  int have_base;
  int overlay;
  int filter;               /* FILTER on every CONFIG: filtered scaling */
  int checksum;
  int list;
  ZZ9KMediaOutOptions out;  /* format and size of the shared-buffer output */
} SubpicOptions;

/* What the commands need to know, in one place. */
static struct {
  ZZ9KContext *ctx;
  uint32_t session;
  ZZ9KSharedBuffer stage;   /* fragments, palettes and input go through this */
  uint32_t window;          /* size of the staging buffer in bytes */
  uint32_t raster_width;
  uint32_t raster_height;
  uint64_t base_pts;
  uint32_t frame_ticks;
  ZZ9KMediaOutPlan plan;
  ZZ9KSharedBuffer pictures;
  const SubpicOptions *options;
  uint32_t shown;           /* pictures whose reply said the layer was drawn */
  uint32_t refreshed;
  uint32_t jumps;
  uint32_t errors;          /* answers other than the scenario expects */
  uint32_t checksum_sum;
  int stop;
#if ZZ9K_SUBPIC_AMIGA
  struct Window *pip;
#endif
} run;

static void pause_a_little(void)
{
#if ZZ9K_SUBPIC_AMIGA
  Delay(1);
#endif
}

static void print_error(const char *what, int status)
{
  printf("zz9k-subpic: %s: %s (%d)\n", what, zz9k_status_name(status),
         status);
}

/* A call that answers BUSY while the card is occupied (a picture being
 * written, the core queue full) is repeated a bounded number of times. */
#define RETRY_BUSY(status_expr) \
  do { \
    uint32_t tries_ = 0U; \
    do { \
      status = (status_expr); \
      if (status != ZZ9K_STATUS_BUSY) { \
        break; \
      } \
      pause_a_little(); \
    } while (++tries_ < SUBPIC_RETRIES); \
  } while (0)

/* ---- command line ----------------------------------------------------- */

static void usage(void)
{
  uint32_t i;

  printf("usage: zz9k-subpic FILE.mpg [options]\n");
  printf("Plays an MPEG-1 or MPEG-2 program stream through a media session\n");
  printf("and sends it subpicture units the tool builds, so the card's\n");
  printf("subpicture layer can be checked without a DVD. On the shared\n");
  printf("buffer every picture prints its slot, timing and a checksum.\n");
  printf("  -S NAME    scenario (default timed), -L lists them\n");
  printf("  -O         present on the overlay (a P96 PIP window) instead of\n");
  printf("             a shared buffer\n");
  printf("  -f FORMAT  shared-buffer format: rgb565 (default) or index8\n");
  printf("  -s WxH     output size (default: the size of the stream); the\n");
  printf("             window size with -O, the stream is scaled to it\n");
  printf("  -R WxH     raster of units and highlights (default %lux%lu,\n",
         (unsigned long)SUBPIC_DEFAULT_RASTER_WIDTH,
         (unsigned long)SUBPIC_DEFAULT_RASTER_HEIGHT);
  printf("             at least %lux%lu)\n",
         (unsigned long)ZZ9K_SUBPIC_RASTER_MIN_WIDTH,
         (unsigned long)ZZ9K_SUBPIC_RASTER_MIN_HEIGHT);
  printf("  -c N       pictures to present (default: the scenario's)\n");
  printf("  -W BYTES   cap of the host-window buffer for unit fragments,\n");
  printf("             palettes and input, %lu..%lu (default %lu, the Zorro II\n",
         (unsigned long)SUBPIC_MIN_WINDOW,
         (unsigned long)ZZ9K_SUBPIC_FRAGMENT_MAX,
         (unsigned long)SUBPIC_DEFAULT_WINDOW);
  printf("             window); the tool uses less when the pictures leave\n");
  printf("             less room\n");
  printf("  -p PTS     raw PTS of the first picture (default: read from the\n");
  printf("             stream's first video packet)\n");
  printf("  -F         ask for filtered scaling of the layer (FILTER on every\n");
  printf("             CONFIG); the default is nearest-pixel scaling\n");
  printf("  -x         skip the checksum\n");
  printf("scenarios:\n");
  for (i = 0U; i < ZZ9K_SUBPIC_SCN_COUNT; i++) {
    const ZZ9KSubpicScenario *scn = zz9k_subpic_scenario(i);

    printf("  %-10s %s\n", scn->name, scn->text);
  }
}

static int parse_number(const char *text, uint32_t min, uint32_t max,
                        uint32_t *value)
{
  char *end = 0;
  unsigned long n;

  if (!text || !*text) {
    return 0;
  }
  n = strtoul(text, &end, 10);
  if (!end || *end != '\0' || n < min || n > max) {
    return 0;
  }
  *value = (uint32_t)n;
  return 1;
}

static int parse_pts(const char *text, uint64_t *value)
{
  uint64_t n = 0U;

  if (!text || !*text) {
    return 0;
  }
  for (; *text; text++) {
    if (*text < '0' || *text > '9') {
      return 0;
    }
    n = n * 10U + (uint64_t)(*text - '0');
    if (n > ZZ9K_MEDIA_SUBPICTURE_PTS_MASK) {
      return 0;
    }
  }
  *value = n;
  return 1;
}

/* Returns 1 for a usable command line, 0 for anything the usage text should
 * answer (including -h). */
static int parse(int argc, char **argv, SubpicOptions *o)
{
  int i;

  memset(o, 0, sizeof(*o));
  o->scenario = ZZ9K_SUBPIC_SCN_TIMED;
  o->window = SUBPIC_DEFAULT_WINDOW;
  o->raster_width = SUBPIC_DEFAULT_RASTER_WIDTH;
  o->raster_height = SUBPIC_DEFAULT_RASTER_HEIGHT;
  o->checksum = 1;
  o->out.format = ZZ9K_SURFACE_FORMAT_RGB565;
  o->out.depth = 8U;
  for (i = 1; i < argc; i++) {
    const char *arg = argv[i];

    if (arg[0] != '-' || arg[1] == '\0') {
      if (o->path) {
        return 0;
      }
      o->path = arg;
      continue;
    }
    if (arg[2] != '\0') {
      return 0;
    }
    switch (arg[1]) {
    case 'S':
      if (++i >= argc) {
        return 0;
      }
      o->scenario = zz9k_subpic_scenario_find(argv[i]);
      if (o->scenario >= ZZ9K_SUBPIC_SCN_COUNT) {
        return 0;
      }
      break;
    case 'f':
      if (++i >= argc ||
          !zz9k_mediaout_parse_format(argv[i], &o->out.format) ||
          (o->out.format != ZZ9K_SURFACE_FORMAT_RGB565 &&
           o->out.format != ZZ9K_SURFACE_FORMAT_INDEX8)) {
        return 0;
      }
      break;
    case 's':
      if (++i >= argc ||
          !zz9k_mediaout_parse_size(argv[i], &o->out.width, &o->out.height)) {
        return 0;
      }
      break;
    case 'R':
      if (++i >= argc ||
          !zz9k_mediaout_parse_size(argv[i], &o->raster_width,
                                    &o->raster_height) ||
          o->raster_width < ZZ9K_SUBPIC_RASTER_MIN_WIDTH ||
          o->raster_height < ZZ9K_SUBPIC_RASTER_MIN_HEIGHT) {
        return 0;
      }
      break;
    case 'c':
      if (++i >= argc ||
          !parse_number(argv[i], 1U, (uint32_t)ZZ9K_MEDIAOUT_MAX_COUNT,
                        &o->count)) {
        return 0;
      }
      break;
    case 'W':
      if (++i >= argc ||
          !parse_number(argv[i], SUBPIC_MIN_WINDOW, ZZ9K_SUBPIC_FRAGMENT_MAX,
                        &o->window)) {
        return 0;
      }
      break;
    case 'p':
      if (++i >= argc || !parse_pts(argv[i], &o->base_pts)) {
        return 0;
      }
      o->have_base = 1;
      break;
    case 'O':
      o->overlay = 1;
      break;
    case 'F':
      o->filter = 1;
      break;
    case 'x':
      o->checksum = 0;
      break;
    case 'L':
      o->list = 1;
      break;
    default:
      return 0;
    }
  }
  return o->list || o->path != 0;
}

/* ---- overlay window ---------------------------------------------------- */

#if ZZ9K_SUBPIC_AMIGA
/* The decoded picture and the PIP window have independent dimensions.
 * The card uses the picture size for composition and the window's inner
 * rectangle for display. Returns 0 on failure. */
static int window_open(uint32_t source_width, uint32_t source_height,
                       uint32_t width, uint32_t height)
{
  struct TagItem tags[20];
  LONG error = 0;
  LONG outer_width, outer_height;
  unsigned n = 0U;

  IntuitionBase = (struct IntuitionBase *)OpenLibrary(
      (CONST_STRPTR)"intuition.library", 36UL);
  P96Base = OpenLibrary((CONST_STRPTR)"Picasso96API.library", 2UL);
  if (!IntuitionBase || !P96Base) {
    printf("zz9k-subpic: -O needs intuition and Picasso96API.library\n");
    return 0;
  }
  tags[n].ti_Tag = P96PIP_SourceFormat;
  tags[n++].ti_Data = RGBFB_YUV422CGX;
  tags[n].ti_Tag = P96PIP_SourceWidth;
  tags[n++].ti_Data = source_width;
  tags[n].ti_Tag = P96PIP_SourceHeight;
  tags[n++].ti_Data = source_height;
  tags[n].ti_Tag = P96PIP_Type;
  tags[n++].ti_Data = P96PIPT_MemoryWindow;
  tags[n].ti_Tag = P96PIP_ErrorCode;
  tags[n++].ti_Data = (ULONG)&error;
  tags[n].ti_Tag = WA_InnerWidth;
  tags[n++].ti_Data = width;
  tags[n].ti_Tag = WA_InnerHeight;
  tags[n++].ti_Data = height;
  tags[n].ti_Tag = WA_PubScreenName;
  tags[n++].ti_Data = (ULONG)"Workbench";
  tags[n].ti_Tag = WA_Title;
  tags[n++].ti_Data = (ULONG)"zz9k-subpic";
  tags[n].ti_Tag = WA_DragBar;
  tags[n++].ti_Data = TRUE;
  tags[n].ti_Tag = WA_CloseGadget;
  tags[n++].ti_Data = TRUE;
  tags[n].ti_Tag = WA_DepthGadget;
  tags[n++].ti_Data = TRUE;
  tags[n].ti_Tag = WA_Activate;
  tags[n++].ti_Data = TRUE;
  tags[n].ti_Tag = WA_MinWidth;
  tags[n++].ti_Data = 32U;
  tags[n].ti_Tag = WA_MinHeight;
  tags[n++].ti_Data = 24U;
  tags[n].ti_Tag = WA_MaxWidth;
  tags[n++].ti_Data = (ULONG)~0UL;
  tags[n].ti_Tag = WA_MaxHeight;
  tags[n++].ti_Data = (ULONG)~0UL;
  tags[n].ti_Tag = WA_IDCMP;
  tags[n++].ti_Data = IDCMP_CLOSEWINDOW;
  tags[n].ti_Tag = TAG_DONE;
  tags[n].ti_Data = 0U;
  run.pip = p96PIP_OpenTagList(tags);
  if (!run.pip) {
    printf("zz9k-subpic: cannot open the PIP window (P96 error %ld)\n",
           (long)error);
    return 0;
  }
  /* P96 can open at the source size despite WA_InnerWidth/Height.
   * ChangeWindowBox takes outer dimensions and applies them asynchronously. */
  outer_width = (LONG)width + run.pip->BorderLeft + run.pip->BorderRight;
  outer_height = (LONG)height + run.pip->BorderTop + run.pip->BorderBottom;
  if (run.pip->Width != outer_width || run.pip->Height != outer_height) {
    ChangeWindowBox(run.pip, run.pip->LeftEdge, run.pip->TopEdge,
                    outer_width, outer_height);
  }
  Delay(25);
  if (run.pip->Width != outer_width || run.pip->Height != outer_height) {
    printf("zz9k-subpic: Intuition did not set the requested %lux%lu PIP size\n",
           (unsigned long)width, (unsigned long)height);
    return 0;
  }
  return 1;
}

/* Returns 0 when the window's close gadget was used. */
static int window_poll(void)
{
  struct IntuiMessage *message;
  int open = 1;

  while ((message = (struct IntuiMessage *)GetMsg(run.pip->UserPort))) {
    if (message->Class == IDCMP_CLOSEWINDOW) {
      open = 0;
    }
    ReplyMsg((struct Message *)message);
  }
  return open;
}

static void window_close(void)
{
  if (run.pip) {
    p96PIP_Close(run.pip);
  }
  if (P96Base) {
    CloseLibrary(P96Base);
  }
  if (IntuitionBase) {
    CloseLibrary((struct Library *)IntuitionBase);
  }
}
#endif

/* ---- input ------------------------------------------------------------ */

typedef struct SubpicFeed {
  FILE *file;
  uint32_t offset;   /* bytes of the pending input the card has taken */
  uint32_t length;   /* bytes of pending input */
  uint32_t passes;   /* times the input was started over */
  int loop;          /* start over at the end instead of sending EOF */
  int eof_sent;
  int at_eof;
} SubpicFeed;

/* Input the card has not taken yet. It lives in ordinary host RAM, because
 * the staging buffer is also used by palettes and unit fragments and the
 * card may take only part of what a WRITE offers. */
static uint8_t input_bytes[SUBPIC_CHUNK_BYTES];

/* Sends the rest of the pending input, reading the next block when it is
 * used up; at the end of the file sends EOF once, or starts over when the
 * scenario loops the input. Each call copies the span it offers into the
 * staging buffer first, so a command sent since the last call, or a WRITE
 * answered BUSY, cannot leave other bytes there. Returns a ZZ9K_STATUS_*. */
static int feed_once(SubpicFeed *feed, ZZ9KMediaSessionMainResult *result)
{
  ZZ9KMediaSessionWriteDesc desc;
  int status;

  if (feed->offset >= feed->length && !feed->at_eof) {
    size_t got = fread(input_bytes, 1U, sizeof(input_bytes), feed->file);

    if (got == 0U && feed->loop) {
      rewind(feed->file);
      feed->passes++;
      got = fread(input_bytes, 1U, sizeof(input_bytes), feed->file);
    }
    feed->length = (uint32_t)got;
    feed->offset = 0U;
    if (got == 0U) {
      feed->at_eof = 1;
    }
  }
  if (feed->offset >= feed->length && feed->eof_sent) {
    return ZZ9K_STATUS_OK;
  }
  memset(&desc, 0, sizeof(desc));
  desc.session = run.session;
  desc.src_handle = run.stage.handle;
  desc.src_offset = 0U;
  desc.src_length = feed->length - feed->offset;
  if (desc.src_length > run.window) {
    desc.src_length = run.window;
  }
  if (desc.src_length == 0U) {
    desc.flags = ZZ9K_MEDIA_SESSION_WRITE_EOF;
  } else {
    memcpy((void *)run.stage.data, input_bytes + feed->offset,
           desc.src_length);
  }
  status = zz9k_media_session_write(run.ctx, &desc, result);
  if (status != ZZ9K_STATUS_OK) {
    return status;
  }
  feed->offset += result->bytes_written;
  if (desc.src_length == 0U) {
    feed->eof_sent = 1;
  }
  return ZZ9K_STATUS_OK;
}

/* ---- subpicture commands ---------------------------------------------- */

static void command_result(const char *what, int status, int expect)
{
  if (status == expect) {
    printf("%s: %s\n", what, zz9k_status_name(status));
  } else {
    printf("%s: %s (%d), expected %s\n", what, zz9k_status_name(status),
           status, zz9k_status_name(expect));
    run.errors++;
  }
}

/* The PTS a step names: all ones, or the stream's first PTS plus the
 * number of pictures it asks for. */
static uint64_t step_pts(const ZZ9KSubpicEvent *ev)
{
  if (ev->start == ZZ9K_SUBPIC_START_NEXT) {
    return ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES;
  }
  return zz9k_subpic_pts_add(run.base_pts,
                             (uint32_t)ev->start * run.frame_ticks);
}

/* Writes "next" or the PTS, as 33-bit hex, into text (at least 24 bytes). */
static void pts_text(char *text, uint64_t pts)
{
  if (pts == ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES) {
    strcpy(text, "next");
  } else {
    sprintf(text, "pts %01lx%08lx", (unsigned long)(pts >> 32),
            (unsigned long)(pts & 0xffffffffULL));
  }
}

static void send_config(const ZZ9KSubpicEvent *ev)
{
  ZZ9KMediaSubpictureConfigDesc desc;
  ZZ9KMediaSessionMainResult result;
  char what[64];
  int status;

  memset(&desc, 0, sizeof(desc));
  desc.session = run.session;
  desc.source = ZZ9K_MEDIA_SUBPICTURE_SOURCE_HOST;
  desc.flags = ev->what;
  if (run.options->filter) {
    desc.flags |= ZZ9K_MEDIA_SUBPICTURE_FILTER;
  }
  desc.raster_width = run.raster_width;
  desc.raster_height = run.raster_height;
  status = zz9k_media_session_subpicture_config(run.ctx, &desc, &result);
  sprintf(what, "config HOST flags 0x%lx raster %lux%lu",
          (unsigned long)desc.flags, (unsigned long)desc.raster_width,
          (unsigned long)desc.raster_height);
  command_result(what, status, ZZ9K_STATUS_OK);
}

static void send_clut(const ZZ9KSubpicEvent *ev)
{
  ZZ9KMediaSubpictureClutDesc desc;
  ZZ9KMediaSessionMainResult result;
  uint32_t words[16];
  uint8_t bytes[64];
  char start[24];
  char what[64];
  int status;

  zz9k_subpic_clut_build(ev->what, words);
  zz9k_subpic_clut_bytes(words, bytes);
  memcpy((void *)run.stage.data, bytes, sizeof(bytes));
  memset(&desc, 0, sizeof(desc));
  desc.session = run.session;
  desc.buffer_handle = run.stage.handle;
  desc.buffer_offset = 0U;
  desc.start_pts = step_pts(ev);
  status = zz9k_media_session_subpicture_clut(run.ctx, &desc, &result);
  pts_text(start, desc.start_pts);
  sprintf(what, "clut %s start %s",
          ev->what == ZZ9K_SUBPIC_CLUT_MENU ? "menu" : "film", start);
  command_result(what, status, ZZ9K_STATUS_OK);
}

static void send_highlight(const ZZ9KSubpicEvent *ev)
{
  ZZ9KMediaSubpictureHighlightDesc desc;
  ZZ9KMediaSessionMainResult result;
  char start[24];
  char what[96];
  int status;

  memset(&desc, 0, sizeof(desc));
  desc.session = run.session;
  zz9k_subpic_button_rect(run.raster_width, run.raster_height, ev->what,
                          &desc.x_start, &desc.x_end, &desc.y_start,
                          &desc.y_end);
  desc.colcon = zz9k_subpic_button_colcon(ev->what);
  desc.start_pts = step_pts(ev);
  desc.end_pts = ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES;
  desc.flags = (ev->flags & ZZ9K_SUBPIC_EV_OFF) != 0U
                   ? ZZ9K_MEDIA_SUBPICTURE_HIGHLIGHT_OFF : 0U;
  status = zz9k_media_session_subpicture_highlight(run.ctx, &desc, &result);
  pts_text(start, desc.start_pts);
  sprintf(what, "highlight button %lu %s start %s colcon %08lx",
          (unsigned long)ev->what,
          desc.flags != 0U ? "off" : "on", start,
          (unsigned long)desc.colcon);
  command_result(what, status, ZZ9K_STATUS_OK);
}

/* Sends fragment `index` of the unit in unit_bytes, through the staging
 * buffer. Returns the card's answer. */
static int send_fragment(const ZZ9KSubpicUnitSpec *spec, uint32_t total,
                         uint32_t index, uint64_t pts, uint32_t flags)
{
  ZZ9KMediaSubpictureUnitDesc desc;
  ZZ9KMediaSessionMainResult result;
  uint32_t offset = 0U;
  uint32_t length = 0U;

  if (!zz9k_subpic_fragment(total, run.window, index, &offset, &length)) {
    return ZZ9K_STATUS_BAD_REQUEST;
  }
  memcpy((void *)run.stage.data, unit_bytes + offset, length);
  memset(&desc, 0, sizeof(desc));
  desc.session = run.session;
  desc.buffer_handle = run.stage.handle;
  desc.buffer_offset = 0U;
  desc.length = length;
  desc.format = spec->format;
  desc.pts = pts;
  if (spec->format == ZZ9K_MEDIA_SUBPICTURE_FORMAT_INDEX8) {
    desc.x = spec->x;
    desc.y = spec->y;
    desc.width = spec->w;
    desc.height = spec->h;
  }
  desc.unit_offset = offset;
  desc.flags = flags;
  return zz9k_media_session_subpicture_unit(run.ctx, &desc, &result);
}

static void send_unit(const ZZ9KSubpicEvent *ev)
{
  ZZ9KSubpicUnitSpec spec;
  uint32_t total;
  uint32_t count;
  uint32_t i;
  uint64_t pts;
  uint32_t flags = (ev->flags & ZZ9K_SUBPIC_EV_REPLACE) != 0U
                       ? (uint32_t)ZZ9K_MEDIA_SUBPICTURE_UNIT_REPLACE : 0U;
  char start[24];
  char what[160];
  int status = ZZ9K_STATUS_OK;

  if (!zz9k_subpic_unit_spec(ev->what, run.raster_width, run.raster_height,
                             run.frame_ticks, ev->length, &spec)) {
    printf("zz9k-subpic: no unit %lu on a %lux%lu raster\n",
           (unsigned long)ev->what, (unsigned long)run.raster_width,
           (unsigned long)run.raster_height);
    run.errors++;
    return;
  }
  total = zz9k_subpic_unit_build(&spec, unit_bytes, sizeof(unit_bytes),
                                 pixel_bytes);
  if (total == 0U) {
    printf("zz9k-subpic: cannot build the %s unit\n",
           zz9k_subpic_unit_name(ev->what));
    run.errors++;
    return;
  }
  count = zz9k_subpic_fragment_count(total, run.window);
  pts = step_pts(ev);

  if ((ev->flags & ZZ9K_SUBPIC_EV_ABORT) != 0U) {
    /* The first fragment starts a partial unit; the last one is not the next
     * in line, so the card answers BAD_REQUEST and drops the partial. */
    if (count < 3U) {
      printf("zz9k-subpic: the abort scenario needs a unit in at least 3 "
             "fragments, the staging buffer holds %lu bytes: use -W %lu "
             "or less\n", (unsigned long)run.window,
             (unsigned long)(total / 3U));
      run.errors++;
      return;
    }
    command_result("fragment 0 of an unit that will be aborted",
                   send_fragment(&spec, total, 0U, pts, flags),
                   ZZ9K_STATUS_OK);
    command_result("fragment out of order",
                   send_fragment(&spec, total, count - 1U, pts, flags),
                   ZZ9K_STATUS_BAD_REQUEST);
    command_result("fragment 1 after the abort",
                   send_fragment(&spec, total, 1U, pts, flags),
                   ZZ9K_STATUS_BAD_REQUEST);
  }
  for (i = 0U; i < count; i++) {
    status = send_fragment(&spec, total, i, pts, flags);
    if (status != ZZ9K_STATUS_OK) {
      break;
    }
  }
  pts_text(start, pts);
  sprintf(what, "unit %s %s %lu bytes in %lu fragment(s) sum %08lx start %s%s",
          zz9k_subpic_unit_name(ev->what),
          spec.format == ZZ9K_MEDIA_SUBPICTURE_FORMAT_INDEX8 ? "INDEX8"
                                                              : "DVD_SPU",
          (unsigned long)total, (unsigned long)count,
          (unsigned long)zz9k_mediaout_checksum(ZZ9K_MEDIAOUT_CHECKSUM_SEED,
                                                unit_bytes, total),
          start, flags != 0U ? " replace" : "");
  if (status != ZZ9K_STATUS_OK) {
    sprintf(what + strlen(what), " (fragment %lu)", (unsigned long)i);
  }
  command_result(what, status, ZZ9K_STATUS_OK);
}

static void send_clear(void)
{
  ZZ9KMediaSessionMainResult result;
  int status = zz9k_media_session_subpicture_clear(run.ctx, run.session,
                                                   &result);

  command_result("clear", status, ZZ9K_STATUS_OK);
}

/* ---- pictures ---------------------------------------------------------- */

/* Waits for the picture just asked for on the shared buffer: the output page
 * stops saying PENDING. Returns 0 on success. */
static int wait_for_picture(ZZ9KMediaSessionStatusResult *page)
{
  uint32_t polls;
  int status;

  for (polls = 0U; polls < SUBPIC_POLLS; polls++) {
    status = zz9k_media_session_status(run.ctx, run.session,
                                       ZZ9K_MEDIA_STATUS_OUTPUT, 0U, page);
    if (status != ZZ9K_STATUS_OK) {
      print_error("output status", status);
      return 1;
    }
    if ((page->flags & ZZ9K_MEDIA_OUTPUT_STATUS_PENDING) == 0U) {
      return 0;
    }
    pause_a_little();
  }
  printf("zz9k-subpic: a picture was still pending after %lu polls\n",
         (unsigned long)SUBPIC_POLLS);
  return 1;
}

/* PRESENT (or REFRESH) the held picture and report it. `number` counts
 * pictures or refreshes. Returns 0 on success. */
static int show_picture(int refresh, uint32_t number)
{
  ZZ9KMediaSessionMainResult reply;
  ZZ9KMediaSessionStatusResult page;
  const char *kind = refresh ? "refresh" : "picture";
  const char *drawn;
  int status;

  if (refresh) {
    RETRY_BUSY(zz9k_media_session_refresh(run.ctx, run.session, &reply));
  } else {
    RETRY_BUSY(zz9k_media_session_present(run.ctx, run.session, 0U, &reply));
  }
  if (status != ZZ9K_STATUS_OK) {
    print_error(refresh ? "refresh" : "present", status);
    return 1;
  }
  if ((reply.flags & ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) != 0U) {
    run.shown++;
    drawn = "layer";
  } else {
    drawn = "-";
  }
  if (refresh) {
    run.refreshed++;
  }

  if (run.options->overlay) {
    printf("%s %4lu pts %9lu %s\n", kind, (unsigned long)number,
           (unsigned long)reply.video_pts, drawn);
#if ZZ9K_SUBPIC_AMIGA
    Delay(2);
    run.stop = !window_poll();
#endif
    return 0;
  }

  {
    uint32_t slot = (reply.flags & ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_SLOT1) != 0U
                        ? 1U : 0U;
    uint32_t hash = ZZ9K_MEDIAOUT_CHECKSUM_SEED;

    if ((reply.flags & ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_PENDING) == 0U) {
      printf("note: the reply said the picture was already written\n");
    }
    if (wait_for_picture(&page)) {
      return 1;
    }
    if ((page.flags & ZZ9K_MEDIA_OUTPUT_STATUS_COMPLETE) == 0U ||
        ((page.flags & ZZ9K_MEDIA_OUTPUT_STATUS_SLOT1) != 0U ? 1U : 0U) !=
            slot) {
      printf("zz9k-subpic: the output page names slot %lu, the reply named "
             "slot %lu\n",
             (unsigned long)((page.flags & ZZ9K_MEDIA_OUTPUT_STATUS_SLOT1) !=
                             0U),
             (unsigned long)slot);
      return 1;
    }
    if (run.options->checksum) {
      hash = zz9k_mediaout_checksum_picture(
          &run.plan,
          (const volatile uint8_t *)run.pictures.data +
              (slot != 0U ? run.plan.slot_stride : 0U),
          hash, row_scratch);
      run.checksum_sum ^= hash;
    }
    printf("%s %4lu pts %9lu slot %lu convert %6lu us %-5s sum %08lx\n",
           kind, (unsigned long)number, (unsigned long)reply.video_pts,
           (unsigned long)slot, (unsigned long)page.value[2], drawn,
           (unsigned long)hash);
  }
  return 0;
}

/* Runs the steps of a list from `*next` while they are due after
 * `presented` pictures. Returns 1 when a REFRESH failed. */
static int run_steps(const ZZ9KSubpicEvent *events, uint32_t count,
                     uint32_t *next, uint32_t presented)
{
  while (*next < count && events[*next].after <= presented) {
    const ZZ9KSubpicEvent *ev = &events[*next];

    (*next)++;
    switch (ev->action) {
    case ZZ9K_SUBPIC_ACT_CONFIG:
      send_config(ev);
      break;
    case ZZ9K_SUBPIC_ACT_CLUT:
      send_clut(ev);
      break;
    case ZZ9K_SUBPIC_ACT_UNIT:
      send_unit(ev);
      break;
    case ZZ9K_SUBPIC_ACT_HIGHLIGHT:
      send_highlight(ev);
      break;
    case ZZ9K_SUBPIC_ACT_CLEAR:
      send_clear();
      break;
    case ZZ9K_SUBPIC_ACT_REFRESH:
      if (show_picture(1, run.refreshed + 1U)) {
        return 1;
      }
      break;
    default:
      break;
    }
  }
  return 0;
}

static void print_layer_page(void)
{
  ZZ9KMediaSessionStatusResult page;
  int status = zz9k_media_session_status(run.ctx, run.session,
                                         ZZ9K_MEDIA_STATUS_SUBPICTURE, 0U,
                                         &page);

  if (status != ZZ9K_STATUS_OK) {
    print_error("subpicture status", status);
    run.errors++;
    return;
  }
  printf("subpicture page 7: flags 0x%02lx", (unsigned long)page.flags);
  if ((page.flags & ZZ9K_MEDIA_SUBPICTURE_STATUS_CONFIGURED) != 0U) {
    printf(" CONFIGURED");
  }
  if ((page.flags & ZZ9K_MEDIA_SUBPICTURE_STATUS_SHOWING) != 0U) {
    printf(" SHOWING");
  }
  if ((page.flags & ZZ9K_MEDIA_SUBPICTURE_STATUS_HIGHLIGHT) != 0U) {
    printf(" HIGHLIGHT");
  }
  if ((page.flags & ZZ9K_MEDIA_SUBPICTURE_STATUS_HELD_COPY) != 0U) {
    printf(" HELD_COPY");
  }
  if ((page.flags & ZZ9K_MEDIA_SUBPICTURE_STATUS_NOT_DRAWN) != 0U) {
    printf(" NOT_DRAWN");
  }
  if ((page.flags & ZZ9K_MEDIA_SUBPICTURE_STATUS_NOMEM) != 0U) {
    printf(" NOMEM");
  }
  if ((page.flags & ZZ9K_MEDIA_SUBPICTURE_STATUS_PTS_UNKNOWN) != 0U) {
    printf(" PTS_UNKNOWN");
  }
  printf("\n  units received %lu, shown %lu\n",
         (unsigned long)(page.value[0] >> 32),
         (unsigned long)(page.value[0] & 0xffffffffULL));
  if (page.value[1] == ZZ9K_MEDIA_SUBPICTURE_PTS_ALL_ONES) {
    printf("  unit on the last picture: none\n");
  } else {
    printf("  unit on the last picture: pts %01lx%08lx\n",
           (unsigned long)(page.value[1] >> 32),
           (unsigned long)(page.value[1] & 0xffffffffULL));
  }
  printf("  layer time of the last picture %lu us, units dropped %lu\n",
         (unsigned long)(page.value[2] >> 32),
         (unsigned long)(page.value[2] & 0xffffffffULL));
  printf("  firmware accepts 0x%05lx\n",
         (unsigned long)(page.value[3] & 0xffffffffULL));
}

/* ---- main -------------------------------------------------------------- */

int main(int argc, char **argv)
{
  SubpicOptions opts;
  const ZZ9KSubpicScenario *scenario;
  ZZ9KMediaOutMpegInfo info;
  ZZ9KServiceInfo video;
  ZZ9KMediaSessionBeginDesc begin;
  ZZ9KMediaSessionOutputDesc output;
  ZZ9KMediaSessionMainResult result;
  SubpicFeed feed;
  uint32_t presented = 0U;
  uint32_t count;
  uint32_t next_step = 0U;
  uint32_t stream_width;
  uint32_t stream_height;
  size_t header_bytes;
  int status;
  int exit_code = 1;

  memset(&feed, 0, sizeof(feed));
  memset(&run, 0, sizeof(run));
  if (!parse(argc, argv, &opts)) {
    usage();
    return 2;
  }
  if (opts.list) {
    usage();
    return 0;
  }
  scenario = zz9k_subpic_scenario(opts.scenario);
  count = opts.count != 0U ? opts.count : scenario->pictures;
  run.options = &opts;
  run.window = opts.window;
  run.raster_width = opts.raster_width;
  run.raster_height = opts.raster_height;
  feed.loop = scenario->loop_input;

#if !ZZ9K_SUBPIC_AMIGA
  if (opts.overlay) {
    printf("zz9k-subpic: -O is only available on AmigaOS\n");
    return 1;
  }
#endif

  feed.file = fopen(opts.path, "rb");
  if (!feed.file) {
    printf("zz9k-subpic: cannot open %s\n", opts.path);
    return 1;
  }
  header_bytes = fread(header_buffer, 1U, sizeof(header_buffer), feed.file);
  if (!zz9k_mediaout_is_program_stream(header_buffer, (uint32_t)header_bytes) ||
      !zz9k_mediaout_mpeg_info(header_buffer, (uint32_t)header_bytes, &info)) {
    printf("zz9k-subpic: %s is not an MPEG-1/2 program stream with a "
           "sequence header in its first %u bytes\n", opts.path,
           (unsigned)sizeof(header_buffer));
    goto done;
  }
  rewind(feed.file);
  run.frame_ticks = zz9k_subpic_frame_ticks(header_buffer,
                                            (uint32_t)header_bytes);
  if (opts.have_base) {
    run.base_pts = opts.base_pts;
  } else if (!zz9k_subpic_first_video_pts(header_buffer,
                                          (uint32_t)header_bytes,
                                          &run.base_pts) &&
             zz9k_subpic_scenario_timed(scenario)) {
    printf("zz9k-subpic: no video PTS in the first %u bytes of %s: the %s "
           "scenario needs one, give it with -p\n",
           (unsigned)sizeof(header_buffer), opts.path, scenario->name);
    goto done;
  }

  stream_width = info.width;
  stream_height = info.height;
  if (!opts.overlay) {
    opts.out.flags = ZZ9K_MEDIA_OUTPUT_SCALE_NEAREST;
    status = zz9k_mediaout_plan(&opts.out, stream_width, stream_height,
                                &run.plan);
    if (status != ZZ9K_STATUS_OK) {
      print_error("this output configuration", status);
      goto done;
    }
  }

  status = zz9k_open(&run.ctx);
  if (status != ZZ9K_STATUS_OK) {
    print_error("open", status);
    goto done;
  }
  status = zz9k_query_service(run.ctx, ZZ9K_SERVICE_VIDEO, &video);
  if (status != ZZ9K_STATUS_OK ||
      (video.flags & ZZ9K_SERVICE_FLAG_VIDEO_MEDIA_SESSION) == 0U) {
    printf("zz9k-subpic: the card has no media sessions\n");
    goto done;
  }
  if (!zz9k_video_subpicture_available(&video)) {
    printf("zz9k-subpic: the video service lists %lu opcodes, the "
           "subpicture layer needs %lu: update the firmware\n",
           (unsigned long)video.opcode_count,
           (unsigned long)ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE);
    goto done;
  }
  printf("video service lists %lu opcodes (subpicture needs %lu)\n",
         (unsigned long)video.opcode_count,
         (unsigned long)ZZ9K_VIDEO_OPCODE_COUNT_SUBPICTURE);
  if (opts.overlay &&
      (video.flags & ZZ9K_SERVICE_FLAG_VIDEO_DIRECT_OVERLAY) == 0U) {
    printf("zz9k-subpic: the card has no direct overlay\n");
    goto done;
  }

  /* The pictures must be CPU-visible: a plain allocation on Zorro III, a
   * host-window one on Zorro II. They go first so that their space is
   * reserved before the staging buffer takes what is left. */
  if (!opts.overlay) {
    status = zz9k_alloc_shared(run.ctx, run.plan.buffer_bytes, 16U,
                               ZZ9K_ALLOC_HOST_WINDOW, &run.pictures);
    if (status != ZZ9K_STATUS_OK || !run.pictures.data) {
      printf("zz9k-subpic: cannot allocate %lu bytes of picture buffer "
             "(%s): try a smaller -s or -f index8\n",
             (unsigned long)run.plan.buffer_bytes,
             status != ZZ9K_STATUS_OK ? zz9k_status_name(status)
                                      : "not host-visible");
      goto done;
    }
  }

  /* One host-window buffer carries every fragment, palette and slice of
   * compressed input. Each is copied into it just before the command that
   * reads it, and the card copies it during that call, so the buffer is
   * reused from offset 0. Start at the -W cap and halve the request if
   * there is not enough room, down to the 64 bytes of a palette. */
  for (;;) {
    memset(&run.stage, 0, sizeof(run.stage));
    status = zz9k_alloc_shared(run.ctx, run.window, 16U,
                               ZZ9K_ALLOC_HOST_WINDOW, &run.stage);
    if (status == ZZ9K_STATUS_OK && run.stage.data) {
      break;
    }
    if (status == ZZ9K_STATUS_OK) {
      printf("zz9k-subpic: the staging buffer is not host-visible\n");
      goto done;
    }
    if (status != ZZ9K_STATUS_NO_MEMORY) {
      print_error("staging buffer", status);
      goto done;
    }
    run.window = zz9k_subpic_smaller_window(run.window, SUBPIC_MIN_WINDOW);
    if (run.window == 0U) {
      printf("zz9k-subpic: no room in the host window for the staging "
             "buffer (%s): try a smaller -s or -f index8\n",
             zz9k_status_name(status));
      goto done;
    }
  }

  memset(&begin, 0, sizeof(begin));
  begin.video_codec = info.video_codec;
  begin.container = ZZ9K_VIDEO_CONTAINER_MPEG_PS;
  begin.width = stream_width;
  begin.height = stream_height;
  begin.output_format = opts.overlay ? ZZ9K_VIDEO_OUTPUT_DIRECT_OVERLAY
                                     : ZZ9K_VIDEO_OUTPUT_SHARED_BUFFER;
  RETRY_BUSY(zz9k_media_session_begin(run.ctx, &begin, &result));
  if (result.session != 0U) {
    run.session = result.session;
  }
  if (status != ZZ9K_STATUS_OK) {
    print_error("begin", status);
    goto done;
  }

  if (!opts.overlay) {
    memset(&output, 0, sizeof(output));
    output.session = run.session;
    output.buffer_handle = run.pictures.handle;
    output.slot_stride = run.plan.slot_stride;
    output.width = run.plan.width;
    output.height = run.plan.height;
    output.format = run.plan.format;
    output.pitch = run.plan.pitch;
    output.flags = run.plan.flags;
    status = zz9k_media_session_output(run.ctx, &output, &result);
    if (status != ZZ9K_STATUS_OK) {
      print_error("output config", status);
      goto done;
    }
    printf("stream %lux%lu %s -> %s %lux%lu pitch %lu\n",
           (unsigned long)info.width, (unsigned long)info.height,
           info.video_codec == ZZ9K_VIDEO_CODEC_MPEG2 ? "MPEG-2" : "MPEG-1",
           zz9k_mediaout_format_name(run.plan.format),
           (unsigned long)run.plan.width, (unsigned long)run.plan.height,
           (unsigned long)run.plan.pitch);
  } else {
#if ZZ9K_SUBPIC_AMIGA
    uint32_t window_width = opts.out.width != 0U ? opts.out.width
                                                 : stream_width;
    uint32_t window_height = opts.out.height != 0U ? opts.out.height
                                                   : stream_height;

    if (!window_open(stream_width, stream_height, window_width,
                     window_height)) {
      goto done;
    }
    printf("stream %lux%lu %s -> overlay window %lux%lu\n",
           (unsigned long)info.width, (unsigned long)info.height,
           info.video_codec == ZZ9K_VIDEO_CODEC_MPEG2 ? "MPEG-2" : "MPEG-1",
           (unsigned long)window_width, (unsigned long)window_height);
#endif
  }
  printf("scenario %s: %s\n", scenario->name, scenario->text);
  printf("first PTS %01lx%08lx, %lu ticks a picture, raster %lux%lu, "
         "window %lu bytes\n", (unsigned long)(run.base_pts >> 32),
         (unsigned long)(run.base_pts & 0xffffffffULL),
         (unsigned long)run.frame_ticks, (unsigned long)run.raster_width,
         (unsigned long)run.raster_height, (unsigned long)run.window);
  if (run.window < opts.window) {
    printf("-W %lu did not fit the host window: fragments and input go "
           "through %lu bytes\n", (unsigned long)opts.window,
           (unsigned long)run.window);
  }

  if (run_steps(scenario->events, scenario->event_count, &next_step, 0U)) {
    goto done;
  }
  while (presented < count && !run.stop) {
    RETRY_BUSY(zz9k_media_session_decode(run.ctx, run.session, 0U, &result));
    if (status != ZZ9K_STATUS_OK) {
      print_error("decode", status);
      goto done;
    }
    if ((result.flags & ZZ9K_MEDIA_SESSION_RESULT_DONE) != 0U ||
        result.state == ZZ9K_MEDIA_SESSION_STATE_DONE) {
      printf("end of stream\n");
      break;
    }
    if ((result.flags & ZZ9K_MEDIA_SESSION_RESULT_NEED_INPUT) != 0U) {
      if (feed.eof_sent) {
        printf("end of stream\n");
        break;
      }
      RETRY_BUSY(feed_once(&feed, &result));
      if (status != ZZ9K_STATUS_OK) {
        print_error("write", status);
        goto done;
      }
      continue;
    }
    if ((result.flags & ZZ9K_MEDIA_SESSION_RESULT_FRAME_HELD) == 0U) {
      continue;
    }
    if ((result.flags & ZZ9K_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP) !=
        0U) {
      uint32_t jump_next = 0U;

      run.jumps++;
      printf("timeline jump before picture %lu (pass %lu)\n",
             (unsigned long)(presented + 1U), (unsigned long)feed.passes);
      if (run_steps(scenario->jump_events, scenario->jump_event_count,
                    &jump_next, 0U)) {
        goto done;
      }
    }
    if (show_picture(0, presented + 1U)) {
      goto done;
    }
    presented++;
    if (run_steps(scenario->events, scenario->event_count, &next_step,
                  presented)) {
      goto done;
    }
  }

  printf("%lu pictures presented, %lu refreshes, %lu with the layer, "
         "%lu timeline jumps, input started over %lu times\n",
         (unsigned long)presented, (unsigned long)run.refreshed,
         (unsigned long)run.shown, (unsigned long)run.jumps,
         (unsigned long)feed.passes);
  if (!opts.overlay && opts.checksum && presented != 0U) {
    printf("run checksum %08lx\n", (unsigned long)run.checksum_sum);
  }
  print_layer_page();
  if (run.errors != 0U) {
    printf("%lu answers were not what the scenario expects\n",
           (unsigned long)run.errors);
  }
  exit_code = presented != 0U && run.errors == 0U ? 0 : 1;

done:
#if ZZ9K_SUBPIC_AMIGA
  window_close();
#endif
  if (run.ctx && run.session != 0U) {
    RETRY_BUSY(zz9k_media_session_close(run.ctx, run.session, 0U, &result));
    if (status != ZZ9K_STATUS_OK) {
      print_error("close", status);
    }
  }
  if (run.ctx) {
    if (run.pictures.handle != 0U) {
      zz9k_free_shared(run.ctx, run.pictures.handle);
    }
    if (run.stage.handle != 0U) {
      zz9k_free_shared(run.ctx, run.stage.handle);
    }
    zz9k_close(run.ctx);
  }
  if (feed.file) {
    fclose(feed.file);
  }
  return exit_code;
}
