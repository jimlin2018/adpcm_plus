/*
 * Own ADPCM, step 1b: FORWARD-adaptive floating-point reference model (double). RØDE's own design; nothing
 * here comes from any third-party codec source. Python harness: tools/fwd_codec.py.
 *
 * Packet (default): 120 samples, 2.5 ms @ 48 kHz
 *   bit 0          intra/reset flag (encoder cold start or intra LSF; with intra_n = 1 every packet is intra)
 *   3 x 5 bit      scale factors, one per 40 samples (log2 quantized, step sf_step, from sf_min_log2)
 *   lsf_total bit  LSF of this packet (scalar, per-coefficient trained tables; inter-frame prediction MA-1 or
 *                  AR leaky, or none = intra; the step-1 final uses intra in every packet)
 *   120 x 5 bit    residual indices (sign + 4 bit magnitude, no zero level)
 *   -> ceil((1 + 15 + 32 + 600) / 8) = 81 B with the default 32-bit LSF allocation
 *
 * Encoder per packet: HPF20 -> asymmetric 240-sample window (previous 120 + current 120; raised-cosine rise
 *   over win_rise samples, quarter-cosine fall over the rest) -> autocorrelation -> lag window + white-noise
 *   correction -> Levinson -> gamma^k -> LSF -> quantize (residual vs mean + beta * previous quantized
 *   residual) -> LSF interpolated per subblock (nsub) between the previous and the current packet ->
 *   A(z) per subblock. Scale factor per 40 samples: open-loop estimate from the A(z) residual of the input,
 *   optionally refined by analysis-by-synthesis over +-sf_search steps. Inside a subblock a small backward
 *   fine adaptation (log2 envelope += jay[|idx|], clamped to +-fine_clamp around the sent value), both
 *   ends identical. Noise feedback (encoder only) as in ref_core.c, from the unquantized analysis A(z).
 * Decoder: dequantize LSF and scale factors, synthesis s = sum a_k s[n-k] + dq. Lost packet: excitation 0
 *   with the previous packet's last coefficients, fade after conceal_full samples within fade_len; next
 *   good packet: crossfade xfade_len from the concealment; LSF predictor uses 0 for the unknown residual.
 *   >= mute_after lost packets or reset: history cleared, fade in over fadein_len.
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define WSMAX 96

#ifndef PKT
#define PKT 120            /* samples per packet (frame format v2: -DPKT=144) */
#endif
#ifndef FLAG_BITS
#define FLAG_BITS 1          /* header flag bit; v2 (-DFLAG_BITS=0): none, every packet intra */
#endif
#define NMAX 24
#define LSFQ 64     /* max levels per LSF coefficient table (6 bit) */
#define SUBMAX 6

typedef struct {
    int order;
    double lagwin_hz, wnc_db, gamma_bw;
    int win_rise;                 /* window rise length (of 240) */
    int nsub;                     /* LSF interpolation subblocks per packet */
    int lsf_bits[NMAX];
    double lsf_mean[NMAX];        /* rad */
    double lsf_beta;              /* MA-1 prediction factor */
    double lsf_tab[NMAX][LSFQ];   /* residual reconstruction levels (ascending), 2^bits used */
    double lsf_min_gap;           /* rad */
    int sf_len, sf_bits;
    double sf_min_log2, sf_step;  /* log2 */
    int sf_search;                /* 0 open loop, k: AbS over +-k steps */
    double sf_bias;               /* log2 offset added to the open-loop estimate */
    double lev[16], thr[15], jay[16];
    double fine_clamp;            /* octaves around the sent scale factor */
    int nf_on, nf_order;
    double nf_g1, nf_g2, nf_tilt;
    double hpf_hz;
    int conceal_full, fade_len, xfade_len, mute_after, fadein_len;
    int lsf_quant;                /* 0: unquantized LSF (training / reference) */
    int lsf_pred;                 /* 0: MA-1 (lsf_beta x previous quantized residual), 1: AR leaky toward
                                     the mean (lsf_beta x (previous LSF - mean)) */
    int intra_n;                  /* every intra_n packets an intra LSF (no prediction, lsf_tab_intra),
                                     flagged by the first header bit; 0 = only at cold start */
    double lsf_tab_intra[NMAX][LSFQ];
    int dd_delay, dd_paths;       /* delayed decision: look-ahead (0 = off), survivor paths */
} fp_par_t;

typedef struct {                  /* synthesis state shared by both ends */
    double h[NMAX];               /* h[0] = s[n-1] */
    double a[SUBMAX][NMAX];       /* A per subblock of the current packet */
    double alast[NMAX];           /* last subblock A of the previous packet (concealment) */
    double lsf_prev[NMAX];        /* dequantized LSF of the previous packet */
    double rq_prev[NMAX];         /* previous quantized LSF residual */
    double e;                     /* log2 envelope */
} syn_t;

