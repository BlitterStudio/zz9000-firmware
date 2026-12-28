/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef NATIVE_PRESENT_H
#define NATIVE_PRESENT_H

#include <stdint.h>

/*
 * Tear-free full-screen presents for 68k MiniGL.
 *
 * The 68k library presents into the visible bitmap of its own P96 screen.
 * While frames keep coming, the firmware lets the module write them to a
 * page the display is not scanning and points the VDMA at the newest
 * finished page in the vertical blank. P96's bitmap is one of three pages.
 * Its pan state is never changed: the pages are shown only while the display
 * would scan that bitmap, so a screen switch needs no cooperation.
 *
 * Core 1 draws and submits. Core 0 latches in the vblank interrupt.
 */

/* A page to draw the next frame of `front` into, or 0 to draw into the
 * visible bitmap. The arguments describe the complete visible bitmap, and the
 * frame must write every byte of it: a page holds an older picture. */
uint32_t native_present_begin(uint32_t front, uint32_t pitch, uint32_t rows);
/* The frame in the page that native_present_begin() returned is complete. */
void native_present_submit(uint32_t page);
/* Vertical sync: call before submit. Returns once the previously submitted
 * frame is on display, so that it isn't replaced unseen. */
void native_present_wait_shown(void);
/* Before other accesses to [address, address + bytes): if that touches the
 * P96 bitmap, put the newest frame into it and show it again. */
void native_present_settle(uint32_t address, uint32_t bytes);
/* The same unconditionally. The pages are freed once the display left them. */
void native_present_end(void);
/* Core 1, between module polls: settles when no frame came for a while and frees
 * the pages of a closed context. */
void native_present_service(void);

/* Vblank interrupt. begin returns 1 with the address to scan when the pages
 * own the display. Both belong around the VDMA update of every blank, also for
 * another display (`normal_scanout` 0): core 1 is locked out in between. `ours`
 * is what begin returned. */
int native_present_blank_begin(uint32_t normal_scanout, uint32_t *scanout);
void native_present_blank_end(int ours);
/* The VDMA took this address, for whatever reason: a blank, a mode set or a
 * capture. Core 0, with the video interrupt running or paused. */
void native_present_scanning(uint32_t address);
/* Amiga reset: the display goes back to P96's bitmap at once. */
void native_present_reset(void);
/* Core 1 was halted or restarted and may have held the lock. */
void native_present_reset_core1_lock(void);

/* Provided by video.c: the visible bitmap when the RTG screen fills the
 * display from its first row, without split screen or capture. */
int video_native_front(uint32_t *address, uint32_t *pitch, uint32_t *rows);

#endif
