/*
 * PC twin of the decoder benchmark (C path only, no timing): runs dbench_run() and prints the
 * same BENCH lines as the DK, so the stream CRCs of every DK variant can be checked against the PC.
 */
#include <stdarg.h>
#include <stdio.h>
#include "dbench.h"

void bp_print(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

void bp_mark(const char *what, const char *var) { (void)what; (void)var; }

unsigned bp_irq_off(void) { return 0; }
void bp_irq_on(unsigned key) { (void)key; }

int main(void)
{
    return dbench_run() ? 1 : 0;
}
