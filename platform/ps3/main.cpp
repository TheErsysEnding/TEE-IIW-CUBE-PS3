// HarissaCube PS3 Port - Main Entry, Menu Loop & Emulation Loop
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <malloc.h>

#include <string>
#include <vector>
#include <algorithm>

#include <ppu-lv2.h>
#include <sysutil/sysutil.h>
#include <sys/file.h>
#include <sys/memory.h>
#include <sys/mutex.h>
#include <sys/process.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <lv2/sysfs.h>

#include "../../core/common/cx_types.h"
#include "../../core/common/cx_version.h"
#include "../../core/common/cx_log.h"
#include "../../core/common/cx_mem.h"
#include "../../core/common/cx_fenv.h"
#include "../../core/disc/cx_disc.h"
#include "../../core/disc/cx_wii_disc.h"
#include "../../core/system/cx_profile.h"
#include "../../core/hw/cx_hw.h"
#include "../../core/hw/cx_padmap.h"
#include "../../core/gx/cx_gx.h"
#include "../../core/jit/cx_jit.h"
#include "../../core/jit/cx_jit_t2.h"
#include "../../core/system/cx_profile.h"
#include "../../core/system/cx_region.h"
#include "../../core/wii/cx_wii.h"

#include "ps3_video.h"
#include "ps3_draw.h"
#include "ps3_dsp.h"
#if __has_include("ps3_thp.h")
#include "ps3_thp.h"
#define FILMS_ON_SPE 1
#endif
#include "ps3_disc.h"
#include "ps3_gx.h"
#include "ps3_pad.h"
#include "ps3_audio.h"
#include "ps3_spe.h"
#include "ps3_jit.h"
#include "ps3_library.h"
#include "ps3_card.h"
#include "ps3_clicks.h"
#include "ps3_rsx.h"
#include "ps3_fault.h"

/* The emulation runs on the main thread (what the RSX draws comes from a second one); without this it gets the default stack of 64 KB. */
SYS_PROCESS_PARAM(1001, 0x40000);

#define APP_DIR  "/dev_hdd0/game/" PS3_APPID "/USRDIR"
#define LOG_FILE APP_DIR "/harissacube.log"
#define NAND_DIR APP_DIR "/nand"
#define LEARN_DIR APP_DIR "/learned"
#define CARD_FILE APP_DIR "/MemoryCardA.raw"
#define CARD_NEW CARD_FILE ".new"

static volatile int s_exitReq = 0;
static volatile int s_systemMenu = 0; /* the menu of the console is open: it only moves when we show pictures */
static s32 s_logFd = -1;
/* What is written to the hard disk stops the whole program for 40 to 90 ms, up to half a second later. So in a game the lines wait here until it loads something, which is
   no time for quick pictures anyway, until something goes wrong or until the game ends */
#ifndef LOG_WAIT
#define LOG_WAIT (16 << 10)
#endif
static char s_logWait[LOG_WAIT];
static u32 s_logWaits, s_logBad;
static int s_logHold;
static sys_mutex_t s_logLock; /* the thread that draws has something to say, too */

static void sysutil_cb(u64 status, u64 param, void *userdata)
{
    (void)param;
    (void)userdata;
    if (status == SYSUTIL_EXIT_GAME)
        s_exitReq = 1;
    else if (status == SYSUTIL_MENU_OPEN || status == SYSUTIL_DRAW_BEGIN)
        s_systemMenu = 1;
    else if (status == SYSUTIL_MENU_CLOSE || status == SYSUTIL_DRAW_END)
        s_systemMenu = 0;
}

static void log_write(void) /* what waits, with the lock */
{
    u64 n = 0;
    if (s_logFd >= 0 && s_logWaits) sysLv2FsWrite(s_logFd, s_logWait, s_logWaits, &n);
    s_logWaits = 0;
}

static void log_hold(int hold)
{
    sysMutexLock(s_logLock, 0);
    s_logHold = hold;
    s_logBad = 0;
    log_write();
    sysMutexUnlock(s_logLock);
}

static void log_sink(int level, const char *line)
{
    u32 len;
    if (!line) return;
    len = strlen(line);
    sysMutexLock(s_logLock, 0);
    if (s_logWaits + len + 1 > sizeof(s_logWait)) log_write();
    if (len + 1 <= sizeof(s_logWait))
    {
        memcpy(s_logWait + s_logWaits, line, len);
        s_logWait[s_logWaits + len] = '\n';
        s_logWaits += len + 1;
    }
    if (!s_logHold || (level <= CX_LOG_WARN && s_logBad++ < 20)) log_write(); /* a game that complains all the time is not to be slow because of it */
    sysMutexUnlock(s_logLock);
}

/*
 * All lines are kept for a start that fails.
 * Files are read and written with system calls (sysLv2Fs*), not with sysFs*: those are in libfs.sprx, which RPCS3 provides by
 * itself but the console does not load, and the first call would end the program.
 */
static void log_open(void)
{
    sys_mutex_attr_t attr;
    sysMutexAttrInitialize(attr);
    sysMutexCreate(&s_logLock, &attr);
    if (sysLv2FsOpen(LOG_FILE, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &s_logFd, 0666, NULL, 0) != 0)
        s_logFd = -1;
}

static u32 free_memory_kb(void)
{
    struct { u32 total, available; } m = { 0, 0 };
    lv2syscall1(352, (u64)(uintptr_t)&m); /* sys_memory_get_user_memory_size */
    return m.available >> 10;
}

/* The time base counts 79.8 million times a second. The system knows the time too, but asking it takes 3 to 8 us */
static u64 now_us(void)
{
    u64 t;
    do __asm__ __volatile__("mftb %0" : "=r"(t));
    while (!(u32)t); /* the processor may give a wrong upper half together with this lower one */
    return t * 10 / 798;
}

/* Global emulation state */
extern int g_cxDlCheck;            /* how often a display list is compared with the one before */
static CxSystem *s_sys = NULL;
static CxDisc   *s_disc = NULL;    /* only until the system takes it over: cx_system_free closes the disc it runs */
static u8       *s_scanRgb = NULL; /* 640 * 528 * 3 bytes for XFB scanout */
static int       s_inGame = 0;
static int       s_useJit = 1;     /* from the settings; start_game falls back to the interpreter where the JIT cannot run (RPCS3, no Cobra) */
static int       s_careful;        /* from the settings: the recompiler without its shortcuts */
static int       s_useRsx = 1;     /* from the settings; the PPU draws the same thing a hundred times slower */
static int       s_player1 = 0;    /* the controller that started the game */
static u64       s_emuFrames = 0;
static Menu      s_menu;
static u32      *s_menuPx = NULL;  /* room to draw it; the memory is only taken while it can be seen */
static int       s_menuNew;        /* it has been written down again and the RSX does not have it yet */
static u32       s_menuWall;       /* the colour behind it, 0: the game */
static int       s_hold = -1;      /* how the remotes of the game are held: MenuHold. -1: as the core knows it */
static CxPadMap  s_map;            /* the buttons of a remote that is not held sideways */

/* the picture on the screen; only the thread that draws uses this */
static struct
{
    u32 picture;            /* its number, and whether it came from RAM */
    int fromRam, any;
    u32 fields;             /* since it was put there */
    u64 began;              /* when its field did, 0: it is the same as before */
    int held;               /* it had to wait for the one before, and the drawing of the next one with it. How long those took says nothing about the game */
    u32 lates;              /* so many in a row had to */
} s_show;
static volatile u32 s_pictures; /* how many there have been */

/* how fast the game runs */
static struct
{
    u64 us, cycles;         /* when the numbers below were worked out */
    u32 pictures;           /* s_pictures at that time */
    u32 speed, rate;
    u64 limitUs, limitCycles;
} s_pace;

/* how the fields go with the changes of the screen, see keep_step() */
static struct
{
    u64 began;              /* when this field began */
    u64 due;                /* when it ought to have begun. 0: the fields do not go with the changes of the screen, or not yet */
    int in;                 /* it lies as it should */
    u64 cycles;             /* of the game, when the last one began */
    u64 count, at, blank;   /* the change by which the turn is measured; when the last one was: 1/256 us, without the jitter */
    u64 seen;
    u32 turn;               /* from one change of the screen to the next, in 1/256 us. 0: not known yet */
} s_step;
static volatile u32 s_lead;                         /* us from the beginning of a field until its picture is ready: hardly ever more */
static volatile u32 s_leftOut, s_queued, s_inStep;  /* pictures left out, pictures that had to wait for the one before, fields in step */

