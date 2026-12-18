/*
 * kq_test.c - PC unit tests for the fixed-point ADPCM kernels (C path).
 *
 *  1. every C twin of a DSP instruction against an independent 128-bit reference
 *     (random + edge / saturation corners);
 *  2. the correctness suite (kq_suite.c) -> one CRC32 per test; written as the golden
 *     header for the target (argv[1]), where the ARM path must reproduce them bit-exactly;
 *  3. accuracy against a double-precision reference (max error in dB);
 *  4. consistency: block FIR == per-sample FIR, codec decoder == encoder reconstruction.
 *
 *  kq_test [golden.h] [accuracy.txt]     exit code 0 = all checks pass
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kq.h"
#include "kq_ops.h"

extern const kq_api kqc_api;

static int fails;
#define CHECK(cond, ...)                         \
    do {                                         \
        if (!(cond)) {                           \
            fails++;                             \
            if (fails < 20) {                    \
                printf("FAIL: " __VA_ARGS__);    \
                printf("\n");                    \
            }                                    \
        }                                        \
    } while (0)

static uint64_t rs = 88172645463325252ull;
static uint64_t r64(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}
static int32_t r32m(void)
{
    int32_t v = (int32_t)r64();
    return v >> (r64() % 32);
}

static const int32_t E[] = {0, 1, -1, 2, -2, INT32_MAX, INT32_MIN, INT32_MAX - 1, INT32_MIN + 1, 0x7fff, 0x8000,
                            -0x8000, -0x8001, 0xffff, 0x10000, 1 << 26, -(1 << 26), 1 << 27, 0x40000000,
                            -0x40000000, (int32_t)0x80008000u, 0x7fff7fff, (int32_t)0x80007fffu, 0x7fff8000};
#define NE ((int)(sizeof(E) / sizeof(E[0])))

typedef __int128 i128;

static int32_t sat128(i128 v)
{
    return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v;
}
static int64_t wrap64(i128 v)
{
    return (int64_t)(uint64_t)(unsigned __int128)v;
}

static void test_ops(void)
{
    long n = 0;
    for (long t = 0; t < NE * NE + 2000000; t++) {
        int32_t a, b;
        if (t < NE * NE) {
            a = E[t / NE];
            b = E[t % NE];
        } else {
            a = (t & 1) ? (int32_t)r64() : r32m();
            b = (t & 2) ? (int32_t)r64() : r32m();
        }
        int64_t acc = (int64_t)r64();
        if (t % 7 == 0) {
            acc = (t & 8) ? INT64_MAX : INT64_MIN;
        }
        CHECK(kq_qadd_c(a, b) == sat128((i128)a + b), "qadd %d %d", a, b);
        CHECK(kq_qsub_c(a, b) == sat128((i128)a - b), "qsub %d %d", a, b);
        for (int bits = 1; bits <= 32; bits += (bits < 17 ? 1 : 5)) {
            i128 hi = ((i128)1 << (bits - 1)) - 1, lo = -hi - 1;
            int32_t ref = a > hi ? (int32_t)hi : a < lo ? (int32_t)lo : a;
            CHECK(kq_ssat_c(a, bits) == ref, "ssat %d %d", a, bits);
        }
        int z = 0;
        while (z < 32 && !(((uint32_t)a << z) & 0x80000000u)) {
            z++;
        }
        CHECK(kq_clz_c((uint32_t)a) == z, "clz %d", a);
        CHECK(kq_smull_c(a, b) == (int64_t)((i128)a * b), "smull");
        CHECK(kq_smlal_c(acc, a, b) == wrap64((i128)acc + (i128)a * b), "smlal");
        i128 d = (i128)(int16_t)a * (int16_t)b + (i128)(int16_t)((uint32_t)a >> 16) * (int16_t)((uint32_t)b >> 16);
        CHECK(kq_smlald_c(acc, (uint32_t)a, (uint32_t)b) == wrap64((i128)acc + d), "smlald");
        CHECK(kq_smmulr_c(a, b) == (int32_t)(((i128)a * b + ((i128)1 << 31)) >> 32), "smmulr");
        CHECK(kq_sat_shr27_c(acc) == sat128((i128)acc >> 27), "sat_shr27");
        int nb = 0;
        while (nb < 63 && (i128)acc >= -((i128)1 << (62 - nb)) && (i128)acc < ((i128)1 << (62 - nb))) {
            nb++;
        }
        CHECK(kq_norm64(acc) == nb, "norm64 %lld got %d want %d", (long long)acc, kq_norm64(acc), nb);
        n++;
    }
    printf("ops: %ld vectors (C twins vs 128-bit reference), %s\n", n, fails ? "FAIL" : "PASS");
}

/* ---------------------------------------------------------------- accuracy vs double */
static double db(double v)
{
    return v > 0 ? 20.0 * log10(v) : -999.0;
}

