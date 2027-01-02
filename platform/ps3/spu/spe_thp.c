// HarissaCube PS3 Port - the pictures of films (THP) on an SPE
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
//
// Such a picture is a JPEG without the zeros that are stuffed behind every 0xFF there, always with half as many colours in both directions.
// What comes out is to the bit what decode_bytes() in core/system/cx_hle_thp.cpp makes of it. The PPU has read the head already: the job says
// where the tables and the data are.
#include "spe.h"

#define NOINLINE __attribute__((noinline))
#define OFTEN(c) __builtin_expect(!!(c), 1)
#define SELDOM(c) __builtin_expect(!!(c), 0)

typedef vec_uint4 W;
typedef vec_int4 S;
typedef vec_short8 H;
typedef vec_uchar16 B;
typedef vec_float4 F;

enum { AC_BITS = 10, DC_BITS = 8, PART = 1024, PARTS = 4, ROW_MOST = 24 * 1024 };

/* All that is large lies in the room that every job has for itself */
typedef struct Room
{
    W ac[2][1 << AC_BITS], dc[2][1 << DC_BITS]; /* by the next bits: the symbol, see entry() */
    u8 out[2][ROW_MOST]; /* 16 lines of the picture: one is being made, the other one is on its way */
    u8 in[PARTS * PART]; /* a ring */
    W place[3][1 + 64];  /* by 63 - number of the coefficient: its place in the block in bytes, its quantiser */
} Room;
#define ROOM ((Room *)g_speRoom)
typedef char RoomFits[sizeof(Room) <= sizeof(g_speRoom) ? 1 : -1];

/* The codes that are too long for the tables above */
typedef struct { s32 last[17], from[17]; u8 symbol[256]; } Long;
static Long s_long[4]; /* DC 0 and 1, AC 0 and 1 */

/*
 * The six blocks of 16x16 pixels. look: the tables for DC and AC and the places, where the last DC value is. to: the two tiles, the block that comes next,
 * the numbers of the long tables. step: from one unit to the next
 */
typedef struct { W look, to, step; } Block;
static Block s_block[6];
static S s_last[3]; /* the last DC value of each colour, times its quantiser */

static u64 s_in;                 /* where the ring began to read */
static u32 s_inBytes, s_inPart;  /* what there is from there on; the part the reader is in */
static u32 s_at;                 /* the next bit */

