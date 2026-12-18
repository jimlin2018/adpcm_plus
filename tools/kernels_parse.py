#!/usr/bin/env python3
"""Parse the fixed-point kernel benchmark (bench_kernels/, BENCH,... lines over RTT) into tables.

  kernels_parse.py LOG [--md OUT.md]

- First complete report (BENCH,begin ... BENCH,end with BENCH,done inside).
- Per kernel and variant: cycles per call avg / max; per sample (call / samples per call);
  MHz at 48 kHz, % of 319 MHz and of 128 MHz (cycle count kept: no LM20 wait states / cache model).
- Budget models (arm_o2 = ARM path, TCM, -O2):
  backward: per sample enc = FIR + noise-feedback FIR + quantizer + envelope (measured enc_block),
            dec = FIR + dequantizer + envelope (dec_block), update every 240 samples both ends.
  forward : per 120-sample packet, enc = window + autocorr + lag window + Levinson + LPC->LSF,
            3 x (LSF->LPC + open-loop residual + scale factor) + per-sample loop (measured fwd_enc);
            dec = 3 x (LSF->LPC + sf_dec) + per-sample FIR + dequantizer (fwd_dec).
  LSF quantization / bit packing are not in the model.
Targets at 128 MHz: encode <= 10 MHz, decode <= 8 MHz, predictor update amortised <= 1 MHz.
"""
from __future__ import annotations

import argparse
import re
from pathlib import Path

FS = 48000.0


def kv(line):
    return dict(f.split("=", 1) for f in line.strip().split(",")[2:] if "=" in f)


def report(text):
    lines = [l[l.index("BENCH,"):].strip() for l in text.replace("\r", "").splitlines() if "BENCH," in l]
    for i, l in enumerate(lines):
        if l.startswith("BENCH,begin"):
            for j in range(i + 1, len(lines)):
                if lines[j].startswith("BENCH,end"):
                    blk = lines[i:j + 1]
                    if any(x.startswith("BENCH,done") for x in blk):
                        return blk
                    break
    return lines


