// HarissaCube PS3 Port - RSX vertex programs, built at run time
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_gx_vp.h"

#include <string.h>

namespace
{

enum
{
    V_MOV = 1, V_MUL = 2, V_ADD = 3, V_MAD = 4, V_DP3 = 5, V_DPH = 6, V_DP4 = 7, V_MIN = 9, V_MAX = 10, V_SLT = 11, V_SGE = 12, V_ARL = 13,
    V_FRC = 14, V_FLR = 15, V_SEQ = 16, V_SGT = 18, V_SSG = 22,
    S_RCP = 2, S_RSQ = 4
};
enum { M_X = 1, M_Y = 2, M_Z = 4, M_W = 8, M_XY = 3, M_XYZ = 7, M_ZW = 12, M_XYW = 11, M_ALL = 15 };
enum { T_NONE, T_TEMP, T_INPUT, T_CONST };
enum { OUT_POS = 0, OUT_COL0 = 1, OUT_CLIP = 5 /* y: the first clip plane */, OUT_TC0 = 7 };

struct Src
{
    u8 type, swz[4], neg, abs, addr; /* addr: 0 = plain, else 1 + component of A0, 5 + component of A1 */
    u16 index;
};
struct Dst
{
    u8 kind, mask, index; /* 0 = temp, 1 = output, 2 = address register */
};

struct Asm
{
    u32 *code;
    u32 n, inputs, outputs, top;
    u64 busy;
    int bad;
} a;

Src src(u32 type, u32 index)
{
    Src s;
    s.type = (u8)type;
    s.index = (u16)index;
    s.neg = s.abs = s.addr = 0;
    for (u32 k = 0; k < 4; k++) s.swz[k] = (u8)k;
    return s;
}
Src R(u32 i) { return src(T_TEMP, i); }
Src C(u32 i) { return src(T_CONST, i); }
Src none(void) { return src(T_NONE, 0); }
Src swz(Src s, u32 x, u32 y, u32 z, u32 w)
{
    Src r = s;
    r.swz[0] = s.swz[x], r.swz[1] = s.swz[y], r.swz[2] = s.swz[z], r.swz[3] = s.swz[w];
    return r;
}
Src rep(Src s, u32 k) { return swz(s, k, k, k, k); }
Src neg(Src s) { s.neg ^= 1; return s; }
Src mag(Src s) { s.abs = 1; s.neg = 0; return s; }
Src at(Src s, u32 addr) { s.addr = (u8)addr; return s; }

const u32 NOTHING = 0xFF;

/* The literals, in the constants behind those of the core */
const float s_literal[VPC_LITERALS][4] = {
    { 0.0f, 1.0f, 0.5f, 255.0f },
    { 1.0f / 255.0f, 1.0f / 128.0f, 1.0f / 256.0f, 1.0f / 32.0f },
    { -1.0f, 32.0f, 1e-30f, 0.25f },
    { (float)CX_EFB_W, (float)CX_EFB_H, 1.0f / 1048576.0f, 0.0f },
    { 0.0f, 1e-30f, 128.0f, 0.0f }
};
Src zero(void) { return rep(C(VPC_LITERAL), 0); }
Src one(void) { return rep(C(VPC_LITERAL), 1); }
Src half(void) { return rep(C(VPC_LITERAL), 2); }
Src n255(void) { return rep(C(VPC_LITERAL), 3); }
Src lit1(u32 k) { return rep(C(VPC_LITERAL + 1), k); }
Src lit2(u32 k) { return rep(C(VPC_LITERAL + 2), k); }

Dst T(u32 i, u32 mask) { Dst d = { 0, (u8)mask, (u8)i }; return d; }
Dst O(u32 i, u32 mask) { Dst d = { 1, (u8)mask, (u8)i }; return d; }
Dst A(u32 i, u32 mask) { Dst d = { 2, (u8)mask, (u8)i }; return d; }

u32 temp(void)
{
    u32 i;
    for (i = 0; i < 48; i++)
        if (!((a.busy >> i) & 1))
        {
            a.busy |= 1ull << i;
            if (i + 1 > a.top) a.top = i + 1;
            return i;
        }
    a.bad = 1;
    return 0;
}
void drop(u32 i) { a.busy &= ~(1ull << i); }

void begin(u32 *code)
{
    memset(&a, 0, sizeof(a));
    a.code = code;
}

u32 *next(void)
{
    static u32 spare[4];
    u32 *h;
    if (a.n >= PS3_VP_MAX_INSTRUCTIONS)
    {
        a.bad = 1;
        return spare;
    }
    h = a.code + 4 * a.n++;
    h[0] = 0x3Fu << 15 | 7u << 10 | 1u << 6 | 2u << 4 | 3u << 2; /* no vector target, always, .xyzw */
    h[1] = 0;
    h[2] = 0;
    h[3] = 0x3Fu << 7 | 0x1Fu << 2; /* no scalar target, no output */
    return h;
}

/* An instruction may read one constant and one attribute */
void operand(u32 *h, u32 slot, const Src &s, int *constant, int *input)
{
    u32 v = 0, k;
    if (s.type == T_TEMP) v = 1u | (u32)s.index << 2;
    else if (s.type == T_CONST)
    {
        v = 3u;
        if (*constant >= 0 && *constant != (int)(s.index | (u32)s.addr << 16)) a.bad = 1;
        *constant = (int)(s.index | (u32)s.addr << 16);
        h[1] |= (u32)s.index << 12 & 0x3FF000u;
        if (s.addr)
        {
            h[3] |= 2u;
            if (s.addr > 4) h[0] |= 1u << 24;
            h[0] |= (s.addr - 1u) & 3u;
        }
    }
    else
    {
        v = 2u;
        if (s.type == T_INPUT)
        {
            if (*input >= 0 && *input != (int)s.index) a.bad = 1;
            *input = (int)s.index;
            h[1] |= (u32)s.index << 8;
            a.inputs |= 1u << s.index;
        }
    }
    for (k = 0; k < 4; k++) v |= (u32)s.swz[k] << (14 - 2 * k);
    if (s.neg) v |= 1u << 16;
    if (s.abs) h[0] |= 1u << (21 + slot);
    if (slot == 0)
    {
        h[1] |= v >> 9 & 0xFFu;
        h[2] |= (v & 0x1FFu) << 23;
    }
    else if (slot == 1) h[2] |= v << 6;
    else
    {
        h[2] |= v >> 11 & 0x3Fu;
        h[3] |= (v & 0x7FFu) << 21;
    }
}

void output_used(const Dst &d)
{
    if (d.index == OUT_COL0 || d.index == OUT_COL0 + 1) a.outputs |= 5u << (d.index - OUT_COL0);
    else if (d.index == OUT_CLIP) a.outputs |= PS3_VP_CLIP;
    else if (d.index >= OUT_TC0) a.outputs |= 0x4000u << (d.index - OUT_TC0);
}

void vec(u32 op, const Dst &d, const Src &s0, const Src &s1 = none(), const Src &s2 = none())
{
    u32 *h = next(), k;
    int c = -1, i = -1;
    h[1] |= op << 22;
    if (d.kind == 1)
    {
        h[0] |= 1u << 30;
        h[3] = (h[3] & ~(0x1Fu << 2)) | (u32)d.index << 2;
        output_used(d);
    }
    else h[0] = (h[0] & ~(0x3Fu << 15)) | (u32)d.index << 15;
    for (k = 0; k < 4; k++)
        if (d.mask & (1u << k)) h[3] |= 1u << (16 - k);
    operand(h, 0, s0, &c, &i);
    operand(h, 1, s1, &c, &i);
    operand(h, 2, s2, &c, &i);
}

void add(const Dst &d, const Src &x, const Src &y) { vec(V_ADD, d, x, none(), y); }

void sca(u32 op, const Dst &d, const Src &s)
{
    u32 *h = next(), k;
    int c = -1, i = -1;
    h[1] |= op << 27;
    h[3] = (h[3] & ~(0x3Fu << 7)) | (u32)d.index << 7;
    for (k = 0; k < 4; k++)
        if (d.mask & (1u << k)) h[3] |= 1u << (20 - k);
    operand(h, 0, none(), &c, &i);
    operand(h, 1, none(), &c, &i);
    operand(h, 2, s, &c, &i);
}

int finish(Ps3VpProgram *out)
{
    if (a.bad || !a.n) return 1;
    a.code[4 * a.n - 1] |= 1u;
    out->instructions = a.n;
    out->registers = a.top;
    out->inputs = a.inputs;
    out->outputs = a.outputs;
    return 0;
}

/* r.xyz /= length(r.xyz), a zero vector stays zero */
void normalize(u32 r, u32 t)
{
    vec(V_DP3, T(t, M_W), R(r), R(r));
    vec(V_MAX, T(t, M_W), R(t), lit2(2));
    sca(S_RSQ, T(t, M_W), rep(R(t), 3));
    vec(V_MUL, T(r, M_XYZ), R(r), rep(R(t), 3));
}

/* Where the elements of the vertex are and which register holds them once they are decoded */
struct Elements
{
    u32 nrm, col[2], tex[8], ia, ib, ex, oth;
};

Elements elements(u32 inputs)
{
    Elements e;
    u32 n = 1, i;
    memset(&e, 0xFF, sizeof(e));
    e.nrm = inputs & CX_VS_NRM ? n++ : NOTHING;
    e.col[0] = inputs & CX_VS_COL0 ? n++ : NOTHING;
    e.col[1] = inputs & CX_VS_COL1 ? n++ : NOTHING;
    for (i = 0; i < 8; i++) e.tex[i] = inputs & (CX_VS_TEX0 << i) ? n++ : NOTHING;
    e.ia = inputs & CX_VS_TEXIDX ? n++ : NOTHING;
    e.ib = inputs & CX_VS_TEXIDX ? n++ : NOTHING;
    e.ex = inputs & (CX_VS_POINT | CX_VS_LINE) ? n++ : NOTHING;
    e.oth = inputs & CX_VS_LINE ? n++ : NOTHING;
    return e;
}

/* Packed numbers arrive as 2^23 + n: (v + add) * mul makes the value of them. dec: the pair of constants to use */
u32 decode(u32 element, u32 dec, u32 mask)
{
    u32 r = temp();
    add(T(r, mask), src(T_INPUT, ps3_vp_attribute(element)), C(CX_VS_DECODE + 2 * dec));
    vec(V_MUL, T(r, mask), R(r), C(CX_VS_DECODE + 2 * dec + 1));
    return r;
}

/* x and y of the eye position to the clip space of the whole EFB, plus w */
void project_xyw(const CxGxVsKey *k, u32 p, u32 c)
{
    if (k->projOrtho)
    {
        vec(V_MAD, T(c, M_XY), R(p), swz(C(164), 0, 2, 0, 0), swz(C(164), 1, 3, 0, 0));
        vec(V_MOV, T(c, M_W), one());
    }
    else
    {
        vec(V_MUL, T(c, M_XY), swz(R(p), 2, 2, 2, 2), swz(C(164), 1, 3, 0, 0));
        vec(V_MAD, T(c, M_XY), R(p), swz(C(164), 0, 2, 0, 0), R(c));
        vec(V_MOV, T(c, M_W), neg(rep(R(p), 2)));
    }
}

/* z that misses the near plane by no more than rounding is put on it, or flat pictures right on the plane would vanish */
void near_plane(u32 z, const Src &w, u32 t)
{
    vec(V_MAD, T(t, M_X), w, rep(C(VPC_LITERAL + 3), 2), rep(R(z), 2));
    vec(V_MIN, T(t, M_X), rep(R(t), 0), neg(w));
    vec(V_MAX, T(z, M_Z), R(z), rep(R(t), 0));
}
/*
 * Cuts at the near plane. It takes a clip plane: the RSX either cuts at the near and the far plane or at none of them, and behind
 * the far plane nothing is cut, only the depth stops there
 */
void near_clip(const Src &z, const Src &w) { add(O(OUT_CLIP, M_Y), z, w); }

struct Light
{
    u32 mask, diff, attn, on;
};
Light light_of(u32 ctrl)
{
    Light l;
    l.on = (ctrl >> 1) & 1;
    l.mask = l.on ? ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4) : 0;
    l.diff = (ctrl >> 7) & 3;
    if (l.diff == 3) l.diff = 2;
    l.attn = (ctrl >> 9) & 3;
    if (l.attn != 1 && l.attn != 3) l.attn = 0;
    return l;
}