static const u8 s_zigzag[64] = { 0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                                 41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                                 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

/* ---- the tables ---- */

/*
 * A symbol with its code of so many bits:
 *   word 0: how far it goes in the block (high half), the bits of the code and of the value behind it (low half)
 *   word 1: a mask for the value (high half), how far to turn the next 32 bits so that the value lies under it
 */
enum { TO_THE_END = 128, NOT_HERE = 1024 };
static inline W entry(u32 bits, u32 symbol, int ac)
{
    const u32 wrong = !ac && symbol > 11, size = ac ? symbol & 15 : wrong ? 1 : symbol, run = symbol >> 4, all = bits + size;
    const u32 far = wrong ? 80 : !ac ? 1 : size || run == 15 ? run + 1 : TO_THE_END; /* a value behind the end of the block means damaged */
    const W e = { far << 16 | all, ((1u << size) - 1) << 16 | ((all + 16) & 31), 0, 0 };
    return e;
}

/* def: how many codes there are of 1 to 16 bits, then their symbols. 0: nonsense, the PPU should have seen that */
static NOINLINE int make_table(W *to, u32 bits, Long *more, const u8 *def, const u8 *end, int ac)
{
    static const W none = { NOT_HERE << 16, 16, 0, 0 };
    W *const last = to + (1 << bits);
    u32 l, i, k = 0, at = 0;
    if (def + 16 > end) return 0;
    for (l = 1; l <= 16; l++)
    {
        const u32 n = def[l - 1];
        if (k + n > 256 || def + 16 + k + n > end || at + (n << (16 - l)) > 65536) return 0;
        more->from[l] = (s32)k - (s32)(at >> (16 - l));
        for (i = 0; i < n; i++, k++)
        {
            const u32 symbol = def[16 + k];
            more->symbol[k] = (u8)symbol;
            if (l <= bits)
            {
                const W e = entry(l, symbol, ac);
                u32 same = 1u << (bits - l);
                do *to++ = e; while (--same);
            }
        }
        at += n << (16 - l);
        more->last[l] = n ? (s32)at - 1 : -1;
    }
    while (to < last) *to++ = none;
    return 1;
}

/* As huff_slow(), for those that are longer than so many bits */
static inline W long_code(u32 next, u32 bits, const Long *t, int ac)
{
    const s32 code = (s32)(next >> 16);
    u32 l;
    for (l = bits + 1; l <= 16; l++)
        if (code <= t->last[l]) return entry(l, t->symbol[(t->from[l] + (code >> (16 - l))) & 255], ac);
    return entry(16, 0, ac);
}

/* ---- the data ---- */

static inline u32 part_tag(u32 part) { return part & 1 ? TAG_AHEAD : TAG_IN; }

static void part_get(u32 part)
{
    const u32 from = part * PART;
    if (from >= s_inBytes) return;
    mfc_get(ROOM->in + from % (PARTS * PART), s_in + from, s_inBytes - from >= PART ? (u32)PART : (s_inBytes - from + 15) & ~15u, part_tag(part), 0, 0);
}

/* It is there. Behind the end there are only zeros */
static void part_have(u32 part)
{
    const u32 from = part * PART;
    spe_wait(part_tag(part));
    if (from + PART > s_inBytes)
    {
        const u32 n = from < s_inBytes ? s_inBytes - from : 0;
        memset(ROOM->in + from % (PARTS * PART) + n, 0, PART - n);
    }
}

/*
 * The part the reader is in and the next two are there, the one after them is on its way: 16x16 pixels have never more than
 * 6 * (27 + 63 * 31) bits, that is less than one and a half parts
 */
static void data_begin(void)
{
    s_inPart = 0;
    part_get(0);
    part_get(1);
    part_have(0);
    part_have(1);
    part_get(2);
    part_have(2);
    part_get(3);
}
static NOINLINE void data_more(void)
{
    while (s_inPart != s_at >> 13)
    {
        s_inPart++;
        part_get(s_inPart + 3);
        part_have(s_inPart + 2);
    }
}

/* ---- the blocks ---- */

#define ALL(x) { x, x, x, x, x, x, x, x }
#define EACH4(f) f(0) f(1) f(2) f(3)

static inline S mul(H a, H b, int odd) { return odd ? spu_mulo(a, b) : spu_mule(a, b); }
static inline S mad(H a, H b, S c, int odd) { return odd ? spu_madd(a, b, c) : spu_mhhadd(a, b, c); }

/*
 * One direction of the IDCT, 4 lines at a time (those in the even or in the odd halfwords). It is the one of the C version with everything
 * multiplied out: modulo 2^32 that is the same, and 16 bits are enough for what goes in
 */
static inline __attribute__((always_inline)) void lines(const H *in, S round, S *out, int odd)
{
    static const H c8192 = ALL(8192), m8192 = ALL(-8192), c10703 = ALL(10703), c4433 = ALL(4433), m10704 = ALL(-10704);
    static const H m11363 = ALL(-11363), c9633 = ALL(9633), m6436 = ALL(-6436), c2260 = ALL(2260), c2261 = ALL(2261);
    static const H m11362 = ALL(-11362), c6437 = ALL(6437), m2259 = ALL(-2259), c11363 = ALL(11363);
    const S a = mad(in[0], c8192, round, odd), p = mad(in[4], c8192, a, odd), m = mad(in[4], m8192, a, odd);
    const S t3 = mad(in[6], c4433, mul(in[2], c10703, odd), odd), t2 = mad(in[6], m10704, mul(in[2], c4433, odd), odd);
    const S o0 = mad(in[1], c2260, mad(in[3], m6436, mad(in[5], c9633, mul(in[7], m11363, odd), odd), odd), odd);
    const S o1 = mad(in[1], c6437, mad(in[3], m11362, mad(in[5], c2261, mul(in[7], c9633, odd), odd), odd), odd);
    const S o2 = mad(in[1], c9633, mad(in[3], m2259, mad(in[5], m11362, mul(in[7], m6436, odd), odd), odd), odd);
    const S o3 = mad(in[1], c11363, mad(in[3], c9633, mad(in[5], c6437, mul(in[7], c2260, odd), odd), odd), odd);
    const S t10 = spu_add(p, t3), t13 = spu_sub(p, t3), t11 = spu_add(m, t2), t12 = spu_sub(m, t2);
    out[0] = spu_add(t10, o3);
    out[7] = spu_sub(t10, o3);
    out[1] = spu_add(t11, o2);
    out[6] = spu_sub(t11, o2);
    out[2] = spu_add(t12, o1);
    out[5] = spu_sub(t12, o1);
    out[3] = spu_add(t13, o0);
    out[4] = spu_sub(t13, o0);
}

/* The coefficients -> two tiles of 8x4 pixels. dc: what the DC value was before */
static inline __attribute__((always_inline)) void idct(const H *in, S dc, B *one, B *two)
{
    static const B middle = { 1, 2, 17, 18, 5, 6, 21, 22, 9, 10, 25, 26, 13, 14, 29, 30 };
    static const B first2 = { 0, 1, 16, 17, 2, 3, 18, 19, 4, 5, 20, 21, 6, 7, 22, 23 }, last2 = { 8, 9, 24, 25, 10, 11, 26, 27, 12, 13, 28, 29, 14, 15, 30, 31 };
    static const B first1 = { 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23 }, last1 = { 8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31 };
    static const B top = { 0, 1, 16, 17, 4, 5, 20, 21, 8, 9, 24, 25, 12, 13, 28, 29 };
    static const B low = { 1, 17, 3, 19, 5, 21, 7, 23, 9, 25, 11, 27, 13, 29, 15, 31 }, high = { 0, 16, 2, 18, 4, 20, 6, 22, 8, 24, 10, 26, 12, 28, 14, 30 };
    const S half = spu_splats(1 << 10), grey = spu_splats((4096 + 128) << 18); /* 4096: so that nothing is negative */
    S x[2][8];
    H a[2][4], b[2][4], c[8];
    B t[4];
    lines(in, spu_add(half, spu_sl(dc, 13)), x[0], 0);
    lines(in, half, x[1], 1);
#define SHIFT(i) x[0][i] = spu_rlmaskqw(x[0][i], -3); x[1][i] = spu_rlmaskqw(x[1][i], -3); /* the bits 11 to 26 of every word are its bytes 1 and 2 now */
    EACH4(SHIFT) SHIFT(4) SHIFT(5) SHIFT(6) SHIFT(7)
#define TWO_ROWS(i) a[0][i] = (H)spu_shuffle(x[0][i], x[0][i + 4], middle); a[1][i] = (H)spu_shuffle(x[1][i], x[1][i + 4], middle);
    EACH4(TWO_ROWS)
#define FOUR_ROWS(k) \
    b[k][0] = spu_shuffle(a[k][0], a[k][2], first2); b[k][1] = spu_shuffle(a[k][1], a[k][3], first2); \
    b[k][2] = spu_shuffle(a[k][0], a[k][2], last2); b[k][3] = spu_shuffle(a[k][1], a[k][3], last2);
    FOUR_ROWS(0) FOUR_ROWS(1)
#define COLUMNS(k) \
    c[k] = spu_shuffle(b[k][0], b[k][1], first2); c[k + 2] = spu_shuffle(b[k][0], b[k][1], last2); \
    c[k + 4] = spu_shuffle(b[k][2], b[k][3], first2); c[k + 6] = spu_shuffle(b[k][2], b[k][3], last2);
    COLUMNS(0) COLUMNS(1)
    lines(c, grey, x[0], 0);
    lines(c, grey, x[1], 1);
#define PIXELS(i) { \
        const B p = (B)spu_rlmaskqw(spu_shuffle(x[0][i], x[1][i], top), -2), q = (B)spu_rlmaskqw(spu_shuffle(x[0][i + 4], x[1][i + 4], top), -2); \
        const B over = spu_and(spu_shuffle(p, q, high), 0x3F), pixels = spu_shuffle(p, q, low); /* over: 16 if it is 0 to 255 */ \
        t[i] = spu_sel((B)spu_cmpgt(over, 16), pixels, spu_cmpeq(over, 16)); }
    EACH4(PIXELS)
    {
        const B even1 = spu_shuffle(t[0], t[2], first1), odd1 = spu_shuffle(t[1], t[3], first1);
        const B even2 = spu_shuffle(t[0], t[2], last1), odd2 = spu_shuffle(t[1], t[3], last1);
        one[0] = spu_shuffle(even1, odd1, first1);
        one[1] = spu_shuffle(even1, odd1, last1);
        two[0] = spu_shuffle(even2, odd2, first1);
        two[1] = spu_shuffle(even2, odd2, last1);
    }
}

