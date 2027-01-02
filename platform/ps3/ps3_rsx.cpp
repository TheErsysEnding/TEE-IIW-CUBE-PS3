// HarissaCube PS3 Port - RSX: command buffer, memory, fences and flat drawing
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_rsx.h"
#include "ps3_gx_fp.h"
#include "ps3_gx_vp.h"
#include "ps3_spe.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ppu-lv2.h>
#include <rsx/rsx.h>
#include <sys/systime.h>
#include <sysutil/video.h>

#include "../../core/common/cx_log.h"

extern "C" s32 rsxContextCallback(gcmContextData *context, u32 count);

/*
 * Main memory the RSX can reach, in one piece (a multiple of 1 MB):
 * the command buffer, then the rings for vertices and indices.
 */
enum
{
    MB = 1024 * 1024,
    COMMAND_BYTES = 1 * MB, VERTEX_BYTES = 4 * MB, INDEX_BYTES = 1 * MB,
    HOST_BYTES = COMMAND_BYTES + VERTEX_BYTES + INDEX_BYTES,
    PROGRAM_BYTES = 2 * MB,
    LABEL_FENCE = 100,
    PICTURES = 2
};

gcmContextData *g_rsx;
u32 g_rsxReg[0x800];
u32 g_rsxDead;
u32 g_rsxSeq;
RsxRing g_rsxVertices, g_rsxIndices, g_rsxPrograms;
u8 *g_vram;
Ps3Screen g_rsxScreen;

static u8 *s_host;
static volatile u32 *s_label;
static u32 s_picture[PICTURES], s_nextPicture, s_flipping;
static volatile u32 s_errors, s_lastError;
static RsxSurface s_target;

static u64 now_us(void)
{
    u64 s = 0, ns = 0;
    sysGetCurrentTime(&s, &ns);
    return s * 1000000ull + ns / 1000ull;
}

/* ---- commands and fences ---- */

void (*g_rsxWrap)(u32 words);
void (*g_rsxKick)(void);

void ps3_rsx_wrap(u32 words)
{
    ps3_spe_sync(SPE_RING_DRAW);
    if (g_rsxWrap) g_rsxWrap(words);
    else rsxContextCallback(g_rsx, words);
}

void ps3_rsx_kick(void)
{
    ps3_spe_sync(SPE_RING_DRAW);
    if (g_rsxKick) g_rsxKick();
    else rsxFlushBuffer(g_rsx);
}

volatile u32 *ps3_rsx_label(void) { return s_label; }

u32 *ps3_rsx_fence_words(u32 *p)
{
    const u32 v = ++g_rsxSeq;
    p[0] = rsx_head(NV40TCL_SEMAPHORE_OFFSET, 1);
    p[1] = 16 * LABEL_FENCE;
    p[2] = rsx_head(NV40TCL_SEMAPHORE_BACKENDWRITE_RELEASE, 1);
    p[3] = (v & 0xFF00FF00u) | ((v >> 16) & 0xFF) | ((v & 0xFF) << 16);
    return p + 4;
}

void ps3_rsx_fence(void)
{
    u32 *p = rsx_begin(4);
    rsx_end(ps3_rsx_fence_words(p));
    ps3_rsx_kick();
}

int ps3_rsx_passed(u32 seq)
{
    return (s32)(*s_label - seq) >= 0;
}

/* Without an answer for that long (in microseconds) the RSX counts as stopped. RPCS3 translates programs while it draws */
#ifdef PS3_JIT_RPCS3
static const u64 PATIENCE = 120000000ull;
#else
static const u64 PATIENCE = 4000000ull;
#endif

u32 g_rsxSlept, g_rsxFlip;

void ps3_rsx_wait(u32 seq)
{
    u64 t0, t1;
    if (ps3_rsx_passed(seq) || g_rsxDead) return;
    if ((s32)(seq - g_rsxSeq) > 0) ps3_rsx_fence();
    else ps3_rsx_kick();
    t0 = t1 = now_us();
    while (!ps3_rsx_passed(seq))
    {
        usleep(20);
        t1 = now_us();
        if (t1 - t0 > PATIENCE)
        {
            gcmControlRegister volatile *c = gcmGetControlRegister();
            g_rsxDead = 1;
            CX_ERROR("[rsx] no answer: fence %u of %u, read %u; get %08X put %08X, %u errors, last %08X", seq, g_rsxSeq, *s_label, c->get,
                     c->put, s_errors, s_lastError);
            break;
        }
    }
    g_rsxSlept += (u32)(t1 - t0);
}

void ps3_rsx_finish(void)
{
    ps3_rsx_wait(g_rsxSeq + 1);
}

static void on_error(const u32 value)
{
    s_lastError = value;
    s_errors++;
}

int ps3_rsx_errors(u32 *last)
{
    if (last) *last = s_lastError;
    return (int)s_errors;
}

/* ---- when the screen changes ---- */

static volatile u64 s_blank, s_readyAt;

static u64 clock_us(void)
{
    u64 t;
    do __asm__ __volatile__("mftb %0" : "=r"(t));
    while (!(u32)t);
    return t * 10 / 798;
}

/* The system calls these two */
static void on_blank(const u32 head)
{
    (void)head;
    s_blank = ((s_blank >> 48) + 1) << 48 | clock_us();
}

static void on_queue(const u32 head) /* the RSX has come to the change of the picture: it is ready, and seen from the next vertical blank on */
{
    (void)head;
    s_readyAt = clock_us();
}

u64 ps3_rsx_blank(void) { return s_blank; }
int ps3_rsx_flipping(void) { return s_flipping && gcmGetFlipStatus() != 0; }
u64 ps3_rsx_ready(void) { return s_readyAt; }