def mhz(cyc_per_sample):
    return cyc_per_sample * FS / 1e6


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--md")
    a = ap.parse_args()
    L = report(Path(a.log).read_text(errors="replace"))
    res, suite, info, clk, other = {}, [], {}, {}, []
    for l in L:
        k = l.split(",")[1]
        d = kv(l)
        if k == "res":
            res[(d["var"].rstrip("_"), d["op"])] = (int(d["avg"]), int(d["max"]), int(d["spc"]), int(d["n"]))
        elif k == "suite":
            suite.append(d)
        elif k == "clk":
            clk[d["when"]] = d
        elif k == "info":
            info = d
        elif k in ("cmp", "error", "lpcfail", "coef", "hdr", "done"):
            other.append(l)
    vars_ = list(dict.fromkeys(v for v, _ in res))
    ops = list(dict.fromkeys(o for _, o in res))
    out = []
    p = out.append
    hz = int(clk.get("after", clk.get("before", {"hz": "319000000"}))["hz"])
    p(f"clock {hz / 1e6:.1f} MHz (measured), DWT overhead {info.get('overhead')} cycle(s) removed, dsp={info.get('dsp')}\n")
    p("## bit-exact suite (target vs PC golden)\n")
    p("| variant | ARM path | pass | fail | suite cycles |")
    p("|---|---|---|---|---|")
    for s in suite:
        p(f"| {s['var'].rstrip('_')} | {s['arm']} | {s['pass']} | {s['fail']} | {s['cycles']} |")
    p("")
    p("## arm_o2 (ARM path, TCM, -O2): cycles and load\n")
    p("| kernel | samples/call | avg cyc/call | max cyc/call | avg cyc/sample | MHz @48 kHz | % of 319 MHz | % of 128 MHz |")
    p("|---|---|---|---|---|---|---|---|")
    for o in ops:
        if ("arm_o2", o) not in res:
            continue
        av, mx, spc, n = res[("arm_o2", o)]
        cs = av / spc
        p(f"| {o} | {spc} | {av} | {mx} | {cs:.1f} | {mhz(cs):.3f} | {100 * mhz(cs) / 319:.2f} | {100 * mhz(cs) / 128:.2f} |")
    p("")
    p("## avg cycles per call, all variants\n")
    p("| kernel | " + " | ".join(vars_) + " |")
    p("|---|" + "---|" * len(vars_))
    for o in ops:
        p(f"| {o} | " + " | ".join(str(res.get((v, o), ('-',))[0]) for v in vars_) + " |")
    p("")
    p("## max cycles per call, all variants\n")
    p("| kernel | " + " | ".join(vars_) + " |")
    p("|---|" + "---|" * len(vars_))
    for o in ops:
        p(f"| {o} | " + " | ".join(str(res.get((v, o), (0, '-'))[1]) for v in vars_) + " |")
    p("")

    def g(op, v="arm_o2", i=0):
        return res[(v, op)][i]

    def row(name, cyc_per_s, tgt=None):
        m = mhz(cyc_per_s)
        t = "" if tgt is None else ("OK" if m <= tgt else "OVER")
        return f"| {name} | {cyc_per_s:.1f} | {m:.2f} | {100 * m / 319:.2f} | {100 * m / 128:.2f} | {'' if tgt is None else tgt} | {t} |"

    for v in ("arm_o2", "arm_o3_mram"):
        if (v, "enc_block_o16") not in res:
            continue
        p(f"## budget, backward-adaptive model ({v}; avg; update every 240 samples, both ends)\n")
        p("| part | cyc/sample | MHz @48k | % 319 | % 128 | target MHz | |")
        p("|---|---|---|---|---|---|---|")
        for o in (16, 24):
            enc = g(f"enc_block_o{o}", v) / 240
            dec = g(f"dec_block_o{o}", v) / 240
            upd = g(f"update_o{o}_enc", v) / 240
            p(row(f"order {o}: encoder per-sample loop (FIR{o} + NF FIR16 + q5 + env)", enc))
            p(row(f"order {o}: predictor update (autocorr 25 lags + lagwin + Levinson + gamma)", upd, 1.0))
            p(row(f"order {o}: ENCODE total", enc + upd, 10.0))
            p(row(f"order {o}: decoder per-sample loop (FIR{o} + q5 dec + env)", dec))
            p(row(f"order {o}: DECODE total", dec + upd, 8.0))
        p("")
        p(f"## budget, forward-adaptive model ({v}; avg cycles per 120-sample packet)\n")
        p("| part | cyc/packet | cyc/sample | MHz @48k | % 319 | % 128 | target MHz | |")
        p("|---|---|---|---|---|---|---|---|")

        def prow(name, cpk, tgt=None):
            m = mhz(cpk / 120)
            t = "" if tgt is None else ("OK" if m <= tgt else "OVER")
            return f"| {name} | {cpk:.0f} | {cpk / 120:.1f} | {m:.2f} | {100 * m / 319:.2f} | {100 * m / 128:.2f} | {'' if tgt is None else tgt} | {t} |"

        for o, nl in ((12, 13), (16, 17)):
            ana = g(f"autocorr_{nl}lag", v) + g("lagwin", v) * nl / 25 + g(f"lpc{o}" if o == 12 else "lpc16", v) + g(f"lpc_to_lsf_o{o}", v)
            p(prow(f"order {o}: encoder analysis (autocorr {nl} lags + lagwin + Levinson + LPC->LSF), sum of kernels", ana))
            p(prow(f"order {o}: 3 x LSF->LPC (sum of kernels)", 3 * g(f"lsf_to_lpc_o{o}", v)))
            p(prow(f"order {o}: ENCODE packet, measured fwd_enc", g(f"fwd_enc_o{o}", v), 10.0))
            p(prow(f"order {o}: DECODE packet, measured fwd_dec", g(f"fwd_dec_o{o}", v), 8.0))
            p(prow(f"order {o}: max ENCODE packet", g(f"fwd_enc_o{o}", v, 1), 10.0))
            p(prow(f"order {o}: max DECODE packet", g(f"fwd_dec_o{o}", v, 1), 8.0))
        p("")
    p("## other lines\n")
    p("```")
    p("\n".join(sorted(set(other))))
    p("```")
    text = "\n".join(out)
    print(text)
    if a.md:
        Path(a.md).write_text(text + "\n")


if __name__ == "__main__":
    main()
