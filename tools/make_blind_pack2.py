#!/usr/bin/env python3
"""Blind listening pack, own ADPCM step 1 round 2 (Jim 12-18): per clip a reference and 5 coded versions under
random letters, twice: lossless (<tag>_A..E) and with 1 % random packet loss (<tag>_loss1_A..E, own letter order).
The KEY is written to a separate file outside the zip (for Jim only).
  make_blind_pack2.py OWN_PARAMS_JSON ZIP_PATH KEY_PATH [--seed N]
Versions: own forward ADPCM (OWN_PARAMS_JSON), WGO2 5 bit, adpcm-xq 5 bit look-ahead 3, LC3plus 128k 2.5 ms (LTPF off),
LC3plus HR 96k 10 ms. 5 s excerpts from 1.0 s, 16-bit PCM 48 kHz.
Loss: exactly 1 % of each codec's own frames inside the excerpt are lost (single random losses, no bursts; seeded
per clip and codec). Concealment is each codec's own: own = extrapolation + fade, WGO2 = its built-in handling,
adpcm-xq = silent packet (no concealment), LC3plus = its standard PLC.
"""
from __future__ import annotations

import argparse
import io
import secrets
import sys
import zipfile
from pathlib import Path

import numpy as np
import soundfile as sf

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
SR = 48000
CLIPS = ["voice_f_close", "voice_m_close", "voice_m_far", "sibilant", "office_rode", "music_band", "sweep"]
T0, DUR = 1.0, 5.0
RATE = 0.01


def loss_mask(n_samples: int, frame: int, seed: int) -> np.ndarray:
    """1 % of the frames that lie fully inside the excerpt, single losses"""
    nfr = -(-n_samples // frame)
    a, b = int(np.ceil(T0 * SR / frame)), int((T0 + DUR) * SR // frame)
    k = max(1, int(round(RATE * (b - a))))
    rng = np.random.default_rng(seed)
    m = np.zeros(nfr, bool)
    while m.sum() < k:
        p = int(rng.integers(a, b))
        if not m[max(0, p - 1):p + 2].any():
            m[p] = True
    return m


def coders(own_par: dict):
    import fwd_codec as F
    import wgcodecs as W
    import bl_codecs as B

    def own(x, loss):
        return F.run(x, own_par, loss)["y"]

    def wgo2(x, loss):
        return W.wgo2(x, 5, loss=loss)["y"]

    def xq(x, loss):
        return B.run("xq5_d3", x, loss)["y"]

    def lc3(name):
        def f(x, loss):
            if loss is not None:  # wgcodecs.lc3 encodes x padded by lag + 960 samples: pad the mask to its frames
                fr = W.LC3_CFG[name][1] * 48 // 1000
                nfr = -(-(len(x) + W.lc3_lag(name) + 960) // fr)
                loss = np.pad(loss, (0, max(0, nfr - len(loss))))
            return W.lc3(x, name, loss=loss)["y"]
        return f
    return {"own_forward_adpcm_81B": (own, 120), "wgo2_5bit_76B": (wgo2, 120), "adpcm_xq_5bit_la3_80B": (xq, 120),
            "lc3plus_128k_2.5ms": (lc3("lc3plus_128k_2.5ms_noltpf"), 120), "lc3plus_hr_96k_10ms": (lc3("lc3plus_hr_96k_10ms"), 480)}


def wav16(x) -> bytes:
    b = io.BytesIO()
    sf.write(b, np.clip(x, -1, 1), SR, subtype="PCM_16", format="WAV")
    return b.getvalue()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("own_params")
    ap.add_argument("zip")
    ap.add_argument("key")
    ap.add_argument("--seed", type=int, default=20261218)
    ap.add_argument("--wavdir", help="also write the decoded excerpts here (float wav, for the objective check)")
    a = ap.parse_args()
    import fwd_codec as F
    zp, kp = Path(a.zip), Path(a.key)
    for p in (zp, kp):
        if p.exists():
            print(f"{p} exists, refusing to overwrite")
            return 2
    C = coders(F.load_params(Path(a.own_params)))
    mat = ROOT / "out/stage0/material/test"
    s0, n = int(T0 * SR), int(DUR * SR)
    key = ["ADPCM step 1 round 2 blind pack KEY (for Jim only, keep out of the zip)",
           f"own params: {Path(a.own_params).name}; loss: 1 % single losses per codec frame inside the excerpt, seed {a.seed}", ""]
    rng = np.random.default_rng(secrets.randbits(64))
    with zipfile.ZipFile(zp, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("README.txt", "\n".join([
            "ADPCM step 1 round 2 blind listening pack (16-bit 48 kHz, 5 s excerpts).",
            "Per clip: <clip>_ref.wav = original input.",
            "  <clip>_A..E.wav       = five codecs, no packet loss, random order per clip.",
            "  <clip>_loss1_A..E.wav = the same five codecs with 1 % random packet loss, a NEW random order",
            "                          (letters do not match the lossless set).",
            "Rate each version against the reference. The key is kept separately."]) + "\n")
        for i, c in enumerate(CLIPS, 1):
            x, _ = sf.read(mat / f"{c}.wav")
            tag = f"{i:02d}_{c}"
            z.writestr(f"{tag}_ref.wav", wav16(x[s0:s0 + n]))
            names = list(C)
            for cond in ("", "loss1_"):
                perm = rng.permutation(len(names))
                for L, j in zip("ABCDE", perm):
                    nm = names[j]
                    fn, frame = C[nm]
                    loss = loss_mask(len(x), frame, a.seed + 1000 * i + j) if cond else None
                    y = fn(x, loss)
                    assert len(y) >= s0 + n, (nm, c)
                    z.writestr(f"{tag}_{cond}{L}.wav", wav16(y[s0:s0 + n]))
                    nl = "" if loss is None else f"  ({int(loss.sum())} lost frames of {frame} samples)"
                    key.append(f"{tag}_{cond}{L} = {nm}{nl}")
                    if a.wavdir:
                        d = Path(a.wavdir) / (cond or "lossless") / nm
                        d.mkdir(parents=True, exist_ok=True)
                        sf.write(d / f"{c}.wav", y[s0:s0 + n].astype(np.float32), SR, subtype="FLOAT")
                key.append("")
            print(c, flush=True)
    kp.write_text("\n".join(key) + "\n")
    print(zp, zp.stat().st_size, "key", kp)
    return 0


if __name__ == "__main__":
    sys.exit(main())
