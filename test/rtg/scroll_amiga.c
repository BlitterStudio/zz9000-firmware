/* Offscreen Picasso96 overlap check and BltBitMap benchmark.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <devices/timer.h>
#include <graphics/gfx.h>
#include <intuition/screens.h>
#include <libraries/Picasso96.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <proto/intuition.h>
#include <proto/Picasso96.h>
#include <proto/timer.h>
#include <stdio.h>
#include <string.h>

struct Device *TimerBase = NULL;
struct Library *P96Base = NULL;

enum { BORDER = 4, WIDTH = 1280, HEIGHT = 900 + 64 + 2 * BORDER };

/* Different, longword-aligned slices of one stream give each row its own
 * pattern. The offset per row exceeds any of the diagonal steps per pixel. */
static UBYTE pattern[WIDTH * 4 + HEIGHT * 8];
static UBYTE expected[WIDTH * 4], actual[WIDTH * 4];

static int run_case(struct BitMap *bm, int bpp, int w, int h, int dx, int dy,
                    int reps, ULONG depth, ULONG format)
{
  int sx = w == WIDTH ? 0 : BORDER + (dx < 0 ? -dx : 0), tx = sx + dx;
  int sy = BORDER + (dy < 0 ? -dy : 0), ty = sy + dy;
  int rows[] = {ty - 1, ty, ty + h / 2, ty + h - 1, ty + h};
  int bytes = (w == WIDTH ? WIDTH : (tx > sx ? tx : sx) + w + BORDER) * bpp;
  struct RenderInfo ri;
  struct EClockVal start, end;
  ULONG hz;
  LONG lock;
  int i;

  /* Seed just the probe rows and their sources. Never keep a mapping
   * across a graphics call, or assume a stride from the requested width. */
  lock = p96LockBitMap(bm, (UBYTE *)&ri, sizeof(ri));
  if (!lock) return 0;
  for (i = 0; i < (int)(sizeof(rows) / sizeof(rows[0])); ++i) {
    int y = rows[i];
    CopyMem(pattern + 8 * y, (UBYTE *)ri.Memory + y * ri.BytesPerRow, bytes);
    if (dy && y >= ty && y < ty + h) {
      y -= dy;
      CopyMem(pattern + 8 * y, (UBYTE *)ri.Memory + y * ri.BytesPerRow, bytes);
    }
  }
  p96UnlockBitMap(bm, lock);

  BltBitMap(bm, sx, sy, bm, tx, ty, w, h, 0xc0, 0xff, NULL);
  WaitBlit();
  lock = p96LockBitMap(bm, (UBYTE *)&ri, sizeof(ri));
  if (!lock) return 0;
  if (!p96GetBitMapAttr(bm, P96BMA_ISONBOARD)) {
    p96UnlockBitMap(bm, lock);
    fprintf(stderr, "Bitmap is in system RAM, not on the card\n");
    return 0;
  }
  for (i = 0; i < (int)(sizeof(rows) / sizeof(rows[0])); ++i) {
    int y = rows[i];
    memcpy(expected, pattern + 8 * y, bytes);
    if (y >= ty && y < ty + h)
      memcpy(expected + tx * bpp, pattern + 8 * (y - dy) + sx * bpp, w * bpp);
    CopyMem((UBYTE *)ri.Memory + y * ri.BytesPerRow, actual, bytes);
    if (memcmp(actual, expected, bytes)) {
      int j = 0;
      p96UnlockBitMap(bm, lock);
      while (actual[j] == expected[j]) ++j;
      fprintf(stderr, "Mismatch x=%d y=%d byte=%d expected=%02x got=%02x\n",
              j / bpp, y, j % bpp, expected[j], actual[j]);
      return 0;
    }
  }
  p96UnlockBitMap(bm, lock);

  hz = ReadEClock(&start);
  for (i = 0; i < reps; ++i)
    BltBitMap(bm, sx, sy, bm, tx, ty, w, h, 0xc0, 0xff, NULL);
  WaitBlit();
  ReadEClock(&end);
  /* A batch takes less than one wrap of the low E-clock word. */
  printf("%lu,%lu,%d,%d,%d,%d,%d,%d,%lu,%lu\n", depth, format,
         (int)ri.BytesPerRow, w, h, dx, dy, reps, hz, end.ev_lo - start.ev_lo);
  return 1;
}

