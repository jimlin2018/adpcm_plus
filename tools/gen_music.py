#!/usr/bin/env python3
"""Generated music band (drums + chords + lead + room), 48 kHz. Our own generator, copied verbatim from
the NR training data tools so the material set is reproducible without that repo (same RNG order)."""
from __future__ import annotations

import numpy as np
from scipy.signal import butter, fftconvolve, sosfilt

SR = 48000


def room(rng, x: np.ndarray) -> np.ndarray:
    rt60 = rng.uniform(0.3, 1.0)
    n = int(rt60 * SR)
    t = np.arange(n) / SR
    tail = rng.standard_normal(n) * np.exp(-6.9 * t / rt60)
    tail[:int(0.003 * SR)] = 0
    drr = rng.uniform(-6, 3)
    h = tail / np.sqrt((tail ** 2).sum()) * 10 ** (-drr / 20)
    h[0] += 1.0
    return fftconvolve(x, h)[:len(x)].astype(np.float32)



# ----------------------------------------------------------------------------------------------- synthesis
def _env(n, a, d, rng=None):
    t = np.arange(n) / SR
    e = np.minimum(1.0, t / max(a, 1e-4)) * np.exp(-np.maximum(0, t - a) / max(d, 1e-4))
    return e.astype(np.float32)


def _bp(x, lo, hi, order=2):
    lo, hi = max(20.0, lo), min(hi, SR / 2 * 0.98)
    return sosfilt(butter(order, [lo, hi], "band", fs=SR, output="sos"), x).astype(np.float32)


def _hp(x, f, order=2):
    return sosfilt(butter(order, min(f, SR / 2 * 0.95), "high", fs=SR, output="sos"), x).astype(np.float32)


def _drum(rng, kind):
    if kind == "kick":
        n = int(rng.uniform(0.25, 0.5) * SR); t = np.arange(n) / SR
        f0, f1 = rng.uniform(90, 180), rng.uniform(40, 60)
        f = f1 + (f0 - f1) * np.exp(-t / rng.uniform(0.02, 0.06))
        x = np.sin(2 * np.pi * np.cumsum(f) / SR) * _env(n, 0.001, rng.uniform(0.08, 0.25))
        x += 0.3 * _hp(rng.standard_normal(n).astype(np.float32), 2000) * _env(n, 0.0005, 0.004)
    elif kind == "snare":
        n = int(rng.uniform(0.15, 0.35) * SR)
        x = _bp(rng.standard_normal(n).astype(np.float32), rng.uniform(800, 2000), rng.uniform(8000, 16000)) * _env(n, 0.001, rng.uniform(0.04, 0.12))
        t = np.arange(n) / SR
        x += 0.5 * np.sin(2 * np.pi * rng.uniform(160, 260) * t) * _env(n, 0.001, 0.05)
    elif kind in ("hat", "open_hat", "cymbal"):
        dec = {"hat": (0.015, 0.05), "open_hat": (0.12, 0.3), "cymbal": (0.6, 1.8)}[kind]
        n = int(min(2.0, dec[1] * 4) * SR)
        x = _hp(rng.standard_normal(n).astype(np.float32), rng.uniform(5000, 9000), 4) * _env(n, 0.0005, rng.uniform(*dec))
    else:  # tom
        n = int(0.4 * SR); t = np.arange(n) / SR; f0 = rng.uniform(80, 300)
        x = np.sin(2 * np.pi * np.cumsum(f0 * (1 + 0.5 * np.exp(-t / 0.03))) / SR) * _env(n, 0.001, rng.uniform(0.1, 0.25))
    return x.astype(np.float32)


