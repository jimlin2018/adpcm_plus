/*
 * PodMic Air ADPCM: forward-adaptive ADPCM, single-precision float (podmic_adpcm.h).
 * RODE's own design (adpcm_plus step 1, float port of the double reference model codec_ref/fwd_core.c).
 *
 * Packet (bits LSB first within each field and each byte):
 *   header, 48 bits = bytes 0..5:
 *     [frame 120 only: 1 bit flag, always 1 = every packet's LSF coded on its own]
 *     3 x 5 bit  scale factors, one per subblock: log2 envelope = sf_min_log2 + index x sf_step
 *     LSF        12 indices (bits per coefficient in adp_tab.lsf_bits; 32 bits at 120, 33 at 144)
 *   residual, 5 bits per sample = bytes 6..: bit 4 sign, bits 0..3 magnitude (16 levels, no zero
 *     level); 8 samples per 5 bytes
 *
 * Encoder per frame:
 *   - LPC 12 from a window over the previous + current frame: autocorrelation, lag window, white-noise
 *     correction, Levinson, bandwidth expansion;
 *   - LSF, quantized per frame without prediction, interpolated over 3 subblocks;
 *   - scale factor per subblock, open loop (optionally refined, ADP_SF_SEARCH);
 *   - 5-bit residual with an in-block envelope step and noise feedback
 *     W = A(z/g1) / A(z/g2) x (1 - tilt z^-1).
 * Decoder: synthesis from the packet alone (plus the filter history).
 *   - Lost packet: extrapolation with the last coefficients, fade to silence.
 *   - Next good packet: crossfade.  After mute_after lost packets: restart with a fade-in.
 *
 * Determinism: float + - * / and comparisons, integer arithmetic, our own exp2 / log2 / cos (no libm);
 * every sum is written with explicit parentheses. Every IEEE-754 platform gives identical bits if
 * compiled with -ffp-contract=off and without -ffast-math.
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

#define LIB_VERSION "podmic_adpcm 0.7.3"
#define P ADP_ORDER
#define N ADP_FRAME_NS
#define NQ (ADP_ORDER + 1)        /* noise-feedback history length */
#define SL ADP_SF_LEN
#define PI_F 3.14159265358979f
#define HDR_BYTES 6

#if ADP_ORDER != 12
#error "the unrolled filters are written for order 12"
#endif
#if SL * ADP_NSUB != N || N % 8 != 0
#error "frame = 3 subblocks, multiple of 8 samples"
#endif

/* ------------------------------------------------------------------ own math (no libm) */

static inline int ifloor(float x)
{
	const int n = (int)x;

	return (x < (float)n) ? n - 1 : n;
}

static inline float pow2i(int n)   /* 2^n, n in [-126, 127] */
{
	union { uint32_t u; float f; } v;

	n = n < -126 ? -126 : (n > 127 ? 127 : n);
	v.u = (uint32_t)(n + 127) << 23;
	return v.f;
}

