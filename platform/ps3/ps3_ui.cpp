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

static u32 *s_px;
static int s_w, s_h;
static int s_solid; /* nothing shows through the picture */

void ui_target(u32 *px, int w, int h) { s_px = px; s_w = w; s_h = h; s_solid = 0; }

static float clamp1(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

/* a: 0 to 256, how much of the pixel is covered, with the alpha of the colour in it */
static void mix(u32 *p, u32 c, u32 a)
{
    const u32 d = *p, da = d >> 24;
    if (!a) return;
    if (a >= 256) *p = c | 0xFF000000u;
    else if (da == 255)
    {
        u32 rb = d & 0xFF00FFu, g = d & 0x00FF00u;
        rb += (((c & 0xFF00FFu) - rb) * a) >> 8;
        g  += (((c & 0x00FF00u) - g) * a) >> 8;
        *p = 0xFF000000u | (rb & 0xFF00FFu) | (g & 0x00FF00u);
    }
    else
    {
        /* what is below shows the game */
        const u32 under = da * (256 - a) >> 8, over = a * 255 >> 8, all = under + over;
        u32 r = 0, i;
        if (!all) return;
        for (i = 0; i < 24; i += 8) r |= (((c >> i & 255) * over + (d >> i & 255) * under) / all) << i;
        *p = all << 24 | r;
    }
}

static u32 opaque(u32 argb) { return (argb >> 24) + (argb >> 31); }

/* A colour as the shapes use it. On the PPU a number gets from the float side to the integer side and back only through memory, which takes longer than
 * to mix a pixel: so the loops below count in floats, and what is covered completely does without a conversion */
struct Ink { u32 c, a; float f; };
static Ink ink(u32 argb)
{
    Ink k;
    k.c = argb & 0xFFFFFFu;
    k.a = opaque(argb);
    k.f = (float)k.a;
    return k;
}

static void dot(int x, int y, const Ink &k, float cover)
{
    if (cover > 0.0f && x >= 0 && y >= 0 && x < s_w && y < s_h) mix(&s_px[y * s_w + x], k.c, cover >= 1.0f ? k.a : (u32)(cover * k.f + 0.5f));
}

/* Pixels in a row, all of them solid and all covered the same */
static void span_mix(u32 *p, u32 *end, u32 c, u32 a)
{
#ifdef __ALTIVEC__
    typedef __vector unsigned char Bytes;
    typedef __vector unsigned short Halves;
    if (end - p >= 12)
    {
        const Bytes none = vec_splat_u8(0);
        const Halves eight = vec_splat_u16(8);
        union { u16 h[8]; Halves v; } add, keep;
        int i;
        for (i = 0; i < 8; i++)
        {
            add.h[i] = (u16)((i & 3 ? c >> (24 - (i & 3) * 8) & 255 : 255) * a);
            keep.h[i] = (u16)(256 - a);
        }
        const Halves plus = add.v, times = keep.v;
        for (; (uintptr_t)p & 15; p++) mix(p, c, a);
        for (; end - p >= 8; p += 8)
        {
            const Bytes v = vec_ld(0, (const u8 *)p), w = vec_ld(16, (const u8 *)p);
            Halves v0, v1, w0, w1;
            if (!((uintptr_t)p & 127)) __builtin_prefetch(p + 160);
            v0 = vec_mladd((Halves)vec_mergeh(none, v), times, plus);
            v1 = vec_mladd((Halves)vec_mergel(none, v), times, plus);
            w0 = vec_mladd((Halves)vec_mergeh(none, w), times, plus);
            w1 = vec_mladd((Halves)vec_mergel(none, w), times, plus);
            vec_st(vec_packsu(vec_sr(v0, eight), vec_sr(v1, eight)), 0, (u8 *)p);
            vec_st(vec_packsu(vec_sr(w0, eight), vec_sr(w1, eight)), 16, (u8 *)p);
        }
    }
#endif
    for (; p < end; p++) mix(p, c, a);
}

static void span_fill(u32 *p, u32 *end, u32 c)
{
#ifdef __ALTIVEC__
    if (end - p >= 12)
    {
        const union { u32 w[4]; __vector unsigned int v; } all = { { c, c, c, c } };
        const __vector unsigned int v = all.v;
        for (; (uintptr_t)p & 15; p++) *p = c;
        for (; end - p >= 8; p += 8)
        {
            vec_st(v, 0, p);
            vec_st(v, 16, p);
        }
    }
#endif
    for (; p < end; p++) *p = c;
}

static void span(int x0, int x1, int y, const Ink &k)
{
    u32 *p, *end;
    if (y < 0 || y >= s_h) return;
    if (x0 < 0) x0 = 0;
    if (x1 > s_w) x1 = s_w;
    if (x0 >= x1) return;
    p = &s_px[y * s_w + x0];
    end = p + (x1 - x0);
    if (k.a >= 256) span_fill(p, end, k.c | 0xFF000000u);
    else if (s_solid) span_mix(p, end, k.c, k.a);
    else for (const u32 c = k.c, a = k.a; p < end; p++) mix(p, c, a);
}

/* A row that is about to be written completely does not have to be read from memory first */
static void fresh_row(u32 *p)
{
#ifdef __PPU__
    int x;
    if (((uintptr_t)p | (size_t)s_w * 4) & 127) return;
    for (x = 0; x < s_w; x += 32) __asm__ volatile("dcbz 0,%0" : : "r"(p + x) : "memory");
#else
    (void)p;
#endif
}

typedef u64 __attribute__((may_alias)) Two; /* two pixels */

void ui_clear(u32 argb)
{
    int y;
    for (y = 0; y < s_h; y++)
    {
        u32 *p = &s_px[y * s_w];
        fresh_row(p);
        span_fill(p, p + s_w, argb);
    }
    s_solid = argb >> 24 == 255;
}

/* ---- the wall of cubes: the top of a cube is lighter, its right side darker. It repeats every 166 x 288 pixels */
enum { TW = 166, TH = 288, HALF = TW / 2, EDGE = 96, TOP = 12, SIDE = -26 };

static int wall_at(float u, float v)
{
    static const float X[2][4] = { { -TW, 0, TW, 2 * TW }, { HALF - TW, HALF, HALF + TW, HALF + 2 * TW } }, Y[4] = { 0, EDGE * 3 / 2, EDGE * 3, EDGE * 9 / 2 };
    int r, c, sum = 0;
    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++)
        {
            const float dx = u - X[r & 1][c], dy = v - Y[r], slope = dx * ((float)EDGE * 0.5f / (float)HALF);
            if (fabsf(slope) + fabsf(dy + (float)EDGE * 0.5f) < (float)EDGE * 0.5f) sum += TOP;
            else if (dx >= 0.0f && dx < (float)HALF && dy >= -slope && dy < (float)EDGE - slope) sum += SIDE;
        }
    return sum;
}

