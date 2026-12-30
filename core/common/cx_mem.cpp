// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#include "cx_mem.h"

#include <stdlib.h>

int g_cxLowMem;

#if defined(_XBOX)
#include <xtl.h>
#include <string.h>

static void *s_physical[16];

static void remember(void *p)
{
    int i;
    for (i = 0; i < 16; i++)
        if (!s_physical[i]) { s_physical[i] = p; return; }
}

void *cx_big_alloc(size_t bytes)
{
    const size_t mb16 = 16u << 20, kb64 = 64u << 10;
    void *p = 0;
    int i;
    for (i = 0; i < 16 && s_physical[i]; i++) {}
    if (i < 16)
    {
        if (bytes >= (8u << 20))
            p = XPhysicalAlloc((bytes + mb16 - 1) & ~(mb16 - 1), MAXULONG_PTR, mb16, PAGE_READWRITE | MEM_16MB_PAGES);
        if (!p) p = XPhysicalAlloc((bytes + kb64 - 1) & ~(kb64 - 1), MAXULONG_PTR, kb64, PAGE_READWRITE | MEM_LARGE_PAGES);
        if (p)
        {
            remember(p);
            return p;
        }
    }
    return malloc(bytes);
}

void cx_big_free(void *p)
{
    int i;
    if (!p) return;
    for (i = 0; i < 16; i++)
        if (s_physical[i] == p)
        {
            s_physical[i] = 0;
            XPhysicalFree(p);
            return;
        }
    free(p);
}

void cx_copy(void *dst, const void *src, size_t n) { XMemCpy(dst, src, n); }

static DWORD s_windowFlags;

u8 *cx_window_reserve(size_t bytes, u32 *pageKb)
{
    static const DWORD flags[2] = { MEM_LARGE_PAGES, 0 };
    int i;
    for (i = 0; i < 2; i++)
    {
        void *p = VirtualAlloc(NULL, bytes, MEM_RESERVE | flags[i], PAGE_READWRITE);
        if (p)
        {
            s_windowFlags = flags[i];
            *pageKb = flags[i] ? 64 : 4;
            return (u8 *)p;
        }
    }
    *pageKb = 0;
    return 0;
}

int cx_window_commit(u8 *at, size_t bytes)
{
    void *p = VirtualAlloc(at, bytes, MEM_COMMIT | s_windowFlags, PAGE_READWRITE);
    if (!p) return -1;
    memset(p, 0, bytes);
    return 0;
}

void cx_window_free(u8 *base, size_t) { VirtualFree(base, 0, MEM_RELEASE); }

#elif defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>

void *cx_big_alloc(size_t bytes) { return malloc(bytes); }
void cx_big_free(void *p) { free(p); }
void cx_copy(void *dst, const void *src, size_t n) { memcpy(dst, src, n); }

u8 *cx_window_reserve(size_t bytes, u32 *pageKb)
{
    void *p = VirtualAlloc(NULL, bytes, MEM_RESERVE, PAGE_READWRITE);
    *pageKb = p ? 4 : 0;
    return (u8 *)p;
}

int cx_window_commit(u8 *at, size_t bytes)
{
    void *p = VirtualAlloc(at, bytes, MEM_COMMIT, PAGE_READWRITE);
    if (!p) return -1;
    memset(p, 0, bytes);
    return 0;
}

void cx_window_free(u8 *base, size_t) { VirtualFree(base, 0, MEM_RELEASE); }

#elif defined(__linux__)

#include <string.h>
#include <sys/mman.h>

void *cx_big_alloc(size_t bytes) { return malloc(bytes); }
void cx_big_free(void *p) { free(p); }
void cx_copy(void *dst, const void *src, size_t n) { memcpy(dst, src, n); }

