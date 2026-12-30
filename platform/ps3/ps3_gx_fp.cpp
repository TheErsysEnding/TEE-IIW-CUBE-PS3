// HarissaCube PS3 Port - GX pixel pipeline as RSX fragment programs
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_gx_fp.h"

#include <math.h>
#include <string.h>

/*
 * There is no shader compiler on the console, so the programs are put together here, directly as microcode of the RSX.
 *
 * All colour maths runs on whole numbers (0..255, TEV registers -1024..1023) kept in 32-bit floats, exactly as the GX
 * hardware does it; cx_gx_draw.cpp (shade) is the reference. Every value is written once. After that, steps for colour and
 * alpha that do the same are joined, steps nobody reads are dropped, and the registers are handed out.
 */

namespace
{

enum
{
    OP_MOV = 0x01, OP_MUL, OP_ADD, OP_MAD, OP_DP3, OP_DP4, OP_DST, OP_MIN, OP_MAX, OP_SLT, OP_SGE, OP_SLE, OP_SGT, OP_SNE, OP_SEQ,
    OP_FRC = 0x10, OP_FLR, OP_KIL, OP_TEX = 0x17, OP_RCP = 0x1A, OP_EX2 = 0x1C, OP_LG2, OP_DIV = 0x3A
};
enum { IN_WPOS = 0, IN_COL0 = 1, IN_TC0 = 4 };
enum { CC_EQ = 2, CC_NE = 5, CC_TR = 7 };
enum { M_X = 1, M_XY = 3, M_Z = 4, M_XYZ = 7, M_W = 8, M_ALL = 15 };
enum { K_NONE, K_TEMP, K_INPUT, K_CONST };
enum { MAX_INS = 1400, MAX_SIDE = 96, MAX_SCAL = 1400, MAX_REG = 48, NOREG = 0xFFFF };

struct Scal
{
    s32 dyn; /* -1: just the number in add */
    float mul, add;
};

struct Val
{
    u8 kind, neg;
    u16 reg;
    u16 c[4]; /* component of the register, or number of the constant */
};

struct Ins
{
    u8 op, mask, sat, setcc, cond, condc, unit, n;
    u16 dst;
    Val s[3];
};

struct List
{
    Ins *p;
    u32 n, cap;
};

struct Arg
{
    Val v;
    s32 lo, hi;
};

struct Gen
{
    Ins ins[MAX_INS], side[2][MAX_SIDE];
    List all, grp[2], *cur;
    Scal scal[MAX_SCAL];
    u32 nScal, nReg;
    int fail;

