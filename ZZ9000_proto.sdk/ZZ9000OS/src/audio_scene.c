/*
 * Firmware-authoritative audio control plane arbiter (plan U2, KTD2):
 * scene state, split authority, gain staging against the enforced
 * saturation boundary, and -- since U3 -- the per-direction metering
 * accumulators with coherent snapshots (KTD3). Since U4 it also owns
 * the staged-edit drafts and the single KTD7 glitch-free commit path
 * (fade -> ordered verified writes -> restore) that every
 * master-chain change funnels through; that commit runs as an
 * incremental state machine driven by audio_scene_poll(), one DSP
 * setter call per call, so the dispatch path never blocks on the
 * ~170-transaction I2C sequence. Live edits (staged SCENE_WRITE
 * commits, baseline changes) run that machine differentially: only
 * the parameters that differ from the last applied state, with no
 * fade, so a parameter drag costs one setter call per change. The
 * scene save runs the same way: audio_scene_poll() drives the
 * temp-then-replace SD sequence one FatFs call per step (the
 * non-blocking save machine below), so a stalled card can no longer
 * freeze the service loop.
 *
 * Holds the scene state, the operator baseline balance, per-owner
 * source trims, the enforced saturation boundary, and the
 * gain-reduction telemetry accumulator. Every master-chain write
 * reaches the ADAU1701 through this module's calls into the ax.h
 * setters -- the legacy register path is gated by
 * audio_scene_register_write_blocked() in main.c (R2).
 *
 * Metering (U3, KTD3): per-direction single-writer volatile
 * accumulators fed by the audio formatter ISRs through bounded
 * per-period scans, and seqlock-framed coherent snapshots consumed by
 * the meter-read dispatch. See the metering section below.
 *
 * Gain staging (R7) weights Paula by ceiling_ax/ceiling_paula,
 * clamps each leg to its configured ceiling, then bounds the
 * weighted mix after scene prefactor, volume and worst positive EQ
 * gain. The conservative 48/80 fallback came from one measured R1
 * card; it reduces first-run gain but is not a clean guarantee across
 * board revisions. Saved per-card values remain authoritative.
 *
 * Host tests link this file without ax.c and provide recording DSP
 * setters (test/audio/audio_scene_test.c).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "audio_dsp_gain.h"
#include "audio_scene.h"
#include "sdk_mailbox.h"
#include "zz_config.h"
#include "ax.h"
#include "audio_limiter_bench.h"

/* LPF cutoff range accepted in scene definitions (23900 Hz is the
 * DSP default; above it approaches the 48 kHz Nyquist). */
#define LPF_HZ_MIN 1
#define LPF_HZ_MAX 23900

/*
 * Fixed scene slots. Slot 0 has LPF 23900, unity EQ/prefactor and
 * full volume. Boot loads either a saved baseline or a parity preset
 * derived from the configured ceilings, after audio_adau_init's
 * temporary 36/72 mixer setup. Names never join the DSP write set.
 */
static const struct audio_scene_def default_scenes[AUDIO_SCENE_COUNT] = {
	{ 23900, { 50, 50, 50, 50, 50, 50, 50, 50, 50, 50 }, 50, 100, 50, "Scene 1" },
	{ 23900, { 50, 50, 50, 50, 50, 50, 50, 50, 50, 50 }, 50, 80, 50, "Scene 2" },
	{ 16000, { 55, 55, 50, 50, 50, 50, 50, 50, 50, 50 }, 50, 75, 50, "Scene 3" },
	{ 18000, { 50, 50, 50, 50, 50, 50, 55, 55, 50, 50 }, 50, 75, 50, "Scene 4" },
	{ 23900, { 50, 50, 50, 50, 50, 50, 50, 50, 50, 50 }, 60, 70, 50, "Scene 5" },
	{ 12000, { 45, 45, 50, 50, 50, 50, 50, 50, 45, 45 }, 50, 90, 50, "Scene 6" },
	{ 23900, { 50, 50, 50, 50, 50, 50, 50, 50, 50, 50 }, 55, 75, 50, "Scene 7" },
	{ 23900, { 50, 50, 50, 50, 50, 50, 50, 50, 50, 50 }, 50, 60, 50, "Scene 8" },
};

static struct audio_scene_def scenes[AUDIO_SCENE_COUNT];
static uint8_t active_scene_index;
static uint8_t baseline_paula = AUDIO_SCENE_DEFAULT_BASELINE_PAULA;
static uint8_t baseline_ax = AUDIO_SCENE_DEFAULT_BASELINE_AX;
static uint16_t ceiling_paula = AUDIO_SCENE_DEFAULT_CEILING_PAULA;
static uint16_t ceiling_ax = AUDIO_SCENE_DEFAULT_CEILING_AX;
/* Stereo separation percent: an operator setting like the baseline,
 * not part of a scene; it applies to the whole card output. */
static uint8_t separation = AUDIO_SCENE_DEFAULT_SEPARATION;

struct trim_state {
	int16_t paula;
	int16_t ax;
};

static struct trim_state trims[AUDIO_SCENE_OWNER_SLOTS];
static uint8_t owner_participating[AUDIO_SCENE_OWNER_SLOTS];

struct scene_staging {
	struct audio_scene_def draft;
	int has_draft; /* params staged for this scene, uncommitted */
	/* NAME accumulator state (the label is staged chunk by chunk):
	 * chunks counts two-char chunks already written into draft.name,
	 * open is set once the first chunk cleared the name, and closed
	 * is set by the terminator chunk. */
	uint8_t name_chunks;
	uint8_t name_open;
	uint8_t name_closed;
};

static struct scene_staging staging[AUDIO_SCENE_COUNT];
static uint8_t staged_baseline_paula;
static uint8_t staged_baseline_ax;
static int baseline_staged;
static uint16_t staged_ceiling_paula;
static uint16_t staged_ceiling_ax;
static int calibration_staged;
static uint8_t staged_separation;
static int separation_staged;

/* ---- incremental commit machine (P1: the dispatch path never
 * blocks on I2C) ---- */

/*
 * The KTD7 write sequence (fade -> LPF -> ten EQ bands -> prefactor
 * -> mixer legs -> restore) is ~170 verified I2C transactions at
 * 100 kHz. Running it inline in the mailbox dispatch stalled core 0
 * long enough for ZZ9KCall clients to time out. The commit is
 * therefore an incremental state machine: the dispatch entry
 * points validate, update the live tables, start the machine and
 * return immediately; audio_scene_poll() -- called once per main
 * loop iteration -- advances it by at most ONE setter call, so the
 * steps interleave with the per-period AHI traffic.
 * The machine works on a snapshot taken at start (scene definition,
 * resolved volume, composed mixer stage), so table edits that arrive
 * mid-flight can never tear the running sequence: they coalesce into
 * a pending target that a fresh machine applies when this one
 * reaches its terminal state.
 *
 * Differential mode (the fast path): a live single-parameter edit --
 * a staged SCENE_WRITE commit or a direct baseline change -- runs
 * the same machine with a todo list of only the parameters that
 * differ from the last successfully applied state: no fade, no
 * restore, one setter per changed parameter. Scene selects and DSP
 * re-inits keep the full fade-commit-restore sequence above (they
 * replace the whole chain at once), so a slider drag no longer
 * multiplies into fifteen-write machines that starve the Zorro
 * service loop.
 */
enum commit_phase {
	COMMIT_FADE,         /* verified fade of the output to zero */
	COMMIT_FAST,         /* differential: the changed parameters only */
	COMMIT_LPF_RECOVER, /* overwrite abandoned safeload slots first */
	COMMIT_SEP_RECOVER, /* overwrite abandoned separation slots first */
	COMMIT_LPF,
	COMMIT_EQ,           /* eq_band in flight, 0..9 */
	COMMIT_PREF,
	COMMIT_MIXER,        /* snapshot mixer legs */
	COMMIT_SEPARATION,   /* stereo separation crossfeed */
	COMMIT_RESTORE,      /* resolved output volume back up */
	COMMIT_ABORT_RESTORE, /* best-effort restore after a failed step */
	COMMIT_DONE           /* terminal: finish (and chain a pending) */
};

/* Set while a machine's write sequence is between its first fade and
 * its terminal state (DONE or abort), including the finish jump into
 * a coalesced follow-up machine. */
static int commit_in_progress;

/* Guard against a poll() re-entered from inside a setter (the same
 * nested-dispatch seam the tests exercise): the outer step owns the
 * phase transitions. */
static int commit_stepping;

/* A runtime DSP reload owns the chain from its claim to its release:
 * the only machine running then is the replay, stepped by
 * audio_scene_reload_step(), and a failed one leaves the output muted. */
static int reload_claimed;


/*
 * Coalesced request: a scene switch (or a table edit) that arrived
 * while a machine was running. When the machine reaches its terminal
 * state, a fresh machine starts toward pending_target unless it
 * equals the index just applied AND no table changed since that
 * machine started (a redundant re-select coalesces to nothing). The
 * follow-up runs the mode its origin asked for.
 */
static int pending_valid;
static uint8_t pending_target;
static int pending_dirty; /* live tables changed mid-machine */
static int pending_fast;  /* the coalesced follow-up is differential */

/*
 * The last state a machine left on the DSP: the scene definition, the
 * resolved output volume/pan it ended at, and (last_mixer_stage
 * below) the mixer legs -- the baseline the differential commit
 * diffs against. Updated ONLY when a machine completes successfully;
 * a failed machine leaves it at the pre-failure state on purpose, so
 * the retry rewrites the full diff. Invalid until the first success
 * (a differential commit then writes everything).
 */
static struct audio_scene_def last_applied_scene;
static int last_applied_vol;  /* resolved (possibly reduced) volume */
static int last_applied_pan;
static int last_applied_valid;
static uint8_t last_applied_separation;

/* One differential todo entry: a DSP setter call with its arguments. */
enum fast_op {
	FAST_LPF,    /* audio_adau_lpf_substep(a, sub) */
	FAST_EQ,     /* audio_adau_set_eq_gain(a, b) */
	FAST_PREF,   /* audio_adau_set_prefactor(a) */
	FAST_MIXER_P, /* audio_adau_set_mixer_leg(0, a) - Paula */
	FAST_MIXER_A, /* audio_adau_set_mixer_leg(1, a) - AX */
	FAST_VOLPAN_L, /* audio_adau_set_vol_pan_side(0, a, b) */
	FAST_VOLPAN_R, /* audio_adau_set_vol_pan_side(1, a, b) */
	FAST_SEPARATION /* audio_adau_separation_substep(a, sub) */
};

struct fast_step {
	int op;
	int a;
	int b;
	int sub; /* safeload substep index */
};

/*
 * Staged-commit rollback (U4 review fix): commit_staged takes the
 * staged edits optimistically because the machine reads the live
 * tables; if the applying machine ultimately fails, these pre-commit
 * copies are restored so the staging survives and a retry re-issues
 * the whole sequence. Each record is per-slot: a window may consume
 * drafts from several slots (and drafts seed from the live tables,
 * so a later draft composes the earlier edits).
 */
struct staged_rollback {
	int valid;
	uint8_t scene_saved[AUDIO_SCENE_COUNT]; /* slots consumed here */
	struct audio_scene_def scene[AUDIO_SCENE_COUNT];
	struct scene_staging staging[AUDIO_SCENE_COUNT];
	int baseline_saved;
	uint8_t baseline_paula;
	uint8_t baseline_ax;
	int calibration_saved;
	uint16_t ceiling_paula;
	uint16_t ceiling_ax;
	int separation_saved;
	uint8_t separation;
};

/*
 * Two explicit ownership slots (review 3854408627): RB_RUNNING
 * belongs to the machine currently between commit_begin() and its
 * terminal state; RB_QUEUED accumulates every staged commit coalesced
 * behind it and is adopted by the follow-up machine the running one
 * jumps into on success. A record therefore survives until its OWN
 * machine settles, so a coalesced commit can never overwrite the
 * running machine's snapshot nor be cleared by its success.
 */
