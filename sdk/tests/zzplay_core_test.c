/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "../tools/zzplay/zzplay-controls.h"
#include "../tools/zzplay/zzplay-core.h"
#include "../tools/zzplay/zzplay-options.h"
#include "../tools/zzplay/zzplay-sync.h"

#include <stddef.h>
#include <stdint.h>

struct ReleaseLog {
  ZZPlayResource entries[ZZPLAY_RESOURCE_COUNT];
  unsigned count;
};

struct FailingReleaseLog {
  struct ReleaseLog releases;
  int fail_once;
};

static int record_release(void *user, ZZPlayResource resource)
{
  struct ReleaseLog *log = (struct ReleaseLog *)user;

  if (!log || log->count >= ZZPLAY_RESOURCE_COUNT) {
    return -1;
  }
  log->entries[log->count++] = resource;
  return 0;
}

static int fail_once_release(void *user, ZZPlayResource resource)
{
  struct FailingReleaseLog *log =
      (struct FailingReleaseLog *)user;

  if (log->fail_once) {
    log->fail_once = 0;
    return 17;
  }
  return record_release(&log->releases, resource);
}

static int check_options(void)
{
  char *fps_argv[] = {
    (char *)"zzplay", (char *)"--fps", (char *)"movie.mpg"
  };
  char *benchmark_argv[] = {
    (char *)"zzplay", (char *)"--benchmark", (char *)"movie.mpg"
  };
  char *help_argv[] = {
    (char *)"zzplay", (char *)"--help"
  };
  char *audio_argv[] = {
    (char *)"zzplay", (char *)"--audio=ahi", (char *)"movie.mpg"
  };
  char *loop_argv[] = {
    (char *)"zzplay", (char *)"--loop", (char *)"movie.mpg"
  };
  char *loops_argv[] = {
    (char *)"zzplay", (char *)"--loop=20", (char *)"movie.mpg"
  };
  char *zero_loops_argv[] = {
    (char *)"zzplay", (char *)"--loop=0", (char *)"movie.mpg"
  };
  char *bad_loops_argv[] = {
    (char *)"zzplay", (char *)"--loop=many", (char *)"movie.mpg"
  };
  char *extra_argv[] = {
    (char *)"zzplay", (char *)"one.mpg", (char *)"two.mpg"
  };
  char *missing_argv[] = {
    (char *)"zzplay"
  };
  ZZPlayOptions options;

  if (zzplay_options_parse_cli(3, fps_argv, &options) !=
          ZZPLAY_OPTIONS_OK ||
      !options.show_fps || options.uncapped ||
      options.audio_backend != ZZPLAY_AUDIO_AUTO ||
      options.path_count != 1U || options.paths[0] != fps_argv[2]) {
    return 0;
  }
  if (zzplay_options_parse_cli(3, benchmark_argv, &options) !=
          ZZPLAY_OPTIONS_OK ||
      !options.show_fps || !options.uncapped ||
      options.audio_backend != ZZPLAY_AUDIO_NONE ||
      options.path_count != 1U || options.paths[0] != benchmark_argv[2]) {
    return 0;
  }
  if (zzplay_options_parse_cli(3, audio_argv, &options) !=
          ZZPLAY_OPTIONS_OK ||
      options.audio_backend != ZZPLAY_AUDIO_AHI ||
      options.path_count != 1U || options.paths[0] != audio_argv[2]) {
    return 0;
  }
  if (zzplay_options_parse_cli(3, loop_argv, &options) !=
          ZZPLAY_OPTIONS_OK ||
      options.loop_mode != ZZPLAY_LOOP_FOREVER ||
      options.loop_count != 0U ||
      options.path_count != 1U || options.paths[0] != loop_argv[2]) {
    return 0;
  }
  if (zzplay_options_parse_cli(3, loops_argv, &options) !=
          ZZPLAY_OPTIONS_OK ||
      options.loop_mode != ZZPLAY_LOOP_FINITE ||
      options.loop_count != 20U ||
      options.path_count != 1U || options.paths[0] != loops_argv[2]) {
    return 0;
  }
  if (zzplay_options_parse_cli(2, help_argv, &options) !=
      ZZPLAY_OPTIONS_HELP) {
    return 0;
  }
  if (zzplay_options_parse_cli(3, extra_argv, &options) !=
          ZZPLAY_OPTIONS_OK ||
      options.path_count != 2U ||
      zzplay_options_parse_cli(1, missing_argv, &options) !=
          ZZPLAY_OPTIONS_OK ||
      options.path_count != 0U) {
    return 0;
  }
  if (zzplay_options_parse_cli(3, zero_loops_argv, &options) !=
          ZZPLAY_OPTIONS_ERROR ||
      zzplay_options_parse_cli(3, bad_loops_argv, &options) !=
          ZZPLAY_OPTIONS_ERROR) {
    return 0;
  }
  return 1;
}

