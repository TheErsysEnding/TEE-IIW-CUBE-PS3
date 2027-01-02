// HarissaCube PS3 Port - The menu: library, controls, settings and the pause in a game
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "ps3_menu.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

enum { LEFT = 64, RIGHT = UI_W - 64, TILE = COVER_W + 18, TILES = 9, SHELF = 478 };
static const u32 PAPER = 0xFFFFF9F0u, INK = 0xFF10162Fu, RED = 0xFFFF6552u, GLASS = 0x5C04081Eu;
/* What a player is asked to do in the movement test, so that it can be told afterwards what the sensors say to it */
static const struct { const char *what; float seconds; } TESTS[] = {
    { "Hold it as you play, and keep it still.", 4.0f },
    { "Steer slowly from side to side.", 7.0f },
    { "Steer fast from side to side, like in a drift.", 8.0f },
    { "Pull it up, like for a wheelie. Five times.", 8.0f },
    { "Drift and pull it up, just as you play.", 8.0f },
};
static const float READY = 2.0f;

static const int LIMITS[] = { 20, 25, 30, 35, 40, 45 }, VOLUMES[] = { 100, 80, 60, 40, 20, 0 };
static const char *const LANGUAGES[] = { "Automatic", "English", "Deutsch", "Fran\xC3\xA7" "ais", "Espa\xC3\xB1ol", "Italiano", "Nederlands" }; /* the numbers of a Wii */
static const char *const SHAPES[] = { "Automatic", "16:9", "4:3" }, *const HOLD[] = { "Sideways", "With Nunchuk", "Pointing", "Classic Controller" };
static const char *const SHAKES[2][2] = { { "Motion or R2", "Only R2" }, { "Motion or R1", "Only R1" } }; /* sideways; all others */
static u32 s_bg;

/* https://linktr.ee/theersysending for the camera of a phone, bit 0 is on the left. Whoever changes the link has to change both */
static const char *const LINK = "linktr.ee/theersysending";
static const u32 LINK_QR[29] = {
    0x1FDF0B7F, 0x10520641, 0x17546C5D, 0x1743B25D, 0x175EA95D, 0x10526F41, 0x1FD5557F, 0x0005D000, 0x118A52FE, 0x17DEAF2B,
    0x07F7345F, 0x0BE93020, 0x1EA245E7, 0x1B793A04, 0x08A1EDC7, 0x03743311, 0x061A2971, 0x1BDCB839, 0x01D18D71, 0x0BC53D9D,
    0x0DFA9ACD, 0x1B133700, 0x015CE97F, 0x03192541, 0x07F2775D, 0x1CBD215D, 0x09FEB95D, 0x0B3D4341, 0x054E1C7F
};

enum { ROW_SHAPE, ROW_LANGUAGE, ROW_FPS, ROW_VOLUME, ROW_TILT, ROW_CPU, ROW_DRAW, ROW_SCAN, ROW_TEST, ROWS };
static const struct { const char *name, *help; } ROW[ROWS] = {
    { "Picture shape", "How games fill the screen. Automatic goes by the shape of the TV. A Wii game hears of it when it starts." },
    { "Game language", "For games that have more than one. Automatic takes the language of the PS3 if the game has it. Used from the next start of a game." },
    { "FPS counter", "Shows in a corner how many pictures a second a game makes and how fast it runs." },
    { "Volume", "How loud games and the menu are." },
    { "Full steering at", "How far you tilt the controller until Mario Kart steers all the way. A smaller angle reacts sooner." },
    { "Processor", "The recompiler makes games fast. If a game goes wrong, for example when it saves, try the careful one: slower, but without shortcuts. The interpreter is very slow. Used from the next start of a game." },
    { "Drawing", "RSX is the graphics chip of the PS3. Software drawing is slow and only for comparing pictures. Used from the next start of a game." },
    { "Game folders", "Looks for new games in ROMS/WII and ROMS/GameCube, on the hard drive and on USB." },
    { "Self-test", "Checks the recompiler and the SPEs. Takes a few seconds." }
};

void menu_init(Menu *m)
{
    m->games.clear();
    memset(&m->set, 0, sizeof(m->set));
    m->set.fps = 1;
    m->set.tilt = 2;
    m->screen = m->back = MENU_LIBRARY;
    m->tab = m->pick = m->inActs = m->act = m->row = m->item = 0;
    m->playing = -1;
    m->pads = 0;
    m->hour = m->minute = 0;
    m->now = 0;
    m->degrees = 0.0f;
    m->pulled = m->test = 0;
    m->testLeft = 0.0f;
    m->r = m->g = m->b = -1.0f;
}

int menu_limit(const MenuSet *s) { return LIMITS[s->tilt]; }
int menu_volume(const MenuSet *s) { return VOLUMES[s->volume]; }

u32 menu_colour(const char *name)
{
    static const u32 some[] = { 0x143A6B, 0x0D4A57, 0x2F2A6B, 0x2C4688, 0x0B4A40, 0x4F2150, 0x26399A, 0x5A2348 };
    u32 h = 2166136261u;
    for (; *name; name++) h = (h ^ (u8)*name) * 16777619u;
    return some[(h ^ h >> 13) & 7];
}

u32 menu_tint(const u32 *px, int n, u32 other)
{
    float bin[24][4], best = 0, r, g, b, luma, top, low, k;
    int i, at = -1, seen = 0;
    memset(bin, 0, sizeof(bin));
    for (i = 0; i < n; i += 3, seen++)
    {
        const float c[3] = { (float)(px[i] >> 16 & 255), (float)(px[i] >> 8 & 255), (float)(px[i] & 255) };
        const float hi = fmaxf(c[0], fmaxf(c[1], c[2])), d = hi - fminf(c[0], fminf(c[1], c[2])), much = hi > 0 ? d * d / hi : 0;
        float hue;
        int h;
        if (hi < 40 || d < 30) continue;
        hue = hi == c[0] ? (c[1] - c[2]) / d : hi == c[1] ? 2 + (c[2] - c[0]) / d : 4 + (c[0] - c[1]) / d;
        h = (int)(hue < 0 ? (hue + 6) * 4 : hue * 4) % 24;
        bin[h][0] += much;
        for (int j = 0; j < 3; j++) bin[h][j + 1] += c[j] * much;
    }
    for (i = 0; i < 24; i++)
    {
        const float all = bin[i][0] + 0.5f * (bin[(i + 1) % 24][0] + bin[(i + 23) % 24][0]);
        if (i >= 1 && i <= 4) continue; /* orange and yellow are brown when they are dark */
        if (bin[i][0] > 0 && all > best) { best = all; at = i; }
    }
    if (at < 0 || best < (float)seen * 4) return other;
    r = bin[at][1] / bin[at][0]; g = bin[at][2] / bin[at][0]; b = bin[at][3] / bin[at][0];
    /* between 55 and 80 % of its colour, and as dark as the others */
    top = fmaxf(r, fmaxf(g, b)); low = fminf(r, fminf(g, b));
    k = (top - low) / top;
    if (k > 0.8f || k < 0.55f)
    {
        const float to = (k > 0.8f ? 0.8f : 0.55f) / k;
        r = top - (top - r) * to; g = top - (top - g) * to; b = top - (top - b) * to;
    }
    luma = r * 0.299f + g * 0.587f + b * 0.114f;
    k = fminf(54.0f / luma, 150.0f / top);
    return (u32)(r * k) << 16 | (u32)(g * k) << 8 | (u32)(b * k);
}

