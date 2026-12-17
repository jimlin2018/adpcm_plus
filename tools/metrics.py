#!/usr/bin/env python3
"""ADPCM stage 0 metrics (48 kHz mono float, x = input, y = decoded, sample-aligned).

segsnr        segmental SNR, 20 ms frames, per-frame clamp [-10, 35] dB, frames with input >= -50 dBFS RMS
sibilant      noise (y - x) to signal ratio per HF band over sibilant frames
squeal        narrowband output components > 10 dB above the input lasting > 20 ms
recovery      after packet-loss events: time until the error vs the lossless decode stays below -40 dB
kstats        max |k| statistics from the codec's step-down logs
ViSQOL is not installed here (see docs/adpcm_stage0.md); segSNR / ViSQOL are for parameter screening only.
"""
from __future__ import annotations

import numpy as np
from scipy.signal import stft

SR = 48000


def db(p):
    return 10 * np.log10(np.maximum(p, 1e-30))


def segsnr(x, y, frame=960, floor_db=-50.0):
    n = (len(x) // frame) * frame
    X = x[:n].reshape(-1, frame)
    E = (y[:n] - x[:n]).reshape(-1, frame)
    px, pe = (X ** 2).mean(1), (E ** 2).mean(1)
    act = db(px) >= floor_db
    if not act.any():
        return float("nan")
    return float(np.clip(db(px[act]) - db(pe[act]), -10, 35).mean())


def snr(x, y):
    return float(db(np.sum(x ** 2)) - db(np.sum((y - x) ** 2)))


SIB_BANDS = ((4000, 8000), (8000, 12000), (12000, 16000), (16000, 20000))


def sibilant_frames(x, frame=480):
    """10 ms hops, 20 ms hann frames: > 50 % of the energy above 4 kHz and frame RMS >= -50 dBFS"""
    f, _, Z = stft(x, SR, "hann", frame * 2, frame, boundary=None, padded=False)
    P = np.abs(Z) ** 2
    tot = P.sum(0) + 1e-30
    hf = P[f >= 4000].sum(0)
    nfr = P.shape[1]
    rms = np.array([np.mean(x[j * frame:j * frame + 2 * frame] ** 2) for j in range(nfr)])
    return (hf / tot > 0.5) & (db(rms) > -50), f, P


def sibilant(x, y):
    m, f, P = sibilant_frames(x)
    if m.sum() < 3:
        return None
    _, _, Ze = stft(y - x, SR, "hann", 960, 480, boundary=None, padded=False)
    Pe = np.abs(Ze) ** 2
    k = min(P.shape[1], Pe.shape[1])
    m = m[:k]
    out = {"frames": int(m.sum())}
    for lo, hi in SIB_BANDS:
        b = (f >= lo) & (f < hi)
        out[f"{lo // 1000}-{hi // 1000}k"] = float(db(Pe[b][:, :k][:, m].sum()) - db(P[b][:, :k][:, m].sum()))
    return out


def squeal(x, y, nfft=512, hop=120, excess_db=10.0, peak_db=10.0, floor_db=-70.0, min_ms=20.0):
    """A bin is flagged when output exceeds input by > excess_db, the output bin is a narrowband peak
    (> peak_db above the median of +-32 neighbouring bins) and above floor_db (dBFS, per-bin sine level).
    An event is a run of flagged frames (bin tracked +-2) lasting > min_ms."""
    f, t, X = stft(x, SR, "hann", nfft, nfft - hop, boundary=None, padded=False)
    _, _, Y = stft(y, SR, "hann", nfft, nfft - hop, boundary=None, padded=False)
    PX = db((2 * np.abs(X)) ** 2 + 1e-20)  # scipy stft divides by sum(win): 2|Z| = sine amplitude
    PY = db((2 * np.abs(Y)) ** 2 + 1e-20)
    # local median of the output spectrum
    from scipy.ndimage import maximum_filter1d
    PXs = maximum_filter1d(PX, 5, axis=0)  # input max over +-2 bins (allow small pitch offsets)
    cand = (PY - PXs > excess_db) & (PY > floor_db)
    flag = np.zeros_like(cand)
    ii, jj = np.nonzero(cand)
    if len(ii):  # local median of the output spectrum (+-16 bins, edge-replicated) only where needed
        pad = np.pad(PY, ((16, 16), (0, 0)), mode="edge")
        win = np.stack([pad[ii + d, jj] for d in range(33)], axis=0)
        flag[ii, jj] = PY[ii, jj] - np.median(win, axis=0) > peak_db
    flag[:3] = False  # ignore DC region
    # events: per frame keep the strongest flagged bin, chain frames where the bin moves <= 2
    events = []
    cur = None
    def dur(e):  # flagged span minus about half a window (a burst of length D flags about (D + W/2) / hop frames)
        return (e["end"] - e["start"] + 1) * hop / SR * 1000 - nfft / SR * 1000 / 2
    for j in range(flag.shape[1]):
        bins = np.where(flag[:, j])[0]
        if len(bins):
            b = bins[np.argmax(PY[bins, j] - PXs[bins, j])]
            ex = float(PY[b, j] - PXs[b, j])
            if cur is not None and abs(b - cur["bin"]) <= 2 and cur["end"] == j - 1:
                cur["end"] = j; cur["bin"] = b; cur["max_excess"] = max(cur["max_excess"], ex)
                cur["max_level"] = max(cur["max_level"], float(PY[b, j]))
                continue
            if cur is not None and dur(cur) > min_ms:
                events.append(cur)
            cur = {"start": j, "end": j, "bin": b, "max_excess": ex, "max_level": float(PY[b, j])}
    if cur is not None and dur(cur) > min_ms:
        events.append(cur)
    for e in events:
        e["t0"] = float(t[e["start"]] - nfft / 2 / SR)
        e["dur_ms"] = float(dur(e))
        e["hz"] = float(f[e["bin"]])
    return events


def recovery(y, y0, loss, pkt, thr_db=-40.0, hold_ms=10.0, win=120, max_s=2.0):
    """For each loss event (run of lost packets): from the end of the run, the time until the error
    power (y - y0) over 2.5 ms windows stays below thr_db relative to the lossless signal power
    (y0 over a 20 ms window, floor -60 dBFS) for hold_ms. Censored at the next loss or max_s."""
    loss = np.asarray(loss, bool)
    runs = []
    p = 0
    while p < len(loss):
        if loss[p]:
            q = p
            while q < len(loss) and loss[q]:
                q += 1
            runs.append((p, q))
            p = q
        else:
            p += 1
    e = (y - y0) ** 2
    ref = np.convolve(y0 ** 2, np.ones(960) / 960, "same")
    ref = np.maximum(ref, 10 ** (-60 / 10))
    hold = int(hold_ms / 1000 * SR / win)
    res = []
    for i, (a, b) in enumerate(runs):
        s0 = b * pkt
        lim = min(runs[i + 1][0] * pkt if i + 1 < len(runs) else len(y), s0 + int(max_s * SR))
        nwin = (lim - s0) // win
        if nwin <= 0:
            continue
        E = e[s0:s0 + nwin * win].reshape(nwin, win).mean(1)
        R = ref[s0:s0 + nwin * win].reshape(nwin, win).mean(1)
        ok = db(E) - db(R) < thr_db
        t = None
        for w in range(nwin - hold + 1):
            if ok[w:w + hold].all():
                t = w * win / SR * 1000
                break
        res.append({"len": b - a, "rec_ms": t, "avail_ms": nwin * win / SR * 1000})
    return res


def loss_pattern(npk, rate, rng, burst=(2, 4), burst_share=0.5):
    """Random packet loss at `rate`; about burst_share of the lost packets come as bursts of 2-4."""
    loss = np.zeros(npk, bool)
    target = int(round(rate * npk))
    nb = int(round(target * burst_share / np.mean(burst)))
    for _ in range(nb):
        L = int(rng.integers(burst[0], burst[1] + 1))
        p = int(rng.integers(0, max(1, npk - L)))
        loss[p:p + L] = True
    while loss.sum() < target:
        loss[int(rng.integers(0, npk))] = True
    return loss


def kstats(k_enc, upd):
    """k_enc: per-sample max|k| of the interpolated predictor (1.0 also for the reset predictor 1 - z^-1)."""
    return {
        "upd_n": int(len(upd)),
        "upd_kmax": float(np.max(upd)) if len(upd) else float("nan"),
        "upd_ge_0.99": float(np.mean(upd >= 0.99)) if len(upd) else float("nan"),
        "upd_ge_1": int(np.sum(upd >= 1.0)),
        "interp_ge_1_frac": float(np.mean(k_enc >= 1.0)),
        "interp_gt_1_frac": float(np.mean(k_enc > 1.0 + 1e-6)),
        "interp_kmax": float(np.max(k_enc)),
    }