    const CxGxPipe *p;
    u32 proj, unit, ntg;
    Arg col[4], alp[4];
    Val ras[2], crd[8], ind[4];
    u8 rasOk[2], crdOk[8], indOk[4];
};

Gen g;

/* ---- values ---- */

u16 scal(s32 dyn, float mul, float add)
{
    u32 i;
    if (dyn < 0) mul = 0.0f;
    for (i = 0; i < g.nScal; i++)
        if (g.scal[i].dyn == dyn && g.scal[i].mul == mul && g.scal[i].add == add) return (u16)i;
    if (g.nScal == MAX_SCAL)
    {
        g.fail = 1;
        return 0;
    }
    g.scal[g.nScal].dyn = dyn;
    g.scal[g.nScal].mul = mul;
    g.scal[g.nScal].add = add;
    return (u16)g.nScal++;
}

Val val(u8 kind, u16 reg, u16 x, u16 y, u16 z, u16 w)
{
    Val v;
    v.kind = kind;
    v.neg = 0;
    v.reg = reg;
    v.c[0] = x;
    v.c[1] = y;
    v.c[2] = z;
    v.c[3] = w;
    return v;
}

Val none(void) { return val(K_NONE, 0, 0, 0, 0, 0); }
Val temp(u16 reg) { return val(K_TEMP, reg, 0, 1, 2, 3); }
Val input(u16 reg) { return val(K_INPUT, reg, 0, 1, 2, 3); }

Val lit4(float x, float y, float z, float w)
{
    return val(K_CONST, 0, scal(-1, 0, x), scal(-1, 0, y), scal(-1, 0, z), scal(-1, 0, w));
}
Val lit(float x) { return lit4(x, x, x, x); }

Val dyn4(u32 x, u32 y, u32 z, u32 w)
{
    return val(K_CONST, 0, scal((s32)x, 1, 0), scal((s32)y, 1, 0), scal((s32)z, 1, 0), scal((s32)w, 1, 0));
}
Val dyn1(u32 x) { return dyn4(x, x, x, x); }

Val swz(const Val &v, u32 x, u32 y, u32 z, u32 w)
{
    Val r = v;
    r.c[0] = v.c[x];
    r.c[1] = v.c[y];
    r.c[2] = v.c[z];
    r.c[3] = v.c[w];
    return r;
}
Val rep(const Val &v, u32 k) { return swz(v, k, k, k, k); }

/* constant * mul + add, worked out when the program is filled in */
Val fold(const Val &v, float mul, const float *add)
{
    Val r = v;
    u32 k;
    for (k = 0; k < 4; k++)
    {
        const Scal s = g.scal[v.c[k]];
        r.c[k] = scal(s.dyn, s.mul * mul, s.add * mul + add[k]);
    }
    return r;
}
Val fold1(const Val &v, float mul, float add)
{
    float a[4] = { add, add, add, add };
    return fold(v, mul, a);
}

Val neg(const Val &v)
{
    Val r = v;
    if (v.kind == K_CONST) return fold1(v, -1.0f, 0.0f);
    r.neg ^= 1;
    return r;
}

int is_lit(const Val &v, u32 mask)
{
    u32 k;
    if (v.kind != K_CONST) return 0;
    for (k = 0; k < 4; k++)
        if ((mask & (1u << k)) && g.scal[v.c[k]].dyn >= 0) return 0;
    return 1;
}

int is_num(const Val &v, u32 mask, float num)
{
    u32 k;
    if (!is_lit(v, mask)) return 0;
    for (k = 0; k < 4; k++)
        if ((mask & (1u << k)) && g.scal[v.c[k]].add != num) return 0;
    return 1;
}

int same(const Val &a, const Val &b, u32 mask)
{
    u32 k;
    if (a.kind != b.kind || a.neg != b.neg || (a.kind != K_CONST && a.reg != b.reg)) return 0;
    for (k = 0; k < 4; k++)
        if ((mask & (1u << k)) && a.c[k] != b.c[k]) return 0;
    return 1;
}

/* ---- instructions ---- */

/* which components of a source an instruction looks at */
u32 reads(u32 op, u32 src, u32 mask)
{
    switch (op)
    {
    case OP_DP3: return M_XYZ;
    case OP_DP4: return M_ALL;
    case OP_RCP: case OP_EX2: case OP_LG2: return M_X;
    case OP_DIV: return src ? M_X : mask;
    case OP_TEX: return M_XY;
    default: return mask;
    }
}

u32 constants(const Ins *in, u16 *id)
{
    u32 n = 0, i, k, m;
    for (i = 0; i < in->n; i++)
    {
        u32 r = reads(in->op, i, in->mask);
        if (in->s[i].kind != K_CONST) continue;
        for (k = 0; k < 4; k++)
        {
            if (!(r & (1u << k))) continue;
            for (m = 0; m < n && id[m] != in->s[i].c[k]; m++) {}
            if (m == n) id[n++] = in->s[i].c[k];
        }
    }
    return n;
}

void push(const Ins &in)
{
    List *l = g.cur;
    if (l->n == l->cap)
    {
        g.fail = 1;
        return;
    }
    l->p[l->n++] = in;
}

Ins make(u8 op, u32 mask, const Val &a, const Val &b, const Val &c)
{
    Ins in;
    memset(&in, 0, sizeof(in));
    in.op = op;
    in.mask = (u8)mask;
    in.cond = CC_TR;
    in.dst = NOREG;
    in.s[0] = a;
    in.s[1] = b;
    in.s[2] = c;
    in.n = c.kind ? 3 : b.kind ? 2 : a.kind ? 1 : 0;
    return in;
}

Val move_out(const Ins &in, u32 i)
{
    Ins mv = make(OP_MOV, reads(in.op, i, in.mask), in.s[i], none(), none());
    mv.dst = (u16)g.nReg++;
    push(mv);
    return temp(mv.dst);
}

/* An instruction can name one input and carry four constants */
void add(Ins in)
{
    u16 id[12];
    u32 i, first = NOREG;
    for (i = 0; i < in.n; i++)
    {
        if (in.s[i].kind != K_INPUT) continue;
        if (first == NOREG) first = in.s[i].reg;
        else if (in.s[i].reg != first) in.s[i] = move_out(in, i);
    }
    if ((in.op == OP_TEX || in.op == OP_DIV) && in.s[0].kind == K_CONST) in.s[0] = move_out(in, 0);
    for (i = in.n; i-- > 0 && constants(&in, id) > 4;)
        if (in.s[i].kind == K_CONST) in.s[i] = move_out(in, i);
    push(in);
}

/* Numbers only: the result is known now */
int known(u8 op, u32 mask, const Val &a, const Val &b, const Val &c, Val *r)
{
    float o[4] = { 0, 0, 0, 0 };
    u32 k;
    if (!is_lit(a, mask) || (b.kind && !is_lit(b, mask)) || (c.kind && !is_lit(c, mask))) return 0;
    for (k = 0; k < 4; k++)
    {
        float x = g.scal[a.c[k]].add, y = b.kind ? g.scal[b.c[k]].add : 0.0f, z = c.kind ? g.scal[c.c[k]].add : 0.0f;
        if (!(mask & (1u << k))) continue;
        switch (op)
        {
        case OP_MOV: o[k] = x; break;
        case OP_MUL: o[k] = x * y; break;
        case OP_ADD: o[k] = x + y; break;
        case OP_MAD: o[k] = x * y + z; break;
        case OP_MIN: o[k] = x < y ? x : y; break;
        case OP_MAX: o[k] = x > y ? x : y; break;
        case OP_SGE: o[k] = x >= y ? 1.0f : 0.0f; break;
        case OP_SGT: o[k] = x > y ? 1.0f : 0.0f; break;
        case OP_SEQ: o[k] = x == y ? 1.0f : 0.0f; break;
        case OP_FLR: o[k] = floorf(x); break;
        default: return 0;
        }
    }
    *r = lit4(o[0], o[1], o[2], o[3]);
    return 1;
}

Val emit(u8 op, u32 mask, const Val &a, const Val &b, const Val &c)
{
    Ins in = make(op, mask, a, b, c);
    Val r;
    if (known(op, mask, a, b, c, &r)) return r;
    in.dst = (u16)g.nReg++;
    add(in);
    return temp(in.dst);
}
Val emit(u8 op, u32 mask, const Val &a, const Val &b) { return emit(op, mask, a, b, none()); }
Val emit(u8 op, u32 mask, const Val &a) { return emit(op, mask, a, none(), none()); }

Val emit_sat(u8 op, u32 mask, const Val &a, const Val &b, const Val &c)
{
    Ins in = make(op, mask, a, b, c);
    in.dst = (u16)g.nReg++;
    in.sat = 1;
    add(in);
    return temp(in.dst);
}

void emit_to(u16 dst, u8 op, u32 mask, const Val &a, const Val &b)
{
    Ins in = make(op, mask, a, b, none());
    in.dst = dst;
    add(in);
}

Val sample(u32 unit, const Val &uv)
{
    Ins in = make(OP_TEX, M_ALL, uv, none(), none());
    in.dst = (u16)g.nReg++;
    in.unit = (u8)unit;
    add(in);
    return temp(in.dst);
}

/* a - b into the condition code, then kill the pixel when the result meets cond */
void kill_if(const Val &a, const Val &b, u32 cond)
{
    Ins in = make(OP_ADD, M_X, a, b, none());
    in.setcc = 1;
    add(in);
    in = make(OP_KIL, 0, none(), none(), none());
    in.cond = (u8)cond;
    add(in);
}

/* v * mul + add, with the cheapest instruction that does it */
Val linear(u32 mask, const Val &v, float mul, const Val &plus)
{
    int zero = is_num(plus, mask, 0.0f);
    if (v.kind == K_CONST && is_lit(plus, mask))
    {
        float a[4];
        u32 k;
        for (k = 0; k < 4; k++) a[k] = g.scal[plus.c[k]].dyn < 0 ? g.scal[plus.c[k]].add : 0.0f;
        return fold(v, mul, a);
    }
    if (mul == 1.0f) return zero ? v : emit(OP_ADD, mask, v, plus);
    if (mul == -1.0f) return zero ? neg(v) : emit(OP_ADD, mask, neg(v), plus);
    if (zero) return emit(OP_MUL, mask, v, lit(mul));
    return emit(OP_MAD, mask, v, lit(mul), plus);
}

Val floor_of(u32 mask, const Val &v) { return emit(OP_FLR, mask, v); }
Val round8(const Val &v) { return floor_of(M_ALL, emit(OP_MAD, M_ALL, v, lit(255.0f), lit(0.5f))); }

/* ---- TEV ---- */

Arg arg(const Val &v, s32 lo, s32 hi)
{
    Arg a;
    a.v = v;
    a.lo = lo;
    a.hi = hi;
    return a;
}
Arg arg_rep(const Arg &a, u32 k) { return arg(rep(a.v, k), a.lo, a.hi); }

/* only numbers and values of one group, as they are */
int plain(const Val &v, s32 group)
{
    u32 k;
    if (v.kind != K_CONST) return 0;
    for (k = 0; k < 4; k++)
    {
        const Scal &s = g.scal[v.c[k]];
        if (s.dyn >= 0 && (s.dyn < group || s.dyn >= group + 16 || s.mul != 1.0f || s.add != 0.0f)) return 0;
    }
    return 1;
}

/* a & 255 */
Arg low8(const Arg &a, u32 mask)
{
    Val t;
    if (a.lo >= 0 && a.hi <= 255) return a;
    if (plain(a.v, FPC_REG)) /* a TEV register nobody has written yet */
    {
        Val r = a.v;
        u32 k;
        for (k = 0; k < 4; k++)
        {
            const Scal s = g.scal[a.v.c[k]];
            r.c[k] = s.dyn < 0 ? scal(-1, 0, (float)((s32)s.add & 255)) : scal(s.dyn - FPC_REG + FPC_REG8, 1, 0);
        }
        return arg(r, 0, 255);
    }
    t = floor_of(mask, emit(OP_MUL, mask, a.v, lit(1.0f / 256.0f)));
    return arg(emit(OP_MAD, mask, t, lit(-256.0f), a.v), 0, 255);
}

/* 0..255 -> 0..256 */
Val factor(const Arg &c, u32 mask)
{
    static const s32 from[3] = { FPC_REG, FPC_REG8, FPC_KONST }, to[3] = { FPC_REGF, FPC_REGF, FPC_KONSTF };
    u32 i, k;
    for (i = 0; i < 3; i++)
    {
        Val r = c.v;
        if (!plain(c.v, from[i])) continue;
        for (k = 0; k < 4; k++)
        {
            const Scal s = g.scal[c.v.c[k]];
            r.c[k] = s.dyn < 0 ? scal(-1, 0, s.add >= 128.0f ? s.add + 1.0f : s.add) : scal(s.dyn - from[i] + to[i], 1, 0);
        }
        return r;
    }
    return emit(OP_ADD, mask, c.v, emit(OP_SGE, mask, c.v, lit(128.0f)));
}

s32 lesser(s32 a, s32 b) { return a < b ? a : b; }
s32 larger(s32 a, s32 b) { return a > b ? a : b; }

Arg limit(u32 mask, const Arg &r, u32 clamp)
{
    s32 lo = clamp ? 0 : -1024, hi = clamp ? 255 : 1023;
    Arg o = r;
    if (r.hi > hi)
    {
        o.v = emit(OP_MIN, mask, o.v, lit((float)hi));
        o.hi = hi;
    }
    if (r.lo < lo)
    {
        o.v = emit(OP_MAX, mask, o.v, lit((float)lo));
        o.lo = lo;
    }
    o.lo = larger(lesser(o.lo, hi), lo);
    o.hi = larger(lesser(o.hi, hi), lo);
    return o;
}

/* (d + bias) +- (a * (256 - c) + b * c) / 256, times 1, 2, 4 or a half */
Arg tev_op(u32 mask, const Arg &a, const Arg &b, const Arg &c, const Arg &d, u32 bias, u32 sub, u32 scale, u32 clamp)
{
    float S = scale == 1 ? 2.0f : scale == 2 ? 4.0f : 1.0f, B = bias == 1 ? 128.0f : bias == 2 ? -128.0f : 0.0f;
    float sign = sub ? -1.0f : 1.0f;
    int halve = scale == 3;
    Arg a8 = low8(a, mask), b8 = low8(b, mask), c8 = low8(c, mask), one, r;
    Val f = factor(c8, mask), dv = d.v, zero = lit(0.0f), x, y, plus;
    int whole = 0;
    s32 tlo, thi, s = (s32)S, bv = (s32)B;
    if (is_num(f, mask, 0.0f) || same(a8.v, b8.v, mask))
    {
        one = a8;
        whole = 1;
    }
    else if (is_num(f, mask, 256.0f))
    {
        one = b8;
        whole = 1;
    }
    if (whole)
    {
        tlo = one.lo;
        thi = one.hi;
    }
    else
    {
        tlo = lesser(a8.lo, b8.lo);
        thi = larger(a8.hi, b8.hi);
    }
    r.lo = (d.lo + bv) * s + (sub ? -thi * s : tlo * s);
    r.hi = (d.hi + bv) * s + (sub ? -tlo * s : thi * s);
    if (whole)
    {
        float K = halve ? B * 0.5f : B * S, M = halve ? 0.5f : S;
        /* a constant joins the other summand */
        if (dv.kind != K_CONST && one.v.kind != K_CONST) x = linear(mask, emit(OP_ADD, mask, dv, sub ? neg(one.v) : one.v), M, lit(K));
        else if (one.v.kind != K_CONST || is_lit(dv, mask)) x = linear(mask, one.v, sign * M, fold1(dv, M, K));
        else x = linear(mask, dv, M, fold1(one.v, sign * M, K));
        r.v = halve ? floor_of(mask, x) : x;
    }
    else
    {
        float k1 = halve ? (sub ? 1.0f / 256.0f : 1.0f / 512.0f) : S / 256.0f, rnd = halve ? 0.0f : (sub ? 127.0f : 128.0f) / 256.0f;
        Val av = a8.v;
        /* the part with a fraction: (b - a) * c */
        if (is_num(a8.v, mask, 0.0f)) x = b8.v;
        else if (is_num(b8.v, mask, 0.0f)) x = neg(a8.v);
        else x = emit(OP_ADD, mask, b8.v, neg(a8.v));
        /* whole numbers can go in or out of the floor() as they like, so constants move into its summand */
        if (halve && sub) plus = zero;
        else plus = lit(rnd + (halve ? B * 0.5f : sign * B * S));
        if (av.kind == K_CONST)
        {
            float m = halve ? (sub ? 1.0f : 0.5f) : S;
            if (!is_num(av, mask, 0.0f))
            {
                float k[4];
                u32 i;
                for (i = 0; i < 4; i++) k[i] = g.scal[plus.c[i]].add;
                plus = fold(av, m, k);
            }
            av = zero;
        }
        if (dv.kind == K_CONST && is_lit(plus, mask) && !(halve && sub))
        {
            float m = halve ? 0.5f : sign * S, k[4];
            u32 i;
            for (i = 0; i < 4; i++) k[i] = g.scal[plus.c[i]].add;
            plus = fold(dv, m, k);
            dv = zero;
        }
        if (f.kind == K_CONST) y = emit(OP_MAD, mask, x, fold1(f, k1, 0.0f), plus);
        else if (x.kind == K_CONST) y = emit(OP_MAD, mask, f, fold1(x, k1, 0.0f), plus);
        else
        {
            y = emit(OP_MUL, mask, x, f);
            y = emit(OP_MAD, mask, y, lit(k1), plus);
        }
        if (!halve || sub) y = floor_of(mask, y);
        /* what is left of d and a */
        if (is_num(dv, mask, 0.0f)) x = is_num(av, mask, 0.0f) ? zero : sub ? neg(av) : av;
        else if (is_num(av, mask, 0.0f)) x = dv;
        else x = emit(OP_ADD, mask, dv, sub ? neg(av) : av);
        if (!halve)
        {
            if (sub) y = neg(y);
            r.v = is_num(x, mask, 0.0f) ? y : linear(mask, x, S, y);
        }
        else if (!sub) r.v = floor_of(mask, is_num(x, mask, 0.0f) ? y : linear(mask, x, 0.5f, y));
        else
        {
            x = is_num(x, mask, 0.0f) ? neg(y) : emit(OP_ADD, mask, x, neg(y));
            r.v = floor_of(mask, linear(mask, x, 0.5f, lit(B * 0.5f)));
        }
    }
    if (halve)
    {
        r.lo = r.lo >> 1;
        r.hi = r.hi >> 1;
    }
    return limit(mask, r, clamp);
}

/* d + (a > b ? c : 0) or d + (a == b ? c : 0) */
Arg tev_compare(u32 mask, const Arg &ca, const Arg &cb, const Arg &a, const Arg &b, const Arg &c, const Arg &d, u32 mode, u32 clamp)
{
    u8 op = (mode & 1) ? OP_SEQ : OP_SGT;
    Arg c8 = low8(c, mask), r;
    Val t;
    if (mode < 2) t = rep(emit(op, M_X, low8(ca, M_X).v, low8(cb, M_X).v), 0);
    else if (mode < 6)
    {
        u32 m = mode < 4 ? M_XY : M_XYZ;
        Val diff = emit(OP_ADD, m, low8(ca, m).v, neg(low8(cb, m).v));
        if (mode < 4) diff = swz(diff, 0, 1, 1, 1);
        t = emit(OP_DP3, M_X, diff, mode < 4 ? lit4(1.0f, 256.0f, 0.0f, 0.0f) : lit4(1.0f, 256.0f, 65536.0f, 0.0f));
        t = rep(emit(op, M_X, rep(t, 0), lit(0.0f)), 0);
    }
    else t = emit(op, mask, low8(a, mask).v, low8(b, mask).v);
    r.lo = d.lo;
    r.hi = d.hi + c8.hi;
    if (is_num(c8.v, mask, 0.0f)) r = d;
    else if (is_num(d.v, mask, 0.0f)) r.v = is_num(c8.v, mask, 1.0f) ? t : emit(OP_MUL, mask, t, c8.v);
    else r.v = emit(OP_MAD, mask, t, c8.v, d.v);
    return limit(mask, r, clamp);
}

/* ---- joining the steps for colour and alpha ---- */

int joinable(u32 op) { return (op >= OP_MOV && op <= OP_MAD) || (op >= OP_MIN && op <= OP_FLR); }

int join(const Ins &x, const Ins &y, Ins *out)
{
    u16 id[12];
    u32 i, k;
    if (x.op != y.op || !joinable(x.op) || x.sat != y.sat || x.setcc || y.setcc || x.cond != CC_TR || y.cond != CC_TR) return 0;
    if (x.n != y.n || (x.mask & y.mask)) return 0;
    *out = x;
    out->mask |= y.mask;
    for (i = 0; i < x.n; i++)
    {
        const Val &a = x.s[i], &b = y.s[i];
        if (a.kind != b.kind || a.neg != b.neg || (a.kind != K_CONST && a.reg != b.reg)) return 0;
        for (k = 0; k < 4; k++)
            if (y.mask & (1u << k)) out->s[i].c[k] = b.c[k];
    }
    return constants(out, id) <= 4;
}

int equal(const Ins &x, const Ins &y)
{
    u32 i;
    if (x.op != y.op || x.sat != y.sat || x.setcc || y.setcc || x.cond != CC_TR || y.cond != CC_TR || x.n != y.n) return 0;
    if (x.unit != y.unit || (y.mask & ~x.mask)) return 0;
    for (i = 0; i < x.n; i++)
        if (!same(x.s[i], y.s[i], reads(x.op, i, y.mask))) return 0;
    return 1;
}

void rename(List *l, u32 from, u16 old, u16 now, Val *res)
{
    u32 i, k;
    for (i = from; i < l->n; i++)
    {
        for (k = 0; k < l->p[i].n; k++)
            if (l->p[i].s[k].kind == K_TEMP && l->p[i].s[k].reg == old) l->p[i].s[k].reg = now;
        if (l->p[i].dst == old) l->p[i].dst = now;
    }
    if (res->kind == K_TEMP && res->reg == old) res->reg = now;
}

/* The two lists do not depend on each other: put them together so that as many steps as possible become one */
void join_groups(Val *alphaResult)
{
    List *c = &g.grp[0], *a = &g.grp[1];
    u32 i = 0, j = 0, t;
    g.cur = &g.all;
    while (j < a->n)
    {
        Ins both;
        int kind = 0;
        for (t = i; t < c->n && !kind; t++)
        {
            Ins turned;
            if (equal(c->p[t], a->p[j])) kind = 1;
            else if (join(c->p[t], a->p[j], &both)) kind = 2;
            else if (a->p[j].op == OP_MUL || a->p[j].op == OP_ADD || a->p[j].op == OP_MAD || a->p[j].op == OP_MIN || a->p[j].op == OP_MAX)
            {
                turned = a->p[j];
                turned.s[0] = a->p[j].s[1];
                turned.s[1] = a->p[j].s[0];
                if (join(c->p[t], turned, &both)) kind = 2;
            }
        }
        if (!kind)
        {
            push(a->p[j++]);
            continue;
        }
        t--;
        while (i < t) push(c->p[i++]);
        if (kind == 1) both = c->p[t];
        push(both);
        rename(a, j + 1, a->p[j].dst, both.dst, alphaResult);
        i = t + 1;
        j++;
    }
    while (i < c->n) push(c->p[i++]);
    c->n = a->n = 0;
}

/* ---- inputs of a stage ---- */

/* s / q, t / q; s, t as they are where q is 0 */
Val coord(u32 n)
{
    Val r;
    Ins in;
    if (n >= g.ntg) return lit(0.0f);
    if (!((g.proj >> n) & 1)) return input((u16)(IN_TC0 + n));
    if (g.crdOk[n]) return g.crd[n];
    in = make(OP_MOV, M_XYZ, input((u16)(IN_TC0 + n)), none(), none());
    in.dst = (u16)g.nReg++;
    in.setcc = 1;
    push(in);
    r = temp(in.dst);
    in = make(OP_DIV, M_XY, r, rep(r, 2), none());
    in.dst = r.reg;
    in.cond = CC_NE;
    in.condc = 2;
    push(in);
    g.crd[n] = r;
    g.crdOk[n] = 1;
    return r;
}

Val dyn2(u32 base) { return dyn4(base, base + 1, base + 1, base + 1); }

/* v - m * floor(v / m) */
Val modulo(u32 mask, const Val &v, float m)
{
    return emit(OP_MUL, mask, emit(OP_FRC, mask, emit(OP_MUL, mask, v, lit(1.0f / m))), lit(m));
}

/* alpha, blue and green of the indirect texture as whole numbers */
Val indirect(u32 i)
{
    const CxGxPipe *p = g.p;
    u32 map = (p->indRef >> (6 * i)) & 7, crd = (p->indRef >> (6 * i + 3)) & 7;
    Val uv = coord(crd);
    if (g.indOk[i]) return g.ind[i];
    if (uv.kind != K_CONST && !((g.unit >> (16 + i)) & 1)) uv = emit(OP_MUL, M_XY, uv, dyn2(FPC_ISTAGE + 2 * i));
    g.ind[i] = swz(round8(sample(map, uv)), 3, 2, 1, 1);
    g.indOk[i] = 1;
    return g.ind[i];
}

Arg raster(u32 ch)
{
    if (!g.rasOk[ch]) g.ras[ch] = round8(input((u16)(IN_COL0 + ch)));
    g.rasOk[ch] = 1;
    return arg(g.ras[ch], 0, 255);
}

const float s_frac[8] = { 255, 223, 191, 159, 128, 96, 64, 32 };

Arg konst_rgb(u32 sel)
{
    if (sel < 8) return arg(lit(s_frac[sel]), (s32)s_frac[sel], (s32)s_frac[sel]);
    if (sel < 12) return arg(lit(0.0f), 0, 0);
    if (sel < 16) return arg(dyn4(FPC_KONST + 4 * (sel - 12), FPC_KONST + 4 * (sel - 12) + 1, FPC_KONST + 4 * (sel - 12) + 2,
                                  FPC_KONST + 4 * (sel - 12) + 2), 0, 255);
    return arg(dyn1(FPC_KONST + 4 * (sel & 3) + ((sel - 16) >> 2)), 0, 255);
}

Arg konst_a(u32 sel)
{
    if (sel < 8) return arg(lit(s_frac[sel]), (s32)s_frac[sel], (s32)s_frac[sel]);
    if (sel < 16) return arg(lit(0.0f), 0, 0);
    return arg(dyn1(FPC_KONST + 4 * (sel & 3) + ((sel - 16) >> 2)), 0, 255);
}

Arg swapped(const Arg &a, u32 table)
{
    const u32 *k = g.p->ksel;
    return arg(swz(a.v, k[2 * table] & 3, (k[2 * table] >> 2) & 3, k[2 * table + 1] & 3, (k[2 * table + 1] >> 2) & 3), a.lo, a.hi);
}

/* ---- from the list of steps to microcode ---- */

u32 halves(u32 v) { return (v >> 16) | (v << 16); }

u32 float_bits(float f)
{
    u32 u;
    memcpy(&u, &f, 4);
    return u;
}

void drop_unused(u16 keep0, u16 keep1)
{
    static u8 live[4096];
    Ins *p = g.all.p;
    u32 i = g.all.n, k, m, n = g.all.n;
    int cc = 0; /* somebody further down looks at the condition code */
    if (g.nReg > sizeof(live))
    {
        g.fail = 1;
        return;
    }
    memset(live, 0, g.nReg);
    if (keep0 != NOREG) live[keep0] = M_ALL;
    if (keep1 != NOREG) live[keep1] = M_ALL;
    while (i-- > 0)
    {
        Ins *in = &p[i];
        if (!cc) in->setcc = 0;
        if (in->op != OP_KIL && !in->setcc)
        {
            if (in->dst != NOREG) in->mask &= live[in->dst];
            if (!in->mask || in->dst == NOREG)
            {
                in->op = 0;
                continue;
            }
        }
        if (in->setcc) cc = 0;
        if (in->cond != CC_TR) cc = 1;
        else if (in->dst != NOREG) live[in->dst] &= (u8)~in->mask;
        for (k = 0; k < in->n; k++)
            if (in->s[k].kind == K_TEMP)
            {
                u32 r = reads(in->op, k, in->mask);
                for (m = 0; m < 4; m++)
                    if (r & (1u << m)) live[in->s[k].reg] |= (u8)(1u << in->s[k].c[m]);
            }
    }
    for (i = k = 0; i < n; i++)
        if (p[i].op) p[k++] = p[i];
    g.all.n = k;
}

/* Hands out R0..R47; out0 becomes R0 (colour) and out1 becomes R1 (depth) */
int registers(u16 out0, u16 out1, u8 *phys, u32 *used)
{
    static u16 first[4096], last[4096];
    u32 busy[MAX_REG], i, k, r;
    if (g.nReg > 4096) return -1;
    for (i = 0; i < g.nReg; i++)
    {
        first[i] = 0xFFFF;
        last[i] = 0;
        phys[i] = 0xFF;
    }
    for (i = 0; i < g.all.n; i++)
    {
        const Ins *in = &g.all.p[i];
        for (k = 0; k < in->n; k++)
            if (in->s[k].kind == K_TEMP) last[in->s[k].reg] = (u16)i;
        if (in->dst != NOREG)
        {
            if (first[in->dst] == 0xFFFF) first[in->dst] = (u16)i;
            if (last[in->dst] < i) last[in->dst] = (u16)i;
        }
    }
    if (out0 != NOREG) last[out0] = 0xFFFF;
    if (out1 != NOREG) last[out1] = 0xFFFF;
    memset(busy, 0, sizeof(busy));
    *used = 2;
    for (i = 0; i < g.all.n; i++)
    {
        const Ins *in = &g.all.p[i];
        u16 v = in->dst;
        if (v == NOREG || phys[v] != 0xFF) continue;
        if (v == out0) r = 0;
        else if (v == out1) r = 1;
        else
            for (r = 0; r < MAX_REG; r++)
            {
                if (busy[r] > i) continue;
                if (r == 0 && out0 != NOREG && last[v] > first[out0]) continue;
                if (r == 1 && out1 != NOREG && last[v] > first[out1]) continue;
                break;
            }
        if (r == MAX_REG) return -1;
        phys[v] = (u8)r;
        busy[r] = last[v];
        if (r + 1 > *used) *used = r + 1;
    }
    return 0;
}

u32 source_bits(const Val &v, const u8 *phys, const u8 *slot)
{
    u32 r = 0, k;
    if (v.kind == K_NONE) return 0x1C800;
    if (v.kind == K_TEMP) r = (u32)phys[v.reg] << 2;
    else r = v.kind == K_INPUT ? 1 : 2;
    for (k = 0; k < 4; k++) r |= (u32)(v.kind == K_CONST ? slot[k] : v.c[k]) << (9 + 2 * k);
    return r | (u32)v.neg << 17;
}

int encode(u16 colour, u16 depth, Ps3FpProgram *out)
{
    static u8 phys[4096];
    u32 i, k, m, w = 0, np = 0, kills = 0;
    drop_unused(colour, depth);
    if (g.fail || !g.all.n || registers(colour, depth, phys, &out->registers)) return -1;
    out->texcoords = out->textures = out->colours = 0;
    for (i = 0; i < g.all.n; i++)
    {
        const Ins *in = &g.all.p[i];
        u32 h[4], n, id_n = 0;
        u16 id[12];
        n = constants(in, id);
        if (n > 4 || w + 8 > PS3_FP_MAX_WORDS) return -1;
        h[0] = (u32)in->op << 24 | (u32)in->mask << 9 | (u32)in->sat << 31 | (u32)in->setcc << 8 | (u32)in->unit << 17;
        h[0] |= in->dst == NOREG ? 1u << 30 | 0x3Fu << 1 : (u32)phys[in->dst] << 1;
        h[1] = (u32)in->cond << 18;
        for (k = 0; k < 4; k++) h[1] |= (u32)(in->cond == CC_TR ? k : in->condc) << (21 + 2 * k);
        h[2] = h[3] = 0;
        if (in->op == OP_KIL)
        {
            kills = 1;
            h[0] |= 15u << 9;
        }
        if (in->op == OP_TEX) out->textures |= 1u << in->unit;
        for (k = 0; k < 3; k++)
        {
            Val v = k < in->n ? in->s[k] : none();
            u8 slot[4] = { 0, 0, 0, 0 };
            if (v.kind == K_INPUT)
            {
                h[0] |= (u32)v.reg << 13;
                if (v.reg == IN_COL0 || v.reg == IN_COL0 + 1) out->colours |= 1u << (v.reg - IN_COL0);
                if (v.reg >= IN_TC0)
                {
                    out->texcoords |= 1u << (v.reg - IN_TC0);
                    if (v.reg < IN_TC0 + 8) h[3] |= 0x7FCu << 19;
                }
            }
            if (v.kind == K_CONST)
            {
                u32 r = reads(in->op, k, in->mask), any = 0;
                for (m = 0; m < 4; m++)
                    if (r & (1u << m))
                    {
                        for (id_n = 0; id[id_n] != v.c[m]; id_n++) {}
                        slot[m] = (u8)id_n;
                        any = id_n;
                    }
                for (m = 0; m < 4; m++)
                    if (!(r & (1u << m))) slot[m] = (u8)any;
            }
            h[1 + k] |= source_bits(v, phys, slot);
        }
        if (i == g.all.n - 1) h[0] |= 1;
        for (k = 0; k < 4; k++) out->code[w++] = halves(h[k]);
        if (n)
        {
            for (k = 0; k < 4; k++)
            {
                const Scal *s = k < n ? &g.scal[id[k]] : NULL;
                out->code[w + k] = s && s->dyn < 0 ? halves(float_bits(s->add)) : 0;
                if (!s || s->dyn < 0) continue;
                if (np == PS3_FP_MAX_PATCH) return -1;
                out->patch[np].word = (u16)(w + k);
                out->patch[np].dyn = (s16)s->dyn;
                out->patch[np].mul = s->mul;
                out->patch[np].add = s->add;
                np++;
            }
            w += 4;
        }
    }
    out->words = w;
    out->patches = np;
    out->instructions = g.all.n;
    out->control = 1u << 10 | 0x40 | (depth != NOREG ? 0x0Eu : 0) | (kills ? 0x80u : 0) | (out->textures ? 0x8000u : 0) | out->registers << 24;
    return 0;
}

void begin(void)
{
    g.all.p = g.ins;
    g.all.cap = MAX_INS;
    g.grp[0].p = g.side[0];
    g.grp[1].p = g.side[1];
    g.grp[0].cap = g.grp[1].cap = MAX_SIDE;
    g.all.n = g.grp[0].n = g.grp[1].n = 0;
    g.cur = &g.all;
    g.nScal = g.nReg = 0;
    g.fail = 0;
    memset(g.rasOk, 0, sizeof(g.rasOk));
    memset(g.crdOk, 0, sizeof(g.crdOk));
    memset(g.indOk, 0, sizeof(g.indOk));
}

/* ---- after the last stage ---- */

void alpha_test(u32 func, const Val &a)
{
    static const u8 set[8] = { 0, OP_SLT, OP_SEQ, OP_SLE, OP_SGT, OP_SNE, OP_SGE, 0 };
    u32 f[2], logic = (func >> 6) & 3, k, single = 8, which = 0;
    Val s0, s1;
    f[0] = func & 7;
    f[1] = (func >> 3) & 7;
    /* the functions count like the condition codes of the RSX, and 7 - f is the opposite of f */
    for (k = 0; k < 2 && single == 8; k++)
    {
        u32 c = f[k], o = f[k ^ 1];
        if (c != 0 && c != 7) continue;
        which = k ^ 1;
        if (logic == 0) single = c ? o : 0;
        else if (logic == 1) single = c ? 7 : o;
        else if (logic == 2) single = c ? 7 - o : o;
        else single = c ? o : 7 - o;
    }
    if (single == 7) return;
    if (single == 0)
    {
        add(make(OP_KIL, 0, none(), none(), none()));
        return;
    }
    if (single < 7)
    {
        kill_if(a, neg(dyn1(FPC_AREF + which)), 7 - single);
        return;
    }
    if (logic == 0)
    {
        kill_if(a, neg(dyn1(FPC_AREF)), 7 - f[0]);
        kill_if(a, neg(dyn1(FPC_AREF + 1)), 7 - f[1]);
        return;
    }
    s0 = emit(set[f[0]], M_X, a, dyn1(FPC_AREF));
    s1 = emit(set[f[1]], M_X, a, dyn1(FPC_AREF + 1));
    kill_if(s0, logic == 1 ? s1 : neg(s1), logic == 3 ? CC_NE : CC_EQ);
}

/* depth as a whole number 0..2^24-1 */
Val depth24(void)
{
    return emit(OP_MIN, M_X, floor_of(M_X, emit(OP_MAD, M_X, rep(input(IN_WPOS), 2), lit(16777215.0f), lit(0.5f))), lit(16777215.0f));
}

Val fog(const Val &rgb, const Val &z24, u32 mode)
{
    u32 type = mode >> 1;
    Val ze, f, d;
    if (mode & 1) ze = emit_sat(OP_MAD, M_X, z24, fold1(dyn1(FPC_FOG), 1.0f / 16777215.0f, 0.0f), neg(dyn1(FPC_FOG + 3)));
    else
    {
        Val den = emit(OP_ADD, M_X, dyn1(FPC_FOG + 1), neg(floor_of(M_X, emit(OP_MUL, M_X, z24, dyn1(FPC_FOG + 2)))));
        ze = emit_sat(OP_MAD, M_X, emit(OP_RCP, M_X, rep(den, 0)), fold1(dyn1(FPC_FOG), 16777215.0f, 0.0f), neg(dyn1(FPC_FOG + 3)));
    }
    ze = rep(ze, 0);
    if (type == 4 || type == 5)
    {
        Val e = type == 5 ? emit(OP_MUL, M_X, ze, ze) : ze;
        e = emit(OP_EX2, M_X, rep(emit(OP_MUL, M_X, e, lit(-8.0f)), 0));
        f = emit(OP_ADD, M_X, lit(1.0f), neg(e));
    }
    else if (type == 6) f = emit(OP_EX2, M_X, rep(emit(OP_MAD, M_X, ze, lit(8.0f), lit(-8.0f)), 0));
    else if (type == 7)
    {
        Val w = emit(OP_ADD, M_X, lit(1.0f), neg(ze));
        w = emit(OP_MUL, M_X, w, w);
        f = emit(OP_EX2, M_X, rep(emit(OP_MUL, M_X, w, lit(-8.0f)), 0));
    }
    else f = ze;
    /* the powers of the RSX are a tiny bit too small: without the last number 2^-8 * 256 would be cut down to 0 */
    f = rep(floor_of(M_X, emit(OP_MAD, M_X, f, lit(256.0f), lit(1.0f / 4096.0f))), 0);
    d = emit(OP_ADD, M_XYZ, dyn4(FPC_FOGCOL, FPC_FOGCOL + 1, FPC_FOGCOL + 2, FPC_FOGCOL + 2), neg(rgb));
    d = emit(OP_MUL, M_XYZ, d, f);
    return floor_of(M_XYZ, emit(OP_MAD, M_XYZ, d, lit(1.0f / 256.0f), rgb));
}

/* the EFB keeps 6 or 5 bits: v -> top bits, repeated below */
Val coarse(u32 mask, const Val &v, const Val &step, const Val &inv, const Val &again)
{
    Val k = floor_of(mask, emit(OP_MUL, mask, v, inv));
    return emit(OP_MAD, mask, k, step, floor_of(mask, emit(OP_MUL, mask, k, again)));
}

} // namespace

