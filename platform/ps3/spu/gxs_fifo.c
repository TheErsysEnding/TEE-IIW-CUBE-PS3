// HarissaCube PS3 Port - the graphics front end on an SPE: the queue of the main thread, and what it gets back
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "gxs_draw.h"
#include "gxs_fifo.h"

/*
 * The queue holds records: four words, then their bytes. A game that writes little at a time makes thousands of them in a field, and most
 * commands begin in one and end in the next. So the bytes of all that are there are put together first, and the parser sees them as one piece.
 * What the main thread gets back belongs to single records all the same: a token or a finish ends the piece where its record ends.
 */
enum
{
    RECORD_WRAP = 0, RECORD_CHUNK = 1, RECORD_SPECIAL = 2, QUEUE = 1024, /* as in cx_gpu.cpp */
    WINDOW = 4096, HALF = WINDOW / 2, /* so much of the queue is here */
    ROOM = 4096,                      /* commands at a time, without the start of one from before */
    CHUNKS = 64, CLEAR = 32,          /* results that are set to 0 at once */
    TICKS_REPORT = 80 * 50            /* so long somebody may wait for a record that is done, about 50 us */
};

u32 g_rd;

static u8 s_window[WINDOW] ALIGNED(128);    /* the queue at its place modulo the size of this */
static u32 s_there, s_coming;               /* up to here it was asked for; one bit for each half that has not arrived */

static u8 s_room[COMMAND_LIMIT + ROOM + 16] ALIGNED(128);
static Stream s_fifo;

static struct { const u8 *end; u32 seq, rd; } s_chunk[CHUNKS]; /* the ones that end in the room */
static u32 s_chunks, s_first;               /* and the first of them that is not reported */
static u32 s_part, s_partSeq, s_partRd;     /* bytes of a record that are not in the room yet */
static const u8 *s_end;                     /* of the room, when the parser is to stop before it */

static struct { u32 finishes, tokens, token, tokenInt; } s_out;
static u32 s_evWr, s_told, s_when;          /* as far as the main thread knows the queue is read, and since when */

static u32 s_stageBytes, s_staged, s_whole; /* a command that is too long for the room: bytes of it in the stage, and how many it has */

/* ---- the window ---- */

static void ahead(u32 wr)
{
    const u32 end = wr >= g_rd ? wr : g_boot.queueBytes, most = (g_rd & ~(HALF - 1u)) + WINDOW, to = most < end ? most : end;
    while (s_there < to)
    {
        const u32 half = s_there / HALF & 1, next = (s_there & ~(HALF - 1u)) + HALF, n = (next < to ? next : to) - s_there;
        dma_get(s_window + (s_there & (WINDOW - 1)), g_boot.queue + s_there, n, TAG_IN + half);
        s_coming |= 1 << half;
        s_there += n;
    }
}

/* This place of the queue, as far as the end of its half */
static inline const V *queue_at(u32 at)
{
    const u32 half = at / HALF & 1;
    if (SELDOM(s_coming >> half & 1))
    {
        dma_wait(1u << (TAG_IN + half));
        s_coming &= ~(1u << half);
    }
    return (const V *)(s_window + (at & (WINDOW - 1)));
}

/* It begins again at 0. What was asked for behind its end must not come into the window later on */
static void queue_wrap(void)
{
    dma_wait(3u << TAG_IN);
    s_coming = 0;
    g_rd = s_there = 0;
}

/* ---- results ---- */

/* The table of the results is empty except for records with something in them: the places far ahead are emptied in time */
static void clear_results(u32 seq)
{
    static const V zero[CLEAR * 20 / 16] = { { 0 } };
    u32 ea = g_boot.res + ((seq + CLEAR) & (QUEUE - 1)) * 20, bytes = CLEAR * 20;
    for (; ea & 15; ea += 4, bytes -= 4) put_word(0, ea, TAG_WORDS);
    mfc_putf((void *)zero, ea, bytes & ~15u, TAG_WORDS, 0, 0);
    for (ea += bytes & ~15u, bytes &= 15; bytes; ea += 4, bytes -= 4) put_word(0, ea, TAG_WORDS);
}

