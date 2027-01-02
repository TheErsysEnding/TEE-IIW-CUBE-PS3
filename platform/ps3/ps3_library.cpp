// HarissaCube PS3 Port - The games on the drives, their names and covers, and what the owner has set
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_library.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <algorithm>
#include <map>

#include <ppu-lv2.h>
#include <ppu-asm.h>
#include <lv2/sysfs.h>
#include <sys/file.h>
#include <sys/memory.h>
#include <sys/systime.h>
#include <sysmodule/sysmodule.h>
#include <sysutil/sysutil.h>
#include <pngdec/pngdec.h>
#include <jpgdec/jpgdec.h>

#include "../../core/common/cx_log.h"
#include "../../core/hw/cx_padmap.h"
#include "../../core/system/cx_profile.h"

#define SET_FILE "/dev_hdd0/game/" PS3_APPID "/USRDIR/settings.txt"
#define GAME_FILE "/dev_hdd0/game/" PS3_APPID "/USRDIR/games.txt"

/* ---- files. With system calls, see log_open() in main.cpp */
static u64 file_size(const std::string &path)
{
    sysFSStat st;
    memset(&st, 0, sizeof(st));
    return sysLv2FsStat(path.c_str(), &st) == 0 && !(st.st_mode & 0040000) ? (u64)st.st_size : 0;
}

/* With a zero behind it. NULL if there is none or if it is larger than most; free() it */
static u8 *file_read(const std::string &path, u32 most, u32 *size)
{
    const u64 n = file_size(path);
    u64 got = 0;
    s32 fd = -1;
    u8 *p;
    if (!n || n > most || (p = (u8 *)memalign(16, (size_t)n + 1)) == NULL) return NULL;
    if (sysLv2FsOpen(path.c_str(), SYS_O_RDONLY, &fd, 0, NULL, 0) == 0)
    {
        if (sysLv2FsRead(fd, p, n, &got) != 0) got = 0;
        sysLv2FsClose(fd);
    }
    p[got] = 0;
    *size = (u32)got;
    if (got == n) return p;
    free(p);
    return NULL;
}

static void file_write(const char *path, const std::string &s)
{
    s32 fd = -1;
    u64 n = 0;
    if (sysLv2FsOpen(path, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &fd, 0666, NULL, 0) != 0) return;
    sysLv2FsWrite(fd, s.data(), s.size(), &n);
    sysLv2FsClose(fd);
}

/* ---- what is kept: a line for each setting; and for each game its size, when it was played, Wii or not, number, how its remote is held (-1: as the game wants it), path, name */
struct Kept { u64 bytes; u32 played; char id[8]; int wii, hold; std::string title; };
static std::map<std::string, Kept> s_kept;
static std::string s_setWas, s_gamesWas;

static struct { const char *name; int MenuSet::*at; int count; } const SETS[] = {
    { "shape", &MenuSet::shape, 3 }, { "fps", &MenuSet::fps, 2 }, { "volume", &MenuSet::volume, 6 }, { "tilt", &MenuSet::tilt, 6 },
    { "shake", &MenuSet::shake, 2 }, { "cpu", &MenuSet::cpu, 3 }, { "draw", &MenuSet::draw, 2 },
    { "language", &MenuSet::language, 7 }
};

void lib_load(Menu *m)
{
    u32 size, i;
    char *p, *line, *next;
    p = (char *)file_read(SET_FILE, 65536, &size);
    for (line = p; line && *line; line = next)
    {
        char name[16];
        int v;
        if ((next = strchr(line, '\n')) != NULL) *next++ = 0;
        if (sscanf(line, "%15s %d", name, &v) == 2)
            for (i = 0; i < CX_ARRAY_COUNT(SETS); i++)
                if (!strcmp(SETS[i].name, name) && v >= 0 && v < SETS[i].count) m->set.*SETS[i].at = v;
        if (!next) break;
    }
    free(p);
    p = (char *)file_read(GAME_FILE, 4 << 20, &size);
    for (line = p; line && *line; line = next)
    {
        Kept k;
        unsigned long long bytes = 0;
        unsigned played = 0;
        char id[8] = "", *path, *title;
        int wii = 0, hold = -1;
        if ((next = strchr(line, '\n')) != NULL) *next++ = 0;
        if ((path = strchr(line, '\t')) != NULL && (title = strchr(path + 1, '\t')) != NULL)
        {
            *path++ = *title++ = 0;
            if (sscanf(line, "%llu %u %d %7s %d", &bytes, &played, &wii, id, &hold) >= 4)
            {
                k.bytes = bytes;
                k.played = played;
                k.wii = wii != 0;
                k.hold = hold;
                memset(k.id, 0, sizeof(k.id));
                if (id[0] != '-') strcpy(k.id, id);
                k.title = title;
                s_kept[path] = k;
            }
        }
        if (!next) break;
    }
    free(p);
}