/* ---- rings ---- */

static void ring_init(RsxRing *r, u8 *mem, u32 offset, u32 location, u32 size)
{
    memset(r, 0, sizeof(*r));
    r->mem = mem;
    r->offset = offset;
    r->location = location;
    r->size = size;
    r->segBytes = size / RSX_RING_SEGS;
}

/* The ring goes on up to the byte before end: wait for every piece that is new */
static void ring_enter(RsxRing *r, u32 end)
{
    u32 last = (end - 1) / r->segBytes;
    if (r->seg != last) ps3_rsx_fence(); /* so that the pieces behind become free one after the other */
    while (r->seg != last)
    {
        r->seg = (r->seg + 1) % RSX_RING_SEGS;
        r->round[r->seg]++;
        ps3_rsx_wait(r->fence[r->seg]);
    }
}

void ps3_ring_used(RsxRing *r, u32 from, u32 bytes)
{
    u32 s, last = (from + (bytes ? bytes - 1 : 0)) / r->segBytes;
    for (s = from / r->segBytes; s <= last && s < RSX_RING_SEGS; s++) r->fence[s] = g_rsxSeq + 1;
}

u32 ps3_ring_get(RsxRing *r, u32 bytes, u32 align)
{
    u32 p = (r->pos + align - 1) & ~(align - 1);
    if (!bytes) bytes = 1;
    if (p + bytes > r->size)
    {
        /* the pieces up to the end are skipped, they count as entered */
        ring_enter(r, r->size);
        r->seg = RSX_RING_SEGS - 1;
        p = 0;
        r->seg = 0;
        r->round[0]++;
        ps3_rsx_wait(r->fence[0]);
    }
    ring_enter(r, p + bytes);
    r->pos = p + bytes;
    ps3_ring_used(r, p, bytes);
    return p;
}

int ps3_ring_grow(RsxRing *r, u32 from, u32 bytes)
{
    if (from + bytes > r->size) return 0;
    if (from + bytes > r->pos)
    {
        ring_enter(r, from + bytes);
        r->pos = from + bytes;
    }
    return 1;
}

/* ---- video memory: blocks in units of 128 bytes, free ones in lists by size ---- */

enum { UNIT = 128, MAX_BLOCKS = 6000, BINS = 96, MAX_GARBAGE = 4096 };
struct Block
{
    u32 off, size;      /* units */
    u16 prev, next;     /* neighbours in memory */
    u16 before, after;  /* in the list of free blocks */
    u8 free, bin;
};
static Block s_block[MAX_BLOCKS];
static u16 s_spare, s_bin[BINS];
static u32 s_freeUnits;
static struct { u32 block, seq; } s_garbage[MAX_GARBAGE];
static u32 s_garbageHead, s_garbageTail;

static u32 bin_of(u32 units)
{
    u32 k = 31 - __builtin_clz(units);
    return k < 2 ? units : 4 * (k - 1) + ((units >> (k - 2)) & 3);
}

static void bin_add(u32 b)
{
    Block *k = &s_block[b];
    k->free = 1;
    k->bin = (u8)bin_of(k->size);
    k->before = 0;
    k->after = s_bin[k->bin];
    if (k->after) s_block[k->after].before = (u16)b;
    s_bin[k->bin] = (u16)b;
}

static void bin_remove(u32 b)
{
    Block *k = &s_block[b];
    if (k->before) s_block[k->before].after = k->after;
    else s_bin[k->bin] = k->after;
    if (k->after) s_block[k->after].before = k->before;
    k->free = 0;
}

static u32 new_block(void)
{
    u32 b = s_spare;
    if (b) s_spare = s_block[b].next;
    return b;
}

static void heap_init(u32 offset, u32 bytes)
{
    u32 i;
    memset(s_bin, 0, sizeof(s_bin));
    for (i = 1; i < MAX_BLOCKS; i++) s_block[i].next = (u16)(i + 1 < MAX_BLOCKS ? i + 1 : 0);
    s_spare = 1;
    s_garbageHead = s_garbageTail = 0;
    i = new_block();
    s_block[i].off = (offset + UNIT - 1) / UNIT;
    s_block[i].size = (offset + bytes) / UNIT - s_block[i].off;
    s_block[i].prev = s_block[i].next = 0;
    s_freeUnits = s_block[i].size;
    bin_add(i);
}

u32 ps3_vram_alloc(u32 bytes, u32 *offset)
{
    u32 units = (bytes + UNIT - 1) / UNIT, bin, b;
    if (!units) units = 1;
    for (bin = bin_of(units); bin < BINS; bin++)
        for (b = s_bin[bin]; b; b = s_block[b].after)
            if (s_block[b].size >= units)
            {
                Block *k = &s_block[b];
                bin_remove(b);
                if (k->size > units)
                {
                    u32 rest = new_block();
                    if (rest)
                    {
                        Block *r = &s_block[rest];
                        r->off = k->off + units;
                        r->size = k->size - units;
                        r->prev = (u16)b;
                        r->next = k->next;
                        if (k->next) s_block[k->next].prev = (u16)rest;
                        k->next = (u16)rest;
                        k->size = units;
                        bin_add(rest);
                    }
                }
                s_freeUnits -= k->size;
                *offset = k->off * UNIT;
                return b;
            }
    return 0;
}

