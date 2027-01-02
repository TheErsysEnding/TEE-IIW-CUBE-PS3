// HarissaCube PS3 Port - libaudio 48kHz Stereo Output
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_audio.h"

#include <math.h>
#include <string.h>
#include <altivec.h>
#include <audio/audio.h>
#include <sys/thread.h>
#include <sys/event_queue.h>

#include "../../core/common/cx_endian.h"
#include "../../core/common/cx_log.h"
#include "ps3_clicks.h"

#define RING_FRAMES 16384u
#define RING_MASK   (RING_FRAMES - 1u)

static float              s_ring[RING_FRAMES * 2] __attribute__((aligned(16)));
static volatile u32       s_wr = 0;
static volatile u32       s_rd = 0;
static u32                s_portNum = 0;
static audioPortConfig    s_cfg;
static sys_event_queue_t  s_eq;
static sys_ipc_key_t      s_eqKey = 0;
static sys_ppu_thread_t   s_thr = 0;
static volatile int       s_running = 0;
static volatile float     s_volume = 1.0f;
static volatile int       s_fresh = 0;
static int                s_inited = 0;

/* ---- what is heard in the menu: up to four sounds at once */
enum { VOICES = 4 };
static volatile u32 s_asked, s_ask[VOICES];  /* so many of them have been asked for, and the last four: which (from bit 20 on), and how far it goes with each frame, 65536 a sample */
struct Clicks
{
    u32 begun;                               /* so many of them have begun */
    struct { const s16 *from; u32 at, end, step; } voice[VOICES];
};

void ps3_audio_click(int which, int percent)
{
    static const int UNEVEN[3] = { 0, 13, -10 }; /* in a thousand: nobody does it twice the same way */
    const u32 n = s_asked;
    s_ask[n % VOICES] = (u32)which << 20 | (u32)(32768 * percent / 100 * (1000 + UNEVEN[n % 3]) / 1000);
    __asm__ __volatile__("lwsync" : : : "memory");
    s_asked = n + 1;
}

static void clicks_mix(struct Clicks *c, float *dst, float volume)
{
    const u32 asked = s_asked;
    u32 v, i;
    __asm__ __volatile__("lwsync" : : : "memory");
    for (; c->begun != asked; c->begun++)
    {
        const u32 a = s_ask[c->begun % VOICES];
        c->voice[c->begun % VOICES].from = g_clicks[a >> 20].at;
        c->voice[c->begun % VOICES].at = 0;
        c->voice[c->begun % VOICES].end = (g_clicks[a >> 20].n - 1u) << 16;
        c->voice[c->begun % VOICES].step = a & 0xFFFFFu;
    }
    volume *= 1.0f / (32768.0f * 32768.0f);
    for (v = 0; v < VOICES; v++)
    {
        const s16 *const from = c->voice[v].from;
        u32 at = c->voice[v].at;
        for (i = 0; i < AUDIO_BLOCK_SAMPLES && at < c->voice[v].end; i++, at += c->voice[v].step)
        {
            const s16 *const p = from + (at >> 16);
            const float x = (float)(p[0] * 32768 + (p[1] - p[0]) * (int)(at >> 1 & 32767)) * volume;
            dst[i * 2u] += x;
            dst[i * 2u + 1u] += x;
        }
        c->voice[v].at = at;
    }
}

/* ---- what the PS3 fetches: a block of 256 frames every 5.33 ms ----
 * There are eight places for them in a row. As much as is in store is written there at once, up to AHEAD blocks: then nobody hears it when this thread is woken up late, for whatever reason. A block
 * for which there is not enough is only a stopgap, and made anew each time until it is fetched.
 * When a game does not keep up for a moment, nothing is in store. Then what was heard last is heard once more, again and again and quieter all the time, until there is enough: that is
 * noticed much less than a hole (the idea is from HarissaCube 0.2.1). It is a piece of BACK_LEAST to BACK_MOST frames, the one that fits best where it begins anew */
