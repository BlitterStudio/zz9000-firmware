/*
 * Host unit tests for the ZZ9000 firmware-file restore path.
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <string.h>

#include "fatfs_mock.h"
#include "fw_update.h"
#include "zz_config.h"
#include "zz_regs.h"

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond, msg)                                              \
    do {                                                             \
        g_checks++;                                                  \
        if (!(cond)) {                                               \
            g_fails++;                                               \
            printf("  FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__); \
        }                                                           \
    } while (0)

/* One-way restore: BOOT.bak becomes the active BOOT.bin, and the
 * previously-active image is moved aside to a discard slot. */
static void test_restore_promotes_backup(void) {
    printf("test_restore_promotes_backup\n");
    mock_reset();
    mock_add_file("0:/BOOT.bin", "NEW");
    mock_add_file("0:/BOOT.bak", "OLD");

    uint16_t st = fw_update_restore("BOOT.bin");

    CHECK(st == FWUP_OK, "restore returns OK");
    CHECK(mock_exists("0:/BOOT.bin"), "BOOT.bin still present");
    CHECK(strcmp(mock_tag("0:/BOOT.bin"), "OLD") == 0,
          "BOOT.bin now holds the backup image (OLD)");
    CHECK(!mock_exists("0:/BOOT.bak"), "BOOT.bak consumed");
    CHECK(mock_exists("0:/ZZFWUP.DEL"),
          "replaced firmware moved to a discard slot");
    CHECK(strcmp(mock_tag("0:/ZZFWUP.DEL"), "NEW") == 0,
          "discard slot holds the replaced firmware (NEW)");
}

/* With no backup present, restore must refuse and leave the active
 * firmware completely untouched. */
static void test_restore_without_backup_fails(void) {
    printf("test_restore_without_backup_fails\n");
    mock_reset();
    mock_add_file("0:/BOOT.bin", "ACTIVE");

    uint16_t st = fw_update_restore("BOOT.bin");

    CHECK(st == FWUP_ERR_NO_BACKUP, "restore without backup returns NO_BACKUP");
    CHECK(mock_exists("0:/BOOT.bin"), "active firmware still present");
    CHECK(strcmp(mock_tag("0:/BOOT.bin"), "ACTIVE") == 0,
          "active firmware unchanged");
    CHECK(!mock_exists("0:/ZZFWUP.DEL"), "nothing was discarded");
}

/* If the backup->active promotion fails after the active file was moved
 * aside, restore must roll the active file back so the card keeps a
 * working firmware, and report the failure. */
static void test_restore_rollback_on_promote_failure(void) {
    printf("test_restore_rollback_on_promote_failure\n");
    mock_reset();
    mock_add_file("0:/BOOT.bin", "ACTIVE");
    mock_add_file("0:/BOOT.bak", "BACKUP");
    /* rename #1 = active -> discard (ok); rename #2 = backup -> active (fail). */
    mock_fail_rename_at(2);

    uint16_t st = fw_update_restore("BOOT.bin");

    CHECK(st == FWUP_ERR_RESTORE, "promote failure returns RESTORE error");
    CHECK(mock_exists("0:/BOOT.bin"), "active firmware preserved by rollback");
    CHECK(strcmp(mock_tag("0:/BOOT.bin"), "ACTIVE") == 0,
          "active firmware content intact after rollback");
    CHECK(!mock_exists("0:/ZZFWUP.DEL"), "discard slot rolled back");
    CHECK(mock_exists("0:/BOOT.bak"), "backup still present after failed restore");
}

/* Restore is a standalone operation; it must refuse to run while a
 * push transfer is open rather than corrupt that transfer's state. */
static void test_restore_rejected_while_transfer_open(void) {
    printf("test_restore_rejected_while_transfer_open\n");
    mock_reset();
    CHECK(fw_update_open("OTHER.bin") == FWUP_OK, "a push transfer is open");

    uint16_t st = fw_update_restore("BOOT.bin");

    CHECK(st == FWUP_ERR_STATE, "restore during open transfer returns STATE");

    fw_update_abort();
}

/* When the active file is absent but a backup exists, restore simply
 * promotes the backup into place with nothing to discard. */
static void test_restore_with_missing_active_promotes(void) {
    printf("test_restore_with_missing_active_promotes\n");
    mock_reset();
    mock_add_file("0:/BOOT.bak", "BACKUP");

    uint16_t st = fw_update_restore("BOOT.bin");

    CHECK(st == FWUP_OK, "restore with missing active returns OK");
    CHECK(strcmp(mock_tag("0:/BOOT.bin"), "BACKUP") == 0,
          "backup promoted to active");
    CHECK(!mock_exists("0:/BOOT.bak"), "backup consumed");
    CHECK(!mock_exists("0:/ZZFWUP.DEL"), "nothing discarded");
}