std::vector<int> menu_list(const Menu *m)
{
    std::vector<int> v;
    size_t i;
    for (i = 0; i < m->games.size(); i++)
        if (!m->tab || m->games[i].wii == (m->tab == 1)) v.push_back((int)i);
    return v;
}

const MenuGame *menu_game(const Menu *m)
{
    if (m->playing >= 0) return &m->games[m->playing];
    const std::vector<int> v = menu_list(m);
    return v.empty() ? NULL : &m->games[v[m->pick < (int)v.size() ? m->pick : 0]];
}

int menu_hold(const MenuGame *g) { return g->hold >= 0 && g->hold < HOLDS ? g->hold : g->wants; }

/* The rows on the page of the controls */
enum { HAND_HOLD, HAND_TILT, HAND_SHAKE };
static int hand_rows(const MenuGame *g, int rows[3])
{
    const int hold = g ? menu_hold(g) : HOLD_SIDEWAYS;
    int n = 0;
    if (g) rows[n++] = HAND_HOLD;
    if (hold == HOLD_SIDEWAYS) rows[n++] = HAND_TILT;
    if (hold != HOLD_CLASSIC) rows[n++] = HAND_SHAKE;
    return n;
}

/* ---- buttons */
static int choose(int *v, int by, int count, int round)
{
    int n = *v + by;
    if (round) n = (n + count) % count;
    if (n < 0) n = 0;
    if (n >= count) n = count - 1;
    if (n == *v) return MENU_NOTHING;
    *v = n;
    return MENU_CHANGED;
}

static void open(Menu *m, int screen)
{
    m->back = m->screen;
    m->screen = screen;
    m->row = 0;
}

static int change(Menu *m, int row, int by)
{
    switch (row)
    {
    case ROW_SHAPE:  return choose(&m->set.shape, by, 3, 1);
    case ROW_LANGUAGE: return choose(&m->set.language, by, 7, 1);
    case ROW_FPS:    return choose(&m->set.fps, by, 2, 1);
    case ROW_VOLUME: return choose(&m->set.volume, -by, 6, 0);
    case ROW_TILT:   return choose(&m->set.tilt, by, 6, 0);
    case ROW_CPU: /* 1 has been the interpreter from the beginning, so the one between them is 2 */
    {
        static const int AT[] = { 0, 2, 1 };
        int at = AT[m->set.cpu];
        const int ask = choose(&at, by, 3, 1);
        m->set.cpu = AT[at];
        return ask;
    }
    case ROW_DRAW:   return choose(&m->set.draw, by, 2, 1);
    }
    if (m->playing >= 0)
    {
        m->note = "Not while a game is paused.";
        return MENU_NOTHING;
    }
    return row == ROW_SCAN ? MENU_SCAN : MENU_TEST;
}

static int press(Menu *m, u32 key)
{
    static const char *const LATER = "Recording is not available yet.";
    const int side = key & MENU_KEY_LEFT ? -1 : key & MENU_KEY_RIGHT ? 1 : 0, down = key & MENU_KEY_UP ? -1 : key & MENU_KEY_DOWN ? 1 : 0;
    const int count = (int)menu_list(m).size();
    if (!key) return MENU_NOTHING;
    if (!m->panel.empty())
    {
        if (key & (MENU_KEY_CROSS | MENU_KEY_CIRCLE)) m->panel.clear();
        return MENU_NOTHING;
    }
    if (m->screen == MENU_LIBRARY)
    {
        if (key & (MENU_KEY_L1 | MENU_KEY_R1))
        {
            m->tab = (m->tab + (key & MENU_KEY_R1 ? 1 : 2)) % 3;
            m->pick = m->inActs = 0;
        }
        else if (key & MENU_KEY_TRIANGLE) open(m, MENU_CONTROLS);
        else if (key & MENU_KEY_START) open(m, MENU_SETTINGS);
        else if (!m->inActs)
        {
            if (side && count) choose(&m->pick, side, count, 0);
            else if (down < 0) { m->inActs = 1; m->act = 0; }
            else if (key & MENU_KEY_CROSS) return count ? MENU_PLAY : MENU_SCAN;
        }
        else if (side) choose(&m->act, side, 3, 0);
        else if (down > 0 || (key & MENU_KEY_CIRCLE)) m->inActs = 0;
        else if (key & MENU_KEY_CROSS)
        {
            if (m->act == 0) return count ? MENU_PLAY : MENU_SCAN;
            if (m->act == 1) open(m, MENU_CONTROLS);
            else m->note = LATER;
        }
        return MENU_NOTHING;
    }
    if (m->screen == MENU_PAUSE)
    {
        if (down) choose(&m->item, down, 5, 1); /* up from the first one is the way back to the library */
        else if (key & (MENU_KEY_CIRCLE | MENU_KEY_START)) return MENU_RESUME;
        else if (key & MENU_KEY_CROSS)
            switch (m->item)
            {
            case 0: return MENU_RESUME;
            case 1: open(m, MENU_CONTROLS); break;
            case 2: m->note = LATER; break;
            case 3: open(m, MENU_SETTINGS); break;
            default: return MENU_LEAVE;
            }
        return MENU_NOTHING;
    }
    if (m->screen == MENU_CONTROLS && m->test)
    {
        if (key & (MENU_KEY_CIRCLE | MENU_KEY_TRIANGLE)) m->test = 0;
        return MENU_NOTHING;
    }
    if (key & MENU_KEY_CIRCLE)
    {
        m->screen = m->back;
        m->row = 0;
        return MENU_NOTHING;
    }
    if (m->screen == MENU_CONTROLS)
    {
        MenuGame *g = (MenuGame *)menu_game(m);
        int rows[3], n;
        if (g && !g->wii) return MENU_NOTHING;
        n = hand_rows(g, rows);
        if (key & MENU_KEY_TRIANGLE)
        {
            if (g && menu_hold(g) != HOLD_SIDEWAYS) return MENU_NOTHING;
            m->test = 1;
            m->testLeft = TESTS[0].seconds + READY;
        }
        else if (down) choose(&m->row, down, n, 0);
        else if (side && rows[m->row] == HAND_TILT) return change(m, ROW_TILT, side);
        else if (side && rows[m->row] == HAND_SHAKE) return choose(&m->set.shake, side, 2, 1);
        else if (side)
        {
            g->hold = (menu_hold(g) + side + HOLDS) % HOLDS;
            return MENU_CHANGED;
        }
        return MENU_NOTHING;
    }
    if (down) choose(&m->row, down, ROWS, 0);
    else if (side || (key & MENU_KEY_CROSS)) return change(m, m->row, side < 0 ? -1 : 1);
    return MENU_NOTHING;
}

