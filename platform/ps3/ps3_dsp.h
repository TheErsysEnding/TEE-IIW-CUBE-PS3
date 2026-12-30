// HarissaCube PS3 Port - The sound processor of the game on the SPEs
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_DSP_H
#define PS3_DSP_H

struct CxSystem;

/*
 * Between start and stop the command lists of the AX microcode, which mixes the sound of most games, go to the pool of SPEs. The
 * game hears that a list is done after the same time as on the Xbox 360, no matter when it was. The Zelda microcode stays here.
 */
int  ps3_dsp_start(CxSystem *s);    /* 0 = ok, otherwise the main thread does the mixing */
void ps3_dsp_stop(CxSystem *s);     /* waits for the lists that are on their way */

#endif
