// HarissaCube PS3 Port - the graphics front end on an SPE: copies of the EFB, as hw_copy() in cx_gx.cpp and gx_copy() in ps3_gx.cpp
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs_draw.h"
#include "gxs_regs.h"

/*
 * Only the ones that were made before: the same size and layout at the same address. Then there is an image for it already, and it is known in
 * which textures it lies. New ones are for the PPU. Some programs use an address for several kinds of copies in turns: the one that loses its
 * place keeps its image, so that all of them stay known.
 * Those for the screen are the same with less around it: an image for each address, and the PPU puts the newest one on the screen.
 */
enum { FILTER = 190 /* FPC_COPY */, FRAMES_KEPT = 900, LINES_MOST = 1024, CLEAR_Z = 1, CLEAR_S = 2, CLEAR_RGB = 0x70, CLEAR_A = 0x80 };

typedef struct { u32 x, y, w, h; } Part; /* of the EFB */

static float s_quad[32] ALIGNED(128);

/* cx_gx_preload_copy(): the last addresses that were copied to */
static void remember(u32 addr)
{
    u32 k;
    for (k = 0; k < GXS_PRELOAD_COPIES; k++)
        if (g_gx.preloadCopies[k] == addr) return;
    g_gx.preloadCopies[g_gx.preloadNext++ % GXS_PRELOAD_COPIES] = addr;
}

/* The place in the table, share_slot() in ps3_gx_share.inl. 0: the PPU has to look for one */
static u8 s_below[GXS_COPIES]; /* others that lie in the new one: they lose their place */
static u32 s_belows;
static GxsCopy *slot(u32 addr, u32 format, u32 stride, u32 bw, u32 bh, u32 size)
{
    const u32 bytes = format == 6 ? 64 : 32;
    GxsCopy *c, *mine = 0;
    s_belows = 0;
    for (c = g_copy; c < g_copy + GXS_COPIES; c++)
    {
        const s32 off = (s32)(c->addr - addr);
        u32 below = !off;
        if (c->format == 255) continue;
        if (c->format == format && c->stride == stride)
        {
            if (!off && c->blocks == (bw << 16 | bh) && c->size == size)
            {
                mine = c;
                continue;
            }
            if (off > 0 && !((u32)off % bytes))
            {
                const u32 y = (u32)off / stride, x = ((u32)off - y * stride) / bytes;
                below = x + (c->blocks >> 16) <= bw && y + (c->blocks & 0xFFFF) <= bh;
            }
            else if (!off) below = c->blocks >> 16 <= bw && (c->blocks & 0xFFFF) <= bh;
        }
        if (below && !(c->covered & GXS_COPY_PARKED)) s_below[s_belows++] = (u8)(c - g_copy);
        else if (SELDOM(g_rsx.frame - c->used > FRAMES_KEPT)) copy_gone(c);
    }
    return mine;
}

static void idle(void)
{
    u32 i;
    rsx_put(R_WAIT_FOR_IDLE, 0);
    rsx_put(R_TEX_CACHE, 1);
    /* the small cache of a unit only lets go of what it has when the address is written again */
    for (i = 0; i < 16; i++) g_reg[(R_TEX + 32 * i) >> 2] = 0xFFFFFFFFu;
}

static void surface(u32 colour, u32 pitch, u32 depth, u32 w, u32 h)
{
    const Surface s = { colour, pitch, depth, depth ? pitch : 0, w, h };
    rsx_target(&s);
}

