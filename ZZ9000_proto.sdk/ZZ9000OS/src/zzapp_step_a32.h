/*
 * A32 instructions that an address-mismatch breakpoint cannot step alone.
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef ZZAPP_STEP_A32_H
#define ZZAPP_STEP_A32_H

#include "zzapp_kernel.h"

typedef int (*zzapp_step_a32_read_word_t)(void *ctx, uint32_t address,
                                          uint32_t *out);

static inline int zzapp_step_a32_condition(unsigned cond, uint32_t psr)
{
    const unsigned n = psr >> 31;
    const unsigned z = (psr >> 30) & 1U;
    const unsigned c = (psr >> 29) & 1U;
    const unsigned v = (psr >> 28) & 1U;
    unsigned passed;

    switch (cond >> 1) {
    case 0: passed = z; break;                  /* EQ / NE */
    case 1: passed = c; break;                  /* CS / CC */
    case 2: passed = n; break;                  /* MI / PL */
    case 3: passed = v; break;                  /* VS / VC */
    case 4: passed = c && !z; break;            /* HI / LS */
    case 5: passed = n == v; break;             /* GE / LT */
    case 6: passed = !z && n == v; break;       /* GT / LE */
    default: return cond == 14U;               /* AL, not unconditional space */
    }
    return passed ^ (cond & 1U);
}

static inline uint32_t zzapp_step_a32_reg(const zzapp_arm_frame_t *frame,
                                         unsigned reg)
{
    if (reg < 13U)
        return frame->r[reg];
    if (reg == 13U)
        return frame->user_sp;
    if (reg == 14U)
        return frame->user_lr;
    return frame->exception_lr + 8U;
}

/* PC writes are committed separately, after validating the branch target. */
static inline void zzapp_step_a32_set_reg(zzapp_arm_frame_t *frame,
                                          unsigned reg, uint32_t value)
{
    if (reg < 13U)
        frame->r[reg] = value;
    else if (reg == 13U)
        frame->user_sp = value;
    else
        frame->user_lr = value;
}

static inline uint32_t zzapp_step_a32_ror(uint32_t value, unsigned amount)
{
    return amount ? (value >> amount) | (value << (32U - amount)) : value;
}

static inline uint32_t zzapp_step_a32_shift(uint32_t value, uint32_t insn,
                                           unsigned carry)
{
    const unsigned amount = (insn >> 7) & 31U;

    switch ((insn >> 5) & 3U) {
    case 0: return value << amount;
    case 1: return amount ? value >> amount : 0U;  /* LSR #32 */
    case 2: {
        const uint32_t sign = 0U - (value >> 31);
        return amount ? (value >> amount) | (sign << (32U - amount)) : sign;
    }
    default:
        return amount ? zzapp_step_a32_ror(value, amount)
                      : (carry << 31) | (value >> 1);  /* RRX */
    }
}

static inline int zzapp_step_a32_alu(uint32_t insn,
                                    const zzapp_arm_frame_t *frame)
{
    const unsigned op = (insn >> 21) & 15U;
    const unsigned rn = (insn >> 16) & 15U;
    const unsigned carry = (frame->spsr >> 29) & 1U;
    uint32_t lhs, rhs, target;

    /* S=0, Rd=PC. The 10xx opcode range with S=0 is not ALU. */
    if ((insn & 0x0010f000U) != 0x0000f000U || (op & 12U) == 8U ||
        ((op == 13U || op == 15U) && rn != 0U))
        return 0;

    if (insn & 0x02000000U) {
        rhs = zzapp_step_a32_ror(insn & 255U, ((insn >> 8) & 15U) * 2U);
    } else {
        /* Register-controlled shifts cannot write PC. Bit 4 also excludes
         * multiply, synchronization, and extra load/store encodings. */
        if (insn & 0x10U)
            return 0;
        rhs = zzapp_step_a32_shift(zzapp_step_a32_reg(frame, insn & 15U),
                                   insn, carry);
    }

    lhs = (op == 13U || op == 15U) ? 0U : zzapp_step_a32_reg(frame, rn);
    switch (op) {
    case 0:  target = lhs & rhs; break;          /* AND */
    case 1:  target = lhs ^ rhs; break;          /* EOR */
    case 2:  target = lhs - rhs; break;          /* SUB */
    case 3:  target = rhs - lhs; break;          /* RSB */
    case 4:  target = lhs + rhs; break;          /* ADD */
    case 5:  target = lhs + rhs + carry; break;  /* ADC */
    case 6:  target = lhs + ~rhs + carry; break; /* SBC */
    case 7:  target = rhs + ~lhs + carry; break; /* RSC */
    case 12: target = lhs | rhs; break;          /* ORR */
    case 13: target = rhs; break;                /* MOV */
    case 14: target = lhs & ~rhs; break;         /* BIC */
    case 15: target = ~rhs; break;               /* MVN */
    default: return 0;
    }
    /* ARMv7 A32 ALUWritePC interworks; matching the aligned PC rejects any
     * Thumb or invalid target without changing the saved frame. */
    return target == frame->exception_lr;
}

static inline int zzapp_step_a32_data_word(zzapp_step_a32_read_word_t read_word,
                                           void *ctx, uint32_t address,
                                           uint32_t psr, uint32_t *out)
{
    if (!read_word(ctx, address, out))
        return 0;
    if (psr & (1U << 9))  /* SETEND BE changes data byte order, not A32 code. */
        *out = __builtin_bswap32(*out);
    return 1;
}

