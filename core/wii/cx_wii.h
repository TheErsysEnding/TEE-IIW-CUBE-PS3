// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_WII_H
#define CX_WII_H

#include "../common/cx_types.h"

struct CxSystem;
struct CxDisc;

void cx_wii_set_mode(int on);
void cx_wii_init(CxSystem *s);
int cx_wii_boot(CxSystem *s, CxDisc *disc);
void cx_wii_event(CxSystem *s);
void cx_wii_bt_field(CxSystem *s);
extern int g_cxWiimoteSideways;
extern int g_cxWiiMplus;
extern int g_cxWiiShake;
void cx_wii_shake_test(const u8 *held, u8 *acc, u32 n);
extern int g_cxWiiTiltDeg;
extern int g_cxWiiTiltPad[4];
extern s16 g_cxWiiTiltIn[4];
extern int g_cxWiiTiltNow;
extern float g_cxWiiWheelAt; /* degrees of tilt for all of the steering */
s16 cx_wii_wheel(s16 tilt);
extern int g_cxWiiPadOnce;
int cx_wii_bt_has(int n);
void cx_wii_tilt_test(int sideways, const s16 *tx, const s16 *ty, u16 *acc, u32 n);
extern int g_cxWiiGyroMap;
struct CxWiiInput;
extern CxWiiInput g_cxWiiIn[4];
extern int g_cxWiiExt[4];
extern int g_cxWiiPtrAbs[4];
extern int g_cxWiiPtrWide; /* how far the pointer can go from the middle, 100 = to the edge of the screen */
extern float g_cxWiiPtrStep; /* how far a stick moves the pointer in a field; the screen is 2 wide */
extern int g_cxWiiReports; /* how often in a field a remote that reports all the time does so (the real one: 200 times a second). With 1 a game that asks twice in a field gets nothing the second time: Super Mario Galaxy then takes the pointer for lost */
extern int g_cxWiiStill; /* a remote that turns by no more than this in a field (32767 = 90 degrees) and is not shaken has nothing new to tell before the next one: it reports once. 0: always as often as it says above */
extern int g_cxIpcDirect; /* what the game writes to the registers it talks to the other processor with has its effect at once instead of in an event: far fewer stops for every report of a remote */
void cx_wii_speaker_mix(s32 *lr, int frames, u32 rate);
int cx_wii_speaker_on(void); /* 0: it would mix nothing */
extern int g_cxWiiWidescreen, g_cxWiiLanguage;
extern int g_cxWiiE60;
struct CxWiiStatePart
{
    void *p;
    u32 size;
};
enum { CX_WII_STATE_VERSION = 3 };
/* the register of the link between the processors with this offset, as a number (see cx_io_plain()): test: not valid if one of these bits is set. NULL: it is none */
u32 *cx_wii_ipc_plain(u32 off, u32 *test);
u32 cx_wii_state_parts(CxWiiStatePart *out, u32 max, int version);
void cx_wii_state_before_save(void);
void cx_wii_state_before_load(void);
void cx_wii_state_after_load(CxSystem *s, int version);
extern char g_cxNandRoot[260];
extern int g_cxIosLog;

#endif