typedef struct {
    fp_par_t p;
    syn_t s;
    int is_enc, first;
    /* encoder */
    double hx1, hy1, xin[2 * PKT + WSMAX], xh[NMAX];
    double nb[NMAX + 2], nk[NMAX + 2], qh[NMAX + 2], eh[NMAX + 2];
    int reset_pending;
    /* decoder */
    int lost_run, conceal_n, fade_pos;
    double fgain;
    syn_t conc;
    double conc_gain;
    int xf_pos;
    /* logs */
    double kmax;                  /* max |k| of all A used */
    long n_pkt, lsf_fail, overload;
    double sd_sum; long sd_n;     /* spectral distortion of LSF quantization (dB^2 sum) */
    double *lsflog; long lsflog_n, lsflog_cap;
    double *qlog; long qlog_n, qlog_cap;   /* dequantized LSF per packet (both ends; lost: stale) */
    double *ulog; long ulog_n, ulog_cap;
} fp_t;

/* ------------------------------------------------------------------ math */

static void autocorr(const double *x, int n, int p, double *R)
{
    for (int k = 0; k <= p; k++) {
        double acc = 0.0;
        for (int i = k; i < n; i++) acc += x[i] * x[i - k];
        R[k] = acc;
    }
}

static int levinson(const double *R, int p, double *a)
{   /* A(z) = 1 - sum a_k z^-k */
    double tmp[NMAX + 1], err = R[0];
    if (!(err > 0.0)) return -1;
    for (int i = 1; i <= p; i++) {
        double acc = R[i];
        for (int j = 1; j < i; j++) acc -= a[j - 1] * R[i - j];
        double k = acc / err;
        if (!(fabs(k) < 1.0)) return -1;
        for (int j = 1; j < i; j++) tmp[j] = a[j - 1] - k * a[i - j - 1];
        for (int j = 1; j < i; j++) a[j - 1] = tmp[j];
        a[i - 1] = k;
        err *= 1.0 - k * k;
    }
    return 0;
}

static double stepdown_kmax(const double *a, int p)
{
    double c[NMAX], t[NMAX], km = 0.0;
    memcpy(c, a, sizeof(double) * p);
    for (int i = p; i >= 1; i--) {
        double k = c[i - 1];
        if (fabs(k) > km) km = fabs(k);
        if (fabs(k) >= 1.0) return fabs(k);
        double d = 1.0 - k * k;
        for (int j = 1; j < i; j++) t[j - 1] = (c[j - 1] + k * c[i - j - 1]) / d;
        memcpy(c, t, sizeof(double) * (i - 1));
    }
    return km;
}

/* F(w) for P (sym, real after phase) or Q (antisym): poly c[0..m] in z^-1 */
static double polyeval(const double *c, int m, double w, int anti)
{
    double re = 0.0, im = 0.0;
    double cr = cos(w * m / 2.0), ci = sin(w * m / 2.0), dr = cos(w), di = -sin(w);
    for (int k = 0; k <= m; k++) {  /* phasor e^{j w (m/2 - k)} by rotation */
        re += c[k] * cr;
        im += c[k] * ci;
        double t = cr * dr - ci * di;
        ci = cr * di + ci * dr;
        cr = t;
    }
    return anti ? im : re;
}

/* A -> LSF (ascending, rad); 0 ok */
static int a2lsf(const double *a, int p, double *lsf)
{
    double A[NMAX + 2], P[NMAX + 2], Q[NMAX + 2];
    A[0] = 1.0;
    for (int k = 1; k <= p; k++) A[k] = -a[k - 1];
    A[p + 1] = 0.0;
    for (int k = 0; k <= p + 1; k++) {
        double r = (p + 1 - k <= p) ? A[p + 1 - k] : 0.0;
        P[k] = A[k] + r;
        Q[k] = A[k] - r;
    }
    int n = 0;
    const int G = 512;
    for (int pq = 0; pq < 2; pq++) {
        double *c = pq ? Q : P;
        double w0 = 1e-6, f0 = polyeval(c, p + 1, w0, pq);
        for (int i = 1; i <= G; i++) {
            double w1 = M_PI * i / G - (i == G ? 1e-6 : 0.0);
            double f1 = polyeval(c, p + 1, w1, pq);
            if (f0 * f1 < 0.0) {
                double lo = w0, hi = w1, flo = f0;
                for (int it = 0; it < 40; it++) {
                    double mid = 0.5 * (lo + hi), fm = polyeval(c, p + 1, mid, pq);
                    if (flo * fm <= 0.0) hi = mid; else { lo = mid; flo = fm; }
                }
                if (n < NMAX) lsf[n] = 0.5 * (lo + hi);
                n++;
            }
            w0 = w1; f0 = f1;
        }
    }
    if (n != p) return -1;
    for (int i = 1; i < p; i++)  /* sort */
        for (int j = i; j > 0 && lsf[j] < lsf[j - 1]; j--) { double t = lsf[j]; lsf[j] = lsf[j - 1]; lsf[j - 1] = t; }
    return 0;
}

