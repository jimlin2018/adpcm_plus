# ADPCM on-board benchmark (Zephyr app, nRF54H20 DK cpuapp).
# Needs build/bench_gen/ from tools/bench_gen.py (vectors + codec_if.c snapshot).
# The confidential core is compiled in place from third_party/adpcm_core/ (gitignored, never copied).
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(adpcm_bench)

get_filename_component(ADPCM_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
set(CORE ${ADPCM_ROOT}/third_party/adpcm_core)
if(NOT DEFINED BENCH_GEN)
  set(BENCH_GEN ${ADPCM_ROOT}/build/bench_gen)
endif()
# where the hot code (+ its const tables) runs from: APP_RAM0 = cpuapp TCM (0x22000000),
# SRAM = global RAM0x (cached). Flash (MRAM) execution: -DBENCH_RELOC=NONE
if(NOT DEFINED BENCH_RELOC)
  set(BENCH_RELOC APP_RAM0)
endif()

foreach(f adpcm_fp.c il_fpmath_C_rode.c il_fft_dsp_fp.c)
  if(NOT EXISTS ${CORE}/${f})
    message(FATAL_ERROR "missing ${CORE}/${f} (see README)")
  endif()
endforeach()
execute_process(COMMAND git -C ${ADPCM_ROOT} check-ignore -q third_party/adpcm_core/adpcm_fp.c
                RESULT_VARIABLE ign)
if(NOT ign EQUAL 0)
  message(FATAL_ERROR "third_party/adpcm_core is not gitignored: refusing to build")
endif()
if(NOT EXISTS ${BENCH_GEN}/bench_vectors.c)
  message(FATAL_ERROR "run tools/bench_gen.py first (${BENCH_GEN})")
endif()

set(HOT ${CMAKE_CURRENT_SOURCE_DIR}/src/bench_wrap.c ${BENCH_GEN}/codec_if.c ${CORE}/adpcm_fp.c ${CORE}/il_fpmath_C_rode.c ${CORE}/il_fft_dsp_fp.c)
target_sources(app PRIVATE src/main.c src/bench_run.c ${BENCH_GEN}/bench_vectors.c ${HOT})
target_include_directories(app PRIVATE src ${CORE} ${BENCH_GEN})
# same flags as the PC build (tools/build.sh): -O2, TARGET_DSP=0 (portable C path); the core header
# relies on glibc pulling in stdint.h, picolibc does not: force-include it
set_source_files_properties(${HOT} src/bench_run.c PROPERTIES COMPILE_OPTIONS "-O2;-w;-DTARGET_DSP=0;-include;stdint.h")

if(NOT BENCH_RELOC STREQUAL "NONE")
  zephyr_code_relocate(FILES ${HOT} LOCATION ${BENCH_RELOC}_TEXT_RODATA)
endif()

# time the predictor update separately without touching codec_if.c / the core
zephyr_ld_options(-Wl,--wrap=adpcm_update_predictor)
