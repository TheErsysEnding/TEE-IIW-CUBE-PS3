// HarissaCube PS3 Port - The pictures of films (THP) on the SPEs
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_thp.h"
#include "ps3_spe.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../core/common/cx_atomic.h"
#include "../../core/common/cx_endian.h"
#include "../../core/common/cx_log.h"
#include "../../core/common/cx_mem.h"
#include "../../core/gx/cx_gx.h"
#include "../../core/hw/cx_hw.h"
#include "../../core/system/cx_hle_thp.h"

enum
{
    PLACES = 8,
    IN_GUESS = 384 * 1024,  /* so much of a picture is copied at least if nobody says how long it is, as thp_staged() does it */
    UNIT_MOST = 1485,       /* bytes of 16x16 pixels: 6 blocks of 27 bits for DC and 31 for each other coefficient */
    HEAD_MOST = 16 * 1024,  /* an SPE takes no longer heads; they have 400 bytes */
    TICKS_US = 80,          /* of the time base */
    NAP_US = 100            /* shorter ones are not worth it */
};

/* What the head of a picture says. Places are bytes from its start on */
struct Head
{
    u32 w, h, data;
    u32 quant[3];           /* the 64 quantisers of each colour, in zigzag order */
    u32 codes[4];           /* DC 0 and 1, AC 0 and 1: how many codes there are of every length, then their symbols. 0: not there */
    u32 which;              /* 4 bits for each colour: which codes for DC (1) and AC (2) */
    u32 restart;            /* the units of 16x16 pixels between two places where the reading can begin anew. 0: there are none */
};

struct Answer { s32 result; u32 used, ticks, unused; };

/* A picture on its way from the game to the drawing */
struct Place
{
    Answer answer __attribute__((aligned(128)));
    volatile u32 done;
    u32 ticket;             /* what done is going to be */
    volatile u32 busy;
    int handed;             /* an SPE has it */
    u8 *in, *out;           /* at multiples of 128 */
    u32 inRoom, outRoom;
    u32 shift, bytes;       /* the picture begins at in + shift, that many bytes of it are there */
    u32 w, h, start;
    u8 *to[3];
    const u8 *src, *srcEnd;
};
static Place s_place[PLACES] __attribute__((aligned(128)));
static volatile u32 s_copied __attribute__((aligned(16)));
static u32 s_copies;
Ps3ThpStats g_ps3ThpStats;

static u64 ea(const volatile void *p) { return cx_window_twin((const void *)p); }

static u32 ticks(void)
{
#if defined(__lv2ppu__)
    u64 t;
    do __asm__ __volatile__("mftb %0" : "=r"(t));
    while (!(u32)t);
    return (u32)t;
#else
    return 0;
#endif
}

static void count(Ps3ThpTime *t, u32 now)
{
    t->last = now;
    t->all += now;
    if (now > t->most) t->most = now;
}

