/*
 * kq_dec.c - optimised decoder core (see kq_dec.h). Our own code, no floating point.
 * Compile once per variant with KQ_PREFIX (default kqdd_); the table <KQ_PREFIX>dapi gives access.
 * KQ_FORCE_C selects the portable C twins of the DSP instructions (kq_ops.h).
 */
#include <string.h>
#include "kq_dec.h"
#include "kq_ops.h"

#ifndef KQ_PREFIX
#define KQ_PREFIX kqdd_
#endif
#define KQ_CAT2(a, b) a##b
#define KQ_CAT(a, b) KQ_CAT2(a, b)
#define KQ_FN(n) KQ_CAT(KQ_PREFIX, n)
#define KQ_STR2(x) #x
#define KQ_STR(x) KQ_STR2(x)

/* ---------------------------------------------------------------- shared math (same as kq.c) */
/* cos(pi w / 32768), w in [0, 32768], Q31: 512-entry table + linear interpolation */
KQ_INLINE int32_t cos_q15(int32_t w)
{
    int i = w >> 6;
    if (i >= 512) {
        return kq_cos512[512];
    }
    int32_t t0 = kq_cos512[i];
    return t0 + (((kq_cos512[i + 1] - t0) * (w & 63)) >> 6);
}

/* 2^(elog/65536) in Q31 for elog in [KQ_ELOG_MIN, -1] */
KQ_INLINE int32_t pow2_q31(int32_t elog)
{
    int ip = elog >> 16;
    uint32_t fr = (uint32_t)elog & 0xffffu;
    int i = (int)(fr >> 10);
    int32_t f = (int32_t)(fr & 1023u);
    int32_t t0 = kq_pow2tab[i];
    int32_t v = t0 + (int32_t)(kq_smull(kq_pow2tab[i + 1] - t0, f) >> 10);
    int sh = ip + 2;
    return sh > 0 ? v << sh : v >> -sh;
}

/* ---------------------------------------------------------------- LSF -> LPC (32-bit) */
/* product of (1 - 2 x_i z^-1 + z^-2) over x[0], x[2], ... (stride 2), first half, Q(KQD_FQ);
 * 2 x f = smmulr(x, f) << 2 (32-bit high-word multiply) */
KQ_INLINE void lsp_poly32(const int32_t *x, int m, int32_t *f)
{
    f[0] = 1 << KQD_FQ;
    f[1] = -(x[0] >> (30 - KQD_FQ));
    for (int i = 2; i <= m; i++) {
        int32_t xi = x[2 * (i - 1)];
        f[i] = 2 * f[i - 2] - (int32_t)((uint32_t)kq_smmulr(xi, f[i - 1]) << 2);
        for (int j = i - 1; j >= 2; j--) {
            f[j] += f[j - 2] - (int32_t)((uint32_t)kq_smmulr(xi, f[j - 1]) << 2);
        }
        f[1] -= (int32_t)((uint32_t)kq_smmulr(xi, f[0]) << 2);
    }
}

/* returns 0, or 1 if a coefficient is outside the Q27 range (|a| >= 16: not producible by a
 * valid encoder, which keeps sum|a| < 16); a[] is written in both cases */
static int lsf_to_lpc(const int16_t *lsf, int order, int32_t *a)
{
    int32_t x[16], f1[9], f2[9];
    const int m = order / 2;
    const int32_t lim = 1 << (KQD_FQ + 5);   /* |p +- q| / 2 < 16 */
    int bad = 0;
    if (m < 1) {
        return 1;
    }
    for (int i = 0; i < order; i++) {
        x[i] = cos_q15(lsf[i]);
    }
    lsp_poly32(x, m, f1);
    lsp_poly32(x + 1, m, f2);
    for (int i = m; i >= 1; i--) {
        int32_t p = f1[i] + f1[i - 1], q = f2[i] - f2[i - 1];
        int32_t s1 = p + q, s2 = p - q;
        bad |= (s1 >= lim) | (s1 <= -lim) | (s2 >= lim) | (s2 <= -lim);
        a[i - 1] = -(int32_t)((uint32_t)s1 << (26 - KQD_FQ));
        a[order - i] = -(int32_t)((uint32_t)s2 << (26 - KQD_FQ));
    }
    return bad;
}

