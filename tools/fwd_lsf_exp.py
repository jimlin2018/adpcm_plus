#!/usr/bin/env python3
"""Forward ADPCM: LSF inter-frame prediction under loss (Jim 12-18 item 2) and parameter-file variants.
  fwd_lsf_exp.py BASE_JSON OUT_PREFIX         writes OUT_PREFIX_{ma,ar05,ar07}.json (LSF tables retrained on
                                              the train split for each predictor) and prints, per variant
                                              and intra period N in {0, 4, 8}: train LSF MSE, LSF error in the
                                              first packet after a loss, single-loss recovery, segSNR
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import numpy as np
import soundfile as sf

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fwd_codec as F  # noqa: E402
import metrics as M  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MAT = ROOT / "out/stage0/material"
CLIPS = ["voice_f_close", "voice_m_close", "voice_f_far", "music_pd", "office_rode", "long_vowel"]
HZ = 48000 / (2 * np.pi)


def lsf_err_after_loss(x, par, positions):
    """mean |LSF_dec - LSF_enc| (Hz) in the first and second packet after a single lost packet"""
    L = F.lib()
    npk = -(-len(x) // F.PKT)
    xx = np.pad(x, (0, npk * F.PKT - len(x)))
    out = {1: [], 2: []}
    for p0 in positions:
        e, d = F.Codec(par, True), F.Codec(par, False)
        o = par["order"]
        qe, qd = np.zeros(npk * o), np.zeros(npk * o)
        L.fp_set_qlog(e.h, qe.ctypes.data, len(qe))
        L.fp_set_qlog(d.h, qd.ctypes.data, len(qd))
        for p in range(min(npk, p0 + 3)):
            b = e.enc(xx[p * F.PKT:(p + 1) * F.PKT])
            d.dec(None if p == p0 else b)
        qe, qd = qe.reshape(-1, o), qd.reshape(-1, o)
        for k in (1, 2):
            out[k].append(np.mean(np.abs(qe[p0 + k] - qd[p0 + k])) * HZ)
        L.fp_set_qlog(e.h, None, 0)
        L.fp_set_qlog(d.h, None, 0)
    return {k: float(np.mean(v)) for k, v in out.items()}


def evaluate(par, X):
    rec40, rec30, seg, le1, le2 = [], [], [], [], []
    for c, x in X.items():
        npk = -(-len(x) // F.PKT)
        seg.append(M.segsnr(x[960:], F.run(x, par)["y"][960:]))
        pos = np.linspace(npk * 0.1, npk * 0.9, 8).astype(int)
        for p in pos:
            loss = np.zeros(npk, bool)
            loss[p] = True
            r = F.run(x, par, loss=loss)
            rec40 += [q["rec_ms"] if q["rec_ms"] is not None else 9999 for q in M.recovery(r["y"], r["y0"], loss, F.PKT)]
            rec30 += [q["rec_ms"] if q["rec_ms"] is not None else 9999 for q in M.recovery(r["y"], r["y0"], loss, F.PKT, thr_db=-30)]
        le = lsf_err_after_loss(x, par, pos)
        le1.append(le[1]); le2.append(le[2])
    rec40, rec30 = np.array(rec40), np.array(rec30)
    return {"segsnr": float(np.nanmean(seg)), "rec40_med": float(np.median(rec40)), "rec40_p90": float(np.percentile(rec40, 90)),
            "rec40_le10": float(np.mean(rec40 <= 10)), "rec40_le2.5": float(np.mean(rec40 <= 2.5)),
            "rec30_med": float(np.median(rec30)), "rec30_le2.5": float(np.mean(rec30 <= 2.5)),
            "lsf_err_pkt1_hz": float(np.mean(le1)), "lsf_err_pkt2_hz": float(np.mean(le2))}


def main() -> int:
    base = F.load_params(Path(sys.argv[1]))
    prefix = sys.argv[2]
    xs = [sf.read(f)[0] for f in sorted((MAT / "train").glob("*.wav"))]
    Ls, _ = F.collect(xs, {**base, "lsf_quant": 0})
    X = {c: sf.read(MAT / "test" / f"{c}.wav")[0] for c in CLIPS}
    res = {}
    for name, mode, grid in (("ma", 0, (0.0, 0.3, 0.5, 0.7, 0.85)), ("ar05", 1, (0.5,)), ("ar07", 1, (0.7,))):
        par = dict(base)
        par.update(F.train_lsf(Ls, par, beta_grid=grid, mode=mode))
        path = Path(f"{prefix}_{name}.json")
        if path.exists():
            print(f"{path} exists, refusing to overwrite")
            return 2
        path.write_text(json.dumps(par, indent=1))
        for n in (0, 4, 8, 1):
            if n == 1 and name != "ma":
                continue
            p = dict(par, intra_n=n)
            r = evaluate(p, X)
            r.update({"beta": par["lsf_beta"], "mse": par["train_lsf_mse"], "mse_intra": par["train_lsf_mse_intra"]})
            res[f"{name}_N{n}"] = r
            print(f"{name:5s} N={n} " + " ".join(f"{k} {v:.4g}" for k, v in r.items()), flush=True)
    Path(f"{prefix}_lsfexp.json").write_text(json.dumps(res, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
