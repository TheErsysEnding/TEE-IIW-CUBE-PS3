// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Added for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#include "cx_hle_axfx.h"

#include <string.h>

#include "../common/cx_endian.h"
#include "../hw/cx_hw.h"

/* A product and a sum are two steps with a rounding each. Fused into one instruction they would give other bits */
#if defined(_MSC_VER)
#pragma fp_contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off", "unroll-loops")
#endif

#if defined(__GNUC__)
typedef float Vec __attribute__((vector_size(16)));
enum { LANES = 4 };
#else
typedef float Vec;
enum { LANES = 1 };
#endif

/* A line of the cache for later. The PPU forgets a dcbt while its other thread runs, but no load: here into vector register v, for which nobody waits.
   So the address has to be one that may be read */
#if defined(__ALTIVEC__) && defined(__lv2ppu__)
#define FETCH(v, p) __asm__ __volatile__("lvx " #v ",0,%0" : : "r"(p) : "v" #v)
#elif defined(__GNUC__)
#define FETCH(v, p) __builtin_prefetch(p)
#else
#define FETCH(v, p) ((void)(p))
#endif

/* One result takes a dozen cycles, but a new one can be started in every cycle: so eight vectors at a time */
#define EIGHT(DO) DO(0) DO(1) DO(2) DO(3) DO(4) DO(5) DO(6) DO(7)

enum
{
    FRAME = 96, CHANNELS = 3, COMBS = 3, PASSES = 2,

    /* the memory of the effect, in words */
    R_EARLY = 0, R_EARLY_POS = 3, R_EARLY_LEN = 6, R_EARLY_COEF = 8, R_AHEAD = 11, R_AHEAD_POS = 14, R_AHEAD_LEN = 15, R_COMB = 17,
    R_COMB_POS = 26, R_COMB_LEN = 29, R_COMB_COEF = 35, R_PASS = 38, R_PASS_POS = 44, R_PASS_LEN = 46, R_LAST = 50, R_LAST_POS = 53,
    R_LAST_LEN = 56, R_PASS_COEF = 62, R_LOW = 63, R_LOW_COEF = 66, R_STATE = 67, R_CROSS = 75, R_FUSED = 77, R_BUS_IN = 78,
    R_BUS_OUT = 79, R_GAIN = 80, R_SEND = 81, R_WORDS = 82, /* the bigger one: S_WORDS has to be less */

    /* the function: how long it is, and which of its words load the five constants, relative to r2 */
    CODE_FIRST = 0x9421FF90, CODE_WORDS = 329, CODE_ONE = 32, CODE_FUSED = 36, CODE_CROSS = 40, CODE_BIAS = 46, CODE_ZERO = 113,

    /* what the game's CPU would have executed: all of it, and what is not always there */
    INSNS = 42490, INSNS_BUS_IN = 6 + 6 * CHANNELS * FRAME, INSNS_BUS_OUT = 3 + 21 * FRAME, INSNS_AHEAD = (5 * CHANNELS + 5) * FRAME
};

/* The same for the library's smaller reverb: one echo that feeds itself, two combs, an all-pass, the low pass, a second all-pass */
enum
{
    S_EARLY = 0, S_EARLY_POS = 3, S_EARLY_LEN = 4, S_EARLY_COEF = 6, S_AHEAD = 7, S_AHEAD_POS = 10, S_AHEAD_LEN = 11, S_COMB = 13,
    S_COMB_POS = 19, S_COMB_LEN = 21, S_COMB_COEF = 25, S_PASS = 27, S_PASS_POS = 33, S_PASS_LEN = 35, S_PASS_COEF = 39, S_LOW = 40,
    S_LOW_COEF = 43, S_STATE = 44, S_ECHO = 52, S_FUSED = 53, S_BUS_IN = 54, S_BUS_OUT = 55, S_GAIN = 56, S_SEND = 57, S_WORDS = 58,
    S_COMBS = 2,

    S_CODE_FIRST = 0x9421FFA0, S_CODE_WORDS = 219, S_CODE_ONE = 35, S_CODE_FUSED = 39, S_CODE_BIAS = 51,

    S_INSNS = 25405, S_INSNS_BUS_IN = 6 + 6 * CHANNELS * FRAME, S_INSNS_BUS_OUT = 6 + 9 * CHANNELS * FRAME,
    S_INSNS_AHEAD = (3 * CHANNELS + 5) * FRAME
};

typedef union Frame
{
    Vec v[FRAME / LANES];
    float f[FRAME];
    u32 w[FRAME];
    s32 i[FRAME];
} Frame;

/* A factor for all lanes. Set long before it is used: a value that is still on its way to memory cannot be loaded as a vector */
typedef union Factor
{
    Vec v;
    float f[4];
} Factor;

typedef struct Line
{
    u8 *at; /* in the guest's memory, words */
    u32 len, pos;
} Line;

/* Everything one call needs, checked and found in our memory */
typedef struct Reverb
{
    u32 w[R_WORDS];
    u8 *work, *data[CHANNELS], *in[CHANNELS], *send[CHANNELS];
    u32 hasIn, hasOut, hasAhead;
    Factor echo[3], comb[COMBS], pass, low, late, cross, outGain, sendGain;
    float lowAgain;
    Line early[CHANNELS], ahead[CHANNELS], combs[CHANNELS][COMBS], passes[CHANNELS][PASSES], last[CHANNELS];
} Reverb;

/* Over the words of the function, without what is different in every game */
static const u64 s_reverbHash = 0xDEB90356D723DBE3ull, s_smallHash = 0xC5D0F52F60271ECDull;

CxAxfxStats g_cxAxfxStats;

/* --- between the guest's memory and a frame --- */

#if defined(__ALTIVEC__) && defined(__lv2ppu__)
typedef int IVec __attribute__((vector_size(16)));
typedef __vector signed char BVec;

static CX_INLINE IVec vec_in(const u8 *p, long at)
{
    return (IVec)__builtin_altivec_lvlx(at, p) | (IVec)__builtin_altivec_lvrx(at + 16, p);
}

