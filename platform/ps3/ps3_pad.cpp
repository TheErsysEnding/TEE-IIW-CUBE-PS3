// HarissaCube PS3 Port - DualShock 3 / Sixaxis Input
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_pad.h"
#include "ps3_motion.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <io/pad.h>

static u32 s_prevUi[4];
static int s_lastPad;
static padData s_last[4];       /* a console only reports changes: no data means that nothing changed since */

static Ps3Motion s_motion[4];
static int s_sensors, s_sensorsSet[4], s_noShake;

/* A movement as it is kept: the sensors, the tilt in hundredths of a degree, and bits: 0-3 the step of the test, 4 pulled up, 5 L1 or R1, 6 R2, 7 cross,
 * 8 circle, 9 square, 10 something new came from the controller, 11-15 the milliseconds since the last one */
struct Moved { u16 raw[4]; s16 tilt; u16 bits; };
enum { MOVES = 8 * 60 * 60 };
static Moved *s_moves;
static u32 s_movesN;
static int s_movesStep;

/* Standard GameCube controller button bits used by HarissaCube CxPadState */
enum
{
    GC_LEFT  = 0x0001,
    GC_RIGHT = 0x0002,
    GC_DOWN  = 0x0004,
    GC_UP    = 0x0008,
    GC_Z     = 0x0010,
    GC_R     = 0x0020,
    GC_L     = 0x0040,
    GC_A     = 0x0100,
    GC_B     = 0x0200,
    GC_X     = 0x0400,
    GC_Y     = 0x0800,
    GC_START = 0x1000,
    WII_B    = 0x2000               /* the trigger of a remote that is held sideways, see wii_in() */
};

/* The time base of the processor: 79.8 million a second. Its lower half can read as 0 for a moment */
static u64 ticks(void)
{
    u64 t;
    do __asm__ volatile("mftb %0" : "=r"(t)); while (!(u32)t);
    return t;
}

void ps3_pad_sensors(int on) { s_sensors = on != 0; }
void ps3_pad_shaking(int on) { s_noShake = !on; }

s16 ps3_pad_tilt(int port)
{
    const float a = s_motion[port].out / 1.5707963f;
    if (!s_sensors || !ps3_motion_works(&s_motion[port])) return 0;
    return a > -0.006f && a < 0.006f ? 0 : (s16)(a * 32767.0f);         /* half a degree is a steady hand */
}

int ps3_pad_jerked(int port) { return s_sensors && s_motion[port].jerk > 0.0f; }
int ps3_pad_shaken(int port) { return s_sensors && s_motion[port].jolt > 0.0f; }

static CxPadInput s_input[4];
void ps3_pad_input(int port, CxPadInput *in) { *in = s_input[port]; }

static s16 stick(int v) { return (s16)((v - 128) * (v < 128 ? 255 : 258)); } /* 0 to 255, 128 is the middle */

static void input_note(CxPadInput *in, const padData *d)
{
    const int both = d->BTN_START && d->BTN_SELECT; /* that is the menu */
    u16 b = 0;
    if (d->BTN_UP)       b |= CX_XB_DPAD_UP;
    if (d->BTN_DOWN)     b |= CX_XB_DPAD_DOWN;
    if (d->BTN_LEFT)     b |= CX_XB_DPAD_LEFT;
    if (d->BTN_RIGHT)    b |= CX_XB_DPAD_RIGHT;
    if (d->BTN_CROSS)    b |= CX_XB_A;
    if (d->BTN_CIRCLE)   b |= CX_XB_B;
    if (d->BTN_SQUARE)   b |= CX_XB_X;
    if (d->BTN_TRIANGLE) b |= CX_XB_Y;
    if (d->BTN_L1)       b |= CX_XB_LEFT_SHOULDER;
    if (d->BTN_R1)       b |= CX_XB_RIGHT_SHOULDER;
    if (d->BTN_R3)       b |= CX_XB_RIGHT_THUMB;
    if (d->BTN_L3 || (d->BTN_SELECT && !both)) b |= CX_XB_LEFT_THUMB;
    if (d->BTN_START && !both) b |= CX_XB_START;
    in->buttons = b;
    in->lt = d->BTN_L2 ? 255 : 0;
    in->rt = d->BTN_R2 ? 255 : 0;
    in->lx = stick(d->ANA_L_H & 255), in->ly = stick(255 - (d->ANA_L_V & 255));
    in->rx = stick(d->ANA_R_H & 255), in->ry = stick(255 - (d->ANA_R_V & 255));
}

