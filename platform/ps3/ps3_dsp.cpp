// HarissaCube PS3 Port - The sound processor of the game on the SPEs
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_dsp.h"
#include "ps3_spe.h"

#include <string.h>

#include "../../core/common/cx_log.h"
#include "../../core/common/cx_mem.h"
#include "../../core/hw/cx_hw.h"
#include "../../core/wii/cx_wii.h"
#include "../../core/wii/cx_wii_internal.h"

static CxDspWorker s_worker __attribute__((aligned(128)));
static CxWiiStatePart s_part[4]; /* buffers, main volume, volumes of the effects, position of the compressor */

static u64 ea(const void *p) { return cx_window_twin(p); }

/*
 * The game has sent a command list. Unlike cx_ax_command_list() an SPE tells nobody which parts of the RAM it has written: these are
 * buffers for sound, there are neither textures nor code in them
 */
static void kick(void *user)
{
    CxSystem *s = s_worker.sys;
    u32 addr, size, ticket;
    (void)user;
    while (cx_dsp_worker_take(&s_worker, &addr, &size, &ticket))
    {
        SpeJob *job;
        if (!ps3_spe_count()) /* they have stopped answering */
        {
            cx_ax_command_list(s, addr, size);
            s_worker.done = ticket + 1;
            continue;
        }
        job = ps3_spe_job(SPE_RING_MAIN, SPE_JOB_AX);
        job->doneEa = ea((const void *)&s_worker.done);
        job->doneValue = ticket + 1;
        job->ea[0] = ea(s->bus.ram);
        job->ea[1] = ea(s->dsp.aram);
        job->ea[6] = ea(s->bus.ram + CX_MEM2_BASE) - CX_MEM2_BASE; /* so that the address in the game can be added */
        if (g_cxWii)
        {
            job->ea[2] = ea(s_part[0].p);
            job->ea[3] = ea(s_part[1].p);
            job->ea[4] = ea(s_part[2].p);
            job->ea[5] = ea(s_part[3].p);
        }
        else
        {
            job->ea[2] = ea(s->dsp.ax.buf);
            job->ea[5] = ea(&s->dsp.ax.compressorPos);
        }
        job->arg[0] = addr;
        job->arg[1] = size;
        job->arg[2] = s->dsp.ucodeCrc;
        job->arg[3] = (u32)g_cxWii;
        ps3_spe_go(SPE_RING_MAIN);
    }
}

/* The game wants a result that is not there yet */
static void yield(void *user)
{
    (void)user;
    if (ps3_spe_wait(&s_worker.done, s_worker.delivered + 1)) s_worker.done = s_worker.delivered + 1; /* this one is lost */
}

extern int g_cxAxLatency;

int ps3_dsp_start(CxSystem *s)
{
    if (!ps3_spe_count()) return -1;
    /*
     * The game learns that a list is done 2 ms of its own time after it has sent it (it sends one every 3 ms, 5 on the GameCube, and the real sound processor
     * takes as long with many voices). Where the time without work is skipped, less than that is not enough for the SPE, and the main thread would wait for it
     */
    g_cxAxLatency = 1500000;
    cx_ax_wii_parts(s_part);
    s_worker.kick = kick;
    s_worker.yield = yield;
    if (cx_dsp_worker_begin(s, &s_worker, 0, 0)) return -2;
    s_worker.axOnly = 1;
    s_worker.sleeping = 1; /* so that every list comes to kick() at once */
    CX_INFO("[dsp] the SPEs mix the sound");
    return 0;
}

void ps3_dsp_stop(CxSystem *s) { cx_dsp_worker_end(s); }
