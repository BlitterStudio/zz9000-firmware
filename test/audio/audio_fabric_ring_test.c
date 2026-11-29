/*
 * Host tests for the audio fabric compositor's direct-ring lease plane
 * (plan U3).
 *
 * Companion to audio_fabric_test.c (compositor/parity plane); the two
 * binaries share their harness in fabric_test_common.{h,c}. The
 * scenarios here drive the SDK-facing lease API -- RING_ACQUIRE /
 * RING_RELEASE and the per-slot state read -- against the real
 * compositor core, with the card-side grants redirected through the
 * host-test seam and a producer that publishes the seqlock producer
 * line exactly the way the SDK client does.
 *
 * Coverage:
 *   A. admission and grant shape: leaseable slots, pump/out-of-range
 *      rejection, double-acquire BUSY, legacy rejection, grant fields
 *      (generation, capacity, slot count, gain bounding reported);
 *   A2. rate-bearing admission (AHI migration): off-table rate
 *      refusal, the two-converting-producer budget across pump and
 *      leases, bypass leases always admissible, budget re-opening;
 *   B2. rate-lease conversion parity: a 44.1-kHz lease's TX periods
 *      are the qualified kernel's image of the source, credits
 *      advance in source-rate periods, and a paused first
 *      publication activates without staged preroll (255eff7);
 *   B. lifecycle: LEASED -> first valid publication -> ACTIVE, TX
 *      periods carrying the producer's PCM, DMA-retirement credits
 *      published on the firmware line (seqlock-stable read), state
 *      cursors (write from the producer line, read = credited);
 *   C. malformed-line isolation (R4/R8): stuck-odd seqlock, foreign
 *      generation, unknown flags -- each faults without underruns and
 *      without touching a live peer;
 *   C2. transient seqlock-miss grace (two-client drop fix): one tick
 *      landing mid-publication holds the previous valid line view and
 *      stages PCM instead of silencing; a fresh publication
 *      revalidates;
 *   D. cursor fault (R13): backward write and over-capacity write
 *      revoke with FAULT_CURSOR, publish the reason under the dying
 *      generation, free the slot for re-acquire, leave the peer
 *      playing;
 *   E. heartbeat (R11/R12): a stale token revokes with
 *      REVOKED_HEARTBEAT; a refreshing token (even PAUSED) keeps the
 *      lease, PAUSED contributing silence without underruns;
 *   F. release (KTD3): the queued-contribution rebuild -- one pass
 *      after a mid-mix release, every TX period strictly ahead of the
 *      DMA position is rebuilt pump-only while the one period the DMA
 *      was entering may still carry the lease's audio; the timelines
 *      converge to identical pump-only rings;
 *   G. warm reset (R7): grants and control blocks zeroed, slots FREE
 *      with UNKNOWN heartbeat, fresh generations above pre-reset ones;
 *   H. cache fidelity: producer-line reads invalidate the exact
 *      control line and credit publications flush the firmware line
 *      (recording mock).
 *
 * Producer discipline mirrored from the SDK client: PCM is written
 * into the granted ring AFTER acquire (acquire zeroes the grant -- the
 * R5 ghost bound), the write cursor only ever covers whole published
 * periods, and the heartbeat token changes on every publication (a
 * constant token is a heartbeat revocation).
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fabric_test_common.h"
#include "audio_convert.h"
#include "sdk_mailbox.h"
#include "xil_cache.h"

#define LEASE_PCM 7777     /* constant lease source sample */
#define PUMP_PCM 5000      /* constant peer pump sample */
#define MIXED_PCM 12777    /* saturating sum of the two */

/* Host stub: the poll's boundary rebase disables local IRQs on
 * firmware; the host run is single-threaded. */
uint32_t smp_local_irq_save(void);
void smp_local_irq_restore(uint32_t saved_i_bit);
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t saved_i_bit) { (void)saved_i_bit; }

/* ---- producer-side model (mirrors the SDK client's publisher) ---- */

static struct {
	uint32_t sequence;    /* producer-line seqlock, even at rest */
	uint32_t token;
	uint32_t generation;
} g_producer[AUDIO_FABRIC_SLOT_COUNT];

static volatile struct SDKAudioRingProducerLine *producer_line(
	uint32_t slot)
{
	return (volatile struct SDKAudioRingProducerLine *)
		(slot == AUDIO_FABRIC_SLOT_MAILBOX ? g_ring_control_a
		                                   : g_ring_control_b);
}

static volatile struct SDKAudioRingFirmwareLine *firmware_line(
	uint32_t slot)
{
	return (volatile struct SDKAudioRingFirmwareLine *)
		((slot == AUDIO_FABRIC_SLOT_MAILBOX ? g_ring_control_a
		                                    : g_ring_control_b) +
		 SDK_AUDIO_RING_CONTROL_LINE_SIZE);
}

/* Big-endian accessors for the shared (volatile) control lines;
 * sdk_mailbox.h's helpers take plain byte pointers. */
static uint32_t be32(const volatile uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put32(volatile uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

/* Publish the producer line the way the SDK client does: sequence
 * odd, big-endian fields, sequence even, token refreshed. write only
 * ever covers whole periods of already-written PCM. */
static void producer_publish(uint32_t slot, uint64_t write,
	uint32_t flags)
{
	volatile struct SDKAudioRingProducerLine *p = producer_line(slot);
	uint32_t next = (g_producer[slot].sequence + 2U) & ~1U;

	g_producer[slot].token++;
	put32(p->sequence, next | 1U);
	put32(p->generation, g_producer[slot].generation);
	put32(p->write_cursor_hi, (uint32_t)(write >> 32));
	put32(p->write_cursor_lo, (uint32_t)write);
	put32(p->heartbeat, g_producer[slot].token);
	put32(p->flags, flags);
	put32(p->sequence, next);
	g_producer[slot].sequence = next;
}

/* Leave the line mid-update (odd sequence): a malformed producer. */
static void producer_publish_stuck_odd(uint32_t slot)
{
	volatile struct SDKAudioRingProducerLine *p = producer_line(slot);

	g_producer[slot].sequence += 2U;
	put32(p->sequence, g_producer[slot].sequence | 1U);
}

/* Fill the whole granted ring with a constant S16LE stereo sample and
 * publish the full capacity: a producer that never starves for the
 * duration of a scenario (starvation semantics belong to the pump's
 * per-slot counter, tested at the compositor plane). */
static void producer_fill(uint32_t slot, int16_t value)
{
	uint8_t *ring = slot == AUDIO_FABRIC_SLOT_MAILBOX
		? g_ring_pcm_a : g_ring_pcm_b;
	uint32_t i;

	for (i = 0U; i + 1U < RING_TEST_CAPACITY; i += 2U) {
		ring[i] = (uint8_t)(uint16_t)value;
		ring[i + 1U] = (uint8_t)((uint16_t)value >> 8);
	}
	producer_publish(slot, RING_TEST_CAPACITY, 0U);
}

/* Seqlock-stable firmware-line read (the SDK credit reader). */
static void firmware_snapshot(uint32_t slot,
	struct SDKAudioRingFirmwareLine *out)
{
	volatile struct SDKAudioRingFirmwareLine *fw = firmware_line(slot);
	uint32_t before;

	do {
		before = be32(fw->sequence);
		if ((before & 1U) == 0U)
			memcpy(out, (const void *)fw, sizeof(*out));
	} while ((before & 1U) != 0U || before != be32(fw->sequence));
}

static struct audio_fabric_slot_state lease_state(uint32_t slot)
{
	struct audio_fabric_slot_state st;

	(void)audio_fabric_slot_state(
		slot, SDK_AUDIO_METER_IDENTITY_SDK_STREAM, 0, &st);
	return st;
}


/* One compositor pass: the DMA advances one period, the ISR runs. */
static void fabric_pass(void)
{
	dma_tick(1);
	audio_fabric_isr();
}

/* Every sample of one TX period equals value. */
static int period_is_constant(uint32_t index, int16_t value)
{
	const int16_t *p = (const int16_t *)(g_fabric_tx +
		index * TICK_BYTES);
	uint32_t i;

	for (i = 0U; i < TICK_BYTES / 2U; i++) {
		if (p[i] != value)
			return 0;
	}
	return 1;
}

/* Peer pump stand-by: a constant 48-kHz stereo producer on slot 0,
 * plus one arming pass so the shared fill frontier carries its full
 * horizon before any lease joins (a producer going live exactly at a
 * caught-up frontier takes the compositor's symmetric rebase bump --
 * pre-existing pump-parity semantics, not lease behavior). Returns
 * the pump's underrun count after arming as the peer baseline. */
static uint32_t pump_standby_start(void)
{
	struct audio_fabric_slot_state st;

	model_init(&g_model_b, 48000U, 2U,
		SDK_AUDIO_SAMPLE_FORMAT_S16LE);
	model_prefill_constant(&g_model_b, PUMP_PCM);
	fabric_pump_start();
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_PUMP);
	return st.underruns;
}

static int acquire_lease_rate(uint32_t slot, uint32_t gain,
	uint32_t rate, struct audio_fabric_ring_grant *grant)
{
	uint32_t flags = rate != 0U ? SDK_AUDIO_RING_ACQUIRE_FLAG_SOURCE_RATE : 0U;

	/* The admission scenario deliberately passes out-of-range slots. */
	if (slot < AUDIO_FABRIC_SLOT_COUNT)
		memset(&g_producer[slot], 0, sizeof(g_producer[slot]));
	return audio_fabric_ring_acquire(slot,
		SDK_AUDIO_METER_IDENTITY_MEDIA, gain, rate, flags, grant);
}

static int acquire_lease(uint32_t slot, uint32_t gain,
	struct audio_fabric_ring_grant *grant)
{
	return acquire_lease_rate(slot, gain, 0U, grant);
}

/* ---- A. admission and grant shape ---- */

static void scenario_admission(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_ring_grant bounded;
	uint32_t generation;

	fabric_reset_state();
	check(acquire_lease(AUDIO_FABRIC_SLOT_PUMP, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_EBAD_SLOT,
	      "admission: pump slot never leaseable", "");
	check(acquire_lease(AUDIO_FABRIC_SLOT_COUNT, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_EBAD_SLOT,
	      "admission: out-of-range slot rejected", "");
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK &&
	      grant.generation != 0U &&
	      grant.ring_capacity == RING_TEST_CAPACITY &&
	      grant.control_offset != grant.ring_offset &&
	      grant.slot_count == 2U &&
	      grant.bus_zorro2 == 0U &&
	      grant.gain_applied == 128U && grant.bounded == 0U,
	      "admission: slot-1 grant shape",
	      fmt("gen=%u cap=%u slots=%u gain=%u",
	          grant.generation, grant.ring_capacity,
	          grant.slot_count, grant.gain_applied));
	generation = grant.generation;
	g_lease_gain_bound = 200U;
	check(acquire_lease(AUDIO_FABRIC_SLOT_RESERVED, 255U, &bounded) ==
	      AUDIO_FABRIC_LEASE_OK &&
	      bounded.bounded != 0U && bounded.gain_applied == 200U,
	      "admission: over-ceiling gain bounded and REPORTED",
	      fmt("applied=%u", bounded.gain_applied));
	g_lease_gain_bound = 255U;
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_EBUSY,
	      "admission: double acquire BUSY", "");
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		generation) == AUDIO_FABRIC_LEASE_OK &&
	      audio_fabric_ring_release(AUDIO_FABRIC_SLOT_RESERVED,
		bounded.generation) == AUDIO_FABRIC_LEASE_OK,
	      "admission: both slots release", "");
	g_legacy_active = 1;
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_ELEGACY,
	      "admission: legacy-exclusive output rejected", "");
	g_legacy_active = 0;
}

