/* correctness suite, primitives tested in the ARM DSP path */
#define KQ_SUITE_NAME kq_suite_arm
#include "kq_suite.c"
#if !KQ_ARM
#error "ARM DSP path expected (__ARM_FEATURE_DSP)"
#endif