static void gen_ar(int32_t *x, int n, uint32_t seed, int quiet)
{
    srand(seed);
    double y1 = 0, y2 = 0;
    for (int i = 0; i < n; i++) {
        double w = 0.10 + 0.08 * sin(i * 0.0007);
        double e = ((double)rand() / RAND_MAX - 0.5) * 0.02;
        double y = 2 * 0.985 * cos(w) * y1 - 0.985 * 0.985 * y2 + e;
        y2 = y1;
        y1 = y;
        double v = (quiet ? 1e-3 : 0.35) * y;
        v = v > 0.999 ? 0.999 : v < -0.999 ? -0.999 : v;
        x[i] = (int32_t)lrint(v * 2147483648.0);
    }
}

static void dlevinson(const double *r, int p, double *a, double *k, double *err)
{
    double t[KQ_MAXORD + 1];
    double e = r[0];
    for (int i = 0; i <= p; i++) {
        a[i] = 0;
    }
    for (int i = 1; i <= p; i++) {
        double acc = r[i];
        for (int j = 1; j < i; j++) {
            acc -= a[j] * r[i - j];
        }
        double ki = acc / e;
        k[i - 1] = ki;
        memcpy(t, a, sizeof(t));
        for (int j = 1; j < i; j++) {
            a[j] = t[j] - ki * t[i - j];
        }
        a[i] = ki;
        e *= 1 - ki * ki;
    }
    *err = e;
}

