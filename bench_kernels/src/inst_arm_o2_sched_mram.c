/* kernel variant arm_o2_sched_mram: ARM path, -O2 with GCC's default pre-RA scheduling
 * (sched1 hoists the loads above the inline-asm MACs and spills them), MRAM */
#define KQ_PREFIX arm_o2_sched_mram_
#include "kq.c"
#if !KQ_ARM
#error "ARM DSP path expected (__ARM_FEATURE_DSP)"
#endif
