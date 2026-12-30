// HarissaCube PS3 Port - what the graphics front end on an SPE uses of the drawing on the RSX (ps3_gx_share.inl is a part of ps3_gx.cpp)
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_GX_SHARE_H
#define PS3_GX_SHARE_H

#include "../../core/common/cx_types.h"
#include "spu/gxs_shared.h"

/* The tables in which the SPE finds what this code has made, and the memory for its display lists. 0 = ok */
int  ps3_gx_share_start(GxsBoot *b);
void ps3_gx_share_stop(void);
/* The PPU gets its turn: what the SPE has changed meanwhile */
void ps3_gx_share_enter(const GxsRsx *r);
/* Before and after a command of the SPE: what it wants to find in the tables the next time (GXS_WANT_*) */
void ps3_gx_share_want(u32 want);
void ps3_gx_share_fill(const GxsWork *w, u32 want);
/* The SPE gets its turn. Returns GXS_TOUCHED_*, without the registers */
u32  ps3_gx_share_leave(GxsRsx *r);

#endif
