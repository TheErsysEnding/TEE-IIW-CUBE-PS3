// HarissaCube PS3 Port - vertices on an SPE: from the numbers in the command stream and in the arrays of the game to four words for every attribute
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "spe.h"

/*
 * SPE_JOB_VTX: ea[0] the vertices as they are in the command stream -> ea[1] as the RSX reads them (on a quadword), ea[2] the
 * SpeVertexPlan, ea[3] the RAM of the game, ea[4] the same for its second part; arg: vertices, mask for places in RAM, end of the first part of it, start and end of the
 * second one. The words are the ones of run_loader() in cx_gx_draw.cpp: whole numbers are put into a float as they are, and the
 * vertex program makes the right ones of them (CX_VS_DECODE). What a number for an array points to outside of the RAM is 0.
 */
typedef vec_uchar16 V;
typedef vec_uint4 W;

enum { MOST = 512, STREAM_BYTES = 16 * 1024, OUT_BYTES = 16 * 1024, ARRAY_BYTES = 48 * 1024, LIST_COST = 32 + 8 + 4, SLACK = 128 };

static SpeVertexPlan s_plan;
static V s_nothing[2];

/* How the 16 bytes from the first one of an attribute become its four words */
typedef struct
{
    V pick;               /* 16: 0x4B, 128: 0, 192: 0xFF */
    W flip;
    int packed;           /* a colour with less than 8 bits for each part: */
    W high, highMask, low, lowMask;
    u32 size;
} Way;

static inline V bytes_at(u32 p)
{
    static const V same = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    const V *q = (const V *)(uintptr_t)(p & ~15u);
    return spu_shuffle(q[0], q[1], (V)spu_add((W)same, (W)spu_splats((u8)(p & 15))));
}

static void way_of(const SpeVertexStep *step, Way *w)
{
    static const u8 colourBytes[8] = { 2, 3, 4, 2, 3, 4, 4, 4 };
    u8 *p = (u8 *)&w->pick;
    u32 *f = (u32 *)&w->flip, i;
    w->packed = 0;
    if (step->what == SPE_VTX_COLOUR)
    {
        w->size = colourBytes[step->format];
        w->flip = spu_splats(0u);
        w->pick = (V){ 16, 128, 128, 0, 16, 128, 128, 1, 16, 128, 128, 2, 16, 128, 128, 3 };
        switch (step->format)
        {
        case 0:
            w->packed = 1;
            w->pick = (V){ 128, 128, 0, 1, 128, 128, 0, 1, 128, 128, 0, 1, 128, 128, 0, 1 };
            w->high = (W){ 24, 29, 3, 0 }, w->highMask = (W){ 0xF8, 0xFC, 0xF8, 0 };
            w->low = (W){ 19, 23, 30, 0 }, w->lowMask = (W){ 7, 3, 7, 0 };
            w->flip = (W){ 0x4B000000, 0x4B000000, 0x4B000000, 0x4B0000FF };
            break;
        case 1: case 2: w->pick = spu_insert((u8)192, w->pick, 15); break;
        case 3:
            w->packed = 1;
            w->pick = (V){ 128, 128, 0, 1, 128, 128, 0, 1, 128, 128, 0, 1, 128, 128, 0, 1 };
            w->high = (W){ 24, 28, 0, 4 }, w->highMask = spu_splats(0xF0u);
            w->low = (W){ 20, 24, 28, 0 }, w->lowMask = spu_splats(0x0Fu);
            w->flip = spu_splats(0x4B000000u);
            break;
        case 4:
            w->packed = 1;
            w->pick = (V){ 128, 0, 1, 2, 128, 0, 1, 2, 128, 0, 1, 2, 128, 0, 1, 2 };
            w->high = (W){ 16, 22, 28, 2 }, w->highMask = spu_splats(0xFCu);
            w->low = (W){ 10, 16, 22, 28 }, w->lowMask = spu_splats(0x03u);
            w->flip = spu_splats(0x4B000000u);
            break;
        }
        return;
    }
    w->size = step->count << (step->format < 2 ? 0 : step->format < 4 ? 1 : 2);
    w->pick = spu_splats((u8)128);
    w->flip = spu_splats(0u);
    for (i = 0; i < step->count; i++, p += 4)
        switch (step->format)
        {
        case 0: case 1: p[0] = 16, p[3] = (u8)i, f[i] = step->format == 1 ? 0x80 : 0; break;
        case 2: case 3: p[0] = 16, p[2] = (u8)(2 * i), p[3] = (u8)(2 * i + 1), f[i] = step->format == 3 ? 0x8000 : 0; break;
        default: p[0] = (u8)(4 * i), p[1] = (u8)(4 * i + 1), p[2] = (u8)(4 * i + 2), p[3] = (u8)(4 * i + 3); break;
        }
}

