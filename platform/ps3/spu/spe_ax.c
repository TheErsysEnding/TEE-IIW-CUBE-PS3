// HarissaCube PS3 Port - the AX microcode (sound mixing of most games) on an SPE
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "spe.h"

/*
 * The same results as core/hw/cx_dsp_ax.cpp, bit for bit; what differs is how the guest's memory is reached, and the way there: the
 * voices of the newer Wii microcodes are fetched all at once (wii_voices), decoded eight at a time (eight_streams, eight_voices) and
 * mixed with eight samples at a time (hear). If there is anything special about a voice, it goes through the slower code for single ones
 * (wii_voice), and so do the older microcodes and the GameCube.
 *   ea[0] the guest's memory, ea[1] ARAM (GameCube), ea[2] the mixing buffers; Wii: ea[3] last main volume (u16),
 *   ea[4] last volumes of the three effects (u16), ea[5] position of the compressor (u32), ea[6] like ea[0] for the second part of the RAM;
 *   GameCube: only ea[5]
 *   arg: address and length (words) of the command list, checksum of the microcode, 1 for the Wii
 * The lists need the results of the one before them, so a job waits until the u32 at doneEa is one less than its own value.
 */

enum
{
    MAX_BUFS = 12, WII_FRAME = 96, GC_FRAME = 160,

    /* words of a voice (parameter block), Wii */
    W_NEXT = 0, W_SRC_TYPE = 4, W_MIX_CONTROL = 6, W_RUNNING = 8, W_IS_STREAM = 9, W_MIXER = 10, W_DPOP = 41, W_UPDATE_COUNTS = 53,
    W_UPDATES = 56, W_VOL = 58, W_LOOPING = 60, W_FORMAT = 61, W_LOOP = 62, W_END = 64, W_CUR = 66, W_COEFS = 68, W_GAIN = 84,
    W_PRED_SCALE = 85, W_YN1 = 86, W_YN2 = 87, W_RATIO = 88, W_FRAC = 90, W_LAST = 91, W_LOOP_PRED_SCALE = 95, W_LOOP_YN1 = 96,
    W_LOOP_YN2 = 97, W_LPF = 98, W_BIQUAD = 102, W_WORDS = 155,

    /* GameCube */
    G_NEXT = 0, G_SRC_TYPE = 4, G_MIX_CONTROL = 6, G_RUNNING = 7, G_IS_STREAM = 8, G_MIXER = 9, G_UPDATE_COUNTS = 34, G_UPDATES = 39,
    G_DPOP = 41, G_VOL = 50, G_LOOPING = 55, G_FORMAT = 56, G_LOOP = 57, G_END = 59, G_CUR = 61, G_COEFS = 63, G_GAIN = 79,
    G_PRED_SCALE = 80, G_YN1 = 81, G_YN2 = 82, G_RATIO = 83, G_FRAC = 85, G_LAST = 86, G_LOOP_PRED_SCALE = 90, G_LOOP_YN1 = 91,
    G_LOOP_YN2 = 92, G_LPF = 93, G_LOOP_COUNTER = 97, G_WORDS = 122
};

#define OLD_GC_AX 0x4E8A8B21u

typedef struct Layout
{
    s16 srcType, running, isStream, looping, format, loop, end, cur, coefs, gain, predScale, yn1, yn2, ratio, frac, last;
    s16 loopPredScale, loopYn1, loopYn2, loopCounter;
} Layout;

static const Layout s_wiiLayout = { W_SRC_TYPE, W_RUNNING, W_IS_STREAM, W_LOOPING, W_FORMAT, W_LOOP, W_END, W_CUR, W_COEFS, W_GAIN,
                                    W_PRED_SCALE, W_YN1, W_YN2, W_RATIO, W_FRAC, W_LAST, W_LOOP_PRED_SCALE, W_LOOP_YN1, W_LOOP_YN2, -1 };
static const Layout s_gcLayout = { G_SRC_TYPE, G_RUNNING, G_IS_STREAM, G_LOOPING, G_FORMAT, G_LOOP, G_END, G_CUR, G_COEFS, G_GAIN,
                                   G_PRED_SCALE, G_YN1, G_YN2, G_RATIO, G_FRAC, G_LAST, G_LOOP_PRED_SCALE, G_LOOP_YN1, G_LOOP_YN2,
                                   G_LOOP_COUNTER };

static u64 s_ram, s_ram2, s_aram; /* s_ram2: for the second part of the RAM of a Wii */
static u32 s_mask, s_crc;
static int s_wii, s_frame;

static s32 s_buf[9 * GC_FRAME] ALIGNED(128); /* the Wii needs less: 12 * 96 */
static u8 s_raw[9 * GC_FRAME * 4 + 32] ALIGNED(128);
static u8 s_io[4 * GC_FRAME * 3 + 160] ALIGNED(128); /* what comes from the guest's memory */
static u8 s_voiceIo[W_WORDS * 2 + 160] ALIGNED(128);
static s32 s_in[GC_FRAME * 3] ALIGNED(16);
static u16 s_list[1024] ALIGNED(16);
static u16 s_voice[160] ALIGNED(16);

static u32 hilo(const u16 *w) { return ((u32)w[0] << 16) | w[1]; }
static s32 *bus(u32 i) { return s_buf + i * s_frame; }

static int wii_ok(u32 a)
{
    a &= 0x1FFFFFFFu;
    return a < 0x01800000u || (a >= 0x10000000u && a < 0x14000000u);
}

/* A whole range. The core looks at the byte behind it, too */
static int range_ok(u32 a, u32 bytes)
{
    if (s_wii) return wii_ok(a) && wii_ok(a + bytes);
    return (a & s_mask) + bytes <= s_mask + 1;
}

static u64 ram_at(u32 a)
{
    a &= s_mask;
    return (a < 0x10000000u ? s_ram : s_ram2) + a;
}

/* Nobody waits for what goes out, until something is read from memory again or the place where it comes from is needed */
static u32 s_out; /* 1 for a DMA on its way, OUT_MIX for one out of a buffer that the output uses again */
enum { OUT_MIX = 2 };

static void settle(void)
{
    if (s_out) spe_wait(TAG_OUT);
    s_out = 0;
}

static void put_later(const void *from, u32 a, u32 bytes)
{
    const u8 *p = (const u8 *)from;
    u64 ea = ram_at(a);
    if (((u32)p ^ a) & 15) /* it has to be shifted */
    {
        settle();
        spe_put(from, ea, bytes);
        return;
    }
    s_out |= 1;
    while (bytes)
    {
        u32 off = (u32)ea & 15, n = !off && bytes >= 16 ? bytes & ~15u : off ? off & -off : 8;
        while (n > bytes) n >>= 1;
        mfc_putf((void *)p, ea, n, TAG_OUT, 0, 0); /* after those before it */
        p += n;
        ea += n;
        bytes -= n;
    }
}

/* What the commands in front of the voices read is fetched at once: by then the list has not written anything */
enum { EARLY = 3, TAG_EARLY = 6 };
static struct { u32 a, bytes; u8 *at; } s_early[EARLY];
static u8 s_earlyIo[EARLY][2 * 4 * WII_FRAME + 128] ALIGNED(128);

static void fetch_early(u32 k, u32 a, u32 bytes)
{
    u32 off = a & 15;
    if (!range_ok(a, bytes)) return;
    mfc_get(s_earlyIo[k], ram_at(a) - off, (off + bytes + 15) & ~15u, TAG_EARLY, 0, 0);
    s_early[k].a = a;
    s_early[k].bytes = bytes;
    s_early[k].at = s_earlyIo[k] + off;
}

static u8 *fetch(u32 a, u32 bytes)
{
    u32 k;
    for (k = 0; k < EARLY; k++)
        if (s_early[k].bytes == bytes && s_early[k].a == a)
        {
            s_early[k].bytes = 0;
            spe_wait(TAG_EARLY);
            return s_early[k].at;
        }
    settle();
    return spe_get(s_io, ram_at(a), bytes, TAG_IN);
}

/* Words of the list or of a voice: nothing but zeros if they are not in memory */
static void get_words(u16 *out, u32 a, u32 n)
{
    settle();
    if (!range_ok(a, 2 * n)) memset(out, 0, 2 * n);
    else memcpy(out, fetch(a, 2 * n), 2 * n);
}

/* Samples of 32 bits. The Wii's microcode looks at every one of them on its own */
static void get_samples(s32 *out, u32 a, u32 n)
{
    u32 i;
    settle();
    if (range_ok(a, 4 * n)) memcpy(out, fetch(a, 4 * n), 4 * n);
    else
        for (i = 0; i < n; i++)
        {
            u32 at = a + 4 * i;
            if (s_wii && !wii_ok(at)) out[i] = 0;
            else memcpy(out + i, fetch(at, 4), 4);
        }
}

/* The same, only to look at them */
static const s32 *samples_at(u32 a, u32 n)
{
    if (!(a & 15) && range_ok(a, 4 * n)) return (const s32 *)fetch(a, 4 * n);
    get_samples(s_in, a, n);
    return s_in;
}

static void put_samples(const s32 *in, u32 a, u32 n)
{
    if (range_ok(a, 4 * n)) put_later(in, a, 4 * n);
}

/* --- the samples of one voice, whatever its format is and wherever it ends --- */

static u8 s_win[256] ALIGNED(128); /* two lines of the memory with the samples */
static u32 s_winAt;
enum { NO_WINDOW = 0xC0000000u }; /* no voice gets there: bit 30 of its position is always cleared */

static __attribute__((noinline)) u32 window(u32 a)
{
    u32 k;
    a &= ~127u;
    for (k = 0; k < 2; k++)
    {
        u32 line = a + 128 * k;
        if (!s_wii) mfc_get(s_win + 128 * k, s_aram + (line & 0xFFFFFFu), 128, TAG_IN, 0, 0);
        else if (wii_ok(line)) mfc_get(s_win + 128 * k, ram_at(line), 128, TAG_IN, 0, 0);
        else memset(s_win + 128 * k, 0, 128);
    }
    spe_wait(TAG_IN);
    return a;
}

static inline s32 clamp16(s32 v)
{
    v = v > 0x7FFF ? 0x7FFF : v;
    return v < -0x8000 ? -0x8000 : v;
}

static inline vec_int4 clamp16x4(vec_int4 v)
{
    v = spu_sel(v, spu_splats(0x7FFF), spu_cmpgt(v, 0x7FFF));
    return spu_sel(v, spu_splats(-0x8000), spu_cmpgt(spu_splats(-0x8000), v));
}

typedef struct Voice
{
    u32 start, end, cur, ps, win;
    s16 c1, c2, yn1, yn2, gain;
    u32 size, adpcm, shift, still; /* what the format says */
    int stopped;
} Voice;

#define INLINE static inline __attribute__((always_inline))
#define NOINLINE static __attribute__((noinline))

static u32 sample_byte(Voice *v, u32 a)
{
    if (a - v->win >= sizeof(s_win)) v->win = window(a);
    return s_win[a - v->win];
}

static void set_ps(Voice *v, const u16 *coefs, u32 ps)
{
    v->ps = ps;
    v->c1 = (s16)coefs[(ps >> 3) & 14];
    v->c2 = (s16)coefs[((ps >> 3) & 14) + 1];
}

/* cur is the place behind the sample that was the last one: is there a header, or was it the end? */
NOINLINE void passed(Voice *v, u16 *pb, const Layout *L, u32 cur)
{
    u32 last = v->end + 1;
    if (v->adpcm && (cur & 15) < 2)
    {
        if ((v->end & 15) == 0 && cur == v->end) cur = v->start + 1;
        else if ((v->end & 15) == 1 && cur == v->end - 1) cur = v->start;
        else if ((cur & 15) == 0)
        {
            set_ps(v, pb + L->coefs, sample_byte(v, cur >> 1));
            cur += 2;
            last += 2;
        }
    }
    if (cur == last)
    {
        cur = v->start;
        if (!pb[L->looping])
        {
            v->stopped = 1;
            pb[L->running] = 0;
        }
        else
        {
            set_ps(v, pb + L->coefs, pb[L->loopPredScale] & 0x7F);
            if (pb[L->isStream] != 1)
            {
                v->yn1 = (s16)pb[L->loopYn1];
                v->yn2 = (s16)pb[L->loopYn2];
            }
            else if (L->loopCounter >= 0)
                pb[L->loopCounter]++;
        }
    }
    v->cur = cur & 0xBFFFFFFFu;
}

NOINLINE s32 next_sample(Voice *v, u16 *pb, const Layout *L)
{
    u32 cur = v->cur;
    s32 raw = 0, val;
    if (v->stopped) return 0;
    if (v->size == 0) raw = sample_byte(v, cur >> 1) >> ((~cur & 1) << 2) & 15;
    else if (v->size == 1) raw = sample_byte(v, cur);
    else if (v->size == 2)
    {
        raw = (s32)(sample_byte(v, cur * 2) << 8);
        raw = (s16)(raw | (s32)sample_byte(v, cur * 2 + 1));
    }
    if (v->adpcm)
    {
        raw = ((raw & 15) ^ 8) - 8;
        val = clamp16((raw << (v->ps & 15)) + ((0x400 + v->c1 * v->yn1 + v->c2 * v->yn2) >> 11));
        cur++;
    }
    else
    {
        val = (s16)((v->gain * (s16)raw >> v->shift) + (v->c1 * v->yn1 >> v->shift) + (v->c2 * v->yn2 >> v->shift));
        cur += v->still;
    }
    v->yn2 = v->yn1;
    v->yn1 = (s16)val;
    passed(v, pb, L, cur);
    return val;
}

/*
 * What comes out of a voice lies between two neighbours of its samples. So every sample has a row of 16 bytes with a word for each of
 * four voices, and in the word there are the sample and the one after it. Here one voice has all four words
 */
enum { MAX_VOICES = 96, MAX_FRAMES = 96, ROWS = 4 + 14 * MAX_FRAMES, MOST_RATIO = 0x1B0000, MOST_RATIO_FAST = 0xDD000 };

/*
 * With few frames there is a faster way: the samples of a voice one after the other, 16 bits each and 0x8000 more than they are. Eight neighbours
 * lie in two quadwords next to each other, and a shuffle takes a byte by the lower five bits of its address if the quadword with the even number
 * comes first. So every quadword is there twice: even[k] and odd[k] are the even one and the odd one of the quadwords k and k + 1
 */
enum { STREAM_FRAMES = 17, STREAM_RATIO = 0x25555 };
typedef struct Stream { vec_uchar16 even[32], odd[32]; } Stream;

typedef struct ALIGNED(16) Fast
{
    vec_ushort8 *pb;   /* the voice in the local store */
    const u8 *in;      /* its first frame */
    u32 skip;          /* 16 for each sample of that frame that is over already */
    u32 sum;           /* its position between two samples, plus all the steps: new samples and the new position */
    u32 link;          /* the next voice with as many frames */
    u32 ratio, cur;    /* cur: where it is in the memory afterwards */
    u32 full;          /* frames that are over by then */
} Fast;

/* What the voices need while they are mixed */
typedef struct Room
{
    u8 pb[33 * 1024] ALIGNED(128);   /* voices */
    u8 in[15 * 1024];                /* their samples */
    union
    {
        vec_ushort8 row[2][ROWS];    /* the same for eight of them, ADPCM no more */
        struct { vec_uchar16 unused[8]; Stream stream[8]; } s;
    } u;
    Fast fast[MAX_VOICES];
} Room;
#define s_room ((Room *)g_speRoom)
typedef char RoomFits[sizeof(Room) <= sizeof(g_speRoom) ? 1 : -1];

static const vec_uchar16 s_pair = { 2, 3, 18, 19, 2, 3, 18, 19, 2, 3, 18, 19, 2, 3, 18, 19 };

/* n samples; last is the one before them, and the first row gets that one and the first sample */
static void decode(Voice *v, u16 *pb, const Layout *L, vec_ushort8 *row, vec_ushort8 last, u32 n)
{
    while (n)
    {
        u32 k = v->cur & 15, m, i, a;
        if (v->size == 0 && v->adpcm && k >= 2 && !v->stopped) /* the rest of a frame of 14 samples */
        {
            static const vec_uchar16 spread[4] = { { 0, 128, 128, 128, 0, 128, 128, 128, 1, 128, 128, 128, 1, 128, 128, 128 },
                                                   { 2, 128, 128, 128, 2, 128, 128, 128, 3, 128, 128, 128, 3, 128, 128, 128 },
                                                   { 4, 128, 128, 128, 4, 128, 128, 128, 5, 128, 128, 128, 5, 128, 128, 128 },
                                                   { 6, 128, 128, 128, 6, 128, 128, 128, 7, 128, 128, 128, 7, 128, 128, 128 } };
            static const vec_uint4 left = { 0, 4, 0, 4 };
            const vec_int4 half = spu_splats(0x400);
            vec_short8 c1 = spu_splats(v->c1), c2 = spu_splats(v->c2);
            vec_int4 e[4], y1 = spu_splats((s32)v->yn1), y2 = spu_splats((s32)v->yn2);
            vec_uchar16 q;
            m = 16 - k < n ? 16 - k : n;
            if (v->end - v->cur < m) m = v->end - v->cur + 1;
            a = v->cur >> 1 & ~7u;
            if (a - v->win >= sizeof(s_win)) v->win = window(a);
            q = *(const vec_uchar16 *)(s_win + (a - v->win));
            q = spu_rlqwbyte(q, a);
            for (i = 0; i < 4; i++)
                e[i] = spu_rlmaska((vec_int4)spu_and(spu_sl((vec_uint4)spu_shuffle(q, q, spread[i]), left), 0xF0000000u), (s32)(v->ps & 15) - 28);
            for (i = k; i < k + m; i++)
            {
                vec_int4 x = spu_rlqwbyte(e[i >> 2], 4 * i);
                x = spu_add(x, spu_rlmaska(spu_madd(c1, (vec_short8)y1, spu_madd(c2, (vec_short8)y2, half)), -11));
                y2 = y1;
                y1 = clamp16x4(x);
                *row++ = spu_shuffle(last, (vec_ushort8)y1, s_pair);
                last = (vec_ushort8)y1;
            }
            v->yn1 = (s16)spu_extract(y1, 0);
            v->yn2 = (s16)spu_extract(y2, 0);
            passed(v, pb, L, v->cur + m);
            n -= m;
        }
        else if (v->size == 2 && !v->adpcm && !(v->c1 | v->c2) && !v->stopped) /* 16 bits, and nothing depends on the one before */
        {
            a = v->cur * 2;
            if (a - v->win >= sizeof(s_win)) v->win = window(a);
            m = (sizeof(s_win) - (a - v->win)) / 2;
            if (m > n) m = n;
            if (m > 0x40000000 - (v->cur & 0x3FFFFFFF)) m = 0x40000000 - (v->cur & 0x3FFFFFFF); /* there it goes on at 0 */
            if (!v->still) m = 1;
            if (v->end - v->cur < m) m = v->end - v->cur + 1;
            for (i = 0; i < m; i++)
            {
                s16 val = (s16)(v->gain * *(const s16 *)(s_win + (a - v->win) + 2 * i) >> v->shift);
                v->yn2 = v->yn1;
                v->yn1 = val;
                *row++ = spu_shuffle(last, (vec_ushort8)spu_promote(val, 1), s_pair);
                last = (vec_ushort8)spu_promote(val, 1);
            }
            passed(v, pb, L, v->cur + (v->still ? m : 0));
            n -= m;
        }
        else
        {
            vec_ushort8 x = spu_promote((u16)next_sample(v, pb, L), 1);
            *row++ = spu_shuffle(last, x, s_pair);
            last = x;
            n--;
        }
    }
}

