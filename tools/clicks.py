# clicks.py [<folder for wavs>] [<C++ file>] : what is heard in the menu. All of it is a mouth: lips that open with a soft plop, and two people who hum behind it. No instruments, no recordings
# Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE
# SPDX-License-Identifier: GPL-2.0-only
#   move    the lips open
#   choose  twice, the second time higher, and a short "oo" that fades away
#   back    twice, the second time lower, and a short hum
#   no      two low hums: this does not work now
import os, sys, wave
import numpy as np
from choir import SR, sing, hall

RATE = 24000 # in the program: twice as many are made of them when they are played
ROOM = hall(0.20, 0.5, 11)


def low(x, f): # softer: above f it falls by 12 dB an octave
    n = 1 << int(np.ceil(np.log2(2 * len(x)))); w = np.fft.rfftfreq(n, 1 / SR)
    return np.fft.irfft(np.fft.rfft(x, n) / np.sqrt(1 + (w / f) ** 4), n)[:len(x)]


def put(parts, dur, room, fade): # [(sound, gain, at)]
    n = int(dur * SR); y = np.zeros(n)
    for x, g, at in parts:
        i = int(at * SR); x = x[:n - i]; y[i:i + len(x)] += g * x
    r = ROOM.mean(0); k = 1 << int(np.ceil(np.log2(n + len(r)))); wet = np.fft.irfft(np.fft.rfft(y, k) * np.fft.rfft(r, k), k)[:n]
    y = y + room * wet * np.sqrt(np.sum(y * y) / np.sum(wet * wet)); f = int(fade * SR); y[-f:] *= 0.5 + 0.5 * np.cos(np.pi * np.arange(f) / f)
    return y


def plop(f, tau, seed, air=1.0, up=1.9): # the lips open: the hollow of the mouth rings for a moment, higher the further they are open, and the air that was behind them goes out
    rng = np.random.default_rng(seed); n = int((tau * 7 + 0.015) * SR); t = np.arange(n) / SR; ph = 2 * np.pi * np.cumsum(f * up ** -np.exp(-t / (tau * 0.5))) / SR
    y = (1 - np.exp(-t / 0.0009)) * np.exp(-t / tau) * np.sin(ph) + 0.34 * (1 - np.exp(-t / 0.0005)) * np.exp(-t / (tau * 0.45)) * np.sin(2.37 * ph + 0.7)
    k = 1 << int(np.ceil(np.log2(2 * n))); w = np.fft.rfftfreq(k, 1 / SR); c = 3.4 * f; puff = np.fft.irfft(np.fft.rfft(rng.uniform(-1, 1, n), k) / (1 + 1j * 1.0 * (w / c - c / np.maximum(w, 1e-3))), k)[:n]
    return low(y + 0.9 * air * puff * np.exp(-t / 0.0028) * (1 - np.exp(-t / 0.0004)), 5200)


def voices(notes, vowel, level, dur, seed, bright=2.0): # each hums or sings one note, never higher than somebody speaks. A little brighter than it is, or the speakers of a TV leave nothing of it
    y = 0
    for i, p in enumerate(notes): x = sing(dur, p, [(0, vowel)], level, size=0.95 + 0.05 * i, soft=0.8, breath=0.05, vib=(5, 0), seed=seed + i); y = y + x / np.abs(x).max()
    n = 1 << int(np.ceil(np.log2(2 * len(y)))); f = np.fft.rfftfreq(n, 1 / SR); y = np.fft.irfft(np.fft.rfft(y, n) * (1 + bright * (f / 520) ** 2 / (1 + (f / 520) ** 2)) / np.sqrt(1 + (f / 3200) ** 4), n)[:len(y)]
    return y / np.abs(y).max()


# The notes are D and A, so all of them fit together
def move(): return put([(plop(440, 0.0125, 3, 0.8), 1.0, 0)], 0.11, 0.08, 0.03)


def choose():
    tail = voices([[(0, 50)], [(0, 57)], [(0, 62)]], 'oo', [(0.00, 0), (0.045, 1), (0.10, 0.8), (0.30, 0)], 0.31, 21)
    return put([(plop(294, 0.013, 5), 0.62, 0), (plop(440, 0.019, 6), 0.95, 0.068), (tail, 0.42, 0.070)], 0.42, 0.16, 0.08)


def back():
    tail = voices([[(0, 50)], [(0, 57)]], 'oo', [(0.00, 0), (0.045, 1), (0.09, 0.8), (0.24, 0)], 0.25, 31)
    return put([(plop(440, 0.012, 7), 0.66, 0), (plop(294, 0.021, 8), 0.95, 0.066), (tail, 0.38, 0.068)], 0.36, 0.14, 0.07)


