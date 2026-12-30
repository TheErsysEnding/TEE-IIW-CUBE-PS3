// HarissaCube PS3 Port - what the PPU and the SPE that reads the graphics commands have in common
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_SPU_GXS_SHARED_H
#define PS3_SPU_GXS_SHARED_H

#include <stdint.h>

/*
 * One SPE takes the place of cx_gpu_draw_run(): it reads the queue of the main thread, keeps the registers of the GX and writes the commands
 * of the RSX. What it cannot do it leaves to the code on the PPU: it hands over everything that is needed, asks, and waits for the answer.
 * Only one of the two works at a time, so everything in here has one writer at any time.
 *
 * All of it is made of whole u32. A table on the PC, where the program runs in a model of an SPE, turns every one of them around.
 */

enum
{
    GXS_STAGE_BYTES = 256 * 1024, /* a command in pieces is put together there; grows when that is not enough */
    GXS_RING_BYTES = 1024 * 1024, /* RSX commands of the SPE: so much is mapped, ... */
    GXS_RING_END = GXS_RING_BYTES - 16 * 1024, /* ... and here they begin again from the start */
    GXS_RINGS = 3,                /* vertices, indices, fragment programs: the ones of ps3_rsx.cpp, used by both */
    GXS_RING_SEGS = 16,
    GXS_FPS = 2048, GXS_VPS = 512, GXS_TEXS = 4096, GXS_WAYS = 4, /* places in the tables; so many of them form a set */
    GXS_RUNS = 8192,
    GXS_DATA_BYTES = 1024 * 1024, /* what belongs to the programs: when it is full all tables start over */
    GXS_COPIES = 64,              /* as COPIES in ps3_gx.cpp */
    GXS_PICTURES = 6,             /* as XFBS there */
    GXS_EVENT_PORT = 8            /* where the SPE rings */
};

/* Written by the PPU, on a line of its own: the SPE sleeps until something in it changes */
typedef struct
{
    uint32_t wr;     /* as CxGpuParser::wr */
    uint32_t answer; /* GxsAsk::seq of the last question that is done */
    uint32_t quit;
    uint32_t pad[29];
} GxsDoor;

/* What the SPE wants of the PPU */
enum
{
    GXS_ASK_NONE,
    /* arg[6..8] of every question: ticks so far that the SPE had nothing to do, waited for the PPU, waited for the RSX; arg[9], arg[10]: how
     * often it looked at the door and at how far the RSX is; arg[13]: parts of GxsState */
    GXS_ASK_COMMAND, /* arg: where (GXS_AT_*), place, bytes, in a list, GXS_WANT_*, GXS_WHY_*: one GX command for the existing code. GxsState holds what was before it */
    GXS_ASK_SPECIAL, /* arg: the two numbers of a record that is no commands */
    GXS_ASK_STORE,   /* GxsState goes to where the main thread looks at it */
    GXS_ASK_LOAD,    /* and back */
    GXS_ASK_STAGE,   /* arg: bytes, what is there already has to stay */
    GXS_ASK_QUIT,
    GXS_ASK_KINDS
};
enum { GXS_AT_RAM, GXS_AT_STAGE };
/* Why a command goes to the PPU: only to count them. 0: it always does */
enum
{
    GXS_WHY_TEXTURE = 1,     /* one that is new */
    GXS_WHY_CONTENTS = 2,    /* the program has written another one there */
    GXS_WHY_PARTS = 4,       /* copies of the EFB lie in it */
    GXS_WHY_COPY = 8,        /* a copy that is new, or another one than the one before at this place */
    GXS_WHY_TMEM = 16,       /* the program has loaded it into the TMEM itself */
    GXS_WHY_FP = 32, GXS_WHY_VP = 64, /* a program that is new */
    GXS_WHY_PIXELS = 128,    /* a second pass for the alpha, or depths of the triangle before */
    GXS_WHY_LINES = 256, GXS_WHY_LONG = 512, GXS_WHY_MODE = 1024, GXS_WHY_FORMAT = 2048, GXS_WHY_NOT_LEARNT = 4096,
    GXS_WHYS = 13
};
/*
 * Records of the queue that are no commands. SYNC: the main thread wants to look at the registers. CALL: the PPU shows a picture, which may also happen
 * a little later, but in this order and before anything changes the picture. All other numbers are for the PPU as well.
 * TOKEN is never in the queue: the SPE asks this when it has come to one of GxsRsx::tokens
 */
