#!/usr/bin/env python3
"""One summary row per eval.json (ref_eval.py / bl_eval.py output): summ_eval.py NAME=DIR ..."""
import json
import sys
from pathlib import Path

import numpy as np

VOICE = ["voice_f_close", "voice_m_close", "voice_f_far", "voice_m_far", "sibilant", "plosive", "office_rode", "office1"]


def row(d):
    o = {}
    vq = d.get("visqol", {})
    if vq:
        o["voice"] = np.mean([vq[c]["own"] if "own" in vq[c] else vq[c].get("codec", np.nan) for c in VOICE])
        o["all"] = np.mean([v["own"] if "own" in v else v.get("codec", np.nan) for v in vq.values()])
    b = d.get("b", {})
    o["b_sq"] = sum(v["squeal"] for v in b.values())
    beats = [bb[k]["beat_upd"] - bb[k]["beat_ctrl"] for v in b.values() if "boo" in v for bb in [v["boo"]] for k in bb]
    o["beat"] = max(beats) if beats else np.nan
    o["ll_sq"] = sum(v["squeal"] for v in d.get("lossless", {}).values())
    cs = d.get("c_single", {})
    r = np.array([x if x is not None else 9e9 for c in cs for x in cs[c]["all"]])
    if len(r):
        o["rec_med"], o["rec_p90"], o["le10"] = np.median(r), np.percentile(r, 90), np.mean(r <= 10)
        o["single_sq"] = sum(cs[c]["squeal"] for c in cs)
    r30 = [x if x is not None else 9e9 for c in cs for x in cs[c].get("all30", [])]
    if r30:
        o["le10_30"] = float(np.mean(np.array(r30) <= 10))
    cr = d.get("c_rand", {})
    if cr and "drop" in next(iter(cr.values())):
        o["drop05_max"] = max(v["drop"] for v in cr.values())
    o["rand_sq"] = sum(v["squeal"] for v in cr.values())
    o["sweeploss_sq"] = sum(d.get("c_sweeploss", {}).values()) if d.get("c_sweeploss") else 0
    o["kmax"] = d.get("kmax", np.nan)
    return o


if __name__ == "__main__":
    for a in sys.argv[1:]:
        name, p = a.split("=", 1)
        d = json.loads((Path(p) / "eval.json").read_text())
        print(name, {k: round(float(v), 3) for k, v in row(d).items()})
