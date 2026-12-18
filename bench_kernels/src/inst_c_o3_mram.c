/* kernel variant c_o3_mram (compile options and placement: bench_kernels/CMakeLists.txt) */
#define KQ_FORCE_C 1
#define KQ_PREFIX c_o3_mram_
#include "kq.c"
#if KQ_ARM
#error "C path expected"
#endif