/* Of two rows (each of two) the word of one voice */
static const vec_uchar16 s_two[4] = { { 0, 1, 2, 3, 16, 17, 18, 19, 0, 1, 2, 3, 16, 17, 18, 19 },
                                      { 4, 5, 6, 7, 20, 21, 22, 23, 4, 5, 6, 7, 20, 21, 22, 23 },
                                      { 8, 9, 10, 11, 24, 25, 26, 27, 8, 9, 10, 11, 24, 25, 26, 27 },
                                      { 12, 13, 14, 15, 28, 29, 30, 31, 12, 13, 14, 15, 28, 29, 30, 31 } };

/*
 * What a voice sounds like at 32 kHz, without a volume, n eights. With r0, r1 the neighbours and f the place between them:
 * r0 * 65536 + (r1 - r0) * f.
 * The products have no signs, so both samples get 0x8000 more, and the difference stays the same.
 * Three steps, each one works for another eight samples, so that nobody waits for a result: addresses, products, sound
 */
NOINLINE void plain_sound(const vec_uint4 *row, u32 lane, u32 pos, u32 ratio, s32 *out, u32 count)
{
    static const vec_uchar16 halves = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23 };
    static const vec_uchar16 low = { 2, 3, 2, 3, 6, 7, 6, 7, 10, 11, 10, 11, 14, 15, 14, 15 };
    static const vec_uint4 once = { ~0u, 0, ~0u, 0 }, twice = { 0, ~0u, ~0u, 0 }, four = { 0, 0, 0, ~0u };
    const vec_ushort8 bias = spu_splats((u16)0x8000);
    const vec_uint4 high = spu_splats(0xFFFF0000u);
    const vec_uchar16 two = s_two[lane];
    vec_uint4 r = spu_splats(ratio), r4 = spu_sl(r, 2), r8 = spu_sl(r, 3);
    vec_uint4 p0 = spu_add(spu_add(spu_splats(pos), spu_and(r, once)), spu_add(spu_and(spu_sl(r, 1), twice), spu_and(r4, four)));
    vec_uint4 p1 = spu_add(p0, r4), a0, b0, c0, d0, a1, b1, c1, d1, t0, t1;
    vec_ushort8 f0, f1;
    vec_int4 *x = (vec_int4 *)out;
    u32 n = count / 8;
#define ROW(a) (*(const vec_uint4 *)((const u8 *)row + (a)))
#define ADDRESSES(k)                                                                                                    \
    do {                                                                                                                \
        vec_uint4 at_ = spu_rlmask(p##k, -12); /* 16 bytes for a whole sample; the lower bits do not matter to a load */ \
        f##k = (vec_ushort8)spu_shuffle(p##k, p##k, low);                                                               \
        a##k = ROW(spu_extract(at_, 0)), b##k = ROW(spu_extract(at_, 1));                                               \
        c##k = ROW(spu_extract(at_, 2)), d##k = ROW(spu_extract(at_, 3));                                               \
        p##k = spu_add(p##k, r8);                                                                                       \
    } while (0)
#define PRODUCTS(k)                                                                                                     \
    do {                                                                                                                \
        vec_uint4 w_ = spu_shuffle(spu_shuffle(a##k, b##k, two), spu_shuffle(c##k, d##k, two), halves);                 \
        vec_ushort8 u_ = spu_xor((vec_ushort8)w_, bias);                                                                \
        t##k = spu_sub(spu_add(spu_and(w_, high), spu_mulo(u_, f##k)), spu_mule(u_, f##k));                             \
    } while (0)
    ADDRESSES(0);
    ADDRESSES(1);
    PRODUCTS(0);
    PRODUCTS(1);
    ADDRESSES(0);
    ADDRESSES(1);
    do
    {
        x[0] = spu_rlmaska((vec_int4)t0, -16);
        x[1] = spu_rlmaska((vec_int4)t1, -16);
        x += 2;
        PRODUCTS(0);
        PRODUCTS(1);
        ADDRESSES(0);
        ADDRESSES(1);
    } while (--n);
#undef ROW
#undef ADDRESSES
#undef PRODUCTS
}

static void voice_samples(u16 *pb, const Layout *L, s32 *out, u32 count)
{
    vec_uint4 *row = (vec_uint4 *)s_room->u.row[0];
    Voice v;
    u32 pos = pb[L->frac], ratio = hilo(pb + L->ratio), format = pb[L->format], gain = (format >> 4) & 3, i, n, near = pb[L->srcType] == 2;
    v.start = hilo(pb + L->loop) & 0x3FFFFFFF;
    v.end = hilo(pb + L->end) & 0x3FFFFFFF;
    v.cur = hilo(pb + L->cur) & 0xBFFFFFFF;
    v.win = s_winAt;
    v.yn1 = (s16)pb[L->yn1];
    v.yn2 = (s16)pb[L->yn2];
    v.gain = (s16)pb[L->gain];
    v.size = format & 3;
    v.adpcm = (format & 12) == 0;
    v.shift = gain == 0 ? 11 : gain == 2 ? 16 : 0;
    v.still = ((format >> 2) & 3) != 1;
    v.stopped = 0;
    set_ps(&v, pb + L->coefs, pb[L->predScale] & 0x7F);
    if (near || ratio <= MOST_RATIO)
    {
        vec_ushort8 h[4], *r = (vec_ushort8 *)row;
        for (i = 0; i < 4; i++) h[i] = spu_promote(pb[L->last + i], 1);
        for (i = 0; i < 3; i++) r[i] = spu_shuffle(h[i], h[i + 1], s_pair);
        /* without interpolation: as if every sample was one further, and those that are new come at once and not after the four old ones */
        n = near ? count : (pos + count * ratio) >> 16;
        decode(&v, pb, L, r + 3, h[3], n);
        if (near) r[n + 3] = spu_shuffle(r[n + 2], r[n + 2], s_pair), plain_sound(row + 3, 0, 0, 0x10000, out, count);
        else plain_sound(row, 0, pos, ratio, out, count), pos += count * ratio;
        for (i = 0; i < 2; i++) pb[L->last + 2 * i] = spu_extract(r[n + 2 * i], 0), pb[L->last + 2 * i + 1] = spu_extract(r[n + 2 * i], 1);
    }
    else /* most samples do not matter, but each one depends on the one before it */
    {
        s16 r0 = (s16)pb[L->last], r1 = (s16)pb[L->last + 1], r2 = (s16)pb[L->last + 2], r3 = (s16)pb[L->last + 3];
        for (i = 0; i < count; i++)
        {
            s32 frac;
            pos += ratio;
            while (pos >= 0x10000)
            {
                r0 = r1, r1 = r2, r2 = r3;
                r3 = (s16)next_sample(&v, pb, L);
                pos -= 0x10000;
            }
            /* r0 * (0x10000 - frac) + r1 * frac, with frac as a number of 16 bits with a sign */
            frac = (s16)pos;
            out[i] = (s16)(((r0 << 16) - r0 * (s16)frac + r1 * (s16)frac + (frac < 0 ? (r1 - r0) << 16 : 0)) >> 16);
        }
        pb[L->last] = (u16)r0, pb[L->last + 1] = (u16)r1, pb[L->last + 2] = (u16)r2, pb[L->last + 3] = (u16)r3;
    }
    s_winAt = v.win;
    pb[L->frac] = (u16)pos;
    pb[L->cur] = (u16)(v.cur >> 16), pb[L->cur + 1] = (u16)v.cur;
    pb[L->yn1] = (u16)v.yn1;
    pb[L->yn2] = (u16)v.yn2;
    pb[L->predScale] = (u16)v.ps;
}

/* --- eight voices next to each other --- */

/*
 * Nearly every voice of a game is ADPCM and goes on inside of its samples, without an end or a loop. Eight of those run through the same
 * code at once: every sample depends on the two before it, so one voice on its own would wait most of the time.
 */
typedef struct Quad /* four of the eight */
{
    vec_int4 y1, y2;
    vec_uint4 in;
    vec_uchar16 k0[4], k1[4]; /* pairs of coefficients: 0 to 3, 4 to 7 */
    /* of one frame: coefficients, 28 minus the scale, the upper and the lower halves of its bytes */
    vec_short8 c1, c2;
    vec_int4 shift;
    vec_uchar16 up0, up1, low0, low1;
} Quad;

#define NO 0x80 /* gives a zero */
static const vec_uchar16 s_firstHalves = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23 };
static const vec_uchar16 s_secondHalves = { 8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29, 30, 31 };
static const vec_uchar16 s_up = { 0, 1, 2, 3, 16, 17, 18, 19, 4, 5, 6, 7, 20, 21, 22, 23 };
static const vec_uchar16 s_low = { 8, 9, 10, 11, 24, 25, 26, 27, 12, 13, 14, 15, 28, 29, 30, 31 };

/* head: in every word four times the byte in front of a frame */
INLINE void quad_header(Quad *q, vec_uchar16 head)
{
    static const vec_uchar16 bytes = { 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3 };
    static const vec_uchar16 first = { 0, 1, 2, 3, 20, 21, 22, 23, NO, NO, NO, NO, NO, NO, NO, NO };
    static const vec_uchar16 second = { NO, NO, NO, NO, NO, NO, NO, NO, 8, 9, 10, 11, 28, 29, 30, 31 };
    static const vec_uchar16 one = { NO, NO, 0, 1, NO, NO, 4, 5, NO, NO, 24, 25, NO, NO, 28, 29 };
    static const vec_uchar16 two = { NO, NO, 2, 3, NO, NO, 6, 7, NO, NO, 26, 27, NO, NO, 30, 31 };
    vec_uchar16 pick = spu_or(spu_and((vec_uchar16)spu_rlmask((vec_uint4)head, -2), 0x1C), bytes);
    vec_uchar16 a = spu_shuffle(q->k0[0], q->k1[0], pick), b = spu_shuffle(q->k0[1], q->k1[1], pick);
    vec_uchar16 c = spu_shuffle(q->k0[2], q->k1[2], pick), d = spu_shuffle(q->k0[3], q->k1[3], pick);
    a = spu_shuffle(a, b, first);
    c = spu_shuffle(c, d, second);
    q->c1 = (vec_short8)spu_shuffle(a, c, one);
    q->c2 = (vec_short8)spu_shuffle(a, c, two);
    q->shift = spu_add((vec_int4)spu_and((vec_uint4)head, 15), -28);
}

INLINE vec_uchar16 frame_at(u32 a) { return spu_rlqwbyte(*(const vec_uchar16 *)a, a); }

/* Gives the four bytes in front of the frames */
INLINE vec_uchar16 quad_frame(Quad *q)
{
    static const vec_uchar16 heads = { 0, 0, 0, 0, 8, 8, 8, 8, 16, 16, 16, 16, 24, 24, 24, 24 };
    vec_uchar16 a = spu_shuffle(frame_at(spu_extract(q->in, 0)), frame_at(spu_extract(q->in, 1)), s_firstHalves);
    vec_uchar16 b = spu_shuffle(frame_at(spu_extract(q->in, 2)), frame_at(spu_extract(q->in, 3)), s_firstHalves);
    q->in = spu_add(q->in, 8);
    q->up0 = spu_and(a, 0xF0);
    q->up1 = spu_and(b, 0xF0);
    q->low0 = spu_and((vec_uchar16)spu_sl((vec_ushort8)a, 4), 0xF0);
    q->low1 = spu_and((vec_uchar16)spu_sl((vec_ushort8)b, 4), 0xF0);
    return spu_shuffle(a, b, heads);
}

/* What is in the frame for sample j of every voice, without its scale: the upper four bits */
INLINE vec_int4 quad_bits(const Quad *q, u32 j)
{
    static const vec_uchar16 byte[7] = {
        { 1, NO, NO, NO, 9, NO, NO, NO, 17, NO, NO, NO, 25, NO, NO, NO }, { 2, NO, NO, NO, 10, NO, NO, NO, 18, NO, NO, NO, 26, NO, NO, NO },
        { 3, NO, NO, NO, 11, NO, NO, NO, 19, NO, NO, NO, 27, NO, NO, NO }, { 4, NO, NO, NO, 12, NO, NO, NO, 20, NO, NO, NO, 28, NO, NO, NO },
        { 5, NO, NO, NO, 13, NO, NO, NO, 21, NO, NO, NO, 29, NO, NO, NO }, { 6, NO, NO, NO, 14, NO, NO, NO, 22, NO, NO, NO, 30, NO, NO, NO },
        { 7, NO, NO, NO, 15, NO, NO, NO, 23, NO, NO, NO, 31, NO, NO, NO } };
    return (vec_int4)((j & 1) ? spu_shuffle(q->low0, q->low1, byte[j >> 1]) : spu_shuffle(q->up0, q->up1, byte[j >> 1]));
}

INLINE vec_int4 quad_sample(const Quad *q, u32 j)
{
    vec_int4 x = spu_madd(q->c1, (vec_short8)q->y1, spu_madd(q->c2, (vec_short8)q->y2, spu_splats(0x400)));
    return clamp16x4(spu_add(spu_rlmaska(x, -11), spu_rlmaska(quad_bits(q, j), q->shift)));
}

static const vec_uchar16 s_pairs = { 2, 3, 18, 19, 6, 7, 22, 23, 10, 11, 26, 27, 14, 15, 30, 31 };

INLINE void quad_step(Quad *q, u32 j, vec_ushort8 *row)
{
    vec_int4 y = quad_sample(q, j);
    row[j] = spu_shuffle((vec_ushort8)q->y1, (vec_ushort8)y, s_pairs);
    q->y2 = q->y1;
    q->y1 = y;
}

/* The first frame: a voice has to stay as it is until its first sample. last: the one before that */
INLINE void quad_first_step(Quad *q, u32 j, vec_ushort8 *row, vec_uint4 skip, vec_int4 before, vec_int4 *last)
{
    vec_uint4 wait = spu_cmpgt(skip, 16 * j);
    vec_int4 y = quad_sample(q, j), out = spu_sel(y, before, wait);
    row[j] = spu_shuffle((vec_ushort8)*last, (vec_ushort8)out, s_pairs);
    *last = out;
    q->y2 = spu_sel(q->y1, q->y2, wait);
    q->y1 = spu_sel(y, q->y1, wait);
}

/* Four quadwords turned around */
INLINE void turn(const vec_uint4 *a, const vec_uint4 *b, const vec_uint4 *c, const vec_uint4 *d, vec_uint4 *out)
{
    vec_uint4 ab = spu_shuffle(*a, *b, s_up), cd = spu_shuffle(*c, *d, s_up), ef = spu_shuffle(*a, *b, s_low), gh = spu_shuffle(*c, *d, s_low);
    out[0] = spu_shuffle(ab, cd, s_firstHalves);
    out[1] = spu_shuffle(ab, cd, s_secondHalves);
    out[2] = spu_shuffle(ef, gh, s_firstHalves);
    out[3] = spu_shuffle(ef, gh, s_secondHalves);
}

INLINE void quad_coefs(Quad *q, u32 lane, const vec_ushort8 *pb)
{
    static const vec_uchar16 shifted = { 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29 };
    q->k0[lane] = (vec_uchar16)spu_shuffle(pb[7], pb[8], shifted);
    q->k1[lane] = (vec_uchar16)spu_shuffle(pb[8], pb[9], shifted);
}

/* The state of four voices. v: these voices, and their frames. before: the last sample of each, old: all four samples from before, 0x8000 more than
   they are. Gives the bytes in front of their first frames as the voices know them */
INLINE vec_uchar16 quad_start(Quad *q, const vec_uint4 *v, vec_uint4 *skip, vec_int4 *before, vec_uchar16 *old, vec_uint4 *frames)
{
    static const vec_uchar16 state = { 0, 1, 1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
    static const vec_uchar16 bytes = { 1, 1, 1, 1, 5, 5, 5, 5, 9, 9, 9, 9, 13, 13, 13, 13 };
    static const vec_uchar16 fourOld = { 12, 13, 14, 15, 16, 17, 18, 19, 0, 0, 0, 0, 0, 0, 0, 0 };
    static const vec_uchar16 second = { 4, 5, 6, 7, 20, 21, 22, 23, 0, 0, 0, 0, 0, 0, 0, 0 };
    const vec_uchar16 bias = (vec_uchar16)spu_splats((u16)0x8000);
    const vec_ushort8 *a, *b, *c, *d;
    vec_uint4 t[4], s0, s1, s2, s3;
    turn((const vec_uint4 *)spu_extract(v[0], 0), (const vec_uint4 *)spu_extract(v[1], 0), (const vec_uint4 *)spu_extract(v[2], 0),
         (const vec_uint4 *)spu_extract(v[3], 0), t);
    a = (const vec_ushort8 *)spu_extract(t[0], 0), b = (const vec_ushort8 *)spu_extract(t[0], 1);
    c = (const vec_ushort8 *)spu_extract(t[0], 2), d = (const vec_ushort8 *)spu_extract(t[0], 3);
    q->in = t[1];
    *skip = t[2];
    /* word 0: predictor and scale, word 1: the last two samples */
    s0 = (vec_uint4)spu_shuffle(a[10], a[10], state), s1 = (vec_uint4)spu_shuffle(b[10], b[10], state);
    s2 = (vec_uint4)spu_shuffle(c[10], c[10], state), s3 = (vec_uint4)spu_shuffle(d[10], d[10], state);
    turn(&s0, &s1, &s2, &s3, t);
    q->y2 = (vec_int4)t[1];
    q->y1 = spu_rlmaska((vec_int4)t[1], -16);
    s0 = (vec_uint4)a[11], s1 = (vec_uint4)b[11], s2 = (vec_uint4)c[11], s3 = (vec_uint4)d[11];
    old[0] = spu_xor((vec_uchar16)spu_shuffle((vec_uint4)a[10], s0, fourOld), bias);
    old[1] = spu_xor((vec_uchar16)spu_shuffle((vec_uint4)b[10], s1, fourOld), bias);
    old[2] = spu_xor((vec_uchar16)spu_shuffle((vec_uint4)c[10], s2, fourOld), bias);
    old[3] = spu_xor((vec_uchar16)spu_shuffle((vec_uint4)d[10], s3, fourOld), bias);
    *frames = (vec_uint4)spu_shuffle(spu_shuffle(v[0], v[1], second), spu_shuffle(v[2], v[3], second), s_firstHalves);
    {
        vec_uchar16 heads = (vec_uchar16)spu_shuffle(t[0], t[0], bytes);
        turn(&s0, &s1, &s2, &s3, t);
        *before = (vec_int4)t[0]; /* the second half of it: the last one of the four samples */
        quad_coefs(q, 0, a);
        quad_coefs(q, 1, b);
        quad_coefs(q, 2, c);
        quad_coefs(q, 3, d);
        return heads;
    }
}

#define FOURTEEN(step) step(0) step(1) step(2) step(3) step(4) step(5) step(6) step(7) step(8) step(9) step(10) step(11) step(12) step(13)

/*
 * All samples of eight voices: the first frame of each starts at row 3 of its half of the rows, and in front of its first sample there are
 * the four from before. A voice with fewer frames than the others goes on into nowhere
 */
NOINLINE void eight_voices(const vec_uint4 *list, u32 frames)
{
    vec_ushort8 *r0 = s_room->u.row[0] + 3, *r1 = s_room->u.row[1] + 3;
    const Fast *v[8];
    vec_uint4 skip0, skip1, frames4;
    vec_int4 before0, before1, last0, last1;
    Quad p, q;
    vec_uchar16 h0, h1, old4[4];
    u32 k;
    for (k = 0; k < 8; k++) v[k] = (const Fast *)spu_extract(list[k], 0);
    h0 = quad_start(&p, list, &skip0, &before0, old4, &frames4);
    h1 = quad_start(&q, list + 4, &skip1, &before1, old4, &frames4);
    (void)quad_frame(&p);
    (void)quad_frame(&q);
    quad_header(&p, h0);
    quad_header(&q, h1);
    last0 = before0;
    last1 = before1;
#define STEP(j) quad_first_step(&p, j, r0, skip0, before0, &last0); quad_first_step(&q, j, r1, skip1, before1, &last1);
    FOURTEEN(STEP)
#undef STEP
    if (--frames)
    {
        Quad pp = p, qq = q; /* what comes next is ready before this frame is over */
        quad_header(&pp, quad_frame(&pp));
        quad_header(&qq, quad_frame(&qq));
        do
        {
            r0 += 14;
            r1 += 14;
            p.c1 = pp.c1, p.c2 = pp.c2, p.shift = pp.shift, p.up0 = pp.up0, p.up1 = pp.up1, p.low0 = pp.low0, p.low1 = pp.low1;
            q.c1 = qq.c1, q.c2 = qq.c2, q.shift = qq.shift, q.up0 = qq.up0, q.up1 = qq.up1, q.low0 = qq.low0, q.low1 = qq.low1;
            quad_header(&pp, quad_frame(&pp));
            quad_header(&qq, quad_frame(&qq));
#define STEP(j) quad_step(&p, j, r0); quad_step(&q, j, r1);
            FOURTEEN(STEP)
#undef STEP
        } while (--frames);
    }
    /* the samples from before: three pairs of them, the fourth one is there already */
    for (k = 0; k < 8; k++)
    {
        static const vec_uchar16 old = { 12, 13, 14, 15, 14, 15, 16, 17, 16, 17, 18, 19, NO, NO, NO, NO };
        vec_ushort8 *r = (vec_ushort8 *)((u8 *)s_room->u.row[k >> 2] + v[k]->skip);
        vec_uint4 x = (vec_uint4)spu_shuffle(v[k]->pb[10], v[k]->pb[11], old), at = spu_maskw(8 >> (k & 3));
        r[0] = (vec_ushort8)spu_sel((vec_uint4)r[0], spu_splats(spu_extract(x, 0)), at);
        r[1] = (vec_ushort8)spu_sel((vec_uint4)r[1], spu_splats(spu_extract(x, 1)), at);
        r[2] = (vec_ushort8)spu_sel((vec_uint4)r[2], spu_splats(spu_extract(x, 2)), at);
    }
}

/* --- the faster way --- */

/*
 * Hardly ever a sample gets near the limits of 16 bits. So everything is added up before the shift, which gives the same as long as nothing is too
 * large, and nobody looks at the single sample. They leave with 0x8000 more than they are: then one that is too large has something in its upper half
 */
INLINE vec_int4 quick_sample(const Quad *q, u32 j, vec_int4 shift)
{
    vec_int4 x = spu_add(spu_rlmaska(quad_bits(q, j), shift), spu_splats(0x400));
    return spu_rlmaska(spu_madd(q->c1, (vec_short8)q->y1, spu_madd(q->c2, (vec_short8)q->y2, x)), -11);
}

INLINE vec_uint4 quick_next(Quad *q, u32 j, vec_int4 shift)
{
    vec_int4 y = quick_sample(q, j, shift);
    q->y2 = q->y1;
    q->y1 = y;
    return spu_add((vec_uint4)y, spu_splats(0x8000u));
}

/* The first frame: a voice has to stay as it is until its first sample. What comes out before that does not matter */
INLINE vec_uint4 quick_first(Quad *q, u32 j, vec_int4 shift, vec_uint4 skip)
{
    vec_uint4 wait = spu_cmpgt(skip, 16 * j);
    vec_int4 y = quick_sample(q, j, shift);
    q->y2 = spu_sel(q->y1, q->y2, wait);
    q->y1 = spu_sel(y, q->y1, wait);
    return spu_add((vec_uint4)q->y1, spu_splats(0x8000u));
}

/* All that is above 16 bits in the 14 samples of four voices */
INLINE vec_uint4 too_large(const vec_uint4 *t)
{
    static const vec_uchar16 upper = { 0, 1, 16, 17, 4, 5, 20, 21, 8, 9, 24, 25, 12, 13, 28, 29 };
    vec_uint4 a = spu_or(spu_shuffle(t[0], t[1], upper), spu_shuffle(t[2], t[3], upper));
    vec_uint4 b = spu_or(spu_shuffle(t[4], t[5], upper), spu_shuffle(t[6], t[7], upper));
    vec_uint4 c = spu_or(spu_shuffle(t[8], t[9], upper), spu_shuffle(t[10], t[11], upper));
    return spu_or(spu_or(a, b), spu_or(c, spu_shuffle(t[12], t[13], upper)));
}

/* These samples: for each voice the first eight and the last six */
INLINE void quad_turn(const vec_uint4 *t, vec_uchar16 *n0, vec_uchar16 *n1)
{
    static const vec_uchar16 plus[4] = {
        { 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 0, 0, 0, 0 }, { 8, 9, 10, 11, 12, 13, 14, 15, 20, 21, 22, 23, 0, 0, 0, 0 },
        { 0, 1, 2, 3, 4, 5, 6, 7, 24, 25, 26, 27, 0, 0, 0, 0 }, { 8, 9, 10, 11, 12, 13, 14, 15, 28, 29, 30, 31, 0, 0, 0, 0 } };
    vec_uint4 a = spu_shuffle(t[0], t[1], s_pairs), b = spu_shuffle(t[2], t[3], s_pairs);
    vec_uint4 c = spu_shuffle(t[4], t[5], s_pairs), d = spu_shuffle(t[6], t[7], s_pairs);
    vec_uint4 e = spu_shuffle(t[8], t[9], s_pairs), f = spu_shuffle(t[10], t[11], s_pairs), g = spu_shuffle(t[12], t[13], s_pairs);
    turn(&a, &b, &c, &d, (vec_uint4 *)n0);
    a = spu_shuffle(e, f, s_up);
    b = spu_shuffle(e, f, s_low);
    n1[0] = (vec_uchar16)spu_shuffle(a, g, plus[0]);
    n1[1] = (vec_uchar16)spu_shuffle(a, g, plus[1]);
    n1[2] = (vec_uchar16)spu_shuffle(b, g, plus[2]);
    n1[3] = (vec_uchar16)spu_shuffle(b, g, plus[3]);
}

/* If one was too large: the same frame again, with all limits */
static struct
{
    Quad q[2];
    vec_uint4 skip[2];
    vec_uchar16 n0[8], n1[8];
} s_again;

NOINLINE void slow_frame(void)
{
    u32 k;
    for (k = 0; k < 2; k++)
    {
        Quad q = s_again.q[k];
        vec_uint4 skip = s_again.skip[k], t[14], wait;
        vec_int4 y;
#define STEP(j)                                                                                             \
        wait = spu_cmpgt(skip, 16 * j);                                                                      \
        y = quad_sample(&q, j);                                                                              \
        q.y2 = spu_sel(q.y1, q.y2, wait);                                                                    \
        q.y1 = spu_sel(y, q.y1, wait);                                                                       \
        t[j] = spu_add((vec_uint4)q.y1, spu_splats(0x8000u));
        FOURTEEN(STEP)
#undef STEP
        quad_turn(t, s_again.n0 + 4 * k, s_again.n1 + 4 * k);
        s_again.q[k].y1 = q.y1;
        s_again.q[k].y2 = q.y2;
    }
}

/* Where the samples of a frame go. There are four samples in front of the first frame, so the others begin at 18, 32, 46 ...: the quadword with
   the first of them, the one after it, and what makes these two out of eight samples from before, the first eight and the last six */
typedef struct Spot
{
    vec_uint4 at;
    vec_uchar16 shift;
} Spot;
#define PLACE(q) (((q) & 1) * 512 + 16 * (q))
#define SPOT(q, s) { { PLACE(q), PLACE((q) + 1), 0, 0 }, \
                     { s, s + 1, s + 2, s + 3, s + 4, s + 5, s + 6, s + 7, s + 8, s + 9, s + 10, s + 11, s + 12, s + 13, s + 14, s + 15 } }
static const Spot s_spot[STREAM_FRAMES + 1] = {
    SPOT(0, 8), SPOT(2, 12), SPOT(3, 0), SPOT(5, 4), SPOT(7, 8), SPOT(9, 12), SPOT(10, 0), SPOT(12, 4), SPOT(14, 8), SPOT(16, 12), SPOT(17, 0),
    SPOT(19, 4), SPOT(21, 8), SPOT(23, 12), SPOT(24, 0), SPOT(26, 4), SPOT(28, 8), SPOT(30, 12) };

/* The four samples from before have to be right in front of the first new one: for each number of samples that are over, what puts them into the
   first quadword (with the first four samples of the frame), and into others: from the second one on they are there two samples later */
#define OLD0(s, p) ((p) >= (s) && (p) < (s) + 4 ? 2 * ((p) - (s)) : (p) >= 4 ? 2 * (p) + 8 : 0)
#define OLD1(s, p) ((p) >= (s) - 10 && (p) < (s) - 6 ? 2 * ((p) - (s)) + 36 : 2 * (p))
#define EACH(m, s) { m(s, 0), m(s, 0) + 1, m(s, 1), m(s, 1) + 1, m(s, 2), m(s, 2) + 1, m(s, 3), m(s, 3) + 1, \
                     m(s, 4), m(s, 4) + 1, m(s, 5), m(s, 5) + 1, m(s, 6), m(s, 6) + 1, m(s, 7), m(s, 7) + 1 }
