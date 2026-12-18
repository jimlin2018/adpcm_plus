/*
 * kq.c - Q31 / Q15 fixed-point ADPCM building blocks (our own code, no floating point).
 *
 * Compile once per variant with KQ_PREFIX set (default kqd_); KQ_FORCE_C selects the
 * portable C twins of every DSP instruction (see kq_ops.h). Everything is static; the
 * table <KQ_PREFIX>api at the end gives access (kq_suite.c tests a variant through it).
 */
#include <string.h>
#include "kq.h"
#include "kq_ops.h"

#ifndef KQ_PREFIX
#define KQ_PREFIX kqd_   /* default: kqd_api */
#endif
#define KQ_CAT2(a, b) a##b
#define KQ_CAT(a, b) KQ_CAT2(a, b)
#define KQ_FN(n) KQ_CAT(KQ_PREFIX, n)
#define KQ_STR2(x) #x
#define KQ_STR(x) KQ_STR2(x)

#define KQ_K_MAX 2145336164   /* 0.999 in Q31 */

/* ================================================================ history */
static void hist32_init(kq_hist32 *h, int n)
{
    memset(h, 0, sizeof(*h));
    h->n = n;
}

KQ_INLINE void push32_i(kq_hist32 *h, int32_t y)
{
    int32_t p = h->pos - 1;
    if (p < 0) {
        p += h->n;
    }
    h->buf[p] = y;
    h->buf[p + h->n] = y;
    h->pos = p;
}

static void push32(kq_hist32 *h, int32_t y)
{
    push32_i(h, y);
}

static void hist16_init(kq_hist16 *h, int n)
{
    memset(h, 0, sizeof(*h));
    h->n = n;
}

static void push16(kq_hist16 *h, int16_t y)
{
    int32_t p = h->pos - 1;
    if (p < 0) {
        p += h->n;
    }
    h->buf[p] = y;
    h->buf[p + h->n] = y;
    h->pos = p;
}

/* ================================================================ FIR prediction */
/* Q27 x Q31 -> Q58 in 64 bit, rounded, saturated to Q31. Precondition (kept by lpc()):
 * sum|a| < 16, so the 64-bit sum cannot wrap.
 * ARM path: 4 taps per step, coefficients and history loaded with two LDM (fixed ascending
 * registers, so the assembler's register-list order matches the tap order), 4 x SMLAL.
 * C path: plain loop. Same result: the 64-bit sum is exact (modulo 2^64) in any order.
 * Measured on the DK: LDM gains ~6 % standalone but its fixed registers slow the inlined codec
 * loops by ~10 %, so the codec loops use fir32x2_n (2 accumulators, compiler-chosen loads). */
#if KQ_ARM
KQ_INLINE int64_t mac4_ldm(int64_t acc, const int32_t **pa, const int32_t **px)
{
    register int32_t a0 __asm__("r2"), a1 __asm__("r3"), a2 __asm__("r4"), a3 __asm__("r5");
    register int32_t x0 __asm__("r6"), x1 __asm__("r8"), x2 __asm__("r10"), x3 __asm__("r12");
    const int32_t *a = *pa, *x = *px;
    __asm__("ldmia %[a]!, {%[a0], %[a1], %[a2], %[a3]}\n\t"
            "ldmia %[x]!, {%[x0], %[x1], %[x2], %[x3]}"
            : [a] "+r"(a), [x] "+r"(x), [a0] "=r"(a0), [a1] "=r"(a1), [a2] "=r"(a2), [a3] "=r"(a3),
              [x0] "=r"(x0), [x1] "=r"(x1), [x2] "=r"(x2), [x3] "=r"(x3)
            :
            : "memory");
    acc = kq_smlal(acc, a0, x0);
    acc = kq_smlal(acc, a1, x1);
    acc = kq_smlal(acc, a2, x2);
    acc = kq_smlal(acc, a3, x3);
    *pa = a;
    *px = x;
    return acc;
}
#endif

KQ_INLINE int32_t fir32_n(const int32_t *a, const int32_t *x, const int n)
{
    int64_t acc = 1 << 26;
#if KQ_ARM
#pragma GCC unroll 6
    for (int k = 0; k < n; k += 4) {
        acc = mac4_ldm(acc, &a, &x);
    }
#else
#pragma GCC unroll 24
    for (int k = 0; k < n; k++) {
        acc = kq_smlal(acc, a[k], x[k]);
    }
#endif
    return kq_sat_shr27(acc);
}

