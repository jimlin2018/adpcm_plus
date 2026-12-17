#!/usr/bin/env python3
"""Slim listening pack: 5 clips x (input + 4 baselines), 16-bit PCM, zipped.
  make_pack.py RUN_DIR ZIP_PATH
Clips: 3 s log sweep -6 dBFS; tone bursts with one lost packet / frame at 2.445 s; sibilant 5 s; male voice 5 s;
generated music 5 s. Lossless clips come from RUN_DIR/wav; sweep and tone-burst-loss are coded here.
"""
from __future__ import annotations

import io
import json
import sys
import zipfile
from pathlib import Path

import numpy as np
import soundfile as sf

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wgcodecs as W  # noqa: E402
from diag_boo import sweep  # noqa: E402

SR = 48000
BASE = ["wgo2_4bit", "wgo2_5bit", "lc3plus_128k_2.5ms_noltpf", "lc3plus_hr_96k_10ms"]
LOSS_T = 2.445


def code(name, x, loss_t=None):
    if name.startswith("wgo2"):
        loss = None
        if loss_t is not None:
            loss = np.zeros(-(-len(x) // W.PKT), bool); loss[int(loss_t * SR) // W.PKT] = True
        return W.wgo2(x, int(name.split("_")[1][0]), loss=loss)["y"]
    fr = W.LC3_CFG[name][1] * SR // 1000000
    loss = None
    if loss_t is not None:
        lag = W.lc3_lag(name)
        loss = np.zeros(-(-(len(x) + lag + 960) // fr), bool); loss[(int(loss_t * SR) + lag) // fr] = True
    return W.lc3(x, name, loss=loss)["y"]


def main() -> int:
    run, zp = Path(sys.argv[1]), Path(sys.argv[2])
    if zp.exists():
        print(f"{zp} exists, refusing to overwrite")
        return 2
    mat = Path(json.loads((run / "meta.json").read_text())["material"]) / "test"
    clips = {}
    x, _, _ = sweep("log", 3.0, -6)
    clips["1_sweep_log_3s_-6dBFS"] = (x, {b: code(b, x) for b in BASE})
    x, _ = sf.read(mat / "tone_bursts.wav")
    clips["2_tone_bursts_loss_at_2.445s"] = (x, {b: code(b, x, LOSS_T) for b in BASE})
    for i, (c, a, b_) in enumerate((("sibilant", 0, 5), ("voice_m_close", 0, 5), ("music_band", 0, 5)), 3):
        x, _ = sf.read(mat / f"{c}.wav")
        s = slice(a * SR, b_ * SR)
        clips[f"{i}_{c}_5s"] = (x[s], {b: sf.read(run / "wav" / b / f"{c}.wav")[0][s] for b in BASE})
    readme = ["ADPCM stage 0 round 2 listening pack (16-bit 48 kHz).",
              "Folders: input/ and one per baseline. Lossless except clip 2 (one lost packet / LC3 frame at 2.445 s;",
              "WGO2 outputs 0 for the lost packet, LC3plus uses its PLC).",
              "wgo2_4bit / wgo2_5bit = WGO2 ADPCM original (5 bit: init unlocked only), packet interface 2.5 ms.",
              "lc3plus_128k_2.5ms_noltpf / lc3plus_hr_96k_10ms = liblc3 references.",
              "Screening only; conclusions between codecs come from blind MUSHRA-style listening."]
    with zipfile.ZipFile(zp, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("README.txt", "\n".join(readme) + "\n")
        for name, (x, ys) in clips.items():
            for folder, sig in [("input", x)] + list(ys.items()):
                b = io.BytesIO()
                sf.write(b, np.clip(sig, -1, 1), SR, subtype="PCM_16", format="WAV")
                z.writestr(f"{folder}/{name}.wav", b.getvalue())
    print(zp, zp.stat().st_size)
    return 0


if __name__ == "__main__":
    sys.exit(main())
