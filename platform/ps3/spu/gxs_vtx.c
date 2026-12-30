// HarissaCube PS3 Port - the graphics front end on an SPE: vertices and indices for the RSX
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs_draw.h"

/*
 * The words are the ones of run_loader() in cx_gx_draw.cpp: whole numbers are put into a float as they are, and the vertex program makes the
 * right ones of them (CX_VS_DECODE). What a number for an array points to outside of the RAM is 0.
 * Vertices are collected first, whatever draw they belong to: only their addresses in the local store. Then all of them are taken apart, one
 * attribute after the other.
 */
enum
{
    STEPS = 12, NUMBERS = 9, MOST = 128,   /* attributes, matrix numbers, vertices at a time */
    WINDOW = 8192, INDEX_WINDOW = 2048,    /* vertices and indices on their way out: two of each */
    SLACK = 128, LIST_COST = 32 + 8        /* for one vertex in the worst case: the piece itself, and the element of the DMA list */
};

/* How the 16 bytes from the first one of an attribute on become its four words */
typedef struct
{
    V pick;                                /* 16: 0x4B, 128: 0, 192: 0xFF */
    W flip;
    u32 at, type, array, size;             /* type 1: it is in the vertex, 2 and 3: there is a number with 1 or 2 bytes. size: in the array */
    u32 out, packed;                       /* packed: a colour with less than 8 bits for each part */
    u32 base, apart;                       /* the array */
} Step;

Form g_form;
W g_decode[28];

static Step s_step[STEPS] ALIGNED(16);
static u32 s_steps, s_indexed, s_most;
static struct { u32 at, word; } s_number[NUMBERS];
static u32 s_numbers;
static W s_first[2];                       /* the numbers of the matrices for the texture coordinates, as long as the vertex has none */
static W s_apart, s_apart4;                /* 0, 1, 2, 3 vertices further; 4 vertices */

static W s_at[MOST / 4 + 1];
static u32 s_n;
static W s_where[STEPS][MOST / 4 + 1];
static const V s_nothing[2] = { { 0 }, { 0 } };

static u8 s_window[2][WINDOW] ALIGNED(128);
static u32 s_half, s_fill, s_vertexEa;
static vec_ushort8 s_indexWindow[2][INDEX_WINDOW / 16] ALIGNED(128);
static vec_ushort8 *s_index, *s_indexEnd, s_tail;
static u32 s_indexHalf, s_off, s_indexEa;  /* s_off: so many indices are in s_tail, at its end */

/* ---- the format ---- */

static inline W lanes(u32 n) { return (W)spu_maskw(0xF0 >> n & 15); }
static inline W power(u32 shift) { return spu_splats((127 - shift) << 23); } /* 1 / 2^shift */

/* Numbers of any kind. shift: the fraction */
static void numbers(Step *s, u32 format, u32 count, u32 shift, u32 out)
{
    static const V PICK[3] = { { 16, 128, 128, 0, 16, 128, 128, 1, 16, 128, 128, 2, 128, 128, 128, 128 },
                               { 16, 128, 0, 1, 16, 128, 2, 3, 16, 128, 4, 5, 128, 128, 128, 128 },
                               { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 128, 128, 128, 128 } };
    static const u32 FLIP[4] = { 0, 0x80, 0, 0x8000 }, ADD[4] = { 0xCB000000, 0xCB000080, 0xCB000000, 0xCB008000 };
    const W there = lanes(count);
    s->pick = spu_sel(spu_splats((u8)128), PICK[format >> 1], (V)there);
    s->size = count << (format >> 1);
    s->packed = 0;
    s->out = out;
    s->flip = spu_splats(0u);
    if (format < 4)
    {
        s->flip = spu_and(spu_splats(FLIP[format]), there);
        g_decode[2 * out] = spu_and(spu_splats(ADD[format]), there);
        g_decode[2 * out + 1] = spu_sel(power(0), power(shift), there);
    }
}

