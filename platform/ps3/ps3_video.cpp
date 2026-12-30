// HarissaCube PS3 Port - Picture output, menu and text, drawn by the RSX
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_video.h"
#include "ps3_gx.h"
#include "ps3_rsx.h"
#include "ps3_spe.h"

#include <string.h>

#include "../../core/common/cx_log.h"
#include "../../core/mem/cx_bus.h"
#include "../../core/wii/cx_wii.h"
#include "font8x8_basic.h"
#include "ps3_menu.h"

enum
{
    FONT_W = 128, FONT_H = 64,              /* 16 x 8 characters of 8 x 8; the first one is white */
    RAM_W = 640, RAM_H = 576, RAM_PITCH = RAM_W * 4
};

static RsxTexture s_font;
static int s_text;                          /* text and rectangles are being collected */
/* pictures from RAM: one is drawn while the other one is written */
static struct { u32 offset, seq; } s_ram[2];
static u32 s_ramNext;
/*
 * A text that comes again without a change stays in video memory from then on: the line above the picture of a game is the same for a second, and
 * the thread that draws it shares its core with the game. The menu has many texts, there the last one is always another one
 */
enum { KEPT_MOST = 128 };
static struct { u32 offset, seq, quads; } s_kept[2]; /* one is drawn while the other one is written */
static struct
{
    int x, y, scale, kept;                  /* kept: it lies in s_kept[s_keptNow] */
    u32 color;
    char text[KEPT_MOST];
} s_last;
static u32 s_keptNow;
enum { FPS_W = 176, FPS_H = 40 };
static struct { u32 offset, seq; } s_menu, s_fps[2];
static int s_shape;

int ps3_video_init(void)
{
    u32 offset = 0, c, x, y, i, *p;
    int rc = ps3_rsx_init();
    if (rc)
    {
        CX_ERROR("[video] the RSX does not start (%d)", rc);
        return rc;
    }
    if (!ps3_vram_alloc(FONT_W * 4 * FONT_H, &offset)) return -20;
    p = (u32 *)(g_vram + offset);
    for (c = 0; c < 128; c++)
        for (y = 0; y < 8; y++)
            for (x = 0; x < 8; x++)
                p[((c >> 4) * 8 + y) * FONT_W + (c & 15) * 8 + x] = !c || ((font8x8_basic[c][y] >> x) & 1) ? 0xFFFFFFFFu : 0x00FFFFFFu;
    ps3_rsx_texture(&s_font, offset, RSX_TEX_ARGB8, RSX_REMAP_PLAIN, FONT_W, FONT_H, FONT_W * 4, 1);
    for (i = 0; i < 2; i++)
        if (!ps3_vram_alloc(RAM_PITCH * RAM_H, &s_ram[i].offset)) return -21;
    for (i = 0; i < 2; i++)
        if (!ps3_vram_alloc(KEPT_MOST * RSX_FLAT_QUAD_BYTES, &s_kept[i].offset)) return -22;
    if (!ps3_vram_alloc(UI_W * UI_H * 4, &s_menu.offset)) return -23;
    for (i = 0; i < 2; i++)
        if (!ps3_vram_alloc(FPS_W * FPS_H * 4, &s_fps[i].offset)) return -24;
    rc = ps3_gx_init();
    if (rc) CX_ERROR("[video] no memory for the drawing of the games (%d)", rc);
    return rc;
}

void ps3_video_shutdown(void) { ps3_rsx_shutdown(); }

u32 ps3_video_width(void)  { return g_rsxScreen.width; }
u32 ps3_video_height(void) { return g_rsxScreen.height; }
int ps3_video_wide(void)    { return g_rsxScreen.wide; }

static void text_begin(void)
{
    if (s_text) return;
    ps3_rsx_flat_begin(&s_font, 0, RSX_FLAT_BLEND);
    s_text = 1;
}
static void text_end(void)
{
    if (s_text) ps3_rsx_flat_end();
    s_text = 0;
}

