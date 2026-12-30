/*
 * Host tests for the ZZ9000AX audio control plane arbiter
 * (audio_scene.c): authority gate over the legacy register path, gain
 * staging against the enforced saturation boundary, boot/warm-reset
 * apply order, and the trim lifecycle (plan U2).
 *
 * audio_scene.c is linked without ax.c: this harness provides the
 * ax.h DSP setters as recording stubs (link-time seam), so every
 * master-chain write the arbiter issues is observable, in order --
 * the dispatcher-coverage contract that nothing bypasses the arbiter.
 */

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_scene.h"
#include "ax.h"
#include "limiter_stub.h"
#include "sdk_mailbox.h"

/* ---- recording stubs for the ax.h DSP setters ---- */

#include "dsp_write_mock.h"

/* ---- commit-machine drain (the firmware main loop polls) ---- */

/* audio_scene.c runs its commit as an incremental machine: the
 * dispatch entry points start it and return before any I2C, and the
 * main loop advances it one setter call per pass. Tests drain it
 * synchronously to its terminal state before asserting on the write
 * log. */
static void pump_scene(void)
{
	int guard = 0;

	while (audio_scene_poll() && ++guard < 1000)
		;
}

/* The firmware's recovery loop after it has reloaded the DSP: one
 * replay step per main-loop pass until the terminal outcome. */
static int replay_scene(void)
{
	int guard = 0;
	int rc;

	audio_scene_reload_begin();
	while ((rc = audio_scene_reload_step()) == 0 && ++guard < 1000)
		;
	return rc;
}

static int reload_scene(void)
{
	int rc;

	if (audio_scene_reload_claim() != 0)
		return -2;
	rc = replay_scene();
	audio_scene_reload_release();
	return rc;
}



int audio_adau_set_lpf_params(int f0)
{
	record_write(WRITE_LPF, f0, 0);
	return fail_next_write ? -1 : 0;
}
static int fail_lpf_substep = -1;

int audio_adau_lpf_substep(int f0, int substep)
{
	record_write(WRITE_LPF_SUB, f0, substep);
	if (substep == fail_lpf_substep) {
		fail_lpf_substep = -1;
		return -1;
	}
	if (fail_next_write)
		return -1;
	return substep == 10 ? 1 : 0;
}


int audio_adau_set_mixer_vol(int vol1, int vol2)
{
	record_write(WRITE_MIXER, vol1, vol2);
	return fail_next_write ? -1 : 0;
}

int audio_adau_set_prefactor(int pre)
{
	record_write(WRITE_PREF, pre, 0);
	return fail_next_write ? -1 : 0;
}

/* Mid-sequence failure seam: fail the EQ write for this band (the
 * commit-failure tests), on top of the shared first-write seam. */
static int fail_eq_band = -1;

int audio_adau_set_eq_gain(int band, int gain)
{
	record_write(WRITE_EQ, band, gain);
	if (band == fail_eq_band) {
		fail_eq_band = -1;
		return -1;
	}
	return fail_next_write ? -1 : 0;
}

/* Restore-write failure seam: fails the vol_pan writes that bring
 * the output back up (vol != 0) while letting the fade through. */
static int fail_volpan_restore;

int audio_adau_set_vol_pan(int vol, int pan)
{
	record_write(WRITE_VOLPAN, vol, pan);
	if (fail_volpan_restore && vol != 0)
		return -1;
	return fail_next_write ? -1 : 0;
}

int audio_adau_set_vol_pan_side(int side, int vol, int pan)
{
	record_write(WRITE_VOLPAN_SIDE0 + side, vol, pan);
	if (fail_volpan_restore && vol != 0)
		return -1;
	return fail_next_write ? -1 : 0;
}

int audio_adau_eq_substep(int band, int gain, int substep)
{
	(void)gain;
	/* Records each of the 11 substeps as an EQ write so ordering
	 * assertions see the fan-out; completes at substep 10. Honors
	 * the fail_eq_band seam (at substep 0) and fail_next_write. */
	record_write(WRITE_EQ_SUB, band, substep);
	if (band == fail_eq_band) {
		fail_eq_band = -1;
		return -1;
	}
	if (substep < 10)
		return fail_next_write ? -1 : 0;
	return 1;
}

__attribute__((unused)) int audio_adau_safe_mixer_leg(int leg, int value,
	int substep)
{
	record_write(WRITE_MIXER_P + leg, value, 0);
	if (substep == 2)
		return audio_adau_safeload_latch_result(
			fail_next_write ? -1 : 0);
	return 0;
}

__attribute__((unused)) int audio_adau_safe_vol_pan_side(int side, int vol,
	int pan, int substep)
{
	int write_status = 0;

	record_write(WRITE_VOLPAN_SIDE0 + side, vol, pan);
	if (substep == 2) {
		if (fail_volpan_restore && vol != 0)
			write_status = -1;
		else if (fail_next_write)
			write_status = -1;
		return audio_adau_safeload_latch_result(write_status);
	}
	return 0;
}

__attribute__((unused)) int audio_adau_safe_prefactor(int pre, int substep)
{
	record_write(WRITE_PREF, pre, 0);
	if (substep == 4)
		return audio_adau_safeload_latch_result(
			fail_next_write ? -1 : 0);
	return 0;
}


int audio_adau_set_mixer_leg(int leg, int value)
{
	record_write(WRITE_MIXER_P + leg, value, 0);
	return fail_next_write ? -1 : 0;
}

int audio_adau_set_separation(int percent)
{
	record_write(WRITE_SEP, percent, 0);
	return fail_next_write ? -1 : 0;
}

/* One-shot failure seam: fails the group at this safeload substep, after
 * the earlier substeps already staged slots. */
static int fail_sep_substep = -1;

int audio_adau_separation_substep(int percent, int substep)
{
	record_write(WRITE_SEP_SUB, percent, substep);
	if (substep == fail_sep_substep) {
		fail_sep_substep = -1;
		return -1;
	}
	return substep == 8 ? 1 : 0;
}

/* ---- assertions (audio_convert_test convention) ---- */

static int failures;

static void check(int ok, const char *name, const char *detail)
{
	if (!ok) {
		failures++;
		printf("FAILED: %s (%s)\n", name, detail ? detail : "");
	}
}

static const char *fmt(const char *format, ...)
{
	static char buffer[160];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	return buffer;
}

static int near(double actual, double expected)
{
	double scale = expected < 1.0 ? 1.0 : expected;
	return fabs(actual - expected) <= 1.0e-6 * scale;
}

#define DB12_TO_LIN(db) pow(10.0, (db) / 20.0)

static void unity_scene(struct audio_scene_def *def)
{
	int i;
	memset(def, 0, sizeof(*def));
	def->lpf_hz = 23900;
	for (i = 0; i < AUDIO_SCENE_EQ_BANDS; i++)
		def->eq[i] = 50;
	def->prefactor = 50;
	def->volume = 100;
	def->pan = 50;
}

/* Historical weight-1 ceiling and 128/64 mixer. Tests that compose
 * against that pair install it explicitly; the production fallback
 * (48/80 ceilings, 36/72 mixer) is covered by audio_config_test.c.
 * Call after audio_scene_init(), before the scenario under test. */
static void install_legacy_mixer(void)
{
	check(audio_scene_set_calibration(256, 256) == 0,
		"legacy ceiling installed", NULL);
	pump_scene();
	check(audio_scene_set_baseline(128, 64) == 0,
		"legacy baseline installed", NULL);
	pump_scene();
}

/*
 * Authority gate, exact dispatcher coverage over every AP_* index.
 * Master-chain params 9-22 are structurally rejected on the register
 * path -- a register write is never issued by the scene module. The
 * upload path closes once the control plane holds authority. Runs
 * first, against the pre-init module state.
 */
static void test_gate_before_init(void)
{
	uint32_t p;

	check(audio_scene_authority_active() == 0,
		"authority inactive before init", NULL);
	for (p = 0; p < ZZ_NUM_AUDIO_PARAMS; p++) {
		int expect = (p >= AP_DSP_SET_LOWPASS) &&
			(p <= AP_DSP_SET_STEREO_VOLUME);
		check(audio_scene_register_write_blocked(p) == expect,
			"pre-init gate rejects master chain only",
			fmt("param %lu blocked=%d expected=%d",
				(unsigned long)p,
				audio_scene_register_write_blocked(p),
				expect));
	}
	check(audio_scene_register_write_blocked(AP_DSP_UPLOAD) == 0,
		"upload open before authority claimed", NULL);
}

static void test_gate_after_init(void)
{
	uint32_t p;

	audio_scene_init();
	check(audio_scene_authority_active() == 1,
		"authority active after init", NULL);
	check(audio_scene_register_write_blocked(AP_DSP_UPLOAD) == 1,
		"upload rejected while authority active", NULL);
	check(audio_scene_register_write_blocked(AP_TX_BUF_OFFS_LO) == 0,
		"tx buffer offset stays on legacy path", NULL);
	check(audio_scene_register_write_blocked(AP_RX_BUF_OFFS_LO) == 0,
		"rx buffer offset stays on legacy path", NULL);
	check(audio_scene_register_write_blocked(AP_DSP_PROG_OFFS_LO) == 0,
		"dsp program offset stays on legacy path", NULL);
	check(audio_scene_register_write_blocked(AP_DSP_PARAM_OFFS_LO) == 0,
		"dsp param offset stays on legacy path", NULL);
	for (p = AP_DSP_SET_LOWPASS; p <= AP_DSP_SET_STEREO_VOLUME; p++) {
		check(audio_scene_register_write_blocked(p) == 1,
			"post-init gate rejects every master-chain index",
			fmt("param %lu", (unsigned long)p));
	}
}

/*
 * The accepted path: for every rejected register index, the scene
 * module produces the corresponding verified DSP write. Apply order
 * is the KTD7 commit sequence (U4): fade vol/pan to zero, LPF, EQ
 * bands 0..9, prefactor, staged mixer legs, volume restore.
 */