/* A rectangle over the whole target, with this part of the EFB on it */
static void quad(u32 w, u32 h, u32 x, u32 y, u32 right, u32 bottom)
{
    static const W BEGIN[2] = { { 1 << 18 | R_VERTEX_CACHE2, 0, 0x40000000 | 3 << 18 | R_VERTEX_CACHE, 0 }, { 0, 0, 1 << 18 | R_BEGIN_END, V_QUADS } };
    static const u8 PLACE[3] = { 0, 8, 3 }, SIZE[3] = { 2, 2, 4 };
    const float x1 = (float)((double)w * (double)(2.0f * one_by(w)) - 1.0), y1 = (float)(1.0 - (double)h * (double)(2.0f * one_by(h)));
    const double across = 1.0 / EFB_W, down = 1.0 / EFB_H;
    const F one = spu_splats(1.0f);
    const F v[4] = { { -1.0f, 1.0f, (float)(x * across), (float)(y * down) }, { x1, 1.0f, (float)(right * across), (float)(y * down) },
                     { x1, y1, (float)(right * across), (float)(bottom * down) }, { -1.0f, y1, (float)(x * across), (float)(bottom * down) } };
    F *to = (F *)s_quad;
    const u32 pos = ring_get(RING_VERTICES, sizeof(s_quad)), offset = 1u << 31 | (g_rsx.ring[RING_VERTICES].offset + pos);
    u32 i, *p;
    dma_wait(1 << TAG_OUT);
    for (i = 0; i < 4; i++) to[2 * i] = v[i], to[2 * i + 1] = one;
    dma_put(s_quad, ring_ea(RING_VERTICES, pos), sizeof(s_quad), TAG_OUT);
    for (i = 0; i < 3; i++)
    {
        rsx_set(R_VERTEX_FORMAT + 4 * PLACE[i], 32 << 8 | SIZE[i] << 4 | V_FLOAT);
        rsx_set(R_VERTEX_ADDRESS + 4 * PLACE[i], offset + 8 * i);
    }
    p = rows_out(cmd(12 + 3), BEGIN, 2);
    p[0] = head_same(R_VERTEX_BATCH, 1);
    p[1] = 3 << 24;
    p[2] = head(R_BEGIN_END, 1);
    p[3] = 0;
    g_cmd = p + 4;
    ring_used(RING_VERTICES, pos, sizeof(s_quad));
}

static void clear(const Part *from)
{
    const u32 *bp = g_gx.bp, pixels = bp[0x43] & 7;
    u32 what = (bp[0x41] >> 3 & 1 ? CLEAR_RGB : 0) | ((bp[0x41] >> 4 & 1) && pixels == 1 ? CLEAR_A : 0) | (bp[0x40] >> 4 & 1 ? CLEAR_Z : 0);
    u32 colour = bp[0x4F] << 24 >> 8 | (bp[0x50] & 0xFFFF);
    if (!what) return;
    /* the EFB has less bits for each part */
    if (pixels == 1)
    {
        colour |= bp[0x4F] >> 8 << 24;
        colour = (colour & 0xFCFCFCFC) | (colour >> 6 & 0x03030303);
    }
    else if (pixels == 2) colour = (colour & 0x00F8FCF8) | (colour >> 5 & 0x00070007) | (colour >> 6 & 0x00000300) | 0xFF000000u;
    else colour |= 0xFF000000u;
    surface(g_boot.efb, g_boot.efbPitch, g_boot.efbDepth, EFB_W, EFB_H);
    rsx_scissor(from->x, from->y, from->w, from->h);
    if (what & CLEAR_Z)
    {
        rsx_set(R_CLEAR_DEPTH, bp[0x51] << 8);
        what |= CLEAR_S;
    }
    if (what & (CLEAR_RGB | CLEAR_A)) rsx_set(R_CLEAR_COLOUR, colour);
    rsx_put(R_CLEAR, what);
}

/* How much of the line above, of the line itself and of the one below comes into a line, in 64ths */
static u32 s_weight[3];
static void weights(void)
{
    const u32 a = g_gx.bp[0x53], b = g_gx.bp[0x54];
    s_weight[0] = (a & 63) + (a >> 6 & 63);
    s_weight[1] = (a >> 12 & 63) + (a >> 18 & 63) + (b & 63);
    s_weight[2] = (b >> 6 & 63) + (b >> 12 & 63);
}

/*
 * copy_piece(): this part of the EFB through the program in use into an image of w x h. half: four pixels become one.
 * v: the register for copies
 */
