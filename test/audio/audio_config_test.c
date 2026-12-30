/*
 * Host tests for the ZZ9000.CFG audio keys, boot wiring and the
 * persistence writer (plan U5): the audio control-plane key grammar
 * (KTD4) parses into scene state, corrupt or absent keys degrade to
 * the built-in defaults, the save splices its queued audio snapshot into
 * the live file through the temp-then-replace discipline (KTD5), an
 * injected mid-write failure leaves the original intact,
 * a scene above the enforced boundary is rejected before any I/O, and
 * the 4 KiB parse-budget truncation is observable through the query
 * key.
 *
 * Linked like audio_scene_test: the ax.h DSP setters are link-time
 * stubs, and zz_config.c's FatFs calls land in the in-memory mock
 * (fatfs_mock.c) so the atomicity logic runs for real on the host.
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "audio_scene.h"
#include "ax.h"
#include "limiter_parameter.h"
#include "limiter_stub.h"
#include "zz_config.h"

/* ---- link-time stubs for the ax.h DSP setters ---- */

int audio_adau_set_lpf_params(int f0) { (void)f0; return 0; }
int audio_adau_lpf_substep(int f0, int substep)
{
	(void)f0;
	return substep == 10 ? 1 : 0;
}
int audio_adau_set_mixer_vol(int vol1, int vol2)
{
	(void)vol1;
	(void)vol2;
	return 0;
}
int audio_adau_set_prefactor(int pre) { (void)pre; return 0; }
int audio_adau_set_eq_gain(int band, int gain)
{
	(void)band;
	(void)gain;
	return 0;
}
int audio_adau_set_vol_pan(int vol, int pan)
{
	(void)vol;
	(void)pan;
	return 0;
}

int audio_adau_set_vol_pan_side(int side, int vol, int pan)
{
	(void)side; (void)vol; (void)pan; return 0;
}

int audio_adau_eq_substep(int band, int gain, int substep)
{
	(void)band; (void)gain;
	if (substep < 10) return 0;
	return 1;
}
__attribute__((unused)) int audio_adau_safe_mixer_leg(int leg, int value,
	int substep)
{
	(void)leg; (void)value;
	return (substep < 2) ? 0 :
		audio_adau_safeload_latch_result(0);
}

__attribute__((unused)) int audio_adau_safe_vol_pan_side(int side, int vol,
	int pan, int substep)
{
	(void)side; (void)vol; (void)pan;
	return (substep < 2) ? 0 :
		audio_adau_safeload_latch_result(0);
}

__attribute__((unused)) int audio_adau_safe_prefactor(int pre, int substep)
{
	(void)pre;
	return (substep < 4) ? 0 :
		audio_adau_safeload_latch_result(0);
}


int audio_adau_set_mixer_leg(int leg, int value)
{
	(void)leg; (void)value; return 0;
}

int audio_adau_set_separation(int percent) { (void)percent; return 0; }
int audio_adau_separation_substep(int percent, int substep)
{
	(void)percent;
	return substep == 8 ? 1 : 0;
}

/* ---- assertions (suite convention) ---- */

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

/* ---- helpers ---- */

static void parse_str(const char *text)
{
	zz_config_reset();
	zz_config_parse(text, (unsigned)strlen(text));
}

static void scene_of(struct audio_scene_def *def, int lpf, int eq,
	int pref, int vol, int pan)
{
	memset(def, 0, sizeof(*def));
	def->lpf_hz = (uint16_t)lpf;
	for (int i = 0; i < AUDIO_SCENE_EQ_BANDS; i++)
		def->eq[i] = (uint8_t)eq;
	def->prefactor = (uint8_t)pref;
	def->volume = (uint8_t)vol;
	def->pan = (uint8_t)pan;
}

static int save_scene_sync(uint8_t index)
{
	int status = audio_scene_save_start(index);

	if (status != AUDIO_SCENE_SAVE_QUEUED)
		return status;
	while (audio_scene_poll())
		;
	return audio_scene_save_status();
}

static void check_scene(int index, const struct audio_scene_def *want,
	const char *name)
{
	const struct audio_scene_def *got = audio_scene_get(index);

	for (int i = 0; i < AUDIO_SCENE_EQ_BANDS; i++) {
		check(got != NULL && got->eq[i] == want->eq[i],
			fmt("%s eq[%d]", name, i),
			fmt("got=%u want=%u", got ? got->eq[i] : 0,
				want->eq[i]));
	}
	check(got != NULL && got->lpf_hz == want->lpf_hz,
		fmt("%s lpf", name),
		fmt("got=%u want=%u", got ? got->lpf_hz : 0, want->lpf_hz));
	check(got != NULL && got->prefactor == want->prefactor,
		fmt("%s prefactor", name),
		fmt("got=%u want=%u", got ? got->prefactor : 0,
			want->prefactor));
	check(got != NULL && got->volume == want->volume,
		fmt("%s volume", name),
		fmt("got=%u want=%u", got ? got->volume : 0, want->volume));
	check(got != NULL && got->pan == want->pan,
		fmt("%s pan", name),
		fmt("got=%u want=%u", got ? got->pan : 0, want->pan));
	check(got != NULL &&
		strcmp(got->name, want->name) == 0,
		fmt("%s name", name),
		fmt("got='%s' want='%s'", got ? got->name : "?",
			want->name));
}

static unsigned count_substring(const char *text, const char *needle)
{
	unsigned count = 0;
	size_t needle_len = strlen(needle);

	while ((text = strstr(text, needle)) != NULL) {
		count++;
		text += needle_len;
	}
	return count;
}

/* One complete audio block: every one of the 133 audio keys (69
 * parameter keys plus the 64 name-chunk keys), each with a value
 * distinct from the built-in defaults. */
