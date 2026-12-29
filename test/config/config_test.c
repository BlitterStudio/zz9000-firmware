/*
 * Host unit tests for the ZZ9000.CFG parser/loader (zz_config.c).
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Build/run: make -C test/config test
 */

#include <stdio.h>
#include <string.h>
#include <ff.h>
#include "zz_config.h"
#include "zz_video_modes.h"

/* ---- FatFs mock backend ------------------------------------------- */

static const char *mock_file = NULL;
static const char *mock_bak_file = NULL;
static const char *mock_open_file = NULL;
static FRESULT mock_mount_fr = FR_OK;
static int mounts = 0;

void mock_set_file(const char *contents) { mock_file = contents; }
void mock_set_bak_file(const char *contents) { mock_bak_file = contents; }
void mock_set_mount_result(FRESULT fr) { mock_mount_fr = fr; }
int mock_mount_balance(void) { return mounts; }

/* sd_boot_deadline stubs: the ARM implementation (XTime-based) lives
 * in the firmware build only; the host tests provide the state the
 * bounded loader reads. */
volatile uint64_t sd_boot_deadline_xtime;
volatile uint8_t sd_boot_deadline_fired;
static int fire_on_mount;
static FRESULT mock_open_fr = FR_OK;

void mock_set_fire_on_mount(int on) { fire_on_mount = on; }
void mock_set_open_result(FRESULT fr) { mock_open_fr = fr; }

void sd_boot_deadline_arm(uint32_t ms) { (void)ms; sd_boot_deadline_fired = 0; }
int sd_boot_deadline_expired_now(void) { return 0; }
void sd_boot_deadline_disarm(void) {}

FRESULT f_mount(FATFS *fs, const char *path, unsigned char opt) {
    (void)path; (void)opt;
    if (fs == NULL) { mounts--; return FR_OK; }   /* unregister */
    if (fire_on_mount) sd_boot_deadline_fired = 1;
    if (mock_mount_fr != FR_OK) return mock_mount_fr;
    mounts++;
    return FR_OK;
}

FRESULT f_open(FIL *fp, const char *path, unsigned char mode) {
    (void)mode;
    if (mock_open_fr != FR_OK) return mock_open_fr;
    mock_open_file = NULL;
    if (strcmp(path, "0:/" ZZ_CONFIG_FILENAME) == 0)
        mock_open_file = mock_file;
    else if (strcmp(path, "0:/ZZ9000.BAK") == 0)
        mock_open_file = mock_bak_file;
    if (!mock_open_file) return FR_NO_FILE;
    fp->pos = 0;
    return FR_OK;
}

FRESULT f_read(FIL *fp, void *buff, UINT btr, UINT *br) {
    size_t len = strlen(mock_open_file);
    size_t left = len - fp->pos;
    UINT n = (left < btr) ? (UINT)left : btr;
    memcpy(buff, mock_open_file + fp->pos, n);
    fp->pos += n;
    *br = n;
    return FR_OK;
}


/* Write-side FatFs stubs: zz_config.c's save path references them;
 * these tests never exercise it. */
FRESULT f_write(FIL *fp, const void *buff, UINT btw, UINT *bw)
{
    (void)fp; (void)buff; (void)btw;
    *bw = 0;
    return FR_DENIED;
}

FRESULT f_sync(FIL *fp) { (void)fp; return FR_OK; }

FRESULT f_unlink(const char *path) { (void)path; return FR_NO_FILE; }

FRESULT f_rename(const char *path_old, const char *path_new)
{
    (void)path_old; (void)path_new;
    return FR_OK;
}
FRESULT f_close(FIL *fp) { (void)fp; return FR_OK; }

/* ---- tiny test harness --------------------------------------------- */

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ---- tests ---------------------------------------------------------- */

static int parse_str(const char *text) {
    return zz_config_parse(text, (unsigned)strlen(text));
}

static void test_full_valid_file(void) {
    zz_config_reset();
    int n = parse_str(
        "# full config\n"
        "videocap_mode = pal\n"
        "nonstandard_vsync = pal\n"
        "scanline_mode = 2\n"
        "scanline_parity = 1\n"
        "int2 = on\n"
        "mac = 68:82:F2:12:34:56\n"
        "hdf = games.hdf\n"
        "offscreen_bitmaps = off\n"
        "yuv_rect = off\n"
        "video_overlay = off\n");
    const struct zz_config *c = zz_config_get();
    CHECK(n == 9);
    CHECK(c->videocap_mode_present && c->videocap_mode == ZZVMODE_720x576);
    CHECK(c->ns_vsync_present && c->ns_vsync == 1);
    CHECK(c->scanline_mode_present && c->scanline_mode == 2);
    CHECK(c->scanline_parity_present && c->scanline_parity == 1);
    CHECK(c->int2_present && c->int2 == 1);
    CHECK(c->mac_present);
    CHECK(c->mac[0] == 0x68 && c->mac[1] == 0x82 && c->mac[2] == 0xF2);
    CHECK(c->mac[3] == 0x12 && c->mac[4] == 0x34 && c->mac[5] == 0x56);
    CHECK(c->hdf_present && strcmp(c->hdf_path, "0:/games.hdf") == 0);
    CHECK(c->offscreen_bitmaps_present && c->offscreen_bitmaps == 0);
    CHECK(c->video_overlay_present && c->video_overlay == 0);
}

static void test_defaults_absent(void) {
    zz_config_reset();
    const struct zz_config *c = zz_config_get();
    CHECK(!c->loaded);
    CHECK(c->videocap_output_profile == ZZ_VIDEOCAP_OUTPUT_FULL_60);
    CHECK(!c->videocap_mode_present);
    CHECK(!c->videocap_shres_present);
    CHECK(!c->videocap_crop_h_present);
    CHECK(!c->videocap_crop_v_present);
    CHECK(!c->ns_vsync_present);
    CHECK(!c->scanline_mode_present);
    CHECK(!c->scanline_parity_present);
    CHECK(!c->int2_present);
    CHECK(!c->mac_present);
    CHECK(!c->hdf_present);
    CHECK(!c->offscreen_bitmaps_present);
    CHECK(!c->video_overlay_present);
}

static void test_case_whitespace_comments(void) {
    zz_config_reset();
    const char *text =
        "\r\n"
        "  ; leading comment\r\n"
        "\tVIDEOCAP_MODE\t=  800X600  # trailing comment\r\n"
        "NonStandard_VSync=NTSC\r\n"
        "scanline_mode=3;comment\r\n";
    int n = parse_str(text);
    const struct zz_config *c = zz_config_get();
    CHECK(n == 3);
    CHECK(c->videocap_mode == ZZVMODE_800x600);
    CHECK(c->ns_vsync == 2);
    CHECK(c->scanline_mode == 3);
}

static void test_videocap_aliases(void) {
    zz_config_reset();
    parse_str("videocap_mode = 720x576\n");
    CHECK(zz_config_get()->videocap_mode == ZZVMODE_720x576);
    CHECK(zz_config_get()->videocap_shres_present);
    CHECK(zz_config_get()->videocap_shres == 0);

    zz_config_reset();
    parse_str("videocap_mode = 800x600\n");
    CHECK(zz_config_get()->videocap_shres_present);
    CHECK(zz_config_get()->videocap_shres == 0);

    zz_config_reset();
    parse_str("videocap_mode = pal\n"
              "videocap_shres = full\n");
    CHECK(zz_config_get()->videocap_shres == 1);

    zz_config_reset();
    parse_str("videocap_shres = full\n"
              "videocap_mode = pal\n");
    CHECK(zz_config_get()->videocap_shres == 0);

    zz_config_reset();
    parse_str("nonstandard_vsync = on\n");
    CHECK(zz_config_get()->ns_vsync == 1);

    zz_config_reset();
    parse_str("nonstandard_vsync = off\n");
    CHECK(zz_config_get()->ns_vsync_present);
    CHECK(zz_config_get()->ns_vsync == 0);
}

