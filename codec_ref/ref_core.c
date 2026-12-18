/*
 * Own ADPCM, step 1: floating-point reference model (double). RØDE's own design; nothing here comes from
 * any third-party ADPCM code. Python harness: tools/ref_codec.py (parameters, training, metrics).
 *
 * Packet: 120 samples x 5 bit + 1 B header (bit 7 = reset, bit 0-6 = qsync) = 76 B, 2.5 ms @ 48 kHz.
 *
 * Encoder per sample:
 *   x  = HPF20(in)                                   first-order DC removal
 *   p  = g * sum a_k s[n-k]                          backward-adaptive predictor on the decoded signal s
 *   fb = noise feedback (encoder only), ε = x - s shaped by N(z) = A_in(z/γ2) / (A_in(z/γ1) (1 - μ z^-1))
 *   d  = x - p - fb ; idx = Q(d / env) ; d^ = lev(idx) env ; s = p + d^
 *   env (log2 domain) += M[|idx|]   (top level: +1 = doubling per sample)
 * Both ends (identical arithmetic): predictor update every `block` samples (offset for odd/even TX):
 *   R = autocorr(order) of the newest block of s -> R_s = λ R_s + (1-λ) R -> lag window, white-noise
 *   correction -> Levinson (fail or any |k| >= kmax_ok: keep previous) -> a_k γ^k.
 *   Or (mode 1) per-sample sign-sign LMS with leakage, stability-checked every block.
 *   Prediction-gain guard g: PG = P(s) / P(d^) over ~2 ms; PG < lo dB: g down, PG > hi dB: g up.
 * Decoder loss handling: excitation 0, predictor extrapolates; after conceal_full samples fade to 0 within
 *   fade_len; next good packet: env from qsync, xfade_len crossfade from the concealment; >= mute_after lost
 *   packets (and cold start / reset): mute, decode, wait `wait_updates` predictor updates, fade in.
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PKT 120
#define NMAX 32
#define BLKMAX 480

typedef struct {
    int mode;            /* 0 = block LPC (Levinson), 1 = sign-sign LMS */
    int order;
    int block;           /* update period (samples) */
    int offset;          /* update phase (0 or block/2: odd / even TX) */
    double lambda;       /* autocorrelation smoothing */
    double lagwin_hz;    /* Gaussian lag window */
    double wnc_db;       /* white-noise correction (R0 *= 1 + 10^(wnc/10)) */
    double gamma_bw;     /* bandwidth expansion */
    double kmax_ok;      /* reject an update if any |k| >= this */
    int interp_step;     /* 0 = switch coefficients at once; else interpolate in steps of this many samples */
    int interp_len;      /* over this many samples */
    double pg_lo_db, pg_hi_db, pg_tau, pg_rate;   /* guard: thresholds, power window (samples), g change per sample */
    double lev[16];      /* quantizer magnitudes (unit envelope), ascending; levels are +-lev, no zero */
    double thr[15];      /* magnitude thresholds */
    double jay[16];      /* log2 envelope change per magnitude index */
    double env_min_log2, env_max_log2;
    int nf_on, nf_order;
    double nf_g1, nf_g2, nf_tilt, nf_clip;  /* nf_clip: |fb| <= nf_clip * env (0 = no clip) */
    double hpf_hz;
    double lms_mu, lms_leak;
    int conceal_full, fade_len, xfade_len, mute_after, fadein_len, wait_updates;
    /* robustness mechanisms after ITU-T G.726 (12/1990), written from the Recommendation text only:
       g7_leak  predictor coefficient leakage per sample (cf. 2.7, eq. 2-10..2-12: factors 1 - 2^-8 / 2^-7)
       g7_td    tone and transition detector (cf. 2.8, eq. 2-13/2-14): td = a2 < g7_td_thr (a2 of the
                second-order predictor fitted to the newest block); tr = td and |dq| above the top
                quantizer level by g7_tr_rel octaves relative to the slow scale yl -> predictor set to zero,
                quantizer forced into fast mode; while td the prediction is scaled by g7_td_g
       g7_dual  dual-speed scale factor with speed control (cf. 2.5 eq. 2-2..2-4, 2.6 eq. 2-5..2-8):
                yu fast (Jayant step + leak g7_env_leak toward g7_env_c, the 1 - 2^-5 finite memory),
                yl = yl + 2^-6 (yu - yl), y = al yu + (1 - al) yl; dms/dml (2^-5 / 2^-7) of F[I] (40 kbit/s
                table, 2.6), ap, al = min(ap, 1); idle = y < g7_idle_log2 */
    double g7_leak;
    int g7_td, g7_dual;
    double g7_td_thr, g7_tr_rel, g7_td_g;
    double g7_env_leak, g7_env_c, g7_idle_log2;
} rc_par_t;

