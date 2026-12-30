// HarissaCube PS3 Port - the pool of six SPEs, seen from the PPU
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_SPE_H
#define PS3_SPE_H

#include "../../core/common/cx_types.h"
#include "spu/spe_shared.h"

/* Every ring belongs to one PPU thread */
enum { SPE_RING_MAIN, SPE_RING_DRAW, SPE_RING_DISC };

int ps3_spe_start(void); /* how many SPEs run: all or none */
void ps3_spe_stop(void);
int ps3_spe_count(void);
int ps3_spe_selftest(char *report, size_t size);

/* The next job of a ring: fill it in, then hand it over. Waits while the ring is full */
SpeJob *ps3_spe_job(int ring, u32 kind);
void ps3_spe_go(int ring);

/* Until the u32 of a job has come to this value or gone past it. 0, or -1 if the SPEs do not answer; then their number is 0 from now on */
int ps3_spe_wait(const volatile u32 *done, u32 value);

/* For jobs that nobody waits for one by one: hands the job over like ps3_spe_go(), and sync waits until all of these are done */
void ps3_spe_go_late(int ring);
int ps3_spe_sync(int ring); /* 0 or -1 */

/* The ticks of the time base that all SPEs together have spent on a kind of job, and how many there were */
void ps3_spe_stats(u32 kind, u32 *jobs, u32 *ticks);

/* A picture of 3 bytes a pixel -> XRGB, shared out over all of them. 1 if they did it. Only for the thread that draws */
int ps3_spe_rgb24(const u8 *rgb, u32 w, u32 h, u32 *out, u32 pitch);

#endif
