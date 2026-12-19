#ifndef ZZ_VIDEO_H
#define ZZ_VIDEO_H

#include <stdint.h>

#include "zz_regs.h"
#include "zz_video_modes.h"
#include "video_scale.h"

#define MNTVF_OP_UNUSED 12
#define MNTVF_OP_SPRITE_XY 13
#define MNTVF_OP_SPRITE_ADDR 14
#define MNTVF_OP_SPRITE_DATA 15
#define MNTVF_OP_MAX 6
#define MNTVF_OP_HS 7
#define MNTVF_OP_VS 8
#define MNTVF_OP_POLARITY 10
#define MNTVF_OP_SCALE 4
#define MNTVF_OP_DIMENSIONS 2
/* OP_DIMENSIONS bit 15 marks a larger output canvas. Its first
 * OP_VIEWPORT_SIZE_COMMIT establishes the content pitch; later viewport
 * commits resize the visible area without changing the framebuffer stride. */
#define MNTVF_DIMENSIONS_VIEWPORT_CONTAINER_FLAG (1U << 15)
#define MNTVF_OP_COLORMODE 1
/* Palette writes carry the entry in bits 31:24 and its colour below. */
#define MNTVF_OP_PALETTE 3
#define MNTVF_OP_REPORT_LINE 17
#define MNTVF_OP_PALETTE_SEL 18
#define MNTVF_OP_PALETTE_HI 19
/* Videocap sampler control, snooped by mntzorro.v (the video formatter
 * declares op 16 as ignored). Live-capable bitstreams route this packed
 * command through the shared acknowledged, frame-boundary RTL engine;
 * older bitstreams ignore it and expose no live-control capability.
 *   [1:0]   sample mode: 0=average pair, 1=even sample, 2=odd sample
 *   [2]     full-width (28 MHz) capture
 *   [15:4]  horizontal crop origin, in 28 MHz samples
 *   [27:16] vertical crop origin, in captured lines
 *   [28]    horizontal crop is automatic
 *   [29]    vertical crop is automatic
 *   [30]    reserved, zero
 *   [31]    width-only update (ARM-private): the control engine applies
 *           [2] on top of the applied sampler configuration and ignores
 *           every other field; the staged Zorro bank keeps this bit zero
 */
#define MNTVF_OP_VIDEOCAP 16
/* A missing or invalid CFG profile must keep the monitor-safe legacy output:
 * filtered capture scaled to 800x600 at 60 Hz. Full-width profiles set this
 * bit explicitly through videocap_shres. */
#define VIDEOCAP_FULL_WIDTH_DEFAULT 0
#define VIDEOCAP_CROP_H_COMPAT 188U
#define VIDEOCAP_CROP_V_COMPAT 26U
#define VIDEOCAP_CROP_H_AUTO_FLAG (1U << 28)
#define VIDEOCAP_CROP_V_AUTO_FLAG (1U << 29)

static inline uint32_t videocap_control_pack(uint32_t sample,
		uint32_t full_width, uint32_t crop_h, uint32_t crop_v,
		uint32_t crop_h_present, uint32_t crop_v_present)
{
	uint32_t packed_crop_h = crop_h_present ?
		(crop_h & 0x0fffU) : VIDEOCAP_CROP_H_COMPAT;
	uint32_t packed_crop_v = crop_v_present ?
		(crop_v & 0x0fffU) : VIDEOCAP_CROP_V_COMPAT;
	uint32_t data = (packed_crop_v << 16) | (packed_crop_h << 4) |
		((full_width & 1U) << 2) | (sample & 3U);

	if (!crop_h_present)
		data |= VIDEOCAP_CROP_H_AUTO_FLAG;
	if (!crop_v_present)
		data |= VIDEOCAP_CROP_V_AUTO_FLAG;

	return data;
}

/* Width-only control word for MNTVF_OP_VIDEOCAP: flips the sampler's
 * full-width bit through the acknowledged control engine while it
 * preserves the live sample/crop configuration. Used when a runtime-
 * selected output profile needs a capture width the boot-time CFG word
 * never established (or must drop again when leaving that profile). */
