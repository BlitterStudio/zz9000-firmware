/*
 * Shared-buffer output of a media session: configuration, the double-buffer
 * slot state machine, OUTPUT_PENDING between PRESENT and retirement, the BUSY
 * rules and status page 6. The core-1 conversion is covered by
 * media_output_test.c; here the task queue is a mock that records the job.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "card_pool.h"
#include "overlay_path.h"
#include "sdk_mailbox.h"
#include "sdk_media_layer.h"
#include "sdk_media_profile.h"
#include "sdk_media_session.h"
#include "sdk_video_stream.h"

static int checks;
static int failures;

#define CHECK(expr) do { \
	checks++; \
	if (!(expr)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

#define SESSION 9U

/* ---- mocks ----------------------------------------------------------- */

static uint8_t stream_active;
static uint32_t stream_frame_number;
static uint32_t stream_begin_output;
static uint32_t overlay_ready_calls;
static uint32_t overlay_closed_calls;
static uint32_t enqueue_calls;
static int enqueue_accept;
static uint32_t enqueue_opcode;
static struct SDKMediaOutputJob enqueue_job;
static struct SDKVideoDecodedFrame direct_frame;
static int direct_frame_valid;
static uint64_t stream_raw_pts = SDK_VIDEO_MEDIA_NO_PTS;

static void fill_video_result(struct SDKVideoStreamResult *result,
	                          uint32_t state, uint32_t flags)
{
	memset(result, 0, sizeof(*result));
	result->session = SESSION;
	result->state = state;
	result->width = 16U;
	result->height = 16U;
	result->frame_rate_milli = 25000U;
	result->frame_number = stream_frame_number;
	result->flags = flags;
	result->media_pts = SDK_VIDEO_MEDIA_NO_PTS;
	result->raw_pts = SDK_VIDEO_MEDIA_NO_PTS;
	result->display_fields = 2U;
}

uint16_t sdk_video_stream_begin(const struct SDKVideoStreamBegin *begin,
	                            struct SDKVideoStreamResult *result)
{
	if (stream_active)
		return SDK_STATUS_NO_MEMORY;
	stream_begin_output = begin->output_format;
	stream_active = 1U;
	stream_frame_number = 0U;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_NEED_INPUT,
	                  SDK_VIDEO_SESSION_RESULT_NEED_INPUT);
	return SDK_STATUS_OK;
}

uint16_t sdk_video_stream_write(const struct SDKVideoStreamWrite *write,
	                            struct SDKVideoStreamResult *result)
{
	(void)write;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_READY,
	                  SDK_VIDEO_SESSION_RESULT_HEADER_READY);
	return SDK_STATUS_OK;
}

uint16_t sdk_video_stream_decode(const struct SDKVideoStreamDecode *decode,
	                             struct SDKVideoStreamResult *result)
{
	(void)decode;
	stream_frame_number++;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_FRAME_READY,
	                  SDK_VIDEO_SESSION_RESULT_HEADER_READY |
	                  SDK_VIDEO_SESSION_RESULT_FRAME_READY);
	result->raw_pts = stream_raw_pts;
	return SDK_STATUS_OK;
}

uint16_t sdk_video_stream_close(uint32_t session,
	                            struct SDKVideoStreamResult *result)
{
	if (session != SESSION)
		return SDK_STATUS_BAD_HANDLE;
	stream_active = 0U;
	fill_video_result(result, SDK_VIDEO_SESSION_STATE_DONE,
	                  SDK_VIDEO_SESSION_RESULT_DONE);
	return SDK_STATUS_OK;
}

int sdk_video_stream_session_live(uint32_t session)
{
	return stream_active && session == SESSION;
}

int sdk_video_stream_get_media_info(uint32_t session,
	                                struct SDKVideoMediaInfo *info)
{
	(void)session;
	(void)info;
	return 0;
}

int sdk_video_stream_ack_media(uint32_t session, uint64_t acknowledged)
{
	(void)session;
	return acknowledged == 0U;
}

int sdk_video_stream_get_direct_frame(uint32_t session,
	                                  struct SDKVideoDecodedFrame *frame)
{
	if (!direct_frame_valid || session != SESSION)
		return 0;
	*frame = direct_frame;
	return 1;
}

int overlay_video_frame_ready(uint32_t session)
{
	(void)session;
	overlay_ready_calls++;
	return 1;
}

void overlay_video_session_closed(uint32_t session)
{
	(void)session;
	overlay_closed_calls++;
}

void overlay_path_snapshot(uint32_t session, struct overlay_path_info *out)
{
	memset(out, 0, sizeof(*out));
	(void)session;
}

/* The write-back of a finished slot: what the mapping answers, and the calls
 * made. The query itself is covered by test/mmu. */
struct range_calls {
	uintptr_t address;
	uint32_t length;
	unsigned calls;
};

static int slot_write_back;
static struct range_calls asked, cleaned, flushed;

static void note(struct range_calls *r, uintptr_t address, uint32_t length)
{
	r->address = address;
	r->length = length;
	r->calls++;
}

int mmu_range_is_write_back(uintptr_t addr, uint32_t length)
{
	note(&asked, addr, length);
	return slot_write_back;
}

void l2_maint_dcache_clean_written_range(intptr_t address, uint32_t length)
{
	note(&cleaned, (uintptr_t)address, length);
}

void l2_maint_dcache_flush_range(intptr_t address, uint32_t length)
{
	note(&flushed, (uintptr_t)address, length);
}

/* Platform seams of the card pool, which holds the layer's memory. */
int smp_cpu_id(void) { return 0; }
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t saved) { (void)saved; }
void smp_raw_spin_lock(volatile uint32_t *w) { *w = 1U; }
void smp_raw_spin_unlock(volatile uint32_t *w) { *w = 0U; }
int smp_raw_spin_try_lock(volatile uint32_t *w)
{
	if (*w != 0U)
		return 0;
	*w = 1U;
	return 1;
}

int sdk_mailbox_enqueue_internal(uint32_t opcode, const void *params,
	                             uint32_t params_len)
{
	enqueue_calls++;
	enqueue_opcode = opcode;
	if (!enqueue_accept)
		return 0;
	if (params_len != sizeof(enqueue_job) || params_len > TASKQ_OP_PARAM_BYTES)
		return 0;
	memcpy(&enqueue_job, params, params_len);
	return 1;
}

/* ---- helpers --------------------------------------------------------- */