static CX_INLINE void vec_out(IVec v, u8 *p, long at)
{
    __builtin_altivec_stvlx((BVec)v, at, p);
    __builtin_altivec_stvrx((BVec)v, at + 16, p);
}
#define WHOLE_VECTORS 1
#endif

/* A whole frame has to lie on a quadword on our side, for a part it does not matter */
static void words_in(u32 *to, const u8 *from, u32 n)
{
    u32 i = 0;
#if defined(WHOLE_VECTORS)
    if (n == FRAME)
    {
        IVec *v = (IVec *)to;
        for (i = 0; i < FRAME / 4; i++) v[i] = vec_in(from, 16 * i);
        return;
    }
    for (; i + 4 <= n; i += 4) vec_out(vec_in(from, 4 * i), (u8 *)to, 4 * i);
#endif
    for (; i < n; i++) to[i] = cx_load_be32(from + 4 * i);
}

static void words_out(u8 *to, const u32 *from, u32 n)
{
    u32 i = 0;
#if defined(WHOLE_VECTORS)
    if (n == FRAME)
    {
        const IVec *v = (const IVec *)from;
        for (i = 0; i < FRAME / 4; i++) vec_out(v[i], to, 16 * i);
        return;
    }
    for (; i + 4 <= n; i += 4) vec_out(vec_in((const u8 *)from, 4 * i), to, 4 * i);
#endif
    for (; i < n; i++) cx_store_be32(to + 4 * i, from[i]);
}

/* The lines of the cache with the words p[0] .. p[FRAME - 1]: no more than four */
static void frame_fetch(const u8 *p)
{
    FETCH(16, p);
    FETCH(17, p + 128);
    FETCH(18, p + 256);
    FETCH(19, p + 4 * FRAME - 4);
}

static CX_INLINE float to_float(s32 i) { return (float)i; }

static CX_INLINE s32 to_int(float f) /* as fctiwz does it */
{
    if (f >= 2147483648.0f) return 0x7FFFFFFF;
    if (!(f >= -2147483648.0f)) return (s32)0x80000000u;
    return (s32)f;
}

static void to_floats(Frame *f)
{
    u32 n;
#if defined(WHOLE_VECTORS)
    for (n = 0; n < FRAME / 4; n++) f->v[n] = __builtin_altivec_vcfsx((IVec)f->v[n], 0);
#else
    for (n = 0; n < FRAME; n++) f->f[n] = to_float(f->i[n]);
#endif
}

/* A frame leaves as numbers, wherever it goes to */
static void ints_out(u8 *to, const Frame *f, const Factor *gain)
{
    u32 n;
#if defined(WHOLE_VECTORS)
    const Vec g = gain->v;
    const IVec least = { (s32)0x80000000u, (s32)0x80000000u, (s32)0x80000000u, (s32)0x80000000u };
    for (n = 0; n < FRAME / 4; n += 8, to += 16 * 8)
    {
#define DO(i) const Vec v##i = f->v[n + i] * g;
        EIGHT(DO)
#undef DO
#define DO(i) const IVec k##i = (IVec)__builtin_altivec_vcmpeqfp(v##i, v##i); /* what is no number becomes the least of all, and not 0 */
        EIGHT(DO)
#undef DO
#define DO(i) const IVec w##i = (__builtin_altivec_vctsxs(v##i, 0) & k##i) | (least & ~k##i);
        EIGHT(DO)
#undef DO
#define DO(i) vec_out(w##i, to, 16 * i);
        EIGHT(DO)
#undef DO
    }
#else
    for (n = 0; n < FRAME; n++) cx_store_be32(to + 4 * n, (u32)to_int(f->f[n] * gain->f[0]));
#endif
}

/* --- delay lines --- */

/* What a line gives back during this frame. One that is shorter gives its len values, the others go into it first */
static void line_read(const Line *l, u32 pos, Frame *f)
{
    u32 n = l->len < FRAME ? l->len : (u32)FRAME, first = l->len - pos;
    if (first > n) first = n;
    words_in(f->w, l->at + 4 * pos, first);
    if (first < n) words_in(f->w + first, l->at, n - first);
}

/* What goes into it. In a short line the last len values stay */
static void line_write(const Line *l, u32 pos, const Frame *f)
{
    u32 skip = l->len < FRAME ? FRAME - l->len : 0, n = FRAME - skip, first;
    pos = (pos + skip) % l->len;
    first = l->len - pos < n ? l->len - pos : n;
    words_out(l->at + 4 * pos, f->w + skip, first);
    if (first < n) words_out(l->at, f->w + skip + first, n - first);
}

static CX_INLINE u32 line_wrap(u32 at, u32 bytes)
{
    while (at >= bytes) at -= bytes;
    return at;
}

/* What line_read() will need. In the memory of the line and nowhere else, see FETCH */
static void line_fetch(const Line *l, u32 pos)
{
    const u32 bytes = 4 * l->len, at = 4 * pos;
    const u8 *p0 = l->at + at, *p1 = l->at + line_wrap(at + 128, bytes), *p2 = l->at + line_wrap(at + 256, bytes);
    const u8 *p3 = l->at + line_wrap(at + 4 * FRAME - 4, bytes);
    FETCH(12, p0);
    FETCH(13, p1);
    FETCH(14, p2);
    FETCH(15, p3);
}

/* The values from .. to - 1 have gone into a short line: they come out of it again len values later */
static void line_again(u32 len, Frame *out, const Frame *in, u32 from, u32 to)
{
    u32 n;
    for (n = from; n < to && n + len < FRAME; n++) out->w[n + len] = in->w[n];
}

static CX_INLINE u32 line_step(u32 len) { return len >= FRAME ? (u32)FRAME : len & ~3u; }

