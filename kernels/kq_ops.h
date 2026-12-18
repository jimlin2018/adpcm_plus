/*
 * kq_ops.h - fixed-point primitives for the ADPCM kernels (our own code).
 *
 * Every primitive has two implementations:
 *   ARM path : Cortex-M33 DSP instruction (inline asm), used when the compiler
 *              targets an Armv8-M core with the DSP extension (__ARM_FEATURE_DSP)
 *              and KQ_FORCE_C is not defined;
 *   C path   : portable C twin with exactly the same result (bit-exact),
 *              used on the PC and on the target when KQ_FORCE_C is defined.
 * KQ_ARM tells which one is compiled.
 *
 * Conventions (both paths): two's complement, arithmetic right shift of signed
 * values (GCC/Clang behaviour), 64-bit accumulators wrap modulo 2^64 like the
 * hardware (the C twins compute in uint64_t to avoid signed overflow UB).
 */
#ifndef KQ_OPS_H
#define KQ_OPS_H

#include <stdint.h>
#include <string.h>

#if defined(__ARM_FEATURE_DSP) && !defined(KQ_FORCE_C)
#define KQ_ARM 1
#else
#define KQ_ARM 0
#endif

#define KQ_INLINE static inline __attribute__((always_inline))

/* ---------------------------------------------------------------- QADD / QSUB */
/* saturating 32-bit add / subtract */
KQ_INLINE int32_t kq_qadd_c(int32_t a, int32_t b)
{
    int64_t s = (int64_t)a + b;
    return s > INT32_MAX ? INT32_MAX : s < INT32_MIN ? INT32_MIN : (int32_t)s;
}
KQ_INLINE int32_t kq_qsub_c(int32_t a, int32_t b)
{
    int64_t s = (int64_t)a - b;
    return s > INT32_MAX ? INT32_MAX : s < INT32_MIN ? INT32_MIN : (int32_t)s;
}

/* ---------------------------------------------------------------- SSAT */
/* saturate a signed value to n bits (1..32), n a compile-time constant */
KQ_INLINE int32_t kq_ssat_c(int32_t x, int n)
{
    if (n >= 32) {
        return x;
    }
    int32_t hi = (int32_t)((1u << (n - 1)) - 1u), lo = -hi - 1;
    return x > hi ? hi : x < lo ? lo : x;
}

/* ---------------------------------------------------------------- CLZ */
/* count leading zeros, clz(0) = 32 (like the CLZ instruction) */
KQ_INLINE int kq_clz_c(uint32_t x)
{
    return x ? __builtin_clz(x) : 32;
}

/* ---------------------------------------------------------------- SMULL / SMLAL */
KQ_INLINE int64_t kq_smull_c(int32_t a, int32_t b)
{
    return (int64_t)a * b;
}
KQ_INLINE int64_t kq_smlal_c(int64_t acc, int32_t a, int32_t b)
{
    return (int64_t)((uint64_t)acc + (uint64_t)((int64_t)a * b));
}

/* ---------------------------------------------------------------- SMLALD */
/* acc += lo16(x)*lo16(y) + hi16(x)*hi16(y) (dual signed 16x16, 64-bit accumulate) */
KQ_INLINE int64_t kq_smlald_c(int64_t acc, uint32_t x, uint32_t y)
{
    int32_t p = (int32_t)(int16_t)x * (int16_t)y;
    int32_t q = (int32_t)(int16_t)(x >> 16) * (int16_t)(y >> 16);
    return (int64_t)((uint64_t)acc + (uint64_t)((int64_t)p + q));
}

/* ---------------------------------------------------------------- SMMULR */
/* (a*b + 2^31) >> 32: Q31 x Q31 -> Q31 rounded, high word (Q31*Q31 gives Q62, >>32 = Q30!) */
KQ_INLINE int32_t kq_smmulr_c(int32_t a, int32_t b)
{
    return (int32_t)(((int64_t)a * b + 0x80000000ll) >> 32);
}