/* What each pixel of it is. One look at the middle does, but for those with another side next to them: there 16 of them */
static void wall_make(s8 *tile)
{
    static s8 mid[TW * TH];
    float u, v;
    int x, y, i, k;
    for (y = 0, v = 0.5f; y < TH; y++, v += 1.0f)
        for (x = 0, u = 0.5f; x < TW; x++, u += 1.0f) mid[y * TW + x] = (s8)wall_at(u, v);
    for (y = 0, v = 0.0f; y < TH; y++, v += 1.0f)
        for (x = 0, u = 0.0f; x < TW; x++, u += 1.0f)
        {
            const s8 here = mid[y * TW + x];
            int same = 1, sum = 0;
            for (i = -1; i <= 1; i++)
                for (k = -1; k <= 1; k++) same &= mid[(y + i + TH) % TH * TW + (x + k + TW) % TW] == here;
            if (!same) for (k = 0; k < 16; k++)
            {
                static const float AT[4] = { 0.125f, 0.375f, 0.625f, 0.875f };
                sum += wall_at(u + AT[k & 3], v + AT[k >> 2]);
            }
            tile[y * TW + x] = same ? here : (s8)(sum / 16);
        }
}

void ui_wall(u32 rgb)
{
    static s8 tile[TW * TH];
    static int made;
    u32 lut[TOP - SIDE + 1];
    int x, y, i;
    if (!made) wall_make(tile);
    made = 1;
    s_solid = 1;
    for (i = SIDE; i <= TOP; i++)
    {
        u32 p = rgb | 0xFF000000u;
        mix(&p, i < 0 ? 0x000000u : 0xFFFFFFu, (u32)(i < 0 ? -i : i));
        lut[i - SIDE] = p;
    }
    for (y = 0; y < s_h; y++)
    {
        const s8 *t = &tile[(y % TH) * TW];
        u32 *p = &s_px[y * s_w], part[2 * TW] __attribute__((aligned(16))); /* the row, twice, until it repeats: 83 times 4 pixels */
        for (i = 0; i < TW; i++) part[i] = part[TW + i] = lut[t[i] - SIDE];
        fresh_row(p);
        x = i = 0;
#ifdef __ALTIVEC__
        if (!((uintptr_t)p & 15)) for (; x + 4 <= s_w; x += 4)
        {
            vec_st(vec_ld(0, &part[i]), 0, p + x);
            if ((i += 4) == 2 * TW) i = 0;
        }
#endif
        for (; x < s_w; x++)
        {
            p[x] = part[i];
            if (++i == 2 * TW) i = 0;
        }
    }
}