#define RB_RUNNING 0
#define RB_QUEUED  1
static struct staged_rollback rollbacks[2];

/* Fold a newer capture into an older record: a failure restores the
 * live tables to the OLDEST capture (the state before the window
 * opened), while the NEWEST staging carries every edit consumed in
 * the window (drafts compose because each seeds from the live
 * tables) -- neither the earlier nor the latest edit is lost. */
static void rollback_merge(struct staged_rollback *old,
	const struct staged_rollback *newer)
{
	int i;

	for (i = 0; i < AUDIO_SCENE_COUNT; i++) {
		if (!newer->scene_saved[i])
			continue;
		if (!old->scene_saved[i]) {
			old->scene_saved[i] = 1;
			old->scene[i] = newer->scene[i];
		}
		old->staging[i] = newer->staging[i];
	}
	/* Baseline/calibration: the oldest saved pair wins -- a class
	 * the older record has not captured is taken from the newer
	 * one, so a window that introduces a staged baseline (or
	 * calibration) behind an earlier scene-only capture keeps its
	 * rollback/staging record. The staged values live in the
	 * module statics and are re-exposed by the restored staged
	 * flags on rollback_restore. */
	if (!old->baseline_saved && newer->baseline_saved) {
		old->baseline_saved = 1;
		old->baseline_paula = newer->baseline_paula;
		old->baseline_ax = newer->baseline_ax;
	}
	if (!old->calibration_saved && newer->calibration_saved) {
		old->calibration_saved = 1;
		old->ceiling_paula = newer->ceiling_paula;
		old->ceiling_ax = newer->ceiling_ax;
	}
	if (!old->separation_saved && newer->separation_saved) {
		old->separation_saved = 1;
		old->separation = newer->separation;
	}
}


/* Restore a record's pre-commit state: the live tables go back and
 * the saved staging returns as the pending draft, so a retry
 * re-issues the whole window. Consumes the record. */
static void rollback_restore(struct staged_rollback *rb)
{
	int i;

	for (i = 0; i < AUDIO_SCENE_COUNT; i++) {
		if (!rb->scene_saved[i])
			continue;
		scenes[i] = rb->scene[i];
		staging[i] = rb->staging[i];
	}
	if (rb->baseline_saved) {
		baseline_paula = rb->baseline_paula;
		baseline_ax = rb->baseline_ax;
		baseline_staged = 1; /* staged pair returns for the retry */
	}
	if (rb->calibration_saved) {
		ceiling_paula = rb->ceiling_paula;
		ceiling_ax = rb->ceiling_ax;
		calibration_staged = 1;
	}
	if (rb->separation_saved) {
		separation = rb->separation;
		separation_staged = 1; /* staged value returns for the retry */
	}
	rb->valid = 0;
}

/* Synchronously drain the machine to its terminal state (bounded by
 * the fixed per-machine step count; nothing can enqueue new work
 * while the caller holds the thread). The boot/reset apply uses
 * this. */
static void commit_flush(void)
{
	int guard = 0;

	while (audio_scene_poll() && ++guard < 1000)
		;
}

static int module_initialized;
static int authority_claimed;
static uint32_t gain_reduction_count;
static struct audio_scene_gain_event last_gain_reduction;
static int have_last_gain_reduction;

/* ---- gain arithmetic ---- */

/* Worst-case positive boost across the EQ bands; never below unity,
 * so cuts never reduce the composed level in staging (R7). */
static double eq_worst_boost_linear(const struct audio_scene_def *scene)
{
	double worst = 1.0;
	int i;

	for (i = 0; i < AUDIO_SCENE_EQ_BANDS; i++) {
		if (scene->eq[i] > 50) {
			double db = ((double)scene->eq[i] - 50.0) * 12.0 /
				50.0;
			double linear = audio_db_to_linear(db);
			if (linear > worst)
				worst = linear;
		}
	}
	return worst;
}

static double master_chain_linear(const struct audio_scene_def *scene,
	double volume_linear)
{
	return audio_adau_prefactor_gain(scene->prefactor) * volume_linear *
		eq_worst_boost_linear(scene);
}

static double paula_weight(void)
{
	return (double)ceiling_ax / (double)ceiling_paula;
}

static double weighted_pair(double paula, double ax)
{
	return paula * paula_weight() + ax;
}

static double baseline_sum_linear(void)
{
	return weighted_pair((double)baseline_paula, (double)baseline_ax);
}

double audio_scene_enforced_boundary(void)
{
	/* The permanently engaged limiter (th047 boot default) bounds
	 * the summed mix, so the boundary admits each leg at its
	 * measured clean ceiling. Per-leg ceilings remain the
	 * authoritative calibration; the stage-time leg checks keep
	 * unsavable pairs out of the operator UI. */
	return weighted_pair((double)ceiling_paula, (double)ceiling_ax);
}

struct volume_resolution {
	int applied_volume; /* written to audio_adau_set_vol_pan */
	double linear;      /* applied_volume / 100 */
	double chain_linear; /* master chain at unity volume */
	int reduced;        /* scene-alone level exceeded the boundary */
	double requested_level;
	double applied_level;
};

/*
 * Scene-alone evaluation (R7): the scene's own master-chain level --
 * neutral baseline, no trims, no requester. When it exceeds the
 * enforced boundary, the applied output volume is reduced to fit and
 * the stored scene definition is left untouched (the operator sees it
 * through telemetry; save-time validation is the persistence unit's).
 */
static void resolve_output_volume(const struct audio_scene_def *scene,
	struct volume_resolution *out)
{
	double volume_linear = ((double)scene->volume) / 100.0;
	double chain = master_chain_linear(scene, 1.0);
	double baseline = baseline_sum_linear();
	double level = baseline * chain * volume_linear;

	out->applied_volume = scene->volume;
	out->linear = volume_linear;
	out->chain_linear = chain;
	out->reduced = 0;
	out->requested_level = level;
	out->applied_level = level;
	if (limiter_bench.active && limiter_bench.armed && !limiter_bench.restoring)
		return; /* explicit instrument session; DSP bounds real peaks */
	if (level > audio_scene_enforced_boundary()) {
		double allowed = audio_scene_enforced_boundary() /
			(baseline * chain);
		if (allowed > 1.0)
			allowed = 1.0;
		out->applied_volume = (int)(allowed * 100.0);
		out->linear = ((double)out->applied_volume) / 100.0;
		out->reduced = 1;
		out->applied_level = baseline * chain * out->linear;
	}
}

struct mixer_stage {
	uint8_t bounded;
	uint8_t paula; /* applied mixer legs (absolute) */
	uint8_t ax;
	double trim_bound;  /* summed-trim headroom for this scene+baseline */
	double requested;   /* composed level when bounded */
	double applied;     /* composed level after reduction */
};

/* Last applied mixer composition (trim reporting, R3). */
static struct mixer_stage last_mixer_stage;

static int clamp_u8(int value)
{
	if (value < 0)
		return 0;
	if (value > 255)
		return 255;
	return value;
}

/*
 * Baseline + trim composition against the calibrated boundary. Each
 * leg is first clamped to its own measured clean ceiling -- one
 * source cannot borrow the other's unused sum budget to overdrive
 * its input path, which the post-mix limiter cannot undo (it bounds
 * the summed output, not per-source distortion). The weighted sum is
 * then proportionally reduced, preserving the requested balance;
 * Paula contributes ceiling_ax/ceiling_paula AX-equivalent units.
 */
static void compute_mixer_stage(double master_linear,
	struct mixer_stage *out)
{
	double max_weighted;
	double requested_weighted;
	int paula = baseline_paula;
	int ax = baseline_ax;
	int owner;
	int bounded = 0;

	for (owner = AUDIO_SCENE_OWNER_AHI;
			owner < AUDIO_SCENE_OWNER_SLOTS; owner++) {
		paula += trims[owner].paula;
		ax += trims[owner].ax;
	}
	paula = clamp_u8(paula);
	ax = clamp_u8(ax);

	memset(out, 0, sizeof(*out));

	/* Per-leg clean-ceiling clamp, independent of the sum budget
	 * (also covers a calibration lowered below a stored baseline:
	 * the composition degrades to the new ceilings instead of
	 * overdriving either input). Runs before the silent-chain
	 * shortcut: the leg values are written and reported even when
	 * the master chain contributes nothing. */
	requested_weighted = weighted_pair((double)paula, (double)ax);
	if (paula > (int)ceiling_paula) {
		paula = (int)ceiling_paula;
		bounded = 1;
	}
	if (ax > (int)ceiling_ax) {
		ax = (int)ceiling_ax;
		bounded = 1;
	}
	out->paula = (uint8_t)paula;
	out->ax = (uint8_t)ax;

	if (master_linear <= 0.0) {
		/* Chain is silent: the weighted sum cannot exceed
		 * anything, but a leg clamp still reports itself with
		 * the mixer-leg levels -- the master multiplies both
		 * sides by zero. */
		if (bounded) {
			out->bounded = 1;
			out->requested = requested_weighted;
			out->applied = weighted_pair((double)paula,
				(double)ax);
		}
		return;
	}

	max_weighted = audio_scene_enforced_boundary() / master_linear;
	out->trim_bound = max_weighted - baseline_sum_linear();
	if (out->trim_bound < 0.0)
		out->trim_bound = 0.0;

	if (weighted_pair((double)paula, (double)ax) > max_weighted) {
		double scale = max_weighted /
			weighted_pair((double)paula, (double)ax);
		int c_paula = (int)((double)paula * scale);
		int c_ax = (int)((double)ax * scale);

		bounded = 1;
		out->paula = (uint8_t)clamp_u8(c_paula);
		out->ax = (uint8_t)clamp_u8(c_ax);
		paula = c_paula;
		ax = c_ax;
	}
	if (bounded) {
		out->bounded = 1;
		out->requested = requested_weighted * master_linear;
		out->applied = weighted_pair((double)paula,
			(double)ax) * master_linear;
	}
}

static void emit_gain_reduction(double requested, double applied)
{
	last_gain_reduction.requested = requested;
	last_gain_reduction.applied = applied;
	last_gain_reduction.boundary = audio_scene_enforced_boundary();
	have_last_gain_reduction = 1;
	if (gain_reduction_count != UINT32_MAX)
		gain_reduction_count++;
	printf("[scene] gain reduction: %.1f -> %.1f (boundary %.1f)\n",
		requested, applied, audio_scene_enforced_boundary());
}

/* Re-stage only the mixer (trim submit/release): the applied master
 * chain stays as the last apply resolved it. Transactional (review
 * 3855833169): the DSP write decides first -- last_mixer_stage (the
 * authoritative reported mixer state) and the gain-reduction
 * telemetry move only after the write succeeded, so a failed
 * restage leaves software exactly at the pre-failure state, exactly
 * like a failed commit machine leaves its last-applied record. */
static int restage_mixer(struct mixer_stage *stage)
{
	struct volume_resolution vol;

	resolve_output_volume(&scenes[active_scene_index], &vol);
	compute_mixer_stage(vol.chain_linear * vol.linear, stage);
	if (audio_adau_set_mixer_vol(stage->paula, stage->ax) != 0)
		return -1;
	if (stage->bounded)
		emit_gain_reduction(stage->requested, stage->applied);
	last_mixer_stage = *stage;
	return 0;
}
/* The running machine, snapshotting the volume_resolution and
 * mixer_stage types defined above. In differential mode it carries a
 * precomputed todo list instead of the fade/restore envelope. */