static void colour(Step *s, u32 format, u32 out)
{
    static const u8 SIZE[8] = { 2, 3, 4, 2, 3, 4, 4, 4 };
    static const V whole = { 16, 128, 128, 0, 16, 128, 128, 1, 16, 128, 128, 2, 16, 128, 128, 3 };
    static const V two = { 128, 128, 0, 1, 128, 128, 0, 1, 128, 128, 0, 1, 128, 128, 0, 1 }, three = { 128, 0, 1, 2, 128, 0, 1, 2, 128, 0, 1, 2, 128, 0, 1, 2 };
    s->size = SIZE[format];
    s->out = out;
    s->flip = spu_splats(0u);
    s->pick = whole;
    s->packed = 0;
    if (format == 1 || format == 2) s->pick = spu_insert((u8)192, whole, 15);
    else if (format == 0) s->packed = 1, s->pick = two;
    else if (format == 3) s->packed = 2, s->pick = two;
    else if (format == 4) s->packed = 3, s->pick = three;
    g_decode[2 * out] = spu_splats(0xCB000000u);
    g_decode[2 * out + 1] = spu_splats(0x3B808081u); /* 1 / 255 */
}

/* So much of the room is there for each of so many arrays */
static u32 share_of(u32 arrays)
{
    static const u16 SHARE[STEPS + 1] = { 0, 16384, 16384, 10880, 8192, 6528, 5376, 4608, 4096, 3584, 3200, 2944, 2688 };
    return SHARE[arrays];
}

/* As build_loader(). bytes: of a vertex, from the parser */
void form_set(u32 vat, u32 bytes)
{
    const u32 lo = g_gx.cp[0x50], hi = g_gx.cp[0x60], a = g_gx.cp[0x70 + vat], b = g_gx.cp[0x80 + vat], c = g_gx.cp[0x90 + vat];
    /* elements, format and fraction of a texture coordinate, side by side */
    const u32 tex[8] = { a >> 21, b, b >> 9, b >> 18, (b >> 27 & 15) | c << 4, c >> 5, c >> 14, c >> 23 };
    static const u8 normalShift[4] = { 7, 6, 15, 14 };
    Form *f = &g_form;
    Step *s = s_step;
    u32 at = 0, out = 1, inputs = 0, i, share;
    out_settle(); /* the ones that were collected have the format from before */
    for (i = 0; i < 28; i += 2) g_decode[i] = spu_splats(0u), g_decode[i + 1] = power(0);
    f->bad = 0;
    f->indexed = 0;
    f->position = 0;
    s_numbers = s_indexed = 0;
    for (i = 0; i < 9; i++) at += lo >> i & 1;

#define PLACE(kind, direct) \
    s->at = at; \
    s->type = (kind); \
    if ((kind) == 1) at += (direct); \
    else at += (kind) - 1, s_indexed++, f->indexed |= 1u << s->array;
    {
        const u32 type = lo >> 9 & 3, format = a >> 1 & 7;
        if (type)
        {
            if (format > 4) f->bad = 1;
            else numbers(s, format, a & 1 ? 3 : 2, a >> 4 & 31, 0);
            s->array = 0;
            if (type > 1) f->position = 1 + at, f->positionType = type;
            PLACE(type, s->size)
            s++;
        }
    }
    {
        const u32 type = lo >> 11 & 3, format = a >> 10 & 7, nbt = a >> 9 & 1;
        if (type)
        {
            inputs |= 1;
            if (format > 4) f->bad = 1;
            else numbers(s, format, 3, normalShift[format & 3], out);
            s->array = 1;
            PLACE(type, s->size * (nbt ? 3 : 1))
            if (type > 1 && nbt && a >> 31) at += 2 * (type - 1); /* tangents with numbers of their own */
            s++, out++;
        }
    }
    for (i = 0; i < 2; i++)
    {
        const u32 type = lo >> (13 + 2 * i) & 3;
        if (!type) continue;
        inputs |= 2u << i;
        colour(s, a >> (14 + 4 * i) & 7, out);
        s->array = 2 + i;
        PLACE(type, s->size)
        s++, out++;
    }
    for (i = 0; i < 8; i++)
    {
        const u32 type = hi >> (2 * i) & 3, format = tex[i] >> 1 & 7;
        if (!type) continue;
        inputs |= 8u << i;
        if (format > 4) f->bad = 1;
        else numbers(s, format, (tex[i] & 1) + 1, tex[i] >> 4 & 31, out);
        s->array = 4 + i;
        PLACE(type, s->size)
        s++, out++;
    }
#undef PLACE
    s_steps = (u32)(s - s_step);
    if (lo & 1)
    {
        s_number[s_numbers].at = 0;
        s_number[s_numbers++].word = 3;
        g_decode[0] = spu_insert(0xCB000000u, g_decode[0], 3);
    }
    if (lo & 0x1FE)
    {
        const u32 matA = g_gx.xfHigh[0x18], matB = g_gx.xfHigh[0x19];
        const W n0 = { matA >> 6 & 63, matA >> 12 & 63, matA >> 18 & 63, matA >> 24 & 63 }, n1 = { matB & 63, matB >> 6 & 63, matB >> 12 & 63, matB >> 18 & 63 };
        u32 k = lo & 1;
        inputs |= 0x800;
        s_first[0] = (W)spu_convtf((vec_int4)n0, 0);
        s_first[1] = (W)spu_convtf((vec_int4)n1, 0);
        for (i = 0; i < 8; i++)
            if (lo >> (1 + i) & 1)
            {
                s_number[s_numbers].at = k++;
                s_number[s_numbers++].word = 4 * out + i;
                g_decode[2 * (out + (i >> 2))] = spu_insert(0xCB000000u, g_decode[2 * (out + (i >> 2))], i & 3);
            }
        out += 2;
    }
    f->inputs = inputs;
    f->stride = out;
    f->bytes = bytes;
    {
        const W apart = { 0, bytes, 2 * bytes, 3 * bytes };
        s_apart = apart;
        s_apart4 = spu_splats(4 * bytes);
    }
    /* up to three vertices behind the last one are written as well */
    s_most = WINDOW / 16 / out - 3;
    if (s_most > MOST) s_most = MOST;
    if (s_indexed)
    {
        share = share_of(s_indexed) - SLACK;
        if (s_most > share / LIST_COST) s_most = share / LIST_COST;
    }
    s_most &= ~3u;
    form_arrays();
}

