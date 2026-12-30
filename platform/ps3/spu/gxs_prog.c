// HarissaCube PS3 Port - the graphics front end on an SPE: programs of the RSX, as place_fp(), get_vp() and use_vp() in ps3_gx.cpp
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs_draw.h"
#include "gxs_regs.h"

enum { FPS = 32, FILLED = 256, LOADED = 64 };

/* ---- fragment programs ---- */

GxsFp *g_fp;
static GxsFp s_fp[FPS] ALIGNED(128);

/* Where a program lies that has these values in it */
typedef struct { u32 hash[2], pos, round; } Filled;
static Filled s_filled[FILLED] ALIGNED(16);
static u32 s_pos, s_bytes; /* the place of the one in use, 0 bytes: it needs none */

static int find(W key, u32 proj, u32 unit)
{
    GxsFp *f = &s_fp[spu_extract(key, 1) % FPS];
    if (SELDOM(!same(*(const W *)f->key, key)))
    {
        static GxsFp set[GXS_WAYS] ALIGNED(128);
        const u32 at = spu_extract(key, 0) % (GXS_FPS / GXS_WAYS);
        u32 i;
        dma_get(set, g_boot.fps + at * (u32)sizeof(set), sizeof(set), TAG_OBJECT);
        dma_wait(1 << TAG_OBJECT);
        for (i = 0; i < GXS_WAYS && !same(*(const W *)set[i].key, key); i++) {}
        if (i == GXS_WAYS)
        {
            /* a place that is free, or any */
            for (i = 0; i < GXS_WAYS && set[i].key[3]; i++) {}
            if (i == GXS_WAYS) i = spu_extract(key, 2) % GXS_WAYS;
            g_want |= GXS_WANT_FP;
            g_why |= GXS_WHY_FP;
            g_work.fp = at * GXS_WAYS + i;
            g_work.proj = proj;
            g_work.unit = unit;
            *(W *)g_work.fpKey = key;
            return 0;
        }
        *f = set[i];
    }
    g_fp = f;
    return 1;
}

int fp_find(u32 proj, u32 unit)
{
    const W extra = { proj, unit, 0, 0 };
    return find(mix_last(mix(g_pixel.key, extra)), proj, unit);
}

int fp_copy(u32 kind) { return find(mix_last(mix(mix_first(6), spu_splats(kind))), 0, 0); }

/* The program goes to its new place, with its values in it. word = value * mul + add with one rounding, as the PPU has it */
static int fill(const GxsFp *f, u32 pos)
{
    const u32 first = f->patches * (u32)sizeof(GxsPatch), bytes = (first + f->words * 4 + 15) & ~15u;
    const GxsPatch *q, *end;
    u8 *data;
    u32 *code;
    if (bytes > 16384) return 0;
    data = room();
    dma_get(data, f->data, bytes, TAG_OBJECT);
    dma_wait(1 << TAG_OBJECT);
    q = (const GxsPatch *)data;
    end = q + f->patches;
    code = (u32 *)end;
    for (; q < end; q++)
    {
        const double v = (double)g_value[q->place & 0xFFFF] * (double)number(q->mul) + (double)number(q->add);
        const u32 b = bits((float)v);
        code[q->place >> 16] = b << 16 | b >> 16; /* halves the other way around */
    }
    dma_put(code, ring_ea(RING_PROGRAMS, pos), (f->words * 4 + 15) & ~15u, TAG_PROGRAM);
    g_roomTags |= 1 << TAG_PROGRAM;
    return 1;
}

int fp_use(u32 proj)
{
    const GxsFp *f = g_fp;
    const u32 used = f->inputs & 0xFF, bytes = (f->words * 4 + 15) & ~15u;
    u32 offset = f->offset, pos = 0, i;
    if (f->patches)
    {
        const W *v = (const W *)g_value;
        W h = *(const W *)f->key;
        Filled *p;
        for (i = 0; i < 7; i++)
        {
            u32 m = f->uses[i], k;
            for (k = 0; m; k++, m >>= 4)
                if (m & 15) h = mix(h, spu_and(v[8 * i + k], spu_maskw(m & 15)));
        }
        h = mix_last(h);
        p = &s_filled[spu_extract(h, 2) % FILLED];
        if (p->hash[0] == spu_extract(h, 0) && p->hash[1] == spu_extract(h, 1) && ring_round(RING_PROGRAMS, p->pos) == p->round)
        {
            pos = p->pos;
            ring_used(RING_PROGRAMS, pos, bytes);
        }
        else
        {
            rsx_change(); /* what waits may need a program that lies where this one goes */
            pos = ring_get(RING_PROGRAMS, bytes);
            if (!fill(f, pos))
            {
                g_why |= GXS_WHY_LONG;
                return 0;
            }
            p->hash[0] = spu_extract(h, 0), p->hash[1] = spu_extract(h, 1);
            p->pos = pos;
            p->round = ring_round(RING_PROGRAMS, pos);
            /* the RSX only reads it when it is told where */
            if (g_reg[R_FP_ADDRESS >> 2] == (1 | (g_rsx.ring[RING_PROGRAMS].offset + pos))) g_reg[R_FP_ADDRESS >> 2] = 0;
        }
        offset = g_rsx.ring[RING_PROGRAMS].offset + pos;
    }
    rsx_set(R_FP_ADDRESS, 1 | offset);
    for (i = 0; i < 8; i++)
        if (used >> i & 1) rsx_set(R_TEX_COORD_CONTROL + 4 * i, ~proj >> i & 1);
    rsx_set(R_FP_CONTROL, f->control);
    s_pos = pos;
    s_bytes = f->patches ? bytes : 0;
    return 1;
}

