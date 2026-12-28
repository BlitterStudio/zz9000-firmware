/*
 * ZZ9000AX audio fabric compositor core (plan U2).
 *
 * The single writer of the formatter TX ring. This module absorbed the
 * AX playback pump's per-period fill loop (fill-frontier scheduling,
 * per-period retirement, cache discipline and the silence policy)
 * from sdk_mailbox.c's TX ISR; the producer side (decode feeds,
 * backpressure kicks, drain accounting) stayed there and registers
 * here through audio_fabric_producer_ops. The fill loop is a
 * behavior-preserving port of the pre-fabric pump (KTD6: bit-identical
 * ring contents for identical single-producer inputs -- proven against
 * the captured golden by test/audio); the additions are the bounded
 * slot table (R4), the saturating int32 mix (KTD4) and per-slot
 * underrun isolation (R8). The mailbox lease plane (begin/submit/
 * release, metering, card-side ring state) lives in
 * audio_fabric_lease.c; the two translation units share the slot-table
 * layout through audio_fabric_internal.h.
 *
 * ISR contract: audio_fabric_isr() runs from the audio formatter
 * period interrupt (isr_audio, every 20 ms), is integer-only, touches
 * no VFP state, no scheduler, no console, and meets the 20 ms deadline
 * by construction (bounded ring walk, bounded per-slot fill).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <string.h>

#include "audio_fabric.h"
#include "audio_fabric_internal.h"
#include "audio_playback_frontier.h"
#include "ax.h"
#include "memorymap.h"
#include "sdk_mailbox.h"
#include "sdk_smp_lock.h"
#include "xil_cache.h"

/* Instrument-build flags (plan U5, docs/audio-fabric.md): compile the
 * firmware with -DAUDIO_FABRIC_BENCH to add ISR cost measurement.
 * (The former AUDIO_FABRIC_BENCH_3SLOT extension is gone: both Z3
 * lease slots are natively grantable since the direct-ring plane.)
 * Firmware-only; every hook below is a compile-time guard, so
 * production and host-test builds carry none of this code. */
#if defined(AUDIO_FABRIC_BENCH) && defined(AUDIO_FABRIC_HOST_TEST)
#error "AUDIO_FABRIC_BENCH is a firmware-only instrument-build flag"
#endif

#ifdef AUDIO_FABRIC_BENCH
#include "xil_printf.h"
#include "xtime_l.h"
#endif

#define AUDIO_FABRIC_PERIOD_BYTES  AUDIO_BYTES_PER_PERIOD
#define AUDIO_FABRIC_RING_BYTES    AUDIO_TX_BUFFER_SIZE
#define AUDIO_FABRIC_TARGET_AHEAD \
	(AUDIO_FABRIC_RING_BYTES - 2U * AUDIO_FABRIC_PERIOD_BYTES)
typedef char fabric_target_is_default_fill_ahead[
	(AUDIO_FABRIC_TARGET_AHEAD ==
	 AUDIO_FABRIC_FILL_AHEAD_DEFAULT_PERIODS *
	 AUDIO_FABRIC_PERIOD_BYTES) ? 1 : -1];
#define AUDIO_FABRIC_RING_PERIODS \
	(AUDIO_FABRIC_RING_BYTES / AUDIO_FABRIC_PERIOD_BYTES)
#define AUDIO_FABRIC_MULTISLOT_MAX_FILLS 2U
#ifdef AUDIO_FABRIC_STATIC_TX_DIAG
static uint8_t g_fabric_static_tx_armed;
#endif

static struct {
	/* Stored ownership is IDLE or ACTIVE; LEGACY_EXCLUSIVE is
	 * derived from the register-fed playback state on read. */
	uint8_t ownership;
	uint32_t fill_offset;     /* next TX-ring byte, period-aligned */
	uint8_t rebuild_pending;  /* queued-period rebuild armed by a
	                           * direct-ring lease detach */
	/* Fill-ahead in periods; 0 is the default. The request is written by
	 * the main loop only, the effective value by the compositor ISR
	 * only (audio_fabric_fill_ahead_set). */
	uint8_t fill_ahead_request;
	uint8_t fill_ahead_effective;
	/* Playback clock. Retired frames are DMA periods crossed while a
	 * producer was live. The last offset is period-aligned; armed is
	 * clear across pause and idle so that gap is not billed. */
	uint64_t output_frames_retired;
	uint32_t output_clock_last;
	uint8_t output_clock_armed;
	/* One per audio_fabric_isr call while active: the producers' period
	 * clock (audio_fabric_isr_seq). */
	uint32_t isr_seq;
	uint8_t in_isr;
	struct audio_fabric_slot slot[AUDIO_FABRIC_SLOT_COUNT];
} g_audio_fabric;

/* Shared fill scratch: one period of source PCM, its stereo-expanded
 * copy, and the int32 accumulation the mix clamps from (KTD4). The
 * compositor is single-threaded (core-0 ISR, or the owner's frozen
 * setup window), so one shared set serves every slot; only the
 * converters are per-slot state. */
static int16_t g_fabric_src[AUDIO_FABRIC_PERIOD_BYTES / 2];
static int16_t g_fabric_stereo[AUDIO_FABRIC_PERIOD_BYTES / 2];
/* Mono expansion input for rate conversion: the converter cannot run in
 * place, and the staging slot IS g_fabric_stereo (PR #88 review), so the
 * expanded mono frames need their own buffer. */
static int16_t g_fabric_mono[AUDIO_FABRIC_PERIOD_BYTES / 2];
static int32_t g_fabric_mix[AUDIO_FABRIC_PERIOD_BYTES / 2];

#ifdef AUDIO_FABRIC_HOST_TEST
static uint8_t *g_fabric_tx;

void audio_fabric_host_set_tx_base(uint8_t *base)
{
	g_fabric_tx = base;
}
#else
#define g_fabric_tx ((uint8_t *)AUDIO_TX_BUFFER_ADDRESS)
#endif

/* Per-slot preconvert staging rings (converting leases only; slot 0
 * is the pump and the voice slot is a firmware-owned 48-kHz producer,
 * neither converts through staging). Whole 48-kHz
 * periods, 16 deep: the ISR never wants more than the fill target
 * ahead, and the queued-period rebuild replays at most the TX ring. */
static uint8_t g_lease_staging
	[AUDIO_FABRIC_LEASE_SLOTS]
	[AUDIO_FABRIC_LEASE_STAGING_PERIODS * AUDIO_FABRIC_PERIOD_BYTES]
	__attribute__((aligned(64)));

uint8_t *fabric_lease_staging_ring(uint32_t slot)
{
	if (slot < AUDIO_FABRIC_SLOT_MAILBOX ||
	    slot >= AUDIO_FABRIC_LEASE_SLOT_END)
		return NULL;
	return g_lease_staging[slot - AUDIO_FABRIC_SLOT_MAILBOX];
}

#ifdef AUDIO_FABRIC_HOST_TEST
/* Test-only evidence seam (drivers#83 follow-up): counts every
 * zz_audio_convert_stream call made from the compositor ISR context
 * (fill and queued-period rebuild). The lease preconvert staging keeps
 * rate conversion on the main loop, so a converting lease must leave
 * this at zero while its audio still flows. */
static uint32_t g_fabric_host_isr_conversions;

uint32_t audio_fabric_host_isr_conversions(void)
{
	return g_fabric_host_isr_conversions;
}
#endif

struct audio_fabric_slot *fabric_slot(uint32_t slot)
{
	if (slot >= AUDIO_FABRIC_SLOT_COUNT)
		return NULL;
	return &g_audio_fabric.slot[slot];
}

#ifdef AUDIO_FABRIC_HOST_TEST
/* Wrap-regression seam: shift a flowing converting lease's staging
 * cursors up by a staging-ring-aligned delta so `staged` lands a
 * couple of ring depths below the 2^32 boundary. Aligned shift keeps
 * seq % STAGING_PERIODS, the cost array's coherence, and the
 * outstanding depth intact, so the next publishes exercise the poll's
 * boundary rebase from a fully consistent state. */
void audio_fabric_host_preconvert_near_wrap(uint32_t slot)
{
	struct audio_fabric_slot *s = fabric_slot(slot);
	struct fabric_lease_preconvert *p;
	uint32_t target = 0xFFFFFFFFU -
		2U * AUDIO_FABRIC_LEASE_STAGING_PERIODS *
			AUDIO_FABRIC_PERIOD_BYTES + 1U;
	uint32_t ring_bytes = AUDIO_FABRIC_LEASE_STAGING_PERIODS *
		AUDIO_FABRIC_PERIOD_BYTES;
	uint32_t delta;

	if (s == NULL || !s->preconvert.active)
		return;
	p = &s->preconvert;
	/* Align the shift so the ring position is preserved exactly. */
	delta = target - p->staged;
	delta += (ring_bytes - delta % ring_bytes) % ring_bytes;
	if (p->consumed + delta < p->consumed)
		return;   /* would wrap consumed: caller retried too late */
	p->staged += delta;
	p->consumed += delta;
}
#endif

