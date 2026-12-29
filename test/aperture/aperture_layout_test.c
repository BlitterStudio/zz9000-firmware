/*
 * Host tests for the aperture-relative Zorro II layout policy.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include "sdk_aperture_layout.h"
#include "mntzorro.h"

static int checks;
static int failures;

#define CHECK(expr) do { \
	checks++; \
	if (!(expr)) { \
		failures++; \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
	} \
} while (0)

static uint32_t end_of(const struct sdk_aperture_region *r)
{
	return r->base + r->size;
}

static void check_common(const struct sdk_aperture_layout *layout,
			 uint32_t aperture)
{
	CHECK(layout->aperture_size == aperture);
	CHECK(SDK_APERTURE_PROFILE_GENERATION(layout->profile) == 2U);
	CHECK(sdk_aperture_layout_validate(layout));
	CHECK(layout->framebuffer.base == 0x00010000U);
	CHECK(end_of(&layout->template_scratch) == layout->host_window.base);
	/* The 48 KiB direct-ring reservation is the fixed gap between the
	 * host heap and the audio scratch (generation 2). */
	CHECK(end_of(&layout->host_window) ==
	      layout->audio.base - SDK_AUDIO_DIRECT_RING_Z2_RESERVE_SIZE);
	CHECK(end_of(&layout->audio) == aperture);
	CHECK(layout->template_scratch.size == 0x00010000U);
	CHECK(layout->audio.size == 0x00010000U);
}

static void test_2m(void)
{
	struct sdk_aperture_layout layout;
	CHECK(sdk_aperture_layout_compute(0x00200000U, &layout));
	check_common(&layout, 0x00200000U);
	CHECK(layout.framebuffer.size == 0x001c0000U);
	CHECK(end_of(&layout.framebuffer) == 0x001d0000U);
	CHECK(layout.pip.size == 0U);
	CHECK(layout.template_scratch.base == 0x001d0000U);
	CHECK(layout.host_window.base == 0x001e0000U);
	CHECK(layout.host_window.size == 0x00004000U);
	CHECK(layout.audio.base == 0x001f0000U);
	CHECK(sdk_aperture_layout_info_word(&layout) == 0x5a020502U);
}

static void test_4m(void)
{
	struct sdk_aperture_layout layout;
	CHECK(sdk_aperture_layout_compute(0x00400000U, &layout));
	check_common(&layout, 0x00400000U);
	CHECK(layout.framebuffer.size == 0x00388000U);
	CHECK(layout.pip.base == 0x00398000U);
	CHECK(layout.pip.size == 0x00038000U);
	CHECK(end_of(&layout.pip) == layout.template_scratch.base);
	CHECK(layout.template_scratch.base == 0x003d0000U);
	CHECK(layout.host_window.base == 0x003e0000U);
	CHECK(layout.host_window.size == 0x00004000U);
	CHECK(layout.audio.base == 0x003f0000U);
	CHECK(sdk_aperture_layout_info_word(&layout) == 0x5a020704U);
}

static void test_8m(void)
{
	struct sdk_aperture_layout layout;
	CHECK(sdk_aperture_layout_compute(0x00800000U, &layout));
	check_common(&layout, 0x00800000U);
	CHECK(layout.framebuffer.size == 0x00770000U);
	CHECK(layout.pip.base == 0x00780000U);
	CHECK(layout.pip.size == 0x00040000U);
	CHECK(layout.template_scratch.base == 0x007c0000U);
	CHECK(layout.host_window.base == 0x007d0000U);
	CHECK(layout.host_window.size == 0x00014000U);
	CHECK(layout.audio.base == 0x007f0000U);
	CHECK(sdk_aperture_layout_info_word(&layout) == 0x5a020708U);
}

static void test_invalid_sizes_and_layouts(void)
{
	struct sdk_aperture_layout layout;
	const uint32_t invalid[] = {
		0U, 0x00100000U, 0x00300000U, 0x01000000U, UINT32_MAX
	};
	unsigned int i;

	for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
		CHECK(!sdk_aperture_layout_compute(invalid[i], &layout));
	CHECK(!sdk_aperture_layout_compute(0x00400000U, 0));

	CHECK(sdk_aperture_layout_compute(0x00400000U, &layout));
	layout.host_window.base = UINT32_MAX - 7U;
	layout.host_window.size = 16U;
	CHECK(!sdk_aperture_layout_validate(&layout));

	CHECK(sdk_aperture_layout_compute(0x00400000U, &layout));
	layout.pip.size += 1U;
	CHECK(!sdk_aperture_layout_validate(&layout));

	CHECK(sdk_aperture_layout_compute(0x00400000U, &layout));
	layout.framebuffer.size -= 0x1000U;
	CHECK(!sdk_aperture_layout_validate(&layout));

	CHECK(sdk_aperture_layout_compute(0x00400000U, &layout));
	layout.template_scratch.base = layout.pip.base;
	CHECK(!sdk_aperture_layout_validate(&layout));

	CHECK(sdk_aperture_layout_compute(0x00400000U, &layout));
	layout.audio.base = layout.aperture_size;
	CHECK(!sdk_aperture_layout_validate(&layout));
}

