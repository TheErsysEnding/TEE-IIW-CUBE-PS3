// HarissaCube PS3 Port - GX pixel pipeline as RSX fragment programs
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_GX_FP_H
#define PS3_GX_FP_H

#include "../../core/gx/cx_gx.h"

/*
 * The RSX has no constant registers for fragment programs: a constant sits in the program, right behind the instruction that
 * uses it. A generated program therefore comes with a list of places to fill in before it is used. These are the values:
 */
enum
{
    FPC_REG = 0,      /* 16: TEV registers, whole numbers */
    FPC_REG8 = 16,    /* 16: the same & 255 */
    FPC_REGF = 32,    /* 16: FPC_REG8 as blend factor 0..256 */
    FPC_KONST = 48,   /* 16: constant colours 0..255 */
    FPC_KONSTF = 64,  /* 16: the same as blend factor 0..256 */
    FPC_AREF = 80,    /* 2: alpha compare */
    FPC_FOG = 82,     /* 4: a, b, 1 / 2^shift, c */
    FPC_FOGCOL = 86,  /* 3: 0..255 */
    FPC_DSTA = 89,    /* constant alpha 0..255 */
    FPC_ZBIAS = 90,
    FPC_ZSLOPE = 91,  /* 3: dz/dx, dz/dy, z at the position 0, 0 */
    FPC_IND = 94,     /* 24: 3 indirect matrices: s row, factor of the dynamic matrices; t row, shift to the left */
    FPC_SU = 118,     /* 16: texture coordinate scale in texels */
    FPC_MAP = 134,    /* 16: 1 / texture size */
    FPC_STAGE = 150,  /* 32: scale / size for every TEV stage */
    FPC_ISTAGE = 182, /* 8: scale / size / shift for every indirect stage */
    FPC_COPY = 190,   /* 8: weights of the three lines, gamma; first line, last line, height of a line, 0 */
    FPC_COUNT = 198
};

struct Ps3FpPatch
{
    u16 word;
    s16 dyn;
    float mul, add; /* value = dyn * mul + add */
};

struct Ps3FpProgram
{
    u32 *code; /* in the RSX's own byte order; places to fill in are 0 */
    Ps3FpPatch *patch;
    u32 words, patches;
    u32 instructions, registers;
    u32 control;   /* value of FP_CONTROL */
    u32 texcoords; /* one bit for each texture coordinate that is read */
    u32 textures;  /* one bit for each texture unit that is read */
    u32 colours;   /* one bit for each of the two vertex colours that is read */
};

/* What the pixel program needs to know beyond the state in CxGxPipe::psHash */
struct Ps3FpKey
{
    u32 proj; /* one bit for each texture coordinate whose q may differ from 1 */
    u32 unit; /* one bit for each TEV stage (bits 16-19: indirect stage) whose scale / size is exactly 1 */
};

enum { PS3_FP_MAX_WORDS = 8192, PS3_FP_MAX_PATCH = 1024 };

/* out->code and out->patch must have room for the two limits above. Returns 0 when the program was made. */
int ps3_fp_tev(const CxGxPipe *p, const Ps3FpKey *key, Ps3FpProgram *out);

/* Programs that turn a piece of the EFB into a texture; the arguments are those of cx_gx_copy_ps_source */
int ps3_fp_copy(u32 format, int intensity, int depth, int filter, int half, int gamma, Ps3FpProgram *out);

/* Texture (unit 0) times colour 0; with opaque, alpha is 1 */
int ps3_fp_blit(int opaque, Ps3FpProgram *out);

/*
 * size: width and height of what is really bound to each of the 8 texture units (a copy of the EFB may differ from the
 * texture the game describes), or NULL for the sizes in p->tex
 */
void ps3_fp_unit_scale(const CxGxPipe *p, const u16 (*size)[2], Ps3FpKey *key);
void ps3_fp_constants(const CxGxPipe *p, const u16 (*size)[2], float *dyn);

/* Fills the constants into the program and copies it to where the RSX reads it */
void ps3_fp_write(Ps3FpProgram *f, const float *dyn, u32 *dst);

#endif
