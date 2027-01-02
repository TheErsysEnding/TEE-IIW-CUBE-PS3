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

/* The menu lies in the video memory as large as the screen. It is drawn in RAM, some rows at a time, and only those in which something has changed */
enum { MENU_ROWS = 64, MENU_PARTS = 1080 / MENU_ROWS + 1, WALL_PITCH = 256 };
static struct { u32 offset, wall, seq, sum[MENU_PARTS]; } s_menu;
static struct { u32 offset, seq; } s_fps[2];
static int s_shape;

static u32 fps_pitch(void) { return ((u32)ui_pixels(FPS_W) * 4 + 127) & ~127u; }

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
    ui_resolution((int)g_rsxScreen.height);
    if (!ps3_vram_alloc((u32)(ui_pixels(UI_W) * ui_pixels(UI_H)) * 4, &s_menu.offset)) return -23;
    if (!ps3_vram_alloc((u32)(WALL_PITCH * ui_pixels(UI_WALL_H)) * 4, &s_menu.wall)) return -23;
    for (i = 0; i < 2; i++)
        if (!ps3_vram_alloc(fps_pitch() * (u32)ui_pixels(FPS_H), &s_fps[i].offset)) return -24;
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

/* A picture made by ui_rows() over what is there, as often next to each other and below each other as it takes for wide x high pixels */
static void lay(u32 offset, int w, int h, u32 pitch, int x, int y, int wide, int high)
{
    const float kx = (float)g_rsxScreen.width / (float)ui_pixels(UI_W), ky = (float)g_rsxScreen.height / (float)ui_pixels(UI_H);
    RsxTexture t;
    int i, k;
    ps3_rsx_texture(&t, offset, RSX_TEX_ARGB8, RSX_REMAP_PLAIN, (u32)w, (u32)h, pitch, 1);
    ps3_rsx_flat_begin(&t, kx != 1.0f || ky != 1.0f, RSX_FLAT_OVER);
    for (i = 0; i < high; i += h)
        for (k = 0; k < wide; k += w)
        {
            const float pw = (float)(wide - k < w ? wide - k : w), ph = (float)(high - i < h ? high - i : h);
            ps3_rsx_flat_quad((float)(x + k) * kx, (float)(y + i) * ky, pw * kx, ph * ky, 0.0f, 0.0f, pw / (float)w, ph / (float)h, 0xFFFFFFFFu);
        }
    ps3_rsx_flat_end();
}

/* Into the video memory, a line of the cache at a time */
static void upload(u32 offset, const u32 *px, int pixels)
{
    typedef __vector unsigned int Four;
    Four *to = (Four *)(void *)(g_vram + offset);
    const Four *from = (const Four *)(const void *)px;
    int i;
    for (i = 0; i + 32 <= pixels; i += 32, from += 8, to += 8)
    {
        const Four a = from[0], b = from[1], c = from[2], d = from[3], e = from[4], f = from[5], g = from[6], h = from[7];
        __builtin_prefetch(from + 64);
        to[0] = a, to[1] = b, to[2] = c, to[3] = d, to[4] = e, to[5] = f, to[6] = g, to[7] = h;
    }
    if (i < pixels) memcpy(to, from, (size_t)(pixels - i) * 4);
}

int ps3_video_show_menu(u32 *room, u32 wall)
{
    static int walled;
    const int w = ui_pixels(UI_W), h = ui_pixels(UI_H), wallH = ui_pixels(UI_WALL_H);
    int y, n, i, made = 0;
    text_end();
    if (room && !walled)
    {
        ui_wall(room, WALL_PITCH);
        upload(s_menu.wall, room, WALL_PITCH * wallH);
        walled = 1;
    }
    for (y = i = 0; room && y < h; y += MENU_ROWS, i++)
    {
        const u32 sum = ui_sum(y, MENU_ROWS);
        if (sum == s_menu.sum[i]) continue;
        s_menu.sum[i] = sum;
        if (!made) ps3_rsx_wait(s_menu.seq); /* the RSX may still be reading the last one */
        n = ui_rows(room, y, MENU_ROWS);
        upload(s_menu.offset + (u32)(y * w) * 4, room, n * w);
        made += n;
    }
    if (made) ps3_rsx_textures_changed();
    if (wall)
    {
        ps3_rsx_clear(0, 0, g_rsxScreen.width, g_rsxScreen.height, wall, 0, RSX_CLEAR_COLOUR);
        lay(s_menu.wall, ui_pixels(UI_WALL_W), wallH, WALL_PITCH * 4, 0, 0, w, h);
    }
    lay(s_menu.offset, w, h, (u32)w * 4, 0, 0, w, h);
    s_menu.seq = g_rsxSeq + 1;
    return made;
}

/* The numbers change once a second, and only then the box is drawn */
void ps3_video_show_fps(u32 rate, u32 speed)
{
    enum { ROWS = 8 };
    static u32 px[ROWS * FPS_W * 3 / 2] __attribute__((aligned(16))), now, wasRate = ~0u, wasSpeed;
    const int w = ui_pixels(FPS_W), h = ui_pixels(FPS_H);
    int y, n, i;
    text_end();
    if (rate != wasRate || speed != wasSpeed)
    {
        wasRate = rate;
        wasSpeed = speed;
        menu_draw_fps(rate, speed);
        now ^= 1;
        ps3_rsx_wait(s_fps[now].seq);
        for (y = 0; y < h; y += n)
            for (n = ui_rows(px, y, ROWS), i = 0; i < n; i++) memcpy(g_vram + s_fps[now].offset + (u32)(y + i) * fps_pitch(), px + i * w, (size_t)w * 4);
        ps3_rsx_textures_changed();
    }
    lay(s_fps[now].offset, w, h, fps_pitch(), ui_pixels(UI_W - 28) - w, ui_pixels(24), w, h);
    s_fps[now].seq = g_rsxSeq + 1;
}

void ps3_video_end_frame(void)
{
    text_end();
    ps3_rsx_end_picture();
}