static void test_runtime_ack_gate(void)
{
	const struct sdk_aperture_layout *layout;

	sdk_aperture_runtime_init(0x00200000U, 0);
	layout = sdk_aperture_runtime_layout();
	CHECK(sdk_aperture_runtime_reported_size() == 0x00200000U);
	CHECK(sdk_aperture_runtime_diag_state() ==
	      SDK_APERTURE_DIAG_STATE_UNACKNOWLEDGED);
	CHECK(sdk_aperture_host_window_address() == 0U);
	CHECK(sdk_aperture_host_window_size() == 0U);
	CHECK(sdk_aperture_framebuffer_size() == 0x001c0000U);
	CHECK(sdk_aperture_gfxdata_address(0x033f0000U) == 0U);
	CHECK(sdk_aperture_mailbox_address() == 0U);
	/* The page is mapped at boot, before any driver can acknowledge. */
	CHECK(sdk_aperture_mailbox_page() == 0x003df000U);
	CHECK(sdk_aperture_runtime_ack());
	CHECK(sdk_aperture_runtime_diag_state() ==
	      SDK_APERTURE_DIAG_STATE_ACTIVE);
	CHECK(sdk_aperture_host_window_address() == 0x003d0000U);
	CHECK(sdk_aperture_host_window_size() == 0x00004000U);
	CHECK(sdk_aperture_framebuffer_size() == layout->framebuffer.size);
	CHECK(sdk_aperture_gfxdata_address(0x033f0000U) == 0x003c0000U);
	CHECK(sdk_aperture_mailbox_address() == 0x003df480U);

	sdk_aperture_runtime_init(0x00400000U, 0);
	CHECK(sdk_aperture_runtime_ack());
	CHECK(sdk_aperture_host_window_address() == 0x005d0000U);
	CHECK(sdk_aperture_gfxdata_address(0x033f0000U) == 0x005c0000U);
	CHECK(sdk_aperture_mailbox_address() == 0x005df480U);

	sdk_aperture_runtime_init(0x00800000U, 0);
	CHECK(sdk_aperture_runtime_ack());
	CHECK(sdk_aperture_host_window_address() == 0x009c0000U);
	CHECK(sdk_aperture_gfxdata_address(0x033f0000U) == 0x009b0000U);
	CHECK(sdk_aperture_mailbox_address() == 0x009df480U);

	sdk_aperture_runtime_init(0U, 1);
	CHECK(!sdk_aperture_runtime_ack());
	CHECK(sdk_aperture_runtime_is_zorro3());
	CHECK(!sdk_aperture_runtime_is_legacy());
	CHECK(sdk_aperture_runtime_diag_state() ==
	      SDK_APERTURE_DIAG_STATE_LEGACY);
	CHECK(sdk_aperture_gfxdata_address(0x033f0000U) == 0x033f0000U);
	CHECK(sdk_aperture_mailbox_address() == 0U);
	CHECK(sdk_aperture_mailbox_page() == 0U);

	sdk_aperture_runtime_init(0U, 0);
	CHECK(!sdk_aperture_runtime_is_zorro3());
	CHECK(sdk_aperture_runtime_is_legacy());
	CHECK(sdk_aperture_runtime_diag_state() ==
	      SDK_APERTURE_DIAG_STATE_LEGACY);
	CHECK(sdk_aperture_mailbox_address() == 0U);
	CHECK(sdk_aperture_mailbox_page() == 0U);

	sdk_aperture_runtime_init(0x00300000U, 0);
	CHECK(!sdk_aperture_runtime_is_zorro3());
	CHECK(!sdk_aperture_runtime_is_legacy());
	CHECK(sdk_aperture_runtime_flags() == 0U);
	CHECK(sdk_aperture_runtime_reported_size() == 0x00300000U);
	CHECK(sdk_aperture_runtime_diag_state() ==
	      SDK_APERTURE_DIAG_STATE_INVALID);
	CHECK(sdk_aperture_host_window_address() == 0U);
	CHECK(sdk_aperture_mailbox_address() == 0U);
	CHECK(sdk_aperture_mailbox_page() == 0U);
	CHECK(!sdk_aperture_runtime_ack());
}