/* ---- A2. rate-bearing admission and conversion budget ---- */

static void scenario_rate_admission(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_ring_grant conv;

	fabric_reset_state();
	/* Off-vocabulary rates are refused like a bad slot (the mailbox
	 * layer validates the same set; the fabric re-arms it so no
	 * internal caller can arm a geometry the fill would silence). */
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 44101U,
	                         &grant) == AUDIO_FABRIC_LEASE_EBAD_SLOT,
	      "rate admission: off-table rate refused", "");
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 11025U,
	                         &grant) == AUDIO_FABRIC_LEASE_EBAD_SLOT,
	      "rate admission: 11025 is pump-only", "");
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 96000U,
	                         &grant) == AUDIO_FABRIC_LEASE_EBAD_SLOT,
	      "rate admission: 96 kHz does not fit a lease period", "");
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 16000U,
	                         &grant) == AUDIO_FABRIC_LEASE_OK,
	      "rate admission: 16 kHz lease admitted", "");
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation) == AUDIO_FABRIC_LEASE_OK,
	      "rate admission: 16 kHz lease released", "");
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 22050U,
	                         &grant) == AUDIO_FABRIC_LEASE_OK,
	      "rate admission: 22.05 kHz lease admitted", "");
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation) == AUDIO_FABRIC_LEASE_OK,
	      "rate admission: 22.05 kHz lease released", "");
	/* A newly attached converting pump occupies one of the two
	 * qualified conversion slots before its first compositor ISR;
	 * a converting lease fills the budget, a second converting lease
	 * is refused, and a bypass lease stays admissible regardless. */
	model_init(&g_model_b, 44100U, 2U, SDK_AUDIO_SAMPLE_FORMAT_S16LE);
	model_prefill_constant(&g_model_b, PUMP_PCM);
	fabric_pump_start();
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 44100U,
	                         &conv) == AUDIO_FABRIC_LEASE_OK,
	      "rate admission: converting lease beside converting pump",
	      "");
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_RESERVED, 128U, 8000U,
	                         &grant) == AUDIO_FABRIC_LEASE_EBUSY,
	      "rate admission: third converting producer refused", "");
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_RESERVED, 128U, 48000U,
	                         &grant) == AUDIO_FABRIC_LEASE_OK,
	      "rate admission: bypass lease still admissible", "");
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_RESERVED,
		grant.generation) == AUDIO_FABRIC_LEASE_OK, "", "");
	/* Releasing a converting lease re-opens the budget slot. */
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		conv.generation) == AUDIO_FABRIC_LEASE_OK, "", "");
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_RESERVED, 128U, 12000U,
	                         &grant) == AUDIO_FABRIC_LEASE_OK,
	      "rate admission: budget re-opens after release", "");
	(void)audio_fabric_ring_release(AUDIO_FABRIC_SLOT_RESERVED,
		grant.generation);
	/* The media-bind path asks the same central policy before attaching
	 * the pump. Model the reported join order directly: two converting
	 * direct-ring leases exhaust the budget, while bypass stays free. */
	fabric_reset_state();
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 44100U,
	                         &conv) == AUDIO_FABRIC_LEASE_OK,
	      "rate admission: first direct converter admitted", "");
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_RESERVED, 128U, 8000U,
	                         &grant) == AUDIO_FABRIC_LEASE_OK,
	      "rate admission: second direct converter admitted", "");
	check(!audio_fabric_conversion_admissible(32000U),
	      "rate admission: media converter refused after two leases", "");
	check(audio_fabric_conversion_admissible(48000U),
	      "rate admission: media bypass remains admissible", "");
	(void)audio_fabric_ring_release(AUDIO_FABRIC_SLOT_RESERVED,
		grant.generation);
	(void)audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		conv.generation);

	/* A generic, frozen producer in a lease slot declares its rate
	 * before go-live, just like the AAR card route. Its converter
	 * counts even though it has no SDK lease or source snapshot yet. */
	fabric_reset_state();
	model_init(&g_model_b, 44100U, 2U, SDK_AUDIO_SAMPLE_FORMAT_S16LE);
	fabric_pump_start();
	check(audio_fabric_conversion_admissible(22050U),
	      "rate admission: first app converter admissible", "");
	check(audio_fabric_producer_attach(AUDIO_FABRIC_SLOT_RESERVED, &g_ops_c),
	      "rate admission: first app producer attached", "");
	audio_fabric_producer_rate_set(AUDIO_FABRIC_SLOT_RESERVED, 22050U);
	check(!audio_fabric_conversion_admissible(22050U) &&
	      !audio_fabric_conversion_admissible(44100U),
	      "rate admission: another app converter refused", "");
	check(audio_fabric_conversion_admissible(48000U),
	      "rate admission: app bypass admissible with both converters busy", "");
	check(audio_fabric_producer_attach(AUDIO_FABRIC_SLOT_MAILBOX, &g_ops_c),
	      "rate admission: bypass producer attached", "");
	audio_fabric_producer_rate_set(AUDIO_FABRIC_SLOT_MAILBOX, 48000U);
	audio_fabric_producer_detach(AUDIO_FABRIC_SLOT_RESERVED);
	check(audio_fabric_conversion_admissible(44100U),
	      "rate admission: detaching app converter reopens budget", "");
	audio_fabric_producer_detach(AUDIO_FABRIC_SLOT_MAILBOX);
	audio_fabric_producer_detach(AUDIO_FABRIC_SLOT_PUMP);
}

/* ---- B2. rate-lease conversion parity (AHI migration) ---- */

static void rate_conversion_case(uint32_t fill_ahead)
{
	struct audio_fabric_ring_grant grant;
	struct SDKAudioRingFirmwareLine fw;
	struct zz_audio_convert ref;
	static int16_t src[882U * 2U];
	static int16_t out[TICK_BYTES / 2U];
	static int16_t expected[TICK_BYTES / 2U];
	uint8_t *ring = g_ring_pcm_a;
	uint64_t consumed;
	uint32_t frame;
	uint32_t pass;
	int matched = 0;

	uint32_t isr_conversions;

	fabric_reset_state();
	audio_fabric_fill_ahead_set(fill_ahead);
	isr_conversions = audio_fabric_host_isr_conversions();
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 44100U,
	                         &grant) == AUDIO_FABRIC_LEASE_OK,
	      "rate conv: acquire 44.1-kHz lease", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
		grant.generation;
	/* A repeating 882-frame stereo pattern: period-synchronized, so
	 * once the converter history settles, every output period is the
	 * same fixed image of it and a position-independent TX search is
	 * exact. */
	for (frame = 0U; frame < 882U; frame++) {
		src[2U * frame] =
			(int16_t)(1200 + (int32_t)(frame * 7U % 3000U));
		src[2U * frame + 1U] =
			(int16_t)(-900 - (int32_t)(frame * 11U % 2500U));
	}
	for (frame = 0U; frame < RING_TEST_CAPACITY / 4U; frame++) {
		int16_t l = src[2U * (frame % 882U)];
		int16_t r = src[2U * (frame % 882U) + 1U];

		ring[frame * 4U] = (uint8_t)(uint16_t)l;
		ring[frame * 4U + 1U] = (uint8_t)((uint16_t)l >> 8);
		ring[frame * 4U + 2U] = (uint8_t)(uint16_t)r;
		ring[frame * 4U + 3U] = (uint8_t)((uint16_t)r >> 8);
	}
	/* Reference: the same qualified kernel fed the same repeating
	 * source; the third output period is the settled image. */
	zz_audio_convert_init(&ref, 44100U, 48000U);
	zz_audio_convert_stream(&ref, src, out, 882U, TICK_BYTES / 4U);
	zz_audio_convert_stream(&ref, src, out, 882U, TICK_BYTES / 4U);
	zz_audio_convert_stream(&ref, src, out, 882U, TICK_BYTES / 4U);
	memcpy(expected, out, sizeof(expected));
	/* Publish before every pass: the heartbeat token must change on
	 * every publication (R11) or the harness's 3-tick timeout revokes
	 * the lease mid-scenario. */
	for (pass = 0U; pass < 6U; pass++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		audio_fabric_lease_poll();
		fabric_pass();
	}
	for (pass = 0U; pass < AUDIO_TX_BUFFER_SIZE / TICK_BYTES;
	     pass++) {
		if (memcmp(g_fabric_tx + pass * TICK_BYTES, expected,
		           TICK_BYTES) == 0)
			matched = 1;
	}
	check(matched,
	      "rate conv: TX carries the kernel image of the source", "");
	/* Credits are source-byte paced: whole 3528-byte periods. */
	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	consumed = ((uint64_t)be32(fw.consumed_cursor_hi) << 32) |
	           be32(fw.consumed_cursor_lo);
	check(consumed >= 2U * 3528U && (consumed % 3528U) == 0U,
	      "rate conv: credits advance in source periods",
	      fmt("consumed=%llu", (unsigned long long)consumed));
	check(audio_fabric_host_isr_conversions() == isr_conversions,
	      "rate conv: FIR runs on the main loop, not the ISR",
	      fmt("delta=%u", audio_fabric_host_isr_conversions() -
	                      isr_conversions));
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation) == AUDIO_FABRIC_LEASE_OK, "", "");
	(void)zz_audio_convert_clips(&ref);
}

static void scenario_rate_conversion(void)
{
	rate_conversion_case(0U);
	/* A shorter fill-ahead leaves a converting lease's preroll and its
	 * staging runway alone: the same image reaches the TX ring. */
	rate_conversion_case(AUDIO_FABRIC_FILL_AHEAD_MIN_PERIODS);
}

static void scenario_rate_wrap(void)
{
	struct audio_fabric_ring_grant grant;
	struct SDKAudioRingFirmwareLine fw;
	uint64_t consumed;
	uint32_t warm;
	uint32_t pass;

	fabric_reset_state();
	g_dma_count = 0;
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 44100U,
	                         &grant) == AUDIO_FABRIC_LEASE_OK,
	      "rate wrap: acquire 44.1-kHz lease", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
		grant.generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	/* The poll runs once per MAIN-LOOP pass (many per 20-ms tick on
	 * hardware); model that cadence so the staging keeps the fill
	 * target fed -- the budget is 2 periods per call by design. */
	for (pass = 0U; pass < 8U; pass++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		for (warm = 0U; warm < 4U; warm++)
			audio_fabric_lease_poll();
		if (pass == 2U) {
			/* Flowing now: shift the staging cursors to just
			 * below the 2^32 boundary. Without the poll's
			 * boundary rebase the next publishes wrap staged
			 * past consumed and the lease wedges silent (the
			 * review P1 -- ~6.2 h of continuous playback hits
			 * the same state). */
			audio_fabric_host_preconvert_near_wrap(
				AUDIO_FABRIC_SLOT_MAILBOX);
		}
		fabric_pass();
	}
	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	consumed = ((uint64_t)be32(fw.consumed_cursor_hi) << 32) |
	           be32(fw.consumed_cursor_lo);
	check(consumed >= 4U * 3528U,
	      "rate wrap: credits advance across the boundary rebase",
	      fmt("consumed=%llu", (unsigned long long)consumed));
	check(lease_state(AUDIO_FABRIC_SLOT_MAILBOX).underruns == 0U,
	      "rate wrap: no underruns around the rebase", "");
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation) == AUDIO_FABRIC_LEASE_OK, "", "");
}

