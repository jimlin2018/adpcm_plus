#!/bin/bash
# Build the ADPCM benchmark for the nRF54H20 DK app core (no sysbuild: one image, cpuapp only).
# Needs build/bench_gen/ from tools/bench_gen.py. Output: build/bench_dk/zephyr/zephyr.hex (+ .elf).
# Uses the NCS tree in /home/jim/wmp_nrf_rel read-only (zephyr_2ea9eb8b + modules; not application/).
. /home/jim/nr_training/out/board_rec_2026-12-08/ncs_env.sh >/dev/null 2>&1
export CCACHE_DISABLE=1 CMAKE_BUILD_PARALLEL_LEVEL=2
R=/home/jim/wmp_nrf_rel
A=$(cd "$(dirname "$0")/.." && pwd)
MODS=$(grep -v "^$R/application\$" /home/jim/nr_training/out/fw_fwc2_2026-12-14/modules_base.txt | paste -sd';')
cd $R
ZEPHYR_BASE=$R/zephyr_2ea9eb8b ZEPHYR_MODULES="$MODS" timeout 3000 nice -n 19 west build --no-sysbuild -p always -o=-j2 \
  -d $A/build/bench_dk -b nrf54h20dk/nrf54h20/cpuapp $A/bench -- "-DZEPHYR_MODULES=$MODS" "$@"
echo RC=$?