/* A target that already ends in .bak restores from its .old companion,
 * matching the backup-naming rule used when writing files. */
static void test_restore_bak_target_uses_old(void) {
    printf("test_restore_bak_target_uses_old\n");
    mock_reset();
    mock_add_file("0:/BOOT.bak", "ACTIVE");
    mock_add_file("0:/BOOT.old", "PREVIOUS");

    uint16_t st = fw_update_restore("BOOT.bak");

    CHECK(st == FWUP_OK, "restore of .bak target returns OK");
    CHECK(strcmp(mock_tag("0:/BOOT.bak"), "PREVIOUS") == 0,
          ".old companion promoted onto .bak target");
    CHECK(!mock_exists("0:/BOOT.old"), ".old companion consumed");
}

/* The Amiga reads the mirror as one big-endian longword: magic, a
 * sequence that changes on every completion, then the status. The
 * neighbouring ROM bytes stay untouched. */
static void test_status_mirror_layout_and_sequence(void) {
    uint32_t words[3];  /* the mirror is one aligned longword */
    uint8_t *rom = (uint8_t *)words;
    uint8_t *mirror = rom + 4;
    uint8_t first_seq;

    printf("test_status_mirror_layout_and_sequence\n");
    memset(rom, 0xAA, sizeof(words));
    fw_update_publish_status(mirror, FWUP_ERR_WRITE);
    CHECK(mirror[0] == FWUP_STATUS_MIRROR_MAGIC, "magic in byte 0");
    CHECK(mirror[2] == 0x00 && mirror[3] == FWUP_ERR_WRITE,
          "status big-endian in bytes 2..3");
    CHECK(rom[3] == 0xAA && rom[8] == 0xAA, "neighbouring bytes untouched");
    first_seq = mirror[1];

    fw_update_publish_status(mirror, FWUP_OK);
    CHECK(mirror[1] != first_seq, "sequence changes per completion");
    CHECK(mirror[2] == 0x00 && mirror[3] == FWUP_OK,
          "second status published");
}

/* A command runs on its staged copy: other drivers reuse the shared Zorro
 * buffer as soon as the command is accepted, before core 1 runs it. */
static void test_staged_job_runs_on_its_own_copy(void) {
    char shared[96];
    const unsigned char *data;
    unsigned len = 0;

    printf("test_staged_job_runs_on_its_own_copy\n");
    mock_reset();
    fw_update_abort();
    strcpy(shared, "NEW.bin");
    fw_update_stage(FWUP_CMD_OPEN, shared, 0, 0, 0);
    strcpy(shared, "EVIL.bin");
    CHECK(fw_update_run_staged() == FWUP_OK, "staged OPEN succeeds");

    memcpy(shared, "abc", 3);
    fw_update_stage(FWUP_CMD_WRITE, shared, 3, 0, 0);
    memcpy(shared, "xyz", 3);
    CHECK(fw_update_run_staged() == FWUP_OK, "staged WRITE succeeds");

    fw_update_stage(FWUP_CMD_CLOSE, shared, 0, 0, 0);
    CHECK(fw_update_run_staged() == FWUP_OK, "staged CLOSE succeeds");
    CHECK(mock_exists("0:/NEW.bin") && !mock_exists("0:/EVIL.bin"),
          "the staged name was opened, not the overwritten one");
    data = mock_data("0:/NEW.bin", &len);
    CHECK(data && len == 3 && memcmp(data, "abc", 3) == 0,
          "the staged chunk was written, not the overwritten one");
}

/* Staging keeps the command's limits: a name one character too long and
 * a chunk larger than the shared buffer are still refused. */
static void test_staged_job_keeps_limits(void) {
    static char big[24577];
    char name[80];

    printf("test_staged_job_keeps_limits\n");
    mock_reset();
    fw_update_abort();
    memset(name, 'A', 65);
    name[65] = '\0';
    fw_update_stage(FWUP_CMD_OPEN, name, 0, 0, 0);
    CHECK(fw_update_run_staged() == FWUP_ERR_BAD_NAME,
          "a 65-character name is rejected after staging");
    name[64] = '\0';
    fw_update_stage(FWUP_CMD_OPEN, name, 0, 0, 0);
    CHECK(fw_update_run_staged() == FWUP_OK,
          "a 64-character name is accepted after staging");
    fw_update_stage(FWUP_CMD_WRITE, big, sizeof(big), 0, 0);
    CHECK(fw_update_run_staged() == FWUP_ERR_LEN,
          "a chunk over 24 KiB is refused after staging");
    fw_update_abort();
}