struct commit_machine {
	enum commit_phase phase;
	int eq_band;
	uint8_t scene_index;           /* slot this machine applies */
	struct audio_scene_def scene;  /* snapshot: tables may change */
	struct volume_resolution vol;  /* resolved at machine start */
	struct mixer_stage stage;      /* composed at machine start */
	uint8_t separation;            /* stereo separation at machine start */
	int failed;
	int fast;          /* differential mode: todo list, no fade */
	struct fast_step todo[224]; /* worst: full diff + 99-step ramp */
	int todo_count;
	int todo_next;     /* next todo entry to issue */
	int lpf_recover_sub; /* stage the previous filter after failure */
	int sep_recover_sub; /* stage the previous separation after failure */
};

static struct commit_machine commit;

/* Record the state a successful machine leaves on the DSP: the scene
 * definition, its resolved output volume/pan, the mixer legs and the
 * stereo separation -- the baseline the next differential commit
 * diffs against. */
static void fast_record_applied(const struct audio_scene_def *scene,
	const struct volume_resolution *vol,
	const struct mixer_stage *stage, uint8_t applied_separation)
{
	last_applied_scene = *scene;
	last_applied_vol = vol->applied_volume;
	last_applied_pan = scene->pan;
	last_mixer_stage = *stage;
	last_applied_separation = applied_separation;
	last_applied_valid = 1;
}

/*
 * Build the differential todo list at machine start: one setter per
 * parameter that differs from the last applied state, in the commit
 * order -- LPF, the changed EQ bands ascending, prefactor, the mixer
 * legs, the output volume/pan. With no recorded state (before any
 * success) everything is written. An empty diff is legitimate: the
 * machine then completes on its first poll with zero DSP writes and
 * the staging it consumed stays consumed (a no-op commit is still a
 * commit).
 */
static void fast_todo_build(void)
{
	struct fast_step *todo = commit.todo;
	const struct audio_scene_def *scene = &commit.scene;
	int all = !last_applied_valid;
	int n = 0;
	int i;

	if (all || scene->lpf_hz != last_applied_scene.lpf_hz) {
		todo[n].op = FAST_LPF;
		todo[n].a = scene->lpf_hz;
		todo[n].b = 0;
		n++;
	}
	for (i = 0; i < AUDIO_SCENE_EQ_BANDS; i++) {
		if (all || scene->eq[i] != last_applied_scene.eq[i]) {
			todo[n].op = FAST_EQ;
			todo[n].a = i;
			todo[n].b = scene->eq[i];
			n++;
		}
	}
	if (all || scene->prefactor != last_applied_scene.prefactor) {
		todo[n].op = FAST_PREF;
		todo[n].a = scene->prefactor;
		todo[n].b = 0;
		n++;
	}
	if (all || commit.stage.paula != last_mixer_stage.paula) {
		todo[n].op = FAST_MIXER_P;
		todo[n].a = commit.stage.paula;
		n++;
	}
	if (all || commit.stage.ax != last_mixer_stage.ax) {
		todo[n].op = FAST_MIXER_A;
		todo[n].a = commit.stage.ax;
		n++;
	}
	if (all || commit.separation != last_applied_separation) {
		todo[n].op = FAST_SEPARATION;
		todo[n].a = commit.separation;
		n++;
	}
	if (all || commit.vol.applied_volume != last_applied_vol ||
			scene->pan != last_applied_pan) {
		/* Ramped volume: one intermediate level per service-loop
		 * pass (~0.1 dB per step over Zorro service intervals)
		 * instead of a single step change, so a drag glides. Both
		 * channels move together per level; the target lands last.
		 * A pan-only change or an over-tight todo array falls
		 * back to the direct write. */
		int from = (int)last_applied_vol;
		int to = (int)commit.vol.applied_volume;
		int span = (to > from) ? to - from : from - to;
		int room = (int)(sizeof(commit.todo) / sizeof(commit.todo[0]))
			- n;
		int step;

		if (!all && span > 1 && scene->pan == last_applied_pan &&
				room >= (span - 1) * 2) {
			int dir = (to > from) ? 1 : -1;

			for (step = from + dir; step != to; step += dir) {
				todo[n].op = FAST_VOLPAN_L;
				todo[n].a = (uint8_t)step;
				todo[n].b = scene->pan;
				n++;
				todo[n].op = FAST_VOLPAN_R;
				todo[n].a = (uint8_t)step;
				todo[n].b = scene->pan;
				n++;
			}
		}
		todo[n].op = FAST_VOLPAN_L;
		todo[n].a = commit.vol.applied_volume;
		todo[n].b = scene->pan;
		n++;
		todo[n].op = FAST_VOLPAN_R;
		todo[n].a = commit.vol.applied_volume;
		todo[n].b = scene->pan;
		n++;
	}
	{
		int i;

		for (i = 0; i < n; ++i)
			commit.todo[i].sub = 0;
	}
	commit.todo_count = n;
	commit.todo_next = 0;
}

/*
 * The single commit path (KTD7), as an incremental machine: fade the
 * output down through a verified write, commit the master-chain
 * assignment in fixed order -- LPF, the ten EQ bands as one
 * contiguous safeload group, prefactor, the staged mixer legs -- then
 * restore the resolved output volume. One machine serves scene
 * select, live edit commit, baseline change, and the boot/warm-reset
 * apply (F3); the entry points start it and return without touching
 * I2C, audio_scene_poll() drives the steps (one setter call per
 * call), and a coalesced pending target chains a fresh machine at
 * completion so two rapid scene switches can never tear each other.
 * A live edit (staged commit, direct baseline change) runs the same
 * machine differentially: the changed parameters only, no fade and
 * no restore, so a parameter drag costs one setter call per change
 * instead of the whole fifteen-write sequence.
 */
static void commit_begin(uint8_t index, int fast)
{
	commit.scene_index = index;
	commit.scene = scenes[index];
	commit.eq_band = 0;
	commit.failed = 0;
	commit.fast = fast;
	/* The machine applies a consistent snapshot: mid-flight table
	 * edits belong to the next machine. Both possible reduction
	 * events are emitted here, once per machine, exactly as the
	 * synchronous path emitted them across its run. */
	resolve_output_volume(&commit.scene, &commit.vol);
	if (commit.vol.reduced && !reload_claimed)
		emit_gain_reduction(commit.vol.requested_level,
			commit.vol.applied_level);
	compute_mixer_stage(commit.vol.chain_linear * commit.vol.linear,
		&commit.stage);
	commit.separation = separation;
	if (commit.stage.bounded && !reload_claimed)
		emit_gain_reduction(commit.stage.requested,
			commit.stage.applied);
	pending_valid = 0;
	pending_target = 0;
	pending_dirty = 0;
	pending_fast = 0;
	if (fast) {
		fast_todo_build();
		commit.phase = commit.todo_count ? COMMIT_FAST :
			COMMIT_DONE;
	} else {
		commit.phase = COMMIT_FADE;
	}
	commit_in_progress = 1;
}

static void commit_finish(void)
{
	commit_in_progress = 0;
	if (commit.failed) {
		/* A mid-sequence failure leaves the chain faded down and
		 * half-written; the abort step has best-effort restored the
		 * resolved output volume so the DAC is not left silent (a
		 * full retry goes through the commit surface). The staged
		 * commits optimistically taken from the tables go back:
		 * the queued window folds into the running record, so one
		 * restore returns the live tables to the running machine's
		 * pre-commit state while the composed draft (every edit
		 * consumed this window) returns as staging for the retry. */
		if (rollbacks[RB_QUEUED].valid) {
			if (rollbacks[RB_RUNNING].valid)
				rollback_merge(&rollbacks[RB_RUNNING],
					&rollbacks[RB_QUEUED]);
			else
				rollbacks[RB_RUNNING] = rollbacks[RB_QUEUED];
			rollbacks[RB_QUEUED].valid = 0;
		}
		if (rollbacks[RB_RUNNING].valid)
			rollback_restore(&rollbacks[RB_RUNNING]);
		/* A failed machine drops any coalesced follow-up: the
		 * failure is the terminal outcome and the retry re-enters
		 * through the commit surface. */
		pending_valid = 0;
		pending_dirty = 0;
		return;
	}
	/* Success: the DSP now holds this machine's snapshot. Record it
	 * as the state the next differential commit diffs against -- a
	 * failed machine records nothing, so its retry rewrites the full
	 * diff against the state before the failure. The machine's own
	 * rollback record settles with it; a queued record belongs to
	 * the follow-up machine alone. */
	fast_record_applied(&commit.scene, &commit.vol, &commit.stage,
		commit.separation);
	rollbacks[RB_RUNNING].valid = 0; /* its staged edits are applied */
	if (pending_valid &&
		(pending_target != commit.scene_index || pending_dirty)) {
		uint8_t target = pending_target;
		int fast = pending_fast;

		pending_valid = 0;
		pending_dirty = 0;
		pending_fast = 0;
		/* The coalesced follow-up adopts the queued window's
		 * rollback record as its own before it starts. */
		rollbacks[RB_RUNNING] = rollbacks[RB_QUEUED];
		rollbacks[RB_QUEUED].valid = 0;
		commit_begin(target, fast);
	}
}