/*
 * What a block may have in it, as the sum of all squares: then 16 bits are enough everywhere (what the first direction of the IDCT gives is
 * never more than 4 * sqrt(8 * sum)). No picture of 8 bits a pixel comes near it: that is 1024 * 1024, and as much again for its quantisers
 */
#define SUM_MOST 8.0e6f

/*
 * n units of 16x16 pixels, fewer if the reader has come to the next part or something is wrong. Returns how many are left.
 * The state of a block is one word: 63 - number of the next coefficient (high half), the bits that are there minus 32 (low half): as long as
 * none of the two is negative the next symbol can come
 */
static u32 s_wrong, s_much; /* a code that cannot be; a block with too much in it */
static NOINLINE u32 units(u32 n)
{
    static H block[8 + 1]; /* and one row for what goes nowhere */
    static const W nowhere = { 128, 0, 0, 0 };
    static const B splat = { 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1 };
    static const S only = { -1, 0, 0, 0 };
    const H none = spu_splats((s16)0);
    const W signs = spu_splats(0x80008000u);
    const qword in = si_from_ptr(ROOM->in), ring = si_from_uint(PARTS * PART - 16), rows = si_from_ptr(block);
    const F most = spu_splats(SUM_MOST);
    Block *b = s_block;
    W wrong = spu_splats(0u), much = spu_splats(0u), next, e, st, value, place, look = b->look;
    F sum;
    qword ac, places;
    u32 at = s_at, end;

/* The next 121 to 128 bits. end: where the reader is when all but 32 of them are used */
#define FILL(count) do { \
        const qword byte_ = (qword)spu_rlmask(spu_promote(at, 0), -3), in_ = si_andi(byte_, 15); \
        const qword a_ = si_lqx(in, si_and(byte_, ring)), b_ = si_lqx(in, si_and(si_ai(byte_, 16), ring)); \
        next = (W)si_shlqbi(si_or(si_shlqby(a_, in_), si_rotqmby(b_, si_ai(in_, -16))), si_from_uint(at)); \
        end = (at & ~7u) + 96; \
        st = spu_promote((u32)(count) << 16 | (96 - (at & 7)), 0); \
    } while (0)
