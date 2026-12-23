"""patches.py OUTDIR P1 [P2 ...]: copy out/v092 (rc1 source) to OUTDIR and apply the named bit-exact step-4 patches"""
import sys, shutil, os
out, names = sys.argv[1], sys.argv[2:]
shutil.rmtree(out, ignore_errors=True); os.makedirs(out)
shutil.copytree('/home/jim/adpcm_plus/out/v092/src', out + '/src'); shutil.copytree('/home/jim/adpcm_plus/out/v092/include', out + '/include')
fn = out + '/src/podmic_adpcm.c'; s = open(fn).read()
def rep(a, b):
    global s
    assert s.count(a) == 1, (a[:80], s.count(a))
    s = s.replace(a, b)
NEAR = open('/home/jim/adpcm_plus/out/keep_1223/src_tools/s1/near.h').read()
for n in names:
    if n == 's1':   # LSF quantisation: nearest level by bisection (ascending tables), same index as the linear scan
        rep('/* ------------------------------------------------------------------ bits */', NEAR + '\n/* ------------------------------------------------------------------ bits */')
        rep('''		const int nl = 1 << adp_tab.lsf_bits[i];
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
''', '''
		li[i] = lsf_near(r, adp_tab.lsf_tab[i], 1 << adp_tab.lsf_bits[i]);
''')
    elif n == 's2':   # open-loop prediction: 12 input history values in registers, renamed (unrolled by 12)
        rep('''		float acc = 0.0f;   /* open loop: residual energy of the input through A */

		for (int i = 0; i < SL; i++) {
			const float px = PRED12(ab, &xb[i]);
			const float r = xb[i] - px;

			w.px[b * SL + i] = px;
			acc += r * r;
		}
''', '''		float acc = 0.0f;   /* open loop: residual energy of the input through A */

#if ADP_SF_LEN % 12 == 0
		{   /* PRED12's expression and order with the 12 input history values in registers, renamed every
			 * step (unrolled by 12, as the decoder's synthesis): bit-exact, no reloads of xb[-1..-12] */
			const float a0 = ab[0], a1 = ab[1], a2 = ab[2], a3 = ab[3], a4 = ab[4], a5 = ab[5];
			const float a6 = ab[6], a7 = ab[7], a8 = ab[8], a9 = ab[9], a10 = ab[10], a11 = ab[11];
			float y1 = xb[-1], y2 = xb[-2], y3 = xb[-3], y4 = xb[-4], y5 = xb[-5], y6 = xb[-6];
			float y7 = xb[-7], y8 = xb[-8], y9 = xb[-9], y10 = xb[-10], y11 = xb[-11], y12 = xb[-12];
			float *pxo = &w.px[b * SL];
			int i = 0;

#define ADP_OSTEP(Y1, Y2, Y3, Y4, Y5, Y6, Y7, Y8, Y9, Y10, Y11, Y12) do { \\
		const float px_ = (((a0 * Y1 + a4 * Y5) + a8 * Y9) + ((a1 * Y2 + a5 * Y6) + a9 * Y10)) + \\
				  (((a2 * Y3 + a6 * Y7) + a10 * Y11) + ((a3 * Y4 + a7 * Y8) + a11 * Y12)); \\
		Y12 = xb[i]; \\
		const float r_ = Y12 - px_; \\
		pxo[i] = px_; \\
		acc += r_ * r_; \\
		i++; \\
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
''')
    elif n == 's3':   # Levinson: symmetric in-place update (no tmp copy), same operations
        rep('''		for (int j = 1; j < i; j++) {
			tmp[j] = a[j - 1] - k * a[i - j - 1];
		}
		for (int j = 1; j < i; j++) {
			a[j - 1] = tmp[j];
		}
		a[i - 1] = k;''', '''		for (int j = 1, u = i - 1; j <= u; j++, u--) {   /* a[j-1] and a[u-1] (u = i - j) from the old values */
			const float aj = a[j - 1], au = a[u - 1];

			a[j - 1] = aj - k * au;
			a[u - 1] = au - k * aj;
		}
		a[i - 1] = k;''')
        rep('	float tmp[P + 1], err = R[0];', '	float err = R[0];')
    elif n == 's4':   # lsf2a: A from the products with constant indices (unrolled), q30 without a compare
        rep('''	for (int k = 1; k <= P; k++) {
		const int k1 = k <= P / 2 ? k : P - k, k0 = k - 1 <= P / 2 ? k - 1 : P - k + 1;

		a[k - 1] = -i64f((pc[k1] + pc[k0]) + (qc[k1] - qc[k0])) * (1.0f / 562949953421312.0f);   /* 2^49 */
	}''', '''	_Pragma("GCC unroll 12") for (int k = 1; k <= P; k++) {
		const int k1 = k <= P / 2 ? k : P - k, k0 = k - 1 <= P / 2 ? k - 1 : P - k + 1;

		a[k - 1] = -i64f((pc[k1] + pc[k0]) + (qc[k1] - qc[k0])) * (1.0f / 562949953421312.0f);   /* 2^49 */
	}''')
    elif n == 's5':   # out-of-line root search (repair levels, grid): on local copies (no aliasing through the pointers)
        rep('''static ADP_NOINLINE void lsf_root3(const float *c, float *lo, float *hi, float *flo, float *fhi, float *r)
{
	lsf_root3_i(c, lo, hi, flo, fhi, r);
}''', '''static ADP_NOINLINE void lsf_root3(const float *c, float *lo, float *hi, float *flo, float *fhi, float *r)
{   /* the brackets are not used after the search: local copies keep the search in registers (same operations) */
	float cl[P / 2 + 1], l3[3], h3[3], fl3[3], fh3[3], r3[3];

	for (int m = 0; m <= P / 2; m++) {
		cl[m] = c[m];
	}
	for (int j = 0; j < 3; j++) {
		l3[j] = lo[j];
		h3[j] = hi[j];
		fl3[j] = flo[j];
		fh3[j] = fhi[j];
	}
	lsf_root3_i(cl, l3, h3, fl3, fh3, r3);
	for (int j = 0; j < 3; j++) {
		r[j] = r3[j];
	}
}''')
    elif n == 's6':   # q30: round half away from zero without a compare (+-0.5 with the sign of s; same values)
        rep('''	const float s = v * 1073741824.0f;

	return (int32_t)(s < 0.0f ? s - 0.5f : s + 0.5f);''', '''	const float s = v * 1073741824.0f;
	union { uint32_t u; float f; } h = { .u = 0x3F000000u | (fbits(s) & 0x80000000u) };   /* 0.5 with the sign of s */

	return (int32_t)(s + h.f);   /* s < 0: s + (-0.5) == s - 0.5; s = -0: -0.5 -> 0 as 0.5 -> 0 */''')
    elif n == 's7':   # grid: the full scan (coarse count failed) reuses the coarse points' values (same lanes' arithmetic)
        rep('''static int grid_coarse(const float *c, float *lo, float *hi, float *flo, float *fhi)
{
	float xc[GRID_NC + 2], fc[GRID_NC + 2];''', '''static int grid_coarse(const float *c, float *lo, float *hi, float *flo, float *fhi, float *fc)
{
	float xc[GRID_NC + 2];''')
        rep('''static int a2lsf_grid(const float *a, float *lsf, float *xr)''', '''/* grid_scan from the coarse values fc (every 8th grid point, all computed by grid_coarse): the same points, values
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

static int a2lsf_grid(const float *a, float *lsf, float *xr)''')
        rep('''		int n = grid_coarse(cc[pz], lo[pz], hi[pz], flo[pz], fhi[pz]);

		if (n == -2) {
			n = grid_scan(cc[pz], lo[pz], hi[pz], flo[pz], fhi[pz]);
		}''', '''		float fc[GRID_NC + 2];
		int n = grid_coarse(cc[pz], lo[pz], hi[pz], flo[pz], fhi[pz], fc);

		if (n == -2) {
			n = grid_scan_c(cc[pz], fc, lo[pz], hi[pz], flo[pz], fhi[pz]);
		}''')
        i0 = s.index('static int grid_scan(const float *c'); i1 = s.index('#define GRID_CSTEP')
        s = s[:i0] + s[i1:]
    elif n == 's8':   # mulq30: high part doubled in 32 bits (|c| < 2^61: |2 hi| < 2^31), multiply-accumulate form
        rep('''	const int32_t hi = (int32_t)(c >> 31);
	const int32_t lo = (int32_t)(c & 0x7FFFFFFF);
	const int64_t ph = (int64_t)hi * b;
	const int64_t pl = (int64_t)lo * b;

	return ph * 2 + (pl >> 30);''', '''	const int32_t hi2 = (int32_t)(c >> 31) * 2;   /* |c| < 2^61: |hi| < 2^30, 2 hi fits */
	const int32_t lo = (int32_t)(c & 0x7FFFFFFF);

	return ((int64_t)lo * b >> 30) + (int64_t)hi2 * b;   /* = hi b 2 + floor(lo b / 2^30), exact */''')
    elif n == 's9':   # autocorrelation in blocks of 7 + 6 lags (fewer live registers, no spills); same sums and order
        rep("#define AC_BLOCK(NAME, L)                                                         \\\n\tstatic void NAME(const float *wx, int k, int i0, int i1, float *c)        \\",
            "#define AC_BLOCK(NAME, L, S)                                                      \\\n\tstatic void NAME(const float *wx, int k, int i0, int i1, float *c)        \\")
        rep("\t\tfor (int i = i0 < k ? k : i0; i < i1; i += 4) {                   \\",
            "\t\tfor (int i = i0 < (S) ? (S) : i0; i < i1; i += 4) {               \\")
        rep("AC_BLOCK(ac_block8, 8)\nAC_BLOCK(ac_block5, 5)", """/* lags 0..6 from the range start; lags 7..12 from sample 4 at the earliest (multiple of 4): below i = lag the products
 * are with the padding zeros (+-0, the sums unchanged), as the 8 + 5 split started lags 1..7 and 9..12 early */
AC_BLOCK(ac_block7, 7, 0)
AC_BLOCK(ac_block6, 6, 4)""")
        rep("\tac_block8(wx, 0, i0, i1, acc);\n\tac_block5(wx, 8, i0, i1, acc + 8);", "\tac_block7(wx, 0, i0, i1, acc);\n\tac_block6(wx, 7, i0, i1, acc + 7);")
    elif n == 's10':   # Levinson fully unrolled (constant indices: a[] in registers); same operations and order
        rep("\tfor (int i = 1; i <= P; i++) {\n\t\tfloat acc = R[i];", "\t_Pragma(\"GCC unroll 12\") for (int i = 1; i <= P; i++) {\n\t\tfloat acc = R[i];")
        rep("\t\tfor (int j = 1; j < i; j++) {\n\t\t\tacc -= a[j - 1] * R[i - j];", "\t\t_Pragma(\"GCC unroll 11\") for (int j = 1; j < i; j++) {\n\t\t\tacc -= a[j - 1] * R[i - j];")
        rep("\t\tfor (int j = 1, u = i - 1; j <= u; j++, u--) {", "\t\t_Pragma(\"GCC unroll 6\") for (int j = 1, u = i - 1; j <= u; j++, u--) {")
    else:
        raise SystemExit('unknown patch ' + n)
open(fn, 'w').write(s); print(out, names, 'ok')