static void check_videocap_profile(const char *name, uint16_t mode,
        uint16_t full, uint16_t vsync) {
    char line[96];
    const struct zz_config *c;

    zz_config_reset();
    snprintf(line, sizeof(line), "videocap_profile = %s\n", name);
    CHECK(parse_str(line) == 1);
    c = zz_config_get();
    CHECK(c->videocap_mode_present && c->videocap_mode == mode);
    CHECK(c->videocap_shres_present && c->videocap_shres == full);
    CHECK(c->ns_vsync_present && c->ns_vsync == vsync);
}

static void test_videocap_profiles(void) {
    uint16_t present;

    check_videocap_profile("full_60", ZZVMODE_800x600, 1, 0);
    check_videocap_profile("full_exact", ZZVMODE_800x600, 1, 1);
    check_videocap_profile("filtered_60", ZZVMODE_800x600, 0, 0);
    check_videocap_profile("filtered_pal", ZZVMODE_720x576, 0, 0);
    check_videocap_profile("filtered_pal_exact", ZZVMODE_720x576, 0, 1);
    check_videocap_profile("filtered_ntsc_exact", ZZVMODE_720x576, 0, 2);

    zz_config_reset();
    CHECK(parse_str("ViDeOcAp_PrOfIlE = CeNtErEd_1080P_60\n") == 1);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60);
    CHECK(zz_config_get()->videocap_mode == ZZVMODE_800x600);
    CHECK(zz_config_get()->videocap_shres == 1);
    CHECK(zz_config_get()->ns_vsync == 0);
    present = 0;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_MODE, &present) ==
          ZZVMODE_1920x1080_60);
    CHECK(present);

    /* The driver must recover MATCH from the boot query, not silently
     * replace it with the fixed centered 60 Hz profile. */
    zz_config_reset();
    CHECK(parse_str("videocap_profile = centered_1080p_match\n") == 1);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_MATCH);
    CHECK(zz_config_get()->videocap_mode == ZZVMODE_800x600);
    CHECK(zz_config_get()->videocap_shres == 1);
    CHECK(zz_config_get()->ns_vsync == 0);
    present = 0;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_MODE, &present) ==
          ZZVMODE_CENTERED_1080P_MATCH);
    CHECK(present);

    zz_config_reset();
    CHECK(parse_str("videocap_profile = unclear\n") == 0);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_FULL_60);
    CHECK(!zz_config_get()->videocap_mode_present);
    CHECK(!zz_config_get()->videocap_shres_present);
    CHECK(!zz_config_get()->ns_vsync_present);

    /* The atomic profile can coexist with old hand-edited files and obeys
     * the parser's documented last-value-wins rule. */
    zz_config_reset();
    CHECK(parse_str("videocap_mode = pal\n"
                    "videocap_shres = filter\n"
                    "nonstandard_vsync = pal\n"
                    "videocap_profile = full_60\n") == 4);
    CHECK(zz_config_get()->videocap_mode == ZZVMODE_800x600);
    CHECK(zz_config_get()->videocap_shres == 1);
    CHECK(zz_config_get()->ns_vsync == 0);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_FULL_60);
    present = 0;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_MODE, &present) ==
          ZZVMODE_800x600);
    CHECK(present);

    /* A bad later assignment is atomic: it cannot partially overwrite the
     * last valid profile tuple or its distinct output identity. */
    zz_config_reset();
    CHECK(parse_str("videocap_profile = centered_1080p_60\n"
                    "videocap_profile = unclear\n") == 1);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60);
    CHECK(zz_config_get()->videocap_mode == ZZVMODE_800x600);
    CHECK(zz_config_get()->videocap_shres == 1);
    CHECK(zz_config_get()->ns_vsync == 0);

    /* Valid legacy native-video keys intentionally clear centered identity,
     * even when the projected legacy value itself does not change. */
    zz_config_reset();
    CHECK(parse_str("videocap_profile = centered_1080p_60\n"
                    "videocap_mode = 800x600\n") == 2);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_FULL_60);

    zz_config_reset();
    CHECK(parse_str("videocap_profile = centered_1080p_60\n"
                    "videocap_shres = full\n") == 2);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_FULL_60);

    zz_config_reset();
    CHECK(parse_str("videocap_profile = centered_1080p_60\n"
                    "nonstandard_vsync = off\n") == 2);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_FULL_60);

    /* Legacy native-video keys clear the matched identity exactly like
     * the fixed centered one (the override stays intentional). */
    zz_config_reset();
    CHECK(parse_str("videocap_profile = centered_1080p_match\n"
                    "videocap_mode = 800x600\n") == 2);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_FULL_60);

    /* Unrelated settings preserve the centered request. */
    zz_config_reset();
    CHECK(parse_str("videocap_profile = centered_1080p_60\n"
                    "videocap_sample = odd\n"
                    "videocap_crop_h = 280\n"
                    "scanline_mode = 2\n") == 4);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_60);
}

static void test_centered_refresh_round_trip(void) {
    char saved[ZZ_CONFIG_MAX_SIZE];
    uint16_t present;
    int len;

    zz_config_reset();
    CHECK(parse_str("videocap_profile = centered_1080p_60\n"
                    "videocap_profile = CENTERED_1080P_50\n"
                    "videocap_profile = unknown\n"
                    "scanline_mode = 2\n") == 3);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_MODE, &present) ==
          ZZVMODE_1920x1080_50);
    CHECK(present);
    len = zz_config_emit_present_keys(saved, sizeof(saved), 0);
    CHECK(len > 0);
    if (len <= 0) return;

    zz_config_reset();
    CHECK(zz_config_parse(saved, (unsigned)len) == 2);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_MODE, &present) ==
          ZZVMODE_1920x1080_50);
    CHECK(present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_SCANLINE_MODE, &present) == 2);
    CHECK(present);

    CHECK(parse_str("videocap_profile = centered_1080p_60\n") == 1);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_MODE, &present) ==
          ZZVMODE_1920x1080_60);
    CHECK(parse_str("nonstandard_vsync = off\n") == 1);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_MODE, &present) ==
          ZZVMODE_800x600);

    /* Saving and reloading preserves the driver-visible virtual mode. */
    zz_config_reset();
    CHECK(parse_str("videocap_profile = centered_1080p_match\n") == 1);
    len = zz_config_emit_present_keys(saved, sizeof(saved), 0);
    CHECK(len > 0);
    if (len <= 0) return;
    zz_config_reset();
    CHECK(zz_config_parse(saved, (unsigned)len) == 1);
    CHECK(zz_config_get()->videocap_output_profile ==
          ZZ_VIDEOCAP_OUTPUT_CENTERED_1080P_MATCH);
    present = 0;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_MODE, &present) ==
          ZZVMODE_CENTERED_1080P_MATCH);
    CHECK(present);
}

static void test_videocap_sample(void) {
    zz_config_reset();
    CHECK(parse_str("videocap_sample = even\n") == 1);
    CHECK(zz_config_get()->videocap_sample_present);
    CHECK(zz_config_get()->videocap_sample == 1);
    uint16_t present = 0;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_SAMPLE, &present) == 1 && present);

    zz_config_reset();
    CHECK(parse_str("videocap_sample = odd\n") == 1);
    CHECK(zz_config_get()->videocap_sample == 2);

    zz_config_reset();
    CHECK(parse_str("videocap_sample = average\n") == 1);
    CHECK(zz_config_get()->videocap_sample == 0);

    zz_config_reset();
    CHECK(parse_str("videocap_sample = sideways\n") == 0);
    CHECK(!zz_config_get()->videocap_sample_present);
}

