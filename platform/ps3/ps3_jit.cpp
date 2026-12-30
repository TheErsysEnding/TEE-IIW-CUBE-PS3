// HarissaCube PS3 Port - JIT Memory & Icache Management
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_jit.h"

#include <ppu-lv2.h>
#include <stdio.h>
#include <string.h>

#include "../../core/jit/cx_ppc_emit.h"

#define ALL_BYTES (PS3_JIT_BYTES + PS3_JIT_LOADER_BYTES)

#ifdef PS3_JIT_RPCS3
/* RPCS3 has no PS3MAPI, but runs code from this segment (.jitc / hdr_jit in lv2_jit.ld). A real console does not. */
static u32 s_jitMem[ALL_BYTES / 4] __attribute__((section(".jitc"), aligned(4096)));

int   ps3_jit_open(void) { return 0; }
void  ps3_jit_close(void) {}
void *ps3_jit_code_mem(void) { return s_jitMem; }

#else
/* PS3MAPI: functions of Cobra behind system call 8 */
#define SC_COBRA                   8
#define COBRA_PS3MAPI              0x7777
#define PS3MAPI_GET_CORE_VERSION   0x0011
#define PS3MAPI_PROC_PAGE_ALLOCATE 0x0033
#define PS3MAPI_PROC_PAGE_FREE     0x0034

/* Codes of the kernel. The first one is not a number of bytes: with any other value the whole console stops. */
#define PAGE_SIZE_1MB 0x400
#define PAGE_FLAGS    0x2F

static u64 s_pages[2]; /* the address in this program and the one in the kernel; both are needed to give the pages back */

static u64 process_id(void)
{
    lv2syscall0(1);
    return_to_user_prog(u64);
}

static u32 ps3mapi_version(void)
{
    lv2syscall2(SC_COBRA, COBRA_PS3MAPI, PS3MAPI_GET_CORE_VERSION);
    return_to_user_prog(u32);
}

/* The macros below load registers one after the other: a call among their arguments would overwrite the ones already set. */
static s32 pages_allocate(u64 pid)
{
    lv2syscall8(SC_COBRA, COBRA_PS3MAPI, PS3MAPI_PROC_PAGE_ALLOCATE, pid, ALL_BYTES, PAGE_SIZE_1MB, PAGE_FLAGS, 1, (u64)(uintptr_t)s_pages);
    return_to_user_prog(s32);
}

static s32 pages_free(u64 pid)
{
    lv2syscall5(SC_COBRA, COBRA_PS3MAPI, PS3MAPI_PROC_PAGE_FREE, pid, PAGE_FLAGS, (u64)(uintptr_t)s_pages);
    return_to_user_prog(s32);
}

int ps3_jit_open(void)
{
    u32 version;
    if (s_pages[0]) return 0;
    /* without Cobra system call 8 does something else or nothing, and what comes back is no version */
    version = ps3mapi_version();
    if (version < 0x0100 || version > 0x0FFF) return -1;
    if (pages_allocate(process_id()) != 0) s_pages[0] = 0;
    return s_pages[0] ? 0 : -1;
}

void ps3_jit_close(void)
{
    if (s_pages[0]) pages_free(process_id());
    s_pages[0] = s_pages[1] = 0;
}

void *ps3_jit_code_mem(void) { return (void *)(uintptr_t)s_pages[0]; }
#endif

void *ps3_jit_loader_mem(void) { return (u8 *)ps3_jit_code_mem() + PS3_JIT_BYTES; }

void ps3_jit_flush_icache(void *addr, u32 size)
{
    uintptr_t start = (uintptr_t)addr & ~(uintptr_t)127u;
    uintptr_t end   = (uintptr_t)addr + (uintptr_t)size;
    uintptr_t p;

    for (p = start; p < end; p += 128u)
        __asm__ __volatile__("dcbst 0, %0" :: "r"(p) : "memory");

    __asm__ __volatile__("sync" ::: "memory");

    for (p = start; p < end; p += 128u)
        __asm__ __volatile__("icbi 0, %0" :: "r"(p) : "memory");

    __asm__ __volatile__("isync" ::: "memory");
}

typedef u32 (*Ps3JitTestFn)(u32 a);

int ps3_jit_selftest(char *report, size_t size)
{
    CxPpcCode c;
    u64 opd[3];
    Ps3JitTestFn fn;
    u32 r1, r2, *mem;

    if (ps3_jit_open() != 0)
    {
        snprintf(report, size, "PPC64 JIT: no memory that can run code (needs Cobra)");
        return 0;
    }
    mem = (u32 *)ps3_jit_code_mem();

    c.buf = mem;
    c.pos = 0;
    c.cap = 64;
    c.overflow = 0;

    /* ELFv1 function descriptor (OPD): { code_entry, toc=0, env=0 } */
    opd[0] = (u64)(uintptr_t)mem;
    opd[1] = 0;
    opd[2] = 0;
    {
        void *opdPtr = (void *)opd;
        memcpy(&fn, &opdPtr, sizeof(fn));
    }

    ppc_mulli(&c, 3, 3, 3);
    ppc_addi(&c, 3, 3, 42);
    ppc_blr(&c);
    ps3_jit_flush_icache(mem, c.pos * 4u);
    r1 = fn(5);

    c.pos = 0;
    ppc_mulli(&c, 3, 3, 3);
    ppc_addi(&c, 3, 3, 43);
    ppc_blr(&c);
    ps3_jit_flush_icache(mem, c.pos * 4u);
    r2 = fn(5);
    ps3_jit_close();

    snprintf(report, size, "PPC64 JIT: %u then %u (expected 57, 58)", r1, r2);
    return (r1 == 57 && r2 == 58) ? 1 : 0;
}
