import sys, os, ctypes as C, numpy as np, soundfile as sf
from pathlib import Path
R=Path('/home/jim/adpcm_plus'); sys.path.insert(0,str(R/'tools'))
import fwd_codec as F
FR=F.PKT; PKB={120:81,144:96}[FR]
par=F.load_params(Path(sys.argv[1])); libs=sys.argv[2:]
mat=R/'out/stage0/material/test'
CL=["voice_f_close","voice_m_close","voice_m_far","sibilant","office_rode","music_band","sweep"]
def snr(a,b): return 10*np.log10(np.sum(a**2)/np.sum((a-b)**2))
def runc(L,x):
    e=(C.c_uint8*4096)(); d=(C.c_uint8*4096)(); L.adp_enc_init(e); L.adp_dec_init(d)
    n=-(-len(x)//FR); xx=np.zeros(n*FR,np.float32); xx[:len(x)]=x; y=np.zeros(n*FR,np.float32)
    for p in range(n):
        b=np.zeros(PKB,np.uint8); o=np.zeros(FR,np.float32)
        L.adp_encode_f32(e, xx[p*FR:].ctypes.data, b.ctypes.data); L.adp_decode_f32(d, b.ctypes.data, o.ctypes.data); y[p*FR:(p+1)*FR]=o
    return y[:len(x)]
Ls=[C.CDLL(l) for l in libs]
for L in Ls:
    for f in ('adp_enc_init','adp_dec_init'): getattr(L,f).argtypes=[C.c_void_p]
    L.adp_encode_f32.argtypes=[C.c_void_p]*3; L.adp_decode_f32.argtypes=[C.c_void_p]*3
print("clip           ref    "+"  ".join(Path(l).stem for l in libs))
for c in CL:
    x,_=sf.read(mat/f'{c}.wav'); x=x.astype(np.float32).astype(np.float64)
    yr=F.run(x,par)['y']; r=snr(x,yr)
    print(f"{c:14s} {r:6.3f} "+"  ".join(f"{snr(x,runc(L,x))-r:+.3f}" for L in Ls), flush=True)
