// HarissaCube PS3 Port - the graphics front end on an SPE: commands for the RSX
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs.h"
#include "gxs_regs.h"

/*
 * How the ring works stands in gxs_shared.h. The program writes into one of two pieces of the local store while the other one is on its way.
 * Each of them is a copy of the 4 KB of the ring that begin at s_base.
 */
enum { HALF = 4096, SEG = GXS_RING_BYTES / GXS_RING_SEGS, LABEL_FENCE = 100 };

GxsRsx g_rsx ALIGNED(128);
u32 *g_cmd, *g_cmdEnd;
u32 g_reg[0x800] ALIGNED(128);

static u32 s_room[2][HALF / 4] ALIGNED(128);
static u32 s_half, s_base, s_sent; /* s_sent: everything before it is on its way or there */
static u32 s_label[4] ALIGNED(16);
u32 g_held, g_labels;

GxsRing g_keep ALIGNED(16);

static inline u32 log2_of(u32 n) { return 31 - spu_extract(spu_cntlz(spu_promote(n, 0)), 0); }

/* ---- fences ---- */

int rsx_passed(u32 seq)
{
    const u32 k = g_boot.label >> 2 & 3;
    if ((s32)(s_label[k] - seq) >= 0) return 1;
    g_labels++;
    dma_get(s_label, g_boot.label & ~15u, 16, TAG_MISC);
    dma_wait(1 << TAG_MISC);
    return (s32)(s_label[k] - seq) >= 0;
}

void rsx_wait(u32 seq)
{
    enum { TICKS_US = 80, PATIENCE = 4000000 }; /* without an answer for 4 seconds the RSX counts as stopped */
    u32 t0;
    if (rsx_passed(seq) || g_rsx.dead) return;
    if ((s32)(seq - g_rsx.seq) > 0) rsx_fence();
    rsx_publish();
    t0 = spu_read_decrementer();
    while (!rsx_passed(seq))
    {
        const u32 t = spu_read_decrementer();
        if (t0 - t > (u32)TICKS_US * PATIENCE)
        {
            g_rsx.dead = 1;
            break;
        }
        while (t - spu_read_decrementer() < TICKS_US) {}
    }
    g_held += t0 - spu_read_decrementer();
}

static u32 *fence_words(u32 *p)
{
    const u32 v = ++g_rsx.seq;
    p[0] = 1 << 18 | R_SEMAPHORE_OFFSET;
    p[1] = 16 * LABEL_FENCE;
    p[2] = 1 << 18 | R_BACKEND_RELEASE;
    p[3] = (v & 0xFF00FF00) | (v >> 16 & 255) | (v & 255) << 16;
    return p + 4;
}

void rsx_fence(void)
{
    u32 *p = cmd(4);
    g_cmd = fence_words(p);
}

/* ---- the ring ---- */

/* Makes the word before p the new mark, which is the last one of a quadword */
static void mark(u32 *p)
{
    const u32 at = s_base + (u32)(p - s_room[s_half]) * 4 - 4;
    dma_wait(TAGS_DATA);
    p[-1] = GXS_JUMP | (g_boot.ringOffset + at);
    dma_put(s_room[s_half] + (s_sent - s_base) / 4, g_boot.ring + s_sent, at + 4 - s_sent, TAG_COMMANDS);
    put_word(GXS_JUMP | (g_boot.ringOffset + gxs_behind(g_rsx.mark)), g_boot.ring + g_rsx.mark, TAG_COMMANDS);
    g_rsx.mark = at;
    s_sent = at + 4;
}

void rsx_publish(void)
{
    u32 *p = g_cmd;
    if (p == s_room[s_half] + (s_sent - s_base) / 4) return;
    while (((u32)p & 15) != 12) *p++ = 0;
    g_cmd = ++p;
    mark(p);
}

static void begin(u32 at)
{
    s_base = at & ~(HALF - 1u);
    s_sent = at;
    g_cmd = s_room[s_half] + (at - s_base) / 4;
    g_cmdEnd = s_room[s_half] + (HALF - GXS_CMD_SPARE) / 4;
}

/* The piece is full. There is always room for a mark behind g_cmdEnd */
void cmd_next(void)
{
    u32 *p = g_cmd, *end = s_room[s_half] + HALF / 4;
    const u32 last = s_base / SEG, next = s_base + HALF < GXS_RING_END ? s_base + HALF : 0;
    while (p < end) *p++ = 0;
    dma_wait(1 << TAG_COMMANDS); /* the other one is there now */
    mark(p);
    s_half ^= 1;
    begin(next);
    if (next / SEG != last)
    {
        rsx_wait(g_rsx.fence[next / SEG]);
        g_cmd = fence_words(g_cmd);
        g_rsx.fence[last] = g_rsx.seq;
    }
}

/* ---- taking turns with the PPU ---- */

void rsx_give(void)
{
    rsx_publish();
    dma_wait(1 << TAG_COMMANDS);
}

