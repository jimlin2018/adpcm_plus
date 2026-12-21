"""Frame format v2 (144 samples, 3 ms, 96 B, no flag bit, 33 LSF bits): train + compare with the 120 version.
usage: ADP_PKT=144 python v2.py train   -> par_v2_w{240,248}.json (+ bit position choice)
       python v2.py eval NAME PKT PAR   -> res_NAME.json"""
import os, sys, json, numpy as np, soundfile as sf
from pathlib import Path
R = Path('/home/jim/adpcm_plus'); sys.path.insert(0, str(R / 'tools'))
OUT = R / 'out/podmic_v2'; MAT = R / 'out/stage0/material'
CL = ["voice_f_close", "voice_m_close", "voice_m_far", "sibilant", "office_rode", "music_band", "sweep"]

def train():
    import fwd_codec as F, ref_codec
    assert F.PKT == 144
    base = F.load_params(R / 'out/podmic_opt/par_ol.json')
    xs = [sf.read(f)[0] for f in sorted((MAT / 'train').glob('*.wav'))]
    log = {}
    for W in (240, 248):
        par = {**base, "sf_len": 48, "win_rise": W, "sf_search": 0, "conceal_full": 144}
        L, _ = F.collect(xs, par)
        mean = L.mean(0); b0 = list(base["lsf_bits"])
        def mse(bits):
            t = 0.0
            for i in range(12):
                v = L[:, i] - mean[i]; c = F.lloyd_1d(v, 1 << bits[i])
                t += np.mean((v - c[np.argmin(np.abs(c[None, :] - v[:, None]), 1)]) ** 2)
            return t
        m0 = mse(b0); cand = {}
        for k in range(12):
            b = b0.copy(); b[k] += 1; cand[k] = mse(b)
        k = min(cand, key=cand.get); bits = b0.copy(); bits[k] += 1
        log[W] = {"mse32": m0, "mse33": cand, "extra_bit_at": k}
        par["lsf_bits"] = bits
        par.update(F.train_lsf(L, par, beta_grid=(0.0,)))
        for _ in range(2):
            _, u = F.collect(xs, par)
            lev, thr = ref_codec.lloyd_max(u, np.array(par['lev']))
            par['lev'], par['thr'] = lev.tolist(), thr.tolist()
        par["note"] = f"frame v2: 144 samples, sf 3x48, window rise {W}/288, LSF 33 bit (+1 at {k}), no flag, OL sf"
        (OUT / f'par_v2_w{W}.json').write_text(json.dumps(par))
        print(W, log[W], "bytes", F.packet_bytes(par), flush=True)
    (OUT / 'train_log.json').write_text(json.dumps(log, indent=1))

def ev(name, par_path):
    import fwd_codec as F, metrics as M
    from step1r_sweep import metrics, visq
    par = F.load_params(Path(par_path)); P = F.PKT
    res = {"pkt": P, "bytes": F.packet_bytes(par), "clips": {}}
    for c in CL:
        x, _ = sf.read(MAT / 'test' / f'{c}.wav')
        r0 = F.run(x, par); y0 = r0["y"]
        d = {"lossless": metrics(x, y0)}
        npk = -(-len(x) // P)
        loss = M.loss_pattern(npk, 0.01, np.random.default_rng(101))
        r1 = F.run(x, par, loss=loss); y1 = r1["y"][:len(x)]
        d["loss1"] = {"lost": int(loss.sum()), "snr": float(M.snr(x, y1)), "visqol": visq(x, y1)}
        rec = []
        for p in np.linspace(npk * 0.1, npk * 0.9, 20).astype(int):
            l = np.zeros(npk, bool); l[p] = True
            r = F.run(x, par, loss=l)
            rec += [v["rec_ms"] for v in M.recovery(r["y"], r["y0"], l, P, max_s=2.0)]
        got = [v for v in rec if v is not None]
        d["rec40"] = {"median": float(np.median(got)) if got else None, "p90": float(np.percentile(got, 90)) if got else None,
                      "max": float(max(got)) if got else None, "not_rec": int(sum(v is None for v in rec))}
        res["clips"][c] = d
        print(name, c, d["lossless"]["snr"], d["lossless"]["visqol"], d["loss1"], d["rec40"], flush=True)
    (OUT / f'res_{name}.json').write_text(json.dumps(res, indent=1))

if __name__ == '__main__':
    if sys.argv[1] == 'train': train()
    else: ev(sys.argv[2], sys.argv[3])