static int fabric_any_attached(void)
{
	uint32_t i;

	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		if (g_audio_fabric.slot[i].attached)
			return 1;
	}
	return 0;
}

static int fabric_any_live(void)
{
	uint32_t i;

	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		if (g_audio_fabric.slot[i].live)
			return 1;
	}
	return 0;
}

static uint32_t fabric_ready_source_count(void)
{
	uint32_t count = 0U;
	uint32_t i;

	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		const struct audio_fabric_slot *s = &g_audio_fabric.slot[i];

		if (s->live && !s->source.faulted && s->source.ring &&
		    s->source.produced_bytes > s->source.staged_bytes)
			count++;
	}
	return count;
}

/* Catch-up runs before the source-snapshot refresh. Lease readiness,
 * converting or bypass, is the cursor the tick just accepted. The
 * previous IRQ's snapshot can still show a bypass peer empty. Calling
 * snapshot here would consume the producer's snapshot budget. */
static uint32_t fabric_catchup_ready_count(void)
{
	uint32_t count = 0U;
	uint32_t i;

	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		const struct audio_fabric_slot *s = &g_audio_fabric.slot[i];
		const struct audio_fabric_lease *l;

		if (!s->live)
			continue;
		l = &s->lease;
		if (l->ring != NULL && l->line_valid && l->paused == 0U &&
		    !l->tearing) {
			if (s->preconvert.active) {
				if (s->preconvert.staged > s->preconvert.consumed ||
				    (!l->codec.enabled &&
				     l->write_cursor > s->preconvert.src_consumed))
					count++;
			} else if (l->write_cursor > l->consumed) {
				count++;
			}
		} else if (i == AUDIO_FABRIC_SLOT_PUMP) {
			/* The pump cursor is not in the lease tick, and
			 * reading it through snapshot would consume the
			 * canonical producer read. A live pump may have
			 * published since the previous IRQ, so count it
			 * toward the multislot cap. */
			count++;
		} else if (!s->source.faulted && s->source.ring &&
			   s->source.produced_bytes > s->source.staged_bytes) {
			count++;
		}
	}
	return count;
}

/* Shared-frontier guard for restart callers: nonzero when any slot
 * other than `slot` is live. Re-arming the shared fill frontier under
 * a live mix would re-fill the other producers' staged periods and
 * double-count their staging, so media resume skips the re-arm while
 * this is set (the same guard the lease-submit path applies). */
int audio_fabric_others_live(uint32_t slot)
{
	uint32_t i;

	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		if (i != slot && g_audio_fabric.slot[i].live)
			return 1;
	}
	return 0;
}

static uint32_t fabric_underrun_bump(uint32_t count)
{
	if (count != UINT32_MAX)
		count++;
	return count;
}

/* Drop a slot's registration; the epoch survives so generations stay
 * monotonic across attach cycles. */
static void fabric_slot_drop(struct audio_fabric_slot *s)
{
	uint32_t epoch = s->epoch;

	memset(s, 0, sizeof(*s));
	s->gain = AUDIO_FABRIC_GAIN_UNITY;
	s->epoch = epoch;
}

#ifdef AUDIO_FABRIC_BENCH
/*
 * Instrument-build cost accounting (plan U5, docs/audio-fabric.md).
 * The clock is the ARM global timer through the same BSP helper the
 * media profiler uses (XTime_GetTime); COUNTS_PER_SECOND is half the
 * CPU core clock, so 2 ticks = 1 CPU cycle at the card's 666.67 MHz.
 * All values are timer ticks, not cycles.
 *
 * Concurrency: the compositor ISR on core 0 is the single writer and
 * the main-loop report is the only reader, same discipline as the
 * lease cursors -- the report reads each 64-bit total with the same
 * high-low-high retry so an audio IRQ landing mid-read cannot tear
 * it. The calls/peak words are plain aligned 32-bit reads.
 *
 * Each measured region includes its own two timer reads (~tens of
 * ns); sub-microsecond regions are dominated by that overhead, which
 * is why the report distinguishes whole-tick from per-stage numbers.
 */
struct audio_fabric_bench_stage {
	volatile uint64_t ticks;   /* cumulative timer ticks */
	volatile uint32_t calls;   /* passes accumulated */
	uint32_t peak;             /* worst single pass, ticks */
};

static struct {
	/* Whole active compositor tick (frontier through tail tracking). */
	struct audio_fabric_bench_stage tick;
	/* Mix + cache: mix zero/add/commit and the per-period TX flush. */
	struct audio_fabric_bench_stage mix;
	/* Whole per-slot fill (pull, byte-swap, meter, expand, gain). */
	struct audio_fabric_bench_stage fill[AUDIO_FABRIC_SLOT_COUNT];
	/* Rate-conversion pass inside a slot's fill (resample only). */
	struct audio_fabric_bench_stage conv[AUDIO_FABRIC_SLOT_COUNT];
	/* Frontier discriminator: DMA movement observed at ISR entry and
	 * the circular ahead distance that triggered each rebase. */
	uint32_t dma_last;
	uint32_t dma_step_max;
	uint32_t dma_step_gt1;
	/* ISR entry phase: bytes the DMA was into its period, the largest
	 * seen, and a histogram (audio_playback_phase_bucket). */
	uint32_t phase_max;
	uint32_t phase_hist[AUDIO_PLAYBACK_PHASE_BUCKETS];
	uint32_t rebase_count;
	uint32_t rebase_ahead_last;
	uint32_t starve_count[AUDIO_FABRIC_SLOT_COUNT];
	uint32_t starve_available_last[AUDIO_FABRIC_SLOT_COUNT];
	uint32_t zero_periods[AUDIO_FABRIC_SLOT_COUNT];
	uint32_t zero_samples[AUDIO_FABRIC_SLOT_COUNT];
	uint32_t tx_zero_periods;
	uint32_t tx_zero_samples;
	uint8_t dma_armed;
} g_fabric_bench;

static uint64_t fabric_bench_now(void)
{
	XTime now;

	XTime_GetTime(&now);
	return (uint64_t)now;
}

static void fabric_bench_add(struct audio_fabric_bench_stage *stage,
	uint64_t start)
{
	uint64_t delta = fabric_bench_now() - start;

	stage->ticks += delta;
	stage->calls++;
	if ((uint32_t)delta > stage->peak)
		stage->peak = (uint32_t)delta;
}

/* One numbers-only line tail; the caller prints the label so per-slot
 * rows stay a single xil_printf each. Monotonic counters: the avg is
 * approximate to one in-flight pass. */
static void fabric_bench_numbers(const struct audio_fabric_bench_stage *stage)
{
	uint64_t ticks = fabric_lease_read_cursor(&stage->ticks);
	uint32_t calls = stage->calls;
	uint32_t avg = calls != 0U ? (uint32_t)(ticks / calls) : 0U;

	xil_printf("avg=%u peak=%u n=%u\r\n", avg, stage->peak, calls);
}

/*
 * Low-rate aggregate report: call from the main loop every pass; it
 * prints one block per second on the firmware console (the ISR never
 * prints). Integer-only.
 */
void audio_fabric_bench_poll(void)
{
	static int armed;
	static XTime last_report;
	XTime now;
	uint32_t i;

	XTime_GetTime(&now);
	if (!armed) {
		armed = 1;
		last_report = now;
		return;
	}
	if ((uint64_t)(now - last_report) < (uint64_t)COUNTS_PER_SECOND)
		return;
	last_report = now;

	xil_printf("FABRIC-BENCH hz=%u ticks (2 ticks = 1 CPU cycle)\r\n",
		(unsigned int)COUNTS_PER_SECOND);
	xil_printf("FABRIC-BENCH isr ");
	fabric_bench_numbers(&g_fabric_bench.tick);
	xil_printf("FABRIC-BENCH mix ");
	fabric_bench_numbers(&g_fabric_bench.mix);
	xil_printf("FABRIC-BENCH frontier stepmax=%u gt1=%u rebases=%u "
		   "ahead=%u\r\n",
		   (unsigned int)g_fabric_bench.dma_step_max,
		   (unsigned int)g_fabric_bench.dma_step_gt1,
		   (unsigned int)g_fabric_bench.rebase_count,
		   (unsigned int)g_fabric_bench.rebase_ahead_last);
	xil_printf("FABRIC-BENCH phase maxus=%u hist(<0.5,1,2.5,5,10,>=10ms)="
		   "%u/%u/%u/%u/%u/%u\r\n",
		   (unsigned int)((g_fabric_bench.phase_max * 1000U) /
				  (AUDIO_FABRIC_PERIOD_BYTES / 20U)),
		   (unsigned int)g_fabric_bench.phase_hist[0],
		   (unsigned int)g_fabric_bench.phase_hist[1],
		   (unsigned int)g_fabric_bench.phase_hist[2],
		   (unsigned int)g_fabric_bench.phase_hist[3],
		   (unsigned int)g_fabric_bench.phase_hist[4],
		   (unsigned int)g_fabric_bench.phase_hist[5]);
	xil_printf("FABRIC-BENCH txzero periods=%u samples=%u\r\n",
		   (unsigned int)g_fabric_bench.tx_zero_periods,
		   (unsigned int)g_fabric_bench.tx_zero_samples);
	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		xil_printf("FABRIC-BENCH slot%u fill ", (unsigned int)i);
		fabric_bench_numbers(&g_fabric_bench.fill[i]);
		xil_printf("FABRIC-BENCH slot%u conv ", (unsigned int)i);
		fabric_bench_numbers(&g_fabric_bench.conv[i]);
		xil_printf("FABRIC-BENCH slot%u starve n=%u avail=%u\r\n",
			   (unsigned int)i,
			   (unsigned int)g_fabric_bench.starve_count[i],
			   (unsigned int)
			   g_fabric_bench.starve_available_last[i]);
		xil_printf("FABRIC-BENCH slot%u zero periods=%u samples=%u\r\n",
			   (unsigned int)i,
			   (unsigned int)g_fabric_bench.zero_periods[i],
			   (unsigned int)g_fabric_bench.zero_samples[i]);
		if (g_audio_fabric.slot[i].lease.ring != NULL) {
			const struct audio_fabric_lease *l =
				&g_audio_fabric.slot[i].lease;
			uint64_t write =
				fabric_lease_read_cursor(&l->write_cursor);
			uint64_t staged = g_audio_fabric.slot[i]
				.source.staged_bytes;
			uint64_t credited =
				fabric_lease_read_cursor(&l->credited);

			xil_printf("FABRIC-BENCH slot%u ring w=%u s=%u c=%u "
				   "hb=%u\r\n", (unsigned int)i,
				   (unsigned int)write,
				   (unsigned int)staged,
				   (unsigned int)credited,
				   (unsigned int)l->heartbeat_ms);
		}
	}
}
#endif /* AUDIO_FABRIC_BENCH */