#define LOOK_DC(table) (W)si_lqx((qword)(table), (qword)spu_rlmask(next, DC_BITS - 28))
#define LOOK_AC() (W)si_lqx(ac, (qword)spu_rlmask(next, AC_BITS - 28))

/* A value goes to its place */
#define STORE(value, place) do { \
        const S d_ = spu_mule((H)value, (H)place); \
        const F f_ = spu_convtf(d_, 0); \
        const qword old_ = si_lqx((qword)place, rows), to_ = si_chx((qword)place, rows); \
        sum = spu_madd(f_, f_, sum); \
        si_stqx(si_shufb(si_rotqbyi((qword)d_, 4), old_, to_), (qword)place, rows); \
    } while (0)

/* The symbol of e; the value of the one before it is stored meanwhile. others: what is missing in the bits of the value; one that begins with a 0 is negative */
#define SYMBOL(e, value, place, e2, value2, place2) do { \
        W turned_, bits_, others_; \
        STORE(value, place); \
        st = (W)spu_sub((H)st, (H)e); \
        turned_ = spu_rl((W)si_rotqmbyi((qword)next, -4), (S)e); \
        bits_ = spu_and(turned_, e); \
        others_ = spu_andc(e, turned_); \
        value2 = (W)spu_sel(spu_sub(0, (H)others_), (H)bits_, spu_cmpgt((H)bits_, (H)others_)); \
        place2 = (W)si_lqx(places, (qword)spu_rlmask(st, -12)); \
        next = (W)si_shlqbi(si_shlqbybi((qword)next, (qword)e), (qword)e); \
        e2 = LOOK_AC(); \
    } while (0)
