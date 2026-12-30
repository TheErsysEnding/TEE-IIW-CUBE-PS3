// HarissaCube PS3 Port - Accesses of the generated code to addresses without memory
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_fault.h"

#include <ppu-lv2.h>
#include <string.h>
#include <sys/event_queue.h>
#include <sys/process.h>
#include <sys/thread.h>

#include "../../core/common/cx_log.h"
#include "../../core/common/cx_mem.h"
#include "../../core/jit/cx_jit.h"
#include "ps3_jit.h"

enum { FAULT_PRIORITY = 500, FAULT_STACK = 0x4000, FAULT_QUEUE = 8, HOLE_BYTES = 0x100000 };

struct FaultContext
{
    u64 gpr[32];
    u32 cr, reserved;
    u64 xer, lr, ctr, pc;
};

static sys_event_queue_t s_queue;
static sys_ppu_thread_t s_thread;
static int s_open;
static volatile u32 s_count;
static s32 s_refused; /* what LV2 said */

static s32 notify(u32 start, u64 to)
{
    lv2syscall2(327, start, to);
    return_to_user_prog(s32);
}
static int report_faults(u32 start, void *queue)
{
    const s32 rc = notify(start, *(const sys_event_queue_t *)queue);
    if (rc) CX_WARN("[ps3] LV2 does not report accesses without memory at %08X: %08X", start, (u32)rc);
    s_refused |= rc;
    return rc;
}

static s32 fault_context(sys_ppu_thread_t thread, FaultContext *context)
{
    lv2syscall2(58, thread, (u64)(uintptr_t)context);
    return_to_user_prog(s32);
}

/* Not the code of the game but the emulator itself went there: nothing to change, so the place gets memory */
static void fill_hole(u32 addr, u32 pc)
{
    CX_ERROR("[ps3] the emulator itself used %08X, where no memory is (at %08X)", addr, pc);
    if (cx_window_commit((u8 *)(uintptr_t)(addr & ~(u32)(HOLE_BYTES - 1)), HOLE_BYTES) == 0) return; /* goes with the window */
    CX_ERROR("[ps3] and there is none left to put there");
    ps3_jit_close(); /* a program that ends without giving this memory back stops the whole console */
    sysProcessExit(1);
}

static void fault_thread(void *)
{
    sys_event_t e;
    while (sysEventQueueReceive(s_queue, &e, 0) == 0)
    {
        const sys_ppu_thread_t thread = (u32)e.data_2;
        FaultContext context;
        uintptr_t to = 0;
        memset(&context, 0, sizeof(context));
        s_count = s_count + 1;
        if (fault_context(thread, &context) != 0 || !cx_jit_fault((uintptr_t)context.pc, &to)) fill_hole((u32)e.data_1, (u32)context.pc);
        else if (to != (uintptr_t)context.pc)
        {
            /* the thread goes on where it stands, not at the start of the access, so the way leads from here too */
            u32 *at = (u32 *)(uintptr_t)context.pc;
            *at = 0x48000000u | ((u32)(to - (uintptr_t)context.pc) & 0x03FFFFFCu);
            ps3_jit_flush_icache(at, 4);
        }
        sysThreadRecoverPageFault(thread);
    }
    sysThreadExit(0);
}

int ps3_fault_open(const u8 *window)
{
    sys_event_queue_attr_t attr;
    s32 rc;
    if (s_open) return 0;
    s_count = 0;
    memset(&attr, 0, sizeof(attr));
    attr.attr_protocol = SYS_EVENT_QUEUE_FIFO;
    attr.type = SYS_EVENT_QUEUE_PPU;
    rc = sysEventQueueCreate(&s_queue, &attr, SYS_EVENT_QUEUE_KEY_LOCAL, FAULT_QUEUE);
    if (rc)
    {
        CX_WARN("[ps3] no queue for accesses without memory: %08X", (u32)rc);
        return -1;
    }
    rc = sysThreadCreate(&s_thread, fault_thread, NULL, FAULT_PRIORITY, FAULT_STACK, THREAD_JOINABLE, (char *)"faults");
    if (rc)
    {
        CX_WARN("[ps3] no thread for accesses without memory: %08X", (u32)rc);
        sysEventQueueDestroy(s_queue, SYS_EVENT_QUEUE_FORCE_DESTROY);
        return -1;
    }
    s_open = 1;
    s_refused = 0;
    if (cx_window_catch(window, report_faults, &s_queue) == 0) return 0;
    if (!s_refused) CX_WARN("[ps3] the window at %08X is not the full one", (u32)(uintptr_t)window);
    ps3_fault_close();
    return -1;
}

void ps3_fault_close(void)
{
    u64 result;
    if (!s_open) return;
    s_open = 0;
    sysEventQueueDestroy(s_queue, SYS_EVENT_QUEUE_FORCE_DESTROY);
    sysThreadJoin(s_thread, &result);
}

u32 ps3_fault_count(void) { return s_count; }