/* The line gives back old values, they are added to the sum (or start it), and with c they go into the line again, together with the input */
static CX_INLINE void feed_back(const Line *l, const Frame *in, Frame *sum, Vec c, const int start)
{
    CX_ALIGN(16) Frame old, now;
    const u32 step = line_step(l->len);
    u32 from, to, n;
    line_read(l, l->pos, &old);
    for (from = 0; from < FRAME; from = to)
    {
        to = from + step < FRAME ? from + step : (u32)FRAME;
        for (n = from / LANES; n + 8 <= to / LANES; n += 8)
        {
#define DO(i) const Vec v##i = old.v[n + i], t##i = in->v[n + i] + v##i * c, s##i = start ? v##i : sum->v[n + i] + v##i;
            EIGHT(DO)
#undef DO
#define DO(i) now.v[n + i] = t##i; sum->v[n + i] = s##i;
            EIGHT(DO)
#undef DO
        }
        for (; n < to / LANES; n++)
        {
            const Vec v = old.v[n];
            sum->v[n] = start ? v : sum->v[n] + v;
            now.v[n] = in->v[n] + v * c;
        }
        if (step < FRAME) line_again(l->len, &old, &now, from, to);
    }
    line_write(l, l->pos, &now);
}

static void comb(const Line *l, const Frame *in, Frame *sum, Vec c) { feed_back(l, in, sum, c, 0); }
#if !defined(WHOLE_VECTORS)
static void first_comb(const Line *l, const Frame *in, Frame *sum, Vec c) { feed_back(l, in, sum, c, 1); }
#endif

static void allpass(const Line *l, Frame *y, Vec c)
{
    CX_ALIGN(16) Frame old, now;
    const u32 step = line_step(l->len);
    u32 from, to, n;
    line_read(l, l->pos, &old);
    for (from = 0; from < FRAME; from = to)
    {
        to = from + step < FRAME ? from + step : (u32)FRAME;
        for (n = from / LANES; n + 8 <= to / LANES; n += 8)
        {
#define DO(i) const Vec v##i = old.v[n + i], t##i = y->v[n + i] + v##i * c;
            EIGHT(DO)
#undef DO
#define DO(i) const Vec o##i = v##i - t##i * c;
            EIGHT(DO)
#undef DO
#define DO(i) now.v[n + i] = t##i; y->v[n + i] = o##i;
            EIGHT(DO)
#undef DO
        }
        for (; n < to / LANES; n++)
        {
            const Vec v = old.v[n], t = y->v[n] + v * c;
            now.v[n] = t;
            y->v[n] = v - t * c;
        }
        if (step < FRAME) line_again(l->len, &old, &now, from, to);
    }
    line_write(l, l->pos, &now);
}

/* --- the function --- */

int cx_axfx_match(const u8 *code, u32 bytes)
{
    u64 h = 0xCBF29CE484222325ull;
    u32 k, first, words;
    if (bytes < CODE_WORDS * 4 || cx_load_be32(code + 4) != 0x7C0802A6u) return 0;
    first = cx_load_be32(code);
    if (first != (u32)CODE_FIRST && first != (u32)S_CODE_FIRST) return 0;
    words = first == (u32)CODE_FIRST ? CODE_WORDS : S_CODE_WORDS;
    for (k = 0; k < words; k++)
    {
        u32 w = cx_load_be32(code + 4 * k);
        if ((w >> 26) == 18) w &= 0xFC000003u;                                               /* a call: every game has it somewhere else */
        else if (((w >> 26) == 48 || (w >> 26) == 50) && ((w >> 16) & 31) == 2) w &= 0xFFFF0000u; /* a constant: so are they */
        h = (h ^ w) * 0x100000001B3ull;
    }
    return h == (first == (u32)CODE_FIRST ? s_reverbHash : s_smallHash);
}

/* A range of words where the game sees it, as long as its memory lies where it always does */
static u8 *host(CxSystem *s, u32 ea, u32 words)
{
    const u32 mask = ~((1u << CX_BAT_SHIFT) - 1), phys = ea & 0x3FFFFFFFu, bytes = words * 4, last = phys + bytes - 1;
    u32 a, b;
    if ((ea & 3) || ea < 0x80000000u || !words || words > 0x100000 || !cx_bus_ram_range(phys, bytes)) return NULL;
    a = s->cpu.dbat[ea >> CX_BAT_SHIFT];
    b = s->cpu.dbat[(ea + bytes - 1) >> CX_BAT_SHIFT];
    if ((~(a & b) & CX_BAT_VALID) | (((a ^ phys) | (b ^ last)) & mask)) return NULL;
    return s->bus.ram + phys;
}

/* The same for many small ranges: most of them lie in the 128 KB of the one before */
typedef struct Near
{
    CxSystem *s;
    u32 page; /* its number, ~0: none yet */
    u8 *at;
} Near;

static CX_INLINE u8 *host_near(Near *h, u32 ea, u32 words)
{
    const u32 size = 1u << CX_BAT_SHIFT, off = ea & (size - 1);
    u8 *p;
    if (ea >> CX_BAT_SHIFT == h->page && words - 1 < (size - off) / 4 && !(ea & 3)) return h->at + off;
    p = host(h->s, ea, words);
    if (p)
    {
        h->page = ea >> CX_BAT_SHIFT;
        h->at = p - off;
    }
    return p;
}

static float as_float(u32 w)
{
    float f;
    memcpy(&f, &w, 4);
    return f;
}

static void set(Factor *a, float f) { a->f[0] = a->f[1] = a->f[2] = a->f[3] = f; }

static int factors(CxSystem *s, u32 pc, Reverb *r)
{
    static const u16 at[5] = { CODE_ONE, CODE_FUSED, CODE_CROSS, CODE_ZERO, CODE_BIAS };
    const u8 *code = host(s, pc, CODE_WORDS);
    u32 v[6], i;
    if (!code) return 0;
    for (i = 0; i < 5; i++)
    {
        const u8 *p = host(s, s->cpu.gpr[2] + (u32)(s32)(s16)cx_load_be32(code + 4 * at[i]), i == 4 ? 2 : 1);
        if (!p) return 0;
        v[i] = cx_load_be32(p);
        if (i == 4) v[5] = cx_load_be32(p + 4);
    }
    for (i = 0; i < 3; i++) set(&r->echo[i], as_float(r->w[R_EARLY_COEF + i]));
    for (i = 0; i < COMBS; i++) set(&r->comb[i], as_float(r->w[R_COMB_COEF + i]));
    set(&r->pass, as_float(r->w[R_PASS_COEF]));
    r->lowAgain = as_float(r->w[R_LOW_COEF]);
    set(&r->low, as_float(v[0]) - r->lowAgain);
    set(&r->late, as_float(v[1]) * as_float(r->w[R_FUSED]));
    set(&r->cross, as_float(v[2]) * as_float(r->w[R_CROSS]));
    set(&r->outGain, as_float(r->w[R_GAIN]));
    set(&r->sendGain, as_float(r->w[R_SEND]));
    return v[0] == 0x3F800000u && v[3] == 0 && v[4] == 0x43300000u && v[5] == 0x80000000u;
}

