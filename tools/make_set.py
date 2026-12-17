#!/usr/bin/env python3
"""ADPCM stage 0 material set (48 kHz mono float wav), split test / train.

Sources (Jim's data rule: RODE own, PD/CC0, generated, VCTK; no DEMAND):
  VCTK 0.92 (mic1, 48 kHz)           voices close / far (far = generated RIR), sibilant / plosive-rich sentences
  generated                         hum, whistle, long vowels, quiet room, music band, sine sweep, near full scale, tone bursts
  MUSAN music, PD-marked only       classical (MUSAN is 16 kHz: band-limited to 8 kHz, noted)
  RODE own                          OFFICE.wav (office speech), office1.mp3 (office1, eval only)
Missing (need Jim): PodMic voices (male / female, near / far), laughter, squeal clips.
  make_set.py OUT_DIR [DATA_DIR]   (refuses an existing OUT_DIR; DATA_DIR default data/, layout in README)
DATA_DIR layout:
  vctk/wav48_silence_trimmed/<spk>/*.flac, vctk/txt/<spk>/*.txt     VCTK 0.92
  music_pd/test.wav, music_pd/train.wav                            MUSAN PD music (README names the files)
  rode/OFFICE.wav, rode/office1.mp3                                RODE own recordings
"""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

import numpy as np
import soundfile as sf
from scipy.signal import fftconvolve, resample_poly, butter, sosfilt

ROOT = Path(__file__).resolve().parents[1]
SR = 48000
DATA = ROOT / "data"
VCTK = DATA / "vctk"
SPK = {"test": {"f": ["p225", "p228"], "m": ["p226", "p232"]},
       "train": {"f": ["p229", "p233"], "m": ["p227", "p246"]}}


def nrm_rms(x, dbfs):
    return x * 10 ** (dbfs / 20) / (np.sqrt(np.mean(x ** 2)) + 1e-12)


def nrm_peak(x, dbfs):
    return x * 10 ** (dbfs / 20) / (np.max(np.abs(x)) + 1e-12)


def vctk_utts(spk):
    d = VCTK / "wav48_silence_trimmed" / spk
    out = []
    for f in sorted(d.glob(f"{spk}_*_mic1.flac")):
        uid = f.name.split("_")[1]
        t = VCTK / "txt" / spk / f"{spk}_{uid}.txt"
        if t.exists():
            out.append((f, t.read_text().strip()))
    return out


def concat(files, secs, gap=0.15):
    parts, n = [], 0
    for f in files:
        x, sr = sf.read(f)
        assert sr == SR
        parts += [x, np.zeros(int(gap * SR))]
        n += len(x) + int(gap * SR)
        if n >= secs * SR:
            break
    return np.concatenate(parts)[:int(secs * SR)]


def score(txt, pat):
    return len(re.findall(pat, txt.lower()))


def rir(rng, rt60=0.5, drr_db=-3.0):
    n = int(rt60 * SR)
    t = np.arange(n) / SR
    tail = rng.standard_normal(n) * np.exp(-6.9 * t / rt60)
    tail[:int(0.003 * SR)] = 0
    tail = sosfilt(butter(1, 6000, "low", fs=SR, output="sos"), tail)
    h = np.zeros(n); h[0] = 1.0
    tail *= np.sqrt(10 ** (-drr_db / 10) / np.sum(tail ** 2))
    return h + tail


def glottal(f0, n):
    ph = np.cumsum(f0) / SR
    saw = 2 * (ph % 1.0) - 1
    return sosfilt(butter(1, 200, "high", fs=SR, output="sos"), -saw)


def formants(src, fs_bw):
    from scipy.signal import iirpeak, lfilter
    y = np.zeros_like(src)
    for fc, bw, g in fs_bw:
        b, a = iirpeak(fc, fc / bw, fs=SR)
        y += g * lfilter(b, a, src)
    return y


def vowel(rng, secs, f0=None, kind="a"):
    n = int(secs * SR)
    f0 = f0 or rng.uniform(100, 220)
    tr = f0 * (1 + 0.01 * np.sin(2 * np.pi * 5 * np.arange(n) / SR) + 0.03 * np.linspace(-1, 1, n))
    F = {"a": [(800, 80, 1.0), (1200, 90, 0.7), (2500, 120, 0.3), (3500, 150, 0.15)],
         "i": [(280, 60, 1.0), (2250, 100, 0.5), (2900, 120, 0.4), (3500, 150, 0.2)],
         "u": [(320, 60, 1.0), (800, 80, 0.4), (2400, 120, 0.1), (3300, 150, 0.05)]}[kind]
    y = formants(glottal(tr, n), F) + 0.003 * rng.standard_normal(n)
    env = np.minimum(1, np.minimum(np.arange(n), n - np.arange(n)) / (0.05 * SR))
    return y * env


