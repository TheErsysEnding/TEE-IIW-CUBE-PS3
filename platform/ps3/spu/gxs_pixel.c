// HarissaCube PS3 Port - the graphics front end on an SPE: what the pixels need, as cx_gx_pipe_setup(), ps3_fp_constants() and apply_states()
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs_draw.h"
#include "gxs_regs.h"

Pixel g_pixel;
float g_value[200] ALIGNED(16);

void pixel_key(void)
{
    static const W FIRST[4] = { { 0, 2, 4, 6 }, { 8, 10, 12, 14 } };
    static const W STAGE[4] = { { 0, 1, 2, 3 }, { 4, 5, 6, 7 }, { 8, 9, 10, 11 }, { 12, 13, 14, 15 } };
    const W low24 = spu_splats(0xFFFFFFu);
    const u32 *bp = g_gx.bp;
    const W *q = (const W *)bp, *tev = q + 0x30, *order = q + 0x0A, *ind = q + 0x04, *ksel = q + 0x3D;
    const u32 stages = (bp[0] >> 10 & 15) + 1, control = bp[0x43], blend = bp[0x41], alpha = bp[0x42];
    const W n = spu_splats(stages);
    u32 gen = bp[0] & 0x7F3FFF, indirect = gen >> 16 & 7, used = 0, i, z;
    W h = mix_first(1), clamp = spu_splats(0xFFFFFFFFu), bump = spu_splats(0u);
    Pixel *p = &g_pixel;

    /* colour and alpha of two stages each */
    for (i = 0; 2 * i < stages; i++)
    {
        const W mask = 2 * i + 1 < stages ? low24 : spu_and(low24, (W)spu_maskb(0xFF00));
        const W t = spu_and(tev[i], mask);
        h = mix(h, t);
        clamp = spu_and(clamp, spu_orc(t, mask));
    }
    clamp = spu_and(clamp, spu_rlqwbyte(clamp, 8));
    clamp = spu_and(clamp, spu_rlqwbyte(clamp, 4));
    if (!(spu_extract(clamp, 0) >> 19 & 1)) gen |= 1 << 23;
    /* texture unit and coordinate of two stages in each word */
    for (i = 0; i < 2; i++)
    {
        const W whole = spu_cmpgt(n, spu_add(FIRST[i], 1)), half = spu_cmpeq(n, spu_add(FIRST[i], 1));
        h = mix(h, spu_and(order[i], spu_or(spu_and(whole, low24), spu_and(half, spu_splats(0xFFFu)))));
    }
    for (i = 0; 4 * i < stages; i++)
    {
        const W there = spu_cmpgt(n, STAGE[i]), t = spu_and(ind[i], there);
        const W none = spu_cmpeq(spu_and(t, spu_splats(0x1FFF80u)), 0);
        const W v = spu_andc(spu_and(t, spu_splats(0x1FFFFFu)), none);
        h = mix(h, v);
        bump = spu_or(bump, v);
    }
    h = mix(h, spu_and(ksel[0], spu_and(low24, (W)spu_maskb(0x00FF))));
    h = mix(h, spu_and(ksel[1], low24));
    h = mix(h, spu_and(ksel[2], spu_and(low24, (W)spu_maskb(0xFF00))));
    p->bump = spu_extract(spu_gather(spu_cmpgt(bump, 0)), 0);

    for (i = 0; i < stages; i++)
    {
        const u32 o = bp[0x28 + (i >> 1)] >> (12 * (i & 1)) & 0xFFF;
        p->order[i] = (u16)o;
        if (o >> 6 & 1) used |= 1u << (o & 7);
    }
    if (indirect > 4) indirect = 4;
    p->indRef = p->indShift = 0;
    if (indirect)
    {
        p->indRef = bp[0x27] & ((1u << (6 * indirect)) - 1);
        p->indShift = (bp[0x25] & 0xFFFF) | bp[0x26] << 16;
        for (i = 0; i < indirect; i++) used |= 1u << (p->indRef >> (6 * i) & 7);
    }
    /* registers outside of 0..255: another program */
    for (i = 0; i < 4; i++)
    {
        const u32 far = spu_extract(spu_gather(spu_cmpgt(((const W *)g_gx.tev)[i], 255)), 0);
        if (far >> 1) gen |= 1u << (24 + 2 * i);
        if (far & 1) gen |= 1u << (25 + 2 * i);
    }
    p->format = control & 7;
    p->dstAlphaOn = 0;
    if ((alpha >> 8 & 1) && p->format == 1)
    {
        const u32 sf = blend >> 8 & 7, df = blend >> 5 & 7;
        if (!((blend & 1) && !(blend >> 11 & 1) && (sf >> 1 == 2 || df >> 1 == 2))) p->dstAlphaOn = 1; /* the blending does not read the alpha of the source */
        else if (!(alpha & 0xFF)) p->dstAlphaOn = 2;
    }
    z = bp[0xF5] & 15;
    if (z >> 2 != 1 && z >> 2 != 2) z = 0;
    if ((control >> 6 & 1) && !(gen >> 19 & 1)) z = 0;
    {
        const W rest = { gen, (bp[0xF3] >> 16 & 0xFF) | (bp[0xF1] >> 20 & 15) << 8 | p->dstAlphaOn << 16 | (p->format == 1 || p->format == 2 ? p->format : 0) << 20 | z << 24, p->indRef, p->indShift };
        h = mix(h, rest);
    }
    p->key = h;
    p->textures = used;
    p->stages = stages;
    p->indirect = indirect;
    /* depths of the triangle before, or a second pass for the alpha (alpha_pass() in ps3_gx.cpp) */
    p->ppu = gen >> 19 & 1;
    if (p->format == 1 && (blend >> 4 & 1) && (alpha >> 8 & 1))
        p->ppu |= blend & 1 ? !p->dstAlphaOn : (blend >> 1 & 1) && (blend >> 12 & 15) != 3;
}

