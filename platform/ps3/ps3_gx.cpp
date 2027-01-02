// HarissaCube PS3 Port - GX drawing on the RSX
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_gx.h"
#include "ps3_gx_fp.h"
#include "ps3_gx_vp.h"
#include "ps3_gx_vtx.h"
#include "ps3_rsx.h"
#include "ps3_spe.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <rsx/rsx.h>

#include "../../core/common/cx_atomic.h"
#include "../../core/common/cx_log.h"
#include "../../core/common/cx_mem.h"
#include "../../core/hw/cx_hw.h"
#include "../../core/mem/cx_bus.h"

int g_ps3GxVertexPrograms = 1;
Ps3GxStats g_ps3GxStats;
extern int g_cxDlCache, g_cxDlcRuns;
extern volatile u32 g_cxDlcEpoch;

namespace
{

enum
{
    FP_BINS = 512, FP_RECENT = 3,
    VP_BINS = 64, VP_LOADED = 64, VP_ROOM = RSX_VP_FLAT,
    TEX_MAX = 3072, TEX_BINS = 1024, TEX_PITCH = 64,
    IMAGES = 96, COPIES = 64, PRELOADS = 16, XFBS = 6,
    BATCH_VERTICES = 1024 * 1024, BATCH_INDICES = 256 * 1024, /* bytes of one draw: a quarter of the rings */
    KEEP_BYTES = 32 * 1024 * 1024,                            /* for display lists that stay the same */
    XF_VIEWPORT = 0x101A,
    EFB_PITCH = CX_EFB_W * 4,
    PEEK_M2MF = 1 << 13, /* the part of the RSX that copies memory, as in rsxSetTransferData() */
    FMT_RGBA8 = 6, FMT_C4 = 8, FMT_C8 = 9, FMT_C14X2 = 10, FMT_CMPR = 14
};

/* A fragment program. Constants sit inside of the code, so every set of them needs a copy of its own */
struct Fp
{
    Fp *next;
    u64 hash;
    u32 proj, unit;
    int bad;
    Ps3FpProgram f;
    u32 offset;         /* where the RSX reads it when there is nothing to fill in */
    u32 block;          /* and the block of video memory there */
    u32 used;           /* so many constants are in it */
    u32 shared;         /* where the SPE finds it, 0: nowhere yet */
    s16 *dyn;           /* these */
    struct Recent
    {
        u32 valid, pos, round;
        float *v;
    } recent[FP_RECENT];
    u32 turn;
};

struct Vp
{
    Vp *next;
    u64 hash;
    u32 texcoords, colours;
    int bad;
    u32 *code;
    u32 instructions, inputs, outputs;
    s32 where;          /* the place in the RSX, -1: not there */
    u32 shared;         /* as in Fp */
};

/* Something the RSX has drawn that is used as a texture */
struct Image
{
    u32 block, refs;
    RsxSurface s;
    RsxTexture t;
};

/* Where the blocks of a texture or of a copy of the EFB are in RAM */
struct Area
{
    u32 addr, stride, format;
    u32 w, h;           /* in blocks */
};

struct Copy
{
    Image *img;
    Area at;
    u32 bytes;
    u64 mark;           /* what was in RAM there: when it changes, the program has written something else there */
    u32 made, used, checked;
    int covered;        /* a newer one lies on a part of it */
    /* only with the graphics front end on an SPE */
    int parked;         /* another one has taken its place, its image waits for the next copy of this kind */
    int listed;         /* the SPE knows the textures it lies in: */
    u16 in[4];          /* Tex::place */
};

struct Preload
{
    Image *img;
    u32 line, stamp;
};

struct Xfb
{
    Image *img;
    u32 addr, stride, w, lines, made, picture;
    u64 mark;
};

/* The parts of the picture on the screen, older ones first */
struct Parts
{
    u32 n, which[XFBS];
    s32 line[XFBS], col[XFBS];
};

struct Tex
{
    u64 key, hash, quick;
    CxGxTex src;
    RsxTexture t;
    RsxSurface s;
    Area at;            /* stride 0: no copy can be a part of it */
    u32 block, levels;
    u32 checked, used, gen, inval, lock;
    u32 parts;          /* the newest copy that is in it */
    u16 next, span;
    u8 valid, stale;    /* stale: there may be newer ones */
    u32 place, version; /* in the table for the SPE: 1 + number, 0 = not there; goes up when it was read from RAM again */
};

/* Where the textures are in RAM, one after the other: every copy of the EFB has to find those it may be a part of */
struct Span
{
    u32 from, to, tex;
};

struct State
{
    CxSystem *sys;
    int apart;          /* a thread of its own draws: the game goes on meanwhile, and gx_settle() is called */
    CxGxBackend be;
    RsxSurface efb;
    RsxTexture efbColour, efbDepth;
    RsxTexture white;
    u32 frame;          /* display copies, or fields when there are none */
    u32 made;           /* counts copies */
    u32 pictures;
    u32 stamp;          /* goes up when a texture may have become another one */
    u32 lock;

    /* what is set up for the pixels */
    int pixels;
    u32 serial, proj, seen;
    Fp *fp;
    u32 fpPos;
    float dyn[FPC_COUNT];

    /* a second pass writes the alpha: 0 = not needed, 1 = before the colours, 2 = after them */
    int alpha;
    Fp *fpAlpha;
    u32 fpAlphaPos, fpAt[2];    /* 0: colours, 1: alpha */
    u32 state[2][5];            /* the registers of ALPHA_REGS for both */
    u16 size[8][2];

    /* vertices that wait for being drawn */
    u32 vn, in, vPos, iPos, stride;
    u64 key;
    int skip;
    u32 kick;

    /* display lists that stay the same */
    u32 keep, keepAt, keepUsed; /* the block, where it lies, how much of it is taken */
    u32 keepGen, keepFull, keepRest;

    float consts[CX_VS_CONSTS][4];
    int constsOk;

