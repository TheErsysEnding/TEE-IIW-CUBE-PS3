// HarissaCube PS3 Port - The drawing on a thread of its own
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_draw.h"
#include "ps3_gx.h"
#include "ps3_gxs.h"

#include <string.h>
#include <unistd.h>
#include <ppu-lv2.h>
#include <sys/sem.h>
#include <sys/thread.h>

#include "../../core/common/cx_atomic.h"
#include "../../core/common/cx_fenv.h"
#include "../../core/common/cx_log.h"
#include "../../core/hw/cx_hw.h"

enum
{
    QUEUE_BYTES = 1024 * 1024, STACK_BYTES = 256 * 1024,
    PRIORITY = 1001,        /* that of the main thread */
    KIND_CALL = PS3_GXS_CALL, /* an entry of the queue that is not for the core */
    CALLS = 4, AHEAD = 2,   /* the game waits when so many calls are not done yet */
    TRIES = 100,            /* so many rests, then a thread that waits goes to sleep ... */
    TRIES_ALONE = 1900,     /* ... the main thread after so many more when only an SPE is at work: a millisecond in all */
    NAP_US = 50             /* ... the main thread for so long, the other one until there is something to do */
};

struct Call
{
    void (*f)(CxSystem *, const void *);
    u64 arg[PS3_DRAW_ARG_MAX / 8];
};

static CxGpuRing s_ring;
static CxGpuParser s_queue;
static Call s_call[CALLS];
static u32 s_sent, s_tries;
static volatile u32 s_done, s_quit;
static sys_sem_t s_wake;
static sys_ppu_thread_t s_thread;
static int s_on;
static int s_spe; /* an SPE reads the queue, the thread only does what it is asked for */

/* Leaves the core to the other thread for half a microsecond: this instruction stops the one it belongs to for 16 cycles */
static void rest(void)
{
    u32 i;
    for (i = 0; i < 96; i++) __asm__ __volatile__("or 31,31,31");
}

static void kick(void *user)
{
    (void)user;
    if (s_spe)
    {
        ps3_gxs_kick();
        return;
    }
    if (!cx_load_relaxed(&s_queue.sleeping)) return;
    cx_store_release(&s_queue.sleeping, 0);
    sysSemPost(s_wake, 1);
}

/*
 * The main thread waits for the other one, mostly only for some microseconds. If it takes longer it sleeps: then the other has the
 * core for itself, or gets one at all if it had to make room for the sound, and the threads of the system have their turn too
 */
static void wait_on(void)
{
    static u32 alone;
    if (!s_tries) alone = 0;
    if (s_spe && s_tries == TRIES && alone < TRIES_ALONE && !ps3_gxs_asked())
    {
        /* nobody else needs the core then, and a nap lasts longer than what is mostly left */
        alone++;
        rest();
        return;
    }
    if (++s_tries <= TRIES) rest();
    else usleep(NAP_US);
}

static void yield(void *user)
{
    static u32 wait;
    (void)user;
    if (wait != s_queue.cpuWaits)
    {
        wait = s_queue.cpuWaits;
        s_tries = 0;
    }
    wait_on();
}

static void special(void *user, u32 kind, u32 arg)
{
    const Call *c = &s_call[arg % CALLS];
    (void)user;
    if (kind != KIND_CALL) return;
    c->f(s_queue.ps, c->arg);
    cx_store_release(&s_done, s_done + 1);
}

static void draw_thread(void *arg)
{
    u32 idle = 0;
    (void)arg;
    cx_fenv_init();
    while (s_spe && !cx_load_relaxed(&s_quit)) ps3_gxs_serve(20000); /* asleep until it is asked; the time only is for a look at the errors */
    while (!cx_load_relaxed(&s_quit))
    {
        /* both threads share one core and the game mostly waits for the main one: this one takes what is left. The system may set it back */
        __asm__ __volatile__("or 1,1,1");
        if (cx_gpu_draw_run(&s_queue)) idle = 0;
        else if (++idle <= TRIES) rest(); /* mostly the next commands are not far */
        else
        {
            cx_store_release(&s_queue.sleeping, 1);
            cx_sync();
            if (cx_load_acquire(&s_queue.wr) == cx_load_relaxed(&s_queue.rd) && !cx_load_relaxed(&s_quit)) sysSemWait(s_wake, 2000);
            cx_store_release(&s_queue.sleeping, 0);
            idle = 0;
        }
    }
    sysThreadExit(0);
}

int ps3_draw_start(CxSystem *s)
{
    sys_sem_attr_t attr;
    int rc;
    if (s_on) return 0;
    memset(&attr, 0, sizeof(attr));
    attr.attr_protocol = SYS_SEM_ATTR_PROTOCOL;
    attr.attr_pshared = SYS_SEM_ATTR_PSHARED;
    memcpy(attr.name, "hc_draw", 8);
    rc = sysSemCreate(&s_wake, &attr, 0, 1000);
    if (rc)
    {
        CX_ERROR("[draw] no semaphore (%08X): one thread does everything", (u32)rc);
        return -1;
    }
    s_queue.kick = kick;
    s_queue.yield = yield;
    s_queue.special = special;
    s_queue.user = NULL;
    s_sent = s_done = s_quit = 0;
    if (cx_gpu_draw_begin(s, &s_ring, &s_queue, QUEUE_BYTES))
    {
        CX_ERROR("[draw] no memory for the queue: one thread does everything");
        sysSemDestroy(s_wake);
        return -2;
    }
    ps3_gx_system(s_queue.ps, 1);
    if (g_ps3Gxs)
    {
        rc = ps3_gxs_start(s, &s_queue);
        if (rc) CX_WARN("[draw] no SPE for the commands of the graphics (%d): the PPU reads them", rc);
        else s_spe = 1;
    }
    rc = sysThreadCreate(&s_thread, draw_thread, NULL, PRIORITY, STACK_BYTES, THREAD_JOINABLE, (char *)"hc_draw");
    if (rc)
    {
        CX_ERROR("[draw] no second thread (%08X): one does everything", (u32)rc);
        if (s_spe) ps3_gxs_stop();
        s_spe = 0;
        ps3_gx_system(s, 0);
        cx_gpu_draw_end(s);
        sysSemDestroy(s_wake);
        return -3;
    }
    s_on = 1;
    CX_INFO(s_spe ? "[draw] an SPE does the drawing" : "[draw] the second thread of the PPU does the drawing");
    return 0;
}

void ps3_draw_stop(CxSystem *s)
{
    u64 ret = 0;
    if (!s_on) return;
    cx_gpu_ring_sync(s);
    cx_store_release(&s_quit, 1);
    sysSemPost(s_wake, 1);
    sysThreadJoin(s_thread, &ret);
    if (s_spe) ps3_gxs_stop();
    s_spe = 0;
    ps3_gx_system(s, 0);
    cx_gpu_draw_end(s);
    sysSemDestroy(s_wake);
    s_on = 0;
}

void ps3_draw_then(CxSystem *s, void (*f)(CxSystem *s, const void *arg), const void *arg, u32 bytes)
{
    Call *c;
    if (!s_on)
    {
        f(s, arg);
        return;
    }
    for (s_tries = 0; s_sent - cx_load_acquire(&s_done) >= AHEAD;)
    {
        kick(NULL);
        wait_on();
    }
    c = &s_call[s_sent % CALLS];
    c->f = f;
    memcpy(c->arg, arg, bytes);
    cx_gpu_ring_special(s, KIND_CALL, s_sent % CALLS);
    s_sent++;
}