static const vec_uchar16 s_old0[14] = { EACH(OLD0, 0), EACH(OLD0, 1), EACH(OLD0, 2), EACH(OLD0, 3), EACH(OLD0, 4), EACH(OLD0, 5), EACH(OLD0, 6),
                                        EACH(OLD0, 7), EACH(OLD0, 8), EACH(OLD0, 9), EACH(OLD0, 10), EACH(OLD0, 11), EACH(OLD0, 12), EACH(OLD0, 13) };
static const vec_uchar16 s_old1[16] = { EACH(OLD1, 0), EACH(OLD1, 1), EACH(OLD1, 2), EACH(OLD1, 3), EACH(OLD1, 4), EACH(OLD1, 5), EACH(OLD1, 6),
                                        EACH(OLD1, 7), EACH(OLD1, 8), EACH(OLD1, 9), EACH(OLD1, 10), EACH(OLD1, 11), EACH(OLD1, 12), EACH(OLD1, 13),
                                        EACH(OLD1, 14), EACH(OLD1, 15) };
static const vec_uchar16 s_lastEight = { 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 };

/* The first frame of a voice, with the samples from before (old). Gives its last eight samples */
INLINE vec_uchar16 first_frame(vec_uchar16 old, u32 skip, vec_uchar16 *to, vec_uchar16 n0, vec_uchar16 n1)
{
    vec_uchar16 x = spu_shuffle(old, n0, *(const vec_uchar16 *)((const u8 *)s_old0 + skip));
    vec_uchar16 z = spu_shuffle(spu_shuffle(n0, n1, s_spot[0].shift), old, *(const vec_uchar16 *)((const u8 *)(s_old1 + 2) + skip));
    to[0] = x;
    to[-1] = x;
    to[33] = z;
    to[32] = z;
    return spu_shuffle(spu_shuffle(n0, n1, s_lastEight), old, *(const vec_uchar16 *)((const u8 *)s_old1 + skip));
}

#define EIGHT_OF(what) what(0) what(1) what(2) what(3) what(4) what(5) what(6) what(7)

/* The samples of eight voices as streams. list: the voices and their frames, frames: the most of them. The first sample from before is number
   skip / 16 of its stream. A voice with fewer frames than the others goes on into nowhere */
NOINLINE void eight_streams(const vec_uint4 *list, u32 frames)
{
    vec_uchar16 *const to = (vec_uchar16 *)s_room->u.s.stream;
    const Spot *spot = s_spot + 1;
    vec_uchar16 left[8], n0[8], n1[8], old[8], h0, h1;
    vec_uint4 y[14], z[14], skip0, skip1, has0, has1, over, frame = spu_splats(1u);
    vec_int4 none, s0, s1, p1, p2, q1, q2;
    Quad p, q, pp, qq;
    h0 = quad_start(&p, list, &skip0, &none, old, &has0);
    h1 = quad_start(&q, list + 4, &skip1, &none, old + 4, &has1);
    (void)quad_frame(&p);
    (void)quad_frame(&q);
    quad_header(&p, h0);
    quad_header(&q, h1);
    p1 = p.y1, p2 = p.y2, q1 = q.y1, q2 = q.y2;
    s0 = spu_add(p.shift, 11);
    s1 = spu_add(q.shift, 11);
    pp = p, qq = q; /* what comes next is ready before this frame is over */
    quad_header(&pp, quad_frame(&pp));
    quad_header(&qq, quad_frame(&qq));
#define STEP(j) y[j] = quick_first(&p, j, s0, skip0); z[j] = quick_first(&q, j, s1, skip1);
    FOURTEEN(STEP)
#undef STEP
    quad_turn(y, n0, n1);
    quad_turn(z, n0 + 4, n1 + 4);
#define FIRST(k) left[k] = first_frame(old[k], spu_extract((k) < 4 ? skip0 : skip1, (k) & 3), to + 64 * (k), n0[k], n1[k]);
    EIGHT_OF(FIRST)
#define AGAIN(first, second)                                                    \
    s_again.q[0] = p, s_again.q[1] = q;                                         \
    s_again.q[0].y1 = p1, s_again.q[0].y2 = p2, s_again.q[1].y1 = q1, s_again.q[1].y2 = q2; \
    s_again.skip[0] = first, s_again.skip[1] = second;                          \
    slow_frame();                                                               \
    p.y1 = s_again.q[0].y1, p.y2 = s_again.q[0].y2, q.y1 = s_again.q[1].y1, q.y2 = s_again.q[1].y2;
#define TAKE(k) n0[k] = s_again.n0[k], n1[k] = s_again.n1[k];
    over = spu_or(too_large(y), too_large(z));
    if (__builtin_expect(spu_extract(spu_orx(over), 0) != 0, 0))
    {
        AGAIN(skip0, skip1)
        EIGHT_OF(TAKE)
        EIGHT_OF(FIRST)
    }
#undef FIRST
    while (--frames)
    {
        vec_uchar16 *at0 = (vec_uchar16 *)((u8 *)to + spu_extract(spot->at, 0)), *at1 = (vec_uchar16 *)((u8 *)to + spu_extract(spot->at, 1));
        vec_uchar16 shift = spot->shift;
        spot++;
        p.c1 = pp.c1, p.c2 = pp.c2, p.shift = pp.shift, p.up0 = pp.up0, p.up1 = pp.up1, p.low0 = pp.low0, p.low1 = pp.low1;
        q.c1 = qq.c1, q.c2 = qq.c2, q.shift = qq.shift, q.up0 = qq.up0, q.up1 = qq.up1, q.low0 = qq.low0, q.low1 = qq.low1;
        p1 = p.y1, p2 = p.y2, q1 = q.y1, q2 = q.y2;
        s0 = spu_add(p.shift, 11);
        s1 = spu_add(q.shift, 11);
        quad_header(&pp, quad_frame(&pp));
        quad_header(&qq, quad_frame(&qq));
#define STEP(j) y[j] = quick_next(&p, j, s0); z[j] = quick_next(&q, j, s1);
        FOURTEEN(STEP)
#undef STEP
        quad_turn(y, n0, n1);
        quad_turn(z, n0 + 4, n1 + 4);
        /* behind those before */
#define PUT(k)                                                                  \
        {                                                                       \
            vec_uchar16 a_ = spu_shuffle(left[k], n0[k], shift), b_ = spu_shuffle(n0[k], n1[k], shift); \
            at0[64 * (k)] = a_;                                                 \
            at0[64 * (k) - 1] = a_;                                             \
            at1[64 * (k)] = b_;                                                 \
            at1[64 * (k) - 1] = b_;                                             \
            left[k] = spu_shuffle(n0[k], n1[k], s_lastEight);                   \
        }
        EIGHT_OF(PUT)
        over = spu_or(spu_and(too_large(y), spu_cmpgt(has0, frame)), spu_and(too_large(z), spu_cmpgt(has1, frame)));
        frame = spu_add(frame, 1);
        if (__builtin_expect(spu_extract(spu_orx(over), 0) != 0, 0))
        {
            /* what was left from before is in the first of these quadwords, and there it stays */
            static const vec_uchar16 inPlace = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
            const vec_uchar16 whole = shift;
            AGAIN(spu_splats(0u), spu_splats(0u))
            EIGHT_OF(TAKE)
#define BACK(k) left[k] = at0[64 * (k)];
            EIGHT_OF(BACK)
#undef BACK
            shift = spu_sel(inPlace, whole, spu_cmpgt(whole, 15));
#define REDO(k)                                                                 \
            {                                                                   \
                vec_uchar16 a_ = spu_shuffle(left[k], n0[k], shift), b_ = spu_shuffle(n0[k], n1[k], whole); \
                at0[64 * (k)] = a_;                                             \
                at0[64 * (k) - 1] = a_;                                         \
                at1[64 * (k)] = b_;                                             \
                at1[64 * (k) - 1] = b_;                                         \
                left[k] = spu_shuffle(n0[k], n1[k], s_lastEight);               \
            }
            EIGHT_OF(REDO)
#undef REDO
        }
#undef PUT
    }
#undef AGAIN
#undef TAKE
    {
        vec_uchar16 *at = (vec_uchar16 *)((u8 *)to + spu_extract(spot->at, 0)), shift = spot->shift;
#define LAST(k)                                                                 \
        {                                                                       \
            vec_uchar16 a_ = spu_shuffle(left[k], left[k], shift);              \
            at[64 * (k)] = a_;                                                  \
            at[64 * (k) - 1] = a_;                                              \
        }
        EIGHT_OF(LAST)
#undef LAST
    }
}

