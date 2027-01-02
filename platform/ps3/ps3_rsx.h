// HarissaCube PS3 Port - RSX: command buffer, memory, fences and flat drawing
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_RSX_H
#define PS3_RSX_H

#include "../../core/common/cx_types.h"

#include <rsx/gcm_sys.h>
#include <rsx/nv40.h>

/* ---- commands ---- */

extern gcmContextData *g_rsx;
extern u32 g_rsxReg[0x800]; /* what the registers of the 3D unit hold, by method / 4 */
extern u32 g_rsxDead;       /* not 0 once the RSX has stopped answering */
extern u32 g_rsxSlept;      /* so many microseconds this code has slept until the RSX was ready */
extern u32 g_rsxFlip;       /* the fence behind the last change of the picture, with g_rsxKick */

void ps3_rsx_wrap(u32 words);
/* If set they take the place of what the library does with its command buffer: the commands go somewhere else (ps3_gxs.cpp) */
extern void (*g_rsxWrap)(u32 words);
extern void (*g_rsxKick)(void);
/* Somebody else has written commands: nothing is known about the registers any more */
void ps3_rsx_forget(void);
/* Lets the RSX read up to here. It waits for the SPEs first: what they are writing is used by these commands */
void ps3_rsx_kick(void);

static inline u32 rsx_head(u32 method, u32 count) { return (count << 18) | method; }
static inline u32 rsx_head_same(u32 method, u32 count) { return 0x40000000u | (count << 18) | method; }

/* Room for that many words. Write them, then hand the end of what was written to rsx_end */
static inline u32 *rsx_begin(u32 words)
{
    gcmContextData *c = g_rsx;
    if (c->current + words > c->end) ps3_rsx_wrap(words);
    return c->current;
}
static inline void rsx_end(u32 *p) { g_rsx->current = p; }

static inline void rsx_put(u32 method, u32 value)
{
    u32 *p = rsx_begin(2);
    p[0] = rsx_head(method, 1);
    p[1] = value;
    rsx_end(p + 2);
    g_rsxReg[method >> 2] = value;
}
/* Only when it changes something */
static inline void rsx_set(u32 method, u32 value)
{
    if (g_rsxReg[method >> 2] != value) rsx_put(method, value);
}

static inline u32 rsx_float(float f)
{
    union { float f; u32 u; } v;
    v.f = f;
    return v.u;
}

/* ---- fences: the RSX writes their number once everything before them has been drawn ---- */

extern u32 g_rsxSeq; /* the last one in the command buffer */

void ps3_rsx_fence(void);
u32 *ps3_rsx_fence_words(u32 *p);        /* writes the next one to this place: 4 words. Returns the place behind them */
volatile u32 *ps3_rsx_label(void);       /* where the RSX writes the number */
int  ps3_rsx_passed(u32 seq);
void ps3_rsx_wait(u32 seq); /* puts the fence into the command buffer first if that has not happened yet */
void ps3_rsx_finish(void);

/* ---- rings for data that is used once ---- */

enum { RSX_RING_SEGS = 16 };
struct RsxRing
{
    u8 *mem;                   /* where the PPU writes */
    u32 offset, location;      /* where the RSX reads */
    u32 size, segBytes;
    u32 pos, seg;              /* the next free byte, the piece it lies in */
    u32 fence[RSX_RING_SEGS];  /* the piece is free again after this fence */
    u32 round[RSX_RING_SEGS];  /* how often the ring has come to it */
};

extern RsxRing g_rsxVertices; /* main memory: vertices */
extern RsxRing g_rsxIndices;  /* main memory: indices */
extern RsxRing g_rsxPrograms; /* video memory: fragment programs */

/* A place for bytes (at most a quarter of the ring); align is a power of two. Returns the position */
u32  ps3_ring_get(RsxRing *r, u32 bytes, u32 align);
/* Makes the place that begins at from and is the last one given out larger. 0 = no room up to the end of the ring */
int  ps3_ring_grow(RsxRing *r, u32 from, u32 bytes);
/* What the ring holds there is read by the drawing up to the next fence */
void ps3_ring_used(RsxRing *r, u32 from, u32 bytes);

/* ---- video memory ---- */

extern u8 *g_vram; /* offset 0 */

/* Returns the number of the block, 0 when there is no room. The offset is a multiple of 128 */
u32  ps3_vram_alloc(u32 bytes, u32 *offset);
/* Gives the block back as soon as the RSX has done everything that is in the command buffer now */
void ps3_vram_retire(u32 block);
/* Takes back what the RSX no longer reads; with wait, everything retired so far. Returns the bytes gained */
u32  ps3_vram_collect(int wait);
u32  ps3_vram_free_bytes(void);

/* ---- drawing ---- */

