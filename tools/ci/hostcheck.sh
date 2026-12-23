#!/bin/sh
# hostcheck.sh DELIVDIR WORKDIR [REF]
# On the host, in a temporary copy of DELIVDIR:
#   1. make check (check-cc with $CC, then check-all with the installed compilers)
#   2. ASan + UBSan: check-cc built with -fsanitize=address,undefined, and the bit-compare run under the same
#      sanitizers (hashrun.sh, gcc -O1); any sanitizer report fails
#   3. hashrun.sh with the installed compilers, against REF if given
DELIV=$1; W=$2; REF=$3
[ -n "$DELIV" ] && [ -n "$W" ] || { echo "usage: hostcheck.sh DELIVDIR WORKDIR [REF]"; exit 2; }
CI=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
cp -r "$DELIV" "$T/d"; rc=0
echo "######## make check ($(${CC:-gcc} --version | head -1))"
(cd "$T/d/test" && make -s check >"$T/mk.log" 2>&1) || rc=1
grep -E '^== |check-all|FAIL' "$T/mk.log"; [ $rc = 0 ] && echo "make check: PASS" || { tail -5 "$T/mk.log"; echo "make check: FAIL"; }
echo "######## ASan + UBSan"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
(cd "$T/d/test" && make -s clean && make -s check-cc CFLAGS="-O1 -g -std=c11 -ffp-contract=off $SAN" >"$T/san.log" 2>&1) \
  && echo "check-cc (sanitizers): PASS" || { tail -20 "$T/san.log"; echo "check-cc (sanitizers): FAIL"; rc=1; }
CFG="gcc:-O1" XFLAGS="-g $SAN" sh "$CI/hashrun.sh" "$T/d" "$W" "$T/san" $REF || rc=1
echo "######## bit-compare, host compilers"
sh "$CI/hashrun.sh" "$T/d" "$W" "$T/h" $REF || rc=1
exit $rc
