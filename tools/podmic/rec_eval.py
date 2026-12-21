"""Single-loss recovery with more events (reference model, ADP_PKT; FWD_INTERP etc. from the env).
usage: python rec_eval.py NAME PAR.json NEV [CLIP,CLIP..] -> out/podmic_v2/rec_NAME.json (per clip: median, p90, mean, list)"""
import sys, json, numpy as np, soundfile as sf
from pathlib import Path
R = Path('/home/jim/adpcm_plus'); sys.path.insert(0, str(R / 'tools'))
import fwd_codec as F, metrics as M
name, par, nev = sys.argv[1], F.load_params(Path(sys.argv[2])), int(sys.argv[3])
P = F.PKT; MAT = R / 'out/stage0/material/test'
CL = sys.argv[4].split(",") if len(sys.argv) > 4 else ["voice_f_close", "voice_m_close", "voice_m_far", "sibilant", "office_rode", "music_band", "sweep"]
res = {}
for c in CL:
    x, _ = sf.read(MAT / f'{c}.wav'); npk = -(-len(x) // P); rec = []
    for p in np.linspace(npk * 0.05, npk * 0.95, nev).astype(int):
        l = np.zeros(npk, bool); l[p] = True
        r = F.run(x, par, loss=l)
        rec += [v["rec_ms"] for v in M.recovery(r["y"], r["y0"], l, P, max_s=2.0)]
    got = [v for v in rec if v is not None]
    res[c] = {"median": float(np.median(got)), "p90": float(np.percentile(got, 90)), "mean": float(np.mean(got)),
              "not_rec": int(sum(v is None for v in rec)), "n": len(rec)}
    print(name, c, res[c], flush=True)
(R / f'out/podmic_v2/rec_{name}.json').write_text(json.dumps(res, indent=1))
