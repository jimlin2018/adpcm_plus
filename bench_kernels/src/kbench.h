/*
 * Fixed-point kernel benchmark: platform hooks (main.c) and the runner (kbench.c).
 */
#ifndef KBENCH_H
#define KBENCH_H

#include <stdint.h>

/* DWT CYCCNT (core cycles) */
static inline uint32_t bp_cycles(void) { return *(volatile uint32_t *)0xE0001004u; }
unsigned bp_irq_off(void);
void bp_irq_on(unsigned key);
void bp_print(const char *fmt, ...);

/* runs the timing and the bit-exact suite of every variant; returns #mismatches (0 = bit-exact) */
int kbench_run(void);

#endif
