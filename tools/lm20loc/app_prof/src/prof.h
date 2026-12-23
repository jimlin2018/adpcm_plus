#include <stdint.h>
extern volatile uint32_t adp_prof[32];
#define ADP_PROF_MARK(k) (adp_prof[(k)] = *(volatile uint32_t *)0xE0001004u)