/* Lease balance scale (post-fill pass, shared by every fill path). A
 * compressed codec lease period also takes the live stream_gain; the
 * period's own mode decides, not the decoder's current stream, which can
 * already be the next one when a staged tail fills the TX ring. */
static int fabric_staged_compressed(const struct audio_fabric_slot *s,
	uint32_t seq)
{
	return s->lease.codec.enabled &&
		s->preconvert.compressed[seq % AUDIO_FABRIC_LEASE_STAGING_PERIODS];
}

static void fabric_apply_lease_gain(struct audio_fabric_slot *s, int compressed)
{
	uint32_t gain = s->gain;
	uint32_t shift = 7U;

	if (compressed && s->lease.codec.gain < 32767U) {
		gain = gain * s->lease.codec.gain >> 7;
		shift = 15U;
	}
	if (gain != (1U << shift)) {
		int16_t *out = (int16_t *)g_fabric_stereo;
		uint32_t i;

		for (i = 0U; i < AUDIO_FABRIC_PERIOD_BYTES / 2U; i++) {
			int32_t v = ((int32_t)out[i] * (int32_t)gain) >> shift;

			if (v > 32767)
				v = 32767;
			else if (v < -32768)
				v = -32768;
			out[i] = (int16_t)v;
		}
	}
}


/* Clear the per-TX-period staging replay tags to their sentinel; the
 * paired period_staged tags are zeroed separately by the callers. */
static void fabric_slot_clear_staged_seq(struct audio_fabric_slot *s)
{
	uint32_t i;

	for (i = 0U; i < AUDIO_NUM_PERIODS; i++)
		s->staged_seq[i] = FABRIC_LEASE_STAGING_NONE;
}
/* Converting-lease fill: copy one staged 48-kHz period and charge the
 * whole-period source cost through the same stage op the direct path
 * uses, so tags, credits and the producer-line cursors stay
 * source-denominated. The FIR itself ran on the main loop. */
static uint32_t fabric_slot_fill_lease_preconvert(
	struct audio_fabric_slot *s, uint32_t index)
{
	struct fabric_lease_preconvert *p = &s->preconvert;
	uint8_t *ring = fabric_lease_staging_ring(
		(uint32_t)(s - g_audio_fabric.slot));
	uint32_t staged;
	uint32_t seq;
	uint32_t cost;
	uint32_t offset;

	s->staged_seq[index] = FABRIC_LEASE_STAGING_NONE;
	if (s->source.faulted || ring == NULL)
		return 0U;
	staged = p->staged;
	/* Wrap-safe outstanding depth: the poll's boundary rebase keeps
	 * both cursors below 2^32, so the u32 difference is exact. */
	if (staged - p->consumed < AUDIO_FABRIC_PERIOD_BYTES)
		return 0U;
	seq = p->consumed / AUDIO_FABRIC_PERIOD_BYTES;
	offset = (seq % AUDIO_FABRIC_LEASE_STAGING_PERIODS) *
		AUDIO_FABRIC_PERIOD_BYTES;
	memcpy(g_fabric_stereo, ring + offset, AUDIO_FABRIC_PERIOD_BYTES);
	cost = s->lease.codec.enabled ? AUDIO_FABRIC_PERIOD_BYTES :
		p->cost[seq % AUDIO_FABRIC_LEASE_STAGING_PERIODS];
	if (!s->ops->stage(cost)) {
		/* Tearing raced in: consumed stays, so the same staged
		 * period is re-offered next pass. */
		return 0U;
	}
	p->consumed += AUDIO_FABRIC_PERIOD_BYTES;
	s->staged_seq[index] = seq;
	fabric_apply_lease_gain(s, fabric_staged_compressed(s, seq));
	return cost;
}

/*
 * Make the PCM at [ptr, ptr + bytes) of a producer ring readable by the
 * copy that follows, under the cache ownership the snapshot declared
 * (struct audio_fabric_source). The call runs after the snapshot read the
 * producer's published index and before the ring is read.
 *
 * A coherent producer's lines are the authoritative copy wherever they sit
 * (its L1, L2): ordinary loads on this core see them through the SCU, and an
 * invalidate would throw away PCM that is not in DDR yet. Only the barrier
 * is needed, so these loads cannot pass the index read.
 *
 * Any other producer wrote through DMA or the aperture, or cleaned its
 * lines before publishing: the cached copy here may be stale, so drop it.
 */
static void fabric_source_acquire(const struct audio_fabric_source *source,
	const uint8_t *ptr, uint32_t bytes)
{
	if (source->coherent) {
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		return;
	}
	Xil_DCacheInvalidateRange((INTPTR)ptr, bytes);
}

/*
 * Per-slot fill: the pre-fabric pump's audio_pump_fill_period, ported
 * verbatim. Writes one period of S16 stereo into the shared stereo
 * scratch and returns the number of source PCM bytes staged (zero when
 * the slot contributes silence: temporary shortage, fault, unusable
 * geometry, or a drained end-of-stream). The caller owns the mix.
 */
