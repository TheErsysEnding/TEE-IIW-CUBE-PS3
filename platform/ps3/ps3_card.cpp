// HarissaCube PS3 Port - What a GameCube game does with its memory card, in short lines for the log
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
/*
 * When a game cannot save, this shows how far it came: what it has read, erased and written, one line for each time it has used the card, and then the files that are on it and whether
 * both copies of the directory and of the block table are in order. And it tells when the game leaves an interrupt of the card without an answer, or its sound without new orders.
 */
#include "ps3_card.h"

#include <stdio.h>
#include <string.h>

#include "../../core/common/cx_endian.h"
#include "../../core/common/cx_log.h"

enum
{
    ID = 0x00, READ = 0x52, INTERRUPTS = 0x81, STATE = 0x83, CLEAR = 0x89, ERASE = 0xF1, WRITE = 0xF2, ERASE_ALL = 0xF4, NONE = 0x100, /* the commands of a card */
    BLOCK = 0x2000, PAGE = 128, LINES = 300, ROOM = 200, ASLEEP = 60 /* fields */
};

static struct
{
    u32 cmd, from, next, times; /* what goes on at the moment: this many bytes one after the other, so many times the same */
    u32 len, lines, files;      /* files: the sum of the directory that was told last */
    int used, written;
    u32 again;                  /* pages that were written once more without being erased before */
    u32 waits, mails, silent;   /* for so many fields the card waits for an answer and the sound processor for orders */
    u64 began, last;
    char text[ROOM + 48];
    u8 full[0x200000 / PAGE / 8]; /* a bit for each page that was written since it was erased */
} s_c;

static float seconds(u64 cycles) { return (float)((double)cycles / cx_hz()); }

static void line_out(void)
{
    if (s_c.len && s_c.lines < LINES)
    {
        s_c.lines++;
        CX_INFO("[card] %.1f s:%s", seconds(s_c.began), s_c.text);
    }
    s_c.len = 0;
    s_c.text[0] = 0;
}

static void part_out(void)
{
    char *t = s_c.text + s_c.len;
    const u32 n = s_c.next - s_c.from;
    switch (s_c.cmd)
    {
    case NONE: return;
    case ID: s_c.len += sprintf(t, " id"); break;
    case INTERRUPTS: s_c.len += sprintf(t, " interrupts %u", s_c.from); break;
    case READ: s_c.len += sprintf(t, " read %X+%X", s_c.from, n); break;
    case ERASE: s_c.len += sprintf(t, " erase %X", s_c.from); break;
    case WRITE: s_c.len += sprintf(t, " write %X+%X", s_c.from, n); break;
    default: s_c.len += sprintf(t, " command %X", s_c.cmd); break;
    }
    if (s_c.times > 1) s_c.len += sprintf(s_c.text + s_c.len, " x%u", s_c.times);
    s_c.cmd = NONE;
    if (s_c.len > ROOM - 40) line_out();
}

static void on_card(CxSystem *sys, int slot, u32 cmd, u32 addr, u32 bytes)
{
    if (slot) return;
    s_c.last = sys->cpu.cycles;
    if (!s_c.used || (!s_c.len && s_c.cmd == NONE)) s_c.began = s_c.last;
    s_c.used = 1;
    if (cmd == STATE || cmd == CLEAR) return; /* behind every page */
    if (cmd == ERASE || cmd == WRITE || cmd == ERASE_ALL)
    {
        const u32 page = addr / PAGE, bit = 1u << (page & 7);
        s_c.written = 1;
        if (cmd == ERASE_ALL) memset(s_c.full, 0, sizeof(s_c.full));
        else if (page / 8 + BLOCK / PAGE / 8 <= sizeof(s_c.full))
        {
            if (cmd == ERASE) memset(s_c.full + page / 8, 0, BLOCK / PAGE / 8);
            else if (s_c.full[page / 8] & bit) s_c.again++;
            else s_c.full[page / 8] |= (u8)bit;
        }
    }
    if (cmd == s_c.cmd && s_c.times == 1 && bytes && addr == s_c.next && cmd != ERASE)
    {
        s_c.next += bytes;
        return;
    }
    if (cmd == s_c.cmd && addr == s_c.from && addr + bytes == s_c.next)
    {
        s_c.times++;
        return;
    }
    part_out();
    if (!s_c.len) s_c.began = s_c.last;
    s_c.cmd = cmd;
    s_c.from = addr;
    s_c.next = addr + bytes;
    s_c.times = 1;
}

/* Both sums of a block, as the library makes them */
static int in_order(const u8 *p, u32 n, const u8 *sums)
{
    u16 sum = 0, inv = 0;
    u32 i;
    for (i = 0; i < n; i += 2)
    {
        const u16 v = cx_load_be16(p + i);
        sum = (u16)(sum + v);
        inv = (u16)(inv + (u16)~v);
    }
    if (sum == 0xFFFF) sum = 0;
    if (inv == 0xFFFF) inv = 0;
    return sum == cx_load_be16(sums) && inv == cx_load_be16(sums + 2);
}

