# podmic_adpcm v0 benchmark + bit-exact check (Zephyr app, nRF54H20 DK cpuapp). Our own code only.
# Library from deliver/podmic_adpcm_v2 (frame -DFRAME=144/120), built three times: default (open loop),
# AbS search (pinst_ol.c), profiling marks (pprof.c, code in the cpuapp TCM); micro benchmarks (pmicro.c).
# Needs build/podmic/pv_data.c (first 200 packets of vectors/v1_speechlike + a loss pattern).
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(podmic_bench)
get_filename_component(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
set(L ${ROOT}/deliver/podmic_adpcm_v2)
if(NOT DEFINED FRAME)
  set(FRAME 144)
endif()
add_compile_definitions(ADP_FRAME_NS=${FRAME})
target_sources(app PRIVATE src/main.c src/pbench.c src/pinst_ol.c src/pprof.c src/pmicro.c ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables_${FRAME}.c
               ${ROOT}/build/podmic/pv_data.c)
target_include_directories(app PRIVATE ${L}/include ${L}/src)
if(NOT DEFINED LIBOPT)
  set(LIBOPT "-O2")
endif()
set_source_files_properties(src/pinst_ol.c src/pprof.c src/pmicro.c ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables_${FRAME}.c
                            PROPERTIES COMPILE_OPTIONS "${LIBOPT};-ffp-contract=off;-Wall")

# profiling copy (pprof.c): code + its rodata in the cpuapp TCM (zero wait, no cache); tables stay in MRAM
zephyr_code_relocate(FILES src/pprof.c LOCATION APP_RAM0_TEXT_RODATA)
# main library copy + tables in the same RAM (default; -DLIB_RAM=OFF keeps them in MRAM behind the cache,
# where the cycles depend on the code layout and on what else ran before)
if(NOT DEFINED LIB_RAM)
  set(LIB_RAM ON)
endif()
if(LIB_RAM)
  zephyr_code_relocate(FILES ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables_${FRAME}.c LOCATION APP_RAM0_TEXT_RODATA)
endif()