/* two independent accumulators (even / odd taps), same result (sum is modulo 2^64) */
KQ_INLINE int32_t fir32x2_n(const int32_t *a, const int32_t *x, const int n)
{
    int64_t acc0 = 1 << 26, acc1 = 0;
#pragma GCC unroll 12
    for (int k = 0; k < n; k += 2) {
        acc0 = kq_smlal(acc0, a[k], x[k]);
        acc1 = kq_smlal(acc1, a[k + 1], x[k + 1]);
    }
    return kq_sat_shr27((int64_t)((uint64_t)acc0 + (uint64_t)acc1));
}

static int32_t fir32_o16(const int32_t *a, const kq_hist32 *h) { return fir32_n(a, h->buf + h->pos, 16); }
static int32_t fir32_o24(const int32_t *a, const kq_hist32 *h) { return fir32_n(a, h->buf + h->pos, 24); }
static int32_t fir32x2_o16(const int32_t *a, const kq_hist32 *h) { return fir32x2_n(a, h->buf + h->pos, 16); }
static int32_t fir32x2_o24(const int32_t *a, const kq_hist32 *h) { return fir32x2_n(a, h->buf + h->pos, 24); }

/* Q12 x Q15 -> Q27, dual MAC (SMLALD), rounded, saturated to Q15 */
KQ_INLINE int32_t fir16_n(const int16_t *a, const int16_t *x, const int n)
{
    int64_t acc = 1 << 11;
#pragma GCC unroll 12
    for (int k = 0; k < n; k += 2) {
        acc = kq_smlald(acc, kq_ld2(a + k), kq_ld2(x + k));
    }
    return KQ_SSAT((int32_t)(acc >> 12), 16);
}

static int32_t fir32x2_o12(const int32_t *a, const kq_hist32 *h) { return fir32x2_n(a, h->buf + h->pos, 12); }
static int32_t fir32_o12(const int32_t *a, const kq_hist32 *h) { return fir32_n(a, h->buf + h->pos, 12); }
static int32_t fir16_o12(const int16_t *a, const kq_hist16 *h) { return fir16_n(a, h->buf + h->pos, 12); }
static int32_t fir16_o16(const int16_t *a, const kq_hist16 *h) { return fir16_n(a, h->buf + h->pos, 16); }
static int32_t fir16_o24(const int16_t *a, const kq_hist16 *h) { return fir16_n(a, h->buf + h->pos, 24); }

/* block: two outputs per pass share every coefficient load */
KQ_INLINE void fir32_blk_n(const int32_t *a, const int32_t *x, int32_t *y, int len, const int n)
{
    for (int i = 0; i < len; i += 2) {
        const int32_t *p = x + i - 1;   /* p[-k] = x[i-1-k] */
        int64_t acc0 = 1 << 26, acc1 = 1 << 26;
#pragma GCC unroll 24
        for (int k = 0; k < n; k++) {
            int32_t c = a[k];
            acc0 = kq_smlal(acc0, c, p[-k]);
            acc1 = kq_smlal(acc1, c, p[1 - k]);
        }
        y[i] = kq_sat_shr27(acc0);
        y[i + 1] = kq_sat_shr27(acc1);
    }
}

static void fir32_blk_o12(const int32_t *a, const int32_t *x, int32_t *y, int n) { fir32_blk_n(a, x, y, n, 12); }
static void fir32_blk_o16(const int32_t *a, const int32_t *x, int32_t *y, int n) { fir32_blk_n(a, x, y, n, 16); }
static void fir32_blk_o24(const int32_t *a, const int32_t *x, int32_t *y, int n) { fir32_blk_n(a, x, y, n, 24); }

/* ================================================================ autocorrelation */
/*
 * s[n] = block-normalised int16 of win[n]*x[n] (one shift for the whole frame, top bit at 14),
 * r64[k] = sum_n s[n] s[n+k] (s zero-padded), 4 lags per pass with SMLALD; the pair loads of
 * lags k+2, k+3 become those of lags k, k+1 two samples later (3 loads per 4 MACs).
 * Output r[k] = r64[k] with one common shift so r[0] is in [2^29, 2^30) (1 bit headroom for
 * the white-noise correction).
 */
static void win_apply(const int32_t *x, const int16_t *win, int32_t *y, int n)
{
#pragma GCC unroll 4
    for (int i = 0; i < n; i++) {
        y[i] = (int32_t)((uint32_t)kq_smulwb(x[i], win[i]) << 1);
    }
}