/*
 * What a voice sounds like at 32 kHz. pos: the place of the first sample from before in its stream, and what comes behind the point.
 * With u0, u1 the neighbours (0x8000 more than they are) and f the place between them: u0 * (0x10000 - f) + u1 * f, and the upper half of it is the
 * sound, again with 0x8000 more. (0x10000 - f) does not fit into 16 bits, but it is ~f + 1.
 * Times a volume below 0x8000, >> 15: the upper half of u * (2 * volume) is too much by just the volume. So it can go into the bus as it is, and
 * what is too much is taken out of the bus once for all voices (s_more). With a second volume the same again; if that one is 0x8000, then 0xFFFF
 * instead of twice as much gives one less than it should, because the number in front of it is never 0.
 * last: halfword 6 is the last sample for the bus, still with what is too much
 */
enum
{
    NARROW = 1,  /* up to 1.0: eight samples at once out of two quadwords, otherwise four */
    SAME = 2,    /* exactly 1.0 and nothing behind the point: the samples as they are */
    ONE_BUS = 4, /* with a volume of 1 */
    BUSES = 8,   /* two buses with volumes. With neither of these: no volume at all, x1 gets what comes out */
    SLIDE = 16,  /* the volume of the voice changes */
    LOOP = 32    /* rare: small, not fast */
};
static vec_uint4 s_more[MAX_BUFS];

/*
 * Eight samples need about 60 cycles until they are in the bus, but only 16 instructions of each kind. So there are six steps, and all of them
 * are done in each round, for six different eights: then nobody has to wait
 */
INLINE void hear(int what, const Stream *in, u32 pos, u32 ratio, u32 vol, u32 delta, const u32 *mixer, vec_uint4 *x1, vec_uint4 *x2,
                 vec_ushort8 *last)
{
    enum { ALL = WII_FRAME / 8 };
    static const vec_uint4 once = { ~0u, 0, ~0u, 0 }, twice = { 0, ~0u, ~0u, 0 }, four = { 0, 0, 0, ~0u };
    static const vec_uchar16 numbers = { 1, 1, 5, 5, 9, 9, 13, 13, 17, 17, 21, 21, 25, 25, 29, 29 };
    static const vec_uchar16 number = { 1, 1, 1, 1, 5, 5, 5, 5, 9, 9, 9, 9, 13, 13, 13, 13 };
    static const vec_uchar16 places = { 2, 3, 6, 7, 10, 11, 14, 15, 18, 19, 22, 23, 26, 27, 30, 31 };
    static const vec_uchar16 place = { 2, 3, 2, 3, 6, 7, 6, 7, 10, 11, 10, 11, 14, 15, 14, 15 };
    static const vec_uchar16 upper = { NO, NO, 0, 1, NO, NO, 4, 5, NO, NO, 8, 9, NO, NO, 12, 13 };
    static const vec_uchar16 lower = { NO, NO, 2, 3, NO, NO, 6, 7, NO, NO, 10, 11, NO, NO, 14, 15 };
    static const vec_uchar16 firstFour = { NO, NO, 0, 1, NO, NO, 16, 17, NO, NO, 4, 5, NO, NO, 20, 21 };
    static const vec_uchar16 secondFour = { NO, NO, 8, 9, NO, NO, 24, 25, NO, NO, 12, 13, NO, NO, 28, 29 };
    static const vec_uchar16 mixed = { 0, 1, 16, 17, 4, 5, 20, 21, 8, 9, 24, 25, 12, 13, 28, 29 };
    static const vec_uchar16 inOrder = { 0, 1, 4, 5, 8, 9, 12, 13, 16, 17, 20, 21, 24, 25, 28, 29 };
    static const vec_uchar16 volumes0 = { 0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7 };
    static const vec_uchar16 volumes1 = { 8, 9, 8, 9, 10, 11, 10, 11, 12, 13, 12, 13, 14, 15, 14, 15 };
    static const vec_ushort8 by1 = { 0, 0xFFFF, 0, 0xFFFF, 0, 0xFFFF, 0, 0xFFFF }, by2 = { 0, 0, 0xFFFF, 0xFFFF, 0, 0, 0xFFFF, 0xFFFF };
    static const vec_ushort8 by4 = { 0, 0, 0, 0, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF };
    static const vec_uchar16 inside = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    const vec_uint4 pair = spu_splats(0x00010203u), odd = spu_splats(0x80000000u), high = spu_splats(0xFFFF0000u);
    const vec_uchar16 first = (vec_uchar16)spu_splats((u16)0x0001), bits = spu_splats((u8)0x1E);
    const vec_ushort8 two = spu_splats((u16)0x0202);
    const vec_uint4 r = spu_splats(ratio), r4 = spu_sl(r, 2), r8 = spu_sl(r, 3);
    vec_uint4 p0 = spu_add(spu_add(spu_splats(pos), spu_and(r, once)), spu_add(spu_and(spu_sl(r, 1), twice), spu_and(r4, four)));
    vec_uint4 p1 = spu_add(p0, r4);
    /* for SAME: where the first sample is */
    const u32 at = (pos >> 15) + 2;
    const vec_uchar16 same0 = spu_and((vec_uchar16)spu_add((vec_ushort8)spu_splats((u8)(at & 31)), (vec_ushort8)inside), 0x1F);
    const vec_uchar16 same1 = spu_xor(same0, 0x10);
    vec_ushort8 v = spu_splats((u16)(2 * vol)), k = spu_splats((u16)(0x8000 - vol)), up = v, down = v, m1 = v, m2 = v;
    /* what goes from one step to the next one, for each of the eights */
    vec_uint4 a0[ALL], a1[ALL], t0[ALL], t1[ALL], c0[ALL], c1[ALL];
    vec_uchar16 n0[ALL], n1[ALL];
    vec_ushort8 a[ALL], b[ALL], f[ALL], g[ALL], w[ALL];
    u32 i;
    if (what & BUSES) m1 = spu_splats((u16)mixer[0]), m2 = spu_splats((u16)mixer[1]);
    if (what & SLIDE)
    {
        vec_ushort8 d = spu_splats((u16)delta), d2 = spu_add(d, d), d4 = spu_add(d2, d2);
        vec_ushort8 slope = spu_add(spu_add(spu_and(d, by1), spu_and(d2, by2)), spu_and(d4, by4));
        v = spu_add(v, spu_add(slope, slope));
        k = spu_sub(k, slope);
        down = spu_add(d4, d4);
        up = spu_add(down, down);
    }
#define FROM(q, a) (*(const vec_uchar16 *)((const u8 *)in->q + (a)))
/* addresses; numbers of the samples and the places between them */
#define STEP1(q)                                                                                                                       \
    if (!(what & SAME))                                                                                                                \
    {                                                                                                                                  \
        a0[q] = spu_rlmask(p0, -15);                                                                                                   \
        if (what & NARROW)                                                                                                             \
        {                                                                                                                              \
            n0[q] = spu_slqw((vec_uchar16)spu_shuffle(p0, p1, numbers), 1);                                                            \
            f[q] = (vec_ushort8)spu_shuffle(p0, p1, places);                                                                           \
        }                                                                                                                              \
        else                                                                                                                           \
        {                                                                                                                              \
            a1[q] = spu_rlmask(p1, -15);                                                                                               \
            n0[q] = spu_slqw((vec_uchar16)spu_shuffle(p0, p0, number), 1), n1[q] = spu_slqw((vec_uchar16)spu_shuffle(p1, p1, number), 1); \
            f[q] = (vec_ushort8)spu_shuffle(p0, p0, place), g[q] = (vec_ushort8)spu_shuffle(p1, p1, place);                            \
        }                                                                                                                              \
        p0 = spu_add(p0, r8);                                                                                                          \
        p1 = spu_add(p1, r8);                                                                                                          \
    }
/* the samples and the ones after them */
#define STEP2(i, q)                                                                                                                    \
    if (what & SAME)                                                                                                                   \
        t0[q] = (vec_uint4)spu_shuffle(FROM(even, at + 16 * (i)), FROM(odd, at + 16 * (i)), ((i) & 1) ? same1 : same0);                \
    else if (what & NARROW)                                                                                                            \
    {                                                                                                                                  \
        const vec_uchar16 b0_ = FROM(even, spu_extract(a0[q], 0)), b1_ = FROM(odd, spu_extract(a0[q], 0)), n_ = spu_sel(first, n0[q], bits); \
        a[q] = (vec_ushort8)spu_shuffle(b0_, b1_, n_);                                                                                 \
        b[q] = (vec_ushort8)spu_shuffle(b0_, b1_, (vec_uchar16)spu_add((vec_ushort8)n_, two));                                         \
        g[q] = spu_nor(f[q], f[q]);                                                                                                    \
    }                                                                                                                                  \
    else                                                                                                                               \
    {                                                                                                                                  \
        const vec_uchar16 b0_ = FROM(even, spu_extract(a0[q], 0)), b1_ = FROM(odd, spu_extract(a0[q], 0));                             \
        const vec_uchar16 b2_ = FROM(even, spu_extract(a1[q], 0)), b3_ = FROM(odd, spu_extract(a1[q], 0));                             \
        a[q] = (vec_ushort8)spu_shuffle(b0_, b1_, (vec_uchar16)spu_add((vec_uint4)spu_and(n0[q], bits), pair));                        \
        b[q] = (vec_ushort8)spu_shuffle(b2_, b3_, (vec_uchar16)spu_add((vec_uint4)spu_and(n1[q], bits), pair));                        \
        f[q] = (vec_ushort8)spu_xor((vec_uint4)f[q], high), g[q] = (vec_ushort8)spu_xor((vec_uint4)g[q], high);                        \
    }
/* what is between them */
#define STEP3(q)                                                                                                                       \
    if (what & SAME) {}                                                                                                                \
    else if (what & NARROW)                                                                                                            \
    {                                                                                                                                  \
        t0[q] = spu_mhhadd(a[q], g[q], (vec_uint4)spu_shuffle(a[q], a[q], upper));                                                     \
        t1[q] = spu_add(spu_add(spu_mulo(a[q], g[q]), spu_mulo(b[q], f[q])), (vec_uint4)spu_shuffle(a[q], a[q], lower));               \
    }                                                                                                                                  \
    else                                                                                                                               \
    {                                                                                                                                  \
        t0[q] = spu_add(spu_mhhadd(a[q], f[q], (vec_uint4)spu_shuffle(a[q], a[q], upper)), spu_mulo(a[q], f[q]));                      \
        t1[q] = spu_add(spu_mhhadd(b[q], g[q], (vec_uint4)spu_shuffle(b[q], b[q], upper)), spu_mulo(b[q], g[q]));                      \
    }
/* times the volume of the voice */
#define STEP4(q)                                                                                                                       \
    if ((what & NARROW) && !(what & SAME)) t0[q] = spu_mhhadd(b[q], f[q], t0[q]);                                                      \
    if (!(what & (ONE_BUS | BUSES))) {}                                                                                                \
    else if (what & SAME) t1[q] = spu_mulo((vec_ushort8)t0[q], v), t0[q] = spu_mule((vec_ushort8)t0[q], v);                            \
    else if (!(what & SLIDE)) t0[q] = spu_mule((vec_ushort8)t0[q], v), t1[q] = spu_mule((vec_ushort8)t1[q], v);                        \
    else if (what & NARROW) t0[q] = spu_mule((vec_ushort8)t0[q], v), t1[q] = spu_mule((vec_ushort8)t1[q], spu_slqwbyte(v, 2));         \
    else t0[q] = spu_mule((vec_ushort8)t0[q], spu_shuffle(v, v, volumes0)), t1[q] = spu_mule((vec_ushort8)t1[q], spu_shuffle(v, v, volumes1));
/* into the bus, or times the volumes of two buses */
#define STEP5(i, q)                                                                                                                    \
    if (what & ONE_BUS)                                                                                                                \
    {                                                                                                                                  \
        const vec_uint4 y0_ = (vec_uint4)((what & NARROW) ? spu_shuffle(t0[q], t1[q], firstFour) : spu_shuffle(t0[q], t0[q], upper));  \
        const vec_uint4 y1_ = (vec_uint4)((what & NARROW) ? spu_shuffle(t0[q], t1[q], secondFour) : spu_shuffle(t1[q], t1[q], upper)); \
        x1[2 * (i)] = spu_add(x1[2 * (i)], y0_);                                                                                       \
        x1[2 * (i) + 1] = spu_add(x1[2 * (i) + 1], y1_);                                                                               \
    }                                                                                                                                  \
    else if (what & BUSES)                                                                                                             \
    {                                                                                                                                  \
        w[q] = spu_add((vec_ushort8)spu_shuffle(t0[q], t1[q], (what & NARROW) ? mixed : inOrder), k);                                  \
        c0[q] = spu_mule(w[q], m1), c1[q] = spu_mulo(w[q], m1), t0[q] = spu_mule(w[q], m2), t1[q] = spu_mulo(w[q], m2);                \
    }                                                                                                                                  \
    else                                                                                                                               \
    {                                                                                                                                  \
        x1[2 * (i)] = (vec_uint4)spu_rlmaska((vec_int4)spu_xor(t0[q], odd), -16);                                                      \
        x1[2 * (i) + 1] = (vec_uint4)spu_rlmaska((vec_int4)spu_xor(t1[q], odd), -16);                                                  \
    }                                                                                                                                  \
    if (what & SLIDE) v = spu_add(v, up), k = spu_sub(k, down);
#define STEP6(i, q)                                                                                                                    \
    if (what & BUSES)                                                                                                                  \
    {                                                                                                                                  \
        x1[2 * (i)] = spu_add(x1[2 * (i)], (vec_uint4)spu_shuffle(c0[q], c1[q], firstFour));                                           \
        x1[2 * (i) + 1] = spu_add(x1[2 * (i) + 1], (vec_uint4)spu_shuffle(c0[q], c1[q], secondFour));                                  \
        x2[2 * (i)] = spu_add(x2[2 * (i)], (vec_uint4)spu_shuffle(t0[q], t1[q], firstFour));                                           \
        x2[2 * (i) + 1] = spu_add(x2[2 * (i) + 1], (vec_uint4)spu_shuffle(t0[q], t1[q], secondFour));                                  \
    }
    if (what & LOOP)
    {
        for (i = 0; i < ALL; i++)
        {
            STEP1(0)
            STEP2(i, 0)
            STEP3(0)
            STEP4(0)
            STEP5(i, 0)
            STEP6(i, 0)
        }
        i = 0;
    }
    else
    {
#define IF(n, step) if ((n) >= 0 && (n) < ALL) { step }
#define IN(n) ((n) >= 0 && (n) < ALL ? (n) : 0)
#define ROUND(n)                                                                                                                       \
        IF((n) - 5, STEP6((n) - 5, IN((n) - 5)))                                                                                       \
        IF((n) - 4, STEP5((n) - 4, IN((n) - 4)))                                                                                       \
        IF((n) - 3, STEP4(IN((n) - 3)))                                                                                                \
        IF((n) - 2, STEP3(IN((n) - 2)))                                                                                                \
        IF((n) - 1, STEP2((n) - 1, IN((n) - 1)))                                                                                       \
        IF((n), STEP1(IN(n)))
        ROUND(0) ROUND(1) ROUND(2) ROUND(3) ROUND(4) ROUND(5) ROUND(6) ROUND(7) ROUND(8) ROUND(9) ROUND(10) ROUND(11) ROUND(12) ROUND(13)
        ROUND(14) ROUND(15) ROUND(16)
#undef ROUND
#undef IN
#undef IF
        i = ALL - 1;
    }
    if (what & ONE_BUS) last[0] = (vec_ushort8)t1[i];
    if (what & BUSES) last[0] = (vec_ushort8)c1[i], last[1] = (vec_ushort8)t1[i];
#undef FROM
#undef STEP1
#undef STEP2
#undef STEP3
#undef STEP4
#undef STEP5
#undef STEP6
}

/* --- volume, filters, mixing --- */

/* x is a sample of 16 bits, vol a volume without sign, both in words */
static inline vec_int4 scaled(vec_int4 x, vec_uint4 vol)
{
    vec_int4 p = spu_mulo((vec_short8)x, (vec_short8)vol);
    p = spu_add(p, (vec_int4)spu_and(spu_sl((vec_uint4)x, 16), spu_cmpgt(vol, 0x7FFF)));
    return clamp16x4(spu_rlmaska(p, -15));
}

static const vec_uint4 s_steps = { 0, 1, 2, 3 };

static inline vec_uint4 ramp_start(u32 vol, u32 delta)
{
    return spu_and(spu_add(spu_splats(vol), spu_mulo((vec_ushort8)spu_splats(delta), (vec_ushort8)s_steps)), 0xFFFF);
}

static u16 volume(s32 *x, u32 n, u16 vol, u16 delta, int isSigned)
{
    vec_int4 *p = (vec_int4 *)x;
    vec_uint4 v = ramp_start(vol, delta), d = spu_splats((u32)(u16)(4 * delta));
    u32 i;
    for (i = 0; i < n / 4; i++)
    {
        /* with a sign: x * (v - 65536) is what the 16 bit multiplication gives already */
        if (isSigned) p[i] = clamp16x4(spu_rlmaska(spu_mulo((vec_short8)p[i], (vec_short8)v), -15));
        else p[i] = scaled(p[i], v);
        v = spu_and(spu_add(v, d), 0xFFFF);
    }
    return (u16)(vol + n * delta);
}

static void mix(s32 *out, const s32 *x, u32 n, u16 *vd, u16 *dpop, int ramp)
{
    vec_int4 *o = (vec_int4 *)out;
    const vec_int4 *p = (const vec_int4 *)x;
    u32 vol = vd[0], delta = ramp ? vd[1] : 0, i;
    vec_uint4 v, d;
    vec_int4 m = spu_splats(0);
    if (!(vol | delta))
    {
        *dpop = 0;
        return;
    }
    v = ramp_start(vol, delta);
    d = spu_splats((u32)(u16)(4 * delta));
    for (i = 0; i < n / 4; i++)
    {
        m = scaled(p[i], v);
        o[i] = spu_add(o[i], m);
        v = spu_and(spu_add(v, d), 0xFFFF);
    }
    *dpop = (u16)spu_extract(m, 3);
    vd[0] = (u16)(vol + n * delta);
}

static void low_pass(s32 *x, u32 n, u16 *f)
{
    s16 y = (s16)f[1], a0 = (s16)f[2], b0 = (s16)f[3];
    u32 i, high = a0 < 0 ? 0xFFFFFFFFu : 0; /* a0 has no sign */
    for (i = 0; i < n; i++)
    {
        s32 v = x[i];
        x[i] = y = (s16)clamp16((s32)((u32)(a0 * (s16)v) + (((u32)v << 16) & high) + (u32)(b0 * y)) >> 15);
    }
    f[1] = (u16)y;
}

/* The core adds up in 64 bits: here the upper and the lower halves of the products on their own */
static void biquad(s32 *x, u32 n, u16 *f)
{
    s16 b0 = (s16)f[5], b1 = (s16)f[6], b2 = (s16)f[7], a1 = (s16)f[8], a2 = (s16)f[9];
    s16 x0, x1 = (s16)f[1], x2 = (s16)f[2], y1 = (s16)f[3], y2 = (s16)f[4];
    u32 i;
    for (i = 0; i < n; i++)
    {
        s32 p0, p1 = b1 * x1, p2 = b2 * x2, p3 = a1 * y1, p4 = a2 * y2, hi, lo;
        x0 = (s16)x[i];
        p0 = b0 * x0;
        lo = (p0 & 0xFFFF) + (p1 & 0xFFFF) + (p2 & 0xFFFF) + (p3 & 0xFFFF) + (p4 & 0xFFFF);
        hi = (p0 >> 16) + (p1 >> 16) + (p2 >> 16) + (p3 >> 16) + (p4 >> 16) + (lo >> 16);
        lo &= 0xFFFF;
        /* times 4, rounded: a half goes up only if the result would be odd */
        hi = hi * 4 + ((lo * 4 + 0x7FFF + ((lo >> 14) & 1)) >> 16);
        x2 = x1, x1 = x0;
        y2 = y1, y1 = (s16)clamp16(hi);
        x[i] = y1;
    }
    f[1] = (u16)x1, f[2] = (u16)x2, f[3] = (u16)y1, f[4] = (u16)y2;
}

