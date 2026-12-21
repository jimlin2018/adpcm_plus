import sys, ctypes as C, numpy as np, soundfile as sf
from pathlib import Path
R=Path('/home/jim/adpcm_plus'); sys.path.insert(0,str(R/'tools'))
import fwd_codec as F
import os; FR=int(os.environ.get('ADP_PKT','120')); L=C.CDLL(f'/home/jim/adpcm_plus/out/podmic_opt/libpodmic{FR}.so'); PKB={120:81,144:96}[FR]
ENC=C.c_uint8*4096; DEC=C.c_uint8*4096
for fn in ('adp_enc_init','adp_dec_init'): getattr(L,fn).argtypes=[C.c_void_p]
L.adp_encode_f32.argtypes=[C.c_void_p,C.c_void_p,C.c_void_p]; L.adp_decode_f32.argtypes=[C.c_void_p,C.c_void_p,C.c_void_p]
L.adp_version.restype=C.c_char_p; print(L.adp_version().decode())
par=F.load_params(Path(sys.argv[1]))
def run_c(x, loss=None):
    e=ENC(); d=DEC(); L.adp_enc_init(e); L.adp_dec_init(d)
    n=-(-len(x)//FR); xx=np.zeros(n*FR,np.float32); xx[:len(x)]=x
    y=np.zeros(n*FR,np.float32); pk=np.zeros((n,PKB),np.uint8)
    for p in range(n):
        b=np.zeros(PKB,np.uint8); L.adp_encode_f32(e, xx[p*FR:].ctypes.data, b.ctypes.data); pk[p]=b
        o=np.zeros(FR,np.float32); L.adp_decode_f32(d, None if (loss is not None and loss[p]) else b.ctypes.data, o.ctypes.data); y[p*FR:(p+1)*FR]=o
    return y[:len(x)], pk
def snr(a,b): return 10*np.log10(np.sum(a**2)/(np.sum((a-b)**2)+1e-30))
mat=R/'out/stage0/material/test'
for c in ["voice_f_close","voice_m_close","voice_m_far","sibilant","office_rode","music_band","sweep"]:
    x,_=sf.read(mat/f'{c}.wav'); x=x.astype(np.float32).astype(np.float64)
    yr=F.run(x,par)['y']; yc,pk=run_c(x)
    # packet agreement vs reference encoder packets
    e=F.Codec(par,True); n=len(pk); same=0; bitdiff=0
    for p in range(n):
        b=np.frombuffer(e.enc(np.pad(x,(0,n*FR-len(x)))[p*FR:(p+1)*FR]),np.uint8)
        same+= np.array_equal(b,pk[p]); bitdiff+=np.unpackbits(b^pk[p]).sum()
    print(f"{c:14s} C-float vs double: output SNR {snr(yr,yc):6.1f} dB | packets identical {same}/{n} ({bitdiff} bits differ) | SNR vs input: C {snr(x,yc):5.1f} ref {snr(x,yr):5.1f}",flush=True)
print("--- decoder on reference packets; first divergence")
for c in ["voice_m_close","sweep","music_band"]:
    x,_=sf.read(mat/f'{c}.wav'); x=x.astype(np.float32).astype(np.float64)
    n=-(-len(x)//FR); xx=np.pad(x,(0,n*FR-len(x)))
    e=F.Codec(par,True); dr=F.Codec(par,False); d=DEC(); L.adp_dec_init(d)
    rng=np.random.default_rng(1); loss=rng.random(n)<0.02
    yr=[];yc=[]; pks=[]
    for p in range(n):
        b=e.enc(xx[p*FR:(p+1)*FR]); pks.append(np.frombuffer(b,np.uint8).copy())
        lost=loss[p]
        yr.append(dr.dec(None if lost else b))
        o=np.zeros(FR,np.float32); bb=np.frombuffer(b,np.uint8).copy()
        L.adp_decode_f32(d, None if lost else bb.ctypes.data, o.ctypes.data); yc.append(o.astype(np.float64))
    yr=np.concatenate(yr); yc=np.concatenate(yc)
    _,pk=run_c(x)
    first=next((p for p in range(n) if not np.array_equal(pk[p],pks[p])),None)
    print(f"{c:14s} C decoder vs double decoder on the same packets, 2% loss: SNR {snr(yr,yc):6.1f} dB, max abs err {np.max(np.abs(yr-yc)):.2e}; first differing encoder packet {first}")
