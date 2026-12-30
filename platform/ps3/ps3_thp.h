// HarissaCube PS3 Port - The pictures of films (THP) on the SPEs
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_THP_H
#define PS3_THP_H

#include "../../core/common/cx_types.h"

/*
 * Between start and stop an SPE decodes the pictures of films. The game goes on as soon as the packed picture has been copied. Whoever draws
 * waits for the result at the place in the commands where the game believes it is ready, and lets the C version do it if the SPEs do not.
 * Only for games whose decoder the core knows, and with cx_jit's hleMask & 8.
 */
int  ps3_thp_start(void);   /* 0 = ok, otherwise the main thread decodes them */
void ps3_thp_stop(void);    /* when nothing is drawn any more */

/* For the log at the stop and whoever wants to look. Ticks of the time base: of one picture, of all, the most of one */
struct Ps3ThpTime { u32 last, most; u64 all; };
struct Ps3ThpStats
{
    u32 pictures, byHand;   /* byHand: the C version had to do it */
    Ps3ThpTime take;        /* on the main thread */
    Ps3ThpTime spe;         /* of the SPE */
    Ps3ThpTime commit;      /* on the thread that draws, most of it asleep */
};
extern Ps3ThpStats g_ps3ThpStats;

#endif
