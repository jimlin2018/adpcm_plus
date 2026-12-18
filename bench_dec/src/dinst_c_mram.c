/* decoder variant c_mram: portable C twins (KQ_FORCE_C), compile options and placement: bench_dec/CMakeLists.txt */

#define KQ_FORCE_C 1
#define KQ_PREFIX c_mram_
#include "kq_dec.c"
#if KQ_ARM
#error "C path expected"
#endif