static void test_videocap_shres_and_crop(void) {
    uint16_t present = 0;

    zz_config_reset();
    CHECK(parse_str("videocap_shres = filter\n") == 1);
    CHECK(zz_config_get()->videocap_shres_present);
    CHECK(zz_config_get()->videocap_shres == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_SHRES, &present) == 0 && present);

    zz_config_reset();
    CHECK(parse_str("videocap_shres = full\n") == 1);
    CHECK(zz_config_get()->videocap_shres == 1);

    zz_config_reset();
    CHECK(parse_str("videocap_shres = maybe\n") == 0);
    CHECK(!zz_config_get()->videocap_shres_present);

    zz_config_reset();
    CHECK(parse_str("videocap_crop_h = 200\nvideocap_crop_v = 30\n") == 2);
    CHECK(zz_config_get()->videocap_crop_h == 200);
    CHECK(zz_config_get()->videocap_crop_v == 30);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_CROP_H, &present) == 200 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_CROP_V, &present) == 30 && present);

    zz_config_reset();
    CHECK(parse_str("videocap_crop_h = 279\n") == 1);
    CHECK(zz_config_get()->videocap_crop_h_present);
    CHECK(!zz_config_get()->videocap_crop_v_present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_CROP_H, &present) == 279 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_CROP_V, &present) == 0 && !present);

    zz_config_reset();
    CHECK(parse_str("videocap_crop_v = 40\n") == 1);
    CHECK(!zz_config_get()->videocap_crop_h_present);
    CHECK(zz_config_get()->videocap_crop_v_present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_CROP_H, &present) == 0 && !present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_CROP_V, &present) == 40 && present);

    zz_config_reset();
    CHECK(parse_str("videocap_crop_h = 4096\nvideocap_crop_v = 65536\n") == 0);
    CHECK(!zz_config_get()->videocap_crop_h_present);
    CHECK(!zz_config_get()->videocap_crop_v_present);
}

static void test_videocap_phase(void) {
    uint16_t present = 0;
    char saved[512];

    zz_config_reset();
    CHECK(parse_str("videocap_phase = -64\n") == 1);
    CHECK(zz_config_get()->videocap_phase_present);
    CHECK(zz_config_get()->videocap_phase == -64);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_PHASE, &present) ==
          (uint16_t)-64 && present);

    zz_config_reset();
    CHECK(parse_str("videocap_phase = 255\n") == 1);
    CHECK(zz_config_get()->videocap_phase == 255);
    CHECK(parse_str("videocap_phase = -255\n") == 1);
    CHECK(zz_config_get()->videocap_phase == -255);

    /* Range guards: out-of-range and malformed values are rejected. */
    zz_config_reset();
    CHECK(parse_str("videocap_phase = 256\n") == 0);
    CHECK(parse_str("videocap_phase = -256\n") == 0);
    CHECK(parse_str("videocap_phase = --8\n") == 0);
    CHECK(parse_str("videocap_phase = eight\n") == 0);
    CHECK(!zz_config_get()->videocap_phase_present);

    /* The key must survive a ZZTop-style regenerate round trip. */
    zz_config_reset();
    CHECK(parse_str("videocap_phase = -112\n") == 1);
    int len = zz_config_emit_present_keys(saved, sizeof(saved), 0);
    CHECK(len > 0);
    if (len <= 0) return;
    zz_config_reset();
    CHECK(parse_str(saved) == 1);
    CHECK(zz_config_get()->videocap_phase_present);
    CHECK(zz_config_get()->videocap_phase == -112);
}

static void test_videocap_c28_phase(void) {
    static const char *invalid[] = {
        "896", "-897", "65536", "-65536", "99999999999999999999",
        "--8", "+8", "-", "eight", "1.5", "0x20"
    };
    uint16_t present = 99;
    char saved[512], line[128];
    int len;
    unsigned i;

    CHECK(ZZ_CONFIG_KEY_VIDEOCAP_PHASE == 17);
    CHECK(ZZ_CONFIG_KEY_VIDEOCAP_C28_PHASE == 18);
    zz_config_reset();
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_C28_PHASE, &present) == 0 && !present);
    CHECK(zz_config_emit_present_keys(saved, sizeof(saved), 0) == 0);
    CHECK(strstr(saved, "videocap_c28_phase") == NULL);

    CHECK(parse_str("videocap_phase = -112\nvideocap_c28_phase = -896\n") == 2);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_C28_PHASE, &present) == (uint16_t)-896 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_PHASE, &present) ==
          (uint16_t)-112 && present);
    CHECK(parse_str("VIDEOCAP_C28_PHASE = 895 # upper endpoint\n") == 1);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_C28_PHASE, &present) == 895 && present);
    for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        snprintf(line, sizeof(line), "videocap_c28_phase = %s\n", invalid[i]);
        CHECK(parse_str(line) == 0);
        CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_C28_PHASE, &present) == 895 && present);
    }

    /* The present-key serializer keeps both clock-specific phase keys. */
    len = zz_config_emit_present_keys(saved, sizeof(saved), 0);
    CHECK(len > 0);
    CHECK(strstr(saved, "videocap_phase = -112\n") != NULL);
    CHECK(strstr(saved, "videocap_c28_phase = 895\n") != NULL);
    zz_config_reset();
    CHECK(parse_str(saved) == 2);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_C28_PHASE, &present) == 895 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_PHASE, &present) ==
          (uint16_t)-112 && present);

    zz_config_reset();
    CHECK(parse_str("videocap_phase = 64\n") == 1);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_C28_PHASE, &present) == 0 && !present);
    zz_config_reset();
    CHECK(parse_str("videocap_c28_phase = 0\n") == 1);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_C28_PHASE, &present) == 0 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_PHASE, &present) == 0 && !present);

    zz_config_reset();
    for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        snprintf(line, sizeof(line), "videocap_c28_phase = %s\n", invalid[i]);
        CHECK(parse_str(line) == 0);
    }
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_C28_PHASE, &present) == 0 && !present);
}

static void test_videocap_geometry(void) {
    uint16_t present = 0;
    char saved[512];
    int len;

    zz_config_reset();
    CHECK(parse_str("videocap_width = 640\nvideocap_height = 240\n") == 2);
    CHECK(zz_config_get()->videocap_width_present);
    CHECK(zz_config_get()->videocap_width == 640);
    CHECK(zz_config_get()->videocap_height_present);
    CHECK(zz_config_get()->videocap_height == 240);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_WIDTH, &present) == 640 &&
          present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_HEIGHT, &present) == 240 &&
          present);

    /* Range/alignment guards: unaligned widths and out-of-range values
     * keep the automatic window. */
    zz_config_reset();
    CHECK(parse_str("videocap_width = 648\n") == 0);
    CHECK(parse_str("videocap_width = 240\n") == 0);
    CHECK(parse_str("videocap_width = 1296\n") == 0);
    CHECK(parse_str("videocap_height = 99\n") == 0);
    CHECK(parse_str("videocap_height = 1025\n") == 0);
    CHECK(parse_str("videocap_height = 1.5\n") == 0);
    CHECK(!zz_config_get()->videocap_width_present);
    CHECK(!zz_config_get()->videocap_height_present);

    /* Both keys survive a ZZTop-style regenerate round trip. */
    zz_config_reset();
    CHECK(parse_str("videocap_width = 1024\nvideocap_height = 256\n") == 2);
    len = zz_config_emit_present_keys(saved, sizeof(saved), 0);
    CHECK(len > 0);
    if (len <= 0) return;
    CHECK(strstr(saved, "videocap_width = 1024\n") != NULL);
    CHECK(strstr(saved, "videocap_height = 256\n") != NULL);
    zz_config_reset();
    CHECK(parse_str(saved) == 2);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_WIDTH, &present) == 1024 &&
          present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEOCAP_HEIGHT, &present) == 256 &&
          present);
}

static void test_bad_values_skipped(void) {
    zz_config_reset();
    const char *text =
        "videocap_mode = 1920x1080\n"   /* unsupported for videocap */
        "scanline_mode = 4\n"           /* out of range */
        "scanline_parity = 2\n"         /* out of range */
        "scanline_mode = -1\n"          /* negative */
        "int2 = maybe\n"
        "offscreen_bitmaps = maybe\n"
        "yuv_rect = maybe\n"
        "video_overlay = maybe\n"
        "mac = 68:82:F2:12:34\n"        /* five octets */
        "mac = gg:82:F2:12:34:56\n"     /* not hex */
        "hdf = ../etc/passwd\n"         /* path escape */
        "hdf = sub/dir.hdf\n"           /* separator */
        "hdf = .hidden\n"               /* leading dot */
        "unknown_key = 1\n"
        "not a key value line\n"
        "= novalue\n"
        "novalue =\n";
    int n = parse_str(text);
    const struct zz_config *c = zz_config_get();
    CHECK(n == 0);
    CHECK(!c->videocap_mode_present);
    CHECK(!c->scanline_mode_present);
    CHECK(!c->scanline_parity_present);
    CHECK(!c->int2_present);
    CHECK(!c->mac_present);
    CHECK(!c->hdf_present);
    CHECK(!c->offscreen_bitmaps_present);
    CHECK(!c->video_overlay_present);
}

