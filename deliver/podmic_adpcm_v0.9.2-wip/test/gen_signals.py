#!/usr/bin/env python3
"""Synthetic test inputs for the podmic_adpcm vectors (no recordings): deterministic (fixed seeds).
  gen_signals.py OUT_DIR [FRAME]   (FRAME 144 or 120: length of the loss list v1_speechlike_loss.txt;
                                    the wav inputs are the same for both)"""
import sys, wave
from pathlib import Path
import numpy as np
SR = 48000
out = Path(sys.argv[1]); out.mkdir(parents=True, exist_ok=True)
FRAME = int(sys.argv[2]) if len(sys.argv) > 2 else 144
rng = np.random.default_rng(20261221)
def save(name, x):
    y = np.clip(np.round(x * 32767), -32768, 32767).astype('<i2')
    with wave.open(str(out / f"{name}.wav"), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(SR); w.writeframes(y.tobytes())
t = np.arange(4 * SR) / SR
# 1: speech-like: 14 harmonics with 1/h roll-off on a gliding f0, syllable envelope, breath noise
f0 = 120 + 60 * np.sin(2 * np.pi * 0.7 * t) + 30 * np.sin(2 * np.pi * 2.3 * t)
ph = 2 * np.pi * np.cumsum(f0) / SR
env = np.clip(np.sin(2 * np.pi * 3.1 * t), 0, None) ** 0.7
v = sum(np.sin(h * ph) / h for h in range(1, 15))
save("v1_speechlike", 0.3 * env * v + 0.01 * rng.standard_normal(len(t)) * (0.3 + env))
# 2: log sweep 20 Hz -> 20 kHz, -9 dBFS peak
f1, f2, T = 20.0, 20000.0, 4.0
k = np.log(f2 / f1)
save("v2_sweep", 0.355 * np.sin(2 * np.pi * f1 * T / k * (np.exp(t / T * k) - 1)))
# 3: noise bursts (white, then low-passed), silence, near full scale tone (overload)
n3 = np.zeros(3 * SR)
n3[0:SR // 2] = 0.25 * rng.standard_normal(SR // 2)
b = rng.standard_normal(SR // 2); b = np.convolve(b, np.ones(8) / 8, "same")
n3[SR:SR + SR // 2] = 0.5 * b
tt = np.arange(SR // 2) / SR
n3[2 * SR:2 * SR + SR // 2] = 0.95 * np.sin(2 * np.pi * 440 * tt)
save("v3_noise_overload", np.clip(n3, -1, 1))
# 4: stepped tones 100 Hz, 1 kHz, 5 kHz, 12 kHz (0.6 s each, hard switch), then low-level 1 kHz (-60 dBFS)
seg = []
for f in (100, 1000, 5000, 12000):
    ts = np.arange(int(0.6 * SR)) / SR; seg.append(0.3 * np.sin(2 * np.pi * f * ts))
ts = np.arange(int(0.6 * SR)) / SR; seg.append(0.001 * np.sin(2 * np.pi * 1000 * ts))
save("v4_tones", np.concatenate(seg))
# loss pattern for v1 (400 packets/s, 4 s = 1600 packets): ~1 % single losses, one burst of 3, one run
# of 9 (>= 8: decoder restart with fade-in)
npk = -(-4 * SR // FRAME)   # FRAME 120: 1600 packets (the v0 pattern); 144: 1334, same times
loss = np.zeros(npk, int)
sc = 120 / FRAME
loss[(rng.choice(np.arange(10, 1500), 14, replace=False) * sc).astype(int)] = 1
loss[int(700 * sc):int(700 * sc) + 3] = 1
loss[int(1200 * sc):int(1200 * sc) + 9] = 1
(out / "v1_speechlike_loss.txt").write_text("".join(f"{v}\n" for v in loss))
print("signals in", out, "loss packets", loss.sum())
