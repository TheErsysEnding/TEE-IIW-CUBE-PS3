// HarissaCube PS3 Port - the graphics front end on an SPE: textures, as find_map() and get_tex() in ps3_gx.cpp
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs_draw.h"
#include "gxs_regs.h"

enum { FMT_RGBA8 = 6, FMT_C4 = 8, FMT_C8 = 9, FMT_C14X2 = 10, FMT_CMPR = 14 };

GxsCopy g_copy[GXS_COPIES] ALIGNED(128);
Unit g_unit[8] ALIGNED(16);

/* Textures that were looked at in this frame */
enum { KNOWN = 64, PALETTES = 16 };
typedef struct { W key; u32 offset, format, remap, size, pitch, levels, frame, inval; } Known;
static Known s_known[KNOWN] ALIGNED(16);
static struct { u32 tlut, hash; } s_palette[PALETTES];

static u32 s_copies, s_texs;            /* the numbers the tables had when they were read */
static W s_copyAt[GXS_COPIES / 4];      /* where the copies are */
static GxsTex s_set[GXS_WAYS] ALIGNED(128);
static u32 s_gen[4] ALIGNED(16);

u8 g_room[ROOM_BYTES] ALIGNED(128);
u32 g_roomTags;

/* ---- sizes ---- */

/* A block has 8 pixels in each direction, or 4; the numbers are the shifts */
static inline u32 block_w(u32 format) { return 2 + (0x4307u >> format & 1); }  /* 0, 1, 2, 8, 9, 14 */
static inline u32 block_h(u32 format) { return 2 + (0x4101u >> format & 1); }  /* 0, 8, 14 */
static inline u32 block_bytes(u32 format) { return format == FMT_RGBA8 ? 64 : 32; }
u32 tex_blocks_w(u32 format, u32 w) { return (w + (1 << block_w(format)) - 1) >> block_w(format); }
u32 tex_blocks_h(u32 format, u32 h) { return (h + (1 << block_h(format)) - 1) >> block_h(format); }

/* Mip levels, as cx_gx_tex_levels() */
static u32 levels_of(u32 mode0, u32 mode1, u32 w, u32 h)
{
    const u32 mip = mode0 >> 5 & 3;
    u32 n, most;
    if (mip == 0 || mip == 3) return 1;
    n = 32 - spu_extract(spu_cntlz(spu_promote(w | h, 0)), 0);
    most = (mode1 >> 12 & 15) + 1;
    if (n > most) n = most;
    return n > 11 ? 11 : n;
}

/* ---- what is in RAM ---- */

/* So many pieces of 8 bytes, step bytes apart */
static void sum_apart(Sum *s, u32 at, u32 step, u32 n)
{
    enum { MOST = 256 };
    static const V half[2] = { { 255, 255, 255, 255, 255, 255, 255, 255 }, { 0, 0, 0, 0, 0, 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255 } };
    const W even = (W)half[at >> 3 & 1], odd = (W)half[(at + step) >> 3 & 1];
    mfc_list_element_t *list = (mfc_list_element_t *)room();
    W *data = (W *)(g_room + MOST * sizeof(*list));
    while (n)
    {
        const u32 k = n < MOST ? n : MOST;
        u32 i;
        for (i = 0; i < k; i++, at += step)
        {
            list[i].notify = 0;
            list[i].reserved = 0;
            list[i].size = 16;
            list[i].eal = ram_ea(at & ~15u);
        }
        mfc_getl(data, 0, list, k * sizeof(*list), TAG_ARRAY, 0, 0);
        dma_wait(1 << TAG_ARRAY);
        for (i = 0; i < k; i += 2)
        {
            sum(s, spu_and(data[i], even));
            if (i + 1 < k) sum(s, spu_and(data[i + 1], odd));
        }
        n -= k;
    }
}

void sum_ram(Sum *s, u32 at, u32 bytes)
{
    /* two pieces, one of them on its way */
    enum { PIECE = 8192 };
    u8 *const to = room();
    u32 k = 0, off = at & 127, left = bytes, n = left < PIECE - 128 - off ? left : PIECE - 128 - off, next;
    dma_get(to, ram_ea(at - off), (off + n + 15) & ~15u, TAG_ARRAY);
    while (left)
    {
        const u8 *p = to + k * PIECE + off;
        u32 i;
        left -= n;
        at += n;
        next = left < PIECE - 128 ? left : PIECE - 128;
        dma_wait(1u << (TAG_ARRAY + k));
        if (left) dma_get(to + (k ^ 1) * PIECE, ram_ea(at), (next + 15) & ~15u, TAG_ARRAY + (k ^ 1));
        if (!((u32)p & 15)) for (i = 0; i + 16 <= n; i += 16) sum(s, *(const W *)(p + i));
        else for (i = 0; i + 16 <= n; i += 16) sum(s, (W)bytes_at(p + i));
        if (i < n) sum(s, spu_and((W)bytes_at(p + i), (W)spu_maskb(0xFFFF0000u >> (n - i) & 0xFFFF)));
        off = 0;
        n = next;
        k ^= 1;
    }
}

