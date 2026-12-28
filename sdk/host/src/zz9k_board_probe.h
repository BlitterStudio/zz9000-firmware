/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ZZ9K_BOARD_PROBE_H
#define ZZ9K_BOARD_PROBE_H

#include "zz9k/host.h"

/* REG_ZZ_AUDIO_CONFIG: its read-side bit 0 is the AX presence strap. */
#define ZZ9K_BOARD_AUDIO_CONFIG 0x00f4U
#define ZZ9K_BOARD_AX_STRAP 0x0001U

static int zz9k_board_can_probe(const ZZ9KBoard *board, int shut_up)
{
  uint32_t base = board->board_addr;
  uint32_t size = board->board_size;

  return !shut_up && base != 0U && (base & 1U) == 0U &&
         size >= ZZ9K_REG_SDK_VERSION + 2U && size - 1U <= UINT32_MAX - base;
}

struct ZZ9KBoardSelection {
  uint32_t address;
  ZZ9KBoard *board;
  int status;
  int first;
  int is_default;
};

static inline int zz9k_select_board(void *user, const ZZ9KBoard *board,
                                      int shut_up)
{
  struct ZZ9KBoardSelection *sel = (struct ZZ9KBoardSelection *)user;

  if (board->board_addr != sel->address) {
    sel->first = 0;
    return 0;
  }
  if (!zz9k_board_can_probe(board, shut_up)) {
    sel->status = ZZ9K_STATUS_UNSUPPORTED;
    return 1;
  }
  *sel->board = *board;
  sel->is_default = sel->first;
  sel->status = ZZ9K_STATUS_OK;
  return 1;
}

static void zz9k_probe_board(ZZ9KBoardInfo *info, int shut_up,
                             uint16_t (*read_reg)(uint32_t, uint32_t))
{
  uint32_t base = info->board.board_addr;

  if (!zz9k_board_can_probe(&info->board, shut_up)) {
    return;
  }
  info->flags |= ZZ9K_BOARD_PROBED;
  if (read_reg(base, ZZ9K_REG_SDK_MAGIC) != ZZ9K_REG_SDK_MAGIC_VALUE) {
    return;
  }
  info->flags |= ZZ9K_BOARD_HAS_SDK;
  info->board.firmware_version =
      (uint32_t)read_reg(base, ZZ9K_REG_SDK_VERSION) << 16;
  if ((read_reg(base, ZZ9K_BOARD_AUDIO_CONFIG) & ZZ9K_BOARD_AX_STRAP) != 0U) {
    info->flags |= ZZ9K_BOARD_HAS_AX;
  }
}

#endif