static void test_accepted_paths_route_through_scene(void)
{
	struct audio_scene_def def;
	int i;
	int kind = 0, a = 0, b = 0;
	int ok;

	unity_scene(&def);
	def.lpf_hz = 20000;
	for (i = 0; i < AUDIO_SCENE_EQ_BANDS; i++)
		def.eq[i] = (uint8_t)(30 + 2 * i); /* 30..48, no boost */
	def.prefactor = 50;
	def.volume = 90;
	def.pan = 30;

	audio_scene_init();
	install_legacy_mixer();
	clear_writes();
	check(audio_scene_write(6, &def) == 0, "scene write slot 6", NULL);
	check(write_count == 0, "write to inactive slot touches no DSP",
		fmt("writes=%d", write_count));

	/* AP_DSP_SET_LOWPASS (9) */
	check(audio_scene_select(6) == 0, "scene select applies", NULL);
	pump_scene();
	ok = log_at(0, &kind, &a, &b) && kind == WRITE_VOLPAN &&
		a == 0 && b == 30;
	check(ok, "commit fades output to zero first",
		fmt("kind=%d vol=%d pan=%d", kind, a, b));
	ok = log_at(1, &kind, &a, &b) && kind == WRITE_LPF && a == 20000;
	check(ok, "commit writes LPF (AP_DSP_SET_LOWPASS)",
		fmt("kind=%d f0=%d", kind, a));
	/* AP_DSP_SET_EQ_BAND1..10 (12..21) */
	for (i = 0; i < AUDIO_SCENE_EQ_BANDS; i++) {
		ok = log_at(2 + i, &kind, &a, &b) && kind == WRITE_EQ &&
			a == i && b == 30 + 2 * i;
		check(ok, "commit writes EQ bands in order",
			fmt("entry %d kind=%d band=%d gain=%d", 2 + i, kind,
				a, b));
	}
	/* AP_DSP_SET_PREFACTOR (11) */
	ok = log_at(12, &kind, &a, &b) && kind == WRITE_PREF && a == 50;
	check(ok, "commit writes prefactor (AP_DSP_SET_PREFACTOR)",
		fmt("kind=%d pre=%d", kind, a));
	/* AP_DSP_SET_VOLUMES (10): staged baseline mixer legs */
	ok = log_at(13, &kind, &a, &b) && kind == WRITE_MIXER &&
		a == 128 && b == 64;
	check(ok, "commit stages mixer legs (AP_DSP_SET_VOLUMES)",
		fmt("kind=%d v1=%d v2=%d", kind, a, b));
	/* Stereo separation crossfeed (SepMix group): after the mixer. */
	ok = log_at(14, &kind, &a, &b) && kind == WRITE_SEP &&
		a == AUDIO_SCENE_DEFAULT_SEPARATION;
	check(ok, "commit writes the stereo separation after the mixer",
		fmt("kind=%d percent=%d", kind, a));
	/* AP_DSP_SET_STEREO_VOLUME (22): the fade's restore */
	ok = log_at(15, &kind, &a, &b) && kind == WRITE_VOLPAN &&
		a == 90 && b == 30;
	check(ok, "commit restores output volume/pan last "
		"(AP_DSP_SET_STEREO_VOLUME)",
		fmt("kind=%d vol=%d pan=%d", kind, a, b));
	check(write_count == 16,
		"commit is exactly 16 ordered writes "
		"(fade, params, separation, restore)",
		fmt("writes=%d", write_count));
	check(audio_scene_gain_reduction_events() == 0,
		"within-boundary apply emits no event", NULL);

	/* Invalid slots are refused without touching the DSP. */
	clear_writes();
	check(audio_scene_select(AUDIO_SCENE_COUNT) == -1,
		"select rejects out-of-range slot", NULL);
	check(audio_scene_write(AUDIO_SCENE_COUNT, &def) == -1,
		"write rejects out-of-range slot", NULL);
	check(audio_scene_get(AUDIO_SCENE_COUNT) == NULL,
		"get rejects out-of-range slot", NULL);
	def.eq[0] = 101;
	check(audio_scene_write(1, &def) == -1,
		"write rejects out-of-range EQ gain", NULL);
	def.eq[0] = 50;
	def.volume = 101;
	check(audio_scene_write(1, &def) == -1,
		"write rejects out-of-range volume", NULL);
	def.volume = 100;
	def.lpf_hz = 24000;
	check(audio_scene_write(1, &def) == -1,
		"write rejects out-of-range LPF", NULL);
	check(write_count == 0, "rejected writes touch no DSP state",
		fmt("writes=%d", write_count));

	/* A verified-write failure aborts the machine asynchronously: the
	 * dispatch still returns immediately and issues no I2C itself. */
	unity_scene(&def);
	fail_next_write = 1;
	check(audio_scene_write(4, &def) == 0,
		"write to inactive slot needs no DSP", NULL);
	check(audio_scene_select(4) == 0,
		"select dispatch returns immediately", NULL);
	check(write_count == 0,
		"failing commit issues no writes before poll",
		fmt("writes=%d", write_count));
	pump_scene();
	fail_next_write = 0;
	check(audio_scene_active_index() == 4,
		"failed commit keeps the slot active for retry", NULL);
	check(last_write(WRITE_VOLPAN, &a, &b) && a == 100 && b == 50,
		"aborted machine best-effort restores the output volume",
		fmt("vol=%d pan=%d", a, b));
	clear_writes();
	check(audio_scene_select(4) == 0, "retry accepted", NULL);
	pump_scene();
	check(write_count == 16,
		"retry applies the full 16-write sequence",
		fmt("writes=%d", write_count));
}

/*
 * Default baseline summed (128+64 = 192) against the enforced
 * boundary (192) with a unity scene: exactly at the boundary passes
 * without clamp or event.
 */
static void test_staging_at_boundary(void)
{
	int a = -1, b = -1;

	audio_scene_init();
	check(audio_scene_set_calibration(128, 128) == 0,
		"weight-1 calibration accepted", NULL);
	pump_scene();
	check(audio_scene_set_baseline(128, 128) == 0,
		"at-boundary baseline accepted", NULL);
	pump_scene();
	clear_writes();
	check(audio_scene_select(0) == 0, "apply default scene", NULL);
	pump_scene();
	check(last_write(WRITE_MIXER, &a, &b) && a == 128 && b == 128,
		"at-boundary composition passes at full legs",
		fmt("v1=%d v2=%d", a, b));
	check(audio_scene_gain_reduction_events() == 0,
		"at-boundary composition emits no event", NULL);
}

static void test_staging_one_step_over(void)
{
	struct audio_scene_trim_result result;
	const struct audio_scene_gain_event *event;
	int a = -1, b = -1;

	audio_scene_init();
	check(audio_scene_set_calibration(128, 128) == 0,
		"weight-1 calibration accepted", NULL);
	pump_scene();
	check(audio_scene_set_baseline(128, 128) == 0,
		"at-boundary baseline accepted", NULL);
	pump_scene();
	audio_scene_select(0);
	pump_scene();
	clear_writes();
	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, 1, 0,
			&result) == 0, "trim submit accepted for processing",
		NULL);
	check(result.bounded == 1, "one-step-over trim is bounded", NULL);
	check(result.mixer_paula == 128 && result.mixer_ax == 128,
		"bounded trim applied legs",
		fmt("v1=%u v2=%u", result.mixer_paula, result.mixer_ax));
	check(near(result.trim_bound, 0.0),
		"bound reports zero headroom at the boundary",
		fmt("trim_bound=%.3f", result.trim_bound));
	check(last_write(WRITE_MIXER, &a, &b) && a == 128 && b == 128,
		"clamped mixer write issued",
		fmt("v1=%d v2=%d", a, b));
	check(audio_scene_gain_reduction_events() == 1,
		"exactly one gain-reduction event",
		fmt("events=%lu",
			(unsigned long)audio_scene_gain_reduction_events()));
	event = audio_scene_last_gain_reduction();
	check(event != NULL && near(event->requested, 257.0) &&
		near(event->applied, 256.0) &&
		near(event->boundary, audio_scene_enforced_boundary()),
		"event reports requested/applied/boundary",
		event ? fmt("req=%.3f applied=%.3f boundary=%.3f",
			event->requested, event->applied, event->boundary)
			: "no event");

	audio_scene_trim_release(AUDIO_SCENE_OWNER_AHI);
	check(last_write(WRITE_MIXER, &a, &b) && a == 128 && b == 128,
		"release restores neutral legs",
		fmt("v1=%d v2=%d", a, b));
	check(audio_scene_gain_reduction_events() == 1,
		"release adds no event", NULL);
}

static void test_leg_calibration_weighting(void)
{
	struct audio_scene_trim_result result;
	struct audio_scene_control_state state;

	audio_scene_init();
	audio_scene_set_baseline(0, 0);
	pump_scene();
	check(audio_scene_set_calibration(48, 80) == 0,
		"measured calibration accepted", NULL);
	pump_scene();
	audio_scene_control_state(&state);
	check(state.ceiling_paula == 48 && state.ceiling_ax == 80 &&
		state.ceiling == 160,
		"calibration state derives AX-equivalent boundary",
		fmt("p=%lu ax=%lu boundary=%lu",
			(unsigned long)state.ceiling_paula,
			(unsigned long)state.ceiling_ax,
			(unsigned long)state.ceiling));

	memset(&result, 0, sizeof(result));
	audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, 36, 0, &result);
	check(!result.bounded && result.mixer_paula == 36,
		"half Paula ceiling composes within the boundary", NULL);
	audio_scene_trim_release(AUDIO_SCENE_OWNER_AHI);

	audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, 0, 60, &result);
	check(!result.bounded && result.mixer_ax == 60,
		"three-quarter AX ceiling composes within the boundary",
		NULL);
	audio_scene_trim_release(AUDIO_SCENE_OWNER_AHI);

	audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, 48, 80, &result);
	check(!result.bounded,
		"both legs at their clean ceilings compose exactly at the boundary",
		NULL);
	audio_scene_trim_release(AUDIO_SCENE_OWNER_AHI);

	audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, 49, 80, &result);
	check(result.bounded && result.mixer_paula == 48 &&
		result.mixer_ax == 80,
		"leg past its own clean ceiling clamps to that ceiling",
		fmt("bounded=%u p=%u ax=%u", result.bounded,
			result.mixer_paula, result.mixer_ax));
	audio_scene_trim_release(AUDIO_SCENE_OWNER_AHI);

	check(audio_scene_set_calibration(0, 80) == -1 &&
		audio_scene_set_calibration(48, 4096) == -1,
		"invalid calibration rejected", NULL);
	check(audio_scene_stage_param(0,
		SDK_AUDIO_SCENE_PARAM_CALIBRATION,
		SDK_AUDIO_CALIBRATION_PACK(48, 80)) == 0,
		"calibration stages through scene-write grammar", NULL);
	check(audio_scene_stage_param(0,
		SDK_AUDIO_SCENE_PARAM_CALIBRATION,
		SDK_AUDIO_CALIBRATION_PACK(0, 80)) == -1,
		"invalid staged calibration rejected", NULL);
}

/*
 * A scene whose own master-chain level exceeds the boundary -- with
 * the installed 128/64 baseline and no requester -- clamps on apply.
 */
