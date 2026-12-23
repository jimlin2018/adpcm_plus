"""md5 of all packets and decoded outputs (T1 on) over the 52 files; with losses too"""
import sys, hashlib, numpy as np, soundfile as sf
sys.argv = ['x', '/dev/null']; exec(open('check1.py').read().split('files = ')[0])
hp, hd = hashlib.md5(), hashlib.md5()
for tag, path in [l.split(None, 1) for l in open('/home/jim/adpcm_plus/out/lsfrep/fl52.txt').read().splitlines()]:
    x = sf.read(path.strip(), dtype='float64')[0]; x = x[:, 0] if x.ndim > 1 else x; x = x.astype(np.float32)
    P = enc(N9, x); hp.update(P.tobytes()); loss = set(range(7, len(P), 37))
    hd.update(dec(N9, P).tobytes()); hd.update(dec(N9, P, loss).tobytes())
print('pkt', hp.hexdigest(), 'dec', hd.hexdigest())