/* ---- shapes */
void ui_box(int x, int y, int w, int h, int r, u32 argb)
{
    const Ink c = ink(argb);
    int i, k;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (i = 0; i < h; i++)
    {
        const int in = i < r ? r - i : i >= h - r ? i - (h - r) + 1 : 0; /* rows into the corner */
        const float dy = in ? (float)in - 0.5f : 0.0f;
        float dx = in ? (float)r - 0.5f : 0.0f;
        if (!in)
        {
            span(x, x + w, y + i, c);
            continue;
        }
        for (k = 0; k < r; k++, dx -= 1.0f)
        {
            const float cover = clamp1((float)r + 0.5f - sqrtf(dx * dx + dy * dy));
            dot(x + k, y + i, c, cover);
            dot(x + w - 1 - k, y + i, c, cover);
        }
        span(x + r, x + w - r, y + i, c);
    }
}

void ui_ring(int x, int y, int w, int h, int r, int thick, u32 argb)
{
    const Ink c = ink(argb);
    const float full = (float)r + 0.5f, empty = (float)(r - thick) + 0.5f;
    int i, k;
    for (i = 0; i < h; i++)
    {
        const int in = i < r ? r - i : i >= h - r ? i - (h - r) + 1 : 0;
        const int edge = i < thick || i >= h - thick;
        const float dy = in ? (float)in - 0.5f : 0.0f;
        float dx = full - 1.0f;
        if (!in)
        {
            span(x, x + thick, y + i, c);
            span(x + w - thick, x + w, y + i, c);
            continue;
        }
        for (k = 0; k < r; k++, dx -= 1.0f)
        {
            const float d = sqrtf(dx * dx + dy * dy), cover = clamp1(full - d) - clamp1(empty - d);
            dot(x + k, y + i, c, cover);
            dot(x + w - 1 - k, y + i, c, cover);
        }
        if (edge) span(x + r, x + w - r, y + i, c);
    }
}

/* The pixels of a row from x0 to x1, those from in0 to in1 covered completely, the others as cover(x of the middle) says */
template <class Cover> static void row(int y, float x0, float x1, float in0, float in1, const Ink &c, Cover cover)
{
    int k = (int)ceilf(x0 - 0.5f), a, b;
    const int end = (int)floorf(x1 - 0.5f) + 1;
    float x = (float)k + 0.5f;
    if (y < 0 || y >= s_h || k >= end) return;
    a = b = end;
    if (in1 - in0 > 1.0f)
    {
        a = (int)ceilf(in0 - 0.5f);
        b = (int)floorf(in1 - 0.5f) + 1;
        if (a < k) a = k;
        if (b > end) b = end;
        if (a >= b) a = b = end;
    }
    for (; k < a; k++, x += 1.0f) dot(k, y, c, cover(x));
    if (a == b) return;
    span(a, b, y, c);
    for (k = b, x = (float)k + 0.5f; k < end; k++, x += 1.0f) dot(k, y, c, cover(x));
}

