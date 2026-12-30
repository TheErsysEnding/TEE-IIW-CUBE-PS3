// HarissaCube PS3 Port - textures of the GameCube and the Wii on an SPE: from the blocks in RAM to rows of A8R8G8B8
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "spe.h"

/*
 * SPE_JOB_TEX: some rows of a level. ea[0] the first block of them (on a quadword) -> ea[1] where the first pixel goes (on a quadword),
 * ea[2] the palette as it is in TMEM; arg: format, format of the palette, width, rows (they begin with a block), bytes from row to row
 * (a multiple of 16, not less than the width in whole blocks). The pixels are the ones of cx_gx_tex_decode(); what a row has behind
 * its last pixel up to the end of the block is written as well.
 */
typedef vec_uchar16 V;
typedef vec_uint4 W;

enum { I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, C4 = 8, C8 = 9, CMPR = 14 };
enum { IN_BYTES = 16384, OUT_BYTES = 32768 };

#define SHUF(a, b, ...) spu_shuffle(a, b, ((V){ __VA_ARGS__ }))
#define PIX(a, b, c, d) a, a + 1, a + 2, a + 3, b, b + 1, b + 2, b + 3, c, c + 1, c + 2, c + 3, d, d + 1, d + 2, d + 3

static W s_pal[64];

/* Eight pixels of 16 bits: first alpha and red, then green and blue; in the end they are put together */
typedef vec_ushort8 H;
#define PAIRS(n) n, n + 1, n + 16, n + 17, n + 2, n + 3, n + 18, n + 19, n + 4, n + 5, n + 20, n + 21, n + 6, n + 7, n + 22, n + 23
#define LEFT(ar, gb) (W)SHUF((V)(ar), (V)(gb), PAIRS(0))
#define RIGHT(ar, gb) (W)SHUF((V)(ar), (V)(gb), PAIRS(8))
#define UP(w, n, mask) spu_and(spu_sl(w, n), spu_splats((u16)(mask)))
#define DOWN(w, n, mask) spu_and(spu_rlmask(w, -(n)), spu_splats((u16)(mask)))

static inline void split_565(H w, H *ar, H *gb)
{
    *ar = spu_or(spu_or(DOWN(w, 8, 0xF8), spu_rlmask(w, -13)), spu_splats((u16)0xFF00));
    *gb = spu_or(spu_or(UP(w, 5, 0xFC00), DOWN(w, 1, 0x0300)), spu_or(UP(w, 3, 0xF8), DOWN(w, 2, 0x07)));
}

static inline void split_5a3(H w, H *ar, H *gb)
{
    H solid = spu_cmpgt(w, 0x7FFF), low = spu_and(w, 0x0F);
    H ar1 = spu_or(spu_or(DOWN(w, 7, 0xF8), DOWN(w, 12, 0x07)), spu_splats((u16)0xFF00));
    H gb1 = spu_or(spu_or(UP(w, 6, 0xF800), UP(w, 1, 0x0700)), spu_or(UP(w, 3, 0xF8), DOWN(w, 2, 0x07)));
    H ar2 = spu_or(spu_or(spu_or(UP(w, 1, 0xE000), DOWN(w, 2, 0x1C00)), DOWN(w, 5, 0x0300)), spu_or(DOWN(w, 4, 0xF0), DOWN(w, 8, 0x0F)));
    H gb2 = spu_or(spu_or(UP(w, 8, 0xF000), UP(w, 4, 0x0FF0)), low);
    *ar = spu_sel(ar2, ar1, solid);
    *gb = spu_sel(gb2, gb1, solid);
}

static inline void split_ia8(H w, H *ar, H *gb)
{
    *ar = w;
    *gb = (H)SHUF((V)w, (V)w, 1, 1, 3, 3, 5, 5, 7, 7, 9, 9, 11, 11, 13, 13, 15, 15);
}

