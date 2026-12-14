// Constant evaluation of straight-line shader IR ALU ops with freestanding math
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/glsl/internal.h"

namespace gpu::shader::glsl {
namespace {

double d_bits(uint64_t u) {
    double d;
    __builtin_memcpy(&d, &u, 8);
    return d;
}
uint64_t bits_d(double d) {
    uint64_t u;
    __builtin_memcpy(&u, &d, 8);
    return u;
}
bool is_nan(float x) { return x != x; }
float f_inf() { return u2f(0x7f800000u); }
float f_nan() { return u2f(0x7fc00000u); }

double d_floor(double x) {
    if (!(x > -1e15 && x < 1e15)) return x;
    const double big = 4503599627370496.0; // 2^52
    double t = x >= 0 ? (x + big) - big : -((-x + big) - big);
    if (t > x) t -= 1.0;
    return t;
}

// 2^i for integer i within the double exponent range
double pow2i(int32_t i) { return d_bits(static_cast<uint64_t>(1023 + i) << 52); }

double d_exp2(double x) {
    if (x > 200) return 1e300 * 1e300;
    if (x < -200) return 0.0;
    const double fl = d_floor(x);
    const double f = (x - fl) * 0.69314718055994530942;
    double term = 1.0, sum = 1.0;
    for (int k = 1; k < 20; ++k) term *= f / k, sum += term;
    return sum * pow2i(static_cast<int32_t>(fl));
}

double d_log2(double x) {
    uint64_t b = bits_d(x);
    int32_t e = static_cast<int32_t>((b >> 52) & 0x7ff) - 1023;
    b = (b & 0x000fffffffffffffull) | 0x3ff0000000000000ull;
    double m = d_bits(b);
    if (m > 1.41421356237309504880) m *= 0.5, ++e;
    const double z = (m - 1.0) / (m + 1.0), z2 = z * z;
    double term = z, sum = 0.0;
    for (int k = 1; k < 30; k += 2) sum += term / k, term *= z2;
    return e + 2.0 * sum * 1.44269504088896340736;
}

// sin / cos with Cody-Waite reduction by pi/2 and Taylor series on [-pi/4, pi/4]
double d_sincos(double x, bool cosine) {
    const double k = d_floor(x * 0.63661977236758134308 + 0.5);
    const double r = (x - k * 1.5707963267341256e+00) - k * 6.077100506506192e-11;
    double q = k - 4.0 * d_floor(k * 0.25);
    if (cosine) q += 1.0;
    const int quad = static_cast<int>(q) & 3;
    const double r2 = r * r;
    double s = 0, c = 0, term = r;
    for (int n = 1; n < 20; n += 2) s += term, term *= -r2 / ((n + 1) * (n + 2));
    term = 1.0;
    for (int n = 0; n < 20; n += 2) c += term, term *= -r2 / ((n + 1) * (n + 2));
    switch (quad) {
    case 0: return s;
    case 1: return c;
    case 2: return -s;
    default: return -c;
    }
}

int32_t f2i_sat(float x) {
    if (is_nan(x)) return 0;
    if (x >= 2147483647.0f) return INT32_MAX;
    if (x <= -2147483648.0f) return INT32_MIN;
    return static_cast<int32_t>(x);
}
uint32_t f2u_sat(float x) {
    if (is_nan(x) || x <= 0.0f) return 0;
    if (x >= 4294967295.0f) return 0xffffffffu;
    if (x >= 2147483648.0f) return static_cast<uint32_t>(static_cast<int32_t>(x - 2147483648.0f)) + 0x80000000u;
    return static_cast<uint32_t>(static_cast<int32_t>(x));
}
float u2f_(uint32_t u) {
    if (u < 0x80000000u) return static_cast<float>(static_cast<int32_t>(u));
    return static_cast<float>(static_cast<int32_t>((u >> 1) | (u & 1))) * 2.0f;
}

float f_round_even(float x) {
    if (is_nan(x) || x >= 8388608.0f || x <= -8388608.0f) return x;
    float r = fm_floor(x + 0.5f);
    if (r - x == 0.5f) {
        const int32_t i = static_cast<int32_t>(r);
        if (i & 1) r -= 1.0f;
    }
    return r == 0.0f ? (x < 0 ? -0.0f : 0.0f) : r;
}

float f_trunc(float x) {
    if (is_nan(x) || x >= 8388608.0f || x <= -8388608.0f || x == 0.0f) return x;
    const float t = static_cast<float>(static_cast<int32_t>(x));
    return t == 0.0f && x < 0 ? -0.0f : t;
}

} // namespace

float fm_floor(float x) {
    if (is_nan(x) || x >= 8388608.0f || x <= -8388608.0f || x == 0.0f) return x;
    float t = static_cast<float>(static_cast<int32_t>(x));
    if (t > x) t -= 1.0f;
    return t == 0.0f && x < 0 ? -0.0f : t;
}
float fm_sin(float x) { return is_nan(x) || x - x != 0.0f ? f_nan() : static_cast<float>(d_sincos(x, false)); }
float fm_cos(float x) { return is_nan(x) || x - x != 0.0f ? f_nan() : static_cast<float>(d_sincos(x, true)); }
float fm_exp2(float x) {
    if (is_nan(x)) return x;
    return static_cast<float>(d_exp2(x));
}
float fm_log2(float x) {
    if (is_nan(x) || x < 0.0f) return f_nan();
    if (x == 0.0f) return -f_inf();
    if (x == f_inf()) return x;
    return static_cast<float>(d_log2(x));
}
float fm_sqrt(float x) {
    if (is_nan(x) || x < 0.0f) return f_nan();
    if (x == 0.0f || x == f_inf()) return x;
    double g = d_bits((bits_d(x) >> 1) + 0x1ff8000000000000ull);
    for (int i = 0; i < 8; ++i) g = 0.5 * (g + x / g);
    return static_cast<float>(g);
}
float fm_pow(float x, float y) {
    if (y == 0.0f) return 1.0f;
    if (is_nan(x) || is_nan(y)) return f_nan();
    if (x == 0.0f) return y > 0.0f ? 0.0f : f_inf();
    double ax = x < 0 ? -x : x;
    double r = d_exp2(y * d_log2(ax));
    if (x < 0) {
        if (fm_floor(y) != y) return f_nan();
        const double half = d_floor(y * 0.5);
        if (half * 2.0 != y) r = -r;
    }
    return static_cast<float>(r);
}

bool eval_alu(const Inst& in, const uint32_t s[3][4], uint32_t out[4]) {
    auto F = [&](int i, int c) { return u2f(s[i][c]); };
    auto I = [&](int i, int c) { return static_cast<int32_t>(s[i][c]); };
    auto U = [&](int i, int c) { return s[i][c]; };
    auto B = [](bool b) { return b ? 0xffffffffu : 0u; };
    const Op op = in.op;
    if (op == Op::kDp2 || op == Op::kDp3 || op == Op::kDp4) {
        const int n = op == Op::kDp2 ? 2 : op == Op::kDp3 ? 3 : 4;
        float acc = F(0, 0) * F(1, 0);
        for (int c = 1; c < n; ++c) acc += F(0, c) * F(1, c);
        for (int c = 0; c < 4; ++c) out[c] = f2u(acc);
    } else {
        for (int c = 0; c < 4; ++c) {
            uint32_t r = 0;
            switch (op) {
            case Op::kMov: r = U(0, c); break;
            case Op::kSel: r = U(0, c) ? U(1, c) : U(2, c); break;
            case Op::kAdd: r = f2u(F(0, c) + F(1, c)); break;
            case Op::kMul: r = f2u(F(0, c) * F(1, c)); break;
            case Op::kMad: r = f2u(F(0, c) * F(1, c) + F(2, c)); break;
            case Op::kDiv: r = f2u(F(0, c) / F(1, c)); break;
            case Op::kMin: r = f2u(F(1, c) < F(0, c) || is_nan(F(0, c)) ? F(1, c) : F(0, c)); break;
            case Op::kMax: r = f2u(F(1, c) > F(0, c) || is_nan(F(0, c)) ? F(1, c) : F(0, c)); break;
            case Op::kRcp: r = f2u(1.0f / F(0, c)); break;
            case Op::kRsq: r = f2u(1.0f / fm_sqrt(F(0, c))); break;
            case Op::kSqrt: r = f2u(fm_sqrt(F(0, c))); break;
            case Op::kExp2: r = f2u(fm_exp2(F(0, c))); break;
            case Op::kLog2: r = f2u(fm_log2(F(0, c))); break;
            case Op::kPow: r = f2u(fm_pow(F(0, c), F(1, c))); break;
            case Op::kSin: r = f2u(fm_sin(F(0, c))); break;
            case Op::kCos: r = f2u(fm_cos(F(0, c))); break;
            case Op::kFloor: r = f2u(fm_floor(F(0, c))); break;
            case Op::kCeil: r = f2u(-fm_floor(-F(0, c))); break;
            case Op::kFract: r = f2u(F(0, c) - fm_floor(F(0, c))); break;
            case Op::kTrunc: r = f2u(f_trunc(F(0, c))); break;
            case Op::kRound: r = f2u(f_round_even(F(0, c))); break;
            case Op::kSign: r = f2u(F(0, c) > 0 ? 1.0f : F(0, c) < 0 ? -1.0f : 0.0f); break;
            case Op::kSlt: r = B(F(0, c) < F(1, c)); break;
            case Op::kSle: r = B(F(0, c) <= F(1, c)); break;
            case Op::kSeq: r = B(F(0, c) == F(1, c)); break;
            case Op::kSne: r = B(F(0, c) != F(1, c)); break;
            case Op::kSge: r = B(F(0, c) >= F(1, c)); break;
            case Op::kSgt: r = B(F(0, c) > F(1, c)); break;
            case Op::kIAdd: r = U(0, c) + U(1, c); break;
            case Op::kISub: r = U(0, c) - U(1, c); break;
            case Op::kIMul: r = U(0, c) * U(1, c); break;
            case Op::kINeg: r = 0u - U(0, c); break;
            case Op::kIAbs: r = I(0, c) < 0 ? 0u - U(0, c) : U(0, c); break;
            case Op::kIMin: r = static_cast<uint32_t>(I(0, c) < I(1, c) ? I(0, c) : I(1, c)); break;
            case Op::kIMax: r = static_cast<uint32_t>(I(0, c) > I(1, c) ? I(0, c) : I(1, c)); break;
            case Op::kUMin: r = U(0, c) < U(1, c) ? U(0, c) : U(1, c); break;
            case Op::kUMax: r = U(0, c) > U(1, c) ? U(0, c) : U(1, c); break;
            case Op::kIDiv:
            case Op::kIMod: {
                const int32_t a = I(0, c), b = I(1, c);
                if (!b) r = 0;
                else if (a == INT32_MIN && b == -1) r = op == Op::kIDiv ? U(0, c) : 0;
                else r = static_cast<uint32_t>(op == Op::kIDiv ? a / b : a % b);
                break;
            }
            case Op::kUDiv: r = U(1, c) ? U(0, c) / U(1, c) : 0; break;
            case Op::kUMod: r = U(1, c) ? U(0, c) % U(1, c) : 0; break;
            case Op::kShl: r = U(0, c) << (U(1, c) & 31); break;
            case Op::kIShr: r = static_cast<uint32_t>(I(0, c) >> (U(1, c) & 31)); break;
            case Op::kUShr: r = U(0, c) >> (U(1, c) & 31); break;
            case Op::kAnd: r = U(0, c) & U(1, c); break;
            case Op::kOr: r = U(0, c) | U(1, c); break;
            case Op::kXor: r = U(0, c) ^ U(1, c); break;
            case Op::kNot: r = ~U(0, c); break;
            case Op::kILt: r = B(I(0, c) < I(1, c)); break;
            case Op::kIGe: r = B(I(0, c) >= I(1, c)); break;
            case Op::kIEq: r = B(U(0, c) == U(1, c)); break;
            case Op::kINe: r = B(U(0, c) != U(1, c)); break;
            case Op::kULt: r = B(U(0, c) < U(1, c)); break;
            case Op::kUGe: r = B(U(0, c) >= U(1, c)); break;
            case Op::kI2F: r = f2u(static_cast<float>(I(0, c))); break;
            case Op::kU2F: r = f2u(u2f_(U(0, c))); break;
            case Op::kF2I: r = static_cast<uint32_t>(f2i_sat(F(0, c))); break;
            case Op::kF2U: r = f2u_sat(F(0, c)); break;
            default: return false;
            }
            out[c] = r;
        }
    }
    if (in.dst.sat && op_info(op).cls == OpClass::kF)
        for (int c = 0; c < 4; ++c) {
            const float f = u2f(out[c]);
            out[c] = f2u(f > 0.0f ? (f < 1.0f ? f : 1.0f) : 0.0f);
        }
    return true;
}

} // namespace gpu::shader::glsl