/* What of the row at y is not further than r from a line from 0, 0 to vx, vy */
static int line_row(float y, float vx, float vy, float r, float *from, float *to)
{
    const float len = vx * vx + vy * vy, q = y - vy;
    float a = 1e9f, b = -1e9f;
    if (r <= 0.0f) return 0;
    if (y > -r && y < r)
    {
        const float s = sqrtf(r * r - y * y);
        a = -s;
        b = s;
    }
    if (q > -r && q < r)
    {
        const float s = sqrtf(r * r - q * q);
        a = fminf(a, vx - s);
        b = fmaxf(b, vx + s);
    }
    if (vy > 0.01f || vy < -0.01f)
    {
        const float side = r * sqrtf(len) / vy, mid = y * vx / vy;
        int i;
        for (i = 0; i < 2; i++)
        {
            const float x = i ? mid + side : mid - side, t = x * vx + y * vy;
            if (t < 0.0f || t > len) continue;
            a = fminf(a, x);
            b = fmaxf(b, x);
        }
    }
    *from = a;
    *to = b;
    return a < b;
}

void ui_line(float x0, float y0, float x1, float y1, float thick, u32 argb)
{
    const Ink c = ink(argb);
    const float r = thick * 0.5f, vx = x1 - x0, vy = y1 - y0, len = vx * vx + vy * vy, per = len > 0.0f ? 1.0f / len : 0.0f;
    const int ay = (int)floorf(fminf(y0, y1) - r - 1.0f), by = (int)ceilf(fmaxf(y0, y1) + r + 1.0f);
    float py = (float)ay + 0.5f - y0;
    int y;
    for (y = ay; y < by; y++, py += 1.0f)
    {
        float a, b, ina = 0.0f, inb = 0.0f;
        if (!line_row(py, vx, vy, r + 0.5f, &a, &b)) continue;
        if (!line_row(py, vx, vy, r - 0.5f, &ina, &inb)) ina = inb = 0.0f;
        row(y, x0 + a, x0 + b, x0 + ina, x0 + inb, c, [=](float x)
        {
            const float px = x - x0, t = clamp1((px * vx + py * vy) * per), dx = px - vx * t, dy = py - vy * t;
            return clamp1(r + 0.5f - sqrtf(dx * dx + dy * dy));
        });
    }
}

void ui_circle(float x, float y, float r, float thick, u32 argb)
{
    const Ink c = ink(argb);
    const float out = thick > 0.0f ? r + thick * 0.5f : r, in = thick > 0.0f ? r - thick * 0.5f : -1.0f;
    const int top = (int)floorf(y - out - 1.0f), bottom = (int)ceilf(y + out + 1.0f);
    float dy = (float)top + 0.5f - y;
    int i;
    for (i = top; i < bottom; i++, dy += 1.0f)
    {
        const float q = dy * dy, any = (out + 0.5f) * (out + 0.5f) - q, all = out > 0.5f && in <= 0.0f ? (out - 0.5f) * (out - 0.5f) - q : 0.0f;
        const float a = any > 0.0f ? sqrtf(any) : 0.0f, b = all > 0.0f ? sqrtf(all) : 0.0f;
        if (a > 0.0f) row(i, x - a, x + a, x - b, x + b, c, [=](float at)
        {
            const float d = sqrtf((at - x) * (at - x) + q);
            return clamp1(out + 0.5f - d) - (in > 0.0f ? clamp1(in + 0.5f - d) : 0.0f);
        });
    }
}

