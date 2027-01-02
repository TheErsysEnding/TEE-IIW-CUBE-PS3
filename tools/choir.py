# choir.py : singing voices, breath and lips out of nothing but numbers. No instruments, no recordings, no samples.
# Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE
# SPDX-License-Identifier: GPL-2.0-only
# A singer = vocal folds (harmonics whose level falls with the pitch) through a mouth (five resonances that move from vowel to vowel), with
# vibrato that starts late, a pitch that is never quite still, and breath that comes with every opening of the folds.
import numpy as np

SR = 48000
VOWEL = { # resonances of the mouth in Hz, their widths; the last number: how much of the sound goes through the nose
    'm': ((250, 1050, 2150, 3050, 3900), (70, 300, 380, 450, 550), 1.0),
    'n': ((260, 1450, 2350, 3150, 3900), (80, 300, 380, 450, 550), 0.8),
    'u': ((320, 780, 2300, 2950, 3700), (65, 85, 140, 190, 260), 0.0),
    'o': ((440, 830, 2420, 2950, 3700), (75, 90, 140, 190, 260), 0.0),
    'oo': ((380, 800, 2350, 2950, 3700), (70, 88, 140, 190, 260), 0.0),
    'a': ((690, 1120, 2520, 3000, 3700), (95, 110, 160, 200, 270), 0.0),
    'uh': ((590, 1080, 2450, 2980, 3700), (90, 110, 160, 200, 270), 0.0),
}


def hz(note): # MIDI number, fractions are cents
    return 440.0 * 2.0 ** ((np.asarray(note, float) - 69) / 12)


def smooth(points, t): # a curve through (time, value) points, without corners
    p = np.array(points, float); x = np.interp(t, p[:, 0], np.arange(len(p))); i = np.minimum(x.astype(int), len(p) - 2); u = x - i; u = u * u * (3 - 2 * u)
    return p[i, 1] * (1 - u) + p[i + 1, 1] * u


def slow(n, step, rng): # a random curve that needs about <step> seconds for a change, standard deviation about 1
    k = int(n / (step * SR)) + 4; g = rng.standard_normal(k); x = np.arange(n) / (step * SR); i = x.astype(int); u = x - i; u = u * u * (3 - 2 * u)
    return g[i] * (1 - u) + g[i + 1] * u


def mouth(path, t, size): # the resonances over the time: path = [(time, vowel)], size = 1 a woman's or a small man's mouth, less = longer
    v = [VOWEL[k] for _, k in path]; at = [a for a, _ in path]
    if len(path) == 1: at, v = [0, 1], v * 2
    F = np.stack([smooth([(a, x[0][j]) for a, x in zip(at, v)], t) * size for j in range(5)]); B = np.stack([smooth([(a, x[1][j]) for a, x in zip(at, v)], t) for j in range(5)])
    return F, B, smooth([(a, x[2]) for a, x in zip(at, v)], t)


def through(f, F, B, nose): # what the mouth does to a sound of the frequency f (complex: it also shifts it)
    h = np.ones(np.broadcast(f, F[0]).shape, complex)
    for j in range(5):
        p = -np.pi * B[j] + 2j * np.pi * F[j]; s = 2j * np.pi * f; h = h * (p * np.conj(p)) / ((s - p) * (s - np.conj(p)))
    h = h * np.maximum(1, f / (0.97 * F[4])) ** 8.6 # above the fifth resonance there are more of them: it goes on falling slowly, not like a stone
    return h * (1 - nose * (1 - 1 / (1 + (f / 420.0) ** 2) ** 0.75))


def sing(dur, pitch, vowels, level, size=1.0, soft=1.0, breath=0.05, vib=(5.2, 0.16), vib_from=0.5, seed=1):
    """one singer. pitch: [(s, MIDI note)], vowels: [(s, vowel)], level: [(s, 0..1)], soft: how fast the overtones fall (1 clear, 2 very soft)"""
    rng = np.random.default_rng(seed); n = int(dur * SR); t = np.arange(n) / SR; rate = vib[0] * rng.uniform(0.94, 1.06)
    wob = np.sin(2 * np.pi * np.cumsum(rate * (1 + 0.05 * slow(n, 0.4, rng))) / SR + rng.uniform(0, 6)) * vib[1] * np.clip((t - vib_from) / 0.8, 0, 1)
    f0 = hz(smooth(pitch, t) + wob + 0.055 * slow(n, 0.23, rng) + 0.02 * slow(n, 0.04, rng)); ph = 2 * np.pi * np.cumsum(f0) / SR
    lev = smooth(level, t) * (1 + 0.05 * slow(n, 0.15, rng)) * (1 + 0.10 * wob)
    grid = np.arange(0, n + 240, 240); tg = np.minimum(grid, n - 1) / SR; fg = f0[np.minimum(grid, n - 1)]; F, B, nose = mouth(vowels, tg, size); loud = np.clip(smooth(level, tg), 0.02, 1)
    out = np.zeros(n); top = int(min(48, 8500 / f0.min())); k = np.arange(1, top + 1)[:, None]; f = k * fg[None]
    h = k ** -(0.55 + 0.45 * soft + 0.3 * (1 - loud))[None] * np.clip((10000 - f) / 3000, 0, 1) * through(f, F[:, None], B[:, None], nose[None]) * (1 + (f / 3600) ** 2) # sung softly = fewer overtones; the last factor: the resonances above the fifth
    h = h / np.sqrt((np.abs(h) ** 2).sum(0)) ** 0.85 # the level says how loud it is, not the vowel
    x = np.arange(n)
    for j in range(top): out += np.interp(x, grid, np.abs(h[j])) * np.sin((j + 1) * ph + np.interp(x, grid, np.unwrap(np.angle(h[j]))))
    out *= lev
    if breath:
        air = rng.standard_normal(n) * (0.45 + 0.55 * (0.5 + 0.5 * np.cos(ph))) # the folds let the air through once in every period
        out += breath * whisper(air, vowels, size) * np.sqrt(np.clip(smooth(level, t), 0, 1))
    return out