/* What the commands of this record have brought up */
static void results(u32 seq)
{
    const u32 res = g_boot.res + (seq & (QUEUE - 1)) * 20;
    put_word(s_out.finishes, res, TAG_WORDS);
    put_word(s_out.tokens, res + 4, TAG_WORDS);
    put_word(s_out.token, res + 8, TAG_WORDS);
    put_word(s_out.tokenInt, res + 12, TAG_WORDS);
    put_word(seq, g_boot.evSeq + (s_evWr & (QUEUE - 1)) * 4, TAG_WORDS);
    put_word(++s_evWr, g_boot.evWr, TAG_WORDS);
    s_out.finishes = s_out.tokens = s_out.token = s_out.tokenInt = 0;
}

/* Everything up to the end of this one is done */
static void report(u32 k)
{
    out_settle(); /* after this the game may write other things to where the vertices are */
    put_word(s_chunk[k].seq, g_boot.done, TAG_WORDS);
    put_word(s_told = s_chunk[k].rd, g_boot.rd, TAG_WORDS);
    s_first = k + 1;
    s_when = spu_read_decrementer();
}

/* Something that takes its time was done: the main thread may wait for a record that is over by now, although it did not have to */
void fifo_passed(void)
{
    u32 k = s_first;
    later_look();
    if (s_end || k == s_chunks || s_chunk[k].end > s_fifo.p) return;
    if (s_when - spu_read_decrementer() < TICKS_REPORT) return;
    while (k + 1 < s_chunks && s_chunk[k + 1].end <= s_fifo.p) k++;
    report(k);
}

/* The parser goes no further than to the end of the record with a token or a finish in it: somebody may wait for that */
static void stop_there(const u8 *at)
{
    u32 k = s_first;
    if (s_end) return;
    while (k < s_chunks && s_chunk[k].end < at) k++;
    if (k == s_chunks) return; /* its end has not been read yet: pull() looks again */
    s_end = s_fifo.end;
    s_fifo.end = s_chunk[k].end;
    s_first = k;
}

/* The game will read pixels of the EFB when it hears of this one: the PPU has the RSX put them into RAM */
static void pixels(u32 token)
{
    u32 i;
    if (OFTEN(!g_rsx.tokens[0])) return;
    for (i = 0; i < GXS_TOKENS; i++)
        if (g_rsx.tokens[i] == token)
        {
            ask(GXS_ASK_SPECIAL, PART_NONE, GXS_RECORD_TOKEN, token, 0, 0);
            return;
        }
}

void fifo_finish(const u8 *end, u32 inList)
{
    s_out.finishes++;
    stop_there(inList ? s_fifo.p : end);
    pixels(GXS_TOKEN_DONE);
}

void fifo_token(const u8 *end, u32 inList, u32 token, u32 interrupt)
{
    s_out.tokens++;
    s_out.token = token;
    s_out.tokenInt |= interrupt;
    stop_there(inList ? s_fifo.p : end);
    if (interrupt) pixels(GXS_TOKEN | token);
}

/* ---- from the window into the room ---- */

/* As many bytes as there are, behind what is left there */
static void pull(u32 wr)
{
    const u32 rest = (u32)(s_fifo.end - s_fifo.p);
    u8 *to = s_room + COMMAND_LIMIT, *const full = to + ROOM;
    out_settle(); /* the vertices of draws are still looked at here */
    if (rest && s_fifo.p != to - rest) memmove(to - rest, s_fifo.p, rest);
    s_fifo.p = to - rest;
    s_chunks = s_first = 0;
    while (s_chunks < CHUNKS && to < full)
    {
        u32 n;
        if (!s_part)
        {
            const u32 *head;
            if (g_rd == wr) break;
            ahead(wr);
            head = (const u32 *)queue_at(g_rd);
            if (head[0] == RECORD_WRAP)
            {
                queue_wrap();
                continue;
            }
            if (head[0] != RECORD_CHUNK) break;
            s_part = head[1];
            s_partSeq = head[2];
            s_partRd = g_rd + ((16 + head[1] + 15) & ~15u);
            if (!(s_partSeq & (CLEAR - 1))) clear_results(s_partSeq);
            g_rd += 16;
        }
        ahead(wr);
        n = HALF - (g_rd & (HALF - 1));
        if (n > (u32)(full - to)) n = full - to;
        if (n >= s_part) n = s_part;
        else if (!(n &= ~15u)) break; /* g_rd is always the start of a quadword */
        if (n)
        {
            const V *from = queue_at(g_rd), *const end = from + ((n + 15) >> 4);
            if (OFTEN(!((u32)to & 15)))
            {
                V *q = (V *)to;
                for (; from < end; from++) *q++ = *from; /* up to 15 bytes more than there are */
            }
            else memcpy(to, from, n);
        }
        to += n;
        s_part -= n;
        if (s_part) g_rd += n;
        else
        {
            g_rd = s_partRd;
            s_chunk[s_chunks].end = to;
            s_chunk[s_chunks].seq = s_partSeq;
            s_chunk[s_chunks++].rd = s_partRd;
        }
    }
    s_fifo.end = to;
    s_end = 0;
    if (SELDOM(s_out.finishes | s_out.tokens)) stop_there(s_fifo.p); /* in the record that had begun: the first one now */
}