static void commit_step(void)
{
	const struct audio_scene_def *scene = &commit.scene;
	int rc = 0;

	switch (commit.phase) {
	case COMMIT_FADE:
		rc = audio_adau_set_vol_pan(0, scene->pan);
		commit.phase = COMMIT_LPF;
		break;
	case COMMIT_FAST: {
		const struct fast_step *step = &commit.todo[commit.todo_next];

		/* One changed parameter per poll, same as the full
		 * sequence's cadence; the output was never faded, so
		 * there is nothing to restore afterwards. */
		switch (step->op) {
		case FAST_LPF: {
			int r = audio_adau_lpf_substep(step->a,
				commit.todo[commit.todo_next].sub++);
			if (r == 0)
				return;
			if (r < 0) {
				/* The chip retains every safeload slot written
				 * since its last latch. No other safeload may
				 * install the partially staged filter. */
				commit.failed = 1;
				commit.lpf_recover_sub = 0;
				commit.phase = COMMIT_LPF_RECOVER;
				return;
			}
			rc = 0;
			break;
		}
		case FAST_EQ: {
			int r = audio_adau_eq_substep(step->a, step->b,
				commit.todo[commit.todo_next].sub++);
			if (r == 0)
				return; /* more substeps: stay on this todo */
			if (r == 1) {
				/* sequence complete: fall to the shared advance */
				rc = 0;
				break;
			}
			rc = -1;
			break;
		}
		case FAST_PREF: {
			int r = audio_adau_safe_prefactor(step->a,
				commit.todo[commit.todo_next].sub++);
			if (r == 0)
				return;
			rc = (r == 1) ? 0 : -1;
			break;
		}
		case FAST_MIXER_P: {
			int r = audio_adau_safe_mixer_leg(0, step->a,
				commit.todo[commit.todo_next].sub++);
			if (r == 0)
				return;
			rc = (r == 1) ? 0 : -1;
			break;
		}
		case FAST_MIXER_A: {
			int r = audio_adau_safe_mixer_leg(1, step->a,
				commit.todo[commit.todo_next].sub++);
			if (r == 0)
				return;
			rc = (r == 1) ? 0 : -1;
			break;
		}
		case FAST_VOLPAN_L: {
			int r = audio_adau_safe_vol_pan_side(0, step->a,
				step->b,
				commit.todo[commit.todo_next].sub++);
			if (r == 0)
				return;
			rc = (r == 1) ? 0 : -1;
			break;
		}
		case FAST_SEPARATION: {
			int r = audio_adau_separation_substep(step->a,
				commit.todo[commit.todo_next].sub++);
			if (r == 0)
				return;
			if (r < 0) {
				/* Part of the crossfeed group may sit in the
				 * safeload slots; the next unrelated latch
				 * would install it. Re-stage the applied
				 * value before anything else runs. */
				commit.failed = 1;
				commit.sep_recover_sub = 0;
				commit.phase = COMMIT_SEP_RECOVER;
				return;
			}
			rc = (r == 1) ? 0 : -1;
			break;
		}
		default: {
			int r = audio_adau_safe_vol_pan_side(1, step->a,
				step->b,
				commit.todo[commit.todo_next].sub++);
			if (r == 0)
				return;
			rc = (r == 1) ? 0 : -1;
			break;
		}
		}
		if (rc == 0 && ++commit.todo_next >= commit.todo_count)
			commit.phase = COMMIT_DONE;
		break;
	}
	case COMMIT_LPF_RECOVER: {
		int cutoff = last_applied_valid ?
			last_applied_scene.lpf_hz : default_scenes[0].lpf_hz;
		int r = audio_adau_lpf_substep(cutoff,
			commit.lpf_recover_sub);

		if (r == 0) {
			commit.lpf_recover_sub++;
			return;
		}
		if (r < 0) {
			/* Do not release stale hardware slots to an unrelated
			 * safeload. Retry once per poll until I2C recovers;
			 * resetting the DSP abandons this machine. */
			commit.lpf_recover_sub = 0;
			return;
		}
		commit.phase = COMMIT_ABORT_RESTORE;
		return;
	}
	case COMMIT_SEP_RECOVER: {
		int percent = last_applied_valid ? last_applied_separation :
			AUDIO_SCENE_DEFAULT_SEPARATION;
		int r = audio_adau_separation_substep(percent,
			commit.sep_recover_sub);

		if (r == 0) {
			commit.sep_recover_sub++;
			return;
		}
		if (r < 0) {
			/* Same contract as the LPF recovery: keep retrying
			 * once per poll; a DSP reset abandons the machine. */
			commit.sep_recover_sub = 0;
			return;
		}
		commit.phase = COMMIT_ABORT_RESTORE;
		return;
	}
	case COMMIT_LPF:
		rc = audio_adau_set_lpf_params(scene->lpf_hz);
		commit.eq_band = 0;
		commit.phase = COMMIT_EQ;
		break;
	case COMMIT_EQ:
		rc = audio_adau_set_eq_gain(commit.eq_band,
			scene->eq[commit.eq_band]);
		if (++commit.eq_band >= AUDIO_SCENE_EQ_BANDS)
			commit.phase = COMMIT_PREF;
		break;
	case COMMIT_PREF:
		rc = audio_adau_set_prefactor(scene->prefactor);
		commit.phase = COMMIT_MIXER;
		break;
	case COMMIT_MIXER:
		rc = audio_adau_set_mixer_vol(commit.stage.paula,
			commit.stage.ax);
		commit.phase = COMMIT_SEPARATION;
		break;
	case COMMIT_SEPARATION:
		rc = audio_adau_set_separation(commit.separation);
		commit.phase = COMMIT_RESTORE;
		break;
	case COMMIT_RESTORE:
	case COMMIT_ABORT_RESTORE:
		rc = audio_adau_set_vol_pan(
			(limiter_bench.active && commit.failed) ? 0 :
			commit.vol.applied_volume,
			scene->pan);
		if (rc != 0) {
			printf("[scene] apply failed\n");
			commit.failed = 1;
			if (commit.phase == COMMIT_RESTORE) {
				/* The restore itself failed: retry it once,
				 * best-effort (the sync path did the same),
				 * then finish as a failed commit so a staged
				 * rollback still applies. */
				commit.phase = COMMIT_ABORT_RESTORE;
				return;
			}
			/* The retry failed too: give up, finish failed. */
		}
		commit.phase = COMMIT_DONE;
		commit_finish();
		return;
	default:
		commit.phase = COMMIT_DONE;
		break;
	}
	if (rc != 0 && commit.phase != COMMIT_DONE) {
		printf("[scene] apply failed\n");
		commit.failed = 1;
		commit.phase = COMMIT_ABORT_RESTORE;
		return;
	}
	if (commit.phase == COMMIT_DONE)
		commit_finish();
}

/* ---- non-blocking save machine (the SD writer as a resumable
 * sequence, mirroring the commit machine above) ----
 *
 * The synchronous save held the mailbox dispatch across the whole
 * temp-then-replace chain. The machine below performs AT MOST ONE
 * FatFs call per audio_scene_poll() step, so normal SD traffic
 * interleaves with the Zorro register service. The patched SDPS
 * command/read/write polls also have a hard deadline: a controller
 * that never signals completion returns an IO error instead of
 * spinning core 0 forever (the hardware-reproduced system freeze).
 *
 * Validation and the audio snapshot run when the DSP commit machine is
 * idle. If a commit is active, SAVE_WAIT_COMMIT defers that snapshot
 * until it settles instead of draining I2C in the mailbox request. The
 * save sequence is RECOVER_BAK -> READ -> SPLICE -> UNLINK_TEMP -> OPEN
 * -> WRITE (chunked, ~one sector per step) -> SYNC -> CLOSE ->
 * UNLINK_BAK -> RENAME_TO_BAK -> RENAME_TO_LIVE -> DONE, with
 * RESTORE_BAK as the final-rename failure path. The original is never
 * touched until the committing rename; a partial temp stays for the
 * reset hook. */

/* Whole-save logic budget. A full 4 KiB save needs ~15 one-call steps
 * (8 chunked writes); this catches a malformed state transition. The
 * lower SDPS layer independently bounds each hardware poll. */
#define SAVE_STEP_BUDGET 1000

enum scene_save_phase {
	SAVE_IDLE = 0,
	SAVE_WAIT_COMMIT,
	SAVE_RECOVER_BAK,
	SAVE_READ_OPEN_CFG,
	SAVE_READ_OPEN_BAK,
	SAVE_READ,
	SAVE_READ_CLOSE,
	SAVE_SPLICE,
	SAVE_UNLINK_TEMP,
	SAVE_OPEN,
	SAVE_WRITE,
	SAVE_SYNC,
	SAVE_CLOSE,
	SAVE_UNLINK_BAK,
	SAVE_RENAME_BAK,
	SAVE_RENAME_LIVE,
	SAVE_RESTORE_BAK
};

static struct {
	enum scene_save_phase phase;
	unsigned steps;
	unsigned audio_len;
	unsigned live_len;
	int failed;  /* an IO step failed: close, then settle IO_ERROR */
	int status;  /* last settled outcome (SAVE_OK after boot) */
} save;

/* save_buf snapshots queued audio. save_live_buf is the one extra 8 KiB
 * workspace: it receives the live file and is overwritten in place with
 * the spliced result after obsolete audio lines are removed. */
static char save_buf[ZZ_CONFIG_MAX_SIZE];
static char save_live_buf[ZZ_CONFIG_MAX_SIZE];
static int save_prepare(void);

/* Pure in-place splice: retain non-audio lines byte-for-byte, then append
 * the already-captured audio block. */
static int save_splice_live_config(char *text, unsigned len, unsigned size,
		const char *audio, unsigned audio_len)
{
	unsigned in = 0, out = 0;

	while (in < len) {
		unsigned line = in;
		unsigned line_len;

		while (in < len && text[in] != '\n') in++;
		if (in < len) in++;
		line_len = in - line;
		if (!zz_config_line_is_audio_key(text + line,
				line_len && text[in - 1] == '\n' ? line_len - 1 :
				line_len)) {
			if (line_len > size - out) return -1;
			memmove(text + out, text + line, line_len);
			out += line_len;
		}
	}
	if (out != 0 && text[out - 1] != '\n') {
		if (out == size) return -1;
		text[out++] = '\n';
	}
	if (audio_len > size - out) return -1;
	memcpy(text + out, audio, audio_len);
	return (int)(out + audio_len);
}

static int save_begin_fallback(void)
{
	int n;

	n = snprintf(save_live_buf, sizeof(save_live_buf),
		"# " ZZ_CONFIG_FILENAME " written by the firmware audio "
		"Save; comments are not preserved\n");
	if (n < 0 || (unsigned)n >= sizeof(save_live_buf)) return -1;
	n = zz_config_emit_present_keys(save_live_buf, sizeof(save_live_buf), n);
	if (n < 0 || save.audio_len >= sizeof(save_live_buf) - (unsigned)n)
		return -1;
	memcpy(save_live_buf + n, save_buf, save.audio_len);
	n += (int)save.audio_len;
	return zz_config_save_begin(save_live_buf, (unsigned)n);
}

static int save_begin_splice(void)
{
	int n = save_splice_live_config(save_live_buf, save.live_len,
		sizeof(save_live_buf) - 1, save_buf, save.audio_len);

	if (n < 0) return -1;
	return zz_config_save_begin(save_live_buf, (unsigned)n);
}

static void save_settle(int status)
{
	save.phase = SAVE_IDLE;
	save.status = status;
	zz_config_read_end();
	zz_config_save_end();
}

static void save_step(void)
{
	int rc;
	uint16_t read_status;

	/* Waiting for the DSP is not writer progress and has no finite
	 * budget: live edits may legally coalesce more commit work. */
	if (save.phase == SAVE_WAIT_COMMIT) {
		if (commit_in_progress)
			return;
		rc = save_prepare();
		if (rc != AUDIO_SCENE_SAVE_QUEUED)
			save_settle(rc);
		return;
	}
	if (++save.steps > SAVE_STEP_BUDGET &&
			save.phase != SAVE_READ_CLOSE) {
		printf("[scene] save stalled: aborting after %u steps "
			"(temp left for the reset hook)\n", save.steps);
		if (save.phase == SAVE_READ) {
			save.failed = 1;
			save.phase = SAVE_READ_CLOSE;
		} else {
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		}
		return;
	}
	switch (save.phase) {
	case SAVE_RECOVER_BAK:
		rc = zz_config_save_op(ZZ_CFG_SAVE_RECOVER_BAK);
		if (rc < 0 || zz_config_read_begin(save_live_buf,
				sizeof(save_live_buf)) != 0)
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		else
			save.phase = SAVE_READ_OPEN_CFG;
		break;
	case SAVE_READ_OPEN_CFG:
		read_status = zz_config_read_op(ZZ_CFG_READ_OPEN_CFG, NULL);
		if (read_status == ZZ_CONFIG_FILE_OK)
			save.phase = SAVE_READ;
		else if (read_status == ZZ_CONFIG_FILE_NO_FILE)
			save.phase = SAVE_READ_OPEN_BAK;
		else
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		break;
	case SAVE_READ_OPEN_BAK:
		read_status = zz_config_read_op(ZZ_CFG_READ_OPEN_BAK, NULL);
		if (read_status == ZZ_CONFIG_FILE_OK) {
			save.phase = SAVE_READ;
		} else if (read_status == ZZ_CONFIG_FILE_NO_FILE) {
			zz_config_read_end();
			if (save_begin_fallback() != 0)
				save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
			else
				save.phase = SAVE_UNLINK_TEMP;
		} else {
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		}
		break;
	case SAVE_READ:
		read_status = zz_config_read_op(ZZ_CFG_READ, &save.live_len);
		if (read_status == ZZ_CONFIG_FILE_IDLE) {
			break;
		} else if (read_status != ZZ_CONFIG_FILE_OK) {
			save.failed = 1;
			save.phase = SAVE_READ_CLOSE;
		} else {
			if (save.live_len >= sizeof(save_live_buf))
				save.failed = 1;
			save.phase = SAVE_READ_CLOSE;
		}
		break;
	case SAVE_READ_CLOSE:
		read_status = zz_config_read_op(ZZ_CFG_READ_CLOSE, NULL);
		zz_config_read_end();
		if (save.failed || read_status != ZZ_CONFIG_FILE_OK)
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		else
			save.phase = SAVE_SPLICE;
		break;
	case SAVE_SPLICE:
		if (save_begin_splice() != 0)
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		else
			save.phase = SAVE_UNLINK_TEMP;
		break;
	case SAVE_UNLINK_TEMP:
		rc = zz_config_save_op(ZZ_CFG_SAVE_UNLINK_TEMP);
		if (rc < 0)
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		else
			save.phase = SAVE_OPEN;
		break;
	case SAVE_OPEN:
		rc = zz_config_save_op(ZZ_CFG_SAVE_OPEN);
		if (rc < 0)
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		else
			save.phase = SAVE_WRITE;
		break;
	case SAVE_WRITE:
		rc = zz_config_save_op(ZZ_CFG_SAVE_WRITE);
		if (rc < 0) {
			/* Partial temp; release the handle, then settle. */
			save.failed = 1;
			save.phase = SAVE_CLOSE;
		} else if (rc > 0) {
			save.phase = SAVE_SYNC;
		}
		break;
	case SAVE_SYNC:
		rc = zz_config_save_op(ZZ_CFG_SAVE_SYNC);
		if (rc < 0) {
			save.failed = 1;
			save.phase = SAVE_CLOSE;
		} else {
			save.phase = SAVE_CLOSE;
		}
		break;
	case SAVE_CLOSE:
		rc = zz_config_save_op(ZZ_CFG_SAVE_CLOSE);
		if (save.failed || rc < 0)
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		else
			save.phase = SAVE_UNLINK_BAK;
		break;
	case SAVE_UNLINK_BAK:
		rc = zz_config_save_op(ZZ_CFG_SAVE_UNLINK_BAK);
		if (rc < 0)
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		else
			save.phase = SAVE_RENAME_BAK;
		break;
	case SAVE_RENAME_BAK:
		rc = zz_config_save_op(ZZ_CFG_SAVE_RENAME_BAK);
		if (rc < 0) {
			/* Nothing was touched: the original never moved. */
			save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		} else {
			save.phase = SAVE_RENAME_LIVE;
		}
		break;
	case SAVE_RENAME_LIVE:
		rc = zz_config_save_op(ZZ_CFG_SAVE_RENAME_LIVE);
		if (rc < 0)
			save.phase = SAVE_RESTORE_BAK;
		else
			save_settle(AUDIO_SCENE_SAVE_OK);
		break;
	case SAVE_RESTORE_BAK:
		(void)zz_config_save_op(ZZ_CFG_SAVE_RESTORE_BAK);
		save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		break;
	default:
		save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
		break;
	}
}