static void palette(u64 ea, u32 count, u32 format)
{
    static V raw[34];
    const V *p = (const V *)spe_get(raw, ea, count * 2, TAG_IN);
    u32 i;
    if ((u32)(uintptr_t)p & 15)
    {
        memmove(raw, p, count * 2);
        p = raw;
    }
    for (i = 0; i < count / 8; i++)
    {
        H ar, gb;
        if (format == 0) split_ia8((H)p[i], &ar, &gb);
        else if (format == 1) split_565((H)p[i], &ar, &gb);
        else split_5a3((H)p[i], &ar, &gb);
        s_pal[2 * i] = LEFT(ar, gb);
        s_pal[2 * i + 1] = RIGHT(ar, gb);
    }
}

/* ---- one row of blocks each; line: quadwords from one row of pixels to the next. The rows of a block are written out one by one: then
   the compiler can mix them, and no step has to wait for the one before */

static inline V nibbles_high(V q) { return spu_or(spu_and(q, 0xF0), spu_and((V)spu_rlmask((vec_ushort8)q, -4), 0x0F)); }
static inline V nibbles_low(V q) { return spu_or(spu_and(q, 0x0F), spu_and((V)spu_sl((vec_ushort8)q, 4), 0xF0)); }

static void blocks_i4(const V *in, W *o, u32 line, u32 blocks)
{
    u32 b;
#define GREY(n) n, n, n, n, n + 16, n + 16, n + 16, n + 16, n + 1, n + 1, n + 1, n + 1, n + 17, n + 17, n + 17, n + 17
#define FOUR_ROWS(q, o) \
    { \
        V hi = nibbles_high(q), lo = nibbles_low(q); \
        W *p1 = o + line, *p2 = p1 + line, *p3 = p2 + line; \
        o[0] = (W)SHUF(hi, lo, GREY(0)), o[1] = (W)SHUF(hi, lo, GREY(2)); \
        p1[0] = (W)SHUF(hi, lo, GREY(4)), p1[1] = (W)SHUF(hi, lo, GREY(6)); \
        p2[0] = (W)SHUF(hi, lo, GREY(8)), p2[1] = (W)SHUF(hi, lo, GREY(10)); \
        p3[0] = (W)SHUF(hi, lo, GREY(12)), p3[1] = (W)SHUF(hi, lo, GREY(14)); \
    }
    for (b = 0; b < blocks; b++, in += 2, o += 2)
    {
        W *low = o + 4 * line;
        FOUR_ROWS(in[0], o)
        FOUR_ROWS(in[1], low)
    }
#undef FOUR_ROWS
#undef GREY
}

static void blocks_i8(const V *in, W *o, u32 line, u32 blocks)
{
    u32 b;
    for (b = 0; b < blocks; b++, in += 2, o += 2)
    {
        u32 y;
        for (y = 0; y < 2; y++)
        {
            V q = in[y];
            o[2 * y * line] = (W)SHUF(q, q, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3);
            o[2 * y * line + 1] = (W)SHUF(q, q, 4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 6, 6, 7, 7, 7, 7);
            o[(2 * y + 1) * line] = (W)SHUF(q, q, 8, 8, 8, 8, 9, 9, 9, 9, 10, 10, 10, 10, 11, 11, 11, 11);
            o[(2 * y + 1) * line + 1] = (W)SHUF(q, q, 12, 12, 12, 12, 13, 13, 13, 13, 14, 14, 14, 14, 15, 15, 15, 15);
        }
    }
}

