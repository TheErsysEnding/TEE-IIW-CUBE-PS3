// HarissaCube PS3 Port - Shapes, letters and pictures for the menu, drawn by the PPU into a picture in RAM
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_ui.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ALTIVEC__
#include <altivec.h>
#undef vector
#undef pixel
#undef bool
#endif

static int s_two = 2;       /* pixels for two of the 1280 x 720 */
static float s_one = 1.0f;  /* for one */
static int s_w, s_h;        /* the picture, in pixels */
static u32 *s_px;           /* where its row s_top is */
static int s_top, s_end;    /* the rows from s_top to before s_end are drawn */
static s16 s_from[UI_ROWS_MOST], s_to[UI_ROWS_MOST]; /* what has been drawn into these rows up to now lies between these */

void ui_resolution(int rows)
{
    s_two = rows >= 1080 ? 3 : 2;
    s_one = (float)s_two * 0.5f;
}

int ui_pixels(int size) { return (size * s_two + 1) >> 1; }

/* ---- what is in the picture: each step with the rows it is in, and what the function that draws it wants to know */
union Word { u32 u; s32 i; float f; };
enum What { CLEAR, BOX, RING, LINE, CIRCLE, ARC, POLY, TEXT, PICTURE };
enum { STEP_WORDS = 6 * 1024 };
struct Step { u16 what, words; s16 top, end, left, right; }; /* words: of what follows it. The rows from top to before end, and no pixel outside of left to right */
static u32 s_steps[STEP_WORDS];
static u32 s_stepsN;

void ui_begin(int w, int h)
{
    s_w = ui_pixels(w);
    s_h = ui_pixels(h);
    s_stepsN = 0;
}

static Word *step(What what, float left, float top, float right, float end, u32 words)
{
    Step *const s = (Step *)(void *)&s_steps[s_stepsN];
    if (end <= 0.0f || top >= (float)s_h || right <= 0.0f || left >= (float)s_w || s_stepsN + sizeof(*s) / 4 + words > STEP_WORDS) return NULL;
    s->what = (u16)what;
    s->words = (u16)words;
    s->top = (s16)(top > 0.0f ? (int)top : 0);
    s->end = (s16)(end < (float)s_h ? (int)ceilf(end) : s_h);
    s->left = (s16)(left > 0.0f ? (int)left : 0);
    s->right = (s16)(right < (float)s_w ? (int)ceilf(right) : s_w);
    s_stepsN += (u32)sizeof(*s) / 4 + words;
    return (Word *)(void *)(s + 1);
}

u32 ui_sum(int first, int rows)
{
    u32 at, sum = 0x811C9DC5u, i;
    for (at = 0; at < s_stepsN;)
    {
        const Step *const s = (const Step *)(const void *)&s_steps[at];
        const u32 end = at + (u32)sizeof(*s) / 4 + s->words;
        if (s->top < first + rows && s->end > first) for (i = at; i < end; i++) sum = (sum ^ s_steps[i]) * 0x01000193u, sum ^= sum >> 15;
        at = end;
    }
    return sum | 1;
}

/* ---- pixels. In the picture each colour has been multiplied by its alpha, so to lay something over it means the same for all four */
static u32 *row_at(int y) { return s_px + (y - s_top) * s_w; }
/* The part of the rows from y0 to y1 that is drawn */
static int from_row(int y0) { return y0 > s_top ? y0 : s_top; }
static int to_row(int y1) { return y1 < s_end ? y1 : s_end; }

/* A number gets from the float side of the PPU to the integer side only through memory, and to read what has just been written takes as long as fifty other instructions. The functions
 * of the C library for the smaller of two numbers and for the next whole one do that too. So these do without, and the loops below do it for many numbers at once */
#ifdef __PPU__
static inline float choose(float x, float a, float b) { float r; __asm__("fsel %0,%1,%2,%3" : "=f"(r) : "f"(x), "f"(a), "f"(b)); return r; }
static inline float cut_off(float x) { double d; __asm__("fctidz %0,%1\n\tfcfid %0,%0" : "=&f"(d) : "f"((double)x)); return (float)d; }
static inline float root(float x) { float r; __asm__("fsqrts %0,%1" : "=f"(r) : "f"(x)); return r; }
#else
static inline float choose(float x, float a, float b) { return x >= 0.0f ? a : b; }
static inline float cut_off(float x) { return truncf(x); }
static inline float root(float x) { return sqrtf(x); }
#endif
static inline float smaller(float a, float b) { return choose(a - b, b, a); }
static inline float larger(float a, float b) { return choose(a - b, a, b); }
static inline float below(float x) { const float w = cut_off(x); return choose(x - w, w, w - 1.0f); }
static inline float above(float x) { const float w = cut_off(x); return choose(w - x, w, w + 1.0f); }
static inline float clamp1(float v) { return choose(v, choose(1.0f - v, v, 1.0f), 0.0f); }

/* With this added the whole number next to a small one stands in the lowest bits of the float */
static const float WHOLE = 12582912.0f;
union Many { float f[128]; u32 u[128]; };
static inline int whole(u32 u) { return (int)(u & 0x7FFFFF) - 0x400000; }

/* a: 0 to 256, how much of the pixel is covered, with the alpha of the colour in it. c: without alpha */
static void mix(u32 *p, u32 c, u32 a)
{
    const u32 d = *p, b = 256 - a, rb = (c & 0xFF00FFu) * a + (d & 0xFF00FFu) * b, ag = ((c >> 8 & 0xFFu) | 0xFF0000u) * a + (d >> 8 & 0xFF00FFu) * b;
    *p = (rb >> 8 & 0xFF00FFu) | (ag & 0xFF00FF00u);
}

static u32 opaque(u32 argb) { return (argb >> 24) + (argb >> 31); }

#ifdef __ALTIVEC__
typedef __vector unsigned char Bytes;
typedef __vector unsigned short Halves;
/* From two vectors with 16 bits for each colour the upper 8 */
static const Bytes UPPER = { 0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30 };
#endif

/* A colour as the shapes use it */
struct Ink
{
    u32 c, a;
    float f;
#ifdef __ALTIVEC__
    union { u16 h[8]; Halves v; } add, keep; /* what mix() adds, and the part of the pixel below that stays */
#endif
};
static Ink ink(u32 argb)
{
    Ink k;
    k.c = argb & 0xFFFFFFu;
    k.a = opaque(argb);
    k.f = (float)k.a;
#ifdef __ALTIVEC__
    for (int i = 0; i < 8; i++)
    {
        k.add.h[i] = (u16)((i & 3 ? k.c >> (24 - (i & 3) * 8) & 255 : 255) * k.a);
        k.keep.h[i] = (u16)(256 - k.a);
    }
#endif
    return k;
}

/* How much of a pixel is covered, times the alpha, as Many::u: 0 to 256 */
static inline float covered(float cover, const Ink &k) { return cover * k.f + WHOLE; }

static inline void dot(int x, int y, const Ink &k, u32 cover)
{
    if (cover & 511 && x >= 0 && x < s_w) mix(row_at(y) + x, k.c, cover & 511);
}

