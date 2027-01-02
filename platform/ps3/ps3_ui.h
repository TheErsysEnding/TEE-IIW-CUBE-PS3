// HarissaCube PS3 Port - Shapes, letters and pictures for the menu, drawn by the PPU into a picture in RAM
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_UI_H
#define PS3_UI_H
#include "../../core/common/cx_types.h"

/* The menu only changes when somebody presses something, so it is drawn once and the RSX shows it as one picture. Nothing in
 * here knows the console, it would draw the same on a PC. Colours are ARGB. Places and sizes are given as if the screen had
 * 1280 x 720 pixels; with 1920 x 1080 everything is drawn half as large again, so that nothing has to be stretched.
 * A picture is made in two steps. All that is called from ui_begin() on is only written down. Then ui_rows() draws it, as many
 * rows of pixels at a time as there is memory for, and those in which nothing has changed can be left out */
enum { UI_W = 1280, UI_H = 720, UI_WALL_W = 166, UI_WALL_H = 288, UI_ROWS_MOST = 64 };

struct UiGlyph { u32 ink; u16 code, adv; };                          /* adv in 1/8 of 1/1024 of the size; ink: see ps3_font.cpp */
struct UiKern  { u16 pair; s16 by; };                                /* as adv */
struct UiWeight { u16 first, count, kern, kerns; };
struct UiFace  { u8 size, weight; };
extern const UiGlyph  g_uiGlyphs[];
extern const UiKern   g_uiKerns[];
extern const UiWeight g_uiWeights[];
extern const UiFace   g_uiFaces[];
extern const u8       g_uiInk[];

enum UiFont { UI_TITLE = 0, UI_HEAD, UI_SUB, UI_BRAND, UI_ITEM, UI_TEXT, UI_BOLD, UI_HINT, UI_TAB, UI_NOTE, UI_CAP };

void ui_resolution(int rows);                                               /* of the screen */
int  ui_pixels(int size);                                                   /* so many of the screen for a size of the 1280 x 720 */
void ui_letters(void *mem, u32 bytes);                                      /* where letters stay once they are drawn. NULL: in a small place that is always there */
void ui_wall(u32 *px, int pitch);                                           /* the cubes behind the menu, to be repeated: white and black, to be laid over the colour of the game. pitch: pixels from one row to the next. It is worked out in the room for the letters */
void ui_begin(int w, int h);                                                /* a new picture. Nothing in it: all that is below shows through */
u32  ui_sum(int first, int rows);                                           /* the same number as before: what is in these rows has not changed. Never 0 */
int  ui_rows(u32 *px, int first, int rows);                                 /* these rows of pixels, at most UI_ROWS_MOST. The colours in them have been multiplied by their alpha. Returns how many it were */
void ui_clear(u32 argb);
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
void ui_picture(const u32 *px, int w, int h, int x, int y, int r);          /* px has ui_pixels(w) x ui_pixels(h) pixels */
void ui_scale(const u32 *src, int sw, int sh, int pitch, u32 *dst, int dw, int dh);
#endif
