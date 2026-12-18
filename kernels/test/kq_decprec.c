/*
 * kq_decprec.c - PC precision study of the decoder synthesis: Q15 history (SMLALD) vs Q31 history.
 *
 *  kq_decprec ORDER IN.i32 OUT_PREFIX [STREAM.c NAME]
 *
 * IN.i32: mono 48 kHz, Q31 samples (tools/kernels_decprec.py writes them, 1 s of silence appended).
 * A simple encoder model of our own (forward LPC per packet: window + autocorr + lag window +
 * Levinson + LPC->LSF, unquantized LSF; per 40-sample subblock open-loop residual scale factor;
 * closed loop on the Q31 decoder A, no noise feedback) produces idx / sf / LSF streams; then
 *   A  decoder, Q31 history, Q27 coefficients        (packet32)
 *   B  decoder, Q15 history, Q12 coefficients        (packet16)  <- the SMLALD candidate
 *   C  Q31 history with B's Q12 coefficients          (attribution: coefficient part)
 *   F  double-precision decoder (exact cos, double LSF->LPC, double gain and levels, no saturation)
 * Prints one line "prec,..." with the differences and writes OUT_PREFIX.{A,B}.i32 (decoder output)
 * for the squeal check. Zero-excitation limit-cycle test on B and A at 40 points of the clip.
 * With STREAM.c: writes a C file with the first 400 packets (+ a fixed loss pattern) and the CRC32
 * of the A and B outputs on that stream (golden values for the DK).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kq.h"
#include "kq_dec.h"
#include "kq_ops.h"

extern const kq_api kqc_api;
extern const kqd_api kqdc_dapi;

static uint32_t crc32_upd(uint32_t c, const void *p, size_t n)
{
    const uint8_t *b = p;
    c = ~c;
    for (size_t i = 0; i < n; i++) {
        c ^= b[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
        }
    }
    return ~c;
}

/* fixed loss pattern of the DK stream: single losses + a 6-packet burst (past the fade) + a 2-burst */
int kqd_stream_lost(int pk)
{
    return (pk % 37 == 10) || (pk >= 200 && pk < 206) || (pk >= 300 && pk < 302);
}

/* ---------------------------------------------------------------- double reference decoder */
typedef struct {
    double h[16];
    double lp[16], lc[16];
    int order;
} fdec;

static void f_lsf2lpc(const int16_t *lsf, int p, double *a)
{
    double f1[10] = {0}, f2[10] = {0}, x[16];
    int m = p / 2;
    for (int i = 0; i < p; i++) {
        x[i] = cos(M_PI * lsf[i] / 32768.0);
    }
    for (int w = 0; w < 2; w++) {
        double *f = w ? f2 : f1;
        f[0] = 1;
        f[1] = -2 * x[w];
        for (int i = 2; i <= m; i++) {
            double xi = x[2 * (i - 1) + w];
            f[i] = 2 * f[i - 2] - 2 * xi * f[i - 1];
            for (int j = i - 1; j >= 2; j--) {
                f[j] += f[j - 2] - 2 * xi * f[j - 1];
            }
            f[1] -= 2 * xi * f[0];
        }
    }
    for (int i = m; i >= 1; i--) {
        double pp = f1[i] + f1[i - 1], q = f2[i] - f2[i - 1];
        a[i - 1] = -(pp + q) / 2;
        a[p - i] = -(pp - q) / 2;
    }
}

static void f_packet(fdec *d, const uint8_t *idx, const uint8_t *sf, const int16_t *lsf, double *y)
{
    const kq_qtab *t = &kq_qtab_placeholder;
    for (int s = 0; s < KQ_NSUB; s++) {
        int16_t l[16];
        double a[16];
        for (int i = 0; i < d->order; i++) {
            int16_t pv = (int16_t)d->lp[i], cv = lsf[i];
            l[i] = (int16_t)(pv + (((cv - pv) * kq_lsf_w[s]) >> 15));   /* same integer LSF interpolation */
        }
        f_lsf2lpc(l, d->order, a);
        double g = pow(2.0, (KQ_SF_OFF + sf[s] * KQ_SF_STEP) / 65536.0);
        for (int i = 0; i < KQ_SUB; i++) {
            double p = 0;
            for (int j = 0; j < d->order; j++) {
                p += a[j] * d->h[j];
            }
            int id = idx[s * KQ_SUB + i];
            double r = (id & 16 ? -1 : 1) * g * t->lvl[id & 15] / 134217728.0;
            double v = p + r;
            v = v > 1 ? 1 : v < -1 ? -1 : v;
            memmove(d->h + 1, d->h, 15 * sizeof(double));
            d->h[0] = v;
            y[s * KQ_SUB + i] = v;
        }
    }
    for (int i = 0; i < d->order; i++) {
        d->lp[i] = lsf[i];
    }
}