def drums(rng, n):
    bpm = rng.uniform(70, 180); step = 60 / bpm / 4; swing = rng.uniform(0, 0.3)
    out = np.zeros(n + SR, np.float32)
    pat = {"kick": rng.random(16) < np.where(np.arange(16) % 4 == 0, 0.9, 0.15),
           "snare": rng.random(16) < np.where(np.arange(16) % 8 == 4, 0.9, 0.08),
           "hat": rng.random(16) < rng.uniform(0.4, 0.95),
           "open_hat": rng.random(16) < 0.08, "tom": rng.random(16) < 0.05, "cymbal": rng.random(16) < 0.03}
    kits = {k: [_drum(rng, k) for _ in range(2)] for k in pat}
    lv = {"kick": 1.0, "snare": 0.8, "hat": 0.3, "open_hat": 0.35, "tom": 0.6, "cymbal": 0.4}
    i = 0
    while True:
        t0 = (i * step + (swing * step if i % 2 else 0)) * SR
        if t0 >= n:
            break
        for k, p in pat.items():
            if p[i % 16] and rng.random() > 0.05:
                s = kits[k][rng.integers(2)] * lv[k] * rng.uniform(0.6, 1.0)
                a = int(t0); out[a:a + len(s)] += s[:len(out) - a]
        i += 1
    return out[:n]


def _note(rng, f, n, timbre):
    t = np.arange(n) / SR
    vib = 1 + rng.uniform(0, 0.004) * np.sin(2 * np.pi * rng.uniform(4, 6.5) * t)
    ph = 2 * np.pi * f * np.cumsum(vib) / SR
    if timbre == "fm":
        x = np.sin(ph + rng.uniform(0.5, 4) * np.exp(-t / rng.uniform(0.1, 1.0)) * np.sin(ph * rng.choice([1, 2, 3, 0.5])))
    else:
        kmax = int(min(60, 20000 / f))
        k = np.arange(1, kmax + 1)
        if timbre == "saw":
            amp = 1 / k
        elif timbre == "square":
            amp = np.where(k % 2 == 1, 1 / k, 0)
        else:  # organ
            amp = np.where(np.isin(k, [1, 2, 3, 4, 6, 8]), 1 / np.sqrt(k), 0)
        x = (amp[:, None] * np.sin(k[:, None] * ph[None, :])).sum(0)
    return x.astype(np.float32)


def chords(rng, n):
    root = 110 * 2 ** (rng.integers(0, 12) / 12)
    prog = rng.choice([[0, 5, 7, 0], [0, 9, 5, 7], [0, 7, 9, 5], [0, 3, 10, 5], [2, 7, 0, 0]])
    minor = rng.random() < 0.4
    bar = rng.uniform(1.2, 3.0); out = np.zeros(n, np.float32)
    timbre = rng.choice(["saw", "square", "fm", "organ"]); nv = int(rng.integers(3, 7))
    a, d = rng.uniform(0.005, 0.3), rng.uniform(0.3, 2.5)
    for bi in range(int(np.ceil(n / (bar * SR)))):
        r = root * 2 ** (prog[bi % 4] / 12)
        iv = [0, 3 if minor else 4, 7, 10 if rng.random() < 0.4 else 12, 14, 19][:nv]
        st = int(bi * bar * SR); L = min(n - st, int(bar * SR))
        if L <= 0:
            break
        for v in iv:
            f = r * 2 ** (v / 12) * (2 if rng.random() < 0.3 else 1)
            out[st:st + L] += _note(rng, f, L, timbre) * _env(L, a, d) * rng.uniform(0.5, 1.0)
        # bass
        out[st:st + L] += 1.2 * _note(rng, r / 2, L, "saw" if rng.random() < 0.5 else "organ") * _env(L, 0.005, rng.uniform(0.2, 1.0))
    if rng.random() < 0.5:  # lead line
        step = bar / rng.choice([4, 8]); scale = [0, 2, 4, 7, 9, 12, 14]
        for i in range(int(n / (step * SR))):
            if rng.random() < 0.7:
                st = int(i * step * SR); L = int(step * SR * rng.uniform(0.5, 1.0))
                L = min(L, n - st)
                out[st:st + L] += 0.7 * _note(rng, root * 4 * 2 ** (scale[rng.integers(len(scale))] / 12), L, rng.choice(["saw", "fm", "square"])) * _env(L, 0.01, step)
    return out


def band(rng, n):
    d = drums(rng, n); c = chords(rng, n)
    x = d / (np.sqrt(np.mean(d ** 2)) + 1e-9) * 10 ** (rng.uniform(-6, 3) / 20) + c / (np.sqrt(np.mean(c ** 2)) + 1e-9)
    return room(rng, x)

