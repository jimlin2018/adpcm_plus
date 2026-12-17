#!/usr/bin/env python3
"""Stage 0 round 2 (a): 'boo-boo' (wind-like) noise during sweeps near 8-10 kHz. Diagnosis only.
  diag_boo.py OUT_DIR
Inputs: 3 s sweeps 20 Hz-20 kHz, linear and log, at -6 / -20 / -40 dBFS. Codecs: WGO2 4 / 5 bit (packet interface)
and diagnostic variants (one run each): update period 96 samples, coefficient interpolation off, 2 extra bits of
coefficient headroom (core build variant), the core's existing noiseshape filters on.
Per 2 ms frame (96 samples):
  ntr        noise-to-tone ratio: (output - reference) with +-200 Hz around the instantaneous tone removed
             (heterodyne by the tone phase, 200 Hz low-pass, remodulate, subtract), over input power
  env        quantizer envelope (mean); top = fraction of samples at the outermost quantizer index
  pg         prediction gain 10 log10(sum dec^2 / sum qer^2)
  cmax       max |predictor coefficient| (real units; the Q31 limit is 2^FIR_FILT_SHIFT)
  csat       coefficient at its Q31 limit;  psat = core prediction differs from the double-precision shadow
             (fixed-point saturation of the prediction or of the FIR accumulator)
Beat test: noise power folded on the phase within the 288-sample predictor cycle (from the core's switch
positions) and within the 120-sample packet / qsync cycle, with an unrelated period (250) as control.
Reference for the noiseshape variant: input through the same pre and post filters in double (the codec-free
cascade), because those filters are not complementary.
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import numpy as np
import soundfile as sf
from scipy.signal import butter, sosfiltfilt, hilbert, lfilter

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wgcodecs as W  # noqa: E402

SR = 48000
F = 96  # 2 ms
VARIANTS = {
    "orig": (None, {}),
    "upd96": (None, {"nframes": 2}),
    "nointerp": (None, {"alpha_filt": 2147483647}),
    "hr2": ("libwgo2adpcm_hr2.so", {}),
    "noiseshape": (None, {"noiseshape_on": 4}),
}
NS_PRE = np.array([829086400, -742980736, 575416512]) / 2 ** 31   # core table values (numbers only)
NS_POST = np.array([173824096, 46576028, -60139200]) / 2 ** 31


def sweep(kind, secs, dbfs, f0=20.0, f1=20000.0):
    t = np.arange(int(secs * SR)) / SR
    if kind == "log":
        k = np.log(f1 / f0)
        ph = 2 * np.pi * f0 * secs / k * (np.exp(t / secs * k) - 1)
        f = f0 * np.exp(t / secs * k)
    else:
        ph = 2 * np.pi * (f0 * t + (f1 - f0) / (2 * secs) * t ** 2)
        f = f0 + (f1 - f0) * t / secs
    a = 10 ** (dbfs / 20)
    fade = np.minimum(1, np.minimum(t, secs - t) / 0.005)
    return a * np.sin(ph) * fade, f, ph


def ns_ref(x, shift):
    """x -> pre -> post (double), as the codec would do without quantization"""
    p = lfilter([NS_PRE[0], NS_PRE[1]], [1, NS_PRE[2]], x)
    q = lfilter([NS_POST[0], NS_POST[1]], [1, NS_POST[2]], p)
    return q * 2 ** shift


def remove_tone(e, ref):
    """remove the component of e within +-200 Hz of the instantaneous tone of ref"""
    za = hilbert(ref)
    u = za / (np.abs(za) + 1e-12)
    bb = e * np.conj(u)
    sos = butter(4, 200, "low", fs=SR, output="sos")
    bbl = sosfiltfilt(sos, bb.real) + 1j * sosfiltfilt(sos, bb.imag)
    return e - 2 * np.real(bbl * u)


def frames(v, fn=np.mean):
    n = len(v) // F
    return fn(v[:n * F].reshape(n, F), axis=1)


def fold(p, phase, period, nb=24):
    """mean of p per phase bin; returns depth in dB (max/min of bin means)"""
    b = (phase % period) * nb // period
    m = np.array([p[b == i].mean() for i in range(nb)])
    return float(10 * np.log10(m.max() / max(m.min(), 1e-30))), m


def analyse(x, f, r, ref):
    y = r["y"]
    e = y - ref
    nse = remove_tone(e, ref)
    n = len(x) // F
    px = frames(ref ** 2)
    pn = frames(nse ** 2)
    ntr = 10 * np.log10(np.maximum(pn, 1e-30) / np.maximum(px, 1e-30))
    top = (1 << r["nbits"]) - 1
    ov = frames(((r["idx"] == 0) | (r["idx"] == top)).astype(float))
    pg = 10 * np.log10(np.maximum(frames(r["dec"].astype(float) ** 2), 1e-30) / np.maximum(frames(r["qer"].astype(float) ** 2), 1e-30))
    lim = 2.0 ** r["coef_shift"]
    cm = frames(r["cmax"], np.max)
    csat = frames((r["cmax"] >= lim * (1 - 1e-6)).astype(float), np.max)
    psat = frames((np.abs(r["pred"] - r["shadow"]) > 1e-4).astype(float), np.max)
    env = frames(r["env"])
    fc = frames(f)
    kx = frames(r["k"], np.max)
    # beat folding over the whole sweep (phase since the last predictor switch / packet start)
    sw = np.where(r["boundary"])[0]
    ph288 = np.zeros(len(x), int)
    last = -1
    j = 0
    for i in range(len(x)):
        while j < len(sw) and sw[j] < i:
            last = sw[j]; j += 1
        ph288[i] = i - last - 1 if last >= 0 else i
    per = int(np.median(np.diff(sw))) if len(sw) > 2 else 288
    nse2 = nse ** 2
    out = {"fc": fc, "ntr": ntr, "env": env, "top": ov, "pg": pg, "cmax": cm, "csat": csat, "psat": psat, "kmax": kx}
    bands = {"2-6k": (2000, 6000), "8-10k": (8000, 10000), "12-16k": (12000, 16000)}
    summ = {}
    for name, (lo, hi) in bands.items():
        m = (fc >= lo) & (fc < hi) & (px > 0)
        if not m.any():
            continue
        sel = np.repeat(m, F)[:len(x)]
        sel = np.pad(sel, (0, len(x) - len(sel)))
        d288, _ = fold(nse2[sel], ph288[sel], per)
        d120, _ = fold(nse2[sel], np.arange(len(x))[sel], 120)
        d250, _ = fold(nse2[sel], np.arange(len(x))[sel], 250)
        summ[name] = {
            "ntr_mean": float(10 * np.log10(np.mean(10 ** (ntr[m] / 10)))), "ntr_p90": float(np.percentile(ntr[m], 90)),
            "ntr_std": float(np.std(ntr[m])),
            "pg_mean": float(np.mean(pg[m])), "pg_lt0": float(np.mean(pg[m] < 0)),
            "top_mean": float(np.mean(ov[m])), "cmax": float(np.max(cm[m])), "csat": float(np.mean(csat[m])),
            "psat": float(np.mean(psat[m])), "kmax": float(np.max(kx[m])), "k_gt1": float(np.mean(kx[m] > 1.0 + 1e-6)),
            "beat288_db": d288, "beat120_db": d120, "beat250_db": d250, "frames": int(m.sum())}
    # does the 8-10k rise coincide with pg<0 / overload / saturation? frame-level correlation in 6-12 kHz
    m = (fc >= 6000) & (fc < 12000)
    corr = {}
    for k, v in (("pg", pg), ("top", ov), ("cmax", cm), ("env", 10 * np.log10(env + 1e-30)), ("kmax", kx)):
        if m.sum() > 5 and np.std(v[m]) > 0:
            corr[k] = float(np.corrcoef(ntr[m], v[m])[0, 1])
    summ["corr_ntr_6_12k"] = corr
    summ["update_period"] = per
    return out, summ, nse


def main() -> int:
    out = Path(sys.argv[1])
    if out.exists():
        print(f"{out} exists, refusing to overwrite")
        return 2
    out.mkdir(parents=True)
    (out / "wav").mkdir()
    res = {}
    for kind in ("lin", "log"):
        for dbfs in (-6, -20, -40):
            x, f, ph = sweep(kind, 3.0, dbfs)
            sf.write(out / "wav" / f"in_{kind}_{-dbfs}dB.wav", x.astype(np.float32), SR, subtype="FLOAT")
            for nb in (4, 5):
                for v, (libname, par) in VARIANTS.items():
                    r = W.wgo2_trace(x, nb, libname, par)
                    r["nbits"] = nb
                    ref = ns_ref(x, par["noiseshape_on"]) if v == "noiseshape" else x
                    fr, summ, nse = analyse(x, f, r, ref)
                    key = f"{kind}/{-dbfs}dB/{nb}bit/{v}"
                    res[key] = summ
                    np.savez_compressed(out / f"frames_{kind}_{-dbfs}dB_{nb}bit_{v}.npz", **fr)
                    if v == "orig" or dbfs == -20:
                        sf.write(out / "wav" / f"out_{kind}_{-dbfs}dB_{nb}bit_{v}.wav", np.clip(r["y"], -1, 1).astype(np.float32), SR, subtype="FLOAT")
                        sf.write(out / "wav" / f"noise_{kind}_{-dbfs}dB_{nb}bit_{v}.wav", np.clip(nse, -1, 1).astype(np.float32), SR, subtype="FLOAT")
                    s = summ.get("8-10k", {})
                    print(f"{key:28s} 2-6k ntr {summ.get('2-6k', {}).get('ntr_mean', float('nan')):6.1f}  8-10k ntr {s.get('ntr_mean', float('nan')):6.1f} "
                          f"std {s.get('ntr_std', float('nan')):4.1f} pg {s.get('pg_mean', float('nan')):5.1f} pg<0 {s.get('pg_lt0', float('nan')):.2f} "
                          f"top {s.get('top_mean', float('nan')):.3f} cmax {s.get('cmax', float('nan')):.2f} csat {s.get('csat', float('nan')):.2f} "
                          f"psat {s.get('psat', float('nan')):.2f} k>1 {s.get('k_gt1', float('nan')):.2f} beat288 {s.get('beat288_db', float('nan')):.1f} "
                          f"beat120 {s.get('beat120_db', float('nan')):.1f} ctrl250 {s.get('beat250_db', float('nan')):.1f}", flush=True)
    (out / "boo.json").write_text(json.dumps(res, indent=1))
    print("done", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