static void piece(u32 v, u32 offset, u32 pitch, u32 w, u32 h, const Part *from, u32 half, u32 depth)
{
    const double down = 1.0 / EFB_H;
    float *f = &g_value[FILTER];
    Unit *u = &g_unit[0];
    if (g_fp->bad) return;
    f[0] = (float)s_weight[0];
    f[1] = (float)s_weight[1];
    f[2] = (float)s_weight[2];
    f[3] = number((v >> 7 & 3) == 1 ? 0x3F169696 : 0x3EE8BA2E); /* 1 / 1.7, 1 / 2.2 */
    /* the compiler cuts off what it calculates itself, the SPE rounds: no constants through (float) */
    f[4] = v & 1 ? (float)(((double)from->y + 0.5) * down) : number(0x3A783E10);                  /* 0.5 / 528 */
    f[5] = v & 2 ? (float)(((double)(from->y + from->h) - 0.5) * down) : number(0x3F7FC1F0); /* 527.5 / 528 */
    f[6] = number(0x3AF83E10); /* 1 / 528 */
    f[7] = 0.0f;
    surface(offset, pitch, 0, w, h);
    rsx_set(R_DEPTH_TEST, 0);
    rsx_set(R_DEPTH_WRITE, 0);
    rsx_set(R_CULL_ENABLE, 0);
    rsx_set(R_LOGIC_ENABLE, 0);
    rsx_set(R_BLEND_ENABLE, 0);
    rsx_set(R_COLOR_MASK, 0x01010101);
    rsx_scissor(0, 0, w, h);
    vp_flat();
    u->offset = depth ? g_boot.efbDepth : g_boot.efb;
    u->format = g_boot.efbFormat;
    u->remap = g_boot.efbRemap;
    u->size = EFB_W << 16 | EFB_H;
    u->pitch = 1 << 20 | g_boot.efbPitch;
    u->wrap = V_CLAMP * 0x10101;
    u->control = 1u << 31;
    u->filter = 1 << 16 | 1 << 24 | 1 << 13;
    tex_bind(0);
    (void)fp_use(0);
    quad(w, h, from->x, from->y, from->x + (w << half), from->y + (h << half));
    fp_drawn();
}

/* What comes after every copy: nothing is as the next draw needs it */
static void leave(void)
{
    g_new |= NEW_EMIT;
    g_newTex = 0xFF;
}

/* copy_picture(): for the screen */
static int to_screen(u32 v, const Part *from)
{
    const u32 *bp = g_gx.bp;
    const u32 dest = bp[0x4B] << 5 & g_boot.ramMask, stride = (bp[0x4D] & 0x3FF) << 5, size = from->w << 16 | from->h, gamma = v >> 7 & 3;
    const u32 n = bp[0x4E] & 0x1FF ? bp[0x4E] & 0x1FF : 256;
    const float scale = v >> 10 & 1 ? 256.0f * one_by(n) : (float)n * 0.00390625f;
    const u32 lines = (u32)(float)((double)(from->h - 1) * (double)scale + 1.0);
    GxsPicture *p = g_rsx.picture, *const end = p + GXS_PICTURES;
    u32 filtered;
    later_now(); /* it may be the one that is made again */
    if (!(g_boot.does & GXS_DOES_PICTURES) || (g_rsx.modes & (GXS_MODE_DRAWS | GXS_MODE_PICTURES)))
    {
        g_why |= GXS_WHY_MODE;
        return 0;
    }
    if (!stride || lines > LINES_MOST)
    {
        g_why |= GXS_WHY_FORMAT;
        return 0;
    }
    /* all three weights on the line itself: the picture keeps its brightness and stays sharp */
    weights();
    s_weight[1] += s_weight[0] + s_weight[2];
    s_weight[0] = s_weight[2] = 0;
    filtered = s_weight[1] != 64 || gamma;
    while (p < end && (p->size != size || p->addr != dest)) p++;
    if (p == end) g_why |= GXS_WHY_COPY;
    if (!fp_copy(6 /* RGBA8 */ | filtered << 7 | (filtered && gamma ? 512 : 0)) || g_why)
    {
        g_new |= NEW_EMIT; /* another program was looked up */
        return 0;
    }
    idle(); /* the EFB is read as a texture */
    piece(v, p->offset, p->pitch, from->w, from->h, from, 0, 0);
    p->stride = stride;
    p->lines = lines;
    p->made = ++g_rsx.made;
    p->picture = g_rsx.pictures++;
    ram_mark(dest, lines * stride, p->mark);
    g_rsx.frame++;
    g_rsx.stamp++;
    idle(); /* and so is what was drawn just now */
    if (v >> 11 & 1) clear(from);
    rsx_fence();
    rsx_publish();
    leave();
    g_gx.pictures++;
    return 1;
}

