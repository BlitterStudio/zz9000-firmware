/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "zzapp_step_a32.h"

#define PC  0x00001000U
#define MEM 0x00002000U
#define C   0x20000000U
#define Z   0x40000000U
#define E   0x00000200U

struct words {
    uint32_t base;
    unsigned available;
    unsigned reads;
    uint32_t value[4];
};

static int read_word(void *ctx, uint32_t address, uint32_t *out)
{
    struct words *mem = ctx;
    const unsigned i = mem->reads++;

    assert(address == mem->base + 4U * i);
    if (i >= mem->available)
        return 0;
    *out = mem->value[i];
    return 1;
}

static void fallback(uint32_t insn, zzapp_arm_frame_t *frame, struct words *mem)
{
    const zzapp_arm_frame_t saved = *frame;

    assert(!zzapp_step_a32(insn, frame, mem ? read_word : NULL, mem));
    assert(memcmp(frame, &saved, sizeof(saved)) == 0);
}

static void branches(void)
{
    zzapp_arm_frame_t f = { .exception_lr = PC, .spsr = 0x10U,
                            .user_lr = 0x77777777U, .user_sp = PC };

    fallback(0x0bfffffeU, &f, NULL); /* BLEQ ., Z clear */
    assert(zzapp_step_a32(0xeafffffeU, &f, NULL, NULL)); /* B . */
    assert(f.exception_lr == PC && f.user_lr == 0x77777777U);
    f.spsr |= Z;
    assert(zzapp_step_a32(0x0bfffffeU, &f, NULL, NULL)); /* BLEQ ., taken */
    assert(f.exception_lr == PC && f.user_lr == PC + 4U);
    fallback(0xebffffffU, &f, NULL); /* BL to the next instruction */
    fallback(0xfafffffeU, &f, NULL); /* BLX immediate (to Thumb) */
    assert(zzapp_step_a32(0xe12fff1dU, &f, NULL, NULL)); /* BX sp */
    assert(f.exception_lr == PC && f.user_lr == PC + 4U);
    f.user_lr = PC;
    fallback(0xe12fff2eU, &f, NULL); /* BXJ requires live Jazelle state */
    assert(zzapp_step_a32(0xe12fff3eU, &f, NULL, NULL)); /* BLX lr */
    assert(f.exception_lr == PC && f.user_lr == PC + 4U);
    f.user_lr = PC | 1U;
    fallback(0xe12fff3eU, &f, NULL); /* Thumb target must not update LR */
}

static void alu(void)
{
    zzapp_arm_frame_t f = { .exception_lr = 0x80001000U, .spsr = 0x10U | C,
                            .r = { 0x2000U } };

    assert(zzapp_step_a32(0xe1a0f060U, &f, NULL, NULL)); /* MOV pc,r0,RRX */
    assert(f.exception_lr == 0x80001000U && f.spsr == (0x10U | C));
    f.spsr &= ~C;
    fallback(0xe1a0f060U, &f, NULL);
    f.exception_lr = PC;
    f.r[0] = PC - 4U;
    f.spsr |= C;
    assert(zzapp_step_a32(0xe2a0f003U, &f, NULL, NULL)); /* ADC pc,r0,#3 */
    f.r[0] = PC + 3U;
    assert(zzapp_step_a32(0xe2c0f003U, &f, NULL, NULL)); /* SBC pc,r0,#3 */
    f.spsr &= ~C;
    fallback(0xe2c0f003U, &f, NULL);
    assert(zzapp_step_a32(0xe24ff008U, &f, NULL, NULL)); /* SUB pc,pc,#8 */
    assert(zzapp_step_a32(0xe3a0fa01U, &f, NULL, NULL)); /* MOV pc,#0x1000 */
    f.r[0] = 0x80000000U;
    f.r[1] = PC;
    assert(zzapp_step_a32(0xe081f020U, &f, NULL, NULL)); /* ADD pc,r1,r0,LSR #32 */
    f.r[1] = PC + 1U;
    assert(zzapp_step_a32(0xe081f040U, &f, NULL, NULL)); /* ADD pc,r1,r0,ASR #32 */
    f.r[0] = PC;
    f.r[1] = 0;
    fallback(0xe1a0f110U, &f, NULL); /* MOV pc,r0,LSL r1: illegal register shift */
    fallback(0xe1a1f000U, &f, NULL); /* MOV with nonzero reserved Rn field */
    fallback(0xe1b0f000U, &f, NULL); /* MOVS pc,r0: exception return */
    fallback(0xe128f000U, &f, NULL); /* MSR APSR_nzcvq,r0 */
    fallback(0xe320f000U, &f, NULL); /* NOP */
    fallback(0xe6bf0f31U, &f, NULL); /* REV r0,r1 */
    fallback(0xe1a02000U, &f, NULL); /* MOV r2,r0, same result but no PC write */
    f.r[0] = PC | 2U;
    fallback(0xe1a0f000U, &f, NULL); /* Invalid ARM branch address */
    f.r[0] = PC | 1U;
    fallback(0xe1a0f000U, &f, NULL); /* Thumb target */
}

