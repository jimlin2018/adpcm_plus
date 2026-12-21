# GCC 15.2 wrong code at -O2/-O3: IPA bit-CP treats `i0 < 8 ? 8 : i0` as the constant 8

Status: draft for a GCC Bugzilla report (component ipa, keyword wrong-code). Not submitted yet; Jim decides who submits.
Found 2026-12-21 in podmic_adpcm 0.7.2 (worked around in 0.7.3, see the end).

## Summary

GCC 15.2.0 at `-O2` and `-O3` miscompiles a static function that is called through another static function with
the argument `i0 < 8 ? 8 : i0` (a MAX_EXPR). IPA bit-wise constant propagation records the parameter of the
callee clone as "value 0x8, all low 32 bits known", that is, the constant 8, although one caller passes a
run-time value (`h->n`, 144 at run time). The loop in the clone then starts at 8 instead of 144.

- GCC 15.2.0: wrong at -O2 and -O3, correct at -Os.
- GCC 14.4.0: correct at -O2, -O3 and -Os. arm-zephyr-eabi-gcc 14.3.0 is also correct (same IPA dump check).
- clang 19.1.7: correct.
- `-fno-ipa-bit-cp` (or `-fno-ipa-cp`, or `-fno-inline-small-functions`) makes GCC 15.2 correct.
  `-fno-ipa-vrp`, `-fno-ipa-cp-clone` and `-fno-strict-aliasing` do not.
- The program has no undefined behaviour as far as we can tell: all array indices stay inside `wx[]`
  (lowest index is -7 relative to `h->wx + 8`); ASan, MSan and UBSan are clean on the original code.

## Reproducer

Also in the repo as tools/podmic/gcc15_ipacp_repro.c. Every value is a small integer, so the float sums are exact
and the result does not depend on the summation order.

```c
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
```

A shorter integer-only version (one accumulator per block, `int` instead of `float`, no inner loops) did NOT
reproduce, so the shape above (two clones of an unrolled multi-accumulator block) seems to be needed. We did not
reduce it further with cvise.

## Commands and output

x86-64, official Docker images `gcc:15.2` (gcc version 15.2.0) and `gcc:14` (gcc 14.4.0).
`-ffp-contract=off` only keeps the float code free of FMA; it is not needed to trigger the bug.

```
$ gcc -O2 -ffp-contract=off gcc15_ipacp_repro.c && ./a.out        # gcc 15.2.0
lag 8: 2041 vs 1378
lag 9: -824 vs -553
lag 10: -1641 vs -1108
lag 11: 4121 vs 2776
lag 12: -1623 vs -1095
FAIL                                                               # exit 1; -O3: same output

$ gcc -Os -ffp-contract=off gcc15_ipacp_repro.c && ./a.out        # gcc 15.2.0
PASS
$ gcc -O2 -fno-ipa-bit-cp -ffp-contract=off gcc15_ipacp_repro.c && ./a.out   # gcc 15.2.0
PASS
$ gcc -O2 -fno-ipa-cp -ffp-contract=off gcc15_ipacp_repro.c && ./a.out       # gcc 15.2.0
PASS

$ gcc -O2 -ffp-contract=off gcc15_ipacp_repro.c && ./a.out        # gcc 14.4.0 (also -O3, -Os)
PASS
$ clang -O2 -ffp-contract=off gcc15_ipacp_repro.c && ./a.out      # clang 19.1.7
PASS
```

Expected: `PASS` (lags 0-7 summed over i = 0..287, lags 8-12 over i = 8..287).
Actual with GCC 15.2 -O2/-O3: lags 8-12 are too large. The second call of `b5` sums again from i = 8 instead of
i = 144, so the products for i in [8, 144) are counted twice. Lags 0-7 (`b8`, argument passed unchanged) are
correct.

## IPA dump (`-fdump-ipa-cp-details`)

GCC 15.2.0 -O2:

```
Jump functions of caller  range:
    callsite  range -> b5 :
       param 1: CONST: 8
       param 2: PASS THROUGH: 1, op max_expr 8 (in type int)
[irange] int [8, +INF] MASK 0x7fffffff VALUE 0x0

Propagated bits info for function range/14:
 param 1: value = 0x0, mask = 0xf..f0000ffff        <- i0: low 16 bits unknown (correct)
Propagated bits info for function b5.constprop/20:
 param 1: value = 0x8, mask = 0x0
 param 2: value = 0x8, mask = 0xf..f00000000        <- i0: low 32 bits "known" = 8 (wrong)
```

For the same source, arm-zephyr-eabi-gcc 14.3.0 -O2 gives `param 2: value = 0x0, mask = 0xffff` for the clone
(low 16 bits unknown, correct). So the known-bits result for a MAX_EXPR pass-through looks wrong in GCC 15:
MAX_EXPR(x, 8), with x's low 16 bits unknown, comes out as "exactly 8".

## Related reports we looked at (none matches)

- PR 96482: IPA bit-CP lattice meet kept unknown value bits (2020, fixed long before GCC 15).
- PR 114247: wrong code from IPA-CP / IPA-SRA pass-through type conversion (GCC 14, backported).
- PR 118138 / r15-6769: IPA-CP fold-convert of values (GCC 15 timeframe; type conversions, not MAX_EXPR / bits).

We found no report about MAX_EXPR pass-through in IPA bit-CP. Before submitting, search Bugzilla again for
`ipa-cp` + `wrong-code` + `MAX_EXPR` / `bits` on 15.x and 16 trunk, and check whether trunk still fails.

## Our workaround (podmic_adpcm 0.7.3)

`ac_range` now passes `i0` unchanged and each block computes `max(i0, k)` inside itself, so there is no
arithmetic pass-through for IPA-CP to get wrong. Output is bit-identical to 0.7.2. `make check` builds and checks
the library with gcc and clang at -O2/-O3/-Os (`check-all`), so a recurrence would be caught.