static CX_INLINE int line(Near *h, Line *l, u32 ea, u32 pos, u32 len, u32 least)
{
    l->len = len;
    l->pos = pos;
    l->at = len >= least && pos < len ? host_near(h, ea, len) : NULL;
    return l->at != NULL;
}

/* The three channels of a buffer */
static int channels(Near *h, u32 ea, u8 **at)
{
    const u8 *p = host_near(h, ea, CHANNELS);
    u32 ch;
    for (ch = 0; ch < CHANNELS; ch++)
        if (!p || (at[ch] = host_near(h, cx_load_be32(p + 4 * ch), FRAME)) == NULL) return 0;
    return 1;
}

static int look(CxSystem *s, Reverb *r)
{
    CxGekko *c = &s->cpu;
    const u32 *w = r->w;
    Near h = { s, ~0u, NULL };
    u32 ch, k;
    if ((c->fpscr & 3) || (r->work = host(s, c->gpr[4], R_WORDS)) == NULL) return 0;
    FETCH(12, r->work + 128);
    FETCH(13, r->work + 256);
    FETCH(14, r->work + 4 * R_WORDS - 4);
    words_in(r->w, r->work, R_WORDS);
    r->hasIn = w[R_BUS_IN];
    r->hasOut = w[R_BUS_OUT];
    r->hasAhead = w[R_AHEAD_LEN];
    if (w[R_STATE] || w[R_EARLY_LEN] < FRAME || !factors(s, c->pc, r) || !channels(&h, c->gpr[3], r->data)) return 0;
    if (r->hasIn && !channels(&h, r->hasIn, r->in)) return 0;
    if (r->hasOut && !channels(&h, r->hasOut, r->send)) return 0;
    if (w[R_EARLY_POS] >= w[R_EARLY_LEN] || w[R_EARLY_POS + 1] >= w[R_EARLY_LEN]) return 0;
    for (ch = 0; ch < CHANNELS; ch++)
    {
        if (!line(&h, &r->early[ch], w[R_EARLY + ch], w[R_EARLY_POS + 2], w[R_EARLY_LEN], 4)) return 0;
        if (r->hasAhead && !line(&h, &r->ahead[ch], w[R_AHEAD + ch], w[R_AHEAD_POS], w[R_AHEAD_LEN], 4)) return 0;
        for (k = 0; k < COMBS; k++)
            if (!line(&h, &r->combs[ch][k], w[R_COMB + COMBS * ch + k], w[R_COMB_POS + k], w[R_COMB_LEN + k], 4)) return 0;
        for (k = 0; k < PASSES; k++)
            if (!line(&h, &r->passes[ch][k], w[R_PASS + PASSES * ch + k], w[R_PASS_POS + k], w[R_PASS_LEN + k], 4)) return 0;
        if (!line(&h, &r->last[ch], w[R_LAST + ch], w[R_LAST_POS + ch], w[R_LAST_LEN + ch], 4)) return 0;
    }
    return 1;
}

/* The new samples of a channel, as numbers */
static void samples(const Reverb *r, u32 ch, Frame *x)
{
    CX_ALIGN(16) Frame more;
    u32 n;
    words_in(x->w, r->data[ch], FRAME);
    if (r->hasIn)
    {
        words_in(more.w, r->in[ch], FRAME);
        for (n = 0; n < FRAME; n++) x->w[n] += more.w[n];
    }
    to_floats(x);
}

/* What a channel begins with */
static void channel_fetch(const Reverb *r, u32 ch)
{
    frame_fetch(r->data[ch]);
    if (r->hasIn) frame_fetch(r->in[ch]);
    if (r->hasAhead) line_fetch(&r->ahead[ch], r->ahead[ch].pos);
}

static void through_ahead(const Reverb *r, u32 ch, const Frame *x, Frame *late)
{
    u32 n;
    line_read(&r->ahead[ch], r->ahead[ch].pos, late);
    for (n = 0; n + r->hasAhead < FRAME; n++) late->w[n + r->hasAhead] = x->w[n];
    line_write(&r->ahead[ch], r->ahead[ch].pos, x);
}

/* Up to the low pass: the early echoes of a channel, and what comes out of the combs and the first two all-passes */
static void first_half(const Reverb *r, u32 ch, Frame *echo, Frame *y)
{
    const u32 *w = r->w, len = w[R_EARLY_LEN];
    const Vec c0 = r->echo[0].v, c1 = r->echo[1].v, c2 = r->echo[2].v, low = r->low.v;
    CX_ALIGN(16) Frame x, tap[3], late;
    const Frame *in = &x;
    u32 k, n;
    if (!ch) channel_fetch(r, 0);
    for (k = 0; k < 3; k++) line_fetch(&r->early[ch], w[R_EARLY_POS + k]);
    for (k = 0; k < COMBS; k++) line_fetch(&r->combs[ch][k], r->combs[ch][k].pos);
    for (k = 0; k < PASSES; k++) line_fetch(&r->passes[ch][k], r->passes[ch][k].pos);

    samples(r, ch, &x);
    if (ch + 1 < CHANNELS) channel_fetch(r, ch + 1);

    /* the new samples go to the place of the third echo, right after it was read; the other two may be close behind */
    for (k = 0; k < 3; k++)
    {
        const u32 behind = (r->early[ch].pos + len - w[R_EARLY_POS + k]) % len;
        line_read(&r->early[ch], w[R_EARLY_POS + k], &tap[k]);
        if (behind)
            for (n = behind; n < FRAME; n++) tap[k].w[n] = x.w[n - behind];
    }
    line_write(&r->early[ch], r->early[ch].pos, &x);
    for (n = 0; n < FRAME / LANES; n += 8)
    {
#define DO(i) const Vec e##i = c0 * tap[0].v[n + i] + c1 * tap[1].v[n + i] + c2 * tap[2].v[n + i];
        EIGHT(DO)
#undef DO
#define DO(i) echo->v[n + i] = e##i;
        EIGHT(DO)
#undef DO
    }

    if (r->hasAhead)
    {
        through_ahead(r, ch, &x, &late);
        in = &late;
    }
    memset(y->f, 0, sizeof(y->f));
    for (k = 0; k < COMBS; k++) comb(&r->combs[ch][k], in, y, r->comb[k].v);
    for (k = 0; k < PASSES; k++) allpass(&r->passes[ch][k], y, r->pass.v);
    for (n = 0; n < FRAME / LANES; n++) y->v[n] = low * y->v[n];
}