static FILE *acc_out;
static void report(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void report(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (acc_out) {
        va_start(ap, fmt);
        vfprintf(acc_out, fmt, ap);
        va_end(ap);
    }
}

static void test_accuracy(const kq_api *K)
{
    enum { NS = KQ_FRAME * 40 };
    static int32_t x[NS + KQ_MAXORD], y[NS];
    int32_t r[KQ_NLAG], a[KQ_MAXORD], k[KQ_MAXORD];

    /* 1. FIR32 per sample with real LPC coefficients from the signal */
    gen_ar(x, NS, 1, 0);
    double emax32 = 0, emax16 = 0, sig = 0, err32 = 0;
    long nfir = 0;
    for (int ord = 16; ord <= 24; ord += 8) {
        kq_hist32 h;
        kq_hist16 h16;
        int16_t a12[KQ_MAXORD];
        K->hist32_init(&h, ord);
        K->hist16_init(&h16, ord);
        for (int f = 0; f < NS / KQ_FRAME; f++) {
            if (K->autocorr(x + f * KQ_FRAME, kq_win240, r, KQ_NLAG) == 0) {
                K->lagwin(r, ord + 1, kq_lagw, kq_wnc);
                K->lpc(r, ord, kq_gpow, a, k);
            }
            K->a27_to_q12(a, a12, ord);
            for (int i = f * KQ_FRAME; i < (f + 1) * KQ_FRAME; i++) {
                int32_t p = ord == 16 ? K->fir32_o16(a, &h) : K->fir32_o24(a, &h);
                int32_t p16 = ord == 16 ? K->fir16_o16(a12, &h16) : K->fir16_o24(a12, &h16);
                double d = 0, d16 = 0;
                for (int j = 0; j < ord; j++) {
                    d += (double)a[j] / (1 << 27) * ((double)h.buf[h.pos + j] / 2147483648.0);
                    d16 += (double)a12[j] / 4096.0 * ((double)h16.buf[h16.pos + j] / 32768.0);
                }
                if (fabs(d) < 0.999) {
                    double e1 = fabs(p / 2147483648.0 - d);
                    emax32 = e1 > emax32 ? e1 : emax32;
                    err32 += e1 * e1;
                    sig += d * d;
                    nfir++;
                }
                if (fabs(d16) < 0.999) {
                    double e2 = fabs(p16 / 32768.0 - d16);
                    emax16 = e2 > emax16 ? e2 : emax16;
                }
                K->push32(&h, x[i]);
                K->push16(&h16, (int16_t)(x[i] >> 16));
            }
        }
    }
    report("acc,fir32,max_err_dBFS=%.1f,rms_err_dB_rel_signal=%.1f,n=%ld (1 LSB Q31 = -186.6 dBFS)\n", db(emax32),
           db(sqrt(err32 / (sig + 1e-300))), nfir);
    report("acc,fir16,max_err_dBFS=%.1f (vs double on the same int16 data/Q12 coefs; 1 LSB Q15 = -90.3 dBFS)\n",
           db(emax16));

    /* 2. autocorrelation (normalised r[k]/r[0]) vs double on the windowed Q31 signal */
    double eac = 0, ek = 0, ea = 0, dpg = 0;
    int nlpc = 0, nfail = 0;
    for (int q = 0; q < 2; q++) {
        gen_ar(x, NS, 2 + q, q);
        for (int f = 0; f < NS / KQ_FRAME; f++) {
            const int32_t *xf = x + f * KQ_FRAME;
            if (K->autocorr(xf, kq_win240, r, KQ_NLAG) < 0) {
                continue;
            }
            double rd[KQ_NLAG];
            for (int l = 0; l < KQ_NLAG; l++) {
                double s = 0;
                for (int n = 0; n + l < KQ_FRAME; n++) {
                    s += (xf[n] * (kq_win240[n] / 32768.0)) * (xf[n + l] * (kq_win240[n + l] / 32768.0));
                }
                rd[l] = s;
            }
            for (int l = 0; l < KQ_NLAG; l++) {
                double e1 = fabs((double)r[l] / r[0] - rd[l] / rd[0]);
                eac = e1 > eac ? e1 : eac;
            }
            /* 3. Levinson on the same (integer) lag-windowed r, fixed vs double */
            K->lagwin(r, KQ_NLAG, kq_lagw, kq_wnc);
            double rr[KQ_NLAG], ad[KQ_MAXORD + 1], kd[KQ_MAXORD], ed;
            for (int l = 0; l < KQ_NLAG; l++) {
                rr[l] = r[l];
            }
            for (int ord = 16; ord <= 24; ord += 8) {
                int rc = K->lpc(r, ord, 0, a, k);
                if (rc) {
                    nfail++;
                    continue;
                }
                dlevinson(rr, ord, ad, kd, &ed);
                for (int j = 0; j < ord; j++) {
                    double e1 = fabs(k[j] / 2147483648.0 - kd[j]);
                    double e2 = fabs(a[j] / 134217728.0 - ad[j + 1]);
                    ek = e1 > ek ? e1 : ek;
                    ea = e2 > ea ? e2 : ea;
                }
                /* prediction gain of the fixed-point a on the double r */
                double ef = rr[0];
                for (int j = 0; j < ord; j++) {
                    ef -= 2 * (a[j] / 134217728.0) * rr[j + 1];
                    for (int m = 0; m < ord; m++) {
                        ef += (a[j] / 134217728.0) * (a[m] / 134217728.0) * rr[abs(j - m)];
                    }
                }
                double d = fabs(10 * log10(rr[0] / ef) - 10 * log10(rr[0] / ed));
                dpg = d > dpg ? d : dpg;
                nlpc++;
            }
        }
    }
    report("acc,autocorr,max_err_rel_r0_dB=%.1f\n", db(eac));
    report("acc,levinson,n=%d,fail=%d,max_err_k_dB=%.1f,max_err_a_dB=%.1f,max_pred_gain_diff_dB=%.4f\n", nlpc, nfail,
           db(ek), db(ea), dpg);

    /* 4. quantizer reconstruction and envelope pow2 vs double */
    const kq_qtab *t = &kq_qtab_placeholder;
    double eq = 0, ep = 0, ep16 = 0;
    for (int i = 0; i < 200000; i++) {
        int32_t env = (int32_t)(r64() >> 33) >> (r64() % 22);
        if (env < 4096) {
            env = 4096;
        }
        int id = (int)(r64() & 31);
        double ref = (id & 16 ? -1 : 1) * (double)t->lvl[id & 15] / 134217728.0 * env;
        if (fabs(ref) < 2147483647.0) {
            double e1 = fabs(K->q5_dec(id, env, t) - ref) / fabs(ref);
            eq = e1 > eq ? e1 : eq;
        }
    }
    for (int32_t l = KQ_ELOG_MIN; l <= KQ_ELOG_MAX; l += 7) {
        kq_env e = {.elog = l, .env = 0};
        int32_t v = K->env_log(&e, 0, t);   /* applies mlog[0]; compare the value actually set */
        double ref = pow(2.0, e.elog / 65536.0) * 2147483648.0;
        double e1 = fabs(v - ref) / ref;
        ep = e1 > ep ? e1 : ep;
        if (ref >= 65536.0) {
            ep16 = e1 > ep16 ? e1 : ep16;
        }
    }
    report("acc,q5_dec,max_rel_err_dB=%.1f (env >= 4096)\n", db(eq));
    report("acc,env_pow2,max_rel_err_dB=%.1f (whole range, env down to 128 = integer rounding),"
           "max_rel_err_env_ge_2^16_dB=%.1f (64-entry table + linear interpolation)\n", db(ep), db(ep16));

    /* 5. quantizer decision vs double search; codec SNR (informative, placeholder table) */
    long qbad = 0;
    for (int i = 0; i < 200000; i++) {
        int32_t env = (int32_t)(r64() >> 33) >> (r64() % 20);
        int32_t e = r32m();
        if (env < 1) {
            env = 1;
        }
        double u = (e < 0 ? -(double)e - 1 : (double)e) / env;
        int m = 0;
        while (m < 15 && u >= t->thr[m] / 134217728.0) {
            m++;
        }
        int want = m | (e < 0 ? 16 : 0);
        qbad += K->q5_enc(e, env, t) != want;
    }
    report("acc,q5_enc,decisions_differing_from_double=%ld/200000\n", qbad);
    CHECK(qbad == 0, "q5_enc decisions differ from double");

    for (int ord = 16; ord <= 24; ord += 8) {
        static kq_codec ce, cd;
        static uint8_t idx[KQ_FRAME];
        static int32_t yd[KQ_FRAME];
        gen_ar(x, NS, 7, 0);
        K->codec_init(&ce, ord, t);
        K->codec_init(&cd, ord, t);
        double se = 0, sn = 0;
        long bad = 0;
        for (int f = 0; f < NS / KQ_FRAME; f++) {
            K->enc_block(&ce, x + f * KQ_FRAME, idx, y + f * KQ_FRAME, KQ_FRAME);
            K->dec_block(&cd, idx, yd, KQ_FRAME);
            bad += memcmp(yd, y + f * KQ_FRAME, sizeof(yd)) != 0;
            K->codec_update(&ce, y + f * KQ_FRAME);
            K->codec_update(&cd, yd);
            if (f >= 4) {
                for (int i = f * KQ_FRAME; i < (f + 1) * KQ_FRAME; i++) {
                    double d = (double)x[i] - y[i];
                    se += (double)x[i] * x[i];
                    sn += d * d;
                }
            }
        }
        report("acc,codec_o%d,snr_dB=%.1f,updates=%u,lpc_fail=%u,dec_ne_enc_frames=%ld (placeholder quantizer)\n", ord,
               10 * log10(se / (sn + 1e-300)), ce.n_upd, ce.n_fail, bad);
        CHECK(bad == 0, "codec decoder differs from encoder reconstruction");
    }
}

/* ---------------------------------------------------------------- forward-scheme kernels vs double */
static double dpoly_eval(const double *f, int m, double w)
{
    /* sum_k f[k] cos((m-k) w), last term halved */
    double s = f[m] / 2;
    for (int k = 0; k < m; k++) {
        s += f[k] * cos((m - k) * w);
    }
    return s;
}

static int dlsf(const int32_t *a27, int p, double *lsf)
{
    double c[KQ_MAXORD + 2], f1[13], f2[13];
    int m = p / 2, n = 0;
    for (int k = 1; k <= p; k++) {
        c[k] = -a27[k - 1] / 134217728.0;
    }
    f1[0] = f2[0] = 1;
    for (int i = 1; i <= m; i++) {
        f1[i] = c[i] + c[p + 1 - i] - f1[i - 1];
        f2[i] = c[i] - c[p + 1 - i] + f2[i - 1];
    }
    const double *f = f1;
    const int NG = 16384;
    double wl = 0, yl = dpoly_eval(f, m, 0);
    for (int g = 1; g <= NG && n < p; g++) {
        double wh = M_PI * g / NG, yh = dpoly_eval(f, m, wh);
        if ((yl < 0) == (yh < 0) && yh != 0) {
            wl = wh;
            yl = yh;
            continue;
        }
        for (int b = 0; b < 60; b++) {
            double wm = 0.5 * (wl + wh), ym = dpoly_eval(f, m, wm);
            if ((yl < 0) != (ym < 0)) {
                wh = wm;
            } else {
                wl = wm;
                yl = ym;
            }
        }
        lsf[n++] = 0.5 * (wl + wh);
        f = f == f1 ? f2 : f1;
        wl = lsf[n - 1];
        yl = dpoly_eval(f, m, wl);
        g--;
    }
    return n == p ? 0 : -1;
}

static double sd_db(const int32_t *a1, const int32_t *a2, int p)
{
    double s = 0;
    const int NF = 256;
    for (int i = 0; i < NF; i++) {
        double w = M_PI * (i + 0.5) / NF, r1 = 1, i1 = 0, r2 = 1, i2 = 0;
        for (int k = 1; k <= p; k++) {
            r1 -= a1[k - 1] / 134217728.0 * cos(k * w);
            i1 += a1[k - 1] / 134217728.0 * sin(k * w);
            r2 -= a2[k - 1] / 134217728.0 * cos(k * w);
            i2 += a2[k - 1] / 134217728.0 * sin(k * w);
        }
        double d = 10 * log10((r1 * r1 + i1 * i1) / (r2 * r2 + i2 * i2));
        s += d * d;
    }
    return sqrt(s / NF);
}

static void test_forward(const kq_api *K)
{
    enum { NS = KQ_FRAME * 40 };
    static int32_t x[NS], y[KQ_FRAME];
    int32_t r[KQ_NLAG], a[KQ_MAXORD], k[KQ_MAXORD], a2[KQ_MAXORD];
    int16_t lsf[KQ_MAXORD];
    double el = 0, ea = 0, sdm = 0, sds = 0;
    int n = 0, nfail = 0, nlpcfail = 0;
    for (int q = 0; q < 3; q++) {
        gen_ar(x, NS, 20 + q, q == 2);
        for (int f = 0; f < NS / KQ_FRAME; f++) {
            for (int ord = 12; ord <= 16; ord += 4) {
                if (K->autocorr(x + f * KQ_FRAME, kq_win240, r, ord + 1)) {
                    continue;
                }
                K->lagwin(r, ord + 1, kq_lagw, kq_wnc);
                if (K->lpc(r, ord, kq_gpow, a, k)) {
                    nlpcfail++;
                    continue;
                }
                double dl[KQ_MAXORD];
                int rd = dlsf(a, ord, dl);
                if (K->lpc_to_lsf(a, ord, lsf) || rd) {
                    nfail++;
                    continue;
                }
                for (int i = 0; i < ord; i++) {
                    double e = fabs(lsf[i] / 32768.0 * M_PI - dl[i]) / M_PI * 24000.0;
                    el = e > el ? e : el;
                }
                K->lsf_to_lpc(lsf, ord, a2);
                for (int i = 0; i < ord; i++) {
                    double e = fabs((double)a2[i] - a[i]) / 134217728.0;
                    ea = e > ea ? e : ea;
                }
                double sd = sd_db(a, a2, ord);
                sdm = sd > sdm ? sd : sdm;
                sds += sd;
                n++;
            }
        }
    }
    report("acc,lpc_to_lsf,n=%d,root_fail=%d,lpc_fail=%d,max_err_Hz=%.2f (vs double root search; grid %d + 3 bisections + interpolation)\n",
           n, nfail, nlpcfail, el, KQ_LSF_NG);
    report("acc,lsf_roundtrip,max_err_a_dB=%.1f,spectral_distortion_mean_dB=%.4f,max_dB=%.4f (LPC->LSF->LPC, no LSF quantization)\n",
           db(ea), sds / (n ? n : 1), sdm);
    CHECK(nfail == 0, "LSF root search failed %d times", nfail);
    CHECK(sdm < 0.1, "LSF round trip spectral distortion %.3f dB", sdm);

    /* window multiply vs double */
    double ew = 0;
    int32_t yw[KQ_FRAME];
    gen_ar(x, KQ_FRAME, 30, 0);
    K->win_apply(x, kq_win240, yw, KQ_FRAME);
    for (int i = 0; i < KQ_FRAME; i++) {
        double e = fabs(yw[i] - (double)x[i] * kq_win240[i] / 32768.0) / 2147483648.0;
        ew = e > ew ? e : ew;
    }
    report("acc,win_apply,max_err_dBFS=%.1f\n", db(ew));

    /* scale factor */
    double es = 0;
    for (int i = 0; i < 32; i++) {
        double ref = pow(2.0, (KQ_SF_OFF + i * KQ_SF_STEP) / 65536.0) * 2147483648.0;
        double e = fabs(K->sf_dec(i) - ref) / ref;
        es = e > es ? e : es;
    }
    long sbad = 0;
    for (int t = 0; t < 20000; t++) {
        int sh = (int)(r64() % 28);
        double se = 0;
        for (int i = 0; i < 40; i++) {
            y[i] = (int32_t)r64() >> sh;
            se += (double)y[i] * y[i];
        }
        double l = 0.5 * log2(se / 40) - 31;
        int want = (int)floor((l * 65536 - KQ_SF_OFF) / KQ_SF_STEP + 0.5);
        want = want < 0 ? 0 : want > 31 ? 31 : want;
        int got = K->sf_enc(y, 40);
        sbad += abs(got - want) > 0;
        CHECK(abs(got - want) <= 1, "sf_enc %d vs %d", got, want);
    }
    report("acc,sf_dec,max_rel_err_dB=%.1f; sf_enc,index_differs_from_double=%ld/20000 (all within +-1, at rounding edges)\n",
           db(es), sbad);

    /* forward codec model: SNR, decoder == encoder */
    for (int ord = 12; ord <= 16; ord += 4) {
        static kq_fwd fe, fd;
        uint8_t idx[KQ_PKT], sf[KQ_NSUB];
        int16_t l[16];
        static int32_t yd[NS];
        gen_ar(x, NS, 7, 0);
        K->fwd_init(&fe, ord, &kq_qtab_placeholder);
        K->fwd_init(&fd, ord, &kq_qtab_placeholder);
        long bad = 0;
        double se = 0, sn = 0;
        for (int pk = 0; pk < NS / KQ_PKT; pk++) {
            K->fwd_enc(&fe, x + pk * KQ_PKT, idx, sf, l);
            K->fwd_dec(&fd, idx, sf, l, yd + pk * KQ_PKT);
            bad += memcmp(fe.hy.buf, fd.hy.buf, sizeof(fe.hy.buf)) != 0;
        }
        for (int i = KQ_PKT * 8; i < NS; i++) {
            double d = (double)x[i] - yd[i];
            se += (double)x[i] * x[i];
            sn += d * d;
        }
        report("acc,fwd_codec_o%d,snr_dB=%.1f,lpc_or_lsf_fail=%u,dec_ne_enc_packets=%ld (placeholder quantizer, LSF unquantized)\n",
               ord, 10 * log10(se / (sn + 1e-300)), fe.n_fail, bad);
        CHECK(bad == 0, "forward decoder differs from encoder");
    }
}

static void test_block(const kq_api *K)
{
    int32_t x[KQ_FRAME + KQ_MAXORD], yb[KQ_FRAME], a[24];
    gen_ar(x, KQ_FRAME + KQ_MAXORD, 11, 0);
    for (int j = 0; j < 24; j++) {
        a[j] = (int32_t)(r64() % (1u << 26)) - (1 << 25);
    }
    for (int ord = 16; ord <= 24; ord += 8) {
        kq_hist32 h;
        const int32_t *xs = x + KQ_MAXORD;
        (ord == 16 ? K->fir32_blk_o16 : K->fir32_blk_o24)(a, xs, yb, KQ_FRAME);
        K->hist32_init(&h, ord);
        for (int i = -ord; i < 0; i++) {
            K->push32(&h, xs[i]);
        }
        int bad = 0;
        for (int i = 0; i < KQ_FRAME; i++) {
            bad += (ord == 16 ? K->fir32_o16(a, &h) : K->fir32_o24(a, &h)) != yb[i];
            K->push32(&h, xs[i]);
        }
        CHECK(bad == 0, "block FIR o%d differs from per-sample FIR (%d)", ord, bad);
    }
}

int main(int argc, char **argv)
{
    const kq_api *K = &kqc_api;
    printf("variant %s, arm=%d\n", K->name, K->arm);
    test_ops();
    test_block(K);
    uint32_t crc[KQ_NTEST];
    int n = kq_suite(K, crc, KQ_NTEST);
    for (int i = 0; i < n; i++) {
        printf("crc,%s,%08x\n", kq_test_names[i], crc[i]);
    }
    if (argc > 1) {
        FILE *f = fopen(argv[1], "w");
        if (!f) {
            perror(argv[1]);
            return 2;
        }
        fprintf(f, "/* generated by kernels/test/kq_test (PC, C path) - golden suite CRCs */\n");
        fprintf(f, "static const uint32_t kq_golden[%d] = {\n", n);
        for (int i = 0; i < n; i++) {
            fprintf(f, "    0x%08xu, /* %s */\n", crc[i], kq_test_names[i]);
        }
        fprintf(f, "};\n");
        fclose(f);
    }
    acc_out = argc > 2 ? fopen(argv[2], "w") : NULL;
    test_accuracy(K);
    test_forward(K);
    if (acc_out) {
        fclose(acc_out);
    }
    printf("%s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
