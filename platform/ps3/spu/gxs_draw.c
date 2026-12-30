// HarissaCube PS3 Port - the graphics front end on an SPE: drawing, as cx_gx_hw_draw() and gx_vs_begin()
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs_draw.h"
#include "gxs_regs.h"

/*
 * Registers of the RSX are only written when they change, and draw_flush() comes before the first one that does: so draws with the same
 * state become one batch by themselves.
 */

/* Rows of the vertex constants, CX_VS_* in cx_gx.h */
enum { ROW_NORMALS = 64, ROW_LIGHTS = 96, ROW_POST = 136, ROW_COLOURS = 160, ROW_PROJECTION = 164, ROW_VIEWPORT = 166, ROW_MATRICES = 168, ROW_DECODE = 176, ROWS = 204 };

u32 g_open;
u32 g_want, g_why, g_touched;
GxsWork g_work ALIGNED(128);

/* ---- vertex constants ---- */

static W s_rows[ROWS];                          /* what the RSX has */
static W s_misc[ROW_DECODE - ROW_POST];         /* the ones made of registers, as they should be */
static u32 s_dirty[8];                          /* one bit for each row that may be another one */
static u32 s_known;                             /* 0: nobody knows what the RSX has */

/* n <= 32 */
static inline void mark_rows(u32 first, u32 n)
{
    const u32 set = 0xFFFFFFFFu << (32 - n), w = first >> 5, shift = first & 31;
    s_dirty[w] |= set >> shift;
    if (shift) s_dirty[w + 1] |= set << (32 - shift);
}

void draw_xf(u32 at, u32 words)
{
    const u32 end = at + words;
    if (at < 0x100) mark_rows(at >> 2, ((end > 0x100 ? 0x100 : end) + 3 - (at & ~3u)) >> 2);
    else if (at < 0x460 && end > 0x400)
    {
        const u32 first = at < 0x400 ? 0 : (at - 0x400) / 3, last = (end > 0x460 ? 0x5F : end - 0x401) / 3;
        mark_rows(ROW_NORMALS + first, last - first + 1);
    }
    else if (at < 0x680 && end > 0x600)
    {
        const u32 first = at < 0x600 ? 0 : (at - 0x600) >> 4, last = end > 0x680 ? 7 : (end - 0x601) >> 4;
        u32 i;
        for (i = first; i <= last; i++) mark_rows(ROW_LIGHTS + 5 * i, 5);
    }
    else return;
    g_new |= NEW_ROWS;
}

/* The four bytes as colours from 0 to 1 */
static W rgba(u32 v)
{
    const double k = 1.0 / 255.0;
    const F f = { (float)((double)(v >> 24) * k), (float)((double)(v >> 16 & 255) * k), (float)((double)(v >> 8 & 255) * k), (float)((double)(v & 255) * k) };
    return (W)f;
}

static W row(u32 r)
{
    static const V three = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 128, 128, 128, 128 };
    if (r < ROW_NORMALS) return ((const W *)g_gx.xf)[r];
    if (r < ROW_LIGHTS) return spu_shuffle((W)bytes_at((const u8 *)&g_gx.xf[0x400 + 3 * (r - ROW_NORMALS)]), spu_splats(0u), three);
    if (r < ROW_POST)
    {
        const u32 i = (r - ROW_LIGHTS) / 5, k = (r - ROW_LIGHTS) - 5 * i, *l = &g_gx.xf[0x600 + 16 * i];
        return k ? spu_shuffle((W)bytes_at((const u8 *)&l[1 + 3 * k]), spu_splats(0u), three) : rgba(l[3]);
    }
    return r < ROW_DECODE ? s_misc[r - ROW_POST] : g_decode[r - ROW_DECODE];
}