#if CX_JIT_WIDE
/* What the recompiler has to do beside the game, see look_at_game() */
static struct
{
    u64 disc, flushes, saved;       /* saved: the field in which the learned file was written */
    u32 fields, slept, spare;       /* since the last look: fields, us that were left over; what the last field left over */
    u32 made, blocks;               /* long and short pieces made ahead of time before */
    int over;                       /* it has started over */
    int plan, more;                 /* there are long and short pieces left to be made */
    u32 calm, orders;               /* looks since a loading screen in which the game had to work; so often it has started over only for the order of the pieces */
    int asked, asking, order;       /* since the loading screen the order has been asked for; it is being found out; most of the pieces lie in another one */
    int works, again;               /* the game had to work when it was looked at the last time; the order is to be asked for once more */
    u32 taped;                      /* so often the long pieces have been made anew because of the loads that wait for the memory */
    u32 anew;                       /* so many had been made ahead of time or anew when the order was asked for */
    u32 leastKb;                    /* memory that was free at least while the game ran, 0: not looked at yet */
    u32 easy;                       /* us that are left over in a field, over some of them */
} s_look;
static u32 make_ahead(CxSystem *sys, u32 us);
static u32 learn_more(CxSystem *sys);
#endif
static std::string s_startError;   /* why a game did not start */

#if CX_JIT_WIDE
static void learned_save(void);
#endif

/*
 * While a game runs the main thread comes before those of the system, too. Their mixer for the sound wakes up 187 times a second and with some others it took the processor away from
 * this thread for up to 5 % of the time, although the second hardware thread had nothing to do. Now they run over there. From -350 on (measured) this thread is left alone; a system
 * that does not allow it only makes the game a little slower.
 */
static void come_first(int game)
{
    enum { MENU = 1001, GAME = -400 };
    sys_ppu_thread_t me;
    if (sysThreadGetId(&me) == 0 && sysThreadSetPriority(me, game ? GAME : MENU) != 0) CX_INFO("[ps3] the main thread keeps its priority");
}

/* ---- the memory card of a GameCube: one for all games, 251 blocks, in the format other emulators have as well */

static void card_insert(CxSystem *sys)
{
    char bad[] = CARD_FILE ".bad1", *n = bad + sizeof(bad) - 2;
    sysFSStat st;
    int rc, there;
    if (sysLv2FsStat(CARD_FILE, &st) != 0) sysLv2FsRename(CARD_NEW, CARD_FILE); /* the console went off just before the new one got its name */
    there = sysLv2FsStat(CARD_FILE, &st) == 0;
    rc = cx_memcard_insert(sys, 0, CARD_FILE);
    if (rc == 0 && there && sys->exi.card[0].dirty) /* a new card although there is a file: it cannot be opened, and must not be written over */
    {
        CX_WARN("[ps3] %s is there, but cannot be read", CARD_FILE);
        sys->exi.card[0].dirty = 0;
        rc = 1;
    }
    if (rc == 0) return;
    if (rc < 0)
    {
        CX_ERROR("[ps3] there is no memory for the memory card");
        s_menu.note = "There was no memory for a memory card, so this game cannot save.";
        return;
    }
    while (*n < '9' && sysLv2FsStat(bad, &st) == 0) ++*n;
    if (sysLv2FsStat(bad, &st) != 0 && sysLv2FsRename(CARD_FILE, bad) == 0)
    {
        CX_WARN("[ps3] that file is now %s", bad);
        s_menu.note = std::string("The memory card file is damaged. It is kept as ") + (strrchr(bad, '/') + 1) + ", and there is a new card.";
        return;
    }
    cx_memcard_eject(sys, 0); /* what is written to it would be written over that file */
    CX_ERROR("[ps3] that file cannot get another name, so there is no memory card");
    s_menu.note = "MemoryCardA.raw is damaged. Move it away, or games cannot save.";
}

static struct { u8 *copy; u32 bytes; sys_ppu_thread_t thread; volatile int writing; int bad; } s_card;

/* It gets its name when all of it is on the disk, so there is a whole card at any time */
static int card_write(const u8 *data, u32 bytes)
{
    u64 n = 0;
    s32 fd = -1;
    int bad;
    if (sysLv2FsOpen(CARD_NEW, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &fd, 0666, NULL, 0) != 0) return 1;
    bad = sysLv2FsWrite(fd, data, bytes, &n) != 0 || n != bytes;
    if (sysLv2FsClose(fd) != 0 || bad)
    {
        sysLv2FsUnlink(CARD_NEW);
        return 1;
    }
    sysLv2FsUnlink(CARD_FILE);
    return sysLv2FsRename(CARD_NEW, CARD_FILE) != 0; /* then card_insert() does it the next time */
}

static void card_thread(void *arg)
{
    (void)arg;
    s_card.bad = card_write(s_card.copy, s_card.bytes);
    __sync_synchronize();
    s_card.writing = 0;
    sysThreadExit(0);
}

/* Writes what a game has saved; called in every field, and at the end of the game. The disk takes a quarter of a second for it, so a thread does that with a copy */
static void card_save(CxSystem *sys, int end)
{
    static const char *const FAILED = "[ps3] the memory card cannot be written, is the disk full?", *const NOTE = "The memory card could not be written. Is the hard disk full?";
    CxMemcard *m = &sys->exi.card[0];
    if (s_card.copy && (end || !s_card.writing))
    {
        u64 rc;
        sysThreadJoin(s_card.thread, &rc);
        free(s_card.copy);
        s_card.copy = NULL;
        if (!s_card.bad) CX_INFO("[ps3] the memory card has been written");
        else
        {
            CX_ERROR("%s", FAILED);
            s_menu.note = NOTE;
            if (!m->dirty) m->lastChange = sys->cpu.cycles + 30 * (u64)cx_hz(); /* once more, but not in every field */
            m->dirty = 1;
        }
    }
    ps3_card_tell(sys, end);
    if (!m->data || !m->dirty || s_card.copy) return;
    if (!end && sys->cpu.cycles <= m->lastChange + cx_hz() / 2) return; /* the game may not have written all of it */
    m->dirty = 0;
    if (!end && (s_card.copy = (u8 *)malloc(m->size)) != NULL)
    {
        memcpy(s_card.copy, m->data, m->size);
        s_card.bytes = m->size;
        s_card.writing = 1;
        if (sysThreadCreate(&s_card.thread, card_thread, NULL, 1500, 0x4000, THREAD_JOINABLE, (char *)"hc_card") == 0) return;
        free(s_card.copy);
        s_card.copy = NULL;
    }
    if (card_write(m->data, m->size))
    {
        CX_ERROR("%s", FAILED);
        s_menu.note = NOTE;
        if (!end) /* at the end it stays as it is: what is dirty then would be written over the good old file */
        {
            m->dirty = 1;
            m->lastChange = sys->cpu.cycles + 30 * (u64)cx_hz();
        }
        return;
    }
    CX_INFO("[ps3] the memory card has been written");
    if (s_menu.note == NOTE) s_menu.note.clear();
}

static void stop_game(void)
{
    if (s_sys && g_cxWii && s_exitReq) ps3_pad_moves_save(APP_DIR "/moves_game.bin"); /* else the menu has done that */
    come_first(0);
    log_hold(0);
    ps3_pad_sensors(0);
    ps3_audio_hush();
    if (s_sys)
    {
        ps3_draw_stop(s_sys);
        ps3_gx_stop();
#if FILMS_ON_SPE
        ps3_thp_stop();
#endif
        ps3_dsp_stop(s_sys);
        ps3_disc_stop();
        if (s_sys->jit)
        {
#if CX_JIT_WIDE
            learned_save();
#endif
            cx_jit_free(s_sys);
        }
        card_save(s_sys, 1);
        cx_system_free(s_sys);
        ps3_fault_close();
        free(s_sys);
        s_sys = NULL;
    }
    cx_gx_vtxjit_init(NULL, 0, NULL, 0);
    ps3_jit_close();
    if (s_disc)
    {
        cx_disc_close(s_disc);
        s_disc = NULL;
    }
#if CX_JIT_WIDE
    if (s_inGame) CX_INFO("[ps3] the game has ended, %u KB free; while it ran at least %u KB", free_memory_kb(), s_look.leastKb);
#endif
    if (s_inGame) CX_INFO("[show] %u pictures in %u fields, %u fields in step with the screen; a picture is ready %u us after its field began, %u had to wait for the one before, %u were left out",
                          s_pictures, (u32)s_emuFrames, s_inStep, s_lead, s_queued, s_leftOut);
    if (s_inGame) ps3_audio_tell();
    s_inGame = 0;
}

/* A number for what RAM holds there. blank: the same everywhere, so nothing has been drawn */
static u32 ram_picture(const CxSystem *sys, u32 addr, u32 bytes, int *blank)
{
    const u64 *p;
    u64 h = 0xCBF29CE484222325ULL;
    u32 i, n = bytes / 8, other = 0;
    addr &= g_cxRamMask & ~7u;
    *blank = 1;
    if (!n || !cx_bus_ram_range(addr, bytes)) return 0;
    p = (const u64 *)(sys->bus.ram + addr);
    for (i = 0; i < n; i++)
    {
        other |= p[i] != p[0];
        h = (h ^ p[i]) * 0x100000001B3ULL;
    }
    *blank = !other;
    return (u32)(h ^ (h >> 32));
}