static void test_last_value_wins(void) {
    zz_config_reset();
    const char *text =
        "scanline_mode = 1\n"
        "scanline_mode = 2\n";
    parse_str(text);
    CHECK(zz_config_get()->scanline_mode == 2);
}

static void test_no_trailing_newline(void) {
    zz_config_reset();
    const char *text = "int2 = on";
    int n = parse_str(text);
    CHECK(n == 1);
    CHECK(zz_config_get()->int2 == 1);
}

static void test_hdf_name_length(void) {
    /* 63 chars: accepted; 64: rejected */
    char line[128];
    char name[80];

    memset(name, 'a', 63); name[63] = 0;
    snprintf(line, sizeof(line), "hdf = %s\n", name);
    zz_config_reset();
    CHECK(parse_str(line) == 1);

    memset(name, 'a', 64); name[64] = 0;
    snprintf(line, sizeof(line), "hdf = %s\n", name);
    zz_config_reset();
    CHECK(parse_str(line) == 0);
}

static void test_overlong_line(void) {
    /* a line longer than the 128-byte line buffer must not crash or
     * corrupt later lines */
    char text[512];
    memset(text, 'x', 300);
    text[300] = 0;
    strcat(text, "\nint2 = on\n");
    zz_config_reset();
    int n = parse_str(text);
    CHECK(n == 1);
    CHECK(zz_config_get()->int2 == 1);
}

static void test_mac_dash_separator(void) {
    zz_config_reset();
    parse_str("mac = 00-11-22-33-44-55\n");
    const struct zz_config *c = zz_config_get();
    CHECK(c->mac_present);
    CHECK(c->mac[0] == 0x00 && c->mac[5] == 0x55);
}

static void test_query_interface(void) {
    zz_config_reset();
    uint16_t present = 1;

    /* nothing set: everything reads 0/absent */
    CHECK(zz_config_query(ZZ_CONFIG_KEY_LOADED, &present) == 0 && !present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_NS_VSYNC, &present) == 0 && !present);
    CHECK(zz_config_query(0xffff, &present) == 0 && !present);

    const char *text =
        "nonstandard_vsync = ntsc\n"
        "int2 = on\n"
        "offscreen_bitmaps = off\n"
        "yuv_rect = on\n"
        "video_overlay = off\n"
        "mac = 68:82:F2:12:34:56\n";
    parse_str(text);

    CHECK(zz_config_query(ZZ_CONFIG_KEY_NS_VSYNC, &present) == 2 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_INT2, &present) == 1 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_OFFSCREEN_BITMAPS, &present) == 0 && present);
    /* Slot 10 (was yuv_rect) is reserved: the key is no longer parsed, so
     * a file that still sets it must read back absent rather than on. */
    CHECK(zz_config_query(ZZ_CONFIG_KEY_RESERVED_10, &present) == 0 && !present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_VIDEO_OVERLAY, &present) == 0 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_MAC_HI, &present) == 0x6882 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_MAC_MID, &present) == 0xF212 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_MAC_LO, &present) == 0x3456 && present);
    /* scanline keys still absent */
    CHECK(zz_config_query(ZZ_CONFIG_KEY_SCANLINE_MODE, &present) == 0 && !present);
}

static void test_loader_success(void) {
    mock_set_file("videocap_mode = pal\nint2 = on\n");
    mock_set_mount_result(FR_OK);
    CHECK(zz_config_load() == 0);
    const struct zz_config *c = zz_config_get();
    CHECK(c->loaded);
    CHECK(c->videocap_mode == ZZVMODE_720x576);
    uint16_t present = 0;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_LOADED, &present) == 1 && present);
    CHECK(mock_mount_balance() == 0); /* volume unregistered again */
}


static void test_loader_bak_fallback(void) {
    /* CFG missing but BAK present: the last save died between the
     * backup and commit renames, and the loader recovers the backup
     * instead of silently booting defaults. */
    mock_set_file(NULL);
    mock_set_bak_file("videocap_mode = pal\nint2 = on\n");
    mock_set_mount_result(FR_OK);
    CHECK(zz_config_load() == 0);
    const struct zz_config *c = zz_config_get();
    CHECK(c->loaded);
    CHECK(c->int2 == 1);
    CHECK(c->videocap_mode == ZZVMODE_720x576);
    CHECK(mock_mount_balance() == 0);

    /* A present CFG wins over the backup. */
    mock_set_file("int2 = off\n");
    CHECK(zz_config_load() == 0);
    CHECK(zz_config_get()->int2 == 0);

    /* Neither file: defaults, as before. */
    mock_set_file(NULL);
    mock_set_bak_file(NULL);
    CHECK(zz_config_load() == -1);
    CHECK(!zz_config_get()->loaded);
    CHECK(mock_mount_balance() == 0);
}

static void test_hdf_comment_markers(void) {
    /* '#' / ';' start a comment anywhere in a line, so they truncate
     * an hdf value at the marker; hdf_name_valid refuses them too, so
     * no accepted name can ever make the emitter's `hdf = <name>`
     * line truncate on reparse. */
    zz_config_reset();
    CHECK(parse_str("hdf = disk#1.hdf\n") == 1);
    CHECK(strcmp(zz_config_get()->hdf_path, "0:/disk") == 0);

    zz_config_reset();
    CHECK(parse_str("hdf = disk;1.hdf\n") == 1);
    CHECK(strcmp(zz_config_get()->hdf_path, "0:/disk") == 0);
}

static void test_hdf_off(void) {
    char buf[256];

    /* `hdf = off` disables SD boot, distinct from the absent key that
     * selects the default zz9000.hdf (issue #131). */
    zz_config_reset();
    CHECK(parse_str("HDF = OFF\n") == 1);
    CHECK(zz_config_get()->hdf_present);
    CHECK(zz_config_get()->hdf_path[0] == '\0');

    /* Survives the firmware's own CFG rewrite (audio scene save). */
    CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
    CHECK(strstr(buf, "hdf = off\n") != NULL);
    zz_config_reset();
    CHECK(parse_str(buf) == 1);
    CHECK(zz_config_get()->hdf_present && zz_config_get()->hdf_path[0] == '\0');

    /* Last assignment wins in both directions. */
    zz_config_reset();
    CHECK(parse_str("hdf = off\nhdf = games.hdf\n") == 2);
    CHECK(strcmp(zz_config_get()->hdf_path, "0:/games.hdf") == 0);
    zz_config_reset();
    CHECK(parse_str("hdf = games.hdf\nhdf = off\n") == 2);
    CHECK(zz_config_get()->hdf_present && zz_config_get()->hdf_path[0] == '\0');

    /* Only the bare token disables; a real image name stays a name. */
    zz_config_reset();
    CHECK(parse_str("hdf = off.hdf\n") == 1);
    CHECK(strcmp(zz_config_get()->hdf_path, "0:/off.hdf") == 0);
}

static void test_loader_no_file(void) {
    mock_set_file(NULL);
    mock_set_bak_file(NULL);
    mock_set_mount_result(FR_OK);
    CHECK(zz_config_load() == -1);
    CHECK(!zz_config_get()->loaded);
    CHECK(mock_mount_balance() == 0);
}