/* From one angle to another, both between -89 and 89, 0 is up */
void ui_arc(float x, float y, float r, float thick, float from, float to, u32 argb)
{
    const Ink c = ink(argb);
    const float half = thick * 0.5f, in = r - half, out = r + half;
    const float fc = cosf(from * 0.0174532925f), fs = sinf(from * 0.0174532925f), tc = cosf(to * 0.0174532925f), ts = sinf(to * 0.0174532925f);
    const int top = (int)floorf(y - out - 1.0f), bottom = (int)ceilf(y - fminf(fc, tc) * in + 2.0f);
    float dy = (float)top + 0.5f - y;
    int i, side;
    for (i = top; i < bottom; i++, dy += 1.0f)
    {
        const float q = dy * dy;
        const float far2 = (out + 0.5f) * (out + 0.5f) - q, near2 = (in - 0.5f) * (in - 0.5f) - q, farAll2 = (out - 0.5f) * (out - 0.5f) - q, nearAll2 = (in + 0.5f) * (in + 0.5f) - q;
        const float far = far2 > 0.0f ? sqrtf(far2) : 0.0f, near = near2 > 0.0f ? sqrtf(near2) : 0.0f, farAll = farAll2 > 0.0f ? sqrtf(farAll2) : 0.0f, nearAll = nearAll2 > 0.0f ? sqrtf(nearAll2) : 0.0f;
        /* where the row comes over the line of one angle and of the other, half a pixel around it */
        const float a = (-0.5f - dy * fs) / fc, aAll = (0.5f - dy * fs) / fc, b = (0.5f - dy * ts) / tc, bAll = (-0.5f - dy * ts) / tc;
        const auto cover = [=](float at)
        {
            const float dx = at - x;
            return clamp1(half + 0.5f - fabsf(sqrtf(dx * dx + q) - r)) * clamp1(dx * fc + dy * fs + 0.5f) * clamp1(0.5f - dx * tc - dy * ts);
        };
        if (far <= 0.0f) continue;
        if (near <= 0.0f)
        {
            /* above the hole: one piece. Its middle may still be next to the hole */
            const float lo = fmaxf(-far, a), hi = fminf(far, b);
            if (nearAll <= 0.0f) row(i, x + lo, x + hi, x + fmaxf(-farAll, aAll), x + fminf(farAll, bAll), c, cover);
            else row(i, x + lo, x + hi, 0.0f, 0.0f, c, cover);
        }
        else for (side = -1; side <= 1; side += 2)
        {
            const float lo = fmaxf(side < 0 ? -far : near, a), hi = fminf(side < 0 ? -near : far, b);
            row(i, x + lo, x + hi, x + fmaxf(side < 0 ? -farAll : nearAll, aAll), x + fminf(side < 0 ? -nearAll : farAll, bAll), c, cover);
        }
    }
}