int ps3_fp_tev(const CxGxPipe *p, const Ps3FpKey *key, Ps3FpProgram *out)
{
    u32 stages = ((p->genMode >> 10) & 15) + 1, nInd = (p->genMode >> 16) & 7, wide = p->genMode >> 24, zfr = (p->genMode >> 19) & 1;
    u32 i, k, lastC = 0, lastA = 0;
    int pcSet = 0;
    Val pc = none(), ltex, z24 = none(), rgb, a;
    u16 colour, depth = NOREG;
    if (nInd > 4) nInd = 4;
    begin();
    ltex = lit(0.0f);
    g.p = p;
    g.proj = key->proj;
    g.unit = key->unit;
    g.ntg = p->genMode & 15;
    if (g.ntg > 8) g.ntg = 8;
    for (i = 0; i < 4; i++)
    {
        int wc = (wide >> (2 * i)) & 1, wa = (wide >> (2 * i + 1)) & 1;
        g.col[i] = arg(dyn4(FPC_REG + 4 * i, FPC_REG + 4 * i + 1, FPC_REG + 4 * i + 2, FPC_REG + 4 * i + 2), wc ? -1024 : 0, wc ? 1023 : 255);
        g.alp[i] = arg(dyn1(FPC_REG + 4 * i + 3), wa ? -1024 : 0, wa ? 1023 : 255);
    }
    for (i = 0; i < stages; i++)
    {
        u32 c = p->tevColor[i], al = p->tevAlpha[i], order = p->tref[i / 2] >> (12 * (i & 1)), ksel = p->ksel[i / 2];
        u32 texmap = order & 7, texcoord = (order >> 3) & 7, texOn = (order >> 6) & 1, chan = (order >> 7) & 7;
        u32 cBias = (c >> 16) & 3, cSub = (c >> 18) & 1, cClamp = (c >> 19) & 1, cScale = (c >> 20) & 3, cDest = (c >> 22) & 3;
        u32 aBias = (al >> 16) & 3, aSub = (al >> 18) & 1, aClamp = (al >> 19) & 1, aScale = (al >> 20) & 3, aDest = (al >> 22) & 3;
        Arg zero = arg(lit(0.0f), 0, 0), tex = zero, ras = zero, ca[4], aa[4], rc, ra;
        Val uv = coord(texcoord), bump = lit(0.0f), av;
        s32 bumpHi = 0;
        if (p->tevInd[i])
        {
            static const float fmtDiv[4] = { 1.0f, 8.0f, 16.0f, 32.0f }, bumpMul[4] = { 1.0f, 32.0f, 16.0f, 8.0f };
            static const s32 wrapSize[8] = { 0, 256, 128, 64, 32, 16, -1, -1 };
            u32 ind = p->tevInd[i], st = ind & 3, fmt = (ind >> 2) & 3, bias = (ind >> 4) & 7, bs = (ind >> 7) & 3, mtx = (ind >> 9) & 15;
            s32 w[2];
            Val ic = lit(0.0f), tr = lit(0.0f), c0;
            w[0] = wrapSize[(ind >> 13) & 7];
            w[1] = wrapSize[(ind >> 16) & 7];
            /* from here on the coordinate counts whole 1/128 of a texel, like in the GX */
            if (uv.kind != K_CONST) uv = floor_of(M_XY, emit(OP_MUL, M_XY, uv, fold1(dyn2(FPC_SU + 2 * texcoord), 128.0f, 0.0f)));
            c0 = uv;
            if (st < nInd)
            {
                Val v = indirect(st);
                if (bs)
                {
                    bump = rep(v, bs - 1);
                    if (fmt) bump = rep(emit(OP_MUL, M_X, modulo(M_X, bump, fmtDiv[fmt]), lit(bumpMul[fmt])), 0);
                    else bump = rep(emit(OP_MUL, M_X, floor_of(M_X, emit(OP_MUL, M_X, bump, lit(1.0f / 8.0f))), lit(8.0f)), 0);
                    bumpHi = 248;
                }
                ic = fmt ? floor_of(M_XYZ, emit(OP_MUL, M_XYZ, v, lit(1.0f / fmtDiv[fmt]))) : v;
                if (bias)
                {
                    float b = fmt == 0 ? -128.0f : 1.0f;
                    ic = emit(OP_ADD, M_XYZ, ic, lit4((bias & 1) ? b : 0.0f, (bias & 2) ? b : 0.0f, (bias & 4) ? b : 0.0f, 0.0f));
                }
            }
            if ((mtx & 3) && ic.kind != K_CONST)
            {
                u32 m = FPC_IND + 8 * ((mtx & 3) - 1);
                if (mtx < 4)
                {
                    u16 r = (u16)g.nReg++;
                    Val v3 = swz(ic, 0, 1, 2, 2);
                    emit_to(r, OP_DP3, M_X, v3, dyn4(m, m + 1, m + 2, m + 2));
                    emit_to(r, OP_DP3, 2, v3, dyn4(m + 4, m + 5, m + 6, m + 6));
                    tr = floor_of(M_XY, temp(r));
                }
                else if (c0.kind != K_CONST)
                    tr = floor_of(M_XY, emit(OP_MUL, M_XY, emit(OP_MUL, M_XY, c0, rep(ic, mtx < 8 ? 0 : 1)), dyn1(m + 3)));
            }
            if (uv.kind != K_CONST && (w[0] || w[1]))
            {
                if (w[0] < 0 && w[1] < 0) uv = lit(0.0f);
                else
                {
                    /* 0 = leave alone: a size that no coordinate reaches does nothing */
                    float sx = w[0] > 0 ? (float)w[0] * 128.0f : 0.0f, sy = w[1] > 0 ? (float)w[1] * 128.0f : 0.0f;
                    Val f = emit(OP_FRC, M_XY, emit(OP_MUL, M_XY, uv, lit4(sx > 0 ? 1.0f / sx : 0.0f, sy > 0 ? 1.0f / sy : 0.0f, 0, 0)));
                    f = emit(OP_MUL, M_XY, f, lit4(sx, sy, 0, 0));
                    if (!w[0] || !w[1])
                    {
                        u16 r = (u16)g.nReg++;
                        emit_to(r, OP_MOV, w[0] ? M_X : 2, f, none());
                        emit_to(r, OP_MOV, w[0] ? 2 : M_X, uv, none());
                        f = temp(r);
                    }
                    uv = f;
                }
            }
            if (tr.kind != K_CONST)
            {
                Val gain = dyn1(FPC_IND + 8 * ((mtx & 3) - 1) + 7);
                uv = uv.kind == K_CONST ? emit(OP_MUL, M_XY, tr, gain) : emit(OP_MAD, M_XY, tr, gain, uv);
            }
            if (((ind >> 20) & 1) && pcSet) uv = uv.kind == K_CONST ? pc : emit(OP_ADD, M_XY, uv, pc);
            pc = uv;
            pcSet = uv.kind != K_CONST;
            if (texOn)
            {
                Val m = dyn2(FPC_MAP + 2 * texmap);
                if (uv.kind == K_CONST) uv = fold1(m, 0.5f / 128.0f, 0.0f);
                else uv = emit(OP_MAD, M_XY, uv, fold1(m, 1.0f / 128.0f, 0.0f), fold1(m, 0.5f / 128.0f, 0.0f));
            }
        }
        else
        {
            /* only an indirect stage looks at the coordinate of the stage before it */
            pcSet = 0;
            if (i + 1 < stages && ((p->tevInd[i + 1] >> 20) & 1) && uv.kind != K_CONST)
            {
                pc = floor_of(M_XY, emit(OP_MUL, M_XY, uv, fold1(dyn2(FPC_SU + 2 * texcoord), 128.0f, 0.0f)));
                pcSet = 1;
            }
            if (uv.kind != K_CONST && !((g.unit >> i) & 1)) uv = texOn ? emit(OP_MUL, M_XY, uv, dyn2(FPC_STAGE + 2 * i)) : uv;
        }
        if (texOn)
        {
            tex = swapped(arg(round8(sample(texmap, uv)), 0, 255), (al >> 2) & 3);
            ltex = tex.v;
        }
        if (chan < 2) ras = swapped(raster(chan), al & 3);
        else if (chan == 5 && bumpHi) ras = arg(bump, 0, bumpHi);
        else if (chan == 6 && bumpHi)
            ras = arg(rep(emit(OP_ADD, M_X, bump, floor_of(M_X, emit(OP_MUL, M_X, bump, lit(1.0f / 32.0f)))), 0), 0, 255);
        for (k = 0; k < 4; k++)
        {
            u32 sel = (c >> (12 - 4 * k)) & 15;
            if (sel < 8) ca[k] = (sel & 1) ? arg_rep(g.alp[sel >> 1], 3) : g.col[sel >> 1];
            else if (sel == 8) ca[k] = tex;
            else if (sel == 9) ca[k] = arg_rep(tex, 3);
            else if (sel == 10) ca[k] = ras;
            else if (sel == 11) ca[k] = arg_rep(ras, 3);
            else if (sel == 12) ca[k] = arg(lit(255.0f), 255, 255);
            else if (sel == 13) ca[k] = arg(lit(128.0f), 128, 128);
            else if (sel == 14) ca[k] = konst_rgb((ksel >> ((i & 1) ? 14 : 4)) & 31);
            else ca[k] = zero;
            sel = (al >> (13 - 3 * k)) & 7;
            if (sel < 4) aa[k] = g.alp[sel];
            else if (sel == 4) aa[k] = arg_rep(tex, 3);
            else if (sel == 5) aa[k] = arg_rep(ras, 3);
            else if (sel == 6) aa[k] = konst_a((ksel >> ((i & 1) ? 19 : 9)) & 31);
            else aa[k] = zero;
        }
        g.cur = &g.grp[0];
        if (cBias != 3) rc = tev_op(M_XYZ, ca[0], ca[1], ca[2], ca[3], cBias, cSub, cScale, cClamp);
        else rc = tev_compare(M_XYZ, ca[0], ca[1], ca[0], ca[1], ca[2], ca[3], cScale << 1 | cSub, cClamp);
        g.cur = &g.grp[1];
        if (aBias != 3) ra = tev_op(M_W, aa[0], aa[1], aa[2], aa[3], aBias, aSub, aScale, aClamp);
        else ra = tev_compare(M_W, ca[0], ca[1], aa[0], aa[1], aa[2], aa[3], aScale << 1 | aSub, aClamp);
        av = ra.v;
        join_groups(&av);
        ra.v = av;
        g.col[cDest] = rc;
        g.alp[aDest] = ra;
        lastC = cDest;
        lastA = aDest;
    }
    rgb = low8(g.col[lastC], M_XYZ).v;
    a = rep(low8(g.alp[lastA], M_W).v, 3);
    alpha_test(p->alphaFunc, a);
    if (zfr)
    {
        /* z freeze: the depth goes on from the last triangle before it */
        u16 one = (u16)g.nReg++;
        emit_to(one, OP_MOV, M_XY, input(IN_WPOS), none());
        emit_to(one, OP_MOV, M_Z, lit(1.0f), none());
        z24 = floor_of(M_X, rep(emit(OP_DP3, M_X, temp(one), dyn4(FPC_ZSLOPE, FPC_ZSLOPE + 1, FPC_ZSLOPE + 2, FPC_ZSLOPE + 2)), 0));
        z24 = rep(emit(OP_MIN, M_X, emit(OP_MAX, M_X, z24, lit(0.0f)), lit(16777215.0f)), 0);
    }
    else if (((p->fogMode >> 1) & 7) || ((p->zTex >> 2) & 3) == 1) z24 = rep(depth24(), 0);
    if ((p->fogMode >> 1) & 7) rgb = fog(rgb, z24, p->fogMode & 15);
    if (p->dstAlphaOn == 1) a = dyn1(FPC_DSTA);
    if (p->efbFmt == 1)
    {
        rgb = coarse(M_XYZ, rgb, lit(4.0f), lit(0.25f), lit(1.0f / 16.0f));
        a = coarse(M_W, a, lit(4.0f), lit(0.25f), lit(1.0f / 16.0f));
    }
    else if (p->efbFmt == 2)
        rgb = coarse(M_XYZ, rgb, lit4(8.0f, 4.0f, 8.0f, 8.0f), lit4(0.125f, 0.25f, 0.125f, 0.125f), lit4(0.25f, 0.0625f, 0.25f, 0.25f));
    if (zfr || p->zTex)
    {
        Val z = z24;
        if (p->zTex)
        {
            u32 type = p->zTex & 3;
            Val zt = type == 0 ? rep(ltex, 3)
                               : rep(emit(OP_DP3, M_X, type == 1 ? swz(ltex, 3, 0, 0, 0) : swz(ltex, 0, 1, 2, 2),
                                          type == 1 ? lit4(256.0f, 1.0f, 0.0f, 0.0f) : lit4(65536.0f, 256.0f, 1.0f, 0.0f)), 0);
            zt = emit(OP_ADD, M_X, zt, fold1(dyn1(FPC_ZBIAS), 1.0f, -16777216.0f)); /* stays exact below 2^24 */
            if (((p->zTex >> 2) & 3) == 1) zt = emit(OP_ADD, M_X, zt, z24);
            z = rep(modulo(M_X, zt, 16777216.0f), 0);
        }
        depth = (u16)g.nReg++;
        emit_to(depth, OP_MUL, M_Z, z, lit(1.0f / 16777215.0f));
    }
    colour = (u16)g.nReg++;
    g.cur = &g.grp[0];
    emit_to(colour, OP_MUL, M_XYZ, rgb, lit(1.0f / 255.0f));
    g.cur = &g.grp[1];
    emit_to(colour, OP_MUL, M_W, a, lit(1.0f / 255.0f));
    join_groups(&a);
    return encode(colour, depth, out);
}

