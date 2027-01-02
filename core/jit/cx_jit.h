// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_JIT_H
#define CX_JIT_H

#include "../common/cx_types.h"

#if defined(_XBOX)
#define CX_JIT_ABI_XBOX 1
#define CX_JIT_CAN_RUN 1
#elif defined(__powerpc64__) && defined(__BIG_ENDIAN__) && (!defined(_CALL_ELF) || _CALL_ELF == 1)
#define CX_JIT_ABI_ELFV1 1
#define CX_JIT_CAN_RUN 1
#else
#define CX_JIT_CAN_RUN 0
#endif

/* 1: the register map for a front end that gives CxSystem and CxJit in one piece (cx_jit_new_system) and all of the game's memory as one range
   of host addresses: more registers for the game's values. Set for the whole build */
#ifndef CX_JIT_WIDE
#define CX_JIT_WIDE 0
#endif
#if CX_JIT_WIDE
#define CX_JIT_GSLOTS 16 /* host registers that hold registers of the game */
#define CX_JIT_GARR 16
#else
#define CX_JIT_GSLOTS 11
#define CX_JIT_GARR 12
#endif
#define CX_JIT_FSLOTS 18
#define CX_JIT_FARR 20

#define CX_JIT_MAX_INSNS 64
#define CX_JIT_MAX_SEG 8
#define CX_JIT_CKSITES 32
#if CX_JIT_WIDE
#define CX_JIT_GATHER_MAX 8192
#define CX_JIT_GATHER_SLACK 1032 /* the limit is looked at after the last store of a piece of code only */
#else
#define CX_JIT_GATHER_MAX 4096
#define CX_JIT_GATHER_SLACK 8
#endif
#define CX_JIT_HASH_SIZE 65536
#define CX_JIT_MAX_MEM (32u * 1024u * 1024u)
#define CX_JIT_DENSE_FMSTUB 1u
#define CX_JIT_DENSE_EXITSTUB 2u
#define CX_JIT_DENSE_STWU 8u
#define CX_JIT_DENSE_SPRMOVE 16u
#define CX_JIT_DENSE_LISCLR 32u
#define CX_JIT_DENSE_ICXOR 64u
#define CX_JIT_DENSE_CARRYIN 256u
#define CX_JIT_DENSE_GUARDREC 512u
#define CX_JIT_DENSE_MCRXR 1024u
#define CX_JIT_DENSE_DEFAULT (CX_JIT_DENSE_FMSTUB | CX_JIT_DENSE_EXITSTUB | CX_JIT_DENSE_STWU | CX_JIT_DENSE_SPRMOVE | \
                              CX_JIT_DENSE_LISCLR | CX_JIT_DENSE_ICXOR | CX_JIT_DENSE_CARRYIN | CX_JIT_DENSE_MCRXR)
#define CX_JIT_RET_SIZE 16384
#define CX_JIT_STAMPS 512
#define CX_JIT_EDGE_SIZE (1u << 20)

struct CxJitRet
{
    u32 pc, gen;
    u64 host;
};

#if CX_JIT_WIDE
/* A place in the game that reads a hardware register: when it did last, what it got then and before, how often in a row the same */
struct CxJitPoll
{
    u64 Last;
    u32 Pc, Val, Val2, N, Sig, pad;
};
#endif

struct CxSystem;
struct CxJitBlock;

struct CxJitCodeDiag
{
    u64 calls[8], drops[8], bytes[8], ticks[8];
    u64 again[4], sameBy[8];
    u64 vmFlush[2], vmTicks;
    u64 pageWalk;
    int logLeft;
    u32 runSrc, runPage, runCalls, runDrops, runPc, runLr, runLen;
    u32 mask;
    u32 *tab;
};
int cx_jit_code_diag(struct CxJit *j, int logLines);
int cx_jit_revive_setup(struct CxJit *j);