int menu_press(Menu *m, u32 key, int *sound)
{
    const int screen = m->screen, test = m->test, panel = !m->panel.empty(), at[6] = { m->tab, m->pick, m->inActs, m->act, m->row, m->item }, ask = press(m, key);
    const int now[6] = { m->tab, m->pick, m->inActs, m->act, m->row, m->item }, other = m->screen != screen || (panel && m->panel.empty());
    *sound = MENU_QUIET;
    if (!m->note.empty()) *sound = MENU_REFUSED;
    else if (ask == MENU_CHANGED || (ask == MENU_NOTHING && !other && m->test == test))
    {
        if (ask == MENU_CHANGED || memcmp(at, now, sizeof(at))) *sound = key & (MENU_KEY_LEFT | MENU_KEY_DOWN | MENU_KEY_L1 | MENU_KEY_CIRCLE) ? MENU_LOWER : MENU_HIGHER;
    }
    else *sound = (key & (MENU_KEY_CIRCLE | MENU_KEY_START) && screen != MENU_LIBRARY) || (key & MENU_KEY_CIRCLE) || (test && !m->test) || ask == MENU_LEAVE ? MENU_WENT_BACK : MENU_CHOSEN;
    return ask;
}

int menu_test(Menu *m, float seconds)
{
    if (!m->test) return 0;
    m->testLeft -= seconds;
    if (m->testLeft > 0.0f) return 1;
    if (m->test == (int)(sizeof(TESTS) / sizeof(TESTS[0])))
    {
        m->test = 0;
        return 2;
    }
    m->testLeft = TESTS[m->test++].seconds + READY;
    return 1;
}

int menu_test_step(const Menu *m) { return m->test && m->testLeft <= TESTS[m->test - 1].seconds ? m->test : 0; }

int menu_fade(Menu *m)
{
    const MenuGame *g = menu_game(m);
    const u32 c = g ? g->tint : 0x143A6B;
    const float to[3] = { (float)(c >> 16 & 255), (float)(c >> 8 & 255), (float)(c & 255) };
    float *now[3] = { &m->r, &m->g, &m->b };
    int i, moves = 0;
    for (i = 0; i < 3; i++)
    {
        const float d = to[i] - *now[i];
        if (d == 0.0f) continue;
        moves = 1;
        *now[i] = m->r < 0.0f || fabsf(d) < 1.5f ? to[i] : *now[i] + d * 0.3f;
        if (i == 0 && *now[0] == to[0] && now[1][0] < 0.0f) { m->g = to[1]; m->b = to[2]; }
    }
    return moves;
}

/* ---- pieces */
static void focus(int x, int y, int w, int h, int r)
{
    ui_ring(x - 3, y - 3, w + 6, h + 6, r + 3, 3, s_bg);
    ui_ring(x - 7, y - 7, w + 14, h + 14, r + 7, 4, RED);
}

/* The red cube of the icon: a cross and two buttons, and TEE on the top where there is room for it */
static void logo(float x, float y, float s)
{
    const float top[] = { 18, 9, 31, 16.5f, 18, 24, 5, 16.5f }, left[] = { 5, 16.5f, 18, 24, 18, 39, 5, 31.5f }, right[] = { 18, 24, 31, 16.5f, 31, 31.5f, 18, 39 };
    const float *const face[] = { top, left, right };
    static const u32 colour[] = { 0xFFFF6552u, 0xFFDE3A2Cu, 0xFFAE2419u };
    int i, k;
    for (i = 0; i < 3; i++)
    {
        float p[8];
        for (k = 0; k < 8; k += 2) { p[k] = x + face[i][k] * s; p[k + 1] = y + face[i][k + 1] * s; }
        ui_poly(p, 4, colour[i]);
    }
#define ON(cx, cy, ax, ay, bx, by, u, v) x + ((cx) + (ax) * (u) + (bx) * (v)) * s, y + ((cy) + (ay) * (u) + (by) * (v)) * s
#define LEFT_SIDE(u, v) ON(11.5f, 27.75f, 13, 7.5f, 0, 15, u, v)
#define RIGHT_SIDE(u, v) ON(24.5f, 27.75f, 13, -7.5f, 0, 15, u, v)
#define TOP_SIDE(u, v) ON(18, 16.5f, 13, 7.5f, -13, 7.5f, u, v)
    ui_line(LEFT_SIDE(-0.20f, 0), LEFT_SIDE(0.20f, 0), 3.4f * s, PAPER);
    ui_line(LEFT_SIDE(0, -0.20f), LEFT_SIDE(0, 0.20f), 3.4f * s, PAPER);
    ui_circle(RIGHT_SIDE(-0.20f, 0.17f), 2.0f * s, 0, PAPER);
    ui_circle(RIGHT_SIDE(0.20f, -0.17f), 2.0f * s, 0, PAPER);
    if (s >= 1.5f)
        for (i = 0; i < 3; i++)
        {
            const float u = -0.33f + 0.25f * (float)i, w = 0.15f, thick = 1.25f * s;
            const float up = i ? u : u + w / 2;
            ui_line(TOP_SIDE(u, -0.27f), TOP_SIDE(u + w, -0.27f), thick, PAPER);
            ui_line(TOP_SIDE(up, -0.27f), TOP_SIDE(up, 0.27f), thick, PAPER);
            if (!i) continue;
            ui_line(TOP_SIDE(u, 0), TOP_SIDE(u + w * 0.85f, 0), thick, PAPER);
            ui_line(TOP_SIDE(u, 0.27f), TOP_SIDE(u + w, 0.27f), thick, PAPER);
        }
#undef TOP_SIDE
#undef RIGHT_SIDE
#undef LEFT_SIDE
#undef ON
}

struct Turn { float x, y, s, c, n; };
static void bar(const Turn &t, float x0, float y0, float x1, float y1, float thick, u32 colour)
{
    ui_line(t.x + t.s * (x0 * t.c - y0 * t.n), t.y + t.s * (x0 * t.n + y0 * t.c), t.x + t.s * (x1 * t.c - y1 * t.n), t.y + t.s * (x1 * t.n + y1 * t.c), thick * t.s, colour);
}

