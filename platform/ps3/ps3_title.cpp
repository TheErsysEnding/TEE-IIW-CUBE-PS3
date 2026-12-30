// HarissaCube PS3 Port - The number and the name of a game, from its disc
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_library.h"
#include <string.h>
#include "../../core/disc/cx_disc.h"
#include "../../core/disc/cx_gc_disc.h"
#include "../../core/disc/cx_wii_disc.h"

static void letter(std::string &s, u32 c)
{
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    if (c < 32 || (c == ' ' && (s.empty() || s[s.size() - 1] == ' '))) return;
    if (c < 0x80) s += (char)c;
    else if (c < 0x800) { s += (char)(0xC0 | c >> 6); s += (char)(0x80 | (c & 63)); }
    else { s += (char)(0xE0 | c >> 12); s += (char)(0x80 | (c >> 6 & 63)); s += (char)(0x80 | (c & 63)); }
}

/* Only if there is a letter in our font for all of it: a Japanese name stays the one of the file */
static int take(MenuGame *g, std::string s)
{
    while (!s.empty() && s[s.size() - 1] == ' ') s.erase(s.size() - 1);
    if (s.size() < 2 || !ui_knows(s.c_str())) return 0;
    g->title = s;
    return 1;
}

static int take_bytes(MenuGame *g, const u8 *p, u32 most)
{
    std::string s;
    u32 i;
    for (i = 0; i < most && p[i]; i++) letter(s, p[i]);
    return take(g, s);
}

/* The file with the banner of the game holds its name as the console shows it */
static int gc_banner(MenuGame *g, CxDisc *d)
{
    CxGcHeader h;
    CxGcFst fst;
    CxGcFile f;
    u8 b[0x60];
    int ok = 0;
    if (cx_gc_read_header(d, &h) || cx_gc_fst_load(d, &h, &fst)) return 0;
    if (cx_gc_fst_find(&fst, "opening.bnr", &f) >= 0 && !f.isDir && f.size >= 0x1960 && !cx_disc_read(d, f.offset, b, 4) && !memcmp(b, "BNR", 3) &&
        !cx_disc_read(d, (u64)f.offset + 0x1820, b, sizeof(b)))
        ok = take_bytes(g, b + 0x40, 0x20) || take_bytes(g, b, 0x20);
    cx_gc_fst_free(&fst);
    return ok;
}

static int wii_banner(MenuGame *g, CxDisc *d)
{
    CxWiiPart p[16];
    const int n = cx_wii_partitions(d, p, 16);
    int i, ok = 0;
    for (i = 0; i < n && !ok; i++)
    {
        CxDisc *part;
        CxWiiHeader h;
        CxGcFst fst;
        u64 at = 0;
        u32 size = 0, k, to;
        static u8 b[0x600];
        if (p[i].type != CX_WII_PART_GAME || (part = cx_wii_open_partition(d, &p[i])) == NULL) continue;
        if (!cx_wii_read_header(part, &h) && !cx_wii_fst_load(part, &h, &fst))
        {
            if (cx_wii_fst_find(&fst, "opening.bnr", &at, &size) >= 0 && size >= sizeof(b) && !cx_disc_read(part, at, b, sizeof(b)))
                for (to = 0x40; to <= 0x80 && !ok; to += 0x40)
                    if (!memcmp(b + to, "IMET", 4))
                    {
                        /* ten languages with two lines of 21 letters each. The second is English */
                        const u8 *e = b + to + 0x1C + 84;
                        std::string s;
                        for (k = 0; k < 42; k++)
                        {
                            const u32 c = (u32)e[k * 2] << 8 | e[k * 2 + 1];
                            if (k == 21) letter(s, ' ');
                            if (c) letter(s, c);
                            else if (k < 21) k = 20;
                            else break;
                        }
                        ok = take(g, s);
                    }
            cx_gc_fst_free(&fst);
        }
        cx_disc_close(part);
    }
    return ok;
}

void lib_read_disc(MenuGame *g)
{
    char err[256] = "";
    u8 boot[0x60];
    int i;
    CxDisc *d = cx_disc_open(g->path.c_str(), err, sizeof(err));
    g->known = -1;
    if (!d) return;
    if (!cx_disc_read(d, 0, boot, sizeof(boot)))
    {
        g->known = 1;
        g->wii = cx_disc_is_wii(d);
        memset(g->id, 0, sizeof(g->id));
        for (i = 0; i < 6 && ((boot[i] >= '0' && boot[i] <= '9') || (boot[i] >= 'A' && boot[i] <= 'Z')); i++) g->id[i] = (char)boot[i];
        if (i < 6) g->id[0] = 0;
        if (!(g->wii ? wii_banner(g, d) : gc_banner(g, d))) take_bytes(g, boot + 0x20, 0x40);
    }
    cx_disc_close(d);
}