static void vram_free(u32 b)
{
    Block *k = &s_block[b];
    u32 n = k->next, p = k->prev;
    s_freeUnits += k->size;
    if (n && s_block[n].free)
    {
        bin_remove(n);
        k->size += s_block[n].size;
        k->next = s_block[n].next;
        if (k->next) s_block[k->next].prev = (u16)b;
        s_block[n].next = s_spare;
        s_spare = (u16)n;
    }
    if (p && s_block[p].free)
    {
        bin_remove(p);
        s_block[p].size += k->size;
        s_block[p].next = k->next;
        if (k->next) s_block[k->next].prev = (u16)p;
        k->next = s_spare;
        s_spare = (u16)b;
        b = p;
    }
    bin_add(b);
}

u32 ps3_vram_collect(int wait)
{
    u32 gained = 0;
    while (s_garbageTail != s_garbageHead)
    {
        u32 g = s_garbageTail % MAX_GARBAGE;
        if (!ps3_rsx_passed(s_garbage[g].seq))
        {
            if (!wait) break;
            ps3_rsx_wait(s_garbage[g].seq);
        }
        gained += s_block[s_garbage[g].block].size * UNIT;
        vram_free(s_garbage[g].block);
        s_garbageTail++;
    }
    return gained;
}

void ps3_vram_retire(u32 block)
{
    if (!block) return;
    if (s_garbageHead - s_garbageTail >= MAX_GARBAGE) ps3_vram_collect(1);
    s_garbage[s_garbageHead % MAX_GARBAGE].block = block;
    s_garbage[s_garbageHead % MAX_GARBAGE].seq = g_rsxSeq + 1;
    s_garbageHead++;
}

u32 ps3_vram_free_bytes(void) { return s_freeUnits * UNIT; }

/* ---- drawing ---- */

void ps3_rsx_texture(RsxTexture *t, u32 offset, u32 format, u32 remap, u32 width, u32 height, u32 pitch, u32 levels)
{
    t->offset = offset;
    t->format = (GCM_LOCATION_RSX + 1) | NV40TCL_TEX_FORMAT_NO_BORDER | NV40TCL_TEX_FORMAT_DIMS_2D |
                (format << NV40TCL_TEX_FORMAT_FORMAT_SHIFT) | (levels << NV40TCL_TEX_FORMAT_MIPMAP_COUNT_SHIFT) | 0x8000;
    t->remap = remap;
    t->size = (width << NV40TCL_TEX_SIZE0_W_SHIFT) | height;
    t->pitch = (1u << NV40TCL_TEX_SIZE1_DEPTH_SHIFT) | pitch;
}

void ps3_rsx_bind(u32 unit, const RsxTexture *t, u32 wrap, u32 control, u32 filter)
{
    u32 v[7], k, first = 7, last = 0;
    u32 *reg = &g_rsxReg[NV40TCL_TEX_OFFSET(unit) >> 2];
    v[0] = t->offset;
    v[1] = t->format;
    v[2] = wrap;
    v[3] = control;
    v[4] = t->remap;
    v[5] = filter;
    v[6] = t->size;
    for (k = 0; k < 7; k++)
        if (reg[k] != v[k])
        {
            if (first == 7) first = k;
            last = k;
        }
    if (first < 7)
    {
        u32 *p = rsx_begin(8);
        *p++ = rsx_head(NV40TCL_TEX_OFFSET(unit) + 4 * first, last - first + 1);
        for (k = first; k <= last; k++) *p++ = reg[k] = v[k];
        rsx_end(p);
    }
    rsx_set(NV40TCL_TEX_SIZE1(unit), t->pitch);
}

static void viewport(void)
{
    /* the RSX wants to hear it twice */
    u32 *p = rsx_begin(18), *reg = &g_rsxReg[NV40TCL_VIEWPORT_OFFSET >> 2];
    u32 i, k;
    for (i = 0; i < 2; i++)
    {
        *p++ = rsx_head(NV40TCL_VIEWPORT_OFFSET, 8);
        for (k = 0; k < 8; k++) *p++ = reg[k];
    }
    rsx_end(p);
}

void ps3_rsx_viewport_z(float scale, float offset)
{
    u32 s = rsx_float(scale), o = rsx_float(offset);
    if (g_rsxReg[NV40TCL_VIEWPORT_SCALE_Z >> 2] == s && g_rsxReg[NV40TCL_VIEWPORT_TRANSLATE_Z >> 2] == o) return;
    g_rsxReg[NV40TCL_VIEWPORT_SCALE_Z >> 2] = s;
    g_rsxReg[NV40TCL_VIEWPORT_TRANSLATE_Z >> 2] = o;
    viewport();
}

void ps3_rsx_scissor(u32 x, u32 y, u32 w, u32 h)
{
    u32 a = (w << 16) | x, b = (h << 16) | y, *p;
    if (g_rsxReg[NV40TCL_SCISSOR_HORIZ >> 2] == a && g_rsxReg[NV40TCL_SCISSOR_VERT >> 2] == b) return;
    p = rsx_begin(3);
    p[0] = rsx_head(NV40TCL_SCISSOR_HORIZ, 2);
    p[1] = g_rsxReg[NV40TCL_SCISSOR_HORIZ >> 2] = a;
    p[2] = g_rsxReg[NV40TCL_SCISSOR_VERT >> 2] = b;
    rsx_end(p + 3);
}