/* The volume between two frames as the core counts it: in floats, every sum rounded to the nearest one. The SPE's own floats are
   cut off, so the steps go through doubles; the step itself is a number of 16 bits divided by 96 */
static void ramp(u16 *out, u32 from, u32 to)
{
    u32 i;
    if (from == to)
    {
        for (i = 0; i < WII_FRAME / 8; i++) ((vec_ushort8 *)out)[i] = spu_splats((u16)to);
        return;
    }
    {
        u32 d = to > from ? to - from : from - to, shift = 0, q;
        double step, cur = from;
        while ((d << shift) < (3u << 23)) shift++;
        q = ((d << shift) + 1) / 3; /* 24 bits, rounded to the nearest */
        step = (double)q;
        for (i = 0; i < shift + 5; i++) step *= 0.5;
        if (to < from) step = -step;
        for (i = 0; i < WII_FRAME; i++)
        {
            float f = (float)(cur + step);
            cur = f;
            out[i] = (u16)(s32)f;
        }
    }
}

/* A sample of 32 bits times a volume of 16 without sign: x * vol = (high << 16) + low */
static inline vec_int4 product_high(vec_int4 x, vec_uint4 vol)
{
    vec_int4 xh = spu_rlmaska(x, -16);
    return spu_add(spu_mulo((vec_short8)xh, (vec_short8)vol), (vec_int4)spu_and(spu_sl((vec_uint4)xh, 16), spu_cmpgt(vol, 0x7FFF)));
}

static inline vec_int4 shifted_sum(vec_int4 high, vec_int4 x, vec_uint4 vol)
{
    return (vec_int4)spu_add(spu_sl((vec_uint4)high, 1), spu_rlmask(spu_mulo((vec_ushort8)x, (vec_ushort8)vol), -15));
}

/* x * vol >> 15, the lower 32 bits of it */
static inline vec_int4 scaled_wide(vec_int4 x, vec_uint4 vol) { return shifted_sum(product_high(x, vol), x, vol); }

/* The same, cut to 16 bits without losing anything on the way */
static inline vec_int4 scaled_out(vec_int4 x, vec_uint4 vol)
{
    const vec_int4 most = spu_splats(1 << 20), least = spu_splats(-(1 << 20));
    vec_int4 h = product_high(x, vol);
    h = spu_sel(h, most, spu_cmpgt(h, most));
    h = spu_sel(h, least, spu_cmpgt(least, h));
    return clamp16x4(shifted_sum(h, x, vol));
}

static inline vec_uint4 volumes(const u16 *vol, u32 i)
{
    static const vec_uchar16 high = { 0x80, 0x80, 0, 1, 0x80, 0x80, 2, 3, 0x80, 0x80, 4, 5, 0x80, 0x80, 6, 7 };
    static const vec_uchar16 low = { 0x80, 0x80, 8, 9, 0x80, 0x80, 10, 11, 0x80, 0x80, 12, 13, 0x80, 0x80, 14, 15 };
    vec_uchar16 q = *(const vec_uchar16 *)(vol + (i & ~7u));
    return (vec_uint4)spu_shuffle(q, q, (i & 4) ? low : high);
}

static void add_scaled(s32 *out, const s32 *in, const u16 *vol, u32 n)
{
    u32 i;
    for (i = 0; i < n; i += 4)
    {
        vec_int4 *o = (vec_int4 *)(out + i);
        *o = spu_add(*o, scaled_wide(*(const vec_int4 *)(in + i), volumes(vol, i)));
    }
}

static void scale(s32 *x, const u16 *vol, u32 n)
{
    u32 i;
    for (i = 0; i < n; i += 4)
    {
        vec_int4 *o = (vec_int4 *)(x + i);
        *o = scaled_wide(*o, volumes(vol, i));
    }
}

static void add(s32 *out, const s32 *in, u32 n)
{
    u32 i;
    for (i = 0; i < n; i += 4) *(vec_int4 *)(out + i) = spu_add(*(vec_int4 *)(out + i), *(const vec_int4 *)(in + i));
}

static void subtract(s32 *out, const s32 *in, u32 n)
{
    u32 i;
    for (i = 0; i < n; i += 4) *(vec_int4 *)(out + i) = spu_sub(*(vec_int4 *)(out + i), *(const vec_int4 *)(in + i));
}

/* The two channels, right one first, 16 bits each; vol can be missing */
static void put_stereo(u32 a, const u16 *vol)
{
    static s16 lr[2 * GC_FRAME] ALIGNED(16);
    static const vec_uchar16 pack = { 2, 3, 18, 19, 6, 7, 22, 23, 10, 11, 26, 27, 14, 15, 30, 31 };
    const vec_int4 *l = (const vec_int4 *)bus(0), *r = (const vec_int4 *)bus(1);
    vec_int4 *o = (vec_int4 *)lr;
    u32 i;
    if (!range_ok(a, 4 * s_frame)) return;
    if (s_out & OUT_MIX) settle();
    for (i = 0; i < (u32)s_frame / 4; i++)
    {
        vec_int4 x = l[i], y = r[i];
        if (vol)
        {
            vec_uint4 v = volumes(vol, 4 * i);
            x = scaled_out(x, v);
            y = scaled_out(y, v);
        }
        else
        {
            x = clamp16x4(x);
            y = clamp16x4(y);
        }
        o[i] = (vec_int4)spu_shuffle(y, x, pack);
    }
    put_later(lr, a, 4 * s_frame);
    s_out |= OUT_MIX;
}

static int louder(const s32 *x, u32 threshold, u32 n)
{
    vec_uint4 hit = spu_splats(0u);
    vec_int4 t = spu_splats((s32)threshold), m = spu_sub(0, t);
    u32 i;
    for (i = 0; i < n; i += 4)
    {
        vec_int4 v = *(const vec_int4 *)(x + i);
        hit = spu_or(hit, spu_or(spu_cmpgt(v, t), spu_cmpgt(m, v)));
    }
    return spu_extract(spu_gather(hit), 0) != 0;
}

/* What a list leaves for the next one besides the buffers. raw: the quadwords around it, off: where it is in there */
typedef struct Kept
{
    u8 raw[32] ALIGNED(16);
    u64 ea;
    u32 off, bytes, changed;
} Kept;
static Kept s_main, s_aux, s_pos;

static void keep(Kept *k, u64 ea, u32 bytes)
{
    k->ea = ea;
    k->off = (u32)ea & 15;
    k->bytes = bytes;
    k->changed = 0;
    if (bytes) mfc_get(k->raw, ea - k->off, (k->off + bytes + 15) & ~15u, TAG_IN, 0, 0);
}

static void compressor(u32 threshold, u32 frames, u32 table)
{
    static u16 c[GC_FRAME] ALIGNED(16);
    u32 *kept = (u32 *)(s_pos.raw + s_pos.off);
    u32 pos = *kept, off, i, n = s_frame;
    if (louder(bus(0), threshold, n) || louder(bus(1), threshold, n))
    {
        off = pos * n * 2;
        pos = frames;
    }
    else if (pos)
    {
        pos--;
        off = (11 + pos) * n * 2;
    }
    else
        return;
    *kept = pos;
    s_pos.changed = 1;
    settle();
    if (range_ok(table + off, 2 * n)) memcpy(c, fetch(table + off, 2 * n), 2 * n);
    else
        for (i = 0; i < n; i++)
        {
            u32 a = table + off + 2 * i;
            c[i] = 0x8000;
            if (!s_wii || wii_ok(a)) memcpy(c + i, fetch(a, 2), 2);
        }
    scale(bus(0), c, n);
    scale(bus(1), c, n);
}

/* --- Wii --- */

static int old_wii(void) { return s_crc == 0xFA450138u || s_crc == 0x7699AF32u; }

/*
 * A voice in memory has gaps compared to all the words that there are: only the two oldest microcodes know the five at 53, and only the two
 * newest ones the last six of the second filter. Nobody needs what is not there, so a voice stays as it is in memory, and what comes after
 * the first gap is s_gap words further in front
 */
static u32 s_gap, s_voiceWords;
static u32 s_biquad; /* 0xFFFF for the microcodes that have the second filter */
static vec_uint4 s_filters; /* 0xFFFF for each filter that they have */
static vec_uint4 s_buses; /* the addresses of the buses and of s_more */
static const vec_uint4 s_first = { ~0u, 0, 0, 0 };
#define NEW(w) ((w) - 5)
static const Layout s_newLayout = { W_SRC_TYPE, W_RUNNING, W_IS_STREAM, NEW(W_LOOPING), NEW(W_FORMAT), NEW(W_LOOP), NEW(W_END), NEW(W_CUR),
                                    NEW(W_COEFS), NEW(W_GAIN), NEW(W_PRED_SCALE), NEW(W_YN1), NEW(W_YN2), NEW(W_RATIO), NEW(W_FRAC),
                                    NEW(W_LAST), NEW(W_LOOP_PRED_SCALE), NEW(W_LOOP_YN1), NEW(W_LOOP_YN2), -1 };

static u32 wii_mix_control(u32 m)
{
    /* bits of the microcode: main l r (both ramps) s (ramp), 16 on: the same for aux A, aux B, aux C. Here: on, ramp for each of 12 */
    u32 r = 0, k;
    static const u8 shift[4] = { 0, 16, 21, 26 };
    for (k = 0; k < 4; k++)
    {
        u32 b = (m >> shift[k]) & 31, x = 0;
        if (b & 1) x |= 1;
        if (b & 2) x |= 4;
        if (b & 4) x |= 1 | 4 | 2 | 8;
        if (b & 8) x |= 16;
        if (b & 16) x |= 16 | 32;
        r |= x << (6 * k);
    }
    return r;
}

static s32 s_x[WII_FRAME] ALIGNED(16);

/* What is left to do with the samples of a voice in s_x: volume, filters, all buses */
NOINLINE void wii_mix(u16 *pb, u32 from, u32 count)
{
    static const u8 mixer[MAX_BUFS] = { 0, 1, 8, 2, 3, 9, 4, 5, 10, 6, 7, 11 };
    static const u8 dpop[MAX_BUFS] = { 0, 4, 8, 1, 5, 9, 2, 6, 10, 3, 7, 11 };
    u16 *late = pb - s_gap;
    u32 mc, b;
    late[W_VOL] = volume(s_x, count, late[W_VOL], late[W_VOL + 1], 0);
    if (late[W_LPF]) low_pass(s_x, count, late + W_LPF);
    if (late[W_BIQUAD] & s_biquad) biquad(s_x, count, late + W_BIQUAD);
    mc = wii_mix_control(hilo(pb + W_MIX_CONTROL));
    for (b = 0; b < MAX_BUFS; b++, mc >>= 2)
        if (mc & 1) mix(bus(b) + from, s_x, count, pb + W_MIXER + 2 * mixer[b], pb + W_DPOP + dpop[b], mc & 2);
}

static void wii_voice(u16 *pb, u32 from, u32 count)
{
    if (pb[W_RUNNING] != 1) return;
    voice_samples(pb, s_gap ? &s_newLayout : &s_wiiLayout, s_x, count);
    wii_mix(pb, from, count);
}

/* A voice that has to be fetched on its own. Gives the next one */
NOINLINE u32 lonely_voice(u32 at)
{
    u16 *pb = (u16 *)spe_get(s_voiceIo, ram_at(at), 2 * s_voiceWords, TAG_IN);
    u32 updates = s_gap ? 0 : pb[W_UPDATE_COUNTS] | pb[W_UPDATE_COUNTS + 1] | pb[W_UPDATE_COUNTS + 2];
    if (pb[W_RUNNING] != 1 && !updates) return hilo(pb);
    s_winAt = NO_WINDOW; /* the list itself can write to where the samples are */
    if (updates)
    {
        u16 list[64];
        u32 ms, start, i, j;
        get_words(list, hilo(pb + W_UPDATES), 64);
        for (ms = 0; ms < 3; ms++)
        {
            u32 count;
            for (j = 0, start = 0; j < ms; j++) start += pb[W_UPDATE_COUNTS + j];
            count = pb[W_UPDATE_COUNTS + ms];
            if (start < 32 && count <= 32 - start)
                for (i = start; i < start + count; i++)
                {
                    u32 w = list[2 * i];
                    if (w < W_BIQUAD + 4) pb[w] = list[2 * i + 1];
                    else if (w >= W_BIQUAD + 10 && w < W_WORDS) pb[w - 6] = list[2 * i + 1];
                }
            wii_voice(pb, 32 * ms, 32);
        }
    }
    else
        wii_voice(pb, 0, WII_FRAME);
    spe_put(pb, ram_at(at), 2 * s_voiceWords);
    return hilo(pb);
}

/*
 * All voices of a game are in one array, and each one has the address of the next. So as much as they would take is fetched at once behind
 * the first one, whether it belongs to them or not. Those that can be decoded eight at a time are collected, with their samples on the way
 */
enum
{
    VOICE_BYTES = 0x140, PIECE = 4096, TAG_VOICES = 5, TAG_BLOCK = 8,
    /* quadwords of a voice: all that can change (the first one and what is behind the filters cannot) */
    Q_MIXER = 1, Q_DPOP = 5, Q_POSITION = 7, Q_STATE = 10, Q_FILTER = 11, Q_ALL = 12
};
static struct
{
    u32 at, end;             /* addresses as the game has them: a voice in between is in the local store as it is in memory */
    u32 ram, bytes;          /* the part of the memory */
    u32 there;               /* bytes that have arrived */
    u32 high, low;           /* its address for the MFC */
    u32 voices;
    u8 *ls;
} s_block;
static vec_uint4 s_same[MAX_FRAMES + 2]; /* by frames: the first voice that has so many; the last one is for nobody */
/* Lists for the MFC: length and address of the samples of each voice. The upper half of an address is the same for all of the memory */
static vec_uint4 s_order[MAX_VOICES / 2 + 3];

static void put_voice(const vec_ushort8 *pb, u32 first, u32 last)
{
    spu_mfcdma64((void *)(pb + first), s_block.high, s_block.low + (u32)((const u8 *)(pb + first) - s_block.ls), 16 * (last - first + 1), TAG_VOICES,
                 MFC_PUT_CMD);
}

/* The state after the new samples. last: the four that the next ones start from */
INLINE void new_state(const Fast *v, vec_ushort8 *pb, vec_ushort8 last)
{
    static const vec_uchar16 newPosition = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 16, 17, 18, 19, 14, 15 };
    static const vec_uchar16 state = { NO, NO, 6, 7, 4, 5, 22, 23, 24, 25, NO, NO, 0, 1, 2, 3 };
    static const vec_uchar16 rest = { 16, 17, 2, 3, 4, 5, 6, 7, 8, 9, 22, 23, 12, 13, 14, 15 };
    static const vec_uchar16 last2 = { 4, 5, 6, 7, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31 };
    static const vec_uchar16 both = { NO, 0, NO, NO, 16, 17, 18, 19, 0, 0, 0, 0, 0, 0, 0, 0 };
    vec_ushort8 q10 = pb[Q_STATE], more;
    /* the byte in front of the frame, or what the voice knew: both are the first one of their quadwords */
    vec_uchar16 head = frame_at((u32)v->in + 8 * v->full), known = spu_and((vec_uchar16)spu_rlqwbyte(q10, 1), 0x7F);
    head = spu_sel(known, head, (vec_uchar16)spu_cmpgt(spu_promote(v->full, 0), 0));
    more = (vec_ushort8)spu_shuffle(head, (vec_uchar16)spu_promote(v->sum, 0), both);
    pb[Q_POSITION] = spu_shuffle(pb[Q_POSITION], (vec_ushort8)spu_promote(v->cur, 0), newPosition);
    pb[Q_STATE] = spu_shuffle(spu_shuffle(last, q10, state), more, rest);
    pb[Q_FILTER] = spu_shuffle(last, pb[Q_FILTER], last2);
}

/* The sound of a voice is in s_x, without any volume */
NOINLINE void mix_slowly(vec_ushort8 *pb)
{
    wii_mix((u16 *)pb, 0, WII_FRAME);
    put_voice(pb, Q_MIXER, Q_ALL);
}

NOINLINE void finish_row_voice(const Fast *v, const vec_ushort8 *rows, u32 lane)
{
    static const vec_uchar16 four = { 0, 1, 2, 3, 16, 17, 18, 19, 0, 0, 0, 0, 0, 0, 0, 0 };
    const vec_uint4 *row = (const vec_uint4 *)((const u8 *)rows + v->skip);
    const u32 n = v->sum >> 16, frac = spu_extract(v->pb[Q_STATE], NEW(W_FRAC) - 80);
    new_state(v, v->pb, spu_shuffle((vec_ushort8)spu_rlqwbyte(row[n], 4 * lane), (vec_ushort8)spu_rlqwbyte(row[n + 2], 4 * lane), four));
    plain_sound(row, lane, frac, v->ratio, s_x, WII_FRAME);
    mix_slowly(v->pb);
}

/* The order of hear() is the right one already. The compiler would only do as much as it can of the first step for all eights, and run out of
   registers */
#define HEAR(name, what)                                                                                                               \
    static __attribute__((noinline, optimize("no-schedule-insns")))                                                                    \
    void name(const Stream *in, u32 pos, u32 ratio, u32 vol, u32 delta, const u32 *mixer, vec_uint4 *x1, vec_uint4 *x2, vec_ushort8 *last) \
    {                                                                                                                                  \
        hear(what, in, pos, ratio, vol, delta, mixer, x1, x2, last);                                                                   \
    }
HEAR(hear_plain, LOOP)
HEAR(hear_same, SAME | NARROW | ONE_BUS)
HEAR(hear_narrow, NARROW | ONE_BUS)
HEAR(hear_wide, ONE_BUS)
HEAR(hear_buses, NARROW | BUSES)
HEAR(hear_wide_buses, BUSES | LOOP)
HEAR(hear_slide, BUSES | SLIDE | LOOP)

/*
 * What the mixer control of a voice means for its volumes and its last samples: what to keep of them. The volumes are in the order main l r, A l r,
 * B l r, C l r, s of all four, the last samples: l of all four, r, s. There are hardly more than left, right, both, and both with ramps
 */
typedef struct Ways
{
    vec_uint4 control, volumes[3];
    vec_ushort8 last[2];
    vec_uint4 unused[2];
} Ways;
#define ALL { 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF }
static Ways s_ways[8] = { { { 0, 0, 0, 0 }, { { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 } }, { ALL, ALL }, { { 0, 0, 0, 0 }, { 0, 0, 0, 0 } } } };
#undef ALL

