#!/bin/bash
# build.sh BOARD BUILDDIR [cmake args]: builds deliver/podmic_adpcm_lm20_cycles from the worktree (read-only NCS tree)
. /home/jim/nr_training/out/board_rec_2026-12-08/ncs_env.sh >/dev/null 2>&1
export CCACHE_DISABLE=1 CMAKE_BUILD_PARALLEL_LEVEL=4
R=/home/jim/wmp_nrf_rel
APP=$1; shift
MODS=$(grep -v "^$R/application\$" /home/jim/nr_training/out/fw_fwc2_2026-12-14/modules_base.txt | paste -sd';')
B=$1; D=$2; shift 2
cd $R
ZEPHYR_BASE=$R/zephyr_2ea9eb8b ZEPHYR_MODULES="$MODS" timeout 3000 nice -n 19 west build --no-sysbuild -p always -o=-j4 \
  -d $D -b $B $APP -- "-DZEPHYR_MODULES=$MODS" -DBOARD_ROOT=$R/application "$@"
echo RC=$?
