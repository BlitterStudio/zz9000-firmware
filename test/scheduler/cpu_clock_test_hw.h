/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef CPU_CLOCK_TEST_HW_H
#define CPU_CLOCK_TEST_HW_H

#include <stdint.h>

typedef uint64_t XTime;
#define COUNTS_PER_SECOND 333333343U
#define XPAR_PS7_I2C_0_BASEADDR 0xe0004000U
#define XPAR_PS7_I2C_1_BASEADDR 0xe0005000U
#define XIICPS_SR_OFFSET 4U
#define XIICPS_SR_BA_MASK 0x100U
#define dsb() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define isb() __atomic_signal_fence(__ATOMIC_SEQ_CST)

uint32_t Xil_In32(uint32_t addr);
void Xil_Out32(uint32_t addr, uint32_t value);
void __wrap_XTime_GetTime(XTime *ticks);

#endif
