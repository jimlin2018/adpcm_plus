/*
 * kq_suite.c - correctness suite (own translation unit).
 *
 * Compiled once per primitive path: the primitives (kq_ops.h) are tested inline in the path
 * this file is compiled for (ARM, or C with KQ_FORCE_C); the kernels are reached through the
 * kq_api table given at run time. Function name: KQ_SUITE_NAME (default kq_suite).
 *
 * Runs every primitive and kernel of this variant on deterministic integer vectors
 * (xorshift32 random + edge / saturation corners + integer AR "audio") and returns one
 * CRC32 per test (names: kq_test_names). The same suite compiled for the ARM path on the
 * target and for the C path on the PC must give identical CRCs (bit-exact).
 * No floating point, no libc beyond memset/memcpy.
 */
#include <string.h>
#include "kq.h"
#include "kq_ops.h"

#ifndef KQ_SUITE_NAME
#define KQ_SUITE_NAME kq_suite
#endif

typedef struct {
    uint32_t c;
} kq_crc;

static void crc_put(kq_crc *s, const void *p, uint32_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint32_t c = s->c;
    for (uint32_t i = 0; i < n; i++) {
        c ^= b[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
        }
    }
    s->c = c;
}

static void crc_u32(kq_crc *s, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    crc_put(s, b, 4);
}

static void crc_i64(kq_crc *s, int64_t v)
{
    crc_u32(s, (uint32_t)v);
    crc_u32(s, (uint32_t)((uint64_t)v >> 32));
}

static uint32_t rnd_s;

static uint32_t rnd(void)
{
    uint32_t x = rnd_s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return rnd_s = x;
}

/* random value with random magnitude (exponent uniform), so small values are exercised */
static int32_t rnd_mag(void)
{
    uint32_t v = rnd();
    int sh = (int)(rnd() % 32u);
    return (int32_t)v >> sh;
}

static const int32_t edges[] = {
    0, 1, -1, 2, -2, INT32_MAX, INT32_MIN, INT32_MAX - 1, INT32_MIN + 1, 0x7fff, 0x8000, -0x8000, -0x8001,
    0xffff, 0x10000, -0x10000, 1 << 26, -(1 << 26), (1 << 26) - 1, 1 << 27, -(1 << 27), 0x40000000, -0x40000000,
    0x3fffffff, (int32_t)0x80008000u, 0x7fff7fff, (int32_t)0x80007fffu, 0x7fff8000,
};
#define NEDGE ((int)(sizeof(edges) / sizeof(edges[0])))

#define NOPR 3000

/* integer test signals, Q31 */
enum { SIG_AR, SIG_AR_QUIET, SIG_WHITE, SIG_EDGE, SIG_TONE, SIG_SILENCE, SIG_N };

static void gen_sig(int32_t *x, int n, int kind, uint32_t seed)
{
    rnd_s = seed;
    int64_t y1 = 0, y2 = 0;
    for (int i = 0; i < n; i++) {
        int32_t v;
        switch (kind) {
        case SIG_AR:
        case SIG_AR_QUIET: {
            /* 2-pole resonator (r = 0.98, slowly changing frequency) + 4th order colour */
            int32_t c1 = 31000 + (int32_t)((i / 64) % 32) * 40;      /* Q14 2 r cos w */
            int32_t c2 = 15735;                                       /* Q14 r^2 */
            int64_t e = (int32_t)rnd() >> 6;
            int64_t y = ((c1 * y1 - c2 * y2) >> 14) + e;
            y = y > (1ll << 34) ? (1ll << 34) : y < -(1ll << 34) ? -(1ll << 34) : y;
            y2 = y1;
            y1 = y;
            int64_t o = kind == SIG_AR ? y >> 3 : y >> 15;
            v = o > INT32_MAX ? INT32_MAX : o < INT32_MIN ? INT32_MIN : (int32_t)o;
            break;
        }
        case SIG_WHITE:
            v = (int32_t)rnd();
            break;
        case SIG_EDGE: {
            int ph = (i / 37) % 5;
            v = ph == 0 ? INT32_MAX : ph == 1 ? INT32_MIN : ph == 2 ? ((i & 1) ? INT32_MAX : INT32_MIN)
                : ph == 3 ? ((i % 11) == 0 ? INT32_MAX : 0) : edges[rnd() % NEDGE];
            break;
        }
        case SIG_TONE: {
            /* undamped integer oscillator (r = 1): nearly a pure sinusoid, LPC must fail or cope */
            if (i == 0) {
                y1 = 0;
                y2 = -(1ll << 29);
            }
            int64_t y = (31500 * y1 >> 14) - y2;
            y2 = y1;
            y1 = y;
            v = (int32_t)(y > INT32_MAX ? INT32_MAX : y < INT32_MIN ? INT32_MIN : y);
            break;
        }
        default:
            v = 0;
        }
        x[i] = v;
    }
}