static float fog(u32 v) { return number((v >> 19 & 1) << 31 | (v >> 11 & 0xFF) << 23 | (v & 0x7FF) << 12); }
static float whole(u32 n) { return (float)n; }

/* Everything that can be in a program; only what the stages in use look at is right */
void pixel_values(void)
{
    enum { REG = 0, REG8 = 4, REGF = 8, KONST = 12, KONSTF = 16, IND = 94, SU = 118, MAP = 134, STAGE = 150, ISTAGE = 182 };
    const u32 *bp = g_gx.bp;
    F *v = (F *)g_value;
    float su[16];
    u32 i, k;
    for (i = 0; i < 4; i++)
    {
        const W reg = ((const W *)g_gx.tev)[i], konst = spu_and(((const W *)g_gx.tev)[4 + i], 255), low = spu_and(reg, 255);
        v[REG + i] = spu_convtf((vec_int4)reg, 0);
        v[REG8 + i] = spu_convtf((vec_int4)low, 0);
        v[REGF + i] = spu_convtf((vec_int4)spu_add(low, spu_rlmask(low, -7)), 0);
        v[KONST + i] = spu_convtf((vec_int4)konst, 0);
        v[KONSTF + i] = spu_convtf((vec_int4)spu_add(konst, spu_rlmask(konst, -7)), 0);
    }
    {
        const F a = { whole(bp[0xF3] & 0xFF), whole(bp[0xF3] >> 8 & 0xFF), fog(bp[0xEE]), whole(bp[0xEF] & 0xFFFFFF) };
        const F b = { number((127 - (bp[0xF0] & 31)) << 23), fog(bp[0xF1]), whole(bp[0xF2] >> 16 & 0xFF), whole(bp[0xF2] >> 8 & 0xFF) };
        const F c = { whole(bp[0xF2] & 0xFF), whole(bp[0x42] & 0xFF), whole(bp[0xF4] & 0xFFFFFF), 0.0f };
        v[20] = a, v[21] = b, v[22] = c;
    }
    for (i = 0; i < 16; i++) g_value[SU + i] = su[i] = whole((bp[0x30 + i] & 0xFFFF) + 1);
    for (i = 0; i < g_pixel.stages; i++)
    {
        const u32 o = g_pixel.order[i], crd = o >> 3 & 7;
        const Unit *u = &g_unit[o & 7];
        if (!(o >> 6 & 1)) continue;
        g_value[MAP + 2 * (o & 7)] = u->x;
        g_value[MAP + 2 * (o & 7) + 1] = u->y;
        g_value[STAGE + 2 * i] = times(su[2 * crd], u->x);
        g_value[STAGE + 2 * i + 1] = times(su[2 * crd + 1], u->y);
    }
    if (!g_pixel.bump || !g_pixel.indirect) return;
    for (i = 0; i < 3; i++)
    {
        /* The GX drops the fraction before it shifts to the left, but after it shifts to the right */
        const u32 *r = &bp[6 + 3 * i];
        const s32 shift = (s32)((r[0] >> 22 & 3) | (r[1] >> 22 & 3) << 2 | (r[2] >> 22 & 1) << 4) - 17;
        const float down = number((u32)(127 + (shift < 0 ? shift : 0)) << 23), up = number((u32)(127 + (shift > 0 ? shift : 0)) << 23);
        float *to = &g_value[IND + 8 * i];
        for (k = 0; k < 3; k++)
        {
            to[k] = (float)((s32)(r[k] << 21) >> 21) * down * 0.125f;
            to[4 + k] = (float)((s32)(r[k] << 10) >> 21) * down * 0.125f;
        }
        to[3] = down * 0.00390625f;
        to[7] = up;
    }
    for (i = 0; i < g_pixel.indirect; i++)
    {
        const u32 r = g_pixel.indRef >> (6 * i) & 63, crd = r >> 3, ss = g_pixel.indShift >> (8 * i) & 0xFF;
        const Unit *u = &g_unit[r & 7];
        g_value[ISTAGE + 2 * i] = times(su[2 * crd], u->x) * number((127 - (ss & 15)) << 23);
        g_value[ISTAGE + 2 * i + 1] = times(su[2 * crd + 1], u->y) * number((127 - (ss >> 4)) << 23);
    }
}