/* The size of a texel in the source is 1/640 x 1/528: the whole EFB is the texture */
int ps3_fp_copy(u32 format, int intensity, int depth, int filter, int half, int gamma, Ps3FpProgram *out)
{
    Val uv = input(IN_TC0), c, q, r;
    u16 colour;
    u32 k;
    begin();
    if (half)
    {
        static const float dx[4] = { -1, 1, -1, 1 }, dy[4] = { -1, -1, 1, 1 };
        Val sum = none();
        for (k = 0; k < 4; k++)
        {
            Val at = emit(OP_ADD, M_XY, uv, lit4(dx[k] * 0.5f / CX_EFB_W, dy[k] * 0.5f / CX_EFB_H, 0, 0)), s = round8(sample(0, at));
            sum = k ? emit(OP_ADD, M_ALL, sum, s) : s;
        }
        q = floor_of(M_ALL, emit(OP_MUL, M_ALL, sum, lit(0.25f)));
    }
    else q = round8(sample(0, uv));
    if (depth == 2) q = swz(q, 3, 0, 1, 2);
    if (filter)
    {
        Val line = dyn1(FPC_COPY + 6), y = rep(uv, 1), p, n, f;
        u16 up = (u16)g.nReg++, down = (u16)g.nReg++;
        emit_to(up, OP_MOV, M_X, uv, none());
        emit_to(up, OP_MAX, 2, emit(OP_ADD, 2, y, neg(line)), dyn1(FPC_COPY + 4));
        emit_to(down, OP_MOV, M_X, uv, none());
        emit_to(down, OP_MIN, 2, emit(OP_ADD, 2, y, line), dyn1(FPC_COPY + 5));
        p = round8(sample(0, temp(up)));
        n = round8(sample(0, temp(down)));
        if (depth == 2)
        {
            p = swz(p, 3, 0, 1, 2);
            n = swz(n, 3, 0, 1, 2);
        }
        f = emit(OP_MUL, M_XYZ, p, dyn1(FPC_COPY));
        f = emit(OP_MAD, M_XYZ, q, dyn1(FPC_COPY + 1), f);
        f = emit(OP_MAD, M_XYZ, n, dyn1(FPC_COPY + 2), f);
        f = floor_of(M_XYZ, emit(OP_MUL, M_XYZ, f, lit(1.0f / 64.0f)));
        f = emit(OP_MIN, M_XYZ, modulo(M_XYZ, f, 512.0f), lit(255.0f));
        if (gamma)
        {
            u16 g2 = (u16)g.nReg++;
            for (k = 0; k < 3; k++)
            {
                /* a black pixel stays black: LG2 of 0 is minus infinity, and EX2 turns that into 0 */
                Val l = emit(OP_LG2, M_X, rep(emit(OP_MUL, M_X, rep(f, k), lit(1.0f / 255.0f)), 0));
                l = emit(OP_EX2, M_X, rep(emit(OP_MUL, M_X, l, dyn1(FPC_COPY + 3)), 0));
                emit_to(g2, OP_MOV, 1u << k, rep(l, 0), none());
            }
            f = floor_of(M_XYZ, emit(OP_MAD, M_XYZ, temp(g2), lit(255.0f), lit(0.5f)));
        }
        r = temp((u16)g.nReg++);
        emit_to(r.reg, OP_MOV, M_XYZ, f, none());
        emit_to(r.reg, OP_MOV, M_W, q, none());
        q = r;
    }
    if (depth == 2)
    {
        r = temp((u16)g.nReg++);
        emit_to(r.reg, OP_MOV, M_XYZ, q, none());
        emit_to(r.reg, OP_MOV, M_W, lit(255.0f), none());
        q = r;
    }
    if (intensity && format <= 3 && !depth)
    {
        Val i = emit(OP_DP3, M_X, q, lit4(66.0f / 256.0f, 129.0f / 256.0f, 25.0f / 256.0f, 0));
        i = emit(OP_ADD, M_X, floor_of(M_X, emit(OP_ADD, M_X, i, lit(0.5f))), lit(16.0f));
        r = temp((u16)g.nReg++);
        emit_to(r.reg, OP_MOV, M_XYZ, rep(i, 0), none());
        emit_to(r.reg, OP_MOV, M_W, q, none());
        q = r;
    }
    if (format == 0 || format == 2) q = emit(OP_MUL, M_ALL, floor_of(M_ALL, emit(OP_MUL, M_ALL, q, lit(1.0f / 16.0f))), lit(17.0f));
    if (format == 4) q = coarse(M_ALL, q, lit4(8, 4, 8, 8), lit4(0.125f, 0.25f, 0.125f, 0.125f), lit4(0.25f, 0.0625f, 0.25f, 0.25f));
    if (format == 5)
    {
        /* RGB5A3: opaque pixels keep 5 bits, others 4 bits and 3 bits of alpha */
        Val solid = rep(emit(OP_SGE, M_X, rep(q, 3), lit(224.0f)), 0);
        Val hi = coarse(M_XYZ, q, lit(8.0f), lit(0.125f), lit(0.25f));
        Val lo = emit(OP_MUL, M_XYZ, floor_of(M_XYZ, emit(OP_MUL, M_XYZ, q, lit(1.0f / 16.0f))), lit(17.0f));
        Val a3 = floor_of(M_W, emit(OP_MUL, M_W, q, lit(1.0f / 32.0f)));
        Val a = emit(OP_MAD, M_W, a3, lit(36.0f), floor_of(M_W, emit(OP_MUL, M_W, a3, lit(0.5f))));
        u16 d = (u16)g.nReg++;
        emit_to(d, OP_ADD, M_XYZ, hi, neg(lo));
        emit_to(d, OP_ADD, M_W, lit(255.0f), neg(a));
        r = temp((u16)g.nReg++);
        {
            Ins in = make(OP_MAD, M_XYZ, temp(d), solid, lo);
            in.dst = r.reg;
            add(in);
            in = make(OP_MAD, M_W, temp(d), solid, a);
            in.dst = r.reg;
            add(in);
        }
        q = r;
    }
    switch (format)
    {
    case 0: case 1: case 8: c = rep(q, 0); break;
    case 2: case 3: c = swz(q, 0, 0, 0, 3); break;
    case 7: c = rep(q, 3); break;
    case 9: c = rep(q, 1); break;
    case 10: c = rep(q, 2); break;
    case 11: c = swz(q, 0, 0, 0, 1); break;
    case 12: c = swz(q, 1, 1, 1, 2); break;
    default: c = q; break;
    }
    colour = (u16)g.nReg++;
    if (format == 4)
    {
        emit_to(colour, OP_MUL, M_XYZ, c, lit(1.0f / 255.0f));
        emit_to(colour, OP_MOV, M_W, lit(1.0f), none());
    }
    else emit_to(colour, OP_MUL, M_ALL, c, lit(1.0f / 255.0f));
    return encode(colour, NOREG, out);
}