int audio_scene_poll(void)
{
	if (reload_claimed)
		return 0; /* only audio_scene_reload_step() drives a replay */
	if (commit_stepping)
		return 1; /* nested poll from inside a setter: defer */
	commit_stepping = 1;
	if (commit.phase != COMMIT_LPF_RECOVER &&
			commit.phase != COMMIT_SEP_RECOVER)
		limiter_bench_poll(); /* no other safeload before recovery */
	/* Commit steps first. A queued save waiting on that commit takes
	 * its snapshot only after commit_step reaches the terminal state;
	 * then at most one save step runs in this pass. */
	if (commit_in_progress)
		commit_step();
	if (save.phase != SAVE_IDLE)
		save_step();
	commit_stepping = 0;
	return commit_in_progress || save.phase != SAVE_IDLE;
}

/* ---- metering accumulation and coherent snapshots (U3, KTD3) ---- */

enum { METER_OUTPUT = 0, METER_CAPTURE = 1, METER_DIRECTIONS = 2 };

struct audio_meter_dir {
	/* Seqlock generation (R9): the direction's single ISR writer
	 * bumps it around every update; the main-loop reader retries
	 * while it changes. Writers and reader share core 0 (the audio
	 * formatter IRQs never run concurrently with the mailbox
	 * dispatch), so compiler barriers are sufficient. */
	volatile uint32_t generation;
	volatile uint32_t peak_hold_ch1; /* unsigned 16.16 (R8) */
	volatile uint32_t peak_hold_ch2;
	volatile uint32_t clip_count;    /* at-rail regions; saturates */
	volatile uint32_t underrun_count;
	volatile uint32_t overrun_count;
	volatile uint32_t read_seq;      /* consume-on-read window mark */
	/* Writer-private (ISR context only). */
	uint32_t seen_read_seq;
	uint32_t clip_open;
	/* Main-loop context (pump bind/unbind) plus the pump ISR's
	 * abrupt-unbind path: plain aligned stores, read only by the
	 * snapshot. */
	uint32_t identity;
};

static struct audio_meter_dir meters[METER_DIRECTIONS];

/* Producer-stagnation state for register-fed playback: arm() writes
 * come from the main loop (playback enable), tick() from the TX ISR. */
static volatile uint32_t producer_armed;
static volatile uint32_t producer_arm_seq;
static volatile uint32_t producer_last_seq;

static void meter_writer_begin(struct audio_meter_dir *m)
{
	m->generation++;
	__asm__ __volatile__("" ::: "memory");
}

static void meter_writer_end(struct audio_meter_dir *m)
{
	__asm__ __volatile__("" ::: "memory");
	m->generation++;
}

/* Saturating bump (sdk_media_session.c discipline): never wraps. */
static void meter_saturating_add(volatile uint32_t *counter, uint32_t n)
{
	if (*counter > UINT32_MAX - n)
		*counter = UINT32_MAX;
	else
		*counter += n;
}

static int meter_at_rail(int32_t sample)
{
	return sample == INT16_MAX || sample == INT16_MIN;
}

static void meter_fold_frame(int32_t left, int32_t right,
	uint32_t *peak1, uint32_t *peak2, uint32_t *regions, int *open)
{
	uint32_t al = left < 0 ? (uint32_t)(-left) : (uint32_t)left;
	uint32_t ar = right < 0 ? (uint32_t)(-right) : (uint32_t)right;

	if (al > *peak1)
		*peak1 = al;
	if (ar > *peak2)
		*peak2 = ar;
	if (meter_at_rail(left) || meter_at_rail(right)) {
		if (!*open) {
			*open = 1;
			(*regions)++;
		}
	} else {
		*open = 0;
	}
}

static void meter_feed_period(struct audio_meter_dir *m,
	uint32_t peak1, uint32_t peak2, uint32_t regions, int clip_open)
{
	meter_writer_begin(m);
	if (m->seen_read_seq != m->read_seq) {
		/* A read marked the window boundary (R8): this period
		 * opens a fresh peak-hold window. */
		m->seen_read_seq = m->read_seq;
		m->peak_hold_ch1 = peak1 << 1;
		m->peak_hold_ch2 = peak2 << 1;
	} else {
		if ((peak1 << 1) > m->peak_hold_ch1)
			m->peak_hold_ch1 = peak1 << 1;
		if ((peak2 << 1) > m->peak_hold_ch2)
			m->peak_hold_ch2 = peak2 << 1;
	}
	m->clip_open = clip_open ? 1U : 0U;
	meter_saturating_add(&m->clip_count, regions);
	meter_writer_end(m);
}

void audio_scene_meter_output_period(const int16_t *frames,
	uint32_t frame_count)
{
	struct audio_meter_dir *m = &meters[METER_OUTPUT];
	uint32_t peak1 = 0, peak2 = 0, regions = 0;
	uint32_t i;
	int open = m->clip_open != 0;

	for (i = 0; i < frame_count; i++) {
		meter_fold_frame(frames[i * 2U], frames[i * 2U + 1U],
			&peak1, &peak2, &regions, &open);
	}
	meter_feed_period(m, peak1, peak2, regions, open);
}

void audio_scene_meter_capture_period(const uint8_t *period_be,
	uint32_t frame_count)
{
	struct audio_meter_dir *m = &meters[METER_CAPTURE];
	uint32_t peak1 = 0, peak2 = 0, regions = 0;
	uint32_t i;
	int open = m->clip_open != 0;

	for (i = 0; i < frame_count; i++) {
		const uint8_t *frame = &period_be[i * 4U];
		int32_t left = (int16_t)(((uint16_t)frame[0] << 8) |
		                         (uint16_t)frame[1]);
		int32_t right = (int16_t)(((uint16_t)frame[2] << 8) |
		                          (uint16_t)frame[3]);

		meter_fold_frame(left, right, &peak1, &peak2, &regions,
			&open);
	}
	meter_feed_period(m, peak1, peak2, regions, open);
}

void audio_scene_meter_output_underrun(void)
{
	struct audio_meter_dir *m = &meters[METER_OUTPUT];

	meter_writer_begin(m);
	meter_saturating_add(&m->underrun_count, 1U);
	meter_writer_end(m);
}

void audio_scene_meter_capture_overrun(void)
{
	struct audio_meter_dir *m = &meters[METER_CAPTURE];

	meter_writer_begin(m);
	meter_saturating_add(&m->overrun_count, 1U);
	meter_writer_end(m);
}

void audio_scene_meter_output_producer_arm(uint32_t producer_seq)
{
	producer_armed = 0;
	producer_arm_seq = producer_seq;
	producer_last_seq = producer_seq;
}

void audio_scene_meter_output_producer_tick(uint32_t producer_seq)
{
	if (!producer_armed) {
		/* The pre-filled startup ring is not an underrun: wait
		 * for the producer's first refill after playback was
		 * enabled. */
		if (producer_seq != producer_arm_seq) {
			producer_armed = 1;
			producer_last_seq = producer_seq;
		}
		return;
	}
	if (producer_seq == producer_last_seq)
		audio_scene_meter_output_underrun();
	producer_last_seq = producer_seq;
}

void audio_scene_meter_output_identity(uint32_t identity)
{
	meters[METER_OUTPUT].identity = identity;
}

static uint32_t meter_output_identity(void)
{
	uint32_t identity = meters[METER_OUTPUT].identity;

	/* A participating AHI owner (it holds a submitted source trim)
	 * is named while it drives the output; a control-plane session
	 * binding outranks it, and register-fed legacy playback stays
	 * legacy/unknown (R8). */
	if (identity == SDK_AUDIO_METER_IDENTITY_UNKNOWN &&
	    owner_participating[AUDIO_SCENE_OWNER_AHI])
		return SDK_AUDIO_METER_IDENTITY_AHI;
	return identity;
}

int audio_scene_meter_read(uint32_t direction, uint32_t flags,
	struct audio_meter_snapshot *snapshot)
{
	struct audio_meter_dir *m;

	if (snapshot == NULL)
		return -1;
	if (direction == SDK_AUDIO_METER_DIRECTION_OUTPUT)
		m = &meters[METER_OUTPUT];
	else if (direction == SDK_AUDIO_METER_DIRECTION_CAPTURE)
		m = &meters[METER_CAPTURE];
	else
		return -1;

	for (;;) {
		uint32_t g1 = m->generation;

		if ((g1 & 1U) == 0U) {
			snapshot->direction = direction;
			snapshot->generation = g1;
			snapshot->peak_hold_ch1 = m->peak_hold_ch1;
			snapshot->peak_hold_ch2 = m->peak_hold_ch2;
			snapshot->clip_count = m->clip_count;
			snapshot->underrun_count = m->underrun_count;
			snapshot->overrun_count = m->overrun_count;
			__asm__ __volatile__("" ::: "memory");
			if (m->generation == g1)
				break;
		}
	}
	snapshot->identity =
		(direction == SDK_AUDIO_METER_DIRECTION_OUTPUT)
		? meter_output_identity()
		: SDK_AUDIO_METER_IDENTITY_UNKNOWN;
	snapshot->gain_reduction_events =
		(direction == SDK_AUDIO_METER_DIRECTION_OUTPUT)
		? gain_reduction_count : 0U;
	if ((flags & SDK_AUDIO_METER_RESULT_HOLD_RESET) != 0U) {
		/* Consume-on-read (R8): the ISR writer restarts the
		 * peak-hold window at the next completed period -- the
		 * read itself stays a pure observer of the hold. */
		m->read_seq++;
	}
	return 0;
}