#define ENOUGH() spu_extract(spu_and(st, signs), 0)

    FILL(63);
    e = LOOK_DC(look);
    for (;;)
    {
        s32 count;
        ac = si_rotqbyi((qword)look, 4);
        places = si_rotqbyi((qword)look, 8);
        value = spu_splats(0u);
        place = nowhere;
        sum = spu_splats(0.0f);
    symbols:
        for (;;)
        {
            W e2, value2, place2;
            SYMBOL(e, value, place, e2, value2, place2);
            if (SELDOM(ENOUGH()))
            {
                e = e2, value = value2, place = place2;
                break;
            }
            SYMBOL(e2, value2, place2, e, value, place);
            if (SELDOM(ENOUGH())) break;
        }
        count = (s32)spu_extract(st, 0) >> 16;
        if (SELDOM(count >= 0))
        {
            /* it only needs more bits */
            at = end - (u32)spu_extract(spu_extend((H)st), 0);
            FILL(count);
            e = LOOK_AC();
            goto symbols;
        }
        if (SELDOM(count < -NOT_HERE / 2))
        {
            /* a long code */
            const u32 tables = spu_extract(b->to, 3), window = spu_extract(next, 0);
            e = count + NOT_HERE == 63 ? long_code(window, DC_BITS, &s_long[tables >> 8], 0) : long_code(window, AC_BITS, &s_long[tables & 255], 1);
            st = spu_add(st, spu_promote((u32)NOT_HERE << 16, 0));
            value = spu_splats(0u);
            place = nowhere;
            goto symbols;
        }
        {
            /* The block is complete. The last symbol was its last coefficient, or the end of it, or it lies behind: only without a value that is allowed */
            const W whole = (W)spu_shuffle((B)spu_cmpeq((H)st, -1), (B)spu_cmpeq((H)st, -1), splat);
            const W to = b->to;
            B *const one = (B *)spu_extract(to, 0), *const two = (B *)spu_extract(to, 1);
            S *const last = (S *)spu_extract(look, 3);
            const S before = *last;
            S dc;
            F f;
            H row[8];
            wrong = spu_or(wrong, spu_nor(whole, (W)spu_cmpeq((H)value, 0)));
            place = spu_sel(nowhere, place, whole);
            STORE(value, place);
            at = end - (u32)spu_extract(spu_extend((H)st), 0);
            b->to = spu_add(to, b->step);
            b = (Block *)spu_extract(to, 2);
            look = b->look;
            FILL(63);
            e = LOOK_DC(look);
            row[0] = block[0], row[1] = block[1], row[2] = block[2], row[3] = block[3], row[4] = block[4], row[5] = block[5], row[6] = block[6], row[7] = block[7];
            block[0] = block[1] = block[2] = block[3] = block[4] = block[5] = block[6] = block[7] = none;
            dc = spu_add(before, spu_and(spu_rlmaska((S)row[0], -16), only));
            *last = dc;
            f = spu_convtf(dc, 0);
            much = spu_or(much, spu_cmpgt(spu_madd(f, f, (F)si_rotqbyi((qword)sum, 4)), most));
            idct(row, before, one, two);
        }
        if (OFTEN(b != s_block)) continue;
        /* 16x16 pixels are complete */
        n--;
        if (!n || at >> 13 != s_inPart || (spu_extract(wrong, 1) >> 16 | spu_extract(much, 0))) break;
    }
