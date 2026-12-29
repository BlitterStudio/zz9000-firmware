/*
 * An MPEG film from a media session into MiniGL textures: what each step
 * takes on the card, and whether the picture on the screen is right.
 *
 * A session decodes the film into a shared RGB565 buffer. The program passes
 * pointers into that buffer to glTexSubImage2D, so the pixels stay on the
 * card, and draws the picture from a grid of 256x256 textures on a 640x480
 * screen. With COPY it takes the slot over the bus instead, for comparison.
 * OVERLAY draws moving translucent sprites before the swap. At the end the
 * last picture is drawn both ways and read back without the sprites first.
 *
 * README.md in this directory has the options and explains the output.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k-mediaout-logic.h"
#include "zz9k/caps.h"
#include "zz9k/host.h"
#include "zz9k/request.h"

#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/rdargs.h>
#include <exec/memory.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/minigl.h>
#include <proto/timer.h>
#include <stdlib.h>

#ifndef GL_UNSIGNED_SHORT_5_6_5
#define GL_UNSIGNED_SHORT_5_6_5 0x8363
#endif
#ifndef GL_GENERATE_MIPMAP
#define GL_GENERATE_MIPMAP 0x8191
#endif

#define SCREEN_W 640
#define SCREEN_H 480
#define SCREEN_BYTES ((unsigned long)SCREEN_W * SCREEN_H * 3)
#define TILE 256
#define MAX_TILES 16
#define CHUNK_BYTES 32768U
#define WAIT_US 2000000UL
#define DEFAULT_COUNT 150
#define FRAME_US 40000UL /* 25 pictures a second */
#define OVERLAY_SPRITES 24
#define SPRITE_TEX 32

/* Return codes: 0 all well, 5 the pictures or GL are wrong, 10 this system
 * cannot run it, 20 a failure on the way. */

struct Device *TimerBase;
static struct timerequest timer_request;
static unsigned long timer_rate;

static ZZ9KContext *ctx;
static ZZ9KSharedBuffer pictures, input;
static ZZ9KMediaOutPlan plan;
static ZZ9KMediaSessionMainResult result;
static uint32_t session;

static FILE *film;
static uint8_t film_head[16384];
static uint32_t chunk_offset, chunk_length;
static int film_ended, eof_sent;

static int in_sequence, use_copy, use_overlay, use_prefetch, stopped;
static unsigned long prefetched, deferred;
static unsigned long slow_pictures, first_us, last_us;
static GLuint sprite;
static GLuint textures[MAX_TILES];
static int tiles_x, tiles_y;
static uint8_t *fast_picture;

enum { FEED, DECODE, WAIT, COLOURS, COPY, UPDATE, DRAW, WHOLE, STEPS };
static struct {
  const char *name;
  unsigned long count, sum, most;
} steps[STEPS] = {
  { "read + send film", 0, 0, 0 },  { "decode call", 0, 0, 0 },
  { "wait for picture", 0, 0, 0 },  { "card: colours", 0, 0, 0 },
  { "copy to fast RAM", 0, 0, 0 },  { "texture updates", 0, 0, 0 },
  { "draw + swap", 0, 0, 0 },       { "whole picture", 0, 0, 0 }
};

/* The C library must not end the program on Ctrl-C: the session and the
 * buffers would stay on the card. stop_wanted() looks for it. */
void __chkabort(void) {}

static int stop_wanted(void)
{
  if (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) {
    stopped = 1;
  }
  return stopped;
}

/* Microseconds; only differences mean something. */
static unsigned long now_us(void)
{
  struct EClockVal v;

  ReadEClock(&v);
  return (unsigned long)((((uint64_t)v.ev_hi << 32) | v.ev_lo) * 1000000ULL /
                         timer_rate);
}

static void add_step(int step, unsigned long us)
{
  steps[step].count++;
  steps[step].sum += us;
  if (us > steps[step].most) {
    steps[step].most = us;
  }
}

static int failed(const char *what, int status)
{
  if (status == ZZ9K_STATUS_CANCELLED) { /* zz9k_host.c took the Ctrl-C */
    stopped = 1;
    printf("*** Break during %s\n", what);
    return 1;
  }
  printf("%s failed: %s (%d)\n", what, zz9k_status_name(status), status);
  return 1;
}

/* On a speculative write, leave any unaccepted bytes for the next call.
 * Waiting on a full input queue would keep DECODE from draining it. */
