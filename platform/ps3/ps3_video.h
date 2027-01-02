// HarissaCube PS3 Port - Picture output, menu and text, drawn by the RSX
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_VIDEO_H
#define PS3_VIDEO_H

#include "../../core/common/cx_types.h"

int  ps3_video_init(void);
void ps3_video_shutdown(void);

u32  ps3_video_width(void);
u32  ps3_video_height(void);
int  ps3_video_wide(void); /* a 16:9 TV */

void ps3_video_begin_frame(u32 clearColor);
void ps3_video_fill_rect(int x, int y, int w, int h, u32 color);
void ps3_video_draw_text(int x, int y, int scale, u32 color, const char *text);

/* The picture the RSX has drawn for this address (ps3_gx_show). 0 = there is none, nothing was drawn */
int  ps3_video_show_gx(u32 xfb, u32 viW, u32 viH);
/* A picture from RAM: 3 bytes per pixel, at most 640 x 576 */
void ps3_video_blit_rgb24(const u8 *rgb, u32 srcW, u32 srcH);

void ps3_video_end_frame(void);
void ps3_video_shape(int shape); /* of the games: 0 = as they are, 1 = 16:9, 2 = 4:3 */
/* The picture that has been written down with ui_begin() and so on. room: for 64 rows of it, NULL: it is still the last one. wall: the cubes come behind it (this is their colour,
 * all over the screen), 0: what is there already shows through. Returns how many rows had to be drawn */
int  ps3_video_show_menu(u32 *room, u32 wall);
void ps3_video_show_fps(u32 rate, u32 speed);

#endif