/* Reset the measured instance. Called from boot/warm-reset context
 * with playback torn down: the ISRs are not feeding meters there. */
static void meter_reset_all(void)
{
	int d;

	for (d = 0; d < METER_DIRECTIONS; d++) {
		struct audio_meter_dir *m = &meters[d];

		m->generation = 0;
		m->peak_hold_ch1 = 0;
		m->peak_hold_ch2 = 0;
		m->clip_count = 0;
		m->underrun_count = 0;
		m->overrun_count = 0;
		m->read_seq = 0;
		m->seen_read_seq = 0;
		m->clip_open = 0;
		m->identity = SDK_AUDIO_METER_IDENTITY_UNKNOWN;
	}
	producer_armed = 0;
	producer_arm_seq = 0;
	producer_last_seq = 0;
}

/* ---- public surface ---- */

void audio_scene_init(void)
{
	memcpy(scenes, default_scenes, sizeof(scenes));
	active_scene_index = 0;
	baseline_paula = AUDIO_SCENE_DEFAULT_BASELINE_PAULA;
	baseline_ax = AUDIO_SCENE_DEFAULT_BASELINE_AX;
	ceiling_paula = AUDIO_SCENE_DEFAULT_CEILING_PAULA;
	ceiling_ax = AUDIO_SCENE_DEFAULT_CEILING_AX;
	memset(trims, 0, sizeof(trims));
	memset(owner_participating, 0, sizeof(owner_participating));
	memset(staging, 0, sizeof(staging));
	baseline_staged = 0;
	calibration_staged = 0;
	separation = AUDIO_SCENE_DEFAULT_SEPARATION;
	separation_staged = 0;
	commit_in_progress = 0;
	commit_stepping = 0;
	reload_claimed = 0;
	memset(&commit, 0, sizeof(commit));
	memset(&save, 0, sizeof(save));
	zz_config_save_end();
	pending_valid = 0;
	pending_target = 0;
	pending_dirty = 0;
	pending_fast = 0;
	memset(rollbacks, 0, sizeof(rollbacks));
	memset(&last_mixer_stage, 0, sizeof(last_mixer_stage));
	/* audio_adau_init leaves the DSP holding the power-on state the
	 * module defaults describe (scene 0 at the default baseline
	 * legs); record it as the applied state so the first
	 * differential commit diffs against the truth. Boot's
	 * apply_after_dsp_init re-establishes it through real writes. */
	{
		struct volume_resolution vol;
		struct mixer_stage stage;

		resolve_output_volume(&scenes[active_scene_index], &vol);
		compute_mixer_stage(vol.chain_linear * vol.linear, &stage);
		fast_record_applied(&scenes[active_scene_index], &vol,
			&stage, separation);
	}
	gain_reduction_count = 0;
	have_last_gain_reduction = 0;
	meter_reset_all();
	module_initialized = 1;
	authority_claimed = 1;
}

void audio_scene_reset_for_dsp_init(void)
{
	limiter_bench_reset();
	/* The DSP instance the counters described was just replaced, and
	 * the reset tore every owner session -- and every uncommitted
	 * staged edit's client -- down (R10). Any incremental commit in
	 * flight describes the replaced DSP: drop it, along with its
	 * coalesced follow-up and any optimistic staged state. */
	commit_in_progress = 0;
	pending_valid = 0;
	pending_dirty = 0;
	pending_fast = 0;
	rollbacks[RB_RUNNING].valid = 0;
	rollbacks[RB_QUEUED].valid = 0;
	/* An in-flight CFG save describes an SD transaction the reset
	 * hook abandons (zz_config_save_reset drops its junk temp); drop
	 * the machine the same way so a post-reset save is not refused
	 * BUSY and the reported status settles. */
	if (save.phase != SAVE_IDLE)
		save_settle(AUDIO_SCENE_SAVE_IO_ERROR);
	last_applied_valid = 0;
	gain_reduction_count = 0;
	have_last_gain_reduction = 0;
	memset(trims, 0, sizeof(trims));
	memset(owner_participating, 0, sizeof(owner_participating));
	memset(staging, 0, sizeof(staging));
	baseline_staged = 0;
	calibration_staged = 0;
	separation_staged = 0;
	meter_reset_all();
}

int audio_scene_apply_after_dsp_init(void)
{
	if (!module_initialized)
		return -1;
	/* The reset supersedes a runtime reload, and commit_flush() below
	 * cannot drain while one holds the chain. */
	audio_scene_reload_release();
	audio_scene_reset_for_dsp_init();
	/* The reset path has no client waiting on the reply, so the
	 * machine runs synchronously to its terminal state here. */
	commit_begin(active_scene_index, 0);
	commit_flush();
	return commit.failed ? -1 : 0;
}

int audio_scene_quiescent(void)
{
	return module_initialized && !limiter_bench.active &&
		!commit_in_progress && !pending_valid &&
		save.phase == SAVE_IDLE && !baseline_staged &&
		!calibration_staged && !separation_staged;
}

int audio_scene_reload_claim(void)
{
	if (reload_claimed || !audio_scene_quiescent())
		return -1;
	reload_claimed = 1;
	return 0;
}

int audio_scene_reload_claimed(void)
{
	return reload_claimed;
}

void audio_scene_reload_begin(void)
{
	/* Unlike an Amiga reset, the owners, their trims, any staged edits
	 * and the bound playback sessions are still live: keep them and
	 * their meters (the meters scan TX periods, not DSP state), and
	 * replay the applied scene in full onto the reloaded DSP. The loader
	 * has already muted both channels. Invalidate the diff so every
	 * parameter goes through the incremental safeload path, with the
	 * volume words last. A full non-differential commit would still
	 * block a pass for an entire biquad. */
	last_applied_valid = 0;
	commit_begin(active_scene_index, 1);
}

int audio_scene_reload_step(void)
{
	if (commit_in_progress)
		commit_step();
	/* Normal edits repair a partial safeload before returning control.
	 * Recovery owns the chip until the next reset, which discards those
	 * slots. Never spin in LPF/SEP recovery or restore a partial mix. */
	if (commit.failed) {
		commit_in_progress = 0;
		return -1;
	}
	return commit_in_progress ? 0 : 1;
}

void audio_scene_reload_release(void)
{
	if (!reload_claimed)
		return;
	/* A replay still in flight is abandoned: the host reset that
	 * cancels it applies the whole chain again. */
	commit_in_progress = 0;
	pending_valid = 0;
	pending_dirty = 0;
	pending_fast = 0;
	reload_claimed = 0;
}

static int scene_def_valid(const struct audio_scene_def *def)
{
	int i;
	int nul = 0;

	if (def->lpf_hz < LPF_HZ_MIN || def->lpf_hz > LPF_HZ_MAX)
		return 0;
	if (def->prefactor > 100 || def->volume > 100 || def->pan > 100)
		return 0;
	for (i = 0; i < AUDIO_SCENE_EQ_BANDS; i++)
		if (def->eq[i] > 100)
			return 0;
	/* The label: printable ASCII up to the first NUL, then a zero
	 * tail (an all-zero name is valid: it means "default label" and
	 * is what a whole-definition write of a freshly zeroed struct
	 * carries). */
	for (i = 0; i <= AUDIO_SCENE_NAME_MAX; i++) {
		char ch = def->name[i];

		if (nul) {
			if (ch != 0)
				return 0;
		} else if (ch == 0) {
			nul = 1;
		} else if (ch < 0x20 || ch > 0x7e) {
			return 0;
		}
	}
	return 1;
}

int audio_scene_select(uint8_t index)
{
	if (index >= AUDIO_SCENE_COUNT || !module_initialized)
		return -1;
	active_scene_index = index;
	if (commit_in_progress) {
		/* Coalesce: the running machine completes first (its
		 * snapshot), then a fresh machine applies this target. */
		pending_valid = 1;
		pending_target = index;
		pending_fast = 0;
		return 0;
	}
	/* A scene select replaces the whole chain: full fade path. */
	commit_begin(index, 0);
	return 0;
}

int audio_scene_write(uint8_t index, const struct audio_scene_def *def)
{
	if (index >= AUDIO_SCENE_COUNT || def == NULL ||
			!module_initialized)
		return -1;
	if (!scene_def_valid(def))
		return -1;
	scenes[index] = *def;
	if (index != active_scene_index)
		return 0;
	if (commit_in_progress) {
		pending_valid = 1;
		pending_target = index;
		pending_dirty = 1;
		pending_fast = 0;
		return 0;
	}
	/* A whole-definition edit replaces the chain: full fade path. */
	commit_begin(index, 0);
	return 0;
}

const struct audio_scene_def *audio_scene_get(uint8_t index)
{
	if (index >= AUDIO_SCENE_COUNT)
		return NULL;
	return &scenes[index];
}

uint8_t audio_scene_active_index(void)
{
	return active_scene_index;
}

int audio_scene_set_baseline(uint8_t paula, uint8_t ax)
{
	if (!module_initialized)
		return -1;
	if (paula > ceiling_paula || ax > ceiling_ax)
		return -1;
	baseline_paula = paula;
	baseline_ax = ax;
	/* The baseline participates in scene resolution, so re-run the
	 * differential commit for mixer and possibly output volume. */
	if (commit_in_progress) {
		pending_valid = 1;
		pending_target = active_scene_index;
		pending_dirty = 1;
		pending_fast = 1;
		return 0;
	}
	commit_begin(active_scene_index, 1);
	return 0;
}

uint8_t audio_scene_baseline_paula(void)
{
	return baseline_paula;
}

uint8_t audio_scene_baseline_ax(void)
{
	return baseline_ax;
}

int audio_scene_set_separation(uint8_t percent)
{
	if (!module_initialized || percent > SDK_AUDIO_SEPARATION_MAX)
		return -1;
	separation = percent;
	/* A live edit: the differential machine writes the crossfeed
	 * group only. */
	if (commit_in_progress) {
		pending_valid = 1;
		pending_target = active_scene_index;
		pending_dirty = 1;
		pending_fast = 1;
		return 0;
	}
	commit_begin(active_scene_index, 1);
	return 0;
}

uint8_t audio_scene_separation(void)
{
	return separation;
}

int audio_scene_set_calibration(uint16_t new_ceiling_paula,
	uint16_t new_ceiling_ax)
{
	if (!module_initialized ||
			new_ceiling_paula < SDK_AUDIO_CEILING_MIN ||
			new_ceiling_paula > SDK_AUDIO_CEILING_MAX ||
			new_ceiling_ax < SDK_AUDIO_CEILING_MIN ||
			new_ceiling_ax > SDK_AUDIO_CEILING_MAX)
		return -1;
	ceiling_paula = new_ceiling_paula;
	ceiling_ax = new_ceiling_ax;
	if (commit_in_progress) {
		pending_valid = 1;
		pending_target = active_scene_index;
		pending_dirty = 1;
		pending_fast = 1;
		return 0;
	}
	commit_begin(active_scene_index, 1);
	return 0;
}

uint16_t audio_scene_ceiling_paula(void)
{
	return ceiling_paula;
}

uint16_t audio_scene_ceiling_ax(void)
{
	return ceiling_ax;
}

/* ---- staged edits and the commit surface (U4) ---- */

