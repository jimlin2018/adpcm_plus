/*
 * PodMic Air ADPCM v0: forward-adaptive ADPCM, single-precision float (podmic_adpcm.h).
 * RODE's own design (adpcm_plus step 1, float port of the double reference model).
 *
 * Packet, 81 bytes, bits LSB first within each field and each byte (header = bytes 0..5, residual = bytes 6..80):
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

/* optional profiling hook (target benches): ADP_PROF_MARK(k) at the start of each stage */
#ifndef ADP_PROF_MARK
#define ADP_PROF_MARK(k) ((void)0)
#endif

#define LIB_VERSION "podmic_adpcm 0.5.0"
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

/* cos(x), x in [0, pi] (the LSF range): nearest point a = pi i / GRID of adp_tab.grid_cos, then
 * cos(a + d) = cos a cos d - sin a sin d with |d| <= pi / (2 GRID); sin a = cos(pi/2 - a) from the same
 * grid; cos d, sin d by short series (error < 1e-13)
 */
static float adp_cos(float x)
{
	const float GS = (float)ADP_GRID / PI_F;
	int i = (int)(x * GS + 0.5f);

	i = i < 0 ? 0 : (i > ADP_GRID ? ADP_GRID : i);
	const float d = x - (float)i * (PI_F / (float)ADP_GRID), d2 = d * d;
	const float cd = 1.0f - d2 * (0.5f - d2 * 0.0416666666666667f);
	const float sd = d * (1.0f - d2 * 0.166666666666667f);
	const float ca = adp_tab.grid_cos[i];
	const float sa = adp_tab.grid_cos[i <= ADP_GRID / 2 ? ADP_GRID / 2 - i : i - ADP_GRID / 2];

	return ca * cd - sa * sd;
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
 * order P; their roots on (0, pi) interlace (P', Q', P', ...) and are the LSFs. One pass over a coarse
 * grid (every ADP_GRID_STEP-th point of adp_tab.grid_cos) evaluating only the polynomial whose root
 * comes next; each sign change: ADP_BISECT bisections in w, then linear interpolation.
 * 0 ok, -1 root count wrong.
 */
#define ADP_GRID_STEP 2
#define ADP_BISECT 4

static int a2lsf(const float *a, float *lsf)
{
	float A[P + 2], pp[P + 1], qq[P + 1], cc[2][P / 2 + 1];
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
	cc[0][0] = pp[P / 2];
	cc[1][0] = qq[P / 2];
	for (int m = 1; m <= P / 2; m++) {
		cc[0][m] = 2.0f * pp[P / 2 - m];
		cc[1][m] = 2.0f * qq[P / 2 - m];
	}
	const float H = PI_F / (float)ADP_GRID;
	int i0 = 0;
	float f0 = cheb(cc[0], adp_tab.grid_cos[0]);

	for (int i = ADP_GRID_STEP; i <= ADP_GRID && n < P; i += ADP_GRID_STEP) {
		const float *c = cc[n & 1];
		const float f1 = cheb(c, adp_tab.grid_cos[i]);

		if ((f0 < 0.0f) != (f1 < 0.0f)) {
			float lo = H * (float)i0, hi = H * (float)i, flo = f0, fhi = f1;

			for (int it = 0; it < ADP_BISECT; it++) {
				const float mid = 0.5f * (lo + hi), fm = cheb(c, adp_cos(mid));

				if ((flo < 0.0f) != (fm < 0.0f)) {
					hi = mid;
					fhi = fm;
				} else {
					lo = mid;
					flo = fm;
				}
			}
			const float r = lo + (hi - lo) * (flo / (flo - fhi));

			lsf[n++] = r;
			/* continue from the root with the other polynomial */
			if (n < P) {
				f0 = cheb(cc[n & 1], adp_cos(r));
				/* the next root lies above r: restart the interval at r (w), grid point i */
				i0 = i;
				{
					const float fg = cheb(cc[n & 1], adp_tab.grid_cos[i]);

					if ((f0 < 0.0f) != (fg < 0.0f) && r < H * (float)i) {
						/* the other polynomial's root is between r and grid point i */
						float l2 = r, h2 = H * (float)i, fl2 = f0, fh2 = fg;

						for (int it = 0; it < ADP_BISECT; it++) {
							const float mid = 0.5f * (l2 + h2), fm = cheb(cc[n & 1], adp_cos(mid));

							if ((fl2 < 0.0f) != (fm < 0.0f)) {
								h2 = mid;
								fh2 = fm;
							} else {
								l2 = mid;
								fl2 = fm;
							}
						}
						lsf[n++] = l2 + (h2 - l2) * (fl2 / (fl2 - fh2));
						if (n < P) {
							f0 = cheb(cc[n & 1], adp_tab.grid_cos[i]);
						}
					} else {
						f0 = fg;
					}
				}
				continue;
			}
		}
		i0 = i;
		f0 = f1;
	}
	if (n != P) {
		return -1;
	}
	for (int i = 1; i < P; i++) {
		if (!(lsf[i] > lsf[i - 1])) {
			return -1;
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

static inline int32_t q30(float v)
{   /* |v| < 2 (|cos| < 1 for LSF in [gap, pi - gap]) */
	const float s = v * 1073741824.0f;

	return (int32_t)(s < 0.0f ? s - 0.5f : s + 0.5f);
}

/* product of the 6 factors (1 + b z^-1 + z^-2), b = -2 cos(lsf[2j + odd]): a palindromic polynomial of
 * degree 12; only c[0..6] are kept (c[k] = c[12 - k]). In-place, top index down.
 */
static void lsf_poly(const float *lsf, int64_t c[P / 2 + 1])
{
	const int32_t b0 = q30(-2.0f * adp_cos(lsf[0]));

	c[0] = (int64_t)1 << QC;
	c[1] = (int64_t)b0 << (QC - 30);
	c[2] = c[0];
	for (int j = 1; j < P / 2; j++) {
		const int32_t b = q30(-2.0f * adp_cos(lsf[2 * j]));
		const int K = j + 1;   /* new middle index (new degree 2K) */

		/* c'[K] = c[K] + b c[K-1] + c[K-2], with c[K] = c[K-2] (old degree 2K - 2) */
		c[K] = 2 * c[K - 2] + mulq30(c[K - 1], b);
		for (int k = K - 1; k >= 2; k--) {
			c[k] += mulq30(c[k - 1], b) + c[k - 2];
		}
		c[1] += mulq30(c[0], b);
	}
}

/* int64 -> float, the same on every IEEE platform */
static inline float i64f(int64_t v)
{
	return (float)(int32_t)(v >> 32) * 4294967296.0f + (float)(uint32_t)v;
}

static void lsf2a(const float *lsf, float *a)
{
	int64_t pc[P / 2 + 1], qc[P / 2 + 1];

	lsf_poly(lsf, pc);
	lsf_poly(lsf + 1, qc);
	/* P2 = P' (1 + z^-1), Q2 = Q' (1 - z^-1); a_k = -(P2_k + Q2_k) / 2, from Q48 */
	for (int k = 1; k <= P; k++) {
		const int64_t p1 = pc[k <= P / 2 ? k : P - k], p0 = pc[k - 1 <= P / 2 ? k - 1 : P - k + 1];
		const int64_t q1 = qc[k <= P / 2 ? k : P - k], q0 = qc[k - 1 <= P / 2 ? k - 1 : P - k + 1];

		a[k - 1] = -i64f((p1 + p0) + (q1 - q0)) * (1.0f / 562949953421312.0f);   /* 2^49 */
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

/* Layout: header (flag, scale factors, LSF indices) = 48 bits = bytes 0..5, LSB first; residual =
 * bytes 6..80, 8 indices of 5 bits per 5 bytes, LSB first.
 */
#define HDR_BYTES 6

static void hdr_write(uint8_t *b, const int *sfi, const int *li)
{
	uint64_t v = 1U;   /* flag */
	int pos = 1;

	for (int i = 0; i < ADP_NSUB; i++, pos += 5) {
		v |= (uint64_t)sfi[i] << pos;
	}
	for (int i = 0; i < P; i++) {
		v |= (uint64_t)li[i] << pos;
		pos += adp_tab.lsf_bits[i];
	}
	for (int i = 0; i < HDR_BYTES; i++) {
		b[i] = (uint8_t)(v >> (8 * i));
	}
}

static void hdr_read(const uint8_t *b, int *sfi, int *li)
{
	uint32_t lo = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	const uint32_t hi = (uint32_t)b[4] | (uint32_t)b[5] << 8;

	/* bits 1..15: scale factors; bits 16..47: LSF indices (32 bits = hi:lo >> 16) */
	sfi[0] = (int)((lo >> 1) & 31U);
	sfi[1] = (int)((lo >> 6) & 31U);
	sfi[2] = (int)((lo >> 11) & 31U);
	uint32_t l = (lo >> 16) | (hi << 16);

	for (int i = 0; i < P; i++) {
		const int nb = adp_tab.lsf_bits[i];

		li[i] = (int)(l & ((1U << nb) - 1U));
		l >>= nb;
	}
}

static void res_write(uint8_t *b, const uint8_t *idx)
{
	for (int g = 0; g < N / 8; g++, b += 5, idx += 8) {
		const uint32_t lo = (uint32_t)idx[0] | (uint32_t)idx[1] << 5 | (uint32_t)idx[2] << 10 |
				    (uint32_t)idx[3] << 15 | (uint32_t)idx[4] << 20 | (uint32_t)idx[5] << 25 |
				    (uint32_t)idx[6] << 30;
		const uint32_t hi = (uint32_t)idx[6] >> 2 | (uint32_t)idx[7] << 3;

		b[0] = (uint8_t)lo;
		b[1] = (uint8_t)(lo >> 8);
		b[2] = (uint8_t)(lo >> 16);
		b[3] = (uint8_t)(lo >> 24);
		b[4] = (uint8_t)hi;
	}
}

static void res_read(const uint8_t *b, uint8_t *idx)
{
	for (int g = 0; g < N / 8; g++, b += 5, idx += 8) {
		const uint32_t lo = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
		const uint32_t hi = b[4];

		idx[0] = (uint8_t)(lo & 31U);
		idx[1] = (uint8_t)((lo >> 5) & 31U);
		idx[2] = (uint8_t)((lo >> 10) & 31U);
		idx[3] = (uint8_t)((lo >> 15) & 31U);
		idx[4] = (uint8_t)((lo >> 20) & 31U);
		idx[5] = (uint8_t)((lo >> 25) & 31U);
		idx[6] = (uint8_t)(((lo >> 30) | (hi << 2)) & 31U);
		idx[7] = (uint8_t)(hi >> 3);
	}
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
	const float *t = adp_tab.thr;
	int m = au >= t[7] ? 8 : 0;   /* 4 compares: thresholds ascending, 16 levels */

	m += au >= t[m + 3] ? 4 : 0;
	m += au >= t[m + 1] ? 2 : 0;
	m += au >= t[m] ? 1 : 0;
	*mag = m;
	return ((u < 0.0f) << 4) | m;
}

/* 12-tap prediction sum a[0] y[-1] + ... + a[11] y[-12], in this order (same bits on every platform) */
#define PRED12(A, Y) (((((((((((((0.0f + (A)[0] * (Y)[-1]) + (A)[1] * (Y)[-2]) + (A)[2] * (Y)[-3]) + \
	(A)[3] * (Y)[-4]) + (A)[4] * (Y)[-5]) + (A)[5] * (Y)[-6]) + (A)[6] * (Y)[-7]) + (A)[7] * (Y)[-8]) + \
	(A)[8] * (Y)[-9]) + (A)[9] * (Y)[-10]) + (A)[10] * (Y)[-11]) + (A)[11] * (Y)[-12]))