void ps3_video_begin_frame(u32 clearColor)
{
    ps3_gx_flush();
    ps3_rsx_begin_picture();
    ps3_rsx_clear(0, 0, g_rsxScreen.width, g_rsxScreen.height, clearColor, 0, RSX_CLEAR_COLOUR);
    s_text = 0;
}

void ps3_video_fill_rect(int x, int y, int w, int h, u32 color)
{
    if (w <= 0 || h <= 0) return;
    text_begin();
    ps3_rsx_flat_quad((float)x, (float)y, (float)w, (float)h, 4.0f / FONT_W, 4.0f / FONT_H, 4.0f / FONT_W, 4.0f / FONT_H, color);
}

static void text_quads(int x, int y, int scale, u32 color, const char *text)
{
    int cx = x;
    for (; *text; text++)
    {
        u32 c = (unsigned char)*text;
        if (c == '\n')
        {
            cx = x;
            y += 10 * scale;
            continue;
        }
        if (c > 32 && c < 128)
        {
            float u = (float)(c & 15) * (8.0f / FONT_W), v = (float)(c >> 4) * (8.0f / FONT_H);
            ps3_rsx_flat_quad((float)cx, (float)y, 8.0f * (float)scale, 8.0f * (float)scale, u, v, u + 8.0f / FONT_W, v + 8.0f / FONT_H, color);
        }
        cx += 8 * scale;
    }
}

/* Is it the same text at the same place as the last time? */
static int same_text(int x, int y, int scale, u32 color, const char *text)
{
    if (s_last.x == x && s_last.y == y && s_last.scale == scale && s_last.color == color && !strcmp(s_last.text, text)) return 1;
    s_last.x = x;
    s_last.y = y;
    s_last.scale = scale;
    s_last.color = color;
    s_last.kept = 0;
    if (strlen(text) < KEPT_MOST) strcpy(s_last.text, text);
    else s_last.color = 0, s_last.text[0] = 0; /* too long: nothing is like it */
    return 0;
}

void ps3_video_draw_text(int x, int y, int scale, u32 color, const char *text)
{
    if (!text || !*text) return;
    if (scale < 1) scale = 1;
    text_begin();
    if (!same_text(x, y, scale, color, text))
    {
        text_quads(x, y, scale, color, text);
        return;
    }
    ps3_rsx_flat_end(); /* what lies below it */
    if (!s_last.kept)
    {
        s_keptNow ^= 1;
        ps3_rsx_wait(s_kept[s_keptNow].seq);
        text_quads(x, y, scale, color, text);
        s_kept[s_keptNow].quads = ps3_rsx_flat_keep(s_kept[s_keptNow].offset);
        s_last.kept = 1;
    }
    if (!s_kept[s_keptNow].quads) return; /* only spaces */
    ps3_rsx_flat_kept(s_kept[s_keptNow].offset, s_kept[s_keptNow].quads);
    s_kept[s_keptNow].seq = g_rsxSeq + 1;
}

/* Where the picture of the game goes. It goes by the shape of the TV, because the pixels of 480 and 576 lines are not square */
static void place(Ps3GxView *v)
{
    float sw = (float)g_rsxScreen.width, sh = (float)g_rsxScreen.height;
    int wide = s_shape ? s_shape == 1 : g_cxWii && g_cxWiiWidescreen;
    v->w = g_rsxScreen.wide && !wide ? sw * 0.75f : sw;
    v->h = wide && !g_rsxScreen.wide ? sh * 0.75f : sh;
    v->x = (float)(int)((sw - v->w) * 0.5f);
    v->y = (float)(int)((sh - v->h) * 0.5f);
    v->smooth = 1;
}

int ps3_video_show_gx(u32 xfb, u32 viW, u32 viH)
{
    Ps3GxView v;
    text_end();
    place(&v);
    v.xfb = xfb;
    v.viW = viW;
    v.viH = viH;
    return ps3_gx_show(&v);
}

