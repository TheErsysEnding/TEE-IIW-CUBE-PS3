// TEE IIW CUBE - large blocks of memory come from the system and go back to it
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
/*
 * What a game needs beside its own memory are tables of 30 MB, in blocks of up to 4 MB. With malloc() they all came out of one heap that never gives anything back but its end: a few strings that
 * are left between them are enough, and the next game does not find room for its tables there. After some games one after the other 2.5 MB were left instead of 12.
 * So every block of 128 KB or more gets its place in regions of whole megabytes (pages of that size, as those of the heap are). A region goes back to the system together with its last block.
 * Linked with --wrap, so that holds for the core and the libraries, too; what the C library asks for itself still comes from the heap.
 */
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/memory.h>
#include <unistd.h>

#include "../../core/common/cx_types.h"

enum { BIG = 128 << 10, GRAIN = 4 << 10, MB = 1 << 20, REGIONS = 64, BLOCKS = 256, MOST = 1 << 28 };

struct Region { u32 at, size, blocks; }; /* at 0: none */
struct Block { u32 at, size; };

static Region s_region[REGIONS];
static Block s_block[BLOCKS]; /* in the order of their addresses */
static u32 s_blocks;
static volatile int s_lock;

/* It is held for a moment, and whoever waits sleeps: a thread that comes first would never let the other one finish */
static void lock(void) { while (__sync_lock_test_and_set(&s_lock, 1)) usleep(50); }
static void unlock(void) { __sync_lock_release(&s_lock); }

/* The place of the first block at this address or behind it */
static u32 block_from(u32 at)
{
    u32 a = 0, b = s_blocks;
    while (a < b)
    {
        const u32 m = (a + b) / 2;
        if (s_block[m].at < at) a = m + 1;
        else b = m;
    }
    return a;
}

static u32 put(Region *r, u32 k, u32 at, u32 size)
{
    memmove(&s_block[k + 1], &s_block[k], (s_blocks - k) * sizeof(Block));
    s_blocks++;
    s_block[k].at = at;
    s_block[k].size = size;
    r->blocks++;
    return at;
}

static void *big_get(size_t n)
{
    const u32 size = (u32)((n + GRAIN - 1) & ~(size_t)(GRAIN - 1));
    u32 i, at = 0, none = REGIONS;
    if (n > MOST) return NULL;
    lock();
    for (i = 0; i < REGIONS && !at && s_blocks < BLOCKS; i++)
    {
        Region *r = &s_region[i];
        u32 k, from = r->at;
        if (!r->at)
        {
            if (none == REGIONS) none = i;
            continue;
        }
        for (k = block_from(r->at);; k++) /* the first hole that is large enough */
        {
            const u32 to = k < s_blocks && s_block[k].at < r->at + r->size ? s_block[k].at : r->at + r->size;
            if (to - from >= size)
            {
                at = put(r, k, from, size);
                break;
            }
            if (to == r->at + r->size) break;
            from = to + s_block[k].size;
        }
    }
    if (!at && none < REGIONS && s_blocks < BLOCKS)
    {
        Region *r = &s_region[none];
        sys_mem_addr_t a = 0;
        const u32 all = (size + MB - 1) & ~(u32)(MB - 1);
        if (sysMemoryAllocate(all, SYS_MEMORY_PAGE_SIZE_1M, &a) == 0 && a)
        {
            r->at = (u32)a;
            r->size = all;
            r->blocks = 0;
            at = put(r, block_from(r->at), r->at, size);
        }
    }
    unlock();
    return (void *)(uintptr_t)at;
}

/* How large is the block that begins here? 0: it is none of ours. away: it is not needed any more */
static u32 big_size(const void *p, int away)
{
    const u32 at = (u32)(uintptr_t)p;
    u32 k, size = 0;
    if (!at || (at & (GRAIN - 1)) || !s_blocks) return 0;
    lock();
    k = block_from(at);
    if (k < s_blocks && s_block[k].at == at)
    {
        size = s_block[k].size;
        if (away)
        {
            s_blocks--;
            memmove(&s_block[k], &s_block[k + 1], (s_blocks - k) * sizeof(Block));
            for (k = 0; k < REGIONS; k++)
            {
                Region *r = &s_region[k];
                if (!r->at || at - r->at >= r->size) continue;
                if (!--r->blocks)
                {
                    sysMemoryFree(r->at);
                    r->at = 0;
                }
                break;
            }
        }
    }
    unlock();
    return size;
}

extern "C"
{
void *__real_malloc(size_t n);
void *__real_calloc(size_t k, size_t n);
void *__real_realloc(void *p, size_t n);
void *__real_memalign(size_t align, size_t n);
void __real_free(void *p);

void *__wrap_malloc(size_t n)
{
    void *p = n >= BIG ? big_get(n) : NULL;
    return p ? p : __real_malloc(n);
}

void *__wrap_calloc(size_t k, size_t n)
{
    void *p = k && n && k <= MOST / n && k * n >= BIG ? big_get(k * n) : NULL;
    return p ? memset(p, 0, k * n) : __real_calloc(k, n);
}

void *__wrap_memalign(size_t align, size_t n)
{
    void *p = n >= BIG && align <= GRAIN ? big_get(n) : NULL;
    return p ? p : __real_memalign(align, n);
}

void __wrap_free(void *p)
{
    if (!big_size(p, 1)) __real_free(p);
}

void *__wrap_realloc(void *p, size_t n)
{
    const u32 big = big_size(p, 0);
    size_t had;
    void *q;
    if (!big && (!p || n < BIG)) return p ? __real_realloc(p, n) : __wrap_malloc(n);
    if (!n)
    {
        __wrap_free(p);
        return NULL;
    }
    had = big ? big : malloc_usable_size(p);
    if (big && n <= had && n > had / 2) return p;
    q = __wrap_malloc(n);
    if (!q) return NULL;
    memcpy(q, p, n < had ? n : had);
    __wrap_free(p);
    return q;
}
}