static void reset(void)
{
	stream_active = 0U;
	stream_frame_number = 0U;
	overlay_ready_calls = 0U;
	overlay_closed_calls = 0U;
	enqueue_calls = 0U;
	enqueue_accept = 1;
	direct_frame_valid = 0;
	memset(&enqueue_job, 0, sizeof(enqueue_job));
	stream_raw_pts = SDK_VIDEO_MEDIA_NO_PTS;
	sdk_media_session_init();
}

static void begin_session(uint32_t output)
{
	struct SDKMediaSessionBegin begin;
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionWrite write;
	uint8_t bytes[16] = { 0 };

	memset(&begin, 0, sizeof(begin));
	begin.video_codec = SDK_VIDEO_CODEC_MPEG1;
	begin.container = SDK_VIDEO_CONTAINER_MPEG_PS;
	begin.width = 16U;
	begin.height = 16U;
	begin.output_format = output;
	CHECK(sdk_media_session_begin(&begin, &result) == SDK_STATUS_OK);
	memset(&write, 0, sizeof(write));
	write.session = SESSION;
	write.src = bytes;
	write.src_length = sizeof(bytes);
	CHECK(sdk_media_session_write(&write, &result) == SDK_STATUS_OK);
}

static struct SDKMediaOutputBinding binding(uint32_t flags, uint32_t stride)
{
	struct SDKMediaOutputBinding b;

	memset(&b, 0, sizeof(b));
	b.config.width = 64U;
	b.config.height = 32U;
	b.config.format = SDK_SURFACE_FORMAT_RGB565;
	b.config.pitch = 128U;
	b.config.flags = flags;
	b.config.slot_stride = stride;
	b.config.buffer_offset = 16U;
	b.buffer_addr = 0x08400000U;
	b.buffer_length = 16U + 4096U * 2U + 64U;
	return b;
}

static struct SDKMediaSessionMainResult decode_held(void)
{
	struct SDKMediaSessionMainResult result;

	CHECK(sdk_media_session_decode(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(result.state == SDK_MEDIA_SESSION_STATE_FRAME_HELD);
	return result;
}

static struct SDKMediaSessionStatusResult output_page(void)
{
	struct SDKMediaSessionStatusResult s;

	CHECK(sdk_media_session_status(SESSION, SDK_MEDIA_STATUS_OUTPUT, 0U,
	                               &s) == SDK_STATUS_OK);
	CHECK(s.page == SDK_MEDIA_STATUS_OUTPUT);
	return s;
}

/* ---- tests ----------------------------------------------------------- */

static void test_abi(void)
{
	CHECK(SDK_VIDEO_OUTPUT_SHARED_BUFFER == 2U);
	CHECK(SDK_OP_MEDIA_SESSION_OUTPUT_CONFIG == 0x0b0eU);
	CHECK(SDK_OP_MEDIA_SESSION_OUTPUT_CONFIG ==
	      SDK_SERVICE_VIDEO + 0x0eU);
	CHECK(SDK_VIDEO_OPCODE_COUNT_SHARED_OUTPUT == 15U);
	CHECK(SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1 == (1U << 15));
	CHECK(SDK_MEDIA_SESSION_RESULT_OUTPUT_PENDING == (1U << 16));
	CHECK(SDK_MEDIA_STATUS_OUTPUT == 6U);
	CHECK(SDK_MEDIA_OUTPUT_STATUS_CONFIGURED == (1U << 0));
	CHECK(SDK_MEDIA_OUTPUT_STATUS_COMPLETE == (1U << 1));
	CHECK(SDK_MEDIA_OUTPUT_STATUS_SLOT1 == (1U << 2));
	CHECK(SDK_MEDIA_OUTPUT_STATUS_PENDING == (1U << 3));
	CHECK(SDK_MEDIA_OUTPUT_DEPTH_MASK == 0x0fU);
	CHECK(SDK_MEDIA_OUTPUT_PLANAR_INTERLEAVED == (1U << 4));
	CHECK(SDK_MEDIA_OUTPUT_DITHER_ORDERED == (1U << 5));
	CHECK(SDK_MEDIA_OUTPUT_DITHER_DIFFUSION == (1U << 6));
	CHECK(SDK_MEDIA_OUTPUT_PALETTE_HOST == (1U << 7));
	CHECK(SDK_MEDIA_OUTPUT_SCALE_NEAREST == (1U << 8));
	CHECK(sizeof(struct SDKMediaSessionOutputPayload) == 48U);
	CHECK(sizeof(struct SDKMediaOutputJob) <= TASKQ_OP_PARAM_BYTES);
	CHECK(TASKQ_OP_MEDIA_OUTPUT != TASKQ_OP_VIDEO_COMPOSE);
}

static void test_overlay_session_is_unchanged(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputBinding b = binding(0U, 0U);
	struct SDKMediaSessionStatusResult s;

	reset();
	begin_session(SDK_VIDEO_OUTPUT_DIRECT_OVERLAY);
	CHECK(stream_begin_output == SDK_VIDEO_OUTPUT_DIRECT_OVERLAY);
	CHECK(sdk_media_session_output_shared(SESSION) == 0);
	CHECK(sdk_media_session_output_shared(SESSION + 1U) == -1);
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_UNSUPPORTED);
	/* the page is answered, with everything zero */
	s = output_page();
	CHECK(s.flags == 0U && s.value[0] == 0U && s.value[1] == 0U &&
	      s.value[2] == 0U && s.value[3] == 0U);
	/* PRESENT still goes to the overlay and queues no conversion */
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(overlay_ready_calls == 1U && enqueue_calls == 0U);
	CHECK((result.flags & (SDK_MEDIA_SESSION_RESULT_OUTPUT_PENDING |
	                       SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1)) == 0U);
	sdk_media_session_present_queued(SESSION);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
	sdk_media_session_close_retired(SESSION);
	CHECK(overlay_closed_calls == 1U);
}

static void test_configure(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputBinding b = binding(SDK_MEDIA_OUTPUT_DITHER_ORDERED,
	                                         4096U);
	struct SDKMediaSessionStatusResult s;

	reset();
	begin_session(SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	CHECK(stream_begin_output == SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	CHECK(sdk_media_session_output_shared(SESSION) == 1);

	/* before any configuration: nothing configured, the capability mask is
	 * already readable */
	s = output_page();
	CHECK(s.flags == 0U);
	CHECK(s.value[3] == SDK_MEDIA_OUTPUT_FLAGS_SUPPORTED);
	CHECK((s.value[3] & SDK_MEDIA_OUTPUT_DITHER_DIFFUSION) == 0U);

	/* unknown session and bad configurations are refused untouched */
	CHECK(sdk_media_session_output_config(SESSION + 1U, &b, &result) ==
	      SDK_STATUS_BAD_HANDLE);
	b.config.flags = SDK_MEDIA_OUTPUT_DITHER_DIFFUSION;
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_UNSUPPORTED);
	b = binding(0U, 4096U);
	b.config.pitch = 100U; /* below width * 2 */
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_BAD_REQUEST);
	b = binding(0U, 4096U);
	b.buffer_length = 16U + 4096U + 4095U; /* slot 1 would end beyond it */
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_BAD_REQUEST);
	b = binding(0U, 4096U);
	b.palette_addr = 0x08500000U; /* a palette without PALETTE_HOST */
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_BAD_REQUEST);
	b = binding(SDK_MEDIA_OUTPUT_PALETTE_HOST, 0U);
	b.config.format = SDK_SURFACE_FORMAT_INDEX8;
	b.config.pitch = 64U;
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_BAD_REQUEST); /* PALETTE_HOST with no palette */
	s = output_page();
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_CONFIGURED) == 0U);

	b = binding(0U, 4096U);
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_OK);
	CHECK(result.session == SESSION);
	CHECK(result.bytes_written == 128U * 32U); /* one picture */
	s = output_page();
	CHECK(s.flags == SDK_MEDIA_OUTPUT_STATUS_CONFIGURED);
	CHECK(s.value[0] == 0U && s.value[1] == 0U);
}

