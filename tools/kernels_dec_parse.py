#!/usr/bin/env python3
"""Tables from a bench_dec RTT capture (BENCH lines of one complete report).

  kernels_dec_parse.py RTT.txt [--seq N]

Per packet = 120 samples = 2.5 ms; MHz @48k = cycles/packet * 400 / 1e6 (absolute work,
independent of the clock); % at 319 / 128 MHz = that MHz over the clock.
"warm" = round 1, pass 1 (the stream decoded once just before); "after others" = round 1, pass 0
(first decode after the other variants ran: caches hold their code); max = larger of the two.
Round 0 pass 0 is the first decode after boot (v2/v3: one-off slowdown, listed separately).
"""
from __future__ import annotations

import argparse
import re

PKT_PER_S = 400


def kv(line: str) -> dict:
    out = {}
    for f in line.strip().split(",")[2:]:
        if "=" in f:
            k, v = f.split("=", 1)
            out[k] = v
    return out


def mhz(c: float) -> float:
    return c * PKT_PER_S / 1e6


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("rtt")
    ap.add_argument("--seq", type=int, default=1)
    a = ap.parse_args()
    lines, on = [], False
    for ln in open(a.rtt, errors="replace"):
        if ln.startswith(f"BENCH,begin,seq={a.seq},"):
            on = True
        if on:
            lines.append(ln)
        if ln.startswith(f"BENCH,end,seq={a.seq},"):
            break
    clk = [kv(l) for l in lines if l.startswith("BENCH,clk,when=before")]
    hz = int(clk[0]["hz"]) / 1e6 if clk else 319.1
    print(f"clock {hz:.1f} MHz; report seq {a.seq}; status: {lines[-1].strip() if lines else 'none'}\n")

    print("| variant | suite (8 tests) |")
    print("|---|---|")
    for l in lines:
        if l.startswith("BENCH,suite"):
            d = kv(l)
            print(f"| {d['var'].rstrip('_')} | {d['pass']}/8 |")
    print()

    st = {}
    for l in lines:
        if l.startswith("BENCH,stream"):
            d = kv(l)
            st[(d["var"].rstrip("_"), d["round"], d["path"], d["order"], d["pass"])] = d
    vars_ = list(dict.fromkeys(k[0] for k in st))
    print("| variant | path | order | CRC (4 runs) | good avg | good max | lost avg | lost max | all avg | worst packet | "
          "MHz avg | MHz worst | % @319 avg | % @128 avg | % @128 worst |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|")
    for v in vars_:
        for path in ("q31", "q15"):
            for order in ("16", "12"):
                w = st[(v, "1", path, order, "1")]
                o = st[(v, "1", path, order, "0")]
                oks = all(st[(v, r, path, order, p)]["ok"] == "1" for r in "01" for p in "01")
                gmax = max(int(w["good_max"]), int(o["good_max"]))
                lmax = max(int(w["lost_max"]), int(o["lost_max"]))
                worst = max(gmax, lmax)
                avg = int(w["all_avg"])
                print(f"| {v} | {path} | {order} | {'ok' if oks else 'MISMATCH'} | {w['good_avg']} | {gmax} | "
                      f"{w['lost_avg']} | {lmax} | {avg} | {worst} | {mhz(avg):.2f} | {mhz(worst):.2f} | "
                      f"{100 * mhz(avg) / hz:.2f} | {100 * mhz(avg) / 128:.2f} | {100 * mhz(worst) / 128:.2f} |")
    print()
    print("first decode after boot (round 0, pass 0), q31 order 16:")
    for v in vars_:
        b = st[(v, "0", "q31", "16", "0")]
        print(f"  {v}: good avg {b['good_avg']}, max {b['good_max']}")
    print()

    print("| variant | " + " | ".join(["lsf_to_lpc o12", "lsf_to_lpc o16", "sub_coef o16", "deq_table", "synth32 (2/pass)",
                                       "synth32_1 (1/pass)", "synth16"]) + " |")
    print("|---|---|---|---|---|---|---|---|")
    parts = {}
    for l in lines:
        if l.startswith("BENCH,part"):
            d = kv(l)
            parts.setdefault(d["var"].rstrip("_"), {})[d["op"]] = (d["avg"], d["max"])
    ops = ["lsf_to_lpc_o12", "lsf_to_lpc_o16", "sub_coef_o16", "deq_table", "synth32", "synth32_1", "synth16"]
    for v, p in parts.items():
        print(f"| {v} | " + " | ".join(f"{p[o][0]} / {p[o][1]}" for o in ops) + " |")
    print()
    for l in lines:
        if re.match(r"BENCH,(pair_eq|range|cmp|error)", l):
            print(l.strip())


if __name__ == "__main__":
    main()