static int check_terminal_states(void)
{
  ZZPlayCore core;

  zzplay_core_init(&core);
  if (core.state != ZZPLAY_STATE_PREPARING ||
      zzplay_core_is_terminal(&core)) {
    return 0;
  }
  if (!zzplay_core_start(&core) ||
      core.state != ZZPLAY_STATE_PLAYING) {
    return 0;
  }
  zzplay_core_stop(&core, ZZPLAY_STOP_CTRL_C);
  if (core.state != ZZPLAY_STATE_STOPPED ||
      core.stop_reason != ZZPLAY_STOP_CTRL_C ||
      !zzplay_core_is_terminal(&core)) {
    return 0;
  }

  zzplay_core_init(&core);
  if (!zzplay_core_start(&core)) {
    return 0;
  }
  zzplay_core_stop(&core, ZZPLAY_STOP_WINDOW_CLOSE);
  if (core.state != ZZPLAY_STATE_STOPPED ||
      core.stop_reason != ZZPLAY_STOP_WINDOW_CLOSE) {
    return 0;
  }

  zzplay_core_init(&core);
  if (!zzplay_core_start(&core)) {
    return 0;
  }
  zzplay_core_stop(&core, ZZPLAY_STOP_EOF);
  if (core.state != ZZPLAY_STATE_STOPPED ||
      core.stop_reason != ZZPLAY_STOP_EOF) {
    return 0;
  }

  zzplay_core_init(&core);
  zzplay_core_fail(&core, ZZPLAY_FAILURE_ALLOCATION, 17);
  if (core.state != ZZPLAY_STATE_ERROR ||
      core.failure != ZZPLAY_FAILURE_ALLOCATION ||
      core.status != 17 ||
      !zzplay_core_is_terminal(&core)) {
    return 0;
  }
  return 1;
}

static int check_extended_lifecycle(void)
{
  ZZPlayCore core;

  zzplay_core_init(&core);
  if (!zzplay_core_begin_prebuffer(&core) ||
      core.state != ZZPLAY_STATE_PREBUFFERING ||
      !zzplay_core_start(&core) ||
      !zzplay_core_pause(&core) ||
      core.state != ZZPLAY_STATE_PAUSED ||
      !zzplay_core_resume(&core) ||
      !zzplay_core_begin_drain(&core) ||
      core.state != ZZPLAY_STATE_DRAINING ||
      !zzplay_core_begin_loop(&core) ||
      !zzplay_core_restart_loop(&core) ||
      core.state != ZZPLAY_STATE_PREBUFFERING) {
    return 0;
  }
  return 1;
}

static uint32_t pace(ZZPlayFramePacer *pacer, uint64_t now_us,
                     uint32_t period_us)
{
  uint32_t wait_us = zzplay_pacer_wait_us(pacer, now_us, period_us);

  zzplay_pacer_shown(pacer, period_us);
  return wait_us;
}

static int check_controls_and_sync(void)
{
  if (zzplay_control_action(0, 0, 0) != ZZPLAY_CONTROL_NONE ||
      zzplay_control_action(0, 0, 1) !=
          ZZPLAY_CONTROL_TOGGLE_PAUSE ||
      zzplay_control_action(0, 1, 1) !=
          ZZPLAY_CONTROL_STOP_WINDOW ||
      zzplay_control_action(1, 1, 1) !=
          ZZPLAY_CONTROL_STOP_CTRL_C ||
      zzplay_control_stop_reason_from_action(
          ZZPLAY_CONTROL_TOGGLE_PAUSE) != ZZPLAY_STOP_NONE ||
      zzplay_control_stop_reason_from_action(
          ZZPLAY_CONTROL_STOP_CTRL_C) != ZZPLAY_STOP_CTRL_C ||
      zzplay_control_stop_reason_from_action(
          ZZPLAY_CONTROL_STOP_WINDOW) !=
          ZZPLAY_STOP_WINDOW_CLOSE) {
    return 0;
  }
  if (zzplay_frame_period_us(25000U) != 40000U ||
      zzplay_frame_period_us(0U) != 0U) {
    return 0;
  }
  {
    ZZPlayFramePacer pacer = {0};
    const uint64_t start = UINT64_C(5000000000);
    uint64_t now = start;
    uint32_t i;

    /* 12 ms of work per frame: 25 fps still takes 40 ms a frame. */
    for (i = 0U; i <= 300U; i++) {
      now += zzplay_pacer_wait_us(&pacer, now, 40000U);
      if (now != start + (uint64_t)i * 40000U) {
        return 0;
      }
      /* The card is busy: the same frame is tried again 2 ms later. */
      now += 2000U;
      if (zzplay_pacer_wait_us(&pacer, now, 40000U) != 0U) {
        return 0;
      }
      zzplay_pacer_shown(&pacer, 40000U);
      now += 10000U;
    }
    /* One slow frame catches up instead of delaying all the later ones. */
    now += 60000U;
    if (pace(&pacer, now, 40000U) != 0U ||
        pace(&pacer, now, 40000U) != 8000U) {
      return 0;
    }
    /* A pause starts again from now: no burst of late frames. */
    now += 5000000U;
    if (pace(&pacer, now, 40000U) != 0U ||
        pace(&pacer, now, 40000U) != 40000U) {
      return 0;
    }
    /* The system clock set back an hour must not stop playback. */
    now -= UINT64_C(3600000000);
    if (pace(&pacer, now, 40000U) != 0U ||
        pace(&pacer, now, 40000U) != 40000U) {
      return 0;
    }
    /* No frame rate: no waiting. */
    pacer.due_us = 0U;
    if (pace(&pacer, now, 0U) != 0U ||
        pace(&pacer, now + 5000U, 0U) != 0U) {
      return 0;
    }
  }
  return 1;
}

