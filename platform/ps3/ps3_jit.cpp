// HarissaCube PS3 Port - JIT Memory & Icache Management
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_jit.h"

#include <ppu-lv2.h>
#include <stdio.h>
#include <string.h>
#include <sys/thread.h>
#include <unistd.h>

#include "../../core/common/cx_log.h"
#include "../../core/jit/cx_ppc_emit.h"

#define ALL_BYTES (PS3_JIT_BYTES + PS3_JIT_LOADER_BYTES)

/*
 * Calls code that has just been written. In ELFv1 a pointer to a function points to a descriptor: { code, toc, env }. The compiler does not know that the call reads it, and leaves out
 * filling it in, if nothing else says that it is read: that is what the empty asm is for.
 */
static u32 call_code(const void *code, u32 a)
{
    u64 opd[3];
    u32 (*fn)(u32);
    const void *p = (const void *)opd;
    opd[0] = (u64)(uintptr_t)code;
    opd[1] = opd[2] = 0;
    memcpy(&fn, &p, sizeof(fn));
    __asm__ __volatile__("" : "+r"(fn) : "m"(opd) : "memory");
    return fn(a);
}

#ifdef PS3_JIT_RPCS3
/* RPCS3 protects the text, but runs code from this segment (.jitc / hdr_jit in lv2_jit.ld). A real console does not. */
static u32 s_jitMem[ALL_BYTES / 4] __attribute__((section(".jitc"), aligned(4096)));

int   ps3_jit_open(void) { return 0; }
void  ps3_jit_close(void) {}
void *ps3_jit_code_mem(void) { return s_jitMem; }

#else
/*
 * 1. The end of our own text. LV2 only runs code from the text of a program and does not let a program write there. But Cobra, Mamba and HEN map the text of every program they load
 * writable as well, all of it, also what is not in the file. So the memory for the code is part of the text (.jit_text in lv2_jit.ld). It is there from the start to the end and needs
 * not be given back.
 */
__asm__(".section .jit_text,\"ax\",@nobits\n"
        ".balign 65536\n"
        ".globl g_jitText\n"
        "g_jitText:\n"
        ".space 34603008\n"
        ".previous\n");
extern "C" u32 g_jitText[];
static_assert(ALL_BYTES == 34603008u, "as much as .jit_text has");

#define TRY_FILE "/dev_hdd0/game/" PS3_APPID "/USRDIR/code_test" /* there while the test runs: when it is still there at the next start, the test has ended the program */
enum { TRY_VERSION = 1 }; /* of the test */
#define TRY_WAIT 5000                                            /* milliseconds */

enum { RIGHT_WRITE = 0x40000, RIGHT_READ = 0x80000 };

struct PageAttribute
{
    u64 right, access;
    u32 size, pad;
};

/* The macros below load registers one after the other: a call among their arguments would overwrite the ones already set. */
static s32 page_attribute(u32 at, PageAttribute *a)
{
    lv2syscall2(351, at, (u64)(uintptr_t)a);
    return_to_user_prog(s32);
}

static u32 page_right(const void *at, u32 *size)
{
    PageAttribute a;
    memset(&a, 0, sizeof(a));
    if (page_attribute((u32)(uintptr_t)at, &a) != 0) a.right = 0;
    if (size) *size = a.size;
    return (u32)a.right;
}

static u32 free_kb(void)
{
    struct { u32 total, available; } m = { 0, 0 };
    lv2syscall1(352, (u64)(uintptr_t)&m);
    return m.available >> 10;
}

/* PS3MAPI: functions of Cobra behind system call 8 */
#define SC_COBRA                   8
#define COBRA_PS3MAPI              0x7777
#define PS3MAPI_GET_CORE_VERSION   0x0011
#define PS3MAPI_PROC_PAGE_ALLOCATE 0x0033
#define PS3MAPI_PROC_PAGE_FREE     0x0034

/* Codes of the kernel. The first one is not a number of bytes: with any other value the whole console stops. */
#define PAGE_SIZE_1MB 0x400
#define PAGE_FLAGS    0x2F

enum { WAY_UNKNOWN, WAY_TEXT, WAY_PAGES, WAY_NONE };
static int s_way;
static u64 s_pages[2]; /* WAY_PAGES: the address in this program and the one in the kernel; both are needed to give the pages back */
static const u32 s_constant[4] = { 0x54454531u, 0x49495731u, 0x43554245u, 1u }; /* stands where nobody may write */

static u64 process_id(void)
{
    lv2syscall0(1);
    return_to_user_prog(u64);
}

/* without Cobra system call 8 does something else or nothing, and what comes back is no version */
static u32 ps3mapi_version(void)
{
    u32 v;
    lv2syscall2(SC_COBRA, COBRA_PS3MAPI, PS3MAPI_GET_CORE_VERSION);
    v = (u32)p1;
    return v >= 0x0100 && v <= 0x0FFF ? v : 0;
}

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

static volatile u32 s_tried; /* how many of the small functions gave the right answer */
static volatile int s_tryEnds;

static u32 run_add(u32 *at, u32 add, u32 to)
{
    CxPpcCode c;
    c.buf = at;
    c.pos = 0;
    c.cap = 8;
    c.overflow = 0;
    ppc_addi(&c, 3, 3, (s32)add);
    ppc_blr(&c);
    ps3_jit_flush_icache(at, c.pos * 4u);
    return call_code(at, to);
}