static void test_scene_alone_clamps(void)
{
	struct audio_scene_def def;
	const struct audio_scene_gain_event *event;
	int a = -1, b = -1;
	double boost = DB12_TO_LIN(12.0);

	unity_scene(&def);
	def.prefactor = 100; /* +12 dB */
	def.volume = 100;
	audio_scene_init();
	install_legacy_mixer();
	clear_writes();
	check(audio_scene_write(2, &def) == 0 &&
		audio_scene_select(2) == 0, "apply boosting scene", NULL);
	pump_scene();
	check(audio_scene_gain_reduction_events() == 1,
		"scene-alone clamp emits exactly one event",
		fmt("events=%lu",
			(unsigned long)audio_scene_gain_reduction_events()));
	event = audio_scene_last_gain_reduction();
	check(event != NULL &&
		near(event->requested, 192.0 * boost) &&
		event->applied <= audio_scene_enforced_boundary() &&
		near(event->boundary, audio_scene_enforced_boundary()),
		"scene-alone event within boundary",
		event ? fmt("req=%.3f applied=%.3f", event->requested,
			event->applied) : "no event");
	check(last_write(WRITE_VOLPAN, &a, &b) && a < 100 && b == 50,
		"applied output volume reduced, pan kept",
		fmt("vol=%d pan=%d", a, b));
	check(last_write(WRITE_MIXER, &a, &b) && a == 128 && b == 64,
		"baseline legs unclamped after volume reduction",
		fmt("v1=%d v2=%d", a, b));
	check(audio_scene_gain_reduction_events() == 1,
		"mixer staging after scene clamp adds no second event", NULL);
	check(audio_scene_get(2) != NULL &&
		audio_scene_get(2)->volume == 100,
		"stored scene definition unchanged by the clamp", NULL);
	/* #195: a runtime DSP reload replays this clamping scene; the
	 * replay is not a new reduction the client should see. */
	check(reload_scene() == 1 &&
		audio_scene_gain_reduction_events() == 1,
		"runtime reload replays the clamp without a new event",
		fmt("events=%lu",
			(unsigned long)audio_scene_gain_reduction_events()));
}

/*
 * Worst-case positive EQ band gain participates in staging: a boosted
 * EQ scene at otherwise-safe prefactor and volume still clamps.
 */
static void test_eq_boost_clamps(void)
{
	struct audio_scene_def def;
	int a = -1, b = -1;
	unity_scene(&def);
	def.eq[0] = 100; /* +12 dB on band 1, prefactor/volume unity */
	audio_scene_init();
	install_legacy_mixer();
	clear_writes();
	check(audio_scene_write(3, &def) == 0 &&
		audio_scene_select(3) == 0, "apply EQ-boosted scene", NULL);
	pump_scene();
	check(audio_scene_gain_reduction_events() == 1,
		"EQ-boosted scene clamps with one event",
		fmt("events=%lu",
			(unsigned long)audio_scene_gain_reduction_events()));
	check(last_write(WRITE_VOLPAN, &a, &b) && a < 100,
		"EQ boost reduces applied volume", fmt("vol=%d", a));
	check(count_writes(WRITE_EQ) == AUDIO_SCENE_EQ_BANDS &&
		last_write(WRITE_MIXER, &a, &b) && a == 128 && b == 64,
		"full EQ set committed, mixer staged",
		fmt("eq=%d v1=%d v2=%d", count_writes(WRITE_EQ), a, b));
}

/*
 * Baseline + trim composition: raising the baseline shrinks the trim
 * headroom; the same trim that was accepted becomes bounded and the
 * reported bound reflects the baseline.
 */
static void test_baseline_trim_composition(void)
{
	struct audio_scene_def def;
	struct audio_scene_trim_result result;
	const struct audio_scene_gain_event *event;
	int a = -1, b = -1;

	unity_scene(&def);
	def.volume = 50; /* scene linear gain 0.5 -> summed bound 512 */
	audio_scene_init();
	check(audio_scene_set_calibration(128, 128) == 0,
		"weight-1 calibration accepted", NULL);
	pump_scene();
	check(audio_scene_set_baseline(60, 60) == 0,
		"low baseline accepted", NULL);
	audio_scene_write(5, &def);
	audio_scene_select(5);
	pump_scene();

	memset(&result, 0, sizeof(result));
	{
		int rc = audio_scene_trim_submit(AUDIO_SCENE_OWNER_MHI, 50,
			50, &result);

		check(rc == 0 && result.bounded == 0 &&
			result.mixer_paula == 110 && result.mixer_ax == 110,
			"trim accepted at low baseline",
			fmt("rc=%d bounded=%u v1=%u v2=%u", rc,
				result.bounded, result.mixer_paula,
				result.mixer_ax));
	}
	check(near(result.trim_bound, 392.0),
		"trim headroom at low baseline",
		fmt("trim_bound=%.3f", result.trim_bound));
	audio_scene_trim_release(AUDIO_SCENE_OWNER_MHI);

	audio_scene_set_baseline(128, 128);
	pump_scene();
	check(audio_scene_baseline_paula() == 128 &&
		audio_scene_baseline_ax() == 128, "baseline stored", NULL);
	check(last_write(WRITE_MIXER_P, &a, &b) && a == 128 &&
		last_write(WRITE_MIXER_A, &a, &b) && a == 128,
		"baseline restaged without clamp (per-leg)",
		fmt("p=%d a=%d", last_write(WRITE_MIXER_P, &a, &b) ? a : -1,
			last_write(WRITE_MIXER_A, &a, &b) ? a : -1));
	check(audio_scene_gain_reduction_events() == 0,
		"baseline within boundary emits no event", NULL);

	memset(&result, 0xFF, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_MHI, 200, 200,
			&result) == 0 && result.bounded == 1 &&
		result.mixer_paula == 128 && result.mixer_ax == 128,
		"same-sized trim bounded at high baseline",
		fmt("bounded=%u v1=%u v2=%u", result.bounded,
			result.mixer_paula, result.mixer_ax));
	check(near(result.trim_bound, 256.0),
		"reported bound reflects the raised baseline",
		fmt("trim_bound=%.3f", result.trim_bound));
	check(audio_scene_gain_reduction_events() == 1,
		"baseline-shifted bound emits one event", NULL);
	event = audio_scene_last_gain_reduction();
	check(event != NULL && near(event->requested, 255.0) &&
		near(event->applied, 128.0),
		"event reports composed levels across baseline and trim",
		event ? fmt("req=%.3f applied=%.3f", event->requested,
			event->applied) : "no event");
}

/*
 * Fabric lease-gain composition (U4, R11): the requested 0..255
 * producer gain composes against the enforced ceiling under the
 * active scene, bounded and REPORTED -- never silently clamped.
 */
static void test_lease_gain_composition(void)
{
	struct audio_scene_def def;
	struct audio_scene_trim_result trim;
	struct audio_scene_lease_gain_result result;

	/* Default scene with the baseline composing exactly at the
	 * enforced boundary: unity rides exactly at it and every boost
	 * is bounded back to unity. Attenuation is always the
	 * producer's own choice. */
	audio_scene_init();
	check(audio_scene_set_calibration(128, 128) == 0,
		"weight-1 calibration accepted", NULL);
	pump_scene();
	check(audio_scene_set_baseline(128, 128) == 0,
		"at-boundary baseline accepted", NULL);
	pump_scene();
	memset(&result, 0xFF, sizeof(result));
	check(audio_scene_lease_gain_compose(128U, &result) == 0 &&
		result.applied == 128U && result.bounded == 0U &&
		near(result.gain_bound, 128.0),
		"lease gain: unity rides exactly at the boundary",
		fmt("applied=%u bounded=%u bound=%.3f", result.applied,
			result.bounded, result.gain_bound));
	check(audio_scene_lease_gain_compose(255U, &result) == 0 &&
		result.applied == 128U && result.bounded == 1U,
		"lease gain: boost bounded to unity at default scene",
		fmt("applied=%u bounded=%u", result.applied,
			result.bounded));
	check(audio_scene_lease_gain_compose(0U, &result) == 0 &&
		result.applied == 0U && result.bounded == 0U,
		"lease gain: attenuation never bounded", NULL);
	check(audio_scene_lease_gain_compose(256U, &result) == -1,
		"lease gain: out-of-range request rejected", NULL);
	check(audio_scene_lease_gain_compose(128U, NULL) == 0,
		"lease gain: NULL result tolerated", NULL);

	/* A quieter scene leaves digital boost headroom: volume 75 is
	 * 0.75 linear (exact in binary); with a low-AX baseline the
	 * AX-remainder bound opens past the full 0..255 range. */
	unity_scene(&def);
	def.volume = 75;
	audio_scene_init();
	check(audio_scene_set_calibration(192, 96) == 0,
		"half-weight calibration accepted", NULL);
	pump_scene();
	check(audio_scene_set_baseline(128, 64) == 0,
		"low-AX baseline accepted", NULL);
	pump_scene();
	audio_scene_write(5, &def);
	audio_scene_select(5);
	pump_scene();
	check(audio_scene_lease_gain_compose(255U, &result) == 0 &&
		result.applied == 255U && result.bounded == 0U &&
		near(result.gain_bound, 384.0),
		"lease gain: quiet scene grants full boost headroom",
		fmt("applied=%u bounded=%u bound=%.3f", result.applied,
			result.bounded, result.gain_bound));

	/* A trim loading the mixer consumes the headroom: Paula's leg
	 * rides at its clean ceiling with the pair still under the
	 * boundary, and the AX remainder (128 weighted units after the
	 * 128 Paula units of the 96-unit AX leg) allows exactly
	 * floor(128*128/96) = 170. */
	audio_scene_init();
	check(audio_scene_set_calibration(128, 128) == 0,
		"weight-1 calibration accepted", NULL);
	pump_scene();
	check(audio_scene_set_baseline(96, 96) == 0,
		"below-boundary baseline accepted", NULL);
	pump_scene();
	memset(&trim, 0, sizeof(trim));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, 32, 0,
			&trim) == 0 && !trim.bounded &&
		trim.mixer_paula == 128 && trim.mixer_ax == 96,
		"lease gain: loading trim accepted under the boundary",
		fmt("bounded=%u p=%u a=%u", trim.bounded, trim.mixer_paula,
			trim.mixer_ax));
	check(audio_scene_lease_gain_compose(128U, &result) == 0 &&
		result.applied == 128U && result.bounded == 0U,
		"lease gain: unity still never bounded on loaded mixer",
		fmt("applied=%u bounded=%u", result.applied,
			result.bounded));
	check(near(result.gain_bound, 128.0 * 128.0 / 96.0),
		"lease gain: loaded-mixer bound is the AX remainder",
		fmt("bound=%.3f", result.gain_bound));
	check(audio_scene_lease_gain_compose(255U, &result) == 0 &&
		result.applied == 170U && result.bounded == 1U,
		"lease gain: boost bounded to the loaded-mixer remainder",
		fmt("applied=%u bounded=%u", result.applied,
			result.bounded));
	audio_scene_trim_release(AUDIO_SCENE_OWNER_AHI);
	check(audio_scene_lease_gain_compose(255U, &result) == 0 &&
		result.applied == 213U,
		"lease gain: trim release restores the baseline composition",
		fmt("applied=%u bounded=%u", result.applied,
			result.bounded));
}

/*
 * A silent master chain (scene volume 0) skips the weighted-sum
 * bounding but not the per-leg clean-ceiling clamp: an over-ceiling
 * trim still composes at the ceilings and reports itself bounded,
 * with the event carrying the mixer-leg levels.
 */
