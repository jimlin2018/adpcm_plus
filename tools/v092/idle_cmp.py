"""0.9.2 step 2: digital silence / noise floor / 录音A / 录音B / voice pauses, 0.9.1 vs 0.9.2 (T1 on).
Same signals as out/idle08/idle.py (seed 20261222, Tx 75 Hz HP). Packets and decoded output compared bit for bit;
any differing signal gets out/err/SNR from idle.measure."""
import sys, ctypes as C, numpy as np
sys.argv = ['idle'] ; sys.path.insert(0, '/home/jim/adpcm_plus/out/idle08')
import idle as I
from scipy.signal import lfilter
def lib(p):
    L = C.CDLL(p)
    for f in ('adp_enc_init', 'adp_dec_init'): getattr(L, f).argtypes = [C.c_void_p]
    L.adp_encode_f32.argtypes = [C.c_void_p] * 3; L.adp_decode_f32.argtypes = [C.c_void_p] * 3
    def run(x):
        FR = 144; n = -(-len(x) // FR); xx = np.zeros(n * FR, np.float32); xx[:len(x)] = x
        e = (C.c_uint8 * 16384)(); d = (C.c_uint8 * 16384)(); L.adp_enc_init(e); L.adp_dec_init(d)
        P = np.zeros((n, 87), np.uint8); y = np.zeros(n * FR, np.float32)
        for p in range(n):
            b = np.zeros(87, np.uint8); L.adp_encode_f32(e, xx[p * FR:].ctypes.data, b.ctypes.data); P[p] = b
            L.adp_decode_f32(d, b.ctypes.data, y[p * FR:].ctypes.data)
        return P, y[:len(x)].astype(np.float64)
    return run
A, B = lib('libs/v091_144.so'), lib('libs/v092_144.so')
rng = np.random.default_rng(20261222); SR = 48000; n = 10 * SR; sig = {"silence": np.zeros(n)}
for kind in ("white", "pink"):
    base = rng.standard_normal(n) if kind == "white" else I.pink(n, rng)
    base = lfilter(*I.HP, base); base /= np.sqrt(np.mean(base[SR // 2:] ** 2))
    for lv in (-90, -80, -70, -60): sig[f"{kind}_{lv}"] = base * 10 ** (lv / 20)
for tag, (x, k) in I.load_src().items(): sig[I.LABEL.get(tag, tag) + "_full"] = x
diff = 0
for name, x in sig.items():
    pa, ya = A(x); pb, yb = B(x)
    esc = int(((pb[:, 6].astype(int) | (pb[:, 7].astype(int) & 1) << 8) >= 506).sum())
    same = np.array_equal(pa, pb) and np.array_equal(ya, yb)
    line = f"{name:22s} frames {len(pa):6d} T1 {esc:4d} identical {same}"
    if not same:
        diff += 1; ma, mb = I.measure(x, ya, 0), I.measure(x, yb, 0)
        line += f"  SNR {ma['snr']:.2f} -> {mb['snr']:.2f}  err {ma['err_db']:.1f} -> {mb['err_db']:.1f}"
    print(line, flush=True)
print("SUMMARY signals", len(sig), "differ", diff)
