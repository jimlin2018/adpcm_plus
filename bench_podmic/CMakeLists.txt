# podmic_adpcm v0 benchmark + bit-exact check (Zephyr app, nRF54H20 DK cpuapp). Our own code only.
# Library from deliver/podmic_adpcm_v2 (frame -DFRAME=144/120), built three times: default (open loop),
# AbS search (pinst_ol.c), profiling marks (pprof.c, code in the cpuapp TCM); micro benchmarks (pmicro.c).
# Needs build/podmic/pv_data.c (first 200 packets of vectors/v1_speechlike + a loss pattern).
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(podmic_bench)
get_filename_component(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
if(DEFINED LIBDIR)   # another library tree (e.g. a candidate under out/)
  set(L ${LIBDIR})
else()
  set(L ${ROOT}/deliver/podmic_adpcm_v2)
endif()
if(NOT DEFINED FRAME)
  set(FRAME 144)
endif()
add_compile_definitions(ADP_FRAME_NS=${FRAME})
if(DEFINED TAB_IN_RAM)   # -DTAB_IN_RAM=0: library tables stay in MRAM (const), 1 (library default): RAM
  add_compile_definitions(ADP_TAB_IN_RAM=${TAB_IN_RAM})
endif()
target_sources(app PRIVATE src/main.c src/pbench.c src/pinst_ol.c src/pprof.c src/pmicro.c ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables_${FRAME}.c
               ${ROOT}/build/podmic/pv_data.c)
target_include_directories(app PRIVATE ${L}/include ${L}/src)
if(NOT DEFINED LIBOPT)
  set(LIBOPT "-O2")
endif()
set_source_files_properties(src/pinst_ol.c src/pprof.c src/pmicro.c ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables_${FRAME}.c
                            PROPERTIES COMPILE_OPTIONS "${LIBOPT};-ffp-contract=off;-Wall")

# profiling copy (pprof.c): code + its rodata in the cpuapp RAM (default; -DPPROF_RAM=OFF keeps it in MRAM:
# 0.7.4 frame 144 does not fit twice in the 32 KB, the main copy then keeps the RAM and BENCH,fin_main gives
# the finish distribution on it)
if(NOT DEFINED PPROF_RAM)
  set(PPROF_RAM ON)
endif()
if(PPROF_RAM)
  zephyr_code_relocate(FILES src/pprof.c LOCATION APP_RAM0_TEXT_RODATA)
endif()
# main library code in the same RAM, tables in MRAM behind the cache (0.7: the 32 KB RAM is full) (default; -DLIB_RAM=OFF keeps them in MRAM behind the cache,
# where the cycles depend on the code layout and on what else ran before)
if(NOT DEFINED LIB_RAM)
  set(LIB_RAM ON)
endif()
if(LIB_RAM)
  zephyr_code_relocate(FILES ${L}/src/podmic_adpcm.c LOCATION APP_RAM0_TEXT_RODATA)
endif()