void form_arrays(void)
{
    Step *s = s_step, *const end = s_step + s_steps;
    out_settle();
    for (; s < end; s++) s->base = g_gx.cp[0xA0 + s->array], s->apart = g_gx.cp[0xB0 + s->array];
}

/* Everything that makes the words of a vertex what they are, except for the contents of the arrays */
W form_key(u32 vat)
{
    const u32 lo = g_gx.cp[0x50], numbered = lo & 0x1FE;
    const W w0 = { lo, g_gx.cp[0x60], g_gx.cp[0x70 + vat], g_gx.cp[0x80 + vat] };
    const W w1 = { g_gx.cp[0x90 + vat], numbered ? g_gx.xfHigh[0x18] : 0, numbered ? g_gx.xfHigh[0x19] : 0, 0 };
    const u32 *base = &g_gx.cp[0xA0], *apart = &g_gx.cp[0xB0];
    W h = mix(mix(mix_first(4), w0), w1);
    u32 m = g_form.indexed, k;
    for (k = 0; m; k++, m >>= 1)
        if (m & 1)
        {
            const W w = { k, base[k], apart[k], 0 };
            h = mix(h, w);
        }
    return mix_last(h);
}

/* A number with all bits set for the position: the vertex does not count */
static inline int counts(const u8 *p) { return p[0] != 0xFF || (g_form.positionType == 3 && p[1] != 0xFF); }