static void parse_full_audio_block(void)
{
	char text[4096];
	int off = 0;

	off += snprintf(text + off, sizeof(text) - off,
		"audio_active = 5\n"
		"audio_baseline = %u\n"
		"audio_limiter = 95\n"
		"audio_ceiling_paula = 48\n"
		"audio_ceiling_ax = 80\n", 170u * 256u + 130u);
	for (int i = 0; i < AUDIO_SCENE_COUNT; i++) {
		/* Scene 0 carries hand-picked packed values; the others a
		 * uniform (100, 0) pair shape. Every scene is named
		 * "CfgTest<N>" as four character chunks plus terminator
		 * and zero padding. */
		unsigned lpf = i == 0 ? 12000u : 8000u + 2000u * (unsigned)i;
		unsigned eq0 = i == 0 ? 12800u : 12800u;
		unsigned eq1 = i == 0 ? 6450u : 12800u;
		unsigned eq2 = i == 0 ? 12900u : 12800u;
		unsigned eq3 = i == 0 ? 100u : 12800u;
		unsigned eq4 = i == 0 ? 51u : 12800u;
		unsigned out = 12900u;
		unsigned pan = i == 0 ? 75u : 40u + (unsigned)i;

		off += snprintf(text + off, sizeof(text) - off,
			"audio_scene%d_lpf = %u\n"
			"audio_scene%d_eq01 = %u\n"
			"audio_scene%d_eq23 = %u\n"
			"audio_scene%d_eq45 = %u\n"
			"audio_scene%d_eq67 = %u\n"
			"audio_scene%d_eq89 = %u\n"
			"audio_scene%d_out = %u\n"
			"audio_scene%d_pan = %u\n"
			"audio_scene%d_nm1 = %u\n"
			"audio_scene%d_nm2 = %u\n"
			"audio_scene%d_nm3 = %u\n"
			"audio_scene%d_nm4 = %u\n"
			"audio_scene%d_nm5 = 0\n"
			"audio_scene%d_nm6 = 0\n"
			"audio_scene%d_nm7 = 0\n"
			"audio_scene%d_nm8 = 0\n",
			i, lpf, i, eq0, i, eq1, i, eq2, i, eq3, i, eq4,
			i, out, i, pan,
			i, 17254u, i, 26452u, i, 25971u, i, 29744u + (unsigned)i,
			i, i, i, i);
	}
	parse_str(text);
}

/* ---- parse: every audio key round-trips into scene state ---- */

static void test_parse_all_audio_keys(void)
{
	const struct zz_config *c;
	struct audio_scene_def want;

	audio_scene_init();
	parse_full_audio_block();
	audio_scene_load_config();

	c = zz_config_get();
	check(c->audio_active == 5 && c->audio_active_present,
		"audio_active parsed", fmt("v=%u", c->audio_active));
	check(c->audio_baseline == 170u * 256u + 130u &&
		c->audio_baseline_present,
		"audio_baseline parsed", fmt("v=%u", c->audio_baseline));
	check(c->audio_ceiling_paula == 48 &&
		c->audio_ceiling_paula_present &&
		c->audio_ceiling_ax == 80 && c->audio_ceiling_ax_present,
		"audio calibration parsed", NULL);
	check(c->audio_limiter == 95 && c->audio_limiter_present,
		"audio limiter parsed", fmt("v=%u", c->audio_limiter));
	check(LIMITER_THRESHOLD_Q23_FROM_HUNDREDTHS(47U) ==
			LIMITER_BOOT_THRESHOLD_Q23 &&
		LIMITER_THRESHOLD_Q23_FROM_HUNDREDTHS(95U) == 7969178U,
		"audio limiter Q23 conversion", NULL);
	for (int i = 0; i < AUDIO_SCENE_COUNT; i++)
		check(c->audio_scene_mask[i] == 0xffffu,
			fmt("scene %d key mask complete", i),
			fmt("mask=0x%x", c->audio_scene_mask[i]));

	check(audio_scene_active_index() == 5, "active scene applied",
		fmt("active=%u", audio_scene_active_index()));
	check(audio_scene_baseline_paula() == 170 &&
		audio_scene_baseline_ax() == 130,
		"baseline applied",
		fmt("paula=%u ax=%u", audio_scene_baseline_paula(),
			audio_scene_baseline_ax()));
	check(audio_scene_ceiling_paula() == 48 &&
		audio_scene_ceiling_ax() == 80,
		"audio calibration applied", NULL);

	/* Scene 0 carries hand-picked packed values; the packed decode is
	 * the point of the check. */
	memset(&want, 0, sizeof(want));
	want.lpf_hz = 12000;
	want.eq[0] = 100; want.eq[1] = 0;    /* eq01 = 12800 */
	want.eq[2] = 50;  want.eq[3] = 50;   /* eq23 = 6450 */
	want.eq[4] = 100; want.eq[5] = 100;  /* eq45 = 12900 */
	want.eq[6] = 0;   want.eq[7] = 100;  /* eq67 = 100 */
	want.eq[8] = 0;   want.eq[9] = 51;   /* eq89 = 51 */
	want.prefactor = 100;                /* out = 12900 */
	want.volume = 100;
	want.pan = 75;
	strcpy(want.name, "CfgTest0");
	check_scene(0, &want, "scene 0");

	/* Scenes 1..7 use one uniform shape with per-scene values. */
	for (int i = 1; i < AUDIO_SCENE_COUNT; i++) {
		scene_of(&want, 8000 + 2000 * i, 50, 100, 100, 40 + i);
		/* eq01..eq89 = 12800 packs (100, 0) for these scenes. */
		for (int k = 0; k < AUDIO_SCENE_EQ_BANDS; k += 2) {
			want.eq[k] = 100;
			want.eq[k + 1] = 0;
		}
		snprintf(want.name, sizeof(want.name), "CfgTest%d", i);
		check_scene(i, &want, fmt("scene %d", i));
	}
}