static void polymul2(double *c, int *m, double b1)
{   /* c *= (1 + b1 z^-1 + z^-2) */
    double t[NMAX + 4];
    memset(t, 0, sizeof(t));
    for (int k = 0; k <= *m; k++) { t[k] += c[k]; t[k + 1] += b1 * c[k]; t[k + 2] += c[k]; }
    *m += 2;
    memcpy(c, t, sizeof(double) * (*m + 1));
}

static void lsf2a(const double *lsf, int p, double *a)
{
    double P[NMAX + 4] = {1.0}, Q[NMAX + 4] = {1.0};
    int mp = 0, mq = 0;
    for (int i = 0; i < p; i += 2) polymul2(P, &mp, -2.0 * cos(lsf[i]));
    for (int i = 1; i < p; i += 2) polymul2(Q, &mq, -2.0 * cos(lsf[i]));
    /* P *= (1 + z^-1), Q *= (1 - z^-1) */
    double P2[NMAX + 4] = {0}, Q2[NMAX + 4] = {0};
    for (int k = 0; k <= mp; k++) { P2[k] += P[k]; P2[k + 1] += P[k]; }
    for (int k = 0; k <= mq; k++) { Q2[k] += Q[k]; Q2[k + 1] -= Q[k]; }
    for (int k = 1; k <= p; k++) a[k - 1] = -0.5 * (P2[k] + Q2[k]);
}

static void lsf_order(const fp_par_t *P, double *l)
{
    double g = P->lsf_min_gap;
    if (l[0] < g) l[0] = g;
    for (int i = 1; i < P->order; i++) if (l[i] < l[i - 1] + g) l[i] = l[i - 1] + g;
    if (l[P->order - 1] > M_PI - g) {
        l[P->order - 1] = M_PI - g;
        for (int i = P->order - 2; i >= 0; i--) if (l[i] > l[i + 1] - g) l[i] = l[i + 1] - g;
    }
}

/* ------------------------------------------------------------------ bit I/O */

typedef struct { uint8_t *b; int pos; } bits_t;
static void putb(bits_t *w, uint32_t v, int n) { for (int i = 0; i < n; i++, w->pos++) if (v >> i & 1) w->b[w->pos >> 3] |= 1 << (w->pos & 7); }
static uint32_t getb(bits_t *r, int n) { uint32_t v = 0; for (int i = 0; i < n; i++, r->pos++) v |= (uint32_t)(r->b[r->pos >> 3] >> (r->pos & 7) & 1) << i; return v; }

static int nsf(const fp_par_t *P) { return PKT / P->sf_len; }
static int lsf_total(const fp_par_t *P) { int t = 0; for (int i = 0; i < P->order; i++) t += P->lsf_bits[i]; return t; }
int fp_packet_bytes(const fp_par_t *P) { return (FLAG_BITS + nsf(P) * P->sf_bits + lsf_total(P) + 5 * PKT + 7) / 8; }
int fp_par_bytes(void) { return (int)sizeof(fp_par_t); }

/* ------------------------------------------------------------------ shared pieces */

static void syn_reset(const fp_par_t *P, syn_t *s)
{
    memset(s, 0, sizeof(*s));
    for (int i = 0; i < P->order; i++) s->lsf_prev[i] = P->lsf_mean[i];
    lsf2a(s->lsf_prev, P->order, s->alast);
}

/* LSF index <-> value: dequantize indices into syn state, set per-subblock A */
static void lsf_apply(fp_t *h, syn_t *s, const double *lsf_new)
{
    const fp_par_t *P = &h->p;
    double l[NMAX];
    if (h->qlog && h->qlog_n + P->order <= h->qlog_cap) { memcpy(h->qlog + h->qlog_n, lsf_new, sizeof(double) * P->order); h->qlog_n += P->order; }
    /* diagnostic FWD_INTERP: 0 LSF (default), 1 cos(LSF) domain, 2 LPC (A) domain from the previous frame's
       last-subblock A to the new frame's A */
    static int im = -1;
    if (im < 0) { const char *e = getenv("FWD_INTERP"); im = e ? atoi(e) : 0; }
    double an[NMAX];
    if (im == 2) {
        memcpy(l, lsf_new, sizeof(double) * P->order);
        lsf_order(P, l);
        lsf2a(l, P->order, an);
    }
    for (int j = 0; j < P->nsub; j++) {
        double w = (j + 1.0) / P->nsub;
        if (im == 2) {
            for (int i = 0; i < P->order; i++) s->a[j][i] = j == P->nsub - 1 ? an[i] : (1.0 - w) * s->alast[i] + w * an[i];
        } else {
            for (int i = 0; i < P->order; i++)
                l[i] = im == 1 ? acos((1.0 - w) * cos(s->lsf_prev[i]) + w * cos(lsf_new[i])) : (1.0 - w) * s->lsf_prev[i] + w * lsf_new[i];
            lsf_order(P, l);
            lsf2a(l, P->order, s->a[j]);
        }
        double km = stepdown_kmax(s->a[j], P->order);
        if (km > h->kmax) h->kmax = km;
    }
    memcpy(s->alast, s->a[P->nsub - 1], sizeof(double) * P->order);
    memcpy(s->lsf_prev, lsf_new, sizeof(double) * P->order);
}

