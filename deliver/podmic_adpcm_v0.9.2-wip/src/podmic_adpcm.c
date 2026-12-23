/*
 * PodMic Air ADPCM: forward-adaptive ADPCM, single-precision float (podmic_adpcm.h).
 * RODE's own design (adpcm_plus step 1, float port of the double reference model codec_ref/fwd_core.c).
 *
 * Packet (bits LSB first within each field and each byte):
 *   header, 48 bits = bytes 0..5:
 *     [frame 120 only: 1 bit flag, always 1 = every packet's LSF coded on its own]
 *     3 x 5 bit  scale factors, one per subblock: log2 envelope = sf_min_log2 + index x sf_step
 *     LSF        12 indices (bits per coefficient in adp_tab.lsf_bits; 32 bits at 120, 33 at 144)
 *   residual = bytes 6..:
 *     frame 144 (0.9): pairs of samples, 9 bits per pair, code = i0 x 22 + i1 (< 506); sample 2k: 23-level
 *       quantizer (zero level + 11 magnitudes each sign), sample 2k + 1: 22-level quantizer (11 magnitudes each
 *       sign, no zero level); i0 / i1 = level index in ascending value order; 8 codes per 9 bytes (4.5 bit / sample)
 *     frame 120: 5 bits per sample: bit 4 sign, bits 0..3 magnitude (16 levels, no zero level); 8 samples per
 *       5 bytes
 *
 * Encoder per frame:
 *   - LPC 12 from a window over the previous + current frame: autocorrelation, lag window, white-noise
 *     correction, Levinson, bandwidth expansion;
 *   - LSF, quantized per frame without prediction, interpolated over 3 subblocks;
 *   - scale factor per subblock, open loop (optionally refined, ADP_SF_SEARCH);
 *   - residual (144: pair quantizers, 4.5 bit; 120: 5 bit with an in-block envelope step) with noise feedback
 *     W = A(z/g1) / A(z/g2) x (1 - tilt z^-1); frame 144 also adaptive tonal noise shaping (encoder only).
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
#ifndef ADP_PROF_LSF_GRID   /* A -> LSF fell back to the grid search (benches) */
#define ADP_PROF_LSF_GRID() ((void)0)
#endif
#ifndef ADP_PROF_LSF_REPAIR /* seeded A -> LSF needed the bracket repair, levels 2-3 (benches) */
#define ADP_PROF_LSF_REPAIR() ((void)0)
#endif
#if defined(__GNUC__) || defined(__clang__)
#define ADP_NOINLINE __attribute__((noinline))
#define ADP_INLINE inline __attribute__((always_inline))   /* hot path: keep arrays in registers */
#else
#define ADP_NOINLINE
#define ADP_INLINE inline
#endif
#ifndef ADP_PROF_MARK
#define ADP_PROF_MARK(k) ((void)0)
#endif

#define LIB_VERSION "podmic_adpcm 0.9.2-wip1"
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
	float err = R[0];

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
		for (int j = 1, u = i - 1; j <= u; j++, u--) {   /* a[j-1] and a[u-1] (u = i - j) from the old values */
			const float aj = a[j - 1], au = a[u - 1];

			a[j - 1] = aj - k * au;
			a[u - 1] = au - k * aj;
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

/* A -> LSF (rad, ascending). P'(z) = P(z) / (1 + z^-1), Q'(z) = Q(z) / (1 - z^-1) are symmetric of
 * order P; their roots on (0, pi) interlace (P', Q', P', ...) and are the LSFs. As series in x = cos w
 * (Chebyshev, degree P/2): cc[0] P', cc[1] Q'.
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

/* acos(x), x in [-1, 1]: R(t) = asin(sqrt t) / sqrt t on [0, 1/4] by a degree-5 polynomial (own fit,
 * max error 3.4e-7 rad in float); |x| >= 1/2: 2 sqrt(z) R(z), z = (1 - |x|) / 2; else pi/2 - x R(x^2)
 */
static inline float acos_r(float t)
{
	return 1.0f + t * (0.166667923f + t * (0.0749436766f + t * (0.0455576815f + t * (0.0238239840f +
		t * 0.0426902287f))));
}

static ADP_INLINE float adp_acos_i(float x)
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
static ADP_INLINE void lsf_root3_i(const float *c, float *lo, float *hi, float *flo, float *fhi, float *r)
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

/* out-of-line copies for the rare paths (repair levels, grid search); the level-1 path inlines the _i forms */
static ADP_NOINLINE float adp_acos(float x)
{
	return adp_acos_i(x);
}

static ADP_NOINLINE void lsf_root3(const float *c, float *lo, float *hi, float *flo, float *fhi, float *r)
{
	lsf_root3_i(c, lo, hi, flo, fhi, r);
}

/* roots of both polynomials from a partition x[0..np-1] of [-1, 1] (descending, x[0] = 1, x[np-1] = -1),
 * fv[pz][k] = polynomial pz at x[k]. A polynomial of degree P/2 in x that changes sign over exactly P/2
 * intervals has exactly one root in each of them. 0 ok, -1 sign change count wrong or LSF not ascending.
 */
#define LSF_NPT_MAX (2 * (P + 2) - 1)


static int lsf_from_pts(const float cc[2][P / 2 + 1], const float *x, const float fv[2][LSF_NPT_MAX], int np,
			float *lsf, float *xr)
{
	float lo[2][P / 2], hi[2][P / 2], flo[2][P / 2], fhi[2][P / 2], r[P / 2];

	/* both polynomials' brackets (and counts) first: no root search for a level that fails the count */
	for (int pz = 0; pz < 2; pz++) {
		int n = 0;

		for (int k = 0; k + 1 < np; k++) {
			if (sgn_differs(fv[pz][k], fv[pz][k + 1])) {
				if (n == P / 2) {
					return -1;
				}
				lo[pz][n] = x[k];
				hi[pz][n] = x[k + 1];
				flo[pz][n] = fv[pz][k];
				fhi[pz][n] = fv[pz][k + 1];
				n++;
			}
		}
		if (n != P / 2) {
			return -1;
		}
	}
	for (int pz = 0; pz < 2; pz++) {
		for (int g = 0; g < P / 2; g += 3) {
			lsf_root3(cc[pz], lo[pz] + g, hi[pz] + g, flo[pz] + g, fhi[pz] + g, r + g);
		}
		for (int j = 0; j < P / 2; j++) {
			xr[pz + 2 * j] = r[j];
			lsf[pz + 2 * j] = adp_acos(r[j]);
		}
	}
	for (int i = 1; i < P; i++) {
		if (!(lsf[i] > lsf[i - 1])) {
			return -1;
		}
	}
	return 0;
}

/* polynomial c at the n points x[0], x[s], x[2s], ... -> f[0], f[s], ... (groups of 3) */
static void cheb_pts(const float *c, const float *x, float *f, int n, int s)
{
	int k = 0;

	for (; k + 3 <= n; k += 3) {
		const float xx[3] = { x[k * s], x[(k + 1) * s], x[(k + 2) * s] };
		float ff[3];

		cheb3(c, xx, ff);
		f[k * s] = ff[0];
		f[(k + 1) * s] = ff[1];
		f[(k + 2) * s] = ff[2];
	}
	for (; k < n; k++) {
		f[k * s] = cheb1(c, x[k * s]);
	}
}

/* A -> LSF seeded by the previous frame's roots xu = cos(LSF) (descending in (-1, 1)), search in x.
 * Level 1: root i (of P' for even i, Q' for odd i) between xu[i-1] and xu[i+1], xu[-1] = 1, xu[P] = -1 (7
 * points per polynomial). The brackets of one polynomial do not overlap and it has exactly P/2 roots in
 * (-1, 1), so a sign change over each of its brackets means exactly one root in each.
 * Level 2 (a root moved past a neighbouring seed): both polynomials on all P + 2 points. Level 3: also the
 * midpoints (2 P + 3 points). Writes the LSF (rad) and the roots in x. 0 ok, -1 no level found all roots
 * (then a2lsf_grid).
 */
/* levels 2-3 of a2lsf_seed (rare: kept out of line so the level-1 path stays as compact as before) */
static ADP_NOINLINE int a2lsf_repair(const float cc[2][P / 2 + 1], const float *b, const float *fb,
						   float *lsf, float *xr)
{
	float fv[2][LSF_NPT_MAX], x2[LSF_NPT_MAX], f2[2][LSF_NPT_MAX];

	ADP_PROF_LSF_REPAIR();
	/* level 2: both polynomials on all P + 2 points */
	for (int i = 0; i < P + 2; i++) {
		fv[i & 1][i] = fb[i];
	}
	for (int pz = 0; pz < 2; pz++) {
		cheb_pts(cc[pz], b + (pz ^ 1), fv[pz] + (pz ^ 1), P / 2 + 1, 2);
	}
	if (lsf_from_pts(cc, b, fv, P + 2, lsf, xr) == 0) {
		return 0;
	}
	/* level 3: and the midpoints */
	for (int k = 0; k < P + 2; k++) {
		x2[2 * k] = b[k];
		f2[0][2 * k] = fv[0][k];
		f2[1][2 * k] = fv[1][k];
	}
	for (int k = 0; k < P + 1; k++) {
		x2[2 * k + 1] = 0.5f * (b[k] + b[k + 1]);
	}
	for (int pz = 0; pz < 2; pz++) {
		cheb_pts(cc[pz], x2 + 1, f2[pz] + 1, P + 1, 2);
	}
	return lsf_from_pts(cc, x2, f2, LSF_NPT_MAX, lsf, xr);
}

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
			return a2lsf_repair(cc, b, fb, lsf, xr);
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
			lsf_root3_i(cc[pz], lo, hi, flo, fhi, r);
			for (int j = 0; j < 3; j++) {
				xr[pz + 6 * g + 2 * j] = r[j];
				lsf[pz + 6 * g + 2 * j] = adp_acos_i(r[j]);
			}
		}
	}
	for (int i = 1; i < P; i++) {
		if (!(lsf[i] > lsf[i - 1])) {
			return a2lsf_repair(cc, b, fb, lsf, xr);
		}
	}
	return 0;
}

