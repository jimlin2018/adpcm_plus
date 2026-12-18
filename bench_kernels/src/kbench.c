/*
 * Fixed-point ADPCM kernel benchmark, runner (our own code).
 *
 * For every kernel variant (src/inst_*.c):
 *  - timing: DWT cycles of every single call (interrupts locked, empty-read overhead removed);
 *    pass 0 warms caches / branch state, statistics from pass 1. Per-sample kernels run on
 *    4 x 240 samples of an AR test signal with real LPC coefficients from that signal;
 *    per-frame kernels (block FIR, autocorrelation, Levinson, codec blocks) on 8 frames.
 *  - bit-exact: the correctness suite (kernels/kq_suite.c) in the matching primitive path,
 *    CRC32 per test compared with the PC golden values (build/kernels/kq_golden.h).
 * Output: "BENCH,<kind>,key=value,..." lines (tools/kernels_parse.py).
 */
#include <string.h>
#include "kbench.h"
#include "kq.h"
#include "kq_golden.h"

extern const kq_api arm_o2_api, c_o2_mram_api, c_o3_mram_api, arm_o2_mram_api, arm_o3_mram_api,
    arm_o2_sched_mram_api;
int kq_suite_arm(const kq_api *K, uint32_t *crc, int max);
int kq_suite_c(const kq_api *K, uint32_t *crc, int max);

static const struct {
    const kq_api *api;
    int cpath;
} V[] = {
    {&arm_o2_api, 0}, {&c_o2_mram_api, 1}, {&c_o3_mram_api, 1}, {&arm_o2_mram_api, 0}, {&arm_o3_mram_api, 0},
    {&arm_o2_sched_mram_api, 0},
};
#define NV ((int)(sizeof(V) / sizeof(V[0])))

typedef struct {
    uint32_t n;
    uint64_t sum;
    uint32_t max;
} stat_t;

static uint32_t overhead;
static volatile int32_t sink;

static void st_add(stat_t *s, uint32_t v)
{
    s->n++;
    s->sum += v;
    if (v > s->max) {
        s->max = v;
    }
}

#define TIME(st, call)                         \
    do {                                       \
        unsigned key_ = bp_irq_off();          \
        uint32_t t0_ = bp_cycles();            \
        call;                                  \
        uint32_t t1_ = bp_cycles();            \
        bp_irq_on(key_);                       \
        if (last) {                            \
            st_add(&(st), t1_ - t0_ - overhead); \
        }                                      \
    } while (0)

static void calib(void)
{
    uint32_t best = 0xffffffffu;
    for (int i = 0; i < 64; i++) {
        unsigned key = bp_irq_off();
        uint32_t t0 = bp_cycles();
        uint32_t t1 = bp_cycles();
        bp_irq_on(key);
        if (t1 - t0 < best) {
            best = t1 - t0;
        }
    }
    overhead = best;
}

#define NFR 8
#define NS (KQ_FRAME * NFR)
static int32_t xs[KQ_MAXORD + NS];
static int32_t ybuf[KQ_FRAME], ydec[KQ_FRAME];
static uint8_t ibuf[KQ_FRAME];

/* integer AR test signal (2-pole resonator, slowly moving, + noise), about -12 dBFS */
static void gen_signal(void)
{
    uint32_t s = 0x2468aceu;
    int64_t y1 = 0, y2 = 0;
    for (int i = 0; i < KQ_MAXORD + NS; i++) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        int32_t c1 = 31000 + (int32_t)((i / 64) % 32) * 40;
        int64_t y = ((c1 * y1 - 15735 * y2) >> 14) + ((int32_t)s >> 6);
        y = y > (1ll << 34) ? (1ll << 34) : y < -(1ll << 34) ? -(1ll << 34) : y;
        y2 = y1;
        y1 = y;
        int64_t o = y >> 3;
        xs[i] = (int32_t)(o > INT32_MAX ? INT32_MAX : o < INT32_MIN ? INT32_MIN : o);
    }
}