/* ---------------------------------------------------------------- SMULWB */
/* (a * lo16(b)) >> 16: Q31 x Q15 -> Q30 (window multiply) */
KQ_INLINE int32_t kq_smulwb_c(int32_t a, int32_t b)
{
    return (int32_t)(((int64_t)a * (int16_t)b) >> 16);
}

/* ---------------------------------------------------------------- 64 -> 32 with shift */
/* saturate(acc >> 27) to int32: Q27 coef x Q31 data (Q58) -> Q31 */
KQ_INLINE int32_t kq_sat_shr27_c(int64_t acc)
{
    int64_t v = acc >> 27;
    return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : (int32_t)v;
}

#if KQ_ARM
KQ_INLINE int32_t kq_qadd(int32_t a, int32_t b)
{
    int32_t r;
    __asm__("qadd %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
    return r;
}
KQ_INLINE int32_t kq_qsub(int32_t a, int32_t b)
{
    int32_t r;
    __asm__("qsub %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
    return r;
}
#define KQ_SSAT(x, n) ({ int32_t r_; __asm__("ssat %0, %1, %2" : "=r"(r_) : "I"(n), "r"((int32_t)(x))); r_; })
KQ_INLINE int kq_clz(uint32_t x)
{
    uint32_t r;
    __asm__("clz %0, %1" : "=r"(r) : "r"(x));
    return (int)r;
}
KQ_INLINE int64_t kq_smull(int32_t a, int32_t b)
{
    int64_t r;
    __asm__("smull %Q0, %R0, %1, %2" : "=&r"(r) : "r"(a), "r"(b));
    return r;
}
KQ_INLINE int64_t kq_smlal(int64_t acc, int32_t a, int32_t b)
{
    __asm__("smlal %Q0, %R0, %1, %2" : "+r"(acc) : "r"(a), "r"(b));
    return acc;
}
KQ_INLINE int64_t kq_smlald(int64_t acc, uint32_t x, uint32_t y)
{
    __asm__("smlald %Q0, %R0, %1, %2" : "+r"(acc) : "r"(x), "r"(y));
    return acc;
}
KQ_INLINE int32_t kq_smmulr(int32_t a, int32_t b)
{
    int32_t r;
    __asm__("smmulr %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
    return r;
}
KQ_INLINE int32_t kq_smulwb(int32_t a, int32_t b)
{
    int32_t r;
    __asm__("smulwb %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
    return r;
}
/* the result fits int32 iff hi word fits 27 bits: SSAT #27 on the hi word tests it */
KQ_INLINE int32_t kq_sat_shr27(int64_t acc)
{
    int32_t hi = (int32_t)(acc >> 32);
    uint32_t lo = (uint32_t)acc;
    if (KQ_SSAT(hi, 27) != hi) {
        return hi < 0 ? INT32_MIN : INT32_MAX;
    }
    return (int32_t)(((uint32_t)hi << 5) | (lo >> 27));
}
#else
#define kq_qadd kq_qadd_c
#define kq_qsub kq_qsub_c
#define KQ_SSAT(x, n) kq_ssat_c((x), (n))
#define kq_clz kq_clz_c
#define kq_smull kq_smull_c
#define kq_smlal kq_smlal_c
#define kq_smlald kq_smlald_c
#define kq_smmulr kq_smmulr_c
#define kq_sat_shr27 kq_sat_shr27_c
#define kq_smulwb kq_smulwb_c
#endif

/* unaligned 2 x int16 load (LDR on M33, unaligned access allowed) */
KQ_INLINE uint32_t kq_ld2(const int16_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* leading redundant sign bits of a 64-bit value (0..63), 63 for 0 / -1 */
KQ_INLINE int kq_norm64(int64_t v)
{
    uint64_t u = (uint64_t)(v ^ (v >> 63));
    uint32_t hi = (uint32_t)(u >> 32), lo = (uint32_t)u;
    int n = hi ? kq_clz(hi) : 32 + kq_clz(lo);
    return n - 1;
}

#endif