struct CxJitStats
{
    u64 blocksRun  , blocksCompiled, interpSteps, invalidations, flushes;
    u64 nativeInsns, helperInsns;
    u64 helperCalls;
    u64 ioStores;
    u64 gatherBursts;
    u64 links, unlinks;
    u64 linkKind[4];
    u64 storeFwd;
    u64 followed;
    u64 polyAdds;
    u64 loopCopies, loopsClosed;
    u64 hleCalls;
    u64 retPoints;
    u64 traceFollows[3];
    u64 stepSkips;
    u64 codeStores, codeStoreInvals, ticksCodeStores;
    u64 ticksIoStores;
    u64 ioLoads;
#define CX_JIT_IOHIST 96
    u32 ioHistAddr[CX_JIT_IOHIST];
    u64 ioHistN[CX_JIT_IOHIST], ioHistTicks[CX_JIT_IOHIST];
    u64 guardFails;
    u64 revived, revivedMoved, reviveMiss, ticksRevive;
    u64 codeBytes;
    u64 ticksPass0, ticksPass1, ticksIcache, ticksAdd, compiles, ticksReset;
    u64 cpTicks[2][6];
    u64 coldBlocks, coldStubs, coldWords, coldWordsL1, coldWordsCur, coldWordsDesc, coldWordsLink;
    u64 fmFaults;
    u64 idleSkips, idleCycles;
    u64 pollSkips, pollCycles;
    u64 pollCharged, pollChargeCycles;
    u64 yieldIdleSeen;
    u64 leafJoins;
    u64 joinKnowLabels, joinKnowRetries;
    u64 flushLoops;
    u64 sqrtCalls;
    u64 div64Calls;
    u64 mutexCalls;
    u64 nativeLoopRefused;
    u64 nativeLoops, nativeLoopIters;
    u64 fifoSpecs;
    u64 drawSkips;
    u64 ndJudgeSkips;
    u64 ndJudgeCalls, ndJudgeNodes;
    u64 memcpyCalls, memcpyBytes, memcpyGuest, memcpyCode, memcpyVm;
    u64 spinHist[6];
    u64 waitLeaves;
    u64 waitSkips, waitCycles;
    u64 yieldSkips, yieldCycles;
    u64 exitIdle, exitEvent, exitOther;
    u64 idleNoSkip[3];
    u64 idleWake[16];
    u64 idleChained;
    u64 idleCallLoops;
    u64 idleCallSkips;
    u64 joins;
    u64 joinResumes;
    u64 deadWbExits;
    u64 fpCtxSteps;
    u64 chainFail[9];
    u64 diagExit[5];
    u64 chainFail2[9];
    u64 chainFailFp[2];
    u64 toChain[8];
    u64 linkPend[5];
    u64 icArmed;
    u64 ticksCompile, ticksRun, ticksHelper, ticksEvents, ticksInterp;
    u64 fmRedo;
};

enum { CX_JIT_HLE_THP = 8, CX_JIT_HLE_REVERB = 1 << 25 }; /* hleMask: the pictures of a film, the big reverb of the Wii */

