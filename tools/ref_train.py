#!/usr/bin/env python3
"""Train the own-ADPCM quantizer (Lloyd-Max, 16 magnitudes, no zero level) and the envelope adaptation
(log2 change per magnitude: alpha * (m/15 - theta), top level +1) on the TRAIN split only.
  ref_train.py MATERIAL_DIR OUT_JSON [base_params.json] [--rounds 3]
Objective: mean segSNR over the training clips (noise feedback off while training).
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

import numpy as np
import soundfile as sf

sys.path.insert(0, str(Path(__file__).resolve().parent))
import metrics as M  # noqa: E402
import ref_codec as R  # noqa: E402

SKIP = 960  # decoder cold start (mute 2 updates + fade in)


def score(xs, par):
    v = []
    for x in xs:
        y = R.run(x, par)["y"]
        s = M.segsnr(x[SKIP:], y[SKIP:])
        if np.isfinite(s):
            v.append(s)
    return float(np.mean(v))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("material")
    ap.add_argument("out")
    ap.add_argument("base", nargs="?")
    ap.add_argument("--rounds", type=int, default=3)
    a = ap.parse_args()
    if Path(a.out).exists():
        print(f"{a.out} exists, refusing to overwrite")
        return 2
    xs = [sf.read(f)[0] for f in sorted((Path(a.material) / "train").glob("*.wav"))]
    par = R.load_params(Path(a.base)) if a.base else R.default_params()
    par["nf_on"] = 0
    log = []
    best = (score(xs, par), None)
    print(f"start segSNR {best[0]:.2f}", flush=True)
    for rnd in range(a.rounds):
        u = R.collect_u(xs, par)
        lev, thr = R.lloyd_max(u, np.array(par["lev"]))
        par["lev"], par["thr"] = lev.tolist(), thr.tolist()
        s_lm = score(xs, par)
        cand = []
        for al in (0.6, 0.9, 1.2, 1.6, 2.0, 2.6):
            for th in (0.05, 0.15, 0.25, 0.35, 0.45):
                p2 = dict(par, jay=R.jayant(al, th).tolist())
                cand.append((score(xs, p2), al, th))
        cand.sort(reverse=True)
        sc, al, th = cand[0]
        par["jay"] = R.jayant(al, th).tolist()
        par["jayant_alpha"], par["jayant_theta"] = al, th
        log.append({"round": rnd, "lloyd_segsnr": s_lm, "best": sc, "alpha": al, "theta": th, "lev": lev.tolist()})
        print(f"round {rnd}: after Lloyd-Max {s_lm:.2f}, jayant alpha {al} theta {th} -> {sc:.2f}; top3 {cand[:3]}", flush=True)
    par["train_log"] = log
    Path(a.out).parent.mkdir(parents=True, exist_ok=True)
    Path(a.out).write_text(json.dumps(par, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