NOINLINE const Ways *ways_of(u32 control)
{
    enum { FF = 0xC0 /* gives all ones */ };
    static const vec_uint4 onBits[3] = {
        { 5, 6, 5u << 16, 6u << 16 }, { 5u << 21, 6u << 21, 5u << 26, 6u << 26 }, { 24, 24u << 16, 24u << 21, 24u << 26 } };
    static const vec_uint4 rampBits[3] = {
        { 4, 4, 4u << 16, 4u << 16 }, { 4u << 21, 4u << 21, 4u << 26, 4u << 26 }, { 16, 16u << 16, 16u << 21, 16u << 26 } };
    static const vec_uchar16 keep5 = { FF, FF, 0, 1, 8, 9, 16, 17, 24, 25, 4, 5, 12, 13, 20, 21 };
    static const vec_uchar16 keep6 = { 12, 13, 16, 17, 20, 21, 24, 25, 28, 29, FF, FF, FF, FF, FF, FF };
    const vec_uint4 high = spu_splats(0xFFFF0000u);
    Ways *w = s_ways + (control & 7);
    vec_uint4 all = spu_splats(control), off[3];
    u32 k;
    if (spu_extract(w->control, 0) == control) return w;
    for (k = 0; k < 3; k++)
    {
        off[k] = spu_cmpeq(spu_and(all, onBits[k]), 0);
        w->volumes[k] = spu_andc(spu_orc(high, spu_cmpeq(spu_and(all, rampBits[k]), 0)), off[k]); /* without a ramp its step does not count */
    }
    w->last[0] = (vec_ushort8)spu_shuffle(off[0], off[1], keep5);
    w->last[1] = (vec_ushort8)spu_shuffle(off[1], off[2], keep6);
    w->control = all;
    return w;
}

/* The buses in that order: where a bus is and what is too much in it (s_more), its bit, and what puts the last sample into the two quadwords of a
   voice with them. The last one: no bus */
typedef struct Way { vec_uint4 at; vec_uchar16 last[2], unused; } Way;
#define PUT(at, i) ((i) == (at) ? 28 : (i) == (at) + 1 ? 29 : (i))
#define PUTS(at) { PUT(at, 0), PUT(at, 1), PUT(at, 2), PUT(at, 3), PUT(at, 4), PUT(at, 5), PUT(at, 6), PUT(at, 7), PUT(at, 8), PUT(at, 9), \
                   PUT(at, 10), PUT(at, 11), PUT(at, 12), PUT(at, 13), PUT(at, 14), PUT(at, 15) }
#define WAY(k, bus, last) { { 4 * WII_FRAME * (bus), 16 * (bus), 0x8000 >> (k), 0 }, { PUTS(2 * (last) + 2), PUTS(2 * (last) - 14) }, { 0 } }
static const Way s_way[MAX_BUFS + 1] = { WAY(0, 0, 0), WAY(1, 1, 4), WAY(2, 3, 1), WAY(3, 4, 5), WAY(4, 6, 2), WAY(5, 7, 6), WAY(6, 9, 3),
                                         WAY(7, 10, 7), WAY(8, 2, 8), WAY(9, 5, 9), WAY(10, 8, 10), WAY(11, 11, 11),
                                         { { 0, 0, ~0u, 0 }, { PUTS(16), PUTS(16) }, { 0 } } };
#undef PUT
#undef PUTS
#undef WAY

static const vec_uchar16 s_volumesAt = { 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19 };

/* Everything but one bus with a volume of 1. The new state is there already, pos is from before */
NOINLINE void finish_other(const Fast *v, const Stream *in, u32 pos)
{
    enum { VOL = NEW(W_VOL) - 48, LPF = NEW(W_LPF) - 88, BIQUAD = NEW(W_BIQUAD) - 96 };
    static vec_uint4 nowhere[WII_FRAME / 4];
    const vec_uint4 high = spu_splats(0xFFFF0000u), one = spu_splats(0x80000000u);
    vec_ushort8 *pb = v->pb;
    const u32 vol = spu_extract(pb[Q_DPOP + 1], VOL), delta = (u32)(s32)(s16)spu_extract(pb[Q_DPOP + 1], VOL + 1);
    const Ways *ways = ways_of(spu_extract((vec_uint4)pb[0], 3));
    vec_uint4 m[3], rare = spu_splats(0u);
    u32 live = 0, k;
    for (k = 0; k < 3; k++)
    {
        m[k] = spu_and((vec_uint4)spu_shuffle(pb[Q_MIXER + k], pb[Q_MIXER + 1 + k], s_volumesAt), ways->volumes[k]);
        live = live << 4 | (spu_extract(spu_gather(spu_cmpeq(m[k], 0)), 0) ^ 15);
        rare = spu_or(rare, spu_or(spu_cmpgt(m[k], one), spu_andc(m[k], high))); /* sliding volumes of a bus, or above 1 */
    }
    if (spu_extract(spu_orx(rare), 0) | spu_extract(pb[Q_FILTER], LPF) | (spu_extract(pb[Q_ALL], BIQUAD) & s_biquad) || vol > 0x7FFF ||
        vol + (WII_FRAME - 1) * delta > 0x7FFF)
    {
        hear_plain(in, pos, v->ratio, 0, 0, 0, (vec_uint4 *)s_x, 0, 0);
        mix_slowly(pb);
        return;
    }
    pb[Q_DPOP] = spu_and(pb[Q_DPOP], ways->last[0]);
    pb[Q_DPOP + 1] = spu_insert((u16)(vol + WII_FRAME * delta), spu_and(pb[Q_DPOP + 1], ways->last[1]), VOL);
    if (!(vol | delta)) live = 0;
    while (live)
    {
        /* two at a time; the second one can be missing */
        const Way *way[2];
        u32 mixer[2], more[2], j;
        vec_uint4 *x[2];
        vec_ushort8 last[2];
        for (j = 0; j < 2; j++)
        {
            u32 volume = 0;
            way[j] = s_way + MAX_BUFS;
            x[j] = nowhere;
            if (live)
            {
                k = spu_extract(spu_cntlz(spu_promote(live, 0)), 0) - 20;
                live &= ~(0x800u >> k);
                volume = ((const u32 *)m)[k] >> 16;
                way[j] = s_way + k;
                x[j] = (vec_uint4 *)((u8 *)s_buf + spu_extract(way[j]->at, 0));
            }
            mixer[j] = volume == 0x8000 ? 0xFFFF : 2 * volume;
            more[j] = volume == 0x8000 ? 0x7FFF : volume;
            if (volume)
            {
                vec_uint4 *sum = (vec_uint4 *)((u8 *)s_more + spu_extract(way[j]->at, 1));
                *sum = spu_add(*sum, spu_splats(more[j]));
            }
        }
        if (delta) hear_slide(in, pos, v->ratio, vol, delta, mixer, x[0], x[1], last);
        else if (v->ratio <= 0x10000) hear_buses(in, pos, v->ratio, vol, 0, mixer, x[0], x[1], last);
        else hear_wide_buses(in, pos, v->ratio, vol, 0, mixer, x[0], x[1], last);
        for (j = 0; j < 2; j++)
        {
            last[j] = spu_sub(last[j], spu_splats((u16)more[j]));
            pb[Q_DPOP] = spu_shuffle(pb[Q_DPOP], last[j], way[j]->last[0]);
            pb[Q_DPOP + 1] = spu_shuffle(pb[Q_DPOP + 1], last[j], way[j]->last[1]);
        }
    }
    put_voice(pb, Q_DPOP, Q_FILTER);
}

/* What has to be known of a voice before its sound goes into the buses */
typedef struct Ready
{
    vec_uint4 where; /* its bus, the sum for s_more, its volume, the offset of its way */
    vec_uint4 how;   /* the place in its stream, the step, is there more to do than one bus with a volume of 1, is the step 1.0 or above */
} Ready;
static Ready s_ready[8];

typedef struct Look
{
    vec_uint4 x, y;
    vec_ushort8 *pb;
    vec_ushort8 q0, q1, q2, q3, q4, q5, q6, q7, q10, q11, q12;
    vec_uint4 pos, sum, full, control, a, volumes0, volumes1, volumes2, known;
    vec_uchar16 even, odd, head;
    vec_ushort8 last0, last1;
} Look;

INLINE void look_1(Look *l, vec_uint4 voice)
{
    const vec_uint4 *v = (const vec_uint4 *)spu_extract(voice, 0);
    const vec_ushort8 *pb;
    l->x = v[0], l->y = v[1];
    pb = l->pb = (vec_ushort8 *)spu_extract(l->x, 0);
    l->q0 = pb[0], l->q1 = pb[1], l->q2 = pb[2], l->q3 = pb[3], l->q4 = pb[4], l->q5 = pb[5], l->q6 = pb[6], l->q7 = pb[7];
    l->q10 = pb[10], l->q11 = pb[11], l->q12 = pb[12];
}

INLINE void look_2(Look *l, const Stream *in)
{
    static const vec_uchar16 frac = { NO, NO, 10, 11, NO, NO, NO, NO, NO, NO, NO, NO, NO, NO, NO, NO };
    static const vec_uchar16 control = { 12, 13, 14, 15, 12, 13, 14, 15, 12, 13, 14, 15, 12, 13, 14, 15 };
    const vec_uint4 skip = spu_sl(spu_rlqwbyte(l->x, 8), 12);
    const Ways *ways;
    l->sum = spu_rlqwbyte(l->x, 12);
    l->full = spu_rlqwbyte(l->y, 12);
    l->pos = spu_or(skip, (vec_uint4)spu_shuffle(l->q10, l->q10, frac));
    /* the four samples that the next ones start from lie anywhere in two quadwords */
    l->a = spu_rlmask(spu_add(skip, l->sum), -15);
    l->even = *(const vec_uchar16 *)((const u8 *)in->even + spu_extract(l->a, 0));
    l->odd = *(const vec_uchar16 *)((const u8 *)in->odd + spu_extract(l->a, 0));
    l->head = frame_at(spu_extract(spu_add(spu_rlqwbyte(l->x, 4), spu_sl(l->full, 3)), 0));
    l->control = (vec_uint4)spu_shuffle(l->q0, l->q0, control);
    ways = (const Ways *)((const u8 *)s_ways + spu_extract(spu_sl(spu_and(l->control, 7), 7), 0));
    l->known = ways->control, l->volumes0 = ways->volumes[0], l->volumes1 = ways->volumes[1], l->volumes2 = ways->volumes[2];
    l->last0 = ways->last[0], l->last1 = ways->last[1];
}

INLINE void look_3(const Look *l, Ready *r)
{
    enum { FF = 0xC0 };
    static const vec_uchar16 low = { 3, 3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0, 0, 0, 0, 0 }, both = { NO, 0, 16, 17, 18, 19, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    static const vec_uint4 inside = { 0x00010203, 0x04050607, 0, 0 };
    static const vec_uchar16 position = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 24, 25, 26, 27, 14, 15 };
    static const vec_uchar16 state = { NO, NO, 6, 7, 4, 5, 22, 23, 24, 25, NO, NO, 0, 1, 2, 3 };
    static const vec_uchar16 rest = { 16, 17, 2, 3, 4, 5, 6, 7, 8, 9, 20, 21, 12, 13, 14, 15 };
    static const vec_uchar16 last2 = { 4, 5, 6, 7, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31 };
    static const vec_uchar16 tops = { 0, 4, 8, 12, 16, 20, 24, 28, 0, 0, 0, 0, 0, 0, 0, 0 };
    static const vec_uchar16 zeros = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 20, 24, 28, FF, FF, FF, FF };
    static const vec_uchar16 ones = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 20, 24, 28, NO, NO, NO, NO };
    static const vec_uchar16 filters = { NO, NO, 10, 11, NO, NO, 18, 19, NO, NO, NO, NO, NO, NO, NO, NO }; /* are they on? */
    const vec_uint4 one = spu_splats(0x80000000u), ratio = spu_rlqwbyte(l->y, 4);
    const vec_uint4 sliding = (vec_uint4)spu_rlqwbyte(l->q6, 10); /* its volume, and what is added to it for every sample */
    vec_ushort8 last, *pb = l->pb;
    vec_uint4 m0, m1, m2, none, all, bad, way, at, new = spu_cmpeq(l->control, l->known), vol = spu_rlmask(sliding, -16);
    vec_uchar16 head;
    /* the new state: the byte in front of the frame where it is now, or the one that the voice knew */
    head = (vec_uchar16)spu_add((vec_uint4)spu_shuffle((vec_uchar16)spu_and(l->a, 0x1E), (vec_uchar16)l->a, low), inside);
    last = spu_xor((vec_ushort8)spu_shuffle(l->even, l->odd, head), 0x8000);
    head = spu_sel(spu_and((vec_uchar16)spu_rlqwbyte(l->q10, 1), 0x7F), l->head, (vec_uchar16)spu_cmpgt(l->full, 0));
    pb[Q_POSITION] = spu_shuffle(l->q7, (vec_ushort8)l->y, position);
    pb[Q_STATE] = spu_shuffle(spu_shuffle(last, l->q10, state), (vec_ushort8)spu_shuffle(head, (vec_uchar16)l->sum, both), rest);
    pb[Q_FILTER] = spu_shuffle(last, l->q11, last2);
    /* its last sample for every bus that is on is 0 until there is one */
    pb[Q_DPOP] = spu_and(l->q5, spu_orc(l->last0, (vec_ushort8)new));
    pb[Q_DPOP + 1] = spu_and(l->q6, spu_orc(l->last1, (vec_ushort8)new));
    /* in nearly every voice one of the volumes is 1 and all others are 0: then its bit is the only one that is missing in none */
    m0 = spu_and((vec_uint4)spu_shuffle(l->q1, l->q2, s_volumesAt), l->volumes0);
    m1 = spu_and((vec_uint4)spu_shuffle(l->q2, l->q3, s_volumesAt), l->volumes1);
    m2 = spu_and((vec_uint4)spu_shuffle(l->q3, l->q4, s_volumesAt), l->volumes2);
    none = spu_gather((vec_uchar16)spu_shuffle(spu_shuffle(spu_cmpeq(m0, 0), spu_cmpeq(m1, 0), tops), spu_cmpeq(m2, 0), zeros));
    all = spu_gather((vec_uchar16)spu_shuffle(spu_shuffle(spu_cmpeq(m0, one), spu_cmpeq(m1, one), tops), spu_cmpeq(m2, one), ones));
    way = spu_sl(spu_cntlz(spu_or(all, 8)), 6);
    at = ((const Way *)((const u8 *)(s_way - 16) + spu_extract(way, 0)))->at;
    bad = spu_or(spu_xor(spu_xor(none, all), 0xFFFF), spu_xor(all, spu_rlqwbyte(at, 8)));
    /* and there are no filters, and the volume of the voice is below 1, not 0, and stays as it is */
    bad = spu_or(spu_or(bad, spu_and(sliding, spu_splats(0x8000FFFFu))), spu_orc(spu_cmpeq(sliding, 0), new));
    bad = spu_orx(spu_or(spu_and(bad, s_first), spu_and((vec_uint4)spu_shuffle(l->q11, l->q12, filters), s_filters)));
    r->where = spu_shuffle(spu_add(at, s_buses), spu_shuffle(vol, way, s_up), s_firstHalves);
    r->how = spu_shuffle(spu_shuffle(l->pos, ratio, s_up), spu_shuffle(bad, spu_cmpgt(ratio, 0xFFFF), s_up), s_firstHalves);
}

/* The new state of some voices with their samples in streams, and all that has to be known for the rest. An even number of them is worked on */
NOINLINE void look_at(const vec_uint4 *list, u32 count)
{
    const Stream *in = s_room->u.s.stream;
    Ready *r = s_ready;
    u32 n = (count + 1) >> 1;
    do
    {
        Look a, b;
        look_1(&a, list[0]);
        look_1(&b, list[1]);
        look_2(&a, in);
        look_2(&b, in + 1);
        look_3(&a, r);
        look_3(&b, r + 1);
        list += 2;
        in += 2;
        r += 2;
    } while (--n);
}

/* The sound of a voice into the buses */
INLINE void finish_voice(const Fast *v, const Stream *in, const Ready *r)
{
    const vec_uint4 where = r->where, how = r->how;
    const u32 pos = spu_extract(how, 0), ratio = spu_extract(how, 1), vol = spu_extract(where, 2);
    vec_uint4 *x = (vec_uint4 *)spu_extract(where, 0), *more = (vec_uint4 *)spu_extract(where, 1);
    const Way *way = (const Way *)((const u8 *)(s_way - 16) + spu_extract(where, 3));
    vec_ushort8 *pb = v->pb, last;
    if (__builtin_expect(spu_extract(how, 2) != 0, 0))
    {
        finish_other(v, in, pos);
        return;
    }
    *more = spu_add(*more, spu_splats(vol));
    if (__builtin_expect(spu_extract(how, 3) != 0, 0))
    {
        if (ratio > 0x10000 || (pos & 0xFFFF)) hear_wide(in, pos, ratio, vol, 0, 0, x, 0, &last);
        else hear_same(in, pos, ratio, vol, 0, 0, x, 0, &last);
    }
    else hear_narrow(in, pos, ratio, vol, 0, 0, x, 0, &last);
    last = spu_sub(last, spu_splats((u16)vol));
    pb[Q_DPOP] = spu_shuffle(pb[Q_DPOP], last, way->last[0]);
    pb[Q_DPOP + 1] = spu_shuffle(pb[Q_DPOP + 1], last, way->last[1]);
    put_voice(pb, Q_DPOP, Q_FILTER);
}

/* What hear() has put too much into the buses */
static void take_back(void)
{
    u32 b, i;
    for (b = 0; b < MAX_BUFS; b++)
        if (spu_extract(s_more[b], 0))
        {
            vec_uint4 *x = (vec_uint4 *)(s_buf + WII_FRAME * b), more = s_more[b];
            for (i = 0; i < WII_FRAME / 4; i += 4)
            {
                x[i] = spu_sub(x[i], more);
                x[i + 1] = spu_sub(x[i + 1], more);
                x[i + 2] = spu_sub(x[i + 2], more);
                x[i + 3] = spu_sub(x[i + 3], more);
            }
            s_more[b] = spu_splats(0u);
        }
}

/* All voices that are collected, count of them. Those with as many frames go together, so that nobody waits for a long one. most: of the frames */
NOINLINE void finish_voices(u32 count, u32 most)
{
    static vec_uint4 list[MAX_VOICES + 8]; /* a voice, its frames */
    static const vec_uchar16 both = { 0, 1, 2, 3, 16, 17, 18, 19, 0, 0, 0, 0, 0, 0, 0, 0 };
    static vec_ushort8 silence[Q_ALL + 1]; /* eight at a time in any case: so there can be some that are nobody */
    static Fast nobody;
    vec_uint4 *same = s_same + most, *to = list, frames = spu_promote(most, 0);
    u32 k, n = (count + 7) & ~7u;
    if (!count) return;
    do
    {
        vec_uint4 v = *same;
        *same-- = spu_splats(0u);
        while (spu_extract(v, 0))
        {
            *to++ = spu_shuffle(v, frames, both);
            v = ((const vec_uint4 *)spu_extract(v, 0))[1];
        }
        frames = spu_add(frames, -1);
    } while (to < list + count);
    nobody.pb = silence;
    nobody.in = s_room->in;
    for (k = count; k < n; k++) list[k] = spu_insert(1u, spu_promote((u32)&nobody, 0), 1);
    spe_wait(TAG_AHEAD);
    for (k = 0; k < n; k += 8)
    {
        const vec_uint4 *v = list + k;
        u32 j, many = count - k < 8 ? count - k : 8, longest = spu_extract(*v, 1);
        if (longest <= STREAM_FRAMES)
        {
            eight_streams(v, longest);
            look_at(v, many);
            for (j = 0; j < many; j++) finish_voice((const Fast *)spu_extract(v[j], 0), s_room->u.s.stream + j, s_ready + j);
        }
        else
        {
            eight_voices(v, longest);
            for (j = 0; j < many; j++) finish_row_voice((const Fast *)spu_extract(v[j], 0), s_room->u.row[j >> 2], j & 3);
        }
    }
}