static void test_absent_and_corrupt_degrade(void)
{
	struct audio_scene_def defaults[AUDIO_SCENE_COUNT];
	struct audio_scene_control_state state;

	audio_scene_init();
	for (int i = 0; i < AUDIO_SCENE_COUNT; i++)
		defaults[i] = *audio_scene_get(i);

	/* Absent: only a valid audio_active line; nothing else changes. */
	parse_str("audio_active = 3\n");
	audio_scene_load_config();
	check(audio_scene_active_index() == 3, "absent keys keep defaults",
		fmt("active=%u", audio_scene_active_index()));
	check(!zz_config_get()->audio_limiter_present,
		"absent limiter keeps boot threshold", NULL);
	check(audio_scene_apply_after_dsp_init() == 0,
		"uncalibrated boot applies its baseline before playback", NULL);
	audio_scene_control_state(&state);
	check(state.ceiling_paula == 48 && state.ceiling_ax == 80 &&
		state.baseline_paula == 36 && state.baseline_ax == 72 &&
		state.trim_paula == 36 && state.trim_ax == 72 &&
		state.ceiling == 160 && !state.trim_bounded,
		"unconfigured boot starts at a balanced 132/160",
		fmt("ceilings=%lu/%lu baseline=%u/%u applied=%u/%u boundary=%lu",
			(unsigned long)state.ceiling_paula,
			(unsigned long)state.ceiling_ax,
			state.baseline_paula, state.baseline_ax,
			state.trim_paula, state.trim_ax,
			(unsigned long)state.ceiling));
	for (int i = 0; i < AUDIO_SCENE_COUNT; i++)
		check_scene(i, &defaults[i], fmt("default scene %d", i));

	/* Corrupt: every value below is out of range or garbage, so the
	 * whole file degrades to defaults without an error path. */
	parse_str(
		"audio_active = 8\n"
		"audio_active = xyz\n"
		"audio_baseline = 70000\n"
		"audio_limiter = 0\n"
		"audio_limiter = 101\n"
		"audio_ceiling_paula = 0\n"
		"audio_ceiling_ax = 4096\n"
		"audio_scene2_lpf = 0\n"
		"audio_scene2_lpf = 23901\n"
		"audio_scene2_eq01 = 13056\n"   /* hi band 102 > 100 */
		"audio_scene2_eq45 = 12928\n"   /* hi band 101 > 100 */
		"audio_scene2_out = 101\n"      /* lo 101 > 100 */
		"audio_scene2_pan = 101\n"
		"audio_scene4_eq23 = -3\n"
		"audio_scene6_lpf\n"
		"audio_scene5_nm1 = 1\n"       /* NUL first char, not a
					       * pure terminator */
		"audio_scene5_nm2 = 2625\n"    /* 0x0a41: control char */
		"audio_scene5_nm3 = 70000\n"
		"audio_scene3_nm1 = 0\n"       /* valid terminator only: an
					       * explicitly emptied name */
		"audio_scene1_nm2 = 8256\n");  /* valid: ' '@0x20,'@' */
	audio_scene_init();
	audio_scene_load_config();
	check(audio_scene_active_index() == 0,
		"corrupt audio_active rejected",
		fmt("active=%u", audio_scene_active_index()));
	check(audio_scene_ceiling_paula() ==
			AUDIO_SCENE_DEFAULT_CEILING_PAULA &&
		audio_scene_ceiling_ax() == AUDIO_SCENE_DEFAULT_CEILING_AX,
		"corrupt calibration pair keeps defaults", NULL);
	check(!zz_config_get()->audio_limiter_present,
		"out-of-range limiter keeps boot threshold", NULL);
	for (int i = 0; i < AUDIO_SCENE_COUNT; i++)
		check_scene(i, &defaults[i], fmt("degraded scene %d", i));
	check(zz_config_get()->audio_scene_mask[2] == 0 &&
		zz_config_get()->audio_scene_mask[4] == 0 &&
		zz_config_get()->audio_scene_mask[5] == 0,
		"corrupt scene keys leave no mask bits", NULL);
	check(strcmp(audio_scene_get(3)->name, "Scene 4") == 0,
		"an explicitly emptied name falls back to the default label",
		audio_scene_get(3)->name);
	check(strcmp(audio_scene_get(1)->name, "Scene 2") == 0,
		"a name group without a leading chunk falls back too",
		audio_scene_get(1)->name);
}

/* ---- save round-trip: the saved file reparses identically ---- */

static void test_save_roundtrip(void)
{
	static struct audio_scene_def written[AUDIO_SCENE_COUNT];
	const char *saved;
	uint16_t present = 0;
	int len;

	mock_fs_reset();
	parse_str(
		"videocap_profile = centered_1080p_60\n"
		"videocap_sample = odd\n"
		"videocap_crop_h = 300\n"
		"videocap_crop_v = 31\n"
		"videocap_phase = -255\n"
		"videocap_c28_phase = -896\n"
		"scanline_mode = 3\n"
		"scanline_parity = 1\n"
		"int2 = on\n"
		"offscreen_bitmaps = off\n"
		"video_overlay = off\n"
		"mac = 68:82:F2:12:34:56\n"
		"hdf = games.hdf\n");

	audio_scene_init();
	for (int i = 0; i < AUDIO_SCENE_COUNT; i++) {
		/* Scene 0 composes below the boundary even with the raised
		 * baseline below, and since the save validates every slot
		 * (R15 all-slot rule), scenes 1..7 are kept within it too. */
		if (i == 0)
			scene_of(&written[0], 23900, 50, 50, 90, 50);
		else
			scene_of(&written[i], 9000 + 1000 * i, 55, 60, 50,
				30 + i);
		/* Every scene carries a saved name: "Slot N" as three
		 * chunks plus a terminator character. */
		snprintf(written[i].name, sizeof(written[i].name),
			"Slot %d", i);
		check(audio_scene_write(i, &written[i]) == 0,
			fmt("scene %d written", i), NULL);
	}
	check(audio_scene_select(4) == 0, "active scene selected", NULL);
	check(audio_scene_set_calibration(512, 1024) == 0,
		"calibration set", NULL);
	check(audio_scene_set_baseline(140, 70) == 0, "baseline set", NULL);
	check(audio_scene_set_separation(70) == 0, "separation set", NULL);

	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK, "save succeeds",
		NULL);

	saved = mock_fs_file("0:/ZZ9000.CFG");
	len = mock_fs_file_len("0:/ZZ9000.CFG");
	check(saved != NULL && len > 0, "file written", fmt("len=%d", len));
	if (!saved)
		return;
	/* The name keys ride along in the emitted file. */
	check(strstr(saved, "audio_scene0_nm1 = ") != NULL &&
		strstr(saved, "audio_scene0_nm4 = ") != NULL,
		"save includes the name keys", NULL);
	check(strstr(saved, "audio_ceiling_paula = 512") != NULL &&
		strstr(saved, "audio_ceiling_ax = 1024") != NULL,
		"save includes calibration keys", NULL);
	check(strstr(saved, "audio_limiter = ") == NULL,
		"save omits an absent limiter key", NULL);
	check(strstr(saved, "audio_separation = 70\n") != NULL,
		"save includes the separation key", NULL);
	/* The saved text must reparse into the same state. */
	zz_config_reset();
	check(zz_config_parse(saved, (unsigned)len) == 146,
		"every key line accepted on reparse", NULL);
	check(zz_config_get()->audio_separation_present &&
		zz_config_get()->audio_separation == 70,
		"separation reparses", NULL);
	audio_scene_init();
	audio_scene_load_config();
	check(audio_scene_separation() == 70,
		"saved separation loads back into the scene state",
		fmt("sep=%u", audio_scene_separation()));
	audio_scene_init();
	audio_scene_load_config();

	const struct zz_config *c = zz_config_get();
	check(c->videocap_output_profile ==
		ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60 &&
		c->videocap_mode_present && c->videocap_shres_present &&
		c->ns_vsync_present,
		"videocap profile round-trips", NULL);
	check(c->videocap_sample == 2 && c->videocap_sample_present,
		"videocap_sample round-trips", NULL);
	check(c->videocap_crop_h == 300 && c->videocap_crop_h_present &&
		c->videocap_crop_v == 31 && c->videocap_crop_v_present,
		"crop round-trips", NULL);
	check(c->videocap_phase == -255 && c->videocap_phase_present &&
		c->videocap_c28_phase == -896 && c->videocap_c28_phase_present,
		"audio save preserves both clock-specific phases", NULL);
	check(c->scanline_mode == 3 && c->scanline_mode_present &&
		c->scanline_parity == 1 && c->scanline_parity_present,
		"scanlines round-trip", NULL);
	check(c->int2 == 1 && c->int2_present, "int2 round-trips", NULL);
	check(c->offscreen_bitmaps == 0 && c->offscreen_bitmaps_present &&
		c->video_overlay == 0 && c->video_overlay_present,
		"feature switches round-trip", NULL);
	check(c->mac_present && c->mac[0] == 0x68 && c->mac[5] == 0x56,
		"mac round-trips", NULL);
	check(c->hdf_present &&
		strcmp(c->hdf_path, "0:/games.hdf") == 0,
		"hdf round-trips", c->hdf_path);

	check(audio_scene_active_index() == 4, "active round-trips",
		fmt("active=%u", audio_scene_active_index()));
	check(audio_scene_baseline_paula() == 140 &&
		audio_scene_baseline_ax() == 70,
		"baseline round-trips", NULL);
	check(audio_scene_ceiling_paula() == 512 &&
		audio_scene_ceiling_ax() == 1024,
		"calibration round-trips", NULL);
	for (int i = 0; i < AUDIO_SCENE_COUNT; i++)
		check_scene(i, &written[i], fmt("round-trip scene %d", i));

	(void)present;
}