struct CxJit
{
    struct CxSystem *sys;
    u64 blockEnd;
    u64 tbDiv;
    int curInvalidated;
    u32 *fastPage;
    u32 *fastReal, *fastVirt;
    u32 virtGen;
    u32 fullGen;
#if CX_JIT_WIDE
    u32 quickGen; /* the context the table of jump targets is for */
    u32 *quick;   /* sets of two targets each: address in the game, address of the code; the last one found comes first */
    void *quickMem;
#endif
    struct CxJitRet *retTab;
    int helperUsed;
    u64 stepUntil;
    int profBlocks;
    u64 profLast;
    u64 *profPrev;
    u64 profC;
    u32 profPc;
    u64 profInsn[CX_JIT_MAX_INSNS];
    struct CxJitBlock *cur;
    s8 entryHint[CX_JIT_GARR];
    int entryHintSet;
    u32 *linkSite;
    u32 *polySite;
    u64 linkRun[4];
    u64 hleRuns;
    u64 retRun[2];
    u64 chainRun[2];
    u64 icMiss;
    u64 l1StubRuns, vmStubRuns;
    int diag;
    u32 *diagSlot;
    void *volatile profBlock;
    int profStamp;
    u64 fpScratch[2];
    s32 estTab[128];
    int estNative;
    u64 callerFpr[18];
    u64 frameCopy[54];
    u32 entrySp;
    int frameCheck;
    u32 frameBad, frameChecks;
    u64 fpConst[8];
    u64 fpStoreScale[64];
    u32 slowGpr[CX_JIT_GARR];
    u64 slowFpr[CX_JIT_FSLOTS];
    u32 slowEa, slowHi, slowLo;
    int gatherFull;
    CX_ALIGN(8) u32 gatherLen;
    u32 gatherPad;
    u32 gatherLimit;
    u8 *gatherPtr;
    int gatherWin;
    int gatherStay;     /* 1: a system call (flushing a cache) does not hand over the bytes collected for the GPU so far.
                           2 (wide): nothing does that could not notice, see gpu_sees() */
    int gatherHold;     /* the last block ended with one */
    int niFlush;
    int cardOn;
    int noHpStores;
    int r1h, r1hOn;     /* wide: the stack pointer itself is used as an address */
#if CX_JIT_WIDE
    u32 r1Odd;          /* so often it was none */
    u32 *rtT2Slow;      /* the second stage: registers in memory, all registers around an access to the hardware */
    const u32 *t2Desc;
    u64 t2Back;
    u32 t2Cr;
    int t2Force;        /* sched.next was put to now to get back to C */
    u64 t2NextAt;       /* no compilation before this cycle */
    u64 t2At;           /* the next look at where the game is */
    u32 t2Every;        /* cycles between two of them */
    u32 t2New;          /* so many of 65536 found something new lately */
    int t2Tick;         /* sched.next was put to t2At */
    int t2PlanReq;      /* the known traces are to be made ahead of time: list them */
    u32 t2Ahead;        /* so many of them now */
    CX_ALIGN(8) u64 t2Spill[32], t2Gpr[32], t2Fpr[32], t2Const[4], t2Est[16];
    CX_ALIGN(8) u32 wfTmp[64]; /* floats on their way to the FIFO */
    int ioNative;       /* a register that is nothing but a number, see cx_io_plain(), is 1: read, 2: written by the code itself, 4: its address is guessed */
    int codeStream;     /* so many lines of code are fetched ahead of time where a stretch of it begins, see cx_jit_stream(). An odd number, 0: none */
    u32 streamLast[2];  /* the last stretch of the blocks and of the traces */
    u32 *rtFirst;       /* a piece that is asked when its turn is goes there, see cx_jit_ask() */
    int path;           /* what the game needs next is fetched at landmarks, see cx_jit_path(). 0: no, 1: they are only looked for, 2: only the landmarks, 3: with the lines */
    int pathGap;        /* cycles between two landmarks */
    int pathMost;       /* runs of a landmark in a round */
    int pathLife;       /* what was touched so many cycles ago is still there */
    int pathWhat;       /* 1: loads, 2: stores */
    int pathWalk;       /* now the game runs instruction by instruction */
    u32 *rtMark;        /* the landmarks go there */
    int tape;           /* loads that often come from memory write their address on a tape, and what they read a round ago is fetched so many words before it is its turn, see cx_jit_t2.cpp. 0: no */
    u32 tapeAt;         /* the place of the next word */
    int tapeLay;        /* the landmarks 1: write down where on the tape they are, 0: go there */
    u32 tapeFar, tapeLate; /* so many were somewhere else; bytes too many in front of them */
    u32 *rtTape;        /* the landmarks of the tape go there */
    int tapeTry;        /* only to measure what it costs: 1: nothing is fetched, 2: always the same line */
    int tapeBurst;      /* so many words are asked for at once where the tape has jumped to, 0: as many as the lead */
    u32 tapeDist;       /* path 5: the tape only grows, and what comes next was written so many bytes farther on in the ring a round ago, see emit_tape_key() */
    u32 tapeTab;        /* the place of the last run for each number made of a trace and an address */
    u32 tapeKey, tapeSpot; /* for rtTapeKey: that address, where in the table it is */
    u32 tapeNear, tapeNew;
    u32 *rtTapeKey;
    CX_ALIGN(8) u64 tapeKeep[8];
    int tapeLearn;      /* 1: which loads wait for the memory and which traces look is found out while the game runs, see cx_jit_tape_learn() */
    int tapeLog;        /* traces are made with their number in front of their words */
    u32 tapeHit;        /* a trace that is watched has sent the game back to C */
    u32 *rtTapeHook;    /* by way of this */
    CX_ALIGN(8) u64 askKeep[2];
    u8 streamed[CX_JIT_STAMPS + 128]; /* since the last event for these stretches, see cx_jit_stamps() */
    int lightIo;        /* the game's registers stay where they are. 1: an access to a hardware register, see cx_jit_light(), 2: a full FIFO */
    int lightDone;      /* it has done one after which the code has to be left: cx_jit_slow() only stores the registers and what was read, */
    u32 lightVal;       /* this */
    u32 *rtLight, *rtLightStore[3]; /* of 1, 2 and 4 bytes */
    u32 *rtLightFull;
    u32 *quick1;        /* looked at before quick: one target in each place, those of 512 bytes of the game's code in one line of the cache */
    int scNative;       /* 1: sc is translated, see emit_sc() */
    u32 scOff, scMapped; /* not 0: the handler at 0xC00 may be another one; its line is in codeMap */
    int decNative;      /* 1: mtdec is translated, see cx_jit_mtdec() */
    int fpOffNative;    /* 1: the first instruction of a thread that needs the FPU goes to the game's handler without the interpreter */
    u32 *rtFpOff;
    int shortWay;       /* 1: a waiting loop and an event go through cx_jit_next() instead of the whole of cx_jit_run_one() */
    struct CxJitNext *next;
    int callAhead;      /* 1: a call fetches the line of quick1 its function will need to come back */
    int quickAll;       /* 1: quick1 has the blocks of real mode as well, with CX_JIT_QUICK_REAL added to the address, and is asked after an exception */
    int stateCr;        /* 1: two fields of the condition register always say how MSR and GQR0 are, see state_set() */
    u32 *rtExitTime;    /* a block that cannot begin because the next event is too near: back to C */
    int fewBack;        /* fewer ways back to C. 1: a jump looks at all blocks of a bucket, 2: a waiting loop does not care what came before it, 4: the way out of one is linked */
#endif
    int downCount;
    int fastMem;
    u32 *fmTab, fmCount, fmCap;
    u32 dense;
    u32 exitStubAt;
    u32 *fmLearn, fmLearnCap, fmLearnCount, fmLearnNew;
    int stdMap;
    u32 stdMapGen;
#if !CX_JIT_WIDE
    u8 gatherBuf[CX_JIT_GATHER_MAX + CX_JIT_GATHER_SLACK];
#endif
    const void *slowDesc;
    struct CxJitSlowMap *slowMaps;
    u32 *slowMapHash;
    u32 slowMapCount, slowMapCap;