/* Something was drawn with it */
void fp_drawn(void) { ring_used(RING_PROGRAMS, s_pos, s_bytes); }

/* ---- vertex programs ---- */

VertexProgram g_vp;

/* The ones in the RSX */
typedef struct { W key; u32 at, instructions, inputs, outputs; } Loaded;
static Loaded s_loaded[LOADED] ALIGNED(16);
static u32 s_loadedN, s_next, s_inputs;

void vp_forget(void) { s_loadedN = s_next = 0; }

static void load(W key, const GxsVp *v)
{
    static const W UPLOAD = { 0x20 << 18 | R_VP_INSTRUCTIONS, 0, 0, 0 };
    const u32 n = v->instructions;
    const W *code = (const W *)room();
    u32 *p, i, left;
    rsx_change(); /* what waits may need one that goes now */
    dma_get(g_room, v->code, n * 16, TAG_OBJECT);
    if (s_next + n > GXS_VP_ROOM) s_next = 0;
    for (i = 0; i < s_loadedN;)
        if (s_loaded[i].at < s_next + n && s_loaded[i].at + s_loaded[i].instructions > s_next) s_loaded[i] = s_loaded[--s_loadedN];
        else i++;
    if (s_loadedN == LOADED) s_loaded[0] = s_loaded[--s_loadedN];
    {
        Loaded *l = &s_loaded[s_loadedN++];
        l->key = key;
        l->at = s_next;
        l->instructions = n;
        l->inputs = v->inputs;
        l->outputs = v->outputs;
    }
    p = cmd(2);
    p[0] = head(R_VP_UPLOAD_FROM, 1);
    p[1] = s_next;
    g_cmd = p + 2;
    dma_wait(1 << TAG_OBJECT);
    for (left = n; left; left -= i, code += i)
    {
        i = left < 8 ? left : 8;
        p = cmd(33);
        *p = i == 8 ? spu_extract(UPLOAD, 0) : head(R_VP_INSTRUCTIONS, 4 * i);
        g_cmd = rows_out(p + 1, code, i);
    }
    s_next += n;
    g_reg[R_VP_START >> 2] = 0xDEADBEEF;
    g_touched |= GXS_TOUCHED_PROGRAMS;
}

int vp_find(W key)
{
    static GxsVp set[GXS_WAYS] ALIGNED(128);
    const Loaded *l = s_loaded, *const end = s_loaded + s_loadedN;
    u32 i;
    for (; l < end; l++)
        if (same(l->key, key)) break;
    if (l == end)
    {
        const u32 at = spu_extract(key, 0) % (GXS_VPS / GXS_WAYS);
        dma_get(set, g_boot.vps + at * (u32)sizeof(set), sizeof(set), TAG_OBJECT);
        dma_wait(1 << TAG_OBJECT);
        for (i = 0; i < GXS_WAYS && !same(*(const W *)set[i].key, key); i++) {}
        if (i == GXS_WAYS)
        {
            for (i = 0; i < GXS_WAYS && set[i].key[3]; i++) {}
            if (i == GXS_WAYS) i = spu_extract(key, 2) % GXS_WAYS;
            g_want |= GXS_WANT_VP;
            g_why |= GXS_WHY_VP;
            g_work.vp = at * GXS_WAYS + i;
            *(W *)g_work.vpKey = key;
            return 0;
        }
        g_vp.bad = set[i].bad;
        if (g_vp.bad) return 1;
        load(key, &set[i]);
        l = &s_loaded[s_loadedN - 1];
    }
    g_vp.at = l->at;
    g_vp.inputs = l->inputs;
    g_vp.outputs = l->outputs;
    g_vp.bad = 0;
    return 1;
}

void vp_use(void)
{
    /* the start is written again whenever anything changes: a program may have been loaded to the same place */
    if (g_reg[R_VP_START >> 2] != g_vp.at || g_reg[R_VP_INPUTS >> 2] != g_vp.inputs || g_reg[R_VP_OUTPUTS >> 2] != g_vp.outputs)
    {
        rsx_put(R_VP_START, g_vp.at);
        rsx_set(R_VP_INPUTS, g_vp.inputs);
        rsx_set(R_VP_OUTPUTS, g_vp.outputs);
        rsx_set(R_CLIP_PLANES, g_vp.outputs & 64 ? 2 : 0); /* seen where it is not negative */
        s_inputs = ~0u;
    }
    if (s_inputs != g_vp.inputs || g_reg[R_VERTEX_FORMAT >> 2] == 0xDEADBEEF)
    {
        u32 off = ~g_vp.inputs & 0xFFFF, i;
        for (i = 0; off; i++, off >>= 1)
            if (off & 1) rsx_set(R_VERTEX_FORMAT + 4 * i, V_FLOAT);
        s_inputs = g_vp.inputs;
    }
}

void vp_flat(void)
{
    g_vp.at = GXS_VP_ROOM;
    g_vp.inputs = g_boot.flatInputs;
    g_vp.outputs = g_boot.flatOutputs;
    vp_use();
}

void prog_empty(void)
{
    u32 i;
    for (i = 0; i < FPS; i++) s_fp[i].key[3] = 0;
    vp_forget();
}
