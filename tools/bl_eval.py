#!/usr/bin/env python3
"""Third-party ADPCM baselines (Sun G.723 40k, adpcm-xq, QOA, QOA-5bit): the same tests as ref_eval.py.
  bl_eval.py CODEC OUT_DIR [--fast] [--material DIR]      (CODEC: a key of bl_codecs.CODECS; --fast: no ViSQOL)
lossless  segSNR / SNR / squeal and ViSQOL (audio mode, 48 kHz) on all test clips, WGO2 / LC3 scores from
          out/stage0/run2/visqol.json alongside
b         sweeps 1/3/5/20 s (log; 3 s also linear) at -6/-20/-40 dBFS, stepped tones, tone bursts, whistle:
          squeal events and the boo check (beat_upd = fold at the codec's block / frame length: G.723 has no
          block, 120 = packet is used; beat_pkt = fold at 120, which also covers QOA's 20-sample slice period)
c         single lost packet (20 positions per clip, all test clips): recovery to -40 dB vs the lossless decode
          (metrics.recovery); 0.5 % random loss on the voice clips (seed 7): ViSQOL drop; sweep + loss: squeal
Loss model per codec: see codec/bl_g723.c, bl_xq.c, bl_qoa.c (lost packet = zeros, state not advanced, resync at
the next block / frame header where the format has one).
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
import bl_codecs as BC  # noqa: E402
from diag_boo import sweep  # noqa: E402
from ref_eval import stepped_tones, boo_check, visqol, VOICE, SKIP, SR, PKT  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("codec", choices=sorted(BC.CODECS))
    ap.add_argument("out")
    ap.add_argument("--fast", action="store_true")
    ap.add_argument("--material", default=str(ROOT / "out/stage0/material"))
    a = ap.parse_args()
    out = Path(a.out)
    if out.exists():
        print(f"{out} exists, refusing to overwrite")
        return 2
    out.mkdir(parents=True)
    (out / "wav").mkdir()
    tmp = out / "tmp"
    tmp.mkdir()
    name = a.codec
    period = BC.CODECS[name][3]
    run = lambda x, loss=None: BC.run(name, x, loss)  # noqa: E731
    mat = Path(a.material) / "test"
    clips = {c.stem: sf.read(c)[0] for c in sorted(mat.glob("*.wav"))}
    wg = json.loads((ROOT / "out/stage0/run2/visqol.json").read_text())
    res = {"codec": name, "note": BC.CODECS[name][4], "bytes_per_pkt": BC.packet_bytes(name), "period": period,
           "lossless": {}, "visqol": {}, "b": {}, "c_single": {}, "c_rand": {}, "c_sweeploss": {}}
    if name.startswith("qoa"):
        res["selftest_mismatch"] = BC.selftest(name, clips["voice_m_close"])
    t0 = time.time()
    # ---- lossless, all test clips
    for c, x in clips.items():
        y = run(x)["y"]
        sf.write(out / "wav" / f"{c}.wav", np.clip(y, -1, 1).astype(np.float32), SR, subtype="FLOAT")
        res["lossless"][c] = {"segsnr": M.segsnr(x[SKIP:], y[SKIP:]), "snr": M.snr(x[SKIP:], y[SKIP:]),
                              "squeal": len(M.squeal(x[SKIP:], y[SKIP:]))}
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
    for sname, (x, f) in sigs.items():
        y = run(x)["y"]
        ev = M.squeal(x[SKIP:], y[SKIP:])
        d = {"squeal": len(ev), "events": [(round(e["hz"]), round(e["dur_ms"]), round(e["max_level"])) for e in ev[:5]],
             "segsnr": M.segsnr(x[SKIP:], y[SKIP:])}
        if f is not None:
            d["boo"] = boo_check(x, y, f, period)
        res["b"][sname] = d
        if sname in ("sweep_log_3s_6dB", "sweep_lin_3s_6dB", "stepped_tones"):
            sf.write(out / "wav" / f"{sname}.wav", np.clip(y, -1, 1).astype(np.float32), SR, subtype="FLOAT")
        bo = d.get("boo", {})
        print(f"{time.time() - t0:5.0f}s b {sname:22s} squeal {d['squeal']} " + " ".join(
            f"{k}: ntr {v['ntr']:.1f} std {v['ntr_std']:.1f} beat {v['beat_upd']:.1f}/{v['beat_pkt']:.1f} ctrl {v['beat_ctrl']:.1f}" for k, v in bo.items()), flush=True)
    # ---- c: single loss, all test clips, 20 positions
    for c, x in clips.items():
        npk = -(-len(x) // PKT)
        recs, sq = [], 0
        for p in np.linspace(npk * 0.1, npk * 0.9, 20).astype(int):
            loss = np.zeros(npk, bool); loss[p] = True
            r = run(x, loss)
            rc = M.recovery(r["y"], r["y0"], loss, PKT, max_s=2.0)
            recs += [v["rec_ms"] for v in rc]
            sq += len(M.squeal(x[SKIP:], r["y"][SKIP:]))
        got = [v for v in recs if v is not None]
        res["c_single"][c] = {"n": len(recs), "not_rec": int(sum(v is None for v in recs)),
                              "median": float(np.median(got)) if got else None, "p90": float(np.percentile(got, 90)) if got else None,
                              "max": float(max(got)) if got else None, "le10": float(np.mean([v is not None and v <= 10 for v in recs])),
                              "squeal": sq, "all": recs}
        s = res["c_single"][c]
        print(f"{time.time() - t0:5.0f}s c single {c:15s} median {s['median']} p90 {s['p90']} max {s['max']} <=10ms {s['le10']:.2f} squeal {sq}", flush=True)
    # ---- c: 0.5 % random loss on voice clips (ViSQOL drop)
    for c in VOICE:
        x = clips[c]
        npk = -(-len(x) // PKT)
        loss = M.loss_pattern(npk, 0.005, np.random.default_rng(7))
        r = run(x, loss)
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
                r = run(X, loss)
                ev += len(M.squeal(X[SKIP:], r["y"][SKIP:]))
            npk1 = -(-len(x1) // PKT)
            for p in np.linspace(npk1 * 0.1, npk1 * 0.9, 5).astype(int):
                loss = np.zeros(npk1, bool); loss[p] = True
                r = run(x1, loss)
                ev += len(M.squeal(x1[SKIP:], r["y"][SKIP:]))
            res["c_sweeploss"][f"{dur}s_{-lvl}dB"] = ev
        print(f"{time.time() - t0:5.0f}s c sweep+loss {dur}s events {[res['c_sweeploss'][f'{dur}s_{-l}dB'] for l in (-6, -20, -40)]}", flush=True)
    tmp.rmdir()
    (out / "eval.json").write_text(json.dumps(res, indent=1, default=lambda o: o.item() if hasattr(o, "item") else str(o)))
    print("done", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
