#!/bin/bash
# mk2.sh TAG: app_TAG (T1 on) + app_TAGoff (T1 off, same code) from out/v092, build both
P=/home/jim/nr_training/.venv/bin/python; cd /home/jim/adpcm_plus/out/lm20loc
timeout 600 nice -n 19 $P mkapp_t1.py $1 /home/jim/adpcm_plus/out/v092 "" | tail -1 || exit 1
timeout 600 nice -n 19 $P mkapp_t1.py ${1}off /home/jim/adpcm_plus/out/v092 "" | tail -1 || exit 1
sed -i 's/adp_enc_init(&enc);/adp_enc_init(\&enc); adp_enc_set_t1(\&enc, 0);/' app_${1}off/src/cyc_core.c; cp app_c1/src/cyc_ref.c app_${1}off/src/cyc_ref.c
bash build.sh $PWD/app_$1 hendrix_rxlm/nrf54lm20a/cpuapp $PWD/build_$1 > build_$1.log 2>&1
bash build.sh $PWD/app_${1}off hendrix_rxlm/nrf54lm20a/cpuapp $PWD/build_${1}off > build_${1}off.log 2>&1
grep -h RC= build_$1.log build_${1}off.log