/*
 * Adds light i to the sums of all channel parts that use it. l: colour 0, alpha 0, colour 1, alpha 1.
 * p: eye position, n: normal, sum[2]: the registers that collect the light.
 */
void add_light(u32 i, const Light *l, u32 want, u32 p, u32 n, const u32 *sum)
{
    u32 base = 96 + 5 * i, dir = temp(), d = temp(), t = temp(), v = temp(), done = 0, c, o;
    int far = 0, angle = 0;
    for (c = 0; c < 4; c++)
        if (((want >> c) & 1) && ((l[c].mask >> i) & 1))
        {
            if (l[c].attn == 3) far = 1;
            if (l[c].diff || l[c].attn == 1) angle = 1;
        }
    /* d.x = distance squared, d.y = distance, d.z = N.L */
    add(T(dir, M_XYZ), C(base + 3), neg(R(p)));
    vec(V_DP3, T(d, M_X), R(dir), R(dir));
    vec(V_MAX, T(t, M_X), rep(R(d), 0), lit2(2));
    sca(S_RSQ, T(t, M_X), rep(R(t), 0));
    vec(V_MUL, T(dir, M_XYZ), R(dir), rep(R(t), 0));
    if (far) vec(V_MUL, T(d, M_Y), rep(R(d), 0), rep(R(t), 0));
    if (angle) vec(V_DP3, T(d, M_Z), R(dir), R(n));
    for (c = 0; c < 4; c++)
    {
        u32 att = l[c].attn, diff = l[c].diff, parts[2] = { 0, 0 };
        if (!((want >> c) & 1) || !((l[c].mask >> i) & 1) || ((done >> c) & 1)) continue;
        for (o = c; o < 4; o++)
            if (((want >> o) & 1) && ((l[o].mask >> i) & 1) && l[o].attn == att && l[o].diff == diff)
            {
                done |= 1u << o;
                parts[o >> 1] |= o & 1 ? M_W : M_XYZ;
            }
        if (att)
        {
            u32 k = base + 2;
            /* v.x = cosine of the angle, t.x = a0 + a1 x + a2 x^2 for it, t.y = the same with the other factors for the distance */
            if (att == 3)
            {
                vec(V_DP3, T(v, M_X), R(dir), C(base + 4));
                vec(V_MAX, T(v, M_X), R(v), zero());
            }
            else
            {
                vec(V_DP3, T(v, M_X), R(n), C(base + 4));
                /* turned away from the light, either way: no highlight */
                vec(V_MIN, T(t, M_X), rep(R(v), 0), rep(R(d), 2));
                vec(V_SGE, T(t, M_X), rep(R(t), 0), zero());
                vec(V_MUL, T(v, M_X), R(v), rep(R(t), 0));
            }
            vec(V_MAD, T(t, M_X), rep(R(v), 0), rep(C(base + 1), 2), rep(C(base + 1), 1));
            vec(V_MAD, T(t, M_X), rep(R(t), 0), rep(R(v), 0), rep(C(base + 1), 0));
            if (att == 3)
            {
                vec(V_MAD, T(t, M_Y), rep(R(d), 0), rep(C(k), 2), rep(C(k), 0));
                vec(V_MAD, T(t, M_Y), rep(R(d), 1), rep(C(k), 1), rep(R(t), 1));
            }
            else
            {
                Src f = C(k);
                u32 kd = NOTHING;
                if (diff)
                {
                    u32 len = temp();
                    kd = temp();
                    vec(V_MOV, T(kd, M_XYZ), C(k));
                    normalize(kd, len);
                    drop(len);
                    f = R(kd);
                }
                vec(V_MAD, T(t, M_Y), rep(R(v), 0), rep(f, 2), rep(f, 1));
                vec(V_MAD, T(t, M_Y), rep(R(t), 1), rep(R(v), 0), rep(f, 0));
                if (kd != NOTHING) drop(kd);
            }
            /* t.x / t.y: below zero is dark, and a divisor of zero gives full light if there is any */
            vec(V_MAX, T(t, M_X | M_W), rep(R(t), 0), swz(C(VPC_LITERAL + 4), 0, 0, 0, 1));
            vec(V_SEQ, T(t, M_Z), rep(R(t), 1), zero());
            vec(V_MAD, T(t, M_Y), rep(R(t), 2), rep(R(t), 3), rep(R(t), 1));
            sca(S_RCP, T(t, M_Y), rep(R(t), 1));
            vec(V_MUL, T(t, M_X), R(t), rep(R(t), 1));
            if (diff == 1) vec(V_MUL, T(t, M_X), R(t), rep(R(d), 2));
            else if (diff == 2)
            {
                vec(V_MAX, T(t, M_Y), rep(R(d), 2), zero());
                vec(V_MUL, T(t, M_X), R(t), rep(R(t), 1));
            }
        }
        else if (diff == 0) vec(V_MOV, T(t, M_X), one());
        else if (diff == 1) vec(V_MOV, T(t, M_X), rep(R(d), 2));
        else vec(V_MAX, T(t, M_X), rep(R(d), 2), zero());
        vec(V_MUL, T(v, M_ALL), C(base), rep(R(t), 0));
        /* rounded away from zero, as the lights of the GX add whole numbers */
        if (diff == 1)
        {
            u32 sg = temp();
            vec(V_SSG, T(sg, M_ALL), R(v));
            vec(V_MAD, T(v, M_ALL), mag(R(v)), n255(), half());
            vec(V_FLR, T(v, M_ALL), R(v));
            for (o = 0; o < 2; o++)
                if (parts[o]) vec(V_MAD, T(sum[o], parts[o]), R(v), R(sg), R(sum[o]));
            drop(sg);
            continue;
        }
        vec(V_MAD, T(v, M_ALL), R(v), n255(), half());
        vec(V_FLR, T(v, M_ALL), R(v));
        for (o = 0; o < 2; o++)
            if (parts[o]) add(T(sum[o], parts[o]), R(sum[o]), R(v));
    }
    drop(v);
    drop(t);
    drop(d);
    drop(dir);
}

} /* namespace */