/* ---- in step with the screen ----
 * What is ready before the screen changes is seen then, what comes a moment later has to wait for the next time. Where the fields of a game begin between two changes would be chance: a picture could lie there
 * for nearly a whole turn, and what the hands do would be seen that much later. So the fields are moved, a little each time, until their pictures are ready shortly before the change */
enum
{
    SPARE_US = 1200,                    /* a picture is ready so long before the change, at least */
    LEAD_FIRST = 6000, LEAD_MOST = 40000, LEAD_NEW = 4000,
    EARLIER_US = 100, LATER_US = 20,    /* so far a field is moved. Later makes gaps in the sound, but for the little that lies in store */
    NEAR_US = 150, IN_STEP_US = 1000,
    LATES = 3,                          /* so many pictures in a row that had to wait for the one before: there is one too many on the way, and it makes all of them late */
    TURN_BLANKS = 60                    /* so many changes to measure one by */
};
static void follow_screen(void)
{
    const u64 blank = ps3_rsx_blank(), n = blank >> 48, at = (blank & 0xFFFFFFFFFFFFull) << 8;
    if (!blank || blank == s_step.seen) return;
    if (s_step.turn)
    {
        const u64 next = s_step.blank + ((n - (s_step.seen >> 48)) & 0xFFFF) * s_step.turn;
        const s64 off = (s64)(at - next);
        s_step.blank = off > -(1 << 18) && off < 1 << 18 ? next + off / 8 : at;
    }
    s_step.seen = blank;
    if (!s_step.at || ((n - s_step.count) & 0xFFFF) >= TURN_BLANKS)
    {
        const u32 turns = (u32)(n - s_step.count) & 0xFFFF;
        const u64 turn = s_step.at ? (at - s_step.at) / turns : 0;
        if (turn > 4000 << 8 && turn < 60000 << 8)
        {
            if (!s_step.turn) s_step.blank = at;
            s_step.turn = (u32)turn;
        }
        s_step.count = n;
        s_step.at = at;
    }
}

/* How long after the best moment a field begins at that time, in us; before it: less than 0 */
static s32 out_of_step(u64 begins)
{
    const s64 turn = s_step.turn;
    s64 off = ((s64)((begins + s_lead + SPARE_US) << 8) - (s64)s_step.blank) % turn;
    if (off < 0) off += turn;
    if (off > turn * 3 / 4) off -= turn;
    return (s32)(off / 256);
}

/* The time from which the pace is counted. A game that starts or could not keep up is in step at once: up to a turn is left for it to catch up */
static u64 pace_from(u64 now)
{
    s32 off;
    if (!s_step.turn || !s_step.due) return now;
    off = out_of_step(now);
    return now - (off < 0 ? off + (s32)(s_step.turn >> 8) : off);
}

static void keep_step(CxSystem *sys)
{
    const u32 field = (u32)(((sys->cpu.cycles - s_step.cycles) << 8) * 1000000ull / cx_hz());
    u64 due;
    s32 off;
    follow_screen();
    s_step.cycles = sys->cpu.cycles;
    s_step.due = 0;
    s_step.in = 0;
    if (!s_step.turn || field > s_step.turn + s_step.turn / 128 || field < s_step.turn - s_step.turn / 128) return; /* 50 fields and 60 changes do not go together */
    s_step.due = due = s_pace.limitUs + (sys->cpu.cycles - s_pace.limitCycles) * 1000000ull / cx_hz();
    off = out_of_step(due);
    if (!s_inStep) /* the first time at once */
    {
        s_pace.limitUs -= off;
        s_step.due -= off;
        off = 0;
    }
    else if (off > NEAR_US) s_pace.limitUs -= off < EARLIER_US ? off : EARLIER_US;
    else if (off < -NEAR_US) s_pace.limitUs += LATER_US;
    if (off > IN_STEP_US || off < -IN_STEP_US) return;
    s_step.in = 1;
    s_inStep = s_inStep + 1;
}

/* Only the thread that draws: how long it takes, from the picture that has just appeared. began: when its field ought to have done so. A game may need longer for one field and less for the next */
static void learn_lead(u64 began)
{
    const u64 ready = ps3_rsx_ready();
    const u32 lead = s_lead;
    u32 took;
    if (!ready || !began || ready < began || ready - began > LEAD_MOST) return;
    took = (u32)(ready - began);
    if (took > lead) s_lead = lead + ((took - lead < 4000 ? took - lead : 4000) + 3) / 4; /* a single slow one does not count much */
    else
    {
        const u32 less = lead - took;
        s_lead = lead - (less + (less > LEAD_NEW ? 4 * (less - LEAD_NEW) : 0) + 255) / 256; /* so much less: the game shows something else now */
    }
}

/* The game must not run faster than the console it was made for */
static void limit_speed(CxSystem *sys, u64 now)
{
    s64 ahead;
    keep_step(sys);
    ahead = (s64)((sys->cpu.cycles - s_pace.limitCycles) * 1000000ULL / cx_hz()) - (s64)(now - s_pace.limitUs);
#if CX_JIT_WIDE
    s_look.spare = ahead > 1000 && ahead <= 1000000 ? (u32)ahead : 0;
    s_look.slept += s_look.spare;
#endif
    if (ahead < -50000 || ahead > 1000000)
    {
        s_pace.limitUs = pace_from(now);
        s_pace.limitCycles = sys->cpu.cycles;
        if (s_step.due) s_step.due = s_pace.limitUs;
    }
#if CX_JIT_WIDE
    ahead = learn_more(sys);
    if (ahead > 300)
        usleep(make_ahead(sys, (u32)ahead));
#else
    else if (ahead > 1000)
        usleep((u32)ahead);
#endif
    s_step.began = now_us();
}

/* What the video interface of the game shows now, and the numbers for the box in the corner */
struct Field
{
    CxVI vi;
    u32 speed, rate;
    int redraw;
    u64 began;          /* when the field ought to have begun, or when it did */
    int in;             /* it lay as it should to the changes of the screen */
};

/* Puts it on the screen if it is a new picture. By now the thread that draws has come as far as the game was then */
static void show_field(CxSystem *sys, const void *arg)
{
    const Field *f = (const Field *)arg;
    u32 w = 0, h = 0, line = 0, xfb, picture = 0;
    int blank = 0, fromRam = 0, fresh, starting, late = 0;
    if (sys != s_sys) sys->vi = f->vi;
    xfb = cx_vi_xfb_top(sys);
    cx_vi_xfb_layout(sys, &w, &h, &line);

    if (s_useRsx) picture = ps3_gx_picture(xfb, w, h);
    if (!picture)
    {
        picture = ram_picture(sys, xfb, line * h, &blank);
        fromRam = 1;
    }
    fresh = picture != s_show.picture || fromRam != s_show.fromRam;
    if (fresh && (late = ps3_rsx_flipping()) != 0)
    {
        /* The one before is late: it takes the change that was meant for this one. One of them has to go, or all that follow come later, and stay so */
        const u32 turn = s_step.turn >> 8;
        const u64 now = now_us(), last = s_step.blank >> 8, next = turn && now > last ? last + ((now - last) / turn + 1) * turn : 0;
        s_queued = s_queued + 1;
        if (++s_show.lates >= LATES || (f->in && next && f->began + s_lead + SPARE_US < next + turn / 2))
        {
            s_leftOut = s_leftOut + 1;
            s_show.lates = 0;
            s_show.held = 0;
            return;
        }
    }
    else if (fresh) s_show.lates = 0;
    starting = fromRam && blank && !s_show.any; /* nothing has been drawn yet: the menu stays, it says that the game is starting */
    if (fromRam && blank && (s_useRsx || starting)) fresh = 0; /* between two scenes the last picture stays */

    if (fresh || ++s_show.fields >= 4 || f->redraw)
    {
        int shown = 0;
        ps3_video_begin_frame(0xFF000000u);
        learn_lead(s_show.began);
        s_show.began = fresh && !late && !s_show.held ? f->began : 0;
        s_show.held = late;
        if (!fresh && s_show.any) fromRam = s_show.fromRam;
        if (!fromRam) shown = ps3_video_show_gx(xfb, w, h);
        else if (!starting && s_scanRgb && cx_vi_scanout(sys, s_scanRgb, CX_EFB_W, CX_EFB_H, &w, &h) == 0 && w && h)
        {
            ps3_video_blit_rgb24(s_scanRgb, w, h);
            shown = 1;
        }
        if (!shown)
        {
            if (s_menuWall && !s_show.any) ps3_video_show_menu(NULL, s_menuWall); /* the page that says that the game is starting. After the pause it is another one, and does not belong here */
        }
        else if (s_menu.set.fps) ps3_video_show_fps(f->rate, f->speed);
        ps3_video_end_frame();
        if (fresh)
        {
            s_pictures = s_pictures + 1;
            s_show.picture = picture;
            s_show.fromRam = fromRam;
            s_show.any = 1;
        }
        s_show.fields = 0;
    }
}