typedef struct {
    double a[NMAX], a_old[NMAX], a_new[NMAX];
    int interp_pos;
    double h[NMAX];          /* h[0] = s[n-1] */
    double blk[BLKMAX];
    int bpos, blen;          /* samples in the current block, length of the current block */
    double Rs[NMAX + 1];
    int have_R;
    double e;                /* log2 envelope */
    double pfull;            /* last unweakened prediction */
    double Pd, Pq, g;
    long n;
    /* logging */
    double kmax_upd;         /* max |k| over all accepted updates (final coefficients, step-down) */
    double kmax_raw;         /* max |k| from Levinson before bandwidth expansion */
    int upd_n, upd_fail, upd_unstable;
    long overload;
    double gmin;
    /* G.726-style state */
    double yu, yl, dms, dml, ap;
    int td;
    long n_td, n_tr;
} core_t;

typedef struct {
    rc_par_t p;
    core_t c;
    int is_enc;
    /* encoder */
    double hx1, hy1;         /* HPF state */
    double xin[2 * PKT];     /* last 240 HPF'ed inputs (analysis window) */
    double nb[NMAX + 2], nk[NMAX + 2];  /* NF numerator beta_k, denominator kappa_k (k >= 1) */
    double qh[NMAX + 2], eh[NMAX + 2];  /* q' and eps history (latest first) */
    int reset_pending;
    /* decoder */
    int lost_run, conceal_n, state;     /* state: 0 normal, 1 muted waiting for updates, 2 fading in */
    double fgain;            /* concealment fade gain */
    int upd_wait0, fadein_pos;
    core_t conc;             /* concealment continuation for the crossfade */
    double conc_gain;
    int xf_pos;              /* crossfade position (< xfade_len: active) */
    double *ulog;            /* training: u = d / env per encoded sample */
    long ulog_n, ulog_cap;
} rc_t;

/* ------------------------------------------------------------------ math helpers */

static int levinson(const double *R, int p, double *a, double *kabs_max)
{
    /* A(z) = 1 - sum a_k z^-k. Returns 0 ok, -1 fail. */
    double tmp[NMAX + 1], err = R[0];
    double km = 0.0;
    if (!(err > 0.0)) {
        return -1;
    }
    for (int i = 1; i <= p; i++) {
        a[i - 1] = 0.0;
    }
    for (int i = 1; i <= p; i++) {
        double acc = R[i];
        for (int j = 1; j < i; j++) {
            acc -= a[j - 1] * R[i - j];
        }
        double k = acc / err;
        if (fabs(k) > km) {
            km = fabs(k);
        }
        if (!(fabs(k) < 1.0)) {
            *kabs_max = km;
            return -1;
        }
        for (int j = 1; j < i; j++) {
            tmp[j] = a[j - 1] - k * a[i - j - 1];
        }
        for (int j = 1; j < i; j++) {
            a[j - 1] = tmp[j];
        }
        a[i - 1] = k;
        err *= (1.0 - k * k);
        if (!(err > 0.0)) {
            *kabs_max = km;
            return -1;
        }
    }
    *kabs_max = km;
    return 0;
}

