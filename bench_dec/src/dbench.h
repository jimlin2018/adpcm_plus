/*
 * Decoder benchmark: platform hooks (main.c on the DK, host_main.c on the PC) and the runner (dbench.c).
 */
#ifndef DBENCH_H
#define DBENCH_H

#include <stdint.h>

#if defined(__ARM_ARCH)
static inline uint32_t bp_cycles(void) { return *(volatile uint32_t *)0xE0001004u; }   /* DWT CYCCNT */
#else
static inline uint32_t bp_cycles(void) { return 0; }   /* PC twin: no timing, CRCs only */
#endif
unsigned bp_irq_off(void);
void bp_irq_on(unsigned key);
void bp_print(const char *fmt, ...);
void bp_mark(const char *what, const char *var);   /* progress, printed at once (DK: RTT) */

/* timing + bit-exact checks of every decoder variant; returns #mismatches (0 = bit-exact) */
int dbench_run(void);

#endif