/* ---------------------------------------------------------------- metrics */
typedef struct {
    double se, sr, mx, seg_worst;
    double sseg_e, sseg_r;
    int nseg;
} cmp_t;

static void cmp_add(cmp_t *c, double x, double ref)
{
    double d = x - ref;
    c->se += d * d;
    c->sr += ref * ref;
    c->sseg_e += d * d;
    c->sseg_r += ref * ref;
    c->mx = fabs(d) > c->mx ? fabs(d) : c->mx;
    if (++c->nseg == 960) {   /* 20 ms segments above -50 dBFS mean power */
        if (c->sseg_r / 960 > 1e-5) {
            double r = 10 * log10((c->sseg_e + 1e-30) / c->sseg_r);
            c->seg_worst = r > c->seg_worst ? r : c->seg_worst;
        }
        c->nseg = 0;
        c->sseg_e = c->sseg_r = 0;
    }
}

static double cdb(const cmp_t *c) { return 10 * log10((c->se + 1e-30) / (c->sr + 1e-30)); }
static double mdb(const cmp_t *c) { return 20 * log10(c->mx + 1e-30); }

/* zero excitation from the current state: returns max |y| (Q15 LSB) over the last 40 samples after 1 s */
static double limit_cycle(const kq_dec *src, int b16)
{
    static kq_dec d;
    static const uint8_t zidx[KQ_SUB] = {0};
    int32_t y[KQ_SUB];
    d = *src;
    memset(d.tq32, 0, sizeof(d.tq32));
    memset(d.tq16, 0, sizeof(d.tq16));
    for (int k = 0; k < 1200; k++) {
        (b16 ? kqdc_dapi.synth16 : kqdc_dapi.synth32)(&d, zidx, y);
    }
    double mx = 0;
    for (int i = 0; i < KQ_SUB; i++) {
        double v = fabs(y[i] / 65536.0);
        mx = v > mx ? v : mx;
    }
    return mx;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: kq_decprec ORDER IN.i32 OUT_PREFIX [STREAM.c NAME]\n");
        return 2;
    }
    const kq_api *K = &kqc_api;
    const kqd_api *D = &kqdc_dapi;
    const int ord = atoi(argv[1]);
    FILE *f = fopen(argv[2], "rb");
    if (!f) {
        perror(argv[2]);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long ns = ftell(f) / 4;
    fseek(f, 0, SEEK_SET);
    int32_t *x = malloc((size_t)ns * 4);
    if (fread(x, 4, (size_t)ns, f) != (size_t)ns) {
        return 2;
    }
    fclose(f);
    long npk = ns / KQ_PKT;
    char fn[512];
    snprintf(fn, sizeof(fn), "%s.A.i32", argv[3]);
    FILE *fa = fopen(fn, "wb");
    snprintf(fn, sizeof(fn), "%s.B.i32", argv[3]);
    FILE *fb = fopen(fn, "wb");
    FILE *fs = argc > 5 ? fopen(argv[4], "w") : NULL;
    const char *sname = argc > 5 ? argv[5] : "";

    const kq_qtab *qt = &kq_qtab_placeholder;
    static kq_dec ed, da, db, dc, ds_a, ds_b;
    static fdec ff;
    D->init(&ed, ord, qt);
    D->init(&da, ord, qt);
    D->init(&db, ord, qt);
    D->init(&dc, ord, qt);
    D->init(&ds_a, ord, qt);
    D->init(&ds_b, ord, qt);
    memset(&ff, 0, sizeof(ff));
    ff.order = ord;
    for (int i = 0; i < ord; i++) {
        ff.lp[i] = ed.lsf_cur[i];
    }
    int32_t xa[KQ_FRAME + KQ_MAXORD] = {0};
    int16_t lsf[16];
    memcpy(lsf, ed.lsf_cur, sizeof(lsf));
    uint8_t idx[KQ_PKT], sf[KQ_NSUB];
    int32_t ya[KQ_PKT], yb[KQ_PKT], yc[KQ_PKT];
    double yf[KQ_PKT];
    const cmp_t c0 = {.seg_worst = -999};
    cmp_t BA = c0, CA = c0, BC = c0, AF = c0, BF = c0;
    int nfail = 0, nlc = 0;
    double lc_b = 0, lc_a = 0, tail_b = 0, tail_a = 0;
    uint32_t crc_a = 0, crc_b = 0;
    long tail_start = ns - 24000;   /* last 0.5 s of the appended silence */
    if (fs) {
        fprintf(fs, "/* generated by kernels/test/kq_decprec (PC): order %d stream, 400 packets */\n#include <stdint.h>\n", ord);
    }

    for (long pk = 0; pk < npk; pk++) {
        const int32_t *xp = x + pk * KQ_PKT;
        /* ---- encoder model */
        memmove(xa, xa + KQ_PKT, (KQ_FRAME + KQ_MAXORD - KQ_PKT) * 4);
        memcpy(xa + KQ_FRAME + KQ_MAXORD - KQ_PKT, xp, KQ_PKT * 4);
        int32_t r[KQ_NLAG], at[16], kt[16];
        int16_t ln[16];
        if (K->autocorr(xa + KQ_MAXORD, kq_win240, r, ord + 1) == 0) {
            K->lagwin(r, ord + 1, kq_lagw, kq_wnc);
            if (K->lpc(r, ord, kq_gpow, at, kt) == 0 && K->lpc_to_lsf(at, ord, ln) == 0) {
                memcpy(lsf, ln, sizeof(ln));
            } else {
                nfail++;
            }
        }
        memcpy(ed.lsf_prev, ed.lsf_cur, sizeof(ed.lsf_prev));
        memcpy(ed.lsf_cur, lsf, (size_t)ord * 2);
        const int32_t *xs = xa + KQ_FRAME + KQ_MAXORD - KQ_PKT;
        for (int s = 0; s < KQ_NSUB; s++) {
            int32_t res[KQ_SUB];
            D->sub_coef(&ed, s);
            (ord == 12 ? K->fir32_blk_o12 : K->fir32_blk_o16)(ed.a, xs + s * KQ_SUB, res, KQ_SUB);
            for (int i = 0; i < KQ_SUB; i++) {
                res[i] = kq_qsub(xs[s * KQ_SUB + i], res[i]);
            }
            sf[s] = (uint8_t)K->sf_enc(res, KQ_SUB);
            D->deq_table(&ed, sf[s]);
            int32_t g = K->sf_dec(sf[s]);
            for (int i = 0; i < KQ_SUB; i++) {
                int64_t acc = 1 << 26;
                for (int k = 0; k < KQD_HN; k++) {
                    acc = kq_smlal(acc, ed.ar[k], ed.h32[i + k]);
                }
                int32_t p = kq_sat_shr27(acc);
                int id = K->q5_enc(kq_qsub(xs[s * KQ_SUB + i], p), g, qt);
                int32_t v = kq_qadd(p, ed.tq32[id]);
                ed.h32[KQD_HN + i] = v;
                idx[s * KQ_SUB + i] = (uint8_t)id;
            }
            memcpy(ed.h32, ed.h32 + KQ_SUB, KQD_HN * 4);
        }
        /* ---- decoders */
        D->packet32(&da, idx, sf, lsf, ya);
        D->packet16(&db, idx, sf, lsf, yb);
        /* C: Q31 history with the Q12 coefficients */
        memcpy(dc.lsf_prev, dc.lsf_cur, sizeof(dc.lsf_prev));
        memcpy(dc.lsf_cur, lsf, (size_t)ord * 2);
        for (int s = 0; s < KQ_NSUB; s++) {
            D->sub_coef(&dc, s);
            for (int k = 0; k < KQD_HN; k++) {
                dc.ar[k] = (int32_t)dc.ar16[k] * (1 << (27 - KQD_C16_Q));
            }
            D->deq_table(&dc, sf[s]);
            D->synth32(&dc, idx + s * KQ_SUB, yc + s * KQ_SUB);
        }
        f_packet(&ff, idx, sf, lsf, yf);
        for (int i = 0; i < KQ_PKT; i++) {
            double a = ya[i] / 2147483648.0, b = yb[i] / 2147483648.0, c = yc[i] / 2147483648.0;
            cmp_add(&BA, b, a);
            cmp_add(&CA, c, a);
            cmp_add(&BC, b, c);
            cmp_add(&AF, a, yf[i]);
            cmp_add(&BF, b, yf[i]);
            long n = pk * KQ_PKT + i;
            if (n >= tail_start) {
                tail_a = fabs(a * 32768) > tail_a ? fabs(a * 32768) : tail_a;
                tail_b = fabs(b * 32768) > tail_b ? fabs(b * 32768) : tail_b;
            }
        }
        fwrite(ya, 4, KQ_PKT, fa);
        fwrite(yb, 4, KQ_PKT, fb);
        /* encoder reconstruction must equal decoder A (last 16 outputs) */
        if (memcmp(ed.h32, da.h32, KQD_HN * 4) != 0) {
            fprintf(stderr, "encoder / decoder A mismatch at packet %ld\n", pk);
            return 1;
        }
        if (pk % (npk / 40 + 1) == 0 && pk > 8) {
            double l1 = limit_cycle(&db, 1), l2 = limit_cycle(&da, 0);
            lc_b = l1 > lc_b ? l1 : lc_b;
            lc_a = l2 > lc_a ? l2 : lc_a;
            nlc++;
        }
        /* ---- DK stream: 400 packets with the loss pattern, decoded by separate instances */
        if (fs && pk < 400) {
            int lost = kqd_stream_lost((int)pk);
            int32_t y1[KQ_PKT], y2[KQ_PKT];
            if (lost) {
                D->lost32(&ds_a, y1);
                D->lost16(&ds_b, y2);
            } else {
                D->packet32(&ds_a, idx, sf, lsf, y1);
                D->packet16(&ds_b, idx, sf, lsf, y2);
            }
            crc_a = crc32_upd(crc_a, y1, sizeof(y1));
            crc_b = crc32_upd(crc_b, y2, sizeof(y2));
            fprintf(fs, "%s", pk == 0 ? "const uint8_t kqs_idx[400][120] = {\n" : "");
            fprintf(fs, "{");
            for (int i = 0; i < KQ_PKT; i++) {
                fprintf(fs, "%d,", idx[i]);
            }
            fprintf(fs, "},\n");
            static uint8_t sfs[400][3];
            static int16_t lsfs[400][16];
            memcpy(sfs[pk], sf, 3);
            memcpy(lsfs[pk], lsf, sizeof(lsf));
            if (pk == 399 || pk == npk - 1) {
                fprintf(fs, "};\nconst uint8_t kqs_sf[400][3] = {\n");
                for (int q = 0; q <= pk; q++) {
                    fprintf(fs, "{%d,%d,%d},\n", sfs[q][0], sfs[q][1], sfs[q][2]);
                }
                fprintf(fs, "};\nconst int16_t kqs_lsf[400][16] = {\n");
                for (int q = 0; q <= pk; q++) {
                    fprintf(fs, "{");
                    for (int i = 0; i < 16; i++) {
                        fprintf(fs, "%d,", lsfs[q][i]);
                    }
                    fprintf(fs, "},\n");
                }
                fprintf(fs, "};\nconst int kqs_npk = %ld;\nconst int kqs_order = %d;\n", pk + 1, ord);
                fprintf(fs, "const uint32_t kqs_crc32 = 0x%08xu;   /* A: packet32 / lost32 outputs */\n", crc_a);
                fprintf(fs, "const uint32_t kqs_crc16 = 0x%08xu;   /* B: packet16 / lost16 outputs */\n", crc_b);
                fprintf(fs, "const char kqs_name[] = \"%s\";\n", sname);
            }
        }
    }
    fclose(fa);
    fclose(fb);
    if (fs) {
        fclose(fs);
    }
    printf("prec,order=%d,file=%s,pk=%ld,lpc_fail=%d,"
           "BA_dB=%.1f,BA_seg_worst_dB=%.1f,BA_max_dBFS=%.1f,"
           "CA_dB=%.1f,CA_seg_worst_dB=%.1f,BC_dB=%.1f,BC_seg_worst_dB=%.1f,"
           "AF_dB=%.1f,AF_seg_worst_dB=%.1f,BF_dB=%.1f,BF_seg_worst_dB=%.1f,"
           "lc_B_lsb=%.2f,lc_A_lsb=%.4f,lc_n=%d,tail_B_lsb=%.2f,tail_A_lsb=%.4f,sat16=%u\n",
           ord, argv[2], npk, nfail, cdb(&BA), BA.seg_worst, mdb(&BA), cdb(&CA), CA.seg_worst, cdb(&BC),
           BC.seg_worst, cdb(&AF), AF.seg_worst, cdb(&BF), BF.seg_worst, lc_b, lc_a, nlc, tail_b, tail_a,
           db.n_sat16);
    free(x);
    return 0;
}
