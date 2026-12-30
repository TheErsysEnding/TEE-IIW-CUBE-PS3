// HarissaCube PS3 Port - GX drawing on the RSX: the tables for the graphics front end on an SPE. Part of ps3_gx.cpp
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_gx_share.h"
#include "ps3_gxs.h"

#include <malloc.h>

extern int g_cxDlCheck;

namespace
{

static_assert((int)COPIES == (int)GXS_COPIES && (int)XFBS == (int)GXS_PICTURES, "both sides need tables of the same size");

GxsFp *s_shareFp;
GxsVp *s_shareVp;
GxsTex *s_shareTex;
GxsCopy *s_shareCopy;
GxsRun *s_shareRun;
u16 *s_shareOwner;      /* the texture that has this place */

/* Memory for the programs, in pieces that stay until all of them go: programs_drop() */
enum { SHARE_PIECE = 256 * 1024, SHARE_HEAD = 16 /* where the piece before is */ };
u8 *s_shareLast;
u8 *s_sharePiece;
u32 s_sharePieceEa, s_shareLeft;

u32 share_room(u32 bytes, u8 **p)
{
    u32 ea;
    bytes = (bytes + 15) & ~15u;
    if (bytes > SHARE_PIECE - SHARE_HEAD) return 0;
    if (bytes > s_shareLeft)
    {
        u8 *b = (u8 *)memalign(128, SHARE_PIECE);
        if (!b)
        {
            programs_failed();
            return 0;
        }
        *(u8 **)b = s_shareLast;
        s_shareLast = b;
        s_sharePiece = b + SHARE_HEAD;
        s_sharePieceEa = ps3_gxs_ea(b, SHARE_PIECE, 4) + SHARE_HEAD;
        s_shareLeft = SHARE_PIECE - SHARE_HEAD;
        s_programBytes += SHARE_PIECE;
    }
    *p = s_sharePiece;
    ea = s_sharePieceEa;
    s_sharePiece += bytes;
    s_sharePieceEa += bytes;
    s_shareLeft -= bytes;
    return ea;
}

/* All programs have gone */
void share_drop(void)
{
    while (s_shareLast)
    {
        u8 *b = s_shareLast;
        s_shareLast = *(u8 **)b;
        free(b);
    }
    s_shareLeft = 0;
    if (s_shareFp) memset(s_shareFp, 0, GXS_FPS * sizeof(GxsFp));
    if (s_shareVp) memset(s_shareVp, 0, GXS_VPS * sizeof(GxsVp));
    s_share.fp = NULL;
    s_share.vp = NULL;
    s_share.objects++;
    s_share.touched |= GXS_TOUCHED_REGISTERS | GXS_TOUCHED_CONSTANTS | GXS_TOUCHED_PROGRAMS;
}

/* The place of this texture in the table shows what it is now */
void share_tex(const Tex *e)
{
    GxsTex *o;
    if (!e->place) return;
    o = &s_shareTex[e->place - 1];
    s_share.texs++;
    if (!e->valid)
    {
        memset(o, 0, sizeof(*o));
        s_shareOwner[e->place - 1] = 0;
        return;
    }
    o->offset = e->t.offset;
    o->format = e->t.format;
    o->remap = e->t.remap;
    o->size = e->t.size;
    o->pitch = e->t.pitch;
    o->levels = e->levels;
    o->version = e->version;
    o->stale = e->stale;
}

/* What the SPE has seen of it: when it has used it, whether there is a new copy that lies in it, and when it has compared it with the RAM */
void share_seen(Tex *e)
{
    const GxsTex *o;
    if (!e->place) return;
    o = &s_shareTex[e->place - 1];
    if ((s32)(o->used - e->used) > 0) e->used = o->used;
    if (o->stale) e->stale = 1;
    if (o->version != o->hashed || (s32)(o->checked - e->checked) < 0) return;
    e->checked = o->checked;
    e->gen = o->gen;
    e->inval = o->inval;
}

/* This code has compared it */
void share_checked(const Tex *e)
{
    GxsTex *o;
    if (!e->place) return;
    o = &s_shareTex[e->place - 1];
    o->checked = e->checked;
    o->gen = e->gen;
    o->inval = e->inval;
}

void share_fp(const GxsWork *w)
{
    const Fp *f = s_share.fp;
    GxsFp *o = &s_shareFp[w->fp % GXS_FPS];
    u32 i;
    if (s_share.proj != w->proj || s_share.unit != w->unit)
    {
        CX_ERROR("[gx] a program for %02X %05X instead of %02X %05X", s_share.proj, s_share.unit, w->proj, w->unit);
        return;
    }
    if (f && !f->shared)
    {
        Fp *g = s_share.fp;
        const u32 first = g->f.patches * (u32)sizeof(GxsPatch);
        u8 *p;
        g->shared = share_room(first + g->f.words * 4, &p);
        if (!g->shared) return;
        for (i = 0; i < g->f.patches; i++)
        {
            GxsPatch *q = (GxsPatch *)p + i;
            q->place = (u32)g->f.patch[i].word << 16 | (u32)g->f.patch[i].dyn;
            q->mul = rsx_float(g->f.patch[i].mul);
            q->add = rsx_float(g->f.patch[i].add);
            q->pad = 0;
        }
        memcpy(p + first, g->f.code, g->f.words * 4);
        free(g->f.code); /* one of them is enough */
        g->f.code = (u32 *)(p + first);
        s_programBytes -= g->f.words * 4;
    }
    memset(o, 0, sizeof(*o));
    if (f)
    {
        for (i = 0; i < f->used; i++) o->uses[f->dyn[i] >> 5] |= 1u << ((f->dyn[i] & 31) ^ 3);
        o->data = f->shared;
        o->patches = f->f.patches;
        o->words = f->f.words;
        o->control = f->f.control;
        o->inputs = (f->f.texcoords & 0xFF) | f->f.colours << 8;
        o->offset = f->offset;
    }
    else o->bad = 1;
    memcpy(o->key, w->fpKey, sizeof(o->key));
}

void share_vp(const GxsWork *w)
{
    Vp *v = s_share.vp;
    GxsVp *o = &s_shareVp[w->vp % GXS_VPS];
    if (v && !v->shared)
    {
        u8 *p;
        v->shared = share_room(v->instructions * 16, &p);
        if (!v->shared) return;
        memcpy(p, v->code, v->instructions * 16);
        free(v->code);
        v->code = (u32 *)p;
        s_programBytes -= v->instructions * 16;
    }
    memset(o, 0, sizeof(*o));
    if (v)
    {
        o->code = v->shared;
        o->instructions = v->instructions;
        o->inputs = v->inputs;
        o->outputs = v->outputs;
    }
    else o->bad = 1;
    memcpy(o->key, w->vpKey, sizeof(o->key));
}

void share_texture(const GxsWork *w, u32 m, int look)
{
    const u32 n = s_share.tex[m], place = w->tex[m] % GXS_TEXS;
    Tex *e = &s_tex[n];
    GxsTex *o = &s_shareTex[place];
    if (!n || !e->valid) return;
    if (!look && e->place == place + 1 && o->version == o->hashed)
    {
        /* it was only waiting for a copy: what the SPE knows of the RAM is still the same, and it does not have to look at it again for this picture */
        o->checked = e->checked;
        o->used = e->used;
        o->gen = e->gen;
        o->inval = e->inval;
        return;
    }
    if (e->place && e->place != place + 1)
    {
        /* it was under another key before */
        memset(&s_shareTex[e->place - 1], 0, sizeof(*o));
        s_shareOwner[e->place - 1] = 0;
    }
    if (s_shareOwner[place] && s_shareOwner[place] != n)
    {
        Tex *was = &s_tex[s_shareOwner[place]];
        share_seen(was);
        was->place = 0;
        share_parts(was);
    }
    s_shareOwner[place] = (u16)n;
    e->place = place + 1;
    share_parts(e);
    memcpy(o->key, w->texKey[m], sizeof(o->key));
    o->checked = e->checked;
    o->used = e->used;
    o->gen = e->gen;
    o->inval = e->inval;
    o->hashed = e->version - 1; /* the SPE has to look at the RAM */
    share_tex(e);
}

/* The next copy into this texture has to be reported to it. The SPE does that when it knows where the texture is */
void share_parts(const Tex *e)
{
    u32 i, k;
    s32 x, y;
    for (i = 0; i < COPIES; i++)
    {
        Copy *c = &s_copy[i];
        if (!c->img || !c->listed || !place(&e->at, &c->at, &x, &y)) continue;
        for (k = 0; k < GXS_COPY_IN && !(e->place && c->in[k] == e->place); k++) {}
        if (k < GXS_COPY_IN) continue;
        c->listed = 0;
        s_share.newCopies = 1;
    }
}

/* The textures this copy lies in. Those the SPE cannot tell have to look for new copies whenever they are used */
void share_in(Copy *c)
{
    u32 i, n = 0;
    s32 x, y;
    memset(c->in, 0, sizeof(c->in));
    for (i = 0; i < s_spans; i++)
    {
        Tex *e = &s_tex[s_span[i].tex];
        if (s_span[i].from >= c->at.addr + c->bytes || c->at.addr >= s_span[i].to || !place(&e->at, &c->at, &x, &y)) continue;
        if (e->place && n < GXS_COPY_IN) c->in[n++] = (u16)e->place;
        else if (!e->stale)
        {
            e->stale = 1;
            share_tex(e);
        }
    }
    c->listed = 1;
}

/*
 * As copy_slot(), but those that lose their place keep their images: some programs use an address for several kinds of copies in turns, and
 * with an image for each the SPE can make all of them without this code
 */
Copy *share_slot(const Area *a, u32 w, u32 h)
{
    enum { PARKED = 16 };
    Copy *take = NULL, *spare = NULL, *old = NULL;
    u32 i, parked = 0;
    s32 x, y;
    for (i = 0; i < COPIES; i++)
    {
        Copy *c = &s_copy[i];
        const int same = c->at.format == a->format && c->at.stride == a->stride;
        int below;
        if (!c->img)
        {
            spare = c;
            continue;
        }
        if (same && c->at.addr == a->addr && c->at.w == a->w && c->at.h == a->h && c->img->s.width == w && c->img->s.height == h)
        {
            take = c;
            continue;
        }
        if (same) below = place(a, &c->at, &x, &y) && y >= 0 && y + c->at.h <= a->h;
        else below = c->at.addr == a->addr;
        if (below) c->parked = 1;
        else if (s.frame - c->used > 900)
        {
            drop_copy(c);
            spare = c;
            continue;
        }
        parked += c->parked;
        if (!old || c->parked > old->parked || (c->parked == old->parked && (s.frame - c->used > s.frame - old->used ||
            (c->used == old->used && c->made < old->made)))) old = c;
    }
    if (old && (parked > PARKED || (!take && !spare)))
    {
        drop_copy(old);
        spare = old;
    }
    if (!take) return spare;
    take->parked = 0;
    return take;
}

/* The images of those that have lost their place are the first to go when there is no room in video memory */
u32 share_unpark(void)
{
    u32 i, n = 0;
    for (i = 0; i < COPIES; i++)
        if (s_copy[i].img && s_copy[i].parked)
        {
            drop_copy(&s_copy[i]);
            n++;
        }
    return n;
}

void share_copies(void)
{
    u32 i;
    for (i = 0; i < COPIES; i++)
    {
        Copy *c = &s_copy[i];
        GxsCopy *o = &s_shareCopy[i];
        if (!c->img)
        {
            o->format = 255;
            continue;
        }
        o->addr = c->at.addr;
        o->stride = c->at.stride;
        o->format = c->at.format;
        o->blocks = c->at.w << 16 | c->at.h;
        o->bytes = c->bytes;
        o->mark[0] = (u32)(c->mark >> 32);
        o->mark[1] = (u32)c->mark;
        o->made = c->made;
        o->used = c->used;
        o->checked = c->checked;
        o->covered = (c->covered ? (u32)GXS_COPY_COVERED : 0) | (c->img->refs == 1 ? (u32)GXS_COPY_KNOWN : 0) | (c->parked ? (u32)GXS_COPY_PARKED : 0);
        if (!c->listed) share_in(c);
        o->in[0] = (u32)c->in[0] << 16 | c->in[1];
        o->in[1] = (u32)c->in[2] << 16 | c->in[3];
        o->offset = c->img->t.offset;
        o->texFormat = c->img->t.format;
        o->remap = c->img->t.remap;
        o->size = c->img->t.size;
        o->pitch = c->img->t.pitch;
    }
}

template <class T> T *share_table(u32 n, u32 *ea)
{
    T *t = (T *)memalign(128, n * sizeof(T));
    if (!t) return NULL;
    memset(t, 0, n * sizeof(T));
    *ea = ps3_gxs_ea(t, n * sizeof(T), 4);
    return t;
}

} // namespace