/* The same yes or no as from decode_bytes() with dryRun, without making the tables */
static int read_head(const u8 *const start, const u8 *const end, Head *head)
{
    struct { u32 id, quant, dc, ac; } colour[3];
    const u8 *p = start;
    u32 quant[4] = { 0, 0, 0, 0 }, colours = 0, k, i;
    memset(head, 0, sizeof(*head));
    memset(colour, 0, sizeof(colour));
    if (end - p < 4 || p[0] != 0xFF || p[1] != 0xD8) return -1;
    for (p += 2;;)
    {
        const u8 *seg;
        u32 mark, len;
        if (end - p < 4) return -1;
        while (end - p >= 2 && p[0] == 0xFF && p[1] == 0xFF) p++;
        if (end - p < 2 || p[0] != 0xFF) return -1;
        mark = p[1];
        p += 2;
        if (mark == 0xD8) continue;
        if (end - p < 2) return -1;
        len = (u32)p[0] << 8 | p[1];
        if (len < 2 || (u32)(end - p) < len) return -1;
        seg = p + 2;
        p += len;
        len -= 2;
        if (mark == 0xDB)
        {
            for (k = 0; k + 65 <= len; k += 65)
            {
                if (seg[k] >> 4) return -1;
                quant[seg[k] & 3] = (u32)(seg + k + 1 - start);
            }
        }
        else if (mark == 0xC4)
        {
            u32 n;
            for (k = 0; k + 17 <= len; k += 17 + n)
            {
                u32 code = 0;
                for (n = i = 0; i < 16; i++) n += seg[k + 1 + i];
                if (seg[k] >> 4 > 1 || (seg[k] & 15) > 1 || k + 17 + n > len || n > 256) return -1;
                for (i = 1; i <= 16; i++, code <<= 1)
                {
                    code += seg[k + i];
                    if (code > 1u << i) return -1; /* there are not so many of this length */
                }
                head->codes[(seg[k] >> 4) * 2 + (seg[k] & 15)] = (u32)(seg + k + 1 - start);
            }
        }
        else if (mark == 0xC0)
        {
            if (len < 6 + 9 || seg[0] != 8 || seg[5] != 3) return -1;
            head->h = (u32)seg[1] << 8 | seg[2];
            head->w = (u32)seg[3] << 8 | seg[4];
            colours = 3;
            for (i = 0; i < 3; i++)
            {
                if (seg[7 + 3 * i] != (i ? 0x11 : 0x22)) return -1;
                colour[i].id = seg[6 + 3 * i];
                colour[i].quant = seg[8 + 3 * i] & 3;
            }
            if (!head->w || !head->h || ((head->w | head->h) & 15) || head->w > 1024 || head->h > 1024) return -1;
        }
        else if (mark == 0xDD)
        {
            if (len < 2) return -1;
            head->restart = (u32)seg[0] << 8 | seg[1];
        }
        else if (mark == 0xDA)
        {
            if (!colours || len < 1 + 6 || seg[0] != 3) return -1;
            for (i = 0; i < 3; i++)
            {
                for (k = 0; k < 3 && colour[k].id != seg[1 + 2 * i]; k++) {}
                if (k == 3) return -1;
                colour[k].dc = seg[2 + 2 * i] >> 4 & 1;
                colour[k].ac = seg[2 + 2 * i] & 1;
            }
            break;
        }
        else if (mark == 0xD9) return -1;
    }
    for (i = 0; i < 3; i++)
    {
        head->quant[i] = quant[colour[i].quant];
        head->which |= (colour[i].dc | colour[i].ac << 1) << (4 * i);
        if (!head->quant[i] || !head->codes[colour[i].dc] || !head->codes[2 + colour[i].ac]) return -1;
    }
    head->data = (u32)(p - start);
    return 0;
}

/*
 * The bytes of a picture, 0 if that is not known. In front of the pictures of a film stand their sizes: the last word is that of this one, or
 * that of its sound, and then it is the word before. It is believed if the picture ends there, with a mark and up to 31 zeros
 */
static u32 length_of(CxSystem *s, u32 file, const u8 *src, u32 left, const Head *head)
{
    const u32 data = head->data, most = data + head->w * head->h / 256 * UNIT_MOST + 32;
    u32 k;
    if (!cx_thp_ptr(s, file - 8, 8)) return 0;
    for (k = 4; k <= 8; k += 4)
    {
        const u32 n = cx_load_be32(src - k);
        u32 i = n;
        if (n < data + 2 || n > left || n > most) continue;
        while (i > data + 2 && n - i < 31 && !src[i - 1]) i--;
        if (src[i - 1] == 0xD9 && src[i - 2] == 0xFF) return n;
    }
    return 0;
}

/* to: at a multiple of 128; from: of 16; both have room up to the next one */
static void copy_in(u8 *to, const u8 *from, u32 bytes)
{
    typedef u8 V __attribute__((vector_size(16), may_alias));
    u32 n;
    for (n = 0; n < bytes; n += 128)
    {
        const V *p = (const V *)(from + n);
        V *q = (V *)(to + n);
        __builtin_prefetch(from + n + 1024);
        if (n + 128 > bytes)
        {
            for (; n < bytes; n += 16) *q++ = *p++;
            break;
        }
        {
            const V a = p[0], b = p[1], c = p[2], d = p[3], e = p[4], f = p[5], g = p[6], h = p[7];
            cx_zero_line128(q); /* nobody needs to read from memory what was there */
            q[0] = a, q[1] = b, q[2] = c, q[3] = d, q[4] = e, q[5] = f, q[6] = g, q[7] = h;
        }
    }
}