static uint32_t fabric_slot_fill(struct audio_fabric_slot *s,
	uint32_t index)
{
	const struct audio_fabric_source *source = &s->source;

	if (s->preconvert.active && s->lease.ring != NULL)
		return fabric_slot_fill_lease_preconvert(s, index);
	uint8_t *slot = (uint8_t *)g_fabric_stereo;
	uint32_t rate;
	uint32_t channels;
	uint32_t src_frames;
	uint32_t src_bytes;
	uint32_t pull;
	uint32_t offset;
	uint32_t first;
	uint64_t available;
	uint8_t *ring;
	int16_t *pcm;
	uint32_t i;

	if (source->faulted || !source->ring || source->capacity == 0U ||
	    source->produced_bytes < source->staged_bytes)
		goto silence;
	rate = source->sample_rate;
	channels = source->channels;
	if (rate == 0U || channels == 0U || channels > 2U)
		goto silence;
	if (source->sample_format != SDK_AUDIO_SAMPLE_FORMAT_S16LE &&
	    source->sample_format != SDK_AUDIO_SAMPLE_FORMAT_S16BE)
		goto silence;
	src_frames = rate / 50U;
	if (src_frames == 0U || src_frames > (AUDIO_FABRIC_PERIOD_BYTES / 4U))
		goto silence;
	src_bytes = src_frames * channels * 2U;
	available = source->produced_bytes - source->staged_bytes;
	if (available >= src_bytes) {
		pull = src_bytes;
	} else if (!source->done || available == 0U) {
		goto silence;
	} else {
		pull = (uint32_t)available;
	}
	/* else: true end of stream with a final PCM tail shorter than one
	 * 20 ms period. Drain it zero-padded; refusing partial pulls would
	 * pin used above zero and the stream could never report DONE. */

	/* Pull the source from the PCM ring (fabric_source_acquire). */
	ring = source->ring;
	offset = audio_playback_source_offset(
		source->staged_bytes, source->capacity);
	first = source->capacity - offset;
	if (first > pull)
		first = pull;
	fabric_source_acquire(source, ring + offset, first);
	memcpy(g_fabric_src, ring + offset, first);
	if (pull > first) {
		fabric_source_acquire(source, ring, pull - first);
		memcpy((uint8_t *)g_fabric_src + first, ring, pull - first);
	}
	if (pull < src_bytes)
		memset((uint8_t *)g_fabric_src + pull, 0, src_bytes - pull);
#ifdef AUDIO_FABRIC_BENCH
	if (s->lease.ring != NULL) {
		uint32_t zeroes = 0U;
		uint32_t sample;

		for (sample = 0U; sample < pull / 2U; sample++) {
			if (g_fabric_src[sample] == 0)
				zeroes++;
		}
		if (zeroes != 0U) {
			uint32_t bench_slot =
				(uint32_t)(s - g_audio_fabric.slot);

			g_fabric_bench.zero_periods[bench_slot]++;
			g_fabric_bench.zero_samples[bench_slot] += zeroes;
		}
	}
#endif
	if (!s->ops->stage(pull))
		goto silence;

	if (source->sample_format == SDK_AUDIO_SAMPLE_FORMAT_S16BE) {
		uint8_t *bytes = (uint8_t *)g_fabric_src;

		for (i = 0U; i < src_bytes; i += 2U) {
			uint8_t high = bytes[i];

			bytes[i] = bytes[i + 1U];
			bytes[i + 1U] = high;
		}
	}

	if (s->lease.ring != NULL)
		fabric_lease_meter(s, (const int16_t *)g_fabric_src, pull);

	pcm = g_fabric_src;
	if (channels == 1U) {
		for (i = 0; i < src_frames; i++) {
			g_fabric_mono[2U * i] = g_fabric_src[i];
			g_fabric_mono[2U * i + 1U] = g_fabric_src[i];
		}
		pcm = g_fabric_mono;
	}
	if (rate == 48000U) {
		memcpy(slot, pcm, AUDIO_FABRIC_PERIOD_BYTES);
	} else {
#ifdef AUDIO_FABRIC_BENCH
		uint64_t bench_conv = fabric_bench_now();
		uint32_t bench_slot = (uint32_t)(s - g_audio_fabric.slot);
#endif
		/* Per-slot converter instance (the pump's pump_convert):
		 * re-arm on rate change; an off-table rate is an unusable
		 * geometry -- a committed but silent period, the staging
		 * cursor still advances. */
		if (rate != s->convert_rate) {
			s->convert_rate = rate;
			zz_audio_convert_init(&s->convert, rate, 48000U);
		}
		if (s->convert.ratio == NULL) {
			memset(slot, 0, AUDIO_FABRIC_PERIOD_BYTES);
			return pull;
		}
		zz_audio_convert_stream(&s->convert, pcm, (int16_t *)slot,
		                        (uint16_t)src_frames,
		                        AUDIO_FABRIC_PERIOD_BYTES / 4);
#ifdef AUDIO_FABRIC_HOST_TEST
		g_fabric_host_isr_conversions++;
#endif
#ifdef AUDIO_FABRIC_BENCH
		fabric_bench_add(&g_fabric_bench.conv[bench_slot], bench_conv);
#endif
	}

	/* Lease gain (0..255 mixer scale; unity skips the pass so the
	 * pump's bit-identical parity is untouched): one saturating
	 * clamp per frame, then the shared mix clamps again. */
	fabric_apply_lease_gain(s, 0);
	return pull;
silence:
	/* The caller commits either the mix (this slot adds nothing) or a
	 * zeroed period, matching the pump's memset-and-return-zero. */
	return 0;
}

static void fabric_mix_zero(void)
{
	memset(g_fabric_mix, 0, sizeof(g_fabric_mix));
}

static void fabric_mix_add(const int16_t *pcm)
{
	uint32_t i;

	for (i = 0U; i < AUDIO_FABRIC_PERIOD_BYTES / 2U; i++)
		g_fabric_mix[i] += pcm[i];
}

/* One saturating clamp per frame after the full int32 sum (KTD4). */
static void fabric_mix_commit(uint8_t *dst)
{
	int16_t *out = (int16_t *)dst;
	uint32_t i;

	for (i = 0U; i < AUDIO_FABRIC_PERIOD_BYTES / 2U; i++) {
		int32_t v = g_fabric_mix[i];

		if (v > 32767)
			v = 32767;
		else if (v < -32768)
			v = -32768;
		out[i] = (int16_t)v;
	}
}

/*
 * Queued-contribution rebuild (plan U3): a direct-ring lease that
 * detached (release or revocation) may still have contributions
 * sitting in TX periods the DMA has not reached -- up to the fill
 * target ahead. The per-slot period_staged tags are the retained
 * queued-contribution accounting: the rebuild replays every period
 * strictly ahead of the DMA position from the remaining LIVE slots,
 * re-reading each peer's own bytes between its credited and staged
 * cursors (staged-but-uncredited bytes are contractually intact:
 * direct-ring leases credit only on DMA retirement, media sessions
 * release ring space only on retirement, and the stream pump keeps
 * the replay reserve below its staged cursor --
 * audio_pump_preconvert.c). The detached slot is no longer live, so
 * its contribution simply drops out; only the period the DMA is
 * inside may still carry it.
 *
 * Fidelity: 48-kHz producers (both lease slots, preconverted pump
 * streams) replay byte-identically through the memcpy path. A
 * rate-converted producer replays from a re-armed converter, so its
 * rebuilt window carries a one-shot filter transient -- bounded to
 * the rebuilt periods and to lease detaches. Tags, staging cursors
 * and underrun counters are untouched: only TX bytes change.
 */
static uint32_t fabric_rebuild_pull(struct audio_fabric_slot *s,
	uint64_t *cursor, uint32_t want, uint32_t index)
{
	const struct audio_fabric_source *source = &s->source;
	uint8_t *slot = (uint8_t *)g_fabric_stereo;
	uint32_t rate = source->sample_rate;
	uint32_t channels = source->channels;
	uint32_t src_frames;
	uint32_t src_bytes;
	uint32_t offset;
	uint32_t first;
	uint8_t *ring;
	int16_t *pcm;
	uint32_t i;

	if (want == 0U || !source->ring || source->capacity == 0U)
		return 0U;
	if (s->preconvert.active) {
		/* Replay the exact converted period from the staging ring:
		 * byte-identical to the first staging (no converter
		 * transient). The tag carries its whole-period source
		 * cost; staging slots behind the ISR consumed cursor stay
		 * intact for exactly this window. */
		uint32_t seq = s->staged_seq[index];
		uint8_t *staging = fabric_lease_staging_ring(
			(uint32_t)(s - g_audio_fabric.slot));

		if (seq == FABRIC_LEASE_STAGING_NONE || staging == NULL)
			return 0U;
		offset = (seq % AUDIO_FABRIC_LEASE_STAGING_PERIODS) *
			AUDIO_FABRIC_PERIOD_BYTES;
		memcpy(slot, staging + offset, AUDIO_FABRIC_PERIOD_BYTES);
		fabric_apply_lease_gain(s, fabric_staged_compressed(s, seq));
		return want;
	}
	src_frames = rate / 50U;
	if (src_frames == 0U ||
	    src_frames > (AUDIO_FABRIC_PERIOD_BYTES / 4U))
		return 0U;
	src_bytes = src_frames * channels * 2U;
	if (want > src_bytes)
		return 0U;

	/* Pull the replayed bytes from the producer's ring, exactly as
	 * the fill loop pulled them the first time (fabric_source_acquire),
	 * wrap-safe copy, zero-pad a drain-tail period. */
	ring = source->ring;
	offset = audio_playback_source_offset(*cursor, source->capacity);
	first = source->capacity - offset;
	if (first > want)
		first = want;
	fabric_source_acquire(source, ring + offset, first);
	memcpy(g_fabric_src, ring + offset, first);
	if (want > first) {
		fabric_source_acquire(source, ring, want - first);
		memcpy((uint8_t *)g_fabric_src + first, ring, want - first);
	}
	if (want < src_bytes)
		memset((uint8_t *)g_fabric_src + want, 0, src_bytes - want);
	*cursor += want;

	if (source->sample_format == SDK_AUDIO_SAMPLE_FORMAT_S16BE) {
		uint8_t *bytes = (uint8_t *)g_fabric_src;

		for (i = 0U; i < src_bytes; i += 2U) {
			uint8_t high = bytes[i];

			bytes[i] = bytes[i + 1U];
			bytes[i + 1U] = high;
		}
	}

	pcm = g_fabric_src;
	if (channels == 1U) {
		/* Expand into the dedicated mono scratch, not g_fabric_stereo:
		 * slot IS g_fabric_stereo and the resampler cannot run in
		 * place (PR #88 review -- same aliasing the fill path
		 * fixed). */
		for (i = 0U; i < src_frames; i++) {
			g_fabric_mono[2U * i] = g_fabric_src[i];
			g_fabric_mono[2U * i + 1U] = g_fabric_src[i];
		}
		pcm = g_fabric_mono;
	}
	if (rate == 48000U) {
		memcpy(slot, pcm, AUDIO_FABRIC_PERIOD_BYTES);
	} else {
		/* fabric_rebuild_queued initializes this converter once at
		 * the start of the replay window and carries history across
		 * every rebuilt period. */
		if (s->convert_rate != rate)
			return 0U;
		if (s->convert.ratio == NULL) {
			memset(slot, 0, AUDIO_FABRIC_PERIOD_BYTES);
			return want;
		}
		zz_audio_convert_stream(&s->convert, pcm, (int16_t *)slot,
		                        (uint16_t)src_frames,
		                        AUDIO_FABRIC_PERIOD_BYTES / 4);
#ifdef AUDIO_FABRIC_HOST_TEST
		g_fabric_host_isr_conversions++;
#endif
	}
	fabric_apply_lease_gain(s, 0);
	return want;
}

