/*
 * Host test for the firmware build id config query keys.
 *
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include <stdio.h>
#include "build_id.h"
#include "zz_config.h"
#include "zz_regs.h"
#include "../../sdk/include/zz9k/abi.h"

_Static_assert(ZZ_CONFIG_KEY_BUILD_ID_HI == 42, "build id high word key");
_Static_assert(ZZ_CONFIG_KEY_BUILD_ID_MID == 43, "build id middle word key");
_Static_assert(ZZ_CONFIG_KEY_BUILD_ID_LO == 44, "build id low word key");
_Static_assert(ZZ_CONFIG_KEY_BUILD_DIRTY == 45, "build dirty key");
_Static_assert(ZZ_CONFIG_KEY_SCROLL_COPY_PROFILE == 46,
               "scroll copy profile key");
_Static_assert(ZZ9K_CFG_KEY_SCROLL_COPY_PROFILE ==
               ZZ_CONFIG_KEY_SCROLL_COPY_PROFILE,
               "SDK and firmware scroll copy profile keys differ");
_Static_assert(ZZ_CONFIG_KEY_RASTERIX_CLOCK == 47, "RasterIX clock key");
_Static_assert(ZZ9K_CFG_KEY_RASTERIX_CLOCK == ZZ_CONFIG_KEY_RASTERIX_CLOCK,
               "SDK and firmware RasterIX clock keys differ");
_Static_assert(ZZ9K_REG_RASTERIX_CLOCK == REG_ZZ_RASTERIX_CLOCK,
               "SDK and firmware RasterIX clock registers differ");
_Static_assert(ZZ_CONFIG_KEY_CPU_CLOCK == 48, "CPU clock key");
_Static_assert(ZZ9K_CFG_KEY_CPU_CLOCK == ZZ_CONFIG_KEY_CPU_CLOCK,
               "SDK and firmware CPU clock keys differ");
_Static_assert(REG_ZZ_CPU_CLOCK == 0x13c, "CPU clock register");
_Static_assert(ZZ9K_REG_CPU_CLOCK == REG_ZZ_CPU_CLOCK,
               "SDK and firmware CPU clock registers differ");
_Static_assert(ZZ9K_CPU_CLOCK_AUTO == CPU_CLOCK_AUTO &&
               ZZ9K_CPU_CLOCK_PERFORMANCE == CPU_CLOCK_PERFORMANCE &&
               ZZ9K_CPU_CLOCK_POWERSAVE == CPU_CLOCK_POWERSAVE,
               "SDK and firmware CPU clock policies differ");
_Static_assert(ZZ9K_CPU_CLOCK_LOW == CPU_CLOCK_LOW &&
               ZZ9K_CPU_CLOCK_DEEP == CPU_CLOCK_DEEP,
               "SDK and firmware CPU clock state bits differ");
_Static_assert(ZZ_CONFIG_KEY_CPU_OVERCLOCK == 52, "CPU overclock key");
_Static_assert(ZZ9K_CFG_KEY_CPU_OVERCLOCK == ZZ_CONFIG_KEY_CPU_OVERCLOCK,
               "SDK and firmware CPU overclock keys differ");
_Static_assert(ZZ_CONFIG_KEY_CPU_THERMAL == 53 &&
               ZZ9K_CFG_KEY_CPU_THERMAL == ZZ_CONFIG_KEY_CPU_THERMAL &&
               ZZ9K_CPU_THERMAL_MHZ_MASK == CPU_THERMAL_MHZ_MASK &&
               ZZ9K_CPU_THERMAL_SHIFT == CPU_THERMAL_SHIFT &&
               ZZ9K_CPU_THERMAL_900 == CPU_THERMAL_900 &&
               ZZ9K_CPU_THERMAL_667 == CPU_THERMAL_667 &&
               ZZ9K_CPU_THERMAL_500 == CPU_THERMAL_500,
               "SDK and firmware thermal status differ");
_Static_assert(ZZ_CONFIG_KEY_Z3_WRITE == 50, "Zorro III write path key");
_Static_assert(ZZ9K_CFG_KEY_Z3_WRITE == ZZ_CONFIG_KEY_Z3_WRITE,
               "SDK and firmware Zorro III write path keys differ");
_Static_assert(REG_ZZ_Z3_WRITE == 0x140, "Zorro III write path register");
_Static_assert(ZZ9K_REG_Z3_WRITE == REG_ZZ_Z3_WRITE,
               "SDK and firmware Zorro III write path registers differ");
_Static_assert(ZZ9K_Z3_WRITE_SAFE == ZZ_Z3_WRITE_SAFE &&
               ZZ9K_Z3_WRITE_FAST == ZZ_Z3_WRITE_FAST &&
               ZZ9K_Z3_WRITE_FASTEST == ZZ_Z3_WRITE_FASTEST,
               "SDK and firmware Zorro III write paths differ");
/* The RTG driver carries these two without the firmware header. */
_Static_assert(ZZ_Z3_WRITE_FASTEST == 3, "Zorro III fastest level");
_Static_assert(REG_ZZ_BLITTER_ASYNC == 0x144 &&
               ZZ_BLITTER_ASYNC_MAGIC == 0x42410000U,
               "asynchronous blitter register");