/* A module target has one exact uppercase ZZ9K component and an uppercase
 * 8.3 leaf. Rejecting a malformed path must happen before temporary state is
 * created, so a following valid OPEN still works. */
static void test_module_name_validation_and_paths(void) {
    static const char *const accepted[] = {
        "ZZ9K/MPEG2.ZZM", "ZZ9K/WEBP.ZZM", "ZZ9K/A1_B.C3"
    };
    static const char *const rejected[] = {
        "zz9k/X.ZZM", "ZZ9K/../BOOT.bin", "ZZ9K/A/B.ZZM", "ZZ9K/",
        "ZZ9K/ABCDEFGHI.ZZM", "ZZ9K/A.TOOLONG", "ZZ9K/a.ZZM"
    };

    printf("test_module_name_validation_and_paths\n");
    mock_reset();
    for (unsigned i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
        CHECK(fw_update_open(accepted[i]) == FWUP_OK, "valid module target opens");
        CHECK(fw_update_abort() == FWUP_OK, "valid module target aborts");
    }
    for (unsigned i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
        CHECK(fw_update_open(rejected[i]) == FWUP_ERR_BAD_NAME,
              "malformed module target is rejected");
    }

    CHECK(fw_update_open("ZZ9K/MPEG2.ZZM") == FWUP_OK, "module update opens");
    CHECK(fw_update_write("new", 3) == FWUP_OK, "module update writes");
    mock_add_file("0:/ZZ9K/MPEG2.ZZM", "old");
    CHECK(fw_update_close() == FWUP_OK, "module update commits");
    CHECK(mock_exists("0:/ZZ9K/MPEG2.BAK"), "backup remains in module directory");
    CHECK(mock_exists("0:/ZZ9K/MPEG2.ZZM"), "module target remains in directory");
}

/* Replacing a target that already has a retained backup must preserve all
 * three generations in order. This covers both the legacy root and module
 * directory discard paths. */
static void test_commit_displaces_existing_backup(void) {
    printf("test_commit_displaces_existing_backup\n");
    mock_reset();
    mock_add_file("0:/BOOT.bin", "active");
    mock_add_file("0:/BOOT.bak", "backup");
    CHECK(fw_update_open("BOOT.bin") == FWUP_OK, "root update opens");
    CHECK(fw_update_write("new", 3) == FWUP_OK, "root update writes");
    CHECK(fw_update_close() == FWUP_OK, "root update commits");
    CHECK(strcmp(mock_tag("0:/ZZFWUP.DEL"), "backup") == 0,
          "root retained backup goes to discard");
    CHECK(strcmp(mock_tag("0:/BOOT.bak"), "active") == 0,
          "root active becomes backup");

    mock_reset();
    mock_add_file("0:/ZZ9K/MPEG2.ZZM", "active");
    mock_add_file("0:/ZZ9K/MPEG2.BAK", "backup");
    CHECK(fw_update_open("ZZ9K/MPEG2.ZZM") == FWUP_OK, "module update opens");
    CHECK(fw_update_write("new", 3) == FWUP_OK, "module update writes");
    CHECK(fw_update_close() == FWUP_OK, "module update commits");
    CHECK(strcmp(mock_tag("0:/ZZ9K/ZZFWUP.DEL"), "backup") == 0,
          "module retained backup goes to module discard");
    CHECK(strcmp(mock_tag("0:/ZZ9K/MPEG2.BAK"), "active") == 0,
          "module active becomes backup");
}

static void test_commit_fails_when_discard_slots_full(void) {
    char path[32];
    printf("test_commit_fails_when_discard_slots_full\n");
    mock_reset();
    mock_add_file("0:/BOOT.bin", "active");
    mock_add_file("0:/BOOT.bak", "backup");
    mock_add_file("0:/ZZFWUP.DEL", "discard");
    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "0:/ZZFWUP%02d.DEL", i);
        mock_add_file(path, "discard");
    }
    CHECK(fw_update_open("BOOT.bin") == FWUP_OK, "full-discard update opens");
    CHECK(fw_update_write("new", 3) == FWUP_OK, "full-discard update writes");
    CHECK(fw_update_close() == FWUP_ERR_CLOSE, "full discard set rejects commit");
    CHECK(strcmp(mock_tag("0:/BOOT.bin"), "active") == 0,
          "active target remains untouched");
    CHECK(strcmp(mock_tag("0:/BOOT.bak"), "backup") == 0,
          "retained backup remains untouched");
    fw_update_abort();
}