enum { AHEAD = 6, ENOUGH = 1024, PATIENCE = 6, BACK_LEAST = 2304, BACK_MOST = 5632, LOOK = 512, KNOWN = BACK_MOST + LOOK };
struct Out
{
    u32 rd;                 /* the frame of the ring that comes next */
    u32 known;              /* so many frames of this game have been heard, up to KNOWN */
    int dry;                /* there was not enough in store, nothing new is heard until there is */
    u32 waited;             /* so many blocks since then with something in store */
    float last[2];          /* what was heard last */
    struct { u32 end, back, at; float loud, step[2]; } echo; /* the piece: where its end is in the ring, how long it is, where we are; loud: 0 = silence; step: what is left of the difference where it began anew */
    struct Clicks clicks;
};
static struct Out s_heard;                                  /* before the block that is fetched next */
static struct { struct Out out; int final; } s_made[AHEAD]; /* after each of those that are written */
static u32 s_ready, s_next;                                 /* so many are written; the place of the first */
static volatile int s_dry = 1;                              /* that block is a stopgap */
static volatile int s_hush;                                 /* it stops on purpose: no piece again */
static volatile u32 s_from;                                 /* where the sound of this game begins in the ring: always at the start of a block, so none of them goes over the end of the ring */
static struct { volatile u32 blocks, late, latest, missed, stops, longer, least; } s_tell; /* for the log, see ps3_audio_tell() */

static const float *frame_at(u32 at) { return s_ring + (at & RING_MASK) * 2u; }

/* How far back the same was heard as right before end: the last LOOK frames are compared, first every fourth one, which is enough to find the place */
static u32 look_back(u32 end, u32 least, u32 most)
{
    enum { N = LOOK / 4, FINE = 128 };
    float m[(BACK_MOST + LOOK) / 4] __attribute__((aligned(16)));
    const u32 all = (most + LOOK) / 4;
    const float *const a = m + all - N;
    float best = 0;
    u32 i, k, back = least;
    for (i = 0; i < all; i++)
    {
        const float *p = frame_at(end - most - LOOK + 4u * i), *q = frame_at(end - most - LOOK + 4u * i + 2u); /* the end of the ring may lie between them */
        m[i] = p[0] + p[1] + p[2] + p[3] + q[0] + q[1] + q[2] + q[3];
    }
    for (i = least / 4; i <= most / 4; i++)
    {
        const float *const b = a - i;
        float x0 = 0, x1 = 0, x2 = 0, x3 = 0, y0 = 0, y1 = 0, y2 = 0, y3 = 0, like, sum;
        for (k = 0; k < N; k += 4)
        {
            x0 += a[k] * b[k], x1 += a[k + 1] * b[k + 1], x2 += a[k + 2] * b[k + 2], x3 += a[k + 3] * b[k + 3];
            y0 += b[k] * b[k], y1 += b[k + 1] * b[k + 1], y2 += b[k + 2] * b[k + 2], y3 += b[k + 3] * b[k + 3];
        }
        like = x0 + x1 + x2 + x3;
        sum = y0 + y1 + y2 + y3;
        if (like <= 0 || like * like <= best * sum) continue;
        best = like * like / sum;
        back = 4u * i;
    }
    for (k = 0, i = back, best = -1; k < 5; k++) /* and now as exactly as it can be: the ring is filled two frames at a time */
    {
        const u32 far = i + 2u * k - 4u;
        float off = 0;
        u32 j;
        if (far < least || far > most) continue;
        for (j = 0; j < FINE; j++)
        {
            const float *p = frame_at(end - FINE + j), *q = frame_at(end - FINE + j - far);
            const float d = p[0] + p[1] - q[0] - q[1];
            off += d * d;
        }
        if (best >= 0 && off >= best) continue;
        best = off;
        back = far;
    }
    return back;
}