static void span(int x0, int x1, int y, const Ink &k)
{
    u32 *p, *end;
    if (y < s_top || y >= s_end) return;
    if (x0 < 0) x0 = 0;
    if (x1 > s_w) x1 = s_w;
    if (x0 >= x1) return;
    p = row_at(y) + x0;
    end = p + (x1 - x0);
#ifdef __ALTIVEC__
    const int empty = x1 <= s_from[y - s_top] || x0 >= s_to[y - s_top]; /* so nothing of it has to be kept */
    if (end - p >= 12)
    {
        const Bytes none = vec_splat_u8(0);
        const Halves plus = k.add.v, times = k.keep.v;
        for (; (uintptr_t)p & 15; p++) mix(p, k.c, k.a);
        if (k.a >= 256 || empty)
        {
            const Bytes all = vec_perm((Bytes)plus, (Bytes)plus, UPPER);
            for (; end - p >= 16; p += 16)
            {
                vec_st(all, 0, (u8 *)p);
                vec_st(all, 16, (u8 *)p);
                vec_st(all, 32, (u8 *)p);
                vec_st(all, 48, (u8 *)p);
            }
            for (; end - p >= 4; p += 4) vec_st(all, 0, (u8 *)p);
        }
#define UPPER_HALVES(v) (Halves)vec_mergeh(none, v)
#define LOWER_HALVES(v) (Halves)vec_mergel(none, v)
        for (; end - p >= 16; p += 16)
        {
            const Bytes a = vec_ld(0, (const u8 *)p), b = vec_ld(16, (const u8 *)p), c = vec_ld(32, (const u8 *)p), d = vec_ld(48, (const u8 *)p);
            const Halves a0 = vec_mladd(UPPER_HALVES(a), times, plus), a1 = vec_mladd(LOWER_HALVES(a), times, plus);
            const Halves b0 = vec_mladd(UPPER_HALVES(b), times, plus), b1 = vec_mladd(LOWER_HALVES(b), times, plus);
            const Halves c0 = vec_mladd(UPPER_HALVES(c), times, plus), c1 = vec_mladd(LOWER_HALVES(c), times, plus);
            const Halves d0 = vec_mladd(UPPER_HALVES(d), times, plus), d1 = vec_mladd(LOWER_HALVES(d), times, plus);
            __builtin_prefetch(p + 64);
            vec_st(vec_perm((Bytes)a0, (Bytes)a1, UPPER), 0, (u8 *)p);
            vec_st(vec_perm((Bytes)b0, (Bytes)b1, UPPER), 16, (u8 *)p);
            vec_st(vec_perm((Bytes)c0, (Bytes)c1, UPPER), 32, (u8 *)p);
            vec_st(vec_perm((Bytes)d0, (Bytes)d1, UPPER), 48, (u8 *)p);
        }
        for (; end - p >= 4; p += 4)
        {
            const Bytes a = vec_ld(0, (const u8 *)p);
            vec_st(vec_perm((Bytes)vec_mladd(UPPER_HALVES(a), times, plus), (Bytes)vec_mladd(LOWER_HALVES(a), times, plus), UPPER), 0, (u8 *)p);
        }
    }
#endif
    for (; p < end; p++) mix(p, k.c, k.a);
}

/* ---- shapes. The first function of each pair writes it down, the second one draws it */
void ui_clear(u32 argb)
{
    Word *const w = step(CLEAR, 0, 0, (float)s_w, (float)s_h, 1);
    if (w) w[0].u = argb;
}

static void draw_clear(const Word *w)
{
    const Ink c = ink(w[0].u);
    int y;
    for (y = s_top; y < s_end; y++) span(0, s_w, y, c);
}

static Word *step_box(What what, int x, int y, int w, int h, int r, u32 argb, u32 words)
{
    const int left = ui_pixels(x), top = ui_pixels(y), right = ui_pixels(x + w), bottom = ui_pixels(y + h);
    Word *const s = step(what, (float)left, (float)top, (float)right, (float)bottom, words);
    if (!s) return NULL;
    s[0].i = left, s[1].i = top, s[2].i = right - left, s[3].i = bottom - top;
    s[4].i = ui_pixels(r);
    s[5].u = argb;
    return s;
}

void ui_box(int x, int y, int w, int h, int r, u32 argb) { step_box(BOX, x, y, w, h, r, argb, 6); }

/* A row in the round corners of a box, the row in of them: what of the r pixels from the left lies inside of the circle, and not in the one that is thick smaller */
static void corner(Many *m, int r, int in, float thick, const Ink &c)
{
    const float dy = (float)in - 0.5f, q = dy * dy, full = (float)r + 0.5f, empty = full - thick;
    float dx = (float)r - 0.5f;
    int k;
    if (thick > 0.0f) for (k = 0; k < r; k++, dx -= 1.0f)
    {
        const float d = root(dx * dx + q);
        m->f[k] = covered(clamp1(full - d) - clamp1(empty - d), c);
    }
    else for (k = 0; k < r; k++, dx -= 1.0f) m->f[k] = covered(clamp1(full - root(dx * dx + q)), c);
}

static void draw_box(const Word *s)
{
    const int x = s[0].i, y = s[1].i, w = s[2].i, h = s[3].i;
    const Ink c = ink(s[5].u);
    int r = s[4].i, i, k;
    Many m;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (i = from_row(y) - y; i < to_row(y + h) - y; i++)
    {
        const int in = i < r ? r - i : i >= h - r ? i - (h - r) + 1 : 0; /* rows into the corner */
        if (!in)
        {
            span(x, x + w, y + i, c);
            continue;
        }
        corner(&m, r, in, 0.0f, c);
        for (k = 0; k < r; k++)
        {
            dot(x + k, y + i, c, m.u[k]);
            dot(x + w - 1 - k, y + i, c, m.u[k]);
        }
        span(x + r, x + w - r, y + i, c);
    }
}

void ui_ring(int x, int y, int w, int h, int r, int thick, u32 argb)
{
    Word *const s = step_box(RING, x, y, w, h, r, argb, 7);
    if (s) s[6].i = ui_pixels(thick);
}

static void draw_ring(const Word *s)
{
    const int x = s[0].i, y = s[1].i, w = s[2].i, h = s[3].i, r = s[4].i, thick = s[6].i;
    const Ink c = ink(s[5].u);
    int i, k;
    Many m;
    for (i = from_row(y) - y; i < to_row(y + h) - y; i++)
    {
        const int in = i < r ? r - i : i >= h - r ? i - (h - r) + 1 : 0;
        if (!in)
        {
            span(x, x + thick, y + i, c);
            span(x + w - thick, x + w, y + i, c);
            continue;
        }
        corner(&m, r, in, (float)thick, c);
        for (k = 0; k < r; k++)
        {
            dot(x + k, y + i, c, m.u[k]);
            dot(x + w - 1 - k, y + i, c, m.u[k]);
        }
        if (i < thick || i >= h - thick) span(x + r, x + w - r, y + i, c);
    }
}