static int feed_film(int ahead)
{
  ZZ9KMediaSessionWriteDesc write;
  unsigned long begun = now_us(), since;
  int status;

  if (chunk_offset >= chunk_length && !film_ended) {
    chunk_length =
        (uint32_t)fread((void *)input.data, 1, CHUNK_BYTES, film);
    chunk_offset = 0;
    if (chunk_length == 0) {
      film_ended = 1;
      if (ferror(film)) {
        printf("reading the film failed\n");
        return 1;
      }
    }
  }
  memset(&write, 0, sizeof(write));
  write.session = session;
  write.src_handle = input.handle;
  write.src_offset = chunk_offset;
  write.src_length = chunk_length - chunk_offset;
  if (write.src_length == 0) {
    write.flags = ZZ9K_MEDIA_SESSION_WRITE_EOF;
  }
  since = now_us();
  do {
    status = zz9k_media_session_write(ctx, &write, &result);
  } while (status == ZZ9K_STATUS_BUSY && !ahead && now_us() - since < WAIT_US);
  if (ahead && status == ZZ9K_STATUS_BUSY) {
    deferred++;
    add_step(FEED, now_us() - begun);
    return 0;
  }
  if (status != ZZ9K_STATUS_OK) {
    return failed("write", status);
  }
  if (ahead) {
    prefetched++;
  }
  if (write.src_length == 0) {
    eof_sent = 1;
  } else if (result.bytes_written == 0) {
    printf("write: the card asks for input and takes none\n");
    return 1;
  }
  chunk_offset += result.bytes_written;
  add_step(FEED, now_us() - begun);
  return 0;
}

/* Decodes a picture and starts its conversion into *slot.
 * 0 = done, -1 = the film is over, 1 = an error. */
static int next_picture(int *slot)
{
  unsigned long begun, spent = 0;
  int status;

  for (;;) {
    begun = now_us();
    do {
      status = zz9k_media_session_decode(ctx, session, 0, &result);
    } while (status == ZZ9K_STATUS_BUSY && now_us() - begun < WAIT_US);
    spent += now_us() - begun;
    if (status != ZZ9K_STATUS_OK) {
      return failed("decode", status);
    }
    if ((result.flags & ZZ9K_MEDIA_SESSION_RESULT_DONE) != 0 ||
        result.state == ZZ9K_MEDIA_SESSION_STATE_DONE) {
      return -1;
    }
    if ((result.flags & ZZ9K_MEDIA_SESSION_RESULT_FRAME_HELD) != 0) {
      break;
    }
    if ((result.flags & ZZ9K_MEDIA_SESSION_RESULT_NEED_INPUT) != 0) {
      if (eof_sent) {
        return -1;
      }
      if (feed_film(0) != 0) {
        return 1;
      }
    }
    if (stop_wanted()) {
      return -1;
    }
  }
  begun = now_us();
  do {
    status = zz9k_media_session_present(ctx, session, 0, &result);
  } while (status == ZZ9K_STATUS_BUSY && now_us() - begun < WAIT_US);
  if (status != ZZ9K_STATUS_OK) {
    return failed("present", status);
  }
  add_step(DECODE, spent + now_us() - begun);
  *slot = (result.flags & ZZ9K_MEDIA_SESSION_RESULT_OUTPUT_SLOT1) != 0;
  return 0;
}

/* Waits until the picture is complete in its slot. 0 = it is. */
static int finish_picture(int slot)
{
  ZZ9KMediaSessionStatusResult page;
  unsigned long begun = now_us();
  int status;

  do {
    status = zz9k_media_session_status(ctx, session, ZZ9K_MEDIA_STATUS_OUTPUT,
                                       0, &page);
    if (status != ZZ9K_STATUS_OK) {
      return failed("status", status);
    }
    if (page.state == ZZ9K_MEDIA_SESSION_STATE_ERROR) {
      printf("picture conversion failed\n");
      return 1;
    }
    if (now_us() - begun > WAIT_US) {
      printf("a picture was not complete after 2 s\n");
      return 1;
    }
  } while ((page.flags & ZZ9K_MEDIA_OUTPUT_STATUS_PENDING) != 0);
  if (!(page.flags & ZZ9K_MEDIA_OUTPUT_STATUS_COMPLETE) ||
      ((page.flags & ZZ9K_MEDIA_OUTPUT_STATUS_SLOT1) != 0) != slot) {
    printf("no completed picture in slot %d after PRESENT\n", slot);
    return 1;
  }
  add_step(WAIT, now_us() - begun);
  add_step(COLOURS, page.value[2]);
  return 0;
}

