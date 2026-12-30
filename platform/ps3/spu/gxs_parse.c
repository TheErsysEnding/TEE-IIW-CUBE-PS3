// HarissaCube PS3 Port - the graphics front end on an SPE: the commands of the GX, as command() in cx_gpu.cpp
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs_draw.h"
#include "gxs_fifo.h"

#include <stddef.h>

static Stream s_list;
static u8 s_listRoom[RUN_BYTES + 16384 + 128] ALIGNED(128);

/* ---- where commands come from ---- */

/* What is left here of a display list moves to the front, the next bytes come behind it */
static void list_more(Stream *s)
{
    const u32 ea = ram_ea(s->at), off = ea & 127, rest = (u32)(s->end - s->p);
    u8 *to = s_listRoom + RUN_BYTES + off;
    u32 n = 16384 - off;
    out_settle(); /* the vertices of draws are still looked at here */
    if (n > s->left) n = s->left;
    if (rest)
    {
        /* always to a lower place, or away from what comes in */
        const u8 *from = s->p;
        u8 *t = to - rest;
        if (t <= from)
        {
            while ((u32)t & 15 && t < to) *t++ = *from++;
            for (; t < to; t += 16, from += 16) *(V *)t = bytes_at(from);
        }
        else memmove(t, from, rest);
    }
    if (n)
    {
        V *edge = (V *)(to - (off & 15));
        const V keep = *edge;
        dma_get(edge, ea & ~15u, ((off & 15) + n + 15) & ~15u, TAG_LIST);
        dma_wait(1u << TAG_LIST);
        if (off & 15) *edge = spu_sel(keep, *edge, (V)spu_maskb(0xFFFFu >> (off & 15)));
    }
    s->p = to - rest;
    s->end = to + n;
    s->at += n;
    s->left -= n;
}

/* One command for the PPU. It has to be in one piece somewhere in memory */
static void command_for_ppu(Stream *s, const u8 *p, u32 bytes, u32 inList, u32 parts)
{
    if (inList) ask(GXS_ASK_COMMAND, parts, GXS_AT_RAM, s->at - (u32)(s->end - p), bytes, 1);
    else
    {
        put_bytes(p, g_boot.stage, bytes); /* shorter than COMMAND_LIMIT */
        ask(GXS_ASK_COMMAND, parts, GXS_AT_STAGE, 0, bytes, 0);
    }
}

/* ---- registers ---- */

/* Bytes of a vertex with this VAT, 0: not known */
static u32 s_vertexBytes[8];
static const u8 COMPONENT[8] = { 1, 1, 2, 2, 4, 0, 0, 0 };

static u32 attribute_bytes(u32 type, u32 direct) { return type == 1 ? direct : type >> 1 ? type - 1 : 0; }

static RARE u32 vertex_bytes(u32 vat)
{
    static const u8 colour[8] = { 2, 3, 4, 2, 3, 4, 4, 4 };
    const u32 lo = g_gx.cp[0x50], hi = g_gx.cp[0x60], a = g_gx.cp[0x70 + vat], b = g_gx.cp[0x80 + vat], c = g_gx.cp[0x90 + vat];
    const u32 nbt = a >> 9 & 1, normal = lo >> 11 & 3;
    /* elements and format of a texture coordinate, side by side */
    const u32 tex[8] = { a >> 21, b, b >> 9, b >> 18, b >> 27, c >> 5, c >> 14, c >> 23 };
    u32 size, i;
    size = spu_extract(spu_sumb(spu_cntb((V)spu_promote(lo & 0x1FF, 0)), spu_splats((u8)0)), 1) & 0xFFFF;
    size += attribute_bytes(lo >> 9 & 3, ((a & 1) ? 3 : 2) * COMPONENT[a >> 1 & 7]);
    if (normal > 1) size += (normal - 1) * (nbt && a >> 31 ? 3 : 1);
    else size += attribute_bytes(normal, (nbt ? 9 : 3) * COMPONENT[a >> 10 & 7]);
    size += attribute_bytes(lo >> 13 & 3, colour[a >> 14 & 7]);
    size += attribute_bytes(lo >> 15 & 3, colour[a >> 18 & 7]);
    for (i = 0; i < 8; i++) size += attribute_bytes(hi >> (2 * i) & 3, ((tex[i] & 1) + 1) * COMPONENT[tex[i] >> 1 & 7]);
    s_vertexBytes[vat] = size;
    return size;
}

static void cp_written(u32 reg, u32 value)
{
    g_gx.cp[reg] = value;
    if (reg == 0x50 || reg == 0x60)
    {
        memset(s_vertexBytes, 0, sizeof(s_vertexBytes));
        g_new |= NEW_VERTEX;
    }
    else if (reg - 0x70 < 0x28)
    {
        if (!(reg & 8)) s_vertexBytes[reg & 7] = 0;
        g_new |= NEW_VERTEX;
    }
    else if (reg - 0xA0 < 0x20) g_new |= NEW_ARRAYS;
}

