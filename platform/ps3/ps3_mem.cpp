// HarissaCube PS3 Port - Copying and filling memory on the PPU
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
//
// The C library of the PS3 copies byte by byte as soon as one of the two addresses is not a multiple of 8, and that is what most
// copies here look like (commands, vertices, pieces of sectors). It fills memory 8 bytes at a time, and the recompiler empties 17 KB
// twice for every block of code. The functions below take its place in the whole program.
#include <stddef.h>
#include <stdint.h>

/* the compiler is not to turn the loops below into calls of memcpy */
#pragma GCC optimize ("no-tree-loop-distribute-patterns")

typedef unsigned char u8v __attribute__((vector_size(16), may_alias));
typedef uint32_t      u32a __attribute__((may_alias));

#if defined(__ALTIVEC__)
static inline u8v shift_of(const uint8_t *s) { return (u8v)__builtin_altivec_lvsl(0, (void *)s); }
static inline u8v join(u8v a, u8v b, u8v shift) { return (u8v)__builtin_altivec_vperm_4si((__vector int)a, (__vector int)b, (__vector unsigned char)shift); }
#else   /* the same for the test on the PC */
static inline u8v shift_of(const uint8_t *s)
{
    const uint8_t o = (uintptr_t)s & 15;
    const u8v at = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 }, by = { o, o, o, o, o, o, o, o, o, o, o, o, o, o, o, o };
    return at + by;
}
static inline u8v join(u8v a, u8v b, u8v shift) { return __builtin_shuffle(a, b, shift); }
#endif

/* Fewer than 16 bytes, upwards */
static inline void few(uint8_t *d, const uint8_t *s, size_t n)
{
    if (!(((uintptr_t)d | (uintptr_t)s) & 3))
        for (; n >= 4; n -= 4, d += 4, s += 4) *(u32a *)d = *(const u32a *)s;
    for (; n; n--) *d++ = *s++;
}

/* Upwards; also right where the two overlap and the target is the lower one: every step reads all it needs before it writes */
static inline void upwards(uint8_t *d, const uint8_t *s, size_t n)
{
    if (n >= 16)
    {
        const size_t head = (0 - (uintptr_t)d) & 15;
        const u8v *p;
        u8v *q;
        few(d, s, head);
        d += head;
        s += head;
        n -= head;
        q = (u8v *)d;
        p = (const u8v *)((uintptr_t)s & ~(uintptr_t)15);
        d += n & ~(size_t)15;
        s += n & ~(size_t)15;
        if (!((uintptr_t)s & 15))
        {
            for (; n >= 64; n -= 64, p += 4, q += 4)
            {
                const u8v a = p[0], b = p[1], c = p[2], e = p[3];
                __builtin_prefetch((const uint8_t *)p + 512);
                q[0] = a;
                q[1] = b;
                q[2] = c;
                q[3] = e;
            }
            for (; n >= 16; n -= 16) *q++ = *p++;
        }
        else if (n >= 16)
        {
            /* the block that holds the last byte of a step is the last one that is read: never past the end of the source */
            const u8v shift = shift_of(s);
            u8v last = *p++;
            for (; n >= 64; n -= 64, p += 4, q += 4)
            {
                const u8v a = p[0], b = p[1], c = p[2], e = p[3];
                __builtin_prefetch((const uint8_t *)p + 512);
                q[0] = join(last, a, shift);
                q[1] = join(a, b, shift);
                q[2] = join(b, c, shift);
                q[3] = join(c, e, shift);
                last = e;
            }
            for (; n >= 16; n -= 16)
            {
                const u8v a = *p++;
                *q++ = join(last, a, shift);
                last = a;
            }
        }
    }
    few(d, s, n);
}

extern "C" void *memcpy(void *__restrict d, const void *__restrict s, size_t n)
{
    upwards((uint8_t *)d, (const uint8_t *)s, n);
    return d;
}

extern "C" void *memmove(void *to, const void *from, size_t n)
{
    uint8_t *d = (uint8_t *)to;
    const uint8_t *s = (const uint8_t *)from;
    if ((uintptr_t)d - (uintptr_t)s >= n) upwards(d, s, n);
    else
    {
        d += n;
        s += n;
        if (!(((uintptr_t)d | (uintptr_t)s) & 3))
            for (; n >= 4; n -= 4)
            {
                d -= 4;
                s -= 4;
                *(u32a *)d = *(const u32a *)s;
            }
        for (; n; n--) *--d = *--s;
    }
    return to;
}

extern "C" void *memset(void *to, int value, size_t n)
{
    const uint8_t v = (uint8_t)value;
    uint8_t *d = (uint8_t *)to;
    if (n >= 32)
    {
        u8v all = { 0 };
        const uint32_t word = v * 0x01010101u;
        u8v *q;
        if (v) all = (u8v){ v, v, v, v, v, v, v, v, v, v, v, v, v, v, v, v };
        for (; (uintptr_t)d & 3; n--) *d++ = v;
        for (; (uintptr_t)d & 15; n -= 4, d += 4) *(u32a *)d = word;
        q = (u8v *)d;
        d += n & ~(size_t)15;
        for (; n >= 64; n -= 64, q += 4) q[0] = q[1] = q[2] = q[3] = all;
        for (; n >= 16; n -= 16) *q++ = all;
    }
    for (; n; n--) *d++ = v;
    return to;
}
