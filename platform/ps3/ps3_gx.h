// HarissaCube PS3 Port - GX drawing on the RSX
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_GX_H
#define PS3_GX_H

#include "../../core/gx/cx_gx.h"

struct CxSystem;

/* Once, after ps3_rsx_init. 0 = ok */
int ps3_gx_init(void);

/* For every game: forgets all textures and copies, gives s the backend (s->gxBackend, s->softGpu) */
void ps3_gx_start(CxSystem *s);
void ps3_gx_stop(void);

/* The system whose commands are drawn from now on. A thread that draws has one of its own (ps3_draw.h), that is apart = 1 */
void ps3_gx_system(CxSystem *s, int apart);

/* With 0 the core transforms the vertices on the PPU, with 1 the RSX does it */
extern int g_ps3GxVertexPrograms;

/* Draws what still waits. Has to come before anything else uses the RSX */
void ps3_gx_flush(void);
/* Somebody else has written commands for the RSX: what was set before does not count any more. what: 1 registers, 2 vertex constants as well, 4 vertex programs */
void ps3_gx_forget(u32 what);

/*
 * What the video interface shows: viW x viH from the address xfb in RAM on. The pictures of the games never get there, they stay
 * in video memory. ps3_gx_picture returns a number that changes with every new picture for this address; 0 = there is none, or
 * the program has written something of its own there since: the picture has to come from RAM.
 */
u32 ps3_gx_picture(u32 xfb, u32 viW, u32 viH);

/* Draws it into the rectangle x, y, w, h of the current target. Returns the number of copies it consists of */
struct Ps3GxView
{
    u32 xfb, viW, viH;
    float x, y, w, h;
    int smooth;
};
int ps3_gx_show(const Ps3GxView *v);

/*
 * What the CPU of the game reads out of the EFB, for cx_bus_map_efb(): the depth or the colour of a pixel, out of one of the last pictures, but from the
 * same moment of it. Without room for the results, which the RSX writes, everything is far away and black.
 */
enum { PS3_GX_PEEK_BYTES = 1024 };
void ps3_gx_peek_room(u32 *mem, u32 offset);
u32  ps3_gx_peek(void *sys, u32 addr, int size);
/* For the thread that draws: at which moments the game does it (GxsRsx::tokens), and one of them has come */
void ps3_gx_peek_tokens(u32 *tokens);
void ps3_gx_peek_token(u32 token);

/* For the picture tests: waits for the RSX and reads the EFB back, 640 x 528, ARGB and 24 bits of depth. Slow */
void ps3_gx_read_efb(u32 *argb, u32 *depth);

struct Ps3GxStats
{
    u32 draws, batches, vertices, indices;
    u32 textures, uploads, copies, xfbCopies, clears;
    u32 pieces, spread; /* for the SPEs: pieces of textures, vertices */
    u32 fragmentPrograms, vertexPrograms, vertexLoads, patched;
    u32 alphaPasses;    /* batches that were drawn twice because of a constant alpha */
    u32 parts;          /* copies that were put into a bigger texture */
    u32 kept, replayed; /* display lists: put into video memory, drawn from there */
    u32 failed, evicted;
};
extern Ps3GxStats g_ps3GxStats;

#endif