static int check_cleanup(void)
{
  ZZPlayCore core;
  struct ReleaseLog log;
  struct FailingReleaseLog failing;
  unsigned acquired;

  for (acquired = 0U; acquired <= ZZPLAY_RESOURCE_COUNT; acquired++) {
    unsigned i;

    zzplay_core_init(&core);
    log.count = 0U;
    for (i = 0U; i < acquired; i++) {
      if (!zzplay_resource_acquire(&core.resources,
                                   (ZZPlayResource)i)) {
        return 0;
      }
    }
    if (acquired != ZZPLAY_RESOURCE_COUNT) {
      zzplay_core_fail(&core, ZZPLAY_FAILURE_ALLOCATION, 20);
    }
    if (acquired > 2U) {
      if (zzplay_resource_release(
              &core.resources, ZZPLAY_RESOURCE_P96_LIBRARY,
              record_release, &log) != 0 ||
          log.count != 1U ||
          log.entries[0] != ZZPLAY_RESOURCE_P96_LIBRARY ||
          zzplay_resource_is_acquired(
              &core.resources, ZZPLAY_RESOURCE_P96_LIBRARY) ||
          zzplay_resource_release(
              &core.resources, ZZPLAY_RESOURCE_P96_LIBRARY,
              record_release, &log) != 0 ||
          log.count != 1U) {
        return 0;
      }
    }
    if (zzplay_resources_release_all(&core.resources,
                                     record_release, &log) != 0 ||
        log.count != acquired) {
      return 0;
    }
    {
      int resource_index;
      int targeted = acquired > 2U;

      i = targeted ? 1U : 0U;
      for (resource_index = (int)acquired - 1;
           resource_index >= 0; resource_index--) {
        ZZPlayResource expected =
            (ZZPlayResource)resource_index;

        if (targeted &&
            expected == ZZPLAY_RESOURCE_P96_LIBRARY) {
          continue;
        }
        if (log.entries[i++] != expected) {
          return 0;
        }
      }
    }
    if (zzplay_resources_release_all(&core.resources,
                                     record_release, &log) != 0 ||
        log.count != acquired) {
      return 0;
    }
  }
  zzplay_core_init(&core);
  failing.releases.count = 0U;
  failing.fail_once = 1;
  if (!zzplay_resource_acquire(
          &core.resources, ZZPLAY_RESOURCE_AUDIO_SINK) ||
      zzplay_resource_release(
          &core.resources, ZZPLAY_RESOURCE_AUDIO_SINK,
          fail_once_release, &failing) != 17 ||
      !zzplay_resource_is_acquired(
          &core.resources, ZZPLAY_RESOURCE_AUDIO_SINK) ||
      zzplay_resource_release(
          &core.resources, ZZPLAY_RESOURCE_AUDIO_SINK,
          fail_once_release, &failing) != 0 ||
      zzplay_resource_is_acquired(
          &core.resources, ZZPLAY_RESOURCE_AUDIO_SINK) ||
      failing.releases.count != 1U ||
      failing.releases.entries[0] != ZZPLAY_RESOURCE_AUDIO_SINK) {
    return 0;
  }
  return 1;
}

int main(void)
{
  if (!check_options()) {
    return 1;
  }
  if (!check_terminal_states()) {
    return 2;
  }
  if (!check_controls_and_sync()) {
    return 3;
  }
  if (!check_cleanup()) {
    return 4;
  }
  if (!check_extended_lifecycle()) {
    return 5;
  }
  return 0;
}