#define VIDEOCAP_WIDTH_ONLY_FLAG (1U << 31)
#define ZZ_VCAP_GEOMETRY_STATUS_APPLIED_VALID 1U
#define ZZ_VCAP_GEOMETRY_STATUS_PENDING       2U
#define ZZ_VCAP_GEOMETRY_STATUS_REJECTED      4U

static inline uint32_t videocap_control_width_only(uint32_t full_width)
{
	return VIDEOCAP_WIDTH_ONLY_FLAG | ((full_width & 1U) << 2);
}
// decoded by mntzorro.v (snooped off the op stream, like OP_VIDEOCAP),
// not by the video formatter: data[1:0] = scanline mode, data[2] = parity
#define MNTVF_OP_SCANLINES 20
#define MNTVF_OP_DPMS 21
#define MNTVF_OP_OVERLAY_CTRL 22
#define MNTVF_OP_OVERLAY_POS 23
#define MNTVF_OP_OVERLAY_SIZE 24
#define MNTVF_OP_OVERLAY_KEY 25
#define MNTVF_OP_OVERLAY_SOURCE_SIZE 26
#define MNTVF_OP_OVERLAY_FRAME 27
#define MNTVF_OP_VIEWPORT_POS 28
#define MNTVF_OP_VIEWPORT_SIZE_COMMIT 29
#define MNTVF_OP_SOURCE_SYNC 30
/* Runtime capture-phase control, snooped by mntzorro.v (the video
 * formatter ignores it). data[15:0] is a SIGNED step count in the MMCM
 * fine phase domain: one step moves the E7M-locked capture clocks by
 * 1/56 of the VCO period (~78 ps; 448 steps = one capture-clock turn),
 * relative to the routed build phase. Valid range -255..255; out-of-range
 * commits set the error bit in the VCAP_PHASE_STATUS register and move
 * nothing. Diagnostic bitstreams expose the same engine through the
 * direct-register window at 0x0240..0x024e. */
#define MNTVF_OP_VIDEOCAP_PHASE 31

/* C28-input MMCM phase offset, signed 16-bit steps relative to the routed
 * default. The C28 clock has 1792 fine steps per capture period; canonical
 * range -896..895. C28 bitstreams accept this op and ignore legacy op 31;
 * legacy bitstreams ignore this op. Stored legacy values are never scaled
 * or reinterpreted as a C28 calibration. */
#define MNTVF_OP_VIDEOCAP_C28_PHASE 32

/* ARM-only capture backing selection. `video_formatter_write()` sends the
 * allocated DDR base as the payload; RTL accepts only nonzero 64-byte-aligned
 * bases and stops writeback after reset until this is sent again. */
#define MNTVF_OP_VIDEOCAP_ADDRESS 33

/* Per-channel output gamma LUT entry load, decoded by video_formatter.v.
 * One entry per word: [7:0] index, [15:8] red, [23:16] green, [31:24]
 * blue. The table powers up as identity; bitstreams without the stage
 * ignore the op. 256 writes load a complete curve. */
#define MNTVF_OP_GAMMA 34

/* OP_COLORMODE value 4 (REG7 bit MNTZORRO_CAP_SCANOUT_FORMAT): scan out a
 * 16-bit frame buffer as big-endian RGB 4-4-4-4. Values 0-3 are the
 * MNTVA_COLOR_* modes. Only video_set_scanout_format sends it; a bitstream
 * without the capability bit must never see it. */
#define MNTVF_CMODE_4444 4

enum zz_dpms_level {
	ZZ_DPMS_ON,
	ZZ_DPMS_STANDBY,
	ZZ_DPMS_SUSPEND,
	ZZ_DPMS_OFF,
};

struct ZZ_VIDEO_STATE {
	uint32_t* framebuffer;

	int video_mode;
	int colormode;
	int scalemode;