/* step-down of A(z) = 1 - sum a_k z^-k: max |k| (>= 1: not minimum phase) */
static double stepdown_kmax(const double *a, int p)
{
    double c[NMAX + 1], t[NMAX + 1], km = 0.0;
    for (int i = 1; i <= p; i++) {
        c[i] = a[i - 1];
    }
    for (int m = p; m >= 1; m--) {
        double k = c[m];
        if (fabs(k) > km) {
            km = fabs(k);
        }
        if (fabs(k) >= 1.0) {
            return km;
        }
        double d = 1.0 - k * k;
        for (int i = 1; i < m; i++) {
            t[i] = (c[i] + k * c[m - i]) / d;
        }
        for (int i = 1; i < m; i++) {
            c[i] = t[i];
        }
    }
    return km;
}

static void autocorr(const double *x, int n, int p, double *R)
{
    for (int k = 0; k <= p; k++) {
        double acc = 0.0;
        for (int i = k; i < n; i++) {
            acc += x[i] * x[i - k];
        }
        R[k] = acc;
    }
}

static void lagwin_wnc(const rc_par_t *P, double *R, int p, double wnc_db)
{
    for (int k = 1; k <= p; k++) {
        double w = 2.0 * M_PI * P->lagwin_hz * k / 48000.0;
        R[k] *= exp(-0.5 * w * w);
    }
    R[0] *= 1.0 + pow(10.0, wnc_db / 10.0);
}

/* ------------------------------------------------------------------ core (shared by both ends) */

static void core_reset(const rc_par_t *P, core_t *c)
{
    memset(c, 0, sizeof(*c));
    c->e = P->env_min_log2;
    c->yu = c->yl = c->e;
    c->ap = 1.0;
    c->g = 1.0;
    c->gmin = 1.0;
    c->blen = P->block - (P->offset % P->block);
    if (c->blen <= 0) {
        c->blen = P->block;
    }
}

static double core_predict(const rc_par_t *P, core_t *c)
{
    double acc = 0.0;
    for (int k = 0; k < P->order; k++) {
        acc += c->a[k] * c->h[k];
    }
    c->pfull = acc;  /* unweakened prediction (for the guard) */
    return c->g * (c->td ? P->g7_td_g : 1.0) * acc;
}

static void core_update_lpc(const rc_par_t *P, core_t *c)
{
    double R[NMAX + 1], a[NMAX], km;
    int p = P->order;
    autocorr(c->blk, c->bpos, p, R);
    if (!c->have_R) {
        memcpy(c->Rs, R, sizeof(double) * (p + 1));
        c->have_R = 1;
    } else {
        for (int k = 0; k <= p; k++) {
            c->Rs[k] = P->lambda * c->Rs[k] + (1.0 - P->lambda) * R[k];
        }
    }
    memcpy(R, c->Rs, sizeof(double) * (p + 1));
    lagwin_wnc(P, R, p, P->wnc_db);
    c->upd_n++;
    if (R[0] < 1e-14 || levinson(R, p, a, &km) != 0 || km >= P->kmax_ok) {
        c->upd_fail++;
        return;  /* keep the previous coefficients */
    }
    if (km > c->kmax_raw) {
        c->kmax_raw = km;
    }
    double gk = 1.0;
    for (int k = 0; k < p; k++) {
        gk *= P->gamma_bw;
        a[k] *= gk;
    }
    double kf = stepdown_kmax(a, p);
    if (kf > c->kmax_upd) {
        c->kmax_upd = kf;
    }
    if (P->interp_step > 0) {
        memcpy(c->a_old, c->a, sizeof(double) * p);
        memcpy(c->a_new, a, sizeof(double) * p);
        c->interp_pos = 0;
    } else {
        memcpy(c->a, a, sizeof(double) * p);
    }
}

static void core_update_lms_check(const rc_par_t *P, core_t *c)
{
    c->upd_n++;
    double kf = stepdown_kmax(c->a, P->order);
    int it = 0;
    while (kf >= P->kmax_ok && it < 50) {  /* pull the poles in until stable */
        double gk = 1.0;
        for (int k = 0; k < P->order; k++) {
            gk *= 0.9;
            c->a[k] *= gk;
        }
        kf = stepdown_kmax(c->a, P->order);
        it++;
    }
    if (it) {
        c->upd_unstable++;
    }
    if (kf > c->kmax_upd) {
        c->kmax_upd = kf;
    }
}