#if CX_JIT_WIDE
/* ---- what the recompiler learns about a game: where its long pieces begin and which way the game goes there */

static int learn_io_out(void *user, void *p, u32 bytes)
{
    u64 n = 0;
    return sysLv2FsWrite(*(const s32 *)user, p, bytes, &n) || n != bytes;
}

static int learn_io_in(void *user, void *p, u32 bytes)
{
    u64 n = 0;
    return sysLv2FsRead(*(const s32 *)user, p, bytes, &n) || n != bytes;
}

/* One file for each game and version. With it the pieces are there again when the game is started the next time, without it they have to be found again: it
 * may go at any time */
static char s_learnFile[128];

static int learned_io(int in)
{
    s32 fd = -1;
    int rc;
    if (sysLv2FsOpen(s_learnFile, in ? SYS_O_RDONLY : SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &fd, 0666, NULL, 0) != 0) return -2;
    rc = cx_jit_t2_memory(s_sys->jit, in ? learn_io_in : learn_io_out, &fd, in);
    sysLv2FsClose(fd);
    return rc;
}

static void learned_load(const CxSystem *sys)
{
    u32 k;
    s_learnFile[0] = 0;
    if (!g_cxT2) return;
    for (k = 0; k < 6; k++)
        if (!((sys->gameId[k] >= '0' && sys->gameId[k] <= '9') || (sys->gameId[k] >= 'A' && sys->gameId[k] <= 'Z'))) return;
    snprintf(s_learnFile, sizeof(s_learnFile), "%s/%.6s_%u.bin", LEARN_DIR, sys->gameId, sys->bus.ram[7]);
    if (learned_io(1) == 0) CX_INFO("[ps3] what the recompiler has learned about this game is known from before");
}

static void learned_save(void)
{
    if (!s_learnFile[0] || cx_jit_t2_memory(s_sys->jit, NULL, NULL, 0)) return; /* nothing new */
    sysLv2FsMkdir(LEARN_DIR, 0777);
    if (learned_io(0)) CX_INFO("[ps3] %s cannot be written", s_learnFile);
}

/* The code memory keeps everything the recompiler makes until it starts over. A quarter of it goes for the start of a game like Mario Kart, and most of that is never needed again. So the
 * recompiler starts over when the start is done, in a moment in which the game needs little time, and later only when there is not much room left, in a loading screen. What it knows from
 * the last time is made ahead of time then, first the long pieces, a few in each field, then the short ones in the time that is left over: when a race begins, ten thousand of those are
 * needed at once, and to make them takes half a second */
static u32 s_fillMost = 80;             /* % of the code memory */

/* Uses some of the time that is left over, gives back what there is after that */
static u32 make_ahead(CxSystem *sys, u32 us)
{
    enum { LEAST_US = 3000,  /* whatever is made pushes the game out of the cache, so not for a small rest */
           ROOM_FILL = 62 }; /* the rest of the code memory is for what is new. The most useful pieces come first */
    CxJit *j = sys->jit;
    const u64 t0 = now_us();
    u32 gone;
    if (!j || !s_look.more || s_look.plan || us < LEAST_US) return us;
    do
    {
        const int left = cx_jit_known_make(j, 4, 64);
        gone = (u32)(now_us() - t0);
        if (left < 0) break; /* not where the game is now */
        if (!left || cx_jit_fill(j) >= ROOM_FILL)
        {
            s_look.more = 0;
            if (g_cxT2Stats.blocks != s_look.blocks) CX_INFO("[ps3] %u short pieces made ahead of time, the code memory is %u %% full", (u32)g_cxT2Stats.blocks - s_look.blocks, cx_jit_fill(j));
            s_look.blocks = (u32)g_cxT2Stats.blocks;
        }
    } while (s_look.more && gone + 500 < us);
    return gone < us ? us - gone : 0;
}

static void look_at_game(CxSystem *sys)
{
    enum { LOOK_FIELDS = 30, LOAD_BYTES = 1 << 20,
           AHEAD = 16,              /* long pieces in a field, 0.3 ms each: a loading screen gets longer by a second, but what comes after it does not have to wait for them */
           START_FIELDS = 300, START_LAST = 600, START_BLOCKS = 10000, QUIET_US = 8000, SAVE_FIELDS = 3 * 60 * 60,
           CALM_LOOKS = 20,         /* 10 s after a loading screen a game does what it is going to do for a while */
           ORDERS = 3 };
    CxJit *j = sys->jit;
    const u32 pieces = 3 + s_look.spare / 800; /* a long piece that nobody knows yet is made when the game is there: many while there is time to spare, a few when there is none */
    u64 disc;
    u32 fill, quiet, kb;
    int loading, over = 0;
    if (!j || !g_cxT2) /* the careful recompiler and the interpreter. Whoever has chosen them looks for a fault: what is to be written to the log must not get lost */
    {
        if (!s_menu.set.cpu || s_emuFrames % 300) return;
        kb = free_memory_kb();
        if (!s_look.leastKb || kb < s_look.leastKb) s_look.leastKb = kb;
        log_hold(1);
        return;
    }
    g_cxT2Gap = (int)(cx_hz() / 60 / pieces);
    if (j->stats.flushes != s_look.flushes)
    {
        s_look.flushes = j->stats.flushes;
        s_look.more = 1;
        if (s_look.over && !s_look.plan) /* it was full in the middle of the game */
        {
            s_look.plan = j->t2PlanReq = 1;
            s_look.calm = s_look.asked = s_look.asking = 0;
        }
    }
    if (s_look.plan)
    {
        if (j->t2PlanReq || cx_jit_t2_left()) j->t2Ahead = AHEAD + s_look.spare / 500;
        else
        {
            s_look.plan = 0;
            if (g_cxT2Stats.ahead != s_look.made) CX_INFO("[ps3] %u long pieces made ahead of time, the code memory is %u %% full", (u32)g_cxT2Stats.ahead - s_look.made, cx_jit_fill(j));
            s_look.made = (u32)g_cxT2Stats.ahead;
        }
    }
    if (++s_look.fields < LOOK_FIELDS) return;
    kb = free_memory_kb();
    if (!s_look.leastKb || kb < s_look.leastKb) s_look.leastKb = kb;
    disc = g_cxDiscStat.bytes - s_look.disc;
    quiet = s_look.slept >= LOOK_FIELDS * QUIET_US;
    s_look.disc = g_cxDiscStat.bytes;
    s_look.fields = s_look.slept = 0;
    if (s_look.plan) return;
    loading = disc >= LOAD_BYTES;
    fill = cx_jit_fill(j);
    if (loading ? fill >= s_fillMost : quiet && !s_look.over && s_emuFrames >= START_FIELDS && j->blockCount >= START_BLOCKS) over = s_look.over = 1;
    if (loading && quiet && s_look.order && s_look.orders < ORDERS)
    {
        s_look.orders++;
        over = s_look.over = 1;
    }
    if (over) s_look.order = 0;
    s_look.works = !loading && !quiet && !over;
    if (loading || over) s_look.calm = s_look.asked = 0;
    else if (!quiet && ++s_look.calm >= CALM_LOOKS && (!s_look.asked || s_look.again)) /* a menu has time enough anyhow */
    {
        s_look.asked = 1;
        s_look.again = 0;
        s_look.anew = (u32)g_cxT2Stats.ahead;
        s_look.asking = cx_jit_ask(j, 1);
    }
    if (loading) log_hold(1); /* now nobody minds that the disk is busy */
    if (over || (loading && s_emuFrames >= s_look.saved + SAVE_FIELDS))
    {
        s_look.saved = s_emuFrames;
        learned_save();
    }
    if (over)
    {
        j->flushReq = 1;
        CX_INFO("[ps3] the recompiler starts over: field %u, the code memory was %u %% full", (u32)s_emuFrames, fill);
    }
    if (over || (loading && (s_look.over || s_emuFrames >= START_LAST))) s_look.plan = s_look.more = j->t2PlanReq = 1; /* a game can also have loaded code */
}

/* What the recompiler finds out about the game while it runs, and the long pieces it makes then. While a game is new that is a lot of work, so it is done in the time that this field leaves over. Gives back
 * how much of that there is after it, in us */