void ps3_rsx_target(const RsxSurface *s)
{
    gcmSurface f;
    u32 i, *reg = &g_rsxReg[NV40TCL_VIEWPORT_OFFSET >> 2];
    if (!memcmp(&s_target, s, sizeof(*s))) return;
    s_target = *s;
    memset(&f, 0, sizeof(f));
    f.colorFormat = GCM_SURFACE_A8R8G8B8;
    f.colorTarget = GCM_SURFACE_TARGET_0;
    for (i = 0; i < 4; i++)
    {
        f.colorLocation[i] = GCM_LOCATION_RSX;
        f.colorPitch[i] = 64;
    }
    f.colorOffset[0] = s->colour;
    f.colorPitch[0] = s->pitch;
    f.depthFormat = GCM_SURFACE_ZETA_Z24S8;
    f.depthLocation = GCM_LOCATION_RSX;
    f.depthOffset = s->depth == RSX_NO_DEPTH ? 0 : s->depth;
    f.depthPitch = s->depth == RSX_NO_DEPTH ? 64 : s->zPitch;
    f.type = GCM_SURFACE_TYPE_LINEAR;
    f.antiAlias = GCM_SURFACE_CENTER_1;
    /* The library writes the size into the format as powers of two, and a 0 there stops the RSX for good. So one pixel is two to it: what is
     * drawn is cut to the real size by the scissor below */
    f.width = (u16)(s->width < 2 ? 2 : s->width);
    f.height = (u16)(s->height < 2 ? 2 : s->height);
    rsx_begin(64); /* room, so that the library does not hand over commands by itself */
    rsxSetSurface(g_rsx, &f);
    /* fragment programs count lines from the top */
    rsx_put(NV40TCL_SHADER_WINDOW, s->height);
    {
        u32 *p = rsx_begin(3);
        p[0] = rsx_head(NV40TCL_VIEWPORT_HORIZ, 2);
        p[1] = s->width << 16;
        p[2] = s->height << 16;
        rsx_end(p + 3);
    }
    reg[0] = rsx_float((float)s->width * 0.5f);
    reg[1] = rsx_float((float)s->height * 0.5f);
    reg[3] = 0;
    reg[4] = rsx_float((float)s->width * 0.5f);
    reg[5] = rsx_float((float)s->height * -0.5f);
    reg[7] = 0;
    viewport();
    ps3_rsx_scissor(0, 0, s->width, s->height);
}

/*
 * The command empties only the big texture cache. The small one in front of it keeps the last tiles that were read until the address of
 * the unit is written again, even if it is the same one: forgetting the addresses makes the next ps3_rsx_bind do that
 */
void ps3_rsx_textures_changed(void)
{
    u32 i;
    rsx_put(NV40TCL_TEX_CACHE_CTL, GCM_INVALIDATE_TEXTURE);
    for (i = 0; i < 16; i++) g_rsxReg[NV40TCL_TEX_OFFSET(i) >> 2] = 0xFFFFFFFFu;
}

void ps3_rsx_idle(void)
{
    rsx_put(NV40TCL_WAIT_FOR_IDLE, 0);
    ps3_rsx_textures_changed();
}

void ps3_rsx_clear(u32 x, u32 y, u32 w, u32 h, u32 argb, u32 z, u32 what)
{
    ps3_rsx_scissor(x, y, w, h);
    if (what & RSX_CLEAR_Z)
    {
        rsx_set(NV40TCL_CLEAR_VALUE_DEPTH, z << 8);
        what |= GCM_CLEAR_S;
    }
    if (what & RSX_CLEAR_COLOUR) rsx_set(NV40TCL_CLEAR_VALUE_COLOR, argb);
    rsx_put(NV40TCL_CLEAR_BUFFERS, what);
}

void ps3_rsx_vp_load(u32 where, const u32 *code, u32 instructions)
{
    u32 *p = rsx_begin(3);
    p[0] = rsx_head(NV40TCL_VP_UPLOAD_FROM_ID, 1);
    p[1] = where;
    rsx_end(p + 2);
    while (instructions)
    {
        u32 n = instructions > 8 ? 8 : instructions, k;
        p = rsx_begin(4 * n + 1);
        *p++ = rsx_head(NV40TCL_VP_UPLOAD_INST(0), 4 * n);
        for (k = 0; k < 4 * n; k++) *p++ = *code++;
        rsx_end(p);
        instructions -= n;
    }
}

void ps3_rsx_vp_use(u32 where, u32 inputs, u32 outputs)
{
    /* the start is written again whenever anything changes: a program may have been loaded to the same place */
    if (g_rsxReg[NV40TCL_VP_START_FROM_ID >> 2] == where && g_rsxReg[NV40TCL_VP_ATTRIB_EN >> 2] == inputs &&
        g_rsxReg[NV40TCL_VP_RESULT_EN >> 2] == outputs)
        return;
    rsx_put(NV40TCL_VP_START_FROM_ID, where);
    rsx_set(NV40TCL_VP_ATTRIB_EN, inputs);
    rsx_set(NV40TCL_VP_RESULT_EN, outputs);
    rsx_set(NV40TCL_CLIP_PLANE_ENABLE, outputs & PS3_VP_CLIP ? 2 : 0); /* seen where it is not negative */
}

void ps3_rsx_fp_use(u32 offset, u32 control, u32 texcoords, u32 projected)
{
    u32 i;
    rsx_set(NV40TCL_FP_ADDRESS, (GCM_LOCATION_RSX + 1) | offset);
    for (i = 0; i < 8; i++)
        if ((texcoords >> i) & 1) rsx_set(NV40TCL_TEX_COORD_CONTROL(i), ((projected >> i) & 1) ? 0 : 1);
    rsx_set(NV40TCL_FP_CONTROL, control);
}

/* The RSX reads a program when it gets its address. If this is the address it has already, it must get it once more */
void ps3_rsx_fp_new(u32 offset)
{
    u32 *has = &g_rsxReg[NV40TCL_FP_ADDRESS >> 2];
    if (*has == ((GCM_LOCATION_RSX + 1) | offset)) *has = 0;
}

