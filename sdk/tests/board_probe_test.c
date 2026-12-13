/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../host/src/zz9k_board_probe.h"
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#define BOARD_A 0x40000000U
#define BOARD_B 0x48000000U
#define BOARD_SIZE 0x08000000U
#define LEGACY_BOARD 0x50000000U

static unsigned reads;

static uint16_t read_reg(uint32_t base, uint32_t offset)
{
  ++reads;
  assert(base == BOARD_A || base == BOARD_B || base == LEGACY_BOARD);
  if (offset == 0x100U) {
    return base == LEGACY_BOARD ? 0xffffU : 0x5a39U;
  }
  assert(base != LEGACY_BOARD);
  if (offset == 0x102U) {
    return base == BOARD_A ? 0x0200U : 0x0201U;
  }
  assert(offset == 0xf4U);
  return base == BOARD_A ? 0x0002U : 0x0003U;
}

static ZZ9KBoardInfo probe(uint32_t base, uint32_t size, int shut_up)
{
  ZZ9KBoardInfo info = {{base, size, ZZ9K_PRODUCT_Z3, 3U, 0U}, 0U};

  zz9k_probe_board(&info, shut_up, read_reg);
  assert(info.board.board_addr == base && info.board.board_size == size);
  return info;
}

static void test_address_selection(void)
{
  const ZZ9KBoard a = {BOARD_A, BOARD_SIZE, ZZ9K_PRODUCT_Z3, 3U, 0U};
  const ZZ9KBoard b = {BOARD_B, BOARD_SIZE, ZZ9K_PRODUCT_Z3, 3U, 0U};
  ZZ9KBoard board = {0};
  struct ZZ9KBoardSelection sel = {BOARD_A, &board, ZZ9K_STATUS_NOT_FOUND, 1, 0};

  assert(zz9k_select_board(&sel, &a, 0));
  assert(sel.status == ZZ9K_STATUS_OK && sel.is_default);
  assert(board.board_addr == BOARD_A && board.board_size == BOARD_SIZE);

  sel = (struct ZZ9KBoardSelection){BOARD_B, &board, ZZ9K_STATUS_NOT_FOUND, 1, 0};
  assert(!zz9k_select_board(&sel, &a, 1));
  assert(zz9k_select_board(&sel, &b, 0));
  assert(sel.status == ZZ9K_STATUS_OK && !sel.is_default);
  assert(board.board_addr == BOARD_B && board.board_size == BOARD_SIZE);

  sel = (struct ZZ9KBoardSelection){BOARD_B, &board, ZZ9K_STATUS_NOT_FOUND, 1, 0};
  assert(!zz9k_select_board(&sel, &a, 0));
  assert(sel.status == ZZ9K_STATUS_NOT_FOUND);
  assert(zz9k_select_board(&sel, &b, 1));
  assert(sel.status == ZZ9K_STATUS_UNSUPPORTED);
}

int main(void)
{
  ZZ9KBoardInfo a = probe(BOARD_A, BOARD_SIZE, 0);
  ZZ9KBoardInfo b = probe(BOARD_B, BOARD_SIZE, 0);
  ZZ9KBoardInfo legacy = probe(LEGACY_BOARD, BOARD_SIZE, 0);

  assert(a.flags == (ZZ9K_BOARD_PROBED | ZZ9K_BOARD_HAS_SDK));
  assert(a.board.firmware_version == 0x02000000U);
  assert(b.flags == (ZZ9K_BOARD_PROBED | ZZ9K_BOARD_HAS_SDK | ZZ9K_BOARD_HAS_AX));
  assert(b.board.firmware_version == 0x02010000U);
  assert(legacy.flags == ZZ9K_BOARD_PROBED && legacy.board.firmware_version == 0U);
  assert(reads == 7U);

  assert(probe(BOARD_A, BOARD_SIZE, 1).flags == 0U);
  assert(probe(0U, BOARD_SIZE, 0).flags == 0U);
  assert(probe(BOARD_A + 1U, BOARD_SIZE, 0).flags == 0U);
  assert(probe(BOARD_A, 0x103U, 0).flags == 0U);
  assert(probe(0xffff0000U, BOARD_SIZE, 0).flags == 0U);
  assert(reads == 7U);
  test_address_selection();
  puts("board_probe_test: ok");
  return 0;
}