/* The bytes cx_gx_tex_hash() and cx_gx_tex_hash_quick() look at */
static W contents(u32 at, u32 bytes, u32 step)
{
    Sum s = { spu_splats(1u), spu_splats(2u) };
    if (at + bytes <= g_boot.ramAlloc && bytes >= 8)
    {
        if (step == 8) sum_ram(&s, at, bytes & ~7u);
        else sum_apart(&s, at, step, (bytes - 8) / step + 1);
    }
    return sum_last(&s, bytes);
}

/* 1: everything counts. Then a command of the game can ask for another look at it */
static u32 looks_at_all(u32 format, u32 bytes)
{
    return bytes <= g_rsx.quickFull && (!g_rsx.quickFormats || (g_rsx.quickFormats >> format & 1));
}

static W contents_quick(u32 at, u32 format, u32 bytes)
{
    u32 step = looks_at_all(format, bytes) ? 8 : bytes / 64;
    W h;
    step = step <= 8 ? 8 : (step + 127) & ~127u;
    h = contents(at, bytes, step);
    if (step != 8 && at + bytes <= g_boot.ramAlloc) h = mix(h, contents(at + ((bytes - 8) & ~7u), 8, 8));
    return h;
}

static W contents_full(u32 at, u32 bytes)
{
    return contents(at, bytes, bytes > 8192 ? (bytes / 1024) & ~7u : 8);
}

static u32 level_bytes(u32 image)
{
    const u32 format = image >> 20 & 15;
    return tex_blocks_w(format, (image & 0x3FF) + 1) * tex_blocks_h(format, (image >> 10 & 0x3FF) + 1) * block_bytes(format);
}

/* It has read these from RAM: this is what was there. The game cannot have changed it, it does not know yet that the drawing is that far */
void tex_learn(u32 units)
{
    u32 m;
    for (m = 0; units; m++, units >>= 1)
    {
        GxsTex *t = &s_set[0];
        const u32 ea = g_boot.texs + g_work.tex[m] * (u32)sizeof(GxsTex);
        u32 bytes;
        if (!(units & 1)) continue;
        dma_get(t, ea, sizeof(*t), TAG_OBJECT);
        dma_wait(1 << TAG_OBJECT);
        if (!same(*(const W *)t->key, *(const W *)g_work.texKey[m]) || t->version == t->hashed) continue;
        bytes = level_bytes(t->key[1]);
        *(W *)t->quick = contents_quick(t->key[0], t->key[1] >> 20 & 15, bytes);
        *(W *)t->full = contents_full(t->key[0], bytes);
        t->hashed = t->version;
        dma_put(t, ea, sizeof(*t), TAG_OBJECT);
        dma_wait(1 << TAG_OBJECT);
    }
}

/* ---- copies of the EFB ---- */

void copies_look(void)
{
    u32 i;
    if (s_copies == g_rsx.copies) return;
    s_copies = g_rsx.copies;
    dma_get(g_copy, g_boot.copies, sizeof(g_copy), TAG_OBJECT);
    dma_wait(1 << TAG_OBJECT);
    for (i = 0; i < GXS_COPIES; i++)
        ((u32 *)s_copyAt)[i] = g_copy[i].format == 255 || (g_copy[i].covered & GXS_COPY_PARKED) ? ~0u : g_copy[i].addr;
}