static void test_silent_chain_leg_clamp(void)
{
	struct audio_scene_def def;
	struct audio_scene_trim_result result;
	const struct audio_scene_gain_event *event;

	unity_scene(&def);
	def.volume = 0;
	audio_scene_init();
	check(audio_scene_set_calibration(128, 128) == 0,
		"weight-1 calibration accepted", NULL);
	pump_scene();
	check(audio_scene_set_baseline(60, 60) == 0,
		"low baseline accepted", NULL);
	pump_scene();
	check(audio_scene_write(5, &def) == 0 &&
		audio_scene_select(5) == 0, "apply silent scene", NULL);
	pump_scene();

	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, 200, 200,
			&result) == 0 && result.bounded == 1 &&
		result.mixer_paula == 128 && result.mixer_ax == 128,
		"silent chain still clamps legs to their ceilings",
		fmt("bounded=%u v1=%u v2=%u", result.bounded,
			result.mixer_paula, result.mixer_ax));
	check(audio_scene_gain_reduction_events() == 1,
		"silent-chain leg clamp emits one event", NULL);
	event = audio_scene_last_gain_reduction();
	check(event != NULL && near(event->requested, 510.0) &&
		near(event->applied, 256.0),
		"silent-chain event reports mixer-leg levels",
		event ? fmt("req=%.3f applied=%.3f", event->requested,
			event->applied) : "no event");
}


/*
 * Boot and warm-reset apply: scene writes follow the ADAU init
 * defaults and land before the request loop could service an owner
 * (the gate stays closed throughout), and the order repeats after a
 * warm reset with trims torn down.
 */
static void test_boot_apply_order(void)
{
	int kind = 0, a = 0, b = 0;
	int i;
	int ok;
	int base;

	audio_scene_init();
	clear_writes();

	/* audio_adau_init leaves the codec at the power-on mixer
	 * (AUDIO_SCENE_DEFAULT_BASELINE_*, 36/72). Simulated here. */
	audio_adau_set_lpf_params(23900);
	audio_adau_set_mixer_vol(AUDIO_SCENE_DEFAULT_BASELINE_PAULA,
		AUDIO_SCENE_DEFAULT_BASELINE_AX);
	check(audio_scene_apply_after_dsp_init() == 0,
		"apply after DSP init succeeds", NULL);

	check(write_count == 18, "init defaults plus one scene commit",
		fmt("writes=%d", write_count));
	ok = log_at(0, &kind, &a, &b) && kind == WRITE_LPF && a == 23900 &&
		log_at(1, &kind, &a, &b) && kind == WRITE_MIXER &&
		a == AUDIO_SCENE_DEFAULT_BASELINE_PAULA &&
		b == AUDIO_SCENE_DEFAULT_BASELINE_AX;
	check(ok, "ADAU init defaults precede scene writes", NULL);
	base = 2;
	ok = log_at(base, &kind, &a, &b) && kind == WRITE_VOLPAN &&
		a == 0 && b == 50;
	ok = ok && log_at(base + 1, &kind, &a, &b) &&
		kind == WRITE_LPF && a == 23900;
	for (i = 0; ok && i < AUDIO_SCENE_EQ_BANDS; i++)
		ok = log_at(base + 2 + i, &kind, &a, &b) &&
			kind == WRITE_EQ && a == i && b == 50;
	ok = ok && log_at(base + 12, &kind, &a, &b) &&
		kind == WRITE_PREF && a == 50;
	ok = ok && log_at(base + 13, &kind, &a, &b) &&
		kind == WRITE_MIXER &&
		a == AUDIO_SCENE_DEFAULT_BASELINE_PAULA &&
		b == AUDIO_SCENE_DEFAULT_BASELINE_AX;
	ok = ok && log_at(base + 14, &kind, &a, &b) &&
		kind == WRITE_SEP && a == AUDIO_SCENE_DEFAULT_SEPARATION;
	ok = ok && log_at(base + 15, &kind, &a, &b) &&
		kind == WRITE_VOLPAN && a == 100 && b == 50;
	check(ok, "scene commit: fade, LPF, EQ 0..9, prefactor, mixer, "
		"separation, restore", NULL);
	check(audio_scene_gain_reduction_events() == 0,
		"telemetry counters reset with DSP re-init", NULL);
	check(audio_scene_authority_active() == 1 &&
		audio_scene_register_write_blocked(AP_DSP_UPLOAD) == 1 &&
		audio_scene_register_write_blocked(
			AP_DSP_SET_STEREO_VOLUME) == 1,
		"gate closed before owner service", NULL);

	/* Owner activity, then an Amiga warm reset: DSP defaults return,
	 * the active scene re-applies, and the owner's trim is gone. */
	check(audio_scene_select(1) == 0, "operator selects scene 1", NULL);
	{
		struct audio_scene_trim_result result;
		memset(&result, 0, sizeof(result));
		/* A cut fits under the power-on ceilings; warm reset
		 * must still tear that owner trim down. */
		check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, -4, -4,
				&result) == 0 && result.bounded == 0,
			"owner trim before warm reset", NULL);
	}
	audio_adau_set_lpf_params(23900);
	audio_adau_set_mixer_vol(AUDIO_SCENE_DEFAULT_BASELINE_PAULA,
		AUDIO_SCENE_DEFAULT_BASELINE_AX);
	check(audio_scene_apply_after_dsp_init() == 0,
		"warm-reset re-apply succeeds", NULL);
	base = write_count - 16;
	ok = log_at(base, &kind, &a, &b) && kind == WRITE_VOLPAN &&
		a == 0 && b == 50;
	ok = ok && log_at(base + 1, &kind, &a, &b) &&
		kind == WRITE_LPF && a == 23900;
	for (i = 0; ok && i < AUDIO_SCENE_EQ_BANDS; i++)
		ok = log_at(base + 2 + i, &kind, &a, &b) &&
			kind == WRITE_EQ && a == i && b == 50;
	ok = ok && log_at(base + 12, &kind, &a, &b) &&
		kind == WRITE_PREF && a == 50;
	ok = ok && log_at(base + 13, &kind, &a, &b) &&
		kind == WRITE_MIXER &&
		a == AUDIO_SCENE_DEFAULT_BASELINE_PAULA &&
		b == AUDIO_SCENE_DEFAULT_BASELINE_AX;
	ok = ok && log_at(base + 14, &kind, &a, &b) &&
		kind == WRITE_SEP && a == AUDIO_SCENE_DEFAULT_SEPARATION;
	ok = ok && log_at(base + 15, &kind, &a, &b) &&
		kind == WRITE_VOLPAN && a == 80 && b == 50;
	check(ok, "warm reset re-applies active scene with neutral trim",
		fmt("base=%d writes=%d", base, write_count));
	check(audio_scene_gain_reduction_events() == 0,
		"warm reset resets telemetry counters", NULL);
}

static void test_trim_lifecycle(void)
{
	struct audio_scene_trim_result result;
	int a = -1, b = -1;

	audio_scene_init();
	check(audio_scene_set_calibration(128, 128) == 0,
		"weight-1 calibration accepted", NULL);
	pump_scene();
	check(audio_scene_set_baseline(128, 128) == 0,
		"at-boundary baseline accepted", NULL);
	pump_scene();
	audio_scene_select(0);
	pump_scene();
	clear_writes();


	/* Negative trim always fits: it lowers the composed level. */
	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_SDK, -20, -20,
			&result) == 0 && result.bounded == 0 &&
		result.mixer_paula == 108 && result.mixer_ax == 108,
		"negative trim accepted",
		fmt("bounded=%u v1=%u v2=%u", result.bounded,
			result.mixer_paula, result.mixer_ax));
	check(last_write(WRITE_MIXER, &a, &b) && a == 108 && b == 108,
		"accepted trim applied to mixer legs",
		fmt("v1=%d v2=%d", a, b));

	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_SDK, 10, 0,
			&result) == 0 && result.bounded == 1,
		"positive trim beyond headroom bounded", NULL);
	check(audio_scene_gain_reduction_events() == 1,
		"bounded trim emits one event", NULL);

	/* Unknown owners are refused without touching the DSP. */
	clear_writes();
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_NONE, 10, 10,
			&result) == -1, "trim rejects the NONE owner", NULL);
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_SLOTS, 10, 10,
			&result) == -1, "trim rejects out-of-range owner",
		NULL);
	audio_scene_trim_release(AUDIO_SCENE_OWNER_NONE);
	check(write_count == 0,
		"refused or unknown-owner trim touches no DSP state", NULL);
	audio_scene_trim_release(AUDIO_SCENE_OWNER_SDK);
	check(last_write(WRITE_MIXER, &a, &b) && a == 128 && b == 128,
		"release resets trim to neutral baseline",
		fmt("v1=%d v2=%d", a, b));
}

/*
 * #195: the ADAU1701 is reset at runtime (no Amiga reset) and the
 * firmware reloads it. Owners are still live, so unlike the warm-reset
 * apply the replay keeps their trims and staged edits and replays the
 * whole scene onto the fresh DSP, one setter call per step. The reload
 * cannot be claimed while a commit is in flight.
 */