    Vp *loaded[VP_LOADED];
    u32 loadedN, vpNext;
};

State s;
Fp *s_fp[FP_BINS];
Vp *s_vp[VP_BINS];
Image s_image[IMAGES];
Copy s_copy[COPIES];
Preload s_pre[PRELOADS];
Xfb s_xfb[XFBS];
Tex s_tex[TEX_MAX + 1];         /* 0 is no texture */
u16 s_texBin[TEX_BINS], s_texFree;
Span s_span[TEX_MAX];
u32 s_spans;
u32 s_fpCode[PS3_FP_MAX_WORDS];
Ps3FpPatch s_fpPatch[PS3_FP_MAX_PATCH];
u32 s_vpCode[PS3_VP_MAX_WORDS];

/* For the graphics front end on an SPE, see ps3_gx_share.inl */
struct Share
{
    int on, dlCache;
    u32 touched, did;           /* GXS_TOUCHED_*; GXS_WANT_*: the last draw had a program, or none because it is bad */
    u32 unit, proj;             /* what it was made for */
    Fp *fp;
    Vp *vp;
    u32 tex[8], m, force;       /* the textures of the units; the unit find_map is at; those that have to be compared with all of the RAM */
    u32 copies, texs, objects, marks, newCopies;
} s_share;
void share_tex(const Tex *e);
void share_seen(Tex *e);
void share_parts(const Tex *e);
Copy *share_slot(const Area *a, u32 w, u32 h);
u32 share_unpark(void);
void share_checked(const Tex *e);
void share_drop(void);
u32 vram_get(u32 bytes, u32 *offset);

/*
 * Every new place of a game brings programs of its own. All of them together would take all the memory there is in some hours, and then there is none for
 * the files either. So when they take too much all of them go, and those that are still needed are made again, which takes two or three pictures.
 */
enum { PROGRAM_BYTES = 2 * 1024 * 1024, PROGRAM_FEW = 256 * 1024 };
u32 s_programBytes;

/* There was no memory for one: when the others are to blame they go */
void programs_failed(void)
{
    if (s_programBytes > PROGRAM_FEW) s_programBytes = PROGRAM_BYTES + 1;
}

/* ---- fragment programs ---- */

Fp *find_fp(u64 hash, u32 proj, u32 unit)
{
    Fp *f;
    for (f = s_fp[(hash ^ (hash >> 32) ^ proj ^ unit) % FP_BINS]; f; f = f->next)
        if (f->hash == hash && f->proj == proj && f->unit == unit) return f;
    return NULL;
}

/* Keeps the program that is in s_fpCode. rc: what the generator returned */
Fp *keep_fp(u64 hash, u32 proj, u32 unit, const Ps3FpProgram *made, int rc)
{
    Fp *f = (Fp *)calloc(1, sizeof(Fp));
    u32 bin = (u32)((hash ^ (hash >> 32) ^ proj ^ unit) % FP_BINS), i, k;
    s16 seen[FPC_COUNT];
    if (!f)
    {
        programs_failed();
        return NULL;
    }
    s_programBytes += sizeof(Fp);
    f->hash = hash;
    f->proj = proj;
    f->unit = unit;
    f->next = s_fp[bin];
    s_fp[bin] = f;
    f->bad = 1;
    if (rc) return f;
    f->f = *made;
    f->f.code = (u32 *)malloc(made->words * 4);
    f->f.patch = (Ps3FpPatch *)malloc((made->patches + 1) * sizeof(Ps3FpPatch));
    if (!f->f.code || !f->f.patch)
    {
        programs_failed();
        return f;
    }
    s_programBytes += made->words * 4 + (made->patches + 1) * (u32)sizeof(Ps3FpPatch);
    memcpy(f->f.code, made->code, made->words * 4);
    memcpy(f->f.patch, made->patch, made->patches * sizeof(Ps3FpPatch));
    if (!made->patches)
    {
        f->block = vram_get(made->words * 4, &f->offset);
        if (!f->block) return f;
        memcpy(g_vram + f->offset, made->code, made->words * 4);
    }
    else
    {
        memset(seen, 0, sizeof(seen));
        for (i = 0; i < made->patches; i++)
            if (!seen[made->patch[i].dyn])
            {
                seen[made->patch[i].dyn] = 1;
                f->used++;
            }
        f->dyn = (s16 *)malloc(f->used * (sizeof(s16) + FP_RECENT * sizeof(float)) + 8);
        if (!f->dyn)
        {
            programs_failed();
            return f;
        }
        s_programBytes += f->used * (u32)(sizeof(s16) + FP_RECENT * sizeof(float)) + 8;
        for (i = k = 0; i < FPC_COUNT; i++)
            if (seen[i]) f->dyn[k++] = (s16)i;
        for (i = 0; i < FP_RECENT; i++) f->recent[i].v = (float *)(f->dyn + ((f->used + 1) & ~1u)) + i * f->used;
    }
    f->bad = 0;
    g_ps3GxStats.fragmentPrograms++;
    return f;
}

/* Where the RSX finds the program with these constants */
u32 place_fp(Fp *f, const float *dyn)
{
    RsxRing *r = &g_rsxPrograms;
    u32 bytes = f->f.words * 4, i, k;
    Fp::Recent *q;
    if (!f->f.patches)
    {
        s.fpPos = ~0u;
        return f->offset;
    }
    for (i = 0; i < FP_RECENT; i++)
    {
        q = &f->recent[i];
        if (!q->valid || r->round[q->pos / r->segBytes] != q->round) continue;
        for (k = 0; k < f->used && q->v[k] == dyn[f->dyn[k]]; k++) {}
        if (k < f->used) continue;
        ps3_ring_used(r, q->pos, bytes);
        s.fpPos = q->pos;
        return r->offset + q->pos;
    }
    q = &f->recent[f->turn++ % FP_RECENT];
    q->pos = ps3_ring_get(r, bytes, 128);
    q->round = r->round[q->pos / r->segBytes];
    q->valid = 1;
    for (k = 0; k < f->used; k++) q->v[k] = dyn[f->dyn[k]];
    ps3_fp_write(&f->f, dyn, (u32 *)(r->mem + q->pos));
    ps3_rsx_fp_new(r->offset + q->pos);
    g_ps3GxStats.patched++;
    s.fpPos = q->pos;
    return r->offset + q->pos;
}

/* ---- vertex programs ---- */

Vp *get_vp(const CxGxVsKey *key, u32 texcoords, u32 colours)
{
    u64 hash = key ? key->hash : 0x70617373ull;
    u32 bin = (u32)((hash ^ (hash >> 32) ^ (texcoords << 4) ^ colours) % VP_BINS);
    Ps3VpProgram made;
    Vp *v;
    for (v = s_vp[bin]; v; v = v->next)
        if (v->hash == hash && v->texcoords == texcoords && v->colours == colours) return v->bad ? NULL : v;
    v = (Vp *)calloc(1, sizeof(Vp));
    if (!v)
    {
        programs_failed();
        return NULL;
    }
    s_programBytes += sizeof(Vp);
    v->hash = hash;
    v->texcoords = texcoords;
    v->colours = colours;
    v->where = -1;
    v->bad = 1;
    v->next = s_vp[bin];
    s_vp[bin] = v;
    memset(&made, 0, sizeof(made));
    made.code = s_vpCode;
    if (key ? ps3_vp_gx(key, texcoords, colours, &made) : ps3_vp_pass(texcoords, colours, &made))
        CX_ERROR("[gx] no vertex program for inputs %04X, %u texture coordinates, %u colours", key ? key->inputs : 0,
                 key ? key->numTexGen : 8, key ? key->numChan : 2);
    else if (made.instructions > VP_ROOM) CX_ERROR("[gx] vertex program with %u instructions is too long", made.instructions);
    else if ((v->code = (u32 *)malloc(made.instructions * 16)) != NULL)
    {
        memcpy(v->code, s_vpCode, made.instructions * 16);
        s_programBytes += made.instructions * 16;
        v->instructions = made.instructions;
        v->inputs = made.inputs;
        v->outputs = made.outputs;
        v->bad = 0;
        g_ps3GxStats.vertexPrograms++;
    }
    else programs_failed();
    return v->bad ? NULL : v;
}

void use_vp(Vp *v)
{
    if (v->where < 0)
    {
        u32 n = v->instructions, i;
        if (s.vpNext + n > VP_ROOM) s.vpNext = 0;
        for (i = 0; i < s.loadedN;)
        {
            Vp *o = s.loaded[i];
            if ((u32)o->where < s.vpNext + n && (u32)o->where + o->instructions > s.vpNext)
            {
                o->where = -1;
                s.loaded[i] = s.loaded[--s.loadedN];
            }
            else i++;
        }
        if (s.loadedN == VP_LOADED)
        {
            s.loaded[0]->where = -1;
            s.loaded[0] = s.loaded[--s.loadedN];
        }
        v->where = (s32)s.vpNext;
        s.loaded[s.loadedN++] = v;
        s.vpNext += n;
        ps3_rsx_vp_load((u32)v->where, v->code, n);
        s_share.touched |= 4;
        g_rsxReg[NV40TCL_VP_START_FROM_ID >> 2] = ~0u;
        g_ps3GxStats.vertexLoads++;
    }
    ps3_rsx_vp_use((u32)v->where, v->inputs, v->outputs);
}

/* All of them go. No batch waits for being drawn, and what the RSX still reads stays until it has done so */
void programs_drop(void)
{
    u32 i;
    for (i = 0; i < FP_BINS; i++)
        while (s_fp[i])
        {
            Fp *f = s_fp[i];
            s_fp[i] = f->next;
            ps3_vram_retire(f->block);
            if (!f->shared) free(f->f.code); /* else it lies in a piece of share_room() */
            free(f->f.patch);
            free(f->dyn);
            free(f);
        }
    for (i = 0; i < VP_BINS; i++)
        while (s_vp[i])
        {
            Vp *v = s_vp[i];
            s_vp[i] = v->next;
            if (!v->shared) free(v->code);
            free(v);
        }
    s.pixels = 0;
    s.fp = s.fpAlpha = NULL;
    s.loadedN = 0;
    s.vpNext = 0;
    share_drop();
    s_programBytes = 0;
}

/* ---- video memory for textures ---- */

void tex_drop(u32 n)
{
    Tex *e = &s_tex[n];
    u16 *p = &s_texBin[(e->key ^ (e->key >> 32)) % TEX_BINS];
    while (*p != n) p = &s_tex[*p].next;
    *p = e->next;
    s_span[e->span] = s_span[--s_spans];
    s_tex[s_span[e->span].tex].span = e->span;
    ps3_vram_retire(e->block);
    e->valid = 0;
    share_tex(e);
    e->place = 0;
    if (s_share.on) share_parts(e);
    e->next = s_texFree;
    s_texFree = (u16)n;
}

void image_drop(Image *m)
{
    if (!m || --m->refs) return;
    ps3_vram_retire(m->block);
    m->block = 0;
}

/* Textures that were not drawn for longer than age frames make room */
u32 drop_older(u32 age)
{
    u32 n, dropped = 0;
    for (n = 1; n <= TEX_MAX; n++)
        if (s_tex[n].valid && s_tex[n].lock != s.lock && (share_seen(&s_tex[n]), s.frame - s_tex[n].used > age))
        {
            tex_drop(n);
            dropped++;
        }
    g_ps3GxStats.evicted += dropped;
    return dropped;
}

u32 vram_get(u32 bytes, u32 *offset)
{
    static const u32 ages[6] = { 600, 120, 30, 5, 1, 0 };
    u32 b = ps3_vram_alloc(bytes, offset), i;
    if (b) return b;
    if (ps3_vram_collect(0) && (b = ps3_vram_alloc(bytes, offset)) != 0) return b;
    if (share_unpark())
    {
        ps3_vram_collect(1);
        b = ps3_vram_alloc(bytes, offset);
        if (b) return b;
    }
    for (i = 0; i < 6; i++)
    {
        if (!drop_older(ages[i])) continue;
        ps3_vram_collect(1);
        b = ps3_vram_alloc(bytes, offset);
        if (b) return b;
    }
    /* textures of this very frame that no unit holds now */
    s.frame++;
    if (drop_older(0))
    {
        ps3_vram_collect(1);
        b = ps3_vram_alloc(bytes, offset);
    }
    if (!b)
    {
        static u32 told;
        if (told++ < 8) CX_ERROR("[gx] no video memory for %u KB, %u KB free", bytes / 1024, ps3_vram_free_bytes() / 1024);
        g_ps3GxStats.failed++;
    }
    return b;
}

void surface_of(RsxSurface *o, u32 offset, u32 pitch, u32 w, u32 h)
{
    o->colour = offset;
    o->pitch = pitch;
    o->depth = RSX_NO_DEPTH;
    o->zPitch = 0;
    o->width = w;
    o->height = h;
}

Image *image_new(u32 w, u32 h)
{
    u32 i, pitch = (w * 4 + TEX_PITCH - 1) & ~(TEX_PITCH - 1u), offset = 0;
    for (i = 0; i < IMAGES && s_image[i].refs; i++) {}
    if (i == IMAGES) return NULL;
    s_image[i].block = vram_get(pitch * h, &offset);
    if (!s_image[i].block) return NULL;
    s_image[i].refs = 1;
    surface_of(&s_image[i].s, offset, pitch, w, h);
    ps3_rsx_texture(&s_image[i].t, offset, RSX_TEX_ARGB8, RSX_REMAP_PLAIN, w, h, pitch, 1);
    return &s_image[i];
}

/* An image of that size to draw into: the one that is there if nothing else needs it */
Image *image_for(Image *old, u32 w, u32 h)
{
    if (old && old->refs == 1 && old->s.width == w && old->s.height == h) return old;
    image_drop(old);
    return image_new(w, h);
}

/* ---- textures from RAM ---- */

void block_of(u32 fmt, u32 *w, u32 *h, u32 *bytes)
{
    *w = *h = 4;
    *bytes = fmt == FMT_RGBA8 ? 64 : 32;
    if (fmt == 0 || fmt == FMT_C4 || fmt == FMT_CMPR) *w = *h = 8;
    else if (fmt == 1 || fmt == 2 || fmt == 9) *w = 8;
}

/* stride 0: the rows follow each other without gaps */
Area area(u32 addr, u32 fmt, u32 w, u32 h, u32 stride)
{
    Area a;
    u32 bw, bh, bytes;
    block_of(fmt, &bw, &bh, &bytes);
    a.addr = addr;
    a.format = fmt;
    a.w = (w + bw - 1) / bw;
    a.h = (h + bh - 1) / bh;
    a.stride = stride ? stride : a.w * bytes;
    return a;
}

/* Where b begins in the rows of a, in blocks; y may be negative. 0: it does not lie in them */
int place(const Area *a, const Area *b, s32 *x, s32 *y)
{
    s32 off = (s32)(b->addr - a->addr), row = (s32)a->stride, bytes = a->format == FMT_RGBA8 ? 64 : 32;
    if (a->format != b->format || !row || a->stride != b->stride || off % bytes) return 0;
    *y = off >= 0 ? off / row : -((row - 1 - off) / row);
    *x = (off - *y * row) / bytes;
    return *x + b->w <= a->w && *y < (s32)a->h && *y + (s32)b->h > 0;
}

u32 tex_bytes(u32 w, u32 h, u32 fmt)
{
    Area a = area(0, fmt, w, h, 0);
    return a.stride * a.h;
}

int in_ram(const CxGxTex *t, u32 levels)
{
    u32 bytes = 0, i, w = t->width, h = t->height;
    if (t->data != s.sys->bus.ram + t->addr) return 1;
    for (i = 0; i < levels; i++)
    {
        bytes += tex_bytes(w, h, t->format);
        w = w > 1 ? w >> 1 : 1;
        h = h > 1 ? h >> 1 : 1;
    }
    return cx_bus_ram_range(t->addr, bytes); /* there is nothing between the two parts of the RAM of a Wii, not even for reading */
}

/*
 * Has the SPEs take a level apart, in pieces that all of them can work on. They are done at the latest when the RSX gets its next
 * commands or the game hears how far the drawing is. 0: the PPU has to do it; for a small one that is quicker as well
 */
int decode_later(const CxGxTex *l, u32 *argb, u32 pitch, const u8 *palette)
{
    enum { PIXELS = 16384, SMALL = 256 };
    u32 bw, bh, bytes, y, rows;
    if (l->width * l->height < SMALL || !ps3_spe_count() || ((uintptr_t)l->data & 15)) return 0;
    if (l->format == 7 || l->format == FMT_C14X2 || (l->format > FMT_C14X2 && l->format != FMT_CMPR)) return 0;
    block_of(l->format, &bw, &bh, &bytes);
    bytes *= (l->width + bw - 1) / bw;
    rows = (PIXELS / l->width + bh - 1) / bh * bh;
    for (y = 0; y < l->height; y += rows)
    {
        SpeJob *job = ps3_spe_job(SPE_RING_DRAW, SPE_JOB_TEX);
        job->ea[0] = cx_window_twin(l->data + y / bh * bytes);
        job->ea[1] = (u64)(uintptr_t)(argb + y * pitch);
        job->ea[2] = (u64)(uintptr_t)palette;
        job->arg[0] = l->format;
        job->arg[1] = l->tlutFormat;
        job->arg[2] = l->width;
        job->arg[3] = l->height - y < rows ? l->height - y : rows;
        job->arg[4] = pitch * 4;
        ps3_spe_go_late(SPE_RING_DRAW);
        g_ps3GxStats.pieces++;
    }
    return 1;
}

/* The palette of a texture where it stays the same until the SPEs have read it: TMEM may get another one before */
const u8 *palette_for(const CxGxTex *t)
{
    enum { PLACES = 16 };
    static u8 kept[PLACES][512] __attribute__((aligned(128)));
    static u32 n;
    u8 *p;
    if (t->format != FMT_C4 && t->format != FMT_C8) return NULL;
    if (!(n % PLACES)) ps3_spe_sync(SPE_RING_DRAW);
    p = kept[n++ % PLACES];
    memcpy(p, t->tlut, t->format == FMT_C4 ? 32 : 512);
    return p;
}

int upload(Tex *e, const CxGxTex *t)
{
    const u8 *palette;
    u32 levels = cx_gx_tex_levels(t), pitch = (t->width * 4 + TEX_PITCH - 1) & ~(TEX_PITCH - 1u), h = 0, n, y = 0, offset = 0, block;
    CxGxTex l;
    if (!in_ram(t, levels)) return 0;
    for (n = 0; n < levels; n++) h += t->height >> n ? t->height >> n : 1;
    block = vram_get(pitch * h, &offset);
    if (!block) return 0;
    palette = palette_for(t);
    for (n = 0; n < levels; n++)
    {
        u32 *argb = (u32 *)(g_vram + offset + y * pitch);
        cx_gx_tex_level(t, n, &l);
        if (!decode_later(&l, argb, pitch / 4, palette)) cx_gx_tex_decode(&l, argb, pitch / 4);
        y += l.height;
    }
    if (t->data != s.sys->bus.ram + t->addr || !s.apart) ps3_spe_sync(SPE_RING_DRAW); /* a copy that may be gone soon, or the game goes on now */
    ps3_vram_retire(e->block);
    e->block = block;
    e->levels = levels;
    surface_of(&e->s, offset, pitch, t->width, t->height);
    ps3_rsx_texture(&e->t, offset, RSX_TEX_ARGB8, RSX_REMAP_PLAIN, t->width, t->height, pitch, levels);
    ps3_rsx_textures_changed();
    e->at = area(t->addr, t->format, t->width, t->height, 0);
    if (levels > 1 || t->data != s.sys->bus.ram + t->addr) e->at.stride = 0;
    e->parts = 0;
    e->stale = e->at.stride != 0;
    e->version++;
    share_tex(e);
    g_ps3GxStats.uploads++;
    return 1;
}

u64 tex_key(const CxGxTex *t)
{
    u64 k = ((u64)t->addr << 32) | (t->width << 16) | t->height, m = t->format | (cx_gx_tex_levels(t) << 8);
    if (t->format >= FMT_C4 && t->format <= FMT_C14X2)
        m |= (u64)(cx_gx_tlut_hash(s.sys->gx, t->tlut) ^ (u32)(t->tlut - s.sys->gx->tmem)) << 32 | (t->tlutFormat << 16);
    if (t->data != s.sys->bus.ram + t->addr) m ^= (u64)(uintptr_t)t->data * 0x9E3779B97F4A7C15ull;
    k = (k ^ (k >> 29)) * 0xBF58476D1CE4E5B9ull;
    k ^= m * 0x9E3779B97F4A7C15ull;
    return k ^ (k >> 31);
}

/* Once per frame: is it still what is in RAM? */
void tex_check(Tex *e, const CxGxTex *t, int force)
{
    if (e->gen != g_cxTexWriteGen) force = 1;
    u64 q = cx_gx_tex_hash_quick(t, 64), h = 0;
    int changed = q != e->quick;
    /* one picture in 16, each texture has its own; and also when that picture has gone by since the last look without the texture in it */
    const u32 turn = s.frame + (t->addr >> 5), last = e->checked + (t->addr >> 5);
    e->checked = s.frame;
    e->inval = t->inval;
    e->gen = g_cxTexWriteGen;
    share_checked(e);
    if (!changed && (force || !(turn & 15) || (turn ^ last) >> 4))
    {
        h = cx_gx_tex_hash(t);
        changed = h != e->hash;
    }
    if (!changed) return;
    upload(e, t);
    e->hash = h ? h : cx_gx_tex_hash(t);
    e->quick = q;
}

/* ---- copies of the EFB as textures ---- */

/*
 * A copy stays in video memory, the RAM does not get it. A texture that is exactly such a copy uses its image; one that has it only
 * as a part comes from RAM, and the copies that lie in it are put on top.
 */
u64 ram_mark(u32 addr, u32 bytes)
{
    u64 h = 0xCBF29CE484222325ull;
    u32 i, step = (bytes / 32) & ~31u;
    if (!cx_bus_ram_range(addr, bytes)) return 0;
    if (!step) step = 32;
    for (i = 0; i + 8 <= bytes; i += step)
    {
        const u8 *p = s.sys->bus.ram + addr + i;
        h = (h ^ (((u64)cx_load_be32(p) << 32) | cx_load_be32(p + 4))) * 0x100000001B3ull;
    }
    return h;
}

void drop_copy(Copy *c)
{
    image_drop(c->img);
    c->img = NULL;
    c->parked = 0;
    s.stamp++;
    s_share.newCopies = 1;
}

/* Has the program written something else there? Once per frame is enough, except before something lasting is made of it */
int copy_alive(Copy *c, int always)
{
    if (c->checked == s.frame && !always) return 1;
    c->checked = s.frame;
    if (ram_mark(c->at.addr, c->bytes) == c->mark) return 1;
    drop_copy(c);
    return 0;
}

/* The newest one at this address */
Copy *find_copy(u32 addr)
{
    u32 i;
    Copy *best = NULL;
    for (i = 0; i < COPIES; i++)
        if (s_copy[i].img && !s_copy[i].parked && s_copy[i].at.addr == addr && (!best || s_copy[i].made > best->made)) best = &s_copy[i];
    return best;
}

/*
 * A place for a new copy. The ones that lie below it completely are not needed any more, nor are those that have not been used for a
 * long time; when all places are taken the oldest one has to go
 */
Copy *copy_slot(const Area *a)
{
    Copy *c, *take = NULL, *spare = NULL, *old = NULL;
    u32 i;
    s32 x, y;
    for (i = 0; i < COPIES; i++)
    {
        int below;
        c = &s_copy[i];
        if (!c->img)
        {
            spare = c;
            continue;
        }
        if (c->at.format == a->format && c->at.stride == a->stride)
            below = place(a, &c->at, &x, &y) && y >= 0 && y + c->at.h <= a->h;
        else below = c->at.addr == a->addr;
        if (below && !take) take = c;
        else if (below && c->at.addr == a->addr)
        {
            drop_copy(take);
            take = c;
        }
        else if (below || s.frame - c->used > 900)
        {
            drop_copy(c);
            spare = c;
        }
        else if (!old || s.frame - c->used > s.frame - old->used || (c->used == old->used && c->made < old->made)) old = c;
    }
    if (take) return take;
    if (spare) return spare;
    drop_copy(old);
    return old;
}

/* Puts the copies that lie in this texture over what has come from RAM, the older ones first */
void put_parts(Tex *e)
{
    u32 bw, bh, bytes, i, n = 0;
    block_of(e->at.format, &bw, &bh, &bytes);
    for (;;)
    {
        Copy *c = NULL;
        s32 x = 0, y = 0;
        for (i = 0; i < COPIES; i++)
        {
            Copy *k = &s_copy[i];
            if (k->img && !k->parked && k->made > e->parts && (!c || k->made < c->made) && place(&e->at, &k->at, &x, &y)) c = k;
        }
        if (!c) break;
        e->parts = c->made;
        if (!copy_alive(c, 1)) continue;
        if (c->used != s.frame) s_share.newCopies = 1;
        c->used = s.frame;
        place(&e->at, &c->at, &x, &y);
        if (!n++) ps3_rsx_idle(); /* something may still be reading the texture */
        ps3_rsx_target(&e->s);
        ps3_rsx_flat_begin(&c->img->t, 0, RSX_FLAT_COPY);
        ps3_rsx_flat_quad((float)(x * (s32)bw), (float)(y * (s32)bh), (float)c->img->s.width, (float)c->img->s.height, 0.0f, 0.0f, 1.0f, 1.0f,
                          0xFFFFFFFFu);
        ps3_rsx_flat_end();
    }
    if (n) ps3_rsx_idle();
    g_ps3GxStats.parts += n;
    e->stale = 0;
    share_tex(e);
    if (s_share.on) share_parts(e);
}

Tex *get_tex(const CxGxTex *t)
{
    u64 key = tex_key(t);
    u16 *bin = &s_texBin[(key ^ (key >> 32)) % TEX_BINS];
    u32 n;
    Tex *e;
    for (n = *bin; n; n = s_tex[n].next)
    {
        e = &s_tex[n];
        if (e->key != key) continue;
        const int force = s_share.force >> s_share.m & 1;
        share_seen(e);
        e->used = s.frame;
        e->lock = s.lock;
        if (e->checked != s.frame || e->inval != t->inval || force) tex_check(e, t, force);
        if (e->stale) put_parts(e);
        return e;
    }
    if (!s_texFree) drop_older(60);
    if (!s_texFree) drop_older(1);
    if (!s_texFree) return NULL;
    n = s_texFree;
    e = &s_tex[n];
    s_texFree = e->next;
    e->block = 0;
    if (!upload(e, t))
    {
        e->next = s_texFree;
        s_texFree = (u16)n;
        return NULL;
    }
    e->key = key;
    e->src = *t;
    e->hash = cx_gx_tex_hash(t);
    e->quick = cx_gx_tex_hash_quick(t, 64);
    e->checked = e->used = s.frame;
    e->gen = g_cxTexWriteGen;
    e->inval = t->inval;
    e->lock = s.lock;
    e->valid = 1;
    e->span = (u16)s_spans;
    s_span[s_spans].from = e->at.addr;
    s_span[s_spans].to = e->at.addr + e->at.stride * e->at.h;
    s_span[s_spans++].tex = n;
    e->next = *bin;         /* upload may have taken others out of the chain */
    *bin = (u16)n;
    if (e->stale) put_parts(e);
    g_ps3GxStats.textures++;
    return e;
}

/* ---- pixels: states, textures, fragment program ---- */

/*
 * GXSetDstAlpha writes a constant into the alpha of the EFB. That needs a pass of its own when the blending works with the alpha
 * that the TEV has calculated, or when a logic operation would change the constant.
 */
int alpha_pass(const CxGxPipe *p)
{
    u32 bm = p->blendMode;
    if (p->pixelFmt != 1 || !((bm >> 4) & 1) || !((s.sys->gpu.bpRegs[0x42] >> 8) & 1)) return 0;
    if (!(bm & 1)) return ((bm >> 1) & 1) && ((bm >> 12) & 15) != 3;
    if (p->dstAlphaOn) return 0;
    return ((bm >> 8) & 7) >= 6 || ((bm >> 5) & 7) >= 6 ? 2 : 1; /* the colours may need the old alpha */
}

const u16 ALPHA_REGS[5] = { NV40TCL_BLEND_ENABLE, 0x374, NV40TCL_COLOR_MASK, NV40TCL_DEPTH_WRITE_ENABLE, NV40TCL_DEPTH_FUNC };

void apply_states(const CxGxPipe *p)
{
    static const u16 src[8] = { GCM_ZERO, GCM_ONE, GCM_DST_COLOR, GCM_ONE_MINUS_DST_COLOR, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA,
                                GCM_DST_ALPHA, GCM_ONE_MINUS_DST_ALPHA };
    static const u16 dst[8] = { GCM_ZERO, GCM_ONE, GCM_SRC_COLOR, GCM_ONE_MINUS_SRC_COLOR, GCM_SRC_ALPHA, GCM_ONE_MINUS_SRC_ALPHA,
                                GCM_DST_ALPHA, GCM_ONE_MINUS_DST_ALPHA };
    u32 bm = p->blendMode, z = p->zMode, zOn = z & 1;
    s32 x0 = p->scissor[0], y0 = p->scissor[1], x1 = p->scissor[2] + 1, y1 = p->scissor[3] + 1;

    rsx_set(NV40TCL_CULL_FACE_ENABLE, p->cull == 1 || p->cull == 2);
    if (p->cull == 1 || p->cull == 2) rsx_set(NV40TCL_CULL_FACE, p->cull == 1 ? GCM_CULL_FRONT : GCM_CULL_BACK);

    rsx_set(NV40TCL_DEPTH_TEST_ENABLE, zOn);
    if (zOn) rsx_set(NV40TCL_DEPTH_FUNC, 0x200 + ((z >> 1) & 7));
    rsx_set(NV40TCL_DEPTH_WRITE_ENABLE, zOn & (z >> 4));

    if (bm & 1)
    {
        u32 sf = GCM_ONE, df = GCM_ONE, eq = 0x800B, sa, da, ea;
        if (!((bm >> 11) & 1))
        {
            sf = src[(bm >> 8) & 7];
            df = dst[(bm >> 5) & 7];
            eq = 0x8006;
        }
        sa = sf, da = df, ea = eq;
        if (p->dstAlphaOn) sa = p->dstAlphaOn == 1 ? GCM_ONE : GCM_ZERO, da = GCM_ZERO, ea = 0x8006;
        rsx_set(0x314, sf | sa << 16);
        rsx_set(0x318, df | da << 16);
        rsx_set(NV40TCL_BLEND_EQUATION, eq | ea << 16);
    }
    rsx_set(NV40TCL_BLEND_ENABLE, bm & 1);
    {
        u32 logic = !(bm & 1) && ((bm >> 1) & 1) && ((bm >> 12) & 15) != 3;
        rsx_set(0x374, logic);
        if (logic) rsx_set(NV40TCL_COLOR_LOGIC_OP, 0x1500 + ((bm >> 12) & 15));
    }
    s.alpha = alpha_pass(p);
    rsx_set(NV40TCL_COLOR_MASK, (((bm >> 3) & 1) ? 0x010101u : 0) | (((bm >> 4) & 1) && p->pixelFmt == 1 && !s.alpha ? 1u << 24 : 0));
    if (s.alpha)
    {
        u32 i, *a = s.state[1];
        for (i = 0; i < 5; i++) s.state[0][i] = a[i] = g_rsxReg[ALPHA_REGS[i] >> 2];
        a[0] = a[1] = 0;
        a[2] = 1u << 24;
        if (s.alpha == 2 && a[3]) a[4] = 0x202; /* the colours have written their depth already */
        a[3] = 0;
    }

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > CX_EFB_W) x1 = CX_EFB_W;
    if (y1 > CX_EFB_H) y1 = CX_EFB_H;
    if (x1 <= x0 || y1 <= y0) ps3_rsx_scissor(0, 0, 0, 0);
    else ps3_rsx_scissor((u32)x0, (u32)y0, (u32)(x1 - x0), (u32)(y1 - y0));
}

