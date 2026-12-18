#!/usr/bin/env python3
"""Own ADPCM step 1: evaluation against the PASS criteria (same material, metrics, ViSQOL, loss simulation
as stage 0).
  ref_eval.py PARAMS_JSON OUT_DIR [--fast]       (--fast: no ViSQOL)
a  voice ViSQOL (audio mode, 48 kHz) >= WGO2 5 bit (stage 0 run2 scores) on the voice clips
b  sweeps 1/3/5/20 s (log; 3 s also linear) at -6/-20/-40 dBFS, stepped tones, tone bursts, whistle:
   no squeal events; 'boo-boo' check per 2 ms (NTR 8-10 kHz vs 2-6 kHz, NTR spread, beat folding at the
   update period / packet period vs an unrelated control period)
c  single lost packet (20 positions per clip, all test clips): recovery to -40 dB and to -30 dB (vs the
   lossless decode, held 10 ms) within 10 ms; 0.5 % random loss: voice ViSQOL drop <= 0.3; sweep + loss:
   no squeal. c2 (12-18 addendum): voice clips concatenated (~64 s): ViSQOL drop at 0.01 / 0.1 / 0.5 / 2 %
   random loss (about half of the lost packets in bursts of 2-4, at least one loss event) and with bursts of
   exactly 2, 3, 4 lost packets (12 bursts each); wav excerpts around losses.
  --codec ref (backward, codec_ref/ref_core.c) | fwd (forward, codec_ref/fwd_core.c); --only-c2 OUT_DIR
  may exist then and only eval_c2.json is written
d  |k| < 1 in every predictor update (encoder and decoder, all runs)
"""
from __future__ import annotations

import argparse
import json
import sys
import time
from pathlib import Path

import numpy as np
import soundfile as sf

sys.path.insert(0, str(Path(__file__).resolve().parent))
import metrics as M  # noqa: E402
import ref_codec as R  # noqa: E402
import fwd_codec as FW  # noqa: E402
from diag_boo import sweep, remove_tone  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
SR = 48000
PKT = 120
VOICE = ["voice_f_close", "voice_m_close", "voice_f_far", "voice_m_far", "sibilant", "plosive", "office_rode", "office1"]
SKIP = 960  # decoder cold start: muted for 2 updates then faded in (metrics skip the first 20 ms)


def stepped_tones():
    fs = 100 * 2 ** (np.arange(0, 22) / 3)  # 100 Hz .. ~13 kHz, third-octave steps
    seg = int(0.15 * SR)
    t = np.arange(seg) / SR
    out = []
    for f in fs:
        out.append(10 ** (-12 / 20) * np.sin(2 * np.pi * f * t))  # no fades: hard steps
    return np.concatenate(out)


