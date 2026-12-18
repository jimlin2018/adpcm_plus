#!/usr/bin/env python3
"""Blind listening pack, own ADPCM step 1 (Jim 12-18): per clip a reference (input) and 5 coded versions
under random letters. The KEY is written to a separate file outside the zip (for Jim only).
  make_blind_pack.py OWN_EVAL_DIR ZIP_PATH KEY_PATH
Coded versions (lossless): own forward ADPCM (OWN_EVAL_DIR/wav), WGO2 5 bit and the two LC3plus references
(stage 0 run2), adpcm-xq 5 bit look-ahead 3 (out/bl/xq5_d3). 5 s excerpts from 1.0 s, 16-bit PCM 48 kHz.
"""
from __future__ import annotations

import io
import secrets
import sys
import zipfile
from pathlib import Path

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parents[1]
SR = 48000
CLIPS = ["voice_f_close", "voice_m_close", "voice_m_far", "sibilant", "office_rode", "music_band", "sweep"]
T0, DUR = 1.0, 5.0


def sources(own: Path) -> dict:
    run2 = ROOT / "out/stage0/run2/wav"
    return {"own_forward_adpcm_81B": own / "wav",
            "wgo2_5bit_76B": run2 / "wgo2_5bit",
            "adpcm_xq_5bit_la3_80B": ROOT / "out/bl/xq5_d3/wav",
            "lc3plus_128k_2.5ms": run2 / "lc3plus_128k_2.5ms_noltpf",
            "lc3plus_hr_96k_10ms": run2 / "lc3plus_hr_96k_10ms"}


def wav16(x) -> bytes:
    b = io.BytesIO()
    sf.write(b, np.clip(x, -1, 1), SR, subtype="PCM_16", format="WAV")
    return b.getvalue()


def main() -> int:
    own, zp, kp = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    for p in (zp, kp):
        if p.exists():
            print(f"{p} exists, refusing to overwrite")
            return 2
    src = sources(own)
    mat = ROOT / "out/stage0/material/test"
    a, n = int(T0 * SR), int(DUR * SR)
    key = ["ADPCM step 1 blind pack KEY (for Jim only, keep out of the zip)", ""]
    letters = "ABCDE"
    rng = np.random.default_rng(secrets.randbits(64))
    with zipfile.ZipFile(zp, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("README.txt", "\n".join([
            "ADPCM step 1 blind listening pack (16-bit 48 kHz, 5 s excerpts).",
            "Per clip: <clip>_ref.wav = original input; <clip>_A..E.wav = five codecs in random order (different",
            "order for every clip). All lossless (no packet loss). Rate each version against the reference.",
            "The key is kept separately."]) + "\n")
        for i, c in enumerate(CLIPS, 1):
            x, _ = sf.read(mat / f"{c}.wav")
            tag = f"{i:02d}_{c}"
            z.writestr(f"{tag}_ref.wav", wav16(x[a:a + n]))
            names = list(src)
            perm = rng.permutation(len(names))
            for L, j in zip(letters, perm):
                y, sr = sf.read(src[names[j]] / f"{c}.wav")
                assert sr == SR and len(y) >= a + n, (names[j], c)
                z.writestr(f"{tag}_{L}.wav", wav16(y[a:a + n]))
                key.append(f"{tag}_{L} = {names[j]}")
            key.append("")
    kp.write_text("\n".join(key) + "\n")
    print(zp, zp.stat().st_size, "key", kp)
    return 0


if __name__ == "__main__":
    sys.exit(main())