void ps3_pad_moves_begin(void)
{
    if (!s_moves) s_moves = (Moved *)malloc(MOVES * sizeof(Moved));
    s_movesN = 0;
}

void ps3_pad_moves_step(int step) { s_movesStep = step; }

int ps3_pad_moves_save(const char *path)
{
    const u32 n = s_movesN < MOVES ? s_movesN : MOVES, first = s_movesN - n;
    u32 head[4] = { 0x48434D56u, 1, n, sizeof(Moved) }, i; /* HCMV */
    FILE *f;
    int bad;
    if (!s_moves || !n || !(f = fopen(path, "wb"))) return -1;
    bad = fwrite(head, sizeof(head), 1, f) != 1;
    i = first % MOVES;
    bad |= fwrite(s_moves + i, sizeof(Moved), n - (first ? i : 0), f) != n - (first ? i : 0);
    if (first && i) bad |= fwrite(s_moves, sizeof(Moved), i, f) != i;
    return fclose(f) || bad ? -1 : 0;
}

static void moves_note(const padData *d, const Ps3Motion *m, int fresh, u32 ms)
{
    Moved *o;
    if (!s_moves) return;
    o = &s_moves[s_movesN++ % MOVES];
    o->raw[0] = (u16)d->SENSOR_X, o->raw[1] = (u16)d->SENSOR_Y, o->raw[2] = (u16)d->SENSOR_Z, o->raw[3] = (u16)d->SENSOR_G;
    o->tilt = (s16)(m->out * 5729.578f);
    o->bits = (u16)(s_movesStep | (m->jerk > 0.0f) << 4 | (d->BTN_L1 || d->BTN_R1) << 5 | (d->BTN_R2 != 0) << 6 | (d->BTN_CROSS != 0) << 7 | (d->BTN_CIRCLE != 0) << 8 |
        (d->BTN_SQUARE != 0) << 9 | (fresh != 0) << 10 | (ms > 31 ? 31 : ms) << 11);
}

int ps3_pad_init(void)
{
    return ioPadInit(7);
}

void ps3_pad_shutdown(void)
{
    ioPadEnd();
}

