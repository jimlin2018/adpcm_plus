"""Acceptance of a C library build against the double reference (rule from 2026-12-21):
segmental SNR (and fwSNRseg) within +-0.1 dB and ViSQOL not below the reference by more than 0.005,
per clip; whole-clip SNR is listed for information only.
usage: ADP_PKT=144|120 python accept.py PAR.json LIB.so [LIB2.so ...]
Last line per lib: ACCEPT <lib> PASS|FAIL (worst segsnr / fwsnr delta, worst visqol delta)."""
import sys, ctypes as C, numpy as np, soundfile as sf
from pathlib import Path
R = Path('/home/jim/adpcm_plus'); sys.path.insert(0, str(R / 'tools'))
import fwd_codec as F, metrics as M
from step1r_sweep import fwsnr, visq
FR = F.PKT; PKB = {120: 81, 144: 96}[FR]
par = F.load_params(Path(sys.argv[1])); libs = sys.argv[2:]
mat = R / 'out/stage0/material/test'
CL = ["voice_f_close", "voice_m_close", "voice_m_far", "sibilant", "office_rode", "music_band", "sweep"]


def runc(L, x):
    e = (C.c_uint8 * 8192)(); d = (C.c_uint8 * 8192)(); L.adp_enc_init(e); L.adp_dec_init(d)
    n = -(-len(x) // FR); xx = np.zeros(n * FR, np.float32); xx[:len(x)] = x; y = np.zeros(n * FR, np.float32)
    for p in range(n):
        b = np.zeros(PKB, np.uint8); o = np.zeros(FR, np.float32)
        L.adp_encode_f32(e, xx[p * FR:].ctypes.data, b.ctypes.data); L.adp_decode_f32(d, b.ctypes.data, o.ctypes.data)
        y[p * FR:(p + 1) * FR] = o
    return y[:len(x)].astype(np.float64)


def met(x, y):
    return {"snr": float(M.snr(x, y)), "seg": float(M.segsnr(x, y)), "fw": float(fwsnr(x, y)), "vq": float(visq(x, y))}


Ls = [C.CDLL(l) for l in libs]
for L in Ls:
    for f in ('adp_enc_init', 'adp_dec_init'):
        getattr(L, f).argtypes = [C.c_void_p]
    L.adp_encode_f32.argtypes = [C.c_void_p] * 3; L.adp_decode_f32.argtypes = [C.c_void_p] * 3
ref = {}
for c in CL:
    x, _ = sf.read(mat / f'{c}.wav'); x = x.astype(np.float32).astype(np.float64)
    ref[c] = (x, met(x, F.run(x, par)['y'][:len(x)]))
for name, L in zip(libs, Ls):
    print(f"== {Path(name).name} (frame {FR}); deltas lib - reference")
    print(f"{'clip':14s} {'ref seg':>7s} {'ref vq':>7s} {'d snr':>7s} {'d seg':>7s} {'d fw':>7s} {'d vq':>7s}")
    ws, wf, wv = 0.0, 0.0, 0.0
    for c in CL:
        x, r = ref[c]; m = met(x, runc(L, x))
        d = {k: m[k] - r[k] for k in m}
        ws = max(ws, abs(d["seg"])); wf = max(wf, abs(d["fw"])); wv = min(wv, d["vq"])
        print(f"{c:14s} {r['seg']:7.3f} {r['vq']:7.4f} {d['snr']:+7.3f} {d['seg']:+7.3f} {d['fw']:+7.3f} {d['vq']:+7.4f}", flush=True)
    ok = ws <= 0.1 and wf <= 0.1 and wv >= -0.005
    print(f"ACCEPT {Path(name).name} {'PASS' if ok else 'FAIL'} (max |d seg| {ws:.3f}, max |d fw| {wf:.3f}, min d vq {wv:+.4f})", flush=True)
