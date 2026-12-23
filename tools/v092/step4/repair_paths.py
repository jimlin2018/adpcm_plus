import sys, ctypes as C, numpy as np, soundfile as sf
L = C.CDLL(sys.argv[1]); FR = 144
L.adp_enc_init.argtypes = [C.c_void_p]; L.adp_encode_f32.argtypes = [C.c_void_p] * 3
g = (C.c_int * 16).in_dll(L, 'g_c')
files = [l.split(None, 1) for l in open(sys.argv[2]).read().splitlines()][::int(sys.argv[3])]
fr = 0; paths = {}
for tag, path in files:
    x = sf.read(path.strip(), dtype='float32')[0]; x = x[:, 0] if x.ndim > 1 else x
    n = len(x) // FR; e = (C.c_uint8 * 16384)(); L.adp_enc_init(e); xx = np.ascontiguousarray(x[:n * FR]); b = np.zeros(96, np.uint8)
    for p in range(n):
        before = list(g)
        L.adp_encode_f32(e, xx[p * FR:].ctypes.data, b.ctypes.data)
        d = tuple(i for i in range(16) if g[i] != before[i])
        if d: paths[d] = paths.get(d, 0) + 1
    fr += n
names = ['L1sign', 'L1order', '-', '-', 'L2ok', 'L2count', 'L2order', 'L3ok', 'L3count', 'L3order', 'grid', 'gridscan']
print('files', len(files), 'frames', fr)
for d, c in sorted(paths.items(), key=lambda t: -t[1]): print(c, '+'.join(names[i] for i in d))