def boo_check(x, y, f, period):
    nse = remove_tone(y - x, x)
    F = 96
    n = len(x) // F
    px = (x[:n * F] ** 2).reshape(n, F).mean(1)
    pn = (nse[:n * F] ** 2).reshape(n, F).mean(1)
    ntr = 10 * np.log10(np.maximum(pn, 1e-30) / np.maximum(px, 1e-30))
    fc = f[:n * F].reshape(n, F).mean(1)
    out = {}
    for name, (lo, hi) in {"2-6k": (2000, 6000), "8-10k": (8000, 10000)}.items():
        m = (fc >= lo) & (fc < hi)
        m[: SKIP // F + 1] = False
        if m.sum() < 3:
            continue
        sel = np.repeat(m, F)
        sel = np.pad(sel, (0, len(x) - len(sel)))
        idx = np.arange(len(x))[sel]
        p = nse[sel] ** 2

        def fold(per, nb=24):
            b = (idx % per) * nb // per
            mm = np.array([p[b == i].mean() for i in range(nb)])
            return float(10 * np.log10(mm.max() / max(mm.min(), 1e-30)))
        out[name] = {"ntr": float(10 * np.log10(np.mean(10 ** (ntr[m] / 10)))), "ntr_std": float(np.std(ntr[m])),
                     "beat_upd": fold(period), "beat_pkt": fold(PKT), "beat_ctrl": fold(250)}
    return out


def visqol(ref, deg, tmp: Path, tag: str) -> float:
    sys.path.insert(0, str(ROOT / "tools"))
    from visqol_scores import score
    a, b = tmp / f"{tag}_r.wav", tmp / f"{tag}_d.wav"
    sf.write(a, ref.astype(np.float32), SR, subtype="FLOAT")
    sf.write(b, np.clip(deg, -1, 1).astype(np.float32), SR, subtype="FLOAT")
    v = score(ROOT / "out/visqol/bin", a, b)
    a.unlink(); b.unlink()
    return v


def c2_tests(R, par, clips, out: Path, tmp: Path, fast: bool) -> dict:
    """ViSQOL drop vs the lossless decode of the concatenated voice clips at several loss conditions"""
    gap = np.zeros(SR // 4)
    X = np.concatenate([np.concatenate([clips[c], gap]) for c in VOICE])
    npk = -(-len(X) // PKT)
    r0 = R.run(X, par)
    y_ll = r0["y"]
    exc = out / "wav_loss"
    exc.mkdir(exist_ok=True)
    conds = {}
    for rate in (0.0001, 0.001, 0.005, 0.02):
        loss = M.loss_pattern(npk, rate, np.random.default_rng(int(rate * 1e6) + 11))
        if not loss.any():
            loss[npk // 2] = True
        conds[f"rand_{rate * 100:g}pct"] = loss
    rng = np.random.default_rng(5)
    for L in (2, 3, 4):
        loss = np.zeros(npk, bool)
        for p in np.sort(rng.choice(np.arange(20, npk - 20, 40), 12, replace=False)):
            loss[p:p + L] = True
        conds[f"burst{L}x12"] = loss
    res = {"len_s": len(X) / SR}
    v_ll = None if fast else visqol(X, y_ll, tmp, "c2_ll")
    res["visqol_lossless"] = v_ll
    for name, loss in conds.items():
        r = R.run(X, par, loss=loss)
        y = r["y"]
        d = {"lost": int(loss.sum()), "squeal": len(M.squeal(X[SKIP:], y[SKIP:]))}
        rc30 = M.recovery(y, y_ll, loss, PKT, thr_db=-30.0)
        rc40 = M.recovery(y, y_ll, loss, PKT, thr_db=-40.0)
        for tag, rc in (("rec30", rc30), ("rec40", rc40)):
            v = [q["rec_ms"] for q in rc if q["rec_ms"] is not None]
            d[tag + "_median"] = float(np.median(v)) if v else None
            d[tag + "_max"] = float(max(v)) if v else None
            d[tag + "_le10"] = float(np.mean([q["rec_ms"] is not None and q["rec_ms"] <= 10 for q in rc])) if rc else None
        if not fast:
            d["visqol"] = visqol(X, y, tmp, "c2_" + name)
            d["drop"] = v_ll - d["visqol"]
        if name in ("rand_0.5pct", "burst3x12"):
            for k, p in enumerate(np.flatnonzero(loss & ~np.roll(loss, 1))[:3]):
                a0, a1 = max(0, p * PKT - SR // 10), min(len(X), p * PKT + SR // 5)
                seg = np.stack([X[a0:a1], y_ll[a0:a1], y[a0:a1]], 1)
                sf.write(exc / f"{name}_ev{k}_in-lossless-lossy.wav", np.clip(seg, -1, 1).astype(np.float32), SR, subtype="FLOAT")
        res[name] = d
        print(f"  c2 {name:14s} {d}", flush=True)
    return res


def kmax_of(r):
    return max(r["enc"]["kmax_upd"], r["dec"]["kmax_upd"])


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("params")
    ap.add_argument("out")
    ap.add_argument("--fast", action="store_true")
    ap.add_argument("--material", default=str(ROOT / "out/stage0/material"))
    ap.add_argument("--codec", choices=["ref", "fwd"], default="ref")
    ap.add_argument("--only-c2", action="store_true")
    a = ap.parse_args()
    global R
    if a.codec == "fwd":
        R = FW
    out = Path(a.out)
    par = R.load_params(Path(a.params))
    mat = Path(a.material) / "test"
    clips = {c.stem: sf.read(c)[0] for c in sorted(mat.glob("*.wav"))}
    if a.only_c2:
        if (out / "eval_c2.json").exists():
            print("eval_c2.json exists, refusing to overwrite")
            return 2
        out.mkdir(parents=True, exist_ok=True)
        tmp = out / "tmp_c2"
        tmp.mkdir()
        res = c2_tests(R, par, clips, out, tmp, a.fast)
        tmp.rmdir()
        (out / "eval_c2.json").write_text(json.dumps(res, indent=1))
        print("done", flush=True)
        return 0
    if out.exists():
        print(f"{out} exists, refusing to overwrite")
        return 2
    out.mkdir(parents=True)
    (out / "wav").mkdir()
    tmp = out / "tmp"
    tmp.mkdir()
    (out / "params.json").write_text(json.dumps(par, indent=1))
    period = par["block"] if a.codec == "ref" else par["sf_len"]
    wg = json.loads((ROOT / "out/stage0/run2/visqol.json").read_text())
    res = {"lossless": {}, "visqol": {}, "b": {}, "c_single": {}, "c_rand": {}, "c_sweeploss": {}, "kmax": 0.0}
    kmax = 0.0
    t0 = time.time()
    # ---- lossless, all test clips
    for c, x in clips.items():
        r = R.run(x, par)
        y = r["y"]
        kmax = max(kmax, kmax_of(r))
        sf.write(out / "wav" / f"{c}.wav", np.clip(y, -1, 1).astype(np.float32), SR, subtype="FLOAT")
        res["lossless"][c] = {"segsnr": M.segsnr(x[SKIP:], y[SKIP:]), "snr": M.snr(x[SKIP:], y[SKIP:]),
                              "squeal": len(M.squeal(x[SKIP:], y[SKIP:])), "upd_fail": r["enc"]["upd_fail"],
                              "upd_n": r["enc"]["upd_n"], "gmin": r["enc"]["gmin"], "overload": r["enc"]["overload"] / len(x)}
        if not a.fast:
            v = visqol(x, y, tmp, c)
            res["visqol"][c] = {"own": v, "wgo2_5bit": wg[c]["wgo2_5bit"], "lc3plus_128k": wg[c]["lc3plus_128k_2.5ms_noltpf"],
                                "lc3plus_hr_96k": wg[c]["lc3plus_hr_96k_10ms"]}
        print(f"{time.time() - t0:5.0f}s {c:15s} segSNR {res['lossless'][c]['segsnr']:6.2f} squeal {res['lossless'][c]['squeal']} "
              + (f"ViSQOL {res['visqol'][c]['own']:.3f} (WGO2 5b {wg[c]['wgo2_5bit']:.3f})" if not a.fast else ""), flush=True)
    # ---- b: sweeps, stepped tones, tone bursts, whistle
    sigs = {}
    for dur in (1, 3, 5, 20):
        for lvl in (-6, -20, -40):
            x, f, _ = sweep("log", dur, lvl)
            sigs[f"sweep_log_{dur}s_{-lvl}dB"] = (x, f)
            if dur == 3:
                x, f, _ = sweep("lin", dur, lvl)
                sigs[f"sweep_lin_{dur}s_{-lvl}dB"] = (x, f)
    sigs["stepped_tones"] = (stepped_tones(), None)
    sigs["tone_bursts"] = (clips["tone_bursts"], None)
    sigs["whistle"] = (clips["whistle"], None)
    for name, (x, f) in sigs.items():
        r = R.run(x, par)
        y = r["y"]
        kmax = max(kmax, kmax_of(r))
        ev = M.squeal(x[SKIP:], y[SKIP:])
        d = {"squeal": len(ev), "events": [(round(e["hz"]), round(e["dur_ms"]), round(e["max_level"])) for e in ev[:5]],
             "segsnr": M.segsnr(x[SKIP:], y[SKIP:])}
        if f is not None:
            d["boo"] = boo_check(x, y, f, period)
        res["b"][name] = d
        if name in ("sweep_log_3s_6dB", "sweep_lin_3s_6dB", "stepped_tones"):
            sf.write(out / "wav" / f"{name}.wav", np.clip(y, -1, 1).astype(np.float32), SR, subtype="FLOAT")
        bo = d.get("boo", {})
        print(f"{time.time() - t0:5.0f}s b {name:22s} squeal {d['squeal']} " + " ".join(
            f"{k}: ntr {v['ntr']:.1f} std {v['ntr_std']:.1f} beat {v['beat_upd']:.1f}/{v['beat_pkt']:.1f} ctrl {v['beat_ctrl']:.1f}" for k, v in bo.items()), flush=True)
    # ---- c: single loss, all test clips, 20 positions
    for c, x in clips.items():
        npk = -(-len(x) // PKT)
        recs, recs30, sq = [], [], 0
        for p in np.linspace(npk * 0.1, npk * 0.9, 20).astype(int):
            loss = np.zeros(npk, bool); loss[p] = True
            r = R.run(x, par, loss=loss)
            kmax = max(kmax, kmax_of(r))
            rc = M.recovery(r["y"], r["y0"], loss, PKT, max_s=2.0)
            recs += [v["rec_ms"] for v in rc]
            recs30 += [v["rec_ms"] for v in M.recovery(r["y"], r["y0"], loss, PKT, thr_db=-30.0, max_s=2.0)]
            sq += len(M.squeal(x[SKIP:], r["y"][SKIP:]))
        got = [v for v in recs if v is not None]
        res["c_single"][c] = {"n": len(recs), "not_rec": int(sum(v is None for v in recs)),
                              "median": float(np.median(got)) if got else None, "p90": float(np.percentile(got, 90)) if got else None,
                              "max": float(max(got)) if got else None, "le10": float(np.mean([v is not None and v <= 10 for v in recs])),
                              "squeal": sq, "all": recs, "all30": recs30,
                              "le10_30": float(np.mean([v is not None and v <= 10 for v in recs30]))}
        s = res["c_single"][c]
        print(f"{time.time() - t0:5.0f}s c single {c:15s} median {s['median']} p90 {s['p90']} max {s['max']} <=10ms {s['le10']:.2f} squeal {sq}", flush=True)
    # ---- c: 0.5 % random loss on voice clips (ViSQOL drop)
    for c in VOICE:
        x = clips[c]
        npk = -(-len(x) // PKT)
        loss = M.loss_pattern(npk, 0.005, np.random.default_rng(7))
        r = R.run(x, par, loss=loss)
        kmax = max(kmax, kmax_of(r))
        d = {"lost": int(loss.sum()), "squeal": len(M.squeal(x[SKIP:], r["y"][SKIP:]))}
        if not a.fast:
            d["visqol_loss"] = visqol(x, r["y"], tmp, c + "_l")
            d["visqol_lossless"] = res["visqol"][c]["own"]
            d["drop"] = d["visqol_lossless"] - d["visqol_loss"]
        if c in ("voice_m_close",):
            sf.write(out / "wav" / f"{c}_loss0.5pct.wav", np.clip(r["y"], -1, 1).astype(np.float32), SR, subtype="FLOAT")
        res["c_rand"][c] = d
        print(f"{time.time() - t0:5.0f}s c rand0.5 {c:15s} {d}", flush=True)
    # ---- c: sweep + loss (squeal)
    for dur in (1, 5, 20):
        for lvl in (-6, -20, -40):
            x1, _, _ = sweep("log", dur, lvl)
            X = np.tile(x1, max(1, int(np.ceil(30 / dur))))
            npk = -(-len(X) // PKT)
            ev = 0
            for seed, rate in ((1, 0.005), (2, 0.001)):
                loss = M.loss_pattern(npk, rate, np.random.default_rng(seed * 100 + dur))
                r = R.run(X, par, loss=loss)
                kmax = max(kmax, kmax_of(r))
                ev += len(M.squeal(X[SKIP:], r["y"][SKIP:]))
            npk1 = -(-len(x1) // PKT)
            for p in np.linspace(npk1 * 0.1, npk1 * 0.9, 5).astype(int):
                loss = np.zeros(npk1, bool); loss[p] = True
                r = R.run(x1, par, loss=loss)
                kmax = max(kmax, kmax_of(r))
                ev += len(M.squeal(x1[SKIP:], r["y"][SKIP:]))
            res["c_sweeploss"][f"{dur}s_{-lvl}dB"] = ev
        print(f"{time.time() - t0:5.0f}s c sweep+loss {dur}s events {[res['c_sweeploss'][f'{dur}s_{-l}dB'] for l in (-6, -20, -40)]}", flush=True)
    res["kmax"] = kmax
    res["c2"] = c2_tests(R, par, clips, out, tmp, a.fast)
    tmp.rmdir()
    (out / "eval.json").write_text(json.dumps(res, indent=1, default=lambda o: o.item() if hasattr(o, "item") else str(o)))
    print("done", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
