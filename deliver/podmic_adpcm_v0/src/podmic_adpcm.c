/*
 * PodMic Air ADPCM v0: forward-adaptive ADPCM, single-precision float (podmic_adpcm.h).
 * RODE's own design (adpcm_plus step 1, float port of the double reference model).
 *
 * Packet, 81 bytes, bits LSB first within each field and each byte:
 *   1 bit      flag (always 1 in v0: the LSF of every packet is coded on its own; reserved)
 *   3 x 5 bit  scale factors, one per 40 samples: log2 envelope = sf_min_log2 + index x sf_step
 *   32 bit     12 LSF indices (bits per coefficient in adp_tab.lsf_bits)
 *   600 bit    120 residual indices: bit 4 sign, bits 0..3 magnitude (16 levels, no zero level)
 *
 * Encoder per packet:
 *   - LPC 12 from a 240-sample window (previous + current packet), lag window, white-noise
 *     correction, Levinson, bandwidth expansion gamma^k;
 *   - LSF, quantized per packet without prediction, interpolated over 3 subblocks;
 *   - scale factor per 40 samples, open loop, optionally refined (ADP_SF_SEARCH);
 *   - 5-bit residual with an in-block envelope step and noise feedback
 *     W = A(z/g1) / A(z/g2) x (1 - tilt z^-1).
 * Decoder: synthesis from the packet alone (plus the filter history).
 *   - Lost packet: extrapolation with the last coefficients, fade to silence.
 *   - Next good packet: crossfade.
 *   - After 8 lost packets: restart with a fade-in.
 *
 * Determinism: only + - * / and comparisons on float, plus our own exp2 / log2 / cos below (no
 * libm), so every IEEE-754 platform gives identical bits if compiled with -ffp-contract=off and
 * without -ffast-math.
 *
 * Copyright (c) 2026 RODE. RODE proprietary.
 */
#include <string.h>

#include "podmic_adpcm.h"
#include "podmic_adpcm_tables.h"

#define LIB_VERSION "podmic_adpcm 0.1.0"
#define P ADP_ORDER
#define N ADP_FRAME_NS
#define NQ (ADP_ORDER + 1)        /* noise-feedback history length */
#define PI_F 3.14159265358979f
#define HALF_PI_F 1.57079632679490f

/* ------------------------------------------------------------------ own math (no libm) */

static inline int ifloor(float x)
{
	int n = (int)x;

	return (x < (float)n) ? n - 1 : n;
}

static inline float pow2i(int n)   /* 2^n, n in [-126, 127] */
{
	union { uint32_t u; float f; } v;

	if (n < -126) {
		n = -126;
	}
	if (n > 127) {
		n = 127;
	}
	v.u = (uint32_t)(n + 127) << 23;
	return v.f;
}

/* 2^x: 2^n x sqrt(2) x 2^t, t = frac - 0.5 in [-0.5, 0.5), Taylor of e^(t ln2) to t^7 (rel. error < 1e-8) */
static float adp_exp2(float x)
{
	const int n = ifloor(x);
	const float t = (x - (float)n) - 0.5f;
	const float y = t * 0.693147180559945f;
	float p = 1.0f + y * (1.0f + y * (0.5f + y * (0.166666666666667f + y * (0.0416666666666667f +
		  y * (0.00833333333333333f + y * (0.00138888888888889f + y * 0.000198412698412698f))))));

	return p * 1.41421356237310f * pow2i(n);
}

/* log2(x), x > 0 normal: exponent + atanh series on the mantissa in [sqrt(0.5), sqrt(2)) */
static float adp_log2(float x)
{
	union { uint32_t u; float f; } v = { .f = x };
	int ex = (int)((v.u >> 23) & 0xFFu) - 127;

	v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;   /* mantissa in [1, 2) */
	float m = v.f;

	if (m > 1.41421356237310f) {
		m *= 0.5f;
		ex++;
	}
	const float u = (m - 1.0f) / (m + 1.0f), u2 = u * u;
	const float ln = 2.0f * u * (1.0f + u2 * (0.333333333333333f + u2 * (0.2f + u2 * (0.142857142857143f +
			 u2 * 0.111111111111111f))));

	return (float)ex + ln * 1.44269504088896f;
}