/* The pixels of a row from x0 to x1, those from in0 to in1 covered completely, the others as cover(x of the middle) says */
template <class Cover> static void row(int y, float x0, float x1, float in0, float in1, const Ink &c, Cover cover)
{
    Many m;
    float x;
    int k, i, a, b, end, at;
    const int all = in1 - in0 > 1.0f;
    if (x1 <= x0) return;
    m.f[0] = x0 + WHOLE, m.f[1] = x1 + WHOLE; /* a pixel belongs to it if its middle does */
    m.f[2] = in0 + WHOLE, m.f[3] = in1 + WHOLE;
    x = m.f[0] - WHOLE + 0.5f;
    const float after = m.f[3] - WHOLE + 0.5f;
    k = whole(m.u[0]);
    end = whole(m.u[1]);
    a = b = end;
    if (all)
    {
        a = whole(m.u[2]);
        b = whole(m.u[3]);
        if (a < k) a = k;
        if (b > end) b = end;
        if (a >= b) a = b = end;
    }
    /* the pixels before and those behind what is covered, as many at once as there is room for */
    for (at = k; at < end;)
    {
        const int first = at;
        if (at == a && a < b)
        {
            span(a, b, y, c);
            at = b;
            x = after;
            continue;
        }
        for (i = 0; i < 128 && at < end && !(at == a && a < b); i++, at++, x += 1.0f) m.f[i] = covered(cover(x), c);
        for (i = 0; first + i < at; i++) dot(first + i, y, c, m.u[i]);
    }
}

/* What of the row at y is not further than r from a line from 0, 0 to vx, vy */
struct Rod { float vx, vy, len, r, side, slant; }; /* side: how far left and right of the line its edges are; slant: vx / vy */
static Rod rod(float vx, float vy, float r)
{
    Rod l = { vx, vy, vx * vx + vy * vy, r, 0.0f, 0.0f };
    if (vy > 0.01f || vy < -0.01f) l.side = r * root(l.len) / vy, l.slant = vx / vy;
    return l;
}

static int rod_row(const Rod &l, float y, float *from, float *to)
{
    const float r = l.r, q = y - l.vy;
    float a = 1e9f, b = -1e9f;
    if (r <= 0.0f) return 0;
    if (y > -r && y < r)
    {
        const float s = root(r * r - y * y);
        a = -s;
        b = s;
    }
    if (q > -r && q < r)
    {
        const float s = root(r * r - q * q);
        a = smaller(a, l.vx - s);
        b = larger(b, l.vx + s);
    }
    if (l.side != 0.0f)
    {
        const float x0 = y * l.slant - l.side, x1 = y * l.slant + l.side, t0 = x0 * l.vx + y * l.vy, t1 = x1 * l.vx + y * l.vy;
        if (t0 >= 0.0f && t0 <= l.len) a = smaller(a, x0), b = larger(b, x0);
        if (t1 >= 0.0f && t1 <= l.len) a = smaller(a, x1), b = larger(b, x1);
    }
    *from = a;
    *to = b;
    return a < b;
}

void ui_line(float x0, float y0, float x1, float y1, float thick, u32 argb)
{
    const float r = thick * 0.5f * s_one;
    Word *const w = step(LINE, smaller(x0, x1) * s_one - r - 1.0f, smaller(y0, y1) * s_one - r - 1.0f, larger(x0, x1) * s_one + r + 1.0f, larger(y0, y1) * s_one + r + 1.0f, 6);
    if (!w) return;
    w[0].f = x0 * s_one, w[1].f = y0 * s_one;
    w[2].f = (x1 - x0) * s_one, w[3].f = (y1 - y0) * s_one;
    w[4].f = r;
    w[5].u = argb;
}

static void draw_line(const Word *w, int top, int bottom)
{
    const float x0 = w[0].f, y0 = w[1].f, vx = w[2].f, vy = w[3].f, r = w[4].f, len = vx * vx + vy * vy, per = len > 0.0f ? 1.0f / len : 0.0f;
    const Ink c = ink(w[5].u);
    const Rod outer = rod(vx, vy, r + 0.5f), inner = rod(vx, vy, r - 0.5f);
    float py = (float)top + 0.5f - y0;
    int y;
    for (y = top; y < bottom; y++, py += 1.0f)
    {
        float a, b, ina = 0.0f, inb = 0.0f;
        if (!rod_row(outer, py, &a, &b)) continue;
        if (!rod_row(inner, py, &ina, &inb)) ina = inb = 0.0f;
        row(y, x0 + a, x0 + b, x0 + ina, x0 + inb, c, [=](float x)
        {
            const float px = x - x0, t = clamp1((px * vx + py * vy) * per), dx = px - vx * t, dy = py - vy * t;
            return clamp1(r + 0.5f - root(dx * dx + dy * dy));
        });
    }
}

void ui_circle(float x, float y, float r, float thick, u32 argb)
{
    const float out = (r + thick * 0.5f) * s_one;
    Word *const w = step(CIRCLE, x * s_one - out - 1.0f, y * s_one - out - 1.0f, x * s_one + out + 1.0f, y * s_one + out + 1.0f, 5);
    if (!w) return;
    w[0].f = x * s_one, w[1].f = y * s_one;
    w[2].f = out;
    w[3].f = thick > 0.0f ? (r - thick * 0.5f) * s_one : -1.0f;
    w[4].u = argb;
}

static void draw_circle(const Word *w, int top, int bottom)
{
    const float x = w[0].f, y = w[1].f, out = w[2].f, in = w[3].f;
    const Ink c = ink(w[4].u);
    float dy = (float)top + 0.5f - y;
    int i;
    for (i = top; i < bottom; i++, dy += 1.0f)
    {
        const float q = dy * dy, any = (out + 0.5f) * (out + 0.5f) - q, all = out > 0.5f && in <= 0.0f ? (out - 0.5f) * (out - 0.5f) - q : 0.0f;
        const float a = any > 0.0f ? root(any) : 0.0f, b = all > 0.0f ? root(all) : 0.0f;
        if (a > 0.0f) row(i, x - a, x + a, x - b, x + b, c, [=](float at)
        {
            const float d = root((at - x) * (at - x) + q);
            return clamp1(out + 0.5f - d) - (in > 0.0f ? clamp1(in + 0.5f - d) : 0.0f);
        });
    }
}

/* From one angle to another, both between -89 and 89, 0 is up */
void ui_arc(float x, float y, float r, float thick, float from, float to, u32 argb)
{
    const float half = thick * 0.5f * s_one, fc = cosf(from * 0.0174532925f), tc = cosf(to * 0.0174532925f);
    Word *const w = step(ARC, (x - r) * s_one - half - 1.0f, (y - r) * s_one - half - 1.0f, (x + r) * s_one + half + 1.0f, y * s_one - smaller(fc, tc) * (r * s_one - half) + 2.0f, 9);
    if (!w) return;
    w[0].f = x * s_one, w[1].f = y * s_one, w[2].f = r * s_one, w[3].f = half;
    w[4].f = fc, w[5].f = sinf(from * 0.0174532925f);
    w[6].f = tc, w[7].f = sinf(to * 0.0174532925f);
    w[8].u = argb;
}

