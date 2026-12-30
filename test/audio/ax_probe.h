/* SPDX-License-Identifier: GPL-3.0-or-later
 * ARM bench only. Do not access this address on a normal bitstream.
 * Freeze at the event of interest, read after stopping the audio client.
 */
#ifndef ZZ_AX_PROBE_H
#define ZZ_AX_PROBE_H

#include "xil_io.h"

#define AX_PROBE_DATA    0x83c10000U
#define AX_PROBE_SELECT  (AX_PROBE_DATA + 8U)
#define AX_PROBE_FREEZE  0x1000U
#define AX_PROBE_STATUS  0x0800U

static inline void ax_probe_freeze(void)
{
    Xil_Out32(AX_PROBE_SELECT, AX_PROBE_FREEZE | AX_PROBE_STATUS);
}

static inline void ax_probe_arm(void)
{
    Xil_Out32(AX_PROBE_SELECT, 0U);
}

/* Call once per idle pass to keep UART work off the live recovery path.
 * *age starts at zero (newest bin). 1 = row printed, 0 = done, -1 = no
 * frozen trace. The GPIO readback crosses a synchronous block RAM port. */
static inline int ax_probe_print_next(unsigned *age)
{
    u32 status, row;

    ax_probe_freeze();
    (void)Xil_In32(AX_PROBE_DATA);
    status = Xil_In32(AX_PROBE_DATA);
    if ((status >> 12) != 0x41588U)
        return -1;
    if (*age >= (status & 0xfffU))
        return 0;
    Xil_Out32(AX_PROBE_SELECT, AX_PROBE_FREEZE | *age);
    (void)Xil_In32(AX_PROBE_DATA);
    row = Xil_In32(AX_PROBE_DATA);
    xil_printf("[axprobe] age=%u bclk=%u pairs=%u flags=%x\r\n",
               *age, row & 0x3fffU, (row >> 14) & 255U, row >> 22);
    ++*age;
    return 1;
}

#endif