static void blocks_ia4(const V *in, W *o, u32 line, u32 blocks)
{
    u32 b;
#define MIXED(n) n, n + 16, n + 16, n + 16, n + 1, n + 17, n + 17, n + 17, n + 2, n + 18, n + 18, n + 18, n + 3, n + 19, n + 19, n + 19
    for (b = 0; b < blocks; b++, in += 2, o += 2)
    {
        V a = nibbles_high(in[0]), i = nibbles_low(in[0]), a2 = nibbles_high(in[1]), i2 = nibbles_low(in[1]);
        W *p1 = o + line, *p2 = p1 + line, *p3 = p2 + line;
        o[0] = (W)SHUF(a, i, MIXED(0)), o[1] = (W)SHUF(a, i, MIXED(4));
        p1[0] = (W)SHUF(a, i, MIXED(8)), p1[1] = (W)SHUF(a, i, MIXED(12));
        p2[0] = (W)SHUF(a2, i2, MIXED(0)), p2[1] = (W)SHUF(a2, i2, MIXED(4));
        p3[0] = (W)SHUF(a2, i2, MIXED(8)), p3[1] = (W)SHUF(a2, i2, MIXED(12));
    }
#undef MIXED
}

/* IA8, RGB565 and RGB5A3: 4x4 pixels of 16 bits */
#define BLOCKS_16(name, split) \
    static void name(const V *in, W *o, u32 line, u32 blocks) \
    { \
        u32 b; \
        for (b = 0; b < blocks; b++, in += 2, o++) \
        { \
            W *p1 = o + line, *p2 = p1 + line, *p3 = p2 + line; \
            H ar, gb, ar2, gb2; \
            split((H)in[0], &ar, &gb); \
            split((H)in[1], &ar2, &gb2); \
            *o = LEFT(ar, gb), *p1 = RIGHT(ar, gb), *p2 = LEFT(ar2, gb2), *p3 = RIGHT(ar2, gb2); \
        } \
    }
BLOCKS_16(blocks_ia8, split_ia8)
BLOCKS_16(blocks_565, split_565)
BLOCKS_16(blocks_5a3, split_5a3)

static void blocks_rgba8(const V *in, W *o, u32 line, u32 blocks)
{
    u32 b;
    for (b = 0; b < blocks; b++, in += 4, o++)
    {
        W *p1 = o + line, *p2 = p1 + line, *p3 = p2 + line;
        *o = LEFT(in[0], in[2]), *p1 = RIGHT(in[0], in[2]), *p2 = LEFT(in[1], in[3]), *p3 = RIGHT(in[1], in[3]);
    }
}

/* Four pixels: the numbers of the colours times 4 */
static inline W four(W at)
{
    const u8 *p = (const u8 *)s_pal;
    W a = spu_promote(*(const u32 *)(p + spu_extract(at, 0)), 0), b = spu_promote(*(const u32 *)(p + spu_extract(at, 1)), 0);
    W c = spu_promote(*(const u32 *)(p + spu_extract(at, 2)), 0), d = spu_promote(*(const u32 *)(p + spu_extract(at, 3)), 0);
    a = (W)SHUF((V)a, (V)b, PIX(0, 16, 0, 16));
    c = (W)SHUF((V)c, (V)d, PIX(0, 16, 0, 16));
    return (W)SHUF((V)a, (V)c, PIX(0, 4, 16, 20));
}

static void blocks_c4(const V *in, W *o, u32 line, u32 blocks)
{
    u32 b;
#define NUMBERS(n) 128, 128, 128, n, 128, 128, 128, n + 16, 128, 128, 128, n + 1, 128, 128, 128, n + 17
#define FOUR_ROWS(q, o) \
    { \
        V hi = spu_and((V)spu_rlmask((vec_ushort8)q, -2), 0x3C), lo = spu_and((V)spu_sl((vec_ushort8)q, 2), 0x3C); \
        W *p1 = o + line, *p2 = p1 + line, *p3 = p2 + line; \
        W a = four((W)SHUF(hi, lo, NUMBERS(0))), b = four((W)SHUF(hi, lo, NUMBERS(2))), c = four((W)SHUF(hi, lo, NUMBERS(4))), \
          d = four((W)SHUF(hi, lo, NUMBERS(6))), e = four((W)SHUF(hi, lo, NUMBERS(8))), f = four((W)SHUF(hi, lo, NUMBERS(10))), \
          g = four((W)SHUF(hi, lo, NUMBERS(12))), h = four((W)SHUF(hi, lo, NUMBERS(14))); \
        o[0] = a, o[1] = b, p1[0] = c, p1[1] = d, p2[0] = e, p2[1] = f, p3[0] = g, p3[1] = h; \
    }
    for (b = 0; b < blocks; b++, in += 2, o += 2)
    {
        W *low = o + 4 * line;
        FOUR_ROWS(in[0], o)
        FOUR_ROWS(in[1], low)
    }
#undef FOUR_ROWS
#undef NUMBERS
}