static void rows_send(void)
{
    static W now[8];
    u32 w, first = 0, n = 0;
    for (w = 0; w < 7; w++)
    {
        u32 set = s_dirty[w];
        s_dirty[w] = 0;
        while (set)
        {
            const u32 bit = spu_extract(spu_cntlz(spu_promote(set, 0)), 0), r = 32 * w + bit;
            const W v = row(r);
            set &= ~(0x80000000u >> bit);
            if (s_known && same(v, s_rows[r])) continue;
            if (n == 8 || (n && r != first + n))
            {
                u32 *p;
                rsx_change();
                p = cmd(34);
                p[0] = head(R_VP_CONSTANTS, 4 * n + 1);
                p[1] = first;
                g_cmd = rows_out(p + 2, now, n);
                n = 0;
            }
            if (!n) first = r;
            now[n++] = s_rows[r] = v;
        }
    }
    if (n)
    {
        u32 *p;
        rsx_change();
        p = cmd(34);
        p[0] = head(R_VP_CONSTANTS, 4 * n + 1);
        p[1] = first;
        g_cmd = rows_out(p + 2, now, n);
        g_touched |= GXS_TOUCHED_CONSTANTS;
    }
    s_known = 1;
}

/* ---- registers of the transform unit ---- */

static W s_vertexKey;           /* what the vertex program is made of */
static u32 s_proj;              /* proj_of() */
static u32 s_scaleZ, s_offsetZ; /* of the viewport, bits of floats */

static inline void misc(u32 r, W v)
{
    if (same(s_misc[r - ROW_POST], v)) return;
    s_misc[r - ROW_POST] = v;
    mark_rows(r, 1);
    g_new |= NEW_ROWS;
}

/* cx_gx_vs_matidx() */
static void matrix_numbers(void)
{
    const u32 a = g_gx.xfHigh[0x18], b = g_gx.xfHigh[0x19];
    const W n0 = { a & 63, a >> 6 & 63, a >> 12 & 63, a >> 18 & 63 }, n1 = { a >> 24 & 63, b & 63, b >> 6 & 63, b >> 12 & 63 }, n2 = { b >> 18 & 63, 0, 0, 0 };
    misc(ROW_MATRICES, (W)spu_convtf(n0, 0));
    misc(ROW_MATRICES + 1, (W)spu_convtf(n1, 0));
    misc(ROW_MATRICES + 2, (W)spu_convtf(n2, 0));
}

static inline float xf_float(u32 at) { return number(g_gx.xfHigh[at]); }

/* a * b + c with one rounding */
static inline float sum_of(float a, float b, float c) { return (float)((double)a * (double)b + (double)c); }