/* Is this copy, which begins where the texture does, not the whole texture? */
int not_all(const Copy *c, const CxGxTex *t)
{
    Area a = area(t->addr, t->format, t->width, t->height, 0);
    s32 x, y;
    if (cx_gx_tex_levels(t) > 1 || !place(&a, &c->at, &x, &y)) return 0;
    return c->covered || c->at.w < a.w || c->at.h < a.h || (c->at.h > a.h && t->wrapT);
}

/* What the unit m has to read. This may draw something, so it comes before all states */
const RsxTexture *find_map(u32 m, const CxGxTex *t, u32 *levels)
{
    const RsxTexture *r = NULL;
    u32 i, w = t->width, h = t->height;
    *levels = 1;
    if (t->tmem)
        for (i = 0; i < PRELOADS; i++)
            if (s_pre[i].img && s_pre[i].line == t->tmem)
            {
                s_pre[i].stamp = ++s.made;
                r = &s_pre[i].img->t;
                w = s_pre[i].img->s.width;
                h = s_pre[i].img->s.height;
                break;
            }
    if (!r)
    {
        Copy *c = find_copy(t->addr);
        Tex *e = NULL;
        if (c && !copy_alive(c, 0)) c = NULL;
        s_share.m = m;
        if (!c || not_all(c, t)) e = get_tex(t);
        if (e)
        {
            s_share.tex[m] = (u32)(e - s_tex);
            r = &e->t;
            *levels = e->levels;
        }
        else if (c)
        {
            if (c->used != s.frame) s_share.newCopies = 1;
            c->used = s.frame;
            r = &c->img->t;
            w = c->img->s.width;
            h = c->img->s.height;
        }
        else r = &s.white;
    }
    s.size[m][0] = (u16)w;
    s.size[m][1] = (u16)h;
    return r;
}