static int autocorr(const int32_t *x, const int16_t *win, int32_t *r, int nlag)
{
    int16_t s[KQ_FRAME + KQ_AC_PAD] __attribute__((aligned(4)));
    int64_t r64[28];
    uint32_t mx = 0;

    if (nlag < 1) {
        return -1;
    }
    for (int n = 0; n < KQ_FRAME; n++) {
        int32_t t = win ? kq_smulwb(x[n], win[n]) : x[n] >> 1;
        mx |= (uint32_t)(t ^ (t >> 31));
    }
    if (mx == 0) {
        memset(r, 0, (size_t)nlag * sizeof(int32_t));
        return -1;
    }
    int sh = kq_clz(mx) - 17;   /* top magnitude bit -> bit 14 */
    for (int n = 0; n < KQ_FRAME; n++) {
        int32_t t = win ? kq_smulwb(x[n], win[n]) : x[n] >> 1;
        s[n] = (int16_t)(sh >= 0 ? (int32_t)((uint32_t)t << sh) : t >> -sh);
    }
    memset(s + KQ_FRAME, 0, KQ_AC_PAD * sizeof(int16_t));

    /* 2 lags per pass: 2 x 64-bit accumulators + 3 loads stay in registers (4 lags spilled) */
    r64[0] = 0;
    for (int k0 = 0; k0 < nlag; k0 += 2) {
        int64_t a0 = 0, a1 = 0;
        const int16_t *yp = s + k0;
#pragma GCC unroll 4
        for (int n = 0; n < KQ_FRAME; n += 2) {
            uint32_t xv = kq_ld2(s + n);
            a0 = kq_smlald(a0, xv, kq_ld2(yp + n));
            a1 = kq_smlald(a1, xv, kq_ld2(yp + n + 1));
        }
        r64[k0] = a0;
        r64[k0 + 1] = a1;
    }
    int nsh = kq_norm64(r64[0]) - 33;   /* r0 << nsh in [2^29, 2^30) */
    for (int k = 0; k < nlag; k++) {
        r[k] = (int32_t)(nsh >= 0 ? (int64_t)((uint64_t)r64[k] << nsh) : r64[k] >> -nsh);
    }
    return 0;
}

/* lag window (r[k] *= w[k], k >= 1) and white-noise correction (r[0] *= 1 + wnc) */
static void lagwin(int32_t *r, int nlag, const int32_t *w, int32_t wnc)
{
    r[0] += (int32_t)((kq_smull(r[0], wnc) + (1 << 30)) >> 31);
    for (int k = 1; k < nlag; k++) {
        r[k] = (int32_t)((kq_smull(r[k], w[k]) + (1 << 30)) >> 31);
    }
}

/* ================================================================ Levinson-Durbin */
/* floor(n * 2^31 / d) for 0 <= n < d <= 2^31 (restoring division, 31 steps) */
static uint32_t div_q31(uint32_t n, uint32_t d)
{
    uint32_t q = 0;
    for (int b = 0; b < 31; b++) {
        n <<= 1;
        q <<= 1;
        if (n >= d) {
            n -= d;
            q |= 1;
        }
    }
    return q;
}

static int lpc(const int32_t *r, int order, const int32_t *gpow, int32_t *a_out, int32_t *k_out)
{
    int32_t a[KQ_MAXORD + 1];   /* a[1..i], Q27 */
    int32_t kk[KQ_MAXORD];
    int32_t E = r[0];

    if (E <= 0) {
        return KQ_LPC_EPOS;
    }
    for (int i = 1; i <= order; i++) {
        int64_t sum = 0;
        for (int j = 1; j < i; j++) {
            sum = kq_smlal(sum, a[j], r[i - j]);
        }
        int64_t num = (int64_t)(((uint64_t)(int64_t)r[i] << 27) - (uint64_t)sum);   /* Q58 */
        int64_t nq = (num + (1 << 26)) >> 27;                                         /* Q31 */
        if (nq >= E || nq <= -E) {
            return KQ_LPC_KMAX;
        }
        uint32_t q = div_q31((uint32_t)(nq < 0 ? -nq : nq), (uint32_t)E);
        int32_t k = nq < 0 ? -(int32_t)q : (int32_t)q;
        if (k > KQ_K_MAX || k < -KQ_K_MAX) {
            return KQ_LPC_KMAX;
        }
        kk[i - 1] = k;
        for (int j = 1; 2 * j <= i; j++) {
            int32_t aj = a[j], ah = a[i - j];
            int64_t nj = (int64_t)aj - ((kq_smull(k, ah) + (1 << 30)) >> 31);
            if (nj > INT32_MAX || nj < -INT32_MAX) {
                return KQ_LPC_RANGE;
            }
            if (2 * j != i) {
                int64_t nh = (int64_t)ah - ((kq_smull(k, aj) + (1 << 30)) >> 31);
                if (nh > INT32_MAX || nh < -INT32_MAX) {
                    return KQ_LPC_RANGE;
                }
                a[i - j] = (int32_t)nh;
            }
            a[j] = (int32_t)nj;
        }
        a[i] = (k + 8) >> 4;
        uint64_t sa = 0;
        for (int j = 1; j <= i; j++) {
            sa += (uint32_t)(a[j] < 0 ? -a[j] : a[j]);
        }
        if (sa >= 0x80000000u) {
            return KQ_LPC_RANGE;
        }
        int32_t k2 = (int32_t)((kq_smull(k, k) + (1 << 30)) >> 31);
        E -= (int32_t)((kq_smull(E, k2) + (1 << 30)) >> 31);
        if (E <= 0) {
            return KQ_LPC_EPOS;
        }
    }
    if (gpow) {
        for (int j = 1; j <= order; j++) {
            a[j] = (int32_t)((kq_smull(a[j], gpow[j - 1]) + (1 << 30)) >> 31);
        }
    }
    for (int j = 0; j < order; j++) {
        a_out[j] = a[j + 1];
        k_out[j] = kk[j];
    }
    return KQ_LPC_OK;
}