/* Every value needs the one before it, so the three channels go side by side */
static void low_pass(const Reverb *r, u32 at, Frame *y)
{
    const float g = r->lowAgain;
    float a = as_float(r->w[at]), b = as_float(r->w[at + 1]), d = as_float(r->w[at + 2]);
    u32 n, ch;
    for (n = 0; n < FRAME; n++)
    {
        a = y[0].f[n] + g * a;
        b = y[1].f[n] + g * b;
        d = y[2].f[n] + g * d;
        y[0].f[n] = a;
        y[1].f[n] = b;
        y[2].f[n] = d;
    }
    for (ch = 0; ch < CHANNELS; ch++) cx_store_be32(r->work + 4 * (at + ch), y[ch].w[FRAME - 1]);
}

static void give_out(const Reverb *r, const Frame *y)
{
    u32 ch;
    for (ch = 0; ch < CHANNELS; ch++) ints_out(r->data[ch], &y[ch], &r->outGain);
    for (ch = 0; ch < CHANNELS && r->hasOut; ch++) ints_out(r->send[ch], &y[ch], &r->sendGain);
}

static void second_half(const Reverb *r, const Frame *echo, Frame *y)
{
    const Vec late = r->late.v, cross = r->cross.v;
    u32 ch, n;
    for (ch = 0; ch < CHANNELS; ch++)
    {
        allpass(&r->last[ch], &y[ch], r->pass.v);
        for (n = 0; n < FRAME / LANES; n += 8)
        {
#define DO(i) const Vec e##i = y[ch].v[n + i] * late + echo[ch].v[n + i];
            EIGHT(DO)
#undef DO
#define DO(i) y[ch].v[n + i] = e##i;
            EIGHT(DO)
#undef DO
        }
    }
    for (n = 0; n < FRAME / LANES; n++) /* a bit of every channel goes to the other two */
    {
        const Vec a = y[0].v[n], b = y[1].v[n], d = y[2].v[n];
        const Vec o0 = a + (b + d) * cross, o1 = b + (a + d) * cross, o2 = d + (a + b) * cross;
        y[0].v[n] = o0;
        y[1].v[n] = o1;
        y[2].v[n] = o2;
    }
    give_out(r, y);
}

/* Where a line stands after this frame. Returns how often it started over: that is one more instruction every time */
static u32 step_on(const Reverb *r, u32 pos, u32 len)
{
    const u32 p = r->w[pos] + FRAME;
    cx_store_be32(r->work + 4 * pos, p % r->w[len]);
    return p / r->w[len];
}

static u32 steps_on(const Reverb *r)
{
    u32 k, insns = INSNS + (r->hasIn ? INSNS_BUS_IN : 0) + (r->hasOut ? INSNS_BUS_OUT : 0);
    for (k = 0; k < 3; k++) insns += step_on(r, R_EARLY_POS + k, R_EARLY_LEN);
    if (r->hasAhead) insns += step_on(r, R_AHEAD_POS, R_AHEAD_LEN) + INSNS_AHEAD;
    for (k = 0; k < COMBS; k++) insns += step_on(r, R_COMB_POS + k, R_COMB_LEN + k);
    for (k = 0; k < PASSES; k++) insns += step_on(r, R_PASS_POS + k, R_PASS_LEN + k);
    for (k = 0; k < CHANNELS; k++) insns += step_on(r, R_LAST_POS + k, R_LAST_LEN + k);
    return insns;
}

static void mark(CxSystem *s, const u8 *at, u32 words) { cx_bus_mark(&s->bus, (u32)(at - s->bus.ram), 4 * words); }

/* Whoever keeps copies of the guest's memory learns what has changed, as from every store of the game */
static void marks(CxSystem *s, const Reverb *r)
{
    u32 ch, k;
    mark(s, r->work, R_WORDS);
    for (ch = 0; ch < CHANNELS; ch++)
    {
        mark(s, r->data[ch], FRAME);
        if (r->hasOut) mark(s, r->send[ch], FRAME);
        mark(s, r->early[ch].at, r->early[ch].len);
        if (r->hasAhead) mark(s, r->ahead[ch].at, r->ahead[ch].len);
        for (k = 0; k < COMBS; k++) mark(s, r->combs[ch][k].at, r->combs[ch][k].len);
        for (k = 0; k < PASSES; k++) mark(s, r->passes[ch][k].at, r->passes[ch][k].len);
        mark(s, r->last[ch].at, r->last[ch].len);
    }
}

/* --- the smaller one --- */

#if defined(WHOLE_VECTORS)
/* A part of a frame that stays in registers from the samples to the first all-pass. Lines of this length and more give back only what went into them in
   an earlier block: so all old values can be taken out before the new ones go to their places */
enum { BLOCK = 32, BLOCKS = FRAME / BLOCK, S_LEAST = BLOCK };
#else
enum { S_LEAST = 4 };
#endif