/* ---- live CFG splice: preserve non-audio text, replace audio keys ---- */

/* A live CFG that already holds audio_separation must have it replaced,
 * not kept beside the new line: every save used to append another copy. */
static void test_repeated_saves_keep_one_separation_key(void)
{
	static const char live[] =
		"audio_separation = 40\r\n"
		"Audio_Separation = 55\r\n"
		"unknown_key = keep\r\n"
		"# audio_separation = 99\r\n";
	const char *saved;
	int first_len = 0;
	int i;

	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", live);
	audio_scene_init();
	check(audio_scene_set_separation(70) == 0, "separation set", NULL);
	for (i = 0; i < 4; i++) {
		check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
			"repeated save succeeds", fmt("save %d", i));
		saved = mock_fs_file("0:/ZZ9000.CFG");
		if (!saved)
			return;
		if (i == 0)
			first_len = mock_fs_file_len("0:/ZZ9000.CFG");
		check(count_substring(saved, "eparation = ") == 2 &&
			count_substring(saved, "audio_separation = 70\n") == 1,
			"exactly one live separation key per save",
			fmt("save %d: live=%u", i,
				count_substring(saved, "audio_separation = ")));
	}
	check(mock_fs_file_len("0:/ZZ9000.CFG") == first_len,
		"repeated saves do not grow the file",
		fmt("first=%d now=%d", first_len,
			mock_fs_file_len("0:/ZZ9000.CFG")));
	check(strstr(saved, "unknown_key = keep") != NULL,
		"foreign keys survive", NULL);
}

static void test_save_splices_live_config(void)
{
	static const char live[] =
		"# hand-written comment\r\n"
		"unknown_key = keep\r\n"
		"\r\n"
		"  VIDEOCAP_SAMPLE = even   # keep this spelling\r\n"
		"audio_active = 1\r\n"
		"Audio_Limiter = 95\r\n"
		"Audio_Scene0_LPF = 12000\r\n"
		"audio_activex = 1\r\n"
		"# audio_active = 1\r\n"
		"last_unknown = no newline";
	static const char kept_prefix[] =
		"# hand-written comment\r\n"
		"unknown_key = keep\r\n"
		"\r\n"
		"  VIDEOCAP_SAMPLE = even   # keep this spelling\r\n"
		"audio_activex = 1\r\n"
		"# audio_active = 1\r\n"
		"last_unknown = no newline\n";
	struct audio_scene_def queued, later;
	const char *saved;
	int guard = 0;

	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", live);
	parse_str("audio_limiter = 95\nvideocap_sample = odd\nscanline_mode = 1\n");
	audio_scene_init();
	scene_of(&queued, 12345, 50, 50, 50, 50);
	scene_of(&later, 8000, 50, 50, 50, 50);
	check(audio_scene_write(0, &queued) == 0, "queued scene writes", NULL);
	while (audio_scene_poll() && ++guard < 2000)
		;
	check(guard < 2000, "queued scene commit settles", NULL);

	check(audio_scene_save_start(0) == AUDIO_SCENE_SAVE_QUEUED,
		"live splice save queues", NULL);
	check(audio_scene_write(0, &later) == 0,
		"later scene edit queues after save snapshot", NULL);
	guard = 0;
	while (audio_scene_poll() && ++guard < 4000)
		;
	check(guard < 4000 && audio_scene_save_status() == AUDIO_SCENE_SAVE_OK,
		"live splice save settles", NULL);

	saved = mock_fs_file("0:/ZZ9000.CFG");
	check(saved != NULL &&
		memcmp(saved, kept_prefix, strlen(kept_prefix)) == 0,
		"comments, blanks, unknown keys and CRLF survive verbatim",
		saved ? saved : "(none)");
	check(saved != NULL && strstr(saved, "videocap_sample = odd") == NULL,
		"cold-boot non-audio value is not restored", NULL);
	check(saved != NULL && strstr(saved, "Audio_Scene0_LPF = 12000") == NULL,
		"old mixed-case audio key is removed", NULL);
	check(saved != NULL &&
		count_substring(saved, "\naudio_active = ") == 1 &&
		count_substring(saved, "\naudio_scene0_lpf = ") == 1,
		"audio keys are replaced once", NULL);
	check(saved != NULL &&
		count_substring(saved, "\naudio_limiter = ") == 1 &&
		strstr(saved, "audio_limiter = 95\n") != NULL,
		"save preserves configured limiter key", NULL);
	check(saved != NULL &&
		strstr(saved, "audio_scene0_lpf = 12345\n") != NULL &&
		strstr(saved, "audio_scene0_lpf = 8000\n") == NULL,
		"save keeps its queued audio snapshot", NULL);
	check(saved != NULL && strstr(saved, "audio_activex = 1\r\n") != NULL &&
		strstr(saved, "# audio_active = 1\r\n") != NULL,
		"audio-like comments and prefixes stay", NULL);
}