/* cx_gx_vs_setup() */
static void vertex_setup(void)
{
    static const W FIRST = { 0, 1, 2, 3 }, SECOND = { 4, 5, 6, 7 };
    const u32 *x = g_gx.xfHigh, dual = x[0x12] & 1, ortho = x[0x26] & 1, offset = g_gx.bp[0x59];
    const W *const info = (const W *)&x[0x40], kinds = spu_splats(0x3FFFFu);
    u32 gens = x[0x3F] & 15, post = 0, i, j;
    if (gens > 8) gens = 8;
    if (dual)
        for (i = 0; i < gens; i++) post |= (x[0x50 + i] >> 8 & 1) << i;
    {
        const W n = spu_splats(gens), a = { g_form.inputs, gens | (x[9] & 3) << 8, dual | ortho << 1 | (g_gx.cp[0x50] & 1) << 2, post };
        const W b = { x[0xE] & 0x7FFF, x[0xF] & 0x7FFF, x[0x10] & 0x7FFF, x[0x11] & 0x7FFF };
        const W t0 = spu_and(spu_and(info[0], kinds), spu_cmpgt(n, FIRST)), t1 = spu_and(spu_and(info[1], kinds), spu_cmpgt(n, SECOND));
        const W key = mix(mix(mix(mix(mix_first(2), a), b), t0), t1);
        if (!same(key, s_vertexKey))
        {
            /* which texture coordinates are divided by their q? */
            const u32 *const t = &x[0x40];
            u32 m = 0;
            for (i = 0; i < gens; i++)
            {
                const u32 type = t[i] >> 4 & 7, from = t[i] >> 12 & 7;
                if (type == 1) m |= (from < i ? m >> from & 1 : 0) << i; /* a copy of that one, with its q */
                else if (type - 2 > 1) m |= (t[i] >> 1 & 1) << i;
            }
            s_proj = dual ? 0xFF : m;
            s_vertexKey = key;
        }
    }
    if (dual) /* nobody else reads them */
        for (i = 0; i < 8; i++)
        {
            const u32 base = 0x500 + (x[0x50 + i] & 63) * 4;
            for (j = 0; j < 3; j++) misc(ROW_POST + 3 * i + j, base + 4 * j + 4 <= 0x600 ? *(const W *)&g_gx.xf[base + 4 * j] : spu_splats(0u));
        }
    misc(ROW_COLOURS, rgba(x[0xC]));
    misc(ROW_COLOURS + 1, rgba(x[0xD]));
    misc(ROW_COLOURS + 2, rgba(x[0xA]));
    misc(ROW_COLOURS + 3, rgba(x[0xB]));
    {
        const float wide = (g_rsx.modes & GXS_MODE_WIDE) && !ortho ? 0.75f : 1.0f, across = number(0x3B4CCCCDu), down = number(0x3B783E10u); /* 2 / 640, 2 / 528 */
        const float left = (float)((double)xf_float(0x1D) - (double)((offset & 0x3FF) * 2)), top = (float)((double)xf_float(0x1E) - (double)((offset >> 10 & 0x3FF) * 2));
        const F size = { times(xf_float(0x1A), across), sum_of(left, across, -1.0f), times(-xf_float(0x1B), down), sum_of(-top, down, 1.0f) };
        const W p0 = { bits(times(xf_float(0x20), wide)), bits(times(xf_float(0x21), wide)), x[0x22], x[0x23] }, p1 = { x[0x24], x[0x25], 0, 0 };
        const W z = { bits(times(xf_float(0x1C), number(0x33800000u))), bits(times(xf_float(0x1F), number(0x33800000u))), 0x7FC00000u, 0 };
        misc(ROW_PROJECTION, p0);
        misc(ROW_PROJECTION + 1, p1);
        misc(ROW_VIEWPORT, (W)size);
        misc(ROW_VIEWPORT + 1, z);
    }
    s_scaleZ = bits(times(xf_float(0x1C), number(0x33800001u)));
    s_offsetZ = bits(times(xf_float(0x1F), number(0x33800001u)));
    matrix_numbers();
}

/* ---- the state of a draw ---- */

static u32 s_vat = ~0u;         /* the one that is taken apart */
static W s_layout[2], s_formKey;
static u32 s_formKnown, s_pixelNew; /* s_pixelNew: another program, or other textures than the last draw had */
static u32 s_stamp, s_frame, s_inval, s_objects;
static u32 s_skip;              /* there is no program: nothing can be drawn */

