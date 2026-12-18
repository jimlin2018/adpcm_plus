/*
 * kq.h - Q31 / Q15 fixed-point building blocks for our own ADPCM codec.
 * Our own code (clean room: nothing from third_party/).
 *
 * Formats
 *   signal y, residual e, envelope env : Q31 (int32, full scale = 1.0)
 *   prediction coefficients a          : Q27 (int32, range +-16), a[k] belongs to lag k+1
 *   16-bit path: history Q15 (int16), coefficients Q12 (int16, range +-8)
 *   reflection coefficients k          : Q31
 *   autocorrelation r[0..24]           : Q31, normalised so r[0] is in [2^29, 2^30)
 *   envelope log                       : Q16 log2(env / full scale), in [KQ_ELOG_MIN, KQ_ELOG_MAX]
 *
 * kq.c is compiled once per variant (ARM path / C path, -O2 / -O3, TCM / MRAM): every
 * function is static and reached through a kq_api table named <KQ_PREFIX>api.
 */
#ifndef KQ_H
#define KQ_H

#include <stdint.h>

#define KQ_MAXORD 24
#define KQ_FRAME 240          /* samples per predictor update (5 ms at 48 kHz) */
#define KQ_NLAG 25            /* autocorrelation lags 0..24 */
#define KQ_AC_PAD 32          /* zero padding behind the autocorrelation frame */

#define KQ_ELOG_MIN (-24 * 65536)   /* env >= 2^-24 full scale */
#define KQ_ELOG_MAX (-1)            /* env < 1.0 */
#define KQ_ENV_MIN 128              /* multiplicative envelope clamp (Q31) */
#define KQ_ENV_MAX 0x7fffffff

/* Levinson return codes (0 = ok; on failure the previous coefficient set is kept) */
#define KQ_LPC_OK 0
#define KQ_LPC_EPOS 1     /* prediction error <= 0 (or r[0] <= 0) */
#define KQ_LPC_KMAX 2     /* |k| >= 0.999 */
#define KQ_LPC_RANGE 3    /* coefficient out of Q27 range or sum|a| >= 16 (FIR64 headroom) */

/* forward-adaptive scheme */
#define KQ_PKT 120            /* samples per packet (2.5 ms) */
#define KQ_SUB 40             /* subblock: LSF interpolation + one scale factor */
#define KQ_NSUB (KQ_PKT / KQ_SUB)
#define KQ_LSF_NG 128         /* LSF root search grid (uniform in omega) */
#define KQ_SF_STEP 32768      /* scale factor step, Q16 log2 (0.5 = 3 dB) */
#define KQ_SF_OFF (-16 * 65536)   /* index 0 = 2^-16 full scale, index 31 = 2^-0.5 */

/* double-length history: sample y[n-1-k] is buf[pos + k], k = 0..n-1, no modulo */
typedef struct {
    int32_t buf[2 * KQ_MAXORD];
    int32_t pos;
    int32_t n;
} kq_hist32;

typedef struct {
    int16_t buf[2 * KQ_MAXORD + 2];
    int32_t pos;
    int32_t n;
} kq_hist16;

/* 5-bit quantizer: 32 levels, no zero level, symmetric (sign bit 4, magnitude 0..15) */
typedef struct {
    int32_t thr[15];   /* decision thresholds between magnitudes j and j+1, Q27, in units of env */
    int32_t lvl[16];   /* reconstruction magnitudes, Q27, in units of env */
    int32_t mlog[16];  /* log-domain envelope step per magnitude, Q16 log2 (65536 = x2) */
    int32_t mmul[16];  /* multiplicative envelope factor per magnitude, Q28 (2^29 = x2) */
} kq_qtab;

typedef struct {
    int32_t elog;      /* Q16 log2 */
    int32_t env;       /* Q31 */
} kq_env;

/* a plausible backward-adaptive codec around the kernels (for the budget measurement) */
typedef struct {
    kq_hist32 hy;      /* reconstructed signal history (predictor input) */
    kq_hist32 hq;      /* quantization error history (noise feedback, encoder only) */
    int32_t a[KQ_MAXORD];   /* predictor, Q27 */
    int32_t b[16];          /* noise feedback filter, Q27 */
    int32_t k[KQ_MAXORD];   /* last reflection coefficients */
    kq_env env;
    int32_t order;          /* 16 or 24 */
    const kq_qtab *qt;
    uint32_t n_upd, n_fail;
} kq_codec;

/* forward-adaptive codec model: LPC per packet in the encoder (asymmetric 240-sample window over
 * the last 240 input samples), LSF sent (quantization not modelled here), LSF interpolated per
 * 40-sample subblock and converted to LPC at both ends, 5-bit log scale factor per subblock */
typedef struct {
    kq_hist32 hy;      /* reconstructed signal history */
    kq_hist32 hq;      /* quantization error history (noise feedback, encoder only) */
    int32_t a[16];     /* current subblock predictor, Q27 */
    int32_t b[16];     /* noise feedback filter, Q27 */
    int16_t lsf_prev[16], lsf_cur[16];   /* omega, Q15 of pi */
    int32_t xa[KQ_FRAME + KQ_MAXORD];    /* encoder: analysis buffer (last 240 input samples) */
    int32_t order;     /* 12 or 16 */
    const kq_qtab *qt;
    uint32_t n_fail;
} kq_fwd;

