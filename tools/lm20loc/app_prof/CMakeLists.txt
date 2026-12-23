# podmic_adpcm 0.9.0 worst-frame cycle test (1 encode + 4 decodes per frame, DWT cycles) for the nRF54LM20.
# Library: ../podmic_adpcm_v0.9 (include/, src/), compiled as the PodMic Air integration does
# (samples/podmic_air/common/air_common.cmake: -O2 -ffp-contract=off; -DLIB_OPT=-O3 to compare).
#   west build -b nrf54lm20dk/nrf54lm20b/cpuapp <this folder> --no-sysbuild
#   west build -b hendrix_rxlm/nrf54lm20a/cpuapp <this folder> --no-sysbuild
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(podmic_adpcm_lm20_cycles)
if(NOT DEFINED LIB_OPT)
  set(LIB_OPT -O2)
endif()
set(L /home/jim/adpcm_plus/out/lm20loc/lib_comb)
add_compile_definitions(ADP_FRAME_NS=144)
target_sources(app PRIVATE src/main.c src/cyc_core.c src/cyc_data.c src/cyc_ref.c
               ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables_144.c)
target_include_directories(app PRIVATE src ${L}/include ${L}/src)
target_compile_definitions(app PRIVATE CYC_LIB_OPT=${LIB_OPT})
# bit-exact output needs -ffp-contract=off and no -ffast-math
set_source_files_properties(${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables_144.c
                            PROPERTIES COMPILE_OPTIONS "${LIB_OPT};-ffp-contract=off;-Wall;-include;${CMAKE_CURRENT_SOURCE_DIR}/src/prof.h")
set_source_files_properties(src/cyc_core.c PROPERTIES COMPILE_OPTIONS "-O2;-ffp-contract=off;-Wall")