static void blocks_c8(const V *in, W *o, u32 line, u32 blocks)
{
    u32 k;
#define NUMBERS(n) 128, 128, 128, n, 128, 128, 128, n + 1, 128, 128, 128, n + 2, 128, 128, 128, n + 3
#define TWO_ROWS(q, o) \
    { \
        W *p1 = o + line; \
        W a = four(spu_sl((W)SHUF(q, q, NUMBERS(0)), 2)), b = four(spu_sl((W)SHUF(q, q, NUMBERS(4)), 2)), \
          c = four(spu_sl((W)SHUF(q, q, NUMBERS(8)), 2)), d = four(spu_sl((W)SHUF(q, q, NUMBERS(12)), 2)); \
        o[0] = a, o[1] = b, p1[0] = c, p1[1] = d; \
    }
    for (k = 0; k < blocks; k++, in += 2, o += 2)
    {
        W *low = o + 2 * line;
        TWO_ROWS(in[0], o)
        TWO_ROWS(in[1], low)
    }
#undef TWO_ROWS
#undef NUMBERS
}

/* 4x4 pixels: two colours and two that lie between them, or one between them and nothing */
static inline void tile(V q, W *o, u32 line)
{
    const vec_int4 shift = { -6, -4, -2, 0 };
    const V byte = { 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3 };
    W two, more, pick;
    V mask;
    H ar, gb, a, b, sum, diff, near, half;
    split_565((H)q, &ar, &gb);
    two = LEFT(ar, gb);
    a = (H)SHUF((V)two, (V)two, 128, 128, 128, 1, 128, 2, 128, 3, 128, 128, 128, 1, 128, 2, 128, 3);
    b = (H)SHUF((V)two, (V)two, 128, 128, 128, 5, 128, 6, 128, 7, 128, 128, 128, 5, 128, 6, 128, 7);
    sum = spu_add(a, b);
    diff = (H)SHUF((V)a, (V)b, 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23);
    near = spu_rlmask(spu_add(spu_add(spu_sl(sum, 1), sum), spu_sl(diff, 1)), -3); /* 5a + 3b and 3a + 5b, both by 8 */
    half = spu_rlmask(sum, -1);
    a = (H)SHUF(q, q, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1);
    b = (H)SHUF(q, q, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3, 2, 3);
    pick = (W)spu_cmpgt(a, b);
    more = (W)spu_sel((V)half, (V)near, (V)pick);
    more = (W)SHUF((V)more, (V)more, 128, 3, 5, 7, 128, 11, 13, 15, 128, 128, 128, 128, 128, 128, 128, 128);
    more = spu_or(more, spu_sel(((W){ 0xFF000000u, 0, 0, 0 }), ((W){ 0xFF000000u, 0xFF000000u, 0, 0 }), pick));
    two = (W)SHUF((V)two, (V)more, PIX(0, 4, 16, 20));
#define ROW(y) \
    mask = SHUF(q, q, 128, 128, 128, 4 + y, 128, 128, 128, 4 + y, 128, 128, 128, 4 + y, 128, 128, 128, 4 + y); \
    mask = (V)spu_sl(spu_and(spu_rlmask((W)mask, shift), 3), 2); \
    mask = spu_or(SHUF(mask, mask, 3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15), byte); \
    o[y * line] = (W)spu_shuffle((V)two, (V)two, mask);
    ROW(0) ROW(1) ROW(2) ROW(3)
#undef ROW
}