static void draw_arc(const Word *w, int top, int bottom)
{
    const float x = w[0].f, y = w[1].f, r = w[2].f, half = w[3].f, fc = w[4].f, fs = w[5].f, tc = w[6].f, ts = w[7].f, in = r - half, out = r + half;
    const Ink c = ink(w[8].u);
    float dy = (float)top + 0.5f - y;
    int i, side;
    for (i = top; i < bottom; i++, dy += 1.0f)
    {
        const float q = dy * dy;
        const float far2 = (out + 0.5f) * (out + 0.5f) - q, near2 = (in - 0.5f) * (in - 0.5f) - q, farAll2 = (out - 0.5f) * (out - 0.5f) - q, nearAll2 = (in + 0.5f) * (in + 0.5f) - q;
        const float far = far2 > 0.0f ? root(far2) : 0.0f, near = near2 > 0.0f ? root(near2) : 0.0f, farAll = farAll2 > 0.0f ? root(farAll2) : 0.0f, nearAll = nearAll2 > 0.0f ? root(nearAll2) : 0.0f;
        /* where the row comes over the line of one angle and of the other, half a pixel around it */
        const float a = (-0.5f - dy * fs) / fc, aAll = (0.5f - dy * fs) / fc, b = (0.5f - dy * ts) / tc, bAll = (-0.5f - dy * ts) / tc;
        const auto cover = [=](float at)
        {
            const float dx = at - x;
            return clamp1(half + 0.5f - __builtin_fabsf(root(dx * dx + q) - r)) * clamp1(dx * fc + dy * fs + 0.5f) * clamp1(0.5f - dx * tc - dy * ts);
        };
        if (far <= 0.0f) continue;
        if (near <= 0.0f)
        {
            /* above the hole: one piece. Its middle may still be next to the hole */
            const float lo = larger(-far, a), hi = smaller(far, b);
            if (nearAll <= 0.0f) row(i, x + lo, x + hi, x + larger(-farAll, aAll), x + smaller(farAll, bAll), c, cover);
            else row(i, x + lo, x + hi, 0.0f, 0.0f, c, cover);
        }
        else for (side = -1; side <= 1; side += 2)
        {
            const float lo = larger(side < 0 ? -far : near, a), hi = smaller(side < 0 ? -near : far, b);
            row(i, x + lo, x + hi, x + larger(side < 0 ? -farAll : nearAll, aAll), x + smaller(side < 0 ? -nearAll : farAll, bAll), c, cover);
        }
    }
}

/* Convex, clockwise, at most 16 corners */
void ui_poly(const float *xy, int n, u32 argb)
{
    float left = 1e9f, right = -1e9f, top = 1e9f, bottom = -1e9f;
    Word *w;
    int i;
    for (i = 0; i < n; i++)
    {
        left = smaller(left, xy[i * 2] * s_one), right = larger(right, xy[i * 2] * s_one);
        top = smaller(top, xy[i * 2 + 1] * s_one), bottom = larger(bottom, xy[i * 2 + 1] * s_one);
    }
    if (n > 16 || !(w = step(POLY, left - 1.0f, top - 1.0f, right + 2.0f, bottom + 2.0f, 2 + (u32)n * 2))) return;
    w[0].i = n;
    w[1].u = argb;
    for (i = 0; i < n * 2; i++) w[2 + i].f = xy[i] * s_one;
}

static void draw_poly(const Word *w, int top, int bottom)
{
    const int n = w[0].i;
    const Ink c = ink(w[1].u);
    float e[16][3], at[16];
    int y, i;
    for (i = 0; i < n; i++)
    {
        const Word *const p = &w[2 + i * 2], *const q = &w[2 + (i + 1) % n * 2];
        const float ex = q[0].f - p[0].f, ey = q[1].f - p[1].f, per = 1.0f / root(ex * ex + ey * ey);
        e[i][0] = -ey * per;
        e[i][1] = ex * per;
        e[i][2] = (ey * p[0].f - ex * p[1].f) * per + 0.5f; /* how far inside of this edge */
    }
    for (y = top; y < bottom; y++)
    {
        const float py = (float)y + 0.5f;
        float a = -1e6f, b = 1e6f, aAll = -1e6f, bAll = 1e6f;
        for (i = 0; i < n; i++)
        {
            const float k = e[i][0];
            at[i] = e[i][1] * py + e[i][2];
            if (k > 0.001f) { a = larger(a, -at[i] / k); aAll = larger(aAll, (1.0f - at[i]) / k); }
            else if (k < -0.001f) { b = smaller(b, -at[i] / k); bAll = smaller(bAll, (1.0f - at[i]) / k); }
            else if (at[i] <= 0.0f) a = 1e6f;
            else if (at[i] < 1.0f) aAll = 1e6f;
        }
        if (a >= b) continue;
        row(y, a, b, aAll, bAll, c, [&](float x)
        {
            float in = 1.0f;
            int k;
            for (k = 0; k < n; k++) in = smaller(in, at[k] + e[k][0] * x);
            return in;
        });
    }
}

/* ---- letters */
static u32 next_letter(const char **s)
{
    const u8 *p = (const u8 *)*s;
    u32 c = *p++;
    int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (more) c &= 0x3Fu >> more;
    for (; more && (*p & 0xC0) == 0x80; more--) c = c << 6 | (*p++ & 63);
    *s = (const char *)p;
    return c;
}

static const UiGlyph *glyph(int font, u32 code)
{
    const UiWeight &w = g_uiWeights[g_uiFaces[font].weight];
    const UiGlyph *g = &g_uiGlyphs[w.first];
    int a = 0, b = w.count - 1;
    if (code == 354 || code == 355) code = code == 354 ? 'T' : 't'; /* with a cedilla, Rubik has none */
    else if (code >= 536 && code <= 539) code = "SsTt"[code - 536];     /* with a comma */
    if (code >= ' ' && code <= '~' && g[code - ' '].code == code) return &g[code - ' ']; /* these come first, and none is missing */
    while (a <= b)
    {
        const int m = (a + b) / 2;
        if (g[m].code == code) return &g[m];
        if (g[m].code < code) a = m + 1;
        else b = m - 1;
    }
    return NULL;
}

/* The pairs of a letter lie next to each other */
static int kern(int font, u32 l, u32 r)
{
    static u16 from[4][129];
    static u8 known[4];
    const int which = g_uiFaces[font].weight;
    const UiWeight &w = g_uiWeights[which];
    const UiKern *const k = &g_uiKerns[w.kern];
    u32 i;
    if (l > 127 || r > 127) return 0;
    if (!known[which])
    {
        u32 c;
        for (c = i = 0; c <= 128; c++)
        {
            while (i < w.kerns && k[i].pair < c << 8) i++;
            from[which][c] = (u16)i;
        }
        known[which] = 1;
    }
    for (i = from[which][l]; i < from[which][l + 1]; i++) if ((k[i].pair & 255) == r) return k[i].by;
    return 0;
}

/* From the unit of UiGlyph::adv to 1/16 */
static int sixteenths(int font, int by) { return (by * g_uiFaces[font].size + 256) >> 9; }

int ui_knows(const char *s)
{
    while (*s) if (!glyph(UI_TITLE, next_letter(&s))) return 0;
    return 1;
}

int ui_width(int font, const char *s)
{
    u32 last = 0;
    int at = 0;
    while (*s)
    {
        const u32 c = next_letter(&s);
        const UiGlyph *g = glyph(font, c);
        if (!g) continue;
        at += sixteenths(font, kern(font, last, c)) + sixteenths(font, g->adv);
        last = c;
    }
    return (at + 15) >> 4;
}