/* Convex, clockwise, at most 16 corners */
void ui_poly(const float *xy, int n, u32 argb)
{
    const Ink c = ink(argb);
    float ay = 1e9f, by = -1e9f, e[16][3], at[16];
    int y, i, y0, y1;
    for (i = 0; i < n; i++)
    {
        const float *p = &xy[i * 2], *q = &xy[(i + 1) % n * 2], ex = q[0] - p[0], ey = q[1] - p[1], per = 1.0f / sqrtf(ex * ex + ey * ey);
        e[i][0] = -ey * per;
        e[i][1] = ex * per;
        e[i][2] = (ey * p[0] - ex * p[1]) * per + 0.5f; /* how far inside of this edge */
        ay = fminf(ay, p[1]); by = fmaxf(by, p[1]);
    }
    y0 = (int)ay - 1; y1 = (int)by + 2;
    for (y = y0; y < y1; y++)
    {
        const float py = (float)y + 0.5f;
        float a = -1e6f, b = 1e6f, aAll = -1e6f, bAll = 1e6f;
        for (i = 0; i < n; i++)
        {
            const float k = e[i][0];
            at[i] = e[i][1] * py + e[i][2];
            if (k > 0.001f) { a = fmaxf(a, -at[i] / k); aAll = fmaxf(aAll, (1.0f - at[i]) / k); }
            else if (k < -0.001f) { b = fminf(b, -at[i] / k); bAll = fminf(bAll, (1.0f - at[i]) / k); }
            else if (at[i] <= 0.0f) a = 1e6f;
            else if (at[i] < 1.0f) aAll = 1e6f;
        }
        if (a >= b) continue;
        row(y, a, b, aAll, bAll, c, [&](float x)
        {
            float in = 1.0f;
            int k;
            for (k = 0; k < n; k++) in = fminf(in, at[k] + e[k][0] * x);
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
    const UiGlyph *g = &g_uiGlyphs[g_uiFaces[font].first];
    int a = 0, b = g_uiFaces[font].count - 1;
    if (code == 354 || code == 355) code = code == 354 ? 'T' : 't'; /* with a cedilla, Rubik has none */
    else if (code >= 536 && code <= 539) code = "SsTt"[code - 536];     /* with a comma */
    while (a <= b)
    {
        const int m = (a + b) / 2;
        if (g[m].code == code) return &g[m];
        if (g[m].code < code) a = m + 1;
        else b = m - 1;
    }
    return NULL;
}

static int kern(int font, u32 l, u32 r)
{
    const UiKern *k = &g_uiKerns[g_uiFaces[font].kern];
    const u32 pair = l << 8 | r;
    int a = 0, b = g_uiFaces[font].kerns - 1;
    if (l > 127 || r > 127) return 0;
    while (a <= b)
    {
        const int m = (a + b) / 2;
        if (k[m].pair == pair) return k[m].by;
        if (k[m].pair < pair) a = m + 1;
        else b = m - 1;
    }
    return 0;
}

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
        at += kern(font, last, c) + g->adv;
        last = c;
    }
    return (at + 15) >> 4;
}

int ui_text(int font, int x, int middle, u32 argb, const char *s)
{
    const u32 a = opaque(argb), c = argb & 0xFFFFFFu;
    const int base = middle + (g_uiFaces[font].size * 7 + 10) / 20; /* a capital letter is 0.7 of the size high */
    u32 last = 0, cover[16];
    int at = 0, i, k;
    for (i = 0; i < 16; i++) cover[i] = (u32)i * 17 * a / 255;
    while (*s)
    {
        const u32 code = next_letter(&s);
        const UiGlyph *g = glyph(font, code);
        const u8 *bits;
        int px, py;
        if (!g) continue;
        at += kern(font, last, code);
        bits = &g_uiBits[g->bits];
        px = x + ((at + 8) >> 4) + g->left;
        py = base - g->top;
        for (i = 0; i < g->h; i++, bits += (g->w + 1) / 2)
        {
            u32 *p = &s_px[(py + i) * s_w + px];
            if (py + i < 0 || py + i >= s_h) continue;
            for (k = 0; k < g->w; k += 2)
            {
                const u32 two = bits[k >> 1];
                if (!two) continue;
                if (two >> 4 && px + k >= 0 && px + k < s_w) mix(&p[k], c, cover[two >> 4]);
                if (two & 15 && px + k + 1 >= 0 && px + k + 1 < s_w) mix(&p[k + 1], c, cover[two & 15]);
            }
        }
        at += g->adv;
        last = code;
    }
    return (at + 15) >> 4;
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
    const int from = x < 0 ? -x : 0, to = x + w > s_w ? s_w - x : w;
    int i, k;
    for (i = 0; i < h; i++, px += w)
    {
        const int in = i < r ? r - i : i >= h - r ? i - (h - r) + 1 : 0, cut = in ? r : 0;
        const float dy = in ? (float)in - 0.5f : 0.0f;
        float dx = in ? (float)r - 0.5f : 0.0f;
        u32 *p;
        if (y + i < 0 || y + i >= s_h) continue;
        for (k = 0; k < cut; k++, dx -= 1.0f)
        {
            const float cover = clamp1((float)r + 0.5f - sqrtf(dx * dx + dy * dy));
            dot(x + k, y + i, ink(px[k]), cover);
            dot(x + w - 1 - k, y + i, ink(px[w - 1 - k]), cover);
        }
        p = &s_px[(y + i) * s_w + x];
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

/* Smaller: the mean of all that falls into a pixel. Larger: smooth between the four around it. First across, then down: a row after the other, with the
 * colours as they lie in memory, red and blue in one number, alpha and green in the other */
static int scale_parts(int s, int d, int at, int *first, u16 *part, int most)
{
    const float f = (float)s / (float)d, mid = ((float)at + 0.5f) * f, r = fmaxf(f, 1.0f) * 0.5f, a = mid - r, b = mid + r;
    int i, n = 0, all = 0;
    *first = (int)floorf(a);
    for (i = *first; (float)i < b && n < most; i++) part[n++] = (u16)((fminf(b, (float)i + 1.0f) - fmaxf(a, (float)i)) / (b - a) * 256.0f + 0.5f);
    for (i = 0; i < n; i++) all += part[i];
    part[n / 2] = (u16)(part[n / 2] + 256 - all); /* 256 in all */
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