static void controller(float x, float y, float scale, float degrees, u32 colour, int all)
{
    const Turn t = { x, y, scale, cosf(degrees * 0.0174532925f), sinf(degrees * 0.0174532925f) };
    int i;
    if (colour >> 24 == 255 || all)
    {
        bar(t, -64, -19, 64, -19, 118, colour);
        bar(t, -90, 0, -109, 70, 58, colour);
        bar(t, 90, 0, 109, 70, 58, colour);
    }
    if (!all) return;
    bar(t, -95, -32, -67, -32, 12, 0xFF8E99C9u);
    bar(t, -81, -46, -81, -18, 12, 0xFF8E99C9u);
    bar(t, -27, -42, -10, -42, 6, 0xFF8E99C9u);
    bar(t, 10, -42, 27, -42, 6, 0xFF8E99C9u);
    for (i = -1; i <= 1; i += 2)
    {
        bar(t, (float)i * 46, 2, (float)i * 46, 2, 42, 0xFF2B3566u);
        bar(t, (float)i * 46, 2, (float)i * 46, 2, 24, 0xFF46539Au);
    }
    bar(t, 81, -58, 89, -45, 3.4f, 0xFF7FE0B0u); bar(t, 89, -45, 73, -45, 3.4f, 0xFF7FE0B0u); bar(t, 73, -45, 81, -58, 3.4f, 0xFF7FE0B0u);
    bar(t, 106, -32, 106, -32, 17, 0xFFFF8A7Au); bar(t, 106, -32, 106, -32, 10.5f, colour);
    bar(t, 76, -19, 86, -9, 3.4f, 0xFF9CC4FFu); bar(t, 86, -19, 76, -9, 3.4f, 0xFF9CC4FFu);
    bar(t, 50, -38, 62, -38, 3.4f, 0xFFFFB3D1u); bar(t, 62, -38, 62, -26, 3.4f, 0xFFFFB3D1u); bar(t, 62, -26, 50, -26, 3.4f, 0xFFFFB3D1u); bar(t, 50, -26, 50, -38, 3.4f, 0xFFFFB3D1u);
}

/* A button: the signs X O S T < > are round, all other names are key caps. Returns its width */
static int key(const char *name, int x, int middle, int size, int measure)
{
    const float s = (float)size / 30.0f, cx = (float)x + (float)size * 0.5f, cy = (float)middle, w = 2.5f * s;
    if (name[1])
    {
        const int wide = ui_width(UI_CAP, name) + 20;
        if (!measure)
        {
            ui_box(x, middle - size / 2, wide, size, 8, INK);
            ui_text(UI_CAP, x + 10, middle, PAPER, name);
        }
        return wide;
    }
    if (measure) return size;
    ui_circle(cx, cy, 15.0f * s, 0, INK);
#define PART(x0, y0, x1, y1) ui_line(cx + (x0) * s, cy + (y0) * s, cx + (x1) * s, cy + (y1) * s, w, PAPER)
    switch (name[0])
    {
    case 'X': PART(-4.5f, -4.5f, 4.5f, 4.5f); PART(4.5f, -4.5f, -4.5f, 4.5f); break;
    case 'O': ui_circle(cx, cy, 6.0f * s, w, PAPER); break;
    case 'S': PART(-5, -5, 5, -5); PART(5, -5, 5, 5); PART(5, 5, -5, 5); PART(-5, 5, -5, -5); break;
    case 'T': PART(0, -6.4f, 6, 4); PART(6, 4, -6, 4); PART(-6, 4, 0, -6.4f); break;
    case '<': PART(2.5f, -6, -3.5f, 0); PART(-3.5f, 0, 2.5f, 6); break;
    default:  PART(-2.5f, -6, 3.5f, 0); PART(3.5f, 0, -2.5f, 6); break;
    }
#undef PART
    return size;
}

/* dashes around a box with round corners */
static void dashed(int x, int y, int w, int h, float r, u32 colour)
{
    const float a = (float)w - 2 * r, b = (float)h - 2 * r, q = r * 1.57079633f, all = 2 * (a + b) + 4 * q;
    const int n = (int)(all / 12.0f), parts = 4;
    float last[2] = { 0, 0 };
    int i, k;
    for (i = 0; i < n; i++)
        for (k = 0; k <= parts; k++)
        {
            float s = all / (float)n * ((float)i + (float)k * 0.14f), px, py, sx, sy;
            const int half = s >= a + b + 2 * q;
            if (half) s -= a + b + 2 * q;
            if (s < a) { px = r + s; py = 0; }
            else if (s < a + q) { px = r + a + r * sinf((s - a) / r); py = r - r * cosf((s - a) / r); }
            else if (s < a + q + b) { px = (float)w; py = r + s - a - q; }
            else { px = r + a + r * cosf((s - a - q - b) / r); py = r + b + r * sinf((s - a - q - b) / r); }
            sx = (float)x + (half ? (float)w - px : px);
            sy = (float)y + (half ? (float)h - py : py);
            if (k) ui_line(last[0], last[1], sx, sy, 2, colour);
            last[0] = sx;
            last[1] = sy;
        }
}

static void record_sign(int x, int middle, int size)
{
    const float s = (float)size / 30.0f, cx = (float)x + (float)size * 0.5f, cy = (float)middle;
    ui_circle(cx, cy, 12.5f * s, 2.6f * s, PAPER);
    ui_circle(cx, cy, 6.5f * s, 0, RED);
}

/* "keys|text", from the right */
static void hints(const char *const *list)
{
    int x = RIGHT, n = 0;
    while (list[n]) n++;
    while (n--)
    {
        char keys[32], *k[4], *p;
        const char *text = strchr(list[n], '|') + 1;
        int count = 0, w = ui_width(UI_HINT, text), at, i;
        snprintf(keys, sizeof(keys), "%.*s", (int)(text - list[n] - 1), list[n]);
        for (p = strtok(keys, " "); p && count < 4; p = strtok(NULL, " ")) k[count++] = p;
        for (i = 0; i < count; i++) w += key(k[i], 0, 0, 30, 1) + 9;
        x -= w;
        for (i = 0, at = x; i < count; i++) at += key(k[i], at, 676, 30, 0) + 9;
        ui_text(UI_HINT, at, 676, PAPER, text);
        x -= 26;
    }
}

static std::string fit(int font, const std::string &s, int width)
{
    std::string t = s;
    if (ui_width(font, t.c_str()) <= width) return t;
    while (!t.empty() && ui_width(font, (t + "\xE2\x80\xA6").c_str()) > width)
    {
        while (!t.empty() && ((u8)t[t.size() - 1] & 0xC0) == 0x80) t.erase(t.size() - 1);
        if (!t.empty()) t.erase(t.size() - 1);
    }
    return t + "\xE2\x80\xA6";
}

static void cover(const MenuGame &g, int x, int y, int large)
{
    const int w = large ? BIG_W : COVER_W, h = large ? BIG_H : COVER_H, r = large ? 12 : 8, font = large ? UI_SUB : UI_CAP, step = large ? 36 : 21;
    const u32 *px = large ? g.big : g.cover;
    char line[6][96];
    u32 back = 0xFF000000u;
    int n, i;
    if (px)
    {
        ui_picture(px, w, h, x, y, r);
        return;
    }
    /* no picture: its name on its colour, a bit brighter */
    for (i = 0; i < 24; i += 8) back |= ((g.tint >> i & 255) * 210 + 255 * 46) >> 8 << i;
    ui_box(x, y, w, h, r, back);
    n = ui_wrap_even(font, g.title.c_str(), w - (large ? 32 : 12), line, 6);
    if (n > 6) n = 6;
    for (i = 0; i < n; i++)
    {
        const std::string s = fit(font, line[i], w - (large ? 24 : 8));
        ui_text(font, x + (w - ui_width(font, s.c_str())) / 2, y + h / 2 + (i * 2 - n + 1) * step / 2, PAPER, s.c_str());
    }
    if (large && g.id[0])
    {
        const std::string s = std::string("Cover: ") + g.id + ".png"; /* how the file has to be called */
        ui_text(UI_NOTE, x + (w - ui_width(UI_NOTE, s.c_str())) / 2, y + h - 26, PAPER, s.c_str());
    }
}