static u32 learn_more(CxSystem *sys)
{
    enum { WATCH_LOOKS = 5,         /* what waits for the memory is looked for sooner than the order */
           ORDER_RAN = 2000, ORDER_FIT = 78, /* fewer pieces than that are not worth it, and not if so many % lie as they run */
           ORDER_NEW = 500,         /* long pieces made anew */
           EASY_US = 1600, HARD_US = 800 }; /* when the fields leave over that much, nothing is made in one that has no time. When it is less than the other, two pieces are made in each: it only gets better with them */
    CxJit *j = sys->jit;
    if (!j || !g_cxT2) return s_look.spare;
    s_look.easy = (15 * s_look.easy + s_look.spare) / 16;
    cx_jit_t2_time(j, s_look.spare);
    if (s_look.asking && !(s_look.asking = cx_jit_ask(j, 0)))
    {
        u32 fit;
        const u32 ran = cx_jit_asked(&fit);
        s_look.order = ran >= ORDER_RAN && fit < ORDER_FIT;
        if (ran) CX_INFO("[ps3] field %u: %u pieces run all the time, %u %% of them lie in that order", (u32)s_emuFrames, ran, fit);
    }
    cx_jit_tape_learn(j, s_look.asking || s_look.plan || !s_look.works || s_look.calm < WATCH_LOOKS ? 0 : s_look.asked ? 1 : -1, s_look.spare);
    if (cx_jit_tape_times() > s_look.taped)
    {
        s_look.taped = cx_jit_tape_times();
        if ((u32)g_cxT2Stats.ahead - s_look.anew >= ORDER_NEW) s_look.order = s_look.again = 1; /* they lie behind all the others, and some go another way now */
    }
    cx_jit_t2_spend(j, s_look.easy > EASY_US ? 0 : s_look.easy > HARD_US ? 1 : 2);
    return cx_jit_t2_left_us(j);
}
#endif

/* The controllers in a game. Right behind this the remote reports to the game: what a hand did until now is in it */
static u32 s_padReads, s_padUi;
/* This game is steered like Mario Kart, with the remote as a wheel */
static int is_wheel(const CxSystem *sys) { return !strncmp(sys->gameId, "RMC", 3); }

/* What a Wii game finds behind the remotes, and what the buttons are for it */
static void use_hold(int hold)
{
    static const u8 EXT[HOLDS] = { CX_WII_EXT_NONE, CX_WII_EXT_NUNCHUK, CX_WII_EXT_NONE, CX_WII_EXT_CLASSIC };
    int i;
    for (i = 0; i < 4; i++) g_cxWiiExt[i] = EXT[hold];
    memset(g_cxWiiIn, 0, sizeof(g_cxWiiIn));
    memset(g_cxWiiTiltIn, 0, sizeof(g_cxWiiTiltIn));
    g_cxWiiMplus = s_sys ? cx_game_profile(s_sys->gameId)->wiiMplus : 0; /* 1 or 2: a game that wants a MotionPlus, for Skyward Sword the hand has to turn farther than the screen is wide */
    g_cxWiiPtrWide = g_cxWiiMplus == 2 ? 280 : 110;
    g_cxWiimoteSideways = hold == HOLD_SIDEWAYS;
    /* A game with a pointer asks for the remote more than once in a field, and the real one reports 200 times a second. Mario Kart smooths what it gets, report by report: with one in
     * a field the steering is a field late, and a quick turn of the hands is taken for a pull at the wheel */
    g_cxWiiReports = hold != HOLD_SIDEWAYS ? 3 : s_sys && is_wheel(s_sys) ? 2 : 1;
    g_cxWiiStill = g_cxWiiReports == 2 ? 364 : 0; /* one degree in a field */
    g_cxWiiPtrStep = 0.04f;
    cx_wiimap_default(&s_map, 0);
    s_hold = hold;
}

static void read_pads(CxSystem *sys)
{
    CxPadState pads[4];
    u32 held = 0, pressed = 0;
    int i;
    ps3_pad_poll(pads, &held, &pressed);
    s_padUi |= pressed;
    s_padReads++;
    memcpy(sys->pads, pads, sizeof(pads));
    std::swap(sys->pads[0], sys->pads[s_player1]);
    if (!g_cxWii) return;
    for (i = 0; i < 4; i++)
    {
        const int pad = i == 0 ? s_player1 : i == s_player1 ? 0 : i;
        const s16 tilt = ps3_pad_tilt(pad);
        if (s_hold != HOLD_SIDEWAYS)
        {
            CxPadInput in;
            ps3_pad_input(pad, &in);
            cx_wiimap_apply(&s_map, &in, g_cxWiiExt[i], &g_cxWiiIn[i]);
            if (!s_menu.set.shake && ps3_pad_shaken(pad)) g_cxWiiIn[i].buttons |= 1u << CX_WII_SHAKE;
            continue;
        }
        g_cxWiiTiltIn[i] = is_wheel(sys) ? cx_wii_wheel(tilt) : tilt;
    }
}

static void on_field_cb(void *ctx, CxSystem *sys)
{
    u64 now = now_us();
    Field f;
    (void)ctx;
    s_emuFrames++;
    if (now - s_pace.us >= 1000000ULL)
    {
        u64 us = now - s_pace.us;
        u32 n = s_pictures;
        s_pace.speed = (u32)((sys->cpu.cycles - s_pace.cycles) * 100000000ULL / cx_hz() / us);
        s_pace.rate = (u32)(((n - s_pace.pictures) * 1000000ULL + us / 2) / us);
        s_pace.pictures = n;
        s_pace.us = now;
        s_pace.cycles = sys->cpu.cycles;
    }
    f.vi = sys->vi;
    f.speed = s_pace.speed;
    f.rate = s_pace.rate;
    f.redraw = s_systemMenu;
    f.began = s_step.due ? s_step.due : s_step.began;
    f.in = s_step.in;
    ps3_draw_then(sys, show_field, &f, sizeof(f));
    /* only now, or the picture would come later by the time it takes */
#if CX_JIT_WIDE
    look_at_game(sys);
#endif
    if (!g_cxWii) card_save(sys, 0);
    limit_speed(sys, now_us());
    read_pads(sys);
}

/* The settings the Xbox version gives every game, as far as they do not need its memory window or its vector unit. */
static void setup_cpu(CxSystem *sys, int fastMem)
{
    const CxGameProfile *game = cx_game_profile(sys->gameId);
    CxJit *j = sys->jit;
    sys->cpu.fastFpu = 2;               /* without it every floating point instruction goes through the interpreter */
    if (!j) return;
    j->checkStores = game->codeCheck;   /* 0: games flush the code they change; one that does not turns the check on by itself */
    if (j->checkStores == 2) cx_jit_ck_sites(j, g_cxCodeSites); /* where this version of the game has them: cx_region_boot() */
    if (j->checkStores == 2 && !j->ckSiteN) j->checkStores = 1;
    j->pollSkip = 7;                    /* a loop that only waits for a hardware register skips ahead to the next event */
    j->pollCharge = 2048;
    j->niFlush = 0;                     /* as on the Xbox 360: results that small stay as they are, and every sum is much faster */
    j->yieldAuto = g_cxYieldIdleForce < 0;
    j->yieldGap = 2000;
    j->downCount = 1;
    j->lateEvents = 1;
    j->gatherLimit = CX_JIT_GATHER_MAX;
    j->gatherStay = 3;
    j->codeStream = 65;                 /* 8 KB of code are fetched while the game is still in what lies before them */
    j->tape = 8;                        /* and data, by a list of what was needed the last time around: words that are read ahead */
    j->path = 5;
    j->tapeLearn = 1;
    j->t2Later = 1;                     /* what is new is made when the field is over: learn_more() */
    j->polyIC = !CX_JIT_WIDE;           /* in C++ the same place often calls different functions: several are remembered, not just the first. Not needed with the denser jump table */
    j->rfiNative = 1;                   /* the return from an exception, 7600 a second in New Super Mario Bros. Wii, without the interpreter */
    j->cacheLoops = 2;                  /* flushing a buffer line by line is one step, also in the middle of a function */
    j->hle = 1;                         /* library functions that we do ourselves: */
    j->hleMask = CX_JIT_HLE_REVERB | CX_JIT_HLE_THP; /* the big reverb of the Wii, it was 8 % of the time of New Super Mario Bros. Wii, and the pictures of a film */
    if (s_careful) /* when a game goes wrong this shows whether one of them has done it */
    {
        j->checkStores = 1;
        g_cxYieldIdle = 0;
        j->pollSkip = j->yieldAuto = j->rfiNative = j->scNative = j->decNative = j->cacheLoops = j->hle = 0;
        j->codeStream = j->tape = j->path = j->tapeLearn = 0;
        j->niFlush = 1;
    }
    if (fastMem)
    {
        j->fastMem = 1;                 /* every address counts as RAM; ps3_fault.* changes the places where that was wrong */
        j->noHpStores = 1;              /* the next two as on the Xbox 360 */
        j->r1h = 1;                     /* the stack keeps a register of its own */
    }
    j->sharedStores = 1;                /* what a store does outside the RAM is one routine and not code of its own each time: half the size */
    j->hotWant = PS3_JIT_BYTES / 32 * 15; /* and then both parts of the code memory are full at the same time */
    cx_jit_set_pins_lr(j, 6, 1);        /* starts the code memory over, so it comes last */
#if CX_JIT_WIDE
    {
        static const s8 pins[] = { 3, 1, 4, 0, 31, 34, 5, 6, 30, 11, 29, 28, 7 };
        j->hotWant = PS3_JIT_BYTES / 32 * 22; /* the slow way of an access is only made when it is needed, so the other part is small */
        cx_jit_set_pin_list(j, pins, sizeof(pins));
    }
    /* the second stage makes long pieces of the ways the game goes most of the time */
    g_cxT2 = j->fastMem && !cx_jit_t2_init(j);
    g_cxT2Other = 96;                   /* longer ones go on where another one begins: 2.6 %, as there is enough memory for the code now */
    learned_load(sys);
#endif
}

