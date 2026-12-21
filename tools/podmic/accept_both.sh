#!/bin/bash
# acceptance (accept.py, segsnr/fwsnr +-0.1 dB, ViSQOL >= ref - 0.005) for both frames of a saved lib pair
# usage: accept_both.sh DIR   (DIR has lib144.so lib120.so) -> DIR/acc144.txt acc120.txt, DIR/acc.done
# reference model with FWD_INTERP=2 (LPC-domain subblock interpolation, the library since 0.7.2) unless set
D=$(realpath ${1:?dir}); A=/home/jim/adpcm_plus; cd $A/tools/podmic
FWD_INTERP=${FWD_INTERP:-2} ADP_PKT=144 timeout 3600 nice -n 19 /home/jim/nr_training/.venv/bin/python accept.py $A/out/podmic_v2/par_v2_w248.json $D/lib144.so > $D/acc144.txt 2>&1 &
FWD_INTERP=${FWD_INTERP:-2} ADP_PKT=120 timeout 3600 nice -n 19 /home/jim/nr_training/.venv/bin/python accept.py $A/out/podmic_opt/par_ol.json $D/lib120.so > $D/acc120.txt 2>&1 &
wait; grep -h ACCEPT $D/acc144.txt $D/acc120.txt > $D/acc.done