/* What a register of the pixel part belongs to: bits of g_new, or 0x80 | what has to be done at once */
enum { DO = 0x80, DO_TEV, DO_BBOX, DO_COPY, DO_PALETTE, DO_PRELOAD, DO_INVALID, DO_FINISH, DO_TOKEN, DO_TOKEN_INT, DO_MASK, DO_TEXTURE, DO_SCISSOR };
static const u8 WHAT[256] ALIGNED(16) =
{
    [0x00] = NEW_KEY | NEW_RASTER,
    [0x06 ... 0x0E] = NEW_PIXEL,
    [0x10 ... 0x1F] = NEW_KEY,
    [0x20 ... 0x21] = NEW_RASTER,
    [0x25 ... 0x2F] = NEW_KEY,
    [0x30 ... 0x3F] = NEW_PIXEL,
    [0x40] = NEW_RASTER,
    [0x41] = NEW_KEY | NEW_RASTER,
    [0x42] = NEW_KEY | NEW_PIXEL,
    [0x43] = NEW_KEY | NEW_RASTER,
    [0x45] = DO_FINISH, [0x47] = DO_TOKEN, [0x48] = DO_TOKEN_INT,
    [0x52] = DO_COPY, [0x55 ... 0x56] = DO_BBOX, [0x59] = DO_SCISSOR, [0x63] = DO_PRELOAD, [0x65] = DO_PALETTE, [0x66] = DO_INVALID,
    [0x80 ... 0xBB] = DO_TEXTURE,
    [0xC0 ... 0xDF] = NEW_KEY,
    [0xE0 ... 0xE7] = DO_TEV,
    [0xEE ... 0xF0] = NEW_PIXEL,
    [0xF1] = NEW_KEY | NEW_PIXEL,
    [0xF2] = NEW_PIXEL,
    [0xF3] = NEW_KEY | NEW_PIXEL,
    [0xF4] = NEW_PIXEL,
    [0xF5 ... 0xFD] = NEW_KEY,
    [0xFE] = DO_MASK
};

static inline u32 s11(u32 v) { return (u32)((s32)(v << 21) >> 21); }

/* Something has to happen now. changed: the register has another value than before */
static void bp_work(Stream *s, const u8 *p, u32 inList, u32 what, u32 reg, u32 written, u32 changed)
{
    const u32 v = g_gx.bp[reg];
    switch (what)
    {
    case DO_TEV:
    {
        u32 *t = &g_gx.tev[(v >> 23 & 1) * 16 + ((reg - 0xE0) >> 1) * 4];
        const u32 first = s11(v), second = s11(v >> 12);
        if (reg & 1)
        {
            if (t[2] != first || t[1] != second) g_new |= NEW_TEV;
            t[2] = first, t[1] = second;
        }
        else
        {
            if (t[0] != first || t[3] != second) g_new |= NEW_TEV;
            t[0] = first, t[3] = second;
        }
        break;
    }
    case DO_TEXTURE:
        /* modes, sizes, addresses and palettes of 4 textures each */
        if (changed && reg != 0x9C && (reg & 0x1F) < 0x1C) g_newTex |= 1u << ((reg & 3) + (reg & 0x20 ? 4 : 0));
        break;
    case DO_SCISSOR: if (changed) g_new |= NEW_RASTER | NEW_SCISSOR; break;
    case DO_FINISH: if ((written & 0xFF) == 2) fifo_finish(p + 5, inList); break;
    case DO_TOKEN: case DO_TOKEN_INT: fifo_token(p + 5, inList, written & 0xFFFF, what == DO_TOKEN_INT); break;
    case DO_COPY:
        if (!copy((v & ~g_gx.bpMask) | (written & g_gx.bpMask))) command_for_ppu(s, p, 5, inList, PART_PIXEL);
        break;
    case DO_INVALID:
        if (!(g_rsx.modes & GXS_MODE_INVALIDATE)) break; /* nobody looks at it */
        /* fallthrough */
    case DO_BBOX: case DO_PALETTE: case DO_PRELOAD:
        /* the PPU writes the register itself */
        command_for_ppu(s, p, 5, inList, PART_PIXEL);
        break;
    }
}

/* ---- matrices and lights ---- */

static inline void xf_written(u32 at, u32 end)
{
    if (end > GXS_XF_HIGH) g_new |= at >= 0x1018 && end <= 0x101A ? NEW_INDEX : NEW_XF;
    else if (end > 0x500 && at < 0x600) g_new |= NEW_XF;
}

