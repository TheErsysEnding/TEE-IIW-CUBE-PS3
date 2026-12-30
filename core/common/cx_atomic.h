// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_ATOMIC_H
#define CX_ATOMIC_H

#include "cx_types.h"

#if defined(_XBOX)
#include <ppcintrinsics.h>
#define cx_lwsync() __lwsync()
#define cx_sync() __sync()
#elif defined(__lv2ppu__)
#define cx_lwsync() __asm__ __volatile__("lwsync" ::: "memory")
#define cx_sync() __asm__ __volatile__("sync" ::: "memory")
#elif defined(_MSC_VER)
#include <intrin.h>
#define cx_lwsync() _ReadWriteBarrier()
#define cx_sync() _mm_mfence()
#else
#define cx_lwsync() __sync_synchronize()
#define cx_sync() __sync_synchronize()
#endif

#if defined(_XBOX)
#define cx_zero_line128(p) __dcbz128(0, (void *)(p))
#elif defined(__lv2ppu__)
#define cx_zero_line128(p) __asm__ __volatile__("dcbz 0, %0" :: "r"((void *)(p)) : "memory")
#else
#include <string.h>
#define cx_zero_line128(p) memset((void *)(p), 0, 128)
#endif

/* For a number one thread writes and another one reads. Who reads it with cx_load_acquire() also sees everything that was
   written before the cx_store_release(); cx_load_relaxed() promises nothing but the number. */
#if defined(__GNUC__) && !defined(__lv2ppu__)
static CX_INLINE u32 cx_load_relaxed(const volatile u32 *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
static CX_INLINE u32 cx_load_acquire(const volatile u32 *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static CX_INLINE void cx_store_release(volatile u32 *p, u32 v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
#else
static CX_INLINE u32 cx_load_relaxed(const volatile u32 *p) { return *p; }
static CX_INLINE u32 cx_load_acquire(const volatile u32 *p)
{
    u32 v = *p;
    cx_lwsync();
    return v;
}
static CX_INLINE void cx_store_release(volatile u32 *p, u32 v)
{
    cx_lwsync();
    *p = v;
}
#endif

#endif