void ps3_rsx_consts(u32 first, const float *v, u32 count)
{
    const u32 *s = (const u32 *)v;
    while (count)
    {
        u32 n = count > 8 ? 8 : count, k, *p = rsx_begin(4 * n + 2);
        *p++ = rsx_head(NV40TCL_VP_UPLOAD_CONST_ID, 4 * n + 1);
        *p++ = first;
        for (k = 0; k < 4 * n; k++) *p++ = *s++;
        rsx_end(p);
        first += n;
        count -= n;
    }
}

void ps3_rsx_attribute(u32 index, u32 components, u32 stride, u32 offset, u32 where)
{
    rsx_set(NV40TCL_VTXFMT(index), components ? (stride << NV40TCL_VTXFMT_STRIDE_SHIFT) | (components << NV40TCL_VTXFMT_SIZE_SHIFT) |
                                                    GCM_VERTEX_DATA_TYPE_F32
                                              : (u32)GCM_VERTEX_DATA_TYPE_F32);
    if (components) rsx_set(NV40TCL_VTXBUF_ADDRESS(index), (where << 31) | offset);
}

/* The vertices may lie where others were before: both vertex caches start over */
static void begin_triangles(u32 type, u32 count)
{
    /* room for all of it: between BEGIN and END no other piece of the command buffer may be entered */
    u32 *p = rsx_begin(8 + (count >> 8) + (count >> 17) + 4);
    p[0] = rsx_head(NV40TCL_VTX_CACHE_INVALIDATE2, 1);
    p[1] = 0;
    p[2] = rsx_head_same(NV40TCL_VTX_CACHE_INVALIDATE, 3);
    p[3] = p[4] = p[5] = 0;
    p[6] = rsx_head(NV40TCL_BEGIN_END, 1);
    p[7] = type;
    rsx_end(p + 8);
}

/* 256 vertices or indices per word. count is a multiple of 3 or 4, the pieces are not: the RSX puts them together again */
static void batches(u32 method, u32 start, u32 count)
{
    u32 *p;
    while (count)
    {
        u32 words = (count + 255) >> 8;
        if (words > 512) words = 512;
        p = rsx_begin(words + 1);
        *p++ = rsx_head_same(method, words);
        while (words--)
        {
            u32 n = count > 256 ? 256 : count;
            *p++ = ((n - 1) << 24) | start;
            start += n;
            count -= n;
        }
        rsx_end(p);
    }
    p = rsx_begin(2);
    p[0] = rsx_head(NV40TCL_BEGIN_END, 1);
    p[1] = NV40TCL_BEGIN_END_STOP;
    rsx_end(p + 2);
}

void ps3_rsx_draw_indexed(u32 offset, u32 count, u32 where, u32 first)
{
    u32 *p = rsx_begin(3);
    p[0] = rsx_head(NV40TCL_VB_INDEX_BATCH_OFFSET, 2);
    p[1] = offset;
    p[2] = (GCM_INDEX_TYPE_16B << 4) | where;
    rsx_end(p + 3);
    begin_triangles(NV40TCL_BEGIN_END_TRIANGLES, count);
    batches(NV40TCL_VB_INDEX_BATCH_DRAW, first, count);
}

void ps3_rsx_draw_arrays(u32 count)
{
    begin_triangles(NV40TCL_BEGIN_END_TRIANGLES, count);
    batches(NV40TCL_VB_VERTEX_BATCH, 0, count);
}

/* ---- flat drawing ---- */

enum { FLAT_QUADS = 256, FLAT_FLOATS = 8 };
static float s_flat[FLAT_QUADS * 4 * FLAT_FLOATS];
static u32 s_flatN;
static u32 s_blitOffset[2], s_blitControl[2];
static u32 s_flatInputs, s_flatOutputs;

void ps3_rsx_flat_program(u32 *inputs, u32 *outputs)
{
    *inputs = s_flatInputs;
    *outputs = s_flatOutputs;
}

void ps3_rsx_flat_states(void)
{
    u32 i;
    rsx_set(NV40TCL_DEPTH_TEST_ENABLE, 0);
    rsx_set(NV40TCL_DEPTH_WRITE_ENABLE, 0);
    rsx_set(NV40TCL_CULL_FACE_ENABLE, 0);
    rsx_set(0x374 /* logic op */, 0);
    rsx_set(NV40TCL_BLEND_ENABLE, 0);
    rsx_set(NV40TCL_COLOR_MASK, 0x01010101);
    ps3_rsx_scissor(0, 0, s_target.width, s_target.height);
    ps3_rsx_vp_use(RSX_VP_FLAT, s_flatInputs, s_flatOutputs);
    for (i = 0; i < 16; i++)
        if (i != 0 && i != 3 && i != 8) ps3_rsx_attribute(i, 0, 0, 0);
}

void ps3_rsx_flat_begin(const RsxTexture *t, int smooth, int mode)
{
    u32 f = smooth ? GCM_TEXTURE_LINEAR : GCM_TEXTURE_NEAREST;
    ps3_rsx_flat_states();
    if (mode == RSX_FLAT_BLEND || mode == RSX_FLAT_OVER)
    {
        rsx_set(NV40TCL_BLEND_ENABLE, 1);
        rsx_set(0x314, (mode == RSX_FLAT_OVER ? (u32)GCM_ONE : (u32)GCM_SRC_ALPHA) | ((u32)GCM_ONE << 16));
        rsx_set(0x318, GCM_ONE_MINUS_SRC_ALPHA | ((u32)GCM_ONE_MINUS_SRC_ALPHA << 16));
        rsx_set(NV40TCL_BLEND_EQUATION, 0x80068006);
    }
    ps3_rsx_bind(0, t, GCM_TEXTURE_CLAMP_TO_EDGE * 0x10101, 1u << NV40TCL_TEX_ENABLE_SHIFT,
                 (f << NV40TCL_TEX_FILTER_MIN_SHIFT) | (f << NV40TCL_TEX_FILTER_MAG_SHIFT) | (1 << NV40TCL_TEX_FILTER_CONV_SHIFT));
    ps3_rsx_fp_use(s_blitOffset[mode == RSX_FLAT_OPAQUE], s_blitControl[mode == RSX_FLAT_OPAQUE], 1, 0);
    s_flatN = 0;
}

