// HarissaCube PS3 Port - RSX vertex programs, built at run time
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_GX_VP_H
#define PS3_GX_VP_H

#include "../../core/gx/cx_gx.h"

/*
 * The transform unit of the GX (position and normal matrices, lights, texture
 * coordinate generation) as RSX vertex microcode. The constants 0-203 are the
 * ones the core keeps in CxGxVsDraw::consts, the literals of the programs
 * follow behind them.
 *
 * The position leaves the program in GX clip space with x and y already mapped
 * to the whole EFB. z runs from -w at the near plane to 0 at the far plane: the
 * z scale and offset of the RSX viewport are those of the GX divided by 2^24 - 1.
 * The first clip plane cuts at the near plane, and the depth is limited to 0..1.
 */
enum
{
    VPC_LITERAL = CX_VS_CONSTS, VPC_LITERALS = 5,
    VPC_PASS = VPC_LITERAL + VPC_LITERALS, /* only for ps3_vp_pass */
    PS3_VP_CLIP = 1 << 6, /* in outputs: the first clip plane is written */
    PS3_VP_MAX_INSTRUCTIONS = 512, PS3_VP_MAX_WORDS = PS3_VP_MAX_INSTRUCTIONS * 4
};

struct Ps3VpProgram
{
    u32 *code;          /* supplied by the caller, PS3_VP_MAX_WORDS long */
    u32 instructions, registers;
    u32 inputs;         /* one bit per RSX attribute that is read */
    u32 outputs;        /* the value for VP_RESULT_EN */
    u32 lights;         /* 8, or how many of the lights 0-7 still fit into the program */
};

/* The RSX attribute that holds element e of a vertex (elements in the order of CxGxVsDraw::vertices) */
u32 ps3_vp_attribute(u32 element);

/* texcoords and colours: what the fragment program reads, one bit each. 0 = ok */
int ps3_vp_gx(const CxGxVsKey *key, u32 texcoords, u32 colours, Ps3VpProgram *out);

/*
 * For vertices the CPU has transformed (CxGxVertex): position in attribute 0, depth in 1, colours in 3 and 4, texture coordinates in
 * 8-15. The constant VPC_PASS leads back from the depth to z: z = depth * x + w * y, or z = pos.z - w when it is 0, 0, 1
 */
int ps3_vp_pass(u32 texcoords, u32 colours, Ps3VpProgram *out);

/* For flat quads: position in attribute 0, colour in 3, texture coordinate in 8 */
int ps3_vp_flat(Ps3VpProgram *out);

/* The constants VPC_LITERAL and up */
const float *ps3_vp_literals(void);

#endif