/* after s and d^ of this sample are known */
static void core_post(const rc_par_t *P, core_t *c, double s, double dq, int mag, int adapt_env)
{
    int p = P->order;
    if (P->mode == 1) {  /* sign-sign LMS on the decoded signal */
        double sd = (dq > 0) - (dq < 0);
        for (int k = 0; k < p; k++) {
            double sh = (c->h[k] > 0) - (c->h[k] < 0);
            c->a[k] = (1.0 - P->lms_leak) * c->a[k] + P->lms_mu * sd * sh;
        }
    }
    if (P->g7_leak > 0.0) {  /* coefficient leakage (also during concealment) */
        for (int k = 0; k < p; k++) {
            c->a[k] *= 1.0 - P->g7_leak;
        }
    }
    if (adapt_env && !P->g7_dual) {
        c->e += P->jay[mag];
        if (c->e < P->env_min_log2) {
            c->e = P->env_min_log2;
        }
        if (c->e > P->env_max_log2) {
            c->e = P->env_max_log2;
        }
    }
    int tr = 0;
    if (adapt_env && P->g7_td && c->td) {
        /* transition: |dq| > 2^(log2 lev_top + tr_rel) 2^yl (yl: slow scale; e when single-speed) */
        double yl = P->g7_dual ? c->yl : c->e;
        if (fabs(dq) > exp2(log2(P->lev[15]) + P->g7_tr_rel + yl)) {
            tr = 1;
            c->n_tr++;
            memset(c->a, 0, sizeof(c->a));
            c->interp_pos = P->interp_len;
            c->have_R = 0;
            c->td = 0;
        }
    }
    if (adapt_env && P->g7_dual) {
        static const double F40[16] = {0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 2, 3, 4, 5, 6, 6};
        double y = c->e;
        c->yu = y + P->jay[mag] - P->g7_env_leak * (y - P->g7_env_c);
        if (c->yu < P->env_min_log2) c->yu = P->env_min_log2;
        if (c->yu > P->env_max_log2) c->yu = P->env_max_log2;
        c->yl += (1.0 / 64.0) * (c->yu - c->yl);
        double F = F40[mag];
        c->dms += (1.0 / 32.0) * (F - c->dms);
        c->dml += (1.0 / 128.0) * (F - c->dml);
        if (tr) {
            c->ap = 1.0;
        } else if (fabs(c->dms - c->dml) >= 0.125 * c->dml || y < P->g7_idle_log2 || (P->g7_td && c->td)) {
            c->ap = (1.0 - 1.0 / 16.0) * c->ap + 0.125;
        } else {
            c->ap = (1.0 - 1.0 / 16.0) * c->ap;
        }
        double al = c->ap > 1.0 ? 1.0 : c->ap;
        c->e = al * c->yu + (1.0 - al) * c->yl;
    }
    if (c->td) {
        c->n_td++;
    }
    /* prediction-gain guard: P(s) / P(s - full prediction) over ~pg_tau samples (measured with the full
       predictor, so the guard can recover after weakening; both ends compute it from s alone) */
    double a = 1.0 / P->pg_tau;
    double rf = s - c->pfull;
    c->Pd += a * (s * s - c->Pd);
    c->Pq += a * (rf * rf - c->Pq);
    if (c->n > (long)P->pg_tau) {
        double pg = 10.0 * log10((c->Pd + 1e-20) / (c->Pq + 1e-20));
        if (pg < P->pg_lo_db) {
            c->g -= P->pg_rate;
            if (c->g < 0.0) {
                c->g = 0.0;
            }
        } else if (pg > P->pg_hi_db) {
            c->g += P->pg_rate;
            if (c->g > 1.0) {
                c->g = 1.0;
            }
        }
    }
    if (c->g < c->gmin) {
        c->gmin = c->g;
    }
    memmove(c->h + 1, c->h, sizeof(double) * (NMAX - 1));
    c->h[0] = s;
    c->blk[c->bpos++] = s;
    if (P->interp_step > 0 && c->interp_pos < P->interp_len) {
        c->interp_pos++;
        if (c->interp_pos % P->interp_step == 0 || c->interp_pos == P->interp_len) {
            double w = (double)c->interp_pos / P->interp_len;
            for (int k = 0; k < p; k++) {
                c->a[k] = (1.0 - w) * c->a_old[k] + w * c->a_new[k];
            }
        }
    }
    if (c->bpos >= c->blen) {
        if (P->g7_td) {  /* tone detector: a2 of the order-2 predictor fitted to the newest block */
            double R[3];
            autocorr(c->blk, c->bpos, 2, R);
            double den = R[0] * R[0] - R[1] * R[1];
            double a2 = den > 1e-30 ? (R[0] * R[2] - R[1] * R[1]) / den : 0.0;
            c->td = a2 < P->g7_td_thr;
        }
        if (P->mode == 0) {
            core_update_lpc(P, c);
        } else {
            core_update_lms_check(P, c);
        }
        c->bpos = 0;
        c->blen = P->block;
    }
    c->n++;
}