/* A letter as it is drawn: how much of each pixel is covered, 0 to 255. They are kept until there is no room any more, then all of them go */
struct Mask { u32 key, at; s16 left, top; u16 w, h; }; /* key: 0 = free; at: in s_cover; left: from where the letter begins; top: of the first row over the line it stands on */
static int row_bytes(int w) { return (w + 15) & ~15; }
static struct { u32 mask[256], cover[20 * 1024 / 4]; } s_few __attribute__((aligned(16))); /* the numbers in the corner of a game need no more. A row of a letter is read as whole vectors */
static Mask *s_mask = (Mask *)(void *)s_few.mask;
static u8 *s_cover = (u8 *)(void *)s_few.cover;
static u32 s_masks = 64, s_maskN, s_coverAll = sizeof(s_few.cover), s_coverN, s_maskTwo;

static void masks_drop(void)
{
    memset(s_mask, 0, s_masks * sizeof(Mask));
    s_maskN = s_coverN = 0;
    s_maskTwo = (u32)s_two;
}

void ui_letters(void *mem, u32 bytes)
{
    s_masks = mem ? 1024 : 64;
    s_mask = mem ? (Mask *)mem : (Mask *)(void *)s_few.mask;
    s_cover = mem ? (u8 *)mem + s_masks * sizeof(Mask) : (u8 *)(void *)s_few.cover;
    s_coverAll = mem ? bytes - s_masks * (u32)sizeof(Mask) : (u32)sizeof(s_few.cover);
    masks_drop();
}

/* How high the letters of Rubik are: 717 a capital, 533 an x, and what is round goes 10 over that and below the line. A row of pixels that is only covered in part makes the upper and
 * the lower edge of every letter grey: so these heights are drawn as whole rows. And as long as those 10 are not a pixel themselves, round letters are as high as the others */
struct Heights
{
    float per, x, capital, round; /* pixels for a unit; how many rows an x and a capital have; what is left out */
    int   small;
};
static float height(const Heights &h, float y)
{
    if (y <= 0) return y >= -h.round ? 0 : (y + h.round) * h.per;
    if (!h.small) return y <= 717 ? y * h.capital * (1.0f / 717) : y <= 717 + h.round ? h.capital : h.capital + (y - 717 - h.round) * h.per;
    if (y <= 533) return y * h.x * (1.0f / 533);
    if (y <= 533 + h.round) return h.x;
    if (y <= 717) return h.x + (y - 533 - h.round) * (h.capital - h.x) / (717 - 533 - h.round);
    return y <= 717 + h.round ? h.capital : h.capital + (y - 717 - h.round) * h.per;
}

static Heights heights(int font, u32 code)
{
    Heights h;
    h.per = (float)g_uiFaces[font].size * s_one * (1.0f / 1024);
    h.x = floorf(533 * h.per + 0.5f);
    h.capital = floorf(717 * h.per + 0.5f);
    h.round = 10 * h.per < 0.75f ? 12.0f : 0.0f;
    h.small = (code >= 'a' && code <= 'z') || (code >= 0xDF && code < 0x100 && code != 0xF7) || (code >= 0x100 && code < 0x180 && (code >= 0x139 && code <= 0x148 ? !(code & 1) : code >= 0x179 && code <= 0x17E ? !(code & 1) : (code & 1)));
    return h;
}

/* A corner of a letter, and the pixel it is in */
struct Corner { float x, y, inX, inY; int col, line; };

/* One side of the letter, as it changes what is covered to the right of it: a[] holds for each pixel how much more is covered than of the one before it. Exact, not looked at in places */
static void side(float *a, int wide, const Corner *p, const Corner *q)
{
    float dir = 1.0f, x, y, per, col, bottom;
    if (p->y == q->y) return;
    if (p->y > q->y)
    {
        const Corner *const t = p;
        p = q;
        q = t;
        dir = -1.0f;
    }
    per = (q->x - p->x) / (q->y - p->y);
    x = p->x;
    col = p->inX;
    bottom = p->inY + 1.0f;
    a += p->line * wide + p->col; /* it goes along with the pixel the side is in */
    for (y = p->y; y < q->y; a += wide, bottom += 1.0f)
    {
        const float to = smaller(bottom, q->y), dy = to - y, next = x + per * dy, d = dir * dy, l = smaller(x, next), r = larger(x, next);
        y = to;
        x = next;
        while (l < col) col -= 1.0f, a--;
        while (l >= col + 1.0f) col += 1.0f, a++;
        if (r <= col + 1.0f)
        {
            const float mid = d * (0.5f * (l + r) - col);
            a[0] += d - mid;
            a[1] += mid;
        }
        else
        {
            const float s = 1.0f / (r - l), in = l - col, first = 0.5f * s * (1.0f - in) * (1.0f - in);
            float past = col + 2.0f, rest, *e = a + 2;
            while (past < r) past += 1.0f, e++;
            rest = r - past + 1.0f;
            rest = 0.5f * s * rest * rest; /* of the last pixel it comes into */
            a[0] += d * first;
            if (e == a + 2) a[1] += d * (1.0f - first - rest);
            else
            {
                const float two = s * (1.5f - in);
                float *k;
                a[1] += d * (two - first);
                for (k = a + 2; k < e - 1; k++) *k += d * s;
                e[-1] += d * (1.0f - (two + (past - col - 3.0f) * s) - rest);
            }
            e[0] += d * rest;
        }
    }
}