/* ---------------------------------------------------------------- per subblock */
static void sub_coef(kq_dec *d, int s)
{
    int16_t l[16];
    const int ord = d->order;
    if (ord < 2 || ord > KQD_HN) {
        return;
    }
    for (int i = 0; i < ord; i++) {
        l[i] = (int16_t)(d->lsf_prev[i] + (((d->lsf_cur[i] - d->lsf_prev[i]) * kq_lsf_w[s]) >> 15));
    }
    int32_t at[16];
    if (lsf_to_lpc(l, ord, at)) {   /* invalid set (corrupt stream): keep the previous predictor */
        d->n_range++;
        return;
    }
    memcpy(d->a, at, (size_t)ord * sizeof(int32_t));
    for (int k = 0; k < KQD_HN - ord; k++) {
        d->ar[k] = 0;
        d->ar16[k] = 0;
    }
    for (int j = 0; j < ord; j++) {
        int32_t v = d->a[j];
        d->ar[KQD_HN - 1 - j] = v;
        int32_t v16 = (int32_t)(((int64_t)v + (1 << (26 - KQD_C16_Q))) >> (27 - KQD_C16_Q));
        int32_t s16 = KQ_SSAT(v16, 16);
        d->n_sat16 += s16 != v16;
        d->ar16[KQD_HN - 1 - j] = (int16_t)s16;
    }
}

/* scale factor (log domain, 3 dB steps) -> gain; residual of every index: sign * gain * level */
static void deq_table(kq_dec *d, int sf)
{
    const kq_qtab *t = d->qt;
    int32_t g = pow2_q31(KQ_SF_OFF + (sf & 31) * KQ_SF_STEP);
    for (int m = 0; m < 16; m++) {
        int32_t v = kq_sat_shr27(kq_smull(g, t->lvl[m]) + (1 << 26));
        int32_t v16 = KQ_SSAT((int32_t)(((int64_t)v + 32768) >> 16), 16);
        d->tq32[m] = v;
        d->tq32[m + 16] = -v;
        d->tq16[m] = (int16_t)v16;
        d->tq16[m + 16] = (int16_t)-v16;
    }
}

/* ---------------------------------------------------------------- synthesis */
/* Q27 x Q31, 16 taps, rounded, saturated to Q31 */
KQ_INLINE int32_t pred32(const int32_t *c, const int32_t *p)
{
    int64_t acc = 1 << 26;
#pragma GCC unroll 16
    for (int k = 0; k < KQD_HN; k++) {
        acc = kq_smlal(acc, c[k], p[k]);
    }
    return kq_sat_shr27(acc);
}

/* Q12 x Q15, 16 taps as 8 SMLALD; coefficient pairs passed by value (kept in registers).
 * Rounding: to nearest (default) or, with KQD_TRUNC0, toward zero (magnitude truncation) */
#ifdef KQD_TRUNC0
#define KQD_RND16 0
#else
#define KQD_RND16 (1 << (KQD_C16_Q - 1))
#endif
KQ_INLINE int32_t pred16(uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3, uint32_t c4, uint32_t c5, uint32_t c6,
                         uint32_t c7, const int16_t *p)
{
    int64_t acc = KQD_RND16;
    acc = kq_smlald(acc, kq_ld2(p), c0);
    acc = kq_smlald(acc, kq_ld2(p + 2), c1);
    acc = kq_smlald(acc, kq_ld2(p + 4), c2);
    acc = kq_smlald(acc, kq_ld2(p + 6), c3);
    acc = kq_smlald(acc, kq_ld2(p + 8), c4);
    acc = kq_smlald(acc, kq_ld2(p + 10), c5);
    acc = kq_smlald(acc, kq_ld2(p + 12), c6);
    acc = kq_smlald(acc, kq_ld2(p + 14), c7);
#ifdef KQD_TRUNC0
    acc += (acc >> 63) & ((1 << KQD_C16_Q) - 1);
#endif
    return (int32_t)(acc >> KQD_C16_Q);   /* |acc| < 2^35: fits after the shift */
}