static int start_game(const std::string &path)
{
    char err[256];
    CxDisc *disc;
    int fastMem;
    u64 t0 = now_us();
    stop_game();
    s_useJit = s_menu.set.cpu != 1; /* here, because a game can begin anew by itself, with what has been set in the pause */
    s_careful = s_menu.set.cpu == 2;
    s_useRsx = !s_menu.set.draw;

    err[0] = 0;
    s_disc = cx_disc_open(path.c_str(), err, sizeof(err));
    if (!s_disc)
    {
        s_startError = std::string("This file cannot be opened") + (err[0] ? ": " : "") + err + ".";
        return -1;
    }

    /* A Wii disc as it is can only be read with the key of a Wii, see cx_wii_key_file() */
    if (cx_disc_needs_key(s_disc))
    {
        static const char *const KEYS[] = { "/dev_hdd0/ROMS/keys.bin", "/dev_usb000/ROMS/keys.bin", "/dev_usb001/ROMS/keys.bin" };
        const char *found = NULL;
        int i, there = -1;
        for (i = 0; i < 3 && there; i++)
        {
            const int now = cx_wii_key_file(KEYS[i]);
            if (now == -1) continue;
            there = now;
            found = KEYS[i];
        }
        if (there || !cx_wii_readable(s_disc))
        {
            CX_ERROR("[ps3] %s is encrypted, and %s", path.c_str(), !found ? "there is no keys.bin" : there ? "keys.bin is something else" : "keys.bin does not fit");
            s_menu.panel = !found ? std::string("This game is encrypted\nConvert your dump to RVZ with Dolphin on a PC. That is the best way, and it saves a lot of space.\nOr copy keys.bin, the keys of your own Wii, to /dev_hdd0/ROMS/")
                : std::string("keys.bin does not fit\nThe file ") + found + (there ? " is not the one with the keys of a Wii." : " does not open this game.") +
                    "\nUse the keys.bin that BootMii makes from your own Wii, or convert your dump to RVZ. RVZ needs no keys and saves a lot of space.";
            s_startError.clear();
            cx_disc_close(s_disc);
            s_disc = NULL;
            return -4;
        }
    }

    /* The mode lays out the machine (second memory bank, CPU clock, IOS), so it is set before the system is created */
    cx_wii_set_mode(cx_disc_is_wii(s_disc));
    {
        u8 id[8] = "";
        cx_disc_read(s_disc, 0, id, 6);
        if (g_cxWii) g_cxWiiLanguage = lib_language(&s_menu, (const char *)id, 1);
        else g_cxSramLanguage = lib_language(&s_menu, (const char *)id, 0);
        CX_INFO("[ps3] the language for the game is number %d", g_cxWii ? g_cxWiiLanguage : g_cxSramLanguage);
    }
    if (g_cxWii)
    {
        snprintf(g_cxNandRoot, sizeof(g_cxNandRoot), "%s", NAND_DIR);
        g_cxWiiWidescreen = s_menu.set.shape ? s_menu.set.shape == 1 : ps3_video_wide(); /* what the owner of a Wii sets by hand; the game draws for this shape */
        memset(g_cxWiiIn, 0, sizeof(g_cxWiiIn));
        memset(g_cxWiiTiltIn, 0, sizeof(g_cxWiiTiltIn));
        g_cxWiiTiltDeg = 90; /* the remote is tilted exactly as far as the controller */
        g_cxWiiTiltNow = 1;  /* and as fast */
        g_cxWiiPadOnce = 1; /* or whoever presses a button twice where players register would be two of them */
        ps3_pad_sensors(1);
    }
    CX_INFO("[ps3] %s: %s disc, %u KB free", path.c_str(), g_cxWii ? "Wii" : "GameCube", free_memory_kb());

    /*
     * The recompiler can leave out the check in front of each access to the game's memory if all addresses of the game are one range and
     * LV2 reports the few accesses that hit no RAM. Where it gives no such range, or no code can run, everything works as without
     */
    cx_bus_use_window(s_useJit);
#if CX_JIT_WIDE
    s_sys = cx_jit_new_system();
#else
    s_sys = (CxSystem *)calloc(1, sizeof(CxSystem));
#endif
    if (!s_sys || cx_system_init(s_sys) != 0)
    {
        stop_game();
        CX_ERROR("[ps3] no memory for the %s, %u KB free", g_cxWii ? "Wii" : "GameCube", free_memory_kb());
        s_startError = "There is not enough memory for this game.";
        return -2;
    }

    s_sys->onField = on_field_cb;
    s_sys->fieldCtx = NULL;
    g_cxViPatience = 40;
    g_cxDrawField = 1;
    g_cxIpcDirect = 1;
    s_sys->audioSink = ps3_audio_sink;
    ps3_audio_fresh();
    s_sys->audioUser = NULL;

    ps3_disc_start();
    disc = s_disc;
    s_disc = NULL;
    if (cx_system_boot_disc(s_sys, disc) != 0)
    {
        stop_game();
        s_startError = "This game does not start. Is the file complete?";
        return -3;
    }
    if (!g_cxWii)
    {
        cx_system_load_fonts(s_sys, APP_DIR "/data/sys"); /* free letters in the place of those in the ROM of a GameCube, for games that write with them */
        card_insert(s_sys);
        ps3_card_begin(s_sys);
    }
    if (g_cxWii)
    {
        const int ext = cx_game_profile(s_sys->gameId)->wiiExt;
        use_hold(s_hold >= 0 ? s_hold : ext == CX_WII_EXT_NUNCHUK ? HOLD_NUNCHUK : ext ? HOLD_CLASSIC : HOLD_SIDEWAYS);
    }

    fastMem = 0;
    if (s_useJit)
    {
        const char *why = NULL;
        if (ps3_jit_open() != 0) why = "this console gives no memory that can run code (it needs Cobra or HEN)";
        else if (cx_jit_init(s_sys, ps3_jit_code_mem(), PS3_JIT_BYTES, ps3_jit_flush_icache) != 0) why = "no memory for the JIT";
        if (why)
        {
            ps3_jit_close();
            s_useJit = 0;
            CX_ERROR("[ps3] %s, %u KB free: running the interpreter", why, free_memory_kb());
            if (s_menu.note.empty()) s_menu.note = "No recompiler on this console, so games are slow: it needs Cobra or HEN.";
        }
        else
        {
            cx_gx_vtxjit_init(ps3_jit_loader_mem(), PS3_JIT_LOADER_BYTES, ps3_jit_flush_icache, 0);
            fastMem = !s_careful && g_cxWindow && s_sys->bus.ram == g_cxWindow && (!CX_JIT_WIDE || (u32)(uintptr_t)g_cxWindow == 0x80000000u) && ps3_fault_open(g_cxWindow) == 0;
            /* A quarter of the window belongs to the SPEs and is not caught. Only a game with a page table can have addresses there, and
             * seeing that the window is not a full one the recompiler goes back to checking each access as soon as a game makes one */
            if (fastMem) g_cxWindowSize = CX_WIN_FULL / 4 * 3;
        }
    }
    setup_cpu(s_sys, fastMem);
    ps3_dsp_start(s_sys);
#if FILMS_ON_SPE
    ps3_thp_start();
#endif
    s_sys->softGpu = 1;
    if (s_useRsx)
    {
        g_cxDlCheck = cx_game_profile(s_sys->gameId)->dlCheck ? cx_game_profile(s_sys->gameId)->dlCheck : 8;
        ps3_gx_start(s_sys);
        ps3_draw_start(s_sys);
        cx_bus_map_efb(&s_sys->bus, ps3_gx_peek, NULL, s_sys); /* a game may look at single pixels */
    }
    CX_INFO("[ps3] started in %u ms with the %s, drawing: %s, %u KB free; the game's memory is at %08X, the code at %08X", (u32)((now_us() - t0) / 1000),
            fastMem ? "JIT, fast memory" : s_useJit ? s_careful ? "careful JIT" : "JIT" : "interpreter", s_useRsx ? "RSX" : "software", free_memory_kb(), (u32)(uintptr_t)s_sys->bus.ram,
            s_useJit ? (u32)(uintptr_t)ps3_jit_code_mem() : 0u);

    s_emuFrames = 0;
    memset(&s_show, 0, sizeof(s_show));
    memset(&s_pace, 0, sizeof(s_pace));
    memset(&s_step, 0, sizeof(s_step));
    s_lead = LEAD_FIRST;
    s_leftOut = s_queued = s_inStep = 0;
#if CX_JIT_WIDE
    memset(&s_look, 0, sizeof(s_look));
    s_look.more = 1;
#endif
    s_pictures = 0;
    s_pace.us = s_pace.limitUs = now_us();
    s_pace.cycles = s_pace.limitCycles = s_step.cycles = s_sys->cpu.cycles;
    s_inGame = 1;
    come_first(1);
    log_hold(1);
    return 0;
}

