/*
 * kq_dec.h - optimised decoder core of our own forward-adaptive ADPCM (fixed point, no float).
 * Our own code (clean room). Parameter-independent parts only:
 *   LSF interpolation + LSF -> LPC per 40-sample subblock, scale factor + residual dequantisation
 *   (one 32-entry table per subblock), synthesis FIR (one code path for order 12 and 16: 16 taps,
 *   order 12 zero-padded), loss extrapolation.
 *
 * Two synthesis paths (separate decoder instances, not mixed):
 *   _32 : Q31 history, Q27 coefficients, SMLAL 64-bit        (reference precision)
 *   _16 : Q15 history, Q12 coefficients, SMLALD 64-bit       (2 taps per MAC, coefficients in registers)
 * History is linear: h[0..15] = the 16 previous outputs, h[16 + i] = output i of the subblock;
 * the FIR window for sample i is h[i .. i+15] (h[i+15] newest) against reversed coefficients,
 * so every output is stored once; 16 values move at the end of each subblock.
 *
 * Loss (kqd_lost_*): excitation zero, the predictor keeps running with the last coefficients;
 * every new output (it becomes history) is multiplied by gamma_loss (history decays by gamma);
 * after 2.5 ms of loss an additional linear fade reaches silence 10 ms later (600 samples).
 * First good packet after a loss: no LSF interpolation (previous set = new set).
 */
#ifndef KQ_DEC_H
#define KQ_DEC_H

#include <stdint.h>
#include "kq.h"

#define KQD_HN 16
#define KQD_FADE_START KQ_PKT          /* 2.5 ms */
#define KQD_FADE_LEN (4 * KQ_PKT)      /* 10 ms */
#ifndef KQD_FQ
#define KQD_FQ 20                      /* LSF->LPC polynomial format Q20 */
#endif
#ifndef KQD_C16_Q
#define KQD_C16_Q 12                   /* 16-bit coefficient format Q12 (+-8) */
#endif

typedef struct {
    int32_t order;                     /* 12 or 16 */
    int32_t lost;                      /* samples since the loss started, 0 = receiving */
    int32_t gamma_loss;                /* Q15 history decay per sample during loss */
    int16_t lsf_prev[16], lsf_cur[16]; /* omega, Q15 of pi */
    int32_t a[16];                     /* current subblock predictor, Q27, a[j] = lag j+1 */
    int32_t ar[KQD_HN];                /* reversed + zero padded, Q27: ar[k] multiplies h[i+k] */
    int16_t ar16[KQD_HN] __attribute__((aligned(4)));   /* same, Q12, saturated */
    int32_t h32[KQD_HN + KQ_SUB];
    int16_t h16[KQD_HN + KQ_SUB] __attribute__((aligned(4)));
    int32_t tq32[32];                  /* residual per index, Q31 */
    int16_t tq16[32];                  /* residual per index, Q15 */
    const kq_qtab *qt;
    uint32_t n_sat16;                  /* coefficient saturations in the Q12 conversion */
    uint32_t n_range;                  /* LSF sets rejected (|a| >= 16), previous predictor kept */
} kq_dec;

typedef struct kqd_api {
    const char *name;
    int arm;
    void (*init)(kq_dec *d, int order, const kq_qtab *t);
    /* one received packet: idx[120], sf[3], lsf[order] -> y[120] (Q31; the _16 path returns y15 << 16) */
    void (*packet32)(kq_dec *d, const uint8_t *idx, const uint8_t *sf, const int16_t *lsf, int32_t *y);
    void (*packet16)(kq_dec *d, const uint8_t *idx, const uint8_t *sf, const int16_t *lsf, int32_t *y);
    void (*lost32)(kq_dec *d, int32_t *y);   /* one lost packet */
    void (*lost16)(kq_dec *d, int32_t *y);
    /* parts, for timing */
    int (*lsf_to_lpc)(const int16_t *lsf, int order, int32_t *a);   /* 1 = |a| >= 16 (rejected) */
    void (*sub_coef)(kq_dec *d, int s);      /* LSF interpolation + LSF->LPC + reversed copies */
    void (*deq_table)(kq_dec *d, int sf);    /* scale factor -> 32-entry residual table */
    void (*synth32)(kq_dec *d, const uint8_t *idx, int32_t *y);   /* 40 samples, 2 outputs per pass */
    void (*synth32_1)(kq_dec *d, const uint8_t *idx, int32_t *y); /* 40 samples, 1 output per pass */
    void (*synth16)(kq_dec *d, const uint8_t *idx, int32_t *y);
} kqd_api;

/* decoder correctness suite (kq_dec_suite.c): CRC32 per test */
#define KQD_NTEST 8
extern const char *const kqd_test_names[KQD_NTEST];
int kqd_suite(const kqd_api *D, uint32_t *crc, int max);

#endif