static void test_read_raw(void) {
    char buf[64];
    uint32_t len = 99;

    mock_set_file("int2 = on\n");
    CHECK(zz_config_read_raw(buf, sizeof(buf), &len) == ZZ_CONFIG_FILE_OK);
    CHECK(len == 10);
    CHECK(memcmp(buf, "int2 = on\n", 10) == 0);

    /* oversized file: silently truncated to max_len, like the boot parse */
    mock_set_file("0123456789abcdef");
    CHECK(zz_config_read_raw(buf, 8, &len) == ZZ_CONFIG_FILE_OK);
    CHECK(len == 8);
    CHECK(memcmp(buf, "01234567", 8) == 0);

    mock_set_file(NULL);
    CHECK(zz_config_read_raw(buf, sizeof(buf), &len) == ZZ_CONFIG_FILE_NO_FILE);
    CHECK(len == 0);
}

static void test_loader_no_card(void) {
    mock_set_file("int2 = on\n");
    mock_set_mount_result(FR_NOT_READY);
    CHECK(zz_config_load() == -1);
    CHECK(!zz_config_get()->loaded);
    CHECK(mock_mount_balance() == 0);
}

/* ---- fast_ram: fail-closed Z3 Fast-RAM advertisement key -------- */

static void test_fastram_key(void) {
    /* accepted values */
    zz_config_reset();
    CHECK(parse_str("fast_ram = on\n") == 1);
    const struct zz_config *c = zz_config_get();
    CHECK(c->fast_ram_present && c->fast_ram == 1);
    CHECK(zz_config_fastram_enabled());

    zz_config_reset();
    CHECK(parse_str("fast_ram = off\n") == 1);
    c = zz_config_get();
    CHECK(c->fast_ram_present && c->fast_ram == 0);
    CHECK(!c->fast_ram_invalid);
    CHECK(!zz_config_fastram_enabled());

    /* last valid value wins, case-insensitive */
    zz_config_reset();
    CHECK(parse_str("FAST_RAM = 1\nfast_ram = 0\n") == 2);
    CHECK(zz_config_get()->fast_ram == 0 && !zz_config_get()->fast_ram_invalid);
    zz_config_reset();
    CHECK(parse_str("fast_ram = on\nfast_ram = ON\n") == 2);
    CHECK(zz_config_get()->fast_ram == 1);

    /* a malformed value poisons the decision for the boot */
    zz_config_reset();
    CHECK(parse_str("fast_ram = on\nfast_ram = maybe\n") == 1);
    CHECK(zz_config_get()->fast_ram_invalid);
    CHECK(!zz_config_fastram_enabled());

    /* a later valid value does not clear the poison */
    zz_config_reset();
    CHECK(parse_str("fast_ram = maybe\nfast_ram = on\n") == 1);
    CHECK(zz_config_get()->fast_ram_invalid);
    CHECK(!zz_config_fastram_enabled());

    /* lexer-level malformed lines naming the key still poison: the
     * generic parser would skip them before key dispatch */
    zz_config_reset();
    CHECK(parse_str("fast_ram = on\n") == 1);
    parse_str("fast_ram on\n");
    CHECK(zz_config_get()->fast_ram_invalid);
    CHECK(!zz_config_fastram_enabled());

    zz_config_reset();
    CHECK(parse_str("fast_ram = on\n") == 1);
    parse_str("fast_ram =\n");
    CHECK(zz_config_get()->fast_ram_invalid);
    CHECK(!zz_config_fastram_enabled());

    /* unrelated malformed lines do not poison */
    zz_config_reset();
    parse_str("fast_ram = on\nint2 maybe\n= x\nnovalue =\n");
    CHECK(!zz_config_get()->fast_ram_invalid);
    CHECK(zz_config_fastram_enabled());

    /* absent key */
    zz_config_reset();
    CHECK(parse_str("int2 = on\n") == 1);
    CHECK(!zz_config_get()->fast_ram_present);
    CHECK(!zz_config_fastram_enabled());
}

static void test_fastram_truncated_file(void) {
    /* A file at the parse budget keeps the early `on` but sets
     * cfg.truncated: the decision must fail closed. */
    static char big[ZZ_CONFIG_MAX_SIZE];
    memset(big, '#', sizeof(big) - 1);
    big[sizeof(big) - 1] = 0;
    memcpy(big, "fast_ram = on\n", 14);
    mock_set_file(big);
    mock_set_mount_result(FR_OK);
    CHECK(zz_config_load() == 0);
    const struct zz_config *c = zz_config_get();
    CHECK(c->truncated);
    CHECK(c->fast_ram_present && c->fast_ram == 1);
    CHECK(!zz_config_fastram_enabled());
}

static void test_fastram_bak_recovery(void) {
    /* a valid BAK is the last committed snapshot: its `on` enables */
    mock_set_file(NULL);
    mock_set_bak_file("fast_ram = on\n");
    mock_set_mount_result(FR_OK);
    CHECK(zz_config_load() == 0);
    CHECK(zz_config_get()->fast_ram_present);
    CHECK(zz_config_fastram_enabled());
}

static void test_fastram_query_and_outcome(void) {
    zz_config_reset();
    uint16_t present = 1;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM, &present) == 0 && !present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) == 0 && !present);

    parse_str("fast_ram = on\n");
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM, &present) == 1 && present);
    /* configured-on-but-withheld: the effective boot decision reads
     * separately from the saved preference */
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) == 0 && !present);
    zz_config_reset();
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) == 0 && !present);
}

static void test_fastram_emit_round_trip(void) {
    zz_config_reset();
    parse_str("fast_ram = on\nint2 = on\n");
    char buf[512];
    int n = zz_config_emit_present_keys(buf, sizeof(buf), 0);
    CHECK(n > 0);
    zz_config_reset();
    CHECK(parse_str(buf) >= 2);
    CHECK(zz_config_get()->fast_ram_present && zz_config_get()->fast_ram == 1);
    CHECK(zz_config_fastram_enabled());
}


static void test_fastram_bounded_outcomes(void) {
    uint16_t present = 0;

    /* healthy file: enabled */
    mock_set_file("fast_ram = on\n");
    mock_set_bak_file(NULL);
    mock_set_mount_result(FR_OK);
    mock_set_fire_on_mount(0);
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_ENABLED && present);
    CHECK(zz_config_fastram_advertise());

    /* parsed `off` */
    mock_set_file("fast_ram = off\n");
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_OFF && present);

    /* key absent from a parsed file */
    mock_set_file("int2 = on\n");
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_ABSENT && present);

    /* malformed key line */
    mock_set_file("fast_ram = on\nfast_ram = maybe\n");
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_INVALID && present);

    /* no file and no BAK: no enabling authority */
    mock_set_file(NULL);
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_ABSENT && present);

    /* mount failure (no card) */
    mock_set_mount_result(FR_NOT_READY);
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_MEDIA_ERR && present);

    /* deadline fired during the load: fail closed even for `on` */
    mock_set_mount_result(FR_OK);
    mock_set_file("fast_ram = on\n");
    mock_set_fire_on_mount(1);
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_TIMEOUT && present);
    mock_set_fire_on_mount(0);

    /* a fired deadline never upgrades a disabled outcome */
    mock_set_file("fast_ram = off\n");
    mock_set_fire_on_mount(1);
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_OFF && present);
    mock_set_fire_on_mount(0);

    /* BAK-recovered `on` reports its own outcome */
    mock_set_file(NULL);
    mock_set_bak_file("fast_ram = on\n");
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_BAK_ON && present);
}
static void test_fastram_poison_edge_forms(void) {
    /* `fast_ram:on` -- a malformed line the lexer skips before key
     * dispatch, with a delimiter our first-token boundary must treat
     * as naming the key -- poisons a previously valid on. */
    zz_config_reset();
    CHECK(parse_str("fast_ram = on\n") == 1);
    parse_str("fast_ram:on\n");
    CHECK(zz_config_get()->fast_ram_invalid);
    CHECK(!zz_config_fastram_enabled());

    /* a line over the 127-byte buffer that starts as a valid on but
     * continues with garbage must not parse as its truncated prefix */
    zz_config_reset();
    parse_str("fast_ram = on                                       "
              "                                                      "
              "        maybe\n");
    CHECK(zz_config_get()->fast_ram_invalid);
    CHECK(!zz_config_fastram_enabled());

    /* near-identical keys do NOT poison: fast_ramx is another key */
    zz_config_reset();
    CHECK(parse_str("fast_ram = on\n") == 1);
    parse_str("fast_ramx = maybe\n");
    CHECK(!zz_config_get()->fast_ram_invalid);
    CHECK(zz_config_fastram_enabled());
}