/* Boot cleanup must release every module-directory discard slot, just as it
 * does the root slots. A missing module directory is also harmless. */
static void test_cleanup_releases_module_discard_slots(void) {
    char path[32];

    printf("test_cleanup_releases_module_discard_slots\n");
    mock_reset();
    mock_add_file("0:/ZZ9K/MPEG2.ZZM", "active");
    mock_add_file("0:/ZZ9K/MPEG2.BAK", "backup");
    for (int i = 0; i <= 8; i++) {
        CHECK(fw_update_open("ZZ9K/MPEG2.ZZM") == FWUP_OK,
              "module update opens while a discard slot remains");
        CHECK(fw_update_write("new", 3) == FWUP_OK,
              "module update writes while a discard slot remains");
        CHECK(fw_update_close() == FWUP_OK,
              "module update commits while a discard slot remains");
    }
    CHECK(fw_update_open("ZZ9K/MPEG2.ZZM") == FWUP_OK,
          "module update opens with all discard slots full");
    CHECK(fw_update_write("new", 3) == FWUP_OK,
          "module update writes with all discard slots full");
    CHECK(fw_update_close() == FWUP_ERR_CLOSE,
          "full module discard set rejects commit before boot cleanup");
    fw_update_abort();

    mock_add_file("0:/ZZFWUP.DEL", "root discard");
    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "0:/ZZFWUP%02d.DEL", i);
        mock_add_file(path, "root discard");
    }
    fw_update_cleanup_backups();
    CHECK(!mock_exists("0:/ZZFWUP.DEL"), "cleanup removes root default discard");
    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "0:/ZZFWUP%02d.DEL", i);
        CHECK(!mock_exists(path), "cleanup removes root numbered discard");
    }
    CHECK(!mock_exists("0:/ZZ9K/ZZFWUP.DEL"),
          "cleanup removes module default discard");
    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "0:/ZZ9K/ZZFWUP%02d.DEL", i);
        CHECK(!mock_exists(path), "cleanup removes module numbered discard");
    }

    CHECK(fw_update_open("ZZ9K/MPEG2.ZZM") == FWUP_OK,
          "module update opens after boot cleanup");
    CHECK(fw_update_write("new", 3) == FWUP_OK,
          "module update writes after boot cleanup");
    CHECK(fw_update_close() == FWUP_OK,
          "module update commits after boot cleanup");

    mock_reset();
    mock_add_file("0:/ZZFWUP.DEL", "root discard");
    fw_update_cleanup_backups();
    CHECK(!mock_exists("0:/ZZFWUP.DEL"),
          "cleanup tolerates a missing module directory");
}

/* Core 0 sees a queued job as busy until it retires; the result is taken
 * once. A job that faulted reports its command's error; a job dropped
 * with the task queue (Amiga reset) leaves no result. */
static void test_job_retirement(void) {
    uint16_t result = 0xFFFF;
    char shared[8] = "x";

    printf("test_job_retirement\n");
    fw_update_stage(FWUP_CMD_WRITE, shared, 1, 0, 0);
    fw_update_mark_queued();
    CHECK(fw_update_busy(), "a queued job is busy");
    CHECK(!fw_update_take_result(&result), "no result before it retires");
    fw_update_retire(FWUP_ERR_WRITE);
    CHECK(!fw_update_busy(), "a retired job is no longer busy");
    CHECK(fw_update_take_result(&result) && result == FWUP_ERR_WRITE,
          "the retired result is taken");
    CHECK(!fw_update_take_result(&result), "the result is taken only once");

    fw_update_mark_queued();
    fw_update_retire_failed();
    CHECK(fw_update_take_result(&result) && result == FWUP_ERR_WRITE,
          "a faulted WRITE reports WRITE's error");
    fw_update_stage(FWUP_CMD_OPEN, "BOOT.bin", 0, 0, 0);
    fw_update_mark_queued();
    fw_update_retire_failed();
    CHECK(fw_update_take_result(&result) && result == FWUP_ERR_OPEN,
          "a faulted OPEN reports OPEN's error");

    fw_update_mark_queued();
    fw_update_forget_queued();
    CHECK(!fw_update_busy() && !fw_update_take_result(&result),
          "a dropped job is neither busy nor has a result");
}

/* The client sequence of the CRC protocol and the literal values a client
 * (ZZFwUpdate) is built against. */