/* Everything the next draw needs, vertices with this VAT that have so many bytes. 0: the PPU has to do it */
static int prepare(u32 vat, u32 bytes)
{
    const u32 *const cp = g_gx.cp;
    u32 what = g_new, failed = 0, todo, unit;
    if (OFTEN(!what && vat == s_vat && !(g_newTex & g_pixel.textures))) return 1;

    if (vat != s_vat || (what & (NEW_VERTEX | NEW_INDEX)))
    {
        const u32 numbered = cp[0x50] & 0x1FE;
        const W a = { cp[0x50], cp[0x60], cp[0x70 + vat], cp[0x80 + vat] }, b = { cp[0x90 + vat], numbered ? g_gx.xfHigh[0x18] : 0, numbered ? g_gx.xfHigh[0x19] : 0, 0 };
        if (!same(a, s_layout[0]) || !same(b, s_layout[1]))
        {
            const u32 inputs = g_form.inputs, numbers = spu_extract(s_layout[0], 0) & 1;
            form_set(vat, bytes);
            s_layout[0] = a, s_layout[1] = b;
            mark_rows(ROW_DECODE, ROWS - ROW_DECODE);
            what |= NEW_ROWS;
            if (inputs != g_form.inputs || numbers != (cp[0x50] & 1)) what |= NEW_XF;
        }
        else if (what & NEW_ARRAYS) form_arrays();
        s_vat = vat;
        s_formKnown = 0;
    }
    else if (what & NEW_ARRAYS)
    {
        form_arrays();
        s_formKnown = 0;
    }
    g_new = what;
    if (what & (NEW_XF | NEW_SCISSOR)) vertex_setup();
    else if (what & NEW_INDEX) matrix_numbers();
    if (what & (NEW_KEY | NEW_TEV)) pixel_key();
    what = g_new | s_pixelNew;
    if (SELDOM(g_pixel.ppu | g_form.bad))
    {
        g_why |= g_pixel.ppu ? GXS_WHY_PIXELS : GXS_WHY_FORMAT;
        return 0;
    }

    /* textures. All of them, so that the PPU is asked once */
    while ((todo = g_newTex & g_pixel.textures & ~failed) != 0)
    {
        const u32 m = 31 - spu_extract(spu_cntlz(spu_promote(todo, 0)), 0);
        what |= NEW_PIXEL;
        s_pixelNew = NEW_PIXEL;
        if (tex_unit(m)) g_newTex &= ~(1u << m);
        else failed |= 1u << m;
    }
    if (failed) return 0;

    /* programs */
    if (what & (NEW_KEY | NEW_TEV | NEW_PIXEL | NEW_XF | NEW_EMIT))
    {
        const W none = spu_splats(0u);
        W inputs;
        unit = pixel_scale();
        if (!fp_find(s_proj, unit)) return 0;
        inputs = spu_insert(g_fp->inputs, none, 0);
        if (!g_fp->bad && !vp_find(mix_last(mix(s_vertexKey, inputs)))) return 0;
        s_skip = g_fp->bad || g_vp.bad;
    }
    if (SELDOM(s_skip))
    {
        g_new = NEW_ALL;
        return 1;
    }

    /* what follows writes registers, but only the ones that change */
    if (what & NEW_EMIT)
    {
        const Surface efb = { g_boot.efb, g_boot.efbPitch, g_boot.efbDepth, g_boot.efbPitch, EFB_W, EFB_H };
        rsx_target(&efb);
    }
    if (what & (NEW_KEY | NEW_PIXEL | NEW_EMIT))
        for (todo = g_pixel.textures; todo; todo &= todo - 1) tex_bind(31 - spu_extract(spu_cntlz(spu_promote(todo & -todo, 0)), 0));
    if (what & (NEW_KEY | NEW_RASTER | NEW_SCISSOR | NEW_EMIT)) pixel_raster();
    if (what & (NEW_KEY | NEW_TEV | NEW_PIXEL | NEW_XF | NEW_EMIT))
    {
        pixel_values();
        if (!fp_use(s_proj)) return 0;
        vp_use();
    }
    if (what & (NEW_XF | NEW_EMIT)) rsx_viewport_z(s_scaleZ, s_offsetZ);
    if (what & NEW_ROWS) rows_send();
    g_new = 0;
    s_pixelNew = 0;
    return 1;
}

/* ---- batches ---- */

static u32 s_vn, s_in, s_vPos, s_iPos, s_stride; /* vertices, indices, their places in the rings, quadwords of a vertex */

void draw_flush(void)
{
    if (!g_open) return;
    g_open = 0;
    out_end();
    rsx_draw(g_rsx.ring[RING_INDICES].offset + s_iPos, s_in, V_FROM_MAIN);
    ring_used(RING_VERTICES, s_vPos, s_vn * s_stride * 16);
    ring_used(RING_INDICES, s_iPos, s_in * 2);
    fp_drawn();
}

/* n vertices, skipped of them do not count; count indices, not 0 */
static void append(u32 prim, u32 n, u32 count, const u8 *data, u32 skipped)
{
    const u32 stride = g_form.stride, kept = n - skipped;
    if (g_open && (s_stride != stride || s_vn + kept > 65535 || s_in + count > BATCH_MOST ||
                   !ring_grow(RING_VERTICES, s_vPos, (s_vn + kept) * stride * 16) || !ring_grow(RING_INDICES, s_iPos, ((s_in + count) * 2 + 15) & ~15u)))
        draw_flush();
    if (!g_open)
    {
        s_vPos = ring_get(RING_VERTICES, kept * stride * 16);
        s_iPos = ring_get(RING_INDICES, (count * 2 + 15) & ~15u);
        rsx_vertices(g_rsx.ring[RING_VERTICES].offset + s_vPos, stride, V_FROM_MAIN);
        out_begin(ring_ea(RING_VERTICES, s_vPos), ring_ea(RING_INDICES, s_iPos));
        s_vn = s_in = 0;
        s_stride = stride;
        g_open = 1;
    }
    if (OFTEN(!skipped)) out_vertices(data, n);
    else out_counting(data, n);
    out_indices(prim, count, s_vn);
    s_vn += kept;
    s_in += count;
}