static void echo_block(struct Out *o, float *dst, float volume)
{
    u32 i;
    for (i = 0; i < AUDIO_BLOCK_SAMPLES; i++)
    {
        const float *p;
        float v = volume * o->echo.loud;
        if (!o->echo.at)
        {
            p = frame_at(o->echo.end - o->echo.back - 1u);
            o->echo.step[0] = o->last[0] - p[0] * v;
            o->echo.step[1] = o->last[1] - p[1] * v;
        }
        p = frame_at(o->echo.end - o->echo.back + o->echo.at);
        o->echo.step[0] *= 0.97f;
        o->echo.step[1] *= 0.97f;
        dst[i * 2u + 0u] = o->last[0] = p[0] * v + o->echo.step[0];
        dst[i * 2u + 1u] = o->last[1] = p[1] * v + o->echo.step[1];
        if (++o->echo.at == o->echo.back) o->echo.at = 0;
        o->echo.loud *= o->echo.loud < 0.04f || s_hush ? 0.98f : 0.99986f; /* after 25 ms it is 0.84 of what it was */
    }
    if (o->echo.loud < 1e-4f) o->echo.loud = 0;
}

/* A block from the ring: whole blocks never go over its end. rises: from nothing to all of it within the first 64 frames */
static void block_out(float *dst, const float *src, float volume, int rises)
{
    u32 i;
#ifdef __ALTIVEC__
    if (!rises && !((uintptr_t)dst & 15u))
    {
        const vector float v = { volume, volume, volume, volume }, none = (vector float)vec_splat_u32(0);
        for (i = 0; i < AUDIO_BLOCK_SAMPLES * 2u; i += 8u)
        {
            vec_st(vec_madd(vec_ld(0, src + i), v, none), 0, dst + i);
            vec_st(vec_madd(vec_ld(16, src + i), v, none), 16, dst + i);
        }
        return;
    }
#endif
    for (i = 0; i < AUDIO_BLOCK_SAMPLES; i++)
    {
        const float v = rises && i < 64u ? volume * (float)(int)i * (1.0f / 64.0f) : volume;
        dst[i * 2u + 0u] = src[i * 2u + 0u] * v;
        dst[i * 2u + 1u] = src[i * 2u + 1u] * v;
    }
}

/* The next block, from what is in store up to wr. Gives back 0 if it is a stopgap. When nothing was left it goes on only when there is enough again: a few frames now and then would only
 * crackle. first: it is the one that is fetched next. Only then it is certain that a piece is needed, and worth the time to find one */
static int sound_block(struct Out *o, float *dst, u32 wr, float volume, int first)
{
    const float *const src = frame_at(o->rd);
    const u32 have = wr - o->rd;
    const int before = o->dry;
    u32 i;
    if (have < (o->dry && o->waited < PATIENCE ? (u32)ENOUGH : AUDIO_BLOCK_SAMPLES))
    {
        if (first && !o->dry && o->known == KNOWN && !s_hush)
        {
            o->echo.end = o->rd;
            o->echo.back = look_back(o->rd, BACK_LEAST, BACK_MOST);
            o->echo.at = 0;
            o->echo.loud = 1.0f;
        }
        if (o->echo.loud > 0) echo_block(o, dst, volume);
        else for (i = 0; i < AUDIO_BLOCK_SAMPLES; i++)
        {
            dst[i * 2u + 0u] = o->last[0] *= 0.97f;
            dst[i * 2u + 1u] = o->last[1] *= 0.97f;
        }
        for (i = 0; i < 2; i++)
            if (o->last[i] < 1e-6f && o->last[i] > -1e-6f) o->last[i] = 0;
        if (first && before && o->echo.loud <= 0 && have < AUDIO_BLOCK_SAMPLES) s_hush = 0; /* not before nothing is left. And not with the first of these blocks: it may be made anew */
        o->waited = have < AUDIO_BLOCK_SAMPLES ? 0 : o->waited + 1;
        o->dry = 1;
        return 0;
    }
    if (o->echo.loud > 0) /* from the old to the new */
    {
        echo_block(o, dst, volume);
        for (i = 0; i < AUDIO_BLOCK_SAMPLES * 2u; i++) dst[i] += (src[i] * volume - dst[i]) * ((float)(int)(i / 2u) * (1.0f / AUDIO_BLOCK_SAMPLES));
        o->echo.loud = 0;
    }
    else block_out(dst, src, volume, o->dry);
    if (o->known < KNOWN) o->known += AUDIO_BLOCK_SAMPLES;
    o->last[0] = dst[AUDIO_BLOCK_SAMPLES * 2u - 2u];
    o->last[1] = dst[AUDIO_BLOCK_SAMPLES * 2u - 1u];
    o->waited = 0;
    o->dry = 0;
    o->rd += AUDIO_BLOCK_SAMPLES;
    return 1;
}