/* cos(x), x in [0, pi] (the LSF range): Taylor to y^14 on [0, pi/2] */
static float adp_cos(float x)
{
	float s = 1.0f, y = x;

	if (y > HALF_PI_F) {
		y = PI_F - y;
		s = -1.0f;
	}
	const float z = y * y;
	const float c = 1.0f - z * (0.5f - z * (0.0416666666666667f - z * (0.00138888888888889f -
			z * (2.48015873015873e-05f - z * (2.75573192239859e-07f - z * (2.08767569878681e-09f -
			z * 1.14707455977297e-11f))))));

	return s * c;
}

/* ------------------------------------------------------------------ LPC / LSF */

static int levinson(const float *R, float *a)
{   /* A(z) = 1 - sum a_k z^-k; 0 ok, -1 not positive definite */
	float tmp[P + 1], err = R[0];

	if (!(err > 0.0f)) {
		return -1;
	}
	for (int i = 1; i <= P; i++) {
		float acc = R[i];

		for (int j = 1; j < i; j++) {
			acc -= a[j - 1] * R[i - j];
		}
		const float k = acc / err;

		if (!(k < 1.0f && k > -1.0f)) {
			return -1;
		}
		for (int j = 1; j < i; j++) {
			tmp[j] = a[j - 1] - k * a[i - j - 1];
		}
		for (int j = 1; j < i; j++) {
			a[j - 1] = tmp[j];
		}
		a[i - 1] = k;
		err *= 1.0f - k * k;
	}
	return 0;
}

/* Chebyshev series c[0..P/2] in x = cos(w), Clenshaw */
static float cheb(const float *c, float x)
{
	float b1 = 0.0f, b2 = 0.0f;

	for (int m = P / 2; m >= 1; m--) {
		const float b0 = 2.0f * x * b1 - b2 + c[m];

		b2 = b1;
		b1 = b0;
	}
	return x * b1 - b2 + c[0];
}

/* A -> LSF (rad, ascending). P'(z) = P(z) / (1 + z^-1), Q'(z) = Q(z) / (1 - z^-1) are symmetric of
 * order P; their roots on (0, pi) are the LSFs. Grid search on adp_tab.grid_cos, then bisection in w.
 * 0 ok, -1 root count wrong.
 */
static int a2lsf(const float *a, float *lsf)
{
	float A[P + 2], pp[P + 1], qq[P + 1], cp[P / 2 + 1], cq[P / 2 + 1];
	int n = 0;

	A[0] = 1.0f;
	for (int k = 1; k <= P; k++) {
		A[k] = -a[k - 1];
	}
	A[P + 1] = 0.0f;
	/* P_k = A_k + A_{P+1-k}, Q_k = A_k - A_{P+1-k}; deflate */
	pp[0] = 1.0f;
	qq[0] = 1.0f;
	for (int k = 1; k <= P; k++) {
		pp[k] = (A[k] + A[P + 1 - k]) - pp[k - 1];
		qq[k] = (A[k] - A[P + 1 - k]) + qq[k - 1];
	}
	cp[0] = pp[P / 2];
	cq[0] = qq[P / 2];
	for (int m = 1; m <= P / 2; m++) {
		cp[m] = 2.0f * pp[P / 2 - m];
		cq[m] = 2.0f * qq[P / 2 - m];
	}
	for (int pq = 0; pq < 2; pq++) {
		const float *c = pq ? cq : cp;
		float f0 = cheb(c, adp_tab.grid_cos[0]);

		for (int i = 1; i <= ADP_GRID; i++) {
			const float f1 = cheb(c, adp_tab.grid_cos[i]);

			if ((f0 < 0.0f) != (f1 < 0.0f)) {
				float lo = PI_F * (float)(i - 1) / (float)ADP_GRID, hi = PI_F * (float)i / (float)ADP_GRID;
				float flo = f0;

				for (int it = 0; it < 16; it++) {
					const float mid = 0.5f * (lo + hi), fm = cheb(c, adp_cos(mid));

					if ((flo < 0.0f) != (fm < 0.0f)) {
						hi = mid;
					} else {
						lo = mid;
						flo = fm;
					}
				}
				if (n < P) {
					lsf[n] = 0.5f * (lo + hi);
				}
				n++;
			}
			f0 = f1;
		}
	}
	if (n != P) {
		return -1;
	}
	for (int i = 1; i < P; i++) {   /* sort */
		for (int j = i; j > 0 && lsf[j] < lsf[j - 1]; j--) {
			const float t = lsf[j];

			lsf[j] = lsf[j - 1];
			lsf[j - 1] = t;
		}
	}
	return 0;
}

