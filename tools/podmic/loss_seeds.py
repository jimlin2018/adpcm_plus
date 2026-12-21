"""1 % loss ViSQOL over several loss seeds (reference model; ADP_PKT / FWD_INTERP from the env).
usage: python loss_seeds.py PAR.json CLIP SEED0 NSEED -> one line per seed + mean"""
import sys, numpy as np, soundfile as sf
from pathlib import Path
R = Path('/home/jim/adpcm_plus'); sys.path.insert(0, str(R / 'tools'))
import fwd_codec as F, metrics as M
from step1r_sweep import visq
par = F.load_params(Path(sys.argv[1])); clip = sys.argv[2]; s0, ns = int(sys.argv[3]), int(sys.argv[4])
x, _ = sf.read(R / 'out/stage0/material/test' / f'{clip}.wav'); npk = -(-len(x) // F.PKT); v = []
for s in range(s0, s0 + ns):
    loss = M.loss_pattern(npk, 0.01, np.random.default_rng(s))
    y = F.run(x, par, loss=loss)["y"][:len(x)]; v.append(visq(x, y)); print(clip, s, v[-1], flush=True)
print("MEAN", clip, float(np.mean(v)), flush=True)