/* REG7 carries capability bits above the Z2 aperture size: bits 30 (gamma
 * LUT) and 29 (scan-out format) on every current image, bit 31 (Fast RAM
 * base) on Z3 Fast-RAM images, bits 28 and 27 (memory write paths) on Z3
 * images and bit 26 (Zorro II write levels) on Z2 images. Firmware strips
 * them before sizing the aperture, so a Z2 image still gets its canonical
 * layout and an image with no size stays legacy. */
static void check_reg7_z2_layout(uint32_t aperture)
{
	struct sdk_aperture_layout expected;
	const struct sdk_aperture_layout *layout;
	uint32_t reg7 = aperture | MNTZORRO_CAP_GAMMA_LUT |
	                MNTZORRO_CAP_SCANOUT_FORMAT | MNTZORRO_CAP_Z2_WRITE_PATHS;

	CHECK(sdk_aperture_layout_compute(aperture, &expected));
	sdk_aperture_runtime_init(MNTZORRO_REG7_APERTURE_SIZE(reg7), 0);
	layout = sdk_aperture_runtime_layout();
	CHECK(sdk_aperture_runtime_reported_size() == aperture);
	CHECK(!sdk_aperture_runtime_is_legacy());
	CHECK(sdk_aperture_runtime_diag_state() ==
	      SDK_APERTURE_DIAG_STATE_UNACKNOWLEDGED);
	CHECK(layout->profile == expected.profile);
	CHECK(layout->aperture_size == expected.aperture_size);
	CHECK(layout->framebuffer.base == expected.framebuffer.base);
	CHECK(layout->framebuffer.size == expected.framebuffer.size);
	CHECK(layout->pip.base == expected.pip.base);
	CHECK(layout->pip.size == expected.pip.size);
	CHECK(layout->template_scratch.base == expected.template_scratch.base);
	CHECK(layout->template_scratch.size == expected.template_scratch.size);
	CHECK(layout->host_window.base == expected.host_window.base);
	CHECK(layout->host_window.size == expected.host_window.size);
	CHECK(layout->audio.base == expected.audio.base);
	CHECK(layout->audio.size == expected.audio.size);
	CHECK(sdk_aperture_runtime_ack());
}

static void test_reg7_capability_bits(void)
{
	CHECK(MNTZORRO_REG7_CAPABILITY_MASK == 0xfc000000UL);
	CHECK(MNTZORRO_CAP_Z2_WRITE_PATHS == 0x04000000UL);
	CHECK((SDK_APERTURE_BYTES_8M & MNTZORRO_REG7_CAPABILITY_MASK) == 0U);

	check_reg7_z2_layout(SDK_APERTURE_BYTES_2M);
	CHECK(sdk_aperture_host_window_address() == 0x003d0000U);
	check_reg7_z2_layout(SDK_APERTURE_BYTES_4M);
	CHECK(sdk_aperture_host_window_address() == 0x005d0000U);

	/* A Z2 image reporting no aperture size stays on the legacy path. */
	sdk_aperture_runtime_init(
		MNTZORRO_REG7_APERTURE_SIZE(MNTZORRO_CAP_GAMMA_LUT |
		                            MNTZORRO_CAP_SCANOUT_FORMAT |
		                            MNTZORRO_CAP_Z2_WRITE_PATHS), 0);
	CHECK(sdk_aperture_runtime_reported_size() == 0U);
	CHECK(sdk_aperture_runtime_is_legacy());
	CHECK(sdk_aperture_runtime_diag_state() ==
	      SDK_APERTURE_DIAG_STATE_LEGACY);
	CHECK(!sdk_aperture_runtime_ack());

	/* zorro3-aga: every capability bit, no Z2 aperture. */
	sdk_aperture_runtime_init(MNTZORRO_REG7_APERTURE_SIZE(
		MNTZORRO_CAP_Z3_FASTRAM_DDR_2FE00000 | MNTZORRO_CAP_GAMMA_LUT |
		MNTZORRO_CAP_SCANOUT_FORMAT | MNTZORRO_CAP_Z3_WRITE_PATHS |
		MNTZORRO_CAP_Z3_EARLY), 1);
	CHECK(sdk_aperture_runtime_reported_size() == 0U);
	CHECK(sdk_aperture_runtime_is_zorro3());
	CHECK(!sdk_aperture_runtime_is_legacy());
}