    u8 *mem;
    u32 memSize, memUsed;
    u32 coldBase, coldUsed;
    u32 hotWant;
    u32 fmRedo[32], fmRedoCount;
    u32 coldCapKb;
    int adaptSplit;
    void (*flushIcache)(void *addr, u32 len);

    u16 *codeMap;
    CxJitBlock *blocks;
    u32 blockCount, blockCap;
    CxJitBlock **pageHead;

    void (*enter)(struct CxJit *j, u32 *body);
    void (*g4qKernel)(float *rec, u32 count);
    u64 g4qDesc[3];
    void (*mhKernel)(float *rec, u32 count, u8 *ram);
    u64 mhDesc[3];
    void (*ggsKernel)(float *rec, u32 count);
    u64 ggsDesc[3];
    u32 *rtExit;
    u32 *rtExitR3;
#if CX_JIT_WIDE
    u32 *rtJumpR3; /* like rtExitR3, but looks into the table first; only for branches: events, stop and so on are left to the next block */
#endif
    u32 *rtExitSlow;
    u32 *rtExitSlowR3;
    u32 *rtExitData;
    u32 *rtPolyReq;
    u32 *rtLinkReq;
    u32 *rtSlow;
    u32 *rtStore[8]; /* stores of 1, 2, 4 and 8 bytes, then stfd, stfiwx, stfs and two floats at once */
    struct CxJitLink *links;
    u32 linkCount, linkCap;
    u32 *segHead;
    struct CxJitSegRef *segRefs;
    u32 segRefCount, segRefCap;
    u32 curIndex;

#if !CX_JIT_WIDE
    CxJitStats stats;
#endif
    int noNative;
    int checkStores;
    u32 staleSeen;
    u32 ckSite[CX_JIT_CKSITES];
    u32 ckSiteN;
    u32 storePc;
    u32 ckLogged;
    int noChain;
    u32 leafMax;
    int noFollow;
    struct CxJitProf *prof;
    u32 tracePct, traceMin;
    int traceFollow;
    u32 coldTailPct;
    int fastMul;
    u32 padNops;
    int padFp;
    u32 gapWords;
    int followTaken;
    int linkProf;
    u32 dataPrefetch;
    u32 codePrefetch;
    int rcBelady;
    int flushReq;
    int storeFwd;
    int fifoKeep;
    int retStack;
    int hle;
    u32 hleMask;                /* bits: see compile_pass(); CX_JIT_HLE_... */
    u32 drawSkipCount;
    u64 spinLast, spinNext;
    u32 spinPc, spinIdle;
    u32 ndHead[8], ndCount[8], ndUses[8], ndNext;
    int pollSkip;
    u32 pollPc;
    int pollCharge;
#if CX_JIT_WIDE
    CX_ALIGN(32) CxJitPoll pollTab[16];
#else
    u32 pollTabPc[16], pollTabVal[16], pollTabVal2[16], pollTabN[16], pollTabSig[16];
    u64 pollTabLast[16];
#endif
    u32 pollTold, pollToldPc[4];
    int yieldAuto;
    int yieldGap;
    u32 yieldAutoN;
    u64 yieldAutoFrom, yieldLast, yieldLastCharge;
    int ioLog;
    u32 ioLogSeq;
    struct CxJitCodeDiag *codeDiag;
    u32 diagSrc;
    int fpEnNative;
    int dmalNative;
    int strNative;
    int brxNative;
    int qScale;
    int hleRet;
    int fifoSpec;
    int bclrCont;
    int leafJoins;
    int vmNoChain, vmKeepHp, vmIdleOld;
    struct CxJitBlock **vmChained;
    int vmClassOn;
    struct CxJitBlock *vmClass[64];
    u32 vmChainedCount, vmChainedOver;
    int vmInline;
    int vmMode;
    u32 *vmTab;
    s32 yieldBitsOff, yieldLockOff;
    u32 yieldQueues;
    u32 yieldThread[8];
    u64 yieldNext[8];
    int rfiNative;
    int lateEvents;
    int estMemory;
    int fpccAlways;
    int loopCopy;
    int cacheLoops;     /* 1: a loop over cache lines is done at once if a block starts with it; 2: and it always starts one */
    int revive;
    u8 *srcWords;
    u32 srcUsed, srcCap;
    u32 segFree;
    u32 linkFree, linkFreeCount;
    int dropNoRevive;
    int polyIC;
    int linkSuffix;
    int replay;
    u64 replayT1, replayT3, replayInsns, replayInsns3, replayEntries, replaySkipped, replayCal;
    int idleChain;
    int idleCalls;
    int exactRet;
    int staticRegs;
    u32 maxInsns;
    int shortStores;
    int fpCtx;
    int deadWb;
    int fifoKeepSlow;
    int rtSlowReload;
    int sharedStores; /* the slow way of a store calls a routine for writes to the FIFO: much less code, a few cycles more each time */
    int pureC;
    int hintSlow;
    int noStopAtBlock;
    int joins;
    int joinResume;
    int joinKnow;
    int fpscrNative;
    const u32 *bcHint;
    u32 bcHintCount;
    u64 *insnCount;
    u32 insnCountCap, insnCountNext;
    int fcmpC;
    int fwdSkip;
    int entryCheck;
    int tailExits;
    int followJumps;
    u32 fpscrAssumed, fpscrFlushes;
    int fpscrGuards;
    u32 lsqeAssumed, lsqeFlushes;
    int lsqeGuards;
    int hostCr0;
    s8 pin[CX_JIT_GARR];
    u32 pinMask;
    s8 fpin[CX_JIT_FSLOTS];
    u32 fpinMask;
    u32 slowCr;
    int fcLru;
    int trace;
    void *dumpFile;
    u32 *helperHist;
    u32 *entryHist;
    u32 *edgeTab;
    u32 edgePrev;
    u32 *helperPcHist;
    u64 (*clock)(void);
    int eeHook;
    int secondary;
    u32 codeMapWin;
    int noIdle;
    CxJitBlock *hash[CX_JIT_HASH_SIZE];
    struct CxJitRet retArr[CX_JIT_RET_SIZE];
#if CX_JIT_WIDE /* out of the way: what the generated code uses has to be within 32 KB of CxGekko */
    CxJitStats stats;
    CX_ALIGN(8) u8 gatherBuf[CX_JIT_GATHER_MAX + CX_JIT_GATHER_SLACK];
#endif
    int lazyStubs;      /* 1: the slow path of an access without a check is made when it is needed */
#if CX_JIT_WIDE
    int t2Later;        /* 1: a trace the game has been found at often enough is made when the field is over, see cx_jit_t2_spend(). 0: at once */
    u32 t2Soon;         /* so many of the plan then, if there is time for them */
    u64 t2Until;        /* until then, by the clock of the processor. 0: nobody has said it */
#endif
};

