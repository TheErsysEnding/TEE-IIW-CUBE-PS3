// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Added for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_HLE_AXFX_H
#define CX_HLE_AXFX_H

#include "../common/cx_types.h"

struct CxSystem;

/*
 * The two reverbs of the Wii's sound library. A game that has one of them switched on lets the CPU work out 96 samples for three channels
 * every 3 ms for as long as it runs, and compiled one instruction at a time that is among its most expensive functions. This does the same
 * arithmetic with whole vectors: every sum and every product is rounded where the game's code rounds it, so all bits are the same.
 */
int cx_axfx_match(const u8 *code, u32 bytes); /* 1 if the function starts here */

/* Does what the function does with its arguments in r3 and r4, and returns from it. 0: nothing has changed, the game's code has to do it */
int cx_axfx_call(struct CxSystem *s);

struct CxAxfxStats
{
    u64 calls, left; /* left to the game's code */
};
extern CxAxfxStats g_cxAxfxStats;

#endif