static void test_runtime_dsp_reload_keeps_trims(void)
{
	struct audio_scene_trim_result result;
	int kind = 0, a = 0, b = 0;
	int i, ok, rc;

	audio_scene_init();
	check(audio_scene_set_calibration(128, 128) == 0,
		"reload: weight-1 calibration accepted", NULL);
	pump_scene();
	check(audio_scene_set_baseline(128, 128) == 0,
		"reload: baseline accepted", NULL);
	pump_scene();
	audio_scene_select(0);
	pump_scene();
	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_SDK, -20, -20,
			&result) == 0 && result.mixer_paula == 108,
		"reload: owner trim applied", NULL);
	pump_scene();

	audio_scene_select(1);
	clear_writes();
	check(!audio_scene_quiescent() &&
		audio_scene_reload_claim() == -1 &&
		write_count == 0,
		"reload refused while a commit is in flight",
		fmt("writes=%d", write_count));
	pump_scene();
	audio_scene_select(0);
	pump_scene();
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_PAN, 60) == 0,
		"reload: uncommitted edit staged", NULL);

	/* A load alone is not enough to resume playback. If restoring a
	 * band fails the output stays muted and the claim is kept, so the
	 * next load replays the full scene again. */
	clear_writes();
	check(audio_scene_reload_claim() == 0, "reload claimed", NULL);
	fail_eq_band = 3;
	check(replay_scene() == -1 &&
		!last_write(WRITE_VOLPAN_SIDE0, &a, &b) &&
		!last_write(WRITE_VOLPAN_SIDE1, &a, &b),
		"failed replay reports failure without unmuting", NULL);
	check(audio_scene_reload_claim() == -1 &&
		audio_scene_reload_claimed(),
		"the claim is exclusive and survives a failed replay", NULL);
	fail_lpf_substep = 3;
	check(replay_scene() == -1,
		"failed LPF group returns for reset instead of relatching", NULL);
	fail_sep_substep = 2;
	check(replay_scene() == -1,
		"failed separation returns for reset instead of relatching", NULL);
	fail_volpan_restore = 1;
	check(replay_scene() == -1, "failed volume restore reported", NULL);
	fail_volpan_restore = 0;

	clear_writes();
	audio_scene_reload_begin();
	check(!audio_scene_poll() && write_count == 0,
		"begin and the service-loop poll cannot write during a claim",
		fmt("writes=%d", write_count));
	do {
		int before = write_count;
		rc = audio_scene_reload_step();
		check(write_count == before + 1,
			"each replay step issues one safeload substep",
			fmt("rc=%d writes=%d", rc, write_count - before));
	} while (rc == 0 && write_count < WRITE_LOG_MAX);
	audio_scene_reload_release();
	ok = rc == 1 && log_at(0, &kind, &a, &b) && kind == WRITE_LPF_SUB;
	for (i = 0; ok && i < AUDIO_SCENE_EQ_BANDS; i++) {
		for (int sub = 0; ok && sub <= 10; sub++)
			ok = log_at(11 + 11 * i + sub, &kind, &a, &b) &&
				kind == WRITE_EQ_SUB && a == i && b == sub;
	}
	ok = ok && last_write(WRITE_PREF, &a, &b) &&
		last_write(WRITE_MIXER_P, &a, &b) && a == 108 &&
		last_write(WRITE_MIXER_A, &a, &b) && a == 108 &&
		last_write(WRITE_SEP_SUB, &a, &b) &&
		a == AUDIO_SCENE_DEFAULT_SEPARATION && b == 8 &&
		last_write(WRITE_VOLPAN_SIDE0, &a, &b) && a != 0 && b == 50 &&
		log_at(write_count - 1, &kind, &a, &b) &&
		kind == WRITE_VOLPAN_SIDE1 && a != 0 && b == 50;
	check(ok, "reload replays the full scene with the owner trim kept",
		fmt("writes=%d", write_count));
	audio_scene_trim_release(AUDIO_SCENE_OWNER_SDK);
	check(last_write(WRITE_MIXER, &a, &b) && a == 128 && b == 128,
		"owner trim still releasable after reload",
		fmt("v1=%d v2=%d", a, b));
	check(audio_scene_commit_staged(0) == 0,
		"edit staged before the reload still commits", NULL);
	pump_scene();
	check(last_write(WRITE_VOLPAN_SIDE1, &a, &b) && b == 60,
		"staged pan lands after the reload", fmt("pan=%d", b));

	/* A host reset cancels a replay part way: nothing keeps stepping
	 * it, and the reset apply takes over. */
	check(audio_scene_reload_claim() == 0, "claim before reset", NULL);
	audio_scene_reload_begin();
	check(audio_scene_reload_step() == 0, "replay in flight", NULL);
	audio_scene_reload_release();
	clear_writes();
	check(!audio_scene_poll() && write_count == 0 &&
		audio_scene_quiescent() && !audio_scene_reload_claimed(),
		"release cancels the replay and drops the claim",
		fmt("writes=%d", write_count));
	check(audio_scene_apply_after_dsp_init() == 0 && write_count == 16,
		"reset apply runs after a cancelled reload",
		fmt("writes=%d", write_count));

	check(audio_scene_reload_claim() == 0, "claim held into reset", NULL);
	audio_scene_reload_begin();
	check(audio_scene_reload_step() == 0, "replay in flight again", NULL);
	clear_writes();
	check(audio_scene_apply_after_dsp_init() == 0 && write_count == 16 &&
		!audio_scene_reload_claimed(),
		"reset apply supersedes a held reload claim",
		fmt("writes=%d", write_count));
}

/*
 * An Amiga reset whose DSP init fails: the dead sessions' trim, commit,
 * queued save and staged edits are dropped without DSP traffic, and the
 * later reload replays only what survives a reset.
 */
static void test_failed_warm_init_drops_session_state(void)
{
	struct audio_scene_trim_result result;
	int a = -1, b = -1;

	audio_scene_init();
	install_legacy_mixer();
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_SDK, -20, -20,
			&result) == 0, "warm init: owner trim held", NULL);
	check(audio_scene_select(1) == 0 &&
		audio_scene_save_start(1) == AUDIO_SCENE_SAVE_QUEUED &&
		audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_BASELINE,
			SDK_AUDIO_BALANCE_PACK(10, 10)) == 0,
		"warm init: commit, save and staged baseline pending", NULL);

	clear_writes();
	audio_scene_reset_for_dsp_init();
	check(write_count == 0 && !audio_scene_poll() && write_count == 0 &&
		audio_scene_quiescent() &&
		audio_scene_save_status() == AUDIO_SCENE_SAVE_IO_ERROR,
		"reset cleanup drops pending work without DSP writes",
		fmt("writes=%d save=%d", write_count,
			audio_scene_save_status()));
	check(reload_scene() == 1 &&
		last_write(WRITE_MIXER_P, &a, &b) && a == 128 &&
		last_write(WRITE_MIXER_A, &a, &b) && a == 64,
		"later reload replays without the dead owner's trim", NULL);
}

/*
 * Review 3855833169: trim submit/release are transactional. A failed
 * mixer restage cannot leave software describing legs the DSP never
 * accepted -- the previous trim, participation and the authoritative
 * reported mixer state survive, no telemetry is emitted, no re-apply
 * is queued, and a retry re-issues the DSP write.
 */
static void test_trim_write_failure_is_transactional(void)
{
	struct audio_scene_trim_result result;
	struct audio_scene_control_state state;
	int a = -1, b = -1;

	audio_scene_init();
	install_legacy_mixer();
	audio_scene_select(0);
	pump_scene();
	clear_writes();

	/* Held trim: both legs off the baseline, unbounded. */
	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, -20, -10,
			&result) == 0 && !result.bounded &&
		result.mixer_paula == 108 && result.mixer_ax == 54,
		"held trim accepted",
		fmt("bounded=%u v1=%u v2=%u", result.bounded,
			result.mixer_paula, result.mixer_ax));

	/* A failed re-submit over a held trim rolls back to the held
	 * values: the next composition (another owner's submit) proves
	 * the held trim is still in the sum, not the refused one. */
	fail_next_write = 1;
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_AHI, -30, 0,
			NULL) == -1,
		"failed re-submit over a held trim reports failure", NULL);
	fail_next_write = 0;
	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_MHI, -5, 0,
			&result) == 0 && !result.bounded &&
		result.mixer_paula == 103 && result.mixer_ax == 54,
		"held trim survives a failed re-submit in composition",
		fmt("v1=%u v2=%u", result.mixer_paula, result.mixer_ax));
	audio_scene_trim_release(AUDIO_SCENE_OWNER_MHI);

	/* Forced neutral-release write failure: the release is
	 * refused, its DSP write was attempted exactly once, and the
	 * reported state keeps describing the held trim. */
	clear_writes();
	fail_next_write = 1;
	check(audio_scene_trim_release(AUDIO_SCENE_OWNER_AHI) == -1,
		"failed neutral release reports failure", NULL);
	fail_next_write = 0;
	check(count_writes(WRITE_MIXER) == 1,
		"failed release attempted exactly one mixer write",
		fmt("writes=%d", count_writes(WRITE_MIXER)));
	audio_scene_control_state(&state);
	check(state.trim_paula == 108 && state.trim_ax == 54 &&
		state.trim_bounded == 0,
		"failed release keeps the reported held trim",
		fmt("p=%u ax=%u bounded=%u", state.trim_paula,
			state.trim_ax, state.trim_bounded));

	/* Retry: participation survived, so the full release path
	 * re-runs and the neutral write lands. */
	clear_writes();
	check(audio_scene_trim_release(AUDIO_SCENE_OWNER_AHI) == 0,
		"release retry succeeds", NULL);
	check(last_write(WRITE_MIXER, &a, &b) && a == 128 && b == 64,
		"release retry re-issues the neutral mixer write",
		fmt("v1=%d v2=%d", a, b));
	audio_scene_control_state(&state);
	check(state.trim_paula == 128 && state.trim_ax == 64 &&
		state.trim_bounded == 0,
		"retry reports the baseline legs",
		fmt("p=%u ax=%u", state.trim_paula, state.trim_ax));

	/* Direct submit failure: a fresh owner's trim is not
	 * installed -- no applied legs are claimed and the reported
	 * state stays at the last written pair. */
	fail_next_write = 1;
	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_MHI, -20, 0,
			&result) == -1,
		"failed trim submit reports failure", NULL);
	fail_next_write = 0;
	check(result.bounded == 0 && result.mixer_paula == 0 &&
		result.mixer_ax == 0,
		"failed submit claims no applied legs",
		fmt("bounded=%u v1=%u v2=%u", result.bounded,
			result.mixer_paula, result.mixer_ax));
	audio_scene_control_state(&state);
	check(state.trim_paula == 128 && state.trim_ax == 64 &&
		state.trim_bounded == 0,
		"failed submit leaves the reported state unchanged",
		fmt("p=%u ax=%u", state.trim_paula, state.trim_ax));

	/* A bounded submit that fails writes nothing: no telemetry, no
	 * bounded flag, previous (non-participating) state retained. */
	fail_next_write = 1;
	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_MHI, 100, 0,
			&result) == -1,
		"failed bounded submit reports failure", NULL);
	fail_next_write = 0;
	check(audio_scene_gain_reduction_events() == 0,
		"failed bounded submit emits no gain-reduction event",
		fmt("events=%lu",
			(unsigned long)audio_scene_gain_reduction_events()));
	audio_scene_control_state(&state);
	check(state.trim_paula == 128 && state.trim_ax == 64 &&
		state.trim_bounded == 0,
		"failed bounded submit keeps the reported state neutral",
		fmt("p=%u ax=%u bounded=%u", state.trim_paula,
			state.trim_ax, state.trim_bounded));

	/* The failed submits installed no participation: releasing
	 * that owner is a write-free no-op, and the retried submit
	 * then lands. */
	clear_writes();
	check(audio_scene_trim_release(AUDIO_SCENE_OWNER_MHI) == 0,
		"never-installed owner releases as a no-op", NULL);
	check(write_count == 0,
		"failed submit installed no participation",
		fmt("writes=%d", write_count));
	memset(&result, 0, sizeof(result));
	check(audio_scene_trim_submit(AUDIO_SCENE_OWNER_MHI, -20, 0,
			&result) == 0 && !result.bounded &&
		result.mixer_paula == 108 && result.mixer_ax == 64,
		"submit retry succeeds",
		fmt("bounded=%u v1=%u v2=%u", result.bounded,
			result.mixer_paula, result.mixer_ax));
	audio_scene_trim_release(AUDIO_SCENE_OWNER_MHI);

	check(audio_scene_gain_reduction_events() == 0,
		"no telemetry across every failed write", NULL);
}

/*
 * Staged-edit commit failure: the staging is consumed only on
 * success, so a failed write sequence leaves the draft pending (and
 * the live tables untouched) and a retry re-writes the diff instead
 * of returning OK with zero writes.
 */