#if CX_JIT_WIDE
struct CxSystem *cx_jit_new_system(void); /* cleared, with room for the recompiler behind it; free() takes it back */
#endif

int cx_jit_prof_load(CxJit *j, const void *data, u32 n);

void cx_jit_dead_regs(int (*word)(void *ctx, u32 pc, u32 *op), void *ctx, u32 pc, u32 *gdead, u32 *f0dead, u32 *f1dead);
int cx_jit_init(struct CxSystem *sys, void *execMem, u32 size, void (*flushIcache)(void *addr, u32 len));
int cx_jit_init_secondary(struct CxSystem *sys, void *execMem, u32 size, void (*flushIcache)(void *addr, u32 len));
extern void (*g_cxJitLock)(CxJit *j, int on);
int cx_jit_fault(uintptr_t pc, uintptr_t *resume);
u32 cx_jit_game(const CxJit *j, uintptr_t pc); /* the instruction of the game that this load or store of the first stage belongs to, 0: it is none. Only for tests */
u32 cx_jit_fm_export(CxJit *j, u32 *out, u32 max);
void cx_jit_fm_import(CxJit *j, const u32 *pcs, u32 n);
void cx_jit_free(struct CxSystem *sys);
void cx_jit_reset(CxJit *j);
u32 cx_jit_verify(CxJit *j);
void cx_jit_set_pins(CxJit *j, u32 n);
void cx_jit_copy_config(CxJit *dst, const CxJit *src);
void cx_jit_ck_sites(CxJit *j, const u32 *pcs);
void cx_jit_set_pins_lr(CxJit *j, u32 n, int lr);
void cx_jit_set_pin_list(CxJit *j, const s8 *guest, u32 n);
void cx_jit_set_fpins(CxJit *j, u32 n);
void cx_jit_run(struct CxSystem *sys, u64 cycles);
void cx_jit_run_one(struct CxSystem *sys);
const u32 *cx_jit_hle_concat_words(void);
u32 cx_jit_fill(const CxJit *j);
void cx_jit_replay_begin(CxJit *j);
void cx_jit_replay_end(CxJit *j);

#endif