int audio_scene_stage_param(uint8_t index, uint32_t param,
	uint32_t value)
{
	struct scene_staging *st;

	if (!module_initialized)
		return -1;
	if (param == SDK_AUDIO_SCENE_PARAM_BASELINE) {
		/* Operator balance (R17): a global, so the scene index is
		 * ignored; it joins the next commit. */
		uint32_t paula = SDK_AUDIO_BALANCE_CH1(value);
		uint32_t ax = SDK_AUDIO_BALANCE_CH2(value);
		/* A leg beyond its measured clean ceiling
		 * is refused at stage (SDK_STATUS_BAD_REQUEST) so the
		 * operator UI snaps the slider back instead of accepting a
		 * value the save validator would reject. */
		if (paula > ceiling_paula || ax > ceiling_ax)
			return -1;
		staged_baseline_paula = (uint8_t)paula;
		staged_baseline_ax = (uint8_t)ax;
		baseline_staged = 1;
		return 0;
	}
	if (param == SDK_AUDIO_SCENE_PARAM_CALIBRATION) {
		uint32_t paula = SDK_AUDIO_CALIBRATION_PAULA(value);
		uint32_t ax = SDK_AUDIO_CALIBRATION_AX(value);
		if (paula < SDK_AUDIO_CEILING_MIN ||
				paula > SDK_AUDIO_CEILING_MAX ||
				ax < SDK_AUDIO_CEILING_MIN ||
				ax > SDK_AUDIO_CEILING_MAX)
			return -1;
		staged_ceiling_paula = (uint16_t)paula;
		staged_ceiling_ax = (uint16_t)ax;
		calibration_staged = 1;
		return 0;
	}
	if (param == SDK_AUDIO_SCENE_PARAM_SEPARATION) {
		/* Operator setting for the whole card output: a global, so
		 * the scene index is ignored; it joins the next commit. */
		if (value > SDK_AUDIO_SEPARATION_MAX)
			return -1;
		staged_separation = (uint8_t)value;
		separation_staged = 1;
		return 0;
	}
	if (index >= AUDIO_SCENE_COUNT)
		return -1;

	st = &staging[index];
	if (!st->has_draft) {
		/* Seed the draft from the live definition so partial edits
		 * compose; nothing is applied until the commit. A consumed
		 * draft also resets the NAME accumulator: the first NAME
		 * chunk of the next rename opens a fresh name. */
		st->draft = scenes[index];
		st->has_draft = 1;
		st->name_chunks = 0;
		st->name_open = 0;
		st->name_closed = 0;
	}
	if (param == SDK_AUDIO_SCENE_PARAM_NAME) {
		/* Scene label chunk (two printable ASCII chars, or the
		 * 0x0000 terminator). A rename stages the COMPLETE name,
		 * then commits once: the first chunk of a fresh accumulator
		 * clears the old name and lands at chunk 0, terminator
		 * chunks after the first are ignored (zero-padding is
		 * idempotent), and a non-terminator chunk after the
		 * terminator restarts the name -- so a client prepending a
		 * guard terminator self-heals a partial earlier attempt.
		 * Names never join the DSP write set; this only shapes the
		 * label that rides along with the next commit. */
		uint8_t c1 = (uint8_t)((value >> 8) & 0xffU);
		uint8_t c2 = (uint8_t)(value & 0xffU);

		if (value > 0xffffU)
			return -1;
		if (c1 == 0 && c2 == 0) {
			/* Terminator: close the accumulator. On a fresh
			 * draft it opens an empty name (a guard terminator
			 * wipes any residue of an earlier attempt);
			 * terminators after the first are padding no-ops. */
			if (!st->name_open) {
				memset(st->draft.name, 0,
					sizeof(st->draft.name));
				st->name_chunks = 0;
				st->name_open = 1;
			}
			if (!st->name_closed &&
					st->name_chunks <
					AUDIO_SCENE_NAME_CHUNKS) {
				st->draft.name[2 * st->name_chunks] = 0;
				st->draft.name[2 * st->name_chunks + 1] = 0;
			}
			st->name_closed = 1;
			return 0;
		}
		/* Non-terminator: the first char carries the position, so
		 * it must be printable (a NUL first char only exists in
		 * the pure terminator above). */
		if (c1 < 0x20 || c1 > 0x7e)
			return -1;
		if (c2 != 0 && (c2 < 0x20 || c2 > 0x7e))
			return -1;
		if (st->name_closed || !st->name_open) {
			memset(st->draft.name, 0, sizeof(st->draft.name));
			st->name_chunks = 0;
			st->name_open = 1;
			st->name_closed = 0;
		}
		if (st->name_chunks >= AUDIO_SCENE_NAME_CHUNKS)
			return -1; /* 16 chars staged, no room for more */
		st->draft.name[2 * st->name_chunks] = (char)c1;
		st->draft.name[2 * st->name_chunks + 1] = (char)c2;
		st->name_chunks++;
		return 0;
	}
	if (param == SDK_AUDIO_SCENE_PARAM_LPF) {
		if (value < LPF_HZ_MIN || value > LPF_HZ_MAX)
			return -1;
		st->draft.lpf_hz = (uint16_t)value;
		return 0;
	}
	if (param >= SDK_AUDIO_SCENE_PARAM_EQ_BAND_1 &&
			param <= SDK_AUDIO_SCENE_PARAM_EQ_BAND_10) {
		if (value > 100)
			return -1;
		st->draft.eq[param - SDK_AUDIO_SCENE_PARAM_EQ_BAND_1] =
			(uint8_t)value;
		return 0;
	}
	if (param == SDK_AUDIO_SCENE_PARAM_PREFACTOR ||
			param == SDK_AUDIO_SCENE_PARAM_VOLUME ||
			param == SDK_AUDIO_SCENE_PARAM_PAN) {
		if (value > 100)
			return -1;
		if (param == SDK_AUDIO_SCENE_PARAM_PREFACTOR)
			st->draft.prefactor = (uint8_t)value;
		else if (param == SDK_AUDIO_SCENE_PARAM_VOLUME)
			st->draft.volume = (uint8_t)value;
		else
			st->draft.pan = (uint8_t)value;
		return 0;
	}
	return -1;
}

int audio_scene_commit_staged(uint8_t index)
{
	struct staged_rollback capture;
	int apply = 0;

	if (!module_initialized || index >= AUDIO_SCENE_COUNT)
		return -1;

	/* The applying machine reads the live tables, so the staged
	 * edits are taken optimistically first; if that machine
	 * ultimately fails, this pre-commit capture is restored and the
	 * failed machine does NOT record its state as applied, so a
	 * retry re-writes the diff instead of returning OK with zero
	 * writes (the edit set would be lost). */
	memset(&capture, 0, sizeof(capture));

	/* A staged operator baseline joins the same commit (R17). */
	if (baseline_staged) {
		capture.baseline_saved = 1;
		capture.baseline_paula = baseline_paula;
		capture.baseline_ax = baseline_ax;
		baseline_paula = staged_baseline_paula;
		baseline_ax = staged_baseline_ax;
		baseline_staged = 0;
		apply = 1;
	}
	if (calibration_staged) {
		capture.calibration_saved = 1;
		capture.ceiling_paula = ceiling_paula;
		capture.ceiling_ax = ceiling_ax;
		ceiling_paula = staged_ceiling_paula;
		ceiling_ax = staged_ceiling_ax;
		calibration_staged = 0;
		apply = 1;
	}
	if (separation_staged) {
		capture.separation_saved = 1;
		capture.separation = separation;
		separation = staged_separation;
		separation_staged = 0;
		apply = 1;
	}
	if (staging[index].has_draft) {
		/* Stage-time validation keeps every draft a valid scene. */
		capture.scene_saved[index] = 1;
		capture.scene[index] = scenes[index];
		capture.staging[index] = staging[index];
		scenes[index] = staging[index].draft;
		staging[index].has_draft = 0;
		if (index == active_scene_index)
			apply = 1;
	}
	if (!apply)
		return 0; /* inactive slot, nothing can fail: consumed */
	capture.valid = 1;
	if (commit_in_progress) {
		/* A machine is mid-flight on its own snapshot; the staged
		 * state is applied by the coalesced follow-up machine,
		 * which adopts this capture -- composed with any earlier
		 * queued one -- as its own rollback record, so it can
		 * survive neither overwritten by the running machine's
		 * failure nor cleared by its success. */
		if (rollbacks[RB_QUEUED].valid)
			rollback_merge(&rollbacks[RB_QUEUED], &capture);
		else
			rollbacks[RB_QUEUED] = capture;
		pending_valid = 1;
		pending_target = active_scene_index;
		pending_dirty = 1;
		pending_fast = 1;
		return 0;
	}
	/* A live edit commit runs differentially: only the parameters
	 * the staging changed, no fade envelope. */
	rollbacks[RB_RUNNING] = capture;
	commit_begin(active_scene_index, 1);
	return 0;
}

void audio_scene_control_state(struct audio_scene_control_state *out)
{
	if (out == NULL)
		return;
	out->active_scene = active_scene_index;
	out->scene_count = AUDIO_SCENE_COUNT;
	out->baseline_paula = baseline_paula;
	out->baseline_ax = baseline_ax;
	out->trim_paula = last_mixer_stage.paula;
	out->trim_ax = last_mixer_stage.ax;
	out->trim_bounded = last_mixer_stage.bounded;
	out->ceiling = (uint32_t)audio_scene_enforced_boundary();
	out->ceiling_paula = ceiling_paula;
	out->ceiling_ax = ceiling_ax;
	out->separation = separation;
	out->save_status = (uint32_t)audio_scene_save_status();
}

static int appendf(char *buf, unsigned size, int off, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (off < 0 || (unsigned)off >= size) return -1;
	va_start(ap, fmt);
	n = vsnprintf(buf + off, size - off, fmt, ap);
	va_end(ap);
	if (n < 0 || (unsigned)n >= size - off) return -1;
	return off + n;
}

/* Serialize the live audio state as the CFG audio block (KTD4 key
 * grammar; zz_config.c parses the same names). Appends at off and
 * returns the new length, or -1 when it does not fit. */
static int audio_scene_emit_keys(char *buf, unsigned size, int off)
{
	const struct zz_config *c = zz_config_get();
	int i, k;

	off = appendf(buf, size, off, "audio_active = %u\n",
		(unsigned)active_scene_index);
	if (off < 0) return -1;
	off = appendf(buf, size, off, "audio_baseline = %u\n",
		((unsigned)baseline_paula << 8) | (unsigned)baseline_ax);
	if (off < 0) return -1;
	off = appendf(buf, size, off, "audio_separation = %u\n",
		(unsigned)separation);
	if (off < 0) return -1;
	if (c->audio_limiter_present) {
		off = appendf(buf, size, off, "audio_limiter = %u\n",
			(unsigned)c->audio_limiter);
		if (off < 0) return -1;
	}
	off = appendf(buf, size, off, "audio_ceiling_paula = %u\n",
		(unsigned)ceiling_paula);
	if (off < 0) return -1;
	off = appendf(buf, size, off, "audio_ceiling_ax = %u\n",
		(unsigned)ceiling_ax);
	if (off < 0) return -1;

	for (i = 0; i < AUDIO_SCENE_COUNT; i++) {
		const struct audio_scene_def *s = &scenes[i];

		off = appendf(buf, size, off, "audio_scene%d_lpf = %u\n",
			i, (unsigned)s->lpf_hz);
		if (off < 0) return -1;
		for (k = 0; k < 5; k++) {
			off = appendf(buf, size, off,
				"audio_scene%d_eq%d%d = %u\n",
				i, 2 * k, 2 * k + 1,
				(unsigned)s->eq[2 * k] * 128u +
				(unsigned)s->eq[2 * k + 1]);
			if (off < 0) return -1;
		}
		off = appendf(buf, size, off, "audio_scene%d_out = %u\n",
			i, (unsigned)s->prefactor * 128u +
			(unsigned)s->volume);
		if (off < 0) return -1;
		off = appendf(buf, size, off, "audio_scene%d_pan = %u\n",
			i, (unsigned)s->pan);
		if (off < 0) return -1;
		/* The label, two chars per key, zero-padded with
		 * terminator chunks (nm1..nm8 share the CFG grammar with
		 * the SCENE_WRITE NAME param). */
		for (k = 0; k < AUDIO_SCENE_NAME_CHUNKS; k++) {
			off = appendf(buf, size, off,
				"audio_scene%d_nm%d = %u\n",
				i, k + 1,
				(unsigned)(uint8_t)s->name[2 * k] * 256u +
				(unsigned)(uint8_t)s->name[2 * k + 1]);
			if (off < 0) return -1;
		}
	}
	return off;
}