enum {
    T_PUSH32, T_F32O16, T_F32O24, T_F32X2O16, T_F32X2O24, T_PUSH16, T_F16O16, T_F16O24, T_Q5ENC, T_Q5DEC,
    T_ENVLOG, T_ENVMUL, T_LMS8, T_LMS16, T_BLK16, T_BLK24, T_AC, T_LAGW, T_LPC16, T_LPC24, T_ENC16, T_UPD16E,
    T_DEC16, T_UPD16D, T_ENC24, T_UPD24E, T_DEC24, T_UPD24D,
    T_F32X2O12, T_F16O12, T_BLK12, T_WIN, T_AC13, T_AC17, T_LPC12, T_L2F12, T_L2F16, T_F2L12, T_F2L16,
    T_SFENC, T_SFDEC, T_FENC12, T_FDEC12, T_FENC16, T_FDEC16, T_N
};
static const char *const tname[T_N] = {
    "push32", "fir32_o16", "fir32_o24", "fir32x2_o16", "fir32x2_o24", "push16", "fir16_o16", "fir16_o24",
    "q5_enc", "q5_dec", "env_log", "env_mul", "sslms_o8", "sslms_o16", "fir32_blk_o16", "fir32_blk_o24",
    "autocorr", "lagwin", "lpc16", "lpc24", "enc_block_o16", "update_o16_enc", "dec_block_o16",
    "update_o16_dec", "enc_block_o24", "update_o24_enc", "dec_block_o24", "update_o24_dec",
    "fir32x2_o12", "fir16_o12", "fir32_blk_o12", "win_apply", "autocorr_13lag", "autocorr_17lag", "lpc12",
    "lpc_to_lsf_o12", "lpc_to_lsf_o16", "lsf_to_lpc_o12", "lsf_to_lpc_o16", "sf_enc_40", "sf_dec",
    "fwd_enc_o12", "fwd_dec_o12", "fwd_enc_o16", "fwd_dec_o16",
};
static const uint16_t tspc[T_N] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, KQ_FRAME, KQ_FRAME, KQ_FRAME,
                                   KQ_FRAME, KQ_FRAME, KQ_FRAME, KQ_FRAME, KQ_FRAME, KQ_FRAME, KQ_FRAME,
                                   KQ_FRAME, KQ_FRAME, KQ_FRAME, KQ_FRAME,
                                   1, 1, KQ_FRAME, KQ_PKT, KQ_PKT, KQ_PKT, KQ_PKT, KQ_PKT, KQ_PKT,
                                   KQ_SUB, KQ_SUB, KQ_SUB, KQ_SUB, KQ_PKT, KQ_PKT, KQ_PKT, KQ_PKT};