def whisper(air, vowels, size=1.0, low=350.0, teeth=0.45): # breath through the same mouth, and a little of it hisses softly at the teeth and the lips
    n = len(air); W, H = 1024, 256; win = np.hanning(W + 1)[:W]; x = np.concatenate([np.zeros(W), air, np.zeros(2 * W)]); m = (len(x) - W) // H; i = np.arange(m)[:, None] * H + np.arange(W)[None]
    S = np.fft.rfft(x[i] * win, axis=1); fr = np.fft.rfftfreq(W, 1 / SR); at = np.clip((np.arange(m) * H + W / 2 - W) / SR, 0, n / SR); F, B, nose = mouth(vowels, at, size)
    G = np.abs(through(fr[None, :], F[:, :, None], B[:, :, None] * 1.6, nose[:, None])) * (fr / 1500 * (fr / (fr + low)) / (1 + (fr / 7000) ** 2))[None] * np.clip((16000 - fr) / 7000, 0, 1)[None] # lips send the high parts out better
    G = np.sqrt(G ** 2 + (teeth * (fr / 5200) / np.sqrt((1 - (fr / 5200) ** 2) ** 2 + (fr / 5200 / 0.55) ** 2 + 1e-9) * np.clip((14000 - fr) / 8000, 0, 1)) ** 2)
    y = np.zeros(len(x)); s = np.fft.irfft(S * G, W, axis=1) * win
    for a in range(m): y[a * H:a * H + W] += s[a]
    return y[W:W + n] / 1.5


def lips(note, tau, seed=1, air=0.5): # a soft plop: the lips open, the hollow of the mouth rings for a moment and rises a little
    rng = np.random.default_rng(seed); n = int((tau * 7 + 0.02) * SR); t = np.arange(n) / SR; f = hz(note) * 1.7 ** -np.exp(-t / (tau * 0.5)); ph = 2 * np.pi * np.cumsum(f) / SR
    y = (1 - np.exp(-t / 0.0012)) * np.exp(-t / tau) * (np.sin(ph) + 0.22 * np.exp(-t / (tau * 0.4)) * np.sin(2.4 * ph + 0.7))
    p = np.convolve(rng.standard_normal(n), np.hanning(24) / 6, 'same'); return y + air * 0.35 * p * np.exp(-t / 0.004) * (1 - np.exp(-t / 0.0006))


def hall(size, dark, seed): # the room: thousands of echoes, the high ones die first; left and right are different
    rng = np.random.default_rng(seed); n = int(size * 1.25 * SR); t = np.arange(n) / SR; fr = np.fft.rfftfreq(n, 1 / SR); out = []
    for ch in range(2):
        y = np.zeros(n); edge = [0, 180, 420, 900, 1900, 3800, 7600, 24000]; last = [1.05, 1.0, 1.0, 0.92, 0.74, 0.5, 0.28]
        for lo, hi, d in zip(edge, edge[1:], last):
            S = np.fft.rfft(rng.standard_normal(n)); S[(fr < lo) | (fr >= hi)] = 0; y += np.fft.irfft(S, n) * np.exp(-6.9 * t / (size * d)) * (dark if lo >= 1900 else 1.0) ** (1 if lo < 3800 else 2)
        y *= np.clip(t / 0.030, 0, 1) ** 1.5 # it builds up, like in a real hall
        for k in range(9): y[int(rng.uniform(0.009, 0.055) * SR)] += rng.choice([-1, 1]) * rng.uniform(2, 5)
        out.append(y / np.sqrt(np.sum(y * y)))
    return np.stack(out)


class Mix:
    def __init__(self, dur): self.n = int(dur * SR); self.dry = np.zeros((2, self.n)); self.wet = np.zeros((2, self.n))
    def add(self, x, at=0.0, gain=1.0, pan=0.0, wet=0.5): # pan -1 .. 1
        i = int(at * SR); x = x[:max(0, self.n - i)] * gain; a = (pan + 1) * np.pi / 4; delay = int(abs(pan) * 0.0004 * SR)
        for ch, g in ((0, np.cos(a)), (1, np.sin(a))):
            d = delay if (ch == 0) == (pan > 0) else 0; y = x[:max(0, self.n - i - d)] * g; self.dry[ch, i + d:i + d + len(y)] += y * (1 - 0.35 * wet); self.wet[ch, i + d:i + d + len(y)] += y * wet
    def done(self, room, peak=0.7, fade=0.6):
        m = self.n + room.shape[1]; k = 1 << int(np.ceil(np.log2(m))); fr = np.fft.rfftfreq(k, 1 / SR); cut = 1 / np.sqrt(1 + (55 / np.maximum(fr, 1e-3)) ** 6) * (1 + 0.6 * (fr / 2500) ** 2 / (1 + (fr / 2500) ** 2)); w = self.wet
        w = np.stack([0.8 * w[0] + 0.2 * w[1], 0.8 * w[1] + 0.2 * w[0]]); out = []
        for ch in range(2): out.append(np.fft.irfft((np.fft.rfft(self.dry[ch], k) + 0.9 * np.fft.rfft(w[ch], k) * np.fft.rfft(room[ch], k)) * cut, k)[:self.n])
        y = np.stack(out); f = int(fade * SR); y[:, -f:] *= 0.5 + 0.5 * np.cos(np.pi * np.arange(f) / f); return y * peak / np.abs(y).max()
