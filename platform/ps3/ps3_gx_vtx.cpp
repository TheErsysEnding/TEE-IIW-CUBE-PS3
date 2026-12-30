// HarissaCube PS3 Port - Big draws: the SPEs take their vertices apart
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_gx_vtx.h"
#include "ps3_spe.h"

#include <string.h>

#include "../../core/common/cx_mem.h"
#include "../../core/hw/cx_hw.h"

void ps3_vtx_plan(SpeVertexPlan *p, const CxGxLoader *l, const u32 *cp)
{
    u32 i, at = 0;
    memset(p, 0, sizeof(*p));
    p->stride = l->stride / 4;
    for (i = 0; i < l->n; i++)
    {
        const CxGxLoadOp *op = &l->op[i];
        SpeVertexStep *step = &p->step[p->steps];
        step->what = op->kind == CX_LOAD_MTXIDX ? SPE_VTX_MATRIX : op->kind == CX_LOAD_COL ? SPE_VTX_COLOUR : SPE_VTX_NUMBERS;
        step->type = op->type;
        step->format = op->fmt;
        step->count = op->count;
        step->array = op->array;
        step->out = op->out;
        step->at = (u16)at;
        if (op->kind == CX_LOAD_MTXIDX) at++;
        else if (op->type == 1) at += op->size;
        else at += (op->type - 1u) * (op->size == 0xFFFF ? 3 : 1); /* a normal with its tangents can have three numbers, the first one counts */
        if (op->out != 0xFF) p->steps++;
    }
    p->bytes = at;
    for (i = 0; i < 12; i++)
    {
        p->base[i] = cp[0xA0 + i];
        p->apart[i] = cp[0xB0 + i];
    }
    memcpy(p->first, l->init, sizeof(l->init));
}

static int s_same; /* the last plan is still right for the same serial and the same arrays */

void ps3_vtx_forget(void) { s_same = 0; }

/* A job costs the PPU 0.6 to 2 us, a vertex in the stream 30 ns, one that has to be fetched from the arrays 100 ns and more */
static int worth_it(const CxGxLoader *l, u32 n)
{
    enum { FEW = 64, FEW_INDEXED = 24 };
    u32 i;
    if (n >= FEW) return 1;
    if (n < FEW_INDEXED) return 0;
    for (i = 0; i < l->n; i++)
        if (l->op[i].kind != CX_LOAD_MTXIDX && l->op[i].type != 1) return 1;
    return 0;
}

int ps3_vtx_load(CxSystem *s, const CxGxLoader *l, u32 serial, const u8 *data, u32 n, u32 *out)
{
    enum { PIECE = 512, PLACES = 64 };
    static SpeVertexPlan plans[PLACES];
    static u32 at, lastSerial, lastArrays;
    const SpeVertexPlan *p;
    u32 i;
    if (!worth_it(l, n) || !ps3_spe_count()) return 0;
    if (!s_same || serial != lastSerial || s->gpu.cpGen != lastArrays)
    {
        at = (at + 1) % PLACES;
        if (!at) ps3_spe_sync(SPE_RING_DRAW); /* the ones before may be read until then */
        ps3_vtx_plan(&plans[at], l, s->gpu.cpRegs);
        lastSerial = serial;
        lastArrays = s->gpu.cpGen;
        s_same = 1;
    }
    p = &plans[at];
    for (i = 0; i < n; i += PIECE)
    {
        SpeJob *job = ps3_spe_job(SPE_RING_DRAW, SPE_JOB_VTX);
        job->ea[0] = cx_window_twin(data + i * p->bytes);
        job->ea[1] = (u64)(uintptr_t)(out + i * l->stride);
        job->ea[2] = (u64)(uintptr_t)p;
        job->ea[3] = cx_window_twin(s->bus.ram);
        job->ea[4] = cx_window_twin(s->bus.ram + CX_MEM2_BASE) - CX_MEM2_BASE;
        job->arg[0] = n - i < PIECE ? n - i : (u32)PIECE;
        job->arg[1] = g_cxRamMask;
        job->arg[2] = CX_RAM_SIZE;
        job->arg[3] = CX_MEM2_BASE;
        job->arg[4] = g_cxWii ? CX_MEM2_BASE + CX_MEM2_SIZE : 0;
        ps3_spe_go_late(SPE_RING_DRAW);
    }
    return 1;
}
