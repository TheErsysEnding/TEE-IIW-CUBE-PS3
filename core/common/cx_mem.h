// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_MEM_H
#define CX_MEM_H

#include "cx_types.h"

void *cx_big_alloc(size_t bytes);
void cx_big_free(void *p);
void cx_copy(void *dst, const void *src, size_t n);

u8 *cx_window_reserve(size_t bytes, u32 *pageKb);
int cx_window_commit(u8 *at, size_t bytes);
/* Room a program can get at although there is nothing in the machine it stands for. With little memory all of it is one page over and over, elsewhere
   it is memory like the rest */
int cx_window_hollow(u8 *at, size_t bytes);
void cx_window_free(u8 *base, size_t bytes);
#if defined(__lv2ppu__)
/* Where the SPEs find what the PPU sees at this address: the same place, except for the full window */
u32 cx_window_twin(const void *p);
/* Calls report for each range of the full window whose holes LV2 reports. 0 if it is that window and report always returned 0 */
int cx_window_catch(const u8 *base, int (*report)(u32 start, void *user), void *user);
#endif

/* Set once by a platform with little memory (PS3) before a system is created: smaller tables, none that are never read. */
extern int g_cxLowMem;

#endif