u32 ps3_vp_attribute(u32 element)
{
    static const u8 order[16] = { 0, 1, 2, 3, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15, 6, 7 };
    return order[element & 15];
}

const float *ps3_vp_literals(void) { return s_literal[0]; }

namespace
{

int build(const CxGxVsKey *key, u32 texcoords, u32 colours, u32 lights, Ps3VpProgram *out)
{
    Elements e = elements(key->inputs);
    Light l[4];
    u32 ntg = key->numTexGen > 8 ? 8 : key->numTexGen, tgNeed = texcoords & ((1u << ntg) - 1), need = 0, i, k;
    u32 pos, p, n = NOTHING, clip, nrm = NOTHING, vc[2] = { NOTHING, NOTHING }, res[2] = { NOTHING, NOTHING }, sum[2] = { NOTHING, NOTHING }, tc[8];
    int needNormal = 0;
    begin(out->code);
    /* texture coordinates that are copies need their source as well */
    for (i = ntg; i-- > 0;)
    {
        u32 info = key->texInfo[i], type = (info >> 4) & 7;
        if (!((tgNeed >> i) & 1)) continue;
        if (type == 1 && ((info >> 12) & 7) < i) tgNeed |= 1u << ((info >> 12) & 7);
        if (type == 2 || type == 3) need |= 1u;
    }
    need |= colours & 3;
    for (i = 0; i < 4; i++)
    {
        l[i] = light_of(i & 1 ? key->alpha[i >> 1] : key->color[i >> 1]);
        if (!((need >> (i >> 1)) & 1)) l[i].on = l[i].mask = 0;
        l[i].mask &= (1u << lights) - 1;
        if (l[i].mask && (l[i].diff || l[i].attn == 1)) needNormal = 1;
    }
    /* position */
    pos = decode(0, 0, M_ALL);
    vec(V_ARL, A(0, M_X), key->pnIdx ? rep(R(pos), 3) : rep(C(168), 0));
    p = temp();
    for (k = 0; k < 3; k++) vec(V_DPH, T(p, 1u << k), R(pos), at(C(k), 1));
    clip = temp();
    project_xyw(key, p, clip);
    vec(V_MAD, T(clip, M_Z), rep(R(p), 2), rep(C(165), 0), rep(C(165), 1));
    {
        u32 t = temp();
        near_plane(clip, rep(R(clip), 3), t);
        drop(t);
    }
    {
        /* c.x * scale + c.w * offset */
        u32 o = temp();
        vec(V_MUL, T(o, M_XY), rep(R(clip), 3), swz(C(166), 1, 3, 0, 0));
        vec(V_MAD, T(o, M_XY), R(clip), swz(C(166), 0, 2, 0, 0), R(o));
        if (key->inputs & (CX_VS_POINT | CX_VS_LINE))
        {
            u32 ok = temp(), ex = NOTHING, off = temp(), t = temp();
            /* o = screen position, z and w = 1 / w */
            vec(V_SGT, T(ok, M_X), rep(R(clip), 3), zero());
            vec(V_MAX, T(t, M_X), rep(R(clip), 3), lit2(2));
            sca(S_RCP, T(t, M_X), rep(R(t), 0));
            vec(V_MUL, T(o, M_XY), R(o), rep(R(t), 0));
            vec(V_MUL, T(o, M_Z), rep(R(clip), 2), rep(R(t), 0));
            ex = temp();
            vec(V_MOV, T(ex, M_ALL), src(T_INPUT, ps3_vp_attribute(e.ex)));
            if (key->inputs & CX_VS_POINT) vec(V_MUL, T(off, M_XY), R(ex), C(171));
            else
            {
                u32 od = decode(e.oth, 0, M_ALL), p2 = temp(), c2 = temp(), b = temp();
                if (key->pnIdx) vec(V_ARL, A(0, M_Z), rep(R(od), 3));
                for (k = 0; k < 3; k++) vec(V_DPH, T(p2, 1u << k), R(od), at(C(k), key->pnIdx ? 3 : 1));
                project_xyw(key, p2, c2);
                vec(V_SGT, T(t, M_X), rep(R(c2), 3), zero());
                vec(V_MUL, T(ok, M_X), R(ok), rep(R(t), 0));
                vec(V_MUL, T(b, M_XY), rep(R(c2), 3), swz(C(166), 1, 3, 0, 0));
                vec(V_MAD, T(b, M_XY), R(c2), swz(C(166), 0, 2, 0, 0), R(b));
                vec(V_MAX, T(t, M_X), rep(R(c2), 3), lit2(2));
                sca(S_RCP, T(t, M_X), rep(R(t), 0));
                vec(V_MUL, T(b, M_XY), R(b), rep(R(t), 0));
                add(T(b, M_XY), R(b), neg(R(o)));
                vec(V_MUL, T(b, M_XY), R(b), C(VPC_LITERAL + 3));
                /* a flat line grows up and down, a steep one to the sides */
                vec(V_SGE, T(t, M_Y), rep(mag(R(b)), 0), rep(mag(R(b)), 1));
                add(T(t, M_X), rep(R(t), 1), neg(one()));
                vec(V_MUL, T(off, M_XY), R(t), rep(R(ex), 0));
                vec(V_MUL, T(off, M_XY), R(off), C(171));
                drop(b);
                drop(c2);
                drop(p2);
                drop(od);
            }
            add(T(o, M_XY), R(o), R(off));
            vec(V_MUL, T(o, M_XYZ), R(o), rep(R(ok), 0));
            vec(V_MOV, T(o, M_W), one());
            near_clip(rep(R(o), 2), one());
            vec(V_MIN, T(o, M_Z), R(o), one()); /* as below: w is 1 here */
            vec(V_MOV, O(OUT_POS, M_ALL), R(o));
            drop(ex);
            drop(t);
            drop(off);
            drop(ok);
        }
        else
        {
            vec(V_MOV, O(OUT_POS, M_XY), R(o));
            near_clip(rep(R(clip), 2), rep(R(clip), 3));
            /* z / w up to 1 is behind the far plane already. Behind the eye z has to stay, the RSX cuts there */
            vec(V_MIN, O(OUT_POS, M_Z), rep(R(clip), 2), rep(mag(R(clip)), 3));
            vec(V_MOV, O(OUT_POS, M_W), rep(R(clip), 3));
        }
        drop(o);
    }
    drop(clip);
    for (i = 0; i < ntg; i++)
        if (((tgNeed >> i) & 1) && ((key->texInfo[i] >> 4) & 7) != 1 && ((key->texInfo[i] >> 7) & 31) == 1 && e.nrm != NOTHING && nrm == NOTHING)
            nrm = decode(e.nrm, 1, M_XYZ);
    if (needNormal)
    {
        n = temp();
        if (e.nrm != NOTHING)
        {
            u32 t = temp();
            if (nrm == NOTHING) nrm = decode(e.nrm, 1, M_XYZ);
            /* the normal matrices are counted modulo 32 */
            vec(V_MOV, T(t, M_X), key->pnIdx ? rep(R(pos), 3) : rep(C(168), 0));
            vec(V_MUL, T(t, M_X), R(t), lit1(3));
            vec(V_FRC, T(t, M_X), R(t));
            vec(V_MAD, T(t, M_X), R(t), lit2(1), lit2(3));
            vec(V_ARL, A(0, M_Y), rep(R(t), 0));
            for (k = 0; k < 3; k++) vec(V_DP3, T(n, 1u << k), at(C(64 + k), 2), R(nrm));
            normalize(n, t);
            drop(t);
        }
        else vec(V_MOV, T(n, M_XYZ), swz(C(VPC_LITERAL), 0, 0, 1, 1));
    }
    /* colours */
    for (i = 0; i < 2; i++)
    {
        u32 element = i && e.col[1] != NOTHING ? 1 : 0, uses = (key->color[i] | key->alpha[i]) & 0x41;
        if (!((need >> i) & 1) || !(uses & (1u | (l[2 * i].on || l[2 * i + 1].on ? 0x40u : 0u)))) continue;
        if (i && !element && vc[0] != NOTHING) vc[1] = vc[0];
        else if (e.col[element] != NOTHING) vc[i] = decode(e.col[element], e.col[element], M_ALL);
        else
        {
            vc[i] = temp();
            vec(V_MOV, T(vc[i], M_ALL), one());
        }
    }
    for (i = 0; i < 2; i++)
    {
        if (!((need >> i) & 1)) continue;
        res[i] = temp();
        for (k = 0; k < 2; k++)
        {
            u32 ctrl = k ? key->alpha[i] : key->color[i], mask = k ? M_W : M_XYZ;
            vec(V_MOV, T(res[i], mask), ctrl & 1 ? R(vc[i]) : C(160 + i));
            if (!l[2 * i + k].on) continue;
            if (sum[i] == NOTHING) sum[i] = temp();
            vec(V_MOV, T(sum[i], mask), ctrl & 0x40 ? R(vc[i]) : C(162 + i));
        }
        if (sum[i] != NOTHING)
        {
            u32 mask = (l[2 * i].on ? M_XYZ : 0) | (l[2 * i + 1].on ? M_W : 0);
            vec(V_MAD, T(sum[i], mask), R(sum[i]), n255(), half());
            vec(V_FLR, T(sum[i], mask), R(sum[i]));
        }
    }
    if (vc[0] != NOTHING) drop(vc[0]);
    if (vc[1] != NOTHING) drop(vc[1]);
    for (i = 0; i < 8; i++)
    {
        u32 want = 0;
        for (k = 0; k < 4; k++)
            if ((l[k].mask >> i) & 1) want |= 1u << k;
        if (want)
        {
            if (n == NOTHING)
            {
                n = temp();
                vec(V_MOV, T(n, M_XYZ), swz(C(VPC_LITERAL), 0, 0, 1, 1));
            }
            add_light(i, l, want, p, n, sum);
        }
    }
    if (n != NOTHING) drop(n);
    for (i = 0; i < 2; i++)
    {
        if (!((need >> i) & 1)) continue;
        if (sum[i] != NOTHING)
        {
            u32 mask = (l[2 * i].on ? M_XYZ : 0) | (l[2 * i + 1].on ? M_W : 0), t = temp();
            vec(V_MAX, T(sum[i], mask), R(sum[i]), zero());
            vec(V_MIN, T(sum[i], mask), R(sum[i]), n255());
            /* the light runs from 0 to 256 */
            vec(V_SGE, T(t, mask), R(sum[i]), rep(C(VPC_LITERAL + 4), 2));
            add(T(sum[i], mask), R(sum[i]), R(t));
            vec(V_MAD, T(t, mask), R(res[i]), n255(), half());
            vec(V_FLR, T(t, mask), R(t));
            vec(V_MUL, T(t, mask), R(t), R(sum[i]));
            vec(V_MUL, T(t, mask), R(t), lit1(2));
            vec(V_FLR, T(t, mask), R(t));
            vec(V_MUL, T(res[i], mask), R(t), lit1(0));
            drop(t);
            drop(sum[i]);
        }
        if ((colours >> i) & 1) vec(V_MOV, O(OUT_COL0 + i, M_ALL), R(res[i]));
    }
    drop(p);
    /* texture coordinates */
    for (i = 0; i < 8; i++) tc[i] = NOTHING;
    {
        u32 uv[8], loaded = 0;
        for (i = 0; i < 8; i++) uv[i] = NOTHING;
        for (i = 0; i < ntg; i++)
        {
            u32 info = key->texInfo[i], type = (info >> 4) & 7, row = (info >> 7) & 31, projected = (info >> 1) & 1, s, t, fresh = NOTHING, adr;
            Src in;
            if (!((tgNeed >> i) & 1)) continue;
            t = tc[i] = temp();
            if (type == 2 || type == 3)
            {
                vec(V_MOV, T(t, M_XY), R(res[0]));
                vec(V_MOV, T(t, M_Z), one());
                continue;
            }
            if (type == 1)
            {
                u32 from = (info >> 12) & 7;
                if (from < i) vec(V_MOV, T(t, M_XYZ), R(tc[from]));
                else vec(V_MOV, T(t, M_XYZ), swz(C(VPC_LITERAL), 0, 0, 1, 1));
                continue;
            }
            /* the source as (x, y, z, 1) */
            if (row == 0 || (row == 1 && nrm != NOTHING))
            {
                s = row ? nrm : pos;
                fresh = temp();
                vec(V_MOV, T(fresh, M_XYZ), R(s));
                vec(V_MOV, T(fresh, (info >> 2) & 1 ? M_W : M_ZW), one());
                in = R(fresh);
            }
            else if (row >= 5 && row <= 12 && e.tex[row - 5] != NOTHING)
            {
                u32 u = row - 5;
                if (uv[u] == NOTHING)
                {
                    uv[u] = decode(e.tex[u], e.tex[u], M_XY);
                    vec(V_MOV, T(uv[u], M_ZW), one());
                }
                in = R(uv[u]);
            }
            else
            {
                fresh = temp();
                vec(V_MOV, T(fresh, M_ALL), swz(C(VPC_LITERAL), 0, 0, 1, 1));
                in = R(fresh);
            }
            if (loaded != 1 + i / 4)
            {
                loaded = 1 + i / 4;
                if (e.ia != NOTHING)
                {
                    u32 r = decode(i < 4 ? e.ia : e.ib, i < 4 ? e.ia : e.ib, M_ALL);
                    vec(V_ARL, A(1, M_ALL), R(r));
                    drop(r);
                }
                else
                {
                    /* c168 = position, 0, 1, 2; c169 = 3, 4, 5, 6; c170 = 7 */
                    u32 r = temp();
                    if (i < 4)
                    {
                        vec(V_MOV, T(r, M_XYZ), swz(C(168), 1, 2, 3, 3));
                        vec(V_MOV, T(r, M_W), rep(C(169), 0));
                    }
                    else
                    {
                        vec(V_MOV, T(r, M_XYZ), swz(C(169), 1, 2, 3, 3));
                        vec(V_MOV, T(r, M_W), rep(C(170), 0));
                    }
                    vec(V_ARL, A(1, M_ALL), R(r));
                    drop(r);
                }
            }
            adr = 5 + (i & 3);
            vec(V_DP4, T(t, M_X), at(C(0), adr), in);
            vec(V_DP4, T(t, M_Y), at(C(1), adr), in);
            if (projected) vec(V_DP4, T(t, M_Z), at(C(2), adr), in);
            else vec(V_MOV, T(t, M_Z), one());
            if (fresh != NOTHING) drop(fresh);
            if (key->dualTex)
            {
                u32 q = temp();
                if ((key->postNormalize >> i) & 1) normalize(t, q);
                vec(V_MOV, T(q, M_XYZ), R(t));
                for (k = 0; k < 3; k++) vec(V_DPH, T(t, 1u << k), R(q), C(136 + 3 * i + k));
                drop(q);
            }
            if (projected || key->dualTex)
            {
                /* q of zero: half of s and t, between -1 and 1 */
                u32 h = temp();
                vec(V_MUL, T(h, M_XY), R(t), half());
                vec(V_MAX, T(h, M_XY), R(h), lit2(0));
                vec(V_MIN, T(h, M_XY), R(h), one());
                vec(V_SEQ, T(h, M_Z), rep(R(t), 2), zero());
                add(T(h, M_XY), R(h), neg(R(t)));
                vec(V_MAD, T(t, M_XY), R(h), rep(R(h), 2), R(t));
                drop(h);
            }
        }
        for (i = 0; i < ntg; i++)
            if ((texcoords >> i) & 1) vec(V_MOV, O(OUT_TC0 + i, M_XYZ), R(tc[i]));
    }
    return finish(out);
}

} /* namespace */