void ps3_rsx_flat_kept(u32 offset, u32 quads, u32 where)
{
    ps3_rsx_attribute(0, 2, 4 * FLAT_FLOATS, offset, where);
    ps3_rsx_attribute(8, 2, 4 * FLAT_FLOATS, offset + 8, where);
    ps3_rsx_attribute(3, 4, 4 * FLAT_FLOATS, offset + 16, where);
    begin_triangles(NV40TCL_BEGIN_END_QUADS, quads * 4);
    batches(NV40TCL_VB_VERTEX_BATCH, 0, quads * 4);
}

u32 ps3_rsx_flat_keep(u32 offset)
{
    const u32 quads = s_flatN;
    memcpy(g_vram + offset, s_flat, quads * RSX_FLAT_QUAD_BYTES);
    s_flatN = 0;
    return quads;
}

void ps3_rsx_flat_end(void)
{
    u32 bytes = s_flatN * RSX_FLAT_QUAD_BYTES, at;
    if (!s_flatN) return;
    at = ps3_ring_get(&g_rsxVertices, bytes, 128);
    memcpy(g_rsxVertices.mem + at, s_flat, bytes);
    ps3_rsx_flat_kept(g_rsxVertices.offset + at, s_flatN, GCM_LOCATION_CELL);
    ps3_ring_used(&g_rsxVertices, at, bytes);
    s_flatN = 0;
}

void ps3_rsx_flat_quad(float x, float y, float w, float h, float u0, float v0, float u1, float v1, u32 colour)
{
    float sx = 2.0f / (float)s_target.width, sy = 2.0f / (float)s_target.height, *f, c[4];
    float x0 = x * sx - 1.0f, x1 = (x + w) * sx - 1.0f, y0 = 1.0f - y * sy, y1 = 1.0f - (y + h) * sy;
    u32 i;
    if (s_flatN == FLAT_QUADS) ps3_rsx_flat_end();
    f = s_flat + s_flatN++ * 4 * FLAT_FLOATS;
    c[0] = (float)((colour >> 16) & 255) * (1.0f / 255.0f);
    c[1] = (float)((colour >> 8) & 255) * (1.0f / 255.0f);
    c[2] = (float)(colour & 255) * (1.0f / 255.0f);
    c[3] = (float)(colour >> 24) * (1.0f / 255.0f);
    for (i = 0; i < 4; i++, f += FLAT_FLOATS)
    {
        f[0] = i == 1 || i == 2 ? x1 : x0;
        f[1] = i >= 2 ? y1 : y0;
        f[2] = i == 1 || i == 2 ? u1 : u0;
        f[3] = i >= 2 ? v1 : v0;
        f[4] = c[0], f[5] = c[1], f[6] = c[2], f[7] = c[3];
    }
}

/* ---- start and picture output ---- */

static int make_flat_programs(void)
{
    static u32 code[PS3_FP_MAX_WORDS];
    static Ps3FpPatch patch[PS3_FP_MAX_PATCH];
    static u32 vcode[PS3_VP_MAX_WORDS];
    Ps3FpProgram f;
    Ps3VpProgram v;
    u32 i;
    memset(&v, 0, sizeof(v));
    v.code = vcode;
    if (ps3_vp_flat(&v) || v.instructions > 512 - RSX_VP_FLAT) return -1;
    ps3_rsx_vp_load(RSX_VP_FLAT, vcode, v.instructions);
    s_flatInputs = v.inputs;
    s_flatOutputs = v.outputs;
    for (i = 0; i < 2; i++)
    {
        void *mem;
        memset(&f, 0, sizeof(f));
        f.code = code;
        f.patch = patch;
        if (ps3_fp_blit((int)i, &f) || f.patches) return -1;
        mem = rsxMemalign(128, f.words * 4);
        if (!mem) return -1;
        memcpy(mem, code, f.words * 4);
        rsxAddressToOffset(mem, &s_blitOffset[i]);
        s_blitControl[i] = f.control;
    }
    return 0;
}

void ps3_rsx_forget(void)
{
    u32 i;
    for (i = 0; i < 0x800; i++) g_rsxReg[i] = 0xDEADBEEF;
    memset(&s_target, 0, sizeof(s_target));
}