static u32 *xf_place(u32 at)
{
    if (at < GXS_XF_LOW) return &g_gx.xf[at];
    if (at - GXS_XF_HIGH < GXS_XF_HIGHS) return &g_gx.xfHigh[at - GXS_XF_HIGH];
    return 0;
}

static void xf_store(u32 at, const u8 *from, u32 words)
{
    u32 k;
    draw_xf(at, words);
    if (OFTEN(!(at & 3) && at + words <= GXS_XF_LOW))
    {
        /* whole rows */
        W *to = (W *)&g_gx.xf[at];
        for (k = words; k >= 4; k -= 4, from += 16) *to++ = (W)bytes_at(from);
        if (k) *to = spu_sel((W)bytes_at(from), *to, spu_maskw(0xF >> k));
    }
    else
        for (k = 0; k < words; k++, from += 4)
        {
            u32 *to = xf_place(at + k);
            if (to) *to = word_at(from);
        }
    xf_written(at, at + words);
}

/* Matrices out of the RAM: they are on their way until somebody needs them */
enum { XF_LOADS = 8 };
static struct { u32 at, words, from; } s_xf[XF_LOADS];
static u8 s_xfRoom[XF_LOADS][80] ALIGNED(16);
static u32 s_xfs;

static void xf_arrive(void)
{
    u32 k, n = s_xfs;
    s_xfs = 0;
    dma_wait(1 << TAG_XF);
    for (k = 0; k < n; k++) xf_store(s_xf[k].at, s_xfRoom[k] + s_xf[k].from, s_xf[k].words);
}

static void xf_indexed(u32 which, u32 arg)
{
    u32 words = (arg >> 12 & 15) + 1;
    const u32 at = arg & 0xFFF, src = (g_gx.cp[0xAC + which] + (arg >> 16) * g_gx.cp[0xBC + which]) & g_boot.ramMask;
    /* behind the end of the RAM there is nothing to load, the registers keep what they have */
    if (SELDOM(src + 4 * words > g_boot.ramAlloc)) words = src + 4 > g_boot.ramAlloc ? 0 : (g_boot.ramAlloc - src) / 4;
    if (!words) return;
    if (s_xfs == XF_LOADS) xf_arrive();
    s_xf[s_xfs].at = at;
    s_xf[s_xfs].words = words;
    s_xf[s_xfs].from = src & 15;
    dma_get(s_xfRoom[s_xfs], ram_ea(src & ~15u), ((src & 15) + 4 * words + 15) & ~15u, TAG_XF);
    s_xfs++;
}

/* ---- the commands ---- */

static void call_list(u32 at, u32 bytes)
{
    g_gx.lists++;
    if (at + bytes > g_boot.ramAlloc) return;
    g_gx.listBytes += bytes;
    s_list.p = s_list.end = s_listRoom + RUN_BYTES;
    s_list.at = at;
    s_list.left = bytes;
    s_list.most = RUN_BYTES;
    list_more(&s_list);
    parse(&s_list, 1);
}

/* A draw in a display list with more bytes than there is room for here */
static RARE void long_draw(Stream *s, u32 bytes)
{
    const u32 have = (u32)(s->end - s->p);
    g_why |= GXS_WHY_LONG;
    ask(GXS_ASK_COMMAND, PART_ALL, GXS_AT_RAM, s->at - have, bytes, 1);
    s->at += bytes - have;
    s->left -= bytes - have;
    s->p = s->end;
    list_more(s);
}

u32 draw_bytes(u32 w) { return (w >> 30) == 2 ? 3 + (w >> 8 & 0xFFFF) * vertex_bytes(w >> 24 & 7) : 0; }

/*
 * What needs a second pass for the alpha is drawn by the PPU, all draws that follow without anything between them together: once for the
 * colours, once for the alpha. It would be one question for each of them otherwise
 */
static RARE u32 with_next(const u8 *p, u32 bytes, u32 have, u32 op, u32 size)
{
    while (bytes + 3 <= have)
    {
        const u32 w = word_at(p + bytes), n = w >> 8 & 0xFFFF, next = 3 + n * size;
        if ((w >> 24 & 0xC7) != (op & 0xC7) || bytes + next > have) break;
        bytes += next;
        g_gx.commands++;
        g_gx.primitives++;
        g_gx.vertices += n;
    }
    return bytes;
}