/* 255eff7 regression: the staged-preroll activation gate sat beside
 * the pause bypass, not under it, so a converting client whose FIRST
 * valid publication was PAUSED could never activate -- the poll has
 * no source bytes to convert, the staging never primes, and the gate
 * wedged the lease LEASED forever. A paused first publication must
 * activate on the same terms as a bypass lease (scenario_heartbeat's
 * paused section pins that contract), and the unpause must flow real
 * source periods rather than a pause-wedged lease. */
static void scenario_rate_paused(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	struct SDKAudioRingFirmwareLine fw;
	uint64_t consumed;
	uint32_t pass;
	uint32_t warm;

	fabric_reset_state();
	g_dma_count = 0;
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 44100U,
	                         &grant) == AUDIO_FABRIC_LEASE_OK,
	      "rate paused: acquire 44.1-kHz lease", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
		grant.generation;
	/* First publication PAUSED with no PCM (write cursor 0): there
	 * is nothing for the poll to convert, so activation must come
	 * from the pause itself, exactly like the bypass plane. */
	for (pass = 0U; pass < 3U; pass++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX, 0U,
			SDK_AUDIO_RING_PRODUCER_FLAG_PAUSED);
		audio_fabric_lease_poll();
		fabric_pass();
	}
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U,
	      "rate paused: paused first publication activates",
	      fmt("state=%u underruns=%u", st.state, st.underruns));
	/* Unpause into a full ring: the lease must flow whole source
	 * periods, not wedge on the pause transition (the wrap
	 * scenario's cadence -- the poll runs many times per 20-ms
	 * tick on hardware). The first unpaused pass may take ONE
	 * frontier-rebase underrun: a faulted (paused) slot stages
	 * nothing, so the fill frontier legitimately stalls at the DMA
	 * position through the pause, and the resume lands exactly on
	 * the caught-up frontier -- the same pre-existing parity bump
	 * the pump arming pass documents (pump_standby_start), not
	 * lease starvation. */
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	for (pass = 0U; pass < 8U; pass++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		for (warm = 0U; warm < 4U; warm++)
			audio_fabric_lease_poll();
		fabric_pass();
	}
	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	consumed = ((uint64_t)be32(fw.consumed_cursor_hi) << 32) |
	           be32(fw.consumed_cursor_lo);
	check(consumed >= 2U * 3528U && (consumed % 3528U) == 0U,
	      "rate paused: unpause flows whole source periods",
	      fmt("consumed=%llu", (unsigned long long)consumed));
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.underruns <= 1U,
	      "rate paused: at most the caught-up-frontier resume bump",
	      fmt("underruns=%u", st.underruns));
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation) == AUDIO_FABRIC_LEASE_OK, "", "");
}

static void scenario_rebuild_converting(void)
{
	struct audio_fabric_ring_grant grant_a;
	struct audio_fabric_ring_grant grant_b;
	struct zz_audio_convert ref;
	static int16_t src[882U * 2U];
	static int16_t out[TICK_BYTES / 2U];
	static int16_t expected[TICK_BYTES / 2U];
	uint8_t *ring = g_ring_pcm_b;
	uint32_t frame;
	uint32_t pass;
	int replayed = 0;

	fabric_reset_state();
	g_dma_count = 0;
	/* A bypass peer on the mailbox slot (constant PCM) detaches
	 * mid-mix; the converting survivor runs on the reserved slot,
	 * exercising its own staging-ring index. */
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant_a) ==
	      AUDIO_FABRIC_LEASE_OK, "rebuild conv: bypass acquire", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
		grant_a.generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	check(acquire_lease_rate(AUDIO_FABRIC_SLOT_RESERVED, 128U, 44100U,
	                         &grant_b) == AUDIO_FABRIC_LEASE_OK,
	      "rebuild conv: converting acquire", "");
	g_producer[AUDIO_FABRIC_SLOT_RESERVED].generation =
		grant_b.generation;
	/* The period-synchronized pattern from the rate scenarios: once
	 * the converter history settles, every converted period is the
	 * same image, so a byte-identical replay of any staged period is
	 * exactly this image. */
	for (frame = 0U; frame < 882U; frame++) {
		src[2U * frame] =
			(int16_t)(1200 + (int32_t)(frame * 7U % 3000U));
		src[2U * frame + 1U] =
			(int16_t)(-900 - (int32_t)(frame * 11U % 2500U));
	}
	for (frame = 0U; frame < RING_TEST_CAPACITY / 4U; frame++) {
		int16_t l = src[2U * (frame % 882U)];
		int16_t r = src[2U * (frame % 882U) + 1U];

		ring[frame * 4U] = (uint8_t)(uint16_t)l;
		ring[frame * 4U + 1U] = (uint8_t)((uint16_t)l >> 8);
		ring[frame * 4U + 2U] = (uint8_t)(uint16_t)r;
		ring[frame * 4U + 3U] = (uint8_t)((uint16_t)r >> 8);
	}
	zz_audio_convert_init(&ref, 44100U, 48000U);
	zz_audio_convert_stream(&ref, src, out, 882U, TICK_BYTES / 4U);
	zz_audio_convert_stream(&ref, src, out, 882U, TICK_BYTES / 4U);
	zz_audio_convert_stream(&ref, src, out, 882U, TICK_BYTES / 4U);
	memcpy(expected, out, sizeof(expected));
	for (pass = 0U; pass < 6U; pass++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		producer_publish(AUDIO_FABRIC_SLOT_RESERVED,
			RING_TEST_CAPACITY, 0U);
		audio_fabric_lease_poll();
		if (pass == 4U) {
			check(audio_fabric_ring_release(
				AUDIO_FABRIC_SLOT_MAILBOX,
				grant_a.generation) ==
				AUDIO_FABRIC_LEASE_OK,
				"rebuild conv: mid-mix bypass release", "");
		}
		fabric_pass();
	}
	/* Post-release queued periods are rebuilt from the survivors; the
	 * converting lease's contribution must be the byte-identical
	 * staged image (staged_seq replay), not a re-converted
	 * approximation. */
	for (pass = 0U; pass < AUDIO_TX_BUFFER_SIZE / TICK_BYTES;
	     pass++) {
		if (memcmp(g_fabric_tx + pass * TICK_BYTES, expected,
		           TICK_BYTES) == 0)
			replayed = 1;
	}
	check(replayed,
	      "rebuild conv: staged image replays byte-identically", "");
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_RESERVED,
		grant_b.generation) == AUDIO_FABRIC_LEASE_OK, "", "");
	(void)zz_audio_convert_clips(&ref);
}

/* The #100 discipline for the lease plane: a converting lease's audio
 * flows (kernel image on TX, source-paced credits) with ZERO rate
 * conversions inside the compositor ISR -- the main-loop poll owns the
 * FIR. Red until the lease preconvert staging lands. */
/* ---- B. lifecycle, audible periods, retirement credits ---- */

static void scenario_lifecycle(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	struct SDKAudioRingFirmwareLine fw;
	uint32_t generation;
	uint32_t tick;

	fabric_reset_state();
	g_dma_count = 0;
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "lifecycle: acquire", "");
	generation = grant.generation;
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = generation;
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_LEASED &&
	      st.identity == SDK_AUDIO_METER_IDENTITY_MEDIA &&
	      st.generation == generation &&
	      st.written_bytes == 0U && st.consumed_bytes == 0U,
	      "lifecycle: LEASED before first publication",
	      fmt("state=%u gen=%u", st.state, st.generation));
	/* No publication yet: silent passes, no underruns, still LEASED
	 * (below the 3-tick heartbeat timeout the harness arms). */
	fabric_pass();
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_LEASED &&
	      st.underruns == 0U,
	      "lifecycle: silent but LEASED, no starvation counted",
	      fmt("state=%u underruns=%u", st.state, st.underruns));
	/* Fill the ring and publish: the next pass goes ACTIVE and the
	 * fill loop pulls real PCM. */
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.written_bytes == RING_TEST_CAPACITY,
	      "lifecycle: first publication -> ACTIVE",
	      fmt("state=%u written=%llu", st.state,
	          (unsigned long long)st.written_bytes));
	check(!period_is_constant(4U, 0) || !period_is_constant(5U, 0),
	      "lifecycle: queued periods carry producer PCM", "");
	/* Four more passes retire three whole periods (the restart at the
	 * ACTIVE pass re-arms the frontier one period ahead, so the
	 * first credit lands on the second pass after it); credits must
	 * follow on the firmware line under the lease generation. */
	for (tick = 0U; tick < 4U; tick++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		fabric_pass();
	}
	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	check(be32(fw.generation) == generation &&
	      be32(fw.status) == SDK_AUDIO_RING_STATUS_OK &&
	      ((uint64_t)be32(fw.consumed_cursor_hi) << 32 |
	       be32(fw.consumed_cursor_lo)) == 3U * TICK_BYTES,
	      "lifecycle: retirement credits published on fw line",
	      fmt("gen=%u consumed=%u", be32(fw.generation),
	          (unsigned)be32(fw.consumed_cursor_lo)));
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.consumed_bytes == 3U * TICK_BYTES &&
	      st.underruns == 0U,
	      "lifecycle: state read cursor == credited",
	      fmt("consumed=%llu underruns=%u",
	          (unsigned long long)st.consumed_bytes, st.underruns));
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		generation) == AUDIO_FABRIC_LEASE_OK,
	      "lifecycle: release", "");
}

/* ---- C. malformed-line isolation (peer unaffected) ---- */

static void scenario_malformed(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	uint32_t generation;
	uint32_t period;
	uint32_t pump_baseline;

	fabric_reset_state();
	g_dma_count = 0;
	pump_baseline = pump_standby_start();
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "isolation: acquire", "");
	generation = grant.generation;
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	fabric_pass();
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U,
	      "isolation: lease active in the mix",
	      fmt("state=%u underruns=%u", st.state, st.underruns));

	/* Stuck-odd seqlock: a transient publication miss. Since the
	 * grace fix the tick holds the previous valid line view and the
	 * slot keeps staging; only a persistently dead line ages out via
	 * the heartbeat. Asserted precisely in scenario_grace. */
	producer_publish_stuck_odd(AUDIO_FABRIC_SLOT_MAILBOX);
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U,
	      "isolation: stuck-odd line silences without starvation",
	      fmt("state=%u underruns=%u", st.state, st.underruns));
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
		RING_TEST_CAPACITY, 0U);
	fabric_pass();

	/* Foreign generation: ignored (silence), lease intact. */
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = generation + 1U;
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
		RING_TEST_CAPACITY, 0U);
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U,
	      "isolation: foreign-generation line ignored", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = generation;
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
		RING_TEST_CAPACITY, 0U);
	fabric_pass();

	/* Unknown flag bits: line rejected (silence), lease intact. */
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
		RING_TEST_CAPACITY, 0x80000000U);
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U,
	      "isolation: unknown flags rejected", "");
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
		RING_TEST_CAPACITY, 0U);
	/* Recovery: a well-formed line mixes again, and freshly queued
	 * periods are the saturating sum of both producers. */
	fabric_pass();
	{
		int mixed = 0;

		for (period = 0U; period < AUDIO_NUM_PERIODS; period++) {
			if (period_is_constant(period, MIXED_PCM))
				mixed = 1;
		}
		check(mixed, "isolation: recovered lease mixes again", "");
	}
	st = lease_state(AUDIO_FABRIC_SLOT_PUMP);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == pump_baseline,
	      "isolation: peer pump unaffected throughout",
	      fmt("underruns=%u baseline=%u", st.underruns,
	          pump_baseline));
	(void)audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		generation);
}