void rsx_take(void)
{
    begin(gxs_behind(g_rsx.mark));
}

/* ---- registers ---- */

static Surface s_target;
static u32 s_attributes; /* so many addresses of vertices are written at once */

void rsx_forget(void)
{
    const W unknown = spu_splats(0xDEADBEEFu);
    W *p = (W *)g_reg, *end = p + 0x200;
    for (; p < end; p += 4) p[0] = p[1] = p[2] = p[3] = unknown;
    s_target.w = 0;
}

u32 *rows_out(u32 *p, const W *rows, u32 n)
{
    static const V same = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    const u32 off = (u32)p & 15;
    const V pick = (V)spu_add((W)same, (W)spu_splats((u8)(16 - off)));
    W *q = (W *)((u32)p & ~15u), last = spu_rlqwbyte(*q, (s32)off);
    const W *const end = rows + n;
    for (; rows < end; rows++)
    {
        const W v = *rows;
        *q++ = spu_shuffle(last, v, pick);
        last = v;
    }
    *q = spu_shuffle(last, last, pick);
    return p + 4 * n;
}

/* The RSX wants to hear it twice */
static u32 *viewport(u32 *p)
{
    const W *const v = (const W *)&g_reg[R_VIEWPORT_OFFSET >> 2];
    *p++ = head(R_VIEWPORT_OFFSET, 8);
    p = rows_out(p, v, 2);
    *p++ = head(R_VIEWPORT_OFFSET, 8);
    return rows_out(p, v, 2);
}

void rsx_viewport_z(u32 scale, u32 offset)
{
    u32 *p;
    if (g_reg[(R_VIEWPORT_OFFSET >> 2) + 6] == scale && g_reg[(R_VIEWPORT_OFFSET >> 2) + 2] == offset) return;
    rsx_change();
    p = cmd(18 + 3);
    g_reg[(R_VIEWPORT_OFFSET >> 2) + 6] = scale;
    g_reg[(R_VIEWPORT_OFFSET >> 2) + 2] = offset;
    g_cmd = viewport(p);
}

void rsx_scissor(u32 x, u32 y, u32 w, u32 h)
{
    const u32 a = w << 16 | x, b = h << 16 | y;
    u32 *p;
    if (g_reg[R_SCISSOR >> 2] == a && g_reg[(R_SCISSOR >> 2) + 1] == b) return;
    rsx_change();
    p = cmd(3);
    p[0] = head(R_SCISSOR, 2);
    p[1] = g_reg[R_SCISSOR >> 2] = a;
    p[2] = g_reg[(R_SCISSOR >> 2) + 1] = b;
    g_cmd = p + 3;
}

/* What rsxSetSurface() and ps3_rsx_target() write */
void rsx_target(const Surface *s)
{
    static const W LINES[4] = { /* the ones that are always the same */
        { 1 << 18 | R_DMA_COLOR0, V_DMA_VIDEO, 1 << 18 | R_DMA_COLOR1, V_DMA_VIDEO },
        { 2 << 18 | R_DMA_COLOR2, V_DMA_VIDEO, V_DMA_VIDEO, 1 << 18 | R_DMA_ZETA },
        { 4 << 18 | R_COLOR2_PITCH, 64, 64, 0 },
        { 0, 1 << 18 | R_RT_ENABLE, 1, 1 << 18 | R_WINDOW_OFFSET } };
    /* one pixel is two to it, see ps3_rsx_target(). What is drawn is cut to the real size by the scissor */
    const u32 w = s->w < 2 ? 2 : s->w, h = s->h < 2 ? 2 : s->h, zPitch = s->zPitch ? s->zPitch : 64;
    u32 *p, *const reg = &g_reg[R_VIEWPORT_OFFSET >> 2];
    if (s_target.colour == s->colour && s_target.w == s->w && s_target.h == s->h && s_target.pitch == s->pitch && s_target.zPitch == s->zPitch && s_target.depth == s->depth) return;
    rsx_change();
    s_target = *s;
    p = rows_out(cmd(32 + 5 + 18 + 3), LINES, 2);
    p[0] = V_DMA_VIDEO;
    p[1] = head(R_RT_FORMAT, 6);
    p[2] = log2_of(h) << 24 | log2_of(w) << 16 | 0x148; /* linear, A8R8G8B8, Z24S8 */
    p[3] = s->pitch, p[4] = s->colour, p[5] = s->zPitch ? s->depth : 0, p[6] = 0, p[7] = 64;
    p[8] = head(R_ZETA_PITCH, 1);
    p[9] = zPitch;
    p = rows_out(p + 10, LINES + 2, 2);
    p[0] = 0;
    p[1] = head(R_RT_HORIZ, 2);
    p[2] = w << 16, p[3] = h << 16;
    p[4] = head(R_SHADER_WINDOW, 1);
    p[5] = 1 << 12 | h;
    p[6] = head(R_SHADER_WINDOW, 1); /* fragment programs count lines from the top */
    p[7] = g_reg[R_SHADER_WINDOW >> 2] = s->h;
    p[8] = head(R_VIEWPORT, 2);
    p[9] = s->w << 16, p[10] = s->h << 16;
    reg[0] = reg[4] = bits((float)s->w * 0.5f);
    reg[1] = bits((float)s->h * 0.5f);
    reg[5] = reg[1] | 0x80000000u;
    reg[3] = reg[7] = 0;
    if (reg[2] == 0xDEADBEEF) reg[2] = reg[6] = 0;
    g_cmd = viewport(p + 11);
    rsx_scissor(0, 0, s->w, s->h);
}