int ps3_fp_blit(int opaque, Ps3FpProgram *out)
{
    u16 colour;
    Val t;
    begin();
    t = sample(0, input(IN_TC0));
    colour = (u16)g.nReg++;
    if (opaque)
    {
        emit_to(colour, OP_MUL, M_XYZ, t, input(IN_COL0));
        emit_to(colour, OP_MOV, M_W, lit(1.0f), none());
    }
    else emit_to(colour, OP_MUL, M_ALL, t, input(IN_COL0));
    return encode(colour, NOREG, out);
}

/* What is needed of a texture's size: width, height, 1 / width, 1 / height */
struct Size
{
    u32 w, h;
    float v[4];
};

/* They seldom change, and to turn whole numbers into floats and to divide is slow on the PPU */
static const float *size_of(const CxGxPipe *p, const u16 (*size)[2], u32 map)
{
    static Size seen[8];
    Size *s = &seen[map];
    u32 w = size ? size[map][0] : p->tex[map].width, h = size ? size[map][1] : p->tex[map].height;
    if (s->w != w || s->h != h)
    {
        s->w = w;
        s->h = h;
        s->v[0] = (float)w;
        s->v[1] = (float)h;
        s->v[2] = 1.0f / s->v[0];
        s->v[3] = 1.0f / s->v[1];
    }
    return s->v;
}

