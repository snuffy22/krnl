// Freestanding IEEE single precision math for shader execution (no libm)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stdint.h>

// Transcendentals evaluate in double internally (about 1e-7 relative over normal ranges).
// Rounding helpers use integer bit manipulation, so they are exact under x87 excess precision.
namespace gpu::fmath {

inline uint32_t bits(float f) {
    uint32_t u;
    __builtin_memcpy(&u, &f, 4);
    return u;
}
inline float from_bits(uint32_t u) {
    float f;
    __builtin_memcpy(&f, &u, 4);
    return f;
}
inline uint64_t dbits(double d) {
    uint64_t u;
    __builtin_memcpy(&u, &d, 8);
    return u;
}
inline double from_dbits(uint64_t u) {
    double d;
    __builtin_memcpy(&d, &u, 8);
    return d;
}

inline float inf() { return from_bits(0x7f800000u); }
inline float nan() { return from_bits(0x7fc00000u); }
inline bool isnan(float f) { return (bits(f) & 0x7fffffffu) > 0x7f800000u; }
inline bool isinf(float f) { return (bits(f) & 0x7fffffffu) == 0x7f800000u; }
inline bool isfinite(float f) { return (bits(f) & 0x7f800000u) != 0x7f800000u; }
inline float fabs(float f) { return from_bits(bits(f) & 0x7fffffffu); }
inline float copysign(float m, float s) { return from_bits((bits(m) & 0x7fffffffu) | (bits(s) & 0x80000000u)); }

// IEEE minNum / maxNum: a NaN operand yields the other operand.
inline float min(float a, float b) {
    if (isnan(a)) return b;
    if (isnan(b)) return a;
    return b < a ? b : a;
}
inline float max(float a, float b) {
    if (isnan(a)) return b;
    if (isnan(b)) return a;
    return b > a ? b : a;
}
inline float clamp(float x, float lo, float hi) { return x > lo ? (x < hi ? x : hi) : lo; } // NaN -> lo

inline float trunc(float x) {
    const uint32_t u = bits(x);
    const int32_t e = static_cast<int32_t>((u >> 23) & 0xff) - 127;
    if (e >= 23) return x; // integral, Inf or NaN
    if (e < 0) return from_bits(u & 0x80000000u);
    return from_bits(u & ~(0x007fffffu >> e));
}
inline float floor(float x) {
    const float t = trunc(x);
    return x < t ? t - 1.0f : t;
}
inline float ceil(float x) {
    const float t = trunc(x);
    return x > t ? t + 1.0f : t;
}
inline float fract(float x) {
    const float r = x - floor(x);
    return r < 1.0f ? r : from_bits(0x3f7fffffu); // largest float below 1 for tiny negative x
}
inline float round_even(float x) {
    const float a = fabs(x);
    if (!(a < 8388608.0f)) return x; // already integral, Inf or NaN
    float t = trunc(a);
    const float d = a - t;
    if (d > 0.5f || (d == 0.5f && (static_cast<uint32_t>(t) & 1u))) t += 1.0f;
    return copysign(t, x);
}
// Nearest integer, halfway cases away from zero; |x| must be below 2^31.
inline int32_t iround(float x) { return static_cast<int32_t>(x < 0.0f ? x - 0.5f : x + 0.5f); }
inline int32_t ifloor(float x) {
    const int32_t i = static_cast<int32_t>(x);
    return static_cast<float>(i) > x ? i - 1 : i;
}

// llvm.sqrt without errno (no libcall); other compilers use the builtin (sqrtss / fsqrt).
#if __has_builtin(__builtin_elementwise_sqrt)
inline float sqrt(float x) { return __builtin_elementwise_sqrt(x); }
inline double sqrt(double x) { return __builtin_elementwise_sqrt(x); }
#else
inline float sqrt(float x) { return __builtin_sqrtf(x); }
inline double sqrt(double x) { return __builtin_sqrt(x); }
#endif
inline float rsqrt(float x) { return 1.0f / sqrt(x); }

// 2^x for |x| <= 1100, result in double precision (overflow / underflow saturate to Inf / 0).
inline double exp2_d(double x) {
    if (x != x) return x;
    if (x > 1023.0) return from_dbits(0x7ff0000000000000ull);
    if (x < -1074.0) return 0.0;
    const int32_t k = static_cast<int32_t>(x < 0.0 ? x - 0.5 : x + 0.5);
    const double f = (x - k) * 0.69314718055994530942; // |f| <= ln2 / 2
    const double p =
        1.0 + f * (1.0 + f * (1.0 / 2 + f * (1.0 / 6 + f * (1.0 / 24 + f * (1.0 / 120 + f * (1.0 / 720 +
              f * (1.0 / 5040 + f * (1.0 / 40320 + f * (1.0 / 362880 + f * (1.0 / 3628800))))))))));
    if (k > -1022) return p * from_dbits(static_cast<uint64_t>(k + 1023) << 52);
    return p * from_dbits(static_cast<uint64_t>(k + 1023 + 64) << 52) * from_dbits(static_cast<uint64_t>(1023 - 64) << 52);
}

// log2(x) for finite x > 0, in double precision.
inline double log2_d(float x) {
    uint32_t u = bits(x);
    int32_t e = 0;
    if (u < 0x00800000u) { // denormal
        x *= 8388608.0f;
        u = bits(x), e = -23;
    }
    e += static_cast<int32_t>((u >> 23) & 0xff) - 127;
    double m = from_bits((u & 0x007fffffu) | 0x3f800000u);
    if (m > 1.4142135623730951) m *= 0.5, ++e;
    const double s = (m - 1.0) / (m + 1.0), s2 = s * s; // |s| <= 0.1716
    const double ln = 2.0 * s *
                      (1.0 + s2 * (1.0 / 3 + s2 * (1.0 / 5 + s2 * (1.0 / 7 + s2 * (1.0 / 9 + s2 * (1.0 / 11 +
                       s2 * (1.0 / 13 + s2 * (1.0 / 15))))))));
    return e + ln * 1.4426950408889634074;
}

inline float exp2(float x) { return static_cast<float>(exp2_d(x)); }

inline float log2(float x) {
    if (isnan(x)) return x;
    if (x < 0.0f) return nan();
    if (x == 0.0f) return -inf();
    if (isinf(x)) return x;
    return static_cast<float>(log2_d(x));
}

inline float exp(float x) { return static_cast<float>(exp2_d(static_cast<double>(x) * 1.4426950408889634074)); }
inline float log(float x) {
    if (!(x > 0.0f) || isinf(x)) return log2(x);
    return static_cast<float>(log2_d(x) * 0.69314718055994530942);
}

// GLSL pow: undefined for x < 0 (NaN here); pow(x, 0) = 1.
inline float pow(float x, float y) {
    if (y == 0.0f) return 1.0f;
    if (isnan(x) || isnan(y) || x < 0.0f) return nan();
    if (x == 0.0f) return y > 0.0f ? 0.0f : inf();
    if (isinf(x)) return y > 0.0f ? x : 0.0f;
    if (isinf(y)) return (x > 1.0f) == (y > 0.0f) ? (x == 1.0f ? 1.0f : inf()) : (x == 1.0f ? 1.0f : 0.0f);
    return static_cast<float>(exp2_d(static_cast<double>(y) * log2_d(x)));
}

namespace detail {
inline double sin_poly(double r) {
    const double r2 = r * r;
    return r * (1.0 - r2 * (1.0 / 6 - r2 * (1.0 / 120 - r2 * (1.0 / 5040 - r2 * (1.0 / 362880 -
               r2 * (1.0 / 39916800 - r2 * (1.0 / 6227020800.0)))))));
}
inline double cos_poly(double r) {
    const double r2 = r * r;
    return 1.0 - r2 * (1.0 / 2 - r2 * (1.0 / 24 - r2 * (1.0 / 720 - r2 * (1.0 / 40320 - r2 * (1.0 / 3628800 -
                 r2 * (1.0 / 479001600 - r2 * (1.0 / 87178291200.0)))))));
}
// Reduces x by multiples of pi/2 (Cody-Waite); returns the quadrant in 0..3.
inline uint32_t reduce(float x, double& r) {
    const double xd = x;
    double kd = xd * 0.63661977236758134308;
    kd = kd < 0.0 ? kd - 0.5 : kd + 0.5;
    if (kd > 1e15 || kd < -1e15) { // precision exhausted; keep the result bounded
        r = 0.0;
        return 0;
    }
    const int64_t k = static_cast<int64_t>(kd);
    const double kk = static_cast<double>(k);
    r = (xd - kk * 1.57079632673412561417e+00) - kk * 6.07710050650619224932e-11;
    return static_cast<uint32_t>(k) & 3u;
}
} // namespace detail

inline float sin(float x) {
    if (!isfinite(x)) return nan();
    double r;
    const uint32_t q = detail::reduce(x, r);
    const double v = (q & 1) ? detail::cos_poly(r) : detail::sin_poly(r);
    return static_cast<float>(q & 2 ? -v : v);
}

inline float cos(float x) {
    if (!isfinite(x)) return nan();
    double r;
    const uint32_t q = detail::reduce(x, r);
    const double v = (q & 1) ? detail::sin_poly(r) : detail::cos_poly(r);
    return static_cast<float>((q + 1) & 2 ? -v : v);
}

} // namespace gpu::fmath
