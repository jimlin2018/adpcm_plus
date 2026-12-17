#!/usr/bin/env python3
"""ADPCM stage 0 squeal hypotheses (offline, WGO2 core).
  stage0_extra.py MATERIAL_DIR OUT_DIR
A  decoder predictor update late by > 288 samples (the WGO2 main loop runs updates asynchronously):
   start_sidechain reaches 2, every later update returns -1 and the decoder predictor freezes while the
   encoder keeps adapting -> encoder / decoder predictor mismatch.
B  one lost packet at 20 positions per clip: peak error after the loss and squeal events.
Writes OUT_DIR/extra.json and wavs of A (decoder output) for listening.
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import numpy as np
import soundfile as sf

sys.path.insert(0, str(Path(__file__).resolve().parent))
import metrics as M  # noqa: E402
import wgcodecs as W  # noqa: E402

SR = 48000
CLIPS = ["voice_f_close", "voice_m_close", "sibilant", "whistle", "tone_bursts", "music_band", "near_fullscale", "office1"]


def main() -> int:
    mat, out = Path(sys.argv[1]) / "test", Path(sys.argv[2])
    if out.exists():
        print(f"{out} exists, refusing to overwrite")
        return 2
    out.mkdir(parents=True)
    res = {"A_late_update": {}, "B_single_loss": {}}
    for c in CLIPS:
        x, _ = sf.read(mat / f"{c}.wav")
        for nb in (4, 5):
            r = W.wgo2(x, nb, log=True, upd_delay_dec=300)
            y = r["y"]
            sq = M.squeal(x, y)
            res["A_late_update"][f"{c}/{nb}bit"] = {
                "snr": M.snr(x, y), "segsnr": M.segsnr(x, y), "peak_out": float(np.max(np.abs(y))),
                "squeal": len(sq), "squeal_detail": [(round(e["hz"]), round(e["dur_ms"]), round(e["max_excess"]), round(e["max_level"])) for e in sq[:5]],
                "dec_upd_err": r["upd_err"][1]}
            d = out / f"A_late_update_{nb}bit"
            d.mkdir(exist_ok=True)
            sf.write(d / f"{c}.wav", np.clip(y, -1, 1).astype(np.float32), SR, subtype="FLOAT")
            a = res["A_late_update"][f"{c}/{nb}bit"]
            print(f"A {c:15s} {nb}bit SNR {a['snr']:7.2f} peak {a['peak_out']:.3f} squeal {a['squeal']} {a['squeal_detail'][:2]}", flush=True)
            npk = -(-len(x) // W.PKT)
            pos = np.linspace(npk * 0.05, npk * 0.9, 20).astype(int)
            peaks, sqn, rec = [], 0, []
            for p in pos:
                loss = np.zeros(npk, bool)
                loss[p] = True
                rr = W.wgo2(x, nb, loss=loss)
                e = rr["y"] - rr["y0"]
                peaks.append(float(np.max(np.abs(e[(p + 1) * W.PKT:]))) if (p + 1) * W.PKT < len(e) else 0.0)
                sqn += len(M.squeal(x, rr["y"]))
                rec += [v["rec_ms"] for v in M.recovery(rr["y"], rr["y0"], loss, W.PKT, max_s=5.0)]
            got = [v for v in rec if v is not None]
            res["B_single_loss"][f"{c}/{nb}bit"] = {
                "peak_err_after_max": max(peaks), "peak_err_after_median": float(np.median(peaks)),
                "squeal_events": sqn, "not_recovered_5s": int(sum(v is None for v in rec)),
                "rec_ms_median": float(np.median(got)) if got else None, "rec_ms_max": float(max(got)) if got else None,
                "input_peak": float(np.max(np.abs(x)))}
            b = res["B_single_loss"][f"{c}/{nb}bit"]
            print(f"B {c:15s} {nb}bit peak_err max {b['peak_err_after_max']:.3f} (input peak {b['input_peak']:.3f}) "
                  f"squeal {sqn} notrec {b['not_recovered_5s']} rec med {b['rec_ms_median']} max {b['rec_ms_max']}", flush=True)
    (out / "extra.json").write_text(json.dumps(res, indent=1, default=lambda o: o.item() if hasattr(o, "item") else str(o)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