_Static_assert(REG_ZZ_FWUP_CRC_HI == 0xAE, "CRC high word register");
_Static_assert(REG_ZZ_FWUP_CRC_LO == 0xBE, "CRC low word register");
_Static_assert(FWUP_ERR_CRC == 0x0C, "CRC status");
_Static_assert(ZZ_CONFIG_KEY_FWUP_CRC == 38, "CRC capability key");
_Static_assert(FWUP_CRC_ABI == 1, "CRC ABI");

/* CRC-32/ISO-HDLC computed bit by bit, independent of the firmware code. */
static uint32_t ref_crc32(const void *data, size_t n) {
    const unsigned char *p = data;
    uint32_t crc = 0xFFFFFFFFu;

    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* What the register handlers in main.c do, in the same order: the client
 * writes HI then LO, and the CMD write takes the armed value into the
 * command that is then staged and run. */
static void arm_crc(uint32_t crc) {
    fw_update_crc_write_hi((uint16_t)(crc >> 16));
    fw_update_crc_write_lo((uint16_t)crc);
}

static uint16_t submit(uint16_t cmd, const void *shared, uint32_t len) {
    char name[96] = "";
    uint32_t crc = 0;
    int has_crc = fw_update_crc_take(&crc);

    /* OPEN and RESTORE copy a fixed-size name window out of the buffer. */
    if (cmd == FWUP_CMD_OPEN || cmd == FWUP_CMD_RESTORE) {
        strncpy(name, shared, sizeof(name) - 1);
        shared = name;
    }
    fw_update_stage(cmd, shared, len, has_crc, crc);
    return fw_update_run_staged();
}

static void fill(unsigned char *buf, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; i++)
        buf[i] = (unsigned char)(seed * 31u + i * 7u + (i >> 3));
}

static void test_crc_matches_zlib_check_value(void) {
    printf("test_crc_matches_zlib_check_value\n");
    CHECK(ref_crc32("123456789", 9) == 0xCBF43926u, "reference check value");
    mock_reset();
    fw_update_abort();
    CHECK(submit(FWUP_CMD_OPEN, "A.bin", 0) == FWUP_OK, "OPEN");
    arm_crc(0xCBF43926u);
    CHECK(submit(FWUP_CMD_WRITE, "123456789", 9) == FWUP_OK,
          "the standard CRC-32 of 123456789 is accepted");
    arm_crc(0xCBF43927u);
    CHECK(submit(FWUP_CMD_WRITE, "123456789", 9) == FWUP_ERR_CRC,
          "a CRC off by one bit is refused");
    fw_update_abort();
}

/* A chunk damaged in the shared buffer before the job copied it (the
 * first 64 bytes overwritten by another client) is refused, nothing is
 * appended, the transfer stays open, and sending the chunk again with the
 * right bytes completes a file whose content and whole-file CRC are right. */
static void test_chunk_crc_mismatch_then_resend(void) {
    unsigned char first[200], second[200], bad[200], file[400];
    const unsigned char *data;
    unsigned len = 0;

    printf("test_chunk_crc_mismatch_then_resend\n");
    mock_reset();
    fw_update_abort();
    fill(first, sizeof(first), 1);
    fill(second, sizeof(second), 2);
    memcpy(bad, second, sizeof(bad));
    memset(bad, 0xEE, 64);
    memcpy(file, first, sizeof(first));
    memcpy(file + sizeof(first), second, sizeof(second));

    CHECK(submit(FWUP_CMD_OPEN, "BOOT.bin", 0) == FWUP_OK, "OPEN");
    arm_crc(ref_crc32(first, sizeof(first)));
    CHECK(submit(FWUP_CMD_WRITE, first, sizeof(first)) == FWUP_OK,
          "a chunk with the right CRC is appended");

    arm_crc(ref_crc32(second, sizeof(second)));
    CHECK(submit(FWUP_CMD_WRITE, bad, sizeof(bad)) == FWUP_ERR_CRC,
          "a damaged chunk returns FWUP_ERR_CRC");
    data = mock_data("0:/ZZFWUP.TMP", &len);
    CHECK(data && len == sizeof(first), "the damaged chunk appended nothing");

    arm_crc(ref_crc32(second, sizeof(second)));
    CHECK(submit(FWUP_CMD_WRITE, second, sizeof(second)) == FWUP_OK,
          "the resent chunk is appended");

    arm_crc(ref_crc32(file, sizeof(file)));
    CHECK(submit(FWUP_CMD_CLOSE, "", 0) == FWUP_OK,
          "CLOSE with the CRC of the whole file commits");
    data = mock_data("0:/BOOT.bin", &len);
    CHECK(data && len == sizeof(file) && memcmp(data, file, sizeof(file)) == 0,
          "the committed file holds both good chunks in order");
    CHECK(!mock_exists("0:/ZZFWUP.TMP"), "no temporary file is left");
}