	uint32_t vmode_hsize;
	uint32_t vmode_vsize;
	uint32_t vmode_hdiv;
	uint32_t vmode_vdma_rows;

	int videocap_video_mode;
	int videocap_video_mode_applied;
	int videocap_output_profile_requested;
	int videocap_output_profile_applied;
	int videocap_full_width_applied;
	int videocap_ns_vsync_applied;

	/* Host-visible backing selected for capture writeback. The RTL clears
	 * its address-valid latch on reset; `videocap_backing_programmed` stays
	 * clear until the Zorro reset state has exited and firmware arms it. */
	uint32_t videocap_backing_address;
	uint8_t videocap_backing_programmed;

	int interlace_old;
	int videocap_ntsc_old;
	int videocap_shres_old;
	int videocap_source_class_old;   /* status [12:10]: doubled / short / tall */
	int videocap_enabled_old;
	struct video_videocap_detection_state videocap_detection;
	/* Manual capture-window overrides (0 = automatic): set from
	 * ZZ9000.CFG at boot and by CARD_FEATURE_VIDEOCAP_GEOMETRY at
	 * runtime; the ISR letterboxes the smaller window at the next
	 * stable vblank. */
	uint32_t videocap_width_override;
	uint32_t videocap_height_override;
	uint16_t videocap_geometry_requested_width;
	uint16_t videocap_geometry_requested_height;
	uint16_t videocap_geometry_applied_width;
	uint16_t videocap_geometry_applied_height;
	uint16_t videocap_geometry_request_serial;
	uint16_t videocap_geometry_applied_serial;
	uint8_t videocap_geometry_applied_valid;
	uint8_t videocap_geometry_rejected;
	uint16_t split_request_pos;
	uint16_t split_pos;
	uint32_t bgbuf_offset;

	uint32_t framebuffer_pan_offset;
	uint32_t framebuffer_pan_width;
	/* Last pan the host driver set for its RTG screen. Capture owns
	 * framebuffer_pan_* while it is displayed; leaving capture restores
	 * these, because P96 may pan its screen before it switches the
	 * monitor back to RTG. */
	uint32_t host_pan_offset;
	uint32_t host_pan_width;
	uint8_t scandoubler_mode_adjust;

	int sprite_showing;
	int16_t sprite_x;
	int16_t sprite_x_adj;
	int16_t sprite_x_base;
	int16_t sprite_y;
	int16_t sprite_y_adj;
	int16_t sprite_y_base;
	int16_t sprite_x_offset;
	int16_t sprite_y_offset;
	uint8_t sprite_width;
	uint8_t sprite_height;
	uint32_t sprite_colors[4];

	uint8_t card_feature_enabled[CARD_FEATURE_NUM];
};

struct ZZ_VIDEO_STATE* video_init();
void video_reset();

/* Reserve host-visible capture backing after surface_allocator_init(). This
 * only allocates the range; capture stays inactive until it is armed. */
int video_videocap_backing_reserve(void);
/* Program MNTVF_OP_VIDEOCAP_ADDRESS once for a reserved backing after the
 * Zorro FSM exits reset. Safe to repeat. */
int video_videocap_backing_arm(void);

/* Output gamma (REG_ZZ_GAMMA, config keys ZZ_CONFIG_KEY_GAMMA and
 * ZZ_CONFIG_KEY_GAMMA_BOOT): loads the formatter LUT. video_set_gamma takes
 * hundredths, where 0 switches the filter off (identity curve); it returns 0
 * when the loaded bitstream lacks the LUT stage or the value is out of range.
 * video_gamma_query reports the applied value, 0 when unsupported.
 *
 * The boot gamma is what an Amiga reset restores (video_reset): the
 * ZZ9000.CFG gamma applied at card boot, else identity. Runtime changes last
 * until the next Amiga reset. video_set_gamma_boot is video_set_gamma that
 * also records its value as the boot gamma; card boot calls it for the CFG
 * value, and it leaves the boot gamma at identity when it returns 0.
 * video_gamma_boot_query reports the boot gamma, 0 when unsupported. */