/* ram_mark() */
void ram_mark(u32 at, u32 bytes, u32 *mark)
{
    enum { MOST = 64 }; /* 32 for large ones, but the steps are rounded down: 63 for 2016 bytes */
    static mfc_list_element_t list[MOST] ALIGNED(16);
    static u32 data[MOST][4] ALIGNED(16);
    u32 step = bytes / 32 & ~31u, i, n = 0;
    u64 h = 0xCBF29CE484222325ull;
    mark[0] = mark[1] = 0;
    if (at + bytes > g_boot.ramEnd1 && (at < g_boot.ramStart2 || at + bytes > g_boot.ramEnd2)) return; /* cx_bus_ram_range */
    if (!step) step = 32;
    for (i = 0; i + 8 <= bytes; i += step, n++)
    {
        list[n].notify = 0;
        list[n].reserved = 0;
        list[n].size = 16;
        list[n].eal = ram_ea((at + i) & ~15u);
    }
    mfc_getl(data, 0, list, n * sizeof(list[0]), TAG_OBJECT, 0, 0);
    dma_wait(1 << TAG_OBJECT);
    for (i = 0; i < n; i++)
    {
        const u32 *p = data[i] + ((at & 8) >> 2);
        h = (h ^ ((u64)p[0] << 32 | p[1])) * 0x100000001B3ull;
    }
    mark[0] = (u32)(h >> 32);
    mark[1] = (u32)h;
}

void copy_store(GxsCopy *c)
{
    dma_put(c, g_boot.copies + (u32)((const u8 *)c - (const u8 *)g_copy), sizeof(*c), TAG_OBJECT);
    dma_wait(1 << TAG_OBJECT);
    g_rsx.marks++;
}

/* The PPU sees that when it has its turn, and lets go of the image */
void copy_gone(GxsCopy *c)
{
    c->format = 255;
    ((u32 *)s_copyAt)[c - g_copy] = ~0u;
    copy_store(c);
}

/* Another one takes its place, only the image stays */
void copy_park(GxsCopy *c)
{
    c->covered |= GXS_COPY_PARKED;
    ((u32 *)s_copyAt)[c - g_copy] = ~0u;
    copy_store(c);
}

/* It was made once more: the textures it lies in do not have that yet */
void copy_new(GxsCopy *c)
{
    static const u32 one[4] ALIGNED(16) = { 1, 1, 1, 1 };
    u32 k, i;
    ((u32 *)s_copyAt)[c - g_copy] = c->addr;
    for (k = 0; k < GXS_COPY_IN; k++)
    {
        const u32 place = c->in[k >> 1] >> (k & 1 ? 0 : 16) & 0xFFFF;
        const u32 ea = g_boot.texs + (place - 1) * (u32)sizeof(GxsTex) + (u32)__builtin_offsetof(GxsTex, stale);
        if (!place) break;
        dma_put(&one[ea >> 2 & 3], ea, 4, TAG_OBJECT);
    }
    if (k) for (i = 0; i < KNOWN; i++) s_known[i].key = spu_splats(0u);
    copy_store(c);
}

/* Has the program written something else there? Once per frame is enough. 0: it has, and the copy is gone */
static int copy_alive(GxsCopy *c)
{
    u32 mark[2];
    if (c->checked == g_rsx.frame) return 1;
    ram_mark(c->addr, c->bytes, mark);
    if (mark[0] != c->mark[0] || mark[1] != c->mark[1])
    {
        copy_gone(c);
        /* other units may have it */
        g_newTex = 0xFF;
        return 0;
    }
    c->checked = g_rsx.frame;
    copy_store(c);
    return 1;
}

/* The newest one at this address */
static GxsCopy *copy_find(u32 addr)
{
    const W at = spu_splats(addr);
    GxsCopy *best = 0;
    u32 i;
    for (i = 0; i < GXS_COPIES / 4; i++)
    {
        u32 hit = spu_extract(spu_gather(spu_cmpeq(s_copyAt[i], at)), 0), k;
        for (k = 0; hit; k++, hit = hit << 1 & 15)
            if (hit & 8)
            {
                GxsCopy *c = &g_copy[4 * i + k];
                if (!best || c->made > best->made) best = c;
            }
    }
    return best;
}

/* Is this copy, which begins where the texture does, not the whole texture? */
static int copy_partly(const GxsCopy *c, u32 format, u32 w, u32 h, u32 levels, u32 repeats)
{
    const u32 bw = tex_blocks_w(format, w), bh = tex_blocks_h(format, h);
    if (levels > 1 || c->format != format || c->stride != bw * block_bytes(format) || c->blocks >> 16 > bw) return 0;
    return (c->covered & GXS_COPY_COVERED) || c->blocks >> 16 < bw || (c->blocks & 0xFFFF) < bh || ((c->blocks & 0xFFFF) > bh && repeats);
}

/* ---- one texture unit ---- */

/* The palettes may be others after every command of the PPU */
void tex_forget(void)
{
    u32 i;
    for (i = 0; i < PALETTES; i++) s_palette[i].tlut = ~0u;
    if (s_texs == g_rsx.texs) return;
    s_texs = g_rsx.texs;
    for (i = 0; i < KNOWN; i++) s_known[i].key = spu_splats(0u);
}