u32 form_skips(const u8 *data, u32 count)
{
    const u8 *p = data + g_form.position - 1;
    const u32 bytes = g_form.bytes;
    W found = spu_splats(0u);
    u32 n = count, skipped = 0;
    if (!g_form.position) return 0;
    if (g_form.positionType == 2) for (; n; n--, p += bytes) found = spu_or(found, (W)spu_cmpeq(spu_rlqwbyte(*(const V *)((u32)p & ~15u), (s32)((u32)p & 15)), (u8)0xFF));
    else for (; n; n--, p += bytes) found = spu_or(found, (W)spu_cmpeq((vec_ushort8)bytes_at(p), (u16)0xFFFF));
    if (OFTEN(!spu_extract((V)found, 0))) return 0;
    for (p = data + g_form.position - 1, n = count; n; n--, p += bytes) skipped += !counts(p);
    return skipped;
}

/* ---- where the vertices are ---- */

/* So many of them, one behind the other */
static inline void collect(u32 at, u32 n)
{
    const u32 off = s_n & 3;
    W *q = s_at + (s_n >> 2), *const end = s_at + ((s_n + n + 3) >> 2);
    W v = spu_add(spu_splats(at - off * g_form.bytes), s_apart);
    *q = spu_sel(v, *q, lanes(off));
    while (++q < end) *q = v = spu_add(v, s_apart4);
    s_n += n;
}

/* ---- out ---- */

static void window_out(void)
{
    if (!s_fill) return;
    dma_put(s_window[s_half], s_vertexEa, s_fill, TAG_OUT + s_half);
    s_vertexEa += s_fill;
    s_fill = 0;
    s_half ^= 1;
    dma_wait(1u << (TAG_OUT + s_half));
}

static void index_out(void)
{
    vec_ushort8 *const from = s_indexWindow[s_indexHalf];
    const u32 bytes = (u32)s_index - (u32)from;
    if (bytes)
    {
        dma_put(from, s_indexEa, bytes, TAG_INDEX + s_indexHalf);
        s_indexEa += bytes;
        s_indexHalf ^= 1;
        dma_wait(1u << (TAG_INDEX + s_indexHalf));
    }
    s_index = s_indexWindow[s_indexHalf];
    s_indexEnd = s_index + INDEX_WINDOW / 16;
}

/* ---- arrays ---- */

static Used *s_used; /* if there is one: where the arrays are read */

/* What the numbers of this attribute stand for is on its way into room afterwards */
static void fetch(const Step *s, W *where, u8 *room, u32 share, u32 n)
{
    static const V one = { 128, 128, 128, 0, 128, 128, 128, 16, 128, 128, 128, 0, 128, 128, 128, 16 };
    static const V two = { 128, 128, 0, 1, 128, 128, 16, 17, 128, 128, 0, 1, 128, 128, 16, 17 };
    static const V halves = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23 };
    const V pick = s->type == 2 ? one : two;
    const u32 size = s->size, start2 = g_boot.ramStart2;
    const W base = spu_splats(s->base), mask = spu_splats(g_boot.ramMask), place = spu_splats(s->at);
    const vec_ushort8 apart = (vec_ushort8)spu_splats(s->apart);
    W least = spu_splats(0xFFFFFFFFu), most = spu_splats(0u);
    u32 i, lo, hi;
    for (i = 0; i < n; i += 4)
    {
        const W at = spu_add(s_at[i / 4], place);
        const V a = spu_shuffle(bytes_at((const u8 *)spu_extract(at, 0)), bytes_at((const u8 *)spu_extract(at, 1)), pick);
        const V b = spu_shuffle(bytes_at((const u8 *)spu_extract(at, 2)), bytes_at((const u8 *)spu_extract(at, 3)), pick);
        W w = spu_mulo((vec_ushort8)spu_shuffle(a, b, halves), apart);
        w = spu_and(spu_add(w, base), mask);
        if (i + 4 > n) /* behind the last vertex: the same as the first of these four */
            w = spu_sel(spu_splats(spu_extract(w, 0)), w, lanes(n - i));
        least = spu_sel(least, w, spu_cmpgt(least, w));
        most = spu_sel(most, w, spu_cmpgt(w, most));
        where[i / 4] = w;
    }
    least = spu_sel(least, spu_rlqwbyte(least, 8), spu_cmpgt(least, spu_rlqwbyte(least, 8)));
    least = spu_sel(least, spu_rlqwbyte(least, 4), spu_cmpgt(least, spu_rlqwbyte(least, 4)));
    most = spu_sel(spu_rlqwbyte(most, 8), most, spu_cmpgt(most, spu_rlqwbyte(most, 8)));
    most = spu_sel(spu_rlqwbyte(most, 4), most, spu_cmpgt(most, spu_rlqwbyte(most, 4)));
    lo = spu_extract(least, 0);
    hi = spu_extract(most, 0) + size;
    if (s_used)
    {
        if (lo < s_used->low[s->array]) s_used->low[s->array] = lo;
        if (hi > s_used->high[s->array]) s_used->high[s->array] = hi;
    }