/* Four vertices at a time, so up to three behind the last one are written as well */
static void decode(const Way *way, const W *where, W *o, u32 stride, u32 n)
{
    const V ones = spu_splats((u8)0x4B), pick = way->pick;
    const W flip = way->flip, high = way->high, highMask = way->highMask, low = way->low, lowMask = way->lowMask;
    u32 i;
#define FOUR(finish) \
    for (i = 0; i < n; i += 4, o += 4 * stride) \
    { \
        W at = *where++; \
        W a = (W)spu_shuffle(bytes_at(spu_extract(at, 0)), ones, pick), b = (W)spu_shuffle(bytes_at(spu_extract(at, 1)), ones, pick); \
        W c = (W)spu_shuffle(bytes_at(spu_extract(at, 2)), ones, pick), d = (W)spu_shuffle(bytes_at(spu_extract(at, 3)), ones, pick); \
        o[0] = finish(a), o[stride] = finish(b), o[2 * stride] = finish(c), o[3 * stride] = finish(d); \
    }
#define PLAIN(x) spu_xor(x, flip)
#define PACKED(x) spu_or(spu_or(spu_and(spu_rl(x, (vec_int4)high), highMask), spu_and(spu_rl(x, (vec_int4)low), lowMask)), flip)
    if (way->packed) FOUR(PACKED)
    else FOUR(PLAIN)
}

/* Where the vertices have a step: an address in local memory for each */
static void in_stream(W *where, u32 from, u32 bytes, u32 n)
{
    W at = { from, from + bytes, from + 2 * bytes, from + 3 * bytes }, more = spu_splats(4 * bytes);
    u32 i;
    for (i = 0; i < n; i += 4, at = spu_add(at, more)) *where++ = at;
}

/* The same for one that gives a number: what it stands for is on its way into room afterwards (tag TAG_AHEAD) */
static void in_array(const SpeJob *job, const SpeVertexStep *step, W *where, u8 *room, u32 share, u32 size, u32 from, u32 bytes, u32 n)
{
    const V pick = step->type == 2 ? (V){ 128, 128, 128, 0, 128, 128, 128, 16, 128, 128, 128, 0, 128, 128, 128, 16 }
                                   : (V){ 128, 128, 0, 1, 128, 128, 16, 17, 128, 128, 0, 1, 128, 128, 16, 17 };
    const V halves = { 0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23 };
    const W base = spu_splats(s_plan.base[step->array]), mask = spu_splats(job->arg[1]);
    const vec_ushort8 apart = (vec_ushort8)spu_splats(s_plan.apart[step->array]);
    const u32 end1 = job->arg[2], start2 = job->arg[3], end2 = job->arg[4], ram = (u32)job->ea[3], ram2 = (u32)job->ea[4];
    W least = spu_splats(0xFFFFFFFFu), most = spu_splats(0u);
    u32 i, lo, hi;
    for (i = 0; i < n; i += 4, from += 4 * bytes)
    {
        W a = (W)spu_shuffle(bytes_at(from), bytes_at(from + bytes), pick);
        W b = (W)spu_shuffle(bytes_at(from + 2 * bytes), bytes_at(from + 3 * bytes), pick);
        a = spu_mulo((vec_ushort8)spu_shuffle(a, b, halves), apart);
        a = spu_and(spu_add(a, base), mask);
        if (i + 4 > n) /* behind the last vertex: the same as the first of these four */
        {
            u32 k;
            for (k = n - i; k < 4; k++) a = spu_insert(spu_extract(a, 0), a, k);
        }
        least = spu_sel(least, a, spu_cmpgt(least, a));
        most = spu_sel(most, a, spu_cmpgt(a, most));
        where[i / 4] = a;
    }
    least = spu_sel(least, spu_rlqwbyte(least, 8), spu_cmpgt(least, spu_rlqwbyte(least, 8)));
    least = spu_sel(least, spu_rlqwbyte(least, 4), spu_cmpgt(least, spu_rlqwbyte(least, 4)));
    most = spu_sel(spu_rlqwbyte(most, 8), most, spu_cmpgt(most, spu_rlqwbyte(most, 8)));
    most = spu_sel(spu_rlqwbyte(most, 4), most, spu_cmpgt(most, spu_rlqwbyte(most, 4)));
    lo = spu_extract(least, 0);
    hi = spu_extract(most, 0) + size;
#define THERE(from, to) ((to) <= end1 || ((from) >= start2 && (to) <= end2))
    if (hi - lo <= share && hi - lo <= 128 * n && THERE(lo, hi))
    {
        /* they lie close together: everything from the first to the last */
        const W move = spu_splats((u32)(uintptr_t)room - (lo & ~15u));
        mfc_get(room, (lo < start2 ? ram : ram2) + (lo & ~15u), (hi - (lo & ~15u) + 15) & ~15u, TAG_AHEAD, 0, 0);
        for (i = 0; i < n; i += 4) where[i / 4] = spu_add(where[i / 4], move);
    }
    else
    {
        mfc_list_element_t *list = (mfc_list_element_t *)room, *l = list;
        u32 *w = (u32 *)where, to = (u32)(uintptr_t)(room + ((n * sizeof(*list) + 15) & ~15u)), start = to;
        for (i = 0; i < n; i++)
        {
            u32 a = w[i], k = (a & 15) + size > 16 ? 32 : 16;
            if (!THERE(a, a + size))
            {
                w[i] = (u32)(uintptr_t)s_nothing;
                continue;
            }
            l->notify = 0;
            l->reserved = 0;
            l->size = k;
            l->eal = (a < start2 ? ram : ram2) + (a & ~15u);
            l++;
            w[i] = to + (a & 15);
            to += k;
        }
        for (; i & 3; i++) w[i] = w[i & ~3u];
        if (l != list) mfc_getl((void *)(uintptr_t)start, job->ea[3], list, (u32)((u8 *)l - (u8 *)list), TAG_AHEAD, 0, 0);
    }
#undef THERE
}