/* LSF -> A. The product of the 2nd-order factors is formed in 64-bit fixed point (Q48 coefficients,
 * |coefficient| <= 4^6 = 2^12, Q30 factors): in float the expansion loses enough precision to move the
 * poles of the 12th-order filter (decoder output only ~50 dB from the double reference; with this,
 * ~100 dB). Exact integer arithmetic, so it is also identical on every platform.
 */
#define QC 48

static inline int64_t mulq30(int64_t c, int32_t b)
{   /* (c x b) >> 30, c Q48 (|c| < 2^61), b Q30 */
	const int32_t hi = (int32_t)(c >> 32);
	const uint32_t lo = (uint32_t)c;
	const int64_t ph = (int64_t)hi * b;
	const int64_t pl = (int64_t)lo * b;

	return ph * 4 + (pl >> 30);
}

static void polymul2(int64_t *c, int *m, int32_t b1)
{   /* c *= (1 + b1 z^-1 + z^-2), b1 Q30 */
	int64_t t[P + 4];

	memset(t, 0, sizeof(t));
	for (int k = 0; k <= *m; k++) {
		t[k] += c[k];
		t[k + 1] += mulq30(c[k], b1);
		t[k + 2] += c[k];
	}
	*m += 2;
	memcpy(c, t, sizeof(int64_t) * (size_t)(*m + 1));
}

static inline int32_t q30(float v)
{   /* |v| < 2 (|cos| < 1 for LSF in [gap, pi - gap]) */
	const float s = v * 1073741824.0f;

	return (int32_t)(s < 0.0f ? s - 0.5f : s + 0.5f);
}

static void lsf2a(const float *lsf, float *a)
{
	int64_t Pp[P + 4] = { (int64_t)1 << QC }, Qp[P + 4] = { (int64_t)1 << QC };
	int64_t P2[P + 4] = { 0 }, Q2[P + 4] = { 0 };
	int mp = 0, mq = 0;

	for (int i = 0; i < P; i += 2) {
		polymul2(Pp, &mp, q30(-2.0f * adp_cos(lsf[i])));
	}
	for (int i = 1; i < P; i += 2) {
		polymul2(Qp, &mq, q30(-2.0f * adp_cos(lsf[i])));
	}
	for (int k = 0; k <= mp; k++) {
		P2[k] += Pp[k];
		P2[k + 1] += Pp[k];
	}
	for (int k = 0; k <= mq; k++) {
		Q2[k] += Qp[k];
		Q2[k + 1] -= Qp[k];
	}
	for (int k = 1; k <= P; k++) {   /* a = -(P2 + Q2) / 2, from Q48 */
		a[k - 1] = -(float)(P2[k] + Q2[k]) * (1.0f / 562949953421312.0f);   /* 2^49 */
	}
}

static void lsf_order(float *l)
{
	const float g = adp_tab.lsf_min_gap;

	if (l[0] < g) {
		l[0] = g;
	}
	for (int i = 1; i < P; i++) {
		if (l[i] < l[i - 1] + g) {
			l[i] = l[i - 1] + g;
		}
	}
	if (l[P - 1] > PI_F - g) {
		l[P - 1] = PI_F - g;
		for (int i = P - 2; i >= 0; i--) {
			if (l[i] > l[i + 1] - g) {
				l[i] = l[i + 1] - g;
			}
		}
	}
}