void rsx_vertices(u32 offset, u32 stride, u32 where)
{
    static const u8 ORDER[16] = { 0, 1, 2, 3, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15, 6, 7 }; /* ps3_vp_attribute() */
    const u32 format = stride << 12 | 4 << 4 | V_FLOAT, n = stride < 6 ? stride : 6, inputs = g_reg[R_VP_INPUTS >> 2];
    u32 *p, *reg = &g_reg[R_VERTEX_ADDRESS >> 2], e;
    offset |= where << 31;
    for (e = 0; e < stride; e++)
        if (inputs >> ORDER[e] & 1) rsx_set(R_VERTEX_FORMAT + 4 * ORDER[e], format);
    if (reg[0] == offset && reg[n - 1] == offset + 16 * (n - 1) && s_attributes == n) p = 0;
    else
    {
        rsx_change();
        p = cmd(7);
        p[0] = head(R_VERTEX_ADDRESS, n);
        for (e = 0; e < n; e++) p[1 + e] = reg[e] = offset + 16 * e;
        g_cmd = p + 1 + n;
        s_attributes = n;
    }
    for (e = 6; e < stride; e++)
        if (inputs >> ORDER[e] & 1) rsx_set(R_VERTEX_ADDRESS + 4 * ORDER[e], offset + 16 * e);
}

void rsx_draw(u32 offset, u32 count, u32 where)
{
    static const W BEGIN[2] = { { 1 << 18 | R_VERTEX_CACHE2, 0, 0x40000000 | 3 << 18 | R_VERTEX_CACHE, 0 }, { 0, 0, 1 << 18 | R_BEGIN_END, V_TRIANGLES } };
    const u32 words = (count + 255) >> 8;
    u32 *p = cmd(14 + words + 3), at = 0;
    p[0] = head(R_INDEX_ADDRESS, 2);
    p[1] = offset;
    p[2] = V_INDEX16 | where;
    p = rows_out(p + 3, BEGIN, 2);
    *p++ = head_same(R_INDEX_BATCH, words);
    for (; count > 256; count -= 256, at += 256) *p++ = 255u << 24 | at;
    p[0] = (count - 1) << 24 | at;
    p[1] = head(R_BEGIN_END, 1);
    p[2] = 0;
    g_cmd = p + 3;
}

/* ---- the rings for vertices, indices and programs ---- */

static void ring_wait(GxsRing *r)
{
    r->round[r->seg]++;
    rsx_wait(r->fence[r->seg]);
}

static void ring_enter(GxsRing *r, u32 end)
{
    if (SELDOM(r->seg * r->segBytes + r->segBytes < end))
    {
        rsx_fence(); /* so that the pieces behind become free one after the other */
        do
        {
            r->seg = (r->seg + 1) % GXS_RING_SEGS;
            ring_wait(r);
        } while (r->seg * r->segBytes + r->segBytes < end);
    }
}

u32 ring_round(u32 k, u32 at)
{
    const GxsRing *r = ring_of(k);
    return r->round[at >> log2_of(r->segBytes)];
}

void ring_used(u32 k, u32 from, u32 bytes)
{
    GxsRing *r = ring_of(k);
    const u32 shift = log2_of(r->segBytes), last = (from + bytes - 1) >> shift;
    u32 s;
    if (!bytes) return;
    for (s = from >> shift; s <= last; s++) r->fence[s] = g_rsx.seq + 1;
}

u32 ring_get(u32 k, u32 bytes)
{
    GxsRing *r = ring_of(k);
    u32 p = (r->pos + 127) & ~127u;
    if (p + bytes > r->size)
    {
        /* the pieces up to the end are skipped, they count as entered */
        ring_enter(r, r->size);
        p = 0;
        r->seg = 0;
        ring_wait(r);
    }
    ring_enter(r, p + bytes);
    r->pos = p + bytes;
    ring_used(k, p, bytes);
    return p;
}

int ring_grow(u32 k, u32 from, u32 bytes)
{
    GxsRing *r = ring_of(k);
    if (from + bytes > r->size) return 0;
    if (from + bytes > r->pos)
    {
        ring_enter(r, from + bytes);
        r->pos = from + bytes;
    }
    return 1;
}