#ifndef SOUND_CLOCK
static u64 sound_clock(void) { u64 t; do __asm__ __volatile__("mftb %0" : "=r"(t)); while (!(u32)t); return t; } /* with a lower half of 0 the upper one may still be the old one */
#define SOUND_CLOCK sound_clock()
#endif
enum { BLOCK_TICKS = 425600, LATEST = 1000 }; /* 79,800,000 in a second */

/* next: the place that the PS3 fetches next */
static void blocks_fill(u32 next)
{
    static u64 last;
    const u64 now = SOUND_CLOCK, since = (now - last) / BLOCK_TICKS;
    const u32 all = (u32)s_cfg.numBlocks, place = (next + all - s_next) % all;
    const u32 gone = since < all - 1u ? place : since < LATEST ? (u32)since : (u32)LATEST; /* once round, perhaps, and the place says nothing any longer: everything has been fetched, and is empty */
    const u32 used = gone < s_ready ? gone : s_ready;
    const float volume = s_volume;
    u32 wr = s_wr, k;
    last = now;
    __asm__ __volatile__("lwsync" : : : "memory"); /* what lies before wr is there, too */
    if (used)
    {
        if (gone > 1)
        {
            s_tell.late++;
            if (gone > s_tell.latest) s_tell.latest = gone;
            for (k = 1; k < gone; k++)
                if (k >= s_ready || (!s_made[k].final && !s_made[k - 1].out.dry)) s_tell.missed++;
        }
        s_heard = s_made[used - 1].out;
        for (k = used; k < s_ready; k++) s_made[k - used] = s_made[k];
    }
    s_ready -= used;
    s_next = next;
    if (s_fresh)
    {
        s_fresh = 0;
        __asm__ __volatile__("lwsync" : : : "memory");
        s_heard.rd = s_from;
        wr = s_wr; /* the one from above may be from the time before that */
        __asm__ __volatile__("lwsync" : : : "memory");
        s_heard.known = 0;
        s_heard.dry = 1;
        s_heard.waited = 0;
        s_heard.echo.loud = 0;
        s_hush = 0;
        s_ready = 0;
    }
    for (k = 0; k < s_ready && s_made[k].final; k++) {}
    for (; k < AHEAD; k++)
    {
        float *const dst = (float *)(uintptr_t)s_cfg.audioDataStart + (next + k) % all * AUDIO_BLOCK_SAMPLES * 2u;
        struct Out *const o = &s_made[k].out;
        *o = k ? s_made[k - 1].out : s_heard;
        s_made[k].final = sound_block(o, dst, wr, volume, !k);
        clicks_mix(&o->clicks, dst, volume);
    }
    s_ready = AHEAD;
    s_rd = s_made[0].out.rd;
    s_tell.blocks++;
    if (s_made[0].out.dry && !s_heard.dry) s_tell.stops++;
    if (!s_made[0].out.dry && wr - s_rd < s_tell.least) s_tell.least = wr - s_rd;
    s_dry = s_made[0].out.dry;
}

static void audio_thread(void *arg)
{
    sys_event_t ev;
    (void)arg;

    while (s_running)
    {
        if (sysEventQueueReceive(s_eq, &ev, 50000) != 0)
            continue;
        if (!s_running) break;

        /* The block that readIndex names is the next one to be fetched, a whole block's time after it has got there (measured: nobody touches it before that, and
         * the system's own functions write to it, too) */
        blocks_fill((u32)*(volatile u64 *)(uintptr_t)s_cfg.readIndex % (u32)s_cfg.numBlocks);
    }
    sysThreadExit(0);
}

/* As the ear hears it: half of it sounds half as loud */
void ps3_audio_volume(int percent) { s_volume = (float)(percent * percent) * 0.0001f; }