/* ------------------------------------------------------------------ bits */

struct bits {
	uint8_t *b;
	int pos;
};

static void putb(struct bits *w, uint32_t v, int n)
{
	for (int i = 0; i < n; i++, w->pos++) {
		if ((v >> i) & 1U) {
			w->b[w->pos >> 3] |= (uint8_t)(1U << (w->pos & 7));
		}
	}
}

static uint32_t getb(struct bits *r, int n)
{
	uint32_t v = 0;

	for (int i = 0; i < n; i++, r->pos++) {
		v |= (uint32_t)((r->b[r->pos >> 3] >> (r->pos & 7)) & 1U) << i;
	}
	return v;
}

/* ------------------------------------------------------------------ shared pieces */

static void syn_reset(struct adp_syn *s)
{
	memset(s, 0, sizeof(*s));
	memcpy(s->lsf_prev, adp_tab.lsf_mean, sizeof(s->lsf_prev));
	lsf2a(s->lsf_prev, s->alast);
}

/* the new packet's LSF: per-subblock A by interpolation from the previous packet's */
static void lsf_apply(struct adp_syn *s, const float *lsf_new)
{
	float l[P];

	for (int j = 0; j < ADP_NSUB; j++) {
		const float w = (float)(j + 1) / (float)ADP_NSUB;

		for (int i = 0; i < P; i++) {
			l[i] = (1.0f - w) * s->lsf_prev[i] + w * lsf_new[i];
		}
		lsf_order(l);
		lsf2a(l, s->a[j]);
	}
	memcpy(s->alast, s->a[ADP_NSUB - 1], sizeof(s->alast));
	memcpy(s->lsf_prev, lsf_new, sizeof(s->lsf_prev));
}

static void lsf_dequant(const int *idx, float *lsf)
{
	for (int i = 0; i < P; i++) {
		lsf[i] = adp_tab.lsf_mean[i] + adp_tab.lsf_tab[i][idx[i]];
	}
	lsf_order(lsf);
}

