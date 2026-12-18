# Optimised ADPCM decoder benchmark (Zephyr app, nRF54H20 DK cpuapp). Our own code only.
# kernels/kq_dec.c is compiled once per variant (src/dinst_*.c):
#   arm_mram        ARM DSP path, -O2 -fno-schedule-insns, code in MRAM (cached)      <- reference variant
#   arm_mram_sched  as arm_mram, GCC default scheduling (no -fno-schedule-insns)
#   arm_mram_o3     as arm_mram, -O3
#   arm_tcm         as arm_mram, code + rodata in cpuapp TCM (APP_RAM0, 0x22000000)
#   arm_tcm_sched   as arm_tcm, GCC default scheduling
#   (no global-RAM variant: v1 put one in RAM0x (0x2f000000) with zephyr_code_relocate LOCATION RAM and it
#    hung at its first call: Zephyr's MPU maps RAM0x execute-never outside .ramfunc)
#   c_mram          portable C twins (KQ_FORCE_C), -O2 -fno-schedule-insns, MRAM
# Tables (kernels/kq_tables.c), the test stream and the decoder state stay where Zephyr puts them
# (rodata in MRAM, bss/stack in global RAM) for every variant.
# Needs build/kernels/kqd_golden.h (kernels/test/run_host.sh), build/kdec/kdec_stream.c
# (tools/kernels_decprec.py) and build/kernels/kqd_stream12.h (bench_dec/host_ref.sh).
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(kq_dec_bench)

get_filename_component(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
set(K ${ROOT}/kernels)
set(G ${ROOT}/build/kernels)
set(STREAM ${ROOT}/build/kdec/kdec_stream.c)
foreach(f ${G}/kqd_golden.h ${G}/kqd_stream12.h ${STREAM})
  if(NOT EXISTS ${f})
    message(FATAL_ERROR "missing ${f}: run kernels/test/run_host.sh, tools/kernels_decprec.py, bench_dec/host_ref.sh")
  endif()
endforeach()

set(NOSCHED src/dinst_arm_mram.c src/dinst_arm_mram_o3.c src/dinst_arm_tcm.c src/dinst_c_mram.c)
set(SCHED src/dinst_arm_mram_sched.c src/dinst_arm_tcm_sched.c)
target_sources(app PRIVATE src/main.c src/dbench.c ${K}/kq_dec_suite.c ${K}/kq_tables.c ${STREAM} ${NOSCHED} ${SCHED})
target_include_directories(app PRIVATE src ${K} ${G})

set_source_files_properties(src/dinst_arm_mram.c src/dinst_arm_tcm.c src/dinst_c_mram.c
                            PROPERTIES COMPILE_OPTIONS "-O2;-Wall;-fno-schedule-insns")
set_source_files_properties(src/dinst_arm_mram_o3.c PROPERTIES COMPILE_OPTIONS "-O3;-Wall;-fno-schedule-insns")
set_source_files_properties(${SCHED} PROPERTIES COMPILE_OPTIONS "-O2;-Wall")
set_source_files_properties(src/dbench.c ${K}/kq_dec_suite.c ${K}/kq_tables.c ${STREAM} PROPERTIES COMPILE_OPTIONS "-O2")

zephyr_code_relocate(FILES src/dinst_arm_tcm.c src/dinst_arm_tcm_sched.c LOCATION APP_RAM0_TEXT_RODATA)
