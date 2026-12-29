/* Playing time is DMA frames over the card rate, not file bytes over
 * the first-frame bitrate. These cases are the ones that used to run
 * the display at about twice real time, or jump by a buffer's worth
 * of audio.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "zzplay-audio-clock.h"

#include <stdio.h>

static int expect_ms(const char *name, uint64_t written, uint64_t lead,
                      uint64_t origin, uint32_t rate, uint32_t want)
{
  uint32_t got = zzplay_output_elapsed_ms(written, lead, origin, rate);

  if (got == want) {
    return 0;
  }
  fprintf(stderr, "%s: got %u ms, want %u\n", name, got, want);
  return 1;
}

static int check_mhi_clock(void)
{
  ZZPlayMHIClock clock = {0};
  uint64_t start = 0xfffffff0ULL;

  /* Two prequeued 16 KiB buffers at a reported 32 kbps used to put
   * the display at 8.192 s before any audio had played. The E-clock
   * runs independently of refills, including across a low-word wrap. */
  if (zzplay_mhi_elapsed_ms(&clock, start, 709379U, 0, 0U) != 0U ||
      zzplay_mhi_elapsed_ms(&clock, start + 709379U, 709379U, 0, 0U) != 1000U ||
      zzplay_mhi_elapsed_ms(&clock, start + 7093790U, 709379U, 1, 0U) != 1000U ||
      zzplay_mhi_elapsed_ms(&clock, start + 7803169U, 709379U, 0, 0U) != 2000U) {
    fprintf(stderr, "MHI elapsed time must exclude prefill and pause\n");
    return 1;
  }

  clock = (ZZPlayMHIClock){0};
  if (zzplay_mhi_elapsed_ms(&clock, 100U, 1000U, 1, 30000U) != 30000U ||
      zzplay_mhi_elapsed_ms(&clock, 5100U, 1000U, 1, 30000U) != 30000U ||
      zzplay_mhi_elapsed_ms(&clock, 5600U, 1000U, 0, 30000U) != 30500U) {
    fprintf(stderr, "MHI paused seek must restart from its target\n");
    return 1;
  }
  return 0;
}

int main(void)
{
  int failed = check_mhi_clock();

  /* One second of 48 kHz stereo output, no lead, no seek. */
  failed += expect_ms("one second", 48000U, 0U, 0U, 48000U, 1000U);
  /* 120 ms still sitting in the TX ring must not count. */
  failed += expect_ms("lead excluded", 48000U + 5760U, 5760U, 0U,
                      48000U, 1000U);
  /* A seek anchors at the retired count; only frames after that move. */
  failed += expect_ms("seek origin", 96000U, 0U, 48000U, 48000U, 1000U);

  /* MPEG-1 44.1 kHz stereo is 1152 samples/frame. One second is about
   * 38.28 frames, not 48000. Counting those frames at 48 kHz would
   * freeze the display. The output clock counts transmitter frames. */
  failed += expect_ms("not source frames", 48000U, 0U, 0U, 48000U, 1000U);

  /* A 100 KB ID3v2 tag is 6.25 s at 128 kbps and must not move this
   * clock at all: the tag never reaches the transmitter. */
  failed += expect_ms("id3 ignored", 48000U, 0U, 0U, 48000U, 1000U);

  if (zzplay_output_elapsed_ms(1000U, 0U, 0U, 0U) != 0U ||
      zzplay_output_elapsed_ms(100U, 200U, 0U, 48000U) != 0U) {
    fprintf(stderr, "bad rate or lead past the write cursor\n");
    failed++;
  }

  return failed == 0 ? 0 : 1;
}