static void files_out(const CxMemcard *m)
{
    const u8 *const d0 = m->data + BLOCK, *const d1 = d0 + BLOCK, *const t0 = d1 + BLOCK, *const t1 = t0 + BLOCK;
    const u8 *const dir = (s16)(cx_load_be16(d0 + 0x1FFA) - cx_load_be16(d1 + 0x1FFA)) < 0 ? d1 : d0;    /* the newer one */
    const u8 *const table = (s16)(cx_load_be16(t0 + 4) - cx_load_be16(t1 + 4)) < 0 ? t1 : t0;
    u32 k, i, sum = cx_load_be32(dir + 0x1FFC) ^ cx_load_be32(table);
    if (sum == s_c.files) return;
    s_c.files = sum;
    CX_INFO("[card] directory %u%s and %u%s, blocks %u%s and %u%s, %u blocks are free",
            cx_load_be16(d0 + 0x1FFA), in_order(d0, 0x1FFC, d0 + 0x1FFC) ? "" : " (WRONG)", cx_load_be16(d1 + 0x1FFA), in_order(d1, 0x1FFC, d1 + 0x1FFC) ? "" : " (WRONG)",
            cx_load_be16(t0 + 4), in_order(t0 + 4, 0x1FFC, t0) ? "" : " (WRONG)", cx_load_be16(t1 + 4), in_order(t1 + 4, 0x1FFC, t1) ? "" : " (WRONG)", cx_load_be16(table + 6));
    for (k = 0; k < 127 && s_c.lines < LINES; k++)
    {
        const u8 *e = dir + k * 64;
        char name[33], empty[24] = "";
        const char *open = cx_load_be32(e + 0x2C) == 0xFFFFFFFFu ? ", without a picture" : ""; /* the last thing a game does with a new file is to say where in it the picture is */
        u32 at = cx_load_be16(e + 0x36), n = 0, blank = 0;
        const u32 blocks = cx_load_be16(e + 0x38);
        if (e[0] == 0xFF) continue;
        for (i = 0; i < 32 && e[8 + i]; i++) name[i] = e[8 + i] >= 32 && e[8 + i] < 127 ? (char)e[8 + i] : '?';
        name[i] = 0;
        for (; at >= 5 && (at + 1) * BLOCK <= m->size && n < m->mbits * 16; at = cx_load_be16(table + 2 * at), n++) /* the blocks that belong to it */
        {
            const u32 *p = (const u32 *)(m->data + at * BLOCK);
            for (i = 0; i < BLOCK / 4 && p[i] == 0xFFFFFFFFu; i++) {}
            blank += i == BLOCK / 4;
        }
        if (blank) sprintf(empty, ", %u of them empty", blank);
        s_c.lines++;
        CX_INFO("[card]   %.6s \"%s\": %u blocks from %u%s%s%s", (const char *)e, name, blocks, cx_load_be16(e + 0x36), n == blocks && at == 0xFFFF ? "" : " (their list is WRONG)", empty, open);
    }
}

void ps3_card_begin(CxSystem *sys)
{
    memset(&s_c, 0, sizeof(s_c));
    s_c.cmd = NONE;
    g_cxCardHook = on_card;
    if (sys->exi.card[0].data) files_out(&sys->exi.card[0]);
}

/* A game that does not go on */
static void asleep(CxSystem *sys)
{
    const CxMemcard *m = &sys->exi.card[0];
    if (!m->data || !m->interruptSet || !m->interruptSwitch) s_c.waits = 0;
    else if (++s_c.waits == ASLEEP && s_c.lines < LINES)
    {
        s_c.lines++;
        CX_INFO("[card] the game does not answer the interrupt of the card (EXI %08X, PI %08X of %08X, MSR %08X, at %08X)", sys->exi.ch[0].status, sys->pi.cause, sys->pi.mask, sys->cpu.msr, sys->cpu.pc);
    }
    if (g_cxDspMails != s_c.mails || !(sys->dsp.audioControl & 0x8000))
    {
        if (s_c.silent >= ASLEEP) CX_INFO("[dsp] the game goes on with its sound after %u fields", s_c.silent);
        s_c.silent = 0;
        s_c.mails = g_cxDspMails;
    }
    else if (++s_c.silent == ASLEEP && s_c.lines < LINES)
    {
        s_c.lines++;
        CX_INFO("[dsp] the game has told the sound processor nothing for a second, so the same sound comes again and again (DSP %04X, PI %08X of %08X, MSR %08X, at %08X)",
                sys->dsp.control, sys->pi.cause, sys->pi.mask, sys->cpu.msr, sys->cpu.pc);
    }
}

void ps3_card_tell(CxSystem *sys, int now)
{
    if (!now) asleep(sys);
    if (!s_c.used || (!now && sys->cpu.cycles < s_c.last + cx_hz())) return;
    s_c.used = 0;
    part_out();
    line_out();
    if (s_c.again) CX_INFO("[card] %u pages were written once more without being erased", s_c.again);
    s_c.again = 0;
    if (s_c.written && sys->exi.card[0].data) files_out(&sys->exi.card[0]);
    s_c.written = 0;
}