/* The Zorro II write level (safe 0, fast 1, fastest 3) goes to REG6 bits 2:1.
 * The other bits are the firmware's own and stay, and a bitstream without the
 * capability gets the word back unchanged. */
static void test_reg6_z2_write_bits(void)
{
	const uint32_t cap = MNTZORRO_CAP_Z2_WRITE_PATHS | SDK_APERTURE_BYTES_4M;
	const uint32_t others = ~(uint32_t)0x6U;

	CHECK(mntzorro_ctrl6_with_z2_write(0U, cap, 0U) == 0U);
	CHECK(mntzorro_ctrl6_with_z2_write(0U, cap, 1U) == 0x2U);
	CHECK(mntzorro_ctrl6_with_z2_write(0U, cap, 3U) == 0x6U);
	CHECK(mntzorro_ctrl6_with_z2_write(0xffffffffU, cap, 0U) == others);
	CHECK(mntzorro_ctrl6_with_z2_write(others, cap, 1U) == (others | 0x2U));
	CHECK(mntzorro_ctrl6_with_z2_write(0x7U, cap, 1U) == 0x3U);
	CHECK(mntzorro_ctrl6_with_z2_write(0x1U,
		MNTZORRO_CAP_Z3_WRITE_PATHS | MNTZORRO_CAP_Z3_EARLY, 3U) == 0x1U);
	CHECK(mntzorro_ctrl6_with_z2_write(0x1U, SDK_APERTURE_BYTES_2M, 3U) ==
	      0x1U);
}

/* Direct-ring grant geometry (U2): capacities are whole 3840-byte
 * periods, control blocks are 64-byte aligned and non-overlapping, the
 * Z2 leftover makes a second grant arithmetically impossible, and the
 * reservation equals the canonical layout gap on every Z2 profile.
 * The +0x80 control stride mirrors SDK_AUDIO_RING_CONTROL_SIZE in
 * sdk_mailbox.h (not included here: the ABI header's payload-size
 * assertions are owned by the direct-ring ABI unit). */
static void test_direct_ring_geometry(void)
{
	struct sdk_aperture_layout layout;

	CHECK(SDK_AUDIO_DIRECT_RING_Z3_SLOTS == 2U);
	CHECK(SDK_AUDIO_DIRECT_RING_Z2_SLOTS == 1U);

	CHECK(SDK_AUDIO_DIRECT_RING_Z3_CONTROL1_ADDRESS == 0x081c0000UL);
	CHECK(SDK_AUDIO_DIRECT_RING_Z3_RING1_ADDRESS == 0x081c0080UL);
	CHECK(SDK_AUDIO_DIRECT_RING_Z3_CONTROL2_ADDRESS == 0x081d0000UL);
	CHECK(SDK_AUDIO_DIRECT_RING_Z3_RING2_ADDRESS == 0x081d0080UL);
	CHECK(SDK_AUDIO_DIRECT_RING_Z3_CAPACITY_BYTES == 61440U);
	CHECK((SDK_AUDIO_DIRECT_RING_Z3_CAPACITY_BYTES % 3840U) == 0U);
	CHECK((SDK_AUDIO_DIRECT_RING_Z3_CONTROL1_ADDRESS % 64U) == 0U);
	CHECK((SDK_AUDIO_DIRECT_RING_Z3_CONTROL2_ADDRESS % 64U) == 0U);
	CHECK((SDK_AUDIO_DIRECT_RING_Z3_RING1_ADDRESS % 64U) == 0U);
	CHECK((SDK_AUDIO_DIRECT_RING_Z3_RING2_ADDRESS % 64U) == 0U);
	CHECK(SDK_AUDIO_DIRECT_RING_Z3_RING1_ADDRESS +
	      SDK_AUDIO_DIRECT_RING_Z3_CAPACITY_BYTES <=
	      SDK_AUDIO_DIRECT_RING_Z3_CONTROL2_ADDRESS);
	CHECK(SDK_AUDIO_DIRECT_RING_Z3_RING2_ADDRESS +
	      SDK_AUDIO_DIRECT_RING_Z3_CAPACITY_BYTES <=
	      SDK_AUDIO_DIRECT_RING_Z3_RESERVE_END);

	/* Z2 static 4 MB fallback: board control 0x3E4000, ring 0x3E4080. */
	CHECK(SDK_AUDIO_DIRECT_RING_Z2_CONTROL_ADDRESS - 0x001f0000UL ==
	      0x003e4000UL);
	CHECK(SDK_AUDIO_DIRECT_RING_Z2_RING_ADDRESS - 0x001f0000UL ==
	      0x003e4080UL);
	CHECK(SDK_AUDIO_DIRECT_RING_Z2_CAPACITY_BYTES == 46080U);
	CHECK((SDK_AUDIO_DIRECT_RING_Z2_CAPACITY_BYTES % 3840U) == 0U);
	CHECK((SDK_AUDIO_DIRECT_RING_Z2_CONTROL_ADDRESS % 64U) == 0U);
	CHECK((SDK_AUDIO_DIRECT_RING_Z2_RING_ADDRESS % 64U) == 0U);
	CHECK(SDK_AUDIO_DIRECT_RING_Z2_RING_ADDRESS +
	      SDK_AUDIO_DIRECT_RING_Z2_CAPACITY_BYTES <=
	      SDK_AUDIO_DIRECT_RING_Z2_RESERVE_END);
	CHECK(SDK_AUDIO_DIRECT_RING_Z2_RESERVE_SIZE - 0x80U -
	      SDK_AUDIO_DIRECT_RING_Z2_CAPACITY_BYTES < 0x80U + 3840U);

	CHECK(sdk_aperture_layout_compute(0x00200000U, &layout));
	CHECK(layout.audio.base - SDK_AUDIO_DIRECT_RING_Z2_RESERVE_SIZE ==
	      end_of(&layout.host_window));
	CHECK(sdk_aperture_layout_compute(0x00400000U, &layout));
	CHECK(layout.audio.base - SDK_AUDIO_DIRECT_RING_Z2_RESERVE_SIZE ==
	      end_of(&layout.host_window));
	CHECK(sdk_aperture_layout_compute(0x00800000U, &layout));
	CHECK(layout.audio.base - SDK_AUDIO_DIRECT_RING_Z2_RESERVE_SIZE ==
	      end_of(&layout.host_window));
}

