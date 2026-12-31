// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Added for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_JIT_T2_H
#define CX_JIT_T2_H

#include "cx_jit_internal.h"

#if CX_JIT_WIDE

/* The second stage of the recompiler, see cx_jit_t2.cpp */
extern int g_cxT2Wild; /* only for measurements */
extern int g_cxT2;       /* 1: on. Only while the game runs in the usual map of the memory. 2: makes the traces but does not use them, for comparisons */
extern int g_cxT2Again;  /* 1: a trace that had to go because of an access to the hardware is made again */
extern int g_cxT2Dead;   /* leave out what nobody asks for behind an exit: 1 registers in memory, + 2 the pinned ones, + 4 nonsense in them, for tests, + 8 what a function need not keep at its return, + 16 at its call: not safe, for measurements */
extern int g_cxT2Look;   /* so many instructions are looked at for that */
extern int g_cxT2Every;  /* cycles between two looks at where the game is, at first */
extern int g_cxT2Hits;   /* so often the game has to be found in front of a block */
extern int g_cxT2Sample; /* instructions that are looked at one by one each time */
extern int g_cxT2Most;   /* instructions of a trace */
extern int g_cxT2Other; /* a trace of so many instructions ends where another one starts */
extern int g_cxT2Loop;  /* and with so many where it has started itself */
extern int g_cxT2Sure;  /* it ends when the game is only once in so many times there */
extern int g_cxT2Gap;    /* cycles between two compilations */
extern int g_cxT2Apart;  /* 1: the ways out of traces lie apart from the traces */
extern int g_cxT2Often;  /* a way out that is taken in more than one of so many runs stays with the trace all the same */
extern int g_cxT2Ic;     /* so many targets of a jump to an address in a register are remembered where it is */
extern int g_cxT2Past;   /* 1: from one trace into another behind its guards, when the first has made sure of the same */
extern int g_cxT2Both;   /* a branch over a few sums: both ways are calculated if the rarer one is taken at least once in so many times. 0: never */
extern int g_cxT2Max;    /* traces altogether, for the search for errors; 0: any number */
extern int g_cxT2Window, g_cxT2Group; /* order: how far ahead, cycles for two instructions */

enum { T2_HITS_NEVER = 255 };

struct CxJitT2Stats
{
    u32 traces, dropped, faults, slow, wild, failed, shortOnes, tries, full, ahead, past, blocks; /* blocks: of the first stage, made ahead of time */
    u32 insns, mainWords, nearWords, stubWords, entryWords, exits, nodes, reloads, spills, moves, remakes;
    u32 ends[16], why[16];
    u64 sampled, ticks;
    u32 taped, tapeWords;                   /* traces that write on the tape, words of theirs */
    u32 looks[6];                           /* new, elsewhere by now, has a trace, never, special, other */
    u32 lastEnd, lastOp, lastPc, lastInsns; /* the last attempt */
    u32 both;                               /* branches where both ways are calculated */
    u32 lazy, eager; /* accesses of the first stage whose slow path is not made yet, and the others that were thought to be to memory */
    u32 bPlaces, bTogether; /* places for blocks and what lies apart from them; blocks that have it behind them */
    u64 bMains, bOuts;
};
extern CxJitT2Stats g_cxT2Stats;

int cx_jit_t2_init(CxJit *j);
void cx_jit_t2_free(void);
void cx_jit_t2_note(CxJit *j); /* the code memory is about to be emptied */
void cx_jit_t2_reset(CxJit *j);
void cx_jit_t2_learn(u32 pc, u32 op, u32 next);
void cx_jit_t2_walk(CxJit *j, CxGekko *c, u32 n); /* the next n instructions one by one, for cx_jit_t2_learn() */
int cx_jit_t2_known(u32 pc);     /* did a trace begin here before the code memory was emptied? */
void cx_jit_t2_forget(u32 pc);
void cx_jit_t2_call(CxJit *j, u32 pc, u32 op); /* A call that may be made for the first time: does the code behind it keep to the convention? */
void cx_jit_t2_settle(CxJit *j); /* behind that, before the call is made, but not while code is made */
/* All that has been learned about a game goes through io, piece by piece: into a file, or with in = 1 out of one. 0: that has worked. Without having learned
   anything new since the last time nothing is written and the result is 1 */
int cx_jit_t2_memory(CxJit *j, int (*io)(void *user, void *p, u32 bytes), void *user, int in);
/* Making them ahead of time: how many there are; then one after the other, each with the registers of the CPU set for the compiler */
u32 cx_jit_t2_plan(const CxJit *j);
u32 cx_jit_t2_next(CxJit *j);
u32 cx_jit_t2_left(void);
/* The time that a field leaves over: us from now on. Until this is said it does not matter how long something takes */
void cx_jit_t2_time(CxJit *j, u32 us);
u32 cx_jit_t2_left_us(const CxJit *j);
/* With CxJit::t2Later, when the field is over: the traces that wait are made, and then some of those of the plan (t2Soon), as long as there is time; at least so many that wait. To be called between two pieces of the game */
void cx_jit_t2_spend(CxJit *j, u32 least);
void cx_jit_t2_stop(void);
/* The same for the first stage's blocks that are known from before: from the beginning; at most so many, looking at no more than so many. 0: none is left */
void cx_jit_known_plan(void);
/* Finds out in which order the pieces run in a picture: that is their order the next time the code memory is filled. start: from now on. Then once a field, always between two calls of
   cx_jit_run(). 1: still at it. cx_jit_asked(): so many pieces ran, 0: the order is not known. fit: so many of 100 lay right behind the one before */