static const uint8_t *slot_data(int slot)
{
  return (const uint8_t *)pictures.data + (slot ? plan.slot_stride : 0);
}

static int tile_size(uint32_t whole, int index)
{
  int left = (int)whole - index * TILE;

  return left > TILE ? TILE : left;
}

static void update_textures(const uint8_t *picture)
{
  int x, y;

  glPixelStorei(GL_UNPACK_ROW_LENGTH, plan.pitch / 2);
  for (y = 0; y < tiles_y; y++) {
    for (x = 0; x < tiles_x; x++) {
      glBindTexture(GL_TEXTURE_2D, textures[y * tiles_x + x]);
      glPixelStorei(GL_UNPACK_SKIP_PIXELS, x * TILE);
      glPixelStorei(GL_UNPACK_SKIP_ROWS, y * TILE);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tile_size(plan.width, x),
                      tile_size(plan.height, y), GL_RGB,
                      GL_UNSIGNED_SHORT_5_6_5, picture);
    }
  }
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
}

/* The picture over the whole screen. */
static void draw_picture(void)
{
  float scale_x = (float)SCREEN_W / plan.width;
  float scale_y = (float)SCREEN_H / plan.height;
  int x, y;

  for (y = 0; y < tiles_y; y++) {
    for (x = 0; x < tiles_x; x++) {
      int w = tile_size(plan.width, x), h = tile_size(plan.height, y);
      float left = x * TILE * scale_x, top = y * TILE * scale_y;
      float right = left + w * scale_x, bottom = top + h * scale_y;
      float u = (float)w / TILE, v = (float)h / TILE;

      glBindTexture(GL_TEXTURE_2D, textures[y * tiles_x + x]);
      glBegin(GL_QUADS);
      glTexCoord2f(0, 0);
      glVertex3f(left, top, 0);
      glTexCoord2f(u, 0);
      glVertex3f(right, top, 0);
      glTexCoord2f(u, v);
      glVertex3f(right, bottom, 0);
      glTexCoord2f(0, v);
      glVertex3f(left, bottom, 0);
      glEnd();
    }
  }
}

/* One shared RGBA texture. Double the texels on screen with nearest sampling. */
static void make_sprite(void)
{
  uint8_t pixels[SPRITE_TEX][SPRITE_TEX][4] = { 0 };
  int x, y;

  for (y = 0; y < SPRITE_TEX; y++) {
    for (x = 0; x < SPRITE_TEX; x++) {
      int dx = 2 * x + 1 - SPRITE_TEX, dy = 2 * y + 1 - SPRITE_TEX;
      int r2 = dx * dx + dy * dy;
      uint8_t *p = pixels[y][x];

      if (r2 < 24 * 24) {
        p[1] = p[2] = 255; /* translucent cyan */
        p[3] = 128;
      } else if (r2 < 30 * 30) {
        memset(p, 255, 4); /* opaque white rim */
      }
    }
  }
  glGenTextures(1, &sprite);
  glBindTexture(GL_TEXTURE_2D, sprite);
  glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_FALSE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SPRITE_TEX, SPRITE_TEX, 0, GL_RGBA,
               GL_UNSIGNED_BYTE, pixels);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
}

/* Stagger the motion within six columns and four rows. No sprites overlap. */
static void sprite_position(int i, unsigned long frame, int *x, int *y)
{
  int phase = (frame + i * 7) & 63;

  *x = 12 + (i % 6) * 104 + abs(phase - 32);
  *y = 12 + (i / 6) * 120 + abs(((phase + 16) & 63) - 32);
}

static void draw_overlay(unsigned long frame)
{
  int i, x, y;

  glEnable(GL_BLEND);
  glBindTexture(GL_TEXTURE_2D, sprite);
  glBegin(GL_QUADS);
  for (i = 0; i < OVERLAY_SPRITES; i++) {
    sprite_position(i, frame, &x, &y);
    glTexCoord2f(0, 0);
    glVertex3f(x, y, 0);
    glTexCoord2f(1, 0);
    glVertex3f(x + 64, y, 0);
    glTexCoord2f(1, 1);
    glVertex3f(x + 64, y + 64, 0);
    glTexCoord2f(0, 1);
    glVertex3f(x, y + 64, 0);
  }
  glEnd();
  glDisable(GL_BLEND);
}

