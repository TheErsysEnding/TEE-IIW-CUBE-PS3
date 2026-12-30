// HarissaCube PS3 Port - Big draws: the SPEs take their vertices apart
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "../../core/gx/cx_gx.h"
#include "spu/spe_shared.h"

struct CxSystem;

/*
 * Hands n vertices of the command stream to the SPEs. They write them to out, in the memory of the RSX's vertices; until
 * ps3_spe_sync(SPE_RING_DRAW) neither the stream nor the arrays of the game may change. 0: too few to be worth it, nothing happened.
 * serial tells one loader from the other
 */
int ps3_vtx_load(CxSystem *s, const CxGxLoader *l, u32 serial, const u8 *data, u32 n, u32 *out);
void ps3_vtx_forget(void); /* another game: the same serial may mean something else */

/* What an SPE needs to know about these vertices. cp: the registers of the command processor */
void ps3_vtx_plan(SpeVertexPlan *p, const CxGxLoader *l, const u32 *cp);