static void test_present_requires_configuration(void)
{
	struct SDKMediaSessionMainResult result;

	reset();
	begin_session(SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) ==
	      SDK_STATUS_BAD_REQUEST);
	CHECK(enqueue_calls == 0U && overlay_ready_calls == 0U);
	/* the picture is still held: DISCARD works */
	CHECK(sdk_media_session_discard(SESSION, 0U, &result) == SDK_STATUS_OK);
}

static void test_slots_alternate_and_pending(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputBinding b = binding(SDK_MEDIA_OUTPUT_DITHER_ORDERED,
	                                         4096U);
	struct SDKMediaSessionStatusResult s;
	const uint32_t slot0 = 0x08400000U + 16U;

	reset();
	begin_session(SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_OK);

	/* picture 1 goes to slot 0 */
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_PRESENTED) != 0U);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_PENDING) != 0U);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1) == 0U);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_FRAME_HELD) == 0U);
	CHECK(result.state == SDK_MEDIA_SESSION_STATE_READY);
	CHECK(result.bytes_written == 128U * 32U);
	CHECK(overlay_ready_calls == 0U); /* the overlay is never involved */
	CHECK(enqueue_calls == 1U && enqueue_opcode == TASKQ_OP_MEDIA_OUTPUT);
	CHECK(enqueue_job.session == SESSION);
	CHECK(enqueue_job.dst_addr == slot0 && enqueue_job.slot == 0U);
	CHECK(enqueue_job.width == 64U && enqueue_job.height == 32U);
	CHECK(enqueue_job.pitch == 128U);
	CHECK(enqueue_job.format == SDK_SURFACE_FORMAT_RGB565);
	CHECK(enqueue_job.flags == SDK_MEDIA_OUTPUT_DITHER_ORDERED);
	CHECK(enqueue_job.palette_addr == 0U);

	/* between PRESENT and retirement: pending, nothing complete yet */
	s = output_page();
	CHECK(s.flags == (SDK_MEDIA_OUTPUT_STATUS_CONFIGURED |
	                  SDK_MEDIA_OUTPUT_STATUS_PENDING));
	CHECK(s.value[0] == 0U && s.value[1] == 1U);
	/* the decoder frame is released at once, the next picture can decode
	 * (it queues behind the conversion on core 1) but not be presented */
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_BUSY);
	CHECK(enqueue_calls == 1U);
	/* reconfiguring and closing answer BUSY while a picture is written */
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_BUSY);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_BUSY);

	/* retirement publishes slot 0 */
	sdk_media_session_output_retired(SESSION, 1, 4321U);
	s = output_page();
	CHECK(s.flags == (SDK_MEDIA_OUTPUT_STATUS_CONFIGURED |
	                  SDK_MEDIA_OUTPUT_STATUS_COMPLETE));
	CHECK(s.value[0] == 1U && s.value[1] == 1U && s.value[2] == 4321U);

	/* picture 2 (the held one) goes to slot 1 */
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1) != 0U);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_PENDING) != 0U);
	CHECK(enqueue_job.dst_addr == slot0 + 4096U && enqueue_job.slot == 1U);
	/* while slot 1 is written, slot 0 is still the newest complete one */
	s = output_page();
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_COMPLETE) != 0U);
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_SLOT1) == 0U);
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_PENDING) != 0U);
	sdk_media_session_output_retired(SESSION, 1, 1000U);
	s = output_page();
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_SLOT1) != 0U);
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_PENDING) == 0U);
	CHECK(s.value[0] == 2U && s.value[1] == 2U && s.value[2] == 1000U);

	/* picture 3 is back in slot 0 */
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1) == 0U);
	CHECK(enqueue_job.dst_addr == slot0);
	sdk_media_session_output_retired(SESSION, 1, 1U);
	s = output_page();
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_SLOT1) == 0U);

	/* a retirement nobody queued changes nothing */
	sdk_media_session_output_retired(SESSION, 1, 99U);
	s = output_page();
	CHECK(s.value[0] == 3U && s.value[2] == 1U);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
}

static void test_reconfigure(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputBinding b = binding(0U, 4096U);
	struct SDKMediaSessionStatusResult s;

	reset();
	begin_session(SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_OK);
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	sdk_media_session_output_retired(SESSION, 1, 10U);
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1) != 0U);
	sdk_media_session_output_retired(SESSION, 1, 10U);

	/* between pictures a reconfigure is accepted: the pictures in the slots
	 * are of the old layout, so none counts as complete, and the next picture
	 * goes to slot 0 whatever slot the last one used */
	b = binding(SDK_MEDIA_OUTPUT_SCALE_NEAREST, 4096U);
	b.config.width = 32U;
	b.config.height = 16U;
	b.config.pitch = 64U;
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_OK);
	CHECK(result.bytes_written == 64U * 16U);
	s = output_page();
	CHECK(s.flags == SDK_MEDIA_OUTPUT_STATUS_CONFIGURED);
	CHECK(s.value[0] == 2U && s.value[1] == 2U); /* counters keep counting */
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1) == 0U);
	CHECK(enqueue_job.slot == 0U && enqueue_job.width == 32U &&
	      enqueue_job.flags == SDK_MEDIA_OUTPUT_SCALE_NEAREST);
}

