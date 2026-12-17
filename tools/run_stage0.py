#!/usr/bin/env python3
"""ADPCM stage 0 offline run: baselines x material set -> metrics + wavs.
  run_stage0.py MATERIAL_DIR OUT_DIR [--clips a,b] [--quick]
OUT_DIR must not exist. Writes OUT_DIR/wav/<baseline>/<clip>.wav, OUT_DIR/loss/..., OUT_DIR/results.json.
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
import wgcodecs as W  # noqa: E402

SR = 48000
BASE = ["wgo2_4bit", "wgo2_5bit", "lc3plus_128k_2.5ms_noltpf", "lc3plus_hr_96k_10ms"]
KBPS = {"wgo2_4bit": 61 * 8 / 2.5, "wgo2_5bit": 76 * 8 / 2.5, "lc3plus_128k_2.5ms_noltpf": 128.0, "lc3plus_hr_96k_10ms": 96.0}


def run(name, x, loss=None, log=False):
    if name.startswith("wgo2"):
        return W.wgo2(x, int(name.split("_")[1][0]), loss=loss, log=log)
    r = W.lc3(x, name, loss=loss)
    if loss is not None:
        r["y0"] = W.lc3(x, name)["y"]
    return r


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("material")
    ap.add_argument("out")
    ap.add_argument("--clips", default="")
    ap.add_argument("--quick", action="store_true", help="skip packet-loss runs")
    a = ap.parse_args()
    out = Path(a.out)
    if out.exists():
        print(f"{out} exists, refusing to overwrite")
        return 2
    mat = Path(a.material) / "test"
    clips = sorted(mat.glob("*.wav"))
    if a.clips:
        keep = set(a.clips.split(","))
        clips = [c for c in clips if c.stem in keep]
    out.mkdir(parents=True)
    (out / "meta.json").write_text(json.dumps({"material": str(Path(a.material).resolve()), "clips": [c.stem for c in clips]}))
    res = {"lossless": {}, "loss": {}, "kbps": KBPS}
    t0 = time.time()
    for c in clips:
        x, sr = sf.read(c)
        assert sr == SR
        res["lossless"][c.stem] = {}
        for b in BASE:
            r = run(b, x, log=b.startswith("wgo2"))
            y = r["y"]
            d = out / "wav" / b
            d.mkdir(parents=True, exist_ok=True)
            sf.write(d / f"{c.stem}.wav", np.clip(y, -1, 1).astype(np.float32), SR, subtype="FLOAT")
            m = {"segsnr": M.segsnr(x, y), "snr": M.snr(x, y), "sibilant": M.sibilant(x, y),
                 "squeal": M.squeal(x, y), "peak_out": float(np.max(np.abs(y)))}
            if b.startswith("wgo2"):
                m["k"] = M.kstats(r["k_enc"], r["upd_enc"])
                m["enc_dec_k_equal"] = bool(np.array_equal(r["k_enc"], r["k_dec"]))
                m["overload_frac"] = float(r["overload"].sum() / len(y))
                m["upd_err"] = r["upd_err"]
            res["lossless"][c.stem][b] = m
            sq = m["squeal"]
            print(f"{time.time() - t0:6.0f}s {c.stem:16s} {b:28s} segSNR {m['segsnr']:6.2f} SNR {m['snr']:6.2f} squeal {len(sq)}"
                  + (f" kmax_upd {m['k']['upd_kmax']:.4f} interp>1 {m['k']['interp_gt_1_frac']:.4f} ov {m['overload_frac']:.4f}" if 'k' in m else ""), flush=True)
    (out / "results.json").write_text(json.dumps(res, indent=1, default=lambda o: o.item() if hasattr(o, "item") else str(o)))
    if a.quick:
        return 0
    # packet loss: all test clips concatenated (0.3 s gaps), 3 rates x 3 seeds
    xs = []
    for c in clips:
        x, _ = sf.read(c)
        xs += [x, np.zeros(int(0.3 * SR))]
    X = np.concatenate(xs)
    for b in BASE:
        res["loss"][b] = {}
        frame = W.PKT if b.startswith("wgo2") else W.LC3_CFG[b][1] * SR // 1000000
        nfr = -(-len(X) // frame)
        for rate in (0.001, 0.005, 0.01):
            recs, sq = [], 0
            for seed in (1, 2, 3):
                rng = np.random.default_rng(seed * 1000 + int(rate * 1e4))
                loss = M.loss_pattern(nfr, rate, rng)
                r = run(b, X, loss=loss)
                recs += M.recovery(r["y"], r["y0"], loss, frame)
                sq += len(M.squeal(X, r["y"]))
                if seed == 1 and rate == 0.01:
                    d = out / "loss" / b
                    d.mkdir(parents=True, exist_ok=True)
                    sf.write(d / "all_clips_loss1pct.wav", np.clip(r["y"], -1, 1).astype(np.float32), SR, subtype="FLOAT")
            rec = [v["rec_ms"] for v in recs]
            got = np.array([v for v in rec if v is not None])
            res["loss"][b][str(rate)] = {
                "events": len(rec), "not_recovered": int(sum(v is None for v in rec)),
                "rec_ms_median": float(np.median(got)) if len(got) else None,
                "rec_ms_p90": float(np.percentile(got, 90)) if len(got) else None,
                "rec_ms_max": float(np.max(got)) if len(got) else None,
                "squeal_events": sq, "detail": recs}
            s = res["loss"][b][str(rate)]
            print(f"{time.time() - t0:6.0f}s loss {b:28s} {rate:.3f} events {s['events']} notrec {s['not_recovered']} "
                  f"med {s['rec_ms_median']} p90 {s['rec_ms_p90']} max {s['rec_ms_max']} squeal {sq}", flush=True)
        (out / "results.json").write_text(json.dumps(res, indent=1, default=lambda o: o.item() if hasattr(o, "item") else str(o)))
    sf.write(out / "loss" / "all_clips_input.wav", X.astype(np.float32), SR, subtype="FLOAT")
    print("done", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
