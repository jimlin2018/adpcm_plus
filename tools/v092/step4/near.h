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
