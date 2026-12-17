/*
 * PC run of the on-board benchmark (same bench_run.c, same embedded vectors).
 * Checks the compare logic (must report PASS) and gives an x86 timing as a
 * pre-board indicator. bp_cycles() is the TSC (constant rate, not core
 * cycles); tools/bench_gen.py converts it with the measured TSC rate.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include "bench.h"

unsigned bp_irq_off(void) { return 0; }
void bp_irq_on(unsigned key) { (void)key; }

void bp_print(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

int main(void)
{
    return bench_run() ? 1 : 0;
}