/* 1 if this voice could have its samples where the voices are: then everything has to be in its order */
static int mixed_up(const u16 *pb)
{
    enum { FAR = 8192 };
    const u16 *late = pb - s_gap;
    u32 size = late[W_FORMAT] & 3, k;
    if (hilo(late + W_RATIO) > MOST_RATIO || (size && !(late[W_FORMAT] & 12))) return 1; /* the last one: something that no game has */
    for (k = 0; k < 2; k++)
    {
        u32 a = hilo(late + (k ? W_LOOP : W_CUR));
        a = size == 0 ? (a & 0x3FFFFFFF) >> 1 : size == 1 ? a : 2 * a;
        if ((a & s_mask) - s_block.ram + FAR < s_block.bytes + FAR) return 1;
    }
    return 0;
}

/* None is there. What is still on its way goes to a place that others use, too */
static void no_block(void)
{
    mfc_write_tag_mask(0xFFu << TAG_BLOCK);
    mfc_read_tag_status_all();
    s_block.at = 1;
    s_block.end = 0;
    s_block.ram = 0xFFFFFFFF;
    s_block.bytes = 0;
    s_block.there = 0;
    s_block.voices = MAX_VOICES;
}

static void fetch_block(u32 at)
{
    u32 ram = at & s_mask, more = ram & 127, most = (ram < 0x10000000 ? 0x01800000 : 0x14000000) - (ram - more), k;
    /* they are not where one would expect them if hardly any was in the one before */
    u32 bytes = s_block.voices > 3 ? MAX_VOICES * VOICE_BYTES + 128 : 512;
    u64 ea = ram_at(at) - more;
    no_block();
    if (bytes > most) bytes = most;
    s_block.at = at;
    s_block.end = at - more + bytes - VOICE_BYTES;
    s_block.ram = ram - more;
    s_block.bytes = bytes;
    s_block.high = mfc_ea2h(ea);
    s_block.low = mfc_ea2l(ea);
    s_block.voices = 0;
    s_block.ls = s_room->pb;
    for (k = 0; k < bytes; k += PIECE) mfc_get(s_room->pb + k, ea + k, bytes - k < PIECE ? bytes - k : PIECE, TAG_BLOCK + k / PIECE, 0, 0);
}

/* Which of four elements of a list are wanted: puts them next to each other */
#define TWO(a, b) { 8 * (a), 8 * (a) + 1, 8 * (a) + 2, 8 * (a) + 3, 8 * (a) + 4, 8 * (a) + 5, 8 * (a) + 6, 8 * (a) + 7, \
                    8 * (b), 8 * (b) + 1, 8 * (b) + 2, 8 * (b) + 3, 8 * (b) + 4, 8 * (b) + 5, 8 * (b) + 6, 8 * (b) + 7 }
static const vec_uchar16 s_wanted[16][2] = {
    { TWO(0, 1), TWO(2, 3) }, { TWO(3, 3), TWO(3, 3) }, { TWO(2, 2), TWO(3, 3) }, { TWO(2, 3), TWO(3, 3) },
    { TWO(1, 1), TWO(3, 3) }, { TWO(1, 3), TWO(3, 3) }, { TWO(1, 2), TWO(3, 3) }, { TWO(1, 2), TWO(3, 3) },
    { TWO(0, 0), TWO(3, 3) }, { TWO(0, 3), TWO(3, 3) }, { TWO(0, 2), TWO(3, 3) }, { TWO(0, 2), TWO(3, 3) },
    { TWO(0, 1), TWO(3, 3) }, { TWO(0, 1), TWO(3, 3) }, { TWO(0, 1), TWO(2, 2) }, { TWO(0, 1), TWO(2, 3) } };
/* Puts two elements behind an even or an odd number of others: first quadword, all others */
static const vec_uchar16 s_behind[2][2] = { { TWO(2, 3), TWO(2, 3) }, { TWO(0, 2), TWO(1, 2) } };
#undef TWO

static void wii_voices(u32 at)
{
    enum { LIMIT = 512, MOST_IN = 8 * MAX_FRAMES + 32, NEAR = 1024 /* more than a voice of the fast way can need */, NOWHERE = MAX_FRAMES + 1 };
    static const vec_uchar16 where = { 10, 11, 12, 13, 6, 7, 8, 9, 0, 1, 0, 1, 24, 25, 24, 25 }; /* position, end, format, source */
    static const vec_uchar16 words = { 0, 1, 2, 3, 16, 17, 18, 19, 0, 1, 2, 3, 16, 17, 18, 19 };
    static const vec_uchar16 linked = { 0, 1, 2, 3, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31 };
    static const vec_uint4 none = { 0, 0, 0, 0 };
    /* the voices between first and last are there; as long as more of them are to come, nobody goes on behind ready. n: how many there were */
    u32 first = s_block.at, last = 0, ready = 0, toLs = 0, n = 0, start = 0, single = 0;
    /* those that are collected: how many, how many of them are on their way */
    u32 count = 0, sent = 0;
    u8 *in = s_room->in, *from = in;
    Fast *v = s_room->fast;
    vec_uint4 most = none, blockRam = none, blockBytes = none;

#define SEND()                                                                                                                 \
    do {                                                                                                                       \
        if (count != sent) mfc_getl(from, s_ram, (u8 *)s_order + 8 * sent, 8 * (count - sent), TAG_AHEAD, 0, 0);               \
        sent = count;                                                                                                          \
        from = in;                                                                                                             \
    } while (0)
#define FINISH()                                                                                                               \
    do {                                                                                                                       \
        SEND();                                                                                                                \
        most = spu_sel(most, spu_rlqwbyte(most, 8), spu_cmpgt(spu_rlqwbyte(most, 8), most));                                   \
        most = spu_sel(most, spu_rlqwbyte(most, 4), spu_cmpgt(spu_rlqwbyte(most, 4), most));                                   \
        finish_voices(count, spu_extract(most, 0));                                                                            \
        in = from = s_room->in;                                                                                                \
        v = s_room->fast;                                                                                                      \
        count = sent = 0;                                                                                                      \
        most = none;                                                                                                           \
    } while (0)

    for (;;)
    {
        if (__builtin_expect((at < first) | (at > ready) | (at & 15), 0))
        {
            u32 off;
            if (!at || n >= LIMIT) break;
            if (at < first || at > s_block.end || (at & 15))
            {
                FINISH();
                spe_wait(TAG_VOICES);
                if (!range_ok(at, 2 * W_WORDS)) break; /* cannot be anything but silent, and nobody knows its next one */
                if ((at & 15) || !s_gap)
                {
                    no_block();
                    n++;
                    ready = 0;
                    first = s_block.at;
                    at = lonely_voice(at);
                    continue;
                }
                if (n) s_block.voices = n - start;
                start = n;
                fetch_block(at);
                first = s_block.at;
            }
            /* as far as it has arrived, but at least four voices, and not more of them than there may be */
            off = (at & s_mask) - s_block.ram;
            toLs = (u32)s_block.ls + off - at;
            while (off + VOICE_BYTES > s_block.there || (off + 4 * VOICE_BYTES > s_block.there && s_block.there < s_block.bytes))
            {
                spe_wait(TAG_BLOCK + s_block.there / PIECE);
                s_block.there += PIECE;
            }
            last = at - off + s_block.there - VOICE_BYTES;
            ready = last - 3 * VOICE_BYTES;
            if (last > s_block.end) ready = last = s_block.end;
            if (last > at + (LIMIT - 1 - n) * VOICE_BYTES) ready = last = at + (LIMIT - 1 - n) * VOICE_BYTES;
            blockRam = spu_splats(NEAR - s_block.ram);
            blockBytes = spu_splats(s_block.bytes + NEAR);
        }

        /* four at once, if each one is right behind the one before and nothing is special about any of them */
        if (__builtin_expect(!single && at + 3 * VOICE_BYTES <= last, 1))
        {
            static const vec_uchar16 nextType = { 0, 1, 2, 3, 16, 17, 18, 19, NO, NO, 8, 9, NO, NO, 24, 25 };
            static const vec_uchar16 tops = { NO, NO, 0, 1, NO, NO, 16, 17, NO, NO, NO, NO, NO, NO, NO, NO };
            static const vec_uchar16 curEnd = { 10, 11, 12, 13, 26, 27, 28, 29, 6, 7, 8, 9, 22, 23, 24, 25 };
            static const vec_uchar16 ratioFrac = { 6, 7, 8, 9, 22, 23, 24, 25, NO, NO, 10, 11, NO, NO, 26, 27 };
            static const vec_uint4 behind = { VOICE_BYTES, 2 * VOICE_BYTES, 3 * VOICE_BYTES, 4 * VOICE_BYTES }, firstThree = { ~0u, ~0u, ~0u, 0 };
            const vec_uint4 *p = (const vec_uint4 *)(at + toLs);
            const vec_uint4 *p1 = p + VOICE_BYTES / 16, *p2 = p + 2 * VOICE_BYTES / 16, *p3 = p + 3 * VOICE_BYTES / 16;
            const vec_uint4 s0 = spu_shuffle(p[0], p1[0], nextType), s1 = spu_shuffle(p2[0], p3[0], nextType);
            const vec_uint4 next = spu_shuffle(s0, s1, s_firstHalves), type = spu_shuffle(s0, s1, s_secondHalves);
            const vec_uint4 run0 = spu_shuffle(p[Q_MIXER], p1[Q_MIXER], tops), run1 = spu_shuffle(p2[Q_MIXER], p3[Q_MIXER], tops);
            const vec_uint4 run = spu_cmpeq(spu_shuffle(run0, run1, s_firstHalves), 1);
            const vec_uint4 broken = spu_andc(firstThree, spu_cmpeq(next, spu_add(spu_splats(at), behind)));
            vec_uint4 c0, c1, r0, r1, f, cur, end, ratio, frac, skip, sum, samples, all, full, frames, more, a, size, bad, fast, inside, place, ea;
            vec_uint4 x[4], y[4];
            u32 wanted;
            if (__builtin_expect(spu_extract(spu_orx(spu_or(broken, run)), 0) == 0, 0)) /* all of them are silent */
            {
                n += 4;
                first = at + 4 * VOICE_BYTES;
                at = spu_extract(next, 3);
                continue;
            }
            c0 = spu_shuffle(p[Q_POSITION], p1[Q_POSITION], curEnd), c1 = spu_shuffle(p2[Q_POSITION], p3[Q_POSITION], curEnd);
            r0 = spu_shuffle(p[Q_STATE], p1[Q_STATE], ratioFrac), r1 = spu_shuffle(p2[Q_STATE], p3[Q_STATE], ratioFrac);
            f = spu_shuffle(spu_shuffle(p[Q_POSITION], p1[Q_POSITION], tops), spu_shuffle(p2[Q_POSITION], p3[Q_POSITION], tops), s_firstHalves);
            cur = spu_shuffle(c0, c1, s_firstHalves), end = spu_and(spu_shuffle(c0, c1, s_secondHalves), spu_splats(0x3FFFFFFFu));
            ratio = spu_shuffle(r0, r1, s_firstHalves), frac = spu_shuffle(r0, r1, s_secondHalves);
            skip = spu_add(spu_and(cur, 15), -2);
            sum = spu_add(frac, spu_add(spu_sl(ratio, 5), spu_sl(ratio, 6)));
            samples = spu_rlmask(sum, -16);
            all = spu_add(skip, samples);
            full = spu_rlmask(spu_mulo((vec_ushort8)all, spu_splats((u16)4682)), -16); /* / 14 */
            frames = spu_rlmask(spu_mulo((vec_ushort8)spu_add(all, 13), spu_splats((u16)4682)), -16);
            more = spu_add(samples, spu_add(full, full));
            a = spu_andc(spu_rlmask(cur, -1), spu_splats(7u));
            size = spu_andc(spu_add(spu_add(spu_and(a, 8), spu_sl(full, 3)), 23), spu_splats(15u));
            /* no ADPCM, no interpolation, on a header, the end or a loop within the next samples, where the voices are, or not all of it in memory */
            bad = spu_or(spu_cmpgt(spu_and(f, 15), 0), spu_cmpeq(type, 2));
            bad = spu_or(bad, spu_or(spu_cmpgt(skip, 13), spu_cmpgt(ratio, spu_splats((u32)MOST_RATIO_FAST))));
            bad = spu_or(bad, spu_or(spu_cmpgt(spu_splats(2u), samples), spu_cmpgt(more, spu_sub(end, cur))));
            bad = spu_or(bad, spu_cmpgt(blockBytes, spu_add(a, blockRam)));
            bad = spu_or(bad, spu_and(spu_cmpgt(a, spu_splats((u32)(0x01800000 - NEAR))),
                                      spu_cmpgt(spu_sub(a, spu_splats(0x10000000u)), spu_splats((u32)(0x04000000 - NEAR)))));
            bad = spu_or(spu_and(bad, run), broken);
            if (__builtin_expect(spu_extract(spu_orx(bad), 0) == 0, 1))
            {
                /* those that are silent get no samples, and nobody finds them again */
                fast = spu_cmpgt(ratio, spu_splats((u32)STREAM_RATIO)); /* too fast for a stream */
                frames = spu_sel(frames, spu_splats((u32)(STREAM_FRAMES + 1)), spu_andc(fast, spu_cmpgt(frames, STREAM_FRAMES)));
                most = spu_sel(most, spu_and(frames, run), spu_cmpgt(spu_and(frames, run), most));
                frames = spu_sl(spu_sel(spu_splats((u32)NOWHERE), frames, run), 4);
                size = spu_and(size, run);
                inside = spu_add(size, spu_rlmaskqwbyte(size, -4));
                inside = spu_add(inside, spu_rlmaskqwbyte(inside, -8));
                place = spu_add(spu_add(spu_splats((u32)in), spu_rlmaskqwbyte(inside, -4)), spu_and(a, 8));
                {
                    const vec_uint4 pb = spu_add(spu_splats((u32)p - VOICE_BYTES), behind), skips = spu_sl(skip, 4), to = spu_add(cur, more);
                    turn(&pb, &place, &skips, &sum, x);
                    turn(&none, &ratio, &to, &full, y);
                }
#define ONE(k)                                                                                                                 \
                {                                                                                                              \
                    vec_uint4 *same = (vec_uint4 *)((u8 *)s_same + spu_extract(frames, k));                                    \
                    ((vec_uint4 *)v)[2 * (k)] = x[k];                                                                          \
                    ((vec_uint4 *)v)[2 * (k) + 1] = spu_shuffle(*same, y[k], linked);                                          \
                    *same = spu_promote((u32)(v + (k)), 0);                                                                    \
                }
                ONE(0)
                ONE(1)
                ONE(2)
                ONE(3)
#undef ONE
                ea = spu_sel(spu_splats((u32)s_ram), spu_splats((u32)s_ram2), spu_cmpgt(a, spu_splats(0x0FFFFFFFu)));
                ea = spu_add(ea, spu_andc(a, spu_splats(15u)));
                wanted = spu_extract(spu_gather(run), 0);
                {
                    const vec_uint4 l0 = spu_shuffle(size, ea, s_up), l1 = spu_shuffle(size, ea, s_low);
                    const vec_uint4 e0 = spu_shuffle(l0, l1, s_wanted[wanted][0]), e1 = spu_shuffle(l0, l1, s_wanted[wanted][1]);
                    const vec_uchar16 *behindThem = s_behind[count & 1];
                    vec_uint4 *order = s_order + (count >> 1);
                    order[0] = spu_shuffle(order[0], e0, behindThem[0]);
                    order[1] = spu_shuffle(e0, e1, behindThem[1]);
                    order[2] = spu_shuffle(e1, e1, behindThem[1]);
                }
                count += spu_extract(spu_cntb((vec_uchar16)spu_promote(wanted, 0)), 3);
                in += spu_extract(inside, 3);
                v += 4;
                n += 4;
                first = at + 4 * VOICE_BYTES;
                at = spu_extract(next, 3);
                if (__builtin_expect(count - sent >= 16, 0)) SEND();
                if (__builtin_expect((in > s_room->in + sizeof(s_room->in) - 4 * MOST_IN) | (v > s_room->fast + MAX_VOICES - 4), 0)) FINISH();
                continue;
            }
            single = 4; /* one of them is special: one after the other */
        }
        if (single) single--;
        {
            vec_ushort8 *pb = (vec_ushort8 *)(at + toLs);
            const vec_ushort8 q0 = pb[0], q7 = pb[Q_POSITION], q10 = pb[Q_STATE];
            const vec_uint4 w = (vec_uint4)spu_shuffle(q7, q0, where);
            u32 cur, end, ratio, frac, skip, sum, samples, all, full, frames, to, a, size;
            first = at + VOICE_BYTES; /* what lies before that is not the same in memory any more */
            n++;
            at = spu_extract((vec_uint4)q0, 0);
            if (spu_extract(pb[Q_MIXER], 0) != 1) continue;

            cur = spu_extract(w, 0);
            end = spu_extract(w, 1) & 0x3FFFFFFF;
            ratio = spu_extract((vec_uint4)spu_rlqwbyte(q10, 6), 0);
            frac = spu_extract(q10, NEW(W_FRAC) - 80);
            skip = (cur & 15) - 2;
            sum = frac + (ratio << 5) + (ratio << 6);
            samples = sum >> 16;
            all = skip + samples;
            full = all * 4682 >> 16; /* / 14 */
            frames = (all + 13) * 4682 >> 16;
            to = cur + samples + 2 * full;
            a = cur >> 1 & ~7u;
            size = ((a & 8) + 8 * full + 8 + 15) & ~15u;
            /* the same questions as above */
            if (((spu_extract(w, 2) & 15) != 0) | ((spu_extract(w, 3) & 0xFFFF) == 2) | (skip > 13) | (ratio > MOST_RATIO_FAST) | (samples < 2) |
                (end - cur < to - cur) | (a - s_block.ram + NEAR < s_block.bytes + NEAR) |
                ((a > 0x01800000 - NEAR) & (a - 0x10000000 > 0x04000000 - NEAR)))
            {
                if (mixed_up((const u16 *)pb))
                {
                    FINISH();
                    spe_wait(TAG_VOICES);
                }
                s_winAt = NO_WINDOW;
                wii_voice((u16 *)pb, 0, WII_FRAME);
                put_voice(pb, Q_MIXER, Q_ALL);
                continue;
            }
            if (ratio > STREAM_RATIO && frames <= STREAM_FRAMES) frames = STREAM_FRAMES + 1;
            v->pb = pb;
            v->in = in + (a & 8);
            v->skip = 16 * skip;
            v->sum = sum;
            v->link = spu_extract(s_same[frames], 0);
            v->ratio = ratio;
            v->cur = to;
            v->full = full;
            s_same[frames] = spu_promote((u32)v, 0);
            {
                const u32 ea = (u32)(a < 0x10000000 ? s_ram : s_ram2) + (a & ~15u);
                const vec_uint4 element = spu_shuffle(spu_promote(size, 0), spu_promote(ea, 0), words);
                s_order[count >> 1] = spu_shuffle(s_order[count >> 1], element, s_behind[count & 1][0]);
            }
            v++;
            in += size;
            count++;
            most = spu_sel(most, spu_splats(frames), spu_cmpgt(spu_splats(frames), most));
            if (count - sent >= 16) SEND();
            if (in > s_room->in + sizeof(s_room->in) - 4 * MOST_IN || v > s_room->fast + MAX_VOICES - 4) FINISH();
        }
    }
    FINISH();
    spe_wait(TAG_VOICES);
    no_block();
    take_back();
#undef SEND
#undef FINISH
}