void lib_save(Menu *m)
{
    std::map<std::string, Kept>::const_iterator it;
    std::string s;
    char t[96];
    u32 i;
    for (i = 0; i < CX_ARRAY_COUNT(SETS); i++)
    {
        snprintf(t, sizeof(t), "%s %d\n", SETS[i].name, m->set.*SETS[i].at);
        s += t;
    }
    if (s != s_setWas) file_write(SET_FILE, s);
    s_setWas = s;
    for (i = 0; i < m->games.size(); i++)
    {
        const MenuGame &g = m->games[i];
        Kept k;
        if (g.known <= 0) continue;
        k.bytes = g.bytes;
        k.played = g.played;
        k.wii = g.wii;
        k.hold = g.hold;
        memcpy(k.id, g.id, sizeof(k.id));
        k.title = g.title;
        s_kept[g.path] = k; /* one on a drive that is not there now stays known */
    }
    s.clear();
    for (it = s_kept.begin(); it != s_kept.end(); ++it)
    {
        snprintf(t, sizeof(t), "%llu %u %d %s %d\t", (unsigned long long)it->second.bytes, it->second.played, it->second.wii, it->second.id[0] ? it->second.id : "-", it->second.hold);
        s += t + it->first + "\t" + it->second.title + "\n";
    }
    if (s != s_gamesWas) file_write(GAME_FILE, s);
    s_gamesWas = s;
}

/* ---- games */
static size_t ending(const char *name) /* where it begins, 0 = no image of a disc */
{
    static const char *const ENDS[] = { ".iso", ".gcm", ".wbfs", ".rvz", ".ciso", ".gcz", ".wia" };
    const size_t len = strlen(name);
    size_t i, k;
    for (i = 0; i < CX_ARRAY_COUNT(ENDS); i++)
    {
        const size_t e = strlen(ENDS[i]);
        for (k = 0; len > e && k < e && (name[len - e + k] | (name[len - e + k] >= 'A' && name[len - e + k] <= 'Z' ? 32 : 0)) == ENDS[i][k]; k++) {}
        if (k == e) return len - e;
    }
    return 0;
}

/* How the remote of a game is held if the player has not said it. What the core knows comes first */
static int made_for(const char *id)
{
    static const struct { char id[4]; u8 hold; } SOME[] = {
        { "RB4", HOLD_NUNCHUK }, { "RM3", HOLD_NUNCHUK }, { "R3M", HOLD_NUNCHUK }, { "R4Q", HOLD_NUNCHUK }, { "RUU", HOLD_NUNCHUK }, { "RSB", HOLD_NUNCHUK }, { "RNH", HOLD_NUNCHUK },
        { "ROW", HOLD_NUNCHUK }, { "SLS", HOLD_NUNCHUK }, { "SJB", HOLD_NUNCHUK }, { "RMH", HOLD_NUNCHUK },
        { "RSP", HOLD_POINTING }, { "RZT", HOLD_POINTING }, { "RHA", HOLD_POINTING }, { "SUP", HOLD_POINTING }, { "RFN", HOLD_POINTING }, { "RFP", HOLD_POINTING }, { "R64", HOLD_POINTING }
    };
    const int ext = cx_game_profile(id)->wiiExt;
    size_t i;
    if (ext) return ext == CX_WII_EXT_NUNCHUK ? HOLD_NUNCHUK : HOLD_CLASSIC;
    for (i = 0; i < CX_ARRAY_COUNT(SOME); i++)
        if (!strncmp(id, SOME[i].id, 3)) return SOME[i].hold;
    return HOLD_SIDEWAYS;
}