/* Where the scale of a coordinate is the size of the texture nothing has to be multiplied */
u32 pixel_scale(void)
{
    const u32 *su = &g_gx.bp[0x30];
    u32 i, unit = 0;
    for (i = 0; i < g_pixel.stages; i++)
    {
        const u32 o = g_pixel.order[i], crd = o >> 3 & 7;
        const Unit *u = &g_unit[o & 7];
        if ((o >> 6 & 1) && (su[2 * crd] & 0xFFFF) + 1 == u->w && (su[2 * crd + 1] & 0xFFFF) + 1 == u->h) unit |= 1u << i;
    }
    for (i = 0; i < g_pixel.indirect; i++)
    {
        const u32 r = g_pixel.indRef >> (6 * i) & 63, crd = r >> 3, ss = g_pixel.indShift >> (8 * i) & 0xFF;
        const Unit *u = &g_unit[r & 7];
        if ((su[2 * crd] & 0xFFFF) + 1 == u->w << (ss & 15) && (su[2 * crd + 1] & 0xFFFF) + 1 == u->h << (ss >> 4)) unit |= 0x10000u << i;
    }
    return unit;
}

/* Culling, depth, blending, scissor */
void pixel_raster(void)
{
    static const u16 source[8] = { V_ZERO, V_ONE, V_DST_COLOR, V_ONE_MINUS_DST_COLOR, V_SRC_ALPHA, V_ONE_MINUS_SRC_ALPHA, V_DST_ALPHA, V_ONE_MINUS_DST_ALPHA };
    static const u16 target[8] = { V_ZERO, V_ONE, V_SRC_COLOR, V_ONE_MINUS_SRC_COLOR, V_SRC_ALPHA, V_ONE_MINUS_SRC_ALPHA, V_DST_ALPHA, V_ONE_MINUS_DST_ALPHA };
    const u32 *bp = g_gx.bp;
    const u32 cull = bp[0] >> 14 & 3, z = bp[0x40], bm = bp[0x41], op = bm >> 12 & 15, tl = bp[0x20], br = bp[0x21], offset = bp[0x59];
    const u32 logic = !(bm & 1) && (bm >> 1 & 1) && op != 3;
    s32 x0, y0, x1, y1;

    rsx_set(R_CULL_ENABLE, cull == 1 || cull == 2);
    if (cull == 1 || cull == 2) rsx_set(R_CULL_FACE, cull == 1 ? V_CULL_FRONT : V_CULL_BACK);

    rsx_set(R_DEPTH_TEST, z & 1);
    if (z & 1) rsx_set(R_DEPTH_FUNC, V_NEVER + (z >> 1 & 7));
    rsx_set(R_DEPTH_WRITE, z & (z >> 4) & 1);

    if (bm & 1)
    {
        u32 sf = V_ONE, df = V_ONE, eq = V_FUNC_REVERSE_SUBTRACT, sa, da, ea;
        if (!(bm >> 11 & 1)) sf = source[bm >> 8 & 7], df = target[bm >> 5 & 7], eq = V_FUNC_ADD;
        sa = sf, da = df, ea = eq;
        if (g_pixel.dstAlphaOn) sa = g_pixel.dstAlphaOn == 1 ? V_ONE : V_ZERO, da = V_ZERO, ea = V_FUNC_ADD;
        rsx_set(R_BLEND_SOURCE, sf | sa << 16);
        rsx_set(R_BLEND_TARGET, df | da << 16);
        rsx_set(R_BLEND_EQUATION, eq | ea << 16);
    }
    rsx_set(R_BLEND_ENABLE, bm & 1);
    rsx_set(R_LOGIC_ENABLE, logic);
    if (logic) rsx_set(R_LOGIC_OP, V_CLEAR + op);
    rsx_set(R_COLOR_MASK, (bm >> 3 & 1 ? 0x010101u : 0) | ((bm >> 4 & 1) && g_pixel.format == 1 ? 1u << 24 : 0));

    x0 = (s32)(tl >> 12 & 0x7FF) - (s32)((offset & 0x3FF) * 2);
    y0 = (s32)(tl & 0x7FF) - (s32)((offset >> 10 & 0x3FF) * 2);
    x1 = (s32)(br >> 12 & 0x7FF) - (s32)((offset & 0x3FF) * 2) + 1;
    y1 = (s32)(br & 0x7FF) - (s32)((offset >> 10 & 0x3FF) * 2) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > EFB_W) x1 = EFB_W;
    if (y1 > EFB_H) y1 = EFB_H;
    if (x1 <= x0 || y1 <= y0) rsx_scissor(0, 0, 0, 0);
    else rsx_scissor((u32)x0, (u32)y0, (u32)(x1 - x0), (u32)(y1 - y0));
}
