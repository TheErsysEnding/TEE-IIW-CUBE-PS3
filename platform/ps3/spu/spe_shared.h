// HarissaCube PS3 Port - what the PPU and the SPEs tell each other
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_SPE_SHARED_H
#define PS3_SPE_SHARED_H

#include <stdint.h>

#ifdef __SPU__
#define SPE_QUADWORD vec_uint4
#else
typedef struct { uint32_t w[4]; } __attribute__((aligned(16))) SPE_QUADWORD;
#endif

/*
 * One pool for everything: a job goes into a ring in main memory, and the next SPE that has nothing to do takes it. There are three
 * rings, one for every PPU thread that hands out work, so that no thread needs a lock; the first ring goes first. An SPE without
 * work waits for its reservation of the control line to get lost, which costs nothing on the bus.
 */
enum { SPE_WORKERS = 6, SPE_RINGS = 3, SPE_RING_JOBS = 64 };

typedef struct __attribute__((aligned(128))) SpeControl
{
    volatile uint32_t wr[SPE_RINGS]; /* by the PPU: jobs put into the ring so far */
    volatile uint32_t rd[SPE_RINGS]; /* by the SPEs: jobs taken so far */
    volatile uint32_t quit;
    uint32_t pad[31 - 2 * SPE_RINGS];
} SpeControl;

enum
{
    SPE_JOB_FREE,  /* the SPE has read the job, its place can be used again */
    SPE_JOB_PING,  /* waits until arg[0] jobs were taken from the first ring, then writes its number to the byte at ea[0] + number */
    SPE_JOB_RGB24, /* rows of a picture: ea[0] RGB, 3 bytes a pixel -> ea[1] XRGB; arg: width, first row, rows, bytes a row */
    SPE_JOB_AX,    /* a command list of the AX microcode, see spe_ax.c */
    SPE_JOB_AES,   /* a piece of an encrypted disc, see spe_aes.c */
    SPE_JOB_TEX,   /* rows of a texture, see spe_tex.c */
    SPE_JOB_VTX,   /* vertices out of the command stream, see spe_vtx.c */
    SPE_JOB_THP,   /* a picture of a film, see spe_thp.c */
    SPE_JOB_COPY,  /* pieces of memory in whole quadwords, see spe_thp.c */
    SPE_JOB_KINDS = 16
};

typedef struct __attribute__((aligned(128))) SpeJob
{
    volatile uint32_t kind;
    uint32_t doneValue; /* goes to the u32 at doneEa when everything that the job wrote can be seen */
    uint64_t doneEa;
    uint64_t ea[8];
    uint32_t arg[12];
} SpeJob;

/* What to do with a vertex of the command stream, one step for every attribute */
enum { SPE_VTX_NUMBERS, SPE_VTX_COLOUR, SPE_VTX_MATRIX };
typedef struct SpeVertexStep
{
    uint8_t what;
    uint8_t type;       /* 1: it is in the stream, 2 and 3: there is a number of 8 or 16 bits for an array */
    uint8_t format, count;
    uint8_t array, out; /* out: the first word of it in the vertex for the RSX */
    uint16_t at;        /* the first byte of it in the vertex of the stream */
} SpeVertexStep;
typedef struct __attribute__((aligned(128))) SpeVertexPlan
{
    uint32_t steps, bytes;  /* bytes: of a vertex in the stream */
    uint32_t stride, unused; /* of one for the RSX, in quadwords */
    SpeVertexStep step[24];
    uint32_t base[12], apart[12]; /* of the arrays: where they start in RAM, bytes from one to the next */
    SPE_QUADWORD first[16]; /* what the quadwords are that no step writes */
} SpeVertexPlan;

/* One for every SPE, only for the statistics. Ticks of the time base */
typedef struct __attribute__((aligned(128))) SpeStats
{
    volatile uint32_t jobs[SPE_JOB_KINDS];
    volatile uint32_t ticks[SPE_JOB_KINDS];
} SpeStats;

/* All of it in one piece: the start code of an SPE program hands over three numbers, not more */
typedef struct SpePool
{
    SpeControl control;
    SpeJob ring[SPE_RINGS][SPE_RING_JOBS];
    SpeStats stats[SPE_WORKERS];
} SpePool;

#endif
