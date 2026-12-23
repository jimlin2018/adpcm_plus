#!/bin/bash
# recheck 2026-12-23: earlier "PASS" checks rerun with the fixed tools/ci scripts; exit code of each item to summary.txt
S=/tmp/claude-1000/s/336901485495/scratchpad; CI=/home/jim/adpcm_plus/tools/ci; O=/home/jim/adpcm_plus/out/recheck_1223
PY=/home/jim/nr_training/.venv/bin/python; W=$S/ciw; WD=$S/wt_deliver/deliver
cd $O; : > summary.txt
rec() { echo "$1 exit=$2 log=$O/$3" | tee -a $O/summary.txt; }
# 0.9.1 delivery folder = git v0.9 (include/src/test/SHA256SUMS) + the vector binaries (sha256-checked)
rm -rf d091 && mkdir d091 && cp -r $WD/podmic_adpcm_v0.9/{include,src,test} d091/ && cp -r $S/chk091/vectors d091/ && rm -f d091/test/adp_tool_* && rm -rf d091/test/build_*
(cd d091/vectors && sha256sum -c --quiet $WD/podmic_adpcm_v0.9/vectors/SHA256SUMS) > 091_vecsha.log 2>&1; rec "091 vectors sha256 vs git SHA256SUMS" $? 091_vecsha.log
# 0.9.0 reference line on the 52 files (host gcc -O2)
CFG="gcc:-O2" nice -n 19 timeout 1200 sh $CI/hashrun.sh /home/jim/adpcm_plus/out/noise09/v090final/podmic_adpcm_v2 $W $O/h090 > 090_hash.log 2>&1; rec "090 hash (ref for 091)" $? 090_hash.log
awk '{print $3,$4,$5,$6}' 090_hash.log | head -1 > ref090.txt
nice -n 19 timeout 2400 $CI/hostcheck.sh d091 $W ref090.txt > 091_hostcheck.log 2>&1; rec "091 hostcheck (make check, ASan/UBSan, hash == 0.9.0)" $? 091_hostcheck.log
nice -n 19 timeout 4000 $CI/ccheck.sh d091 $W ref090.txt > 091_ccheck.log 2>&1; rec "091 ccheck (2 images x 6, hash == 0.9.0)" $? 091_ccheck.log
# 0.9.1 vs 0.9.0 encoder packets, per-file digest, 52 files + all VCTK (as on 12-22)
cd /home/jim/adpcm_plus/out/lsfrep && rm -rf d091r && mkdir d091r && cp $WD/podmic_adpcm_v0.9/src/* d091r/ && ./mklib.sh d091r "" d091r > $O/091_lib.log 2>&1; rc=$?; rec "091 instrumented lib build" $rc 091_lib.log
for set in 52:fl52.txt vall:flvall.txt; do t=${set%%:*}; f=${set#*:}
  NOPATH=1 timeout 6000 nice -n 19 $PY lr_scan.py libs/d091r.so $O/scan${t}_d091r.json $f --procs 6 > $O/091_scan$t.log 2>&1; rec "091 scan $t" $? 091_scan$t.log
  $PY - res/scan${t}_base.json $O/scan${t}_d091r.json >> $O/091_scan$t.log 2>&1 <<'PYEOF'
import json, sys
a = json.load(open(sys.argv[1])); b = json.load(open(sys.argv[2]))
d = [k for k in a if k not in b or a[k]['digest'] != b[k]['digest']]
print('files', len(a), 'in new', len(b), 'different', len(d), d[:10]); sys.exit(1 if d or len(a) != len(b) else 0)
PYEOF
  rec "091 vs 090 packets $t (all identical)" $? 091_scan$t.log
done
cd $O
# 0.9.2-rc1
R=$WD/podmic_adpcm_v0.9.2-rc1; REF=/home/jim/adpcm_plus/out/v092/hash_ref.txt
nice -n 19 timeout 2400 $CI/hostcheck.sh $R $W $REF > 092_hostcheck.log 2>&1; rec "092rc1 hostcheck (make check, ASan/UBSan, hash_ref)" $? 092_hostcheck.log
nice -n 19 timeout 4000 $CI/ccheck.sh $R $W $REF > 092_ccheck.log 2>&1; rec "092rc1 ccheck (2 images x 6, hash_ref)" $? 092_ccheck.log
( set -e; cd /home/jim/adpcm_plus/out/v092
  for v in "v092:$R" "v091:$WD/podmic_adpcm_v0.9"; do n=${v%%:*}; d=${v#*:}
    gcc -O2 -std=c11 -ffp-contract=off -DADP_FRAME_NS=144 -shared -fPIC -I$d/include -I$d/src $d/src/podmic_adpcm.c $d/src/podmic_adpcm_tables_144.c -o libs/${n}_144.so -lm; done ) > 092_libs.log 2>&1; rec "libs v092 (rc1 src) + v091 (0.9.1 src) rebuilt" $? 092_libs.log
(cd /home/jim/adpcm_plus/out/v092 && nice -n 19 timeout 3000 $PY check1.py /home/jim/adpcm_plus/out/lsfrep/fl52.txt) > 092_check1.log 2>&1; rc=$?
grep -q "SUMMARY files 52 fail 0 " 092_check1.log && [ $rc = 0 ]; rec "092 check1 (T1 off == 091, 091 packets decode ==, 52 files)" $? 092_check1.log
(cd /home/jim/adpcm_plus/out/v092 && nice -n 19 timeout 3000 $PY hash.py) > 092_hashpy.log 2>&1; rc=$?
[ $rc = 0 ] && [ "$(head -1 092_hashpy.log)" = "$(head -1 $REF)" ]; rec "092 hash.py == hash_ref" $? 092_hashpy.log
# step 2: 14 signals vs 0.9.1
(cd /home/jim/adpcm_plus/out/v092 && nice -n 19 timeout 1500 $PY idle_cmp.py) > 092_idle.log 2>&1; rc=$?
grep -q "SUMMARY signals 14 differ 0" 092_idle.log && [ $rc = 0 ]; rec "092 step2 14 signals identical to 091" $? 092_idle.log
echo DONE >> summary.txt
