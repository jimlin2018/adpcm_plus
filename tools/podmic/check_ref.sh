#!/bin/bash
# Reference checks of deliver/podmic_adpcm_v2 for both frames: host libs (mklib), encoder SNR delta vs the
# double reference (snr_delta.py, the +-0.1 dB rule) and decoder agreement (cmp_ref.py, >= 80 dB).
# usage: check_ref.sh TAG   -> out/podmic_opt/TAG/{snr_144,snr_120,cmp_144,cmp_120}.txt
set -e
TAG=${1:?tag}
A=/home/jim/adpcm_plus; O=$A/out/podmic_opt/$TAG; mkdir -p $O
bash $A/tools/podmic/mklib.sh
cd $A
for f in 144 120; do
  P=$([ $f = 144 ] && echo out/podmic_v2/par_v2_w248.json || echo out/podmic_opt/par_ol.json)
  cp out/podmic_opt/libpodmic$f.so $O/lib_${TAG}_$f.so
  ADP_PKT=$f timeout 1800 nice -n 19 /home/jim/nr_training/.venv/bin/python tools/podmic/snr_delta.py $P $O/lib_${TAG}_$f.so > $O/snr_$f.txt 2>&1 &
  ADP_PKT=$f timeout 1800 nice -n 19 /home/jim/nr_training/.venv/bin/python tools/podmic/cmp_ref.py $P > $O/cmp_$f.txt 2>&1 &
done
wait
for f in 144 120; do echo "== frame $f"; cat $O/snr_$f.txt; tail -n 12 $O/cmp_$f.txt; done