static int a27_to_q12(const int32_t *a27, int16_t *a12, int n)
{
    int nsat = 0;
    for (int j = 0; j < n; j++) {
        int32_t v = (int32_t)(((int64_t)a27[j] + (1 << 14)) >> 15);
        int32_t s = KQ_SSAT(v, 16);
        nsat += s != v;
        a12[j] = (int16_t)s;
    }
    return nsat;
}

/* ================================================================ quantizer + envelope */
/* |e| as ones' complement (e < 0 -> -e-1): no overflow at INT32_MIN; binary search in 4
 * compares of (|e| << 27) against env * thr (both Q58) - no division */
KQ_INLINE int q5_enc_i(int32_t e, int32_t env, const kq_qtab *t)
{
    int32_t s = e >> 31;
    int64_t v = (int64_t)(uint32_t)(e ^ s) << 27;
    int i = 0;
    if (v >= kq_smull(env, t->thr[7])) {
        i = 8;
    }
    if (v >= kq_smull(env, t->thr[i + 3])) {
        i += 4;
    }
    if (v >= kq_smull(env, t->thr[i + 1])) {
        i += 2;
    }
    if (v >= kq_smull(env, t->thr[i])) {
        i += 1;
    }
    return i | (s & 16);
}

KQ_INLINE int32_t q5_dec_i(int idx, int32_t env, const kq_qtab *t)
{
    int32_t m = kq_sat_shr27(kq_smull(env, t->lvl[idx & 15]) + (1 << 26));
    return (idx & 16) ? -m : m;
}

static int q5_enc(int32_t e, int32_t env, const kq_qtab *t) { return q5_enc_i(e, env, t); }
static int32_t q5_dec(int idx, int32_t env, const kq_qtab *t) { return q5_dec_i(idx, env, t); }

/* 2^(elog/65536) in Q31 for elog in [KQ_ELOG_MIN, -1]: 64-entry Q29 table + linear interpolation */
KQ_INLINE int32_t pow2_q31(int32_t elog)
{
    int ip = elog >> 16;                       /* -24 .. -1 */
    uint32_t fr = (uint32_t)elog & 0xffffu;
    int i = (int)(fr >> 10);
    int32_t f = (int32_t)(fr & 1023u);
    int32_t t0 = kq_pow2tab[i];
    int32_t v = t0 + (int32_t)(kq_smull(kq_pow2tab[i + 1] - t0, f) >> 10);
    int sh = ip + 2;
    return sh > 0 ? v << sh : v >> -sh;
}

KQ_INLINE int32_t env_log_i(kq_env *e, int idx, const kq_qtab *t)
{
    int32_t l = e->elog + t->mlog[idx & 15];
    l = l < KQ_ELOG_MIN ? KQ_ELOG_MIN : l > KQ_ELOG_MAX ? KQ_ELOG_MAX : l;
    e->elog = l;
    e->env = pow2_q31(l);
    return e->env;
}

static int32_t env_log(kq_env *e, int idx, const kq_qtab *t) { return env_log_i(e, idx, t); }

/* Jayant-style multiplicative envelope: env *= mmul[mag] (Q28), clamped */
static int32_t env_mul(kq_env *e, int idx, const kq_qtab *t)
{
    int64_t v = kq_smull(e->env, t->mmul[idx & 15]) >> 28;
    int32_t r = v > KQ_ENV_MAX ? KQ_ENV_MAX : v < KQ_ENV_MIN ? KQ_ENV_MIN : (int32_t)v;
    e->env = r;
    return r;
}

/* ================================================================ LSF <-> LPC */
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