/* LSF prediction for the next packet: intra -> mean; MA-1 -> mean + beta rq_prev (0 if unknown after a
   loss); AR -> mean + beta (lsf_prev - mean) (the decoder uses its own, possibly stale, lsf_prev) */
static void lsf_predict(const fp_par_t *P, const syn_t *s, int intra, int known_prev, double *pv)
{
    for (int i = 0; i < P->order; i++) {
        double m = P->lsf_mean[i];
        if (intra) pv[i] = m;
        else if (P->lsf_pred == 1) pv[i] = m + P->lsf_beta * (s->lsf_prev[i] - m);
        else pv[i] = m + (known_prev ? P->lsf_beta * s->rq_prev[i] : 0.0);
    }
}

static double lsf_level(const fp_par_t *P, int intra, int i, int j) { return intra ? P->lsf_tab_intra[i][j] : P->lsf_tab[i][j]; }

static void lsf_dequant(const fp_par_t *P, syn_t *s, const int *idx, double *lsf, int intra, int known_prev)
{
    double pv[NMAX];
    lsf_predict(P, s, intra, known_prev, pv);
    for (int i = 0; i < P->order; i++) {
        double rq = lsf_level(P, intra, i, idx[i]);
        lsf[i] = pv[i] + rq;
        /* MA state: the quantized residual (after an intra packet: the deviation from the mean) */
        s->rq_prev[i] = intra ? lsf[i] - P->lsf_mean[i] : rq;
    }
    lsf_order(P, lsf);
}

static int quant(const fp_par_t *P, double u, int *mag)
{
    double au = fabs(u);
    int lo = 0, hi = 15;
    while (lo < hi) { int mid = (lo + hi) / 2; if (au >= P->thr[mid]) lo = mid + 1; else hi = mid; }
    *mag = lo;
    return ((u < 0) << 4) | lo;
}

static double pred(const fp_par_t *P, const syn_t *s, const double *a)
{
    double acc = 0.0;
    for (int k = 0; k < P->order; k++) acc += a[k] * s->h[k];
    return acc;
}

static void push(syn_t *s, double v)
{
    memmove(s->h + 1, s->h, sizeof(double) * (NMAX - 1));
    s->h[0] = v;
}

static void fine(const fp_par_t *P, syn_t *s, int mag, double sfq)
{
    s->e += P->jay[mag];
    if (s->e > sfq + P->fine_clamp) s->e = sfq + P->fine_clamp;
    if (s->e < sfq - P->fine_clamp) s->e = sfq - P->fine_clamp;
}

/* ------------------------------------------------------------------ API */

void *fp_new(const fp_par_t *par, int is_enc)
{
    fp_t *h = calloc(1, sizeof(fp_t));
    if (!h || par->order > NMAX || par->order % 2 || par->nsub > SUBMAX || PKT % par->sf_len || (!FLAG_BITS && par->intra_n != 1)) { free(h); return NULL; }
    h->p = *par;
    h->is_enc = is_enc;
    syn_reset(&h->p, &h->s);
    h->reset_pending = 1;
    h->fgain = 1.0;
    h->xf_pos = 1 << 30;
    h->fade_pos = 1 << 30;
    h->first = 1;
    return h;
}

void fp_free(void *p) { free(p); }

static void nf_design(fp_t *h, const double *a)
{
    fp_par_t *P = &h->p;
    int p = P->order;
    double c1[NMAX + 2], g1 = 1.0, g2 = 1.0;
    memset(h->nb, 0, sizeof(h->nb));
    memset(h->nk, 0, sizeof(h->nk));
    memset(c1, 0, sizeof(c1));
    c1[0] = 1.0;
    for (int k = 1; k <= p; k++) {
        g1 *= P->nf_g1; g2 *= P->nf_g2;
        h->nb[k] = -a[k - 1] * g2;
        c1[k] = -a[k - 1] * g1;
    }
    for (int k = 1; k <= p + 1; k++) h->nk[k] = (k <= p ? c1[k] : 0.0) - P->nf_tilt * c1[k - 1];
}

/* encoder state that AbS clones */
typedef struct { syn_t s; double qh[NMAX + 2], eh[NMAX + 2]; } encst_t;

