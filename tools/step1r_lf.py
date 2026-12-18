import sys, numpy as np, soundfile as sf
from pathlib import Path
R=Path('/home/jim/adpcm_plus'); sys.path.insert(0,str(R/'tools'))
import fwd_codec as F
mat=R/'out/stage0/material/test'
par=F.load_params(R/'out/ref/fwdF_o12_g098.json')
x,_=sf.read(mat/'sweep.wav'); print('sweep len s',len(x)/48000)
# instantaneous freq of sweep per 100 ms
for t in np.arange(0,len(x)/48000,0.5):
    s=x[int(t*48000):int(t*48000)+4800]
    if len(s)<4800: break
    S=np.abs(np.fft.rfft(s*np.hanning(len(s)))); print(f'{t:.1f}s f={np.argmax(S)*10:.0f}Hz lvl={10*np.log10(np.mean(s**2)+1e-20):.1f}',end='; ')
print()
for hp in (20.0,0.0):
    y=F.run(x,{**par,'hpf_hz':hp})['y']
    out=[]
    for t in np.arange(0,len(x)/48000-0.1,0.5):
        a,b=int(t*48000),int(t*48000)+4800
        e=x[a:b]-y[a:b]; out.append(f'{t:.1f}:{10*np.log10(np.sum(x[a:b]**2)/(np.sum(e**2)+1e-20)):.0f}')
    print('hp',hp,'SNR per 100ms window at t:',' '.join(out))
# LF gain: voice clips, band gain of output vs input, hp20 vs hp0, and the analytic 1-pole HP
f=np.array([30,40,50,60,80,100,120,200])
print('analytic 20 Hz 1-pole HP gain dB',np.round(-10*np.log10(1+(20/f)**2),2),'phase deg',np.round(np.degrees(np.arctan(20/f)),1))
for c in ['voice_m_close','voice_f_close','music_band']:
    x,_=sf.read(mat/f'{c}.wav')
    for hp in (20.0,0.0):
        y=F.run(x,{**par,'hpf_hz':hp})['y']
        X=np.fft.rfft(x);Y=np.fft.rfft(y);fr=np.fft.rfftfreq(len(x),1/48000)
        g=[10*np.log10(np.sum(np.abs(Y[(fr>=lo)&(fr<hi)])**2)/np.sum(np.abs(X[(fr>=lo)&(fr<hi)])**2)) for lo,hi in [(20,40),(40,60),(60,80),(80,120),(120,250),(250,1000)]]
        print(c,'hp',hp,'band gain dB 20-40/40-60/60-80/80-120/120-250/250-1k:',np.round(g,2))
