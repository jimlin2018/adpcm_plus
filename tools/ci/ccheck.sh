#!/bin/sh
# ccheck.sh DELIVDIR WORKDIR [REF]
# In the local docker images (IMAGES, default "adpcc:14 adpcc:15.2"; --network none, nothing leaves the machine):
#   1. make check-all in a copy of DELIVDIR/test (gcc + clang, -O2/-O3/-Os, the delivered vectors)
#   2. hashrun.sh: the bit-compare over WORKDIR (mkin.py) per compiler / level, against REF if given
# DELIVDIR = a podmic_adpcm_vX.Y.Z folder (include/, src/, test/, vectors/). Mounts are read-only.
DELIV=$1; W=$2; REF=$3
[ -n "$DELIV" ] && [ -n "$W" ] || { echo "usage: ccheck.sh DELIVDIR WORKDIR [REF]"; exit 2; }
CI=$(cd "$(dirname "$0")" && pwd); DELIV=$(cd "$DELIV" && pwd); W=$(cd "$W" && pwd)
RM=; RA=; [ -n "$REF" ] && { RM="-v $(cd "$(dirname "$REF")" && pwd)/$(basename "$REF"):/ref.txt:ro"; RA=/ref.txt; }
IMAGES=${IMAGES:-"adpcc:14 adpcc:15.2"}
rc=0
for img in $IMAGES; do
  echo "######## $img"
  timeout 1800 docker run --rm --network none -u "$(id -u):$(id -g)" -e HOME=/tmp \
    -v "$DELIV":/d:ro -v "$W":/w:ro -v "$CI":/ci:ro $RM "$img" sh -c "
      cp -r /d /tmp/d && cd /tmp/d/test || exit 1; r=0
      make -s check-all >/tmp/mk.log 2>&1 || r=1; grep -E '^== |check-all' /tmp/mk.log
      [ \$r = 0 ] || { tail -5 /tmp/mk.log; echo 'check-all: FAIL'; }
      sh /ci/hashrun.sh /tmp/d /w /tmp/h $RA || r=1; exit \$r" || rc=1
done
exit $rc
