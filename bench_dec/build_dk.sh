#!/bin/bash
# Build the optimised decoder benchmark for the nRF54H20 DK app core (no sysbuild: one image, cpuapp only).
# Needs build/kernels/kqd_golden.h, kqd_stream12.h and build/kdec/kdec_stream.c (see CMakeLists.txt). Output: build/kdec_dk/zephyr/zephyr.hex (+ .elf).
# Uses the NCS tree in $WMP_REL (default ~/wmp_nrf_rel) read-only (zephyr_2ea9eb8b + modules; not application/).
. "${NCS_ENV:-$HOME/nr_training/out/board_rec_2026-12-08/ncs_env.sh}" >/dev/null 2>&1
export CCACHE_DISABLE=1 CMAKE_BUILD_PARALLEL_LEVEL=2
R=${WMP_REL:-$HOME/wmp_nrf_rel}
A=$(cd "$(dirname "$0")/.." && pwd)
MODS=$(grep -v "^$R/application\$" "${MODULES_LIST:-$HOME/nr_training/out/fw_fwc2_2026-12-14/modules_base.txt}" | paste -sd';')
cd $R
ZEPHYR_BASE=$R/zephyr_2ea9eb8b ZEPHYR_MODULES="$MODS" timeout 3000 nice -n 19 west build --no-sysbuild -p always -o=-j2 \
  -d $A/build/kdec_dk -b nrf54h20dk/nrf54h20/cpuapp $A/bench_dec -- "-DZEPHYR_MODULES=$MODS" "$@"
echo RC=$?
