// HarissaCube PS3 Port - the graphics front end on an SPE: drawing
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_SPU_GXS_DRAW_H
#define PS3_SPU_GXS_DRAW_H

#include "gxs.h"

/* ---- for the parser ---- */

/* op: as in the command; n vertices of so many bytes, 0 = data: they are somewhere else. 0: that is something for the PPU, g_want says what is new */
int draw(u32 op, u32 n, u32 bytes, const u8 *data);
/*
 * In a display list: the draws that begin at p follow each other, have bytes are here, left more behind them, at: the place in RAM.
 * Returns how many bytes of it are done, and counts these commands; 0: the first one is something for the PPU
 */
u32 draw_run(const u8 *p, u32 have, u32 left, u32 at, u32 bytes);
enum { RUN_BYTES = 12 * 1024 }; /* it wants to see so many, if there are */
/* These registers of the transform unit get new values */
void draw_xf(u32 at, u32 words);
/* The PPU had its turn. what: GXS_TOUCHED_* */
void draw_forget(u32 what);
/* All registers of the GX may have other values */
void draw_loaded(void);
void draw_begin(void);

/* ---- textures ---- */

typedef struct
{
    u32 offset, format, wrap, control, remap, filter, size, pitch; /* for the registers */
    u32 w, h;
    float x, y;                   /* 1 / w, 1 / h */
} Unit;
extern Unit g_unit[8];
/* Finds out what the unit has to read. 0: only the PPU knows that, or it has something to do for it */
int tex_unit(u32 m);
void tex_bind(u32 m);
/* The PPU has drawn with these units, one bit for each: now is the time to remember what was in RAM */
void tex_learn(u32 units);
/* The PPU had its turn */
void tex_forget(void);
void tex_begin(void);

/* Blocks for so many pixels */
u32 tex_blocks_w(u32 format, u32 w);
u32 tex_blocks_h(u32 format, u32 h);
float one_by(u32 n);              /* 1 / n, rounded */

/* ---- copies of the EFB ---- */

extern GxsCopy g_copy[GXS_COPIES];
void copies_look(void);           /* the table may be another one */
void copy_store(GxsCopy *c);
void copy_gone(GxsCopy *c);       /* the program has written something else there */
void copy_park(GxsCopy *c);
void copy_new(GxsCopy *c);
void ram_mark(u32 at, u32 bytes, u32 *mark);
/* v: what comes into the register for it. 0: the PPU has to do it */
int copy(u32 v);

/* ---- pixels ---- */

typedef struct
{
    W key;                        /* what the program is made of, without what comes from the vertices and the sizes of the textures */
    u32 textures;                 /* one bit for each unit that is read */
    u32 stages, indirect, bump;
    u32 indRef, indShift;
    u32 dstAlphaOn, format;
    u32 ppu;                      /* something is on that only the PPU can do */
    u16 order[16];                /* texture unit, coordinate, on; for each stage */
} Pixel;
extern Pixel g_pixel;
extern float g_value[200];        /* what goes into the programs, FPC_* in ps3_gx_fp.h */
void pixel_key(void);
void pixel_values(void);
u32 pixel_scale(void);            /* Ps3FpKey::unit */
void pixel_raster(void);

/* ---- programs ---- */

typedef struct
{
    u32 at, inputs, outputs, bad;
} VertexProgram;
extern GxsFp *g_fp;               /* the one that is in use */
extern VertexProgram g_vp;
/* 0: it is not in the table (g_want) */
int fp_find(u32 proj, u32 unit);
/* With its values, to where the RSX reads it. 0: that is something for the PPU */
int fp_use(u32 proj);
void fp_drawn(void);
int fp_copy(u32 kind);            /* as fp_find(), the program for copies of this kind: the key in copy_fp() */
int vp_find(W key);
void vp_use(void);
void vp_flat(void);               /* the one that takes everything as it is */
void vp_forget(void);
void prog_empty(void);            /* the tables are new */

/* ---- vertices ---- */

typedef struct
{
    u32 inputs;                   /* CX_VS_* */
    u32 stride;                   /* quadwords */
    u32 bytes;                    /* in the commands */
    u32 indexed;                  /* one bit for each array */
    u32 position, positionType;   /* where the number of the position is, 0: there is none, else 1 + the place; 2: one byte, 3: two */
    u32 bad;                      /* a format that does not exist */
} Form;
extern Form g_form;
extern W g_decode[28];            /* the constants that belong to it */
void form_set(u32 vat, u32 bytes);
/* The registers of the arrays are different */
void form_arrays(void);
W form_key(u32 vat);
/* How many of the vertices do not count, because the number of their position is the largest one? */
u32 form_skips(const u8 *data, u32 n);

/* Vertices and indices go to these places */
void out_begin(u32 vertices, u32 indices);
/* Where the arrays are read, from now on; 0: nobody wants to know */
typedef struct { u32 low[12], high[12]; } Used;
void out_used(Used *u);
void out_vertices(const u8 *data, u32 n);
/* The same, but those that do not count are left out */
void out_counting(const u8 *data, u32 n);
/* count: indices_of(), not 0. base: the number of the first vertex */
void out_indices(u32 prim, u32 count, u32 base);
/* Afterwards nothing is read any more of where the vertices came from */
void out_settle(void);
void out_end(void);

/* n < 65536 */
static inline u32 indices_of(u32 prim, u32 n)
{
    if (prim < 2) return (n >> 2) * 6;
    if (prim == 2) return (n * 0xAAABu >> 17) * 3;
    return n < 3 ? 0 : (n - 2) * 3;
}

#endif
