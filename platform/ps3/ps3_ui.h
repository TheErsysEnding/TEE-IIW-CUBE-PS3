// HarissaCube PS3 Port - Shapes, letters and pictures for the menu, drawn by the PPU into a picture in RAM
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_UI_H
#define PS3_UI_H
#include "../../core/common/cx_types.h"

/* The menu only changes when somebody presses something, so it is drawn once and the RSX shows it as one picture. Nothing in
 * here knows the console: ui_test draws the same pictures on a PC. Colours are ARGB, sizes are pixels of 1280 x 720 */
enum { UI_W = 1280, UI_H = 720 };

struct UiGlyph { u32 bits; u16 code, adv; s8 left, top; u8 w, h; };  /* adv in 1/16 */
struct UiKern  { u16 pair; s16 by; };
struct UiFace  { u16 size, first, count, kern, kerns; };
extern const UiGlyph g_uiGlyphs[];
extern const UiKern  g_uiKerns[];
extern const UiFace  g_uiFaces[];
extern const u8      g_uiBits[];

enum UiFont { UI_TITLE = 0, UI_HEAD, UI_SUB, UI_BRAND, UI_ITEM, UI_TEXT, UI_BOLD, UI_HINT, UI_TAB, UI_NOTE, UI_CAP };

void ui_target(u32 *px, int w, int h);
void ui_clear(u32 argb);
void ui_wall(u32 rgb);                                                      /* the colour of the game with the cubes in it */
void ui_box(int x, int y, int w, int h, int r, u32 argb);
void ui_ring(int x, int y, int w, int h, int r, int thick, u32 argb);       /* inside of the box */
void ui_line(float x0, float y0, float x1, float y1, float thick, u32 argb);
void ui_circle(float x, float y, float r, float thick, u32 argb);           /* thick 0: filled */
void ui_arc(float x, float y, float r, float thick, float from, float to, u32 argb); /* degrees, 0 is up */
void ui_poly(const float *xy, int n, u32 argb);                             /* no dents, clockwise */
int  ui_width(int font, const char *utf8);
int  ui_text(int font, int x, int middle, u32 argb, const char *utf8);      /* middle: of the capital letters. Returns the width */
int  ui_wrap(int font, const char *utf8, int width, char (*lines)[96], int most); /* how many lines it takes, also if that is more than most */
int  ui_wrap_even(int font, const char *utf8, int width, char (*lines)[96], int most); /* and all of them about as long */
int  ui_knows(const char *utf8);                                            /* there is a letter for all of it */
void ui_picture(const u32 *px, int w, int h, int x, int y, int r);
void ui_scale(const u32 *src, int sw, int sh, int pitch, u32 *dst, int dw, int dh);
#endif