/* A -> LSF without a usable seed: the sign changes of both polynomials on every 2nd point of adp_tab.grid_cos
 * (ADP_GRID / 2 + 1 points) as brackets, lsf_root3. 0 ok, -1 a polynomial with a root count other than P/2 in the
 * brackets (two roots closer than the grid step) or LSF not ascending.
 * grid_scan: that scan for one polynomial (3 points per evaluation), the number of brackets or -1.
 * grid_coarse: the same brackets with fewer evaluations. The polynomial on every 8th grid point first; if that
 * gives exactly P/2 sign changes, each of those coarse intervals holds exactly one root and no other interval
 * holds any (degree P/2 in x), so the scan's brackets are the fine sub-intervals with the sign change inside
 * them: 3 more points each. The points are evaluated exactly as in the scan (cheb1 = one cheb3 lane), so the
 * brackets and the roots are bit-identical. -2 (coarse count not P/2, or not exactly one fine change): use
 * grid_scan.
 */
#define GRID_CSTEP 8
#define GRID_NC (ADP_GRID / GRID_CSTEP + 1)

static int grid_coarse(const float *c, float *lo, float *hi, float *flo, float *fhi, float *fc)
{
	float xc[GRID_NC + 2];
	int n = 0, kb[P / 2];

	for (int k = 0; k < GRID_NC; k++) {
		xc[k] = adp_tab.grid_cos[k * GRID_CSTEP];
	}
	xc[GRID_NC] = xc[GRID_NC - 1];   /* pad to a multiple of 3 */
	xc[GRID_NC + 1] = xc[GRID_NC - 1];
	for (int k = 0; k < GRID_NC; k += 3) {
		cheb3(c, &xc[k], &fc[k]);
	}
	for (int k = 0; k + 1 < GRID_NC; k++) {
		if (sgn_differs(fc[k], fc[k + 1])) {
			if (n == P / 2) {
				return -2;
			}
			kb[n++] = k;
		}
	}
	if (n != P / 2) {
		return -2;
	}
	for (int t = 0; t < P / 2; t++) {
		const int k = kb[t];
		float xs[5], fs[5];
		int m = 0;

		xs[0] = xc[k];
		fs[0] = fc[k];
		xs[4] = xc[k + 1];
		fs[4] = fc[k + 1];
		for (int s = 1; s <= 3; s++) {
			xs[s] = adp_tab.grid_cos[k * GRID_CSTEP + 2 * s];
		}
		cheb3(c, &xs[1], &fs[1]);
		for (int s = 0; s < 4; s++) {
			if (sgn_differs(fs[s], fs[s + 1])) {
				lo[t] = xs[s];
				hi[t] = xs[s + 1];
				flo[t] = fs[s];
				fhi[t] = fs[s + 1];
				m++;
			}
		}
		if (m != 1) {
			return -2;
		}
	}
	return n;
}

/* grid_scan from the coarse values fc (every 8th grid point, all computed by grid_coarse): the same points, values
 * and order as grid_scan (each value is one cheb3 lane: the same operations in any lane), 3 new points per coarse
 * interval */
static int grid_scan_c(const float *c, const float *fc, float *lo, float *hi, float *flo, float *fhi)
{
	float xp = adp_tab.grid_cos[0], fp = fc[0];
	int n = 0;

	for (int k = 0; k + 1 < GRID_NC; k++) {
		float x[4], f[4];

		for (int s = 0; s < 3; s++) {
			x[s] = adp_tab.grid_cos[k * GRID_CSTEP + 2 * (s + 1)];
		}
		cheb3(c, x, f);
		x[3] = adp_tab.grid_cos[(k + 1) * GRID_CSTEP];
		f[3] = fc[k + 1];
		for (int j = 0; j < 4; j++) {
			if (sgn_differs(fp, f[j])) {
				if (n == P / 2) {
					return -1;
				}
				lo[n] = xp;
				hi[n] = x[j];
				flo[n] = fp;
				fhi[n] = f[j];
				n++;
			}
			xp = x[j];
			fp = f[j];
		}
	}
	return n;
}

