// HarissaCube PS3 Port - the graphics front end on an SPE: the queue of the main thread, its results, and the way to the PPU
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs_draw.h"
#include "gxs_fifo.h"

#include <stddef.h>
#include <sys/spu_event.h>
#include <sys/spu_thread.h>

GxsBoot g_boot ALIGNED(128);
GxsState g_gx ALIGNED(128);
GxsAsk g_ask ALIGNED(128);
u32 g_new, g_newTex;

static GxsDoor s_door ALIGNED(128);
u32 g_seen;
static u32 s_taken;               /* the mark when the PPU was done */
static u32 s_idle, s_asked;       /* ticks: nothing to do; waiting for the PPU */
static u32 s_laters, s_waited;    /* pictures that were kept for a while; ticks */

/* ---- memory ---- */

void put_word(u32 value, u32 ea, u32 tag)
{
    /*
     * Words with the same tag go one after the other, and the queue of the MFC has 16 places: when a word is used again it was sent long ago. But one
     * with another tag may still wait for a large transfer while many of these go by, so the marks of the ring have words of their own
     */
    static u32 words[2][32][4] ALIGNED(16);
    static u32 next[2];
    const u32 k = tag == TAG_COMMANDS;
    u32 *w = &words[k][next[k]++ & 31][ea >> 2 & 3];
    *w = value;
    mfc_putf(w, ea, 4, tag, 0, 0);
}

void put_bytes(const u8 *from, u32 ea, u32 bytes)
{
    static u8 stage[1024 + 16] ALIGNED(16);
    while (bytes)
    {
        /* the MFC moves 1, 2, 4 or 8 bytes inside of a quadword, or whole ones; both sides at the same place in the quadword */
        u32 off = ea & 15, n;
        if (!off && bytes >= 16) n = bytes < 1024 ? bytes & ~15u : 1024;
        else for (n = off ? off & -off : 8; n > bytes || n > 8;) n >>= 1;
        memcpy(stage + off, from, n);
        dma_put(stage + off, ea, n, TAG_MISC);
        dma_wait(1 << TAG_MISC);
        from += n;
        ea += n;
        bytes -= n;
    }
}

/* ---- the door ---- */

static u32 s_looks;
static void look(void)
{
    s_looks++;
    mfc_getllar(&s_door, g_boot.door, 0, 0);
    (void)mfc_read_atomic_status();
}
/* After look(): until somebody writes to that line. It can also end without a reason */
static void sleep_at_door(void)
{
    (void)spu_read_event_status();
    spu_write_event_ack(MFC_LLR_LOST_EVENT);
}

void ask(u32 kind, u32 parts, u32 a, u32 b, u32 c, u32 d)
{
    u32 t0;
    draw_flush();
    g_ask.seq++;
    g_ask.kind = kind;
    g_ask.arg[0] = a, g_ask.arg[1] = b, g_ask.arg[2] = c, g_ask.arg[3] = d;
    g_ask.arg[4] = g_want, g_ask.arg[5] = g_why;
    g_ask.arg[6] = s_idle, g_ask.arg[7] = s_asked, g_ask.arg[8] = g_held, g_ask.arg[9] = s_looks, g_ask.arg[10] = g_labels;
    g_ask.arg[11] = s_laters, g_ask.arg[12] = s_waited;
    g_ask.arg[13] = parts;
    rsx_give();
    if (parts) dma_put(&g_gx, g_boot.state, parts == PART_ALL ? (u32)sizeof(g_gx) : (u32)offsetof(GxsState, cp), TAG_MISC);
    if (g_want) dma_put(&g_work, g_boot.work, sizeof(g_work), TAG_MISC);
    g_rsx.touched = (g_rsx.mark != s_taken ? GXS_TOUCHED_REGISTERS : 0) | g_touched;
    if (g_boot.debug & GXS_DEBUG_TOUCHED) g_rsx.touched = GXS_TOUCHED_REGISTERS | GXS_TOUCHED_CONSTANTS | GXS_TOUCHED_PROGRAMS;
    dma_put(&g_rsx, g_boot.rsx, sizeof(g_rsx), TAG_MISC);
    mfc_putb(&g_ask, g_boot.ask, sizeof(g_ask), TAG_MISC, 0, 0);
    dma_wait(1 << TAG_MISC);
    if (parts) /* these are only what is new */
    {
        g_gx.commands = g_gx.primitives = g_gx.vertices = g_gx.lists = g_gx.listBytes = g_gx.retries = g_gx.finishes = g_gx.copies = g_gx.pictures = 0;
    }
    t0 = spu_read_decrementer();
    (void)spu_thread_throw_event((u8)g_boot.eventPort, kind, g_ask.seq);
    for (;;)
    {
        look();
        if (s_door.answer == g_ask.seq) break;
        sleep_at_door();
    }
    s_asked += t0 - spu_read_decrementer();
    dma_get(&g_rsx, g_boot.rsx, sizeof(g_rsx), TAG_MISC);
    dma_get(&g_ask, g_boot.ask, sizeof(g_ask), TAG_MISC);
    dma_wait(1 << TAG_MISC);
    rsx_take();
    s_taken = g_rsx.mark;
    tex_learn(g_want >> 8 & 0xFF);
    draw_forget(g_rsx.touched);
}