static void fabric_rebuild_queued(uint32_t pos_period)
{
	uint64_t cursor[AUDIO_FABRIC_SLOT_COUNT];
	uint32_t walk;
	uint32_t window = 0U;
	uint32_t i;
	uint8_t *tx = g_fabric_tx;

	walk = (pos_period + AUDIO_FABRIC_PERIOD_BYTES) %
		AUDIO_FABRIC_RING_BYTES;
	if (walk == g_audio_fabric.fill_offset)
		return;   /* nothing queued ahead of the DMA position */

	/* Re-arm the replay cursors: each live slot replays exactly the
	 * bytes its tags credit to the rebuilt window, ending at its
	 * staged cursor. (The period at fill_offset is unfilled; its
	 * tag is zero by frontier construction.) */
	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		struct audio_fabric_slot *s = &g_audio_fabric.slot[i];
		uint64_t staged;
		uint32_t sum = 0U;
		uint32_t p = walk;

		cursor[i] = 0U;
		if (!s->live || s->lease.tearing)
			continue;
		if (!s->preconvert.active &&
		    s->source.sample_rate != 48000U) {
			s->convert_rate = s->source.sample_rate;
			zz_audio_convert_init(&s->convert,
				s->source.sample_rate, 48000U);
		}
		while (p != g_audio_fabric.fill_offset) {
			sum += s->period_staged[
				p / AUDIO_FABRIC_PERIOD_BYTES];
			p = (p + AUDIO_FABRIC_PERIOD_BYTES) %
				AUDIO_FABRIC_RING_BYTES;
		}
		staged = s->source.staged_bytes;
		if (staged < (uint64_t)sum)
			continue;   /* defensive: replay window unbacked */
		cursor[i] = staged - sum;
	}

	while (walk != g_audio_fabric.fill_offset &&
	       window < AUDIO_FABRIC_RING_PERIODS) {
		uint32_t index = walk / AUDIO_FABRIC_PERIOD_BYTES;
		uint32_t committed = 0U;

		for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
			struct audio_fabric_slot *s =
				&g_audio_fabric.slot[i];
			uint32_t got;

			if (!s->live || s->lease.tearing ||
			    s->period_staged[index] == 0U)
				continue;
			got = fabric_rebuild_pull(s, &cursor[i],
				s->period_staged[index], index);
			if (got == 0U)
				continue;   /* defensive: absent peer */
			if (committed == 0U)
				fabric_mix_zero();
			fabric_mix_add(g_fabric_stereo);
			committed++;
		}
		if (committed == 1U) {
			memcpy(tx + walk, g_fabric_stereo,
			       AUDIO_FABRIC_PERIOD_BYTES);
		} else if (committed != 0U) {
			fabric_mix_commit(tx + walk);
		} else {
			memset(tx + walk, 0, AUDIO_FABRIC_PERIOD_BYTES);
		}
		Xil_DCacheFlushRange((INTPTR)(tx + walk),
			AUDIO_FABRIC_PERIOD_BYTES);
		walk = (walk + AUDIO_FABRIC_PERIOD_BYTES) %
			AUDIO_FABRIC_RING_BYTES;
		window++;
	}
}

void audio_fabric_request_rebuild(uint32_t slot)
{
	struct audio_fabric_slot *s = fabric_slot(slot);
	uint32_t pos;
	uint32_t walk;

	if (s == NULL || !s->attached)
		return;
	/* Arm only when this slot actually has queued future
	 * contributions: the rebuild re-mixes the peers' window too, and
	 * a rate-converted peer pays a one-shot converter transient --
	 * not worth it for a lease that never staged anything. Tearing
	 * is already set, so no new tags can appear for this slot (the
	 * fill loop's stage op refuses a tearing lease); a tag landing
	 * inside the sub-microsecond stage/tag window at worst leaves
	 * one residual period. Plain store; the ISR consumes it. */
	pos = audio_get_dma_transfer_count() % AUDIO_FABRIC_RING_BYTES;
	pos -= pos % AUDIO_FABRIC_PERIOD_BYTES;
	walk = (pos + AUDIO_FABRIC_PERIOD_BYTES) %
		AUDIO_FABRIC_RING_BYTES;
	while (walk != g_audio_fabric.fill_offset) {
		if (s->period_staged[walk / AUDIO_FABRIC_PERIOD_BYTES] !=
		    0U) {
			g_audio_fabric.rebuild_pending = 1U;
			return;
		}
		walk = (walk + AUDIO_FABRIC_PERIOD_BYTES) %
			AUDIO_FABRIC_RING_BYTES;
	}
}

/* Effective fill-ahead in periods; the zeroed state is the default. */
static uint32_t fabric_fill_ahead_periods(void)
{
	return g_audio_fabric.fill_ahead_effective != 0U
		? g_audio_fabric.fill_ahead_effective
		: AUDIO_FABRIC_FILL_AHEAD_DEFAULT_PERIODS;
}

static uint32_t fabric_fill_ahead_bytes(void)
{
	return fabric_fill_ahead_periods() * AUDIO_FABRIC_PERIOD_BYTES;
}

/* Once per formatter period: lower at once, raise one period. */
static void fabric_fill_ahead_step(void)
{
	uint32_t request = g_audio_fabric.fill_ahead_request != 0U
		? g_audio_fabric.fill_ahead_request
		: AUDIO_FABRIC_FILL_AHEAD_DEFAULT_PERIODS;
	uint32_t effective = fabric_fill_ahead_periods();

	if (effective > request)
		effective = request;
	else if (effective < request)
		effective++;
	g_audio_fabric.fill_ahead_effective = (uint8_t)effective;
}

/* Fill/retire work shared by the formatter ISR and isolated startup priming.
 * The latter must not execute the once-per-period lease lifecycle tick. */
