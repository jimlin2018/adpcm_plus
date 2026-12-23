"""mkin.py FILELIST WORKDIR: make the bit-compare inputs. FILELIST lines are 'KEY PATH' (any audio file soundfile
reads; first channel used). Writes WORKDIR/in/KEY.f32 (float32, native endian) and WORKDIR/list.txt (keys in order).
The inputs are local data: never commit WORKDIR."""
import os, sys, numpy as np, soundfile as sf
fl, w = sys.argv[1], sys.argv[2]
os.makedirs(f'{w}/in', exist_ok=True); keys = []
for line in open(fl).read().splitlines():
    if not line.strip(): continue
    k, p = line.split(None, 1)
    x = sf.read(p.strip(), dtype='float64')[0]; x = x[:, 0] if x.ndim > 1 else x
    x.astype(np.float32).tofile(f'{w}/in/{k}.f32'); keys.append(k)
open(f'{w}/list.txt', 'w').write('\n'.join(keys) + '\n'); print(len(keys), 'inputs in', w)