/* The Zorro II SDK mailbox sits in the reservation tail the single grant
 * leaves free, and the one page firmware maps non-cacheable for it holds
 * nothing but that tail and the end of the grant's ring: never the host
 * window, template scratch or audio scratch the ARM keeps cached. */
static void check_z2_mailbox_placement(uint32_t aperture)
{
	const struct sdk_aperture_layout *layout;
	uint32_t mailbox;
	uint32_t mailbox_end;
	uint32_t grant_end;
	uint32_t page;

	sdk_aperture_runtime_init(aperture, 0);
	page = sdk_aperture_mailbox_page() - 0x001f0000U;
	CHECK(sdk_aperture_runtime_ack());
	CHECK(sdk_aperture_mailbox_page() - 0x001f0000U == page);
	layout = sdk_aperture_runtime_layout();
	mailbox = sdk_aperture_mailbox_address() - 0x001f0000U;
	mailbox_end = mailbox + SDK_MAILBOX_Z2_SIZE;
	grant_end = layout->audio.base - SDK_AUDIO_DIRECT_RING_Z2_RESERVE_SIZE +
		0x80U + SDK_AUDIO_DIRECT_RING_Z2_CAPACITY_BYTES;
	CHECK(page == ((mailbox_end - 1U) & ~(SDK_MAILBOX_Z2_PAGE_SIZE - 1U)));

	CHECK((mailbox % 64U) == 0U);
	CHECK(mailbox >= grant_end);
	CHECK(mailbox_end == layout->audio.base);
	CHECK((mailbox & ~(SDK_MAILBOX_Z2_PAGE_SIZE - 1U)) == page);
	CHECK(page >= end_of(&layout->host_window));
	CHECK(page + SDK_MAILBOX_Z2_PAGE_SIZE == layout->audio.base);
}

static void test_z2_mailbox_placement(void)
{
	/* 128-byte descriptor plus two rings of 64-byte entries. */
	CHECK(SDK_MAILBOX_Z2_SIZE ==
	      128U + 2U * SDK_MAILBOX_Z2_RING_ENTRIES * 64U);
	/* Deeper than the 16-request pipelines zz9k-bench and the crypto batch
	 * keep in flight: a ring holds entries - 1 requests. */
	CHECK(SDK_MAILBOX_Z2_RING_ENTRIES - 1U >= 16U);
	check_z2_mailbox_placement(0x00200000U);
	check_z2_mailbox_placement(0x00400000U);
	check_z2_mailbox_placement(0x00800000U);
}

int main(void)
{
	test_2m();
	test_4m();
	test_8m();
	test_invalid_sizes_and_layouts();
	test_runtime_ack_gate();
	test_reg7_capability_bits();
	test_reg6_z2_write_bits();
	test_direct_ring_geometry();
	test_z2_mailbox_placement();
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