int ps3_audio_init(void)
{
    audioPortParam param;
    if (s_inited) return 0;

    if (audioInit() != 0) return -1;

    memset(&param, 0, sizeof(param));
    param.numChannels = AUDIO_PORT_2CH;
    param.numBlocks   = AUDIO_BLOCK_8;
    param.attrib      = AUDIO_PORT_INITLEVEL;
    param.level       = 1.0f;

    if (audioPortOpen(&param, &s_portNum) != 0)
    {
        audioQuit();
        return -2;
    }
    if (audioGetPortConfig(s_portNum, &s_cfg) != 0)
    {
        audioPortClose(s_portNum);
        audioQuit();
        return -3;
    }
    if (audioCreateNotifyEventQueue(&s_eq, &s_eqKey) != 0)
    {
        audioPortClose(s_portNum);
        audioQuit();
        return -4;
    }
    audioSetNotifyEventQueue(s_eqKey);
    sysEventQueueDrain(s_eq);
    audioPortStart(s_portNum);

    s_wr = s_rd = 0;
    ps3_audio_fresh();
    s_running = 1;
    sysThreadCreate(&s_thr, audio_thread, NULL, 900, 32768, THREAD_JOINABLE, (char *)"hc_audio");
    s_inited = 1;
    return 0;
}

void ps3_audio_shutdown(void)
{
    u64 ret = 0;
    if (!s_inited) return;
    s_running = 0;
    if (s_thr) sysThreadJoin(s_thr, &ret);
    audioPortStop(s_portNum);
    audioRemoveNotifyEventQueue(s_eqKey);
    audioPortClose(s_portNum);
    sysEventQueueDestroy(s_eq, 0);
    audioQuit();
    s_inited = 0;
}

/* ---- the game's 32000 or 48000 frames of sound in a second as the 48000 the PS3 takes ----
 * A low pass of 8 taps with 256 places between two frames of the input. And a little more or less comes out than that: whatever makes the picture go in step with
 * the screen, or lets the game run on behind a loading screen, would otherwise leave the sound farther and farther behind the picture. So what is in store finds
 * back to STORE frames by itself, with a pitch that is off by a few cents at most.
 * When a game is too slow for a while there is hardly anything left at last (LOW). Then a piece of PIECE_LEAST to PIECE_MOST frames is heard twice, before what is new: the sound takes as long as
 * the game does, but the tune stays what it is */
enum { TAPS = 8, PHASES = 256, KEPT = 16, CHUNK = 512, STORE = 1440, LOW = 640, PIECE_LEAST = 480, PIECE_MOST = 1440, JOINT = 240 };
static float s_in[(KEPT + CHUNK + 4) * 2] __attribute__((aligned(16)));
static float s_fir[PHASES * TAPS] __attribute__((aligned(16)));
static u32   s_left; /* so many frames in front of s_in[KEPT * 2] are from before */
static u64   s_at;   /* where the next frame of the output lies behind the first of them, 32.32 */
static float s_over; /* how much more than STORE there is, on average */
static u32   s_given; /* so many frames of this game have been in the ring, up to PIECE_MOST + LOOK */

static float bessel0(float x)
{
    float sum = 1.0f, part = 1.0f;
    u32 k;
    for (k = 1; k < 16; k++)
    {
        const float q = x * 0.5f / (float)(int)k;
        part *= q * q;
        sum += part;
    }
    return sum;
}

static void sound_reset(void)
{
    u32 p, k;
    for (p = 0; p < PHASES; p++)
    {
        float *h = s_fir + p * TAPS, sum = 0;
        for (k = 0; k < TAPS; k++)
        {
            const float t = (float)((int)k - 3) - (float)(int)p / (float)PHASES, u = 1.0f - t * t * (1.0f / 16.0f), a = t * 3.14159265f;
            h[k] = u <= 0 ? 0 : (t == 0 ? 1.0f : sinf(a) / a) * bessel0(5.0f * sqrtf(u));
            sum += h[k];
        }
        for (k = 0; k < TAPS; k++) h[k] /= sum;
    }
    memset(s_in, 0, sizeof(s_in));
    s_left = TAPS;
    s_at = 0;
    s_over = 0;
    s_given = 0;
}