void tex_begin(void)
{
    s_copies = ~g_rsx.copies;
    s_texs = ~g_rsx.texs;
    tex_forget();
}

/* The hash of the first 512 bytes, cx_gx_tlut_hash() */
static u32 palette_hash(u32 tlut)
{
    static u32 hash[4] ALIGNED(16);
    const u32 k = tlut & (PALETTES - 1);
    if (s_palette[k].tlut != tlut)
    {
        const u32 ea = g_boot.tlutHash + (tlut & 0x3FF) * 4;
        dma_get(hash, ea & ~15u, 16, TAG_OBJECT);
        dma_wait(1 << TAG_OBJECT);
        s_palette[k].tlut = tlut;
        s_palette[k].hash = hash[ea >> 2 & 3];
    }
    return s_palette[k].hash;
}

float one_by(u32 n)
{
    const F f = spu_convtf(spu_splats(n), 0);
    const double e = (double)spu_extract(spu_re(f), 0), d = (double)n, r = e * (2.0 - e * d); /* 12 bits, 24 */
    return (float)(r * (2.0 - r * d)); /* and 48 */
}

static int wanted(u32 m, u32 place, W key, u32 why)
{
    g_want |= (why == GXS_WHY_PARTS ? GXS_WANT_TEX : GXS_WANT_TEX | GXS_WANT_LOOK) << m;
    g_why |= why;
    g_work.tex[m] = place;
    *(W *)g_work.texKey[m] = key;
    return 0;
}