static int save_prepare(void)
{
	struct volume_resolution vol;
	int n, i;

	/* R15: validate every slot because the writer persists all slots.
	 * This runs only after the prior DSP commit has settled, so a
	 * failed staged commit has already restored the pre-commit tables. */
	for (i = 0; i < AUDIO_SCENE_COUNT; i++) {
		resolve_output_volume(&scenes[i], &vol);
		if (vol.reduced) {
			save.status = AUDIO_SCENE_SAVE_REJECTED;
			return AUDIO_SCENE_SAVE_REJECTED;
		}
	}

	/* Capture only the audio block now. The save machine reads the live
	 * CFG after recovering an interrupted rename, then splices this
	 * immutable snapshot into that text. */
	n = audio_scene_emit_keys(save_buf, sizeof(save_buf), 0);
	if (n < 0) {
		save.status = AUDIO_SCENE_SAVE_IO_ERROR;
		return AUDIO_SCENE_SAVE_IO_ERROR;
	}
	save.audio_len = (unsigned)n;
	save.steps = 0;
	save.phase = SAVE_RECOVER_BAK;
	return AUDIO_SCENE_SAVE_QUEUED;
}

int audio_scene_save_start(uint8_t index)
{
	if (limiter_bench.active)
		return AUDIO_SCENE_SAVE_REJECTED;
	if (index >= AUDIO_SCENE_COUNT || !module_initialized)
		return -1;
	if (save.phase != SAVE_IDLE)
		return AUDIO_SCENE_SAVE_BUSY;

	save.steps = 0;
	save.audio_len = 0;
	save.live_len = 0;
	save.failed = 0;
	if (commit_in_progress) {
		save.phase = SAVE_WAIT_COMMIT;
		return AUDIO_SCENE_SAVE_QUEUED;
	}
	return save_prepare();
}

int audio_scene_save_status(void)
{
	if (save.phase != SAVE_IDLE)
		return AUDIO_SCENE_SAVE_QUEUED;
	return save.status;
}


/* Boot default when no operator baseline is saved:
 * measured Paula/AHI parity -- Paula at 3/4 of its clean ceiling, AX
 * exactly 2x Paula capped by the AX clean ceiling (36/72 at the 48/80
 * calibration). Saved state always wins. */
void audio_scene_baseline_apply_parity_default(void)
{
	uint32_t paula = ((uint32_t)ceiling_paula * 3U) / 4U;
	uint32_t ax = paula * 2U;

	if (ax > (uint32_t)ceiling_ax)
		ax = ceiling_ax;
	if (paula > (uint32_t)UINT8_MAX)
		paula = UINT8_MAX;
	if (ax > (uint32_t)UINT8_MAX)
		ax = UINT8_MAX;
	baseline_paula = (uint8_t)paula;
	baseline_ax = (uint8_t)ax;
}

void audio_scene_load_config(void)
{
	const struct zz_config *c = zz_config_get();
	int i, k;

	/* Fold the parsed audio keys into scene state (R10). Absent keys
	 * keep the built-in defaults; a stored scene that no longer
	 * validates degrades to its default as a unit. */
	for (i = 0; i < AUDIO_SCENE_COUNT; i++) {
		struct audio_scene_def def = default_scenes[i];
		uint16_t mask = c->audio_scene_mask[i];
		uint16_t packed;

		if (mask & (1u << 0))
			def.lpf_hz = c->audio_scene_lpf[i];
		for (k = 0; k < 5; k++) {
			if (!(mask & (1u << (1 + k))))
				continue;
			packed = c->audio_scene_eq[i][k];
			def.eq[2 * k] = (uint8_t)(packed / 128);
			def.eq[2 * k + 1] = (uint8_t)(packed % 128);
		}
		if (mask & (1u << 6)) {
			packed = c->audio_scene_out[i];
			def.prefactor = (uint8_t)(packed / 128);
			def.volume = (uint8_t)(packed % 128);
		}
		if (mask & (1u << 7))
			def.pan = (uint8_t)c->audio_scene_pan[i];
		/* The label chunks rebuild the name as a unit: absent
		 * chunks are the zero padding the writer emits, and an
		 * all-NUL result (an explicitly emptied name) falls back
		 * to the built-in default label. */
		if (mask & 0xff00u) {
			memset(def.name, 0, sizeof(def.name));
			for (k = 0; k < AUDIO_SCENE_NAME_CHUNKS; k++) {
				if (!(mask & (1u << (8 + k))))
					continue;
				packed = c->audio_scene_nm[i][k];
				def.name[2 * k] = (char)(uint8_t)(packed >> 8);
				def.name[2 * k + 1] =
					(char)(uint8_t)(packed & 0xff);
			}
			if (def.name[0] == 0)
				strcpy(def.name, default_scenes[i].name);
		}
		if (mask && scene_def_valid(&def))
			scenes[i] = def;
	}
	if (c->audio_ceiling_paula_present &&
			c->audio_ceiling_ax_present) {
		ceiling_paula = c->audio_ceiling_paula;
		ceiling_ax = c->audio_ceiling_ax;
	}
	if (c->audio_active_present &&
	    c->audio_active < AUDIO_SCENE_COUNT)
		active_scene_index = (uint8_t)c->audio_active;
 	if (c->audio_baseline_present) {
 		baseline_paula = (uint8_t)(c->audio_baseline >> 8);
 		baseline_ax = (uint8_t)(c->audio_baseline & 0xff);
 	}
	else {
		audio_scene_baseline_apply_parity_default();
	}
	if (c->audio_separation_present)
		separation = c->audio_separation;
}


int audio_scene_trim_submit(uint8_t owner, int16_t paula, int16_t ax,
	struct audio_scene_trim_result *result)
{
	struct mixer_stage stage;
	struct trim_state prev_trim;
	uint8_t prev_participating;

	if (result != NULL)
		memset(result, 0, sizeof(*result));
	if (owner < AUDIO_SCENE_OWNER_AHI || owner >=
			AUDIO_SCENE_OWNER_SLOTS || !module_initialized)
		return -1;

	/* Install the requested trim, then let the DSP write decide: a
	 * failed restage rolls the owner back to its previous trim and
	 * participation (review 3855833169), so software keeps
	 * describing the legs the DSP still holds and a retry
	 * re-issues the write instead of silently diverging. */
	prev_trim = trims[owner];
	prev_participating = owner_participating[owner];
	trims[owner].paula = paula;
	trims[owner].ax = ax;
	owner_participating[owner] = 1;
	if (restage_mixer(&stage) != 0) {
		trims[owner] = prev_trim;
		owner_participating[owner] = prev_participating;
		return -1;
	}
	/* A machine mid-flight would overwrite these legs with its
	 * start-time snapshot at its mixer step; coalesce a re-apply so
	 * the trim lands for good. The submit's own write above still
	 * satisfies the immediate applied-legs report. */
	if (commit_in_progress) {
		pending_valid = 1;
		pending_target = active_scene_index;
		pending_dirty = 1;
	}

	if (result != NULL) {
		result->bounded = stage.bounded;
		result->mixer_paula = stage.paula;
		result->mixer_ax = stage.ax;
		result->trim_bound = stage.trim_bound;
	}
	return 0;
}

int audio_scene_trim_release(uint8_t owner)
{
	struct mixer_stage stage;
	struct trim_state prev_trim;

	if (owner < AUDIO_SCENE_OWNER_AHI ||
			owner >= AUDIO_SCENE_OWNER_SLOTS ||
			!module_initialized)
		return -1;
	/* Idempotent (review 3854408614): an owner with no participating
	 * trim is already released -- no composition, no mixer restage,
	 * no coalesced re-apply. A neutral submit from an owner that
	 * never trimmed therefore stays write-free. */
	if (!owner_participating[owner])
		return 0;
	/* Transactional (review 3855833169): drop the trim, then let
	 * the DSP write decide. On failure the owner still holds its
	 * trim in software exactly as the DSP still holds it in
	 * hardware -- the reported mixer state stays at the legs that
	 * were last written, no re-apply is queued, and a retry
	 * re-enters the full release path and re-issues the neutral
	 * write. */
	prev_trim = trims[owner];
	trims[owner].paula = 0;
	trims[owner].ax = 0;
	owner_participating[owner] = 0;
	if (restage_mixer(&stage) != 0) {
		trims[owner] = prev_trim;
		owner_participating[owner] = 1;
		return -1;
	}
	if (commit_in_progress) {
		pending_valid = 1;
		pending_target = active_scene_index;
		pending_dirty = 1;
	}
	return 0;
}

int audio_scene_lease_gain_compose(uint32_t requested,
	struct audio_scene_lease_gain_result *result)
{
	struct volume_resolution vol;
	struct mixer_stage stage;
	double master;
	double allowed_ax;
	double bound;
	uint32_t applied;

	if (result != NULL)
		memset(result, 0, sizeof(*result));
	if (requested > 255U)
		return -1;

	/* The legs the current composition leaves applied under the
	 * active scene (the same resolution restage_mixer feeds the
	 * DSP): the lease rides the AX leg, so its linear boost scales
	 * exactly that leg while the Paula leg holds its share of the
	 * boundary budget. A silent chain (master at zero) can never
	 * compose above anything -- the boost passes through, mirroring
	 * compute_mixer_stage's silent-chain rule. */
	resolve_output_volume(&scenes[active_scene_index], &vol);
	compute_mixer_stage(vol.chain_linear * vol.linear, &stage);
	if (vol.chain_linear * vol.linear <= 0.0 || stage.ax == 0U) {
		if (result != NULL) {
			result->applied = (uint8_t)requested;
			result->gain_bound = 255.0;
		}
		return 0;
	}

	/* Boundary budget left for the boosted AX leg: the enforced
	 * boundary over the master chain, minus the Paula leg's
	 * weighted share. compute_mixer_stage already bounded the pair,
	 * so the remainder is never below the un-boosted leg: unity is
	 * never bounded away, only boost above it. */
	master = vol.chain_linear * vol.linear;
	allowed_ax = audio_scene_enforced_boundary() / master -
		(double)stage.paula * paula_weight();
	if (allowed_ax < 0.0)
		allowed_ax = 0.0;
	bound = 128.0 * allowed_ax / (double)stage.ax;

	applied = (uint32_t)bound;   /* floor: never round above the bound */
	if (applied > 255U)
		applied = 255U;
	if (requested < applied)
		applied = requested;
	if (result != NULL) {
		result->applied = (uint8_t)applied;
		result->bounded = applied < requested;
		result->gain_bound = bound;
	}
	return 0;
}

int audio_scene_authority_active(void)
{
	return authority_claimed;
}

int audio_scene_register_write_blocked(uint32_t audio_param)
{
	/* Master-chain parameters (ax.h AP_DSP_SET_LOWPASS ..
	 * AP_DSP_SET_STEREO_VOLUME) are never writable through the
	 * register path: a register write is by definition not issued
	 * by the scene module. The raw DSP upload is closed behind the
	 * same authority once the control plane is running (R2). */
	if (audio_param >= AP_DSP_SET_LOWPASS &&
			audio_param <= AP_DSP_SET_STEREO_VOLUME)
		return 1;
	if (audio_param == AP_DSP_UPLOAD)
		return authority_claimed;
	return 0;
}

uint32_t audio_scene_gain_reduction_events(void)
{
	return gain_reduction_count;
}

const struct audio_scene_gain_event *
audio_scene_last_gain_reduction(void)
{
	if (!have_last_gain_reduction)
		return NULL;
	return &last_gain_reduction;
}

#include "audio_limiter_bench.inc"