/* sum_k f[k] T_{m-k}(x), last term halved (Clenshaw); f Q20, x Q31, result Q20.
 * 32-bit SMMULR (high word, rounded): 2 x b = smmulr(x, b) << 2 (2 LSB of Q20 lost, ~1e-6) */
KQ_INLINE int32_t cheb_eval(const int32_t *f, int m, int32_t x)
{
    int32_t b1 = f[0], b2 = 0;
    for (int k = 1; k < m; k++) {
        int32_t b0 = (int32_t)((uint32_t)kq_smmulr(x, b1) << 2) - b2 + f[k];
        b2 = b1;
        b1 = b0;
    }
    return (int32_t)((uint32_t)kq_smmulr(x, b1) << 1) - b2 + (f[m] >> 1);
}

/*
 * A(z) = 1 - sum a_k z^-k (a Q27, order p = 12 / 16 / even), P'(z) = (A(z) + z^-(p+1) A(1/z)) / (1 + z^-1),
 * Q'(z) = (A(z) - z^-(p+1) A(1/z)) / (1 - z^-1), coefficients Q20. Roots of P', Q' interlace on the
 * unit circle: grid search over KQ_LSF_NG points uniform in omega (alternating polynomials),
 * 3 bisections, final linear interpolation. lsf[i] = omega_i in Q15 of pi.
 */
static int lpc_to_lsf(const int32_t *a, int order, int16_t *lsf)
{
    int32_t f1[KQ_MAXORD / 2 + 1], f2[KQ_MAXORD / 2 + 1];
    const int m = order / 2;
    f1[0] = f2[0] = 1 << 20;
    for (int i = 1; i <= m; i++) {
        int32_t ci = -((a[i - 1] + 64) >> 7), cr = -((a[order - i] + 64) >> 7);
        f1[i] = ci + cr - f1[i - 1];
        f2[i] = ci - cr + f2[i - 1];
    }
    const int32_t *f = f1;
    int nf = 0;
    int32_t wl = 0, yl = cheb_eval(f, m, kq_cos512[0]);
    for (int g = 1; g <= KQ_LSF_NG && nf < order; g++) {
        int32_t wh = g * (32768 / KQ_LSF_NG);
        int32_t yh = cheb_eval(f, m, kq_cos512[g * (512 / KQ_LSF_NG)]);
        if ((yl ^ yh) >= 0 && yh != 0) {
            wl = wh;
            yl = yh;
            continue;
        }
        for (int b = 0; b < 3; b++) {
            int32_t wm = (wl + wh) >> 1;
            int32_t ym = cheb_eval(f, m, cos_q15(wm));
            if ((yl ^ ym) < 0 || ym == 0) {
                wh = wm;
                yh = ym;
            } else {
                wl = wm;
                yl = ym;
            }
        }
        uint32_t nl = (uint32_t)(yl < 0 ? -yl : yl), nh = (uint32_t)(yh < 0 ? -yh : yh);
        uint32_t den = nl + nh;
        uint32_t fr = nh == 0 ? 0x7fffffffu : div_q31(nl, den);
        int32_t w = wl + (int32_t)(((uint64_t)(uint32_t)(wh - wl) * fr) >> 31);
        lsf[nf++] = (int16_t)w;
        f = f == f1 ? f2 : f1;
        wl = w;
        yl = cheb_eval(f, m, cos_q15(w));
        g--;   /* the next root (other polynomial) may lie before the same grid point */
    }
    return nf == order ? 0 : -1;
}

/* product of (1 - 2 x_i z^-1 + z^-2) over x[0], x[2], ... (stride 2): first half, Q20 */
KQ_INLINE void lsp_poly(const int32_t *x, int m, int32_t *f)
{
    f[0] = 1 << 20;
    f[1] = -(x[0] >> 10);
    for (int i = 2; i <= m; i++) {
        int32_t xi = x[2 * (i - 1)];
        f[i] = 2 * f[i - 2] - (int32_t)((kq_smull(xi, f[i - 1]) + (1 << 29)) >> 30);
        for (int j = i - 1; j >= 2; j--) {
            f[j] += f[j - 2] - (int32_t)((kq_smull(xi, f[j - 1]) + (1 << 29)) >> 30);
        }
        f[1] -= (int32_t)((kq_smull(xi, f[0]) + (1 << 29)) >> 30);
    }
}