#define THERE(from, to) ((to) <= g_boot.ramEnd1 || ((from) >= start2 && (to) <= g_boot.ramEnd2))
    if (hi - (lo & ~15u) <= share && hi - lo <= 128 * n && THERE(lo, hi))
    {
        /* they lie close together: everything from the first to the last */
        const W move = spu_splats((u32)room - (lo & ~15u));
        dma_get(room, ram_ea(lo & ~15u), (hi - (lo & ~15u) + 15) & ~15u, TAG_ARRAY);
        for (i = 0; i < n; i += 4) where[i / 4] = spu_add(where[i / 4], move);
    }
    else
    {
        mfc_list_element_t *const list = (mfc_list_element_t *)room, *l = list;
        u32 *w = (u32 *)where, to = (u32)(room + ((n * sizeof(*list) + 15) & ~15u)), start = to;
        for (i = 0; i < n; i++)
        {
            const u32 a = w[i], k = (a & 15) + size > 16 ? 32 : 16;
            if (!THERE(a, a + size))
            {
                w[i] = (u32)s_nothing;
                continue;
            }
            l->notify = 0;
            l->reserved = 0;
            l->size = k;
            l->eal = ram_ea(a & ~15u);
            l++;
            w[i] = to + (a & 15);
            to += k;
        }
        for (; i & 3; i++) w[i] = w[i & ~3u];
        if (l != list) mfc_getl((void *)start, 0, list, (u32)((u8 *)l - (u8 *)list), TAG_ARRAY, 0, 0);
    }
#undef THERE
}

/* ---- from the numbers of the game to those of the RSX ---- */

/* Four vertices at a time. more: what has to be added to the addresses */
static void decode(const Step *s, const W *where, u32 more, W *o, u32 stride, u32 n)
{
    static const struct { W high, highMask, low, lowMask, set; } PACKED[3] = {
        { { 24, 29, 3, 0 }, { 0xF8, 0xFC, 0xF8, 0 }, { 19, 23, 30, 0 }, { 7, 3, 7, 0 }, { 0x4B000000, 0x4B000000, 0x4B000000, 0x4B0000FF } },
        { { 24, 28, 0, 4 }, { 0xF0, 0xF0, 0xF0, 0xF0 }, { 20, 24, 28, 0 }, { 15, 15, 15, 15 }, { 0x4B000000, 0x4B000000, 0x4B000000, 0x4B000000 } },
        { { 16, 22, 28, 2 }, { 0xFC, 0xFC, 0xFC, 0xFC }, { 10, 16, 22, 28 }, { 3, 3, 3, 3 }, { 0x4B000000, 0x4B000000, 0x4B000000, 0x4B000000 } } };
    const V ones = spu_splats((u8)0x4B), pick = s->pick;
    const W add = spu_splats(more);
    u32 i;
#define FOUR(finish) \
    for (i = 0; i < n; i += 4, o += 4 * stride) \
    { \
        const W at = spu_add(*where++, add); \
        const W a = (W)spu_shuffle(bytes_at((const u8 *)spu_extract(at, 0)), ones, pick), b = (W)spu_shuffle(bytes_at((const u8 *)spu_extract(at, 1)), ones, pick); \
        const W c = (W)spu_shuffle(bytes_at((const u8 *)spu_extract(at, 2)), ones, pick), d = (W)spu_shuffle(bytes_at((const u8 *)spu_extract(at, 3)), ones, pick); \
        o[0] = finish(a), o[stride] = finish(b), o[2 * stride] = finish(c), o[3 * stride] = finish(d); \
    }
#define PLAIN(x) spu_xor(x, flip)
#define PARTS(x) spu_or(spu_or(spu_and(spu_rl(x, high), highMask), spu_and(spu_rl(x, low), lowMask)), flip)
    if (OFTEN(!s->packed))
    {
        const W flip = s->flip;
        FOUR(PLAIN)
    }
    else
    {
        const vec_int4 high = (vec_int4)PACKED[s->packed - 1].high, low = (vec_int4)PACKED[s->packed - 1].low;
        const W highMask = PACKED[s->packed - 1].highMask, lowMask = PACKED[s->packed - 1].lowMask, flip = PACKED[s->packed - 1].set;
        FOUR(PARTS)
    }
#undef FOUR
#undef PLAIN
#undef PARTS
}