#define KQD_C16_LOAD                                                                              \
    const uint32_t c0 = kq_ld2(d->ar16), c1 = kq_ld2(d->ar16 + 2), c2 = kq_ld2(d->ar16 + 4),     \
                   c3 = kq_ld2(d->ar16 + 6), c4 = kq_ld2(d->ar16 + 8), c5 = kq_ld2(d->ar16 + 10), \
                   c6 = kq_ld2(d->ar16 + 12), c7 = kq_ld2(d->ar16 + 14)

/* one output per pass (reference form) */
static void synth32_1(kq_dec *d, const uint8_t *idx, int32_t *y)
{
    int32_t *h = d->h32;
    const int32_t *c = d->ar, *tq = d->tq32;
    for (int i = 0; i < KQ_SUB; i++) {
        int32_t v = kq_qadd(pred32(c, h + i), tq[idx[i] & 31]);
        h[KQD_HN + i] = v;
        y[i] = v;
    }
    memcpy(h, h + KQ_SUB, KQD_HN * sizeof(int32_t));
}

/* two outputs per pass: y[i+1] needs y[i] only for its newest tap, so taps 0..14 of output i+1
 * run together with output i and share every history / coefficient load; bit-exact with
 * synth32_1 (the 64-bit sums are exact in any order) */
static void synth32(kq_dec *d, const uint8_t *idx, int32_t *y)
{
    int32_t *h = d->h32;
    const int32_t *c = d->ar, *tq = d->tq32;
    for (int i = 0; i < KQ_SUB; i += 2) {
        const int32_t *p = h + i;
        int64_t a0 = 1 << 26, a1 = 1 << 26;
        int32_t cp = c[0];
        a0 = kq_smlal(a0, cp, p[0]);
#pragma GCC unroll 15
        for (int k = 1; k < KQD_HN; k++) {
            int32_t x = p[k], ck = c[k];
            a0 = kq_smlal(a0, ck, x);
            a1 = kq_smlal(a1, cp, x);
            cp = ck;
        }
        int32_t v0 = kq_qadd(kq_sat_shr27(a0), tq[idx[i] & 31]);
        h[KQD_HN + i] = v0;
        a1 = kq_smlal(a1, cp, v0);
        int32_t v1 = kq_qadd(kq_sat_shr27(a1), tq[idx[i + 1] & 31]);
        h[KQD_HN + i + 1] = v1;
        y[i] = v0;
        y[i + 1] = v1;
    }
    memcpy(h, h + KQ_SUB, KQD_HN * sizeof(int32_t));
}

static void synth16(kq_dec *d, const uint8_t *idx, int32_t *y)
{
    int16_t *h = d->h16;
    const int16_t *tq = d->tq16;
    KQD_C16_LOAD;
    for (int i = 0; i < KQ_SUB; i++) {
        int32_t v = KQ_SSAT(pred16(c0, c1, c2, c3, c4, c5, c6, c7, h + i) + tq[idx[i] & 31], 16);
        h[KQD_HN + i] = (int16_t)v;
        y[i] = (int32_t)((uint32_t)v << 16);
    }
    memcpy(h, h + KQ_SUB, KQD_HN * sizeof(int16_t));
}

/* ---------------------------------------------------------------- packets */
KQ_INLINE void packet_begin(kq_dec *d, const int16_t *lsf)
{
    memcpy(d->lsf_prev, d->lsf_cur, sizeof(d->lsf_prev));
    memcpy(d->lsf_cur, lsf, (size_t)d->order * sizeof(int16_t));
    if (d->lost) {   /* first packet after a loss: no interpolation from a stale set */
        memcpy(d->lsf_prev, d->lsf_cur, sizeof(d->lsf_prev));
        d->lost = 0;
    }
}