static void scan_dir(const char *dir, int wii, std::vector<MenuGame> &out)
{
    s32 fd = -1;
    if (sysLv2FsOpenDir(dir, &fd) != 0) return;
    for (;;)
    {
        std::map<std::string, Kept>::const_iterator k;
        sysFSDirent ent;
        MenuGame g;
        size_t end;
        u64 rd = 0;
        memset(&ent, 0, sizeof(ent));
        if (sysLv2FsReadDir(fd, &ent, &rd) != 0 || rd == 0) break;
        if (ent.d_name[0] == '.' || !(end = ending(ent.d_name))) continue;
        g.path = std::string(dir) + "/" + ent.d_name;
        g.title = g.file = std::string(ent.d_name, end);
        g.bytes = file_size(g.path);
        g.wii = wii;
        g.played = 0;
        g.cover = g.big = NULL;
        g.known = g.looked = 0;
        memset(g.id, 0, sizeof(g.id));
        g.wants = HOLD_SIDEWAYS;
        g.hold = -1;
        k = s_kept.find(g.path);
        if (k != s_kept.end())
        {
            g.played = k->second.played;
            if (k->second.bytes == g.bytes)
            {
                g.known = 1;
                g.wii = k->second.wii;
                g.title = k->second.title;
                memcpy(g.id, k->second.id, sizeof(g.id));
                g.wants = made_for(g.id);
                g.hold = k->second.hold;
            }
        }
        g.tint = menu_colour(g.title.c_str());
        out.push_back(g);
    }
    sysLv2FsCloseDir(fd);
}

/* Nobody has to make them by hand. One that is there already stays as it is */
static void folders(void)
{
    static const char *const DIRS[] = { "/dev_hdd0/ROMS", "/dev_hdd0/ROMS/WII", "/dev_hdd0/ROMS/GameCube", "/dev_hdd0/ROMS/covers" };
    size_t i;
    for (i = 0; i < CX_ARRAY_COUNT(DIRS); i++)
    {
        sysFSStat st;
        s32 e;
        if (sysLv2FsStat(DIRS[i], &st) == 0) continue;
        e = sysLv2FsMkdir(DIRS[i], 0777);
        if (e == 0) CX_INFO("[lib] made the folder %s", DIRS[i]);
        else CX_WARN("[lib] cannot make the folder %s: %08x", DIRS[i], (u32)e);
    }
}

void lib_scan(Menu *m, void (*tell)(int done, int all))
{
    static const struct { const char *dir; int wii; } DIRS[] = {
        { "/dev_hdd0/ROMS/WII", 1 }, { "/dev_hdd0/ROMS/GameCube", 0 }, { "/dev_hdd0/ROMS/GC", 0 }, { "/dev_hdd0/WII", 1 }, { "/dev_hdd0/GAMES", 0 },
        { "/dev_usb000/ROMS/WII", 1 }, { "/dev_usb000/ROMS/GameCube", 0 }, { "/dev_usb000/ROMS/GC", 0 }, { "/dev_usb000", 1 },
        { "/dev_usb001/ROMS/WII", 1 }, { "/dev_usb001/ROMS/GameCube", 0 }, { "/dev_usb001/ROMS/GC", 0 }, { "/dev_usb001", 1 }
    };
    std::string chosen;
    int all = 0, done = 0;
    size_t i;
    {
        const MenuGame *g = menu_game(m);
        if (g) chosen = g->path;
    }
    lib_covers_free(m);
    folders();
    m->games.clear();
    for (i = 0; i < CX_ARRAY_COUNT(DIRS); i++) scan_dir(DIRS[i].dir, DIRS[i].wii, m->games);
    for (i = 0; i < m->games.size(); i++) all += !m->games[i].known;
    for (i = 0; i < m->games.size(); i++)
    {
        MenuGame *g = &m->games[i];
        if (g->known) continue;
        if (tell) tell(done++, all);
        lib_read_disc(g);
        g->wants = made_for(g->id);
        g->tint = menu_colour(g->title.c_str());
        CX_INFO("[lib] %s: %s, %s", g->path.c_str(), g->known < 0 ? "cannot be read" : g->id, g->title.c_str());
    }
    lib_choose(m, chosen);
    if (all) lib_save(m);
}

static int before(const MenuGame &a, const MenuGame &b)
{
    int c;
    if (a.played != b.played) return a.played > b.played;
    c = strcasecmp(a.title.c_str(), b.title.c_str());
    return c ? c < 0 : a.path < b.path;
}

void lib_choose(Menu *m, const std::string &path)
{
    std::vector<int> list;
    size_t i;
    std::sort(m->games.begin(), m->games.end(), before);
    m->pick = m->inActs = 0;
    list = menu_list(m);
    for (i = 0; i < list.size(); i++)
        if (m->games[list[i]].path == path) m->pick = (int)i;
}