enum { GXS_RECORD_CALL = 1, GXS_RECORD_SYNC = 0x47585300, GXS_RECORD_TOKEN = 0x47585301 };
typedef struct
{
    uint32_t seq, kind;
    uint32_t arg[14];
    uint32_t answer[16]; /* by the PPU */
} GxsAsk;

/* The registers of the GX. The first part goes with every question */
typedef struct
{
    uint32_t bpMask, pending;    /* pending: so many bytes of a command wait in the stage */
    uint32_t commands, primitives, vertices, lists, listBytes, retries, finishes, copies; /* how many more since the last time */
    uint32_t preloadCopies[8], preloadNext; /* cx_gx_preload_copies() */
    uint32_t pictures;           /* one of the counters too: copies to the screen */
    uint32_t misc[12];
    uint32_t bp[256];
    uint32_t tev[32];            /* registers r g b a, 4 times, then the constants */
    uint32_t cp[256];
    uint32_t xfHigh[96];         /* 0x1000 and up */
    uint32_t xf[0x680];
} GxsState;
enum { GXS_PRELOAD_COPIES = 8 };
enum { GXS_XF_LOW = 0x680, GXS_XF_HIGH = 0x1000, GXS_XF_HIGHS = 0x58 };

/* The place in one of the rings of ps3_rsx.cpp, see there */
typedef struct
{
    uint32_t offset, location, size, segBytes, pos, seg, pad[2];
    uint32_t fence[GXS_RING_SEGS], round[GXS_RING_SEGS];
} GxsRing;

/* A copy to the screen, as Xfb in ps3_gx.cpp */
typedef struct
{
    uint32_t addr, size;         /* where the game has put it; width << 16 | height, 0: there is no image */
    uint32_t offset, pitch;      /* its image in video memory: only made by the PPU */
    uint32_t stride, lines, made, picture;
    uint32_t mark[2], pad[2];
} GxsPicture;

/*
 * The commands for the RSX go into one ring of their own, whoever writes them. The RSX runs up to a jump that leads to itself (the mark)
 * and waits there. To let it go on, the next commands are written behind the mark, with a new mark at their end; then the old one becomes a
 * jump to the word behind it. A mark is always the last word of a quadword, so nothing ever shares a quadword with words that the RSX may
 * be reading already. PUT stays where it was, the RSX never comes to it.
 * The ring has 16 pieces. The fence of each is the first command of the next one: when it was passed the RSX has left the piece, and only then
 * it is entered again. The last piece is shorter than the others: the RSX asks for the words behind a jump too, up to a KB, and all it asks for
 * has to be mapped.
 */
