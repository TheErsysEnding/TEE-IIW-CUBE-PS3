// HarissaCube PS3 Port - The graphics front end on an SPE, seen from the PPU
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_gxs.h"
#include "ps3_gx.h"
#include "ps3_gx_share.h"
#include "ps3_rsx.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef PC
#define CALLBACK(f) f
#else
#include <ppu-asm.h>
#define CALLBACK(f) (gcmContextCallback)__get_opd32(f)
#endif

#include "../../core/common/cx_atomic.h"
#include "../../core/common/cx_log.h"
#include "../../core/common/cx_mem.h"
#include "../../core/gx/cx_gx.h"
#include "../../core/hw/cx_hw.h"
#include "../../core/system/cx_hle_thp.h"

#ifndef PS3_GXS
#define PS3_GXS 0 /* "make GXS=1" makes a version that uses it, GXS_TELL=600 one with numbers in the log */
#endif
#ifndef PS3_GXS_TELL
#define PS3_GXS_TELL 0
#endif
#ifndef PS3_GXS_DOES
#define PS3_GXS_DOES -1 /* GXS_DOES=31: without what has the number 32, to see what that is good for */
#endif

int g_ps3Gxs = PS3_GXS, g_ps3GxsDebug, g_ps3GxsDoes = PS3_GXS_DOES, g_ps3GxsTell = PS3_GXS_TELL;
Ps3GxsStats g_ps3GxsStats;