/* how far it is from one frame of the output to the next one, in frames of the input, 32.32. have: what is in store now */
static u64 sound_step(u32 rate, u32 have)
{
    const u64 even = rate == 32000u ? 2863311531ull : 1ull << 32;
    float bend;
    s_over += ((float)((int)have - (int)STORE) - s_over) * 0.04f;
    bend = s_over * 8e-6f;
    if (bend > 0.004f) bend = 0.004f;
    if (bend < -0.008f) bend = -0.008f;
    return even + (s64)(bend * (float)(s64)even);
}

/* samples of the game, two numbers of 16 bits for each frame, behind what is left from before. n: a multiple of 4 */
static void sound_take(const u8 *p, u32 n)
{
    float *d = s_in + KEPT * 2;
#ifdef __ALTIVEC__
    const vector unsigned char turn = vec_lvsl(0, p);
    for (; n; n -= 4, p += 16, d += 8)
    {
        const vector signed short v = (vector signed short)vec_perm(vec_ld(0, p), vec_ld(15, p), turn);
        vec_st(vec_ctf(vec_unpackh(v), 15), 0, d);
        vec_st(vec_ctf(vec_unpackl(v), 15), 16, d);
    }
#else
    for (n *= 2; n; n--, p += 2) *d++ = (float)(s16)cx_load_be16(p) * (1.0f / 32768.0f);
#endif
}

/* two frames of the output */
static void sound_pair(const float *a, const float *f, const float *b, const float *g, float *d)
{
#ifdef __ALTIVEC__
    static const vector unsigned char front = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23 };
    static const vector unsigned char back = { 8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29, 30, 31 };
    const vector float none = (vector float)vec_splat_u32(0), f0 = vec_ld(0, f), f1 = vec_ld(16, f), g0 = vec_ld(0, g), g1 = vec_ld(16, g);
    const vector unsigned char s = vec_lvsl(0, a), t = vec_lvsl(0, b);
    const vector float a0 = vec_ld(0, a), a1 = vec_ld(16, a), a2 = vec_ld(32, a), a3 = vec_ld(48, a), a4 = vec_ld(64, a);
    const vector float b0 = vec_ld(0, b), b1 = vec_ld(16, b), b2 = vec_ld(32, b), b3 = vec_ld(48, b), b4 = vec_ld(64, b);
    vector float x = vec_madd(vec_perm(a0, a1, s), vec_mergeh(f0, f0), none), y = vec_madd(vec_perm(b0, b1, t), vec_mergeh(g0, g0), none);
    vector float z = vec_madd(vec_perm(a1, a2, s), vec_mergel(f0, f0), none), w = vec_madd(vec_perm(b1, b2, t), vec_mergel(g0, g0), none);
    x = vec_madd(vec_perm(a2, a3, s), vec_mergeh(f1, f1), x);
    y = vec_madd(vec_perm(b2, b3, t), vec_mergeh(g1, g1), y);
    z = vec_madd(vec_perm(a3, a4, s), vec_mergel(f1, f1), z);
    w = vec_madd(vec_perm(b3, b4, t), vec_mergel(g1, g1), w);
    x = vec_add(x, z);
    y = vec_add(y, w);
    vec_st(vec_add(vec_perm(x, y, front), vec_perm(x, y, back)), 0, d);
#else
    u32 k;
    d[0] = d[1] = d[2] = d[3] = 0;
    for (k = 0; k < TAPS; k++)
    {
        d[0] += a[2 * k] * f[k];
        d[1] += a[2 * k + 1] * f[k];
        d[2] += b[2 * k] * g[k];
        d[3] += b[2 * k + 1] * g[k];
    }
#endif
}

