import sys, numpy as np, soundfile as sf
sys.argv = ['x', '/dev/null']; exec(open('check1.py').read().split('files = ')[0])
sys.path.insert(0, '/home/jim/adpcm_plus/tools'); import metrics as M; from step1r_sweep import visq
for tag, path in [l.split(None, 1) for l in open('/home/jim/adpcm_plus/out/lsfrep/fl52.txt').read().splitlines()]:
    if not any(k in tag for k in ('clips_sweep', 'clips_tone_bursts', 'clips_v4', 'clips_whistle', 'test_near')): continue
    x = sf.read(path.strip(), dtype='float64')[0]; x = x[:, 0] if x.ndim > 1 else x; x = x.astype(np.float32).astype(np.float64)
    r = []
    for L, t in ((O9, None), (N9, None)):
        y = dec(L, enc(L, x.astype(np.float32), t)).reshape(-1).astype(np.float64); xx = x[:len(y)]
        r.append(f'snr {M.snr(xx, y):6.2f} seg {M.segsnr(xx, y):6.2f} vq {visq(xx, y):.3f}')
    print(f'{tag:22s} 0.9.1: {r[0]} | 0.9.2: {r[1]}', flush=True)