static int a2lsf_grid(const float *a, float *lsf, float *xr)
{
	float cc[2][P / 2 + 1], lo[2][P / 2], hi[2][P / 2], flo[2][P / 2], fhi[2][P / 2], r[P / 2];

	lsf_polys(a, cc);
	for (int pz = 0; pz < 2; pz++) {   /* both polynomials' brackets first, then the roots */
		float fc[GRID_NC + 2];
		int n = grid_coarse(cc[pz], lo[pz], hi[pz], flo[pz], fhi[pz], fc);

		if (n == -2) {
			n = grid_scan_c(cc[pz], fc, lo[pz], hi[pz], flo[pz], fhi[pz]);
		}
		if (n != P / 2) {
			return -1;
		}
	}
	for (int pz = 0; pz < 2; pz++) {
		for (int g = 0; g < P / 2; g += 3) {
			lsf_root3(cc[pz], lo[pz] + g, hi[pz] + g, flo[pz] + g, fhi[pz] + g, r + g);
		}
		for (int j = 0; j < P / 2; j++) {
			xr[pz + 2 * j] = r[j];
			lsf[pz + 2 * j] = adp_acos(r[j]);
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
	_Pragma("GCC unroll 12") for (int k = 1; k <= P; k++) {
		const int k1 = k <= P / 2 ? k : P - k, k0 = k - 1 <= P / 2 ? k - 1 : P - k + 1;

		a[k - 1] = -i64f((pc[k1] + pc[k0]) + (qc[k1] - qc[k0])) * (1.0f / 562949953421312.0f);   /* 2^49 */
	}
}

__attribute__((always_inline)) static inline void lsf_order(float *l)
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

/* nearest level of r in the ascending table t[0..nl-1] (nl a power of 2), the first one of equal distances, as
 * the linear scan "dd = |r - t[j]|, keep j if dd < best". r - t[j] is non-increasing in j (rounding is monotone),
 * so the nearest level is next to m = the first j with r - t[j] <= 0: m - 1 (or the first j with the same
 * difference) or m. */
static inline int lsf_near(float r, const float *t, int nl)
{
	int m = 0, j;

	for (int s = nl >> 1; s > 0; s >>= 1) {
		m += r - t[m + s - 1] > 0.0f ? s : 0;
	}
	m += r - t[m] > 0.0f;
	if (m == 0) {
		return 0;
	}
	j = m - 1;
	if (m < nl && -(r - t[m]) < r - t[m - 1]) {
		return m;
	}
	while (j > 0 && r - t[j - 1] == r - t[j]) {
		j--;
	}
	return j;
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

#if ADP_PAIR_RES
/* frame 144: pair codes i0 x L1 + i1 (9 bits each, LSB first, back to back: 8 codes per 9 bytes) */
#if ADP_RQ_L0 * ADP_RQ_L1 > 512 || N % 16 != 0
#error "pair code must fit 9 bits; 8 codes per group"
#endif
#define PC(k) ((uint32_t)idx[2 * (k)] * (uint32_t)ADP_RQ_L1 + (uint32_t)idx[2 * (k) + 1])
__attribute__((always_inline)) static inline void res_write(uint8_t *b, const uint8_t *idx)
{
	for (int g = 0; g < N / 16; g++, b += 9, idx += 16) {   /* 8 codes = 72 bits = 9 bytes */
		const uint32_t c3 = PC(3), c7 = PC(7);
		const uint32_t w0 = PC(0) | PC(1) << 9 | PC(2) << 18 | c3 << 27;
		const uint32_t w1 = c3 >> 5 | PC(4) << 4 | PC(5) << 13 | PC(6) << 22 | c7 << 31;

		b[0] = (uint8_t)w0;
		b[1] = (uint8_t)(w0 >> 8);
		b[2] = (uint8_t)(w0 >> 16);
		b[3] = (uint8_t)(w0 >> 24);
		b[4] = (uint8_t)w1;
		b[5] = (uint8_t)(w1 >> 8);
		b[6] = (uint8_t)(w1 >> 16);
		b[7] = (uint8_t)(w1 >> 24);
		b[8] = (uint8_t)(c7 >> 1);
	}
}
#undef PC

/* -> idx[2k] = i0 (quantizer 0, rq_lev[0..]), idx[2k+1] = ADP_RQ_T + i1 (quantizer 1). A code >= L0 x L1 (never
 * written by the encoder) decodes deterministically: i0 = code / L1 <= 511 / L1 < ADP_RQ_T reads a padding entry
 * (the top level). */
static inline void res_split(uint32_t c, uint8_t *idx)
{
	const uint32_t i0 = c / (uint32_t)ADP_RQ_L1;

	idx[0] = (uint8_t)i0;
	idx[1] = (uint8_t)(ADP_RQ_T + (c - i0 * (uint32_t)ADP_RQ_L1));
}

static void res_read(const uint8_t *b, uint8_t *idx)
{
	for (int g = 0; g < N / 16; g++, b += 9, idx += 16) {
		const uint32_t w0 = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
		const uint32_t w1 = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;

		res_split(w0 & 511U, idx);
		res_split((w0 >> 9) & 511U, idx + 2);
		res_split((w0 >> 18) & 511U, idx + 4);
		res_split((w0 >> 27 | w1 << 5) & 511U, idx + 6);
		res_split((w1 >> 4) & 511U, idx + 8);
		res_split((w1 >> 13) & 511U, idx + 10);
		res_split((w1 >> 22) & 511U, idx + 12);
		res_split((w1 >> 31 | (uint32_t)b[8] << 1) & 511U, idx + 14);
	}
}
#else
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
#endif

#if ADP_T1
/* ------------------------------------------------------------------ T1 (0.9.2, bitstream 0x84)
 * Tonal frames (tonal shaping on and the narrowest gap of the base-quantized LSF < T1_GAP): the 4 LSFs on both
 * sides of the narrowest gaps of the base-quantized LSF get 2 bits each: one of 4 uniform points inside the base
 * level's cell (half-way to the neighbouring levels). Bits: the 18 pairs k % 4 == 2 code sample 0 on the levels
 * 1, 3, .., L0 - 2 (11 x L1 = 242 codes, 8 bits). Signal: pair 0 is written as T1_ESC + c0 % 6 (codes
 * 506..511 are never used by a plain frame) and c0 / 6 (7 bits) follows the pairs, then the 4 x 2 refinement
 * bits and 3 zero bits (packing: see t1_write; the same 648 bits / 81 bytes). Only the current
 * packet is used (no frame-to-frame memory), so loss recovery is unchanged.
 */
/* T1-only code out of line and in the cold text: the plain path's code (and its instruction-cache footprint)
 * stays as in 0.9.1 */
#ifndef ADP_T1_FN
#define ADP_T1_FN __attribute__((noinline, section(".text.unlikely.adp_t1")))
#endif
#define T1_ESC (ADP_RQ_L0 * ADP_RQ_L1)
#define T1_NESC (512 - T1_ESC)
#define T1_GAP 0.015f
#define T1_NREF 4
#if T1_NESC != 6 || ADP_RQ_L0 != 23 || ADP_RQ_L1 != 22 || N != 144
#error "T1: written for the 0.9 pair code (23 x 22) and frame 144"
#endif

/* T1 functions: defined at the end of the file (after the plain path's code, which keeps 0.9.1's layout) */
#define T1_NLEV 94
static float t1_clo[T1_NLEV], t1_cst[T1_NLEV];
static uint8_t t1_lvo[P];
__attribute__((always_inline)) static inline uint32_t t1_select(const float *lq);
ADP_T1_FN static void t1_cell(int i, int j, float v, float *lo, float *st);
ADP_T1_FN static void t1_enc(const int *li, const float *lsf, float *lq, uint8_t *rk);
static inline void t1_ref(const int *li, const uint8_t *rk, float *lq);
ADP_T1_FN static void t1_write(uint8_t *b, const uint8_t *idx, const uint8_t *rk);
static inline void t1_fix(uint8_t *idx, uint8_t *rk);
#endif

/* ------------------------------------------------------------------ shared pieces */

/* A(z) of the mean LSF (the reset state), computed once by the first init (lsf2a is deterministic: the same
 * values as computing it on every reset) and copied on every reset after that: a decoder restart (first packet,
 * or a packet after mute_after losses) runs in the real-time path and no longer pays for lsf2a. Fade
 * weights likewise: wi = (k + 1) / (len + 1), the same division once. */
#define ADP_FADE_TAB 64
static float syn_amean[P], fade_w_in[ADP_FADE_TAB], fade_w_x[ADP_FADE_TAB];
static volatile uint8_t syn_tab_ok;

static void syn_tables(void)
{
	if (syn_tab_ok) {
		return;
	}
	lsf2a(adp_tab.lsf_mean, syn_amean);
	for (int k = 0; k < ADP_FADE_TAB; k++) {
		fade_w_in[k] = ((float)k + 1.0f) / ((float)adp_tab.fadein_len + 1.0f);
		fade_w_x[k] = ((float)k + 1.0f) / ((float)adp_tab.xfade_len + 1.0f);
	}
#if ADP_T1
	for (int i = 0, o = 0; i < P; i++) {
		t1_lvo[i] = (uint8_t)o;
		for (int j = 0; j < 1 << adp_tab.lsf_bits[i]; j++, o++) {
			t1_cell(i, j, adp_tab.lsf_mean[i] + adp_tab.lsf_tab[i][j], &t1_clo[o], &t1_cst[o]);
		}
	}
#endif
	syn_tab_ok = 1;
}

static void syn_reset(struct adp_syn *s)
{
	syn_tables();
	memset(s, 0, sizeof(*s));
	memcpy(s->lsf_prev, adp_tab.lsf_mean, sizeof(s->lsf_prev));
	memcpy(s->alast, syn_amean, sizeof(s->alast));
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
#if ADP_PAIR_RES
/* frame 144: level index of u for quantizer t (ascending values): magnitude m by 4 integer compares on the float
 * bits against rq_thr[t] (unused thresholds 3e38 are never reached), then u < 0: NM - 1 - m, else NM - MID + m
 * (u = -0 counts as positive; with a zero level both give NM - 1 for m = 0)
 */
static inline int quant_rq(float u, const float *t, int offn, int offp)
{
	const uint32_t ub = fbits(u), au = ub & 0x7FFFFFFFu;
	int m = au >= fbits(t[7]) ? 8 : 0;

	m += au >= fbits(t[m + 3]) ? 4 : 0;
	m += au >= fbits(t[m + 1]) ? 2 : 0;
	m += au >= fbits(t[m]) ? 1 : 0;
	return ((ub >> 31) & (au != 0U)) ? offn - m : offp + m;
}
#define QUANT0(u) quant_rq((u), adp_tab.rq_thr[0], ADP_RQ_NM0 - 1, ADP_RQ_NM0 - ADP_RQ_MID0)
#define QUANT1(u) quant_rq((u), adp_tab.rq_thr[1], ADP_RQ_NM1 - 1, ADP_RQ_NM1 - ADP_RQ_MID1)
#define LEV_DEC (adp_tab.rq_lev)   /* decoder: res_read's indices address both quantizers' tables */
#define LEV0 (adp_tab.rq_lev)
#define LEV1 (adp_tab.rq_lev + ADP_RQ_T)
#else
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
#define QUANT0(u) quant(u)
#define QUANT1(u) quant(u)
#define LEV_DEC (adp_tab.lev_signed)
#define LEV0 (adp_tab.lev_signed)
#define LEV1 (adp_tab.lev_signed)
#endif

#if ADP_FINE_ADAPT
/* envelope = 2^sfq x 2^(ej / 100), ej = in-block offset (integer, clamped to +-fine_clamp_i) */
static inline int fine_step(int ej, int mag)
{
	const int j = ej + adp_tab.jay_i[mag], c = adp_tab.fine_clamp_i;

	return j > c ? c : (j < -c ? -c : j);
}
#define ENV_G(g, ej) ((g) * adp_tab.env_tab[(ej) + ADP_ENV_J])
#define ENV_I(gi, ej) ((gi) * adp_tab.inv_tab[(ej) + ADP_ENV_J])
#define FINE_STEP(ej, m) ((ej) = fine_step((ej), (m)))
#else
/* no in-block adaptation: the envelope is the block scale factor (the same values as an offset that stays 0:
 * 2^0 = 1 exactly) */
#define ENV_G(g, ej) ((void)(ej), (g))
#define ENV_I(gi, ej) ((void)(ej), (gi))
#define FINE_STEP(ej, m) ((void)(ej), (void)(m))
#endif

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

/* root search seed without a previous frame: the LSF mean (frame 0, after a failed analysis) */
static void enc_seed_mean(adp_enc_t *h)
{
	for (int i = 0; i < P; i++) {
		h->lsfx[i] = adp_cos(adp_tab.lsf_mean[i]);
	}
	h->lsfx_ok = 1;
}

void adp_enc_init(adp_enc_t *h)
{
	memset(h, 0, sizeof(*h));
	syn_reset(&h->s);
	enc_seed_mean(h);
}

void adp_enc_reset(adp_enc_t *h)
{
	adp_enc_init(h);
}

#if ADP_T1
void adp_enc_set_t1(adp_enc_t *h, int on)
{
	h->t1_off = on ? 0U : 1U;
}
#endif

/* per-frame working buffers: history (P or NQ samples) followed by the frame's samples */
struct encbuf {
	float nb[P], nk[NQ];     /* feedback coefficients, nb[k-1] / nk[k-1] for lag k (first: short offsets) */
	float px[N];             /* open-loop prediction of the input, sum a_k x[n-k] (subblock's A) */
	float q[NQ + N];         /* noise-feedback state eps - fb */
	float e[NQ + N];         /* noise-feedback state eps */
#if ADP_T1
	int t1;                  /* T1 frame: the reduced pairs (pair index % 4 == 2) code sample 0 on 11 levels */
#endif
};
#if ADP_T1
#define T1_RED(t1, n) ((t1) && (((n) >> 1) & 3) == 2)
#else
#define T1_RED(t1, n) 0
#endif

#if ADP_TONAL_SHAPE
/* Adaptive tonal noise shaping (encoder only, no side info; frame 144).
 * Detector: the narrowest gap between neighbouring unquantized LSFs of the frame (a pure tone puts two LSF
 * roots almost on top of each other). Calibrated on speech / music / field recordings (narrowest gap of any
 * frame >= 0.042 rad) and tones (median 0.037..0.065, floor 0.029 rad).
 * Hysteresis: off -> on after TN_RUN_ON consecutive frames with gap < TN_GAP_ON; on -> off after TN_RUN_OFF
 * consecutive frames with gap >= TN_GAP_OFF (or failed analysis). While on, the shaping amount is
 * t = (TN_GAP_ON - gap) / (TN_GAP_ON - TN_GAP_FULL) clipped to [TN_TMIN, 1]; while off t = 0. t = 0 gives exactly
 * the table noise feedback; t = 1 the tonal setting g1 TN_G1, g2 TN_G2, tilt TN_TILT.
 * 0.9 (87 B, 4.5 bit / sample): the tonal setting is g1 = g2 = 0.6 (no spectral weighting from A(z)) with a slight
 * negative tilt, at least TN_TMIN of it while on (0.8: g1 0.85, g2 0.6, tilt 0.1, no minimum). At 4.5 bit the
 * formant-following setting of 0.8 raised the tone clips' total error above 0.7.4 without helping ViSQOL. */
#define TN_GAP_ON   0.040f
#define TN_GAP_FULL 0.032f
#define TN_GAP_OFF  0.045f
#define TN_RUN_ON   3
#define TN_RUN_OFF  3
#define TN_G1       0.6f
#define TN_G2       0.6f
#define TN_TILT     (-0.15f)
#define TN_TMIN     0.25f

static float tonal_amount(adp_enc_t *h, int ok, const float *lsf)
{
	float gap = 9.0f, t;

	if (ok) {
		for (int i = 1; i < P; i++) {
			const float g = lsf[i] - lsf[i - 1];

			gap = g < gap ? g : gap;
		}
	}
	if (!h->tn_on) {
		h->tn_run = gap < TN_GAP_ON ? (uint8_t)(h->tn_run + 1) : 0;
		if (h->tn_run >= TN_RUN_ON) {
			h->tn_on = 1;
			h->tn_run = 0;
		}
	} else {
		h->tn_run = gap >= TN_GAP_OFF ? (uint8_t)(h->tn_run + 1) : 0;
		if (h->tn_run >= TN_RUN_OFF) {
			h->tn_on = 0;
			h->tn_run = 0;
		}
	}
	if (!h->tn_on) {
		return 0.0f;
	}
	t = (TN_GAP_ON - gap) / (TN_GAP_ON - TN_GAP_FULL);
	t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
	t = t < TN_TMIN ? TN_TMIN : t;
	h->n_tonal += t > 0.0f;
	return t;
}
#endif

/* noise feedback filters from A(z): nb = a_k g2^k, nk = C1(z) (1 - tilt z^-1) with C1 = a_k g1^k.
 * t > 0 (frame 144 tonal shaping) blends the weights towards the tonal setting; t = 0 is the table setting. */
static void nf_design(struct encbuf *w, const float *a, float t)
{
	float c1[P + 1];
#if ADP_TONAL_SHAPE
	float p1 = 1.0f, p2 = 1.0f;
	const float tilt = t > 0.0f ? adp_tab.nf_tilt + t * (TN_TILT - adp_tab.nf_tilt) : adp_tab.nf_tilt;
#else
	const float tilt = adp_tab.nf_tilt;

	(void)t;
#endif

	c1[0] = 1.0f;
	for (int k = 1; k <= P; k++) {
		float w1 = adp_tab.nf_g1_pow[k - 1], w2 = adp_tab.nf_g2_pow[k - 1];

#if ADP_TONAL_SHAPE
		p1 *= TN_G1;
		p2 *= TN_G2;
		if (t > 0.0f) {
			w1 = w1 + t * (p1 - w1);
			w2 = w2 + t * (p2 - w2);
		}
#endif
		w->nb[k - 1] = -a[k - 1] * w2;
		c1[k] = -a[k - 1] * w1;
	}
	for (int k = 1; k <= P + 1; k++) {
		w->nk[k - 1] = (k <= P ? c1[k] : 0.0f) - tilt * c1[k - 1];
	}
}

/* one sample of the residual loop, given the prediction sum ae = sum a_k e[n-k] and the noise-feedback sums
 * fq = sum nb q[n-k], fe = sum nk e[n-k]; returns the index, writes eps and the q state
 */
static inline int enc_one(float x, float px, float ae, float fq, float fe, float env, float inv, float *err,
			  float *eps, float *qn, int t, int red)
{
	const float pr = px - ae;
	const float fb = fq - fe;
	const float d = (x - pr) - fb;
	int id = t ? QUANT1(d * inv) : QUANT0(d * inv);

#if ADP_T1
	if (red) {   /* T1 reduced pair: sample 0 only on the levels 1, 3, .., L0 - 2 (zero and every other magnitude) */
		if (((id - (ADP_RQ_NM0 - 1)) & 1) != 0) {
			const float u = d * inv;
			const int lo = id - 1, hi = id + 1;

			if (lo < 1) {
				id = hi;
			} else if (hi > ADP_RQ_L0 - 2) {
				id = lo;
			} else {
				id = u - LEV0[lo] <= LEV0[hi] - u ? lo : hi;
			}
		} else if (id < 1) {
			id = 1;
		} else if (id > ADP_RQ_L0 - 2) {
			id = ADP_RQ_L0 - 2;
		}
	}
#else
	(void)red;
#endif
	const float dq = (t ? LEV1 : LEV0)[id] * env;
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
__attribute__((always_inline)) static inline float enc_sub_g(struct encbuf *w, const float *a, const float *x, int b,
							    int qq, uint8_t *idx, const int t1)
{
	(void)t1;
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
		float env = ENV_G(g, ej);
		float inv = ENV_I(gi, ej);
		const int id0 = enc_one(xs[0], ps[0], ae0, fq0, fe0, env, inv, &err, &e[0], &q[0], 0, T1_RED(t1, b * SL + i));

		FINE_STEP(ej, id0 & 15);
		ae1 += a[0] * e[0];
		fe1 += nk[0] * e[0];
		fq1 += nb[0] * q[0];
		env = ENV_G(g, ej);
		inv = ENV_I(gi, ej);
		const int id1 = enc_one(xs[1], ps[1], ae1, fq1, fe1, env, inv, &err, &e[1], &q[1], 1, 0);

		FINE_STEP(ej, id1 & 15);
		if (ix != NULL) {
			ix[i] = (uint8_t)id0;
			ix[i + 1] = (uint8_t)id1;
		}
	}
	return err;
}

/* plain frames: the 0.9.1 loop (inlined); T1 frames: the reduced-pair variant, out of line (fetched only then) */
static inline float enc_sub(struct encbuf *w, const float *a, const float *x, int b, int qq, uint8_t *idx)
{
	return enc_sub_g(w, a, x, b, qq, idx, 0);
}
#if ADP_T1
ADP_T1_FN static float enc_sub_t1(struct encbuf *w, const float *a, const float *x, int b, int qq, uint8_t *idx);
#define ENC_SUB(w, a, x, b, q, idx) ((w)->t1 ? enc_sub_t1(w, a, x, b, q, idx) : enc_sub(w, a, x, b, q, idx))
#else
#define ENC_SUB(w, a, x, b, q, idx) enc_sub(w, a, x, b, q, idx)
#endif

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
#define AC_BLOCK(NAME, L, S)                                                      \
	static void NAME(const float *wx, int k, int i0, int i1, float *c)        \
	{                                                                         \
		float acc[L];                                                     \
                                                                                  \
		_Pragma("GCC unroll 8") for (int j = 0; j < L; j++)               \
			acc[j] = c[j];                                            \
		for (int i = i0 < (S) ? (S) : i0; i < i1; i += 4) {               \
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
/* lags 0..6 from the range start; lags 7..12 from sample 4 at the earliest (multiple of 4): below i = lag the products
 * are with the padding zeros (+-0, the sums unchanged), as the 8 + 5 split started lags 1..7 and 9..12 early */
AC_BLOCK(ac_block7, 7, 0)
AC_BLOCK(ac_block6, 6, 4)

/* autocorrelation over i in [i0, i1), i1 - i0 divisible by 4, i0 >= 8 or the frame's first range.
 * Each block starts at max(i0, S) itself (S = its constant start, see AC_BLOCK): i0 is passed unchanged.
 * Do not pass an expression of i0 here: gcc 15.2 -O2/-O3 IPA-CP derived i0 == 8 for all calls of
 * the (then) ac_block5 clone from the argument "i0 < 8 ? 8 : i0" and miscompiled the second range (0.7.3).
 */
static void ac_range(const float *wx, int i0, int i1, float *acc)
{
	ac_block7(wx, 0, i0, i1, acc);
	ac_block6(wx, 7, i0, i1, acc + 7);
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
	} else if (ok && (ADP_PROF_LSF_GRID(), a2lsf_grid(a, lsf, xr) == 0)) {
		memcpy(h->lsfx, xr, sizeof(h->lsfx));
	} else {
		ok = 0;
		enc_seed_mean(h);
	}
	ADP_PROF_MARK(3);   /* A -> LSF done */
	if (!ok) {
		h->lsf_fail++;
		memcpy(lsf, h->s.lsf_prev, sizeof(lsf));
		lsf2a(lsf, a);
	}
#if ADP_TONAL_SHAPE
	const float tt = tonal_amount(h, ok, lsf);

	nf_design(&w, a, tt);
#else
	nf_design(&w, a, 0.0f);
#endif
	/* LSF: nearest level per coefficient around the mean */
	for (int i = 0; i < P; i++) {
		const float r = lsf[i] - adp_tab.lsf_mean[i];

		li[i] = lsf_near(r, adp_tab.lsf_tab[i], 1 << adp_tab.lsf_bits[i]);
	}
	lsf_dequant(li, lq);
#if ADP_T1
	uint8_t rk[T1_NREF];

	w.t1 = 0;
	if (!h->t1_off && ok && tt > 0.0f) {
		float gm = 9.0f;

		for (int i = 1; i < P; i++) {
			gm = lq[i] - lq[i - 1] < gm ? lq[i] - lq[i - 1] : gm;
		}
		if (gm < T1_GAP) {
			w.t1 = 1;
			h->n_t1++;
			t1_enc(li, lsf, lq, rk);
		}
	}
#endif
	lsf_apply(&h->s, lq);
	ADP_PROF_MARK(4);   /* NF design, LSF quantisation, interpolation, LSF -> A done */
	memcpy(w.q, h->qh, sizeof(h->qh));
	memcpy(w.e, h->eh, sizeof(h->eh));
	for (int b = 0; b < ADP_NSUB; b++) {
		const float *xb = h->xin + N + b * SL;   /* xb[-1 ..] = earlier input */
		const float *ab = h->s.a[b];
		float acc = 0.0f;   /* open loop: residual energy of the input through A */

#if ADP_SF_LEN % 12 == 0
		{   /* PRED12's expression and order with the 12 input history values in registers, renamed every
			 * step (unrolled by 12, as the decoder's synthesis): bit-exact, no reloads of xb[-1..-12] */
			const float a0 = ab[0], a1 = ab[1], a2 = ab[2], a3 = ab[3], a4 = ab[4], a5 = ab[5];
			const float a6 = ab[6], a7 = ab[7], a8 = ab[8], a9 = ab[9], a10 = ab[10], a11 = ab[11];
			float y1 = xb[-1], y2 = xb[-2], y3 = xb[-3], y4 = xb[-4], y5 = xb[-5], y6 = xb[-6];
			float y7 = xb[-7], y8 = xb[-8], y9 = xb[-9], y10 = xb[-10], y11 = xb[-11], y12 = xb[-12];
			float *pxo = &w.px[b * SL];
			int i = 0;

#define ADP_OSTEP(Y1, Y2, Y3, Y4, Y5, Y6, Y7, Y8, Y9, Y10, Y11, Y12) do { \
		const float px_ = (((a0 * Y1 + a4 * Y5) + a8 * Y9) + ((a1 * Y2 + a5 * Y6) + a9 * Y10)) + \
				  (((a2 * Y3 + a6 * Y7) + a10 * Y11) + ((a3 * Y4 + a7 * Y8) + a11 * Y12)); \
		Y12 = xb[i]; \
		const float r_ = Y12 - px_; \
		pxo[i] = px_; \
		acc += r_ * r_; \
		i++; \
	} while (0)
			while (i < SL) {
				ADP_OSTEP(y1, y2, y3, y4, y5, y6, y7, y8, y9, y10, y11, y12);
				ADP_OSTEP(y12, y1, y2, y3, y4, y5, y6, y7, y8, y9, y10, y11);
				ADP_OSTEP(y11, y12, y1, y2, y3, y4, y5, y6, y7, y8, y9, y10);
				ADP_OSTEP(y10, y11, y12, y1, y2, y3, y4, y5, y6, y7, y8, y9);
				ADP_OSTEP(y9, y10, y11, y12, y1, y2, y3, y4, y5, y6, y7, y8);
				ADP_OSTEP(y8, y9, y10, y11, y12, y1, y2, y3, y4, y5, y6, y7);
				ADP_OSTEP(y7, y8, y9, y10, y11, y12, y1, y2, y3, y4, y5, y6);
				ADP_OSTEP(y6, y7, y8, y9, y10, y11, y12, y1, y2, y3, y4, y5);
				ADP_OSTEP(y5, y6, y7, y8, y9, y10, y11, y12, y1, y2, y3, y4);
				ADP_OSTEP(y4, y5, y6, y7, y8, y9, y10, y11, y12, y1, y2, y3);
				ADP_OSTEP(y3, y4, y5, y6, y7, y8, y9, y10, y11, y12, y1, y2);
				ADP_OSTEP(y2, y3, y4, y5, y6, y7, y8, y9, y10, y11, y12, y1);
			}
#undef ADP_OSTEP
		}
#else
		for (int i = 0; i < SL; i++) {
			const float px = PRED12(ab, &xb[i]);
			const float r = xb[i] - px;

			w.px[b * SL + i] = px;
			acc += r * r;
		}
#endif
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
			const float e = ENC_SUB(&w, ab, x, b, q, NULL);

			if (e < be) {
				be = e;
				best = q;
			}
		}
#endif
		sfi[b] = best;
		(void)ENC_SUB(&w, ab, x, b, best, idx);
		ADP_PROF_MARK(6 + 2 * b);   /* residual of block b done */
	}
	memcpy(h->qh, w.q + N, sizeof(h->qh));
	memcpy(h->eh, w.e + N, sizeof(h->eh));
	hdr_write(out, sfi, li);
#if ADP_T1
	if (w.t1) {
		t1_write(out + HDR_BYTES, idx, rk);
	} else
#endif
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

/* ADP_DEC_PLACE: optional placement of the decoder (default: none). On the nRF54LM20 the integration may define it
 * as Zephyr's __ramfunc (about 4.5 KB of RAM): the decoder then no longer evicts the encoder from the 4 KB
 * instruction cache (B559: worst frame about -0.3..-2k, T1 decode per path about 0.8k instead of 1.1k). The
 * encoder must stay in RRAM (in SRAM it is 2-6k slower: instruction fetch and data compete for the SRAM). */
#ifndef ADP_DEC_PLACE
#define ADP_DEC_PLACE
#endif
ADP_DEC_PLACE void adp_decode_f32(adp_dec_t *h, const uint8_t *in, float out[ADP_FRAME_NS])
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
#if ADP_T1
	uint8_t rk[T1_NREF];
	const int t1 = ((uint32_t)in[HDR_BYTES] | ((uint32_t)in[HDR_BYTES + 1] & 1U) << 8) >= T1_ESC;

#endif
	res_read(in + HDR_BYTES, idx);
#if ADP_T1
	if (__builtin_expect(t1, 0)) {
		t1_fix(idx, rk);
	}
#endif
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
#if ADP_T1
	if (__builtin_expect(t1, 0)) {
		t1_ref(li, rk, lq);
	}
#endif
	lsf_apply(&h->s, lq);
	ADP_PROF_MARK(22);   /* LSF dequantisation, interpolation, LSF -> A done */
	h->lost_run = 0;
	h->conceal_n = 0;
	h->fgain = 1.0f;
	h->first = 0;
	memcpy(y, h->s.y, sizeof(h->s.y));
#if ADP_SF_LEN % 12 == 0
	/* Synthesis with the 12 history values held in registers, renamed every step (unrolled by
	 * 12, SL = 48 = 4 x 12): PRED12's exact expression and order, bit-exact; only the 12 reloads
	 * of y[-1..-12] per sample are gone (nRF54LM20 M33: -5 % of 4 decodes). Other block
	 * lengths (frame 120: SL = 40) keep the plain loop below.
	 */
	{
		float y1 = y[P - 1], y2 = y[P - 2], y3 = y[P - 3], y4 = y[P - 4], y5 = y[P - 5], y6 = y[P - 6];
		float y7 = y[P - 7], y8 = y[P - 8], y9 = y[P - 9], y10 = y[P - 10], y11 = y[P - 11];
		float y12 = y[P - 12];

		for (int b = 0; b < ADP_NSUB; b++) {
			const float g = adp_exp2(sf_log2(sfi[b]));
			const float *lv = LEV_DEC, *A = h->s.a[b];
			const float a0 = A[0], a1 = A[1], a2 = A[2], a3 = A[3], a4 = A[4], a5 = A[5];
			const float a6 = A[6], a7 = A[7], a8 = A[8], a9 = A[9], a10 = A[10], a11 = A[11];
			int ej = 0, i = 0;

#define ADP_RSTEP(Y1, Y2, Y3, Y4, Y5, Y6, Y7, Y8, Y9, Y10, Y11, Y12) do { \
		const int n0_ = b * SL + i; \
		const int id_ = idx[n0_]; \
		const float dq_ = lv[id_] * ENV_G(g, ej); \
		Y12 = clamp2(((((a0 * Y1 + a4 * Y5) + a8 * Y9) + ((a1 * Y2 + a5 * Y6) + a9 * Y10)) + \
			      (((a2 * Y3 + a6 * Y7) + a10 * Y11) + ((a3 * Y4 + a7 * Y8) + a11 * Y12))) + dq_); \
		y[P + n0_] = Y12; \
		FINE_STEP(ej, id_ & 15); \
		i++; \
	} while (0)
			while (i < SL) {
				ADP_RSTEP(y1, y2, y3, y4, y5, y6, y7, y8, y9, y10, y11, y12);
				ADP_RSTEP(y12, y1, y2, y3, y4, y5, y6, y7, y8, y9, y10, y11);
				ADP_RSTEP(y11, y12, y1, y2, y3, y4, y5, y6, y7, y8, y9, y10);
				ADP_RSTEP(y10, y11, y12, y1, y2, y3, y4, y5, y6, y7, y8, y9);
				ADP_RSTEP(y9, y10, y11, y12, y1, y2, y3, y4, y5, y6, y7, y8);
				ADP_RSTEP(y8, y9, y10, y11, y12, y1, y2, y3, y4, y5, y6, y7);
				ADP_RSTEP(y7, y8, y9, y10, y11, y12, y1, y2, y3, y4, y5, y6);
				ADP_RSTEP(y6, y7, y8, y9, y10, y11, y12, y1, y2, y3, y4, y5);
				ADP_RSTEP(y5, y6, y7, y8, y9, y10, y11, y12, y1, y2, y3, y4);
				ADP_RSTEP(y4, y5, y6, y7, y8, y9, y10, y11, y12, y1, y2, y3);
				ADP_RSTEP(y3, y4, y5, y6, y7, y8, y9, y10, y11, y12, y1, y2);
				ADP_RSTEP(y2, y3, y4, y5, y6, y7, y8, y9, y10, y11, y12, y1);
			}
#undef ADP_RSTEP
		}
	}
#else
	for (int b = 0; b < ADP_NSUB; b++) {
		const float g = adp_exp2(sf_log2(sfi[b]));
		const float *lv = LEV_DEC;
		float al[P];
		int ej = 0;

		memcpy(al, h->s.a[b], sizeof(al));
		for (int i = 0; i < SL; i++) {
			const int n0 = b * SL + i;
			float *yp = &y[P + n0];
			const int id = idx[n0];
			const float dq = lv[id] * ENV_G(g, ej);

			yp[0] = clamp2(PRED12(al, yp) + dq);
			FINE_STEP(ej, id & 15);
		}
	}
#endif
	memcpy(h->s.y, y + N, sizeof(h->s.y));
	memcpy(out, y + P, sizeof(float) * N);
	ADP_PROF_MARK(23);   /* synthesis done */
	if (h->xf_pos < (int32_t)adp_tab.xfade_len) {   /* crossfade from the concealment */
		const int n = (int)adp_tab.xfade_len - h->xf_pos < N ? (int)adp_tab.xfade_len - h->xf_pos : N;
		float cs[N];

		conceal_into(&h->conc, cs, n);
		for (int i = 0; i < n; i++) {
			const float wg = h->xf_pos < ADP_FADE_TAB ? fade_w_x[h->xf_pos] :
					 ((float)h->xf_pos + 1.0f) / ((float)adp_tab.xfade_len + 1.0f);

			out[i] = wg * out[i] + (1.0f - wg) * h->conc_gain * cs[i];
			h->xf_pos++;
		}
	}
	if (h->fade_pos < (int32_t)adp_tab.fadein_len) {   /* fade-in after a restart */
		const int n = (int)adp_tab.fadein_len - h->fade_pos < N ? (int)adp_tab.fadein_len - h->fade_pos : N;

		for (int i = 0; i < n; i++) {
			out[i] *= h->fade_pos < ADP_FADE_TAB ? fade_w_in[h->fade_pos] :
				  ((float)h->fade_pos + 1.0f) / ((float)adp_tab.fadein_len + 1.0f);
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

#if ADP_T1
/* ------------------------------------------------------------------ T1 functions (cold path, after the plain code) */
/* the LSFs on both sides of the narrowest gaps of the base-quantized (ordered) LSF lq, until T1_NREF: gaps in
 * ascending width (ties: lower index first); gap g (g = 1 .. P - 1, between LSF g - 1 and g) adds LSF g - 1,
 * then LSF g. At most 3 gaps are needed (2 if the 2 narrowest do not share an LSF): one pass keeps the 3
 * narrowest. Returns the selected LSFs as a bit mask (bit i = LSF i). */
/* lsf_order after the refinement: LSF 0 .. i0 - 1 are the base-quantized (ordered) values and unchanged, so the
 * forward pass starts at i0 (T1 definition, the same in encoder and decoder) */
__attribute__((always_inline)) static inline void t1_order(float *l, int i0)
{
	const float g = adp_tab.lsf_min_gap;

	if (i0 == 0) {
		if (l[0] < g) {
			l[0] = g;
		}
		i0 = 1;
	}
	for (int i = i0; i < P; i++) {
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

__attribute__((always_inline)) static inline uint32_t t1_select(const float *lq)
{
	/* the gaps are positive (ordered LSF, minimum gap), so their float bit patterns order like the values */
	uint32_t w0 = 0x7f000000U, w1 = 0x7f000000U, w2 = 0x7f000000U;
	int g0 = 1, g1 = 1, g2 = 1;

	for (int i = 1; i < P; i++) {
		const uint32_t d = fbits(lq[i] - lq[i - 1]);

		if (d < w0) {
			w2 = w1; g2 = g1; w1 = w0; g1 = g0; w0 = d; g0 = i;
		} else if (d < w1) {
			w2 = w1; g2 = g1; w1 = d; g1 = i;
		} else if (d < w2) {
			w2 = d; g2 = i;
		}
	}
	uint32_t m = 3U << (g0 - 1);

	m |= 3U << (g1 - 1);
	if (g0 - g1 == 1 || g1 - g0 == 1) {   /* the 2 narrowest share an LSF: 3 selected, add one of gap 3 */
		m |= (m >> (g2 - 1) & 1U) ? 1U << g2 : 1U << (g2 - 1);
	}
	return m;
}

/* cell of LSF i at level j: lower end lo (from the raw level value v) and point step st */
ADP_T1_FN static void t1_cell(int i, int j, float v, float *lo, float *st)
{
	const int nl = 1 << adp_tab.lsf_bits[i];
	const float *t = adp_tab.lsf_tab[i];
	float dl = j > 0 ? 0.5f * (t[j] - t[j - 1]) : 0.5f * (t[j + 1] - t[j]);
	float du = j < nl - 1 ? 0.5f * (t[j + 1] - t[j]) : dl;

	*lo = v - dl;
	*st = (dl + du) / 4.0f;
}

/* encoder: lq (base-quantized, ordered) -> refined lq; rk = the 4 refinement indices (ascending LSF index) */
ADP_T1_FN static void t1_enc(const int *li, const float *lsf, float *lq, uint8_t *rk)
{
	uint32_t m = t1_select(lq);
	const int i0 = __builtin_ctz(m);

	for (int n = 0; m != 0U; n++, m &= m - 1U) {
		const int i = __builtin_ctz(m);
		const float v = adp_tab.lsf_mean[i] + adp_tab.lsf_tab[i][li[i]];
		float lo, st;

		t1_cell(i, li[i], v, &lo, &st);
		int k = ifloor((lsf[i] - lo) / st);

		k = k < 0 ? 0 : (k > 3 ? 3 : k);
		lq[i] = lo + st * ((float)k + 0.5f);
		rk[n] = (uint8_t)k;
	}
	t1_order(lq, i0);
}

/* t1_clo / t1_cst / t1_lvo: cells per LSF level (t1_cell of every level, filled once by syn_tables) */

/* decoder: lq (base-quantized, ordered) -> refined lq from rk */
static inline void t1_ref(const int *li, const uint8_t *rk, float *lq)
{
	uint32_t m = t1_select(lq);
	const int i0 = __builtin_ctz(m);

	for (int n = 0; m != 0U; n++, m &= m - 1U) {
		const int i = __builtin_ctz(m), o = t1_lvo[i] + li[i];

		lq[i] = t1_clo[o] + t1_cst[o] * ((float)rk[n] + 0.5f);
	}
	t1_order(lq, i0);
}

/* T1 packing: every pair keeps its 9-bit slot of the plain layout (res_write / res_read), so res_read's output
 * needs only a small fix-up. Pair 0's slot holds T1_ESC + c0 % 6 (res_split: i0 = 23, i1 = c0 % 6). A reduced
 * pair's slot holds (r + 11 e) x L1 + i1 (r = 0..10: sample 0 level 2 r + 1; e = one extra bit; < 484, so
 * res_split gives i0 = r + 11 e and i1 directly). The 18 extra bits (reduced pairs in ascending order, LSB
 * first): c0 / 6 (7 bits), the 4 x 2 refinement bits, 3 zero bits. */
ADP_T1_FN static void t1_write(uint8_t *b, const uint8_t *idx, const uint8_t *rk)
{
	uint8_t t[N];
	const uint32_t c0 = (uint32_t)idx[0] * (uint32_t)ADP_RQ_L1 + (uint32_t)idx[1];
	const uint32_t ex = c0 / T1_NESC | ((uint32_t)rk[0] | (uint32_t)rk[1] << 2 | (uint32_t)rk[2] << 4 |
					     (uint32_t)rk[3] << 6) << 7;

	memcpy(t, idx, sizeof(t));
	t[0] = (uint8_t)(T1_ESC / ADP_RQ_L1);
	t[1] = (uint8_t)(c0 % T1_NESC);
	for (int k = 2, j = 0; k < N / 2; k += 4, j++) {
		t[2 * k] = (uint8_t)(((uint32_t)idx[2 * k] - 1U) / 2U + 11U * ((ex >> j) & 1U));
	}
	res_write(b, t);
}

/* after res_read of a T1 packet: fix pair 0 and the reduced pairs, return the refinement bits. Out-of-range
 * values (not written by the encoder) decode deterministically. */
static inline void t1_fix(uint8_t *idx, uint8_t *rk)
{
	uint32_t ex = 0U;

	for (int k = 2, j = 0; k < N / 2; k += 4, j++) {
		const uint32_t q = idx[2 * k], e = q >= 11U;
		const uint32_t r = q - 11U * e;

		ex |= e << j;
		idx[2 * k] = (uint8_t)(2U * r + 1U);   /* invalid r = 11, 12 -> 23, 25: padding entries (stride 32) */
	}
	const uint32_t c0 = (ex & 127U) * T1_NESC + (uint32_t)(idx[1] - ADP_RQ_T);

	res_split(c0 > 511U ? 511U : c0, idx);
	for (int i = 0; i < T1_NREF; i++) {
		rk[i] = (uint8_t)((ex >> (7 + 2 * i)) & 3U);
	}
}

ADP_T1_FN static float enc_sub_t1(struct encbuf *w, const float *a, const float *x, int b, int qq, uint8_t *idx)
{
	return enc_sub_g(w, a, x, b, qq, idx, 1);
}
#endif