/* encode sf subblock b (samples b*sf_len ..) with scale factor index qq; returns sum (d - dq)^2 */
static double enc_sub(fp_t *h, encst_t *st, const double *x, int b, int qq, int *idx, int logu)
{
    fp_par_t *P = &h->p;
    double err = 0.0, sfq = P->sf_min_log2 + qq * P->sf_step;
    st->s.e = sfq;
    for (int i = 0; i < P->sf_len; i++) {
        int n0 = b * P->sf_len + i;
        const double *a = st->s.a[n0 * P->nsub / PKT];
        double env = exp2(st->s.e);
        double pr = pred(P, &st->s, a);
        double fb = 0.0;
        if (P->nf_on) {
            for (int k = 1; k <= P->order; k++) fb += h->nb[k] * st->qh[k - 1];
            for (int k = 1; k <= P->order + 1; k++) fb -= h->nk[k] * st->eh[k - 1];
        }
        double d = x[n0] - pr - fb;
        int mag, id = quant(P, d / env, &mag);
        if (logu && h->ulog && h->ulog_n < h->ulog_cap) h->ulog[h->ulog_n++] = d / env;
        double dq = (id & 16 ? -P->lev[mag] : P->lev[mag]) * env;
        err += (d - dq) * (d - dq);
        double v = pr + dq;
        if (v > 2.0) v = 2.0;
        if (v < -2.0) v = -2.0;
        if (P->nf_on) {
            double eps = x[n0] - v;
            memmove(st->qh + 1, st->qh, sizeof(double) * (NMAX + 1));
            memmove(st->eh + 1, st->eh, sizeof(double) * (NMAX + 1));
            st->qh[0] = eps - fb;
            st->eh[0] = eps;
        }
        if (idx) { idx[n0] = id; if (mag == 15) h->overload++; }
        push(&st->s, v);
        fine(P, &st->s, mag, sfq);
    }
    return err;
}

/* delayed decision (M-algorithm): dd_paths survivors, 2 candidates per path and sample (nearest level and
   its neighbour toward u), cost = sum (d - dq)^2 (= the noise-feedback weighted error when NF is on); the
   decision for sample n - dd_delay is fixed after sample n (paths that disagree are dropped); the best path
   is taken at the end of the scale-factor subblock. Encoder only: the bitstream and decoder do not change. */
#define DDMAX 8
typedef struct { double h[NMAX], qh[NMAX + 2], eh[NMAX + 2], e, cost; int idx[PKT]; } ddp_t;

static double enc_sub_dd(fp_t *h, encst_t *st, const double *x, int b, int qq, int *idx)
{
    fp_par_t *P = &h->p;
    static ddp_t A[DDMAX], B[2 * DDMAX];
    int M = P->dd_paths > DDMAX ? DDMAX : P->dd_paths, na = 1;
    double sfq = P->sf_min_log2 + qq * P->sf_step;
    memcpy(A[0].h, st->s.h, sizeof(A[0].h));
    memcpy(A[0].qh, st->qh, sizeof(A[0].qh));
    memcpy(A[0].eh, st->eh, sizeof(A[0].eh));
    A[0].e = sfq;
    A[0].cost = 0.0;
    for (int i = 0; i < P->sf_len; i++) {
        int n0 = b * P->sf_len + i, nb = 0;
        const double *a = st->s.a[n0 * P->nsub / PKT];
        for (int q = 0; q < na; q++) {
            ddp_t *pa = &A[q];
            double env = exp2(pa->e), pr = 0.0, fb = 0.0;
            for (int k = 0; k < P->order; k++) pr += a[k] * pa->h[k];
            if (P->nf_on) {
                for (int k = 1; k <= P->order; k++) fb += h->nb[k] * pa->qh[k - 1];
                for (int k = 1; k <= P->order + 1; k++) fb -= h->nk[k] * pa->eh[k - 1];
            }
            double d = x[n0] - pr - fb, u = d / env;
            int mag, id = quant(P, u, &mag), cand[2];
            cand[0] = id;
            if (fabs(u) > P->lev[mag]) cand[1] = mag < 15 ? ((id & 16) | (mag + 1)) : -1;
            else cand[1] = mag > 0 ? ((id & 16) | (mag - 1)) : (id ^ 16);
            for (int c = 0; c < 2; c++) {
                if (cand[c] < 0) continue;
                int idc = cand[c], m = idc & 15;
                double dq = (idc & 16 ? -P->lev[m] : P->lev[m]) * env;
                double v = pr + dq;
                if (v > 2.0) v = 2.0;
                if (v < -2.0) v = -2.0;
                ddp_t *pb = &B[nb++];
                memcpy(pb->idx, pa->idx, sizeof(int) * i);
                pb->idx[i] = idc;
                pb->cost = pa->cost + (d - dq) * (d - dq);
                pb->h[0] = v;
                memcpy(pb->h + 1, pa->h, sizeof(double) * (NMAX - 1));
                if (P->nf_on) {
                    double eps = x[n0] - v;
                    pb->qh[0] = eps - fb; pb->eh[0] = eps;
                    memcpy(pb->qh + 1, pa->qh, sizeof(double) * (NMAX + 1));
                    memcpy(pb->eh + 1, pa->eh, sizeof(double) * (NMAX + 1));
                }
                pb->e = pa->e + P->jay[m];
                if (pb->e > sfq + P->fine_clamp) pb->e = sfq + P->fine_clamp;
                if (pb->e < sfq - P->fine_clamp) pb->e = sfq - P->fine_clamp;
            }
        }
        /* fix the decision at i - delay from the best path */
        int best = 0;
        for (int q = 1; q < nb; q++) if (B[q].cost < B[best].cost) best = q;
        int fix = i - P->dd_delay;
        /* select up to M survivors (lowest cost) consistent with the fixed decision */
        char used[2 * DDMAX] = {0};
        na = 0;
        while (na < M) {
            int bi = -1;
            for (int q = 0; q < nb; q++) {
                if (used[q]) continue;
                if (fix >= 0 && B[q].idx[fix] != B[best].idx[fix]) continue;
                if (bi < 0 || B[q].cost < B[bi].cost) bi = q;
            }
            if (bi < 0) break;
            used[bi] = 1;
            A[na++] = B[bi];
        }
    }
    int best = 0;
    for (int q = 1; q < na; q++) if (A[q].cost < A[best].cost) best = q;
    ddp_t *pa = &A[best];
    memcpy(st->s.h, pa->h, sizeof(pa->h));
    memcpy(st->qh, pa->qh, sizeof(pa->qh));
    memcpy(st->eh, pa->eh, sizeof(pa->eh));
    st->s.e = pa->e;
    for (int i = 0; i < P->sf_len; i++) {
        idx[b * P->sf_len + i] = pa->idx[i];
        if ((pa->idx[i] & 15) == 15) h->overload++;
    }
    return pa->cost;
}