static void test_save_live_file_limit(void)
{
	static char live[ZZ_CONFIG_MAX_SIZE + 1];
	unsigned off = 0;
	int len;

	for (int i = 0; i < 463; i++) {
		memcpy(live + off, "audio_active = 0\n",
			sizeof("audio_active = 0\n") - 1);
		off += sizeof("audio_active = 0\n") - 1;
	}
	for (int i = 0; i < 16; i++) {
		memcpy(live + off, "audio_baseline = 0\n",
			sizeof("audio_baseline = 0\n") - 1);
		off += sizeof("audio_baseline = 0\n") - 1;
	}
	memcpy(live + off, "audio_active = 0",
		sizeof("audio_active = 0") - 1);
	off += sizeof("audio_active = 0") - 1;
	check(off == ZZ_CONFIG_MAX_SIZE - 1,
		"8191-byte audio-only fixture has the boundary length", NULL);
	live[off] = 0;

	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", live);
	parse_str("videocap_sample = odd\n");
	audio_scene_init();
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
		"8191-byte live CFG splices", NULL);

	live[off++] = '\n';
	live[off] = 0;
	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", live);
	parse_str("videocap_sample = odd\n");
	audio_scene_init();
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_IO_ERROR,
		"8192-byte live CFG reports IO error", NULL);
	len = mock_fs_file_len("0:/ZZ9000.CFG");
	check(len == ZZ_CONFIG_MAX_SIZE &&
		memcmp(mock_fs_file("0:/ZZ9000.CFG"), live, sizeof(live)) == 0,
		"8192-byte live CFG stays untouched", NULL);
}

static void test_save_no_file_uses_legacy_fallback(void)
{
	const char *saved;

	mock_fs_reset();
	parse_str("videocap_sample = even\n");
	audio_scene_init();
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
		"no-file save succeeds through fallback", NULL);
	saved = mock_fs_file("0:/ZZ9000.CFG");
	check(saved != NULL &&
		strncmp(saved, "# ZZ9000.CFG written by the firmware audio "
			"Save; comments are not preserved\n",
			strlen("# ZZ9000.CFG written by the firmware audio "
				"Save; comments are not preserved\n")) == 0 &&
		strstr(saved, "videocap_sample = even\n") != NULL &&
		strstr(saved, "audio_active = 0\n") != NULL,
		"no-file output keeps the previous serializer form", NULL);
}

/* A scene save keeps the owner's hdmi_audio choice, and does not add the
 * key to a file that never had it: both when it splices into the live file
 * and when it has to regenerate a missing one from the parsed state. */
static void test_save_keeps_hdmi_audio_choice(void)
{
	static const struct {
		const char *boot;
		uint16_t present;
		uint16_t value;
	} cases[] = {
		{ "int2 = on\n", 0, 0 },
		{ "int2 = on\nhdmi_audio = off\n", 1, 0 },
		{ "int2 = on\nhdmi_audio = on\n", 1, 1 },
	};

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		for (int live = 0; live < 2; live++) {
			const char *saved;
			uint16_t present = 2, value;

			mock_fs_reset();
			if (live)
				mock_fs_set_file("0:/ZZ9000.CFG", cases[i].boot);
			parse_str(cases[i].boot);
			audio_scene_init();
			check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
				"hdmi_audio save succeeds",
				fmt("case=%u live=%d", i, live));
			saved = mock_fs_file("0:/ZZ9000.CFG");
			if (!saved)
				continue;
			parse_str(saved);
			value = zz_config_query(ZZ_CONFIG_KEY_HDMI_AUDIO,
				&present);
			check(present == cases[i].present &&
				value == cases[i].value &&
				zz_config_get()->int2 == 1,
				"saved file keeps the hdmi_audio choice",
				fmt("case=%u live=%d present=%u value=%u", i,
					live, present, value));
		}
	}
}

/* Every videocap_profile name must regenerate canonically. */
static void test_save_regenerates_every_profile_name(void)
{
	static const char *names[] = {
		"full_60", "full_exact", "filtered_60", "filtered_pal",
		"filtered_pal_exact", "filtered_ntsc_exact",
		"centered_1080p_60"
	};
	char line[64];

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		const char *saved;

		snprintf(line, sizeof(line), "videocap_profile = %s\n",
			names[i]);
		parse_str(line);
		audio_scene_init();
		mock_fs_reset();
		check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
			fmt("save with profile %s", names[i]), NULL);
		saved = mock_fs_file("0:/ZZ9000.CFG");
		snprintf(line, sizeof(line), "videocap_profile = %s\n",
			names[i]);
		check(saved != NULL && strstr(saved, line) != NULL,
			fmt("profile %s regenerates canonically", names[i]),
			saved ? saved : "(none)");
	}
}

/* ---- budget: 8 scenes + all documented keys fit the 4 KiB cap ---- */