/* 2^x: 2^n x sqrt(2) x 2^t, t = frac - 0.5 in [-0.5, 0.5), Taylor of e^(t ln2) to t^7 (rel. error < 1e-8) */
static float adp_exp2(float x)
{
	const int n = ifloor(x);
	const float t = (x - (float)n) - 0.5f;
	const float y = t * 0.693147180559945f;
	const float p = 1.0f + y * (1.0f + y * (0.5f + y * (0.166666666666667f + y * (0.0416666666666667f +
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
static inline float adp_cos(float x)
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

static inline uint32_t fbits(float f)
{
	union { float f; uint32_t u; } v = { .f = f };

	return v.u;
}

/* clamp to [-2, 2] (inputs are never NaN) */
static inline float clamp2(float v)
{
#if defined(__ARM_ARCH_8M_MAIN__) && defined(__ARM_FP) && !defined(ADP_NO_ASM)
	float r;

	__asm__("vmaxnm.f32 %0, %1, %2" : "=t"(r) : "t"(v), "t"(-2.0f));
	__asm__("vminnm.f32 %0, %1, %2" : "=t"(r) : "t"(r), "t"(2.0f));
	return r;
#else
	return v > 2.0f ? 2.0f : (v < -2.0f ? -2.0f : v);
#endif
}

/* 12-tap prediction a[0] y[-1] + ... + a[11] y[-12] as 4 interleaved partial sums (fixed order) */
#define PRED12(A, Y) \
	((((((A)[0] * (Y)[-1] + (A)[4] * (Y)[-5]) + (A)[8] * (Y)[-9]) + \
	   (((A)[1] * (Y)[-2] + (A)[5] * (Y)[-6]) + (A)[9] * (Y)[-10])) + \
	  ((((A)[2] * (Y)[-3] + (A)[6] * (Y)[-7]) + (A)[10] * (Y)[-11]) + \
	   (((A)[3] * (Y)[-4] + (A)[7] * (Y)[-8]) + (A)[11] * (Y)[-12]))))

/* int64 -> float, the same on every IEEE platform */
static inline float i64f(int64_t v)
{
	return (float)(int32_t)(v >> 32) * 4294967296.0f + (float)(uint32_t)v;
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

/* Chebyshev series c[0..6] in x = cos(w), Clenshaw; 1, 2 or 3 points at once (independent chains) */
#define CHEB_STEP(b0, b1, b2, x2, cm) do { b0 = ((x2) * b1 - b2) + (cm); b2 = b1; b1 = b0; } while (0)

static inline float cheb1(const float *c, float x)
{
	const float x2 = 2.0f * x;
	float b0, b1 = 0.0f, b2 = 0.0f;

	for (int m = P / 2; m >= 1; m--) {
		CHEB_STEP(b0, b1, b2, x2, c[m]);
	}
	return (x * b1 - b2) + c[0];
}

static inline void cheb2(const float *c, float xa, float xb, float *fa, float *fb)
{
	const float xa2 = 2.0f * xa, xb2 = 2.0f * xb;
	float a0, a1 = 0.0f, a2 = 0.0f, b0, b1 = 0.0f, b2 = 0.0f;

	for (int m = P / 2; m >= 1; m--) {
		CHEB_STEP(a0, a1, a2, xa2, c[m]);
		CHEB_STEP(b0, b1, b2, xb2, c[m]);
	}
	*fa = (xa * a1 - a2) + c[0];
	*fb = (xb * b1 - b2) + c[0];
}

static inline void cheb3(const float *c, const float *x, float *f)
{
	const float x0 = 2.0f * x[0], x1 = 2.0f * x[1], x2 = 2.0f * x[2];
	float a0, a1 = 0.0f, a2 = 0.0f, b0, b1 = 0.0f, b2 = 0.0f, d0, d1 = 0.0f, d2 = 0.0f;

	_Pragma("GCC unroll 6") for (int m = P / 2; m >= 1; m--) {
		CHEB_STEP(a0, a1, a2, x0, c[m]);
		CHEB_STEP(b0, b1, b2, x1, c[m]);
		CHEB_STEP(d0, d1, d2, x2, c[m]);
	}
	f[0] = (x[0] * a1 - a2) + c[0];
	f[1] = (x[1] * b1 - b2) + c[0];
	f[2] = (x[2] * d1 - d2) + c[0];
}

static inline int sgn_differs(float a, float b)
{
	return (int)((fbits(a) ^ fbits(b)) >> 31);
}

/* root of c in (lo, hi) (w, rad) with a sign change flo / fhi: two passes of 3 interior points
 * (= 4 bisection steps), then linear interpolation
 */
static float lsf_refine(const float *c, float lo, float hi, float flo, float fhi)
{
	for (int pass = 0; pass < 2; pass++) {
		const float q = 0.25f * (hi - lo);
		const float w[3] = { lo + q, lo + 2.0f * q, lo + 3.0f * q };
		const float x[3] = { adp_cos(w[0]), adp_cos(w[1]), adp_cos(w[2]) };
		float f[3];

		cheb3(c, x, f);
		if (sgn_differs(flo, f[0])) {
			hi = w[0];
			fhi = f[0];
		} else if (sgn_differs(f[0], f[1])) {
			lo = w[0];
			flo = f[0];
			hi = w[1];
			fhi = f[1];
		} else if (sgn_differs(f[1], f[2])) {
			lo = w[1];
			flo = f[1];
			hi = w[2];
			fhi = f[2];
		} else {
			lo = w[2];
			flo = f[2];
		}
	}
	return lo + (hi - lo) * (flo / (flo - fhi));
}

/* A -> LSF (rad, ascending). P'(z) = P(z) / (1 + z^-1), Q'(z) = Q(z) / (1 - z^-1) are symmetric of
 * order P; their roots on (0, pi) interlace (P', Q', P', ...) and are the LSFs. One pass over a coarse
 * grid (every 2nd point of adp_tab.grid_cos, two points per evaluation) of the polynomial whose root
 * comes next. 0 ok, -1 root count wrong.
 */
static void lsf_polys(const float *a, float cc[2][P / 2 + 1])
{
	float A[P + 2], pp[P + 1], qq[P + 1];

	A[0] = 1.0f;
	for (int k = 1; k <= P; k++) {
		A[k] = -a[k - 1];
	}
	A[P + 1] = 0.0f;
	pp[0] = 1.0f;
	qq[0] = 1.0f;
	for (int k = 1; k <= P; k++) {   /* P_k = A_k + A_{P+1-k}, Q_k = A_k - A_{P+1-k}; deflate */
		pp[k] = (A[k] + A[P + 1 - k]) - pp[k - 1];
		qq[k] = (A[k] - A[P + 1 - k]) + qq[k - 1];
	}
	cc[0][0] = pp[P / 2];
	cc[1][0] = qq[P / 2];
	for (int m = 1; m <= P / 2; m++) {
		cc[0][m] = 2.0f * pp[P / 2 - m];
		cc[1][m] = 2.0f * qq[P / 2 - m];
	}
}

static int a2lsf(const float *a, float *lsf)
{
	float cc[2][P / 2 + 1];
	const float H = PI_F / (float)ADP_GRID;
	int n = 0;

	lsf_polys(a, cc);
	int i0 = 0;                                  /* grid index of the interval start */
	float w0 = 0.0f;                             /* interval start (w): grid point or the last root */
	float f0 = cheb1(cc[0], adp_tab.grid_cos[0]);

	while (i0 < ADP_GRID && n < P) {
		const float *c = cc[n & 1];
		const int i1 = i0 + 2, i2 = i0 + 4 <= ADP_GRID ? i0 + 4 : i1;
		float f1, f2;

		cheb2(c, adp_tab.grid_cos[i1], adp_tab.grid_cos[i2], &f1, &f2);
		int ie;
		float fe, fs;

		if (sgn_differs(f0, f1)) {
			ie = i1;
			fe = f1;
			fs = f0;
		} else if (i2 != i1 && sgn_differs(f1, f2)) {
			w0 = H * (float)i1;
			fs = f1;
			ie = i2;
			fe = f2;
		} else {
			i0 = i2;
			w0 = H * (float)i2;
			f0 = f2;
			continue;
		}
		/* root of c in (w0, ie); then the other polynomial may also have its root before ie */
		float r = lsf_refine(c, w0, H * (float)ie, fs, fe);

		lsf[n++] = r;
		while (n < P) {
			const float *c2 = cc[n & 1];
			const float xr = adp_cos(r);
			float fr, fg;

			cheb2(c2, xr, adp_tab.grid_cos[ie], &fr, &fg);
			if (!sgn_differs(fr, fg) || !(r < H * (float)ie)) {
				i0 = ie;
				w0 = H * (float)ie;
				f0 = fg;
				break;
			}
			r = lsf_refine(c2, r, H * (float)ie, fr, fg);
			lsf[n++] = r;
		}
		if (n >= P) {
			break;
		}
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

/* acos(x), x in [-1, 1]: R(t) = asin(sqrt t) / sqrt t on [0, 1/4] by a degree-5 polynomial (own fit,
 * max error 3.4e-7 rad in float); |x| >= 1/2: 2 sqrt(z) R(z), z = (1 - |x|) / 2; else pi/2 - x R(x^2)
 */
static inline float acos_r(float t)
{
	return 1.0f + t * (0.166667923f + t * (0.0749436766f + t * (0.0455576815f + t * (0.0238239840f +
		t * 0.0426902287f))));
}

static float adp_acos(float x)
{
	const float ax = x < 0.0f ? -x : x;

	if (ax >= 0.5f) {
		const float z = (1.0f - ax) * 0.5f, s = __builtin_sqrtf(z), r = 2.0f * s * acos_r(z);

		return x < 0.0f ? PI_F - r : r;
	}
	return 0.5f * PI_F - x * acos_r(x * x);
}

/* roots of c (series in x = cos w) in (lo[j], hi[j]) (sign change flo / fhi, one root each), 3 at once:
 * 4 bisection steps, 4 Illinois (regula falsi, the end kept twice has its value halved) steps, then linear
 * interpolation
 */
static void lsf_root3(const float *c, float *lo, float *hi, float *flo, float *fhi, float *r)
{
	int side[3] = { 0, 0, 0 };

	for (int it = 0; it < 8; it++) {
		float x[3], f[3];

		_Pragma("GCC unroll 3") for (int j = 0; j < 3; j++) {
			x[j] = it < 4 ? 0.5f * (lo[j] + hi[j]) : lo[j] + (hi[j] - lo[j]) * (flo[j] / (flo[j] - fhi[j]));
		}
		cheb3(c, x, f);
		_Pragma("GCC unroll 3") for (int j = 0; j < 3; j++) {   /* branch-free update */
			const int sd = sgn_differs(flo[j], f[j]);
			const float klo = sd && side[j] < 0 ? 0.5f : 1.0f, khi = !sd && side[j] > 0 ? 0.5f : 1.0f;

			hi[j] = sd ? x[j] : hi[j];
			lo[j] = sd ? lo[j] : x[j];
			fhi[j] = sd ? f[j] : fhi[j] * khi;
			flo[j] = sd ? flo[j] * klo : f[j];
			side[j] = it < 4 ? 0 : (sd ? -1 : 1);
		}
	}
	for (int j = 0; j < 3; j++) {
		r[j] = lo[j] + (hi[j] - lo[j]) * (flo[j] / (flo[j] - fhi[j]));
	}
}

/* A -> LSF seeded by the previous frame's roots xu = cos(LSF) (descending in (-1, 1)), search in x: root i
 * (of P' for even i, Q' for odd i) between xu[i-1] and xu[i+1], xu[-1] = 1, xu[P] = -1. The brackets of one
 * polynomial do not overlap and it has exactly P/2 roots in (-1, 1), so a sign change over each of its
 * brackets means exactly one root in each. Writes the LSF (rad) and the roots in x. 0 ok, -1 a bracket
 * without a sign change or LSF not ascending (then a2lsf).
 */
static int a2lsf_seed(const float *a, const float *xu, float *lsf, float *xr)
{
	float cc[2][P / 2 + 1], b[P + 2], fb[P + 2];

	lsf_polys(a, cc);
	b[0] = 1.0f;
	memcpy(&b[1], xu, sizeof(float) * P);
	b[P + 1] = -1.0f;
	for (int pz = 0; pz < 2; pz++) {   /* polynomial pz at b[pz], b[pz + 2], ..., b[pz + P]: 7 points */
		float f[3];

		for (int g = 0; g < 2; g++) {
			const float x[3] = { b[pz + 6 * g], b[pz + 6 * g + 2], b[pz + 6 * g + 4] };

			cheb3(cc[pz], x, f);
			for (int j = 0; j < 3; j++) {
				fb[pz + 6 * g + 2 * j] = f[j];
			}
		}
		fb[pz + P] = cheb1(cc[pz], b[pz + P]);
	}
	for (int i = 0; i < P; i++) {
		if (!sgn_differs(fb[i], fb[i + 2])) {
			return -1;
		}
	}
	for (int pz = 0; pz < 2; pz++) {
		for (int g = 0; g < 2; g++) {
			float lo[3], hi[3], flo[3], fhi[3], r[3];

			for (int j = 0; j < 3; j++) {
				const int i = pz + 6 * g + 2 * j;

				lo[j] = b[i];
				hi[j] = b[i + 2];
				flo[j] = fb[i];
				fhi[j] = fb[i + 2];
			}
			lsf_root3(cc[pz], lo, hi, flo, fhi, r);
			for (int j = 0; j < 3; j++) {
				xr[pz + 6 * g + 2 * j] = r[j];
				lsf[pz + 6 * g + 2 * j] = adp_acos(r[j]);
			}
		}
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
 * poles of the 12th-order filter. Exact integer arithmetic, identical on every platform.
 */
#define QC 48

static inline int64_t mulq30(int64_t c, int32_t b)
{   /* floor(c x b / 2^30), c Q48 (|c| < 2^61), b Q30: c = hi 2^31 + lo, 0 <= lo < 2^31, both parts signed
	 * 32 x 32 -> 64 products (exact, the same value as the full product shifted) */
	const int32_t hi = (int32_t)(c >> 31);
	const int32_t lo = (int32_t)(c & 0x7FFFFFFF);
	const int64_t ph = (int64_t)hi * b;
	const int64_t pl = (int64_t)lo * b;

	return ph * 2 + (pl >> 30);
}

static inline int32_t q30(float v)
{   /* |v| < 2 (|cos| < 1 for LSF in [gap, pi - gap]) */
	const float s = v * 1073741824.0f;

	return (int32_t)(s < 0.0f ? s - 0.5f : s + 0.5f);
}

/* product of the 6 factors (1 + b z^-1 + z^-2), b = -2 cos(lsf[2j]): a palindromic polynomial of
 * degree 12; only c[0..6] are kept (c[k] = c[12 - k]). In-place, top index down.
 */
static void lsf_poly(const int32_t *b, int64_t c[P / 2 + 1])
{
	c[0] = (int64_t)1 << QC;
	c[1] = (int64_t)b[0] * ((int64_t)1 << (QC - 30));   /* not <<: b[0] < 0 */
	c[2] = c[0];
	for (int j = 1; j < P / 2; j++) {
		const int K = j + 1;   /* new middle index (new degree 2K) */

		/* c'[K] = c[K] + b c[K-1] + c[K-2], with c[K] = c[K-2] (old degree 2K - 2) */
		c[K] = 2 * c[K - 2] + mulq30(c[K - 1], b[j]);
		for (int k = K - 1; k >= 2; k--) {
			c[k] += mulq30(c[k - 1], b[j]) + c[k - 2];
		}
		c[1] += mulq30(c[0], b[j]);
	}
}

static void lsf2a(const float *lsf, float *a)
{
	int32_t bp[P / 2], bq[P / 2];
	int64_t pc[P / 2 + 1], qc[P / 2 + 1];

	for (int j = 0; j < P / 2; j++) {
		bp[j] = q30(-2.0f * adp_cos(lsf[2 * j]));
		bq[j] = q30(-2.0f * adp_cos(lsf[2 * j + 1]));
	}
	lsf_poly(bp, pc);
	lsf_poly(bq, qc);
	/* P2 = P' (1 + z^-1), Q2 = Q' (1 - z^-1); a_k = -(P2_k + Q2_k) / 2, from Q48 */
	for (int k = 1; k <= P; k++) {
		const int k1 = k <= P / 2 ? k : P - k, k0 = k - 1 <= P / 2 ? k - 1 : P - k + 1;

		a[k - 1] = -i64f((pc[k1] + pc[k0]) + (qc[k1] - qc[k0])) * (1.0f / 562949953421312.0f);   /* 2^49 */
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

static void hdr_write(uint8_t *b, const int *sfi, const int *li)
{
	uint64_t v = ADP_FLAG_BITS ? 1U : 0U;   /* frame 120: flag = 1 */
	int pos = ADP_FLAG_BITS;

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
	const uint32_t lo = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	const uint32_t hi = (uint32_t)b[4] | (uint32_t)b[5] << 8;
	const int s0 = ADP_FLAG_BITS;             /* scale factors start here; LSF at s0 + 15 */

	sfi[0] = (int)((lo >> s0) & 31U);
	sfi[1] = (int)((lo >> (s0 + 5)) & 31U);
	sfi[2] = (int)((lo >> (s0 + 10)) & 31U);
	uint64_t l = (((uint64_t)hi << 32) | lo) >> (s0 + 15);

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

/* the new frame's LSF (ordered): A of the last subblock = A(lsf_new); the earlier subblocks interpolate A
 * from the previous frame's last subblock (alast) to it (one LSF -> A per frame)
 */
static void lsf_apply(struct adp_syn *s, const float *lsf_new)
{
	float *const an = s->a[ADP_NSUB - 1];

	lsf2a(lsf_new, an);
	for (int j = 0; j < ADP_NSUB - 1; j++) {
		const float w = (float)(j + 1) / (float)ADP_NSUB;

		for (int i = 0; i < P; i++) {
			s->a[j][i] = (1.0f - w) * s->alast[i] + w * an[i];
		}
	}
	memcpy(s->alast, an, sizeof(s->alast));
	memcpy(s->lsf_prev, lsf_new, sizeof(s->lsf_prev));
}

static void lsf_dequant(const int *idx, float *lsf)
{
	for (int i = 0; i < P; i++) {
		lsf[i] = adp_tab.lsf_mean[i] + adp_tab.lsf_tab[i][idx[i]];
	}
	lsf_order(lsf);
}

/* 5-bit index of u: magnitude by 4 integer compares on the float bits (non-negative floats order
 * like their bit patterns), sign bit 4 (u = -0 counts as positive)
 */
static inline int quant(float u)
{
	const uint32_t ub = fbits(u), au = ub & 0x7FFFFFFFu;
	const float *t = adp_tab.thr;
	int m = au >= fbits(t[7]) ? 8 : 0;

	m += au >= fbits(t[m + 3]) ? 4 : 0;
	m += au >= fbits(t[m + 1]) ? 2 : 0;
	m += au >= fbits(t[m]) ? 1 : 0;
	return (int)((ub >> 31) & (au != 0U)) << 4 | m;
}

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

/* concealment: n samples y[0..n-1] = clamp(prediction with a); y[-P..-1] valid */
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

/* per-frame working buffers: history (P or NQ samples) followed by the frame's samples */
struct encbuf {
	float nb[P], nk[NQ];     /* feedback coefficients, nb[k-1] / nk[k-1] for lag k (first: short offsets) */
	float px[N];             /* open-loop prediction of the input, sum a_k x[n-k] (subblock's A) */
	float q[NQ + N];         /* noise-feedback state eps - fb */
	float e[NQ + N];         /* noise-feedback state eps */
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

/* one sample of the residual loop, given the prediction sum ae = sum a_k e[n-k] and the noise-feedback sums
 * fq = sum nb q[n-k], fe = sum nk e[n-k]; returns the index, writes eps and the q state
 */
static inline int enc_one(float x, float px, float ae, float fq, float fe, float env, float inv, float *err,
			  float *eps, float *qn)
{
	const float pr = px - ae;
	const float fb = fq - fe;
	const float d = (x - pr) - fb;
	const int id = quant(d * inv);
	const float dq = adp_tab.lev_signed[id] * env;
	const float v = clamp2(pr + dq);

	*err += (d - dq) * (d - dq);
	*eps = x - v;
	*qn = *eps - fb;
	return id;
}

/* code subblock b with scale index qq; reads the buffers before the block, writes the block's part;
 * returns sum (d - dq)^2. The prediction from the reconstruction y = x - e is px - sum a_k e[n-k]
 * (px: the open-loop prediction from the input), so the e history serves both the prediction and the
 * noise feedback and no reconstruction history is kept. Two samples per step: each coefficient and history
 * value is loaded once for both; the second sample's lag-1 terms are added when the first one is done.
 */
#if ADP_SF_LEN % 2 != 0
#error "enc_sub: two samples per step"
#endif
static float enc_sub(struct encbuf *w, const float *a, const float *x, int b, int qq, uint8_t *idx)
{
	const float g = adp_exp2(sf_log2(qq)), gi = adp_exp2(-sf_log2(qq));
	const float *nb = w->nb, *nk = w->nk;
	float err = 0.0f;
	int ej = 0;

	float *q = &w->q[NQ + b * SL], *e = &w->e[NQ + b * SL];
	const float *xs = &x[b * SL], *ps = &w->px[b * SL];
	uint8_t *ix = idx != NULL ? &idx[b * SL] : NULL;

	for (int i = 0; i < SL; i += 2, q += 2, e += 2, xs += 2, ps += 2) {
		float ae0 = 0.0f, ae1 = 0.0f, fe0 = 0.0f, fe1 = 0.0f, fq0 = 0.0f, fq1 = 0.0f;

		_Pragma("GCC unroll 13") for (int j = 1; j <= NQ; j++) {
			const float ev = e[-j];

			if (j <= P) {
				ae0 += a[j - 1] * ev;
				fe1 += nk[j] * ev;
			}
			if (j < P) {
				ae1 += a[j] * ev;
			}
			fe0 += nk[j - 1] * ev;
		}
		_Pragma("GCC unroll 12") for (int j = 1; j <= P; j++) {
			const float qv = q[-j];

			fq0 += nb[j - 1] * qv;
			if (j < P) {
				fq1 += nb[j] * qv;
			}
		}
		float env = g * adp_tab.env_tab[ej + ADP_ENV_J];
		float inv = gi * adp_tab.inv_tab[ej + ADP_ENV_J];
		const int id0 = enc_one(xs[0], ps[0], ae0, fq0, fe0, env, inv, &err, &e[0], &q[0]);

		ej = fine_step(ej, id0 & 15);
		ae1 += a[0] * e[0];
		fe1 += nk[0] * e[0];
		fq1 += nb[0] * q[0];
		env = g * adp_tab.env_tab[ej + ADP_ENV_J];
		inv = gi * adp_tab.inv_tab[ej + ADP_ENV_J];
		const int id1 = enc_one(xs[1], ps[1], ae1, fq1, fe1, env, inv, &err, &e[1], &q[1]);

		ej = fine_step(ej, id1 & 15);
		if (ix != NULL) {
			ix[i] = (uint8_t)id0;
			ix[i + 1] = (uint8_t)id1;
		}
	}
	return err;
}

/* autocorrelation R[0..P] of the windowed frame pair (P = 12); each lag summed in ascending i (the same
 * order as one lag at a time), accumulated over sample ranges as the samples are pushed. wx has AC_PAD
 * zeros in front, so every lag of a block can start at the block's first lag (the extra products are +-0
 * and leave the sums unchanged). Blocks of 8 and 5 lags, 4 samples per step: the lags are independent
 * chains, each window sample is loaded once per step.
 */
#define AC_PAD ADP_AC_PAD
#if ADP_ORDER != 12 || ADP_FRAME_NS % 4 != 0 || AC_PAD < 8
#error "autocorr: written for order 12, a frame length divisible by 4 and 8 padding zeros"
#endif
#define AC_BLOCK(NAME, L)                                                         \
	static void NAME(const float *wx, int k, int i0, int i1, float *c)        \
	{                                                                         \
		float acc[L];                                                     \
                                                                                  \
		_Pragma("GCC unroll 8") for (int j = 0; j < L; j++)               \
			acc[j] = c[j];                                            \
		for (int i = i0 < k ? k : i0; i < i1; i += 4) {                   \
			const float *u = &wx[i - k];                              \
			float v[4], w[L + 3];                                     \
                                                                                  \
			_Pragma("GCC unroll 4") for (int s = 0; s < 4; s++)       \
				v[s] = wx[i + s];                                 \
			_Pragma("GCC unroll 16") for (int t = 0; t < L + 3; t++)  \
				w[t] = u[t - (L - 1)];                            \
			_Pragma("GCC unroll 4") for (int s = 0; s < 4; s++)       \
				_Pragma("GCC unroll 8") for (int j = 0; j < L; j++) \
					acc[j] += v[s] * w[L - 1 + s - j];        \
		}                                                                 \
		_Pragma("GCC unroll 8") for (int j = 0; j < L; j++)               \
			c[j] = acc[j];                                            \
	}
AC_BLOCK(ac_block8, 8)
AC_BLOCK(ac_block5, 5)

/* autocorrelation over i in [i0, i1), i1 - i0 divisible by 4, i0 >= 8 or the frame's first range.
 * Each block starts at max(i0, k) itself (lag k needs no samples below i = k): i0 is passed unchanged.
 * Do not pass an expression of i0 here: gcc 15.2 -O2/-O3 IPA-CP derived i0 == 8 for all calls of
 * the ac_block5 clone from the argument "i0 < 8 ? 8 : i0" and miscompiled the second range (0.7.3).
 */
static void ac_range(const float *wx, int i0, int i1, float *acc)
{
	ac_block8(wx, 0, i0, i1, acc);
	ac_block5(wx, 8, i0, i1, acc + 8);
}

/* the same, one sample at a time (the last < 4 samples of a frame) */
static void ac_tail(const float *wx, int i0, int i1, float *acc)
{
	for (int i = i0; i < i1; i++) {
		for (int k = 0; k <= P; k++) {
			acc[k] += wx[i] * wx[i - k];
		}
	}
}

static int enc_push(adp_enc_t *h, const int16_t *pcm, const float *xf, int n)
{
	float *const wx = h->wxb + AC_PAD;
	int m;

	if (n <= 0) {
		return 0;
	}
	if (h->n_in == 0) {   /* first push of a frame: the previous frame's half of the window */
		memset(h->wxb, 0, sizeof(float) * AC_PAD);
		for (int i = 0; i < N; i++) {
			wx[i] = h->xin[i] * adp_tab.win[i];
		}
		memset(h->acc, 0, sizeof(h->acc));
		ac_range(wx, 0, N, h->acc);
		h->n_ac = N;
	}
	n = n > N - h->n_in ? N - h->n_in : n;
	for (int t = 0; t < n; t++) {
		const int i = N + h->n_in + t;

		h->xin[i] = pcm != NULL ? (float)pcm[t] * (1.0f / 32768.0f) : xf[t];
		wx[i] = h->xin[i] * adp_tab.win[i];
	}
	h->n_in = (uint16_t)(h->n_in + n);
	m = (N + h->n_in - h->n_ac) & ~3;
	if (m > 0) {
		ac_range(wx, h->n_ac, h->n_ac + m, h->acc);
		h->n_ac = (uint16_t)(h->n_ac + m);
	}
	return n;
}

int adp_enc_push(adp_enc_t *h, const int16_t *pcm, int n)
{
	return enc_push(h, pcm, NULL, n);
}

int adp_enc_push_f32(adp_enc_t *h, const float *x, int n)
{
	return enc_push(h, NULL, x, n);
}

int adp_enc_finish(adp_enc_t *h, uint8_t out[ADP_PKT_BYTES])
{
	struct encbuf w;
	float *const wx = h->wxb + AC_PAD;
	const float *const x = h->xin + N;
	float R[P + 1] = { 0.0f }, a[P], lsf[P], lq[P], xr[P];
	int li[P], sfi[ADP_NSUB];
	uint8_t idx[N];

	if (h->n_in != N) {
		return -1;
	}
	ADP_PROF_MARK(0);
	ac_tail(wx, h->n_ac, 2 * N, h->acc);
	for (int k = 0; k <= P; k++) {
		R[k] = h->acc[k] * adp_tab.lagwin[k];
	}
	int ok = R[0] > 0.0f;

	R[0] *= adp_tab.wnc;
	ADP_PROF_MARK(1);   /* window + autocorrelation done */
	ok = ok && R[0] > 1e-14f && levinson(R, a) == 0;
	if (ok) {
		for (int k = 0; k < P; k++) {
			a[k] *= adp_tab.gamma_pow[k];
		}
	}
	ADP_PROF_MARK(2);   /* Levinson done */
	if (ok && h->lsfx_ok && a2lsf_seed(a, h->lsfx, lsf, xr) == 0) {
		memcpy(h->lsfx, xr, sizeof(h->lsfx));
	} else if (ok && a2lsf(a, lsf) == 0) {
		h->lsfx_ok = 1;
		for (int i = 0; i < P; i++) {
			h->lsfx[i] = adp_cos(lsf[i]);
		}
	} else {
		ok = 0;
		h->lsfx_ok = 0;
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
	memcpy(w.q, h->qh, sizeof(h->qh));
	memcpy(w.e, h->eh, sizeof(h->eh));
	for (int b = 0; b < ADP_NSUB; b++) {
		const float *xb = h->xin + N + b * SL;   /* xb[-1 ..] = earlier input */
		const float *ab = h->s.a[b];
		float acc = 0.0f;   /* open loop: residual energy of the input through A */

		for (int i = 0; i < SL; i++) {
			const float px = PRED12(ab, &xb[i]);
			const float r = xb[i] - px;

			w.px[b * SL + i] = px;
			acc += r * r;
		}
		const float el = 0.5f * adp_log2(acc / (float)SL + 1e-20f) + adp_tab.sf_bias;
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
	memcpy(h->qh, w.q + N, sizeof(h->qh));
	memcpy(h->eh, w.e + N, sizeof(h->eh));
	hdr_write(out, sfi, li);
	res_write(out + HDR_BYTES, idx);
	h->n_pkt++;
	memmove(h->xin, h->xin + N, sizeof(float) * N);
	h->n_in = 0;
	ADP_PROF_MARK(11);
	return 0;
}

void adp_encode_f32(adp_enc_t *h, const float x[ADP_FRAME_NS], uint8_t out[ADP_PKT_BYTES])
{
	h->n_in = 0;   /* a whole frame: drop a partly pushed one */
	(void)enc_push(h, NULL, x, N);
	(void)adp_enc_finish(h, out);
}

void adp_encode(adp_enc_t *h, const int16_t pcm[ADP_FRAME_NS], uint8_t out[ADP_PKT_BYTES])
{
	h->n_in = 0;   /* a whole frame: drop a partly pushed one */
	(void)enc_push(h, pcm, NULL, N);
	(void)adp_enc_finish(h, out);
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

/* n concealment samples from s (history updated) into out */
static void conceal_into(struct adp_syn *s, float *out, int n)
{
	float y[P + N];

	memcpy(y, s->y, sizeof(s->y));
	conceal_run(s->alast, y + P, n);
	memcpy(s->y, y + n, sizeof(s->y));
	memcpy(out, y + P, sizeof(float) * (size_t)n);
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
	hdr_read(in, sfi, li);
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
		const float *lv = adp_tab.lev_signed;
		float al[P];
		int ej = 0;

		memcpy(al, h->s.a[b], sizeof(al));
		for (int i = 0; i < SL; i++) {
			const int n0 = b * SL + i;
			float *yp = &y[P + n0];
			const int id = idx[n0];
			const float dq = lv[id] * (g * adp_tab.env_tab[ej + ADP_ENV_J]);

			yp[0] = clamp2(PRED12(al, yp) + dq);
			ej = fine_step(ej, id & 15);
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
		const int v = (int)(s < 0.0f ? s - 0.5f : s + 0.5f);

		pcm[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
	}
}

/* ------------------------------------------------------------------ versions */

static int put_u32(char *buf, int n, uint32_t v)
{
	char t[10];
	int k = 0;

	do {
		t[k++] = (char)('0' + v % 10U);
		v /= 10U;
	} while (v != 0U);
	while (k > 0) {
		buf[n++] = t[--k];
	}
	return n;
}

const char *adp_version(void)
{
	static char buf[64];

	if (buf[0] == '\0') {
		const char *a = LIB_VERSION " frame ", *b = " tables ";
		int n = 0;

		while (*a != '\0') {
			buf[n++] = *a++;
		}
		n = put_u32(buf, n, ADP_FRAME_NS);
		while (*b != '\0') {
			buf[n++] = *b++;
		}
		n = put_u32(buf, n, adp_tab.version);
		buf[n] = '\0';
	}
	return buf;
}

uint32_t adp_tables_version(void)
{
	return adp_tab.version;
}