/* Measure from one swap to the next, including startup on the first picture
 * and the final wait for the renderer on the last. */
static unsigned long show_picture(const uint8_t *picture, unsigned long since,
                                  int final)
{
  unsigned long begun = now_us(), after;

  if (use_copy) {
    CopyMem((APTR)picture, fast_picture, plan.picture_bytes);
    after = now_us();
    add_step(COPY, after - begun);
    begun = after;
    picture = fast_picture;
  }
  update_textures(picture);
  if (in_sequence) {
    glFinish();
  }
  after = now_us();
  add_step(UPDATE, after - begun);
  begun = after;
  draw_picture();
  if (use_overlay) {
    draw_overlay(steps[WHOLE].count);
  }
  mglSwitchDisplay();
  if (in_sequence || final) {
    glFinish();
  }
  after = now_us();
  add_step(DRAW, after - begun);
  last_us = after - since;
  if (!steps[WHOLE].count) {
    first_us = last_us;
  }
  slow_pictures += last_us > FRAME_US;
  add_step(WHOLE, last_us);
  return after;
}

static int make_textures(void)
{
  void *black = AllocVec(TILE * TILE * 2, MEMF_ANY | MEMF_CLEAR);
  int i;

  if (!black) {
    return 0;
  }
  glGenTextures(tiles_x * tiles_y, textures);
  for (i = 0; i < tiles_x * tiles_y; i++) {
    glBindTexture(GL_TEXTURE_2D, textures[i]);
    /* On by default, and with it the card takes the slower path. */
    glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_FALSE);
    /* Linear filtering would blend partial tiles with their black padding. */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, TILE, TILE, 0, GL_RGB,
                 GL_UNSIGNED_SHORT_5_6_5, black);
  }
  FreeVec(black);
  return 1;
}

static void read_screen(uint8_t *to, int overlay)
{
  glClear(GL_COLOR_BUFFER_BIT);
  draw_picture();
  if (overlay) {
    draw_overlay(steps[WHOLE].count - 1);
  }
  glFinish();
  glReadPixels(0, 0, SCREEN_W, SCREEN_H, GL_RGB, GL_UNSIGNED_BYTE, to);
}

static unsigned long different_bytes(const uint8_t *a, const uint8_t *b)
{
  unsigned long i, n = 0;

  for (i = 0; i < SCREEN_BYTES; i++) {
    n += a[i] != b[i];
  }
  return n;
}

/* Compare the last composite with the same film pixels, without relying on
 * two identical draws to detect a missing blend. Readback starts at the bottom. */
static int check_overlay(const uint8_t *plain, uint8_t *mixed)
{
  int i, x, y, c;

  read_screen(mixed, 1);
  for (i = 0; i < OVERLAY_SPRITES; i++) {
    sprite_position(i, steps[WHOLE].count - 1, &x, &y);
    for (c = 0; c < 3; c++) {
      int corner = ((SCREEN_H - 1 - y) * SCREEN_W + x) * 3 + c;
      int centre = corner + (32 - 32 * SCREEN_W) * 3;
      int rim = centre + 26 * 3;
      int expected = (plain[centre] + (c == 0 ? 0 : 255)) / 2;

      /* Allow RGB565 quantisation and rounding of the texture alpha. */
      if (abs(mixed[centre] - expected) > 16 || mixed[rim] < 247 ||
          abs(mixed[corner] - plain[corner]) > 8) {
        printf("check: sprite %d channel %d: centre %d (expected %d), "
               "rim %d, corner %d (film %d)\n", i, c, mixed[centre],
               expected, mixed[rim], mixed[corner], plain[corner]);
        return 0;
      }
    }
  }
  printf("check: %d sprites, centres, rims and corners match\n", OVERLAY_SPRITES);
  return 1;
}

/* Draws one slot from card memory and from fast RAM. Black textures in
 * between are the control: a comparison that cannot fail proves nothing.
 * 1 = right, 0 = wrong, -1 = not done. */
