// HarissaCube PS3 Port - The disc on a thread of its own
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_disc.h"
#include "ps3_spe.h"

#include <string.h>
#include <unistd.h>
#include <ppu-lv2.h>
#include <sys/sem.h>
#include <sys/systime.h>
#include <sys/thread.h>

#include "../../core/common/cx_aes.h"
#include "../../core/common/cx_atomic.h"
#include "../../core/common/cx_log.h"
#include "../../core/common/cx_mem.h"
#include "../../core/disc/cx_disc.h"
#include "../../core/hw/cx_hw.h"

enum
{
    STACK_BYTES = 128 * 1024,
    PRIORITY = 1002,        /* behind the two threads that run the game: it gets the processor whenever one of them sleeps */
    NAP_US = 100            /* the main thread waits for data */
};

static CxDiscLater s_later;
static volatile u32 s_sleeping, s_quit;
static sys_sem_t s_wake;
static sys_ppu_thread_t s_thread;
static int s_on;
static u32 s_reads, s_us;   /* what the thread has done, and how long it took */

static u64 ea(const void *p) { return cx_window_twin(p); }

static u64 now_us(void)
{
    u64 sec = 0, nsec = 0;
    sysGetCurrentTime(&sec, &nsec);
    return sec * 1000000 + nsec / 1000;
}

/* ---- the encrypted sectors of a Wii disc, for the thread that reads */
static void aes_start(const CxAesKey *k, const u8 iv[16], const u8 *in, u8 *out, u32 len)
{
    SpeJob *job = ps3_spe_job(SPE_RING_DISC, SPE_JOB_AES);
    job->ea[0] = ea(in);
    job->ea[1] = ea(out);
    job->ea[2] = ea(k->rk);
    job->ea[3] = ea(iv);
    job->arg[0] = len;
    ps3_spe_go_late(SPE_RING_DISC);
}

static int aes_finish(void) { return ps3_spe_sync(SPE_RING_DISC); }

static const CxAesHelper s_aes = { aes_start, aes_finish };

/* ---- the thread */
static void kick(void *user)
{
    (void)user;
    cx_sync(); /* first the order can be seen, then we look whether the thread sleeps; the thread does it the other way round */
    if (!cx_load_relaxed(&s_sleeping)) return;
    cx_store_release(&s_sleeping, 0);
    sysSemPost(s_wake, 1);
}

static void yield(void *user)
{
    (void)user;
    usleep(NAP_US);
}

static void disc_thread(void *arg)
{
    (void)arg;
    while (!cx_load_relaxed(&s_quit))
    {
        u64 t0 = now_us();
        if (cx_disc_later_run(&s_later))
        {
            s_us += (u32)(now_us() - t0);
            s_reads++;
            continue;
        }
        cx_store_release(&s_sleeping, 1);
        cx_sync();
        if (cx_load_acquire(&s_later.wr) == cx_load_relaxed(&s_later.rd) && !cx_load_relaxed(&s_quit)) sysSemWait(s_wake, 0);
        cx_store_release(&s_sleeping, 0);
    }
    sysThreadExit(0);
}

int ps3_disc_start(void)
{
    sys_sem_attr_t attr;
    int rc;
    if (s_on) return 0;
    g_cxAesHelper = ps3_spe_count() ? &s_aes : NULL;
    memset(&attr, 0, sizeof(attr));
    attr.attr_protocol = SYS_SEM_ATTR_PROTOCOL;
    attr.attr_pshared = SYS_SEM_ATTR_PSHARED;
    memcpy(attr.name, "hc_disc", 8);
    rc = sysSemCreate(&s_wake, &attr, 0, 1000);
    if (rc)
    {
        CX_ERROR("[disc] no semaphore (%08X): the game waits for its disc", (u32)rc);
        return -1;
    }
    s_later.kick = kick;
    s_later.yield = yield;
    s_later.user = NULL;
    s_sleeping = s_quit = s_reads = s_us = g_cxDiscLate = 0;
    cx_disc_later_begin(&s_later);
    rc = sysThreadCreate(&s_thread, disc_thread, NULL, PRIORITY, STACK_BYTES, THREAD_JOINABLE, (char *)"hc_disc");
    if (rc)
    {
        CX_ERROR("[disc] no thread (%08X): the game waits for its disc", (u32)rc);
        cx_disc_later_end();
        sysSemDestroy(s_wake);
        return -2;
    }
    s_on = 1;
    CX_INFO("[disc] a thread in the background reads the disc%s", g_cxAesHelper ? ", the SPEs decrypt it" : "");
    return 0;
}

void ps3_disc_stop(void)
{
    u64 ret = 0;
    if (!s_on) return;
    cx_disc_later_end();
    cx_store_release(&s_quit, 1);
    cx_sync();
    sysSemPost(s_wake, 1);
    sysThreadJoin(s_thread, &ret);
    sysSemDestroy(s_wake);
    s_on = 0;
    CX_INFO("[disc] %u reads in the background took %u ms, an answer was put off %u times (0.25 ms each)", s_reads, s_us / 1000, g_cxDiscLate);
}