static void fill(W v, W *o, u32 stride, u32 n)
{
    for (; n; n--, o += stride) *o = v;
}

/* Takes all apart that were collected */
void out_settle(void)
{
    const u32 n = s_n, stride = g_form.stride;
    W *o;
    u32 i, k;
    if (!n) return;
    s_n = 0;
    if (s_fill + (n + 3) * stride * 16 > WINDOW) window_out();
    o = (W *)(s_window[s_half] + s_fill);
    if (s_indexed)
    {
        const u32 share = share_of(s_indexed);
        u8 *to = room();
        for (i = 0; i < s_steps; i++)
            if (s_step[i].type != 1)
            {
                fetch(&s_step[i], s_where[i], to, share - SLACK, n);
                to += share;
            }
        dma_wait(1u << TAG_ARRAY);
    }
    for (i = 0; i < s_steps; i++)
        if (s_step[i].type == 1) decode(&s_step[i], s_at, s_step[i].at, o + s_step[i].out, stride, n);
        else decode(&s_step[i], s_where[i], 0, o + s_step[i].out, stride, n);
    if (SELDOM(!s_steps || s_step[0].out)) fill(spu_splats(0u), o, stride, n); /* no position at all */
    if (g_form.inputs & 0x800)
    {
        fill(s_first[0], o + stride - 2, stride, n);
        fill(s_first[1], o + stride - 1, stride, n);
    }
    for (i = 0; i < s_numbers; i++)
    {
        const u32 *at = (const u32 *)s_at, from = s_number[i].at;
        u32 *word = (u32 *)o + s_number[i].word;
        for (k = 0; k < n; k++, word += 4 * stride) *word = 0x4B000000u | (*(const u8 *)(at[k] + from) & 63);
    }
    s_fill += n * stride * 16;
}

void out_begin(u32 vertices, u32 indices)
{
    s_vertexEa = vertices;
    s_indexEa = indices;
    s_fill = s_n = s_off = 0;
    s_index = s_indexWindow[s_indexHalf];
    s_indexEnd = s_index + INDEX_WINDOW / 16;
}

void out_used(Used *u)
{
    s_used = u;
    if (u)
    {
        u32 k;
        for (k = 0; k < 12; k++) u->low[k] = 0xFFFFFFFFu, u->high[k] = 0;
    }
}

void out_vertices(const u8 *data, u32 n)
{
    const u32 bytes = g_form.bytes;
    while (n)
    {
        u32 k = s_most - s_n;
        if (k > n) k = n;
        collect((u32)data, k);
        data += k * bytes;
        n -= k;
        if (s_n == s_most) out_settle();
    }
}