#if ADP_ORDER != 12
#error "PRED12 is written for order 12"
#endif

static inline float clamp2(float v)
{
	return v > 2.0f ? 2.0f : (v < -2.0f ? -2.0f : v);
}

#if ADP_SF_LEN * ADP_NSUB != ADP_FRAME_NS
#error "one scale-factor block per LPC subblock assumed"
#endif

/* envelope = 2^sfq x 2^(ej / 100), ej = in-block offset (integer, clamped to +-fine_clamp_i) */
static inline int fine_step(int ej, int mag)
{
	const int j = ej + adp_tab.jay_i[mag], c = adp_tab.fine_clamp_i;

	return j > c ? c : (j < -c ? -c : j);
}

static inline float sf_log2(int q)
{
	return adp_tab.sf_min_log2 + (float)q * adp_tab.sf_step;
}

/* concealment: n samples of y[0..n-1] = clamp(prediction with alast); y[-P..-1] valid */
static void conceal_run(const float *a, float *y, int n)
{
	float al[P];

	memcpy(al, a, sizeof(al));
	for (int i = 0; i < n; i++) {
		y[i] = clamp2(PRED12(al, &y[i]));
	}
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

/* per-packet working buffers: history (P or NQ samples) followed by the packet's samples */
struct encbuf {
	float y[P + N];          /* reconstruction */
	float q[NQ + N];         /* noise-feedback state eps - fb */
	float e[NQ + N];         /* noise-feedback state eps */
	float nb[P], nk[NQ];     /* feedback coefficients, nb[k-1] / nk[k-1] for lag k */
};

static void nf_design(struct encbuf *w, const float *a)
{
	float c1[P + 1];

	c1[0] = 1.0f;
	for (int k = 1; k <= P; k++) {
		w->nb[k - 1] = -a[k - 1] * adp_tab.nf_g2_pow[k - 1];
		c1[k] = -a[k - 1] * adp_tab.nf_g1_pow[k - 1];
	}
	for (int k = 1; k <= P + 1; k++) {
		w->nk[k - 1] = (k <= P ? c1[k] : 0.0f) - adp_tab.nf_tilt * c1[k - 1];
	}
}

/* code scale-factor block b (samples b x SF_LEN ...) with scale index qq; reads the buffers before the
 * block, writes the block's part; returns sum (d - dq)^2
 */
static float enc_sub(struct encbuf *w, const float *a, const float *x, int b, int qq, uint8_t *idx)
{
	const float g = adp_exp2(sf_log2(qq)), gi = adp_exp2(-sf_log2(qq));
	const int n_0 = b * ADP_SF_LEN;
	float al[P], nb[P], nk[NQ];
	float err = 0.0f;
	int ej = 0;

	memcpy(al, a, sizeof(al));
	memcpy(nb, w->nb, sizeof(nb));
	memcpy(nk, w->nk, sizeof(nk));
	for (int i = 0; i < ADP_SF_LEN; i++) {
		const int n0 = n_0 + i;
		float *y = &w->y[P + n0], *q = &w->q[NQ + n0], *e = &w->e[NQ + n0];
		const float env = g * adp_tab.env_tab[ej + ADP_ENV_J];
		const float inv = gi * adp_tab.inv_tab[ej + ADP_ENV_J];
		const float pr = PRED12(al, y);
		float fb = 0.0f;

		fb += nb[0] * q[-1]; fb += nb[1] * q[-2]; fb += nb[2] * q[-3]; fb += nb[3] * q[-4];
		fb += nb[4] * q[-5]; fb += nb[5] * q[-6]; fb += nb[6] * q[-7]; fb += nb[7] * q[-8];
		fb += nb[8] * q[-9]; fb += nb[9] * q[-10]; fb += nb[10] * q[-11]; fb += nb[11] * q[-12];
		fb -= nk[0] * e[-1]; fb -= nk[1] * e[-2]; fb -= nk[2] * e[-3]; fb -= nk[3] * e[-4];
		fb -= nk[4] * e[-5]; fb -= nk[5] * e[-6]; fb -= nk[6] * e[-7]; fb -= nk[7] * e[-8];
		fb -= nk[8] * e[-9]; fb -= nk[9] * e[-10]; fb -= nk[10] * e[-11]; fb -= nk[11] * e[-12];
		fb -= nk[12] * e[-13];
		const float d = x[n0] - pr - fb;
		int mag;
		const int id = quant(d * inv, &mag);
		const float dq = ((id & 16) ? -adp_tab.lev[mag] : adp_tab.lev[mag]) * env;

		err += (d - dq) * (d - dq);
		const float v = clamp2(pr + dq);
		const float eps = x[n0] - v;

		q[0] = eps - fb;
		e[0] = eps;
		y[0] = v;
		if (idx != NULL) {
			idx[n0] = (uint8_t)id;
		}
		ej = fine_step(ej, mag);
	}
	return err;
}

void adp_encode_f32(adp_enc_t *h, const float x[ADP_FRAME_NS], uint8_t out[ADP_PKT_BYTES])
{
	struct encbuf w;
	float wx[2 * N], R[P + 1], a[P], lsf[P], lq[P];
	int li[P], sfi[ADP_NSUB];
	uint8_t idx[N];

	ADP_PROF_MARK(0);
	memmove(h->xin, h->xin + N, sizeof(float) * N);
	memcpy(h->xin + N, x, sizeof(float) * N);
	/* analysis */
	for (int i = 0; i < 2 * N; i++) {
		wx[i] = h->xin[i] * adp_tab.win[i];
	}
	/* autocorrelation, 4 lags per pass; each lag summed in ascending i (same order as one lag at a time) */
	for (int k = 0; k <= P; k += 4) {
		const int nk = (P + 1 - k) < 4 ? (P + 1 - k) : 4;
		float c[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

		for (int i = k; i < k + nk - 1 && i < 2 * N; i++) {   /* head: lags k .. i */
			for (int j = 0; j <= i - k; j++) {
				c[j] += wx[i] * wx[i - k - j];
			}
		}
		if (nk == 4) {
			float c0 = c[0], c1 = c[1], c2 = c[2], c3 = c[3];

			for (int i = k + 3; i < 2 * N; i++) {
				const float v = wx[i];
				const float *u = &wx[i - k];

				c0 += v * u[0];
				c1 += v * u[-1];
				c2 += v * u[-2];
				c3 += v * u[-3];
			}
			c[0] = c0; c[1] = c1; c[2] = c2; c[3] = c3;
		} else {
			for (int i = k + nk - 1; i < 2 * N; i++) {
				for (int j = 0; j < nk; j++) {
					c[j] += wx[i] * wx[i - k - j];
				}
			}
		}
		for (int j = 0; j < nk; j++) {
			R[k + j] = c[j] * adp_tab.lagwin[k + j];
		}
	}
	R[0] *= adp_tab.wnc;
	ADP_PROF_MARK(1);   /* window + autocorrelation done */
	int ok = R[0] > 1e-14f && levinson(R, a) == 0;

	if (ok) {
		for (int k = 0; k < P; k++) {
			a[k] *= adp_tab.gamma_pow[k];
		}
		ADP_PROF_MARK(2);   /* Levinson done */
		ok = a2lsf(a, lsf) == 0;
	}
	ADP_PROF_MARK(3);   /* A -> LSF done */
	if (!ok) {
		h->lsf_fail++;
		memcpy(lsf, h->s.lsf_prev, sizeof(lsf));
		lsf2a(lsf, a);
	}
	nf_design(&w, a);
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
	ADP_PROF_MARK(4);   /* NF design, LSF quantisation, interpolation, LSF -> A done */
	memcpy(w.y, h->s.y, sizeof(h->s.y));
	memcpy(w.q, h->qh, sizeof(h->qh));
	memcpy(w.e, h->eh, sizeof(h->eh));
	/* scale factors and residual per block */
	for (int b = 0; b < ADP_NSUB; b++) {
		const float *xb = h->xin + N + b * ADP_SF_LEN;   /* xb[-1 ..] = earlier input */
		const float *ab = h->s.a[b];
		float acc = 0.0f;   /* open loop: residual of the input through A */

		for (int i = 0; i < ADP_SF_LEN; i++) {
			float r = xb[i];
			const float *u = &xb[i];

			r -= ab[0] * u[-1]; r -= ab[1] * u[-2]; r -= ab[2] * u[-3]; r -= ab[3] * u[-4];
			r -= ab[4] * u[-5]; r -= ab[5] * u[-6]; r -= ab[6] * u[-7]; r -= ab[7] * u[-8];
			r -= ab[8] * u[-9]; r -= ab[9] * u[-10]; r -= ab[10] * u[-11]; r -= ab[11] * u[-12];
			acc += r * r;
		}
		const float el = 0.5f * adp_log2(acc / (float)ADP_SF_LEN + 1e-20f) + adp_tab.sf_bias;
		int q0 = ifloor((el - adp_tab.sf_min_log2) / adp_tab.sf_step + 0.5f);

		q0 = q0 < 0 ? 0 : (q0 > 31 ? 31 : q0);
		ADP_PROF_MARK(5 + 2 * b);   /* open-loop scale factor of block b done */
		int best = q0;

#if ADP_SF_SEARCH > 0
		float be = 3.0e38f;

		for (int q = q0 - ADP_SF_SEARCH; q <= q0 + ADP_SF_SEARCH; q++) {
			if (q < 0 || q > 31) {
				continue;
			}
			const float e = enc_sub(&w, ab, x, b, q, NULL);

			if (e < be) {
				be = e;
				best = q;
			}
		}
#endif
		sfi[b] = best;
		(void)enc_sub(&w, ab, x, b, best, idx);
		ADP_PROF_MARK(6 + 2 * b);   /* residual of block b done */
	}
	memcpy(h->s.y, w.y + N, sizeof(h->s.y));
	memcpy(h->qh, w.q + N, sizeof(h->qh));
	memcpy(h->eh, w.e + N, sizeof(h->eh));
	hdr_write(out, sfi, li);   /* flag 1: every packet's LSF coded on its own */
	res_write(out + HDR_BYTES, idx);
	h->n_pkt++;
	ADP_PROF_MARK(11);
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

/* n concealment samples from s (history updated) into out (may be NULL) */
static void conceal_into(struct adp_syn *s, float *out, int n)
{
	float y[P + N];

	memcpy(y, s->y, sizeof(s->y));
	conceal_run(s->alast, y + P, n);
	memcpy(s->y, y + n, sizeof(s->y));
	if (out != NULL) {
		memcpy(out, y + P, sizeof(float) * (size_t)n);
	}
}

void adp_decode_f32(adp_dec_t *h, const uint8_t *in, float out[ADP_FRAME_NS])
{
	if (in == NULL) {
		const float step = 1.0f / (float)adp_tab.fade_len;
		float v[N];

		h->lost_run++;
		conceal_into(&h->s, v, N);
		for (int i = 0; i < N; i++) {
			if (h->conceal_n >= adp_tab.conceal_full) {
				h->fgain -= step;
				if (h->fgain < 0.0f) {
					h->fgain = 0.0f;
				}
			}
			h->conceal_n++;
			out[i] = h->first ? 0.0f : h->fgain * v[i];
		}
		return;
	}
	int sfi[ADP_NSUB], li[P];
	uint8_t idx[N];
	float lq[P], y[P + N];

	ADP_PROF_MARK(20);
	hdr_read(in, sfi, li);   /* flag (bit 0): always 1 in v0 */
	res_read(in + HDR_BYTES, idx);
	ADP_PROF_MARK(21);   /* unpack done */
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
	ADP_PROF_MARK(22);   /* LSF dequantisation, interpolation, LSF -> A done */
	h->lost_run = 0;
	h->conceal_n = 0;
	h->fgain = 1.0f;
	h->first = 0;
	memcpy(y, h->s.y, sizeof(h->s.y));
	for (int b = 0; b < ADP_NSUB; b++) {
		const float g = adp_exp2(sf_log2(sfi[b]));
		float al[P];
		int ej = 0;

		memcpy(al, h->s.a[b], sizeof(al));
		for (int i = 0; i < ADP_SF_LEN; i++) {
			const int n0 = b * ADP_SF_LEN + i;
			float *yp = &y[P + n0];
			const int id = idx[n0], mag = id & 15;
			const float env = g * adp_tab.env_tab[ej + ADP_ENV_J];
			const float dq = ((id & 16) ? -adp_tab.lev[mag] : adp_tab.lev[mag]) * env;

			yp[0] = clamp2(PRED12(al, yp) + dq);
			ej = fine_step(ej, mag);
		}
	}
	memcpy(h->s.y, y + N, sizeof(h->s.y));
	memcpy(out, y + P, sizeof(float) * N);
	ADP_PROF_MARK(23);   /* synthesis done */
	if (h->xf_pos < (int32_t)adp_tab.xfade_len) {   /* crossfade from the concealment */
		const int n = (int)adp_tab.xfade_len - h->xf_pos < N ? (int)adp_tab.xfade_len - h->xf_pos : N;
		float cs[N];

		conceal_into(&h->conc, cs, n);
		for (int i = 0; i < n; i++) {
			const float wg = ((float)h->xf_pos + 1.0f) / ((float)adp_tab.xfade_len + 1.0f);

			out[i] = wg * out[i] + (1.0f - wg) * h->conc_gain * cs[i];
			h->xf_pos++;
		}
	}
	if (h->fade_pos < (int32_t)adp_tab.fadein_len) {   /* fade-in after a restart */
		const int n = (int)adp_tab.fadein_len - h->fade_pos < N ? (int)adp_tab.fadein_len - h->fade_pos : N;

		for (int i = 0; i < n; i++) {
			out[i] *= ((float)h->fade_pos + 1.0f) / ((float)adp_tab.fadein_len + 1.0f);
			h->fade_pos++;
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
