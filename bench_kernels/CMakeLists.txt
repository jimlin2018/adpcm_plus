# Fixed-point ADPCM kernel benchmark (Zephyr app, nRF54H20 DK cpuapp). Our own code only.
# kernels/kq.c is compiled once per variant (src/inst_*.c):
#   arm_o2                 ARM DSP path, -O2, code + tables in cpuapp TCM (APP_RAM0); the only
#                          variant in TCM: one variant with all kernels is ~15 KB at -O2, ~33 KB at -O3
#   c_o2_mram / c_o3_mram  portable C twins (KQ_FORCE_C), -O2 / -O3, MRAM
#   arm_o2_mram / _o3_mram ARM path, executed from MRAM (cached); tables stay in TCM
#   arm_o2_sched_mram      as arm_o2_mram but without -fno-schedule-insns (GCC default)
# -fno-schedule-insns: GCC's pre-RA scheduler hoists all loads above the inline-asm MACs and
# spills them to the stack (fir32_o24: 142 instructions, 57 stack accesses -> 85, 0).
# The correctness suite runs every variant and compares with build/kernels/kq_golden.h (PC, C path).
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(kq_bench)

get_filename_component(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
set(K ${ROOT}/kernels)
if(NOT DEFINED KQ_GOLDEN)
  set(KQ_GOLDEN ${ROOT}/build/kernels)
endif()
if(NOT EXISTS ${KQ_GOLDEN}/kq_golden.h)
  message(FATAL_ERROR "run kernels/test/run_host.sh first (${KQ_GOLDEN}/kq_golden.h)")
endif()

set(TCM src/inst_arm_o2.c ${K}/kq_tables.c)
set(MRAM src/inst_c_o2_mram.c src/inst_c_o3_mram.c src/inst_arm_o2_mram.c src/inst_arm_o3_mram.c src/inst_arm_o2_sched_mram.c)
target_sources(app PRIVATE src/main.c src/kbench.c src/suite_arm.c src/suite_c.c ${TCM} ${MRAM})
target_include_directories(app PRIVATE src ${K} ${KQ_GOLDEN})

set_source_files_properties(src/inst_arm_o2.c src/inst_c_o2_mram.c src/inst_arm_o2_mram.c ${K}/kq_tables.c
                            PROPERTIES COMPILE_OPTIONS "-O2;-Wall;-fno-schedule-insns")
set_source_files_properties(src/inst_arm_o2_sched_mram.c PROPERTIES COMPILE_OPTIONS "-O2;-Wall")
set_source_files_properties(src/inst_c_o3_mram.c src/inst_arm_o3_mram.c
                            PROPERTIES COMPILE_OPTIONS "-O3;-Wall;-fno-schedule-insns")
set_source_files_properties(src/kbench.c src/suite_arm.c src/suite_c.c PROPERTIES COMPILE_OPTIONS "-O2")

zephyr_code_relocate(FILES ${TCM} LOCATION APP_RAM0_TEXT_RODATA)
