// HarissaCube PS3 Port - The menu: library, controls, settings and the pause in a game
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_MENU_H
#define PS3_MENU_H
#include <string>
#include <vector>
#include "ps3_ui.h"

/* The title for the XMB is in the Makefile: both have to be changed */
#define MENU_NAME "TEE IIW CUBE"
#define MENU_VERSION "V0.1.5"

/* What it shows and what a button does. It neither knows the pads nor the RSX: main.cpp gives it what was pressed and does what it asks for */
enum MenuKey /* the same bits as Ps3UiBtn */
{
    MENU_KEY_UP = 1, MENU_KEY_DOWN = 2, MENU_KEY_LEFT = 4, MENU_KEY_RIGHT = 8, MENU_KEY_CROSS = 16, MENU_KEY_CIRCLE = 32,
    MENU_KEY_TRIANGLE = 128, MENU_KEY_START = 512, MENU_KEY_L1 = 1024, MENU_KEY_R1 = 2048
};
enum MenuAsk { MENU_NOTHING, MENU_PLAY, MENU_SCAN, MENU_TEST, MENU_CHANGED /* a setting */, MENU_RESUME, MENU_LEAVE };
enum MenuSound { MENU_QUIET, MENU_LOWER, MENU_HIGHER, MENU_CHOSEN, MENU_WENT_BACK, MENU_REFUSED }; /* what a button did, for the ear. The first two: the selection or a value went to the left or down, to the right or up */
enum MenuScreen { MENU_LIBRARY, MENU_CONTROLS, MENU_SETTINGS, MENU_PAUSE };
/* How a Wii Remote is held: what the buttons and the sticks of a controller are for the game */
enum MenuHold { HOLD_SIDEWAYS, HOLD_NUNCHUK, HOLD_POINTING, HOLD_CLASSIC, HOLDS };
enum { COVER_W = 104, COVER_H = 146, BIG_W = 254, BIG_H = 356, FPS_W = 176, FPS_H = 40 };

struct MenuGame
{
    std::string path, file, title;  /* file: its name without the ending */
    char id[8];
    int  wii;                       /* guessed from the folder until the disc has been looked at */
    u64  bytes;
    u32  played;                    /* when, in seconds of this time zone. 0 = never */
    u32  tint;                      /* the colour of the screen while it is chosen */
    u32 *cover, *big;               /* ui_pixels() of COVER_W x COVER_H and BIG_W x BIG_H; NULL without a picture */
    int  known;                     /* 1: the disc was read, -1: that did not work */
    int  looked;                    /* for a cover */
    int  wants, hold;               /* MenuHold: what a Wii game is made for; what the player chose, -1 = that */
};

struct MenuSet { int shape, fps, volume, tilt, shake, cpu, draw, language; }; /* which of the choices */

struct Menu
{
    std::vector<MenuGame> games;
    MenuSet set;
    int  screen, back;
    int  tab, pick, inActs, act;    /* library */
    int  row, item;
    int  playing;                   /* the game that is paused, or -1 */
    u32  pads;                      /* a bit for each controller that is there */
    int  hour, minute;
    u32  now;                       /* as in played */
    float degrees;                  /* how far the controller is tilted */
    int  pulled;                    /* it was just jerked up */
    int  test;                      /* the step of the movement test, 0: none runs */
    float testLeft;                 /* seconds left of it */
    std::string note, report;       /* note: for a moment; report: what the self-test said */
    std::string panel;              /* what has to be read before anything else: a heading, and after each \n a paragraph */
    float r, g, b;                  /* the colour now, on its way to the one of the game */
};

void menu_init(Menu *m);
int  menu_press(Menu *m, u32 key, int *sound); /* sound: MenuSound. The note has to be empty before it */
/* The movement test on the page of the controls. 1: it goes on, 2: it has just ended */
int menu_test(Menu *m, float seconds);
/* Which movement the player makes now, 0: none */
int menu_test_step(const Menu *m);
int  menu_fade(Menu *m);            /* a step to the colour of the game. 0 = it is there */
/* These write down a picture for ui_rows(). The first two return the colour of the wall that belongs behind it, 0: the game shows through */
u32  menu_draw(const Menu *m);
u32  menu_draw_start(float left);   /* the picture at the start. left: this part of its time */
void menu_draw_fps(u32 rate, u32 speed); /* FPS_W x FPS_H */
const MenuGame *menu_game(const Menu *m);
int  menu_hold(const MenuGame *g);  /* MenuHold */
std::vector<int> menu_list(const Menu *m);
int  menu_limit(const MenuSet *s);  /* degrees */
int  menu_volume(const MenuSet *s); /* percent */
u32  menu_colour(const char *name); /* for a game without a cover */
u32  menu_tint(const u32 *px, int n, u32 other); /* the colour of a cover, dark enough for light letters; other: if it has none that fits */
#endif
