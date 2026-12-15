/*
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <xscugic.h>
#include "usb_event_irq.h"

#ifndef ZZ_INTERRUPT_H
#define ZZ_INTERRUPT_H

// IRQ mask bits
#define AMIGA_INTERRUPT_ETH    1
#define AMIGA_INTERRUPT_AUDIO  2
#define AMIGA_INTERRUPT_VBLANK 4
#define AMIGA_INTERRUPT_SDK    8
#define AMIGA_INTERRUPT_USB    ZZUSB_EVENT_INTERRUPT_BIT
#define AMIGA_INTERRUPT_USB_DONE ZZUSB_DONE_INTERRUPT_BIT

XScuGic* interrupt_get_intc();
int interrupt_configure();
int fpga_interrupt_connect(void* isr_video, void* isr_audio_tx, void* isr_audio_rx);
uint32_t video_interrupt_pause(void);
void video_interrupt_restore(uint32_t enabled);

void amiga_interrupt_set(uint32_t bit);
void amiga_interrupt_clear(uint32_t bit);
uint32_t amiga_interrupt_get();

#endif