u8 *cx_window_reserve(size_t bytes, u32 *pageKb)
{
    void *p = mmap(0, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
    {
        *pageKb = 0;
        return 0;
    }
    *pageKb = 4;
    return (u8 *)p;
}

int cx_window_commit(u8 *at, size_t bytes)
{
    if (mprotect(at, bytes, PROT_READ | PROT_WRITE)) return -1;
    memset(at, 0, bytes);
    return 0;
}

void cx_window_free(u8 *base, size_t bytes) { munmap(base, bytes); }

#elif defined(__lv2ppu__)

#include <malloc.h>
#include <string.h>
#include <sys/memory.h>

static sys_mem_addr_t s_lv2Allocs[32];

static void remember_lv2(sys_mem_addr_t a)
{
    int i;
    for (i = 0; i < 32; i++)
        if (!s_lv2Allocs[i]) { s_lv2Allocs[i] = a; return; }
}

void *cx_big_alloc(size_t bytes)
{
    const size_t mb1 = 1u << 20;
    const size_t kb64 = 64u << 10;
    sys_mem_addr_t addr = 0;
    int i;
    for (i = 0; i < 32 && s_lv2Allocs[i]; i++) {}
    if (i < 32 && bytes >= kb64)
    {
        if (bytes >= mb1)
        {
            size_t aligned = (bytes + mb1 - 1) & ~(mb1 - 1);
            if (sysMemoryAllocate(aligned, SYS_MEMORY_PAGE_SIZE_1M, &addr) == 0 && addr)
            {
                remember_lv2(addr);
                return (void *)(uintptr_t)addr;
            }
        }
        {
            size_t aligned = (bytes + kb64 - 1) & ~(kb64 - 1);
            if (sysMemoryAllocate(aligned, SYS_MEMORY_PAGE_SIZE_64K, &addr) == 0 && addr)
            {
                remember_lv2(addr);
                return (void *)(uintptr_t)addr;
            }
        }
    }
    return memalign(128, bytes);
}

void cx_big_free(void *p)
{
    int i;
    sys_mem_addr_t addr;
    if (!p) return;
    addr = (sys_mem_addr_t)(uintptr_t)p;
    for (i = 0; i < 32; i++)
        if (s_lv2Allocs[i] == addr)
        {
            s_lv2Allocs[i] = 0;
            sysMemoryFree(addr);
            return;
        }
    free(p);
}

void cx_copy(void *dst, const void *src, size_t n) { memcpy(dst, src, n); }

/*
 * LV2 hands out address space in 256 MB segments and fixes the page size per range: 1 MB pages for the emulated RAM,
 * 64 KB pages for small windows that are mostly holes. A commit is one block of memory mapped into the range; touching
 * a hole is an access violation. LV2 reports it (system call 327) only for a range that belongs to the PPU threads alone.
 */
enum { LV2_WINDOWS = 4, LV2_WINDOW_PARTS = 40, LV2_SEGMENT = 0x10000000, LV2_PAGE_1M = 1 << 20, LV2_PAGE_64K = 64 << 10 };

struct Lv2Window
{
    sys_mem_addr_t base;
    u32 size, page, parts;
    sys_mem_addr_t twin[LV2_WINDOW_PARTS]; /* where the SPEs find the part at[] */
    u32 bytes[LV2_WINDOW_PARTS];
    sys_mem_addr_t at[LV2_WINDOW_PARTS];
    sys_mem_id_t id[LV2_WINDOW_PARTS];
};

static Lv2Window s_lv2Windows[LV2_WINDOWS];

/*
 * The full window, all the addresses a game can have, is for the fast memory of the recompiler: an access to a hole has to be reported.
 * That takes a range the SPEs cannot reach, so they get the same memory once more, in a segment of its own. LV2 has just five segments
 * left, one is for the code and the window needs four, so this one lies inside the window, where a game has nothing but the locked cache:
 *   0 and 1  RAM and hardware registers, only for threads of the PPU
 *   2        for all: the locked cache, then what the SPEs read and write, then small windows, for which no segment is left either
 *   3        only holes, only for threads of the PPU: virtual memory of some games, and addresses just below zero
 */
enum { LV2_FULL = 4, LV2_SHARED = 2 };
#define LV2_WINDOW_AT 0x80000000u /* where it should begin */
static Lv2Window *s_full;
static u32 s_sharedUsed; /* bytes of segment 2 */

static u64 lv2_page_flag(u32 page) { return page == LV2_PAGE_1M ? SYS_MEMORY_PAGE_SIZE_1M : SYS_MEMORY_PAGE_SIZE_64K; }

static Lv2Window *lv2_window_of(const u8 *p)
{
    const u32 a = (u32)(uintptr_t)p;
    Lv2Window *w = 0;
    int i;
    for (i = 0; i < LV2_WINDOWS; i++) /* a small one can lie inside the full one */
        if (s_lv2Windows[i].base && a - s_lv2Windows[i].base < s_lv2Windows[i].size && (!w || s_lv2Windows[i].size < w->size)) w = &s_lv2Windows[i];
    return w;
}

static int lv2_segments(u32 n, u32 page, u64 rights, sys_mem_addr_t *base)
{
    return sysMMapperAllocateAddress(n * LV2_SEGMENT, lv2_page_flag(page) | rights, LV2_SEGMENT, base) == 0 && *base;
}

/*
 * The three ranges of the full window. LV2 always takes the lowest free place; if they do not come out one behind the other there is no such
 * window. The very lowest place is left for the code: the window then begins at 0x80000000, and that makes an address of the game one of
 * ours as soon as its two upper bits are 10. After the first game the code has its place already: its pages are given back, the segment is not
 */
static sys_mem_addr_t lv2_full_window(void)
{
    sys_mem_addr_t code = 0, a = 0, b = 0, c = 0;
    int ok;
    if (lv2_segments(1, LV2_PAGE_1M, SYS_MEMORY_ACCESS_RIGHT_PPU_THR, &code) && code >= LV2_WINDOW_AT)
    {
        sysMMapperFreeAddress(code);
        code = 0;
    }
    ok = lv2_segments(LV2_SHARED, LV2_PAGE_1M, SYS_MEMORY_ACCESS_RIGHT_PPU_THR, &a) &&
         lv2_segments(1, LV2_PAGE_1M, SYS_MEMORY_ACCESS_RIGHT_ANY, &b) && lv2_segments(1, LV2_PAGE_1M, SYS_MEMORY_ACCESS_RIGHT_PPU_THR, &c) &&
         b == a + LV2_SHARED * LV2_SEGMENT && c == b + LV2_SEGMENT;
    if (code) sysMMapperFreeAddress(code);
    if (ok) return a;
    if (c) sysMMapperFreeAddress(c);
    if (b) sysMMapperFreeAddress(b);
    if (a) sysMMapperFreeAddress(a);
    return 0;
}

u8 *cx_window_reserve(size_t bytes, u32 *pageKb)
{
    const size_t size = (bytes + LV2_SEGMENT - 1) & ~(size_t)(LV2_SEGMENT - 1);
    const u32 page = bytes >= LV2_SEGMENT ? LV2_PAGE_1M : LV2_PAGE_64K;
    sys_mem_addr_t base = 0;
    Lv2Window *w;
    int i;
    *pageKb = 0;
    for (i = 0; i < LV2_WINDOWS && s_lv2Windows[i].base; i++) {}
    if (i == LV2_WINDOWS || !bytes || size > 0x40000000u) return 0;
    w = &s_lv2Windows[i];
    memset(w, 0, sizeof(*w));
    w->size = (u32)size;
    w->page = page;
    if (size == LV2_FULL * LV2_SEGMENT && !s_full)
    {
        base = lv2_full_window();
        if (base)
        {
            s_full = w;
            s_sharedUsed = LV2_PAGE_1M; /* the locked cache */
        }
    }
    else if (bytes < LV2_SEGMENT && s_full)
    {
        w->page = LV2_PAGE_1M;
        w->size = ((u32)bytes + LV2_PAGE_1M - 1) & ~(u32)(LV2_PAGE_1M - 1);
        if (w->size <= LV2_SEGMENT - s_sharedUsed)
        {
            base = s_full->base + LV2_SHARED * LV2_SEGMENT + s_sharedUsed;
            s_sharedUsed += w->size;
        }
    }
    else lv2_segments((u32)(size / LV2_SEGMENT), page, SYS_MEMORY_ACCESS_RIGHT_ANY, &base);
    if (!base) return 0;
    w->base = base;
    *pageKb = w->page >> 10;
    return (u8 *)(uintptr_t)base;
}

/* One more part of a window: this memory, at off */
static int lv2_map_part(Lv2Window *w, u32 off, u32 size, sys_mem_id_t id)
{
    sys_mem_id_t old;
    if (w->parts == LV2_WINDOW_PARTS || sysMMapperMapMemory(w->base + off, id, SYS_MEMORY_PROT_READ_WRITE)) return -1;
    w->at[w->parts] = w->twin[w->parts] = w->base + off;
    w->bytes[w->parts] = size;
    if (w == s_full && off < LV2_SHARED * LV2_SEGMENT)
    {
        const sys_mem_addr_t twin = w->base + LV2_SHARED * LV2_SEGMENT + s_sharedUsed;
        if (size > LV2_SEGMENT - s_sharedUsed || sysMMapperMapMemory(twin, id, SYS_MEMORY_PROT_READ_WRITE))
        {
            sysMMapperUnmapMemory(w->base + off, &old);
            return -1;
        }
        w->twin[w->parts] = twin;
        s_sharedUsed += size;
    }
    w->id[w->parts++] = id;
    return 0;
}

int cx_window_commit(u8 *at, size_t bytes)
{
    Lv2Window *w = lv2_window_of(at);
    sys_mem_id_t id = 0;
    u32 off, size;
    if (!w || !bytes) return -1;
    off = (u32)(uintptr_t)at - w->base;
    if ((off & (w->page - 1)) || bytes > w->size - off) return -1;
    size = ((u32)bytes + w->page - 1) & ~(w->page - 1);
    if (sysMMapperAllocateMemory(size, lv2_page_flag(w->page), &id)) return -1;
    if (lv2_map_part(w, off, size, id))
    {
        sysMMapperFreeMemory(id);
        return -1;
    }
    memset(at, 0, size);
    return 0;
}

/* If LV2 does not put the same page at as many places the rest gets memory of its own */
int cx_window_hollow(u8 *at, size_t bytes)
{
    Lv2Window *w = lv2_window_of(at);
    sys_mem_id_t id;
    u32 k, off, n;
    if (!w || !bytes) return -1;
    off = (u32)(uintptr_t)at - w->base;
    n = ((u32)bytes + w->page - 1) / w->page;
    if (cx_window_commit(at, w->page)) return -1;
    id = w->id[w->parts - 1];
    for (k = 1; k < n; k++)
        if (lv2_map_part(w, off + k * w->page, w->page, id)) return cx_window_commit(at + k * w->page, (n - k) * w->page);
    return 0;
}

void cx_window_free(u8 *base, size_t)
{
    Lv2Window *w = lv2_window_of(base);
    if (!w) return;
    while (w->parts)
    {
        sys_mem_id_t id = 0;
        w->parts--;
        if (w->twin[w->parts] != w->at[w->parts]) sysMMapperUnmapMemory(w->twin[w->parts], &id);
        if (!sysMMapperUnmapMemory(w->at[w->parts], &id) && (!w->parts || w->id[w->parts - 1] != w->id[w->parts])) sysMMapperFreeMemory(w->id[w->parts]);
    }
    if (w == s_full)
    {
        sysMMapperFreeAddress(w->base + (LV2_SHARED + 1) * LV2_SEGMENT);
        sysMMapperFreeAddress(w->base + LV2_SHARED * LV2_SEGMENT);
        s_full = 0;
    }
    else if (s_full && w->base - s_full->base < s_full->size)
    {
        /* one inside the full one: its place is free again if it was the last */
        if (w->base + w->size == s_full->base + LV2_SHARED * LV2_SEGMENT + s_sharedUsed) s_sharedUsed -= w->size;
        w->base = 0;
    }
    if (w->base) sysMMapperFreeAddress(w->base);
    memset(w, 0, sizeof(*w));
}

int cx_window_catch(const u8 *base, int (*report)(u32 start, void *user), void *user)
{
    if (!s_full || s_full->base != (u32)(uintptr_t)base) return -1;
    return report(s_full->base, user) || report(s_full->base + (LV2_SHARED + 1) * LV2_SEGMENT, user) ? -1 : 0;
}

u32 cx_window_twin(const void *p)
{
    const u32 a = (u32)(uintptr_t)p;
    const Lv2Window *w = s_full;
    u32 i;
    if (!w || a - w->base >= LV2_SHARED * LV2_SEGMENT) return a;
    for (i = 0; i < w->parts; i++)
        if (a - w->at[i] < w->bytes[i]) return w->twin[i] + (a - w->at[i]);
    return a;
}

#else

#include <string.h>

void *cx_big_alloc(size_t bytes) { return malloc(bytes); }
void cx_big_free(void *p) { free(p); }
void cx_copy(void *dst, const void *src, size_t n) { memcpy(dst, src, n); }

u8 *cx_window_reserve(size_t, u32 *pageKb)
{
    *pageKb = 0;
    return 0;
}
int cx_window_commit(u8 *, size_t) { return -1; }
void cx_window_free(u8 *, size_t) {}

#endif

int cx_same_words(const void *a, const void *b, unsigned bytes)
{
    const unsigned *x = (const unsigned *)a, *y = (const unsigned *)b;
    unsigned i, d = 0;
    for (i = 0; i < bytes / 4; i++) d |= x[i] ^ y[i];
    return d == 0;
}

#if !defined(__lv2ppu__)
int cx_window_hollow(u8 *at, size_t bytes) { return cx_window_commit(at, bytes); }
#endif
