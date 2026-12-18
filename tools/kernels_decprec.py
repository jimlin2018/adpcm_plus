#!/usr/bin/env python3
"""Decoder synthesis precision study: Q15 history (SMLALD) vs Q31 history, on the stage-0 test
material + synthetic tones / sweeps (kernels/test/kq_decprec does the coding).

  kernels_decprec.py [--material out/stage0/material/test] [--out build/kdec] [--defs "-DKQD_TRUNC0"]

Builds build/kdec/kq_decprec (C path), converts every clip to Q31 (+1 s digital silence), runs
orders 12 and 16, runs the stage-0 squeal detector (tools/metrics.py) on decoders A and B against
the input, prints a table and writes OUT/decprec.md. Criterion (Jim 12-18): B vs A below -80 dB.
Also writes OUT/kdec_stream.c (voice_f_close, order 16, 400 packets + loss pattern, golden CRCs).
Needs numpy, scipy, soundfile (e.g. the nr_training venv).
"""
from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import metrics  # noqa: E402  (our own stage-0 metrics: squeal detector)

SR = 48000


def synth():
    t = np.arange(int(4 * SR)) / SR
    out = {}
    for hz in (100, 1000, 5000, 15000):
        out[f"tone_{hz}Hz_-6dB"] = 0.5 * np.sin(2 * np.pi * hz * t)
    out["tone_1000Hz_-40dB"] = 0.01 * np.sin(2 * np.pi * 1000 * t)
    out["tone_440Hz_-70dB"] = 10 ** (-70 / 20) * np.sin(2 * np.pi * 440 * t)
    f0, f1, d = 20.0, 20000.0, 6.0
    tt = np.arange(int(d * SR)) / SR
    k = np.log(f1 / f0) / d
    out["sweep_log_-3dB"] = 0.7 * np.sin(2 * np.pi * f0 * (np.exp(k * tt) - 1) / k)
    out["sweep_log_-40dB"] = 0.01 * np.sin(2 * np.pi * f0 * (np.exp(k * tt) - 1) / k)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--material", default=str(ROOT / "out/stage0/material/test"))
    ap.add_argument("--out", default=str(ROOT / "build/kdec"))
    ap.add_argument("--defs", default="")
    ap.add_argument("--clips", default="")
    a = ap.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    exe = out / "kq_decprec"
    cmd = ["gcc", "-std=gnu11", "-O2", "-Wall", f"-I{ROOT}/kernels", "-DKQ_PREFIX=kqc_"] + a.defs.split() + [
        "-o", str(exe), f"{ROOT}/kernels/test/kq_decprec.c", f"{ROOT}/kernels/kq.c", f"{ROOT}/kernels/kq_tables.c",
        f"{ROOT}/kernels/test/kq_dec_c.c", "-lm"]
    subprocess.run(["nice", "-n", "19"] + cmd, check=True, timeout=300)
    clips = {}
    for f in sorted(Path(a.material).glob("*.wav")):
        x, sr = sf.read(f, dtype="float64")
        assert sr == SR
        clips[f.stem] = x if x.ndim == 1 else x[:, 0]
    clips.update(synth())
    if a.clips:
        keep = set(a.clips.split(","))
        clips = {k: v for k, v in clips.items() if k in keep}
    rows = []
    for name, x in clips.items():
        x = np.concatenate([x, np.zeros(SR)])
        x = x[: len(x) // 120 * 120]
        q = np.clip(np.round(x * 2147483648.0), -2147483648, 2147483647).astype("<i4")
        fi = out / f"{name}.i32"
        q.tofile(fi)
        for order in (12, 16):
            pre = out / f"{name}_o{order}"
            args = [str(exe), str(order), str(fi), str(pre)]
            if name == "voice_f_close" and order == 16:
                args += [str(out / "kdec_stream.c"), name]
            r = subprocess.run(["nice", "-n", "19"] + args, capture_output=True, text=True, timeout=600)
            if r.returncode:
                print(r.stdout, r.stderr)
                raise SystemExit(f"{name} o{order} failed")
            d = dict(kv.split("=", 1) for kv in r.stdout.strip().split(",")[1:])
            ya = np.fromfile(f"{pre}.A.i32", "<i4") / 2147483648.0
            yb = np.fromfile(f"{pre}.B.i32", "<i4") / 2147483648.0
            n = min(len(ya), len(x))
            d["sq_A"] = len(metrics.squeal(x[:n], ya[:n]))
            d["sq_B"] = len(metrics.squeal(x[:n], yb[:n]))
            d["name"] = name
            rows.append(d)
            Path(f"{pre}.A.i32").unlink()
            Path(f"{pre}.B.i32").unlink()
            print(f"{name:22s} o{order} B-A {d['BA_dB']:>7s} dB (worst 20 ms {d['BA_seg_worst_dB']:>7s}, max {d['BA_max_dBFS']:>7s} dBFS)"
                  f"  C-A {d['CA_dB']:>7s}  B-C {d['BC_dB']:>7s}  A-F {d['AF_dB']:>7s}  B-F {d['BF_dB']:>7s}"
                  f"  lc B {d['lc_B_lsb']} A {d['lc_A_lsb']}  tail B {d['tail_B_lsb']}  squeal A/B {d['sq_A']}/{d['sq_B']}"
                  f"  lpcfail {d['lpc_fail']}", flush=True)
        fi.unlink()
    hdr = ["clip", "order", "B-A dB", "B-A worst 20 ms", "B-A max dBFS", "C-A dB", "B-C dB", "A-F dB", "B-F dB",
           "B-F worst 20 ms", "limit cycle B (LSB)", "silence tail B (LSB)", "squeal A/B"]
    md = ["| " + " | ".join(hdr) + " |", "|" + "---|" * len(hdr)]
    for d in rows:
        md.append("| " + " | ".join([d["name"], d["order"], d["BA_dB"], d["BA_seg_worst_dB"], d["BA_max_dBFS"],
                                    d["CA_dB"], d["BC_dB"], d["AF_dB"], d["BF_dB"], d["BF_seg_worst_dB"],
                                    d["lc_B_lsb"], d["tail_B_lsb"], f"{d['sq_A']}/{d['sq_B']}"]) + " |")
    worst = max(float(d["BA_seg_worst_dB"]) for d in rows)
    worst_g = max(float(d["BA_dB"]) for d in rows)
    md.append(f"\nworst B-A: whole clip {worst_g:.1f} dB, 20 ms segment {worst:.1f} dB (criterion -80 dB); defs '{a.defs}'")
    (out / "decprec.md").write_text("\n".join(md) + "\n")
    print("\n".join(md[-1:]))


if __name__ == "__main__":
    main()
