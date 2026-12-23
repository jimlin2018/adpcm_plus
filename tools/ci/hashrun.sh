#!/bin/sh
# hashrun.sh SRCDIR WORKDIR OUTDIR [REF]
# Bit-compare per compiler / level: builds hc.c with SRCDIR/src + SRCDIR/include (frame 144) for each entry of
# CFG (default "gcc:-O2 gcc:-O3 gcc:-Os clang:-O2 clang:-O3 clang:-Os"; a missing compiler is SKIP), runs it on
# WORKDIR/in/*.f32 in WORKDIR/list.txt order (made by mkin.py), prints "<cc> <opt> pkt <md5> dec <md5>".
# With REF (a file holding "pkt <md5> dec <md5>", e.g. hash_ref.txt) each line ends in PASS / FAIL.
# XFLAGS adds compile flags (e.g. sanitizers). Exit status 1 if anything fails.
SRC=$1; W=$2; O=$3; REF=$4
[ -n "$SRC" ] && [ -n "$W" ] && [ -n "$O" ] || { echo "usage: hashrun.sh SRCDIR WORKDIR OUTDIR [REF]"; exit 2; }
CI=$(cd "$(dirname "$0")" && pwd)
CFG=${CFG:-"gcc:-O2 gcc:-O3 gcc:-Os clang:-O2 clang:-O3 clang:-Os"}
ref=; [ -n "$REF" ] && ref=$(head -1 "$REF")
fail=0; npass=0
for c in $CFG; do
  cc=${c%%:*}; o=${c#*:}
  if ! command -v "$cc" >/dev/null 2>&1; then echo "$cc $o SKIP (not installed)"; continue; fi
  d=$O/hc_$cc$o; mkdir -p "$d/out"; rm -f "$d/out/"*
  $cc $o $XFLAGS -std=c11 -ffp-contract=off -DADP_FRAME_NS=144 -I"$SRC/include" -I"$SRC/src" "$CI/hc.c" \
    "$SRC/src/podmic_adpcm.c" "$SRC/src/podmic_adpcm_tables_144.c" -lm -o "$d/hc" || { echo "$cc $o BUILD FAIL"; fail=1; continue; }
  ln -sfn "$(cd "$W" && pwd)/in" "$d/in"
  "$d/hc" "$d" $(cat "$W/list.txt") || { echo "$cc $o RUN FAIL"; fail=1; continue; }
  h=$(python3 "$CI/hsum.py" "$d/out" "$W/list.txt")
  if [ -z "$ref" ]; then echo "$cc $o $h"
  elif [ "$h" = "$ref" ]; then echo "$cc $o $h PASS"; npass=$((npass+1))
  else echo "$cc $o $h FAIL (ref $ref)"; fail=1; fi
done
[ -n "$ref" ] && echo "hashrun: $npass PASS$( [ $fail = 0 ] && echo ', 0 FAIL' || echo ', FAIL present')"
exit $fail