static void audio_fabric_compositor_fill(void)
{
	uint8_t *tx = g_fabric_tx;
	uint32_t pos_period;
	uint32_t ahead;
	uint32_t guard;
	uint32_t target_ahead;
	uint32_t i;
#ifdef AUDIO_FABRIC_BENCH
	uint64_t bench_isr;
	uint64_t bench_fill;
	uint64_t bench_mix;
#endif

	if (g_audio_fabric.ownership != AUDIO_FABRIC_ACTIVE)
		return;
#ifdef AUDIO_FABRIC_BENCH
	/* Catch-up may run two FIRs. Start the isr sample before it so
	 * the bench does not report a quiet interrupt when the fallback
	 * is the expensive part. */
	bench_isr = fabric_bench_now();
#endif
#ifdef AUDIO_FABRIC_STATIC_TX_DIAG
	/* Armed diagnostic: the cloned period must stay untouched.
	 * Catch-up and fill both write the TX ring. */
	if (g_fabric_static_tx_armed)
		return;
#endif
	/* A converting lease's FIR normally runs on the main loop. If that
	 * loop missed the period, stage every period this fill can consume
	 * so a multi-period DMA jump does not play silence over published PCM. */
	pos_period =
		audio_get_dma_transfer_count() % AUDIO_FABRIC_RING_BYTES;
#ifdef AUDIO_FABRIC_BENCH
	{
		uint32_t phase = audio_get_dma_transfer_count() %
			AUDIO_FABRIC_PERIOD_BYTES;

		if (phase > g_fabric_bench.phase_max)
			g_fabric_bench.phase_max = phase;
		g_fabric_bench.phase_hist[audio_playback_phase_bucket(
			phase, AUDIO_FABRIC_PERIOD_BYTES)]++;
	}
#endif
	pos_period -= pos_period % AUDIO_FABRIC_PERIOD_BYTES;
	/* Count transmitter frames the DMA has reached while someone is
	 * actually playing. The fill frontier runs ahead of this; that
	 * lead is not part of the retired count. Pause clears live, so
	 * the next resume re-arms and does not bill the hold. */
	if (fabric_any_live()) {
		if (!g_audio_fabric.output_clock_armed) {
			g_audio_fabric.output_clock_last = pos_period;
			g_audio_fabric.output_clock_armed = 1U;
		} else {
			uint32_t step = audio_playback_ring_distance(
				pos_period, g_audio_fabric.output_clock_last,
				AUDIO_FABRIC_RING_BYTES) /
				AUDIO_FABRIC_PERIOD_BYTES;

			g_audio_fabric.output_frames_retired +=
				(uint64_t)step *
				(AUDIO_FABRIC_PERIOD_BYTES / 4U);
			g_audio_fabric.output_clock_last = pos_period;
		}
	} else {
		g_audio_fabric.output_clock_armed = 0U;
	}
	ahead = audio_playback_ring_distance(
		g_audio_fabric.fill_offset, pos_period,
		AUDIO_FABRIC_RING_BYTES);
	if (audio_playback_frontier_needs_rebase(
		    g_audio_fabric.fill_offset, pos_period,
		    AUDIO_FABRIC_TARGET_AHEAD, AUDIO_FABRIC_RING_BYTES))
		ahead = AUDIO_FABRIC_PERIOD_BYTES;
	/* The fill target is the effective fill-ahead, 6 periods unless a
	 * session asked for fewer. The rebase tests above keep the fixed
	 * ring bound. */
	target_ahead = fabric_fill_ahead_bytes();
	{
		uint32_t deficit = 0U;
		uint32_t cap;

		/* Do not snapshot here. The mid-loop failure path counts
		 * snapshot calls, and the previous ISR's source view can
		 * be empty after a delayed interrupt. */
		cap = fabric_catchup_ready_count() > 1U
			? AUDIO_FABRIC_MULTISLOT_MAX_FILLS
			: AUDIO_FABRIC_RING_PERIODS;

		if (ahead < target_ahead)
			deficit = (target_ahead - ahead) /
				AUDIO_FABRIC_PERIOD_BYTES;
		if (deficit > cap)
			deficit = cap;
		fabric_lease_catchup(deficit);
	}
	if (g_audio_fabric.ownership != AUDIO_FABRIC_ACTIVE)
		return;
#ifdef AUDIO_FABRIC_BENCH
	if (!g_fabric_bench.dma_armed) {
		g_fabric_bench.dma_armed = 1U;
		g_fabric_bench.dma_last = pos_period;
	} else {
		uint32_t step = audio_playback_ring_distance(
			pos_period, g_fabric_bench.dma_last,
			AUDIO_FABRIC_RING_BYTES) / AUDIO_FABRIC_PERIOD_BYTES;

		if (step > g_fabric_bench.dma_step_max)
			g_fabric_bench.dma_step_max = step;
		if (step > 1U)
			g_fabric_bench.dma_step_gt1++;
		g_fabric_bench.dma_last = pos_period;
	}
#endif

	/* Retire every period the DMA advanced through since the
	 * preceding IRQ, per slot: each slot's tags record exactly how
	 * many of ITS source bytes were staged into each period; silence
	 * contributes zero. This is the playback clock -- not the decoder
	 * acknowledgement or the TX-fill frontier. Frozen slots (media
	 * pause) neither retire nor fill: the pause rewound their staging
	 * to retirement, and the resume re-arms from the current DMA
	 * position. */
	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		struct audio_fabric_slot *s = &g_audio_fabric.slot[i];
		uint32_t retired;

		if (!s->live)
			continue;
		retired = audio_playback_retire_to(
			&s->last_dma_offset, pos_period,
			AUDIO_FABRIC_PERIOD_BYTES, AUDIO_FABRIC_RING_BYTES,
			s->period_staged, AUDIO_NUM_PERIODS);
		if (retired != 0U && s->ops->retire)
			s->ops->retire(retired);
	}

	/* Queued-contribution rebuild (plan U3): when a direct-ring
	 * lease detached since the last pass, rebuild every queued
	 * future period from the remaining live producers so only the
	 * current 20-ms period may still carry its audio. Runs after
	 * retirement (the rebuilt window starts strictly ahead of the
	 * DMA position) and before the snapshot refresh and fill loop
	 * (the DMA has not reached the first rebuilt period yet).
	 * Unmeasured by the bench accumulator, like the retire pass. */
	if (g_audio_fabric.rebuild_pending) {
		g_audio_fabric.rebuild_pending = 0U;
		fabric_rebuild_queued(pos_period);
	}

	/* Refresh every live slot's source snapshot. A vanished producer
	 * drops its slot here (the pump's abrupt ISR unbind); when that
	 * was the last producer the compositor goes idle without touching
	 * the ring, exactly like the pump did. */
	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		struct audio_fabric_slot *s = &g_audio_fabric.slot[i];
		const struct audio_fabric_producer_ops *ops;

		if (!s->live)
			continue;
		if (s->ops->snapshot(&s->source))
			continue;
		ops = s->ops;
		fabric_slot_drop(s);
		if (ops->gone)
			ops->gone();
	}
	/* A vanished last producer returns the fabric to IDLE here too
	 * (the pump's abrupt ISR unbind: state clear, no ring silence). */
	if (!fabric_any_attached()) {
		g_audio_fabric.ownership = (uint8_t)AUDIO_FABRIC_IDLE;
		/* An idle fabric restarts at the default fill-ahead. */
		g_audio_fabric.fill_ahead_effective = 0U;
	}
	if (!fabric_any_live())
		return;

#ifdef AUDIO_FABRIC_BENCH
	/* bench_isr already includes catch-up. Idle early-outs above
	 * return before the accumulator add, so they stay uncounted. */
#endif


	/* If the DMA caught up with (or passed) the fill frontier, it has
	 * actually reached an unfilled silence slot. Count that played
	 * underrun per owing slot (not speculative attempts to fill
	 * future periods), then restart one period ahead. Circular
	 * distance: bias by the ring size BEFORE the modulo -- a plain
	 * u32 (fill - pos) % RING is wrong on wrap because 2^32 is not a
	 * multiple of the 30720-byte ring. */
	ahead = audio_playback_ring_distance(
		g_audio_fabric.fill_offset, pos_period,
		AUDIO_FABRIC_RING_BYTES);
	if (audio_playback_frontier_needs_rebase(
		    g_audio_fabric.fill_offset, pos_period,
		    AUDIO_FABRIC_TARGET_AHEAD, AUDIO_FABRIC_RING_BYTES)) {
#ifdef AUDIO_FABRIC_BENCH
		g_fabric_bench.rebase_count++;
		g_fabric_bench.rebase_ahead_last = ahead;
#endif
		for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
			struct audio_fabric_slot *s =
				&g_audio_fabric.slot[i];

			if (!s->live)
				continue;
			if (!s->priming && !s->source.done && !s->source.faulted) {
				s->underruns =
					fabric_underrun_bump(s->underruns);
				if (s->ops->underrun)
					s->ops->underrun();
			}
		}
		g_audio_fabric.fill_offset =
			(pos_period + AUDIO_FABRIC_PERIOD_BYTES) %
			AUDIO_FABRIC_RING_BYTES;
	}

	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++)
		g_audio_fabric.slot[i].staged_real = 0U;

	/* One ready producer preserves the captured pre-fabric burst behavior.
	 * With multiple ready sources, rebuilding the full reserve in one
	 * interrupt multiplies fill/meter/mix work and can miss the next 20-ms
	 * deadline, forcing every slot into a symmetric rebase loop. Empty or
	 * faulted slots are cheap and do not lower the recovery bound. */
	guard = fabric_ready_source_count() > 1U
		? AUDIO_FABRIC_MULTISLOT_MAX_FILLS
		: AUDIO_FABRIC_RING_PERIODS;
	while (guard--) {
		uint32_t index;
		uint32_t committed = 0U;   /* slots that staged this period */
		uint32_t starved = 0U;     /* owing slots silent in it */
		uint32_t next_fill;

		ahead = audio_playback_ring_distance(
			g_audio_fabric.fill_offset, pos_period,
			AUDIO_FABRIC_RING_BYTES);
		/* Stop AT the target, never past it: the frontier must stay
		 * inside [PERIOD, target] so the caught-up reset above
		 * only fires on a genuine DMA overrun. */
		if (ahead >= target_ahead)
			break;   /* frontier far enough ahead */
		index = g_audio_fabric.fill_offset / AUDIO_FABRIC_PERIOD_BYTES;
		for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
			struct audio_fabric_slot *s =
				&g_audio_fabric.slot[i];
			uint32_t staged;

			if (!s->live)
				continue;
#ifdef AUDIO_FABRIC_BENCH
			bench_fill = fabric_bench_now();
#endif
			staged = fabric_slot_fill(s, index);
#ifdef AUDIO_FABRIC_BENCH
			fabric_bench_add(&g_fabric_bench.fill[i], bench_fill);
#endif
			s->period_staged[index] = staged;
			if (staged != 0U) {
#ifdef AUDIO_FABRIC_BENCH
				bench_mix = fabric_bench_now();
#endif
				/* Deferred mix zero: the first committed
				 * slot pays it. */
				if (committed == 0U)
					fabric_mix_zero();
				fabric_mix_add(g_fabric_stereo);
#ifdef AUDIO_FABRIC_BENCH
				fabric_bench_add(&g_fabric_bench.mix, bench_mix);
#endif
				committed++;
				s->staged_real = 1U;
			} else if (!s->source.done && !s->source.faulted) {
				/* Owed but silent: this slot's underrun
				 * alone moves; the other slots and the
				 * frontier are unaffected (R8). */
#ifdef AUDIO_FABRIC_BENCH
				uint64_t available =
					s->source.produced_bytes >=
						s->source.staged_bytes
					? s->source.produced_bytes -
						s->source.staged_bytes
					: 0U;

				g_fabric_bench.starve_count[i]++;
				g_fabric_bench.starve_available_last[i] =
					available > UINT32_MAX
					? UINT32_MAX : (uint32_t)available;
#endif
				if (!s->priming) {
					s->underruns =
						fabric_underrun_bump(s->underruns);
					starved |= 1U << i;
				}
#if ZZAPP_PERF_COUNTERS
				audio_fabric_starvation_event(i);
#endif
			}
		}
		/* Another slot committed this period, so the frontier moves
		 * past it and it plays with each starved slot silent: a
		 * played underrun for that slot. With nothing committed the
		 * frontier stays, and the DMA reaching it is the rebase's
		 * underrun above. */
		if (committed != 0U) {
			for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
				const struct audio_fabric_slot *s =
					&g_audio_fabric.slot[i];

				if ((starved & (1U << i)) != 0U &&
				    s->ops->underrun)
					s->ops->underrun();
			}
		}
