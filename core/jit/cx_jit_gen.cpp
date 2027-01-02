// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#include "cx_jit_internal.h"
#if CX_JIT_WIDE
#include "cx_jit_t2.h"
#endif
#include "cx_ppc_emit.h"
#include "../system/cx_profile.h"
#include "../cpu/cx_div64.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "../common/cx_endian.h"
#include "../common/cx_log.h"
#include "../hw/cx_hw.h"
#include "../system/cx_hle_axfx.h"
#include "../system/cx_hle_thp.h"
#include "../system/cx_core2.h"
#include "../system/cx_split.h"
#include "cx_recomp.h"

#if defined(_XBOX)
#include <ppcintrinsics.h>
#endif

#define OFF_GPR(n) ((s32)(offsetof(CxGekko, gpr) + 4 * (n)))
#define OFF_CR ((s32)offsetof(CxGekko, cr))
#define OFF_XER ((s32)offsetof(CxGekko, xer))
#define OFF_LR ((s32)offsetof(CxGekko, lr))
#define OFF_CTR ((s32)offsetof(CxGekko, ctr))
#define OFF_PC ((s32)offsetof(CxGekko, pc))
#define OFF_CYCLES ((s32)offsetof(CxGekko, cycles))

static_assert(CX_JIT_MAX_MEM <= (1u << 25), "code memory out of a branch's reach");

static_assert(JOFF(codeMap) < 32768 && JOFF(fastPage) < 32768, "CxJit fields out of reach");

static u32 line_mb(void) { return g_cxWii ? 7u : 11u; }
static_assert(offsetof(CxSystem, cpu) + offsetof(CxGekko, cycles) < 32768, "CxGekko out of reach");
#if CX_JIT_WIDE
static_assert(JOFF(t2Est) + 128 < 32768 && JOFF(t2Spill) % 8 == 0, "the second stage's fields out of reach");
#endif
static_assert(offsetof(CxSystem, bus) + offsetof(CxBus, ram) < 32768, "CxBus.ram out of reach");
static_assert(offsetof(CxGekko, batGen) < 32768 && offsetof(CxGekko, sched) < 32768, "CxGekko fields out of reach");
static_assert(JOFF(hash) < 32768 && JOFF(cur) < 32768, "CxJit.hash out of reach");
static_assert(JOFF(callerFpr) + 144 < 32768 && JOFF(entrySp) < 32768, "CxJit.callerFpr out of reach");

enum { FRAME = 432 + 256, FRAME_CR = 120, FRAME_GPR = 128, FRAME_LR = 280, FRAME_FPR = 288, FRAME_ABI = 432 };

static u64 helper_addr(void) { return (u64)(uintptr_t)cx_jit_helper; }

enum { MAX_SLOW = CX_JIT_MAX_INSNS * 4, SLOW_PER_INSN = 16, BLOCK_WORDS = 7900, INSN_WORDS = 1800 };
enum { STORE_STUB_WORDS = 48, LIGHT_WORDS = 12 };

enum { RC_COUNT = CX_JIT_GSLOTS, G_CR = 32, G_XER = 33, G_LR = 34, G_CTR = 35, FC_FIRST = 14, FC_COUNT = CX_JIT_FSLOTS };

/* the host register of each slot, and back */
#if CX_JIT_WIDE
static const u8 s_rcHost[RC_COUNT] = { 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 26, 27, 29, 2, 13 };
static const u8 s_rcSlot[32] = { 31, 31, 14, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 15, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 31, 11, 12, 31, 13, 31, 31 };
static inline u32 RCH(u32 k) { return s_rcHost[k]; }
static inline u32 rc_slot_of(u32 reg) { return s_rcSlot[reg]; } /* 31: none, a bit no mask of the slots has */
#else
static inline u32 RCH(u32 k) { return 14 + k; }
static inline u32 rc_slot_of(u32 reg) { return reg - 14; }
#endif

/* 1 << n from a table: a shift by a number that is not fixed is microcode on these CPUs and holds up both threads of the core */
static const u32 s_bit[32] = { 1u << 0, 1u << 1, 1u << 2, 1u << 3, 1u << 4, 1u << 5, 1u << 6, 1u << 7, 1u << 8, 1u << 9, 1u << 10,
                               1u << 11, 1u << 12, 1u << 13, 1u << 14, 1u << 15, 1u << 16, 1u << 17, 1u << 18, 1u << 19, 1u << 20,
                               1u << 21, 1u << 22, 1u << 23, 1u << 24, 1u << 25, 1u << 26, 1u << 27, 1u << 28, 1u << 29, 1u << 30, 1u << 31 };
static inline u32 bit32(u32 n) { return s_bit[n & 31]; }
static inline u64 bit64(u32 n) { return (n & 32) ? (u64)s_bit[n & 31] << 32 : (u64)s_bit[n & 31]; }
#if defined(__GNUC__)
static inline u32 low_bit(u32 m) { return 31u - (u32)__builtin_clz(m & (0u - m)); }
#elif defined(_XBOX)
static inline u32 low_bit(u32 m) { return 31u - (u32)_CountLeadingZeros(m & (0u - m)); }
#else
static inline u32 low_bit(u32 m) { u32 n = 0; while (!(m & 1)) { m >>= 1; n++; } return n; }
#endif
static inline u64 fpair(u32 r) { u64 b = bit64(2 * r); return b | b << 1; } /* both halves of a floating point register */

#if CX_JIT_WIDE
typedef u32 RcMask;
#else
typedef u16 RcMask;
#endif
struct RegState
{
    s8 guest[RC_COUNT];
    RcMask dirty;
    s8 fguest[FC_COUNT];
    u32 fdirty;
};

#if CX_JIT_WIDE
/* What is known of the values in the game's registers: register r holds the unknown value number id[r] plus off[r]; number 0 is the number zero.
   The same for the two registers with addresses, of which the upper two bits are not the game's but those of the window */
enum { HP_NONE = 0xFFFF };
struct Known
{
    u16 id[32], hpId[2];
    s32 off[32], hpOff[2];
};
#endif

struct Slow
{
    u32 branchAt;
    u32 resumeAt;
    u32 pc;
    u32 pending;
    u32 index;
    RegState atBranch, atResume;
    u32 ioSize, ioHi, ioLo;
    u32 ioLoad, ioDest;
    u32 ioFp, ioF0, ioF1;
    int exitAfter;
    s32 eaReg, eaOff;
    u32 eaGuest; /* the address is this register of the game plus eaOff; 0: none */
#if CX_JIT_WIDE
    u32 wf, wfOff, wfFrom, wfTo; /* stores to the FIFO before it that nobody has been told of yet */
    int ioCtrl; /* a load from 0xCD000000 plus a number: most often it is the control register of the link between the processors */
#endif
    int zeroHp;
    int leaveAfter;
    int fifoFull, fifoFix;
    u32 fifoJoin, fifoKind, fifoF0, fifoF1, fifoSize;
    int fcmpNan;
    u32 fcmpA, fcmpB, fcmpOrdered, fcmpField, fcmpJoin;
    int l1Kind;
    int l1Store;
    u32 l1Join, l1Reg;
    int fm;
    u32 gpc;
    u32 trampAt, coldAt, map;
    u64 in, out, fin, fout;
};

struct Gen
{
    CxJit *j;
    CxPpcCode c;
    u32 pc;
    int fmBlock;
    u32 pending;
    RegState rs;
    u32 lastUse[RC_COUNT], flastUse[FC_COUNT], tick;
    u32 nSlow;
    u32 nExits;
    u32 slowWords;
    int fpOk, fpscrOk, lsqeOk;
    u32 gqrOk, fpscrMode;
    u32 blockPc;
    u64 single;
    int recordLive;
    u64 seen;
    s8 liveIn[RC_COUNT];
    u32 icBase;
    int fpAssumed;
#if CX_JIT_WIDE
    u32 fifoReg;
    int gqrUsed;
#endif
    u32 nLiveIn;
    int stopAfter;
    s32 hpGuest;
    u32 kmask, kval[32];
    struct CxJitBlock *blk;
    int hcr;
    struct LinkRec
    {
#if CX_JIT_WIDE
        u32 far; /* only the jump is in the block, see link_far() */
#endif
        u32 at, w[CX_JIT_LINK_DATA_WORDS];
    };
    u32 nLinkRec;
    int hpAdded;
    u32 hpReg;
    int r1hKeep;
    u32 insnSlow;
    u32 insn;
    u32 l1At, l1Join, l1Reg;
    int l1Kind, l1Store;
    int stdMap;
    int fm;
    u32 fdup;
    u32 nSeg, segPc[CX_JIT_MAX_SEG], segPhys[CX_JIT_MAX_SEG], segLen[CX_JIT_MAX_SEG];
    u32 followPc, followPhys;
    int lrKnown;
    u32 lrConst;
    int exactRet;
    int callExit;
    u32 nRet, retPc[16], retAt[16];
    int fifoLive;
    u32 fifoEndPos, fifoEndSlow;
    u32 profFrom;
    u32 nLate, latePc[4];
    struct TailExit
    {
        u32 at, pending, target;
        int indirect;
        RegState rs;
#if CX_JIT_WIDE
        u32 note;
        int apart;
#endif
    };
    u32 nTail;
    u32 polyBne[8], polyRec[8], nPoly;
    int loopMode;
    RegState loopS;
    int loopFpOk, loopFpscrOk, loopLsqeOk;
    u32 loopGqrOk, loopHead, loopJumps[8], nLoopJumps;
    u32 fusePc, fuseField;
    int joinsOn, segJoinable;
    int followJoin, segLeaf, leafOk;
    int codeVm;
    u32 accRa;
    u32 followJoinT[8], nFollowJoinT;
    u32 nJoinFwd, nJoinBack;
    u32 nJoin;
    struct Label
    {
        u32 pc, pos, pending, insn;
        RegState rs;
        u64 single;
        int fpOk, fpscrOk, lsqeOk;
        u32 gqrOk;
    };
    u32 nLabel;
    u8 caDead[CX_JIT_MAX_INSNS];
    u32 caNeed;
    const u32 *fw;
    u32 fwLen, insnTick;
    int fwGp, fwFp;
    u8 slotOf[G_CTR + 1];
    struct Fwd
    {
        s32 disp;
        u32 base, src, size, kind, slowFrom, slowTo;
    } fwd[8], fwdNew[2];
    u32 nFwd;
    u32 fwdHave;
#if CX_JIT_WIDE
    Known kn;
    u32 hpUsed[2], symNext, symSet;
    u32 note; /* the instruction a way out belongs to; not insn, which decides about registers. Bits 8 to 10: which way of the block it is, see bc_way() */
    u32 nWay;
    int farLinks;
    u32 openAt; /* up to this instruction there is a way out or round that leaves no trace when it is taken, see cx_jit_use_note() */
    u32 wrote, wroteFifo; /* registers the code has written since its beginning: what is in them now tells nothing about later. The last time with 0xCC010000 */
    /* Stores to the FIFO in the code since the last branch, wfOff bytes. Floats of them that are still in wfTmp: wfq from wfQ on.
       Since wfPos the code has not touched r12, where the first of the bytes goes, and r9, the length of what is there before them */
    int wfOn, wfHave;
    u32 wfOff, wfPos, wfQ, nWfq;
#endif
    /* everything up to here is cleared for every pass; of the lists only what was written is read: each has its number of entries above */
    Slow slow[MAX_SLOW];
#if CX_JIT_WIDE
    struct WfFloat { u16 off, slot; } wfq[CX_JIT_MAX_INSNS * 2];
#endif
    u32 exits[MAX_SLOW * 2 + CX_JIT_MAX_INSNS * 4];
    LinkRec linkRec[CX_JIT_MAX_INSNS * 2];
    u32 words[CX_JIT_MAX_INSNS];
    u32 insnAt[CX_JIT_MAX_INSNS];
    TailExit tail[CX_JIT_MAX_INSNS];
    Label label[CX_JIT_MAX_INSNS];
    u32 joinFwd[CX_JIT_MAX_INSNS], joinBack[CX_JIT_MAX_INSNS];
    struct Join
    {
        u32 target, at, pending, lpending, labelPos, labelInsn;
        int backward, resolved;
        RegState rs, l;
        u64 single;
        u32 kmask, kval[32];
        s32 hpGuest;
        int fpOk, fpscrOk, lsqeOk;
        u32 gqrOk;
        int lrKnown;
        u32 lrConst;
#if CX_JIT_WIDE
        Known kn;
        u32 note;
#endif
    } join[CX_JIT_MAX_INSNS];
};

static void fwd_drop(Gen *g, u32 r, int fpr);

static void load_ptr(CxPpcCode *c, u32 rt, s32 off, u32 ra)
{
#if defined(CX_JIT_ABI_XBOX)
    ppc_lwz(c, rt, off, ra);
#else
    ppc_ld(c, rt, off, ra);
#endif
}

static void store_ptr(CxPpcCode *c, u32 rs, s32 off, u32 ra)
{
#if defined(CX_JIT_ABI_XBOX)
    ppc_stw(c, rs, off, ra);
#else
    ppc_std(c, rs, off, ra);
#endif
}

static void test_mask(CxPpcCode *c, u32 rd, u32 rs, u32 mask)
{
    u32 mb = 0, me = 31;
    while (!(mask & (0x80000000u >> mb))) mb++;
    while (!(mask & (0x80000000u >> me))) me--;
    ppc_rlwinm(c, rd, rs, 0, mb, me);
    ppc_cmplwi(c, 0, rd, 0);
}

/* 1: the game's memory is at 0x80000000 for us too, so one bit does what adding JR_RAM does elsewhere */
#if CX_JIT_WIDE
static int s_ram8;
#else
enum { s_ram8 = 0 };
#endif
static void ram_add(CxPpcCode *c, u32 rd, u32 rs)
{
    if (s_ram8) ppc_oris(c, rd, rs, 0x8000);
    else ppc_add(c, rd, rs, JR_RAM);
}

#if CX_JIT_WIDE
static void sym_new(Gen *g, u32 r)
{
    g->kn.id[r] = (u16)g->symNext++;
    g->kn.off[r] = 0;
}
static void sym_reset(Gen *g)
{
    u32 r;
    for (r = 0; r < 32; r++) sym_new(g, r);
    g->kn.hpId[0] = g->kn.hpId[1] = HP_NONE;
}
static void sym_set(Gen *g, u32 r, u32 id, u32 off)
{
    g->kn.id[r] = (u16)id;
    g->kn.off[r] = (s32)off;
    g->symSet |= bit32(r);
}
static void sym_get(const Gen *g, u32 r, u32 *id, u32 *off)
{
    if (g->kmask & bit32(r))
    {
        *id = 0;
        *off = g->kval[r];
        return;
    }
    *id = g->kn.id[r];
    *off = (u32)g->kn.off[r];
}
/* Two ways meet: only what is the same on both is still known */
static void sym_merge(Gen *g, const Known *o)
{
    u32 r, k;
    for (r = 0; r < 32; r++)
        if (g->kn.id[r] != o->id[r] || g->kn.off[r] != o->off[r]) sym_new(g, r);
    for (k = 0; k < 2; k++)
        if (g->kn.hpId[k] != o->hpId[k] || g->kn.hpOff[k] != o->hpOff[k]) g->kn.hpId[k] = HP_NONE;
}
#endif

static s32 rc_off(s32 guest)
{
    return guest == G_CR ? OFF_CR : guest == G_XER ? OFF_XER : guest == G_LR ? OFF_LR : guest == G_CTR ? OFF_CTR
                                                                                       : OFF_GPR(guest);
}

enum { FC_BOTH = 64 };

static u64 fc_bits(s32 gid) { return gid >= FC_BOTH ? fpair((u32)(gid - FC_BOTH)) : bit64((u32)gid); }

static s32 fc_off(s32 id)
{
    if (id >= FC_BOTH) id = 2 * (id - FC_BOTH);
    return (s32)((id & 1 ? offsetof(CxGekko, ps1) : offsetof(CxGekko, ps0)) + 8 * (u32)(id >> 1));
}

static void fc_store(CxPpcCode *c, u32 reg, s32 gid, u64 skip)
{
    const s32 h = gid >= FC_BOTH ? 2 * (gid - FC_BOTH) : gid;
    if (gid < 0) return;
    if (!(skip & bit64((u32)h))) ppc_stfd(c, reg, fc_off(h), JR_CPU);
    if (gid >= FC_BOTH && !(skip & bit64((u32)h + 1))) ppc_stfd(c, reg, fc_off(h + 1), JR_CPU);
}

static void rc_reset(RegState *rs)
{
    memset(rs->guest, -1, sizeof(rs->guest));
    memset(rs->fguest, -1, sizeof(rs->fguest));
    rs->dirty = 0;
    rs->fdirty = 0;
}

static void rc_reset_pins(Gen *g)
{
    u32 k, m;
    rc_reset(&g->rs);
    for (k = 0, m = g->j->pinMask; k < RC_COUNT && m; k++, m >>= 1)
        if (m & 1) g->rs.guest[k] = g->j->pin[k];
    for (k = 0, m = g->j->fpinMask; k < FC_COUNT && m; k++, m >>= 1)
        if (m & 1) g->rs.fguest[k] = g->j->fpin[k];
}

static int pinned(const Gen *g, u32 k) { return (g->j->pinMask & bit32(k)) != 0; }

static u32 r1_pin(const CxJit *j)
{
    u32 k;
    for (k = 0; k < RC_COUNT; k++)
        if (((j->pinMask >> k) & 1) && j->pin[k] == 1) return RCH(k);
    return 0;
}

static void fm_off(CxPpcCode *c, u32 rd, u32 rs)
{
    ppc_rlwinm(c, rd, rs, 0, g_cxFmMb, 31);
    if (g_cxFmFold) ppc_rlwimi(c, rd, rs, 29, 5, 5);
}

static void r1h_set(CxPpcCode *c, const CxJit *j)
{
#if CX_JIT_WIDE /* the stack pointer itself is the address */
    (void)c;
    (void)j;
#else
    fm_off(c, JR_R1H, r1_pin(j));
    ppc_add(c, JR_R1H, JR_R1H, JR_RAM);
#endif
}
static int fpinned(const Gen *g, u32 k) { return (g->j->fpinMask & bit32(k)) != 0; }

static void rc_store_dirty(Gen *g, const RegState *rs)
{
    u32 k, m;
    for (k = 0, m = rs->dirty & ~g->j->pinMask; k < RC_COUNT && m; k++, m >>= 1)
        if (m & 1) ppc_stw(&g->c, RCH(k), rc_off(rs->guest[k]), JR_CPU);
    for (k = 0, m = rs->fdirty & ~g->j->fpinMask; k < FC_COUNT && m; k++, m >>= 1)
        if (m & 1) fc_store(&g->c, FC_FIRST + k, rs->fguest[k], 0);
}

static void rc_store_masked(Gen *g, const RegState *rs, u64 mask, u64 fmask)
{
    u32 k;
    for (k = 0; k < RC_COUNT; k++)
        if ((rs->dirty & bit32(k)) && (mask & bit64((u32)rs->guest[k])))
            ppc_stw(&g->c, RCH(k), rc_off(rs->guest[k]), JR_CPU);
    for (k = 0; k < FC_COUNT; k++)
        if ((rs->fdirty & bit32(k)) && (fmask & fc_bits(rs->fguest[k])))
            fc_store(&g->c, FC_FIRST + k, rs->fguest[k], 0);
}

static void rc_transition(Gen *g, const RegState *from, const RegState *to, u64 stored, u64 changed, u64 fstored,
                          u64 fchanged)
{
    CxPpcCode *c = &g->c;
    u32 k;
    for (k = 0; k < RC_COUNT; k++)
    {
        s32 gb = from->guest[k], gr = to->guest[k];
        if (gb == gr && gr >= 0 && !(changed & bit64((u32)gr))) continue;
        if (gb >= 0 && (from->dirty & bit32(k)) && !((stored | changed) & bit64((u32)gb)))
            ppc_stw(c, RCH(k), rc_off(gb), JR_CPU);
    }
    for (k = 0; k < FC_COUNT; k++)
    {
        s32 gb = from->fguest[k], gr = to->fguest[k];
        if (gb == gr && gr >= 0 && !(fchanged & fc_bits(gr))) continue;
        if (gb >= 0 && (from->fdirty & bit32(k))) fc_store(c, FC_FIRST + k, gb, fstored | fchanged);
    }
    for (k = 0; k < RC_COUNT; k++)
    {
        s32 gb = from->guest[k], gr = to->guest[k];
        if (gb == gr && gr >= 0 && !(changed & bit64((u32)gr))) continue;
        if (gr >= 0) ppc_lwz(c, RCH(k), rc_off(gr), JR_CPU);
    }
    for (k = 0; k < FC_COUNT; k++)
    {
        s32 gb = from->fguest[k], gr = to->fguest[k];
        if (gb == gr && gr >= 0 && !(fchanged & fc_bits(gr))) continue;
        if (gr >= 0) ppc_lfd(c, FC_FIRST + k, fc_off(gr), JR_CPU);
    }
}

static void slow_regs(Gen *g, u32 first, u64 in, u64 out, u64 fin, u64 fout)
{
    Slow *s = &g->slow[first], *end = &g->slow[g->nSlow];
    for (; s < end; s++)
    {
        s->in = in;
        s->out = out;
        s->fin = fin;
        s->fout = fout;
    }
}

static u64 gbit(u32 r) { return bit64(r); }

static void rc_flush(Gen *g)
{
    u32 k;
    rc_store_dirty(g, &g->rs);
    for (k = 0; k < RC_COUNT; k++)
        if (pinned(g, k)) ppc_stw(&g->c, RCH(k), rc_off(g->rs.guest[k]), JR_CPU);
    for (k = 0; k < FC_COUNT; k++)
        if (fpinned(g, k)) fc_store(&g->c, FC_FIRST + k, g->rs.fguest[k], 0);
    g->rs.dirty = 0;
    g->rs.fdirty = 0;
}

static void rc_spill(Gen *g, int fpr)
{
    u32 k;
    for (k = 0; k < RC_COUNT; k++)
        if (!pinned(g, k) && g->rs.guest[k] >= 0)
        {
            if (g->rs.dirty & bit32(k)) ppc_stw(&g->c, RCH(k), rc_off(g->rs.guest[k]), JR_CPU);
            g->rs.guest[k] = -1;
            g->rs.dirty &= (RcMask)~bit32(k);
        }
    if (fpr)
        for (k = 0; k < FC_COUNT; k++)
            if (!fpinned(g, k) && g->rs.fguest[k] >= 0)
            {
                if (g->rs.fdirty & bit32(k)) fc_store(&g->c, FC_FIRST + k, g->rs.fguest[k], 0);
                g->rs.fguest[k] = -1;
                g->rs.fdirty &= ~bit32(k);
            }
}

static void rc_reload_pins(Gen *g)
{
    u32 k;
    for (k = 0; k < RC_COUNT; k++)
        if (pinned(g, k)) ppc_lwz(&g->c, RCH(k), rc_off(g->j->pin[k]), JR_CPU);
    if (g->r1hKeep) r1h_set(&g->c, g->j);
    for (k = 0; k < FC_COUNT; k++)
        if (fpinned(g, k)) ppc_lfd(&g->c, FC_FIRST + k, fc_off(g->j->fpin[k]), JR_CPU);
}

static void fp_halves(u32 op, u64 *rd, u64 *wr)
{
    u32 pri = op >> 26, d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, cc = (op >> 6) & 31;
    u32 xo = (op >> 1) & 0x3FF;
    *rd = *wr = 0;
    switch (pri)
    {
    case 4:
        if ((xo & 0x3F) == 6 || (xo & 0x3F) == 38) *wr = fpair(d);
        else if ((xo & 0x3F) == 7 || (xo & 0x3F) == 39) *rd = fpair(d);
        else if (xo == 1014) {}
        else
        {
            *rd = fpair(a) | fpair(b) | fpair(cc);
            if (xo != 0 && xo != 32 && xo != 64 && xo != 96) *wr = fpair(d);
        }
        break;
    case 59:
        *rd = bit64(2 * a) | bit64(2 * b) | bit64(2 * cc);
        *wr = fpair(d);
        break;
    case 63:
        *rd = bit64(2 * a) | bit64(2 * b) | bit64(2 * cc);
        if (xo != 0 && xo != 32 && xo != 64 && xo != 38 && xo != 70 && xo != 134 && xo != 711) *wr = bit64(2 * d);
        break;
    case 48: case 49: case 56: case 57: *wr = fpair(d); break;
    case 50: case 51: *wr = bit64(2 * d); break;
    case 52: case 53: case 54: case 55: *rd = bit64(2 * d); break;
    case 60: case 61: *rd = fpair(d); break;
    case 31:
        if (xo == 535 || xo == 567) *wr = fpair(d);
        else if (xo == 599 || xo == 631) *wr = bit64(2 * d);
        else if (xo == 663 || xo == 695 || xo == 727 || xo == 759 || xo == 983) *rd = bit64(2 * d);
        break;
    }
}

/* what the instructions of the block read and write, worked out when it is asked for the first time */
static u32 s_fwRd[CX_JIT_MAX_INSNS], s_fwWr[CX_JIT_MAX_INSNS];
static u64 s_fwFrd[CX_JIT_MAX_INSNS], s_fwFwr[CX_JIT_MAX_INSNS];

static u32 fc_victim(Gen *g)
{
    u32 k, best = 0xFFFFFFFFu, bestDist = 0, bestDirty = 1;
    if (!g->fw)
    {
        best = 0xFFFFFFFFu;
        for (k = 0; k < FC_COUNT; k++)
            if (!fpinned(g, k) && (best == 0xFFFFFFFFu || g->flastUse[k] < g->flastUse[best])) best = k;
        return best;
    }
    if (!g->fwFp)
    {
        for (k = 0; k < g->fwLen; k++) fp_halves(g->fw[k], &s_fwFrd[k], &s_fwFwr[k]);
        g->fwFp = 1;
    }
    for (k = 0; k < FC_COUNT; k++)
    {
        u64 bit = fc_bits(g->rs.fguest[k]);
        if (fpinned(g, k)) continue;
        u32 i, dist = 0xFFFFFFFFu, dirty = (g->rs.fdirty & bit32(k)) != 0;
        if (g->flastUse[k] > g->insnTick) continue;
        for (i = g->insn + 1; i < g->fwLen; i++)
        {
            if (s_fwFrd[i] & bit)
            {
                dist = i;
                break;
            }
            if (s_fwFwr[i] & bit) break;
        }
        if (best == 0xFFFFFFFFu || dist > bestDist || (dist == bestDist && dirty < bestDirty) ||
            (dist == bestDist && dirty == bestDirty && g->flastUse[k] < g->flastUse[best]))
        {
            best = k;
            bestDist = dist;
            bestDirty = dirty;
        }
    }
    if (best == 0xFFFFFFFFu)
    {
        for (k = 0; k < FC_COUNT; k++)
            if (!fpinned(g, k) && (best == 0xFFFFFFFFu || g->flastUse[k] < g->flastUse[best])) best = k;
    }
    return best;
}

static s32 fc_find(Gen *g, u32 id)
{
    u32 k;
    for (k = 0; k < FC_COUNT; k++)
        if (g->rs.fguest[k] == (s8)id) return (s32)k;
    return -1;
}

static u32 fc_alloc(Gen *g)
{
    u32 k;
    for (k = 0; k < FC_COUNT; k++)
        if (g->rs.fguest[k] < 0) return k;
    k = fc_victim(g);
    if (g->rs.fdirty & bit32(k)) fc_store(&g->c, FC_FIRST + k, g->rs.fguest[k], 0);
    g->rs.fguest[k] = -1;
    g->rs.fdirty &= ~bit32(k);
    return k;
}

static u32 fc_slot(Gen *g, u32 id, int load)
{
    s32 kb;
    u32 k;
    kb = fc_find(g, id);
    if (kb >= 0)
    {
        k = (u32)kb;
        goto found;
    }
    kb = fc_find(g, FC_BOTH + (id >> 1));
    if (kb >= 0)
    {
        if (load)
        {
            k = (u32)kb;
            goto found;
        }
        g->rs.fguest[kb] = (s8)(id ^ 1);
        g->flastUse[kb] = ++g->tick;
    }
    k = fc_alloc(g);
    g->rs.fguest[k] = (s8)id;
    g->rs.fdirty &= ~bit32(k);
    if (load) ppc_lfd(&g->c, FC_FIRST + k, fc_off((s32)id), JR_CPU);
found:
    if (!load && g->nFwd) fwd_drop(g, id >> 1, 1);
    g->flastUse[k] = ++g->tick;
    return k;
}

static u32 fc_slot_both(Gen *g, u32 r)
{
    s32 kb, k0, k1;
    u32 k;
    if (g->nFwd) fwd_drop(g, r, 1);
    for (k = 0; k < FC_COUNT; k++)
        if (fpinned(g, k) && g->rs.fguest[k] == (s8)(2 * r))
        {
            g->fdup |= bit32(k);
            g->rs.fdirty &= ~bit32(k);
            g->flastUse[k] = ++g->tick;
            return k;
        }
    kb = fc_find(g, FC_BOTH + r);
    k0 = fc_find(g, 2 * r);
    k1 = fc_find(g, 2 * r + 1);
    if (kb >= 0) k = (u32)kb;
    else if (k0 >= 0)
    {
        k = (u32)k0;
        if (k1 >= 0)
        {
            g->rs.fguest[k1] = -1;
            g->rs.fdirty &= ~bit32((u32)k1);
        }
    }
    else if (k1 >= 0) k = (u32)k1;
    else k = fc_alloc(g);
    g->rs.fguest[k] = (s8)(FC_BOTH + r);
    g->rs.fdirty &= ~bit32(k);
    g->flastUse[k] = ++g->tick;
    return k;
}

static u32 fc_reg(Gen *g, u32 id) { return FC_FIRST + fc_slot(g, id, 1); }

static int is_single(const Gen *g, u32 id) { return (g->single & bit64(id)) != 0; }
static void set_single(Gen *g, u32 id, int on)
{
    if (on) g->single |= bit64(id);
    else g->single &= ~bit64(id);
}

static void fc_dup(Gen *g)
{
    u32 k;
    if (!g->fdup) return;
    for (k = 0; k + 1 < FC_COUNT; k++)
        if ((g->fdup >> k) & 1)
        {
            ppc_fmr(&g->c, FC_FIRST + k + 1, FC_FIRST + k);
            g->rs.fdirty |= 1u << (k + 1);
            set_single(g, (u32)g->rs.fguest[k + 1], is_single(g, (u32)g->rs.fguest[k]));
        }
    g->fdup = 0;
}

static void fc_set(Gen *g, u32 id, u32 src)
{
    u32 k = fc_slot(g, id, 0);
    ppc_fmr(&g->c, FC_FIRST + k, src);
    g->rs.fdirty |= bit32(k);
    set_single(g, id, 0);
}

static void fc_flush(Gen *g, u32 id)
{
    s32 k = fc_find(g, id);
    if (k < 0) k = fc_find(g, FC_BOTH + (id >> 1));
    if (k >= 0 && (g->rs.fdirty & bit32((u32)k)))
    {
        fc_store(&g->c, FC_FIRST + (u32)k, g->rs.fguest[k], 0);
        g->rs.fdirty &= ~bit32((u32)k);
    }
}

static void fc_drop(Gen *g, u32 id)
{
    s32 k = fc_find(g, id);
    if (k >= 0 && fpinned(g, (u32)k))
    {
        ppc_lfd(&g->c, FC_FIRST + (u32)k, fc_off((s32)id), JR_CPU);
        g->rs.fdirty &= ~(1u << k);
        return;
    }
    if (k >= 0)
    {
        g->rs.fguest[k] = -1;
        g->rs.fdirty &= ~(1u << k);
        return;
    }
    k = fc_find(g, FC_BOTH + (id >> 1));
    if (k >= 0) g->rs.fguest[k] = (s8)(id ^ 1);
}

static void gp_regs(u32 op, u32 *rd, u32 *wr)
{
    u32 pri = op >> 26, d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, xo = (op >> 1) & 0x3FF;
    u32 A = a ? bit32(a) : 0, D = bit32(d), B = bit32(b), Aw = bit32(a);
    *rd = *wr = 0;
    switch (pri)
    {
    case 14: case 15: *rd = A; *wr = D; break;
    case 7: case 8: case 12: case 13: *rd = Aw; *wr = D; break;
    case 10: case 11: *rd = Aw; break;
    case 24: case 25: case 26: case 27: case 28: case 29: case 21: *rd = D; *wr = Aw; break;
    case 20: *rd = D | Aw; *wr = Aw; break;
    case 23: *rd = D | B; *wr = Aw; break;
    case 32: case 34: case 40: case 42: *rd = A; *wr = D; break;
    case 33: case 35: case 41: case 43: *rd = A; *wr = D | Aw; break;
    case 46: *rd = A; *wr = ~0u << d; break;
    case 36: case 38: case 44: *rd = D | A; break;
    case 37: case 39: case 45: *rd = D | A; *wr = Aw; break;
    case 47: *rd = (~0u << d) | A; break;
    case 48: case 50: case 52: case 54: case 56: case 60: *rd = A; break;
    case 49: case 51: case 53: case 55: case 57: case 61: *rd = A; *wr = Aw; break;
    case 4:
        if ((xo & 0x3F) == 6 || (xo & 0x3F) == 7 || xo == 1014) *rd = A | B;
        else if ((xo & 0x3F) == 38 || (xo & 0x3F) == 39) { *rd = A | B; *wr = Aw; }
        break;
    case 31:
        switch (xo)
        {
        case 597: case 725:
        {
            u32 n = ((b ? b : 32) + 3) / 4, m = 0, k;
            for (k = 0; k < n; k++) m |= bit32(d + k);
            if (xo == 597) { *rd = A; *wr = m; }
            else *rd = A | m;
            break;
        }
        case 23: case 87: case 279: case 343: case 534: case 790: *rd = A | B; *wr = D; break;
        case 55: case 119: case 311: case 375: *rd = A | B; *wr = D | Aw; break;
        case 151: case 215: case 407: case 662: case 918: *rd = D | A | B; break;
        case 183: case 247: case 439: *rd = D | A | B; *wr = Aw; break;
        case 535: case 599: case 663: case 727: case 983: case 86: case 54: case 470: case 1014: case 246: case 278:
            *rd = A | B; break;
        case 567: case 631: case 695: case 759: *rd = A | B; *wr = Aw; break;
        case 28: case 60: case 124: case 284: case 316: case 412: case 444: case 476: case 24: case 536: case 792:
            *rd = D | B; *wr = Aw; break;
        case 824: case 954: case 922: case 26: *rd = D; *wr = Aw; break;
        case 339: case 19: case 83: case 371: case 595: case 659: *wr = D; break;
        case 467: case 144: case 146: case 210: case 242: *rd = D; break;
        case 0: case 32: case 4: *rd = Aw | B; break;
        default: *rd = Aw | B; *wr = D; break;
        }
        break;
    }
}

static s32 fp_written(u32 op)
{
    u32 pri = op >> 26, xo = (op >> 1) & 0x3FF;
    if ((pri >= 48 && pri <= 51) || pri == 56 || pri == 57 || pri == 4 || pri == 59 || pri == 63) return (s32)((op >> 21) & 31);
    if (pri == 31 && (xo == 535 || xo == 567 || xo == 599 || xo == 631)) return (s32)((op >> 21) & 31);
    return -1;
}

static int may_store(u32 op)
{
    u32 pri = op >> 26, xo = (op >> 1) & 0x3FF;
    switch (pri)
    {
    case 36: case 37: case 38: case 39: case 44: case 45: case 47:
    case 52: case 53: case 54: case 55: case 60: case 61:
        return 1;
    case 4:
        return (xo & 0x3F) == 7 || (xo & 0x3F) == 39 || xo == 1014;
    case 31:
        switch (xo)
        {
        case 150: case 151: case 183: case 215: case 247: case 407: case 439: case 662: case 918:
        case 663: case 695: case 727: case 759: case 983: case 1014: case 661: case 725: case 438: case 470:
            return 1;
        }
        return 0;
    }
    return 0;
}

static void fwd_drop(Gen *g, u32 r, int fpr)
{
    u32 k, n = 0;
    for (k = 0; k < g->nFwd; k++)
    {
        const Gen::Fwd *f = &g->fwd[k];
        int gone = fpr ? (f->kind != 0 && (f->src >> 1) == r) : (f->base == r || (f->kind == 0 && f->src == r));
        if (!gone) g->fwd[n++] = *f;
    }
    g->nFwd = n;
}

static void fwd_pre(Gen *g, u32 op)
{
    u32 pri = op >> 26, ra = (op >> 16) & 31, k, n = 0, size;
    s32 d = (s32)(s16)(op & 0xFFFF);
    g->fwdHave = 0;
    if (!g->nFwd || !may_store(op)) return;
    size = pri == 36 || pri == 37 || pri == 52 || pri == 53 ? 4 : pri == 44 || pri == 45 ? 2 : pri == 38 || pri == 39 ? 1
         : pri == 54 || pri == 55 ? 8 : pri == 47 ? 4 * (32 - ((op >> 21) & 31)) : 0;
    if (pri == 60 || pri == 61)
    {
        d = (s32)((op & 0xFFF) ^ 0x800) - 0x800;
        size = 8;
    }
    if (!size || ra == 0)
    {
        g->nFwd = 0;
        return;
    }
    for (k = 0; k < g->nFwd; k++)
    {
        const Gen::Fwd *f = &g->fwd[k];
        if (f->base == ra && (f->disp >= d + (s32)size || d >= f->disp + (s32)f->size)) g->fwd[n++] = *f;
    }
    g->nFwd = n;
}

static void fwd_post(Gen *g, u32 op)
{
    u32 rd, wr, k, xo = (op >> 1) & 0x3FF;
    s32 fw = fp_written(op);
    gp_regs(op, &rd, &wr);
    if ((op >> 26) == 31 && (xo == 533 || xo == 597)) g->nFwd = 0;
    for (k = 0; k < 32; k++)
        if ((wr >> k) & 1) fwd_drop(g, k, 0);
    if (fw >= 0) fwd_drop(g, (u32)fw, 1);
    for (k = 0; k < g->fwdHave; k++)
    {
        if (g->nFwd == 8)
        {
            memmove(&g->fwd[0], &g->fwd[1], 7 * sizeof(g->fwd[0]));
            g->nFwd = 7;
        }
        g->fwdNew[k].slowTo = g->nSlow;
        g->fwd[g->nFwd++] = g->fwdNew[k];
    }
    g->fwdHave = 0;
}

static void fwd_note(Gen *g, u32 ra, s32 disp, u32 size, u32 kind, u32 src)
{
    Gen::Fwd *f;
    if (!g->j->storeFwd || g->fwdHave >= 2) return;
    f = &g->fwdNew[g->fwdHave++];
    f->base = ra;
    f->disp = disp;
    f->size = size;
    f->kind = kind;
    f->src = src;
    f->slowFrom = g->insnSlow;
}

static Gen::Fwd *fwd_find(Gen *g, u32 ra, s32 disp, u32 size, u32 kind)
{
    u32 k;
    if (!g->j->storeFwd) return 0;
    for (k = g->nFwd; k-- > 0;)
    {
        Gen::Fwd *f = &g->fwd[k];
        if (f->base != ra || f->disp >= disp + (s32)size || disp >= f->disp + (s32)f->size) continue;
        if (f->disp != disp || f->size != size || f->kind != kind) return 0;
        return f;
    }
    return 0;
}

static void fwd_take(Gen *g, const Gen::Fwd *f)
{
    u32 s;
    for (s = f->slowFrom; s < f->slowTo; s++) g->slow[s].leaveAfter = 1;
    g->j->stats.storeFwd++;
}

static u32 rc_victim(Gen *g)
{
    u32 k, best = 0xFFFFFFFFu, bestDist = 0, bestDirty = 1;
    if (g->fw && g->j->rcBelady)
    {
        if (!g->fwGp)
        {
            for (k = 0; k < g->fwLen; k++) gp_regs(g->fw[k], &s_fwRd[k], &s_fwWr[k]);
            g->fwGp = 1;
        }
        const u32 pins = g->j->pinMask;
        u32 may = 0, open, i, m, read[32];
        for (k = 0, m = pins; k < RC_COUNT; k++, m >>= 1)
            if (!(m & 1) && g->lastUse[k] <= g->insnTick && g->rs.guest[k] < 32) may |= bit32((u32)g->rs.guest[k]);
        for (i = g->insn, open = may; i < g->fwLen && open; i++)
        {
            for (m = open & s_fwRd[i]; m; m &= m - 1) read[low_bit(m)] = i;
            may &= ~(open & s_fwWr[i] & ~s_fwRd[i]);
            open &= ~(s_fwRd[i] | s_fwWr[i]);
        }
        may &= ~open; /* left: those that are read before they are written */
        for (k = 0; k < RC_COUNT; k++)
        {
            const s32 r = g->rs.guest[k];
            u32 dist, dirty;
            if ((pins & bit32(k)) || g->lastUse[k] > g->insnTick) continue;
            dist = r >= 32 ? g->insn + 1 : (may & bit32((u32)r)) ? read[r] : 0xFFFFFFFFu;
            dirty = (g->rs.dirty & bit32(k)) != 0;
            if (best == 0xFFFFFFFFu || dist > bestDist || (dist == bestDist && dirty < bestDirty) ||
                (dist == bestDist && dirty == bestDirty && g->lastUse[k] < g->lastUse[best]))
            {
                best = k;
                bestDist = dist;
                bestDirty = dirty;
            }
        }
        if (best != 0xFFFFFFFFu) return best;
    }
    best = 0;
    while (pinned(g, best)) best++;
    for (k = best + 1; k < RC_COUNT; k++)
        if (!pinned(g, k) && g->lastUse[k] < g->lastUse[best]) best = k;
    return best;
}

static CX_NOINLINE u32 rc_slot_find(Gen *g, u32 r, int load)
{
    u32 i, k = g->slotOf[r];
    if (g->rs.guest[k] == (s8)r) goto found;
    for (i = RC_COUNT, k = RC_COUNT; i-- > 0;)
    {
        const s8 v = g->rs.guest[i];
        if (v == (s8)r)
        {
            g->slotOf[r] = (u8)(k = i);
            goto found;
        }
        if (v < 0) k = i;
    }
    if (k == RC_COUNT)
    {
        k = rc_victim(g);
        if (g->rs.dirty & bit32(k)) ppc_stw(&g->c, RCH(k), rc_off(g->rs.guest[k]), JR_CPU);
    }
    g->rs.guest[k] = (s8)r;
    g->rs.dirty &= (RcMask)~bit32(k);
    g->slotOf[r] = (u8)k;
    if (load) ppc_lwz(&g->c, RCH(k), rc_off((s32)r), JR_CPU);
    if (g->recordLive && !(g->seen & bit64(r)))
    {
        if (load && g->nLiveIn < RC_COUNT) g->liveIn[g->nLiveIn++] = (s8)r;
        g->seen |= bit64(r);
    }
found:
    if (!load && (s32)r == g->hpGuest) g->hpGuest = -1;
    if (!load && r < 32 && g->nFwd) fwd_drop(g, r, 0);
    if (!load && r < 32) g->kmask &= ~bit32(r);
    g->lastUse[k] = ++g->tick;
    return k;
}

static inline u32 rc_slot(Gen *g, u32 r, int load)
{
    const u32 k = g->slotOf[r]; /* where it was last time: only a hint, a look there tells whether it still is */
    if (!load || g->rs.guest[k] != (s8)r) return rc_slot_find(g, r, load);
    g->lastUse[k] = ++g->tick;
    return k;
}

static void ld_gpr(Gen *g, u32 host, u32 guest) { ppc_mr(&g->c, host, RCH(rc_slot(g, guest, 1))); }

static u32 rc_reg(Gen *g, u32 r) { return RCH(rc_slot(g, r, 1)); }
static void rc_dirty(Gen *g, u32 hostReg)
{
#if CX_JIT_WIDE
    g->rs.dirty |= bit32(rc_slot_of(hostReg)) & ((1u << RC_COUNT) - 1);
#else
    g->rs.dirty |= (RcMask)bit32(rc_slot_of(hostReg));
#endif
}

static u32 src_reg(Gen *g, u32 guest) { return rc_reg(g, guest); }
static u32 dst_reg(Gen *g, u32 guest) { return RCH(rc_slot(g, guest, 0)); }

static void st_gpr(Gen *g, u32 host, u32 guest)
{
    u32 k = rc_slot(g, guest, 0);
    ppc_mr(&g->c, RCH(k), host);
    g->rs.dirty |= (RcMask)bit32(k);
}

static void li32_guest(Gen *g, u32 rt, u32 v)
{
    CxPpcCode *c = &g->c;
    if (!(g->j->dense & CX_JIT_DENSE_LISCLR))
    {
        ppc_li32u(c, rt, v);
        return;
    }
    if ((s32)v >= -32768 && (s32)v <= 32767)
    {
        ppc_li(c, rt, (s32)v);
        return;
    }
    ppc_lis(c, rt, (s32)(s16)(v >> 16));
    if (v & 0xFFFF) ppc_ori(c, rt, rt, v & 0xFFFF);
}

static int s_down;

static void add_cycles(Gen *g, s32 n)
{
    if (!n) return;
    ppc_addi(&g->c, JR_CYC, JR_CYC, s_down ? -n : n);
}

static u32 event_within(CxPpcCode *c, s32 n, u32 bo)
{
    if (s_down)
    {
        ppc_cmpdi(c, 0, JR_CYC, n);
        return ppc_bc_fwd(c, bo, 0, PPC_LT);
    }
    ppc_addi(c, 6, JR_CYC, n);
    ppc_cmpld(c, 0, 6, JR_NEXT);
    return ppc_bc_fwd(c, bo, 0, PPC_GT);
}

#define OFF_NEXT ((s32)(offsetof(CxGekko, sched) + offsetof(CxScheduler, next)))

#if CX_JIT_WIDE
/* Nearly every piece of code asks first whether the FPU is on, and many whether GQR0 is what it always is. The answers stay in two fields of the condition
   register, which C leaves alone. cr4: EE, PR, FP and ME of the MSR, but EE is not kept up to date. EQ of cr3: all is as usual, FPU on, not the user's
   mode, GQR0 is 0. Every way back from C makes them again, and so does an instruction that changes one of these. msr: a register with the MSR; a, b:
   registers for the work */
static int s_state;
static void state_set(CxPpcCode *c, u32 msr, u32 a, u32 b)
{
    ppc_put(c, 0x7C100120u | (msr << 21) | ((0x80u >> CX_JIT_CR_MSR) << 12));
    ppc_lwz(c, b, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_GQR0), JR_CPU);
    ppc_put(c, (26u << 26) | (msr << 21) | (a << 16) | CX_MSR_FP); /* xori */
    ppc_rlwinm(c, a, a, 0, 17, 18);
    ppc_or(c, a, a, b);
    ppc_cmpwi(c, CX_JIT_CR_USUAL, a, 0);
}
static void state_all(CxPpcCode *c) /* r0 and r11 */
{
    if (!s_state) return;
    ppc_lwz(c, 0, (s32)offsetof(CxGekko, msr), JR_CPU);
    state_set(c, 0, 0, 11);
}
static u32 not_usual(CxPpcCode *c) { return ppc_bc_fwd(c, 4, CX_JIT_CR_USUAL, PPC_EQ); }
#endif
/* a branch that is taken when the FPU is off */
static u32 fp_is_off(CxPpcCode *c, u32 r)
{
#if CX_JIT_WIDE
    if (s_state) return ppc_bc_fwd(c, 4, CX_JIT_CR_MSR, PPC_EQ);
#endif
    ppc_lwz(c, r, (s32)offsetof(CxGekko, msr), JR_CPU);
    test_mask(c, r + 1, r, CX_MSR_FP);
    return ppc_bc_fwd(c, 12, 0, PPC_EQ);
}
/* and one that is taken in the user's mode */
static u32 is_user(CxPpcCode *c)
{
#if CX_JIT_WIDE
    if (s_state) return ppc_bc_fwd(c, 12, CX_JIT_CR_MSR, PPC_GT);
#endif
    ppc_lwz(c, 4, (s32)offsetof(CxGekko, msr), JR_CPU);
    test_mask(c, 4, 4, CX_MSR_PR);
    return ppc_bc_fwd(c, 4, 0, PPC_EQ);
}
/* the FPU has to be on and GQR0 to be 0. fb: the branches that are taken if not */
static u32 fp_and_gqr0(CxPpcCode *c, u32 *fb)
{
#if CX_JIT_WIDE
    if (s_state)
    {
        fb[0] = not_usual(c);
        return 1;
    }
#endif
    fb[0] = fp_is_off(c, 6);
    ppc_lwz(c, 6, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_GQR0), JR_CPU);
    ppc_cmpwi(c, 0, 6, 0);
    fb[1] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    return 2;
}

static void before_c(CxPpcCode *c)
{
    if (s_down)
    {
        ppc_ld(c, 0, OFF_NEXT, JR_CPU);
        ppc_subf(c, 0, JR_CYC, 0);
        ppc_std(c, 0, OFF_CYCLES, JR_CPU);
        return;
    }
    ppc_std(c, JR_CYC, OFF_CYCLES, JR_CPU);
}
static void clock_after_c(CxPpcCode *c)
{
    if (s_down)
    {
        ppc_ld(c, 0, OFF_CYCLES, JR_CPU);
        ppc_ld(c, JR_CYC, OFF_NEXT, JR_CPU);
        ppc_subf(c, JR_CYC, 0, JR_CYC);
        return;
    }
    ppc_ld(c, JR_CYC, OFF_CYCLES, JR_CPU);
    ppc_ld(c, JR_NEXT, OFF_NEXT, JR_CPU);
}
static void after_c(CxPpcCode *c)
{
    clock_after_c(c);
#if CX_JIT_WIDE
    state_all(c);
#endif
}

enum { EXIT_R3 = 0x80000000u, EXIT_JMP = 0x40000000u }; /* the address is in r3; it is that of a branch, which may look into the table */
static u32 exit_at(u32 e) { return e & ~((u32)EXIT_R3 | (u32)EXIT_JMP); }
/* which word of the stub */
static s32 exit_word(u32 e) { return e & EXIT_JMP ? 2 : e & EXIT_R3 ? 1 : 0; }
#if CX_JIT_WIDE
static u32 exit_jump(const CxJit *j) { return j->fullGen == j->quickGen ? EXIT_JMP : EXIT_R3; }
#else
static u32 exit_jump(const CxJit *) { return EXIT_R3; }
#endif
static void exit_branch(Gen *g, u32 at)
{
    if (g->nExits < sizeof(g->exits) / sizeof(g->exits[0])) g->exits[g->nExits++] = at;
    else g->c.overflow = 1;
}

static void store_cur(Gen *g, u32 tmp);

static void hcr_to_mem(CxPpcCode *c, u32 t1, u32 t2);
static void hcr_from_mem(CxPpcCode *c, u32 t);

static void restore_lr(CxPpcCode *c)
{
    ppc_ld(c, 0, FRAME_LR, 1);
    ppc_mtlr(c, 0);
}

/* the pointer to CxJit, the first argument of nearly all C functions */
static void jit_ptr(CxPpcCode *c, u32 rt)
{
#if CX_JIT_WIDE
    ppc_addi(c, rt, JR_CPU, CX_JIT_BEHIND);
#else
    ppc_mr(c, rt, JR_JIT);
#endif
}

/* r2 and r13 belong to the C code. If registers of the game live in them (keep) they get their values back afterwards */
static void call_fn(CxPpcCode *c, u64 fn, int keep)
{
#if CX_JIT_WIDE
    if (keep)
    {
        ppc_stw(c, 2, FRAME_ABI + 16, 1);
        ppc_stw(c, 13, FRAME_ABI + 20, 1);
    }
    ppc_ld(c, 13, FRAME_ABI + 8, 1);
#endif
#if defined(CX_JIT_ABI_ELFV1)
    ppc_li64(c, 11, fn);
    ppc_ld(c, 0, 0, 11);
    ppc_ld(c, 2, 8, 11);
    ppc_mtctr(c, 0);
#else
    ppc_li32u(c, 12, (u32)fn);
    ppc_mtctr(c, 12);
#endif
    ppc_bctrl(c);
    restore_lr(c);
#if CX_JIT_WIDE
    if (keep)
    {
        ppc_lwz(c, 2, FRAME_ABI + 16, 1);
        ppc_lwz(c, 13, FRAME_ABI + 20, 1);
    }
#else
    (void)keep;
#endif
}

static void call_helper_fn(Gen *g, u32 pc, u64 fn)
{
    CxPpcCode *c = &g->c;
    store_cur(g, 12);
    if (g->hcr) hcr_to_mem(c, 0, 12);
    before_c(c);
    jit_ptr(c, 3);
    ppc_li32u(c, 4, pc);
    ppc_li(c, 5, (s32)g->insn);
    call_fn(c, fn, 0); /* all registers of the game are in memory */
    after_c(c);
    if (g->hcr) hcr_from_mem(c, 0);
    ppc_cmpwi(c, 0, 3, 0);
}

static void call_c_kind(Gen *g, const void *fn, int pure)
{
    CxPpcCode *c = &g->c;
    pure = pure && g->j->pureC;
    if (g->hcr && pure) ppc_put(c, 0x4C000000u | (2u << 23) | (1u << 18));
    else if (g->hcr)
    {
        ppc_put(c, 0x7C000026u | (0u << 21) | (1u << 20) | (0x40u << 12));
        ppc_stw(c, 0, (s32)JOFF(slowCr), JR_JIT);
    }
    if (!pure) before_c(c);
    call_fn(c, (u64)(uintptr_t)fn, 1);
    if (!pure) after_c(c);
    if (g->hcr && pure) ppc_put(c, 0x4C000000u | (1u << 23) | (2u << 18));
    else if (g->hcr)
    {
        ppc_lwz(c, 0, (s32)JOFF(slowCr), JR_JIT);
        ppc_put(c, 0x7C100120u | (0u << 21) | (0x40u << 12));
    }
}

static void call_c(Gen *g, const void *fn) { call_c_kind(g, fn, 0); }

static void guards_reset(Gen *g);

static void emit_interp_fn(Gen *g, u64 fn);
static void emit_interp(Gen *g) { emit_interp_fn(g, helper_addr()); }

static void fprf_host_to_shadow(CxPpcCode *c)
{
    ppc_put(c, (63u << 26) | (0u << 21) | (583u << 1));
    ppc_stfd(c, 0, (s32)JOFF(fpScratch), JR_JIT);
    ppc_lwz(c, 5, (s32)JOFF(fpScratch) + 4, JR_JIT);
    ppc_rlwinm(c, 5, 5, 0, 15, 19);
    ppc_stw(c, 5, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_FPRF_SHADOW), JR_CPU);
}

static void fprf_shadow_to_host(CxPpcCode *c)
{
    ppc_lwz(c, 5, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_FPRF_SHADOW), JR_CPU);
    ppc_stw(c, 5, (s32)JOFF(fpScratch) + 4, JR_JIT);
    ppc_lfd(c, 0, (s32)JOFF(fpScratch), JR_JIT);
    ppc_put(c, (63u << 26) | (0x18u << 17) | (0u << 11) | (711u << 1));
}

static void emit_interp_fn(Gen *g, u64 fn)
{
    u32 iop = g->words[g->insn], fpOp = g_cxFprf && g->j->sys->cpu.fastFpu && ((iop >> 26) == 4 || (iop >> 26) == 59 || (iop >> 26) == 63);
    rc_flush(g);
    rc_reset_pins(g);
    g->fdup = 0;
    g->kmask = 0;
    guards_reset(g);
    g->single = 0;
    g->nFwd = 0;
    g->fwdHave = 0;
    g->lrKnown = 0;
    add_cycles(g, (s32)g->pending);
    g->pending = 0;
    if (fpOp) fprf_host_to_shadow(&g->c);
    call_helper_fn(g, g->pc, fn);
    if (fpOp) fprf_shadow_to_host(&g->c);
    rc_reload_pins(g);
    exit_branch(g, ppc_bc_fwd(&g->c, 4, 0, PPC_EQ));
}

static void link_data(Gen *g, u32 pc);
#if CX_JIT_WIDE
static void link_far(Gen *g, u32 pc);
#endif

static void emit_ret_lookup(Gen *g)
{
    CxPpcCode *c = &g->c;
    u32 miss[2], k;
    static_assert(CX_JIT_RET_SIZE == 16384, "emit_ret_lookup masks 14 bits");
    ppc_rlwinm(c, 8, 3, 2, 14, 27);
    load_ptr(c, 9, (s32)JOFF(retTab), JR_JIT);
    ppc_add(c, 9, 9, 8);
    ppc_lwz(c, 10, 0, 9);
    ppc_lwz(c, 11, 4, 9);
#if defined(CX_JIT_ABI_XBOX)
    ppc_lwz(c, 12, 12, 9);
#else
    ppc_ld(c, 12, 8, 9);
#endif
    ppc_lwz(c, 0, (s32)JOFF(fullGen), JR_JIT);
    ppc_cmplw(c, 0, 10, 3);
    miss[0] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_cmplw(c, 0, 11, 0);
    miss[1] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    if (g->j->linkProf)
    {
        ppc_ld(c, 11, (s32)JOFF(retRun), JR_JIT);
        ppc_addi(c, 11, 11, 1);
        ppc_std(c, 11, (s32)JOFF(retRun), JR_JIT);
    }
    ppc_mtlr(c, 12);
    ppc_blr(c);
    for (k = 0; k < 2; k++) ppc_patch_here(c, miss[k]);
    if (g->j->linkProf)
    {
        ppc_ld(c, 11, (s32)JOFF(retRun) + 8, JR_JIT);
        ppc_addi(c, 11, 11, 1);
        ppc_std(c, 11, (s32)JOFF(retRun) + 8, JR_JIT);
    }
}

static void note_late_ret(Gen *g)
{
    u32 k;
    if (!g->lrKnown || !g->j->retStack || g->j->noChain) return;
    for (k = 0; k < g->nLate; k++)
        if (g->latePc[k] == g->lrConst) return;
    if (g->nLate < sizeof(g->latePc) / sizeof(g->latePc[0])) g->latePc[g->nLate++] = g->lrConst;
}

static void exit_to_reg_ret(Gen *g, u32 reg, int ret)
{
    CxPpcCode *c = &g->c;
    s32 off;
    note_late_ret(g);
    rc_store_dirty(g, &g->rs);
    add_cycles(g, (s32)g->pending);
    if (reg != 3) ppc_mr(c, 3, reg);
    if (g->j->noChain)
    {
        ppc_stw(c, 3, OFF_PC, JR_CPU);
        exit_branch(g, ppc_b_fwd(c) | EXIT_R3);
        return;
    }
    if (g->j->dense & CX_JIT_DENSE_ICXOR)
        ppc_put(c, CX_JIT_IC_XORIS);
    else
    {
        ppc_lis(c, 0, 0);
        ppc_ori(c, 0, 0, 0);
    }
    ppc_put(c, CX_JIT_IC_UNSET);
    if (ret && g->j->retStack)
    {
        u32 miss = ppc_bc_fwd(c, 4, 0, PPC_EQ);
        off = (s32)((u8 *)g->j->rtLinkReq - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000001u | ((u32)off & 0x03FFFFFCu));
        link_data(g, CX_JIT_LINK_PC_R3);
        ppc_patch_here(c, miss);
        emit_ret_lookup(g);
        exit_branch(g, ppc_b_fwd(c) | exit_jump(g->j));
        return;
    }
    if (g->j->polyIC && g->nPoly < sizeof(g->polyBne) / sizeof(g->polyBne[0]))
    {
        g->polyBne[g->nPoly] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
        g->polyRec[g->nPoly++] = g->nLinkRec;
    }
    else if (g->j->diag)
    {
        u32 miss = ppc_bc_fwd(c, 4, 0, PPC_EQ), over;
        off = (s32)((u8 *)g->j->rtLinkReq - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000001u | ((u32)off & 0x03FFFFFCu));
        link_data(g, CX_JIT_LINK_PC_R3);
        over = ppc_b_fwd(c);
        ppc_patch_here(c, miss);
        ppc_ld(c, 11, (s32)JOFF(icMiss), JR_JIT);
        ppc_addi(c, 11, 11, 1);
        ppc_std(c, 11, (s32)JOFF(icMiss), JR_JIT);
        exit_branch(g, ppc_b_fwd(c) | EXIT_R3);
        ppc_patch_here(c, over);
        return;
    }
    else exit_branch(g, ppc_bc_fwd(c, 4, 0, PPC_EQ) | exit_jump(g->j));
#if CX_JIT_WIDE
    if (g->farLinks && !g->callExit)
    {
        link_far(g, CX_JIT_LINK_PC_R3);
        return;
    }
#endif
    off = (s32)((u8 *)g->j->rtLinkReq - (u8 *)(c->buf + c->pos));
    ppc_put(c, 0x48000001u | ((u32)off & 0x03FFFFFCu));
    link_data(g, CX_JIT_LINK_PC_R3);
}

static void exit_to_reg(Gen *g, u32 reg) { exit_to_reg_ret(g, reg, 0); }

static void note_late_ret(Gen *g);

static u32 s_passNSeg, s_passSegPc[CX_JIT_MAX_SEG], s_passSegPhys[CX_JIT_MAX_SEG], s_passSegLen[CX_JIT_MAX_SEG];

void cx_jit_dead_regs(int (*word)(void *ctx, u32 pc, u32 *op), void *ctx, u32 pc, u32 *gdead, u32 *f0dead, u32 *f1dead)
{
    u32 gr = 0, gw = 0, f0r = 0, f0w = 0, f1r = 0, f1w = 0, k;
    for (k = 0; k < 32; k++, pc += 4)
    {
        u32 op, o, d, a, b, cc, x, ra0, rd = 0, wr = 0, frd = 0, fw0 = 0, fw1 = 0;
        if (!word(ctx, pc, &op)) break;
        o = op >> 26; d = (op >> 21) & 31; a = (op >> 16) & 31; b = (op >> 11) & 31; cc = (op >> 6) & 31; x = (op >> 1) & 0x3FF;
        ra0 = a ? bit32(a) : 0u;
        switch (o)
        {
        case 14: case 15: rd = ra0; wr = bit32(d); break;
        case 7: case 8: case 12: case 13: rd = bit32(a); wr = bit32(d); break;
        case 10: case 11: rd = bit32(a); break;
        case 20: rd = bit32(d) | bit32(a); wr = bit32(a); break;
        case 21: case 24: case 25: case 26: case 27: case 28: case 29: rd = bit32(d); wr = bit32(a); break;
        case 32: case 34: case 40: case 42: rd = ra0; wr = bit32(d); break;
        case 33: case 35: case 41: case 43: rd = bit32(a); wr = bit32(d) | bit32(a); break;
        case 36: case 38: case 44: rd = ra0 | bit32(d); break;
        case 37: case 39: case 45: rd = bit32(a) | bit32(d); wr = bit32(a); break;
        case 48: rd = ra0; fw0 = fw1 = bit32(d); break;
        case 50: rd = ra0; fw0 = bit32(d); break;
        case 49: rd = bit32(a); wr = bit32(a); fw0 = fw1 = bit32(d); break;
        case 51: rd = bit32(a); wr = bit32(a); fw0 = bit32(d); break;
        case 56: rd = ra0; fw0 = fw1 = bit32(d); break;
        case 57: rd = bit32(a); wr = bit32(a); fw0 = fw1 = bit32(d); break;
        case 52: case 54: case 60: rd = ra0; frd = bit32(d); break;
        case 53: case 55: case 61: rd = bit32(a); wr = bit32(a); frd = bit32(d); break;
        case 59: frd = bit32(a) | bit32(b) | bit32(cc); fw0 = fw1 = bit32(d); break;
        case 4:
#if CX_JIT_WIDE
            if ((x & 0x1F) == 6 || (x & 0x1F) == 7 || x == 1014) goto stop; /* psq_lx, psq_stx and dcbz_l read general registers, and what a store has in d is not written */
#else
            if ((op & 0x3F) == 6 || (op & 0x3F) == 7 || (op & 0x3F) == 38 || (op & 0x3F) == 39) goto stop;
#endif
            frd = bit32(a) | bit32(b) | bit32(cc);
            if (x == 0 || x == 32 || x == 64 || x == 96) break;
            fw0 = fw1 = bit32(d);
            break;
        case 63:
            if (x == 0 || x == 32 || x == 64) { frd = bit32(a) | bit32(b); break; }
            if (x == 583 || x == 711 || x == 70 || x == 38 || x == 134) goto stop;
            frd = bit32(a) | bit32(b) | bit32(cc);
            fw0 = bit32(d);
            if (x == 12) fw1 = bit32(d);
            break;
        case 31:
            switch (x)
            {
            case 266: case 40: case 8: case 10: case 138: case 136: case 235: case 75: case 11: case 491: case 459:
                rd = bit32(a) | bit32(b); wr = bit32(d); break;
            case 28: case 60: case 444: case 124: case 316: case 284: case 412: case 476: case 24: case 536: case 792:
                rd = bit32(d) | bit32(b); wr = bit32(a); break;
            case 824: case 26: case 954: case 922: rd = bit32(d); wr = bit32(a); break;
            case 0: case 32: rd = bit32(a) | bit32(b); break;
            case 23: case 87: case 279: case 534: case 790: rd = ra0 | bit32(b); wr = bit32(d); break;
            case 151: case 215: case 407: rd = ra0 | bit32(b) | bit32(d); break;
            case 535: rd = ra0 | bit32(b); fw0 = fw1 = bit32(d); break;
            case 599: rd = ra0 | bit32(b); fw0 = bit32(d); break;
            case 663: case 727: rd = ra0 | bit32(b); frd = bit32(d); break;
            case 339: wr = bit32(d); break;
            case 467: rd = bit32(d); break;
            case 104: rd = bit32(a); wr = bit32(d); break;
            default: goto stop;
            }
            break;
        default: goto stop;
        }
        gr |= rd & ~gw;
        gw |= wr;
        f0r |= frd & ~f0w;
        f1r |= frd & ~f1w;
        f0w |= fw0;
        f1w |= fw1;
    }
stop:
    *gdead = gw & ~gr;
    *f0dead = f0w & ~f0r;
    *f1dead = f1w & ~f1r;
}

static int pass_word(void *ctx, u32 pc, u32 *op)
{
    const u8 *ram = (const u8 *)ctx;
    u32 k;
    for (k = 0; k < s_passNSeg; k++)
        if (pc - s_passSegPc[k] < 4 * s_passSegLen[k])
        {
            *op = cx_load_be32(ram + s_passSegPhys[k] + (pc - s_passSegPc[k]));
            return 1;
        }
    return 0;
}

static void exit_to(Gen *g, u32 target)
{
    CxPpcCode *c = &g->c;
    s32 off;
    note_late_ret(g);
    if (g->j->noChain)
    {
        ppc_li32u(c, 3, target);
        exit_to_reg(g, 3);
        return;
    }
    if (g->j->deadWb && s_passNSeg && g->stdMap)
    {
        u32 gd, f0d, f1d, k, r, m = g->rs.dirty & ~g->j->pinMask, fm = g->rs.fdirty & ~g->j->fpinMask;
        u64 skip = 0;
        if (m | fm)
        {
            cx_jit_dead_regs(pass_word, g->j->sys->bus.ram, target, &gd, &f0d, &f1d);
            if (fm)
                for (r = 0; r < 32 && (f0d | f1d); r++, f0d >>= 1, f1d >>= 1)
                {
                    if (f0d & 1) skip |= bit64(2 * r);
                    if (f1d & 1) skip |= bit64(2 * r + 1);
                }
            for (k = 0; k < RC_COUNT && m; k++, m >>= 1)
                if ((m & 1) && !(g->rs.guest[k] < 32 && (gd & bit32((u32)g->rs.guest[k])))) ppc_stw(c, RCH(k), rc_off(g->rs.guest[k]), JR_CPU);
            for (k = 0; k < FC_COUNT && fm; k++, fm >>= 1)
                if (fm & 1) fc_store(c, FC_FIRST + k, g->rs.fguest[k], skip);
        }
        g->j->stats.deadWbExits++;
    }
    else
    rc_store_dirty(g, &g->rs);
    add_cycles(g, (s32)g->pending);
#if CX_JIT_WIDE
    if (g->farLinks && !g->callExit)
    {
        link_far(g, target);
        return;
    }
#endif
    off = (s32)((u8 *)g->j->rtLinkReq - (u8 *)(c->buf + c->pos));
    ppc_put(c, 0x48000001u | ((u32)off & 0x03FFFFFCu));
    link_data(g, target);
}

static void emit_return_point(Gen *g, u32 retPc)
{
    RegState saved = g->rs;
    u32 pending = g->pending;
    if (g->nRet >= sizeof(g->retPc) / sizeof(g->retPc[0])) return;
    g->retPc[g->nRet] = retPc;
    g->retAt[g->nRet++] = g->c.pos;
    rc_reset_pins(g);
    g->pending = 0;
    exit_to(g, retPc);
    g->rs = saved;
    g->pending = pending;
}

#if CX_JIT_WIDE
static u32 s_cut; /* so many instructions the block will have at most: the game has never gone further. 0: nothing is known */
#endif

static void link_data(Gen *g, u32 pc)
{
    const s8 *in = g->rs.guest;
    u32 k;
    Gen::LinkRec *r;
    if (g->nLinkRec >= sizeof(g->linkRec) / sizeof(g->linkRec[0]))
    {
        g->c.overflow = 1;
        return;
    }
    r = &g->linkRec[g->nLinkRec++];
    r->at = g->c.pos;
    r->w[CX_JIT_LINK_PC] = pc;
#if CX_JIT_WIDE
    r->far = 0;
    r->w[CX_JIT_LINK_KIND] = (g->callExit ? 0xFEF00000u : 0xFFF00000u) | (g->note & 0xFFFFF); /* no way out of a trace: those have its number here, see cx_jit_t2_way_in(). Which instruction it belongs to */
    r->w[CX_JIT_LINK_HELD] = 0;
    for (k = RC_COUNT - 4; k < RC_COUNT; k++) r->w[CX_JIT_LINK_HELD] |= (u32)(u8)in[k] << (24 - 8 * (k & 3));
    for (k = 0; k < RC_COUNT; k++)
        if (g->j->pinMask >> k & 1 && in[k] != g->j->pin[k]) g->c.overflow = 1; /* never */
    r->w[CX_JIT_LINK_BLK] = (u32)((const u8 *)g->blk - (const u8 *)g->j->blocks);
#else
    static_assert(CX_JIT_LINK_BLK % 2 == 0, "the block's address is loaded as a whole");
    for (k = 0; k < CX_JIT_LINK_PC; k++) r->w[k] = 0;
    for (k = 0; k <= RC_COUNT; k++)
        r->w[k / 4] |= (k < RC_COUNT ? (u32)(u8)in[k] : g->callExit ? 0xFEu : 0xFFu) << (24 - 8 * (k & 3));
    r->w[CX_JIT_LINK_BLK] = (u32)((u64)(uintptr_t)g->blk >> 32);
    r->w[CX_JIT_LINK_BLK + 1] = (u32)(uintptr_t)g->blk;
#endif
    ppc_put(&g->c, 0);
}

#if CX_JIT_WIDE
/* A way out is a call of rtLinkReq with the place of its data behind it, and the call becomes the jump to the next block. In a block that lies apart from what hardly ever
   runs there is only a jump, first to those two words, which are in the cold memory in front of the data. See cx_jit_site_jump() */
static void link_far(Gen *g, u32 pc)
{
    const u32 n = g->nLinkRec;
    link_data(g, pc);
    if (g->nLinkRec > n) g->linkRec[n].far = 1;
}

/* The ways out of a block: 0 to 6 are the jumps of its first conditional branches, 7 is all the others, above all the one behind the last instruction. The bits of s_ways: the
   game has taken it before, or nothing is known */
static u32 s_ways;
static u32 s_bMain, s_bMainEnd, s_bOut, s_bOutEnd; /* places in the code memory, see block_room() */
static int way_never(u32 note) { return !(s_ways >> (note >> 8 & 7) & 1); }
#endif

static void store_cur(Gen *g, u32 tmp)
{
#if defined(CX_JIT_ABI_XBOX)
    ppc_li32u(&g->c, tmp, (u32)(uintptr_t)g->blk);
#else
    ppc_li64(&g->c, tmp, (u64)(uintptr_t)g->blk);
#endif
    store_ptr(&g->c, tmp, (s32)JOFF(cur), JR_JIT);
}

static void hcr_to_mem(CxPpcCode *c, u32 t1, u32 t2)
{
    ppc_put(c, 0x7C000026u | (t1 << 21) | (1u << 20) | (0x40u << 12));
    ppc_rlwinm(c, t1, t1, 4, 0, 3);
    ppc_lwz(c, t2, (s32)offsetof(CxGekko, cr), JR_CPU);
    ppc_rlwimi(c, t2, t1, 0, 0, 3);
    ppc_stw(c, t2, (s32)offsetof(CxGekko, cr), JR_CPU);
}
static void hcr_from_mem(CxPpcCode *c, u32 t)
{
    ppc_lwz(c, t, (s32)offsetof(CxGekko, cr), JR_CPU);
    ppc_rlwinm(c, t, t, 28, 0, 31);
    ppc_put(c, 0x7C100120u | (t << 21) | (0x40u << 12));
}

static void cr_field_insert(Gen *g, u32 crf)
{
    CxPpcCode *c = &g->c;
    u32 sh = crf * 4, cr;
    ppc_rlwinm(c, 11, rc_reg(g, G_XER), 1, 31, 31);
    ppc_or(c, 12, 12, 11);
    cr = rc_reg(g, G_CR);
    ppc_rlwimi(c, cr, 12, (28 - sh) & 31, sh, sh + 3);
    rc_dirty(g, cr);
    g->fusePc = g->pc + 4;
    g->fuseField = crf;
}

static void cr_field_from_ext(Gen *g, u32 crf)
{
    CxPpcCode *c = &g->c;
    ppc_subf(c, 0, 12, 11);
    ppc_subf(c, 12, 11, 12);
    ppc_sradi(c, 0, 0, 63);
    ppc_sradi(c, 12, 12, 63);
    ppc_rlwinm(c, 0, 0, 0, 29, 30);
    ppc_rlwinm(c, 12, 12, 0, 30, 30);
    ppc_add(c, 12, 0, 12);
    ppc_addi(c, 12, 12, 2);
    cr_field_insert(g, crf);
}

static void emit_compare(Gen *g, u32 crf, u32 ra, int useImm, u32 rb, u32 imm, int logical)
{
    CxPpcCode *c = &g->c;
    if (g->hcr && crf == 0)
    {
        if (logical && useImm) ppc_cmplwi(c, 1, ra, imm & 0xFFFF);
        else if (logical) ppc_cmplw(c, 1, ra, rb);
        else if (useImm) ppc_cmpwi(c, 1, ra, (s32)(s16)imm);
        else ppc_cmpw(c, 1, ra, rb);
        g->fusePc = 0;
        return;
    }
    if (useImm && !(imm & 0xFFFF))
    {
        if (logical) ppc_cmplwi(c, 0, ra, 0);
        else ppc_cmpwi(c, 0, ra, 0);
        ppc_put(c, (31u << 26) | (ra << 21) | (12u << 16) | (26u << 1));
        ppc_rlwinm(c, 12, 12, 28, 30, 30);
        if (logical)
            ppc_subfic(c, 12, 12, 4);
        else
        {
            ppc_rlwinm(c, 0, ra, 3, 29, 29);
            ppc_subf(c, 12, 12, 0);
            ppc_addi(c, 12, 12, 4);
        }
        cr_field_insert(g, crf);
        return;
    }
    if (logical)
    {
        if (useImm) ppc_cmplwi(c, 0, ra, imm);
        else ppc_cmplw(c, 0, ra, rb);
        ppc_clrldi(c, 11, ra, 32);
        if (useImm && (imm & 0xFFFF) < 0x8000) ppc_li(c, 12, (s32)(imm & 0xFFFF));
        else if (useImm)
        {
            ppc_li(c, 12, 0);
            ppc_ori(c, 12, 12, imm & 0xFFFF);
        }
        else ppc_clrldi(c, 12, rb, 32);
    }
    else
    {
        if (useImm) ppc_cmpwi(c, 0, ra, (s32)(s16)imm);
        else ppc_cmpw(c, 0, ra, rb);
        ppc_extsw(c, 11, ra);
        if (useImm) ppc_li(c, 12, (s32)(s16)imm);
        else ppc_extsw(c, 12, rb);
    }
    cr_field_from_ext(g, crf);
}

static void update_cr0(Gen *g, u32 reg)
{
    emit_compare(g, 0, reg, 1, 0, 0, 0);
}

static void load_ca(Gen *g, u32 rt)
{
    ppc_rlwinm(&g->c, rt, rc_reg(g, G_XER), 3, 31, 31);
}

static void store_ca_from_sum(Gen *g, u32 reg)
{
    CxPpcCode *c = &g->c;
    u32 x;
    ppc_rldicl(c, 6, reg, 32, 63);
    x = rc_reg(g, G_XER);
    ppc_rlwimi(c, x, 6, 29, 2, 2);
    rc_dirty(g, x);
}

static void store_ca_from_host(Gen *g)
{
    CxPpcCode *c = &g->c;
    u32 x;
    ppc_put(c, 0x7CC102A6u);
    ppc_rlwinm(c, 6, 6, 3, 31, 31);
    x = rc_reg(g, G_XER);
    ppc_rlwimi(c, x, 6, 29, 2, 2);
    rc_dirty(g, x);
}

enum { FM_AT = 0x80000000u };

static int ck(const Gen *g)
{
    int m = g->j->checkStores;
    return m == 1 || (m == 2 && cx_jit_ck_site(g->j, g->pc));
}

/* Behind the branch register r of the game is an address of MEM1, through one of its two windows. Without page tables nobody has anything at 0x40000000, with them somebody may */
static u32 not_mem1(Gen *g, u32 r)
{
    CxPpcCode *c = &g->c;
    if (CX_JIT_WIDE && g->j->vmMode)
    {
        ppc_rlwinm(c, 0, r, 0, 2, 0); /* 0xC0000000 like 0x80000000 */
        ppc_lis(c, 4, (s32)0xFFFF8200);
        ppc_cmpw(c, 0, 0, 4);
        return ppc_bc_fwd(c, 4, 0, PPC_LT);
    }
    test_mask(c, 0, r, 0x3E000000u);
    return ppc_bc_fwd(c, 4, 0, PPC_EQ);
}

static Slow *add_slow(Gen *g, u32 at);
static u32 fast_translate(Gen *g, int store, u32 *slow2, int allowFm)
{
    CxPpcCode *c = &g->c;
    u32 at;
    if (g->fm && allowFm)
    {
        at = c->pos | FM_AT;
        fm_off(c, 4, 3);
    }
    else if (g->stdMap && g->j->vmMode && g->j->vmTab &&
             (g->j->vmInline == 1 || (g->j->vmInline == 2 && g->codeVm && g->accRa != 1) ||
              (g->j->vmInline == 3 && g->fmBlock && !g->fm)))
    {
        ppc_rlwinm(c, 0, 3, 0, 20, 31);
        ppc_cmplwi(c, 0, 0, 0xFF8);
        add_slow(g, ppc_bc_fwd(c, 12, 0, PPC_GT));
        load_ptr(c, 4, (s32)JOFF(vmTab), JR_JIT);
        ppc_rlwinm(c, 0, 3, 22, 10, 29);
        ppc_lwzx(c, 4, 4, 0);
        if (store) ppc_rlwinm(c, 0, 4, 0, 31, 31);
        ppc_cmplwi(c, 0, store ? 0 : 4, 0);
        at = ppc_bc_fwd(c, 12, 0, PPC_EQ);
        ppc_rlwimi(c, 4, 3, 0, 20, 31);
        g->l1Kind = 1;
        g->l1Store = store;
        g->l1At = at;
        g->l1Join = c->pos;
    }
    else if (g->stdMap && !g_cxWii)
    {
        at = not_mem1(g, 3);
        ppc_rlwinm(c, 4, 3, 0, 7, 31);
        g->l1Kind = 1;
        g->l1Store = store;
        g->l1At = at;
        g->l1Join = c->pos;
    }
    else
    {
    ppc_rlwinm(c, 4, 3, 17, 15, 29);
    if (CX_JIT_WIDE || g->j->r1hOn)
    {
        load_ptr(c, 0, (s32)JOFF(fastPage), JR_JIT);
        ppc_lwzx(c, 4, 4, 0);
    }
    else
    ppc_lwzx(c, 4, JR_FAST, 4);
    ppc_cmplwi(c, 0, 4, 0);
    at = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_rlwimi(c, 4, 3, 0, 15, 31);
    }
    *slow2 = 0xFFFFFFFFu;
    if (store && ck(g))
    {
        ppc_rlwinm(c, 6, 4, 28, line_mb(), 30);
        load_ptr(c, 7, (s32)JOFF(codeMap), JR_JIT);
        ppc_lhzx(c, 6, 7, 6);
        ppc_cmpwi(c, 0, 6, 0);
        *slow2 = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    }
    return at;
}

static void card_mark(Gen *g, u32 ea, s32 off)
{
    CxPpcCode *c = &g->c;
    if (!g->j->cardOn) return;
    if (off)
    {
        ppc_addi(c, 0, ea, off);
        ea = 0;
    }
    ppc_rlwinm(c, 0, ea, 21, 18, 30);
    ppc_oris(c, 0, 0, (u32)CX_CARD_OFF >> 16);
    if (s_ram8) c->overflow = 1; /* r0 is no base register, and nobody needs both */
    ppc_sthx(c, 0, JR_RAM, 0);
}

static Slow *add_slow(Gen *g, u32 at)
{
    Slow *s = &g->slow[g->nSlow ? g->nSlow - 1 : 0];
    if (at == 0xFFFFFFFFu) return s;
    if (g->nSlow >= MAX_SLOW)
    {
        g->c.overflow = 1;
        return s;
    }
    s = &g->slow[g->nSlow];
    memset(s, 0, sizeof(*s));
    if (g->j->hintSlow && !(at & FM_AT) && at < g->c.cap && (g->c.buf[at] >> 26) == 16)
    {
        u32 w = g->c.buf[at], bo = (w >> 21) & 31;
        if (bo == 4 || bo == 12) g->c.buf[at] = (w & ~(31u << 21)) | ((bo | 2u) << 21);
    }
    s->branchAt = at & ~FM_AT;
    s->fm = (at & FM_AT) != 0;
    s->pc = s->gpc = g->pc;
    s->pending = g->pending;
    s->index = g->insn;
    s->atBranch = g->rs;
    s->in = s->out = s->fin = s->fout = ~0ull;
    s->eaReg = -1;
#if CX_JIT_WIDE
    if (g->wfOn) /* the C code gets the FIFO as it is at this instruction, so the rest of this piece of code cannot go on with it */
    {
        s->wf = 1;
        s->wfOff = g->wfOff;
        s->wfFrom = g->wfQ;
        s->wfTo = g->nWfq;
        s->leaveAfter = 1;
        g->slowWords += 6 + 2 * (s->wfTo - s->wfFrom);
    }
#endif
    if (g->l1Kind && at == g->l1At)
    {
        s->l1Kind = g->l1Kind;
        s->l1Store = g->l1Store;
        s->l1Join = g->l1Join;
        s->l1Reg = g->l1Reg;
        g->slowWords += 8;
        g->l1Kind = 0;
    }
    g->slowWords += 6 + CX_SLOW_DESC_WORDS;
#if CX_JIT_WIDE
    if (g->fmBlock && !g->fm) g->slowWords += LIGHT_WORDS;
#endif
    g->nSlow++;
    return s;
}

static void add_slow_exit(Gen *g, u32 at)
{
    add_slow(g, at);
    g->slow[g->nSlow - 1].exitAfter = 1;
}

static void guards_reset(Gen *g)
{
    g->fpOk = g->fpscrOk = g->lsqeOk = 0;
    g->gqrOk = 0;
    g->hpGuest = -1;
#if CX_JIT_WIDE
    sym_reset(g);
#endif
}

static void add_slow_io(Gen *g, u32 at, u32 size, u32 hi, u32 lo)
{
    add_slow(g, at);
    g->slow[g->nSlow - 1].ioSize = size;
    g->slow[g->nSlow - 1].ioHi = hi;
    g->slow[g->nSlow - 1].ioLo = lo;
    g->slowWords += STORE_STUB_WORDS;
}

static void set_resume(Gen *g, u32 firstSlow)
{
    Slow *s = &g->slow[firstSlow], *end = &g->slow[g->nSlow];
    for (; s < end; s++)
    {
        s->resumeAt = g->c.pos;
        s->atResume = g->rs;
    }
}

static void gp_regs(u32 op, u32 *rd, u32 *wr);
static int is_block_end(u32 op);

static void add_tail_exit(Gen *g, u32 at, u32 target, int indirect);

static void hp_prefetch(Gen *g, u32 ra, s32 imm)
{
    CxPpcCode *c = &g->c;
    s32 done[8];
    u32 nd = 0, i, k;
    if (!g->fw) return;
    done[nd++] = imm >> 7;
    for (i = g->insn + 1; i < g->fwLen && nd <= g->j->dataPrefetch; i++)
    {
        u32 op = g->fw[i], pri = op >> 26, a = (op >> 16) & 31, rd, wr;
        s32 d = 0x7FFFFFFF;
        if (is_block_end(op)) break;
        if (a == ra)
        {
            if ((pri >= 32 && pri <= 55) || pri == 46 || pri == 47) d = (s32)(s16)(op & 0xFFFF);
            else if (pri == 56 || pri == 57 || pri == 60 || pri == 61) d = (s32)(op << 20) >> 20;
        }
        if (d != 0x7FFFFFFF)
        {
            for (k = 0; k < nd && done[k] != (d >> 7); k++) {}
            if (k == nd)
            {
                done[nd++] = d >> 7;
                ppc_li(c, 0, d);
                ppc_dcbt(c, JR_HP, 0);
            }
        }
        gp_regs(op, &rd, &wr);
        if ((wr >> ra) & 1) break;
    }
}

static u32 hp_base(Gen *g, u32 ra, s32 imm)
{
    CxPpcCode *c = &g->c;
    /* the mask test knows MEM1 only; the page table knows both banks, and half of what a Wii game touches is in MEM2 */
    const int maskTest = g->stdMap && !g_cxWii;
    u32 rb = src_reg(g, ra), at;
    Slow *s;
    g->hpAdded = 1;
    g->hpReg = JR_HP;
    if (ra == 1 && g->r1hKeep && g->fm)
    {
        g->hpReg = JR_R1H;
        s = add_slow(g, c->pos | FM_AT);
        s->eaReg = (s32)rb;
        s->eaOff = imm;
        return rb;
    }
    if ((s32)ra == g->hpGuest && g->j->noHpStores)
    {
        g->hpAdded = 0;
        return rb;
    }
    if ((s32)ra == g->hpGuest)
    {
        ppc_cmpwi(c, 0, JR_HP, 0);
        at = ppc_bc_fwd(c, 12, 0, PPC_EQ);
        s = add_slow(g, at);
        s->eaReg = (s32)rb;
        s->eaOff = imm;
        return rb;
    }
    for (at = g->insnSlow; at < g->nSlow; at++)
    {
        g->slow[at].zeroHp = 1;
        g->slow[at].leaveAfter = g->j->noHpStores;
    }
    if (g->fm)
    {
        u32 site = c->pos;
        fm_off(c, 4, rb);
        ram_add(c, JR_HP, 4);
        if (g->j->dataPrefetch) hp_prefetch(g, ra, imm);
        s = add_slow(g, site | FM_AT);
        s->eaReg = (s32)rb;
        s->eaOff = imm;
        s->zeroHp = 1;
        s->leaveAfter = g->j->noHpStores;
        g->hpGuest = (s32)ra;
        return rb;
    }
    if (maskTest) at = not_mem1(g, rb);
    else
    {
    ppc_rlwinm(c, 4, rb, 17, 15, 29);
    if (CX_JIT_WIDE || g->j->r1hOn)
    {
        load_ptr(c, 0, (s32)JOFF(fastPage), JR_JIT);
        ppc_lwzx(c, 4, 4, 0);
    }
    else
    ppc_lwzx(c, 4, JR_FAST, 4);
    ppc_cmplwi(c, 0, 4, 0);
    at = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    }
    s = add_slow(g, at);
    s->eaReg = (s32)rb;
    s->eaOff = imm;
    s->zeroHp = 1;
    s->leaveAfter = g->j->noHpStores;
    if (maskTest) ppc_rlwinm(c, 4, rb, 0, 7, 31);
    else ppc_rlwimi(c, 4, rb, 0, 15, 31);
    ram_add(c, JR_HP, 4);
    if (g->j->dataPrefetch) hp_prefetch(g, ra, imm);
    if (maskTest)
    {
        s->l1Kind = 2;
        s->l1Join = c->pos;
        s->l1Reg = rb;
        g->slowWords += 8;
    }
    g->hpGuest = (s32)ra;
    return rb;
}

static int hp_ok(u32 ra, int indexed, int update) { return ra != 0 && !indexed && !update; }
static int hp_use(const Gen *g, u32 ra, int indexed, int update)
{
    if (CX_JIT_WIDE && g->fmBlock) return 0; /* JR_HP belongs to w_base there */
    return hp_ok(ra, indexed, update) && (!g->j->vmMode || g->j->vmKeepHp);
}

#if CX_JIT_WIDE
/* Where register ra of the game plus imm points to: a host register and what to add to it */
static u32 w_base(Gen *g, u32 ra, s32 imm, s32 *disp)
{
    static const u8 reg[2] = { JR_HP, JR_RAM };
    u32 id, off, k;
    if (ra == 1 && g->r1hKeep)
    {
        *disp = imm;
        return src_reg(g, 1);
    }
    sym_get(g, ra, &id, &off);
    for (k = 0; k < 2; k++)
    {
        const s32 d = (s32)(off + (u32)imm - (u32)g->kn.hpOff[k]);
        if (g->kn.hpId[k] != id || d < -32768 || d > 32760) continue; /* the last of two floats has to be in reach as well */
        *disp = d;
        g->hpUsed[k] = ++g->tick;
        return reg[k];
    }
    k = g->hpUsed[1] < g->hpUsed[0];
    ppc_rlwimi(&g->c, reg[k], src_reg(g, ra), 0, 2, 31);
    g->kn.hpId[k] = (u16)id;
    g->kn.hpOff[k] = (s32)off;
    g->hpUsed[k] = ++g->tick;
    *disp = imm;
    return reg[k];
}

struct Ea
{
    u32 base;    /* host register */
    s32 disp;
    u32 guest;   /* the address for the slow path: this register of the game plus off; 0: it is in r3 */
    s32 off;
    u32 id;      /* number of the value in r3 */
};

static void w_ea(Gen *g, u32 ra, int indexed, u32 rbOrImm, Ea *e)
{
    CxPpcCode *c = &g->c;
    static const u8 reg[2] = { JR_HP, JR_RAM };
    u32 k;
    if (indexed && ra && (g->kmask & bit32(rbOrImm)) && (s32)g->kval[rbOrImm] >= -32768 && (s32)g->kval[rbOrImm] <= 32760)
    {
        rbOrImm = g->kval[rbOrImm] & 0xFFFF;
        indexed = 0;
    }
    if (ra && !indexed)
    {
        e->guest = ra;
        e->off = (s32)(s16)rbOrImm;
        e->id = 0;
        e->base = w_base(g, ra, e->off, &e->disp);
        return;
    }
    if (!indexed) ppc_li32u(c, 3, (u32)(s32)(s16)rbOrImm);
    else if (!ra) ppc_mr(c, 3, src_reg(g, rbOrImm));
    else
    {
        const u32 rA = src_reg(g, ra);
        ppc_add(c, 3, rA, src_reg(g, rbOrImm));
    }
    k = g->hpUsed[1] < g->hpUsed[0];
    ppc_rlwimi(c, reg[k], 3, 0, 2, 31);
    e->id = g->symNext++;
    g->kn.hpId[k] = (u16)e->id;
    g->kn.hpOff[k] = 0;
    g->hpUsed[k] = ++g->tick;
    e->guest = 0;
    e->off = 0;
    e->base = reg[k];
    e->disp = 0;
}

/* An access that may turn out to be none to RAM: the next instruction is made a jump to the slow path then */
static Slow *w_slow(Gen *g, const Ea *e)
{
    Slow *s = add_slow(g, g->c.pos | FM_AT);
    s->eaGuest = e->guest;
    s->eaOff = e->off;
    g->slowWords += 2;
    return s;
}

/* A load that often waits for the memory: its address goes on the tape, and what is due there is asked for, see cx_jit_t2.cpp */
static void w_tape(Gen *g, const Ea *e)
{
    CxPpcCode *c = &g->c;
    CxJit *j = g->j;
    if (!j->tape || !cx_jit_tape_first(j, g->pc)) return;
    ppc_lwz(c, 10, (s32)JOFF(tapeAt), JR_JIT);
    ppc_addi(c, 4, e->base, e->disp);
    ppc_addi(c, 11, 10, 4);
    ppc_lwz(c, 5, -CX_JIT_TAPE_BIAS, 10);
    ppc_rlwimi(c, 11, 10, 0, 0, 12);
    ppc_stw(c, 4, -CX_JIT_TAPE_BIAS - 4 * j->tape, 10);
    ppc_dcbt(c, 0, 10);
    ppc_stw(c, 11, (s32)JOFF(tapeAt), JR_JIT);
    if (j->tapeTry != 1) ppc_dcbt(c, 0, j->tapeTry == 2 ? 10 : 5);
}

/* The register of the address moves on by what was added to it */
static void w_update(Gen *g, u32 ra, int indexed, const Ea *e)
{
    u32 r, id, off;
    if (e->guest)
    {
        const int known = (g->kmask & bit32(ra)) != 0;
        sym_get(g, ra, &id, &off);
        r = src_reg(g, ra);
        ppc_addi(&g->c, r, r, e->off);
        rc_dirty(g, r);
        if (known) g->kval[ra] += (u32)e->off;
        sym_set(g, ra, id, off + (u32)e->off);
        return;
    }
    (void)indexed;
    st_gpr(g, 3, ra);
    sym_set(g, ra, e->id, 0);
}

static void w_load(Gen *g, u32 rd, u32 ra, int indexed, u32 rbOrImm, int size, int sign, int update)
{
    CxPpcCode *c = &g->c;
    const u32 first = g->nSlow;
    u32 dd;
    Slow *s;
    Ea e;
    w_ea(g, ra, indexed, rbOrImm, &e);
    w_tape(g, &e);
    if (rd == ra && e.guest) src_reg(g, ra); /* the slow way takes the address out of this register, and the next line would give it one that is not loaded */
    dd = dst_reg(g, rd);
    s = w_slow(g, &e);
    s->ioLoad = (u32)size | (sign ? 16u : 0u) | (update ? 32u | ((ra >> 3) << 6) | ((ra & 7) << 13) : 0u);
    s->ioDest = rd;
    if (size == 4) ppc_lwz(c, dd, e.disp, e.base);
    else if (size == 2) ppc_lhz(c, dd, e.disp, e.base);
    else ppc_lbz(c, dd, e.disp, e.base);
    if (size == 2 && sign) ppc_extsh(c, dd, dd);
    rc_dirty(g, dd);
    if (update) w_update(g, ra, indexed, &e);
    slow_regs(g, first, gbit(ra) | (indexed ? gbit(rbOrImm) : 0), gbit(rd) | (update ? gbit(ra) : 0), 0, 0);
    set_resume(g, first);
}

static void w_store(Gen *g, u32 rs, u32 ra, int indexed, u32 rbOrImm, int size, int update)
{
    CxPpcCode *c = &g->c;
    const u32 first = g->nSlow, rv = src_reg(g, rs);
    Slow *s;
    Ea e;
    w_ea(g, ra, indexed, rbOrImm, &e);
    s = w_slow(g, &e);
    if (!update)
    {
        s->ioSize = (u32)size;
        s->ioHi = rv;
        g->slowWords += STORE_STUB_WORDS;
    }
    if (size == 4) ppc_stw(c, rv, e.disp, e.base);
    else if (size == 2) ppc_sth(c, rv, e.disp, e.base);
    else ppc_stb(c, rv, e.disp, e.base);
    if (update) w_update(g, ra, indexed, &e);
    slow_regs(g, first, gbit(ra) | gbit(rs) | (indexed ? gbit(rbOrImm) : 0), update ? gbit(ra) : 0, 0, 0);
    set_resume(g, first);
}

/* After every instruction: what it wrote is a value of its own, unless the instruction itself said more. And the stack pointer: it is used as
   an address the way it is, so one from anywhere else than a small step has to be looked at */
static void w_after(Gen *g, u32 op, int interp)
{
    CxPpcCode *c = &g->c;
    const u32 pri = op >> 26, a = (op >> 16) & 31;
    u32 rd, wr, m, r1;
    gp_regs(op, &rd, &wr);
    g->wrote |= wr;
    for (g->wroteFifo &= ~wr, m = wr & g->kmask; m; m &= m - 1)
        if (g->kval[low_bit(m)] == 0xCC010000u) g->wroteFifo |= m & (0u - m);
    if (interp) sym_reset(g);
    else
        for (m = wr & ~g->symSet; m; m &= m - 1) sym_new(g, low_bit(m));
    g->symSet = 0;
    if (!g->r1hKeep || !((wr >> 1) & 1) || ((pri == 14 || pri == 37) && a == 1)) return;
    r1 = r1_pin(g->j);
    if (!interp && pri != 32) ppc_clrldi(c, r1, r1, 32);
    if (!g->fmBlock) return; /* emit_rfi and cx_jit_run_one look at it when the game goes back to such a block */
    ppc_rlwinm(c, 0, r1, 2, 30, 31);
    ppc_cmplwi(c, 0, 0, 2);
    if (g->nTail >= sizeof(g->tail) / sizeof(g->tail[0]))
    {
        c->overflow = 1;
        return;
    }
    if (!interp) g->pending++;
    add_tail_exit(g, ppc_bc_fwd(c, 4, 0, PPC_EQ), g->pc + 4, 2);
    if (!interp) g->pending--;
}
#else
static void r1h_after(Gen *g, u32 op)
{
    u32 rd, wr;
    gp_regs(op, &rd, &wr);
    if ((wr >> 1) & 1) r1h_set(&g->c, g->j);
}
#endif

enum { FPM_LFS, FPM_LFD, FPM_STFS, FPM_STFD, FPM_STFIW, FPM_PSQL, FPM_PSQST };

static int fifo_ea(Gen *g, u32 ra, int indexed, u32 rbOrImm, u32 *ea)
{
    u32 v;
    if (indexed || ra == 0 || !g->stdMap) return 0;
    if (!(g->kmask & bit32(ra)))
    {
        CxPpcCode *c = &g->c;
        if (!g->j->fifoSpec) return 0;
#if CX_JIT_WIDE
        if (g->wrote & ~g->wroteFifo & bit32(ra)) return 0;
#endif
        v = g->j->sys->cpu.gpr[ra];
#if CX_JIT_WIDE
        if (g->wroteFifo & bit32(ra)) v = 0xCC010000u;
#endif
        if (((v & 0xFFFF) && (!CX_JIT_WIDE || v != 0xCC008000u)) || (v + (u32)(s32)(s16)rbOrImm) - 0xCC008000u >= 0x400u) return 0;
        ppc_li32u(c, 6, v);
        ppc_cmplw(c, 0, src_reg(g, ra), 6);
        add_slow_exit(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
        g->kmask |= bit32(ra);
        g->kval[ra] = v;
#if CX_JIT_WIDE
        if (!(g->wrote & bit32(ra))) g->fifoReg = v == 0xCC008000u ? ra : v == 0xCC010000u ? ra | 32 : 0; /* what it has to find at its beginning */
#endif
        g->j->stats.fifoSpecs++;
    }
    v = g->kval[ra] + (u32)(s32)(s16)rbOrImm;
    if (v - 0xCC008000u >= 0x400u) return 0;
    *ea = v;
    return 1;
}

static int words_keep_r9_r12(const u32 *buf, u32 from, u32 to, int branches)
{
    u32 k;
    for (k = from; k < to; k++)
    {
        u32 w = buf[k], op = w >> 26, d = (w >> 21) & 31, a = (w >> 16) & 31;
        int wd = 0, wa = 0;
        switch (op)
        {
        case 7: case 8: case 12: case 13: case 14: case 15: case 32: case 34: case 40: case 42: case 58:
            wd = 1; break;
        case 33: case 35: case 41: case 43: wd = wa = 1; break;
        case 37: case 39: case 45: case 49: case 51: case 53: case 55: wa = 1; break;
        case 36: case 38: case 44: case 47: case 48: case 50: case 52: case 54: case 10: case 11:
        case 4: case 59: case 63: break;
        case 62: wa = (w & 3) == 1; break;
        case 20: case 21: case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30: wa = 1; break;
        case 46: if (d <= 12) return 0; break;
        case 16: if (!branches || (w & 1)) return 0; break;
        case 18: if (!branches || (w & 1)) return 0; break;
        case 31: wd = wa = 1; break;
        default: return 0;
        }
        if ((wd && (d == 9 || d == 12)) || (wa && (a == 9 || a == 12))) return 0;
    }
    return 1;
}

#if CX_JIT_WIDE
enum { WF_SLOTS = sizeof(((CxJit *)0)->wfTmp) / 4 };

static void wf_position(CxPpcCode *c)
{
    ppc_lwz(c, 9, (s32)JOFF(gatherLen), JR_JIT);
    load_ptr(c, 12, (s32)JOFF(gatherPtr), JR_JIT);
    ppc_add(c, 12, 12, 9);
}
static void wf_floats(CxPpcCode *c, const Gen *g, u32 from, u32 to)
{
    for (; from < to; from++)
    {
        ppc_lwz(c, 11, (s32)(JOFF(wfTmp) + 4 * g->wfq[from].slot), JR_JIT);
        ppc_stw(c, 11, g->wfq[from].off, 12);
    }
}
static void wf_need(Gen *g)
{
    CxPpcCode *c = &g->c;
    if (!g->wfHave || !words_keep_r9_r12(c->buf, g->wfPos, c->pos, 1)) wf_position(c);
    g->wfHave = 1;
    g->wfPos = c->pos;
}

/* One store of the code. A float goes to its place at the end of the piece of code: that is rarely a multiple of four, so the way is one over
   memory and an integer register, and loading right after storing takes long */
static void wf_append(Gen *g, u32 size, int fpKind, u32 f0, u32 f1, u32 hi, u32 lo, u32 ra, int update, u32 ea)
{
    CxPpcCode *c = &g->c;
    if (!g->wfOn)
    {
        g->wfOn = 1;
        g->wfHave = 0;
        g->wfOff = 0;
        g->wfQ = g->nWfq;
    }
    if (fpKind >= 0)
    {
        u32 slot = g->nWfq > g->wfQ ? g->wfq[g->nWfq - 1].slot + 1u : 0, k;
        if (fpKind == FPM_STFD) slot = (slot + 1) & ~1u;
        if (slot + size / 4 > WF_SLOTS)
        {
            wf_need(g);
            wf_floats(c, g, g->wfQ, g->nWfq);
            g->wfPos = c->pos;
            g->wfQ = g->nWfq;
            slot = 0;
        }
        if (fpKind == FPM_STFD) ppc_stfd(c, f0, (s32)(JOFF(wfTmp) + 4 * slot), JR_JIT);
        else if (fpKind == FPM_STFIW)
        {
            ppc_addi(c, 6, JR_JIT, (s32)(JOFF(wfTmp) + 4 * slot));
            ppc_stfiwx(c, f0, 0, 6);
        }
        else
        {
            ppc_stfs(c, f0, (s32)(JOFF(wfTmp) + 4 * slot), JR_JIT);
            if (f1) ppc_stfs(c, f1, (s32)(JOFF(wfTmp) + 4 * slot + 4), JR_JIT);
        }
        for (k = 0; k < size / 4; k++, g->nWfq++)
        {
            g->wfq[g->nWfq].off = (u16)(g->wfOff + 4 * k);
            g->wfq[g->nWfq].slot = (u16)(slot + k);
        }
    }
    else
    {
        wf_need(g);
        if (size == 1) ppc_stb(c, hi, (s32)g->wfOff, 12);
        else if (size == 2) ppc_sth(c, hi, (s32)g->wfOff, 12);
        else ppc_stw(c, hi, (s32)g->wfOff, 12);
        if (size == 8) ppc_stw(c, lo, (s32)g->wfOff + 4, 12);
    }
    g->wfOff += size;
    if (update)
    {
        u32 dd = dst_reg(g, ra);
        ppc_li32u(c, dd, ea);
        rc_dirty(g, dd);
        g->kval[ra] = ea;
        g->kmask |= bit32(ra);
        sym_set(g, ra, 0, ea);
    }
}

/* The next instruction (g->pc) may leave the code, or something may come to it from elsewhere */
static void wf_close(Gen *g)
{
    CxPpcCode *c = &g->c;
    const u32 first = g->nSlow, limit = g->j->gatherLimit > 32 ? g->j->gatherLimit - 31 : 1;
    Slow *s;
    if (!g->wfOn) return;
    if (g->wfQ < g->nWfq || g->wfHave) wf_need(g);
    else ppc_lwz(c, 9, (s32)JOFF(gatherLen), JR_JIT);
    wf_floats(c, g, g->wfQ, g->nWfq);
    ppc_addi(c, 9, 9, (s32)g->wfOff);
    ppc_stw(c, 9, (s32)JOFF(gatherLen), JR_JIT);
    ppc_cmplwi(c, 7, 9, limit);
    g->wfOn = 0;
    s = add_slow(g, ppc_bc_fwd(c, 4, 7, PPC_LT));
    s->fifoFull = 1;
    s->pc = s->gpc = g->pc - 4; /* as if the last instruction had been one that stores: it goes on behind it */
    if (s->pending) s->pending--;
    slow_regs(g, first, 0, 0, 0, 0);
    set_resume(g, first);
    g->fusePc = 0; /* cr0 is gone if it was full */
}

/* 1: this instruction neither leaves the code nor calls C code other than by a slow path */
static int wf_keeps(u32 op)
{
    const u32 pri = op >> 26, a = (op >> 16) & 31, xo = (op >> 1) & 0x3FF;
    u32 rd, wr;
    gp_regs(op, &rd, &wr);
    if (((wr >> 1) & 1) && !((pri == 14 || pri == 37) && a == 1)) return 0; /* see w_after */
    if (pri == 31)
        switch (xo)
        {
        case 0: case 32: case 23: case 55: case 87: case 119: case 279: case 311: case 343: case 375: case 151: case 183: case 215: case 247:
        case 407: case 439: case 28: case 60: case 124: case 284: case 316: case 412: case 444: case 476: case 24: case 536: case 792: case 824:
        case 26: case 954: case 922: case 266: case 40: case 104: case 235: case 75: case 11: case 535: case 567: case 599: case 631: case 663:
        case 695: case 727: case 759: case 983:
            return 1;
        case 339: case 467:
            return a == 8 || a == 9;
        default:
            return 0;
        }
    if (pri == 63 && !(op & 1)) return xo == 72 || xo == 40 || xo == 264 || xo == 136;
    return pri == 7 || (pri >= 10 && pri <= 15) || pri == 20 || pri == 21 || (pri >= 23 && pri <= 29) || (pri >= 32 && pri <= 45) ||
           (pri >= 48 && pri <= 57) || pri == 60 || pri == 61;
}
#endif

static void emit_fifo_append(Gen *g, u32 size, int fpKind, u32 f0, u32 f1, u32 hi, u32 lo, u32 ra, int update, u32 ea)
{
#if CX_JIT_WIDE
    wf_append(g, size, fpKind, f0, f1, hi, lo, ra, update, ea);
    return;
#endif
    CxPpcCode *c = &g->c;
    const s32 len = (s32)JOFF(gatherLen);
    u32 at;
    if (!(g->j->fifoKeep && g->fifoLive && (g->fifoEndSlow == g->nSlow || g->j->fifoKeepSlow) && c->pos >= g->fifoEndPos &&
          words_keep_r9_r12(c->buf, g->fifoEndPos, c->pos, g->j->fifoKeepSlow)))
    {
        ppc_lwz(c, 9, len, JR_JIT);
        load_ptr(c, 12, (s32)JOFF(gatherPtr), JR_JIT);
    }
    if (fpKind >= 0)
    {
        if (g->j->gatherWin)
        {
            ppc_add(c, 11, 12, 9);
            ppc_rlwinm(c, 11, 11, 0, fpKind == FPM_STFD ? 29 : 30, 31);
        }
        else
            ppc_rlwinm(c, 11, 9, 0, fpKind == FPM_STFD ? 29 : 30, 31);
        ppc_cmplwi(c, 0, 11, 0);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
        {
            Slow *sl = &g->slow[g->nSlow - 1];
            sl->fifoFix = 1;
            sl->fifoKind = (u32)fpKind;
            sl->fifoF0 = f0;
            sl->fifoF1 = f1;
            sl->fifoSize = size;
            g->slowWords += 16;
        }
        if (fpKind == FPM_STFD) ppc_stfdx(c, f0, 12, 9);
        else if (fpKind == FPM_STFIW) ppc_stfiwx(c, f0, 12, 9);
        else
        {
            ppc_stfsx(c, f0, 12, 9);
            if (f1)
            {
                ppc_addi(c, 11, 9, 4);
                ppc_stfsx(c, f1, 12, 11);
            }
        }
        g->slow[g->nSlow - 1].fifoJoin = c->pos;
    }
    else if (size == 1) ppc_stbx(c, hi, 12, 9);
    else if (size == 2) ppc_sthx(c, hi, 12, 9);
    else
    {
        ppc_stwx(c, hi, 12, 9);
        if (size == 8)
        {
            ppc_addi(c, 11, 9, 4);
            ppc_stwx(c, lo, 12, 11);
        }
    }
    ppc_addi(c, 9, 9, (s32)size);
    ppc_stw(c, 9, len, JR_JIT);
    if (update)
    {
        u32 dd = dst_reg(g, ra);
        ppc_li32u(c, dd, ea);
        rc_dirty(g, dd);
        g->kval[ra] = ea;
        g->kmask |= bit32(ra);
    }
#if defined(CX_JIT_ABI_ELFV1)
    ppc_li64(c, 11, (u64)(uintptr_t)&g->j->sys->gpu.gatherCount);
#else
    ppc_li32u(c, 11, (u32)(uintptr_t)&g->j->sys->gpu.gatherCount);
#endif
    ppc_lwz(c, 11, 0, 11);
    ppc_add(c, 11, 11, 9);
    ppc_lwz(c, 6, (s32)JOFF(gatherLimit), JR_JIT);
    ppc_cmplw(c, 0, 11, 6);
    at = ppc_bc_fwd(c, 4, 0, PPC_LT);
    add_slow(g, at);
    g->slow[g->nSlow - 1].fifoFull = 1;
    g->slow[g->nSlow - 1].fifoSize = size;
    g->fifoLive = 1;
    g->fifoEndPos = c->pos;
    g->fifoEndSlow = g->nSlow;
}

#if CX_JIT_WIDE
/* A hardware register that is nothing but a number and whose address is known here. Or guess: it is what the register has now, or where the game has gone
   from here before; that is to be compared */
static int io_plain(Gen *g, u32 ra, u32 imm, int size, int store, u32 *ea, int *guess, CxIoPlain *p)
{
    const CxJit *j = g->j;
    const CxSystem *s = j->sys;
    u32 bat, base[2], n = 0, k;
    if (!(j->ioNative & (store ? 2 : 1)) || !(j->gatherStay & 2) || !g->fmBlock || !ra) return 0;
    *guess = !(g->kmask & bit32(ra));
    if (!*guess) base[n++] = g->kval[ra];
    else
    {
        const int was = j->ioNative & 4 ? cx_jit_fm_learned(j, g->pc) : 0;
        if (!was) return 0;
        if (!(g->wrote & bit32(ra))) base[n++] = s->cpu.gpr[ra];
        if (was > 1) base[n++] = was == 2 ? 0xCC000000u : 0xCD000000u;
    }
    for (k = 0; k < n; k++)
    {
        *ea = base[k] + (u32)(s32)(s16)imm;
        if (*ea >> 26 != 0x33 || (*ea & (u32)(size - 1))) continue; /* 0xCC000000 and what follows */
        bat = s->cpu.dbat[*ea >> CX_BAT_SHIFT];
        if (!(bat & CX_BAT_VALID) || ((bat ^ *ea) & 0x3FFFFFFFu) >> CX_BAT_SHIFT) continue;
        if (cx_io_plain(j->sys, *ea & 0x3FFFFFFFu, size, store, p)) return 1;
    }
    return 0;
}

/* the address, and the way through C if it is not the one guessed */
static Slow *io_guess(Gen *g, u32 ra, u32 imm, u32 ea, int guess)
{
    CxPpcCode *c = &g->c;
    ppc_addi(c, 3, src_reg(g, ra), (s32)(s16)imm);
    if (!guess) return 0;
    ppc_put(c, (27u << 26) | (3u << 21) | (ea >> 16)); /* xoris r0,r3 */
    ppc_cmplwi(c, 0, 0, ea & 0xFFFF);
    return add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
}

static u32 io_class(u32 ea) { return ea >> 16 == 0xCC00 ? 1u : ea >> 16 == 0xCD00 ? 2u : 0u; } /* as fm_class() */

static inline u32 high_bit(u32 m)
{
    u32 n = 0;
    while (m >>= 1) n++;
    return n;
}

/* its number: next to the game's registers, or somewhere else */
static void io_at(CxPpcCode *c, const CxJit *j, const CxIoPlain *p, u32 tmp, u32 *base, s32 *off)
{
    const s64 d = (const u8 *)p->p - (const u8 *)&j->sys->cpu;
    if (d >= 0 && d < 0x7FF8)
    {
        *base = JR_CPU;
        *off = (s32)d;
        return;
    }
    ppc_li64(c, tmp, (u64)(uintptr_t)p->p);
    *base = tmp;
    *off = 0;
}

/* what cx_jit_light() notes of every read: a waiting loop with one is not left out, and one that asks two registers does not wait for the first */
static void io_note(CxPpcCode *c)
{
    ppc_li(c, 0, 0);
    ppc_stw(c, JR_JIT, (s32)JOFF(helperUsed), JR_JIT);
    ppc_stw(c, 0, (s32)JOFF(pollPc), JR_JIT);
}

static int io_load(Gen *g, u32 rd, u32 ra, u32 imm, int size, int sign)
{
    CxPpcCode *c = &g->c;
    CxIoPlain p;
    const u32 first = g->nSlow;
    u32 ea, dd, from, base;
    s32 off;
    int guess;
    Slow *s;
    if (size < 2 || !io_plain(g, ra, imm, size, 0, &ea, &guess, &p)) return 0;
    if ((p.test || guess) && (s = io_guess(g, ra, imm, ea, guess)) != 0)
    {
        s->ioLoad = (u32)size | (sign ? 16u : 0u);
        s->ioDest = rd;
    }
    if (p.test)
    {
        io_at(c, g->j, &p, 4, &base, &off);
        if (p.bytes == 2) ppc_lhz(c, 4, off, base);
        else ppc_lwz(c, 4, off, base);
        if (p.test >> 16) ppc_andis_(c, 0, 4, p.test >> 16);
        else ppc_andi_(c, 0, 4, p.test);
        s = add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
        s->ioLoad = (u32)size | (sign ? 16u : 0u);
        s->ioDest = rd;
        from = 4;
        dd = dst_reg(g, rd);
    }
    else
    {
        dd = dst_reg(g, rd);
        io_at(c, g->j, &p, 4, &base, &off);
        if (p.bytes == 2) ppc_lhz(c, dd, off, base);
        else ppc_lwz(c, dd, off, base);
        from = dd;
    }
    if (size == 2 && p.shift) ppc_rlwinm(c, dd, from, 32 - p.shift, 16, 31);
    else if (size == 2 && p.bytes == 4) ppc_rlwinm(c, dd, from, 0, 16, 31);
    else if (from != dd) ppc_mr(c, dd, from);
    if (size == 2 && sign) ppc_extsh(c, dd, dd);
    rc_dirty(g, dd);
    io_note(c);
    cx_jit_fm_learn(g->j, g->pc | io_class(ea));
    if (g->nSlow != first)
    {
        slow_regs(g, first, gbit(ra), gbit(rd), 0, 0);
        set_resume(g, first);
    }
    return 1;
}

/* 0xCD000000 plus a number that is not known here */
static int io_ctrl(const Gen *g, u32 ra, u32 rb)
{
    const CxGekko *cpu = &g->j->sys->cpu;
    const CxJit *j = g->j;
    const u32 bat = j->sys->cpu.dbat[0xCD000000u >> CX_BAT_SHIFT];
    if (!g_cxWii || !(j->ioNative & 1) || !(j->gatherStay & 2) || !g->fmBlock || !(bat & CX_BAT_VALID) || (bat ^ 0x0D000000u) >> CX_BAT_SHIFT) return 0;
    if (((g->kmask & bit32(ra)) && g->kval[ra] == 0xCD000000u) || ((g->kmask & bit32(rb)) && g->kval[rb] == 0xCD000000u)) return 1;
    if (!(j->ioNative & 4)) return 0;
    if (!(g->wrote & (bit32(ra) | bit32(rb))) && (cpu->gpr[ra] + cpu->gpr[rb]) >> 16 == 0xCD00) return 1;
    return cx_jit_fm_learned(j, g->pc) == 3;
}

static int io_store(Gen *g, u32 rs, u32 ra, u32 imm, int size)
{
    CxPpcCode *c = &g->c;
    CxIoPlain p;
    const u32 first = g->nSlow;
    u32 ea, base, rv;
    s32 off;
    int guess;
    if (size != 2 || !io_plain(g, ra, imm, size, 1, &ea, &guess, &p)) return 0;
    rv = src_reg(g, rs);
    if (guess)
    {
        Slow *s = io_guess(g, ra, imm, ea, 1);
        s->ioSize = (u32)size;
        s->ioHi = rv;
        g->slowWords += STORE_STUB_WORDS;
    }
    io_at(c, g->j, &p, 4, &base, &off);
    ppc_lwz(c, 0, off, base);
    ppc_rlwinm(c, 3, rv, p.shift, 31 - high_bit(p.mask), 31 - low_bit(p.mask));
    ppc_rlwimi(c, 3, 0, 0, 31 - high_bit(p.keep), 31 - low_bit(p.keep));
    ppc_stw(c, 3, off, base);
    cx_jit_fm_learn(g->j, g->pc | io_class(ea));
    if (guess)
    {
        slow_regs(g, first, gbit(ra) | gbit(rs), 0, 0, 0);
        set_resume(g, first);
    }
    return 1;
}
#endif

static void emit_load(Gen *g, u32 rd, u32 ra, int indexed, u32 rbOrImm, int size, int sign, int update)
{
    g->accRa = ra;
    CxPpcCode *c = &g->c;
    u32 first = g->nSlow, at, at2;
    Gen::Fwd *f;
#if CX_JIT_WIDE
    if (!indexed && !update && io_load(g, rd, ra, rbOrImm, size, sign)) return;
    if (g->fm)
    {
        w_load(g, rd, ra, indexed, rbOrImm, size, sign, update);
        return;
    }
#endif
    if (hp_ok(ra, indexed, update) && (f = fwd_find(g, ra, (s32)(s16)rbOrImm, (u32)size, 0)) != 0)
    {
        u32 src = f->src, s, dd;
        fwd_take(g, f);
        s = src_reg(g, src);
        int known = size == 4 && (g->kmask & bit32(src));
        u32 kv = g->kval[src];
        dd = dst_reg(g, rd);
        if (size == 4) ppc_clrldi(c, dd, s, 32);
        else if (size == 2 && sign) ppc_extsh(c, dd, s);
        else if (size == 2) ppc_rlwinm(c, dd, s, 0, 16, 31);
        else ppc_rlwinm(c, dd, s, 0, 24, 31);
        rc_dirty(g, dd);
        if (known)
        {
            g->kval[rd] = kv;
            g->kmask |= bit32(rd);
        }
        return;
    }
    if (hp_use(g, ra, indexed, update))
    {
        s32 imm = (s32)(s16)rbOrImm;
        u32 dd;
        if (g->fm)
        {
            src_reg(g, ra);
            dd = dst_reg(g, rd);
        }
        hp_base(g, ra, imm);
        if (g->hpAdded)
        {
            Slow *s = &g->slow[g->nSlow - 1];
            s->ioLoad = (u32)size | (sign ? 16u : 0u);
            s->ioDest = rd;
        }
        if (g->fm)
        {
            if (rd == ra) g->hpGuest = -1;
        }
        else dd = dst_reg(g, rd);
        if (size == 4) ppc_lwz(c, dd, imm, g->hpReg);
        else if (size == 2) ppc_lhz(c, dd, imm, g->hpReg);
        else ppc_lbz(c, dd, imm, g->hpReg);
        if (size == 2 && sign) ppc_extsh(c, dd, dd);
        rc_dirty(g, dd);
        slow_regs(g, first, gbit(ra), gbit(rd), 0, 0);
        set_resume(g, first);
        return;
    }
    if (ra == 0 && !update)
    {
        if (indexed) ld_gpr(g, 3, rbOrImm);
        else ppc_li32u(c, 3, (u32)(s32)(s16)rbOrImm);
    }
    else
    {
        u32 rA = src_reg(g, ra);
        if (indexed) ppc_add(c, 3, rA, src_reg(g, rbOrImm));
        else ppc_addi(c, 3, rA, (s32)(s16)rbOrImm);
    }
    {
        u32 dd = 0;
        int fm = g->fm && !update;
        if (fm) dd = dst_reg(g, rd);
        at = fast_translate(g, 0, &at2, fm);
        add_slow(g, at);
        if (!update || (ra != 0 && ra != rd))
        {
            g->slow[g->nSlow - 1].ioLoad = (u32)size | (sign ? 16u : 0u) |
                                           (update ? 32u | ((ra >> 3) << 6) | ((ra & 7) << 13) : 0u);
            g->slow[g->nSlow - 1].ioDest = rd;
#if CX_JIT_WIDE
            if (indexed && !update && size == 4 && ra && io_ctrl(g, ra, rbOrImm))
            {
                g->slow[g->nSlow - 1].ioCtrl = 1;
                cx_jit_fm_learn(g->j, g->pc | 2);
            }
#endif
        }
        if (update) st_gpr(g, 3, ra);
        if (!fm) dd = dst_reg(g, rd);
        if (s_ram8)
        {
            ram_add(c, 4, 4);
            if (size == 4) ppc_lwz(c, dd, 0, 4);
            else if (size == 2) ppc_lhz(c, dd, 0, 4);
            else ppc_lbz(c, dd, 0, 4);
            if (size == 2 && sign) ppc_extsh(c, dd, dd);
        }
        else if (size == 4) ppc_lwzx(c, dd, JR_RAM, 4);
        else if (size == 2 && sign)
        {
            ppc_lhzx(c, dd, JR_RAM, 4);
            ppc_extsh(c, dd, dd);
        }
        else if (size == 2) ppc_lhzx(c, dd, JR_RAM, 4);
        else ppc_lbzx(c, dd, JR_RAM, 4);
        rc_dirty(g, dd);
    }
    slow_regs(g, first, gbit(ra) | (indexed ? gbit(rbOrImm) : 0), gbit(rd) | (update ? gbit(ra) : 0), 0, 0);
    set_resume(g, first);
}

static void emit_store(Gen *g, u32 rs, u32 ra, int indexed, u32 rbOrImm, int size, int update)
{
    g->accRa = ra;
    CxPpcCode *c = &g->c;
    u32 first = g->nSlow, at, at2, fea;
    if (fifo_ea(g, ra, indexed, rbOrImm, &fea))
    {
        emit_fifo_append(g, (u32)size, -1, 0, 0, src_reg(g, rs), 0, ra, update, fea);
        slow_regs(g, first, gbit(ra) | gbit(rs), update ? gbit(ra) : 0, 0, 0);
        set_resume(g, first);
        return;
    }
#if CX_JIT_WIDE
    if (!indexed && !update && io_store(g, rs, ra, rbOrImm, size)) return;
    if (g->fm && !ck(g))
    {
        w_store(g, rs, ra, indexed, rbOrImm, size, update);
        return;
    }
    wf_close(g); /* it may well be one to the FIFO, by an address nobody knew */
    first = g->nSlow;
#endif
    if (hp_ok(ra, indexed, update)) fwd_note(g, ra, (s32)(s16)rbOrImm, (u32)size, 0, rs);
    if (hp_use(g, ra, indexed, update) && (!g->j->noHpStores || (ra == 1 && g->r1hKeep && g->fm)))
    {
        s32 imm = (s32)(s16)rbOrImm;
        u32 rv = src_reg(g, rs);
        Slow *s;
        hp_base(g, ra, imm);
        s = &g->slow[g->nSlow - 1];
        s->ioSize = (u32)size;
        s->ioHi = rv;
        s->ioLo = 0;
        g->slowWords += STORE_STUB_WORDS;
        if (ck(g))
        {
            if (s_ram8) ppc_rlwinm(c, 4, g->hpReg, 0, 2, 31);
            else
            ppc_subf(c, 4, JR_RAM, g->hpReg);
            ppc_addi(c, 4, 4, imm);
            ppc_rlwinm(c, 6, 4, 28, line_mb(), 30);
            load_ptr(c, 7, (s32)JOFF(codeMap), JR_JIT);
            ppc_lhzx(c, 6, 7, 6);
            ppc_cmpwi(c, 0, 6, 0);
            at2 = ppc_bc_fwd(c, 4, 0, PPC_EQ);
            add_slow(g, at2);
            g->slow[g->nSlow - 1].eaReg = (s32)src_reg(g, ra);
            g->slow[g->nSlow - 1].eaOff = imm;
        }
        if (size == 4) ppc_stw(c, rv, imm, g->hpReg);
        else if (size == 2) ppc_sth(c, rv, imm, g->hpReg);
        else ppc_stb(c, rv, imm, g->hpReg);
        if (ra != 1) card_mark(g, src_reg(g, ra), imm);
        slow_regs(g, first, gbit(ra) | gbit(rs), 0, 0, 0);
        set_resume(g, first);
        return;
    }
    if (g->fm && !update && ra != 0 && !ck(g) && g->j->shortStores)
    {
        u32 rv = src_reg(g, rs), rA = src_reg(g, ra), site;
        s32 imm = (s32)(s16)rbOrImm;
        int direct = !indexed && imm == 0;
        if (indexed) ppc_add(c, 3, rA, src_reg(g, rbOrImm));
        else if (!direct) ppc_addi(c, 3, rA, imm);
        site = c->pos | FM_AT;
        fm_off(c, 4, direct ? rA : 3);
        add_slow_io(g, site, (u32)size, rv, 0);
        if (direct)
        {
            g->slow[g->nSlow - 1].eaReg = (s32)rA;
            g->slow[g->nSlow - 1].eaOff = 0;
        }
        if (size == 4) ppc_stwx(c, rv, JR_RAM, 4);
        else if (size == 2) ppc_sthx(c, rv, JR_RAM, 4);
        else ppc_stbx(c, rv, JR_RAM, 4);
        if (ra != 1) card_mark(g, direct ? rA : 3, 0);
        slow_regs(g, first, gbit(ra) | gbit(rs) | (indexed ? gbit(rbOrImm) : 0), 0, 0, 0);
        set_resume(g, first);
        return;
    }
    if ((g->j->dense & CX_JIT_DENSE_STWU) && update && !indexed && ra == 1 && size == 4 && g->r1hKeep && g->fm &&
        !ck(g) && (!g->j->vmMode || g->j->vmKeepHp))
    {
        s32 imm = (s32)(s16)rbOrImm;
        u32 rv = src_reg(g, rs), r1 = src_reg(g, 1), d;
        add_slow(g, c->pos | FM_AT);
        g->slow[g->nSlow - 1].eaReg = (s32)r1;
        g->slow[g->nSlow - 1].eaOff = imm;
        ppc_stw(c, rv, imm, JR_R1H);
        d = dst_reg(g, 1);
        ppc_addi(c, d, r1, imm);
        rc_dirty(g, d);
        slow_regs(g, first, gbit(1) | gbit(rs), gbit(1), 0, 0);
        set_resume(g, first);
        return;
    }
    if (ra == 0 && !update)
    {
        if (indexed) ld_gpr(g, 3, rbOrImm);
        else ppc_li32u(c, 3, (u32)(s32)(s16)rbOrImm);
    }
    else
    {
        u32 rA = src_reg(g, ra);
        if (indexed) ppc_add(c, 3, rA, src_reg(g, rbOrImm));
        else ppc_addi(c, 3, rA, (s32)(s16)rbOrImm);
    }
    ld_gpr(g, 5, rs);
    at = fast_translate(g, 1, &at2, 1);
    if (update) add_slow(g, at);
    else add_slow_io(g, at, (u32)size, 5, 0);
    add_slow(g, at2);
    if (s_ram8)
    {
        ram_add(c, 4, 4);
        if (size == 4) ppc_stw(c, 5, 0, 4);
        else if (size == 2) ppc_sth(c, 5, 0, 4);
        else ppc_stb(c, 5, 0, 4);
    }
    else if (size == 4) ppc_stwx(c, 5, JR_RAM, 4);
    else if (size == 2) ppc_sthx(c, 5, JR_RAM, 4);
    else ppc_stbx(c, 5, JR_RAM, 4);
    if (ra != 1) card_mark(g, 3, 0);
    if (update) st_gpr(g, 3, ra);
    slow_regs(g, first, gbit(ra) | gbit(rs) | (indexed ? gbit(rbOrImm) : 0), update ? gbit(ra) : 0, 0, 0);
    set_resume(g, first);
}

static void emit_multiple(Gen *g, u32 rd, u32 ra, u32 imm, int store, u32 nbytes)
{
    g->accRa = ra;
    CxPpcCode *c = &g->c;
    u32 first = g->nSlow, at, at2, len = nbytes ? nbytes : (32 - rd) * 4, k;
    u32 nregs = (len + 3) / 4, tail = len & 3, last = rd + nregs - 1;
    if (ra == 0) ppc_li32u(c, 3, (u32)(s32)(s16)imm);
    else
    {
        ld_gpr(g, 3, ra);
        ppc_addi(c, 3, 3, (s32)(s16)imm);
    }
    test_mask(c, 5, 3, 3);
    add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    if (!g->fm && g->j->vmMode)
    {
        ppc_rlwinm(c, 5, 3, 0, 20, 31);
        ppc_addi(c, 5, 5, (s32)len - 1);
        ppc_rlwinm(c, 5, 5, 20, 12, 31);
        ppc_cmpwi(c, 0, 5, 0);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    }
    else if (!g->fm)
    {
        ppc_rlwinm(c, 5, 3, 0, 15, 31);
        ppc_addi(c, 5, 5, (s32)len - 1);
        ppc_rlwinm(c, 5, 5, 15, 17, 31);
        ppc_cmpwi(c, 0, 5, 0);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    }
    at = fast_translate(g, 0, &at2, g->fm);
    add_slow(g, at);
    if (store && ck(g))
    {
        u32 lines = (len + 31) / 32 + 1;
        ppc_rlwinm(c, 5, 4, 28, line_mb(), 30);
        load_ptr(c, 6, (s32)JOFF(codeMap), JR_JIT);
        ppc_add(c, 5, 5, 6);
        ppc_lhz(c, 7, 0, 5);
        for (k = 1; k < lines; k++)
        {
            ppc_lhz(c, 6, (s32)(2 * k), 5);
            ppc_or(c, 7, 7, 6);
        }
        ppc_cmpwi(c, 0, 7, 0);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    }
    ram_add(c, 4, 4);
    for (k = 0; k < nregs; k++)
    {
        if (tail && rd + k == last)
        {
            u32 i, src, o = 4 * k, n;
            for (i = 0; i < RC_COUNT && g->rs.guest[i] != (s8)(rd + k); i++) {}
            if (store)
            {
                if (i < RC_COUNT) src = RCH(i);
                else
                {
                    ppc_lwz(c, 5, rc_off(rd + k), JR_CPU);
                    src = 5;
                }
                for (n = 0; n < tail; n++)
                {
                    ppc_rlwinm(c, 6, src, 8 * (n + 1), 24, 31);
                    ppc_stb(c, 6, (s32)(o + n), 4);
                }
                continue;
            }
            if (!g->fm) src = dst_reg(g, rd + k);
            else if (i < RC_COUNT) src = RCH(i);
            else src = 5;
            ppc_lbz(c, src, (s32)o, 4);
            ppc_rlwinm(c, src, src, 24, 0, 7);
            for (n = 1; n < tail; n++)
            {
                ppc_lbz(c, 6, (s32)(o + n), 4);
                ppc_rlwimi(c, src, 6, 24 - 8 * n, 8 * n, 8 * n + 7);
            }
            if (src == 5) ppc_stw(c, 5, rc_off(rd + k), JR_CPU);
            else rc_dirty(g, src);
            continue;
        }
        if (store)
        {
            u32 i;
            for (i = 0; i < RC_COUNT && g->rs.guest[i] != (s8)(rd + k); i++) {}
            if (i < RC_COUNT) ppc_stw(c, RCH(i), (s32)(4 * k), 4);
            else
            {
                ppc_lwz(c, 5, rc_off(rd + k), JR_CPU);
                ppc_stw(c, 5, (s32)(4 * k), 4);
            }
        }
        else if (g->fm)
        {
            u32 i;
            for (i = 0; i < RC_COUNT && g->rs.guest[i] != (s8)(rd + k); i++) {}
            if (i < RC_COUNT)
            {
                ppc_lwz(c, RCH(i), (s32)(4 * k), 4);
                rc_dirty(g, RCH(i));
            }
            else
            {
                ppc_lwz(c, 0, (s32)(4 * k), 4);
                ppc_stw(c, 0, rc_off(rd + k), JR_CPU);
            }
        }
        else
        {
            u32 dd = dst_reg(g, rd + k);
            ppc_lwz(c, dd, (s32)(4 * k), 4);
            rc_dirty(g, dd);
        }
    }
    if (store && ra != 1 && g->j->cardOn)
    {
        card_mark(g, 3, 0);
        card_mark(g, 3, (s32)len - 1);
    }
    if (!store && g->fm)
        for (k = rd; k <= last; k++)
        {
            if (g->hpGuest == (s32)k) g->hpGuest = -1;
            g->kmask &= ~bit32(k);
        }
    {
        u64 range = (~0ull << rd) & (0xFFFFFFFFull >> (31 - last));
        slow_regs(g, first, gbit(ra) | (store ? range : 0), store ? 0 : range, 0, 0);
    }
    set_resume(g, first);
}

#define OFF_PS0(n) ((s32)(offsetof(CxGekko, ps0) + 8 * (n)))
#define OFF_PS1(n) ((s32)(offsetof(CxGekko, ps1) + 8 * (n)))

static void check_fp(Gen *g)
{
    if (g->fpOk) return;
    if (g->j->fpCtx && (g->j->sys->cpu.msr & CX_MSR_FP))
    {
        g->fpOk = 1;
        g->fpAssumed = 1;
        return;
    }
#if CX_JIT_WIDE
    if (s_state) add_slow_exit(g, fp_is_off(&g->c, 5));
    else
#endif
    {
    ppc_lwz(&g->c, 5, (s32)offsetof(CxGekko, msr), JR_CPU);
    if (g->j->dense & CX_JIT_DENSE_GUARDREC)
    {
        static_assert(CX_MSR_FP < 0x10000u, "andi. takes 16 bits");
        ppc_put(&g->c, (28u << 26) | (5u << 21) | (5u << 16) | CX_MSR_FP);
    }
    else
        test_mask(&g->c, 5, 5, CX_MSR_FP);
    add_slow_exit(g, ppc_bc_fwd(&g->c, 12, 0, PPC_EQ));
    }
#if CX_JIT_WIDE
    if (g->j->fpOffNative && !g->j->noChain) g->slow[g->nSlow - 1].ioSize = CX_SLOW_IO_FP;
#endif
    g->fpOk = 1;
}

static void check_fpscr(Gen *g)
{
    if (g->fpscrOk) return;
    if (!g->j->fpscrGuards)
    {
        g->fpscrOk = 1;
        return;
    }
    ppc_lwz(&g->c, 5, (s32)offsetof(CxGekko, fpscr), JR_CPU);
    test_mask(&g->c, 5, 5, 0xFC);
    ppc_cmpwi(&g->c, 0, 5, (s32)g->fpscrMode);
    add_slow_exit(g, ppc_bc_fwd(&g->c, 4, 0, PPC_EQ));
    g->fpscrOk = 1;
}

static void emit_s2d(Gen *g, u32 rd, u32 rs)
{
    CxPpcCode *c = &g->c;
    u32 zero, special, build1, build2;
    ppc_rlwinm(c, 6, rs, 9, 24, 31);
    ppc_cmpwi(c, 0, 6, 0);
    zero = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_cmpwi(c, 0, 6, 255);
    special = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_rlwinm(c, 7, rs, 2, 31, 31);
    ppc_xori(c, 7, 7, 1);
    build1 = ppc_b_fwd(c);
    ppc_patch_here(c, zero);
    ppc_rlwinm(c, 7, rs, 0, 9, 31);
    ppc_cmpwi(c, 0, 7, 0);
    add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    ppc_li(c, 7, 0);
    build2 = ppc_b_fwd(c);
    ppc_patch_here(c, special);
    ppc_li(c, 7, 1);
    ppc_patch_here(c, build1);
    ppc_patch_here(c, build2);
    ppc_mulli(c, 7, 7, 7);
    ppc_sldi(c, 7, 7, 59);
    ppc_rlwinm(c, 6, rs, 0, 0, 1);
    ppc_sldi(c, 6, 6, 32);
    ppc_rlwinm(c, 9, rs, 0, 2, 31);
    ppc_sldi(c, 9, 9, 29);
    ppc_or(c, rd, 6, 9);
    ppc_or(c, rd, rd, 7);
}

static void emit_d2s(Gen *g, u32 rd, u32 rs, int ftz)
{
    CxPpcCode *c = &g->c;
    u32 big, zero, done = 0xFFFFFFFFu;
    ppc_rldicl(c, 6, rs, 12, 53);
    ppc_cmplwi(c, 0, 6, 896);
    big = ppc_bc_fwd(c, 12, 0, PPC_GT);
    ppc_rldicl(c, 7, rs, 0, 1);
    ppc_cmpldi(c, 0, 7, 0);
    zero = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    if (ftz)
    {
        ppc_srdi(c, rd, rs, 32);
        ppc_rlwinm(c, rd, rd, 0, 0, 0);
        done = ppc_b_fwd(c);
    }
    else
        add_slow(g, ppc_b_fwd(c));
    ppc_patch_here(c, big);
    ppc_patch_here(c, zero);
    ppc_srdi(c, 6, rs, 32);
    ppc_rlwinm(c, 6, 6, 0, 0, 1);
    ppc_srdi(c, 7, rs, 29);
    ppc_rlwinm(c, 7, 7, 0, 2, 31);
    ppc_or(c, rd, 6, 7);
    if (done != 0xFFFFFFFFu) ppc_patch_here(c, done);
}

static void emit_q2d(Gen *g, u32 rd, u32 rs, s32 e)
{
    CxPpcCode *c = &g->c;
    ppc_srawi(c, 6, rs, 31);
    ppc_xor(c, 7, rs, 6);
    ppc_subf(c, 7, 6, 7);
    ppc_clrldi(c, 7, 7, 32);
    ppc_put(c, (31u << 26) | (7u << 21) | (9u << 16) | (26u << 1));
    ppc_addi(c, 0, 9, 21);
    ppc_sld(c, 0, 7, 0);
    ppc_clrldi(c, 0, 0, 12);
    ppc_subfic(c, 11, 9, 1054 + e);
    ppc_sldi(c, 11, 11, 52);
    ppc_or(c, 0, 0, 11);
    ppc_rldicr(c, 6, 6, 0, 0);
    ppc_or(c, 0, 0, 6);
    ppc_neg(c, 12, 7);
    ppc_sradi(c, 12, 12, 63);
    ppc_and(c, rd, 0, 12);
}

static void emit_q_clamp(Gen *g, u32 rd, u32 stype);

enum { Q_SCALE_RUN = 0x100 };
static void emit_d2q_pair(Gen *g, u32 src0, u32 src1, u32 stype, u32 scale)
{
    CxPpcCode *c = &g->c;
    int two = src1 != 0xFFFFFFFFu;
    if (scale >= Q_SCALE_RUN)
    {
        ppc_lwz(c, 6, (s32)(offsetof(CxGekko, spr) + 4 * (CX_SPR_GQR0 + scale - Q_SCALE_RUN)), JR_CPU);
        ppc_rlwinm(c, 6, 6, 27, 23, 28);
        ppc_addi(c, 6, 6, (s32)JOFF(fpStoreScale));
        ppc_lfdx(c, 2, JR_JIT, 6);
    }
    else ppc_lfd(c, 2, (s32)(JOFF(fpStoreScale) + 8 * scale), JR_JIT);
    ppc_frsp(c, 1, src0);
    if (two) ppc_frsp(c, 3, src1);
    ppc_fmuls(c, 1, 1, 2);
    if (two) ppc_fmuls(c, 3, 3, 2);
    ppc_fctiwz(c, 1, 1);
    if (two) ppc_fctiwz(c, 3, 3);
    ppc_addi(c, 9, JR_JIT, (s32)JOFF(fpScratch));
    ppc_stfiwx(c, 1, 0, 9);
    if (two)
    {
        ppc_li(c, 6, 4);
        ppc_stfiwx(c, 3, 9, 6);
    }
    ppc_lwz(c, 8, (s32)JOFF(fpScratch), JR_JIT);
    if (two) ppc_lwz(c, 10, (s32)JOFF(fpScratch) + 4, JR_JIT);
    emit_q_clamp(g, 8, stype);
    if (two) emit_q_clamp(g, 10, stype);
}

static void emit_q_clamp(Gen *g, u32 rd, u32 stype)
{
    CxPpcCode *c = &g->c;
    u32 skip;
    if (stype >= 6)
    {
        s32 lo = stype == 6 ? -128 : -32768, hi = stype == 6 ? 127 : 32767;
        ppc_lis(c, 6, -32768);
        ppc_cmpw(c, 0, rd, 6);
        add_slow(g, ppc_bc_fwd(c, 12, 0, PPC_EQ));
        ppc_cmpwi(c, 0, rd, hi);
        skip = ppc_bc_fwd(c, 4, 0, PPC_GT);
        ppc_li(c, rd, hi);
        ppc_patch_here(c, skip);
        ppc_cmpwi(c, 0, rd, lo);
        skip = ppc_bc_fwd(c, 4, 0, PPC_LT);
        ppc_li(c, rd, lo);
        ppc_patch_here(c, skip);
        ppc_rlwinm(c, rd, rd, 0, stype == 6 ? 24 : 16, 31);
    }
    else
    {
        ppc_cmpwi(c, 0, rd, 0);
        skip = ppc_bc_fwd(c, 4, 0, PPC_LT);
        ppc_li(c, rd, 0);
        ppc_patch_here(c, skip);
        ppc_cmplwi(c, 0, rd, stype == 4 ? 255 : 65535);
        skip = ppc_bc_fwd(c, 4, 0, PPC_GT);
        ppc_li32u(c, rd, stype == 4 ? 255 : 65535);
        ppc_patch_here(c, skip);
    }
}

static void fp_a(CxPpcCode *c, u32 opcd, u32 d, u32 a, u32 b, u32 cc, u32 xo);

static float s_tabU8[256], s_tabS8[256];
static double s_qK[65];

static void q_tables(void)
{
    static int done;
    int k;
    if (done) return;
    for (k = 0; k < 256; k++)
    {
        s_tabU8[k] = (float)k;
        s_tabS8[k] = (float)(k < 128 ? k : k - 256);
    }
    for (k = 0; k < 64; k++)
    {
        int e = k < 32 ? -k : 64 - k;
        double v = 1.0;
        while (e > 0) { v *= 2.0; e--; }
        while (e < 0) { v *= 0.5; e++; }
        s_qK[k] = v;
    }
    s_qK[64] = 256.0;
    done = 1;
}

#if CX_JIT_WIDE
const float *cx_jit_q_table(int withSign)
{
    q_tables();
    return withSign ? s_tabS8 : s_tabU8;
}
#endif

static void load_addr(CxPpcCode *c, u32 rt, const void *p)
{
#if defined(CX_JIT_ABI_XBOX)
    ppc_li32u(c, rt, (u32)(uintptr_t)p);
#else
    ppc_li64(c, rt, (u64)(uintptr_t)p);
#endif
}

static void emit_q_load(CxPpcCode *c, u32 qtype, u32 esize, u32 w, u32 scale, u32 dst0, u32 dst1, u32 base, s32 disp)
{
    u32 k, n = w ? 1u : 2u, signedT = qtype >= 6;
    q_tables();
    load_addr(c, 9, s_tabU8);
    load_addr(c, 12, signedT ? s_tabS8 : s_tabU8);
    load_addr(c, 11, s_qK);
    if (esize == 2) ppc_lfd(c, 4, 64 * 8, 11);
    if (scale >= Q_SCALE_RUN)
    {
        ppc_lwz(c, 5, (s32)(offsetof(CxGekko, spr) + 4 * (CX_SPR_GQR0 + scale - Q_SCALE_RUN)), JR_CPU);
        ppc_rlwinm(c, 5, 5, 11, 23, 28);
        ppc_lfdx(c, 5, 11, 5);
    }
    else if (scale) ppc_lfd(c, 5, (s32)(8 * scale), 11);
    for (k = 0; k < n; k++)
    {
        u32 d = k ? dst1 : dst0, o = k * esize;
        u32 t = scale ? 1 + 2 * k : d;
        if (esize == 1)
        {
            ppc_lbz(c, 5, disp + (s32)o, base);
            ppc_rlwinm(c, 5, 5, 2, 0, 29);
            ppc_lfsx(c, t, 12, 5);
        }
        else
        {
            ppc_lbz(c, 5, disp + (s32)o, base);
            ppc_lbz(c, 6, disp + (s32)o + 1, base);
            ppc_rlwinm(c, 5, 5, 2, 0, 29);
            ppc_rlwinm(c, 6, 6, 2, 0, 29);
            ppc_lfsx(c, 0, 12, 5);
            ppc_lfsx(c, 3, 9, 6);
            fp_a(c, 63, t, 0, 3, 4, 29);
        }
        if (scale) ppc_fmul(c, d, t, 5);
    }
}

static void emit_ftz_consts(Gen *g)
{
    const s32 k = (s32)JOFF(fpConst);
    ppc_lfd(&g->c, 3, k + 56, JR_JIT);
    ppc_lfd(&g->c, 4, k + 16, JR_JIT);
}

static void emit_ftz(Gen *g, u32 rd, u32 src)
{
    CxPpcCode *c = &g->c;
    ppc_fabs(c, 0, src);
    ppc_fsub(c, 5, 3, 0);
    ppc_fmul(c, 6, src, 4);
    fp_a(c, 63, rd, 5, src, 6, 23);
}

#if CX_JIT_WIDE
/* The same for floats: ltype and stype are the type of a paired access, 0 a float, scale what emit_q_load and emit_d2q_pair want */
static void w_fp_mem(Gen *g, int kind, u32 fd, u32 ra, int indexed, u32 rbOrImm, int update, u32 w, u32 type, u32 scale, u32 size)
{
    CxPpcCode *c = &g->c;
    const u32 first = g->nSlow, esize = type == 0 ? 4 : (type & 1) ? 2 : 1;
    const int store = kind == FPM_STFS || kind == FPM_STFD || kind == FPM_STFIW || kind == FPM_PSQST;
    u32 f0 = 0, f1 = 0;
    Slow *s;
    Ea e;
    if (store)
    {
        f0 = fc_reg(g, 2 * fd);
        if (kind == FPM_PSQST && !w) f1 = fc_reg(g, 2 * fd + 1);
        w_ea(g, ra, indexed, rbOrImm, &e); /* first: a number that is none goes to C code from the middle of emit_d2q_pair and comes back behind the store, where the base has to be there */
        if (type)
        {
            emit_d2q_pair(g, f0, w ? 0xFFFFFFFFu : f1, type, scale);
            if (!w)
            {
                ppc_rlwimi(c, 10, 8, 8 * esize, 0, 31 - 8 * esize);
                ppc_mr(c, 8, 10);
            }
        }
        if (kind == FPM_STFIW)
        {
            ppc_addi(c, 4, e.base, e.disp);
            e.base = 4;
        }
        s = w_slow(g, &e);
        if (!update)
        {
            s->ioSize = size;
            s->ioHi = 8;
            s->ioLo = 10;
            g->slowWords += STORE_STUB_WORDS;
            if (!type)
            {
                s->ioFp = (u32)kind + 1;
                s->ioF0 = f0;
                s->ioF1 = f1;
                g->slowWords += 8;
            }
        }
        if (type && size == 1) ppc_stb(c, 8, e.disp, e.base);
        else if (type && size == 2) ppc_sth(c, 8, e.disp, e.base);
        else if (type) ppc_stw(c, 8, e.disp, e.base);
        else if (kind == FPM_STFD) ppc_stfd(c, f0, e.disp, e.base);
        else if (kind == FPM_STFIW) ppc_stfiwx(c, f0, 0, 4);
        else
        {
            ppc_stfs(c, f0, e.disp, e.base);
            if (f1) ppc_stfs(c, f1, e.disp + 4, e.base);
        }
    }
    else
    {
        const int pair = kind == FPM_PSQL;
        w_ea(g, ra, indexed, rbOrImm, &e);
        w_tape(g, &e);
        f0 = FC_FIRST + (kind == FPM_LFS ? fc_slot_both(g, fd) : fc_slot(g, 2 * fd, 0));
        if (pair) f1 = FC_FIRST + fc_slot(g, 2 * fd + 1, 0);
        w_slow(g, &e);
        if (type) emit_q_load(c, type, esize, w, scale, f0, f1, e.base, e.disp);
        else if (kind == FPM_LFD) ppc_lfd(c, f0, e.disp, e.base);
        else
        {
            ppc_lfs(c, f0, e.disp, e.base);
            if (pair && !w) ppc_lfs(c, f1, e.disp + 4, e.base);
        }
        if (pair && w) ppc_lfd(c, f1, (s32)(JOFF(fpConst) + 48), JR_JIT);
        g->rs.fdirty |= bit32(f0 - FC_FIRST);
        if (pair) g->rs.fdirty |= bit32(f1 - FC_FIRST);
        set_single(g, 2 * fd, kind != FPM_LFD);
        if (kind != FPM_LFD) set_single(g, 2 * fd + 1, 1);
    }
    if (update) w_update(g, ra, indexed, &e);
    slow_regs(g, first, gbit(ra) | (indexed ? gbit(rbOrImm) : 0), update ? gbit(ra) : 0, store ? fpair(fd) : 0, store ? 0 : fpair(fd));
    set_resume(g, first);
}
#endif

static void emit_fp_mem(Gen *g, int kind, u32 fd, u32 ra, int indexed, u32 rbOrImm, int update, u32 w, u32 gqr)
{
    g->accRa = ra;
    CxPpcCode *c = &g->c;
    u32 first = g->nSlow, at, at2, size, qtype = 0, esize = 4, stype = 0, sscale = 0;
    s32 qexp = 0;
    int store = kind == FPM_STFS || kind == FPM_STFD || kind == FPM_STFIW || kind == FPM_PSQST, fastLoad, fastStore;
    u32 f0 = 0, f1 = 0, mb, mo, fea = 0;
    int hp, direct = 0, alignCheck, fifo, fmOk, xform = 0, sEa = 0;
    s32 imm;
    check_fp(g);
    if (kind == FPM_PSQL || kind == FPM_PSQST)
    {
        u32 v = g->j->sys->cpu.spr[CX_SPR_GQR0 + gqr];
#if CX_JIT_WIDE
        g->gqrUsed = 1;
#endif
        if (!g->lsqeOk && !g->j->lsqeGuards)
        {
            if (!g->j->lsqeAssumed) add_slow_exit(g, ppc_b_fwd(c));
            g->lsqeOk = 1;
        }
        if (!g->lsqeOk)
        {
            ppc_lwz(c, 5, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_HID2), JR_CPU);
            if (g->j->dense & CX_JIT_DENSE_GUARDREC)
            {
                static_assert(CX_HID2_LSQE == 0x80000000u, "LSQE is HID2's bit 0");
                ppc_put(c, (29u << 26) | (5u << 21) | (5u << 16) | 0x8000u);
            }
            else
            {
            ppc_rlwinm(c, 5, 5, 1, 31, 31);
            ppc_cmpwi(c, 0, 5, 0);
            }
            add_slow_exit(g, ppc_bc_fwd(c, 12, 0, PPC_EQ));
            g->lsqeOk = 1;
        }
#if CX_JIT_WIDE
        if (s_state && !gqr && !v && !(g->j->sys->cpu.msr & CX_MSR_PR))
        {
            if (!(g->gqrOk & bit32(0)))
            {
                add_slow_exit(g, not_usual(c));
                g->gqrOk |= bit32(0) | bit32(8) | bit32(16);
            }
        }
        else
#endif
        if (g->j->qScale)
        {
            u32 st = kind == FPM_PSQST, have = bit32(gqr) | bit32(gqr + (st ? 16 : 8));
            if (!(g->gqrOk & have))
            {
                ppc_lwz(c, 5, (s32)(offsetof(CxGekko, spr) + 4 * (CX_SPR_GQR0 + gqr)), JR_CPU);
                if (st) ppc_rlwinm(c, 5, 5, 0, 29, 31);
                else ppc_rlwinm(c, 5, 5, 16, 29, 31);
                ppc_cmpwi(c, 0, 5, (s32)(st ? v & 7 : (v >> 16) & 7));
                add_slow_exit(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
                g->gqrOk |= bit32(gqr + (st ? 16 : 8));
            }
        }
        else if (!(g->gqrOk & bit32(gqr)))
        {
            ppc_lwz(c, 5, (s32)(offsetof(CxGekko, spr) + 4 * (CX_SPR_GQR0 + gqr)), JR_CPU);
            ppc_li32u(c, 6, v);
            ppc_cmpw(c, 0, 5, 6);
            add_slow_exit(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
            g->gqrOk |= bit32(gqr) | bit32(gqr + 8) | bit32(gqr + 16);
        }
        if (kind == FPM_PSQL)
        {
            u32 scale = (v >> 24) & 0x3F;
            qtype = (v >> 16) & 7;
            if (qtype != 0 && qtype < 4) qtype = 0xFF;
            if (qtype == 0xFF) add_slow(g, ppc_b_fwd(c));
            esize = qtype == 0 || qtype == 0xFF ? 4 : (qtype == 4 || qtype == 6) ? 1 : 2;
            qexp = scale < 32 ? -(s32)scale : 64 - (s32)scale;
        }
        else
        {
            stype = v & 7;
            sscale = (v >> 8) & 0x3F;
            if (stype != 0)
            {
                if (stype < 4) add_slow(g, ppc_b_fwd(c));
                esize = (stype == 4 || stype == 6) ? 1 : 2;
            }
        }
    }
    fastLoad = g->j->sys->cpu.fastFpu && (kind == FPM_LFD || kind == FPM_LFS || (kind == FPM_PSQL && qtype == 0));
    fastStore = g->j->sys->cpu.fastFpu && (kind == FPM_STFD || kind == FPM_STFS || kind == FPM_STFIW ||
                                           (kind == FPM_PSQST && stype == 0));
    size = (kind == FPM_LFD || kind == FPM_STFD) ? 8 : (kind == FPM_PSQL || kind == FPM_PSQST) ? esize * (w ? 1 : 2) : 4;
    hp = hp_use(g, ra, indexed, update) &&
         !(store && (ck(g) || (g->j->noHpStores && !(ra == 1 && g->r1hKeep && g->fm))));
    fmOk = store || fastLoad || (kind == FPM_PSQL && qtype >= 4 && qtype <= 7);
    if (g->fm && !fmOk) hp = 0;
    imm = (s32)(s16)rbOrImm;
    alignCheck = !g->j->sys->cpu.fastFpu;
    fifo = store && fifo_ea(g, ra, indexed, rbOrImm, &fea);
    if (fifo) hp = 0;
#if CX_JIT_WIDE
    if (store && !fifo && g->wfOn && (!g->fm || ck(g)))
    {
        set_resume(g, first);
        wf_close(g);
        first = g->nSlow;
    }
#endif
    sEa = g->fm && store && fastStore && !update && !indexed && ra != 0 && !hp && !fifo && !alignCheck &&
          g->j->shortStores && !ck(g) && (imm == 0 || (kind == FPM_PSQST && imm >= -32768 && imm <= 32760));
    if (hp_ok(ra, indexed, update) && g->j->sys->cpu.fastFpu)
    {
        int psqs = kind == FPM_PSQST && stype == 0 && g->j->sys->cpu.fastFpu == 2;
        int psql = kind == FPM_PSQL && qtype == 0;
        Gen::Fwd *f0 = 0, *f1 = 0;
        if (store && !fifo)
        {
            if ((kind == FPM_STFS || psqs) && is_single(g, 2 * fd)) fwd_note(g, ra, imm, 4, 1, 2 * fd);
            if (psqs && !w && is_single(g, 2 * fd + 1)) fwd_note(g, ra, imm + 4, 4, 1, 2 * fd + 1);
            if (kind == FPM_STFD) fwd_note(g, ra, imm, 8, 2, 2 * fd);
        }
        if (kind == FPM_LFS || psql) f0 = fwd_find(g, ra, imm, 4, 1);
        else if (kind == FPM_LFD) f0 = fwd_find(g, ra, imm, 8, 2);
        if (f0 && psql && !w)
        {
            f1 = fwd_find(g, ra, imm + 4, 4, 1);
            if (!f1 || ((f0->src >> 1 == fd || f1->src >> 1 == fd) && (f0->src != 2 * fd || f1->src != 2 * fd + 1))) f0 = 0;
        }
        if (f0)
        {
            u32 s0 = fc_reg(g, f0->src), s1 = f1 ? fc_reg(g, f1->src) : 0, k0, k1;
            int sg = is_single(g, f0->src);
            fwd_take(g, f0);
            if (f1) fwd_take(g, f1);
            if (kind == FPM_LFS)
            {
                k0 = FC_FIRST + fc_slot_both(g, fd);
                set_single(g, 2 * fd + 1, 1);
            }
            else k0 = FC_FIRST + fc_slot(g, 2 * fd, 0);
            if (k0 != s0) ppc_fmr(c, k0, s0);
            g->rs.fdirty |= bit32(k0 - FC_FIRST);
            set_single(g, 2 * fd, sg);
            if (psql)
            {
                k1 = FC_FIRST + fc_slot(g, 2 * fd + 1, 0);
                if (w) ppc_lfd(c, k1, (s32)(JOFF(fpConst) + 48), JR_JIT);
                else if (k1 != s1) ppc_fmr(c, k1, s1);
                g->rs.fdirty |= bit32(k1 - FC_FIRST);
                set_single(g, 2 * fd + 1, 1);
            }
            set_resume(g, first);
            return;
        }
    }
#if CX_JIT_WIDE
    if (g->fm && !fifo && fmOk && g->j->sys->cpu.fastFpu == 2 && !(store && ck(g)) && qtype != 0xFF && !(stype && stype < 4))
    {
        const u32 type = store ? stype : qtype, q = store ? sscale : (g->j->sys->cpu.spr[CX_SPR_GQR0 + gqr] >> 24) & 0x3F;
        w_fp_mem(g, kind, fd, ra, indexed, rbOrImm, update, w, type, g->j->qScale ? Q_SCALE_RUN + gqr : q, size);
        return;
    }
#endif
    if (!fifo)
    {
    if (hp)
    {
        if (esize == 4 && alignCheck)
        {
            u32 rA = src_reg(g, ra);
            if (imm & 3)
            {
                ppc_addi(c, 3, rA, imm);
                test_mask(c, 5, 3, 3);
            }
            else
                test_mask(c, 5, rA, 3);
            add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
        }
    }
    else if (ra == 0 && !update)
    {
        if (indexed) ld_gpr(g, 3, rbOrImm);
        else ppc_li32u(c, 3, (u32)(s32)(s16)rbOrImm);
    }
    else if (sEa) src_reg(g, ra);
    else
    {
        u32 rA = src_reg(g, ra);
        if (indexed) ppc_add(c, 3, rA, src_reg(g, rbOrImm));
        else ppc_addi(c, 3, rA, (s32)(s16)rbOrImm);
    }
    if (esize == 4 && !hp && alignCheck)
    {
        test_mask(c, 5, 3, 3);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    }
    if (size > 1 && !hp && !(esize == 4 && size == 4 && alignCheck) && !g->stdMap)
    {
        ppc_rlwinm(c, 5, 3, 0, 15, 31);
        ppc_addi(c, 5, 5, (s32)size - 1);
        ppc_rlwinm(c, 5, 5, 15, 17, 31);
        ppc_cmpwi(c, 0, 5, 0);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    }
    }
    if (fastStore)
    {
        f0 = fc_reg(g, 2 * fd);
        if (kind == FPM_PSQST && g->j->sys->cpu.fastFpu == 2)
        {
            if (!w) f1 = fc_reg(g, 2 * fd + 1);
        }
        else if (kind == FPM_PSQST)
        {
            emit_ftz_consts(g);
            emit_ftz(g, 1, f0);
            f0 = 1;
            if (!w)
            {
                emit_ftz(g, 2, fc_reg(g, 2 * fd + 1));
                f1 = 2;
            }
        }
    }
    else switch (kind)
    {
    case FPM_STFD:
        fc_flush(g, 2 * fd);
        ppc_lwz(c, 8, OFF_PS0(fd), JR_CPU);
        ppc_lwz(c, 10, OFF_PS0(fd) + 4, JR_CPU);
        break;
    case FPM_STFIW:
        fc_flush(g, 2 * fd);
        ppc_lwz(c, 8, OFF_PS0(fd) + 4, JR_CPU);
        break;
    case FPM_STFS:
        fc_flush(g, 2 * fd);
        ppc_ld(c, 5, OFF_PS0(fd), JR_CPU);
        emit_d2s(g, 8, 5, 0);
        break;
    case FPM_PSQST:
        if (stype >= 4)
        {
            u32 s0 = fc_reg(g, 2 * fd), s1 = w ? 0xFFFFFFFFu : fc_reg(g, 2 * fd + 1);
            emit_d2q_pair(g, s0, s1, stype, g->j->qScale ? Q_SCALE_RUN + gqr : sscale);
            for (at = first; CX_JIT_WIDE && fifo && at < g->nSlow; at++) g->slow[at].leaveAfter = 1; /* the C code has put it into the FIFO then, this code would count it again */
            if (!w)
            {
                ppc_rlwimi(c, 10, 8, 8 * esize, 0, 31 - 8 * esize);
                ppc_mr(c, 8, 10);
            }
            break;
        }
        fc_flush(g, 2 * fd);
        if (!w) fc_flush(g, 2 * fd + 1);
        ppc_ld(c, 5, OFF_PS0(fd), JR_CPU);
        emit_d2s(g, 8, 5, 1);
        if (!w)
        {
            ppc_ld(c, 5, OFF_PS1(fd), JR_CPU);
            emit_d2s(g, 10, 5, 1);
        }
        break;
    }
    if (fifo)
    {
        emit_fifo_append(g, size, fastStore ? kind : -1, f0, f1, 8, 10, ra, update, fea);
        slow_regs(g, first, gbit(ra) | (indexed ? gbit(rbOrImm) : 0), update ? gbit(ra) : 0,
                  fpair(fd), 0);
        set_resume(g, first);
        return;
    }
    if (g->fm && !store && fmOk)
    {
        if (kind == FPM_LFS) fc_slot_both(g, fd);
        else
        {
            fc_slot(g, 2 * fd, 0);
            if (kind != FPM_LFD) fc_slot(g, 2 * fd + 1, 0);
        }
    }
    if (hp)
    {
        hp_base(g, ra, imm);
        if (store)
        {
            g->slow[g->nSlow - 1].ioSize = size;
            g->slow[g->nSlow - 1].ioHi = 8;
            g->slow[g->nSlow - 1].ioLo = 10;
            g->slowWords += STORE_STUB_WORDS;
            if (fastStore)
            {
                g->slow[g->nSlow - 1].ioFp = (u32)kind + 1;
                g->slow[g->nSlow - 1].ioF0 = f0;
                g->slow[g->nSlow - 1].ioF1 = f1;
                g->slowWords += 8;
            }
        }
        if ((fastLoad || fastStore) && imm >= -32768 && imm <= 32760) direct = 1;
        else ppc_addi(c, 4, g->hpReg, imm);
    }
    else
    {
    if (sEa)
    {
        at = c->pos | FM_AT;
        fm_off(c, 4, src_reg(g, ra));
        at2 = 0xFFFFFFFFu;
    }
    else at = fast_translate(g, store, &at2, fmOk);
    if (store && !update)
    {
        add_slow_io(g, at, size, 8, 10);
        if (sEa)
        {
            g->slow[g->nSlow - 1].eaReg = (s32)src_reg(g, ra);
            g->slow[g->nSlow - 1].eaOff = imm;
        }
        if (fastStore)
        {
            g->slow[g->nSlow - 1].ioFp = (u32)kind + 1;
            g->slow[g->nSlow - 1].ioF0 = f0;
            g->slow[g->nSlow - 1].ioF1 = f1;
            g->slowWords += 8;
        }
    }
    else add_slow(g, at);
    add_slow(g, at2);
    if (store && size == 8 && ck(g))
    {
        ppc_addi(c, 6, 4, 7);
        ppc_rlwinm(c, 6, 6, 28, line_mb(), 30);
        load_ptr(c, 7, (s32)JOFF(codeMap), JR_JIT);
        ppc_lhzx(c, 6, 7, 6);
        ppc_cmpwi(c, 0, 6, 0);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    }
    xform = !s_ram8 && ((fastLoad && (kind == FPM_LFS || kind == FPM_LFD)) || (fastStore && (kind == FPM_STFS || kind == FPM_STFD)));
    if (!xform) ram_add(c, 4, 4);
    }
    if (kind == FPM_PSQL && qtype >= 4 && qtype <= 7)
    {
        u32 k0 = FC_FIRST + fc_slot(g, 2 * fd, 0), k1 = FC_FIRST + fc_slot(g, 2 * fd + 1, 0);
        u32 scale = g->j->qScale ? Q_SCALE_RUN + gqr : (g->j->sys->cpu.spr[CX_SPR_GQR0 + gqr] >> 24) & 0x3F;
        if (direct) ppc_addi(c, 4, g->hpReg, imm);
        emit_q_load(c, qtype, esize, w, scale, k0, k1, 4, 0);
        if (w) ppc_lfd(c, k1, (s32)(JOFF(fpConst) + 48), JR_JIT);
        g->rs.fdirty |= (bit32(k0 - FC_FIRST)) | (bit32(k1 - FC_FIRST));
        set_single(g, 2 * fd, 1);
        set_single(g, 2 * fd + 1, 1);
        if (update) st_gpr(g, 3, ra);
        slow_regs(g, first, gbit(ra) | (indexed ? gbit(rbOrImm) : 0), update ? gbit(ra) : 0, 0,
                  fpair(fd));
        set_resume(g, first);
        return;
    }
    if (fastLoad)
    {
        u32 k0, k1;
        mb = direct ? g->hpReg : 4;
        mo = direct ? (u32)imm : 0;
        if (kind == FPM_LFS)
        {
            k0 = FC_FIRST + fc_slot_both(g, fd);
            if (xform) ppc_lfsx(c, k0, 4, JR_RAM);
            else ppc_lfs(c, k0, (s32)mo, mb);
            g->rs.fdirty |= bit32(k0 - FC_FIRST);
            set_single(g, 2 * fd, 1);
            set_single(g, 2 * fd + 1, 1);
            if (update) st_gpr(g, 3, ra);
            slow_regs(g, first, gbit(ra) | (indexed ? gbit(rbOrImm) : 0), update ? gbit(ra) : 0, 0,
                      fpair(fd));
            set_resume(g, first);
            return;
        }
        k0 = FC_FIRST + fc_slot(g, 2 * fd, 0);
        if (xform) ppc_lfdx(c, k0, 4, JR_RAM);
        else if (kind == FPM_LFD) ppc_lfd(c, k0, (s32)mo, mb);
        else ppc_lfs(c, k0, (s32)mo, mb);
        g->rs.fdirty |= bit32(k0 - FC_FIRST);
        set_single(g, 2 * fd, kind != FPM_LFD);
        if (kind != FPM_LFD)
        {
            set_single(g, 2 * fd + 1, 1);
            k1 = FC_FIRST + fc_slot(g, 2 * fd + 1, 0);
            if (kind == FPM_LFS) ppc_lfs(c, k1, (s32)mo, mb);
            else if (w) ppc_lfd(c, k1, (s32)(JOFF(fpConst) + 48), JR_JIT);
            else ppc_lfs(c, k1, (s32)mo + 4, mb);
            g->rs.fdirty |= bit32(k1 - FC_FIRST);
        }
        if (update) st_gpr(g, 3, ra);
        slow_regs(g, first, gbit(ra) | (indexed ? gbit(rbOrImm) : 0), update ? gbit(ra) : 0, 0,
                  fpair(fd));
        set_resume(g, first);
        return;
    }
    if (fastStore)
    {
        mb = direct ? g->hpReg : 4;
        mo = direct || sEa ? (u32)imm : 0;
        if (xform && kind == FPM_STFD) ppc_stfdx(c, f0, 4, JR_RAM);
        else if (xform) ppc_stfsx(c, f0, 4, JR_RAM);
        else if (kind == FPM_STFD) ppc_stfd(c, f0, (s32)mo, mb);
        else if (kind == FPM_STFIW)
        {
            if (direct) ppc_addi(c, 4, g->hpReg, imm);
            ppc_put(c, (31u << 26) | (f0 << 21) | (0u << 16) | (4u << 11) | (983u << 1));
        }
        else
        {
            ppc_stfs(c, f0, (s32)mo, mb);
            if (kind == FPM_PSQST && !w) ppc_stfs(c, f1, (s32)mo + 4, mb);
        }
        if (ra != 1 && g->j->cardOn) card_mark(g, (hp || sEa) ? src_reg(g, ra) : 3, (hp || sEa) ? imm : 0);
        if (update) st_gpr(g, 3, ra);
        slow_regs(g, first, gbit(ra) | (indexed ? gbit(rbOrImm) : 0), update ? gbit(ra) : 0,
                  fpair(fd), 0);
        set_resume(g, first);
        return;
    }
    switch (kind)
    {
    case FPM_LFD:
        ppc_lwz(c, 5, 0, 4);
        ppc_lwz(c, 10, 4, 4);
        ppc_stw(c, 5, OFF_PS0(fd), JR_CPU);
        ppc_stw(c, 10, OFF_PS0(fd) + 4, JR_CPU);
        break;
    case FPM_STFD:
        ppc_stw(c, 8, 0, 4);
        ppc_stw(c, 10, 4, 4);
        break;
    case FPM_STFIW:
        ppc_stw(c, 8, 0, 4);
        break;
    case FPM_LFS:
        ppc_lwz(c, 5, 0, 4);
        emit_s2d(g, 8, 5);
        ppc_std(c, 8, OFF_PS0(fd), JR_CPU);
        ppc_std(c, 8, OFF_PS1(fd), JR_CPU);
        break;
    case FPM_STFS:
        ppc_stw(c, 8, 0, 4);
        break;
    case FPM_PSQL:
        if (qtype)
        {
            u32 k;
            for (k = 0; k < (w ? 1u : 2u); k++)
            {
                s32 o = (s32)(k * esize);
                if (qtype == 4 || qtype == 6) ppc_lbz(c, 5, o, 4);
                else if (qtype == 5) ppc_lhz(c, 5, o, 4);
                else ppc_lhz(c, 5, o, 4);
                if (qtype == 6) ppc_extsb(c, 5, 5);
                if (qtype == 7) ppc_extsh(c, 5, 5);
                emit_q2d(g, k ? 10 : 8, 5, qexp);
            }
            if (w)
            {
                ppc_li(c, 10, 0x3FF);
                ppc_sldi(c, 10, 10, 52);
            }
            ppc_std(c, 8, OFF_PS0(fd), JR_CPU);
            ppc_std(c, 10, OFF_PS1(fd), JR_CPU);
            break;
        }
        ppc_lwz(c, 5, 0, 4);
        emit_s2d(g, 8, 5);
        if (w)
        {
            ppc_li(c, 10, 0x3FF);
            ppc_sldi(c, 10, 10, 52);
        }
        else
        {
            ppc_lwz(c, 5, 4, 4);
            emit_s2d(g, 10, 5);
        }
        ppc_std(c, 8, OFF_PS0(fd), JR_CPU);
        ppc_std(c, 10, OFF_PS1(fd), JR_CPU);
        break;
    case FPM_PSQST:
        if (stype >= 4)
        {
            if (size == 1) ppc_stb(c, 8, 0, 4);
            else if (size == 2) ppc_sth(c, 8, 0, 4);
            else ppc_stw(c, 8, 0, 4);
            break;
        }
        if (!w) ppc_stw(c, 10, 4, 4);
        ppc_stw(c, 8, 0, 4);
        break;
    }
    if (store && ra != 1 && g->j->cardOn) card_mark(g, (hp || sEa) ? src_reg(g, ra) : 3, (hp || sEa) ? imm : 0);
    if (kind == FPM_LFD)
    {
        fc_drop(g, 2 * fd);
        set_single(g, 2 * fd, 0);
    }
    else if (kind == FPM_LFS || kind == FPM_PSQL)
    {
        fc_drop(g, 2 * fd);
        fc_drop(g, 2 * fd + 1);
        set_single(g, 2 * fd, 1);
        set_single(g, 2 * fd + 1, 1);
    }
    if (update) st_gpr(g, 3, ra);
    slow_regs(g, first, gbit(ra) | (indexed ? gbit(rbOrImm) : 0), update ? gbit(ra) : 0,
              store ? fpair(fd) : 0,
              store ? 0 : fpair(fd));
    set_resume(g, first);
}

static int emit_fp_move(Gen *g, u32 op, int paired)
{
    CxPpcCode *c = &g->c;
    u32 d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, xo = (op >> 1) & 1023;
    u32 first = g->nSlow, half;
    if (op & 1) return 0;
    if (xo != 40 && xo != 72 && xo != 136 && xo != 264 && !(paired && (xo == 528 || xo == 560 || xo == 592 || xo == 624)))
        return 0;
    check_fp(g);
    if (xo >= 528)
    {
        u32 src0 = 2 * a + ((xo == 592 || xo == 624) ? 1 : 0), src1 = 2 * b + ((xo == 560 || xo == 624) ? 1 : 0);
        int s0 = is_single(g, src0), s1 = is_single(g, src1);
        ppc_fmr(c, 0, fc_reg(g, src0));
        ppc_fmr(c, 9, fc_reg(g, src1));
        fc_set(g, 2 * d, 0);
        fc_set(g, 2 * d + 1, 9);
        set_single(g, 2 * d, s0);
        set_single(g, 2 * d + 1, s1);
        set_resume(g, first);
        return 1;
    }
    for (half = 0; half < (paired ? 2u : 1u); half++)
    {
        u32 src = fc_reg(g, 2 * b + half);
        int sgl = is_single(g, 2 * b + half);
        if (xo == 40) ppc_fneg(c, 0, src);
        else if (xo == 136) ppc_fnabs(c, 0, src);
        else if (xo == 264) ppc_fabs(c, 0, src);
        else ppc_fmr(c, 0, src);
        fc_set(g, 2 * d + half, 0);
        set_single(g, 2 * d + half, sgl);
    }
    set_resume(g, first);
    return 1;
}

static void fp_a(CxPpcCode *c, u32 opcd, u32 d, u32 a, u32 b, u32 cc, u32 xo)
{
    ppc_put(c, (opcd << 26) | (d << 21) | (a << 16) | (b << 11) | (cc << 6) | (xo << 1));
}

static void emit_force25_2(Gen *g, u32 srcA, u32 srcB)
{
    CxPpcCode *c = &g->c;
    const s32 k = (s32)JOFF(fpConst);
    static const u32 T[2] = { 3, 8 }, D[2] = { 4, 9 }, R[2] = { 5, 10 }, AB[2] = { 6, 11 }, CMP[2] = { 7, 12 };
    u32 src[2], n = srcB == 0xFFFFFFFFu ? 1 : 2, h;
    src[0] = srcA;
    src[1] = srcB;
    ppc_lfd(c, 0, k + 24, JR_JIT);
    ppc_lfd(c, 1, k + 32, JR_JIT);
    ppc_lfd(c, 2, k + 40, JR_JIT);
    for (h = 0; h < n; h++) ppc_fmul(c, T[h], src[h], 0);
    for (h = 0; h < n; h++) ppc_fsub(c, D[h], T[h], src[h]);
    for (h = 0; h < n; h++) ppc_fsub(c, R[h], T[h], D[h]);
    for (h = 0; h < n; h++) ppc_fabs(c, AB[h], src[h]);
    for (h = 0; h < n; h++) ppc_fsub(c, CMP[h], AB[h], 1);
    for (h = 0; h < n; h++) fp_a(c, 63, R[h], CMP[h], src[h], R[h], 23);
    for (h = 0; h < n; h++) ppc_fsub(c, CMP[h], 2, AB[h]);
    for (h = 0; h < n; h++) fp_a(c, 63, R[h], CMP[h], src[h], R[h], 23);
}

static int fp_exc_enabled(const Gen *g)
{
    return (g->fpscrMode & 0xF8) && !(g->j->sys->cpu.fastFpu && g->j->fpEnNative);
}

static int emit_fp_arith(Gen *g, u32 op)
{
    CxPpcCode *c = &g->c;
    u32 opcd = op >> 26, d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, cc = (op >> 6) & 31;
    u32 xo = (op >> 1) & 31, first = g->nSlow, h, nh;
    u32 fa[2], fb[2], fcr[2], need25[2], dst[2] = { 0, 0 };
    int paired = opcd == 4, single = opcd != 63, direct = 0;
    u32 hostOp = single ? 59 : 63;
    if (!g->j->sys->cpu.fastFpu || !cx_fast_fpu_op(op)) return 0;
    if (fp_exc_enabled(g)) return 0;
    check_fp(g);
    check_fpscr(g);
    nh = paired ? 2u : 1u;
    for (h = 0; h < nh; h++)
    {
        u32 ia = 2 * a + h, ib = 2 * b + h, ic = 2 * cc + h;
        if (paired && (xo == 12 || xo == 14)) ic = 2 * cc;
        if (paired && (xo == 13 || xo == 15)) ic = 2 * cc + 1;
        fa[h] = fb[h] = fcr[h] = 0;
        need25[h] = 0;
        switch (xo)
        {
        case 10: case 11:
            if ((xo == 10) == (h == 0))
            {
                fa[h] = fc_reg(g, 2 * a);
                fb[h] = fc_reg(g, 2 * b + 1);
            }
            else
                fcr[h] = fc_reg(g, 2 * cc + h);
            break;
        case 18: case 20: case 21:
            fa[h] = fc_reg(g, ia);
            fb[h] = fc_reg(g, ib);
            break;
        case 12: case 13: case 25:
            fcr[h] = fc_reg(g, ic);
            need25[h] = single && !is_single(g, ic) && !g->j->fastMul;
            fa[h] = fc_reg(g, ia);
            break;
        default:
            fcr[h] = fc_reg(g, ic);
            need25[h] = single && !is_single(g, ic) && !g->j->fastMul;
            fa[h] = fc_reg(g, ia);
            fb[h] = fc_reg(g, ib);
            break;
        }
    }
    if (need25[0] || (nh == 2 && need25[1]))
    {
        if (need25[0] && nh == 2 && need25[1] && fcr[0] == fcr[1])
        {
            emit_force25_2(g, fcr[0], 0xFFFFFFFFu);
            fcr[0] = fcr[1] = 5;
        }
        else if (need25[0] && nh == 2 && need25[1])
        {
            emit_force25_2(g, fcr[0], fcr[1]);
            fcr[0] = 5;
            fcr[1] = 10;
        }
        else if (need25[0])
        {
            emit_force25_2(g, fcr[0], 0xFFFFFFFFu);
            fcr[0] = 5;
        }
        else
        {
            emit_force25_2(g, fcr[1], 0xFFFFFFFFu);
            fcr[1] = 5;
        }
    }
    {
        int ni = (g->fpscrMode & 0x04) && g->j->niFlush;
        if (!ni)
        {
            if (!paired && single) dst[0] = dst[1] = FC_FIRST + fc_slot_both(g, d);
            else
            {
                dst[0] = FC_FIRST + fc_slot(g, 2 * d, 0);
                dst[1] = paired ? FC_FIRST + fc_slot(g, 2 * d + 1, 0) : 0;
            }
            direct = !(paired && (fa[0] == dst[1] || fb[0] == dst[1] || fcr[0] == dst[1]));
        }
    }
    for (h = nh; h-- > 0;)
    {
        u32 rr[2], nr = 1, t;
        rr[0] = direct ? dst[h] : 12 + h;
        for (t = 0; t < nr; t++)
        {
        u32 r = rr[t];
        switch (xo)
        {
        case 10: case 11:
            if ((xo == 10) == (h == 0)) fp_a(c, 59, r, fa[h], fb[h], 0, 21);
            else ppc_frsp(c, r, fcr[h]);
            break;
        case 18: case 20: case 21:
            fp_a(c, hostOp, r, fa[h], fb[h], 0, xo);
            break;
        case 12: case 13: case 25:
            fp_a(c, hostOp, r, fa[h], 0, fcr[h], 25);
            break;
        default:
            fp_a(c, hostOp, r, fa[h], fb[h], fcr[h], xo == 14 || xo == 15 ? 29 : xo);
            break;
        }
        }
    }
    if ((g->fpscrMode & 0x04) && g->j->niFlush)
    {
        static const u32 AB[2] = { 3, 8 }, SUB[2] = { 4, 9 }, Z[2] = { 6, 11 };
        ppc_lfd(c, 1, (s32)(JOFF(fpConst) + (single ? 0 : 8)), JR_JIT);
        ppc_lfd(c, 2, (s32)(JOFF(fpConst) + 16), JR_JIT);
        for (h = 0; h < nh; h++) ppc_fabs(c, AB[h], 12 + h);
        for (h = 0; h < nh; h++) ppc_fsub(c, SUB[h], AB[h], 1);
        for (h = 0; h < nh; h++) ppc_fmul(c, Z[h], 12 + h, 2);
        for (h = 0; h < nh; h++) fp_a(c, 63, 12 + h, SUB[h], Z[h], 12 + h, 23);
        if (g_cxFprf)
        {
            ppc_lfd(c, 1, (s32)(JOFF(fpConst) + 48), JR_JIT);
            fp_a(c, single ? 59 : 63, 0, 12, 0, 1, 25);
        }
    }
    if (direct)
    {
        g->rs.fdirty |= bit32(dst[0] - FC_FIRST);
        set_single(g, 2 * d, 0);
        if (paired)
        {
            g->rs.fdirty |= bit32(dst[1] - FC_FIRST);
            set_single(g, 2 * d + 1, 0);
        }
        else if (single)
        {
            g->rs.fdirty |= bit32(dst[1] - FC_FIRST);
            set_single(g, 2 * d + 1, 0);
        }
    }
    else
    {
        if (!paired && single)
        {
            u32 k = fc_slot_both(g, d);
            ppc_fmr(c, FC_FIRST + k, 12);
            g->rs.fdirty |= 1u << k;
        }
        else
        {
            fc_set(g, 2 * d, 12);
            if (paired) fc_set(g, 2 * d + 1, 13);
        }
    }
    if (single)
    {
        set_single(g, 2 * d, 1);
        set_single(g, 2 * d + 1, 1);
    }
    set_resume(g, first);
    return 1;
}

static void fcmp_nan_stub(Gen *g, u32 op, u32 fa, u32 fb, u32 hostField)
{
    Slow *sl = &g->slow[g->nSlow - 1];
    u32 opcd = op >> 26, xo = (op >> 1) & 0x3FF;
    if (!g->j->sys->cpu.fastFpu || !g->j->fcmpC) return;
    sl->fcmpNan = 1;
    sl->fcmpA = fa;
    sl->fcmpB = fb;
    sl->fcmpOrdered = opcd == 63 ? xo == 32 : (xo == 32 || xo == 96);
    sl->fcmpField = hostField;
    sl->fcmpJoin = g->c.pos;
    g->slowWords += 32;
}

static int emit_fpscr_bits(Gen *g, u32 op)
{
    CxPpcCode *c = &g->c;
    u32 skip, p, xo = (op >> 1) & 0x3FF;
    if (!g->j->sys->cpu.fastFpu || !g->j->fpscrNative || (op & 1)) return 0;
    check_fp(g);
    check_fpscr(g);
    if (xo == 711) fc_flush(g, 2 * ((op >> 11) & 31));
    if (g_cxFprf)
    {
        ppc_put(c, (63u << 26) | (0u << 21) | (583u << 1));
        ppc_stfd(c, 0, (s32)JOFF(fpScratch), JR_JIT);
        ppc_lwz(c, 5, (s32)JOFF(fpScratch) + 4, JR_JIT);
    }
    ppc_mr(c, 3, JR_CPU);
    ppc_li32u(c, 4, op);
    call_c_kind(g, (const void *)cx_jit_fpscr_bits, 1);
    if (g_cxFprf && xo != 583) fprf_shadow_to_host(c);
    if (xo == 583)
    {
        fc_drop(g, 2 * ((op >> 21) & 31));
        set_single(g, 2 * ((op >> 21) & 31), 0);
    }
    ppc_cmplwi(c, 0, 3, g->fpscrMode & 0xFC);
    skip = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    p = g->pending;
    g->pending = p + 1;
    exit_to(g, g->pc + 4);
    g->pending = p;
    ppc_patch_here(c, skip);
    g->fusePc = 0;
    return 1;
}

static int emit_mcrfs(Gen *g, u32 op)
{
    CxPpcCode *c = &g->c;
    u32 crfd = (op >> 23) & 7, crfs = (op >> 18) & 7;
    if (!g->j->sys->cpu.fastFpu || !g->j->fcmpC || fp_exc_enabled(g)) return 0;
    check_fp(g);
    check_fpscr(g);
    if (g_cxFprf)
    {
        ppc_put(c, (63u << 26) | (0u << 21) | (583u << 1));
        ppc_stfd(c, 0, (s32)JOFF(fpScratch), JR_JIT);
        ppc_lwz(c, 5, (s32)JOFF(fpScratch) + 4, JR_JIT);
    }
    ppc_mr(c, 3, JR_CPU);
    ppc_li(c, 4, (s32)crfs);
    call_c_kind(g, (const void *)cx_jit_mcrfs, 1);
    if (g->hcr && crfd == 0)
    {
        ppc_rlwinm(c, 0, 3, 24, 4, 7);
        ppc_put(c, 0x7C100120u | (0u << 21) | (0x40u << 12));
    }
    else
    {
        u32 cr = rc_reg(g, G_CR);
        ppc_rlwimi(c, cr, 3, (32 - 4 * (crfd + 1)) & 31, 4 * crfd, 4 * crfd + 3);
        rc_dirty(g, cr);
    }
    g->fusePc = 0;
    return 1;
}

static int emit_fcmp(Gen *g, u32 op, u32 half)
{
    CxPpcCode *c = &g->c;
    u32 crf = (op >> 23) & 7, a = (op >> 16) & 31, b = (op >> 11) & 31, first = g->nSlow, fa, fb, cr;
    int fpcc = !g->j->sys->cpu.fastFpu || g->j->fpccAlways;
    if (fp_exc_enabled(g)) return 0;
    check_fp(g);
    check_fpscr(g);
    fa = fc_reg(g, 2 * a + half);
    fb = fc_reg(g, 2 * b + half);
    if (g->hcr)
    {
        u32 hf = crf == 0 ? 1 : 0;
        cr = crf ? rc_reg(g, G_CR) : 0;
        ppc_fcmpu(c, hf, fa, fb);
        add_slow(g, ppc_bc_fwd(c, 12, hf, PPC_UN));
        fcmp_nan_stub(g, op, fa, fb, hf);
        if (!fpcc && !crf)
        {
            set_resume(g, first);
            return 1;
        }
        ppc_put(c, 0x7C000026u | (0u << 21) | (1u << 20) | ((0x80u >> hf) << 12));
        if (hf) ppc_rlwinm(c, 0, 0, 4, 0, 3);
        if (crf)
        {
            ppc_rlwimi(c, cr, 0, (32 - crf * 4) & 31, crf * 4, crf * 4 + 3);
            rc_dirty(g, cr);
        }
    }
    else
    {
    cr = rc_reg(g, G_CR);
    ppc_fcmpu(c, 1, fa, fb);
    add_slow(g, ppc_bc_fwd(c, 12, 1, PPC_UN));
    fcmp_nan_stub(g, op, fa, fb, 1);
    ppc_put(c, 0x7C000026u | (0u << 21) | (1u << 20) | (0x40u << 12));
    ppc_rlwinm(c, 0, 0, 4, 0, 3);
    ppc_rlwimi(c, cr, 0, (32 - crf * 4) & 31, crf * 4, crf * 4 + 3);
    rc_dirty(g, cr);
    }
    if (fpcc)
    {
        ppc_lwz(c, 5, (s32)offsetof(CxGekko, fpscr), JR_CPU);
        ppc_rlwimi(c, 5, 0, 16, 16, 19);
        ppc_stw(c, 5, (s32)offsetof(CxGekko, fpscr), JR_CPU);
    }
    set_resume(g, first);
    return 1;
}

static int emit_estimate(Gen *g, u32 op)
{
    CxPpcCode *c = &g->c;
    u32 opcd = op >> 26, d = (op >> 21) & 31, b = (op >> 11) & 31, xo = (op >> 1) & 31, first = g->nSlow;
    const s32 scr = (s32)JOFF(fpScratch);
    int paired = opcd == 4, root = xo == 26, both = paired || !root;
    if (!g->j->sys->cpu.fastFpu || fp_exc_enabled(g) || (op & 1)) return 0;
    check_fp(g);
    check_fpscr(g);
    if (!paired && !g->j->estMemory)
    {
        u32 toC[6], nC = 0, done = 0, k;
        if (g->j->estNative)
        {
            const s32 tab = (s32)JOFF(estTab) + (root ? 0 : 256);
            g->fifoLive = 0;
            ppc_stfd(c, fc_reg(g, 2 * b), scr, JR_JIT);
            ppc_ld(c, 6, scr, JR_JIT);
            ppc_rldicl(c, 7, 6, 12, 53);
            if (root)
            {
                ppc_cmpdi(c, 0, 6, 0);
                toC[nC++] = ppc_bc_fwd(c, 12, 0, PPC_LT);
            }
            ppc_cmpwi(c, 0, 7, 0);
            toC[nC++] = ppc_bc_fwd(c, 12, 0, PPC_EQ);
            ppc_cmpwi(c, 0, 7, root ? 0x7FF : 895);
            toC[nC++] = ppc_bc_fwd(c, 12, 0, root ? PPC_EQ : PPC_LT);
            if (root)
            {
                ppc_li(c, 8, 0xBFC);
                ppc_subf(c, 8, 7, 8);
                ppc_rlwinm(c, 8, 8, 31, 1, 31);
                ppc_sldi(c, 8, 8, 52);
                ppc_rldicl(c, 11, 6, 16, 60);
                ppc_rlwimi(c, 11, 7, 4, 27, 27);
                ppc_rldicl(c, 10, 6, 27, 53);
            }
            else
            {
                ppc_cmpwi(c, 0, 7, 1149);
                toC[nC++] = ppc_bc_fwd(c, 4, 0, PPC_LT);
                ppc_cmpwi(c, 0, 7, 0x7FF);
                toC[nC++] = ppc_bc_fwd(c, 12, 0, PPC_EQ);
                ppc_subfic(c, 8, 7, 0x7FD);
                ppc_sldi(c, 8, 8, 52);
                ppc_rldicr(c, 7, 6, 0, 0);
                ppc_or(c, 8, 8, 7);
                ppc_rldicl(c, 11, 6, 17, 59);
                ppc_rldicl(c, 10, 6, 27, 54);
            }
            ppc_rlwinm(c, 11, 11, 3, 0, 28);
            ppc_addi(c, 11, 11, tab);
            ppc_lwzx(c, 6, 11, JR_JIT);
            ppc_addi(c, 11, 11, 4);
            ppc_lwzx(c, 7, 11, JR_JIT);
            ppc_mullw(c, 7, 7, 10);
            if (root)
            {
                ppc_add(c, 6, 6, 7);
                ppc_sldi(c, 6, 6, 26);
            }
            else
            {
                ppc_addi(c, 7, 7, 1);
                ppc_rlwinm(c, 7, 7, 31, 1, 31);
                ppc_subf(c, 6, 7, 6);
                ppc_sldi(c, 6, 6, 29);
            }
            ppc_or(c, 6, 6, 8);
            ppc_std(c, 6, scr, JR_JIT);
            ppc_lfd(c, 1, scr, JR_JIT);
            done = ppc_b_fwd(c);
            for (k = 0; k < nC; k++) ppc_patch_here(c, toC[k]);
        }
        ppc_fmr(c, 1, fc_reg(g, 2 * b));
        call_c_kind(g, root ? (const void *)cx_jit_est_rsqrt : (const void *)cx_jit_est_recip, 1);
        ppc_fcmpu(c, 0, 1, 1);
        add_slow(g, ppc_bc_fwd(c, 12, 0, PPC_UN));
        if (done) ppc_patch_here(c, done);
        if (g_cxFprf)
        {
            ppc_lfd(c, 0, (s32)(JOFF(fpConst) + 48), JR_JIT);
            ppc_fmul(c, 0, 1, 0);
        }
        slow_regs(g, first, 0, 0, fpair(b), fpair(d));
        fc_set(g, 2 * d, 1);
        if (both) fc_set(g, 2 * d + 1, 1);
        set_single(g, 2 * d, !root);
        if (both) set_single(g, 2 * d + 1, 1);
        set_resume(g, first);
        return 1;
    }
    ppc_stfd(c, fc_reg(g, 2 * b), scr, JR_JIT);
    if (paired) ppc_stfd(c, fc_reg(g, 2 * b + 1), scr + 8, JR_JIT);
    ppc_mr(c, 3, JR_CPU);
    ppc_li32u(c, 4, op);
    ppc_addi(c, 5, JR_JIT, scr);
    ppc_mr(c, 6, 5);
    call_c(g, (const void *)cx_interp_estimate);
    ppc_cmpwi(c, 0, 3, 0);
    add_slow(g, ppc_bc_fwd(c, 12, 0, PPC_EQ));
    ppc_lfd(c, 12, scr, JR_JIT);
    if (both) ppc_lfd(c, 13, scr + 8, JR_JIT);
    if (g_cxFprf)
    {
        ppc_lfd(c, 0, (s32)(JOFF(fpConst) + 48), JR_JIT);
        ppc_fmul(c, 0, 12, 0);
    }
    slow_regs(g, first, 0, 0, fpair(b), fpair(d));
    fc_set(g, 2 * d, 12);
    if (both) fc_set(g, 2 * d + 1, 13);
    set_single(g, 2 * d, !(root && !paired));
    if (both) set_single(g, 2 * d + 1, 1);
    set_resume(g, first);
    return 1;
}

static int emit_frsp(Gen *g, u32 op)
{
    CxPpcCode *c = &g->c;
    u32 d = (op >> 21) & 31, b = (op >> 11) & 31, first = g->nSlow;
    if (!g->j->sys->cpu.fastFpu || fp_exc_enabled(g)) return 0;
    check_fp(g);
    check_fpscr(g);
    ppc_frsp(c, 12, fc_reg(g, 2 * b));
    if ((g->fpscrMode & 0x04) && g->j->niFlush)
    {
        ppc_lfd(c, 1, (s32)JOFF(fpConst), JR_JIT);
        ppc_lfd(c, 2, (s32)(JOFF(fpConst) + 16), JR_JIT);
        ppc_fabs(c, 3, 12);
        ppc_fsub(c, 4, 3, 1);
        ppc_fmul(c, 6, 12, 2);
        fp_a(c, 63, 12, 4, 6, 12, 23);
    }
    fc_set(g, 2 * d, 12);
    fc_set(g, 2 * d + 1, 12);
    set_single(g, 2 * d, 1);
    set_single(g, 2 * d + 1, 1);
    set_resume(g, first);
    return 1;
}

static int emit_fctiw(Gen *g, u32 op, int toZero)
{
    CxPpcCode *c = &g->c;
    u32 d = (op >> 21) & 31, b = (op >> 11) & 31, first = g->nSlow, src, at;
    const s32 o = (s32)JOFF(fpScratch);
    if (!g->j->sys->cpu.fastFpu || fp_exc_enabled(g)) return 0;
    check_fp(g);
    check_fpscr(g);
    src = fc_reg(g, 2 * b);
    ppc_put(c, (63u << 26) | (0u << 21) | (src << 11) | ((toZero ? 15u : 14u) << 1));
    ppc_addi(c, 9, JR_JIT, o + 4);
    ppc_put(c, (31u << 26) | (0u << 21) | (0u << 16) | (9u << 11) | (983u << 1));
    ppc_lwz(c, 5, o + 4, JR_JIT);
    ppc_lis(c, 7, (s32)(s16)0xFFF8);
    ppc_cmpwi(c, 0, 5, 0);
    at = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_stfd(c, src, o + 8, JR_JIT);
    ppc_lwz(c, 6, o + 8, JR_JIT);
    ppc_rlwinm(c, 6, 6, 1, 31, 31);
    ppc_or(c, 7, 7, 6);
    ppc_patch_here(c, at);
    ppc_stw(c, 7, o, JR_JIT);
    ppc_lfd(c, 12, o, JR_JIT);
    fc_set(g, 2 * d, 12);
    set_resume(g, first);
    return 1;
}

static int emit_fsel(Gen *g, u32 op, int paired)
{
    CxPpcCode *c = &g->c;
    u32 d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, cc = (op >> 6) & 31, first = g->nSlow, h;
    u32 fa[2], fb[2], fcr[2];
    int sgl[2];
    if (op & 1) return 0;
    check_fp(g);
    for (h = 0; h < (paired ? 2u : 1u); h++)
    {
        fa[h] = fc_reg(g, 2 * a + h);
        fb[h] = fc_reg(g, 2 * b + h);
        fcr[h] = fc_reg(g, 2 * cc + h);
        sgl[h] = is_single(g, 2 * b + h) && is_single(g, 2 * cc + h);
    }
    for (h = 0; h < (paired ? 2u : 1u); h++) fp_a(c, 63, 12 + h, fa[h], fb[h], fcr[h], 23);
    fc_set(g, 2 * d, 12);
    set_single(g, 2 * d, sgl[0]);
    if (paired)
    {
        fc_set(g, 2 * d + 1, 13);
        set_single(g, 2 * d + 1, sgl[1]);
    }
    set_resume(g, first);
    return 1;
}

static int emit_native(Gen *g, u32 op)
{
    CxPpcCode *c = &g->c;
    u32 opcd = op >> 26, d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, rc = op & 1;
    s32 simm = (s32)(s16)(op & 0xFFFF);
    u32 uimm = op & 0xFFFF;
    switch (opcd)
    {
    case 14:
    case 15:
    {
        int known = a == 0 || (g->kmask & bit32(a));
        u32 kv = (a ? g->kval[a] : 0) + (opcd == 14 ? (u32)simm : uimm << 16);
#if CX_JIT_WIDE
        u32 id = 0, off = 0;
        if (a) sym_get(g, a, &id, &off);
        sym_set(g, d, id, off + (opcd == 14 ? (u32)simm : uimm << 16));
#endif
        u32 s = a ? src_reg(g, a) : 0, dd = dst_reg(g, d);
        if (a == 0) li32_guest(g, dd, opcd == 14 ? (u32)simm : uimm << 16);
        else if (opcd == 14) ppc_addi(c, dd, s, simm);
        else ppc_addis(c, dd, s, simm);
        rc_dirty(g, dd);
        if (known)
        {
            g->kval[d] = kv;
            g->kmask |= bit32(d);
        }
        return 1;
    }
    case 24: case 25: case 26: case 27: case 28: case 29:
    {
        int kd = (g->kmask & bit32(d)) != 0;
        u32 kvd = g->kval[d];
        u32 s = src_reg(g, d), dd = dst_reg(g, a);
        if (opcd >= 28)
        {
            if (opcd == 28) ppc_li32u(c, 0, uimm);
            else ppc_li32u(c, 0, uimm << 16);
            ppc_and(c, dd, s, 0);
        }
        else
            ppc_put(c, (opcd << 26) | (s << 21) | (dd << 16) | uimm);
        rc_dirty(g, dd);
        if (opcd >= 28) update_cr0(g, dd);
        else if (opcd <= 25 && kd)
        {
            g->kval[a] = kvd | (opcd == 24 ? uimm : uimm << 16);
            g->kmask |= bit32(a);
#if CX_JIT_WIDE
            sym_set(g, a, 0, g->kval[a]);
#endif
        }
        return 1;
    }
    case 7:
    {
        u32 s = src_reg(g, a), dd = dst_reg(g, d);
        ppc_mulli(c, dd, s, simm);
        rc_dirty(g, dd);
        return 1;
    }
    case 12: case 13:
        if (g->j->dense & CX_JIT_DENSE_CARRYIN) ppc_clrldi(c, 3, src_reg(g, a), 32);
        else
        {
        ld_gpr(g, 3, a);
        ppc_clrldi(c, 3, 3, 32);
        }
        ppc_li32u(c, 4, (u32)simm);
        ppc_add(c, 5, 3, 4);
        st_gpr(g, 5, d);
        store_ca_from_sum(g, 5);
        if (opcd == 13) update_cr0(g, 5);
        return 1;
    case 8:
        if (g->j->dense & CX_JIT_DENSE_CARRYIN)
        {
            u32 sa = src_reg(g, a);
            ppc_nor(c, 3, sa, sa);
        }
        else
        {
        ld_gpr(g, 3, a);
        ppc_nor(c, 3, 3, 3);
        }
        ppc_clrldi(c, 3, 3, 32);
        ppc_li32u(c, 4, (u32)simm);
        ppc_add(c, 5, 3, 4);
        ppc_addi(c, 5, 5, 1);
        st_gpr(g, 5, d);
        store_ca_from_sum(g, 5);
        return 1;
    case 10: case 11:
        emit_compare(g, d >> 2, src_reg(g, a), 1, 0, opcd == 11 ? (u32)simm : uimm, opcd == 10);
        return 1;
    case 20: case 21: case 23:
    {
        u32 s = src_reg(g, d), sb = opcd == 23 ? src_reg(g, b) : 0;
        u32 dd = opcd == 20 ? src_reg(g, a) : dst_reg(g, a);
        if (opcd == 20) ppc_rlwimi(c, dd, s, b, (op >> 6) & 31, (op >> 1) & 31);
        else if (opcd == 21) ppc_rlwinm(c, dd, s, b, (op >> 6) & 31, (op >> 1) & 31);
        else ppc_put(c, (23u << 26) | (s << 21) | (dd << 16) | (sb << 11) | (op & 0x7FE));
        rc_dirty(g, dd);
#if CX_JIT_WIDE
        if (opcd == 20) g->kmask &= ~bit32(a);
#endif
        if (rc) update_cr0(g, dd);
        return 1;
    }
    case 32: emit_load(g, d, a, 0, uimm, 4, 0, 0); return 1;
    case 33: if (a == 0 || a == d) return 0; emit_load(g, d, a, 0, uimm, 4, 0, 1); return 1;
    case 34: emit_load(g, d, a, 0, uimm, 1, 0, 0); return 1;
    case 35: if (a == 0 || a == d) return 0; emit_load(g, d, a, 0, uimm, 1, 0, 1); return 1;
    case 40: emit_load(g, d, a, 0, uimm, 2, 0, 0); return 1;
    case 41: if (a == 0 || a == d) return 0; emit_load(g, d, a, 0, uimm, 2, 0, 1); return 1;
    case 42: emit_load(g, d, a, 0, uimm, 2, 1, 0); return 1;
    case 43: if (a == 0 || a == d) return 0; emit_load(g, d, a, 0, uimm, 2, 1, 1); return 1;
    case 36: emit_store(g, d, a, 0, uimm, 4, 0); return 1;
    case 46: emit_multiple(g, d, a, uimm, 0, 0); return 1;
    case 47: emit_multiple(g, d, a, uimm, 1, 0); return 1;
    case 37: if (a == 0) return 0; emit_store(g, d, a, 0, uimm, 4, 1); return 1;
    case 38: emit_store(g, d, a, 0, uimm, 1, 0); return 1;
    case 39: if (a == 0) return 0; emit_store(g, d, a, 0, uimm, 1, 1); return 1;
    case 44: emit_store(g, d, a, 0, uimm, 2, 0); return 1;
    case 45: if (a == 0) return 0; emit_store(g, d, a, 0, uimm, 2, 1); return 1;
    case 19:
        switch ((op >> 1) & 0x3FF)
        {
        case 150: return 1;
        case 0:
        case 257: case 129: case 289: case 225: case 33: case 449: case 417: case 193:
        {
            u32 cr;
            if (g->hcr)
            {
                u32 bd = (op >> 21) & 31, ba = (op >> 16) & 31, bb = (op >> 11) & 31, xo = (op >> 1) & 0x3FF, gx;
                if (xo == 0)
                {
                    u32 fd = (op >> 23) & 7, fs = (op >> 18) & 7;
                    if (fd == fs) return 1;
                    cr = rc_reg(g, G_CR);
                    if (fd == 0)
                    {
                        ppc_rlwinm(c, 0, cr, (4 * fs - 4) & 31, 0, 31);
                        ppc_put(c, 0x7C100120u | (0u << 21) | ((0x80u >> 1) << 12));
                        return 1;
                    }
                    if (fs == 0)
                    {
                        ppc_put(c, 0x7C100026u | (0u << 21) | ((0x80u >> 1) << 12));
                        ppc_rlwimi(c, cr, 0, (4 - 4 * fd) & 31, 4 * fd, 4 * fd + 3);
                    }
                    else
                        ppc_rlwimi(c, cr, cr, (4 * fs - 4 * fd) & 31, 4 * fd, 4 * fd + 3);
                    rc_dirty(g, cr);
                    return 1;
                }
                if (bd <= 3 && ba <= 3 && bb <= 3)
                {
                    ppc_put(c, op + (4u << 21) + (4u << 16) + (4u << 11));
                    return 1;
                }
                if (bd <= 3 || ba <= 3 || bb <= 3) return 0;
                cr = rc_reg(g, G_CR);
                if (ba == bb && ba == bd && (xo == 289 || xo == 193))
                {
                    if (xo == 289)
                    {
                        if (bd < 16) ppc_oris(c, cr, cr, 0x8000u >> bd);
                        else ppc_ori(c, cr, cr, 0x8000u >> (bd - 16));
                    }
                    else ppc_rlwinm(c, cr, cr, 0, (bd + 1) & 31, (bd + 31) & 31);
                }
                else
                {
                    switch (xo)
                    {
                    case 257: gx = 28; break;
                    case 129: gx = 60; break;
                    case 289: gx = 284; break;
                    case 225: gx = 476; break;
                    case 33: gx = 124; break;
                    case 449: gx = 444; break;
                    case 417: gx = 412; break;
                    default: gx = 316; break;
                    }
                    ppc_rlwinm(c, 5, cr, (ba + 1) & 31, 31, 31);
                    ppc_rlwinm(c, 6, cr, (bb + 1) & 31, 31, 31);
                    ppc_put(c, (31u << 26) | (5u << 21) | (5u << 16) | (6u << 11) | (gx << 1));
                    ppc_rlwimi(c, cr, 5, (31 - bd) & 31, bd, bd);
                }
                rc_dirty(g, cr);
                return 1;
            }
            cr = rc_reg(g, G_CR);
            ppc_mtcrf(c, 0xFF, cr);
            ppc_put(c, op);
            ppc_mfcr(c, cr);
            rc_dirty(g, cr);
            return 1;
        }
        }
        return 0;
    case 48: case 50: case 52: case 54:
    case 49: case 51: case 53: case 55:
    {
        static const int kinds[4] = { FPM_LFS, FPM_LFD, FPM_STFS, FPM_STFD };
        int update = opcd & 1;
        if (update && a == 0) return 0;
        emit_fp_mem(g, kinds[(opcd - 48) >> 1], d, a, 0, uimm, update, 0, 0);
        return 1;
    }
    case 56: case 57: case 60: case 61:
    {
        int update = opcd & 1;
        if (update && a == 0) return 0;
        emit_fp_mem(g, opcd < 60 ? FPM_PSQL : FPM_PSQST, d, a, 0, (u32)(((s32)(op << 20)) >> 20) & 0xFFFF, update,
                    (op >> 15) & 1, (op >> 12) & 7);
        return 1;
    }
    case 59:
        if (((op >> 1) & 31) == 24) return emit_estimate(g, op);
        return emit_fp_arith(g, op);
    case 63:
        if (((op >> 1) & 31) == 26) return emit_estimate(g, op);
        if (((op >> 1) & 31) == 23 && ((op >> 1) & 16)) return emit_fsel(g, op, 0);
        if (!(op & 1) && ((op >> 1) & 0x3FF) == 12) return emit_frsp(g, op);
        if (!(op & 1) && (((op >> 1) & 0x3FF) == 14 || ((op >> 1) & 0x3FF) == 15))
            return emit_fctiw(g, op, ((op >> 1) & 0x3FF) == 15);
        if ((op >> 1) & 16) return emit_fp_arith(g, op);
        if (((op >> 1) & 0x3FF) == 0 || ((op >> 1) & 0x3FF) == 32) return emit_fcmp(g, op, 0);
        if (((op >> 1) & 0x3FF) == 64) return emit_mcrfs(g, op);
        if (((op >> 1) & 0x3FF) == 38 || ((op >> 1) & 0x3FF) == 70 || ((op >> 1) & 0x3FF) == 134 ||
            ((op >> 1) & 0x3FF) == 583 || ((op >> 1) & 0x3FF) == 711)
            return emit_fpscr_bits(g, op);
        return emit_fp_move(g, op, 0);
    case 4:
        if (((op >> 1) & 0x3F) == 6 || ((op >> 1) & 0x3F) == 7 || ((op >> 1) & 0x3F) == 38 || ((op >> 1) & 0x3F) == 39)
        {
            int update = ((op >> 1) & 0x3F) >= 38;
            if (update && a == 0) return 0;
            emit_fp_mem(g, (op >> 1) & 1 ? FPM_PSQST : FPM_PSQL, d, a, 1, b, update, (op >> 10) & 1, (op >> 7) & 7);
            return 1;
        }
        if (((op >> 1) & 31) == 23) return emit_fsel(g, op, 1);
        if (((op >> 1) & 31) == 24 || ((op >> 1) & 31) == 26) return emit_estimate(g, op);
        if (cx_fast_fpu_op(op)) return emit_fp_arith(g, op);
        if (((op >> 1) & 0x3FF) <= 96 && !(((op >> 1) & 0x3FF) & 31))
            return emit_fcmp(g, op, ((op >> 1) & 0x3FF) >= 64);
        if (((op >> 1) & 31) != 8 && ((op >> 1) & 31) != 16) return 0;
        return emit_fp_move(g, op, 1);
    case 31:
        break;
    default:
        return 0;
    }

    switch ((op >> 1) & 0x3FF)
    {
    case 266: case 40: case 235: case 75: case 11:
    {
#if CX_JIT_WIDE
        if (((op >> 1) & 0x3FF) == 266 && ((g->kmask & bit32(a)) || (g->kmask & bit32(b))))
        {
            u32 id, off, id2, off2;
            sym_get(g, a, &id, &off);
            sym_get(g, b, &id2, &off2);
            sym_set(g, d, id ? id : id2, off + off2);
        }
#endif
        u32 sa = src_reg(g, a), sb = src_reg(g, b), dd = dst_reg(g, d);
        ppc_put(c, (op & ~(0x1Fu << 21 | 0x1Fu << 16 | 0x1Fu << 11 | 1u)) | (dd << 21) | (sa << 16) | (sb << 11));
        rc_dirty(g, dd);
        if (rc) update_cr0(g, dd);
        return 1;
    }
    case 491: case 459:
    {
        u32 sa = src_reg(g, a), sb = src_reg(g, b), spec, done = 0, dd;
        int sign = ((op >> 1) & 0x3FF) == 491;
        if (sign)
        {
            ppc_extsw(c, 11, sa);
            ppc_extsw(c, 12, sb);
        }
        else
        {
            ppc_clrldi(c, 11, sa, 32);
            ppc_clrldi(c, 12, sb, 32);
        }
        ppc_cmpdi(c, 0, 12, 0);
        spec = ppc_bc_fwd(c, 12, 0, PPC_EQ);
        if (sign)
        {
            ppc_divd(c, 0, 11, 12);
            ppc_li(c, 12, 1);
            ppc_sldi(c, 12, 12, 31);
            ppc_cmpd(c, 0, 0, 12);
            done = ppc_bc_fwd(c, 4, 0, PPC_EQ);
            ppc_patch_here(c, spec);
            ppc_sradi(c, 0, 11, 63);
        }
        else
        {
            ppc_divdu(c, 0, 11, 12);
            done = ppc_b_fwd(c);
            ppc_patch_here(c, spec);
            ppc_li(c, 0, 0);
        }
        ppc_patch_here(c, done);
        dd = dst_reg(g, d);
        ppc_mr(c, dd, 0);
        rc_dirty(g, dd);
        if (rc) update_cr0(g, dd);
        return 1;
    }
    case 104:
    {
        u32 s = src_reg(g, a), dd = dst_reg(g, d);
        ppc_neg(c, dd, s);
        rc_dirty(g, dd);
        if (rc) update_cr0(g, dd);
        return 1;
    }
    case 10: case 138: case 202: case 234:
    case 8: case 136: case 200: case 232:
    {
        u32 xo = (op >> 1) & 0x3FF;
        int sub = xo == 8 || xo == 136 || xo == 200 || xo == 232;
        int direct = (g->j->dense & CX_JIT_DENSE_CARRYIN) != 0;
        if (direct)
        {
            u32 sa = src_reg(g, a);
            if (sub)
            {
                ppc_nor(c, 3, sa, sa);
                ppc_clrldi(c, 3, 3, 32);
            }
            else
                ppc_clrldi(c, 3, sa, 32);
        }
        else
        {
        ld_gpr(g, 3, a);
        if (sub) ppc_nor(c, 3, 3, 3);
        ppc_clrldi(c, 3, 3, 32);
        }
        if (xo == 10 || xo == 138 || xo == 8 || xo == 136)
        {
            if (direct) ppc_clrldi(c, 4, src_reg(g, b), 32);
            else
            {
            ld_gpr(g, 4, b);
            ppc_clrldi(c, 4, 4, 32);
            }
        }
        else if (xo == 234 || xo == 232)
        {
            ppc_li(c, 4, -1);
            ppc_clrldi(c, 4, 4, 32);
        }
        else
            ppc_li(c, 4, 0);
        ppc_add(c, 5, 3, 4);
        if (xo == 8) ppc_addi(c, 5, 5, 1);
        else if (xo != 10)
        {
            load_ca(g, 7);
            ppc_add(c, 5, 5, 7);
        }
        st_gpr(g, 5, d);
        store_ca_from_sum(g, 5);
        if (rc) update_cr0(g, 5);
        return 1;
    }
    case 28: case 60: case 124: case 444: case 412: case 476: case 284: case 316:
    case 24: case 536:
    {
#if CX_JIT_WIDE
        if (((op >> 1) & 0x3FF) == 444 && d == b)
        {
            const int known = (g->kmask & bit32(d)) != 0;
            const u32 kv = g->kval[d];
            u32 id, off, s, dd;
            sym_get(g, d, &id, &off);
            sym_set(g, a, id, off);
            if (d != a)
            {
                s = src_reg(g, d);
                dd = dst_reg(g, a);
                ppc_mr(c, dd, s);
                rc_dirty(g, dd);
                if (known)
                {
                    g->kval[a] = kv;
                    g->kmask |= bit32(a);
                }
            }
            if (rc) update_cr0(g, src_reg(g, a));
            return 1;
        }
#endif
        u32 s = src_reg(g, d), sb = src_reg(g, b), dd = dst_reg(g, a);
        ppc_put(c, (op & ~(0x1Fu << 21 | 0x1Fu << 16 | 0x1Fu << 11 | 1u)) | (s << 21) | (dd << 16) | (sb << 11));
        rc_dirty(g, dd);
        if (rc) update_cr0(g, dd);
        return 1;
    }
    case 954: case 922: case 26:
    {
        u32 s = src_reg(g, d), dd = dst_reg(g, a);
        ppc_put(c, (op & ~(0x1Fu << 21 | 0x1Fu << 16 | 1u)) | (s << 21) | (dd << 16));
        rc_dirty(g, dd);
        if (rc) update_cr0(g, dd);
        return 1;
    }
    case 824:
    {
        u32 sh = b, s = src_reg(g, d), dd, x;
        if (g->caDead[g->insn])
        {
            dd = dst_reg(g, a);
            ppc_srawi(c, dd, s, sh);
            rc_dirty(g, dd);
            if (rc) update_cr0(g, dd);
            return 1;
        }
        if (sh)
        {
            ppc_rlwinm(c, 0, s, 0, 32 - sh, 31);
            ppc_put(c, (31u << 26) | (0u << 21) | (0u << 16) | (26u << 1));
            ppc_rlwinm(c, 0, 0, 27, 31, 31);
            ppc_xori(c, 0, 0, 1);
            ppc_rlwinm(c, 6, s, 1, 31, 31);
            ppc_and(c, 6, 6, 0);
        }
        else
            ppc_li(c, 6, 0);
        dd = dst_reg(g, a);
        ppc_srawi(c, dd, s, sh);
        rc_dirty(g, dd);
        x = rc_reg(g, G_XER);
        ppc_rlwimi(c, x, 6, 29, 2, 2);
        rc_dirty(g, x);
        if (rc) update_cr0(g, dd);
        return 1;
    }
    case 792:
        ld_gpr(g, 3, d);
        if (((op >> 1) & 0x3FF) == 792)
        {
            ld_gpr(g, 4, b);
            ppc_sraw(c, 5, 3, 4);
        }
        else
            ppc_srawi(c, 5, 3, b);
        st_gpr(g, 5, a);
        if (!g->caDead[g->insn]) store_ca_from_host(g);
        if (rc) update_cr0(g, 5);
        return 1;
    case 0: case 32:
    {
        u32 sa = src_reg(g, a), sb = src_reg(g, b);
        emit_compare(g, d >> 2, sa, 0, sb, 0, ((op >> 1) & 0x3FF) == 32);
        return 1;
    }
    case 339:
    case 467:
    {
        u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
        s32 off = spr == 8 ? OFF_LR : spr == 9 ? OFF_CTR : spr == 1 ? OFF_XER : -1;
        if (((op >> 1) & 0x3FF) == 339 && (spr == CX_SPR_TBL || spr == CX_SPR_TBU)) goto tb;
        if (off < 0 && ((op >> 1) & 0x3FF) == 339 && spr != CX_SPR_DEC && spr != CX_SPR_TBL && spr != CX_SPR_TBU &&
            spr != CX_SPR_UPMC1 && spr != CX_SPR_UPMC2 && spr != CX_SPR_UPMC3 && spr != CX_SPR_UPMC4 &&
            spr != CX_SPR_IABR && spr != CX_SPR_WPAR)
        {
            u32 first = g->nSlow;
            add_slow(g, is_user(c));
            ppc_lwz(c, 3, (s32)(offsetof(CxGekko, spr) + 4 * spr), JR_CPU);
            st_gpr(g, 3, d);
            set_resume(g, first);
            return 1;
        }
        if (((op >> 1) & 0x3FF) == 467 && spr >= CX_SPR_GQR0 && spr < CX_SPR_GQR0 + 8)
        {
            u32 first = g->nSlow, v = src_reg(g, d);
            add_slow(g, is_user(c));
            ppc_stw(c, v, (s32)(offsetof(CxGekko, spr) + 4 * spr), JR_CPU);
#if CX_JIT_WIDE
            if (s_state && spr == CX_SPR_GQR0)
            {
                ppc_lwz(c, 4, (s32)offsetof(CxGekko, msr), JR_CPU);
                state_set(c, 4, 4, 5);
            }
#endif
            set_resume(g, first);
            g->stopAfter = 1;
            return 1;
        }
        if (((op >> 1) & 0x3FF) == 467 && spr == CX_SPR_DMAL && g->j->dmalNative)
        {
            u32 first = g->nSlow, v = src_reg(g, d);
            add_slow(g, is_user(c));
            ppc_mr(c, 4, v);
            ppc_mr(c, 3, JR_CPU);
            call_c(g, (const void *)cx_jit_mtspr_dmal);
            set_resume(g, first);
            g->stopAfter = 1;
            return 1;
        }
        if (((op >> 1) & 0x3FF) == 467 && off < 0 && spr != CX_SPR_DEC && spr != CX_SPR_TBL_W && spr != CX_SPR_TBU_W &&
            spr != CX_SPR_PVR && spr != CX_SPR_TBL && spr != CX_SPR_TBU && spr != CX_SPR_HID1 && spr != CX_SPR_HID2 &&
            spr != CX_SPR_DMAL && spr != CX_SPR_SDR1 && !(spr >= CX_SPR_IBAT0U && spr < CX_SPR_IBAT0U + 16) &&
            !(spr >= CX_SPR_GQR0 && spr < CX_SPR_GQR0 + 8) && spr != CX_SPR_WPAR)
        {
            u32 first = g->nSlow, v = src_reg(g, d);
            add_slow(g, is_user(c));
            if (spr == CX_SPR_HID0)
            {
                test_mask(c, 4, v, 1u << 11);
                add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
            }
            ppc_stw(c, v, (s32)(offsetof(CxGekko, spr) + 4 * spr), JR_CPU);
            slow_regs(g, first, gbit(d), 0, 0, 0);
            set_resume(g, first);
            return 1;
        }
        if (spr == 1 && ((op >> 1) & 0x3FF) == 467)
        {
            u32 first = g->nSlow, v = src_reg(g, d), x;
            if (g->hcr)
            {
                test_mask(c, 4, v, 0x80000000u);
                add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
            }
            x = dst_reg(g, G_XER);
            ppc_li32u(c, 5, 0xE000FF7Fu);
            ppc_and(c, x, v, 5);
            rc_dirty(g, x);
            slow_regs(g, first, gbit(d), gbit(G_XER), 0, 0);
            set_resume(g, first);
            return 1;
        }
#if CX_JIT_WIDE
        if (((op >> 1) & 0x3FF) == 467 && spr == CX_SPR_DEC && g->j->decNative)
        {
            u32 first = g->nSlow, v = src_reg(g, d);
            ppc_put(c, (31u << 26) | (v << 21) | (5u << 16) | (26u << 1)); /* cntlzw r5, v */
            add_slow(g, is_user(c));
            ppc_addi(c, 5, 5, -1);
            ppc_cmplwi(c, 0, 5, 22); /* 256 to 0x7FFFFFFF: longer than any block */
            add_slow(g, ppc_bc_fwd(c, 12, 0, PPC_GT));
            ppc_clrldi(c, 4, v, 32);
            ppc_li(c, 5, (s32)g->pending);
            jit_ptr(c, 3);
            call_c(g, (const void *)cx_jit_mtdec);
            slow_regs(g, first, gbit(d), 0, 0, 0);
            set_resume(g, first);
            return 1;
        }
#endif
        if (off < 0) return 0;
        (void)off;
        if ((g->j->dense & CX_JIT_DENSE_SPRMOVE) && spr != 1)
        {
            int from = ((op >> 1) & 0x3FF) == 339;
            u32 gs = from ? (spr == 8 ? G_LR : G_CTR) : d, gd = from ? d : (spr == 8 ? G_LR : G_CTR);
            u32 rs = src_reg(g, gs), rd = dst_reg(g, gd);
            ppc_mr(c, rd, rs);
            rc_dirty(g, rd);
            if (!from && spr == 8) g->lrKnown = 0;
            return 1;
        }
        if (((op >> 1) & 0x3FF) == 339)
        {
            ld_gpr(g, 3, spr == 1 ? G_XER : spr == 8 ? G_LR : G_CTR);
            st_gpr(g, 3, d);
        }
        else
        {
            ld_gpr(g, 3, d);
            st_gpr(g, 3, spr == 8 ? G_LR : G_CTR);
            if (spr == 8) g->lrKnown = 0;
        }
        return 1;
    }
    case 512:
    {
        u32 fd = (op >> 23) & 7, x;
        if (!(g->j->dense & CX_JIT_DENSE_MCRXR) || (op & 0x007FF801u)) return 0;
        x = rc_reg(g, G_XER);
        if (g->hcr && fd == 0)
        {
            ppc_rlwinm(c, 0, x, 28, 0, 31);
            ppc_put(c, 0x7C100120u | (0u << 21) | (0x40u << 12));
        }
        else
        {
            u32 cr = rc_reg(g, G_CR);
            ppc_rlwimi(c, cr, x, (32 - 4 * fd) & 31, 4 * fd, 4 * fd + 3);
            rc_dirty(g, cr);
        }
        ppc_rlwinm(c, x, x, 0, 4, 31);
        rc_dirty(g, x);
        return 1;
    }
    case 19:
        ld_gpr(g, 3, G_CR);
        if (g->hcr)
        {
            ppc_put(c, 0x7C000026u | (0u << 21) | (1u << 20) | (0x40u << 12));
            ppc_rlwinm(c, 0, 0, 4, 0, 3);
            ppc_rlwimi(c, 3, 0, 0, 0, 3);
        }
        st_gpr(g, 3, d);
        return 1;
    case 144:
    {
        u32 crm = (op >> 12) & 0xFF, m = 0, k;
        for (k = 0; k < 8; k++)
            if (crm & (1u << k)) m |= 0xFu << (k * 4);
        u32 cr;
        ld_gpr(g, 3, d);
        ppc_li32u(c, 5, m);
        ppc_and(c, 3, 3, 5);
        cr = rc_reg(g, G_CR);
        ppc_andc(c, cr, cr, 5);
        ppc_or(c, cr, cr, 3);
        rc_dirty(g, cr);
        if (g->hcr && (crm & 0x80))
        {
            ppc_rlwinm(c, 0, 3, 28, 0, 31);
            ppc_put(c, 0x7C100120u | (0u << 21) | (0x40u << 12));
        }
        return 1;
    }
    case 597: case 725:
    {
        u32 nb = b ? b : 32, last = d + (nb + 3) / 4 - 1;
        int st = ((op >> 1) & 0x3FF) == 725;
        if (!g->j->strNative || last > 31 || (!st && a != 0 && a >= d && a <= last)) return 0;
        emit_multiple(g, d, a, 0, st, nb);
        return 1;
    }
    case 534: case 790:
    {
        u32 s;
        if (!g->j->brxNative) return 0;
        emit_load(g, d, a, 1, b, ((op >> 1) & 0x3FF) == 534 ? 4 : 2, 0, 0);
        s = src_reg(g, d);
        if (((op >> 1) & 0x3FF) == 534)
        {
            ppc_rlwinm(c, 0, s, 8, 0, 31);
            ppc_rlwimi(c, 0, s, 24, 0, 7);
            ppc_rlwimi(c, 0, s, 24, 16, 23);
        }
        else
        {
            ppc_rlwinm(c, 0, s, 8, 16, 23);
            ppc_rlwimi(c, 0, s, 24, 24, 31);
        }
        st_gpr(g, 0, d);
        return 1;
    }
    case 23: emit_load(g, d, a, 1, b, 4, 0, 0); return 1;
    case 55: if (a == 0 || a == d) return 0; emit_load(g, d, a, 1, b, 4, 0, 1); return 1;
    case 87: emit_load(g, d, a, 1, b, 1, 0, 0); return 1;
    case 119: if (a == 0 || a == d) return 0; emit_load(g, d, a, 1, b, 1, 0, 1); return 1;
    case 279: emit_load(g, d, a, 1, b, 2, 0, 0); return 1;
    case 311: if (a == 0 || a == d) return 0; emit_load(g, d, a, 1, b, 2, 0, 1); return 1;
    case 343: emit_load(g, d, a, 1, b, 2, 1, 0); return 1;
    case 375: if (a == 0 || a == d) return 0; emit_load(g, d, a, 1, b, 2, 1, 1); return 1;
    case 151: emit_store(g, d, a, 1, b, 4, 0); return 1;
    case 183: if (a == 0) return 0; emit_store(g, d, a, 1, b, 4, 1); return 1;
    case 215: emit_store(g, d, a, 1, b, 1, 0); return 1;
    case 247: if (a == 0) return 0; emit_store(g, d, a, 1, b, 1, 1); return 1;
    case 407: emit_store(g, d, a, 1, b, 2, 0); return 1;
    case 439: if (a == 0) return 0; emit_store(g, d, a, 1, b, 2, 1); return 1;
    case 54: case 86:
    {
        u32 first = g->nSlow, at, at2;
        if (!g_cxGpuFlush) return 1;
        if (a == 0) ld_gpr(g, 3, b);
        else
        {
            ld_gpr(g, 3, a);
            ld_gpr(g, 4, b);
            ppc_add(c, 3, 3, 4);
        }
        ppc_rlwinm(c, 3, 3, 0, 0, 26);
        at = fast_translate(g, 0, &at2, 1);
        add_slow(g, at);
        add_slow(g, at2);
        ram_add(c, 4, 4);
        ppc_put(c, 0x7C00006Cu | (4u << 11));
        slow_regs(g, first, gbit(a) | gbit(b), 0, 0, 0);
        set_resume(g, first);
        return 1;
    }
    case 598: case 854: case 278: case 246:
        return 1;
    case 982: return 0;
    case 535: case 599: case 663: case 727:
    case 567: case 631: case 695: case 759:
    {
        static const int kinds[4] = { FPM_LFS, FPM_LFD, FPM_STFS, FPM_STFD };
        u32 xo = (op >> 1) & 0x3FF;
        int update = ((xo - 535) >> 5) & 1;
        if (update && a == 0) return 0;
        emit_fp_mem(g, kinds[(xo - 535) >> 6], d, a, 1, b, update, 0, 0);
        return 1;
    }
    case 983:
        emit_fp_mem(g, FPM_STFIW, d, a, 1, b, 0, 0, 0);
        return 1;
    case 146:
    {
        u32 first = g->nSlow, ok;
        if (g->j->eeHook) return 0;
        ld_gpr(g, 3, d);
        ppc_lwz(c, 4, (s32)offsetof(CxGekko, msr), JR_CPU);
        test_mask(c, 5, 4, CX_MSR_PR);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
        ppc_xor(c, 5, 3, 4);
        ppc_rlwinm(c, 5, 5, 0, 17, 15);
        ppc_rlwinm(c, 5, 5, 0, 31, 29);
#if CX_JIT_WIDE
        if (!s_state) /* the FPU on or off: that is for C */
#endif
        if (!g->j->fpCtx) ppc_rlwinm(c, 5, 5, 0, 19, 17);
        ppc_cmpwi(c, 0, 5, 0);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
        test_mask(c, 5, 3, CX_MSR_EE);
        ok = ppc_bc_fwd(c, 12, 0, PPC_EQ);
        ppc_lwz(c, 6, (s32)offsetof(CxGekko, exceptions), JR_CPU);
        ppc_cmpwi(c, 0, 6, 0);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
        ppc_patch_here(c, ok);
        ppc_stw(c, 3, (s32)offsetof(CxGekko, msr), JR_CPU);
        set_resume(g, first);
        g->fpOk = 0;
        return 1;
    }
    case 371:
    tb:
    {
        u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
        if (spr != CX_SPR_TBL && spr != CX_SPR_TBU) return 0;
        if (s_down)
        {
            ppc_ld(c, 3, OFF_NEXT, JR_CPU);
            ppc_subf(c, 3, JR_CYC, 3);
            ppc_addi(c, 3, 3, (s32)g->pending);
        }
        else
        ppc_addi(c, 3, JR_CYC, (s32)g->pending);
        ppc_ld(c, 4, (s32)offsetof(CxGekko, tbCycle), JR_CPU);
        ppc_subf(c, 3, 4, 3);
        ppc_mulli(c, 3, 3, 100);
        ppc_ld(c, 5, (s32)JOFF(tbDiv), JR_JIT);
        ppc_divdu(c, 3, 3, 5);
        ppc_ld(c, 4, (s32)offsetof(CxGekko, tbBase), JR_CPU);
        ppc_add(c, 3, 3, 4);
        if (spr == CX_SPR_TBU) ppc_srdi(c, 3, 3, 32);
        st_gpr(g, 3, d);
        return 1;
    }
    case 1014:
    {
        u32 first = g->nSlow, at, at2;
        cx_gekko_ic_keep(&g->j->sys->cpu, g->pc);
        ppc_lwz(c, 5, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_HID0), JR_CPU);
        test_mask(c, 5, 5, CX_HID0_DCE);
        add_slow(g, ppc_bc_fwd(c, 12, 0, PPC_EQ));
        if (a == 0) ld_gpr(g, 3, b);
        else
        {
            ld_gpr(g, 3, a);
            ld_gpr(g, 4, b);
            ppc_add(c, 3, 3, 4);
        }
        ppc_rlwinm(c, 3, 3, 0, 0, 26);
        at = fast_translate(g, 1, &at2, 1);
        add_slow(g, at);
        add_slow(g, at2);
        ram_add(c, 4, 4);
        ppc_li(c, 0, 0);
        ppc_std(c, 0, 0, 4);
        ppc_std(c, 0, 8, 4);
        ppc_std(c, 0, 16, 4);
        ppc_std(c, 0, 24, 4);
        card_mark(g, 3, 0);
        slow_regs(g, first, gbit(a) | gbit(b), 0, 0, 0);
        set_resume(g, first);
        return 1;
    }
    case 470:
    case 83:
    {
        u32 first = g->nSlow;
#if CX_JIT_WIDE
        if (s_state)
        {
            add_slow(g, is_user(c));
            if (((op >> 1) & 0x3FF) == 83) ppc_lwz(c, 3, (s32)offsetof(CxGekko, msr), JR_CPU);
        }
        else
#endif
        {
        ppc_lwz(c, 3, (s32)offsetof(CxGekko, msr), JR_CPU);
        test_mask(c, 4, 3, CX_MSR_PR);
        add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
        }
        if (((op >> 1) & 0x3FF) == 83) st_gpr(g, 3, d);
        set_resume(g, first);
        return 1;
    }
    }
    return 0;
}

static int is_block_end(u32 op)
{
    u32 opcd = op >> 26;
    if (opcd == 16 || opcd == 18 || opcd == 17) return 1;
    if (opcd == 19)
    {
        u32 xo = (op >> 1) & 0x3FF;
        return xo == 16 || xo == 528 || xo == 50;
    }
    return 0;
}

enum { FOLLOW_CALL, FOLLOW_RETURN };
#if CX_JIT_WIDE
static int sc_native(CxJit *j);
#endif
static int is_block_end(u32 op);
static int can_follow(Gen *g, u32 target, int kind)
{
    CxGekko *cpu = &g->j->sys->cpu;
    u32 ph, k;
    g->followJoin = 0;
    if (g->j->noChain || g->j->noFollow || g->nSeg >= CX_JIT_MAX_SEG) return 0;
    if (g->insn + 8 >= CX_JIT_MAX_INSNS || (target & 3) || target == g->blockPc) return 0;
    if (g_cxCore2On && cx_core2_hook_kind(g->j, target)) return 0;
    if (g_cxSplitOn && cx_split_hook_kind(g->j, target)) return 0;
    if (cx_gekko_translate(cpu, target, 0, 0, &ph) || !cx_jit_code_ram(ph)) return 0;
    for (k = 0; k < g->nSeg; k++)
        if (ph >= g->segPhys[k] && ph < g->segPhys[k] + g->segLen[k] * 4 + (g->exactRet && k + 1 < g->nSeg ? 0 : 4)) return 0;
    if (kind == FOLLOW_CALL)
    {
        const u8 *ram = g->j->sys->bus.ram;
        u32 nt = 0, i;
        for (k = 0; k < g->j->leafMax; k++)
        {
            u32 op, xo;
            if (((ph + 4 * k) & 0xFFF) == 0 && k) return 0;
            op = cx_load_be32(ram + ph + 4 * k);
            xo = (op >> 1) & 0x3FF;
            if (op == 0x4E800020u) break;
#if CX_JIT_WIDE
            if (op == 0x44000002u && sc_native(g->j)) continue;
#endif
            if (is_block_end(op))
            {
                u32 bo = (op >> 21) & 31;
                s32 disp;
                if (!g->leafOk || (op & 3) || nt >= 8) return 0;
                if ((op >> 26) == 16 && (bo & 4) && !(bo & 16)) disp = (s32)(s16)(op & 0xFFFC);
                else if ((op >> 26) == 18) disp = (((s32)(op << 6)) >> 6) & ~3;
                else return 0;
                if (disp <= 4) return 0;
                g->followJoinT[nt++] = target + 4 * k + (u32)disp;
                continue;
            }
            if ((op >> 26) == 31 && (xo == 467 || xo == 339) && ((op >> 16) & 31) == 8) return 0;
        }
        if (k == g->j->leafMax) return 0;
        for (i = 0; i < nt; i++)
            if (g->followJoinT[i] > target + 4 * k) return 0;
        g->nFollowJoinT = nt;
        g->followJoin = nt != 0;
    }
    g->followPc = target;
    g->followPhys = ph;
    return 1;
}

static int loop_back(Gen *g)
{
    CxPpcCode *c = &g->c;
    u32 k;
    if (g->loopMode == 1)
    {
        if (g->nLinkRec * 2 + 8 > sizeof(g->linkRec) / sizeof(g->linkRec[0]) ||
            g->nExits * 2 + 8 > sizeof(g->exits) / sizeof(g->exits[0]) || g->nSlow * 2 + SLOW_PER_INSN > MAX_SLOW ||
            (c->pos + g->slowWords) * 2 + INSN_WORDS > BLOCK_WORDS || g->nTail || g->nPoly)
        {
            g->loopMode = 0;
            return 0;
        }
        g->loopS = g->rs;
        g->loopFpOk = g->fpOk;
        g->loopFpscrOk = g->fpscrOk;
        g->loopLsqeOk = g->lsqeOk;
        g->loopGqrOk = g->gqrOk;
        add_cycles(g, (s32)g->pending);
        g->loopJumps[g->nLoopJumps++] = c->pos;
        ppc_put(c, 0x48000000u);
        g->loopMode = 3;
        return 1;
    }
    if (g->loopMode != 2 || g->nLoopJumps >= sizeof(g->loopJumps) / sizeof(g->loopJumps[0])) return 0;
    for (k = 0; k < RC_COUNT; k++)
        if (g->loopS.guest[k] >= 0 && g->rs.guest[k] != g->loopS.guest[k]) break;
    if (k < RC_COUNT) return 0;
    for (k = 0; k < FC_COUNT; k++)
        if (g->loopS.fguest[k] >= 0 && g->rs.fguest[k] != g->loopS.fguest[k]) break;
    if (k < FC_COUNT) return 0;
    if ((g->loopFpOk && !g->fpOk) || (g->loopFpscrOk && !g->fpscrOk) || (g->loopLsqeOk && !g->lsqeOk) ||
        (g->loopGqrOk & ~g->gqrOk))
        return 0;
    for (k = 0; k < RC_COUNT; k++)
        if (((g->rs.dirty >> k) & 1) && !((g->loopS.dirty >> k) & 1) && !pinned(g, k))
            ppc_stw(c, RCH(k), rc_off(g->rs.guest[k]), JR_CPU);
    for (k = 0; k < FC_COUNT; k++)
        if (((g->rs.fdirty >> k) & 1) && !((g->loopS.fdirty >> k) & 1) && !fpinned(g, k))
            fc_store(c, FC_FIRST + k, g->rs.fguest[k], 0);
    add_cycles(g, (s32)g->pending);
    {
        s32 off = (s32)(g->loopHead - c->pos) * 4;
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
    }
    g->j->stats.loopsClosed++;
    return 1;
}

static int emit_rfi(Gen *g)
{
    CxPpcCode *c = &g->c;
    u32 first = g->nSlow, ok;
    ppc_lwz(c, 4, (s32)offsetof(CxGekko, msr), JR_CPU);
    test_mask(c, 5, 4, CX_MSR_PR);
    add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    ppc_lwz(c, 5, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_SRR1), JR_CPU);
    ppc_li32u(c, 6, 0x87C0FFFFu);
    ppc_and(c, 5, 5, 6);
    ppc_andc(c, 4, 4, 6);
    ppc_or(c, 4, 4, 5);
    ppc_rlwinm(c, 4, 4, 0, 14, 12);
    test_mask(c, 5, 4, CX_MSR_EE);
    ok = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_lwz(c, 6, (s32)offsetof(CxGekko, exceptions), JR_CPU);
    ppc_cmpwi(c, 0, 6, 0);
    add_slow(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    ppc_patch_here(c, ok);
    ppc_stw(c, 4, (s32)offsetof(CxGekko, msr), JR_CPU);
#if CX_JIT_WIDE
    if (s_state) state_set(c, 4, 4, 5);
#endif
    ppc_lwz(c, 3, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_SRR0), JR_CPU);
    ppc_rlwinm(c, 3, 3, 0, 0, 29);
    set_resume(g, first);
    g->pending++;
    rc_store_dirty(g, &g->rs);
    add_cycles(g, (s32)g->pending);
    ppc_stw(c, 3, OFF_PC, JR_CPU);
#if CX_JIT_WIDE
    if (g->r1hKeep)
    {
        const u32 r1 = r1_pin(g->j);
        s32 off;
        ppc_clrldi(c, r1, r1, 32);
        ppc_rlwinm(c, 0, r1, 2, 30, 31);
        ppc_cmplwi(c, 0, 0, 2);
        ok = ppc_bc_fwd(c, 14, 0, PPC_EQ);
        off = (s32)((u8 *)g->j->rtExitSlowR3 - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
        ppc_patch_here(c, ok);
    }
#endif
    exit_branch(g, ppc_b_fwd(c) | EXIT_R3);
    return 1;
}

static int prof_hot(Gen *g, u32 to)
{
    CxJit *j = g->j;
    u32 tot;
    if (!j->prof || !j->traceFollow || !g->profFrom || g->loopMode) return 0;
    tot = cx_jit_prof_total(j, g->profFrom);
    if (tot < j->traceMin) return 0;
    return (u64)cx_jit_prof_count(j, g->profFrom, to) * 100u >= (u64)tot * j->tracePct;
}

static int prof_cold(Gen *g, u32 to)
{
    CxJit *j = g->j;
    u32 tot;
    if (!j->prof || !j->coldTailPct || !g->profFrom || g->loopMode) return 0;
    tot = cx_jit_prof_total(j, g->profFrom);
    if (tot < j->traceMin) return 0;
    return (u64)cx_jit_prof_count(j, g->profFrom, to) * 100u <= (u64)tot * j->coldTailPct;
}

static void add_tail_exit(Gen *g, u32 at, u32 target, int indirect)
{
    Gen::TailExit *t = &g->tail[g->nTail++];
    u32 words = indirect ? 12 : 3, i;
    t->at = at;
    t->pending = g->pending;
    t->target = target;
    t->indirect = indirect;
    t->rs = g->rs;
#if CX_JIT_WIDE
    t->note = g->note;
    t->apart = indirect == 2; /* nobody goes there */
#endif
    for (i = 0; i < RC_COUNT; i++)
        if ((g->rs.dirty >> i) & 1) words++;
    for (i = 0; i < FC_COUNT; i++)
        if ((g->rs.fdirty >> i) & 1) words += 2;
    g->slowWords += words;
}

static int pc_in(const u32 *set, u32 n, u32 pc)
{
    u32 k;
    for (k = 0; k < n; k++)
        if (set[k] == pc) return 1;
    return 0;
}

static struct BackKnow
{
    u32 pc;
    u64 single;
    int fpOk, fpscrOk, lsqeOk;
    u32 gqrOk;
} s_backKnow[8];
static u32 s_nBackKnow;
static int s_backBad, s_backOff;

static BackKnow *back_find(u32 pc)
{
    u32 k;
    for (k = 0; k < s_nBackKnow; k++)
        if (s_backKnow[k].pc == pc) return &s_backKnow[k];
    return NULL;
}

static void back_hint(Gen *g, u32 target)
{
    BackKnow *bk = back_find(target);
    if (!bk)
    {
        if (s_nBackKnow >= sizeof(s_backKnow) / sizeof(s_backKnow[0])) return;
        bk = &s_backKnow[s_nBackKnow++];
        bk->pc = target;
        bk->single = g->single;
        bk->fpOk = g->fpOk;
        bk->fpscrOk = g->fpscrOk;
        bk->lsqeOk = g->lsqeOk;
        bk->gqrOk = g->gqrOk;
        return;
    }
    bk->single &= g->single;
    bk->fpOk &= g->fpOk;
    bk->fpscrOk &= g->fpscrOk;
    bk->lsqeOk &= g->lsqeOk;
    bk->gqrOk &= g->gqrOk;
}

static void join_add(Gen *g, u32 at, u32 target, int backward)
{
    Gen::Join *jn = &g->join[g->nJoin++];
    memset(jn, 0, sizeof(*jn));
    jn->target = target;
    jn->at = at;
    jn->pending = g->pending;
    jn->backward = backward;
    jn->resolved = 0;
    jn->rs = g->rs;
    jn->single = g->single;
    jn->kmask = g->kmask;
    memcpy(jn->kval, g->kval, sizeof(jn->kval));
    jn->hpGuest = g->hpGuest;
    jn->fpOk = g->fpOk;
    jn->fpscrOk = g->fpscrOk;
    jn->lsqeOk = g->lsqeOk;
    jn->gqrOk = g->gqrOk;
    jn->lrKnown = g->lrKnown;
    jn->lrConst = g->lrConst;
#if CX_JIT_WIDE
    jn->kn = g->kn;
    jn->note = g->note;
    if (backward) g->openAt = g->insn + 1;
#endif
    if (backward)
    {
        u32 k;
        for (k = 0; k < g->nLabel && g->label[k].pc != target; k++) {}
        jn->labelPos = g->label[k].pos;
        jn->labelInsn = g->label[k].insn;
        jn->l = g->label[k].rs;
        jn->lpending = g->label[k].pending;
        jn->resolved = 1;
        {
            const Gen::Label *l = &g->label[k];
            if ((l->single & ~g->single) || (l->fpOk && !g->fpOk) || (l->fpscrOk && !g->fpscrOk) || (l->lsqeOk && !g->lsqeOk) ||
                (l->gqrOk & ~g->gqrOk))
            {
                BackKnow *bk = back_find(target);
                if (bk)
                {
                    bk->single &= g->single;
                    bk->fpOk &= g->fpOk;
                    bk->fpscrOk &= g->fpscrOk;
                    bk->lsqeOk &= g->lsqeOk;
                    bk->gqrOk &= g->gqrOk;
                }
                s_backBad = 1;
            }
        }
    }
    g->slowWords += 72;
    g->j->stats.joins++;
}

#if CX_JIT_WIDE
static int join_here(const Gen *g, u32 pc)
{
    u32 i;
    if (pc_in(g->joinBack, g->nJoinBack, pc)) return 1;
    for (i = 0; i < g->nJoin; i++)
        if (!g->join[i].resolved && g->join[i].target == pc) return 1;
    return 0;
}
#endif

static void join_label(Gen *g, u32 pc)
{
    CxPpcCode *c = &g->c;
    int back = pc_in(g->joinBack, g->nJoinBack, pc), any = back;
    u32 k, i, r;
    for (i = 0; i < g->nJoin; i++)
        if (!g->join[i].resolved && g->join[i].target == pc) any = 1;
    if (!any) return;
    for (k = 0; k < FC_COUNT; k++)
    {
        s32 gid = g->rs.fguest[k];
        int keep = !back;
        if (gid < FC_BOTH || fpinned(g, k)) continue;
        for (i = 0; i < g->nJoin; i++)
            if (!g->join[i].resolved && g->join[i].target == pc && g->join[i].rs.fguest[k] != gid) keep = 0;
        if (keep) continue;
        if (g->rs.fdirty & bit32(k)) fc_store(c, FC_FIRST + k, gid, 0);
        g->rs.fguest[k] = -1;
        g->rs.fdirty &= ~bit32(k);
    }
    for (i = 0; i < g->nJoin; i++)
    {
        Gen::Join *jn = &g->join[i];
        if (jn->resolved || jn->target != pc) continue;
        for (k = 0; k < RC_COUNT; k++)
            if (jn->rs.guest[k] >= 0 && jn->rs.guest[k] == g->rs.guest[k]) g->rs.dirty |= jn->rs.dirty & (RcMask)bit32(k);
        for (k = 0; k < FC_COUNT; k++)
            if (jn->rs.fguest[k] >= 0 && jn->rs.fguest[k] == g->rs.fguest[k]) g->rs.fdirty |= jn->rs.fdirty & bit32(k);
        g->single &= jn->single;
        g->kmask &= jn->kmask;
        for (r = 0; r < 32 && g->kmask; r++)
            if (jn->kval[r] != g->kval[r]) g->kmask &= ~bit32(r);
        if (jn->hpGuest != g->hpGuest) g->hpGuest = -1;
#if CX_JIT_WIDE
        sym_merge(g, &jn->kn);
#endif
        g->fpOk &= jn->fpOk;
        g->fpscrOk &= jn->fpscrOk;
        g->lsqeOk &= jn->lsqeOk;
        g->gqrOk &= jn->gqrOk;
    }
    if (back)
    {
        const BackKnow *bk = g->j->joinKnow && !s_backOff ? back_find(pc) : NULL;
        if (bk)
        {
            g->single &= bk->single;
            g->fpOk &= bk->fpOk;
            g->fpscrOk &= bk->fpscrOk;
            g->lsqeOk &= bk->lsqeOk;
            g->gqrOk &= bk->gqrOk;
            if (g->single || g->fpOk || g->gqrOk) g->j->stats.joinKnowLabels++;
        }
        else
        {
            g->single = 0;
            g->fpOk = g->fpscrOk = g->lsqeOk = 0;
            g->gqrOk = 0;
        }
        g->kmask = 0;
        g->hpGuest = -1;
#if CX_JIT_WIDE
        sym_reset(g);
#endif
    }
    g->fusePc = 0;
    {
        int keepLr = !back && g->lrKnown;
        for (i = 0; i < g->nJoin && keepLr; i++)
            if (!g->join[i].resolved && g->join[i].target == pc && (!g->join[i].lrKnown || g->join[i].lrConst != g->lrConst)) keepLr = 0;
        if (!keepLr) g->lrKnown = 0;
    }
    g->nFwd = 0;
    g->fwdHave = 0;
    g->fifoLive = 0;
    for (i = 0; i < g->nJoin; i++)
    {
        Gen::Join *jn = &g->join[i];
        if (jn->resolved || jn->target != pc) continue;
        jn->resolved = 1;
        jn->labelPos = c->pos;
        jn->l = g->rs;
        jn->lpending = g->pending;
    }
    if (back && g->nLabel < CX_JIT_MAX_INSNS)
    {
        Gen::Label *l = &g->label[g->nLabel++];
        l->pc = pc;
        l->pos = c->pos;
        l->insn = g->insn;
        l->pending = g->pending;
        l->rs = g->rs;
        l->single = g->single;
        l->fpOk = g->fpOk;
        l->fpscrOk = g->fpscrOk;
        l->lsqeOk = g->lsqeOk;
        l->gqrOk = g->gqrOk;
    }
}

static void join_stub(Gen *g, Gen::Join *jn, u32 n)
{
    CxPpcCode *c = &g->c;
    u32 k, ev = 0;
    s32 off;
    ppc_patch_here(c, jn->at);
    g->rs = jn->rs;
    g->pending = jn->pending;
#if CX_JIT_WIDE
    g->note = jn->note;
#endif
    if (!jn->resolved)
    {
        exit_to(g, jn->target);
        return;
    }
    if (jn->backward)
    {
        add_cycles(g, (s32)jn->pending);
        g->pending = 0;
        ev = event_within(c, (s32)(n - jn->labelInsn), 12);
        add_cycles(g, -(s32)jn->lpending);
    }
    else if (jn->pending != jn->lpending)
        add_cycles(g, (s32)jn->pending - (s32)jn->lpending);
    for (k = 0; k < RC_COUNT; k++)
        if (jn->rs.guest[k] >= 0 && jn->rs.guest[k] == jn->l.guest[k] && (jn->rs.dirty & ~jn->l.dirty & ~g->j->pinMask & bit32(k)))
            ppc_stw(c, RCH(k), rc_off(jn->rs.guest[k]), JR_CPU);
    for (k = 0; k < FC_COUNT; k++)
        if (jn->rs.fguest[k] >= 0 && jn->rs.fguest[k] == jn->l.fguest[k] && (jn->rs.fdirty & ~jn->l.fdirty & ~g->j->fpinMask & bit32(k)))
            fc_store(c, FC_FIRST + k, jn->rs.fguest[k], 0);
    rc_transition(g, &jn->rs, &jn->l, 0, 0, 0, 0);
    off = (s32)(jn->labelPos - c->pos) * 4;
    ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
    if (jn->backward)
    {
        ppc_patch_here(c, ev);
        g->rs = jn->rs;
        exit_to(g, jn->target);
    }
}

static u32 join_next_target(const Gen *g, u32 pc)
{
    u32 i, best = 0;
    for (i = 0; i < g->nJoin; i++)
    {
        const Gen::Join *jn = &g->join[i];
        if (jn->resolved || jn->backward || jn->target <= pc || (jn->target >> 12) != (pc >> 12)) continue;
        if (!best || jn->target < best) best = jn->target;
    }
    return best;
}

static void join_resume(Gen *g, u32 t, const u8 *pageRam)
{
    u32 i, k;
    for (i = 0; i < g->nJoin; i++)
        if (!g->join[i].resolved && g->join[i].target == t) break;
    {
        const Gen::Join *jn = &g->join[i];
        g->rs = jn->rs;
        g->pending = jn->pending;
        g->single = jn->single;
        g->kmask = jn->kmask;
        memcpy(g->kval, jn->kval, sizeof(g->kval));
        g->hpGuest = jn->hpGuest;
#if CX_JIT_WIDE
        g->kn = jn->kn;
#endif
        g->fpOk = jn->fpOk;
        g->fpscrOk = jn->fpscrOk;
        g->lsqeOk = jn->lsqeOk;
        g->gqrOk = jn->gqrOk;
    }
    g->fusePc = 0;
    g->lrKnown = 0;
    g->nFwd = 0;
    g->fwdHave = 0;
    g->fifoLive = 0;
    for (k = t; (k >> 12) == (t >> 12) && k - t < 4 * CX_JIT_MAX_INSNS; k += 4)
    {
        u32 w = cx_load_be32(pageRam + (k & 0xFFF)), tt;
        if ((w >> 26) != 16 || (w & 3)) continue;
        tt = k + (u32)(s32)(s16)(w & 0xFFFC);
        if (tt == g->blockPc || tt < t || (tt >> 12) != (t >> 12)) continue;
        if (tt > k)
        {
            if (!pc_in(g->joinFwd, g->nJoinFwd, tt) && g->nJoinFwd < CX_JIT_MAX_INSNS) g->joinFwd[g->nJoinFwd++] = tt;
        }
        else if (!pc_in(g->joinBack, g->nJoinBack, tt) && g->nJoinBack < CX_JIT_MAX_INSNS) g->joinBack[g->nJoinBack++] = tt;
    }
    g->j->stats.joinResumes++;
}

#if CX_JIT_WIDE
static int sc_native(CxJit *j) { return j->scNative && j->gatherStay && !j->noChain && cx_jit_syscall_hle_ok(j); }

/* sc does what cx_jit_syscall() does, and the block goes on: the usual handler only flushes the pipe. Another handler since then, an exception that waits
   or an event that may come before the end of the block: the old way, and the block ends */
static int emit_sc(Gen *g)
{
    CxPpcCode *c = &g->c;
    const u32 first = g->nSlow;
    u32 r9, r10;
    if (!sc_native(g->j)) return 0;
    ppc_lwz(c, 4, (s32)offsetof(CxGekko, msr), JR_CPU);
    ppc_lwz(c, 5, (s32)offsetof(CxGekko, exceptions), JR_CPU);
    ppc_lwz(c, 6, (s32)JOFF(scOff), JR_JIT);
    ppc_rlwinm(c, 0, 4, 0, 25, 25); /* MSR.IP */
    ppc_or(c, 5, 5, 6);
    ppc_or(c, 5, 5, 0);
    ppc_cmpwi(c, 0, 5, 0);
    add_slow_exit(g, ppc_bc_fwd(c, 4, 0, PPC_EQ));
    g->slow[g->nSlow - 1].ioSize = CX_SLOW_IO_SC;
    ppc_cmpdi(c, 0, JR_CYC, (s32)g->pending + 8 + CX_JIT_MAX_INSNS);
    add_slow_exit(g, ppc_bc_fwd(c, 12, 0, PPC_LT));
    g->slow[g->nSlow - 1].ioSize = CX_SLOW_IO_SC;
    ppc_li32u(c, 0, g->pc + 4);
    ppc_li32u(c, 5, 0x87C0FFFFu);
    ppc_stw(c, 0, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_SRR0), JR_CPU);
    ppc_and(c, 5, 4, 5);
    ppc_rlwinm(c, 4, 4, 0, 14, 12); /* MSR.POW */
    ppc_stw(c, 5, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_SRR1), JR_CPU);
    ppc_li(c, 0, 1);
    ppc_stw(c, 4, (s32)offsetof(CxGekko, msr), JR_CPU);
    ppc_stw(c, 0, (s32)JOFF(gatherHold), JR_JIT);
    ppc_stw(c, 0, (s32)JOFF(helperUsed), JR_JIT);
    r9 = dst_reg(g, 9);
    ppc_lwz(c, r9, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_HID0), JR_CPU);
    rc_dirty(g, r9);
    r10 = dst_reg(g, 10);
    ppc_ori(c, r10, r9, 8);
    rc_dirty(g, r10);
    sym_new(g, 9);
    sym_new(g, 10);
    set_resume(g, first);
    g->pending += 8;
    return 2;
}
#endif

#if CX_JIT_WIDE
/* The function comes back by the table, and half of its lines are not in the cache then. Until it does there is time */
static void call_ahead(Gen *g)
{
    const u32 at = cx_jit_call_ahead(g->j, g->pc + 4);
    if (!at) return;
    ppc_lis(&g->c, 0, (s32)(at >> 16));
    ppc_ori(&g->c, 0, 0, at & 0xFFFF);
    ppc_put(&g->c, cx_jit_fetch_op(at));
}
#endif

#if CX_JIT_WIDE
static u32 s_callSeen[8], s_nCallSeen; /* the calls in this block that have been looked at: there are two passes */
#endif

static int emit_branch(Gen *g, u32 op)
{
    CxPpcCode *c = &g->c;
    u32 opcd = op >> 26, bo = (op >> 21) & 31, bi = (op >> 16) & 31, lk = op & 1, xo = (op >> 1) & 0x3FF;
    u32 notTaken[2], nNot = 0, k, target = 0, crReg = 0, ctrReg = 0;
    int dynamic = 0;
    int fused = g->fusePc == g->pc && g->fuseField == (bi >> 2) && (bi & 3) != 3 && (bo & 4);
#if CX_JIT_WIDE
    if (op == 0x44000002u) return emit_sc(g);
    if (lk)
    {
        u32 i = 0;
        while (i < s_nCallSeen && s_callSeen[i] != g->pc) i++;
        if (i == s_nCallSeen)
        {
            cx_jit_t2_call(g->j, g->pc, op);
            if (i < 8) s_callSeen[s_nCallSeen++] = g->pc;
        }
    }
    if (opcd == 16 && (bo & 0x14) != 0x14)
    {
        g->note = (g->note & 0xFF) | (g->nWay < 7 ? g->nWay : 7) << 8;
        g->nWay++;
    }
#endif
    if (opcd == 18)
    {
        target = op & 0x03FFFFFC;
        if (target & 0x02000000) target |= 0xFC000000u;
        if (!(op & 2)) target += g->pc;
        g->pending++;
        if (lk)
        {
            u32 l = dst_reg(g, G_LR);
            li32_guest(g, l, g->pc + 4);
            rc_dirty(g, l);
        }
        if (lk && can_follow(g, target, FOLLOW_CALL))
        {
            if (lk)
            {
                g->lrKnown = 1;
                g->lrConst = g->pc + 4;
            }
            return 3;
        }
        if (prof_hot(g, target) && can_follow(g, target, FOLLOW_RETURN))
        {
            g->lrKnown = lk ? 1 : 0;
            g->lrConst = g->pc + 4;
            g->j->stats.traceFollows[0]++;
            return 3;
        }
        if (lk) g->lrKnown = 0;
#if CX_JIT_WIDE
        if (lk) call_ahead(g);
#endif
        if (lk && g->j->retStack && !g->j->noChain && g->nRet < sizeof(g->retPc) / sizeof(g->retPc[0]))
        {
            g->callExit = 1;
            exit_to(g, target);
            g->callExit = 0;
            emit_return_point(g, g->pc + 4);
            return 1;
        }
#if CX_JIT_WIDE
        if (!lk && target == g->blockPc) g->openAt = g->insn + 1;
#endif
        if (!lk && target == g->blockPc && loop_back(g)) return 1;
        if (!lk && g->segLeaf && target > g->pc)
        {
            if (g->joinsOn && g->segJoinable && g->nJoin < CX_JIT_MAX_INSNS && pc_in(g->joinFwd, g->nJoinFwd, target))
            {
                join_add(g, ppc_bc_fwd(c, 20, 0, 0), target, 0);
                return 2;
            }
            exit_to(g, target);
            return 2;
        }
        if (!lk && g->j->followJumps && target > g->pc &&
            target - g->pc <= (g->j->followJumps == 1 ? 512u : (u32)g->j->followJumps) && can_follow(g, target, FOLLOW_RETURN))
            return 3;
        exit_to(g, target);
        return 1;
    }
    if (opcd == 16)
    {
        target = (u32)(s32)(s16)(op & 0xFFFC);
        if (!(op & 2)) target += g->pc;
    }
    else if (opcd == 19 && xo == 50 && g->j->rfiNative)
        return emit_rfi(g);
    else if (opcd == 19 && (xo == 16 || xo == 528))
    {
        if (xo == 528 && !(bo & 4)) return 0;
        if (xo == 16 && (bo & 0x14) == 0x14 && !lk && g->lrKnown && can_follow(g, g->lrConst, FOLLOW_RETURN))
        {
            g->pending++;
            g->lrKnown = 0;
            return 3;
        }
        dynamic = 1;
        ppc_rlwinm(c, 3, src_reg(g, xo == 16 ? G_LR : G_CTR), 0, 0, 29);
        if (!lk && (bo & 0x14) == 0x14 && g->j->prof && g->nTail < sizeof(g->tail) / sizeof(g->tail[0]))
        {
            u32 cnt, best = cx_jit_prof_best(g->j, g->profFrom, &cnt), at;
            if (best && prof_hot(g, best) && can_follow(g, best, FOLLOW_RETURN))
            {
                g->pending++;
                ppc_li32u(c, 0, best);
                ppc_cmplw(c, 0, 3, 0);
                at = ppc_bc_fwd(c, 4, 0, PPC_EQ);
                add_tail_exit(g, at, 0, 1);
                g->lrKnown = 0;
                g->j->stats.traceFollows[2]++;
                return 3;
            }
        }
    }
    else
        return 0;
    g->pending++;
    if (!(bo & 16) && !(g->hcr && (bi >> 2) == 0)) crReg = rc_reg(g, G_CR);
    if (!(bo & 4))
    {
        ctrReg = rc_reg(g, G_CTR);
        ppc_addi(c, ctrReg, ctrReg, -1);
        rc_dirty(g, ctrReg);
    }
    if (lk)
    {
        u32 l = dst_reg(g, G_LR);
        g->lrKnown = 0;
        li32_guest(g, l, g->pc + 4);
        rc_dirty(g, l);
#if CX_JIT_WIDE
        call_ahead(g);
#endif
    }
#if CX_JIT_WIDE
    /* the block ends here, and the game has never gone on behind it */
    const int last = opcd == 16 && !lk && s_cut && g->insn + 1 == s_cut && !(s_ways >> 7 & 1) && !way_never(g->note) && g->loopMode == 0;
#else
    const int last = 0;
#endif
    if (opcd == 16 && !lk && ((bo & 4) != 0) != ((bo & 16) != 0) && g->nTail < sizeof(g->tail) / sizeof(g->tail[0]) &&
        target != g->blockPc && (last || (prof_hot(g, target) && can_follow(g, target, FOLLOW_RETURN))))
    {
        u32 at;
        if (!(bo & 4))
        {
            ppc_cmpwi(c, 0, ctrReg, 0);
            at = ppc_bc_fwd(c, (bo & 2) ? 4 : 12, 0, PPC_EQ);
        }
        else if (g->hcr && (bi >> 2) == 0) at = ppc_bc_fwd(c, (bo & 8) ? 4 : 12, 1, bi & 3);
        else if (fused) at = ppc_bc_fwd(c, (bo & 8) ? 4 : 12, 0, bi & 3);
        else if (g->hcr)
        {
            ppc_rlwinm(c, 0, crReg, 4 * (bi >> 2), 0, 31);
            ppc_put(c, 0x7C100120u | (0u << 21) | (0x80u << 12));
            at = ppc_bc_fwd(c, (bo & 8) ? 4 : 12, 0, bi & 3);
        }
        else
        {
            ppc_put(c, 0x7C100120u | (crReg << 21) | ((0x80u >> (bi >> 2)) << 12));
            at = ppc_bc_fwd(c, (bo & 8) ? 4 : 12, bi >> 2, bi & 3);
        }
        add_tail_exit(g, at, g->pc + 4, 0);
#if CX_JIT_WIDE
        if (last)
        {
            g->tail[g->nTail - 1].note = (g->insn + 1) | 7u << 8;
            g->tail[g->nTail - 1].apart = 1;
            exit_to(g, target);
            return 1;
        }
#endif
        g->j->stats.traceFollows[1]++;
        return 3;
    }
    if (opcd == 16 && !lk && g->j->followTaken && target > g->pc && target - g->pc <= 512 &&
        ((bo & 4) != 0) != ((bo & 16) != 0) && can_follow(g, target, FOLLOW_RETURN))
    {
        u32 skip;
        if (!(bo & 4))
        {
            ppc_cmpwi(c, 0, ctrReg, 0);
            skip = ppc_bc_fwd(c, (bo & 2) ? 12 : 4, 0, PPC_EQ);
        }
        else if (g->hcr && (bi >> 2) == 0) skip = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, 1, bi & 3);
        else if (fused) skip = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, 0, bi & 3);
        else if (g->hcr)
        {
            ppc_rlwinm(c, 0, crReg, 4 * (bi >> 2), 0, 31);
            ppc_put(c, 0x7C100120u | (0u << 21) | (0x80u << 12));
            skip = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, 0, bi & 3);
        }
        else
        {
            ppc_put(c, 0x7C100120u | (crReg << 21) | ((0x80u >> (bi >> 2)) << 12));
            skip = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, bi >> 2, bi & 3);
        }
        exit_to(g, g->pc + 4);
        ppc_patch_here(c, skip);
        return 3;
    }
    if (opcd == 16 && !lk && g->recordLive && g->nSeg == 1 && target <= g->pc && target != g->blockPc && target > g->blockPc)
        back_hint(g, target);
    if (opcd == 16 && !lk && g->joinsOn && g->segJoinable && target != g->blockPc && ((bo & 4) != 0) != ((bo & 16) != 0) &&
        g->nJoin < CX_JIT_MAX_INSNS &&
        ((target > g->pc && pc_in(g->joinFwd, g->nJoinFwd, target)) ||
         (target <= g->pc && pc_in(g->joinBack, g->nJoinBack, target))))
    {
        int backward = target <= g->pc, ok = 1;
        u32 at, k;
        if (backward)
        {
            for (k = 0; k < g->nLabel && g->label[k].pc != target; k++) {}
            ok = k < g->nLabel;
        }
        if (ok)
        {
            if (!(bo & 4))
            {
                ppc_cmpwi(c, 0, ctrReg, 0);
                at = ppc_bc_fwd(c, (bo & 2) ? 12 : 4, 0, PPC_EQ);
            }
            else if (g->hcr && (bi >> 2) == 0) at = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, 1, bi & 3);
            else if (fused) at = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, 0, bi & 3);
            else if (g->hcr)
            {
                ppc_rlwinm(c, 0, crReg, 4 * (bi >> 2), 0, 31);
                ppc_put(c, 0x7C100120u | (0u << 21) | (0x80u << 12));
                at = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, 0, bi & 3);
            }
            else
            {
                ppc_put(c, 0x7C100120u | (crReg << 21) | ((0x80u >> (bi >> 2)) << 12));
                at = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, bi >> 2, bi & 3);
            }
            join_add(g, at, target, backward);
            return 2;
        }
    }
    if (opcd == 16 && !lk && target != g->blockPc &&
        ((g->j->tailExits && (g->j->tailExits != 2 || target > g->pc)) || prof_cold(g, target)
#if CX_JIT_WIDE
         || way_never(g->note)
#endif
         ) &&
        ((bo & 4) != 0) != ((bo & 16) != 0) &&
        g->nTail < sizeof(g->tail) / sizeof(g->tail[0]))
    {
        Gen::TailExit *t = &g->tail[g->nTail++];
        u32 at, words = 3, i;
        if (!(bo & 4))
        {
            ppc_cmpwi(c, 0, ctrReg, 0);
            at = ppc_bc_fwd(c, (bo & 2) ? 12 : 4, 0, PPC_EQ);
        }
        else if (g->hcr && (bi >> 2) == 0) at = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, 1, bi & 3);
        else if (fused) at = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, 0, bi & 3);
        else if (g->hcr)
        {
            ppc_rlwinm(c, 0, crReg, 4 * (bi >> 2), 0, 31);
            ppc_put(c, 0x7C100120u | (0u << 21) | (0x80u << 12));
            at = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, 0, bi & 3);
        }
        else
        {
            ppc_put(c, 0x7C100120u | (crReg << 21) | ((0x80u >> (bi >> 2)) << 12));
            at = ppc_bc_fwd(c, (bo & 8) ? 12 : 4, bi >> 2, bi & 3);
        }
        t->at = at;
        t->pending = g->pending;
        t->target = target;
        t->indirect = 0;
        t->rs = g->rs;
#if CX_JIT_WIDE
        t->note = g->note;
        t->apart = way_never(g->note);
#endif
        for (i = 0; i < RC_COUNT; i++)
            if ((g->rs.dirty >> i) & 1) words++;
        for (i = 0; i < FC_COUNT; i++)
            if ((g->rs.fdirty >> i) & 1) words += 2;
        if (g->j->noChain) words += 4;
        g->slowWords += words;
        return 2;
    }
    if (!(bo & 4))
    {
        ppc_cmpwi(c, 0, ctrReg, 0);
        notTaken[nNot++] = ppc_bc_fwd(c, (bo & 2) ? 4 : 12, 0, PPC_EQ);
    }
    if (!(bo & 16))
    {
        if (g->hcr && (bi >> 2) == 0) notTaken[nNot++] = ppc_bc_fwd(c, (bo & 8) ? 4 : 12, 1, bi & 3);
        else if (fused) notTaken[nNot++] = ppc_bc_fwd(c, (bo & 8) ? 4 : 12, 0, bi & 3);
        else if (g->hcr)
        {
            ppc_rlwinm(c, 0, crReg, 4 * (bi >> 2), 0, 31);
            ppc_put(c, 0x7C100120u | (0u << 21) | (0x80u << 12));
            notTaken[nNot++] = ppc_bc_fwd(c, (bo & 8) ? 4 : 12, 0, bi & 3);
        }
        else
        {
            ppc_put(c, 0x7C100120u | (crReg << 21) | ((0x80u >> (bi >> 2)) << 12));
            notTaken[nNot++] = ppc_bc_fwd(c, (bo & 8) ? 4 : 12, bi >> 2, bi & 3);
        }
    }
    if (dynamic && xo == 528 && lk && !nNot && g->j->retStack && !g->j->noChain &&
        g->nRet < sizeof(g->retPc) / sizeof(g->retPc[0]))
    {
        g->callExit = 1;
        exit_to_reg(g, 3);
        g->callExit = 0;
        emit_return_point(g, g->pc + 4);
        return 1;
    }
    if (nNot == 1 && opcd == 16 && g->j->bcHint)
    {
        u32 lo = 0, hi = g->j->bcHintCount, at = notTaken[0];
        while (lo < hi)
        {
            u32 mid = (lo + hi) / 2;
            if (g->j->bcHint[2 * mid] < g->pc) lo = mid + 1;
            else hi = mid;
        }
        if (lo < g->j->bcHintCount && g->j->bcHint[2 * lo] == g->pc)
        {
            u32 pct = g->j->bcHint[2 * lo + 1], w = c->buf[at], hbo = (w >> 21) & 31;
            if ((hbo == 4 || hbo == 12) && (pct >= 90 || pct <= 10))
                c->buf[at] = (w & ~(31u << 21)) | ((hbo | (pct >= 90 ? 2u : 3u)) << 21);
        }
    }
    if (dynamic) exit_to_reg_ret(g, 3, xo == 16 && !lk);
    else if (!(opcd == 16 && !lk && target == g->blockPc && loop_back(g))) exit_to(g, target);
    for (k = 0; k < nNot; k++) ppc_patch_here(c, notTaken[k]);
    if (opcd == 16 && !lk && nNot && target != g->blockPc) return 2;
    if (opcd == 19 && xo == 16 && !lk && nNot && g->j->bclrCont) return 2;
    if (!nNot) return 1;
#if CX_JIT_WIDE
    g->note = (g->note & 0xFF) | 7u << 8;
#endif
    exit_to(g, g->pc + 4);
    return 1;
}

static void emit_pc_from_data(CxPpcCode *c)
{
    u32 skip;
    ppc_lwz(c, 7, 4 * CX_JIT_LINK_PC, 6);
    ppc_cmplwi(c, 0, 7, CX_JIT_LINK_PC_R3);
    skip = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_mr(c, 3, 7);
    ppc_patch_here(c, skip);
}

#if CX_JIT_WIDE
/* r8 = the set of the table for the address in r3; the low part of the table's address goes into the instructions that use it */
static s32 quick_set(CxJit *j, CxPpcCode *c, u32 rt, u32 tmp)
{
    const u64 at = (u64)(uintptr_t)j->quick;
    const s32 lo = (s32)(s16)(at & 0xFFFF);
    if (at >= 0x7FFF0000u) c->overflow = 1;
    ppc_rlwinm(c, rt, 3, 2, 28 - CX_JIT_QUICK_BITS, 27);
    ppc_lis(c, tmp, (s32)(((u32)at - (u32)lo) >> 16));
    ppc_add(c, rt, rt, tmp);
    return lo;
}

/* the same for the small table in front of it */
static s32 quick1_set(CxJit *j, CxPpcCode *c, u32 rt)
{
    const u64 at = (u64)(uintptr_t)j->quick1;
    const s32 lo = (s32)(s16)(at & 0xFFFF);
    if (at >= 0x7FFF0000u) c->overflow = 1;
    ppc_rlwinm(c, rt, 3, 1, 25, 28);
    ppc_rlwimi(c, rt, 3, 30, 17, 24);
    ppc_addis(c, rt, rt, (s32)(((u32)at - (u32)lo) >> 16));
    return lo;
}
#endif

static void emit_chain(CxJit *j, CxPpcCode *c)
{
    u32 slow[14], n = 0, k;
#if CX_JIT_WIDE
    u32 next, over, other, back, look, miss[3], nMiss = 0, no[2];
    s32 lo, lo1;
    j->rtJumpR3 = c->buf + c->pos;
    lo1 = quick1_set(j, c, 9);
    ppc_lwz(c, 11, lo1, 9);
    ppc_lwz(c, 12, lo1 + 4, 9);
    ppc_cmplw(c, 0, 11, 3);
    ppc_mtctr(c, 12);
    next = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_bctr(c);
    ppc_patch_here(c, next);
    lo = quick_set(j, c, 10, 8);
    ppc_lwz(c, 11, lo, 10);
    ppc_lwz(c, 12, lo + 4, 10);
    ppc_cmplw(c, 0, 11, 3);
    over = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_lwz(c, 11, lo + 8, 10);
    ppc_lwz(c, 12, lo + 12, 10);
    ppc_cmplw(c, 0, 11, 3);
    next = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_patch_here(c, over);
    ppc_stw(c, 3, lo1, 9);
    ppc_mtctr(c, 12);
    ppc_stw(c, 12, lo1 + 4, 9);
    ppc_bctr(c);
#endif
    j->rtExit = c->buf + c->pos;
    ppc_lwz(c, 3, OFF_PC, JR_CPU);
#if CX_JIT_WIDE
    ppc_patch_here(c, next);
#endif
    j->rtExitR3 = c->buf + c->pos;
    if (j->linkProf)
    {
        ppc_ld(c, 11, (s32)JOFF(chainRun), JR_JIT);
        ppc_addi(c, 11, 11, 1);
        ppc_std(c, 11, (s32)JOFF(chainRun), JR_JIT);
    }
    ppc_mr(c, 4, JR_CYC);
    if (s_down)
    {
        ppc_cmpdi(c, 0, JR_CYC, 0);
        slow[n++] = ppc_bc_fwd(c, 4, 0, PPC_GT);
    }
    else
    {
    ppc_cmpld(c, 0, 4, JR_NEXT);
    slow[n++] = ppc_bc_fwd(c, 4, 0, PPC_LT);
    }
    ppc_lwz(c, 6, (s32)offsetof(CxGekko, stop), JR_CPU);
    ppc_lwz(c, 7, (s32)JOFF(curInvalidated), JR_JIT);
    ppc_or(c, 6, 6, 7);
    ppc_cmpwi(c, 0, 6, 0);
    slow[n++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_lwz(c, 6, (s32)offsetof(CxGekko, batGen), JR_CPU);
    ppc_lwz(c, 5, (s32)offsetof(CxGekko, msr), JR_CPU);
    ppc_rlwinm(c, 7, 5, 28, 30, 31);
    if (!CX_JIT_WIDE || j->fpCtx) ppc_rlwimi(c, 7, 5, 21, 29, 29);
    ppc_rlwimi(c, 7, 6, 3, 0, 28);
    ppc_lwz(c, 6, (s32)JOFF(fullGen), JR_JIT);
    ppc_cmpw(c, 0, 7, 6);
#if CX_JIT_WIDE
    other = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    back = c->pos;
    if (j->quickAll)
    {
        /* Like rtJumpR3. The block itself and its place in the big hash table are mostly not in the caches */
        ppc_lwz(c, 10, (s32)JOFF(quickGen), JR_JIT);
        lo1 = quick1_set(j, c, 8);
        ppc_xor(c, 10, 10, 7);
        ppc_lwz(c, 11, lo1, 8);
        ppc_lwz(c, 12, lo1 + 4, 8);
        ppc_cmplwi(c, 0, 10, CX_JIT_QUICK_REAL);
        over = ppc_bc_fwd(c, 12, 0, PPC_EQ);
        ppc_cmplwi(c, 0, 10, 0);
        no[0] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
        ppc_patch_here(c, over);
        ppc_or(c, 10, 10, 3);
        ppc_cmplw(c, 0, 11, 10);
        ppc_mtctr(c, 12);
        no[1] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
        ppc_bctr(c);
        ppc_patch_here(c, no[0]);
        ppc_patch_here(c, no[1]);
    }
#else
    slow[n++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
#endif
    static_assert(CX_JIT_HASH_SIZE == 65536, "emit_chain hashes on 16 bits");
    ppc_rlwinm(c, 8, 3, 30, 16, 31);
    ppc_rlwinm(c, 10, 3, 14, 16, 31);
    ppc_xor(c, 8, 8, 10);
#if defined(CX_JIT_ABI_XBOX)
    ppc_rlwinm(c, 8, 8, 2, 14, 29);
    ppc_addi(c, 8, 8, (s32)JOFF(hash));
    ppc_lwzx(c, 9, JR_JIT, 8);
    ppc_cmplwi(c, 0, 9, 0);
#else
    ppc_rlwinm(c, 8, 8, 3, 13, 28);
    ppc_addi(c, 8, 8, (s32)JOFF(hash));
    ppc_ldx(c, 9, JR_JIT, 8);
    ppc_cmpldi(c, 0, 9, 0);
#endif
#if CX_JIT_WIDE
    look = c->pos - 1;
    slow[n++] = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_lwz(c, 10, (s32)offsetof(CxJitBlock, pc), 9);
    ppc_cmpw(c, 0, 10, 3);
    miss[nMiss++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_lwz(c, 10, (s32)offsetof(CxJitBlock, gen), 9);
    ppc_cmpw(c, 0, 10, 7);
    miss[nMiss++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_lwz(c, 10, (s32)offsetof(CxJitBlock, valid), 9);
    ppc_cmpwi(c, 0, 10, 0);
    miss[nMiss++] = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    if (!(j->fewBack & 1))
        while (nMiss) slow[n++] = miss[--nMiss];
#else
    slow[n++] = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_lwz(c, 10, (s32)offsetof(CxJitBlock, pc), 9);
    ppc_cmpw(c, 0, 10, 3);
    slow[n++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_lwz(c, 10, (s32)offsetof(CxJitBlock, gen), 9);
    ppc_cmpw(c, 0, 10, 7);
    slow[n++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_lwz(c, 10, (s32)offsetof(CxJitBlock, valid), 9);
    ppc_cmpwi(c, 0, 10, 0);
    slow[n++] = ppc_bc_fwd(c, 12, 0, PPC_EQ);
#endif
    if (!j->lateEvents)
    {
        ppc_lwz(c, 10, (s32)offsetof(CxJitBlock, insns), 9);
        if (s_down)
        {
            ppc_cmpd(c, 0, JR_CYC, 10);
            slow[n++] = ppc_bc_fwd(c, 12, 0, PPC_LT);
        }
        else
        {
        ppc_add(c, 10, 4, 10);
        ppc_cmpld(c, 0, 10, JR_NEXT);
        slow[n++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
        }
    }
#if defined(CX_JIT_ABI_XBOX)
    ppc_stw(c, 9, (s32)JOFF(cur), JR_JIT);
    ppc_lwz(c, 12, (s32)offsetof(CxJitBlock, body), 9);
#else
    ppc_std(c, 9, (s32)JOFF(cur), JR_JIT);
#if CX_JIT_WIDE
    ppc_ld(c, 12, (s32)offsetof(CxJitBlock, entry), 9);
#else
    ppc_ld(c, 12, (s32)offsetof(CxJitBlock, body), 9);
#endif
#endif
    if (j->linkProf)
    {
        ppc_ld(c, 11, (s32)JOFF(chainRun) + 8, JR_JIT);
        ppc_addi(c, 11, 11, 1);
        ppc_std(c, 11, (s32)JOFF(chainRun) + 8, JR_JIT);
    }
#if CX_JIT_WIDE
    /* the next jump there finds it in the table */
    ppc_lwz(c, 10, (s32)JOFF(quickGen), JR_JIT);
    ppc_cmplw(c, 0, 10, 7);
    over = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    lo = quick_set(j, c, 8, 10);
    ppc_lwz(c, 10, lo, 8);
    ppc_lwz(c, 11, lo + 4, 8);
    ppc_stw(c, 3, lo, 8);
    ppc_stw(c, 12, lo + 4, 8);
    ppc_stw(c, 10, lo + 8, 8);
    ppc_stw(c, 11, lo + 12, 8);
    lo = quick1_set(j, c, 8);
    ppc_stw(c, 3, lo, 8);
    ppc_stw(c, 12, lo + 4, 8);
    if (j->quickAll)
    {
        next = ppc_b_fwd(c);
        ppc_patch_here(c, over);
        ppc_xori(c, 10, 10, CX_JIT_QUICK_REAL);
        ppc_cmplw(c, 0, 10, 7);
        over = ppc_bc_fwd(c, 4, 0, PPC_EQ);
        lo = quick1_set(j, c, 8);
        ppc_ori(c, 11, 3, CX_JIT_QUICK_REAL);
        ppc_stw(c, 12, lo + 4, 8);
        ppc_stw(c, 11, lo, 8);
        ppc_patch_here(c, next);
    }
    ppc_patch_here(c, over);
#endif
    ppc_mtctr(c, 12);
    ppc_bctr(c);
#if CX_JIT_WIDE
    /*
     * An exception was entered or left: only MSR.IR or MSR.DR is another. The same as at the start of a block in cx_jit_run_one, as long as
     * the tables are made: r5 = MSR, r6 = the context until now, r7 = the new one. What the game has written for the GPU is handed over at such
     * a place, and that takes C
     */
    ppc_patch_here(c, other);
    ppc_lwz(c, 10, (s32)JOFF(gatherLen), JR_JIT);
    ppc_xor(c, 8, 7, 6);
    ppc_cmplwi(c, 0, 10, 0);
    slow[n++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_cmplwi(c, 0, 8, 3);
    slow[n++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    ppc_lwz(c, 8, (s32)JOFF(virtGen), JR_JIT);
    ppc_lwz(c, 10, (s32)offsetof(CxGekko, batGen), JR_CPU);
    ppc_cmplw(c, 0, 8, 10);
    slow[n++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_rlwinm(c, 8, 5, 0, 27, 27); /* MSR.DR */
    load_ptr(c, 10, (s32)JOFF(fastReal), JR_JIT);
    ppc_cmplwi(c, 0, 8, 0);
    over = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    if (j->r1h && r1_pin(j))
    {
        ppc_rlwinm(c, 8, r1_pin(j), 2, 30, 31);
        ppc_cmplwi(c, 0, 8, 2);
        slow[n++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    }
    load_ptr(c, 10, (s32)JOFF(fastVirt), JR_JIT);
    ppc_patch_here(c, over);
    store_ptr(c, 10, (s32)JOFF(fastPage), JR_JIT);
    ppc_stw(c, 7, (s32)JOFF(fullGen), JR_JIT);
    ppc_put(c, 0x48000000u | ((u32)((s32)(back - c->pos) * 4) & 0x03FFFFFCu));
    if (nMiss)
    {
        /* Two blocks that go on in turns would stand in each other's way for ever: C puts the one it looks for in front */
        for (k = 0; k < nMiss; k++) ppc_patch_here(c, miss[k]);
        ppc_ld(c, 9, (s32)offsetof(CxJitBlock, hashNext), 9);
        ppc_put(c, 0x48000000u | ((u32)((s32)(look - c->pos) * 4) & 0x03FFFFFCu));
    }
#endif
    for (k = 0; k < n; k++) ppc_patch_here(c, slow[k]);
}

static void emit_store_routines(CxPpcCode *c, CxJit *j);
#if CX_JIT_WIDE
static void emit_light(CxPpcCode *c, CxJit *j);
static void emit_light2(CxPpcCode *c, CxJit *j);
#endif
#if CX_JIT_WIDE
static void enter_regs(const CxJit *j, CxPpcCode *c)
{
    u32 r;
    after_c(c);
    if (j->hostCr0) hcr_from_mem(c, 0);
    for (r = 0; r < RC_COUNT; r++)
        if ((j->pinMask >> r) & 1) ppc_lwz(c, RCH(r), rc_off(j->pin[r]), JR_CPU);
    for (r = 0; r < FC_COUNT; r++)
        if ((j->fpinMask >> r) & 1) ppc_lfd(c, FC_FIRST + r, fc_off(j->fpin[r]), JR_CPU);
}
#endif

void cx_jit_emit_runtime(CxJit *j)
{
    CxPpcCode cc, *c = &cc;
    s_down = j->downCount;
#if CX_JIT_WIDE
    s_state = j->stateCr && j->hostCr0;
    s_ram8 = (u64)(uintptr_t)j->sys->bus.ram == 0x80000000u;
#endif
    u8 *start = j->mem;
    u32 r;
#if defined(CX_JIT_ABI_ELFV1)
    start += 32;
#endif
    c->buf = (u32 *)start;
    c->pos = 0;
    c->cap = CX_JIT_WIDE ? 3072 : 2048;
    c->overflow = 0;
#if defined(CX_JIT_ABI_XBOX)
    ppc_stwu(c, 1, -FRAME, 1);
#else
    ppc_stdu(c, 1, -FRAME, 1);
#endif
    ppc_mflr(c, 0);
    ppc_std(c, 0, FRAME_LR, 1);
    ppc_mfcr(c, 0);
    ppc_stw(c, 0, FRAME_CR, 1);
    for (r = 14; r < 32; r++) ppc_std(c, r, FRAME_GPR + 8 * (s32)(r - 14), 1);
    for (r = 14; r < 32; r++) ppc_stfd(c, r, FRAME_FPR + 8 * (s32)(r - 14), 1);
    if (j->frameCheck)
    {
        for (r = 14; r < 32; r++) ppc_stfd(c, r, (s32)offsetof(CxJit, callerFpr) + 8 * (s32)(r - 14), 3);
        ppc_stw(c, 1, (s32)offsetof(CxJit, entrySp), 3);
        for (r = 0; r < 54; r++)
        {
            ppc_ld(c, 0, 8 * (s32)r, 1);
            ppc_std(c, 0, (s32)offsetof(CxJit, frameCopy) + 8 * (s32)r, 3);
        }
    }
#if CX_JIT_WIDE
    ppc_std(c, 2, FRAME_ABI, 1);
    ppc_std(c, 13, FRAME_ABI + 8, 1);
    ppc_addi(c, JR_CPU, 3, -CX_JIT_BEHIND);
    load_ptr(c, JR_RAM, (s32)(offsetof(CxSystem, bus) + offsetof(CxBus, ram)) - (s32)offsetof(CxSystem, cpu), JR_CPU);
    ppc_mr(c, JR_HP, JR_RAM); /* both always hold an address in the game's memory: w_base changes only the 30 bits below */
#else
    ppc_mr(c, JR_JIT, 3);
    load_ptr(c, JR_CPU, (s32)offsetof(CxJit, sys), JR_JIT);
    load_ptr(c, JR_RAM, (s32)(offsetof(CxSystem, bus) + offsetof(CxBus, ram)), JR_CPU);
    ppc_addi(c, JR_CPU, JR_CPU, (s32)offsetof(CxSystem, cpu));
    load_ptr(c, JR_FAST, (s32)JOFF(fastPage), JR_JIT);
#endif
    after_c(c);
    if (j->hostCr0) hcr_from_mem(c, 0);
    for (r = 0; r < RC_COUNT; r++)
        if ((j->pinMask >> r) & 1) ppc_lwz(c, RCH(r), rc_off(j->pin[r]), JR_CPU);
    if (!CX_JIT_WIDE && j->r1h && r1_pin(j))
    {
        u32 off;
        ppc_lwz(c, 0, (s32)JOFF(r1hOn), JR_JIT);
        ppc_cmpwi(c, 0, 0, 0);
        off = ppc_bc_fwd(c, 12, 0, PPC_EQ);
        r1h_set(c, j);
        ppc_patch_here(c, off);
    }
    for (r = 0; r < FC_COUNT; r++)
        if ((j->fpinMask >> r) & 1) ppc_lfd(c, FC_FIRST + r, fc_off(j->fpin[r]), JR_CPU);
    ppc_mtctr(c, 4);
    ppc_bctr(c);
    emit_chain(j, c);
#if CX_JIT_WIDE
    j->rtExitTime = c->buf + c->pos;
#endif
    ppc_li(c, 0, 0);
    store_ptr(c, 0, (s32)JOFF(cur), JR_JIT);
    j->rtExitSlowR3 = c->buf + c->pos;
    ppc_stw(c, 3, OFF_PC, JR_CPU);
    j->rtExitSlow = c->buf + c->pos;
    if (j->hostCr0) hcr_to_mem(c, 0, 5);
    for (r = 0; r < RC_COUNT; r++)
        if ((j->pinMask >> r) & 1) ppc_stw(c, RCH(r), rc_off(j->pin[r]), JR_CPU);
    for (r = 0; r < FC_COUNT; r++)
        if ((j->fpinMask >> r) & 1) ppc_stfd(c, FC_FIRST + r, fc_off(j->fpin[r]), JR_CPU);
    before_c(c);
#if CX_JIT_WIDE
    /* C may know at once where to go on: then this frame stays */
    jit_ptr(c, 3);
    call_fn(c, (u64)(uintptr_t)cx_jit_next, 0);
    ppc_cmpldi(c, 0, 3, 0);
    r = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_mtctr(c, 3);
    enter_regs(j, c);
    ppc_bctr(c);
    ppc_patch_here(c, r);
#endif
    ppc_ld(c, 0, FRAME_LR, 1);
    ppc_mtlr(c, 0);
    ppc_lwz(c, 0, FRAME_CR, 1);
    ppc_mtcrf(c, 0xFF, 0);
    if (j->frameCheck)
        for (r = 14; r < 32; r++) ppc_lfd(c, r, (s32)JOFF(callerFpr) + 8 * (s32)(r - 14), JR_JIT);
    else
        for (r = 14; r < 32; r++) ppc_lfd(c, r, FRAME_FPR + 8 * (s32)(r - 14), 1);
    for (r = 14; r < 32; r++) ppc_ld(c, r, FRAME_GPR + 8 * (s32)(r - 14), 1);
#if CX_JIT_WIDE
    ppc_ld(c, 2, FRAME_ABI, 1);
    ppc_ld(c, 13, FRAME_ABI + 8, 1);
#endif
    ppc_addi(c, 1, 1, FRAME);
    ppc_blr(c);
    j->rtLinkReq = c->buf + c->pos;
    ppc_mflr(c, 5);
    ppc_addi(c, 5, 5, -4);
    store_ptr(c, 5, (s32)JOFF(linkSite), JR_JIT);
    ppc_lwz(c, 6, 4, 5);
    load_ptr(c, 7, (s32)JOFF(mem), JR_JIT);
    ppc_add(c, 6, 6, 7);
    emit_pc_from_data(c);
#if CX_JIT_WIDE
    ppc_lwz(c, 6, 4 * CX_JIT_LINK_BLK, 6);
    load_ptr(c, 7, (s32)JOFF(blocks), JR_JIT);
    ppc_add(c, 6, 6, 7);
#elif defined(CX_JIT_ABI_XBOX)
    ppc_lwz(c, 6, 4 * CX_JIT_LINK_BLK + 4, 6);
#else
    ppc_ld(c, 6, 4 * CX_JIT_LINK_BLK, 6);
#endif
    store_ptr(c, 6, (s32)JOFF(cur), JR_JIT);
    {
        s32 off = (s32)((u8 *)j->rtExitSlowR3 - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
    }
    j->rtPolyReq = c->buf + c->pos;
    ppc_mflr(c, 5);
    ppc_addi(c, 5, 5, -4);
    store_ptr(c, 5, (s32)JOFF(polySite), JR_JIT);
    ppc_lwz(c, 6, 4, 5);
    load_ptr(c, 7, (s32)JOFF(mem), JR_JIT);
    ppc_add(c, 6, 6, 7);
#if CX_JIT_WIDE
    ppc_lwz(c, 6, 4 * CX_JIT_LINK_BLK, 6);
    load_ptr(c, 7, (s32)JOFF(blocks), JR_JIT);
    ppc_add(c, 6, 6, 7);
#elif defined(CX_JIT_ABI_XBOX)
    ppc_lwz(c, 6, 4 * CX_JIT_LINK_BLK + 4, 6);
#else
    ppc_ld(c, 6, 4 * CX_JIT_LINK_BLK, 6);
#endif
    store_ptr(c, 6, (s32)JOFF(cur), JR_JIT);
    {
        s32 off = (s32)((u8 *)j->rtExitSlowR3 - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
    }
    j->rtExitData = c->buf + c->pos;
    ppc_mflr(c, 5);
    restore_lr(c);
    ppc_lwz(c, 6, 0, 5);
    load_ptr(c, 7, (s32)JOFF(mem), JR_JIT);
    ppc_add(c, 6, 6, 7);
    emit_pc_from_data(c);
    {
        s32 off = (s32)((u8 *)j->rtExitR3 - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
    }
    j->rtSlow = c->buf + c->pos;
    {
        u32 back;
        before_c(c);
        if (j->hostCr0)
        {
            ppc_put(c, 0x7C000026u | (0u << 21) | (1u << 20) | (0x40u << 12));
            ppc_stw(c, 0, (s32)JOFF(slowCr), JR_JIT);
        }
        ppc_mflr(c, 0);
        store_ptr(c, 0, (s32)JOFF(slowDesc), JR_JIT);
        ppc_stw(c, 3, (s32)JOFF(slowEa), JR_JIT);
        ppc_stw(c, 8, (s32)JOFF(slowHi), JR_JIT);
        ppc_stw(c, 10, (s32)JOFF(slowLo), JR_JIT);
        for (r = 0; r < RC_COUNT; r++) ppc_stw(c, RCH(r), (s32)(JOFF(slowGpr) + 4 * r), JR_JIT);
        for (r = 0; r < FC_COUNT; r++) ppc_stfd(c, FC_FIRST + r, (s32)(JOFF(slowFpr) + 8 * r), JR_JIT);
        jit_ptr(c, 3);
        call_fn(c, (u64)(uintptr_t)cx_jit_slow, 0); /* the registers are in slowGpr */
        for (r = 0; r < RC_COUNT; r++) ppc_lwz(c, RCH(r), (s32)(JOFF(slowGpr) + 4 * r), JR_JIT);
        for (r = 0; r < FC_COUNT; r++) ppc_lfd(c, FC_FIRST + r, (s32)(JOFF(slowFpr) + 8 * r), JR_JIT);
        after_c(c);
        if (j->hostCr0) hcr_from_mem(c, 0);
        ppc_cmpwi(c, 0, 3, 0);
        back = ppc_bc_fwd(c, 12, 0, PPC_EQ);
        {
            s32 off = (s32)((u8 *)j->rtExit - (u8 *)(c->buf + c->pos));
            ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
        }
        ppc_patch_here(c, back);
        load_ptr(c, 11, (s32)JOFF(slowDesc), JR_JIT);
        ppc_addi(c, 11, 11, (s32)sizeof(CxJitSlowDesc));
        ppc_mtctr(c, 11);
        j->rtSlowReload = j->fifoKeepSlow;
        if (j->rtSlowReload)
        {
            ppc_lwz(c, 9, (s32)JOFF(gatherLen), JR_JIT);
            load_ptr(c, 12, (s32)JOFF(gatherPtr), JR_JIT);
        }
        ppc_bctr(c);
    }
    if (j->sharedStores) emit_store_routines(c, j);
#if CX_JIT_WIDE
    emit_light(c, j);
    emit_light2(c, j);
    /* for the second stage: an access of its code through C, with all registers as they were afterwards */
    j->rtT2Slow = c->buf + c->pos;
    for (r = 0; r < 32; r++)
        if (r != 1 && r != JR_CPU) ppc_std(c, r, (s32)JOFF(t2Gpr) + 8 * (s32)r, JR_JIT);
    for (r = 0; r < 32; r++) ppc_stfd(c, r, (s32)JOFF(t2Fpr) + 8 * (s32)r, JR_JIT);
    ppc_mfcr(c, 0);
    ppc_stw(c, 0, (s32)JOFF(t2Cr), JR_JIT);
    ppc_mflr(c, 3);
    store_ptr(c, 3, (s32)JOFF(t2Desc), JR_JIT);
    before_c(c);
    jit_ptr(c, 3);
    call_fn(c, (u64)(uintptr_t)cx_jit_t2_slow, 0);
    for (r = 0; r < 32; r++) ppc_lfd(c, r, (s32)JOFF(t2Fpr) + 8 * (s32)r, JR_JIT);
    ppc_lwz(c, 0, (s32)JOFF(t2Cr), JR_JIT);
    ppc_mtcrf(c, 0xFF, 0);
    state_all(c);
    ppc_ld(c, 0, (s32)JOFF(t2Back), JR_JIT);
    ppc_mtctr(c, 0);
    for (r = 2; r < 32; r++)
        if (r != JR_CYC && r != JR_CPU) ppc_ld(c, r, (s32)JOFF(t2Gpr) + 8 * (s32)r, JR_JIT);
    clock_after_c(c);
    ppc_ld(c, 0, (s32)JOFF(t2Gpr), JR_JIT);
    ppc_bctr(c);
#endif
    {
        enum { KF = 224 };
        u32 *kstart = c->buf + c->pos, k, top;
#if defined(CX_JIT_ABI_XBOX)
        ppc_stwu(c, 1, -KF, 1);
#else
        ppc_stdu(c, 1, -KF, 1);
#endif
        for (k = 0; k < 12; k++) ppc_stfd(c, 14 + k, 112 + 8 * (s32)k, 1);
        for (k = 0; k < 12; k++) ppc_lfs(c, 14 + k, 4 * (s32)k, 3);
        ppc_addi(c, 3, 3, 48);
        ppc_mtctr(c, 4);
        top = c->pos;
        for (k = 0; k < 7; k++) ppc_lfs(c, k, 4 * (s32)k, 3);
        ppc_fmuls(c, 7, 14, 1);
        ppc_fmuls(c, 8, 15, 1);
        ppc_fmuls(c, 9, 16, 1);
        ppc_put(c, ppc_a(59, 7, 17, 7, 2, 29));
        ppc_put(c, ppc_a(59, 8, 18, 8, 2, 29));
        ppc_put(c, ppc_a(59, 9, 19, 9, 2, 29));
        ppc_put(c, ppc_a(59, 7, 20, 7, 3, 29));
        ppc_put(c, ppc_a(59, 8, 21, 8, 3, 29));
        ppc_put(c, ppc_a(59, 9, 22, 9, 3, 29));
        ppc_fadds(c, 7, 23, 7);
        ppc_fadds(c, 8, 24, 8);
        ppc_fadds(c, 9, 25, 9);
        ppc_fmuls(c, 10, 14, 4);
        ppc_fmuls(c, 11, 15, 4);
        ppc_fmuls(c, 12, 16, 4);
        ppc_put(c, ppc_a(59, 10, 17, 10, 5, 29));
        ppc_put(c, ppc_a(59, 11, 18, 11, 5, 29));
        ppc_put(c, ppc_a(59, 12, 19, 12, 5, 29));
        ppc_put(c, ppc_a(59, 10, 20, 10, 6, 29));
        ppc_put(c, ppc_a(59, 11, 21, 11, 6, 29));
        ppc_put(c, ppc_a(59, 12, 22, 12, 6, 29));
        for (k = 0; k < 6; k++)
        {
            u32 v = k < 3 ? 7 + k : 10 + (k - 3), o = k < 3 ? 32 + 4 * k : 48 + 4 * (k - 3);
            ppc_lfs(c, 13, (s32)o, 3);
            ppc_put(c, ppc_a(59, v, v, 13, 0, 29));
            ppc_stfs(c, v, (s32)o, 3);
        }
        ppc_addi(c, 3, 3, 64);
        ppc_put(c, 0x42000000u | (((top - c->pos) * 4) & 0xFFFCu));
        for (k = 0; k < 12; k++) ppc_lfd(c, 14 + k, 112 + 8 * (s32)k, 1);
        ppc_addi(c, 1, 1, KF);
        ppc_blr(c);
#if defined(CX_JIT_ABI_ELFV1)
        j->g4qDesc[0] = (u64)(uintptr_t)kstart;
        j->g4qDesc[1] = ((const u64 *)(uintptr_t)helper_addr())[1];
        j->g4qDesc[2] = 0;
        *(void **)&j->g4qKernel = (void *)j->g4qDesc;
#else
        *(void **)&j->g4qKernel = (void *)kstart;
#endif
    }
    {
        enum { KF = 256 };
        u32 *kstart = c->buf + c->pos, k, top, bfirst, bstore;
        static const u8 mo[12] = { 0x00, 0x04, 0x08, 0x10, 0x14, 0x18, 0x20, 0x24, 0x28, 0x30, 0x34, 0x38 };
#if defined(CX_JIT_ABI_XBOX)
        ppc_stwu(c, 1, -KF, 1);
#else
        ppc_stdu(c, 1, -KF, 1);
#endif
        for (k = 0; k < 18; k++) ppc_stfd(c, 14 + k, 112 + 8 * (s32)k, 1);
        ppc_mtctr(c, 4);
        top = c->pos;
        ppc_lwz(c, 6, 28, 3);
        ppc_lwz(c, 7, 32, 3);
        ppc_add(c, 6, 6, 5);
        for (k = 0; k < 7; k++) ppc_lfs(c, k, 4 * (s32)k, 3);
        for (k = 0; k < 12; k++) ppc_lfs(c, 14 + k, mo[k], 6);
        for (k = 0; k < 3; k++)
        {
            ppc_fmuls(c, 7 + k, 1, 17 + k);
            ppc_put(c, ppc_a(59, 7 + k, 0, 7 + k, 14 + k, 29));
            ppc_put(c, ppc_a(59, 7 + k, 2, 7 + k, 20 + k, 29));
            ppc_fadds(c, 7 + k, 23 + k, 7 + k);
            ppc_fmuls(c, 10 + k, 4, 17 + k);
            ppc_put(c, ppc_a(59, 10 + k, 3, 10 + k, 14 + k, 29));
            ppc_put(c, ppc_a(59, 10 + k, 5, 10 + k, 20 + k, 29));
        }
        ppc_cmpwi(c, 0, 7, 0);
        bfirst = c->pos;
        ppc_put(c, 0x41820000u);
        for (k = 0; k < 6; k++) ppc_put(c, ppc_a(59, 26 + k, 7 + k, 26 + k, 6, 29));
        bstore = ppc_b_fwd(c);
        ppc_patch_here(c, bfirst);
        for (k = 0; k < 6; k++) ppc_fmuls(c, 26 + k, 7 + k, 6);
        ppc_patch_here(c, bstore);
        for (k = 0; k < 6; k++) ppc_stfs(c, 26 + k, 40 + 4 * (s32)k, 3);
        ppc_addi(c, 3, 3, 64);
        ppc_put(c, 0x42000000u | (((top - c->pos) * 4) & 0xFFFCu));
        for (k = 0; k < 18; k++) ppc_lfd(c, 14 + k, 112 + 8 * (s32)k, 1);
        ppc_addi(c, 1, 1, KF);
        ppc_blr(c);
#if defined(CX_JIT_ABI_ELFV1)
        j->mhDesc[0] = (u64)(uintptr_t)kstart;
        j->mhDesc[1] = ((const u64 *)(uintptr_t)helper_addr())[1];
        j->mhDesc[2] = 0;
        *(void **)&j->mhKernel = (void *)j->mhDesc;
#else
        *(void **)&j->mhKernel = (void *)kstart;
#endif
    }
    {
        enum { KF = 224 };
        u32 *kstart = c->buf + c->pos, k, top;
#if defined(CX_JIT_ABI_XBOX)
        ppc_stwu(c, 1, -KF, 1);
#else
        ppc_stdu(c, 1, -KF, 1);
#endif
        for (k = 0; k < 13; k++) ppc_stfd(c, 13 + k, 112 + 8 * (s32)k, 1);
        for (k = 0; k < 13; k++) ppc_lfs(c, k < 12 ? 14 + k : 13, 4 * (s32)k, 3);
        ppc_addi(c, 3, 3, 64);
        ppc_mtctr(c, 4);
        top = c->pos;
        for (k = 0; k < 3; k++) ppc_lfs(c, k, 4 * (s32)k, 3);
        for (k = 0; k < 3; k++)
        {
            u32 m = 14 + 4 * k;
            ppc_fmuls(c, 3, m, 0);
            ppc_fmuls(c, 4, m + 1, 1);
            ppc_put(c, ppc_a(59, 5, m + 2, 3, 2, 29));
            ppc_put(c, ppc_a(59, 6, m + 3, 4, 13, 29));
            ppc_fadds(c, 7, 5, 6);
            ppc_stfs(c, 7, 16 + 4 * (s32)k, 3);
        }
        ppc_addi(c, 3, 3, 32);
        ppc_put(c, 0x42000000u | (((top - c->pos) * 4) & 0xFFFCu));
        for (k = 0; k < 13; k++) ppc_lfd(c, 13 + k, 112 + 8 * (s32)k, 1);
        ppc_addi(c, 1, 1, KF);
        ppc_blr(c);
#if defined(CX_JIT_ABI_ELFV1)
        j->ggsDesc[0] = (u64)(uintptr_t)kstart;
        j->ggsDesc[1] = ((const u64 *)(uintptr_t)helper_addr())[1];
        j->ggsDesc[2] = 0;
        *(void **)&j->ggsKernel = (void *)j->ggsDesc;
#else
        *(void **)&j->ggsKernel = (void *)kstart;
#endif
    }
#if defined(CX_JIT_ABI_ELFV1)
    {
        u64 *desc = (u64 *)j->mem;
        desc[0] = (u64)(uintptr_t)start;
        desc[1] = ((const u64 *)(uintptr_t)helper_addr())[1];
        desc[2] = 0;
        *(void **)&j->enter = (void *)desc;
    }
#else
    *(void **)&j->enter = (void *)start;
#endif
    j->memUsed = (u32)((u8 *)(c->buf + c->pos) - j->mem);
    j->memUsed = (j->memUsed + 63) & ~63u;
#if CX_JIT_WIDE
    s_bMainEnd = 0;
#endif
    if (j->flushIcache) j->flushIcache(j->mem, j->memUsed);
}

static void patch_branch(CxJit *j, u32 *at, const u32 *to, u32 lk)
{
    s32 off = (s32)((const u8 *)to - (const u8 *)at);
    *at = 0x48000000u | ((u32)off & 0x03FFFFFCu) | lk;
    if (j->flushIcache) j->flushIcache(at, 4);
}

/* The jump of a way out, which goes to the next block in the end. In a block that lies apart it is not the place that asks for it: that one is in the cold memory, and the
   third word of it says where the jump is */
u32 *cx_jit_site_jump(const CxJit *j, u32 *site)
{
#if CX_JIT_WIDE
    if ((const u8 *)site >= j->mem + j->coldBase) return (u32 *)(j->mem + site[2]);
#endif
    return site;
}

int cx_jit_link(CxJit *j, u32 *site, CxJitBlock *b, u32 fromPc)
{
    u32 *const jump = cx_jit_site_jump(j, site);
    CxPpcCode cc, *c = &cc;
    u32 slow = 0, call = 0;
    u32 *entry = cx_jit_linked(b) + (j->entryCheck && j->fwdSkip && fromPc != 0xFFFFFFFFu && b->pc > fromPc ? 3 : 0);
#if CX_JIT_WIDE
    if (b->t2) /* it expects no more than the pinned registers */
    {
        const u32 from = cx_jit_link_data(j, site)[CX_JIT_LINK_KIND];
        patch_branch(j, jump, cx_jit_t2_way_in(b, from & 0xFFFFFF), from >> 24 == 0xFE);
        return 0;
    }
#endif
    if (j->memUsed + 256 > j->coldBase) return -1;
    c->buf = (u32 *)(j->mem + j->memUsed);
    c->pos = 0;
    c->cap = 64;
    c->overflow = 0;
    if (!j->entryCheck)
    {
        slow = event_within(c, (s32)b->insns, j->hintSlow ? 14 : 12);
    }
    {
        enum { N_TEMPS = 11 };
        static const u32 temps[N_TEMPS] = { 0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
        u32 dst[RC_COUNT], nm = 0, k, i, m, nl = 0, kind;
        s8 held[RC_COUNT];
        const u32 *data = cx_jit_link_data(j, site);
        call = data[CX_JIT_LINK_KIND] >> 24 == 0xFE;
        for (i = 0; i < RC_COUNT; i++) held[i] = (s8)cx_jit_link_held(j, data, i);
        for (k = 0; k < RC_COUNT; k++)
        {
            if (b->entryGuest[k] < 0) continue;
            for (i = 0; i < RC_COUNT && held[i] != b->entryGuest[k]; i++) {}
            if (i == RC_COUNT) nl++;
            else if (i != k) nm++;
        }
        if (nm > N_TEMPS) return -1;
        kind = nl ? 2 : nm ? 1 : 0;
        if (kind == 2 && !nm && j->entryCheck && j->linkSuffix)
        {
            u32 s, ok = 1;
            for (s = 0; s < b->nEntryLoads && held[(u32)b->entryLoad[s]] == b->entryGuest[(u32)b->entryLoad[s]]; s++) {}
            for (i = s; i < b->nEntryLoads; i++)
                if (held[(u32)b->entryLoad[i]] == b->entryGuest[(u32)b->entryLoad[i]]) ok = 0;
            if (ok)
            {
                kind = 3;
                j->stats.linkKind[3]++;
                if (j->linkProf)
                {
                    s32 o = (s32)(JOFF(linkRun) + 8 * kind);
                    ppc_ld(c, 11, o, JR_JIT);
                    ppc_addi(c, 11, 11, 1);
                    ppc_std(c, 11, o, JR_JIT);
                    patch_branch(j, c->buf + c->pos, b->body + s, 0);
                    c->pos++;
                    if (j->flushIcache) j->flushIcache(c->buf, c->pos * 4);
                    j->memUsed += (c->pos * 4 + 15) & ~15u;
                    patch_branch(j, jump, c->buf, call);
                }
                else patch_branch(j, jump, b->body + s, call);
                return 0;
            }
        }
        j->stats.linkKind[kind]++;
        nm = 0;
        if (j->linkProf)
        {
            s32 o = (s32)(JOFF(linkRun) + 8 * kind);
            ppc_ld(c, 11, o, JR_JIT);
            ppc_addi(c, 11, 11, 1);
            ppc_std(c, 11, o, JR_JIT);
        }
        for (k = 0; k < RC_COUNT; k++)
        {
            if (b->entryGuest[k] < 0) continue;
            for (i = 0; i < RC_COUNT && held[i] != b->entryGuest[k]; i++) {}
            if (i < RC_COUNT && i != k)
            {
                ppc_mr(c, temps[nm], RCH(i));
                dst[nm++] = k;
            }
        }
        for (m = 0; m < nm; m++) ppc_mr(c, RCH(dst[m]), temps[m]);
        for (k = 0; k < RC_COUNT; k++)
        {
            if (b->entryGuest[k] < 0) continue;
            for (i = 0; i < RC_COUNT && held[i] != b->entryGuest[k]; i++) {}
            if (i == RC_COUNT) ppc_lwz(c, RCH(k), rc_off(b->entryGuest[k]), JR_CPU);
        }
    }
    if (j->entryCheck && c->pos == 0)
    {
        patch_branch(j, jump, entry, call);
        return 0;
    }
    patch_branch(j, c->buf + c->pos, j->entryCheck ? entry : cx_jit_linked(b), 0);
    c->pos++;
    if (j->entryCheck)
    {
        if (c->overflow) return -1;
        if (j->flushIcache) j->flushIcache(c->buf, c->pos * 4);
        j->memUsed += (c->pos * 4 + 15) & ~15u;
        patch_branch(j, jump, c->buf, call);
        return 0;
    }
    ppc_patch_here(c, slow);
    ppc_lis(c, 3, (s32)(s16)(b->pc >> 16));
    ppc_ori(c, 3, 3, b->pc & 0xFFFF);
    patch_branch(j, c->buf + c->pos, j->rtExitR3, 0);
    c->pos++;
    if (c->overflow) return -1;
    if (j->flushIcache) j->flushIcache(c->buf, c->pos * 4);
    j->memUsed += (c->pos * 4 + 15) & ~15u;
    patch_branch(j, jump, c->buf, call);
    return 0;
}

u32 *cx_jit_poly_add(CxJit *j, u32 *n, CxJitBlock *b)
{
#if CX_JIT_WIDE
    u32 *const other = j->rtJumpR3; /* the table holds nothing for a wrong context */
#else
    u32 *const other = j->rtExitR3;
#endif
    u32 *p = (u32 *)(j->mem + j->memUsed), *p0 = p;
    if (!b || n[2] >= CX_JIT_POLY_MAX || j->memUsed + 512 > j->coldBase)
    {
        patch_branch(j, n, other, 0);
        return NULL;
    }
    if (j->dense & CX_JIT_DENSE_ICXOR)
    {
        p[0] = CX_JIT_IC_XORIS | (b->pc >> 16);
        p[1] = CX_JIT_IC_CMPLWI | (b->pc & 0xFFFF);
        p[2] = 0x40820000u | 12u;
        p += -1;
    }
    else
    {
        p[0] = 0x3C000000u | (b->pc >> 16);
        p[1] = 0x60000000u | (b->pc & 0xFFFF);
        p[2] = CX_JIT_IC_SET;
        p[3] = 0x40820000u | 12u;
    }
    p[4] = 0;
    p[5] = n[1];
    patch_branch(j, p + 6, j->rtPolyReq, 1);
    p[7] = n[1];
    p[8] = n[2] + 1;
    j->memUsed += (j->dense & CX_JIT_DENSE_ICXOR) ? 32 : 48;
    if (cx_jit_link(j, p + 4, b, 0xFFFFFFFFu))
    {
        patch_branch(j, p + 4, other, 0);
        if (j->flushIcache) j->flushIcache(p0, 36);
        patch_branch(j, n, other, 0);
        return NULL;
    }
    if (j->flushIcache) j->flushIcache(p0, 36);
    patch_branch(j, n, p0, 0);
    return p + 4;
}

void cx_jit_unlink(CxJit *j, u32 *site)
{
#if CX_JIT_WIDE
    u32 *const jump = cx_jit_site_jump(j, site);
    if (jump != site)
    {
        patch_branch(j, jump, site, 0);
        return;
    }
#endif
    patch_branch(j, site, j->rtLinkReq, 1);
}

const u32 *cx_jit_link_data(const CxJit *j, const u32 *site)
{
    return (const u32 *)(j->mem + site[1]);
}

void cx_jit_site_to_chain(CxJit *j, u32 *site)
{
    patch_branch(j, site, j->rtExitData, 1);
}

static int is_idle_loop_at(const u8 *ram, u32 phys, u32 pc, u32 n, int calls, u32 *getter)
{
    const u8 *code = ram + phys;
    u32 written = 0, readOk, k, last, nGet = 0;
    u32 writes[CX_JIT_MAX_INSNS], reads[CX_JIT_MAX_INSNS];
    if (getter) *getter = 0;
    if (n < 2 || n > 8) return 0;
    last = cx_load_be32(code + (n - 1) * 4);
    if ((last >> 26) != 16 || (last & 3) || !(last & (4u << 21))) return 0;
    if ((s32)(s16)(last & 0xFFFC) != -(s32)((n - 1) * 4)) return 0;
    for (k = 0; k + 1 < n; k++)
    {
        u32 op = cx_load_be32(code + k * 4), pri = op >> 26;
        u32 d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, xo = (op >> 1) & 1023;
        writes[k] = reads[k] = 0;
        switch (pri)
        {
        case 32: case 34: case 40: case 42:
            if (a == d) return 0;
            writes[k] = 1u << d;
            reads[k] = a ? 1u << a : 0;
            break;
        case 10: case 11:
            reads[k] = 1u << a;
            break;
        case 28:
        case 21:
            writes[k] = 1u << a;
            reads[k] = 1u << d;
            break;
        case 14:
            if (!calls) return 0;
            writes[k] = 1u << d;
            reads[k] = a ? 1u << a : 0;
            break;
        case 18:
        {
            u32 t, tPhys, i;
            if (!calls || nGet || (op & 3) != 1) return 0;
            t = pc + k * 4 + (u32)(((s32)(op << 6)) >> 6 & ~3);
            tPhys = phys + (t - pc);
            if ((t & 3) || tPhys + 16 > CX_RAM_SIZE) return 0;
            for (i = 0; i < 4; i++)
            {
                u32 g = cx_load_be32(ram + tPhys + i * 4), gp = g >> 26, gd = (g >> 21) & 31, ga = (g >> 16) & 31;
                if (g == 0x4E800020u) break;
                if ((gp != 32 && gp != 34 && gp != 40 && gp != 42) || ga == gd || i == 3) return 0;
                writes[k] |= 1u << gd;
                if (ga && !(writes[k] & (1u << ga))) reads[k] |= 1u << ga;
            }
            if (i == 0) return 0;
            nGet = i + 1;
            break;
        }
        case 31:
            if (xo == 0 || xo == 32)
            {
                reads[k] = (1u << a) | (1u << b);
                break;
            }
            if (calls && (xo == 40 || xo == 266) && !(op & 1))
            {
                writes[k] = 1u << d;
                reads[k] = (1u << a) | (1u << b);
                break;
            }
            return 0;
        default:
            return 0;
        }
    }
    for (k = 0; k + 1 < n; k++) written |= writes[k];
    readOk = ~written;
    for (k = 0; k + 1 < n; k++)
    {
        if (reads[k] & ~readOk) return 0;
        readOk |= writes[k];
    }
    if (getter) *getter = nGet;
    return 1;
}

static int is_cache_loop(const u8 *code, u32 pc, u32 *reg, s32 *step)
{
    u32 a = cx_load_be32(code), b2, c3, xo = (a >> 1) & 0x3FF, rb;
    if ((pc & 0xFFF) + 12 > 0x1000) return 0;
    if ((a >> 26) != 31 || (a & 1) || ((a >> 16) & 31) != 0) return 0;
    if (xo != 54 && xo != 86 && xo != 470 && xo != 246 && xo != 278) return 0;
    rb = (a >> 11) & 31;
    b2 = cx_load_be32(code + 4);
    c3 = cx_load_be32(code + 8);
    if ((b2 >> 26) != 14 || ((b2 >> 21) & 31) != rb || ((b2 >> 16) & 31) != rb) return 0;
    if (c3 != 0x4200FFF8u) return 0;
    *reg = rb;
    *step = (s32)(s16)(b2 & 0xFFFF);
    return 1;
}

static void emit_cache_loop(Gen *g, u32 reg, s32 step, u32 first)
{
    CxPpcCode *c = &g->c;
    u32 normal[3], nn = 0, k, rb, ctr;
    RegState saved;
    rb = rc_reg(g, reg);
    ctr = rc_reg(g, G_CTR);
    if (((first >> 1) & 0x3FF) == 470)
    {
        ppc_lwz(c, 3, (s32)offsetof(CxGekko, msr), JR_CPU);
        test_mask(c, 4, 3, CX_MSR_PR);
        normal[nn++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    }
    ppc_clrldi(c, 7, ctr, 32);
    ppc_cmpldi(c, 0, 7, 0);
    normal[nn++] = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_put(c, (7u << 26) | (6u << 21) | (7u << 16) | 3u);
    if (s_down)
    {
        ppc_cmpd(c, 0, JR_CYC, 6);
        normal[nn++] = ppc_bc_fwd(c, 12, 0, PPC_LT);
        ppc_subf(c, 6, 6, JR_CYC);
    }
    else
    {
    ppc_add(c, 6, 6, JR_CYC);
    ppc_cmpld(c, 0, 6, JR_NEXT);
    normal[nn++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    }
    saved = g->rs;
    ppc_put(c, (7u << 26) | (8u << 21) | (7u << 16) | ((u32)step & 0xFFFF));
    ppc_add(c, rb, rb, 8);
    rc_dirty(g, rb);
    ppc_li(c, ctr, 0);
    rc_dirty(g, ctr);
    ppc_mr(c, JR_CYC, 6);
    exit_to(g, g->blockPc + 12);
    g->rs = saved;
    for (k = 0; k < nn; k++) ppc_patch_here(c, normal[k]);
}

static void emit_hle_c(Gen *g, u32 pc, u64 fn)
{
    rc_flush(g);
    rc_reset_pins(g);
    g->kmask = 0;
    guards_reset(g);
    g->lrKnown = 0;
    call_helper_fn(g, pc, fn);
    rc_reload_pins(g);
    exit_branch(g, ppc_bc_fwd(&g->c, 4, 0, PPC_EQ));
    g->j->stats.hleCalls++;
}

static void emit_hle_c_ret(Gen *g, u32 pc, u64 fn)
{
    CxPpcCode *c = &g->c;
    u32 at, lr;
    if (!g->j->hleRet)
    {
        emit_hle_c(g, pc, fn);
        return;
    }
    rc_flush(g);
    rc_reset_pins(g);
    g->kmask = 0;
    guards_reset(g);
    g->lrKnown = 0;
    call_helper_fn(g, pc, fn);
    rc_reload_pins(g);
    lr = src_reg(g, G_LR);
    at = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_rlwinm(c, 3, lr, 0, 0, 29);
    exit_to_reg_ret(g, 3, 1);
    ppc_patch_here(c, at);
    g->j->stats.hleCalls++;
}

static const u32 s_psmtxConcat[51] = {
    0x9421FFC0u, 0xE0030000u, 0xD9C10008u, 0xE0C40000u, 0x3CC0803Du, 0xE0E40008u,
    0xD9E10010u, 0x38C69568u, 0xDBE10028u, 0xE1040010u, 0x11860018u, 0xE0430010u,
    0x11A70018u, 0xE3E60000u, 0x11C60098u, 0xE1240018u, 0x11E70098u, 0xE0230008u,
    0x1188601Eu, 0xE0630018u, 0x11C8709Eu, 0xE1440020u, 0x11A9681Eu, 0xE1640028u,
    0x11E9789Eu, 0xE0830020u, 0xE0A30028u, 0x118A605Cu, 0x11AB685Cu, 0x11CA70DCu,
    0x11EB78DCu, 0xF1850000u, 0x10460118u, 0x11BF685Eu, 0x10070118u, 0xF1C50010u,
    0x11FF78DEu, 0xF1A50008u, 0x1048111Eu, 0x1009011Eu, 0x104A115Cu, 0xC9C10008u,
    0xF1E50018u, 0x100B015Cu, 0xF0450020u, 0x101F015Eu, 0xC9E10010u, 0xF0050028u,
    0xCBE10028u, 0x38210040u, 0x4E800020u,
};

const u32 *cx_jit_hle_concat_words(void) { return s_psmtxConcat; }

static int hle_concat_match(const u8 *code, u32 pc, u32 *table)
{
    u32 k;
    if ((pc & 0xFFF) + 51 * 4 > 0x1000) return 0;
    for (k = 0; k < 51; k++)
    {
        u32 w = cx_load_be32(code + 4 * k), e = s_psmtxConcat[k];
        if (k == 4 || k == 7) { w &= 0xFFFF0000u; e &= 0xFFFF0000u; }
        if (w != e) return 0;
    }
    *table = ((u32)(s32)(s16)(cx_load_be32(code + 16) & 0xFFFF) << 16) + (u32)(s32)(s16)(cx_load_be32(code + 28) & 0xFFFF);
    return 1;
}

static const u32 s_memcpy[20] = {
    0x7C041840u, 0x41800028u, 0x3884FFFFu, 0x38C3FFFFu, 0x38A50001u, 0x4800000Cu, 0x8C040001u, 0x9C060001u, 0x34A5FFFFu, 0x4082FFF4u,
    0x4E800020u, 0x7C842A14u, 0x7CC32A14u, 0x38A50001u, 0x4800000Cu, 0x8C04FFFFu, 0x9C06FFFFu, 0x34A5FFFFu, 0x4082FFF4u, 0x4E800020u,
};

static const u32 s_sqrt[137] = {
    0x9421FFE0u, 0xD8210008u, 0x80C10008u, 0x8001000Cu, 0x54C30056u, 0x3C638010u, 0x28030000u, 0x40820014u,
    0xFC21087Au, 0x38000021u, 0x900D8FC0u, 0x480001F0u, 0x2C060000u, 0x41810030u, 0x54C3007Eu, 0x7C031B79u,
    0x40820008u, 0x480001D8u, 0x2C060000u, 0x40800018u, 0x3C60804Eu, 0x38000021u, 0x900D8FC0u, 0xC0231858u,
    0x480001BCu, 0x7CC3A671u, 0x40820050u, 0x48000014u, 0x5404AAFEu, 0x5400A814u, 0x7CC62378u, 0x3863FFEBu,
    0x2C060000u, 0x4182FFECu, 0x38E00000u, 0x4800000Cu, 0x54C6083Cu, 0x38E70001u, 0x54C402D7u, 0x4182FFF4u,
    0x20870020u, 0x38A7FFFFu, 0x7C042430u, 0x7C003830u, 0x7C651850u, 0x7CC62378u, 0x3883FC01u, 0x54C5033Eu,
    0x548407FFu, 0x64A50010u, 0x41820014u, 0x54040FFEu, 0x7C000214u, 0x7C842A14u, 0x7CA52214u, 0x54040FFEu,
    0x7C000214u, 0x7C842A14u, 0x39200000u, 0x7CA52214u, 0x39600000u, 0x39400000u, 0x39800000u, 0x3CC00020u,
    0x48000030u, 0x7C8B3214u, 0x7C042800u, 0x41810010u, 0x7D643214u, 0x7CA42850u, 0x7D8C3214u, 0x54040FFEu,
    0x7C000214u, 0x7C842A14u, 0x54C6F87Eu, 0x7CA52214u, 0x28060000u, 0x4082FFD0u, 0x3CC08000u, 0x4800006Cu,
    0x7C0B2800u, 0x7D675B78u, 0x7D093214u, 0x41800010u, 0x40820044u, 0x7C080040u, 0x4181003Cu, 0x55040000u,
    0x7D283214u, 0x3C848000u, 0x28040000u, 0x40820010u, 0x55240001u, 0x40820008u, 0x396B0001u, 0x7C004040u,
    0x7CA72850u, 0x40800008u, 0x38A5FFFFu, 0x7C080050u, 0x7D4A3214u, 0x54040FFEu, 0x7C000214u, 0x7C842A14u,
    0x54C6F87Eu, 0x7CA52214u, 0x28060000u, 0x4082FF94u, 0x7CA00379u, 0x41820030u, 0xC8028920u, 0x3C0A0001u,
    0x2800FFFFu, 0xD8010010u, 0xD8010010u, 0x40820010u, 0x39400000u, 0x398C0001u, 0x4800000Cu, 0x554007FEu,
    0x7D4A0214u, 0x558007FEu, 0x7D840E70u, 0x2C000001u, 0x5545F87Eu, 0x3C843FE0u, 0x40820008u, 0x64A58000u,
    0x3803FC01u, 0x90A10014u, 0x7C000E70u, 0x5400A016u, 0x7C840214u, 0x90810010u, 0xC8210010u, 0x38210020u,
    0x4E800020u,
};

static const u32 s_mk5b564[88] = {
    0x9421FFD0u, 0xBF410018u, 0x81430000u, 0x38600000u, 0xA1050012u, 0xA1250010u, 0x80840004u, 0x800A0018u,
    0x81650018u, 0xC0028634u, 0x7D0903A6u, 0x2C080000u, 0x40810028u, 0x7D4B1A2Eu, 0x38630002u, 0x1D4A0003u,
    0x554A103Au, 0x7D445214u, 0xD00A0000u, 0xD00A0004u, 0xD00A0008u, 0x4200FFE0u, 0x8162862Cu, 0x39400000u,
    0x80628630u, 0x91610008u, 0x9061000Cu, 0x3BA10008u, 0x480000D8u, 0x5543043Eu, 0x81850018u, 0x5463083Cu,
    0x39600000u, 0x7D8C1A2Eu, 0x1D8C0003u, 0x558C103Au, 0x7F646214u, 0x480000A4u, 0x556C043Eu, 0xC01B0000u,
    0x1F8C000Cu, 0x396B0001u, 0x558C103Au, 0x7C27642Eu, 0x3B9C0004u, 0x7F86E02Eu, 0x7F43E22Eu, 0x575C04DEu,
    0x575F0420u, 0x1F9C000Cu, 0x575E0462u, 0x7FFF7E70u, 0x7FDE7670u, 0x7F80E214u, 0x57FF103Au, 0xC09C0000u,
    0x57DE103Au, 0x7C5DFC2Eu, 0x575F04A4u, 0x7FFF6E70u, 0xC0BC0004u, 0xEC8400B2u, 0x7C7DF42Eu, 0x57FF103Au,
    0xC0DC0008u, 0x7C5DFC2Eu, 0xECA500F2u, 0xEC04007Au, 0xECC600B2u, 0xD01B0000u, 0x7C27642Eu, 0xC01B0004u,
    0xEC05007Au, 0xD01B0004u, 0x7C27642Eu, 0xC01B0008u, 0xEC06007Au, 0xD01B0008u, 0x556C043Eu, 0x7C0C4800u,
    0x4180FF58u, 0x394A0001u, 0x5543043Eu, 0x7C034000u, 0x4180FF24u, 0xBB410018u, 0x38210030u, 0x4E800020u,
};

static const u32 s_ndJudge[35] = {
    0x9421FFE0u, 0x7C0802A6u, 0x90010024u, 0x39610020u, 0x480E3FEDu, 0x7C9D2378u, 0x7CBE2B78u, 0x28030000u,
    0x4182000Cu, 0x83E30008u, 0x48000040u, 0x3BE00000u, 0x48000038u, 0x7FC4F378u, 0x7FACEB78u, 0x7D8903A6u,
    0x4E800421u, 0x28030000u, 0x41820008u, 0x48000028u, 0x7FE3FB78u, 0x281F0000u, 0x4182000Cu, 0x83FF0008u,
    0x48000008u, 0x3BE00000u, 0x28030000u, 0x4082FFC8u, 0x38600000u, 0x39610020u, 0x480E3FD1u, 0x80010024u,
    0x7C0803A6u, 0x38210020u, 0x4E800020u,
};

static int ndjudge_match(const u8 *code, u32 pc)
{
    u32 k;
    if ((pc & 0xFFF) + 35 * 4 > 0x1000) return 0;
    for (k = 0; k < 35; k++)
    {
        u32 w = cx_load_be32(code + 4 * k), e = s_ndJudge[k];
        if (k == 4 || k == 30) { w &= 0xFC000003u; e &= 0xFC000003u; }
        if (w != e) return 0;
    }
    return 1;
}

static const u32 s_fpcDwHandler[21] = {
    0x9421FFF0u, 0x7C0802A6u, 0x90010014u, 0x93E1000Cu, 0x93C10008u, 0x7C7E1B78u, 0x7C9F2378u, 0x48200EA5u,
    0x7FE3FB78u, 0x7FCCF378u, 0x7D8903A6u, 0x4E800421u, 0x7C7F1B78u, 0x48200EBDu, 0x7FE3FB78u, 0x83E1000Cu,
    0x83C10008u, 0x80010014u, 0x7C0803A6u, 0x38210010u, 0x4E800020u,
};

static int drawskip_match(const u8 *code, u32 pc)
{
    u32 k;
    if ((pc & 0xFFF) + 21 * 4 > 0x1000) return 0;
    for (k = 0; k < 21; k++)
    {
        u32 w = cx_load_be32(code + 4 * k), e = s_fpcDwHandler[k];
        if (k == 7 || k == 13) { w &= 0xFC000003u; e &= 0xFC000003u; }
        if (w != e) return 0;
    }
    return 1;
}

static int drawfn_match(const u8 *ram, u32 phys)
{
    u32 k, n = g_cxDrawFn[0];
    if (cx_load_be32(ram + phys) != g_cxDrawFn[1] || phys + 4 * n > CX_RAM_SIZE) return 0;
    for (k = 1; k < n; k++)
    {
        u32 w = cx_load_be32(ram + phys + 4 * k), e = g_cxDrawFn[1 + k];
        if ((e & 0xFC000003u) == 0x48000001u) { w &= 0xFC000003u; e &= 0xFC000003u; }
        else if ((e >> 26) >= 32 && ((e >> 16) & 31) == 13) { w >>= 16; e >>= 16; }
        if (w != e) return 0;
    }
    CX_INFO("[jit] the game's draw call at %08X", 0x80000000u + phys);
    return 1;
}

static int sqrt_match(const u8 *code)
{
    u32 k;
    for (k = 0; k < 137; k++)
    {
        u32 w = cx_load_be32(code + 4 * k), e = s_sqrt[k], op = e >> 26;
        if (w == e) continue;
        if ((op == 14 || op == 15 || op == 32 || op == 34 || op == 36 || op == 40 || op == 48 || op == 50 ||
             op == 52 || op == 54) && (w >> 16) == (e >> 16))
            continue;
        return 0;
    }
    return 1;
}

static const u32 s_gxLoadPosMtxImm[20] = {
    0x3CA0CC01u, 0x38000010u, 0x5484103Au, 0x98058000u, 0x6480000Bu, 0x90058000u, 0x38858000u, 0xE0A30000u,
    0xE0830008u, 0xE0630010u, 0xE0430018u, 0xE0230020u, 0xE0030028u, 0xF0A40000u, 0xF0840000u, 0xF0640000u,
    0xF0440000u, 0xF0240000u, 0xF0040000u, 0x4E800020u,
};

static const u32 s_yieldWii[15] = { 0x9421FFF0u, 0x7C0802A6u, 0x90010014u, 0x93E1000Cu, 0, 0x7C7F1B78u, 0x38600001u, 0,
                                    0x7FE3FB78u, 0, 0x80010014u, 0x83E1000Cu, 0x7C0803A6u, 0x38210010u, 0x4E800020u };

static int hle_yield_select_wii(const u8 *ram, u32 sp, s32 *bitsOff, s32 *lockOff, u32 *queues)
{
    u32 k, op, hi[32];
    memset(hi, 0, sizeof(hi));
    *lockOff = *bitsOff = 0x7FFFFFFF;
    *queues = 0;
    for (k = 0; k < 64; k++)
    {
        op = cx_load_be32(ram + sp + 4 * k);
        if ((op & 0xFC1F0000u) == 0x3C000000u) hi[(op >> 21) & 31] = (op << 16) | 1;
        else if ((op & 0xFC000000u) == 0x38000000u && ((op >> 16) & 31) && (hi[(op >> 16) & 31] & 1) && !*queues)
        {
            u32 a = (hi[(op >> 16) & 31] & ~0xFFFFu) + (u32)(s32)(s16)(op & 0xFFFF);
            if (a >= 0x80004000u && !(a & 7)) *queues = a;
        }
        if ((op & 0xFC1F0000u) == 0x800D0000u && *lockOff == 0x7FFFFFFF) *lockOff = (s32)(s16)(op & 0xFFFF);
        if ((op & 0xFC00FFFFu) == 0x7C000034u && ((op >> 21) & 31) == ((op >> 16) & 31) && k >= 2 && *bitsOff == 0x7FFFFFFF)
        {
            u32 r = (op >> 21) & 31, j2;
            for (j2 = k - 1; j2 + 3 >= k && j2 > 0; j2--)
            {
                u32 o2 = cx_load_be32(ram + sp + 4 * j2);
                if ((o2 & 0xFFFF0000u) == (0x800D0000u | r << 21)) { *bitsOff = (s32)(s16)(o2 & 0xFFFF); break; }
            }
        }
    }
    return *queues && *lockOff != 0x7FFFFFFF && *bitsOff != 0x7FFFFFFF;
}

static int hle_yield_match(const u8 *ram, u32 phys, u32 pc, s32 *bitsOff, s32 *lockOff, u32 *queues)
{
    static const u32 w[15] = { 0x7C0802A6u, 0x90010004u, 0x9421FFF0u, 0x93E1000Cu, 0, 0x3BE30000u, 0x38600001u, 0,
                               0x7FE3FB78u, 0, 0x80010014u, 0x83E1000Cu, 0x38210010u, 0x7C0803A6u, 0x4E800020u };
    const u8 *code = ram + phys;
    u32 k, sel, sp, op;
    s32 off;
    int wii = 1;
    if ((pc & 0xFFF) + 15 * 4 > 0x1000 || phys + 60 > CX_RAM_SIZE) return 0;
    for (k = 0; k < 15 && wii; k++)
    {
        op = cx_load_be32(code + 4 * k);
        if (s_yieldWii[k] ? op != s_yieldWii[k] : (op & 0xFC000003u) != 0x48000001u) wii = 0;
    }
    if (wii)
    {
        op = cx_load_be32(code + 28);
        off = (s32)(op & 0x03FFFFFCu);
        if (off & 0x02000000) off -= 0x04000000;
        sel = pc + 28 + (u32)off;
        sp = sel & 0x01FFFFFFu;
        if ((sel & 0xFE000000u) != 0x80000000u || sp + 64 * 4 > CX_RAM_SIZE) return 0;
        return hle_yield_select_wii(ram, sp, bitsOff, lockOff, queues);
    }
    for (k = 0; k < 15; k++)
    {
        op = cx_load_be32(code + 4 * k);
        if (w[k] ? op != w[k] : (op & 0xFC000003u) != 0x48000001u) return 0;
    }
    op = cx_load_be32(code + 28);
    off = (s32)(op & 0x03FFFFFCu);
    if (off & 0x02000000) off -= 0x04000000;
    sel = pc + 28 + (u32)off;
    sp = (sel & 0x01FFFFFFu);
    if ((sel & 0xFE000000u) != 0x80000000u || sp + 64 * 4 > CX_RAM_SIZE) return 0;
    *lockOff = *bitsOff = 0x7FFFFFFF;
    *queues = 0;
    for (k = 0; k < 64; k++)
    {
        op = cx_load_be32(ram + sp + 4 * k);
        if ((op & 0xFFFF0000u) == 0x3C800000u && !*queues) *queues = op << 16;
        else if ((op & 0xFFFF0000u) == 0x3BE40000u && (*queues & 0xFFFF) == 0 && *queues)
            *queues = (*queues + (u32)(s32)(s16)(op & 0xFFFF)) | 1;
        if ((op & 0xFC1F0000u) == 0x800D0000u && *lockOff == 0x7FFFFFFF) *lockOff = (s32)(s16)(op & 0xFFFF);
        if (op == 0x7C840034u && k >= 2)
        {
            u32 j2;
            for (j2 = k - 1; j2 + 3 >= k && j2 > 0; j2--)
            {
                u32 o2 = cx_load_be32(ram + sp + 4 * j2);
                if ((o2 & 0xFFFF0000u) == 0x808D0000u) { *bitsOff = (s32)(s16)(o2 & 0xFFFF); break; }
            }
            break;
        }
    }
    if (!(*queues & 1)) return 0;
    *queues &= ~1u;
    return *lockOff != 0x7FFFFFFF && *bitsOff != 0x7FFFFFFF;
}

static int hle_words_match(const u8 *code, u32 pc, const u32 *w, u32 n)
{
    u32 k;
    if ((pc & 0xFFF) + n * 4 > 0x1000) return 0;
    for (k = 0; k < n; k++)
        if (cx_load_be32(code + 4 * k) != w[k]) return 0;
    return 1;
}

static void hle_fmuls(CxPpcCode *c, u32 d, u32 a, u32 cc) { fp_a(c, 59, d, a, 0, cc, 25); }
static void hle_fmadds(CxPpcCode *c, u32 d, u32 a, u32 cc, u32 b) { fp_a(c, 59, d, a, b, cc, 29); }

#define HLE_PS(fr, half, h) ppc_stfd(c, (h), (s32)((half) ? offsetof(CxGekko, ps1) : offsetof(CxGekko, ps0)) + 8 * (fr), JR_CPU)

static void emit_hle_concat(Gen *g, u32 table, u32 insns)
{
    CxPpcCode *c = &g->c;
    u32 fb[8], nf = 0, k, i, j, h[3];
    static const u32 guest[3] = { 3, 4, 5 };
    RegState saved;
    for (k = 0; k < 3; k++) h[k] = src_reg(g, guest[k]);
    nf += fp_and_gqr0(c, fb);
    ppc_lwz(c, 6, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_HID2), JR_CPU);
    ppc_li32u(c, 7, CX_HID2_LSQE | CX_HID2_PSE);
    ppc_and(c, 6, 6, 7);
    ppc_cmplw(c, 0, 6, 7);
    fb[nf++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_li32u(c, 7, CX_RAM_ALLOC - 48);
    for (k = 0; k < 3; k++)
    {
        ppc_rlwinm(c, 8 + k, h[k], 0, 2, 31);
        ppc_cmplw(c, 0, 8 + k, 7);
        fb[nf++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    }
    for (k = 0; k < 3; k++) ram_add(c, 8 + k, 8 + k);
    ppc_li32u(c, 11, table & 0x3FFFFFFFu);
    ram_add(c, 11, 11);
    for (k = 0; k < 12; k++) ppc_lfs(c, k, (s32)(4 * k), 9);
    ppc_lfs(c, 12, 0, 11);
    ppc_lfs(c, 13, 4, 11);
    for (i = 0; i < 3; i++)
    {
        for (k = 0; k < 4; k++) ppc_lfs(c, 14 + k, (s32)(16 * i + 4 * k), 8);
        for (j = 0; j < 4; j++) hle_fmuls(c, 18 + j, j, 14);
        for (j = 0; j < 4; j++) hle_fmadds(c, 18 + j, 4 + j, 15, 18 + j);
        for (j = 0; j < 4; j++) hle_fmadds(c, 18 + j, 8 + j, 16, 18 + j);
        for (j = 2; j < 4; j++) hle_fmadds(c, 18 + j, 12 + (j - 2), 17, 18 + j);
        for (j = 0; j < 4; j++) ppc_stfs(c, 18 + j, (s32)(16 * i + 4 * j), 10);
        if (i == 0)
        {
            HLE_PS(12, 0, 18); HLE_PS(12, 1, 19); HLE_PS(13, 0, 20); HLE_PS(13, 1, 21);
            HLE_PS(1, 0, 16); HLE_PS(1, 1, 17);
        }
        else if (i == 1)
        {
            HLE_PS(14, 1, 19); HLE_PS(15, 1, 21);
            HLE_PS(3, 0, 16); HLE_PS(3, 1, 17);
        }
        else
        {
            HLE_PS(2, 0, 18); HLE_PS(2, 1, 19); HLE_PS(0, 0, 20); HLE_PS(0, 1, 21);
            HLE_PS(4, 0, 14); HLE_PS(4, 1, 15); HLE_PS(5, 0, 16); HLE_PS(5, 1, 17);
        }
    }
    for (k = 0; k < 12; k++) HLE_PS(6 + k / 2, k & 1, k);
    HLE_PS(31, 1, 13);
    card_mark(g, h[2], 0);
    card_mark(g, h[2], 44);
    if (g->j->linkProf)
    {
        ppc_ld(c, 11, (s32)JOFF(hleRuns), JR_JIT);
        ppc_addi(c, 11, 11, 1);
        ppc_std(c, 11, (s32)JOFF(hleRuns), JR_JIT);
    }
    saved = g->rs;
    {
        u32 r6 = dst_reg(g, 6), lr;
        ppc_li32u(c, r6, table);
        rc_dirty(g, r6);
        lr = src_reg(g, G_LR);
        ppc_rlwinm(c, 3, lr, 0, 0, 29);
        g->pending = insns;
        exit_to_reg_ret(g, 3, 1);
        g->pending = 0;
    }
    g->rs = saved;
    g->j->stats.hleCalls++;
    for (k = 0; k < nf; k++) ppc_patch_here(c, fb[k]);
}

static const u32 s_m44[37] = {
    0x9421FFE8u, 0xBFA1000Cu, 0x3BC40010u, 0x3BE50004u, 0x39840020u, 0x38C50008u, 0x38E40030u, 0x3905000Cu,
    0x39200000u, 0x3BA00004u, 0x55202036u, 0x7FA903A6u, 0x39490001u, 0x7D601A14u, 0x39200000u, 0x7DA9F42Eu,
    0x7C1F042Eu, 0x7D69242Eu, 0x7D45042Eu, 0xEDAD0032u, 0x7D89642Eu, 0x7D26042Eu, 0xED6B6ABAu, 0x7C093C2Eu,
    0x7DA8042Eu, 0xED8C5A7Au, 0x39290004u, 0xEC00637Au, 0xD00B0000u, 0x396B0004u, 0x4200FFC4u, 0x7D495378u,
    0x2C090003u, 0x4081FFA0u, 0xBBA1000Cu, 0x38210018u, 0x4E800020u,
};

const u32 *cx_jit_hle_m44_words(void) { return s_m44; }

static void emit_hle_m44(Gen *g)
{
    CxPpcCode *c = &g->c;
    u32 fb[8], nf = 0, k, i, j, h[3];
    static const u32 guest[3] = { 4, 5, 3 };
    RegState saved;
    for (k = 0; k < 3; k++) h[k] = src_reg(g, guest[k]);
    fb[nf++] = fp_is_off(c, 6);
    ppc_li32u(c, 7, CX_RAM_ALLOC - 64);
    for (k = 0; k < 3; k++)
    {
        ppc_rlwinm(c, 8 + k, h[k], 0, 2, 31);
        ppc_cmplw(c, 0, 8 + k, 7);
        fb[nf++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    }
    for (k = 0; k < 2; k++)
    {
        ppc_subf(c, 6, 8 + k, 10);
        ppc_addi(c, 6, 6, 63);
        ppc_cmplwi(c, 0, 6, 126);
        fb[nf++] = ppc_bc_fwd(c, 4, 0, PPC_GT);
    }
    for (k = 0; k < 3; k++) ram_add(c, 8 + k, 8 + k);
    for (k = 0; k < 16; k++) ppc_lfs(c, k, (s32)(4 * k), 8);
    for (i = 0; i < 4; i++)
    {
        for (k = 0; k < 4; k++) ppc_lfs(c, 16 + k, (s32)(16 * i + 4 * k), 9);
        for (j = 0; j < 4; j++) hle_fmuls(c, 20 + j, 4 + j, 17);
        for (j = 0; j < 4; j++) hle_fmadds(c, 20 + j, j, 16, 20 + j);
        if (i == 3) HLE_PS(11, 0, 23), HLE_PS(11, 1, 23);
        for (j = 0; j < 4; j++) hle_fmadds(c, 20 + j, 8 + j, 18, 20 + j);
        if (i == 3) HLE_PS(12, 0, 23), HLE_PS(12, 1, 23);
        for (j = 0; j < 4; j++) hle_fmadds(c, 20 + j, 12 + j, 19, 20 + j);
        for (j = 0; j < 4; j++) ppc_stfs(c, 20 + j, (s32)(16 * i + 4 * j), 10);
    }
    HLE_PS(0, 0, 23); HLE_PS(0, 1, 23);
    HLE_PS(9, 0, 18); HLE_PS(9, 1, 18);
    HLE_PS(10, 0, 16); HLE_PS(10, 1, 16);
    HLE_PS(13, 0, 19); HLE_PS(13, 1, 19);
    card_mark(g, h[2], 0);
    card_mark(g, h[2], 60);
    if (g->j->linkProf)
    {
        ppc_ld(c, 11, (s32)JOFF(hleRuns), JR_JIT);
        ppc_addi(c, 11, 11, 1);
        ppc_std(c, 11, (s32)JOFF(hleRuns), JR_JIT);
    }
    saved = g->rs;
    {
        u32 lr = src_reg(g, G_LR);
        ppc_rlwinm(c, 3, lr, 0, 0, 29);
        g->pending = 304;
        exit_to_reg_ret(g, 3, 1);
        g->pending = 0;
    }
    g->rs = saved;
    g->j->stats.hleCalls++;
    for (k = 0; k < nf; k++) ppc_patch_here(c, fb[k]);
}

static const u32 s_gxLoadTexMtxImm[45] = {
    0x28040040u, 0x41800014u, 0x3804FFC0u, 0x5404103Au, 0x38E40500u, 0x48000008u, 0x5487103Au, 0x2C050001u,
    0x4082000Cu, 0x38800008u, 0x48000008u, 0x3880000Cu, 0x3804FFFFu, 0x5406801Eu, 0x38000010u, 0x3C80CC01u,
    0x98048000u, 0x7CE03378u, 0x2C050000u, 0x90048000u, 0x4082003Cu, 0x38848000u, 0xE0A30000u, 0xE0830008u,
    0xE0630010u, 0xE0430018u, 0xE0230020u, 0xE0030028u, 0xF0A40000u, 0xF0840000u, 0xF0640000u, 0xF0440000u,
    0xF0240000u, 0xF0040000u, 0x4E800020u, 0x38848000u, 0xE0630000u, 0xE0430008u, 0xE0230010u, 0xE0030018u,
    0xF0640000u, 0xF0440000u, 0xF0240000u, 0xF0040000u, 0x4E800020u,
};

static void emit_hle_loadmtx(Gen *g, u32 insns, int tex)
{
    CxPpcCode *c = &g->c;
    const s32 len = (s32)JOFF(gatherLen);
    u32 fb[8], nf = 0, k, m, id, ty = 0;
    RegState saved;
    m = src_reg(g, 3);
    id = src_reg(g, 4);
    if (tex) ty = src_reg(g, 5);
    nf += fp_and_gqr0(c, fb);
    ppc_lwz(c, 6, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_HID2), JR_CPU);
    ppc_li32u(c, 7, CX_HID2_LSQE | CX_HID2_PSE);
    ppc_and(c, 6, 6, 7);
    ppc_cmplw(c, 0, 6, 7);
    fb[nf++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    if (tex)
    {
        ppc_cmplwi(c, 0, ty, 1);
        fb[nf++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    }
    ppc_rlwinm(c, 8, m, 0, 2, 31);
    ppc_li32u(c, 7, CX_RAM_ALLOC - 48);
    ppc_cmplw(c, 0, 8, 7);
    fb[nf++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    ram_add(c, 8, 8);
    ppc_lwz(c, 9, len, JR_JIT);
#if defined(CX_JIT_ABI_ELFV1)
    ppc_li64(c, 11, (u64)(uintptr_t)&g->j->sys->gpu.gatherCount);
#else
    ppc_li32u(c, 11, (u32)(uintptr_t)&g->j->sys->gpu.gatherCount);
#endif
    ppc_lwz(c, 11, 0, 11);
    ppc_add(c, 11, 11, 9);
    ppc_addi(c, 11, 11, 53);
    ppc_lwz(c, 6, (s32)JOFF(gatherLimit), JR_JIT);
    ppc_cmplw(c, 0, 11, 6);
    fb[nf++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    load_ptr(c, 12, (s32)JOFF(gatherPtr), JR_JIT);
    ppc_add(c, 12, 12, 9);
    ppc_li(c, 0, 0x10);
    ppc_stb(c, 0, 0, 12);
    if (!tex)
    {
        ppc_rlwinm(c, 0, id, 2, 0, 29);
        ppc_oris(c, 0, 0, 0x000B);
    }
    else
    {
        u32 lo, done;
        ppc_cmplwi(c, 0, id, 0x40);
        lo = ppc_bc_fwd(c, 12, 0, PPC_LT);
        ppc_addi(c, 7, id, -0x40);
        ppc_rlwinm(c, 7, 7, 2, 0, 29);
        ppc_addi(c, 7, 7, 0x500);
        done = ppc_b_fwd(c);
        ppc_patch_here(c, lo);
        ppc_rlwinm(c, 7, id, 2, 0, 29);
        ppc_patch_here(c, done);
        ppc_rlwinm(c, 6, ty, 2, 0, 29);
        ppc_subfic(c, 6, 6, 11);
        ppc_rlwinm(c, 6, 6, 16, 0, 15);
        ppc_or(c, 0, 7, 6);
    }
    ppc_stw(c, 0, 1, 12);
    for (k = 0; k < 12; k++)
    {
        ppc_lwz(c, 10, (s32)(4 * k), 8);
        ppc_stw(c, 10, (s32)(5 + 4 * k), 12);
    }
    if (tex)
    {
        ppc_rlwinm(c, 11, ty, 4, 0, 27);
        ppc_subf(c, 9, 11, 9);
    }
    ppc_addi(c, 9, 9, 53);
    ppc_stw(c, 9, len, JR_JIT);
    if (g->j->linkProf)
    {
        ppc_ld(c, 11, (s32)JOFF(hleRuns), JR_JIT);
        ppc_addi(c, 11, 11, 1);
        ppc_std(c, 11, (s32)JOFF(hleRuns), JR_JIT);
    }
    saved = g->rs;
    {
        u32 r, lr;
        r = dst_reg(g, 0);
        ppc_mr(c, r, 0);
        rc_dirty(g, r);
        if (tex)
        {
            r = dst_reg(g, 6);
            ppc_mr(c, r, 6);
            rc_dirty(g, r);
            r = dst_reg(g, 7);
            ppc_mr(c, r, 7);
            rc_dirty(g, r);
        }
        r = dst_reg(g, 4);
        ppc_li32u(c, r, 0xCC008000u);
        rc_dirty(g, r);
        if (!tex)
        {
            r = dst_reg(g, 5);
            ppc_li32u(c, r, 0xCC010000u);
            rc_dirty(g, r);
        }
        lr = src_reg(g, G_LR);
        ppc_rlwinm(c, 3, lr, 0, 0, 29);
        g->pending = insns;
        exit_to_reg_ret(g, 3, 1);
        g->pending = 0;
    }
    g->rs = saved;
    g->j->stats.hleCalls++;
    for (k = 0; k < nf; k++) ppc_patch_here(c, fb[k]);
}

enum { HLE_SPLIT_POS = 0, HLE_SPLIT_NRM = 1, HLE_SPLIT_TEX = 2 };
static const u32 s_splitPos[15] = {
    0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x38C00010u, 0x3CA0CC01u, 0x5480103Au, 0x98C58000u, 0x6400000Bu,
    0x90058000u, 0x38858000u, 0x48000001u, 0x8001000Cu, 0x38210008u, 0x7C0803A6u, 0x4E800020u,
};
static const u32 s_splitNrm[16] = {
    0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x1C840003u, 0x38040400u, 0x3CA0CC01u, 0x38C00010u, 0x98C58000u,
    0x64000008u, 0x38858000u, 0x90058000u, 0x48000001u, 0x8001000Cu, 0x38210008u, 0x7C0803A6u, 0x4E800020u,
};
static const u32 s_splitTex[33] = {
    0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x28040040u, 0x41800014u, 0x3804FFC0u, 0x5404103Au, 0x38E40500u,
    0x48000008u, 0x5487103Au, 0x2C050001u, 0x4082000Cu, 0x38800008u, 0x48000008u, 0x3880000Cu, 0x3804FFFFu,
    0x5400801Eu, 0x38C00010u, 0x3C80CC01u, 0x98C48000u, 0x7CE00378u, 0x2C050000u, 0x90048000u, 0x40820010u,
    0x38848000u, 0x48000001u, 0x4800000Cu, 0x38848000u, 0x48000001u, 0x8001000Cu, 0x38210008u, 0x7C0803A6u,
    0x4E800020u,
};
static const u32 s_split12[13] = {
    0xE0030000u, 0xE0230008u, 0xE0430010u, 0xE0630018u, 0xE0830020u, 0xE0A30028u, 0xF0040000u, 0xF0240000u,
    0xF0440000u, 0xF0640000u, 0xF0840000u, 0xF0A40000u, 0x4E800020u,
};
static const u32 s_split9[13] = {
    0xE0030000u, 0xC0230008u, 0xE0430010u, 0xC0630018u, 0xE0830020u, 0xC0A30028u, 0xF0040000u, 0xD0240000u,
    0xF0440000u, 0xD0640000u, 0xF0840000u, 0xD0A40000u, 0x4E800020u,
};
static const u32 s_split8[9] = {
    0xE0030000u, 0xE0230008u, 0xE0430010u, 0xE0630018u, 0xF0040000u, 0xF0240000u, 0xF0440000u, 0xF0640000u,
    0x4E800020u,
};

static int split_words(const u8 *ram, u32 phys, u32 pc, const u32 *w, u32 n, const u32 *const *helpers, const u32 *hn)
{
    u32 k, nb = 0;
    if ((pc & 0xFFF) + n * 4 > 0x1000 || phys + n * 4 > CX_RAM_SIZE) return 0;
    for (k = 0; k < n; k++)
    {
        u32 op = cx_load_be32(ram + phys + 4 * k);
        if (w[k] == 0x48000001u)
        {
            s32 disp = (((s32)(op << 6)) >> 6) & ~3;
            u32 t = phys + 4 * k + (u32)disp, i;
            if ((op & 0xFC000003u) != 0x48000001u || t + hn[nb] * 4 > CX_RAM_SIZE) return 0;
            for (i = 0; i < hn[nb]; i++)
                if (cx_load_be32(ram + t + 4 * i) != helpers[nb][i]) return 0;
            nb++;
        }
        else if (op != w[k]) return 0;
    }
    return 1;
}

static int hle_split_match(const u8 *ram, u32 phys, u32 pc)
{
    static const u32 *const hp[1] = { s_split12 };
    static const u32 *const h9[1] = { s_split9 };
    static const u32 *const ht[2] = { s_split12, s_split8 };
    static const u32 np[1] = { 13 }, n9[1] = { 13 }, nt[2] = { 13, 9 };
    if (cx_load_be32(ram + phys) != 0x7C0802A6u) return -1;
    if (split_words(ram, phys, pc, s_splitPos, 15, hp, np)) return HLE_SPLIT_POS;
    if (split_words(ram, phys, pc, s_splitNrm, 16, h9, n9)) return HLE_SPLIT_NRM;
    if (split_words(ram, phys, pc, s_splitTex, 33, ht, nt)) return HLE_SPLIT_TEX;
    return -1;
}

static void emit_hle_split(Gen *g, u32 insns, int kind)
{
    CxPpcCode *c = &g->c;
    const s32 len = (s32)JOFF(gatherLen);
    u32 fb[8], nf = 0, k, m, id, ty = 0, done8 = 0;
    RegState saved;
    m = src_reg(g, 3);
    id = src_reg(g, 4);
    if (kind == HLE_SPLIT_TEX) ty = src_reg(g, 5);
    nf += fp_and_gqr0(c, fb);
    ppc_lwz(c, 6, (s32)(offsetof(CxGekko, spr) + 4 * CX_SPR_HID2), JR_CPU);
    ppc_li32u(c, 7, CX_HID2_LSQE | CX_HID2_PSE);
    ppc_and(c, 6, 6, 7);
    ppc_cmplw(c, 0, 6, 7);
    fb[nf++] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    if (kind == HLE_SPLIT_TEX)
    {
        ppc_cmplwi(c, 0, ty, 1);
        fb[nf++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    }
    ppc_rlwinm(c, 8, m, 0, 2, 31);
    ppc_li32u(c, 7, CX_RAM_ALLOC - 48);
    ppc_cmplw(c, 0, 8, 7);
    fb[nf++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    ram_add(c, 8, 8);
    ppc_lwz(c, 9, len, JR_JIT);
#if defined(CX_JIT_ABI_ELFV1)
    ppc_li64(c, 11, (u64)(uintptr_t)&g->j->sys->gpu.gatherCount);
#else
    ppc_li32u(c, 11, (u32)(uintptr_t)&g->j->sys->gpu.gatherCount);
#endif
    ppc_lwz(c, 11, 0, 11);
    ppc_add(c, 11, 11, 9);
    ppc_addi(c, 11, 11, 53);
    ppc_lwz(c, 6, (s32)JOFF(gatherLimit), JR_JIT);
    ppc_cmplw(c, 0, 11, 6);
    fb[nf++] = ppc_bc_fwd(c, 12, 0, PPC_GT);
    g->fifoLive = 0;
    load_ptr(c, 12, (s32)JOFF(gatherPtr), JR_JIT);
    ppc_add(c, 12, 12, 9);
    ppc_li(c, 0, 0x10);
    ppc_stb(c, 0, 0, 12);
    if (kind == HLE_SPLIT_POS)
    {
        ppc_rlwinm(c, 0, id, 2, 0, 29);
        ppc_oris(c, 0, 0, 0x000B);
    }
    else if (kind == HLE_SPLIT_NRM)
    {
        ppc_mulli(c, 6, id, 3);
        ppc_addi(c, 0, 6, 0x400);
        ppc_oris(c, 0, 0, 0x0008);
    }
    else
    {
        u32 lo, done;
        ppc_cmplwi(c, 0, id, 0x40);
        lo = ppc_bc_fwd(c, 12, 0, PPC_LT);
        ppc_addi(c, 7, id, -0x40);
        ppc_rlwinm(c, 7, 7, 2, 0, 29);
        ppc_addi(c, 7, 7, 0x500);
        done = ppc_b_fwd(c);
        ppc_patch_here(c, lo);
        ppc_rlwinm(c, 7, id, 2, 0, 29);
        ppc_patch_here(c, done);
        ppc_rlwinm(c, 6, ty, 2, 0, 29);
        ppc_subfic(c, 6, 6, 11);
        ppc_rlwinm(c, 6, 6, 16, 0, 15);
        ppc_or(c, 0, 7, 6);
    }
    ppc_stw(c, 0, 1, 12);
    if (kind == HLE_SPLIT_NRM)
    {
        static const u8 src[9] = { 0, 1, 2, 4, 5, 6, 8, 9, 10 };
        for (k = 0; k < 9; k++)
        {
            ppc_lwz(c, 10, (s32)(4 * src[k]), 8);
            ppc_stw(c, 10, (s32)(5 + 4 * k), 12);
        }
    }
    else
        for (k = 0; k < 12; k++)
        {
            ppc_lwz(c, 10, (s32)(4 * k), 8);
            ppc_stw(c, 10, (s32)(5 + 4 * k), 12);
        }
    if (kind == HLE_SPLIT_TEX)
    {
        ppc_rlwinm(c, 11, ty, 4, 0, 27);
        ppc_subf(c, 9, 11, 9);
    }
    ppc_addi(c, 9, 9, kind == HLE_SPLIT_NRM ? 41 : 53);
    ppc_stw(c, 9, len, JR_JIT);
    if (kind == HLE_SPLIT_TEX)
    {
        ppc_cmplwi(c, 0, ty, 1);
        done8 = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    }
    for (k = 0; k < 6; k++)
    {
        if (kind == HLE_SPLIT_NRM && (k & 1))
        {
            ppc_lfs(c, 0, (s32)(4 * (2 * k)), 8);
            HLE_PS(k, 0, 0);
            HLE_PS(k, 1, 0);
        }
        else
        {
            u32 o = kind == HLE_SPLIT_NRM ? 4 * (2 * k) : 8 * k;
            ppc_lfs(c, 0, (s32)o, 8);
            HLE_PS(k, 0, 0);
            ppc_lfs(c, 0, (s32)(o + 4), 8);
            HLE_PS(k, 1, 0);
        }
    }
    if (kind == HLE_SPLIT_TEX)
    {
        u32 end = ppc_b_fwd(c);
        ppc_patch_here(c, done8);
        for (k = 0; k < 4; k++)
        {
            ppc_lfs(c, 0, (s32)(8 * k), 8);
            HLE_PS(k, 0, 0);
            ppc_lfs(c, 0, (s32)(8 * k + 4), 8);
            HLE_PS(k, 1, 0);
        }
        ppc_patch_here(c, end);
    }
    if (g->j->linkProf)
    {
        ppc_ld(c, 11, (s32)JOFF(hleRuns), JR_JIT);
        ppc_addi(c, 11, 11, 1);
        ppc_std(c, 11, (s32)JOFF(hleRuns), JR_JIT);
    }
    saved = g->rs;
    {
        u32 r, lr = src_reg(g, G_LR);
        r = dst_reg(g, 0);
        ppc_mr(c, r, lr);
        rc_dirty(g, r);
        r = dst_reg(g, 6);
        ppc_li(c, r, 0x10);
        rc_dirty(g, r);
        if (kind == HLE_SPLIT_TEX)
        {
            r = dst_reg(g, 7);
            ppc_mr(c, r, 7);
            rc_dirty(g, r);
        }
        else
        {
            r = dst_reg(g, 5);
            ppc_li32u(c, r, 0xCC010000u);
            rc_dirty(g, r);
        }
        r = dst_reg(g, 4);
        ppc_li32u(c, r, 0xCC008000u);
        rc_dirty(g, r);
        lr = src_reg(g, G_LR);
        ppc_rlwinm(c, 3, lr, 0, 0, 29);
        g->pending = insns;
        exit_to_reg_ret(g, 3, 1);
        g->pending = 0;
    }
    g->rs = saved;
    g->j->stats.hleCalls++;
    for (k = 0; k < nf; k++) ppc_patch_here(c, fb[k]);
}

static u32 idle_loop_len(const u8 *ram, u32 phys, u32 pc, int calls, u32 *getter)
{
    u32 n;
    for (n = 2; n <= 8 && (pc & 0xFFF) + n * 4 <= 0x1000; n++)
        if (is_idle_loop_at(ram, phys, pc, n, calls, getter)) return n;
    return 0;
}

u32 cx_jit_idle_probe(const u8 *ram, u32 pc, int calls, u32 *getter)
{
    return idle_loop_len(ram, pc & 0x01FFFFFFu, pc, calls, getter);
}

#if CX_JIT_WIDE
/* Would a block that begins here be special: a waiting loop, one over the cache, or something C does? For the second stage where there is no block yet.
   As in compile_pass(), without what only the Xbox or a test switches on */
int cx_jit_special_at(const CxJit *j, u32 pc)
{
    const u8 *ram = j->sys->bus.ram;
    const u32 phys = pc & 0x3FFFFFFFu;
    const CxWaitLoop *w;
    u32 x, k;
    s32 y, z;
    if (pc >> 28 != 8 || (pc & 3) || phys >= CX_RAM_SIZE) return 0;
    if (!j->noIdle && idle_loop_len(ram, phys, pc, j->idleCalls, &x)) return 1;
    if (j->cacheLoops && is_cache_loop(ram + phys, pc, &x, &y)) return 1;
    if (j->hle && (j->hleMask & CX_JIT_HLE_REVERB) && cx_axfx_match(ram + phys, CX_RAM_SIZE - phys)) return 1;
    if (j->hle && (j->hleMask & CX_JIT_HLE_THP) && g_cxThpOn && ((phys + 640 <= CX_RAM_SIZE && cx_thp_match(ram + phys, 640)) || (phys + 64 <= CX_RAM_SIZE && cx_thp_old_match(ram + phys, 64)))) return 1;
    if ((g_cxYieldIdle || j->yieldAuto) && hle_yield_match(ram, phys, pc, &y, &z, &x)) return 1;
    for (w = j->checkStores != 1 && phys + 16 <= CX_RAM_SIZE ? g_cxWaitLoops : NULL; w && w->pc; w++)
    {
        if (w->pc != pc) continue;
        for (k = 0; k < 4 && cx_load_be32(ram + phys + 4 * k) == w->words[k]; k++) {}
        if (k == 4) return 1;
    }
    return 0;
}
#endif

static int ca_use(u32 op)
{
    u32 pri = op >> 26, xo = (op >> 1) & 0x3FF;
    if (pri == 16 || pri == 18 || pri == 19 || pri == 17) return 4;
    if (pri == 8 || pri == 12 || pri == 13) return 2;
    if (pri != 31) return 0;
    switch (xo & 0x1FF)
    {
    case 10: case 8: return 2;
    case 138: case 136: case 202: case 234: case 200: case 232: return 1;
    }
    switch (xo)
    {
    case 824: case 792: return 2;
    case 512: return 1;
    case 339: case 467:
        if ((((op >> 16) & 31) | (((op >> 11) & 31) << 5)) == 1) return xo == 339 ? 1 : 2;
        return 0;
    }
    return 0;
}

static void ca_liveness(Gen *g, const u32 *code, u32 n)
{
    u32 k, i;
    memset(g->caDead, 0, sizeof(g->caDead));
    g->caNeed = 0;
    for (k = 0; k < n; k++)
    {
        u32 op = code[k], xo = (op >> 1) & 0x3FF;
        if ((op >> 26) != 31 || (xo != 824 && xo != 792)) continue;
        for (i = k + 1; i < n; i++)
        {
            int u = ca_use(code[i]);
            if (u == 1 || u == 4) break;
            if (u == 2)
            {
                g->caDead[k] = 1;
                if (i > g->caNeed) g->caNeed = i;
                break;
            }
        }
    }
}

static_assert((CX_JIT_WIDE || JOFF(gatherBuf) + CX_JIT_GATHER_MAX < 32768) && JOFF(gatherLen) < 32768 &&
                  JOFF(gatherLimit) < 32768 && JOFF(gatherFull) < 32768,
              "CxJit gather fields out of reach");

#if CX_JIT_WIDE
static const u32 s_atLink[1] = { 0 };
#endif
/* A store that may go to the FIFO, resume: where the code goes on, NULL in a routine: then it is behind the description that follows the call,
   s_atLink: right behind the call */
static u32 emit_gather_inline(CxPpcCode *c, const CxJit *j, const Slow *s, const u32 *resume)
{
    const s32 len = (s32)JOFF(gatherLen);
    u32 notGather, toSlow;
    s32 off;
    ppc_addis(c, 11, 3, 0x3400);
    ppc_addi(c, 11, 11, -0x8000);
    ppc_cmplwi(c, 0, 11, 0x400);
    notGather = ppc_bc_fwd(c, 4, 0, PPC_LT);
    ppc_lwz(c, 9, len, JR_JIT);
    load_ptr(c, 12, (s32)JOFF(gatherPtr), JR_JIT);
    if (s->ioFp)
    {
        u32 kind = s->ioFp - 1, mis, join;
        const s32 o = (s32)JOFF(fpScratch);
        ppc_add(c, 11, 12, 9);
        ppc_rlwinm(c, 11, 11, 0, kind == FPM_STFD ? 29 : 30, 31);
        ppc_cmplwi(c, 0, 11, 0);
        mis = ppc_bc_fwd(c, 4, 0, PPC_EQ);
        if (kind == FPM_STFD) ppc_stfdx(c, s->ioF0, 12, 9);
        else if (kind == FPM_STFIW) ppc_stfiwx(c, s->ioF0, 12, 9);
        else
        {
            ppc_stfsx(c, s->ioF0, 12, 9);
            if (s->ioF1)
            {
                ppc_addi(c, 11, 9, 4);
                ppc_stfsx(c, s->ioF1, 12, 11);
            }
        }
        join = ppc_b_fwd(c);
        ppc_patch_here(c, mis);
        if (kind == FPM_STFD) ppc_stfd(c, s->ioF0, o, JR_JIT);
        else if (kind == FPM_STFIW)
        {
            ppc_addi(c, 6, JR_JIT, o);
            ppc_stfiwx(c, s->ioF0, 0, 6);
        }
        else
        {
            ppc_stfs(c, s->ioF0, o, JR_JIT);
            if (s->ioF1) ppc_stfs(c, s->ioF1, o + 4, JR_JIT);
        }
        ppc_lwz(c, 11, o, JR_JIT);
        ppc_stwx(c, 11, 12, 9);
        if (s->ioSize == 8)
        {
            ppc_lwz(c, 11, o + 4, JR_JIT);
            ppc_addi(c, 6, 9, 4);
            ppc_stwx(c, 11, 12, 6);
        }
        ppc_patch_here(c, join);
    }
    else if (s->ioSize == 1) ppc_stbx(c, s->ioHi, 12, 9);
    else if (s->ioSize == 2) ppc_sthx(c, s->ioHi, 12, 9);
    else
    {
        ppc_stwx(c, s->ioHi, 12, 9);
        if (s->ioSize == 8)
        {
            ppc_addi(c, 11, 9, 4);
            ppc_stwx(c, s->ioLo, 12, 11);
        }
    }
    ppc_addi(c, 9, 9, (s32)s->ioSize);
    ppc_stw(c, 9, len, JR_JIT);
#if defined(CX_JIT_ABI_ELFV1)
    ppc_li64(c, 11, (u64)(uintptr_t)&j->sys->gpu.gatherCount);
#else
    ppc_li32u(c, 11, (u32)(uintptr_t)&j->sys->gpu.gatherCount);
#endif
    ppc_lwz(c, 11, 0, 11);
    ppc_add(c, 11, 11, 9);
    ppc_lwz(c, 6, (s32)JOFF(gatherLimit), JR_JIT);
    ppc_cmplw(c, 0, 11, 6);
    {
        u32 full = ppc_bc_fwd(c, 4, 0, PPC_LT);
#if CX_JIT_WIDE
        if (resume == s_atLink) ppc_blr(c);
        else
#endif
        if (resume)
        {
            off = (s32)((const u8 *)resume - (const u8 *)(c->buf + c->pos));
            ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
        }
        else
        {
            ppc_mflr(c, 11);
            ppc_addi(c, 11, 11, (s32)sizeof(CxJitSlowDesc));
            ppc_mtctr(c, 11);
            restore_lr(c);
            ppc_bctr(c);
        }
        ppc_patch_here(c, full);
    }
    ppc_li(c, 0, 1);
    ppc_stw(c, 0, (s32)JOFF(gatherFull), JR_JIT);
    toSlow = ppc_b_fwd(c);
    ppc_patch_here(c, notGather);
    return toSlow;
}

/* The float to store as numbers in r8 and r10 */
static void emit_float_words(CxPpcCode *c, const Slow *s)
{
    u32 kind = s->ioFp - 1;
    const s32 o = (s32)JOFF(fpScratch);
    if (kind == FPM_STFD)
    {
        ppc_stfd(c, s->ioF0, o, JR_JIT);
        ppc_lwz(c, 8, o, JR_JIT);
        ppc_lwz(c, 10, o + 4, JR_JIT);
    }
    else if (kind == FPM_STFIW)
    {
        ppc_addi(c, 9, JR_JIT, o);
        ppc_put(c, (31u << 26) | (s->ioF0 << 21) | (0u << 16) | (9u << 11) | (983u << 1));
        ppc_lwz(c, 8, o, JR_JIT);
    }
    else
    {
        ppc_stfs(c, s->ioF0, o, JR_JIT);
        ppc_lwz(c, 8, o, JR_JIT);
        if (s->ioF1)
        {
            ppc_stfs(c, s->ioF1, o + 4, JR_JIT);
            ppc_lwz(c, 10, o + 4, JR_JIT);
        }
    }
}

/* Which of the routines a store takes */
static u32 store_routine(const Slow *s)
{
    if (!s->ioFp) return s->ioSize == 1 ? 0 : s->ioSize == 2 ? 1 : s->ioSize == 4 ? 2 : 3;
    return s->ioFp - 1 == FPM_STFD ? 4 : s->ioFp - 1 == FPM_STFIW ? 5 : s->ioF1 ? 7 : 6;
}

/* What is to be stored is in r8 and r10, or in f1 and f2, the address in r3. Not for the FIFO: on to the C code, with the same description */
static void emit_store_routines(CxPpcCode *c, CxJit *j)
{
    static const u8 size[8] = { 1, 2, 4, 8, 8, 4, 4, 8 };
    static const u8 kind[8] = { 0, 0, 0, 0, FPM_STFD + 1, FPM_STFIW + 1, FPM_STFS + 1, FPM_STFS + 1 };
    static Slow s;
    u32 k;
    for (k = 0; k < 8; k++)
    {
        u32 toSlow;
        s32 off;
        memset(&s, 0, sizeof(s));
        s.ioSize = size[k];
        s.ioHi = 8;
        s.ioLo = 10;
        s.ioFp = kind[k];
        s.ioF0 = 1;
        s.ioF1 = k == 7 ? 2 : 0;
        j->rtStore[k] = c->buf + c->pos;
        toSlow = emit_gather_inline(c, j, &s, NULL);
        if (s.ioFp) emit_float_words(c, &s);
        ppc_patch_here(c, toSlow);
        off = (s32)((u8 *)j->rtSlow - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
    }
}

#if CX_JIT_WIDE
static void branch_to(CxPpcCode *c, const u32 *to, u32 link)
{
    const s32 off = (s32)((const u8 *)to - (const u8 *)(c->buf + c->pos));
    ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu) | link);
}

/* An access to a hardware register for which the game's registers stay in the host's: C keeps all they live in but r2, r13 and cr1. The address is
   in r3, what to store in r8, and in r4 how far behind the return address the description is. Comes back with what was read in r3 */
static void emit_light(CxPpcCode *c, CxJit *j)
{
    enum { FRAME_LIGHT = FRAME_ABI + 24 };
    static const u8 size[3] = { 1, 2, 4 };
    static Slow s;
    u32 toLight[3], k, odd, slow[2], back;
    for (k = 0; k < 3; k++)
    {
        memset(&s, 0, sizeof(s));
        s.ioSize = size[k];
        s.ioHi = 8;
        j->rtLightStore[k] = c->buf + c->pos;
        toLight[k] = emit_gather_inline(c, j, &s, s_atLink);
        /* it goes on here when the FIFO is full */
        ppc_patch_here(c, toLight[k]);
        toLight[k] = ppc_b_fwd(c);
    }
    j->rtLight = c->buf + c->pos;
    for (k = 0; k < 3; k++) ppc_patch_here(c, toLight[k]);
    ppc_mflr(c, 0);
    ppc_add(c, 4, 4, 0);
    ppc_std(c, 0, FRAME_LIGHT, 1);
    ppc_std(c, 4, FRAME_LIGHT + 8, 1);
    ppc_stw(c, 3, (s32)JOFF(slowEa), JR_JIT);
    ppc_stw(c, 8, (s32)JOFF(slowHi), JR_JIT);
    if (j->hostCr0) ppc_put(c, 0x4C000000u | (2u << 23) | (1u << 18));
    ppc_clrldi(c, 5, 3, 32); /* C takes the upper halves to be 0 */
    ppc_clrldi(c, 6, 8, 32);
    ppc_mr(c, 7, JR_CYC);
    jit_ptr(c, 3);
    ppc_stw(c, 2, FRAME_ABI + 16, 1);
    ppc_stw(c, 13, FRAME_ABI + 20, 1);
    ppc_ld(c, 13, FRAME_ABI + 8, 1);
#if defined(CX_JIT_ABI_ELFV1)
    ppc_li64(c, 11, (u64)(uintptr_t)cx_jit_light);
    ppc_ld(c, 0, 0, 11);
    ppc_ld(c, 2, 8, 11);
    ppc_mtctr(c, 0);
#else
    ppc_li32u(c, 12, (u32)(uintptr_t)cx_jit_light);
    ppc_mtctr(c, 12);
#endif
    ppc_bctrl(c);
    ppc_rldicl(c, 4, 3, 32, 32);
    ppc_ld(c, 0, FRAME_LIGHT, 1);
    ppc_lwz(c, 2, FRAME_ABI + 16, 1);
    ppc_lwz(c, 13, FRAME_ABI + 20, 1);
    ppc_cmplwi(c, 0, 4, 0);
    ppc_mtlr(c, 0);
    if (j->hostCr0) ppc_put(c, 0x4C000000u | (1u << 23) | (2u << 18));
    ppc_lwz(c, 9, (s32)JOFF(gatherLen), JR_JIT); /* the code may have kept them for the next bytes to the FIFO, as fifoKeepSlow says */
    load_ptr(c, 12, (s32)JOFF(gatherPtr), JR_JIT);
    odd = ppc_bc_fwd(c, 6, 0, PPC_EQ); /* not likely */
    back = c->pos;
    ppc_blr(c);
    ppc_patch_here(c, odd);
    ppc_cmplwi(c, 0, 4, CX_LIGHT_NOT);
    slow[0] = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    after_c(c);
    ppc_cmplwi(c, 0, 4, CX_LIGHT_LEAVE);
    slow[1] = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_clrldi(c, 3, 3, 32);
    branch_to(c, c->buf + back, 0);
    ppc_patch_here(c, slow[0]);
    ppc_patch_here(c, slow[1]);
    ppc_ld(c, 0, FRAME_LIGHT + 8, 1);
    ppc_lwz(c, 3, (s32)JOFF(slowEa), JR_JIT);
    ppc_lwz(c, 8, (s32)JOFF(slowHi), JR_JIT);
    ppc_mtlr(c, 0);
    branch_to(c, j->rtSlow, 0);
}

/* C code that does not look at the game's registers: they stay where they are. r3 and more is ready but for the pointer to CxJit, the time is right afterwards */
static void call_light(CxPpcCode *c, const CxJit *j, u64 fn)
{
    if (j->hostCr0) ppc_put(c, 0x4C000000u | (2u << 23) | (1u << 18));
    jit_ptr(c, 3);
    call_fn(c, fn, 1);
    if (j->hostCr0) ppc_put(c, 0x4C000000u | (1u << 23) | (2u << 18));
    after_c(c);
}

/* A landmark of the tape, see cx_jit_t2.cpp. It is a line of the cache: the call of this, the word of the trace it has replaced and the way back, then the number of the run, that of the last
   one, and for each of them the place on the tape. In a round it goes back to where it was a round ago, and what lies between that and what has been fetched already is fetched too. The
   place is in r10 afterwards. Takes r0, r3 - r8, r11, cr0, CTR */
static void emit_tape(CxPpcCode *c, CxJit *j)
{
    enum { TAPE_SKIP = 64, TAPE_LATE = 256 };
    const s32 lead = 4 * (j->tape ? j->tape : 32);
    u32 lay, none, near, late, go;
    j->rtTape = c->buf + c->pos;
    ppc_mflr(c, 11);
    ppc_lwz(c, 10, (s32)JOFF(tapeAt), JR_JIT);
    ppc_lwz(c, 4, 8, 11);
    ppc_lwz(c, 5, 12, 11);
    ppc_addi(c, 6, 11, 16);
    ppc_lwz(c, 8, (s32)JOFF(tapeLay), JR_JIT);
    ppc_lwzx(c, 7, 6, 4);
    ppc_addi(c, 3, 4, 4);
    ppc_subf(c, 5, 3, 5);
    ppc_cmpwi(c, 0, 8, 0);
    ppc_srawi(c, 5, 5, 31);
    ppc_andc(c, 3, 3, 5);
    ppc_stw(c, 3, 8, 11);
    lay = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_put(c, ppc_x(8, 10, 7, 40, 1)); /* subf. */
    ppc_put(c, 0x4D820020u); /* beqlr */
    ppc_cmplwi(c, 0, 7, 0);
    none = ppc_bc_fwd(c, 12, 0, PPC_EQ);
    ppc_cmplwi(c, 0, 8, 4 * TAPE_SKIP);
    near = ppc_bc_fwd(c, 4, 0, PPC_GT);
    ppc_addi(c, 3, 8, 4 * TAPE_LATE);
    ppc_cmplwi(c, 0, 3, 4 * TAPE_LATE);
    late = ppc_bc_fwd(c, 12, 0, PPC_LT);
    /* somewhere else */
    ppc_lwz(c, 3, (s32)JOFF(tapeFar), JR_JIT);
    ppc_li(c, 0, -128);
    ppc_dcbt(c, 7, 0);
    ppc_dcbt(c, 0, 7);
    ppc_addi(c, 3, 3, 1);
    ppc_stw(c, 3, (s32)JOFF(tapeFar), JR_JIT);
    ppc_li(c, 0, lead / 4);
    ppc_addi(c, 3, 7, -CX_JIT_TAPE_BIAS - lead - 4);
    go = ppc_b_fwd(c);
    ppc_patch_here(c, near);
    ppc_rlwinm(c, 0, 8, 30, 2, 31);
    ppc_addi(c, 3, 10, -CX_JIT_TAPE_BIAS - 4);
    ppc_patch_here(c, go);
    ppc_mtctr(c, 0);
    ppc_stw(c, 7, (s32)JOFF(tapeAt), JR_JIT);
    ppc_mr(c, 10, 7);
    ppc_put(c, ppc_d(33, 0, 3, 4)); /* lwzu */
    ppc_dcbt(c, 0, 0);
    ppc_put(c, 0x42000000u | (0u - 8u & 0xFFFCu)); /* bdnz */
    ppc_blr(c);
    ppc_patch_here(c, late);
    ppc_lwz(c, 3, (s32)JOFF(tapeLate), JR_JIT);
    ppc_stw(c, 7, (s32)JOFF(tapeAt), JR_JIT);
    ppc_subf(c, 3, 8, 3);
    ppc_mr(c, 10, 7);
    ppc_stw(c, 3, (s32)JOFF(tapeLate), JR_JIT);
    ppc_blr(c);
    ppc_patch_here(c, lay);
    ppc_patch_here(c, none);
    ppc_stwx(c, 10, 6, 4);
    ppc_blr(c);
}
/* The tape is not where it should be, see tape_look() in cx_jit_t2.cpp: a trace has another address than what it read. tapeKey is that address, tapeSpot where the table has the place of the last run
   with it, tapeAt the present one. If it is there, reading goes on from that one. Changes nothing but CTR */
static void emit_tape_key(CxPpcCode *c, CxJit *j)
{
    enum { TAPE_SKIP = 64, TAPE_LATE = 256, TAPE_MORE = 8, RING = 13 };
    const s32 lead = 4 * (j->tape ? j->tape : 32);
    u32 k, none, near, late, soon, other, go, done[3];
    j->rtTapeKey = c->buf + c->pos;
    for (k = 0; k < 8; k++) ppc_std(c, 3 + k, (s32)JOFF(tapeKeep) + 8 * (s32)k, JR_JIT);
    ppc_put(c, 0x7C100026u | 0x01u << 12); /* mfocrf r0,cr7 */
    ppc_lwz(c, 5, (s32)JOFF(tapeSpot), JR_JIT);
    ppc_lwz(c, 6, (s32)JOFF(tapeAt), JR_JIT);
    ppc_lwz(c, 7, (s32)JOFF(tapeDist), JR_JIT);
    ppc_lwz(c, 4, (s32)JOFF(tapeKey), JR_JIT);
    ppc_lwz(c, 8, 0, 5); /* the last run */
    ppc_add(c, 9, 6, 7);
    ppc_subf(c, 7, 6, 8);
    ppc_cmplwi(c, 7, 8, 0);
    ppc_subf(c, 9, 9, 8);
    ppc_addi(c, 7, 7, lead);
    ppc_addi(c, 9, 9, lead);
    ppc_rlwinm(c, 7, 7, 0, RING, 31); /* the distance that is right for it */
    none = ppc_bc_fwd(c, 12, 7, PPC_EQ);
    ppc_rlwinm(c, 9, 9, 0, RING, 31); /* so many bytes farther on than now */
    ppc_addi(c, 10, 9, 4 * TAPE_LATE);
    ppc_cmplwi(c, 7, 9, 4 * TAPE_SKIP);
    ppc_rlwinm(c, 10, 10, 0, RING, 31);
    near = ppc_bc_fwd(c, 4, 7, PPC_GT);
    ppc_cmplwi(c, 7, 10, 4 * TAPE_LATE);
    late = ppc_bc_fwd(c, 12, 7, PPC_LT);
    ppc_subf(c, 10, 8, 6);
    ppc_rlwinm(c, 10, 10, 0, RING, 31);
    ppc_cmplwi(c, 7, 10, lead + 4 * TAPE_MORE); /* what comes behind it is not written yet */
    ppc_li(c, 3, -128);
    soon = ppc_bc_fwd(c, 12, 7, PPC_LT);
    ppc_dcbt(c, 3, 8);
    ppc_dcbt(c, 0, 8);
    ppc_lwz(c, 10, -CX_JIT_TAPE_BIAS, 8);
    ppc_cmplw(c, 7, 10, 4);
    other = ppc_bc_fwd(c, 4, 7, PPC_EQ);
    ppc_lwz(c, 10, (s32)JOFF(tapeFar), JR_JIT);
    ppc_li(c, 9, (j->tapeBurst ? j->tapeBurst : lead / 4) + TAPE_MORE - 1);
    ppc_addi(c, 3, 8, -CX_JIT_TAPE_BIAS);
    ppc_addi(c, 10, 10, 1);
    ppc_stw(c, 10, (s32)JOFF(tapeFar), JR_JIT);
    go = ppc_b_fwd(c);
    ppc_patch_here(c, near);
    ppc_lwz(c, 10, (s32)JOFF(tapeNear), JR_JIT);
    ppc_subf(c, 3, 9, 8);
    ppc_rlwinm(c, 9, 9, 30, 2, 31);
    ppc_addi(c, 3, 3, lead - CX_JIT_TAPE_BIAS - 4);
    ppc_addi(c, 9, 9, TAPE_MORE);
    ppc_addi(c, 10, 10, 1);
    ppc_stw(c, 10, (s32)JOFF(tapeNear), JR_JIT);
    ppc_patch_here(c, go);
    ppc_mtctr(c, 9);
    ppc_stw(c, 7, (s32)JOFF(tapeDist), JR_JIT);
    ppc_put(c, ppc_d(33, 10, 3, 4)); /* lwzu */
    ppc_dcbt(c, 0, 10);
    ppc_put(c, 0x42000000u | (0u - 8u & 0xFFFCu)); /* bdnz */
    done[0] = ppc_b_fwd(c);
    ppc_patch_here(c, late);
    ppc_lwz(c, 10, (s32)JOFF(tapeNear), JR_JIT);
    ppc_stw(c, 7, (s32)JOFF(tapeDist), JR_JIT);
    ppc_addi(c, 10, 10, 1);
    ppc_stw(c, 10, (s32)JOFF(tapeNear), JR_JIT);
    done[1] = ppc_b_fwd(c);
    ppc_patch_here(c, none);
    ppc_patch_here(c, soon);
    ppc_patch_here(c, other);
    ppc_lwz(c, 10, (s32)JOFF(tapeNew), JR_JIT);
    ppc_addi(c, 10, 10, 1);
    ppc_stw(c, 10, (s32)JOFF(tapeNew), JR_JIT);
    ppc_patch_here(c, done[0]);
    ppc_patch_here(c, done[1]);
    ppc_put(c, 0x7C100120u | 0x01u << 12); /* mtocrf cr7,r0 */
    for (k = 0; k < 8; k++) ppc_ld(c, 3 + k, (s32)JOFF(tapeKeep) + 8 * (s32)k, JR_JIT);
    ppc_blr(c);
}

/* A trace that is watched comes here instead of looking at the clock. r3 is its address; all else is as at every entry, so it is like a block that cannot begin: back to C */
static void emit_tape_hook(CxPpcCode *c, CxJit *j)
{
    j->rtTapeHook = c->buf + c->pos;
    ppc_li(c, 0, 1);
    ppc_stw(c, 0, (s32)JOFF(tapeHit), JR_JIT);
    branch_to(c, j->rtExitTime, 0);
}

static void emit_light2(CxPpcCode *c, CxJit *j)
{
    enum { FRAME_LIGHT = FRAME_ABI + 24 };
    u32 leave;
    /* the FPU is off: r3 = the instruction; what the block has changed is in memory and the time is right */
    j->rtFpOff = c->buf + c->pos;
    before_c(c);
    ppc_clrldi(c, 4, 3, 32);
    call_light(c, j, (u64)(uintptr_t)cx_jit_fp_off);
    branch_to(c, j->rtExit, 0);
    /* the FIFO is full: the description follows the call, the code goes on behind it */
    j->rtLightFull = c->buf + c->pos;
    ppc_mflr(c, 4);
    ppc_std(c, 4, FRAME_LIGHT, 1);
    ppc_mr(c, 5, JR_CYC);
    call_light(c, j, (u64)(uintptr_t)cx_jit_light_full);
    ppc_ld(c, 11, FRAME_LIGHT, 1);
    ppc_cmpwi(c, 0, 3, 0);
    leave = ppc_bc_fwd(c, 4, 0, PPC_EQ);
    ppc_addi(c, 11, 11, (s32)sizeof(CxJitSlowDesc));
    ppc_mtctr(c, 11);
    ppc_bctr(c);
    ppc_patch_here(c, leave);
    ppc_mtlr(c, 11);
    branch_to(c, j->rtSlow, 0);
    /* The first word of a piece is a call of this, see cx_jit_ask(). C puts the word back, and then the piece runs as if nothing had been. What is in a register there is in one of
       those that C keeps, but for the place in the FIFO */
    j->rtFirst = c->buf + c->pos;
    ppc_mflr(c, 4);
    ppc_std(c, 9, (s32)JOFF(askKeep), JR_JIT);
    ppc_std(c, 12, (s32)JOFF(askKeep) + 8, JR_JIT);
    ppc_addi(c, 4, 4, -4);
    ppc_mr(c, 5, JR_CYC);
    ppc_std(c, 4, FRAME_LIGHT, 1);
    call_light(c, j, (u64)(uintptr_t)cx_jit_first);
    ppc_ld(c, 11, FRAME_LIGHT, 1);
    ppc_ld(c, 9, (s32)JOFF(askKeep), JR_JIT);
    ppc_ld(c, 12, (s32)JOFF(askKeep) + 8, JR_JIT);
    ppc_mtctr(c, 11);
    ppc_bctr(c);
    /* a landmark, see cx_jit_path(): r11 is its number, and C says where to go on. The registers as above */
    j->rtMark = c->buf + c->pos;
    ppc_std(c, 9, (s32)JOFF(askKeep), JR_JIT);
    ppc_std(c, 12, (s32)JOFF(askKeep) + 8, JR_JIT);
    ppc_mr(c, 4, 11);
    ppc_mr(c, 5, JR_CYC);
    call_light(c, j, (u64)(uintptr_t)cx_jit_mark);
    ppc_ld(c, 9, (s32)JOFF(askKeep), JR_JIT);
    ppc_ld(c, 12, (s32)JOFF(askKeep) + 8, JR_JIT);
    ppc_mtctr(c, 3);
    ppc_bctr(c);
    emit_tape(c, j);
    emit_tape_key(c, j);
    emit_tape_hook(c, j);
}

/* Only for instructions known to go to the hardware: of the others the common case comes back here only once */
static int light_ok(const Gen *g, const Slow *s)
{
    const CxJit *j = g->j;
    if (!(j->lightIo & 1) || !j->sharedStores || !j->downCount || !g->fmBlock || s->fm || s->wf || s->l1Kind || s->exitAfter || s->leaveAfter || s->fifoFull ||
        s->eaReg >= 0 || s->eaGuest || (!s->ioLoad && (!s->ioSize || s->ioSize == 8 || s->ioFp)))
        return 0;
    if (j->clock || j->ioLog > 0 || g_cxCore2On || g_cxSplitOn) return 0; /* the last two look at the game's registers when an exception comes */
    return s->atBranch.fdirty == s->atResume.fdirty && !memcmp(s->atBranch.fguest, s->atResume.fguest, sizeof(s->atBranch.fguest));
}

static void light_stub(Gen *g, const Slow *s, const u32 *resume)
{
    CxPpcCode *c = &g->c;
    const RegState *a = &s->atBranch, *b = &s->atResume;
    const u32 none = 0xFF; /* not 32: that is the CR */
    const u32 rd = s->ioLoad ? s->ioDest : none, ra = s->ioLoad & 32 ? ((s->ioLoad >> 13) & 7) | (((s->ioLoad >> 6) & 3) << 3) : none;
    u32 at, ret, k, r, have = 0, other[2], have1 = 0xFFFFFFFFu;
    CxIoPlain io;
    CxJitSlowDesc d;
    memset(&d, 0, sizeof(d));
    d.pc = s->pc;
    d.pending = (u16)s->pending;
    d.index = (u16)s->index;
    d.blk = (u16)(g->blk - g->j->blocks);
    if (s->pending > 0xFFFF || s->index > 0xFFFF || (u32)(g->blk - g->j->blocks) > 0xFFFF)
    {
        c->overflow = 1;
        return;
    }
    d.io = (u16)(s->ioLoad ? s->ioLoad | (s->ioDest << 8) : s->ioSize);
    d.mapKind = s->map | (u32)(s->ioLoad ? CX_SLOW_LOAD : CX_SLOW_STORE) << 20;
    if (!s->ioLoad && s->ioHi != 8) ppc_mr(c, 8, s->ioHi);
    if (s->ioCtrl && cx_io_plain(g->j->sys, 0x0D000004u, 4, 0, &io))
    {
        ppc_put(c, (27u << 26) | (3u << 21) | 0xCD00u); /* xoris r0,r3 */
        ppc_cmplwi(c, 0, 0, 4);
        other[0] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
        ppc_li64(c, 4, (u64)(uintptr_t)io.p);
        ppc_lwz(c, 4, 0, 4);
        ppc_andis_(c, 0, 4, io.test >> 16);
        other[1] = ppc_bc_fwd(c, 4, 0, PPC_EQ);
        ppc_mr(c, 3, 4);
        io_note(c);
        have1 = ppc_b_fwd(c);
        ppc_patch_here(c, other[0]);
        ppc_patch_here(c, other[1]);
    }
    at = c->pos;
    ppc_li(c, 4, 0);
    branch_to(c, s->ioLoad ? g->j->rtLight : g->j->rtLightStore[s->ioSize == 1 ? 0 : s->ioSize == 2 ? 1 : 2], 1);
    ret = c->pos;
    if (have1 != 0xFFFFFFFFu) ppc_patch_here(c, have1);
    /* the same as cx_jit_slow() does with all registers: first into memory what has gone from its register since the branch */
    for (k = 0; k < RC_COUNT; k++)
        if (a->guest[k] >= 0 && (a->dirty & bit32(k)) && !pinned(g, k) && (u32)a->guest[k] != rd && (u32)a->guest[k] != ra &&
            (b->guest[k] != a->guest[k] || !(b->dirty & bit32(k))))
            ppc_stw(c, RCH(k), rc_off(a->guest[k]), JR_CPU);
    for (k = 0; k < RC_COUNT; k++)
    {
        if (b->guest[k] < 0) continue;
        r = (u32)b->guest[k];
        if (r == rd || r == ra)
        {
            have |= r == rd ? 1 : 2;
            if (r == rd) ppc_mr(c, RCH(k), 3);
            else ppc_lwz(c, RCH(k), (s32)JOFF(slowEa), JR_JIT);
            if (!(b->dirty & bit32(k)) && !pinned(g, k)) ppc_stw(c, RCH(k), rc_off((s32)r), JR_CPU);
        }
        else if (b->guest[k] != a->guest[k]) ppc_lwz(c, RCH(k), rc_off((s32)r), JR_CPU);
    }
    if (rd < 32 && !(have & 1)) ppc_stw(c, 3, rc_off((s32)rd), JR_CPU);
    if (ra < 32 && !(have & 2))
    {
        ppc_lwz(c, 0, (s32)JOFF(slowEa), JR_JIT);
        ppc_stw(c, 0, rc_off((s32)ra), JR_CPU);
    }
    branch_to(c, resume, 0);
    if (at < c->cap) c->buf[at] |= (c->pos - ret) * 4;
    if (c->pos + CX_SLOW_DESC_WORDS + 1 > c->cap)
    {
        c->overflow = 1;
        return;
    }
    memcpy(c->buf + c->pos, &d, sizeof(d));
    c->pos += CX_SLOW_DESC_WORDS;
    branch_to(c, resume, 0); /* after cx_jit_slow() */
}
#endif

static u32 s_passWords[CX_JIT_MAX_INSNS];
static u32 s_passLen, s_passBodyWords;
#if CX_JIT_WIDE
static u32 s_passMore; /* so many words may come to those of the first pass: the registers a block begins with, its other ways out */
#endif
static u32 s_passClear, s_passIdle, s_passIdleGet; /* so many instructions with no block or cache loop beginning at them, the idle loop */

static u32 cold_end(const CxJit *j)
{
    u32 e = j->memSize - 65536;
    if (j->coldCapKb && j->coldBase + (j->coldCapKb << 10) < e) e = j->coldBase + (j->coldCapKb << 10);
    return e;
}

/* What the registers hold on the way into every slow path and on the way back, as numbers of maps. 0: there is no room for more */
static int slow_maps(Gen *g)
{
    static CxJitSlowMap maps[MAX_SLOW];
    static u32 num[MAX_SLOW];
    CxJit *j = g->j;
    u32 k, n = 0;
    for (k = 0; k < g->nSlow; k++)
    {
        const Slow *s = &g->slow[k];
        CxJitSlowMap *m = &maps[n];
        if (s->fifoFix || s->fcmpNan) continue;
        memset(m, 0xFF, sizeof(*m));
        memcpy(m->bGuest, s->atBranch.guest, RC_COUNT);
        memcpy(m->bFguest, s->atBranch.fguest, FC_COUNT);
        if (!s->exitAfter)
        {
            memcpy(m->rGuest, s->atResume.guest, RC_COUNT);
            memcpy(m->rFguest, s->atResume.fguest, FC_COUNT);
        }
        m->bDirty = s->atBranch.dirty | j->pinMask;
        m->bFdirty = s->atBranch.fdirty | j->fpinMask;
        n++;
    }
    if (!cx_jit_slow_maps(j, maps, n, num)) return 0;
    for (k = 0, n = 0; k < g->nSlow; k++)
        if (!g->slow[k].fifoFix && !g->slow[k].fcmpNan) g->slow[k].map = num[n++];
    return 1;
}

#if CX_JIT_WIDE
static void tail_exit(Gen *g, const Gen::TailExit *t)
{
    CxPpcCode *c = &g->c;
    s32 off = (s32)(c->pos - t->at) * 4;
    if (off > 32767) c->overflow = 1;
    ppc_patch_here(c, t->at);
    g->rs = t->rs;
    g->pending = t->pending;
    g->note = t->note;
    if (t->indirect == 2) /* the block ends here, and nobody goes on from it without a look at the stack pointer */
    {
        rc_store_dirty(g, &g->rs);
        add_cycles(g, (s32)g->pending);
        ppc_li32u(c, 3, t->target);
        off = (s32)((u8 *)g->j->rtExitSlowR3 - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
    }
    else if (t->indirect) exit_to_reg(g, 3);
    else exit_to(g, t->target);
}

/* A conditional branch that the game has never taken says so: then the processor just goes on fetching what lies behind it */
static void hint_never(CxPpcCode *c, u32 at)
{
    if (g_cxT2Hint && !(g_cxT2Hint & 1) && c->buf[at] >> 26 == 16 && !(c->buf[at] >> 21 & 3)) c->buf[at] |= 2u << 21;
}
#endif

#if CX_JIT_WIDE
/* What is hardly ever run of a block (where it goes when there is an event, the jumps to the slow ways of its accesses, ways out nobody takes) would lie between it and the
   next one, and a third of what the cache fetches would never run. So there is a place for blocks and one behind it for those, again and again: a conditional branch reaches
   32 KB. The blocks stay in the order of their addresses, fm_guest_pc() and cx_jit_fault() rely on it */
enum { B_MAINS = 22 << 10, B_OUTS = 10 << 10, B_BIG = 6 << 10, B_SPARE = 1 << 10 };
static int s_together; /* the next one is too big for that */

/* The register the access of the game at pc adds its offset to, 0: none */
static u32 lazy_ea(const CxJit *j, u32 pc, s32 *off)
{
    const u32 phys = pc & 0x3FFFFFFF, op = cx_bus_is_ram(phys) ? cx_load_be32(j->sys->bus.ram + phys) : 0, pri = op >> 26;
    *off = pri < 56 ? (s32)(s16)op : (s32)((op & 0xFFF) ^ 0x800) - 0x800;
    return pri >= 32 && pri < 62 ? op >> 16 & 31 : 0;
}

/* What the table of the accesses says of a slow path that is not made yet, see CX_JIT_LAZY_*; 0: this one is not like all the others */
static u32 lazy_stub(const Gen *g, const Slow *s)
{
    const CxJit *j = g->j;
    s32 off;
    if (!cx_jit_lazy(j) || s->trampAt != 0xFFFFFFFFu || s->fifoFix || s->fcmpNan || s->fifoFull || s->l1Kind || s->wf || s->exitAfter || s->leaveAfter ||
        (j->fifoKeepSlow && !j->rtSlowReload) || s->eaReg >= 0 || s->map + 1 >= 1u << CX_JIT_LAZY_MAP || s->pending < s->index ||
        s->pending - s->index >= 1u << (CX_JIT_LAZY_EA - CX_JIT_LAZY_MAP) || s->resumeAt <= s->branchAt || s->resumeAt - s->branchAt >= CX_JIT_FM_MAX) return 0;
    if (s->eaGuest && (lazy_ea(j, s->pc, &off) != s->eaGuest || off != s->eaOff)) return 0;
    return (s->map + 1) | (s->pending - s->index) << CX_JIT_LAZY_MAP | (s->eaGuest ? 1u << CX_JIT_LAZY_EA : 0);
}

/* The access number n of the table, at pc, turned out to be none to memory: its slow path, which is as cold_part() would have made it. It is done this way only until the block is made
   anew, so the C code always does the whole instruction */
u32 cx_jit_lazy_make(CxJit *j, u32 n, u32 pc)
{
    const u32 mask = (1u << CX_JIT_FM_BITS) - 1, site = j->fmTab[2 * n] & mask, len = j->fmTab[2 * n] >> CX_JIT_FM_BITS;
    const u32 what = j->fmTab[2 * n + 1] & mask, index = j->fmTab[2 * n + 1] >> CX_JIT_FM_BITS, map = (what & ((1u << CX_JIT_LAZY_MAP) - 1)) - 1;
    u32 lo = 0, hi = j->blockCount;
    CxJitSlowDesc d;
    CxPpcCode c;
    while (lo < hi)
    {
        const u32 mid = (lo + hi) / 2;
        if (j->blocks[mid].body <= (const u32 *)j->mem + site) lo = mid + 1;
        else hi = mid;
    }
    memset(&c, 0, sizeof(c));
    c.buf = (u32 *)(j->mem + j->coldUsed);
    c.cap = 16; /* more is left free behind the last block, see cold_end() */
    memset(&d, 0, sizeof(d));
    d.pc = pc;
    d.mapKind = map | CX_SLOW_INTERP << 20;
    d.blk = (u16)(lo - 1);
    d.index = (u16)index;
    d.pending = (u16)(index + (what >> CX_JIT_LAZY_MAP & ((1u << (CX_JIT_LAZY_EA - CX_JIT_LAZY_MAP)) - 1)));
    if (what >> CX_JIT_LAZY_EA & 1)
    {
        const CxJitSlowMap *m = &j->slowMaps[map];
        s32 off;
        const u32 ra = lazy_ea(j, pc, &off);
        u32 k, r = 3;
        for (k = 0; k < RC_COUNT && m->bGuest[k] != (s8)ra; k++) {}
        if (k < RC_COUNT) r = RCH(k);
        else ppc_lwz(&c, 3, rc_off((s32)ra), JR_CPU);
        ppc_addi(&c, 3, r, off);
    }
    branch_to(&c, j->rtSlow, 1);
    for (hi = 0; hi < CX_SLOW_DESC_WORDS; hi++) ppc_put(&c, ((const u32 *)&d)[hi]);
    branch_to(&c, (const u32 *)j->mem + site + len, 0);
    if (j->flushIcache) j->flushIcache(c.buf, c.pos * 4);
    lo = j->coldUsed / 4;
    j->coldUsed += (c.pos * 4 + 15) & ~15u;
    j->fmTab[2 * n + 1] = lo | index << CX_JIT_FM_BITS;
    return lo;
}

static int block_room(CxJit *j, u32 words)
{
    const u32 need = 4 * words;
    if (!g_cxT2Out || s_together || need > B_BIG) return 0;
    if (g_cxT2Line >> 8)
    {
        const u32 left = 128 - (s_bMain & 127);
        if (left <= 4u * (g_cxT2Line >> 8) && ((s_bMain + need - 1) >> 7) - (s_bMain >> 7) > (need - 1) >> 7) s_bMain += left;
    }
    if (s_bMain + need > s_bMainEnd || s_bOut + B_SPARE > s_bOutEnd)
    {
        const u32 from = (j->memUsed + 127) & ~127u;
        if (from + B_MAINS + B_OUTS + (1u << 19) > j->coldBase) return 0;
        s_bMain = from;
        s_bMainEnd = s_bOut = from + B_MAINS;
        s_bOutEnd = j->memUsed = from + B_MAINS + B_OUTS;
        g_cxT2Stats.bPlaces++;
    }
    return 1;
}
#endif

#if CX_JIT_WIDE
/* Code that is not in the second level cache costs 440 cycles for every 32 words, and a third of what runs in a field has to come from memory each time. But the pieces lie in the
   order in which the game comes by (see known_note() and heads_order()), and the PPU fetches a stretch of memory by itself when it is told to: 80 cycles for that, and then a line
   is there after 60. So the first piece in every 4 KB asks for what lies behind it, once between two events. Only r0 and cr0 are used.
   w: room for CX_JIT_STREAM words, they are for the address at. end: up to here there is code or will be soon. kind: 0 blocks, 1 traces. The number of words, 0: none */
u32 cx_jit_stream(CxJit *j, u32 *w, const u32 *at, const u32 *end, int kind)
{
    const u64 from = ((u64)(uintptr_t)(at + CX_JIT_STREAM) + 127) & ~127ull, to = (u64)(uintptr_t)end;
    const u32 stretch = (u32)((u64)(uintptr_t)at >> 12), id = stretch & 7;
    const s32 stamp = JOFF(streamed) + (s32)(cx_jit_stamps(j) - j->streamed) + (s32)(stretch % CX_JIT_STAMPS);
    u32 n = 0, lines;
    if (!j->codeStream || stretch == j->streamLast[kind] || to >> 31 || from + 512 > to || stamp > 32767) return 0;
    lines = (u32)((to - from) >> 7);
    if (lines > (u32)j->codeStream) lines = (u32)j->codeStream;
    lines = (lines - 1) | 1; /* odd: what is stored as the stamp must not be 0 */
    j->streamLast[kind] = stretch;
    w[n++] = 34u << 26 | 0u << 21 | (u32)JR_JIT << 16 | ((u32)stamp & 0xFFFF);  /* lbz r0 */
    w[n++] = 10u << 26;                                                        /* cmplwi cr0,r0,0 */
    w[n++] = 16u << 26 | 4u << 21 | (u32)PPC_EQ << 16 | 4 * (CX_JIT_STREAM - 2); /* bne: it has been done */
    w[n++] = 15u << 26 | (u32)(from >> 16);                                    /* lis r0 */
    w[n++] = 24u << 26 | ((u32)from & 0xFFFF) | id;                            /* ori r0,r0 */
    w[n++] = 0x7D00022Cu;                                                      /* dcbt 0,r0,8: from there */
    w[n++] = 14u << 26 | lines << 7 | id;                                      /* li r0 */
    w[n++] = 38u << 26 | 0u << 21 | (u32)JR_JIT << 16 | ((u32)stamp & 0xFFFF); /* stb r0 */
    w[n++] = 0x7D40022Cu;                                                      /* dcbt 0,r0,10: so many lines */
    w[n++] = 14u << 26;                                                        /* li r0,0 */
    w[n++] = 25u << 26 | 0x8000;                                               /* oris r0,r0 */
    w[n++] = 0x7D40022Cu;                                                      /* dcbt 0,r0,10: go */
    return n;
}
#endif

static int compile_pass(CxJit *j, CxJitBlock *b, Gen *g, u32 pc, u32 phys, int final, u32 caLen)
{
    CxPpcCode *c = &g->c;
    u64 tStage = j->clock ? j->clock() : 0;
    const u8 *ram = j->sys->bus.ram;
    u32 n, k, nNative = 0, nHelper = 0, nLive = j->staticRegs ? 0 : g->nLiveIn;
    u32 spc = pc, sphys = phys, o = 0;
    u32 bodyWords = 0;
    u32 coldWords = 0, *hotBuf, *coldBuf = NULL;
    s32 exitStub;
    int ownStub = 0;
    u32 checkAt = 0xFFFFFFFFu, evBranch = 0;
    int coldOverflow = 0;
    CxPpcCode hot;
    int ended = 0;
    struct
    {
        u32 n, nSeg, segPc[CX_JIT_MAX_SEG], segPhys[CX_JIT_MAX_SEG], segLen[CX_JIT_MAX_SEG], evAt;
    } loopA;
    u32 idleGet = final ? s_passIdleGet : 0;
    u32 idleLen = final ? s_passIdle : j->noIdle ? 0 : idle_loop_len(ram, phys, pc, j->idleCalls, &idleGet);
    u32 cacheReg = 0;
    s32 cacheStep = 0;
    int cacheLoop = !idleLen && j->cacheLoops && is_cache_loop(ram + phys, pc, &cacheReg, &cacheStep);
    u32 specialPos = 0;
    u32 hleTable = 0;
    int hleConcat = final && j->hle && (j->hleMask & 1) && !idleLen && !cacheLoop && !j->fpinMask && j->checkStores != 1 &&
                    (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && hle_concat_match(ram + phys, pc, &hleTable) &&
                    (hleTable & 0x3FFFFFFFu) + 8 <= CX_RAM_ALLOC;
    int hleM44 = final && j->hle && (j->hleMask & 4194304) && !idleLen && !cacheLoop && !j->fpinMask && j->checkStores != 1 &&
                 (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && hle_words_match(ram + phys, pc, s_m44, 37);
    int hleThp = final && j->hle && (j->hleMask & 8) && g_cxThpOn && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) &&
                 cx_jit_std_map(j) && phys + 640 <= CX_RAM_SIZE && cx_thp_match(ram + phys, 640);
    int hleThpOld = !hleThp && final && j->hle && (j->hleMask & 8) && g_cxThpOn && !idleLen && !cacheLoop &&
                    (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && phys + 64 <= CX_RAM_SIZE &&
                    cx_thp_old_match(ram + phys, 64);
    int hleMemcpy = final && j->hle && (j->hleMask & 16) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) &&
                    cx_jit_std_map(j) && hle_words_match(ram + phys, pc, s_memcpy, 20);
    int hleSqrt = final && j->hle && (j->hleMask & 32) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) &&
                  cx_jit_std_map(j) && phys + 137 * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys) == s_sqrt[0] &&
                  sqrt_match(ram + phys);
    int hleDiv64 = final && j->hle && (j->hleMask & 32768) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) &&
                   cx_jit_std_map(j) && phys < CX_RAM_SIZE ? cx_div64_match(ram + phys, CX_RAM_SIZE - phys) : 0;
    int hleReverb = final && j->hle && (j->hleMask & CX_JIT_HLE_REVERB) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) &&
                    cx_jit_std_map(j) && phys < CX_RAM_SIZE && cx_axfx_match(ram + phys, CX_RAM_SIZE - phys);
    s32 yBits = 0, yLock = 0;
    u32 yQueues = 0;
    const void *rcFn = final && g_cxRecomp && !idleLen && !cacheLoop && j->checkStores != 1 && (j->sys->cpu.msr & CX_MSR_DR) &&
                       cx_jit_std_map(j) ? cx_rc_match(j, ram, phys, pc) : NULL;
    int hleWait = 0;
    if (final && g_cxWaitLoops && !idleLen && !cacheLoop && j->checkStores != 1 && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) &&
        phys + 16 <= CX_RAM_SIZE)
    {
        const CxWaitLoop *w;
        for (w = g_cxWaitLoops; w->pc && !hleWait; w++)
            hleWait = w->pc == pc && cx_load_be32(ram + phys) == w->words[0] && cx_load_be32(ram + phys + 4) == w->words[1] &&
                      cx_load_be32(ram + phys + 8) == w->words[2] && cx_load_be32(ram + phys + 12) == w->words[3];
    }
    int hleYield = final && (g_cxYieldIdle || j->yieldAuto) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) &&
                   hle_yield_match(ram, phys, pc, &yBits, &yLock, &yQueues);
    int hlePosMtx = !hleConcat && final && j->hle && (j->hleMask & 2) && !idleLen && !cacheLoop && j->checkStores != 1 &&
                    (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && j->sys->cpu.fastFpu == 2 &&
                    hle_words_match(ram + phys, pc, s_gxLoadPosMtxImm, 20);
    int hleTexMtx = !hleConcat && !hlePosMtx && final && j->hle && (j->hleMask & 4) && !idleLen && !cacheLoop && j->checkStores != 1 &&
                    (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && j->sys->cpu.fastFpu == 2 &&
                    hle_words_match(ram + phys, pc, s_gxLoadTexMtxImm, 45);
    int hleSplit = !hleConcat && !hlePosMtx && !hleTexMtx && final && j->hle && (j->hleMask & 64) && !idleLen && !cacheLoop &&
                   j->checkStores != 1 && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && j->sys->cpu.fastFpu == 2 &&
                   phys + 33 * 4 <= CX_RAM_SIZE ? hle_split_match(ram, phys, pc) : -1;
    s8 live[RC_COUNT];
    memcpy(live, g->liveIn, sizeof(live));
    {
        u64 tz = j->clock ? j->clock() : 0;
        memset(g, 0, offsetof(Gen, slow));
        if (j->clock) j->stats.ticksReset += j->clock() - tz;
    }
    g->j = j;
    g->blockPc = pc;
    g->blk = b;
    g->hcr = j->hostCr0;
    g->hpGuest = -1;
#if CX_JIT_WIDE
    g->symNext = 1;
    sym_reset(g);
#endif
    rc_reset_pins(g);
    g->fpscrMode = j->sys->cpu.fpscr & 0xFC;
    g->recordLive = !final;
    g->leafOk = j->leafJoins && j->joins && !idleLen && !cacheLoop && !j->noChain && !j->loopCopy;
    g->exactRet = idleGet != 0 || j->exactRet;
    if (final && j->joins && s_passNSeg && !idleLen && !cacheLoop && !j->noChain && !j->loopCopy)
    {
        u32 i, len = s_passSegLen[0], base = s_passSegPc[0], last = len ? s_passWords[len - 1] : 0;
        int beyond = j->joinResume && s_passNSeg == 1 && len && len <= s_passLen &&
                     (((last >> 26) == 18 && !(last & 1)) || ((last >> 26) == 19 && (((last >> 1) & 0x3FF) == 16 || ((last >> 1) & 0x3FF) == 528) &&
                      ((last >> 21) & 0x14) == 0x14 && !(last & 1)));
        g->joinsOn = 1;
        g->segJoinable = 1;
        for (i = 0; i < len && i < s_passLen; i++)
        {
            u32 w = s_passWords[i], t, ipc = base + 4 * i;
            if ((w >> 26) != 16 || (w & 3)) continue;
            t = ipc + (u32)(s32)(s16)(w & 0xFFFC);
            if (beyond && t >= base + 4 * len && (t >> 12) == (base >> 12))
            {
                if (!pc_in(g->joinFwd, g->nJoinFwd, t)) g->joinFwd[g->nJoinFwd++] = t;
                continue;
            }
            if (t == base || t - base >= 4 * len) continue;
            if (t > ipc) { if (!pc_in(g->joinFwd, g->nJoinFwd, t)) g->joinFwd[g->nJoinFwd++] = t; }
            else if (!pc_in(g->joinBack, g->nJoinBack, t)) g->joinBack[g->nJoinBack++] = t;
        }
    }
    if (!final)
    {
        s_passNSeg = 0;
        s_passClear = 0;
        s_passIdle = idleLen;
        s_passIdleGet = idleGet;
    }
    g->icBase = j->insnCountNext;
    g->fpAssumed = j->fpCtx && (j->sys->cpu.msr & CX_MSR_FP);
#if CX_JIT_WIDE
    g->fifoReg = 0;
    g->gqrUsed = 0;
#endif
    g->stdMap = (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j);
    g->codeVm = (j->sys->cpu.msr & CX_MSR_IR) && !(j->sys->cpu.ibat[pc >> CX_BAT_SHIFT] & CX_BAT_VALID);
    g->fm = j->fastMem && j->sys->bus.ram && (j->sys->bus.ram == g_cxWindow || j->sys->bus.ram == g_cxWindow2) && g->stdMap && j->fmTab &&
            j->fmCount + MAX_SLOW <= j->fmCap && (!CX_JIT_WIDE || (s_ram8 && g_cxFmMb == 2 && !g_cxFmFold));
    g->fmBlock = g->fm;
    g->r1hKeep = j->r1hOn;
    if (final && caLen) ca_liveness(g, s_passWords, caLen);
    if (final && !j->fcLru)
    {
        g->fw = s_passWords;
        g->fwLen = s_passLen;
    }
    g->nSeg = 1;
    g->segPc[0] = pc;
    g->segPhys[0] = phys;
    c->buf = (u32 *)(j->mem + j->memUsed);
    c->pos = 0;
    c->cap = (j->coldBase - j->memUsed) / 4;
    c->overflow = 0;
#if CX_JIT_WIDE
    const int apart = final && block_room(j, s_passBodyWords + s_passMore);
    u32 mainWords = 0;
    if (apart)
    {
        c->buf = (u32 *)(j->mem + s_bMain);
        c->cap = (s_bMainEnd - s_bMain) / 4;
    }
    g->farLinks = final ? apart : g_cxT2Out != 0 && !s_together;
#endif
    if (final)
    {
        s8 at[RC_COUNT];
        u8 placed[RC_COUNT], hinted[RC_COUNT];
        u32 i, pass;
        for (k = 0; k < CX_JIT_GARR; k++) b->entryGuest[k] = -1;
        for (k = 0; k < RC_COUNT; k++)
        {
            at[k] = pinned(g, k) ? j->pin[k] : -1;
            hinted[k] = 0;
        }
        for (i = 0; i < nLive; i++)
        {
            placed[i] = 0;
            for (k = 0; k < RC_COUNT; k++)
                if (pinned(g, k) && j->pin[k] == live[i]) placed[i] = 1;
            if (placed[i] || !j->entryHintSet) continue;
            for (k = 0; k < RC_COUNT; k++)
                if (j->entryHint[k] == live[i] && at[k] < 0)
                {
                    at[k] = live[i];
                    placed[i] = 1;
                    hinted[k] = 1;
                    break;
                }
        }
        for (i = 0; i < nLive; i++)
        {
            if (placed[i]) continue;
            for (k = 0; k < RC_COUNT && at[k] >= 0; k++) {}
            if (k == RC_COUNT) break; /* with registers that are pinned there may be more of them than places */
            at[k] = live[i];
        }
        b->nEntryLoads = 0;
        for (pass = 0; pass < 2; pass++)
            for (k = 0; k < RC_COUNT; k++)
            {
                if (at[k] < 0 || pinned(g, k) || hinted[k] != (pass == 0)) continue;
                ppc_lwz(c, RCH(k), rc_off(at[k]), JR_CPU);
                b->entryLoad[b->nEntryLoads++] = (s8)k;
            }
        for (k = 0; k < RC_COUNT; k++)
        {
            if (at[k] < 0) continue;
            g->rs.guest[k] = at[k];
            g->lastUse[k] = ++g->tick;
            b->entryGuest[k] = at[k];
        }
#if CX_JIT_WIDE
        b->linkedAt = (u16)c->pos;
        if (apart)
        {
            u32 w[CX_JIT_STREAM], i;
            const u32 n = cx_jit_stream(j, w, c->buf + c->pos, (const u32 *)(j->mem + s_bMainEnd), 0);
            for (i = 0; i < n; i++) ppc_put(c, w[i]);
        }
#else
        b->bodyLinked = c->buf + c->pos;
#endif
        if (j->entryCheck)
        {
            checkAt = c->pos;
            evBranch = event_within(c, 0, j->hintSlow ? 14 : 12);
        }
        if (j->codePrefetch && s_passBodyWords > 8)
        {
            uintptr_t at = (uintptr_t)(c->buf + c->pos), end = (uintptr_t)(c->buf + s_passBodyWords + 8);
            uintptr_t line = at & ~(uintptr_t)127;
            u32 k;
#if defined(CX_JIT_ABI_ELFV1)
            ppc_li64(c, 11, (u64)line);
#else
            ppc_li32u(c, 11, (u32)line);
#endif
            for (k = 1; k <= j->codePrefetch && line + 128 * k < end; k++)
            {
                ppc_li(c, 0, (s32)(128 * k));
                ppc_dcbt(c, 11, 0);
            }
        }
        if (idleLen) store_cur(g, 0);
#if CX_JIT_WIDE
        if (idleLen && (j->fewBack & 2))
        {
            ppc_li(c, 0, 0);
            ppc_stw(c, 0, (s32)JOFF(helperUsed), JR_JIT);
        }
#endif
        if (j->profStamp)
        {
#if defined(CX_JIT_ABI_XBOX)
            ppc_li32u(c, 0, (u32)(uintptr_t)b);
#else
            ppc_li64(c, 0, (u64)(uintptr_t)b);
#endif
            store_ptr(c, 0, (s32)JOFF(profBlock), JR_JIT);
        }
    }
#if !CX_JIT_WIDE /* its table of blocks has no room for the times */
    if (j->profBlocks && final)
    {
        if (pc == j->profPc) memset(j->profInsn, 0, sizeof(j->profInsn));
        ppc_put(c, 0x7C0C42E6u);
        load_ptr(c, 12, (s32)JOFF(profPrev), JR_JIT);
        ppc_ld(c, 11, (s32)JOFF(profLast), JR_JIT);
        ppc_subf(c, 11, 11, 0);
        ppc_ld(c, 9, 0, 12);
        ppc_add(c, 9, 9, 11);
        ppc_std(c, 9, 0, 12);
        ppc_std(c, 0, (s32)JOFF(profLast), JR_JIT);
#if defined(CX_JIT_ABI_XBOX)
        ppc_li32u(c, 12, (u32)(uintptr_t)&b->profTicks);
#else
        ppc_li64(c, 12, (u64)(uintptr_t)&b->profTicks);
#endif
        store_ptr(c, 12, (s32)JOFF(profPrev), JR_JIT);
        ppc_ld(c, 9, 8, 12);
        ppc_addi(c, 9, 9, 1);
        ppc_std(c, 9, 8, 12);
    }
#endif
    specialPos = c->pos;
    if (cacheLoop && g_cxGpuFlush && (((cx_load_be32(ram + phys) >> 1) & 0x3FF) == 54 || ((cx_load_be32(ram + phys) >> 1) & 0x3FF) == 86))
        emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_flushloop);
    else if (cacheLoop) emit_cache_loop(g, cacheReg, cacheStep, cx_load_be32(ram + phys));
    if (hleThp) emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_thp);
    if (hleThpOld)
    {
        static u32 seen;
        if (seen != pc) CX_INFO("[thp] older library decompression compiled at %08X", pc);
        seen = pc;
        emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_thp_old);
    }
    if (hleMemcpy) emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_memcpy);
    if (hleSqrt) emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_sqrt);
    if (hleDiv64)
    {
        static int (*const fns[4])(CxJit *, u32, u32) = { cx_jit_hle_div2u, cx_jit_hle_div2i, cx_jit_hle_mod2u, cx_jit_hle_mod2i };
        emit_hle_c_ret(g, pc, (u64)(uintptr_t)fns[hleDiv64 - 1]);
    }
    if (hleReverb) emit_hle_c_ret(g, pc, (u64)(uintptr_t)cx_jit_hle_reverb);
    if (final && j->hle && (j->hleMask & 2048) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii &&
        phys < CX_RAM_SIZE && cx_load_be32(ram + phys) == 0x7C0802A6u && cx_load_be32(ram + phys + 8) == 0x9421FFE0u)
    {
        int m = cx_jit_mutex_match(ram + phys, CX_RAM_SIZE - phys);
        if (m) emit_hle_c_ret(g, pc, (u64)(uintptr_t)(m == 1 ? cx_jit_hle_oslock : cx_jit_hle_osunlock));
    }
    if (final && j->hle && (j->hleMask & 1024) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii)
    {
        u32 nw;
        const u32 *lw = cx_jit_loop_simpyuv_words(&nw);
        if (phys + nw * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys) == lw[0] && hle_words_match(ram + phys, pc, lw, nw))
            emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_loop_simpyuv);
    }
    if (final && j->hle && (j->hleMask & 4096) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii)
    {
        u32 nw;
        const u32 *lw = cx_jit_loop_g4qskin_words(&nw);
        if (phys + nw * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys) == lw[0] && hle_words_match(ram + phys, pc, lw, nw))
            emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_loop_g4qskin);
    }
    if (final && j->hle && (j->hleMask & 65536) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii)
    {
        u32 nw;
        const u32 *lw = cx_jit_loop_mhemit_words(&nw);
        u32 k = 0;
        if (pc - 0x80000000u == phys && phys + nw * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys) == lw[0])
            for (k = 1; k < nw && cx_load_be32(ram + phys + 4 * k) == lw[k]; k++) {}
        if (k == nw && nw) emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_loop_mhemit);
    }
    if (final && j->hle && (j->hleMask & 524288) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii)
    {
        u32 nw;
        const u32 *lw = cx_jit_loop_ggsquad_words(&nw);
        if (phys + nw * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys) == lw[0] && hle_words_match(ram + phys, pc, lw, nw))
            emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_loop_ggsquad);
    }
    if (final && j->hle && (j->hleMask & 2097152) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii &&
        pc == 0x7F2EA7B0u)
    {
        u32 nw;
        const u32 *lw = cx_jit_loop_barnfind_words(0, &nw);
        if (phys >= 0x4C && phys - 0x4C + nw * 4 <= CX_RAM_SIZE && hle_words_match(ram + phys - 0x4C, pc - 0x4C, lw, nw))
            emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_loop_barnfind);
    }
    if (final && j->hle && (j->hleMask & 1048576) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii)
    {
        u32 nw, hd, v;
        const u32 *lw;
        for (v = 0; (lw = cx_jit_loop_criyuv_words(v, &nw, &hd)) != NULL; v++)
            if (pc - 0x80000000u == phys && phys >= hd && phys - hd + nw * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys) == lw[hd / 4] &&
                cx_jit_criyuv_match(ram + phys - hd, v))
            {
                emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_loop_g8syuv);
                break;
            }
    }
    if (final && j->hle && (j->hleMask & 262144) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii)
    {
        u32 nw;
        const u32 *lw = cx_jit_loop_mhskin_words(&nw);
        if (pc - 0x80000000u == phys && phys + nw * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys) == lw[0] && cx_load_be32(ram + phys + 4) == lw[1] &&
            cx_load_be32(ram + phys + 8) == lw[2])
            emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_loop_mhskin);
    }
    if (final && j->hle && (j->hleMask & 131072) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii)
    {
        u32 nw;
        const u32 *lw = cx_jit_loop_ggsbox_words(&nw);
        if (phys + nw * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys) == lw[0] && hle_words_match(ram + phys, pc, lw, nw))
            emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_loop_ggsbox);
    }
    if (final && j->hle && (j->hleMask & (8192 | 16384)) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii)
    {
        static int (*const fn[4])(CxJit *, u32, u32) = { cx_jit_hle_loop_wrwater_v, cx_jit_hle_loop_wrwater_h, cx_jit_hle_loop_wrwater_d,
                                                         cx_jit_hle_loop_wrwater_i };
        u32 first = cx_load_be32(ram + phys);
        int pass;
        for (pass = 0; pass < 4; pass++)
        {
            u32 nw;
            const u32 *lw = cx_jit_loop_wrwater_words(pass, &nw);
            if (!(j->hleMask & (pass == 3 ? 16384u : 8192u))) continue;
            if (first == lw[0] && phys + nw * 4 <= CX_RAM_SIZE && hle_words_match(ram + phys, pc, lw, nw))
            {
                emit_hle_c(g, pc, (u64)(uintptr_t)fn[pass]);
                break;
            }
        }
    }
    if (final && j->hle && g_cxDrawSkip && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) && !g_cxWii &&
        phys + 21 * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys + 12) == s_fpcDwHandler[3] && drawskip_match(ram + phys, pc))
        emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_drawskip);
    if (final && j->hle && (g_cxDrawFn || g_cxDrawFnPc) && !j->secondary && !idleLen && !cacheLoop && phys + 4 <= CX_RAM_SIZE &&
        (g_cxDrawFnPc ? pc == g_cxDrawFnPc : drawfn_match(ram, phys)))
        emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_drawskip);
    if (final && g_cxCore2On && !idleLen && !cacheLoop)
    {
        int kind = cx_core2_hook_kind(j, pc);
        if (kind == 1) emit_hle_c_ret(g, pc, (u64)(uintptr_t)cx_jit_hle_core2);
        else if (kind) emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_core2);
    }
    if (final && g_cxSplitOn && !idleLen && !cacheLoop && cx_split_hook_kind(j, pc))
        emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_split);
    if (final && g_cxPhaseN && !j->secondary && !idleLen && !cacheLoop && cx_jit_phasemark_pc(pc))
        emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_phasemark);
    if (final && g_cxSkipFn[0] && !idleLen && !cacheLoop &&
        (pc == g_cxSkipFn[0] || pc == g_cxSkipFn[1] || pc == g_cxSkipFn[2] || pc == g_cxSkipFn[3]))
        emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_skipfn);
    if (final && j->hle && (j->hleMask & 512) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) &&
        !g_cxWii && phys + 35 * 4 <= CX_RAM_SIZE && cx_load_be32(ram + phys) == s_ndJudge[0] && ndjudge_match(ram + phys, pc))
        emit_hle_c_ret(g, pc, (u64)(uintptr_t)cx_jit_hle_ndjudge);
    if (final && j->hle && (j->hleMask & 256) && !idleLen && !cacheLoop && (j->sys->cpu.msr & CX_MSR_DR) && cx_jit_std_map(j) &&
        hle_words_match(ram + phys, pc, s_mk5b564, 88))
        emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_mk5b564);
    if (rcFn) emit_hle_c(g, pc, (u64)(uintptr_t)rcFn);
    if (hleWait) emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_wait);
    if (final && g_cxWatchPc == pc && !idleLen && !cacheLoop) emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_watch);
    if (hleYield)
    {
        j->yieldBitsOff = yBits;
        j->yieldLockOff = yLock;
        j->yieldQueues = yQueues;
        emit_hle_c(g, pc, (u64)(uintptr_t)cx_jit_hle_yield);
    }
    if (hleConcat) emit_hle_concat(g, hleTable, 51);
    else if (hleM44) emit_hle_m44(g);
    else if (hlePosMtx) emit_hle_loadmtx(g, 20, 0);
    else if (hleTexMtx) emit_hle_loadmtx(g, 29, 1);
    else if (hleSplit >= 0) emit_hle_split(g, hleSplit == HLE_SPLIT_TEX ? 40 : 28, hleSplit);
    if (final) b->special = idleLen || cacheLoop || c->pos != specialPos;
    g->loopMode = final && j->loopCopy && !idleLen && !cacheLoop && !j->noChain ? 1 : 0;
    if (j->clock) { u64 tN = j->clock(); j->stats.cpTicks[final ? 1 : 0][0] += tN - tStage; tStage = tN; }
    for (;;)
    {
#if CX_JIT_WIDE
    const u32 most = s_cut ? s_cut : j->maxInsns ? j->maxInsns : CX_JIT_MAX_INSNS;
#else
    const u32 most = j->maxInsns ? j->maxInsns : CX_JIT_MAX_INSNS;
#endif
    for (n = 0; n < most && !ended; n++, o++)
    {
        u32 ipc = spc + o * 4, op;
        g->insn = n;
#if CX_JIT_WIDE
        g->note = n | 7u << 8;
#endif
        g->insnTick = g->tick;
        g->segLen[g->nSeg - 1] = o;
        if (o && !(ipc & 0xFFF)) break;
        if (g->nSlow + SLOW_PER_INSN > MAX_SLOW) break;
        if (n && c->pos + g->slowWords + INSN_WORDS > BLOCK_WORDS) break;
        if (!final || g->nSeg > 1 || n >= s_passClear)
        {
            if (g->nSeg == 1 && n && n >= idleLen && !(j->prof && j->traceFollow) && !j->noStopAtBlock && cx_jit_block_at(j, ipc, phys + n * 4)) break;
            if (j->cacheLoops > 1 && n && !idleLen && is_cache_loop(ram + sphys + o * 4, ipc, &cacheReg, &cacheStep)) break;
            if (!final && g->nSeg == 1) s_passClear = n + 1;
        }
        if (j->prof && cx_jit_prof_total(j, ipc)) g->profFrom = ipc;
        op = cx_load_be32(ram + sphys + o * 4);
        g->words[n] = op;
#if CX_JIT_WIDE
        if (g->wfOn && (!wf_keeps(op) || join_here(g, ipc)))
        {
            g->pc = ipc;
            wf_close(g);
        }
#endif
        if (g->joinsOn && g->segJoinable && n) join_label(g, ipc);
        g->insnAt[n] = c->pos;
        g->pc = ipc;
        g->insnSlow = g->nSlow;
        g->fm = g->fmBlock && ((op >> 26) >= 32 || (op >> 26) == 31 || (op >> 26) == 4) && !cx_jit_fm_learned(j, ipc);
        if (final && j->insnCount && g->icBase + n < j->insnCountCap)
        {
            ppc_li64(c, 12, (u64)(uintptr_t)&j->insnCount[g->icBase + n]);
            ppc_ld(c, 11, 0, 12);
            ppc_addi(c, 11, 11, 1);
            ppc_std(c, 11, 0, 12);
        }
        if (final && j->profBlocks && pc == j->profPc)
        {
            ppc_put(c, 0x7C0C42E6u);
            load_ptr(c, 12, (s32)JOFF(profPrev), JR_JIT);
            ppc_ld(c, 11, (s32)JOFF(profLast), JR_JIT);
            ppc_subf(c, 11, 11, 0);
            ppc_ld(c, 9, 0, 12);
            ppc_add(c, 9, 9, 11);
            ppc_std(c, 9, 0, 12);
            ppc_std(c, 0, (s32)JOFF(profLast), JR_JIT);
#if defined(CX_JIT_ABI_XBOX)
            ppc_li32u(c, 12, (u32)(uintptr_t)&j->profInsn[n]);
#else
            ppc_li64(c, 12, (u64)(uintptr_t)&j->profInsn[n]);
#endif
            store_ptr(c, 12, (s32)JOFF(profPrev), JR_JIT);
        }
        if (is_block_end(op))
        {
            int r = j->noNative ? 0 : emit_branch(g, op);
#if CX_JIT_WIDE
            if (r < 2 && op >> 26 != 16 && op >> 26 != 18 && !(op >> 26 == 19 && ((op >> 1 & 0x3FF) == 16 || (op >> 1 & 0x3FF) == 528))) g->openAt = n + 1;
#endif
            if (r == 3)
            {
                nNative++;
                g->segLeaf = g->followJoin;
                g->segJoinable = g->followJoin && g->joinsOn;
                if (g->followJoin)
                {
                    u32 t;
                    for (t = 0; t < g->nFollowJoinT; t++)
                        if (!pc_in(g->joinFwd, g->nJoinFwd, g->followJoinT[t]) && g->nJoinFwd < CX_JIT_MAX_INSNS)
                            g->joinFwd[g->nJoinFwd++] = g->followJoinT[t];
                    g->j->stats.leafJoins++;
                }
                g->followJoin = 0;
                g->segLen[g->nSeg - 1] = o + 1;
                spc = g->followPc;
                sphys = g->followPhys;
                g->segPc[g->nSeg] = spc;
                g->segPhys[g->nSeg] = sphys;
                g->segLen[g->nSeg] = 0;
                g->nSeg++;
                o = 0xFFFFFFFFu;
                continue;
            }
            if (r == 2)
            {
                nNative++;
                continue;
            }
            ended = 1;
            if (r)
            {
                u32 t;
                nNative++;
                if (j->joinResume && g->joinsOn && g->segJoinable && g->nSeg < CX_JIT_MAX_SEG && n + 2 < CX_JIT_MAX_INSNS &&
                    c->pos + g->slowWords + 2 * INSN_WORDS < BLOCK_WORDS && g->nSlow + 2 * SLOW_PER_INSN <= MAX_SLOW &&
                    (t = join_next_target(g, ipc)) != 0)
                {
                    u32 pageBase = (sphys + o * 4) & ~0xFFFu;
                    g->segLen[g->nSeg - 1] = o + 1;
                    spc = t;
                    sphys = pageBase | (t & 0xFFFu);
                    g->segPc[g->nSeg] = spc;
                    g->segPhys[g->nSeg] = sphys;
                    g->segLen[g->nSeg] = 0;
                    g->nSeg++;
                    g->segLeaf = 0;
                    o = 0xFFFFFFFFu;
                    join_resume(g, t, ram + pageBase);
                    ended = 0;
                }
                continue;
            }
            if (op == 0x44000002u && cx_jit_syscall_hle_ok(j))
                emit_interp_fn(g, (u64)(uintptr_t)cx_jit_syscall);
            else
                emit_interp(g);
            nHelper++;
            exit_branch(g, ppc_b_fwd(c));
            continue;
        }
        if (final && j->padNops)
        {
            u32 pk;
            for (pk = 0; pk < j->padNops; pk++)
                if (j->padFp) ppc_fmr(c, 10 + (pk & 3), 0);
                else ppc_nop(c);
        }
        if (j->storeFwd) fwd_pre(g, op);
        if (!j->noNative && emit_native(g, op))
        {
#if CX_JIT_WIDE
            w_after(g, op, 0);
#else
            if (g->r1hKeep) r1h_after(g, op);
#endif
            if (j->storeFwd) fwd_post(g, op);
            fc_dup(g);
            if (j->staticRegs) rc_spill(g, j->staticRegs >= 2);
            g->pending++;
            nNative++;
            if (g->stopAfter)
            {
                exit_to(g, ipc + 4);
                ended = 1;
            }
        }
        else
        {
#if CX_JIT_WIDE
            wf_close(g);
#endif
            emit_interp(g);
#if CX_JIT_WIDE
            w_after(g, op, 1);
#else
            if (g->r1hKeep) r1h_after(g, op);
#endif
            nHelper++;
        }
    }
    g->segLen[g->nSeg - 1] = o;
#if CX_JIT_WIDE
    if (!ended)
    {
        g->pc = spc + o * 4;
        wf_close(g);
        g->note = n | 7u << 8; /* the way behind the last instruction */
    }
#endif
    if (!ended) exit_to(g, spc + o * 4);
    if (g->loopMode != 3) break;
    if (j->clock) { u64 tN = j->clock(); j->stats.cpTicks[final ? 1 : 0][1] += tN - tStage; tStage = tN; }
    loopA.n = n;
    loopA.nSeg = g->nSeg;
    memcpy(loopA.segPc, g->segPc, sizeof(loopA.segPc));
    memcpy(loopA.segPhys, g->segPhys, sizeof(loopA.segPhys));
    memcpy(loopA.segLen, g->segLen, sizeof(loopA.segLen));
    g->loopHead = c->pos;
    for (k = 0; k < g->nLoopJumps; k++)
    {
        s32 off = (s32)(c->pos - g->loopJumps[k]) * 4;
        c->buf[g->loopJumps[k]] = 0x48000000u | ((u32)off & 0x03FFFFFCu);
    }
    g->nLoopJumps = 0;
    loopA.evAt = event_within(c, (s32)n, 12);
    g->rs = g->loopS;
    g->pending = 0;
    g->kmask = 0;
    g->hpGuest = -1;
#if CX_JIT_WIDE
    sym_reset(g);
#endif
    g->single = 0;
    g->nFwd = 0;
    g->lrKnown = 0;
    g->fusePc = 0;
    g->fdup = 0;
    g->fpOk = g->loopFpOk;
    g->fpscrOk = g->loopFpscrOk;
    g->lsqeOk = g->loopLsqeOk;
    g->gqrOk = g->loopGqrOk;
    g->nSeg = 1;
    g->segLen[0] = 0;
    spc = pc;
    sphys = phys;
    o = 0;
    ended = 0;
    g->loopMode = 2;
    j->stats.loopCopies++;
    }
    if (g->loopMode == 2)
    {
        ppc_patch_here(c, loopA.evAt);
        g->rs = g->loopS;
        g->pending = 0;
        exit_to(g, pc);
        n = loopA.n;
        g->nSeg = loopA.nSeg;
        memcpy(g->segPc, loopA.segPc, sizeof(loopA.segPc));
        memcpy(g->segPhys, loopA.segPhys, sizeof(loopA.segPhys));
        memcpy(g->segLen, loopA.segLen, sizeof(loopA.segLen));
    }
    g->loopMode = 0;
    g->lrKnown = 0;
    for (k = 0; k < g->nLate; k++) emit_return_point(g, g->latePc[k]);
    bodyWords = c->pos;
    if (!final)
    {
        /* all the second pass needs to know; the slow paths, exits and link data are made there only */
        if (c->overflow) return -1;
        memcpy(s_passWords, g->words, sizeof(s_passWords));
        s_passLen = n;
        s_passNSeg = g->nSeg;
        for (k = 0; k < g->nSeg; k++)
        {
            s_passSegPc[k] = g->segPc[k];
            s_passSegPhys[k] = g->segPhys[k];
            s_passSegLen[k] = g->segLen[k];
        }
        s_passBodyWords = bodyWords;
#if CX_JIT_WIDE
        s_passMore = 48 + 10 * (g->nTail + g->nJoin) + (j->codeStream ? (u32)CX_JIT_STREAM : 0);
#endif
        if (j->clock) { u64 tN = j->clock(); j->stats.cpTicks[0][2] += tN - tStage; }
        return (int)n;
    }
#if CX_JIT_WIDE
    if (apart) /* first what is run now and then */
    {
        for (k = 0; k < g->nJoin; k++)
            if (g->join[k].resolved || !way_never(g->join[k].note)) join_stub(g, &g->join[k], n);
        for (k = 0; k < g->nTail; k++)
            if (!g->tail[k].apart) tail_exit(g, &g->tail[k]);
        if (c->overflow) return -2;
        mainWords = c->pos;
        c->pos = (s_bOut - s_bMain) / 4;
        c->cap = (s_bOutEnd - s_bMain) / 4;
        g->farLinks = 0;
        for (k = 0; k < g->nJoin; k++)
            if (!g->join[k].resolved && way_never(g->join[k].note))
            {
                hint_never(c, g->join[k].at);
                join_stub(g, &g->join[k], n);
            }
        for (k = 0; k < g->nTail; k++)
            if (g->tail[k].apart)
            {
                hint_never(c, g->tail[k].at);
                tail_exit(g, &g->tail[k]);
            }
    }
    else
    {
        for (k = 0; k < g->nJoin; k++) join_stub(g, &g->join[k], n);
        for (k = 0; k < g->nTail; k++) tail_exit(g, &g->tail[k]);
    }
#else
    for (k = 0; k < g->nJoin; k++) join_stub(g, &g->join[k], n);
    for (k = 0; k < g->nTail; k++)
    {
        const Gen::TailExit *t = &g->tail[k];
        s32 off = (s32)(c->pos - t->at) * 4;
        if (off > 32767) c->overflow = 1;
        ppc_patch_here(c, t->at);
        g->rs = t->rs;
        g->pending = t->pending;
#if CX_JIT_WIDE
        g->note = t->note;
#endif
        if (t->indirect == 2) /* the block ends here, and nobody goes on from it without a look at the stack pointer */
        {
            rc_store_dirty(g, &g->rs);
            add_cycles(g, (s32)g->pending);
            ppc_li32u(c, 3, t->target);
            off = (s32)((u8 *)j->rtExitSlowR3 - (u8 *)(c->buf + c->pos));
            ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
        }
        else if (t->indirect) exit_to_reg(g, 3);
        else exit_to(g, t->target);
    }
#endif
    for (k = 0; k < g->nSlow; k++)
    {
        g->slow[k].trampAt = 0xFFFFFFFFu;
        if (g->slow[k].fm && (j->dense & CX_JIT_DENSE_FMSTUB) && j->memSize <= CX_JIT_MAX_MEM) continue;
        if (!g->slow[k].fm) ppc_patch_here(c, g->slow[k].branchAt);
        g->slow[k].trampAt = c->pos;
        ppc_put(c, 0x48000000u);
    }
    b->idle = ended && idleLen && ((g->nSeg == 1 && !idleGet && n == idleLen) ||
                                   (g->nSeg == 3 && idleGet && n == idleLen + idleGet && g->segPc[0] == pc));
    b->idleCall = b->idle && idleGet;
    if (final && b->idleCall) j->stats.idleCallLoops++;

    exitStub = (s32)c->pos;
    if ((j->dense & CX_JIT_DENSE_EXITSTUB) && !b->idle && j->exitStubAt != 0xFFFFFFFFu)
    {
        s32 at0 = (s32)(((u8 *)c->buf - j->mem) / 4), to = (s32)j->exitStubAt - at0;
        int ok = 1;
        for (k = 0; k < g->nExits && ok; k++)
        {
            u32 at = exit_at(g->exits[k]);
            s32 off = (to + exit_word(g->exits[k]) - (s32)at) * 4;
            if ((c->buf[at] >> 26) == 16 && (off < -32768 || off > 32767)) ok = 0;
        }
        if (ok) exitStub = to;
    }
    if (exitStub == (s32)c->pos)
    {
        s32 off = (s32)((u8 *)(b->idle ? j->rtExitSlow : j->rtExit) - (u8 *)(c->buf + c->pos));
        ownStub = !b->idle;
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
        off = (s32)((u8 *)(b->idle ? j->rtExitSlowR3 : j->rtExitR3) - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
#if CX_JIT_WIDE
        off = (s32)((u8 *)(b->idle ? j->rtExitSlowR3 : j->rtJumpR3) - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
#endif
    }
    for (k = 0; k < g->nPoly; k++)
    {
        Gen::LinkRec *r;
        s32 off;
        if (g->nLinkRec >= sizeof(g->linkRec) / sizeof(g->linkRec[0]))
        {
            c->overflow = 1;
            break;
        }
        ppc_patch_here(c, g->polyBne[k]);
        off = (s32)((u8 *)j->rtPolyReq - (u8 *)(c->buf + c->pos));
        ppc_put(c, 0x48000001u | ((u32)off & 0x03FFFFFCu));
        r = &g->linkRec[g->nLinkRec++];
        *r = g->linkRec[g->polyRec[k]];
#if CX_JIT_WIDE
        r->far = 0; /* cx_jit_poly_add() looks for the place of the data behind the call */
#endif
        r->at = c->pos;
        ppc_put(c, 0);
        ppc_put(c, 0);
    }
    if (checkAt != 0xFFFFFFFFu)
    {
        s32 off;
        c->buf[checkAt] |= (j->lateEvents ? 1 : n) & 0xFFFF;
        ppc_patch_here(c, evBranch);
        ppc_lis(c, 3, (s32)(s16)(pc >> 16));
        ppc_ori(c, 3, 3, pc & 0xFFFF);
#if CX_JIT_WIDE
        off = (s32)((u8 *)(j->quickAll ? j->rtExitTime : j->rtExitR3) - (u8 *)(c->buf + c->pos)); /* rtExitR3 would only find this block again */
#else
        off = (s32)((u8 *)j->rtExitR3 - (u8 *)(c->buf + c->pos));
#endif
        ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
    }
    for (k = 0; k < g->nExits; k++)
    {
        u32 at = exit_at(g->exits[k]);
        s32 off = (exitStub + exit_word(g->exits[k]) - (s32)at) * 4;
        if ((c->buf[at] >> 26) == 16)
        {
            if (off < -32768 || off > 32767) c->overflow = 1;
            c->buf[at] = (c->buf[at] & ~0xFFFCu) | ((u32)off & 0xFFFCu);
        }
        else c->buf[at] = (c->buf[at] & ~0x03FFFFFCu) | ((u32)off & 0x03FFFFFCu);
    }
    if (j->clock) { u64 tN = j->clock(); j->stats.cpTicks[final ? 1 : 0][2] += tN - tStage; tStage = tN; }
#if CX_JIT_WIDE
    if (apart && c->overflow) return -2;
#endif
    hot = *c;
    hotBuf = hot.buf;
    c->buf = (u32 *)(j->mem + j->coldUsed);
    c->pos = 0;
    c->cap = (cold_end(j) - j->coldUsed) / 4;
    c->overflow = 0;
    if (!slow_maps(g))
    {
        *c = hot;
        return -1;
    }
    for (k = 0; k < g->nSlow; k++)
    {
        Slow *s = &g->slow[k];
        CxJitSlowDesc d;
        const u32 *routine = j->rtSlow;
        u32 dkind;
#if CX_JIT_WIDE
        if (s->fm && (s->coldAt = lazy_stub(g, s)) != 0)
        {
            g_cxT2Stats.lazy += (u32)final;
            continue;
        }
        g_cxT2Stats.eager += final && s->fm;
#endif
        s->coldAt = (u32)((u8 *)(c->buf + c->pos) - j->mem) / 4;
        if (s->trampAt != 0xFFFFFFFFu)
        {
            s32 off = (s32)((u8 *)(c->buf + c->pos) - (u8 *)(hotBuf + s->trampAt));
            hotBuf[s->trampAt] = 0x48000000u | ((u32)off & 0x03FFFFFCu);
        }
        if (s->fifoFix)
        {
            const s32 o = (s32)JOFF(fpScratch);
            s32 off;
            if (s->fifoKind == FPM_STFD) ppc_stfd(c, s->fifoF0, o, JR_JIT);
            else if (s->fifoKind == FPM_STFIW)
            {
                ppc_addi(c, 6, JR_JIT, o);
                ppc_stfiwx(c, s->fifoF0, 0, 6);
            }
            else
            {
                ppc_stfs(c, s->fifoF0, o, JR_JIT);
                if (s->fifoF1) ppc_stfs(c, s->fifoF1, o + 4, JR_JIT);
            }
            ppc_lwz(c, 11, o, JR_JIT);
            ppc_stwx(c, 11, 12, 9);
            if (s->fifoSize == 8)
            {
                ppc_lwz(c, 11, o + 4, JR_JIT);
                ppc_addi(c, 6, 9, 4);
                ppc_stwx(c, 11, 12, 6);
            }
            off = (s32)((u8 *)(hotBuf + s->fifoJoin) - (u8 *)(c->buf + c->pos));
            ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
            continue;
        }
        if (s->fcmpNan)
        {
            s32 off;
            ppc_fmr(c, 1, s->fcmpA);
            ppc_fmr(c, 2, s->fcmpB);
            ppc_mr(c, 3, JR_CPU);
            ppc_li(c, 4, (s32)s->fcmpOrdered);
            call_c_kind(g, (const void *)cx_jit_fcmp_nan, 1);
            ppc_lis(c, 0, s->fcmpField ? 0x0100 : 0x1000);
            ppc_put(c, 0x7C100120u | (0u << 21) | ((0x80u >> s->fcmpField) << 12));
            off = (s32)((u8 *)(hotBuf + s->fcmpJoin) - (u8 *)(c->buf + c->pos));
            ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
            continue;
        }
#if CX_JIT_WIDE
        const int full = s->fifoFull && (j->lightIo & 2) && !j->clock && !s->leaveAfter && !memcmp(&s->atBranch, &s->atResume, sizeof(s->atBranch));
        if (s->fifoFull && !full)
#else
        if (s->fifoFull)
#endif
        {
            ppc_li(c, 0, 1);
            ppc_stw(c, 0, (s32)JOFF(gatherFull), JR_JIT);
        }
        if (final) j->stats.coldStubs++;
        if (s->l1Kind)
        {
            u32 src = s->l1Kind == 1 ? 3 : s->l1Reg, notL1, l1At = c->pos;
            s32 off;
            if (j->diag && s->l1Kind == 1)
            {
                ppc_ld(c, 4, (s32)JOFF(l1StubRuns), JR_JIT);
                ppc_addi(c, 4, 4, 1);
                ppc_std(c, 4, (s32)JOFF(l1StubRuns), JR_JIT);
            }
            ppc_rlwinm(c, 0, src, 15, 17, 31);
            ppc_cmplwi(c, 0, 0, 0xE0000000u >> 17);
            notL1 = ppc_bc_fwd(c, 4, 0, PPC_EQ);
            ppc_rlwinm(c, 4, src, 0, 15, 31);
            ppc_oris(c, 4, 4, (u32)(j->sys->bus.l1 - j->sys->bus.ram) >> 16);
            if (s->l1Kind == 2) ram_add(c, JR_HP, 4);
            off = (s32)((u8 *)(hotBuf + s->l1Join) - (u8 *)(c->buf + c->pos));
            ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
            ppc_patch_here(c, notL1);
            if (s->l1Kind == 1 && j->vmTab)
            {
                u32 notVm, nearEnd;
                ppc_rlwinm(c, 0, 3, 0, 20, 31);
                ppc_cmplwi(c, 0, 0, 0xFF8);
                nearEnd = ppc_bc_fwd(c, 12, 0, PPC_GT);
                if (j->diag)
                {
                    ppc_ld(c, 4, (s32)JOFF(vmStubRuns), JR_JIT);
                    ppc_addi(c, 4, 4, 1);
                    ppc_std(c, 4, (s32)JOFF(vmStubRuns), JR_JIT);
                }
                load_ptr(c, 4, (s32)JOFF(vmTab), JR_JIT);
                ppc_rlwinm(c, 0, 3, 22, 10, 29);
                ppc_lwzx(c, 4, 4, 0);
                if (s->l1Store)
                    ppc_rlwinm(c, 0, 4, 0, 31, 31);
                ppc_cmplwi(c, 0, s->l1Store ? 0 : 4, 0);
                notVm = ppc_bc_fwd(c, 12, 0, PPC_EQ);
                ppc_rlwimi(c, 4, 3, 0, 20, 31);
                off = (s32)((u8 *)(hotBuf + s->l1Join) - (u8 *)(c->buf + c->pos));
                ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
                ppc_patch_here(c, notVm);
                ppc_patch_here(c, nearEnd);
            }
            if (final) j->stats.coldWordsL1 += c->pos - l1At;
        }
        if (s->zeroHp && !CX_JIT_WIDE) ppc_li(c, JR_HP, 0);
#if CX_JIT_WIDE
        if (light_ok(g, s))
        {
            light_stub(g, s, hotBuf + s->resumeAt);
            if (c->overflow) break;
            continue;
        }
#endif
#if CX_JIT_WIDE
        if (s->wf)
        {
            wf_position(c);
            wf_floats(c, g, s->wfFrom, s->wfTo);
            ppc_addi(c, 9, 9, (s32)s->wfOff);
            ppc_stw(c, 9, (s32)JOFF(gatherLen), JR_JIT);
        }
        if (s->exitAfter && s->ioSize == CX_SLOW_IO_FP)
        {
            rc_store_dirty(g, &s->atBranch);
            add_cycles(g, (s32)s->pending);
            ppc_li32u(c, 3, s->pc);
            branch_to(c, j->rtFpOff, 0);
            continue;
        }
#endif
        if (s->eaReg >= 0) ppc_addi(c, 3, (u32)s->eaReg, s->eaOff);
        else if (s->eaGuest)
        {
            u32 i, r = 3;
            for (i = 0; i < RC_COUNT && s->atBranch.guest[i] != (s8)s->eaGuest; i++) {}
            if (i < RC_COUNT) r = RCH(i);
            else ppc_lwz(c, 3, rc_off((s32)s->eaGuest), JR_CPU);
            ppc_addi(c, 3, r, s->eaOff);
        }
        memset(&d, 0, sizeof(d));
        d.pc = s->pc;
        d.pending = (u16)s->pending;
        d.index = (u16)s->index;
        d.blk = (u16)(g->blk - j->blocks);
        if (s->pending > 0xFFFF || s->index > 0xFFFF || (u32)(g->blk - j->blocks) > 0xFFFF)
        {
            c->overflow = 1;
            break;
        }
        if (s->exitAfter)
        {
            dkind = CX_SLOW_EXIT;
#if CX_JIT_WIDE
            d.io = (u16)s->ioSize;
#endif
        }
        else if (s->ioLoad)
        {
            dkind = CX_SLOW_LOAD;
            d.io = (u16)(s->ioLoad | (s->ioDest << 8));
        }
        else if (s->fifoFull)
        {
            dkind = CX_SLOW_STORE;
            d.io = (u16)s->fifoSize;
#if CX_JIT_WIDE
            if (full) routine = j->rtLightFull;
#endif
        }
#if CX_JIT_WIDE
        else if (s->wf) dkind = CX_SLOW_INTERP; /* the shared routines come back behind the store, but the rest of this code counts the bytes from before it */
#endif
        else if (s->ioSize)
        {
            u32 toSlow = 0;
            dkind = CX_SLOW_STORE;
            d.io = (u16)s->ioSize;
            if (j->sharedStores) routine = j->rtStore[store_routine(s)];
            else toSlow = emit_gather_inline(c, j, s, hotBuf + s->resumeAt);
            if (s->ioFp && j->sharedStores)
            {
                if (s->ioF0 != 1) ppc_fmr(c, 1, s->ioF0);
                if (s->ioF1 && s->ioF1 != 2) ppc_fmr(c, 2, s->ioF1);
            }
            else if (s->ioFp) emit_float_words(c, s);
            else
            {
                if (s->ioHi != 8) ppc_mr(c, 8, s->ioHi);
                if (s->ioSize == 8 && s->ioLo != 10) ppc_mr(c, 10, s->ioLo);
            }
            if (!j->sharedStores) ppc_patch_here(c, toSlow);
        }
        else dkind = CX_SLOW_INTERP;
        if (s->leaveAfter && !s->exitAfter) dkind |= CX_SLOW_LEAVE;
        d.mapKind = s->map | dkind << 20;
        {
            s32 off = (s32)((u8 *)routine - (u8 *)(c->buf + c->pos));
            ppc_put(c, 0x48000001u | ((u32)off & 0x03FFFFFCu));
        }
        if (c->pos + CX_SLOW_DESC_WORDS + 1 > c->cap)
        {
            c->overflow = 1;
            break;
        }
        memcpy(c->buf + c->pos, &d, sizeof(d));
        c->pos += CX_SLOW_DESC_WORDS;
        if (final) j->stats.coldWordsDesc += CX_SLOW_DESC_WORDS;
        if ((s->fifoFull || j->fifoKeepSlow) && !j->rtSlowReload)
        {
            ppc_lwz(c, 9, (s32)JOFF(gatherLen), JR_JIT);
            load_ptr(c, 12, (s32)JOFF(gatherPtr), JR_JIT);
        }
        {
            const u32 *to = s->exitAfter ? hotBuf + exitStub : hotBuf + s->resumeAt;
            s32 off = (s32)((const u8 *)to - (const u8 *)(c->buf + c->pos));
            ppc_put(c, 0x48000000u | ((u32)off & 0x03FFFFFCu));
        }
    }
    for (k = 0; k < g->nLinkRec; k++)
    {
        Gen::LinkRec *r = &g->linkRec[k];
        u32 i;
#if CX_JIT_WIDE
        if (c->pos + CX_JIT_LINK_DATA_WORDS + 3 > c->cap)
#else
        if (c->pos & 1) ppc_put(c, 0);
        if (c->pos + CX_JIT_LINK_DATA_WORDS > c->cap)
#endif
        {
            c->overflow = 1;
            break;
        }
#if CX_JIT_WIDE
        if (r->far)
        {
            u32 *const jump = hotBuf + r->at, *const at = c->buf + c->pos;
            *jump = 0x48000000u | ((u32)(s32)((u8 *)at - (u8 *)jump) & 0x03FFFFFCu);
            at[0] = 0x48000001u | ((u32)(s32)((u8 *)j->rtLinkReq - (u8 *)at) & 0x03FFFFFCu);
            at[1] = (u32)((u8 *)(at + 3) - j->mem);
            at[2] = (u32)((u8 *)jump - j->mem);
            c->pos += 3;
        }
        else
#endif
        hotBuf[r->at] = (u32)((u8 *)(c->buf + c->pos) - j->mem);
        for (i = 0; i < CX_JIT_LINK_DATA_WORDS; i++) c->buf[c->pos++] = r->w[i];
    }
    if (j->clock) { u64 tN = j->clock(); j->stats.cpTicks[final ? 1 : 0][3] += tN - tStage; tStage = tN; }
    coldWords = c->pos;
    coldOverflow = c->overflow;
    if (final && !c->overflow)
    {
        j->stats.coldBlocks++;
        j->stats.coldWords += coldWords;
        j->stats.coldWordsLink += (u64)g->nLinkRec * CX_JIT_LINK_DATA_WORDS;
    }
    coldBuf = c->buf;
    *c = hot;
    if (coldOverflow) c->overflow = 1;
    if (c->overflow) return -1;
    if (j->clock) { u64 tN = j->clock(); j->stats.cpTicks[final ? 1 : 0][4] += tN - tStage; tStage = tN; }
    if (j->dumpFile)
    {
        FILE *f = (FILE *)j->dumpFile;
        u32 w;
        fprintf(f, "block %08X %u %llX %u %u ", pc, n, (unsigned long long)(uintptr_t)c->buf, c->pos, bodyWords);
        for (w = 0; w < n; w++) fprintf(f, "%u%c", g->insnAt[w], w + 1 == n ? ' ' : ',');
        for (w = 0; w < g->nSeg; w++) fprintf(f, "%s%08X:%u", w ? ";" : "s=", g->segPc[w], g->segLen[w]);
        fprintf(f, " cold=%u ic=%u\n", coldWords, j->insnCount ? g->icBase : 0xFFFFFFFFu);
        for (w = 0; w < n; w++) fprintf(f, "%08X%c", g->words[w], w + 1 == n ? '\n' : ' ');
        for (w = 0; w < c->pos; w++) fprintf(f, "%08X%c", c->buf[w], w + 1 == c->pos ? '\n' : ' ');
        fflush(f);
    }
    if (j->insnCount) j->insnCountNext = g->icBase + n;
    b->fpAssumed = (u32)g->fpAssumed;
    b->insns = n;
    b->firstInsns = g->segLen[0];
    b->nSeg = g->nSeg - 1;
    for (k = 1; k < g->nSeg; k++)
    {
        b->segPhys[k - 1] = g->segPhys[k];
        b->segPc[k - 1] = g->segPc[k];
        b->segInsns[k - 1] = g->segLen[k];
    }
    if (b->nSeg) j->stats.followed += b->nSeg;
    b->body = c->buf;
#if CX_JIT_WIDE
    b->entry = c->buf;
    b->fifoReg = (u8)g->fifoReg;
    b->gqrs = (u8)(g->gqrUsed ? cx_jit_t2_gqrs(j) : 255);
    cx_jit_use_new(j, b, g->openAt, s_cut, s_ways);
#endif
    if (g->nRet)
    {
        const CxGekko *cpu = &j->sys->cpu;
        u32 gen = ((cpu->msr & CX_MSR_IR) && !(cpu->ibat[pc >> CX_BAT_SHIFT] & CX_BAT_VALID))
                      ? 0xFFFFFFFFu : cx_jit_ctx(j, cpu);
        if (gen != 0xFFFFFFFFu)
            for (k = 0; k < g->nRet; k++)
            {
                CxJitRet *e = &j->retArr[(g->retPc[k] >> 2) & (CX_JIT_RET_SIZE - 1)];
                e->pc = g->retPc[k];
                e->gen = gen;
                e->host = (u64)(uintptr_t)(c->buf + g->retAt[k]);
                j->stats.retPoints++;
            }
    }
    for (k = 0; k < g->nSlow; k++)
    {
        const Slow *s = &g->slow[k];
        u32 base = (u32)((u8 *)c->buf - j->mem) / 4;
        if (!s->fm || j->fmCount >= j->fmCap) continue;
        {
            const u32 len = s->resumeAt - s->branchAt;
            j->fmTab[2 * j->fmCount] = (base + s->branchAt) | (len < CX_JIT_FM_MAX ? len : CX_JIT_FM_MAX) << CX_JIT_FM_BITS;
            j->fmTab[2 * j->fmCount + 1] = (s->trampAt != 0xFFFFFFFFu ? base + s->trampAt : s->coldAt) | s->index << CX_JIT_FM_BITS;
        }
        j->fmCount++;
    }
    if (j->flushIcache)
    {
        u64 tf = j->clock ? j->clock() : 0;
#if CX_JIT_WIDE
        if (apart)
        {
            j->flushIcache(c->buf, mainWords * 4);
            j->flushIcache(j->mem + s_bOut, c->pos * 4 - (s_bOut - s_bMain));
        }
        else
#endif
        j->flushIcache(c->buf, c->pos * 4);
        if (coldWords) j->flushIcache(coldBuf, coldWords * 4);
        if (j->clock) j->stats.ticksIcache += j->clock() - tf;
    }
    if (ownStub) j->exitStubAt = (u32)((u8 *)c->buf - j->mem) / 4 + (u32)exitStub;
#if CX_JIT_WIDE
    if (apart)
    {
        const u32 outs = c->pos * 4 - (s_bOut - s_bMain);
        g_cxT2Stats.bMains += mainWords;
        g_cxT2Stats.bOuts += outs / 4;
        s_bMain += (mainWords * 4 + 15) & ~15u;
        s_bOut += outs;
    }
    else
    {
        s_bMainEnd = 0; /* what comes now must lie behind this one */
        g_cxT2Stats.bTogether++;
        j->memUsed += (c->pos * 4 + 15) & ~15u;
    }
#else
    j->memUsed += (c->pos * 4 + 15) & ~15u;
    j->memUsed += j->gapWords * 4;
#endif
    j->coldUsed += (coldWords * 4 + 15) & ~15u;
    j->stats.codeBytes += (c->pos + coldWords) * 4;
    j->stats.blocksCompiled++;
    j->stats.nativeInsns += nNative;
    j->stats.helperInsns += nHelper;
    if (j->clock) { u64 tN = j->clock(); j->stats.cpTicks[final ? 1 : 0][5] += tN - tStage; tStage = tN; }
    return (int)n;
}

volatile int g_cxJitCompiling;

static CxJitBlock *jit_compile(CxJit *j, u32 pc, u32 phys);
CxJitBlock *cx_jit_compile(CxJit *j, u32 pc, u32 phys)
{
    CxJitBlock *b;
    void (*lock)(CxJit *, int) = g_cxJitLock;
    if (lock) lock(j, 1);
    g_cxJitCompiling = 1;
    b = jit_compile(j, pc, phys);
    g_cxJitCompiling = 0;
    if (lock) lock(j, 0);
    return b;
}

static int final_pass(CxJit *j, CxJitBlock *b, Gen *g, u32 pc, u32 phys, u32 caLen)
{
    int n = compile_pass(j, b, g, pc, phys, 1, caLen);
#if CX_JIT_WIDE
    if (n == -2) /* there is no room for it where the others are */
    {
        s_together = 1;
        n = compile_pass(j, b, g, pc, phys, 1, caLen);
        s_together = 0;
    }
#endif
    return n;
}

static CxJitBlock *jit_compile(CxJit *j, u32 pc, u32 phys)
{
    s_down = j->downCount;
#if CX_JIT_WIDE
    s_state = j->stateCr && j->hostCr0;
    s_ram8 = (u64)(uintptr_t)j->sys->bus.ram == 0x80000000u;
    s_cut = cx_jit_known_cut(pc, &s_ways);
    s_nCallSeen = 0;
#endif
    static Gen gen;
    CxJitBlock *b;
    if (j->memUsed + 32768 > j->coldBase || j->coldUsed + 65536 > cold_end(j) ||
        j->slowMapCount + 1024 > j->slowMapCap || cx_jit_ranges_full(j)) return NULL;
    b = cx_jit_new_block(j, pc, phys);
    if (!b) return NULL;
    gen.nLiveIn = 0;
    int n0, n1;
    u64 t0 = j->clock ? j->clock() : 0, t1, t2;
    s_nBackKnow = 0;
    s_backOff = 0;
    n0 = compile_pass(j, b, &gen, pc, phys, 0, 0);
    t1 = j->clock ? j->clock() : 0;
    {
        u32 caLen = n0 < 0 ? 0 : (u32)n0;
        int tries = 0;
        s_backBad = 0;
        n1 = n0 < 0 ? -1 : final_pass(j, b, &gen, pc, phys, caLen);
        for (;;)
        {
            if (n1 >= 0 && s_backBad)
            {
                if (++tries >= 2) s_backOff = 1;
                j->stats.joinKnowRetries++;
            }
            else if (n1 >= 0 && caLen && gen.caNeed && (u32)n1 <= gen.caNeed) caLen = 0;
            else break;
            s_backBad = 0;
            n1 = final_pass(j, b, &gen, pc, phys, caLen);
        }
    }
    t2 = j->clock ? j->clock() : 0;
    j->stats.ticksPass0 += t1 - t0;
    j->stats.ticksPass1 += t2 - t1;
    j->stats.compiles++;
    if (n1 < 0)
    {
        j->blockCount--;
        return NULL;
    }
    cx_jit_add_block(j, b);
    if (j->clock) j->stats.ticksAdd += j->clock() - t2;
    return b;
}
