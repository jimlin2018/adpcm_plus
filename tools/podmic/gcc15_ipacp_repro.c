/* minimal gcc 15.2 -O2/-O3 wrong-code repro (podmic_adpcm 0.7.2 ac_range pattern): IPA-CP derives i0 == 8 for the b5
 * clone from "i0 < 8 ? 8 : i0" (known bits value 0x8, mask 0xf..f00000000). gcc 14 / -Os / clang: PASS.
 * gcc -O2 -ffp-contract=off gcc15_ipacp_repro.c && ./a.out   -> FAIL on gcc 15.2.0 (x86-64) */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
struct st { uint16_t n; float acc[13]; float wx[8 + 288]; };
#define BLK(NAME, L) \
static void NAME(const float *wx, int k, int i0, int i1, float *c) { \
	float acc[L]; for (int j = 0; j < L; j++) acc[j] = c[j]; \
	for (int i = i0; i < i1; i += 4) for (int s = 0; s < 4; s++) for (int j = 0; j < L; j++) \
		acc[j] += wx[i + s] * wx[i + s - k - j]; \
	for (int j = 0; j < L; j++) c[j] = acc[j]; }
BLK(b8, 8)
BLK(b5, 5)
static void range(const float *wx, int i0, int i1, float *acc)
{
	b8(wx, 0, i0, i1, acc);
	b5(wx, 8, i0 < 8 ? 8 : i0, i1, acc + 8);
}
__attribute__((noinline)) void push(struct st *h, int m)
{
	float *wx = h->wx + 8;
	if (h->n == 0) { memset(h->acc, 0, sizeof h->acc); range(wx, 0, 144, h->acc); h->n = 144; }
	range(wx, h->n, h->n + m, h->acc);
	h->n = (uint16_t)(h->n + m);
}
int main(void)
{
	static struct st h;
	for (int i = 0; i < 288; i++) h.wx[8 + i] = (float)((i * 37) % 11) - 5.0f;
	push(&h, 144);
	float ref[13] = {0};
	for (int k = 0; k < 13; k++) for (int i = (k >= 8 ? 8 : 0); i < 288; i++) ref[k] += h.wx[8 + i] * h.wx[8 + i - k];
	int bad = 0;
	for (int k = 0; k < 13; k++) if (ref[k] != h.acc[k]) { printf("lag %d: %g vs %g\n", k, h.acc[k], ref[k]); bad++; }
	printf(bad ? "FAIL\n" : "PASS\n");
	return bad != 0;
}