static void lsf_to_lpc(const int16_t *lsf, int order, int32_t *a)
{
    int32_t x[KQ_MAXORD], f1[KQ_MAXORD / 2 + 1], f2[KQ_MAXORD / 2 + 1];
    const int m = order / 2;
    if (m < 1) {
        return;
    }
    for (int i = 0; i < order; i++) {
        x[i] = cos_q15(lsf[i]);
    }
    lsp_poly(x, m, f1);
    lsp_poly(x + 1, m, f2);
    for (int i = m; i >= 1; i--) {
        int32_t p = f1[i] + f1[i - 1], q = f2[i] - f2[i - 1];
        a[i - 1] = -(int32_t)((uint32_t)(p + q) << 6);          /* -(p+q)/2, Q20 -> Q27 */
        a[order - i] = -(int32_t)((uint32_t)(p - q) << 6);
    }
}

/* ================================================================ log scale factor */
/* Q16 log2 of v (v > 0): msb position + 64-entry table with linear interpolation */
KQ_INLINE int32_t log2_q16_64(uint64_t v)
{
    int p = 63 - kq_norm64((int64_t)(v >> 1));    /* msb index of v (v > 0) */
    uint32_t fr = (uint32_t)((v << (63 - p)) >> 47) & 0xffffu;   /* bits below the msb, Q16 */
    int i = (int)(fr >> 10);
    int32_t t0 = kq_log2tab[i];
    return (p << 16) + t0 + (((kq_log2tab[i + 1] - t0) * (int32_t)(fr & 1023u)) >> 10);
}

/* index = round((log2 rms(e) - KQ_SF_OFF) / KQ_SF_STEP), 0..31; e >> 4 keeps 40 squares < 2^60 */
static int sf_enc(const int32_t *e, int n)
{
    int64_t acc = 1;
    for (int i = 0; i < n; i++) {
        int32_t v = e[i] >> 4;
        acc = kq_smlal(acc, v, v);
    }
    /* log2(rms / FS) = (log2(acc) - log2(n)) / 2 - 27 */
    int32_t l = ((log2_q16_64((uint64_t)acc) - log2_q16_64((uint64_t)n)) >> 1) - (27 << 16);
    int32_t idx = (l - KQ_SF_OFF + KQ_SF_STEP / 2) >> 15;
    return idx < 0 ? 0 : idx > 31 ? 31 : idx;
}

static int32_t sf_dec(int idx)
{
    return pow2_q31(KQ_SF_OFF + (idx & 31) * KQ_SF_STEP);
}

/* ================================================================ forward-adaptive codec model */
static void fwd_init(kq_fwd *c, int order, const kq_qtab *t)
{
    memset(c, 0, sizeof(*c));
    hist32_init(&c->hy, order);
    hist32_init(&c->hq, 16);
    c->order = order;
    c->qt = t;
    for (int i = 0; i < order; i++) {   /* flat spectrum start: uniformly spaced LSFs */
        c->lsf_prev[i] = c->lsf_cur[i] = (int16_t)((i + 1) * 32768 / (order + 1));
    }
}

/* LSF of subblock s = prev + (cur - prev) * w[s], then LSF -> LPC */
KQ_INLINE void fwd_sub_lpc(kq_fwd *c, int s)
{
    int16_t l[16];
    for (int i = 0; i < c->order; i++) {
        l[i] = (int16_t)(c->lsf_prev[i] + (((c->lsf_cur[i] - c->lsf_prev[i]) * kq_lsf_w[s]) >> 15));
    }
    lsf_to_lpc(l, c->order, c->a);
}