void ps3_pad_poll(CxPadState outPads[4], u32 *uiHeld, u32 *uiPressed)
{
    static padInfo pinfo;
    static u32 polls;
    padData pdata;
    u32 held = 0, pressed = 0;
    int i, fresh;
    static u64 last;
    const u64 now = ticks();
    const float dt = (float)(now - last) * (1.0f / 79800000.0f);
    last = now;

    /* which controllers there are takes 20 us to ask, what one of them does only 3: twice a second is enough */
    if (!(polls++ & 31))
    {
        memset(&pinfo, 0, sizeof(pinfo));
        ioPadGetInfo(&pinfo);
    }

    for (i = 0; i < 4; i++)
    {
        CxPadState *dst = &outPads[i];
        u32 ui = 0;
        memset(dst, 0, sizeof(*dst));
        memset(&s_input[i], 0, sizeof(s_input[i]));
        dst->stickX = 128;
        dst->stickY = 128;
        dst->cX = 128;
        dst->cY = 128;

        if (!pinfo.status[i])
        {
            memset(&s_last[i], 0, sizeof(s_last[i]));
            memset(&s_motion[i], 0, sizeof(s_motion[i]));
            s_sensorsSet[i] = 0;
            s_prevUi[i] = 0;
            continue;
        }
        if (s_sensorsSet[i] != s_sensors)
        {
            ioPadSetSensorMode(i, s_sensors ? PAD_SENSOR_MODE_ON : PAD_SENSOR_MODE_OFF);
            memset(&s_motion[i], 0, sizeof(s_motion[i]));
            s_sensorsSet[i] = s_sensors;
        }
        memset(&pdata, 0, sizeof(pdata));
        fresh = ioPadGetData(i, &pdata) == 0 && pdata.len > 0;
        if (fresh) s_last[i] = pdata;
        if (s_last[i].len <= 0) continue;
        pdata = s_last[i];
        /* also if nothing is new: it is held still then, and what is smoothed has to come to where it is held */
        if (s_sensors && pdata.len >= 24)
        {
            const int raw[4] = { pdata.SENSOR_X, pdata.SENSOR_Y, pdata.SENSOR_Z, pdata.SENSOR_G };
            ps3_motion_step(&s_motion[i], raw, dt);
            if (i == s_lastPad) moves_note(&pdata, &s_motion[i], fresh, (u32)(dt * 1000.0f + 0.5f));
        }

        dst->connected = 1;
        input_note(&s_input[i], &pdata);
        u16 b = 0;
        if (pdata.BTN_LEFT)     b |= GC_LEFT;
        if (pdata.BTN_RIGHT)    b |= GC_RIGHT;
        if (pdata.BTN_DOWN)     b |= GC_DOWN;
        if (pdata.BTN_UP)       b |= GC_UP;
        if (pdata.BTN_CROSS)    b |= GC_A;
        if (pdata.BTN_CIRCLE)   b |= GC_B;
        if (pdata.BTN_SQUARE)   b |= GC_X;
        if (pdata.BTN_TRIANGLE) b |= GC_Y;
        if (!s_sensors)
        {
            if (pdata.BTN_R1)   b |= GC_Z;
        }
        else /* a Wii game. B is what drifts in Mario Kart */
        {
            if (pdata.BTN_R1 || pdata.BTN_L1) b |= WII_B;
            if (pdata.BTN_SELECT && !pdata.BTN_START) b |= GC_Z; /* - */
        }
        if (pdata.BTN_L2)       b |= GC_L;
        if (pdata.BTN_R2)       b |= GC_R;
        if (pdata.BTN_START)    b |= GC_START;
        if (s_motion[i].jerk > 0.0f && !s_noShake) b |= GC_R;
        dst->buttons = b;

        /* DualShock 3 analog axes: 0=left/top, 255=right/bottom; GC Y is inverted (up=255) */
        dst->stickX = (u8)(pdata.ANA_L_H & 0xFF);
        dst->stickY = (u8)(255 - (pdata.ANA_L_V & 0xFF));
        dst->cX     = (u8)(pdata.ANA_R_H & 0xFF);
        dst->cY     = (u8)(255 - (pdata.ANA_R_V & 0xFF));
        dst->trigL  = pdata.BTN_L2 ? 255 : 0;
        dst->trigR  = pdata.BTN_R2 ? 255 : 0;

        /* every controller works the menu: the one in use is not always the first */
        if (pdata.BTN_UP)       ui |= PS3_UI_UP;
        if (pdata.BTN_DOWN)     ui |= PS3_UI_DOWN;
        if (pdata.BTN_LEFT)     ui |= PS3_UI_LEFT;
        if (pdata.BTN_RIGHT)    ui |= PS3_UI_RIGHT;
        if (pdata.BTN_CROSS)    ui |= PS3_UI_ACCEPT;
        if (pdata.BTN_CIRCLE)   ui |= PS3_UI_BACK;
        if (pdata.BTN_TRIANGLE) ui |= PS3_UI_RESCAN;
        if (pdata.BTN_SQUARE)   ui |= PS3_UI_DRAW;
        if (pdata.BTN_START && pdata.BTN_SELECT) ui |= PS3_UI_MENU;
        if (pdata.BTN_START)    ui |= PS3_UI_START;
        if (pdata.BTN_L1)       ui |= PS3_UI_L1;
        if (pdata.BTN_R1)       ui |= PS3_UI_R1;
        if (dst->stickX < 40)   ui |= PS3_UI_LEFT;
        if (dst->stickX > 215)  ui |= PS3_UI_RIGHT;
        if (dst->stickY < 40)   ui |= PS3_UI_DOWN;
        if (dst->stickY > 215)  ui |= PS3_UI_UP;
        if (ui & ~s_prevUi[i])
        {
            pressed |= ui & ~s_prevUi[i];
            s_lastPad = i;
        }
        held |= ui;
        s_prevUi[i] = ui;
    }

    if (uiHeld)    *uiHeld = held;
    if (uiPressed) *uiPressed = pressed;
}

int ps3_pad_last(void) { return s_lastPad; }