static void wii_setup(u32 a)
{
    u16 init[3 * MAX_BUFS];
    u32 b, i;
    get_words(init, a, 3 * MAX_BUFS);
    for (b = 0; b < MAX_BUFS; b++)
    {
        s32 v = (s32)hilo(init + 3 * b), d = v ? (s16)init[3 * b + 2] : 0;
        vec_int4 x = spu_add(spu_splats(v), spu_mulo((vec_short8)spu_splats(d), (vec_short8)s_steps)), y, step = spu_splats(8 * d);
        vec_int4 *o = (vec_int4 *)bus(b);
        y = spu_add(x, spu_splats(4 * d));
        for (i = 0; i < WII_FRAME / 4; i += 4, x = spu_add(x, step), y = spu_add(y, step))
        {
            o[i] = x;
            o[i + 1] = y;
            x = spu_add(x, step);
            y = spu_add(y, step);
            o[i + 2] = x;
            o[i + 3] = y;
        }
    }
}

/* The volume of an effect or of the output, sliding from the one before. Gives 0 if it is 1 all the time */
static const u16 *slide(Kept *k, u32 which, u32 to)
{
    static u16 vol[WII_FRAME] ALIGNED(16);
    u16 *kept = (u16 *)(k->raw + k->off) + which;
    u32 last = *kept;
    if (last != to)
    {
        *kept = (u16)to;
        k->changed |= 1u << which;
    }
    else if (to == 0x8000)
        return 0;
    ramp(vol, last, to);
    return vol;
}

static void add_louder(s32 *out, const s32 *in, const u16 *vol)
{
    if (vol) add_scaled(out, in, vol, WII_FRAME);
    else add(out, in, WII_FRAME);
}

/* The commands in front of the voices do not write anything, so all that they need can come at the same time, and the voices with it */
static void wii_early(const u16 *cl)
{
    u32 i = 0, k;
    for (k = 0; k < EARLY && cl[i] < 3; k++, i += 3)
        if (cl[i]) fetch_early(k, hilo(cl + i + 1), 4 * WII_FRAME);
        else fetch_early(k, hilo(cl + i + 1), 6 * MAX_BUFS);
    if (cl[i] == 4 && hilo(cl + i + 1) && !(cl[i + 2] & 15) && range_ok(hilo(cl + i + 1), 2 * W_WORDS)) fetch_block(hilo(cl + i + 1));
}

static void wii_list(void)
{
    static const u8 none[64] ALIGNED(16);
    const u16 *cl = s_list, *vol;
    const s32 *in;
    u32 i = 0, guard = 0, voices = 0, k, old = old_wii(), n = WII_FRAME;
    s_gap = old ? 0 : 5;
    s_voiceWords = old || s_crc == 0xD9C4BF34u || s_crc == 0xADBC06BDu ? W_WORDS - 6 - s_gap : W_WORDS - s_gap;
    s_biquad = s_crc == 0x347112BAu || s_crc == 0x4CC52064u ? 0xFFFF : 0;
    s_filters = spu_insert(0u, spu_insert(0u, spu_insert(s_biquad, spu_splats(0xFFFFu), 1), 2), 3);
    s_buses = spu_insert((u32)s_more, spu_promote((u32)s_buf, 0), 1);
    no_block();
    if (!old) wii_early(cl);
    while (guard++ < 4096 && i < 1024 - 16)
    {
        u32 cmd = cl[i++];
        if (old)
        {
            if (cmd == 4)
            {
                voices = hilo(cl + i);
                i += 2;
                continue;
            }
            if (cmd == 5)
            {
                settle();
                wii_voices(voices);
                continue;
            }
            if (cmd > 5) cmd--;
        }
        switch (cmd)
        {
        case 0x00: wii_setup(hilo(cl + i)); i += 2; break;
        case 0x01:
        case 0x02:
            in = samples_at(hilo(cl + i), n);
            for (k = 0; k < 2; k++)
                if (cmd == 1) add(bus(k), in, n);
                else subtract(bus(k), in, n);
            i += 2;
            break;
        case 0x03:
            in = samples_at(hilo(cl + i), 2 * n);
            add(bus(0), in, n);
            subtract(bus(1), in + n, n);
            i += 2;
            break;
        case 0x04:
            settle();
            wii_voices(hilo(cl + i));
            i += 2;
            break;
        case 0x05: case 0x06: case 0x07: /* an effect: hand the voices' part out, take the last result */
        {
            u32 aux = cmd - 5, to = hilo(cl + i + 1);
            vol = slide(&s_aux, aux, cl[i]);
            if (to)
                for (k = 0; k < 3; k++) put_samples(bus(3 + 3 * aux + k), to + k * n * 4, n);
            in = samples_at(hilo(cl + i + 3), 3 * n);
            for (k = 0; k < 3; k++) add_louder(bus(k), in + k * n, vol);
            i += 5;
            break;
        }
        case 0x08: case 0x09:
        {
            u32 aux = cmd - 8, to = hilo(cl + i + 1);
            static const u8 dest[4] = { 0, 1, 2, 9 };
            for (k = 0; k < 3; k++) put_samples(bus(3 + 3 * aux + k), to + k * n * 4, n);
            put_samples(bus(aux ? 11 : 10), hilo(cl + i + 3), n);
            vol = slide(&s_aux, aux, cl[i]);
            settle();
            for (k = 0; k < 4; k++) add_louder(bus(dest[k]), samples_at(hilo(cl + i + 5 + 2 * k), n), vol);
            i += 13;
            break;
        }
        case 0x0A: compressor(cl[i], cl[i + 1], hilo(cl + i + 2)); i += 4; break;
        case 0x0B: case 0x0C:
        {
            u32 v = old || s_crc == 0xD9C4BF34u ? 0x8000 : cl[i++];
            vol = slide(&s_main, 0, v);
            put_samples(bus(2), hilo(cl + i), n);
            if (cmd == 0x0C) put_samples(bus(9), hilo(cl + i) + n * 4, n);
            put_stereo(hilo(cl + i + 2), vol);
            i += 4;
            break;
        }
        case 0x0D: /* the speakers of the remotes: silent */
            for (k = 0; k < 4; k++)
            {
                u32 a = hilo(cl + i + 2 * k);
                if (range_ok(a, 36)) put_later(none + (a & 15), a, 36);
            }
            i += 8;
            break;
        default: return; /* 0x0E is the end */
        }
    }
}

/* --- GameCube --- */

/* two bits for each of main l r s, aux A l r s, aux B l r s: on, ramp */
static u32 gc_mix_control(u32 m)
{
    enum { ML = 1, MR = 4, MS = 16, AL = 64, AR = 256, AS = 1024, BL = 4096, BR = 16384, BS = 65536, RAMPS = 0x2AAAA };
    u32 r = 0;
    if (s_crc == OLD_GC_AX)
    {
        r = ML | MR;
        if (m & 0x10)
        {
            if ((m & 6) == 0) r |= BL | BR;
            if ((m & 7) == 1) r |= AL | AR | AS;
        }
        else
        {
            if (m & 1) r |= AL | AR;
            if (m & 2) r |= BL | BR;
            if (m & 4)
            {
                r |= MS;
                if (r & AL) r |= AS;
                if (r & BL) r |= BS;
            }
        }
        if (m & 8) r |= RAMPS;
        return r;
    }
    if (m & 0x0001) r |= ML;
    if (m & 0x0002) r |= MR;
    if (m & 0x0004) r |= MS;
    if (m & 0x0008) r |= 2 * (ML | MR | MS);
    if (m & 0x0010) r |= AL;
    if (m & 0x0020) r |= AR;
    if (m & 0x0040) r |= 2 * (AL | AR);
    if (m & 0x0080) r |= AS;
    if (m & 0x0100) r |= 2 * AS;
    if (m & 0x0200) r |= BL;
    if (m & 0x0400) r |= BR;
    if (m & 0x0800) r |= 2 * (BL | BR);
    if (m & 0x1000) r |= BS;
    if (m & 0x2000) r |= 2 * BS;
    return r;
}

static void gc_voice(u16 *pb, u32 from, u32 count)
{
    /* in the order of the volumes in the voice */
    static const u8 order[9] = { 0, 1, 3, 4, 6, 7, 8, 2, 5 };
    static const u8 dpop[9] = { 0, 3, 1, 4, 2, 5, 8, 6, 7 };
    static s32 x[32] ALIGNED(16);
    u32 mc, k;
    if (pb[G_RUNNING] != 1) return;
    voice_samples(pb, &s_gcLayout, x, count);
    pb[G_VOL] = volume(x, count, pb[G_VOL], pb[G_VOL + 1], 1);
    if (pb[G_LPF]) low_pass(x, count, pb + G_LPF);
    mc = gc_mix_control(pb[G_MIX_CONTROL]);
    for (k = 0; k < 9; k++)
    {
        u32 on = mc >> (2 * order[k]);
        if (on & 1) mix(bus(order[k]) + from, x, count, pb + G_MIXER + 2 * k, pb + G_DPOP + dpop[k], on & 2);
    }
}

static void gc_voices(u32 at)
{
    u16 *pb = s_voice;
    u32 n = 0, k, gap = s_crc == OLD_GC_AX ? G_LOOP_COUNTER - G_LPF : 0, words = G_WORDS - gap;
    settle();
    while (at && n++ < 512)
    {
        u16 updates[64];
        u8 *raw;
        const u16 *w;
        u32 ms, i, j;
        if (!range_ok(at, 2 * G_WORDS)) return;
        raw = spe_get(s_voiceIo, ram_at(at), 2 * words, TAG_IN);
        w = (const u16 *)raw;
        for (k = 0, i = 0; k < 5; k++) i |= w[G_UPDATE_COUNTS + k];
        if (w[G_RUNNING] != 1 && !i)
        {
            at = hilo(w);
            continue;
        }
        memcpy(pb, w, 2 * G_LPF);
        memset(pb + G_LPF, 0, 2 * gap);
        memcpy(pb + G_LPF + gap, w + G_LPF, 2 * (words - G_LPF));
        if (i) get_words(updates, hilo(pb + G_UPDATES), 64);
        for (ms = 0; ms < 5; ms++)
        {
            u32 start = 0, count = pb[G_UPDATE_COUNTS + ms];
            for (j = 0; j < ms; j++) start += pb[G_UPDATE_COUNTS + j];
            if (i && start < 32 && count <= 32 - start)
                for (k = start; k < start + count; k++)
                    if (updates[2 * k] < G_WORDS) pb[updates[2 * k]] = updates[2 * k + 1];
            gc_voice(pb, 32 * ms, 32);
        }
        memcpy(raw, pb, 2 * G_LPF);
        memcpy(raw + 2 * G_LPF, pb + G_LPF + gap, 2 * (words - G_LPF));
        spe_put(raw, ram_at(at), 2 * (G_LOOP_COUNTER + 1 - gap)); /* the last word that changes. A game may keep something else behind it, and write it just now */
        at = hilo(pb + G_NEXT);
    }
}

static void gc_download(u32 a, u32 b)
{
    get_samples(s_in, a, GC_FRAME);
    add(bus(b), s_in, GC_FRAME);
}

static void gc_list(void)
{
    enum { MAIN = 0, AUXA = 3, AUXB = 6 };
    u16 *cl = s_list;
    u32 i = 0, guard = 0, voices = 0, a1, a2, b, j, k;
    const u32 n = GC_FRAME, bytes = GC_FRAME * 4;
    while (guard++ < 4096 && i < 512 - 16)
    {
        u32 cmd = cl[i++];
        switch (cmd)
        {
        case 0x00:
        {
            u16 init[27];
            get_words(init, hilo(cl + i), 27);
            for (b = 0; b < 9; b++)
            {
                s32 v = (s32)hilo(init + 3 * b), d = v ? (s16)init[3 * b + 2] : 0;
                vec_int4 x = spu_add(spu_splats(v), spu_mulo((vec_short8)spu_splats(d), (vec_short8)s_steps)), *o = (vec_int4 *)bus(b);
                for (k = 0; k < n / 4; k++, x = spu_add(x, spu_splats(4 * d))) o[k] = x;
            }
            i += 2;
            break;
        }
        case 0x01:
            a1 = hilo(cl + i);
            for (b = 0; b < 3; b++)
                for (j = 0; j < 3; j++, a1 += bytes)
                {
                    static u16 vol[GC_FRAME] ALIGNED(16);
                    for (k = 0; k < n; k++) vol[k] = cl[i + 2 + b];
                    get_samples(s_in, a1, n);
                    add_scaled(bus(b * 3 + j), s_in, vol, n);
                }
            i += 5;
            break;
        case 0x02: voices = hilo(cl + i); i += 2; break;
        case 0x03: gc_voices(voices); break;
        case 0x04: case 0x05:
            a1 = hilo(cl + i);
            a2 = hilo(cl + i + 2);
            i += 4;
            if (a1)
                for (k = 0; k < 3; k++) put_samples(bus((cmd == 0x04 ? AUXA : AUXB) + k), a1 + k * bytes, n);
            for (k = 0; k < 3; k++) gc_download(a2 + k * bytes, MAIN + k);
            break;
        case 0x06:
            for (k = 0; k < 3; k++) put_samples(bus(MAIN + k), hilo(cl + i) + k * bytes, n);
            i += 2;
            break;
        case 0x07: case 0x11:
            get_samples(bus(1), hilo(cl + i), n);
            memset(bus(0), 0, bytes);
            memset(bus(2), 0, bytes);
            if (cmd == 0x11) subtract(bus(0), bus(1), n);
            else add(bus(0), bus(1), n);
            i += 2;
            break;
        case 0x08: i += 10; break;
        case 0x09:
            for (k = 0; k < 3; k++) gc_download(hilo(cl + i) + k * bytes, MAIN + k);
            i += 2;
            break;
        case 0x0A: case 0x0B: case 0x0C: break;
        case 0x0D:
            k = cl[i + 2] >= 512 ? 511 : cl[i + 2] ? cl[i + 2] : 1;
            get_words(cl, hilo(cl + i), k);
            i = 0;
            break;
        case 0x0E:
            put_samples(bus(2), hilo(cl + i), n);
            put_stereo(hilo(cl + i + 2), 0);
            i += 4;
            break;
        case 0x10:
            a1 = hilo(cl + i);
            a2 = hilo(cl + i + 2);
            for (k = 0; k < 2; k++) put_samples(bus(AUXB + k), a1 + k * bytes, n);
            for (k = 0; k < 2; k++)
            {
                get_samples(bus(AUXB + k), a2 + k * bytes, n);
                add(bus(MAIN + k), bus(AUXB + k), n);
            }
            i += 4;
            break;
        case 0x12: compressor(cl[i], cl[i + 1], hilo(cl + i + 2)); i += 4; break;
        case 0x13:
            for (k = 0; k < 3; k++) put_samples(bus(AUXA + k), hilo(cl + i) + k * bytes, n);
            put_samples(bus(AUXB + 2), hilo(cl + i + 2), n);
            gc_download(hilo(cl + i + 4), 0);
            gc_download(hilo(cl + i + 6), 1);
            gc_download(hilo(cl + i + 8), AUXB);
            gc_download(hilo(cl + i + 10), AUXB + 1);
            i += 12;
            break;
        default: return; /* 0x0F is the end */
        }
    }
}

static void put_back(Kept *k, u32 size)
{
    u32 i;
    for (i = 0; k->changed; i++, k->changed >>= 1)
        if (k->changed & 1) mfc_put(k->raw + k->off + size * i, k->ea + size * i, size, TAG_OUT, 0, 0), s_out |= 1;
}

void spe_ax(const SpeJob *job)
{
    static u8 raw[1024 * 2 + 32] ALIGNED(128);
    u32 bytes, words = job->arg[1], a = job->arg[0], off, k;
    int inPlace = !((u32)job->ea[2] & 15);
    spe_wait_value(job->doneEa, job->doneValue - 1);

    s_ram = job->ea[0];
    s_ram2 = job->ea[6];
    s_aram = job->ea[1];
    s_crc = job->arg[2];
    s_wii = job->arg[3] != 0;
    s_mask = s_wii ? 0x1FFFFFFFu : 0x01FFFFFFu;
    s_frame = s_wii ? WII_FRAME : GC_FRAME;
    bytes = (s_wii ? MAX_BUFS : 9) * s_frame * 4;
    s_winAt = NO_WINDOW;
    for (k = 0; k < EARLY; k++) s_early[k].bytes = 0;
    if (words >= (s_wii ? 1024u : 512u)) words = s_wii ? 1023 : 511;
    if (!words) words = 1;

    /* all at once: the list, the buffers, what the list before has left */
    off = a & 15;
    if (range_ok(a, 2 * words)) mfc_get(raw, ram_at(a) - off, (off + 2 * words + 15) & ~15u, TAG_IN, 0, 0);
    else memset(raw, 0, off + 2 * words);
    mfc_get(inPlace ? (void *)s_buf : (void *)s_raw, job->ea[2] & ~15ull, inPlace ? bytes : bytes + 16, TAG_IN, 0, 0);
    keep(&s_main, job->ea[3], s_wii ? 2 : 0);
    keep(&s_aux, job->ea[4], s_wii ? 6 : 0);
    keep(&s_pos, job->ea[5], 4);
    spe_wait(TAG_IN);
    memcpy(s_list, raw + off, 2 * words);
    s_list[words] = 0xFFFF; /* a list without an end */
    if (!inPlace) memcpy(s_buf, s_raw + ((u32)job->ea[2] & 15), bytes);

    if (s_wii) wii_list();
    else gc_list();

    if (inPlace) mfc_put(s_buf, job->ea[2], bytes, TAG_OUT, 0, 0), s_out |= 1;
    put_back(&s_main, 2);
    put_back(&s_aux, 2);
    put_back(&s_pos, 4);
    settle();
    spe_wait(TAG_EARLY); /* a list can end before it has used all of that */
    if (!inPlace) spe_put(s_buf, job->ea[2], bytes);
}