static int quant(const rc_par_t *P, double u, int *mag)
{
    double au = fabs(u);
    int lo = 0, hi = 15;  /* binary search: number of thresholds below |u| */
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (au >= P->thr[mid]) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    *mag = lo;
    return ((u < 0) << 4) | lo;
}

static double dequant(const rc_par_t *P, int idx, int *mag)
{
    *mag = idx & 15;
    double v = P->lev[*mag];
    return (idx & 16) ? -v : v;
}

/* ------------------------------------------------------------------ API */

static void nf_design(rc_t *h)
{
    rc_par_t *P = &h->p;
    int p = P->nf_order;
    double w[2 * PKT], R[NMAX + 1], a[NMAX], km;
    for (int i = 0; i < 2 * PKT; i++) {
        w[i] = h->xin[i] * (0.5 - 0.5 * cos(2.0 * M_PI * (i + 0.5) / (2 * PKT)));
    }
    autocorr(w, 2 * PKT, p, R);
    lagwin_wnc(P, R, p, -40.0);
    if (R[0] < 1e-14 || levinson(R, p, a, &km) != 0) {
        memset(h->nb, 0, sizeof(h->nb));
        memset(h->nk, 0, sizeof(h->nk));
        h->nk[1] = -P->nf_tilt;
        return;
    }
    /* numerator B = A(z/g2) = 1 + sum nb_k z^-k ; denominator D = A(z/g1)(1 - tilt z^-1) = 1 + sum nk_k z^-k */
    double c1[NMAX + 2];
    double g1 = 1.0, g2 = 1.0;
    memset(h->nb, 0, sizeof(h->nb));
    memset(c1, 0, sizeof(c1));
    c1[0] = 1.0;
    for (int k = 1; k <= p; k++) {
        g1 *= P->nf_g1;
        g2 *= P->nf_g2;
        h->nb[k] = -a[k - 1] * g2;
        c1[k] = -a[k - 1] * g1;
    }
    memset(h->nk, 0, sizeof(h->nk));
    for (int k = 1; k <= p + 1; k++) {
        h->nk[k] = (k <= p ? c1[k] : 0.0) - P->nf_tilt * c1[k - 1];
    }
}

void *rc_new(const rc_par_t *par, int is_enc)
{
    rc_t *h = calloc(1, sizeof(rc_t));
    if (!h || par->order > NMAX || par->block > BLKMAX || par->nf_order > NMAX - 1) {
        free(h);
        return NULL;
    }
    h->p = *par;
    h->is_enc = is_enc;
    core_reset(&h->p, &h->c);
    h->reset_pending = 1;
    h->state = 1;  /* decoder cold start: muted until wait_updates updates */
    h->upd_wait0 = 0;
    h->fgain = 1.0;
    h->xf_pos = 1 << 30;
    return h;
}

void rc_free(void *p) { free(p); }