/* ---- the registers of the GX ---- */

/* The main thread wants to see them, and it may change them before it goes on */
static void registers_store(void)
{
    fifo_leave();
    ask(GXS_ASK_STORE, PART_ALL, 0, 0, 0, 0);
    fifo_forget();
    g_seen = 0;
}

void registers_load(void)
{
    ask(GXS_ASK_LOAD, PART_NONE, 0, 0, 0, 0);
    dma_get(&g_gx, g_boot.state, sizeof(g_gx), TAG_MISC);
    dma_wait(1 << TAG_MISC);
    parse_begin();
    draw_loaded();
    g_seen = 1;
}

/* ---- a picture that is to be shown ---- */

/*
 * The PPU can only show it when the change to the one before is done, and that may take as long as the RSX needs for that picture, and then until the
 * screen begins anew. It would sleep until then, this program would wait for it, and the game for this program. So the record is kept while the commands
 * behind it are read, and the PPU is asked when the RSX has passed the last change. Whatever could make a difference for the picture calls later_now() first
 */
enum { TICKS_US = 80, LATER_MOST = 100000 * TICKS_US };
#ifndef LATER_LOOK
#define LATER_LOOK (50 * TICKS_US) /* from one look to the next one */
#endif
static struct { u32 there, arg, since, looked; } s_later;

/* Has the RSX passed it? If it takes far too long, the PPU has a look at what is wrong */
static int later_can(void)
{
    s_later.looked = spu_read_decrementer();
    return rsx_passed(g_rsx.flip) || g_rsx.dead || s_later.since - s_later.looked > LATER_MOST;
}

void later_now(void)
{
    u32 t0;
    if (OFTEN(!s_later.there)) return;
    t0 = spu_read_decrementer();
    if (!later_can())
    {
        draw_flush();
        rsx_publish();
        do
        {
            while (s_later.looked - spu_read_decrementer() < 20 * TICKS_US) {}
        } while (!later_can());
        g_held += t0 - spu_read_decrementer();
    }
    s_later.there = 0;
    s_waited += s_later.since - spu_read_decrementer();
    ask(GXS_ASK_SPECIAL, g_seen ? PART_PIXEL : PART_NONE, GXS_RECORD_CALL, s_later.arg, 0, 0);
}

void later_look(void)
{
    if (OFTEN(!s_later.there) || s_later.looked - spu_read_decrementer() < LATER_LOOK) return;
    if (later_can()) later_now();
}

/* ---- the queue ---- */

static void special(u32 kind, u32 arg)
{
    later_now();
    if (kind == GXS_RECORD_CALL && (g_boot.does & GXS_DOES_LATER))
    {
        s_later.since = spu_read_decrementer();
        s_later.arg = arg;
        s_later.there = 1;
        if (later_can()) later_now();
        else s_laters++;
    }
    else if (kind != GXS_RECORD_SYNC) ask(GXS_ASK_SPECIAL, g_seen ? PART_PIXEL : PART_NONE, kind, arg, 0, 0);
    else if (g_seen) registers_store();
}

/* Nothing to do. After look() */
static void rest(void)
{
    const u32 t0 = spu_read_decrementer();
    if (!s_later.there) sleep_at_door();
    else
    {
        /* nobody tells when the RSX has got there */
        while (!spu_readchcnt(SPU_RdEventStat) && t0 - spu_read_decrementer() < LATER_LOOK) {}
        if (spu_readchcnt(SPU_RdEventStat)) sleep_at_door();
        later_look();
    }
    s_idle += t0 - spu_read_decrementer();
}

int main(uint64_t boot, uint64_t a, uint64_t b, uint64_t c)
{
    (void)a, (void)b, (void)c;
    spu_write_decrementer(0xFFFFFFFFu);
    spu_write_event_mask(MFC_LLR_LOST_EVENT);
    dma_get(&g_boot, (u32)boot, sizeof(g_boot), TAG_MISC);
    dma_wait(1 << TAG_MISC);
    dma_get(&g_rsx, g_boot.rsx, sizeof(g_rsx), TAG_MISC);
    dma_wait(1 << TAG_MISC);
    rsx_take();
    s_taken = g_rsx.mark;
    draw_begin();
    fifo_begin();
    for (;;)
    {
        look();
        if (s_door.wr != g_rd)
        {
            const u32 wr = s_door.wr; /* every question looks at the door again, and then there may be more */
            u32 kind, arg;
            fifo_run(wr);
            if (fifo_special(wr, &kind, &arg)) special(kind, arg);
            fifo_told();
            continue;
        }
        rsx_publish();
        if (s_door.quit) break;
        rest();
    }
    later_now();
    if (g_seen) registers_store();
    ask(GXS_ASK_QUIT, PART_NONE, 0, 0, 0, 0);
    spu_thread_exit(0);
    return 0;
}