static void test_single_slot(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputBinding b = binding(0U, 0U);
	unsigned i;

	reset();
	begin_session(SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_OK);
	for (i = 0; i < 3; i++) {
		(void)decode_held();
		CHECK(sdk_media_session_present(SESSION, 0U, &result) ==
		      SDK_STATUS_OK);
		CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1) == 0U);
		CHECK(enqueue_job.slot == 0U &&
		      enqueue_job.dst_addr == 0x08400000U + 16U);
		sdk_media_session_output_retired(SESSION, 1, 1U);
	}
}

static void test_queue_full_and_failures(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputBinding b = binding(0U, 4096U);
	struct SDKMediaSessionStatusResult s;

	reset();
	begin_session(SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_OK);
	(void)decode_held();

	/* a full task queue leaves the picture held and nothing pending */
	enqueue_accept = 0;
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_BUSY);
	s = output_page();
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_PENDING) == 0U &&
	      s.value[1] == 0U);
	enqueue_accept = 1;
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(enqueue_job.slot == 0U); /* the failed try used no slot */

	/* a failed conversion publishes nothing and ends the session's
	 * output with an error, but frees the in-flight marker so CLOSE works */
	sdk_media_session_output_retired(0U, 0, 0U);
	s = output_page();
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_COMPLETE) == 0U);
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_PENDING) == 0U);
	CHECK(s.state == SDK_MEDIA_SESSION_STATE_ERROR);
	CHECK(sdk_media_session_present(SESSION, 0U, &result) ==
	      SDK_STATUS_IO_ERROR);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
	sdk_media_session_close_retired(SESSION);
	CHECK(overlay_closed_calls == 0U); /* shared sessions skip the overlay */
}

static void test_core1_fault_clears_pending(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputBinding b = binding(0U, 4096U);

	reset();
	begin_session(SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_OK);
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_BUSY);
	sdk_media_session_poison_core1();
	/* the faulted worker never retires the task; CLOSE must not wait */
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
}