static void bench_variant(const kq_api *K)
{
    static stat_t st[T_N];
    static kq_hist32 h;
    static kq_hist16 h16;
    static kq_codec ce16, cd16, ce24, cd24;
    static kq_fwd fe12, fd12, fe16, fd16;
    static int32_t wbuf[KQ_FRAME];
    int32_t a12c[12];
    int16_t b12[12], lsf12[16], lsf16[16];
    uint8_t sfb[KQ_NSUB];
    int32_t a16[16], a24[24], lms8[16], lms16[16], r[KQ_NLAG], rw[KQ_NLAG], at[KQ_MAXORD], kt[KQ_MAXORD];
    int16_t b16[16], b24[24];
    const int32_t *x = xs + KQ_MAXORD;
    const kq_qtab *qt = &kq_qtab_placeholder;
    int fail16 = 0, fail24 = 0;

    /* real coefficients from frame 0 */
    K->autocorr(x, kq_win240, r, KQ_NLAG);
    K->lagwin(r, KQ_NLAG, kq_lagw, kq_wnc);
    memset(a16, 0, sizeof(a16));
    memset(a24, 0, sizeof(a24));
    int rc16 = K->lpc(r, 16, kq_gpow, a16, kt);
    int rc24 = K->lpc(r, 24, kq_gpow, a24, kt);
    K->a27_to_q12(a16, b16, 16);
    K->a27_to_q12(a24, b24, 24);
    memset(a12c, 0, sizeof(a12c));
    K->autocorr(x, kq_win240, r, 13);
    K->lagwin(r, 13, kq_lagw, kq_wnc);
    int rc12 = K->lpc(r, 12, kq_gpow, a12c, kt);
    K->a27_to_q12(a12c, b12, 12);
    int lf12 = K->lpc_to_lsf(a12c, 12, lsf12), lf16 = K->lpc_to_lsf(a16, 16, lsf16);
    bp_print("BENCH,coef,var=%s,lpc12_rc=%d,lsf12_rc=%d,lsf16_rc=%d\n", K->name, rc12, lf12, lf16);
    bp_print("BENCH,coef,var=%s,lpc16_rc=%d,lpc24_rc=%d\n", K->name, rc16, rc24);

    int32_t (*f32o16)(const int32_t *, const kq_hist32 *) = K->fir32_o16;
    int32_t (*f32o24)(const int32_t *, const kq_hist32 *) = K->fir32_o24;
    int32_t (*f32x2o16)(const int32_t *, const kq_hist32 *) = K->fir32x2_o16;
    int32_t (*f32x2o24)(const int32_t *, const kq_hist32 *) = K->fir32x2_o24;
    int32_t (*f16o16)(const int16_t *, const kq_hist16 *) = K->fir16_o16;
    int32_t (*f16o24)(const int16_t *, const kq_hist16 *) = K->fir16_o24;
    void (*push32)(kq_hist32 *, int32_t) = K->push32;
    void (*push16)(kq_hist16 *, int16_t) = K->push16;
    int (*q5e)(int32_t, int32_t, const kq_qtab *) = K->q5_enc;
    int32_t (*q5d)(int, int32_t, const kq_qtab *) = K->q5_dec;
    int32_t (*envl)(kq_env *, int, const kq_qtab *) = K->env_log;
    int32_t (*envm)(kq_env *, int, const kq_qtab *) = K->env_mul;
    void (*lms)(int32_t *, const kq_hist32 *, int, int32_t, int32_t, int) = K->sslms;

    for (int pass = 0; pass < 2; pass++) {
        const int last = pass == 1;
        memset(st, 0, sizeof(st));
        K->hist32_init(&h, 24);
        K->hist16_init(&h16, 24);
        memset(lms8, 0, sizeof(lms8));
        memset(lms16, 0, sizeof(lms16));
        kq_env e1 = {.elog = -12 * 65536, .env = 1 << 19}, e2 = e1;
        int32_t v = 0, w = 0;

        /* per-sample kernels */
        for (int i = 0; i < KQ_FRAME * 4; i++) {
            TIME(st[T_F32O16], v = f32o16(a16, &h));
            TIME(st[T_F32O24], v = f32o24(a24, &h));
            TIME(st[T_F32X2O16], w = f32x2o16(a16, &h));
            TIME(st[T_F32X2O24], w = f32x2o24(a24, &h));
            TIME(st[T_F16O16], w = f16o16(b16, &h16));
            TIME(st[T_F16O24], w = f16o24(b24, &h16));
            TIME(st[T_F32X2O12], w = K->fir32x2_o12(a12c, &h));
            TIME(st[T_F16O12], w = K->fir16_o12(b12, &h16));
            int32_t e = x[i] - v;
            int id;
            TIME(st[T_Q5ENC], id = q5e(e, e1.env, qt));
            TIME(st[T_Q5DEC], w = q5d(id, e1.env, qt));
            TIME(st[T_ENVLOG], envl(&e1, id, qt));
            TIME(st[T_ENVMUL], envm(&e2, id, qt));
            TIME(st[T_LMS8], lms(lms8, &h, 8, e, 1 << 12, 10));
            TIME(st[T_LMS16], lms(lms16, &h, 16, e, 1 << 12, 10));
            TIME(st[T_PUSH32], push32(&h, x[i]));
            TIME(st[T_PUSH16], push16(&h16, (int16_t)(x[i] >> 16)));
            sink = v ^ w;
        }

        /* per-frame kernels */
        K->codec_init(&ce16, 16, qt);
        K->codec_init(&cd16, 16, qt);
        K->codec_init(&ce24, 24, qt);
        K->codec_init(&cd24, 24, qt);
        K->fwd_init(&fe12, 12, qt);
        K->fwd_init(&fd12, 12, qt);
        K->fwd_init(&fe16, 16, qt);
        K->fwd_init(&fd16, 16, qt);
        fail16 = fail24 = 0;
        for (int f = 0; f < NFR; f++) {
            const int32_t *xf = x + f * KQ_FRAME;
            int rc;
            TIME(st[T_BLK16], K->fir32_blk_o16(a16, xf, ybuf, KQ_FRAME));
            TIME(st[T_BLK24], K->fir32_blk_o24(a24, xf, ybuf, KQ_FRAME));
            TIME(st[T_BLK12], K->fir32_blk_o12(a12c, xf, ybuf, KQ_FRAME));
            TIME(st[T_WIN], K->win_apply(xf, kq_win240, wbuf, KQ_FRAME));
            TIME(st[T_AC13], K->autocorr(xf, kq_win240, r, 13));
            K->lagwin(r, 13, kq_lagw, kq_wnc);
            TIME(st[T_LPC12], rc = K->lpc(r, 12, kq_gpow, at, kt));
            if (rc == 0) {
                TIME(st[T_L2F12], rc = K->lpc_to_lsf(at, 12, lsf12));
            }
            TIME(st[T_F2L12], K->lsf_to_lpc(lsf12, 12, at));
            TIME(st[T_AC17], K->autocorr(xf, kq_win240, r, 17));
            K->lagwin(r, 17, kq_lagw, kq_wnc);
            if (K->lpc(r, 16, kq_gpow, at, kt) == 0) {
                TIME(st[T_L2F16], rc = K->lpc_to_lsf(at, 16, lsf16));
            }
            TIME(st[T_F2L16], K->lsf_to_lpc(lsf16, 16, at));
            for (int sb = 0; sb < KQ_FRAME / KQ_SUB; sb++) {
                int si;
                TIME(st[T_SFENC], si = K->sf_enc(xf + sb * KQ_SUB, KQ_SUB));
                TIME(st[T_SFDEC], sink = K->sf_dec(si));
            }
            for (int pk = 0; pk < KQ_FRAME / KQ_PKT; pk++) {
                const int32_t *xp = xf + pk * KQ_PKT;
                TIME(st[T_FENC12], K->fwd_enc(&fe12, xp, ibuf, sfb, lsf12));
                TIME(st[T_FDEC12], K->fwd_dec(&fd12, ibuf, sfb, lsf12, ydec));
                if (last && memcmp(fe12.hy.buf, fd12.hy.buf, sizeof(fe12.hy.buf))) {
                    bp_print("BENCH,error,var=%s,what=fwd_dec_ne_enc_o12,frame=%d\n", K->name, f);
                }
                TIME(st[T_FENC16], K->fwd_enc(&fe16, xp, ibuf, sfb, lsf16));
                TIME(st[T_FDEC16], K->fwd_dec(&fd16, ibuf, sfb, lsf16, ydec));
                if (last && memcmp(fe16.hy.buf, fd16.hy.buf, sizeof(fe16.hy.buf))) {
                    bp_print("BENCH,error,var=%s,what=fwd_dec_ne_enc_o16,frame=%d\n", K->name, f);
                }
            }
            TIME(st[T_AC], K->autocorr(xf, kq_win240, r, KQ_NLAG));
            memcpy(rw, r, sizeof(r));
            TIME(st[T_LAGW], K->lagwin(rw, KQ_NLAG, kq_lagw, kq_wnc));
            TIME(st[T_LPC16], rc = K->lpc(rw, 16, kq_gpow, at, kt));
            fail16 += rc != 0;
            TIME(st[T_LPC24], rc = K->lpc(rw, 24, kq_gpow, at, kt));
            fail24 += rc != 0;
            TIME(st[T_ENC16], K->enc_block(&ce16, xf, ibuf, ybuf, KQ_FRAME));
            TIME(st[T_UPD16E], K->codec_update(&ce16, ybuf));
            TIME(st[T_DEC16], K->dec_block(&cd16, ibuf, ydec, KQ_FRAME));
            TIME(st[T_UPD16D], K->codec_update(&cd16, ydec));
            if (last && memcmp(ybuf, ydec, sizeof(ydec))) {
                bp_print("BENCH,error,var=%s,what=dec_ne_enc_o16,frame=%d\n", K->name, f);
            }
            TIME(st[T_ENC24], K->enc_block(&ce24, xf, ibuf, ybuf, KQ_FRAME));
            TIME(st[T_UPD24E], K->codec_update(&ce24, ybuf));
            TIME(st[T_DEC24], K->dec_block(&cd24, ibuf, ydec, KQ_FRAME));
            TIME(st[T_UPD24D], K->codec_update(&cd24, ydec));
            if (last && memcmp(ybuf, ydec, sizeof(ydec))) {
                bp_print("BENCH,error,var=%s,what=dec_ne_enc_o24,frame=%d\n", K->name, f);
            }
        }
    }
    for (int t = 0; t < T_N; t++) {
        uint32_t avg = st[t].n ? (uint32_t)((st[t].sum + st[t].n / 2) / st[t].n) : 0;
        bp_print("BENCH,res,var=%s,op=%s,n=%u,avg=%u,max=%u,spc=%u\n", K->name, tname[t], (unsigned)st[t].n,
                 (unsigned)avg, (unsigned)st[t].max, (unsigned)tspc[t]);
    }
    bp_print("BENCH,lpcfail,var=%s,lpc16=%d,lpc24=%d,frames=%d,codec16_fail=%u,codec24_fail=%u,fwd12_fail=%u,"
             "fwd16_fail=%u,packets=%d\n", K->name, fail16, fail24, NFR, (unsigned)ce16.n_fail, (unsigned)ce24.n_fail,
             (unsigned)fe12.n_fail, (unsigned)fe16.n_fail, NFR * KQ_FRAME / KQ_PKT);
}