static int small_look(CxSystem *s, Reverb *r)
{
    CxGekko *c = &s->cpu;
    const u32 *w = r->w;
    const u8 *code = host(s, c->pc, S_CODE_WORDS), *one, *fused, *bias;
    Near h = { s, ~0u, NULL };
    u32 ch, k;
    if (!code || (c->fpscr & 3) || (r->work = host(s, c->gpr[4], S_WORDS)) == NULL) return 0;
    FETCH(12, r->work + 128);
    FETCH(13, r->work + 4 * S_WORDS - 4);
    FETCH(14, code + 4 * S_CODE_ONE);
    FETCH(15, code + 4 * S_CODE_BIAS);
    words_in(r->w, r->work, S_WORDS);
    one = host_near(&h, c->gpr[2] + (u32)(s32)(s16)cx_load_be32(code + 4 * S_CODE_ONE), 1);
    fused = host_near(&h, c->gpr[2] + (u32)(s32)(s16)cx_load_be32(code + 4 * S_CODE_FUSED), 1);
    bias = host_near(&h, c->gpr[2] + (u32)(s32)(s16)cx_load_be32(code + 4 * S_CODE_BIAS), 2);
    if (!one || !fused || !bias || cx_load_be32(bias) != 0x43300000u || cx_load_be32(bias + 4) != 0x80000000u) return 0;
    r->hasIn = w[S_BUS_IN];
    r->hasOut = w[S_BUS_OUT];
    r->hasAhead = w[S_AHEAD_LEN];
    if (w[S_STATE] || !channels(&h, c->gpr[3], r->data) || (r->hasIn && !channels(&h, r->hasIn, r->in)) ||
        (r->hasOut && !channels(&h, r->hasOut, r->send))) return 0;
    for (ch = 0; ch < CHANNELS; ch++)
    {
        if (!line(&h, &r->early[ch], w[S_EARLY + ch], w[S_EARLY_POS], w[S_EARLY_LEN], S_LEAST)) return 0;
        if (r->hasAhead && !line(&h, &r->ahead[ch], w[S_AHEAD + ch], w[S_AHEAD_POS], w[S_AHEAD_LEN], S_LEAST)) return 0;
        for (k = 0; k < S_COMBS; k++)
            if (!line(&h, &r->combs[ch][k], w[S_COMB + S_COMBS * ch + k], w[S_COMB_POS + k], w[S_COMB_LEN + k], S_LEAST)) return 0;
        for (k = 0; k < PASSES; k++)
            if (!line(&h, &r->passes[ch][k], w[S_PASS + PASSES * ch + k], w[S_PASS_POS + k], w[S_PASS_LEN + k], S_LEAST)) return 0;
#if defined(WHOLE_VECTORS)
        if (ch) continue;
        FETCH(12, r->early[0].at + 4 * r->early[0].pos);
        if (r->hasAhead) FETCH(13, r->ahead[0].at + 4 * r->ahead[0].pos);
        FETCH(14, r->combs[0][0].at + 4 * r->combs[0][0].pos);
        FETCH(15, r->combs[0][1].at + 4 * r->combs[0][1].pos);
        FETCH(16, r->passes[0][0].at + 4 * r->passes[0][0].pos);
        FETCH(17, r->data[0]);
        if (r->hasIn) FETCH(18, r->in[0]);
#endif
    }
    set(&r->echo[0], as_float(w[S_EARLY_COEF]));
    set(&r->echo[1], as_float(cx_load_be32(fused)) * as_float(w[S_ECHO]));
    for (k = 0; k < S_COMBS; k++) set(&r->comb[k], as_float(w[S_COMB_COEF + k]));
    set(&r->pass, as_float(w[S_PASS_COEF]));
    r->lowAgain = as_float(w[S_LOW_COEF]);
    set(&r->low, as_float(cx_load_be32(one)) - r->lowAgain);
    set(&r->late, as_float(cx_load_be32(fused)) * as_float(w[S_FUSED]));
    set(&r->outGain, as_float(w[S_GAIN]));
    set(&r->sendGain, as_float(w[S_SEND]));
    return 1;
}

static u32 small_steps(const Reverb *r)
{
    u32 k, insns = S_INSNS + (r->hasIn ? S_INSNS_BUS_IN : 0) + (r->hasOut ? S_INSNS_BUS_OUT : 0) + step_on(r, S_EARLY_POS, S_EARLY_LEN);
    if (r->hasAhead) insns += step_on(r, S_AHEAD_POS, S_AHEAD_LEN) + S_INSNS_AHEAD;
    for (k = 0; k < S_COMBS; k++) insns += step_on(r, S_COMB_POS + k, S_COMB_LEN + k);
    for (k = 0; k < PASSES; k++) insns += step_on(r, S_PASS_POS + k, S_PASS_LEN + k);
    return insns;
}

static void small_marks(CxSystem *s, const Reverb *r)
{
    u32 ch, k;
    mark(s, r->work, S_WORDS);
    for (ch = 0; ch < CHANNELS; ch++)
    {
        mark(s, r->data[ch], FRAME);
        if (r->hasOut) mark(s, r->send[ch], FRAME);
        mark(s, r->early[ch].at, r->early[ch].len);
        if (r->hasAhead) mark(s, r->ahead[ch].at, r->ahead[ch].len);
        for (k = 0; k < S_COMBS; k++) mark(s, r->combs[ch][k].at, r->combs[ch][k].len);
        for (k = 0; k < PASSES; k++) mark(s, r->passes[ch][k].at, r->passes[ch][k].len);
    }
}

#if defined(WHOLE_VECTORS)

typedef union Block
{
    Vec v[BLOCK / 4];
    u32 w[BLOCK];
} Block;

/* Where a line stands during the frame */
typedef struct Run
{
    u8 *p, *end;     /* the next value, the end of the line */
    u32 bytes, far;  /* of all of it; ~0, or 0 if it may start over more than once in a frame */
} Run;

/* EARLY, AHEAD: this one only if there is a line ahead. The second all-pass comes after the low pass, so it is not among them */
enum { EARLY, AHEAD, COMB, PASS = COMB + S_COMBS, RUNS };