/* A wrong whole-file CRC discards the transfer like ABORT: the previous
 * target and its backup slot are untouched and the state is idle. */
static void test_close_crc_mismatch_discards(void) {
    unsigned char chunk[100];

    printf("test_close_crc_mismatch_discards\n");
    mock_reset();
    fw_update_abort();
    mock_add_file("0:/BOOT.bin", "OLD");
    fill(chunk, sizeof(chunk), 3);

    CHECK(submit(FWUP_CMD_OPEN, "BOOT.bin", 0) == FWUP_OK, "OPEN");
    arm_crc(ref_crc32(chunk, sizeof(chunk)));
    CHECK(submit(FWUP_CMD_WRITE, chunk, sizeof(chunk)) == FWUP_OK, "WRITE");
    arm_crc(ref_crc32(chunk, sizeof(chunk)) ^ 1u);
    CHECK(submit(FWUP_CMD_CLOSE, "", 0) == FWUP_ERR_CRC,
          "CLOSE with a wrong CRC returns FWUP_ERR_CRC");
    CHECK(strcmp(mock_tag("0:/BOOT.bin"), "OLD") == 0,
          "the previous BOOT.bin is untouched");
    CHECK(!mock_exists("0:/BOOT.bak"), "no backup was made");
    CHECK(!mock_exists("0:/ZZFWUP.TMP"), "the temporary file is gone");
    CHECK(submit(FWUP_CMD_WRITE, chunk, sizeof(chunk)) == FWUP_ERR_STATE,
          "the state is idle: a WRITE has no transfer");
    CHECK(submit(FWUP_CMD_CLOSE, "", 0) == FWUP_ERR_STATE,
          "the state is idle: a CLOSE has no transfer");
}

/* The whole-file CRC covers what was appended, not what was refused, and
 * OPEN starts it afresh. */
static void test_running_crc_counts_appended_bytes_only(void) {
    unsigned char a[64], b[64], c[64];

    printf("test_running_crc_counts_appended_bytes_only\n");
    mock_reset();
    fw_update_abort();
    fill(a, sizeof(a), 4);
    fill(b, sizeof(b), 5);
    fill(c, sizeof(c), 6);

    CHECK(submit(FWUP_CMD_OPEN, "X.bin", 0) == FWUP_OK, "OPEN");
    CHECK(submit(FWUP_CMD_WRITE, c, sizeof(c)) == FWUP_OK, "chunk of a");
    CHECK(submit(FWUP_CMD_ABORT, "", 0) == FWUP_OK, "ABORT");

    CHECK(submit(FWUP_CMD_OPEN, "X.bin", 0) == FWUP_OK, "OPEN again");
    CHECK(submit(FWUP_CMD_WRITE, a, sizeof(a)) == FWUP_OK, "a");
    arm_crc(ref_crc32(b, sizeof(b)));
    CHECK(submit(FWUP_CMD_WRITE, c, sizeof(c)) == FWUP_ERR_CRC, "wrong b");
    arm_crc(ref_crc32(b, sizeof(b)));
    CHECK(submit(FWUP_CMD_WRITE, b, sizeof(b)) == FWUP_OK, "b");
    {
        unsigned char ab[128];
        memcpy(ab, a, sizeof(a));
        memcpy(ab + sizeof(a), b, sizeof(b));
        arm_crc(ref_crc32(ab, sizeof(ab)));
    }
    CHECK(submit(FWUP_CMD_CLOSE, "", 0) == FWUP_OK,
          "CLOSE matches a+b: the refused chunk and the aborted transfer "
          "are not counted");

    mock_reset();
    CHECK(submit(FWUP_CMD_OPEN, "E.bin", 0) == FWUP_OK, "OPEN empty");
    arm_crc(0);
    CHECK(submit(FWUP_CMD_CLOSE, "", 0) == FWUP_OK,
          "an empty file has CRC 0");
}

/* A full card can append part of a chunk before the write fails. If the
 * client then sends the chunk again, the file holds the partial copy too,
 * and the CRC of the file the client meant to send must not pass. */
