/* micro benchmarks: M33 FPU latency / throughput and load cost, cycles per inner step */
#include <stdint.h>
#include <cmsis_core.h>
void bp_print(const char *fmt, ...);
unsigned bp_irq_off(void);
void bp_irq_on(unsigned key);

volatile float sink;

__attribute__((noipa)) static float dep_chain(float x, float k, int n)
{   /* x = x * k + k: dependent mul -> add */
	for (int i = 0; i < n; i++) { x = x * k; x = x + k; }
	return x;
}
__attribute__((noipa)) static float dep_add(float x, float k, int n)
{
	for (int i = 0; i < n; i++) { x = x + k; x = x + k; x = x + k; x = x + k; }
	return x;
}
__attribute__((noipa)) static float ind_add(float k, int n)
{
	float a = 0, b = 0, c = 0, d = 0;
	for (int i = 0; i < n; i++) { a = a + k; b = b + k; c = c + k; d = d + k; }
	return a + b + c + d;
}
__attribute__((noipa)) static float dot(const float *a, const float *b, int n)
{
	float s = 0;
	for (int i = 0; i < n; i++) s += a[i] * b[i];
	return s;
}
__attribute__((noipa)) static float dot4(const float *a, const float *b, int n)
{
	float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
	for (int i = 0; i < n; i += 4) { s0 += a[i] * b[i]; s1 += a[i+1] * b[i+1]; s2 += a[i+2] * b[i+2]; s3 += a[i+3] * b[i+3]; }
	return s0 + s1 + s2 + s3;
}
__attribute__((noipa)) static float dep_fma(float x, float k, int n)
{
	for (int i = 0; i < n; i++) { x = __builtin_fmaf(x, k, k); x = __builtin_fmaf(x, k, k); }
	return x;
}
__attribute__((noipa)) static float ind_fma(float k, int n)
{
	float a = 0, b = 0, c = 0, d = 0;
	for (int i = 0; i < n; i++) { a = __builtin_fmaf(a, k, k); b = __builtin_fmaf(b, k, k); c = __builtin_fmaf(c, k, k); d = __builtin_fmaf(d, k, k); }
	return a + b + c + d;
}
__attribute__((noipa)) static float ind_muladd(float k, int n)
{
	float a = 0, b = 0, c = 0, d = 0;
	for (int i = 0; i < n; i++) { a = a * k + k; b = b * k + k; c = c * k + k; d = d * k + k; }
	return a + b + c + d;
}
__attribute__((noipa)) static float dot4f(const float *a, const float *b, int n)
{
	float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
	for (int i = 0; i < n; i += 4) { s0 = __builtin_fmaf(a[i], b[i], s0); s1 = __builtin_fmaf(a[i+1], b[i+1], s1);
		s2 = __builtin_fmaf(a[i+2], b[i+2], s2); s3 = __builtin_fmaf(a[i+3], b[i+3], s3); }
	return s0 + s1 + s2 + s3;
}
__attribute__((noipa)) static int32_t idot(const int32_t *a, const int32_t *b, int n)
{
	int64_t s = 0;
	for (int i = 0; i < n; i++) s += (int64_t)a[i] * b[i];
	return (int32_t)(s >> 31);
}

#define T(expr, steps, name) do { unsigned key = bp_irq_off(); uint32_t c0 = DWT->CYCCNT; sink = (expr); \
	uint32_t c1 = DWT->CYCCNT; bp_irq_on(key); bp_print("BENCH,micro,%s,%s,cyc_x100_per_step=%u\n", tag, name, \
	(unsigned)((c1 - c0) * 100u / (steps))); } while (0)

void pmicro_run_tag(const char *tag);
void pmicro_run(void)
{
	pmicro_run_tag("ram");
}

void pmicro_run_tag(const char *tag)
{
	float arr_a[1200], arr_b[1200];   /* on the calling thread's stack */

	for (int i = 0; i < 1200; i++) { arr_a[i] = (float)i * 0.001f; arr_b[i] = 1.0f - (float)i * 0.0005f; }
	for (int r = 0; r < 2; r++) {
		T(dep_chain(1.0f, 0.999f, 1000), 2000, "dep_mul_add_per_op");
		T(dep_add(1.0f, 0.5f, 1000), 4000, "dep_add_per_op");
		T(ind_add(0.5f, 1000), 4000, "indep4_add_per_op");
		T(dot(arr_a, arr_b, 1200), 1200, "dot_per_mac");
		T(dot4(arr_a, arr_b, 1200), 1200, "dot4_per_mac");
		T(dep_fma(1.0f, 0.999f, 1000), 2000, "dep_fma_per_op");
		T(ind_fma(0.5f, 1000), 4000, "indep4_fma_per_op");
		T(ind_muladd(0.5f, 1000), 4000, "indep4_mul+add_per_pair");
		T(dot4f(arr_a, arr_b, 1200), 1200, "dot4_fma_per_mac");
		T((float)idot((const int32_t *)arr_a, (const int32_t *)arr_b, 1200), 1200, "int64_smlal_per_mac");
	}
}
