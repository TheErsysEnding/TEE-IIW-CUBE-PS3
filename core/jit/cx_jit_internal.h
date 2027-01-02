// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_JIT_INTERNAL_H
#define CX_JIT_INTERNAL_H

#include "cx_jit.h"
#include "../mem/cx_bus.h"

#if CX_JIT_WIDE
/* There can be 65536 of them, and with each the memory has to be asked: what is looked at together is in the first half of a line of the cache. 192 bytes */
struct CxJitBlock
{
    u32 pc, phys;
    u32 gen;
    int valid;
    u32 insns;
    u8 fpAssumed, nEntryLoads, firstInsns, t2Hits; /* t2Hits: so often an event has found the game in front of it */
    u32 *entry;    /* where to go in for this block: its body, or the code of the second stage */
    u32 *body;
    CxJitBlock *hashNext;
    u32 *t2;       /* the code of the second stage, if there is any */
    u8 special, idle, idleCall, vmPc, vmListed, noRevive, nSeg, fifoReg; /* fifoReg: it writes to the FIFO by this register (+ 32: which is 0xCC010000), 0: by none */
    CxJitBlock *pageNext, *vmNext;
    u32 linkHead;
    u32 codeSum;
    u32 wordsAt;
    u16 t2Rec;
    u16 linkedAt;  /* where a block that has the registers comes in, words from the body on */
    u32 segPhys[CX_JIT_MAX_SEG - 1], segPc[CX_JIT_MAX_SEG - 1];
    u8 segInsns[CX_JIT_MAX_SEG - 1], gqrs; /* gqrs: its loads and stores of packed numbers were made for this set, see cx_jit_t2_gqrs() */
    s8 entryGuest[CX_JIT_GARR];
    s8 entryLoad[CX_JIT_GARR];
};
typedef char cx_jit_block_size[sizeof(void *) != 8 || (sizeof(CxJitBlock) == 192 && CX_JIT_MAX_INSNS < 256) ? 1 : -1];
static inline u32 *cx_jit_linked(const CxJitBlock *b) { return b->body + b->linkedAt; }
#else
struct CxJitBlock
{
    u32 pc, phys;
    u32 insns;
    int valid;
    u32 gen;
    int idle;
    int idleCall;
    int replayPure;
    u64 replayT1, replayT3, replayI1, replayI3;
    u32 replayN1, replayN3;
    u32 *body;
    u32 *bodyLinked;
    s8 entryGuest[CX_JIT_GARR];
    s8 entryLoad[CX_JIT_GARR];
    u32 nEntryLoads;
    CxJitBlock *hashNext, *pageNext;
    u32 linkHead;
    u64 profTicks;
    u64 profEntries;
    u32 firstInsns;
    u32 nSeg;
    u32 fpAssumed;
    int vmPc;
    CxJitBlock *vmNext;
    int vmListed;
    u32 segPhys[CX_JIT_MAX_SEG - 1], segInsns[CX_JIT_MAX_SEG - 1];
    u32 codeSum;
    u32 segPc[CX_JIT_MAX_SEG - 1];
    u32 wordsAt;
    int special;
    int noRevive;
};
static inline u32 *cx_jit_linked(const CxJitBlock *b) { return b->bodyLinked; }
#endif

struct CxJitSegRef
{
    CxJitBlock *block;
    u32 next;
};

struct CxJitLink
{
    u32 *site;
    u32 next;
};