static inline int quant(float u, int *mag)
{
	const float au = u < 0.0f ? -u : u;
	int lo = 0, hi = 15;

	while (lo < hi) {
		const int mid = (lo + hi) / 2;

		if (au >= adp_tab.thr[mid]) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	*mag = lo;
	return ((u < 0.0f) << 4) | lo;
}

static inline float pred(const struct adp_syn *s, const float *a)
{
	const float *h = &s->hb[s->hi];
	float acc = 0.0f;

	for (int k = 0; k < P; k++) {
		acc += a[k] * h[k];
	}
	return acc;
}

static inline void push(struct adp_syn *s, float v)
{
	s->hi = (uint8_t)(s->hi == 0 ? P - 1 : s->hi - 1);
	s->hb[s->hi] = v;
	s->hb[s->hi + P] = v;
}

static inline void fine(struct adp_syn *s, int mag, float sfq)
{
	s->e += adp_tab.jay[mag];
	if (s->e > sfq + adp_tab.fine_clamp) {
		s->e = sfq + adp_tab.fine_clamp;
	}
	if (s->e < sfq - adp_tab.fine_clamp) {
		s->e = sfq - adp_tab.fine_clamp;
	}
}

static inline float clamp2(float v)
{
	return v > 2.0f ? 2.0f : (v < -2.0f ? -2.0f : v);
}

/* ------------------------------------------------------------------ encoder */

void adp_enc_init(adp_enc_t *h)
{
	memset(h, 0, sizeof(*h));
	syn_reset(&h->s);
}

void adp_enc_reset(adp_enc_t *h)
{
	adp_enc_init(h);
}

/* encoder state the scale-factor search clones */
struct encst {
	struct adp_syn s;
	float qb[2 * NQ], eb[2 * NQ];
	uint8_t qi;
};

static void nf_design(adp_enc_t *h, const float *a)
{
	float c1[P + 2];

	memset(h->nb, 0, sizeof(h->nb));
	memset(h->nk, 0, sizeof(h->nk));
	memset(c1, 0, sizeof(c1));
	c1[0] = 1.0f;
	for (int k = 1; k <= P; k++) {
		h->nb[k] = -a[k - 1] * adp_tab.nf_g2_pow[k - 1];
		c1[k] = -a[k - 1] * adp_tab.nf_g1_pow[k - 1];
	}
	for (int k = 1; k <= P + 1; k++) {
		h->nk[k] = (k <= P ? c1[k] : 0.0f) - adp_tab.nf_tilt * c1[k - 1];
	}
}

/* code scale-factor block b with scale index qq; returns sum (d - dq)^2 (the weighted error) */
static float enc_sub(const adp_enc_t *h, struct encst *st, const float *x, int b, int qq, uint8_t *idx)
{
	const float sfq = adp_tab.sf_min_log2 + (float)qq * adp_tab.sf_step;
	float err = 0.0f;

	st->s.e = sfq;
	for (int i = 0; i < ADP_SF_LEN; i++) {
		const int n0 = b * ADP_SF_LEN + i;
		const float *a = st->s.a[n0 * ADP_NSUB / N];
		const float env = adp_exp2(st->s.e);
		const float pr = pred(&st->s, a);
		const float *qh = &st->qb[st->qi], *eh = &st->eb[st->qi];
		float fb = 0.0f;

		for (int k = 1; k <= P; k++) {
			fb += h->nb[k] * qh[k - 1];
		}
		for (int k = 1; k <= P + 1; k++) {
			fb -= h->nk[k] * eh[k - 1];
		}
		const float d = x[n0] - pr - fb;
		int mag;
		const int id = quant(d / env, &mag);
		const float dq = ((id & 16) ? -adp_tab.lev[mag] : adp_tab.lev[mag]) * env;

		err += (d - dq) * (d - dq);
		const float v = clamp2(pr + dq);
		const float eps = x[n0] - v;

		st->qi = (uint8_t)(st->qi == 0 ? NQ - 1 : st->qi - 1);
		st->qb[st->qi] = eps - fb;
		st->qb[st->qi + NQ] = eps - fb;
		st->eb[st->qi] = eps;
		st->eb[st->qi + NQ] = eps;
		if (idx != NULL) {
			idx[n0] = (uint8_t)id;
		}
		push(&st->s, v);
		fine(&st->s, mag, sfq);
	}
	return err;
}

static void st_load(struct encst *st, const adp_enc_t *h)
{
	st->s = h->s;
	memcpy(st->qb, h->qb, sizeof(st->qb));
	memcpy(st->eb, h->eb, sizeof(st->eb));
	st->qi = h->qi;
}

void adp_encode_f32(adp_enc_t *h, const float x[ADP_FRAME_NS], uint8_t out[ADP_PKT_BYTES])
{
	struct bits w = { out, 0 };
	float wx[2 * N], R[P + 1], a[P], lsf[P], lq[P];
	int li[P], sfi[ADP_NSUB];
	uint8_t idx[N];

	memset(out, 0, ADP_PKT_BYTES);
	putb(&w, 1U, 1);   /* v0: every packet's LSF coded on its own */

	memmove(h->xin, h->xin + N, sizeof(float) * N);
	memcpy(h->xin + N, x, sizeof(float) * N);
	/* analysis */
	for (int i = 0; i < 2 * N; i++) {
		wx[i] = h->xin[i] * adp_tab.win[i];
	}
	for (int k = 0; k <= P; k++) {
		float acc = 0.0f;

		for (int i = k; i < 2 * N; i++) {
			acc += wx[i] * wx[i - k];
		}
		R[k] = acc * adp_tab.lagwin[k];
	}
	R[0] *= adp_tab.wnc;
	int ok = R[0] > 1e-14f && levinson(R, a) == 0;

	if (ok) {
		for (int k = 0; k < P; k++) {
			a[k] *= adp_tab.gamma_pow[k];
		}
		ok = a2lsf(a, lsf) == 0;
	}
	if (!ok) {
		h->lsf_fail++;
		memcpy(lsf, h->s.lsf_prev, sizeof(lsf));
		lsf2a(lsf, a);
	}
	nf_design(h, a);
	/* LSF: nearest level per coefficient around the mean */
	for (int i = 0; i < P; i++) {
		const float r = lsf[i] - adp_tab.lsf_mean[i];
		const int nl = 1 << adp_tab.lsf_bits[i];
		float bd = 1e30f;

		li[i] = 0;
		for (int j = 0; j < nl; j++) {
			float dd = r - adp_tab.lsf_tab[i][j];

			dd = dd < 0.0f ? -dd : dd;
			if (dd < bd) {
				bd = dd;
				li[i] = j;
			}
		}
	}
	lsf_dequant(li, lq);
	lsf_apply(&h->s, lq);
	/* scale factors and residual per block */
	for (int b = 0; b < ADP_NSUB; b++) {
		const float *xb = x + b * ADP_SF_LEN;
		const float *ab = h->s.a[(b * ADP_SF_LEN) * ADP_NSUB / N];
		float acc = 0.0f;   /* open loop: residual of the input through A */

		for (int i = 0; i < ADP_SF_LEN; i++) {
			float r = xb[i];

			for (int k = 0; k < P; k++) {
				const int t = i - 1 - k;

				r -= ab[k] * (t >= 0 ? xb[t] : h->xh[-t - 1]);
			}
			acc += r * r;
		}
		const float el = 0.5f * adp_log2(acc / (float)ADP_SF_LEN + 1e-20f) + adp_tab.sf_bias;
		int q0 = ifloor((el - adp_tab.sf_min_log2) / adp_tab.sf_step + 0.5f);

		q0 = q0 < 0 ? 0 : (q0 > 31 ? 31 : q0);
		int best = q0;
		struct encst st;

#if ADP_SF_SEARCH > 0
		float be = 3.0e38f;

		for (int q = q0 - ADP_SF_SEARCH; q <= q0 + ADP_SF_SEARCH; q++) {
			if (q < 0 || q > 31) {
				continue;
			}
			st_load(&st, h);
			const float e = enc_sub(h, &st, x, b, q, NULL);

			if (e < be) {
				be = e;
				best = q;
			}
		}
#endif
		sfi[b] = best;
		st_load(&st, h);
		(void)enc_sub(h, &st, x, b, best, idx);
		h->s = st.s;
		memcpy(h->qb, st.qb, sizeof(h->qb));
		memcpy(h->eb, st.eb, sizeof(h->eb));
		h->qi = st.qi;
		for (int i = 0; i < ADP_SF_LEN; i++) {
			memmove(h->xh + 1, h->xh, sizeof(float) * (P - 1));
			h->xh[0] = xb[i];
		}
	}
	for (int b = 0; b < ADP_NSUB; b++) {
		putb(&w, (uint32_t)sfi[b], 5);
	}
	for (int i = 0; i < P; i++) {
		putb(&w, (uint32_t)li[i], adp_tab.lsf_bits[i]);
	}
	for (int i = 0; i < N; i++) {
		putb(&w, idx[i], 5);
	}
	h->n_pkt++;
}

void adp_encode(adp_enc_t *h, const int16_t pcm[ADP_FRAME_NS], uint8_t out[ADP_PKT_BYTES])
{
	float x[N];

	for (int i = 0; i < N; i++) {
		x[i] = (float)pcm[i] * (1.0f / 32768.0f);
	}
	adp_encode_f32(h, x, out);
}

/* ------------------------------------------------------------------ decoder */

void adp_dec_init(adp_dec_t *h)
{
	memset(h, 0, sizeof(*h));
	syn_reset(&h->s);
	h->fgain = 1.0f;
	h->xf_pos = 1 << 30;
	h->fade_pos = 1 << 30;
	h->first = 1;
}

void adp_dec_reset(adp_dec_t *h)
{
	adp_dec_init(h);
}

static inline float conceal_sample(struct adp_syn *s)
{
	const float v = clamp2(pred(s, s->alast));

	push(s, v);
	return v;
}

void adp_decode_f32(adp_dec_t *h, const uint8_t *in, float out[ADP_FRAME_NS])
{
	if (in == NULL) {
		h->lost_run++;
		for (int i = 0; i < N; i++) {
			const float v = conceal_sample(&h->s);

			if (h->conceal_n >= adp_tab.conceal_full) {
				h->fgain -= 1.0f / (float)adp_tab.fade_len;
				if (h->fgain < 0.0f) {
					h->fgain = 0.0f;
				}
			}
			h->conceal_n++;
			out[i] = h->first ? 0.0f : h->fgain * v;
		}
		return;
	}
	struct bits r = { (uint8_t *)in, 0 };
	int sfi[ADP_NSUB], li[P];
	float lq[P];

	(void)getb(&r, 1);   /* flag: always 1 in v0 */
	for (int b = 0; b < ADP_NSUB; b++) {
		sfi[b] = (int)getb(&r, 5);
	}
	for (int i = 0; i < P; i++) {
		li[i] = (int)getb(&r, adp_tab.lsf_bits[i]);
	}
	const int restart = h->first || h->lost_run >= (int32_t)adp_tab.mute_after;

	if (restart) {
		syn_reset(&h->s);
		h->fade_pos = 0;
		h->xf_pos = 1 << 30;
	} else if (h->lost_run > 0) {
		h->conc = h->s;
		h->conc_gain = h->fgain;
		h->xf_pos = 0;
	}
	lsf_dequant(li, lq);
	lsf_apply(&h->s, lq);
	h->lost_run = 0;
	h->conceal_n = 0;
	h->fgain = 1.0f;
	h->first = 0;
	for (int b = 0; b < ADP_NSUB; b++) {
		const float sfq = adp_tab.sf_min_log2 + (float)sfi[b] * adp_tab.sf_step;

		h->s.e = sfq;
		for (int i = 0; i < ADP_SF_LEN; i++) {
			const int n0 = b * ADP_SF_LEN + i;
			const float *a = h->s.a[n0 * ADP_NSUB / N];
			const int id = (int)getb(&r, 5), mag = id & 15;
			const float env = adp_exp2(h->s.e);
			const float dq = ((id & 16) ? -adp_tab.lev[mag] : adp_tab.lev[mag]) * env;
			float o = clamp2(pred(&h->s, a) + dq);

			push(&h->s, o);
			fine(&h->s, mag, sfq);
			if (h->xf_pos < (int32_t)adp_tab.xfade_len) {
				const float cs = conceal_sample(&h->conc);
				const float wg = ((float)h->xf_pos + 1.0f) / ((float)adp_tab.xfade_len + 1.0f);

				o = wg * o + (1.0f - wg) * h->conc_gain * cs;
				h->xf_pos++;
			}
			if (h->fade_pos < (int32_t)adp_tab.fadein_len) {
				o *= ((float)h->fade_pos + 1.0f) / ((float)adp_tab.fadein_len + 1.0f);
				h->fade_pos++;
			}
			out[n0] = o;
		}
	}
}

void adp_decode(adp_dec_t *h, const uint8_t *in, int16_t pcm[ADP_FRAME_NS])
{
	float y[N];

	adp_decode_f32(h, in, y);
	for (int i = 0; i < N; i++) {
		const float s = y[i] * 32768.0f;
		/* round half away from zero, saturate */
		int v = (int)(s < 0.0f ? s - 0.5f : s + 0.5f);

		pcm[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
	}
}

/* ------------------------------------------------------------------ versions */

const char *adp_version(void)
{
	static char buf[48];

	if (buf[0] == '\0') {
		const char *a = LIB_VERSION " tables ";
		uint32_t v = adp_tab.version, d = 1000000000U;
		int n = 0, started = 0;

		while (*a != '\0' && n < (int)sizeof(buf) - 12) {
			buf[n++] = *a++;
		}
		for (; d > 0U; d /= 10U) {
			const uint32_t q = v / d;

			if (q != 0U || started || d == 1U) {
				buf[n++] = (char)('0' + q);
				started = 1;
			}
			v -= q * d;
		}
		buf[n] = '\0';
	}
	return buf;
}

uint32_t adp_tables_version(void)
{
	return adp_tab.version;
}
