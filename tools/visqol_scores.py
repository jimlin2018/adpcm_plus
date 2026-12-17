#!/usr/bin/env python3
"""ViSQOL (audio mode, 48 kHz, SVR model) MOS-LQO for a run_stage0.py run.
  visqol_scores.py RUN_DIR [VISQOL_BIN_DIR]   -> RUN_DIR/visqol.json
VISQOL_BIN_DIR default out/visqol/bin (visqol binary + model/). Inputs are written as 16-bit PCM temp files.
Screening only: ViSQOL is not used for conclusions between different codecs (MUSHRA-style listening decides).
"""
from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import soundfile as sf

ROOT = Path(__file__).resolve().parents[1]
BASE = ["wgo2_4bit", "wgo2_5bit", "lc3plus_128k_2.5ms_noltpf", "lc3plus_hr_96k_10ms"]


def score(vb: Path, ref, deg) -> float:
    with tempfile.TemporaryDirectory() as t:
        t = Path(t)
        for src, dst in ((ref, "r.wav"), (deg, "d.wav")):
            x, sr = sf.read(src)
            sf.write(t / dst, x.clip(-1, 1), sr, subtype="PCM_16")
        p = subprocess.run(["nice", "-n", "19", str(vb / "visqol"), "--reference_file", str(t / "r.wav"),
                            "--degraded_file", str(t / "d.wav"), "--similarity_to_quality_model",
                            str(vb / "model/libsvm_nu_svr_model.txt")], capture_output=True, text=True, timeout=600)
        m = re.search(r"MOS-LQO:\s*([0-9.]+)", p.stdout)
        return float(m.group(1)) if m else float("nan")


def main() -> int:
    run = Path(sys.argv[1])
    vb = Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / "out/visqol/bin"
    out = run / "visqol.json"
    if out.exists():
        print(f"{out} exists, refusing to overwrite")
        return 2
    mat = Path(json.loads((run / "meta.json").read_text())["material"]) / "test"
    res = {}
    for c in sorted(mat.glob("*.wav")):
        res[c.stem] = {}
        for b in BASE:
            d = run / "wav" / b / f"{c.stem}.wav"
            res[c.stem][b] = score(vb, c, d)
        print(c.stem, " ".join(f"{b}={res[c.stem][b]:.3f}" for b in BASE), flush=True)
    out.write_text(json.dumps(res, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