static int failures = 0;
static int checks = 0;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* One query. The flag starts at the opposite of what the caller expects,
 * so a query that leaves it alone fails the check. */
static int answers(uint16_t key, const char *git, const char *dirty,
                   uint16_t want_value, uint16_t want_present) {
    uint16_t present = !want_present;
    uint16_t value = build_id_query(key, git, dirty, &present);

    if (value != want_value || present != want_present) {
        printf("key %u git \"%s\" dirty \"%s\": value 0x%04x present %u, "
               "want 0x%04x present %u\n", (unsigned)key, git, dirty,
               (unsigned)value, (unsigned)present, (unsigned)want_value,
               (unsigned)want_present);
        return 0;
    }
    return 1;
}

static void check_no_build_id(const char *git) {
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_HI, git, "clean", 0, 0));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_MID, git, "clean", 0, 0));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_LO, git, "clean", 0, 0));
}

static void test_build_id_words(void) {
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_HI, "e584154ba767", "clean",
                  0xe584, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_MID, "e584154ba767", "clean",
                  0x154b, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_LO, "e584154ba767", "clean",
                  0xa767, 1));

    /* every digit value, and a word that is zero while present */
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_HI, "0123456789ab", "clean",
                  0x0123, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_MID, "0123456789ab", "clean",
                  0x4567, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_LO, "0123456789ab", "clean",
                  0x89ab, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_HI, "cdef00000000", "clean",
                  0xcdef, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_LO, "cdef00000000", "clean",
                  0, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_MID, "ABCDEF012345", "clean",
                  0xef01, 1));
}

static void test_build_id_absent(void) {
    check_no_build_id("unknown");
    check_no_build_id("");
    check_no_build_id("e584154ba76");   /* 11 digits */
    check_no_build_id("e584154ba7670"); /* 13 digits */
    check_no_build_id("e584154bg767");  /* g is no hex digit */
    check_no_build_id("e584154ba76 ");
    check_no_build_id("0xe584154ba7");
}

static void test_build_dirty(void) {
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_DIRTY, "e584154ba767", "clean", 0, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_DIRTY, "e584154ba767", "dirty", 1, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_DIRTY, "e584154ba767", "unknown",
                  0, 0));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_DIRTY, "e584154ba767", "", 0, 0));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_DIRTY, "e584154ba767", "dirty1",
                  0, 0));
}

/* The id and the dirty flag are answered from separate strings. */
static void test_strings_are_independent(void) {
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_DIRTY, "unknown", "dirty", 1, 1));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_ID_LO, "e584154ba767", "unknown",
                  0xa767, 1));
}

static void test_other_keys_absent(void) {
    CHECK(answers(ZZ_CONFIG_KEY_P2D_MASK, "e584154ba767", "dirty", 0, 0));
    CHECK(answers(ZZ_CONFIG_KEY_BUILD_DIRTY + 1, "e584154ba767", "dirty",
                  0, 0));
}

int main(void) {
    test_build_id_words();
    test_build_id_absent();
    test_build_dirty();
    test_strings_are_independent();
    test_other_keys_absent();

    if (failures) {
        printf("%d/%d checks FAILED\n", failures, checks);
        return 1;
    }
    printf("all %d checks passed\n", checks);
    return 0;
}
