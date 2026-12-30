# mkfont.py <font.txt> <ps3_font.cpp> : packs the letters of the menu into a source file, four bits a pixel.
# font.txt is what font.html shows when a browser opens it: it draws the typeface Rubik in eleven sizes
# Copyright (C) 2026 TheErsysEnding
# SPDX-License-Identifier: GPL-2.0-only
import sys
t = open(sys.argv[1], encoding='utf-8').read(); t = t[t.index('F 62'):t.index('\nEND')]
fonts = []
for l in t.split('\n'):
    p = l.split()
    if p[0] == 'F': fonts.append((int(p[1]), int(p[2]), [], [])); assert p[3] == 'true'
    elif p[0] == 'G':
        code, adv, left, top, w, h = int(p[1]), float(p[2]), *map(int, p[3:7]); rows = [p[7][i * w:i * w + w] for i in range(h)]
        while rows and not rows[0].strip('0'): rows.pop(0); top -= 1
        while rows and not rows[-1].strip('0'): rows.pop()
        while rows and all(r[0] == '0' for r in rows): rows = [r[1:] for r in rows]; left += 1
        while rows and all(r[-1] == '0' for r in rows): rows = [r[:-1] for r in rows]
        fonts[-1][2].append((code, round(adv * 16), left if rows else 0, top if rows else 0, len(rows[0]) if rows else 0, len(rows), rows))
    elif p[0] == 'K': fonts[-1][3].append((int(p[1]) << 8 | int(p[2]), round(float(p[3]) * 16)))
bits = bytearray(); G = []; K = []; F = []
for size, weight, gl, ke in fonts:
    gl.sort(); ke.sort(); F.append((size, len(G), len(gl), len(K), len(ke)))
    for c, adv, l, tp, w, h, rows in gl:
        G.append((len(bits), c, adv, l, tp, w, h))
        for r in rows:
            r += '0' * (len(r) & 1); bits += bytes.fromhex(r)
    K += ke
o = '''// HarissaCube PS3 Port - The letters of the menu: Rubik in eleven sizes, drawn beforehand
// The typeface: Copyright 2015 The Rubik Project Authors (https://github.com/googlefonts/rubik), SIL Open Font License 1.1
// Made by a program, four bits a pixel
#include "ps3_ui.h"
const UiGlyph g_uiGlyphs[] = {
'''
line = ''
for g in G:
    s = '{%d,%d,%d,%d,%d,%d,%d},' % g
    if len(line) + len(s) > 190: o += line + '\n'; line = ''
    line += s
o += line + '\n};\nconst UiKern g_uiKerns[] = {\n'; line = ''
for k in K:
    s = '{%d,%d},' % k
    if len(line) + len(s) > 190: o += line + '\n'; line = ''
    line += s
o += line + '\n};\nconst UiFace g_uiFaces[] = {' + ','.join('{%d,%d,%d,%d,%d}' % f for f in F) + '};\nconst u8 g_uiBits[] = {\n'
for i in range(0, len(bits), 60): o += ','.join(map(str, bits[i:i + 60])) + ',\n'
open(sys.argv[2], 'w', newline='\n').write(o + '};\n')
print(len(G), 'letters', len(K), 'pairs', len(bits), 'bytes of pixels', len(o), 'bytes of source')
