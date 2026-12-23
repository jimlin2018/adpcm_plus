"""v092 step-1 checks: (a) T1 off == 0.9.1 packets + output; (b) v092 decoder on 0.9.1 packets == 0.9.1 decoder
(with losses); (c) T1 on: which files / frames change, T1 frame count."""
import sys, ctypes as C, numpy as np, soundfile as sf
FR = 144; PK = 87
def lib(p):
    L = C.CDLL(p)
    for f in ('adp_enc_init', 'adp_dec_init'): getattr(L, f).argtypes = [C.c_void_p]
    L.adp_encode_f32.argtypes = [C.c_void_p] * 3; L.adp_decode_f32.argtypes = [C.c_void_p] * 3
    return L
N9, O9 = lib('libs/v092_144.so'), lib('libs/v091_144.so'); N9.adp_enc_set_t1.argtypes = [C.c_void_p, C.c_int]
def enc(L, x, t1=None):
    n = len(x) // FR; e = (C.c_uint8 * 16384)(); L.adp_enc_init(e)
    if t1 is not None: L.adp_enc_set_t1(e, t1)
    P = np.zeros((n, PK), np.uint8); xx = np.ascontiguousarray(x[:n * FR], np.float32)
    for p in range(n):
        b = np.zeros(PK, np.uint8); L.adp_encode_f32(e, xx[p * FR:].ctypes.data, b.ctypes.data); P[p] = b
    return P
def dec(L, P, loss=()):
    d = (C.c_uint8 * 16384)(); L.adp_dec_init(d); y = np.zeros((len(P), FR), np.float32)
    for p in range(len(P)):
        o = np.zeros(FR, np.float32); b = np.ascontiguousarray(P[p])
        L.adp_decode_f32(d, None if p in loss else b.ctypes.data, o.ctypes.data); y[p] = o
    return y
files = [l.split(None, 1) for l in open(sys.argv[1]).read().splitlines()]
bad = 0; tot_t1 = 0; ch = []
for tag, path in files:
    x = sf.read(path.strip(), dtype='float64')[0]; x = x[:, 0] if x.ndim > 1 else x; x = x.astype(np.float32)
    p91 = enc(O9, x); poff = enc(N9, x, 0); pon = enc(N9, x)
    loss = set(range(7, len(p91), 37)) | set(range(100, len(p91), 211)) | set(range(101, len(p91), 211))
    a = np.array_equal(p91, poff) and np.array_equal(dec(O9, p91), dec(N9, poff))
    b = np.array_equal(dec(O9, p91, loss), dec(N9, p91, loss))
    esc = ((pon[:, 6].astype(int) | (pon[:, 7].astype(int) & 1) << 8) >= 506)
    nd = int((pon != p91).any(1).sum()); tot_t1 += int(esc.sum())
    if not (a and b): bad += 1
    if nd: ch.append(f'{tag}: T1 {int(esc.sum())} changed {nd}')
    print(f'{tag:28s} off==091 {a} dec091pk {b} T1 {int(esc.sum())} changed {nd}', flush=True)
print('SUMMARY files', len(files), 'fail', bad, 'T1 frames', tot_t1); print('\n'.join(ch))