int copy(u32 v)
{
    static const u8 LAYOUT[16] = { 0, 1, 2, 3, 4, 5, 6, 1, 1, 1, 1, 3, 3, 1, 1, 1 }; /* the texture format that has this layout */
    const u32 *bp = g_gx.bp;
    const u32 depth = (bp[0x43] & 7) == 3, half = v >> 9 & 1, gamma = v >> 7 & 3, format = (v >> 4 & 7) | (v & 8), kind = LAYOUT[format];
    const u32 dest = bp[0x4B] << 5 & g_boot.ramMask, stride = (bp[0x4D] & 0x3FF) << 5;
    Part from = { bp[0x49] & 0x3FF, bp[0x49] >> 10 & 0x3FF, (bp[0x4A] & 0x3FF) + 1, (bp[0x4A] >> 10 & 0x3FF) + 1 };
    u32 filtered, cw, ch, bw, bh;
    GxsCopy *c, *o;
    if (from.x >= EFB_W) from.x = EFB_W - 1;
    if (from.y >= EFB_H) from.y = EFB_H - 1;
    if (from.x + from.w > EFB_W) from.w = EFB_W - from.x;
    if (from.y + from.h > EFB_H) from.h = EFB_H - from.y;
    if (v >> 14 & 1) return to_screen(v, &from);
    remember(dest); /* the PPU does the same with it when it is asked */
    if (!(g_boot.does & GXS_DOES_COPIES) || (g_rsx.modes & GXS_MODE_DRAWS))
    {
        g_why |= GXS_WHY_MODE;
        return 0;
    }
    cw = from.w >> half, ch = from.h >> half;
    if (!cw || !ch || !stride)
    {
        g_why |= GXS_WHY_FORMAT;
        return 0;
    }
    bw = tex_blocks_w(kind, cw), bh = tex_blocks_h(kind, ch);
    copies_look();
    c = slot(dest, kind, stride, bw, bh, cw << 16 | ch);
    if (!c) g_why |= GXS_WHY_COPY;
    else if (!(c->covered & GXS_COPY_KNOWN)) g_why |= GXS_WHY_PARTS;
    weights();
    filtered = !half && (s_weight[0] || s_weight[1] != 64 || s_weight[2] || gamma);
    if (!fp_copy(format | (v >> 15 & 1) << 4 | depth << 6 | filtered << 7 | half << 8 | (filtered && gamma ? 512 : 0)) || g_why)
    {
        g_new |= NEW_EMIT; /* another program was looked up */
        return 0;
    }
    while (s_belows) copy_park(&g_copy[s_below[--s_belows]]);
    idle();
    piece(v, c->offset, c->pitch & 0xFFFFF, cw, ch, &from, half, depth);
    c->bytes = bh * stride;
    ram_mark(dest, c->bytes, c->mark);
    c->made = ++g_rsx.made;
    c->used = c->checked = g_rsx.frame;
    c->covered = GXS_COPY_KNOWN;
    copy_new(c);
    for (o = g_copy; o < g_copy + GXS_COPIES; o++)
        if (o != c && o->format == kind && o->stride == stride && o->addr < dest + c->bytes && dest < o->addr + o->bytes &&
            !(o->covered & (GXS_COPY_COVERED | GXS_COPY_PARKED)))
        {
            o->covered |= GXS_COPY_COVERED;
            copy_store(o);
        }
    idle();
    if (v >> 11 & 1) clear(&from);
    leave();
    g_gx.copies++;
    return 1;
}