static void test_fastram_no_mount_reload(void) {
    /* warm reset reads through the live sd_storage volume: no mount,
     * no unmount, mount balance stays zero */
    mock_set_file("fast_ram = on\n");
    mock_set_bak_file(NULL);
    mock_set_mount_result(FR_OK);
    mock_set_fire_on_mount(0);
    CHECK(zz_config_load_fastram(1000, 0) == 0);
    uint16_t present = 0;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_ENABLED && present);
    CHECK(zz_config_fastram_advertise());
    CHECK(mock_mount_balance() == 0);

    /* a hard open error reports MEDIA_ERR, not absent */
    mock_set_open_result(FR_DISK_ERR);
    CHECK(zz_config_load_fastram(1000, 0) == -1);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_MEDIA_ERR && present);
    CHECK(!zz_config_fastram_advertise());
    mock_set_open_result(FR_OK);
}

static void test_fastram_warm_reload_preserves_other_keys(void) {
    uint16_t present = 0;

    /* cold boot loads the full config */
    mock_set_file("fast_ram = on\nint2 = on\n");
    mock_set_bak_file(NULL);
    mock_set_mount_result(FR_OK);
    mock_set_fire_on_mount(0);
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_INT2, &present) == 1 && present);

    /* card removed before the warm reset: only the Fast-Ram decision
     * changes -- other keys and their queries keep the cold values */
    mock_set_file(NULL);
    CHECK(zz_config_fastram_reload_warm(1000) == -1);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_ABSENT && present);
    CHECK(!zz_config_fastram_advertise());
    CHECK(zz_config_query(ZZ_CONFIG_KEY_INT2, &present) == 1 && present);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_LOADED, &present) == 1 && present);

    /* card edited between boots: the fast_ram change applies, the
     * rest of the config stays at its cold-boot snapshot */
    mock_set_file("fast_ram = off\n");
    CHECK(zz_config_fastram_reload_warm(1000) == 0);
    CHECK(zz_config_query(ZZ_CONFIG_KEY_FAST_RAM_OUTCOME, &present) ==
          ZZ_FASTRAM_OUTCOME_OFF && present);
    CHECK(!zz_config_fastram_advertise());
    CHECK(zz_config_query(ZZ_CONFIG_KEY_INT2, &present) == 1 && present);
}

static void test_gamma_key(void) {
    /* decimal forms all land in hundredths */
    zz_config_reset();
    CHECK(parse_str(
        "gamma = 1.8\n"
        "scanline_mode = 1\n") == 2);
    CHECK(zz_config_get()->gamma_present &&
          zz_config_get()->gamma == 180);

    zz_config_reset();
    CHECK(parse_str("gamma = 2\n") == 1);
    CHECK(zz_config_get()->gamma == 200);

    zz_config_reset();
    CHECK(parse_str("gamma = 0.50\n") == 1);
    CHECK(zz_config_get()->gamma == 50);

    zz_config_reset();
    CHECK(parse_str("GAMMA=1.05\n") == 1);
    CHECK(zz_config_get()->gamma == 105);

    /* range and format rejects leave the key absent */
    static const char *bad[] = {
        "gamma = 0.19\n", "gamma = 5.01\n", "gamma = 6\n",
        "gamma = 1.\n", "gamma = 1.805\n", "gamma = 1.8.2\n",
        "gamma = -1\n", "gamma = on\n"
    };
    for (size_t k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
        zz_config_reset();
        CHECK(parse_str(bad[k]) == 0);
        CHECK(!zz_config_get()->gamma_present);
    }

    /* serializer round trip keeps the value with two decimals */
    zz_config_reset();
    CHECK(parse_str("gamma = 1.8\n") == 1);
    static char out[ZZ_CONFIG_MAX_SIZE];
    CHECK(zz_config_emit_present_keys(out, sizeof(out), 0) > 0);
    CHECK(strstr(out, "gamma = 1.80\n") != NULL);
}

static void test_fastram_colon_key_with_equals_poison(void) {
    /* `fast_ram:off = x` carries an '=', so the lexer dispatches it as
     * an unknown key named fast_ram:off -- the boundary rule must
     * still poison the safety key */
    zz_config_reset();
    CHECK(parse_str("fast_ram = on\n") == 1);
    parse_str("fast_ram:off = x\n");
    CHECK(zz_config_get()->fast_ram_invalid);
    CHECK(!zz_config_fastram_enabled());

    /* a genuinely different identifier does not poison */
    zz_config_reset();
    CHECK(parse_str("fast_ram = on\n") == 1);
    parse_str("fast_ramx = 1\n");
    CHECK(!zz_config_get()->fast_ram_invalid);
    CHECK(zz_config_fastram_enabled());
}

static void test_rasterix_clock_key(void) {
    char buf[256];

    /* absent: the hardware default (auto) is left alone */
    zz_config_reset();
    CHECK(!zz_config_get()->rasterix_clock_present);
    CHECK(zz_config_get()->rasterix_clock == 0);

    CHECK(parse_str("RasterIX_Clock = ON\n") == 1);
    CHECK(zz_config_get()->rasterix_clock_present &&
          zz_config_get()->rasterix_clock == 1);
    CHECK(parse_str("rasterix_clock = auto\n") == 1);
    CHECK(zz_config_get()->rasterix_clock_present &&
          zz_config_get()->rasterix_clock == 0);

    /* only auto and on: a rejected value leaves the key absent, or keeps
     * the earlier line */
    zz_config_reset();
    CHECK(parse_str("rasterix_clock = off\nrasterix_clock = 1\n") == 0);
    CHECK(!zz_config_get()->rasterix_clock_present);
    CHECK(parse_str("rasterix_clock = on\nrasterix_clock = gated\n") == 1);
    CHECK(zz_config_get()->rasterix_clock == 1);

    /* the audio save's regenerated file keeps both settings */
    for (int on = 0; on <= 1; on++) {
        zz_config_reset();
        parse_str(on ? "rasterix_clock = on\n" : "rasterix_clock = auto\n");
        CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
        zz_config_reset();
        CHECK(zz_config_parse(buf, (unsigned)strlen(buf)) == 1);
        CHECK(zz_config_get()->rasterix_clock_present &&
              zz_config_get()->rasterix_clock == on);
    }
}

static void test_cpu_clock_key(void) {
    static const struct {
        const char *line;
        uint16_t policy;
    } valid[] = {
        { "cpu_clock = auto\n", CPU_CLOCK_AUTO },
        { "cpu_clock = performance\n", CPU_CLOCK_PERFORMANCE },
        { "cpu_clock = powersave\n", CPU_CLOCK_POWERSAVE },
    };
    char buf[256];

    /* Reset must not carry a fixed clock into a boot without a policy. */
    zz_config_reset();
    CHECK(parse_str("cpu_clock = performance\n") == 1);
    zz_config_reset();
    CHECK(zz_config_get()->cpu_clock == CPU_CLOCK_AUTO);
    CHECK(parse_str("int2 = on\ncpu_clock =\n") == 1);
    CHECK(!zz_config_get()->cpu_clock_present);
    CHECK(zz_config_get()->cpu_clock == CPU_CLOCK_AUTO);

    zz_config_reset();
    CHECK(parse_str("CPU_Clock = PowerSave\n") == 1);
    CHECK(zz_config_get()->cpu_clock_present &&
          zz_config_get()->cpu_clock == CPU_CLOCK_POWERSAVE);

    /* invalid values leave the default */
    zz_config_reset();
    CHECK(parse_str("cpu_clock = 0\ncpu_clock = on\n"
                    "cpu_clock = power_save\n") == 0);
    CHECK(!zz_config_get()->cpu_clock_present);
    CHECK(zz_config_get()->cpu_clock == CPU_CLOCK_AUTO);

    /* repeated: the last valid line wins */
    zz_config_reset();
    CHECK(parse_str("cpu_clock = powersave\ncpu_clock = auto\n"
                    "cpu_clock = eco\n") == 2);
    CHECK(zz_config_get()->cpu_clock == CPU_CLOCK_AUTO);

    /* the key is runtime state: the file query never answers it */
    uint16_t present = 1;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_CPU_CLOCK, &present) == 0);
    CHECK(present == 0);

    /* the audio save's regenerated file keeps the setting */
    for (unsigned i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
        zz_config_reset();
        CHECK(parse_str(valid[i].line) == 1);
        CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
        CHECK(strcmp(buf, valid[i].line) == 0);
        zz_config_reset();
        CHECK(parse_str(buf) == 1);
        CHECK(zz_config_get()->cpu_clock_present &&
              zz_config_get()->cpu_clock == valid[i].policy);
    }
}