void bind_map(u32 m, const CxGxTex *t, const RsxTexture *r, u32 levels)
{
    static const u32 wraps[4] = { GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_REPEAT, GCM_TEXTURE_MIRRORED_REPEAT, GCM_TEXTURE_REPEAT };
    u32 mip = levels > 1 ? t->minFilter & 3 : 0, control = 1u << NV40TCL_TEX_ENABLE_SHIFT, filter;
    filter = (((t->minFilter >= 4) + 1 + 2 * mip) << NV40TCL_TEX_FILTER_MIN_SHIFT) |
             ((t->linear ? 2u : 1u) << NV40TCL_TEX_FILTER_MAG_SHIFT) | (1 << NV40TCL_TEX_FILTER_CONV_SHIFT);
    if (mip)
    {
        u32 lo = (u32)(t->minLod * 256.0f), hi = (u32)(t->maxLod * 256.0f);
        if (hi > 0xC00) hi = 0xC00;
        if (mip == 1 && (lo & 255) == 128) lo++; /* halves are rounded up */
        if (lo > hi) lo = hi;
        control |= (lo << NV40TCL_TEX_MINLOD_SHIFT) | (hi << NV40TCL_TEX_MAXLOD_SHIFT);
        filter |= (u32)(s32)(t->lodBias * 256.0f) & 0x1FFF;
    }
    else control |= 0xC00u << NV40TCL_TEX_MAXLOD_SHIFT; /* it also decides between the two filters */
    ps3_rsx_bind(m, r, wraps[t->wrapS & 3] | (wraps[t->wrapT & 3] << 8) | (GCM_TEXTURE_CLAMP_TO_EDGE << 16), control, filter);
}

Fp *tev_fp(const CxGxPipe *p, const Ps3FpKey *key, int alpha)
{
    u64 hash = p->psHash ^ (alpha ? 0xA1FAA1FAA1FAull : 0);
    Fp *f = find_fp(hash, key->proj, key->unit);
    if (!f)
    {
        static CxGxPipe q;
        Ps3FpProgram made;
        int rc;
        if (alpha)
        {
            q = *p;
            q.dstAlphaOn = 1;
            p = &q;
        }
        memset(&made, 0, sizeof(made));
        made.code = s_fpCode;
        made.patch = s_fpPatch;
        rc = ps3_fp_tev(p, key, &made);
        f = keep_fp(hash, key->proj, key->unit, &made, rc);
        if (!f || f->bad)
            CX_ERROR("[gx] no fragment program for %u stages, state %08X%08X (%d)", ((p->genMode >> 10) & 15) + 1, (u32)(hash >> 32), (u32)hash, rc);
    }
    return f && !f->bad ? f : NULL;
}

