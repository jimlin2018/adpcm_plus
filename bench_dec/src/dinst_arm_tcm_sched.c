/* decoder variant arm_tcm_sched (compile options and placement: bench_dec/CMakeLists.txt) */

#define KQ_PREFIX arm_tcm_sched_
#include "kq_dec.c"
#if !KQ_ARM
#error "ARM DSP path expected (__ARM_FEATURE_DSP)"
#endif