/* One draw with everything set up */
static void plain(u32 prim, u32 n, const u8 *data)
{
    const u32 skipped = form_skips(data, n), count = indices_of(prim, n - skipped);
    if (count) append(prim, n, count, data, skipped);
}

static u32 s_failed; /* prepare() was called already for the draw that comes */

int draw(u32 op, u32 n, u32 bytes, const u8 *data)
{
    const u32 prim = op >> 3 & 7, failed = s_failed;
    s_failed = 0;
    if (SELDOM(failed)) return 0;
    if (SELDOM(!(g_boot.does & GXS_DOES_DRAWS) || (g_rsx.modes & GXS_MODE_DRAWS))) g_why |= GXS_WHY_MODE;
    else if (SELDOM(prim >= 5)) g_why |= GXS_WHY_LINES;
    else if (!indices_of(prim, n) || (g_gx.bp[0] >> 14 & 3) == 3) return 1;
    else if (SELDOM(!data)) g_why |= GXS_WHY_LONG;
    else if (prepare(op & 7, bytes))
    {
        if (OFTEN(!s_skip)) plain(prim, n, data);
        return 1;
    }
    return 0;
}

/* ---- display lists ---- */

/*
 * Draws that follow each other in a display list without any other command form a run. When it comes a second time with the same bytes its
 * vertices and indices are put into video memory, and from then on it is one draw from there: only the bytes of the list are compared every
 * time, and from time to time the arrays the vertices come from. That memory is a ring: when it is full the oldest ones have to go.
 */
enum { RUN_LEAST = 64 /* indices: smaller ones are better off in a batch */, RUN_PROBATION = 32, RUN_CHANGES = 3, RUN_REST = 600 /* frames */, RUN_NEVER = 0x40000000 };

static GxsRun s_run[GXS_WAYS] ALIGNED(128);
static u32 s_plainFrom, s_plainTo; /* the run that had to begin with a draw by the PPU */

static inline u32 run_vertex_bytes(const GxsRun *r) { return (r->vertices * g_form.stride * 16 + 127) & ~127u; }
static inline u32 run_index_bytes(const GxsRun *r) { return (r->indices * 2 + 127) & ~127u; }

static W arrays_sum(const GxsRun *r)
{
    Sum s = { spu_splats(3u), spu_splats(4u) };
    u32 k;
    for (k = 0; k < r->arrays; k++) sum_ram(&s, r->from[k], r->length[k]);
    return sum_last(&s, r->arrays);
}

/* Puts it into video memory. 0: that is not possible */
static int run_keep(GxsRun *r, const u8 *p)
{
    static Used used;
    const u8 *const end = p + r->bytes, *q;
    u32 bytes = g_form.bytes, base = 0, k, room;
    W h;
    r->rest = g_rsx.frame + RUN_NEVER;
    if (g_form.position)
        for (q = p; q < end; q += 3 + (word_at(q) >> 8 & 0xFFFF) * bytes)
            if (form_skips(q + 3, word_at(q) >> 8 & 0xFFFF)) return 0;
    room = run_vertex_bytes(r) + run_index_bytes(r);
    if (room > g_boot.keepBytes / 16) return 0;
    draw_flush();
    r->pos = ring_get(RING_KEEP, room);
    r->round = ring_round(RING_KEEP, r->pos);
    out_used(&used);
    out_begin(g_boot.keep + r->pos, g_boot.keepIndices + r->pos + run_vertex_bytes(r));
    for (q = p; q < end; q += 3 + k * bytes)
    {
        const u32 w = word_at(q), prim = w >> 27 & 7, count = indices_of(prim, w >> 8 & 0xFFFF);
        k = w >> 8 & 0xFFFF;
        out_vertices(q + 3, k);
        if (count) out_indices(prim, count, base);
        base += k;
    }
    out_end();
    out_used(0);
    r->arrays = 0;
    for (k = 0; k < 12; k++)
    {
        const u32 lo = used.low[k], hi = used.high[k];
        if (!hi) continue;
        if (r->arrays == GXS_RUN_ARRAYS || !(hi <= g_boot.ramEnd1 || (lo >= g_boot.ramStart2 && hi <= g_boot.ramEnd2))) return 0;
        r->from[r->arrays] = lo;
        r->length[r->arrays++] = hi - lo;
    }
    h = arrays_sum(r);
    r->arraysHash[0] = spu_extract(h, 0), r->arraysHash[1] = spu_extract(h, 1);
    r->rest = 0;
    r->hits = 0;
    return 1;
}

