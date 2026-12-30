// HarissaCube PS3 Port - The SPE for the graphics front end: its thread, and how it rings for the PPU
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_gxs.h"
#include "ps3_spe.h"

#include <string.h>
#include <sys/event_queue.h>
#include <sys/spu.h>
#include <lv2/spu.h>

#include "../../core/common/cx_log.h"
#include "spu/gxs_shared.h"

extern "C" const uint8_t gxs_elf[];

enum
{
    PRIORITY = 99, /* before the pool: the picture waits for this one */
    EVENTS = 32    /* there is never more than one that matters */
};

static sysSpuImage s_image;
static sys_spu_group_t s_group;
static sys_event_queue_t s_events;

u32 ps3_gxs_ea(const void *p, u32, u32) { return (u32)(uintptr_t)p; }

int ps3_gxs_spe_start(u32 boot)
{
    sysSpuThreadGroupAttribute group;
    sysSpuThreadAttribute attr;
    sysSpuThreadArgument arg;
    sys_event_queue_attr_t queue;
    sys_spu_thread_t thread;
    s32 r;
    /* a group only runs when there is an SPE for each of its threads: with six of them the pool and this one would take turns */
    if (ps3_spe_count() > SPE_WORKERS - 1)
    {
        CX_WARN("[gxs] the pool has all SPEs");
        return -1;
    }
    memset(&queue, 0, sizeof(queue));
    queue.attr_protocol = SYS_EVENT_QUEUE_FIFO;
    queue.type = SYS_EVENT_QUEUE_PPU;
    memcpy(queue.name, "hc_gxs", 7);
    r = sysEventQueueCreate(&s_events, &queue, SYS_EVENT_QUEUE_KEY_LOCAL, EVENTS);
    if (r)
    {
        CX_WARN("[gxs] sysEventQueueCreate: 0x%08X", (u32)r);
        return -2;
    }
    r = sysSpuImageImport(&s_image, gxs_elf, 0);
    if (r)
    {
        CX_WARN("[gxs] sysSpuImageImport: 0x%08X", (u32)r);
        sysEventQueueDestroy(s_events, SYS_EVENT_QUEUE_FORCE_DESTROY);
        return -3;
    }
    sysSpuThreadGroupAttributeInitialize(group);
    sysSpuThreadGroupAttributeName(group, "hc_gxs");
    r = sysSpuThreadGroupCreate(&s_group, 1, PRIORITY, &group);
    if (r)
    {
        CX_WARN("[gxs] sysSpuThreadGroupCreate: 0x%08X", (u32)r);
        sysSpuImageClose(&s_image);
        sysEventQueueDestroy(s_events, SYS_EVENT_QUEUE_FORCE_DESTROY);
        return -4;
    }
    sysSpuThreadAttributeInitialize(attr);
    sysSpuThreadAttributeName(attr, "hc_gxs");
    sysSpuThreadArgumentInitialize(arg);
    arg.arg0 = boot;
    r = sysSpuThreadInitialize(&thread, s_group, 0, &s_image, &attr, &arg);
    if (!r) r = sysSpuThreadConnectEvent(thread, s_events, SPU_THREAD_EVENT_USER, GXS_EVENT_PORT);
    if (!r) r = sysSpuThreadGroupStart(s_group);
    if (r)
    {
        CX_WARN("[gxs] no thread: 0x%08X", (u32)r);
        sysSpuThreadGroupDestroy(s_group);
        sysSpuImageClose(&s_image);
        sysEventQueueDestroy(s_events, SYS_EVENT_QUEUE_FORCE_DESTROY);
        return -5;
    }
    return 0;
}

void ps3_gxs_spe_stop(int kill)
{
    u32 cause = 0, status = 0;
    if (kill) sysSpuThreadGroupTerminate(s_group, 1);
    sysSpuThreadGroupJoin(s_group, &cause, &status);
    sysSpuThreadGroupDestroy(s_group);
    sysSpuImageClose(&s_image);
    sysEventQueueDestroy(s_events, SYS_EVENT_QUEUE_FORCE_DESTROY);
}

void ps3_gxs_spe_wait(u32 us)
{
    sys_event_t event;
    sysEventQueueReceive(s_events, &event, us);
}