int cx_jit_ask(CxJit *j, int start);
u32 cx_jit_asked(u32 *fit);
/* Finds landmarks in the way that the game goes again and again, and what it needs between two of them; from then on that is fetched ahead of time, see CxJit::path. Once a field like
   cx_jit_ask(). round: fields until the game is at the same place again. 0: not at work */
int cx_jit_path(CxJit *j, int start, u32 round);
/* Which loads write on the tape and which traces look at it is found out while the game runs, see the end of cx_jit_t2.cpp: once a field, between two calls of cx_jit_run(). calm: the game does what it is
   going to do for a while, and it has some work with it. spare: us that are left over in a field. Gives back what it is at */
int cx_jit_tape_learn(CxJit *j, int calm, u32 spare);
u32 cx_jit_tape_times(void); /* so often everything has been made anew for that: the order in the code memory is no longer what it was */
int cx_jit_tape_list(u32 *at, u32 *head, u32 *insn); /* what is known, one after the other: at begins with 0. 0: that was all */
int cx_jit_tape_hit(CxJit *j, const CxJitBlock *b); /* the game has come to a trace that is watched. 0: not now, 1: some instructions of it are done */
void cx_jit_step(CxJit *j, CxGekko *c); /* one instruction by the interpreter, with all that belongs to it */
int cx_jit_tape_again(const CxJit *j, const CxJitBlock *b); /* its trace is to be made anew */
int cx_jit_tape_first(CxJit *j, u32 pc); /* the same for a load of the first stage, marked as instruction CX_JIT_TAPE_FIRST of its own place */
enum { CX_JIT_TAPE_BIAS = 256, CX_JIT_TAPE_FIRST = 255, CX_JIT_TAPE_LOOK = 509 /* mark: this trace looks whether the tape is in the right place */, CX_JIT_TAPE_BITS = 13 }; /* tapeAt is so many bytes behind the words that are read next */
int cx_jit_tape_mark(u32 head, u32 insn); /* this instruction of the trace that begins there is a load that often comes from memory. 0: there is no room for it */
void cx_jit_path_see(CxJit *j);
u32 cx_jit_t2_gqrs(const CxJit *j);
int cx_jit_known_make(CxJit *j, u32 most, u32 looks);
/* Which of a block's ways out the game takes. Two thirds of what the first stage makes behind the last of them is never run, but lies between what is and has to come
   from memory with it. So the block ends there the next time it is made */
extern int g_cxT2Cut;
extern int g_cxT2Out;  /* what hardly ever runs of a block lies apart from it */
extern int g_cxT2Ways; /* ways out the game has never taken are among that */
extern int g_cxT2Hint; /* a way out that is taken less than once in so many times tells the processor so, 0: none does */
extern int g_cxT2Line; /* so many words may be left empty to have a trace in fewer lines of the cache */
extern int g_cxT2Then; /* the instructions one by one come when a place is about to get its trace, not when it is found for the first time */
extern int g_cxT2Much; /* so many of 65536 looks with something new, or more: as often as possible. Down to a part of it (g_cxT2Far), that much more seldom */
extern int g_cxT2Few;  /* a branch that has been seen so many times is no guess any more */
extern int g_cxT2Far; /* how much more seldom the game is stopped to see where it is when there is nothing new any more */
void cx_jit_use_new(CxJit *j, const CxJitBlock *b, u32 open, u32 cut, u32 ways); /* a block was made. open: up to there it can be left without cx_jit_use_note(). cut, ways: what cx_jit_known_cut() had said */
void cx_jit_use_note(CxJit *j, const CxJitBlock *b, u32 word);         /* a way out was taken for the first time. word: number 4 of its link data */
u32 cx_jit_known_cut(u32 pc, u32 *ways); /* ways: a bit for each way out the game has taken, 255: nothing is known */
int cx_jit_t2_compile(CxJit *j, CxJitBlock *b); /* 0: nothing came of it; -1: not enough is known of the way yet */
void cx_jit_t2_drop(CxJit *j, CxJitBlock *b);
void cx_jit_t2_seen(const CxJitBlock *b); /* a look at the game has found its trace running */
void cx_jit_t2_written(CxJit *j, u32 phys, u32 len);
int cx_jit_t2_fault(CxJit *j, uintptr_t pc, uintptr_t *resume);
void cx_jit_t2_slow(CxJit *j);
void cx_jit_t2_print(u32 k);
u32 cx_jit_t2_list(u32 k, u32 *pc, u32 *insns, u32 *words, const u32 **code);
/* its two pieces in the code memory. n: words of the first, of the second, and the word of the first where everybody comes by */
#if defined(CX_PC_RUN)
void cx_jit_t2_ends(FILE *f);
#endif
void cx_jit_t2_where(u32 k, const u32 **mains, const u32 **outs, u32 *n);

/* in cx_jit_gen.cpp: all bytes as floats */
const float *cx_jit_q_table(int withSign);

/* in cx_jit.cpp */
CxJitBlock *cx_jit_t2_find(CxJit *j, u32 pc);
CxJitBlock *cx_jit_block_of(CxJit *j, u32 pc); /* of the first stage, if there is one; whether the game has come by yet does not matter */
void cx_jit_t2_unlink(CxJit *j, CxJitBlock *b);
void cx_jit_range_map(CxJit *j, u32 phys, u32 insns, int delta);
void cx_jit_fm_learn(CxJit *j, u32 pc);

#endif
#endif
