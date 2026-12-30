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

/* ---- what the PS3 fetches: a block of 256 frames every 5.33 ms ---- */
enum { ENOUGH = 1024, PATIENCE = 6 };
static volatile int s_dry = 1; /* there was not enough in store, nothing is heard until there is */
static u32   s_waited;         /* so many blocks since then with something in store */
static float s_last[2];        /* what was heard last */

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

/* have: so many frames are in store from src on. Gives back how many of them were taken. When nothing is left, what was heard last fades away, and it goes on
 * when there is enough again: a few frames now and then would only crackle */
static u32 sound_block(float *dst, const float *src, u32 have, float volume)
{
    u32 i;
    if (have < (s_dry && s_waited < PATIENCE ? (u32)ENOUGH : AUDIO_BLOCK_SAMPLES))
    {
        for (i = 0; i < AUDIO_BLOCK_SAMPLES; i++)
        {
            dst[i * 2u + 0u] = s_last[0] *= 0.97f;
            dst[i * 2u + 1u] = s_last[1] *= 0.97f;
        }
        for (i = 0; i < 2; i++)
            if (s_last[i] < 1e-6f && s_last[i] > -1e-6f) s_last[i] = 0;
        s_waited = have < AUDIO_BLOCK_SAMPLES ? 0 : s_waited + 1;
        s_dry = 1;
        return 0;
    }
    block_out(dst, src, volume, s_dry);
    s_last[0] = dst[AUDIO_BLOCK_SAMPLES * 2u - 2u];
    s_last[1] = dst[AUDIO_BLOCK_SAMPLES * 2u - 1u];
    s_waited = 0;
    s_dry = 0;
    return AUDIO_BLOCK_SAMPLES;
}

static void audio_thread(void *arg)
{
    u32 block = 0;
    sys_event_t ev;
    (void)arg;

    while (s_running)
    {
        if (sysEventQueueReceive(s_eq, &ev, 50000) != 0)
            continue;
        if (!s_running) break;

        float *dst = (float *)(uintptr_t)s_cfg.audioDataStart + block * AUDIO_BLOCK_SAMPLES * 2u;
        u32 rd = s_rd;
        u32 wr = s_wr;
        const float volume = s_volume;
        if (s_fresh)
        {
            s_fresh = 0;
            s_rd = rd = wr;
        }
        {
            /* The block that readIndex names is the next one to be fetched, a whole block's time after it has got there (measured: nobody touches it before that, and
             * the system's own functions write to it, too). So what is written there is heard first. A thread that was woken up late goes on from where it should be */
            const u32 all = (u32)s_cfg.numBlocks, next = (u32)*(volatile u64 *)(uintptr_t)s_cfg.readIndex % all, ahead = (block + all - next) % all;
            if (ahead > 1u)
            {
                block = next;
                dst = (float *)(uintptr_t)s_cfg.audioDataStart + block * AUDIO_BLOCK_SAMPLES * 2u;
            }
        }
        s_rd = rd + sound_block(dst, s_ring + (rd & RING_MASK) * 2u, wr - rd, volume);
        block = (block + 1u) % (u32)s_cfg.numBlocks;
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
 * back to STORE frames by itself, with a pitch that is off by a few cents at most. Only when a game is too slow for a while and there is hardly anything left
 * (LOW) the sound gets slower with it, like a record under a finger: much better than one that stops ten times in a second */
enum { TAPS = 8, PHASES = 256, KEPT = 16, CHUNK = 512, STORE = 1440, LOW = 960 };
static float s_in[(KEPT + CHUNK + 4) * 2] __attribute__((aligned(16)));
static float s_fir[PHASES * TAPS] __attribute__((aligned(16)));
static u32   s_left; /* so many frames in front of s_in[KEPT * 2] are from before */
static u64   s_at;   /* where the next frame of the output lies behind the first of them, 32.32 */
static float s_over; /* how much more than STORE there is, on average */
static float s_near; /* what is in store, on average of the last few times */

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
    s_near = STORE;
}

/* how far it is from one frame of the output to the next one, in frames of the input, 32.32. have: what is in store now */
static u64 sound_step(u32 rate, u32 have)
{
    const u64 even = rate == 32000u ? 2863311531ull : 1ull << 32;
    float bend, less;
    s_over += ((float)((int)have - (int)STORE) - s_over) * 0.04f;
    if (s_dry) s_near = STORE;
    else s_near += ((float)(int)have - s_near) * 0.25f;
    bend = s_over * 8e-6f;
    if (bend > 0.004f) bend = 0.004f;
    if (bend < -0.008f) bend = -0.008f;
    less = ((float)LOW - s_near) * 3.5e-4f;
    if (less > 0) bend -= less < 0.12f ? less : 0.12f;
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

void ps3_audio_sink(void *user, const u8 *samples, u32 len, u32 rate)
{
    u32 frames = len / 16u * 4u, n;
    u64 step;
    (void)user;
    if (!s_inited || !samples || !frames) return;
    step = sound_step(rate, s_wr - s_rd);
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
        __asm__ volatile("" : : : "memory");
        s_wr = wr;
    }
}

/* Another game begins: nothing of the one before is to be heard any more */
void ps3_audio_fresh(void)
{
    sound_reset();
    s_fresh = 1;
}