static void test_commit_failure_keeps_staging(void)
{
	int a = -1, b = -1;

	audio_scene_init();
	install_legacy_mixer();
	clear_writes();

	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_VOLUME, 70)
		== 0, "stage a volume edit", NULL);
	fail_next_write = 1;
	check(audio_scene_commit_staged(0) == 0,
		"staged commit accepted (applies asynchronously)", NULL);
	pump_scene();
	check(audio_scene_get(0)->volume == 100,
		"live scene untouched by the failed commit",
		fmt("volume=%u", audio_scene_get(0)->volume));

	fail_next_write = 0;
	clear_writes();
	check(audio_scene_commit_staged(0) == 0,
		"retry after failure accepted", NULL);
	pump_scene();
	check(write_count == 180,
		"retry ramps the volume (30 levels x 2 sides x 3 substeps)",
		fmt("writes=%d", write_count));
	check(audio_scene_get(0)->volume == 70,
		"retried commit lands the staged edit", NULL);
	check(last_write(WRITE_VOLPAN_SIDE0, &a, &b) && a == 70 && b == 50,
		"retry restores the staged output volume (L)",
		fmt("vol=%d pan=%d", a, b));

	/* A staged baseline joins the same rule: failure restores it. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_BASELINE,
		SDK_AUDIO_BALANCE_PACK(150, 40)) == 0,
		"stage a baseline edit", NULL);
	fail_next_write = 1;
	check(audio_scene_commit_staged(0) == 0,
		"baseline commit accepted (applies asynchronously)", NULL);
	pump_scene();
	check(audio_scene_baseline_paula() == 128 &&
		audio_scene_baseline_ax() == 64,
		"baseline untouched by the failed commit", NULL);
	fail_next_write = 0;
	clear_writes();
	check(audio_scene_commit_staged(0) == 0,
		"baseline retry accepted", NULL);
	pump_scene();
	check(write_count == 6,
		"baseline retry re-writes the mixer diff (2 legs x 3 substeps)",
		fmt("writes=%d", write_count));
	check(audio_scene_baseline_paula() == 150 &&
		audio_scene_baseline_ax() == 40,
		"retried baseline commit lands", NULL);
}

/*
 * Mid-commit verified-write failure: by the time the EQ safeload
 * group runs, the chain is already faded down; the failure path must
 * best-effort restore the resolved output volume so the DAC is not
 * left silent.
 */
static void test_apply_failure_restores_volume(void)
{
	int kind = 0, a = 0, b = 0;

	audio_scene_init();
	clear_writes();

	fail_eq_band = 3; /* fail inside the EQ safeload group */
	check(audio_scene_select(1) == 0,
		"select dispatch accepted despite the upcoming failure",
		NULL);
	check(write_count == 0,
		"failing commit issues no writes before poll",
		fmt("writes=%d", write_count));
	pump_scene();
	check(write_count == 7,
		"failure path stops at the failed write plus one restore",
		fmt("writes=%d", write_count));
	check(log_at(5, &kind, &a, &b) && kind == WRITE_EQ && a == 3,
		"EQ band 3 write failed mid-sequence", NULL);
	check(log_at(6, &kind, &a, &b) && kind == WRITE_VOLPAN &&
		a == 80 && b == 50,
		"restore write follows the failure immediately",
		fmt("kind=%d vol=%d pan=%d", kind, a, b));
}

/*
 * P1 immediate-return contract: the dispatch entry points start the
 * commit machine and return before any I2C; only audio_scene_poll
 * issues DSP writes, one setter call per call.
 */
static void test_dispatch_does_not_block(void)
{
	struct audio_scene_def def;
	int a = -1, b = -1;

	audio_scene_init();
	install_legacy_mixer();
	clear_writes();

	check(audio_scene_select(3) == 0,
		"select dispatch returns immediately", NULL);
	check(write_count == 0,
		"select issued zero DSP writes before any poll",
		fmt("writes=%d", write_count));
	pump_scene();
	check(write_count == 16,
		"poll drains the machine into one full commit sequence",
		fmt("writes=%d", write_count));

	unity_scene(&def);
	def.volume = 77;
	clear_writes();
	check(audio_scene_write(3, &def) == 0,
		"active-scene write dispatch returns immediately", NULL);
	check(write_count == 0,
		"scene write issued zero DSP writes before any poll",
		fmt("writes=%d", write_count));
	pump_scene();
	check(write_count == 16,
		"poll drains the write commit",
		fmt("writes=%d", write_count));

	clear_writes();
	check(audio_scene_set_baseline(140, 70) == 0,
		"baseline dispatch returns immediately", NULL);
	check(write_count == 0,
		"baseline change issued zero DSP writes before any poll",
		fmt("writes=%d", write_count));
	pump_scene();
	/* A baseline change is a live edit: the differential commit
	 * rewrites only the mixer legs it moved (the resolved output
	 * volume is unchanged), with no fade envelope. */
	check(write_count == 6,
		"poll drains the baseline diff (2 legs x 3 substeps)",
		fmt("writes=%d", write_count));
	check(last_write(WRITE_MIXER_P, &a, &b) && a == 140 &&
		last_write(WRITE_MIXER_A, &a, &b) && a == 70,
		"baseline diff writes the new mixer legs (per-leg)",
		fmt("p=%d a=%d",
			last_write(WRITE_MIXER_P, &a, &b) ? a : -1,
			last_write(WRITE_MIXER_A, &a, &b) ? a : -1));
}
/*
 * Restore-write failure: the differential commit's only write (the
 * changed volume) fails; the machine retries it once best-effort and
 * finishes as a FAILED commit, so the staged rollback still applies
 * and the staging survives for a retry.
 */
static void test_restore_failure_keeps_staging(void)
{
	audio_scene_init();
	clear_writes();

	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_VOLUME, 70)
		== 0, "stage a volume edit", NULL);
	fail_volpan_restore = 1;
	check(audio_scene_commit_staged(0) == 0,
		"staged commit accepted (applies asynchronously)", NULL);
	pump_scene();
	check(audio_scene_get(0)->volume == 100,
		"restore-write failure rolls the staging back",
		fmt("volume=%u", audio_scene_get(0)->volume));
	check(count_writes(WRITE_VOLPAN_SIDE0) == 3 &&
		count_writes(WRITE_VOLPAN) == 1,
		"failed diff side (3 substeps) + one abort-restore attempt",
		fmt("side0=%d volpan=%d", count_writes(WRITE_VOLPAN_SIDE0),
			count_writes(WRITE_VOLPAN)));

	fail_volpan_restore = 0;
	check(audio_scene_commit_staged(0) == 0, "retry accepted", NULL);
	pump_scene();
	check(audio_scene_get(0)->volume == 70,
		"retried commit lands the staged edit",
		fmt("volume=%u", audio_scene_get(0)->volume));
}

/*
 * Review 3854408627, overwrite mode 1: a staged commit queued behind
 * a running machine must not overwrite the running machine's
 * rollback snapshot. The running machine's failure restores ITS OWN
 * pre-commit tables while every queued edit -- the newest draft
 * composes them all -- returns as staging for the retry.
 */
static void test_running_failure_keeps_queued_window(void)
{
	int i;

	audio_scene_init();
	clear_writes();

	/* The running machine: a volume edit on the active scene. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_VOLUME, 70)
		== 0, "stage the running volume edit", NULL);
	check(audio_scene_commit_staged(0) == 0,
		"running staged commit dispatches", NULL);

	/* Land mid-machine (one setter call per poll). */
	for (i = 0; i < 10; i++)
		(void)audio_scene_poll();

	/* The queued window: two more staged commits coalesce behind
	 * the running machine. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_EQ_BAND_3,
		40) == 0, "stage the first queued edit", NULL);
	check(audio_scene_commit_staged(0) == 0,
		"first queued commit coalesces", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_EQ_BAND_9,
		60) == 0, "stage the second queued edit", NULL);
	check(audio_scene_commit_staged(0) == 0,
		"second queued commit coalesces", NULL);

	/* The running machine now fails mid-sequence. */
	fail_next_write = 1;
	pump_scene();
	check(audio_scene_get(0)->volume == 100,
		"failed running machine restores its own pre-commit state",
		fmt("volume=%u", audio_scene_get(0)->volume));
	check(audio_scene_get(0)->eq[2] == 50 &&
		audio_scene_get(0)->eq[8] == 50,
		"queued edits are rolled out of the live tables",
		fmt("eq3=%u eq9=%u", audio_scene_get(0)->eq[2],
			audio_scene_get(0)->eq[8]));

	/* The whole window survives as staging: the retry re-issues
	 * every edit, the earlier and the latest alike. */
	fail_next_write = 0;
	clear_writes();
	check(audio_scene_commit_staged(0) == 0,
		"retry after the failed window accepted", NULL);
	pump_scene();
	check(write_count == 202,
		"retry re-writes volume ramp (180) + two EQ diffs (2x11)",
		fmt("writes=%d", write_count));
	check(audio_scene_get(0)->volume == 70 &&
		audio_scene_get(0)->eq[2] == 40 &&
		audio_scene_get(0)->eq[8] == 60,
		"retried window lands every edit",
		fmt("volume=%u eq3=%u eq9=%u", audio_scene_get(0)->volume,
			audio_scene_get(0)->eq[2],
			audio_scene_get(0)->eq[8]));
}

/*
 * Review 3854408627, overwrite mode 2: the running machine succeeds
 * and must not clear the queued commit's rollback record when it
 * jumps into the coalesced follow-up. The follow-up's failure
 * restores its own pre-commit live state (the running machine's
 * success stays applied) and its staging survives for the retry.
 */
static void test_queued_failure_restores_own_window(void)
{
	int i;

	audio_scene_init();

	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_VOLUME, 70)
		== 0, "stage the running volume edit", NULL);
	check(audio_scene_commit_staged(0) == 0,
		"running staged commit dispatches", NULL);
	for (i = 0; i < 10; i++)
		(void)audio_scene_poll();
	clear_writes();

	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_EQ_BAND_3,
		40) == 0, "stage the queued edit", NULL);
	check(audio_scene_commit_staged(0) == 0,
		"queued commit coalesces", NULL);

	/* The running machine completes and hands the queued record to
	 * the follow-up machine, whose EQ write for band index 2 (the
	 * staged EQ_BAND_3 edit) then fails. */
	fail_eq_band = 2;
	pump_scene();
	check(audio_scene_get(0)->volume == 70,
		"running machine's success stays applied",
		fmt("volume=%u", audio_scene_get(0)->volume));
	check(audio_scene_get(0)->eq[2] == 50,
		"failed follow-up restores its own pre-commit state",
		fmt("eq3=%u", audio_scene_get(0)->eq[2]));

	fail_eq_band = -1;
	clear_writes();
	check(audio_scene_commit_staged(0) == 0,
		"retry after the failed follow-up accepted", NULL);
	pump_scene();
	check(write_count == 11,
		"retry re-writes the EQ diff (11 substeps)",
		fmt("writes=%d", write_count));
	check(audio_scene_get(0)->eq[2] == 40,
		"retried queued edit lands",
		fmt("eq3=%u", audio_scene_get(0)->eq[2]));
}

/*
 * Coalesced rollback classes: a queued window may introduce a staged
 * baseline (or calibration) behind an earlier scene-only capture.
 * Merging the captures must carry the baseline class along, so a
 * failure of the running machine restores the live baseline and the
 * staged baseline returns for the retry -- both merge sites: into
 * the queued record, and the queued record folded into the running
 * one.
 */