/* ---- C2. transient seqlock-miss grace (two-client drop fix) ---- */

static void scenario_grace(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	uint32_t generation;

	fabric_reset_state();
	g_dma_count = 0;
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "grace: acquire", "");
	generation = grant.generation;
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	fabric_pass();
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U,
	      "grace: lease active",
	      fmt("state=%u underruns=%u", st.state, st.underruns));
	/* One tick lands mid-publication (odd sequence): the grace path
	 * must hold the previous valid line view and stage real PCM --
	 * the exact condition behind the audible two-client dips. */
	producer_publish_stuck_odd(AUDIO_FABRIC_SLOT_MAILBOX);
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U,
	      "grace: transient miss keeps lease ACTIVE, no starvation",
	      fmt("state=%u underruns=%u", st.state, st.underruns));
	check(period_is_constant(0U, LEASE_PCM) ||
	      period_is_constant(1U, LEASE_PCM),
	      "grace: transient miss stages PCM, not silence", "");
	/* A fresh valid publication revalidates the line and playback
	 * continues uninterrupted. */
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
		RING_TEST_CAPACITY, 0U);
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U,
	      "grace: valid publication revalidates",
	      fmt("state=%u underruns=%u", st.state, st.underruns));
	check(period_is_constant(0U, LEASE_PCM) ||
	      period_is_constant(1U, LEASE_PCM),
	      "grace: playback continues after recovery", "");
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		generation) == AUDIO_FABRIC_LEASE_OK,
	      "grace: release", "");
}

/* ---- D. cursor-fault revocation ---- */

static void scenario_cursor_fault(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	struct SDKAudioRingFirmwareLine fw;
	uint32_t generation;
	uint32_t tick;

	fabric_reset_state();
	g_dma_count = 0;
	(void)pump_standby_start();
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "fault: acquire", "");
	generation = grant.generation;
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	/* Keep the heartbeat fresh while the lease earns credits. A lease
	 * joining a live mix never restarts the frontier, so the DMA has
	 * to walk up to the join-era fills before the first retirement
	 * credit lands -- eight passes covers the whole TX horizon. */
	for (tick = 0U; tick < 8U; tick++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		fabric_pass();
	}
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.consumed_bytes >= TICK_BYTES,
	      "fault: lease active with credits",
	      fmt("consumed=%llu",
	          (unsigned long long)st.consumed_bytes));
	/* Backward write: write below the credited cursor. */
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX, 0U, 0U);
	fabric_pass();
	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	check(be32(fw.generation) == generation &&
	      be32(fw.status) == SDK_AUDIO_RING_STATUS_FAULT_CURSOR,
	      "fault: backward write publishes FAULT_CURSOR under the "
	      "dying generation",
	      fmt("gen=%u status=%u", be32(fw.generation),
	          be32(fw.status)));
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_REVOKED &&
	      st.generation != generation,
	      "fault: slot REVOKED, generation invalidated",
	      fmt("state=%u gen=%u", st.state, st.generation));
	st = lease_state(AUDIO_FABRIC_SLOT_PUMP);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE,
	      "fault: peer pump unaffected", "");
	/* Re-acquire on the freed slot; over-capacity write faults too. */
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK &&
	      grant.generation > generation,
	      "fault: revoked slot re-acquirable at a higher generation",
	      "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
		grant.generation;
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
		(uint64_t)RING_TEST_CAPACITY + 2U * TICK_BYTES, 0U);
	fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_REVOKED,
	      "fault: write past capacity revokes", "");
	(void)audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation);
}

/* ---- E2. IDLE_PAUSED: no heartbeat timeout while PAUSED ---- */

static void scenario_idle_paused(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	struct SDKAudioRingFirmwareLine fw;
	uint32_t tick;
	uint32_t token;

	/* Without the flag a paused line with a constant token expires. */
	fabric_reset_state();
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "idle paused: plain acquire", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = grant.generation;
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX, 0U,
		SDK_AUDIO_RING_PRODUCER_FLAG_PAUSED);
	for (tick = 0U; tick < 8U; tick++)
		fabric_pass();
	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	check(be32(fw.status) == SDK_AUDIO_RING_STATUS_REVOKED_HEARTBEAT,
	      "idle paused: a plain paused lease still expires", "");

	/* With the flag a paused line is never aged. */
	memset(&g_producer[AUDIO_FABRIC_SLOT_MAILBOX], 0,
		sizeof(g_producer[AUDIO_FABRIC_SLOT_MAILBOX]));
	check(audio_fabric_ring_acquire(AUDIO_FABRIC_SLOT_MAILBOX,
		SDK_AUDIO_METER_IDENTITY_MEDIA, 128U, 0U,
		SDK_AUDIO_RING_ACQUIRE_FLAG_IDLE_PAUSED, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "idle paused: acquire", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = grant.generation;
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX, 0U,
		SDK_AUDIO_RING_PRODUCER_FLAG_PAUSED);
	for (tick = 0U; tick < 60U; tick++)
		fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.heartbeat_ms == 0U,
	      "idle paused: a paused lease survives 20 timeouts",
	      fmt("state=%u age=%u", st.state, st.heartbeat_ms));

	/* A torn line while paused does not age it either. */
	producer_publish_stuck_odd(AUDIO_FABRIC_SLOT_MAILBOX);
	for (tick = 0U; tick < 20U; tick++)
		fabric_pass();
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE,
	      "idle paused: a stuck line of a paused lease does not expire",
	      fmt("state=%u", st.state));

	/* Unpaused with a refreshing token: normal. Then the token stops and
	 * the timeout runs from the unpause. */
	token = g_producer[AUDIO_FABRIC_SLOT_MAILBOX].token;
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX, 0U, 0U);
	for (tick = 0U; tick < 2U; tick++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX, 0U, 0U);
		fabric_pass();
	}
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      g_producer[AUDIO_FABRIC_SLOT_MAILBOX].token > token,
	      "idle paused: unpaused with a heartbeat stays live", "");
	for (tick = 0U; tick < 8U; tick++)
		fabric_pass();
	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	check(be32(fw.status) == SDK_AUDIO_RING_STATUS_REVOKED_HEARTBEAT,
	      "idle paused: unpaused without a heartbeat expires", "");
}

/* ---- E. heartbeat expiry, refresh, and PAUSED ---- */

static void scenario_heartbeat(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	struct SDKAudioRingFirmwareLine fw;
	uint32_t generation;
	uint32_t tick;

	fabric_reset_state();
	g_dma_count = 0;
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "heartbeat: acquire", "");
	generation = grant.generation;
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	fabric_pass();
	/* Refreshing token: stays ACTIVE past the 3-tick timeout. */
	for (tick = 0U; tick < 6U; tick++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		fabric_pass();
	}
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE,
	      "heartbeat: refreshing token keeps the lease", "");
	/* Stale token: revoked after the timeout, reason published. */
	for (tick = 0U; tick < 4U; tick++)
		fabric_pass();
	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	check(be32(fw.status) ==
		      SDK_AUDIO_RING_STATUS_REVOKED_HEARTBEAT,
	      "heartbeat: expiry publishes REVOKED_HEARTBEAT", "");
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_REVOKED &&
	      st.heartbeat_ms >= 3U * (SDK_AUDIO_RING_PERIOD_US / 1000U),
	      "heartbeat: REVOKED with the measured age",
	      fmt("state=%u age=%u", st.state, st.heartbeat_ms));
	/* PAUSED: a refreshing token with the pause flag keeps the lease
	 * alive while contributing silence without underruns. */
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "heartbeat: re-acquire", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
		grant.generation;
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
		RING_TEST_CAPACITY,
		SDK_AUDIO_RING_PRODUCER_FLAG_PAUSED);
	fabric_pass();
	for (tick = 0U; tick < 4U; tick++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY,
			SDK_AUDIO_RING_PRODUCER_FLAG_PAUSED);
		fabric_pass();
	}
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U,
	      "heartbeat: PAUSED stays live, silent, unfaulted",
	      fmt("state=%u underruns=%u", st.state, st.underruns));
	(void)audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation);
}

/* Startup priming is a fill operation, not a 20-ms formatter period. An
 * attached but not-yet-live lease near its heartbeat deadline must therefore
 * retain both its lease and measured age. */
static void scenario_prime_preserves_lease_age(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state before;
	struct audio_fabric_slot_state after;

	fabric_reset_state();
	g_dma_count = 0U;
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "prime age: acquire frozen peer", "");
	/* Two real formatter periods age this unpublished lease to one tick short
	 * of the host harness timeout. */
	fabric_pass();
	fabric_pass();
	before = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	model_init(&g_model_b, 48000U, 2U, SDK_AUDIO_SAMPLE_FORMAT_S16LE);
	model_prefill_constant(&g_model_b, PUMP_PCM);
	(void)audio_fabric_producer_attach(AUDIO_FABRIC_SLOT_PUMP, &g_ops_b);
	audio_fabric_producer_rate_set(AUDIO_FABRIC_SLOT_PUMP, 48000U);
	audio_fabric_producer_restart(AUDIO_FABRIC_SLOT_PUMP);
	check(audio_fabric_producer_prime_and_go_live(
			AUDIO_FABRIC_SLOT_PUMP) != 0,
	      "prime age: initial PCM staged", "");
	after = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(after.state == AUDIO_FABRIC_SLOT_STATE_LEASED &&
	      after.heartbeat_ms == before.heartbeat_ms,
	      "prime age: frozen peer heartbeat unchanged",
	      fmt("before=%u after=%u", before.heartbeat_ms, after.heartbeat_ms));
	(void)audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation);
}

/* ---- E2. dead producer: unreadable line still revokes (PR #88) ---- */

static void scenario_dead_line(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	struct SDKAudioRingFirmwareLine fw;
	uint32_t generation;
	uint32_t tick;

	fabric_reset_state();
	g_dma_count = 0;
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "dead: acquire", "");
	generation = grant.generation;
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	fabric_pass();
	/* The producer dies mid-publication: the seqlock stays odd
	 * forever. The grace path must still age the heartbeat and revoke
	 * at the timeout -- a permanently unreadable line may not pin the
	 * slot until reset. */
	producer_publish_stuck_odd(AUDIO_FABRIC_SLOT_MAILBOX);
	for (tick = 0U; tick < 4U; tick++)
		fabric_pass();
	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	check(be32(fw.status) ==
		      SDK_AUDIO_RING_STATUS_REVOKED_HEARTBEAT,
	      "dead: stuck-odd line still publishes REVOKED_HEARTBEAT", "");
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_REVOKED,
	      "dead: slot REVOKED on the unreadable line",
	      fmt("state=%u", st.state));
	(void)audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		generation);
}

