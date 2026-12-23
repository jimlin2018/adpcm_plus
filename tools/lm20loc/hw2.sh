#!/bin/bash
# hw2.sh TAG RUN: measure app_TAG and app_TAGoff on B559, compare with c1_r3
P=/home/jim/nr_training/.venv/bin/python; cd /home/jim/adpcm_plus/out/lm20loc
for v in $1 ${1}off; do bash hwb.sh build_$v hw/${v}_$2 2>&1 | grep -E "flash start|status"; echo "$v PASS $(grep -c ,PASS hw/${v}_$2.txt) FAIL/INV $(grep -cE 'FAIL|INVALID' hw/${v}_$2.txt)"; grep "CYC,worst" hw/${v}_$2.txt | cut -d, -f3-9; done
echo "== T1 on vs off (same code)"; timeout 60 $P cmpfr.py hw/${1}off_$2.txt hw/${1}_$2.txt
echo "== T1 on vs 0.9.1"; timeout 60 $P cmpfr.py hw/c1_r3.txt hw/${1}_$2.txt | grep worst
echo "== T1 off vs 0.9.1"; timeout 60 $P cmpfr.py hw/c1_r3.txt hw/${1}off_$2.txt | grep worst