/* ---- the menu */

static int menu_memory(int on)
{
    enum { ALL = 1 << 20, LETTERS = 512 << 10 }; /* the first half is for some rows of the picture at a time */
    if (on && !s_menuPx)
    {
        sys_mem_addr_t a = 0;
        if (sysMemoryAllocate(ALL, SYS_MEMORY_PAGE_SIZE_1M, &a) == 0) s_menuPx = (u32 *)(uintptr_t)a;
        if (s_menuPx) ui_letters((u8 *)s_menuPx + ALL - LETTERS, LETTERS);
    }
    else if (!on && s_menuPx)
    {
        ui_letters(NULL, 0);
        sysMemoryFree((sys_mem_addr_t)(uintptr_t)s_menuPx);
        s_menuPx = NULL;
    }
    return s_menuPx != NULL;
}

/* What has been set holds at once, also for the game that is paused. The processor and the drawing: see start_game() */
static void use_settings(const MenuSet *s)
{
    ps3_video_shape(s->shape);
    ps3_audio_volume(menu_volume(s));
    ps3_pad_shaking(!s->shake);
    g_cxWiiWheelAt = (float)menu_limit(s);
}

static void show_drawn(void)
{
    static int told;
    const u64 t0 = now_us();
    const int rows = ps3_video_show_menu(s_menuNew ? s_menuPx : NULL, s_menuWall);
    if (rows && told++ < 8) CX_INFO("[menu] %d rows drawn in %u us", rows, (u32)(now_us() - t0));
    s_menuNew = 0;
}

/* The menu over the picture of the game. While a game runs only the thread that draws for it may talk to the RSX */
static void show_pause(CxSystem *sys, const void *arg)
{
    u32 w = 0, h = 0, line = 0;
    const u32 xfb = cx_vi_xfb_top(sys);
    (void)arg;
    cx_vi_xfb_layout(sys, &w, &h, &line);
    ps3_video_begin_frame(0xFF000000u);
    if (s_menuWall || !s_show.any) {} /* a page that covers the game */
    else if (!s_show.fromRam) ps3_video_show_gx(xfb, w, h);
    else if (s_scanRgb && cx_vi_scanout(sys, s_scanRgb, CX_EFB_W, CX_EFB_H, &w, &h) == 0 && w && h) ps3_video_blit_rgb24(s_scanRgb, w, h);
    show_drawn();
    ps3_video_end_frame();
}

static void show_menu(int redraw)
{
    if (redraw)
    {
        s_menuWall = menu_draw(&s_menu);
        s_menuNew = 1;
    }
    if (s_inGame)
    {
        ps3_draw_then(s_sys, show_pause, NULL, 0);
        cx_gpu_ring_sync(s_sys); /* and then the picture may be drawn again */
        return;
    }
    ps3_video_begin_frame(0xFF000000u);
    show_drawn();
    ps3_video_end_frame();
}

/* A direction that is held goes on by itself */
static u32 again(u32 held, u32 pressed)
{
    enum { SIDES = PS3_UI_UP | PS3_UI_DOWN | PS3_UI_LEFT | PS3_UI_RIGHT, WAIT = 24, EVERY = 6 };
    static u32 side;
    static int turns;
    if (pressed || (held & SIDES) != side)
    {
        side = held & SIDES;
        turns = 0;
        return pressed;
    }
    return side && ++turns >= WAIT && !((turns - WAIT) % EVERY) ? side : 0;
}

static void click(int sound) /* MenuSound */
{
    if (sound == MENU_QUIET) return;
    ps3_audio_click(sound < MENU_CHOSEN ? CLICK_MOVE : sound == MENU_CHOSEN ? CLICK_CHOOSE : sound == MENU_WENT_BACK ? CLICK_BACK : CLICK_NO, sound == MENU_LOWER ? 94 : sound == MENU_HIGHER ? 106 : 100);
}

/* One picture of the menu. What it wants done now: MenuAsk */
static u64 s_deaf; /* until then Cross does nothing in the menu: somebody may have wanted to skip the start picture and come a moment too late */
static int menu_turn(int fresh)
{
    static int noteLeft, unsaved;
    static u32 turns;
    Menu *m = &s_menu;
    CxPadState pads[4];
    u32 held = 0, pressed = 0, there = 0;
    int i, ask, sound, redraw = fresh;
    const int screen = m->screen;
    sysUtilCheckCallback();
    ps3_pad_sensors(m->screen == MENU_CONTROLS || (s_inGame && g_cxWii));
    ps3_pad_poll(pads, &held, &pressed);
    pressed = again(held, pressed);
    if (now_us() < s_deaf) pressed &= ~PS3_UI_ACCEPT;
    if (fresh) noteLeft = 0;
    if (pressed)
    {
        m->note.clear();
        redraw = 1;
    }
    ask = menu_press(m, pressed, &sound);
    if (ask == MENU_CHANGED)
    {
        use_settings(&m->set);
        if (s_inGame && g_cxWii && m->playing >= 0 && menu_hold(&m->games[m->playing]) != s_hold) use_hold(menu_hold(&m->games[m->playing]));
        unsaved = 1;
        ask = MENU_NOTHING;
    }
    if (pressed) click(sound);
    if (unsaved && (m->screen != screen || ask != MENU_NOTHING))
    {
        lib_save(m);
        unsaved = 0;
    }
    if (m->note.empty()) noteLeft = 0;
    else if (!noteLeft) noteLeft = 200;
    else if (!--noteLeft)
    {
        m->note.clear();
        redraw = 1;
    }
    for (i = 0; i < 4; i++)
    {
        const int pad = !s_inGame ? i : i == 0 ? s_player1 : i == s_player1 ? 0 : i; /* as read_pads() gives them to the game */
        if (pads[pad].connected) there |= 1u << i;
    }
    if (there != m->pads) m->pads = there, redraw = 1;
    if (!(turns++ & 63) && lib_clock(m)) redraw = 1;
    if (m->screen == MENU_CONTROLS)
    {
        const float d = (float)ps3_pad_tilt(ps3_pad_last()) * (90.0f / 32767.0f), by = d - m->degrees;
        const int pulled = ps3_pad_jerked(ps3_pad_last());
        if (by > 0.4f || by < -0.4f) m->degrees = d, redraw = 1;
        if (pulled != m->pulled) m->pulled = pulled, redraw = 1;
    }
    {
        static u64 last;
        static int tested;
        const u64 now = now_us();
        const int went = menu_test(m, (float)(now - last) * 0.000001f);
        last = now;
        if (went || tested) redraw = 1;
        if (m->test && !tested) ps3_pad_moves_begin();
        tested = m->test;
        if (went == 2)
        {
            m->note = ps3_pad_moves_save(APP_DIR "/moves_test.bin") ? "The movements could not be saved." : "Thank you. The movements are saved.";
            ps3_pad_moves_begin();
        }
        ps3_pad_moves_step(menu_test_step(m));
    }
    if (menu_fade(m)) redraw = 1;
    if (!s_inGame && !redraw && !held && lib_cover(m)) redraw = 1;
    show_menu(redraw);
    return ask;
}

/* The picture at the start: where TEE is to be found. It stays for five seconds or until somebody presses Cross, and the games are looked for
 * behind it. 0: it is over */
