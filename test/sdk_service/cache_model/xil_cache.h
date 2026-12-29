/* D-cache maintenance supplied by the test, for behaviour that depends on
 * whether a range was flushed or invalidated. Put ahead of ../modules/mock
 * on the include path, whose versions do nothing.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef XIL_CACHE_H
#define XIL_CACHE_H
#include <stdint.h>
typedef uintptr_t INTPTR;
void Xil_DCacheFlushRange(uint32_t address, uint32_t length);
void Xil_DCacheInvalidateRange(uint32_t address, uint32_t length);
void Xil_ICacheInvalidateRange(uint32_t address, uint32_t length);
#endif