static void test_running_failure_keeps_queued_baseline(void)
{
	int i;

	audio_scene_init();
	install_legacy_mixer();
	clear_writes();

	/* The running machine: a volume edit on the active scene. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_VOLUME, 70)
		== 0, "stage the running volume edit", NULL);
	check(audio_scene_commit_staged(0) == 0,
		"running staged commit dispatches", NULL);
	for (i = 0; i < 10; i++)
		(void)audio_scene_poll();

	/* The queued window: a scene-only edit first, then a staged
	 * baseline joining behind it. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_EQ_BAND_9,
		60) == 0, "stage the scene-only queued edit", NULL);
	check(audio_scene_commit_staged(0) == 0,
		"scene-only queued commit coalesces", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_BASELINE,
		SDK_AUDIO_BALANCE_PACK(150, 40)) == 0,
		"stage the queued baseline edit", NULL);
	check(audio_scene_commit_staged(0) == 0,
		"baseline queued commit coalesces", NULL);

	/* The running machine fails mid-sequence. */
	fail_next_write = 1;
	pump_scene();
	check(audio_scene_baseline_paula() == 128 &&
		audio_scene_baseline_ax() == 64,
		"failed running machine restores the live baseline",
		fmt("paula=%u ax=%u", audio_scene_baseline_paula(),
			audio_scene_baseline_ax()));
	check(audio_scene_get(0)->volume == 100 &&
		audio_scene_get(0)->eq[8] == 50,
		"failed running machine restores the live scene tables",
		fmt("volume=%u eq9=%u", audio_scene_get(0)->volume,
			audio_scene_get(0)->eq[8]));

	/* The staged baseline returns with the rest of the window: the
	 * retry re-issues every edit. */
	fail_next_write = 0;
	clear_writes();
	check(audio_scene_commit_staged(0) == 0,
		"retry after the failed window accepted", NULL);
	pump_scene();
	check(audio_scene_get(0)->volume == 70 &&
		audio_scene_get(0)->eq[8] == 60,
		"retried window lands the scene edits",
		fmt("volume=%u eq9=%u", audio_scene_get(0)->volume,
			audio_scene_get(0)->eq[8]));
	check(audio_scene_baseline_paula() == 150 &&
		audio_scene_baseline_ax() == 40,
		"retried window lands the staged baseline",
		fmt("paula=%u ax=%u", audio_scene_baseline_paula(),
			audio_scene_baseline_ax()));
}

/*
 * Differential commits: a staged live edit writes only the changed
 * parameters -- no fade, no full sequence, no restore -- in the
 * commit order (LPF, EQ bands ascending, prefactor, mixer, vol/pan),
 * and a repeat of the applied state commits with zero DSP writes.
 */
static void test_fast_commit_diff(void)
{
	int kind = 0, a = 0, b = 0;
	int ok;

	audio_scene_init();
	install_legacy_mixer();
	clear_writes();

	/* One changed parameter: exactly that setter, nothing else. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_VOLUME, 70)
		== 0, "stage a volume edit", NULL);
	check(audio_scene_commit_staged(0) == 0, "commit dispatch", NULL);
	check(write_count == 0,
		"fast commit issues no DSP writes before poll",
		fmt("writes=%d", write_count));
	pump_scene();
	check(write_count == 180,
		"single-param volume ramp (30 levels x 2 sides x 3 substeps)",
		fmt("writes=%d", write_count));
	ok = last_write(WRITE_VOLPAN_SIDE1, &a, &b) && a == 70 && b == 50;
	check(ok, "ramped volume edit lands the target (last R write)",
		fmt("vol=%d pan=%d", a, b));
	check(audio_scene_gain_reduction_events() == 0,
		"within-boundary fast commit emits no event", NULL);

	clear_writes();

	/* Several parameters plus a staged baseline: only the changed
	 * set, in the fixed order. The EQ edits are cuts so the master
	 * chain stays at unity boost and the baseline legs fit. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_LPF,
		12000) == 0, "stage an LPF edit", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_EQ_BAND_3,
		40) == 0, "stage an EQ edit", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_EQ_BAND_9,
		40) == 0, "stage another EQ edit", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_PREFACTOR,
		55) == 0, "stage a prefactor edit", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_BASELINE,
		SDK_AUDIO_BALANCE_PACK(140, 60)) == 0,
		"stage a baseline edit", NULL);
	check(audio_scene_commit_staged(0) == 0, "commit dispatch", NULL);
	check(write_count == 0,
		"fast commit issues no DSP writes before poll",
		fmt("writes=%d", write_count));
	pump_scene();
	check(write_count == 44,
		"live LPF safeload completes before the EQ changes",
		fmt("writes=%d", write_count));
	ok = log_at(0, &kind, &a, &b) && kind == WRITE_LPF_SUB &&
		a == 12000 && b == 0;
	check(ok, "live LPF stages new coefficients", NULL);
	ok = log_at(5, &kind, &a, &b) && kind == WRITE_LPF_SUB &&
		a == 12000 && b == 5;
	check(ok, "live LPF latches one complete coefficient set", NULL);
	check(count_writes(WRITE_LPF) == 0,
		"live LPF never writes a partially updated active filter", NULL);
	ok = log_at(11, &kind, &a, &b) && kind == WRITE_EQ_SUB &&
		a == 2 && b == 0;
	check(ok, "first EQ band follows the complete LPF update", NULL);
	ok = log_at(21, &kind, &a, &b) && kind == WRITE_EQ_SUB &&
		a == 2 && b == 10;
	check(ok, "first EQ band completes at substep 10", NULL);
	ok = log_at(22, &kind, &a, &b) && kind == WRITE_EQ_SUB &&
		a == 8 && b == 0;
	check(ok, "second EQ band follows", NULL);
	ok = log_at(33, &kind, &a, &b) && kind == WRITE_PREF && a == 55;
	check(ok, "prefactor follows both complete filter updates", NULL);
	ok = last_write(WRITE_MIXER_A, &a, &b) && a == 60 &&
		last_write(WRITE_MIXER_P, &a, &b) && a == 140;
	check(ok, "diff order: both mixer legs land after the rest",
		fmt("p=%d a=%d",
			last_write(WRITE_MIXER_P, &a, &b) ? a : -1,
			last_write(WRITE_MIXER_A, &a, &b) ? a : -1));

	clear_writes();

	/* Re-staging the applied state: nothing differs, so the commit
	 * completes with zero DSP writes -- and still consumes the
	 * staging (a no-op commit is a valid commit). */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_VOLUME, 70)
		== 0, "stage the applied volume again", NULL);
	check(audio_scene_commit_staged(0) == 0,
		"identical re-commit accepted", NULL);
	check(write_count == 0,
		"identical staged write issues no writes before poll",
		fmt("writes=%d", write_count));
	pump_scene();
	check(write_count == 0,
		"identical staged write commits with zero DSP writes",
		fmt("writes=%d", write_count));
	check(audio_scene_get(0) != NULL &&
		audio_scene_get(0)->volume == 70,
		"no-op commit still consumes the staging", NULL);
}

/*
 * A failed fast commit does not record its state as applied: the
 * retry re-derives the diff against the pre-failure state and
 * re-writes every changed parameter, including the one the failed
 * machine never reached.
 */
static void test_fast_commit_failure_keeps_diff(void)
{
	int kind = 0, a = 0, b = 0;
	int ok;

	audio_scene_init();
	clear_writes();

	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_EQ_BAND_5,
		40) == 0, "stage an EQ edit", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_VOLUME, 70)
		== 0, "stage a volume edit", NULL);
	fail_eq_band = 4; /* fail the diff's first write */
	check(audio_scene_commit_staged(0) == 0, "commit dispatch", NULL);
	pump_scene();
	check(audio_scene_get(0)->volume == 100 &&
		audio_scene_get(0)->eq[4] == 50,
		"failed fast commit rolls the staging back",
		fmt("volume=%u eq4=%u", audio_scene_get(0)->volume,
			audio_scene_get(0)->eq[4]));

	clear_writes();
	check(audio_scene_commit_staged(0) == 0, "retry accepted", NULL);
	pump_scene();
	check(write_count == 191,
		"retry re-writes eq substeps (11) + volume ramp (180)",
		fmt("writes=%d", write_count));
	ok = count_writes(WRITE_EQ_SUB) == 11;
	check(ok, "retry rewrites the failed EQ band (11 substeps)",
		fmt("eq_sub=%d", count_writes(WRITE_EQ_SUB)));
	ok = last_write(WRITE_VOLPAN_SIDE1, &a, &b) && a == 70 && b == 50;
	check(ok, "retry ramp lands the target on the final side write",
		fmt("kind=%d vol=%d pan=%d", kind, a, b));
	check(audio_scene_get(0)->volume == 70 &&
		audio_scene_get(0)->eq[4] == 40,
		"retried diff lands the staged edits", NULL);
	/* A failed partial safeload must restore all five old coefficients
	 * before any unrelated safeload can latch the abandoned slots. */
	audio_scene_init();
	clear_writes();
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_LPF,
		12000) == 0, "stage live LPF edit", NULL);
	fail_lpf_substep = 2;
	check(audio_scene_commit_staged(0) == 0, "LPF commit accepted", NULL);
	pump_scene();
	check(audio_scene_get(0)->lpf_hz == 23900 &&
		count_writes(WRITE_LPF_SUB) == 14 &&
		log_at(3, &kind, &a, &b) &&
		kind == WRITE_LPF_SUB && a == 23900 && b == 0 &&
		last_write(WRITE_LPF_SUB, &a, &b) &&
		a == 23900 && b == 10,
		"failed LPF stage restores the previous complete biquad",
		fmt("lpf=%u steps=%d", audio_scene_get(0)->lpf_hz,
			count_writes(WRITE_LPF_SUB)));
	clear_writes();
	check(audio_scene_commit_staged(0) == 0, "LPF retry accepted", NULL);
	pump_scene();
	check(audio_scene_get(0)->lpf_hz == 12000 &&
		count_writes(WRITE_LPF_SUB) == 11 &&
		count_writes(WRITE_LPF) == 0,
		"retry latches the complete live LPF edit", NULL);

	/* A persistent bus fault keeps the pending LPF slots exclusive:
	 * a queued EQ edit must not latch them before recovery succeeds. */
	audio_scene_init();
	clear_writes();
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_LPF,
		12000) == 0, "stage filter before bus fault", NULL);
	fail_lpf_substep = 2;
	check(audio_scene_commit_staged(0) == 0,
		"filter commit accepted before bus fault", NULL);
	(void)audio_scene_poll();
	(void)audio_scene_poll();
	(void)audio_scene_poll(); /* the third LPF stage fails */
	fail_next_write = 1;
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_EQ_BAND_3,
		40) == 0 && audio_scene_commit_staged(0) == 0,
		"EQ change queued behind LPF recovery", NULL);
	for (int i = 0; i < 20; i++)
		check(audio_scene_poll() != 0,
			"recovery holds the safeload channel on bus failure", NULL);
	check(count_writes(WRITE_EQ_SUB) == 0,
		"queued EQ cannot latch an abandoned LPF slot", NULL);
	fail_next_write = 0;
	pump_scene();
	check(audio_scene_get(0)->lpf_hz == 23900 &&
		audio_scene_get(0)->eq[2] == 50,
		"recovered commit rolls both staged edits back", NULL);
	clear_writes();
	check(audio_scene_commit_staged(0) == 0,
		"queued filter and EQ retry accepted", NULL);
	pump_scene();
	check(audio_scene_get(0)->lpf_hz == 12000 &&
		audio_scene_get(0)->eq[2] == 40,
		"retry applies both changes after full LPF recovery", NULL);
}