static void run_start(Run *r, const Line *l)
{
    r->bytes = 4 * l->len;
    r->p = l->at + 4 * l->pos;
    r->end = l->at + r->bytes;
    r->far = l->len >= FRAME ? ~0u : 0;
}

static __attribute__((noinline)) u8 *run_split(const Run *r, Block *copy)
{
    const u32 n = (u32)(r->end - r->p) / 4;
    words_in(copy->w, r->p, n);
    words_in(copy->w + n, r->end - r->bytes, BLOCK - n);
    return (u8 *)copy->w;
}

static __attribute__((noinline)) void run_join(const Run *r, const Block *copy)
{
    const u32 n = (u32)(r->end - r->p) / 4;
    words_out(r->p, copy->w, n);
    words_out(r->end - r->bytes, copy->w + n, BLOCK - n);
}

/* The next block in one piece: where it is, or a copy if the line starts over within it */
static CX_INLINE u8 *run_open(const Run *r, Block *copy)
{
    return r->end - r->p >= 4 * BLOCK ? r->p : run_split(r, copy);
}

/* All of it has been replaced */
static CX_INLINE void run_close(Run *r, const u8 *q, const Block *copy)
{
    if (q != r->p) run_join(r, copy);
    r->p += 4 * BLOCK;
    if (r->p >= r->end) r->p -= r->bytes;
}

/* The byte that comes at (less than a frame) bytes from here on, for FETCH */
static CX_INLINE const u8 *run_at(const Run *r, u32 at)
{
    const u8 *p = r->p + (at & r->far);
    return p - (r->bytes & ~(u32)((s64)(p - r->end) >> 63));
}

static void fetch_runs(const Reverb *r, u32 ch, const Run *run, u32 at)
{
    FETCH(12, run_at(&run[EARLY], at));
    if (r->hasAhead) FETCH(13, run_at(&run[AHEAD], at));
    FETCH(14, run_at(&run[COMB], at));
    FETCH(15, run_at(&run[COMB + 1], at));
    FETCH(16, run_at(&run[PASS], at));
    FETCH(17, r->data[ch] + at);
    if (r->hasIn) FETCH(18, r->in[ch] + at);
}

static void fetch_last(const Run *last, u32 at)
{
    FETCH(12, run_at(&last[0], at));
    FETCH(13, run_at(&last[1], at));
    FETCH(14, run_at(&last[2], at));
}

/* Everything a channel has in front of the low pass */
static void small_channel(const Reverb *r, u32 ch, Run *run, const Run *next, const Run *last, Frame *echo, Frame *y)
{
    const Vec cEcho = r->echo[0].v, cComb0 = r->comb[0].v, cComb1 = r->comb[1].v, cPass = r->pass.v, low = r->low.v;
    const u8 *data = r->data[ch], *in = r->hasIn ? r->in[ch] : NULL;
    CX_ALIGN(16) Block copy;
    u32 b;
    for (b = 0; b < BLOCKS; b++)
    {
        Vec *const e = echo->v + BLOCK / 4 * b, *const out = y->v + BLOCK / 4 * b;
        u8 *q;

        /* Two blocks ahead. A block has its last value in a line of the cache where the blocks before it have not been; the first one needs that of its
           first value as well */
        if (!b) fetch_runs(r, ch, run, 4 * FRAME - 4);
        if (next) fetch_runs(r, ch + 1, next, b ? 4 * BLOCK * b - 4 : 0);
        else fetch_last(last, b ? 4 * BLOCK * b - 4 : 0);

#define DO(i) IVec n##i = vec_in(data, 16 * i);
        EIGHT(DO)
#undef DO
        data += 4 * BLOCK;
        if (in)
        {
#define DO(i) n##i = __builtin_altivec_vadduwm(n##i, vec_in(in, 16 * i));
            EIGHT(DO)
#undef DO
            in += 4 * BLOCK;
        }
#define DO(i) Vec x##i = __builtin_altivec_vcfsx(n##i, 0);
        EIGHT(DO)
#undef DO

        q = run_open(&run[EARLY], &copy);
        {
#define DO(i) const Vec o##i = (Vec)vec_in(q, 16 * i);
            EIGHT(DO)
#undef DO
#define DO(i) const Vec t##i = x##i + o##i * cEcho; e[i] = o##i;
            EIGHT(DO)
#undef DO
#define DO(i) vec_out((IVec)t##i, q, 16 * i);
            EIGHT(DO)
#undef DO
        }
        run_close(&run[EARLY], q, &copy);

        if (r->hasAhead)
        {
            q = run_open(&run[AHEAD], &copy);
#define DO(i) const Vec o##i = (Vec)vec_in(q, 16 * i);
            EIGHT(DO)
#undef DO
#define DO(i) vec_out((IVec)x##i, q, 16 * i); x##i = o##i;
            EIGHT(DO)
#undef DO
            run_close(&run[AHEAD], q, &copy);
        }

        q = run_open(&run[COMB], &copy);
#define DO(i) Vec s##i = (Vec)vec_in(q, 16 * i);
        EIGHT(DO)
#undef DO
#define DO(i) const Vec u##i = x##i + s##i * cComb0;
        EIGHT(DO)
#undef DO
#define DO(i) vec_out((IVec)u##i, q, 16 * i);
        EIGHT(DO)
#undef DO
        run_close(&run[COMB], q, &copy);

        q = run_open(&run[COMB + 1], &copy);
        {
#define DO(i) const Vec o##i = (Vec)vec_in(q, 16 * i);
            EIGHT(DO)
#undef DO
#define DO(i) const Vec t##i = x##i + o##i * cComb1; s##i = s##i + o##i;
            EIGHT(DO)
#undef DO
#define DO(i) vec_out((IVec)t##i, q, 16 * i);
            EIGHT(DO)
#undef DO
        }
        run_close(&run[COMB + 1], q, &copy);

        q = run_open(&run[PASS], &copy);
        {
#define DO(i) const Vec o##i = (Vec)vec_in(q, 16 * i);
            EIGHT(DO)
#undef DO
#define DO(i) const Vec t##i = s##i + o##i * cPass;
            EIGHT(DO)
#undef DO
#define DO(i) vec_out((IVec)t##i, q, 16 * i);
            EIGHT(DO)
#undef DO
#define DO(i) const Vec z##i = o##i - t##i * cPass;
            EIGHT(DO)
#undef DO
#define DO(i) out[i] = low * z##i;
            EIGHT(DO)
#undef DO
        }
        run_close(&run[PASS], q, &copy);
    }
}