static const Mask *letter(int font, const UiGlyph *g)
{
    enum { CORNERS = 256 };
    static union { u32 u; float f; } raw[CORNERS][2];
    static Corner at[CORNERS];
    static Many m[4]; /* the pixels of the corners */
    const u32 key = (u32)(font + 1) << 16 | g->code;
    const Heights h = heights(font, g->code);
    const u8 *p = &g_uiInk[g->ink];
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, *a;
    int parts = *p++, n = 0, i, k, w, rows, wide, last[8];
    u32 slot, need;
    Mask *mask;
    if (s_maskTwo != (u32)s_two) masks_drop();
    for (slot = (key * 2654435761u) >> 20 & (s_masks - 1); s_mask[slot].key; slot = (slot + 1) & (s_masks - 1))
        if (s_mask[slot].key == key) return &s_mask[slot];
    for (i = 0; i < parts && i < 8; i++)
    {
        int c = *p++, x = (s16)(p[0] << 8 | p[1]), y = (s16)(p[2] << 8 | p[3]);
        for (p += 4;;)
        {
            if (n < CORNERS) raw[n][0].u = 0x4B400000u + (u32)x, raw[n++][1].u = 0x4B400000u + (u32)y; /* WHOLE + x, as a float */
            if (!--c) break;
            if (*p == 128) x += (s16)(p[1] << 8 | p[2]), y += (s16)(p[3] << 8 | p[4]), p += 5;
            else x += (s8)p[0], y += (s8)p[1], p += 2;
        }
        last[i] = n;
    }
    parts = i;
    for (k = 0; k < n; k++)
    {
        const float x = (raw[k][0].f - WHOLE) * h.per, y = height(h, raw[k][1].f - WHOLE);
        at[k].x = x, at[k].y = y;
        x0 = smaller(x0, x), x1 = larger(x1, x);
        y0 = smaller(y0, y), y1 = larger(y1, y);
    }
    if (!n) x0 = x1 = y0 = y1 = 0;
    x0 = below(x0);
    y1 = above(y1);
    w = (int)(above(x1) - x0);
    rows = (int)(y1 - below(y0));
    for (k = 0; k < n; k++)
    {
        Corner *const c = &at[k];
        c->x -= x0;
        c->y = y1 - c->y;
        c->inX = below(c->x);
        c->inY = below(c->y);
        m[k >> 7].f[k & 127] = c->inX + WHOLE;
        m[2 + (k >> 7)].f[k & 127] = c->inY + WHOLE;
    }
    wide = row_bytes(w);
    need = (u32)(wide * rows + (w + 2) * (rows + 1) * 4);
    if (s_maskN + s_maskN / 4 >= s_masks - 1 || s_coverN + need > s_coverAll)
    {
        masks_drop();
        slot = (key * 2654435761u) >> 20 & (s_masks - 1);
        if (need > s_coverAll) w = rows = 0;
    }
    mask = &s_mask[slot];
    mask->key = key;
    mask->at = s_coverN;
    mask->left = (s16)x0;
    mask->top = (s16)y1;
    mask->w = (u16)w;
    mask->h = (u16)rows;
    s_maskN++;
    if (!w || !rows) return mask;
    /* behind the letter there is room to work */
    a = (float *)(void *)(s_cover + s_coverN + wide * rows);
    memset(a, 0, (size_t)((w + 2) * (rows + 1)) * 4);
    for (k = 0; k < n; k++) at[k].col = whole(m[k >> 7].u[k & 127]), at[k].line = whole(m[2 + (k >> 7)].u[k & 127]);
    for (i = k = 0; i < parts; i++)
    {
        const int from = k;
        for (; k + 1 < last[i]; k++) side(a, w + 2, &at[k], &at[k + 1]);
        side(a, w + 2, &at[k++], &at[from]);
    }
    for (i = 0; i < rows; i++)
    {
        const float *const q = a + i * (w + 2);
        u8 *to = s_cover + mask->at + i * wide;
        float sum = 0;
        for (k = 0; k < w; k += 128)
        {
            const int more = w - k < 128 ? w - k : 128;
            int j;
            for (j = 0; j < more; j++) sum += q[k + j], m[0].f[j] = clamp1(__builtin_fabsf(sum)) * 255.0f + WHOLE;
            for (j = 0; j < more; j++) *to++ = (u8)m[0].u[j];
        }
        for (k = w; k < wide; k++) *to++ = 0;
    }
    s_coverN += (u32)(wide * rows + 15) & ~15u;
    return mask;
}

enum { TEXT_MOST = 160 };
int ui_text(int font, int x, int middle, u32 argb, const char *s)
{
    enum { MOST = TEXT_MOST };
    const float size = (float)g_uiFaces[font].size * s_one, base = floorf((float)middle * s_one + heights(font, 'H').capital * 0.5f + 0.5f);
    const char *p = s;
    Word *w;
    u32 last = 0;
    int at = 0, n = 0, i = 0;
    while (*p && n < MOST) if (glyph(font, next_letter(&p))) n++;
    w = step(TEXT, (float)ui_pixels(x) - size, base - size * 0.95f - 1.0f, (float)(ui_pixels(x) + ui_pixels(ui_width(font, s))) + size, base + size * 0.25f + 1.0f, 4 + (u32)n);
    if (!w) return ui_width(font, s);
    w[0].i = font;
    w[1].i = (int)base;
    w[2].u = argb;
    w[3].i = n;
    while (i < n)
    {
        const u32 code = next_letter(&s);
        const UiGlyph *const g = glyph(font, code);
        if (!g) continue;
        at += sixteenths(font, kern(font, last, code));
        last = code;
        w[4 + i++].u = (u32)(g - g_uiGlyphs) << 16 | (u16)(ui_pixels(x) + ((at * s_two + 16) >> 5));
        at += sixteenths(font, g->adv);
    }
    return (at + 15) >> 4;
}

static void draw_letter(const Mask &m, int x, int y, const Ink &k)
{
    const int wide = row_bytes(m.w), first = from_row(y) - y, end = to_row(y + m.h) - y;
    const u8 *q = s_cover + m.at + first * wide;
    int i, j;
#ifdef __ALTIVEC__
    const int in = x & 3, pieces = (in + m.w + 15) >> 4;
    if (k.a >= 256 && x >= 0 && x - in + pieces * 16 <= s_w && !(((uintptr_t)s_px | (size_t)s_w * 4) & 15))
    {
        static const Bytes TWO[4] = { /* the part of a pixel, for each of its four colours, and of the next one */
            { 0, 1, 0, 1, 0, 1, 0, 1, 2, 3, 2, 3, 2, 3, 2, 3 }, { 4, 5, 4, 5, 4, 5, 4, 5, 6, 7, 6, 7, 6, 7, 6, 7 },
            { 8, 9, 8, 9, 8, 9, 8, 9, 10, 11, 10, 11, 10, 11, 10, 11 }, { 12, 13, 12, 13, 12, 13, 12, 13, 14, 15, 14, 15, 14, 15, 14, 15 } };
        const Bytes none = vec_splat_u8(0), shift = vec_lvsr(in, (const u8 *)0), t0 = TWO[0], t1 = TWO[1], t2 = TWO[2], t3 = TWO[3], upper = UPPER;
        const Halves c = vec_sr(k.add.v, vec_splat_u16(8)), seven = vec_splat_u16(7), all = vec_sl(vec_splat_u16(1), vec_splat_u16(8)), zero = vec_splat_u16(0);
        for (i = first; i < end; i++, q += wide)
        {
            u8 *p = (u8 *)(row_at(y + i) + (x - in));
            Bytes last = none;
            for (j = 0; j < pieces; j++, p += 64)
            {
                const Bytes now = j * 16 < wide ? vec_ld(j * 16, q) : none, v = vec_perm(last, now, shift);
                last = now;
                if (vec_all_eq(v, none)) continue;
                const Halves e0 = (Halves)vec_mergeh(none, v), f0 = (Halves)vec_mergel(none, v);
                const Bytes e = (Bytes)vec_add(e0, vec_sr(e0, seven)), f = (Bytes)vec_add(f0, vec_sr(f0, seven)); /* 255 is all of it: 256 */
                const Bytes d0 = vec_ld(0, p), d1 = vec_ld(16, p), d2 = vec_ld(32, p), d3 = vec_ld(48, p);
                const Halves a0 = (Halves)vec_perm(e, e, t0), a1 = (Halves)vec_perm(e, e, t1), a2 = (Halves)vec_perm(e, e, t2), a3 = (Halves)vec_perm(e, e, t3);
                const Halves a4 = (Halves)vec_perm(f, f, t0), a5 = (Halves)vec_perm(f, f, t1), a6 = (Halves)vec_perm(f, f, t2), a7 = (Halves)vec_perm(f, f, t3);
                const Halves c0 = vec_mladd(c, a0, zero), c1 = vec_mladd(c, a1, zero), c2 = vec_mladd(c, a2, zero), c3 = vec_mladd(c, a3, zero);
                const Halves c4 = vec_mladd(c, a4, zero), c5 = vec_mladd(c, a5, zero), c6 = vec_mladd(c, a6, zero), c7 = vec_mladd(c, a7, zero);
                const Halves r0 = vec_mladd(UPPER_HALVES(d0), vec_sub(all, a0), c0), r1 = vec_mladd(LOWER_HALVES(d0), vec_sub(all, a1), c1);
                const Halves r2 = vec_mladd(UPPER_HALVES(d1), vec_sub(all, a2), c2), r3 = vec_mladd(LOWER_HALVES(d1), vec_sub(all, a3), c3);
                const Halves r4 = vec_mladd(UPPER_HALVES(d2), vec_sub(all, a4), c4), r5 = vec_mladd(LOWER_HALVES(d2), vec_sub(all, a5), c5);
                const Halves r6 = vec_mladd(UPPER_HALVES(d3), vec_sub(all, a6), c6), r7 = vec_mladd(LOWER_HALVES(d3), vec_sub(all, a7), c7);
                vec_st(vec_perm((Bytes)r0, (Bytes)r1, upper), 0, p);
                vec_st(vec_perm((Bytes)r2, (Bytes)r3, upper), 16, p);
                vec_st(vec_perm((Bytes)r4, (Bytes)r5, upper), 32, p);
                vec_st(vec_perm((Bytes)r6, (Bytes)r7, upper), 48, p);
            }
        }
        return;
    }
#endif
    for (i = first; i < end; i++, q += wide)
    {
        u32 *const p = row_at(y + i) + x;
        for (j = x < 0 ? -x : 0; j < m.w && x + j < s_w; j++) if (q[j]) mix(&p[j], k.c, (q[j] + (q[j] >> 7)) * k.a >> 8);
    }
}