static void test_run_output(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputBinding b;
	uint8_t *picture;
	static uint8_t y[16 * 16], cb[8 * 8], cr[8 * 8];
	struct SDKMediaOutputJob job;
	uint32_t elapsed = 99U;

	/* a job names its slot with a 32-bit address, as on the card */
	picture = mmap(0, 8192, PROT_READ | PROT_WRITE,
	               MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	CHECK(picture != MAP_FAILED);
	if (picture == MAP_FAILED)
		return;
	reset();
	memset(y, 235, sizeof(y));
	memset(cb, 128, sizeof(cb));
	memset(cr, 128, sizeof(cr));
	memset(&direct_frame, 0, sizeof(direct_frame));
	direct_frame.width = 16;
	direct_frame.height = 16;
	direct_frame.y_pitch = 16;
	direct_frame.chroma_pitch = 8;
	direct_frame.y = y;
	direct_frame.cb = cb;
	direct_frame.cr = cr;
	direct_frame_valid = 1;
	begin_session(SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	(void)result;
	(void)b;

	memset(&job, 0, sizeof(job));
	job.session = SESSION;
	job.dst_addr = (uint32_t)(uintptr_t)picture;
	job.pitch = 128U;
	job.width = 64U;
	job.height = 32U;
	job.format = SDK_SURFACE_FORMAT_RGB565;
	memset(picture, 0, 8192);
	CHECK(sdk_media_session_run_output(&job, &elapsed) == SDK_STATUS_OK);
	CHECK(picture[0] == 0xff && picture[1] == 0xff);
	CHECK(picture[2 * 64 * 32 - 1] == 0xff);
	CHECK(picture[2 * 64 * 32] == 0U); /* nothing written past the picture */
	/* the whole slot is written back: cleaned where the mapping is
	 * write-back, flushed where the PL310 may hold lines the store never
	 * updated */
	slot_write_back = 1;
	memset(&asked, 0, sizeof(asked));
	memset(&cleaned, 0, sizeof(cleaned));
	memset(&flushed, 0, sizeof(flushed));
	CHECK(sdk_media_session_run_output(&job, &elapsed) == SDK_STATUS_OK);
	CHECK(asked.address == (uintptr_t)picture && asked.length == 128U * 32U);
	CHECK(cleaned.calls == 1U && cleaned.address == (uintptr_t)picture &&
	      cleaned.length == 128U * 32U);
	CHECK(flushed.calls == 0U);
	slot_write_back = 0;
	memset(&cleaned, 0, sizeof(cleaned));
	CHECK(sdk_media_session_run_output(&job, &elapsed) == SDK_STATUS_OK);
	CHECK(flushed.calls == 1U && flushed.address == (uintptr_t)picture &&
	      flushed.length == 128U * 32U);
	CHECK(cleaned.calls == 0U);
	/* no held decoder frame: BAD_HANDLE, and the elapsed time stays zero */
	direct_frame_valid = 0;
	CHECK(sdk_media_session_run_output(&job, &elapsed) ==
	      SDK_STATUS_BAD_HANDLE && elapsed == 0U);
	munmap(picture, 8192);
}

/* ---- the subpicture layer on the shared-buffer output ---------------- */

#define POOL_BASE 0x30000000U
#define POOL_SIZE 0x00400000U
#define ALL_ONES 0xFFFFFFFFU

static unsigned layer_blocks(void)
{
	unsigned i, n = 0;

	for (i = 0; i < card_pool.block_count; i++) {
		if (card_pool.blocks[i].owner == SDK_MEDIA_LAYER_OWNER)
			n++;
	}
	return n;
}

static void put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

/* A DVD SPU of 100 bytes: a 16x4 area shown from its first sequence. */
static void make_spu(uint8_t *d)
{
	uint32_t size = 100U;
	uint32_t s = size - 48U;
	uint32_t p = s + 4U;

	memset(d, 0, size);
	put16(d, size);
	put16(d + 2, s);
	d[p++] = 0x01;
	d[p++] = 0x03;
	put16(d + p, 0x4321);
	p += 2;
	d[p++] = 0x04;
	put16(d + p, 0xFFFF);
	p += 2;
	d[p++] = 0x05;
	d[p++] = 0x00;
	d[p++] = 0x00;
	d[p++] = 0x0F;
	d[p++] = 0x00;
	d[p++] = 0x00;
	d[p++] = 0x03;
	d[p++] = 0x06;
	put16(d + p, 4);
	p += 2;
	put16(d + p, 8);
	p += 2;
	d[p++] = 0xFF;
	put16(d + s + 2, s);
}

/* CONFIG with a raster of the given size, as (width << 16) | height; 0 takes
 * the coded size. */
static void layer_config_raster(uint32_t flags, uint32_t raster)
{
	struct SDKMediaSessionMainResult result;
	uint32_t config[10] = { SDK_MEDIA_SUBPICTURE_SOURCE_HOST, 0U, 0U, 0U,
		                    0U, 0U, 0U, 0U, 0U, 0U };

	config[2] = flags;
	config[3] = raster;
	CHECK(sdk_media_layer_config(SESSION, config, 16U, 16U) ==
	      SDK_STATUS_OK);
	/* what the mailbox handler does after every command */
	sdk_media_session_subpicture_reply(0U, &result);
}

static void layer_config(uint32_t flags)
{
	layer_config_raster(flags, 0U);
}

static uint16_t layer_unit(uint32_t flags)
{
	static uint8_t spu[100];
	uint32_t unit[10] = { 0U, 0U, 100U, SDK_MEDIA_SUBPICTURE_FORMAT_DVD_SPU,
		                  ALL_ONES, ALL_ONES, 0U, 0U, 0U, 0U };

	unit[9] = flags;
	make_spu(spu);
	return sdk_media_layer_unit(SESSION, unit, spu);
}

static void layer_highlight_next(void)
{
	uint32_t hl[10] = { (2U << 16) | 9U, (1U << 16) | 3U, 0x12345678U,
		                ALL_ONES, ALL_ONES, ALL_ONES, ALL_ONES, 0U, 0U, 0U };

	CHECK(sdk_media_layer_highlight(SESSION, hl) == SDK_STATUS_OK);
}

static void open_shared(uint32_t layer_flags, int with_layer)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputBinding b = binding(0U, 4096U);

	reset();
	begin_session(SDK_VIDEO_OUTPUT_SHARED_BUFFER);
	CHECK(sdk_media_session_output_config(SESSION, &b, &result) ==
	      SDK_STATUS_OK);
	if (with_layer)
		layer_config(layer_flags);
}

/* CONFIG, CLUT, UNIT and PRESENT commit a snapshot that selects the unit; the
 * latches are consumed after the job is queued; a unit replaced meanwhile is
 * freed only when the job retires, failed or not. */
static void test_commit_and_deferred_free(void)
{
	struct SDKMediaSessionMainResult result;
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	const struct SDKMediaLayerSnapshot *s = sdk_media_session_layer_snapshot();
	uint8_t clut[64];
	uint32_t clut_cmd[10] = { 0U, 0U, ALL_ONES, ALL_ONES,
		                      0U, 0U, 0U, 0U, 0U, 0U };
	unsigned ok;

	memset(clut, 0, sizeof(clut));
	clut[4] = 0x00; clut[5] = 0xAA; clut[6] = 0xBB; clut[7] = 0xCC;
	for (ok = 0; ok < 2U; ok++) {
		open_shared(0U, 1);
		CHECK(sdk_media_layer_clut(SESSION, clut_cmd, clut) ==
		      SDK_STATUS_OK);
		CHECK(layer_unit(0U) == SDK_STATUS_OK);
		stream_raw_pts = 3600U;
		(void)decode_held();
		CHECK(sdk_media_session_present(SESSION, 0U, &result) ==
		      SDK_STATUS_OK);
		CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) != 0U);
		CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_PENDING) != 0U);
		CHECK(enqueue_job.layer == 0U);
		CHECK(s->flags == (SDK_MEDIA_LAYER_SNAP_VALID |
		                   SDK_MEDIA_LAYER_SNAP_UNIT |
		                   SDK_MEDIA_LAYER_SNAP_CLOCK |
		                   SDK_MEDIA_LAYER_SNAP_UNIT_START));
		CHECK(s->unit_addr == l->unit_addr[0] && s->map_addr == l->map_addr &&
		      s->unit_serial == l->units[0].serial && s->pts == 3600U);
		CHECK(s->clut[1].y == 0xAA && s->clut[1].cr == 0xBB &&
		      s->clut[1].cb == 0xCC);
		/* The latches went with the queued job. */
		CHECK(l->units[0].start_kind == SDK_SUBPIC_START_TIMED &&
		      l->units[0].start == 3600U);
		CHECK(l->clut.active.used && !l->clut.pending[0].used);
		CHECK(l->pins.session == SESSION && l->shown == 1U);

		CHECK(layer_unit(SDK_MEDIA_SUBPICTURE_UNIT_REPLACE) ==
		      SDK_STATUS_OK);
		CHECK(layer_blocks() == 3U);
		sdk_media_session_output_retired(SESSION, (int)ok, 100U);
		CHECK(layer_blocks() == 2U);
		CHECK(l->pins.session == 0U);
		CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
		sdk_media_session_close_retired(SESSION);
		CHECK(layer_blocks() == 0U);
	}
}

/* A refused enqueue leaves the layer as it was: the latch stays for the
 * retry, and nothing waits on a job that does not exist. */
static void test_refused_enqueue_consumes_nothing(void)
{
	struct SDKMediaSessionMainResult result;
	const struct SDKMediaLayer *l = sdk_media_layer_state();

	open_shared(SDK_MEDIA_SUBPICTURE_HOLD_LAST, 1);
	CHECK(layer_unit(0U) == SDK_STATUS_OK);
	stream_raw_pts = 3600U;
	(void)decode_held();
	enqueue_accept = 0;
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_BUSY);
	CHECK(l->units[0].start_kind == SDK_SUBPIC_START_NEXT);
	CHECK(l->pins.session == 0U && !l->pending.valid && !l->held_valid);
	enqueue_accept = 1;
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(l->units[0].start_kind == SDK_SUBPIC_START_TIMED &&
	      l->units[0].start == 3600U);
	CHECK(enqueue_job.layer == SDK_MEDIA_LAYER_SNAP_CAPTURE && l->held_valid);
}

/* A session that never sent SUBPICTURE queues a job with no layer bits. */
static void test_no_layer_job_is_unchanged(void)
{
	struct SDKMediaSessionMainResult result;

	open_shared(0U, 0);
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(enqueue_job.layer == 0U && enqueue_job.reserved[0] == 0U &&
	      enqueue_job.reserved[1] == 0U);
	CHECK(sdk_media_session_layer_snapshot()->flags == 0U);
	CHECK((result.flags & (SDK_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN |
	                       SDK_MEDIA_SESSION_RESULT_SUBPICTURE_PTS_JUMP)) == 0U);
}