static void first_states(void)
{
    u32 i;
    ps3_rsx_forget();
    rsx_put(NV40TCL_DITHER_ENABLE, 0);
    rsx_put(NV40TCL_ALPHA_TEST_ENABLE, 0);
    rsx_put(NV40TCL_BLEND_ENABLE, 0);
    rsx_put(0x314, GCM_ONE | ((u32)GCM_ONE << 16));
    rsx_put(0x318, GCM_ZERO | ((u32)GCM_ZERO << 16));
    rsx_put(NV40TCL_BLEND_EQUATION, 0x80068006);
    rsx_put(NV40TCL_COLOR_MASK, 0x01010101);
    rsx_put(NV40TCL_BLEND_ENABLE_MRT, 0);
    rsx_put(0x370 /* colour mask of the other targets */, 0);
    rsx_put(0x374, 0);
    rsx_put(NV40TCL_COLOR_LOGIC_OP, 0x1503);
    rsx_put(NV40TCL_SHADE_MODEL, 0x1D01);
    rsx_put(NV40TCL_STENCIL_FRONT_ENABLE, 0);
    rsx_put(NV40TCL_STENCIL_BACK_ENABLE, 0);
    rsx_put(NV40TCL_DEPTH_BOUNDS_TEST_ENABLE, 0);
    rsx_put(NV40TCL_DEPTH_RANGE_NEAR, rsx_float(0.0f));
    rsx_put(NV40TCL_DEPTH_RANGE_FAR, rsx_float(1.0f));
    rsx_put(NV40TCL_DEPTH_CONTROL, 1 << 4); /* the depth is limited to 0..1; what is cut is up to the clip planes */
    rsx_put(NV40TCL_POLYGON_OFFSET_POINT_ENABLE, 0);
    rsx_put(NV40TCL_POLYGON_OFFSET_LINE_ENABLE, 0);
    rsx_put(NV40TCL_POLYGON_OFFSET_FILL_ENABLE, 0);
    rsx_put(NV40TCL_DEPTH_FUNC, 0x207);
    rsx_put(NV40TCL_DEPTH_WRITE_ENABLE, 0);
    rsx_put(NV40TCL_DEPTH_TEST_ENABLE, 0);
    rsx_put(NV40TCL_TWO_SIDE_LIGHT_EN, 0);
    rsx_put(NV40TCL_CLIP_PLANE_ENABLE, 0);
    rsx_put(NV40TCL_POLYGON_MODE_FRONT, 0x1B02);
    rsx_put(NV40TCL_POLYGON_MODE_BACK, 0x1B02);
    rsx_put(NV40TCL_CULL_FACE, GCM_CULL_BACK);
    rsx_put(NV40TCL_FRONT_FACE, GCM_FRONTFACE_CCW);
    rsx_put(NV40TCL_CULL_FACE_ENABLE, 0);
    rsx_put(NV40TCL_CYLINDRICAL_WRAP, 0);
    rsx_put(0x1738 /* added to every vertex address */, 0);
    rsx_put(0x173C /* and to every index */, 0);
    rsx_put(NV40TCL_RESTART_INDEX_ENABLE, 0);
    rsx_put(NV40TCL_DIVIDER_FREQUENCY_OP, 0);
    rsx_put(NV40TCL_TRANSFORM_TIMEOUT, 0x0020FFFF);
    rsx_put(NV40TCL_VP_TRANSFORM_BRANCH_BITS, 0);
    rsx_put(NV40TCL_POINT_SPRITE_CONTROL, 0);
    rsx_put(NV40TCL_ZCULL_ENABLE, 0);
    rsx_put(NV40TCL_ZCULL_STATS_ENABLE, 0);
    for (i = 0; i < 16; i++)
    {
        rsx_put(NV40TCL_VTXFMT(i), GCM_VERTEX_DATA_TYPE_F32);
        rsx_put(NV40TCL_TEX_ENABLE(i), 0);
        rsx_put(NV40TCL_TEX_CONTROL2(i), 0x2DC0); /* normally 0x2DC8, which goes from one level to the next twice as fast */
    }
    rsx_begin(8 * 3); /* room, so that the library does not hand over commands by itself */
    for (i = 0; i < 8; i++) rsxSetViewportClip(g_rsx, (u8)i, 4095, 4095);
}

int ps3_rsx_init(void)
{
    videoState state;
    videoResolution res;
    videoConfiguration vcfg;
    gcmConfiguration cfg;
    void *mem;
    u32 i, offset, bytes;

    s_host = (u8 *)memalign(MB, HOST_BYTES);
    if (!s_host) return -1;
    if (rsxInit(&g_rsx, COMMAND_BYTES, HOST_BYTES, s_host) != 0 || !g_rsx) return -2;
    gcmGetConfiguration(&cfg);
    g_vram = (u8 *)cfg.localAddress;
    gcmSetGraphicsHandler(on_error);
    s_label = (volatile u32 *)gcmGetLabelAddress(LABEL_FENCE);
    *s_label = 0;
    g_rsxSeq = 0;
    g_rsxDead = 0;

    memset(&state, 0, sizeof(state));
    videoGetState(0, 0, &state);
    videoGetResolution(state.displayMode.resolution, &res);
    memset(&vcfg, 0, sizeof(vcfg));
    vcfg.resolution = state.displayMode.resolution;
    vcfg.format = VIDEO_BUFFER_FORMAT_XRGB;
    vcfg.pitch = res.width * 4;
    vcfg.aspect = VIDEO_ASPECT_AUTO;
    videoConfigure(0, &vcfg, NULL, 0);
    videoGetState(0, 0, &state);
    g_rsxScreen.width = res.width;
    g_rsxScreen.height = res.height;
    g_rsxScreen.wide = state.displayMode.aspect != VIDEO_ASPECT_4_3;

    gcmSetFlipMode(GCM_FLIP_VSYNC);
    gcmSetVBlankHandler(on_blank);
    gcmSetQueueHandler(on_queue);
    for (i = 0; i < PICTURES; i++)
    {
        mem = rsxMemalign(128, res.width * 4 * res.height);
        if (!mem) return -3;
        memset(mem, 0, res.width * 4 * res.height);
        rsxAddressToOffset(mem, &s_picture[i]);
        gcmSetDisplayBuffer((u8)i, s_picture[i], res.width * 4, res.width, res.height);
    }
    gcmResetFlipStatus();
    s_nextPicture = 0;
    s_flipping = 0;

    if (gcmAddressToOffset(s_host + COMMAND_BYTES, &offset)) return -4;
    ring_init(&g_rsxVertices, s_host + COMMAND_BYTES, offset, GCM_LOCATION_CELL, VERTEX_BYTES);
    if (gcmAddressToOffset(s_host + COMMAND_BYTES + VERTEX_BYTES, &offset)) return -4;
    ring_init(&g_rsxIndices, s_host + COMMAND_BYTES + VERTEX_BYTES, offset, GCM_LOCATION_CELL, INDEX_BYTES);
    mem = rsxMemalign(128, PROGRAM_BYTES);
    if (!mem) return -4;
    rsxAddressToOffset(mem, &offset);
    ring_init(&g_rsxPrograms, (u8 *)mem, offset, GCM_LOCATION_RSX, PROGRAM_BYTES);

    first_states();
    if (make_flat_programs()) return -5;

    /* the rest is for textures */
    for (bytes = cfg.localSize & ~(MB - 1); bytes >= 16 * MB; bytes -= MB)
    {
        mem = rsxMemalign(128, bytes);
        if (mem) break;
    }
    if (bytes < 16 * MB) return -6;
    rsxAddressToOffset(mem, &offset);
    heap_init(offset, bytes);
    ps3_rsx_finish();
    CX_INFO("[rsx] %ux%u (%s), %u MB for textures of %u MB video memory at %p, %u MB main memory, %u/%u MHz", g_rsxScreen.width, g_rsxScreen.height,
            g_rsxScreen.wide ? "16:9" : "4:3", bytes / MB, cfg.localSize / MB, (void *)g_vram, HOST_BYTES / MB, cfg.coreFreq / 1000000, cfg.memoryFreq / 1000000);
    return g_rsxDead ? -7 : 0;
}

