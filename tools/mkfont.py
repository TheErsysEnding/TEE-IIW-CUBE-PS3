# mkfont.py <outline.txt> <ps3_font.cpp> : packs the letters of the menu into a source file, as polygons.
# outline.txt is what font.html shows when a browser opens it: it draws the typeface Rubik in four weights and follows its edges
# Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE
# SPDX-License-Identifier: GPL-2.0-only
import sys
FACES = [(62, 800), (44, 800), (30, 700), (26, 700), (24, 600), (22, 400), (22, 600), (20, 400), (20, 600), (17, 400), (17, 600)]  # in the order of UiFont
fonts = {}; at = None
for l in open(sys.argv[1], encoding='utf-8').read().split('\n'):
    if l.startswith('W '):
        p = l.split(); assert p[2] == 'true'; at = fonts[int(p[1])] = ([], [])
    elif l.startswith('G '):
        p = l.split(' /'); a = p[0].split()
        at[0].append((int(a[1]), round(float(a[2]) * 8), [[tuple(map(int, z.split(','))) for z in c.split()] for c in p[1:]]))
    elif l.startswith('K '):
        a = l.split(); at[1].append((int(a[1]) << 8 | int(a[2]), round(float(a[3]) * 8)))
ink = bytearray(); G = []; K = []; W = []; where = {}; most = 0
s16 = lambda v: (v & 0xFFFF).to_bytes(2, 'big')
for w in sorted(fonts):
    gl, ke = fonts[w]; gl.sort(); ke.sort(); where[w] = len(W); W.append((len(G), len(gl), len(K), len(ke)))
    for code, adv, contours in gl:
        assert adv < 32768 and len(contours) < 256; G.append((len(ink), code, adv)); ink.append(len(contours)); most = max(most, sum(map(len, contours)))
        for c in contours:
            assert 2 < len(c) < 256; ink.append(len(c)); x, y = c[0]; ink += s16(x) + s16(y)
            for a, b in c[1:]:
                dx, dy = a - x, b - y; x, y = a, b
                ink += bytes([dx & 255, dy & 255]) if -128 < dx < 128 and -128 < dy < 128 else b'\x80' + s16(dx) + s16(dy)
    K += ke
def rows(items):
    o = line = ''
    for s in items:
        if len(line) + len(s) > 190: o += line + '\n'; line = ''
        line += s
    return o + line + '\n'
o = '''// HarissaCube PS3 Port - The letters of the menu: Rubik in four weights, as polygons
// The typeface: Copyright 2015 The Rubik Project Authors (https://github.com/googlefonts/rubik), SIL Open Font License 1.1
// Made by a program. Everything in 1/1024 of the size of a letter. For each: how many outlines; for each of these: how many corners, where the first one is, and then the ways to the others,
// 2 bytes each, or 128 and 4 bytes for a long one. What lies inside is to the right
#include "ps3_ui.h"
const UiGlyph g_uiGlyphs[] = {
''' + rows('{%d,%d,%d},' % g for g in G) + '};\nconst UiKern g_uiKerns[] = {\n' + rows('{%d,%d},' % k for k in K) + '};\nconst UiWeight g_uiWeights[] = {' + ','.join('{%d,%d,%d,%d}' % w for w in W) \
    + '};\nconst UiFace g_uiFaces[] = {' + ','.join('{%d,%d}' % (s, where[w]) for s, w in FACES) + '};\nconst u8 g_uiInk[] = {\n'
for i in range(0, len(ink), 60): o += ','.join(map(str, ink[i:i + 60])) + ',\n'
open(sys.argv[2], 'w', encoding='utf-8', newline='\n').write(o + '};\n')
print(len(G), 'letters', len(K), 'pairs', len(ink), 'bytes of outlines, the longest has', most, 'corners;', len(o), 'bytes of source')