/* It was different again */
static void run_changed(GxsRun *r)
{
    r->kept = 0;
    if (++r->changes < RUN_CHANGES) return;
    r->changes = 0;
    r->rest = g_rsx.frame + RUN_REST;
}

/* A run of so many bytes with everything set up. at, left: its place, and what there is of the list from there on. 0: it has to be drawn plainly */
static int run_draw(const u8 *p, u32 size, u32 at, u32 left, u32 vat, u32 n, u32 count)
{
    const W where = { at, left, 0, 0 }, place = mix(mix_first(5), where);
    const u32 ea = g_boot.runs + spu_extract(place, 0) % (GXS_RUNS / GXS_WAYS) * (u32)sizeof(s_run);
    GxsRun *r = s_run;
    Sum s = { spu_splats(1u), spu_splats(2u) };
    W key, h;
    u32 i, drawn = 0;
    dma_wait(1 << TAG_OBJECT);
    dma_get(s_run, ea, sizeof(s_run), TAG_OBJECT);
    for (i = 0; i + 16 <= size; i += 16) sum(&s, (W)bytes_at(p + i));
    if (i < size) sum(&s, spu_and((W)bytes_at(p + i), (W)spu_maskb(0xFFFF0000u >> (size - i) & 0xFFFF)));
    h = sum_last(&s, size);
    if (!s_formKnown) s_formKey = form_key(vat), s_formKnown = 1;
    key = mix_last(mix(place, s_formKey));
    dma_wait(1 << TAG_OBJECT);
    for (i = 0; i < GXS_WAYS && !same(*(const W *)s_run[i].key, key); i++) {}
    if (i == GXS_WAYS)
    {
        u32 k, age = 0;
        for (k = i = 0; k < GXS_WAYS; k++)
        {
            const u32 a = s_run[k].key[3] ? g_rsx.frame - s_run[k].used : 0xFFFFFFFFu;
            if (a >= age) age = a, i = k;
        }
        r = &s_run[i];
        memset(r, 0, sizeof(*r));
        *(W *)r->key = key;
    }
    else
    {
        r = &s_run[i];
        if (SELDOM(r->bytes != size || r->hash[0] != spu_extract(h, 0) || r->hash[1] != spu_extract(h, 1))) run_changed(r);
        else if ((s32)(r->rest - g_rsx.frame) > 0) return 0;
        else if (r->kept && ring_round(RING_KEEP, r->pos) == r->round)
        {
            r->hits++;
            if (g_boot.listCheck && (r->hits <= RUN_PROBATION || r->hits % g_boot.listCheck == 0))
            {
                const W a = arrays_sum(r);
                if (r->arraysHash[0] != spu_extract(a, 0) || r->arraysHash[1] != spu_extract(a, 1)) run_changed(r);
            }
            drawn = r->kept;
        }
        else drawn = r->kept = (u32)run_keep(r, p);
    }
    r->bytes = size;
    r->hash[0] = spu_extract(h, 0), r->hash[1] = spu_extract(h, 1);
    r->used = g_rsx.frame;
    r->vertices = n;
    r->indices = count;
    dma_put(r, ea + i * (u32)sizeof(*r), sizeof(*r), TAG_OBJECT);
    if (!drawn) return 0;
    draw_flush();
    rsx_vertices(g_keep.offset + r->pos, g_form.stride, V_FROM_RSX);
    rsx_draw(g_keep.offset + r->pos + run_vertex_bytes(r), count, V_FROM_RSX);
    ring_used(RING_KEEP, r->pos, run_vertex_bytes(r) + run_index_bytes(r));
    fp_drawn();
    return 1;
}