static void test_save_budget(void)
{
	struct audio_scene_def wide;
	const char *saved;
	int len;

	mock_fs_reset();
	parse_str(
		"videocap_profile = centered_1080p_60\n"
		"videocap_sample = odd\n"
		"videocap_crop_h = 4095\n"
		"videocap_crop_v = 4095\n"
		"videocap_phase = -255\n"
		"videocap_c28_phase = -896\n"
		"scanline_mode = 3\n"
		"scanline_parity = 1\n"
		"int2 = on\n"
		"offscreen_bitmaps = off\n"
		"video_overlay = off\n"
		"mac = 68:82:F2:12:34:56\n"
		"hdf = maximum-length.hdf\n");
	audio_scene_init();
	/* Scenes 1..7 serialize at wide boundary-safe values (five-digit
	 * lpf, four-digit packed pairs, three-digit pan) and a full
	 * 16-character name (five-digit name chunks), so the budget sees
	 * the largest possible audio block. The all-slot save validation
	 * (R15) rejects any over-boundary scene, so the range-widest
	 * eq/prefactor/volume 100 shape can never reach the writer
	 * anymore. */
	scene_of(&wide, 23900, 60, 50, 50, 100);
	strcpy(wide.name, "WidestLegalScene");
	for (int i = 1; i < AUDIO_SCENE_COUNT; i++)
		check(audio_scene_write(i, &wide) == 0,
			fmt("wide scene %d written", i), NULL);
	check(audio_scene_select(0) == 0, "scene 0 active", NULL);

	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
		"widest legal state saves", NULL);
	len = mock_fs_file_len("0:/ZZ9000.CFG");
	saved = mock_fs_file("0:/ZZ9000.CFG");
	check(len > 0 && (unsigned)len < ZZ_CONFIG_MAX_SIZE,
		"serialized size fits the parse budget",
		fmt("len=%d cap=%u", len, (unsigned)ZZ_CONFIG_MAX_SIZE));
	printf("audio_config: serialized 8 scenes + all keys = %d bytes "
	       "(cap %u)\n", len, (unsigned)ZZ_CONFIG_MAX_SIZE);

	zz_config_reset();
	check(saved != NULL &&
		zz_config_parse(saved, (unsigned)len) == 146,
		"widest file reparses with every key accepted", NULL);
}

/* ---- atomicity: injected mid-write failure leaves the original ---- */

static void test_save_midwrite_failure(void)
{
	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "scanline_mode = 2\n");
	parse_str("scanline_mode = 2\n");
	audio_scene_init();

	mock_fail_write(1);
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_IO_ERROR,
		"mid-write failure surfaces IO error", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
		strcmp(mock_fs_file("0:/ZZ9000.CFG"), "scanline_mode = 2\n")
			== 0,
		"original file intact after mid-write failure", NULL);
	check(mock_fs_file("0:/ZZCFG.TMP") != NULL,
		"partial temp file left for the reset hook", NULL);

	/* The Amiga-reset hook drops the junk temp (fw_update_reset's
	 * CFG counterpart); the original is untouched either way. */
	zz_config_save_reset();
	check(mock_fs_file("0:/ZZCFG.TMP") == NULL,
		"reset hook drops the partial temp", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
		strcmp(mock_fs_file("0:/ZZ9000.CFG"), "scanline_mode = 2\n")
			== 0,
		"original still intact after reset hook", NULL);

	/* The next save cleans its own stale temp and succeeds. */
	mock_fail_write(0);
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
		"next save recovers", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
		strstr(mock_fs_file("0:/ZZ9000.CFG"),
			"scanline_mode = 2\n") != NULL,
		"regenerated file keeps the parsed non-audio keys", NULL);
	check(mock_fs_file("0:/ZZCFG.TMP") == NULL,
		"successful save leaves no temp", NULL);
	check(mock_fs_file("0:/ZZ9000.BAK") != NULL &&
		strcmp(mock_fs_file("0:/ZZ9000.BAK"),
			"scanline_mode = 2\n") == 0,
		"previous file kept as ZZ9000.BAK", NULL);
}

static void test_save_rename_failure_restores_original(void)
{
	/* Commit rename (temp -> ZZ9000.CFG) fails: the original was
	 * already moved to ZZ9000.BAK and must come back. */
	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "int2 = on\n");
	parse_str("int2 = on\n");
	audio_scene_init();
	mock_fail_rename(2);
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_IO_ERROR,
		"commit rename failure surfaces IO error", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
		strcmp(mock_fs_file("0:/ZZ9000.CFG"), "int2 = on\n") == 0,
		"original restored after commit rename failure", NULL);

	/* Backup rename fails first: nothing was touched yet. */
	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "int2 = on\n");
	parse_str("int2 = on\n");
	audio_scene_init();
	mock_fail_rename(1);
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_IO_ERROR,
		"backup rename failure surfaces IO error", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
		strcmp(mock_fs_file("0:/ZZ9000.CFG"), "int2 = on\n") == 0,
		"original untouched after backup rename failure", NULL);
}

/* ---- non-blocking machine: QUEUED start, one-call steps, BUSY guard ---- */

