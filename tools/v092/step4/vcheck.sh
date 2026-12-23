#!/bin/bash
# vcheck.sh V: variant V (out/v092x/V) bit-exact on the host: 52-file hash == hash_ref (gcc -O2), check-cc (144 + 120 vectors)
# inputs: $K/ciw, made with: python3 /home/jim/adpcm_plus/tools/ci/mkin.py /home/jim/adpcm_plus/out/lsfrep/fl52.txt $K/ciw
V=$1; X=/home/jim/adpcm_plus/out/v092x; K=/home/jim/adpcm_plus/out/keep_1223; T=${VTMP:-$K/tmp}; R=$K/deliver_v0.9.2-rc1_local
mkdir -p $T
CFG="gcc:-O2" nice -n 19 timeout 900 sh /home/jim/adpcm_plus/tools/ci/hashrun.sh $X/$V $K/ciw $T/hr_$V /home/jim/adpcm_plus/out/v092/hash_ref.txt > $X/hash_$V.log 2>&1; h=$?
D=$T/dv_$V.$(date +%H%M%S); cp -r $R $D && cp $X/$V/src/podmic_adpcm.c $D/src/ && (cd $D/test && make -s clean && nice -n 19 timeout 900 make -s check-cc > $X/cc_$V.log 2>&1); c=$?
echo "$V hash rc=$h check-cc rc=$c"; [ $h = 0 ] && [ $c = 0 ]