u32 draw_run(const u8 *p, u32 have, u32 left, u32 at, u32 bytes)
{
    const u8 *const end = p + (have < RUN_BYTES ? have : RUN_BYTES), *q; /* so that it has the same end every time */
    const u32 vat = *p & 7;
    u32 n = 0, count = 0, draws = 0;
    if (SELDOM(!(g_boot.does & GXS_DOES_LISTS) || (g_rsx.modes & GXS_MODE_DRAWS))) return 0;
    for (q = p; q + 3 <= end; draws++)
    {
        const u32 w = word_at(q), k = w >> 8 & 0xFFFF, size = 3 + k * bytes, prim = w >> 27 & 7, c = indices_of(prim, k);
        if ((w >> 24 & 0xC7) != (0x80 | vat) || prim >= 5 || size > (u32)(end - q) || n + k > 65535 || count + c > BATCH_MOST) break;
        n += k;
        count += c;
        q += size;
    }
    if (!draws) return 0;
    if (count && (g_gx.bp[0] >> 14 & 3) != 3)
    {
        if (!prepare(vat, bytes))
        {
            /* the first one is for the PPU. The others are drawn as they are then: the next time everything is there from the start */
            s_failed = 1;
            s_plainFrom = at;
            s_plainTo = at + (u32)(q - p);
            return 0;
        }
        if (OFTEN(!s_skip) && (count < RUN_LEAST || !g_boot.keepBytes || (at > s_plainFrom && at < s_plainTo) || !run_draw(p, (u32)(q - p), at, have + left, vat, n, count)))
        {
            const u8 *d;
            u32 k;
            for (d = p; d < q; d += 3 + k * bytes)
            {
                const u32 w = word_at(d);
                k = w >> 8 & 0xFFFF;
                if (k) plain(w >> 27 & 7, k, d + 3);
            }
        }
    }
    g_gx.commands += draws;
    g_gx.primitives += draws;
    g_gx.vertices += n;
    return (u32)(q - p);
}

/* ---- taking turns with the PPU ---- */

void draw_forget(u32 what)
{
    u32 i;
    if (what & GXS_TOUCHED_REGISTERS)
    {
        rsx_forget();
        g_new |= NEW_EMIT;
    }
    if (what & GXS_TOUCHED_CONSTANTS)
    {
        s_known = 0;
        for (i = 0; i < 6; i++) s_dirty[i] = ~0u;
        s_dirty[6] = 0xFFF00000u;
        g_new |= NEW_ROWS;
    }
    if (what & GXS_TOUCHED_PROGRAMS)
    {
        vp_forget();
        g_new |= NEW_EMIT;
    }
    if (g_rsx.stamp != s_stamp || g_rsx.frame != s_frame || g_rsx.inval != s_inval)
    {
        s_stamp = g_rsx.stamp;
        s_frame = g_rsx.frame;
        s_inval = g_rsx.inval;
        g_newTex = 0xFF;
    }
    if (g_rsx.objects != s_objects)
    {
        s_objects = g_rsx.objects;
        prog_empty();
        g_newTex = 0xFF;
    }
    tex_forget();
    g_want = g_why = g_touched = 0;
}

void draw_loaded(void)
{
    u32 i;
    for (i = 0; i < 6; i++) s_dirty[i] = ~0u;
    s_dirty[6] = 0xFFF00000u;
    g_new = NEW_ALL;
    g_newTex = 0xFF;
}

void draw_begin(void)
{
    g_keep.offset = g_boot.keepOffset;
    g_keep.size = g_boot.keepBytes;
    g_keep.segBytes = g_boot.keepBytes / GXS_RING_SEGS;
    s_objects = ~g_rsx.objects;
    s_frame = ~g_rsx.frame;
    tex_begin();
    draw_forget(GXS_TOUCHED_REGISTERS | GXS_TOUCHED_CONSTANTS | GXS_TOUCHED_PROGRAMS);
    g_new = NEW_ALL;
}