static void test_save_nonblocking_machine(void)
{
	int writes_before;
	int guard = 0;
	char raw[64];
	uint32_t raw_len = 0;
	int saw_rename_gap = 0;

	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "int2 = on\n");
	parse_str("int2 = on\n");
	audio_scene_init();

	check(audio_scene_save_status() == AUDIO_SCENE_SAVE_OK,
		"boot save status is idle", NULL);
	check(audio_scene_save_start(0) == AUDIO_SCENE_SAVE_QUEUED,
		"save start queues the machine", NULL);
	check(audio_scene_save_status() == AUDIO_SCENE_SAVE_QUEUED,
		"status reports queued while running", NULL);
	check(audio_scene_save_start(0) == AUDIO_SCENE_SAVE_BUSY,
		"second start while running is refused BUSY", NULL);
	check(audio_scene_save_start(200) == -1,
		"invalid index still rejected while running", NULL);

	/* The live file is opened and read before the atomic writer starts.
	 * Every poll still advances no more than one FatFs call; wait for
	 * the first sector write, then prove it was exactly one call. */
	writes_before = mock_write_calls();
	guard = 0;
	while (mock_write_calls() == writes_before && audio_scene_poll() &&
			++guard < 100)
		;
	check(guard < 100 && mock_fs_file("0:/ZZ9000.CFG") != NULL &&
		strcmp(mock_fs_file("0:/ZZ9000.CFG"), "int2 = on\n") == 0,
		"live read leaves the original untouched before writing", NULL);
	check(mock_write_calls() - writes_before == 1,
		"one poll performs one write call",
		fmt("writes=%d", mock_write_calls() - writes_before));
	check(mock_fs_file_len("0:/ZZCFG.TMP") <= 512,
		"first chunk is at most one sector",
		fmt("len=%d", mock_fs_file_len("0:/ZZCFG.TMP")));

	/* Driving the poll to idle completes the sequence; the audio
	 * block lands in more than one chunk (the 4 KiB budget shape). */
	writes_before = mock_write_calls();
	while (audio_scene_poll() && ++guard < 2000)
		;
	check(guard < 2000, "machine settles within the guard", NULL);
	check(mock_write_calls() - writes_before >= 2,
		"the text is written in multiple chunks",
		fmt("writes=%d", mock_write_calls() - writes_before));
	check(audio_scene_save_status() == AUDIO_SCENE_SAVE_OK,
		"settled status is OK", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
		strstr(mock_fs_file("0:/ZZ9000.CFG"),
			"audio_scene0_lpf") != NULL,
		"poll-driven save persists the audio block", NULL);
	check(mock_fs_file("0:/ZZCFG.TMP") == NULL,
		"successful machine leaves no temp", NULL);

	/* A mid-write failure through the machine: IO_ERROR settles, the
	 * original is intact, the partial temp stays for the reset hook,
	 * and the next save cleans its own stale temp. */
	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "int2 = on\n");
	parse_str("int2 = on\n");
	audio_scene_init();
	mock_fail_write(1);
	check(audio_scene_save_start(0) == AUDIO_SCENE_SAVE_QUEUED,
		"failing save still queues", NULL);
	guard = 0;
	while (audio_scene_poll() && ++guard < 2000)
		;
	check(audio_scene_save_status() == AUDIO_SCENE_SAVE_IO_ERROR,
		"injected write failure settles IO_ERROR", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
		strcmp(mock_fs_file("0:/ZZ9000.CFG"), "int2 = on\n") == 0,
		"original intact after machine write failure", NULL);
	check(mock_fs_file("0:/ZZCFG.TMP") != NULL,
		"partial temp left for the reset hook", NULL);
	mock_fail_write(0);
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
		"next save recovers after the failed machine", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
		strstr(mock_fs_file("0:/ZZ9000.CFG"), "audio_active") != NULL,
		"recovered save persists the audio block", NULL);

	/* A warm reset may land between poll steps. The storage reset hook
	 * also closes the new live-file reader before the scene machine
	 * settles, so a future save is not refused BUSY. */
	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "int2 = on\n");
	parse_str("int2 = on\n");
	audio_scene_init();
	check(audio_scene_save_start(0) == AUDIO_SCENE_SAVE_QUEUED,
		"reset-interrupted save queues", NULL);
	(void)audio_scene_poll(); /* recovery */
	(void)audio_scene_poll(); /* open live CFG */
	zz_config_save_reset();
	guard = 0;
	while (audio_scene_poll() && ++guard < 10)
		;
	check(audio_scene_save_status() == AUDIO_SCENE_SAVE_IO_ERROR,
		"reset interruption settles IO_ERROR", NULL);
	check(mock_fs_file("0:/ZZCFG.TMP") == NULL,
		"reset hook removes the interrupted temp", NULL);
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
		"save restarts after reset cleanup", NULL);

	/* Reset and raw-read coverage for the atomic rename gap: after
	 * live -> BAK but before TMP -> live, readers must see the old
	 * snapshot and reset must restore it. */
	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "int2 = on\n");
	parse_str("int2 = on\n");
	audio_scene_init();
	check(audio_scene_save_start(0) == AUDIO_SCENE_SAVE_QUEUED,
		"rename-gap save queues", NULL);
	guard = 0;
	while (audio_scene_poll() && ++guard < 100) {
		if (mock_fs_file("0:/ZZ9000.CFG") == NULL &&
				mock_fs_file("0:/ZZ9000.BAK") != NULL) {
			saw_rename_gap = 1;
			break;
		}
	}
	check(saw_rename_gap, "save reaches the backup-only rename gap",
		NULL);
	memset(raw, 0, sizeof(raw));
	check(zz_config_read_raw(raw, sizeof(raw), &raw_len) ==
			ZZ_CONFIG_FILE_OK &&
			raw_len == strlen("int2 = on\n") &&
			memcmp(raw, "int2 = on\n", raw_len) == 0,
		"raw read falls back to the coherent backup in the gap", NULL);
	zz_config_save_reset();
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
			strcmp(mock_fs_file("0:/ZZ9000.CFG"),
				"int2 = on\n") == 0,
		"reset restores live CFG from the moved backup", NULL);
	guard = 0;
	while (audio_scene_poll() && ++guard < 10)
		;
	check(audio_scene_save_status() == AUDIO_SCENE_SAVE_IO_ERROR,
		"rename-gap reset settles the save IO_ERROR", NULL);
	check(mock_fs_file("0:/ZZCFG.TMP") == NULL,
		"rename-gap reset drops the abandoned temp", NULL);

	/* If reset's best-effort BAK restore itself fails, the next save
	 * retries that recovery as its first polled operation -- never in
	 * audio_scene_save_start's mailbox context. */
	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "int2 = on\n");
	parse_str("int2 = on\n");
	audio_scene_init();
	check(audio_scene_save_start(0) == AUDIO_SCENE_SAVE_QUEUED,
		"orphan-backup save queues", NULL);
	guard = 0;
	saw_rename_gap = 0;
	while (audio_scene_poll() && ++guard < 100) {
		if (mock_fs_file("0:/ZZ9000.CFG") == NULL &&
				mock_fs_file("0:/ZZ9000.BAK") != NULL) {
			saw_rename_gap = 1;
			break;
		}
	}
	check(saw_rename_gap, "orphan-backup case reaches rename gap",
		NULL);
	mock_fail_rename(2); /* rename #1 moved live; reset restore is #2 */
	zz_config_save_reset();
	check(mock_fs_file("0:/ZZ9000.CFG") == NULL &&
			mock_fs_file("0:/ZZ9000.BAK") != NULL,
		"failed reset restore leaves the coherent backup available",
		NULL);
	mock_fail_rename(0);
	guard = 0;
	while (audio_scene_poll() && ++guard < 10)
		;
	check(audio_scene_save_start(0) == AUDIO_SCENE_SAVE_QUEUED,
		"next save queues orphan-backup recovery", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") == NULL,
		"save start performs no synchronous backup rename", NULL);
	(void)audio_scene_poll();
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL &&
			strcmp(mock_fs_file("0:/ZZ9000.CFG"),
				"int2 = on\n") == 0,
		"first polled step restores the orphaned backup", NULL);
	guard = 0;
	while (audio_scene_poll() && ++guard < 100)
		;
	check(audio_scene_save_status() == AUDIO_SCENE_SAVE_OK,
		"save completes after polled backup recovery", NULL);

	/* SAVE_WAIT_COMMIT is not writer work and must not consume the
	 * writer budget. Continuous legal edits can keep coalescing DSP
	 * commits for longer than that budget without failing the save. */
	mock_fs_reset();
	audio_scene_init();
	check(audio_scene_set_baseline(35, 71) == 0,
		"long-wait baseline commit starts", NULL);
	check(audio_scene_save_start(0) == AUDIO_SCENE_SAVE_QUEUED,
		"save waits behind the baseline commit", NULL);
	for (int i = 0; i < 1100; i++) {
		check(audio_scene_set_baseline(35,
				(uint8_t)(71 + (i & 1))) == 0,
			"coalesced baseline edit", NULL);
		(void)audio_scene_poll();
	}
	check(audio_scene_save_status() == AUDIO_SCENE_SAVE_QUEUED,
		"long commit wait does not exhaust the writer budget", NULL);
	guard = 0;
	while (audio_scene_poll() && ++guard < 2000)
		;
	check(audio_scene_save_status() == AUDIO_SCENE_SAVE_OK,
		"save completes after the coalesced commits settle", NULL);
}