int setup_pixels(const CxGxPipe *p, u32 proj)
{
    Ps3FpKey key;
    Fp *f;
    const RsxTexture *map[8];
    u32 m, levels[8];
    ps3_rsx_target(&s.efb);
    if (s.pixels && s.serial == p->serial && s.proj == proj && s.seen == s.stamp) return s.fp != NULL;
    s.lock++;
    for (m = 0; m < 8; m++)
        if ((p->texUsed >> m) & 1) map[m] = find_map(m, &p->tex[m], &levels[m]);
        else s.size[m][0] = s.size[m][1] = 1;
    ps3_rsx_target(&s.efb);
    for (m = 0; m < 8; m++)
        if ((p->texUsed >> m) & 1) bind_map(m, &p->tex[m], map[m], levels[m]);
    apply_states(p);
    s.pixels = 1;
    s.serial = p->serial;
    s.proj = proj;
    s.seen = s.stamp;
    key.proj = proj;
    ps3_fp_unit_scale(p, s.size, &key);
    f = tev_fp(p, &key, 0);
    s_share.fp = f;
    s_share.unit = key.unit;
    s_share.proj = proj;
    s_share.did |= 1;
    s.fpAlpha = f && s.alpha ? (p->dstAlphaOn == 1 ? f : tev_fp(p, &key, 1)) : NULL;
    if (!f || (s.alpha && !s.fpAlpha))
    {
        g_ps3GxStats.failed++;
        s.fp = NULL;
        return 0;
    }
    s.fp = f;
    ps3_fp_constants(p, s.size, s.dyn);
    if (s.alpha)
    {
        s.fpAt[1] = place_fp(s.fpAlpha, s.dyn);
        s.fpAlphaPos = s.fpPos;
    }
    s.fpAt[0] = place_fp(f, s.dyn);
    ps3_rsx_fp_use(s.fpAt[0], f->f.control, f->f.texcoords, proj);
    return 1;
}

void viewport_z(void)
{
    const float *v = &s.sys->gx->xff[XF_VIEWPORT];
    ps3_rsx_viewport_z(v[2] * (1.0f / 16777215.0f), v[5] * (1.0f / 16777215.0f));
}
int same_z(void)
{
    const float *v = &s.sys->gx->xff[XF_VIEWPORT];
    return g_rsxReg[NV40TCL_VIEWPORT_SCALE_Z >> 2] == rsx_float(v[2] * (1.0f / 16777215.0f)) &&
           g_rsxReg[NV40TCL_VIEWPORT_TRANSLATE_Z >> 2] == rsx_float(v[5] * (1.0f / 16777215.0f));
}

/* ---- drawing ---- */

/* Colours or alpha? */
void use_pass(int alpha)
{
    const Fp *f = alpha ? s.fpAlpha : s.fp;
    u32 i;
    for (i = 0; i < 5; i++) rsx_set(ALPHA_REGS[i], s.state[alpha][i]);
    ps3_rsx_fp_use(s.fpAt[alpha], f->f.control, f->f.texcoords, s.proj);
}

/* Triangles from the indices at this place, or without indices (from = ~0) from the first vertex on */
void triangles(u32 from, u32 count, u32 where = GCM_LOCATION_CELL, u32 first = 0)
{
    int pass, passes = s.alpha ? 2 : 1;
    for (pass = 0; pass < passes; pass++)
    {
        if (s.alpha) use_pass(pass == s.alpha - 1);
        if (from == ~0u) ps3_rsx_draw_arrays(count);
        else ps3_rsx_draw_indexed(from, count, where, first);
    }
}

void drawn(void)
{
    if (s.fpPos != ~0u) ps3_ring_used(&g_rsxPrograms, s.fpPos, s.fp->f.words * 4);
    if (s.alpha)
    {
        if (s.fpAlphaPos != ~0u) ps3_ring_used(&g_rsxPrograms, s.fpAlphaPos, s.fpAlpha->f.words * 4);
        g_ps3GxStats.alphaPasses++;
    }
    g_ps3GxStats.batches++;
    if (!(++s.kick & 15)) ps3_rsx_kick();
}

void flush_batch(void)
{
    if (!s.vn) return;
    if (s.in && !s.skip)
    {
        triangles(g_rsxIndices.offset + s.iPos, s.in);
        ps3_ring_used(&g_rsxVertices, s.vPos, s.vn * s.stride);
        ps3_ring_used(&g_rsxIndices, s.iPos, s.in * 2);
        drawn();
    }
    s.vn = s.in = 0;
}

void unused_attributes(u32 inputs)
{
    u32 i;
    for (i = 0; i < 16; i++)
        if (!((inputs >> i) & 1)) ps3_rsx_attribute(i, 0, 0, 0);
}