/* ---- F. release and the queued-period rebuild ---- */

static void run_rebuild_pass(uint8_t *pre_release, uint8_t *post_rebuild,
	uint8_t *final, int with_lease)
{
	struct audio_fabric_ring_grant grant;
	uint32_t generation = 0U;
	uint32_t tick;

	fabric_reset_state();
	g_dma_count = 0;
	(void)pump_standby_start();
	if (with_lease) {
		check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U,
			&grant) == AUDIO_FABRIC_LEASE_OK,
		      "rebuild: acquire", "");
		generation = grant.generation;
		g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
			generation;
		producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	}
	/* Passes 1-4: the lease mixes; pass 4 ends with a queued window
	 * of mixed periods. Pass 5 (first ISR after the release)
	 * rebuilds everything strictly ahead of the DMA position. */
	for (tick = 1U; tick <= 8U; tick++) {
		if (with_lease && tick <= 4U)
			producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
				RING_TEST_CAPACITY, 0U);
		fabric_pass();
		if (tick == 4U) {
			if (pre_release != NULL)
				memcpy(pre_release, g_fabric_tx,
					AUDIO_TX_BUFFER_SIZE);
			if (with_lease) {
				check(audio_fabric_ring_release(
					AUDIO_FABRIC_SLOT_MAILBOX,
					generation) ==
					AUDIO_FABRIC_LEASE_OK,
					"rebuild: mid-mix release", "");
			}
		}
		if (tick == 5U && post_rebuild != NULL)
			memcpy(post_rebuild, g_fabric_tx,
				AUDIO_TX_BUFFER_SIZE);
	}
	memcpy(final, g_fabric_tx, AUDIO_TX_BUFFER_SIZE);
}

static int snapshot_period_is_constant(const uint8_t *snap,
	uint32_t index, int16_t value)
{
	const int16_t *p = (const int16_t *)(snap + index * TICK_BYTES);
	uint32_t i;

	for (i = 0U; i < TICK_BYTES / 2U; i++) {
		if (p[i] != value)
			return 0;
	}
	return 1;
}

static void scenario_rebuild(void)
{
	static uint8_t pump_final[AUDIO_TX_BUFFER_SIZE];
	static uint8_t mixed_pre[AUDIO_TX_BUFFER_SIZE];
	static uint8_t mixed_post[AUDIO_TX_BUFFER_SIZE];
	static uint8_t mixed_final[AUDIO_TX_BUFFER_SIZE];
	struct audio_fabric_slot_state st;
	uint32_t period;
	int mixed_seen = 0;

	run_rebuild_pass(NULL, NULL, pump_final, 0);
	run_rebuild_pass(mixed_pre, mixed_post, mixed_final, 1);
	/* Pre-release: the mixed timeline really carries queued mixed
	 * periods ahead of the DMA position. */
	for (period = 0U; period < AUDIO_NUM_PERIODS; period++) {
		if (snapshot_period_is_constant(mixed_pre, period,
				MIXED_PCM))
			mixed_seen = 1;
	}
	check(mixed_seen,
	      "rebuild: mixed timeline carried lease audio", "");
	/* One pass after the release: pass 5 has the DMA entering period 5;
	 * the rebuild window is everything strictly ahead of it
	 * (6, 7, 0, 1, ...). Queued periods must be rebuilt pump-only,
	 * while period 5, the period being entered, may still carry the
	 * lease's audio. Periods behind the DMA position keep their
	 * played-out content until refilled; they are not the queue. */
	check(snapshot_period_is_constant(mixed_pre, 7U, MIXED_PCM),
	      "rebuild: period 7 was queued mixed before the release", "");
	check(snapshot_period_is_constant(mixed_post, 7U, PUMP_PCM) &&
	      snapshot_period_is_constant(mixed_post, 0U, PUMP_PCM) &&
	      snapshot_period_is_constant(mixed_post, 1U, PUMP_PCM),
	      "rebuild: queued periods rebuilt pump-only", "");
	check(snapshot_period_is_constant(mixed_post, 5U, MIXED_PCM) ||
	      snapshot_period_is_constant(mixed_post, 5U, PUMP_PCM),
	      "rebuild: entered period is the only allowed residual", "");
	/* The timelines converge: the final mixed ring is byte-identical
	 * to the pump-only one (no lease audio anywhere at the end). */
	check(memcmp(mixed_final, pump_final, AUDIO_TX_BUFFER_SIZE) == 0,
	      "rebuild: final ring converges to pump-only", "");
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_FREE,
	      "rebuild: released slot is FREE", "");
	/* Release is retry-safe: stale and garbage generations on a free
	 * slot complete OK without touching anything. */
	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		0U) == AUDIO_FABRIC_LEASE_OK &&
	      audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		0xfffffffeU) == AUDIO_FABRIC_LEASE_OK,
	      "rebuild: release retry-safe on a free slot", "");
}

/* ---- G. warm reset ---- */

static void scenario_warm_reset(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	uint32_t i;
	int pcm_zeroed = 1;
	int control_zeroed = 1;

	fabric_reset_state();
	g_dma_count = 0;
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "reset: acquire", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
		grant.generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	fabric_pass();
	fabric_reset_state();
	for (i = 0U; i < RING_TEST_CAPACITY; i++) {
		if (g_ring_pcm_a[i] != 0U)
			pcm_zeroed = 0;
	}
	for (i = 0U; i < SDK_AUDIO_RING_CONTROL_SIZE; i++) {
		if (g_ring_control_a[i] != 0U)
			control_zeroed = 0;
	}
	check(pcm_zeroed && control_zeroed,
	      "reset: grant and control block zeroed", "");
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_FREE &&
	      st.heartbeat_ms == SDK_AUDIO_RING_HEARTBEAT_UNKNOWN,
	      "reset: slot FREE, heartbeat UNKNOWN",
	      fmt("state=%u age=%u", st.state, st.heartbeat_ms));
	/* Fresh generations always sit above pre-reset ones, so a stale
	 * pre-reset grant can never validate again. */
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK && grant.generation > 1U,
	      "reset: fresh generation above the pre-reset one",
	      fmt("gen=%u", grant.generation));
	(void)audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation);
}

/* ---- H. cache fidelity (recording mock) ---- */

static void scenario_cache_fidelity(void)
{
	struct audio_fabric_ring_grant grant;
	uintptr_t producer_adr = (uintptr_t)g_ring_control_a;
	uintptr_t firmware_adr = (uintptr_t)(g_ring_control_a +
		SDK_AUDIO_RING_CONTROL_LINE_SIZE);
	int producer_invalidated = 0;
	int firmware_flushed = 0;
	unsigned i;
	int kind;
	uintptr_t adr;
	unsigned long len;

	fabric_reset_state();
	g_dma_count = 0;
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "cache: acquire", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
		grant.generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	xil_cache_mock_reset();
	xil_cache_mock_set_enabled(1);
	fabric_pass();
	fabric_pass();
	fabric_pass();
	xil_cache_mock_set_enabled(0);
	for (i = 0U; xil_cache_mock_op(i, &kind, &adr, &len); i++) {
		if (kind == XIL_CACHE_MOP_INVALIDATE &&
		    adr >= producer_adr &&
		    adr < producer_adr +
			    SDK_AUDIO_RING_CONTROL_LINE_SIZE)
			producer_invalidated = 1;
		if (kind == XIL_CACHE_MOP_FLUSH &&
		    adr >= firmware_adr &&
		    adr < firmware_adr +
			    SDK_AUDIO_RING_CONTROL_LINE_SIZE)
			firmware_flushed = 1;
	}
	check(producer_invalidated,
	      "cache: producer-line read invalidates the line", "");
	check(firmware_flushed,
	      "cache: credit publication flushes the fw line", "");
}

/* AHI worker pace: one 3528-byte source period per 20 ms tick, paused
 * until two periods are outstanding, on the real 16*3840 ring (3528
 * does not divide that capacity). The poll runs once per tick, which
 * is a healthy main loop. */
static void ahi_paced_run(uint32_t ticks, uint32_t poll_every,
	uint32_t poll_until,
	uint32_t *underruns, uint32_t *nonzero, uint32_t *state)
{
	struct audio_fabric_ring_grant grant;
	struct SDKAudioRingFirmwareLine fw;
	struct audio_fabric_slot_state st;
	uint8_t *ring = g_ring_pcm_a;
	const uint32_t src_period = 3528U;
	uint64_t write = 0U;
	uint32_t tick;

	*underruns = 0U;
	*nonzero = 0U;
	*state = 0U;
	fabric_reset_state();
	if (acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U, 44100U,
	                       &grant) != AUDIO_FABRIC_LEASE_OK)
		return;
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = grant.generation;
	for (tick = 0U; tick < ticks; tick++) {
		uint64_t consumed = 0U;
		uint32_t flags = 0U;
		uint32_t i;

		firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
		if (be32(fw.generation) == grant.generation &&
		    be32(fw.status) == SDK_AUDIO_RING_STATUS_OK)
			consumed = ((uint64_t)be32(fw.consumed_cursor_hi) << 32) |
				be32(fw.consumed_cursor_lo);
		if (write >= consumed &&
		    write - consumed + src_period <= RING_TEST_CAPACITY) {
			uint32_t offset = (uint32_t)(write % RING_TEST_CAPACITY);

			for (i = 0U; i < src_period; i += 2U) {
				uint32_t at = (offset + i) % RING_TEST_CAPACITY;

				ring[at] = 0xa0U;
				ring[(at + 1U) % RING_TEST_CAPACITY] = 0x0fU;
			}
			write += src_period;
		}
		if (write < consumed + 2U * src_period)
			flags = SDK_AUDIO_RING_PRODUCER_FLAG_PAUSED;
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX, write, flags);
		if ((poll_until == 0U || tick < poll_until) &&
		    poll_every != 0U && (tick % poll_every) == 0U)
			audio_fabric_lease_poll();
		fabric_pass();
	}
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	*underruns = st.underruns;
	*state = st.state;
	*nonzero = count_nonzero_periods(g_fabric_tx);
}

static void scenario_ahi_paced(void)
{
	struct audio_fabric_slot_state st;
	uint32_t underruns;
	uint32_t nonzero;
	uint32_t state;

	ahi_paced_run(40U, 1U, 0U, &underruns, &nonzero, &state);
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      underruns == 0U &&
	      st.consumed_bytes >= 8U * 3528U &&
	      (st.consumed_bytes % 3528U) == 0U,
	      "ahi pace: 44.1 kHz one-period publishes stay continuous",
	      fmt("state=%u underruns=%u consumed=%llu", state, underruns,
	          (unsigned long long)st.consumed_bytes));
	(void)nonzero;

	/* After the frontier is primed, the main loop stops polling for
	 * 16 ticks (320 ms). The ISR must stage the published source
	 * itself; otherwise the DMA plays silence for the rest of the run. */
	ahi_paced_run(36U, 1U, 20U, &underruns, &nonzero, &state);
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      underruns == 0U &&
	      st.consumed_bytes >= 20U * 3528U &&
	      (st.consumed_bytes % 3528U) == 0U,
	      "ahi pace: a stalled main-loop poll does not drop playback",
	      fmt("state=%u underruns=%u consumed=%llu", state, underruns,
	          (unsigned long long)st.consumed_bytes));

	/* First valid publication is PAUSED and already has PCM. ACTIVE
	 * must be recorded so a client waiting on that state can unpause;
	 * the DMA must still stay dark until the prerolls are met. */
	fabric_reset_state();
	{
		struct audio_fabric_ring_grant grant;

		check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U,
		                         44100U, &grant) ==
		          AUDIO_FABRIC_LEASE_OK,
		      "paused-with-pcm: acquire", "");
		g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
			grant.generation;
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX, 3528U,
			SDK_AUDIO_RING_PRODUCER_FLAG_PAUSED);
		audio_fabric_lease_poll();
		fabric_pass();
		st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
		check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
		      st.underruns == 0U && st.consumed_bytes == 0U,
		      "paused-with-pcm: first paused publication records ACTIVE",
		      fmt("state=%u underruns=%u consumed=%llu", st.state,
		          st.underruns,
		          (unsigned long long)st.consumed_bytes));
	}
}