#ifdef AUDIO_FABRIC_BENCH
		bench_mix = fabric_bench_now();
#endif
		if (committed == 1U) {
			/* Single producer: the staged period is already
			 * the final mix -- copy it straight, skipping the
			 * int32 zero/add/clamp pass (byte-identical to a
			 * commit of one added source). */
			memcpy(tx + g_audio_fabric.fill_offset,
			       g_fabric_stereo, AUDIO_FABRIC_PERIOD_BYTES);
		} else if (committed != 0U) {
			fabric_mix_commit(tx + g_audio_fabric.fill_offset);
		} else {
			memset(tx + g_audio_fabric.fill_offset, 0,
			       AUDIO_FABRIC_PERIOD_BYTES);
		}
		/* The TX ring is plain cacheable DDR (no TLB override) and
		 * the audio formatter DMA does not snoop: push the period
		 * to DRAM before the frontier advances over it. ~120
		 * lines, microseconds, once per 20 ms. */
		Xil_DCacheFlushRange(
			(INTPTR)(tx + g_audio_fabric.fill_offset),
			AUDIO_FABRIC_PERIOD_BYTES);
#ifdef AUDIO_FABRIC_BENCH
		fabric_bench_add(&g_fabric_bench.mix, bench_mix);
#endif
		next_fill = audio_playback_frontier_after_fill(
			g_audio_fabric.fill_offset, committed,
			AUDIO_FABRIC_PERIOD_BYTES, AUDIO_FABRIC_RING_BYTES);
		if (next_fill == g_audio_fabric.fill_offset)
			break;
		g_audio_fabric.fill_offset = next_fill;
		/* Refresh the published source cursors before filling
		 * another period in this same IRQ. A snapshot failing here
		 * only silences that slot's contribution (the pump's
		 * mid-loop behavior); the next ISR's snapshot decides
		 * whether the source is really gone. */
		for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
			struct audio_fabric_slot *s =
				&g_audio_fabric.slot[i];

			if (!s->live)
				continue;
			if (!s->ops->snapshot(&s->source))
				memset(&s->source, 0, sizeof(s->source));
		}
	}
#ifdef AUDIO_FABRIC_STATIC_TX_DIAG
	/*
	 * Hardware-boundary diagnostic: the proof tone repeats exactly every
	 * 20-ms period. After the compositor builds its initial reserve, clone
	 * one valid mixed period across the complete formatter ring, flush it
	 * once, then stop touching TX memory. Audible gaps after arming are
	 * necessarily formatter/I2S/codec-side; clean playback isolates the
	 * fault to concurrent TX-ring updates.
	 */
	{
		uint32_t source =
			(pos_period + AUDIO_FABRIC_PERIOD_BYTES) %
			AUDIO_FABRIC_RING_BYTES;
		uint32_t period;

		for (period = 0U; period < AUDIO_FABRIC_RING_PERIODS; period++) {
			uint32_t offset = period * AUDIO_FABRIC_PERIOD_BYTES;

			if (offset != source)
				memcpy(tx + offset, tx + source,
				       AUDIO_FABRIC_PERIOD_BYTES);
		}
		Xil_DCacheFlushRange((INTPTR)tx, AUDIO_FABRIC_RING_BYTES);
		g_fabric_static_tx_armed = 1U;
		xil_printf("FABRIC-BENCH static TX ring armed\r\n");
	}
#endif

	/* Play-out tail tracking per slot: this ISR fires once per
	 * formatter period, so each call is one DMA period elapsed. While
	 * real PCM is flowing the tail stays armed; once the slot is
	 * exhausted its periods commit silence, and after a whole ring of
	 * them the DMA has played the last real audio out of the TX
	 * ring. Only then may end-of-stream drop (see the stream result
	 * flags). Media producers leave the tail callbacks unset. */
	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++) {
		struct audio_fabric_slot *s = &g_audio_fabric.slot[i];

		if (!s->live)
			continue;
		if (s->staged_real) {
			s->silence_run = 0U;
			s->tail_pending = 1U;
			if (s->ops->tail_real)
				s->ops->tail_real();
		} else if (s->tail_pending) {
			if (s->silence_run < AUDIO_FABRIC_RING_PERIODS)
				s->silence_run++;
			if (s->silence_run >= AUDIO_FABRIC_RING_PERIODS) {
				s->tail_pending = 0U;
				if (s->ops->tail_drained)
					s->ops->tail_drained();
			}
		}
	}
#ifdef AUDIO_FABRIC_BENCH
	fabric_bench_add(&g_fabric_bench.tick, bench_isr);
#endif
}

/* Formatter period tick: lease lifecycle advances exactly once here. */
void audio_fabric_isr(void)
{
	if (g_audio_fabric.ownership != AUDIO_FABRIC_ACTIVE)
		return;
	if (++g_audio_fabric.isr_seq == 0U)
		++g_audio_fabric.isr_seq;
	g_audio_fabric.in_isr = 1U;
	fabric_fill_ahead_step();
	fabric_lease_isr_tick();
	audio_fabric_compositor_fill();
	g_audio_fabric.in_isr = 0U;
}

uint32_t audio_fabric_isr_seq(void)
{
	return g_audio_fabric.in_isr ? g_audio_fabric.isr_seq : 0U;
}

int audio_fabric_producer_attach(uint32_t slot,
	const struct audio_fabric_producer_ops *ops)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	if (s == NULL || ops == NULL || ops->snapshot == NULL)
		return 0;
	if (s->attached) {
		/* Producer restart inside fabric-active: freeze the slot
		 * for the cursor rebuild. NEVER touch the formatter on
		 * producer churn (R2): audio_set_tx_buffer /
		 * audio_init_i2s only run on IDLE -> ACTIVE entry. */
		s->live = 0U;
		s->frozen = 1U;
		return 1;
	}
	/* The derived three-way state (LEGACY_EXCLUSIVE is read-side,
	 * from the register-fed playback flag). */
	if (audio_fabric_ownership() == AUDIO_FABRIC_LEGACY_EXCLUSIVE)
		return 0;
	if (g_audio_fabric.ownership == AUDIO_FABRIC_IDLE) {
		/* Deterministic output target (review decision 2): repoint
		 * the CPU-side buffer at the standard TX ring and, when a
		 * legacy session's AP_TX_BUF_OFFS repointed the formatter
		 * DMA, re-init it -- the only recovery after AHI
		 * retargeting, and safe because the caller is the main
		 * loop with every compositor slot still frozen. */
		audio_set_tx_buffer((uint8_t *)AUDIO_TX_BUFFER_ADDRESS);
		if (audio_get_inited_tx_buffer() !=
		    (uint8_t *)AUDIO_TX_BUFFER_ADDRESS)
			audio_init_i2s();
	}
	fabric_slot_drop(s);
	s->ops = ops;
	s->epoch++;
	s->attached = 1U;
	s->live = 0U;
	s->frozen = 1U;
	s->gain = (uint16_t)AUDIO_FABRIC_GAIN_UNITY;
	zz_audio_convert_reset(&s->convert);
	s->convert_rate = 0U;
	/* Publish ownership LAST: an IRQ before this store still sees
	 * IDLE and stays inert. */
	__asm__ __volatile__("" ::: "memory");
	g_audio_fabric.ownership = (uint8_t)AUDIO_FABRIC_ACTIVE;
	return 1;
}

void audio_fabric_producer_rate_set(uint32_t slot, uint32_t source_rate)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	if (s != NULL && s->attached)
		s->admission_rate = source_rate;
}

void audio_fabric_producer_gain_set(uint32_t slot, uint16_t gain)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	if (s == NULL || !s->attached || gain > AUDIO_FABRIC_GAIN_UNITY)
		return;
	s->gain = gain;
}
void audio_fabric_producer_detach(uint32_t slot)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	if (s == NULL || !s->attached)
		return;
	fabric_slot_drop(s);
	if (!fabric_any_attached()) {
		g_audio_fabric.ownership = (uint8_t)AUDIO_FABRIC_IDLE;
		/* Ring-level silence only now, when the last producer
		 * released (KTD8); the whole-ring wipe also retires any
		 * pending queued-period rebuild (nothing queued can
		 * remain). */
		g_audio_fabric.rebuild_pending = 0U;
		g_audio_fabric.fill_ahead_effective = 0U;
		audio_silence();
	}
}