/* PRESENT with HOLD_LAST captures; REFRESH after a new highlight queues the
 * next slot from the held copy and leaves the counts of PRESENT alone. */
static void test_refresh(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionStatusResult s;
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	const struct SDKMediaLayerSnapshot *snap = sdk_media_session_layer_snapshot();
	const uint32_t slot0 = 0x08400000U + 16U;

	open_shared(SDK_MEDIA_SUBPICTURE_HOLD_LAST, 1);
	CHECK(layer_unit(0U) == SDK_STATUS_OK);
	/* nothing captured yet */
	CHECK(sdk_media_session_refresh(SESSION, 0U, &result) ==
	      SDK_STATUS_BAD_REQUEST);

	stream_raw_pts = 2000U;
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(enqueue_job.layer == SDK_MEDIA_LAYER_SNAP_CAPTURE);
	CHECK(snap->held_addr == l->held_addr && l->held_addr != 0U &&
	      snap->held_bytes == sdk_media_layer_held_bytes(16U, 16U));
	/* a conversion is in flight */
	CHECK(sdk_media_session_refresh(SESSION, 0U, &result) == SDK_STATUS_BUSY);
	CHECK(enqueue_calls == 1U);
	sdk_media_session_output_retired(SESSION, 1, 10U);

	/* a decoded picture waits for its own PRESENT */
	stream_raw_pts = 5600U;
	(void)decode_held();
	layer_highlight_next();
	CHECK(sdk_media_session_refresh(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(enqueue_calls == 2U && enqueue_opcode == TASKQ_OP_MEDIA_OUTPUT);
	CHECK(enqueue_job.layer == SDK_MEDIA_LAYER_SNAP_HELD_SOURCE);
	CHECK(enqueue_job.slot == 1U && enqueue_job.dst_addr == slot0 + 4096U);
	CHECK((result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_PENDING) != 0U &&
	      (result.flags & SDK_MEDIA_SESSION_RESULT_OUTPUT_SLOT1) != 0U &&
	      (result.flags & SDK_MEDIA_SESSION_RESULT_SUBPICTURE_SHOWN) != 0U &&
	      (result.flags & SDK_MEDIA_SESSION_RESULT_FRAME_HELD) != 0U);
	CHECK((snap->flags & SDK_MEDIA_LAYER_SNAP_HIGHLIGHT) != 0U &&
	      (snap->flags & SDK_MEDIA_LAYER_SNAP_HELD_SOURCE) != 0U &&
	      snap->pts == 2000U);
	CHECK(l->highlight.active.used && l->highlight.active.start == 2000U);
	/* busy while it is written, and the counters of PRESENT stand still */
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_BUSY);
	CHECK(sdk_media_session_refresh(SESSION, 0U, &result) == SDK_STATUS_BUSY);
	CHECK(sdk_media_session_refresh_count() == 1U);
	s = output_page();
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_PENDING) != 0U &&
	      s.value[0] == 1U && s.value[1] == 1U);
	sdk_media_session_output_retired(SESSION, 1, 20U);
	s = output_page();
	CHECK((s.flags & SDK_MEDIA_OUTPUT_STATUS_COMPLETE) != 0U &&
	      (s.flags & SDK_MEDIA_OUTPUT_STATUS_SLOT1) != 0U &&
	      s.value[0] == 1U && s.value[1] == 1U && s.value[2] == 20U);
	CHECK(sdk_media_session_status(SESSION, SDK_MEDIA_STATUS_COUNTERS, 0U,
	                               &s) == SDK_STATUS_OK);
	CHECK(s.value[2] == 1U);

	/* the decoded picture was untouched and presents next, into slot 0 */
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(enqueue_job.slot == 0U &&
	      enqueue_job.layer == SDK_MEDIA_LAYER_SNAP_CAPTURE && snap->pts == 5600U);
	sdk_media_session_output_retired(SESSION, 1, 30U);
	s = output_page();
	CHECK(s.value[0] == 2U && s.value[1] == 2U);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
	sdk_media_session_close_retired(SESSION);
	CHECK(layer_blocks() == 0U);
}

static uint16_t pixel_at(const uint8_t *picture, unsigned x, unsigned y)
{
	return (uint16_t)((picture[y * 128U + 2U * x] << 8) |
	                  picture[y * 128U + 2U * x + 1U]);
}

/* Core 1 with a layer: PRESENT of a HOLD_LAST session captures the decoder
 * planes and blends the unit into the picture; a REFRESH after a new
 * highlight rebuilds the picture from the held copy alone (the decoder frame
 * is gone, and a newer decoded one stays untouched) and blends the new
 * highlight; the page reports what was drawn. */