/* What lies in the ring from from to wr is new, and nobody else knows of it yet. A piece of what is before it comes once more in between. Gives back the new end */
static u32 sound_longer(u32 from, u32 wr)
{
    const u32 n = wr - from, back = look_back(from, PIECE_LEAST, PIECE_MOST), joint = n < JOINT ? n : (u32)JOINT;
    u32 i;
    for (i = n; i--;)
    {
        const float *p = frame_at(from + i);
        float *d = s_ring + ((from + back + i) & RING_MASK) * 2;
        d[0] = p[0];
        d[1] = p[1];
    }
    for (i = 0; i < back; i++) /* as if it went on, and from there to the piece. Behind the piece it goes on by itself */
    {
        const float *p = frame_at(from + i - back), *q = frame_at(from + back + i);
        const float old = i < joint ? ((float)(int)i + 0.5f) / (float)(int)joint : 1.0f;
        float *d = s_ring + ((from + i) & RING_MASK) * 2;
        d[0] = i < joint ? q[0] + (p[0] - q[0]) * old : p[0];
        d[1] = i < joint ? q[1] + (p[1] - q[1]) * old : p[1];
    }
    s_tell.longer++;
    return wr + back;
}

void ps3_audio_sink(void *user, const u8 *samples, u32 len, u32 rate)
{
    u32 frames = len / 16u * 4u, n;
    const u32 have = s_wr - s_rd;
    int low = have < LOW && !s_dry;
    u64 step;
    (void)user;
    if (!s_inited || !samples || !frames) return;
    step = sound_step(rate, have);
    for (; frames; frames -= n, samples += 4 * n)
    {
        const float *in = s_in + (KEPT - s_left) * 2;
        u32 wr = s_wr, room = RING_FRAMES - (wr - s_rd), last, at;
        u64 pos = s_at;
        n = frames < CHUNK ? frames : (u32)CHUNK;
        sound_take(samples, n);
        last = s_left + n - TAPS; /* from here on, or there would be some missing */
        for (; room >= 2u && (u32)((pos + step) >> 32) <= last; room -= 2u, wr += 2u, pos += 2 * step)
        {
            const u64 next = pos + step;
            sound_pair(in + (u32)(pos >> 32) * 2, s_fir + ((u32)pos >> 24) * TAPS, in + (u32)(next >> 32) * 2, s_fir + ((u32)next >> 24) * TAPS, s_ring + (wr & RING_MASK) * 2);
        }
        if (room < 2u) pos = (u64)last << 32; /* nobody listens */
        at = (u32)(pos >> 32);
        s_left = s_left + n - at;
        memmove(s_in + (KEPT - s_left) * 2, in + at * 2, s_left * 8);
        s_at = (u32)pos;
        if (low && s_given == PIECE_MOST + LOOK && wr != s_wr) wr = sound_longer(s_wr, wr);
        low = 0;
        s_given = s_given + (wr - s_wr) < PIECE_MOST + LOOK ? s_given + (wr - s_wr) : (u32)(PIECE_MOST + LOOK);
        __asm__ __volatile__("lwsync" : : : "memory");
        s_wr = wr;
    }
}

/* Another game begins: nothing of the one before is to be heard any more */
void ps3_audio_fresh(void)
{
    u32 wr = s_wr;
    for (; wr % AUDIO_BLOCK_SAMPLES; wr++) s_ring[(wr & RING_MASK) * 2u] = s_ring[(wr & RING_MASK) * 2u + 1u] = 0;
    s_wr = s_from = wr;
    sound_reset();
    memset(&s_tell, 0, sizeof(s_tell));
    s_tell.least = RING_FRAMES;
    __asm__ __volatile__("lwsync" : : : "memory");
    s_fresh = 1;
}

/* For the log: how the sound of the game was */
void ps3_audio_tell(void)
{
    if (!s_tell.blocks) return;
    CX_INFO("[ps3] sound: %u s; its thread came late %u times, by %u ms at most, and %u blocks were missing because of that; it stopped %u times, %u pieces were heard twice, at least %u ms were in store",
            s_tell.blocks * 2u / 375u, s_tell.late, s_tell.latest ? (s_tell.latest - 1u) * 16u / 3u : 0, s_tell.missed, s_tell.stops, s_tell.longer, s_tell.least / 48u);
}

/* The game stops for a while: what is left in store is heard, and that is it */
void ps3_audio_hush(void) { s_hush = 1; }