KQ_INLINE void fwd_enc_n(kq_fwd *c, const int32_t *x, uint8_t *idx, uint8_t *sf, int16_t *lsf, const int ord)
{
    int32_t r[KQ_NLAG], at[16], kt[16], res[KQ_SUB];
    const kq_qtab *t = c->qt;
    /* analysis buffer: xa[KQ_MAXORD..] = last 240 input samples (xa[0..] keeps older history for the
     * open-loop residual of the scale factor) */
    memmove(c->xa, c->xa + KQ_PKT, (KQ_FRAME + KQ_MAXORD - KQ_PKT) * sizeof(int32_t));
    memcpy(c->xa + KQ_FRAME + KQ_MAXORD - KQ_PKT, x, KQ_PKT * sizeof(int32_t));
    memcpy(c->lsf_prev, c->lsf_cur, sizeof(c->lsf_prev));
    if (autocorr(c->xa + KQ_MAXORD, kq_win240, r, ord + 1) == 0) {
        lagwin(r, ord + 1, kq_lagw, kq_wnc);
        int16_t ln[16];
        if (lpc(r, ord, kq_gpow, at, kt) == 0 && lpc_to_lsf(at, ord, ln) == 0) {
            memcpy(c->lsf_cur, ln, sizeof(ln));
        } else {
            c->n_fail++;
        }
    }
    memcpy(lsf, c->lsf_cur, (size_t)ord * sizeof(int16_t));   /* LSF quantization: not modelled */
    const int32_t *xp = c->xa + KQ_FRAME + KQ_MAXORD - KQ_PKT;   /* == x, with history in front */
    for (int s = 0; s < KQ_NSUB; s++) {
        fwd_sub_lpc(c, s);
        for (int j = 0; j < 16; j++) {
            c->b[j] = j < ord ? (int32_t)((kq_smull(c->a[j], kq_gpow_nf[j]) + (1 << 30)) >> 31) : 0;
        }
        /* open-loop residual of this subblock -> scale factor */
        if (ord == 12) {
            fir32_blk_n(c->a, xp + s * KQ_SUB, res, KQ_SUB, 12);
        } else {
            fir32_blk_n(c->a, xp + s * KQ_SUB, res, KQ_SUB, 16);
        }
        for (int i = 0; i < KQ_SUB; i++) {
            res[i] = kq_qsub(xp[s * KQ_SUB + i], res[i]);
        }
        int si = sf_enc(res, KQ_SUB);
        int32_t g = sf_dec(si);
        sf[s] = (uint8_t)si;
        for (int i = s * KQ_SUB; i < (s + 1) * KQ_SUB; i++) {
            int32_t p = fir32x2_n(c->a, c->hy.buf + c->hy.pos, ord);
            int32_t fb = fir32x2_n(c->b, c->hq.buf + c->hq.pos, 16);
            int32_t v = kq_qsub(kq_qsub(x[i], p), fb);
            int id = q5_enc_i(v, g, t);
            int32_t rq = q5_dec_i(id, g, t);
            push32_i(&c->hy, kq_qadd(p, rq));
            push32_i(&c->hq, kq_qsub(rq, v));
            idx[i] = (uint8_t)id;
        }
    }
}

static void fwd_enc(kq_fwd *c, const int32_t *x, uint8_t *idx, uint8_t *sf, int16_t *lsf)
{
    if (c->order == 12) {
        fwd_enc_n(c, x, idx, sf, lsf, 12);
    } else {
        fwd_enc_n(c, x, idx, sf, lsf, 16);
    }
}

KQ_INLINE void fwd_dec_n(kq_fwd *c, const uint8_t *idx, const uint8_t *sf, const int16_t *lsf, int32_t *y, const int ord)
{
    const kq_qtab *t = c->qt;
    memcpy(c->lsf_prev, c->lsf_cur, sizeof(c->lsf_prev));
    memcpy(c->lsf_cur, lsf, (size_t)ord * sizeof(int16_t));
    for (int s = 0; s < KQ_NSUB; s++) {
        fwd_sub_lpc(c, s);
        int32_t g = sf_dec(sf[s]);
        for (int i = s * KQ_SUB; i < (s + 1) * KQ_SUB; i++) {
            int32_t p = fir32x2_n(c->a, c->hy.buf + c->hy.pos, ord);
            int32_t yy = kq_qadd(p, q5_dec_i(idx[i], g, t));
            push32_i(&c->hy, yy);
            y[i] = yy;
        }
    }
}

static void fwd_dec(kq_fwd *c, const uint8_t *idx, const uint8_t *sf, const int16_t *lsf, int32_t *y)
{
    if (c->order == 12) {
        fwd_dec_n(c, idx, sf, lsf, y, 12);
    } else {
        fwd_dec_n(c, idx, sf, lsf, y, 16);
    }
}

/* ================================================================ sign-sign LMS */
/* a[k] += mu * sgn(e) * sgn(y[n-1-k]) - a[k] >> leak  (sgn(0) = +1), saturating */
static void sslms(int32_t *a, const kq_hist32 *h, int order, int32_t e, int32_t mu, int leak)
{
    const int32_t *x = h->buf + h->pos;
    int32_t se = e >> 31;
#pragma GCC unroll 4
    for (int k = 0; k < order; k++) {
        int32_t s = se ^ (x[k] >> 31);
        int32_t d = (mu ^ s) - s;
        a[k] = kq_qadd(a[k] - (a[k] >> leak), d);
    }
}

/* ================================================================ codec (budget model) */
static void codec_init(kq_codec *c, int order, const kq_qtab *t)
{
    memset(c, 0, sizeof(*c));
    hist32_init(&c->hy, order);
    hist32_init(&c->hq, 16);
    c->order = order;
    c->qt = t;
    c->env.elog = -12 * 65536;
    c->env.env = pow2_q31(c->env.elog);
}