static void packet32(kq_dec *d, const uint8_t *idx, const uint8_t *sf, const int16_t *lsf, int32_t *y)
{
    packet_begin(d, lsf);
    for (int s = 0; s < KQ_NSUB; s++) {
        sub_coef(d, s);
        deq_table(d, sf[s]);
        synth32(d, idx + s * KQ_SUB, y + s * KQ_SUB);
    }
}

static void packet16(kq_dec *d, const uint8_t *idx, const uint8_t *sf, const int16_t *lsf, int32_t *y)
{
    packet_begin(d, lsf);
    for (int s = 0; s < KQ_NSUB; s++) {
        sub_coef(d, s);
        deq_table(d, sf[s]);
        synth16(d, idx + s * KQ_SUB, y + s * KQ_SUB);
    }
}

/* gain of loss sample n (Q16): 1 for 2.5 ms, then linear to 0 over 10 ms */
KQ_INLINE int32_t fade_q16(int32_t n)
{
    if (n < KQD_FADE_START) {
        return 65536;
    }
    if (n >= KQD_FADE_START + KQD_FADE_LEN) {
        return 0;
    }
    int32_t g = (KQD_FADE_START + KQD_FADE_LEN - n) * (65536 / KQD_FADE_LEN + 1);
    return g > 65536 ? 65536 : g;
}

static void lost32(kq_dec *d, int32_t *y)
{
    int32_t *h = d->h32;
    const int32_t *c = d->ar;
    const int32_t gl = d->gamma_loss;
    for (int s = 0; s < KQ_NSUB; s++) {
        for (int i = 0; i < KQ_SUB; i++) {
            int32_t v = (int32_t)(kq_smull(pred32(c, h + i), gl) >> 15);
            v = (int32_t)(kq_smull(v, fade_q16(d->lost)) >> 16);
            d->lost++;
            h[KQD_HN + i] = v;
            y[s * KQ_SUB + i] = v;
        }
        memcpy(h, h + KQ_SUB, KQD_HN * sizeof(int32_t));
    }
}

static void lost16(kq_dec *d, int32_t *y)
{
    int16_t *h = d->h16;
    const int32_t gl = d->gamma_loss;
    KQD_C16_LOAD;
    for (int s = 0; s < KQ_NSUB; s++) {
        for (int i = 0; i < KQ_SUB; i++) {
            int32_t v = KQ_SSAT(pred16(c0, c1, c2, c3, c4, c5, c6, c7, h + i), 16);
            v = (v * gl) >> 15;
            v = (int32_t)(((int64_t)v * fade_q16(d->lost)) >> 16);
            d->lost++;
            h[KQD_HN + i] = (int16_t)v;
            y[s * KQ_SUB + i] = (int32_t)((uint32_t)v << 16);
        }
        memcpy(h, h + KQ_SUB, KQD_HN * sizeof(int16_t));
    }
}

static void init(kq_dec *d, int order, const kq_qtab *t)
{
    memset(d, 0, sizeof(*d));
    d->order = order;
    d->qt = t;
    d->gamma_loss = 32702;   /* 0.998 per sample (placeholder) */
    for (int i = 0; i < order; i++) {
        d->lsf_prev[i] = d->lsf_cur[i] = (int16_t)((i + 1) * 32768 / (order + 1));
    }
    sub_coef(d, KQ_NSUB - 1);
    deq_table(d, 0);
}

const kqd_api KQ_FN(dapi) = {
    .name = KQ_STR(KQ_PREFIX),
    .arm = KQ_ARM,
    .init = init,
    .packet32 = packet32,
    .packet16 = packet16,
    .lost32 = lost32,
    .lost16 = lost16,
    .lsf_to_lpc = lsf_to_lpc,
    .sub_coef = sub_coef,
    .deq_table = deq_table,
    .synth32 = synth32,
    .synth32_1 = synth32_1,
    .synth16 = synth16,
};