/* ---- I. voice slot: firmware-owned, never leased ---- */

#define VOICE_PCM 1000                       /* constant voice source */
#define VOICE_MIXED_PCM (MIXED_PCM + VOICE_PCM)

/* Attach a constant 48-kHz stereo producer on the voice slot the way a
 * firmware engine joining a live mix does (no frontier re-arm). */
static void voice_attach_live(int16_t value)
{
	model_init(&g_model_c, 48000U, 2U, SDK_AUDIO_SAMPLE_FORMAT_S16LE);
	model_prefill_constant(&g_model_c, value);
	check(audio_fabric_producer_attach(AUDIO_FABRIC_SLOT_VOICE,
		&g_ops_c) == 1, "voice: attach", "");
	audio_fabric_producer_go_live(AUDIO_FABRIC_SLOT_VOICE);
}

/* Constant producers never run dry: keep runway ahead of the staging
 * cursor (the ring holds one constant, so any window is valid). */
static void source_topup(struct src_model *m)
{
	m->produced = m->staged + 2ULL * MODEL_RING_BYTES;
}

static uint32_t count_constant_periods(const uint8_t *snap, int16_t value)
{
	uint32_t count = 0U;
	uint32_t period;

	for (period = 0U; period < AUDIO_NUM_PERIODS; period++) {
		if (snapshot_period_is_constant(snap, period, value))
			count++;
	}
	return count;
}

/* Detaching the voice producer while a lease plays leaves the lease
 * untouched: every TX period the compositor writes after the detach is
 * exactly pump + lease, the lease stays ACTIVE and keeps being
 * credited, and no peer counts an underrun. */
static void scenario_voice_detach_keeps_lease(void)
{
	static uint8_t before[AUDIO_TX_BUFFER_SIZE];
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_slot_state st;
	uint32_t pump_baseline;
	uint64_t credited;
	uint32_t tick;
	uint32_t period;

	fabric_reset_state();
	g_dma_count = 0;
	pump_baseline = pump_standby_start();
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "voice detach: lease acquire", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = grant.generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	for (tick = 0U; tick < 2U; tick++) {
		source_topup(&g_model_b);
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		fabric_pass();
	}
	voice_attach_live(VOICE_PCM);
	for (tick = 0U; tick < 3U; tick++) {
		source_topup(&g_model_b);
		source_topup(&g_model_c);
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		fabric_pass();
	}
	check(count_constant_periods(g_fabric_tx, VOICE_MIXED_PCM) != 0U,
	      "voice detach: voice mixed with pump and lease before detach",
	      fmt("voice periods=%u",
	          count_constant_periods(g_fabric_tx, VOICE_MIXED_PCM)));
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE,
	      "voice detach: lease ACTIVE before detach",
	      fmt("state=%u", st.state));
	credited = st.consumed_bytes;
	memcpy(before, g_fabric_tx, sizeof(before));

	audio_fabric_producer_detach(AUDIO_FABRIC_SLOT_VOICE);
	for (tick = 0U; tick < AUDIO_NUM_PERIODS; tick++) {
		uint32_t changed = 0U;
		uint32_t wrong = 0U;

		source_topup(&g_model_b);
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		fabric_pass();
		for (period = 0U; period < AUDIO_NUM_PERIODS; period++) {
			if (memcmp(before + period * TICK_BYTES,
				   g_fabric_tx + period * TICK_BYTES,
				   TICK_BYTES) == 0)
				continue;
			changed++;
			if (!period_is_constant(period, MIXED_PCM))
				wrong++;
		}
		check(wrong == 0U,
		      "voice detach: next written period is pump + lease only",
		      fmt("pass=%u changed=%u not-pump+lease=%u", tick,
		          changed, wrong));
		memcpy(before, g_fabric_tx, sizeof(before));
	}
	check(count_constant_periods(g_fabric_tx, MIXED_PCM) ==
	      AUDIO_NUM_PERIODS,
	      "voice detach: ring settles to pump + lease",
	      fmt("mixed periods=%u",
	          count_constant_periods(g_fabric_tx, MIXED_PCM)));
	st = lease_state(AUDIO_FABRIC_SLOT_MAILBOX);
	check(st.state == AUDIO_FABRIC_SLOT_STATE_ACTIVE &&
	      st.underruns == 0U && st.consumed_bytes > credited,
	      "voice detach: lease stays ACTIVE and credited",
	      fmt("state=%u underruns=%u credited %llu -> %llu", st.state,
	          st.underruns, (unsigned long long)credited,
	          (unsigned long long)st.consumed_bytes));
	check(lease_state(AUDIO_FABRIC_SLOT_PUMP).underruns ==
	      pump_baseline,
	      "voice detach: pump unaffected", "");
}

/* Neither an acquire, a release nor a state read reaches the voice
 * slot, with or without a producer attached to it; the grant keeps
 * its two lease slots, and the voice producer takes no converter from
 * the two-converter admission budget. */
static void scenario_voice_slot_hidden(void)
{
	struct audio_fabric_ring_grant grant;
	struct audio_fabric_ring_grant second;
	struct audio_fabric_ring_grant third;
	struct audio_fabric_slot_state st;
	int pass;

	for (pass = 0; pass < 2; pass++) {
		fabric_reset_state();
		g_dma_count = 0;
		if (pass == 1)
			voice_attach_live(VOICE_PCM);
		check(acquire_lease(AUDIO_FABRIC_SLOT_VOICE, 128U, &grant) ==
		      AUDIO_FABRIC_LEASE_EBAD_SLOT,
		      "voice hidden: acquire never grants the voice slot",
		      fmt("voice producer attached=%d", pass));
		check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_VOICE,
			1U) == AUDIO_FABRIC_LEASE_EBAD_SLOT,
		      "voice hidden: release rejects the voice slot",
		      fmt("voice producer attached=%d", pass));
		memset(&st, 0xA5, sizeof(st));
		check(audio_fabric_slot_state(AUDIO_FABRIC_SLOT_VOICE,
			SDK_AUDIO_METER_IDENTITY_SDK_STREAM, 0, &st) == 0,
		      "voice hidden: state get rejects the voice slot",
		      fmt("voice producer attached=%d", pass));
		check(acquire_lease_rate(AUDIO_FABRIC_SLOT_MAILBOX, 128U,
			44100U, &grant) == AUDIO_FABRIC_LEASE_OK &&
		      grant.slot_count == 2U,
		      "voice hidden: first lease granted, two lease slots",
		      fmt("slot_count=%u", grant.slot_count));
		check(acquire_lease_rate(AUDIO_FABRIC_SLOT_RESERVED, 128U,
			44100U, &second) == AUDIO_FABRIC_LEASE_OK,
		      "voice hidden: voice producer is not a converter",
		      fmt("voice producer attached=%d", pass));
		check(acquire_lease(AUDIO_FABRIC_SLOT_VOICE, 128U, &third) ==
		      AUDIO_FABRIC_LEASE_EBAD_SLOT,
		      "voice hidden: no third grant with both leases held",
		      fmt("voice producer attached=%d", pass));
		fabric_pass();
		check(audio_fabric_slot_state(AUDIO_FABRIC_SLOT_VOICE,
			SDK_AUDIO_METER_IDENTITY_SDK_STREAM, 0, &st) == 0 &&
		      audio_fabric_slot_state(AUDIO_FABRIC_SLOT_MAILBOX,
			SDK_AUDIO_METER_IDENTITY_SDK_STREAM, 0, &st) == 1 &&
		      st.generation == grant.generation,
		      "voice hidden: lease state reads unaffected",
		      fmt("voice producer attached=%d", pass));
	}
}

/* ---- K. fill-ahead control ---- */

/*
 * A source that never starves: a 16-period ring of the deterministic PCM
 * stream, topped up to eight periods ahead of the staged cursor (the
 * eight periods behind it stay intact for any queued-period replay). The
 * same stream feeds every fill-ahead, so what the DMA reaches period by
 * period must not depend on how far ahead the compositor runs.
 */
#define FA_RING_BYTES (16U * TICK_BYTES)
#define FA_TICKS 200U

static struct {
	uint8_t ring[FA_RING_BYTES];
	uint64_t produced;
	uint64_t staged;
	uint32_t rate;
	uint32_t underruns;
	/* Session-style retirement (sdk_media_session_audio_retire): the
	 * bytes the DMA retired, and the retirements the session rejects. */
	uint64_t retired;
	uint32_t retire_rejected;
	int done;
} g_fa;

static int fa_snapshot(struct audio_fabric_source *s)
{
	memset(s, 0, sizeof(*s));
	s->ring = g_fa.ring;
	s->capacity = FA_RING_BYTES;
	s->produced_bytes = g_fa.produced;
	s->staged_bytes = g_fa.staged;
	s->sample_rate = g_fa.rate;
	s->channels = 2U;
	s->sample_format = SDK_AUDIO_SAMPLE_FORMAT_S16LE;
	s->coherent = 1U;
	s->done = (uint8_t)g_fa.done;
	return 1;
}

static int fa_stage(uint32_t bytes)
{
	if (bytes > g_fa.produced - g_fa.staged)
		return 0;
	g_fa.staged += bytes;
	return 1;
}

static void fa_retire(uint32_t bytes)
{
	if (bytes > g_fa.staged - g_fa.retired) {
		g_fa.retire_rejected++;
		return;
	}
	g_fa.retired += bytes;
}

static void fa_underrun(void)
{
	g_fa.underruns++;
}

static const struct audio_fabric_producer_ops g_ops_fa = {
	.snapshot = fa_snapshot,
	.stage = fa_stage,
	.retire = fa_retire,
	.underrun = fa_underrun,
};

enum fa_kind {
	FA_PUMP48,
	FA_PUMP44,
	FA_LEASE,
};

static enum fa_kind g_fa_kind;
static uint64_t g_fa_lease_written;
static uint64_t g_fa_seq[FA_TICKS];
static uint32_t g_fa_tick;