CxJitBlock *cx_jit_new_block(CxJit *j, u32 pc, u32 phys);
/* Is there room for all ranges of one more block? One that is not in the table would not notice when its code changes */
static inline int cx_jit_ranges_full(const CxJit *j) { return j->segRefCount + CX_JIT_MAX_SEG > j->segRefCap; }
void cx_jit_add_block(CxJit *j, CxJitBlock *b);
CxJitBlock *cx_jit_compile(CxJit *j, u32 pc, u32 phys);
int cx_jit_block_at(CxJit *j, u32 pc, u32 phys);
void cx_jit_emit_runtime(CxJit *j);
int cx_jit_link(CxJit *j, u32 *site, CxJitBlock *b, u32 fromPc);
#if CX_JIT_WIDE
u32 *cx_jit_t2_way_in(const CxJitBlock *b, u32 from); /* cx_jit_t2.cpp */
#endif
enum { CX_JIT_POLY_MAX = 4 };
u32 *cx_jit_poly_add(CxJit *j, u32 *n, CxJitBlock *b);
u32 cx_jit_idle_probe(const u8 *ram, u32 pc, int calls, u32 *getter);
void cx_jit_unlink(CxJit *j, u32 *site);
void cx_jit_site_to_chain(CxJit *j, u32 *site);
int cx_jit_helper(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_thp(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_thp_old(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_yield(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_wait(CxJit *j, u32 pc, u32 index);
int cx_jit_watch(CxJit *j, u32 pc, u32 index);
extern u32 g_cxWatchPc;
int cx_jit_hle_memcpy(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_sqrt(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_div2u(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_div2i(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_mod2u(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_mod2i(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_reverb(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_ndjudge(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_core2(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_split(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_skipfn(CxJit *j, u32 pc, u32 index);
enum { CX_PHASE_MAX = 48 };
int cx_jit_hle_phasemark(CxJit *j, u32 pc, u32 index);
int cx_jit_phasemark_pc(u32 pc);
extern u32 g_cxPhaseN;
extern int g_cxJitMem2;
/* What is compiled: code in MEM1, and in Wii mode what a game or a menu loads into MEM2 (the HOME Menu of Super Mario Galaxy lies there) */
static CX_INLINE int cx_jit_code_ram(u32 phys)
{
    return phys < CX_RAM_ALLOC || (g_cxWii && g_cxJitMem2 && phys >= CX_MEM2_BASE && phys - CX_MEM2_BASE < CX_MEM2_SIZE);
}
int cx_jit_hle_drawskip(CxJit *j, u32 pc, u32 index);
const u32 *cx_jit_loop_simpyuv_words(u32 *count);
int cx_jit_hle_loop_simpyuv(CxJit *j, u32 pc, u32 index);
const u32 *cx_jit_loop_g4qskin_words(u32 *count);
int cx_jit_hle_loop_g4qskin(CxJit *j, u32 pc, u32 index);
const u32 *cx_jit_loop_mhemit_words(u32 *count);
int cx_jit_hle_loop_mhemit(CxJit *j, u32 pc, u32 index);
const u32 *cx_jit_loop_ggsbox_words(u32 *count);
int cx_jit_hle_loop_ggsbox(CxJit *j, u32 pc, u32 index);
const u32 *cx_jit_loop_mhskin_words(u32 *count);
int cx_jit_hle_loop_mhskin(CxJit *j, u32 pc, u32 index);
const u32 *cx_jit_loop_ggsquad_words(u32 *count);
int cx_jit_hle_loop_ggsquad(CxJit *j, u32 pc, u32 index);
const u32 *cx_jit_loop_g8syuv_words(u32 *count);
int cx_jit_hle_loop_g8syuv(CxJit *j, u32 pc, u32 index);
const u32 *cx_jit_loop_criyuv_words(u32 layout, u32 *count, u32 *head);
int cx_jit_criyuv_match(const u8 *code, u32 layout);
const u32 *cx_jit_loop_barnfind_words(int which, u32 *count);
int cx_jit_hle_loop_barnfind(CxJit *j, u32 pc, u32 index);
const u32 *cx_jit_loop_wrwater_words(int pass, u32 *count);
int cx_jit_hle_loop_wrwater_v(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_loop_wrwater_h(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_loop_wrwater_d(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_loop_wrwater_i(CxJit *j, u32 pc, u32 index);
int cx_jit_mutex_match(const u8 *code, u32 bytesLeft);
int cx_jit_hle_oslock(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_osunlock(CxJit *j, u32 pc, u32 index);
extern u32 g_cxSkipFn[4], g_cxSkipEvery;
int cx_jit_hle_flushloop(CxJit *j, u32 pc, u32 index);
int cx_jit_hle_mk5b564(CxJit *j, u32 pc, u32 index);
void cx_jit_mtspr_dmal(struct CxGekko *c, u32 v);
int cx_jit_syscall(CxJit *j, u32 pc, u32 index);
int cx_jit_syscall_hle_ok(CxJit *j);
int cx_jit_store_io(CxJit *j, u32 pc, u32 ea, u32 hi, u32 lo, u32 size);

enum { CX_SLOW_INTERP, CX_SLOW_EXIT, CX_SLOW_LOAD, CX_SLOW_STORE };
enum { CX_SLOW_IO_SC = 0x40, CX_SLOW_IO_FP }; /* CX_SLOW_EXIT: a sc for cx_jit_syscall(), the FPU is off */
enum { CX_SLOW_LEAVE = 0x100 };
struct CxJitSlowMap
{
    s8 bGuest[CX_JIT_GARR], rGuest[CX_JIT_GARR];
    s8 bFguest[CX_JIT_FARR], rFguest[CX_JIT_FARR];
    u32 bDirty, bFdirty;
};
typedef char cx_slow_map_words[sizeof(CxJitSlowMap) % 4 == 0 ? 1 : -1];
struct CxJitSlowDesc
{
    u32 pc;
    u32 mapKind;
    u16 io;
    u16 blk;
    u16 index;
    u16 pending;
};
enum { CX_SLOW_DESC_WORDS = sizeof(CxJitSlowDesc) / 4 };
int cx_jit_slow_maps(CxJit *j, const CxJitSlowMap *m, u32 n, u32 *num);
#if CX_JIT_WIDE
/* the kind of exit (a byte) and its number; the target; what the last four registers hold, a byte each, for the others see cx_jit_link_held(); how far the block is from the first one */
enum { CX_JIT_LINK_KIND, CX_JIT_LINK_PC, CX_JIT_LINK_HELD, CX_JIT_LINK_BLK, CX_JIT_LINK_DATA_WORDS, CX_JIT_LINK_PC_R3 = 1 };
static inline u32 cx_jit_link_held(const CxJit *j, const u32 *data, u32 k)
{
    if (j->pinMask >> k & 1) return (u8)j->pin[k];
    return k + 4 < CX_JIT_GSLOTS ? 0xFFu : (data[CX_JIT_LINK_HELD] >> (24 - 8 * (k & 3))) & 0xFF;
}
#else
/* a byte for what each register holds, one for the kind of exit; from the next word on the target and, 8 bytes, the block */
enum { CX_JIT_LINK_KIND = CX_JIT_GSLOTS / 4, CX_JIT_LINK_PC, CX_JIT_LINK_BLK, CX_JIT_LINK_DATA_WORDS = CX_JIT_LINK_BLK + 2, CX_JIT_LINK_PC_R3 = 1 };
static inline u32 cx_jit_link_held(const CxJit *, const u32 *data, u32 k) { return (data[k / 4] >> (24 - 8 * (k & 3))) & 0xFF; }
#endif
const u32 *cx_jit_link_data(const CxJit *j, const u32 *site);
u32 *cx_jit_site_jump(const CxJit *j, u32 *site);
/* fmTab: two words for each access without a check. Where it is, as a word of the code memory (32 MB), and how long; its slow path and which instruction of the block it is */
enum { CX_JIT_FM_BITS = 23, CX_JIT_FM_MAX = 511 };
#if CX_JIT_WIDE
/* Hardly any of them ever needs its slow path. So instead of its place, which is never below that number, the second word mostly says how to make it: the number of the map of the
   registers + 1; how much further the cycles are than the instructions; whether the address is still to be calculated, as the instruction of the game does it, or in r3 */
enum { CX_JIT_LAZY_MAP = 17, CX_JIT_LAZY_EA = 20, CX_JIT_LAZY = 1 << 21 };
static inline int cx_jit_lazy(const CxJit *j) { return j->lazyStubs && j->coldBase / 4 >= CX_JIT_LAZY && j->dense & CX_JIT_DENSE_FMSTUB && j->memSize <= CX_JIT_MAX_MEM; }
u32 cx_jit_lazy_make(CxJit *j, u32 n, u32 pc);
#endif
int cx_jit_slow(CxJit *j);
int cx_jit_fm_learned(const CxJit *j, u32 pc);
int cx_jit_ck_site(const CxJit *j, u32 pc);
int cx_jit_gather_flush(CxJit *j, u32 pc);
void cx_jit_gather_drain(CxJit *j);
int cx_jit_std_map(CxJit *j);
int cx_jit_r1_pinned(const CxJit *j);
u32 cx_jit_prof_total(const CxJit *j, u32 from);
u32 cx_jit_prof_count(const CxJit *j, u32 from, u32 to);
u32 cx_jit_prof_best(const CxJit *j, u32 from, u32 *count);
int cx_jit_load_io(CxJit *j, u32 pc, u32 ea, u32 kind, u32 rd);
int cx_jit_guard_fail(CxJit *j, u32 pc);

#define CX_JIT_IC_UNSET 0x7C031840u
#define CX_JIT_IC_SET 0x7C030040u
#define CX_JIT_IC_XORIS 0x6C600000u
#define CX_JIT_IC_CMPLWI 0x28000000u

u32 cx_jit_ctx(const CxJit *j, const struct CxGekko *c);
enum { CX_JIT_QUICK_BITS = 12, CX_JIT_QUICK_SETS = 1 << CX_JIT_QUICK_BITS, CX_JIT_QUICK_NONE = 1 /* no address of an instruction */ };
enum { CX_JIT_CR_USUAL = 3, CX_JIT_CR_MSR = 4 }; /* see CxJit::stateCr */
enum { CX_JIT_QUICK_REAL = 3 }; /* MSR.IR and DR: what tells the context of real mode from quickGen */
enum { CX_JIT_QUICK1 = 4096 }; /* 256 lines of 16 targets; the place is made in quick1_set(), too */
static inline u32 cx_jit_quick1_at(u32 pc) { return (pc >> 9 & 255) << 5 | (pc >> 2 & 15) << 1; }
#if CX_JIT_WIDE
/* The address of that place for a call that comes back to pc, 0: the table is not asked there */
static inline u32 cx_jit_call_ahead(const CxJit *j, u32 pc)
{
    const u64 at = (u64)(uintptr_t)(j->quick1 + cx_jit_quick1_at(pc));
    return j->callAhead && j->fullGen == j->quickGen && at < 0x80000000u ? (u32)at : 0;
}
/* What fetches it, its address in r0: lvx into one of v16-v19. The PPU forgets a dcbt while its other thread runs, a load it does not, and nobody waits
   for these registers: the code uses no vectors, and to the compiler every call may change them */
static inline u32 cx_jit_fetch_op(u32 at) { return 0x7C0000CEu | (16 + (at >> 7 & 3)) << 21; }
#endif

struct CxJitTarget
{
    u32 pc, full;  /* where in the game, in which context */
    u32 blk;       /* number of the block << 16 | its instructions */
    u32 code;
};
/* What cx_jit_next() needs for itself, in one line of the cache */
struct CxJitNext
{
    u64 end;       /* cx_jit_run() stops there */
    u64 cycles;    /* the last time the block had to be looked for by rtExit: when, */
    u32 pc;        /* and which */
    u32 ok;        /* 0: something is switched on that only cx_jit_run_one() knows */
    u32 turns;     /* of waiting loops */
    CxJitTarget to[4]; /* blocks that began behind a waiting loop or an event: the game's handlers, the loop itself */
};
static inline u32 cx_jit_next_at(u32 pc) { return (pc >> 9 ^ pc >> 2) & 3; }

#if CX_JIT_WIDE
/* CxJit lies right behind CxSystem and is reached with the same register; JR_NEXT, JR_FAST and JR_R1H are not used */
enum { JR_CYC = 25, JR_JIT = 31, JR_NEXT = 0, JR_HP = 28, JR_FAST = 0, JR_RAM = 30, JR_CPU = 31 };
#else
enum { JR_CYC = 25, JR_JIT = 26, JR_NEXT = 27, JR_HP = 28, JR_FAST = 29, JR_RAM = 30, JR_CPU = 31 };
#endif
enum { JR_R1H = JR_FAST };

/* what to add to JR_JIT for a field of CxJit */
#if CX_JIT_WIDE
#define CX_JIT_PLACE ((sizeof(CxSystem) + 127) & ~(size_t)127) /* where CxJit lies behind the start of CxSystem */
#define CX_JIT_BEHIND ((s32)(CX_JIT_PLACE - offsetof(CxSystem, cpu)))
#define JOFF(f) ((s32)offsetof(CxJit, f) + CX_JIT_BEHIND)
void cx_jit_t2_slow(CxJit *j); /* cx_jit_t2.h */
enum { CX_JIT_STREAM = 12 };
static inline u8 *cx_jit_stamps(CxJit *j) { return (u8 *)(((uintptr_t)j->streamed + 127) & ~(uintptr_t)127); }
u32 cx_jit_stream(CxJit *j, u32 *w, const u32 *at, const u32 *end, int kind);
void cx_jit_first(CxJit *j, u32 *at, u64 left); /* cx_jit_t2.cpp */
u64 cx_jit_mark(CxJit *j, u32 k, u64 left);
/* the upper half of what cx_jit_light() returns. 0: done and nothing else to do. TIME: done, and the time or that of the next event is another one now.
   LEAVE: done, but the code has to be left. NOT: nothing done, it takes cx_jit_slow() */
enum { CX_LIGHT_TIME = 1, CX_LIGHT_LEAVE, CX_LIGHT_NOT };
u64 cx_jit_light(CxJit *j, const CxJitSlowDesc *d, u32 ea, u32 v, u64 left);
u32 cx_jit_light_full(CxJit *j, const CxJitSlowDesc *d, u64 left);
void cx_jit_mtdec(CxJit *j, u32 v, u32 at);
void cx_jit_fp_off(CxJit *j, u32 pc);
u32 *cx_jit_next(CxJit *j);
int cx_jit_special_at(const CxJit *j, u32 pc);
#else
#define JOFF(f) ((s32)offsetof(CxJit, f))
#endif

#endif