static void screen_top(const Menu *m)
{
    char clock[16];
    logo((float)LEFT, 35, 1.0f);
    ui_text(UI_BRAND, LEFT + 48, 57, PAPER, MENU_NAME);
    snprintf(clock, sizeof(clock), "%d:%02d", m->hour, m->minute);
    ui_text(UI_TEXT, RIGHT - ui_width(UI_TEXT, clock), 56, PAPER, clock);
}

static void screen_pads(const Menu *m)
{
    int i;
    for (i = 0; i < 4; i++)
    {
        /* the parts of the shape lie on each other, so one that is not there gets a mixed colour and not a thin one */
        const u32 far = 0xFF000000u | ((s_bg >> 1 & 0x7F7F7Fu) + 0x303030u);
        controller((float)(LEFT + 15 + i * 41), 674, 0.118f, 0, m->pads >> i & 1 ? PAPER : far, 0);
    }
}

/* ---- screens */
static const char *region(char c)
{
    switch (c)
    {
    case 'E': case 'N': return "USA";
    case 'J': return "Japan";
    case 'P': case 'X': case 'Y': case 'Z': case 'L': case 'M': return "Europe";
    case 'D': return "Germany";
    case 'F': return "France";
    case 'I': return "Italy";
    case 'S': return "Spain";
    case 'H': return "Netherlands";
    case 'U': return "Australia";
    case 'R': return "Russia";
    case 'K': case 'Q': case 'T': return "Korea";
    case 'W': return "Taiwan";
    }
    return "";
}