/* ---- covers. The console has a decoder for both kinds; it reads from memory, as its way to a file needs a module we do not load */
static u32 s_modules;
static void *work_new(u32 size, void *arg) { (void)arg; return malloc(size); }
static void work_free(void *p, void *arg) { (void)arg; free(p); }

struct Picture { u32 *px; int w, h; };
enum { PICTURE_MOST = 4096 };

/* Pages of the system and not malloc(): what malloc() has had once stays with the program, and a game needs all there is */
static u32 *pages_new(u32 bytes, int large)
{
    const u32 unit = large ? 1 << 20 : 64 << 10;
    sys_mem_addr_t a = 0;
    return sysMemoryAllocate((bytes + unit - 1) & ~(unit - 1), large ? SYS_MEMORY_PAGE_SIZE_1M : SYS_MEMORY_PAGE_SIZE_64K, &a) == 0 ? (u32 *)(uintptr_t)a : NULL;
}
static void pages_free(u32 *p) { if (p) sysMemoryFree((sys_mem_addr_t)(uintptr_t)p); }

static int png_read(const u8 *file, u32 size, Picture *out)
{
    pngDecThreadInParam in;
    pngDecThreadOutParam made;
    pngDecSource src;
    pngDecOpnInfo opened;
    pngDecInfo info;
    pngDecInParam want;
    pngDecOutParam get;
    pngDecDataCtrlParam line;
    pngDecDataInfo done;
    pngCbCtrlMalloc alloc = work_new;
    pngCbCtrlFree release = work_free;
    s32 h, s;
    int ok = 0;
    memset(&in, 0, sizeof(in));
    memset(&src, 0, sizeof(src));
    memset(&want, 0, sizeof(want));
    memset(&done, 0, sizeof(done));
    in.spu_enable = PNGDEC_SPU_THREAD_DISABLE; /* the SPEs have other work */
    in.ppu_prio = 1100;
    in.spu_prio = 200;
    in.malloc_func = (pngCbCtrlMalloc)__get_opd32(alloc);
    in.free_func = (pngCbCtrlFree)__get_opd32(release);
    src.stream_sel = PNGDEC_BUFFER;
    src.stream_ptr = (void *)file;
    src.stream_size = size;
    src.spu_enable = PNGDEC_SPU_THREAD_DISABLE;
    if (pngDecCreate(&h, &in, &made) != 0) return 0;
    if (pngDecOpen(h, &s, &src, &opened) == 0)
    {
        if (pngDecReadHeader(h, s, &info) == 0 && info.width - 1 < PICTURE_MOST && info.height - 1 < PICTURE_MOST)
        {
            want.output_mode = PNGDEC_TOP_TO_BOTTOM;
            want.color_space = PNGDEC_ARGB;
            want.bit_depth = 8;
            want.pack_flag = PNGDEC_1BYTE_PER_1PIXEL;
            want.alpha_select = info.color_space == PNGDEC_GRAYSCALE_ALPHA || info.color_space == PNGDEC_RGBA || (info.chunk_info & 0x10) ? PNGDEC_STREAM_ALPHA : PNGDEC_FIX_ALPHA;
            want.alpha = 255;
            if (pngDecSetParameter(h, s, &want, &get) == 0 && (out->px = pages_new(get.width * get.height * 4, 1)) != NULL)
            {
                out->w = (int)get.width;
                out->h = (int)get.height;
                line.output_bytes_per_line = get.width * 4;
                ok = pngDecDecodeData(h, s, (u8 *)out->px, &line, &done) == 0 && done.decode_status == PNGDEC_STATUS_FINISH;
            }
        }
        pngDecClose(h, s);
    }
    pngDecDestroy(h);
    return ok;
}