/* An SPE that has never answered may still have the old memory */
static int make_room(const Place *place, u8 **p, u32 *room, u32 bytes)
{
    if (*room >= bytes) return 1;
    if (place->done == place->ticket) free(*p);
    *room = (bytes + 0xFFFF) & ~0xFFFFu;
    *p = (u8 *)memalign(128, *room);
    if (!*p) *room = 0;
    return *p != NULL;
}

/* The game wants to have a picture decoded: takes what is needed for that and lets it go on */
static int take(CxSystem *s, u32 file, u32 ty, u32 tu, u32 tv)
{
    const u8 *const src = cx_thp_ptr(s, file, 4), *const end = cx_thp_end(s, file);
    const u32 t0 = ticks();
    Place *p = NULL;
    Head head;
    u8 *to[3];
    u32 k, n, bytes;
    if (!src || read_head(src, end, &head)) return -1;
    n = head.w * head.h;
    to[0] = cx_thp_ptr(s, ty, n);
    to[1] = cx_thp_ptr(s, tu, n / 4);
    to[2] = cx_thp_ptr(s, tv, n / 4);
    if (!to[0] || !to[1] || !to[2]) return -1;
    for (k = 0; k < PLACES && !p; k++)
        if (!cx_load_acquire(&s_place[k].busy)) p = &s_place[k];
    if (!p)
    {
        g_cxThpStats.syncs++;
        cx_gpu_ring_sync(s);
        p = &s_place[0];
    }

    bytes = length_of(s, file, src, (u32)(end - src), &head);
    if (bytes) bytes += 64; /* the C version reads a little ahead */
    else bytes = n * 3 / 2 > (u32)IN_GUESS ? n * 3 / 2 : (u32)IN_GUESS;
    if (bytes > (u32)(end - src)) bytes = (u32)(end - src);
    p->shift = (u32)(uintptr_t)src & 15;
    if (!make_room(p, &p->in, &p->inRoom, p->shift + bytes + 16) || !make_room(p, &p->out, &p->outRoom, n * 3 / 2)) return -1;
    copy_in(p->in, src - p->shift, p->shift + bytes);
    p->bytes = bytes;
    p->src = src;
    p->srcEnd = end;
    p->w = head.w;
    p->h = head.h;
    memcpy(p->to, to, sizeof(to));
    p->busy = 1;
    p->handed = ps3_spe_count() && head.data <= HEAD_MOST - 16 && !(((uintptr_t)to[0] | (uintptr_t)to[1] | (uintptr_t)to[2]) & 15);
    if (p->handed)
    {
        SpeJob *job = ps3_spe_job(SPE_RING_MAIN, SPE_JOB_THP);
        job->doneEa = ea(&p->done);
        job->doneValue = ++p->ticket;
        job->ea[0] = ea(p->in);
        job->ea[1] = ea(p->out);
        job->ea[2] = ea(&p->answer);
        job->arg[0] = p->shift + bytes;
        job->arg[1] = head.w << 16 | head.h;
        job->arg[2] = p->shift + head.data;
        for (k = 0; k < 3; k++) job->arg[3 + k] = p->shift + head.quant[k];
        for (k = 0; k < 4; k++) job->arg[6 + k] = head.codes[k] ? p->shift + head.codes[k] : 0;
        job->arg[10] = head.which;
        job->arg[11] = head.restart;
        p->start = ticks();
        ps3_spe_go(SPE_RING_MAIN);
    }
    g_cxThpStats.decodedPixels += n;
    cx_gpu_ring_special(s, CX_RING_THP, (u32)(p - s_place));
    g_ps3ThpStats.pictures++;
    count(&g_ps3ThpStats.take, ticks() - t0);
    return 0;
}