void ps3_rsx_shutdown(void)
{
    if (!g_rsx) return;
    ps3_rsx_finish();
    /* the memory stays: the RSX has it mapped until the program ends */
}

/*
 * The RSX stops at a change of the picture until the system has dealt with it, but its reading unit goes on with what comes behind. Where the
 * commands are handed over by jumps (g_rsxKick) it would hop from one to the next in that time, and then the system has refused a change now and
 * then (error 0x200), after which the RSX stands still for good. With so many methods that do nothing the queue between the two is full before
 * the next jump comes: it holds 512, twice as many are here
 */
enum { FLIP_REST = 1024 };
static void flip_rest(void)
{
    u32 *p = rsx_begin(1 + FLIP_REST);
    *p++ = rsx_head_same(0x100 /* NOP */, FLIP_REST);
    memset(p, 0, 4 * FLIP_REST);
    rsx_end(p + FLIP_REST);
}

/* The picture did not change in time: does the RSX still do anything? */
static int answers(void)
{
    gcmControlRegister volatile *c = gcmGetControlRegister();
    const u64 t0 = now_us();
    int yes;
    ps3_rsx_fence();
    while (!(yes = ps3_rsx_passed(g_rsxSeq)) && now_us() - t0 < 500000) usleep(100);
    CX_ERROR("[rsx] fence %u of %u, get %08X put %08X, %u errors, last %08X: the RSX %s", *s_label, g_rsxSeq, c->get, c->put, s_errors, s_lastError,
             yes ? "goes on" : "stands still");
    return yes;
}

void ps3_rsx_begin_picture(void)
{
    RsxSurface s;
    if (s_flipping)
    {
        u64 t0 = now_us();
        u64 t1 = t0;
        while (gcmGetFlipStatus() != 0 && !g_rsxDead)
        {
            /* an SPE has the commands ready long before the picture needs them, and the main thread shares the core */
            usleep(!g_rsxKick ? 100 : ps3_rsx_passed(g_rsxFlip) ? 50 : 300);
            t1 = now_us();
            if (t1 - t0 > PATIENCE)
            {
                CX_ERROR("[rsx] the picture never changed");
                if (g_rsxKick && answers()) break;
                g_rsxDead = 1;
            }
        }
        g_rsxSlept += (u32)(t1 - t0);
        gcmResetFlipStatus();
        s_flipping = 0;
    }
    s.colour = s_picture[s_nextPicture];
    s.pitch = g_rsxScreen.width * 4;
    s.depth = RSX_NO_DEPTH;
    s.zPitch = 0;
    s.width = g_rsxScreen.width;
    s.height = g_rsxScreen.height;
    ps3_rsx_target(&s);
}

void ps3_rsx_end_picture(void)
{
    static int s_noFlips;
    s32 failed;
    ps3_rsx_fence();
    rsx_begin(g_rsxKick ? 64 + 1 + FLIP_REST : 64); /* room here too, all in one piece */
    s_readyAt = 0;
    failed = gcmSetFlip(g_rsx, (u8)s_nextPicture);
    if (failed && s_noFlips++ < 3) CX_ERROR("[rsx] the change of the picture was not taken: %08X", failed);
    if (g_rsxKick)
    {
        flip_rest();
        ps3_rsx_fence(); /* the RSX stands still at the change until the system has done it: when it has passed this, the picture has changed */
        g_rsxFlip = g_rsxSeq;
    }
    /* every flip runs the commands at the start of the command buffer: the registers hold the system's own values again */
    first_states();
    ps3_rsx_kick();
    s_flipping = !failed;
    s_nextPicture = (s_nextPicture + 1) % PICTURES;
    ps3_vram_collect(0);
}