typedef struct
{
    uint32_t seq;     /* the last fence that was put into the commands */
    uint32_t mark;    /* where the RSX waits, counted from the start of the ring. The next word is the first one that is free */
    uint32_t dead;
    uint32_t touched; /* GXS_TOUCHED_*, by the one who had it last: what the other one knew about these is worth nothing */
    /* the rest of this part is written by the PPU only, but both make copies to the screen */
    uint32_t modes;   /* GXS_MODE_* */
    uint32_t frame;   /* as State::frame in ps3_gx.cpp, by both */
    uint32_t stamp;   /* goes up when a texture may have become another one, by both */
    uint32_t copies;  /* goes up when there is something new in the table of the copies */
    uint32_t objects; /* goes up when all tables were emptied */
    uint32_t quickFull, quickFormats, inval; /* g_cxTexQuickFull, g_cxTexQuickFmt, g_cxTexInvalGen */
    uint32_t texs;    /* goes up when the PPU has changed something in the table of the textures */
    uint32_t marks;   /* goes up when the SPE has changed the table of the copies: format 255 when one is gone, or what is new when it was made again */
    uint32_t made;    /* as State::made, by both */
    uint32_t pictures; /* as State::pictures, by both */
    uint32_t flip;    /* the fence behind the last change of the picture on the screen: when the RSX has passed it, that is done */
    uint32_t tokens[7]; /* GXS_TOKENS: when these come up the game reads pixels of the EFB, by the PPU. 0: no more of them */
    uint32_t fence[GXS_RING_SEGS];
    GxsRing ring[GXS_RINGS];
    GxsPicture picture[GXS_PICTURES];
} GxsRsx;
/* The place behind this word */
static inline uint32_t gxs_behind(uint32_t at) { return at + 4 < GXS_RING_END ? at + 4 : 0; }
enum
{
    GXS_MODE_INVALIDATE = 1, /* register 0x66 is not only for show */
    GXS_MODE_DRAWS = 2,      /* something is on that only the PPU knows about: all draws go there */
    GXS_MODE_WIDE = 4,       /* g_cxGxWidescreen */
    GXS_MODE_PICTURES = 8    /* the next copy to the screen is not an ordinary one */
};
enum { GXS_TOKENS = 7, GXS_TOKEN = 0x10000 /* | its value: one with an interrupt */, GXS_TOKEN_DONE = 0x20000 /* a finish */ };
enum { GXS_TOUCHED_REGISTERS = 1, GXS_TOUCHED_CONSTANTS = 2, GXS_TOUCHED_PROGRAMS = 4 /* vertex programs */ };
enum { GXS_JUMP = 0x20000000, GXS_VP_ROOM = 508 /* RSX_VP_FLAT */ };

/*
 * What the PPU has made and the SPE uses again. The SPE finds these by a key it makes itself out of the registers; when there is nothing under
 * it, it chooses a place, and the PPU, which draws in that case, fills it in (GxsWork). A key without any bit is a free place.
 */
typedef struct
{
    uint32_t key[4];
    uint32_t uses[8];            /* one bit for each value (FPC_* in ps3_gx_fp.h) that has to be filled in; number n is bit n ^ 3 */
    uint32_t data, patches, words; /* the places for them (GxsPatch) and behind these the program. No patches: it lies at offset as it is */
    uint32_t control;
    uint32_t inputs;             /* texture coordinates, colours << 8 */
    uint32_t offset;
    uint32_t bad;                /* there is no program: nothing is drawn */
    uint32_t turn;
    struct { uint32_t pos, round, hash[2]; } recent[3]; /* by the SPE: copies with their values in them */
} GxsFp;
typedef struct { uint32_t place, mul, add, pad; } GxsPatch; /* place: word << 16 | value; word = value * mul + add, both floats */

typedef struct
{
    uint32_t key[4];
    uint32_t code, instructions, inputs, outputs;
    uint32_t bad, pad[7];
} GxsVp;

typedef struct
{
    uint32_t key[4];             /* address, size and format and levels, palette: register, contents */
    uint32_t offset, format, remap, size, pitch; /* as in RsxTexture */
    uint32_t levels;
    uint32_t version;            /* goes up when the PPU has read it from RAM again */
    uint32_t stale;              /* there may be copies of the EFB that lie in it */
    uint32_t checked, used, gen, inval; /* as in Tex, by both */
    uint32_t quick[4], full[4];  /* by the SPE: what was in RAM when */
    uint32_t hashed;             /* it had this version */
    uint32_t pad[7];
} GxsTex;

