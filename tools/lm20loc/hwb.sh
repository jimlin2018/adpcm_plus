#!/bin/bash
# hwb.sh BUILD OUT [mid]: flash, J-Link session; with "mid": disconnect 2.5 s after connect, reconnect at +25 s, read
set -e
SN=440357374; B=$1; O=$2
NM=/home/jim/ncs/toolchains/43683a87ea/opt/zephyr-sdk/arm-zephyr-eabi/bin/arm-zephyr-eabi-nm
read ADDR SZ < <($NM -S $B/zephyr/zephyr.elf | awk '$4=="cyc_rep"{print "0x"$1, "0x"$2}')
ts() { date +%T.%3N; }
echo "$(ts) flash start $B (cyc_rep $ADDR $SZ)"
timeout 120 nrfutil device program --serial-number $SN --firmware $B/zephyr/zephyr.hex \
  --options chip_erase_mode=ERASE_RANGES_TOUCHED_BY_FIRMWARE,reset=RESET_SYSTEM > /dev/null
echo "$(ts) flash done (reset)"
J="JLinkExe -USB $SN -Device CORTEX-M33 -If SWD -Speed 4000 -AutoConnect 1 -NoGui 1 -CommandFile"
if [ "$3" = mid ]; then
  printf 'connect\nsleep 2500\nexit\n' > $O.j1
  echo "$(ts) J-Link connect (will disconnect after 2.5 s)"; timeout 60 $J $O.j1 > $O.j1.log 2>&1; echo "$(ts) J-Link disconnected"
  sleep 25
  printf 'connect\nsavebin %s %s %s\nexit\n' $O.bin $ADDR $SZ > $O.j2
  echo "$(ts) J-Link reconnect + read"; timeout 60 $J $O.j2 > $O.j2.log 2>&1; echo "$(ts) J-Link closed"
else
  printf 'connect\nsleep 25000\nsavebin %s %s %s\nexit\n' $O.bin $ADDR $SZ > $O.j1
  echo "$(ts) J-Link connect, read at +25 s"; timeout 90 $J $O.j1 > $O.j1.log 2>&1; echo "$(ts) J-Link closed"
fi
python3 -c "import struct; b=open('$O.bin','rb').read(); s,n,q=struct.unpack('<3I',b[12:24]); print(b[:10],'status',s,'len',n,'seq',q); open('$O.txt','w').write(b[24:24+n].decode())"