/* What REG_ZZ_Z3_WRITE values select, per fabric. */
static void test_z3_write_select(void) {
    static const struct {
        uint16_t value;
        int two_paths, early;
        int taken;
        uint8_t path;
        uint16_t level;
    } cases[] = {
        { ZZ_Z3_WRITE_SAFE, 1, 1, 1, 0, ZZ_Z3_WRITE_SAFE },
        { ZZ_Z3_WRITE_FAST, 1, 1, 1, ZZ_Z3_PATH_FAST, ZZ_Z3_WRITE_FAST },
        { ZZ_Z3_WRITE_FASTEST, 1, 1, 1, ZZ_Z3_PATH_ALL,
          ZZ_Z3_WRITE_FASTEST },
        /* no early write in the fabric: fastest means fast */
        { ZZ_Z3_WRITE_FASTEST, 1, 0, 1, ZZ_Z3_PATH_FAST,
          ZZ_Z3_WRITE_FAST },
        /* one write path: nothing to select */
        { ZZ_Z3_WRITE_FAST, 0, 0, 0, 0, 0 },
        { ZZ_Z3_WRITE_FASTEST, 0, 0, 0, 0, 0 },
        /* 2 and everything else is ignored */
        { 2, 1, 1, 0, 0, 0 },
        { 4, 1, 1, 0, 0, 0 },
        { 7, 1, 1, 0, 0, 0 },
        { 0x0101, 1, 1, 0, 0, 0 },
        /* diagnostic form: the bits as given, the level is the fast bit */
        { 0x8007, 1, 1, 1, ZZ_Z3_PATH_ALL, ZZ_Z3_WRITE_FAST },
        { 0x8002, 1, 1, 1, ZZ_Z3_PATH_EARLY, ZZ_Z3_WRITE_SAFE },
        { 0x8005, 1, 1, 1, ZZ_Z3_PATH_FAST | ZZ_Z3_PATH_READ_AHEAD,
          ZZ_Z3_WRITE_FAST },
        { 0x8008, 1, 1, 0, 0, 0 },
        { 0x8001, 1, 0, 0, 0, 0 },
    };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t path = 0xaa;
        uint16_t level = 0xaaaa;
        int taken = zz_z3_write_select(cases[i].value, cases[i].two_paths,
                cases[i].early, &path, &level);

        CHECK(taken == cases[i].taken);
        if (cases[i].taken) {
            CHECK(path == cases[i].path);
            CHECK(level == cases[i].level);
        }
    }
}

static void test_z3_write_key(void) {
    static const struct {
        const char *line;
        uint16_t mode;
    } valid[] = {
        { "zorro3_write = fast\n", ZZ_Z3_WRITE_FAST },
        { "zorro3_write = safe\n", ZZ_Z3_WRITE_SAFE },
        { "zorro3_write = fastest\n", ZZ_Z3_WRITE_FASTEST },
    };
    char buf[256];

    /* no key: the fast path */
    zz_config_reset();
    CHECK(parse_str("int2 = on\n") == 1);
    CHECK(!zz_config_get()->z3_write_present);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FAST);

    zz_config_reset();
    CHECK(parse_str("Zorro3_Write = SAFE\n") == 1);
    CHECK(zz_config_get()->z3_write_present);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);

    /* repeated: the last valid line wins */
    zz_config_reset();
    CHECK(parse_str("zorro3_write = safe\nzorro3_write = fast\n") == 2);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FAST);
    zz_config_reset();
    CHECK(parse_str("zorro3_write = fast\nZorro3_Write = Fastest\n") == 2);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FASTEST);

    /* a line that cannot be used selects the safe path, wherever it
     * stands: another value, no value, no `=`, more than `fast`, or a
     * line cut off at the buffer's end */
    static const char *const unusable[] = {
        "zorro3_write = slow\n",
        "zorro3_write = fastest now\n",
        "zorro3_write = faster\n",
        "zorro3_write =\n",
        "zorro3_write\n",
        "zorro3_write fast\n",
        "zorro3_write = fast now\n",
        "zorro3_write:fast = on\n",
        "zorro3_write =                                                  "
        "                                                                "
        " fast\n",
    };
    for (unsigned i = 0; i < sizeof(unusable) / sizeof(unusable[0]); i++) {
        zz_config_reset();
        CHECK(parse_str(unusable[i]) == 0);
        CHECK(!zz_config_get()->z3_write_present);
        CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
        /* and a file regenerated from it boots the same way */
        CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
        CHECK(strcmp(buf, "zorro3_write = safe\n") == 0);
    }
    zz_config_reset();
    CHECK(parse_str("zorro3_write = off\nzorro3_write = fast\n") == 1);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
    CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
    CHECK(strcmp(buf, "zorro3_write = safe\n") == 0);
    zz_config_reset();
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FAST);
    /* a comment after the value is no part of it */
    CHECK(parse_str("zorro3_write = fast # as shipped\n") == 1);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FAST);

    /* the key is runtime state: the file query never answers it */
    uint16_t present = 1;
    CHECK(zz_config_query(ZZ_CONFIG_KEY_Z3_WRITE, &present) == 0);
    CHECK(present == 0);

    /* the audio save's regenerated file keeps the setting */
    for (unsigned i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
        zz_config_reset();
        CHECK(parse_str(valid[i].line) == 1);
        CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
        CHECK(strcmp(buf, valid[i].line) == 0);
        zz_config_reset();
        CHECK(parse_str(buf) == 1);
        CHECK(zz_config_get()->z3_write_present &&
              zz_config_z3_write_boot() == valid[i].mode);
    }

    /* what the boot load decides */
    mock_set_bak_file(NULL);
    mock_set_mount_result(FR_OK);
    mock_set_fire_on_mount(0);
    mock_set_file("zorro3_write = safe\n");
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
    mock_set_file("int2 = on\n");
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FAST);
    /* no file and no backup: nothing asked for the safe path */
    mock_set_file(NULL);
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FAST);
    /* the file went missing mid-save: its backup decides */
    mock_set_bak_file("zorro3_write = safe\n");
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
    mock_set_bak_file(NULL);
    /* a card that does not mount may hold a file that says safe */
    mock_set_file("zorro3_write = fast\n");
    mock_set_mount_result(FR_NOT_READY);
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
    mock_set_mount_result(FR_OK);
    /* so may a file that does not open */
    mock_set_open_result(FR_DISK_ERR);
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
    mock_set_open_result(FR_OK);
    /* a file read while the deadline passed was still read */
    mock_set_fire_on_mount(1);
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FAST);
    /* a mount the deadline cut short was not */
    mock_set_mount_result(FR_NOT_READY);
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
    mock_set_mount_result(FR_OK);
    mock_set_fire_on_mount(0);

    /* A file at the read limit may say safe in the part that was not read,
     * even after a fast line that was. */
    {
        static char big[ZZ_CONFIG_MAX_SIZE];

        memset(big, '#', sizeof(big) - 1);
        big[sizeof(big) - 1] = 0;
        mock_set_file(big);
        CHECK(zz_config_load_fastram(1000, 1) == 0);
        CHECK(zz_config_get()->truncated);
        CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
        memcpy(big, "zorro3_write = fast\n", 20);
        CHECK(zz_config_load_fastram(1000, 1) == 0);
        CHECK(zz_config_get()->truncated && zz_config_get()->z3_write_present);
        CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
        mock_set_file(NULL);
    }

    /* The decision is the cold boot's: the warm reload for Fast RAM at an
     * Amiga reset does not change it, whichever of the two loads failed. */
    mock_set_mount_result(FR_NOT_READY);
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    mock_set_mount_result(FR_OK);
    mock_set_file("zorro3_write = fast\n");
    CHECK(zz_config_fastram_reload_warm(1000) == 0);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
    mock_set_file(NULL);
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    mock_set_open_result(FR_DISK_ERR);
    mock_set_file("zorro3_write = safe\n");
    CHECK(zz_config_fastram_reload_warm(1000) == -1);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FAST);
    mock_set_open_result(FR_OK);
    mock_set_file(NULL);
}

