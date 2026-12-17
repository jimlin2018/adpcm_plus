#!/usr/bin/env python3
"""Stage 0 round 2 (b): squeal reproduction with sweep + loss combinations (WGO2 original 4 / 5 bit). Diagnosis only.
  diag_squeal.py OUT_DIR
Sweeps (log, 20 Hz-20 kHz) of 1 / 5 / 20 s at -6 / -20 / -40 dBFS, each with:
  rand0.1 / rand0.5   packet interface, random packet loss 0.1 / 0.5 % (about half as bursts of 2-4);
                      the sweep is repeated back to back to >= 60 s so losses land at many sweep positions
  single              packet interface, one lost packet, 10 positions over one sweep (separate runs)
  qs                  firmware-like transport: qsync every 288 samples sent separately, 5 % of qsyncs lost,
                      no audio loss (two independent loss draws = the L and R decoders)
  qs+pkt              same plus 0.5 % audio packet loss (L and R draws)
Squeal events: metrics.squeal (output > 10 dB above input, narrowband, > 20 ms). Each event is checked for
desync (error vs the lossless decode above -40 dB in any 2.5 ms window of the event) and for predictor
|k| > 1 (decoder or encoder, from 50 ms before the event to its end).
"""
from __future__ import annotations

import json
import zlib
import sys
from pathlib import Path

import numpy as np
import soundfile as sf

sys.path.insert(0, str(Path(__file__).resolve().parent))
import metrics as M  # noqa: E402
import wgcodecs as W  # noqa: E402

SR = 48000
PKT = W.PKT


def log_sweep(secs, dbfs, f0=20.0, f1=20000.0):
    t = np.arange(int(secs * SR)) / SR
    k = np.log(f1 / f0)
    x = np.sin(2 * np.pi * f0 * secs / k * (np.exp(t / secs * k) - 1))
    fade = np.minimum(1, np.minimum(t, secs - t) / 0.005)
    return 10 ** (dbfs / 20) * x * fade


def desync_mask(y, y0, win=120, thr=-40.0):
    n = len(y) // win
    e = ((y[:n * win] - y0[:n * win]) ** 2).reshape(n, win).mean(1)
    ref = np.maximum(np.convolve(y0 ** 2, np.ones(960) / 960, "same")[:n * win].reshape(n, win).mean(1), 1e-6)
    return np.repeat(10 * np.log10(e / ref + 1e-30) > thr, win)


def attribute(events, y, y0, ke, kd):
    ds = desync_mask(y, y0)
    out = []
    for e in events:
        a = max(0, int(e["t0"] * SR)); b = min(len(y), int((e["t0"] + e["dur_ms"] / 1000) * SR) + 1)
        a50 = max(0, a - int(0.05 * SR))
        d = bool(ds[a:min(b, len(ds))].any()) if a < len(ds) else False
        k_d = bool((kd[a50:b] > 1 + 1e-6).any()) if kd is not None else None
        k_e = bool((ke[a50:b] > 1 + 1e-6).any()) if ke is not None else None
        out.append({"t": round(e["t0"], 4), "hz": round(e["hz"]), "dur_ms": round(e["dur_ms"], 1),
                    "excess_db": round(e["max_excess"], 1), "level_dbfs": round(e["max_level"], 1),
                    "desync": d, "k_dec_gt1": k_d, "k_enc_gt1": k_e})
    return out


def main() -> int:
    out = Path(sys.argv[1])
    if out.exists():
        print(f"{out} exists, refusing to overwrite")
        return 2
    out.mkdir(parents=True)
    (out / "wav").mkdir()
    res = {}
    nwav = 0
    for dur in (1, 5, 20):
        for dbfs in (-6, -20, -40):
            s1 = log_sweep(dur, dbfs)
            rep = max(1, int(np.ceil(60 / dur)))
            X = np.tile(s1, rep)
            for nb in (4, 5):
                runs = []
                for rate in (0.001, 0.005):
                    rng = np.random.default_rng(int(rate * 1e4) * 100 + dur * 10 + nb)
                    npk = -(-len(X) // PKT)
                    loss = M.loss_pattern(npk, rate, rng)
                    r = W.wgo2(X, nb, loss=loss, log=True)
                    runs.append((f"rand{rate * 100:g}", X, r["y"], r["y0"], r["k_enc"], r["k_dec"], int(loss.sum())))
                npk1 = -(-len(s1) // PKT)
                for p in np.linspace(npk1 * 0.05, npk1 * 0.95, 10).astype(int):
                    loss = np.zeros(npk1, bool); loss[p] = True
                    r = W.wgo2(s1, nb, loss=loss, log=True)
                    runs.append((f"single@{p * PKT / SR:.3f}s", s1, r["y"], r["y0"], r["k_enc"], r["k_dec"], 1))
                for mode, prate in (("qs", 0.0), ("qs+pkt", 0.005)):
                    for side in ("L", "R"):
                        rng = np.random.default_rng(zlib.crc32(f"{mode}/{side}/{dur}/{dbfs}/{nb}".encode()))
                        nq = len(X) // 288 + 2
                        ql = rng.random(nq) < 0.05
                        pl = M.loss_pattern(-(-len(X) // PKT), prate, rng) if prate else None
                        r = W.wgo2_fw(X, nb, pkt_lost=pl, qs_lost=ql)
                        runs.append((f"{mode}/{side}", X, r["y"], r["y0"], r["k_enc"], r["k_dec"], int(0 if pl is None else pl.sum())))
                for name, x, y, y0, ke, kd, nl in runs:
                    ev = M.squeal(x, y)
                    att = attribute(ev, y, y0, ke, kd)
                    ev0 = M.squeal(x, y0)  # lossless reference
                    key = f"{dur}s/{-dbfs}dB/{nb}bit/{name}"
                    res[key] = {"lost_packets": nl, "events": att, "events_lossless": len(ev0),
                                "k_dec_gt1_frac": float(np.mean(kd > 1 + 1e-6)), "k_enc_gt1_frac": float(np.mean(ke > 1 + 1e-6)),
                                "secs": len(x) / SR}
                    if att:
                        print(f"{key:34s} lost {nl:3d} events {len(att)}: " + "; ".join(
                            f"{a['t']:.3f}s {a['hz']}Hz {a['dur_ms']}ms {a['level_dbfs']}dBFS ds={int(a['desync'])} kd={int(bool(a['k_dec_gt1']))} ke={int(bool(a['k_enc_gt1']))}" for a in att[:3]), flush=True)
                        if nwav < 12:
                            a = att[0]
                            c = int(a["t"] * SR)
                            seg = slice(max(0, c - SR // 2), min(len(y), c + SR))
                            sf.write(out / "wav" / f"{key.replace('/', '_').replace('@', '_')}.wav",
                                     np.clip(y[seg], -1, 1).astype(np.float32), SR, subtype="FLOAT")
                            nwav += 1
                tot = sum(len(res[f"{dur}s/{-dbfs}dB/{nb}bit/{n[0]}"]["events"]) for n in runs)
                print(f"== {dur}s {dbfs}dBFS {nb}bit: runs {len(runs)} events {tot}", flush=True)
        (out / "squeal.json").write_text(json.dumps(res, indent=1, default=lambda o: o.item() if hasattr(o, "item") else str(o)))
    (out / "squeal.json").write_text(json.dumps(res, indent=1, default=lambda o: o.item() if hasattr(o, "item") else str(o)))
    print("done", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