void ps3_video_blit_rgb24(const u8 *rgb, u32 srcW, u32 srcH)
{
    RsxTexture t;
    Ps3GxView v;
    u32 *dst, x, y, k = s_ramNext;
    if (!rgb || !srcW || !srcH || srcW > RAM_W || srcH > RAM_H) return;
    text_end();
    s_ramNext ^= 1;
    ps3_rsx_wait(s_ram[k].seq);
    dst = (u32 *)(g_vram + s_ram[k].offset);
    if (!ps3_spe_rgb24(rgb, srcW, srcH, dst, RAM_PITCH))
        for (y = 0; y < srcH; y++, dst += RAM_W)
        {
            const u8 *p = rgb + y * srcW * 3;
            for (x = 0; x < srcW; x++, p += 3) dst[x] = 0xFF000000u | ((u32)p[0] << 16) | ((u32)p[1] << 8) | p[2];
        }
    place(&v);
    ps3_rsx_texture(&t, s_ram[k].offset, RSX_TEX_ARGB8, RSX_REMAP_PLAIN, srcW, srcH, RAM_PITCH, 1);
    ps3_rsx_textures_changed();
    ps3_rsx_flat_begin(&t, 1, RSX_FLAT_OPAQUE);
    ps3_rsx_flat_quad(v.x, v.y, v.w, v.h, 0.0f, 0.0f, 1.0f, 1.0f, 0xFFFFFFFFu);
    ps3_rsx_flat_end();
    s_ram[k].seq = g_rsxSeq + 1;
}

void ps3_video_shape(int shape) { s_shape = shape; }

static void put(u32 offset, const u32 *px, u32 w, u32 h, int fresh, float x, float y, float dw, float dh, int mode)
{
    RsxTexture t;
    if (fresh) memcpy(g_vram + offset, px, w * h * 4);
    ps3_rsx_texture(&t, offset, RSX_TEX_ARGB8, RSX_REMAP_PLAIN, w, h, w * 4, 1);
    if (fresh) ps3_rsx_textures_changed();
    ps3_rsx_flat_begin(&t, dw != (float)w || dh != (float)h, mode);
    ps3_rsx_flat_quad(x, y, dw, dh, 0.0f, 0.0f, 1.0f, 1.0f, 0xFFFFFFFFu);
    ps3_rsx_flat_end();
}

void ps3_video_show_menu(const u32 *px, int over)
{
    text_end();
    if (px) ps3_rsx_wait(s_menu.seq);
    put(s_menu.offset, px, UI_W, UI_H, px != NULL, 0.0f, 0.0f, (float)g_rsxScreen.width, (float)g_rsxScreen.height, over ? RSX_FLAT_BLEND : RSX_FLAT_OPAQUE);
    s_menu.seq = g_rsxSeq + 1;
}

/* The numbers change once a second, and only then the box is drawn */
void ps3_video_show_fps(u32 rate, u32 speed)
{
    static u32 px[FPS_W * FPS_H], now, wasRate = ~0u, wasSpeed;
    const int fresh = rate != wasRate || speed != wasSpeed;
    const float kx = (float)g_rsxScreen.width / (float)UI_W, ky = (float)g_rsxScreen.height / (float)UI_H;
    text_end();
    if (fresh)
    {
        wasRate = rate;
        wasSpeed = speed;
        menu_draw_fps(px, FPS_W, FPS_H, rate, speed);
        now ^= 1;
        ps3_rsx_wait(s_fps[now].seq);
    }
    put(s_fps[now].offset, px, FPS_W, FPS_H, fresh, (float)(int)((UI_W - 28 - FPS_W) * kx), (float)(int)(24 * ky), FPS_W * kx, FPS_H * ky, RSX_FLAT_BLEND);
    s_fps[now].seq = g_rsxSeq + 1;
}

void ps3_video_end_frame(void)
{
    text_end();
    ps3_rsx_end_picture();
}
