/* kernel variant arm_o3_mram (compile options and placement: bench_kernels/CMakeLists.txt) */

#define KQ_PREFIX arm_o3_mram_
#include "kq.c"
#if !KQ_ARM
#error "ARM DSP path expected (__ARM_FEATURE_DSP)"
#endif