static int32_t sbuf[KQ_FRAME * 8 + KQ_MAXORD];
static int32_t ybuf[KQ_FRAME * 8];

/* random coefficients with sum|a| < 16 (Q27), one third of the sets at the limit */
static void rnd_coef(int32_t *a, int n, int mode)
{
    int32_t lim = (int32_t)(0x7fffffff / (uint32_t)n) - 1;
    for (int k = 0; k < n; k++) {
        if (mode == 0) {
            a[k] = (int32_t)(rnd() % (2u * (uint32_t)lim + 1u)) - lim;
        } else if (mode == 1) {
            a[k] = (rnd() & 1) ? lim : -lim;
        } else {
            a[k] = (int32_t)(rnd() % (uint32_t)(lim / 8)) - lim / 16;
        }
    }
}

int KQ_SUITE_NAME(const kq_api *K, uint32_t *crc_out, int max)
{
    kq_crc c[KQ_NTEST];
    for (int i = 0; i < KQ_NTEST; i++) {
        c[i].c = 0xffffffffu;
    }

    /* ---------------- primitives: all edge pairs + random pairs */
    rnd_s = 0x12345678u;
    for (int t = 0; t < NEDGE * NEDGE + NOPR; t++) {
        int32_t a, b;
        if (t < NEDGE * NEDGE) {
            a = edges[t / NEDGE];
            b = edges[t % NEDGE];
        } else {
            a = (t & 1) ? (int32_t)rnd() : rnd_mag();
            b = (t & 2) ? (int32_t)rnd() : rnd_mag();
        }
        int64_t acc = (int64_t)(((uint64_t)(uint32_t)a << 32) | (uint32_t)b);
        crc_u32(&c[0], (uint32_t)kq_qadd(a, b));
        crc_u32(&c[1], (uint32_t)kq_qsub(a, b));
        crc_u32(&c[2], (uint32_t)KQ_SSAT(a, 16));
        crc_u32(&c[2], (uint32_t)KQ_SSAT(b, 27));
        crc_u32(&c[2], (uint32_t)KQ_SSAT(a >> 3, 1));
        crc_u32(&c[3], (uint32_t)kq_clz((uint32_t)a));
        crc_u32(&c[3], (uint32_t)kq_norm64(acc));
        crc_i64(&c[4], kq_smull(a, b));
        crc_i64(&c[5], kq_smlal(acc, a, b));
        crc_i64(&c[5], kq_smlal(INT64_MAX, a, b));
        crc_i64(&c[6], kq_smlald(acc, (uint32_t)a, (uint32_t)b));
        crc_i64(&c[6], kq_smlald(INT64_MIN, (uint32_t)a, (uint32_t)b));
        crc_u32(&c[7], (uint32_t)kq_smmulr(a, b));
        crc_u32(&c[8], (uint32_t)kq_sat_shr27(acc));
        crc_u32(&c[8], (uint32_t)kq_sat_shr27(kq_smull(a, b)));
        crc_u32(&c[8], (uint32_t)kq_sat_shr27((int64_t)((uint64_t)(int64_t)a << 26) + b));
        crc_u32(&c[24], (uint32_t)kq_smulwb(a, b));
    }

    /* ---------------- FIR per sample (32-bit, 1 and 2 accumulators) */
    {
        static kq_hist32 h;
        int32_t a16[16], a24[24];
        for (int kind = 0; kind < SIG_N; kind++) {
            gen_sig(sbuf, 1200, kind, 0x1000u + kind);
            for (int mode = 0; mode < 3; mode++) {
                rnd_s = 0x777u + kind * 3 + mode;
                rnd_coef(a16, 16, mode);
                rnd_coef(a24, 24, mode);
                K->hist32_init(&h, 16);
                for (int i = 0; i < 1200; i++) {
                    int32_t p = K->fir32_o16(a16, &h);
                    crc_u32(&c[9], (uint32_t)p);
                    crc_u32(&c[11], (uint32_t)(p ^ K->fir32x2_o16(a16, &h)));
                    K->push32(&h, sbuf[i]);
                }
                K->hist32_init(&h, 24);
                for (int i = 0; i < 1200; i++) {
                    int32_t p = K->fir32_o24(a24, &h);
                    crc_u32(&c[10], (uint32_t)p);
                    crc_u32(&c[11], (uint32_t)(p ^ K->fir32x2_o24(a24, &h)));
                    K->push32(&h, sbuf[i]);
                }
            }
        }
    }

    /* ---------------- FIR per sample (16-bit, SMLALD) */
    {
        static kq_hist16 h;
        int16_t a16[16], a24[24];
        for (int kind = 0; kind < SIG_N; kind++) {
            gen_sig(sbuf, 1200, kind, 0x2000u + kind);
            for (int mode = 0; mode < 3; mode++) {
                rnd_s = 0x999u + kind * 3 + mode;
                for (int k = 0; k < 24; k++) {
                    int16_t v = mode == 0 ? (int16_t)rnd() : mode == 1 ? ((rnd() & 1) ? 32767 : -32768) : (int16_t)((int16_t)rnd() >> 4);
                    if (k < 16) {
                        a16[k] = v;
                    }
                    a24[k] = v;
                }
                K->hist16_init(&h, 16);
                for (int i = 0; i < 1200; i++) {
                    crc_u32(&c[12], (uint32_t)K->fir16_o16(a16, &h));
                    K->push16(&h, (int16_t)(sbuf[i] >> 16));
                }
                K->hist16_init(&h, 24);
                for (int i = 0; i < 1200; i++) {
                    crc_u32(&c[13], (uint32_t)K->fir16_o24(a24, &h));
                    K->push16(&h, (int16_t)(sbuf[i] >> 16));
                }
            }
        }
    }

    /* ---------------- block FIR (must equal the per-sample FIR) */
    {
        static kq_hist32 h;
        int32_t a[24];
        for (int kind = 0; kind < SIG_N; kind++) {
            for (int ord = 16; ord <= 24; ord += 8) {
                gen_sig(sbuf, KQ_FRAME * 2 + KQ_MAXORD, kind, 0x3000u + kind);
                rnd_s = 0x55u + kind + ord;
                rnd_coef(a, ord, kind % 3);
                const int32_t *x = sbuf + KQ_MAXORD;
                if (ord == 16) {
                    K->fir32_blk_o16(a, x, ybuf, KQ_FRAME * 2);
                } else {
                    K->fir32_blk_o24(a, x, ybuf, KQ_FRAME * 2);
                }
                K->hist32_init(&h, ord);
                for (int i = -ord; i < 0; i++) {
                    K->push32(&h, x[i]);
                }
                uint32_t bad = 0;
                for (int i = 0; i < KQ_FRAME * 2; i++) {
                    int32_t p = ord == 16 ? K->fir32_o16(a, &h) : K->fir32_o24(a, &h);
                    bad += p != ybuf[i];
                    K->push32(&h, x[i]);
                }
                crc_put(&c[14], ybuf, KQ_FRAME * 2 * 4);
                crc_u32(&c[14], bad);
            }
        }
    }

    /* ---------------- autocorrelation, lag window + Levinson 16 / 24, pathological inputs */
    {
        int32_t r[KQ_NLAG], rw[KQ_NLAG], a[KQ_MAXORD], k[KQ_MAXORD];
        for (int kind = 0; kind < SIG_N; kind++) {
            gen_sig(sbuf, KQ_FRAME * 8, kind, 0x4000u + kind);
            for (int f = 0; f < 8; f++) {
                for (int w = 0; w < 2; w++) {
                    int rc = K->autocorr(sbuf + f * KQ_FRAME, w ? kq_win240 : 0, r, KQ_NLAG);
                    crc_u32(&c[15], (uint32_t)rc);
                    crc_put(&c[15], r, sizeof(r));
                    memcpy(rw, r, sizeof(r));
                    K->lagwin(rw, KQ_NLAG, kq_lagw, kq_wnc);
                    crc_put(&c[16], rw, sizeof(rw));
                    for (int g = 0; g < 2; g++) {
                        memset(a, 0x5a, sizeof(a));
                        memset(k, 0x5a, sizeof(k));
                        rc = K->lpc(rw, 16, g ? kq_gpow : 0, a, k);
                        crc_u32(&c[16], (uint32_t)rc);
                        crc_put(&c[16], a, sizeof(a));
                        crc_put(&c[16], k, sizeof(k));
                        memset(a, 0x5a, sizeof(a));
                        rc = K->lpc(rw, 24, g ? kq_gpow : 0, a, k);
                        crc_u32(&c[17], (uint32_t)rc);
                        crc_put(&c[17], a, sizeof(a));
                        crc_put(&c[17], k, sizeof(k));
                        /* raw (no lag window / wnc): more failures expected */
                        rc = K->lpc(r, 24, 0, a, k);
                        crc_u32(&c[18], (uint32_t)rc);
                        crc_put(&c[18], a, sizeof(a));
                    }
                    int16_t a12[KQ_MAXORD];
                    crc_u32(&c[17], (uint32_t)K->a27_to_q12(a, a12, 24));
                    crc_put(&c[17], a12, sizeof(a12));
                }
            }
        }
        /* hand-made pathological sets */
        rnd_s = 0xabcdu;
        for (int t = 0; t < 64; t++) {
            for (int i = 0; i < KQ_NLAG; i++) {
                r[i] = t < 8 ? (t == 0 ? 0 : t == 1 ? -5 : (1 << 29)) : (int32_t)(rnd() >> 2) - (1 << 29);
            }
            if (t >= 8) {
                r[0] = (1 << 29) + (int32_t)(rnd() >> 3);
            }
            int rc = K->lpc(r, (t & 1) ? 24 : 16, kq_gpow, a, k);
            crc_u32(&c[18], (uint32_t)rc);
            crc_put(&c[18], a, sizeof(a));
        }
    }

    /* ---------------- quantizer encode / decode over env sweep and edge residuals */
    {
        const kq_qtab *t = &kq_qtab_placeholder;
        rnd_s = 0x5151u;
        for (int i = 0; i < 20000; i++) {
            /* one rnd() per statement: the evaluation order of two calls in one expression is
             * unspecified (x86 and ARM GCC differ) */
            uint32_t r1 = rnd();
            uint32_t r2 = rnd();
            int32_t env = i < 2000 ? edges[i % NEDGE] & 0x7fffffff : (int32_t)(r1 >> (1 + r2 % 24));
            int32_t e = i < 2000 ? edges[(i / NEDGE) % NEDGE] : (i & 1) ? rnd_mag() : (int32_t)rnd();
            if (env < 1) {
                env = 1;
            }
            int id = K->q5_enc(e, env, t);
            crc_u32(&c[19], (uint32_t)id);
            crc_u32(&c[19], (uint32_t)K->q5_dec(id, env, t));
            crc_u32(&c[19], (uint32_t)K->q5_dec(i & 31, env, t));
        }
    }

    /* ---------------- envelope update: random indices, long top-level runs (max clamp), zero runs */
    {
        const kq_qtab *t = &kq_qtab_placeholder;
        kq_env e1 = {.elog = -12 * 65536, .env = 0}, e2 = {.elog = 0, .env = 1 << 20};
        rnd_s = 0x6262u;
        for (int i = 0; i < 20000; i++) {
            int ph = (i / 500) % 4;
            int id = ph == 0 ? (int)(rnd() & 31) : ph == 1 ? 15 + 16 * (int)(rnd() & 1) : ph == 2 ? (int)(rnd() & 16) : (int)(rnd() % 6);
            crc_u32(&c[20], (uint32_t)K->env_log(&e1, id, t));
            crc_u32(&c[20], (uint32_t)e1.elog);
            crc_u32(&c[21], (uint32_t)K->env_mul(&e2, id, t));
        }
    }

    /* ---------------- sign-sign LMS, order 8 / 12 / 16, predicting an AR signal */
    {
        static kq_hist32 h;
        int32_t a[16];
        for (int ord = 8; ord <= 16; ord += 4) {
            for (int kind = 0; kind < SIG_N; kind++) {
                gen_sig(sbuf, 1200, kind, 0x7000u + kind);
                memset(a, 0, sizeof(a));
                K->hist32_init(&h, 16);
                for (int i = 0; i < 1200; i++) {
                    int32_t p = K->fir32_o16(a, &h);
                    int32_t e = kq_qsub(sbuf[i], p);
                    K->sslms(a, &h, ord, e, 1 << 12, 10);
                    K->push32(&h, sbuf[i]);
                    crc_u32(&c[22], (uint32_t)p);
                }
                crc_put(&c[22], a, sizeof(a));
            }
        }
    }

    /* ---------------- codec model: encoder + decoder, update every 240 samples on y */
    {
        static kq_codec ce, cd;
        static uint8_t idx[KQ_FRAME];
        static int32_t ye[KQ_FRAME], yd[KQ_FRAME];
        for (int ord = 16; ord <= 24; ord += 8) {
            for (int kind = 0; kind < SIG_N; kind++) {
                gen_sig(sbuf, KQ_FRAME * 8, kind, 0x8000u + kind);
                K->codec_init(&ce, ord, &kq_qtab_placeholder);
                K->codec_init(&cd, ord, &kq_qtab_placeholder);
                uint32_t bad = 0;
                for (int f = 0; f < 8; f++) {
                    K->enc_block(&ce, sbuf + f * KQ_FRAME, idx, ye, KQ_FRAME);
                    K->dec_block(&cd, idx, yd, KQ_FRAME);
                    for (int i = 0; i < KQ_FRAME; i++) {
                        bad += ye[i] != yd[i];
                    }
                    int rc1 = K->codec_update(&ce, ye);
                    int rc2 = K->codec_update(&cd, yd);
                    crc_put(&c[23], idx, KQ_FRAME);
                    crc_put(&c[23], yd, sizeof(yd));
                    crc_u32(&c[23], (uint32_t)rc1);
                    bad += rc1 != rc2;
                }
                crc_put(&c[23], ce.a, sizeof(ce.a));
                crc_u32(&c[23], ce.n_fail);
                crc_u32(&c[23], bad);
            }
        }
    }

    /* ---------------- order 12 FIRs (forward scheme) */
    {
        static kq_hist32 h;
        static kq_hist16 h16;
        int32_t a[12];
        int16_t a12[12];
        for (int kind = 0; kind < SIG_N; kind++) {
            gen_sig(sbuf, KQ_FRAME * 2 + KQ_MAXORD, kind, 0x9000u + kind);
            rnd_s = 0x9900u + kind;
            rnd_coef(a, 12, kind % 3);
            for (int k = 0; k < 12; k++) {
                a12[k] = (int16_t)rnd();
            }
            const int32_t *x = sbuf + KQ_MAXORD;
            K->fir32_blk_o12(a, x, ybuf, KQ_FRAME * 2);
            K->hist32_init(&h, 12);
            K->hist16_init(&h16, 12);
            for (int i = -12; i < 0; i++) {
                K->push32(&h, x[i]);
            }
            uint32_t bad = 0;
            for (int i = 0; i < KQ_FRAME * 2; i++) {
                int32_t p = K->fir32x2_o12(a, &h);
                bad += p != ybuf[i];
                crc_u32(&c[25], (uint32_t)p);
                crc_u32(&c[25], (uint32_t)K->fir16_o12(a12, &h16));
                K->push32(&h, x[i]);
                K->push16(&h16, (int16_t)(x[i] >> 16));
            }
            crc_u32(&c[25], bad);
        }
    }

    /* ---------------- window multiply */
    for (int kind = 0; kind < SIG_N; kind++) {
        gen_sig(sbuf, KQ_FRAME, kind, 0xa000u + kind);
        K->win_apply(sbuf, kq_win240, ybuf, KQ_FRAME);
        crc_put(&c[26], ybuf, KQ_FRAME * 4);
    }

    /* ---------------- LPC -> LSF -> LPC (orders 12 / 16) */
    {
        int32_t r[KQ_NLAG], a[KQ_MAXORD], k[KQ_MAXORD], a2[KQ_MAXORD];
        int16_t lsf[KQ_MAXORD];
        for (int kind = 0; kind < SIG_N; kind++) {
            gen_sig(sbuf, KQ_FRAME * 8, kind, 0xb000u + kind);
            for (int f = 0; f < 8; f++) {
                for (int ord = 12; ord <= 16; ord += 4) {
                    if (K->autocorr(sbuf + f * KQ_FRAME, kq_win240, r, ord + 1) < 0) {
                        continue;
                    }
                    K->lagwin(r, ord + 1, kq_lagw, kq_wnc);
                    int rc = K->lpc(r, ord, kq_gpow, a, k);
                    crc_u32(&c[27], (uint32_t)rc);
                    if (rc) {
                        continue;
                    }
                    memset(lsf, 0, sizeof(lsf));
                    rc = K->lpc_to_lsf(a, ord, lsf);
                    crc_u32(&c[27], (uint32_t)rc);
                    crc_put(&c[27], lsf, sizeof(lsf));
                    K->lsf_to_lpc(lsf, ord, a2);
                    crc_put(&c[28], a2, (uint32_t)ord * 4);
                }
            }
        }
        /* random sorted LSF sets, minimum spacing 64 (about 47 Hz) */
        rnd_s = 0xb5b5u;
        for (int t = 0; t < 200; t++) {
            int ord = (t & 1) ? 16 : 12;
            int32_t w = 0;
            for (int i = 0; i < ord; i++) {
                int32_t room = 32700 - w - (ord - i) * 64;
                w += 64 + (int32_t)(rnd() % (uint32_t)(room / (ord - i) * 2 + 1));
                if (w > 32700 - (ord - i - 1) * 64) {
                    w = 32700 - (ord - i - 1) * 64;
                }
                lsf[i] = (int16_t)w;
            }
            K->lsf_to_lpc(lsf, ord, a2);
            crc_put(&c[28], a2, (uint32_t)ord * 4);
            int16_t l2[KQ_MAXORD];
            crc_u32(&c[28], (uint32_t)K->lpc_to_lsf(a2, ord, l2));
            crc_put(&c[28], l2, (uint32_t)ord * 2);
        }
    }

    /* ---------------- scale factor encode / decode */
    rnd_s = 0xc3c3u;
    for (int t = 0; t < 2000; t++) {
        int sh = (int)(rnd() % 31u);
        for (int i = 0; i < 40; i++) {
            ybuf[i] = t < 32 ? edges[(t + i) % NEDGE] : (int32_t)rnd() >> sh;
        }
        crc_u32(&c[29], (uint32_t)K->sf_enc(ybuf, 40));
        crc_u32(&c[29], (uint32_t)K->sf_dec(t & 31));
    }

    /* ---------------- forward codec model: encoder + decoder (orders 12 / 16) */
    {
        static kq_fwd fe, fd;
        uint8_t idx[KQ_PKT], sf[KQ_NSUB];
        int16_t lsf[16];
        for (int ord = 12; ord <= 16; ord += 4) {
            for (int kind = 0; kind < SIG_N; kind++) {
                gen_sig(sbuf, KQ_PKT * 16, kind, 0xd000u + kind);
                K->fwd_init(&fe, ord, &kq_qtab_placeholder);
                K->fwd_init(&fd, ord, &kq_qtab_placeholder);
                uint32_t bad = 0;
                for (int pk = 0; pk < 16; pk++) {
                    K->fwd_enc(&fe, sbuf + pk * KQ_PKT, idx, sf, lsf);
                    K->fwd_dec(&fd, idx, sf, lsf, ybuf);
                    bad += memcmp(fe.hy.buf, fd.hy.buf, sizeof(fe.hy.buf)) != 0 || fe.hy.pos != fd.hy.pos;
                    crc_put(&c[30], idx, KQ_PKT);
                    crc_put(&c[30], sf, KQ_NSUB);
                    crc_put(&c[30], lsf, (uint32_t)ord * 2);
                    crc_put(&c[30], ybuf, KQ_PKT * 4);
                }
                crc_u32(&c[30], fe.n_fail);
                crc_u32(&c[30], bad);
            }
        }
    }

    int n = max < KQ_NTEST ? max : KQ_NTEST;
    for (int i = 0; i < n; i++) {
        crc_out[i] = ~c[i].c;
    }
    return n;
}
