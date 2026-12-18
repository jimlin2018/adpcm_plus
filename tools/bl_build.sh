#!/bin/bash
# Third-party ADPCM baselines (host, offline). Sources in third_party/ (gitignored, see README):
#   third_party/g72x_sun/   Sun G.72x reference (unrestricted use)  -> libbl_g723.so, bl_g723_bench
#   third_party/adpcm_xq/   adpcm-xq (BSD-3-Clause)                 -> libbl_xq.so,   bl_xq_bench
#   third_party/qoa/        QOA (MIT)                               -> libbl_qoa.so,  bl_qoa_bench
#   out/build/bl/qoa5.h     QOA-5bit: patched copy of qoa.h (tools/bl_qoa5_patch.py) -> libbl_qoa5.so, bl_qoa5_bench
# Their own makefiles / build scripts are not used; everything is compiled here from outside their directories.
# Outputs go to out/build/bl/ (gitignored).
set -e
cd "$(dirname "$0")/.."
G=third_party/g72x_sun
X=third_party/adpcm_xq
Q=third_party/qoa
B=out/build/bl
for f in $G/g72x.c $G/g72x.h $G/g723_40.c $G/g711.c $X/adpcm-lib.c $X/adpcm-dns.c $X/adpcm-lib.h $Q/qoa.h; do
    [ -f "$f" ] || { echo "missing $f (see README)"; exit 2; }
    git check-ignore -q "$f" || { echo "$f is not gitignored, refusing to build"; exit 2; }
done
mkdir -p "$B"
CF="-O2 -fPIC -std=gnu99 -w"
# G.723 40 kbit/s
nice -n 19 gcc $CF -shared -I$G -o $B/libbl_g723.so codec/bl_g723.c $G/g72x.c $G/g723_40.c $G/g711.c
nice -n 19 gcc $CF -g -DBL_BENCH -I$G -o $B/bl_g723_bench codec/bl_g723.c $G/g72x.c $G/g723_40.c $G/g711.c
# adpcm-xq
nice -n 19 gcc $CF -shared -I$X -o $B/libbl_xq.so codec/bl_xq.c $X/adpcm-lib.c $X/adpcm-dns.c -lm
nice -n 19 gcc $CF -g -DBL_BENCH -I$X -o $B/bl_xq_bench codec/bl_xq.c $X/adpcm-lib.c $X/adpcm-dns.c -lm
# QOA (3 bit, unmodified header) and QOA-5bit (patched copy in the build dir)
nice -n 19 gcc $CF -shared -I$Q -o $B/libbl_qoa.so codec/bl_qoa.c
nice -n 19 gcc $CF -g -DBL_BENCH -I$Q -o $B/bl_qoa_bench codec/bl_qoa.c
PY=${PYTHON:-python3}
nice -n 19 timeout 60 $PY -I tools/bl_qoa5_patch.py $Q/qoa.h $B/qoa5.h
nice -n 19 gcc $CF -shared -DBL_QOA5 -I$B -o $B/libbl_qoa5.so codec/bl_qoa.c
nice -n 19 gcc $CF -g -DBL_BENCH -DBL_QOA5 -I$B -o $B/bl_qoa5_bench codec/bl_qoa.c
echo "built $B: libbl_g723.so libbl_xq.so libbl_qoa.so libbl_qoa5.so + *_bench"