static inline int zzapp_step_a32_ldr(uint32_t insn, zzapp_arm_frame_t *frame,
                                    zzapp_step_a32_read_word_t read_word,
                                    void *ctx)
{
    const unsigned rn = (insn >> 16) & 15U;
    const int pre = (insn & 0x01000000U) != 0;
    const int w = (insn & 0x00200000U) != 0;
    const int writeback = !pre || w;
    uint32_t base, offset, updated, address, target;

    /* Word LDR to PC, excluding LDRT and illegal writeback to PC. */
    if ((insn & 0x0050f000U) != 0x0010f000U || (!pre && w) ||
        (writeback && rn == 15U) || !read_word)
        return 0;

    if (insn & 0x02000000U) {
        const unsigned rm = insn & 15U;
        if ((insn & 0x10U) || rm == 15U)  /* Media space or illegal Rm. */
            return 0;
        offset = zzapp_step_a32_shift(zzapp_step_a32_reg(frame, rm), insn,
                                      (frame->spsr >> 29) & 1U);
    } else {
        offset = insn & 0xfffU;
    }
    base = zzapp_step_a32_reg(frame, rn);
    updated = (insn & 0x00800000U) ? base + offset : base - offset;
    address = pre ? updated : base;
    if ((address & 3U) ||
        !zzapp_step_a32_data_word(read_word, ctx, address, frame->spsr, &target))
        return 0;
    if (target & 3U)
        return -1;

    if (writeback)
        zzapp_step_a32_set_reg(frame, rn, updated);
    frame->exception_lr = target;
    return 1;
}

static inline int zzapp_step_a32_ldm(uint32_t insn, zzapp_arm_frame_t *frame,
                                    zzapp_step_a32_read_word_t read_word,
                                    void *ctx)
{
    const unsigned rn = (insn >> 16) & 15U;
    const unsigned list = insn & 0xffffU;
    const int pre = (insn & 0x01000000U) != 0;
    const int up = (insn & 0x00800000U) != 0;
    const int writeback = (insn & 0x00200000U) != 0;
    uint32_t base, address, target, bytes = 0;
    uint32_t loaded[15];

    /* L=1 and PC in the list, S=0 excludes the exception-return encoding. */
    if ((insn & 0x00508000U) != 0x00108000U || rn == 15U ||
        (writeback && (list & (1U << rn))) || !read_word)
        return 0;
    base = zzapp_step_a32_reg(frame, rn);
    if (base & 3U)
        return 0;

    if (!up || writeback) {
        for (unsigned bits = list; bits; bits &= bits - 1U)
            bytes += 4U;
    }
    address = up ? base + (pre ? 4U : 0U)
                 : base - bytes + (pre ? 0U : 4U);
    /* The lowest numbered register is read first for all four modes. Delay
     * writes to the saved frame until the final (PC) word also succeeds. */
    for (unsigned r = 0; r < 15U; ++r) {
        if (list & (1U << r)) {
            if (!zzapp_step_a32_data_word(read_word, ctx, address, frame->spsr,
                                         &loaded[r]))
                return 0;
            address += 4U;
        }
    }
    if (!zzapp_step_a32_data_word(read_word, ctx, address, frame->spsr, &target))
        return 0;
    if (target & 3U)
        return -1;

    for (unsigned r = 0; r < 15U; ++r) {
        if (list & (1U << r))
            zzapp_step_a32_set_reg(frame, r, loaded[r]);
    }
    if (writeback)
        zzapp_step_a32_set_reg(frame, rn, up ? base + bytes : base - bytes);
    frame->exception_lr = target;
    return 1;
}

/* The saved user frame must have the current instruction address in
 * exception_lr. Return 1 after completing one instruction, 0 to let the
 * core execute it, or -1 for a sampled PC load with a non-A32 target.
 * The latter two leave the frame untouched. A sampled load cannot be
 * re-executed when another bus master could now make it branch to itself.
 *
 * read_word returns 1 for an aligned, readable word in normal user
 * memory, decoded as little-endian, and 0 if that read is unavailable.
 * It must not access device memory.
 *
 * Direct and ALU branches only need emulation when they branch to themselves.
 * PC loads are always emulated when valid: reading a target for prediction
 * and then re-executing the load would race writes to shared memory.
 */
static inline int zzapp_step_a32(uint32_t insn, zzapp_arm_frame_t *frame,
                                int (*read_word)(void *, uint32_t, uint32_t *),
                                void *ctx)
{
    const uint32_t pc = frame->exception_lr;
    const uint32_t exchange = insn & 0x0ffffff0U;

    /* J=0, T=0, user mode. An A32 PC is word aligned. */
    if ((frame->spsr & 0x0100003fU) != ZZAPP_KERNEL_APP_CPSR || (pc & 3U) ||
        !zzapp_step_a32_condition(insn >> 28, frame->spsr))
        return 0;

    switch ((insn >> 25) & 7U) {
    case 0:
    case 1:
        /* BX and BLX (register). BXJ depends on live Jazelle controls. */
        if (exchange == 0x012fff10U || exchange == 0x012fff30U) {
            if (zzapp_step_a32_reg(frame, insn & 15U) != pc)
                return 0;
            if (exchange == 0x012fff30U)
                frame->user_lr = pc + 4U;
            return 1;
        }
        return zzapp_step_a32_alu(insn, frame);
    case 2:
    case 3:
        return zzapp_step_a32_ldr(insn, frame, read_word, ctx);
    case 4:
        return zzapp_step_a32_ldm(insn, frame, read_word, ctx);
    case 5:
        /* B/BL only return to this PC for offset -8 (from PC + 8). */
        if ((insn & 0x00ffffffU) != 0x00fffffeU)
            return 0;
        if (insn & 0x01000000U)
            frame->user_lr = pc + 4U;
        return 1;
    default:
        return 0;
    }
}

#endif