/* Vertices the core has transformed */
void gx_draw(void *, const CxGxPipe *p, const CxGxVertex *v, u32 count)
{
    enum { STRIDE = sizeof(CxGxVertex), MOST = BATCH_VERTICES / STRIDE / 3 * 3 };
    Vp *vp;
    u32 k;
    flush_batch();
    g_ps3GxStats.draws++;
    if (!setup_pixels(p, 0xFF)) return;
    viewport_z();
    vp = get_vp(NULL, s.fp->f.texcoords & 0xFF, s.fp->f.colours);
    if (!vp) return;
    use_vp(vp);
    {
        const float *vz = &s.sys->gx->xff[XF_VIEWPORT];
        float c[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
        if (vz[2] != 0.0f) c[0] = 16777216.0f / vz[2], c[1] = -vz[5] / vz[2], c[2] = 0.0f;
        ps3_rsx_consts(VPC_PASS, c, 1);
    }
    unused_attributes(vp->inputs);
    while (count)
    {
        u32 n = count > (u32)MOST ? (u32)MOST : count, at = ps3_ring_get(&g_rsxVertices, n * STRIDE, 128), off = g_rsxVertices.offset + at;
        memcpy(g_rsxVertices.mem + at, v, n * STRIDE);
        ps3_rsx_attribute(0, 4, STRIDE, off);
        ps3_rsx_attribute(1, 1, STRIDE, off + 144);
        for (k = 0; k < 2; k++)
            if ((vp->inputs >> (3 + k)) & 1) ps3_rsx_attribute(3 + k, 4, STRIDE, off + 16 + 16 * k);
        for (k = 0; k < 8; k++)
            if ((vp->inputs >> (8 + k)) & 1) ps3_rsx_attribute(8 + k, 3, STRIDE, off + 48 + 12 * k);
        triangles(~0u, n);
        ps3_ring_used(&g_rsxVertices, at, n * STRIDE);
        drawn();
        g_ps3GxStats.vertices += n;
        v += n;
        count -= n;
    }
}

int same_row(const float *a, const float *b)
{
    const u32 *x = (const u32 *)a, *y = (const u32 *)b;
    return x[0] == y[0] && x[1] == y[1] && x[2] == y[2] && x[3] == y[3];
}

/* Which constants does this draw change? */
u32 changed_rows(const CxGxVsDraw *d, u8 *rows)
{
    static const struct { u16 from, to; } part[2] = { { 136, 172 }, { 176, 204 } };
    u32 n = 0, i, r;
    u64 m = d->dirtyMtx;
    u32 q = d->dirtyNrm;
    if (!s.constsOk)
    {
        for (r = 0; r < CX_VS_CONSTS; r++) rows[n++] = (u8)r;
        return n;
    }
    for (; m; m &= m - 1)
    {
        r = 63 - __builtin_clzll(m & (0 - m));
        if (!same_row(s.consts[r], d->consts[r])) rows[n++] = (u8)r;
    }
    for (; q; q &= q - 1)
    {
        r = 64 + 31 - __builtin_clz(q & (0 - q));
        if (!same_row(s.consts[r], d->consts[r])) rows[n++] = (u8)r;
    }
    for (i = 0; i < 8; i++)
        if ((d->dirtyMisc >> i) & 1)
            for (r = 96 + 5 * i; r < 101 + 5 * i; r++)
                if (!same_row(s.consts[r], d->consts[r])) rows[n++] = (u8)r;
    for (i = 0; i < 2; i++)
        if ((d->dirtyMisc >> (8 + i)) & 1)
            for (r = part[i].from; r < part[i].to; r++)
                if (!same_row(s.consts[r], d->consts[r])) rows[n++] = (u8)r;
    return n;
}

void load_rows(const CxGxVsDraw *d, const u8 *rows, u32 n)
{
    u32 i, k;
    for (i = 0; i < n; i += k)
    {
        for (k = 1; i + k < n && rows[i + k] == rows[i] + k; k++) {}
        memcpy(s.consts[rows[i]], d->consts[rows[i]], 16 * k);
        ps3_rsx_consts(rows[i], s.consts[rows[i]], k);
    }
    s_share.touched |= 2;
    s.constsOk = 1;
}

/* Which texture coordinates are divided by their q? */
u32 proj_of(const CxGxVsKey *k)
{
    u32 i, m = 0;
    if (k->dualTex) return 0xFF;
    for (i = 0; i < 8; i++)
    {
        u32 info = k->texInfo[i], type = (info >> 4) & 7, from = (info >> 12) & 7;
        if (type == 1) m |= (from < i ? (m >> from) & 1 : 0) << i; /* a copy of that one, with its q */
        else if (type != 2 && type != 3) m |= ((info >> 1) & 1) << i;
    }
    return m;
}

/* Target, states, textures and programs for a draw with this key */
Vp *setup_draw(const CxGxPipe *p, const CxGxVsKey *key)
{
    Vp *vp;
    if (!setup_pixels(p, proj_of(key))) return NULL;
    viewport_z();
    vp = get_vp(key, s.fp->f.texcoords & 0xFF, s.fp->f.colours);
    s_share.vp = vp;
    s_share.did |= 2;
    if (!vp) return NULL;
    use_vp(vp);
    unused_attributes(vp->inputs);
    return vp;
}

float *gx_vs_begin(void *, const CxGxPipe *p, const CxGxVsDraw *d, u16 **idx, u32 *base)
{
    u32 stride = cx_gx_vs_stride(d->key->inputs), n, e;
    u8 rows[CX_VS_CONSTS];
    Vp *vp;
    if (stride > 240 || d->count > 65535 || d->count * stride > BATCH_VERTICES || d->indexCount * 2 > BATCH_INDICES) return NULL;
    g_ps3GxStats.draws++;
    n = changed_rows(d, rows);
    if (s.vn)
    {
        if (!n && s.serial == p->serial && s.seen == s.stamp && s.key == d->key->hash && same_z() && s.vn + d->count <= 65535 &&
            ps3_ring_grow(&g_rsxVertices, s.vPos, (s.vn + d->count) * stride) &&
            ps3_ring_grow(&g_rsxIndices, s.iPos, (s.in + d->indexCount) * 2))
        {
            *idx = (u16 *)(g_rsxIndices.mem + s.iPos) + s.in;
            *base = s.vn;
            return (float *)(g_rsxVertices.mem + s.vPos + s.vn * stride);
        }
        flush_batch();
    }
    if (n) load_rows(d, rows, n);
    vp = setup_draw(p, d->key);
    s.skip = !vp;
    s.key = d->key->hash;
    s.stride = stride;
    s.vPos = ps3_ring_get(&g_rsxVertices, d->count * stride, 128);
    s.iPos = ps3_ring_get(&g_rsxIndices, d->indexCount * 2, 128);
    if (vp)
        for (e = 0; e < stride / 16; e++)
        {
            u32 a = ps3_vp_attribute(e);
            if ((vp->inputs >> a) & 1) ps3_rsx_attribute(a, 4, stride, g_rsxVertices.offset + s.vPos + 16 * e);
        }
    *idx = (u16 *)(g_rsxIndices.mem + s.iPos);
    *base = 0;
    return (float *)(g_rsxVertices.mem + s.vPos);
}

int gx_vs_load(void *, const CxGxLoader *l, u32 serial, const u8 *data, u32 n, u32 *out)
{
    if (!s.apart || g_cxGxVtxAside || !ps3_vtx_load(s.sys, l, serial, data, n, out)) return 0;
    g_ps3GxStats.spread += n;
    return 1;
}

void gx_vs_end(void *, u32 count, u32 indexCount)
{
    s.vn += count;
    s.in += indexCount;
    g_ps3GxStats.vertices += count;
    g_ps3GxStats.indices += indexCount;
}

/* Vertices in RAM: what gx_vs_begin had no room for. Without indices, in pieces */
void gx_draw_vs(void *, const CxGxPipe *p, const CxGxVsDraw *d)
{
    u32 stride = cx_gx_vs_stride(d->key->inputs), split = stride > 240 ? 128 : stride, parts = stride > 240 ? 2 : 1;
    u32 most = BATCH_VERTICES / stride / 3 * 3, i, k, e, n, at;
    u8 rows[CX_VS_CONSTS];
    Vp *vp;
    n = changed_rows(d, rows);
    flush_batch();
    g_ps3GxStats.draws++;
    if (n) load_rows(d, rows, n);
    vp = setup_draw(p, d->key);
    if (!vp) return;
    for (i = 0; i + 2 < d->indexCount; i += n)
    {
        n = d->indexCount - i > most ? most : (d->indexCount - i) / 3 * 3;
        at = ps3_ring_get(&g_rsxVertices, n * split * parts, 128);
        for (k = 0; k < n; k++)
        {
            const u8 *v = (const u8 *)d->vertices + d->indices[i + k] * stride;
            memcpy(g_rsxVertices.mem + at + k * split, v, split);
            if (parts == 2) memcpy(g_rsxVertices.mem + at + (n + k) * split, v + split, stride - split);
        }
        for (e = 0; e < stride / 16; e++)
        {
            u32 a = ps3_vp_attribute(e), off = 16 * e < split ? 16 * e : n * split + 16 * e - split;
            if ((vp->inputs >> a) & 1) ps3_rsx_attribute(a, 4, split, g_rsxVertices.offset + at + off);
        }
        triangles(~0u, n);
        ps3_ring_used(&g_rsxVertices, at, n * split * parts);
        drawn();
        g_ps3GxStats.vertices += n;
    }
}

/* ---- display lists that stay the same: the core has their vertices kept in video memory and draws them from there ---- */

int gx_dl_store(void *, const float *v, u32 nv, u32 stride, const u16 *idx, u32 ni, u32 handle[4])
{
    u32 vertices = (nv * stride * 4 + 127) & ~127u, bytes = vertices + ((ni * 2 + 127) & ~127u);
    if (!s.keep || stride * 4 > 240 || bytes > KEEP_BYTES / 4) return 0;
    if (s.keepUsed + bytes > KEEP_BYTES)
    {
        /* Full: it starts over. When that happens again soon there are more lists than it can hold, so it rests for a while */
        if (s.keepFull && s.frame - s.keepFull < 180) s.keepRest = s.frame + 900;
        s.keepFull = s.frame ? s.frame : 1;
        s.keepGen++;
        s.keepUsed = 0;
        flush_batch();
        ps3_rsx_finish();
    }
    handle[0] = s.keepAt + s.keepUsed;
    handle[1] = handle[0] + vertices;
    handle[2] = handle[3] = 0;
    memcpy(g_vram + handle[0], v, nv * stride * 4);
    memcpy(g_vram + handle[1], idx, ni * 2);
    s.keepUsed += bytes;
    g_ps3GxStats.kept++;
    return 1;
}

/* What was kept before this number went up is gone */
u32 gx_dl_gen(void *) { return s.keepGen; }
int gx_dl_paused(void *) { return (s32)(s.keepRest - s.frame) > 0; }

void gx_dl_draw(void *, const CxGxPipe *p, const CxGxVsDraw *d, const CxGxDlCached *c)
{
    u32 stride = c->stride * 4, n, k, e;
    u8 rows[CX_VS_CONSTS];
    Vp *vp;
    flush_batch();
    g_ps3GxStats.draws++;
    n = changed_rows(d, rows);
    if (n) load_rows(d, rows, n);
    vp = setup_draw(p, d->key);
    if (!vp) return;
    for (k = 0; k < c->nChunks; k++)
    {
        u32 first = c->chunkI[k], end = k + 1 < c->nChunks ? c->chunkI[k + 1] : c->ni;
        for (e = 0; e < stride / 16; e++)
        {
            u32 a = ps3_vp_attribute(e);
            if ((vp->inputs >> a) & 1) ps3_rsx_attribute(a, 4, stride, c->handle[0] + c->chunkV[k] * stride + 16 * e, GCM_LOCATION_RSX);
        }
        if (end > first) triangles(c->handle[1], end - first, GCM_LOCATION_RSX, first);
    }
    drawn();
    g_ps3GxStats.replayed++;
    g_ps3GxStats.vertices += c->nv;
    g_ps3GxStats.indices += c->ni;
}

/* ---- copies ---- */

Fp *copy_fp(const CxGxCopy *c)
{
    u32 depth = c->depth ? 2 : 0, gamma = c->filter && c->gamma;
    u32 key = c->format | (c->intensity ? 16 : 0) | (depth << 5) | (c->filter ? 128 : 0) | (c->half ? 256 : 0) | (gamma ? 512 : 0);
    u64 hash = 0xC0B1E500000000ull | key;
    Fp *f = find_fp(hash, 0, 0);
    if (!f)
    {
        Ps3FpProgram made;
        int rc;
        memset(&made, 0, sizeof(made));
        made.code = s_fpCode;
        made.patch = s_fpPatch;
        rc = ps3_fp_copy(c->format, c->intensity != 0, (int)depth, c->filter != 0, c->half != 0, (int)gamma, &made);
        f = keep_fp(hash, 0, 0, &made, rc);
        if (!f || f->bad) CX_ERROR("[gx] no program for EFB copies of kind %03X", key);
    }
    if (f && f->bad) f = NULL;
    s_share.fp = f;
    s_share.unit = s_share.proj = 0;
    s_share.did |= 1;
    return f;
}

/* A piece of the EFB through a copy program into another surface */
void copy_piece(const CxGxCopy *c, const RsxSurface *to, u32 x, u32 y, u32 w, u32 h)
{
    static float dyn[FPC_COUNT];
    u32 cover = c->half ? 2 : 1;
    float *f = &dyn[FPC_COPY];
    Fp *fp = copy_fp(c);
    if (!fp) return;
    f[0] = (float)c->filtP;
    f[1] = (float)c->filtC;
    f[2] = (float)c->filtN;
    f[3] = c->gamma == 1 ? 1.0f / 1.7f : 1.0f / 2.2f;
    f[4] = ((c->clampTB & 1) ? (float)c->y + 0.5f : 0.5f) / CX_EFB_H;
    f[5] = ((c->clampTB & 2) ? (float)(c->y + c->h) - 0.5f : (float)CX_EFB_H - 0.5f) / CX_EFB_H;
    f[6] = 1.0f / CX_EFB_H;
    f[7] = 0.0f;
    ps3_rsx_target(to);
    ps3_rsx_flat_states();
    ps3_rsx_bind(0, c->depth ? &s.efbDepth : &s.efbColour, GCM_TEXTURE_CLAMP_TO_EDGE * 0x10101, 1u << NV40TCL_TEX_ENABLE_SHIFT,
                 (GCM_TEXTURE_NEAREST << NV40TCL_TEX_FILTER_MIN_SHIFT) | (GCM_TEXTURE_NEAREST << NV40TCL_TEX_FILTER_MAG_SHIFT) |
                     (1 << NV40TCL_TEX_FILTER_CONV_SHIFT));
    ps3_rsx_fp_use(place_fp(fp, dyn), fp->f.control, fp->f.texcoords, 0);
    ps3_rsx_flat_quad((float)x, (float)y, (float)w, (float)h, (float)c->x / CX_EFB_W, (float)c->y / CX_EFB_H,
                      (float)(c->x + w * cover) / CX_EFB_W, (float)(c->y + h * cover) / CX_EFB_H, 0xFFFFFFFFu);
    ps3_rsx_flat_end();
    if (s.fpPos != ~0u) ps3_ring_used(&g_rsxPrograms, s.fpPos, fp->f.words * 4); /* the vertices may have put a fence before the quad */
}

void copy_texture(const CxGxCopy *c)
{
    static const u8 kind[16] = { 0, 1, 2, 3, 4, 5, FMT_RGBA8, 1, 1, 1, 1, 3, 3, 1, 1, 1 }; /* the texture format that has this layout */
    u32 w = c->half ? c->w / 2 : c->w, h = c->half ? c->h / 2 : c->h, i;
    s32 x, y;
    Area at;
    Copy *k;
    if (!w || !h || !c->stride) return;
    at = area(c->dest, kind[c->format & 15], w, h, c->stride);
    k = s_share.on ? share_slot(&at, w, h) : copy_slot(&at);
    k->img = image_for(k->img, w, h);
    s.stamp++;
    s_share.newCopies = 1;
    if (!k->img) return;
    k->at = at;
    k->bytes = at.h * at.stride;
    k->mark = ram_mark(at.addr, k->bytes);
    k->made = ++s.made;
    k->used = k->checked = s.frame;
    k->covered = 0;
    copy_piece(c, &k->img->s, 0, 0, w, h);
    for (i = 0; i < COPIES; i++)
    {
        Copy *o = &s_copy[i];
        if (o->img && o != k && o->at.format == at.format && o->at.stride == at.stride && o->at.addr < at.addr + k->bytes &&
            at.addr < o->at.addr + o->bytes) o->covered = 1;
    }
    for (i = 0; i < s_spans; i++)
        if (s_span[i].from < at.addr + k->bytes && at.addr < s_span[i].to && place(&s_tex[s_span[i].tex].at, &at, &x, &y))
        {
            s_tex[s_span[i].tex].stale = 1;
            share_tex(&s_tex[s_span[i].tex]);
        }
    k->listed = 0;
    g_ps3GxStats.copies++;
}

void copy_picture(const CxGxCopy *c)
{
    Xfb *x = NULL;
    CxGxCopy k = *c;
    u32 i;
    for (i = 0; i < XFBS; i++)
        if (s_xfb[i].img && s_xfb[i].addr == c->dest) x = &s_xfb[i];
    for (i = 0; i < XFBS && !x; i++)
        if (!s_xfb[i].img) x = &s_xfb[i];
    if (!x)
        for (i = 0, x = &s_xfb[0]; i < XFBS; i++)
            if ((s32)(s_xfb[i].made - x->made) < 0) x = &s_xfb[i];
    x->img = image_for(x->img, c->w, c->h);
    if (!x->img) return;
    x->addr = c->dest;
    x->stride = c->stride;
    x->w = c->w;
    x->lines = (u32)(1.0f + (float)(c->h - 1) * c->yScale);
    x->made = ++s.made;
    x->picture = s.pictures;
    x->mark = ram_mark(c->dest, x->lines * c->stride);
    /* all three line weights on the line itself: the picture keeps its brightness and stays sharp */
    k.filtC += k.filtP + k.filtN;
    k.filtP = k.filtN = 0;
    k.filter = k.filtC != 64 || k.gamma;
    k.format = FMT_RGBA8;
    k.intensity = k.depth = k.half = 0;
    copy_piece(&k, &x->img->s, 0, 0, c->w, c->h);
    s.frame++;
    s.stamp++;
    s.pictures++;
    g_ps3GxStats.xfbCopies++;
}

void gx_copy(void *, const CxGxCopy *c)
{
    flush_batch();
    if (!c->drop)
    {
        ps3_rsx_idle(); /* the EFB is read as a texture */
        if (c->toXfb) copy_picture(c);
        else copy_texture(c);
        ps3_rsx_idle(); /* and so is what was drawn just now */
        s.pixels = 0;
    }
    if (c->clear)
    {
        u32 what = (c->colorUpdate ? RSX_CLEAR_RGB : 0) | (c->alphaUpdate ? RSX_CLEAR_A : 0) | (c->zUpdate ? RSX_CLEAR_Z : 0);
        if (what)
        {
            ps3_rsx_target(&s.efb);
            ps3_rsx_clear(c->x, c->y, c->w, c->h, c->clearColor, c->clearZ, what);
            s.pixels = 0;
            g_ps3GxStats.clears++;
        }
    }
    if (c->toXfb) ps3_rsx_fence();
}

void gx_tmem_write(void *) { s.stamp++; }

/* The game is about to hear how far the drawing is: then it may write over its textures */
void gx_settle(void *) { ps3_spe_sync(SPE_RING_DRAW); }

/* A texture is loaded into TMEM: if it is a copy of the EFB, it stays there even when the EFB is copied to the same place again */
void gx_preload(void *, u32 addr, u32 line)
{
    Copy *c = addr == 0xFFFFFFFFu ? NULL : find_copy(addr);
    Preload *p = NULL;
    u32 i;
    s.stamp++;
    for (i = 0; i < PRELOADS; i++)
        if (s_pre[i].img && s_pre[i].line == line + 1) p = &s_pre[i];
    if (!c)
    {
        if (!p) return;
        image_drop(p->img);
        p->img = NULL;
        return;
    }
    for (i = 0; i < PRELOADS && !p; i++)
        if (!s_pre[i].img) p = &s_pre[i];
    if (!p)
        for (i = 0, p = &s_pre[0]; i < PRELOADS; i++)
            if ((s32)(s_pre[i].stamp - p->stamp) < 0) p = &s_pre[i];
    c->img->refs++;
    s_share.newCopies = 1;
    image_drop(p->img);
    p->img = c->img;
    p->line = line + 1;
    p->stamp = ++s.made;
}

void forget_all(void)
{
    u32 i;
    flush_batch();
    for (i = 1; i <= TEX_MAX; i++)
        if (s_tex[i].valid) tex_drop(i);
    for (i = 0; i < COPIES; i++)
        if (s_copy[i].img) drop_copy(&s_copy[i]);
    for (i = 0; i < PRELOADS; i++)
    {
        image_drop(s_pre[i].img);
        s_pre[i].img = NULL;
    }
    for (i = 0; i < XFBS; i++)
    {
        image_drop(s_xfb[i].img);
        s_xfb[i].img = NULL;
    }
    ps3_vram_retire(s.keep);
    s.keep = 0;
    s.keepGen++;
}

} // namespace

