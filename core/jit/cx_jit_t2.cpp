// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Added for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#include "cx_jit_internal.h"

#if CX_JIT_WIDE

#include <stdlib.h>
#include <string.h>

#include "../cpu/cx_fpu.h"
#include "../common/cx_log.h"
#include "../common/cx_mem.h"
#include "../common/cx_endian.h"
#include "../hw/cx_hw.h"
#include "cx_ppc_emit.h"
#include "cx_jit_t2.h"

/* The second stage. The first one (cx_jit_gen.cpp) translates one piece of code after the other as soon as it runs. This one takes the pieces
   that run most and follows the usual way from them, through branches, calls and returns, for up to 200 instructions: a trace. All of that is
   turned into a list of operations on values (nodes), of which the ones nobody needs are left out; the rest is put into an order that suits the
   processor, gets its registers and becomes one piece of code without a branch that is taken. Wherever the game may go another way there is an
   exit: behind the code there is a stub for each that puts the game's registers where the first stage expects them.

   Both stages have the same idea of what is where between two pieces of code, so any exit of either can lead to code of either. */

enum
{
    T2_NODE = 3584, T2_EXIT = 112, T2_SNAP = 6144, T2_HASH = 1024, T2_INSN = 224,
    T2_MAIN = 4096, T2_NEAR = 4096, T2_STUB = 14336, T2_MEM = 48, T2_LOADS = 512, T2_RANGE = 24, T2_FIFO = T2_INSN, T2_IS = 4, T2_EST = 16, T2_USES = 16384, T2_LINK = 2 * T2_EXIT + 8, T2_CALLS = 8, T2_WAY = 48, T2_FORKS = 10, T2_TAPE = 8
};

enum { K_NONE, K_G, K_F, K_C }; /* what a node gives: nothing, a value in a general or floating point register, a field of cr */
enum { U_FX, U_LS, U_BR, U_FP };

enum
{
    NF_LOAD = 1, NF_STORE = 2, NF_EXIT = 4,
    NF_LIVE = 8,      /* is there at the entry */
    NF_REMAKE = 16,   /* no operands: made again instead of kept in memory */
    NF_TIED = 32,     /* the first operand's register becomes the result's */
    NF_FOLD = 64,     /* address of the game to address of the window */
    NF_HOST = 128,    /* an address of the window: as a pattern for the next one its register is good afterwards */
    NF_NEED = 256,
    NF_LATE = 512,    /* not before the exits in front of it */
    NF_ONE = 1024,    /* cr: exactly one of less, greater and equal */
    NF_MAC = 2048,    /* more than one instruction, see emit_mac */
    NF_HOME = 4096,   /* store: to a register's place in CxGekko */
    NF_WIDE = 8192,   /* all 64 bits count */
    NF_CTX = 16384,   /* load: of a register from its place in CxGekko */
    NF_SGL = 32768    /* exactly a number of single precision */
};
enum { MK_LHS = 100, /* mac without NF_MAC: a load that surely reads what a store of the trace has just written */
       MK_TAPE = 101, /* something for the tape, before the next exit: see further down */
       MK_LOOK = 102 }; /* is the tape where it should be? A branch to emit_tape_key() that comes back */

/* the host register of each slot, as in cx_jit_gen.cpp */
static const u8 s_slotHost[CX_JIT_GSLOTS] = { 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 26, 27, 29, 2, 13 };
static inline u32 RCH(u32 k) { return s_slotHost[k]; }

/* where a word has its registers: result, operands; 31: none */
enum { S_D, S_X, S_L, S_LX, S_I, S_ST, S_STX, S_C, S_FA, S_FB, S_E, S_0, S_L1, S_STH, S_CYC, S_DCB, S_COUNT };
static const u8 s_shape[S_COUNT][4] = {
    { 21, 16, 31, 31 }, /* D: addi, loads */
    { 21, 16, 11, 31 }, /* X: add, loads with an index */
    { 16, 21, 31, 31 }, /* logical, one operand */
    { 16, 21, 11, 31 }, /* logical, two */
    { 16, 31, 21, 31 }, /* rlwimi: old value, what is inserted */
    { 31, 21, 16, 31 }, /* stores: value, base */
    { 31, 21, 16, 11 },
    { 23, 16, 11, 31 }, /* compares */
    { 21, 16, 11, 6 },  /* floating point: a, b, c */
    { 21, 11, 31, 31 }, /* floating point, only b */
    { 31, 18, 31, 31 }, /* exit: the field of cr */
    { 21, 31, 31, 31 },
    { 16, 31, 31, 31 },
    { 31, 21, 31, 31 }, /* stores to CxGekko */
    { 31, 16, 31, 31 }, /* the time */
    { 31, 11, 31, 31 }  /* dcbt */
};

/* how long until somebody can use it */
enum { L_FX, L_LD, L_LDF, L_FP, L_MUL, L_FCMP, L_SLOW, L_DIV, L_FDIV };

struct Nd
{
    u32 w;        /* the instruction without its registers */
    s32 imm;      /* exit: its number; live: the place in CxGekko; mac: which one */
    u16 a[3];
    u16 ord;      /* not before this node */
    u16 war;      /* a load: before this store */
    u16 fe;       /* before this exit, which needs it */
    u16 next;     /* same hash */
    u16 flags;
    u8 shape, cls, unit, lat;
    u8 bits;      /* the value fits into so many bits; more than 32: there may be anything above the game's 32 */
    u8 mac;
    u16 gi;       /* instruction of the trace */
};

/* A value: node plus offset. Node 0: the offset is all there is */
struct V
{
    u16 n;
    s32 off;
};
enum { N_LIVE = 0xFFFF, N_DEAD = 0xFFFE, N_CTX = 0xFFFD };

/* What of the game a value can belong to */
enum { R_CR = 32, R_XER = 33, R_LR = 34, R_CTR = 35, R_MSR = 36, R_GATHER = 37, R_G = 38, R_F = 40, R_COUNT = R_F + 64 };

/* a bit of the game's cr: set if the outcome of node n is one of these (bit 3 less, 2 greater, 1 equal, 0 unordered) */
struct Bit
{
    u16 n;
    u16 set;
};
struct Field { Bit b[4]; };

/* The carry: what it comes from. Only made when somebody asks for it */
enum { CA_LIVE, CA_CONST, CA_ADDI, CA_SRAWI, CA_SUM };
struct Carry
{
    u16 kind, n;
    s32 imm;
};

struct Snap
{
    u16 r;    /* R_* */
    V v;
};

struct Exit
{
    u32 pc;        /* where to; 0: to the value `reg` */
    V reg;
    u16 node, first, count; /* what it needs, in snap */
    u16 cycles, field;      /* states of cr: field[7] is for cr7 */
    u8 crMod, crLive;       /* fields that are not as they were at the entry; ones that count */
    u8 kind;
    Carry ca;
    int caMod;
    u32 fifo;               /* bytes for the GPU until there */
    u32 often;              /* how likely the game leaves here, of 65536 */
    V pin[CX_JIT_GSLOTS];
    Field cr[8];
    u32 deadG, deadF[2], deadX; /* nobody asks for these any more: only for tests */
};

struct MemVal
{
    u16 root;
    u8 kind, frame;
    u32 size;
    s32 off;
    V v, v1;
};

struct Ad
{
    u16 base, idx;  /* nodes with host addresses; idx 0: none */
    u16 root;       /* what the address is made of, to tell them apart */
    u8 fixed;       /* host register instead of base, 0: none */
    s32 disp, off;
};

struct LoadRec
{
    u16 n, root;
    s32 off;
    u8 size, frame;
    u16 ex;    /* the last exit in front of it */
};

enum { E_SIDE, E_END, E_REG };
enum { AT_MAIN, AT_NEAR, AT_FAR };
/* why a trace ends where it does */
enum { END_MOST, END_SURE, END_GUESS, END_LOOP, END_STOP, END_OTHER, END_LEARNED, END_OP, END_REG };

enum { GOALS = 4, GOAL_SURE = 1 /* bit of an address: hardly ever another one */ };
enum { TAPE_ANY = -1, TAPE_NONE, TAPE_LOG, TAPE_GOES, TAPE_TURN }; /* T2Rec::tape: it has no words for the tape, writes its number in front of them and reads nothing, as it should be */
struct T2
{
    CxJit *j;
    CxGekko *c;
    /* the trace */
    u32 head, nInsn, cycles, last;
    const u32 *body;   /* the first stage's code for the head */
    u32 pcs[T2_INSN];
    u32 pc; /* the instruction that is being looked at */
    u32 sure;        /* how likely the game gets there, of 65536 */
    u32 chance;      /* and that it goes another way than the trace at this instruction */
    u32 guessed;     /* branches nothing is known of */
    u64 ways, dirs;  /* the ways of its branches, WAY_* in two bits for each and a 1 behind the last one: known from before, 0: nothing is; and as they are now */
    u32 nTurn;       /* so many of them */
    u32 goals[GOALS]; /* where it goes on behind its jumps by a register, one after the other, and then the targets of the one at its end, GOAL_*: known from before */
    u32 goal[GOALS], nGoal; /* as it is now, without those of the end */
    u8 goalAt[GOALS]; /* and which of its branches that is */
    V endReg;
    u32 regOp, regPc; /* the jump by a register the trace is at */
    u32 conv; /* returns in front of which something was left out, see conv_bit() */
    u32 nCall, callRet[T2_CALLS]; /* functions the trace has gone into: where they return to */
    s32 callSp[T2_CALLS]; /* and how far r1 was from what it is at the head: the way back is kept 4 bytes behind that */
    int entered; /* the trace begins where a function does, and it has not come back from that one */
    s32 spAt;     /* as far down as r1 is, see sp_note() */
    u32 oldLoads; /* so many loads were made before the last time it went up */
    struct { u32 from, to, nRet, ret[4]; } way[T2_WAY]; /* see t2_way() */
    u32 nBody, endNode;
    u32 end, endOp;
    /* values */
    u32 n;
    V g[R_COUNT];
    u16 live[R_COUNT];
    u16 defAt[R_COUNT];
    Field cr[8];
    u16 liveCr[8];
    u8 crMod;
    Carry ca;
    int caMod;
    u32 nExit, nSnap, nMem, memAt, nLoad;
    u16 chain;       /* last store or exit */
    u16 lastExit;
    u32 nStore;
    u16 storeNode[T2_INSN + 64];
    int fail;
    /* looked at before the trace starts */
    int fpUsed;
    int msrUsed;
    u32 gqrUsed;       /* types (and scales, if it is not 0) of GQRs that have to be as they are now: loads, << 8 stores */
    u16 gqrWant[16];
    u32 nEst;          /* places in t2Est that are taken */
    u32 nWord;         /* places in wfTmp that are taken */
    u32 skipPc;        /* this instruction was done together with the one before */
    /* see t2_both() */
    u32 bothAt, bothN; /* the way whose instructions count */
    u32 extra;         /* the trace can take so many cycles more */
    u32 eeSel, eeOld, eeMask, eeOn; /* node eeSel is the MSR eeOld with EE on or off: on where eeMask has all bits set (eeOn 1) or none (0) */
    u64 low;           /* registers whose low 28 bits have to be 0 */
    struct { u32 n, v; } is[T2_IS]; /* nodes of the entry with a certain value */
    u32 nIs;
    /* the FIFO */
    u32 fifoBytes, nFifo, fifoFrom;
    u16 fifoAt;        /* node: where the bytes go */
    u16 fifoNode[T2_FIFO];
    /* the tape */
    u32 nTape;          /* loads that write their address on it */
    u16 tapeAt, tapeFrom, tapeOn, tapePut; /* nodes: the place, the one that is read, what moves it on, what comes behind them */
    u16 tapeNode[T2_TAPE + 1], tapeMove; /* the stores of the words, that of the new place */
    u32 number;         /* of the trace, see TAPE_LOG */
    u32 tapeGone;       /* that store is there already */
    u32 lookAt, lookTo; /* words: the way back from there, and to where */
    u16 tapeRoot[T2_TAPE + 1];
    s32 tapeOff[T2_TAPE + 1];
    u16 where[T2_NODE]; /* for each access: where that address is at that time */
    u16 homeNode[R_COUNT]; /* the store to the register's place */
    u32 nRange, rangeLast; /* the one that was found last */
    struct { u32 from, to; } range[T2_RANGE];
    u16 hash[T2_HASH];
    MemVal mem[T2_MEM];
    LoadRec load[T2_LOADS];
    LoadRec store[T2_INSN + 64];
    Exit ex[T2_EXIT];
    Snap snap[T2_SNAP];
    Nd nd[T2_NODE];
    /* order */
    u32 nSeq, nOut;
    u16 seq[T2_NODE], out[T2_NODE], pos[T2_NODE];
    u16 insHead[T2_NODE], insNext[T2_NODE];
    u32 useAt[T2_NODE + 1];
    u16 use[T2_USES];
    u16 npred[T2_NODE];
    u32 est[T2_NODE], prio[T2_NODE];
    /* registers */
    s8 reg[T2_NODE];
    s16 spill[T2_NODE];
    s16 home[T2_NODE];   /* it is also at this place in CxGekko */
    u16 nextUse[T2_NODE];
    s8 hint[T2_NODE];
    u16 own[32], fown[32], cown[8];
    u8 pat[32];
    u32 spillFree;       /* places that can be used */
    u32 nPart[3];        /* words in each part: AT_MAIN the trace itself, AT_NEAR the ways out that are often taken, AT_FAR the others */
    u32 mainW[T2_MAIN], nearW[T2_NEAR], stubW[T2_STUB];
    u16 at[T2_NODE];     /* where the code of a node begins */
    struct { u16 at, stub, part; } fix[T2_EXIT + 1]; /* branches from the trace to its ways out */
    u32 nFix;
    struct { u32 at; u32 part; const u32 *to; } rel[4 * T2_EXIT]; /* branches to other code */
    u32 nRel;
    struct { u32 at; u32 part; u32 pc; } link[T2_LINK];
    u32 nLink;
    /* counters */
    u32 cntReload, cntSpill, cntMove, cntRemake;
};

#define OFFG(f) ((s32)offsetof(CxGekko, f))
static inline s32 home_of(u32 r)
{
    return r < 32 ? OFFG(gpr) + 4 * (s32)r : r == R_CR ? OFFG(cr) : r == R_XER ? OFFG(xer) : r == R_LR ? OFFG(lr) : r == R_CTR ? OFFG(ctr)
         : r == R_MSR ? OFFG(msr) : r == R_GATHER ? JOFF(gatherLen)
         : (r & 1 ? OFFG(ps1) : OFFG(ps0)) + 8 * (s32)((r - R_F) >> 1);
}

static inline V v_k(u32 c) { V v; v.n = 0; v.off = (s32)c; return v; }
static inline V v_n(u32 n) { V v; v.n = (u16)n; v.off = 0; return v; }
static inline V v_add(V v, u32 c) { v.off = (s32)((u32)v.off + c); return v; }
static inline int v_isk(V v) { return v.n == 0; }
static inline int v_same(V a, V b) { return a.n == b.n && a.off == b.off; }
static inline int fits16(s32 v) { return v >= -32768 && v <= 32767; }

static int pin_slot(const T2 *t, u32 r)
{
    const CxJit *j = t->j;
    for (u32 k = 0; k < CX_JIT_GSLOTS; k++)
        if ((j->pinMask >> k & 1) && (u32)j->pin[k] == r) return (int)k;
    return -1;
}

/* ---- nodes ---- */

static u32 nd_raw(T2 *t, u32 w, u32 shape, u32 cls, u32 unit, u32 lat, u32 flags, u32 a0, u32 a1, u32 a2)
{
    Nd *d;
    if (t->n >= T2_NODE - 2)
    {
        t->fail = 1;
        return T2_NODE - 1;
    }
    d = &t->nd[t->n];
    d->w = w;
    d->imm = 0;
    d->a[0] = (u16)a0;
    d->a[1] = (u16)a1;
    d->a[2] = (u16)a2;
    d->ord = d->war = d->fe = d->next = 0;
    d->flags = (u16)flags;
    d->shape = (u8)shape;
    d->cls = (u8)cls;
    d->unit = (u8)unit;
    d->lat = (u8)lat;
    d->bits = 64;
    d->mac = 0;
    d->gi = (u16)t->nInsn;
    return t->n++;
}

/* A node that only depends on its operands: the one that is there already if there is one */
static u32 nd_pure(T2 *t, u32 w, u32 shape, u32 cls, u32 unit, u32 lat, u32 flags, u32 a0, u32 a1, u32 a2, u32 bits, u32 mac = 0, s32 imm = 0)
{
    u32 h = w * 0x9E3779B1u ^ a0 * 0x85EBCA77u ^ a1 * 0xC2B2AE3Du ^ a2 * 0x27D4EB2Fu ^ (mac + 1) * (u32)(imm + 77) * 0x165667B1u, k;
    h = (h ^ h >> 15) & (T2_HASH - 1);
    for (k = t->hash[h]; k; k = t->nd[k].next)
    {
        const Nd *d = &t->nd[k];
        if (d->w == w && d->a[0] == a0 && d->a[1] == a1 && d->a[2] == a2 && d->shape == shape && d->mac == mac && d->imm == imm && d->cls == cls) return k;
    }
    k = nd_raw(t, w, shape, cls, unit, lat, flags, a0, a1, a2);
    t->nd[k].bits = (u8)bits;
    t->nd[k].mac = (u8)mac;
    t->nd[k].imm = imm;
    if (mac) t->nd[k].flags |= NF_MAC;
    t->nd[k].next = t->hash[h];
    t->hash[h] = (u16)k;
    return k;
}

/* fctiwz: the node gives the lower half of the game's result, another one has the upper half */
static int is_ctiw(const T2 *t, u32 n) { return n && n < N_CTX && t->nd[n].cls == K_F && t->nd[n].shape == S_FB && t->nd[n].w == (63u << 26 | 15u << 1); }
static u32 hi_of(const T2 *t, u32 n) { return is_ctiw(t, n) ? (u32)t->nd[n].imm : 0; }

static u32 bits_of(const T2 *t, V v)
{
    if (!v.n) return (u32)v.off >> 31 ? 64 : 32 - (u32)__builtin_clz((u32)v.off | 1u); /* li and lis fill the upper half with the sign */
    return v.off ? 64 : t->nd[v.n].bits;
}

/* ---- general registers ---- */

/* the node that holds a value */
static u32 mat(T2 *t, V v)
{
    if (!v.n)
    {
        const s32 c = v.off;
        s32 lo = (s32)(s16)c, hi = (s32)(s16)(((u32)c + 0x8000u) >> 16);
        const u32 bits = c < 0 ? 64 : 32 - (u32)__builtin_clz((u32)c | 1u);
        u32 k;
        if (fits16(c)) return nd_pure(t, ppc_d(14, 0, 0, (u32)c), S_0, K_G, U_FX, L_FX, NF_REMAKE, 0, 0, 0, bits);
        k = nd_pure(t, ppc_d(15, 0, 0, (u32)hi), S_0, K_G, U_FX, L_FX, NF_REMAKE, 0, 0, 0, hi < 0 ? 64 : 32 - (u32)__builtin_clz((u32)hi << 16 | 1u));
        if (!lo) return k;
        if (hi == -32768 && lo < 0) return nd_pure(t, ppc_d(24, 0, 0, (u32)lo & 0xFFFF), S_L, K_G, U_FX, L_FX, 0, nd_pure(t, ppc_d(15, 0, 0, 0x7FFF), S_0, K_G, U_FX, L_FX, NF_REMAKE, 0, 0, 0, 31), 0, 0, 31);
        return nd_pure(t, ppc_d(14, 0, 0, (u32)lo), S_D, K_G, U_FX, L_FX, 0, k, 0, 0, bits);
    }
    if (!v.off) return v.n;
    if (fits16(v.off)) return nd_pure(t, ppc_d(14, 0, 0, (u32)v.off), S_D, K_G, U_FX, L_FX, 0, v.n, 0, 0, 64);
    {
        const s32 lo = (s32)(s16)v.off, hi = (s32)(s16)(((u32)v.off + 0x8000u) >> 16);
        const u32 k = nd_pure(t, ppc_d(15, 0, 0, (u32)hi), S_D, K_G, U_FX, L_FX, 0, v.n, 0, 0, 64);
        return lo ? nd_pure(t, ppc_d(14, 0, 0, (u32)lo), S_D, K_G, U_FX, L_FX, 0, k, 0, 0, 64) : k;
    }
}

/* the register of the game r; from its place in memory if this is the first time */
static V get(T2 *t, u32 r)
{
    if (t->g[r].n == N_LIVE)
    {
        if (!t->live[r])
        {
            const s32 off = home_of(r);
            const int f = r >= R_F;
            const u32 k = nd_raw(t, f ? ppc_d(50, 0, JR_CPU, (u32)off) : ppc_d(32, 0, JR_CPU, (u32)off), S_0, f ? K_F : K_G, U_LS, f ? L_LDF : L_LD, NF_LOAD | NF_CTX, 0, 0, 0);
            LoadRec *l = &t->load[t->nLoad++];
            t->nd[k].bits = 32;
            t->nd[k].imm = off;
            l->n = (u16)k;
            l->root = N_CTX;
            l->off = off;
            l->size = f ? 8 : 4;
            l->frame = 0;
            l->ex = 0;
            if (t->nLoad >= T2_LOADS - 4) t->fail = 1;
            t->live[r] = (u16)k;
        }
        t->g[r] = v_n(t->live[r]);
    }
    return t->g[r];
}

static void set(T2 *t, u32 r, V v)
{
    t->g[r] = v;
    t->defAt[r] = (u16)t->n;
}

static int unmodified(const T2 *t, u32 r) { return t->g[r].n == N_LIVE || (t->g[r].n == t->live[r] && !t->g[r].off && t->live[r]); }

static V g_x(T2 *t, u32 xo, V a, V b, u32 bits, u32 lat = L_FX) /* X form, result in the first field */
{
    return v_n(nd_pure(t, ppc_x(0, 0, 0, xo, 0), S_X, K_G, U_FX, lat, 0, mat(t, a), mat(t, b), 0, bits));
}
static V g_l(T2 *t, u32 xo, V s, V b, u32 bits, u32 lat = L_FX) /* logical */
{
    return v_n(nd_pure(t, ppc_x(0, 0, 0, xo, 0), S_LX, K_G, U_FX, lat, 0, mat(t, s), mat(t, b), 0, bits));
}
static V g_l1(T2 *t, u32 xo, V s, u32 bits) { return v_n(nd_pure(t, ppc_x(0, 0, 0, xo, 0), S_L, K_G, U_FX, L_FX, 0, mat(t, s), 0, 0, bits)); }
static V g_imm(T2 *t, u32 opcd, V s, u32 imm, u32 bits) { return v_n(nd_pure(t, ppc_d(opcd, 0, 0, imm), S_L, K_G, U_FX, L_FX, 0, mat(t, s), 0, 0, bits)); }

static inline u32 rot32(u32 v, u32 n) { return n ? v << n | v >> (32 - n) : v; }
static inline u32 mask32(u32 mb, u32 me)
{
    const u32 a = 0xFFFFFFFFu >> mb, b = 0xFFFFFFFFu << (31 - me);
    return mb <= me ? a & b : a | b;
}

static V g_rlwinm(T2 *t, V s, u32 sh, u32 mb, u32 me)
{
    const u32 m = mask32(mb, me);
    u32 bits;
    if (v_isk(s)) return v_k(rot32((u32)s.off, sh) & m);
    if (mb == 0 && me == 31 - sh && s.off) /* a shift to the left takes the offset with it */
        return v_add(g_rlwinm(t, v_n(s.n), sh, mb, me), (u32)s.off << sh);
    bits = mb <= me ? 32 - mb : 64;
    if (!s.off && mb <= me)
    {
        const u32 sb = t->nd[s.n].bits;
        if (sh == 0 && me == 31 && sb <= 32 - mb) return s; /* nothing is cut off */
        if (sb + sh < bits && me == 31 - sh) bits = sb + sh;
    }
    return v_n(nd_pure(t, 21u << 26 | sh << 11 | mb << 6 | me << 1, S_L, K_G, U_FX, L_FX, 0, mat(t, s), 0, 0, bits));
}

static V g_add(T2 *t, V a, V b)
{
    u32 x, y;
    if (v_isk(a)) return v_add(b, (u32)a.off);
    if (v_isk(b)) return v_add(a, (u32)b.off);
    x = a.n;
    y = b.n;
    if (x > y) { const u32 z = x; x = y; y = z; }
    return v_add(v_n(nd_pure(t, ppc_x(0, 0, 0, 266, 0), S_X, K_G, U_FX, L_FX, 0, x, y, 0, 64)), (u32)a.off + (u32)b.off);
}

static V g_sub(T2 *t, V b, V a) /* b - a */
{
    if (v_isk(a)) return v_add(b, 0u - (u32)a.off);
    if (!v_isk(b) && b.n == a.n) return v_k((u32)b.off - (u32)a.off);
    if (v_isk(b)) return v_add(v_n(nd_pure(t, ppc_x(0, 0, 0, 104, 0), S_D, K_G, U_FX, L_FX, 0, a.n, 0, 0, 64)), (u32)b.off - (u32)a.off);
    return v_add(v_n(nd_pure(t, ppc_x(0, 0, 0, 40, 0), S_X, K_G, U_FX, L_FX, 0, a.n, b.n, 0, 64)), (u32)b.off - (u32)a.off);
}

static V g_mulli(T2 *t, V a, s32 k)
{
    if (v_isk(a)) return v_k((u32)a.off * (u32)k);
    if (!k) return v_k(0);
    if (k > 0 && !(k & (k - 1)))
    {
        const u32 sh = 31 - (u32)__builtin_clz((u32)k);
        return sh ? g_rlwinm(t, a, sh, 0, 31 - sh) : a;
    }
    return v_add(v_n(nd_pure(t, ppc_d(7, 0, 0, (u32)k), S_D, K_G, U_FX, L_MUL, 0, a.n, 0, 0, 64)), (u32)a.off * (u32)k);
}

/* the same value without anything above bit 31 */
static V g_clean(T2 *t, V v)
{
    if (v_isk(v) || bits_of(t, v) <= 32) return v;
    return v_n(nd_pure(t, ppc_md(0, 0, 0, 32, 0), S_L, K_G, U_FX, L_FX, 0, mat(t, v), 0, 0, 32));
}

/* ---- carry ---- */

static V ca_value(T2 *t, const Carry *k) /* 0 or 1 */
{
    switch (k->kind)
    {
    case CA_CONST: return v_k((u32)k->imm);
    case CA_ADDI: /* n + imm: over the edge? */
    {
        const u32 x = mat(t, g_clean(t, v_n(k->n)));
        u32 s;
        s = nd_pure(t, ppc_d(14, 0, 0, (u32)k->imm), S_D, K_G, U_FX, L_FX, NF_WIDE, x, 0, 0, 64, 0, 1);
        s = nd_pure(t, ppc_md(0, 0, 32, 63, 0), S_L, K_G, U_FX, L_FX, 0, s, 0, 0, 1);
        return k->imm < 0 ? g_imm(t, 26, v_n(s), 1, 1) : v_n(s);
    }
    case CA_SRAWI: /* negative and one of the bits that went is set */
    {
        V low, z;
        if (!k->imm) return v_k(0);
        low = g_rlwinm(t, v_n(k->n), 0, 32 - (u32)k->imm, 31);
        z = g_rlwinm(t, g_l1(t, 26, low, 6), 27, 31, 31);
        return g_l(t, 60, g_rlwinm(t, v_n(k->n), 1, 31, 31), z, 1);
    }
    case CA_SUM: return v_n(nd_pure(t, ppc_md(0, 0, 32, 63, 0), S_L, K_G, U_FX, L_FX, 0, k->n, 0, 0, 1));
    default: return g_rlwinm(t, get(t, R_XER), 3, 31, 31);
    }
}

/* all 64 bits of a node count: it may have been there before, as a number of the game that comes back from its place with 32 */
static u32 nd_wide(T2 *t, u32 n)
{
    t->nd[n].flags |= NF_WIDE;
    return n;
}

static void ca_set(T2 *t, u32 kind, u32 n, s32 imm)
{
    t->ca.kind = (u16)kind;
    t->ca.n = (u16)n;
    t->ca.imm = imm;
    t->caMod = 1;
    if (kind == CA_SUM) nd_wide(t, n);
}

/* ---- cr ---- */

static void cr_set(T2 *t, u32 f, u32 n) /* outcome of a comparison */
{
    for (u32 k = 0; k < 4; k++)
    {
        t->cr[f].b[k].n = (u16)n;
        t->cr[f].b[k].set = (u16)(8u >> k);
    }
    if (t->nd[n].flags & NF_ONE) t->cr[f].b[3].n = 0, t->cr[f].b[3].set = 0;
    t->crMod |= (u8)(0x80u >> f);
}

static void cr_live(T2 *t, u32 f)
{
    u32 n;
    if (t->cr[f].b[0].n != N_LIVE) return;
    n = t->liveCr[f];
    if (!n)
    {
        n = nd_raw(t, 0, S_C, K_C, U_FX, L_SLOW, NF_MAC, mat(t, get(t, R_CR)), 0, 0);
        t->nd[n].mac = 1; /* MAC_CRLD, see below */
        t->nd[n].imm = (s32)f;
        t->liveCr[f] = (u16)n;
    }
    for (u32 k = 0; k < 4; k++)
    {
        t->cr[f].b[k].n = (u16)n;
        t->cr[f].b[k].set = (u16)(8u >> k);
    }
}

enum { MAC_CRLD = 1, MAC_BIT = 5 };
static int bit_test(const T2 *t, Bit b, int *turn);

/* a bit of cr as a number, 1 or 0 */
static int bit_value(T2 *t, Bit b, V *v)
{
    int turn;
    const int k = bit_test(t, b, &turn);
    if (k == -2) return 0;
    if (k == -1) *v = v_k((u32)turn);
    else *v = v_n(nd_pure(t, 0, S_D, K_G, U_FX, L_SLOW, NF_MAC, b.n, 0, 0, 1, MAC_BIT, (s32)b.set));
    return 1;
}
static int is_bit(const T2 *t, V v) { return v.n && !v.off && (t->nd[v.n].flags & NF_MAC) && t->nd[v.n].mac == MAC_BIT && (t->nd[t->nd[v.n].a[0]].flags & NF_ONE); }

static void cmp_imm(T2 *t, u32 f, V a, s32 imm, int logical)
{
    u32 n;
    if (is_bit(t, a) && (imm == 0 || imm == 1)) /* the outcome of a comparison was made a number and is looked at again */
    {
        const u16 c = t->nd[a.n].a[0], s = (u16)(t->nd[a.n].imm & 14), not_s = (u16)(14 & ~s);
        t->cr[f].b[0].n = imm ? c : 0;
        t->cr[f].b[0].set = imm ? not_s : 0;
        t->cr[f].b[1].n = imm ? 0 : c;
        t->cr[f].b[1].set = imm ? 0 : s;
        t->cr[f].b[2].n = c;
        t->cr[f].b[2].set = imm ? s : not_s;
        t->cr[f].b[3].n = 0;
        t->cr[f].b[3].set = 0;
        t->crMod |= (u8)(0x80u >> f);
        return;
    }
    if (!logical && a.n && a.off && fits16(imm - a.off) && 0) imm -= a.off, a.off = 0;
    n = nd_raw(t, logical ? ppc_d(10, 0, 0, (u32)imm & 0xFFFF) : ppc_d(11, 0, 0, (u32)imm), S_C, K_C, U_FX, L_FX, NF_ONE, mat(t, a), 0, 0);
    cr_set(t, f, n);
}

static void cmp_reg(T2 *t, u32 f, V a, V b, int logical)
{
    if (v_isk(b) && (logical ? !((u32)b.off >> 16) : fits16(b.off)))
    {
        cmp_imm(t, f, a, b.off, logical);
        return;
    }
    cr_set(t, f, nd_raw(t, ppc_x(0, 0, 0, logical ? 32 : 0, 0), S_C, K_C, U_FX, L_FX, NF_ONE, mat(t, a), mat(t, b), 0));
}

/* ---- memory ---- */

static u32 node_base80(T2 *t) { return nd_pure(t, 21u << 26 | JR_HP << 21 | 0u << 11 | 0u << 6 | 1u << 1, S_L1, K_G, U_FX, L_FX, NF_REMAKE | NF_HOST, 0, 0, 0, 32); }

/* the address in the window for the value of node n */
static u32 node_fold(T2 *t, u32 n)
{
    const u32 k = nd_pure(t, 0, S_L, K_G, U_FX, L_FX, NF_FOLD | NF_HOST, n, 0, 0, 32);
    return k;
}

static int is_sp(const T2 *t, u32 n) { return t->live[1] && n == t->live[1]; }

/* the value a register had when the trace was made: a good guess for what kind of address it is */
static int live_value(const T2 *t, u32 n, u32 *v)
{
    const Nd *d = &t->nd[n];
    if (d->cls != K_G) return 0;
    if (d->flags & NF_LIVE)
    {
        const u32 r = (u32)t->j->pin[d->imm];
        *v = r < 32 ? t->c->gpr[r] : t->c->lr;
        return 1;
    }
    if ((d->flags & NF_CTX) && d->imm >= OFFG(gpr) && d->imm < OFFG(gpr) + 128)
    {
        *v = t->c->gpr[(d->imm - OFFG(gpr)) / 4];
        return 1;
    }
    return 0;
}

enum { AD_NO, AD_OK, AD_FIFO };

/* Where in the window an address is. span: what is used behind it */
static int t2_addr(T2 *t, V ea, s32 span, Ad *a)
{
    a->idx = 0;
    a->fixed = 0;
    for (u32 k = 0; k < t->nIs; k++)
        if (ea.n && ea.n == t->is[k].n) ea = v_k(t->is[k].v + (u32)ea.off);
    if (v_isk(ea))
    {
        const u32 x = (u32)ea.off & 0x3FFFFFFFu;
        const s32 lo = (s32)(s16)x;
        u32 hi;
        if (x >= 0x0C008000u && x < 0x0C008400u) return AD_FIFO;
        if (!cx_bus_is_ram(x) || !cx_bus_is_ram(x + (u32)span + 7)) return AD_NO; /* registers of the hardware */
        hi = (x + 0x8000u) >> 16;
        if (lo > 32767 - span) return AD_NO;
        a->base = (u16)(hi ? nd_pure(t, ppc_d(15, 0, 0, hi), S_D, K_G, U_FX, L_FX, NF_HOST, node_base80(t), 0, 0, 32) : node_base80(t));
        a->disp = lo;
        a->root = 0;
        a->off = (s32)x;
        return AD_OK;
    }
    {
        u32 x;
        if (live_value(t, ea.n, &x))
        {
            const u32 y = (x + (u32)ea.off) & 0x3FFFFFFFu;
            if (y >= 0x0C008000u && y < 0x0C008400u && t->nIs < T2_IS)
            {
                t->is[t->nIs].n = ea.n;
                t->is[t->nIs++].v = x;
                return AD_FIFO;
            }
            if ((y >> 26) == 3) return AD_NO;
        }
    }
    if (!fits16(ea.off) || ea.off > 32767 - span)
    {
        const s32 hi = (s32)(((u32)ea.off + 0x8000u) >> 16);
        const u32 k = nd_pure(t, ppc_d(15, 0, 0, (u32)hi), S_D, K_G, U_FX, L_FX, 0, ea.n, 0, 0, 64);
        a->root = ea.n;
        a->off = ea.off;
        a->base = (u16)node_fold(t, k);
        a->disp = (s32)(s16)ea.off;
        return a->disp > 32767 - span ? AD_NO : AD_OK;
    }
    a->root = ea.n;
    a->off = ea.off;
    a->disp = ea.off;
    a->base = is_sp(t, ea.n) ? ea.n : (u16)node_fold(t, ea.n);
    return AD_OK;
}

static int t2_addr_x(T2 *t, V x, V y, s32 span, Ad *a)
{
    const V s = g_add(t, x, y);
    V b, i;
    if (!s.n || s.off || !x.n || !y.n) return t2_addr(t, s, span, a);
    if (t->nd[y.n].bits <= 27) b = x, i = y;
    else if (t->nd[x.n].bits <= 27) b = y, i = x;
    else return t2_addr(t, s, span, a);
    if (b.off || i.off || t->nd[b.n].bits <= 27) return t2_addr(t, s, span, a);
    a->root = s.n;
    a->off = 0;
    a->disp = 0;
    a->fixed = 0;
    a->base = is_sp(t, b.n) ? b.n : (u16)node_fold(t, b.n);
    a->idx = i.n;
    return AD_OK;
}

enum { M_LBZ, M_LHZ, M_LHA, M_LWZ, M_LFS, M_LFD, M_STB, M_STH, M_STW, M_STFS, M_STFD, M_STFIWX };
static const struct { u8 op, size; u16 xo; } s_mem[] = {
    { 34, 1, 87 }, { 40, 2, 279 }, { 40, 2, 279 }, { 32, 4, 23 }, { 48, 4, 535 }, { 50, 8, 599 },
    { 38, 1, 215 }, { 44, 2, 407 }, { 36, 4, 151 }, { 52, 4, 663 }, { 54, 8, 727 }, { 0, 4, 983 }
};

static int may_alias(const T2 *t, u32 ra, s32 oa, u32 sa, int fa, u32 rb, s32 ob, u32 sb, int fb)
{
    if (ra == rb) /* the same memory has two addresses, with the cache and without it */
    {
        const u32 up = (u32)ob - (u32)oa & 0x3FFFFFFFu;
        return up < sa || 0x40000000u - up < sb;
    }
    if (ra == N_CTX || rb == N_CTX) return 0;
    if (fa || fb) return 0; /* where a function keeps the registers of its caller nobody else writes */
    if (!ra && is_sp(t, rb)) return 0;
    if (!rb && is_sp(t, ra)) return 0;
    return 1;
}

static u32 last_store(const T2 *t, u32 root, s32 off, u32 size, int frame)
{
    for (u32 k = t->nStore; k-- > 0;)
    {
        const LoadRec *s = &t->store[k];
        if (may_alias(t, root, off, size, frame, s->root, s->off, s->size, s->frame)) return s->n;
    }
    return 0;
}

static MemVal *mem_find(T2 *t, u32 root, s32 off, u32 kind)
{
    for (u32 k = 0; k < t->nMem; k++)
    {
        MemVal *m = &t->mem[k];
        if (m->kind == kind && m->root == root && m->off == off && m->size) return m;
    }
    return NULL;
}

static MemVal *mem_put(T2 *t, u32 root, s32 off, u32 kind, V v, int frame)
{
    MemVal *m = mem_find(t, root, off, kind);
    if (!m)
    {
        if (t->nMem < T2_MEM) m = &t->mem[t->nMem++];
        else m = &t->mem[t->memAt++ % T2_MEM];
    }
    m->root = (u16)root;
    m->off = off;
    m->kind = (u8)kind;
    m->size = s_mem[kind].size;
    m->frame = (u8)frame;
    m->v = v;
    return m;
}

/* Loads that were brought in front of an exit and then had an address without memory behind it: they stay behind the exits from now on */
enum { LATE_BITS = 11 };
static u32 s_late[1u << LATE_BITS];
static u32 late_slot(u32 pc)
{
    u32 h = (pc >> 2) * 0x9E3779B1u >> (32 - LATE_BITS), k;
    for (k = 0; k < 64 && s_late[h] && s_late[h] != pc; k++) h = (h + 1) & ((1u << LATE_BITS) - 1);
    return h;
}

/* A load may only be made as early as the game has got to where it uses this base for the first time: a pointer that is not checked yet can be
   0 or -1. What lies in front of the window ends the program (nobody tells about a fault there), behind it is the memory of the RSX, where an
   address that is no multiple of the size does, and so does a float at such an address anywhere */
static int proves(const LoadRec *l, const Ad *a, int f) /* a byte or half a word says nothing about the lower bits of the pointer, and floats need them to be 0 */
{
    return l->root == a->root && (!f || (l->size >= 4 && !((l->off ^ a->off) & 3)));
}

static u32 first_exit(const T2 *t, const Ad *a, int f)
{
    u32 k, x = t->lastExit;
    if (!a->root || is_sp(t, a->root)) return f && (a->off & 3) ? x : 0; /* quantised numbers, while the type is floats: code the game does not get to now */
    for (k = 0; k < t->nLoad; k++)
        if (proves(&t->load[k], a, f))
        {
            x = t->load[k].ex;
            break;
        }
    for (k = 0; k < t->nStore; k++)
        if (proves(&t->store[k], a, f)) return t->store[k].ex < x ? t->store[k].ex : x;
    return x;
}

static u32 nd_load(T2 *t, u32 kind, const Ad *a, int late)
{
    const int f = kind == M_LFS || kind == M_LFD;
    const u32 size = s_mem[kind].size;
    u32 k;
    LoadRec *l;
    if (a->idx) k = nd_raw(t, ppc_x(0, 0, 0, s_mem[kind].xo, 0), S_X, f ? K_F : K_G, U_LS, f ? L_LDF : L_LD, NF_LOAD, a->base, a->idx, 0);
    else k = nd_raw(t, ppc_d(s_mem[kind].op, 0, 0, (u32)a->disp), S_D, f ? K_F : K_G, U_LS, f ? L_LDF : L_LD, NF_LOAD, a->base, 0, 0);
    t->nd[k].bits = (u8)(8 * size);
    t->nd[k].ord = (u16)last_store(t, a->root, a->off, size, 0);
    if (t->nd[k].ord && t->nd[t->nd[k].ord].gi != 0xFFFF)
        for (u32 i = t->nStore; i-- > 0;)
            if (t->store[i].n == t->nd[k].ord)
            {
                if (t->store[i].root == a->root) t->nd[k].mac = MK_LHS;
                break;
            }
    if (late && t->lastExit > t->nd[k].ord) t->nd[k].ord = t->lastExit;
    if (f || a->disp < 0 || !g_cxT2Wild)
    {
        const u32 x = first_exit(t, a, f);
        if (x > t->nd[k].ord) t->nd[k].ord = (u16)x;
    }
    if (kind == M_LFS) t->nd[k].flags |= NF_SGL;
    if (t->nLoad >= T2_LOADS - 4)
    {
        t->fail = 1;
        return k;
    }
    l = &t->load[t->nLoad++];
    l->n = (u16)k;
    l->root = a->root;
    l->off = a->off;
    l->size = (u8)size;
    l->frame = 0;
    l->ex = t->lastExit;
    return k;
}

static V t2_load(T2 *t, u32 kind, const Ad *a)
{
    const MemVal *m = mem_find(t, a->root, a->off, kind);
    V v;
    if (m) return m->v;
    if (kind == M_LHA)
    {
        v = g_l1(t, 922, t2_load(t, M_LHZ, a), 64);
        mem_put(t, a->root, a->off, kind, v, 0);
        return v;
    }
    v = v_n(nd_load(t, kind, a, s_late[late_slot(t->pc)] == t->pc));
    mem_put(t, a->root, a->off, kind, v, 0);
    return v;
}

/* what went to the FIFO so far has to be there before node k */
static void fifo_before(T2 *t, u32 k)
{
    for (; t->fifoFrom < t->nFifo; t->fifoFrom++) t->nd[t->fifoNode[t->fifoFrom]].fe = (u16)k;
}

static void chain_add(T2 *t, u32 k)
{
    t->nd[k].ord = t->chain;
    t->chain = (u16)k;
}

/* After each instruction. If r1 has gone up, a function has given its frame back: the next one has something else in that place, perhaps a variable that somebody
   writes or has read by its address. The rule about registers that are kept in a frame, see may_alias(), is not for what was there before */
static void sp_note(T2 *t)
{
    const V sp = t->g[1];
    const int here = is_sp(t, sp.n);
    if (here && sp.off <= t->spAt)
    {
        t->spAt = sp.off;
        return;
    }
    for (u32 k = 0; k < t->nMem; k++)
        if (t->mem[k].frame && (!here || t->mem[k].off < sp.off)) t->mem[k].size = 0;
    t->spAt = here ? sp.off : -0x7FFFFFFF; /* another stack: until it is back from there */
    t->oldLoads = t->nLoad;
}

/* where call k and those before it return to is not known any more */
static void calls_lost(T2 *t, u32 k)
{
    t->nCall -= ++k;
    memmove(t->callRet, t->callRet + k, t->nCall * sizeof(t->callRet[0]));
    memmove(t->callSp, t->callSp + k, t->nCall * sizeof(t->callSp[0]));
}

/* a store: is it to where the way back of a function is kept? v: the value if it is known, otherwise 0 */
static void calls_store(T2 *t, const Ad *a, u32 size, u32 v)
{
    if (a->root != t->g[1].n || a->idx) return;
    for (u32 k = t->nCall; k-- > 0;)
        if (a->off < t->callSp[k] + 8 && a->off + (s32)size > t->callSp[k] + 4)
        {
            if (size != 4 || a->off != t->callSp[k] + 4 || v != t->callRet[k]) calls_lost(t, k);
            return;
        }
}

/* a store of node v; what is known of memory afterwards */
static u32 t2_store(T2 *t, u32 kind, const Ad *a, u32 v, int frame)
{
    const u32 size = s_mem[kind].size;
    u32 k, i;
    LoadRec *s;
    if (kind == M_STFIWX || a->idx)
    {
        u32 base = a->base, idx = a->idx;
        if (!idx) idx = mat(t, v_k((u32)a->disp));
        k = nd_raw(t, ppc_x(0, 0, 0, s_mem[kind].xo, 0), S_STX, K_NONE, U_LS, L_FX, NF_STORE | NF_NEED, v, base, idx);
    }
    else k = nd_raw(t, ppc_d(s_mem[kind].op, 0, 0, (u32)a->disp), S_ST, K_NONE, U_LS, L_FX, NF_STORE | NF_NEED, v, a->base, 0);
    chain_add(t, k);
    if (kind >= M_STFS) calls_store(t, a, size, 0);
    if (a->root && !is_sp(t, a->root)) /* it may turn out to be one to the hardware */
    {
        fifo_before(t, k);
        t->nd[k].imm = (s32)t->fifoBytes;
    }
    for (i = 0; i < t->nLoad; i++)
    {
        const LoadRec *l = &t->load[i];
        Nd *d = &t->nd[l->n];
        if (!d->war && may_alias(t, a->root, a->off, size, frame && i >= t->oldLoads, l->root, l->off, l->size, l->frame)) d->war = (u16)k;
    }
    for (i = 0; i < t->nMem; i++)
    {
        MemVal *m = &t->mem[i];
        if (m->size && may_alias(t, a->root, a->off, size, frame, m->root, m->off, m->size, m->frame)) m->size = 0;
    }
    if (t->nStore >= T2_INSN + 60)
    {
        t->fail = 1;
        return k;
    }
    s = &t->store[t->nStore++];
    s->n = (u16)k;
    s->root = a->root;
    s->off = a->off;
    s->size = (u8)size;
    s->frame = (u8)frame;
    s->ex = t->lastExit;
    return k;
}

static void t2_store_g(T2 *t, u32 kind, const Ad *a, V v, int frame)
{
    t2_store(t, kind, a, mat(t, v), frame);
    calls_store(t, a, s_mem[kind].size, v_isk(v) ? (u32)v.off : 0);
    if (kind == M_STW) mem_put(t, a->root, a->off, M_LWZ, v, frame);
    else mem_put(t, a->root, a->off, kind == M_STB ? M_LBZ : M_LHZ, bits_of(t, v) <= 8u * s_mem[kind].size ? v : g_rlwinm(t, v, 0, 32 - 8 * s_mem[kind].size, 31), 0);
}

/* ---- which registers nobody asks for any more behind an exit ---- */

struct Sets
{
    u32 g, f0, f1;  /* registers */
    u32 x;          /* bits 0-7: cr0-cr7 (cr0: 0x80), 0x100 ca, 0x200 lr, 0x400 ctr */
};
enum { X_CA = 0x100, X_LR = 0x200, X_CTR = 0x400 };
static inline void sets_all(Sets *s, u32 v) { s->g = s->f0 = s->f1 = s->x = v; }
enum { RW_NEXT, RW_STOP, RW_B, RW_BC, RW_BLR, RW_BCTR };

/* The convention of the compilers: what a function need not keep nobody asks for behind its return, and what is neither kept nor an argument no function asks for.
   The first is looked after by cx_jit_t2_call(), the second is not: only for measurements */
static void sets_free(Sets *d, int call)
{
    d->g |= call ? 0x00000801u : 0x00001FE1u;  /* r0, r11: r0, r5-r12 */
    d->f0 |= call ? 0x00003E01u : 0x00003FFDu; /* f0, f9-f13: f0, f2-f13 */
    d->f1 |= 0x00003FFFu;
    d->x |= X_CA | X_LR | X_CTR | (call ? 0x87u : 0xC7u); /* cr1 tells whether there are floats among the arguments */
}

static int conv_word(const CxJit *j, u32 pc, u32 *op)
{
    const u32 phys = pc & 0x3FFFFFFFu;
    if ((pc & 3) || (pc >> 28) != 8 || phys >= CX_RAM_SIZE) return 0;
    *op = cx_load_be32((const u8 *)j->sys->bus.ram + phys);
    return 1;
}
static int t2_word(T2 *t, u32 pc, u32 *op) { return conv_word(t->j, pc, op); }

/* what an instruction reads and writes */
static int rw_slow(u32 op, Sets *r, Sets *w)
{
    const u32 o = op >> 26, d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, cc = (op >> 6) & 31, x = (op >> 1) & 0x3FF;
    const u32 D = 1u << d, A = 1u << a, B = 1u << b, C = 1u << cc, A0 = a ? A : 0;
    memset(r, 0, sizeof(*r));
    memset(w, 0, sizeof(*w));
    switch (o)
    {
    case 3: r->g = A; return RW_NEXT;
    case 14: case 15: r->g = A0; w->g = D; return RW_NEXT;
    case 7: r->g = A; w->g = D; return RW_NEXT;
    case 8: case 12: r->g = A; w->g = D; w->x = X_CA; return RW_NEXT;
    case 13: r->g = A; w->g = D; w->x = X_CA | 0x80; return RW_NEXT;
    case 10: case 11: r->g = A; w->x = 0x80u >> (d >> 2); return RW_NEXT;
    case 20: r->g = D | A; w->g = A; if (op & 1) w->x = 0x80; return RW_NEXT;
    case 21: r->g = D; w->g = A; if (op & 1) w->x = 0x80; return RW_NEXT;
    case 23: r->g = D | B; w->g = A; if (op & 1) w->x = 0x80; return RW_NEXT;
    case 24:
        if (op == 0x60000000u) return RW_NEXT; /* nop */
        /* fall through */
    case 25: case 26: case 27: r->g = D; w->g = A; return RW_NEXT;
    case 28: case 29: r->g = D; w->g = A; w->x = 0x80; return RW_NEXT;
    case 32: case 34: case 40: case 42: r->g = A0; w->g = D; return RW_NEXT;
    case 33: case 35: case 41: case 43: r->g = A; w->g = D | A; return RW_NEXT;
    case 36: case 38: case 44: r->g = A0 | D; return RW_NEXT;
    case 37: case 39: case 45: r->g = A | D; w->g = A; return RW_NEXT;
    case 46: r->g = A0; w->g = 0xFFFFFFFFu << d; return RW_NEXT;
    case 47: r->g = A0 | 0xFFFFFFFFu << d; return RW_NEXT;
    case 48: r->g = A0; w->f0 = w->f1 = D; return RW_NEXT;
    case 50: r->g = A0; w->f0 = D; return RW_NEXT;
    case 49: r->g = A; w->g = A; w->f0 = w->f1 = D; return RW_NEXT;
    case 51: r->g = A; w->g = A; w->f0 = D; return RW_NEXT;
    case 56: r->g = A0; w->f0 = w->f1 = D; return RW_NEXT;
    case 57: r->g = A; w->g = A; w->f0 = w->f1 = D; return RW_NEXT;
    case 52: case 54: r->g = A0; r->f0 = D; return RW_NEXT;
    case 60: r->g = A0; r->f0 = D; if (!(op & 0x8000)) r->f1 = D; return RW_NEXT;
    case 53: case 55: r->g = A; w->g = A; r->f0 = D; return RW_NEXT;
    case 61: r->g = A; w->g = A; r->f0 = D; if (!(op & 0x8000)) r->f1 = D; return RW_NEXT;
    case 59: /* only the operands it has: the field of one that is not there would be f0 */
        switch (x & 31)
        {
        case 18: case 20: case 21: r->f0 = A | B; break;
        case 24: case 26: r->f0 = B; break;
        case 25: r->f0 = A | C; break;
        case 28: case 29: case 30: case 31: r->f0 = A | B | C; break;
        default: return RW_STOP;
        }
        w->f0 = w->f1 = D;
        if (op & 1) w->x = 0x40;
        return RW_NEXT;
    case 4:
        if ((x & 0x1F) == 6) { r->g = A0 | B; w->f0 = w->f1 = D; if (x & 0x20) w->g = A; return RW_NEXT; }
        if ((x & 0x1F) == 7) { r->g = A0 | B; r->f0 = r->f1 = D; if (x & 0x20) w->g = A; return RW_NEXT; }
        if (x == 0 || x == 32) { r->f0 = A | B; w->x = 0x80u >> (d >> 2); return RW_NEXT; }
        if (x == 64 || x == 96) { r->f1 = A | B; w->x = 0x80u >> (d >> 2); return RW_NEXT; }
        if (x == 1014) { r->g = A0 | B; return RW_NEXT; }
        switch (x)
        {
        case 40: case 72: case 136: case 264: r->f0 = r->f1 = B; break;
        case 528: r->f0 = A | B; break;
        case 560: r->f0 = A; r->f1 = B; break;
        case 592: r->f1 = A; r->f0 = B; break;
        case 624: r->f1 = A | B; break;
        default:
            switch (x & 31)
            {
            case 10: r->f0 = A; r->f1 = B | C; break;
            case 11: r->f0 = A | C; r->f1 = B; break;
            case 12: r->f0 = A | C; r->f1 = A; break;
            case 13: r->f0 = A; r->f1 = A | C; break;
            case 14: r->f0 = A | B | C; r->f1 = A | B; break;
            case 15: r->f0 = A | B; r->f1 = A | B | C; break;
            case 18: case 20: case 21: r->f0 = r->f1 = A | B; break;
            case 24: case 26: r->f0 = r->f1 = B; break;
            case 25: r->f0 = r->f1 = A | C; break;
            case 23: case 28: case 29: case 30: case 31: r->f0 = r->f1 = A | B | C; break;
            default: return RW_STOP;
            }
        }
        w->f0 = w->f1 = D;
        if (op & 1) w->x = 0x40;
        return RW_NEXT;
    case 63:
        switch (x)
        {
        case 0: case 32: r->f0 = A | B; w->x = 0x80u >> (d >> 2); return RW_NEXT;
        case 64: w->x = 0x80u >> (d >> 2); return RW_NEXT;
        case 38: case 70: case 134: if (op & 1) w->x = 0x40; return RW_NEXT;
        case 711: r->f0 = B; if (op & 1) w->x = 0x40; return RW_NEXT;
        case 583: break;
        case 12: r->f0 = B; w->f1 = D; break;
        case 14: case 15: case 40: case 72: case 136: case 264: r->f0 = B; break;
        default:
            switch (x & 31)
            {
            case 18: case 20: case 21: r->f0 = A | B; break;
            case 25: r->f0 = A | C; break;
            case 26: r->f0 = B; break;
            case 23: case 28: case 29: case 30: case 31: r->f0 = A | B | C; break;
            default: return RW_STOP;
            }
        }
        w->f0 = D;
        if (op & 1) w->x = 0x40;
        return RW_NEXT;
    case 16: return RW_BC;
    case 18: return RW_B;
    case 19:
        switch (x)
        {
        case 16: return RW_BLR;
        case 528: return RW_BCTR;
        case 150: return RW_NEXT;
        case 0: r->x = 0x80u >> (a >> 2); w->x = 0x80u >> (d >> 2); return RW_NEXT;
        case 33: case 129: case 193: case 225: case 257: case 289: case 417: case 449: r->x = 0x80u >> (a >> 2) | 0x80u >> (b >> 2) | 0x80u >> (d >> 2); return RW_NEXT; /* the rest of the field stays */
        default: return RW_STOP;
        }
    case 31:
        switch (x)
        {
        case 10: case 8: w->x = X_CA; /* fall through */
        case 266: case 40: case 235: case 75: case 11: case 491: case 459: r->g = A | B; w->g = D; break;
        case 138: case 136: r->g = A | B; w->g = D; r->x = w->x = X_CA; break;
        case 202: case 200: case 234: case 232: r->g = A; w->g = D; r->x = w->x = X_CA; break;
        case 28: case 60: case 444: case 124: case 316: case 284: case 412: case 476: case 24: case 536: r->g = D | B; w->g = A; break;
        case 792: r->g = D | B; w->g = A; w->x = X_CA; break;
        case 824: r->g = D; w->g = A; w->x = X_CA; break;
        case 26: case 954: case 922: r->g = D; w->g = A; break;
        case 104: r->g = A; w->g = D; break;
        case 0: case 32: r->g = A | B; w->x = 0x80u >> (d >> 2); return RW_NEXT;
        case 4: r->g = A | B; return RW_NEXT;
        case 20: case 23: case 87: case 279: case 343: case 534: case 790: r->g = A0 | B; w->g = D; return RW_NEXT;
        case 55: case 119: case 311: case 375: r->g = A | B; w->g = D | A; return RW_NEXT;
        case 151: case 215: case 407: case 662: case 918: r->g = A0 | B | D; return RW_NEXT;
        case 150: r->g = A0 | B | D; w->x = 0x80; return RW_NEXT;
        case 183: case 247: case 439: r->g = A | B | D; w->g = A; return RW_NEXT;
        case 535: r->g = A0 | B; w->f0 = w->f1 = D; return RW_NEXT;
        case 567: r->g = A | B; w->g = A; w->f0 = w->f1 = D; return RW_NEXT;
        case 599: r->g = A0 | B; w->f0 = D; return RW_NEXT;
        case 631: r->g = A | B; w->g = A; w->f0 = D; return RW_NEXT;
        case 663: case 727: case 983: r->g = A0 | B; r->f0 = D; return RW_NEXT;
        case 695: case 759: r->g = A | B; w->g = A; r->f0 = D; return RW_NEXT;
        case 144: r->g = D; w->x = (op >> 12) & 0xFF; return RW_NEXT;
        case 54: case 86: case 278: case 246: case 470: case 982: case 1014: r->g = A0 | B; return RW_NEXT;
        case 598: case 854: return RW_NEXT;
        case 371: w->g = D; return RW_NEXT;
        case 339:
        {
            const u32 spr = a | b << 5;
            w->g = D;
            if (spr == 8) r->x = X_LR;
            else if (spr == 9) r->x = X_CTR;
            else if (spr == 1) r->x = X_CA;
            return RW_NEXT;
        }
        case 467:
        {
            const u32 spr = a | b << 5;
            r->g = D;
            if (spr == 8) w->x = X_LR;
            else if (spr == 9) w->x = X_CTR;
            else if (spr == 1) w->x = X_CA;
            return RW_NEXT;
        }
        case 19: r->x = 0xFF; w->g = D; return RW_NEXT;
        case 83: w->g = D; return RW_NEXT;
        default: return RW_STOP;
        }
        if (op & 1) w->x |= 0x80;
        return RW_NEXT;
    default: return RW_STOP;
    }
}

/* The same for the most, from a table that is made with the one above: which register field goes into which set */
enum
{
    RW_A = 1, RW_A0 = 2, RW_B_ = 4, RW_D = 8, RW_WD = 16, RW_WA = 32,       /* registers: read, written */
    RW_FA = 1 << 6, RW_FB = 1 << 7, RW_FC = 1 << 8, RW_FD = 1 << 9,        /* first halves of the floats read */
    RW_GA = 1 << 10, RW_GB = 1 << 11, RW_GC = 1 << 12, RW_GD = 1 << 13,    /* second halves */
    RW_WF = 1 << 14, RW_WG = 1 << 15,                                      /* both of D written */
    RW_RCA = 1 << 16, RW_WCA = 1 << 17, RW_CRD = 1 << 18, RW_RC = 1 << 19, RW_RCF = 1 << 20, RW_WC0 = 1 << 21,
    RW_GDW = 1 << 22,                                                      /* the second half of D, if both are stored */
    RW_FLOAT = RW_FA | RW_FB | RW_FC | RW_FD | RW_GA | RW_GB | RW_GC | RW_GD | RW_GDW | RW_WF | RW_WG,
    RW_MORE = 1 << 30, /* see the other table */
    RW_SLOW = 1u << 31
};
static u32 s_form[64], s_form2[4][1024]; /* by the operation; for 4, 31, 59 and 63 by the second one */
static const u32 s_bit[32] = { 1u, 1u << 1, 1u << 2, 1u << 3, 1u << 4, 1u << 5, 1u << 6, 1u << 7, 1u << 8, 1u << 9, 1u << 10, 1u << 11, 1u << 12, 1u << 13, 1u << 14, 1u << 15, 1u << 16, 1u << 17,
                               1u << 18, 1u << 19, 1u << 20, 1u << 21, 1u << 22, 1u << 23, 1u << 24, 1u << 25, 1u << 26, 1u << 27, 1u << 28, 1u << 29, 1u << 30, 1u << 31 }; /* a shift by a register is slow */

static inline void rw_put(u32 f, u32 op, Sets *r, Sets *w)
{
#define RW_IF(bit, v) ((v) & (0u - ((f & (bit)) != 0)))
    const u32 D = s_bit[op >> 21 & 31], A = s_bit[op >> 16 & 31], B = s_bit[op >> 11 & 31];
    r->g = RW_IF(RW_A, A) | RW_IF(RW_A0, A & ~1u) | RW_IF(RW_B_, B) | RW_IF(RW_D, D);
    w->g = RW_IF(RW_WD, D) | RW_IF(RW_WA, A);
    r->x = RW_IF(RW_RCA, (u32)X_CA);
    w->x = RW_IF(RW_WCA, (u32)X_CA) | RW_IF(RW_CRD, (u32)(s_bit[31 - (op >> 23 & 7)] >> 24)) | RW_IF(RW_RC, (op & 1) << 7) | RW_IF(RW_RCF, (op & 1) << 6) | RW_IF(RW_WC0, 0x80u);
    r->f0 = r->f1 = w->f0 = w->f1 = 0;
    if (f & RW_FLOAT)
    {
        const u32 C = s_bit[op >> 6 & 31];
        r->f0 = RW_IF(RW_FA, A) | RW_IF(RW_FB, B) | RW_IF(RW_FC, C) | RW_IF(RW_FD, D);
        r->f1 = RW_IF(RW_GA, A) | RW_IF(RW_GB, B) | RW_IF(RW_GC, C) | RW_IF(RW_GD, D) | (op & 0x8000 ? 0 : RW_IF(RW_GDW, D));
        w->f0 = RW_IF(RW_WF, D);
        w->f1 = RW_IF(RW_WG, D);
    }
#undef RW_IF
}

static u32 rw_form(u32 op) /* the operation alone, without its registers */
{
    const u32 cc = op >> 6 & 31, d = cc == 1 ? 9 : 1, a = cc == 2 ? 10 : 2, b = cc == 3 ? 11 : 3, base = op | d << 21 | a << 16 | b << 11;
    Sets r, w, q, u;
    u32 f = 0, k;
    if (rw_slow(base, &r, &w) != RW_NEXT) return RW_SLOW;
    f |= (r.g >> a & 1 ? RW_A : 0) | (r.g >> b & 1 ? RW_B_ : 0) | (r.g >> d & 1 ? RW_D : 0) | (w.g >> d & 1 ? RW_WD : 0) | (w.g >> a & 1 ? RW_WA : 0);
    f |= (r.f0 >> a & 1 ? RW_FA : 0) | (r.f0 >> b & 1 ? RW_FB : 0) | (r.f0 >> cc & 1 ? RW_FC : 0) | (r.f0 >> d & 1 ? RW_FD : 0);
    f |= (r.f1 >> a & 1 ? RW_GA : 0) | (r.f1 >> b & 1 ? RW_GB : 0) | (r.f1 >> cc & 1 ? RW_GC : 0) | (r.f1 >> d & 1 ? RW_GD : 0);
    f |= (w.f0 ? RW_WF : 0) | (w.f1 ? RW_WG : 0) | (r.x & X_CA ? RW_RCA : 0) | (w.x & X_CA ? RW_WCA : 0);
    rw_slow(op | d << 21 | b << 11, &q, &u);
    if (f & RW_A && !(q.g & 1)) f ^= RW_A | RW_A0;
    rw_slow(base | 0x8000, &q, &u);
    if (f & RW_GD && !(q.f1 >> d & 1)) f ^= RW_GD | RW_GDW;
    rw_slow(op | 1u << 21 | a << 16 | b << 11, &q, &w);
    rw_slow(op | 5u << 21 | a << 16 | b << 11, &q, &u);
    if ((w.x & ~u.x & 0x80) && (u.x & ~w.x & 0x40)) f |= RW_CRD;
    else if (w.x & u.x & 0x80) f |= RW_WC0;
    rw_slow(base | 1, &q, &u);
    if (u.x & ~w.x & 0x80) f |= RW_RC;
    if (u.x & ~w.x & 0x40) f |= RW_RCF;
    for (k = 0; k < 24; k++) /* is that all? */
    {
        static const u8 reg[6] = { 0, 1, 4, 13, 27, 31 };
        const u32 x = op | (u32)reg[k % 6] << 21 | (u32)reg[k * 5 / 7 % 6] << 16 | (u32)reg[(k / 6 + k) % 6] << 11 | (k & 1);
        Sets r1, w1;
        if (rw_slow(x, &r, &w) != RW_NEXT) return RW_SLOW;
        rw_put(f, x, &r1, &w1);
        if (memcmp(&r, &r1, sizeof(r)) || memcmp(&w, &w1, sizeof(w))) return RW_SLOW;
    }
    return f;
}

static void rw_init(void)
{
    static const u8 two[4] = { 4, 31, 59, 63 };
    static const u16 odd[4] = { 339, 467, 144, 19 }; /* here the registers' numbers say more than that */
    u32 k, x;
    if (s_form[14]) return;
    for (k = 0; k < 64; k++) s_form[k] = (k >= 16 && k < 20) || k == 24 ? (u32)RW_SLOW : rw_form(k << 26);
    for (k = 0; k < 4; k++)
    {
        for (x = 0; x < 1024; x++) s_form2[k][x] = rw_form((u32)two[k] << 26 | x << 1);
        s_form[two[k]] = RW_MORE | k;
    }
    for (k = 0; k < 4; k++) s_form2[1][odd[k]] = RW_SLOW;
}

static int t2_rw(u32 op, Sets *r, Sets *w)
{
    u32 f = s_form[op >> 26];
    if (f & RW_MORE) f = s_form2[f & 3][op >> 1 & 0x3FF];
    if (f & RW_SLOW)
    {
        const u32 o = op >> 26;
        if (o != 16 && o != 18) return rw_slow(op, r, w);
        sets_all(r, 0);
        sets_all(w, 0);
        return o == 16 ? RW_BC : RW_B;
    }
    rw_put(f, op, r, w);
    return RW_NEXT;
}

/* ---- code that is no compiler's ---- */

/* Who writes in assembler knows what the function he calls leaves alone, and may ask for it behind the call: so do the compilers with their own helpers that save registers.
   Therefore the code behind every call is looked at before the call is made for the first time. If it reads what sets_free() gives away before it writes it, the return of
   that function is noted here, with what has to be there. When it cannot be told where the function returns, these registers are never given away again: place 0 */
enum { CONV_MOST = 32, CONV_LOOK = 64, CONV_FORKS = 6, CONV_LEAF = 48 };
static u32 s_learned;                           /* something new since it was last written to a file */
static u32 (*s_conv)[8], s_nConv;               /* where the return is, what it keeps: g, f0, f1, x. Goes into the file with what has been learned */
static u32 s_convDrop;                          /* traces with one of these returns have to go, see T2::conv */

static u32 conv_bit(u32 at) { return 1u << ((at >> 2 ^ at >> 7 ^ at >> 12) & 31); }

/* The helpers that save registers for others end behind an access by r11. And who takes f31 out of a block of memory last of all, and not off the stack, gives a thread back all of its
   registers for numbers: the system does that when a thread wants to calculate for the first time since another one has, and none of them belongs to the one who has called */
static int conv_helper(const CxJit *j, u32 at)
{
    u32 op, a;
    if (!conv_word(j, at - 4, &op)) return 1;
    a = op >> 16 & 31;
    if ((op >> 21 == (50u << 5 | 31) || op >> 21 == (56u << 5 | 31)) && a != 1) return 1;
    if (a != 11) return 0;
    op >>= 26;
    return op == 32 || op == 36 || op == 46 || op == 47 || op == 50 || op == 54 || op == 56 || op == 60;
}

/* what the return at this place gives away */
static void conv_free(T2 *t, u32 at, Sets *d)
{
    u32 k;
    if (!s_conv || conv_helper(t->j, at)) return;
    sets_free(d, 0);
    for (k = 0; k <= s_nConv; k++)
    {
        if (k && s_conv[k][0] != at) continue;
        d->g &= ~s_conv[k][1];
        d->f0 &= ~s_conv[k][2];
        d->f1 &= ~s_conv[k][3];
        d->x &= ~s_conv[k][4];
    }
    t->conv |= conv_bit(at);
}

struct ConvLook
{
    const CxJit *j;
    Sets free, rd; /* rd: what of it is read before it is written */
    u32 budget;
};

static void conv_reads(ConvLook *c, const Sets *r, const Sets *wr)
{
    c->rd.g |= r->g & c->free.g & ~wr->g;
    c->rd.f0 |= r->f0 & c->free.f0 & ~wr->f0;
    c->rd.f1 |= r->f1 & c->free.f1 & ~wr->f1;
    c->rd.x |= r->x & c->free.x & ~wr->x;
}

static void conv_writes(Sets *wr, const Sets *w)
{
    wr->g |= w->g;
    wr->f0 |= w->f0;
    wr->f1 |= w->f1;
    wr->x |= w->x;
}

/* A function without branches: what it writes and where it returns. 0: it is none */
static int conv_leaf(const CxJit *j, u32 pc, Sets *w, u32 *at)
{
    u32 n, op;
    memset(w, 0, sizeof(*w));
    for (n = 0; n < CONV_LEAF && conv_word(j, pc, &op); n++, pc += 4)
    {
        Sets r, x;
        const int k = t2_rw(op, &r, &x);
        *at = pc;
        if (k == RW_BLR) return op == 0x4E800020u;
        if (k != RW_NEXT) return 0;
        conv_writes(w, &x);
    }
    return 0;
}

static u32 conv_target(u32 pc, u32 op)
{
    u32 to = op & 0x03FFFFFCu;
    if (to & 0x02000000u) to |= 0xFC000000u;
    return op & 2 ? to : to + pc;
}

/* The code from pc on, both ways at every branch, up to a call of a function with branches or a return: those keep to the same convention */
static void conv_walk(ConvLook *c, u32 pc, Sets wr, u32 depth)
{
    Sets r, w;
    u32 op, k, at;
    for (; c->budget && conv_word(c->j, pc, &op); pc += 4)
    {
        const u32 bo = op >> 21 & 31, bi = op >> 16 & 31, xo = op >> 1 & 0x3FF;
        c->budget--;
        k = (u32)t2_rw(op, &r, &w);
        if (k == RW_NEXT)
        {
            if (op >> 26 == 31 && xo == 19) r.x = 0; /* mfcr takes all fields along, whichever is meant */
            else if (op >> 26 == 19 && xo) r.x = bi == (op >> 11 & 31) ? 0 : 0x80u >> (bi >> 2) | 0x80u >> (op >> 13 & 7); /* crclr and the like read nothing */
            if (r.x & X_LR & ~wr.x) return; /* the next function begins: this call does not come back */
            conv_reads(c, &r, &wr);
            conv_writes(&wr, &w);
            continue;
        }
        if (k == RW_B)
        {
            if (op & 1)
            {
                if (!conv_leaf(c->j, conv_target(pc, op), &w, &at)) return;
                conv_writes(&wr, &w); /* and the rest is still there */
                wr.x |= X_LR;
            }
            else pc = conv_target(pc, op) - 4;
            continue;
        }
        if (k != RW_BC && k != RW_BLR && k != RW_BCTR) return;
        memset(&r, 0, sizeof(r));
        if (!(bo & 16)) r.x = 0x80u >> (bi >> 2);
        if (!(bo & 4) || k == RW_BCTR) r.x |= X_CTR;
        conv_reads(c, &r, &wr);
        if (op & 1 || (bo & 20) == 20) return;
        if (!(bo & 4)) wr.x |= X_CTR;
        if (k == RW_BC)
        {
            const u32 all = c->budget, half = all / 2;
            if (depth >= CONV_FORKS) return;
            c->budget = half;
            conv_walk(c, (op & 2 ? 0 : pc) + (u32)(s32)(s16)(op & 0xFFFC), wr, ++depth);
            c->budget += all - half;
        }
    }
}

/* Calls that cx_jit_t2_call() has looked at, until the game writes on code */
static struct { u32 pc, op; } s_callDone[1024];
static int s_callAny;

static void call_forget(void)
{
    if (!s_callAny) return;
    memset(s_callDone, 0, sizeof(s_callDone));
    s_callAny = 0;
}

static void call_look(CxJit *j, u32 pc, u32 op);
void cx_jit_t2_call(CxJit *j, u32 pc, u32 op)
{
    const u32 k = (pc >> 2 ^ pc >> 12) & 1023, phys = pc & 0x3FFFFFFFu;
    if (!g_cxT2 || !(g_cxT2Dead & 8) || !s_conv || (pc >> 28) != 8 || phys >= CX_RAM_SIZE) return;
    if (s_callDone[k].pc == pc && s_callDone[k].op == op) return;
    call_look(j, pc, op);
    if (!j->sys->bus.codeMap || !j->sys->bus.codeMap[phys >> 5]) return; /* nobody would say so */
    s_callDone[k].pc = pc;
    s_callDone[k].op = op;
    s_callAny = 1;
}

static void call_look(CxJit *j, u32 pc, u32 op)
{
    ConvLook c;
    Sets wr;
    u32 at = 0, row = 0, *y;
    if (op >> 26 != 19 && (op >> 26 == 18 ? conv_target(pc, op) : (op & 2 ? 0 : pc) + (u32)(s32)(s16)(op & 0xFFFC)) == pc + 4) return; /* it only wants to know where it is */
    memset(&c, 0, sizeof(c));
    memset(&wr, 0, sizeof(wr));
    c.j = j;
    c.budget = CONV_LOOK;
    sets_free(&c.free, 0);
    conv_walk(&c, pc + 4, wr, 0);
    if (!(c.rd.g | c.rd.f0 | c.rd.f1 | c.rd.x)) return;
    if (op >> 26 == 18)
    {
        const u32 to = conv_target(pc, op);
        if (conv_leaf(j, to, &wr, &at))
        {
            if (conv_helper(j, at)) return;
            for (row = 1; row <= s_nConv && s_conv[row][0] != at; row++) {}
            if (row == CONV_MOST) row = 0;
        }
        else
            for (u32 a = to; a != at; a += 4)
            {
                u32 w;
                if (!conv_word(j, a, &w)) break;
                if (w != 0x7C0802A6u) continue;
                c.rd.g &= ~1u; /* a function that gets its own way back through r0 leaves nothing in there: a compiler has seen a way the game cannot go */
                if (!(c.rd.g | c.rd.f0 | c.rd.f1 | c.rd.x)) return;
                break;
            }
    }
    y = s_conv[row];
    if (!(c.rd.g & ~y[1]) && !(c.rd.f0 & ~y[2]) && !(c.rd.f1 & ~y[3]) && !(c.rd.x & ~y[4])) return;
    if (row > s_nConv) s_nConv = row;
    if (row) y[0] = at;
    y[1] |= c.rd.g;
    y[2] |= c.rd.f0;
    y[3] |= c.rd.f1;
    y[4] |= c.rd.x;
    s_learned = 1;
    s_convDrop |= row ? conv_bit(at) : 0xFFFFFFFFu;
    CX_INFO("[t2] behind the call at %08X the game asks for %08X %08X %08X %03X: %s %08X", pc, c.rd.g, c.rd.f0, c.rd.f1, c.rd.x, row ? "kept at the return" : "kept everywhere, the function ends at", at);
}

static void range_add(T2 *t, u32 from, u32 to)
{
    u32 k, best = 0, dist = 0xFFFFFFFFu;
    if (from >= to) return;
    if (t->nRange && from >= t->range[t->rangeLast].from && to <= t->range[t->rangeLast].to) return; /* mostly it is all known */
    for (k = 0; k < t->nRange; k++)
    {
        const u32 a = t->range[k].from, b = t->range[k].to, d = from > b ? from - b : a > to ? a - to : 0;
        if (d < dist) { dist = d; best = k; }
    }
    if (t->nRange && (dist <= 64 || t->nRange == T2_RANGE))
    {
        if (dist > 4096) { t->fail = 1; return; }
        t->rangeLast = best;
        if (from < t->range[best].from) t->range[best].from = from;
        if (to > t->range[best].to) t->range[best].to = to;
        return;
    }
    t->rangeLast = t->nRange;
    t->range[t->nRange].from = from;
    t->range[t->nRange++].to = to;
}

struct Way
{
    u32 pc;
    u32 ret[4]; /* where the functions we are in return to */
    s32 sp, retSp[4]; /* r1, as in T2::callSp */
    u8 nRet, odd, r0;   /* lr is not where the function has to return to; r0 is */
    u8 nSeg, stack;     /* so many times r1 has got a value from elsewhere */
};

static void sets_and(Sets *d, const Sets *s, const Sets *u, const Sets *rd)
{
    d->g |= s->g & u->g & ~rd->g;
    d->f0 |= s->f0 & u->f0 & ~rd->f0;
    d->f1 |= s->f1 & u->f1 & ~rd->f1;
    d->x |= s->x & u->x & ~rd->x;
}

static void sets_on(Sets *rd, Sets *wr, const Sets *r, const Sets *w)
{
    rd->g |= r->g & ~wr->g; rd->f0 |= r->f0 & ~wr->f0; rd->f1 |= r->f1 & ~wr->f1; rd->x |= r->x & ~wr->x;
    wr->g |= w->g & ~rd->g; wr->f0 |= w->f0 & ~rd->f0; wr->f1 |= w->f1 & ~rd->f1; wr->x |= w->x & ~rd->x;
}

/* a piece of the way that has been looked at. 0: too many of them */
static int way_note(T2 *t, Way *y, u32 from, u32 to)
{
    if (from != to) range_add(t, from, to);
    if (y->nSeg >= T2_WAY || t->nRange > T2_RANGE - 4) return 0;
    t->way[y->nSeg].from = from;
    t->way[y->nSeg].to = to;
    memcpy(t->way[y->nSeg].ret, y->ret, sizeof(y->ret));
    t->way[y->nSeg++].nRet = y->nRet | (u32)y->odd << 8;
    return 1;
}

static int way_been(const T2 *t, const Way *y, u32 pc) /* on this way, and called from the same places */
{
    const u32 n = y->nRet | (u32)y->odd << 8;
    for (u32 k = 0; k < y->nSeg; k++)
        if (pc >= t->way[k].from && pc < t->way[k].to && t->way[k].nRet == n && !memcmp(t->way[k].ret, y->ret, 4 * y->nRet)) return 1;
    return 0;
}

/* Is the way back in r0? It is kept 4 bytes behind what r1 was at the call: only what comes from there counts, as long as nobody has stored something else
   there. A call may just jump over data, and a function may go on with another stack */
static void way_back(Way *y, u32 op, u32 wr)
{
    const u32 o = op >> 26, d = op >> 21 & 31;
    const s32 at = y->sp + (o >= 56 ? (s32)(op << 20) >> 20 : (s32)(s16)op);
    if ((op >> 16 & 31) == 1 && ((o >= 36 && o < 40) || o == 44 || o == 45 || o == 47 || (o >= 52 && o < 56) || o == 60 || o == 61))
    {
        const s32 size = o == 47 ? 4 * (32 - (s32)d) : o < 52 ? 4 : 8;
        u32 k, left;
        for (k = y->nRet; k-- > 0;)
        {
            if (at >= y->retSp[k] + 8 || at + size <= y->retSp[k] + 4) continue;
            if (o == 36 && !d && y->r0 && k + 1u == y->nRet && at == y->retSp[k] + 4) break;
            left = y->nRet - k - 1;
            memmove(y->ret, y->ret + k + 1, left * sizeof(y->ret[0]));
            memmove(y->retSp, y->retSp + k + 1, left * sizeof(y->retSp[0]));
            y->nRet = (u8)left;
            if (!left) y->odd = 1, y->r0 = 0;
            break;
        }
    }
    if (wr & 1) y->r0 = op == 0x7C0802A6u ? !y->odd : (op >> 16) == 0x8001u && y->nRet && at == y->retSp[y->nRet - 1] + 4;
    if (wr & 2) y->sp = (op >> 16) == 0x3821u || (op >> 16) == 0x9421u ? at : ++y->stack << 24;
}

/* Registers that are written before they are read whatever way the game goes from y.pc on, as far as `budget` instructions tell */
static void t2_way(T2 *t, Way y, u32 *budget, u32 depth, Sets *dead)
{
    Sets rd, wr;
    u32 from = y.pc, pc = y.pc;
    sets_all(&rd, 0);
    sets_all(&wr, 0);
    for (;;)
    {
        Sets r, w, s, u;
        u32 op, k, to;
        if (!*budget || !t2_word(t, pc, &op)) break;
        --*budget;
        k = (u32)t2_rw(op, &r, &w);
        if (k == RW_NEXT)
        {
            sets_on(&rd, &wr, &r, &w);
            way_back(&y, op, w.g);
            pc += 4;
            if (w.x & X_LR && y.odd != !((op >> 21 & 31) == 0 && y.r0))
            {
                if (!way_note(t, &y, from, pc)) { from = pc; break; }
                from = pc;
                y.odd ^= 1;
            }
            continue;
        }
        if (k == RW_B)
        {
            to = op & 0x03FFFFFCu;
            if (to & 0x02000000u) to |= 0xFC000000u;
            if (!(op & 2)) to += pc;
            pc += 4;
            if (!way_note(t, &y, from, pc)) { from = pc; break; }
            from = pc;
            if (op & 1)
            {
                if (y.nRet == 4 || to == pc) break;
                y.retSp[y.nRet] = y.sp;
                y.ret[y.nRet++] = pc;
                y.odd = y.r0 = 0;
                wr.x |= X_LR & ~rd.x;
            }
            if (way_been(t, &y, to)) goto round;
            from = pc = to;
            continue;
        }
        if (k == RW_BLR || k == RW_BCTR)
        {
            const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
            const int sure = (bo & 20) == 20;
            Way z = y;
            u32 half;
            if (!sure && (op & 1)) break;
            if (!(bo & 16)) rd.x |= s_bit[7 - (bi >> 2)] & ~wr.x;
            if (!(bo & 4) || k == RW_BCTR) rd.x |= X_CTR & ~wr.x;
            if (k == RW_BLR) rd.x |= X_LR & ~wr.x;
            pc += 4;
            if (op & 1) /* a call of anybody */
            {
                memset(&u, 0, sizeof(u));
                if (g_cxT2Dead & 16) sets_free(&u, 1);
                memset(&r, 0, sizeof(r));
                sets_on(&rd, &wr, &r, &u);
                break;
            }
            sets_all(&u, 0); /* where it goes to */
            if (k == RW_BLR && (y.odd || !y.nRet) && (g_cxT2Dead & 8)) conv_free(t, pc - 4, &u);
            if (k == RW_BLR && !y.odd && y.nRet)
            {
                if (sure)
                {
                    if (!way_note(t, &y, from, pc)) { from = pc; break; }
                    from = pc = y.ret[--y.nRet];
                    y.r0 = 0;
                    y.odd = 1; /* until its own way back comes from the stack */
                    if (way_been(t, &y, pc)) goto round;
                    continue;
                }
                if (depth < T2_FORKS && *budget >= 16)
                {
                    half = *budget / 2;
                    *budget -= half;
                    if (!way_note(t, &z, from, pc)) { *budget += half; from = pc; break; }
                    z.pc = z.ret[--z.nRet];
                    z.r0 = 0;
                    z.odd = 1;
                    t2_way(t, z, &half, depth + 1, &u);
                    *budget += half;
                }
            }
            if (sure) { sets_all(&s, 0xFFFFFFFFu); sets_and(&wr, &s, &u, &rd); break; }
            if (depth >= T2_FORKS || *budget < 8) break;
            z = y;
            if (!way_note(t, &z, from, pc)) { from = pc; break; }
            from = z.pc = pc;
            t2_way(t, z, budget, depth + 1, &s);
            sets_and(&wr, &s, &u, &rd);
            break;
        }
        if (k == RW_BC)
        {
            const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
            Way z = y;
            if (op & 1) break;
            to = (u32)(s32)(s16)(op & 0xFFFC);
            if (!(op & 2)) to += pc;
            if (!(bo & 16)) rd.x |= s_bit[7 - (bi >> 2)] & ~wr.x;
            if (!(bo & 4)) rd.x |= X_CTR & ~wr.x;
            pc += 4;
            if (depth >= T2_FORKS || *budget < 8) break;
            if (!way_note(t, &z, from, pc)) { from = pc; break; }
            from = pc;
            sets_all(&u, 0xFFFFFFFFu); /* once more round a loop: what it reads is known */
            if (!way_been(t, &z, to))
            {
                u32 half = *budget / 2;
                *budget -= half;
                z.pc = to;
                t2_way(t, z, &half, depth + 1, &u);
                *budget += half;
            }
            sets_all(&s, 0xFFFFFFFFu);
            if (!way_been(t, &z, pc))
            {
                z.pc = pc;
                t2_way(t, z, budget, depth + 1, &s);
            }
            sets_and(&wr, &s, &u, &rd);
            break;
        }
        break;
    }
    if (pc != from) range_add(t, from, pc);
    *dead = wr;
    return;
round: /* a loop without another way out: nobody reads the others any more */
    sets_all(&wr, 0xFFFFFFFFu);
    dead->g = wr.g & ~rd.g; dead->f0 = wr.f0 & ~rd.f0; dead->f1 = wr.f1 & ~rd.f1; dead->x = wr.x & ~rd.x;
}

static Sets s_endDead; /* what t2_dead() has said for the end, before the values were put where they have to be */

/* the same for an exit of the trace as it stands now, to pc */
static void t2_dead(T2 *t, u32 kind, u32 pc, Sets *dead)
{
    Way y;
    u32 k, budget = (u32)g_cxT2Look;
    memset(dead, 0, sizeof(*dead));
    if (!g_cxT2Dead) return;
    if (kind == E_REG)
    {
        if (t->regOp & 1)
        {
            if (g_cxT2Dead & 16) sets_free(dead, 1);
            dead->x &= ~(u32)X_LR; /* the way back */
        }
        else if ((t->regOp >> 1 & 0x3FF) == 16 && (g_cxT2Dead & 8)) conv_free(t, t->regPc, dead);
        return;
    }
    memset(&y, 0, sizeof(y));
    for (k = t->nCall > 4 ? t->nCall - 4 : 0; k < t->nCall; k++)
    {
        y.retSp[y.nRet] = t->callSp[k];
        y.ret[y.nRet++] = t->callRet[k];
    }
    y.pc = pc;
    y.sp = t->g[1].off;
    y.r0 = y.nRet && !t->g[0].n && (u32)t->g[0].off == y.ret[y.nRet - 1];
    y.odd = !y.nRet || t->g[R_LR].n != 0 || (u32)t->g[R_LR].off != y.ret[y.nRet - 1];
    t2_way(t, y, &budget, 0, dead);
    dead->g &= ~0x2006u; /* the stack and the two pointers to small data: an interrupt goes on with those of whoever it stops */
}

/* ---- exits ---- */

static void need_at(T2 *t, u32 n, u32 exitNode)
{
    if (n && n < N_CTX && !t->nd[n].fe) t->nd[n].fe = (u16)exitNode;
}

static void snap_add(T2 *t, Exit *e, u32 r, V v)
{
    if (t->nSnap >= T2_SNAP)
    {
        t->fail = 1;
        return;
    }
    t->snap[t->nSnap].r = (u16)r;
    t->snap[t->nSnap++].v = v;
    e->count++;
    need_at(t, v.n, e->node);
    need_at(t, hi_of(t, v.n), e->node);
}

/* The state of the game at this place, for the way out to pc. cycles: instructions done until there */
static Exit *t2_state(T2 *t, u32 kind, u32 node, u32 pc, V reg, u32 cycles)
{
    Exit *e;
    Sets dead;
    u32 r, k;
    if (t->nExit >= T2_EXIT)
    {
        t->fail = 1;
        return &t->ex[0];
    }
    e = &t->ex[t->nExit++];
    memset(e, 0, sizeof(*e));
    e->kind = (u8)kind;
    e->node = (u16)node;
    e->pc = pc;
    e->reg = reg;
    e->cycles = (u16)cycles;
    e->first = (u16)t->nSnap;
    e->fifo = t->fifoBytes;
    fifo_before(t, node);
    if (node == t->endNode) dead = s_endDead;
    else t2_dead(t, kind, pc, &dead);
    e->deadG = dead.g;
    e->deadF[0] = dead.f0;
    e->deadF[1] = dead.f1;
    e->deadX = dead.x;
    need_at(t, reg.n, node);
    for (k = 0; k < CX_JIT_GSLOTS; k++)
    {
        e->pin[k].n = N_DEAD;
        e->pin[k].off = 0;
        if (!(t->j->pinMask & s_bit[k])) continue;
        r = (u32)t->j->pin[k];
        if ((g_cxT2Dead & 2) && (r < 32 ? dead.g & s_bit[r] : r == R_LR ? dead.x & X_LR : 0)) continue;
        e->pin[k] = t->g[r].n == N_LIVE ? get(t, r) : t->g[r];
        need_at(t, e->pin[k].n, node);
    }
    for (r = 0; r < R_COUNT; r++)
    {
        if (r == R_CR || unmodified(t, r) || pin_slot(t, r) >= 0) continue;
        if (r < 32 ? dead.g & s_bit[r] : r == R_CTR ? dead.x & X_CTR : r == R_LR ? dead.x & X_LR : 0) continue;
        if (r >= R_F && (r & 1 ? dead.f1 : dead.f0) & s_bit[(r - R_F) >> 1]) continue;
        snap_add(t, e, r, t->g[r]);
    }
    if (t->caMod && !(dead.x & X_CA))
    {
        e->ca = t->ca;
        e->caMod = 1;
        if (t->ca.kind != CA_CONST && t->ca.kind != CA_LIVE) need_at(t, t->ca.n, node);
    }
    e->crMod = (u8)(t->crMod & ~dead.x);
    e->crLive = (u8)~dead.x;
    for (r = 0; r < 8; r++)
    {
        if (!(e->crMod & s_bit[7 - r])) continue;
        e->cr[r] = t->cr[r];
        for (k = 0; k < 4; k++) need_at(t, t->cr[r].b[k].n, node);
    }
    if (!(e->crMod & 0x80) && (e->crLive & 0x80)) /* cr0 has to be where it was */
    {
        e->cr[0] = t->cr[0];
        need_at(t, t->cr[0].b[0].n, node);
    }
    return e;
}

/* leave for pc if the bit is `when` */
static void t2_side(T2 *t, u32 cn, u32 bit, int when, u32 pc, u32 cycles)
{
    const u32 k = nd_raw(t, 16u << 26 | (when ? 12u : 4u) << 21 | bit << 16, S_E, K_NONE, U_BR, L_FX, NF_EXIT | NF_NEED, cn, 0, 0);
    Exit *e = t2_state(t, E_SIDE, k, pc, v_k(0), cycles);
    t->nd[k].imm = (s32)(e - t->ex);
    e->often = t->chance;
    t->chance = 0;
    chain_add(t, k);
    t->lastExit = (u16)k;
}

/* the same for a target in a register */
static void t2_side_reg(T2 *t, u32 cn, u32 bit, int when, V to, u32 cycles)
{
    const u32 k = nd_raw(t, 16u << 26 | (when ? 12u : 4u) << 21 | bit << 16, S_E, K_NONE, U_BR, L_FX, NF_EXIT | NF_NEED, cn, 0, 0);
    Exit *e = t2_state(t, E_REG, k, 0, to, cycles);
    t->nd[k].imm = (s32)(e - t->ex);
    e->often = t->chance;
    t->chance = 0;
    chain_add(t, k);
    t->lastExit = (u16)k;
}

/* Test a bit of the game's cr: which field and bit of a node, and whether it is turned round. -1: known, *turn is its value; -2: cannot be told
   by one branch */
static int bit_test(const T2 *t, Bit b, int *turn)
{
    u32 k;
    if (!b.set) { *turn = 0; return -1; }
    if (b.set == 15 || (b.n && (t->nd[b.n].flags & NF_ONE) && (b.set & 14) == 14)) { *turn = 1; return -1; }
    for (k = 0; k < 4; k++)
        if (b.set == (8u >> k)) { *turn = 0; return (int)k; }
    if (b.n && (t->nd[b.n].flags & NF_ONE))
        for (k = 0; k < 3; k++)
            if ((b.set & 14) == (14u & ~(8u >> k))) { *turn = 1; return (int)k; }
    return -2;
}

/* ---- where traces begin: that is still true when the code memory has been emptied ---- */

enum { HEAD_BITS = 13, HEAD_GONE = 1, HEAD_HW = 3, HEAD_OLD = 8, HEAD_MANY = 64, GQR_SETS = 255, GQR_MOST = GQR_SETS - CONV_MOST };

/* What the compiler saw in the registers when it made the trace, and when the game came by */
struct Head
{
    u64 low;                    /* halves of the floating point registers that fit the multiplier's second factor, see T2::low */
    u32 when;                   /* in which stretch between two times of emptying it ran last << 16 | its place among the blocks that ran there */
    u32 first;                  /* the game's first instructions there, summed up */
    u32 hw[HEAD_HW];            /* registers with an address of the hardware */
    u8 reg[HEAD_HW], gqr;       /* which ones; number of the set of GQRs, GQR_SETS: not known */
};

static u32 *s_head, s_epoch, s_nGqr;
static Head *s_info;            /* of s_head[k] */
static u8 s_told[1 << HEAD_BITS]; /* of s_head[k] too: 1: it is known which of its loads wait for the memory, see further down */
static u32 (*s_gqr)[8];
static u64 *s_ways;             /* of s_head[k] as well: which way the game goes at the branches of the trace that begins there, see T2::ways and watch_told() */
enum { WAY_ON, WAY_TAKEN, WAY_BOTH, WAY_NEW, WAY_MOST = 31 }; /* a jump by a register: ON: the trace ends there, TAKEN: it goes on at the next one of s_goals, BOTH: the trace knows by itself */
static u32 (*s_goals)[GOALS];   /* and T2::goals */

static u32 *head_at(u32 pc, int add)
{
    u32 h = (pc >> 2) * 0x9E3779B1u >> (32 - HEAD_BITS), k, *room = NULL;
    for (k = 0; k < 16; k++)
    {
        u32 *p = &s_head[(h + k) & ((1u << HEAD_BITS) - 1)];
        if (*p == pc) return p;
        if (*p <= HEAD_GONE && !room) room = p;
        if (!*p) break;
    }
    return add ? room : NULL;
}

int cx_jit_t2_known(u32 pc) { return s_head && head_at(pc, 0) != NULL; }

void cx_jit_t2_forget(u32 pc)
{
    u32 *p = s_head ? head_at(pc, 0) : NULL;
    if (p) *p = HEAD_GONE;
}

static u32 head_sum(const CxJit *j, u32 pc)
{
    const u32 phys = pc & 0x3FFFFFFFu;
    u32 sum = 1, k;
    if (phys + 32 > CX_RAM_SIZE) return 0;
    for (k = 0; k < 32; k += 4) sum = (sum << 5 | sum >> 27) ^ cx_load_be32((const u8 *)j->sys->bus.ram + phys + k);
    return sum;
}

static CX_INLINE int is_hw(u32 v) { return v >> 31 && (v >> 26 & 15) == 3; }

/* The number of the set of GQRs the game has now, GQR_SETS: there are too many */
u32 cx_jit_t2_gqrs(const CxJit *j)
{
    const u32 *now = &j->sys->cpu.spr[CX_SPR_GQR0];
    u32 k;
    if (!s_gqr) return GQR_SETS;
    for (k = 0; k < s_nGqr && memcmp(s_gqr[k], now, 32); k++) {}
    if (k == GQR_MOST) return GQR_SETS;
    if (k == s_nGqr) memcpy(s_gqr[s_nGqr++], now, 32);
    return k;
}

/* A trace has been made here, with the registers as they are */
static void head_add(const CxJit *j, u32 pc)
{
    const CxGekko *c = &j->sys->cpu;
    const u8 *fp = (const u8 *)c->ps0;
    u32 *p = head_at(pc, 1), k, n = 0;
    Head *h;
    if (!p)
    {
        /* all places are taken: the one the game has not needed for the longest time */
        const u32 at = (pc >> 2) * 0x9E3779B1u >> (32 - HEAD_BITS), all = (1u << HEAD_BITS) - 1;
        for (k = 1; k < 16; k++)
            if (s_info[(at + k) & all].when < s_info[(at + n) & all].when) n = k;
        p = &s_head[(at + n) & all];
        n = 0;
    }
    h = &s_info[p - s_head];
    if (*p != pc)
    {
        memset(h, 0, sizeof(*h));
        *p = pc;
        s_told[p - s_head] = 0;
        s_ways[p - s_head] = 0;
        memset(s_goals[p - s_head], 0, sizeof(*s_goals));
        s_learned = 1;
    }
    h->first = head_sum(j, pc);
    h->low = 0;
    for (k = 0; k < 64; k++)
    {
        u32 v;
        memcpy(&v, fp + 8 * k + 4, 4);
        if (!(v & 0x0FFFFFFFu)) h->low |= 1ull << k;
    }
    for (k = 0; k < 33 && n < HEAD_HW; k++)
    {
        const u32 v = k < 32 ? c->gpr[k] : c->lr;
        if (!is_hw(v)) continue;
        h->hw[n] = v;
        h->reg[n++] = (u8)k;
    }
    while (n < HEAD_HW) h->reg[n++] = 0xFF;
    h->gqr = (u8)cx_jit_t2_gqrs(j);
}

/* ---- which way the game usually goes ---- */

struct Bias { u32 pc; u16 yes, no; };
struct Indirect { u32 pc, to[3]; u16 n[3], all; };
enum { BIAS_BITS = 14, IND_BITS = 12, BIAS_FEW = 3, BIAS_AGE = 16 };
static Bias *s_bias;
static Indirect *s_ind;

static Bias *bias_at(u32 pc, int add)
{
    u32 h = (pc >> 2) * 0x9E3779B1u >> (32 - BIAS_BITS), k;
    Bias *few = NULL;
    for (k = 0; k < 8; k++)
    {
        Bias *b = &s_bias[(h + k) & ((1u << BIAS_BITS) - 1)];
        if (b->pc == pc) return b;
        if (!b->pc)
        {
            if (!add) return NULL;
            b->pc = pc;
            return b;
        }
        if (!few || b->yes + b->no < few->yes + few->no) few = b;
    }
    if (!add) return NULL;
    /* all places are taken: who comes by seldom makes room, little by little */
    if (few->yes + few->no > BIAS_FEW)
    {
        few->yes >>= 1;
        few->no >>= 1;
        return NULL;
    }
    few->pc = pc;
    few->yes = few->no = 0;
    return few;
}

static void ind_half(Indirect *i)
{
    i->all >>= 1;
    for (u32 k = 0; k < 3; k++) i->n[k] >>= 1;
}

static Indirect *ind_at(u32 pc, int add)
{
    u32 h = (pc >> 2) * 0x9E3779B1u >> (32 - IND_BITS), k;
    Indirect *few = NULL;
    for (k = 0; k < 8; k++)
    {
        Indirect *b = &s_ind[(h + k) & ((1u << IND_BITS) - 1)];
        if (b->pc == pc) return b;
        if (!b->pc)
        {
            if (!add) return NULL;
            b->pc = pc;
            return b;
        }
        if (!few || b->all < few->all) few = b;
    }
    if (!add) return NULL;
    if (few->all > BIAS_FEW)
    {
        ind_half(few);
        return NULL;
    }
    memset(few, 0, sizeof(*few));
    few->pc = pc;
    return few;
}

/* What the game did long ago is to count less than what it does from now on */
static void bias_age(void)
{
    u32 k;
    for (k = 0; k < 1u << BIAS_BITS; k++)
        for (; s_bias[k].yes + s_bias[k].no > BIAS_AGE; s_bias[k].no >>= 1) s_bias[k].yes >>= 1;
    for (k = 0; k < 1u << IND_BITS; k++)
        while (s_ind[k].all > BIAS_AGE) ind_half(&s_ind[k]);
}

static void t2_learn(u32 pc, u32 op, u32 next)
{
    const u32 o = op >> 26;
    if (o == 16)
    {
        Bias *b;
        if (((op >> 21) & 0x14) == 0x14) return;
        b = bias_at(pc, 1);
        if (!b) return;
        if (next != pc + 4) b->yes++;
        else b->no++;
        if ((b->yes | b->no) & 0x8000) b->yes >>= 1, b->no >>= 1;
    }
    else if (o == 19 && (((op >> 1) & 0x3FF) == 16 || ((op >> 1) & 0x3FF) == 528))
    {
        if (((op >> 21) & 0x14) != 0x14) /* it may go on: that is a branch as well */
        {
            Bias *b = bias_at(pc, 1);
            if (b)
            {
                if (next != pc + 4) b->yes++;
                else b->no++;
                if ((b->yes | b->no) & 0x8000) b->yes >>= 1, b->no >>= 1;
            }
            if (next == pc + 4) return;
        }
        Indirect *i = ind_at(pc, 1);
        u32 k;
        if (!i) return;
        for (k = 0; k < 3 && i->n[k] && i->to[k] != next; k++) {}
        if (k == 3)
        {
            k = 2;
            if (i->n[2]) i->n[2]--;
            if (!i->n[2]) i->to[2] = next, i->n[2] = 1;
        }
        else
        {
            i->to[k] = next;
            i->n[k]++;
            if (k && i->n[k] > i->n[k - 1])
            {
                const u32 a = i->to[k], n = i->n[k];
                i->to[k] = i->to[k - 1]; i->n[k] = i->n[k - 1];
                i->to[k - 1] = a; i->n[k - 1] = (u16)n;
            }
        }
        if (++i->all & 0x8000) ind_half(i);
    }
}

/* ---- the game's instructions ---- */

static int mask_of(u32 m, u32 *mb, u32 *me) /* the ends of a mask without a gap */
{
    u32 a, b;
    if (!m) return 0;
    if (m == 0xFFFFFFFFu) { *mb = 0; *me = 31; return 1; }
    if ((m & 1) && (m >> 31)) /* around the end */
    {
        const u32 i = ~m;
        a = (u32)__builtin_clz(i);
        b = 31 - (u32)__builtin_ctz(i);
        if (((0xFFFFFFFFu >> a) & (0xFFFFFFFFu << (31 - b))) != i) return 0;
        *mb = b + 1;
        *me = a - 1;
        return 1;
    }
    a = (u32)__builtin_clz(m);
    b = 31 - (u32)__builtin_ctz(m);
    if (((0xFFFFFFFFu >> a) & (0xFFFFFFFFu << (31 - b))) != m) return 0;
    *mb = a;
    *me = b;
    return 1;
}

static V g_and_k(T2 *t, V s, u32 m)
{
    u32 mb, me;
    if (v_isk(s)) return v_k((u32)s.off & m);
    if (!m) return v_k(0);
    if (mask_of(m, &mb, &me)) return g_rlwinm(t, s, 0, mb, me);
    return g_l(t, 28, s, v_k(m), m >> 31 ? bits_of(t, s) : 32 - (u32)__builtin_clz(m)); /* such a mask lets the upper half through */
}

static u32 max2(u32 a, u32 b) { return a > b ? a : b; }
static u32 min2(u32 a, u32 b) { return a < b ? a : b; }

static V g_logic(T2 *t, u32 xo, V s, V b)
{
    if (v_isk(s) && v_isk(b))
    {
        const u32 x = (u32)s.off, y = (u32)b.off;
        switch (xo)
        {
        case 28: return v_k(x & y);
        case 60: return v_k(x & ~y);
        case 124: return v_k(~(x | y));
        case 444: return v_k(x | y);
        case 412: return v_k(x | ~y);
        case 476: return v_k(~(x & y));
        case 284: return v_k(~(x ^ y));
        default: return v_k(x ^ y);
        }
    }
    if (xo == 28 && v_isk(b)) return g_and_k(t, s, (u32)b.off);
    if (xo == 28 && v_isk(s)) return g_and_k(t, b, (u32)s.off);
    if (xo == 60 && v_isk(b)) return g_and_k(t, s, ~(u32)b.off);
    if ((xo == 444 || xo == 316) && v_isk(s)) { const V z = s; s = b; b = z; }
    if ((xo == 444 || xo == 316) && v_isk(b))
    {
        const u32 k = (u32)b.off;
        if (!k) return s;
        if (xo == 316 && k == 1 && is_bit(t, s))
        {
            const Bit c = { t->nd[s.n].a[0], (u16)(14 & ~t->nd[s.n].imm) };
            V v;
            if (bit_value(t, c, &v)) return v;
        }
        if (!(k >> 16)) return g_imm(t, xo == 444 ? 24 : 26, s, k, max2(bits_of(t, s), 16));
        if (!(k & 0xFFFF)) return g_imm(t, xo == 444 ? 25 : 27, s, k >> 16, max2(bits_of(t, s), 32));
    }
    {
        const u32 x = bits_of(t, s), y = bits_of(t, b);
        const u32 bits = xo == 28 ? min2(x, y) : xo == 60 ? x : xo == 444 || xo == 316 ? max2(x, y) : 64;
        return g_l(t, xo, s, b, bits);
    }
}

static V g_srawi(T2 *t, V s, u32 sh)
{
    if (v_isk(s)) return v_k((u32)(s.off >> sh));
    return v_n(nd_pure(t, ppc_x(0, 0, sh, 824, 0), S_L, K_G, U_FX, L_FX, 0, mat(t, s), 0, 0, 64));
}

/* Does this place on the stack belong to a function the trace has gone into? Then what that one finds in the registers it has to keep belongs to whoever has
   called it: all it can do with them is to put them away. A trace that begins in the middle of a function knows nothing of the kind: it may be a variable of
   that function, which goes to the stack because somebody else is told where it lies there and changes it */
static int from_entry(const T2 *t, s32 off) { return off < (t->entered ? 0 : t->nCall ? t->callSp[0] : -0x7FFFFFFF); }

static int sp_store_frame(const T2 *t, const Ad *a, u32 r)
{
    return is_sp(t, a->root) && ((r >= 14 && r < 32) || r == R_LR) && unmodified(t, r) && from_entry(t, a->off);
}

/* LR was put into a general register by mflr: is it still the value the function was called with? */
static int is_live_lr(const T2 *t, V v) { return t->live[R_LR] && v.n == t->live[R_LR] && !v.off; }

static int t2_fifo_store(T2 *t, u32 kind, V v, u32 fn);

static int t2_mem_int(T2 *t, u32 kind, u32 d, u32 a, int indexed, u32 b, int update)
{
    Ad ad;
    V ea;
    int r;
    const V x = a ? get(t, a) : v_k(0);
    if (indexed)
    {
        const V y = get(t, b);
        ea = g_add(t, x, y);
        r = t2_addr_x(t, x, y, 0, &ad);
    }
    else
    {
        ea = v_add(x, (u32)(s32)(s16)b);
        r = t2_addr(t, ea, 0, &ad);
    }
    if (r == AD_FIFO && kind >= M_STB && !update) return t2_fifo_store(t, kind, get(t, d), 0);
    if (r != AD_OK) return 0;
    if (kind < M_STB)
    {
        const V v = t2_load(t, kind, &ad);
        set(t, d, v);
    }
    else
    {
        const V v = get(t, d);
        t2_store_g(t, kind, &ad, v, kind == M_STW && (sp_store_frame(t, &ad, d) || (is_sp(t, ad.root) && is_live_lr(t, v))));
    }
    if (update) set(t, a, ea);
    return 1;
}

static int t2_multiple(T2 *t, u32 d, u32 a, u32 imm, int store)
{
    const V x = a ? get(t, a) : v_k(0);
    V v[32];
    Ad ad;
    u32 r;
    if (!store && a >= d && a) return 0;
    if (!store && d <= 1) return 0;
    for (r = d; r < 32; r++) /* all of them or none */
        if (t2_addr(t, v_add(x, (u32)(s32)(s16)imm + 4 * (r - d)), 0, &ad) != AD_OK) return 0;
    for (r = d; r < 32; r++)
    {
        t2_addr(t, v_add(x, (u32)(s32)(s16)imm + 4 * (r - d)), 0, &ad);
        if (store) t2_store_g(t, M_STW, &ad, get(t, r), sp_store_frame(t, &ad, r));
        else v[r] = t2_load(t, M_LWZ, &ad);
    }
    if (!store)
        for (r = d; r < 32; r++) set(t, r, v[r]);
    return 1;
}

static Bit cr_bit(T2 *t, u32 b)
{
    cr_live(t, b >> 2);
    return t->cr[b >> 2].b[b & 3];
}

static void cr_put(T2 *t, u32 b, u32 n, u32 set)
{
    cr_live(t, b >> 2);
    t->cr[b >> 2].b[b & 3].n = (u16)n;
    t->cr[b >> 2].b[b & 3].set = (u16)set;
    t->crMod |= (u8)(0x80u >> (b >> 2));
}

static int t2_crlogic(T2 *t, u32 op)
{
    const u32 d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, xo = (op >> 1) & 0x3FF;
    Bit x, y;
    u32 n, s;
    if (a == b && xo == 193) { cr_put(t, d, 0, 0); return 1; }
    if (a == b && xo == 289) { cr_put(t, d, 0, 15); return 1; }
    x = cr_bit(t, a);
    y = cr_bit(t, b);
    if (x.n && y.n && x.n != y.n) return 0;
    n = x.n ? x.n : y.n;
    if (n && x.set != y.set && !(t->nd[n].flags & NF_ONE)) return 0;
    if (!n) return 0;
    switch (xo)
    {
    case 257: s = x.set & y.set; break;
    case 129: s = x.set & ~(u32)y.set; break;
    case 289: s = ~((u32)x.set ^ y.set); break;
    case 225: s = ~((u32)x.set & y.set); break;
    case 33: s = ~((u32)x.set | y.set); break;
    case 449: s = x.set | y.set; break;
    case 417: s = x.set | ~(u32)y.set; break;
    default: s = x.set ^ y.set; break;
    }
    s &= 15;
    if (!(t->nd[n].flags & NF_ONE) && (s & (s - 1))) return 0;
    if (!s || s == 15 || ((t->nd[n].flags & NF_ONE) && !(s & 14))) cr_put(t, d, 0, s == 15 ? 15 : 0);
    else if ((t->nd[n].flags & NF_ONE) && (s & 14) == 14) cr_put(t, d, 0, 15);
    else cr_put(t, d, n, s);
    return 1;
}

static int t2_fp(T2 *t, u32 op, u32 pc);

enum { T2_NO, T2_GO, T2_END };

static void rc_cr0(T2 *t, u32 op, u32 r)
{
    if (op & 1) cmp_imm(t, 0, get(t, r), 0, 0);
}

/* A new MSR: only EE and RI may change, everything else is a matter for C. So is an interrupt that has been waiting for EE */
static int t2_mtmsr(T2 *t, V v, u32 pc)
{
    const V old = get(t, R_MSR);
    const u32 o = mat(t, old), n = mat(t, v), eeOff = 21u << 26 | 17u << 6 | 15u << 1;
    const Nd *d = &t->nd[n];
    t->msrUsed = 1;
    if (t->j->eeHook) return 0;
    if (n != o && n == t->eeSel && o == t->eeOld)
    {
        const u32 e = nd_pure(t, ppc_d(32, 0, JR_CPU, (u32)OFFG(exceptions)), S_0, K_G, U_LS, L_LD, 0, 0, 0, 0, 32);
        const V bad = g_l(t, t->eeOn ? 28 : 60, v_n(e), v_n(t->eeMask), 32);
        t2_side(t, nd_raw(t, ppc_d(11, 0, 0, 0), S_C, K_C, U_FX, L_FX, NF_ONE, mat(t, bad), 0, 0), PPC_EQ, 0, pc, t->nInsn);
    }
    else if (n != o && !(d->shape == S_L && d->w == eeOff && d->a[0] == o)) /* switching EE off is always possible */
    {
        const int eeOn = d->shape == S_L && d->w == ppc_d(24, 0, 0, CX_MSR_EE) && d->a[0] == o;
        const u32 e = nd_pure(t, ppc_d(32, 0, JR_CPU, (u32)OFFG(exceptions)), S_0, K_G, U_LS, L_LD, 0, 0, 0, 0, 32);
        V bad = v_n(e);
        if (!eeOn)
        {
            const V x = g_rlwinm(t, g_rlwinm(t, g_l(t, 316, v_n(n), v_n(o), 32), 0, 17, 15), 0, 31, 29);
            const V m = g_sub(t, v_k(0), g_rlwinm(t, v_n(n), 17, 31, 31));
            bad = g_l(t, 444, x, g_l(t, 28, v_n(e), m, 32), 64);
        }
        t2_side(t, nd_raw(t, ppc_d(11, 0, 0, 0), S_C, K_C, U_FX, L_FX, NF_ONE, mat(t, bad), 0, 0), PPC_EQ, 0, pc, t->nInsn);
    }
    set(t, R_MSR, v_n(n));
    return 1;
}

/* one instruction that does not branch. 0: not possible, and nothing has changed */
static int t2_int(T2 *t, u32 pc, u32 op)
{
    const u32 o = op >> 26, d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, x = (op >> 1) & 0x3FF, uimm = op & 0xFFFF;
    const s32 simm = (s32)(s16)uimm;
    Sets r, w;
    if (pc == t->skipPc)
    {
        t->skipPc = 0;
        if (o == 21) rc_cr0(t, op, a);
        return 1;
    }
    if (o != 14 && o != 37 && t2_rw(op, &r, &w) == RW_NEXT && (w.g & 2)) return 0; /* the stack pointer from elsewhere */
    if ((o == 14 && d == 1 && a != 1) || (o == 37 && a == 1 && d != 1)) return 0;
    if (o == 15 && d == 1) return 0;
    switch (o)
    {
    case 14: set(t, d, v_add(a ? get(t, a) : v_k(0), (u32)simm)); return 1;
    case 15: set(t, d, v_add(a ? get(t, a) : v_k(0), uimm << 16)); return 1;
    case 7: set(t, d, g_mulli(t, get(t, a), simm)); return 1;
    case 12: case 13:
    {
        const V s = get(t, a);
        if (v_isk(s)) ca_set(t, CA_CONST, 0, (s32)((u64)(u32)s.off + (u64)(u32)simm >> 32));
        else if (!simm) ca_set(t, CA_CONST, 0, 0);
        else ca_set(t, CA_ADDI, mat(t, s), simm);
        set(t, d, v_add(s, (u32)simm));
        if (o == 13) cmp_imm(t, 0, get(t, d), 0, 0);
        return 1;
    }
    case 8:
    {
        const V s = get(t, a);
        if (simm == 32767) return 0;
        if (v_isk(s)) ca_set(t, CA_CONST, 0, (s32)((u64)(u32)~s.off + (u64)(u32)simm + 1 >> 32));
        else if (simm == -1) ca_set(t, CA_CONST, 0, 1);
        else ca_set(t, CA_ADDI, mat(t, g_l(t, 124, s, s, 64)), simm + 1);
        set(t, d, g_sub(t, v_k((u32)simm), s));
        return 1;
    }
    case 10: cmp_imm(t, d >> 2, get(t, a), (s32)uimm, 1); return 1;
    case 11: cmp_imm(t, d >> 2, get(t, a), simm, 0); return 1;
    case 20:
    {
        const u32 mb = (op >> 6) & 31, me = (op >> 1) & 31, m = mask32(mb, me);
        const V old = get(t, a), s = get(t, d);
        if (v_isk(old) && v_isk(s)) set(t, a, v_k(((u32)old.off & ~m) | (rot32((u32)s.off, b) & m)));
        else if (v_isk(old) && !((u32)old.off & ~m)) set(t, a, g_rlwinm(t, s, b, mb, me));
        else
        {
            const u32 bits = mb <= me ? max2(bits_of(t, old), 32 - mb) : 64;
            const u32 k0 = mat(t, old), k1 = mat(t, s);
            set(t, a, v_n(nd_pure(t, 20u << 26 | b << 11 | mb << 6 | me << 1, S_I, K_G, U_FX, L_FX, NF_TIED, k0, k1, 0, bits)));
        }
        rc_cr0(t, op, a);
        return 1;
    }
    case 21:
        set(t, a, g_rlwinm(t, get(t, d), b, (op >> 6) & 31, (op >> 1) & 31));
        rc_cr0(t, op, a);
        return 1;
    case 23:
    {
        const u32 mb = (op >> 6) & 31, me = (op >> 1) & 31;
        const V s = get(t, d), n = get(t, b);
        if (v_isk(n)) set(t, a, g_rlwinm(t, s, (u32)n.off & 31, mb, me));
        else
        {
            const u32 k0 = mat(t, s), k1 = mat(t, n);
            set(t, a, v_n(nd_pure(t, 23u << 26 | mb << 6 | me << 1, S_LX, K_G, U_FX, L_SLOW, 0, k0, k1, 0, mb <= me ? 32 - mb : 64)));
        }
        rc_cr0(t, op, a);
        return 1;
    }
    case 24: set(t, a, g_logic(t, 444, get(t, d), v_k(uimm))); return 1;
    case 25: set(t, a, g_logic(t, 444, get(t, d), v_k(uimm << 16))); return 1;
    case 26: set(t, a, g_logic(t, 316, get(t, d), v_k(uimm))); return 1;
    case 27: set(t, a, g_logic(t, 316, get(t, d), v_k(uimm << 16))); return 1;
    case 28: case 29:
        set(t, a, g_and_k(t, get(t, d), o == 28 ? uimm : uimm << 16));
        cmp_imm(t, 0, get(t, a), 0, 0);
        return 1;
    case 32: return t2_mem_int(t, M_LWZ, d, a, 0, uimm, 0);
    case 33: return !a || a == d ? 0 : t2_mem_int(t, M_LWZ, d, a, 0, uimm, 1);
    case 34: return t2_mem_int(t, M_LBZ, d, a, 0, uimm, 0);
    case 35: return !a || a == d ? 0 : t2_mem_int(t, M_LBZ, d, a, 0, uimm, 1);
    case 40: return t2_mem_int(t, M_LHZ, d, a, 0, uimm, 0);
    case 41: return !a || a == d ? 0 : t2_mem_int(t, M_LHZ, d, a, 0, uimm, 1);
    case 42: return t2_mem_int(t, M_LHA, d, a, 0, uimm, 0);
    case 43: return !a || a == d ? 0 : t2_mem_int(t, M_LHA, d, a, 0, uimm, 1);
    case 36: return t2_mem_int(t, M_STW, d, a, 0, uimm, 0);
    case 37: return !a ? 0 : t2_mem_int(t, M_STW, d, a, 0, uimm, 1);
    case 38: return t2_mem_int(t, M_STB, d, a, 0, uimm, 0);
    case 39: return !a ? 0 : t2_mem_int(t, M_STB, d, a, 0, uimm, 1);
    case 44: return t2_mem_int(t, M_STH, d, a, 0, uimm, 0);
    case 45: return !a ? 0 : t2_mem_int(t, M_STH, d, a, 0, uimm, 1);
    case 46: return t2_multiple(t, d, a, uimm, 0);
    case 47: return t2_multiple(t, d, a, uimm, 1);
    case 4: case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: case 56: case 57: case 59: case 60: case 61: case 63:
        return t2_fp(t, op, pc);
    case 19:
        switch (x)
        {
        case 150: return 1;
        case 0:
        {
            const u32 fd = d >> 2, fs = a >> 2;
            if (fd == fs) return 1;
            cr_live(t, fs);
            t->cr[fd] = t->cr[fs];
            t->crMod |= (u8)(0x80u >> fd);
            return 1;
        }
        case 257: case 129: case 289: case 225: case 33: case 449: case 417: case 193: return t2_crlogic(t, op);
        default: return 0;
        }
    case 31: break;
    default: return 0;
    }
    switch (x)
    {
    case 266: set(t, d, g_add(t, get(t, a), get(t, b))); break;
    case 40: set(t, d, g_sub(t, get(t, b), get(t, a))); break;
    case 104: set(t, d, g_sub(t, v_k(0), get(t, a))); break;
    case 235:
    {
        const V s = get(t, a), u = get(t, b);
        if (v_isk(u) && fits16(u.off)) set(t, d, g_mulli(t, s, u.off));
        else if (v_isk(s) && fits16(s.off)) set(t, d, g_mulli(t, u, s.off));
        else set(t, d, g_x(t, 235, s, u, 64, L_MUL));
        break;
    }
    case 75: set(t, d, g_x(t, 75, get(t, a), get(t, b), 64, L_MUL)); break;
    case 11: set(t, d, g_x(t, 11, get(t, a), get(t, b), 64, L_MUL)); break;
    case 10: case 138: case 202: case 234: case 8: case 136: case 200: /* everything with a carry: a sum of 64 bits */
    {
        V p = get(t, a), q = v_k(0), c = v_k(0);
        u32 s;
        if (x == 10 || x == 138 || x == 8 || x == 136) q = get(t, b);
        if (x == 138 || x == 202 || x == 234 || x == 136 || x == 200) c = ca_value(t, &t->ca);
        if (x == 8 || x == 136 || x == 200) p = v_isk(p) ? v_k(~(u32)p.off) : g_l(t, 124, p, p, 64);
        if (x == 234) q = v_n(nd_pure(t, ppc_md(0, 0, 0, 32, 0), S_L, K_G, U_FX, L_FX, 0, mat(t, v_k(0xFFFFFFFFu)), 0, 0, 32));
        p = v_n(mat(t, g_clean(t, v_n(mat(t, p)))));
        s = p.n;
        if (!v_isk(q) || q.off)
        {
            q = v_n(mat(t, g_clean(t, v_n(mat(t, q)))));
            s = nd_wide(t, nd_pure(t, ppc_x(0, 0, 0, 266, 0), S_X, K_G, U_FX, L_FX, NF_WIDE, p.n, q.n, 0, 64));
        }
        if (x == 8) s = nd_pure(t, ppc_d(14, 0, 0, 1), S_D, K_G, U_FX, L_FX, NF_WIDE, s, 0, 0, 64);
        else if (c.n || c.off) s = nd_pure(t, ppc_x(0, 0, 0, 266, 0), S_X, K_G, U_FX, L_FX, NF_WIDE, s, mat(t, c), 0, 64);
        ca_set(t, CA_SUM, s, 0);
        set(t, d, v_n(s));
        break;
    }
    case 444:
        if (d == b)
        {
            set(t, a, get(t, d));
            rc_cr0(t, op, a);
            return 1;
        }
        /* fall through */
    case 28: case 60: case 124: case 412: case 476: case 284: case 316:
        set(t, a, g_logic(t, x, get(t, d), get(t, b)));
        rc_cr0(t, op, a);
        return 1;
    case 24: case 536:
    {
        const V s = get(t, d), n = get(t, b);
        if (v_isk(n))
        {
            const u32 sh = (u32)n.off & 63;
            if (sh > 31) set(t, a, v_k(0));
            else if (!sh) set(t, a, s);
            else set(t, a, x == 24 ? g_rlwinm(t, s, sh, 0, 31 - sh) : g_rlwinm(t, s, 32 - sh, sh, 31));
        }
        else set(t, a, g_l(t, x, s, n, x == 536 ? min2(32, bits_of(t, s)) : 32, L_SLOW));
        rc_cr0(t, op, a);
        return 1;
    }
    case 954: case 922:
    {
        const V s = get(t, d);
        if (v_isk(s)) set(t, a, v_k((u32)(x == 954 ? (s32)(s8)s.off : (s32)(s16)s.off)));
        else if (bits_of(t, s) <= (x == 954 ? 7u : 15u)) set(t, a, s);
        else set(t, a, g_l1(t, x, s, 64));
        rc_cr0(t, op, a);
        return 1;
    }
    case 26:
    {
        const V s = get(t, d);
        if (v_isk(s)) set(t, a, v_k(s.off ? (u32)__builtin_clz((u32)s.off) : 32));
        else set(t, a, g_l1(t, 26, s, 6));
        rc_cr0(t, op, a);
        return 1;
    }
    case 824:
    {
        const V s = get(t, d);
        if (v_isk(s)) ca_set(t, CA_CONST, 0, s.off < 0 && b && ((u32)s.off << (32 - b)));
        else if (!b) ca_set(t, CA_CONST, 0, 0);
        else ca_set(t, CA_SRAWI, mat(t, s), (s32)b);
        set(t, a, g_srawi(t, s, b));
        rc_cr0(t, op, a);
        return 1;
    }
    case 0: cmp_reg(t, d >> 2, get(t, a), get(t, b), 0); return 1;
    case 32: cmp_reg(t, d >> 2, get(t, a), get(t, b), 1); return 1;
    case 339:
    {
        const u32 spr = a | b << 5;
        if (spr != 8 && spr != 9) return 0;
        set(t, d, get(t, spr == 8 ? R_LR : R_CTR));
        return 1;
    }
    case 467:
    {
        const u32 spr = a | b << 5;
        if (spr != 8 && spr != 9) return 0;
        set(t, spr == 8 ? R_LR : R_CTR, get(t, d));
        return 1;
    }
    case 23: return t2_mem_int(t, M_LWZ, d, a, 1, b, 0);
    case 55: return !a || a == d ? 0 : t2_mem_int(t, M_LWZ, d, a, 1, b, 1);
    case 87: return t2_mem_int(t, M_LBZ, d, a, 1, b, 0);
    case 119: return !a || a == d ? 0 : t2_mem_int(t, M_LBZ, d, a, 1, b, 1);
    case 279: return t2_mem_int(t, M_LHZ, d, a, 1, b, 0);
    case 311: return !a || a == d ? 0 : t2_mem_int(t, M_LHZ, d, a, 1, b, 1);
    case 343: return t2_mem_int(t, M_LHA, d, a, 1, b, 0);
    case 375: return !a || a == d ? 0 : t2_mem_int(t, M_LHA, d, a, 1, b, 1);
    case 151: return t2_mem_int(t, M_STW, d, a, 1, b, 0);
    case 183: return !a ? 0 : t2_mem_int(t, M_STW, d, a, 1, b, 1);
    case 215: return t2_mem_int(t, M_STB, d, a, 1, b, 0);
    case 247: return !a ? 0 : t2_mem_int(t, M_STB, d, a, 1, b, 1);
    case 407: return t2_mem_int(t, M_STH, d, a, 1, b, 0);
    case 439: return !a ? 0 : t2_mem_int(t, M_STH, d, a, 1, b, 1);
    case 278: case 246: case 598: case 854: return 1;
    case 83:
        t->msrUsed = 1;
        set(t, d, get(t, R_MSR));
        return 1;
    case 146: return t2_mtmsr(t, get(t, d), pc);
    case 19: /* one bit of cr is what the game wants to know */
    {
        u32 op2;
        V v;
        if (d == 1 || !t2_word(t, pc + 4, &op2) || op2 >> 26 != 21 || (op2 >> 21 & 31) != d || (op2 >> 16 & 31) != d || (op2 >> 1 & 0x3FF) != (31u << 5 | 31) || cx_jit_fm_learned(t->j, pc + 4)) return 0;
        if (!bit_value(t, cr_bit(t, ((op2 >> 11 & 31) + 31) & 31), &v)) return 0;
        set(t, d, v);
        t->skipPc = pc + 4;
        return 1;
    }
    case 459: case 491:
    {
        const V s = get(t, a), q = get(t, b);
        if (v_isk(q))
        {
            if (!q.off || (x == 491 && q.off == -1)) return 0;
        }
        else t2_side(t, nd_raw(t, ppc_d(10, 0, 0, x == 491), S_C, K_C, U_FX, L_FX, NF_ONE, mat(t, x == 491 ? v_add(q, 1) : q), 0, 0), PPC_GT, 0, pc, t->nInsn);
        set(t, d, g_x(t, x, s, q, 64, L_DIV));
        break;
    }
    case 535: case 567: case 599: case 631: case 663: case 695: case 727: case 759: case 983: return t2_fp(t, op, pc);
    default: return 0; /* with OE as well */
    }
    if (op & 1) cmp_imm(t, 0, get(t, d), 0, 0);
    return 1;
}

/* ---- floating point ---- */

/* The game's registers have two halves, each a value of its own here. Whoever writes single precision with an instruction for one number
   writes the same into both. What such an instruction gives, or a load of a float, is exactly a number of single precision: NF_SGL. */

static int fp_ok(T2 *t) /* the first stage's shortest ways, or none */
{
    const CxJit *j = t->j;
    const CxGekko *c = t->c;
    if (t->fpUsed) return 1;
    if (j->fpscrGuards || c->fastFpu != 2 || g_cxFprf || !j->fpEnNative || j->fpCtx || j->fastMul || (j->niFlush && (c->fpscr & 4)) || !(c->msr & CX_MSR_FP)) return 0;
    t->fpUsed = 1;
    return 1;
}

static u32 f_get(T2 *t, u32 r, u32 h) { return get(t, R_F + 2 * r + h).n; }
static void f_set(T2 *t, u32 r, u32 h, u32 n) { set(t, R_F + 2 * r + h, v_n(n)); }
static void f_both(T2 *t, u32 r, u32 n)
{
    f_set(t, r, 0, n);
    f_set(t, r, 1, n);
}
static u32 f_sgl(const T2 *t, u32 n) { return t->nd[n].flags & NF_SGL; }

static u32 f_op(T2 *t, u32 opcd, u32 xo, u32 a, u32 b, u32 c, u32 flags = 0)
{
    return nd_pure(t, opcd << 26 | xo << 1, S_FA, K_F, U_FP, xo == 18 ? L_FDIV : L_FP, flags, a, b, c, 64);
}
static u32 f_un(T2 *t, u32 opcd, u32 xo, u32 n, u32 flags = 0) { return nd_pure(t, opcd << 26 | xo << 1, S_FB, K_F, U_FP, L_FP, flags, n, 0, 0, 64); }
static u32 f_const(T2 *t, s32 off, u32 flags = 0) { return nd_pure(t, ppc_d(50, 0, JR_CPU, (u32)off), S_0, K_F, U_LS, L_LDF, NF_REMAKE | flags, 0, 0, 0, 64); }

/* The Gekko's multiplier takes 25 bits of the second factor when the result is of single precision. A value of the entry that has no more
   than these now is looked at each time before the trace starts */
static u32 f_25(T2 *t, u32 x)
{
    const Nd *d = &t->nd[x];
    u32 s, r, ab, k24, k32, k40;
    if (d->flags & NF_SGL) return x;
    if ((d->flags & NF_CTX) && d->imm >= OFFG(ps0) && d->imm < OFFG(ps0) + 512)
    {
        u64 v;
        memcpy(&v, (const u8 *)t->c + d->imm, 8);
        if (!(v & 0x0FFFFFFFu))
        {
            t->low |= 1ull << ((d->imm - OFFG(ps0)) / 8);
            return x;
        }
    }
    k24 = f_const(t, JOFF(fpConst) + 24);
    k32 = f_const(t, JOFF(fpConst) + 32);
    k40 = f_const(t, JOFF(fpConst) + 40);
    s = f_op(t, 63, 25, x, 0, k24);
    r = f_op(t, 63, 20, s, f_op(t, 63, 20, s, x, 0), 0);
    ab = f_un(t, 63, 264, x);
    r = f_op(t, 63, 23, f_op(t, 63, 20, ab, k32, 0), x, r);
    return f_op(t, 63, 23, f_op(t, 63, 20, k40, ab, 0), x, r);
}

static int t2_arith(T2 *t, u32 op)
{
    const u32 o = op >> 26, d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, c = (op >> 6) & 31, xo = (op >> 1) & 31;
    const u32 n = o == 4 ? 2 : 1, single = o != 63, host = single ? 59 : 63, fl = single ? NF_SGL : 0;
    u32 r[2] = { 0, 0 }, x[2] = { 0, 0 }, y[2] = { 0, 0 }, z[2] = { 0, 0 }, h;
    for (h = 0; h < n; h++) /* first all of the operands: nothing may have changed if one of them is no number */
    {
        const u32 sum = xo == 10 || xo == 11, plain = (xo == 10) == (h == 0);
        if (!sum || plain) x[h] = f_get(t, a, sum ? 0 : h);
        if (sum ? plain : xo != 12 && xo != 13 && xo != 25) y[h] = f_get(t, b, sum ? 1 : h);
        if (sum ? !plain : xo != 18 && xo != 20 && xo != 21) z[h] = f_get(t, c, xo == 12 || xo == 14 ? 0 : xo == 13 || xo == 15 ? 1 : h);
        if (hi_of(t, x[h]) || hi_of(t, y[h]) || hi_of(t, z[h])) return 0;
    }
    for (h = 0; h < n; h++)
        switch (xo)
        {
        case 10: case 11: r[h] = x[h] ? f_op(t, 59, 21, x[h], y[h], 0, NF_SGL) : f_un(t, 63, 12, z[h], NF_SGL); break;
        case 18: case 20: case 21: r[h] = f_op(t, host, xo, x[h], y[h], 0, fl); break;
        case 12: case 13: case 25: r[h] = f_op(t, host, 25, x[h], 0, single ? f_25(t, z[h]) : z[h], fl); break;
        default: r[h] = f_op(t, host, xo == 14 || xo == 15 ? 29 : xo, x[h], y[h], single ? f_25(t, z[h]) : z[h], fl); break;
        }
    if (n == 2) f_set(t, d, 0, r[0]), f_set(t, d, 1, r[1]);
    else if (single) f_both(t, d, r[0]);
    else f_set(t, d, 0, r[0]);
    return 1;
}

/* To an integer: it is in the lower half of the result. The upper half says whether a negative number has become 0: 1 / x shows the sign of
   a zero as well, and x + (1 - 2^-53) is negative from -1 on */
static u32 f_ctiwz(T2 *t, u32 x)
{
    const u32 plain = f_const(t, JOFF(t2Const)), minus = f_const(t, JOFF(t2Const) + 8), edge = f_const(t, JOFF(t2Const) + 16);
    const u32 hi = f_op(t, 63, 23, f_op(t, 63, 21, x, edge, 0), plain, f_op(t, 63, 23, f_un(t, 59, 24, x), minus, plain));
    return nd_pure(t, 63u << 26 | 15u << 1, S_FB, K_F, U_FP, L_FP, 0, x, 0, 0, 64, 0, (s32)hi);
}

static int t2_fcmp(T2 *t, u32 crf, u32 a, u32 b, u32 h, u32 pc)
{
    const u32 x = f_get(t, a, h), y = f_get(t, b, h);
    u32 n;
    if (hi_of(t, x) || hi_of(t, y)) return 0;
    n = nd_raw(t, 63u << 26, S_C, K_C, U_FP, L_FCMP, 0, x, y, 0);
    t2_side(t, n, PPC_UN, 1, pc, t->nInsn); /* no numbers: that leaves traces in FPSCR, the first stage knows how */
    t->nd[n].flags |= NF_ONE;
    cr_set(t, crf, n);
    return 1;
}

/* Between the two kinds of registers there is only the way over memory */
static u32 over_memory(T2 *t, u32 n, u32 store, u32 load, u32 cls, u32 lat, u32 flags)
{
    const u32 s = nd_raw(t, store, S_STH, K_NONE, U_LS, L_FX, NF_STORE | NF_NEED, n, 0, 0), k = nd_raw(t, load, S_0, cls, U_LS, lat, NF_LOAD | flags, 0, 0, 0);
    t->nd[k].ord = (u16)s;
    t->nd[k].mac = MK_LHS;
    return k;
}
static u32 g_left(T2 *t, u32 n, u32 sh, u32 mb) { return nd_pure(t, ppc_md(0, 0, sh, mb, 0), S_L, K_G, U_FX, L_FX, 0, n, 0, 0, 64 - mb); }
static u32 g_shl64(T2 *t, u32 n, u32 sh) { return nd_pure(t, ppc_md(0, 0, sh, 63 - sh, 1), S_L, K_G, U_FX, L_FX, NF_WIDE, n, 0, 0, 64); }

/* frsqrte and fres: the Gekko's tables, as in emit_estimate. Everything out of the ordinary leaves the trace */
static int t2_estimate(T2 *t, u32 d, u32 b, int root, u32 pc)
{
    const u32 x = f_get(t, b, 0);
    const s32 tab = JOFF(estTab) + (root ? 0 : 256), at = JOFF(t2Est) + 8 * (s32)t->nEst;
    u32 a, e, i, base, dec, r, s, n;
    if (hi_of(t, x) || t->nEst + 2 > T2_EST || !t->j->estNative || t->j->estMemory) return 0;
    t->nEst += 2;
    a = over_memory(t, x, ppc_d(54, 0, JR_CPU, (u32)at), ppc_ds(58, 0, JR_CPU, at, 0), K_G, L_LD, 0);
    e = g_left(t, a, 12, root ? 52 : 53);
    n = nd_raw(t, ppc_d(10, 0, 0, root ? 0x7FE : 1149 - 895), S_C, K_C, U_FX, L_FX, NF_ONE, mat(t, v_add(v_n(e), root ? 0xFFFFFFFFu : 0u - 895)), 0, 0);
    t2_side(t, n, PPC_LT, 0, pc, t->nInsn);
    if (root) i = nd_pure(t, 20u << 26 | 4u << 11 | 27u << 6 | 27u << 1, S_I, K_G, U_FX, L_FX, NF_TIED, g_left(t, a, 16, 60), e, 0, 5);
    else i = g_left(t, a, 17, 59);
    i = nd_pure(t, ppc_x(0, 0, JR_CPU, 266, 0), S_D, K_G, U_FX, L_FX, 0, g_rlwinm(t, v_n(i), 3, 0, 28).n, 0, 0, 64);
    base = nd_pure(t, ppc_d(32, 0, 0, (u32)tab), S_D, K_G, U_LS, L_LD, 0, i, 0, 0, 32);
    dec = nd_pure(t, ppc_d(32, 0, 0, (u32)tab + 4), S_D, K_G, U_LS, L_LD, 0, i, 0, 0, 32);
    r = nd_pure(t, ppc_x(0, 0, 0, 235, 0), S_X, K_G, U_FX, L_MUL, NF_WIDE, dec, g_left(t, a, 27, root ? 53 : 54), 0, 64);
    if (root)
    {
        r = g_shl64(t, nd_pure(t, ppc_x(0, 0, 0, 266, 0), S_X, K_G, U_FX, L_FX, NF_WIDE, base, r, 0, 64), 26);
        s = nd_pure(t, ppc_d(8, 0, 0, 0xBFC), S_D, K_G, U_FX, L_FX, 0, e, 0, 0, 64);
        s = g_shl64(t, g_rlwinm(t, v_n(s), 31, 1, 31).n, 52);
    }
    else
    {
        r = g_rlwinm(t, v_n(nd_pure(t, ppc_d(14, 0, 0, 1), S_D, K_G, U_FX, L_FX, 0, r, 0, 0, 64)), 31, 1, 31).n;
        r = g_shl64(t, nd_pure(t, ppc_x(0, 0, 0, 40, 0), S_X, K_G, U_FX, L_FX, NF_WIDE, r, base, 0, 64), 29);
        s = g_shl64(t, nd_pure(t, ppc_d(8, 0, 0, 0x7FD), S_D, K_G, U_FX, L_FX, 0, e, 0, 0, 64), 52);
        s = nd_pure(t, ppc_x(0, 0, 0, 444, 0), S_LX, K_G, U_FX, L_FX, NF_WIDE, s, nd_pure(t, ppc_md(0, 0, 0, 0, 1), S_L, K_G, U_FX, L_FX, NF_WIDE, a, 0, 0, 64), 0, 64);
    }
    r = nd_pure(t, ppc_x(0, 0, 0, 444, 0), S_LX, K_G, U_FX, L_FX, NF_WIDE, r, s, 0, 64);
    r = over_memory(t, r, ppc_ds(62, 0, JR_CPU, at + 8, 0), ppc_d(50, 0, JR_CPU, (u32)at + 8), K_F, L_LDF, root ? 0 : NF_SGL);
    if (root) f_set(t, d, 0, r);
    else f_both(t, d, r);
    return 1;
}

/* ---- the FIFO ---- */

/* What the game sends to the GPU goes behind what is waiting already; it only counts once gatherLen says so, and that happens at the exits.
   So these stores need no order among each other or with other ones, they only have to be there before the next exit */
static int t2_fifo_store(T2 *t, u32 kind, V v, u32 fn)
{
    const u32 size = s_mem[kind].size;
    u32 k;
    if (t->j->gatherLimit < 2048 || t->fifoBytes + size > 1024 || t->nFifo >= T2_FIFO) return 0;
    if (!fn) fn = mat(t, v);
    if (!t->fifoAt)
    {
        t->fifoAt = (u16)nd_raw(t, 0, S_0, K_G, U_FX, L_FX, NF_LIVE, 0, 0, 0);
        t->nd[t->fifoAt].imm = -1;
    }
    k = nd_raw(t, ppc_d(s_mem[kind].op, 0, 0, t->fifoBytes), S_ST, K_NONE, U_LS, L_FX, NF_STORE | NF_NEED, fn, t->fifoAt, 0);
    t->fifoNode[t->nFifo++] = (u16)k;
    t->fifoBytes += size;
    return 1;
}

/* ---- loads and stores of floats ---- */

enum { F_LFS, F_LFD, F_STFS, F_STFD, F_STFIW, F_PSQL, F_PSQST };

/* The bits of a float for the FIFO: the place there is rarely a multiple of four, and such a store of a float ends the program (alignment
   interrupt). What only comes from memory is loaded from there as an integer, lfs and stfs do not change the bits */
static u32 f_word(T2 *t, u32 n)
{
    const Nd *d = NULL;
    const LoadRec *l = NULL;
    u32 k, base = 0, idx = 0, at;
    Ad a;
    for (k = t->nLoad; k-- > 0;)
        if (t->load[k].n == n)
        {
            if (t->load[k].size != 4 || t->nd[n].war) break; /* something may have been written there since then */
            l = &t->load[k];
            d = &t->nd[n];
            base = d->a[0];
            idx = d->shape == S_X ? d->a[1] : 0;
            break;
        }
    for (k = t->nStore; !l && k-- > 0;) /* or the game has just stored it */
    {
        const LoadRec *s = &t->store[k];
        const MemVal *m;
        d = &t->nd[s->n];
        if (d->a[0] != n || d->shape != S_ST || d->w >> 26 != 52) continue;
        m = mem_find(t, s->root, s->off, M_LFS);
        if (!m || m->v.n != n) continue;
        l = s;
        base = d->a[1];
    }
    if (l)
    {
        a.base = (u16)base;
        a.idx = (u16)idx;
        a.disp = idx ? 0 : (s32)(s16)d->w;
        a.root = l->root;
        a.off = l->off;
        a.fixed = 0;
        return mat(t, t2_load(t, M_LWZ, &a));
    }
    at = JOFF(wfTmp) + 4 * t->nWord++;
    k = over_memory(t, n, ppc_d(52, 0, JR_CPU, at), ppc_d(32, 0, JR_CPU, at), K_G, L_LD, 0);
    t->nd[k].bits = 32;
    return k;
}

/* A packed number: `want` is its half of the GQR, type and scale. Loads: a table has all bytes as floats */
static u32 q_load(T2 *t, u32 want, const Ad *ad)
{
    const u32 type = want & 7, k = want >> 8 & 63;
    const V v = t2_load(t, type & 1 ? M_LHZ : M_LBZ, ad), hiTab = v_k((u32)(uintptr_t)cx_jit_q_table(type >= 6));
    u32 f;
    if (type & 1)
    {
        const u32 h = nd_pure(t, ppc_x(0, 0, 0, 535, 0), S_X, K_F, U_LS, L_LDF, NF_SGL, mat(t, hiTab), mat(t, g_rlwinm(t, v, 26, 22, 29)), 0, 64);
        const u32 l = nd_pure(t, ppc_x(0, 0, 0, 535, 0), S_X, K_F, U_LS, L_LDF, NF_SGL, mat(t, v_k((u32)(uintptr_t)cx_jit_q_table(0))), mat(t, g_rlwinm(t, v, 2, 22, 29)), 0, 64);
        f = f_op(t, 63, 29, h, l, f_const(t, JOFF(fpStoreScale) + 8 * 8), NF_SGL);
    }
    else f = nd_pure(t, ppc_x(0, 0, 0, 535, 0), S_X, K_F, U_LS, L_LDF, NF_SGL, mat(t, hiTab), mat(t, g_rlwinm(t, v, 2, 22, 29)), 0, 64);
    return k ? f_op(t, 63, 25, f, 0, f_const(t, JOFF(fpStoreScale) + 8 * (s32)(64 - k)), NF_SGL) : f;
}

/* stores: the number as an integer. What does not fit leaves the trace */
static V q_pack(T2 *t, u32 want, u32 n, u32 pc)
{
    const u32 type = want & 7, k = want >> 8 & 63;
    const s32 at = JOFF(t2Est) + 8 * (s32)t->nEst++;
    u32 v, c;
    if (!f_sgl(t, n)) n = f_un(t, 63, 12, n, NF_SGL);
    if (k) n = f_op(t, 59, 25, n, 0, f_const(t, JOFF(fpStoreScale) + 8 * (s32)k), NF_SGL);
    n = nd_pure(t, 63u << 26 | 15u << 1, S_FB, K_F, U_FP, L_FP, 0, n, 0, 0, 64);
    v = over_memory(t, n, ppc_d(54, 0, JR_CPU, (u32)at), ppc_d(32, 0, JR_CPU, (u32)at + 4), K_G, L_LD, 0);
    t->nd[v].bits = 32;
    if (type < 6)
    {
        c = nd_raw(t, ppc_d(10, 0, 0, type == 4 ? 255 : 65535), S_C, K_C, U_FX, L_FX, NF_ONE, v, 0, 0);
        t2_side(t, c, PPC_GT, 1, pc, t->nInsn);
        t->nd[v].bits = type == 4 ? 8 : 16;
    }
    else
    {
        c = nd_raw(t, ppc_x(0, 0, 0, 0, 0), S_C, K_C, U_FX, L_FX, NF_ONE, g_l1(t, type == 6 ? 954 : 922, v_n(v), 64).n, v, 0);
        t2_side(t, c, PPC_EQ, 0, pc, t->nInsn);
    }
    return v_n(v);
}

static int t2_mem_fp(T2 *t, u32 pc, u32 kind, u32 d, u32 a, int indexed, u32 b, s32 imm, int update, u32 w, u32 q)
{
    u32 want = 0;
    s32 step = 4;
    const int store = kind == F_STFS || kind == F_STFD || kind == F_STFIW || kind == F_PSQST, pair = kind >= F_PSQL && !w;
    const V x = a ? get(t, a) : v_k(0);
    u32 n0 = 0, n1 = 0, hi = 0;
    Ad ad, a2;
    V ea;
    int r;
    if (update && a <= 1) return 0;
    if (kind >= F_PSQL)
    {
        const u32 v = t->c->spr[CX_SPR_GQR0 + q], at = q + (store ? 8 : 0);
        want = (store ? v : v >> 16) & 0x3FFF;
        if (!(want & 7)) want = 0;
        if (t->j->lsqeGuards || !t->j->lsqeAssumed || (want && ((want & 7) < 4 || want >> 8 == 32 || t->nEst + 2 > T2_EST || (uintptr_t)cx_jit_q_table(1) >> 30))) return 0;
        t->gqrUsed |= 1u << at;
        t->gqrWant[at] = (u16)want;
        if (want) step = want & 1 ? 2 : 1;
    }
    if (store)
    {
        n0 = f_get(t, d, 0);
        if (pair) n1 = f_get(t, d, 1);
        hi = hi_of(t, n0);
        if ((hi && kind != F_STFD && kind != F_STFIW) || (n1 && hi_of(t, n1))) return 0;
        if (kind == F_STFIW) hi = 0;
    }
    if (indexed && !pair && !hi)
    {
        const V y = get(t, b);
        ea = g_add(t, x, y);
        r = t2_addr_x(t, x, y, 0, &ad);
    }
    else
    {
        ea = indexed ? g_add(t, x, get(t, b)) : v_add(x, (u32)imm);
        r = t2_addr(t, ea, pair || hi ? step : 0, &ad);
    }
    if (r == AD_FIFO && store && !update && !hi && kind != F_STFIW)
    {
        if (t->fifoBytes + 8 > 1024 || t->nFifo + 2 > T2_FIFO) return 0;
        if (want)
        {
            const V v0 = q_pack(t, want, n0, pc), v1 = pair ? q_pack(t, want, n1, pc) : v0;
            if (!t2_fifo_store(t, want & 1 ? M_STH : M_STB, v0, 0)) return 0;
            return pair ? t2_fifo_store(t, want & 1 ? M_STH : M_STB, v1, 0) : 1;
        }
        if (kind == F_STFD || t->nWord + 2 > sizeof(t->j->wfTmp) / 4) return 0;
        n0 = f_word(t, n0);
        if (pair) n1 = f_word(t, n1);
        if (!t2_fifo_store(t, M_STW, v_k(0), n0)) return 0;
        return pair ? t2_fifo_store(t, M_STW, v_k(0), n1) : 1;
    }
    if (r != AD_OK) return 0;
    a2 = ad;
    a2.disp += step;
    a2.off += step;
    if (want && !store)
    {
        n0 = q_load(t, want, &ad);
        n1 = pair ? q_load(t, want, &a2) : f_const(t, JOFF(fpConst) + 48, NF_SGL);
        f_set(t, d, 0, n0);
        f_set(t, d, 1, n1);
    }
    else if (want)
    {
        const V v0 = q_pack(t, want, n0, pc), v1 = pair ? q_pack(t, want, n1, pc) : v0;
        t2_store_g(t, want & 1 ? M_STH : M_STB, &ad, v0, 0);
        if (pair) t2_store_g(t, want & 1 ? M_STH : M_STB, &a2, v1, 0);
    }
    else if (!store)
    {
        if (kind == F_LFD) f_set(t, d, 0, t2_load(t, M_LFD, &ad).n);
        else if (kind == F_LFS) f_both(t, d, t2_load(t, M_LFS, &ad).n);
        else
        {
            n0 = t2_load(t, M_LFS, &ad).n;
            n1 = pair ? t2_load(t, M_LFS, &a2).n : f_const(t, JOFF(fpConst) + 48, NF_SGL);
            f_set(t, d, 0, n0);
            f_set(t, d, 1, n1);
        }
    }
    else
    {
        const int frame = is_sp(t, ad.root) && d >= 14 && unmodified(t, R_F + 2 * d) && (!pair || unmodified(t, R_F + 2 * d + 1)) && from_entry(t, ad.off);
        if (kind == F_STFIW) t2_store(t, M_STFIWX, &ad, n0, 0);
        else if (hi)
        {
            t2_store(t, M_STFIWX, &a2, n0, 0);
            t2_store(t, M_STFIWX, &ad, hi, 0);
            mem_put(t, ad.root, ad.off, M_LFD, v_n(n0), 0);
        }
        else if (kind == F_STFD)
        {
            t2_store(t, M_STFD, &ad, n0, frame);
            mem_put(t, ad.root, ad.off, M_LFD, v_n(n0), frame);
        }
        else
        {
            t2_store(t, M_STFS, &ad, n0, frame);
            if (f_sgl(t, n0)) mem_put(t, ad.root, ad.off, M_LFS, v_n(n0), frame);
            if (pair)
            {
                t2_store(t, M_STFS, &a2, n1, frame);
                if (f_sgl(t, n1)) mem_put(t, a2.root, a2.off, M_LFS, v_n(n1), frame);
            }
        }
    }
    if (update) set(t, a, ea);
    return 1;
}

/* one instruction of the floating point unit, or a load or store for it. 0: not possible, and nothing has changed */
static int t2_fp(T2 *t, u32 op, u32 pc)
{
    const u32 o = op >> 26, d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, c = (op >> 6) & 31, x = (op >> 1) & 0x3FF, y = x & 31;
    const s32 simm = (s32)(s16)op, q = (s32)(op << 20) >> 20;
    u32 h;
    if (!fp_ok(t)) return 0;
    switch (o)
    {
    case 48: case 49: return t2_mem_fp(t, pc, F_LFS, d, a, 0, 0, simm, o & 1, 0, 0);
    case 50: case 51: return t2_mem_fp(t, pc, F_LFD, d, a, 0, 0, simm, o & 1, 0, 0);
    case 52: case 53: return t2_mem_fp(t, pc, F_STFS, d, a, 0, 0, simm, o & 1, 0, 0);
    case 54: case 55: return t2_mem_fp(t, pc, F_STFD, d, a, 0, 0, simm, o & 1, 0, 0);
    case 56: case 57: return t2_mem_fp(t, pc, F_PSQL, d, a, 0, 0, q, o & 1, op >> 15 & 1, op >> 12 & 7);
    case 60: case 61: return t2_mem_fp(t, pc, F_PSQST, d, a, 0, 0, q, o & 1, op >> 15 & 1, op >> 12 & 7);
    case 31:
        if (op & 1) return 0;
        switch (x)
        {
        case 535: case 567: return t2_mem_fp(t, pc, F_LFS, d, a, 1, b, 0, x == 567, 0, 0);
        case 599: case 631: return t2_mem_fp(t, pc, F_LFD, d, a, 1, b, 0, x == 631, 0, 0);
        case 663: case 695: return t2_mem_fp(t, pc, F_STFS, d, a, 1, b, 0, x == 695, 0, 0);
        case 727: case 759: return t2_mem_fp(t, pc, F_STFD, d, a, 1, b, 0, x == 759, 0, 0);
        case 983: return t2_mem_fp(t, pc, F_STFIW, d, a, 1, b, 0, 0, 0, 0);
        }
        return 0;
    case 59:
        if (op & 1) return 0;
        if (y == 24) return t2_estimate(t, d, b, 0, pc);
        return cx_fast_fpu_op(op) ? t2_arith(t, op) : 0;
    case 4:
        if (y == 6 || y == 7) /* with an index, whatever is in the lowest bit */
            return (x & 0x3F) >= 38 && a <= 1 ? 0 : t2_mem_fp(t, pc, y == 6 ? F_PSQL : F_PSQST, d, a, 1, b, 0, (x & 0x3F) >= 38, op >> 10 & 1, op >> 7 & 7);
        if (op & 1) return 0;
        if (y == 23)
        {
            u32 r[2];
            for (h = 0; h < 2; h++)
            {
                const u32 i = f_get(t, a, h), k = f_get(t, b, h), m = f_get(t, c, h);
                if (hi_of(t, i) || hi_of(t, k) || hi_of(t, m)) return 0;
                r[h] = f_op(t, 63, 23, i, k, m, f_sgl(t, k) & f_sgl(t, m));
            }
            f_set(t, d, 0, r[0]);
            f_set(t, d, 1, r[1]);
            return 1;
        }
        if (y == 24 || y == 26) return 0;
        if (cx_fast_fpu_op(op)) return t2_arith(t, op);
        if (x == 0 || x == 32) return t2_fcmp(t, d >> 2, a, b, 0, pc);
        if (x == 64 || x == 96) return t2_fcmp(t, d >> 2, a, b, 1, pc);
        if (x == 528 || x == 560 || x == 592 || x == 624)
        {
            const u32 i = f_get(t, a, x >= 592), k = f_get(t, b, x == 560 || x == 624);
            f_set(t, d, 0, i);
            f_set(t, d, 1, k);
            return 1;
        }
        if (x != 40 && x != 72 && x != 136 && x != 264) return 0;
        break;
    case 63:
        if (op & 1) return 0;
        if (x == 0 || x == 32) return t2_fcmp(t, d >> 2, a, b, 0, pc);
        if (y == 23)
        {
            const u32 i = f_get(t, a, 0), k = f_get(t, b, 0), m = f_get(t, c, 0);
            if (hi_of(t, i) || hi_of(t, k) || hi_of(t, m)) return 0;
            f_set(t, d, 0, f_op(t, 63, 23, i, k, m, f_sgl(t, k) & f_sgl(t, m)));
            return 1;
        }
        if (x == 12 || x == 15)
        {
            const u32 k = f_get(t, b, 0);
            if (hi_of(t, k)) return 0;
            if (x == 12) f_both(t, d, f_un(t, 63, 12, k, NF_SGL));
            else f_set(t, d, 0, f_ctiwz(t, k));
            return 1;
        }
        if (y == 26) return t2_estimate(t, d, b, 1, pc);
        if (x == 14 || y == 24) return 0;
        if (cx_fast_fpu_op(op)) return t2_arith(t, op);
        if (x != 40 && x != 72 && x != 136 && x != 264) return 0;
        break;
    default: return 0;
    }
    /* moves, with another sign or without one */
    {
        u32 r[2] = { 0, 0 };
        const u32 n = o == 4 ? 2 : 1;
        for (h = 0; h < n; h++)
        {
            r[h] = f_get(t, b, h);
            if (x == 72) continue;
            if (hi_of(t, r[h])) return 0;
            r[h] = f_un(t, 63, x, r[h], f_sgl(t, r[h]));
        }
        for (h = 0; h < n; h++) f_set(t, d, h, r[h]);
    }
    return 1;
}

/* ---- the way through the game's code ---- */

enum { P_ONE = 65536 };

/* What is known of the next branch of this trace, WAY_NEW: nothing */
static u32 way_next(const T2 *t)
{
    const u64 w = t->nTurn < WAY_MOST ? t->ways >> 2 * t->nTurn : 0;
    return w > 3 ? (u32)w & 3 : (u32)WAY_NEW;
}

static void way_note(T2 *t, u32 way)
{
    if (t->nTurn == WAY_MOST) return;
    t->dirs = (t->dirs & ~(1ull << 2 * t->nTurn)) | (u64)(way | 4) << 2 * t->nTurn;
    t->nTurn++;
}

static int t2_goes(T2 *t, u32 pc, u32 target) /* which way a branch usually goes; what is left of the certainty goes into t->sure */
{
    const Bias *b = bias_at(pc, 0);
    const u32 was = t->sure, way = way_next(t);
    u32 yes, no, taken;
    if (way < WAY_BOTH) /* that is about this trace alone */
    {
        const u32 all = b ? (u32)b->yes + b->no : 0, n = !all ? 0 : way == WAY_TAKEN ? b->yes : b->no;
        t->sure = n * 4 > all * 3 ? (u32)((u64)t->sure * n / all) : t->sure / 4 * 3;
        t->chance = was - t->sure;
        return (int)way;
    }
    if (!b || b->yes + b->no < 2)
    {
        t->sure = t->sure / 4 * 3;
        t->chance = was - t->sure;
        if (b && b->yes + b->no >= g_cxT2Few) return b->yes; /* once: that is better than nothing */
        t->guessed++;
        return target <= pc;
    }
    yes = b->yes;
    no = b->no;
    taken = yes >= no;
    t->sure = (u32)((u64)t->sure * (taken ? yes : no) / (yes + no));
    t->chance = was - t->sure;
    return (int)taken;
}

static u32 ind_goes(T2 *t, u32 pc) /* 0: anywhere */
{
    const Indirect *i = ind_at(pc, 0);
    const u32 was = t->sure;
    if (!i || i->all < 2 || i->n[0] * 10u < i->all * 6u) return 0;
    t->sure = (u32)((u64)t->sure * i->n[0] / i->all);
    t->chance = was - t->sure;
    return i->to[0];
}

/* a jump to the address in v: the target if it is known or likely enough (with an exit for all others), 0: the trace ends with it */
static u32 t2_to(T2 *t, u32 pc, V v, u32 cycles)
{
    const u32 way = way_next(t), was = t->sure;
    u32 to, x, n;
    if (v_isk(v))
    {
        if (way == WAY_TAKEN && t->nGoal < GOALS) /* who has watched it did not know that: nothing is to be learned here */
        {
            memmove(t->goals + t->nGoal, t->goals + t->nGoal + 1, (GOALS - 1 - t->nGoal) * sizeof(u32));
            t->goals[GOALS - 1] = 0;
        }
        way_note(t, WAY_BOTH);
        return (u32)v.off & ~3u;
    }
    to = way == WAY_ON || t->nGoal == GOALS ? 0 : ind_goes(t, pc);
    if (way == WAY_TAKEN && t->nGoal < GOALS && t->goals[t->nGoal]) /* the runs of this trace have shown it */
    {
        const u32 goal = t->goals[t->nGoal] & ~3u;
        if (to != goal || t->sure < was / 4 * 3) t->sure = was / 4 * 3;
        t->chance = was - t->sure;
        to = goal;
    }
    else if (t->sure < P_ONE / 6) to = 0;
    if (!to)
    {
        way_note(t, WAY_ON);
        t->endReg = v;
        return 0;
    }
    if (t->nTurn < WAY_MOST)
    {
        t->goalAt[t->nGoal] = (u8)t->nTurn;
        t->goal[t->nGoal++] = to;
    }
    way_note(t, WAY_TAKEN);
    x = mat(t, g_imm(t, 27, v, to >> 16, 64));
    n = nd_raw(t, ppc_d(10, 0, 0, to & 0xFFFF), S_C, K_C, U_FX, L_FX, NF_ONE, x, 0, 0);
    t2_side_reg(t, n, PPC_EQ, 0, v, cycles);
    return to;
}

static void t2_call(T2 *t, u32 ret)
{
    if (t->nCall == T2_CALLS) calls_lost(t, 0);
    t->callSp[t->nCall] = t->g[1].off;
    t->callRet[t->nCall++] = ret;
}

/* ---- both ways at once ---- */

enum { BOTH_MOST = 3, EE_OFF = 21 << 26 | 17 << 6 | 15 << 1, EE_BIT = 21 << 26 | 17 << 11 | 31 << 6 | 31 << 1 };

/* An instruction that only makes a number out of registers and costs next to nothing */
static int both_op(T2 *t, u32 pc, u32 *op, Sets *rd, Sets *wr)
{
    Sets r, w;
    u32 o, x;
    if (!t2_word(t, pc, op) || cx_jit_ck_site(t->j, pc) || cx_jit_special_at(t->j, pc)) return 0;
    o = *op >> 26;
    x = (*op >> 1) & 0x3FF;
    if (o == 20 || o == 21 || o == 31)
    {
        if (*op & 1) return 0;
        if (o == 31 && x != 266 && x != 40 && x != 104 && x != 28 && x != 60 && x != 124 && x != 444 && x != 316 && x != 284 && x != 412 && x != 476 && x != 954 &&
            x != 922 && x != 26) return 0;
    }
    else if (o != 14 && o != 15 && (o < 24 || o > 27)) return 0;
    if (t2_rw(*op, &r, &w) != RW_NEXT || (w.g & 2)) return 0;
    rd->g |= r.g;
    wr->g |= w.g;
    return 1;
}

static V g_sign(T2 *t, V v) /* 64 times the highest bit */
{
    return v_n(nd_wide(t, nd_pure(t, 0x7C00FE76u, S_L, K_G, U_FX, L_FX, 0, nd_wide(t, mat(t, v)), 0, 0, 64))); /* sradi 63 */
}

static V both_wide(T2 *t, V v, int logical) /* as a number with 64 bits */
{
    if (v_isk(v)) return v;
    if (logical || t->nd[v.n].bits < 32) return g_clean(t, v);
    return v_n(nd_wide(t, nd_pure(t, ppc_x(0, 0, 0, 986, 0), S_L, K_G, U_FX, L_FX, 0, v.n, 0, 0, 64))); /* extsw */
}

/* A node with all bits set where the bit of cr is set, and none where it is not; *turn = 1: the other way round. 0: that would take too long */
static int both_mask(T2 *t, Bit b, V *m, int *turn)
{
    u32 set = b.set & 14, o, x, logical;
    V p, q, z;
    if (!b.n || b.n >= N_CTX) return 0;
    {
        const Nd *d = &t->nd[b.n];
        if (d->cls != K_C || d->shape != S_C || d->unit != U_FX || (d->flags & (NF_ONE | NF_MAC | NF_LIVE)) != NF_ONE || (d->w & 1u << 21)) return 0;
        o = d->w >> 26;
        x = (d->w >> 1) & 0x3FF;
        p = v_n(d->a[0]);
        if (o == 11) q = v_k((u32)(s32)(s16)d->w);
        else if (o == 10) q = v_k(d->w & 0xFFFF);
        else if (o == 31 && (x == 0 || x == 32)) q = v_n(d->a[1]);
        else return 0;
        logical = o == 10 || (o == 31 && x == 32);
    }
    if (!set || set == 14) return 0;
    *turn = (set & (set - 1)) != 0;
    if (*turn) set ^= 14;
    if (set == 2)
    {
        z = v_isk(q) ? v_add(p, 0u - (u32)q.off) : g_l(t, 316, p, q, max2(bits_of(t, p), bits_of(t, q)));
        z = g_clean(t, z);
        *m = v_add(z, 0xFFFFFFFFu);
        if (bits_of(t, z) > 1) *m = g_sign(t, *m);
        else *m = v_n(nd_wide(t, mat(t, *m)));
        return 1;
    }
    if (set == 8 && !logical && v_isk(q) && !q.off)
    {
        *m = v_n(nd_wide(t, mat(t, g_srawi(t, p, 31))));
        return 1;
    }
    if (set == 4) { z = p; p = q; q = z; } /* less than, the other way round */
    p = both_wide(t, p, (int)logical);
    q = both_wide(t, q, (int)logical);
    z = g_sub(t, p, q);
    if (!z.n) return 0;
    nd_wide(t, z.n);
    *m = g_sign(t, z);
    return 1;
}

/* v1 where m has all bits set, v0 where it has none */
static V both_pick(T2 *t, V v0, V v1, V m)
{
    u32 bits;
    if (v_same(v0, v1)) return v0;
    if (v0.n == v1.n) /* a constant more or less */
    {
        const u32 d = (u32)v1.off - (u32)v0.off;
        if (d == 1 && v_isk(v0) && v0.off) return g_sub(t, v0, m);
        return g_add(t, v0, d == 0xFFFFFFFFu ? m : g_and_k(t, m, d));
    }
    if (v_isk(v0) && !v0.off) return g_l(t, 28, v1, m, bits_of(t, v1));
    if (v_isk(v1) && !v1.off) return g_l(t, 60, v0, m, bits_of(t, v0));
    bits = max2(bits_of(t, v0), bits_of(t, v1));
    return g_l(t, 316, v0, g_l(t, 28, g_l(t, 316, v0, v1, bits), m, bits), bits);
}

/* The same for an MSR with EE on in one way and off in the other: that is how each function of the operating system ends. c: the comparison */
static int both_msr(T2 *t, V v0, V v1, V m, u32 c, V *v)
{
    const Nd *off, *on;
    u32 s, set = 0;
    if (!v0.n || !v1.n || v0.off || v1.off) return 0;
    off = &t->nd[v0.n];
    on = &t->nd[v1.n];
    if (off->shape != S_L || on->shape != S_L || off->a[0] != on->a[0]) return 0;
    if (on->w == (u32)EE_OFF) { const Nd *x = on; on = off; off = x; }
    else set = 1; /* m: EE on */
    if (off->w != (u32)EE_OFF || on->w != ppc_d(24, 0, 0, CX_MSR_EE)) return 0;
    s = off->a[0];
    if (!set && t->nd[s].w == (u32)EE_OFF && t->nd[s].shape == S_L && (t->nd[c].w == ppc_d(11, 0, 0, 0) || t->nd[c].w == ppc_d(10, 0, 0, 0)) &&
        t->nd[t->nd[c].a[0]].w == (u32)EE_BIT && t->nd[t->nd[c].a[0]].shape == S_L && t->nd[t->nd[c].a[0]].a[0] == t->nd[s].a[0])
        *v = v_n(t->nd[s].a[0]); /* on if it was on before it was switched off: what it was then */
    else *v = g_l(t, 316, v0, g_and_k(t, m, CX_MSR_EE), 64);
    t->eeSel = v->n;
    t->eeOld = s;
    t->eeMask = m.n;
    t->eeOn = set;
    return 1;
}

/*
 * A branch over a few instructions that only calculate, and the game takes it now and then: whatever is guessed is often wrong. So both ways are done, and what the
 * right one makes is picked, without a branch. One thing is left to do then: they do not take the same time
 */
static int t2_both(T2 *t, u32 pc, u32 target, Bit b, int want, u32 *next)
{
    const Bias *s = bias_at(pc, 0);
    const u32 at[2] = { pc + 4, target }, way = way_next(t); /* on: the branch is taken */
    u32 ops[2][BOTH_MOST], n[2], len[2], join = target, op, k, i, on, one;
    int turn, more;
    Sets rd, wr;
    V m, was[32], after[2][32];
    if (!g_cxT2Both || target <= pc + 4 || target > pc + 4 * (BOTH_MOST + 2)) return 0;
    if (way < WAY_BOTH) return 0;
    if (way != WAY_BOTH && (!s || (u32)s->yes + s->no < 4 || min2(s->yes, s->no) * (u32)g_cxT2Both < (u32)s->yes + s->no)) return 0;
    if (!t2_word(t, target - 4, &op)) return 0;
    n[0] = len[0] = (target - pc) / 4 - 1;
    n[1] = 0;
    if (op >> 26 == 18) /* one thing or another */
    {
        const s32 d = (s32)(op << 6) >> 6;
        if ((op & 3) || d <= 4 || d > 4 * (BOTH_MOST + 1)) return 0;
        join = target - 4 + (u32)d;
        n[1] = (u32)d / 4 - 1;
        n[0]--;
    }
    len[1] = n[1];
    if (n[0] > BOTH_MOST) return 0;
    memset(&rd, 0, sizeof(rd));
    memset(&wr, 0, sizeof(wr));
    for (i = 0; i < 2; i++)
        for (k = 0; k < n[i]; k++)
            if (!both_op(t, at[i] + 4 * k, &ops[i][k], &rd, &wr)) return 0;
    if (!both_mask(t, b, &m, &turn)) return 0;
    on = (u32)(want ^ turn); /* in this way m has all bits set */
    for (k = 0; k < 32; k++)
        if ((rd.g | wr.g) >> k & 1) get(t, k);
    memcpy(was, t->g, sizeof(was));
    for (i = 0; i < 2; i++)
    {
        for (k = 0; k < n[i] && t2_int(t, at[i] + 4 * k, ops[i][k]); k++) {}
        memcpy(after[i], t->g, sizeof(was));
        memcpy(t->g, was, sizeof(was));
        if (k < n[i] || t->fail) return 0;
    }
    for (k = 0; k < 32; k++)
    {
        V v;
        if (!(wr.g >> k & 1)) continue;
        if (!both_msr(t, after[!on][k], after[on][k], m, b.n, &v)) v = both_pick(t, after[!on][k], after[on][k], m);
        set(t, k, v);
    }
    /* the time of the way without m, and what the other one takes more or less */
    more = (int)len[on] - (int)len[!on];
    if (more)
    {
        const u32 d = (u32)(more < 0 ? -more : more);
        one = d == 1; /* then m is the number itself, but negative */
        k = nd_raw(t, ppc_x(JR_CYC, 0, JR_CYC, (more > 0) == (int)one ? 266 : 40, 0), S_CYC, K_NONE, U_FX, L_FX, NF_NEED, one ? m.n : mat(t, g_and_k(t, m, d)), 0, 0);
        chain_add(t, k);
        if (more > 0) t->extra += d;
    }
    t->bothAt = at[!on];
    t->bothN = len[!on];
    range_add(t, pc + 4, join);
    *next = join;
    g_cxT2Stats.both++;
    return 1;
}

static int t2_branch(T2 *t, u32 pc, u32 op, u32 *next)
{
    const u32 o = op >> 26, bo = (op >> 21) & 31, bi = (op >> 16) & 31, lk = op & 1, xo = (op >> 1) & 0x3FF, cyc = t->nInsn + 1;
    u32 target = 0;
    int ind = 0, taken, always;
    V to = v_k(0);
    if (o == 18)
    {
        target = op & 0x03FFFFFCu;
        if (target & 0x02000000u) target |= 0xFC000000u;
        if (!(op & 2)) target += pc;
        if (lk)
        {
            set(t, R_LR, v_k(pc + 4));
            if (target != pc + 4) /* or it only wants to know where it is */
            {
                cx_jit_t2_call(t->j, pc, op);
                if (s_convDrop) t->fail = 1; /* perhaps this trace has believed it already */
                t2_call(t, pc + 4);
            }
        }
        *next = target;
        return T2_GO;
    }
    if (o == 16)
    {
        target = (u32)(s32)(s16)(op & 0xFFFC);
        if (!(op & 2)) target += pc;
        if (lk) return T2_NO;
    }
    else if (o == 19 && (xo == 16 || (xo == 528 && (bo & 4))))
    {
        ind = 1;
        t->regOp = op;
        t->regPc = pc;
        to = get(t, xo == 16 ? R_LR : R_CTR);
    }
    else return T2_NO;
    always = (bo & 0x14) == 0x14;
    if (!always)
    {
        if (lk || !(bo & 0x14)) return T2_NO;
        if (!ind && (bo & 4) && t2_both(t, pc, target, cr_bit(t, bi), (bo & 8) != 0, next))
        {
            way_note(t, WAY_BOTH);
            return T2_GO;
        }
        taken = t2_goes(t, pc, ind ? pc + 4 : target);
        if (!(bo & 4))
        {
            const int zero = (bo & 2) != 0; /* goes when the counter gets to zero */
            const V c = v_add(get(t, R_CTR), 0xFFFFFFFFu);
            set(t, R_CTR, c);
            if (v_isk(c)) taken = (c.off == 0) == zero;
            else
            {
                const u32 n = nd_raw(t, ppc_d(11, 0, 0, 0), S_C, K_C, U_FX, L_FX, NF_ONE, mat(t, c), 0, 0);
                if (taken) t2_side(t, n, PPC_EQ, !zero, pc + 4, cyc);
                else if (ind) t2_side_reg(t, n, PPC_EQ, zero, to, cyc);
                else t2_side(t, n, PPC_EQ, zero, target, cyc);
            }
        }
        else
        {
            const int want = (bo & 8) != 0;
            const Bit b = cr_bit(t, bi);
            int turn;
            const int k = bit_test(t, b, &turn);
            if (k == -2) return T2_NO;
            if (k == -1) taken = turn == want;
            else if (taken) t2_side(t, b.n, (u32)k, !(want ^ turn), pc + 4, cyc);
            else if (ind) t2_side_reg(t, b.n, (u32)k, want ^ turn, to, cyc);
            else t2_side(t, b.n, (u32)k, want ^ turn, target, cyc);
        }
        way_note(t, taken ? WAY_TAKEN : WAY_ON);
        if (!taken)
        {
            *next = pc + 4;
            return T2_GO;
        }
        if (!ind)
        {
            *next = target;
            return T2_GO;
        }
    }
    else if (!ind)
    {
        *next = target;
        return T2_GO;
    }
    if (lk) set(t, R_LR, v_k(pc + 4));
    *next = t2_to(t, pc, to, cyc);
    if (!*next) return T2_END;
    if (lk) t2_call(t, pc + 4);
    else if (xo == 16)
    {
        if (t->nCall && t->callRet[t->nCall - 1] == *next) t->nCall--;
        else t->nCall = t->entered = 0;
    }
    return T2_GO;
}

static u32 place_of(const T2 *t, u32 k) { return k < t->nBody ? k + 1 : t->pos[k]; }

/* nodes made after the end: as early as their operands allow, but not before p */
static void t2_place(T2 *t, u32 from, u32 p)
{
    for (u32 k = from; k < t->n; k++)
    {
        u32 at = p;
        for (u32 i = 0; i < 3; i++)
            if (t->nd[k].a[i] && !(t->nd[t->nd[k].a[i]].flags & NF_LIVE)) at = max2(at, place_of(t, t->nd[k].a[i]));
        t->pos[k] = (u16)min2(at, t->nBody);
    }
}

static int t2_stop_at(T2 *t, u32 pc, int *other)
{
    const CxJitBlock *b = cx_jit_t2_find(t->j, pc);
    *other = (b && b->t2) || cx_jit_t2_known(pc);
    return b ? b->special || b->idle : cx_jit_special_at(t->j, pc);
}

/* Loads from the k-th on: those that often come from memory write their address on the tape, before the trace can be left. What tapeAt has is CX_JIT_TAPE_BIAS bytes behind the words that
   are read next, and those are written the lead before them */
static void tape_need(T2 *t, u32 n)
{
    t->nd[n].mac = MK_TAPE;
}
static int tape_known(u32 spot);
static int tape_ring(CxJit *j);
static inline u32 tape_spot(u32 head, u32 insn) { return (head & 0x01FFFFFCu) << 7 | insn; } /* the instruction of that number in the trace of this head, never 0 */
static inline u32 spot_head(u32 spot) { return 0x80000000u | (spot >> 7 & 0x01FFFFFCu); }
/* The first load of some traces: is what is read from the tape what the trace wrote in its last run with this address? If not, that run is looked for. Where this one is goes into the table */
static u32 tape_look(T2 *t, u32 ea)
{
    const u32 times = 0x4001u | (t->head * 0x9E3779B1u >> 16 & 0x3FFEu);
    const u32 was = nd_raw(t, ppc_d(32, 0, 0, 0u - CX_JIT_TAPE_BIAS - 4 * (u32)t->j->tape), S_D, K_G, U_LS, L_LD, 0, t->tapeFrom, 0, 0);
    const u32 same = nd_raw(t, ppc_x(0, 0, 0, 32, 0), S_C, K_C, U_FX, L_FX, 0, was, ea, 0);
    const u32 h = nd_raw(t, ppc_d(7, 0, 0, times), S_D, K_G, U_FX, L_MUL, 0, ea, 0, 0);
    const u32 tab = nd_raw(t, ppc_d(32, 0, JR_CPU, (u32)JOFF(tapeTab)), S_0, K_G, U_LS, L_LD, 0, 0, 0, 0);
    const u32 spot = nd_raw(t, 20u << 26 | 15u << 11 | (32u - 2 - CX_JIT_TAPE_BITS) << 6 | 29u << 1, S_I, K_G, U_FX, L_FX, NF_TIED, tab, h, 0);
    const u32 look = nd_raw(t, 16u << 26 | (t->j->hintSlow ? 6u : 4u) << 21 | (u32)PPC_EQ << 16, S_E, K_NONE, U_BR, L_FX, NF_NEED, same, ea, spot);
    const u32 put = nd_raw(t, ppc_d(36, 0, 0, 0), S_ST, K_NONE, U_LS, L_FX, NF_NEED, t->tapeAt, spot, 0);
    t->nd[look].mac = MK_LOOK;
    t->nd[put].ord = (u16)look;
    tape_need(t, put);
    return look;
}

static void t2_tape(T2 *t, u32 k)
{
    const int grows = t->j->path == 5;
    const u32 log = grows && t->j->tapeLog; /* one word more */
    const u32 lead = grows ? 0 : 4 * (u32)t->j->tape;
#if defined(CX_PC_RUN)
    if (tape_known(tape_spot(t->head, t->nInsn))) /* it should be a load */
    {
        extern u32 g_cxTapeAt[2];
        const u32 op = cx_load_be32((const u8 *)t->j->sys->bus.ram + (t->pc & 0x3FFFFFFFu)), p = op >> 26;
        g_cxTapeAt[(p >= 32 && p < 36) || (p >= 40 && p < 44) || p == 46 || (p >= 48 && p < 52) || p == 56 || p == 57 || p == 31]++;
    }
#endif
    for (; k < t->nLoad && t->nTape < T2_TAPE + log; k++)
    {
        const LoadRec l = t->load[k];
        u32 i, n, look = 0;
        V v;
        if (l.root == N_CTX || !tape_known(tape_spot(t->head, t->nInsn)) || !tape_ring(t->j)) continue;
        for (i = log; i < t->nTape && (t->tapeRoot[i] != l.root || (t->tapeOff[i] ^ l.off) >> 6); i++) {}
        if (i < t->nTape) continue; /* the same line, most likely */
        if (!t->nTape)
        {
            t->tapeAt = (u16)nd_raw(t, ppc_d(32, 0, JR_CPU, (u32)JOFF(tapeAt)), S_0, K_G, U_LS, L_LD, 0, 0, 0, 0);
            t->tapeFrom = t->tapeAt;
            if (grows && !log)
            {
                n = nd_raw(t, ppc_d(32, 0, JR_CPU, (u32)JOFF(tapeDist)), S_0, K_G, U_LS, L_LD, 0, 0, 0, 0);
                n = nd_raw(t, ppc_x(0, 0, 0, 266, 0), S_X, K_G, U_FX, L_FX, 0, t->tapeAt, n, 0);
                t->tapeFrom = (u16)nd_raw(t, 20u << 26 | 0u << 11 | 0u << 6 | 12u << 1, S_I, K_G, U_FX, L_FX, NF_TIED, n, t->tapeAt, 0);
            }
        }
        if (t->nd[l.n].shape == S_X) v = v_n(nd_pure(t, ppc_x(0, 0, 0, 266, 0), S_X, K_G, U_FX, L_FX, 0, t->nd[l.n].a[0], t->nd[l.n].a[1], 0, 64));
        else v = v_add(v_n(t->nd[l.n].a[0]), (u32)(s32)(s16)t->nd[l.n].w);
        i = mat(t, v);
        if (!t->nTape)
        {
            if (grows && !log && tape_known(tape_spot(t->head, CX_JIT_TAPE_LOOK))) look = tape_look(t, i);
            t->tapeOn = (u16)nd_raw(t, 0, S_D, K_G, U_FX, L_FX, 0, t->tapeAt, 0, 0);
            n = nd_raw(t, 20u << 26 | 0u << 11 | 0u << 6 | 12u << 1, S_I, K_G, U_FX, L_FX, NF_TIED, t->tapeOn, t->tapeAt, 0); /* it is a ring */
            n = nd_raw(t, ppc_d(36, 0, JR_CPU, (u32)JOFF(tapeAt)), S_STH, K_NONE, U_LS, L_FX, NF_NEED, n, 0, 0);
            t->nd[n].ord = (u16)look;
            t->tapeMove = (u16)n;
            tape_need(t, n);
            tape_need(t, nd_raw(t, ppc_x(0, 0, 0, 278, 0), S_DCB, K_NONE, U_LS, L_FX, NF_NEED, t->tapeAt, 0, 0)); /* the tape itself */
            if (grows && !log) tape_need(t, nd_raw(t, ppc_x(0, 0, 0, 278, 0), S_DCB, K_NONE, U_LS, L_FX, NF_NEED, t->tapeFrom, 0, 0));
            t->tapePut = (u16)t->n;
            if (log)
            {
                n = nd_raw(t, ppc_d(14, 0, 0, t->number), S_0, K_G, U_FX, L_FX, 0, 0, 0, 0);
                n = nd_raw(t, ppc_d(36, 0, 0, 0u - CX_JIT_TAPE_BIAS), S_ST, K_NONE, U_LS, L_FX, NF_NEED, n, t->tapeAt, 0);
                t->tapeNode[t->nTape++] = (u16)n;
                tape_need(t, n);
            }
        }
        n = nd_raw(t, ppc_d(36, 0, 0, 4 * t->nTape - CX_JIT_TAPE_BIAS - lead), S_ST, K_NONE, U_LS, L_FX, NF_NEED, i, t->tapeAt, 0);
        t->tapeRoot[t->nTape] = l.root;
        t->tapeOff[t->nTape] = l.off;
        t->tapeNode[t->nTape] = (u16)n;
        tape_need(t, n);
        t->nd[t->tapeOn].w = ppc_d(14, 0, 0, 4 * ++t->nTape);
    }
}

/* The words that are due soon are read and their lines asked for, all of them whatever way the trace is left later on: the loads they belong to are somewhere else */
static void t2_place(T2 *t, u32 from, u32 p);
static void tape_read(T2 *t)
{
    const u32 n0 = t->n;
    if (t->j->path == 5 && t->j->tapeLog) return;
    for (u32 i = 0; i < t->nTape; i++)
    {
        const u32 n = nd_raw(t, ppc_d(32, 0, 0, 4 * i - CX_JIT_TAPE_BIAS), S_D, K_G, U_LS, L_LD, 0, t->tapeFrom, 0, 0);
        if (t->j->tapeTry != 1) tape_need(t, nd_raw(t, ppc_x(0, 0, 0, 278, 0), S_DCB, K_NONE, U_LS, L_FX, NF_NEED, t->j->tapeTry == 2 ? t->tapeAt : n, 0, 0));
        else t->nd[n].flags |= NF_NEED;
    }
    if (t->nTape) t2_place(t, n0, t->tapePut);
}

/* What is known at the entry: only where things are */
static void t2_begin(T2 *t, CxJit *j, u32 head)
{
    const u32 *at;
    u32 k;
    t->j = j;
    t->c = &j->sys->cpu;
    t->head = head;
    t->nInsn = 0;
    t->n = 1;
    t->nd[0].flags = 0;
    t->crMod = 0;
    t->caMod = 0;
    t->ca.kind = CA_LIVE;
    t->ca.n = 0;
    t->nExit = t->nSnap = t->nMem = t->memAt = t->nLoad = t->nStore = t->nRange = 0;
    t->chain = t->lastExit = 0;
    t->fail = 0;
    t->conv = 0;
    t->fpUsed = 0;
    t->msrUsed = 0;
    t->nEst = 0;
    t->nWord = 0;
    t->skipPc = 0;
    t->gqrUsed = 0;
    t->fifoBytes = t->nFifo = t->fifoFrom = t->fifoAt = 0;
    t->nTape = t->tapeAt = 0;
    t->low = 0;
    t->nIs = 0;
    t->sure = P_ONE;
    t->guessed = 0;
    t->ways = 0;
    t->nGoal = 0;
    memset(t->goals, 0, sizeof(t->goals));
    if ((at = head_at(head, 0)) != NULL && !(g_cxT2Ways & 2))
    {
        t->ways = s_ways[at - s_head];
        if (!(g_cxT2Ways & 4)) memcpy(t->goals, s_goals[at - s_head], sizeof(t->goals));
    }
    t->dirs = 1;
    t->nTurn = 0;
    t->chance = 0;
    t->endReg = v_k(0);
    t->nCall = 0;
    k = cx_load_be32((const u8 *)j->sys->bus.ram + (head & 0x3FFFFFFFu));
    t->entered = (k >> 15) == (0x94218000u >> 15) || (k & 0xFC1FFFFFu) == 0x7C0802A6u; /* stwu r1,-n(r1) or mflr: the first thing a function with registers to put away does */
    t->spAt = 0;
    t->oldLoads = 0;
    t->endNode = 0;
    t->bothN = t->extra = t->eeSel = 0;
    memset(t->hash, 0, sizeof(t->hash));
    memset(t->live, 0, sizeof(t->live));
    memset(t->liveCr, 0, sizeof(t->liveCr));
    for (k = 0; k < R_COUNT; k++) t->g[k].n = N_LIVE, t->g[k].off = 0, t->defAt[k] = 0;
    for (k = 0; k < 8; k++)
        for (u32 i = 0; i < 4; i++) t->cr[k].b[i].n = N_LIVE, t->cr[k].b[i].set = 0;
    for (k = 0; k < CX_JIT_GSLOTS; k++)
    {
        u32 n, r;
        if (!(j->pinMask >> k & 1)) continue;
        r = (u32)j->pin[k];
        n = nd_raw(t, 0, S_0, K_G, U_FX, L_FX, NF_LIVE, 0, 0, 0);
        t->nd[n].bits = r == 1 ? 32 : 64;
        t->nd[n].imm = (s32)k;
        t->live[r] = (u16)n;
        t->g[r] = v_n(n);
    }
    k = nd_raw(t, 0, S_0, K_C, U_FX, L_FX, NF_LIVE, 0, 0, 0);
    t->liveCr[0] = (u16)k;
    cr_live(t, 0);
    t->crMod = 0;
}

/* The nodes for the way from `head` on. 0: there is nothing that would be worth it */
static int t2_trace(T2 *t, CxJit *j, u32 head, u32 most)
{
    u32 pc = head, k, endPc = 0, from = head, n0;
    int kind = E_END;
    Sets dead;
    t2_begin(t, j, head);
    for (;;)
    {
        u32 op, next = pc + 4;
        const u32 loads = t->nLoad;
        int r, other = 0;
        if (pc == t->skipPc) /* done together with the one before: no end between the two, the register is not what the game has there */
        {
            t->pc = pc;
            if (!t2_word(t, pc, &op) || !t2_int(t, pc, op) || t->fail) return 0;
            if (t->j->tape) t2_tape(t, loads);
            sp_note(t);
            t->pcs[t->nInsn++] = pc;
            pc = next;
            continue;
        }
        t->end = END_MOST;
        if (t->nInsn >= most || t->n > T2_NODE - 700 || t->nExit > T2_EXIT - 6 || t->nSnap > T2_SNAP - 500 || t->nStore > T2_INSN ||
            t->nLoad > T2_LOADS - 100)
            break;
        t->end = END_SURE;
        if (t->nInsn >= 24 && t->sure < P_ONE / (u32)g_cxT2Sure) break;
        t->end = END_GUESS;
        if (t->guessed > 2) break;
        t->end = END_LOOP;
        if (pc == head && t->nInsn >= (u32)g_cxT2Loop) break;
        t->end = END_STOP;
        if (t2_stop_at(t, pc, &other) && t->nInsn) break;
        t->end = END_OTHER;
        if (other && pc != head && t->nInsn >= (u32)g_cxT2Other) break;
        t->end = END_LEARNED;
        if (cx_jit_fm_learned(j, pc) || cx_jit_ck_site(j, pc) || !t2_word(t, pc, &op)) break;
        t->end = END_OP;
        t->endOp = op;
        t->pc = pc;
        t->chance = 0;
        k = op >> 26;
        if (k == 16 || k == 18 || k == 19)
        {
            r = t2_branch(t, pc, op, &next);
            if (r == T2_NO && k == 19) r = t2_int(t, pc, op) ? T2_GO : T2_NO;
        }
        else r = t2_int(t, pc, op) ? T2_GO : T2_NO;
        if (t->fail) return 0;
        if (r == T2_NO) break;
        if (t->j->tape) t2_tape(t, loads);
        sp_note(t);
        t->pcs[t->nInsn++] = pc;
        for (; t->bothN; t->bothN--, t->bothAt += 4) t->pcs[t->nInsn++] = t->bothAt;
        if (next != pc + 4 || r == T2_END)
        {
            range_add(t, from, pc + 4);
            from = next;
        }
        pc = next;
        if (r == T2_END)
        {
            kind = E_REG;
            t->end = END_REG;
            break;
        }
    }
    t->last = pc;
    if (kind == E_END)
    {
        if (from != pc) range_add(t, from, pc);
        endPc = pc;
    }
    if (t->nInsn < 3 || t->fail) return 0;
    /* What will have to be in memory at the end goes there as soon as it is known. And values with an offset for the pinned registers are made */
    t->nBody = t->n;
    tape_read(t);
    n0 = t->n;
    t2_dead(t, kind, endPc, &dead);
    s_endDead = dead;
    memset(t->homeNode, 0, sizeof(t->homeNode));
    for (k = 0; k < R_COUNT; k++)
    {
        const int slot = k < R_F ? pin_slot(t, k) : -1;
        const u32 p = t->defAt[k];
        u32 v, s;
        LoadRec *l;
        if (k == R_CR || unmodified(t, k)) continue;
        if (slot >= 0)
        {
            if ((g_cxT2Dead & 2) && (k < 32 ? dead.g >> k & 1 : k == R_LR ? dead.x & X_LR : 0)) continue;
            if (t->g[k].n && !t->g[k].off) continue;
            v = mat(t, t->g[k]);
            t2_place(t, n0, p);
            n0 = t->n;
            t->g[k] = v_n(v);
            continue;
        }
        if (k < 32 ? dead.g >> k & 1 : k == R_CTR ? dead.x & X_CTR : 0) continue;
        if (k >= R_F && (((k & 1 ? dead.f1 : dead.f0) >> ((k - R_F) >> 1) & 1) || is_ctiw(t, t->g[k].n))) continue; /* two halves: at the end */
        v = k < R_F ? mat(t, t->g[k]) : t->g[k].n;
        s = nd_raw(t, k < R_F ? ppc_d(36, 0, JR_CPU, (u32)home_of(k)) : ppc_d(54, 0, JR_CPU, (u32)home_of(k)), S_STH, K_NONE, U_LS, L_FX,
                   NF_STORE | NF_HOME | NF_NEED, v, 0, 0);
        t->nd[s].imm = (s32)k;
        t2_place(t, n0, p);
        n0 = t->n;
        t->homeNode[k] = (u16)s;
        for (u32 i = 0; i < t->nLoad; i++) /* whoever reads the old value there has to be first */
        {
            l = &t->load[i];
            if (l->root == N_CTX && l->off == home_of(k)) t->nd[l->n].war = (u16)s;
        }
    }
    k = nd_raw(t, 0, S_0, K_NONE, U_BR, L_FX, NF_EXIT | NF_NEED, 0, 0, 0);
    t->pos[k] = (u16)t->nBody;
    t->endNode = k;
    if (t->fail) return 0;
    {
        Exit *e = t2_state(t, kind, k, endPc, t->endReg, t->nInsn);
        t->nd[k].imm = (s32)(e - t->ex);
        chain_add(t, k);
    }
    t->cycles = t->nInsn;
    return !t->fail;
}

/* ---- order ---- */

/* node n has to wait for p, which it does not use */
static u32 lat_ord(const Nd *p, const Nd *u, u32 pn)
{
    if (u->mac != MK_LHS || (u->flags & NF_MAC) || u->ord != pn || !(p->flags & NF_STORE)) return 0;
    return u->cls == K_F || p->shape == S_STX || (p->w >> 26) >= 48 ? 60 : 40;
}

static u32 lat_to(const Nd *p, const Nd *u)
{
    switch (p->lat)
    {
    case L_LDF: return u->unit == U_LS ? 5 : 3;
    case L_FP: return 10;
    case L_MUL: return u->unit == U_LS ? 12 : 9;
    case L_FCMP: return 24;
    case L_SLOW: return 16;
    case L_DIV: return 40;
    case L_FDIV: return 74;
    default: return u->unit == U_LS ? 5 : 2;
    }
}

/* all nodes in the order of the game, those made at the end where they belong; nodes nobody needs are left out */
static void t2_sequence(T2 *t)
{
    u32 k, i, m = 0;
    u16 last[2] = { 0, 0 };
    memset(t->insHead, 0, (t->nBody + 1) * sizeof(u16));
    for (k = t->n - 1; k >= t->nBody; k--) /* backwards: then the lists are forwards */
        if (k != t->endNode)
        {
            t->insNext[k] = t->insHead[t->pos[k]];
            t->insHead[t->pos[k]] = (u16)k;
        }
    for (k = 1; k <= t->nBody; k++)
    {
        for (i = t->insHead[k]; i; i = t->insNext[i]) t->seq[m++] = (u16)i;
        if (k < t->nBody) t->seq[m++] = (u16)k;
    }
    t->seq[m++] = (u16)t->endNode;
    /* stores to registers' places: behind the last exit that counts on the old value, before the first one that counts on the new */
    for (k = 0; k < m; k++)
    {
        Nd *d = &t->nd[t->seq[k]];
        if (d->flags & NF_HOME)
        {
            d->ord = last[0];
            t->useAt[last[1]++] = t->seq[k];
        }
        else if (d->flags & NF_EXIT)
        {
            last[0] = t->seq[k];
            for (i = 0; i < last[1]; i++) t->nd[t->useAt[i]].fe = t->seq[k];
            last[1] = 0;
        }
        else if ((d->mac == MK_TAPE || d->mac == MK_LOOK) && !(d->flags & NF_MAC)) t->useAt[last[1]++] = t->seq[k];
    }
    /* who is needed */
    for (k = m; k-- > 0;)
    {
        Nd *d = &t->nd[t->seq[k]];
        if (d->fe && !(d->flags & NF_HOME)) d->flags |= NF_NEED;
        if (!(d->flags & NF_NEED)) continue;
        for (i = 0; i < 3; i++) t->nd[d->a[i]].flags |= NF_NEED;
    }
    for (k = i = 0; k < m; k++)
        if ((t->nd[t->seq[k]].flags & (NF_NEED | NF_LIVE)) == NF_NEED) t->seq[i++] = t->seq[k];
    t->nSeq = i;
}

static void t2_edge(T2 *t, u32 from, u32 to)
{
    t->use[t->useAt[from]++] = (u16)to;
    t->npred[to]++;
}

struct Ready { u32 prio, est; u16 k, n, unit; }; /* nobody has to come before it any more. k: its place in the sequence */
static struct { Ready e[64]; u16 at[T2_NODE]; u32 n; } s_ready;

static inline void ready_add(T2 *t, u32 k)
{
    const u32 n = t->seq[k];
    Ready *e = &s_ready.e[s_ready.n++];
    e->prio = t->prio[n];
    e->est = t->est[n];
    e->k = (u16)k;
    e->n = (u16)n;
    e->unit = t->nd[n].unit;
}

static int t2_order(T2 *t, u32 window) /* window: so many nodes ahead */
{
    u32 k, i, sum, first, done, in = 0, T, step = g_cxT2Group ? g_cxT2Group : 2;
    Nd *nd = t->nd;
    /* who waits for whom: for each node a list */
    memset(t->useAt, 0, (t->n + 1) * sizeof(u32));
    for (k = 0; k < t->nSeq; k++)
    {
        const u32 n = t->seq[k];
        const Nd *d = &nd[n];
        for (i = 0; i < 3; i++) t->useAt[d->a[i]]++;
        t->useAt[d->ord]++;
        if (d->war) t->useAt[n]++;
        if (d->fe) t->useAt[n]++;
        t->npred[n] = 0;
        t->est[n] = 0;
        t->prio[n] = 0;
        t->pos[n] = 0;
    }
    for (k = 0, sum = 0; k <= t->n; k++)
    {
        const u32 c = t->useAt[k];
        t->useAt[k] = sum;
        sum += c;
    }
    if (sum > T2_USES) return 0;
    for (k = 0; k < t->nSeq; k++)
    {
        const u32 n = t->seq[k];
        const Nd *d = &nd[n];
        for (i = 0; i < 3; i++)
            if (d->a[i] && !(nd[d->a[i]].flags & NF_LIVE)) t2_edge(t, d->a[i], n);
        if (d->ord && (nd[d->ord].flags & NF_NEED)) t2_edge(t, d->ord, n);
        if (d->war && (nd[d->war].flags & NF_NEED)) t2_edge(t, n, d->war);
        if (d->fe) t2_edge(t, n, d->fe);
    }
    /* useAt[n] is the end of the list now, nextUse[n] how long it is */
    memset(t->nextUse, 0, t->n * sizeof(u16));
    for (k = 0; k < t->nSeq; k++)
    {
        const u32 n = t->seq[k];
        const Nd *d = &nd[n];
        for (i = 0; i < 3; i++)
            if (d->a[i] && !(nd[d->a[i]].flags & NF_LIVE)) t->nextUse[d->a[i]]++;
        if (d->ord && (nd[d->ord].flags & NF_NEED)) t->nextUse[d->ord]++;
        if (d->war && (nd[d->war].flags & NF_NEED)) t->nextUse[n]++;
        if (d->fe) t->nextUse[n]++;
    }
    for (k = t->nSeq; k-- > 0;) /* how long is the way to the end from here */
    {
        const u32 n = t->seq[k], end = t->useAt[n];
        u32 best = 0;
        for (i = end - t->nextUse[n]; i < end; i++)
        {
            const u32 u = t->use[i];
            const u32 l = nd[u].a[0] == n || nd[u].a[1] == n || nd[u].a[2] == n ? lat_to(&nd[n], &nd[u]) : lat_ord(&nd[n], &nd[u], n);
            best = max2(best, t->prio[u] + l);
        }
        t->prio[n] = best + ((nd[n].flags & NF_EXIT) ? 1 : (nd[n].mac == MK_TAPE || nd[n].mac == MK_LOOK) && !(nd[n].flags & NF_MAC) ? 8 : 0);
        t->est[n] = 0;
    }
    for (k = 0; k < t->nSeq; k++) s_ready.at[t->seq[k]] = (u16)k;
    s_ready.n = 0;
    window = min2(window, 64);
    first = done = T = 0;
    while (done < t->nSeq)
    {
        u32 slot, unit = 99;
        for (slot = 0; slot < 2; slot++)
        {
            const Ready *b = NULL, *e;
            u32 best, soon = 0xFFFFFFFFu, end;
            while (first < t->nSeq && t->pos[t->seq[first]]) first++;
            if (first >= t->nSeq) break;
            for (end = min2(first + window, t->nSeq); in < end; in++)
                if (!t->npred[t->seq[in]]) ready_add(t, in);
            for (e = s_ready.e; e < s_ready.e + s_ready.n; e++)
            {
                if (e->unit == unit) continue;
                if (e->est > T)
                {
                    if (e->est < soon) soon = e->est;
                    continue;
                }
                if (!b || e->prio > b->prio || (e->prio == b->prio && e->k < b->k)) b = e;
            }
            if (!b)
            {
                if (slot) break;
                if (soon == 0xFFFFFFFFu) return 0;
                T = soon;
                slot--;
                continue;
            }
            best = b->n;
            unit = b->unit;
            s_ready.e[b - s_ready.e] = s_ready.e[--s_ready.n];
            t->pos[best] = 1;
            t->out[done++] = (u16)best;
            for (i = t->useAt[best] - t->nextUse[best]; i < t->useAt[best]; i++)
            {
                const u32 u = t->use[i];
                const u32 l = nd[u].a[0] == best || nd[u].a[1] == best || nd[u].a[2] == best ? lat_to(&nd[best], &nd[u]) : lat_ord(&nd[best], &nd[u], best);
                if (T + l > t->est[u]) t->est[u] = T + l;
                if (!--t->npred[u] && s_ready.at[u] < in) ready_add(t, s_ready.at[u]);
            }
        }
        T += step;
    }
    t->nOut = done;
    return 1;
}

/* ---- registers ---- */

enum { T2_FIFO_REG = 12 }; /* has the place in the FIFO at the entry */
enum { T2_POOL = 0x2DFFFFFC /* r2-r24, r26, r27, r29 */, T2_PATS = 1 << JR_HP | 1 << JR_RAM, T2_NONE = 0xFFFF };
/* r25 counts, r31 is the game's state, r0 is used in between, r1 the stack. r28 and r30 only ever hold addresses of the window */
static const u8 s_order[] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 29, 2, 13, 27, 26, 24, 23, 22, 21, 20, 19, 18, 17, 16, 15, 14 };
static const u8 s_orderC[] = { 0, 2, 5, 6, 7, 1 }; /* 3 and 4: see CxJit::stateCr */

static inline void mw(T2 *t, u32 w)
{
    if (t->nPart[AT_MAIN] < T2_MAIN) t->mainW[t->nPart[AT_MAIN]++] = w;
    else t->fail = 1;
}

static void use_add(T2 *t, u32 n, u32 q, u32 soft, int fill)
{
    if (!n || n >= N_CTX) return;
    if (fill) t->use[t->useAt[n]] = (u16)(q << 1 | soft);
    t->useAt[n]++;
}

static void use_exit(T2 *t, const Exit *e, u32 q, const u8 *homeDone, int fill)
{
    u32 k, i;
    for (k = 0; k < CX_JIT_GSLOTS; k++) use_add(t, e->pin[k].n, q, 1, fill);
    for (k = 0; k < e->count; k++)
    {
        const Snap *s = &t->snap[e->first + k];
        if (homeDone[s->r]) continue;
        use_add(t, s->v.n, q, 1, fill);
        use_add(t, hi_of(t, s->v.n), q, 1, fill);
    }
    use_add(t, e->reg.n, q, 1, fill);
    if (e->caMod && e->ca.kind != CA_CONST && e->ca.kind != CA_LIVE) use_add(t, e->ca.n, q, 1, fill);
    for (k = 0; k < 8; k++)
        if ((e->crMod >> (7 - k) & 1) || (!k && (e->crLive & 0x80)))
            for (i = 0; i < 4; i++) use_add(t, e->cr[k].b[i].n, q, 1, fill);
}

/* for each node the places where it is needed, in the order of the code */
static int t2_uses(T2 *t)
{
    u8 homeDone[R_COUNT];
    u32 fill, q, k, sum = 0;
    memset(t->useAt, 0, (t->n + 1) * sizeof(u32));
    for (fill = 0; fill < 2; fill++)
    {
        memset(homeDone, 0, sizeof(homeDone));
        for (q = 0; q < t->nOut; q++)
        {
            const Nd *d = &t->nd[t->out[q]];
            for (k = 0; k < 3; k++) use_add(t, d->a[k], q, 0, (int)fill);
            if (d->flags & NF_EXIT) use_exit(t, &t->ex[d->imm], q, homeDone, (int)fill);
            if (d->flags & NF_HOME) homeDone[d->imm] = 1;
        }
        if (fill) break;
        for (k = 0; k <= t->n; k++)
        {
            const u32 c = t->useAt[k];
            t->useAt[k] = sum;
            t->npred[k < T2_NODE ? k : 0] = (u16)c;
            sum += c;
        }
        if (sum > T2_USES) return 0;
    }
    /* useAt: behind the last one; npred: how many there are; nextUse: how many are over */
    for (k = 0; k < t->n; k++) t->nextUse[k] = 0;
    return 1;
}

static u32 next_use(T2 *t, u32 n, u32 q) /* the first one behind q */
{
    const u32 from = t->useAt[n] - t->npred[n];
    while (t->nextUse[n] < t->npred[n] && (u32)(t->use[from + t->nextUse[n]] >> 1) <= q) t->nextUse[n]++;
    return t->nextUse[n] < t->npred[n] ? t->use[from + t->nextUse[n]] : T2_NONE;
}

static u32 spill_place(T2 *t)
{
    u32 k;
    if (!t->spillFree)
    {
        t->fail = 1;
        return 0;
    }
    k = (u32)__builtin_ctz(t->spillFree);
    t->spillFree &= t->spillFree - 1;
    return k;
}
static inline s32 spill_off(u32 k) { return JOFF(t2Spill) + 8 * (s32)k; }

static void drop_node(T2 *t, u32 n) /* nobody needs it any more */
{
    const s32 r = t->reg[n];
    if (r >= 0)
    {
        if (t->nd[n].cls == K_G) t->own[r] = 0;
        else if (t->nd[n].cls == K_F) t->fown[r] = 0;
        else t->cown[r] = 0;
        t->reg[n] = -1;
    }
    if (t->spill[n] >= 0)
    {
        t->spillFree |= 1u << t->spill[n];
        t->spill[n] = -1;
    }
}

/* keep the value of a register somewhere else */
static void push_out(T2 *t, u32 n)
{
    const Nd *d = &t->nd[n];
    const u32 r = (u32)t->reg[n];
    if (!(d->flags & NF_REMAKE) && t->home[n] < 0 && t->spill[n] < 0)
    {
        t->spill[n] = (s16)spill_place(t);
        if (d->cls == K_G) mw(t, ppc_ds(62, r, JR_CPU, spill_off((u32)t->spill[n]), 0));
        else mw(t, ppc_d(54, r, JR_CPU, (u32)spill_off((u32)t->spill[n])));
        t->cntSpill++;
    }
    if (d->cls == K_G) t->own[r] = 0;
    else t->fown[r] = 0;
    t->reg[n] = -1;
}

static s32 victim(T2 *t, const u16 *own, u32 mask, u32 q)
{
    s32 best = -1, bestV = -1;
    for (u32 m = mask; m; m &= m - 1)
    {
        const u32 r = (u32)__builtin_ctz(m), n = own[r], u = next_use(t, n, q);
        const Nd *d = &t->nd[n];
        s32 v = u == T2_NONE ? 100000 : (s32)(u >> 1) - (s32)q;
        if (u != T2_NONE && (u & 1)) v += 64;
        if (!(d->flags & NF_REMAKE) && t->home[n] < 0 && t->spill[n] < 0) v -= v / 3;
        if (v > bestV) bestV = v, best = (s32)r;
    }
    return best;
}

static u32 get_g(T2 *t, s32 hint, u32 lock, u32 q)
{
    u32 used = 0, i, second = 0;
    s32 v;
    for (i = 0; i < 32; i++)
        if (t->own[i]) used |= 1u << i;
    if (hint >= 0 && (T2_POOL & ~used & ~lock) >> hint & 1)
    {
        t->pat[hint] = 0;
        return (u32)hint;
    }
    for (i = 0; i < sizeof(s_order); i++)
    {
        const u32 r = s_order[i];
        if ((used | lock) >> r & 1) continue;
        if (!t->pat[r]) return r;
        if (!second) second = r;
    }
    if (second)
    {
        t->pat[second] = 0;
        return second;
    }
    v = victim(t, t->own, T2_POOL & ~lock, q);
    if (v < 0)
    {
        t->fail = 1;
        return 3;
    }
    push_out(t, t->own[v]);
    t->pat[v] = 0;
    return (u32)v;
}

static u32 get_f(T2 *t, u32 lock, u32 q)
{
    u32 i, used = 0;
    s32 v;
    for (i = 0; i < 32; i++)
        if (t->fown[i]) used |= 1u << i;
    used |= lock;
    if (~used) return (u32)__builtin_ctz(~used);
    v = victim(t, t->fown, ~lock, q);
    if (v < 0)
    {
        t->fail = 1;
        return 0;
    }
    push_out(t, t->fown[v]);
    return (u32)v;
}

static u32 get_c(T2 *t, s32 hint)
{
    if (hint >= 0 && !t->cown[hint]) return (u32)hint;
    for (u32 i = 0; i < sizeof(s_orderC); i++)
        if (!t->cown[s_orderC[i]]) return s_orderC[i];
    t->fail = 1;
    return 0;
}

static u32 word_of(const Nd *d, u32 r, u32 r0, u32 r1, u32 r2)
{
    const u8 *s = s_shape[d->shape];
    u32 w = d->w;
    if (s[0] != 31) w |= r << s[0];
    if (s[1] != 31) w |= r0 << s[1];
    if (s[2] != 31) w |= r1 << s[2];
    if (s[3] != 31) w |= r2 << s[3];
    return w;
}

static u32 reload(T2 *t, u32 n, u32 lock, u32 q)
{
    const Nd *d = &t->nd[n];
    u32 r;
    if (t->reg[n] >= 0) return (u32)t->reg[n];
    if (d->cls == K_C)
    {
        t->fail = 1;
        return 0;
    }
    if (d->cls == K_F)
    {
        r = get_f(t, lock, q);
        if (d->flags & NF_REMAKE) mw(t, word_of(d, r, 0, 0, 0)), t->cntRemake++;
        else mw(t, ppc_d(50, r, JR_CPU, (u32)(t->home[n] >= 0 ? t->home[n] : spill_off((u32)t->spill[n]))));
        t->fown[r] = (u16)n;
    }
    else
    {
        r = get_g(t, t->hint[n], lock, q);
        if (d->flags & NF_REMAKE) mw(t, word_of(d, r, 0, 0, 0)), t->cntRemake++;
        else if (t->home[n] >= 0) mw(t, ppc_d(32, r, JR_CPU, (u32)t->home[n]));
        else mw(t, ppc_ds(58, r, JR_CPU, spill_off((u32)t->spill[n]), 0));
        t->own[r] = (u16)n;
        t->pat[r] = (d->flags & NF_HOST) != 0;
    }
    if (!(d->flags & NF_REMAKE) && t->home[n] < 0 && t->spill[n] < 0) t->fail = 1;
    t->cntReload++;
    t->reg[n] = (s8)r;
    return r;
}

static void take_g(T2 *t, u32 n, u32 r, int pat)
{
    t->own[r] = (u16)n;
    t->pat[r] = (u8)pat;
    t->reg[n] = (s8)r;
}

/* the address in the window for the game's address in register r0 */
static u32 emit_fold(T2 *t, u32 n, u32 a0, u32 r0, int dies, u32 lock, u32 q)
{
    u32 i, r = 0;
    s32 v;
    if (dies && t->nd[a0].bits <= 32 && !(t->nd[a0].flags & NF_LIVE))
    {
        drop_node(t, a0);
        mw(t, 20u << 26 | JR_HP << 21 | r0 << 16 | 0u << 11 | 0u << 6 | 1u << 1);
        return r0;
    }
    if (!t->own[JR_HP]) r = JR_HP;
    else if (!t->own[JR_RAM]) r = JR_RAM;
    else
        for (i = 0; i < sizeof(s_order) && !r; i++)
            if (t->pat[s_order[i]] && !t->own[s_order[i]] && !(lock >> s_order[i] & 1)) r = s_order[i];
    if (!r)
    {
        for (i = 0; i < sizeof(s_order) && !r; i++)
            if (!t->own[s_order[i]] && !(lock >> s_order[i] & 1)) r = s_order[i];
        if (!r)
        {
            v = victim(t, t->own, (T2_POOL | T2_PATS) & ~lock, q);
            if (v < 0) t->fail = 1, v = 3;
            r = (u32)v;
            push_out(t, t->own[r]);
        }
        if (!t->pat[r] && r != JR_HP && r != JR_RAM)
        {
            mw(t, ppc_x(JR_HP, r, JR_HP, 444, 0));
            t->cntMove++;
        }
    }
    (void)n;
    mw(t, 20u << 26 | r0 << 21 | r << 16 | 0u << 11 | 2u << 6 | 31u << 1);
    return r;
}

/* ---- the ways out ---- */

struct Out
{
    T2 *t;
    u32 *w;
    u32 *n, cap, part;
};

static void ow(Out *o, u32 w)
{
    if (*o->n < o->cap) o->w[(*o->n)++] = w;
    else o->t->fail = 1;
}

static void ow_k(Out *o, u32 r, u32 c) /* a number into a register */
{
    const s32 lo = (s32)(s16)c;
    if (fits16((s32)c)) ow(o, ppc_d(14, r, 0, c));
    else
    {
        ow(o, ppc_d(15, r, 0, c >> 16));
        if (c & 0xFFFF) ow(o, ppc_d(24, r, r, c & 0xFFFF));
    }
    (void)lo;
}

static void ow_add(Out *o, u32 r, u32 s, s32 off) /* s is not r0 */
{
    if (!off)
    {
        if (r != s) ow(o, ppc_x(s, r, s, 444, 0));
        return;
    }
    if (fits16(off))
    {
        ow(o, ppc_d(14, r, s, (u32)off));
        return;
    }
    ow(o, ppc_d(15, r, s, ((u32)off + 0x8000u) >> 16));
    if (off & 0xFFFF)
    {
        if (!r)
        {
            ow(o, ppc_d(24, 0, 0, 0)); /* cannot be: nobody asks for r0 here */
            o->t->fail = 1;
        }
        ow(o, ppc_d(14, r, r, (u32)off));
    }
}

/* the value of a node that is in no register into r */
static void ow_load(Out *o, u32 r, u32 n)
{
    T2 *t = o->t;
    const Nd *d = &t->nd[n];
    if (d->flags & NF_REMAKE) ow(o, word_of(d, r, 0, 0, 0));
    else if (t->home[n] >= 0) ow(o, ppc_d(32, r, JR_CPU, (u32)t->home[n]));
    else if (t->spill[n] >= 0) ow(o, ppc_ds(58, r, JR_CPU, spill_off((u32)t->spill[n]), 0));
    else t->fail = 1;
}

static void ow_mfocrf(Out *o, u32 r, u32 x) { ow(o, 0x7C100026u | r << 21 | (0x80u >> x) << 12); }

/* a field of the game's cr from the outcomes it is made of into field x; the field it is in anyway if that is possible */
static u32 ow_field(Out *o, const Field *f, u32 spare)
{
    T2 *t = o->t;
    u32 k, i;
    const u32 n = f->b[0].n;
    int plain = n && n < N_CTX;
    for (k = 0; k < 4; k++)
        if (f->b[k].n != n || f->b[k].set != (8u >> k))
            if (!(k == 3 && !f->b[k].set && n && (t->nd[n].flags & NF_ONE))) plain = 0;
    if (plain) return (u32)t->reg[n];
    for (k = 0; k < 4; k++)
    {
        const Bit b = f->b[k];
        const u32 bt = 4 * spare + k;
        u32 src[4], ns = 0, x;
        if (!b.set) { ow(o, 19u << 26 | bt << 21 | bt << 16 | bt << 11 | 193u << 1); continue; }
        if (b.set == 15) { ow(o, 19u << 26 | bt << 21 | bt << 16 | bt << 11 | 289u << 1); continue; }
        x = (u32)t->reg[b.n];
        for (i = 0; i < 4; i++)
            if (b.set & (8u >> i)) src[ns++] = 4 * x + i;
        ow(o, 19u << 26 | bt << 21 | src[0] << 16 | src[ns > 1 ? 1 : 0] << 11 | 449u << 1);
        for (i = 2; i < ns; i++) ow(o, 19u << 26 | bt << 21 | bt << 16 | src[i] << 11 | 449u << 1);
    }
    return spare;
}

/* half of the result of a fctiwz (n: the node that has it in its lower word) to a place in CxGekko */
static void ow_half(Out *o, u32 n, s32 at, u32 tmp)
{
    T2 *t = o->t;
    if (t->reg[n] >= 0)
    {
        ow(o, ppc_d(14, tmp, 0, (u32)at));
        ow(o, ppc_x((u32)t->reg[n], JR_CPU, tmp, 983, 0));
        return;
    }
    if ((t->nd[n].flags & NF_REMAKE) || (t->home[n] < 0 && t->spill[n] < 0)) t->fail = 1;
    ow(o, ppc_d(32, 0, JR_CPU, (u32)((t->home[n] >= 0 ? t->home[n] : spill_off((u32)t->spill[n])) + 4)));
    ow(o, ppc_d(36, 0, JR_CPU, (u32)at));
}

static u32 reg_or(const T2 *t, u32 n) { return n && n < N_CTX && t->reg[n] >= 0 ? 1u << t->reg[n] : 0; }

int g_cxT2Ic = 2;

/* Everything of the game to where the code behind the exit looks for it */
static void t2_leave(T2 *t, const Exit *e, const u8 *homeDone, Out *o)
{
    const u32 caN = e->caMod && e->ca.kind != CA_CONST && e->ca.kind != CA_LIVE ? e->ca.n : 0;
    u32 k, i, busy = 0, busyF = 0, busyC = 0, over = 0, tmp, spare = 9, pend = 0, goals = 0;
    struct { u8 dst, src, kind; s32 off; u16 n; } mv[CX_JIT_GSLOTS + 1];
    u16 moved[32 + 32];
    u32 nMv = 0, nMoved = 0;
    int own;
    /* registers something is read from here */
    for (k = 0; k < CX_JIT_GSLOTS; k++) busy |= reg_or(t, e->pin[k].n);
    busy |= reg_or(t, e->reg.n);
    for (k = 0; k < e->count; k++)
    {
        const Snap *s = &t->snap[e->first + k];
        if (homeDone[s->r]) continue;
        if (s->r < R_F) busy |= reg_or(t, s->v.n);
        else busyF |= reg_or(t, s->v.n) | reg_or(t, hi_of(t, s->v.n));
        over++;
    }
    busy |= reg_or(t, caN);
    for (k = 0; k < 8; k++)
        if ((e->crMod >> (7 - k) & 1) || (!k && (e->crLive & 0x80)))
            for (i = 0; i < 4; i++)
                if (e->cr[k].b[i].n && e->cr[k].b[i].n < N_CTX)
                {
                    if (t->reg[e->cr[k].b[i].n] < 0) t->fail = 1;
                    else busyC |= 1u << t->reg[e->cr[k].b[i].n];
                }
    for (k = 0; k < sizeof(s_orderC) && spare > 7; k++)
        if (!(busyC >> s_orderC[k] & 1) && s_orderC[k] != 1) spare = s_orderC[k];
    /* a value that is only at a place that is written here: first of all into a register */
    if (over)
        for (k = 0; k < CX_JIT_GSLOTS + 2 + e->count; k++)
        {
            const u32 n = k < CX_JIT_GSLOTS ? e->pin[k].n : k == CX_JIT_GSLOTS ? e->reg.n : k == CX_JIT_GSLOTS + 1 ? caN : t->snap[e->first + k - CX_JIT_GSLOTS - 2].v.n;
            u32 r = 0;
            if (k > CX_JIT_GSLOTS + 1 && homeDone[t->snap[e->first + k - CX_JIT_GSLOTS - 2].r]) continue;
            if (!n || n >= N_CTX || t->reg[n] >= 0) continue;
            if ((t->nd[n].flags & NF_REMAKE) || t->home[n] < 0 || t->spill[n] >= 0) continue;
            for (i = 0; i < e->count; i++)
                if (!homeDone[t->snap[e->first + i].r] && home_of(t->snap[e->first + i].r) == t->home[n]) break;
            if (i == e->count) continue;
            if (t->nd[n].cls == K_F)
            {
                if (!~busyF)
                {
                    t->fail = 1;
                    return;
                }
                r = (u32)__builtin_ctz(~busyF);
                busyF |= 1u << r;
                ow(o, ppc_d(50, r, JR_CPU, (u32)t->home[n]));
            }
            else
            {
                for (i = 0; i < sizeof(s_order) && !r; i++)
                    if (!(busy >> s_order[i] & 1)) r = s_order[i];
                if (!r)
                {
                    t->fail = 1;
                    return;
                }
                busy |= 1u << r;
                ow(o, ppc_d(32, r, JR_CPU, (u32)t->home[n]));
            }
            t->reg[n] = (s8)r;
            moved[nMoved++] = (u16)n;
        }
    for (tmp = 0, k = 0; k < sizeof(s_order) && !tmp; k++)
        if (!(busy >> s_order[k] & 1)) tmp = s_order[k];
    if (!tmp || t->fail)
    {
        t->fail = 1;
        return;
    }
    for (k = 0; k < e->count; k++)
    {
        const Snap *s = &t->snap[e->first + k];
        const s32 at = home_of(s->r);
        if (homeDone[s->r]) continue;
        if (s->r >= R_F)
        {
            if (is_ctiw(t, s->v.n))
            {
                ow_half(o, s->v.n, at + 4, tmp);
                ow_half(o, hi_of(t, s->v.n), at, tmp);
            }
            else if (t->reg[s->v.n] >= 0) ow(o, ppc_d(54, (u32)t->reg[s->v.n], JR_CPU, (u32)at));
            else
            {
                const s32 from = (t->nd[s->v.n].flags & NF_REMAKE) ? (s32)(s16)t->nd[s->v.n].w : t->home[s->v.n] >= 0 ? t->home[s->v.n] : spill_off((u32)t->spill[s->v.n]);
                if (!(t->nd[s->v.n].flags & NF_REMAKE) && t->home[s->v.n] < 0 && t->spill[s->v.n] < 0) t->fail = 1;
                ow(o, ppc_ds(58, 0, JR_CPU, from, 0));
                ow(o, ppc_ds(62, 0, JR_CPU, at, 0));
            }
            continue;
        }
        if (!s->v.n) ow_k(o, 0, (u32)s->v.off), i = 0;
        else if (t->reg[s->v.n] >= 0)
        {
            i = (u32)t->reg[s->v.n];
            if (s->v.off)
            {
                if (fits16(s->v.off)) ow(o, ppc_d(14, 0, i, (u32)s->v.off)), i = 0;
                else ow_add(o, tmp, i, s->v.off), i = tmp;
            }
        }
        else
        {
            ow_load(o, tmp, s->v.n);
            if (s->v.off) ow_add(o, tmp, tmp, s->v.off);
            i = tmp;
        }
        ow(o, ppc_d(36, i, JR_CPU, (u32)at));
    }
    if (e->fifo)
    {
        ow(o, ppc_d(32, tmp, JR_CPU, (u32)JOFF(gatherLen)));
        ow(o, ppc_d(14, tmp, tmp, e->fifo));
        ow(o, ppc_d(36, tmp, JR_CPU, (u32)JOFF(gatherLen)));
    }
    /* fields 1 to 7 of cr and the carry */
    if (e->crMod & 0x7F)
    {
        ow(o, ppc_d(32, tmp, JR_CPU, (u32)home_of(R_CR)));
        for (k = 1; k < 8; k++)
        {
            u32 x;
            if (!(e->crMod >> (7 - k) & 1)) continue;
            if (spare > 7) t->fail = 1;
            x = ow_field(o, &e->cr[k], spare & 7);
            ow_mfocrf(o, 0, x);
            ow(o, 20u << 26 | 0u << 21 | tmp << 16 | ((4 * x - 4 * k) & 31) << 11 | 4 * k << 6 | (4 * k + 3) << 1);
        }
        ow(o, ppc_d(36, tmp, JR_CPU, (u32)home_of(R_CR)));
    }
    if (e->caMod && e->ca.kind != CA_LIVE)
    {
        const Carry *c = &e->ca;
        if (c->kind == CA_CONST)
        {
            ow(o, ppc_d(32, tmp, JR_CPU, (u32)home_of(R_XER)));
            if (c->imm) ow(o, ppc_d(25, tmp, tmp, 0x2000));
            else ow(o, 21u << 26 | tmp << 21 | tmp << 16 | 0u << 11 | 3u << 6 | 1u << 1);
        }
        else
        {
            u32 r = tmp;
            if (t->reg[c->n] >= 0) r = (u32)t->reg[c->n];
            else ow_load(o, tmp, c->n);
            if (c->kind == CA_ADDI)
            {
                ow(o, ppc_md(r, tmp, 0, 32, 0));
                ow(o, ppc_d(14, tmp, tmp, (u32)c->imm));
                ow(o, ppc_md(tmp, tmp, 32, 63, 0));
                if (c->imm < 0) ow(o, ppc_d(26, tmp, tmp, 1));
            }
            else if (c->kind == CA_SRAWI)
            {
                ow(o, 21u << 26 | r << 21 | 0u << 16 | 1u << 11 | 31u << 6 | 31u << 1);
                ow(o, 21u << 26 | r << 21 | tmp << 16 | 0u << 11 | (32u - (u32)c->imm) << 6 | 31u << 1);
                ow(o, ppc_x(tmp, tmp, 0, 26, 0));
                ow(o, 21u << 26 | tmp << 21 | tmp << 16 | 27u << 11 | 31u << 6 | 31u << 1);
                ow(o, ppc_x(0, tmp, tmp, 60, 0));
            }
            else ow(o, ppc_md(r, tmp, 32, 63, 0));
            ow(o, ppc_d(32, 0, JR_CPU, (u32)home_of(R_XER)));
            ow(o, 20u << 26 | tmp << 21 | 0u << 16 | 29u << 11 | 2u << 6 | 2u << 1);
            ow(o, ppc_d(36, 0, JR_CPU, (u32)home_of(R_XER)));
        }
        if (c->kind == CA_CONST) ow(o, ppc_d(36, tmp, JR_CPU, (u32)home_of(R_XER)));
    }
    /* the pinned registers all at once, and the target */
    for (k = 0; k < CX_JIT_GSLOTS + 1; k++)
    {
        const V v = k < CX_JIT_GSLOTS ? e->pin[k] : e->reg;
        const u32 dst = k < CX_JIT_GSLOTS ? RCH(k) : 3;
        if (k == CX_JIT_GSLOTS && e->kind != E_REG) break;
        if (v.n == N_DEAD || (k < CX_JIT_GSLOTS && !(t->j->pinMask >> k & 1))) continue;
        mv[nMv].dst = (u8)dst;
        mv[nMv].off = v.off;
        mv[nMv].n = v.n;
        mv[nMv].src = 0;
        if (!v.n) mv[nMv].kind = 1;
        else if (t->reg[v.n] >= 0)
        {
            if ((u32)t->reg[v.n] == dst && !v.off) continue;
            mv[nMv].kind = 0;
            mv[nMv].src = (u8)t->reg[v.n];
        }
        else mv[nMv].kind = 2;
        pend |= 1u << nMv++;
    }
    for (;;)
    {
        u32 srcs = 0, did = 0, left = 0;
        for (k = 0; k < nMv; k++)
            if ((pend >> k & 1) && !mv[k].kind) srcs |= 1u << mv[k].src, left++;
        if (!left) break;
        for (k = 0; k < nMv; k++)
        {
            u32 others = 0;
            if (!(pend >> k & 1) || mv[k].kind) continue;
            for (i = 0; i < nMv; i++)
                if (i != k && (pend >> i & 1) && !mv[i].kind) others |= 1u << mv[i].src;
            if (others >> mv[k].dst & 1) continue;
            if (mv[k].src) ow_add(o, mv[k].dst, mv[k].src, mv[k].off);
            else
            {
                ow(o, ppc_x(0, mv[k].dst, 0, 444, 0));
                if (mv[k].off) ow_add(o, mv[k].dst, mv[k].dst, mv[k].off);
            }
            pend &= ~(1u << k);
            did = 1;
        }
        if (did) continue;
        /* in a circle: one of them waits in r0 */
        for (k = 0; !((pend >> k & 1) && !mv[k].kind); k++) {}
        {
            const u8 s = mv[k].src;
            ow(o, ppc_x(s, 0, s, 444, 0));
            for (i = 0; i < nMv; i++)
                if ((pend >> i & 1) && !mv[i].kind && mv[i].src == s) mv[i].src = 0;
        }
        (void)srcs;
    }
    for (k = 0; k < nMv; k++)
    {
        if (!(pend >> k & 1)) continue;
        if (mv[k].kind == 1) ow_k(o, mv[k].dst, (u32)mv[k].off);
        else
        {
            ow_load(o, mv[k].dst, mv[k].n);
            if (mv[k].off) ow_add(o, mv[k].dst, mv[k].dst, mv[k].off);
        }
    }
    k = (u32)pin_slot(t, R_LR);
    if (e->kind != E_REG && k < CX_JIT_GSLOTS && v_isk(e->pin[k]) && e->pc - (u32)e->pin[k].off >= 4096)
    {
        /* into a function that was called here: it comes back by the table */
        const u32 at = cx_jit_call_ahead(t->j, (u32)e->pin[k].off);
        if (at)
        {
            ow_k(o, 0, at);
            ow(o, cx_jit_fetch_op(at));
        }
    }
    if (g_cxT2Dead & 4) /* a test: whoever asks for one of them all the same gets nonsense. Floats only where the FPU is on: the code an interrupt has come into still needs its own */
    {
        const u32 cr = ~(u32)e->crLive & 0x7F, no = (cr & 0x40 ? 0x0F000000u : 0) | (cr & 0x20 ? 0x00F00000u : 0) | (cr & 0x10 ? 0x000F0000u : 0) | (cr & 8 ? 0xF000u : 0)
                         | (cr & 4 ? 0x0F00u : 0) | (cr & 2 ? 0x00F0u : 0) | (cr & 1 ? 0x000Fu : 0);
        ow_k(o, 0, 0xFFF7BAD0u);
        for (k = 0; k < 32; k++)
        {
            if ((e->deadG >> k & 1) && pin_slot(t, k) < 0) ow(o, ppc_d(36, 0, JR_CPU, (u32)home_of(k)));
            if (t->fpUsed && e->deadF[0] >> k & 1) ow(o, ppc_d(36, 0, JR_CPU, (u32)home_of(R_F + 2 * k)));
            if (t->fpUsed && e->deadF[1] >> k & 1) ow(o, ppc_d(36, 0, JR_CPU, (u32)home_of(R_F + 2 * k + 1)));
        }
        if (e->deadX & X_CTR) ow(o, ppc_d(36, 0, JR_CPU, (u32)home_of(R_CTR)));
        ow(o, ppc_d(32, 0, JR_CPU, (u32)home_of(R_CR)));
        ow(o, ppc_d(27, 0, 0, no >> 16));
        ow(o, ppc_d(26, 0, 0, no & 0xFFFF));
        ow(o, ppc_d(36, 0, JR_CPU, (u32)home_of(R_CR)));
        ow(o, ppc_d(32, 0, JR_CPU, (u32)home_of(R_XER)));
        if (e->deadX & X_CA) ow(o, ppc_d(27, 0, 0, 0x2000));
        ow(o, ppc_d(36, 0, JR_CPU, (u32)home_of(R_XER)));
    }
    if (e->crLive & 0x80)
    {
        const u32 at = *o->n, x = ow_field(o, &e->cr[0], spare & 7);
        if (spare > 7 && *o->n != at) t->fail = 1;
        if (x != 1) ow(o, 19u << 26 | 1u << 23 | x << 18);
    }
    if (e->kind == E_REG && o->part == AT_MAIN) /* the end of the trace: its targets may be known */
        while (t->nGoal + goals < GOALS && t->goals[t->nGoal + goals]) goals++;
    if (e->kind == E_REG) ow(o, 21u << 26 | 3u << 21 | 3u << 16 | 0u << 11 | 0u << 6 | 29u << 1);
    if (e->cycles) ow(o, ppc_d(14, JR_CYC, JR_CYC, 0u - e->cycles));
    if (t->nRel >= sizeof(t->rel) / sizeof(t->rel[0]) || t->nLink >= T2_LINK)
    {
        t->fail = 1;
        return;
    }
    for (k = 0; k < (goals > (u32)g_cxT2Ic ? goals : (u32)g_cxT2Ic) && e->kind == E_REG && t->nLink < T2_LINK && t->nRel + 1 < sizeof(t->rel) / sizeof(t->rel[0]); k++)
    {
        /* as in exit_to_reg_ret(): the first target that comes here stays, without the table. Or it is known already */
        const u32 to = k < goals ? t->goals[t->nGoal + k] : 0;
        ow(o, CX_JIT_IC_XORIS | to >> 16);
        ow(o, to ? CX_JIT_IC_CMPLWI | (to & 0xFFFC) : CX_JIT_IC_UNSET);
        ow(o, 0x40820000u | (to & GOAL_SURE && g_cxT2Hint ? 2u << 21 : 0) | 12u);
        t->rel[t->nRel].at = *o->n;
        t->rel[t->nRel].part = o->part;
        t->rel[t->nRel++].to = t->j->rtLinkReq;
        ow(o, 0x48000001u);
        t->link[t->nLink].at = *o->n;
        t->link[t->nLink].part = o->part;
        t->link[t->nLink++].pc = to ? to & ~3u : (u32)CX_JIT_LINK_PC_R3;
        ow(o, 0);
    }
    t->rel[t->nRel].at = *o->n;
    t->rel[t->nRel].part = o->part;
    /* The first instruction is one for the first stage after all: straight to its code. A link would lead back to this trace, for ever */
    own = e->kind != E_REG && e->pc == t->head && !e->cycles;
    t->rel[t->nRel++].to = e->kind == E_REG ? t->j->rtJumpR3 : own ? t->body : t->j->rtLinkReq;
    ow(o, e->kind == E_REG || own ? 0x48000000u : 0x48000001u);
    if (e->kind != E_REG && !own)
    {
        t->link[t->nLink].at = *o->n;
        t->link[t->nLink].part = o->part;
        t->link[t->nLink++].pc = e->pc;
        ow(o, 0);
    }
    while (nMoved) t->reg[moved[--nMoved]] = -1; /* only here */
}

/* ---- the code ---- */


static void t2_mac(T2 *t, const Nd *d, u32 r, u32 r0)
{
    if (d->mac == 1) /* a field of the game's cr from the word it is in */
    {
        mw(t, 21u << 26 | r0 << 21 | 0u << 16 | ((4 * (u32)d->imm - 4 * r) & 31) << 11 | 0u << 6 | 31u << 1);
        mw(t, 0x7C100120u | 0u << 21 | (0x80u >> r) << 12);
        return;
    }
    if (d->mac == MAC_BIT)
    {
        const Bit b = { d->a[0], (u16)d->imm };
        int turn;
        const int k = bit_test(t, b, &turn);
        mw(t, 0x7C100026u | r << 21 | (0x80u >> r0) << 12);
        mw(t, 21u << 26 | r << 21 | r << 16 | ((4 * r0 + (u32)k + 1) & 31) << 11 | 31u << 6 | 31u << 1);
        if (turn) mw(t, ppc_d(26, r, r, 1));
        return;
    }
    t->fail = 1;
}

/* This way out leaves the trace before all of its words are on the tape: the place goes back to the first one that is not there. Only where the tape grows; else what was there is as good */
static void tape_back(T2 *t, u32 n, Out *o)
{
    u32 k = 0, w;
    if (!t->nTape || t->j->path != 5 || t->j->tapeTry == 4 || !t->tapeGone || t->reg[t->tapeAt] < 0) return;
    while (k < t->nTape && t->tapeNode[k] < n) k++;
    if (k == t->nTape) return;
    w = (u32)t->reg[t->tapeAt];
    if (k)
    {
        ow(o, ppc_d(14, 0, w, 4 * k));
        ow(o, 20u << 26 | w << 21 | 0u << 16 | 0u << 11 | 0u << 6 | 12u << 1);
        w = 0;
    }
    ow(o, ppc_d(36, w, JR_CPU, (u32)JOFF(tapeAt)));
}

/* off to rtTapeKey and back: it leaves everything as it is */
static void emit_look(T2 *t, const Nd *d, const u32 *r)
{
    Out o;
    o.t = t;
    o.part = AT_FAR;
    o.n = &t->nPart[AT_FAR];
    o.w = t->stubW;
    o.cap = T2_STUB;
    t->fix[t->nFix].at = (u16)t->nPart[AT_MAIN];
    t->fix[t->nFix].part = AT_FAR;
    t->fix[t->nFix++].stub = (u16)*o.n;
    mw(t, word_of(d, 0, r[0], 0, 0));
    ow(&o, ppc_d(36, r[1], JR_CPU, (u32)JOFF(tapeKey)));
    ow(&o, ppc_d(36, r[2], JR_CPU, (u32)JOFF(tapeSpot)));
    t->rel[t->nRel].part = AT_FAR;
    t->rel[t->nRel].at = *o.n;
    t->rel[t->nRel++].to = t->j->rtTapeKey;
    ow(&o, 0x48000001u);
    t->lookAt = *o.n;
    t->lookTo = t->nPart[AT_MAIN];
    ow(&o, 0x48000000u);
}

static int t2_emit(T2 *t)
{
    u8 homeDone[R_COUNT];
    u32 q, k, i;
    const Exit *end = &t->ex[t->nd[t->endNode].imm];
    memset(homeDone, 0, sizeof(homeDone));
    memset(t->own, 0, sizeof(t->own));
    memset(t->fown, 0, sizeof(t->fown));
    memset(t->cown, 0, sizeof(t->cown));
    memset(t->pat, 0, sizeof(t->pat));
    t->pat[JR_HP] = t->pat[JR_RAM] = 1;
    t->spillFree = 0xFFFFFFFFu;
    t->nPart[AT_MAIN] = t->nPart[AT_NEAR] = t->nPart[AT_FAR] = t->nFix = t->nRel = t->nLink = t->lookTo = t->tapeGone = 0;
    t->cntReload = t->cntSpill = t->cntMove = t->cntRemake = 0;
    for (k = 0; k < t->n; k++)
    {
        t->reg[k] = -1;
        t->spill[k] = -1;
        t->home[k] = -1;
        t->hint[k] = -1;
    }
    if (!t2_uses(t)) return 0;
    for (k = 0; k < CX_JIT_GSLOTS; k++) /* where the end wants them */
        if (end->pin[k].n && end->pin[k].n < N_CTX) t->hint[end->pin[k].n] = (s8)RCH(k);
    if (end->cr[0].b[0].n && end->cr[0].b[0].n < N_CTX) t->hint[end->cr[0].b[0].n] = 1;
    for (q = t->nOut; q-- > 0;)
    {
        const Nd *d = &t->nd[t->out[q]];
        if ((d->flags & NF_TIED) && t->hint[t->out[q]] >= 0 && t->hint[d->a[0]] < 0) t->hint[d->a[0]] = t->hint[t->out[q]];
    }
    for (k = 1; k < t->n && (t->nd[k].flags & NF_LIVE); k++)
    {
        if (!t->npred[k] || k == t->fifoAt) continue; /* the place in the FIFO is behind this loop */
        if (t->nd[k].cls == K_G) take_g(t, k, RCH((u32)t->nd[k].imm), 0);
        else t->reg[k] = 1, t->cown[1] = (u16)k;
    }
    if (t->fifoAt && t->npred[t->fifoAt]) take_g(t, t->fifoAt, T2_FIFO_REG, 0);
    for (q = 0; q < t->nOut && !t->fail; q++)
    {
        const u32 n = t->out[q];
        const Nd *d = &t->nd[n];
        u32 r[3] = { 0, 0, 0 }, lock = 0, lockF = 0, rd = 0, tied = 0;
        t->at[q] = (u16)t->nPart[AT_MAIN];
        if (d->flags & NF_EXIT)
        {
            const Exit *e = &t->ex[d->imm];
            Out o;
            o.t = t;
            o.part = n == t->endNode ? AT_MAIN : e->often >= P_ONE / (u32)g_cxT2Often ? AT_NEAR : AT_FAR;
            o.n = &t->nPart[o.part];
            if (n == t->endNode)
            {
                o.w = t->mainW;
                o.cap = T2_MAIN;
                t2_leave(t, e, homeDone, &o);
                break;
            }
            o.w = o.part == AT_NEAR ? t->nearW : t->stubW;
            o.cap = o.part == AT_NEAR ? T2_NEAR : T2_STUB;
            if (t->reg[d->a[0]] < 0)
            {
                t->fail = 1;
                break;
            }
            t->fix[t->nFix].at = (u16)t->nPart[AT_MAIN];
            t->fix[t->nFix].part = (u16)o.part;
            t->fix[t->nFix++].stub = (u16)*o.n;
            /* A conditional branch the processor has to guess holds up the fetching of what comes behind it for 3 to 5 cycles, also when it is not taken. One that says itself
               that it will not be does not; when it is all the same, that costs 16 more. Most ways out are never taken */
            mw(t, word_of(d, 0, (u32)t->reg[d->a[0]], 0, 0) | (g_cxT2Hint && e->often < P_ONE / (u32)g_cxT2Hint ? 2u << 21 : 0));
            tape_back(t, n, &o);
            t2_leave(t, e, homeDone, &o);
            /* what only exits asked for may be over now */
            if (next_use(t, d->a[0], q) == T2_NONE) drop_node(t, d->a[0]);
            for (k = 0; k < CX_JIT_GSLOTS; k++)
                if (e->pin[k].n && e->pin[k].n < N_CTX && next_use(t, e->pin[k].n, q) == T2_NONE) drop_node(t, e->pin[k].n);
            for (k = 0; k < e->count; k++)
            {
                const V v = t->snap[e->first + k].v;
                const u32 hi = hi_of(t, v.n);
                if (v.n && next_use(t, v.n, q) == T2_NONE) drop_node(t, v.n);
                if (hi && next_use(t, hi, q) == T2_NONE) drop_node(t, hi);
            }
            if (e->reg.n && next_use(t, e->reg.n, q) == T2_NONE) drop_node(t, e->reg.n);
            if (e->caMod && e->ca.kind != CA_CONST && e->ca.kind != CA_LIVE && next_use(t, e->ca.n, q) == T2_NONE) drop_node(t, e->ca.n);
            for (k = 0; k < 8; k++)
                for (i = 0; i < 4; i++)
                    if (e->cr[k].b[i].n && e->cr[k].b[i].n < N_CTX && next_use(t, e->cr[k].b[i].n, q) == T2_NONE) drop_node(t, e->cr[k].b[i].n);
            continue;
        }
        if (d->flags & NF_HOME) /* the old value of this place is needed later on, but is only there */
        {
            const u32 old = t->live[d->imm];
            if (old && t->home[old] >= 0 && t->spill[old] < 0 && next_use(t, old, q) != T2_NONE)
            {
                const u32 x = reload(t, old, 0, q);
                if (t->nd[old].cls == K_F) lockF |= 1u << x; /* the new one must not push it out again */
                else lock |= 1u << x;
            }
        }
        for (k = 0; k < 3; k++)
        {
            if (!d->a[k]) continue;
            r[k] = reload(t, d->a[k], t->nd[d->a[k]].cls == K_F ? lockF : lock, q);
            if (t->nd[d->a[k]].cls == K_G) lock |= 1u << r[k];
            else if (t->nd[d->a[k]].cls == K_F) lockF |= 1u << r[k];
        }
        if (t->fail) break;
        if (d->flags & NF_FOLD)
        {
            rd = emit_fold(t, n, d->a[0], r[0], next_use(t, d->a[0], q) == T2_NONE, lock, q);
            if (t->reg[d->a[0]] >= 0 && next_use(t, d->a[0], q) == T2_NONE) drop_node(t, d->a[0]);
            take_g(t, n, rd, 1);
            if (next_use(t, n, q) == T2_NONE) drop_node(t, n);
            continue;
        }
        if (d->flags & NF_TIED)
        {
            const u32 a0 = d->a[0];
            if (next_use(t, a0, q) == T2_NONE && a0 != d->a[1])
            {
                rd = r[0];
                drop_node(t, a0);
                if (!(T2_POOL >> rd & 1)) /* an address: another register for the result */
                {
                    rd = get_g(t, t->hint[n], lock, q);
                    mw(t, ppc_x(r[0], rd, r[0], 444, 0));
                }
            }
            else
            {
                rd = get_g(t, t->hint[n], lock, q);
                mw(t, ppc_x(r[0], rd, r[0], 444, 0));
                t->cntMove++;
            }
            tied = 1;
        }
        for (k = 0; k < 3; k++)
            if (d->a[k] && t->reg[d->a[k]] >= 0 && next_use(t, d->a[k], q) == T2_NONE) drop_node(t, d->a[k]);
        if (d->cls == K_G)
        {
            if (!tied) rd = get_g(t, t->hint[n], 0, q);
            take_g(t, n, rd, (d->flags & NF_HOST) != 0);
        }
        else if (d->cls == K_F)
        {
            rd = get_f(t, 0, q);
            t->fown[rd] = (u16)n;
            t->reg[n] = (s8)rd;
        }
        else if (d->cls == K_C)
        {
            rd = get_c(t, t->hint[n]);
            t->cown[rd] = (u16)n;
            t->reg[n] = (s8)rd;
        }
        t->at[q] = (u16)t->nPart[AT_MAIN];
        t->where[q] = 0;
        if (t->fifoAt && (d->flags & (NF_LOAD | NF_STORE)) && next_use(t, t->fifoAt, q) != T2_NONE)
            t->where[q] = (u16)((u32)(t->reg[t->fifoAt] + 1) | (u32)(t->spill[t->fifoAt] + 1) << 6);
        if (n == t->tapeMove && t->nTape) t->tapeGone = 1;
        if (d->flags & NF_MAC) t2_mac(t, d, rd, r[0]);
        else if (d->mac == MK_LOOK) emit_look(t, d, r);
        else mw(t, word_of(d, rd, r[0], r[1], r[2]));
        if (d->flags & NF_CTX) t->home[n] = (s16)d->imm;
        if (d->flags & NF_HOME)
        {
            const u32 g = (u32)d->imm, old = t->live[g];
            homeDone[g] = 1;
            if (old && t->home[old] == home_of(g)) t->home[old] = -1;
            if (d->a[0] && !(t->nd[d->a[0]].flags & NF_WIDE) && t->home[d->a[0]] < 0) t->home[d->a[0]] = (s16)home_of(g);
        }
        if (d->cls != K_NONE && next_use(t, n, q) == T2_NONE) drop_node(t, n);
    }
    return !t->fail;
}

/* ---- in place ---- */

int g_cxT2Then = 1, g_cxT2Much = 20000, g_cxT2Few = 1;
int g_cxT2Wild, g_cxT2Apart = 1, g_cxT2Often = 32, g_cxT2Past = 1, g_cxT2Both = 8, g_cxT2Cut = 1, g_cxT2Far = 16, g_cxT2Line = 31, g_cxT2Hint = 16, g_cxT2Out = 1, g_cxT2Ways = 1;
int g_cxT2, g_cxT2Again = 1, g_cxT2Dead = 11, g_cxT2Look = 120, g_cxT2Every = 50000, g_cxT2Hits = 2, g_cxT2Sample = 100, g_cxT2Most = 200, g_cxT2Other = 48, g_cxT2Loop = 60, g_cxT2Sure = 6, g_cxT2Gap = 2000000, g_cxT2Max, g_cxT2Window, g_cxT2Group;
CxJitT2Stats g_cxT2Stats;

struct T2Ref /* a piece of the game's code, within one page */
{
    u32 from, to;
    u32 next;  /* same page, or the next free one; all of them + 1 */
    u32 more;  /* same trace */
    u32 rec;   /* 0: the trace is gone */
};

struct T2Rec
{
    CxJitBlock *head;
    u32 *code;
    const u32 *acc; /* accesses to memory: word of the code << 8 | instruction of the trace, bytes for the FIFO before it << 16 | T2::where; then the way:
                       instruction, address */
    u32 refs;
    u16 nCode, nWords, nAcc, nRun, nInsn, fifo;
    u32 pc;
    const u32 *outs; /* the ways out that lie apart */
    u16 nMains;      /* words before them */
    u16 clock;       /* word of the code: the look at the clock, everybody comes by there */
    u16 hook;        /* there is a jump to one of the hooks instead, + 1 */
    u8 tape, told;   /* TAPE_*; as in s_told, and 2: some of its loads wait */
    const u16 *want; /* the types and scales it has made sure of, see T2::gqrWant */
    u16 gqrs;        /* for these */
    u8 sure, past;   /* bits of the MSR that are right: 1 PR, 2 FP. past: word of the code behind the guards, 0: they are always needed */
    u32 conv;        /* T2::conv */
    u32 turn;        /* it goes the wrong way, and s_ways knows a better one */
    u64 dirs;        /* T2::dirs */
    u32 goal[GOALS]; /* T2::goal */
    u8 goalAt[GOALS], nGoal, ends; /* ends: with a jump by a register, the last one of its branches */
    u8 end;          /* END_* */
    u8 seen;         /* so often it was seen running, up to 255 */
};

enum { T2_RECS = 16384, T2_REFS = 120000, T2_PAGES = CX_RAM_ALLOC >> 12 };
static T2 *s_t2;
static T2Rec *s_rec;
static T2Ref *s_ref;
static u32 *s_page, s_nRec, s_nRef, s_refFree, s_refsFree, s_refPage; /* the first free one, how many there are; how far refs_sweep() is */
static u32 s_lives[T2_RECS / 32]; /* a bit for each trace that is there: soon most of those that were ever made are not, and to look at one of them takes a fetch from memory */

/* The first one that is there, from number k on. s_nRec: there is none */
static u32 rec_next(u32 k)
{
    u32 w;
    if (k >= s_nRec) return s_nRec;
    w = s_lives[k / 32] >> k % 32;
    if (!w)
    {
        k &= ~31u;
        do
        {
            k += 32;
            if (k >= s_nRec) return s_nRec;
        } while (!(w = s_lives[k / 32]));
    }
    for (; !(w & 1); w >>= 1) k++;
    return k;
}

/* ---- the time that is left ---- */

#if defined(__PPU__)
static inline u64 t2_clock(void) { u64 t; do __asm__ __volatile__("mftb %0" : "=r"(t)); while (!(u32)t); return t; } /* with a lower half of 0 the upper one may still be the old one */
#else
static inline u64 t2_clock(void) { return 0; }
#endif

void cx_jit_t2_time(CxJit *j, u32 us) { j->t2Until = t2_clock() + 80ull * us + 1; }

/* us until the field is over. A million: nobody has said that, it does not matter how long something takes */
u32 cx_jit_t2_left_us(const CxJit *j)
{
    u64 now;
    if (!j->t2Until) return 1000000;
    now = t2_clock();
    return j->t2Until > now && j->t2Until - now < 80 * 1000000 ? (u32)(j->t2Until - now) / 80 : 0;
}

/* What takes longer than a moment waits for a field with enough time for it, but not for ever */
enum { STEP_ROUND, STEP_PLAN, STEP_ASK, STEPS, STEP_WAIT = 90 /* fields */, STEP_REST = 400 /* us */, STEP_SMALL = 1200 /* us: there is still time for some of the small ones */, STEP_LONG = 6000 /* us: a stop by the disk must not keep this away */ };
static u32 s_stepCost[STEPS] = { 2000, 2500, 3000 }, s_stepWait[STEPS]; /* us */
static u64 s_stepAt;

static int step_may(const CxJit *j, int what)
{
    if (cx_jit_t2_left_us(j) < s_stepCost[what] + STEP_REST && ++s_stepWait[what] < STEP_WAIT) return 0;
    s_stepWait[what] = 0;
    s_stepAt = t2_clock();
    return 1;
}

static void step_did(int what)
{
    u64 dt;
    u32 took, *cost = &s_stepCost[what];
    if (!s_stepAt) return;
    dt = t2_clock() - s_stepAt;
    s_stepAt = 0;
    took = dt < 80ull * STEP_LONG ? (u32)(dt / 80) : (u32)STEP_LONG;
    *cost = took > *cost ? took : *cost - (*cost - took) / 4;
}
static u32 s_mainAt, s_mainEnd, s_outAt, s_outEnd; /* places for traces and for their ways out in the code memory, see t2_room() */
enum { FM_LIST = 4096, PLAN_MOST = 6000 };
static u16 *s_plan;                             /* heads in the order in which the game came by */
static u32 s_planN, s_planAt, *s_fmList;        /* accesses the first stage has learned are not to memory, for the file */

/* A race of Mario Kart begins with ten thousand blocks of the first stage that nobody has needed until then, and each takes 50 us to make. So the file also says
   which ones the game came by, in its order: until the code memory was emptied for the first time ([0]: the start, the menus) and later ([1]) */
struct Known
{
    u32 pc;  /* the lower two bits: so many times the program has been started since the game came by */
    u32 sum; /* known_sum(), but the lower bits: CxJitBlock::fifoReg (6) and gqrs (5), so many instructions it has (6), 0: as many as there are, and which ways out were taken (8) */
};
enum { KNOWN_MOST = 40960, KNOWN_FEW = 1000, KNOWN_NOTES = 0x1FFFFFF, KNOWN_GQRS = 31, KNOWN_CUT = 11, KNOWN_WAYS = 17, CUT_BITS = 17 };
static Known *s_known[2], *s_knownTmp;
static u32 s_nKnown[2], s_knownAt, s_later;
static struct Use { u8 used, open, cut, ways; } *s_use; /* for each block: the last instruction (+ 1) with a way out that was taken, see cx_jit_use_note(), and all of those ways */
static u32 *s_cuts, s_useMost;                         /* pc >> 2, 26 bits, and the number of instructions */
static u8 *s_cutWays;                                  /* in the same order: the ways out that were taken */

static int s_planTape; /* the plan is one of tape_plan() */
static void learn_free(void);
static void learn_forget(CxJit *j);
static void hook_gone(CxJit *j, const T2Rec *r);
static int tape_file(int (*io)(void *user, void *p, u32 bytes), void *user, int in);
int cx_jit_t2_init(CxJit *j)
{
    (void)j;
    rw_init();
    if (s_t2) return 0;
    s_t2 = (T2 *)cx_big_alloc(sizeof(T2));
    s_rec = (T2Rec *)calloc(T2_RECS, sizeof(T2Rec));
    s_ref = (T2Ref *)calloc(T2_REFS, sizeof(T2Ref));
    s_page = (u32 *)calloc(T2_PAGES, sizeof(u32));
    s_bias = (Bias *)calloc((size_t)1 << BIAS_BITS, sizeof(Bias));
    s_ind = (Indirect *)calloc((size_t)1 << IND_BITS, sizeof(Indirect));
    s_head = (u32 *)calloc((size_t)1 << HEAD_BITS, sizeof(u32));
    s_info = (Head *)calloc((size_t)1 << HEAD_BITS, sizeof(Head));
    s_ways = (u64 *)calloc((size_t)1 << HEAD_BITS, sizeof(u64));
    s_goals = (u32 (*)[GOALS])calloc((size_t)1 << HEAD_BITS, sizeof(*s_goals));
    s_gqr = (u32 (*)[8])calloc(GQR_SETS + 1, sizeof(*s_gqr));
    s_plan = (u16 *)calloc((size_t)1 << HEAD_BITS, sizeof(u16));
    s_fmList = (u32 *)calloc(FM_LIST, sizeof(u32));
    s_known[0] = (Known *)calloc(KNOWN_MOST, sizeof(Known));
    s_known[1] = (Known *)calloc(KNOWN_MOST, sizeof(Known));
    s_knownTmp = (Known *)calloc(KNOWN_MOST, sizeof(Known));
    s_nKnown[0] = s_nKnown[1] = s_knownAt = s_later = 0;
    s_useMost = j->blockCap;
    s_use = (Use *)calloc(s_useMost, sizeof(Use));
    s_cuts = (u32 *)calloc(1u << CUT_BITS, sizeof(u32));
    s_cutWays = (u8 *)calloc(1u << CUT_BITS, 1);
    s_learned = s_epoch = s_nGqr = s_planN = s_planAt = 0;
    s_conv = s_gqr ? s_gqr + GQR_MOST : NULL;
    s_nConv = 0;
    call_forget();
    s_convDrop = 0;
    if (s_t2 && s_rec && s_ref && s_page && s_bias && s_ind && s_head && s_info && s_ways && s_goals && s_gqr && s_plan && s_fmList && s_known[0] && s_known[1] && s_knownTmp && s_use && s_cuts && s_cutWays)
    {
        memset(s_t2, 0, sizeof(*s_t2));
        return 0;
    }
    cx_jit_t2_free();
    return -1;
}

static void ask_free(void);
static void path_free(void);
static void tape_free(void);
static void path_forget(CxJit *j);
void cx_jit_t2_free(void)
{
    if (s_t2) cx_big_free(s_t2);
    free(s_rec);
    free(s_ref);
    free(s_page);
    free(s_bias);
    free(s_ind);
    free(s_head);
    free(s_info);
    free(s_ways);
    free(s_goals);
    free(s_gqr);
    free(s_plan);
    free(s_fmList);
    free(s_known[0]);
    free(s_known[1]);
    free(s_knownTmp);
    s_known[0] = s_known[1] = s_knownTmp = NULL;
    free(s_use);
    free(s_cuts);
    free(s_cutWays);
    s_cutWays = NULL;
    s_use = NULL;
    s_cuts = NULL;
    s_head = NULL;
    s_info = NULL;
    s_ways = NULL;
    s_goals = NULL;
    s_gqr = s_conv = NULL;
    s_nConv = 0;
    s_plan = NULL;
    s_fmList = NULL;
    s_planN = s_planAt = 0;
    ask_free();
    path_free();
    learn_free();
    cx_jit_tape_mark(0, 0);
    tape_free();
    s_t2 = NULL;
    s_rec = NULL;
    s_ref = NULL;
    s_page = NULL;
    s_bias = NULL;
    s_ind = NULL;
    s_nRec = s_nRef = s_refFree = s_refsFree = s_refPage = 0;
    memset(s_lives, 0, sizeof(s_lives));
    s_stepCost[STEP_ROUND] = 2000;
    s_stepCost[STEP_PLAN] = 2500;
    s_stepCost[STEP_ASK] = 3000;
    memset(s_stepWait, 0, sizeof(s_stepWait));
    s_stepAt = 0;
}

/* ---- in which order the pieces run ----

   The number of a block says when the game came by for the first time: in a menu, while it was loading, in the first picture of a race. But what counts is the order in all the pictures
   after that, because cx_jit_stream() fetches what lies behind a piece. So now and then, while the game runs, all pieces are asked: a word of each becomes a call. cx_jit_first() puts
   the word back, and the piece gets the next number. The traces first, then the blocks. Who does not come by for some fields is not part of what always runs.

   There are thirty thousand of them, far more than fit into the time that a game leaves in one field. So who is to be asked is found out in parts before, and who did not come by gets
   his word back in parts afterwards. Only the calls are all written at once, or the parts would lie one after the other and not the pieces */
enum { ASK_FIELDS = 16, ASK_DONE = 0xFFFFFFFFu, ASK_NEAR = 4096, ASK_SOON = 12, ASK_FIND = 0, ASK_WAIT = 1, ASK_BACK = 2 };
#if defined(CX_PC_RUN)
enum { ASK_LOOK = 1 << 30, ASK_PUT = 1 << 30 };
#else
enum { ASK_LOOK = 1000, ASK_PUT = 1000 }; /* so many at a time */
#endif
static struct Ask { u32 at, was, block; } *s_ask; /* in the order of the addresses */
static u32 s_askMost, s_askAt;                    /* there is room for so many. The next one that is looked at */
static int s_askStep;
static u32 *s_turn, *s_turns, s_turnN;            /* for each block its number, 0: none. The blocks in that order */
static u32 s_askN, s_askField, s_askFit[2], s_askPairs[2]; /* [0]: traces, [1]: blocks */
static int s_asking, s_turnOk;                    /* 1: the traces, 2: the blocks. The order is complete */

static u32 ask_fit(u32 what) { return s_askPairs[what] ? s_askFit[what] * 100 / s_askPairs[what] : 100; }

u32 cx_jit_asked(u32 *fit)
{
    const u32 n = s_askPairs[0] + s_askPairs[1];
    if (fit) *fit = n ? (s_askFit[0] + s_askFit[1]) * 100 / n : 100;
    return s_turnOk ? s_turnN : 0;
}

static void ask_free(void)
{
    free(s_ask);
    free(s_turn);
    free(s_turns);
    s_ask = NULL;
    s_turn = s_turns = NULL;
    s_askN = s_turnN = 0;
    s_asking = s_turnOk = 0;
}

static void ask_forget(void) /* the code memory is empty */
{
    s_askN = s_turnN = s_askFit[0] = s_askFit[1] = s_askPairs[0] = s_askPairs[1] = 0;
    s_asking = s_turnOk = 0;
    if (s_turn) memset(s_turn, 0, s_useMost * sizeof(*s_turn));
}

static void ask_word(CxJit *j, u32 at, u32 word)
{
    u32 *p = (u32 *)(j->mem + at);
    *p = word;
    if (j->flushIcache) j->flushIcache(p, 4);
}

/* The same for many: ask_soon() for one that comes later, ask_put() for each, and then ask_put_done() for all of them */
#if defined(__PPU__)
static inline void ask_soon(const CxJit *j, u32 at) { __asm__ __volatile__("dcbt 0,%0" : : "b"(j->mem + at)); }
static inline void ask_put(CxJit *j, u32 at, u32 word)
{
    *(u32 *)(j->mem + at) = word;
    __asm__ __volatile__("dcbst 0,%0" : : "b"(j->mem + at) : "memory");
}
static void ask_put_done(CxJit *j, u32 from, u32 to)
{
    __asm__ __volatile__("sync" : : : "memory");
    for (; from < to; from++) __asm__ __volatile__("icbi 0,%0" : : "b"(j->mem + s_ask[from].at) : "memory");
    __asm__ __volatile__("isync" : : : "memory");
}
#else
static inline void ask_soon(const CxJit *, u32) {}
static inline void ask_put(CxJit *j, u32 at, u32 word) { ask_word(j, at, word); }
static inline void ask_put_done(CxJit *, u32, u32) {}
#endif

static u32 ask_call(const CxJit *j, u32 at) { return 0x48000001u | ((u32)(s32)((const u8 *)j->rtFirst - (j->mem + at)) & 0x03FFFFFCu); }

static int ask_order(const void *a, const void *b)
{
    const u32 x = ((const Ask *)a)->at, y = ((const Ask *)b)->at;
    return x < y ? -1 : x > y;
}

/* Some of those that are to be asked now. 0: that was all */
static int ask_find(const CxJit *j)
{
    const u32 all = s_asking == 1 ? s_nRec : j->blockCount, to = all - s_askAt < (u32)ASK_LOOK ? all : s_askAt + ASK_LOOK;
    for (; s_askAt < to && s_askN < s_askMost; s_askAt++)
    {
        Ask *a = &s_ask[s_askN];
        const u32 *w;
        if (s_asking == 1)
        {
            const T2Rec *r;
            if ((s_askAt = rec_next(s_askAt)) >= to) break;
            r = &s_rec[s_askAt];
            if (!r->head || !r->head->gen || r->head->t2 != r->code) continue;
            a->block = (u32)(r->head - j->blocks);
            w = r->code + r->clock;
        }
        else
        {
            const CxJitBlock *b = &j->blocks[s_askAt];
            if (!b->valid || !b->gen || b->t2 || b->idle || b->vmPc) continue;
            a->block = s_askAt;
            w = cx_jit_linked(b);
        }
        a->at = (u32)((const u8 *)w - j->mem);
        s_askN++;
    }
    return s_askAt < all && s_askN < s_askMost;
}

static void ask_all(CxJit *j)
{
    u32 k;
    for (k = 1; k < s_askN && s_ask[k].at >= s_ask[k - 1].at; k++) { }
    if (k < s_askN) qsort(s_ask, s_askN, sizeof(*s_ask), ask_order);
    for (k = 0; k < s_askN; k++)
    {
        Ask *a = &s_ask[k];
        if (k + ASK_SOON < s_askN) ask_soon(j, a[ASK_SOON].at);
        a->was = *(const u32 *)(j->mem + a->at);
        ask_put(j, a->at, ask_call(j, a->at));
    }
    ask_put_done(j, 0, s_askN);
}

/* Those who did not come by, so many from the end of the list. 0: that was all */
static int ask_back(CxJit *j, u32 most)
{
    const u32 to = s_askN, from = to > most ? to - most : 0;
    u32 k;
    if (s_askStep == ASK_FIND) s_askN = 0; /* nobody has been called yet */
    else
    {
        for (k = from; k < to; k++)
        {
            const Ask *a = &s_ask[k];
            if (k + ASK_SOON < to) ask_soon(j, a[ASK_SOON].at);
            if (a->block != ASK_DONE && *(const u32 *)(j->mem + a->at) == ask_call(j, a->at)) ask_put(j, a->at, a->was);
        }
        ask_put_done(j, from, to);
        s_askN = from;
    }
    if (s_askN) return 1;
    free(s_ask);
    s_ask = NULL;
    s_askMost = 0;
    return 0;
}

static int ask_begin(const CxJit *j, int what)
{
    s_asking = what;
    s_askStep = ASK_FIND;
    s_askN = s_askAt = s_askField = 0;
    s_askMost = what == 1 ? s_nRec : j->blockCount;
    s_ask = s_askMost ? (Ask *)malloc(s_askMost * sizeof(Ask)) : NULL;
    if (!s_ask) s_askMost = 0;
    return 1;
}

void cx_jit_first(CxJit *j, u32 *at, u64 left)
{
    static u32 last;
    CxGekko *c = &j->sys->cpu;
    const u32 w = (u32)((const u8 *)at - j->mem);
    u32 lo = 0, hi = s_askN;
    c->cycles = c->sched.next - left;
    while (lo < hi)
    {
        const u32 m = (lo + hi) / 2;
        if (s_ask[m].at < w) lo = m + 1;
        else hi = m;
    }
    if (lo == s_askN || s_ask[lo].at != w) return; /* cannot be */
    ask_word(j, w, s_ask[lo].was);
    if (s_ask[lo].block == ASK_DONE || s_askStep != ASK_WAIT || s_turnN == s_useMost)
    {
        s_ask[lo].block = ASK_DONE;
        return;
    }
    if (s_turnN)
    {
        const u32 what = s_asking == 2;
        s_askPairs[what]++;
        if (w > last && w - last < ASK_NEAR) s_askFit[what]++;
    }
    last = w;
    s_turns[s_turnN++] = s_ask[lo].block;
    s_turn[s_ask[lo].block] = s_turnN;
    s_ask[lo].block = ASK_DONE;
}

int cx_jit_ask(CxJit *j, int start)
{
    int more;
    if (!s_t2 || !j->rtFirst || j->vmMode) return 0;
    if (start)
    {
        while (ask_back(j, 0xFFFFFFFFu)) { }
        if (!s_turn) s_turn = (u32 *)malloc(s_useMost * sizeof(u32));
        if (!s_turns) s_turns = (u32 *)malloc(s_useMost * sizeof(u32));
        if (!s_turn || !s_turns)
        {
            ask_free();
            return 0;
        }
        ask_forget();
        return ask_begin(j, 1);
    }
    if (!s_asking) return 0;
    switch (s_askStep)
    {
    case ASK_FIND:
        do more = s_askAt != ASK_DONE && ask_find(j); while (more && cx_jit_t2_left_us(j) > STEP_SMALL);
        if (more) return 1;
        s_askAt = ASK_DONE;
        if (!step_may(j, STEP_ASK)) return 1;
        ask_all(j);
        step_did(STEP_ASK);
        s_askStep = ASK_WAIT;
        return 1;
    case ASK_WAIT:
        if (++s_askField >= ASK_FIELDS) s_askStep = ASK_BACK;
        return 1;
    default:
        do more = ask_back(j, ASK_PUT); while (more && cx_jit_t2_left_us(j) > STEP_SMALL);
        if (more) return 1;
        if (s_asking == 1) return ask_begin(j, 2);
        break;
    }
    s_asking = 0;
    s_turnOk = s_learned = 1;
    CX_INFO("[t2] %u traces run all the time, %u %% of them in the order they lie in; %u blocks, %u %%", s_askPairs[0], ask_fit(0), s_askPairs[1], ask_fit(1));
    return 0;
}

/* the place of block k: first those whose turn is known, then the others as the game came by */
static u32 turn_place(u32 k)
{
    if (!s_turnOk || !s_turnN) return k;
    if (s_turn[k]) return min2(s_turn[k] - 1, 65535u);
    return s_turnN < 65535 ? s_turnN + (u32)((u64)k * (65535 - s_turnN) / s_useMost) : 65535;
}

/* The number of a block is its place in the order in which the game came by for the first time. Its code is to lie in that order the next time, or in a better one */
static u32 heads_order(const CxJit *j)
{
    u32 k, n = 0;
    for (k = rec_next(0); k < s_nRec; k = rec_next(k + 1))
    {
        const CxJitBlock *b = s_rec[k].head;
        const u32 *p;
        if (!b || !b->gen) continue; /* made ahead of time, and the game never came */
        p = head_at(b->pc, 0);
        if (!p) continue;
        s_info[p - s_head].when = s_epoch << 16 | turn_place((u32)(b - j->blocks));
        n++;
    }
    return n;
}

static int plan_order(const void *a, const void *b)
{
    const u32 x = s_info[*(const u16 *)a].when, y = s_info[*(const u16 *)b].when;
    return x < y ? -1 : x > y;
}

u32 cx_jit_t2_plan(const CxJit *j)
{
    u32 k;
    s_planN = s_planAt = 0;
    s_planTape = 0;
    if (!s_t2) return 0;
    heads_order(j);
    for (k = 0; k < 1u << HEAD_BITS; k++)
        if (s_head[k] > HEAD_GONE && s_info[k].gqr < GQR_SETS && (s_info[k].when >> 16) + HEAD_OLD >= s_epoch) s_plan[s_planN++] = (u16)k;
    qsort(s_plan, s_planN, sizeof(*s_plan), plan_order);
    if (s_planN > PLAN_MOST) s_planAt = s_planN - PLAN_MOST;
    return s_planN - s_planAt;
}

/* The next one, with the registers as the compiler saw them the last time. Whoever calls this puts them back afterwards. 0: that was all */
u32 cx_jit_t2_next(CxJit *j)
{
    CxGekko *c = &j->sys->cpu;
    while (s_planAt < s_planN)
    {
        const u32 at = s_plan[s_planAt++], pc = s_head[at];
        const Head *h = &s_info[at];
        static const u32 rough[2] = { 0x3FF00000u, 1 }, plain[2] = { 0x3FF00000u, 0 };
        u32 k;
        if (pc <= HEAD_GONE || !h->first || h->first != head_sum(j, pc)) continue; /* other code is there now, or none yet */
        for (k = 0; k < 32; k++) c->gpr[k] = 0x80400000u;
        c->lr = 0x80400000u;
        for (k = 0; k < HEAD_HW; k++)
            if (h->reg[k] < 32) c->gpr[h->reg[k]] = h->hw[k];
            else if (h->reg[k] == 32) c->lr = h->hw[k];
        for (k = 0; k < 64; k++) memcpy((u8 *)c->ps0 + 8 * k, h->low >> k & 1 ? plain : rough, 8);
        memcpy(&c->spr[CX_SPR_GQR0], s_gqr[h->gqr], 32);
        c->msr |= CX_MSR_FP;
        return pc;
    }
    return 0;
}

u32 cx_jit_t2_left(void) { return s_planN - s_planAt; }
void cx_jit_t2_stop(void) { s_planAt = s_planN; }

void cx_jit_use_new(CxJit *j, const CxJitBlock *b, u32 open, u32 cut, u32 ways)
{
    const u32 k = (u32)(b - j->blocks);
    if (!s_use || k >= s_useMost) return;
    s_use[k].used = 0;
    s_use[k].open = (u8)open;
    s_use[k].cut = (u8)cut;
    s_use[k].ways = (u8)(ways == 255 ? 0 : ways); /* 255: nothing was known */
}

void cx_jit_use_note(CxJit *j, const CxJitBlock *b, u32 word)
{
    const u32 k = (u32)(b - j->blocks), i = (word & 0xFF) + 1;
    if (!s_use || k >= s_useMost || (word & 0xF00000) != 0xF00000) return; /* a trace */
    if (s_use[k].used < i) s_use[k].used = (u8)i;
    s_use[k].ways |= (u8)(1u << (word >> 8 & 7));
}

static u32 cut_hash(u32 pc) { return (pc >> 2) * 0x9E3779B1u >> (32 - CUT_BITS); }

u32 cx_jit_known_cut(u32 pc, u32 *ways)
{
    u32 k, i;
    *ways = 255;
    if (!s_cuts) return 0;
    for (k = cut_hash(pc), i = 0; i < 8; i++)
    {
        const u32 at = (k + i) & ((1u << CUT_BITS) - 1), w = s_cuts[at];
        if (!w) return 0;
        if ((w ^ pc >> 2) & 0x3FFFFFF) continue;
        if (g_cxT2Ways) *ways = s_cutWays[at];
        return g_cxT2Cut ? w >> 26 : 0;
    }
    return 0;
}

static void cuts_new(void)
{
    u32 l, k, i;
    memset(s_cuts, 0, sizeof(u32) << CUT_BITS);
    for (l = 0; l < 2; l++)
    {
        const Known *list = s_known[l ? !s_later : s_later]; /* the one that counts now comes first */
        for (k = 0; k < s_nKnown[l ? !s_later : s_later]; k++)
        {
            const u32 cut = list[k].sum >> KNOWN_CUT & 63, ways = list[k].sum >> KNOWN_WAYS & 255, pc = list[k].pc & ~3u;
            if (!cut && ways == 255) continue;
            for (i = 0; i < 8; i++)
            {
                const u32 at = (cut_hash(pc) + i) & ((1u << CUT_BITS) - 1);
                if (s_cuts[at] && ((s_cuts[at] ^ pc >> 2) & 0x3FFFFFF)) continue;
                if (!s_cuts[at])
                {
                    s_cuts[at] = (pc >> 2 & 0x3FFFFFF) | cut << 26;
                    s_cutWays[at] = (u8)ways;
                }
                break;
            }
        }
    }
}

/* how many instructions the block should have the next time, 0: as many as there are */
static u32 block_cut(const CxJit *j, const CxJitBlock *b)
{
    const Use *u = &s_use[b - j->blocks];
    if (b->special || u->used > b->insns) return 0; /* the game went on behind it */
    if (!u->used || u->open > u->used || u->used == b->insns) return u->cut;
    return u->used;
}

static u32 known_sum(const CxJit *j, u32 pc)
{
    const u32 s = head_sum(j, pc) & ~KNOWN_NOTES;
    return s ? s : KNOWN_NOTES + 1u;
}

/* Made ahead of time, and the game has not come there. A block that can be left without cx_jit_use_note() may have run */
static int block_unused(const CxJitBlock *b, u32 k) { return !s_use[k].used && !s_use[k].open && !b->special && !b->t2; }

/* What ran since the code memory was empty, then what is known from before and did not run this time */
static void known_note(CxJit *j)
{
    Known *list = s_known[s_later], *to = s_knownTmp;
    const u32 turns = s_turnOk ? s_turnN : 0;
    u32 i, k, n = 0;
    if (j->blockCount < KNOWN_FEW) return;
    for (i = 0; i < turns + j->blockCount && n < KNOWN_MOST; i++)
    {
        const CxJitBlock *b;
        k = i < turns ? s_turns[i] : i - turns;
        b = &j->blocks[k];
        if (i >= turns && turns && s_turn[k]) continue; /* it is there already */
        if (!b->valid || !b->gen || b->idle || b->vmPc || b->pc >> 28 != 8 || block_unused(b, k)) continue;
        to[n].pc = b->pc;
        to[n++].sum = known_sum(j, b->pc) | b->fifoReg | (b->gqrs < KNOWN_GQRS ? b->gqrs : KNOWN_GQRS) << 6 | block_cut(j, b) << KNOWN_CUT | (u32)s_use[k].ways << KNOWN_WAYS;
    }
    for (k = 0; k < s_nKnown[s_later] && n < KNOWN_MOST; k++)
    {
        const u32 pc = list[k].pc & ~3u;
        const CxJitBlock *b = cx_jit_block_of(j, pc);
        if (b && b->gen && !block_unused(b, (u32)(b - j->blocks))) continue;
        to[n++] = list[k];
    }
    memcpy(list, to, n * sizeof(*to));
    memset(list + n, 0, (KNOWN_MOST - n) * sizeof(*to));
    s_nKnown[s_later] = n;
    s_learned = 1;
    cuts_new();
}

static void known_older(void)
{
    u32 l, k, n;
    for (l = 0; l < 2; l++)
    {
        Known *list = s_known[l];
        for (k = n = 0; k < s_nKnown[l]; k++)
            if ((list[k].pc & 3) != 3)
            {
                list[n] = list[k];
                list[n++].pc++;
            }
        s_nKnown[l] = n;
    }
}

/* Makes some of them: at most so many, looks at no more than so many. 0: that was all, or there is no room for more. -1: not now */
int cx_jit_known_make(CxJit *j, u32 most, u32 looks)
{
    CxGekko *c = &j->sys->cpu;
    const Known *list = s_known[s_later];
    if (!s_t2 || j->vmMode) return 0;
    if ((c->msr & (CX_MSR_IR | CX_MSR_DR)) != (CX_MSR_IR | CX_MSR_DR)) return -1;
    while (s_knownAt < s_nKnown[s_later] && looks--)
    {
        const Known *q = &list[s_knownAt++];
        const u32 pc = q->pc & ~3u, reg = q->sum & 31, was = c->gpr[reg], set = q->sum >> 6 & KNOWN_GQRS;
        u32 gqr[8];
        CxJitBlock *b;
        u32 phys;
        if ((known_sum(j, pc) ^ q->sum) & ~KNOWN_NOTES) continue; /* other code is there now, or none yet */
        if (cx_gekko_translate(c, pc, 0, 0, &phys) || phys != (pc & 0x3FFFFFFFu) || cx_jit_block_of(j, pc)) continue;
        if (reg) c->gpr[reg] = q->sum & 32 ? 0xCC010000u : 0xCC008000u; /* the compiler looks at these */
        memcpy(gqr, &c->spr[CX_SPR_GQR0], sizeof(gqr));
        if (set < s_nGqr) memcpy(&c->spr[CX_SPR_GQR0], s_gqr[set], sizeof(gqr));
        b = cx_jit_compile(j, pc, phys);
        c->gpr[reg] = was;
        memcpy(&c->spr[CX_SPR_GQR0], gqr, sizeof(gqr));
        if (!b)
        {
            s_knownAt = s_nKnown[s_later];
            break;
        }
        if (cx_jit_t2_known(pc)) b->t2Hits = (u8)(g_cxT2Hits - 1);
        g_cxT2Stats.blocks++;
        if (!--most) break;
    }
    return s_knownAt < s_nKnown[s_later];
}

void cx_jit_known_plan(void) { s_knownAt = 0; }

void cx_jit_t2_note(CxJit *j) /* the code memory is about to start from the beginning, everything is still there */
{
    if (!s_t2) return;
    known_note(j);
    if (j->blockCount >= KNOWN_FEW) s_later = 1;
}

void cx_jit_t2_reset(CxJit *j) /* the code memory starts from the beginning */
{
    if (!s_t2) return;
    s_knownAt = 0;
    call_forget();
    if (heads_order(j) >= HEAD_MANY && s_epoch < 65000) s_epoch++;
    memset(s_page, 0, T2_PAGES * sizeof(u32));
    s_convDrop = 0;
    s_nRec = s_nRef = s_refFree = s_refsFree = s_refPage = 0;
    memset(s_lives, 0, sizeof(s_lives));
    s_mainAt = s_mainEnd = s_outAt = s_outEnd = 0;
    ask_forget();
    path_forget(j);
    learn_forget(j);
}

enum { PARTS = 10 };
static u32 memory_sum(void *const *part, const u32 *size)
{
    u32 sum = 1, k, i;
    for (k = 0; k < PARTS; k++)
        for (i = 0; i < size[k] / 4; i++) sum = (sum ^ ((const u32 *)part[k])[i]) * 0x01000193u + (sum >> 15);
    return sum;
}

/* A file of version 6, as V0.1 has written them: two of the tables had half the size, there were no notes about the ways out of the known blocks and none about the ways of the traces.
   Without it the first race after an update would be as slow as the very first one. bytes, sum: what its beginning says. 0: all of it is there */
enum { OLDER = 6 };
static int memory_older(int (*io)(void *user, void *p, u32 bytes), void *user, void *const *part, const u32 *size, u32 bytes, u32 sum)
{
    enum { BIAS_WAS = BIAS_BITS - 1, IND_WAS = IND_BITS - 1 };
    Bias *bias = (Bias *)calloc((size_t)1 << BIAS_WAS, sizeof(Bias));
    Indirect *ind = (Indirect *)calloc((size_t)1 << IND_WAS, sizeof(Indirect));
    void *was[PARTS];
    u32 n[PARTS], k, l, all = 0;
    int bad = !bias || !ind;
    memcpy(was, part, sizeof(was));
    memcpy(n, size, sizeof(n));
    was[1] = bias;
    was[2] = ind;
    n[1] = sizeof(Bias) << BIAS_WAS;
    n[2] = sizeof(Indirect) << IND_WAS;
    n[8] = n[9] = 0;
    for (k = 0; k < PARTS; k++) all += n[k];
    bad |= all != bytes;
    for (k = 0; k < PARTS && !bad; k++) bad = n[k] && io(user, was[k], n[k]);
    if (!bad) bad = memory_sum(was, n) != sum;
    memset(s_bias, 0, size[1]);
    memset(s_ind, 0, size[2]);
    memset(s_ways, 0, size[8]);
    memset(s_goals, 0, size[9]);
    if (!bad)
    {
        for (k = 0; k < 1u << BIAS_WAS; k++)
        {
            Bias *b = bias[k].pc ? bias_at(bias[k].pc, 1) : NULL;
            if (b) *b = bias[k];
        }
        for (k = 0; k < 1u << IND_WAS; k++)
        {
            Indirect *b = ind[k].pc ? ind_at(ind[k].pc, 1) : NULL;
            if (b) *b = ind[k];
        }
        for (l = 0; l < 2; l++)
            for (k = 0; k < KNOWN_MOST; k++)
            {
                Known *q = &s_known[l][k];
                if (!q->pc) continue;
                q->sum |= 0xFFu << KNOWN_WAYS; /* any of them */
                if (!(q->sum & ~KNOWN_NOTES)) q->sum |= KNOWN_NOTES + 1; /* as known_sum() does it */
            }
    }
    free(bias);
    free(ind);
    return bad;
}

int cx_jit_t2_memory(CxJit *j, int (*io)(void *user, void *p, u32 bytes), void *user, int in)
{
    void *const part[PARTS] = { s_head, s_bias, s_ind, s_info, s_gqr, s_fmList, s_known[0], s_known[1], s_ways, s_goals };
    static const u32 size[PARTS] = { sizeof(u32) << HEAD_BITS, sizeof(Bias) << BIAS_BITS, sizeof(Indirect) << IND_BITS, sizeof(Head) << HEAD_BITS, (GQR_SETS + 1) * 32, FM_LIST * 4, KNOWN_MOST * sizeof(Known), KNOWN_MOST * sizeof(Known), sizeof(u64) << HEAD_BITS, sizeof(*s_goals) << HEAD_BITS };
    u32 mark[4] = { 0x48435432u, 8, 0, 0 }, was[4], k;
    int bad = 0;
    for (k = 0; k < PARTS; k++) mark[2] += size[k];
    if (!s_t2) return -1;
    if (!in)
    {
        if (!io || !s_learned) return !s_learned;
        heads_order(j);
        known_note(j);
        s_gqr[GQR_SETS][3] = s_nKnown[0];
        s_gqr[GQR_SETS][4] = s_nKnown[1];
        s_gqr[GQR_SETS][0] = s_nGqr; /* the last place is no set */
        s_gqr[GQR_SETS][1] = s_epoch;
        s_gqr[GQR_SETS][2] = cx_jit_fm_export(j, s_fmList, FM_LIST);
        s_gqr[GQR_SETS][5] = s_nConv;
        mark[3] = memory_sum(part, size);
        if (io(user, mark, sizeof(mark))) return -1;
        for (k = 0; k < PARTS; k++)
            if (io(user, part[k], size[k])) return -1;
        if (tape_file(io, user, 0)) return -1;
    }
    else
    {
        call_forget();
        if (io(user, was, sizeof(was)) || was[0] != mark[0]) return -1;
        if (was[1] == OLDER) bad = memory_older(io, user, part, size, was[2], was[3]);
        else
        {
            if (memcmp(was, mark, 12)) return -1;
            for (k = 0; k < PARTS; k++)
                if (io(user, part[k], size[k])) bad = 1;
            bad = bad || memory_sum(part, size) != was[3];
        }
        if (bad || s_gqr[GQR_SETS][0] > GQR_MOST || s_gqr[GQR_SETS][5] >= CONV_MOST || s_gqr[GQR_SETS][1] > 65000 || s_gqr[GQR_SETS][2] > FM_LIST ||
            s_gqr[GQR_SETS][3] > KNOWN_MOST || s_gqr[GQR_SETS][4] > KNOWN_MOST)
        {
            for (k = 0; k < PARTS; k++) memset(part[k], 0, size[k]); /* cut off or damaged: nothing is better than that */
            s_nGqr = s_epoch = s_nKnown[0] = s_nKnown[1] = s_nConv = 0;
            return -1;
        }
        s_nGqr = s_gqr[GQR_SETS][0];
        s_nConv = s_gqr[GQR_SETS][5];
        s_nKnown[0] = s_gqr[GQR_SETS][3];
        s_nKnown[1] = s_gqr[GQR_SETS][4];
        known_older();
        cuts_new();
        s_epoch = s_gqr[GQR_SETS][1] + 1; /* the program starts anew */
        cx_jit_fm_import(j, s_fmList, s_gqr[GQR_SETS][2]);
        tape_file(io, user, 1);
    }
    s_learned = 0;
    return 0;
}

void cx_jit_t2_learn(u32 pc, u32 op, u32 next)
{
    if (s_bias) t2_learn(pc, op, next);
}

u32 cx_jit_t2_list(u32 k, u32 *pc, u32 *insns, u32 *words, const u32 **code)
{
    if (k < s_nRec)
    {
        *pc = s_rec[k].pc;
        *insns = s_rec[k].nInsn;
        *words = s_rec[k].nCode;
        *code = s_rec[k].head ? s_rec[k].code : NULL;
    }
    return s_nRec;
}

#if defined(CX_PC_RUN)
void cx_jit_t2_ends(FILE *f)
{
    for (u32 k = 0; k < s_nRec; k++)
        if (s_rec[k].head) fprintf(f, "%08X %u %u %u %llX\n", s_rec[k].pc, s_rec[k].end, s_rec[k].nInsn, s_rec[k].nGoal, (unsigned long long)s_rec[k].dirs);
}
#endif

void cx_jit_t2_where(u32 k, const u32 **mains, const u32 **outs, u32 *n)
{
    const T2Rec *r = &s_rec[k];
    *mains = r->code;
    *outs = r->outs;
    n[0] = r->nMains;
    n[1] = r->nWords - r->nMains;
    n[2] = r->clock;
}

void cx_jit_t2_print(u32 k) /* the way of a trace through the game's code */
{
    const T2Rec *r = &s_rec[k];
    CX_INFO("[t2way] trace %u of %08X: %u instructions, %u words of code, %u with the exits", k, r->pc, r->nInsn, r->nCode, r->nWords);
    for (u32 i = 0; i < r->nRun; i++) CX_INFO("[t2way] from instruction %u on: %08X", r->acc[2 * (r->nAcc + i)], r->acc[2 * (r->nAcc + i) + 1]);
}

/* nobody goes there any more; whoever is in there finds the way out as before */
void cx_jit_t2_drop(CxJit *j, CxJitBlock *b)
{
    T2Rec *r;
    u32 k;
    if (!b->t2) return;
    r = &s_rec[b->t2Rec];
    hook_gone(j, r);
    b->t2 = NULL;
    b->entry = b->body;
    r->head = NULL;
    s_lives[b->t2Rec / 32] &= ~(1u << b->t2Rec % 32);
    for (k = r->refs; k; k = s_ref[k - 1].more)
    {
        T2Ref *f = &s_ref[k - 1];
        cx_jit_range_map(j, f->from, (f->to - f->from) / 4, -1);
        f->rec = 0;
    }
    r->refs = 0;
    g_cxT2Stats.dropped++;
    cx_jit_t2_unlink(j, b);
}

/* the game has written over code */
static u32 s_looked; /* so often that somebody was seen */
void cx_jit_t2_seen(const CxJitBlock *b)
{
    T2Rec *r = &s_rec[b->t2Rec];
    s_looked++;
    if (r->seen < 255) r->seen++;
}

void cx_jit_t2_written(CxJit *j, u32 phys, u32 len)
{
    u32 p, last = (phys + len - 1) >> 12;
    call_forget();
    if (!s_nRec) return;
    for (p = phys >> 12; p <= last && p < T2_PAGES; p++)
    {
        u32 *l = &s_page[p], k;
        while ((k = *l) != 0)
        {
            T2Ref *f = &s_ref[k - 1];
            if (f->rec && f->from < phys + len && phys < f->to) cx_jit_t2_drop(j, s_rec[f->rec - 1].head);
            if (f->rec) l = &f->next;
            else
            {
                *l = f->next;
                f->next = s_refFree;
                s_refFree = k;
                s_refsFree++;
            }
        }
    }
}

static u32 ref_new(void)
{
    u32 k = s_refFree;
    if (k)
    {
        s_refFree = s_ref[k - 1].next;
        s_refsFree--;
        return k;
    }
    return s_nRef < T2_REFS ? ++s_nRef : 0;
}

/* What dropped traces have left in the lists of the next pages is free from now on */
static void refs_sweep(u32 pages)
{
    for (; pages; pages--)
    {
        u32 *l = &s_page[s_refPage], k;
        while ((k = *l) != 0)
        {
            T2Ref *f = &s_ref[k - 1];
            if (f->rec) l = &f->next;
            else
            {
                *l = f->next;
                f->next = s_refFree;
                s_refFree = k;
                s_refsFree++;
            }
        }
        if (++s_refPage == T2_PAGES) s_refPage = 0;
    }
}

static u32 cold_words(const CxJit *j) { return (j->memSize - 65536 - j->coldUsed) / 4; }

enum { WHY_TRACE, WHY_ORDER, WHY_EMIT, WHY_REACH, WHY_ROOM, WHY_REFS };

/* Most often a single branch says it all, see CxJit::stateCr. 1: FPU on, not in the user's mode, GQR0 is 0. 2: not in the user's mode */
static int t2_quick(const T2 *t)
{
    const u32 u = t->gqrUsed & 0x101;
    if (!t->j->stateCr || !t->j->hostCr0) return 0;
    if (!t->fpUsed) return t->msrUsed ? 2 : 0;
    return u ? !((u & 1) && t->gqrWant[0]) && !((u & 0x100) && t->gqrWant[8]) : !t->j->sys->cpu.spr[CX_SPR_GQR0];
}

/* What the trace takes for granted: r3 is 0 if it is all as it should be. r12: where the next bytes for the GPU go. quick: what t2_quick() says is
   known already */
static u32 t2_guards(T2 *t, u32 *at, int quick)
{
    u32 n = 0, k, any = 0;
#define GUARD_OR(r) (at[n++] = any++ ? ppc_x(3, 3, (r), 444, 0) : ppc_x((r), 3, (r), 444, 0))
    if (!quick && (t->fpUsed || t->msrUsed)) at[n++] = ppc_d(32, 4, JR_CPU, (u32)OFFG(msr));
    if (t->fifoAt)
    {
        at[n++] = ppc_d(32, 11, JR_CPU, (u32)JOFF(gatherLen));
        at[n++] = sizeof(void *) == 8 ? ppc_ds(58, T2_FIFO_REG, JR_CPU, JOFF(gatherPtr), 0) : ppc_d(32, T2_FIFO_REG, JR_CPU, (u32)JOFF(gatherPtr));
    }
    if (!quick && (t->fpUsed || t->msrUsed)) /* FP on, not in the user's mode */
    {
        at[n++] = 21u << 26 | 4u << 21 | 4u << 16 | 17u << 6 | (t->fpUsed ? 18u : 17u) << 1;
        if (t->fpUsed) at[n++] = ppc_d(26, 4, 4, CX_MSR_FP);
        GUARD_OR(4);
    }
    if (t->fifoAt) /* room for all of it */
    {
        at[n++] = ppc_d(8, 5, 11, t->j->gatherLimit - 31 - t->fifoBytes);
        at[n++] = ppc_x(T2_FIFO_REG, T2_FIFO_REG, 11, 266, 0);
        at[n++] = 21u << 26 | 5u << 21 | 5u << 16 | 1u << 11 | 31u << 6 | 31u << 1;
        GUARD_OR(5);
    }
    for (k = 0; k < 8; k++)
    {
        const u32 u = t->gqrUsed >> k & 0x101;
        if (!u || (!k && quick == 1)) continue;
        at[n++] = ppc_d(32, 6, JR_CPU, (u32)(OFFG(spr) + 4 * (CX_SPR_GQR0 + (s32)k)));
        if (u & 1)
        {
            const u32 w = t->gqrWant[k];
            at[n++] = 21u << 26 | 6u << 21 | 7u << 16 | 16u << 11 | (w ? 18u : 29u) << 6 | 31u << 1;
            if (w) at[n++] = ppc_d(26, 7, 7, w);
            GUARD_OR(7);
        }
        if (u & 0x100)
        {
            const u32 w = t->gqrWant[k + 8];
            at[n++] = 21u << 26 | 6u << 21 | 6u << 16 | 0u << 11 | (w ? 18u : 29u) << 6 | 31u << 1;
            if (w) at[n++] = ppc_d(26, 6, 6, w);
            GUARD_OR(6);
        }
    }
    for (k = 0; k < t->nIs; k++)
    {
        const Nd *d = &t->nd[t->is[k].n];
        u32 r = 8;
        if (d->flags & NF_LIVE) r = RCH((u32)d->imm);
        else at[n++] = ppc_d(32, 8, JR_CPU, (u32)d->imm);
        at[n++] = ppc_d(27, r, 8, t->is[k].v >> 16); /* xoris r8 */
        if (t->is[k].v & 0xFFFF) at[n++] = ppc_d(26, 8, 8, t->is[k].v & 0xFFFF);
        GUARD_OR(8);
    }
    if (t->low)
    {
        u32 have = 0, i, m = 0;
        for (k = 0; k < 64;)
        {
            u32 regs[3] = { 8, 9, 10 }, c = 0;
            for (; k < 64 && c < 3; k++)
                if (t->low >> k & 1) at[n++] = ppc_d(32, regs[c++], JR_CPU, (u32)(OFFG(ps0) + 8 * (s32)k + 4));
            for (i = 0; i < c; i++, m++)
                at[n++] = have++ ? ppc_x(6, 6, regs[i], 444, 0) : ppc_x(regs[i], 6, regs[i], 444, 0);
        }
        at[n++] = 21u << 26 | 6u << 21 | 6u << 16 | 0u << 11 | 4u << 6 | 31u << 1;
        GUARD_OR(6);
        (void)m;
    }
#undef GUARD_OR
    if (any) at[n++] = ppc_d(11, 0, 3, 0);
    return any ? n : 0;
}

/* A trace is followed by the ways out that are taken often and then by the next trace. The other ways out would only be in the way there: a third of what
   the cache fetches would never run. A conditional branch reaches 32 KB, so there is a place for traces and one behind it for those, again and again. s_rec
   stays in the order of the addresses */
enum { T2_MAINS = 26 << 10, T2_OUTS = 15 << 10, T2_FAR = 32764 };

static int t2_room(CxJit *j, u32 mains, u32 outs, u32 **at, u32 **st)
{
    if (!g_cxT2Apart || T2_MAINS + outs > T2_FAR || outs > T2_OUTS || mains > T2_MAINS)
    {
        const u32 from = (j->memUsed + 15) & ~15u;
        if (from + mains + outs + (1u << 19) > j->coldBase) return 0;
        s_mainEnd = 0;
        s_mainAt = from;
        s_outAt = from + mains;
        j->memUsed = from + mains + outs;
    }
    else if (s_mainAt + mains > s_mainEnd || s_outAt + outs > s_outEnd || s_outAt + outs - s_mainAt > T2_FAR)
    {
        const u32 from = (j->memUsed + 127) & ~127u;
        if (from + T2_MAINS + T2_OUTS + (1u << 19) > j->coldBase) return 0;
        s_mainAt = from;
        s_mainEnd = s_outAt = from + T2_MAINS;
        s_outEnd = j->memUsed = from + T2_MAINS + T2_OUTS;
    }
    *at = (u32 *)(j->mem + s_mainAt);
    *st = (u32 *)(j->mem + s_outAt);
    return 1;
}

/* Where a way out goes on in the trace of b. from: number of the trace it belongs to, or nonsense when it is one of the first stage. If that one has made
   sure of all that this one takes for granted, the guards are left out: inside a trace neither FP and PR change nor a GQR */
u32 *cx_jit_t2_way_in(const CxJitBlock *b, u32 from)
{
    const T2Rec *r = &s_rec[b->t2Rec], *q;
    u32 k;
    if (!r->past || from >= s_nRec || !g_cxT2Past) return b->t2;
    q = &s_rec[from];
    if ((r->sure & ~q->sure) || (r->gqrs & ~q->gqrs)) return b->t2;
    for (k = 0; k < 16; k++)
        if ((r->gqrs >> k & 1) && r->want[k] != q->want[k]) return b->t2;
    g_cxT2Stats.past++;
    return b->t2 + r->past;
}

static int t2_install(T2 *t, CxJit *j, CxJitBlock *b)
{
    u32 pre[320], *at, *part[3], n = 0, k, i, mains, past, clock, nAcc = 0, nRun = 0, *cold, *back;
    const u32 *page;
    u32 fails[4], nFail = 0, pages = 0;
    int quick;
    T2Rec *r;
    if (s_nRec >= T2_RECS || cold_words(j) < 4096 + CX_JIT_LINK_DATA_WORDS * t->nLink) return WHY_ROOM;
    for (k = 0; k < t->nRange; k++) pages += ((t->range[k].to - 1) >> 12) - (t->range[k].from >> 12) + 1;
    if (s_nRef - s_refsFree + pages > T2_REFS) /* some more are found when the lists are walked */
        return WHY_REFS;
    /* the entry: is everything as the trace takes it for granted, and then, is there time left before the next event. Some come in between the two */
    quick = t2_quick(t);
    if (quick) pre[n++] = 16u << 26 | ((quick == 1 ? 4u : 12u) | (j->hintSlow ? 2u : 0u)) << 21 | (quick == 1 ? 4u * CX_JIT_CR_USUAL + PPC_EQ : 4u * CX_JIT_CR_MSR + PPC_GT) << 16;
    k = t2_guards(t, pre + n, quick);
    if (quick) fails[nFail++] = 0;
    if (k)
    {
        n += k;
        fails[nFail++] = n;
        pre[n++] = 16u << 26 | (j->hintSlow ? 6u : 4u) << 21 | (u32)PPC_EQ << 16;
    }
    past = t->fifoAt || t->nIs || t->low || n > 255 ? 0 : n;
    if (g_cxT2Line & 255 && s_mainEnd) /* a piece that would lie in one line of the cache more than it has to begins with the next one, if that is near */
    {
        const u32 left = 128 - (s_mainAt & 127), len = 4 * (n + 2 + t->nPart[AT_MAIN]);
        if (left <= 4u * (g_cxT2Line & 255) && ((s_mainAt + len - 1) >> 7) - (s_mainAt >> 7) > (len - 1) >> 7) s_mainAt += left;
    }
    if (j->codeStream && n < 240)
    {
        const u32 most = 4 * (n + CX_JIT_STREAM + 3 + t->nPart[AT_MAIN] + t->nPart[AT_NEAR]);
        if (!t2_room(j, most, 4 * t->nPart[AT_FAR], &at, &part[AT_FAR])) return WHY_ROOM;
        if (s_mainEnd) n += cx_jit_stream(j, pre + n, at + n, (const u32 *)(j->mem + s_mainEnd), 1);
    }
    clock = n;
    pre[n++] = ppc_d(11, 1, JR_CYC, j->lateEvents ? 1 : t->cycles + t->extra); /* cmpdi cr0 */
    fails[nFail++] = n;
    pre[n++] = 16u << 26 | (j->hintSlow ? 14u : 12u) << 21 | (u32)PPC_LT << 16;
    mains = n + t->nPart[AT_MAIN] + t->nPart[AT_NEAR] + 1;
    if (!t2_room(j, 4 * mains, 4 * t->nPart[AT_FAR], &at, &part[AT_FAR])) return WHY_ROOM;
    part[AT_MAIN] = at + n;
    part[AT_NEAR] = part[AT_MAIN] + t->nPart[AT_MAIN];
    back = part[AT_NEAR] + t->nPart[AT_NEAR]; /* to the first stage's code, when something is not as the trace takes it for granted */
    memcpy(at, pre, 4 * n);
    memcpy(part[AT_MAIN], t->mainW, 4 * t->nPart[AT_MAIN]);
    memcpy(part[AT_NEAR], t->nearW, 4 * t->nPart[AT_NEAR]);
    memcpy(part[AT_FAR], t->stubW, 4 * t->nPart[AT_FAR]);
    *back = 0x48000000u | ((u32)(s32)((const u8 *)b->body - (const u8 *)back) & 0x03FFFFFCu);
    for (k = 0; k < nFail; k++)
    {
        const s32 off = (s32)((const u8 *)back - (const u8 *)(at + fails[k]));
        if (off > 32767) return WHY_REACH;
        at[fails[k]] |= (u32)off & 0xFFFC;
    }
    for (k = 0; k < t->nFix; k++)
    {
        u32 *const from = part[AT_MAIN] + t->fix[k].at;
        const s32 off = (s32)((const u8 *)(part[t->fix[k].part] + t->fix[k].stub) - (const u8 *)from);
        if (off > 32767) return WHY_REACH;
        *from |= (u32)off & 0xFFFC;
    }
    for (k = 0; k < t->nRel; k++)
    {
        u32 *const from = part[t->rel[k].part] + t->rel[k].at;
        const s32 off = (s32)((const u8 *)t->rel[k].to - (const u8 *)from);
        *from |= (u32)off & 0x03FFFFFCu;
    }
    if (t->lookTo) part[AT_FAR][t->lookAt] |= (u32)(s32)((const u8 *)(part[AT_MAIN] + t->lookTo) - (const u8 *)(part[AT_FAR] + t->lookAt)) & 0x03FFFFFCu;
    cold = (u32 *)(j->mem + j->coldUsed);
    i = 0;
    for (k = 0; k < t->nLink; k++)
    {
        u32 *const from = part[t->link[k].part] + t->link[k].at;
        *from = (u32)((u8 *)(cold + i) - j->mem);
        cold[i + CX_JIT_LINK_KIND] = 0xFF000000u | s_nRec; /* no call, and the number of this trace */
        cold[i + CX_JIT_LINK_PC] = t->link[k].pc;
        cold[i + CX_JIT_LINK_HELD] = 0xFFFFFFFFu; /* only the pinned ones hold something */
        cold[i + CX_JIT_LINK_BLK] = (u32)((const u8 *)b - (const u8 *)j->blocks);
        i += CX_JIT_LINK_DATA_WORDS;
    }
    r = &s_rec[s_nRec];
    r->acc = cold + i;
    for (k = 0; k < t->nOut; k++)
    {
        const Nd *d = &t->nd[t->out[k]];
        if ((d->flags & (NF_LOAD | NF_STORE)) && !(d->flags & (NF_CTX | NF_HOME)))
        {
            cold[i++] = (n + t->at[k]) << 8 | min2(d->gi, t->nInsn - 1);
            cold[i++] = ((d->flags & NF_STORE) ? (u32)d->imm << 16 : 0) | t->where[k];
            nAcc++;
        }
    }
    for (k = 0; k < t->nInsn; k++)
        if (!k || t->pcs[k] != t->pcs[k - 1] + 4) cold[i++] = k, cold[i++] = t->pcs[k], nRun++;
    r->want = (const u16 *)(cold + i);
    r->gqrs = (u16)t->gqrUsed;
    r->sure = (u8)(t->fpUsed ? 3 : t->msrUsed ? 1 : 0);
    r->past = (u8)past;
    r->conv = t->conv;
    r->turn = 0;
    r->dirs = t->dirs;
    memcpy(r->goal, t->goal, sizeof(r->goal));
    memcpy(r->goalAt, t->goalAt, sizeof(r->goalAt));
    r->nGoal = (u8)t->nGoal;
    r->ends = t->end == END_REG && t->nTurn < WAY_MOST;
    r->end = (u8)t->end;
    if (t->gqrUsed)
    {
        memcpy(cold + i, t->gqrWant, sizeof(t->gqrWant));
        i += sizeof(t->gqrWant) / 4;
    }
    i = (i + 3) & ~3u;
    if (j->flushIcache)
    {
        j->flushIcache(at, mains * 4);
        if (t->nPart[AT_FAR]) j->flushIcache(part[AT_FAR], t->nPart[AT_FAR] * 4);
        j->flushIcache(cold, i * 4);
    }
    s_mainAt += 4 * mains;
    s_outAt += 4 * t->nPart[AT_FAR];
    j->coldUsed += i * 4;
    r->head = b;
    r->code = at;
    r->pc = b->pc;
    r->nCode = (u16)(n + t->nPart[AT_MAIN]);
    r->nWords = (u16)(mains + t->nPart[AT_FAR]);
    r->nMains = (u16)mains;
    r->outs = part[AT_FAR];
    r->clock = (u16)clock;
    r->nAcc = (u16)nAcc;
    r->nRun = (u16)nRun;
    r->nInsn = (u16)t->nInsn;
    r->fifo = (u16)t->fifoBytes;
    r->refs = 0;
    s_lives[s_nRec / 32] |= 1u << s_nRec % 32;
    s_nRec++;
    for (k = 0; k < t->nRange; k++)
    {
        u32 from = t->range[k].from & 0x3FFFFFFFu;
        const u32 to = t->range[k].to - t->range[k].from + from;
        while (from < to)
        {
            const u32 end = min2(to, (from | 4095) + 1), f = ref_new();
            T2Ref *q = &s_ref[f - 1];
            q->from = from;
            q->to = end;
            q->rec = s_nRec;
            q->more = r->refs;
            r->refs = f;
            q->next = s_page[from >> 12];
            s_page[from >> 12] = f;
            cx_jit_range_map(j, from, (end - from) / 4, 1);
            from = end;
        }
    }
    /* everybody who comes to this block is to find the new code */
    cx_jit_t2_unlink(j, b);
    b->t2 = at;
    b->t2Rec = (u16)(s_nRec - 1);
    head_add(j, b->pc);
    r->hook = 0;
    r->seen = 0;
    r->tape = (u8)(!t->nTape ? TAPE_NONE : j->tapeLog ? TAPE_LOG : TAPE_GOES);
    r->told = (u8)(((page = head_at(b->pc, 0)) != NULL ? s_told[page - s_head] : 0) | (t->nTape ? 2 : 0));
    b->entry = at;
    g_cxT2Stats.traces++;
    g_cxT2Stats.taped += t->nTape != 0;
    g_cxT2Stats.tapeWords += t->nTape;
    g_cxT2Stats.insns += t->nInsn;
    g_cxT2Stats.entryWords += n;
    g_cxT2Stats.mainWords += t->nPart[AT_MAIN];
    g_cxT2Stats.nearWords += t->nPart[AT_NEAR];
    g_cxT2Stats.stubWords += t->nPart[AT_FAR];
    g_cxT2Stats.exits += t->nExit;
    g_cxT2Stats.nodes += t->n;
    g_cxT2Stats.reloads += t->cntReload;
    g_cxT2Stats.spills += t->cntSpill;
    g_cxT2Stats.moves += t->cntMove;
    g_cxT2Stats.remakes += t->cntRemake;
    return -1;
}

static int t2_possible(CxJit *j, const CxJitBlock *b)
{
    const CxGekko *c = &j->sys->cpu;
    return j->fastMem && (u64)(uintptr_t)j->sys->bus.ram == 0x80000000u && cx_jit_std_map(j) && g_cxFmMb == 2 && !g_cxFmFold && !j->vmMode &&
           (c->msr & (CX_MSR_IR | CX_MSR_DR)) == (CX_MSR_IR | CX_MSR_DR) && j->hostCr0 && j->r1hOn && !j->replay && j->checkStores != 1 &&
           !j->cardOn && !j->fpinMask && j->downCount && (b->pc >> 28) == 8 && b->phys < CX_RAM_SIZE && b->phys == (b->pc & 0x3FFFFFFFu);
}

/* A return has to keep more than was thought: the traces that have left it out go before the call is made */
void cx_jit_t2_settle(CxJit *j)
{
    const u32 bits = s_convDrop;
    if (!bits) return;
    s_convDrop = 0;
    for (u32 k = rec_next(0); k < s_nRec; k = rec_next(k + 1))
        if (s_rec[k].head && s_rec[k].conv & bits) cx_jit_t2_drop(j, s_rec[k].head);
}

int cx_jit_t2_compile(CxJit *j, CxJitBlock *b)
{
    T2 *t = s_t2;
    u32 most = min2((u32)g_cxT2Most, T2_INSN - 16);
    const u64 t0 = j->clock ? j->clock() : 0;
    int done = 0;
    if (!t || !t2_possible(j, b) || (g_cxT2Max && g_cxT2Stats.traces >= (u32)g_cxT2Max)) return 0;
    if (b->special || b->idle || cx_jit_special_at(j, b->pc)) return 0; /* C or an SPE does this one, or the game waits; what was learned with an older program may say otherwise */
    g_cxT2Stats.tries++;
    t->body = (const u32 *)b->body;
    t->number = s_nRec;
    for (;;)
    {
        int why = WHY_TRACE;
        cx_jit_t2_settle(j);
        if (!t2_trace(t, j, b->pc, most))
        {
            g_cxT2Stats.why[why]++;
            if (t->nInsn < 24) break;
        }
        else
        {
            if (t->end == END_GUESS && t->nInsn < 60 && b->t2Hits < 40)
            {
                done = -1;
                break;
            }
            if (t->nInsn < 6)
            {
                g_cxT2Stats.shortOnes++;
                break;
            }
            t2_sequence(t);
            why = WHY_ORDER;
            if (t2_order(t, g_cxT2Window ? (u32)g_cxT2Window : 32))
            {
                why = WHY_EMIT;
                if (t2_emit(t) || (t->fail = 0, t2_order(t, 16) && t2_emit(t))) /* too much was pulled forward, no field of cr was left: once more, closer to the game's order */
                {
                    if (g_cxT2 == 2) return 0; /* only for comparisons: everything the same but for the new code */
                    why = t2_install(t, j, b);
                }
            }
            if (why < 0)
            {
                g_cxT2Stats.ends[t->end]++;
                done = 1;
                break;
            }
            g_cxT2Stats.why[why]++;
            if (why == WHY_ROOM || why == WHY_REFS)
            {
                g_cxT2Stats.full++;
                break;
            }
            if (t->nInsn < 24) break;
        }
        most = t->nInsn / 2;
    }
    cx_jit_t2_settle(j);
    if (!done) g_cxT2Stats.failed++;
    g_cxT2Stats.lastEnd = (u32)t->end;
    g_cxT2Stats.lastOp = t->endOp;
    g_cxT2Stats.lastPc = t->last;
    g_cxT2Stats.lastInsns = t->nInsn;
    if (j->clock) g_cxT2Stats.ticks += j->clock() - t0;
    return done;
}

/* ---- accesses that are not to memory ---- */

/* The code at `pc` has touched an address without memory behind it. It gets a way round there that does the same through C */
int cx_jit_t2_fault(CxJit *j, uintptr_t pc, uintptr_t *resume)
{
    u32 lo = 0, hi = s_nRec, k, gi, info, game = 0, *s, *at = (u32 *)pc;
    const u32 *way;
    const T2Rec *r;
    s32 off;
    while (lo < hi)
    {
        const u32 mid = (lo + hi) / 2;
        if ((uintptr_t)s_rec[mid].code <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return 0;
    r = &s_rec[lo - 1];
    k = (u32)((pc - (uintptr_t)r->code) / 4);
    if (k >= r->nCode) return 0;
    for (lo = 0; lo < r->nAcc && r->acc[2 * lo] >> 8 != k; lo++) {}
    if (lo == r->nAcc) return 0;
    gi = r->acc[2 * lo] & 255;
    info = r->acc[2 * lo + 1];
    way = r->acc + 2 * r->nAcc;
    for (lo = 0; lo < r->nRun && way[2 * lo] <= gi; lo++) game = way[2 * lo + 1] + 4 * (gi - way[2 * lo]);
    if (cold_words(j) < 64) return 0;
    s = (u32 *)(j->mem + j->coldUsed);
    off = (s32)((const u8 *)j->rtT2Slow - (const u8 *)s);
    s[0] = 0x48000001u | ((u32)off & 0x03FFFFFCu);
    s[1] = *at;
    s[2] = gi;
    s[3] = game;
    s[4] = (u32)(r - s_rec);
    s[5] = info;
    off = (s32)((const u8 *)(at + 1) - (const u8 *)(s + 6));
    s[6] = 0x48000000u | ((u32)off & 0x03FFFFFCu);
    j->coldUsed += 32;
    off = (s32)((const u8 *)s - (const u8 *)at);
    *at = 0x48000000u | ((u32)off & 0x03FFFFFCu);
    if (j->flushIcache)
    {
        j->flushIcache(s, 32);
        j->flushIcache(at, 4);
    }
    g_cxT2Stats.faults++;
    *resume = pc;
    return 1;
}

#ifdef CX_JIT_TEST
/* the game's instruction that this access of a trace belongs to */
/* The trace and the number of the instruction that a load or store of the generated code belongs to: the trace's head, 0 if it is none of those */
u32 cx_jit_t2_spot(uintptr_t pc, u32 *insn)
{
    for (u32 k = 0; k < s_nRec; k++)
    {
        const T2Rec *r = &s_rec[k];
        const u32 at = (u32)((pc - (uintptr_t)r->code) / 4);
        if (pc < (uintptr_t)r->code || at >= r->nCode) continue;
        for (u32 i = 0; i < r->nAcc; i++)
            if (r->acc[2 * i] >> 8 == at)
            {
                *insn = r->acc[2 * i] & 255;
                return r->pc;
            }
        return 0;
    }
    return 0;
}

u32 cx_jit_t2_game(uintptr_t pc)
{
    for (u32 k = 0; k < s_nRec; k++)
    {
        const T2Rec *r = &s_rec[k];
        const u32 at = (u32)((pc - (uintptr_t)r->code) / 4), *way = r->acc + 2 * r->nAcc;
        u32 i, n, game = 0;
        if (pc < (uintptr_t)r->code || at >= r->nCode) continue;
        for (i = 0; i < r->nAcc && r->acc[2 * i] >> 8 != at; i++) {}
        if (i == r->nAcc) return 0;
        for (n = 0; n < r->nRun && way[2 * n] <= (r->acc[2 * i] & 255); n++) game = way[2 * n + 1] + 4 * ((r->acc[2 * i] & 255) - way[2 * n]);
        return game;
    }
    return 0;
}
#endif

/* called by that way round, with the registers in t2Gpr and t2Fpr; t2Desc: the access, instruction of the trace, its address, the trace */
void cx_jit_t2_slow(CxJit *j)
{
    const u32 *d = j->t2Desc;
    const u32 w = d[0], op = w >> 26, rt = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31, xo = (w >> 1) & 0x3FF;
    CxGekko *c = &j->sys->cpu;
    CxBus *bus = &j->sys->bus;
    const u32 ea = (u32)((ra ? j->t2Gpr[ra] : 0) + (op == 31 ? j->t2Gpr[rb] : (u64)(s64)(s16)w)), phys = ea & 0x3FFFFFFFu;
    const int store = op == 31 ? xo == 151 || xo == 215 || xo == 407 || xo == 663 || xo == 727 || xo == 983 : op == 36 || op == 38 || op == 44 || op == 52 || op == 54;
    const int hw = (phys >> 26) == 2 || (phys >> 26) == 3;
    CxJitBlock *head = s_rec[d[3]].head;
    const u32 fifo = s_rec[d[3]].fifo, before = store ? d[4] >> 16 : 0;
    static u8 s_keep[2048];
    int moved = 0;
    j->t2Back = (u64)(uintptr_t)(d + 5);
    g_cxT2Stats.slow++;
    if (hw || store) /* the hardware may ask what the game has sent to the GPU so far */
    {
        c->cycles += d[1];
        c->pc = d[2];
        if (fifo) memcpy(s_keep, j->gatherPtr + (s32)j->gatherLen, fifo);
        if (!fifo || (s32)(j->gatherLen + before) >= 0)
        {
            j->gatherLen += before;
            cx_jit_gather_drain(j);
            moved = fifo != 0;
        }
        else
        {
            moved = (s32)j->gatherLen;
            j->gatherLen = 0;
        }
    }
    if (!hw && !store) /* the game would not have gone here: the load was made before it was known whether it is wanted */
    {
        if (op == 48 || op == 50 || (op == 31 && (xo == 535 || xo == 599))) j->t2Fpr[rt] = 0;
        else j->t2Gpr[rt] = 0;
        s_late[late_slot(d[2])] = d[2];
        g_cxT2Stats.wild++;
    }
    else if (op == 32 || (op == 31 && xo == 23)) j->t2Gpr[rt] = cx_bus_read(bus, phys, 4);
    else if (op == 34 || (op == 31 && xo == 87)) j->t2Gpr[rt] = cx_bus_read(bus, phys, 1);
    else if (op == 40 || (op == 31 && xo == 279)) j->t2Gpr[rt] = cx_bus_read(bus, phys, 2);
    else if (op == 48 || (op == 31 && xo == 535))
    {
        union { u32 u; float f; } a;
        union { u64 u; double f; } b;
        a.u = cx_bus_read(bus, phys, 4);
        b.f = a.f;
        j->t2Fpr[rt] = b.u;
    }
    else if (op == 50 || (op == 31 && xo == 599))
    {
        const u32 h = cx_bus_read(bus, phys, 4);
        j->t2Fpr[rt] = (u64)h << 32 | cx_bus_read(bus, phys + 4, 4);
    }
    else if (op == 36 || (op == 31 && xo == 151)) cx_bus_write(bus, phys, (u32)j->t2Gpr[rt], 4);
    else if (op == 38 || (op == 31 && xo == 215)) cx_bus_write(bus, phys, (u32)j->t2Gpr[rt] & 0xFF, 1);
    else if (op == 44 || (op == 31 && xo == 407)) cx_bus_write(bus, phys, (u32)j->t2Gpr[rt] & 0xFFFF, 2);
    else if (op == 52 || (op == 31 && xo == 663)) cx_bus_write(bus, phys, cx_convert_to_single(j->t2Fpr[rt]), 4); /* bits that do not fit are cut off, not rounded */
    else if (op == 54 || (op == 31 && xo == 727))
    {
        cx_bus_write(bus, phys, (u32)(j->t2Fpr[rt] >> 32), 4);
        cx_bus_write(bus, phys + 4, (u32)j->t2Fpr[rt], 4);
    }
    else if (op == 31 && xo == 983) cx_bus_write(bus, phys, (u32)j->t2Fpr[rt], 4);
    else CX_ERROR("[t2] access %08X at %08X is unknown", w, d[2]);
    if (hw || store)
    {
        c->cycles -= d[1];
        cx_jit_fm_learn(j, d[2]);
    }
    if (moved < 0) j->gatherLen = (u32)moved;
    else if (moved) /* the rest of the trace writes to a new place, and has counted what is gone already */
    {
        const u32 r = d[4] & 63, s = d[4] >> 6 & 63;
        const u64 to = (u64)(uintptr_t)(j->gatherPtr + (s32)j->gatherLen) - before;
        memcpy(j->gatherPtr + (s32)j->gatherLen, s_keep + before, fifo - before);
        if (r) j->t2Gpr[r - 1] = to;
        if (s) j->t2Spill[s - 1] = to;
        j->gatherLen -= before;
    }
    if (head && head->t2) /* the next trace ends in front of this instruction, or has it where the game has it */
    {
        cx_jit_t2_drop(j, head);
        head->t2Hits = (u8)(g_cxT2Again ? g_cxT2Hits - 1 : T2_HITS_NEVER);
    }
    if (c->exceptions || c->stop) /* back to C as soon as the game's state is complete */
    {
        j->t2Force = 1;
        if (c->sched.next > c->cycles) c->sched.next = c->cycles;
    }
}

/* ---- what the game needs next ----

   A picture goes nearly the same way as the one before it, and needs nearly the same lines of the memory in the same order. The cache cannot keep them until then, so most of them come from
   memory each time, and for each of them the game waits 500 cycles and more. So some traces are landmarks: they run a few times in a picture, always equally often, and not too close to
   each other. For one round of the game's loop the game runs instruction by instruction, and all lines are noted that nobody has touched for a while. After that, when the game comes by at
   a landmark, all those are asked for at once that were needed between it and the next one. dcbt is only a hint: a wrong line costs a little time and nothing else.

   PATH_COUNT, a round: all traces count how often they run. PATH_WATCH, a round: the same once more, with the time. PATH_STEP, a round: only those that have been chosen. What they
   say is the way of a round. PATH_WALK, a round: instruction by instruction. PATH_PLAY: from then on */
#if defined(__PPU__)
#define PATH_TOUCH(p) __asm__ volatile("dcbt 0,%0" : : "r"((uintptr_t)(p)))
static inline u32 path_tick(void) { u64 t; __asm__ volatile("mftb %0" : "=r"(t)); return (u32)t; }
#elif defined(CX_PC_RUN)
void pc_touch(u32 ea);
extern u32 g_pcStep;
#define PATH_TOUCH(p) pc_touch((u32)(uintptr_t)(p))
#else
#define PATH_TOUCH(p) ((void)(p))
#endif
#if !defined(__PPU__)
static inline u32 path_tick(void) { return 0; }
#endif

enum { PATH_OFF, PATH_COUNT, PATH_WATCH, PATH_STEP, PATH_WALK, PATH_PLAY, PATH_LAY, PATH_TAPE, PATH_KEYS }; /* the last three: the tape, see further down */
enum { PATH_LOG = 1 << 16, PATH_PASSES = 1 << 16, PATH_LINES = 1 << 17, PATH_STEPS = 4096, PATH_HASH = 1 << 16, PATH_UNIT = 10, PATH_NEAR = 300000, PATH_LONG = 1024,
       PATH_MEM1 = CX_RAM_SIZE >> 7, PATH_ALL = PATH_MEM1 + (CX_MEM2_SIZE >> 7) };
struct PathMark
{
    u32 *at;
    u32 was, pc;
    u16 n, before; /* so often in this round and in the one before */
    u16 step;      /* the first of its steps, + 1 */
    u8 on, want;
};
struct PathStep
{
    u32 first;          /* of its lines in the list */
    u16 n, mark, next;  /* next: the next step of the same mark, + 1 */
    u32 time, seen;     /* in the round of the marks, in that of the lines */
};
struct PathNote { u32 what, time; };
static struct Path
{
    u32 phase, field, start, stubs, nMark, nLog, nPass, nLine, nStep, nList, at;
    PathMark *mark;
    PathStep *step;
    PathNote *log, *pass, *line;
    u32 *list;
    u16 *seen, *head;
    u32 met, jumped, lost, asked, fields, ticks;
} s_path;

static void path_free(void)
{
    Path *p = &s_path;
    free(p->mark);
    free(p->step);
    free(p->log);
    free(p->pass);
    free(p->line);
    free(p->list);
    free(p->seen);
    free(p->head);
    memset(p, 0, sizeof(*p));
}

static int path_memory(int all)
{
    Path *p = &s_path;
    if (!p->mark) p->mark = (PathMark *)malloc(T2_RECS * sizeof(PathMark));
    if (!p->log) p->log = (PathNote *)malloc(PATH_LOG * sizeof(PathNote));
    if (!all && p->mark && p->log) return 1;
    if (!p->step) p->step = (PathStep *)malloc(PATH_STEPS * sizeof(PathStep));
    if (!p->pass) p->pass = (PathNote *)malloc(PATH_PASSES * sizeof(PathNote));
    if (!p->line) p->line = (PathNote *)malloc(PATH_LINES * sizeof(PathNote));
    if (!p->list) p->list = (u32 *)malloc(PATH_LINES * sizeof(u32));
    if (!p->seen) p->seen = (u16 *)malloc(PATH_ALL * sizeof(u16));
    if (!p->head) p->head = (u16 *)malloc(PATH_HASH * sizeof(u16));
    if (p->mark && p->step && p->log && p->pass && p->line && p->list && p->seen && p->head) return 1;
    path_free();
    CX_WARN("[path] no memory");
    return 0;
}

/* the time in which the game does something */
static inline u32 path_now(const CxJit *j)
{
    const CxJitStats *s = &j->stats;
    return (u32)(j->sys->cpu.cycles - s->idleCycles - s->pollCycles - s->waitCycles - s->yieldCycles - s->pollChargeCycles);
}

static inline u32 *path_stub(const CxJit *j, u32 k) { return (u32 *)(j->mem + s_path.stubs) + 4 * k; }

static void path_word(CxJit *j, PathMark *m, u32 k, int on)
{
    if (m->on == on) return;
    m->on = (u8)on;
    *m->at = on ? 0x48000000u | ((u32)(s32)((const u8 *)path_stub(j, k) - (const u8 *)m->at) & 0x03FFFFFCu) : m->was;
    if (j->flushIcache) j->flushIcache(m->at, 4);
}

static void path_unhook(CxJit *j)
{
    for (u32 k = 0; k < s_path.nMark; k++) path_word(j, &s_path.mark[k], k, 0);
}

static void path_forget(CxJit *j) /* the code memory is empty */
{
    s_path.phase = PATH_OFF;
    s_path.nMark = 0;
    j->pathWalk = 0;
}

/* All traces that run become marks. Their word at the clock goes to a piece of code that calls cx_jit_mark(), carries it out and goes back */
static int path_all(CxJit *j)
{
    Path *p = &s_path;
    u32 k, n = 0, *w;
    if (cold_words(j) < 4 * s_nRec + 4096) return 0;
    p->stubs = j->coldUsed = (j->coldUsed + 15) & ~15u;
    for (k = 0; k < s_nRec; k++)
    {
        const T2Rec *r = &s_rec[k];
        PathMark *m = &p->mark[n];
        if (!r->head || !r->head->gen || r->head->t2 != r->code) continue;
        memset(m, 0, sizeof(*m));
        m->at = r->code + r->clock;
        m->was = *m->at;
        m->pc = r->pc;
        if (m->was >> 26 != 11) continue; /* always the look at the clock */
        w = path_stub(j, n);
        w[0] = 14u << 26 | 11u << 21 | n; /* li r11 */
        w[1] = 0x48000000u | ((u32)(s32)((const u8 *)j->rtMark - (const u8 *)(w + 1)) & 0x03FFFFFCu);
        w[2] = m->was;
        w[3] = 0x48000000u | ((u32)(s32)((const u8 *)(m->at + 1) - (const u8 *)(w + 3)) & 0x03FFFFFCu);
        n++;
    }
    p->nMark = n;
    j->coldUsed += 16 * n;
    if (j->flushIcache && n) j->flushIcache(path_stub(j, 0), 16 * n);
    for (k = 0; k < n; k++) path_word(j, &p->mark[k], k, 1);
    return n != 0;
}

/* The step that belongs to mark k and lies nearest to the one that was expected. A round is a circle */
static const PathStep *path_find(u32 k)
{
    Path *p = &s_path;
    u32 q, best = 0, far = 0xFFFFFFFFu;
    for (q = p->mark[k].step; q; q = p->step[q - 1].next)
    {
        const u32 d = q - 1 >= p->at ? q - 1 - p->at : q - 1 + p->nStep - p->at, back = 2 * (p->nStep - d);
        if (d < far) best = q, far = d;
        if (back < far) best = q, far = back;
    }
    if (!best) return NULL;
    p->at = best - 1;
    p->jumped++;
    return &p->step[best - 1];
}

static inline void path_fetch(const u32 *l, const u32 *e)
{
    for (; l + 8 <= e; l += 8)
    {
        const u32 a = l[0], b = l[1], c = l[2], d = l[3], f = l[4], g = l[5], h = l[6], i = l[7];
        PATH_TOUCH(a);
        PATH_TOUCH(b);
        PATH_TOUCH(c);
        PATH_TOUCH(d);
        PATH_TOUCH(f);
        PATH_TOUCH(g);
        PATH_TOUCH(h);
        PATH_TOUCH(i);
    }
    for (; l < e; l++) PATH_TOUCH(*l);
}

/* mark k: called by its trace. The address where that goes on */
u64 cx_jit_mark(CxJit *j, u32 k, u64 left)
{
    Path *p = &s_path;
    CxGekko *c = &j->sys->cpu;
    const u64 back = (u64)(uintptr_t)(path_stub(j, k) + 2);
    c->cycles = c->sched.next - left;
    if (p->phase == PATH_PLAY)
    {
        const PathStep *s = &p->step[p->at], *t;
        const u32 *l;
        u32 tick;
        p->met++;
        if (s->mark != k && !(s = path_find(k)))
        {
            p->lost++;
            return back;
        }
        p->at = p->at + 1 == p->nStep ? 0 : p->at + 1;
#ifdef CX_PC_RUN
        g_pcStep = (u32)(s - p->step);
#endif
        if (j->path < 3) return back;
        p->asked += s->n;
        tick = path_tick();
        path_fetch(p->list + s->first, p->list + s->first + s->n);
        p->ticks += path_tick() - tick;
        t = &p->step[p->at]; /* and what will be read here the next time */
        for (l = p->list + t->first; l < p->list + t->first + t->n; l += 32) PATH_TOUCH(l);
        PATH_TOUCH(t + 2);
        return back;
    }
    if (k < p->nMark)
    {
        PathMark *m = &p->mark[k];
        if (++m->n > j->pathMost) path_word(j, m, k, 0);
        if (p->nLog < PATH_LOG)
        {
            p->log[p->nLog].what = k;
            p->log[p->nLog++].time = path_now(j) - p->start;
        }
    }
    return back;
}

/* Which marks stay: the next one is wanted about pathGap after the last. The more seldom it runs, the better */
static void path_choose(CxJit *j)
{
    Path *p = &s_path;
    const u32 gap = (u32)j->pathGap;
    u32 i = 0, k, last = 0, good = 0, want = 0;
#define GOOD(m) ((m).on && (m).n && (j->pathWhat & 4 ? (m).n <= (m).before + 1u + (m).before / 8 && (m).before <= (m).n + 1u + (m).n / 8 : (m).n == (m).before))
    for (k = 0; k < p->nMark; k++) good += GOOD(p->mark[k]);
    while (i < p->nLog)
    {
        u32 q, best = 0xFFFFFFFFu, least = 0xFFFFFFFFu;
        for (q = i; q < p->nLog && (p->log[q].time < last + gap + gap / 2 || best == 0xFFFFFFFFu); q++)
        {
            const u32 t = p->log[q].time, off = t > last + gap ? t - last - gap : last + gap - t;
            const PathMark &m = p->mark[p->log[q].what];
            u32 score;
            if (!GOOD(m)) continue;
            if (m.want)
            {
                best = q;
                break;
            }
            if (t < last + gap / 2) continue;
            score = 4 * m.n + 8 * off / gap;
            if (score < least) best = q, least = score;
        }
        if (best == 0xFFFFFFFFu) break;
        p->mark[p->log[best].what].want = 1;
        last = p->log[best].time;
        i = best + 1;
    }
    for (k = 0; k < p->nMark; k++)
    {
        if (!p->mark[k].want) path_word(j, &p->mark[k], k, 0);
        else want++;
    }
    CX_INFO("[path] %u of %u traces ran, %u of them equally often in two rounds (%u notes in the second), %u are landmarks", p->nMark, s_nRec, good, p->nLog, want);
#undef GOOD
}

static void path_steps(CxJit *j)
{
    Path *p = &s_path;
    u32 k;
    p->nStep = min2(p->nLog, (u32)PATH_STEPS);
    for (k = 0; k < p->nStep; k++)
    {
        PathStep *s = &p->step[k];
        memset(s, 0, sizeof(*s));
        s->mark = (u16)p->log[k].what;
        s->time = p->log[k].time;
    }
    for (k = p->nStep; k-- > 0;)
    {
        PathMark *m = &p->mark[p->step[k].mark];
        p->step[k].next = m->step;
        m->step = (u16)(k + 1);
    }
    memset(p->head, 0, PATH_HASH * sizeof(*p->head));
    for (k = 0; k < p->nMark; k++)
        if (p->mark[k].step)
        {
            u32 h = p->mark[k].pc >> 2 & (PATH_HASH - 1);
            while (p->head[h]) h = (h + 1) & (PATH_HASH - 1);
            p->head[h] = (u16)(k + 1);
        }
    memset(p->seen, 0, PATH_ALL * sizeof(*p->seen));
    p->nPass = p->nLine = 0;
    j->pathWalk = 1;
}

/* The instruction that comes next is looked at: does it touch a line that nobody has touched for a while? */
void cx_jit_path_see(CxJit *j)
{
    Path *p = &s_path;
    const CxGekko *c = &j->sys->cpu;
    const u32 pc = c->pc, phys = pc & 0x1FFFFFFFu, t = path_now(j) - p->start;
    u32 h, op, ea, ra, x, line, k, many = 1;
    int store = 0;
    if (pc >> 29 != 4 || !cx_bus_ram_range(phys, 4)) return;
    for (h = pc >> 2 & (PATH_HASH - 1); (k = p->head[h]) != 0; h = (h + 1) & (PATH_HASH - 1))
        if (p->mark[k - 1].pc == pc)
        {
            if (p->nPass < PATH_PASSES)
            {
                p->pass[p->nPass].what = k - 1;
                p->pass[p->nPass++].time = t;
            }
            break;
        }
    op = cx_load_be32((const u8 *)j->sys->bus.ram + phys);
    ra = op >> 16 & 31;
    ea = ra ? c->gpr[ra] : 0;
    x = op >> 1 & 0x3FF;
    switch (op >> 26)
    {
    case 36: case 37: case 38: case 39: case 44: case 45: case 47: case 52: case 53: case 54: case 55:
        store = 1;
        /* fall through */
    case 32: case 33: case 34: case 35: case 40: case 41: case 42: case 43: case 46: case 48: case 49: case 50: case 51:
        ea += (u32)(s32)(s16)op;
        if (op >> 26 == 46 || op >> 26 == 47) many = 32 - (op >> 21 & 31);
        break;
    case 60: case 61:
        store = 1;
        /* fall through */
    case 56: case 57:
        ea += (u32)((s32)(op << 20) >> 20);
        break;
    case 4:
        if ((x & 31) != 6 && (x & 31) != 7) return;
        store = x & 1;
        ea += c->gpr[op >> 11 & 31];
        break;
    case 31:
        switch (x)
        {
        case 151: case 183: case 215: case 247: case 407: case 439: case 662: case 918: case 663: case 695: case 727: case 759: case 983: case 150: case 1014:
            store = 1;
            break;
        case 23: case 55: case 87: case 119: case 279: case 311: case 343: case 375: case 534: case 790: case 535: case 567: case 599: case 631: case 20:
            break;
        default:
            return;
        }
        ea += c->gpr[op >> 11 & 31];
        break;
    default:
        return;
    }
    if (!(j->pathWhat & (store ? 2 : 1))) return;
    for (k = 0; k < 2; k++, ea += 4 * many - 4)
    {
        const u32 low = ea & 0x0FFFFFFFu, kind = ea >> 28 & 7; /* 0x8, 0xC; 0x9, 0xD */
        u32 was, now = (t >> PATH_UNIT) + 1;
        if (!(ea >> 31) || (kind != 0 && kind != 4 && kind != 1 && kind != 5) || low >= (kind & 1 ? (u32)CX_MEM2_SIZE : (u32)CX_RAM_SIZE)) return;
        line = (low >> 7) + (kind & 1 ? (u32)PATH_MEM1 : 0);
        was = p->seen[line];
        p->seen[line] = (u16)now;
        if ((!was || now - was > (u32)j->pathLife >> PATH_UNIT) && p->nLine < PATH_LINES)
        {
            p->line[p->nLine].what = (kind & 1 ? 0x90000000u : 0x80000000u) | (low & ~127u);
            p->line[p->nLine++].time = t;
        }
        if (many == 1) return;
    }
}

static u32 path_first(const PathNote *l, u32 n, u32 time) /* the first note that is not before this time */
{
    u32 lo = 0, hi = n;
    while (lo < hi)
    {
        const u32 m = (lo + hi) / 2;
        if (l[m].time < time) lo = m + 1;
        else hi = m;
    }
    return lo;
}

/* Both rounds go the same way, but not at the very same time, and a mark's first instruction also runs inside of other traces. So for each step the runs of that instruction near the time when
   it is due are looked at, and the longest chain of them is taken that goes forward and whose times fit those of the steps */
enum { FIT_WAYS = 8, FIT_BACK = 8, FIT_OFF = 20000 };
struct PathFit { u32 time; s32 score; s16 from; u8 way, pad; };
static void path_fit(u32 *found, u32 *off)
{
    Path *p = &s_path;
    PathFit (*fit)[FIT_WAYS] = (PathFit (*)[FIT_WAYS])malloc((p->nStep + 1) * sizeof(*fit));
    u32 k, i, q, n, w = 0;
    s32 best = -1, at = -1, far = -1, farBest = -1;
    u32 farWay = 0;
    u64 sum = 0;
    *found = *off = 0;
    for (k = 0; k < p->nStep; k++) p->step[k].seen = 0xFFFFFFFFu;
    for (k = 0; fit && k < p->nStep; k++)
    {
        const PathStep *s = &p->step[k];
        const u32 from = s->time > PATH_NEAR ? s->time - PATH_NEAR : 0;
        memset(fit[k], 0, sizeof(fit[k]));
        for (n = 0, q = path_first(p->pass, p->nPass, from); q < p->nPass && p->pass[q].time <= s->time + PATH_NEAR; q++)
        {
            const u32 t = p->pass[q].time + 1, d = t > s->time ? t - s->time : s->time - t;
            if (p->pass[q].what != s->mark) continue;
            if (n < FIT_WAYS) i = n++;
            else /* the farthest one makes room */
            {
                u32 last = 0;
                for (i = 0; i < FIT_WAYS; i++)
                {
                    const u32 o = fit[k][i].time, e = o > s->time ? o - s->time : s->time - o;
                    const u32 b = fit[k][last].time, f = b > s->time ? b - s->time : s->time - b;
                    if (e > f) last = i;
                }
                i = fit[k][last].time;
                if ((i > s->time ? i - s->time : s->time - i) <= d) continue;
                i = last;
            }
            fit[k][i].time = t;
        }
        for (i = 0; i < FIT_WAYS; i++)
        {
            PathFit *f = &fit[k][i];
            u32 back;
            if (!f->time) continue;
            f->score = 2 * FIT_OFF;
            f->from = -1;
            for (back = 1; back <= FIT_BACK && back <= k; back++)
                for (u32 o = 0; o < FIT_WAYS; o++)
                {
                    const PathFit *e = &fit[k - back][o];
                    const u32 want = s->time - p->step[k - back].time, is = f->time - e->time, d = is > want ? is - want : want - is;
                    s32 score;
                    if (!e->time || e->time >= f->time) continue;
                    score = e->score + 2 * FIT_OFF - (s32)min2(d, (u32)FIT_OFF);
                    if (score > f->score) f->score = score, f->from = (s16)(k - back), f->way = (u8)o;
                }
            /* farther back than that: only the best of all */
            if (far >= 0 && fit[far][farWay].time < f->time && fit[far][farWay].score + FIT_OFF > f->score) f->score = fit[far][farWay].score + FIT_OFF, f->from = (s16)far, f->way = (u8)farWay;
            if (f->score > best) best = f->score, at = (s32)k, w = i;
        }
        if (k >= FIT_BACK)
            for (i = 0; i < FIT_WAYS; i++)
                if (fit[k - FIT_BACK][i].time && fit[k - FIT_BACK][i].score > farBest) farBest = fit[k - FIT_BACK][i].score, far = (s32)(k - FIT_BACK), farWay = i;
    }
    for (; fit && at >= 0;)
    {
        const PathFit *f = &fit[at][w];
        const u32 t = p->step[at].time;
        p->step[at].seen = f->time - 1;
        sum += f->time > t ? f->time - t : t - f->time;
        ++*found;
        at = f->from;
        w = f->way;
    }
    free(fit);
    if (*found) *off = (u32)(sum / *found);
    for (k = 0; k < p->nStep; k++)
    {
        PathStep *s = &p->step[k];
        if (s->seen != 0xFFFFFFFFu) continue;
        s->seen = k ? s[-1].seen + (s->time - s[-1].time) : 0;
        for (q = k + 1; q < p->nStep && s[q - k].seen == 0xFFFFFFFFu; q++) {}
        if (q < p->nStep && s->seen > s[q - k].seen) s->seen = s[q - k].seen;
    }
}

/* the lines of the round that was walked, for the steps of the one before */
static void path_lists(void)
{
    Path *p = &s_path;
    u32 k, found, off, longest = 0, cut = 0;
    path_fit(&found, &off);
    p->nList = 0;
    if (p->nStep)
    {
        const u32 begin = path_first(p->line, p->nLine, p->step[0].seen);
        for (k = 0; k < p->nLine; k++) p->list[k] = p->line[k + begin < p->nLine ? k + begin : k + begin - p->nLine].what;
        for (k = 0; k < p->nStep; k++)
        {
            PathStep *s = &p->step[k];
            const u32 from = path_first(p->line, p->nLine, s->seen), to = k + 1 < p->nStep ? path_first(p->line, p->nLine, s[1].seen) : p->nLine + begin;
            u32 n = to - from;
            s->first = from - begin;
            if (n > PATH_LONG) cut += n - PATH_LONG, n = PATH_LONG;
            s->n = (u16)n;
            p->nList += n;
            if (n > longest) longest = n;
        }
    }
#ifdef CX_PC_RUN
    if (getenv("PATHLOG"))
    {
        FILE *f = fopen(getenv("PATHLOG"), "w");
        for (k = 0; f && k < p->nStep; k++) fprintf(f, "s %u %u %u %u %08X %u\n", p->step[k].mark, p->step[k].time, p->step[k].seen, p->step[k].n, p->mark[p->step[k].mark].pc, p->mark[p->step[k].mark].before);
        for (k = 0; f && k < p->nPass; k++) fprintf(f, "p %u %u %08X\n", p->pass[k].what, p->pass[k].time, p->mark[p->pass[k].what].pc);
        if (f) fclose(f);
        char t[300];
        snprintf(t, sizeof(t), "%s.bin", getenv("PATHLOG"));
        f = fopen(t, "wb");
        for (k = 0; f && k < p->nStep; k++)
        {
            const u32 z[2] = { p->step[k].n, p->step[k].seen };
            fwrite(z, 4, 2, f);
            fwrite(p->list + p->step[k].first, 4, p->step[k].n, f);
        }
        if (f) fclose(f);
    }
#endif
    CX_INFO("[path] %u steps, %u found again, %u cycles from where they were due on average; %u lines, %u on the lists, the longest %u, %u cut off", p->nStep, found, off, p->nLine, p->nList, longest, cut);
}

static int tape_marks(CxJit *j);
int cx_jit_path(CxJit *j, int start, u32 round)
{
    Path *p = &s_path;
    const int tape = j->path == 4;
    if (start)
    {
        path_unhook(j);
        path_forget(j);
        if (j->path == 5) /* the tape finds its place itself */
        {
            j->tapeFar = j->tapeNear = j->tapeNew = p->fields = 0;
            p->phase = s_t2 && j->tape && !j->vmMode ? PATH_KEYS : PATH_OFF;
            return p->phase != PATH_OFF;
        }
        if (!s_t2 || !j->path || !j->rtMark || j->vmMode || s_asking || (tape && !j->tape) || !path_memory(!tape) || !path_all(j)) return 0;
        p->phase = PATH_COUNT;
        p->field = p->nLog = 0;
        p->start = path_now(j);
        return 1;
    }
    if (p->phase == PATH_OFF) return 0;
    if (p->phase == PATH_KEYS)
    {
        if (++p->fields < 120) return 1;
        CX_INFO("[tape] a field: from another place %u, a little farther on or back %u, not known %u; %u traces write %u words", j->tapeFar / p->fields, j->tapeNear / p->fields, j->tapeNew / p->fields,
                g_cxT2Stats.taped, g_cxT2Stats.tapeWords);
        j->tapeFar = j->tapeNear = j->tapeNew = p->fields = 0;
        return 1;
    }
    if (++p->field % round) return 1;
    switch (p->phase)
    {
    case PATH_COUNT:
        for (u32 k = 0; k < p->nMark; k++)
        {
            PathMark *m = &p->mark[k];
            if (!m->n) path_word(j, m, k, 0);
            m->before = m->n;
            m->n = 0;
        }
        break;
    case PATH_WATCH:
        path_choose(j);
        if (tape)
        {
            p->phase = PATH_LAY;
            p->start = j->tapeAt;
            p->fields = 0;
            j->tapeLay = 1;
            if (tape_marks(j)) return 1;
            path_unhook(j);
            p->phase = PATH_OFF;
            return 0;
        }
        for (u32 k = 0; k < p->nMark; k++) p->mark[k].n = 0;
        break;
    case PATH_LAY:
        j->tapeLay = 0;
        j->tapeFar = j->tapeLate = 0;
        p->phase = PATH_TAPE;
        CX_INFO("[tape] %u words in this round; %u traces write %u words", ((j->tapeAt - p->start) & ((1u << 19) - 1)) / 4, g_cxT2Stats.taped, g_cxT2Stats.tapeWords);
        return 1;
    case PATH_TAPE:
        if ((p->fields += round) < 120) return 1;
        CX_INFO("[tape] a field: %u landmarks were far from their place, %u words too late", j->tapeFar / p->fields, j->tapeLate / 4 / p->fields);
        j->tapeFar = j->tapeLate = p->fields = 0;
        return 1;
    case PATH_STEP:
        path_steps(j);
        break;
    case PATH_WALK:
        j->pathWalk = 0;
        path_lists();
        p->at = p->met = p->jumped = p->lost = p->asked = p->fields = p->ticks = 0;
        if (j->path < 2)
        {
            path_unhook(j);
            p->phase = PATH_OFF;
            return 0;
        }
        break;
    default:
        if ((p->fields += round) < 120) return 1;
        CX_INFO("[path] a field: %u landmarks, %u not the next one, %u without a step; %u lines in %u ticks", p->met / p->fields, p->jumped / p->fields, p->lost / p->fields, p->asked / p->fields, p->ticks / p->fields);
        p->met = p->jumped = p->lost = p->asked = p->fields = p->ticks = 0;
        return 1;
    }
    p->phase++;
    p->nLog = 0;
    p->start = path_now(j);
    return 1;
}
/* ---- the tape ----

   The lists of cx_jit_path() get old, and what a landmark asks for comes all at once. So a load that often waits for the memory writes down its address, on a tape. One round of the game's
   loop later nearly the same loads come in nearly the same order. So whoever writes a word there first reads the one so many words farther on, which is from the round before, and asks for
   its line: it will be needed soon. The landmarks keep the place, each of them goes back to where on the tape it was in the first round, see emit_tape().

   The tape is a ring whose size is a power of two and which begins at a multiple of that. A trace takes its place at the entry and moves on by all of its words; those it does not get to
   keep what was there. tapeAt is the next word */
enum { TAPE_RING = 1 << 19, TAPE_MORE = 2048 /* in front of it, for what is behind the place */, TAPE_HASH = 1 << 14, TAPE_STUB = 32, TAPE_TAB = 4 << CX_JIT_TAPE_BITS };
static struct Tape
{
    u32 *ring;
    void *all;
    u32 *left; /* for each hook: so many runs of its trace until the one that is watched, see further down */
    u32 nKnown, from;
    u32 known[TAPE_HASH];
} s_tape;

static inline u32 tape_hash(u32 spot) { return spot * 0x9E3779B1u >> 18; }

static int tape_known(u32 spot)
{
    u32 h;
    if (!s_tape.nKnown) return 0;
    for (h = tape_hash(spot); s_tape.known[h]; h = (h + 1) & (TAPE_HASH - 1))
        if (s_tape.known[h] == spot) return 1;
    return 0;
}

/* This instruction of the trace that begins at head is a load that often waits for the memory. Head 0: forget all of them */
int cx_jit_tape_mark(u32 head, u32 insn)
{
    const u32 spot = tape_spot(head, insn);
    u32 h;
    if (!head)
    {
        memset(s_tape.known, 0, sizeof(s_tape.known));
        s_tape.nKnown = 0;
        return 1;
    }
    if (tape_known(spot)) return 1;
    if (s_tape.nKnown >= TAPE_HASH / 2) return 0;
    for (h = tape_hash(spot); s_tape.known[h]; h = (h + 1) & (TAPE_HASH - 1)) {}
    s_tape.known[h] = spot;
    s_tape.nKnown++;
    return 1;
}

static void tape_free(void)
{
    cx_big_free(s_tape.all);
    s_tape.all = NULL;
    s_tape.ring = s_tape.left = NULL;
}

static int tape_ring(CxJit *j)
{
    u8 *all, *at;
    if (s_tape.ring) return 1;
    if (!(all = (u8 *)cx_big_alloc(2 * TAPE_RING))) return 0;
    at = (u8 *)(((uintptr_t)all + TAPE_MORE + TAPE_RING - 1) & ~(uintptr_t)(TAPE_RING - 1));
    if (at + TAPE_RING > all + 2 * TAPE_RING)
    {
        cx_big_free(all);
        return 0;
    }
    s_tape.all = all;
    s_tape.ring = (u32 *)at;
    for (s32 k = -TAPE_MORE / 4; k < TAPE_RING / 4; k++) s_tape.ring[k] = (u32)(uintptr_t)at; /* to ask for this line does no harm */
    j->tapeAt = (u32)(uintptr_t)at;
    all = at - all >= TAPE_MORE + 2 * TAPE_TAB ? (u8 *)((uintptr_t)(at - TAPE_MORE - TAPE_TAB) & ~(uintptr_t)(TAPE_TAB - 1)) : at + TAPE_RING; /* the table is where room is left */
    memset(all, 0, TAPE_TAB);
    j->tapeTab = (u32)(uintptr_t)all;
    s_tape.left = (u32 *)(all + TAPE_TAB);
    j->tapeDist = 0;
    return 1;
}

int cx_jit_tape_first(CxJit *j, u32 pc)
{
    return tape_known(tape_spot(pc, CX_JIT_TAPE_FIRST)) && tape_ring(j);
}

/* The landmarks that have been chosen get a line of the cache each, as emit_tape() wants it */
static int tape_marks(CxJit *j)
{
    Path *p = &s_path;
    u32 k, n = 0;
    for (k = 0; k < p->nMark; k++) n += p->mark[k].on;
    if (!n || cold_words(j) < TAPE_STUB * (n + 1) + 4096) return 0;
    j->coldUsed = (j->coldUsed + 127) & ~127u;
    for (k = 0; k < p->nMark; k++)
    {
        PathMark *m = &p->mark[k];
        u32 *w = (u32 *)(j->mem + j->coldUsed);
        if (!m->on) continue;
        memset(w, 0, 4 * TAPE_STUB);
        w[0] = 0x48000001u | ((u32)(s32)((const u8 *)j->rtTape - (const u8 *)w) & 0x03FFFFFCu);
        w[1] = m->was;
        w[2] = 0x48000000u | ((u32)(s32)((const u8 *)(m->at + 1) - (const u8 *)(w + 2)) & 0x03FFFFFCu);
        w[4] = 4 * (min2((u32)m->n, (u32)TAPE_STUB - 5) - 1);
        if (j->flushIcache) j->flushIcache(w, 4 * TAPE_STUB);
        *m->at = 0x48000000u | ((u32)(s32)((const u8 *)w - (const u8 *)m->at) & 0x03FFFFFCu);
        if (j->flushIcache) j->flushIcache(m->at, 4);
        j->coldUsed += 4 * TAPE_STUB;
    }
    return 1;
}

/* ---- which traces look? ----

   A trace that looks whether the tape is in the right place, see emit_tape_key(), pays some cycles for it in each run, and some hundred when it is not. It saves what comes from memory
   until the next one looks. Which ones are worth that is tried on a recording of a few rounds: at first all of them look that do not run all the time. Then one after the other is left out, or
   taken in again, if that is better. Only the difference is counted, each time from the run where the place becomes another one to the run where it is the same again */
struct TapeRun
{
    u32 at;      /* its first word in the recording */
    u32 last;    /* the first word of the run before that began with the same address, + 1 */
    u32 lag;     /* if it looks: from there on the words are read that lie so far back, 0: none */
    u32 next;    /* the next run of the same trace, + 1 */
    u16 who, cost;
};
struct TapeWho
{
    u32 head, first, end, n; /* its runs: the first and the last one, + 1, and how many */
    u8 on;
};
#ifndef PICK_TEST
enum { PICK_LOOK = 80, PICK_NEAR = 300, PICK_NEW = 400, PICK_FAR = 1600, /* cycles */
       PICK_WORD = 146, /* what a word saves that is found: not each of them would have come from memory */
       PICK_LEAST = 5000, PICK_PASSES = 2 };
#endif
enum { PICK_HASH = 15, PICK_FWD = 64, PICK_BACK = 256, PICK_SOON = 40 /* words, as in emit_tape_key() */ };
static struct Pick
{
    u32 *word;
    TapeRun *run;
    TapeWho *who;
    u16 *turn;
    u32 nWord, nRun, nWho, nTurn, at, pass, ring;
    u32 work, found, after, lag; /* words compared; found with those that look at the end, of how many, and how far back they are read */
} s_pick;

/* So many words are the same line as the one that lies so far back */
static u32 pick_same(Pick *p, u32 from, u32 to, u32 lag)
{
    const u32 *a = p->word + from, *b = a - lag, *e = p->word + to;
    u32 n = 0;
    if (!lag || lag > from) return 0;
    p->work += to - from;
    for (; a + 4 <= e; a += 4, b += 4)
        n += ((a[0] ^ b[0]) < 128u) + ((a[1] ^ b[1]) < 128u) + ((a[2] ^ b[2]) < 128u) + ((a[3] ^ b[3]) < 128u);
    for (; a < e; a++, b++) n += (*a ^ *b) < 128u;
    return n;
}

/* This run looks: how far back the words are read after that */
static u32 pick_look(const Pick *p, const TapeRun *r, u32 lag, u32 *cost)
{
    u32 to;
    s32 d;
    *cost = PICK_LOOK;
    if (lag && lag <= r->at && p->word[r->at - lag] == p->word[r->at]) return lag;
    *cost = PICK_NEW;
    if (!r->last) return lag;
    to = r->at - (r->last - 1);
    if (to >= p->ring) return lag;
    d = (s32)(lag - to);
    if (lag && d > 0 && d <= PICK_FWD) *cost = PICK_NEAR + 5 * (u32)d;
    else if (lag && d < 0 && d >= -PICK_BACK) *cost = PICK_NEAR;
    else if (to < PICK_SOON) return lag;
    else *cost = PICK_FAR;
    return to;
}

/* What it brings if trace w looks, or no longer does. go: from now on it is so */
static s32 pick_try(Pick *p, u32 w, int go)
{
    const int add = !p->who[w].on;
    const u32 end = p->nRun;
    s32 gain = 0;
    u32 k, done = 0;
    for (k = p->who[w].first; k; k = p->run[k - 1].next)
    {
        u32 i = k - 1, was, now;
        if (i < done) continue;
        for (was = i; was && !p->who[p->run[was - 1].who].on; was--) {}
        was = now = was ? p->run[was - 1].lag : 0;
        for (;;)
        {
            TapeRun *r = &p->run[i];
            const int on = p->who[r->who].on;
            u32 cost, to;
            if (on) gain += r->cost, was = r->lag;
            if (r->who == w ? add : on)
            {
                now = pick_look(p, r, now, &cost);
                gain -= (s32)cost;
                if (go) r->lag = now, r->cost = (u16)cost;
            }
            i++;
            if (was == now) break;
            while (i < end && p->run[i].who != w && !p->who[p->run[i].who].on) i++;
            to = i < end ? p->run[i].at : p->nWord;
            gain += PICK_WORD * ((s32)pick_same(p, r->at, to, now) - (s32)pick_same(p, r->at, to, was));
            if (i == end) break;
        }
        done = i;
    }
    if (go) p->who[w].on = (u8)add;
    return gain;
}

static int pick_order(const void *a, const void *b)
{
    const u32 x = *(const u16 *)a, y = *(const u16 *)b;
    return s_pick.who[x].n > s_pick.who[y].n ? -1 : s_pick.who[x].n < s_pick.who[y].n ? 1 : x < y ? -1 : x > y;
}

/* All of them look: the first runs up to `to`, after those that have been here already. The hash table is empty at the beginning */
static void pick_link(Pick *p, u32 *hash, u32 from, u32 to)
{
    u32 k, lag = from ? p->run[from - 1].lag : 0;
    for (k = from; k < to; k++)
    {
        TapeRun *r = &p->run[k];
        u32 *h = &hash[(p->word[r->at] * 0x9E3779B1u ^ r->who * 0x85EBCA6Bu) >> (32 - PICK_HASH)], cost;
        const TapeRun *o = *h ? &p->run[*h - 1] : NULL;
        r->last = o && p->word[o->at] == p->word[r->at] && o->who == r->who ? o->at + 1 : 0;
        *h = k + 1;
        r->lag = lag = pick_look(p, r, lag, &cost);
        r->cost = (u16)cost;
    }
}

static void pick_start(Pick *p)
{
    u32 k;
    p->nTurn = p->at = p->pass = p->work = p->found = p->after = p->lag = 0;
    for (k = 0; k < p->nWho; k++)
    {
        p->who[k].on = p->who[k].n != 0;
        if (p->who[k].on) p->turn[p->nTurn++] = (u16)k;
    }
    qsort(p->turn, p->nTurn, sizeof(*p->turn), pick_order);
}

/* Goes on until so many words are compared. 0: that was all */
static int pick_more(Pick *p, u32 most)
{
    const u32 work = p->work;
    while (p->pass < PICK_PASSES)
    {
        for (; p->at < p->nTurn; p->at++)
        {
            const u32 w = p->turn[p->at];
            if (p->work - work >= most) return 1;
            if (pick_try(p, w, 0) > (p->who[w].on ? -PICK_LEAST : PICK_LEAST)) pick_try(p, w, 1);
        }
        p->at = 0;
        p->pass++;
    }
    for (; p->at < p->nRun; p->at++) /* what comes out of it */
    {
        const TapeRun *r = &p->run[p->at];
        if (p->work - work >= most) return 1;
        if (p->who[r->who].on) p->lag = r->lag;
        if (r->at < p->nWord / 3 * 2) continue; /* the first time around there is nothing to find */
        const u32 end = p->at + 1 < p->nRun ? r[1].at : p->nWord;
        p->after += end - r->at;
        p->found += pick_same(p, r->at, end, p->lag);
    }
    return 0;
}
/* ---- the tape, learned from the game ----

   Which loads wait for the memory and which traces should look is different in each game, and nobody knows it beforehand. So the game shows it while it runs, see cx_jit_tape_learn():
   - Some traces at a time get a hook, which counts their runs. Now and then, when a number thrown with a dice has been counted down, the interpreter goes along the way of the trace
     instead, and each load is timed. Every run must have the same chance: what waits when the game begins with something does not when it does the same once more.
   - When the game leaves the trace there, the interpreter goes on with it for as long as a trace may be. If most runs go another way than the trace has guessed, it is made anew the way they
     go and watched once more.
   - The traces with loads that wait are made anew and write on the tape, for a while with their number in front of the words.
   - What they write in a few fields is kept, and the numbers say where the runs begin. The part above chooses who looks.
   - All of them are made once more, the way they stay.
   It goes into the file, so the next time the traces are right from the beginning, and only what is new is watched. A bit of all that is done in each field */
enum { LEARN_OFF, LEARN_WATCH, LEARN_NUMBERS, LEARN_KEEP, LEARN_SORT, LEARN_PICK, LEARN_LAST, LEARN_DONE };
enum { HOOKS = 256, HOOK_STUB = 16 /* words, half a line of the cache */, HOOK_LEFT = 12 /* the one of them that is counted down */, HOOK_WAIT = 32 /* so many at most are counted at the same time, for each run of WATCH_FIELD: it takes longer */,
       HOOK_COUNT = 2 /* fields in which the runs are only counted */,       HOOK_FIELDS = 8 /* who does not come by for so long does not belong to what runs now */, HOOK_MANY = 0x40000000 };
enum { WATCH_SLOW = 9 /* the clock ticks every 40 cycles; the L2 cache takes 60 of them, the memory 450 and more */, WATCH_FIELD = 2 /* runs of a trace in a field */, WATCH_NONE = 8 /* at least so many of them */,
       WATCH_RUNS = 20 /* there is room for */, WATCH_ENOUGH = 14 /* at most */, WATCH_WIDE = 2 /* so many more or less than that is not certain yet, after all of them; after the first ones it is half of it */, WATCH_OFTEN = 20 /* percent of the runs */,
       WATCH_LEAST = 16, WATCH_MOST = 160 /* runs in a field */, WATCH_US = 100 /* in a field for all of them, and a part of the time that is left over */, WATCH_LITTLE = 30 /* for those that nobody misses */, WATCH_FREE = 1500 /* us: but not of these */, WATCH_LONG = 1000 /* us, and no longer than that */, WATCH_COST = 25 /* us for a run, as long as it is not known */, WATCH_ROUNDS = 8, WATCH_FEW = 64 /* a round in which no more is found out about is the last one */, WATCH_FIRST = 3, WATCH_PART = 8 /* after so many rounds it has to be one in so many of all */,
       WATCH_LATE = 24 /* so many hooks are not waited for */, WATCH_LOOKED = 200 /* looks */, WATCH_REST = 1800 /* fields */, WATCH_ON = 30 /* when a lot was found */ };
enum { TURN_LEFT = 60 /* percent of the runs that get there */, TURN_FEW = 5 /* at least so many */, TURN_PART = 5 /* and one in so many of all */,
       TURN_SOON = 80 /* percent, for a few runs */, TURN_BOTH = 25 /* percent: a way that so many do not go is done together with the other one, if that is possible */, GOAL_GOES = 70 /* percent: the trace goes on there instead of ending */, GOAL_PART = 10 /* one in so many: its end remembers it */, GOAL_HINT = 85 };
enum { KEEP_FIELDS = 6, KEEP_WORDS = 200000 /* four players write 25000 in a field */, SORT_WORDS = 10000 /* at a time, as many times as there is time in a field */, SORT_RUNS = 1000, PICK_WORDS = 10000, PICK_RUNS = 75 /* who runs more often in a field never looks */,
       PICK_GOOD = 35 /* percent of the words that have to be found, or else it is not worth it */ };
enum { LEARN_NEW = 100 /* traces with a tape, and it is all done again */, LEARN_TIMES = 5, LEARN_TELL = 600 /* fields */, SWEEP_PAGES = 128, TAPE_FILL = 92 /* percent */, TAPE_PART = 400 /* so many traces are one */, ALL_FIT = 78 /* percent of the traces lie in the order in which they run: that is enough */,
       WATCH_SCENE = 100 /* fields without: there was a loading screen, and other traces run now */,
       WIDE_SPARE = 2000 /* us left over in a field: there is time to watch what the looks have not seen */, WIDE_PART = 2 /* of what comes by in every so many fields at least */,
       WIDE_ROUNDS = 2 /* the second one is for those that go another way since the first one */, WIDE_POOR = 300 /* fields without WATCH_FREE: then there is no time for that */ };

struct Hook
{
    u32 rec;    /* number of the trace + 1, 0: free */
    u32 was;    /* the word in whose place the jump is */
    u32 since;  /* the field in which it was put there; later the last one in which a run was watched */
    u32 runs;   /* so many of them */
    u32 gap;    /* and on average so many from one to the next. 0: they are only counted */
    u32 load;   /* how many that makes in a field, in 16ths */
};
/* The way of a run: WAY_* for each branch, up to a 1 like T2::dirs; WAY_BOTH: a jump by a register back behind the call it has come by, WAY_NEW: such a jump to the next one of goal */
struct WatchPath { u64 dirs; u32 goal[GOALS]; u32 slow[(T2_INSN + 31) / 32]; /* a bit for each of its instructions: a load that waited */ u8 n, nGoal, free[2]; };
static struct Learn
{
    u32 phase, field, stubs;
    Hook hook[HOOKS];
    u8 (*wait)[T2_INSN];       /* for each of them and each instruction: so often it was waited for */
    WatchPath (*path)[WATCH_RUNS]; /* and where its runs went */
    u32 used, quota, each;     /* runs in this field, how many there may be, and of one trace */
    u32 left;                  /* us that are left over in a field, over some of them: many games do all their work in every other one, and that is the one to be watched */
    u32 least, before;         /* and in those two fields after each other that had the least of it lately; in the last one */
    u32 turned, turns;         /* traces that will go another way: they are to be made; all so far */
    u32 dice;
    int planned, turning, early; /* turning: those that go another way are being made. early: in this round it was not certain yet that the game goes on like that */
    u32 wide, wides;    /* this round is for those that no look has seen; so many of them since the scene began */
    u32 poor;           /* fields in a row of such a round that had hardly any time left */
    u16 *todo;
    u32 nTodo, atTodo, round, told, toldRound, fresh, found, tries; /* found: told in the last pass */
    u32 times, rest, tell;     /* so often all of it was done; fields */
    u32 all;                   /* what s_tapeAll will be when the last ones are made */
    u32 still;                 /* fields since the game did what it goes on doing */
    u32 ready;                 /* so often new ones were made */
    u32 from, kept, step, at2, who; /* what is kept: place on the tape, words, fields or steps, how far it is sorted, whose run it is */
    int begins, want;
    u16 *count;
    u32 *hash;
    u32 runs, insns, loads, slow, fields, lost; /* insns: of these runs; lost: runs of traces that were given up again */
    u64 tRun, tField;
} s_learn;
#if defined(__GNUC__)
#define WATCH_ALONE __attribute__((noinline))
#else
#define WATCH_ALONE
#endif
static int s_tapeWant; /* how the traces with a tape are to be made anew, TAPE_ANY: they are not */
static u32 s_tapeAll;  /* and with them all the others that run all the time, up to this one: hardly anything lies in the order of the game */
#if defined(CX_PC_RUN)
extern int (*g_cxTapeSlow)(u32 ea); /* the PC has no such memory: a model of it says so */
extern u32 g_cxTapeMost;            /* runs in a field */
extern FILE *g_cxTapeTold;
u32 g_cxTapeAt[2]; /* marks at something else, at a load */
extern u32 g_cxTapeTune[12]; /* to try others, 0: as it is */
#define TUNE(k, v) (g_cxTapeTune[k] ? g_cxTapeTune[k] : (u32)(v))
#elif defined(CX_TAPE_TUNE) /* the same in a test on the console */
u32 g_cxTapeMost, g_cxTapeTune[12];
#define TUNE(k, v) (g_cxTapeTune[k] ? g_cxTapeTune[k] : (u32)(v))
#else
#define TUNE(k, v) (v)
#endif

static void pick_free(void)
{
    Pick *p = &s_pick;
    free(p->word);
    free(p->run);
    free(p->who);
    free(p->turn);
    memset(p, 0, sizeof(*p));
    free(s_learn.count);
    free(s_learn.hash);
    s_learn.count = NULL;
    s_learn.hash = NULL;
}

static void learn_free(void)
{
    pick_free();
    free(s_learn.wait);
    free(s_learn.path);
    free(s_learn.todo);
    memset(&s_learn, 0, sizeof(s_learn));
    memset(s_told, 0, sizeof(s_told));
    s_tapeWant = TAPE_ANY;
    s_tapeAll = 0;
}

/* the code memory is empty, and with it all hooks are gone */
static void learn_forget(CxJit *j)
{
    Learn *l = &s_learn;
    memset(l->hook, 0, sizeof(l->hook));
    l->stubs = l->nTodo = l->atTodo = l->round = l->turned = l->wide = l->wides = 0; /* s_ways knows the rest */
    l->planned = l->turning = 0;
    l->all = 0;
    pick_free();
    if (l->phase > LEARN_WATCH && l->phase < LEARN_DONE) l->phase = LEARN_WATCH; /* what is known by then is known */
    j->tapeLog = 0;
    s_tapeWant = TAPE_ANY;
    s_tapeAll = 0;
}

/* ---- hooks ---- */

static void hook_word(CxJit *j, u32 *at, u32 word)
{
    *at = word;
    if (j->flushIcache) j->flushIcache(at, 4);
}

static void hook_off(CxJit *j, Hook *h)
{
    T2Rec *r = &s_rec[h->rec - 1];
    hook_word(j, r->code + r->clock, h->was);
    r->hook = 0;
    h->rec = 0;
}

/* The trace goes: its hook as well */
static void hook_gone(CxJit *j, const T2Rec *r)
{
    if (r->hook) hook_off(j, &s_learn.hook[r->hook - 1]);
}

/* The word that hook number k counts down. It lies in the same line of the cache as the instructions that do it */
static inline u32 *hook_left(const CxJit *j, u32 k) { return (u32 *)(j->mem + s_learn.stubs) + HOOK_STUB * k + HOOK_LEFT; }

static u32 hook_dice(u32 n)
{
    s_learn.dice = s_learn.dice * 0x41C64E6Du + 12345;
    return (u32)((u64)(s_learn.dice >> 8) * n >> 24);
}

/* Where everybody comes by there is a jump now, to some instructions that count down. At 0 they go to C, with the address of the trace. All but the pinned registers is free there */
static void hook_on(CxJit *j, Hook *h)
{
    Learn *l = &s_learn;
    const T2Rec *r = &s_rec[h->rec - 1];
    u32 *w = (u32 *)(j->mem + l->stubs) + HOOK_STUB * (h - l->hook), *at = r->code + r->clock;
    const u32 left = (u32)(uintptr_t)(w + HOOK_LEFT);
    w[HOOK_LEFT] = HOOK_MANY;
    h->was = *at;
    h->since = l->field;
    h->runs = h->gap = h->load = 0;
    w[0] = ppc_d(15, 3, 0, (left + 0x8000) >> 16);
    w[1] = ppc_d(32, 4, 3, left);
    w[2] = ppc_d(11, 0, 4, 0); /* cmpwi cr0 */
    w[3] = ppc_d(14, 4, 4, 0u - 1);
    w[4] = ppc_d(36, 4, 3, left);
    w[5] = 16u << 26 | (j->hintSlow ? 14u : 12u) << 21 | (u32)PPC_EQ << 16 | 12;
    w[6] = h->was;
    w[7] = 0x48000000u | ((u32)(s32)((const u8 *)(at + 1) - (const u8 *)(w + 7)) & 0x03FFFFFCu);
    w[8] = ppc_d(15, 3, 0, r->pc >> 16);
    w[9] = ppc_d(24, 3, 3, r->pc);
    w[10] = 0x48000000u | ((u32)(s32)((const u8 *)j->rtTapeHook - (const u8 *)(w + 10)) & 0x03FFFFFCu);
    if (j->flushIcache) j->flushIcache(w, 4 * HOOK_STUB);
    hook_word(j, at, 0x48000000u | ((u32)(s32)((const u8 *)w - (const u8 *)at) & 0x03FFFFFCu));
}

static int hook_memory(CxJit *j)
{
    Learn *l = &s_learn;
    if (!l->wait) l->wait = (u8 (*)[T2_INSN])calloc(HOOKS, sizeof(*l->wait));
    if (!l->path) l->path = (WatchPath (*)[WATCH_RUNS])calloc(HOOKS, sizeof(*l->path));
    if (!l->todo) l->todo = (u16 *)calloc(T2_RECS, sizeof(u16));
    if (!l->wait || !l->path || !l->todo || !tape_ring(j) || (uintptr_t)(j->mem + j->memSize) >> 31) return 0;
    if (l->stubs) return 1;
    if (cold_words(j) < HOOKS * HOOK_STUB + 4096) return 0;
    l->stubs = j->coldUsed = (j->coldUsed + 127) & ~127u;
    j->coldUsed += 4 * HOOKS * HOOK_STUB;
    return 1;
}

static int rec_lives(const T2Rec *r) { return r->head && r->head->t2 == r->code; }

/* The traces nothing is known of yet, those first that were seen running most often: a look at the game now and then says where it is, see cx_jit_t2_seen(). Those that have not been seen at all do not count,
   nor do those that wait for being made anew. wide: they do, there is time for them */
static void watch_list(Learn *l, int wide)
{
    const int all = wide || s_looked < WATCH_LOOKED; /* or nobody looks */
    u32 n[256], k, at = 0;
    memset(n, 0, sizeof(n));
    for (k = rec_next(0); k < s_nRec; k = rec_next(k + 1))
        if (!s_rec[k].told && !s_rec[k].turn && !s_rec[k].hook && rec_lives(&s_rec[k]) && s_rec[k].head->gen) n[s_rec[k].seen]++;
    if (all) n[1] += n[0];
    for (k = 256; k-- > 1;) n[k] = at += n[k];
    for (k = rec_next(0); k < s_nRec; k = rec_next(k + 1)) /* what has been made just now runs now, so it stands in front of the others */
    {
        T2Rec *r = &s_rec[k];
        const u32 seen = all && !r->seen ? 1 : r->seen;
        if (seen && !r->told && !r->turn && !r->hook && rec_lives(r) && r->head->gen) l->todo[--n[seen]] = (u16)k;
        r->seen >>= 1;
    }
    l->nTodo = at;
    l->atTodo = 0;
    s_looked >>= 1;
}

/* Once a field: new traces take the place of those that are done, and whose runs have been counted is watched from now on, as long as there is time for it. Gives back how many there are */
static u32 hooks_field(CxJit *j)
{
    Learn *l = &s_learn;
    u32 k, n = 0, load = 0, wait = 0;
    for (k = 0; k < HOOKS; k++)
        if (l->hook[k].rec)
        {
            load += l->hook[k].load;
            wait += !l->hook[k].gap;
        }
    for (k = 0; k < HOOKS; k++)
    {
        Hook *h = &l->hook[k];
        u32 *left = hook_left(j, k);
        if (h->rec)
        {
            const u32 age = l->field - h->since, runs = HOOK_MANY - *left;
            if (h->gap ? age > 4 * HOOK_FIELDS : !runs && age > HOOK_FIELDS)
            {
                l->lost += h->runs;
                hook_off(j, h);
            }
            else if (h->gap)
            {
                if (*left > HOOK_MANY) *left = hook_dice(2 * h->gap); /* an interrupt came at the same time */
            }
            else if (l->wide && age >= HOOK_COUNT * WIDE_PART && WIDE_PART * runs < age) hook_off(j, h);
            else if (runs && age >= (u32)(l->wide ? HOOK_COUNT * WIDE_PART : HOOK_COUNT) && load < 16 * l->quota)
            {
                h->gap = 1 + runs / (age * l->each);
                h->load = 1 + min2(16 * runs / age, 16 * l->each);
                h->since = l->field;
                load += h->load;
                *left = hook_dice(2 * h->gap);
            }
        }
        while (!h->rec && wait < (l->wide ? (u32)HOOKS : TUNE(11, HOOK_WAIT) * l->each / WATCH_FIELD) && l->atTodo < l->nTodo)
        {
            const u32 rec = l->todo[l->atTodo++];
            T2Rec *r = &s_rec[rec];
            if (!rec_lives(r) || r->told || r->turn || r->hook) continue;
            h->rec = rec + 1;
            r->hook = (u16)(k + 1);
            memset(l->wait[k], 0, r->nInsn);
            hook_on(j, h);
            wait++;
        }
        n += h->rec != 0;
    }
    return n;
}

/* Is it certain by now, for each of its loads? Not as long as one of them waits about as often as WATCH_OFTEN says */
static int watch_enough(const u8 *wait, u32 runs, u32 n)
{
    const u32 often = TUNE(4, WATCH_OFTEN) * runs, wide = 100u * TUNE(1, WATCH_WIDE) * (runs + WATCH_RUNS) / (2 * WATCH_RUNS);
    if (runs >= TUNE(2, WATCH_ENOUGH)) return 1;
    if (runs < TUNE(3, WATCH_NONE)) return 0;
    for (u32 k = 0; k < n; k++)
        if (wait[k] && 100u * wait[k] + wide > often && 100u * wait[k] < often + wide) return 0;
    return 1;
}

/* A branch that a trace can go along both ways (but one that never goes on is none) */
static int way_branch(u32 op)
{
    const u32 o = op >> 26, x = op >> 1 & 0x3FF;
    return (o == 16 || (o == 19 && (x == 16 || x == 528))) && (op >> 21 & 0x14) != 0x14;
}

static inline int way_reg(u32 op) { return op >> 26 == 19 && ((op >> 1 & 0x3FF) == 16 || (op >> 1 & 0x3FF) == 528); }

/* The target of its b-th branch, a jump by a register that is not known by itself */
static u32 path_goal(const WatchPath *p, u32 b)
{
    const u64 w = p->dirs & ((1ull << 2 * b) - 1);
    u32 k = 0, i;
    for (i = 0; i < b; i++) k += (w >> 2 * i & 3) == WAY_NEW;
    return k < p->nGoal ? p->goal[k] : 0;
}

/* The next branch on the way of a trace from pc on, 0: there is none. Calls and jumps to a certain place are followed. at: goes on by the instructions before it */
static u32 path_branch(const CxJit *j, u32 pc, u32 *ret, u32 *nRet, u32 *at)
{
    for (u32 n = 0; n < 2 * T2_INSN; n++, ++*at)
    {
        u32 op;
        if (pc >> 28 != 8 || (pc & 0x3FFFFFFFu) >= CX_RAM_SIZE) return 0;
        op = cx_load_be32((const u8 *)j->sys->bus.ram + (pc & 0x3FFFFFFFu));
        if (way_branch(op) || way_reg(op)) return pc;
        if (op >> 26 == 18 || op >> 26 == 16)
        {
            u32 to = op >> 26 == 18 ? (u32)((s32)(op << 6) >> 6) & ~3u : (u32)(s32)(s16)(op & 0xFFFC);
            if (!(op & 2)) to += pc;
            if (op & 1 && to != pc + 4 && *nRet < 8) ret[(*nRet)++] = pc + 4;
            pc = to;
        }
        else pc += 4;
    }
    return 0;
}

/* Where the game goes on when both sides of the branch at pc are done at once, see t2_both(); 0: they cannot be */
static u32 path_join(const CxJit *j, u32 pc, u32 op)
{
    const u8 *ram = (const u8 *)j->sys->bus.ram;
    const u32 to = pc + (u32)(s32)(s16)(op & 0xFFFC);
    u32 join = to, at;
    if (!g_cxT2Both || op >> 26 != 16 || op & 3 || !(op >> 21 & 4) || to <= pc + 4 || to > pc + 4 * (BOTH_MOST + 2)) return 0;
    op = cx_load_be32(ram + (to - 4 & 0x3FFFFFFFu));
    if (op >> 26 == 18)
    {
        const s32 d = (s32)(op << 6) >> 6;
        if ((op & 3) || d <= 4 || d > 4 * (BOTH_MOST + 1)) return 0;
        join = to - 4 + (u32)d;
    }
    for (at = pc + 4; at < join; at += 4)
    {
        op = cx_load_be32(ram + (at & 0x3FFFFFFFu)) >> 26;
        if (at != to - 4 && (op == 16 || op == 18 || op == 19)) return 0;
    }
    return join;
}

/* The instructions from `at` to `end` of the way that the runs `in` have gone: how often each of its loads waited */
static void path_waits(const WatchPath *path, u32 in, u32 at, u32 end, u8 *wait)
{
    for (; in; in &= in - 1)
    {
        const u32 *const slow = path[__builtin_ctz(in)].slow;
        for (u32 w = at / 32; w < (T2_INSN + 31) / 32 && 32 * w < end; w++)
            for (u32 m = slow[w]; m; m &= m - 1)
            {
                const u32 k = 32 * w + (u32)__builtin_ctz(m);
                if (k >= at && k < end) wait[k]++;
            }
    }
}

/* What the runs have shown of the way of a trace. 1: the game mostly goes another one, and `ways` and `goals` get it, as far as enough runs have gone it. 0: it is right, and they are what is
   known of it from now on. wait: what is known of the loads on the other way, for so many instructions as it gives back in `known`: when it does both sides of a branch, only the trace itself
   can say which numbers those behind it have */
static int watch_way(const CxJit *j, const T2Rec *r, const WatchPath *path, u32 runs, u64 *ways, u32 *goals, u8 *wait, u32 *known)
{
    const u32 left = runs < WATCH_LEAST ? TURN_SOON : TURN_LEFT;
    u32 in = runs >= 32 ? 0xFFFFFFFFu : (1u << runs) - 1; /* the runs that have gone this way so far */
    u32 b, k, i, g = 0, was = 0, same = 1, pc = r->pc, ret[8], nRet = 0; /* goals of the trace so far; it goes there itself */
    u32 at = 0, first;
    u64 to = 1;
    memset(goals, 0, sizeof(*s_goals));
    memset(wait, 0, T2_INSN);
    *known = T2_INSN;
    for (b = 0; b < WAY_MOST; b++)
    {
        const int has = r->dirs >> 2 * b > 3;
        const u32 is = same && has ? (u32)(r->dirs >> 2 * b) & 3 : (u32)WAY_NEW;
        u32 op, n[4] = { 0, 0, 0, 0 }, here, way, goal = 0;
        if (same && !has) break; /* so far the trace goes, and it is right */
        first = at;
        pc = path_branch(j, pc, ret, &nRet, &at);
        if (*known == T2_INSN) path_waits(path, in, first, pc ? ++at : (u32)T2_INSN, wait);
        if (!pc) break;
        op = cx_load_be32((const u8 *)j->sys->bus.ram + (pc & 0x3FFFFFFFu));
        for (k = 0; k < runs; k++)
            if (in >> k & 1 && path[k].n > b) n[path[k].dirs >> 2 * b & 3]++;
        here = n[0] + n[1] + n[2] + n[3];
        if (here < TURN_FEW || here * TURN_PART < runs) break; /* that says nothing any more */
        if (way_branch(op) && n[WAY_ON] + n[WAY_TAKEN])
        {
            const u32 join = path_join(j, pc, op);
            way = n[WAY_TAKEN] > n[WAY_ON] ? WAY_TAKEN : WAY_ON;
            if (is == WAY_BOTH) way = WAY_BOTH;
            else if (is != WAY_NEW && way != is && 100 * n[way] < left * here) way = is;
            else if (is == WAY_NEW && join && 100 * min2(n[WAY_ON], n[WAY_TAKEN]) >= TURN_BOTH * here) way = WAY_BOTH;
            if (way == WAY_BOTH)
            {
                if (!join) break;
                pc = join;
                *known = min2(*known, at);
            }
            else
            {
                if (is != WAY_NEW && way != is) same = 0;
                for (k = 0; k < runs; k++)
                    if (in >> k & 1 && (path[k].n <= b || (path[k].dirs >> 2 * b & 3) != way)) in &= ~(1u << k);
                if (way == WAY_ON) pc += 4;
                else if (op >> 26 == 16) pc = (op & 2 ? 0 : pc) + (u32)(s32)(s16)(op & 0xFFFC);
                /* or the jump by a register comes next, at the same place: see below */
            }
            to = (to & ~(1ull << 2 * b)) | (u64)(way | 4) << 2 * b;
            if (op >> 26 == 16 || way != WAY_TAKEN) continue;
            b++;
            /* the same instruction once more, now where it goes */
            if (b == WAY_MOST) break;
            {
                const int more = r->dirs >> 2 * b > 3;
                if (same && !more) break;
                n[0] = n[1] = n[2] = n[3] = 0;
                for (k = 0; k < runs; k++)
                    if (in >> k & 1 && path[k].n > b) n[path[k].dirs >> 2 * b & 3]++;
                here = n[WAY_BOTH] + n[WAY_NEW];
                if (here < TURN_FEW || here * TURN_PART < runs) break;
            }
        }
        {
            const u32 its = same && r->dirs >> 2 * b > 3 ? (u32)(r->dirs >> 2 * b) & 3 : (u32)WAY_NEW, back = nRet ? ret[nRet - 1] : 0;
            struct { u32 pc, n; } seen[8];
            u32 nSeen = 0, best = 0, most = 0, mine = 0;
            for (k = 0; k < runs; k++) /* the targets */
            {
                u32 t;
                if (!(in >> k & 1) || path[k].n <= b) continue;
                t = (path[k].dirs >> 2 * b & 3) == WAY_BOTH ? back : path_goal(&path[k], b);
                if (its == WAY_TAKEN && was < r->nGoal && t == r->goal[was]) mine++;
                for (i = 0; i < nSeen && seen[i].pc != t; i++) {}
                if (i == nSeen)
                {
                    if (nSeen == 8) continue;
                    seen[nSeen].pc = t;
                    seen[nSeen++].n = 0;
                }
                if (++seen[i].n > most) most = seen[i].n, best = i;
            }
            goal = seen[best].pc;
            if (its == WAY_BOTH) way = WAY_BOTH; /* the trace knows it by itself */
            else if (its == WAY_TAKEN)
            {
                way = WAY_TAKEN;
                if (goal != r->goal[was] && 100 * most >= left * here) same = 0;
                else if (2 * mine < here) way = WAY_ON, same = 0;
                else goal = r->goal[was];
            }
            else
            {
                way = 100 * most < GOAL_GOES * here || !goal ? WAY_ON : g < GOALS ? WAY_TAKEN : its != WAY_ON && goal == back ? WAY_BOTH : WAY_ON; /* it may find the way back itself, see t2_to() */
                if (its == WAY_ON && way != WAY_ON) same = 0;
            }
            to = (to & ~(1ull << 2 * b)) | (u64)(way | 4) << 2 * b;
            if (way == WAY_ON) /* the end: the most frequent ones, so that it finds them without the table */
            {
                u32 rest = here;
                for (; g < GOALS; g++)
                {
                    for (i = 1, best = 0; i < nSeen; i++)
                        if (seen[i].n > seen[best].n) best = i;
                    if (!seen[best].n || !seen[best].pc || seen[best].n * (u32)GOAL_PART < here) break;
                    goals[g] = seen[best].pc | (rest >= TURN_FEW && 100u * seen[best].n >= GOAL_HINT * rest ? GOAL_SURE : 0);
                    rest -= seen[best].n;
                    seen[best].n = 0;
                }
                break;
            }
            if (its == WAY_TAKEN) was++;
            if (way == WAY_TAKEN) goals[g++] = goal;
            else goal = its == WAY_BOTH && goal != back ? goal : back;
            for (k = 0; k < runs; k++)
                if (in >> k & 1 && (path[k].n <= b || ((path[k].dirs >> 2 * b & 3) == WAY_BOTH ? back : path_goal(&path[k], b)) != goal)) in &= ~(1u << k);
            if (goal == back && nRet) nRet--;
            else if (op & 1 && nRet < 8) ret[nRet++] = pc + 4;
            pc = goal;
        }
    }
    *ways = same ? r->dirs : to;
    if (same) /* what it has made of it itself, and what is known of its end */
    {
        for (; was < r->nGoal; was++)
            if (g < GOALS) goals[g++] = r->goal[was];
        return 0;
    }
    return 1;
}

/* turn: it goes another way than most of its runs, and that one is in ways and goals */
static void watch_told(CxJit *j, Hook *h, int turn, u64 ways, const u32 *goals, const u8 *wait, u32 known)
{
    Learn *l = &s_learn;
    T2Rec *r = &s_rec[h->rec - 1];
    const u32 *p = head_at(r->pc, 0);
    u32 n = 0;
    if (p && turn)
    {
#if defined(CX_PC_RUN)
        if (g_cxTapeTold)
        {
            fprintf(g_cxTapeTold, "%08X %u %u %u turns %llX -> %llX", r->pc, h->runs, r->nInsn, l->field, (unsigned long long)r->dirs, (unsigned long long)ways);
            for (u32 k = 0; k < h->runs; k++) fprintf(g_cxTapeTold, " %llX", (unsigned long long)l->path[h - l->hook][k].dirs);
            fprintf(g_cxTapeTold, " known %u", known);
            for (u32 k = 0; k < T2_INSN; k++)
                if (wait[k]) fprintf(g_cxTapeTold, " %u:%u", k, wait[k]);
            fprintf(g_cxTapeTold, "\n");
        }
#endif
        s_ways[p - s_head] = ways;
        memcpy(s_goals[p - s_head], goals, sizeof(*s_goals));
        s_learned = 1;
        r->turn = 1;
        l->turned++;
        l->turns++;
        if (known >= T2_INSN) /* once it is made anew, there is nothing left to be watched */
        {
            for (u32 k = 0; k < T2_INSN; k++)
                if (wait[k] && wait[k] * 100u >= TUNE(4, WATCH_OFTEN) * h->runs) n += (u32)cx_jit_tape_mark(r->pc, k);
            s_told[p - s_head] = 1;
            l->told++;
            l->fresh += n != 0;
        }
        hook_off(j, h);
        return;
    }
    for (u32 k = 0; k < r->nInsn; k++)
        if (wait[k] && wait[k] * 100u >= TUNE(4, WATCH_OFTEN) * h->runs) n += (u32)cx_jit_tape_mark(r->pc, k);
#if defined(CX_PC_RUN)
    if (g_cxTapeTold)
    {
        fprintf(g_cxTapeTold, "%08X %u %u %u", r->pc, h->runs, r->nInsn, l->field);
        for (u32 k = 0; k < r->nInsn; k++)
            if (wait[k]) fprintf(g_cxTapeTold, " %u:%u", k, wait[k]);
        fprintf(g_cxTapeTold, "\n");
        fflush(g_cxTapeTold);
    }
#endif
    r->told = (u8)(1 | (n || r->tape != TAPE_NONE ? 2 : 0));
    if (p)
    {
        s_told[p - s_head] = 1;
        if (!(g_cxT2Ways & 2)) /* from now on it always goes this way: the marks count its instructions */
        {
            s_ways[p - s_head] = ways;
            memcpy(s_goals[p - s_head], goals, sizeof(*s_goals));
        }
    }
    l->told++;
    l->fresh += n != 0;
    s_learned = 1;
    hook_off(j, h);
}

#if defined(__PPU__)
static __attribute__((noinline, aligned(128))) u32 load_time(const void *p) /* in one line of the cache: or else its own code would be waited for in between */
{
    u64 a, b;
    u32 x;
    __asm__ __volatile__("mftb %0\n\tlbz %2,0(%3)\n\tcmpw 7,%2,%2\n\tbne- 7,1f\n1:\tisync\n\tmftb %1" : "=&r"(a), "=r"(b), "=&r"(x) : "b"(p) : "cr7");
    return (u32)(b - a);
}
#endif

/* the address of a load, 0: something else or not the game's memory */
static u32 load_ea(const CxGekko *c, u32 op)
{
    const u32 p = op >> 26, ra = op >> 16 & 31, x = op >> 1 & 0x3FF;
    u32 ea = ra ? c->gpr[ra] : 0;
    if (p == 31 && (x == 23 || x == 55 || x == 87 || x == 119 || x == 279 || x == 311 || x == 343 || x == 375 || x == 535 || x == 567 || x == 599 || x == 631)) ea += c->gpr[op >> 11 & 31];
    else if ((p >= 32 && p <= 35) || (p >= 40 && p <= 43) || p == 46 || (p >= 48 && p <= 51)) ea += (u32)(s32)(s16)op;
    else if (p == 56 || p == 57) ea += (u32)((s32)(op << 20) >> 20);
    else return 0;
    if (ea >> 30 != 2) return 0;
    ea &= 0x3FFFFFFFu;
    return ea < CX_RAM_SIZE || (g_cxWii && ea - CX_MEM2_BASE < CX_MEM2_SIZE) ? ea | 0x80000000u : 0;
}

/* the address of the k-th instruction of a trace */
static u32 way_pc(const T2Rec *r, const u32 *way, u32 k)
{
    u32 i = 0;
    while (i + 1 < r->nRun && way[2 * i + 2] <= k) i++;
    return way[2 * i + 1] + 4 * (k - way[2 * i]);
}

static inline void path_note(WatchPath *p, u32 way)
{
    p->dirs = (p->dirs & ~(1ull << 2 * p->n)) | (u64)(way | 4) << 2 * p->n;
    p->n++;
}

/* A branch at `from` has gone to pc. 1: there is no more room for it */
static WATCH_ALONE int path_went(WatchPath *p, u32 op, u32 from, u32 pc, u32 *ret, u32 *nRet)
{
    const u32 next = from + 4;
    if (way_branch(op))
    {
        if (p->n == WAY_MOST) return 1;
        path_note(p, pc != next ? WAY_TAKEN : WAY_ON);
        if (pc == next) return 0;
    }
    if (way_reg(op))
    {
        if (p->n == WAY_MOST) return 1;
        if (*nRet && ret[*nRet - 1] == pc)
        {
            --*nRet;
            path_note(p, WAY_BOTH);
        }
        else
        {
            if (p->nGoal == GOALS) return 1;
            p->goal[p->nGoal++] = pc;
            path_note(p, WAY_NEW);
        }
    }
    if (op & 1 && pc != next && *nRet < 8) ret[(*nRet)++] = next;
    return 0;
}

void cx_interp_execute(CxGekko *c, u32 inst);

/* What comes most often is done here, everything as cx_interp_execute() does it. ea: where a load or a store with an offset goes in the game's memory, 0: something else. Gives back
   where it goes on, 0: this is for C */
static WATCH_ALONE u32 watch_quick(CxBus *bus, CxGekko *c, u32 pc, u32 op, u32 ea)
{
    const u32 d = op >> 21 & 31, a = op >> 16 & 31, b = op >> 11 & 31, im = (u32)(s32)(s16)op, un = op & 0xFFFF;
    u8 *const p = bus->ram + (ea & 0x3FFFFFFFu);
    u32 r, v, x, y;
    switch (op >> 26)
    {
    case 7: c->gpr[d] = c->gpr[a] * im; return pc + 4;
    case 10:
        x = c->gpr[a];
        v = x < un ? 8 : x > un ? 4 : 2;
        break;
    case 11:
        x = c->gpr[a];
        v = (s32)x < (s32)im ? 8 : (s32)x > (s32)im ? 4 : 2;
        break;
    case 14: c->gpr[d] = (a ? c->gpr[a] : 0) + im; return pc + 4;
    case 15: c->gpr[d] = (a ? c->gpr[a] : 0) + (op << 16); return pc + 4;
    case 16:
        if (!(d & 4) && ((--c->ctr != 0) == (d >> 1 & 1))) r = 0;
        else r = d & 16 || (c->cr >> (31 - a) & 1) == (d >> 3 & 1);
        if (op & 1) c->lr = pc + 4;
        if (r) return (op & 2 ? 0 : pc) + (u32)(s32)(s16)(op & 0xFFFC);
        return pc + 4;
    case 18:
        if (op & 1) c->lr = pc + 4;
        return (op & 2 ? 0 : pc) + ((u32)((s32)(op << 6) >> 6) & ~3u);
    case 19:
        x = op >> 1 & 0x3FF;
        if (x != 16 && x != 528) return 0;
        y = (x == 16 ? c->lr : c->ctr) & ~3u;
        if (x == 16 && !(d & 4) && ((--c->ctr != 0) == (d >> 1 & 1))) r = 0;
        else r = d & 16 || (c->cr >> (31 - a) & 1) == (d >> 3 & 1);
        if (op & 1) c->lr = pc + 4;
        if (r) return y;
        return pc + 4;
    case 20:
    case 21:
        x = b ? c->gpr[d] << b | c->gpr[d] >> (32 - b) : c->gpr[d];
        y = (0xFFFFFFFFu >> (op >> 6 & 31)) ^ ((0x7FFFFFFFu) >> (op >> 1 & 31));
        if ((op >> 1 & 31) < (op >> 6 & 31)) y = ~y;
        r = op >> 26 == 21 ? x & y : (c->gpr[a] & ~y) | (x & y);
        goto logic;
    case 24: c->gpr[a] = c->gpr[d] | un; return pc + 4;
    case 25: c->gpr[a] = c->gpr[d] | un << 16; return pc + 4;
    case 26: c->gpr[a] = c->gpr[d] ^ un; return pc + 4;
    case 27: c->gpr[a] = c->gpr[d] ^ un << 16; return pc + 4;
    case 28:
    case 29:
        r = c->gpr[d] & (op >> 26 == 28 ? un : un << 16);
        op |= 1;
        goto logic;
    case 31:
        x = c->gpr[d];
        y = c->gpr[b];
        switch (op >> 1 & 0x3FF)
        {
        case 0:
            x = c->gpr[a];
            v = (s32)x < (s32)y ? 8 : (s32)x > (s32)y ? 4 : 2;
            goto compare;
        case 32:
            x = c->gpr[a];
            v = x < y ? 8 : x > y ? 4 : 2;
            goto compare;
        case 28: r = x & y; goto logic;
        case 60: r = x & ~y; goto logic;
        case 124: r = ~(x | y); goto logic;
        case 316: r = x ^ y; goto logic;
        case 444: r = x | y; goto logic;
        case 922: r = (u32)(s32)(s16)x; goto logic;
        case 954: r = (u32)(s32)(s8)x; goto logic;
        case 40: r = y - c->gpr[a]; break;
        case 235: r = c->gpr[a] * y; break;
        case 266: r = c->gpr[a] + y; break;
        case 339:
            v = a | b << 5;
            if (v != 8 && v != 9) return 0;
            c->gpr[d] = v == 8 ? c->lr : c->ctr;
            return pc + 4;
        case 467:
            v = a | b << 5;
            if (v != 8 && v != 9) return 0;
            if (v == 8) c->lr = x;
            else c->ctr = x;
            return pc + 4;
        default: return 0;
        }
        if (op & 1) return 0;
        c->gpr[d] = r;
        return pc + 4;
    case 32: if (!ea) return 0; c->gpr[d] = cx_load_be32(p); return pc + 4;
    case 34: if (!ea) return 0; c->gpr[d] = *p; return pc + 4;
    case 40: if (!ea) return 0; c->gpr[d] = cx_load_be16(p); return pc + 4;
    case 42: if (!ea) return 0; c->gpr[d] = (u32)(s32)(s16)cx_load_be16(p); return pc + 4;
    case 48:
        if (!ea || ea & 3 || !(c->msr & CX_MSR_FP)) return 0;
        c->ps0[d] = c->ps1[d] = cx_convert_to_double(cx_load_be32(p));
        return pc + 4;
    case 50:
        if (!ea || ea & 3 || !(c->msr & CX_MSR_FP)) return 0;
        c->ps0[d] = (u64)cx_load_be32(p) << 32 | cx_load_be32(p + 4);
        return pc + 4;
    case 36: case 37: case 38: case 44: case 52: case 54: /* a store, and no code there */
    {
        const u32 to = ea & 0x3FFFFFFFu;
        if (!ea || !bus->codeMap || bus->codeMap[to >> 5] || bus->codeMap[(to + 7) >> 5]) return 0;
        x = op >> 26;
        if (x >= 52 && (ea & 3 || !(c->msr & CX_MSR_FP))) return 0;
        if (x == 54)
        {
            cx_bus_write(bus, to, (u32)(c->ps0[d] >> 32), 4);
            cx_bus_write(bus, to + 4, (u32)c->ps0[d], 4);
        }
        else cx_bus_write(bus, to, x == 52 ? cx_convert_to_single(c->ps0[d]) : c->gpr[d], x == 38 ? 1 : x == 44 ? 2 : 4);
        if (x == 37) c->gpr[a] = ea;
        return pc + 4;
    }
    default: return 0;
    }
compare:
    r = 28 - 4 * (d >> 2);
    c->cr = (c->cr & ~(15u << r)) | (v | c->xer >> 31) << r;
    return pc + 4;
logic:
    c->gpr[a] = r;
    if (op & 1) c->cr = (c->cr & 0x0FFFFFFFu) | (((s32)r < 0 ? 8 : r ? 4 : 2) | c->xer >> 31) << 28;
    return pc + 4;
}

/* All others, without what interp_step() and cx_gekko_step() have to look for */
static WATCH_ALONE void watch_step(CxJit *j, CxGekko *c, u32 op)
{
    const u32 k = op >> 26, x = op >> 1 & 0x3FF;
    const int tiny = (c->fpscr & 4) && !j->niFlush && (k >= 48 || k == 4) && k != 58 && k != 62 &&
                     !(k == 63 && (x == 583 || x == 711 || x == 134 || x == 70 || x == 38 || x == 64)); /* a trace keeps tiny numbers, see step_keeps_tiny() */
    if (tiny) c->fpscr &= ~4u;
    c->npc = c->pc + 4;
    cx_interp_execute(c, op);
    if (c->exceptions) cx_gekko_check_exceptions(c);
    c->pc = c->npc;
    c->cycles++;
    if (tiny) c->fpscr |= 4;
}

/* A look at the game that finds something new: its next n instructions one by one, for the way the branches go. As cx_jit_step() would do them: that one is only needed for a
   call in code that the recompiler has not seen yet */
void cx_jit_t2_walk(CxJit *j, CxGekko *c, u32 n)
{
    const u8 *const ram = (const u8 *)j->sys->bus.ram;
    const u32 msr = c->msr & (CX_MSR_IR | CX_MSR_DR), all = n;
    u32 pc = c->pc, sure = 0, jumped = 1;
    u64 now = c->cycles, until = c->sched.next;
    if (!(msr & CX_MSR_DR) || c->stop || c->gpr[1] >> 30 != 2) return;
    for (; n && now < until; n--)
    {
        const u32 from = pc;
        u32 op, k, ea = 0, next = 0;
        if (pc >> 28 != 8 || (pc & 0x3FFFFFFFu) >= CX_RAM_SIZE) break;
        if (jumped)
        {
            const CxJitBlock *b = cx_jit_t2_find(j, pc);
            if (b ? b->special || b->idle : cx_jit_special_at(j, pc)) break; /* C does this one, or the game waits. Both are jumped to */
            sure = b ? pc + 4 * b->firstInsns : 0;
        }
        op = cx_load_be32(ram + (pc & 0x3FFFFFFFu));
        k = op >> 26;
        if (k >= 32 && k < 56)
        {
            const u32 a = op >> 16 & 31;
            ea = (a ? c->gpr[a] : 0) + (u32)(s32)(s16)op;
            if ((ea >> 26 & 15) == 3 && (ea & 0x3FFFFC00u) != 0x0C008000u) cx_jit_fm_learn(j, pc); /* accesses to the hardware: a trace leaves them out from the start */
            if (ea >> 30 != 2 || !cx_bus_ram_range(ea & 0x3FFFFFFFu, 8)) ea = 0;
        }
        if (pc < sure || !(op & 1) || (k != 16 && k != 18 && k != 19)) next = watch_quick(&j->sys->bus, c, pc, op, ea);
        if (next)
        {
            now++;
            pc = next;
        }
        else
        {
            c->pc = pc;
            c->cycles = now;
            if (pc < sure) watch_step(j, c, op);
            else cx_jit_step(j, c);
            pc = c->pc;
            now = c->cycles;
            until = c->stop || (c->msr & (CX_MSR_IR | CX_MSR_DR)) != msr ? 0 : c->sched.next;
        }
        jumped = pc != from + 4;
        if (k == 16 || k == 19) cx_jit_t2_learn(from, op, pc);
    }
    c->pc = pc;
    c->cycles = now;
    g_cxT2Stats.sampled += all - n;
}

/* From the beginning of trace r on, one by one: which of its loads wait for the memory, and where the game goes, also when that is not the way of the trace any longer. As far as t2_trace()
   would go at most */
static void watch_run(CxJit *j, CxGekko *c, const T2Rec *r, u8 *wait, WatchPath *path)
{
    enum { AT_LOAD = 1, AT_STORE = 2, AT_OTHER = 4 };
    static const u8 s_at[64] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4,
                                 1, 4, 1, 4, 2, 2, 2, 0, 1, 4, 1, 4, 2, 0, 4, 0, 1, 4, 1, 4, 2, 0, 2, 0, 4, 4, 0, 0, 0, 0, 0, 0 };
    const u8 *const ram = (const u8 *)j->sys->bus.ram;
    const u32 *const way = r->acc + 2 * r->nAcc;
    const u32 msr = c->msr & (CX_MSR_IR | CX_MSR_DR), most = (u32)g_cxT2Most;
    u32 at = 0, run = 0, end = r->nRun > 1 ? way[2] : r->nInsn, want = r->pc; /* on its way: the instruction, the stretch it is in, where that ends; its address */
    u32 off = 0, skip = 0, len, last = 0, lastOp = 0, ret[8], nRet = 0, pc = c->pc, sure = 0; /* off its way: up to there it is code that the recompiler has looked at */
    u64 now = c->cycles, until = c->sched.next;
    if (!(msr & CX_MSR_DR) || c->stop) return;
#if defined(__PPU__)
    load_time(r); /* the first time its own code has to come */
#endif
    for (len = 0; len < most && now < until; len++)
    {
        const u32 before = lastOp;
        u32 op, k, ea = 0, next = 0;
        int plain = 1;
        if (pc >> 28 != 8 || (pc & 0x3FFFFFFFu) >= CX_RAM_SIZE) break;
        op = cx_load_be32(ram + (pc & 0x3FFFFFFFu));
        if (before && path_went(path, before, last, pc, ret, &nRet)) break;
        last = pc;
        k = op >> 26;
        lastOp = k == 16 || k == 18 || k == 19 ? op : 0;
        if (at == r->nInsn) break;
        if (skip) /* the trace has done both sides at once, but in its list there is only one of them */
        {
            u32 i = at;
            while (i < at + BOTH_MOST + 2 && i < r->nInsn && way_pc(r, way, i) != pc) i++;
            if (i < at + BOTH_MOST + 2 && i < r->nInsn)
            {
                skip = 0;
                at = i;
                want = pc;
                while (run + 1 < r->nRun && way[2 * run + 2] <= at) run++;
                end = run + 1 < r->nRun ? way[2 * run + 2] : r->nInsn;
            }
            else if (!--skip) off = 1;
        }
        else if (!off && pc != want) off = 1;
        if (off | skip)
        {
            if (off && (path->n == WAY_MOST || (before && len >= (u32)g_cxT2Other && cx_jit_t2_known(pc)))) break;
            if (before)
            {
                const CxJitBlock *b = cx_jit_t2_find(j, pc);
                if (off && (b ? b->special || b->idle : cx_jit_special_at(j, pc))) break; /* C does this one, or the game waits */
                sure = b && !b->special && !b->idle ? pc + 4 * b->firstInsns : 0;
            }
            plain = pc < sure || !(op & 1) || (k != 16 && k != 18 && k != 19); /* a call in code that the recompiler has not seen yet: see interp_step() */
        }
        if (s_at[k])
        {
            if (s_at[k] == AT_OTHER) ea = load_ea(c, op);
            else
            {
                const u32 a = op >> 16 & 31;
                ea = (a ? c->gpr[a] : 0) + (u32)(s32)(s16)op;
                if (ea >> 30 != 2 || !cx_bus_ram_range(ea & 0x3FFFFFFFu, 8)) ea = 0;
            }
            if (ea && s_at[k] != AT_STORE)
            {
#if defined(__PPU__)
                int slow = load_time((const void *)(uintptr_t)(ea & 0x3FFFFFFFu | 0x80000000u)) >= WATCH_SLOW;
#elif defined(CX_PC_RUN)
                int slow = g_cxTapeSlow && g_cxTapeSlow(ea & 0x3FFFFFFFu | 0x80000000u);
#else
                int slow = 0;
#endif
                if (j->tapeTry & 8) slow = !((r->pc >> 2 ^ len) & 3); /* only to test the rest */
                s_learn.loads++;
                s_learn.slow += (u32)slow;
                path->slow[len / 32] |= (u32)slow << (len & 31);
                if (!(off | skip)) wait[at] = (u8)(wait[at] + slow);
            }
        }
        if (op && plain && (next = watch_quick(&j->sys->bus, c, pc, op, ea)) != 0)
        {
            now++;
            pc = next;
        }
        else
        {
            c->pc = pc;
            c->cycles = now;
            if (op && ((off | skip) == 0 || pc < sure || k >= 32 || k == 4)) watch_step(j, c, op);
            else cx_jit_step(j, c);
            pc = c->pc;
            now = c->cycles;
            until = c->stop || (c->msr & (CX_MSR_IR | CX_MSR_DR)) != msr ? 0 : c->sched.next;
        }
        if (!(off | skip))
        {
            if (lastOp && way_branch(op) && path->n < WAY_MOST && r->dirs >> 2 * path->n > 3 && (r->dirs >> 2 * path->n & 3) == WAY_BOTH) skip = BOTH_MOST + 2;
            want += 4;
            if (++at == end && at < r->nInsn)
            {
                run++;
                want = way[2 * run + 1];
                end = run + 1 < r->nRun ? way[2 * run + 2] : r->nInsn;
            }
            else if (at == r->nInsn && !lastOp) break;
        }
    }
    c->pc = pc;
    c->cycles = now;
}

/* The game is in front of trace b, and its hook has brought it here. 0: not now, 1: it is some instructions farther on */
int cx_jit_tape_hit(CxJit *j, const CxJitBlock *b)
{
    Learn *l = &s_learn;
    const T2Rec *r = &s_rec[b->t2Rec];
    WatchPath *path;
    Hook *h;
    u64 t0;
    u32 k;
    if (!r->hook || !(h = &l->hook[r->hook - 1])->gap) return 0;
    k = (u32)(h - l->hook);
    *hook_left(j, k) = hook_dice(2 * h->gap);
    if (l->used >= 2 * l->quota || h->runs >= WATCH_RUNS) return 0;
    t0 = t2_clock();
    l->used++;
    l->runs++;
    path = &l->path[k][h->runs++];
    memset(path, 0, sizeof(*path));
    path->dirs = 1;
    h->since = l->field;
    l->insns -= (u32)j->sys->cpu.cycles;
    watch_run(j, &j->sys->cpu, r, l->wait[k], path);
    l->insns += (u32)j->sys->cpu.cycles;
    if (b->t2 && r->hook == k + 1) /* or the trace is gone by now */
    {
        const int enough = watch_enough(l->wait[k], h->runs, r->nInsn);
        if (enough || (h->runs >= WATCH_NONE && h->runs % 4 == 0))
        {
            u64 ways = 1;
            u32 goals[GOALS], known = 0;
            u8 wait[T2_INSN];
            const int turn = !(g_cxT2Ways & 2) && watch_way(j, r, l->path[k], h->runs, &ways, goals, wait, &known);
            if (turn ? known < T2_INSN || watch_enough(wait, h->runs, T2_INSN) : enough) watch_told(j, h, turn, ways, goals, turn ? wait : l->wait[k], known);
        }
    }
    l->tRun += t2_clock() - t0;
    return 1;
}

/* ---- traces are made anew ---- */

static int tape_again(const CxJit *j, const T2Rec *r)
{
    if (s_tapeWant == TAPE_ANY || !rec_lives(r)) return 0;
    if (r->turn) return 1;
    if (s_tapeWant == TAPE_TURN) return 0;
    if ((r->told & 2 || r->tape != TAPE_NONE) && r->tape != s_tapeWant) return 1;
    return s_tapeWant != TAPE_LOG && (u32)(r - s_rec) < s_tapeAll && s_turnOk && s_turn[r->head - j->blocks];
}

/* Is this one to be made anew, although it is there? */
int cx_jit_tape_again(const CxJit *j, const CxJitBlock *b) { return b->t2 && tape_again(j, &s_rec[b->t2Rec]); }

/* In the order in which they run, as a plan like that of cx_jit_t2_plan() */
static u32 tape_plan(const CxJit *j, int want)
{
    u32 k, n = 0;
    s_tapeWant = want;
    s_planN = s_planAt = 0;
    for (k = rec_next(0); k < s_nRec && !n; k = rec_next(k + 1)) n = (u32)tape_again(j, &s_rec[k]);
    if (!n) return 0;
    heads_order(j);
    for (k = rec_next(0); k < s_nRec; k = rec_next(k + 1))
    {
        const u32 *p;
        if (tape_again(j, &s_rec[k]) && (p = head_at(s_rec[k].pc, 0)) != NULL && s_planN < 1u << HEAD_BITS) s_plan[s_planN++] = (u16)(p - s_head);
    }
    qsort(s_plan, s_planN, sizeof(*s_plan), plan_order);
    if (want != TAPE_LOG) /* those that look come first: from then on the tape helps */
        for (k = n = 0; k < s_planN; k++)
            if (tape_known(tape_spot(s_head[s_plan[k]], CX_JIT_TAPE_LOOK)))
            {
                const u16 was = s_plan[n];
                s_plan[n++] = s_plan[k];
                s_plan[k] = was;
            }
    s_planTape = 1;
    if (s_tapeAll) CX_INFO("[tape] %u traces are made anew in the order of the game", s_planN);
    return s_planN;
}

/* Each trace that is made anew needs a new record, and its old code stays where it is until the recompiler starts over. all: it is chosen anew who looks,
   for that all that write on the tape are made twice; otherwise only the new ones are made. 2: and all others that run all the time once */
static int tape_room(const CxJit *j, int all)
{
    const u32 fill = cx_jit_fill(j);
    u32 k, n = 0;
    for (k = rec_next(0); k < s_nRec; k = rec_next(k + 1))
        if (rec_lives(&s_rec[k]))
        {
            const int tape = s_rec[k].told & 2 || s_rec[k].tape != TAPE_NONE;
            n += all ? tape ? 2 : all > 1 && s_turnOk && s_turn[s_rec[k].head - j->blocks] : s_rec[k].turn || (s_rec[k].told & 2 && s_rec[k].tape == TAPE_NONE);
        }
    if (s_nRec + n + 1024 < T2_RECS && s_nRef - s_refsFree < T2_REFS / 4 * 3 && fill + n / TAPE_PART < TAPE_FILL) return 1;
    CX_INFO("[tape] no room for %u traces: %u of %u, %u of %u places in the lists, the code memory is %u %% full", n, s_nRec, (u32)T2_RECS, s_nRef - s_refsFree, (u32)T2_REFS, fill);
    return 0;
}

static int tape_looks(void)
{
    u32 k, n = 0;
    for (k = 0; k < TAPE_HASH; k++) n += s_tape.known[k] && (s_tape.known[k] & 511) == CX_JIT_TAPE_LOOK;
    return n != 0;
}

/* 1: nobody looks yet, or a good part of the traces with loads that wait is new. Then it is chosen anew who looks */
static int tape_poor(const Learn *l)
{
    u32 k, n = 0;
    for (k = rec_next(0); k < s_nRec; k = rec_next(k + 1)) n += rec_lives(&s_rec[k]) && s_rec[k].told & 2;
    return !tape_looks() || (l->fresh >= LEARN_NEW && 4 * l->fresh >= n);
}

/* So many of the plan now, or when the field is over and there is time for them */
static void tape_some(CxJit *j, u32 most)
{
    if (j->t2Later) j->t2Soon = most;
    else j->t2Ahead = most;
}

/* 1: still at it */
static int tape_make(CxJit *j, Learn *l, int want, u32 most)
{
    j->tapeLog = want == TAPE_LOG;
    if (!l->planned || !s_planTape) /* or somebody else has made a plan meanwhile */
    {
        if (!step_may(j, STEP_PLAN)) return 1;
        l->planned = l->tries++ < 4 && tape_plan(j, want);
        step_did(STEP_PLAN);
        if (l->planned)
        {
            tape_some(j, most);
            return 1;
        }
    }
    else if (cx_jit_t2_left())
    {
        tape_some(j, most);
        return 1;
    }
    else
    {
        l->planned = 0; /* is there anything left? */
        return 1;
    }
    l->planned = 0;
    l->tries = 0;
    s_tapeWant = TAPE_ANY;
    s_tapeAll = 0;
    return 0;
}

/* ---- what is written in some fields ---- */

static int keep_memory(Learn *l)
{
    if (!s_pick.word) s_pick.word = (u32 *)malloc(KEEP_WORDS * sizeof(u32));
    if (!l->count) l->count = (u16 *)calloc(T2_RECS, sizeof(u16));
    if (s_pick.word && l->count) return 1;
    pick_free();
    return 0;
}

static u32 tape_pos(const CxJit *j) { return (j->tapeAt - (u32)(uintptr_t)s_tape.ring) & (TAPE_RING - 1); }

/* 1: that was all */
static int keep_more(CxJit *j, Learn *l)
{
    const u32 to = tape_pos(j);
    const u8 *ring = (const u8 *)s_tape.ring - CX_JIT_TAPE_BIAS;
    u32 n = min2(((to - l->from) & (TAPE_RING - 1)) / 4, KEEP_WORDS - l->kept);
    if (!l->step++) n = 0;
    while (n)
    {
        const u32 m = min2(n, (TAPE_RING - l->from) / 4);
        memcpy(s_pick.word + l->kept, ring + l->from, 4 * m);
        l->from = (l->from + 4 * m) & (TAPE_RING - 1);
        l->kept += m;
        n -= m;
    }
    l->from = to;
    return l->step > KEEP_FIELDS || l->kept == KEEP_WORDS;
}

/* How often each trace ran; then its runs, and the words without the numbers. 1: still at it, -1: that does not work */
static int sort_more(CxJit *j, Learn *l)
{
    Pick *p = &s_pick;
    const u32 end = min2(l->at2 + SORT_WORDS, l->kept);
    u32 k, n = 0, all = 0;
    (void)j;
    switch (l->step)
    {
    case 0:
        for (; l->at2 < end; l->at2++)
            if (p->word[l->at2] < T2_RECS && l->count[p->word[l->at2]] < 0xFFFF) l->count[p->word[l->at2]]++;
        if (end < l->kept) return 1;
        for (k = s_nRec; k < T2_RECS; k++) l->count[k] = 0; /* what was on the tape before the last flush */
        for (k = 0; k < s_nRec; k++)
        {
            if (l->count[k] > PICK_RUNS * KEEP_FIELDS) l->count[k] = 0;
            if (l->count[k]) n++, all += l->count[k];
        }
        if (!n) return -1;
        p->who = (TapeWho *)calloc(n, sizeof(*p->who));
        p->turn = (u16 *)malloc(n * sizeof(*p->turn));
        p->run = (TapeRun *)malloc(all * sizeof(*p->run));
        l->hash = (u32 *)calloc((size_t)1 << PICK_HASH, sizeof(u32));
        if (!p->who || !p->turn || !p->run || !l->hash) return -1;
        for (k = 0; k < s_nRec; k++)
            if (l->count[k])
            {
                p->who[p->nWho].head = s_rec[k].pc;
                l->count[k] = (u16)++p->nWho;
            }
        p->nWord = p->nRun = 0;
        p->ring = TAPE_RING / 4;
        l->who = l->at2 = 0;
        l->begins = 0;
        l->step++;
        return 1;
    case 1:
        for (; l->at2 < end; l->at2++)
        {
            const u32 v = p->word[l->at2];
            if (v < T2_RECS)
            {
                l->who = l->count[v];
                l->begins = 1;
                continue;
            }
            if (l->begins && l->who)
            {
                TapeRun *r = &p->run[p->nRun++];
                TapeWho *w = &p->who[l->who - 1];
                r->at = p->nWord;
                r->who = (u16)(l->who - 1);
                r->next = 0;
                if (w->end) p->run[w->end - 1].next = p->nRun;
                else w->first = p->nRun;
                w->end = p->nRun;
                w->n++;
            }
            l->begins = 0;
            p->word[p->nWord++] = v;
        }
        if (end < l->kept) return 1;
        l->at2 = 0;
        l->step++;
        return 1;
    default:
        k = min2(l->at2 + SORT_RUNS, p->nRun);
        pick_link(p, l->hash, l->at2, k);
        l->at2 = k;
        if (k < p->nRun) return 1;
        pick_start(p);
        return 0;
    }
}

/* All marks are written down anew: without those that are not to be there any longer */
static void tape_filter(int all)
{
    const Pick *p = &s_pick;
    u32 *list = (u32 *)malloc(sizeof(s_tape.known)), k, n = 0;
    const u32 *at;
    if (!list) return;
    for (k = 0; k < p->nWho; k++)
        if (p->who[k].n && (at = head_at(p->who[k].head, 0)) != NULL) s_told[at - s_head] |= 2;
    for (k = 0; k < TAPE_HASH; k++)
    {
        const u32 spot = s_tape.known[k];
        if (!spot || all) continue;
        if ((spot & 511) == CX_JIT_TAPE_LOOK && (at = head_at(spot_head(spot), 0)) != NULL && s_told[at - s_head] & 2) continue;
        list[n++] = spot;
    }
    cx_jit_tape_mark(0, 0);
    for (k = 0; k < n; k++) cx_jit_tape_mark(spot_head(list[k]), list[k] & 511);
    for (k = 0; k < 1u << HEAD_BITS; k++) s_told[k] &= 1;
    free(list);
}

/* Who looks from now on. 0: it is not worth it here, nobody writes on the tape any more */
static int pick_done(CxJit *j)
{
    Pick *p = &s_pick;
    const u32 share = p->after ? 100 * p->found / p->after : 0;
    u32 k, n = 0;
    (void)j;
    tape_filter(share < PICK_GOOD);
    if (share >= PICK_GOOD)
        for (k = 0; k < p->nWho; k++)
            if (p->who[k].on) n += (u32)cx_jit_tape_mark(p->who[k].head, CX_JIT_TAPE_LOOK);
    CX_INFO("[tape] %u words of %u runs, %u of %u traces look: %u %% of the words are found (%u compared)", p->nWord, p->nRun, n, p->nTurn, share, p->work);
    s_learned = 1;
    return share >= PICK_GOOD;
}

/* ---- once a field ---- */

/* calm: the game does what it is going to do for a while, and has some work with it; -1: that is not certain yet, and it is only watched. spare: us that are left over in a field; a million: it does not matter how long a field takes, only
   for tests. Gives back what it is at; LEARN_DONE is the last */
int cx_jit_tape_learn(CxJit *j, int calm, u32 spare)
{
    Learn *l = &s_learn;
    const int hurry = spare >= 1000000;
    const u32 most = hurry || j->t2Later ? 400 : (l->times > 1 ? 1 : 3) + min2(spare / 600, 10u); /* traces in a field, up to 0.45 ms each; the first time it is worth it even if there is no time left */
    u32 k, hooks = 0;
    int soon, more;
    const u64 t0 = t2_clock();
    if (!s_t2 || !j->tape || j->path != 5 || !j->tapeLearn || j->vmMode || !j->rtTapeHook) return LEARN_OFF;
    l->fields++;
    l->left = hurry ? spare : (7 * l->left + spare) / 8;
    k = (spare + l->before) / 2;
    l->before = spare;
    l->least = k <= l->least ? k : l->least + (k - l->least) / 64 + 1;
    l->used = l->quota = 0;
    if (l->phase > LEARN_OFF && l->phase < LEARN_DONE) refs_sweep(SWEEP_PAGES);
    if (!calm) l->still++;
    else
    {
        if (l->still >= WATCH_SCENE && !TUNE(7, 0))
        {
            l->round = l->wides = 0;
            if (l->wide) l->nTodo = l->atTodo = l->wide = 0; /* those that are seen running now come first */
            l->rest = WATCH_REST;
        }
        l->still = 0;
    }
    switch (l->phase)
    {
    case LEARN_OFF:
        if (!calm) break;
        l->round = l->told = l->runs = l->insns = l->loads = l->slow = l->turned = l->turns = l->lost = 0;
        l->tRun = 0;
        l->phase = LEARN_WATCH;
        bias_age();
        /* fall through */
    case LEARN_WATCH:
        if (!calm || !hook_memory(j)) break;
#if defined(CX_PC_RUN)
        if (TUNE(5, 0)) /* a trial: the marks come from a file */
        {
            l->want = TAPE_GOES;
            l->phase = LEARN_NUMBERS;
            break;
        }
#endif
        l->field++;
        l->poor = l->wide && l->least <= WATCH_FREE ? l->poor + 1 : 0;
        k = min2((l->wide ? WATCH_LITTLE : TUNE(8, WATCH_US)) + (l->least > WATCH_FREE ? (l->least - WATCH_FREE) / 2 : 0), (u32)WATCH_LONG);
        l->quota = hurry ? 1 << 20 : max2(1u, min2((u32)WATCH_MOST, 80 * k / (l->runs > 200 && l->tRun ? (u32)(l->tRun / l->runs) : 80 * WATCH_COST))); /* a run can take longer than WATCH_LITTLE */
        l->each = hurry ? 16 : TUNE(0, WATCH_FIELD);
#if defined(CX_PC_RUN) || defined(CX_TAPE_TUNE)
        if (g_cxTapeMost) l->quota = g_cxTapeMost;
#endif
        if (l->wide && (l->left < WIDE_SPARE / 4 || l->poor > WIDE_POOR)) /* no time for that any longer */
        {
            l->atTodo = l->nTodo;
            for (k = 0; k < HOOKS; k++)
                if (l->hook[k].rec) hook_off(j, &l->hook[k]);
        }
        hooks = hooks_field(j);
        if (l->fields % 300 == 0) CX_INFO("[tape] %u fields: %u runs %u us, %u insns; fields %u us; %u known, %u in hooks, %u of %u left", l->fields, l->runs, (u32)(l->tRun / 80), l->insns, (u32)(l->tField / 80), l->told, hooks, l->nTodo - l->atTodo, l->nTodo);
        if (hooks > WATCH_LATE || l->atTodo < l->nTodo) break;
        if (l->turning)
        {
            if (tape_make(j, l, TAPE_TURN, most)) break;
            l->turning = l->turned = 0;
        }
        if (!step_may(j, STEP_ROUND)) break;
        l->early |= calm < 0;
        soon = calm > 0 && !l->times && l->fresh >= LEARN_NEW && tape_poor(l); /* the first time what is known by then is put to use at once, the others come later */
        l->turning = l->turned && !soon && tape_room(j, 0);
        l->turned = 0;
        if (l->turning)
        {
            step_did(STEP_ROUND);
            break;
        }
        k = l->told;
        if (!soon && l->round < WATCH_ROUNDS && (!l->round || (calm > 0 && l->early) || k - l->toldRound >= (l->round < WATCH_FIRST ? (u32)WATCH_FEW : max2(WATCH_FEW, k / WATCH_PART))))
        {
            l->early = calm < 0;
            l->toldRound = k;
            watch_list(l, 0);
            l->wide = 0;
            l->round++;
            CX_INFO("[tape] round %u: %u traces to watch; %u are known, %u of them with loads that wait, %u times one goes another way, after %u runs (%u for nothing, %u us) in %u fields", l->round, l->nTodo, l->told, l->fresh, l->turns, l->runs, l->lost, (u32)(l->tRun / 80), l->fields);
            if (l->nTodo)
            {
                step_did(STEP_ROUND);
                break;
            }
        }
        if (!soon && calm > 0 && l->wides < (l->turns ? WIDE_ROUNDS : 1) && l->left >= TUNE(9, WIDE_SPARE) && (hurry || l->least > WATCH_FREE) && tape_looks())
        {
            watch_list(l, 1);
            l->wide = 1;
            l->poor = 0;
            l->wides++;
            CX_INFO("[tape] %u us are left over: %u more traces to watch; %u are known, %u of them with loads that wait, after %u runs in %u fields", l->left, l->nTodo, l->told, l->fresh, l->runs, l->fields);
            if (l->nTodo)
            {
                step_did(STEP_ROUND);
                break;
            }
        }
        if (calm < 0) /* it goes on once the game does what it will go on doing */
        {
            step_did(STEP_ROUND);
            break;
        }
        l->wide = 0;
        l->early = 0;
        for (k = 0; k < HOOKS; k++)
            if (l->hook[k].rec) hook_off(j, &l->hook[k]);
        l->quota = 0;
        if (l->runs) CX_INFO("[tape] %u runs of traces watched, %u of %u loads waited; %u traces more are known, %u of them write on the tape", l->runs, l->slow, l->loads, l->told, l->fresh);
        l->found = l->told;
        l->round = l->told = l->runs = l->insns = l->loads = l->slow = l->tries = l->turns = l->lost = 0;
        l->tRun = 0;
        l->want = TAPE_GOES;
        l->all = !l->times && l->fresh >= LEARN_NEW && s_turnOk && ask_fit(0) < TUNE(6, ALL_FIT) && tape_room(j, 2) ? s_nRec : 0;
        l->phase = !l->fresh ? LEARN_DONE : l->times < LEARN_TIMES && tape_poor(l) && tape_room(j, 1) ? LEARN_NUMBERS : tape_looks() && tape_room(j, 0) ? LEARN_LAST : LEARN_DONE;
        step_did(STEP_ROUND);
        break;
    case LEARN_NUMBERS:
        if (calm <= 0) break;
        if (!keep_memory(l)) /* then nobody can choose who looks: only what is new is made */
        {
            CX_INFO("[tape] no memory");
            l->phase = LEARN_LAST;
            break;
        }
        if (tape_make(j, l, TAPE_LOG, most)) break;
        l->fresh = l->kept = l->step = 0;
        l->times++;
        l->phase = LEARN_KEEP;
        if (s_tape.ring) break;
        pick_free();
        l->phase = LEARN_LAST;
        break;
    case LEARN_KEEP:
        if (calm <= 0) l->kept = l->step = 0; /* that would be something else */
        else if (keep_more(j, l))
        {
            l->step = l->at2 = 0;
            j->tapeLog = 0;
            l->phase = LEARN_SORT;
        }
        break;
    case LEARN_SORT:
        do more = sort_more(j, l); while (more == 1 && cx_jit_t2_left_us(j) > STEP_SMALL);
        switch (more)
        {
        case 0: l->phase = LEARN_PICK; break;
        case 1: break;
        default:
            CX_INFO("[tape] nothing to choose from in %u words", l->kept);
            pick_free();
            l->phase = LEARN_LAST;
        }
        break;
    case LEARN_PICK:
        do more = pick_more(&s_pick, PICK_WORDS); while (more && cx_jit_t2_left_us(j) > STEP_SMALL);
        if (more) break;
        l->want = pick_done(j) ? TAPE_GOES : TAPE_NONE;
        pick_free();
        l->phase = LEARN_LAST;
        break;
    case LEARN_LAST:
        if (calm <= 0) break;
        s_tapeAll = l->all;
        if (tape_make(j, l, l->want, most)) break;
        l->all = 0;
        CX_INFO("[tape] ready: %u traces were made with %u words; %u of %u traces, %u of %u places in the lists, %u times no room", g_cxT2Stats.taped, g_cxT2Stats.tapeWords, s_nRec, (u32)T2_RECS, s_nRef, (u32)T2_REFS, g_cxT2Stats.full);
        l->fresh = l->tell = 0;
        l->ready++;
        l->rest = l->found >= LEARN_NEW ? WATCH_REST - WATCH_ON : 0;
        j->tapeFar = j->tapeNear = j->tapeNew = 0;
        l->phase = LEARN_DONE;
        break;
    default:
        if (s_tape.ring && ++l->tell == LEARN_TELL)
        {
            CX_INFO("[tape] a field: from another place %u, a little farther on or back %u, not known %u", j->tapeFar / LEARN_TELL, j->tapeNear / LEARN_TELL, j->tapeNew / LEARN_TELL);
            j->tapeFar = j->tapeNear = j->tapeNew = l->tell = 0;
        }
        if (calm && ++l->rest >= WATCH_REST)
        {
            l->rest = 0;
            l->phase = LEARN_WATCH;
        }
        break;
    }
    l->tField += t2_clock() - t0;
    return (int)l->phase;
}

/* so often it has been ready since the game was started */
u32 cx_jit_tape_times(void) { return s_learn.phase == LEARN_DONE ? s_learn.ready : 0; }

/* the marks one after the other: at begins with 0. 0: that was all */
int cx_jit_tape_list(u32 *at, u32 *head, u32 *insn)
{
    while (*at < TAPE_HASH)
    {
        const u32 spot = s_tape.known[(*at)++];
        if (!spot) continue;
        *head = spot_head(spot);
        *insn = spot & 511;
        return 1;
    }
    return 0;
}

/* Behind all the rest in the file, which may just as well end before it */
static int tape_file(int (*io)(void *user, void *p, u32 bytes), void *user, int in)
{
    u32 mark[4] = { 0x48435450u, 1, 0, 1 }, was[4], *list = (u32 *)malloc(4 * (TAPE_HASH / 2)), k, sum = 1;
    int bad;
    if (!list) return -1;
    if (!in)
    {
        for (k = 0; k < TAPE_HASH; k++)
            if (s_tape.known[k]) list[mark[2]++] = s_tape.known[k];
        for (k = 0; k < mark[2]; k++) sum = (sum ^ list[k]) * 0x01000193u + (sum >> 15);
        for (k = 0; k < sizeof(s_told); k++) sum = (sum ^ s_told[k]) * 0x01000193u + (sum >> 15);
        mark[3] = sum;
        bad = io(user, mark, sizeof(mark)) || (mark[2] && io(user, list, 4 * mark[2])) || io(user, s_told, sizeof(s_told));
    }
    else if (io(user, was, sizeof(was)) || was[0] != mark[0]) bad = 1; /* it is from before there was a tape */
    else
    {
        bad = was[1] != mark[1] || was[2] > TAPE_HASH / 2 || (was[2] && io(user, list, 4 * was[2])) || io(user, s_told, sizeof(s_told));
        for (k = 0; !bad && k < was[2]; k++) sum = (sum ^ list[k]) * 0x01000193u + (sum >> 15);
        for (k = 0; !bad && k < sizeof(s_told); k++) sum = (sum ^ s_told[k]) * 0x01000193u + (sum >> 15);
        cx_jit_tape_mark(0, 0);
        if (bad || sum != was[3]) memset(s_told, 0, sizeof(s_told));
        else
            for (k = 0; k < was[2]; k++)
                if (head_at(spot_head(list[k]), 0)) cx_jit_tape_mark(spot_head(list[k]), list[k] & 511); /* traces that nobody knows any longer take their marks with them */
    }
    free(list);
    return bad;
}

#endif
