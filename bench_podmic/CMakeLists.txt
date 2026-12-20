# podmic_adpcm v0 benchmark + bit-exact check (Zephyr app, nRF54H20 DK cpuapp). Our own code only.
# Library from deliver/podmic_adpcm_v0 (MRAM, cached), built twice: AbS encoder (default) and open loop.
# Needs build/podmic/pv_data.c (first 200 packets of vectors/v1_speechlike + a loss pattern).
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(podmic_bench)
get_filename_component(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
set(L ${ROOT}/deliver/podmic_adpcm_v0)
target_sources(app PRIVATE src/main.c src/pbench.c src/pinst_ol.c ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables.c
               ${ROOT}/build/podmic/pv_data.c)
target_include_directories(app PRIVATE ${L}/include ${L}/src)
set_source_files_properties(src/pinst_ol.c ${L}/src/podmic_adpcm.c ${L}/src/podmic_adpcm_tables.c
                            PROPERTIES COMPILE_OPTIONS "-O2;-ffp-contract=off;-Wall")