/* ---- interface ---- */

int ps3_gx_init(void)
{
    u32 i, offset = 0, block;
    memset(&s, 0, sizeof(s));
    s_texFree = 1;
    for (i = 1; i <= TEX_MAX; i++) s_tex[i].next = (u16)(i < TEX_MAX ? i + 1 : 0);
    if (!ps3_vram_alloc(EFB_PITCH * CX_EFB_H, &s.efb.colour) || !ps3_vram_alloc(EFB_PITCH * CX_EFB_H, &s.efb.depth)) return -1;
    s.efb.pitch = s.efb.zPitch = EFB_PITCH;
    s.efb.width = CX_EFB_W;
    s.efb.height = CX_EFB_H;
    ps3_rsx_texture(&s.efbColour, s.efb.colour, RSX_TEX_ARGB8, RSX_REMAP_PLAIN, CX_EFB_W, CX_EFB_H, EFB_PITCH, 1);
    ps3_rsx_texture(&s.efbDepth, s.efb.depth, RSX_TEX_ARGB8, RSX_REMAP_PLAIN, CX_EFB_W, CX_EFB_H, EFB_PITCH, 1);
    block = ps3_vram_alloc(TEX_PITCH * 4, &offset);
    if (!block) return -1;
    memset(g_vram + offset, 0xFF, TEX_PITCH * 4);
    ps3_rsx_texture(&s.white, offset, RSX_TEX_ARGB8, RSX_REMAP_PLAIN, 4, 4, TEX_PITCH, 1);
    ps3_rsx_consts(VPC_LITERAL, ps3_vp_literals(), VPC_LITERALS);
    return 0;
}

void ps3_gx_start(CxSystem *sys)
{
    if (s.sys) forget_all();
    memset(&g_ps3GxStats, 0, sizeof(g_ps3GxStats));
    s.sys = sys;
    s.pixels = 0;
    s.constsOk = 0;
    s.stamp++;
    memset(&s.be, 0, sizeof(s.be));
    s.be.user = &s;
    s.be.draw = gx_draw;
    s.be.copy = gx_copy;
    s.be.tmemWrite = gx_tmem_write;
    s.be.preload = gx_preload;
    s.be.settle = gx_settle;
    if (g_ps3GxVertexPrograms)
    {
        s.be.drawVs = gx_draw_vs;
        s.be.vsBegin = gx_vs_begin;
        s.be.vsEnd = gx_vs_end;
        s.be.vsLoad = gx_vs_load;
        g_cxGxQuadsVs = 1; /* lines and points get programs of their own, no mixed ones */
        s.be.dlStore = gx_dl_store;
        s.be.dlDraw = gx_dl_draw;
        s.be.dlGen = gx_dl_gen;
        s.be.dlPaused = gx_dl_paused;
        s.keep = ps3_vram_alloc(KEEP_BYTES, &s.keepAt);
        s.keepUsed = s.keepFull = 0;
        s.keepRest = s.frame;
    }
    g_cxDlCache = s.keep != 0;
    g_cxDlcRuns = 1; /* games change colours and matrices between the triangles of a list */
    g_cxDlcEpoch++; /* the core forgets the lists of the game before */
    ps3_vtx_forget();
    ps3_rsx_target(&s.efb);
    ps3_rsx_clear(0, 0, CX_EFB_W, CX_EFB_H, 0xFF000000u, 0xFFFFFF, RSX_CLEAR_COLOUR | RSX_CLEAR_Z);
    sys->gxBackend = &s.be;
    sys->softGpu = 0;
}

void ps3_gx_stop(void)
{
    if (!s.sys) return;
    forget_all();
    programs_drop();
    ps3_rsx_finish();
    ps3_vram_collect(1);
    s.sys = NULL;
}

void ps3_gx_system(CxSystem *sys, int apart)
{
    if (!s.sys) return;
    s.sys = sys;
    s.apart = apart;
}

void ps3_gx_flush(void)
{
    flush_batch();
    s.pixels = 0;
}

void ps3_gx_forget(u32 what)
{
    u32 i;
    s.pixels = 0;
    if (what & 2) s.constsOk = 0;
    if (!(what & 4)) return;
    /* the places of the vertex programs may hold others now */
    for (i = 0; i < s.loadedN; i++) s.loaded[i]->where = -1;
    s.loadedN = 0;
    s.vpNext = 0;
}

/* Which copies does the picture at this address consist of? */
static void find_parts(u32 xfb, u32 viH, Parts *p)
{
    u32 addr = xfb & g_cxRamMask, i, j;
    p->n = 0;
    for (i = 0; i < XFBS; i++)
    {
        const Xfb *x = &s_xfb[i];
        s32 stride = (s32)(x->stride >= x->w * 2 ? x->stride : (x->w * 2 + 31) & ~31u), off = (s32)(x->addr - addr), l, c;
        if (!x->img || off >= stride * 576 || off <= -stride * 576) continue;
        l = off >= 0 ? off / stride : -((stride - 1 - off) / stride);
        c = off - l * stride;
        if ((c & 1) || c / 2 + (s32)x->w > stride / 2) continue;
        if (l + (s32)x->lines <= 0 || (viH >= 200 && l >= (s32)viH)) continue;
        for (j = p->n++; j > 0 && (s32)(s_xfb[p->which[j - 1]].made - x->made) > 0; j--)
        {
            p->which[j] = p->which[j - 1];
            p->line[j] = p->line[j - 1];
            p->col[j] = p->col[j - 1];
        }
        p->which[j] = i;
        p->line[j] = l;
        p->col[j] = c / 2;
    }
    /* what is left of a picture from long ago, or of one with other lines, does not belong to it */
    for (i = j = 0; i < p->n; i++)
    {
        const Xfb *x = &s_xfb[p->which[i]], *last = &s_xfb[p->which[p->n - 1]];
        if (last->picture - x->picture > 8 || last->stride != x->stride) continue;
        p->which[j] = p->which[i];
        p->line[j] = p->line[i];
        p->col[j++] = p->col[i];
    }
    p->n = j;
}