static int check_picture(const uint8_t *picture)
{
  uint8_t *card = AllocVec(SCREEN_BYTES * 3, MEMF_ANY | MEMF_CLEAR);
  uint8_t *black, *bus;
  unsigned long wrong, control;
  int overlay_ok;

  if (!card) {
    printf("check: not done, no memory\n");
    return -1;
  }
  black = card + SCREEN_BYTES;
  bus = black + SCREEN_BYTES;
  /* The textures still hold the last frame. Start both uploads from black
   * so a skipped upload cannot pass by reusing the previous picture. */
  memset(fast_picture, 0, plan.picture_bytes);
  update_textures(fast_picture);
  read_screen(black, 0);
  /* The unused third readback is still zero from MEMF_CLEAR. */
  if (memcmp(black, bus, SCREEN_BYTES) != 0) {
    printf("check: could not set the black control before the card upload\n");
    FreeVec(card);
    return -1;
  }
  update_textures(picture);
  read_screen(card, 0);
  update_textures(fast_picture);
  read_screen(bus, 0);
  if (memcmp(black, bus, SCREEN_BYTES) != 0) {
    printf("check: could not restore black before the Fast RAM upload\n");
    FreeVec(card);
    return -1;
  }
  CopyMem((APTR)picture, fast_picture, plan.picture_bytes);
  update_textures(fast_picture);
  read_screen(bus, 0);
  wrong = different_bytes(card, bus);
  control = different_bytes(card, black);
  printf("check: from card memory and over the bus, %lu of %lu bytes differ "
         "(control, black textures: %lu)\n", wrong, SCREEN_BYTES, control);
  overlay_ok = !use_overlay || check_overlay(bus, black);
  FreeVec(card);
  if (control == 0) {
    printf("check: the card upload did not change the black control\n");
    return -1;
  }
  return wrong == 0 && overlay_ok;
}

static int open_session(const ZZ9KMediaOutMpegInfo *info)
{
  ZZ9KMediaSessionBeginDesc begin;
  ZZ9KMediaSessionOutputDesc output;
  int status;

  memset(&begin, 0, sizeof(begin));
  begin.video_codec = info->video_codec;
  begin.container = ZZ9K_VIDEO_CONTAINER_MPEG_PS;
  begin.width = info->width;
  begin.height = info->height;
  begin.output_format = ZZ9K_VIDEO_OUTPUT_SHARED_BUFFER;
  memset(&result, 0, sizeof(result));
  status = zz9k_media_session_begin(ctx, &begin, &result);
  session = result.session;
  if (status != ZZ9K_STATUS_OK) {
    failed("begin", status);
    return 0;
  }
  memset(&output, 0, sizeof(output));
  output.session = session;
  output.buffer_handle = pictures.handle;
  output.slot_stride = plan.slot_stride;
  output.width = plan.width;
  output.height = plan.height;
  output.format = plan.format;
  output.pitch = plan.pitch;
  output.flags = plan.flags;
  status = zz9k_media_session_output(ctx, &output, &result);
  if (status != ZZ9K_STATUS_OK) {
    failed("output configuration", status);
    return 0;
  }
  return 1;
}

static int alloc_buffer(ZZ9KSharedBuffer *buffer, uint32_t bytes,
                        const char *what)
{
  int status = zz9k_alloc_shared(ctx, bytes, 16, 0, buffer);

  if (status != ZZ9K_STATUS_OK) {
    failed(what, status);
    return 0;
  }
  if (!buffer->data) {
    printf("%s: the Amiga cannot see this memory (Zorro II?)\n", what);
    return 0;
  }
  return 1;
}

static void print_steps(unsigned long shown, unsigned long run_us,
                        const ZZ9KMediaOutMpegInfo *info)
{
  unsigned long tenths =
      run_us ? (unsigned long)((uint64_t)shown * 10000000ULL / run_us) : 0;
  int i;

  printf("%s, %s%s, %lux%lu -> %lux%lu: %lu pictures, %lu.%lu a second\n",
         use_copy ? "over the bus" : "from card memory",
         in_sequence ? "one step after the other" : "overlapped",
         use_overlay ? ", OVERLAY" : "",
         (unsigned long)info->width, (unsigned long)info->height,
         (unsigned long)plan.width, (unsigned long)plan.height, shown,
         tenths / 10, tenths % 10);
  printf("25 fps: %lu of %lu intervals over %lu us (first %lu, last %lu us)\n",
         slow_pictures, shown, FRAME_US, first_us, last_us);
  if (use_prefetch) {
    printf("PREFETCH: %lu ahead, %lu busy, %lu on demand\n",
           prefetched, deferred, steps[FEED].count - prefetched - deferred);
  }
  for (i = 0; i < STEPS; i++) {
    if (steps[i].count) {
      printf("  %-17s %5lu x, average %6lu us, most %6lu us\n", steps[i].name,
             steps[i].count, steps[i].sum / steps[i].count, steps[i].most);
    }
  }
}