static std::string about(const Menu *m, const MenuGame &g)
{
    static const char *const MONTH[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
    std::string s = g.wii ? "Wii" : "GameCube";
    char t[64];
    const char *where = g.known ? region(g.id[3]) : "";
    if (*where) s += std::string(", ") + where;
    if (g.bytes >= 1000000000ull) snprintf(t, sizeof(t), ", %u.%u GB.", (u32)((g.bytes + 50000000ull) / 1000000000ull), (u32)((g.bytes + 50000000ull) / 100000000ull % 10));
    else snprintf(t, sizeof(t), ", %u MB.", (u32)(g.bytes / 1000000ull));
    s += t;
    if (g.known < 0) return s + " This file cannot be read.";
    if (!g.played || g.played > m->now + 86400) return s + " Not played yet.";
    const u32 day = g.played / 86400, ago = m->now / 86400 > day ? m->now / 86400 - day : 0;
    if (ago < 2) return s + (ago ? " Played yesterday." : " Played today.");
    if (ago < 7) snprintf(t, sizeof(t), " Played %u days ago.", ago);
    else
    {
        /* the day of the year from the number of days since 1970 */
        u32 z = day + 719468, era = z / 146097, d = z % 146097, y = (d - d / 1460 + d / 36524 - d / 146096) / 365, n = d - (365 * y + y / 4 - y / 100), k = (5 * n + 2) / 153;
        (void)era;
        snprintf(t, sizeof(t), " Played on %s %u.", MONTH[k < 10 ? k + 2 : k - 10], n - (153 * k + 2) / 5 + 1);
    }
    return s + t;
}

static void draw_library(const Menu *m)
{
    static const char *const TABS[] = { "All games", "Wii", "GameCube" }, *const HINTS[] = { "X|Play", "T|Controls", "START|Settings", NULL };
    static const char *const EMPTY[] = { "X|Scan again", "START|Settings", NULL };
    const std::vector<int> list = menu_list(m);
    const int n = (int)list.size(), first = m->pick > TILES / 2 && n > TILES ? (m->pick - TILES / 2 < n - TILES ? m->pick - TILES / 2 : n - TILES) : 0;
    int i, x, w = 2 * (key("L1", 0, 0, 32, 1) + 12);
    screen_top(m);
    for (i = 0; i < 3; i++) w += ui_width(UI_TAB, TABS[i]) + 36 + 6;
    x = (UI_W - w) / 2;
    x += key("L1", x, 56, 32, 0) + 12;
    for (i = 0; i < 3; i++)
    {
        const int tw = ui_width(UI_TAB, TABS[i]) + 36;
        if (i == m->tab) ui_box(x, 34, tw, 44, 12, PAPER);
        ui_text(UI_TAB, x + 18, 56, i == m->tab ? INK : PAPER, TABS[i]);
        x += tw + 6;
    }
    key("R1", x + 6, 56, 32, 0);
    ui_box(0, 458, UI_W, 262, 0, 0x7004081Eu);
    screen_pads(m);
    if (!n)
    {
        ui_text(UI_TITLE, LEFT, 220, PAPER, "No games here yet");
        ui_text(UI_TEXT, LEFT, 290, PAPER, "Copy them to dev_hdd0/ROMS/WII or dev_hdd0/ROMS/GameCube. The same folders work on a USB stick.");
        ui_text(UI_TEXT, LEFT, 324, PAPER, "RVZ files are best. They are small and need no key.");
        ui_text(UI_TEXT, LEFT, 358, PAPER, "ISO, WBFS, CISO and GCZ files of Wii games need the keys.bin of your own Wii in dev_hdd0/ROMS.");
        ui_text(UI_TEXT, LEFT, 392, PAPER, "Covers go to dev_hdd0/ROMS/covers, named after the number of the game, for example RMCP01.png.");
        hints(EMPTY);
        return;
    }
    const MenuGame &g = m->games[list[m->pick < n ? m->pick : 0]];
    {
        char line[4][96];
        int font = UI_TITLE, step = 64, rows = ui_wrap_even(font, g.title.c_str(), 850, line, 4), y;
        static const char *const ACTS[] = { "Play", "Controls", "Record" };
        if (rows > 2)
        {
            font = UI_HEAD;
            step = 48;
            rows = ui_wrap_even(font, g.title.c_str(), 850, line, 4);
            if (rows > 3) rows = 3;
        }
        for (i = 0, y = 252 - (rows - 1) * step; i < rows; i++, y += step) ui_text(font, LEFT, y, PAPER, fit(font, line[i], 850).c_str());
        ui_text(UI_TEXT, LEFT, 312, PAPER, about(m, g).c_str());
        for (i = 0, x = LEFT; i < 3; i++)
        {
            const char *sub = "(maybe coming soon)";
            const int wide = 18 + 32 + 12 + (i == 2 ? ui_width(UI_NOTE, sub) : ui_width(UI_BOLD, ACTS[i])) + 22;
            if (i < 2)
            {
                ui_box(x, 354, wide, 64, 12, i ? GLASS : PAPER);
                key(i ? "T" : "X", x + 18, 386, 32, 0);
                ui_text(UI_BOLD, x + 62, 386, i ? PAPER : INK, ACTS[i]);
            }
            else
            {
                /* cream on the colour of the game: without alpha, or the places where two dashes meet would be brighter */
                u32 c = 0xFF000000u;
                int k;
                for (k = 0; k < 24; k += 8) c |= (((s_bg >> k & 255) * 3 + (PAPER >> k & 255) * 5) / 8) << k;
                dashed(x + 1, 355, wide - 2, 62, 11, c);
                record_sign(x + 18, 386, 32);
                ui_text(UI_BOLD, x + 62, 376, PAPER, ACTS[i]);
                ui_text(UI_NOTE, x + 62, 399, PAPER, sub);
            }
            if (m->inActs && i == m->act) focus(x, 354, wide, 64, 12);
            x += wide + 14;
        }
    }
    ui_box(RIGHT - BIG_W + 9, 90 + 9, BIG_W, BIG_H, 12, 0x5004081Eu);
    cover(g, RIGHT - BIG_W, 90, 1);
    for (i = first; i < n && i < first + TILES; i++)
        cover(m->games[list[i]], LEFT + (i - first) * TILE, SHELF, 0);
    if (!m->inActs) focus(LEFT + (m->pick - first) * TILE, SHELF, COVER_W, COVER_H, 8);
    if (n > TILES)
    {
        char at[32];
        snprintf(at, sizeof(at), "%d of %d", m->pick + 1, n);
        ui_text(UI_HINT, LEFT + 184, 676, PAPER, at);
    }
    hints(HINTS);
}

static void draw_test(const Menu *m, int x, int y)
{
    const int steps = (int)(sizeof(TESTS) / sizeof(TESTS[0])), ready = m->testLeft > TESTS[m->test - 1].seconds;
    const float left = ready ? 1.0f : m->testLeft / TESTS[m->test - 1].seconds;
    char t[48];
    ui_box(x, y, 540, 132, 12, GLASS);
    snprintf(t, sizeof(t), "Movement test %d of %d", m->test, steps);
    ui_text(UI_HINT, x + 20, y + 28, PAPER, t);
    if (ready) ui_text(UI_HINT, x + 520 - ui_width(UI_HINT, "Get ready"), y + 28, PAPER, "Get ready");
    ui_text(UI_BOLD, x + 20, y + 64, PAPER, TESTS[m->test - 1].what);
    ui_box(x + 20, y + 96, 500, 14, 7, 0x48FFF9F0u);
    ui_box(x + 20, y + 96, 14 + (int)(486.0f * left), 14, 7, RED);
}

static void draw_controls(const Menu *m)
{
    static const char *const WII[HOLDS][10][2] = { { { "X", "2" }, { "S O", "1" }, { "T", "A" }, { "L1 R1", "B" }, { "START", "+" }, { "SELECT", "\xE2\x80\x93" }, { "L2", "Home" }, { "R2", "Shake" }, { "R-stick", "Pointer" }, { "Tilt", "Steer" } },
        { { "X", "A" }, { "R2", "B" }, { "L2", "Z" }, { "L1", "C" }, { "R1 O", "Shake" }, { "S", "1" }, { "T", "2" }, { "START", "+" }, { "SELECT", "\xE2\x80\x93" }, { "R3", "Home" } },
        { { "X", "A" }, { "R2", "B" }, { "S", "1" }, { "T", "2" }, { "R1", "Shake" }, { "L-stick", "D-pad" }, { "START", "+" }, { "SELECT", "\xE2\x80\x93" }, { "R3", "Home" }, { "R-stick", "Pointer" } },
        { { "O", "a" }, { "X", "b" }, { "T", "x" }, { "S", "y" }, { "L2", "L" }, { "R2", "R" }, { "L1", "ZL" }, { "R1", "ZR" }, { "START", "+" }, { "SELECT", "\xE2\x80\x93" } } };
    static const char *const HOW[HOLDS] = { "Hold the controller like a Wii Remote turned sideways.", "Your controller works as a Wii Remote with a Nunchuk.", "Your controller works as a Wii Remote that points at the screen.",
        "Your controller works as a Classic Controller." };
    static const char *const GC[10][2] = { { "X", "A" }, { "O", "B" }, { "S", "X" }, { "T", "Y" }, { "R1", "Z" }, { "START", "Start" }, { "L2", "L" }, { "R2", "R" }, { "L-stick", "Stick" }, { "R-stick", "C-stick" } };
    static const char *const HINTS[] = { "T|Movement test", "< >|Change", "O|Back", NULL }, *const CHANGE[] = { "< >|Change", "O|Back", NULL }, *const BACK[] = { "O|Back", NULL }, *const STOP[] = { "O|Stop", NULL };
    const MenuGame *g = menu_game(m);
    const int wii = !g || g->wii, limit = LIMITS[m->set.tilt], hold = g && wii ? menu_hold(g) : HOLD_SIDEWAYS;
    char t[96];
    int rows[3], n, i;
    screen_top(m);
    ui_text(UI_HEAD, LEFT, 138, PAPER, "Controls");
    ui_text(UI_TEXT, LEFT, 183, PAPER, wii ? HOW[hold] : "Your controller works as a GameCube controller.");
    for (i = 0; i < 10; i++)
    {
        const char *const *row = wii ? WII[hold][i] : GC[i];
        const int x = LEFT + (i & 1) * 290, y = 216 + i / 2 * 80, middle = y + 33;
        char keys[16], *p;
        int at = x + 14, w = ui_width(UI_CAP, row[1]) + 22, to;
        if (w < 36) w = 36;
        to = x + 270 - 14 - w;
        ui_box(x, y, 270, 66, 12, GLASS);
        snprintf(keys, sizeof(keys), "%s", row[0]);
        for (p = strtok(keys, " "); p; p = strtok(NULL, " ")) at += key(p, at, middle, 36, 0) + 8;
        at = (at - 8 + to) / 2 - 12;
        ui_line((float)at, (float)middle, (float)at + 23, (float)middle, 2.4f, PAPER);
        ui_line((float)at + 17, (float)middle - 6, (float)at + 23, (float)middle, 2.4f, PAPER);
        ui_line((float)at + 17, (float)middle + 6, (float)at + 23, (float)middle, 2.4f, PAPER);
        ui_box(to, middle - 18, w, 36, 18, PAPER);
        ui_text(UI_CAP, to + (w - ui_width(UI_CAP, row[1])) / 2, middle, INK, row[1]);
    }
    if (wii && hold == HOLD_SIDEWAYS)
    {
        const float d = m->degrees < -76.0f ? -76.0f : m->degrees > 76.0f ? 76.0f : m->degrees, full = fabsf(m->degrees) / (float)limit;
        const float a = d * 0.0174532925f, k = (float)limit * 0.0174532925f, x = 946, y = g && !m->test ? 326 : 352; /* with a row more below it */
        ui_arc(x, y, 212, 26, (float)-limit, (float)limit, 0x48FFF9F0u);
        ui_arc(x, y, 212, 26, -76, (float)-limit, RED);
        ui_arc(x, y, 212, 26, (float)limit, 76, RED);
        snprintf(t, sizeof(t), "%d\xC2\xB0", limit);
        for (i = -1; i <= 1; i += 2) ui_text(UI_TAB, (int)(x + (float)i * 246 * sinf(k)) - ui_width(UI_TAB, t) / 2, (int)(y - 246 * cosf(k)), PAPER, t);
        ui_circle(x + 212 * sinf(a), y - 212 * cosf(a), 19.5f, 0, INK);
        ui_circle(x + 212 * sinf(a), y - 212 * cosf(a), 14.5f, 0, PAPER);
        controller(x, y - 48, 0.78f, d, INK, 1);
        snprintf(t, sizeof(t), "%d\xC2\xB0 of tilt gives %d%% steering", (int)(fabsf(m->degrees) + 0.5f), (int)((full < 1.0f ? full : 1.0f) * 100.0f + 0.5f));
        if (m->pulled) snprintf(t, sizeof(t), "Pulled up");
        ui_text(UI_ITEM, (int)x - ui_width(UI_ITEM, t) / 2, (int)y + 98, PAPER, t);
        if (m->test) draw_test(m, 676, 490);
    }
    else if (wii)
    {
        const char *const below[2] = { hold == HOLD_NUNCHUK ? "Nunchuk stick" : hold == HOLD_POINTING ? "D-pad" : "Left stick", hold == HOLD_CLASSIC ? "Right stick" : "Pointer" };
        controller(946, 280, 1.25f, 0, INK, 1);
        for (i = 0; i < 2; i++)
        {
            const float side = i ? 1.0f : -1.0f, x = 946 + side * 57.5f;
            ui_line(x, 310, x, 430, 2.4f, PAPER);
            ui_line(x, 430, x + side * 30, 430, 2.4f, PAPER);
            ui_circle(x, 306, 5, 0, PAPER);
            ui_text(UI_ITEM, (int)(x + side * 42) - (i ? 0 : ui_width(UI_ITEM, below[i])), 430, PAPER, below[i]);
        }
    }
    if (wii && !m->test)
        for (n = hand_rows(g, rows), i = 0; i < n; i++)
        {
            const int by = 632 + (i - n) * 58, middle = by + 25;
            const char *v = rows[i] == HAND_HOLD ? HOLD[hold] : rows[i] == HAND_SHAKE ? SHAKES[hold != HOLD_SIDEWAYS][m->set.shake] : t;
            if (rows[i] == HAND_TILT) snprintf(t, sizeof(t), "%d\xC2\xB0", limit);
            ui_box(676, by, 540, 50, 12, GLASS);
            ui_text(UI_TEXT, 696, middle, PAPER, rows[i] == HAND_HOLD ? "Wii Remote" : rows[i] == HAND_TILT ? ROW[ROW_TILT].name : "Shake");
            ui_text(UI_BOLD, 1069 - ui_width(UI_BOLD, v) / 2, middle, PAPER, v);
            ui_line(951, (float)middle - 8, 943, (float)middle, 3, PAPER); ui_line(943, (float)middle, 951, (float)middle + 8, 3, PAPER);
            ui_line(1187, (float)middle - 8, 1195, (float)middle, 3, PAPER); ui_line(1195, (float)middle, 1187, (float)middle + 8, 3, PAPER);
            if (i == m->row) focus(676, by, 540, 50, 12);
        }
    if (!wii)
    {
        controller(946, 330, 1.1f, 0, INK, 1);
        ui_text(UI_ITEM, 946 - ui_width(UI_ITEM, "GameCube games don\xE2\x80\x99t use tilt.") / 2, 490, PAPER, "GameCube games don\xE2\x80\x99t use tilt.");
    }
    screen_pads(m);
    {
        int x = LEFT + 184;
        x += key("START", x, 676, 30, 0) + 7;
        x += key("SELECT", x, 676, 30, 0) + 9;
        ui_text(UI_HINT, x, 676, PAPER, "Menu in a game");
    }
    hints(!wii ? BACK : m->test ? STOP : hold == HOLD_SIDEWAYS ? HINTS : CHANGE);
}

static void draw_settings(const Menu *m)
{
    static const char *const HINTS[] = { "< >|Change", "O|Back", NULL }, *const RUN[] = { "X|Run", "O|Back", NULL };
    char line[6][96], t[32];
    int i, n;
    screen_top(m);
    ui_text(UI_HEAD, LEFT, 138, PAPER, "Settings");
    for (i = 0; i < ROWS; i++)
    {
        const int y = 178 + i * 52;
        const char *v = t;
        switch (i)
        {
        case ROW_SHAPE:  v = SHAPES[m->set.shape]; break;
        case ROW_LANGUAGE: v = LANGUAGES[m->set.language]; break;
        case ROW_FPS:    v = m->set.fps ? "On" : "Off"; break;
        case ROW_VOLUME: if (menu_volume(&m->set)) snprintf(t, sizeof(t), "%d%%", menu_volume(&m->set)); else v = "Off"; break;
        case ROW_TILT:   snprintf(t, sizeof(t), "%d\xC2\xB0", menu_limit(&m->set)); break;
        case ROW_CPU:    v = m->set.cpu == 1 ? "Interpreter" : m->set.cpu ? "Careful recompiler" : "Recompiler"; break;
        case ROW_DRAW:   v = m->set.draw ? "Software" : "RSX"; break;
        case ROW_SCAN:   v = "Scan again"; break;
        default:         v = "Run"; break;
        }
        ui_box(LEFT, y, 660, 46, 12, GLASS);
        ui_text(UI_TEXT, LEFT + 20, y + 23, PAPER, ROW[i].name);
        ui_text(UI_BOLD, LEFT + 640 - ui_width(UI_BOLD, v), y + 23, PAPER, v);
        if (i == m->row) focus(LEFT, y, 660, 46, 12);
    }
    ui_text(UI_SUB, 780, 203, PAPER, ROW[m->row].name);
    n = ui_wrap(UI_TEXT, m->row == ROW_TEST && !m->report.empty() ? m->report.c_str() : ROW[m->row].help, 436, line, 6);
    for (i = 0; i < n && i < 6; i++) ui_text(UI_TEXT, 780, 245 + i * 32, PAPER, line[i]);
    ui_box(780, 489, 436, 152, 14, GLASS);
    logo(788, 528, 1.7f);
    ui_text(UI_BRAND, 856, 519, PAPER, MENU_NAME " " MENU_VERSION);
    ui_text(UI_HINT, 856, 552, PAPER, LINK);
    ui_text(UI_NOTE, 856, 583, PAPER, "Based on HarissaCube by Mohamed Aymen");
    ui_text(UI_NOTE, 856, 610, PAPER, "Free software, GPL 2.0, no warranty");
    screen_pads(m);
    hints(m->row == ROW_SCAN || m->row == ROW_TEST ? RUN : HINTS);
}

static void draw_pause(const Menu *m)
{
    static const char *const ITEMS[] = { "Resume", "Controls", "Record", "Settings", "Back to library" }, *const HINTS[] = { "X|Choose", "O|Resume", NULL };
    const MenuGame *g = menu_game(m);
    char line[2][96], t[24];
    int i, n, y = 90;
    ui_clear(0xA004081Eu);
    ui_box(0, 0, 540, UI_H, 0, s_bg);
    n = ui_wrap_even(UI_HEAD, g ? g->title.c_str() : "", 432, line, 2);
    for (i = 0; i < n && i < 2; i++, y += 48) ui_text(UI_HEAD, LEFT, y, PAPER, fit(UI_HEAD, line[i], 432).c_str());
    ui_text(UI_TEXT, LEFT, y - 6, PAPER, "Paused");
    for (i = 0, y += 34; i < 5; i++, y += 80)
    {
        ui_box(LEFT, y, 432, 68, 12, i ? GLASS : PAPER);
        if (i == 2) record_sign(LEFT + 22, y + 34, 30);
        n = LEFT + (i == 2 ? 66 : 22);
        n += ui_text(UI_ITEM, n, y + 34, i ? PAPER : INK, ITEMS[i]);
        if (i == 2) ui_text(UI_HINT, n + 8, y + 35, PAPER, "(maybe coming soon)");
        if (i == m->item) focus(LEFT, y, 432, 68, 12);
    }
    for (i = 0; i < 4; i++)
    {
        const int x = 604 + i * 157, on = m->pads >> i & 1;
        ui_box(x, 508, 141, 118, 14, INK);
        controller((float)x + 70, 542, 0.2f, 0, on ? PAPER : 0xFF585D70u, 0);
        snprintf(t, sizeof(t), "Player %d", i + 1);
        ui_text(UI_TAB, x + 70 - ui_width(UI_TAB, t) / 2, 579, PAPER, t);
        snprintf(t, sizeof(t), "%s", on ? "Connected" : "Press PS");
        ui_text(UI_NOTE, x + 70 - ui_width(UI_NOTE, t) / 2, 604, PAPER, t);
    }
    hints(HINTS);
}

static void draw_panel(const std::string &all)
{
    enum { W = 800, IN = 48 };
    char line[8][96];
    int gap[8], n = 0, y, h, i;
    size_t at = all.find('\n'), end;
    const std::string head = all.substr(0, at);
    while (at != std::string::npos && n < 8)
    {
        const int was = n;
        end = all.find('\n', at + 1);
        n += ui_wrap(UI_TEXT, all.substr(at + 1, end == std::string::npos ? end : end - at - 1).c_str(), W - 2 * IN, &line[n], 8 - n);
        if (n > 8) n = 8;
        for (i = was; i < n; i++) gap[i] = i == was ? 14 : 0;
        at = end;
    }
    for (i = 0, h = 170; i < n; i++) h += 32 + gap[i];
    y = (UI_H - h) / 2;
    ui_box(0, 0, UI_W, UI_H, 0, 0x99060A18u);
    ui_box((UI_W - W) / 2, y, W, h, 16, PAPER);
    ui_text(UI_ITEM, (UI_W - W) / 2 + IN, y + 54, INK, head.c_str());
    for (i = 0, h = y + 78; i < n; i++) ui_text(UI_TEXT, (UI_W - W) / 2 + IN, h += gap[i] + (i ? 32 : 16), INK, line[i]);
    i = (UI_W - W) / 2 + IN;
    i += key("X", i, h + 62, 34, 0) + 11;
    ui_text(UI_BOLD, i, h + 62, INK, "OK");
}

u32 menu_draw_start(float left)
{
    enum { DOT = 12, SIDE = (29 + 8) * DOT, X = RIGHT - SIDE, Y = 112, LONG = 420 };
    static const char *const HINTS[] = { "X|Skip", NULL };
    int x, y, from;
    ui_begin(UI_W, UI_H);
    s_bg = 0xFF17267Eu;
    logo((float)LEFT - 14, 92, 3.4f);
    x = ui_text(UI_TITLE, LEFT, 278, PAPER, MENU_NAME);
    ui_text(UI_SUB, LEFT + x + 18, 289, PAPER, MENU_VERSION);
    ui_text(UI_HEAD, LEFT, 372, RED, LINK);
    ui_text(UI_SUB, LEFT, 428, PAPER, "Scan the code with your phone.");
    ui_text(UI_TEXT, LEFT, 498, PAPER, "100% vibecoded with Claude Code");
    ui_text(UI_HINT, LEFT, 548, PAPER, "Based on HarissaCube by Mohamed Aymen.");
    ui_text(UI_HINT, LEFT, 577, PAPER, "Free software, GPL 2.0, no warranty. Not affiliated with Nintendo.");
    ui_box(X, Y, SIDE, SIDE, 18, 0xFFFFFFFFu);
    for (y = 0; y < 29; y++)
        for (x = 0; x < 29; x++)
        {
            if (!(LINK_QR[y] >> x & 1)) continue;
            for (from = x; x < 28 && LINK_QR[y] >> (x + 1) & 1;) x++;
            ui_box(X + (4 + from) * DOT, Y + (4 + y) * DOT, (x + 1 - from) * DOT, DOT, 0, 0xFF000000u);
        }
    hints(HINTS);
    ui_box(LEFT, 672, LONG, 8, 4, 0xFF0D1650u);
    if (left > 0.02f) ui_box(LEFT, 672, (int)((float)LONG * (left < 1 ? left : 1)), 8, 4, PAPER);
    return s_bg;
}

u32 menu_draw(const Menu *m)
{
    ui_begin(UI_W, UI_H);
    s_bg = 0xFF000000u | (u32)m->r << 16 | (u32)m->g << 8 | (u32)m->b;
    if (m->screen == MENU_PAUSE) draw_pause(m);
    else if (m->screen == MENU_LIBRARY) draw_library(m);
    else if (m->screen == MENU_CONTROLS) draw_controls(m);
    else draw_settings(m);
    if (!m->note.empty())
    {
        /* between what has to stay readable: the cover in the library, the list in the pause */
        const int middle = m->screen == MENU_PAUSE ? 910 : UI_W / 2;
        char line[2][96];
        int n = ui_wrap_even(UI_BOLD, m->note.c_str(), 580, line, 2), w = 0, i;
        if (n > 2) n = 2;
        for (i = 0; i < n; i++) if (ui_width(UI_BOLD, line[i]) > w) w = ui_width(UI_BOLD, line[i]);
        w += 48;
        ui_box(middle - w / 2, 92, w, 26 + n * 30, 12, PAPER);
        for (i = 0; i < n; i++) ui_text(UI_BOLD, middle - ui_width(UI_BOLD, line[i]) / 2, 120 + i * 30, INK, line[i]);
    }
    if (!m->panel.empty()) draw_panel(m->panel);
    return m->screen == MENU_PAUSE ? 0 : s_bg;
}

void menu_draw_fps(u32 rate, u32 speed)
{
    char t[32];
    ui_begin(FPS_W, FPS_H);
    ui_box(0, 0, FPS_W, FPS_H, 9, 0xD010162Fu);
    snprintf(t, sizeof(t), "%u fps", rate);
    ui_text(UI_TAB, 14, FPS_H / 2, PAPER, t);
    snprintf(t, sizeof(t), "%u%%", speed);
    ui_text(UI_HINT, FPS_W - 14 - ui_width(UI_HINT, t), FPS_H / 2, PAPER, t);
}