def hum(rng, secs):
    n = int(secs * SR)
    notes = rng.choice([110, 123.5, 130.8, 146.8, 164.8, 174.6, 196, 220], 6)
    f0 = np.repeat(notes, -(-n // 6))[:n]
    f0 = np.convolve(f0, np.ones(2400) / 2400, "same")
    y = formants(glottal(f0, n), [(250, 50, 1.0), (2200, 150, 0.08), (3000, 200, 0.04)])  # nasal 'mm'
    return y


def whistle(rng, secs):
    n = int(secs * SR)
    notes = rng.uniform(1000, 2800, 8)
    f = np.convolve(np.repeat(notes, -(-n // 8))[:n], np.ones(1200) / 1200, "same")
    f *= 1 + 0.006 * np.sin(2 * np.pi * 5.5 * np.arange(n) / SR)
    y = np.sin(2 * np.pi * np.cumsum(f) / SR) + 0.02 * sosfilt(butter(2, [800, 6000], "band", fs=SR, output="sos"), rng.standard_normal(n))
    gate = (np.arange(n) % int(0.75 * SR)) < int(0.6 * SR)
    g = np.convolve(gate.astype(float), np.ones(480) / 480, "same")
    return y * g


def pink(rng, n):
    w = np.fft.rfft(rng.standard_normal(n))
    f = np.fft.rfftfreq(n, 1 / SR)
    w[1:] /= np.sqrt(f[1:]); w[0] = 0
    return np.fft.irfft(w, n)


def sweep(secs, f0=20.0, f1=20000.0):
    t = np.arange(int(secs * SR)) / SR
    k = np.log(f1 / f0)
    return np.sin(2 * np.pi * f0 * secs / k * (np.exp(t / secs * k) - 1))


def tone_bursts(secs):
    n = int(secs * SR); t = np.arange(n) / SR
    y = np.zeros(n)
    for i, f in enumerate([300, 1000, 3000, 7000, 12000]):
        a, b = int((i * 1.2) * SR), int((i * 1.2 + 0.6) * SR)
        if b <= n:
            w = np.hanning(int(0.01 * SR))
            e = np.ones(b - a); e[:len(w) // 2] = w[:len(w) // 2]; e[-len(w) // 2:] = w[len(w) // 2:]
            y[a:b] = np.sin(2 * np.pi * f * t[a:b]) * e
    return y


MUSAN_PD = {"test": "MUSAN music/fma/music-fma-0118.wav", "train": "MUSAN music/fma/music-fma-0120.wav"}


def music_pd(split, secs, rng):
    src = DATA / "music_pd" / f"{split}.wav"
    x, sr = sf.read(src)
    if x.ndim > 1:
        x = x[:, 0]
    x = resample_poly(x, SR // sr, 1) if sr != SR else x
    a = int(min(30 * SR, max(0, len(x) - secs * SR)))
    return x[a:a + int(secs * SR)], MUSAN_PD[split]


def main() -> int:
    global DATA, VCTK
    out = Path(sys.argv[1])
    if len(sys.argv) > 2:
        DATA = Path(sys.argv[2]); VCTK = DATA / "vctk"
    if out.exists():
        print(f"{out} exists, refusing to overwrite")
        return 2
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from gen_music import band  # generated music (drums + chords + room)
    man = []
    for split, seed in (("test", 101), ("train", 202)):
        rng = np.random.default_rng(seed)
        d = out / split
        d.mkdir(parents=True)

        def put(name, x, src, lic, note=""):
            x = np.asarray(x, np.float64)
            pk = np.max(np.abs(x))
            if pk >= 1.0:
                x = x / pk * 0.999
            sf.write(d / f"{name}.wav", x.astype(np.float32), SR, subtype="FLOAT")
            man.append({"split": split, "name": name, "secs": round(len(x) / SR, 2), "source": src, "licence": lic, "note": note})

        sp = SPK[split]
        utt = {s: vctk_utts(s) for g in sp.values() for s in g}
        for g, gl in (("f", "female"), ("m", "male")):
            s_close, s_far = sp[g]
            x = concat([f for f, _ in utt[s_close][:12]], 8)
            put(f"voice_{g}_close", nrm_rms(x, -24), f"VCTK {s_close} mic1", "VCTK CC BY 4.0", gl)
            x = concat([f for f, _ in utt[s_far][:12]], 8)
            put(f"voice_{g}_far", nrm_rms(fftconvolve(x, rir(rng))[:len(x)], -30), f"VCTK {s_far} mic1 * generated RIR (RT60 0.5 s)", "VCTK CC BY 4.0 + generated", gl)
        allu = [u for s in sp["f"] + sp["m"] for u in utt[s]]
        dens = lambda u, pat: score(u[1], pat) / max(8, len(u[1].split()))  # per word, short lines ranked fairly
        allu = [u for u in allu if len(u[1].split()) >= 4]
        sib = sorted(allu, key=lambda u: -dens(u, r"s|sh|z|ch|tion|ce"))[:8]
        put("sibilant", nrm_rms(concat([f for f, _ in sib], 10), -24), "VCTK sibilant-rich sentences", "VCTK CC BY 4.0", "; ".join(t for _, t in sib[:3]))
        used = {f for f, _ in sib}
        plo = sorted([u for u in allu if u[0] not in used], key=lambda u: -dens(u, r"\b[pbtkdg]"))[:8]
        put("plosive", nrm_rms(concat([f for f, _ in plo], 10), -24), "VCTK plosive-rich sentences", "VCTK CC BY 4.0", "; ".join(t for _, t in plo[:3]))
        put("hum", nrm_rms(hum(rng, 6), -24), "generated (glottal source, nasal formants)", "generated")
        put("whistle", nrm_rms(whistle(rng, 6), -20), "generated (sine 1-2.8 kHz, vibrato, breath)", "generated")
        put("long_vowel", nrm_rms(np.concatenate([vowel(rng, 2.5, kind=k) for k in "aiu"]), -22), "generated (formant vowels a/i/u 2.5 s each)", "generated")
        put("quiet_room", nrm_rms(sosfilt(butter(2, 30, "high", fs=SR, output="sos"), pink(rng, 6 * SR)), -70), "generated pink noise -70 dBFS RMS", "generated")
        put("music_band", nrm_rms(band(rng, 8 * SR), -20), "generated band (tools/gen_music.band)", "generated")
        x, src = music_pd(split, 8, rng)
        put("music_pd", nrm_rms(x, -22), src, "MUSAN PD", "16 kHz source: no content above 8 kHz")
        put("sweep", 10 ** (-6 / 20) * sweep(8), "generated log sweep 20 Hz-20 kHz -6 dBFS", "generated")
        x = np.concatenate([10 ** (-0.3 / 20) * sweep(4), nrm_peak(concat([f for f, _ in utt[sp["m"][0]][20:26]], 4), -0.1),
                            10 ** (-0.1 / 20) * np.sin(2 * np.pi * 1000 * np.arange(SR) / SR)])
        put("near_fullscale", x, "generated sweep -0.3 dBFS + VCTK speech peak -0.1 dBFS + 1 kHz -0.1 dBFS", "generated + VCTK")
        put("tone_bursts", 10 ** (-12 / 20) * tone_bursts(6), "generated 300/1k/3k/7k/12k Hz bursts -12 dBFS", "generated")
        if split == "test":
            x, sr = sf.read(DATA / "rode/office1.mp3", frames=20 * SR)  # full read of this mp3 fails in libsndfile
            put("office1", x[:20 * SR, 0], "RODE office1.mp3 ch0 0-20 s (mp3-coded)", "RODE own (eval only)")
            x, sr = sf.read(DATA / "rode/OFFICE.wav")
            put("office_rode", x[:15 * SR], "RODE OFFICE.wav 0-15 s", "RODE own")
        else:
            x, sr = sf.read(DATA / "rode/OFFICE.wav")
            put("office_rode", x[30 * SR:45 * SR], "RODE OFFICE.wav 30-45 s", "RODE own")
    (out / "manifest.json").write_text(json.dumps(man, indent=1, ensure_ascii=False))
    print(f"wrote {len(man)} clips to {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