static void draw_text(const Word *w)
{
    const Ink c = ink(w[2].u);
    int i;
    for (i = 0; i < w[3].i; i++)
    {
        const Mask &m = *letter(w[0].i, &g_uiGlyphs[w[4 + i].u >> 16]);
        draw_letter(m, (s16)w[4 + i].u + m.left, w[1].i - m.top, c);
    }
}

/* ---- the wall of cubes: the top of a cube is lighter, its right side darker */

/* One side of a cube with these four corners, laid onto the tile, which goes on at its other end. It is done like a letter, in the room behind them */
static void cube_side(float *tile, int pitch, const float *xy, float by)
{
    const int tw = ui_pixels(UI_WALL_W), th = ui_pixels(UI_WALL_H);
    Corner at[4];
    union { float f; u32 u; } in[4][2], first[2];
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, *a;
    int i, x, y, w, rows, left, top;
    for (i = 0; i < 4; i++)
    {
        at[i].x = xy[i * 2] * s_one, at[i].y = xy[i * 2 + 1] * s_one;
        x0 = smaller(x0, at[i].x), x1 = larger(x1, at[i].x);
        y0 = smaller(y0, at[i].y), y1 = larger(y1, at[i].y);
    }
    x0 = below(x0);
    y0 = below(y0);
    w = (int)(above(x1) - x0);
    rows = (int)(above(y1) - y0);
    first[0].f = x0 + WHOLE, first[1].f = y0 + WHOLE;
    for (i = 0; i < 4; i++)
    {
        at[i].x -= x0, at[i].y -= y0;
        at[i].inX = below(at[i].x), at[i].inY = below(at[i].y);
        in[i][0].f = at[i].inX + WHOLE, in[i][1].f = at[i].inY + WHOLE;
    }
    if (s_coverN + (u32)((w + 2) * (rows + 1)) * 4 > s_coverAll) masks_drop();
    if ((u32)((w + 2) * (rows + 1)) * 4 > s_coverAll) return;
    a = (float *)(void *)(s_cover + s_coverN);
    memset(a, 0, (size_t)((w + 2) * (rows + 1)) * 4);
    for (i = 0; i < 4; i++) at[i].col = whole(in[i][0].u), at[i].line = whole(in[i][1].u);
    for (i = 0; i < 4; i++) side(a, w + 2, &at[i], &at[(i + 1) & 3]);
    left = (whole(first[0].u) + tw) % tw;
    top = (whole(first[1].u) + th) % th;
    for (y = 0; y < rows; y++, a += w + 2)
    {
        float *const to = tile + (top + y) % th * pitch, sum = 0;
        for (i = 0, x = left; i < w; i++)
        {
            sum += a[i];
            to[x] += __builtin_fabsf(sum) * by;
            if (++x == tw) x = 0;
        }
    }
}

void ui_wall(u32 *px, int pitch)
{
    enum { HALF = UI_WALL_W / 2, EDGE = UI_WALL_H / 3 };
    const int tw = ui_pixels(UI_WALL_W), th = ui_pixels(UI_WALL_H);
    union { float *f; u32 *u; } tile;
    int i, x, y;
    tile.u = px;
    for (y = 0; y < th; y++) memset(px + y * pitch, 0, (size_t)tw * 4);
    for (i = 0; i < 2; i++) /* there are two in a tile, one half a cube further than the other */
    {
        const float x0 = (float)(i * HALF), y0 = (float)(i * EDGE) * 1.5f, half = (float)HALF, edge = (float)EDGE;
        const float up[8] = { x0 - half, y0 - edge * 0.5f, x0, y0 - edge, x0 + half, y0 - edge * 0.5f, x0, y0 };
        const float right[8] = { x0, y0, x0 + half, y0 - edge * 0.5f, x0 + half, y0 + edge * 0.5f, x0, y0 + edge };
        cube_side(tile.f, pitch, up, 12.0f);
        cube_side(tile.f, pitch, right, -26.0f);
    }
    for (y = 0; y < th; y++)
    {
        for (x = 0; x < tw; x++) tile.f[y * pitch + x] += WHOLE;
        for (x = 0; x < tw; x++)
        {
            const int sum = whole(px[y * pitch + x]);
            px[y * pitch + x] = sum > 0 ? (u32)sum * 0x01010101u : (u32)-sum << 24;
        }
    }
}

int ui_wrap(int font, const char *s, int width, char (*lines)[96], int most)
{
    char line[96] = "", word[96], both[196];
    int n = 0;
    for (;;)
    {
        size_t k = 0;
        while (*s == ' ') s++;
        while (*s && *s != ' ' && k + 1 < sizeof(word)) word[k++] = *s++;
        word[k] = 0;
        if (!k) break;
        strcpy(both, line);
        if (line[0]) strcat(both, " ");
        strcat(both, word);
        if (strlen(both) < sizeof(line) && (!line[0] || ui_width(font, both) <= width)) { strcpy(line, both); continue; }
        if (n < most) strcpy(lines[n], line);
        n++;
        strcpy(line, word);
    }
    if (line[0])
    {
        if (n < most) strcpy(lines[n], line);
        n++;
    }
    return n;
}

int ui_wrap_even(int font, const char *s, int width, char (*lines)[96], int most)
{
    const int n = ui_wrap(font, s, width, lines, most);
    int w = width;
    if (n < 2 || n > most) return n;
    while (w > width / 3 && ui_wrap(font, s, w - 16, lines, most) == n) w -= 16;
    return ui_wrap(font, s, w, lines, most);
}