namespace
{

enum { SEG = GXS_RING_BYTES / GXS_RING_SEGS, SPARE = 16 /* words at the end of a piece for a mark */ };
typedef char both_mean_the_same[(int)PS3_GXS_CALL == (int)GXS_RECORD_CALL ? 1 : -1];

GxsDoor s_door __attribute__((aligned(128)));
GxsAsk s_ask __attribute__((aligned(128)));
GxsRsx s_rsx __attribute__((aligned(128)));
GxsState s_state __attribute__((aligned(128)));
GxsBoot s_boot __attribute__((aligned(128)));
GxsWork s_work __attribute__((aligned(128)));

CxGpuParser *s_p;
CxSystem *s_owner;
u8 *s_stage;
u32 s_stageBytes;
int s_running, s_over;

enum { TICKS_MS = 79800 };
u32 ticks(void)
{
#ifdef PC
    static u32 t;
    return t += TICKS_MS; /* no clock: every look takes a millisecond */
#else
    u64 t;
    __asm__ __volatile__("mftb %0" : "=r"(t));
    return (u32)t;
#endif
}

/* ---- the ring for the commands: how it works stands in gxs_shared.h ---- */

u8 *s_ring;
u32 s_ringOffset, s_from, s_parked; /* s_parked: PUT, a place the RSX never comes to */
gcmContextData s_own, *s_library;

/* Where this piece ends */
u32 *seg_end(u32 seg) { return (u32 *)(s_ring + (seg < GXS_RING_SEGS - 1 ? (seg + 1) * SEG : (u32)GXS_RING_END)); }

/* From the mark up to the end of the piece */
void open_window(void)
{
    const u32 at = gxs_behind(s_rsx.mark);
    s_own.begin = s_own.current = (u32 *)(s_ring + at);
    s_own.end = seg_end(at / SEG) - SPARE;
}

/* This word, the last one of a quadword, is the new mark */
void set_mark(u32 *p)
{
    const u32 at = (u32)((u8 *)p - s_ring);
    *p = GXS_JUMP | (s_ringOffset + at);
    cx_sync();
    *(volatile u32 *)(s_ring + s_rsx.mark) = GXS_JUMP | (s_ringOffset + gxs_behind(s_rsx.mark));
    s_rsx.mark = at;
}

void own_kick(void)
{
    u32 *p = s_own.current;
    if ((u32)((u8 *)p - s_ring) == gxs_behind(s_rsx.mark)) return;
    while (((u32)((u8 *)p - s_ring) & 15) != 12) *p++ = 0;
    set_mark(p);
    s_own.current = p + 1;
    cx_sync();
}

void own_wrap(u32 words)
{
    const u32 seg = (u32)((u8 *)s_own.begin - s_ring) / SEG, next = (seg + 1) % GXS_RING_SEGS;
    u32 *p = s_own.current, *end = seg_end(seg);
    (void)words;
    while (p < end - 1) *p++ = 0;
    set_mark(p);
    open_window();
    ps3_rsx_wait(s_rsx.fence[next]);
    s_own.current = ps3_rsx_fence_words(s_own.current);
    s_rsx.fence[seg] = g_rsxSeq;
}

/* The same for the functions of the system, which look at how much room there is themselves */
s32 own_callback(gcmContextData *, u32 words)
{
    own_wrap(words);
    return 0;
}

/* In case a function of the library has moved PUT to where its commands end: the RSX would stop there */
void park(void)
{
    static int told;
    gcmControlRegister volatile *c = gcmGetControlRegister();
    const u32 put = c->put;
    if (put == s_parked) return;
    c->put = s_parked;
    if (!told++) CX_WARN("[gxs] PUT was at %08X, not at %08X", put, s_parked);
}

/* For the log: where the RSX stands, and what it reads there */
void report(void)
{
    gcmControlRegister volatile *c = gcmGetControlRegister();
    const u32 get = c->get, at = get - s_ringOffset;
    u32 i, last = 0;
    const int errors = ps3_rsx_errors(&last);
    CX_ERROR("[gxs] the RSX: get %08X put %08X, ring at %08X, mark %05X, fence %u, %u passed, %d errors, last %08X", get, c->put, s_ringOffset, s_rsx.mark,
             s_rsx.seq, *ps3_rsx_label(), errors, last);
    if (at >= GXS_RING_BYTES) return;
    for (i = 0; i < 16; i++)
    {
        const u32 row = ((at & ~31u) - 256 + 32 * i) & (GXS_RING_BYTES - 1), *w = (const u32 *)(s_ring + row);
        CX_ERROR("[gxs] %05X: %08X %08X %08X %08X %08X %08X %08X %08X", row, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
}

/* The first errors of the RSX. It mostly does not go on after one: without this line only the lost pictures would tell */
void look_for_errors(void)
{
    static int told;
    u32 last = 0;
    const int errors = ps3_rsx_errors(&last);
    if (errors == told) return;
    if (told < 3)
    {
        CX_ERROR("[gxs] the RSX reports an error, %08X, after %u pictures", last, g_ps3GxStats.xfbCopies);
        report();
    }
    told = errors;
}

RsxRing *ring(u32 k) { return k == 0 ? &g_rsxVertices : k == 1 ? &g_rsxIndices : &g_rsxPrograms; }

void rings_in(void)
{
    u32 k;
    for (k = 0; k < GXS_RINGS; k++)
    {
        RsxRing *r = ring(k);
        const GxsRing *q = &s_rsx.ring[k];
        r->pos = q->pos;
        r->seg = q->seg;
        memcpy(r->fence, q->fence, sizeof(r->fence));
        memcpy(r->round, q->round, sizeof(r->round));
    }
}
void rings_out(void)
{
    u32 k;
    for (k = 0; k < GXS_RINGS; k++)
    {
        const RsxRing *r = ring(k);
        GxsRing *q = &s_rsx.ring[k];
        q->offset = r->offset;
        q->location = r->location;
        q->size = r->size;
        q->segBytes = r->segBytes;
        q->pos = r->pos;
        q->seg = r->seg;
        memcpy(q->fence, r->fence, sizeof(q->fence));
        memcpy(q->round, r->round, sizeof(q->round));
    }
}

/* ---- the registers of the GX ---- */

void state_in(u32 parts)
{
    const GxsState *t = &s_state;
    CxSystem *ps = s_p->ps;
    CxGPU *g = &ps->gpu;
    CxGx *gx = ps->gx;
    u32 i, k;
    if (!parts) return;
    g->bpMask = t->bpMask;
    g->commands += t->commands;
    g->primitives += t->primitives;
    g->vertices += t->vertices;
    g->displayLists += t->lists;
    g->listBytes += t->listBytes;
    g->retries += t->retries;
    g->efbCopies += t->copies;
    cx_gx_preload_copies(s_state.preloadCopies, 1);
    if (t->pictures)
    {
        g->xfbCopies += t->pictures;
        g_ps3GxStats.xfbCopies += t->pictures;
        if (gx) gx->xfbCopies += t->pictures;
        cx_gx_dec_frame();
    }
    if (gx)
    {
        s16 v[2][16];
        for (i = 0; i < 32; i++) v[i >> 4][i & 15] = (s16)t->tev[i];
        /* two values share a register: that one can be the same as before when they are not */
        if (memcmp(gx->tevReg, v[0], 32) || memcmp(gx->tevKonst, v[1], 32)) g->bpGen++;
        memcpy(gx->tevReg, v[0], 32);
        memcpy(gx->tevKonst, v[1], 32);
    }
    if (memcmp(g->bpRegs, t->bp, sizeof(t->bp)))
    {
        memcpy(g->bpRegs, t->bp, sizeof(t->bp));
        g->bpGen++;
    }
    if (parts < 2) return;
    if (memcmp(g->cpRegs, t->cp, sizeof(t->cp)))
    {
        memcpy(g->cpRegs, t->cp, sizeof(t->cp));
        g->vcdLo = t->cp[0x50];
        g->vcdHi = t->cp[0x60];
        for (i = 0; i < 8; i++)
            for (k = 0; k < 3; k++) g->vat[i][k] = t->cp[0x70 + 16 * k + i];
        memset(g->vtxSize, 0, sizeof(g->vtxSize));
        g->cpGen++;
    }
    if (!gx) return;
    for (i = 0; i < GXS_XF_LOW; i += 16)
        if (memcmp(&gx->xf[i], &t->xf[i], 64))
        {
            memcpy(&gx->xf[i], &t->xf[i], 64);
            cx_gx_vs_xf_written(gx, i, 16);
        }
    for (i = 0; i < GXS_XF_HIGHS; i++)
        if (gx->xf[GXS_XF_HIGH + i] != t->xfHigh[i])
        {
            gx->xf[GXS_XF_HIGH + i] = t->xfHigh[i];
            cx_gx_vs_xf_written(gx, GXS_XF_HIGH + i, 1);
        }
}

void state_out(void)
{
    GxsState *t = &s_state;
    const CxSystem *ps = s_p->ps;
    const CxGPU *g = &ps->gpu;
    const CxGx *gx = ps->gx;
    u32 i;
    memset(t, 0, sizeof(*t));
    t->bpMask = g->bpMask;
    memcpy(t->bp, g->bpRegs, sizeof(t->bp));
    memcpy(t->cp, g->cpRegs, sizeof(t->cp));
    cx_gx_preload_copies(t->preloadCopies, 0);
    if (!gx) return;
    for (i = 0; i < 16; i++)
    {
        t->tev[i] = (u32)(s32)gx->tevReg[i >> 2][i & 3];
        t->tev[16 + i] = (u32)(s32)gx->tevKonst[i >> 2][i & 3];
    }
    memcpy(t->xf, gx->xf, sizeof(t->xf));
    memcpy(t->xfHigh, &gx->xf[GXS_XF_HIGH], GXS_XF_HIGHS * 4);
}

/* The start of a command that is not complete yet goes back to the main thread with the registers */
void pending_in(void)
{
    CxGPU *g = &s_p->ps->gpu;
    const u32 n = s_state.pending;
    if (!n) return;
    if (g->pendingCap < n)
    {
        u8 *b = (u8 *)realloc(g->pending, n + 65536);
        if (!b)
        {
            CX_ERROR("[gxs] out of memory for the command FIFO");
            return;
        }
        g->pending = b;
        g->pendingCap = n + 65536;
    }
    memcpy(g->pending, s_stage, n);
    g->pendingLen = n;
}

/* ---- answers ---- */

int stage_grow(u32 bytes, u32 keep)
{
    const u32 size = (bytes + 0xFFFFu) & ~0xFFFFu;
    u8 *b = (u8 *)memalign(128, size);
    if (!b) return -1;
    if (s_stage) memcpy(b, s_stage, keep);
    free(s_stage);
    s_stage = b;
    s_stageBytes = size;
    return 0;
}

/* For the numbers of a field only */
void count(const u8 *d, u32 why)
{
    Ps3GxsStats *t = &g_ps3GxsStats;
    u32 i;
    if (d[0] >= 0x80) t->draws++;
    else if (d[0] == 0x61 && d[1] == 0x52) (d[3] >> 6 & 1 ? t->pictures : t->copies)++;
    else if (d[0] == 0x61 && d[1] == 0x65) t->palettes++;
    else t->others++;
    for (i = 0; i < GXS_WHYS; i++) t->whys[d[0] < 0x80][i] += why >> i & 1;
}

void command(u32 where, u32 at, u32 bytes, int inList, u32 want, u32 why)
{
    CxGPU *g = &s_p->ps->gpu;
    const u64 commands = g->commands, primitives = g->primitives, vertices = g->vertices; /* the SPE counts them */
    const u8 *d = where == GXS_AT_RAM ? s_p->ps->bus.ram + at : s_stage + at;
    count(d, why);
    ps3_gx_share_want(want);
    if (cx_gpu_draw_piece(s_p, d, bytes, inList) != bytes) CX_ERROR("[gxs] command %02X with %u bytes was not taken", d[0], bytes);
    if (want) ps3_gx_share_fill(&s_work, want);
    g->commands = commands;
    g->primitives = primitives;
    g->vertices = vertices;
}

u32 modes(void)
{
    return (g_cxTexQuickFmt ? (u32)GXS_MODE_INVALIDATE : 0) | (g_cxGxWidescreen ? (u32)GXS_MODE_WIDE : 0) |
           (g_cxBboxActive || g_cxRtSkipNow || g_cxThpPending || cx_gx_zfreeze_seen() ? (u32)GXS_MODE_DRAWS : 0) |
           (g_cxGxDropXfb || g_cxRtSkip > 0 ? (u32)GXS_MODE_PICTURES : 0);
}

void enter(void)
{
    rings_in();
    g_rsxSeq = s_rsx.seq;
    if (s_rsx.dead && !g_rsxDead)
    {
        g_rsxDead = 1;
        report();
    }
    open_window();
    s_from = s_rsx.mark;
    if (s_rsx.touched)
    {
        ps3_rsx_forget();
        ps3_gx_forget(s_rsx.touched);
    }
    ps3_gx_share_enter(&s_rsx);
}

void leave(void)
{
    ps3_gx_flush();
    ps3_rsx_kick();
    rings_out();
    s_rsx.touched = ps3_gx_share_leave(&s_rsx) | (s_rsx.mark != s_from ? (u32)GXS_TOUCHED_REGISTERS : 0);
    if (g_ps3GxsDebug & GXS_DEBUG_TOUCHED) s_rsx.touched = GXS_TOUCHED_REGISTERS | GXS_TOUCHED_CONSTANTS | GXS_TOUCHED_PROGRAMS;
    s_rsx.seq = g_rsxSeq;
    s_rsx.dead = g_rsxDead;
    s_rsx.flip = g_rsxFlip;
    s_rsx.modes = modes();
    ps3_gx_peek_tokens(s_rsx.tokens);
}

u32 asks(const Ps3GxsStats *t)
{
    u32 i, n = 0;
    for (i = 0; i < GXS_ASK_KINDS; i++) n += t->asks[i];
    return n;
}

/* What a field has cost since the last line */
int s_told; /* 0: a game has just begun */
void tell(void)
{
    static Ps3GxsStats was;
    static u32 since, fields;
    const Ps3GxsStats *t = &g_ps3GxsStats;
    const u32 now = ticks(), all = now - since;
    char why[160];
    u32 i, n = 0;
    if (!s_told) was = *t, since = now, fields = 0, s_told = 1;
    if (fields++ < (u32)g_ps3GxsTell) return;
    {
        const u32 f = (u32)g_ps3GxsTell, idle = t->idle - was.idle, asked = t->asked - was.asked, held = t->held - was.held;
#define TENTHS(x) (u32)((u64)(x) * 10 / f / 10), (u32)((u64)(x) * 10 / f % 10)
#define MS(x) (u32)((u64)(x) / f / TICKS_MS), (u32)((u64)(x) * 100 / f / TICKS_MS % 100)
        const u32 slept = (t->slept - was.slept) / f;
        CX_INFO("[gxs] a field of %u.%02u ms: the SPE works %u.%02u, waits %u.%02u for the RSX, %u.%02u for the PPU, %u.%02u for the game; the PPU answers for %u.%02u ms, "
                "%u.%02u of them asleep", MS(all), MS(all - idle - asked - held), MS(held), MS(asked), MS(idle), MS(t->answer - was.answer), slept / 1000,
                slept / 10 % 100);
        why[0] = 0;
        for (i = 0; i < GXS_WHYS; i++)
        {
            const u32 d = t->whys[0][i] - was.whys[0][i], c = t->whys[1][i] - was.whys[1][i];
            if ((d || c) && n < sizeof(why) - 32) n += snprintf(why + n, sizeof(why) - n, " %u:%u/%u", i, d, c);
        }
        CX_INFO("[gxs] waiting, a field: the PPU woke %u.%u times for %u.%u questions, the SPE looked %u.%u times at the queue, %u.%u times at the RSX; %u pictures were kept "
                "until the one before was shown, all in all %u.%02u ms a field", TENTHS(t->wakes - was.wakes), TENTHS(asks(t) - asks(&was)), TENTHS(t->looks - was.looks),
                TENTHS(t->labels - was.labels), t->laters - was.laters, MS(t->later - was.later));
        CX_INFO("[gxs] questions a field: draws %u.%u, copies %u.%u, pictures %u.%u, palettes %u.%u, others %u.%u; reasons (draws/copies in %u fields):%s",
                TENTHS(t->draws - was.draws), TENTHS(t->copies - was.copies), TENTHS(t->pictures - was.pictures), TENTHS(t->palettes - was.palettes),
                TENTHS(t->others - was.others), f, why);
#undef TENTHS
#undef MS
    }
    was = *t;
    since = now;
    fields = 1;
}

/* Nothing moves although there is something to do, for two seconds: once, for the log */
void look_after(void)
{
    static u32 rd, since;
    static int told;
    const u32 now = ticks();
    if (s_p->rd != rd || s_p->rd == s_p->wr)
    {
        rd = s_p->rd;
        since = now;
        told = 0;
        return;
    }
    if (told || now - since < 2000 * (u32)TICKS_MS) return;
    told = 1;
    CX_ERROR("[gxs] the SPE does not go on: queue %X of %X, chunk %u, question %u (kind %u), answered %u", s_p->rd, s_p->wr, s_p->done, s_ask.seq, s_ask.kind,
             s_door.answer);
    report();
}

} // namespace

/* ---- interface ---- */

void ps3_gxs_kick(void)
{
    const u32 wr = s_p->wr; /* what is in the queue can be seen by now: parser_publish() */
    if (s_door.wr != wr) s_door.wr = wr; /* a store wakes the SPE up, and who waits for it comes here again and again */
}

int ps3_gxs_asked(void) { return cx_load_relaxed((volatile u32 *)&s_ask.seq) != cx_load_relaxed((volatile u32 *)&s_door.answer); }

int ps3_gxs_serve(u32 us)
{
    const u32 *a = s_ask.arg;
    u32 t0, slept;
    look_for_errors();
    if (cx_load_acquire((volatile u32 *)&s_ask.seq) == s_door.answer)
    {
        ps3_gxs_spe_wait(us);
        g_ps3GxsStats.wakes++;
    }
    if (cx_load_acquire((volatile u32 *)&s_ask.seq) == s_door.answer)
    {
        look_after();
        return 0;
    }
    t0 = ticks();
    slept = g_rsxSlept;
    enter();
    memset(s_ask.answer, 0, sizeof(s_ask.answer));
    if (s_ask.kind < GXS_ASK_KINDS) g_ps3GxsStats.asks[s_ask.kind]++;
    state_in(a[13]);
    switch (s_ask.kind)
    {
    case GXS_ASK_COMMAND: command(a[0], a[1], a[2], (int)a[3], a[4], a[5]); break;
    case GXS_ASK_SPECIAL:
        if (a[0] == GXS_RECORD_TOKEN) ps3_gx_peek_token(a[1]);
        else cx_gpu_draw_special(s_p, a[0], a[1]);
        park();
        break;
    case GXS_ASK_STORE: pending_in(); break;
    case GXS_ASK_LOAD: state_out(); break;
    case GXS_ASK_STAGE:
        if (stage_grow(a[0], a[1])) CX_ERROR("[gxs] no memory for a command with %u bytes", a[0]);
        s_ask.answer[0] = ps3_gxs_ea(s_stage, s_stageBytes, 1);
        s_ask.answer[1] = s_stageBytes;
        break;
    case GXS_ASK_QUIT: s_over = 1; break;
    default: CX_ERROR("[gxs] question %u", s_ask.kind); break;
    }
    leave();
    g_ps3GxsStats.idle = a[6];
    g_ps3GxsStats.asked = a[7];
    g_ps3GxsStats.held = a[8];
    g_ps3GxsStats.looks = a[9];
    g_ps3GxsStats.labels = a[10];
    g_ps3GxsStats.laters = a[11];
    g_ps3GxsStats.later = a[12];
    g_ps3GxsStats.answer += ticks() - t0;
    g_ps3GxsStats.slept += g_rsxSlept - slept;
    cx_store_release((volatile u32 *)&s_door.answer, s_ask.seq);
    cx_sync();
    if (g_ps3GxsTell && s_ask.kind == GXS_ASK_SPECIAL && a[0] != GXS_RECORD_TOKEN) tell();
    return 1;
}

static void sync_wanted(void *) { cx_gpu_ring_special(s_owner, GXS_RECORD_SYNC, 0); }

int ps3_gxs_start(CxSystem *s, CxGpuParser *p)
{
    GxsBoot *b = &s_boot;
    CxSystem *ps = p->ps;
    u8 *ram = ps->bus.ram;
    u32 k, *w;
    /* what the core still has of a command that is not complete yet goes back to the main thread */
    cx_gpu_ring_sync(s);
    s_p = p;
    if (!s_ring)
    {
        s_ring = (u8 *)memalign(GXS_RING_BYTES, GXS_RING_BYTES);
        if (!s_ring) return -1;
        if (gcmMapMainMemory(s_ring, GXS_RING_BYTES, &s_ringOffset))
        {
            free(s_ring);
            s_ring = NULL;
            return -2;
        }
    }
    if (!s_stage && stage_grow(GXS_STAGE_BYTES, 0)) return -3;
    memset(&s_door, 0, sizeof(s_door));
    memset(&s_ask, 0, sizeof(s_ask));
    memset(&s_rsx, 0, sizeof(s_rsx));
    memset(b, 0, sizeof(*b));
    memset(&g_ps3GxsStats, 0, sizeof(g_ps3GxsStats));
    s_told = 0;

    /* the RSX goes over to the new ring: its first quadword holds the first mark */
    ps3_gx_flush();
    ps3_rsx_finish();
    w = (u32 *)s_ring;
    w[0] = w[1] = w[2] = 0;
    s_rsx.mark = 12;
    w[3] = GXS_JUMP | (s_ringOffset + 12);
    ps3_gx_peek_room((u32 *)(s_ring + GXS_RING_BYTES - PS3_GX_PEEK_BYTES), s_ringOffset + GXS_RING_BYTES - PS3_GX_PEEK_BYTES); /* nothing else is there */
    cx_sync();
    s_library = g_rsx;
    w = rsx_begin(1);
    w[0] = GXS_JUMP | s_ringOffset;
    rsx_end(w + 1);
    ps3_rsx_kick();
    s_parked = gcmGetControlRegister()->put;
    g_rsx = &s_own;
    g_rsxWrap = own_wrap;
    g_rsxKick = own_kick;
    s_own.callback = CALLBACK(own_callback);
    open_window();
    s_rsx.seq = g_rsxSeq;
    rings_out();
    cx_gx_zfreeze_forget(); /* the game before may have had it, this one does not have to */
    s_rsx.modes = modes();
    if (ps3_gx_share_start(b))
    {
        ps3_gxs_stop();
        return -5;
    }
    ps3_gx_share_leave(&s_rsx);

    b->door = ps3_gxs_ea(&s_door, sizeof(s_door), 4);
    b->ask = ps3_gxs_ea(&s_ask, sizeof(s_ask), 4);
    b->state = ps3_gxs_ea(&s_state, sizeof(s_state), 4);
    b->rsx = ps3_gxs_ea(&s_rsx, sizeof(s_rsx), 4);
    b->work = ps3_gxs_ea(&s_work, sizeof(s_work), 4);
    b->does = (u32)g_ps3GxsDoes;
    b->queue = ps3_gxs_ea(p->buf, p->size, 1);
    b->queueBytes = p->size;
    b->rd = ps3_gxs_ea((const void *)&p->rd, 4, 4);
    b->done = ps3_gxs_ea((const void *)&p->done, 4, 4);
    b->evWr = ps3_gxs_ea((const void *)&p->evWr, 4, 4);
    b->evSeq = ps3_gxs_ea(p->evSeq, sizeof(p->evSeq), 4);
    b->res = ps3_gxs_ea(p->res, sizeof(p->res), 4);
    b->stage = ps3_gxs_ea(s_stage, s_stageBytes, 1);
    b->stageBytes = s_stageBytes;
#ifdef PC
    b->ram = ps3_gxs_ea(ram, g_cxRamAlloc, 1);
    b->ram2 = b->ram;
#else
    b->ram = cx_window_twin(ram);
    b->ram2 = cx_window_twin(ram + CX_MEM2_BASE) - CX_MEM2_BASE;
#endif
    b->ramMask = g_cxRamMask;
    b->ramAlloc = g_cxRamAlloc;
    b->ramEnd1 = CX_RAM_SIZE;
    b->ramStart2 = CX_MEM2_BASE;
    b->ramEnd2 = g_cxWii ? CX_MEM2_BASE + CX_MEM2_SIZE : 0;
    b->wii = g_cxWii;
    b->ring = ps3_gxs_ea(s_ring, GXS_RING_BYTES, 4);
    b->ringOffset = s_ringOffset;
    for (k = 0; k < GXS_RINGS; k++) b->mem[k] = ps3_gxs_ea(ring(k)->mem, ring(k)->size, k == 1 ? 2 : 4);
    b->label = ps3_gxs_ea((const void *)ps3_rsx_label(), 16, 4);
    b->debug = (u32)g_ps3GxsDebug;
    b->start = p->rd;
    b->evStart = p->evWr;
    b->eventPort = GXS_EVENT_PORT;
    /* the SPE empties the places for the results 32 at a time, two of these steps ahead. Older ones may still be wanted */
    for (k = p->seq + 1; k != (p->seq + 1) / 32 * 32 + 64; k++) memset(&p->res[k % CX_GPU_PARSER_QUEUE], 0, sizeof(p->res[0]));
    s_door.wr = p->wr;
    s_over = 0;
    cx_sync();
    if (ps3_gxs_spe_start(ps3_gxs_ea(b, sizeof(*b), 4)))
    {
        ps3_gxs_stop();
        return -4;
    }
    s_running = 1;
    s_owner = s;
    p->sync = sync_wanted;
    /* for good: the SPE is told of every record. 2: and it never has to be asked whether it sleeps. It sleeps on the line of the door itself, so a store there cannot
     * be missed, and all that has to be true is that the record can be seen before the store (parser_publish() in core/hw/cx_gpu.cpp) */
    cx_store_release(&p->sleeping, 2);
    return 0;
}

void ps3_gxs_stop(void)
{
    if (!s_p) return;
    if (s_running)
    {
        u32 quiet = 0;
        s_door.quit = 1;
        cx_sync();
        while (!s_over && quiet < 4000) quiet = ps3_gxs_serve(1000) ? 0 : quiet + 1;
        if (!s_over) CX_ERROR("[gxs] the SPE does not answer any more");
        ps3_gxs_spe_stop(!s_over);
        s_running = 0;
    }
    s_p->sync = NULL;
    s_p->sleeping = 0;
    rings_in();
    g_rsxSeq = s_rsx.seq;
    open_window();
    ps3_rsx_forget();
    ps3_gx_forget(~0u);
    ps3_gx_share_enter(&s_rsx);
    ps3_gx_share_stop();
    if (s_library)
    {
        u32 offset = 0, i, *w;
        ps3_rsx_kick();
        /* the library's buffer goes on first, with something to do and PUT behind it: the RSX must not come to where PUT stands by a jump */
        g_rsx = s_library;
        g_rsxWrap = NULL;
        g_rsxKick = NULL;
        s_library = NULL;
        w = rsx_begin(16);
        gcmAddressToOffset(w, &offset);
        for (i = 0; i < 8; i++) *w++ = 0;
        rsx_end(w);
        ps3_rsx_fence();
        /* and now the place where the RSX waits leads there */
        cx_sync();
        *(volatile u32 *)(s_ring + s_rsx.mark) = GXS_JUMP | offset;
        cx_sync();
        ps3_rsx_finish();
    }
    s_p = NULL;
}
