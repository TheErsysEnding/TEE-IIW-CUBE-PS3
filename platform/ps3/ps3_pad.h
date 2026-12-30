// HarissaCube PS3 Port - DualShock 3 / Sixaxis Input
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_PAD_H
#define PS3_PAD_H

#include "../../core/common/cx_types.h"
#include "../../core/hw/cx_hw.h"
#include "../../core/hw/cx_padmap.h"

enum Ps3UiBtn
{
    PS3_UI_UP     = 1 << 0,
    PS3_UI_DOWN   = 1 << 1,
    PS3_UI_LEFT   = 1 << 2,
    PS3_UI_RIGHT  = 1 << 3,
    PS3_UI_ACCEPT = 1 << 4,
    PS3_UI_BACK   = 1 << 5,
    PS3_UI_MENU   = 1 << 6,
    PS3_UI_RESCAN = 1 << 7,
    PS3_UI_DRAW   = 1 << 8,
    PS3_UI_START  = 1 << 9,
    PS3_UI_L1     = 1 << 10,
    PS3_UI_R1     = 1 << 11
};

int  ps3_pad_init(void);
void ps3_pad_shutdown(void);
void ps3_pad_poll(CxPadState outPads[4], u32 *uiHeld, u32 *uiPressed);
/* All that a controller has, for the tables of buttons of the core. SELECT does what the left stick does when it is pressed: on the Xbox that button is not for games */
void ps3_pad_input(int port, CxPadInput *in);
int  ps3_pad_last(void); /* the controller that pressed a menu button last */

/* The motion sensors, for Wii games. While they are on, shaking a controller holds R2, which is where the core has the shaking of the
 * remote; ps3_pad_tilt() is how far a controller is tilted to the right, 32767 = 90 degrees */
void ps3_pad_sensors(int on);
void ps3_pad_shaking(int on); /* 0: only R2 shakes the remote */
int ps3_pad_jerked(int port); /* it was pulled up a moment ago */
int ps3_pad_shaken(int port); /* it was shaken, no matter which way */

/* The movements of the controller in use, the last eight minutes of them: what its sensors said and what was made of it. step: what the player was asked to do */
void ps3_pad_moves_begin(void);
void ps3_pad_moves_step(int step);
int  ps3_pad_moves_save(const char *path);
s16  ps3_pad_tilt(int port);

#endif