def no():
    two = voices([[(0, 50), (0.27, 48.5)], [(0, 53), (0.27, 51.5)]], 'm', [(0.00, 0), (0.022, 1), (0.062, 0.8), (0.092, 0.0), (0.130, 0.0), (0.152, 1), (0.200, 0.8), (0.27, 0)], 0.28, 41, 5.0)
    return put([(two, 0.9, 0.0), (plop(190, 0.014, 9, 0.5), 0.5, 0), (plop(180, 0.014, 10, 0.5), 0.5, 0.130)], 0.35, 0.14, 0.06)


SOUNDS = [('move', move, -30.0), ('choose', choose, -26.0), ('back', back, -27.0), ('no', no, -27.5)] # the last number: how loud its loudest 50 ms are, on a TV


def loud(y): # in dB, weighted as the ear does it (A), without what small speakers leave out
    n = 1 << int(np.ceil(np.log2(2 * len(y)))); f = np.maximum(np.fft.rfftfreq(n, 1 / SR), 1e-3)
    ear = f ** 4 * 12194 ** 2 / ((f ** 2 + 20.6 ** 2) * np.sqrt((f ** 2 + 107.7 ** 2) * (f ** 2 + 737.9 ** 2)) * (f ** 2 + 12194 ** 2)) * 10 ** 0.1 / np.sqrt(1 + (200 / f) ** 8)
    z = np.fft.irfft(np.fft.rfft(y, n) * ear, n)[:len(y)]; return 10 * np.log10(np.convolve(z * z, np.ones(2400) / 2400, 'full').max())

if __name__ == '__main__':
    made = {k: (lambda y: y * 10 ** ((db - loud(y)) / 20))(f()) for k, f, db in SOUNDS}
    print(', '.join('%s: %.2f s, highest %.2f' % (k, len(y) / SR, np.abs(y).max()) for k, y in made.items()))
    if len(sys.argv) > 1:
        os.makedirs(sys.argv[1], exist_ok=True)
        def save(name, y):
            w = wave.open(sys.argv[1] + '/' + name + '.wav', 'wb'); w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR); w.writeframes((np.repeat(np.clip(y, -1, 1)[:, None], 2, 1) * 32767).astype('<i2').tobytes()); w.close()
        for k, y in made.items(): save(k, np.concatenate([y, np.zeros(SR // 10)]))
        def at_pitch(y, p): return np.interp(np.arange(0, len(y) - 1, p), np.arange(len(y)), y) # as the program does it: a step to the right a bit higher, one to the left a bit lower
        order = [(0.0, 'move', 1.06), (0.35, 'move', 1.06), (0.70, 'move', 1.06), (1.05, 'move', 1.06), (1.60, 'move', 0.94), (1.95, 'move', 0.94), (2.60, 'choose', 1), (3.6, 'move', 0.94), (3.95, 'move', 0.94), (4.5, 'back', 1), (5.5, 'no', 1)] + \
                [(6.6 + 0.1 * i, 'move', 1.06) for i in range(8)] + [(7.8, 'choose', 1), (8.7, 'back', 1)]
        y = np.zeros(int(9.6 * SR))
        for t, k, p in order: x = at_pitch(made[k], p); i = int((0.2 + t) * SR); y[i:i + len(x)] += x
        save('all', y)
    if len(sys.argv) > 2:
        o = ['// HarissaCube PS3 Port - What is heard in the menu, made by tools/clicks.py out of nothing but numbers: lips and a short hum', '// SPDX-License-Identifier: GPL-2.0-only', '#include "ps3_clicks.h"', '']
        for k, y in made.items():
            n = 1 << int(np.ceil(np.log2(2 * len(y)))); half = np.fft.irfft(np.fft.rfft(y, n)[:n // 4 + 1], n // 2) * 0.5; v = np.round(np.clip(half[:len(y) // 2], -1, 1) * 32767).astype(int); v[-1] = 0 # every second one, without what they cannot hold
            o.append('static const s16 %s[%d] = {' % (k, len(v))); o += [' ' + ','.join('%d' % x for x in v[i:i + 40]) + ',' for i in range(0, len(v), 40)]; o.append('};')
        o += ['', 'const Click g_clicks[CLICKS] = { %s };' % ', '.join('{ %s, sizeof(%s) / 2 }' % (k, k) for k in made), '']
        open(sys.argv[2], 'w', encoding='utf-8', newline='\n').write('\n'.join(o))
        print('%d bytes of samples' % sum(len(y) // 2 * 2 for y in made.values()))