static uint64_t fa_period_hash(uint32_t index)
{
	const uint8_t *p = g_fabric_tx + (index % AUDIO_NUM_PERIODS) *
		TICK_BYTES;
	uint64_t h = 1469598103934665603ULL;
	uint32_t i;

	for (i = 0U; i < TICK_BYTES; i++) {
		h ^= p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

/* Keep the pump source eight periods ahead of its staged cursor. */
static void fa_topup(void)
{
	while (g_fa.produced < g_fa.staged + FA_RING_BYTES - 8U * TICK_BYTES) {
		pcm_byte(&g_fa.ring[g_fa.produced % FA_RING_BYTES],
			g_fa.produced, 0);
		g_fa.produced++;
	}
}

/* End the stream on a period boundary: the last published period is whole,
 * and the source reports its end. */
static void fa_finish(void)
{
	while (g_fa.produced % TICK_BYTES != 0U) {
		pcm_byte(&g_fa.ring[g_fa.produced % FA_RING_BYTES],
			g_fa.produced, 0);
		g_fa.produced++;
	}
	g_fa.done = 1;
}

/* Keep the lease ring eight periods ahead of what the firmware credited,
 * and publish (a fresh heartbeat token with every publication). */
static void fa_lease_topup(void)
{
	struct SDKAudioRingFirmwareLine fw;
	uint64_t consumed = 0U;

	firmware_snapshot(AUDIO_FABRIC_SLOT_MAILBOX, &fw);
	if (be32(fw.status) == SDK_AUDIO_RING_STATUS_OK)
		consumed = ((uint64_t)be32(fw.consumed_cursor_hi) << 32) |
			be32(fw.consumed_cursor_lo);
	while (g_fa_lease_written < consumed + RING_TEST_CAPACITY -
	       8U * TICK_BYTES) {
		pcm_byte(&g_ring_pcm_a[g_fa_lease_written %
			RING_TEST_CAPACITY], g_fa_lease_written, 0);
		g_fa_lease_written++;
	}
	producer_publish(AUDIO_FABRIC_SLOT_MAILBOX, g_fa_lease_written, 0U);
}

/* A fresh world with one producer of the given kind at fill-ahead
 * `periods` (0 is the default), the DMA parked on period 3. */
static void fa_start(enum fa_kind kind, uint32_t periods)
{
	struct audio_fabric_ring_grant grant;

	fabric_reset_state();
	audio_fabric_fill_ahead_set(periods);
	g_dma_count = 3U * TICK_BYTES;
	g_fa_kind = kind;
	g_fa_tick = 0U;
	g_fa_lease_written = 0U;
	memset(&g_fa, 0, sizeof(g_fa));
	g_fa.rate = kind == FA_PUMP44 ? 44100U : 48000U;
	if (kind == FA_LEASE) {
		check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
		      AUDIO_FABRIC_LEASE_OK, "fill-ahead: acquire lease", "");
		g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation =
			grant.generation;
		fa_lease_topup();
		return;
	}
	fa_topup();
	(void)audio_fabric_producer_attach(AUDIO_FABRIC_SLOT_PUMP,
		&g_ops_fa);
	audio_fabric_producer_rate_set(AUDIO_FABRIC_SLOT_PUMP, g_fa.rate);
	audio_fabric_producer_restart(AUDIO_FABRIC_SLOT_PUMP);
	audio_fabric_producer_go_live(AUDIO_FABRIC_SLOT_PUMP);
}

/* One main-loop period: the source is topped up, the DMA moves one
 * period, the content of the period it reaches is recorded, the ISR
 * runs. */
static void fa_step(void)
{
	if (g_fa_kind == FA_LEASE) {
		fa_lease_topup();
		audio_fabric_lease_poll();
	} else {
		fa_topup();
	}
	dma_tick(1);
	if (g_fa_tick < FA_TICKS)
		g_fa_seq[g_fa_tick++] = fa_period_hash(
			g_dma_count / TICK_BYTES);
	audio_fabric_isr();
}

static void fa_run(uint32_t ticks)
{
	while (ticks-- != 0U)
		fa_step();
}

/* Periods the compositor is ahead of the DMA, in the output clock's
 * frames (960 per period). */
static uint32_t fa_lead_frames(void)
{
	uint64_t lead = 0U;

	audio_fabric_output_clock(NULL, &lead, NULL);
	return (uint32_t)lead;
}

static uint32_t fa_underruns(void)
{
	if (g_fa_kind == FA_LEASE)
		return lease_state(AUDIO_FABRIC_SLOT_MAILBOX).underruns;
	return g_fa.underruns;
}

static int fa_same_sequence(const uint64_t *a, const uint64_t *b,
	uint32_t count)
{
	return memcmp(a, b, count * sizeof(a[0])) == 0;
}

static const char *fa_name(enum fa_kind kind)
{
	return kind == FA_PUMP48 ? "pump 48 kHz" :
	       kind == FA_PUMP44 ? "converting pump" : "bypass lease";
}

/* Play-order parity: the periods the DMA reaches at fill-ahead 2, 3 and 4
 * equal the default's, sample for sample, over 200 ticks (25 turns of the
 * ring), with the same underrun count. */
static void scenario_fill_ahead_order(void)
{
	static uint64_t reference[FA_TICKS];
	uint32_t reference_underruns;
	enum fa_kind kind;
	uint32_t periods;

	for (kind = FA_PUMP48; kind <= FA_LEASE; kind++) {
		fa_start(kind, 0U);
		fa_run(FA_TICKS);
		memcpy(reference, g_fa_seq, sizeof(reference));
		reference_underruns = fa_underruns();
		check(g_fa.staged != 0U || kind == FA_LEASE,
		      "fill-ahead order: the reference run staged source",
		      fa_name(kind));
		for (periods = 2U; periods <= 4U; periods++) {
			fa_start(kind, periods);
			fa_run(FA_TICKS);
			check(fa_same_sequence(reference, g_fa_seq, FA_TICKS),
			      "fill-ahead order: same periods as the default",
			      fmt("%s at %u periods", fa_name(kind), periods));
			check(fa_underruns() == reference_underruns,
			      "fill-ahead order: same underrun count",
			      fmt("%s at %u periods: %u vs %u", fa_name(kind),
			      periods, fa_underruns(), reference_underruns));
		}
	}
}

/* Lowering 6 to 2 mid-stream drains the frontier one period per tick: no
 * rebase, no underrun, nothing skipped or repeated. */
static void scenario_fill_ahead_lower(void)
{
	static uint64_t reference[FA_TICKS];
	static const uint32_t expect[] = { 5U, 4U, 3U, 2U, 2U, 2U };
	enum fa_kind kind;
	uint32_t i;

	for (kind = FA_PUMP48; kind <= FA_LEASE; kind++) {
		uint32_t before;
		int steps_ok = 1;

		fa_start(kind, 0U);
		fa_run(FA_TICKS);
		memcpy(reference, g_fa_seq, sizeof(reference));

		fa_start(kind, 0U);
		fa_run(40U);
		check(fa_lead_frames() == 6U * 960U,
		      "fill-ahead lower: the default holds six periods",
		      fmt("%s: lead=%u", fa_name(kind), fa_lead_frames()));
		before = fa_underruns();
		audio_fabric_fill_ahead_set(2U);
		for (i = 0U; i < sizeof(expect) / sizeof(expect[0]); i++) {
			fa_step();
			if (fa_lead_frames() != expect[i] * 960U)
				steps_ok = 0;
		}
		check(steps_ok,
		      "fill-ahead lower: the frontier falls one period per tick",
		      fmt("%s: lead=%u", fa_name(kind), fa_lead_frames()));
		fa_run(FA_TICKS - 46U);
		check(fa_underruns() == before,
		      "fill-ahead lower: no rebase and no underrun",
		      fmt("%s: %u -> %u", fa_name(kind), before,
		      fa_underruns()));
		check(fa_same_sequence(reference, g_fa_seq, FA_TICKS),
		      "fill-ahead lower: the played sequence is unchanged",
		      fa_name(kind));
	}
}

/* Raising 2 to the default grows the frontier by exactly one period per
 * tick (a tick fills one extra period at most), and nothing is skipped or
 * repeated. */
static void scenario_fill_ahead_raise(void)
{
	static uint64_t reference[FA_TICKS];
	static const uint32_t expect[] = { 3U, 4U, 5U, 6U, 6U, 6U };
	enum fa_kind kind;
	uint32_t i;

	for (kind = FA_PUMP48; kind <= FA_LEASE; kind++) {
		uint32_t before;
		int steps_ok = 1;

		fa_start(kind, 0U);
		fa_run(FA_TICKS);
		memcpy(reference, g_fa_seq, sizeof(reference));

		fa_start(kind, 2U);
		fa_run(40U);
		check(fa_lead_frames() == 2U * 960U,
		      "fill-ahead raise: the short fill-ahead holds two periods",
		      fmt("%s: lead=%u", fa_name(kind), fa_lead_frames()));
		before = fa_underruns();
		audio_fabric_fill_ahead_set(0U);
		for (i = 0U; i < sizeof(expect) / sizeof(expect[0]); i++) {
			fa_step();
			if (fa_lead_frames() != expect[i] * 960U)
				steps_ok = 0;
		}
		check(steps_ok,
		      "fill-ahead raise: the frontier grows one period per tick",
		      fmt("%s: lead=%u", fa_name(kind), fa_lead_frames()));
		fa_run(FA_TICKS - 46U);
		check(fa_underruns() == before,
		      "fill-ahead raise: no underrun while ramping",
		      fmt("%s: %u -> %u", fa_name(kind), before,
		      fa_underruns()));
		check(fa_same_sequence(reference, g_fa_seq, FA_TICKS),
		      "fill-ahead raise: the played sequence is unchanged",
		      fa_name(kind));
	}
}

/*
 * ISR lateness. After an ISR the frontier is `periods` ahead of the DMA, so
 * an ISR that finds the DMA `periods` ahead has reached an unfilled period:
 * the tolerated delay is periods - 2 extra periods, one more rebases and
 * counts one played underrun.
 */
static void scenario_fill_ahead_lateness(void)
{
	static const uint32_t table[] = { 2U, 3U, 4U, 6U };
	uint32_t t;

	for (t = 0U; t < sizeof(table) / sizeof(table[0]); t++) {
		uint32_t periods = table[t];
		uint32_t before;

		fa_start(FA_PUMP48, periods == 6U ? 0U : periods);
		fa_run(30U);
		before = fa_underruns();
		if (periods > 2U)
			dma_tick(periods - 2U);
		fa_step();
		check(fa_underruns() == before,
		      "fill-ahead lateness: the tolerated delay costs nothing",
		      fmt("%u periods: %u extra periods, %u -> %u", periods,
		      periods - 2U, before, fa_underruns()));

		fa_start(FA_PUMP48, periods == 6U ? 0U : periods);
		fa_run(30U);
		before = fa_underruns();
		dma_tick(periods - 1U);
		fa_step();
		check(fa_underruns() == before + 1U,
		      "fill-ahead lateness: one period more rebases and counts one",
		      fmt("%u periods: %u extra periods, %u -> %u", periods,
		      periods - 1U, before, fa_underruns()));
		fa_run(20U);
		check(fa_underruns() == before + 1U,
		      "fill-ahead lateness: playback recovers",
		      fmt("%u periods: %u", periods, fa_underruns()));
	}
}

/* A fabric reset restores the default whatever was requested. */
static void scenario_fill_ahead_reset(void)
{
	fa_start(FA_PUMP48, 2U);
	fa_run(20U);
	check(audio_fabric_fill_ahead_get() == 2U &&
	      fa_lead_frames() == 2U * 960U,
	      "fill-ahead reset: the request holds before the reset",
	      fmt("get=%u lead=%u", audio_fabric_fill_ahead_get(),
	      fa_lead_frames()));
	fabric_reset_state();
	check(audio_fabric_fill_ahead_get() ==
	      AUDIO_FABRIC_FILL_AHEAD_DEFAULT_PERIODS,
	      "fill-ahead reset: a warm reset restores the default",
	      fmt("get=%u", audio_fabric_fill_ahead_get()));
	audio_fabric_fill_ahead_set(1U);
	check(audio_fabric_fill_ahead_get() ==
	      AUDIO_FABRIC_FILL_AHEAD_MIN_PERIODS,
	      "fill-ahead reset: requests clamp to two periods", "");
	audio_fabric_fill_ahead_set(9U);
	check(audio_fabric_fill_ahead_get() ==
	      AUDIO_FABRIC_FILL_AHEAD_DEFAULT_PERIODS,
	      "fill-ahead reset: and to six", "");
	audio_fabric_fill_ahead_set(0U);
	check(audio_fabric_fill_ahead_get() ==
	      AUDIO_FABRIC_FILL_AHEAD_DEFAULT_PERIODS,
	      "fill-ahead reset: zero is the default", "");

	/* An idle fabric restarts at the default: the effective value does
	 * not ramp up from a lowered one on the next start. */
	fa_start(FA_PUMP48, 2U);
	fa_run(10U);
	audio_fabric_fill_ahead_set(0U);
	audio_fabric_producer_detach(AUDIO_FABRIC_SLOT_PUMP);
	fa_start(FA_PUMP48, 0U);
	fa_run(1U);
	check(fa_lead_frames() >= 5U * 960U,
	      "fill-ahead reset: an idle fabric restarts at the default",
	      fmt("lead=%u", fa_lead_frames()));
}

/*
 * Two producers at fill-ahead 2: a constant pump and a constant lease.
 * Every period the DMA reaches is the saturating sum, and after the lease
 * is released the queued period is rebuilt pump-only.
 */
static void scenario_fill_ahead_mix(void)
{
	struct audio_fabric_ring_grant grant;
	uint32_t tick;
	int mixed_ok = 1;
	int pump_only_ok = 1;
	uint32_t first_bad = 0U;
	uint32_t pos;

	fabric_reset_state();
	audio_fabric_fill_ahead_set(2U);
	g_dma_count = 0;
	(void)pump_standby_start();
	check(acquire_lease(AUDIO_FABRIC_SLOT_MAILBOX, 128U, &grant) ==
	      AUDIO_FABRIC_LEASE_OK, "fill-ahead mix: acquire", "");
	g_producer[AUDIO_FABRIC_SLOT_MAILBOX].generation = grant.generation;
	producer_fill(AUDIO_FABRIC_SLOT_MAILBOX, LEASE_PCM);
	for (tick = 0U; tick < 8U; tick++) {
		producer_publish(AUDIO_FABRIC_SLOT_MAILBOX,
			RING_TEST_CAPACITY, 0U);
		audio_fabric_lease_poll();
		dma_tick(1);
		if (tick >= 4U &&
		    !period_is_constant((g_dma_count / TICK_BYTES) %
		    AUDIO_NUM_PERIODS, MIXED_PCM))
			mixed_ok = 0;
		audio_fabric_isr();
	}
	check(mixed_ok, "fill-ahead mix: played periods are the saturating sum",
	      "");
	check(fa_lead_frames() == 2U * 960U,
	      "fill-ahead mix: the frontier holds two periods",
	      fmt("lead=%u", fa_lead_frames()));

	check(audio_fabric_ring_release(AUDIO_FABRIC_SLOT_MAILBOX,
		grant.generation) == AUDIO_FABRIC_LEASE_OK,
	      "fill-ahead mix: release", "");
	dma_tick(1);
	audio_fabric_isr();
	pos = (g_dma_count / TICK_BYTES) % AUDIO_NUM_PERIODS;
	/* Only the period being entered may still carry the lease; the one
	 * queued behind it was rebuilt from the pump alone. */
	if (!period_is_constant((pos + 1U) % AUDIO_NUM_PERIODS, PUMP_PCM)) {
		pump_only_ok = 0;
		first_bad = 100U;
	}
	/* The constant pump source runs 17 periods; stay inside it. */
	for (tick = 0U; tick < 3U; tick++) {
		dma_tick(1);
		audio_fabric_isr();
		pos = (g_dma_count / TICK_BYTES) % AUDIO_NUM_PERIODS;
		if (!period_is_constant(pos, PUMP_PCM) && pump_only_ok) {
			pump_only_ok = 0;
			first_bad = tick;
		}
	}
	check(pump_only_ok,
	      "fill-ahead mix: after the release only the pump plays",
	      fmt("first bad=%u pos=%u sample=%d", first_bad, pos,
	      ((const int16_t *)(g_fabric_tx + pos * TICK_BYTES))[0]));
}

/*
 * Coexistence. A media-style pump streams a deterministic source through
 * session-style retirement while a second producer (the voice slot) joins at
 * the short fill-ahead, runs, and leaves with the queued-period rebuild, the
 * fill-ahead going 6 -> 2 -> 6. Every period the DMA reaches must carry the
 * next unplayed period of the pump's source (nothing lost, repeated or
 * reordered), and the pump's retirement must keep pace with the DMA: one
 * period retired per tick, its staged-minus-retired depth equal to the
 * frontier lead, and no retirement the session would reject. At the end of
 * the stream every produced byte is retired, so the drain can finish.
 */
#define CO_TICKS 160U
#define CO_EOF_TICK 120U

static int co_period_matches(uint32_t tx_index, uint64_t source_period)
{
	const uint8_t *tx = g_fabric_tx + (tx_index % AUDIO_NUM_PERIODS) *
		TICK_BYTES;
	uint32_t i;

	for (i = 0U; i < TICK_BYTES; i++) {
		uint8_t expected;

		pcm_byte(&expected, source_period * TICK_BYTES + i, 0);
		if (tx[i] != expected)
			return 0;
	}
	return 1;
}

static void scenario_fill_ahead_coexist(void)
{
	uint64_t next_period = 0U;
	uint64_t last_retired = 0U;
	uint32_t order_bad = 0U;
	uint32_t first_order_bad = 0U;
	uint32_t pace_bad = 0U;
	uint32_t first_pace_bad = 0U;
	uint32_t depth_bad = 0U;
	uint32_t first_depth_bad = 0U;
	uint64_t final_period = 0U;
	uint32_t seen = 0U;
	uint32_t tick;

	fa_start(FA_PUMP48, 0U);
	for (tick = 0U; tick < CO_TICKS; tick++) {
		uint32_t reached;
		uint32_t lead_periods;
		uint64_t depth;
		int streaming;

		if (tick == 30U) {
			model_init(&g_model_c, 48000U, 2U,
				SDK_AUDIO_SAMPLE_FORMAT_S16LE);
			model_prefill_constant(&g_model_c, 0);
			check(audio_fabric_producer_attach(
				AUDIO_FABRIC_SLOT_VOICE, &g_ops_c) == 1,
			      "coexist: voice attach", "");
			audio_fabric_producer_go_live(AUDIO_FABRIC_SLOT_VOICE);
			audio_fabric_fill_ahead_set(2U);
		}
		if (tick == 90U) {
			audio_fabric_fill_ahead_set(0U);
			audio_fabric_request_rebuild(AUDIO_FABRIC_SLOT_VOICE);
			audio_fabric_producer_detach(AUDIO_FABRIC_SLOT_VOICE);
		}
		if (tick < CO_EOF_TICK)
			fa_topup();
		else if (tick == CO_EOF_TICK) {
			fa_finish();
			final_period = g_fa.produced / TICK_BYTES;
		}
		if (tick >= 30U && tick < 90U)
			g_model_c.produced = g_model_c.staged +
				2ULL * MODEL_RING_BYTES;
		dma_tick(1);
		reached = (g_dma_count / TICK_BYTES) % AUDIO_NUM_PERIODS;
		streaming = final_period == 0U || next_period < final_period;
		/* The period the DMA just entered, before this ISR fills. */
		if (!streaming) {
			/* Past the last period the source has nothing to match. */
		} else if (co_period_matches(reached, next_period)) {
			next_period++;
			seen++;
		} else if (seen != 0U) {
			if (order_bad++ == 0U)
				first_order_bad = tick;
		}
		audio_fabric_isr();
		if (streaming && seen > 12U) {
			if (g_fa.retired - last_retired != TICK_BYTES) {
				if (pace_bad++ == 0U)
					first_pace_bad = tick;
			}
			lead_periods = fa_lead_frames() / 960U;
			depth = (g_fa.staged - g_fa.retired) / TICK_BYTES;
			if (depth != lead_periods) {
				if (depth_bad++ == 0U)
					first_depth_bad = tick;
			}
		}
		last_retired = g_fa.retired;
	}
	check(seen > 100U,
	      "coexist: the DMA reached the pump's source in order",
	      fmt("seen=%u next=%llu", seen,
	      (unsigned long long)next_period));
	check(order_bad == 0U,
	      "coexist: no pump period lost, repeated or reordered",
	      fmt("%u bad, first at tick %u", order_bad, first_order_bad));
	check(g_fa.retire_rejected == 0U,
	      "coexist: the session rejects no retirement",
	      fmt("%u rejected", g_fa.retire_rejected));
	check(pace_bad == 0U,
	      "coexist: the pump retires one period per tick throughout",
	      fmt("%u bad, first at tick %u", pace_bad, first_pace_bad));
	check(depth_bad == 0U,
	      "coexist: staged minus retired is the frontier lead",
	      fmt("%u bad, first at tick %u", depth_bad, first_depth_bad));
	/* End of stream: every period of the source reached the DMA, and every
	 * byte the pump staged was retired, so the drain can complete. */
	check(final_period != 0U && next_period == final_period,
	      "coexist: the whole source played out to its end",
	      fmt("played %llu of %llu periods",
	      (unsigned long long)next_period,
	      (unsigned long long)final_period));
	check(g_fa.retired == g_fa.produced && g_fa.staged == g_fa.produced,
	      "coexist: the end of stream retires every produced byte",
	      fmt("produced %llu staged %llu retired %llu",
	      (unsigned long long)g_fa.produced,
	      (unsigned long long)g_fa.staged,
	      (unsigned long long)g_fa.retired));
}

int main(void)
{
	scenario_admission();
	scenario_rate_admission();
	scenario_lifecycle();
	scenario_rate_conversion();
	scenario_ahi_paced();
	scenario_rate_wrap();
	scenario_rate_paused();
	scenario_rebuild_converting();
	scenario_malformed();
	scenario_grace();
	scenario_cursor_fault();
	scenario_heartbeat();
	scenario_idle_paused();
	scenario_prime_preserves_lease_age();
	scenario_dead_line();
	scenario_rebuild();
	scenario_voice_detach_keeps_lease();
	scenario_voice_slot_hidden();
	scenario_fill_ahead_order();
	scenario_fill_ahead_lower();
	scenario_fill_ahead_raise();
	scenario_fill_ahead_lateness();
	scenario_fill_ahead_reset();
	scenario_fill_ahead_mix();
	scenario_fill_ahead_coexist();
	scenario_warm_reset();
	scenario_cache_fidelity();
	if (failures != 0)
		printf("audio_fabric_ring_test: %d FAILED\n", failures);
	else
		printf("audio_fabric_ring_test: all scenarios passed\n");
	return failures != 0;
}