/* ---- validation: over-boundary scene never reaches the writer ---- */

static void test_save_rejects_over_boundary(void)
{
	struct audio_scene_def loud;

	mock_fs_reset();
	audio_scene_init();
	scene_of(&loud, 23900, 50, 100, 100, 50); /* +12 dB master boost */
	check(audio_scene_write(1, &loud) == 0, "loud scene stored", NULL);

	check(save_scene_sync(1) == AUDIO_SCENE_SAVE_REJECTED,
		"over-boundary scene rejected at save", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") == NULL &&
		mock_fs_file("0:/ZZCFG.TMP") == NULL,
		"rejected save writes nothing", NULL);
	check(save_scene_sync(200) == -1, "invalid scene index rejected",
		NULL);
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_REJECTED,
		"cross-slot: an over-boundary scene rejects every save",
		NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") == NULL &&
		mock_fs_file("0:/ZZCFG.TMP") == NULL,
		"cross-slot rejection still writes nothing", NULL);

	/* Back within bounds everywhere: the save goes through. */
	audio_scene_init();
	check(save_scene_sync(0) == AUDIO_SCENE_SAVE_OK,
		"save proceeds once every slot is within bounds", NULL);
	check(mock_fs_file("0:/ZZ9000.CFG") != NULL,
		"recovered save persists the CFG", NULL);
}

/* ---- truncation: the 8 KiB overflow is queryable ---- */

static void test_truncation_query_key(void)
{
	static char big[8600];
	uint16_t present = 0;
	unsigned off = 0;

	/* A file past the parse budget with audio keys in the ignored
	 * tail. */
	while (off < 8320) {
		big[off++] = '#';
		for (int i = 0; i < 78; i++)
			big[off++] = 'x';
		big[off++] = '\n';
	}
	memcpy(big + off, "audio_active = 7\n", 17);
	off += 17;

	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", big);
	check(zz_config_load() == 0, "oversized file still loads", NULL);
	check(zz_config_query(ZZ_CONFIG_KEY_AUDIO_TRUNCATED, &present) == 1 &&
		present == 1,
		"truncation query key reports the ignored tail",
		fmt("v=%u present=%u",
			zz_config_query(ZZ_CONFIG_KEY_AUDIO_TRUNCATED, NULL),
			present));

	audio_scene_init();
	audio_scene_load_config();
	check(audio_scene_active_index() == 0,
		"truncated audio keys do not apply",
		fmt("active=%u", audio_scene_active_index()));

	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "videocap_sample = even\n");
	check(zz_config_load() == 0, "small file loads", NULL);
	check(zz_config_query(ZZ_CONFIG_KEY_AUDIO_TRUNCATED, &present) == 0 &&
		present == 1,
		"small file reports no truncation",
		fmt("v=%u present=%u",
			zz_config_query(ZZ_CONFIG_KEY_AUDIO_TRUNCATED, NULL),
			present));

	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", "videocap_sample = even\n");
	check(zz_config_load() == 0, "small file loads", NULL);
	check(zz_config_query(ZZ_CONFIG_KEY_AUDIO_TRUNCATED, &present) == 0 &&
		present == 1,
		"small file reports no truncation",
		fmt("v=%u present=%u",
			zz_config_query(ZZ_CONFIG_KEY_AUDIO_TRUNCATED, NULL),
			present));

	mock_fs_reset();
	zz_config_reset();
	zz_config_load();
	present = 1;
	(void)zz_config_query(ZZ_CONFIG_KEY_AUDIO_TRUNCATED, &present);
	check(present == 0, "no file: truncation key absent", NULL);
}

/* The shipped sample must fit the parse budget so every documented
 * key stays loadable (the restructure under the 4 KiB cap). */
static void test_sample_file_parses_fully(void)
{
	static char sample[8192];
	FILE *f = fopen("../../ZZ9000.CFG", "rb");
	size_t n;
	uint16_t present = 0;

	check(f != NULL, "shipped ZZ9000.CFG sample present", NULL);
	if (!f)
		return;
	n = fread(sample, 1, sizeof(sample) - 1, f);
	fclose(f);
	sample[n] = 0;
	check((unsigned)n < ZZ_CONFIG_MAX_SIZE,
		"sample fits the parse budget",
		fmt("len=%u cap=%u", (unsigned)n,
			(unsigned)ZZ_CONFIG_MAX_SIZE));

	mock_fs_reset();
	mock_fs_set_file("0:/ZZ9000.CFG", sample);
	check(zz_config_load() == 0, "sample loads", NULL);
	check(zz_config_query(ZZ_CONFIG_KEY_AUDIO_TRUNCATED, &present) == 0 &&
		present == 1,
		"sample loads without truncation", NULL);

}

int main(void)
{
	mock_fs_reset();
	test_parse_all_audio_keys();
	test_absent_and_corrupt_degrade();
	test_save_roundtrip();
	test_save_splices_live_config();
	test_repeated_saves_keep_one_separation_key();
	test_save_live_file_limit();
	test_save_no_file_uses_legacy_fallback();
	test_save_keeps_hdmi_audio_choice();
	test_save_regenerates_every_profile_name();
	test_save_budget();
	test_save_midwrite_failure();
	test_save_rename_failure_restores_original();
	test_save_nonblocking_machine();
	test_save_rejects_over_boundary();
	test_truncation_query_key();
	test_sample_file_parses_fully();

	if (failures) {
		printf("%d failure(s)\n", failures);
		return 1;
	}
	printf("audio_config: all checks passed\n");
	return 0;
}