static int jpg_read(const u8 *file, u32 size, Picture *out)
{
    jpgDecThreadInParam in;
    jpgDecThreadOutParam made;
    jpgDecSource src;
    jpgDecOpnInfo opened;
    jpgDecInfo info;
    jpgDecInParam want;
    jpgDecOutParam get;
    jpgDecDataCtrlParam line;
    jpgDecDataInfo done;
    jpgCbCtrlMalloc alloc = work_new;
    jpgCbCtrlFree release = work_free;
    s32 h, s;
    int ok = 0;
    memset(&in, 0, sizeof(in));
    memset(&src, 0, sizeof(src));
    memset(&want, 0, sizeof(want));
    memset(&done, 0, sizeof(done));
    in.spu_enable = JPGDEC_SPU_THREAD_DISABLE;
    in.ppu_prio = 1100;
    in.spu_prio = 200;
    in.malloc_func = (jpgCbCtrlMalloc)__get_opd32(alloc);
    in.free_func = (jpgCbCtrlFree)__get_opd32(release);
    src.stream_sel = JPGDEC_BUFFER;
    src.stream_ptr = (void *)file;
    src.stream_size = size;
    src.spu_enable = JPGDEC_SPU_THREAD_DISABLE;
    if (jpgDecCreate(&h, &in, &made) != 0) return 0;
    if (jpgDecOpen(h, &s, &src, &opened) == 0)
    {
        if (jpgDecReadHeader(h, s, &info) == 0 && info.width - 1 < PICTURE_MOST && info.height - 1 < PICTURE_MOST)
        {
            want.down_scale = 1;
            want.quality_mode = JPGDEC_FAST;
            want.output_mode = JPGDEC_TOP_TO_BOTTOM;
            want.color_space = JPGDEC_ARGB;
            want.alpha = 255;
            if (jpgDecSetParameter(h, s, &want, &get) == 0 && (out->px = pages_new(get.width * get.height * 4, 1)) != NULL)
            {
                out->w = (int)get.width;
                out->h = (int)get.height;
                line.output_bytes_per_line = get.width * 4;
                ok = jpgDecDecodeData(h, s, (u8 *)out->px, &line, &done) == 0 && done.decode_status == JPGDEC_STATUS_FINISH;
            }
        }
        jpgDecClose(h, s);
    }
    jpgDecDestroy(h);
    return ok;
}

static int need(sysModuleId id)
{
    const u32 bit = id == SYSMODULE_PNGDEC ? 1 : 2;
    if (!(s_modules & 4) && sysModuleLoad(SYSMODULE_FS) == 0) s_modules |= 4; /* both can read files, so they want to find it */
    if (!(s_modules & bit) && sysModuleLoad(id) == 0) s_modules |= bit;
    return (s_modules & bit) != 0;
}

/* The file goes by what is in it, not by its ending */
static int picture_read(const std::string &path, Picture *out)
{
    u32 size = 0;
    u8 *file = file_read(path, 32 << 20, &size);
    int ok = 0;
    out->px = NULL;
    if (!file) return 0;
    if (size > 8 && !memcmp(file, "\x89PNG", 4)) ok = need(SYSMODULE_PNGDEC) && png_read(file, size, out);
    else if (size > 8 && file[0] == 0xFF && file[1] == 0xD8) ok = need(SYSMODULE_JPGDEC) && jpg_read(file, size, out);
    free(file);
    if (ok) return 1;
    CX_WARN("[lib] %s cannot be shown", path.c_str());
    pages_free(out->px);
    out->px = NULL;
    return 0;
}

static std::string cover_file(const MenuGame &g)
{
    static const char *const DIRS[] = { "/dev_hdd0/ROMS/covers/", "/dev_usb000/ROMS/covers/", "/dev_usb001/ROMS/covers/" }, *const ENDS[] = { ".png", ".jpg", ".jpeg", ".PNG", ".JPG" };
    size_t d, e;
    for (d = 0; d <= CX_ARRAY_COUNT(DIRS); d++)
        for (e = 0; e < CX_ARRAY_COUNT(ENDS); e++)
        {
            const std::string dir = d < CX_ARRAY_COUNT(DIRS) ? DIRS[d] : g.path.substr(0, g.path.rfind('/') + 1);
            if (g.id[0] && file_size(dir + g.id + ENDS[e])) return dir + g.id + ENDS[e];
            if (file_size(dir + g.file + ENDS[e])) return dir + g.file + ENDS[e];
        }
    return "";
}