static void test_z2_write_key(void) {
    static const struct {
        const char *line;
        uint16_t mode;
    } valid[] = {
        { "zorro2_write = safe\n", ZZ_Z2_WRITE_SAFE },
        { "zorro2_write = fast\n", ZZ_Z2_WRITE_FAST },
        { "zorro2_write = fastest\n", ZZ_Z2_WRITE_FASTEST },
    };
    char buf[256];

    /* the numbers are REG6 bits 2:1 */
    CHECK(ZZ_Z2_WRITE_SAFE == 0 && ZZ_Z2_WRITE_FAST == 1 &&
          ZZ_Z2_WRITE_FASTEST == 3);

    /* no key: safe, and nothing is written back */
    zz_config_reset();
    CHECK(parse_str("int2 = on\n") == 1);
    CHECK(!zz_config_get()->z2_write_present);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_SAFE);
    CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
    CHECK(strstr(buf, "zorro2_write") == NULL);

    zz_config_reset();
    CHECK(parse_str("Zorro2_Write = FASTEST # experimental\n") == 1);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_FASTEST);

    /* repeated: the last valid line wins */
    zz_config_reset();
    CHECK(parse_str("zorro2_write = fastest\nzorro2_write = fast\n") == 2);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_FAST);

    /* each bus has its own key */
    zz_config_reset();
    CHECK(parse_str("zorro2_write = fastest\nzorro3_write = safe\n") == 2);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_FASTEST);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_SAFE);
    zz_config_reset();
    CHECK(parse_str("zorro3_write = fastest\n") == 1);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_SAFE);
    zz_config_reset();
    CHECK(parse_str("zorro2_write = slow\nzorro3_write = fastest\n") == 1);
    CHECK(zz_config_z3_write_boot() == ZZ_Z3_WRITE_FASTEST);

    /* a line that cannot be used selects safe, even next to a good one */
    static const char *const unusable[] = {
        "zorro2_write = slow\n",
        "zorro2_write = faster\n",
        "zorro2_write = fast now\n",
        "zorro2_write =\n",
        "zorro2_write\n",
        "zorro2_write fastest\n",
        "zorro2_write:fast = on\n",
        "zorro2_write =                                                  "
        "                                                                "
        " fast\n",
        "zorro2_write = slow\nzorro2_write = fastest\n",
        "zorro2_write = fastest\nzorro2_write = fas",
    };
    for (unsigned i = 0; i < sizeof(unusable) / sizeof(unusable[0]); i++) {
        zz_config_reset();
        parse_str(unusable[i]);
        CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_SAFE);
        /* and a file regenerated from it boots the same way */
        CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
        CHECK(strcmp(buf, "zorro2_write = safe\n") == 0);
    }

    /* the audio save's regenerated file keeps the setting */
    for (unsigned i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
        zz_config_reset();
        CHECK(parse_str(valid[i].line) == 1);
        CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
        CHECK(strcmp(buf, valid[i].line) == 0);
        zz_config_reset();
        CHECK(parse_str(buf) == 1);
        CHECK(zz_config_get()->z2_write_present &&
              zz_config_z2_write_boot() == valid[i].mode);
    }

    /* what the boot load decides */
    mock_set_bak_file(NULL);
    mock_set_mount_result(FR_OK);
    mock_set_fire_on_mount(0);
    mock_set_file("zorro2_write = fast\n");
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_FAST);
    /* the warm reload for Fast RAM keeps the cold boot's decision */
    mock_set_file("zorro2_write = fastest\n");
    CHECK(zz_config_fastram_reload_warm(1000) == 0);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_FAST);
    /* the file went missing mid-save: its backup decides */
    mock_set_file(NULL);
    mock_set_bak_file("zorro2_write = fastest\n");
    CHECK(zz_config_load_fastram(1000, 1) == 0);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_FASTEST);
    mock_set_bak_file(NULL);
    /* no file, or no card: safe */
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_SAFE);
    mock_set_file("zorro2_write = fastest\n");
    mock_set_mount_result(FR_NOT_READY);
    CHECK(zz_config_load_fastram(1000, 1) == -1);
    CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_SAFE);
    mock_set_mount_result(FR_OK);

    /* A file at the read limit is only partly read: safe, even after a
     * fastest line that was. */
    {
        static char big[ZZ_CONFIG_MAX_SIZE];

        memset(big, '#', sizeof(big) - 1);
        big[sizeof(big) - 1] = 0;
        memcpy(big, "zorro2_write = fastest\n", 23);
        mock_set_file(big);
        CHECK(zz_config_load_fastram(1000, 1) == 0);
        CHECK(zz_config_get()->truncated && zz_config_get()->z2_write_present);
        CHECK(zz_config_z2_write_boot() == ZZ_Z2_WRITE_SAFE);
        CHECK(zz_config_emit_present_keys(buf, sizeof(buf), 0) > 0);
        CHECK(strcmp(buf, "zorro2_write = safe\n") == 0);
        mock_set_file(NULL);
    }
}

static void test_sample_file_under_budget(void) {
    /* the shipped sample must fit the 4 KiB parse budget and ships
     * fast_ram commented out (fail-closed default) */
    FILE *f = fopen("../../ZZ9000.CFG", "rb");
    if (!f) return; /* unexpected cwd: CI runs from test/config */
    static char buf[ZZ_CONFIG_MAX_SIZE];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    CHECK(n > 0 && n < sizeof(buf) - 1);
    zz_config_reset();
    CHECK(zz_config_parse(buf, (unsigned)n) >= 0);
    CHECK(!zz_config_get()->fast_ram_present);
}

int main(void) {
    test_full_valid_file();
    test_defaults_absent();
    test_case_whitespace_comments();
    test_videocap_aliases();
    test_videocap_profiles();
    test_centered_refresh_round_trip();
    test_videocap_sample();
    test_videocap_phase();
    test_videocap_c28_phase();
    test_videocap_geometry();
    test_videocap_shres_and_crop();
    test_bad_values_skipped();
    test_last_value_wins();
    test_no_trailing_newline();
    test_hdf_name_length();
    test_overlong_line();
    test_gamma_key();
    test_mac_dash_separator();
    test_query_interface();
    test_loader_success();
    test_loader_no_file();
    test_loader_bak_fallback();
    test_hdf_comment_markers();
    test_hdf_off();
    test_loader_no_card();
    test_read_raw();
    test_fastram_key();
    test_fastram_bounded_outcomes();
    test_fastram_poison_edge_forms();
    test_fastram_warm_reload_preserves_other_keys();
    test_fastram_colon_key_with_equals_poison();
    test_fastram_no_mount_reload();
    test_fastram_truncated_file();
    test_fastram_bak_recovery();
    test_fastram_query_and_outcome();
    test_fastram_emit_round_trip();
    test_rasterix_clock_key();
    test_cpu_clock_key();
    test_z3_write_key();
    test_z3_write_select();
    test_z2_write_key();
    test_sample_file_under_budget();

    if (failures) {
        printf("%d/%d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