static int start_picture(int first)
{
    enum { START_US = 5000000, SEEN_UP = 3 }; /* Cross may still be down from the XMB: it has to be seen up first, in more than one picture */
    static u64 until;
    static int up;
    const u64 now = now_us();
    CxPadState pads[4];
    u32 held = 0, pressed = 0;
    if (first) until = now + START_US;
    if (!until) return 0;
    sysUtilCheckCallback();
    ps3_pad_poll(pads, &held, &pressed);
    if (now >= until || (pressed & PS3_UI_ACCEPT && up >= SEEN_UP) || s_exitReq || !s_menuPx)
    {
        CX_INFO("[menu] the start picture was there for %u ms", (u32)((now + START_US - until) / 1000));
        if (now >= until) s_deaf = now + 700000;
        else if (!s_exitReq) click(MENU_CHOSEN);
        until = 0;
        return 0;
    }
    up = held & PS3_UI_ACCEPT ? 0 : up + 1;
    s_menuWall = menu_draw_start((float)(until - now) / (float)START_US);
    s_menuNew = 1;
    ps3_video_begin_frame(0xFF000000u);
    show_drawn();
    ps3_video_end_frame();
    return 1;
}

/* A line over the menu before something that takes a while */
static void menu_say(const std::string &s)
{
    if (start_picture(0)) return;
    s_menu.note = s;
    show_menu(1);
}

static void say_scan(int done, int all)
{
    char t[64];
    sysUtilCheckCallback();
    snprintf(t, sizeof(t), "Reading game %d of %d", done + 1, all);
    menu_say(t);
}

static void scan(void)
{
    menu_say("Looking for games");
    lib_scan(&s_menu, say_scan);
    s_menu.note.clear();
}

static void play(void)
{
    Menu *m = &s_menu;
    MenuGame *g = (MenuGame *)menu_game(m);
    const std::string path = g->path;
    const u32 before = g->played;
    size_t i;
    menu_say("Starting " + g->title + ". START and SELECT open the menu.");
    s_player1 = ps3_pad_last();
    s_hold = g->wii ? menu_hold(g) : -1;
    lib_clock(m);
    g->played = m->now;
    lib_save(m); /* now: what is written to the hard disk while the game runs stops it for a moment */
    m->note.clear();
    lib_covers_free(m);
    menu_memory(0);
    if (start_game(path) != 0)
    {
        g->played = before;
        menu_memory(1);
        m->note = s_startError;
        click(MENU_REFUSED);
        lib_save(m);
        return;
    }
    ps3_pad_moves_begin();
    lib_choose(m, path);
    for (i = 0; i < m->games.size(); i++)
        if (m->games[i].path == path) m->playing = (int)i;
}

/* START and SELECT in a game. The game stands still until this returns */
static void pause_game(void)
{
    Menu *m = &s_menu;
    int ask = MENU_RESUME, i; /* without memory for the menu the game goes on: nobody has said that it is to end */
    ps3_audio_hush();
    cx_gpu_ring_sync(s_sys);
    come_first(0);
    if (g_cxWii) ps3_pad_moves_save(APP_DIR "/moves_game.bin");
    if (menu_memory(1))
    {
        m->screen = m->back = MENU_PAUSE;
        m->item = m->row = 0;
        click(MENU_CHOSEN);
        for (i = 1, ask = MENU_NOTHING; ask != MENU_RESUME && ask != MENU_LEAVE && !s_exitReq; i = 0) ask = menu_turn(i);
        menu_memory(0);
        m->note.clear();
    }
    if (ask == MENU_RESUME)
    {
        ps3_pad_sensors(g_cxWii);
        for (i = 0; i < 60; i++) /* the button that closed the menu is not one for the game */
        {
            CxPadState pads[4];
            u32 held = 0;
            ps3_pad_poll(pads, &held, NULL);
            if (!held) break;
            usleep(16000);
        }
        s_show.fields = 4; /* without the menu at once */
        s_pace.us = now_us();
        s_pace.limitUs = pace_from(s_pace.us);
        s_pace.cycles = s_pace.limitCycles = s_sys->cpu.cycles;
        s_pace.pictures = s_pictures;
        come_first(1);
        return;
    }
    stop_game();
    m->playing = -1;
    m->screen = m->back = MENU_LIBRARY;
    menu_memory(1);
}

/* The game has reset its console, then it begins anew, or it has left for the menu of the console, then the library is there again. See g_cxLeaveAsked */
static void game_left(void)
{
    static u64 s_again; /* when a game has begun anew the last time */
    Menu *m = &s_menu;
    const int again = g_cxLeaveAsked == 1 && m->playing >= 0 && m->playing < (int)m->games.size();
    const u64 now = now_us();
    g_cxLeaveAsked = 0;
    cx_gpu_ring_sync(s_sys);
    if (g_cxWii) ps3_pad_moves_save(APP_DIR "/moves_game.bin");
    if (again && now - s_again > 10000000)
    {
        const std::string path = m->games[m->playing].path;
        const u32 code = s_sys->pi.resetCode & ~7u;
        CX_INFO("[ps3] the game has reset its console, so it begins anew");
        s_again = now;
        if (start_game(path) == 0)
        {
            if (!g_cxWii) s_sys->pi.resetCode = code; /* what it has written there it can ask for now */
            ps3_pad_moves_begin();
            return;
        }
        m->note = s_startError;
    }
    else if (again)
    {
        CX_WARN("[ps3] the game has reset its console again within 10 seconds");
        m->note = "This game resets its console again and again.";
    }
    else CX_INFO("[ps3] the game has left for the menu of its console");
    stop_game();
    m->playing = -1;
    m->screen = m->back = MENU_LIBRARY;
    menu_memory(1);
}

int main(int argc, char *argv[])
{
    char spes[128] = "not started";
    int fresh = 1;
    u64 began;

    (void)argc;
    (void)argv;

    g_cxLowMem = 1;
    sysUtilRegisterCallback(0, sysutil_cb, NULL);
    log_open();
    cx_log_set_sink(log_sink);
    CX_INFO("[ps3] " MENU_NAME " " MENU_VERSION ", based on HarissaCube %s, %u KB free", CX_VERSION_STRING, free_memory_kb());
    cx_fenv_init();

    if (ps3_video_init() != 0)
        return -1;
    ps3_pad_init();
    began = now_us();
    menu_init(&s_menu);
    if (menu_memory(1)) start_picture(1);
    ps3_audio_init();

    s_scanRgb = (u8 *)memalign(128, (size_t)CX_EFB_W * CX_EFB_H * 3u + 128u);

    ps3_spe_start();
    ps3_spe_selftest(spes, sizeof(spes));

    start_picture(0);
    lib_load(&s_menu);
    use_settings(&s_menu.set);
    lib_clock(&s_menu);
    while (menu_fade(&s_menu)) {}
    if (s_menuPx) scan();
    CX_INFO("[menu] ready %u ms after the pads were", (u32)((now_us() - began) / 1000));
    while (start_picture(0)) {}
    while (menu_fade(&s_menu)) {}
    CX_INFO("[ps3] %u games, %u KB free", (u32)s_menu.games.size(), free_memory_kb());

    while (!s_exitReq)
    {
        if (!s_inGame)
        {
            if (!s_menuPx) break;
            switch (menu_turn(fresh))
            {
            case MENU_PLAY: play(); break;
            case MENU_SCAN: scan(); break;
            case MENU_TEST:
            {
                char code[128] = "";
                int ok;
                menu_say("Testing");
                ok = ps3_jit_selftest(code, sizeof(code));
                s_menu.report = std::string(code) + ". " + spes + ".";
                s_menu.note = ok ? "Self-test passed." : "Self-test failed.";
                break;
            }
            default: fresh = 0; continue;
            }
            fresh = 1;
        }
        else
        {
            static u32 turns, reads;
            u32 pressed;
            /* it takes 50 to 80 us: once in 8 pictures is enough to hear of the PS button and of the end */
            if (!(++turns & 7)) sysUtilCheckCallback();
            if (reads == s_padReads) read_pads(s_sys); /* the game has no picture yet, or none any more */
            reads = s_padReads;
            pressed = s_padUi;
            s_padUi = 0;
            if (pressed & PS3_UI_MENU)
            {
                pause_game();
                fresh = 1;
                continue;
            }

            /* Run ~1 frame slice (~8M cycles at 486MHz / 60Hz) */
            if (s_useJit && s_sys->jit)
                cx_jit_run(s_sys, 8000000ULL);
            else
                cx_system_run(s_sys, 2000000ULL);
            if (g_cxLeaveAsked)
            {
                game_left();
                fresh = 1;
            }
        }
    }

    stop_game();
    lib_covers_free(&s_menu);
    menu_memory(0);
    if (s_scanRgb) { free(s_scanRgb); s_scanRgb = NULL; }
    ps3_spe_stop();
    ps3_audio_shutdown();
    ps3_pad_shutdown();
    ps3_video_shutdown();
    if (s_logFd >= 0) sysLv2FsClose(s_logFd);
    return 0;
}