static const float SHIFT_UP[16] = { 1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768 };

void ps3_fp_unit_scale(const CxGxPipe *p, const u16 (*size)[2], Ps3FpKey *key)
{
    u32 stages = ((p->genMode >> 10) & 15) + 1, nInd = (p->genMode >> 16) & 7, i, unit = 0;
    if (nInd > 4) nInd = 4;
    for (i = 0; i < stages; i++)
    {
        u32 order = p->tref[i / 2], crd;
        const float *t;
        if (i & 1) order >>= 12;
        if (!((order >> 6) & 1)) continue;
        crd = (order >> 3) & 7;
        t = size_of(p, size, order & 7);
        if (p->su[crd][0] == t[0] && p->su[crd][1] == t[1]) unit |= 1u << i;
    }
    for (i = 0; i < nInd; i++)
    {
        u32 crd = (p->indRef >> (6 * i + 3)) & 7, ss = (p->indShift >> (8 * i)) & 0xFF;
        const float *t = size_of(p, size, (p->indRef >> (6 * i)) & 7);
        if (p->su[crd][0] == t[0] * SHIFT_UP[ss & 15] && p->su[crd][1] == t[1] * SHIFT_UP[ss >> 4]) unit |= 0x10000u << i;
    }
    key->unit = unit;
}

