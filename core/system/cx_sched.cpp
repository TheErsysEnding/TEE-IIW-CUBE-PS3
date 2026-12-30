// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#include "cx_sched.h"

#ifndef CX_JIT_WIDE
#define CX_JIT_WIDE 0
#endif

#if CX_JIT_WIDE
/* Events come at any time and in any order, so a branch for every comparison is guessed wrong about every other time. Times are far below 1 << 59
   (25 years) and CX_NEVER is the largest without its highest bit, too: the sign of a difference tells which one is less */
static const u64 TOP = 0x7FFFFFFFFFFFFFFFull;
typedef char TwelveEvents[CX_EV_COUNT == 12 ? 1 : -1]; /* the loops are written out */

static CX_INLINE s64 less(s64 a, s64 b)
{
    b -= a;
    return a + (b & (b >> 63));
}

static void recompute(CxScheduler *s)
{
#define T(i) (s64)(s->when[i] & TOP)
    const s64 a = less(less(less(T(11), T(9)), less(T(7), T(5))), less(T(3), T(1)));
    const s64 b = less(less(less(T(10), T(8)), less(T(6), T(4))), less(T(2), T(0)));
    const u64 m = (u64)less(a, b);
#undef T
    s->next = m == TOP ? CX_NEVER : m;
}
#else
static void recompute(CxScheduler *s)
{
    int i;
    s->next = CX_NEVER;
    for (i = 0; i < CX_EV_COUNT; i++)
        if (s->when[i] < s->next) s->next = s->when[i];
}
#endif

void cx_sched_init(CxScheduler *s)
{
    int i;
    for (i = 0; i < CX_EV_COUNT; i++) s->when[i] = CX_NEVER;
    s->next = CX_NEVER;
}

void cx_sched_set(CxScheduler *s, int ev, u64 when)
{
    s->when[ev] = when;
    recompute(s);
}

void cx_sched_cancel(CxScheduler *s, int ev)
{
    s->when[ev] = CX_NEVER;
    recompute(s);
}

#if CX_JIT_WIDE
int cx_sched_pop_due(CxScheduler *s, u64 now)
{
    s64 a, b, k, d; /* the two that come first, the number of the event in the lowest bits: of several at the same time the first one counts */
    if (s->next > now) return -1;
#define KEY(i) (s64)((s->when[i] << 4 & TOP) | (i))
#define NEXT(i) k = KEY(i); d = k - a; d &= d >> 63; a += d; k -= d; b = less(b, k);
    a = less(KEY(0), KEY(1));
    b = (s64)((u64)KEY(0) + (u64)KEY(1) - (u64)a); /* the other one; two that never come are too much for a signed sum */
    NEXT(2) NEXT(3) NEXT(4) NEXT(5) NEXT(6) NEXT(7) NEXT(8) NEXT(9) NEXT(10) NEXT(11)
#undef NEXT
#undef KEY
    if ((u64)a >> 4 > now) return -1; /* somebody had put next forward */
    s->when[a & 15] = CX_NEVER;
    b >>= 4;
    s->next = b == (s64)(TOP >> 4) ? CX_NEVER : (u64)b;
    return (int)(a & 15);
}
#else
int cx_sched_pop_due(CxScheduler *s, u64 now)
{
    int i, best = -1;
    if (s->next > now) return -1;
    for (i = 0; i < CX_EV_COUNT; i++)
        if (s->when[i] <= now && (best < 0 || s->when[i] < s->when[best])) best = i;
    if (best >= 0)
    {
        s->when[best] = CX_NEVER;
        recompute(s);
    }
    return best;
}
#endif