/* diagnostic: analysis window moved FWD_WIN_SHIFT samples earlier (0..WSMAX, default 0); the last subblocks
 * then use extrapolated LPC, and the analysis can run before the packet's last samples arrive */
static int win_shift(void)
{
    static int ws = -1;
    if (ws < 0) { const char *e = getenv("FWD_WIN_SHIFT"); ws = e ? atoi(e) : 0; ws = ws < 0 ? 0 : (ws > WSMAX ? WSMAX : ws); }
    return ws;
}

int fp_enc_packet(void *ph, const double *in, uint8_t *out)
{
    fp_t *h = ph;
    fp_par_t *P = &h->p;
    int p = P->order, nb = fp_packet_bytes(P);
    memset(out, 0, nb);
    bits_t w = {out, 0};
    int intra = h->reset_pending || (P->intra_n > 0 && h->n_pkt % P->intra_n == 0);
    if (FLAG_BITS) putb(&w, intra, 1);
    h->reset_pending = 0;
    double x[PKT];
    double ah = 1.0 / (1.0 + 2.0 * M_PI * P->hpf_hz / 48000.0);
    for (int i = 0; i < PKT; i++) {
        double y = ah * (h->hy1 + in[i] - h->hx1);
        h->hx1 = in[i]; h->hy1 = y; x[i] = y;
    }
    memmove(h->xin, h->xin + PKT, sizeof(double) * (PKT + WSMAX));
    memcpy(h->xin + PKT + WSMAX, x, sizeof(double) * PKT);
    const double *xw = h->xin + WSMAX - win_shift();   /* analysis window start (win_shift samples earlier) */
    /* analysis */
    double wx[2 * PKT], R[NMAX + 1], a[NMAX], lsf[NMAX];
    int L1 = P->win_rise, L2 = 2 * PKT - L1;
    for (int i = 0; i < 2 * PKT; i++) {
        double wv = i < L1 ? 0.54 - 0.46 * cos(M_PI * (i + 0.5) / L1) : cos(0.5 * M_PI * (i - L1 + 0.5) / L2);
        wx[i] = xw[i] * wv;
    }
    autocorr(wx, 2 * PKT, p, R);
    for (int k = 1; k <= p; k++) { double t = 2.0 * M_PI * P->lagwin_hz * k / 48000.0; R[k] *= exp(-0.5 * t * t); }
    R[0] *= 1.0 + pow(10.0, P->wnc_db / 10.0);
    int ok = R[0] > 1e-14 && levinson(R, p, a) == 0;
    if (ok) {
        double g = 1.0;
        for (int k = 0; k < p; k++) { g *= P->gamma_bw; a[k] *= g; }
        ok = a2lsf(a, p, lsf) == 0;
    }
    if (!ok) {
        h->lsf_fail++;
        memcpy(lsf, h->s.lsf_prev, sizeof(double) * p);
        lsf2a(lsf, p, a);
    }
    if (h->lsflog && h->lsflog_n + p <= h->lsflog_cap) { memcpy(h->lsflog + h->lsflog_n, lsf, sizeof(double) * p); h->lsflog_n += p; }
    if (P->nf_on) nf_design(h, a);
    /* LSF quantization (MA-1 prediction from the previous quantized residual) */
    int li[NMAX];
    double lq[NMAX];
    if (P->lsf_quant) {
        double pv[NMAX];
        lsf_predict(P, &h->s, intra, 1, pv);
        for (int i = 0; i < p; i++) {
            double r = lsf[i] - pv[i];
            int nl = 1 << P->lsf_bits[i], best = 0;
            double bd = 1e30;
            for (int j = 0; j < nl; j++) { double dd = fabs(r - lsf_level(P, intra, i, j)); if (dd < bd) { bd = dd; best = j; } }
            li[i] = best;
        }
        lsf_dequant(P, &h->s, li, lq, intra, 1);
    } else {
        memcpy(lq, lsf, sizeof(double) * p);
        lsf_order(P, lq);
        for (int i = 0; i < p; i++) li[i] = 0;
    }
    { /* spectral distortion log (unquantized vs quantized, 64-point) */
        double aq[NMAX], sd = 0.0;
        lsf2a(lq, p, aq);
        for (int f = 1; f <= 64; f++) {
            double wv = M_PI * f / 65.0, r1 = 1, i1 = 0, r2 = 1, i2 = 0;
            for (int k = 1; k <= p; k++) { r1 -= a[k - 1] * cos(k * wv); i1 += a[k - 1] * sin(k * wv); r2 -= aq[k - 1] * cos(k * wv); i2 += aq[k - 1] * sin(k * wv); }
            double dd = 10.0 * log10((r2 * r2 + i2 * i2) / (r1 * r1 + i1 * i1));
            sd += dd * dd;
        }
        h->sd_sum += sd / 64.0; h->sd_n++;
    }
    lsf_apply(h, &h->s, lq);
    /* scale factors and residual, per sf subblock */
    int ns = nsf(P), idx[PKT], sfi[SUBMAX * 4];
    int nlev = 1 << P->sf_bits;
    for (int b = 0; b < ns; b++) {
        const double *xb = x + b * P->sf_len;
        const double *ab = h->s.a[(b * P->sf_len) * P->nsub / PKT];
        double acc = 0.0;  /* open loop: residual of the input through A */
        for (int i = 0; i < P->sf_len; i++) {
            double r = xb[i];
            for (int k = 0; k < p; k++) {
                int t = i - 1 - k;
                r -= ab[k] * (t >= 0 ? xb[t] : h->xh[-t - 1]);
            }
            acc += r * r;
        }
        double el = 0.5 * log2(acc / P->sf_len + 1e-20) + P->sf_bias;
        int q0 = (int)floor((el - P->sf_min_log2) / P->sf_step + 0.5);
        q0 = q0 < 0 ? 0 : (q0 >= nlev ? nlev - 1 : q0);
        int best = q0;
        encst_t st;
        if (P->sf_search > 0) {
            double be = 1e300;
            for (int q = q0 - P->sf_search; q <= q0 + P->sf_search; q++) {
                if (q < 0 || q >= nlev) continue;
                st.s = h->s;
                memcpy(st.qh, h->qh, sizeof(st.qh));
                memcpy(st.eh, h->eh, sizeof(st.eh));
                double e = enc_sub(h, &st, x, b, q, NULL, 0);
                if (e < be) { be = e; best = q; }
            }
        }
        sfi[b] = best;
        st.s = h->s;
        memcpy(st.qh, h->qh, sizeof(st.qh));
        memcpy(st.eh, h->eh, sizeof(st.eh));
        if (P->dd_delay > 0 && P->dd_paths > 1) enc_sub_dd(h, &st, x, b, best, idx);
        else enc_sub(h, &st, x, b, best, idx, 1);
        h->s = st.s;
        memcpy(h->qh, st.qh, sizeof(st.qh));
        memcpy(h->eh, st.eh, sizeof(st.eh));
        for (int i = 0; i < P->sf_len; i++) { memmove(h->xh + 1, h->xh, sizeof(double) * (NMAX - 1)); h->xh[0] = xb[i]; }
    }
    for (int b = 0; b < ns; b++) putb(&w, sfi[b], P->sf_bits);
    for (int i = 0; i < p; i++) putb(&w, li[i], P->lsf_bits[i]);
    for (int i = 0; i < PKT; i++) putb(&w, idx[i], 5);
    h->n_pkt++;
    return nb;
}