int ps3_gx_share_start(GxsBoot *b)
{
    static u32 ea[5];
    u32 n;
    if (!s_shareFp) s_shareFp = share_table<GxsFp>(GXS_FPS, &ea[0]);
    if (!s_shareVp) s_shareVp = share_table<GxsVp>(GXS_VPS, &ea[1]);
    if (!s_shareTex) s_shareTex = share_table<GxsTex>(GXS_TEXS, &ea[2]);
    if (!s_shareRun) s_shareRun = share_table<GxsRun>(GXS_RUNS, &ea[3]);
    if (!s_shareCopy) s_shareCopy = share_table<GxsCopy>(GXS_COPIES, &ea[4]);
    if (!s_shareOwner) s_shareOwner = (u16 *)calloc(GXS_TEXS, sizeof(u16));
    if (!s_shareFp || !s_shareVp || !s_shareTex || !s_shareRun || !s_shareCopy || !s_shareOwner) return -1;
    memset(s_shareTex, 0, GXS_TEXS * sizeof(GxsTex));
    memset(s_shareRun, 0, GXS_RUNS * sizeof(GxsRun));
    memset(s_shareOwner, 0, GXS_TEXS * sizeof(u16));
    for (n = 1; n <= TEX_MAX; n++) s_tex[n].place = 0;
    for (n = 0; n < COPIES; n++) s_copy[n].listed = 0; /* nobody has kept that up to date without the SPE */
    b->fps = ea[0];
    b->vps = ea[1];
    b->texs = ea[2];
    b->runs = ea[3];
    b->copies = ea[4];
    b->tlutHash = ps3_gxs_ea(cx_gx_tlut_hashes(), (CX_TMEM_SIZE >> 9) * 4, 4);
    b->texGen = ps3_gxs_ea((const void *)&g_cxTexWriteGen, 4, 4);
    b->efb = s.efb.colour;
    b->efbDepth = s.efb.depth;
    b->efbPitch = s.efb.pitch;
    b->efbFormat = s.efbColour.format;
    b->efbRemap = s.efbColour.remap;
    ps3_rsx_flat_program(&b->flatInputs, &b->flatOutputs);
    b->listCheck = (u32)g_cxDlCheck;
    if (s.keep)
    {
        b->keep = ps3_gxs_ea(g_vram + s.keepAt, KEEP_BYTES, 4);
        b->keepIndices = ps3_gxs_ea(g_vram + s.keepAt, KEEP_BYTES, 2);
        b->keepOffset = s.keepAt;
        b->keepBytes = KEEP_BYTES;
    }
    /* the memory for display lists is the SPE's now */
    s.keepGen++;
    s.keepUsed = 0;
    s_share.dlCache = g_cxDlCache;
    g_cxDlCache = 0;
    s_share.objects++;
    s_share.copies++;
    s_share.newCopies = 1;
    s_share.marks = 0; /* the SPE counts from there */
    s_share.touched = 0;
    s_share.on = 1;
    return 0;
}