typedef struct kq_api {
    const char *name;
    int arm;                                   /* 1 = ARM DSP path compiled */
    void (*hist32_init)(kq_hist32 *h, int n);
    void (*push32)(kq_hist32 *h, int32_t y);
    int32_t (*fir32_o16)(const int32_t *a, const kq_hist32 *h);
    int32_t (*fir32_o24)(const int32_t *a, const kq_hist32 *h);
    int32_t (*fir32x2_o16)(const int32_t *a, const kq_hist32 *h);   /* 2 accumulators */
    int32_t (*fir32x2_o24)(const int32_t *a, const kq_hist32 *h);
    void (*hist16_init)(kq_hist16 *h, int n);
    void (*push16)(kq_hist16 *h, int16_t y);
    int32_t (*fir16_o16)(const int16_t *a, const kq_hist16 *h);     /* returns Q15 (saturated) */
    int32_t (*fir16_o24)(const int16_t *a, const kq_hist16 *h);
    int32_t (*fir32x2_o12)(const int32_t *a, const kq_hist32 *h);
    int32_t (*fir16_o12)(const int16_t *a, const kq_hist16 *h);
    void (*fir32_blk_o12)(const int32_t *a, const int32_t *x, int32_t *y, int n);
    /* block prediction: y[i] = sat(sum a[k] x[i-1-k]); x[-order..-1] must be valid; n even */
    void (*fir32_blk_o16)(const int32_t *a, const int32_t *x, int32_t *y, int n);
    void (*fir32_blk_o24)(const int32_t *a, const int32_t *x, int32_t *y, int n);
    /* autocorrelation of win[n]*x[n] over KQ_FRAME samples, lags 0..nlag-1 (nlag <= 25);
     * returns 0, -1 = silent */
    int (*autocorr)(const int32_t *x, const int16_t *win, int32_t *r, int nlag);
    void (*win_apply)(const int32_t *x, const int16_t *win, int32_t *y, int n);   /* y = x*w, Q31 */
    void (*lagwin)(int32_t *r, int nlag, const int32_t *w, int32_t wnc);
    /* Levinson-Durbin + bandwidth expansion (gpow[j-1] = gamma^j, Q31, or NULL);
     * writes a_out/k_out only on success; returns KQ_LPC_* */
    int (*lpc)(const int32_t *r, int order, const int32_t *gpow, int32_t *a_out, int32_t *k_out);
    int (*a27_to_q12)(const int32_t *a27, int16_t *a12, int n);    /* returns #saturated */
    int (*q5_enc)(int32_t e, int32_t env, const kq_qtab *t);
    int32_t (*q5_dec)(int idx, int32_t env, const kq_qtab *t);
    int32_t (*env_log)(kq_env *e, int idx, const kq_qtab *t);
    int32_t (*env_mul)(kq_env *e, int idx, const kq_qtab *t);
    int (*lpc_to_lsf)(const int32_t *a, int order, int16_t *lsf);   /* 0 ok, -1 roots missing */
    void (*lsf_to_lpc)(const int16_t *lsf, int order, int32_t *a);
    int (*sf_enc)(const int32_t *e, int n);   /* 5-bit log scale factor of the rms of e[0..n-1] */
    int32_t (*sf_dec)(int idx);              /* index -> linear gain, Q31 */
    void (*fwd_init)(kq_fwd *c, int order, const kq_qtab *t);
    /* one packet: x[120] -> idx[120], sf[3], lsf[order] (the LSFs of this packet) */
    void (*fwd_enc)(kq_fwd *c, const int32_t *x, uint8_t *idx, uint8_t *sf, int16_t *lsf);
    void (*fwd_dec)(kq_fwd *c, const uint8_t *idx, const uint8_t *sf, const int16_t *lsf, int32_t *y);
    void (*sslms)(int32_t *a, const kq_hist32 *h, int order, int32_t e, int32_t mu, int leak);
    void (*codec_init)(kq_codec *c, int order, const kq_qtab *t);
    void (*enc_block)(kq_codec *c, const int32_t *x, uint8_t *idx, int32_t *y, int n);
    void (*dec_block)(kq_codec *c, const uint8_t *idx, int32_t *y, int n);
    int (*codec_update)(kq_codec *c, const int32_t *frame);   /* last KQ_FRAME reconstructed samples */
} kq_api;

/* tables (kq_tables.c, generated by tools/kernels_tables.py) */
extern const int16_t kq_win240[KQ_FRAME];   /* analysis window, Q15 */
extern const int32_t kq_lagw[KQ_NLAG];      /* Gaussian lag window, Q31 (lag 0 unused) */
extern const int32_t kq_wnc;                /* white-noise correction, Q31 */
extern const int32_t kq_gpow[KQ_MAXORD];    /* predictor bandwidth expansion gamma^j, Q31 */
extern const int32_t kq_gpow_nf[16];        /* noise feedback weighting gamma_nf^j, Q31 */
extern const int32_t kq_pow2tab[65];        /* 2^(i/64), Q29 */
extern const kq_qtab kq_qtab_placeholder;   /* symmetric placeholder table (Lloyd-Max later) */
extern const int32_t kq_cos512[513];        /* cos(pi i / 512), Q31 (i = 0 saturated) */
extern const int32_t kq_log2tab[65];        /* log2(1 + i/64), Q16 */
extern const int32_t kq_lsf_w[KQ_NSUB];     /* LSF interpolation weight of the new set per subblock, Q15 */

#define KQ_NTEST 31
/* correctness suite (kq_suite.c): CRC32 per test, returns the count */
int kq_suite(const kq_api *K, uint32_t *crc, int max);
extern const char *const kq_test_names[KQ_NTEST];

#endif