#undef FILL
#undef LOOK_DC
#undef LOOK_AC
#undef STORE
#undef SYMBOL
#undef ENOUGH
    s_at = at;
    s_wrong = spu_extract(wrong, 1) >> 16;
    s_much = spu_extract(much, 0);
    return n;
}

/* ---- the job ---- */

/* What the PPU gets, at ea[2] */
typedef struct { s32 result; u32 used, ticks, unused; } ALIGNED(16) Answer;

static s32 picture(const SpeJob *job)
{
    const u32 w = job->arg[1] >> 16, h = job->arg[1] & 0xFFFF, bytes = job->arg[0], data = job->arg[2], which = job->arg[10], from = data & ~127u;
    const u8 *const head = ROOM->out[0], *const end = head + data;
    const u32 restart = job->arg[11] ? job->arg[11] : ~0u; /* after so many units the bits go on with a whole byte and the DC values with 0 */
    u32 k, i, x, y, left = restart;
    if (!w || !h || ((w | h) & 15) || w > 1024 || h > 1024 || data > 16384 || data > bytes) return 1;
    mfc_get(ROOM->out[0], job->ea[0], (data + 15) & ~15u, TAG_IN, 0, 0);
    spe_wait(TAG_IN);
    for (k = 0; k < 3; k++)
    {
        const u8 *const q = head + job->arg[3 + k];
        if (job->arg[3 + k] > data || q + 64 > end) return 1;
        for (i = 0; i < 64; i++)
        {
            const W place = { s_zigzag[i] * 2u, (u32)q[i] << 16, 0, 0 };
            ROOM->place[k][63 - i] = place;
        }
    }
    for (k = 0; k < 4; k++)
    {
        if (!job->arg[6 + k]) continue;
        if (job->arg[6 + k] > data) return 1;
        if (!make_table(k < 2 ? ROOM->dc[k] : ROOM->ac[k - 2], k < 2 ? DC_BITS : AC_BITS, &s_long[k], head + job->arg[6 + k], end, k > 1)) return 1;
    }
    s_in = job->ea[0] + from;
    s_inBytes = bytes - from;
    s_at = (data - from) * 8;
    data_begin();
    for (k = 0; k < 3; k++) s_last[k] = spu_splats(0);
    for (y = 0; y < h / 16; y++)
    {
        u8 *const out = ROOM->out[y & 1];
        const u32 lines = 16 * w;
        spe_wait(TAG_OUT + (y & 1) * (TAG_OUT_AHEAD - TAG_OUT));
        for (k = 0; k < 6; k++)
        {
            const u32 colour = k < 4 ? 0 : k - 3, dc = which >> (4 * colour) & 1, ac = which >> (4 * colour + 1) & 1;
            Block *const b = &s_block[k];
            u8 *const to = k < 4 ? out + (k >> 1) * 8 * w + (k & 1) * 32 : out + lines + (k - 4) * 4 * w;
            const W look = { (u32)ROOM->dc[dc], (u32)ROOM->ac[ac], (u32)&ROOM->place[colour][1], (u32)&s_last[colour] };
            const W tiles = { (u32)to, (u32)to + (k < 4 ? 4 * w : 2 * w), (u32)&s_block[k == 5 ? 0 : k + 1], dc << 8 | (2 + ac) };
            const u32 step = k < 4 ? 64 : 32;
            const W steps = { step, step, 0, 0 };
            b->look = look;
            b->to = tiles;
            b->step = steps;
        }
        for (x = w / 16; x;)
        {
            const u32 n = x < left ? x : left, done = n - units(n);
            if (s_wrong | s_much) return s_wrong ? -2 : 1;
            x -= done;
            left -= done;
            if (SELDOM(!left))
            {
                left = restart;
                s_at = (s_at + 7) & ~7u;
                for (k = 0; k < 3; k++) s_last[k] = spu_splats(0);
            }
            if (s_inPart != s_at >> 13) data_more();
        }
        {
            const u32 tag = TAG_OUT + (y & 1) * (TAG_OUT_AHEAD - TAG_OUT);
            const u64 to = job->ea[1];
            mfc_put(out, to + y * lines, lines, tag, 0, 0);
            mfc_put(out + lines, to + w * h + y * 4 * w, 4 * w, tag, 0, 0);
            mfc_put(out + lines + 4 * w, to + w * h / 4 * 5 + y * 4 * w, 4 * w, tag, 0, 0);
        }
    }
    return 0;
}