/*
 * Stereo separation (issue #255): an operator setting like the
 * baseline. A staged commit runs the differential machine and writes
 * only the four-word crossfeed group (nine safeload substeps); a
 * boot commit writes it directly, while a runtime reload uses the
 * same safeload group as a live edit. A failed edit keeps the
 * staged one for the retry.
 */
static void test_separation(void)
{
	struct audio_scene_control_state state;
	int kind = 0, a = 0, b = 0;
	int i;
	int ok;

	audio_scene_init();
	install_legacy_mixer();
	check(audio_scene_separation() == AUDIO_SCENE_DEFAULT_SEPARATION &&
		AUDIO_SCENE_DEFAULT_SEPARATION == 100,
		"separation defaults to full stereo",
		fmt("sep=%u", audio_scene_separation()));

	clear_writes();
	check(audio_scene_stage_param(5, SDK_AUDIO_SCENE_PARAM_SEPARATION,
		70) == 0, "stage separation", NULL);
	check(audio_scene_separation() == 100,
		"staged separation is not live before the commit", NULL);
	check(audio_scene_commit_staged(0) == 0, "commit separation", NULL);
	pump_scene();
	ok = write_count == 9;
	for (i = 0; ok && i < 9; i++)
		ok = log_at(i, &kind, &a, &b) && kind == WRITE_SEP_SUB &&
			a == 70 && b == i;
	check(ok, "separation commit is one nine-substep safeload group",
		fmt("writes=%d", write_count));
	check(audio_scene_separation() == 70, "separation commit lands",
		fmt("sep=%u", audio_scene_separation()));
	audio_scene_control_state(&state);
	check(state.separation == 70, "control state reports separation",
		fmt("sep=%u", state.separation));

	clear_writes();
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_SEPARATION,
		70) == 0 && audio_scene_commit_staged(0) == 0,
		"restage the applied separation", NULL);
	pump_scene();
	check(write_count == 0, "unchanged separation issues no DSP write",
		fmt("writes=%d", write_count));

	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_SEPARATION,
		101) == -1, "separation above 100 rejected", NULL);
	check(audio_scene_set_separation(101) == -1 &&
		audio_scene_separation() == 70,
		"immediate setter rejects above 100", NULL);

	clear_writes();
	check(audio_scene_set_separation(0) == 0, "set separation 0", NULL);
	pump_scene();
	check(write_count == 9 && audio_scene_separation() == 0 &&
		last_write(WRITE_SEP_SUB, &a, &b) && a == 0 && b == 8,
		"mono setting writes the group",
		fmt("writes=%d sep=%u", write_count, audio_scene_separation()));

	clear_writes();
	check(reload_scene() == 1, "replay after DSP reload", NULL);
	ok = last_write(WRITE_SEP_SUB, &a, &b) && a == 0 && b == 8 &&
		count_writes(WRITE_SEP_SUB) == 9 && count_writes(WRITE_SEP) == 0;
	check(ok, "reload safeloads the configured separation",
		fmt("sep substeps=%d", count_writes(WRITE_SEP_SUB)));

	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_SEPARATION,
		30) == 0, "stage 30 before a failing commit", NULL);
	check(!audio_scene_quiescent(),
		"a staged separation keeps the module non-quiescent", NULL);
	/* The group fails after two words are staged: the machine must
	 * overwrite the abandoned slots with the applied value (a full
	 * re-stage, latch and verify) before the abort restore, so no later
	 * single-word latch can install the half-written matrix. */
	clear_writes();
	fail_sep_substep = 2;
	check(audio_scene_commit_staged(0) == 0, "failing commit dispatches",
		NULL);
	pump_scene();
	check(audio_scene_separation() == 0,
		"failed machine restores the live separation",
		fmt("sep=%u", audio_scene_separation()));
	ok = write_count >= 13;
	for (i = 0; ok && i < 3; i++)
		ok = log_at(i, &kind, &a, &b) && kind == WRITE_SEP_SUB &&
			a == 30 && b == i;
	for (i = 0; ok && i < 9; i++)
		ok = log_at(3 + i, &kind, &a, &b) && kind == WRITE_SEP_SUB &&
			a == 0 && b == i;
	ok = ok && log_at(12, &kind, &a, &b) && kind == WRITE_VOLPAN;
	check(ok, "failed group is overwritten by the applied value "
		"before the abort restore",
		fmt("writes=%d", write_count));
	clear_writes();
	check(audio_scene_commit_staged(0) == 0, "retry accepted", NULL);
	pump_scene();
	check(audio_scene_separation() == 30 && write_count == 9,
		"retry lands the staged separation",
		fmt("sep=%u writes=%d", audio_scene_separation(), write_count));
}

/*
 * Scene names (SCENE_WRITE param NAME): the label stages as two-char
 * chunks, never joins the DSP write set, and its accumulator restarts
 * per rename.
 */
static void test_name_staging(void)
{
	audio_scene_init();
	clear_writes();

	/* "My Scene" as four chunks plus the terminator. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x4d79) == 0, "stage name chunk 1", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x2053) == 0, "stage name chunk 2", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x6365) == 0, "stage name chunk 3", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x6e65) == 0, "stage name chunk 4", NULL);

	/* Corrupt chunks are rejected whole: control characters, a NUL
	 * first char outside the pure terminator, and values past the
	 * 16-bit chunk word. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x0a41) == -1, "control character rejected", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x0041) == -1, "NUL first char outside terminator rejected",
		NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x10000) == -1, "oversized chunk word rejected", NULL);

	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0) == 0, "stage terminator chunk", NULL);

	/* A name-only commit of the ACTIVE scene: zero DSP writes. */
	check(audio_scene_commit_staged(0) == 0, "name commit dispatch",
		NULL);
	check(write_count == 0,
		"name commit issues no DSP writes before poll",
		fmt("writes=%d", write_count));
	pump_scene();
	check(write_count == 0,
		"name commit completes with zero DSP writes",
		fmt("writes=%d", write_count));
	check(audio_scene_get(0) != NULL &&
		strcmp(audio_scene_get(0)->name, "My Scene") == 0,
		"staged name lands in the scene definition",
		audio_scene_get(0)->name);

	/* The next rename starts from a fresh accumulator: one chunk
	 * replaces the whole name. */
	clear_writes();
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x5859) == 0, "stage rename chunk", NULL);
	check(audio_scene_commit_staged(0) == 0, "rename commit", NULL);
	pump_scene();
	check(write_count == 0, "rename still writes no DSP", NULL);
	check(strcmp(audio_scene_get(0)->name, "XY") == 0,
		"rename replaces the complete name",
		audio_scene_get(0)->name);

	/* A guard terminator then a chunk restarts at 0 (the retry
	 * self-heal); extra terminators are padding no-ops. */
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0) == 0, "guard terminator", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x4142) == 0, "chunk after guard restarts", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0) == 0, "terminator", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0) == 0, "padding terminator ignored", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0) == 0, "second padding terminator ignored", NULL);
	check(audio_scene_commit_staged(0) == 0, "guarded rename commit",
		NULL);
	pump_scene();
	check(strcmp(audio_scene_get(0)->name, "AB") == 0,
		"guard + chunks land the guarded name",
		audio_scene_get(0)->name);

	/* A full 16-character name needs no terminator chunk; a 17th
	 * character has no room and is rejected. */
	clear_writes();
	for (int i = 0; i < 8; i++)
		check(audio_scene_stage_param(0,
			SDK_AUDIO_SCENE_PARAM_NAME,
			0x4142u + (uint32_t)i * 0x0202u) == 0,
			fmt("stage full-name chunk %d", i), NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x5152) == -1, "17th character rejected", NULL);
	check(audio_scene_commit_staged(0) == 0, "full-name commit", NULL);
	pump_scene();
	check(strcmp(audio_scene_get(0)->name,
		"ABCDEFGHIJKLMNOP") == 0,
		"16-character name lands NUL-terminated",
		audio_scene_get(0)->name);
	check(write_count == 0,
		"full-name commit still issues zero DSP writes",
		fmt("writes=%d", write_count));

	/* A name riding with a real parameter edit: the diff writes the
	 * parameter, the name rides along. */
	clear_writes();
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_VOLUME,
		70) == 0, "stage volume edit beside a name", NULL);
	check(audio_scene_stage_param(0, SDK_AUDIO_SCENE_PARAM_NAME,
		0x4142) == 0, "stage name beside volume", NULL);
	check(audio_scene_commit_staged(0) == 0, "mixed commit", NULL);
	pump_scene();
	check(write_count == 180,
		"mixed commit writes only the volume ramp (name is free)",
		fmt("writes=%d", write_count));
	check(audio_scene_get(0)->volume == 70 &&
		strcmp(audio_scene_get(0)->name, "AB") == 0,
		"mixed commit lands parameter and name", NULL);

	/* A name-only rename of an INACTIVE slot: consumed without a
	 * machine. */
	clear_writes();
	check(audio_scene_stage_param(3, SDK_AUDIO_SCENE_PARAM_NAME,
		0x4142) == 0, "stage name into inactive slot", NULL);
	check(audio_scene_commit_staged(3) == 0,
		"inactive rename consumed", NULL);
	pump_scene();
	check(write_count == 0,
		"inactive rename never touches the DSP", NULL);
	check(strcmp(audio_scene_get(3)->name, "AB") == 0,
		"inactive slot keeps the staged name",
		audio_scene_get(3)->name);
}

int main(void)
{
	/* Order matters: the gate test observes the pre-init state. */
	test_gate_before_init();
	test_gate_after_init();
	test_accepted_paths_route_through_scene();
	test_staging_at_boundary();
	test_staging_one_step_over();
	test_leg_calibration_weighting();
	test_scene_alone_clamps();
	test_eq_boost_clamps();
	test_baseline_trim_composition();
	test_lease_gain_composition();
	test_silent_chain_leg_clamp();
	test_boot_apply_order();
	test_trim_lifecycle();
	test_runtime_dsp_reload_keeps_trims();
	test_failed_warm_init_drops_session_state();
	test_trim_write_failure_is_transactional();
	test_commit_failure_keeps_staging();
	test_apply_failure_restores_volume();
	test_dispatch_does_not_block();
	test_restore_failure_keeps_staging();
	test_running_failure_keeps_queued_window();
	test_queued_failure_restores_own_window();
	test_running_failure_keeps_queued_baseline();

	test_fast_commit_diff();
	test_fast_commit_failure_keeps_diff();
	test_name_staging();
	test_separation();

	if (failures == 0) {
		printf("audio_scene_test: all tests passed\n");
		return 0;
	}
	printf("audio_scene_test: %d failure(s)\n", failures);
	return 1;
}