static void test_short_write_fails_the_file_crc(void) {
    unsigned char a[64], b[64], ab[128];

    printf("test_short_write_fails_the_file_crc\n");
    mock_reset();
    fw_update_abort();
    mock_add_file("0:/BOOT.bin", "OLD");
    fill(a, sizeof(a), 7);
    fill(b, sizeof(b), 8);
    memcpy(ab, a, sizeof(a));
    memcpy(ab + sizeof(a), b, sizeof(b));

    CHECK(submit(FWUP_CMD_OPEN, "BOOT.bin", 0) == FWUP_OK, "OPEN");
    arm_crc(ref_crc32(a, sizeof(a)));
    CHECK(submit(FWUP_CMD_WRITE, a, sizeof(a)) == FWUP_OK, "a");
    mock_short_write_next(10);
    arm_crc(ref_crc32(b, sizeof(b)));
    CHECK(submit(FWUP_CMD_WRITE, b, sizeof(b)) == FWUP_ERR_WRITE,
          "a short write fails the chunk");
    arm_crc(ref_crc32(b, sizeof(b)));
    CHECK(submit(FWUP_CMD_WRITE, b, sizeof(b)) == FWUP_OK, "b again");
    arm_crc(ref_crc32(ab, sizeof(ab)));
    CHECK(submit(FWUP_CMD_CLOSE, "", 0) == FWUP_ERR_CRC,
          "CLOSE refuses the file that holds the partial chunk");
    CHECK(strcmp(mock_tag("0:/BOOT.bin"), "OLD") == 0,
          "the previous BOOT.bin is untouched");
}

/* A client without the CRC registers (old ZZFwUpdate) is served as before:
 * nothing is checked and every command runs. */
static void test_no_crc_behaves_as_before(void) {
    unsigned char chunk[100];
    const unsigned char *data;
    unsigned len = 0;

    printf("test_no_crc_behaves_as_before\n");
    mock_reset();
    fw_update_abort();
    fill(chunk, sizeof(chunk), 7);
    CHECK(submit(FWUP_CMD_OPEN, "BOOT.bin", 0) == FWUP_OK, "OPEN");
    CHECK(submit(FWUP_CMD_WRITE, chunk, sizeof(chunk)) == FWUP_OK,
          "WRITE without a CRC appends");
    CHECK(submit(FWUP_CMD_CLOSE, "", 0) == FWUP_OK,
          "CLOSE without a CRC commits");
    data = mock_data("0:/BOOT.bin", &len);
    CHECK(data && len == sizeof(chunk) && memcmp(data, chunk, len) == 0,
          "the data is committed unchecked");
}

/* A CRC applies to the one command that takes it. */
static void test_armed_crc_is_consumed_by_one_command(void) {
    unsigned char chunk[50], other[50];
    uint32_t crc = 0;

    printf("test_armed_crc_is_consumed_by_one_command\n");
    mock_reset();
    fw_update_abort();
    fill(chunk, sizeof(chunk), 8);
    fill(other, sizeof(other), 9);

    /* HI alone does not arm. */
    fw_update_crc_write_hi(0x1234);
    CHECK(!fw_update_crc_take(&crc), "HI alone does not arm");
    fw_update_crc_write_lo(0x5678);
    CHECK(fw_update_crc_take(&crc) && crc == 0x12345678u,
          "HI then LO arm the 32-bit value");
    CHECK(!fw_update_crc_take(&crc), "taking disarms");

    /* A WRITE takes the CRC; the WRITE after it is not checked. */
    CHECK(submit(FWUP_CMD_OPEN, "A.bin", 0) == FWUP_OK, "OPEN");
    arm_crc(ref_crc32(chunk, sizeof(chunk)));
    CHECK(submit(FWUP_CMD_WRITE, chunk, sizeof(chunk)) == FWUP_OK, "WRITE");
    CHECK(submit(FWUP_CMD_WRITE, other, sizeof(other)) == FWUP_OK,
          "the next WRITE does not inherit the CRC");

    /* OPEN, ABORT and RESTORE consume a CRC without using it. */
    arm_crc(0xDEADBEEFu);
    CHECK(submit(FWUP_CMD_OPEN, "A.bin", 0) == FWUP_OK,
          "OPEN ignores an armed CRC");
    CHECK(!fw_update_crc_take(&crc), "OPEN consumed it");
    arm_crc(0xDEADBEEFu);
    CHECK(submit(FWUP_CMD_WRITE, chunk, sizeof(chunk)) == FWUP_ERR_CRC,
          "the CRC meant for OPEN does not reach a later WRITE");
    arm_crc(0xDEADBEEFu);
    CHECK(submit(FWUP_CMD_ABORT, "", 0) == FWUP_OK,
          "ABORT ignores an armed CRC");
    CHECK(!fw_update_crc_take(&crc), "ABORT consumed it");
    mock_add_file("0:/R.bak", "BAK");
    arm_crc(0xDEADBEEFu);
    CHECK(submit(FWUP_CMD_RESTORE, "R.bin", 0) == FWUP_OK,
          "RESTORE ignores an armed CRC");
    CHECK(!fw_update_crc_take(&crc), "RESTORE consumed it");
}

