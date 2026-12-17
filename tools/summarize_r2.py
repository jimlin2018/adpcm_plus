#!/usr/bin/env python3
"""Markdown tables for stage 0 round 2.
  summarize_r2.py BOO_DIR SQUEAL_DIR RUN_DIR(with visqol.json)
"""
from __future__ import annotations

import json
import sys
from collections import defaultdict
from pathlib import Path

import numpy as np

BASE = ["wgo2_4bit", "wgo2_5bit", "lc3plus_128k_2.5ms_noltpf", "lc3plus_hr_96k_10ms"]
SHORT = {"wgo2_4bit": "WGO2 4 bit", "wgo2_5bit": "WGO2 5 bit", "lc3plus_128k_2.5ms_noltpf": "LC3plus 128k 2.5 ms", "lc3plus_hr_96k_10ms": "LC3plus HR 96k 10 ms"}


def boo(d: Path):
    r = json.loads((d / "boo.json").read_text())
    print("### (a) 扫频噪声：原版，各扫频 / 电平（每 2 ms 统计，8–10 kHz 段 vs 2–6 kHz 段）\n")
    print("| 扫频 | 电平 | 位数 | NTR 2–6k dB | NTR 8–10k dB | 8–10k NTR 波动 (std) dB | 预测增益 dB | 增益<0 占比 | 顶格量化占比 | max\\|系数\\| | 系数饱和 | 预测饱和 | \\|k\\|>1 | 288 拍调制 dB | 120 拍调制 dB | 对照 250 dB |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|")
    for k, v in r.items():
        kind, lvl, nb, var = k.split("/")
        if var != "orig":
            continue
        a, b = v["2-6k"], v["8-10k"]
        print(f"| {kind} | −{lvl} | {nb} | {a['ntr_mean']:.1f} | {b['ntr_mean']:.1f} | {b['ntr_std']:.1f} | {b['pg_mean']:.1f} | {b['pg_lt0']:.2f} | "
              f"{b['top_mean']:.3f} | {b['cmax']:.2f} | {b['csat']:.2f} | {b['psat']:.2f} | {b['k_gt1']:.2f} | {b['beat288_db']:.1f} | {b['beat120_db']:.1f} | {b['beat250_db']:.1f} |")
    print("\n### (a) 诊断变体：8–10 kHz 段 NTR 相对原版的变化 (dB，6 个扫频平均) 与调制\n")
    print("| 变体 | 4 bit ΔNTR | 5 bit ΔNTR | 4 bit 288 拍 dB | 5 bit 288 拍 dB | 对照 250 dB (均值) |")
    print("|---|---|---|---|---|---|")
    for var in ("upd96", "nointerp", "hr2", "noiseshape"):
        row = []
        for nb in ("4bit", "5bit"):
            d_ = [r[f"{k}/{l}/{nb}/{var}"]["8-10k"]["ntr_mean"] - r[f"{k}/{l}/{nb}/orig"]["8-10k"]["ntr_mean"] for k in ("lin", "log") for l in ("6dB", "20dB", "40dB")]
            row.append(np.mean(d_))
        b = [np.mean([r[f"{k}/{l}/{nb}/{var}"]["8-10k"]["beat288_db"] for k in ("lin", "log") for l in ("6dB", "20dB", "40dB")]) for nb in ("4bit", "5bit")]
        c = np.mean([r[f"{k}/{l}/{nb}/{var}"]["8-10k"]["beat250_db"] for k in ("lin", "log") for l in ("6dB", "20dB", "40dB") for nb in ("4bit", "5bit")])
        print(f"| {var} | {row[0]:+.2f} | {row[1]:+.2f} | {b[0]:.1f} | {b[1]:.1f} | {c:.1f} |")


def squeal(d: Path):
    r = json.loads((d / "squeal.json").read_text())
    agg = defaultdict(lambda: {"runs": 0, "lost": 0, "ev": [], "secs": 0.0, "lossless": 0})
    for k, v in r.items():
        dur, lvl, nb, mode = k.split("/", 3)
        mode = mode.split("@")[0].split("/")[0]
        a = agg[(dur, lvl, nb, mode)]
        a["runs"] += 1; a["lost"] += v["lost_packets"]; a["ev"] += v["events"]; a["secs"] += v["secs"]; a["lossless"] += v["events_lossless"]
    print("\n### (b) 扫频 + 丢包：尖叫事件\n")
    print("| 扫频 | 电平 | 位数 | 方式 | 运行数 | 音频 s | 丢包数 | 事件 | 无丢包参考事件 | 失步 且 \\|k\\|>1 | 只失步 | 只 \\|k\\|>1 | 都不是 | 频率 / 时长 / 电平 |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|")
    tot = defaultdict(int)
    for (dur, lvl, nb, mode), a in sorted(agg.items(), key=lambda t: (int(t[0][0][:-1]), t[0][1], t[0][2], t[0][3])):
        ev = a["ev"]
        k1 = lambda e: bool(e["k_dec_gt1"]) or bool(e["k_enc_gt1"])
        both = sum(1 for e in ev if e["desync"] and k1(e)); ds = sum(1 for e in ev if e["desync"] and not k1(e))
        ko = sum(1 for e in ev if not e["desync"] and k1(e)); nn = len(ev) - both - ds - ko
        for kk, vv in (("ev", len(ev)), ("both", both), ("ds", ds), ("k", ko), ("none", nn), ("lossless", a["lossless"])):
            tot[kk] += vv
        desc = "; ".join(f"{e['hz']} Hz {e['dur_ms']:.0f} ms {e['level_dbfs']:.0f} dBFS" for e in ev[:3]) + (" …" if len(ev) > 3 else "")
        print(f"| {dur} | −{lvl} | {nb} | {mode} | {a['runs']} | {a['secs']:.0f} | {a['lost']} | {len(ev)} | {a['lossless']} | {both} | {ds} | {ko} | {nn} | {desc} |")
    print(f"\n合计：事件 {tot['ev']}，失步且 |k|>1 {tot['both']}，只失步 {tot['ds']}，只 |k|>1 {tot['k']}，都不是 {tot['none']}；无丢包参考事件 {tot['lossless']}。")


def visqol(run: Path):
    p = run / "visqol.json"
    if not p.exists():
        return
    r = json.loads(p.read_text())
    print("\n### (d) ViSQOL MOS-LQO（audio 模式，48 kHz，SVR 模型，只用于筛选）\n")
    print("| 素材 | " + " | ".join(SHORT[b] for b in BASE) + " |")
    print("|---|" + "---|" * len(BASE))
    for c, v in r.items():
        print(f"| {c} | " + " | ".join(f"{v[b]:.2f}" for b in BASE) + " |")
    print("| **均值** | " + " | ".join(f"**{np.nanmean([v[b] for v in r.values()]):.2f}**" for b in BASE) + " |")


if __name__ == "__main__":
    boo(Path(sys.argv[1]))
    if (Path(sys.argv[2]) / "squeal.json").exists():
        squeal(Path(sys.argv[2]))
    visqol(Path(sys.argv[3]))