static void test_run_output_layer(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaSessionStatusResult s;
	const struct SDKMediaLayer *l = sdk_media_layer_state();
	static uint8_t y[16 * 16], cb[8 * 8], cr[8 * 8];
	static uint8_t fy[16 * 16], fcb[8 * 8], fcr[8 * 8];
	static uint8_t newer_y[16 * 16];
	struct SDKVideoDecodedFrame flat;
	struct SDKMediaOutputJob job;
	uint8_t clut[64];
	uint32_t clut_cmd[10] = { 0U, 0U, ALL_ONES, ALL_ONES,
		                      0U, 0U, 0U, 0U, 0U, 0U };
	uint8_t *plain, *first, *second;
	uint32_t elapsed = 0U;
	const uint8_t *held;
	unsigned i;

	plain = mmap(0, 3 * 8192, PROT_READ | PROT_WRITE,
	             MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	CHECK(plain != MAP_FAILED);
	if (plain == MAP_FAILED)
		return;
	first = plain + 8192;
	second = plain + 2 * 8192;
	for (i = 0; i < sizeof(y); i++)
		y[i] = (uint8_t)(16U + i % 200U);
	memset(cb, 90, sizeof(cb));
	memset(cr, 160, sizeof(cr));
	memset(fy, 0xAA, sizeof(fy));
	memset(fcb, 0xCC, sizeof(fcb));
	memset(fcr, 0xBB, sizeof(fcr));
	memset(&flat, 0, sizeof(flat));
	flat.width = 16;
	flat.height = 16;
	flat.y_pitch = 16;
	flat.chroma_pitch = 8;
	flat.y = fy;
	flat.cb = fcb;
	flat.cr = fcr;

	open_shared(SDK_MEDIA_SUBPICTURE_HOLD_LAST, 1);
	/* palette entry 1 is the colour of the unit's background pixels */
	memset(clut, 0, sizeof(clut));
	clut[4] = 0x00; clut[5] = 0xAA; clut[6] = 0xBB; clut[7] = 0xCC;
	CHECK(sdk_media_layer_clut(SESSION, clut_cmd, clut) == SDK_STATUS_OK);
	CHECK(layer_unit(0U) == SDK_STATUS_OK);
	memset(&direct_frame, 0, sizeof(direct_frame));
	direct_frame.width = 16;
	direct_frame.height = 16;
	direct_frame.y_pitch = 16;
	direct_frame.chroma_pitch = 8;
	direct_frame.y = y;
	direct_frame.cb = cb;
	direct_frame.cr = cr;
	direct_frame_valid = 1;
	stream_raw_pts = 3600U;
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(enqueue_job.layer == SDK_MEDIA_LAYER_SNAP_CAPTURE);
	job = enqueue_job;
	job.dst_addr = (uint32_t)(uintptr_t)first;
	CHECK(sdk_media_session_run_output(&job, &elapsed) == SDK_STATUS_OK);

	/* the held block is the unblended picture, tightly packed */
	held = (const uint8_t *)(uintptr_t)l->held_addr;
	CHECK(held != 0 && memcmp(held, y, 256) == 0 &&
	      memcmp(held + 256, cb, 64) == 0 &&
	      memcmp(held + 320, cr, 64) == 0);
	/* the picture: the unit's 16 x 4 area becomes the flat colour (8 output
	 * rows of 64), everything else is the plain conversion */
	job.dst_addr = (uint32_t)(uintptr_t)plain;
	job.layer = 0U;
	{
		struct SDKVideoDecodedFrame src = direct_frame;
		uint8_t *flat_out = second;
		struct SDKMediaOutputJob fj = job;

		fj.dst_addr = (uint32_t)(uintptr_t)flat_out;
		CHECK(sdk_media_output_convert(&job, &src, 0, 0) == SDK_STATUS_OK);
		CHECK(sdk_media_output_convert(&fj, &flat, 0, 0) == SDK_STATUS_OK);
	}
	CHECK(pixel_at(first, 0, 0) == pixel_at(second, 0, 0));
	CHECK(pixel_at(first, 63, 7) == pixel_at(second, 63, 7));
	CHECK(pixel_at(first, 63, 7) != pixel_at(plain, 63, 7));
	CHECK(memcmp(first + 8 * 128, plain + 8 * 128, 24 * 128) == 0);
	CHECK(memcmp(plain, first, 8 * 128) != 0);
	CHECK(sdk_media_session_status(SESSION, SDK_MEDIA_STATUS_SUBPICTURE, 0U,
	                               &s) == SDK_STATUS_OK);
	CHECK((s.flags & SDK_MEDIA_SUBPICTURE_STATUS_SHOWING) != 0U &&
	      (s.flags & SDK_MEDIA_SUBPICTURE_STATUS_HIGHLIGHT) == 0U);
	CHECK(s.value[1] == 3600U);
	sdk_media_session_output_retired(SESSION, 1, 10U);

	/* a newer decoded picture, then a highlight and a REFRESH */
	memset(newer_y, 0x10, sizeof(newer_y));
	direct_frame.y = newer_y;
	stream_raw_pts = 7200U;
	(void)decode_held();
	layer_highlight_next();
	CHECK(sdk_media_session_refresh(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(enqueue_job.layer == SDK_MEDIA_LAYER_SNAP_HELD_SOURCE);
	job = enqueue_job;
	job.dst_addr = (uint32_t)(uintptr_t)second;
	memset(second, 0, 8192);
	direct_frame_valid = 0; /* the held copy is all it needs */
	CHECK(sdk_media_session_run_output(&job, &elapsed) == SDK_STATUS_OK);
	/* below the unit's area the held picture is the one presented before */
	CHECK(memcmp(second + 8 * 128, first + 8 * 128, 24 * 128) == 0);
	/* the highlight recolours its rectangle and nothing else of the area */
	CHECK(pixel_at(second, 16, 4) != pixel_at(first, 16, 4));
	CHECK(pixel_at(second, 63, 4) == pixel_at(first, 63, 4));
	CHECK(pixel_at(second, 0, 7) == pixel_at(first, 0, 7));
	CHECK(sdk_media_session_status(SESSION, SDK_MEDIA_STATUS_SUBPICTURE, 0U,
	                               &s) == SDK_STATUS_OK);
	CHECK((s.flags & SDK_MEDIA_SUBPICTURE_STATUS_SHOWING) != 0U &&
	      (s.flags & SDK_MEDIA_SUBPICTURE_STATUS_HIGHLIGHT) != 0U);
	/* the held block was not rewritten by the REFRESH */
	CHECK(memcmp(held, y, 256) == 0);
	sdk_media_session_output_retired(SESSION, 1, 20U);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
	sdk_media_session_close_retired(SESSION);
	direct_frame_valid = 0;
	munmap(plain, 3 * 8192);
}

/* The 16 x 4 unit of make_spu on a 24 x 24 raster, shown on the 64 x 32
 * output. The unit's last raster row ends at 1365/256 output rows, so a
 * filtered picture blends part of output row 5 and part of column 42 where a
 * sampled one draws rows 0 to 4 and columns 0 to 42 whole. */
#define FILTER_RASTER ((24U << 16) | 24U)

static uint8_t filter_y[16 * 16], filter_cb[8 * 8], filter_cr[8 * 8];

static void filter_frame(void)
{
	unsigned i;

	for (i = 0; i < sizeof(filter_y); i++)
		filter_y[i] = (uint8_t)(16U + i % 200U);
	memset(filter_cb, 90, sizeof(filter_cb));
	memset(filter_cr, 160, sizeof(filter_cr));
	memset(&direct_frame, 0, sizeof(direct_frame));
	direct_frame.width = 16;
	direct_frame.height = 16;
	direct_frame.y_pitch = 16;
	direct_frame.chroma_pitch = 8;
	direct_frame.y = filter_y;
	direct_frame.cb = filter_cb;
	direct_frame.cr = filter_cr;
	direct_frame_valid = 1;
}

/* A session of the 24 x 24 raster with `flags` in its CONFIG, PRESENT of the
 * frame, and the picture converted into `out`. The session stays open with
 * the picture held when HOLD_LAST is set. */
static void filter_present(uint32_t flags, uint8_t *out)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputJob job;
	uint32_t clut_cmd[10] = { 0U, 0U, ALL_ONES, ALL_ONES,
		                      0U, 0U, 0U, 0U, 0U, 0U };
	uint8_t clut[64];
	uint32_t elapsed = 0U;

	open_shared(0U, 0);
	layer_config_raster(flags, FILTER_RASTER);
	memset(clut, 0, sizeof(clut));
	clut[4] = 0x00; clut[5] = 0xAA; clut[6] = 0xBB; clut[7] = 0xCC;
	CHECK(sdk_media_layer_clut(SESSION, clut_cmd, clut) == SDK_STATUS_OK);
	CHECK(layer_unit(0U) == SDK_STATUS_OK);
	filter_frame();
	stream_raw_pts = 3600U;
	(void)decode_held();
	CHECK(sdk_media_session_present(SESSION, 0U, &result) == SDK_STATUS_OK);
	job = enqueue_job;
	job.dst_addr = (uint32_t)(uintptr_t)out;
	CHECK(sdk_media_session_run_output(&job, &elapsed) == SDK_STATUS_OK);
	sdk_media_session_output_retired(SESSION, 1, 10U);
}

/* PRESENT with HOLD_LAST, then CONFIG adds FILTER, then REFRESH: the
 * refreshed slot is the filtered picture of the held frame, and the slot of
 * the PRESENT is not touched. */
static void test_refresh_after_filter_change(void)
{
	struct SDKMediaSessionMainResult result;
	struct SDKMediaOutputJob job;
	static uint8_t newer_y[16 * 16];
	uint8_t *mem, *sampled, *filtered, *first, *second, *first_copy;
	uint32_t elapsed = 0U;

	mem = mmap(0, 5 * 8192, PROT_READ | PROT_WRITE,
	           MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	CHECK(mem != MAP_FAILED);
	if (mem == MAP_FAILED)
		return;
	sampled = mem;
	filtered = mem + 8192;
	first = mem + 2 * 8192;
	second = mem + 3 * 8192;
	first_copy = mem + 4 * 8192;

	/* the two pictures a fresh session gives for the same frame */
	filter_present(SDK_MEDIA_SUBPICTURE_HOLD_LAST, sampled);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
	sdk_media_session_close_retired(SESSION);
	filter_present(SDK_MEDIA_SUBPICTURE_HOLD_LAST |
	               SDK_MEDIA_SUBPICTURE_FILTER, filtered);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
	sdk_media_session_close_retired(SESSION);
	CHECK(memcmp(sampled, filtered, 4096) != 0);

	/* the sampled picture, then the CONFIG change and a REFRESH */
	filter_present(SDK_MEDIA_SUBPICTURE_HOLD_LAST, first);
	CHECK(memcmp(first, sampled, 4096) == 0);
	memcpy(first_copy, first, 4096);
	layer_config_raster(SDK_MEDIA_SUBPICTURE_HOLD_LAST |
	                    SDK_MEDIA_SUBPICTURE_FILTER, FILTER_RASTER);
	memset(newer_y, 0x10, sizeof(newer_y));
	direct_frame.y = newer_y;
	stream_raw_pts = 7200U;
	(void)decode_held();
	CHECK(sdk_media_session_refresh(SESSION, 0U, &result) == SDK_STATUS_OK);
	CHECK(enqueue_job.layer == SDK_MEDIA_LAYER_SNAP_HELD_SOURCE);
	CHECK(enqueue_job.slot == 1U);
	job = enqueue_job;
	job.dst_addr = (uint32_t)(uintptr_t)second;
	direct_frame_valid = 0; /* the held copy is all it needs */
	CHECK(sdk_media_session_run_output(&job, &elapsed) == SDK_STATUS_OK);
	CHECK(memcmp(second, filtered, 4096) == 0);
	CHECK(memcmp(second, first, 4096) != 0);
	/* the change is at the unit's last column and row, not inside it */
	CHECK(pixel_at(second, 0, 0) == pixel_at(first, 0, 0));
	CHECK(pixel_at(second, 20, 2) == pixel_at(first, 20, 2));
	CHECK(pixel_at(second, 42, 0) != pixel_at(first, 42, 0));
	CHECK(pixel_at(second, 0, 5) != pixel_at(first, 0, 5));
	CHECK(pixel_at(second, 43, 0) == pixel_at(first, 43, 0));
	CHECK(memcmp(second + 6 * 128, first + 6 * 128, 26 * 128) == 0);
	/* the PRESENT's slot was not written again */
	CHECK(memcmp(first, first_copy, 4096) == 0);
	sdk_media_session_output_retired(SESSION, 1, 20U);

	/* a CONFIG without FILTER turns it off again for the next REFRESH */
	layer_config_raster(SDK_MEDIA_SUBPICTURE_HOLD_LAST, FILTER_RASTER);
	CHECK(sdk_media_session_refresh(SESSION, 0U, &result) == SDK_STATUS_OK);
	job = enqueue_job;
	job.dst_addr = (uint32_t)(uintptr_t)second;
	memset(second, 0, 4096);
	CHECK(sdk_media_session_run_output(&job, &elapsed) == SDK_STATUS_OK);
	CHECK(memcmp(second, sampled, 4096) == 0);
	sdk_media_session_output_retired(SESSION, 1, 30U);
	CHECK(sdk_media_session_close(SESSION, 0U, &result) == SDK_STATUS_OK);
	sdk_media_session_close_retired(SESSION);
	direct_frame_valid = 0;
	munmap(mem, 5 * 8192);
}

int main(void)
{
	if (mmap((void *)(uintptr_t)POOL_BASE, POOL_SIZE, PROT_READ | PROT_WRITE,
	         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
	         0) == MAP_FAILED)
		return 1;
	card_pool_init(&card_pool);
	card_pool_add_range(&card_pool, POOL_BASE, POOL_BASE + POOL_SIZE, 0);
	card_pool_open_range(&card_pool, 0);
	test_abi();
	test_overlay_session_is_unchanged();
	test_configure();
	test_present_requires_configuration();
	test_slots_alternate_and_pending();
	test_reconfigure();
	test_single_slot();
	test_queue_full_and_failures();
	test_core1_fault_clears_pending();
	test_run_output();
	test_commit_and_deferred_free();
	test_refused_enqueue_consumes_nothing();
	test_no_layer_job_is_unchanged();
	test_refresh();
	test_run_output_layer();
	test_refresh_after_filter_change();
	if (failures != 0) {
		printf("media_shared_output_test: %d failure(s) of %d checks\n",
		       failures, checks);
		return 1;
	}
	printf("media_shared_output_test: %d checks passed\n", checks);
	return 0;
}
