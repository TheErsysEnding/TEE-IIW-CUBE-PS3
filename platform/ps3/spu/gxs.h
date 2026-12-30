// HarissaCube PS3 Port - the graphics front end on an SPE: what its parts have in common
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_SPU_GXS_H
#define PS3_SPU_GXS_H

#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <stdint.h>
#include <string.h>

#include "gxs_shared.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef vec_uchar16 V;
typedef vec_uint4 W;
typedef vec_float4 F;

#define ALIGNED(n) __attribute__((aligned(n)))
#define OFTEN(x) __builtin_expect(!!(x), 1)
#define SELDOM(x) __builtin_expect(!!(x), 0)
#define RARE __attribute__((noinline, cold))

/* ---- memory ---- */

enum
{
    TAG_IN, TAG_IN2, TAG_LIST, TAG_XF, TAG_ARRAY, TAG_ARRAY2, TAG_OBJECT, TAG_PROGRAM, TAG_OUT, TAG_OUT2, TAG_INDEX, TAG_INDEX2, TAG_COMMANDS, TAG_WORDS, TAG_MISC,
    /* what the RSX reads: it has to be there before the commands that use it */
    TAGS_DATA = 1 << TAG_PROGRAM | 1 << TAG_OUT | 1 << TAG_OUT2 | 1 << TAG_INDEX | 1 << TAG_INDEX2
};

static inline void dma_get(void *ls, u32 ea, u32 bytes, u32 tag) { mfc_get(ls, ea, bytes, tag, 0, 0); }
static inline void dma_put(const void *ls, u32 ea, u32 bytes, u32 tag) { mfc_put((void *)ls, ea, bytes, tag, 0, 0); }
static inline void dma_wait(u32 tags)
{
    mfc_write_tag_mask(tags);
    mfc_read_tag_status_all();
}
/* One word, after every other command with this tag */
void put_word(u32 value, u32 ea, u32 tag);
/* Any bytes to any place; waits */
void put_bytes(const u8 *from, u32 ea, u32 bytes);

static inline V bytes_at(const u8 *p)
{
    static const V same = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    const V *q = (const V *)((u32)p & ~15u);
    return spu_shuffle(q[0], q[1], (V)spu_add((W)same, (W)spu_splats((u8)((u32)p & 15))));
}
static inline u32 word_at(const u8 *p) { return spu_extract((W)bytes_at(p), 0); }

/* ---- what is there of the GX ---- */

extern GxsBoot g_boot;
extern GxsState g_gx;
extern GxsAsk g_ask;

/* What has changed since the last draw */
enum
{
    NEW_KEY = 1,        /* what the pixel program is made of */
    NEW_TEV = 2,        /* its registers and constants */
    NEW_PIXEL = 4,      /* its other numbers */
    NEW_RASTER = 8,     /* depth, blending, culling, scissor */
    NEW_VERTEX = 16,    /* VCD, VAT */
    NEW_XF = 32,        /* registers of the transform unit */
    NEW_INDEX = 64,     /* numbers of the matrices */
    NEW_ARRAYS = 128,
    NEW_SCISSOR = 256,  /* the offset, it is part of the viewport */
    NEW_ROWS = 512,     /* matrices, normals, lights */
    NEW_EMIT = 1024,    /* nobody knows what is in the registers of the RSX */
    NEW_ALL = 0x7FF
};
extern u32 g_new;
extern u32 g_newTex;    /* one bit for each texture unit with other registers */

/* ---- commands of the GX ---- */

enum
{
    COMMAND_LIMIT = 4096, /* a longer one that does not come from a display list is not brought into the local store as a whole */
    COMMAND_SAFE = 80     /* everything but a draw is shorter */
};
typedef struct
{
    const u8 *p, *end;    /* what is here of it */
    u32 at, left;         /* a display list: the place of end in RAM, bytes behind it */
    u32 most;             /* a command with so many bytes can be here as a whole */
} Stream;

/* The commands in it, one after the other. From p on remains what is no whole command */
void parse(Stream *s, u32 inList);
/* The registers may have other values than before */
void parse_begin(void);
/* The first word of a command: its length when it is a draw, else 0 */
u32 draw_bytes(u32 first);

/* ---- the PPU ---- */

enum { PART_NONE, PART_PIXEL, PART_ALL };
/* What the PPU has to put into the tables on the way, GXS_WANT_*, and GXS_WHY_* */
extern u32 g_want, g_why;
extern GxsWork g_work;
extern u32 g_touched;     /* GXS_TOUCHED_* of this program since it has its turn, without the registers */
/* Hands everything over and waits until it is done. parts: how much of g_gx is needed */
void ask(u32 kind, u32 parts, u32 a, u32 b, u32 c, u32 d);
/* A picture may wait to be shown: now it is. Before anything that it could show changes */
void later_now(void);

/* ---- commands for the RSX ---- */

extern GxsRsx g_rsx;
extern u32 *g_cmd, *g_cmdEnd; /* where the next command goes, and how far they may go */
enum { GXS_CMD_SPARE = 64, GXS_CMD_MOST = 512 };

void cmd_next(void);
/* Room for so many words, at most GXS_CMD_MOST. Write them and set g_cmd behind them */
static inline u32 *cmd(u32 words)
{
    if (SELDOM(g_cmd + words > g_cmdEnd)) cmd_next();
    return g_cmd;
}