int ps3_vp_gx(const CxGxVsKey *key, u32 texcoords, u32 colours, Ps3VpProgram *out)
{
    u32 lights;
    if (key->inputs & (CX_VS_MIXED | CX_VS_MERGE)) return 1;
    /* a program that gets too long for the RSX loses its last lights instead of drawing nothing */
    for (lights = 8;; lights--)
    {
        out->lights = lights;
        if (!build(key, texcoords, colours, lights, out)) return 0;
        if (!lights) return 1;
    }
}

int ps3_vp_pass(u32 texcoords, u32 colours, Ps3VpProgram *out)
{
    u32 i, z, t;
    begin(out->code);
    z = temp();
    t = temp();
    /* pos.z is z + w, limited to w at every vertex. That limit is wrong for the pixels between them; the depth has none */
    vec(V_MOV, T(z, M_ALL), src(T_INPUT, 0));
    add(T(z, M_Z), R(z), neg(rep(R(z), 3)));
    vec(V_MUL, T(z, M_Z), R(z), C(VPC_PASS));
    vec(V_MAD, T(z, M_Z), rep(R(z), 3), rep(C(VPC_PASS), 1), rep(R(z), 2));
    vec(V_MAD, T(z, M_Z), rep(src(T_INPUT, 1), 0), rep(C(VPC_PASS), 0), rep(R(z), 2));
    near_plane(z, rep(R(z), 3), t);
    near_clip(rep(R(z), 2), rep(R(z), 3));
    vec(V_MOV, O(OUT_POS, M_XYW), R(z));
    vec(V_MIN, O(OUT_POS, M_Z), rep(R(z), 2), rep(mag(R(z)), 3));
    for (i = 0; i < 2; i++)
        if ((colours >> i) & 1) vec(V_MOV, O(OUT_COL0 + i, M_ALL), src(T_INPUT, 3 + i));
    for (i = 0; i < 8; i++)
        if ((texcoords >> i) & 1) vec(V_MOV, O(OUT_TC0 + i, M_XYZ), src(T_INPUT, 8 + i));
    return finish(out);
}

int ps3_vp_flat(Ps3VpProgram *out)
{
    begin(out->code);
    vec(V_MOV, O(OUT_COL0, M_ALL), src(T_INPUT, 3));
    vec(V_MOV, O(OUT_TC0, M_ALL), src(T_INPUT, 8));
    vec(V_MOV, O(OUT_POS, M_ALL), src(T_INPUT, 0));
    return finish(out);
}