int tex_unit(u32 m)
{
    static const u8 wraps[4] = { V_CLAMP, V_REPEAT, V_MIRROR, V_REPEAT };
    const u32 *bp = &g_gx.bp[m < 4 ? 0x80 + m : 0x9C + m];
    const u32 mode0 = bp[0], mode1 = bp[4], image = bp[8] & 0xFFFFFF, tlut = bp[0x18] & 0xFFF;
    const u32 addr = bp[0x14] << 5 & g_boot.ramMask, format = image >> 20;
    u32 w = (image & 0x3FF) + 1, h = (image >> 10 & 0x3FF) + 1;
    u32 levels = levels_of(mode0, mode1, w, h);
    Unit *u = &g_unit[m];
    GxsCopy *c;
    copies_look();
    if (bp[0xC] >> 21 & 1)
    {
        g_why |= GXS_WHY_TMEM;
        return 0;
    }
    c = copy_find(addr);
    if (c && !copy_alive(c)) c = 0;
    if (c && !copy_partly(c, format, w, h, levels, mode0 >> 2 & 3))
    {
        if (c->used != g_rsx.frame)
        {
            c->used = g_rsx.frame;
            copy_store(c);
        }
        levels = 1;
        u->offset = c->offset;
        u->format = c->texFormat;
        u->remap = c->remap;
        u->size = c->size;
        u->pitch = c->pitch;
        w = c->size >> 16;
        h = c->size & 0xFFFF;
    }
    else
    {
        const u32 indexed = format >= FMT_C4 && format <= FMT_C14X2, bytes = level_bytes(image);
        const W key = { addr, image | levels << 24 | 1u << 31, indexed ? tlut : 0, indexed ? palette_hash(tlut) : 0 };
        const W h0 = mix(mix_first(3), key);
        const u32 inval = g_rsx.quickFormats && looks_at_all(format, bytes) ? g_rsx.inval : 0;
        Known *t = &s_known[spu_extract(h0, 1) % KNOWN];
        if (!same(t->key, key) || t->frame != g_rsx.frame || t->inval != inval)
        {
            const u32 set = spu_extract(h0, 0) % (GXS_TEXS / GXS_WAYS);
            GxsTex *e = s_set;
            u32 place, k;
            dma_get(s_set, g_boot.texs + set * (u32)sizeof(s_set), sizeof(s_set), TAG_OBJECT);
            dma_get(&s_gen[g_boot.texGen >> 2 & 3], g_boot.texGen, 4, TAG_OBJECT);
            dma_wait(1 << TAG_OBJECT);
            for (k = 0; k < GXS_WAYS && !same(*(const W *)s_set[k].key, key); k++) {}
            if (k == GXS_WAYS)
            {
                /* a place that is free, or the one that was not used for the longest time */
                u32 i, best = 0, age = 0;
                for (i = 0; i < GXS_WAYS; i++)
                {
                    const u32 a = s_set[i].key[1] ? g_rsx.frame - s_set[i].used : 0xFFFFFFFFu;
                    if (a >= age) age = a, best = i;
                }
                return wanted(m, set * GXS_WAYS + best, key, GXS_WHY_TEXTURE);
            }
            e = &s_set[k];
            place = set * GXS_WAYS + k;
            if (e->version != e->hashed) return wanted(m, place, key, GXS_WHY_NOT_LEARNT);
            if (e->stale) return wanted(m, place, key, GXS_WHY_PARTS);
            if (e->checked != g_rsx.frame || e->inval != inval)
            {
                const u32 gen = s_gen[g_boot.texGen >> 2 & 3], turn = g_rsx.frame + (addr >> 5), last = e->checked + (addr >> 5); /* tex_check() */
                if (!same(contents_quick(addr, format, bytes), *(const W *)e->quick)) return wanted(m, place, key, GXS_WHY_CONTENTS);
                if ((e->gen != gen || !(turn & 15) || (turn ^ last) >> 4) && !same(contents_full(addr, bytes), *(const W *)e->full))
                    return wanted(m, place, key, GXS_WHY_CONTENTS);
                e->checked = g_rsx.frame;
                e->gen = gen;
                e->inval = inval;
            }
            if (e->used != g_rsx.frame || e->checked == g_rsx.frame)
            {
                e->used = g_rsx.frame;
                dma_put(&e->checked, g_boot.texs + place * (u32)sizeof(GxsTex) + (u32)((u8 *)&e->checked - (u8 *)e), 16, TAG_OBJECT);
                dma_wait(1 << TAG_OBJECT);
            }
            t->key = key;
            t->offset = e->offset;
            t->format = e->format;
            t->remap = e->remap;
            t->size = e->size;
            t->pitch = e->pitch;
            t->levels = e->levels;
            t->frame = g_rsx.frame;
            t->inval = inval;
        }
        u->offset = t->offset;
        u->format = t->format;
        u->remap = t->remap;
        u->size = t->size;
        u->pitch = t->pitch;
        levels = t->levels;
    }
    /* bind_map() */
    {
        const u32 mip = levels > 1 ? mode0 >> 5 & 3 : 0;
        u32 control = 1u << 31, filter = ((mode0 >> 7 & 1) + 1 + 2 * mip) << 16 | (mode0 >> 4 & 1 ? 2u : 1u) << 24 | 1 << 13;
        if (mip)
        {
            u32 lo = (mode1 & 0xFF) << 4, hi = (mode1 >> 8 & 0xFF) << 4;
            if (hi > 0xC00) hi = 0xC00;
            if (mip == 1 && (lo & 255) == 128) lo++; /* halves are rounded up */
            if (lo > hi) lo = hi;
            control |= lo << 19 | hi << 7;
            filter |= (u32)((s32)(mode0 << 15) >> 24 << 3) & 0x1FFF;
        }
        else control |= 0xC00u << 7;
        u->control = control;
        u->filter = filter;
        u->wrap = (u32)wraps[mode0 & 3] | (u32)wraps[mode0 >> 2 & 3] << 8 | V_CLAMP << 16;
    }
    if (u->w != w) u->w = w, u->x = one_by(w);
    if (u->h != h) u->h = h, u->y = one_by(h);
    return 1;
}

/* Its registers: offset, format, wrap, control, remap, filter, size, from the first to the last one that is another */
void tex_bind(u32 m)
{
    const Unit *u = &g_unit[m];
    u32 *reg = &g_reg[(R_TEX + 32 * m) >> 2];
    const W a = { u->offset, u->format, u->wrap, u->control }, b = { u->remap, u->filter, u->size, reg[7] };
    const u32 other = ~(spu_extract(spu_gather(spu_cmpeq(a, ((const W *)reg)[0])), 0) << 4 | spu_extract(spu_gather(spu_cmpeq(b, ((const W *)reg)[1])), 0)) & 0xFF;
    if (other)
    {
        u32 *p, k, first = 0, last = 6;
        rsx_change();
        ((W *)reg)[0] = a;
        ((W *)reg)[1] = b;
        while (!(other << first & 0x80)) first++;
        while (!(other << last & 0x80)) last--;
        p = cmd(8);
        *p++ = head(R_TEX + 32 * m + 4 * first, last - first + 1);
        for (k = first; k <= last; k++) *p++ = reg[k];
        g_cmd = p;
    }
    rsx_set(R_TEX_SIZE1 + 4 * m, u->pitch);
}
