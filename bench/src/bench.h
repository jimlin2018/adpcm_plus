/*
 * ADPCM on-board benchmark: platform-neutral part (bench_run.c) and the
 * hooks each platform provides (Zephyr target: main.c, PC: host/bench_host.c).
 * Our own code; the codec core is only called through codec_if.c.
 */
#ifndef BENCH_H
#define BENCH_H

#include <stdint.h>

/* platform hooks */
/* free-running cycle counter, inline so the RAM-resident timing shim stays in RAM:
 * target: DWT CYCCNT (core cycles); PC: TSC low 32 bit (constant rate, not core cycles) */
#if defined(__arm__)
static inline uint32_t bp_cycles(void) { return *(volatile uint32_t *)0xE0001004u; }
#else
#include <x86intrin.h>
static inline uint32_t bp_cycles(void) { return (uint32_t)__rdtsc(); }
#endif
unsigned bp_irq_off(void);             /* returns a key for bp_irq_on */
void bp_irq_on(unsigned key);
void bp_print(const char *fmt, ...);   /* one call = text appended to the report */

/* codec_if.c (packet interface), unchanged snapshot */
void *wg_new(int nbits, int qsync_every_packet);
void wg_free(void *p);
int wg_enc_packet(void *p, const int32_t *in, uint8_t *out);
int wg_dec_packet(void *p, const uint8_t *in, int32_t *out);

/* runs everything, prints BENCH lines; returns the number of mismatches (0 = bit-exact) */
int bench_run(void);

#endif