/*
 * The registers arrive as n / 255 with a whole n. The PPU needs very long to bring a number from the floating-point to the integer
 * registers and back, so the whole numbers stay floats: beyond 2^23 there is no room for a fraction
 */
static inline float whole(float v) { return (v + 12582912.0f) - 12582912.0f; }
static inline float low_byte(float n) { return n - 256.0f * whole(n * (1.0f / 256.0f) - 127.5f / 256.0f); } /* n & 255 */
static inline float factor(float b) { return b + whole(b * (1.0f / 128.0f) - 63.5f / 128.0f); }            /* b + (b >> 7) */

void ps3_fp_constants(const CxGxPipe *p, const u16 (*size)[2], float *dyn)
{
    u32 stages = ((p->genMode >> 10) & 15) + 1, nInd = (p->genMode >> 16) & 7, bump = 0, i, k;
    const float *reg = p->tevReg[0], *konst = p->konst[0];
    if (nInd > 4) nInd = 4;
    for (i = 0; i < 16; i++)
    {
        float r = whole(reg[i] * 255.0f), c = low_byte(whole(konst[i] * 255.0f));
        dyn[FPC_REG + i] = r;
        r = low_byte(r);
        dyn[FPC_REG8 + i] = r;
        dyn[FPC_REGF + i] = factor(r);
        dyn[FPC_KONST + i] = c;
        dyn[FPC_KONSTF + i] = factor(c);
    }
    dyn[FPC_AREF] = p->alphaRef[0];
    dyn[FPC_AREF + 1] = p->alphaRef[1];
    for (i = 0; i < 4; i++) dyn[FPC_FOG + i] = p->fog[i];
    for (i = 0; i < 3; i++) dyn[FPC_FOGCOL + i] = whole(p->fogColor[i] * 255.0f);
    dyn[FPC_DSTA] = whole(p->dstAlpha * 255.0f);
    dyn[FPC_ZBIAS] = p->zTexBias;
    dyn[FPC_ZSLOPE] = p->zSlope[0];
    dyn[FPC_ZSLOPE + 1] = p->zSlope[1];
    dyn[FPC_ZSLOPE + 2] = p->zSlope[2] - 0.5f * (p->zSlope[0] + p->zSlope[1]); /* the RSX counts from the middle of a pixel */
    memcpy(&dyn[FPC_SU], p->su, sizeof(p->su));
    /* from here on only what the stages in use look at */
    for (i = 0; i < stages; i++)
    {
        u32 order = p->tref[i / 2], map, crd;
        const float *t;
        bump |= p->tevInd[i];
        if (i & 1) order >>= 12;
        if (!((order >> 6) & 1)) continue;
        map = order & 7;
        crd = (order >> 3) & 7;
        t = size_of(p, size, map);
        dyn[FPC_MAP + 2 * map] = t[2];
        dyn[FPC_MAP + 2 * map + 1] = t[3];
        dyn[FPC_STAGE + 2 * i] = p->su[crd][0] * t[2];
        dyn[FPC_STAGE + 2 * i + 1] = p->su[crd][1] * t[3];
    }
    if (!bump || !nInd) return;
    for (i = 0; i < 3; i++)
    {
        /* The GX drops the fraction before it shifts to the left, but after it shifts to the right */
        float f = p->indMtx[i][0][3], down = f < 1.0f ? f : 1.0f, up = f < 1.0f ? 1.0f : f;
        for (k = 0; k < 6; k++) dyn[FPC_IND + 8 * i + 4 * (k / 3) + k % 3] = p->indMtx[i][k / 3][k % 3] * (128.0f / up);
        dyn[FPC_IND + 8 * i + 3] = down / 256.0f;
        dyn[FPC_IND + 8 * i + 7] = up;
    }
    for (i = 0; i < nInd; i++)
    {
        u32 crd = (p->indRef >> (6 * i + 3)) & 7, ss = (p->indShift >> (8 * i)) & 0xFF;
        const float *t = size_of(p, size, (p->indRef >> (6 * i)) & 7);
        dyn[FPC_ISTAGE + 2 * i] = p->su[crd][0] * t[2] / SHIFT_UP[ss & 15];
        dyn[FPC_ISTAGE + 2 * i + 1] = p->su[crd][1] * t[3] / SHIFT_UP[ss >> 4];
    }
}

void ps3_fp_write(Ps3FpProgram *f, const float *dyn, u32 *dst)
{
    static union { float f; u32 bits; } v[PS3_FP_MAX_PATCH];
    u32 i;
    /* all numbers first: to read one right after it was written would stop the PPU every time */
    for (i = 0; i < f->patches; i++)
    {
        const Ps3FpPatch *c = &f->patch[i];
        v[i].f = dyn[c->dyn] * c->mul + c->add;
    }
    for (i = 0; i < f->patches; i++) f->code[f->patch[i].word] = halves(v[i].bits);
    memcpy(dst, f->code, f->words * 4);
}
