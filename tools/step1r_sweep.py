"""Step 1 rework (Jim 12-18): NF gamma/tilt sweep with HPF variants; residual table re-trained per variant
(2 x collect + Lloyd-Max on the train split). Metrics on the 7 blind-pack clips (full test clips)."""
import sys, json, numpy as np, soundfile as sf, tempfile
from pathlib import Path
from multiprocessing import Pool
R = Path('/home/jim/adpcm_plus'); sys.path.insert(0, str(R / 'tools'))
import fwd_codec as F, metrics as M, ref_codec
from visqol_scores import score as vq
OUT = R / 'out/step1r'
MAT = R / 'out/stage0/material'
CL = ["voice_f_close", "voice_m_close", "voice_m_far", "sibilant", "office_rode", "music_band", "sweep"]
SR = 48000

def lpc(x, p=16):
    r = np.array([np.dot(x[:len(x) - k], x[k:]) for k in range(p + 1)]); r[0] *= 1.0001
    if r[0] <= 1e-12: return None
    a = np.zeros(p); e = r[0]
    for i in range(p):
        k = (r[i + 1] - np.dot(a[:i], r[i:0:-1])) / e
        a[:i] = a[:i] - k * a[:i][::-1]; a[i] = k; e *= 1 - k * k
    return a  # A(z) = 1 - sum a z^-k

def wsnr(x, y, n=960, g1=0.92, g2=0.6):
    """perceptually weighted segmental SNR: W = A(z/g1)/A(z/g2) from the ORIGINAL's 16th-order LPC per 20 ms
    (Hann 40 ms analysis); both x and the error filtered with the same W; frames < -50 dB skipped; clip [-10, 60]."""
    from scipy.signal import lfilter
    e = x - y; out = []
    zi1 = zi2 = None
    for i in range(n, len(x) - 2 * n, n):
        seg = x[i - n // 2:i + n + n // 2] * np.hanning(2 * n)
        a = lpc(seg)
        if a is None or 10 * np.log10(np.mean(x[i:i + n] ** 2) + 1e-20) < -50: continue
        k = np.arange(1, 17)
        num = np.concatenate([[1], -a * g1 ** k]); den = np.concatenate([[1], -a * g2 ** k])
        # filter with 160 samples of lead-in for state
        xs = lfilter(num, den, x[i - 160:i + n])[160:]; es = lfilter(num, den, e[i - 160:i + n])[160:]
        out.append(np.clip(10 * np.log10(np.sum(xs ** 2) / (np.sum(es ** 2) + 1e-20)), -10, 60))
    return float(np.mean(out))

def fwsnr(x, y, nfft=1440, hop=360):
    """frequency-weighted segmental SNR (Hu & Loizou 2008 style): 25 Bark bands, magnitude spectra, weight |X|^0.2,
    per-band SNR clipped [-10, 35]"""
    w = np.hanning(nfft); f = np.fft.rfftfreq(nfft, 1 / SR)
    bark = 13 * np.arctan(0.00076 * f) + 3.5 * np.arctan((f / 7500) ** 2)
    edges = np.linspace(0, bark.max(), 26); band = np.clip(np.searchsorted(edges, bark, side='right') - 1, 0, 24)
    res = []
    for i in range(0, len(x) - nfft, hop):
        X = np.abs(np.fft.rfft(x[i:i + nfft] * w)); Y = np.abs(np.fft.rfft(y[i:i + nfft] * w))
        if 10 * np.log10(np.mean(x[i:i + nfft] ** 2) + 1e-20) < -50: continue
        Xb = np.bincount(band, X ** 2, 25); Db = np.bincount(band, (X - Y) ** 2, 25)
        Wb = np.sqrt(Xb) ** 0.2
        s = np.clip(10 * np.log10(Xb / (Db + 1e-20) + 1e-20), -10, 35)
        res.append(np.sum(Wb * s) / np.sum(Wb))
    return float(np.mean(res))

def visq(x, y):
    with tempfile.TemporaryDirectory() as t:
        a, b = Path(t) / 'r.wav', Path(t) / 'd.wav'
        sf.write(a, x.astype(np.float32), SR, subtype='FLOAT'); sf.write(b, np.clip(y, -1, 1).astype(np.float32), SR, subtype='FLOAT')
        return vq(R / 'out/visqol/bin', a, b)

def metrics(x, y):
    y = y[:len(x)]
    return {"snr": float(M.snr(x, y)), "segsnr": float(M.segsnr(x, y)), "wsnr": wsnr(x, y), "fwsnr": fwsnr(x, y), "visqol": visq(x, y)}

def train_lev(par):
    xs = [sf.read(f)[0] for f in sorted((MAT / 'train').glob('*.wav'))]
    for _ in range(2):
        _, u = F.collect(xs, par)
        lev, thr = ref_codec.lloyd_max(u, np.array(par['lev']))
        par['lev'], par['thr'] = lev.tolist(), thr.tolist()
    return par

def job(v):
    name, ov, retrain = v
    pf = OUT / 'par' / f'{name}.json'
    base = F.load_params(R / 'out/ref/fwdF_o12_g098.json')
    par = {**base, **ov}
    if retrain: par = train_lev(par)
    pf.write_text(json.dumps(par))
    res = {}
    for c in CL:
        x, _ = sf.read(MAT / 'test' / f'{c}.wav')
        y = F.run(x, par)['y']
        (OUT / 'wav' / name).mkdir(parents=True, exist_ok=True)
        sf.write(OUT / 'wav' / name / f'{c}.wav', y.astype(np.float32), SR, subtype='FLOAT')
        res[c] = metrics(x, y)
    (OUT / 'res' / f'{name}.json').write_text(json.dumps(res))
    print('done', name, flush=True)
    return name

def base_job(v):
    name, d = v
    res = {}
    for c in CL:
        x, _ = sf.read(MAT / 'test' / f'{c}.wav'); y, _ = sf.read(d / f'{c}.wav')
        res[c] = metrics(x, y)
    (OUT / 'res' / f'{name}.json').write_text(json.dumps(res)); print('done', name, flush=True)

if __name__ == '__main__':
    for d in ('par', 'res', 'wav'): (OUT / d).mkdir(exist_ok=True)
    V = [("final_hp20", {}, False), ("final_hp0_oldlev", {"hpf_hz": 0.0}, False), ("nfoff_hp0", {"hpf_hz": 0.0, "nf_on": 0}, True),
         ("g092_t05_hp20", {}, True)]
    for g in (0.92, 0.9, 0.75, 0.6, 0.0):
        for t in (0.5, 0.25, 0.0):
            V.append((f"g{int(round(g*100)):03d}_t{int(t*100):02d}_hp0", {"hpf_hz": 0.0, "nf_g1": g, "nf_tilt": t}, True))
    B = [("wgo2_5bit", R / 'out/stage0/run2/wav/wgo2_5bit'), ("adpcm_xq_5bit_la3", R / 'out/bl/xq5_d3/wav')]
    with Pool(7) as p:
        a = p.map_async(base_job, B, chunksize=1)
        p.map(job, V, chunksize=1); a.get()
    open(OUT / 'sweep.done', 'w').write('ok\n')