static void blocks_cmpr(const V *in, W *o, u32 line, u32 blocks)
{
    u32 b;
    for (b = 0; b < blocks; b++, in += 2, o += 2)
    {
        tile(in[0], o, line);
        tile(spu_rlqwbyte(in[0], 8), o + 1, line);
        tile(in[1], o + 4 * line, line);
        tile(spu_rlqwbyte(in[1], 8), o + 4 * line + 1, line);
    }
}

void spe_tex(const SpeJob *job)
{
    V *in[2] = { (V *)g_speRoom, (V *)(g_speRoom + IN_BYTES) };
    W *out[2] = { (W *)(g_speRoom + 2 * IN_BYTES), (W *)(g_speRoom + 2 * IN_BYTES + OUT_BYTES) };
    const u32 format = job->arg[0], width = job->arg[2], pitch = job->arg[4];
    const u32 high = format == I4 || format == C4 || format == CMPR ? 8 : 4, wideBlock = high == 8 || format == I8 || format == IA4 || format == C8 ? 8 : 4;
    const u32 blocks = (width + wideBlock - 1) / wideBlock, bytes = blocks * (format == RGBA8 ? 64 : 32), line = (blocks * wideBlock * 4 + 15) & ~15u;
    u64 from = job->ea[0], to = job->ea[1];
    u32 rows = job->arg[3], b = 0, step = IN_BYTES / bytes, most = OUT_BYTES / (high * line), next, i, y;
    if (step > most) step = most;
    if (format == C4 || format == C8) palette(job->ea[2], format == C4 ? 16 : 256, job->arg[1]);
#define READ(r, k) mfc_get(in[k], from, ((r) + high - 1) / high * bytes, (k) ? TAG_AHEAD : TAG_IN, 0, 0)
    next = rows < step * high ? rows : step * high;
    READ(next, 0);
    while (rows)
    {
        u32 now = next;
        rows -= now;
        from += now / high * bytes;
        next = rows < step * high ? rows : step * high;
        if (next) READ(next, b ^ 1);
        mfc_write_tag_mask(1u << (b ? TAG_AHEAD : TAG_IN) | 1u << (b ? TAG_OUT_AHEAD : TAG_OUT));
        mfc_read_tag_status_all();
        for (i = 0; i * high < now; i++)
        {
            const V *p = in[b] + i * bytes / 16;
            W *o = out[b] + i * high * line / 16;
            switch (format)
            {
            case I4: blocks_i4(p, o, line / 16, blocks); break;
            case I8: blocks_i8(p, o, line / 16, blocks); break;
            case IA4: blocks_ia4(p, o, line / 16, blocks); break;
            case IA8: blocks_ia8(p, o, line / 16, blocks); break;
            case RGB565: blocks_565(p, o, line / 16, blocks); break;
            case RGB5A3: blocks_5a3(p, o, line / 16, blocks); break;
            case RGBA8: blocks_rgba8(p, o, line / 16, blocks); break;
            case C4: blocks_c4(p, o, line / 16, blocks); break;
            case C8: blocks_c8(p, o, line / 16, blocks); break;
            case CMPR: blocks_cmpr(p, o, line / 16, blocks); break;
            }
        }
        if (line == pitch)
            for (y = 0; y < now * line; y += 16384)
                mfc_put((u8 *)out[b] + y, to + y, now * line - y < 16384 ? now * line - y : 16384, b ? TAG_OUT_AHEAD : TAG_OUT, 0, 0);
        else
            for (y = 0; y < now; y++) mfc_put((u8 *)out[b] + y * line, to + y * pitch, line, b ? TAG_OUT_AHEAD : TAG_OUT, 0, 0);
        to += now * pitch;
        b ^= 1;
    }
#undef READ
    mfc_write_tag_mask(1u << TAG_OUT | 1u << TAG_OUT_AHEAD);
    mfc_read_tag_status_all();
}