static int benchmark(struct BitMap *bm)
{
  static const struct { int w, h, step, reps; } sizes[] = {
    {64, 40, 16, 64}, {640, 480, 16, 8}, {1200, 900, 64, 4},
    {WIDTH, 900, 64, 4}
  };
  static const int directions[][2] = {
    {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, -1}
  };
  ULONG depth = p96GetBitMapAttr(bm, P96BMA_DEPTH);
  ULONG format = p96GetBitMapAttr(bm, P96BMA_RGBFORMAT);
  int bpp = p96GetBitMapAttr(bm, P96BMA_BYTESPERPIXEL);
  ULONG seed = 1;
  unsigned i, j, k;

  if (bpp != 1 && bpp != 2 && bpp != 4) {
    fprintf(stderr, "Unsupported bitmap format %lu\n", format);
    return 0;
  }
  for (i = 0; i < sizeof(pattern); ++i) {
    seed = seed * 1664525UL + 1013904223UL;
    pattern[i] = seed >> 24;
  }
  puts("depth,rgbformat,pitch,w,h,dx,dy,reps,hz,ticks");
  for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
    for (j = 0; j < 2; ++j) {
      int step = j ? sizes[i].step : 1;
      for (k = 0; k < sizeof(directions) / sizeof(directions[0]); ++k) {
        int dx = directions[k][0] * step, dy = directions[k][1] * step;
        if (sizes[i].w == WIDTH && dx) continue;
        if (!run_case(bm, bpp, sizes[i].w, sizes[i].h, dx, dy,
                      sizes[i].reps, depth, format)) {
          fprintf(stderr, "Failed w=%d h=%d dx=%d dy=%d\n",
                  sizes[i].w, sizes[i].h, dx, dy);
          return 0;
        }
      }
    }
  }
  return 1;
}

int main(int argc, char **argv)
{
  struct timerequest timer = {0};
  struct Screen *wb, *screen = NULL;
  struct BitMap *bm = NULL;
  ULONG depth = 0, format = RGBFB_NONE;
  int rc = 20;

  if (argc == 2) {
    if (!strcmp(argv[1], "8")) { depth = 8; format = RGBFB_CLUT; }
    if (!strcmp(argv[1], "15")) { depth = 15; format = RGBFB_R5G5B5; }
    if (!strcmp(argv[1], "16")) { depth = 16; format = RGBFB_R5G6B5; }
    if (!strcmp(argv[1], "32")) { depth = 32; format = RGBFB_B8G8R8A8; }
  }
  if (argc > 1 && !depth) {
    fprintf(stderr, "Usage: scroll_amiga [8|15|16|32]\n");
    return rc;
  }
  P96Base = OpenLibrary((CONST_STRPTR)"Picasso96API.library", 2);
  if (!P96Base) {
    fprintf(stderr, "Cannot open Picasso96API.library v2\n");
    return rc;
  }
  wb = LockPubScreen((CONST_STRPTR)"Workbench");
  if (wb) {
    struct BitMap *friend = wb->RastPort.BitMap;
    if (p96GetBitMapAttr(friend, P96BMA_ISP96)) {
      ULONG wb_format = p96GetBitMapAttr(friend, P96BMA_RGBFORMAT);
      if (!depth) {
        depth = p96GetBitMapAttr(friend, P96BMA_DEPTH);
        format = wb_format;
      }
      if (format == wb_format)
        bm = p96AllocBitMap(WIDTH, HEIGHT, depth, BMF_DISPLAYABLE | BMF_CLEAR,
                            friend, format);
    }
    UnlockPubScreen(NULL, wb);
    /* Without a friend in the requested format P96 may give us Fast RAM. */
    if (!bm && depth) {
      ULONG id = p96BestModeIDTags(P96BIDTAG_NominalWidth, WIDTH,
          P96BIDTAG_NominalHeight, 1024, P96BIDTAG_Depth, depth,
          P96BIDTAG_FormatsAllowed, 1UL << format, TAG_DONE);
      if (id != (ULONG)INVALID_ID)
        screen = p96OpenScreenTags(P96SA_DisplayID, id, P96SA_Depth, depth,
            P96SA_Quiet, TRUE, P96SA_ShowTitle, FALSE, TAG_DONE);
      if (screen)
        bm = p96AllocBitMap(WIDTH, HEIGHT, depth, BMF_DISPLAYABLE | BMF_CLEAR,
                            screen->RastPort.BitMap, format);
    }
  }
  if (!bm || p96GetBitMapAttr(bm, P96BMA_RGBFORMAT) != format) {
    fprintf(stderr, "Need a P96 Workbench and a displayable bitmap in the requested format\n");
  } else if (OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_MICROHZ,
                        (struct IORequest *)&timer, 0)) {
    fprintf(stderr, "Cannot open timer.device\n");
  } else {
    TimerBase = timer.tr_node.io_Device;
    WaitBlit();
    if (benchmark(bm)) rc = 0;
    CloseDevice((struct IORequest *)&timer);
  }
  if (bm) p96FreeBitMap(bm);
  if (screen) p96CloseScreen(screen);
  CloseLibrary(P96Base);
  return rc;
}
