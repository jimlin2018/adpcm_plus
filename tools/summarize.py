#!/usr/bin/env python3
"""Markdown tables from run_stage0.py results.json (+ optional stage0_extra.py extra.json).
  summarize.py RUN_DIR [EXTRA_DIR]
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import numpy as np

BASE = ["wgo2_4bit", "wgo2_5bit", "lc3plus_128k_2.5ms_noltpf", "lc3plus_hr_96k_10ms"]
SHORT = {"wgo2_4bit": "WGO2 4 bit", "wgo2_5bit": "WGO2 5 bit", "lc3plus_128k_2.5ms_noltpf": "LC3plus 128k 2.5 ms", "lc3plus_hr_96k_10ms": "LC3plus HR 96k 10 ms"}
SPEECH = ["voice_f_close", "voice_m_close", "voice_f_far", "voice_m_far", "sibilant", "plosive", "office_rode", "office1"]


def f(v, d=1):
    return "—" if v is None or (isinstance(v, float) and np.isnan(v)) else f"{v:.{d}f}"


def resib(run, L):
    """recompute the sibilant metric from the saved wavs (metric fixed after run2)"""
    import soundfile as sf
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import metrics as M
    mat = Path(json.loads((run / "meta.json").read_text())["material"]) / "test"
    x, _ = sf.read(mat / "sibilant.wav")
    for b in BASE:
        y, _ = sf.read(run / "wav" / b / "sibilant.wav")
        L["sibilant"][b]["sibilant"] = M.sibilant(x, y)


def main() -> int:
    run = Path(sys.argv[1])
    r = json.loads((run / "results.json").read_text())
    L = r["lossless"]
    resib(run, L)
    clips = sorted(L)
    print("### 无丢包：每段 segSNR / SNR (dB)\n")
    print("| 素材 | " + " | ".join(SHORT[b] for b in BASE) + " |")
    print("|---|" + "---|" * len(BASE))
    for c in clips:
        print(f"| {c} | " + " | ".join(f"{f(L[c][b]['segsnr'])} / {f(L[c][b]['snr'])}" for b in BASE) + " |")
    print("\n### 汇总\n")
    print("| 基线 | 码率 kbps | 帧/包 | 编解码延时 (帧缓冲 + 算法) | 语音 segSNR 均值 | 全部 SNR 中位 | 尖叫事件 (无丢包) |")
    print("|---|---|---|---|---|---|---|")
    meta = {"wgo2_4bit": ("2.5 ms", "0 + 2.5 ms 打包 = 2.5 ms"), "wgo2_5bit": ("2.5 ms", "0 + 2.5 ms 打包 = 2.5 ms"),
            "lc3plus_128k_2.5ms_noltpf": ("2.5 ms", "2.5 ms 帧 + 2.5 ms (liblc3 实测 120 smp) = 5 ms"),
            "lc3plus_hr_96k_10ms": ("10 ms", "10 ms 帧 + 2.5 ms (实测 120 smp) = 12.5 ms")}
    for b in BASE:
        ss = np.mean([L[c][b]["segsnr"] for c in SPEECH if c in L])
        sn = np.median([L[c][b]["snr"] for c in clips])
        sq = sum(len(L[c][b]["squeal"]) for c in clips)
        print(f"| {SHORT[b]} | {r['kbps'][b]:.0f} | {meta[b][0]} | {meta[b][1]} | {ss:.1f} | {sn:.1f} | {sq} |")
    print("\n### 齿音段噪声 / 信号 (dB，sibilant 素材)\n")
    print("| 基线 | " + " | ".join(k for k in L["sibilant"][BASE[0]]["sibilant"] if k != "frames") + " |")
    print("|---|" + "---|" * 4)
    for b in BASE:
        s = L["sibilant"][b]["sibilant"]
        print(f"| {SHORT[b]} | " + " | ".join(f(v) for k, v in s.items() if k != "frames") + " |")
    print("\n### WGO2 预测器 max|k| (step-down) 与量化器过载\n")
    print("| 素材 | 4 bit 更新 max|k| | 4 bit 插值 >1 占比 | 4 bit 过载 % | 5 bit 更新 max|k| | 5 bit 插值 >1 占比 | 5 bit 过载 % |")
    print("|---|---|---|---|---|---|---|")
    for c in clips:
        a, b = L[c]["wgo2_4bit"], L[c]["wgo2_5bit"]
        print(f"| {c} | {a['k']['upd_kmax']:.3f} | {100 * a['k']['interp_gt_1_frac']:.2f} % | {100 * a['overload_frac']:.2f} | "
              f"{b['k']['upd_kmax']:.3f} | {100 * b['k']['interp_gt_1_frac']:.2f} % | {100 * b['overload_frac']:.2f} |")
    if r.get("loss"):
        print("\n### 丢包恢复 (全部测试素材拼接，3 个种子；恢复 = 与无丢包解码相比误差 < −40 dB 并保持 10 ms)\n")
        print("| 基线 | 丢包率 | 事件数 | 未恢复* | 中位 ms | p90 ms | 最大 ms | 尖叫事件 |")
        print("|---|---|---|---|---|---|---|---|")
        for b in BASE:
            for rate, s in r["loss"][b].items():
                print(f"| {SHORT[b]} | {float(rate) * 100:.1f} % | {s['events']} | {s['not_recovered']} | {f(s['rec_ms_median'])} | {f(s['rec_ms_p90'])} | {f(s['rec_ms_max'])} | {s['squeal_events']} |")
    if len(sys.argv) > 2:
        e = json.loads((Path(sys.argv[2]) / "extra.json").read_text())
        print("\n### 假设 A：解码端预测器更新晚 > 288 采样 (更新卡死)\n")
        print("| 素材/位数 | SNR dB | 输出峰值 | 尖叫事件 |")
        print("|---|---|---|---|")
        for k, v in e["A_late_update"].items():
            print(f"| {k} | {v['snr']:.1f} | {v['peak_out']:.3f} | {v['squeal']} |")
        print("\n### 假设 B：单个丢包 (每段 20 个位置)\n")
        print("| 素材/位数 | 丢包后误差峰值 (输入峰值) | 恢复中位 ms | 恢复最大 ms | 5 s 内未恢复 | 尖叫事件 |")
        print("|---|---|---|---|---|---|")
        for k, v in e["B_single_loss"].items():
            print(f"| {k} | {v['peak_err_after_max']:.3f} ({v['input_peak']:.3f}) | {f(v['rec_ms_median'])} | {f(v['rec_ms_max'])} | {v['not_recovered_5s']} | {v['squeal_events']} |")
    return 0


if __name__ == "__main__":
    sys.exit(main())