u32 ps3_gx_picture(u32 xfb, u32 viW, u32 viH)
{
    Parts p;
    const Xfb *x;
    (void)viW;
    if (!s.sys) return 0;
    find_parts(xfb, viH, &p);
    if (!p.n) return 0;
    x = &s_xfb[p.which[p.n - 1]];
    return ram_mark(x->addr, x->lines * x->stride) == x->mark ? x->made : 0;
}

int ps3_gx_show(const Ps3GxView *v)
{
    Parts p;
    u32 i, n;
    float picW = (float)v->viW, picH = (float)v->viH;
    const u32 *part = p.which;
    const s32 *line = p.line, *col = p.col;
    if (!s.sys) return 0;
    find_parts(v->xfb, v->viH, &p);
    n = p.n;
    if (!n) return 0;
    if (v->viH < 200 || v->viH > 576 || v->viW < 320)
        for (i = 0, picW = picH = 1.0f; i < n; i++)
        {
            if ((float)(line[i] + (s32)s_xfb[part[i]].lines) > picH) picH = (float)(line[i] + (s32)s_xfb[part[i]].lines);
            if ((float)(col[i] + (s32)s_xfb[part[i]].w) > picW) picW = (float)(col[i] + (s32)s_xfb[part[i]].w);
        }
    for (i = 0; i < n; i++)
    {
        const Xfb *x = &s_xfb[part[i]];
        float lines = (float)x->lines, y0 = (float)line[i], y1 = y0 + lines, v0 = 0.0f, v1 = 1.0f, x0 = (float)col[i], x1 = x0 + (float)x->w, u1 = 1.0f;
        if (y0 < 0.0f) v0 = -y0 / lines, y0 = 0.0f;
        if (y1 > picH) v1 = 1.0f - (y1 - picH) / lines, y1 = picH;
        if (x1 > picW) u1 = 1.0f - (x1 - picW) / (float)x->w, x1 = picW;
        if (y1 <= y0 || x1 <= x0) continue;
        ps3_rsx_flat_begin(&x->img->t, v->smooth, RSX_FLAT_OPAQUE);
        ps3_rsx_flat_quad(v->x + x0 * v->w / picW, v->y + y0 * v->h / picH, (x1 - x0) * v->w / picW, (y1 - y0) * v->h / picH, 0.0f, v0, u1, v1,
                          0xFFFFFFFFu);
        ps3_rsx_flat_end();
    }
    return (int)n;
}

void ps3_gx_read_efb(u32 *argb, u32 *depth)
{
    const u32 *c = (const u32 *)(g_vram + s.efb.colour), *z = (const u32 *)(g_vram + s.efb.depth);
    u32 i;
    ps3_gx_flush();
    ps3_rsx_finish();
    for (i = 0; i < CX_EFB_W * CX_EFB_H; i++)
    {
        if (argb) argb[i] = c[i];
        if (depth) depth[i] = z[i] >> 8;
    }
}

#include "spu/gxs_shared.h"

/*
 * Single pixels for the CPU. Super Mario Galaxy asks in every picture how deep it is under the pointer: only then it knows what can be reached with
 * it and where a star bit flies to. It does so when a certain token comes up, in the middle of the picture: at its end the depth is gone. When it asks, the
 * RSX is far behind, and waiting for it would take too long. So the RSX leaves the pixels that were asked for last in RAM when it comes to
 * the same token of the next pictures, and a question gets what was at about this place in the newest one that is ready.
 * The questions come from the main thread; the thread that draws is told of the tokens by the SPE.
 */
namespace
{
enum { PEEKS = 32, PEEK_SETS = 16, PEEK_ROOM = PS3_GX_PEEK_BYTES / 4, PEEK_LISTS = 8, PEEK_WIDE = 32, PEEK_IDLE = 120, PEEK_OPEN = 0x00BADBAD, PEEK_FAR = 0xFFFFFF };
struct PeekList
{
    u32 n, at[PEEKS], token[PEEKS]; /* at: depth << 31 | y << 16 | x */
};
struct PeekSet
{
    u32 n, token, first, at[PEEKS]; /* the pixels: Peek::out from first on, and around its end */
};
struct Peek
{
    volatile u32 *out;          /* PEEK_ROOM pixels */
    u32 offset;
    PeekList list[PEEK_LISTS];  /* the questions of a field each, by the main thread */
    u32 now, ready;             /* the one that is being written; the newest one that is complete */
    u32 field, seen, idle;      /* the field of the last question; the last one the drawing knows of; so many sets since then */
    PeekSet set[PEEK_SETS];     /* what the RSX has been told to write, by the thread that draws */
    u32 made;                   /* how many so far, the newest one is at (made - 1) % PEEK_SETS */
    u32 words;                  /* how many pixels these had, all together */
};
Peek s_peek;
} // namespace

void ps3_gx_peek_room(u32 *mem, u32 offset)
{
    memset(&s_peek, 0, sizeof(s_peek));
    s_peek.idle = PEEK_IDLE + 1;
    s_peek.offset = offset;
    s_peek.out = mem;
}

/* The questions with one token: of the newest field, or of the one before, as a token may come up in every other picture only */
static const PeekList *peek_list(u32 age) { return &s_peek.list[(cx_load_acquire(&s_peek.ready) + PEEK_LISTS - age) % PEEK_LISTS]; }

void ps3_gx_peek_tokens(u32 *tokens)
{
    const u32 field = cx_load_relaxed(&s_peek.field);
    u32 age, i, k, n = 0;
    for (i = 0; i < GXS_TOKENS; i++) tokens[i] = 0;
    if (!s_peek.out) return;
    if (field != s_peek.seen) s_peek.idle = 0;
    s_peek.seen = field;
    if (s_peek.idle > PEEK_IDLE)
    {
        if (s_peek.made) cx_store_release(&s_peek.made, 0); /* the next time these are too old */
        return;
    }
    for (age = 0; age < 2; age++)
    {
        const PeekList *l = peek_list(age);
        for (i = 0; i < l->n; i++)
        {
            for (k = 0; k < n && tokens[k] != l->token[i]; k++) {}
            if (k == n && n < GXS_TOKENS) tokens[n++] = l->token[i];
        }
    }
}

void ps3_gx_peek_token(u32 token)
{
    PeekSet *t = &s_peek.set[s_peek.made % PEEK_SETS];
    u32 age, i, *p;
    s_peek.idle++;
    if (!s_peek.out) return;
    t->n = 0;
    t->token = token;
    t->first = s_peek.words;
    for (age = 0; age < 2 && !t->n; age++)
    {
        const PeekList *l = peek_list(age);
        for (i = 0; i < l->n && i < PEEKS; i++)
            if (l->token[i] == token) t->at[t->n++] = l->at[i];
    }
    if (!t->n) return;
    for (i = 0; i < t->n; i++) s_peek.out[(t->first + i) % PEEK_ROOM] = PEEK_OPEN;
    cx_store_release(&s_peek.words, s_peek.words + t->n);
    cx_sync();
    flush_batch();
    ps3_rsx_idle(); /* everything up to here is drawn */
    p = rsx_begin(3);
    p[0] = rsx_head(PEEK_M2MF | 0x184, 2); /* from video memory to main memory */
    p[1] = GCM_DMA_MEMORY_FRAME_BUFFER;
    p[2] = GCM_DMA_MEMORY_HOST_BUFFER;
    rsx_end(p + 3);
    for (i = 0; i < t->n; i++)
    {
        const u32 x = t->at[i] & 0x3FF, y = t->at[i] >> 16 & 0x3FF;
        p = rsx_begin(9);
        p[0] = rsx_head(PEEK_M2MF | 0x30C, 8);
        p[1] = (t->at[i] >> 31 ? s.efb.depth : s.efb.colour) + y * EFB_PITCH + x * 4;
        p[2] = s_peek.offset + (t->first + i) % PEEK_ROOM * 4;
        p[3] = p[4] = 0;
        p[5] = 4;
        p[6] = 1;
        p[7] = 1 << 8 | 1;
        p[8] = 0;
        rsx_end(p + 9);
    }
    ps3_rsx_idle(); /* before anything else is drawn */
    cx_store_release(&s_peek.made, s_peek.made + 1);
}

u32 ps3_gx_peek(void *ctx, u32 addr, int)
{
    const CxSystem *sys = (const CxSystem *)ctx;
    const u32 depth = addr >> 22 & 1, x = addr >> 2 & 0x3FF, y = addr >> 12 & 0x3FF, place = depth << 31 | y << 16 | x, field = (u32)sys->vi.fields;
    /* a game that is not in the interrupt of a token has waited until everything was drawn */
    const u32 token = sys->gpu.peSignalToken ? GXS_TOKEN | sys->gpu.peToken : (u32)GXS_TOKEN_DONE, made = cx_load_acquire(&s_peek.made);
    PeekList *l;
    u32 age, i;
    if (!s_peek.out || x >= CX_EFB_W || y >= CX_EFB_H) return depth ? PEEK_FAR : 0;
    if (field != s_peek.field) /* the questions of the field before are complete */
    {
        if (s_peek.list[s_peek.now].n)
        {
            cx_store_release(&s_peek.ready, s_peek.now);
            s_peek.now = (s_peek.now + 1) % PEEK_LISTS;
        }
        s_peek.list[s_peek.now].n = 0;
        s_peek.field = field;
    }
    l = &s_peek.list[s_peek.now];
    for (i = 0; i < l->n && (l->at[i] != place || l->token[i] != token); i++) {}
    if (i == l->n && i < PEEKS)
    {
        l->at[i] = place;
        l->token[i] = token;
        l->n = i + 1;
    }
    for (age = 1; age < PEEK_SETS && age <= made; age++)
    {
        const PeekSet *t = &s_peek.set[(made - age) % PEEK_SETS];
        u32 best = PEEK_WIDE + 1, at = 0, v;
        if (cx_load_acquire(&s_peek.words) - t->first > PEEK_ROOM) break; /* there are newer ones at its place */
        if (t->token != token) continue;
        for (i = 0; i < t->n; i++)
        {
            const s32 dx = (s32)(t->at[i] & 0x3FF) - (s32)x, dy = (s32)(t->at[i] >> 16 & 0x3FF) - (s32)y;
            const u32 a = (u32)(dx < 0 ? -dx : dx), b = (u32)(dy < 0 ? -dy : dy), d = a > b ? a : b;
            if (t->at[i] >> 31 == depth && d < best)
            {
                best = d;
                at = i;
            }
        }
        if (best > PEEK_WIDE) continue;
        v = s_peek.out[(t->first + at) % PEEK_ROOM];
        if (v != PEEK_OPEN) return depth ? v >> 8 : v;
    }
    return depth ? PEEK_FAR : 0;
}

#include "ps3_gx_share.inl"