int video_set_gamma(uint16_t gamma_hundredths);
int video_set_gamma_boot(uint16_t gamma_hundredths);
uint16_t video_gamma_query(uint16_t *present);
uint16_t video_gamma_boot_query(uint16_t *present);

/* Scan-out format override (REG_ZZ_SCANOUT_FORMAT, config key
 * ZZ_CONFIG_KEY_SCANOUT_FORMAT, docs/scanout-format.md). Takes a
 * ZZ_SCANOUT_FORMAT_* value and returns 1 when it was applied, 0 when it
 * was ignored. The override lives in the formatter only: vs.colormode keeps
 * the mode's own colour format. Every mode set and every Amiga reset
 * clears it. video_scanout_format_query reports the supported-format
 * bitmask and sets *present when the loaded bitstream supports any. */
int video_set_scanout_format(uint16_t format);
uint16_t video_scanout_format_query(uint16_t *present);

/* Runtime RTG scanout-geometry diagnostics (config keys 21-25):
 * value of a diagnostic key from the last video_mode_init snapshot. */
uint16_t video_rtg_diag_value(uint16_t key, uint16_t *present);
/* Low word of REG_ZZ_AAR_SCANOUT_BLANK for a zstate sampled in core 0's
 * main loop (scanout_blank.h). Call only from core 0. */
uint16_t video_scanout_blank_in_us(uint32_t zstate);
/* Last VDMA span including stride gaps, and the other origin when split. */
void video_get_scanout_span(uint32_t *address, uint32_t *bytes, uint32_t *split_address);
void isr_video(void *dummy);
void video_mode_init(int mode, int scalemode, int colormode);
void video_set_dpms(uint8_t level);
int video_set_videocap_video_mode(uint32_t mode);
int video_set_videocap_vsync(uint32_t setting);
int video_set_videocap_geometry(uint16_t width, uint16_t height);
void video_reject_videocap_geometry(void);
uint16_t video_videocap_geometry_value(uint16_t key, uint16_t *present);
uint32_t video_firmware_capabilities(void);
void hw_sprite_show(int show);
void update_hw_sprite(uint8_t *data, int double_sprite, int hires_sprite);
void update_hw_sprite_clut(uint8_t *data_, uint8_t *colors, uint16_t w, uint16_t h, uint8_t keycolor);
void update_hw_sprite_pos(void);
void _update_hw_sprite_pos(int16_t x, int16_t y);
void clip_hw_sprite(int16_t offset_x, int16_t offset_y);
void clear_hw_sprite();
struct zz_video_mode* get_custom_video_mode_ptr(int custom_video_mode);

/* Staged custom-modeline transaction over the CVMODE registers
 * (zz_custom_mode.h contract). SELECT(slot) with ZZ_CUSTOM_MODE_SLOT
 * begins a fresh transaction and resets the status to IDLE; unknown
 * selects or params poison it until the next SELECT. Commit applies
 * slot | (color << 8) with no inherited scale and returns/keeps the
 * ZZ_CUSTOM_STATUS_* word for the 0x58 read group. */
void video_custom_select(uint16_t slot);
void video_custom_set_param(uint16_t param);
void video_custom_set_value(uint16_t value);
uint16_t video_custom_commit(uint16_t commit_word);
uint16_t video_custom_status(void);

struct ZZ_VIDEO_STATE* video_get_state();
void video_formatter_write(uint32_t data, uint16_t op);

/* Raw REG_ZZ_PAN values the RTG driver writes when it switches to the
 * native (capture) display (zz_vcap_native_pan_offset). They name the old
 * fixed capture area, not an RTG screen: capture derives its own origin
 * from the allocated backing, so these never become the host pan. */
#define VIDEOCAP_NATIVE_PAN_LEGACY_BASE   0x00e00000U
#define VIDEOCAP_NATIVE_PAN_LEGACY_TUNED  0x00dff2f8U

#endif