struct RsxSurface
{
    u32 colour, pitch;  /* offset in video memory; A8R8G8B8 */
    u32 depth, zPitch;  /* Z24S8, or RSX_NO_DEPTH */
    u32 width, height;
};
enum { RSX_NO_DEPTH = 0xFFFFFFFFu };

/* A texture as the registers of a texture unit want it */
struct RsxTexture
{
    u32 offset, format, remap, size, pitch;
};
enum
{
    RSX_TEX_ARGB8 = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN,
    RSX_REMAP_PLAIN = 0xAAE4 /* A, R, G and B as they are */
};
void ps3_rsx_texture(RsxTexture *t, u32 offset, u32 format, u32 remap, u32 width, u32 height, u32 pitch, u32 levels);
void ps3_rsx_bind(u32 unit, const RsxTexture *t, u32 wrap, u32 control, u32 filter);

void ps3_rsx_target(const RsxSurface *s);
void ps3_rsx_viewport_z(float scale, float offset);
void ps3_rsx_scissor(u32 x, u32 y, u32 w, u32 h);
void ps3_rsx_idle(void); /* later commands wait for the drawing before them and read textures anew */
void ps3_rsx_textures_changed(void); /* the PPU has written textures: the RSX reads them anew */

enum { RSX_CLEAR_Z = 1, RSX_CLEAR_COLOUR = 0xF0, RSX_CLEAR_RGB = 0x70, RSX_CLEAR_A = 0x80 };
/* A rectangle of the target; sets the scissor */
void ps3_rsx_clear(u32 x, u32 y, u32 w, u32 h, u32 argb, u32 z, u32 what);

/* Vertex programs share 512 instructions. where: the place of the program, or -1 to have it loaded */
enum { RSX_VP_FLAT = 508 };
void ps3_rsx_vp_load(u32 where, const u32 *code, u32 instructions);
void ps3_rsx_vp_use(u32 where, u32 inputs, u32 outputs);
void ps3_rsx_fp_use(u32 offset, u32 control, u32 texcoords, u32 projected);

/* Another program was written to this place */
void ps3_rsx_fp_new(u32 offset);
void ps3_rsx_consts(u32 first, const float *v, u32 count); /* vectors */
void ps3_rsx_attribute(u32 index, u32 components, u32 stride, u32 offset, u32 where = GCM_LOCATION_CELL); /* floats; 0 components = off */
/* Triangles, 16 bits per index, from the index number first on; the offset is a multiple of 128 */
void ps3_rsx_draw_indexed(u32 offset, u32 count, u32 where = GCM_LOCATION_CELL, u32 first = 0);
void ps3_rsx_draw_arrays(u32 count);              /* triangles, vertices from 0 on */

/*
 * Flat drawing on the current target. begin sets all states (z off, no culling);
 * coordinates are pixels of the target, texture coordinates 0..1, colours ARGB.
 */
enum { RSX_FLAT_OPAQUE = 0, RSX_FLAT_BLEND = 1, RSX_FLAT_COPY = 2 /* alpha as well */, RSX_FLAT_OVER = 3 /* as BLEND, for colours that have been multiplied by their alpha */ };
void ps3_rsx_flat_begin(const RsxTexture *t, int smooth, int mode);
void ps3_rsx_flat_quad(float x, float y, float w, float h, float u0, float v0, float u1, float v1, u32 colour);
void ps3_rsx_flat_end(void);
/* Rectangles that are drawn more than once: what was collected goes to this place in video memory instead of being drawn. Returns how many there are */
enum { RSX_FLAT_QUAD_BYTES = 128 };
u32  ps3_rsx_flat_keep(u32 offset);
/* They are drawn with the states of ps3_rsx_flat_begin(), on a target of the same size */
void ps3_rsx_flat_kept(u32 offset, u32 quads, u32 where = GCM_LOCATION_RSX);
/* The same with a fragment program of the caller */
void ps3_rsx_flat_states(void);
void ps3_rsx_flat_program(u32 *inputs, u32 *outputs); /* what the one at RSX_VP_FLAT reads and writes */

/* ---- start and picture output ---- */

struct Ps3Screen { u32 width, height; int wide; }; /* wide: a 16:9 TV */
extern Ps3Screen g_rsxScreen;

int  ps3_rsx_init(void);
void ps3_rsx_shutdown(void);
/* The buffer that is shown next becomes the target */
void ps3_rsx_begin_picture(void);
void ps3_rsx_end_picture(void);

/* The changes of the screen. All times are in us by the time base of the processor */
u64  ps3_rsx_blank(void);    /* the last vertical blank: its number in the upper 16 bits, its time in the others. 0: none yet */
int  ps3_rsx_flipping(void); /* the last picture cannot be seen yet */
u64  ps3_rsx_ready(void);    /* when the last picture was ready: the RSX had come to the change of the screen. 0: not yet */
int  ps3_rsx_errors(u32 *last); /* how often the RSX has complained */

#endif
