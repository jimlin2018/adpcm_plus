#!/usr/bin/env python3
"""Parse the ADPCM benchmark output (BENCH,... lines from RTT or the PC run) into tables.

  bench_parse.py LOG [--mhz 320] [--scale-mhz 128] [--ref build/bench_gen] [--tsc-hz HZ] [--md OUT.md]

- Takes the first complete report (BENCH,begin ... BENCH,end on target; whole file for the PC run).
- Cycles per 120-sample packet (2.5 ms at 48 kHz): avg / max, CPU % at --mhz and scaled to --scale-mhz
  (scaling keeps the cycle count: it ignores MRAM/flash wait states and cache differences).
- For the PC run (--tsc-hz given) the counts are TSC ticks; they are shown as us per packet.
- Bit-exact: bitstream byte compare and decoded per-packet CRC; dumped packets are compared with
  the PC decoded output (--ref dir, dec4.i32 / dec5.i32) to give the first mismatching sample.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

import numpy as np

PKT = 120
BUDGET_S = PKT / 48000.0
ROWS = [("enc", "encode (packet, incl. update when it falls in the packet)"),
        ("enc_noupd", "encode without update"),
        ("upd_enc", "predictor update (encoder, per call)"),
        ("dec", "decode (packet, incl. update)"),
        ("dec_noupd", "decode without update"),
        ("upd_dec", "predictor update (decoder, per call)"),
        ("enc_pkt_with_upd", "encode, packets that contain an update"),
        ("dec_pkt_with_upd", "decode, packets that contain an update")]


def kv(line: str) -> dict:
    out = {}
    for f in line.strip().split(",")[2:]:
        if "=" in f:
            k, v = f.split("=", 1)
            out[k] = v
    return out


def report_lines(text: str) -> list[str]:
    lines = [l.strip() for l in text.replace("\r", "").splitlines() if "BENCH," in l]
    lines = [l[l.index("BENCH,"):] for l in lines]
    begins = [i for i, l in enumerate(lines) if l.startswith("BENCH,begin")]
    for b in begins:
        for e in range(b + 1, len(lines)):
            if lines[e].startswith("BENCH,end"):
                blk = lines[b:e + 1]
                if any(l.startswith("BENCH,done") for l in blk):
                    return blk
                break
    return lines


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--mhz", type=float, default=None, help="core clock for CPU %% (default: measured, else 320)")
    ap.add_argument("--scale-mhz", type=float, default=128.0)
    ap.add_argument("--ref", default=str(Path(__file__).resolve().parents[1] / "build/bench_gen"))
    ap.add_argument("--tsc-hz", type=float, default=None, help="PC run: TSC rate (host_ref.json host_tsc_hz)")
    ap.add_argument("--md", default=None)
    a = ap.parse_args()
    L = report_lines(Path(a.log).read_text(errors="replace"))
    res, cmp_, dumps, info, clk, hdr, done, cold = {}, {}, [], {}, {}, {}, {}, {}
    for l in L:
        kind = l.split(",")[1]
        d = kv(l)
        if kind == "res":
            res[(int(d["bits"]), d["op"], d["seg"])] = d
        elif kind == "cmp":
            cmp_[(int(d["bits"]), d["kind"])] = d
        elif kind == "dump":
            dumps.append(d)
        elif kind == "info":
            info = d
        elif kind == "clk":
            clk[d.get("when", "x")] = d
        elif kind == "hdr":
            hdr = d
        elif kind == "done":
            done = d
        elif kind == "cold":
            cold[int(d["bits"])] = d
    if not res:
        sys.exit("no BENCH,res lines found")
    meas = int(clk.get("before", clk.get("after", {})).get("hz", 0) or 0)
    mhz = a.mhz or (meas / 1e6 if meas else 320.0)
    out = []
    p = out.append
    p(f"report: {a.log}")
    if hdr:
        p(f"board {hdr.get('board')}, DVFS 320 MHz rc {hdr.get('dvfs320_rc')} (done {hdr.get('dvfs_done')}), "
          f"zephyr {hdr.get('zephyr')}")
    for w in ("boot", "before", "after"):
        if w in clk:
            p(f"core clock {w}: {int(clk[w]['hz']) / 1e6:.2f} MHz")
    p(f"codec_if blob {info.get('codec_if_blob')}, vectors {info.get('gen_id')}, {info.get('npkt')} packets, "
      f"timer overhead {info.get('overhead')} subtracted")
    p("")
    if a.tsc_hz:
        p("| bits | operation | n | avg us | max us |")
        p("|---|---|---|---|---|")
        for bits in (4, 5):
            for op, name in ROWS:
                d = res.get((bits, op, "all"))
                if d:
                    p(f"| {bits} | {name} | {d['n']} | {int(d['avg']) / a.tsc_hz * 1e6:.1f} | "
                      f"{int(d['max']) / a.tsc_hz * 1e6:.1f} |")
    else:
        bud = BUDGET_S * mhz * 1e6
        bud2 = BUDGET_S * a.scale_mhz * 1e6
        p(f"budget per packet: 2.5 ms = {bud:.0f} cycles at {mhz:.0f} MHz, {bud2:.0f} cycles at {a.scale_mhz:.0f} MHz")
        p("")
        p(f"| bits | operation | n | avg cycles | max cycles | avg % @{mhz:.0f} | max % @{mhz:.0f} | "
          f"avg % @{a.scale_mhz:.0f} | max % @{a.scale_mhz:.0f} |")
        p("|---|---|---|---|---|---|---|---|---|")
        for bits in (4, 5):
            for op, name in ROWS:
                d = res.get((bits, op, "all"))
                if d:
                    av, mx = int(d["avg"]), int(d["max"])
                    p(f"| {bits} | {name} | {d['n']} | {av} | {mx} | {100 * av / bud:.1f} | {100 * mx / bud:.1f} | "
                      f"{100 * av / bud2:.1f} | {100 * mx / bud2:.1f} |")
        p("")
        p("per segment (packet cycles, avg / max):")
        for bits in (4, 5):
            segs = sorted({k[2] for k in res if k[0] == bits and k[2] != "all"})
            for s in segs:
                e, dd = res.get((bits, "enc", s)), res.get((bits, "dec", s))
                p(f"  {bits} bit {s}: enc {e['avg']} / {e['max']}, dec {dd['avg']} / {dd['max']}")
        for bits, c in sorted(cold.items()):
            p(f"  {bits} bit first packet (cold, pass 0): enc {c['enc_first_pkt']}, dec {c['dec_first_pkt']}")
    p("")
    p("bit-exact vs PC:")
    for bits in (4, 5):
        b = cmp_.get((bits, "bitstream"), {})
        d = cmp_.get((bits, "decoded"), {})
        p(f"  {bits} bit bitstream: {b.get('bytes')} bytes, mismatching bytes {b.get('bad_bytes')}, packets "
          f"{b.get('bad_pkts')}, length errors {b.get('len_bad')}, first packet {b.get('first_pkt')} byte "
          f"{b.get('first_byte')} (got {b.get('got')}, exp {b.get('exp')})")
        p(f"  {bits} bit decoded: {d.get('samples')} samples, mismatching packets (CRC) {d.get('bad_pkts')}, "
          f"first packet {d.get('first_pkt')}")
    for d in dumps:
        bits, k = int(d["bits"]), int(d["pkt"])
        got = np.array([int(d["data"][8 * i:8 * i + 8], 16) for i in range(PKT)], np.uint32).view(np.int32)
        f = Path(a.ref) / f"dec{bits}.i32"
        if f.is_file():
            ref = np.fromfile(f, "<i4")[k * PKT:(k + 1) * PKT]
            bad = np.nonzero(got != ref)[0]
            if len(bad):
                i = int(bad[0])
                p(f"  dump {bits} bit packet {k}: {len(bad)} samples differ, first sample {k * PKT + i} "
                  f"(got {got[i]}, exp {ref[i]})")
    p(f"status: {done.get('status')} (mismatches {done.get('mismatches')})")
    txt = "\n".join(out) + "\n"
    print(txt)
    if a.md:
        Path(a.md).write_text(txt)


if __name__ == "__main__":
    main()