static void try_thread(void *)
{
    static const u32 where[4] = { 0, ALL_BYTES / 2, PS3_JIT_BYTES, ALL_BYTES - 128 };
    u32 k;
    for (k = 0; k < 8; k++) /* every place twice, with other code */
        if (run_add(g_jitText + where[k & 3] / 4, 100 + k, 7) == 107 + k) s_tried = s_tried + 1;
    s_tryEnds = 1;
    sysThreadExit(0);
}

/* 0: the end of the text can be written and runs */
static int text_open(void)
{
    sys_ppu_thread_t thread;
    u32 k, size = 0;
    const u32 first = page_right(g_jitText, &size), last = page_right(g_jitText + ALL_BYTES / 4 - 1, NULL), fixed = page_right(s_constant, NULL), api = ps3mapi_version();
    char now[32], was[32];
    FILE *f;
    CX_INFO("[ps3] code: the text ends at %08X, rights %X and %X, pages %X; constants %X; PS3MAPI %X", (u32)(uintptr_t)g_jitText + ALL_BYTES, first, last, size, fixed, api);
    if (first != RIGHT_WRITE || last != RIGHT_WRITE) return -1;
    if (fixed == RIGHT_WRITE && !api) return -1; /* Everything can be written: that is Mamba or, without PS3MAPI, RPCS3, which says so but does not do it */
    /* What the test was made with is written down: with other firmware, or another version of the test, it is worth another one */
    snprintf(now, sizeof(now), "%d %X %X", TRY_VERSION, api, size);
    f = fopen(TRY_FILE, "rb");
    if (f)
    {
        was[fread(was, 1, sizeof(was) - 1, f)] = 0;
        fclose(f);
        if (!strcmp(was, now))
        {
            CX_WARN("[ps3] code: the last test in the text did not end, so no other one. To try it again remove %s", TRY_FILE);
            return -1;
        }
    }
    f = fopen(TRY_FILE, "wb");
    if (f)
    {
        fputs(now, f);
        fclose(f);
    }
    s_tried = 0;
    s_tryEnds = 0;
    if (sysThreadCreate(&thread, try_thread, NULL, 1000, 0x4000, THREAD_JOINABLE, (char *)"hc_try") != 0)
    {
        remove(TRY_FILE);
        return -1;
    }
    for (k = 0; k < TRY_WAIT && !s_tryEnds; k++) usleep(1000);
    if (!s_tryEnds)
    {
        CX_WARN("[ps3] code: the test in the text does not end");
        return -1;
    }
    sysThreadJoin(thread, NULL);
    remove(TRY_FILE);
    if (s_tried == 8) return 0;
    CX_WARN("[ps3] code: only %u of 8 in the text ran", s_tried);
    return -1;
}

/*
 * 2. Pages that PS3MAPI makes, if the text cannot be used. HEN has this call too, but gives the memory away again at once: the next one who asks for memory gets the same, and both write
 * into it. Then what is free does not become less, and nothing here may be touched or given back.
 */
static int pages_open(void)
{
    const u32 before = free_kb();
    u32 now;
    if (!ps3mapi_version()) return -1;
    if (pages_allocate(process_id()) != 0) s_pages[0] = 0;
    if (!s_pages[0]) return -1;
    now = free_kb();
    CX_INFO("[ps3] code: PS3MAPI gives %08X, %u KB free before, %u now", (u32)s_pages[0], before, now);
    if (now + ALL_BYTES / 1024 <= before) return 0;
    s_pages[0] = s_pages[1] = 0;
    s_way = WAY_NONE;
    return -1;
}

int ps3_jit_open(void)
{
    if (s_way == WAY_UNKNOWN && text_open() == 0) s_way = WAY_TEXT;
    if (s_way == WAY_TEXT || s_pages[0]) return 0;
    if (s_way == WAY_NONE) return -1;
    s_way = WAY_PAGES;
    return pages_open();
}

void ps3_jit_close(void)
{
    if (s_pages[0]) pages_free(process_id());
    s_pages[0] = s_pages[1] = 0;
}

void *ps3_jit_code_mem(void) { return s_way == WAY_TEXT ? (void *)g_jitText : (void *)(uintptr_t)s_pages[0]; }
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

int ps3_jit_selftest(char *report, size_t size)
{
    CxPpcCode c;
    u32 r1, r2, *mem;

    if (ps3_jit_open() != 0)
    {
        snprintf(report, size, "PPC64 JIT: no memory that can run code (needs Cobra or HEN)");
        return 0;
    }
    mem = (u32 *)ps3_jit_code_mem();

    c.buf = mem;
    c.pos = 0;
    c.cap = 64;
    c.overflow = 0;
    ppc_mulli(&c, 3, 3, 3);
    ppc_addi(&c, 3, 3, 42);
    ppc_blr(&c);
    ps3_jit_flush_icache(mem, c.pos * 4u);
    r1 = call_code(mem, 5);

    c.pos = 0;
    ppc_mulli(&c, 3, 3, 3);
    ppc_addi(&c, 3, 3, 43);
    ppc_blr(&c);
    ps3_jit_flush_icache(mem, c.pos * 4u);
    r2 = call_code(mem, 5);
    ps3_jit_close();

    snprintf(report, size, "PPC64 JIT: %u then %u (expected 57, 58)", r1, r2);
    return (r1 == 57 && r2 == 58) ? 1 : 0;
}