/* Triangles are collected that belong to the registers as they are now. Has to be drawn before anything else is set */
extern u32 g_open;
void draw_flush(void);
static inline void rsx_change(void)
{
    if (SELDOM(g_open)) draw_flush();
}

/* What the registers of the 3D unit hold, by method / 4 */
extern u32 g_reg[0x800];
void rsx_forget(void);
static inline void rsx_put(u32 method, u32 value)
{
    u32 *p;
    rsx_change();
    p = cmd(2);
    p[0] = 1 << 18 | method;
    p[1] = value;
    g_cmd = p + 2;
    g_reg[method >> 2] = value;
}
/* Only when it changes something */
static inline void rsx_set(u32 method, u32 value)
{
    if (g_reg[method >> 2] != value) rsx_put(method, value);
}

/* Quadwords to a place that is only a multiple of 4; up to 3 words behind them are lost. Returns their end */
u32 *rows_out(u32 *p, const W *rows, u32 n);
typedef struct { u32 colour, pitch, depth, zPitch, w, h; } Surface; /* as RsxSurface; zPitch 0: no depth */
void rsx_target(const Surface *s);
void rsx_scissor(u32 x, u32 y, u32 w, u32 h);
void rsx_viewport_z(u32 scale, u32 offset); /* the bits of two floats */
/* Vertices for the attributes that are read: so many quadwords each, from this offset on */
void rsx_vertices(u32 offset, u32 stride, u32 where);
/* Triangles; count is not larger than BATCH_MOST. where: V_FROM_*, as in the address of a vertex */
void rsx_draw(u32 offset, u32 count, u32 where);
enum { BATCH_MOST = 98304, EFB_W = 640, EFB_H = 528 };

/* Everything up to here may be read */
void rsx_publish(void);
void rsx_fence(void);
int rsx_passed(u32 seq);
extern u32 g_held;        /* ticks spent in here so far */
extern u32 g_labels;      /* how often it was looked up how far the RSX is */
void rsx_wait(u32 seq);
/* The PPU may write now, and it is the turn of the SPE again */
void rsx_give(void);
void rsx_take(void);

/* ---- the rings for vertices, indices and programs ---- */

enum { RING_VERTICES, RING_INDICES, RING_PROGRAMS, RING_KEEP /* only for this program */ };
extern GxsRing g_keep;
static inline GxsRing *ring_of(u32 r) { return r == RING_KEEP ? &g_keep : &g_rsx.ring[r]; }
static inline u32 ring_ea(u32 r, u32 at) { return g_boot.mem[r] + at; }
/* What lies there is still the same as when the ring had this number there */
u32 ring_round(u32 r, u32 at);
/* As ps3_ring_get, _grow and _used in ps3_rsx.cpp */
u32 ring_get(u32 r, u32 bytes);
int ring_grow(u32 r, u32 from, u32 bytes);
void ring_used(u32 r, u32 from, u32 bytes);

/* ---- numbers ---- */

static inline u32 bits(float f) { return spu_extract((W)spu_promote(f, 0), 0); }
static inline float number(u32 b) { return spu_extract((F)spu_promote(b, 0), 0); }
/* The SPE cuts off what has no room, the PPU rounds: these give what the PPU gets */
static inline float times(float a, float b) { return (float)((double)a * (double)b); }

/* For keys: 128 bits, good enough that nobody looks at what they were made of again */
static inline W mix(W h, W w)
{
    const W k = spu_splats(0x9E3779B1u);
    W a, b;
    h = spu_xor(h, w);
    a = spu_add((W)spu_add(spu_mulh((vec_short8)h, (vec_short8)k), spu_mulh((vec_short8)k, (vec_short8)h)), spu_mulo((vec_ushort8)h, (vec_ushort8)k));
    b = spu_rlqwbyte(h, 4);
    return spu_add(spu_rl(a, 13), b);
}
static inline W mix_first(u32 what)
{
    const W start = { 0x243F6A88, 0x85A308D3, 0x13198A2E, 0x03707344 };
    return spu_xor(start, spu_splats(what));
}
/* The last step. A key without any bit is not one */
static inline W mix_last(W h)
{
    const W one = { 0, 0, 0, 1 };
    h = mix(mix(h, spu_splats(0u)), spu_splats(0x5BD1E995u));
    return spu_or(h, one);
}
/* For much data: one step for 16 bytes each */
typedef struct { W a, b; } Sum;
static inline void sum(Sum *s, W w)
{
    s->a = spu_add(spu_rl(s->a, 7), w);
    s->b = spu_add(s->b, s->a);
}
static inline W sum_last(const Sum *s, u32 bytes) { return mix(mix(mix(mix_first(bytes), s->a), s->b), spu_splats(bytes)); }
static inline int same(W a, W b) { return spu_extract(spu_gather(spu_cmpeq(a, b)), 0) == 15; }

/* Bytes in RAM */
void sum_ram(Sum *s, u32 at, u32 bytes);
static inline u32 ram_ea(u32 at) { return (at < g_boot.ramStart2 ? g_boot.ram : g_boot.ram2) + at; }

/* ---- space for things that are over soon ---- */

enum { ROOM_BYTES = 32768 };
extern u8 g_room[ROOM_BYTES];
extern u32 g_roomTags; /* something in there is still on its way out */
static inline u8 *room(void)
{
    if (g_roomTags)
    {
        dma_wait(g_roomTags);
        g_roomTags = 0;
    }
    return g_room;
}

#endif