/* Plays the film; the slot of the last picture in *last, -1 = none.
 * 0 = an error. */
static int play(uint32_t count, const ZZ9KMediaOutMpegInfo *info, int *last)
{
  unsigned long since = now_us();
  unsigned long decoded = 0, next_feed = 0;
  int slot = 0, status;

  *last = -1;
  while (decoded < count && !stop_wanted()) {
    status = next_picture(&slot);
    if (status > 0) {
      return 0;
    }
    if (status < 0) {
      break;
    }
    decoded++;
    if (in_sequence && finish_picture(slot) != 0) {
      return 0;
    }
    /* Leave the second half of a 25 fps interval for input and drawing.
     * Space out speculative writes so short pictures don't flood the FIFO. */
    if (use_prefetch && !eof_sent && decoded < count && decoded >= next_feed &&
        now_us() - since < FRAME_US / 2) {
      if (feed_film(1) != 0) {
        return 0;
      }
      next_feed = decoded + 2;
    }
    if (in_sequence) {
      since = show_picture(slot_data(slot), since, 0);
    } else {
      /* Show the previous picture while the card converts the new one. */
      if (*last >= 0) {
        since = show_picture(slot_data(*last), since, 0);
      }
      if (finish_picture(slot) != 0) {
        return 0;
      }
    }
    *last = slot;
  }
  if (!in_sequence && *last >= 0) {
    show_picture(slot_data(*last), since, 1);
  }
  if (stopped) {
    printf("*** Break\n");
  }
  if (steps[WHOLE].count == 0) {
    printf("no picture was shown\n");
    return stopped;
  }
  print_steps(steps[WHOLE].count, steps[WHOLE].sum, info);
  return 1;
}

static int close_session(void)
{
  int status, error = 0;

  if (session) {
    unsigned long begun = now_us();
    do {
      status = zz9k_media_session_close(ctx, session, 0, &result);
    } while (status == ZZ9K_STATUS_BUSY && now_us() - begun < WAIT_US);
    if (status != ZZ9K_STATUS_OK) {
      /* The card may still write to these buffers. */
      failed("closing the session", status);
      printf("its buffers stay allocated on the card\n");
      return 1;
    }
  }
  if (pictures.length) {
    status = zz9k_free_shared(ctx, pictures.handle);
    if (status != ZZ9K_STATUS_OK) {
      error = failed("freeing the picture buffer", status);
    }
  }
  if (input.length) {
    status = zz9k_free_shared(ctx, input.handle);
    if (status != ZZ9K_STATUS_OK) {
      error = failed("freeing the input buffer", status);
    }
  }
  return error;
}