void ps3_gx_share_stop(void)
{
    u32 n;
    if (!s_share.on) return;
    s_share.on = 0;
    share_unpark();
    for (n = 1; n <= TEX_MAX; n++)
    {
        share_seen(&s_tex[n]);
        s_tex[n].place = 0;
    }
    g_cxDlCache = s_share.dlCache;
    g_cxDlcEpoch++;
    s.keepGen++;
}

void ps3_gx_share_enter(const GxsRsx *r)
{
    u32 i;
    if (!s_share.on) return;
    /* the SPE makes copies to the screen as well */
    s.frame = r->frame;
    s.stamp = r->stamp;
    s.pictures = r->pictures;
    s.made = r->made;
    for (i = 0; i < XFBS; i++)
    {
        Xfb *x = &s_xfb[i];
        const GxsPicture *o = &r->picture[i];
        if (!o->size) continue;
        x->stride = o->stride;
        x->lines = o->lines;
        x->made = o->made;
        x->picture = o->picture;
        x->mark = (u64)o->mark[0] << 32 | o->mark[1];
    }
    if (r->marks == s_share.marks) return;
    s_share.marks = r->marks;
    for (i = 0; i < COPIES; i++)
    {
        Copy *c = &s_copy[i];
        const GxsCopy *o = &s_shareCopy[i];
        if (!c->img) continue;
        if (o->format == 255)
        {
            drop_copy(c); /* the program has written something else there */
            continue;
        }
        if ((s32)(o->used - c->used) > 0) c->used = o->used;
        if ((s32)(o->checked - c->checked) > 0) c->checked = o->checked;
        c->mark = (u64)o->mark[0] << 32 | o->mark[1];
        c->made = o->made;
        c->covered = o->covered & GXS_COPY_COVERED;
        c->parked = o->covered / GXS_COPY_PARKED & 1;
    }
}

