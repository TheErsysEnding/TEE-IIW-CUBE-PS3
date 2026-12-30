// HarissaCube PS3 Port - the pool of six SPEs, seen from the PPU
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_spe.h"
#include "ps3_gxs.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/spu.h>
#include <lv2/spu.h>

#include "../../core/common/cx_atomic.h"
#include "../../core/common/cx_log.h"

extern "C" const uint8_t spe_worker_elf[];

enum { TRIES = 1500, NAP_US = 50, GIVE_UP_US = 2000000 };

static SpePool s_pool;
static sysSpuImage s_image;
static sys_spu_group_t s_group;
static int s_count, s_silent;

/* Jobs handed over with ps3_spe_go_late(): every one has a place here that gets its number when it is done */
enum { LATE = 2 * SPE_RING_JOBS };
static volatile u32 s_late[SPE_RINGS][LATE] __attribute__((aligned(128)));
static u32 s_lateSent[SPE_RINGS], s_lateSeen[SPE_RINGS];

static void rest(void)
{
    u32 i;
    for (i = 0; i < 32; i++) __asm__ volatile("or 31,31,31");
}

int ps3_spe_start(void)
{
    static const char *const names[SPE_WORKERS] = { "hc_spe0", "hc_spe1", "hc_spe2", "hc_spe3", "hc_spe4", "hc_spe5" };
    sysSpuThreadGroupAttribute group;
    sys_spu_thread_t threads[SPE_WORKERS];
    const u32 n = g_ps3Gxs ? SPE_WORKERS - 1 : SPE_WORKERS; /* the graphics front end has one for itself */
    s32 r;
    u32 i;
    if (s_count) return s_count;
    memset((void *)&s_pool, 0, sizeof(s_pool));
    memset((void *)s_late, 0, sizeof(s_late));
    memset(s_lateSent, 0, sizeof(s_lateSent));
    memset(s_lateSeen, 0, sizeof(s_lateSeen));
    s_silent = 0;

    r = sysSpuInitialize(SPE_WORKERS, 0);
    if (r) CX_WARN("[spe] sysSpuInitialize: 0x%08X", (u32)r); /* already done, perhaps */
    r = sysSpuImageImport(&s_image, spe_worker_elf, 0);
    if (r)
    {
        CX_WARN("[spe] sysSpuImageImport: 0x%08X", (u32)r);
        return 0;
    }
    sysSpuThreadGroupAttributeInitialize(group);
    sysSpuThreadGroupAttributeName(group, "hc_spe_pool");
    r = sysSpuThreadGroupCreate(&s_group, n, 100, &group);
    if (r)
    {
        CX_WARN("[spe] sysSpuThreadGroupCreate: 0x%08X", (u32)r);
        sysSpuImageClose(&s_image);
        return 0;
    }
    for (i = 0; i < n && !r; i++)
    {
        sysSpuThreadAttribute attr;
        sysSpuThreadArgument arg;
        sysSpuThreadAttributeInitialize(attr);
        sysSpuThreadAttributeName(attr, names[i]);
        sysSpuThreadArgumentInitialize(arg);
        arg.arg0 = (u64)(uintptr_t)&s_pool;
        arg.arg1 = i;
        r = sysSpuThreadInitialize(&threads[i], s_group, i, &s_image, &attr, &arg);
    }
    if (!r) r = sysSpuThreadGroupStart(s_group);
    if (r)
    {
        CX_WARN("[spe] no threads: 0x%08X", (u32)r);
        sysSpuThreadGroupDestroy(s_group);
        sysSpuImageClose(&s_image);
        return 0;
    }
    s_count = (int)n;
    CX_INFO("[spe] %d SPEs", s_count);
    return s_count;
}

void ps3_spe_stop(void)
{
    u32 cause = 0, status = 0;
    if (!s_count) return;
    cx_lwsync();
    s_pool.control.quit = 1;
    sysSpuThreadGroupJoin(s_group, &cause, &status);
    sysSpuThreadGroupDestroy(s_group);
    sysSpuImageClose(&s_image);
    s_count = 0;
}

int ps3_spe_count(void) { return s_silent ? 0 : s_count; }

/* Before one more look at something that the SPEs are going to change. 0: they do not, and nobody counts on them any more */
static int patient(u32 *looks)
{
    if (s_silent) return 0;
    if (++*looks <= TRIES) rest();
    else if (*looks <= TRIES + GIVE_UP_US / NAP_US) usleep(NAP_US);
    else
    {
        CX_ERROR("[spe] no answer: jobs %u of %u, %u of %u, %u of %u", s_pool.control.rd[0], s_pool.control.wr[0], s_pool.control.rd[1],
                 s_pool.control.wr[1], s_pool.control.rd[2], s_pool.control.wr[2]);
        s_silent = 1;
        return 0;
    }
    return 1;
}