static void ldr(void)
{
    zzapp_arm_frame_t f = { .exception_lr = PC, .spsr = 0x10U,
                            .user_sp = MEM, .r = { 0U, 3U, MEM + 12U } };
    struct words mem = { .base = PC + 12U, .available = 1U, .value = { PC } };

    fallback(0x059ff004U, &f, &mem); /* LDREQ pc,[pc,#4] */
    fallback(0xe59ff002U, &f, &mem); /* Unaligned word access */
    fallback(0xe7bff001U, &f, &mem); /* Writeback to PC */
    fallback(0xe792f00fU, &f, &mem); /* Offset register is PC */
    fallback(0xe792f010U, &f, &mem); /* Media encoding space */
    fallback(0xe4bdf004U, &f, &mem); /* LDRT pc,[sp],#4: not a legal PC load */
    fallback(0xe580f000U, &f, &mem); /* STR pc,[r0] */
    assert(mem.reads == 0U);
    assert(zzapp_step_a32(0xe59ff004U, &f, read_word, &mem)); /* LDR literal */
    assert(f.exception_lr == PC && mem.reads == 1U);
    mem.reads = 0;
    mem.value[0] = PC + 0x100U;
    assert(zzapp_step_a32(0xe59ff004U, &f, read_word, &mem));
    assert(f.exception_lr == PC + 0x100U && mem.reads == 1U);

    mem = (struct words){ .base = MEM, .available = 1U, .value = { PC } };
    assert(zzapp_step_a32(0xe732f101U, &f, read_word, &mem)); /* LDR pc,[r2,-r1,LSL #2]! */
    assert(f.exception_lr == PC && f.r[2] == MEM && mem.reads == 1U);
    mem.reads = mem.available = 0;
    fallback(0xe49df004U, &f, &mem); /* POP {pc}, read failure */
    assert(mem.reads == 1U);
    mem.reads = 0;
    mem.available = 1U;
    mem.value[0] = PC | 1U;
    const zzapp_arm_frame_t saved = f;
    assert(zzapp_step_a32(0xe49df004U, &f, read_word, &mem) == -1);
    assert(memcmp(&f, &saved, sizeof(f)) == 0);
    mem.reads = 0;
    mem.value[0] = PC + 4U;
    assert(zzapp_step_a32(0xe49df004U, &f, read_word, &mem)); /* POP {pc} */
    assert(f.exception_lr == PC + 4U && f.user_sp == MEM + 4U);
}

static void ldm(void)
{
    static const struct { uint32_t insn, base, writeback; } modes[] = {
        /* LDM r3!, {r0,sp,lr,pc}, each reads starting at MEM. */
        { 0xe8b3e001U, MEM,       MEM + 16U }, /* IA */
        { 0xe9b3e001U, MEM - 4U,  MEM + 12U }, /* IB */
        { 0xe833e001U, MEM + 12U, MEM - 4U  }, /* DA */
        { 0xe933e001U, MEM + 16U, MEM       }, /* DB */
    };
    zzapp_arm_frame_t f = { .exception_lr = PC, .spsr = 0x10U, .user_sp = MEM };
    struct words mem = { .base = MEM, .available = 4U,
                         .value = { 0xaabbccddU, 0x3030U, 0x4040U, PC } };

    fallback(0xe8fd8001U, &f, &mem); /* LDM with exception return (S=1) */
    fallback(0xe8bd2001U, &f, &mem); /* Base in list, no PC */
    fallback(0xe8bda001U, &f, &mem); /* Writeback and base in list */
    assert(mem.reads == 0U);
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        f.r[3] = modes[i].base;
        mem.reads = 0;
        assert(zzapp_step_a32(modes[i].insn, &f, read_word, &mem));
        assert(f.r[0] == 0xaabbccddU && f.user_sp == 0x3030U);
        assert(f.user_lr == 0x4040U && f.exception_lr == PC);
        assert(f.r[3] == modes[i].writeback && mem.reads == 4U);
    }

    f.user_sp = MEM;
    mem = (struct words){ .base = MEM, .available = 2U,
                          .value = { 0x11223344U, 0x55667788U, PC + 4U } };
    fallback(0xe8bd8021U, &f, &mem); /* POP {r0,r5,pc}, PC word unreadable */
    assert(mem.reads == 3U);
    mem.reads = 0;
    mem.available = 3U;
    mem.value[2] = PC | 2U;
    const zzapp_arm_frame_t saved = f;
    assert(zzapp_step_a32(0xe8bd8021U, &f, read_word, &mem) == -1);
    assert(memcmp(&f, &saved, sizeof(f)) == 0);
    mem.reads = 0;
    mem.value[2] = PC + 4U;
    assert(zzapp_step_a32(0xe8bd8021U, &f, read_word, &mem)); /* POP {r0,r5,pc} */
    assert(f.r[0] == 0x11223344U && f.r[5] == 0x55667788U);
    assert(f.exception_lr == PC + 4U && f.user_sp == MEM + 12U);
}

static void be8_data(void)
{
    zzapp_arm_frame_t f = { .exception_lr = PC, .spsr = 0x10U | E,
                            .user_sp = MEM };
    struct words mem = { .base = MEM, .available = 2U,
                         .value = { 0x44332211U, 0x00200000U } };

    assert(zzapp_step_a32(0xe8bd8001U, &f, read_word, &mem)); /* POP {r0,pc} */
    assert(f.r[0] == 0x11223344U && f.exception_lr == MEM);
    assert(f.user_sp == MEM + 8U && f.spsr == (0x10U | E));
}

int main(void)
{
    branches();
    alu();
    ldr();
    ldm();
    be8_data();
    puts("step_a32_test: ok");
    return 0;
}
