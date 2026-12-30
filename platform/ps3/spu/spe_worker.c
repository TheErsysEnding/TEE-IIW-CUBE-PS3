// HarissaCube PS3 Port - the program on every SPE: takes jobs out of the pool
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "spe.h"

#include <stddef.h>
#include <sys/spu_thread.h>

u8 g_speRoom[96 * 1024] ALIGNED(128);
static SpeControl s_control;
static SpeJob s_job;
static SpeStats s_stats;
static u32 s_number;

u8 *spe_get(void *buf, u64 ea, u32 bytes, u32 tag)
{
    u32 off = (u32)ea & 15;
    mfc_get(buf, ea - off, (off + bytes + 15) & ~15u, tag, 0, 0);
    spe_wait(tag);
    return (u8 *)buf + off;
}

void spe_put(const void *from, u64 ea, u32 bytes)
{
    static u8 stage[1024 + 16] ALIGNED(128);
    const u8 *p = (const u8 *)from;
    while (bytes)
    {
        /* the MFC moves 1, 2, 4 or 8 bytes inside of a quadword, or whole ones; both sides at the same place in the quadword */
        u32 off = (u32)ea & 15, at = (u32)(uintptr_t)p & 15, n;
        const u8 *ls = p;
        if (!off && bytes >= 16)
        {
            n = bytes & ~15u;
            if (n > (at ? 1024 : 16384)) n = at ? 1024 : 16384;
        }
        else
        {
            n = off ? off & -off : 8;
            while (n > bytes) n >>= 1;
        }
        if (at != off)
        {
            memcpy(stage + off, p, n);
            ls = stage + off;
        }
        mfc_put((void *)ls, ea, n, TAG_OUT, 0, 0);
        if (ls != p) spe_wait(TAG_OUT);
        p += n;
        ea += n;
        bytes -= n;
    }
    spe_wait(TAG_OUT);
}

/* After a getllar: until somebody writes to that line. It can also end without a reason */
static inline void sleep_on_line(void)
{
    (void)spu_read_event_status();
    spu_write_event_ack(MFC_LLR_LOST_EVENT);
}

void spe_wait_value(u64 ea, u32 value)
{
    static u32 line[32] ALIGNED(128);
    for (;;)
    {
        mfc_getllar(line, ea & ~127ull, 0, 0);
        (void)mfc_read_atomic_status();
        if (line[((u32)ea & 127) >> 2] == value) return;
        sleep_on_line();
    }
}

static void put_word(u32 value, u64 ea)
{
    static u32 word[4] ALIGNED(16);
    word[((u32)ea & 15) >> 2] = value;
    mfc_put(&word[((u32)ea & 15) >> 2], ea, 4, TAG_POOL, 0, 0);
    spe_wait(TAG_POOL);
}

static void ping(const SpeJob *job)
{
    static SpeControl now;
    u8 number = (u8)(s_number + 1);
    u32 tries;
    for (tries = 0; tries < 100000; tries++)
    {
        mfc_get(&now, job->ea[1], sizeof(now), TAG_POOL, 0, 0);
        spe_wait(TAG_POOL);
        if ((s32)(now.rd[0] - job->arg[0]) >= 0) break;
    }
    spe_put(&number, job->ea[0] + s_number, 1);
}

static void rgb24(const SpeJob *job)
{
    static u8 in[1920 * 3 + 32] ALIGNED(128);
    static u32 out[1920] ALIGNED(128);
    u32 w = job->arg[0], first = job->arg[1], rows = job->arg[2], pitch = job->arg[3], x, y;
    if (!w || w > 1920) return;
    for (y = first; y < first + rows; y++)
    {
        const u8 *p = spe_get(in, job->ea[0] + (u64)y * w * 3, w * 3, TAG_IN);
        for (x = 0; x < w; x++, p += 3) out[x] = 0xFF000000u | ((u32)p[0] << 16) | ((u32)p[1] << 8) | p[2];
        spe_put(out, job->ea[1] + (u64)y * pitch, w * 4);
    }
}

/* Takes the next job; returns its place in main memory, 0 at the end */
static u64 take(u64 pool)
{
    const u64 control = pool + offsetof(SpePool, control);
    for (;;)
    {
        u32 r, i;
        mfc_getllar(&s_control, control, 0, 0);
        (void)mfc_read_atomic_status();
        for (r = 0; r < SPE_RINGS && s_control.wr[r] == s_control.rd[r]; r++) {}
        if (r == SPE_RINGS)
        {
            if (s_control.quit) return 0;
            sleep_on_line();
            continue;
        }
        i = s_control.rd[r];
        s_control.rd[r] = i + 1;
        mfc_putllc(&s_control, control, 0, 0);
        if (mfc_read_atomic_status() & MFC_PUTLLC_STATUS) continue; /* another one was faster */
        return pool + offsetof(SpePool, ring) + (r * SPE_RING_JOBS + i % SPE_RING_JOBS) * sizeof(SpeJob);
    }
}

int main(uint64_t pool, uint64_t number, uint64_t unused)
{
    u64 at;
    (void)unused;
    s_number = (u32)number;
    spu_write_decrementer(0xFFFFFFFFu);
    spu_write_event_mask(MFC_LLR_LOST_EVENT);
    while ((at = take(pool)) != 0)
    {
        u32 t0 = spu_read_decrementer(), kind;
        mfc_get(&s_job, at, sizeof(s_job), TAG_POOL, 0, 0);
        spe_wait(TAG_POOL);
        put_word(SPE_JOB_FREE, at);
        kind = s_job.kind;
        switch (kind)
        {
        case SPE_JOB_PING: ping(&s_job); break;
        case SPE_JOB_RGB24: rgb24(&s_job); break;
        case SPE_JOB_AX: spe_ax(&s_job); break;
        case SPE_JOB_AES: spe_aes(&s_job); break;
        case SPE_JOB_TEX: spe_tex(&s_job); break;
        case SPE_JOB_VTX: spe_vtx(&s_job); break;
        case SPE_JOB_THP: spe_thp(&s_job); break;
        case SPE_JOB_COPY: spe_copy(&s_job); break;
        }
        if (s_job.doneEa) put_word(s_job.doneValue, s_job.doneEa);
        s_stats.jobs[kind % SPE_JOB_KINDS]++;
        s_stats.ticks[kind % SPE_JOB_KINDS] += t0 - spu_read_decrementer();
        mfc_put(&s_stats, pool + offsetof(SpePool, stats) + s_number * sizeof(SpeStats), sizeof(s_stats), TAG_POOL, 0, 0);
        spe_wait(TAG_POOL);
    }
    spu_thread_exit(0);
    return 0;
}