SpeJob *ps3_spe_job(int ring, u32 kind)
{
    static SpeJob nobody[SPE_RINGS]; /* goes to no SPE */
    SpeJob *job = &s_pool.ring[ring][s_pool.control.wr[ring] % SPE_RING_JOBS];
    u32 looks = 0;
    while (job->kind != SPE_JOB_FREE) /* the oldest of so many jobs: an SPE will have it soon */
        if (!patient(&looks)) job = &nobody[ring], job->kind = SPE_JOB_FREE;
    cx_lwsync();
    memset((void *)job, 0, sizeof(*job));
    job->kind = kind;
    return job;
}

void ps3_spe_go(int ring)
{
    if (s_silent) return;
    cx_lwsync();
    s_pool.control.wr[ring] = s_pool.control.wr[ring] + 1;
}

int ps3_spe_wait(const volatile u32 *done, u32 value)
{
    u32 looks = 0;
    while ((s32)(*done - value) < 0)
        if (!patient(&looks)) return -1;
    cx_lwsync();
    return 0;
}

void ps3_spe_go_late(int ring)
{
    SpeJob *job = &s_pool.ring[ring][s_pool.control.wr[ring] % SPE_RING_JOBS];
    u32 n = ++s_lateSent[ring];
    if (n - s_lateSeen[ring] > LATE && !ps3_spe_wait(&s_late[ring][n % LATE], n - LATE)) s_lateSeen[ring] = n - LATE;
    job->doneEa = (u64)(uintptr_t)&s_late[ring][n % LATE];
    job->doneValue = n;
    ps3_spe_go(ring);
}

int ps3_spe_sync(int ring)
{
    while (s_lateSeen[ring] != s_lateSent[ring])
    {
        u32 n = s_lateSeen[ring] + 1;
        if (ps3_spe_wait(&s_late[ring][n % LATE], n))
        {
            s_lateSeen[ring] = s_lateSent[ring]; /* nobody waits for them again */
            return -1;
        }
        s_lateSeen[ring] = n;
    }
    return 0;
}

void ps3_spe_stats(u32 kind, u32 *jobs, u32 *ticks)
{
    u32 i;
    *jobs = *ticks = 0;
    for (i = 0; i < SPE_WORKERS; i++)
    {
        *jobs += s_pool.stats[i].jobs[kind];
        *ticks += s_pool.stats[i].ticks[kind];
    }
}

/* Every SPE holds its job until all of them have one, so every one gets exactly one */
int ps3_spe_selftest(char *report, size_t size)
{
    static u8 numbers[16] __attribute__((aligned(16)));
    static volatile u32 done[SPE_WORKERS];
    u32 all, i, ok = 0;
    if (!s_count)
    {
        snprintf(report, size, "no SPEs");
        return 0;
    }
    memset(numbers, 0, sizeof(numbers));
    all = s_pool.control.wr[SPE_RING_MAIN] + s_count;
    for (i = 0; i < (u32)s_count; i++)
    {
        SpeJob *job = ps3_spe_job(SPE_RING_MAIN, SPE_JOB_PING);
        done[i] = 0;
        job->doneEa = (u64)(uintptr_t)&done[i];
        job->doneValue = 1;
        job->ea[0] = (u64)(uintptr_t)numbers;
        job->ea[1] = (u64)(uintptr_t)&s_pool.control;
        job->arg[0] = all;
        ps3_spe_go(SPE_RING_MAIN);
    }
    for (i = 0; i < (u32)s_count; i++)
        if (ps3_spe_wait(&done[i], 1)) break;
    for (i = 0; i < SPE_WORKERS; i++) ok += numbers[i] == i + 1;
    snprintf(report, size, "%u of %d SPEs answer", ok, s_count);
    return ok == (u32)s_count;
}

int ps3_spe_rgb24(const u8 *rgb, u32 w, u32 h, u32 *out, u32 pitch)
{
    static volatile u32 done[SPE_WORKERS];
    const u32 n = (u32)s_count;
    u32 i, y = 0;
    if (!n || !w || w > 1920) return 0;
    for (i = 0; i < n; i++)
    {
        u32 rows = h * (i + 1) / n - y;
        SpeJob *job = ps3_spe_job(SPE_RING_DRAW, SPE_JOB_RGB24);
        done[i] = 0;
        job->doneEa = (u64)(uintptr_t)&done[i];
        job->doneValue = 1;
        job->ea[0] = (u64)(uintptr_t)rgb;
        job->ea[1] = (u64)(uintptr_t)out;
        job->arg[0] = w;
        job->arg[1] = y;
        job->arg[2] = rows;
        job->arg[3] = pitch;
        ps3_spe_go(SPE_RING_DRAW);
        y += rows;
    }
    for (i = 0; i < n; i++)
        if (ps3_spe_wait(&done[i], 1)) return 0;
    return 1;
}