/* A copy of the EFB in video memory, as in Copy: the PPU has the same */
typedef struct
{
    uint32_t addr, stride, format, blocks; /* blocks: width << 16 | height; format 255: a free place */
    uint32_t bytes, mark[2], made;
    uint32_t used, checked, covered;        /* covered: GXS_COPY_* */
    uint32_t offset, texFormat, remap, size, pitch; /* as in RsxTexture */
    uint32_t in[2], pad[2];                 /* the textures it lies in: 1 + place in the table for each, two in a word, 0 = no more */
} GxsCopy;
enum
{
    GXS_COPY_COVERED = 1, /* a newer one lies on a part of it */
    GXS_COPY_KNOWN = 2,   /* it may be made again without the PPU: in[] is complete, and nothing else holds its image */
    GXS_COPY_PARKED = 4,  /* another one has taken its place. Only its image is left, for the next copy of this kind */
    GXS_COPY_IN = 4       /* so many textures */
};

/* Draws in a display list that follow each other without another command: all of it by the SPE */
typedef struct
{
    uint32_t key[4];             /* address, what is left of the list there, what the vertices depend on */
    uint32_t bytes, hash[2];     /* what was there */
    uint32_t hits;
    uint32_t pos, round, vertices, indices; /* its vertices in the memory for that, the indices behind them */
    uint32_t arrays, arraysHash[2];         /* arrays: how many have a piece in it */
    uint32_t used;                          /* the last frame */
    uint32_t from[6], length[6]; /* these */
    uint32_t changes, rest;      /* how often it was different; it is not worth keeping up to this frame */
    uint32_t kept;               /* they were put there */
    uint32_t pad;
} GxsRun;
enum { GXS_RUN_ARRAYS = 6 };

/* What is new in the command for the PPU, and where it goes. Of the textures only those with GXS_WANT_LOOK are compared with all of the RAM */
enum { GXS_WANT_FP = 1, GXS_WANT_VP = 2, GXS_WANT_TEX = 256 /* << unit */, GXS_WANT_LOOK = 65536 /* << unit */ };
typedef struct
{
    uint32_t fp, vp, tex[8];     /* numbers of places */
    uint32_t proj, unit;         /* Ps3FpKey, to see whether both mean the same */
    uint32_t fpKey[4], vpKey[4], texKey[8][4];
    uint32_t pad1[12];
} GxsWork;

/* Addresses are effective ones, 0: there is nothing */
typedef struct
{
    uint32_t door, ask, state, rsx, work;
    uint32_t queue, queueBytes;                 /* the heads of the records are numbers, their contents are bytes */
    uint32_t rd, done, evWr, evSeq, res;
    uint32_t stage, stageBytes;
    uint32_t ram, ram2, ramMask, ramAlloc, ramEnd1, ramStart2, ramEnd2, wii;
    uint32_t ring, ringOffset;                  /* the commands: for the SPE, for the RSX */
    uint32_t mem[GXS_RINGS];
    uint32_t label;
    uint32_t does;                              /* GXS_DOES_*: what is not in here goes to the PPU */
    uint32_t listCheck;                         /* g_cxDlCheck */
    uint32_t fps, vps, texs, runs, copies;
    uint32_t tlutHash;                          /* of the contents of every 512 bytes of the TMEM */
    uint32_t texGen;                            /* g_cxTexWriteGen */
    uint32_t efb, efbDepth, efbPitch;           /* in video memory */
    uint32_t efbFormat, efbRemap;               /* as in RsxTexture */
    uint32_t flatInputs, flatOutputs;           /* of the vertex program at GXS_VP_ROOM */
    uint32_t keep, keepIndices, keepOffset, keepBytes; /* video memory for display lists that stay the same: twice, for u32 and for u16 */
    uint32_t debug;
    uint32_t eventPort;
    uint32_t start;                             /* CxGpuParser::rd at the beginning */
    uint32_t evStart;
    uint32_t pad[12];
} GxsBoot;
enum { GXS_DEBUG_TOUCHED = 1 /* whoever gets the turn knows nothing any more, for tests */ };
enum { GXS_DOES_DRAWS = 1, GXS_DOES_LISTS = 2, GXS_DOES_COPIES = 4, GXS_DOES_TEXTURES = 8, GXS_DOES_PICTURES = 16, GXS_DOES_LATER = 32 };

#endif