void audio_fabric_producer_freeze(uint32_t slot)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	if (s == NULL || !s->attached)
		return;
	s->live = 0U;
	s->frozen = 1U;
}

static int producer_prime_and_go_live(uint32_t slot, int suppress_underrun)
{
	struct audio_fabric_slot *s = fabric_slot(slot);
	uint32_t irq_state;
	uint32_t i;
	int primed = 0;

	if (s == NULL || !s->attached || !s->frozen || s->live ||
	    audio_fabric_others_live(slot))
		return 0;
	irq_state = smp_local_irq_save();
	if (audio_fabric_others_live(slot)) {
		smp_local_irq_restore(irq_state);
		return 0;
	}
	audio_fabric_producer_restart(slot);
	if (s->ops->snapshot(&s->source) &&
	    s->source.produced_bytes > s->source.staged_bytes) {
		s->priming = suppress_underrun ? 1U : 0U;
		s->frozen = 0U;
		s->live = 1U;
		audio_fabric_compositor_fill();
		s->priming = 0U;
		for (i = 0U; i < AUDIO_NUM_PERIODS; i++) {
			if (s->period_staged[i] != 0U) {
				primed = 1;
				break;
			}
		}
	}
	s->frozen = 0U;
	s->live = 1U;
	smp_local_irq_restore(irq_state);
	return primed;
}

int audio_fabric_producer_prime_and_go_live(uint32_t slot)
{
	return producer_prime_and_go_live(slot, 0);
}

void audio_fabric_producer_go_live(uint32_t slot)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	if (s == NULL || !s->attached)
		return;
	s->frozen = 0U;
	s->live = 1U;
}


int audio_fabric_producer_go_live_when_ready(uint32_t slot, int ready)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	if (!ready || s == NULL || !s->attached || s->live)
		return 0;
	(void)producer_prime_and_go_live(slot, 1);
	if (!s->live)
		audio_fabric_producer_go_live(slot);
	return 1;
}
void audio_fabric_producer_restart(uint32_t slot)
{
	struct audio_fabric_slot *s = fabric_slot(slot);
	uint32_t pos;

	if (s == NULL || !s->attached)
		return;
	pos = audio_get_dma_transfer_count() % AUDIO_FABRIC_RING_BYTES;
	pos -= pos % AUDIO_FABRIC_PERIOD_BYTES;
	g_audio_fabric.fill_offset =
		(pos + AUDIO_FABRIC_PERIOD_BYTES) % AUDIO_FABRIC_RING_BYTES;
	s->last_dma_offset = pos;
	audio_playback_clear_periods(s->period_staged, AUDIO_NUM_PERIODS);
	fabric_slot_clear_staged_seq(s);
	s->silence_run = 0U;
	s->staged_real = 0U;
	/* Frontier re-arm under a converting lease: activation restarts
	 * happen before anything was ever staged into the TX ring, so the
	 * staged periods survive the re-arm and the activation pass fills
	 * real PCM (a silent frontier build leaves the DMA catching the
	 * frontier next pass, which counted one spurious played underrun
	 * per activation). */
	if (!s->preconvert.active) {
		zz_audio_convert_reset(&s->convert);
		s->convert_rate = 0U;
	} else if (s->preconvert.consumed != 0U) {
		/* Mid-stream re-arm: rewind the staging AND its converter
		 * history together (credits stand; the re-conversion
		 * restarts from the credited cursor with fresh phase). */
		zz_audio_convert_reset(&s->convert);
		s->convert_rate = 0U;
		s->preconvert.staged = 0U;
		s->preconvert.consumed = 0U;
		s->preconvert.primed = 0U;
		s->preconvert.src_consumed =
			fabric_lease_read_cursor(&s->lease.credited);
	}
}

void audio_fabric_ring_silence(uint32_t slot)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	if (s == NULL || !s->attached)
		return;
	audio_playback_clear_periods(s->period_staged, AUDIO_NUM_PERIODS);
	fabric_slot_clear_staged_seq(s);
	audio_silence();
}

void audio_fabric_producer_clear(uint32_t slot)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	if (s == NULL || !s->attached)
		return;
	/* Drop only this producer's queued-period tags and leave the shared
	 * TX ring alone: with a live peer, the whole-ring wipe of
	 * audio_fabric_ring_silence would erase the peer's already-mixed
	 * future periods (PR #88 review). Pair with
	 * audio_fabric_request_rebuild() armed while the tags still exist so
	 * the queue is re-mixed without this producer. */
	audio_playback_clear_periods(s->period_staged, AUDIO_NUM_PERIODS);
	fabric_slot_clear_staged_seq(s);
}

void audio_fabric_reset(void)
{
	uint32_t epoch[AUDIO_FABRIC_SLOT_COUNT];
	uint32_t i;

	/* R7 fail-closed teardown (warm reset): silence the TX ring while
	 * the fabric owns it, keep the lease epochs moving forward (a
	 * stale pre-reset handle must never validate again -- BEGIN and
	 * RELEASE bump epochs, so a post-reset lease always sits above
	 * every pre-reset one), and zero the card-side rings so no
	 * pre-reset sample can reach a post-reset lease read. BEGIN
	 * re-zeroes its ring too; this is the fail-closed belt.
	 * sdk_mailbox_init() calls this BEFORE sdk_mailbox_generation
	 * advances. */
	for (i = 0U; i < AUDIO_FABRIC_SLOT_COUNT; i++)
		epoch[i] = g_audio_fabric.slot[i].epoch;
	if (g_audio_fabric.ownership == AUDIO_FABRIC_ACTIVE)
		audio_silence();
	/* Publish IDLE before the teardown: an audio IRQ landing mid-reset
	 * checks this single store first and stays inert, instead of
	 * walking a half-zeroed slot table. */
	g_audio_fabric.ownership = (uint8_t)AUDIO_FABRIC_IDLE;
	memset(&g_audio_fabric, 0, sizeof(g_audio_fabric));
	for (i = AUDIO_FABRIC_SLOT_MAILBOX; i < AUDIO_FABRIC_SLOT_COUNT;
	     i++)
		g_audio_fabric.slot[i].epoch = epoch[i] + 1U;
	fabric_lease_reset_rings();
}

void audio_fabric_fill_ahead_set(uint32_t periods)
{
	if (periods != 0U && periods < AUDIO_FABRIC_FILL_AHEAD_MIN_PERIODS)
		periods = AUDIO_FABRIC_FILL_AHEAD_MIN_PERIODS;
	if (periods > AUDIO_FABRIC_FILL_AHEAD_DEFAULT_PERIODS)
		periods = AUDIO_FABRIC_FILL_AHEAD_DEFAULT_PERIODS;
	g_audio_fabric.fill_ahead_request = (uint8_t)periods;
}

uint32_t audio_fabric_fill_ahead_get(void)
{
	return g_audio_fabric.fill_ahead_request != 0U
		? g_audio_fabric.fill_ahead_request
		: AUDIO_FABRIC_FILL_AHEAD_DEFAULT_PERIODS;
}

enum audio_fabric_ownership audio_fabric_ownership(void)
{
	if (g_audio_fabric.ownership == AUDIO_FABRIC_ACTIVE)
		return AUDIO_FABRIC_ACTIVE;
	if (audio_legacy_output_active())
		return AUDIO_FABRIC_LEGACY_EXCLUSIVE;
	return AUDIO_FABRIC_IDLE;
}

int audio_fabric_output_busy(void)
{
	return g_audio_fabric.ownership == AUDIO_FABRIC_ACTIVE;
}

void audio_fabric_output_clock(uint64_t *retired_frames,
	uint64_t *lead_frames, uint32_t *output_rate)
{
	uint32_t dma;
	uint32_t ahead;

	if (retired_frames)
		*retired_frames = g_audio_fabric.output_frames_retired;
	if (output_rate)
		*output_rate = 48000U;
	if (!lead_frames)
		return;
	*lead_frames = 0U;
	if (g_audio_fabric.ownership != AUDIO_FABRIC_ACTIVE)
		return;
	dma = audio_get_dma_transfer_count() % AUDIO_FABRIC_RING_BYTES;
	dma -= dma % AUDIO_FABRIC_PERIOD_BYTES;
	ahead = audio_playback_ring_distance(
		g_audio_fabric.fill_offset, dma, AUDIO_FABRIC_RING_BYTES);
	*lead_frames = ((uint64_t)ahead / AUDIO_FABRIC_PERIOD_BYTES) *
		(AUDIO_FABRIC_PERIOD_BYTES / 4U);
}

uint32_t audio_fabric_slot_underruns(uint32_t slot)
{
	struct audio_fabric_slot *s = fabric_slot(slot);

	return s != NULL ? s->underruns : 0U;
}