int lib_cover(Menu *m)
{
    const std::vector<int> list = menu_list(m);
    const int n = (int)list.size(), sw = ui_pixels(COVER_W), sh = ui_pixels(COVER_H), bw = ui_pixels(BIG_W), bh = ui_pixels(BIG_H);
    Picture p;
    MenuGame *g = NULL;
    std::string file;
    enum { NEAR = 60 }; /* so many games to both sides: 121 covers are 113 MB with 1080 rows */
    int i, k, x = 0, y = 0, w, h;
    for (i = 0; i < n && i <= 2 * NEAR && !g; i++)
    {
        /* the chosen one, then those around it */
        const int at = m->pick + (i & 1 ? (i + 1) / 2 : -i / 2), k = at < 0 ? at + n : at >= n ? at - n : at;
        if (k >= 0 && k < n && !m->games[list[k]].looked) g = &m->games[list[k]];
    }
    if (!g) return 0;
    for (k = 0; k < (int)m->games.size(); k++) /* there is not memory enough for all of them when there are many: those that are far away go */
    {
        MenuGame *const o = &m->games[k];
        if (!o->cover) continue;
        for (i = 0; i < n && list[i] != k; i++) {}
        if (i < n)
        {
            const int d = i > m->pick ? i - m->pick : m->pick - i;
            if ((d < n - d ? d : n - d) <= NEAR) continue;
        }
        pages_free(o->cover);
        o->cover = o->big = NULL;
        o->looked = 0;
    }
    g->looked = 1;
    file = cover_file(*g);
    if (file.empty() || !picture_read(file, &p)) return 1;
    w = p.w;
    h = p.h;
    if (w * BIG_H > h * BIG_W)
    {
        w = h * BIG_W / BIG_H;
        x = p.w * 4 > p.h * 5 ? p.w - w : (p.w - w) / 2; /* a cover with its back: the front is on the right */
    }
    else
    {
        h = w * BIG_H / BIG_W;
        y = (p.h - h) / 2;
    }
    if (w > 0 && h > 0 && (g->cover = pages_new((sw * sh + bw * bh) * 4, 0)) != NULL)
    {
        const u32 *from = p.px + (size_t)y * (size_t)p.w + (size_t)x;
        g->big = g->cover + sw * sh;
        ui_scale(from, w, h, p.w, g->big, bw, bh);
        ui_scale(from, w, h, p.w, g->cover, sw, sh);
        g->tint = menu_tint(g->big, bw * bh, g->tint);
    }
    pages_free(p.px);
    return 1;
}

void lib_covers_free(Menu *m)
{
    size_t i;
    for (i = 0; i < m->games.size(); i++)
    {
        pages_free(m->games[i].cover);
        m->games[i].cover = m->games[i].big = NULL;
        m->games[i].looked = 0;
    }
    if (s_modules & 1) sysModuleUnload(SYSMODULE_PNGDEC);
    if (s_modules & 2) sysModuleUnload(SYSMODULE_JPGDEC);
    if (s_modules & 4) sysModuleUnload(SYSMODULE_FS);
    s_modules = 0;
}

int lib_clock(Menu *m)
{
    u64 sec = 0, nsec = 0;
    s32 zone = 0, summer = 0;
    int hour, minute;
    sysGetCurrentTime(&sec, &nsec);
    sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_TIMEZONE, &zone);
    sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_SUMMERTIME, &summer);
    m->now = (u32)(sec + (s64)(zone + (summer == 1 ? 60 : summer)) * 60);
    hour = (int)(m->now / 3600 % 24);
    minute = (int)(m->now / 60 % 60);
    if (hour == m->hour && minute == m->minute) return 0;
    m->hour = hour;
    m->minute = minute;
    return 1;
}

/*
 * A Wii: 0 Japanese, 1 English, 2 German, 3 French, 4 Spanish, 5 Italian, 6 Dutch, 9 Korean. A GameCube, which has this setting only in Europe: 0 English,
 * then the same order. The region is the fourth letter of the disc's number, and a game only knows the languages of its region
 */
int lib_language(const Menu *m, const char *id, int wii)
{
    static const u8 FROM_PS3[] = { 1, 1, 3, 4, 2, 5, 6 }; /* the PS3's own numbers: Japanese, English, French, Spanish, German, Italian, Dutch */
    int l = m->set.language;
    if (!l)
    {
        s32 now = 1;
        sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_LANG, &now);
        l = now >= 0 && now < (s32)sizeof(FROM_PS3) ? FROM_PS3[now] : 1;
    }
    switch (id[3])
    {
    case 'J': return 0;
    case 'K': case 'Q': case 'T': return wii ? 9 : 0;
    case 'E': case 'N': return !wii ? 0 : l == 3 || l == 4 ? l : 1; /* a Wii from America can be set to English, French and Spanish */
    }
    return wii ? l : l - 1;
}
