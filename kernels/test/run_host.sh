#!/bin/bash
# PC unit tests of the fixed-point kernels (C path). Output: build/kernels/ (gitignored):
#   kq_test           test binary
#   kq_golden.h       golden suite CRCs for the target bench (bench_kernels/)
#   accuracy.txt      accuracy vs double
#   kqd_golden.h      golden decoder-core suite CRCs (bench_dec/)
set -e
cd "$(dirname "$0")/../.."
B=build/kernels
mkdir -p $B
CF="-std=gnu11 -Wall -Wextra -Wno-unused-function -Ikernels"
for O in -O0 -O2 -O3; do
  timeout 300 nice -n 19 gcc $CF $O -fsanitize=undefined -fno-sanitize-recover=undefined -DKQ_PREFIX=kqc_ \
      -o $B/kq_test$O kernels/test/kq_test.c kernels/kq.c kernels/kq_suite.c kernels/kq_tables.c -lm
done
timeout 600 nice -n 19 $B/kq_test-O2 $B/kq_golden.h $B/accuracy.txt | tee $B/host_O2.txt
# same CRCs at -O0 / -O3 (and with UBSan in all builds)
for O in -O0 -O3; do
  timeout 600 nice -n 19 $B/kq_test$O > $B/host$O.txt
  diff <(grep ^crc $B/host_O2.txt) <(grep ^crc $B/host$O.txt) >/dev/null || { echo "CRC differ at $O"; exit 1; }
  grep -q '^PASS' $B/host$O.txt || { echo "FAIL at $O"; exit 1; }
done
# decoder core
for O in -O0 -O2 -O3; do
  timeout 300 nice -n 19 gcc $CF $O -fsanitize=undefined -fno-sanitize-recover=undefined \
      -o $B/kq_dec_test$O kernels/test/kq_dec_test.c kernels/test/kq_dec_c.c kernels/kq_dec_suite.c kernels/kq_tables.c -lm
done
timeout 600 nice -n 19 $B/kq_dec_test-O2 $B/kqd_golden.h | tee $B/dec_host_O2.txt
for O in -O0 -O3; do
  timeout 600 nice -n 19 $B/kq_dec_test$O > $B/dec_host$O.txt
  diff <(grep ^crc $B/dec_host_O2.txt) <(grep ^crc $B/dec_host$O.txt) >/dev/null || { echo "decoder CRC differ at $O"; exit 1; }
  grep -q '^PASS' $B/dec_host$O.txt || { echo "decoder FAIL at $O"; exit 1; }
done
echo "host tests PASS at -O0/-O2/-O3 (UBSan on)"