void ps3_gx_share_want(u32 want)
{
    s_share.force = want / GXS_WANT_LOOK;
    s_share.did = 0;
    memset(s_share.tex, 0, sizeof(s_share.tex));
}

void ps3_gx_share_fill(const GxsWork *w, u32 want)
{
    u32 m;
    s_share.force = 0;
    if (!s_share.on) return;
    if ((want & GXS_WANT_FP) && (s_share.did & GXS_WANT_FP)) share_fp(w);
    if ((want & GXS_WANT_VP) && (s_share.did & GXS_WANT_VP)) share_vp(w);
    for (m = 0; m < 8; m++)
        if (want / GXS_WANT_TEX >> m & 1) share_texture(w, m, want / GXS_WANT_LOOK >> m & 1);
}

u32 ps3_gx_share_leave(GxsRsx *r)
{
    u32 touched, i;
    if (s_programBytes > PROGRAM_BYTES) programs_drop();
    touched = s_share.touched;
    s_share.touched = 0;
    if (s_share.newCopies)
    {
        s_share.newCopies = 0;
        s_share.copies++;
        share_copies();
    }
    r->frame = s.frame;
    r->stamp = s.stamp;
    r->pictures = s.pictures;
    r->made = s.made;
    for (i = 0; i < XFBS; i++)
    {
        const Xfb *x = &s_xfb[i];
        GxsPicture *o = &r->picture[i];
        o->size = 0;
        if (!x->img) continue;
        o->addr = x->addr;
        o->size = x->img->s.width << 16 | x->img->s.height;
        o->offset = x->img->s.colour;
        o->pitch = x->img->s.pitch;
        o->stride = x->stride;
        o->lines = x->lines;
        o->made = x->made;
        o->picture = x->picture;
        o->mark[0] = (u32)(x->mark >> 32);
        o->mark[1] = (u32)x->mark;
    }
    r->copies = s_share.copies;
    r->texs = s_share.texs;
    r->objects = s_share.objects;
    r->quickFull = g_cxTexQuickFull;
    r->quickFormats = g_cxTexQuickFmt;
    r->inval = g_cxTexInvalGen;
    return touched;
}
