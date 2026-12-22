#!/bin/bash
# podmic_adpcm v2 tree: host make check (both frames), pv_data for FRAME (env, default 144), build bench_podmic,
# flash the H20 DK (bench_dk.py: J-Link/FICR checks, app core only), RTT; prints the last report.
# usage: FRAME=144 run_dk2.sh TAG [extra cmake args]
set -e
TAG=${1:?tag}; shift
FRAME=${FRAME:-144}; PB=${PB:-$([ $FRAME = 144 ] && echo 87 || echo 81)}
A=/home/jim/adpcm_plus; L=${LIBDIR:-$A/deliver/podmic_adpcm_v2}; O=$A/out/podmic_opt/$TAG
mkdir -p $O
cd $L/test && make -s all && timeout 300 make -s check > $O/check.txt 2>&1; echo "host PASS count: $(grep -c '^PASS' $O/check.txt) / 8"
T=$L/test/adp_tool_$FRAME
cd $A
S=$O; head -c $((200*PB)) $L/vectors/f$FRAME/v1_speechlike.adp > $S/p200.adp
python3 -c "
l=[0]*200
for i in [20,150]+list(range(50,53))+list(range(100,109)): l[i]=1
open('$S/l200.txt','w').write(''.join(f'{v}\n' for v in l))"
$T dec $S/p200.adp $S/d200.wav >/dev/null
$T dec $S/p200.adp $S/d200l.wav $S/l200.txt >/dev/null
python3 - <<PY
import wave, numpy as np
def wav(fn):
    w=wave.open(fn); return np.frombuffer(w.readframes(w.getnframes()),'<i2')
NP=200; F=$FRAME
x=wav('$L/vectors/in/v1_speechlike.wav')[:NP*F]; y=wav('$S/d200.wav'); yl=wav('$S/d200l.wav')
pk=np.fromfile('$S/p200.adp',np.uint8)
loss=[int(c) for c in open('$S/l200.txt').read().split()]
def arr(n,t,a): return f"const {t} {n}[{len(a)}] = {{ {', '.join(str(int(v)) for v in a)} }};\n"
with open('$A/build/podmic/pv_data.c','w') as f:
    f.write("/* first %d packets of vectors/f%d/v1_speechlike + loss pattern (generated) */\n#include <stdint.h>\nconst int pv_npk = %d;\n"%(NP,F,NP))
    for a in [("pv_in","int16_t",x),("pv_pkt","uint8_t",pk),("pv_dec","int16_t",y),("pv_dec_loss","int16_t",yl),("pv_loss","uint8_t",loss)]: f.write(arr(*a))
PY
bash $A/bench_podmic/build_dk.sh -DFRAME=$FRAME -DLIBDIR=$L "$@" > $O/build.log 2>&1; grep -q "RC=0" $O/build.log || { echo BUILD FAIL; grep -E "error|Error" $O/build.log | head -20; exit 1; }
H=$A/build/podmic_dk/zephyr/zephyr.hex
echo "flash $(date '+%F %T') $(sha256sum $H | cut -c1-16) frame $FRAME" | tee $O/flash.txt
timeout 300 python3 $A/tools/bench_dk.py flash $H > $O/flash.log 2>&1 || { echo FLASH FAIL; tail -20 $O/flash.log; exit 1; }
timeout 120 python3 $A/tools/bench_dk.py rtt $A/build/podmic_dk/zephyr/zephyr.elf 15 $O/rtt.txt > $O/rtt.log 2>&1 || true
awk "/BENCH,lib/{buf=\"\"} {buf=buf \$0 \"\\n\"} END{printf \"%s\", buf}" $O/rtt.txt | grep BENCH