static double qsync_step(const rc_par_t *P) { return (P->env_max_log2 - P->env_min_log2) / 127.0; }

int rc_enc_packet(void *ph, const double *in, uint8_t *out)
{
    rc_t *h = ph;
    rc_par_t *P = &h->p;
    core_t *c = &h->c;
    double st = qsync_step(P);
    int q = (int)floor((c->e - P->env_min_log2) / st + 0.5);
    q = q < 0 ? 0 : (q > 127 ? 127 : q);
    double qe = P->env_min_log2 + q * st;
    c->yu += qe - c->e;
    c->yl += qe - c->e;
    c->e = qe;
    memset(out, 0, 76);
    out[0] = (uint8_t)(q | (h->reset_pending ? 0x80 : 0));
    h->reset_pending = 0;
    /* HPF and analysis window */
    double x[PKT];
    double ah = 1.0 / (1.0 + 2.0 * M_PI * P->hpf_hz / 48000.0);
    for (int i = 0; i < PKT; i++) {
        double y = ah * (h->hy1 + in[i] - h->hx1);
        h->hx1 = in[i];
        h->hy1 = y;
        x[i] = y;
    }
    memmove(h->xin, h->xin + PKT, sizeof(double) * PKT);
    memcpy(h->xin + PKT, x, sizeof(double) * PKT);
    if (P->nf_on) {
        nf_design(h);
    }
    uint32_t acc = 0;
    int nacc = 0, w = 1;
    for (int i = 0; i < PKT; i++) {
        double env = exp2(c->e);
        double pr = core_predict(P, c);
        double fb = 0.0;
        if (P->nf_on) {
            for (int k = 1; k <= P->nf_order; k++) {
                fb += h->nb[k] * h->qh[k - 1];
            }
            for (int k = 1; k <= P->nf_order + 1; k++) {
                fb -= h->nk[k] * h->eh[k - 1];
            }
            if (P->nf_clip > 0) {
                double lim = P->nf_clip * env;
                fb = fb > lim ? lim : (fb < -lim ? -lim : fb);
            }
        }
        double d = x[i] - pr - fb;
        int mag;
        int idx = quant(P, d / env, &mag);
        if (h->ulog && h->ulog_n < h->ulog_cap) {
            h->ulog[h->ulog_n++] = d / env;
        }
        int m2;
        double dq = dequant(P, idx, &m2) * env;
        double s = pr + dq;
        if (s > 2.0) s = 2.0;
        if (s < -2.0) s = -2.0;
        if (P->nf_on) {
            double eps = x[i] - s;
            double qp = eps - fb;
            memmove(h->qh + 1, h->qh, sizeof(double) * (NMAX + 1));
            memmove(h->eh + 1, h->eh, sizeof(double) * (NMAX + 1));
            h->qh[0] = qp;
            h->eh[0] = eps;
        }
        if (mag == 15) {
            c->overload++;
        }
        core_post(P, c, s, dq, mag, 1);
        acc |= (uint32_t)idx << nacc;
        nacc += 5;
        while (nacc >= 8) {
            out[w++] = acc & 0xff;
            acc >>= 8;
            nacc -= 8;
        }
    }
    return w;  /* 76 */
}

static double conceal_sample(const rc_par_t *P, core_t *c)
{
    double s = core_predict(P, c);
    if (s > 2.0) s = 2.0;
    if (s < -2.0) s = -2.0;
    core_post(P, c, s, 0.0, 0, 0);
    return s;
}