/* ---- pictures */
void ui_picture(const u32 *px, int w, int h, int x, int y, int r)
{
    Word *const s = step_box(PICTURE, x, y, w, h, r, 0, 6 + 2 + 32);
    const int all = ui_pixels(w) * ui_pixels(h);
    int i;
    if (!s) return;
    memset(&s[6], 0, 8);
    memcpy(&s[6], &px, sizeof(px));
    for (i = 0; i < 32; i++) s[8 + i].u = px[all / 32 * i + i * 7]; /* for ui_sum(): another picture may come to lie at the same place in memory */
}

typedef u64 __attribute__((may_alias)) Two; /* two pixels */

static void draw_picture(const Word *s)
{
    const int x = s[0].i, y = s[1].i, w = s[2].i, h = s[3].i, r = s[4].i, from = x < 0 ? -x : 0, to = x + w > s_w ? s_w - x : w;
    const Ink all = ink(0xFFFFFFFFu);
    const u32 *px;
    int i, k;
    Many m;
    memcpy(&px, &s[6], sizeof(px));
    for (i = from_row(y) - y, px += i * w; i < to_row(y + h) - y; i++, px += w)
    {
        const int in = i < r ? r - i : i >= h - r ? i - (h - r) + 1 : 0, cut = in ? r : 0;
        u32 *const p = row_at(y + i) + x;
        if (in) corner(&m, r, in, 0.0f, all);
        for (k = 0; k < cut; k++)
        {
            const u32 part = m.u[k] & 511, l = px[k], q = px[w - 1 - k];
            if (x + k >= 0 && x + k < s_w) mix(&p[k], l & 0xFFFFFFu, part * opaque(l) >> 8);
            if (x + w - 1 - k >= 0 && x + w - 1 - k < s_w) mix(&p[w - 1 - k], q & 0xFFFFFFu, part * opaque(q) >> 8);
        }
        for (k = from > cut ? from : cut; k + 1 < to && k + 1 < w - cut; k += 2)
        {
            const u64 two = *(const Two *)&px[k];
            if (!(k & 31)) __builtin_prefetch(&px[k + 96]);
            if ((two & 0xFF000000FF000000ULL) == 0xFF000000FF000000ULL) *(Two *)&p[k] = two;
            else
            {
                mix(&p[k], px[k] & 0xFFFFFFu, opaque(px[k]));
                mix(&p[k + 1], px[k + 1] & 0xFFFFFFu, opaque(px[k + 1]));
            }
        }
        for (; k < to && k < w - cut; k++) mix(&p[k], px[k] & 0xFFFFFFu, opaque(px[k]));
    }
}

/* ---- the picture */
int ui_rows(u32 *px, int first, int rows)
{
    u32 at;
    int y;
    s_px = px;
    s_top = first;
    s_end = first + rows < s_h ? first + rows : s_h;
    if (s_end <= s_top || rows > UI_ROWS_MOST) return 0;
    for (at = 0; at < UI_ROWS_MOST; at++) s_from[at] = 0x7FFF, s_to[at] = 0;
    memset(px, 0, (size_t)(s_end - s_top) * (size_t)s_w * 4);
    for (at = 0; at < s_stepsN;)
    {
        const Step *const s = (const Step *)(const void *)&s_steps[at];
        const Word *const w = (const Word *)(const void *)(s + 1);
        const int top = from_row(s->top), end = to_row(s->end);
        at += (u32)sizeof(*s) / 4 + s->words;
        if (top >= end) continue;
        switch (s->what)
        {
        case CLEAR:   draw_clear(w); break;
        case BOX:     draw_box(w); break;
        case RING:    draw_ring(w); break;
        case LINE:    draw_line(w, top, end); break;
        case CIRCLE:  draw_circle(w, top, end); break;
        case ARC:     draw_arc(w, top, end); break;
        case POLY:    draw_poly(w, top, end); break;
        case TEXT:    draw_text(w); break;
        case PICTURE: draw_picture(w); break;
        }
        for (y = top - s_top; y < end - s_top; y++)
        {
            if (s->left < s_from[y]) s_from[y] = s->left;
            if (s->right > s_to[y]) s_to[y] = s->right;
        }
    }
    return s_end - s_top;
}

/* Smaller: the mean of all that falls into a pixel. Larger: smooth between the four around it. First across, then down: a row after the other, with the
 * colours as they lie in memory, red and blue in one number, alpha and green in the other */
static int scale_parts(int s, int d, int at, int *first, u16 *part, int most)
{
    const float f = (float)s / (float)d, mid = ((float)at + 0.5f) * f, r = larger(f, 1.0f) * 0.5f, a = mid - r, b = mid + r;
    int i, n = 0, all = 0;
    *first = (int)floorf(a);
    for (i = *first; (float)i < b && n < most; i++) part[n++] = (u16)((smaller(b, (float)i + 1.0f) - larger(a, (float)i)) / (b - a) * 256.0f + 0.5f);
    for (i = 0; i < n; i++) all += part[i];
    for (all = 256 - all, i = 0; all; i = (i + 1) % n) /* 256 in all */
        if (all > 0) part[i]++, all--;
        else if (part[i]) part[i]--, all++;
    return n;
}

void ui_scale(const u32 *src, int sw, int sh, int pitch, u32 *dst, int dw, int dh)
{
    enum { MOST = 34 };
    u32 *sum = (u32 *)malloc((size_t)dw * 4 * sizeof(u32));
    struct Column { int first, n; u16 part[MOST]; } *col = (Column *)malloc((size_t)dw * sizeof(Column));
    u16 down[MOST];
    int x, y, i, k, first;
    if (!sum || !col) memset(dst, 0, (size_t)dw * dh * 4);
    else for (x = 0; x < dw; x++) col[x].n = scale_parts(sw, dw, x, &col[x].first, col[x].part, MOST);
    for (y = 0; y < dh && sum && col; y++, dst += dw)
    {
        const int n = scale_parts(sh, dh, y, &first, down, MOST);
        memset(sum, 0, (size_t)dw * 4 * sizeof(u32));
        for (i = 0; i < n; i++)
        {
            const int line = first + i;
            const u32 *p = src + (line < 0 ? 0 : line >= sh ? sh - 1 : line) * pitch, by = down[i];
            u32 *s = sum;
            for (x = 0; x < dw; x++, s += 4)
            {
                const Column *c = &col[x];
                u32 rb = 0, ag = 0;
                for (k = 0; k < c->n; k++)
                {
                    const int at = c->first + k;
                    const u32 v = p[at < 0 ? 0 : at >= sw ? sw - 1 : at], part = c->part[k];
                    rb += (v & 0xFF00FFu) * part;
                    ag += (v >> 8 & 0xFF00FFu) * part;
                }
                s[0] += (ag >> 16) * by; s[1] += (rb >> 16) * by; s[2] += (ag & 0xFFFFu) * by; s[3] += (rb & 0xFFFFu) * by;
            }
        }
        for (x = 0; x < dw; x++)
        {
            const u32 *s = &sum[x * 4], half = 0x8000u;
            dst[x] = (s[0] + half) >> 16 << 24 | (s[1] + half) >> 16 << 16 | (s[2] + half) >> 16 << 8 | (s[3] + half) >> 16;
        }
    }
    free(sum);
    free(col);
}