static int run(ZZ9KMediaOutOptions *options)
{
  ZZ9KMediaOutMpegInfo info;
  ZZ9KServiceInfo video;
  GLenum error;
  uint32_t head_bytes;
  int gl_open = 0, context_open = 0;
  int status, last, picture_right, rc = 20;

  head_bytes = (uint32_t)fread(film_head, 1, sizeof(film_head), film);
  if (!zz9k_mediaout_is_program_stream(film_head, head_bytes) ||
      !zz9k_mediaout_mpeg_info(film_head, head_bytes, &info)) {
    printf("%s is not an MPEG-1 or MPEG-2 program stream\n", options->path);
    return 10;
  }
  rewind(film);
  status = zz9k_mediaout_plan(options, info.width, info.height, &plan);
  if (status != ZZ9K_STATUS_OK) {
    failed("this output size", status);
    return 10;
  }
  tiles_x = (int)(plan.width + TILE - 1) / TILE;
  tiles_y = (int)(plan.height + TILE - 1) / TILE;
  if (tiles_x * tiles_y > MAX_TILES) {
    printf("%lux%lu needs more than %d textures\n", (unsigned long)plan.width,
           (unsigned long)plan.height, MAX_TILES);
    return 10;
  }

  status = zz9k_open(&ctx);
  if (status != ZZ9K_STATUS_OK) {
    failed("opening the card", status);
    return 10;
  }
  status = zz9k_query_service(ctx, ZZ9K_SERVICE_VIDEO, &video);
  if (status != ZZ9K_STATUS_OK || !zz9k_video_shared_output_available(&video)) {
    printf("this firmware has no media sessions with shared-buffer output\n");
    rc = 10;
    goto done;
  }
  if (!alloc_buffer(&pictures, plan.buffer_bytes, "picture buffer") ||
      !alloc_buffer(&input, CHUNK_BYTES, "input buffer")) {
    rc = 10;
    goto done;
  }
  fast_picture = AllocVec(plan.picture_bytes, MEMF_FAST);
  if (!fast_picture) {
    printf("not enough Fast RAM for a picture\n");
    rc = 10;
    goto done;
  }
  if (!open_session(&info)) {
    goto done;
  }

  if (!MiniGLOpen()) {
    printf("minigl.library does not open\n");
    rc = 10;
    goto done;
  }
  gl_open = 1;
  if (!mglCreateContext(0, 0, SCREEN_W, SCREEN_H)) {
    printf("no MiniGL context for a %dx%d screen\n", SCREEN_W, SCREEN_H);
    rc = 10;
    goto done;
  }
  context_open = 1;
  mglEnableSync(GL_FALSE);
  printf("minigl.library %d.%d, %s\n", (int)MiniGLBase->lib_Version,
         (int)MiniGLBase->lib_Revision, (const char *)glGetString(GL_RENDERER));
  glViewport(0, 0, SCREEN_W, SCREEN_H);
  glMatrixMode(GL_PROJECTION);
  glLoadIdentity();
  glOrtho(0, SCREEN_W, SCREEN_H, 0, -1, 1);
  glMatrixMode(GL_MODELVIEW);
  glLoadIdentity();
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_DITHER);
  glEnable(GL_TEXTURE_2D);
  glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  if (!make_textures()) {
    printf("no memory\n");
    goto done;
  }

  if (use_overlay) {
    make_sprite();
  }
  glFinish(); /* Keep texture setup out of both timings. */
  if (!play(options->count, &info, &last)) {
    goto done;
  }
  picture_right = last >= 0 ? check_picture(slot_data(last)) : -1;
  error = glGetError();
  if (error != GL_NO_ERROR) {
    printf("GL error 0x%lx\n", (unsigned long)error);
  }
  rc = picture_right != 1 || error != GL_NO_ERROR ? 5 : 0;

done:
  if (context_open) {
    if (sprite) {
      glDeleteTextures(1, &sprite);
    }
    glDeleteTextures(tiles_x * tiles_y, textures);
    mglDeleteContext();
  }
  if (gl_open) {
    MiniGLClose();
  }
  if (close_session()) {
    rc = 20;
  }
  zz9k_close(ctx);
  FreeVec(fast_picture);
  return rc;
}

int main(void)
{
  static ZZ9KMediaOutOptions options;
  LONG args[7] = { 0 };
  struct RDArgs *rdargs;
  struct EClockVal clock;
  int rc = 20;

  rdargs = ReadArgs(
      (CONST_STRPTR)"FILE/A,COPY/S,SEQ/S,COUNT/K/N,SIZE/K,OVERLAY/S,PREFETCH/S",
      args, NULL);
  if (!rdargs) {
    PrintFault(IoErr(), (CONST_STRPTR)"zz9k-media-gl");
    return 20;
  }
  options.path = (const char *)args[0];
  options.format = ZZ9K_SURFACE_FORMAT_RGB565;
  options.count = DEFAULT_COUNT;
  use_copy = args[1] != 0;
  in_sequence = args[2] != 0;
  use_overlay = args[5] != 0;
  use_prefetch = args[6] != 0;
  if (args[3] && *(LONG *)args[3] > 0) {
    options.count = (uint32_t)*(LONG *)args[3];
  }
  if (args[4] && !zz9k_mediaout_parse_size((const char *)args[4],
                                           &options.width, &options.height)) {
    printf("SIZE is WIDTHxHEIGHT, for example 512x288\n");
  } else if (OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_VBLANK,
                        (struct IORequest *)&timer_request, 0) != 0) {
    printf("timer.device does not open\n");
  } else {
    TimerBase = timer_request.tr_node.io_Device;
    timer_rate = ReadEClock(&clock);
    film = fopen(options.path, "rb");
    if (film) {
      rc = run(&options);
      fclose(film);
    } else {
      printf("cannot open %s\n", options.path);
    }
    CloseDevice((struct IORequest *)&timer_request);
  }
  FreeArgs(rdargs);
  return rc;
}
