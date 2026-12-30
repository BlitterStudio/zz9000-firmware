/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Drive the production watch, loader and scene machine with the existing
 * codec control-port model and recording scene setters. */
#define main loader_tests
#include "audio_adau_load_test.c"
#undef main
#define main scene_tests
#include "audio_scene_test.c"
#undef main
#include "audio_dsp_watch.h"
#include "hdmi.h"
#include "xtime_l.h"

uint64_t bench_clock;
static unsigned probes, reset_count, rearmed;
static int present, running, reset_low, muted;

int audio_codec_present(void) { return present; }
void audio_set_codec_present(int value) { present = value; }
int audio_adau_core_running(void)
{
	CHECK(!reset_low && !chip.bulk);
	probes++;
	return running;
}
void audio_dsp_reset_line(int asserted)
{
	CHECK(muted);
	reset_low = asserted;
	if (asserted) {
		reset_count++;
		memset(chip.mem, 0, sizeof(chip.mem));
	}
}
void hdmi_audio_codec_ready(int ready)
{
	CHECK(!ready);
	muted = 1;
}
int hdmi_audio_rearm_step(void)
{
	int a, b;
	CHECK(muted && !reset_low && present && audio_scene_reload_claimed());
	CHECK(stored(CORE_CONTROL) == ZZ_AUDIO_CODEC_CORE_RUNNING);
	CHECK(last_write(WRITE_VOLPAN_SIDE1, &a, &b) && a != 0);
	if (++rearmed < 2)
		return 0;
	muted = 0;
	return 1;
}

/* A register-service opportunity separates each call, including fallback
 * and retries. No poll may do two image transfers, drain the scene, or
 * keep the I2C controller at the bulk rate during scene traffic. */
static void tick(unsigned ms)
{
	unsigned before = chip.transfers + probes + write_count + rearmed;

	bench_clock += ms;
	audio_dsp_watch_poll();
	CHECK(chip.transfers + probes + write_count + rearmed - before <= 1);
	CHECK(!chip.bulk || (audio_scene_reload_claimed() && muted));
}

static void pulse_and_start(void)
{
	unsigned transfers = chip.transfers;
	CHECK(reset_low && muted && audio_scene_reload_claimed());
	tick(0);
	CHECK(reset_low);
	tick(1);
	CHECK(!reset_low);
	tick(24);
	CHECK(chip.transfers == transfers);
	tick(1);
	tick(0);
	CHECK(chip.transfers == transfers);
	tick(0);
	CHECK(chip.transfers == transfers + 1);
}

static void complete(void)
{
	for (unsigned n = 0; n < 8000 && audio_scene_reload_claimed(); ++n)
		tick(0);
	CHECK(!muted && !reset_low && !audio_scene_reload_claimed());
	CHECK(present && !chip.bulk && chip.released_muted);
	check_program_ram();
}

static void test_lost_program(void)
{
	audio_scene_init();
	audio_dsp_watch_start(0);
	tick(1000);
	CHECK(!probes); /* no card at boot */
	present = 1;
	tick(0);
	running = 1;
	tick(0);
	CHECK(probes == 2 && !reset_count && !audio_scene_reload_claimed());
	running = 0;
	tick(999);
	CHECK(probes == 2);
	CHECK(audio_scene_select(1) == 0);
	tick(1);
	CHECK(probes == 2); /* a commit owns the chip */
	pump_scene();
	clear_writes();
	tick(0);
	CHECK(probes == 3 && !reset_count);
	tick(0);
	CHECK(probes == 4 && !reset_count && audio_scene_reload_claimed());
	tick(0);
	pulse_and_start();
	chip.corrupt_addr = 36;
	chip.corrupt_reads = 1;
	complete();
	CHECK(!chip.corrupt_reads && chip.single_ram_writes >= 1024);
	CHECK(reset_count == 1 && rearmed == 2);
}

static void test_failures(void)
{
	unsigned before = probes;
	chip_reset();
	clear_writes();
	rearmed = 0;
	/* A failed warm restore needs a retry even with a running core. */
	running = 1;
	audio_dsp_watch_start(1);
	CHECK(audio_scene_reload_claimed());
	tick(999);
	CHECK(!reset_low);
	tick(1);
	chip.fail_writes = 1;
	for (unsigned i = 0; i < 6; ++i) {
		unsigned delay = i < 5 ? (2000U << i) : 32000U;
		pulse_and_start();
		CHECK(!present && reset_low && muted && !rearmed);
		unsigned resets = reset_count;
		tick(delay - 1);
		CHECK(reset_count == resets && audio_scene_reload_claimed());
		tick(1);
		CHECK(reset_count == resets + 1);
	}
	chip.fail_writes = 0;
	pulse_and_start();
	fail_sep_substep = 3;
	for (unsigned n = 0; n < 2000 && !reset_low; ++n)
		tick(0);
	CHECK(reset_low && muted && !rearmed && fail_sep_substep == -1);
	CHECK(audio_scene_reload_claimed() && !chip.bulk);
	tick(32000);
	pulse_and_start();
	complete();
	CHECK(probes == before);
	tick(999);
	CHECK(probes == before);
	tick(1);
	CHECK(probes == before + 1);
}

static void test_reset_interrupts_load(void)
{
	audio_dsp_watch_start(1);
	tick(1000);
	pulse_and_start();
	for (unsigned n = 0; n < 100 && !chip.bulk; ++n)
		tick(0);
	CHECK(chip.bulk && audio_dsp_watch_cancel());
	CHECK(!chip.bulk && !audio_scene_reload_claimed());
	unsigned transfers = chip.transfers;
	audio_dsp_watch_start(0);
	tick(1000);
	CHECK(chip.transfers == transfers && !audio_dsp_watch_cancel());
}

int main(void)
{
	test_lost_program();
	test_failures();
	test_reset_interrupts_load();
	puts("audio_dsp_watch_test: all tests passed");
	return 0;
}
