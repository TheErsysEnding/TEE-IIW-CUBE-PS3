// HarissaCube PS3 Port - The graphics front end on an SPE, seen from the PPU
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_GXS_H
#define PS3_GXS_H

#include "../../core/common/cx_types.h"

struct CxSystem;
struct CxGpuParser;

/*
 * One SPE reads the queue of the game's graphics commands instead of cx_gpu_draw_run() and writes the commands for the RSX. The thread that
 * draws only does what the SPE asks for. Looked at when the drawing starts: 0 = the PPU does everything, as ever
 */
extern int g_ps3Gxs;
extern int g_ps3GxsDoes;  /* GXS_DOES_*: what else goes to the PPU as if the SPE could not do it */
extern int g_ps3GxsDebug; /* GXS_DEBUG_* */
extern int g_ps3GxsTell;  /* after so many fields a line with what they have cost; 0: never */

/* The record of the queue with which the main thread has something called for a picture: the SPE may leave it for later, until the RSX has shown the one before */
enum { PS3_GXS_CALL = 1 };

/* What the SPE has asked for, since the start */
struct Ps3GxsStats
{
    u32 asks[8];                     /* GXS_ASK_* */
    u32 draws, whys[2][16];          /* GXS_WHY_*, one after the other: for draws, for copies. A draw can have several of them */
    u32 copies, pictures, palettes, others; /* copies of the EFB to textures, to the screen; everything else */
    u32 idle, asked, held;           /* ticks of the time base: the SPE had nothing to do, waited for the PPU, waited for the RSX */
    u32 answer;                      /* ticks of the PPU for its answers */
    u32 slept;                       /* so many microseconds of them it has slept */
    u32 wakes, looks, labels;        /* how often the PPU was woken or looked by itself; how often the SPE read the line it sleeps on, the label of the RSX */
    u32 laters, later;               /* pictures that were kept until the one before was on the screen; ticks they have waited */
};
extern Ps3GxsStats g_ps3GxsStats;

/* The queue is empty and nobody reads it. 0 = ok */
int  ps3_gxs_start(CxSystem *s, CxGpuParser *p);
/* Everything in the queue is done; the RSX belongs to the PPU again */
void ps3_gxs_stop(void);
/* There is more in the queue. For the main thread only: a second one could write down an older end of it */
void ps3_gxs_kick(void);
/* 1: the SPE has asked something, and the thread that draws has not answered it yet */
int  ps3_gxs_asked(void);
/* For the thread that draws: waits so long (in microseconds) for a question of the SPE and answers it. 0 = there was none */
int  ps3_gxs_serve(u32 us);

/* The SPE itself, in ps3_gxs_spe.cpp; on the PC a model takes its place */
int  ps3_gxs_spe_start(u32 boot);
void ps3_gxs_spe_stop(int kill); /* 0: it has ended by itself */
void ps3_gxs_spe_wait(u32 us);   /* for its next question */
u32  ps3_gxs_ea(const void *p, u32 bytes, u32 unit); /* unit: how many bytes belong together */

#endif