/* A block of a channel behind the low pass */
static void small_end(const Reverb *r, Run *last, const Vec *echo, Vec *y)
{
    const Vec c = r->pass.v, first = r->echo[1].v, second = r->late.v;
    CX_ALIGN(16) Block copy;
    u8 *q = run_open(last, &copy);
#define DO(i) const Vec o##i = (Vec)vec_in(q, 16 * i);
    EIGHT(DO)
#undef DO
#define DO(i) const Vec t##i = y[i] + o##i * c;
    EIGHT(DO)
#undef DO
#define DO(i) vec_out((IVec)t##i, q, 16 * i);
    EIGHT(DO)
#undef DO
#define DO(i) const Vec z##i = o##i - t##i * c;
    EIGHT(DO)
#undef DO
#define DO(i) y[i] = echo[i] * first + z##i * second;
    EIGHT(DO)
#undef DO
    run_close(last, q, &copy);
}

static u32 small_reverb(CxSystem *s, Reverb *r)
{
    CX_ALIGN(16) Frame echo[CHANNELS], y[CHANNELS];
    Run run[CHANNELS][RUNS], last[CHANNELS];
    u32 ch, k, b;
    for (ch = 0; ch < CHANNELS; ch++)
    {
        run_start(&run[ch][EARLY], &r->early[ch]);
        if (r->hasAhead) run_start(&run[ch][AHEAD], &r->ahead[ch]);
        for (k = 0; k < S_COMBS; k++) run_start(&run[ch][COMB + k], &r->combs[ch][k]);
        run_start(&run[ch][PASS], &r->passes[ch][0]);
        run_start(&last[ch], &r->passes[ch][1]);
    }
    fetch_runs(r, 0, run[0], 4 * BLOCK - 4);
    fetch_runs(r, 0, run[0], 8 * BLOCK - 4);
    for (ch = 0; ch < CHANNELS; ch++) small_channel(r, ch, run[ch], ch + 1 < CHANNELS ? run[ch + 1] : NULL, last, &echo[ch], &y[ch]);
    fetch_last(last, 4 * FRAME - 4);
    low_pass(r, S_LOW, y);
    for (b = 0; b < FRAME / 4; b += BLOCK / 4) /* not one channel after the other: what was stored just now cannot be loaded yet */
        for (ch = 0; ch < CHANNELS; ch++) small_end(r, &last[ch], echo[ch].v + b, y[ch].v + b);
    give_out(r, y);
    if (s->bus.cardsOn) small_marks(s, r);
    return small_steps(r);
}

#else

static u32 small_reverb(CxSystem *s, Reverb *r)
{
    CX_ALIGN(16) Frame x, late, echo[CHANNELS], y[CHANNELS];
    const Vec low = r->low.v, first = r->echo[1].v, second = r->late.v;
    u32 ch, k, n;
    for (ch = 0; ch < CHANNELS; ch++)
    {
        const Frame *in = &x;
        if (!ch) channel_fetch(r, 0);
        line_fetch(&r->early[ch], r->early[ch].pos);
        for (k = 0; k < S_COMBS; k++) line_fetch(&r->combs[ch][k], r->combs[ch][k].pos);
        for (k = 0; k < PASSES; k++) line_fetch(&r->passes[ch][k], r->passes[ch][k].pos);
        samples(r, ch, &x);
        if (ch + 1 < CHANNELS) channel_fetch(r, ch + 1);
        first_comb(&r->early[ch], &x, &echo[ch], r->echo[0].v);
        if (r->hasAhead)
        {
            through_ahead(r, ch, &x, &late);
            in = &late;
        }
        first_comb(&r->combs[ch][0], in, &y[ch], r->comb[0].v);
        comb(&r->combs[ch][1], in, &y[ch], r->comb[1].v);
        allpass(&r->passes[ch][0], &y[ch], r->pass.v);
        for (n = 0; n < FRAME / LANES; n++) y[ch].v[n] = low * y[ch].v[n];
    }
    low_pass(r, S_LOW, y);
    for (ch = 0; ch < CHANNELS; ch++)
    {
        allpass(&r->passes[ch][1], &y[ch], r->pass.v);
        for (n = 0; n < FRAME / LANES; n++) y[ch].v[n] = echo[ch].v[n] * first + y[ch].v[n] * second;
    }
    give_out(r, y);
    if (s->bus.cardsOn) small_marks(s, r);
    return small_steps(r);
}

#endif

static int small_call(CxSystem *s)
{
    Reverb r;
    if (!small_look(s, &r)) return 0;
    s->cpu.cycles += small_reverb(s, &r);
    return 1;
}

int cx_axfx_call(CxSystem *s)
{
    CX_ALIGN(16) Frame echo[CHANNELS], y[CHANNELS];
    CxGekko *c = &s->cpu;
    const u8 *code = host(s, c->pc, 1);
    Reverb r;
    u32 ch;
    if (code && cx_load_be32(code) == (u32)S_CODE_FIRST)
    {
        const int done = small_call(s);
        if (done) c->pc = c->npc = c->lr;
        if (done) g_cxAxfxStats.calls++;
        else g_cxAxfxStats.left++;
        return done;
    }
    if (!look(s, &r))
    {
        g_cxAxfxStats.left++;
        return 0;
    }
    for (ch = 0; ch < CHANNELS; ch++) first_half(&r, ch, &echo[ch], &y[ch]);
    low_pass(&r, R_LOW, y);
    second_half(&r, echo, y);
    if (s->bus.cardsOn) marks(s, &r);
    c->cycles += steps_on(&r);
    c->pc = c->npc = c->lr;
    g_cxAxfxStats.calls++;
    return 1;
}