int rc_dec_packet(void *ph, const uint8_t *in, double *out)
{
    rc_t *h = ph;
    rc_par_t *P = &h->p;
    core_t *c = &h->c;
    if (!in) {  /* lost packet */
        h->lost_run++;
        for (int i = 0; i < PKT; i++) {
            double s = conceal_sample(P, c);
            if (h->conceal_n >= P->conceal_full) {
                h->fgain -= 1.0 / P->fade_len;
                if (h->fgain < 0.0) h->fgain = 0.0;
            }
            h->conceal_n++;
            out[i] = (h->state == 0 ? h->fgain : 0.0) * s;
        }
        if (h->lost_run >= P->mute_after && h->state == 0) {
            h->state = 1;
            h->upd_wait0 = -1;  /* set when audio resumes */
        }
        return 1;
    }
    if (in[0] & 0x80) {  /* encoder reset: cold start */
        core_reset(P, c);
        h->state = 1;
        h->upd_wait0 = c->upd_n;
        h->lost_run = 0;
        h->conceal_n = 0;
        h->fgain = 1.0;
        h->xf_pos = 1 << 30;
    }
    double st = qsync_step(P);
    double qe = P->env_min_log2 + (in[0] & 0x7f) * st;
    if (h->lost_run > 0 || fabs(qe - (P->env_min_log2 + floor((c->e - P->env_min_log2) / st + 0.5) * st)) > 1e-9) {
        c->yu = c->yl = qe;  /* after a loss or on a mismatch: both scale factors from qsync */
    } else {
        c->yu += qe - c->e;  /* in sync: the same shift as the encoder */
        c->yl += qe - c->e;
    }
    c->e = qe;
    if (h->lost_run > 0) {
        if (h->state == 1) {
            h->upd_wait0 = c->upd_n;  /* wait for updates from here */
        } else {
            h->conc = *c;            /* crossfade from the concealment */
            h->conc_gain = h->fgain;
            h->xf_pos = 0;
        }
        h->lost_run = 0;
        h->conceal_n = 0;
        h->fgain = 1.0;
    }
    uint32_t acc = 0;
    int nacc = 0, r = 1;
    for (int i = 0; i < PKT; i++) {
        while (nacc < 5) {
            acc |= (uint32_t)in[r++] << nacc;
            nacc += 8;
        }
        int idx = acc & 31;
        acc >>= 5;
        nacc -= 5;
        int mag;
        double env = exp2(c->e);
        double pr = core_predict(P, c);
        double dq = dequant(P, idx, &mag) * env;
        double s = pr + dq;
        if (s > 2.0) s = 2.0;
        if (s < -2.0) s = -2.0;
        if (mag == 15) {
            c->overload++;
        }
        core_post(P, c, s, dq, mag, 1);
        double o = s;
        if (h->xf_pos < P->xfade_len) {
            double cs = conceal_sample(P, &h->conc);
            double wgt = (h->xf_pos + 1.0) / (P->xfade_len + 1.0);
            o = wgt * s + (1.0 - wgt) * h->conc_gain * cs;
            h->xf_pos++;
        }
        if (h->state == 1) {
            o = 0.0;
            if (c->upd_n - h->upd_wait0 >= P->wait_updates) {
                h->state = 2;
                h->fadein_pos = 0;
            }
        } else if (h->state == 2) {
            o *= (h->fadein_pos + 1.0) / (P->fadein_len + 1.0);
            if (++h->fadein_pos >= P->fadein_len) {
                h->state = 0;
            }
        }
        out[i] = o;
    }
    return 0;
}

/* logs: [kmax_upd, kmax_raw, upd_n, upd_fail, upd_unstable, overload, gmin, g, e, n_td, n_tr] */
void rc_stats(void *ph, double *o)
{
    rc_t *h = ph;
    core_t *c = &h->c;
    o[0] = c->kmax_upd;
    o[1] = c->kmax_raw;
    o[2] = c->upd_n;
    o[3] = c->upd_fail;
    o[4] = c->upd_unstable;
    o[5] = (double)c->overload;
    o[6] = c->gmin;
    o[7] = c->g;
    o[8] = c->e;
    o[9] = (double)c->n_td;
    o[10] = (double)c->n_tr;
}

int rc_par_bytes(void) { return (int)sizeof(rc_par_t); }

/* training helper: log the normalized residual u = d / env of every encoded sample */
void rc_set_ulog(void *ph, double *buf, long cap)
{
    rc_t *h = ph;
    h->ulog = buf;
    h->ulog_cap = cap;
    h->ulog_n = 0;
}

long rc_ulog_n(void *ph) { return ((rc_t *)ph)->ulog_n; }