void parse(Stream *s, u32 inList)
{
    const u8 *p = s->p;
    u32 count = 0;
    for (;;)
    {
        u32 op, w, have = (u32)(s->end - p);
        V q;
        if (SELDOM(have < COMMAND_SAFE))
        {
            if (s->left)
            {
                s->p = p;
                list_more(s);
                p = s->p;
                have = (u32)(s->end - p);
            }
            if (!have) break;
        }
        q = bytes_at(p);
        w = spu_extract((W)q, 0);
        op = w >> 24;
        if (OFTEN(op == 0x61))
        {
            const u32 reg = w >> 16 & 255, written = (w & 0xFFFF) << 8 | spu_extract((V)q, 4), old = g_gx.bp[reg], mask = g_gx.bpMask;
            u32 what = WHAT[reg];
            if (have < 5) goto incomplete;
            if (OFTEN(what < DO))
            {
                const u32 v = (old & ~mask) | (written & mask);
                g_gx.bpMask = 0xFFFFFF;
                g_gx.bp[reg] = v;
                if (v != old) g_new |= what;
            }
            else if (what == DO_MASK) g_gx.bpMask = written;
            else
            {
                const u32 v = (old & ~mask) | (written & mask);
                if (what - DO_COPY < DO_INVALID - DO_COPY + 1 || what == DO_BBOX) bp_work(s, p, inList, what, reg, written, 0); /* with the registers from before */
                g_gx.bpMask = 0xFFFFFF;
                g_gx.bp[reg] = v;
                if (what == DO_TEV || what >= DO_FINISH) bp_work(s, p, inList, what, reg, written, v != old);
            }
            p += 5;
        }
        else if (op == 0x10)
        {
            const u32 words = (w >> 8 & 15) + 1, at = (w & 255) << 8 | spu_extract((V)q, 4), bytes = 5 + 4 * words;
            if (have < bytes) goto incomplete;
            if (s_xfs) xf_arrive();
            xf_store(at, p + 5, words);
            p += bytes;
        }
        else if (op - 0x80 < 0x40)
        {
            const u32 vat = op & 7, n = w >> 8 & 0xFFFF;
            u32 bytes, size = s_vertexBytes[vat];
            if (have < 3) goto incomplete;
            if (SELDOM(!size)) size = vertex_bytes(vat);
            bytes = 3 + n * size;
            if (SELDOM(bytes > have))
            {
                if (bytes > have + s->left) goto incomplete;
                if (bytes <= s->most)
                {
                    s->p = p;
                    list_more(s);
                    p = s->p;
                    continue;
                }
            }
            if (s_xfs) xf_arrive();
            if (inList)
            {
                /* as many draws as there are, one behind the other */
                u32 done;
                if (have < RUN_BYTES && s->left)
                {
                    s->p = p;
                    list_more(s);
                    p = s->p;
                    have = (u32)(s->end - p);
                }
                done = draw_run(p, have, s->left, s->at - have, size);
                if (done)
                {
                    p += done;
                    continue;
                }
            }
            g_gx.primitives++;
            g_gx.vertices += n;
            if (OFTEN(bytes <= have))
            {
                if (!draw(op, n, size, p + 3))
                {
                    if (g_why & GXS_WHY_PIXELS) bytes = with_next(p, bytes, inList || have < COMMAND_LIMIT ? have : COMMAND_LIMIT, op, size);
                    command_for_ppu(s, p, bytes, inList, PART_ALL);
                }
                p += bytes;
            }
            else
            {
                s->p = p;
                long_draw(s, bytes);
                p = s->p;
            }
        }
        else if (op == 0)
        {
            /* any number of them is one command */
            for (;;)
            {
                while (p + 16 <= s->end && spu_extract(spu_gather(spu_cmpeq(bytes_at(p), (u8)0)), 0) == 0xFFFF) p += 16;
                while (p < s->end && !*p) p++;
                if (p < s->end || !s->left) break;
                s->p = p;
                list_more(s);
                p = s->p;
            }
        }
        else if (op == 0x08)
        {
            if (have < 6) goto incomplete;
            cp_written(w >> 16 & 255, (w & 0xFFFF) << 16 | spu_extract((vec_ushort8)q, 2));
            p += 6;
        }
        else if ((op & ~0x18u) == 0x20)
        {
            if (have < 5) goto incomplete;
            xf_indexed((op - 0x20) >> 3, w << 8 | spu_extract((V)q, 4));
            p += 5;
        }
        else if (op == 0x40)
        {
            u32 at, bytes;
            if (have < 9) goto incomplete;
            at = (w << 8 | spu_extract((V)q, 4)) & (g_boot.wii ? 0x1FFFFFE0u : 0x01FFFFE0u);
            bytes = word_at(p + 5) & ~31u;
            p += 9;
            if (!inList)
            {
                s->p = p;
                call_list(at, bytes);
                fifo_passed();
            }
            else g_gx.lists++;
        }
        else p++; /* 0x44, 0x48, and what does not exist */
        count++;
        continue;
incomplete:
        g_gx.retries++;
        break;
    }
    if (s_xfs) xf_arrive();
    s->p = p;
    g_gx.commands += count;
}

void parse_begin(void) { memset(s_vertexBytes, 0, sizeof(s_vertexBytes)); }