int kbench_run(void)
{
    int bad = 0;
    uint32_t crc[KQ_NTEST];

    calib();
    gen_signal();
#ifdef __ARM_FEATURE_DSP
    const int dsp = 1;
#else
    const int dsp = 0;
#endif
    bp_print("BENCH,info,overhead=%u,dsp=%d,ntest=%d,nvar=%d\n", (unsigned)overhead, dsp, KQ_NTEST, NV);
    for (int v = 0; v < NV; v++) {
        bench_variant(V[v].api);
    }
    for (int v = 0; v < NV; v++) {
        const kq_api *K = V[v].api;
        uint32_t t0 = bp_cycles();
        int n = (V[v].cpath ? kq_suite_c : kq_suite_arm)(K, crc, KQ_NTEST);
        uint32_t t1 = bp_cycles();
        int pass = 0;
        for (int i = 0; i < KQ_NTEST; i++) {
            if (i < n && crc[i] == kq_golden[i]) {
                pass++;
            } else {
                bp_print("BENCH,cmp,var=%s,test=%s,got=%08x,exp=%08x\n", K->name, kq_test_names[i],
                         (unsigned)(i < n ? crc[i] : 0), (unsigned)kq_golden[i]);
            }
        }
        bad += KQ_NTEST - pass;
        bp_print("BENCH,suite,var=%s,arm=%d,pass=%d,fail=%d,cycles=%u\n", K->name, K->arm, pass, KQ_NTEST - pass,
                 (unsigned)(t1 - t0));
    }
    bp_print("BENCH,done,bad=%d\n", bad);
    return bad;
}