/* The CRC a command took is staged with it: one written afterwards, for
 * the next command, cannot reach a job that is already queued. */
static void test_staged_job_keeps_its_own_crc(void) {
    unsigned char chunk[50];
    uint32_t crc = 0;
    int has_crc;
    uint16_t result = 0;

    printf("test_staged_job_keeps_its_own_crc\n");
    mock_reset();
    fw_update_abort();
    fill(chunk, sizeof(chunk), 10);
    CHECK(submit(FWUP_CMD_OPEN, "A.bin", 0) == FWUP_OK, "OPEN");

    arm_crc(ref_crc32(chunk, sizeof(chunk)) ^ 1u);
    has_crc = fw_update_crc_take(&crc);
    fw_update_stage(FWUP_CMD_WRITE, chunk, sizeof(chunk), has_crc, crc);
    fw_update_mark_queued();
    arm_crc(ref_crc32(chunk, sizeof(chunk))); /* for the next command */
    CHECK(fw_update_run_staged() == FWUP_ERR_CRC,
          "the queued WRITE is checked against its own CRC");
    fw_update_retire(FWUP_ERR_CRC);
    CHECK(fw_update_take_result(&result) && result == FWUP_ERR_CRC,
          "the CRC status retires like any other");
    CHECK(fw_update_crc_take(&crc) && crc == ref_crc32(chunk, sizeof(chunk)),
          "the CRC written for the next command is still armed for it");
    fw_update_abort();

    /* A job staged without a CRC stays unchecked after one was armed. */
    CHECK(submit(FWUP_CMD_OPEN, "A.bin", 0) == FWUP_OK, "OPEN");
    fw_update_stage(FWUP_CMD_WRITE, chunk, sizeof(chunk), 0, 0);
    arm_crc(0xDEADBEEFu);
    CHECK(fw_update_run_staged() == FWUP_OK,
          "a job staged without a CRC is not checked");
    fw_update_abort();
}

/* An Amiga reset clears a CRC that was written but not yet taken, and
 * the half-written pair. */
static void test_reset_disarms_crc(void) {
    uint32_t crc = 0;

    printf("test_reset_disarms_crc\n");
    mock_reset();
    arm_crc(0xDEADBEEFu);
    fw_update_reset();
    CHECK(!fw_update_crc_take(&crc), "a reset disarms the CRC");

    fw_update_crc_write_hi(0xDEAD);
    fw_update_reset();
    fw_update_crc_write_lo(0x0001);
    CHECK(fw_update_crc_take(&crc) && crc == 0x00000001u,
          "a reset also drops a stored high word");
}

static void test_crc_capability_and_mirror(void) {
    uint16_t present = 0;
    uint32_t words[3];
    uint8_t *mirror = (uint8_t *)&words[1];

    printf("test_crc_capability_and_mirror\n");
    CHECK(fw_update_crc_query(&present) == 1 && present == 1,
          "ZZ_CONFIG_KEY_FWUP_CRC is present with value 1");
    fw_update_publish_status(mirror, FWUP_ERR_CRC);
    CHECK(mirror[0] == FWUP_STATUS_MIRROR_MAGIC && mirror[2] == 0x00 &&
          mirror[3] == 0x0C, "the status mirror carries FWUP_ERR_CRC");
}

int main(void) {
    test_restore_promotes_backup();
    test_restore_without_backup_fails();
    test_restore_rollback_on_promote_failure();
    test_restore_rejected_while_transfer_open();
    test_restore_with_missing_active_promotes();
    test_restore_bak_target_uses_old();
    test_status_mirror_layout_and_sequence();
    test_staged_job_runs_on_its_own_copy();
    test_staged_job_keeps_limits();
    test_job_retirement();
    test_module_name_validation_and_paths();
    test_commit_displaces_existing_backup();
    test_commit_fails_when_discard_slots_full();
    test_cleanup_releases_module_discard_slots();
    test_crc_matches_zlib_check_value();
    test_chunk_crc_mismatch_then_resend();
    test_close_crc_mismatch_discards();
    test_running_crc_counts_appended_bytes_only();
    test_short_write_fails_the_file_crc();
    test_no_crc_behaves_as_before();
    test_armed_crc_is_consumed_by_one_command();
    test_staged_job_keeps_its_own_crc();
    test_reset_disarms_crc();
    test_crc_capability_and_mirror();
    printf("\n%d checks, %d failures\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