/* decoder synthesis of one sample with explicit envelope handling (same arithmetic as the encoder) */
static double dec_sample(const fp_par_t *P, syn_t *s, const double *a, int id, double sfq)
{
    int mag = id & 15;
    double env = exp2(s->e);
    double dq = (id & 16 ? -P->lev[mag] : P->lev[mag]) * env;
    double v = pred(P, s, a) + dq;
    if (v > 2.0) v = 2.0;
    if (v < -2.0) v = -2.0;
    push(s, v);
    fine(P, s, mag, sfq);
    return v;
}

static double conceal_sample(const fp_par_t *P, syn_t *s)
{
    double v = pred(P, s, s->alast);
    if (v > 2.0) v = 2.0;
    if (v < -2.0) v = -2.0;
    push(s, v);
    return v;
}

int fp_dec_packet(void *ph, const uint8_t *in, double *out)
{
    fp_t *h = ph;
    fp_par_t *P = &h->p;
    int p = P->order;
    if (!in) {
        h->lost_run++;
        if (h->qlog && h->qlog_n + p <= h->qlog_cap) { memcpy(h->qlog + h->qlog_n, h->s.lsf_prev, sizeof(double) * p); h->qlog_n += p; }
        for (int i = 0; i < PKT; i++) {
            double v = conceal_sample(P, &h->s);
            if (h->conceal_n >= P->conceal_full) { h->fgain -= 1.0 / P->fade_len; if (h->fgain < 0) h->fgain = 0; }
            h->conceal_n++;
            out[i] = h->first ? 0.0 : h->fgain * v;
        }
        return 1;
    }
    bits_t r = {(uint8_t *)in, 0};
    int intra = FLAG_BITS ? (int)getb(&r, 1) : 1;
    int ns = nsf(P), sfi[SUBMAX * 4], li[NMAX];
    for (int b = 0; b < ns; b++) sfi[b] = getb(&r, P->sf_bits);
    for (int i = 0; i < p; i++) li[i] = getb(&r, P->lsf_bits[i]);
    int restart = h->first || h->lost_run >= P->mute_after;
    if (restart) {
        syn_reset(P, &h->s);
        h->fade_pos = 0;
        h->xf_pos = 1 << 30;
    } else if (h->lost_run > 0) {
        h->conc = h->s;
        h->conc_gain = h->fgain;
        h->xf_pos = 0;
    }
    double lq[NMAX];
    if (P->lsf_quant) {
        lsf_dequant(P, &h->s, li, lq, intra, h->lost_run == 0 && !restart);
    } else {
        memcpy(lq, h->s.lsf_prev, sizeof(double) * p);  /* not decodable without quantization */
    }
    lsf_apply(h, &h->s, lq);
    h->lost_run = 0; h->conceal_n = 0; h->fgain = 1.0; h->first = 0;
    for (int b = 0; b < ns; b++) {
        double sfq = P->sf_min_log2 + sfi[b] * P->sf_step;
        h->s.e = sfq;
        for (int i = 0; i < P->sf_len; i++) {
            int n0 = b * P->sf_len + i;
            int jj = n0 * P->nsub / PKT;
            int id = getb(&r, 5);
            double o = dec_sample(P, &h->s, h->s.a[jj], id, sfq);
            if (h->xf_pos < P->xfade_len) {
                double cs = conceal_sample(P, &h->conc);
                double wg = (h->xf_pos + 1.0) / (P->xfade_len + 1.0);
                o = wg * o + (1.0 - wg) * h->conc_gain * cs;
                h->xf_pos++;
            }
            if (h->fade_pos < P->fadein_len) { o *= (h->fade_pos + 1.0) / (P->fadein_len + 1.0); h->fade_pos++; }
            out[n0] = o;
        }
    }
    return 0;
}

/* [kmax, n_pkt, lsf_fail, overload, sd_rms_db] */
void fp_stats(void *ph, double *o)
{
    fp_t *h = ph;
    o[0] = h->kmax; o[1] = h->n_pkt; o[2] = h->lsf_fail; o[3] = (double)h->overload;
    o[4] = h->sd_n ? sqrt(h->sd_sum / h->sd_n) : 0.0;
}

void fp_set_logs(void *ph, double *lsfbuf, long lsfcap, double *ubuf, long ucap)
{
    fp_t *h = ph;
    h->lsflog = lsfbuf; h->lsflog_cap = lsfcap; h->lsflog_n = 0;
    h->ulog = ubuf; h->ulog_cap = ucap; h->ulog_n = 0;
}

long fp_lsflog_n(void *ph) { return ((fp_t *)ph)->lsflog_n; }
void fp_set_qlog(void *ph, double *buf, long cap) { fp_t *h = ph; h->qlog = buf; h->qlog_cap = cap; h->qlog_n = 0; }
long fp_qlog_n(void *ph) { return ((fp_t *)ph)->qlog_n; }
long fp_ulog_n(void *ph) { return ((fp_t *)ph)->ulog_n; }