/* ---- the stage: commands in one piece for the PPU, and those that are too long for the local store ---- */

static void stage_room(u32 bytes)
{
    if (bytes <= s_stageBytes) return;
    ask(GXS_ASK_STAGE, PART_NONE, bytes, s_staged, 0, 0);
    g_boot.stage = g_ask.answer[0];
    s_stageBytes = g_ask.answer[1];
}

static void stage_add(u32 bytes)
{
    put_bytes(s_fifo.p, g_boot.stage + s_staged, bytes);
    s_staged += bytes;
    s_fifo.p += bytes;
}

/* What is left is the start of a command. Is it one that never fits into the room? */
static void stage_begin(void)
{
    const u32 rest = (u32)(s_fifo.end - s_fifo.p);
    const u32 bytes = rest < 3 ? 0 : draw_bytes(word_at(s_fifo.p));
    if (bytes <= COMMAND_LIMIT) return;
    s_whole = bytes;
    stage_room(bytes);
    stage_add(rest);
}

/* 0: there is still more to come */
static int stage_go_on(void)
{
    const u32 have = (u32)(s_fifo.end - s_fifo.p), n = s_whole - s_staged;
    stage_add(n < have ? n : have);
    if (s_staged < s_whole) return 0;
    {
        static u32 first[4] ALIGNED(16);
        dma_get(first, g_boot.stage, 16, TAG_MISC);
        dma_wait(1 << TAG_MISC);
        g_gx.vertices += first[0] >> 8 & 0xFFFF;
    }
    g_gx.primitives++;
    g_gx.commands++;
    s_staged = 0;
    g_why |= GXS_WHY_LONG;
    ask(GXS_ASK_COMMAND, PART_ALL, GXS_AT_STAGE, 0, s_whole, 0);
    return 1;
}

/* ---- interface ---- */

/* Everything up to the next record that is no commands; wr: so much of the queue is filled */
void fifo_run(u32 wr)
{
    for (;;)
    {
        pull(wr);
        if (!s_chunks && s_fifo.end == s_room + COMMAND_LIMIT) return;
        if (SELDOM(!g_seen)) registers_load();
        for (;;)
        {
            if (!s_staged || stage_go_on())
            {
                parse(&s_fifo, 0);
                if (s_fifo.p != s_fifo.end) stage_begin();
            }
            if (!s_end) break;
            results(s_chunk[s_first].seq);
            report(s_first);
            s_fifo.end = s_end;
            s_end = 0;
        }
        /* a token that came up since then belongs to a record that goes on, not to these */
        if (s_first < s_chunks) report(s_chunks - 1);
        later_look();
    }
}

/* The next record after fifo_run(), if it is not commands. It counts as read */
int fifo_special(u32 wr, u32 *kind, u32 *arg)
{
    const u32 *head;
    if (g_rd == wr) return 0;
    ahead(wr);
    head = (const u32 *)queue_at(g_rd);
    *kind = head[2];
    *arg = head[3];
    g_rd += (16 + head[1] + 15) & ~15u;
    return 1;
}

void fifo_told(void)
{
    if (g_rd != s_told) put_word(s_told = g_rd, g_boot.rd, TAG_WORDS);
}

void fifo_begin(void)
{
    g_rd = s_there = s_told = g_boot.start;
    s_stageBytes = g_boot.stageBytes;
    s_evWr = g_boot.evStart;
    s_fifo.p = s_fifo.end = s_room + COMMAND_LIMIT;
    s_fifo.most = COMMAND_LIMIT;
}

void fifo_leave(void)
{
    const u32 n = (u32)(s_fifo.end - s_fifo.p);
    if (n) stage_add(n);
    g_gx.pending = s_staged;
}

void fifo_forget(void)
{
    s_fifo.p = s_fifo.end;
    s_staged = 0;
    g_gx.pending = 0;
}