void spe_vtx(const SpeJob *job)
{
    u8 *const stream = g_speRoom, *const arrays = g_speRoom + STREAM_BYTES + 2 * OUT_BYTES;
    W *const out[2] = { (W *)(g_speRoom + STREAM_BYTES), (W *)(g_speRoom + STREAM_BYTES + OUT_BYTES) };
    W *where[24];
    Way way[24];
    u64 from = job->ea[0], to = job->ea[1];
    u32 left = job->arg[0], indexed = 0, written = 0, most, share = 0, b = 0, i, k, stride, bytes, steps;
    mfc_get(&s_plan, job->ea[2], sizeof(s_plan), TAG_IN, 0, 0);
    spe_wait(TAG_IN);
    steps = s_plan.steps, stride = s_plan.stride, bytes = s_plan.bytes;
    for (i = 0; i < steps; i++)
    {
        const SpeVertexStep *step = &s_plan.step[i];
        if (step->what == SPE_VTX_MATRIX) continue;
        way_of(step, &way[i]);
        written |= 1u << (step->out >> 2);
        indexed += step->type != 1;
    }
    most = MOST;
    if (most > (STREAM_BYTES - 32) / bytes) most = (STREAM_BYTES - 32) / bytes;
    if (most > OUT_BYTES / 16 / stride - 3) most = OUT_BYTES / 16 / stride - 3;
    if (steps > indexed) k = (steps - indexed) * (4 * MOST + 16); /* the addresses of what is in the stream */
    else k = 0;
    if (indexed)
    {
        share = ((ARRAY_BYTES - k) / indexed) & ~15u;
        if (most > (share - SLACK) / LIST_COST) most = (share - SLACK) / LIST_COST;
    }
    while (left)
    {
        u32 n = left < most ? left : most, off = (u32)from & 15;
        u8 *room = arrays;
        W *o = out[b];
        mfc_get(stream, from - off, (off + n * bytes + 15) & ~15u, TAG_IN, 0, 0);
        spe_wait(TAG_IN);
        for (i = 0; i < steps; i++)
        {
            const SpeVertexStep *step = &s_plan.step[i];
            u32 at = (u32)(uintptr_t)stream + off + step->at, need = (4 * n + 31) & ~15u;
            if (step->what == SPE_VTX_MATRIX) continue;
            where[i] = (W *)room;
            if (step->type == 1)
            {
                in_stream(where[i], at, bytes, n);
                room += need;
            }
            else
            {
                u32 space = share - need - SLACK;
                in_array(job, step, where[i], room + need, space < 16000 ? space : 16000, way[i].size, at, bytes, n);
                room += share;
            }
        }
        if (indexed) spe_wait(TAG_AHEAD);
        spe_wait(TAG_OUT + (b ? TAG_OUT_AHEAD - TAG_OUT : 0)); /* what was in this buffer before */
        for (k = 0; k < stride; k++)
            if (!((written >> k) & 1))
            {
                const W same = s_plan.first[k];
                for (i = 0; i < n; i++) o[i * stride + k] = same;
            }
        for (i = 0; i < steps; i++)
            if (s_plan.step[i].what != SPE_VTX_MATRIX) decode(&way[i], where[i], o + (s_plan.step[i].out >> 2), stride, n);
        for (i = 0; i < steps; i++)
            if (s_plan.step[i].what == SPE_VTX_MATRIX)
            {
                const u8 *p = stream + off + s_plan.step[i].at;
                u32 *word = (u32 *)o + s_plan.step[i].out;
                for (k = 0; k < n; k++, p += bytes, word += 4 * stride) *word = 0x4B000000u | (*p & 63);
            }
        mfc_put(o, to, n * stride * 16, b ? TAG_OUT_AHEAD : TAG_OUT, 0, 0);
        from += n * bytes;
        to += n * stride * 16;
        left -= n;
        b ^= 1;
    }
    mfc_write_tag_mask(1u << TAG_OUT | 1u << TAG_OUT_AHEAD);
    mfc_read_tag_status_all();
}