void out_counting(const u8 *data, u32 n)
{
    for (; n; n--, data += g_form.bytes)
        if (counts(data + g_form.position - 1)) out_vertices(data, 1);
}

/* ---- indices ---- */

/* 24 of them for the vertices from 0 on, and how much larger the next 24 are */
static const vec_ushort8 PATTERN[4][3] = {
    { { 0, 1, 2, 0, 2, 3, 4, 5 }, { 6, 4, 6, 7, 8, 9, 10, 8 }, { 10, 11, 12, 13, 14, 12, 14, 15 } }, /* quads */
    { { 0, 1, 2, 3, 4, 5, 6, 7 }, { 8, 9, 10, 11, 12, 13, 14, 15 }, { 16, 17, 18, 19, 20, 21, 22, 23 } },
    { { 0, 1, 2, 2, 1, 3, 2, 3 }, { 4, 4, 3, 5, 4, 5, 6, 6 }, { 5, 7, 6, 7, 8, 8, 7, 9 } }, /* a strip: every other one turned around */
    { { 0, 1, 2, 0, 2, 3, 0, 3 }, { 4, 0, 4, 5, 0, 5, 6, 0 }, { 6, 7, 0, 7, 8, 0, 8, 9 } } /* a fan */
};
static const vec_ushort8 MORE[4][3] = {
    { { 16, 16, 16, 16, 16, 16, 16, 16 }, { 16, 16, 16, 16, 16, 16, 16, 16 }, { 16, 16, 16, 16, 16, 16, 16, 16 } },
    { { 24, 24, 24, 24, 24, 24, 24, 24 }, { 24, 24, 24, 24, 24, 24, 24, 24 }, { 24, 24, 24, 24, 24, 24, 24, 24 } },
    { { 8, 8, 8, 8, 8, 8, 8, 8 }, { 8, 8, 8, 8, 8, 8, 8, 8 }, { 8, 8, 8, 8, 8, 8, 8, 8 } },
    { { 0, 8, 8, 0, 8, 8, 0, 8 }, { 8, 0, 8, 8, 0, 8, 8, 0 }, { 8, 8, 0, 8, 8, 0, 8, 8 } }
};

/* 16 bytes out of two quadwords, from this one on */
static inline vec_ushort8 out_of(vec_ushort8 a, vec_ushort8 b, u32 from)
{
    static const V same = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    return spu_shuffle(a, b, (V)spu_add((W)same, (W)spu_splats((u8)from)));
}

/* count: what indices_of() says, not 0 */
void out_indices(u32 prim, u32 count, u32 base)
{
    const u32 kind = prim < 2 ? 0 : prim - 1, off = s_off, blocks = (count + 7) >> 3;
    const vec_ushort8 *p = PATTERN[kind], *m = MORE[kind];
    vec_ushort8 now[3], before = s_tail, last = s_tail, *to = s_index;
    const vec_ushort8 first = spu_splats((u16)base);
    u32 k, q = 0;
    now[0] = spu_add(p[0], first), now[1] = spu_add(p[1], first), now[2] = spu_add(p[2], first);
    for (k = 0; k < blocks; k++)
    {
        const vec_ushort8 v = now[q];
        if (SELDOM(to == s_indexEnd))
        {
            s_index = to;
            index_out();
            to = s_index;
        }
        now[q] = spu_add(v, m[q]);
        q = q == 2 ? 0 : q + 1;
        *to++ = out_of(last, v, 16 - 2 * off);
        before = last;
        last = v;
    }
    /* the last one counts only when it is full */
    if (off + count < 8 * blocks) to--;
    s_index = to;
    s_tail = out_of(before, last, 2 * (count + 8 - 8 * blocks));
    s_off = (off + count) & 7;
}

/* Everything is on its way. The next one begins with out_begin() */
void out_end(void)
{
    out_settle();
    window_out();
    if (s_off)
    {
        if (s_index == s_indexEnd) index_out();
        *s_index++ = out_of(s_tail, s_tail, 16 - 2 * s_off);
    }
    index_out();
    s_off = 0;
}