/* As cx_thp_worker_run(): if the copy was too short, the game may still have the whole of it. It can also have something else there by now */
static void by_hand(const Place *p)
{
    const u8 *const in = p->in + p->shift, *used = NULL;
    Head now;
    u32 w, h;
    g_ps3ThpStats.byHand++;
    cx_thp_decode_bytes(in, in + p->bytes, p->to[0], p->to[1], p->to[2], &w, &h, &used);
    if ((!used || used >= in + p->bytes) && p->srcEnd - p->src > (ptrdiff_t)p->bytes && !read_head(p->src, p->srcEnd, &now) && now.w == p->w && now.h == p->h)
        cx_thp_decode_bytes(p->src, p->srcEnd, p->to[0], p->to[1], p->to[2], &w, &h, NULL);
}

/*
 * The drawing is where the game had its picture. An SPE that waits for the end of the decoding copies it to the place the game wants it at: 700 KB would
 * push everything of the main thread out of the cache. This thread sleeps as long as it took the last time, it shares the core with the main one
 */
static void commit(u32 number)
{
    Place *const p = &s_place[number % PLACES];
    const u32 n = p->w * p->h, t0 = ticks();
    int there = 0;
    ps3_spe_sync(SPE_RING_DRAW); /* they may still be reading the picture that was there before */
    if (p->handed && (ps3_spe_count() > 1 || !ps3_spe_wait(&p->done, p->ticket))) /* only one: it cannot wait for itself */
    {
        SpeJob *job = ps3_spe_job(SPE_RING_DRAW, SPE_JOB_COPY);
        s32 left;
        job->doneEa = ea(&s_copied);
        job->doneValue = ++s_copies;
        job->ea[0] = ea(p->out);
        job->ea[1] = ea(p->to[0]);
        job->ea[2] = ea(p->to[1]);
        job->ea[3] = ea(p->to[2]);
        job->ea[4] = ea(&p->done);
        job->arg[0] = n;
        job->arg[1] = job->arg[2] = n / 4;
        job->arg[4] = p->ticket;
        ps3_spe_go(SPE_RING_DRAW);
        left = (s32)(p->start + g_ps3ThpStats.spe.last - ticks());
        if (left > NAP_US * TICKS_US && left <= 20000 * TICKS_US) usleep((u32)left / TICKS_US);
        if (!ps3_spe_wait(&s_copied, s_copies))
        {
            count(&g_ps3ThpStats.spe, p->answer.ticks);
            there = !p->answer.result && (p->answer.used <= p->shift + p->bytes || p->srcEnd - p->src <= (ptrdiff_t)p->bytes);
        }
    }
    if (!there) by_hand(p);
    g_cxTexWriteGen++;
    count(&g_ps3ThpStats.commit, ticks() - t0);
    cx_store_release(&p->busy, 0);
}

int ps3_thp_start(void)
{
    static const CxThpPort port = { take, commit };
    if (!ps3_spe_count()) return -1;
    memset(&g_ps3ThpStats, 0, sizeof(g_ps3ThpStats));
    g_cxThpPort = &port;
    CX_INFO("[thp] the SPEs decode the films");
    return 0;
}

void ps3_thp_stop(void)
{
    const Ps3ThpStats *const t = &g_ps3ThpStats;
    const u32 n = t->pictures ? t->pictures : 1;
    u32 k;
    g_cxThpPort = NULL;
    for (k = 0; k < PLACES; k++)
    {
        Place *p = &s_place[k];
        if (p->handed && ps3_spe_wait(&p->done, p->ticket)) continue;
        free(p->in);
        free(p->out);
    }
    memset((void *)s_place, 0, sizeof(s_place));
    CX_INFO("[thp] %u pictures, %u of them by the C version; us each (longest): main thread %u (%u), SPE %u (%u), drawing %u (%u)", t->pictures, t->byHand,
            (u32)(t->take.all / n / TICKS_US), t->take.most / TICKS_US, (u32)(t->spe.all / n / TICKS_US), t->spe.most / TICKS_US,
            (u32)(t->commit.all / n / TICKS_US), t->commit.most / TICKS_US);
}
