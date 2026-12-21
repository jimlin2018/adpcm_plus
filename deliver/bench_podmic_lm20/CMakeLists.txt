# podmic_adpcm benchmark (library 0.7.4) + bit-exact check for the nRF54LM20 DK (cpuapp, Cortex-M33). RODE code only.
#   west build -b nrf54lm20dk/nrf54lm20b/cpuapp <this folder> [-- -DFRAME=120] [-DLIB_OPT=-O3]
# The library (lib/) is built three times: default (open-loop encoder; bit-exact check + cycles),
# AbS search (src/pinst_ol.c, cycles only), profiling marks (src/pprof.c, cycles per stage).
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(podmic_bench_lm20)
if(NOT DEFINED FRAME)
  set(FRAME 144)
endif()
if(NOT DEFINED LIB_OPT)
  set(LIB_OPT -O2)   # -O3: also verified bit-exact (check-all, gcc 11/14/15, clang 19)
endif()
add_compile_definitions(ADP_FRAME_NS=${FRAME})
set(L ${CMAKE_CURRENT_SOURCE_DIR}/lib)
target_sources(app PRIVATE src/main.c src/pbench.c src/pinst_ol.c src/pprof.c src/pmicro.c src/pv_data_${FRAME}.c
               ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables_${FRAME}.c)
target_include_directories(app PRIVATE ${L}/include ${L}/src)
# the flags the library needs for bit-exact output: -ffp-contract=off, no -ffast-math
set_source_files_properties(src/pinst_ol.c src/pprof.c src/pmicro.c ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables_${FRAME}.c
                            PROPERTIES COMPILE_OPTIONS "${LIB_OPT};-ffp-contract=off;-Wall")