/* per sample: p = A(y), f = B(q), v = x - p - f, idx = Q(v), r = Q^-1(idx), y = p + r, q = r - v */
KQ_INLINE void enc_loop(kq_codec *c, const int32_t *x, uint8_t *idx, int32_t *y, int n, const int ord)
{
    const kq_qtab *t = c->qt;
    for (int i = 0; i < n; i++) {
        int32_t p = ord == 24 ? fir32x2_n(c->a, c->hy.buf + c->hy.pos, 24) : fir32x2_n(c->a, c->hy.buf + c->hy.pos, 16);
        int32_t f = fir32x2_n(c->b, c->hq.buf + c->hq.pos, 16);
        int32_t v = kq_qsub(kq_qsub(x[i], p), f);
        int id = q5_enc_i(v, c->env.env, t);
        int32_t r = q5_dec_i(id, c->env.env, t);
        int32_t yy = kq_qadd(p, r);
        push32_i(&c->hy, yy);
        push32_i(&c->hq, kq_qsub(r, v));
        env_log_i(&c->env, id, t);
        idx[i] = (uint8_t)id;
        y[i] = yy;
    }
}

static void enc_block(kq_codec *c, const int32_t *x, uint8_t *idx, int32_t *y, int n)
{
    if (c->order == 24) {
        enc_loop(c, x, idx, y, n, 24);
    } else {
        enc_loop(c, x, idx, y, n, 16);
    }
}

KQ_INLINE void dec_loop(kq_codec *c, const uint8_t *idx, int32_t *y, int n, const int ord)
{
    const kq_qtab *t = c->qt;
    for (int i = 0; i < n; i++) {
        int32_t p = ord == 24 ? fir32x2_n(c->a, c->hy.buf + c->hy.pos, 24) : fir32x2_n(c->a, c->hy.buf + c->hy.pos, 16);
        int id = idx[i];
        int32_t yy = kq_qadd(p, q5_dec_i(id, c->env.env, t));
        push32_i(&c->hy, yy);
        env_log_i(&c->env, id, t);
        y[i] = yy;
    }
}

static void dec_block(kq_codec *c, const uint8_t *idx, int32_t *y, int n)
{
    if (c->order == 24) {
        dec_loop(c, idx, y, n, 24);
    } else {
        dec_loop(c, idx, y, n, 16);
    }
}

/* every KQ_FRAME samples, both ends: window + autocorrelation + lag window + Levinson +
 * bandwidth expansion; noise feedback filter b = a[0..15] * gamma_nf^j. Fail: keep old set. */
static int codec_update(kq_codec *c, const int32_t *frame)
{
    int32_t r[KQ_NLAG];
    c->n_upd++;
    if (autocorr(frame, kq_win240, r, c->order + 1) < 0) {
        return -1;
    }
    lagwin(r, c->order + 1, kq_lagw, kq_wnc);
    int rc = lpc(r, c->order, kq_gpow, c->a, c->k);
    if (rc) {
        c->n_fail++;
        return rc;
    }
    for (int j = 0; j < 16; j++) {
        c->b[j] = (int32_t)((kq_smull(c->a[j], kq_gpow_nf[j]) + (1 << 30)) >> 31);
    }
    return 0;
}

const kq_api KQ_FN(api) = {
    .name = KQ_STR(KQ_PREFIX),
    .arm = KQ_ARM,
    .hist32_init = hist32_init,
    .push32 = push32,
    .fir32_o16 = fir32_o16,
    .fir32_o24 = fir32_o24,
    .fir32x2_o16 = fir32x2_o16,
    .fir32x2_o24 = fir32x2_o24,
    .hist16_init = hist16_init,
    .push16 = push16,
    .fir16_o16 = fir16_o16,
    .fir16_o24 = fir16_o24,
    .fir32x2_o12 = fir32x2_o12,
    .fir16_o12 = fir16_o12,
    .fir32_blk_o12 = fir32_blk_o12,
    .fir32_blk_o16 = fir32_blk_o16,
    .fir32_blk_o24 = fir32_blk_o24,
    .autocorr = autocorr,
    .win_apply = win_apply,
    .lagwin = lagwin,
    .lpc = lpc,
    .a27_to_q12 = a27_to_q12,
    .q5_enc = q5_enc,
    .q5_dec = q5_dec,
    .env_log = env_log,
    .env_mul = env_mul,
    .lpc_to_lsf = lpc_to_lsf,
    .lsf_to_lpc = lsf_to_lpc,
    .sf_enc = sf_enc,
    .sf_dec = sf_dec,
    .fwd_init = fwd_init,
    .fwd_enc = fwd_enc,
    .fwd_dec = fwd_dec,
    .sslms = sslms,
    .codec_init = codec_init,
    .enc_block = enc_block,
    .dec_block = dec_block,
    .codec_update = codec_update,
};