/*
 * ea: the picture, the three planes one behind the other, 16 bytes for the answer; all at multiples of 128 (the answer: 16).
 * arg: bytes of the picture; width << 16 | height; where the data begins; where the quantisers of the three colours are; the codes for DC 0 and 1, AC 0 and 1
 * (0: there are none); 4 bits for every colour: which table for DC (1) and AC (2); the units between two restarts (0: there are none).
 * The answer: 0, -2 if the picture is damaged, 1 if the C version has to do it; and how many bytes were used
 */
void spe_thp(const SpeJob *job)
{
    static Answer answer;
    const u32 t0 = spu_read_decrementer();
    answer.result = picture(job);
    answer.used = answer.result ? 0 : (job->arg[2] & ~127u) + (s_at + 7) / 8;
    mfc_write_tag_mask(1 << TAG_IN | 1 << TAG_OUT | 1 << TAG_AHEAD | 1 << TAG_OUT_AHEAD);
    mfc_read_tag_status_all();
    answer.ticks = t0 - spu_read_decrementer();
    mfc_put(&answer, job->ea[2], sizeof(answer), TAG_OUT, 0, 0);
    spe_wait(TAG_OUT);
}

/*
 * arg[0] to arg[2] bytes that lie one piece behind the other from ea[0] on -> ea[1] to ea[3], all of it in whole quadwords. With ea[4]: as soon as the u32
 * there is arg[4]. The queue of the MFC does it by itself: a fence keeps what belongs to one piece of the room in order
 */
void spe_copy(const SpeJob *job)
{
    enum { PIECE = 16384, PIECES = sizeof(g_speRoom) / PIECE, FIRST = 8 /* of the tags for them */ };
    u64 from = job->ea[0];
    u32 i, at, n, k = 0;
    if (job->ea[4]) spe_wait_value(job->ea[4], job->arg[4]);
    for (i = 0; i < 3; i++)
        for (at = 0; at < job->arg[i]; at += n, from += n)
        {
            n = job->arg[i] - at < PIECE ? job->arg[i] - at : PIECE;
            mfc_getf(g_speRoom + k * PIECE, from, n, FIRST + k, 0, 0);
            mfc_putf(g_speRoom + k * PIECE, job->ea[1 + i] + at, n, FIRST + k, 0, 0);
            if (++k == PIECES) k = 0;
        }
    mfc_write_tag_mask(((1 << PIECES) - 1) << FIRST);
    mfc_read_tag_status_all();
}
