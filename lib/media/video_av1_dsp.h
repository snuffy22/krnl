// AV1 sample processing: inverse transforms, intra prediction, loop filter, CDEF, upscaling, loop restoration
// and film grain (AV1 Bitstream & Decoding Process Specification, sections 7.11 to 7.18)
// Copyright (C) 2026-2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "media/video_av1_tables.h"
#include "media/video_vp9_dsp.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpsabi" // the vector functions are all inline
#endif

#define AV1_INLINE inline __attribute__((always_inline))
#define AV1_INLINE_LAMBDA __attribute__((always_inline))

namespace media::av1_detail {

// Samples of all bit depths are stored with 16 bits
using Px = uint16_t;

using vp9_detail::I16x4;
using vp9_detail::I16x8;
using vp9_detail::I32x4;
using vp9_detail::U16x8;
using vp9_detail::absdiff;
using vp9_detail::brev;
using vp9_detail::load;
using vp9_detail::madd;
using vp9_detail::narrow;
using vp9_detail::select;
using vp9_detail::splat;
using vp9_detail::splat32;
using vp9_detail::store;
using vp9_detail::transpose8;
using vp9_detail::unroll;
using vp9_detail::vclip;
using vp9_detail::vmax;
using vp9_detail::vmin;
using vp9_detail::zip_hi;
using vp9_detail::zip_lo;
typedef uint32_t U32x4 __attribute__((vector_size(16)));

enum BlockSize : uint8_t {
    BLOCK_4X4, BLOCK_4X8, BLOCK_8X4, BLOCK_8X8, BLOCK_8X16, BLOCK_16X8, BLOCK_16X16, BLOCK_16X32, BLOCK_32X16,
    BLOCK_32X32, BLOCK_32X64, BLOCK_64X32, BLOCK_64X64, BLOCK_64X128, BLOCK_128X64, BLOCK_128X128, BLOCK_4X16,
    BLOCK_16X4, BLOCK_8X32, BLOCK_32X8, BLOCK_16X64, BLOCK_64X16, BLOCK_SIZES, BLOCK_INVALID = BLOCK_SIZES,
};
enum TxSize : uint8_t {
    TX_4X4, TX_8X8, TX_16X16, TX_32X32, TX_64X64, TX_4X8, TX_8X4, TX_8X16, TX_16X8, TX_16X32, TX_32X16, TX_32X64,
    TX_64X32, TX_4X16, TX_16X4, TX_8X32, TX_32X8, TX_16X64, TX_64X16, TX_SIZES_ALL,
};
// The first name is the transform of the columns
enum TxType : uint8_t {
    DCT_DCT, ADST_DCT, DCT_ADST, ADST_ADST, FLIPADST_DCT, DCT_FLIPADST, FLIPADST_FLIPADST, ADST_FLIPADST,
    FLIPADST_ADST, IDTX, V_DCT, H_DCT, V_ADST, H_ADST, V_FLIPADST, H_FLIPADST, TX_TYPES,
};
enum PredictionMode : uint8_t {
    DC_PRED, V_PRED, H_PRED, D45_PRED, D135_PRED, D113_PRED, D157_PRED, D203_PRED, D67_PRED, SMOOTH_PRED,
    SMOOTH_V_PRED, SMOOTH_H_PRED, PAETH_PRED, UV_CFL_PRED,
};

AV1_INLINE int floor_log2(uint32_t v) { return v ? 31 - __builtin_clz(v) : 0; }
AV1_INLINE int round2(int v, int n) { return n ? (v + (1 << (n - 1))) >> n : v; }
AV1_INLINE int clip_px(int v, int max) { return v < 0 ? 0 : (v > max ? max : v); }

AV1_INLINE I16x8 load4(const void* p) {
    const I16x4 h = load<I16x4>(p);
    return __builtin_shufflevector(h, I16x4{}, 0, 1, 2, 3, 4, 5, 6, 7);
}
AV1_INLINE void store4(void* p, I16x8 v) { store(p, __builtin_shufflevector(v, v, 0, 1, 2, 3)); }
AV1_INLINE void store_n(Px* p, I16x8 v, int n) { n >= 8 ? store(p, v) : store4(p, v); }

// ============================================================================
// Inverse transforms (section 7.13), written once for 8 lanes of int16 and for 4 lanes of int32
// ============================================================================

AV1_INLINE I16x8 add_sat(I16x8 a, I16x8 b) {
#if defined(__SSE2__) && !defined(__clang__)
    typedef short V8hi __attribute__((vector_size(16)));
    return reinterpret_cast<I16x8>(__builtin_ia32_paddsw128(reinterpret_cast<V8hi>(a), reinterpret_cast<V8hi>(b)));
#else
    const I16x8 r = reinterpret_cast<I16x8>(reinterpret_cast<U16x8>(a) + reinterpret_cast<U16x8>(b));
    return select((~(a ^ b) & (a ^ r)) >> 15, (a >> 15) ^ splat(32767), r);
#endif
}
AV1_INLINE I16x8 sub_sat(I16x8 a, I16x8 b) {
#if defined(__SSE2__) && !defined(__clang__)
    typedef short V8hi __attribute__((vector_size(16)));
    return reinterpret_cast<I16x8>(__builtin_ia32_psubsw128(reinterpret_cast<V8hi>(a), reinterpret_cast<V8hi>(b)));
#else
    const I16x8 r = reinterpret_cast<I16x8>(reinterpret_cast<U16x8>(a) - reinterpret_cast<U16x8>(b));
    return select(((a ^ b) & (a ^ r)) >> 15, (a >> 15) ^ splat(32767), r);
#endif
}

constexpr int cos128(int angle) {
    const int a = angle & 255;
    if (a <= 64) return tab::cos128_lookup[a];
    if (a <= 128) return -tab::cos128_lookup[128 - a];
    if (a <= 192) return -tab::cos128_lookup[a - 128];
    return tab::cos128_lookup[256 - a];
}
constexpr int sin128(int angle) { return cos128(angle - 64); }

// The range of 16 bits is the one of the columns up to 10 bit samples, and of the rows with 8 bits
struct Lanes16 {
    using V = I16x8;
    static constexpr int kLanes = 8;
    AV1_INLINE V add(V a, V b) const { return add_sat(a, b); }
    AV1_INLINE V sub(V a, V b) const { return sub_sat(a, b); }
    AV1_INLINE V neg(V a) const { return sub_sat(V{}, a); }
    // Round2(a * ca + b * cb, 12)
    template<int ca, int cb> AV1_INLINE V mul2(V a, V b) const {
        constexpr int16_t x = static_cast<int16_t>(ca), y = static_cast<int16_t>(cb);
        const V c{x, y, x, y, x, y, x, y};
        const I32x4 r = splat32(2048);
        return narrow((madd(zip_lo(a, b), c) + r) >> 12, (madd(zip_hi(a, b), c) + r) >> 12);
    }
    template<int ca, int cb, int cc, int cd> AV1_INLINE V mul4(V a, V b, V c, V d) const {
        constexpr int16_t w = static_cast<int16_t>(ca), x = static_cast<int16_t>(cb), y = static_cast<int16_t>(cc),
                          z = static_cast<int16_t>(cd);
        const V e{w, x, w, x, w, x, w, x}, f{y, z, y, z, y, z, y, z};
        const I32x4 r = splat32(2048);
        return narrow((madd(zip_lo(a, b), e) + madd(zip_lo(c, d), f) + r) >> 12,
                      (madd(zip_hi(a, b), e) + madd(zip_hi(c, d), f) + r) >> 12);
    }
    AV1_INLINE V twice(V a) const { return add_sat(a, a); }
    // The sum a + (1 << (n - 1)) could leave the lane
    static AV1_INLINE V shift_round(V a, int n) { return n ? (a >> n) + ((a >> (n - 1)) & 1) : a; }
};

// Products that overflow appear in damaged streams only
struct Lanes32 {
    using V = I32x4;
    static constexpr int kLanes = 4;
    V lo, hi;
    explicit Lanes32(int range) : lo(splat32(-(1 << (range - 1)))), hi(splat32((1 << (range - 1)) - 1)) {}
    static AV1_INLINE V wadd(V a, V b) { return reinterpret_cast<V>(reinterpret_cast<U32x4>(a) + reinterpret_cast<U32x4>(b)); }
    static AV1_INLINE V wsub(V a, V b) { return reinterpret_cast<V>(reinterpret_cast<U32x4>(a) - reinterpret_cast<U32x4>(b)); }
    static AV1_INLINE V wmul(V a, int c) { return reinterpret_cast<V>(reinterpret_cast<U32x4>(a) * static_cast<uint32_t>(c)); }
    AV1_INLINE V clip(V a) const {
        a = a < lo ? lo : a;
        return a > hi ? hi : a;
    }
    AV1_INLINE V add(V a, V b) const { return clip(wadd(a, b)); }
    AV1_INLINE V sub(V a, V b) const { return clip(wsub(a, b)); }
    AV1_INLINE V neg(V a) const { return wsub(V{}, a); }
    template<int ca, int cb> AV1_INLINE V mul2(V a, V b) const {
        return wadd(wadd(wmul(a, ca), wmul(b, cb)), splat32(2048)) >> 12;
    }
    template<int ca, int cb, int cc, int cd> AV1_INLINE V mul4(V a, V b, V c, V d) const {
        return wadd(wadd(wadd(wmul(a, ca), wmul(b, cb)), wadd(wmul(c, cc), wmul(d, cd))), splat32(2048)) >> 12;
    }
    AV1_INLINE V twice(V a) const { return wadd(a, a); }
    // The sum a + (1 << (n - 1)) could leave the lane
    static AV1_INLINE V shift_round(V a, int n) { return n ? (a >> n) + ((a >> (n - 1)) & 1) : a; }
};

template<class L> struct Transform {
    using V = typename L::V;

    // Section 7.13.2.1
    template<int a, int b, int angle, int flip> static AV1_INLINE void B(const L& l, V* T) {
        constexpr int c = cos128(angle), s = sin128(angle);
        const V x = l.template mul2<c, -s>(T[a], T[b]);
        const V y = l.template mul2<s, c>(T[a], T[b]);
        T[a] = flip ? y : x;
        T[b] = flip ? x : y;
    }
    template<int a, int b, int flip> static AV1_INLINE void H(const L& l, V* T) {
        constexpr int p = flip ? b : a, q = flip ? a : b;
        const V x = T[p], y = T[q];
        T[p] = l.add(x, y);
        T[q] = l.sub(x, y);
    }

    // Section 7.13.2.3, with the numbers of its steps
    template<int n> static void dct(const L& l, V* out) {
        V T[1 << n];
        unroll<(1 << n)>([&](auto i) AV1_INLINE_LAMBDA { T[i.v] = out[brev(n, i.v)]; });
#define AV1_EACH(count, ...) unroll<(count)>([&](auto i_) AV1_INLINE_LAMBDA { constexpr int i = i_.v; __VA_ARGS__; })
#define AV1_EACH2(ci, cj, ...) \
    unroll<(ci) * (cj)>([&](auto k_) AV1_INLINE_LAMBDA { constexpr int i = k_.v / (cj), j = k_.v % (cj); __VA_ARGS__; })
        if constexpr (n == 6) AV1_EACH(16, B<32 + i, 63 - i, 63 - 4 * brev(4, i), 0>(l, T));               // 2
        if constexpr (n >= 5) AV1_EACH(8, B<16 + i, 31 - i, 6 + (brev(3, 7 - i) << 3), 0>(l, T));          // 3
        if constexpr (n == 6) AV1_EACH(16, H<32 + i * 2, 33 + i * 2, (i & 1)>(l, T));                      // 4
        if constexpr (n >= 4) AV1_EACH(4, B<8 + i, 15 - i, 12 + (brev(2, 3 - i) << 4), 0>(l, T));          // 5
        if constexpr (n >= 5) AV1_EACH(8, H<16 + 2 * i, 17 + 2 * i, (i & 1)>(l, T));                       // 6
        if constexpr (n == 6)                                                                              // 7
            AV1_EACH2(4, 2, B<62 - i * 4 - j, 33 + i * 4 + j, 60 - 16 * brev(2, i) + 64 * j, 1>(l, T));
        if constexpr (n >= 3) AV1_EACH(2, B<4 + i, 7 - i, 56 - 32 * i, 0>(l, T));                          // 8
        if constexpr (n >= 4) AV1_EACH(4, H<8 + 2 * i, 9 + 2 * i, (i & 1)>(l, T));                         // 9
        if constexpr (n >= 5)                                                                              // 10
            AV1_EACH2(2, 2, B<30 - 4 * i - j, 17 + 4 * i + j, 24 + (j << 6) + ((1 - i) << 5), 1>(l, T));
        if constexpr (n == 6) AV1_EACH2(8, 2, H<32 + i * 4 + j, 35 + i * 4 - j, (i & 1)>(l, T));           // 11
        AV1_EACH(2, B<2 * i, 2 * i + 1, 32 + 16 * i, 1 - i>(l, T));                                        // 12
        if constexpr (n >= 3) AV1_EACH(2, H<4 + 2 * i, 5 + 2 * i, i>(l, T));                               // 13
        if constexpr (n >= 4) AV1_EACH(2, B<14 - i, 9 + i, 48 + 64 * i, 1>(l, T));                         // 14
        if constexpr (n >= 5) AV1_EACH2(4, 2, H<16 + 4 * i + j, 19 + 4 * i - j, (i & 1)>(l, T));           // 15
        if constexpr (n == 6)                                                                              // 16
            AV1_EACH2(2, 4, B<61 - i * 8 - j, 34 + i * 8 + j, 56 - i * 32 + (j >> 1) * 64, 1>(l, T));
        AV1_EACH(2, H<i, 3 - i, 0>(l, T));                                                                 // 17
        if constexpr (n >= 3) B<6, 5, 32, 1>(l, T);                                                        // 18
        if constexpr (n >= 4) AV1_EACH2(2, 2, H<8 + 4 * i + j, 11 + 4 * i - j, i>(l, T));                  // 19
        if constexpr (n >= 5) AV1_EACH(4, B<29 - i, 18 + i, 48 + (i >> 1) * 64, 1>(l, T));                 // 20
        if constexpr (n == 6) AV1_EACH2(4, 4, H<32 + 8 * i + j, 39 + 8 * i - j, (i & 1)>(l, T));           // 21
        if constexpr (n >= 3) AV1_EACH(4, H<i, 7 - i, 0>(l, T));                                           // 22
        if constexpr (n >= 4) AV1_EACH(2, B<13 - i, 10 + i, 32, 1>(l, T));                                 // 23
        if constexpr (n >= 5) AV1_EACH2(2, 4, H<16 + i * 8 + j, 23 + i * 8 - j, i>(l, T));                 // 24
        if constexpr (n == 6) AV1_EACH(8, B<59 - i, 36 + i, (i < 4 ? 48 : 112), 1>(l, T));                 // 25
        if constexpr (n >= 4) AV1_EACH(8, H<i, 15 - i, 0>(l, T));                                          // 26
        if constexpr (n >= 5) AV1_EACH(4, B<27 - i, 20 + i, 32, 1>(l, T));                                 // 27
        if constexpr (n == 6) AV1_EACH(8, H<32 + i, 47 - i, 0>(l, T); H<48 + i, 63 - i, 1>(l, T));         // 28
        if constexpr (n >= 5) AV1_EACH(16, H<i, 31 - i, 0>(l, T));                                         // 29
        if constexpr (n == 6) AV1_EACH(8, B<55 - i, 40 + i, 32, 1>(l, T));                                 // 30
        if constexpr (n == 6) AV1_EACH(32, H<i, 63 - i, 0>(l, T));                                         // 31
        unroll<(1 << n)>([&](auto i) AV1_INLINE_LAMBDA { out[i.v] = T[i.v]; });
    }

    // Section 7.13.2.6, with the intermediate sums multiplied out
    static void adst4(const L& l, V* T) {
        const V a = T[0], b = T[1], c = T[2], d = T[3];
        constexpr int s1 = 1321, s2 = 2482, s3 = 3344, s4 = 3803;
        T[0] = l.template mul4<s1, s3, s4, s2>(a, b, c, d);
        T[1] = l.template mul4<s2, s3, -s1, -s4>(a, b, c, d);
        T[2] = l.template mul4<s3, 0, -s3, s3>(a, b, c, d);
        T[3] = l.template mul4<s1 + s2, -s3, s4 - s1, s2 - s4>(a, b, c, d);
    }

    // Sections 7.13.2.4 and 7.13.2.5
    template<int n> static AV1_INLINE void adst_in(const V* T, V* P) {
        AV1_EACH(1 << n, P[i] = T[(i & 1) ? i - 1 : (1 << n) - i - 1]);
    }
    template<int n> static AV1_INLINE void adst_out(const L& l, const V* P, V* T) {
        AV1_EACH(1 << n, constexpr int a = (i >> 3) & 1, b = ((i >> 2) ^ (i >> 3)) & 1, c = ((i >> 1) ^ (i >> 2)) & 1,
                 d = (i ^ (i >> 1)) & 1;
                 const V v = P[((d << 3) | (c << 2) | (b << 1) | a) >> (4 - n)]; T[i] = (i & 1) ? l.neg(v) : v);
    }
    // Section 7.13.2.7
    static void adst8(const L& l, V* out) {
        V T[8];
        adst_in<3>(out, T);
        AV1_EACH(4, B<2 * i, 2 * i + 1, 60 - 16 * i, 1>(l, T));
        AV1_EACH(4, H<i, 4 + i, 0>(l, T));
        AV1_EACH(2, B<4 + 3 * i, 5 + i, 48 - 32 * i, 1>(l, T));
        AV1_EACH2(2, 2, H<4 * j + i, 2 + 4 * j + i, 0>(l, T));
        AV1_EACH(2, B<2 + 4 * i, 3 + 4 * i, 32, 1>(l, T));
        adst_out<3>(l, T, out);
    }
    // Section 7.13.2.8
    static void adst16(const L& l, V* out) {
        V T[16];
        adst_in<4>(out, T);
        AV1_EACH(8, B<2 * i, 2 * i + 1, 62 - 8 * i, 1>(l, T));
        AV1_EACH(8, H<i, 8 + i, 0>(l, T));
        AV1_EACH(2, B<8 + 2 * i, 9 + 2 * i, 56 - 32 * i, 1>(l, T); B<13 + 2 * i, 12 + 2 * i, 8 + 32 * i, 1>(l, T));
        AV1_EACH2(4, 2, H<8 * j + i, 4 + 8 * j + i, 0>(l, T));
        AV1_EACH2(2, 2, B<4 + 8 * j + 3 * i, 5 + 8 * j + i, 48 - 32 * i, 1>(l, T));
        AV1_EACH2(2, 4, H<4 * j + i, 2 + 4 * j + i, 0>(l, T));
        AV1_EACH(4, B<2 + 4 * i, 3 + 4 * i, 32, 1>(l, T));
        adst_out<4>(l, T, out);
    }
#undef AV1_EACH
#undef AV1_EACH2

    // Section 7.13.2.15
    template<int n> static void identity(const L& l, V* T) {
        for (int i = 0; i < 1 << n; ++i) {
            if constexpr (n == 2) T[i] = l.template mul2<5793, 0>(T[i], T[i]);
            else if constexpr (n == 3) T[i] = l.twice(T[i]);
            else if constexpr (n == 4) T[i] = l.template mul2<11586, 0>(T[i], T[i]);
            else T[i] = l.twice(l.twice(T[i]));
        }
    }

    using Fn = void (*)(const L&, V*);
    enum Kind { kDct, kAdst, kIdentity };
    static Fn get(int kind, int log2) {
        static constexpr Fn kFn[3][5] = {
            {dct<2>, dct<3>, dct<4>, dct<5>, dct<6>},
            {adst4, adst8, adst16, nullptr, nullptr},
            {identity<2>, identity<3>, identity<4>, identity<5>, nullptr},
        };
        return kFn[kind][log2 - 2];
    }
};

// Transform of the columns and of the rows, and whether they are flipped
struct TxKind {
    uint8_t col, row;
    bool flip_ud, flip_lr;
};
inline constexpr TxKind kTxKinds[TX_TYPES] = {
    {0, 0, false, false}, {1, 0, false, false}, {0, 1, false, false}, {1, 1, false, false},
    {1, 0, true, false},  {0, 1, false, true},  {1, 1, true, true},   {1, 1, false, true},
    {1, 1, true, false},  {2, 2, false, false}, {0, 2, false, false}, {2, 0, false, false},
    {1, 2, false, false}, {2, 1, false, false}, {1, 2, true, false},  {2, 1, false, true},
};

AV1_INLINE void transpose4(I32x4* t) {
    const I32x4 a = __builtin_shufflevector(t[0], t[1], 0, 4, 1, 5), b = __builtin_shufflevector(t[0], t[1], 2, 6, 3, 7);
    const I32x4 c = __builtin_shufflevector(t[2], t[3], 0, 4, 1, 5), d = __builtin_shufflevector(t[2], t[3], 2, 6, 3, 7);
    t[0] = __builtin_shufflevector(a, c, 0, 1, 4, 5);
    t[1] = __builtin_shufflevector(a, c, 2, 3, 6, 7);
    t[2] = __builtin_shufflevector(b, d, 0, 1, 4, 5);
    t[3] = __builtin_shufflevector(b, d, 2, 3, 6, 7);
}

// Section 7.13.3 and step 3 of 7.12.3. The coefficients are stored by columns of min(32, h) values, only the first
// rows and cols of them can be different from 0. total is the sum of their magnitudes.
inline void inverse_transform_add(Px* dst, ptrdiff_t stride, const int32_t* coef, int tx_size, int tx_type, int rows,
                                  int cols, uint64_t total, int bit_depth) {
    const int log2w = tab::tx_w_log2[tx_size], log2h = tab::tx_h_log2[tx_size];
    const int w = 1 << log2w, h = 1 << log2h, th = std::min(32, h);
    const int row_shift = tab::tx_row_shift[tx_size], max = (1 << bit_depth) - 1;
    const bool rect = std::abs(log2w - log2h) == 1;
    const TxKind& kind = kTxKinds[tx_type];

    if (rows == 1 && cols == 1 && tx_type == DCT_DCT) {
        // Only the DC coefficient: all samples get the same value
        const auto scale = [](int64_t v) AV1_INLINE_LAMBDA { return static_cast<int>((v * 2896 + 2048) >> 12); };
        const int lim = 1 << (std::max(bit_depth + 6, 16) - 1);
        int v = rect ? scale(coef[0]) : coef[0];
        v = std::clamp(round2(scale(v), row_shift), -lim, lim - 1);
        const I16x8 r = splat(std::clamp(round2(scale(v), 4), -max, max)), hi = splat(max);
        for (int i = 0; i < h; ++i, dst += stride) {
            if (w == 4) store4(dst, vclip(load4(dst) + r, I16x8{}, hi));
            else for (int j = 0; j < w; j += 8) store(dst + j, vclip(load<I16x8>(dst + j) + r, I16x8{}, hi));
        }
        return;
    }

    // No step has a gain of more than 4 for the sum of the magnitudes, and 1.42 remains after the rows
    const bool small = total <= 5760;
    const bool rows16 = small || (bit_depth == 8 && kind.row != Transform<Lanes16>::kIdentity);
    const int sh = std::max(8, th), done = (rows + 7) & ~7; // rows of the intermediate values
    const auto add_row = [&](int i, int c, I16x8 r) AV1_INLINE_LAMBDA {
        Px* d = dst + (kind.flip_ud ? h - 1 - i : i) * stride + c;
        const I16x8 hi = splat(max);
        if (w == 4) store4(d, vclip(add_sat(load4(d), r), I16x8{}, hi));
        else store(d, vclip(add_sat(load<I16x8>(d), r), I16x8{}, hi));
    };

    if (bit_depth <= 10 || small) {
        alignas(16) int16_t tmp[64 * 32];
        if (w == 4) std::memset(tmp + 4 * sh, 0, static_cast<size_t>(4 * sh) * sizeof(int16_t));
        if (rows16) {
            const Lanes16 l;
            const auto fn = Transform<Lanes16>::get(kind.row, log2w);
            I16x8 T[64];
            for (int y = 0; y < rows; y += 8) {
                for (int j = 0; j < w; ++j) {
                    if (j >= cols) { T[j] = I16x8{}; continue; }
                    const int32_t* c = coef + j * th + y;
                    T[j] = narrow(load<I32x4>(c), th == 4 ? I32x4{} : load<I32x4>(c + 4));
                    if (rect) T[j] = l.mul2<2896, 0>(T[j], T[j]);
                }
                fn(l, T);
                for (int j = 0; j < w; ++j)
                    store(tmp + (kind.flip_lr ? w - 1 - j : j) * sh + y, Lanes16::shift_round(T[j], row_shift));
            }
        } else {
            const Lanes32 l(bit_depth + 8);
            const auto fn = Transform<Lanes32>::get(kind.row, log2w);
            I32x4 T[64];
            for (int y = 0; y < done; y += 4) {
                if (y >= rows) { // the other half of 8 rows
                    for (int j = 0; j < w; ++j) store(tmp + j * sh + y, I16x4{});
                    continue;
                }
                for (int j = 0; j < w; ++j) {
                    T[j] = j < cols ? load<I32x4>(coef + j * th + y) : I32x4{};
                    if (rect) T[j] = l.mul2<2896, 0>(T[j], T[j]);
                }
                fn(l, T);
                for (int j = 0; j < w; ++j)
                    store4(tmp + (kind.flip_lr ? w - 1 - j : j) * sh + y, narrow(Lanes32::shift_round(T[j], row_shift), I32x4{}));
            }
        }
        const Lanes16 l;
        const auto fn = Transform<Lanes16>::get(kind.col, log2h);
        I16x8 T[64];
        for (int c = 0; c < w; c += 8) {
            for (int y = 0; y < std::max(h, 8); y += 8) {
                if (y >= done) {
                    for (int k = 0; k < 8; ++k) T[y + k] = I16x8{};
                    continue;
                }
                for (int k = 0; k < 8; ++k) T[y + k] = load<I16x8>(tmp + (c + k) * sh + y);
                transpose8(T + y);
            }
            fn(l, T);
            for (int i = 0; i < h; ++i) add_row(i, c, Lanes16::shift_round(T[i], 4));
        }
        return;
    }

    // 12 bit samples need more than 16 bits in both passes
    alignas(16) int32_t tmp[64 * 32];
    {
        const Lanes32 l(bit_depth + 8);
        const auto fn = Transform<Lanes32>::get(kind.row, log2w);
        const I32x4 hi = splat32((1 << (bit_depth + 5)) - 1), lo = splat32(-(1 << (bit_depth + 5)));
        I32x4 T[64];
        for (int y = 0; y < rows; y += 4) {
            for (int j = 0; j < w; ++j) {
                T[j] = j < cols ? load<I32x4>(coef + j * th + y) : I32x4{};
                if (rect) T[j] = l.mul2<2896, 0>(T[j], T[j]);
            }
            fn(l, T);
            for (int j = 0; j < w; ++j) {
                I32x4 v = Lanes32::shift_round(T[j], row_shift);
                v = v < lo ? lo : v;
                store(tmp + (kind.flip_lr ? w - 1 - j : j) * th + y, v > hi ? hi : v);
            }
        }
    }
    const Lanes32 l(bit_depth + 6);
    const auto fn = Transform<Lanes32>::get(kind.col, log2h);
    I32x4 T[2][64];
    for (int c = 0; c < w; c += 8) {
        for (int half = 0; half < (w == 4 ? 1 : 2); ++half) {
            for (int y = 0; y < h; y += 4) {
                for (int k = 0; k < 4; ++k)
                    T[half][y + k] = y < rows ? load<I32x4>(tmp + (c + 4 * half + k) * th + y) : I32x4{};
                transpose4(T[half] + y);
            }
            fn(l, T[half]);
        }
        for (int i = 0; i < h; ++i)
            add_row(i, c, narrow(Lanes32::shift_round(T[0][i], 4), w == 4 ? I32x4{} : Lanes32::shift_round(T[1][i], 4)));
    }
}

// Section 7.13.2.10, both passes
inline void inverse_wht_add(Px* dst, ptrdiff_t stride, const int32_t* coef, int max) {
    int t[4][4];
    const auto wht = [](int a, int c, int d, int b, int* o) AV1_INLINE_LAMBDA {
        a += c;
        d -= b;
        const int e = (a - d) >> 1;
        b = e - b;
        c = e - c;
        o[0] = a - b;
        o[1] = b;
        o[2] = c;
        o[3] = d + c;
    };
    for (int i = 0; i < 4; ++i) {
        wht(coef[i] >> 2, coef[4 + i] >> 2, coef[8 + i] >> 2, coef[12 + i] >> 2, t[i]);
        for (int& v : t[i]) v = std::clamp(v, -(1 << 17), (1 << 17) - 1);
    }
    for (int j = 0; j < 4; ++j) {
        int o[4];
        wht(t[0][j], t[1][j], t[2][j], t[3][j], o);
        for (int i = 0; i < 4; ++i) dst[i * stride + j] = static_cast<Px>(clip_px(dst[i * stride + j] + o[i], max));
    }
}

// ============================================================================
// Intra prediction (section 7.11.2)
// ============================================================================

AV1_INLINE const uint8_t* sm_weights(int log2) {
    switch (log2) {
    case 2: return tab::sm_weights_4;
    case 3: return tab::sm_weights_8;
    case 4: return tab::sm_weights_16;
    case 5: return tab::sm_weights_32;
    default: return tab::sm_weights_64;
    }
}

inline void fill_block(Px* dst, ptrdiff_t stride, int w, int h, int v) {
    const I16x8 f = splat(v);
    for (int i = 0; i < h; ++i, dst += stride)
        for (int j = 0; j < w; j += 8) store_n(dst + j, f, w);
}

inline void predict_dc(Px* dst, ptrdiff_t stride, int log2w, int log2h, const Px* above, const Px* left,
                       bool have_above, bool have_left, int bit_depth) {
    const int w = 1 << log2w, h = 1 << log2h;
    int sum = 0;
    if (have_left) for (int k = 0; k < h; ++k) sum += left[k];
    if (have_above) for (int k = 0; k < w; ++k) sum += above[k];
    int v = 1 << (bit_depth - 1);
    if (have_left && have_above) v = (sum + ((w + h) >> 1)) / (w + h);
    else if (have_left) v = (sum + (h >> 1)) >> log2h;
    else if (have_above) v = (sum + (w >> 1)) >> log2w;
    fill_block(dst, stride, w, h, v);
}

inline void predict_paeth(Px* dst, ptrdiff_t stride, int w, int h, const Px* above, const Px* left) {
    const I16x8 tl = splat(above[-1]);
    for (int i = 0; i < h; ++i, dst += stride) {
        const I16x8 l = splat(left[i]), d_top = absdiff(l, tl);
        for (int j = 0; j < w; j += 8) {
            const I16x8 a = load<I16x8>(above + j);
            const I16x8 d_left = absdiff(a, tl), d_tl = absdiff(a + l, tl + tl);
            const I16x8 use_left = (d_left <= d_top) & (d_left <= d_tl), use_top = d_top <= d_tl;
            store_n(dst + j, select(use_left, l, select(use_top, a, tl)), w);
        }
    }
}

// Section 7.11.2.6
inline void predict_smooth(Px* dst, ptrdiff_t stride, int mode, int log2w, int log2h, const Px* above, const Px* left) {
    const int w = 1 << log2w, h = 1 << log2h;
    const uint8_t *wx = sm_weights(log2w), *wy = sm_weights(log2h);
    const I16x8 right = splat(above[w - 1]), bottom = splat(left[h - 1]), k256 = splat(256);
    const int shift = mode == SMOOTH_PRED ? 9 : 8;
    const I32x4 round = splat32(1 << (shift - 1));
    alignas(16) int16_t x16[64];
    for (int j = 0; j < w; ++j) x16[j] = wx[j];
    for (int i = 0; i < h; ++i, dst += stride) {
        const I16x8 l = splat(left[i]), y0 = splat(wy[i]), y1 = k256 - y0;
        for (int j = 0; j < w; j += 8) {
            I32x4 lo = round, hi = round;
            if (mode != SMOOTH_H_PRED) {
                const I16x8 a = load<I16x8>(above + j), c_lo = zip_lo(y0, y1);
                lo += madd(zip_lo(a, bottom), c_lo);
                hi += madd(zip_hi(a, bottom), c_lo);
            }
            if (mode != SMOOTH_V_PRED) {
                const I16x8 x0 = w == 4 ? load4(x16) : load<I16x8>(x16 + j), x1 = k256 - x0;
                lo += madd(zip_lo(l, right), zip_lo(x0, x1));
                hi += madd(zip_hi(l, right), zip_hi(x0, x1));
            }
            store_n(dst + j, narrow(lo >> shift, hi >> shift), w);
        }
    }
}

// Section 7.11.2.3
inline void predict_filter_intra(Px* dst, ptrdiff_t stride, int w, int h, const Px* above, const Px* left, int mode, int max) {
    const auto& taps = tab::intra_filter_taps[mode];
    for (int i = 0; i < h; i += 2) {
        const Px* top = i ? dst + (i - 1) * stride : above;
        for (int j = 0; j < w; j += 4) {
            int p[7];
            p[0] = j == 0 ? (i ? left[i - 1] : above[-1]) : top[j - 1];
            for (int k = 0; k < 4; ++k) p[1 + k] = top[j + k];
            for (int k = 0; k < 2; ++k) p[5 + k] = j ? dst[(i + k) * stride + j - 1] : left[i + k];
            for (int k = 0; k < 8; ++k) {
                int s = 0;
                for (int t = 0; t < 7; ++t) s += taps[k][t] * p[t];
                const int v = s < 0 ? -((-s + 8) >> 4) : (s + 8) >> 4;
                dst[(i + (k >> 2)) * stride + j + (k & 3)] = static_cast<Px>(clip_px(v, max));
            }
        }
    }
}

// Section 7.11.2.9
inline int edge_filter_strength(int blk_wh, bool smooth, int delta) {
    const int d = std::abs(delta);
    if (!smooth) {
        if (blk_wh <= 8) return d >= 56;
        if (blk_wh <= 16) return d >= 40;
        if (blk_wh <= 24) return d >= 32 ? 3 : d >= 16 ? 2 : d >= 8;
        if (blk_wh <= 32) return d >= 32 ? 3 : d >= 4 ? 2 : 1;
        return 3;
    }
    if (blk_wh <= 8) return d >= 64 ? 2 : d >= 40;
    if (blk_wh <= 16) return d >= 48 ? 2 : d >= 20;
    if (blk_wh <= 24) return d >= 4 ? 3 : 0;
    return 3;
}
// Section 7.11.2.10
inline bool edge_upsample(int blk_wh, bool smooth, int delta) {
    const int d = std::abs(delta);
    return d > 0 && d < 40 && blk_wh <= (smooth ? 8 : 16);
}

// Section 7.11.2.12, edge[-1] is the corner, size counts it
inline void filter_edge(Px* edge, int size, int strength) {
    static constexpr int kKernel[3][3] = {{0, 4, 8}, {0, 5, 6}, {2, 4, 4}}; // symmetric
    if (!strength) return;
    Px src[129 + 4];
    Px* s = src + 2;
    std::memcpy(s, edge - 1, static_cast<size_t>(size) * sizeof(Px));
    s[-2] = s[-1] = s[0];
    s[size] = s[size + 1] = s[size - 1];
    const int a = kKernel[strength - 1][0], b = kKernel[strength - 1][1], c = kKernel[strength - 1][2];
    for (int i = 1; i < size; ++i)
        edge[i - 1] = static_cast<Px>((a * (s[i - 2] + s[i + 2]) + b * (s[i - 1] + s[i + 1]) + c * s[i] + 8) >> 4);
}

// Section 7.11.2.11, writes edge[-2 .. 2 * n - 2]
inline void upsample_edge(Px* edge, int n, int max) {
    int dup[16 + 3];
    dup[0] = edge[-1];
    for (int i = -1; i < n; ++i) dup[i + 2] = edge[i];
    dup[n + 2] = edge[n - 1];
    edge[-2] = static_cast<Px>(dup[0]);
    for (int i = 0; i < n; ++i) {
        edge[2 * i - 1] = static_cast<Px>(clip_px((-dup[i] + 9 * (dup[i + 1] + dup[i + 2]) - dup[i + 3] + 8) >> 4, max));
        edge[2 * i] = static_cast<Px>(dup[i + 2]);
    }
}

// Interpolates 8 samples of an edge at sample distance 1 << up, Round2(a * (32 - s) + b * s, 5)
AV1_INLINE I16x8 interpolate_edge(const Px* e, int up, int s) {
    I16x8 a = load<I16x8>(e), b = load<I16x8>(e + 1);
    if (up) {
        const I16x8 c = load<I16x8>(e + 8), d = load<I16x8>(e + 9);
        a = __builtin_shufflevector(a, c, 0, 2, 4, 6, 8, 10, 12, 14);
        b = __builtin_shufflevector(b, d, 0, 2, 4, 6, 8, 10, 12, 14);
    }
    const int16_t m = static_cast<int16_t>(s), n = static_cast<int16_t>(32 - s);
    const I16x8 c{n, m, n, m, n, m, n, m};
    const I32x4 r = splat32(16);
    return narrow((madd(zip_lo(a, b), c) + r) >> 5, (madd(zip_hi(a, b), c) + r) >> 5);
}

// Step 7 of section 7.11.2.4, needs edge[w + h - 1] to be repeated 16 times
inline void predict_zone1(Px* dst, ptrdiff_t stride, int w, int h, const Px* edge, int up, int dx) {
    const int max_base = (w + h - 1) << up;
    for (int i = 0; i < h; ++i, dst += stride) {
        const int idx = (i + 1) * dx, shift = ((idx << up) >> 1) & 31;
        int base = idx >> (6 - up), j = 0;
        for (; j < w && base < max_base; j += 8, base += 8 << up) store_n(dst + j, interpolate_edge(edge + base, up, shift), w);
        for (; j < w; j += 8) store_n(dst + j, splat(edge[max_base]), w);
    }
}

inline void transpose_block(Px* dst, ptrdiff_t stride, const Px* src, ptrdiff_t src_stride, int w, int h) {
    if (w == 4 || h == 4) {
        for (int i = 0; i < h; ++i)
            for (int j = 0; j < w; ++j) dst[i * stride + j] = src[j * src_stride + i];
        return;
    }
    for (int i = 0; i < h; i += 8) {
        for (int j = 0; j < w; j += 8) {
            I16x8 t[8];
            for (int k = 0; k < 8; ++k) t[k] = load<I16x8>(src + (j + k) * src_stride + i);
            transpose8(t);
            for (int k = 0; k < 8; ++k) store(dst + (i + k) * stride + j, t[k]);
        }
    }
}

// Step 8 of section 7.11.2.4
inline void predict_zone2(Px* dst, ptrdiff_t stride, int w, int h, const Px* above, const Px* left, int up_above,
                          int up_left, int dx, int dy) {
    for (int i = 0; i < h; ++i, dst += stride) {
        // The samples from first on lie right of the corner
        const int pos = (i + 1) * dx, first = std::min(w, (pos - 1) >> 6);
        for (int j = 0; j < first; ++j) {
            const int idx = (i << 6) - (j + 1) * dy, base = idx >> (6 - up_left), s = ((idx << up_left) >> 1) & 31;
            dst[j] = static_cast<Px>((left[base] * (32 - s) + left[base + 1] * s + 16) >> 5);
        }
        const int s = ((-pos << up_above) >> 1) & 31;
        for (int j = first; j < w; j += 8) {
            const I16x8 v = interpolate_edge(above + (((j << 6) - pos) >> (6 - up_above)), up_above, s);
            const int n = w - j;
            if (n >= 8) {
                store(dst + j, v);
            } else {
                Px t[8];
                store(t, v);
                std::memcpy(dst + j, t, static_cast<size_t>(n) * sizeof(Px));
            }
        }
    }
}

// Section 7.11.5, luma holds the samples with 3 fractional bits
inline void predict_cfl(Px* dst, ptrdiff_t stride, int w, int h, const int16_t* luma, int average, int alpha, int max) {
    const I16x8 avg = splat(average), hi = splat(max);
    const int16_t m = static_cast<int16_t>(std::abs(alpha)), s = alpha < 0 ? -1 : 0;
    const I16x8 mul{m, 32, m, 32, m, 32, m, 32}, one = splat(1), sign = splat(s);
    for (int i = 0; i < h; ++i, dst += stride, luma += 32) {
        for (int j = 0; j < w; j += 8) {
            const I16x8 ac = load<I16x8>(luma + j) - avg, neg = (ac >> 15) ^ sign, mag = vmax(ac, -ac);
            const I16x8 v = narrow(madd(zip_lo(mag, one), mul) >> 6, madd(zip_hi(mag, one), mul) >> 6);
            store_n(dst + j, vclip((w == 4 ? load4(dst) : load<I16x8>(dst + j)) + ((v ^ neg) - neg), I16x8{}, hi), w);
        }
    }
}

// ============================================================================
// Loop filter (section 7.14.6) for 8 lanes along an edge
// ============================================================================

AV1_INLINE bool any(I16x8 v) {
    typedef uint64_t U64x2 __attribute__((vector_size(16)));
    const U64x2 b = reinterpret_cast<U64x2>(v);
    return (b[0] | b[1]) != 0;
}

struct EdgeLimits {
    I16x8 limit, blimit, thresh;
};

// taps: 4, 6 (chroma), 8 or 14. p[0] and q[0] are next to the edge.
template<int taps> AV1_INLINE bool filter_edge_lanes(I16x8* p, I16x8* q, const EdgeLimits& e, int bit_depth) {
    const I16x8 dp = absdiff(p[1], p[0]), dq = absdiff(q[1], q[0]);
    const I16x8 hev = (dp > e.thresh) | (dq > e.thresh);
    const I16x8 step = absdiff(p[0], q[0]);
    I16x8 mask = (dp <= e.limit) & (dq <= e.limit) & (step + step + (absdiff(p[1], q[1]) >> 1) <= e.blimit);
    if constexpr (taps >= 6) mask &= (absdiff(p[2], p[1]) <= e.limit) & (absdiff(q[2], q[1]) <= e.limit);
    if constexpr (taps >= 8) mask &= (absdiff(p[3], p[2]) <= e.limit) & (absdiff(q[3], q[2]) <= e.limit);
    if (!any(mask)) return false;
    // A constant neighbourhood is unchanged by both the narrow and wide
    // filters. Skip the inverse transpose and stores on these edges too.
    I16x8 diff = p[0] ^ q[0];
    constexpr int reach = taps == 14 ? 7 : taps == 6 ? 3 : taps == 8 ? 4 : 2;
    for (int i = 1; i < reach; ++i) diff |= (p[i] ^ p[0]) | (q[i] ^ q[0]);
    if (!any(diff & mask)) return false;

    I16x8 flat{}, flat2{}, w8p[3], w8q[3], w14p[6], w14q[6];
    // Section 7.14.6.4
    const auto wide = [&]<int n>(vp9_detail::Ct<n>, I16x8* wp, I16x8* wq) AV1_INLINE_LAMBDA {
        constexpr int extra = n != 3, shift = n == 6 ? 4 : 3, size = 2 * n + 2;
        U16x8 x[size];
        for (int i = 0; i <= n; ++i) {
            x[n - i] = reinterpret_cast<U16x8>(p[i]);
            x[n + 1 + i] = reinterpret_cast<U16x8>(q[i]);
        }
        U16x8 sum = x[0] * static_cast<uint16_t>(n) + reinterpret_cast<U16x8>(splat(1 << (shift - 1)));
        for (int i = 1; i <= n + 1; ++i) sum += x[i]; // the window around x[1]
        for (int i = 1; i <= 2 * n; ++i) {
            U16x8 t = sum + x[i];
            if (extra) t += x[i - 1] + x[i + 1];
            const I16x8 r = reinterpret_cast<I16x8>(t >> shift);
            if (i <= n) wp[n - i] = r;
            else wq[i - n - 1] = r;
            sum += x[std::min(size - 1, i + n + 1)] - x[std::max(0, i - n)];
        }
    };
    if constexpr (taps >= 6) {
        const I16x8 one = splat(1 << (bit_depth - 8));
        flat = mask & (dp <= one) & (dq <= one) & (absdiff(p[2], p[0]) <= one) & (absdiff(q[2], q[0]) <= one);
        if constexpr (taps >= 8) flat &= (absdiff(p[3], p[0]) <= one) & (absdiff(q[3], q[0]) <= one);
        if (any(flat)) {
            wide(vp9_detail::Ct<(taps == 6 ? 2 : 3)>{}, w8p, w8q);
            if constexpr (taps == 14) {
                flat2 = flat;
                for (int i = 4; i < 7; ++i) flat2 &= (absdiff(p[i], p[0]) <= one) & (absdiff(q[i], q[0]) <= one);
                if (any(flat2)) wide(vp9_detail::Ct<6>{}, w14p, w14q);
            }
        }
    }

    // Section 7.14.6.3
    const I16x8 bias = splat(128 << (bit_depth - 8)), hi = splat((1 << (bit_depth - 1)) - 1), lo = ~hi;
    const I16x8 ps1 = p[1] - bias, ps0 = p[0] - bias, qs0 = q[0] - bias, qs1 = q[1] - bias, d = qs0 - ps0;
    const I16x8 f = vclip((hev & vclip(ps1 - qs1, lo, hi)) + d + d + d, lo, hi);
    const I16x8 f1 = vclip(f + splat(4), lo, hi) >> 3, f2 = vclip(f + splat(3), lo, hi) >> 3;
    const I16x8 f3 = ((f1 + splat(1)) >> 1) & ~hev;
    const I16x8 np[2] = {vclip(ps0 + f2, lo, hi) + bias, vclip(ps1 + f3, lo, hi) + bias};
    const I16x8 nq[2] = {vclip(qs0 - f1, lo, hi) + bias, vclip(qs1 - f3, lo, hi) + bias};
    const I16x8 thin = mask & ~flat;
    for (int i = 0; i < 2; ++i) {
        p[i] = select(thin, np[i], p[i]);
        q[i] = select(thin, nq[i], q[i]);
    }
    if constexpr (taps >= 6) {
        if (!any(flat)) return true;
        for (int i = 0; i < (taps == 6 ? 2 : 3); ++i) {
            p[i] = select(flat, w8p[i], p[i]);
            q[i] = select(flat, w8q[i], q[i]);
        }
        if constexpr (taps == 14) {
            if (!any(flat2)) return true;
            for (int i = 0; i < 6; ++i) {
                p[i] = select(flat2, w14p[i], p[i]);
                q[i] = select(flat2, w14q[i], q[i]);
            }
        }
    }
    return true;
}

// count is 4 or 8 samples along the edge
template<int taps> inline void filter_edge_samples(Px* s, ptrdiff_t stride, bool vertical, int count, const EdgeLimits& e,
                                                   int bit_depth) {
    constexpr int reach = taps == 14 ? 7 : taps == 6 ? 3 : taps == 8 ? 4 : 2;
    constexpr int changed = taps == 14 ? 6 : taps == 8 ? 3 : 2;
    I16x8 p[8], q[8];
    if (!vertical) {
        for (int i = 0; i < reach; ++i) {
            p[i] = count == 8 ? load<I16x8>(s - (i + 1) * stride) : load4(s - (i + 1) * stride);
            q[i] = count == 8 ? load<I16x8>(s + i * stride) : load4(s + i * stride);
        }
        if (!filter_edge_lanes<taps>(p, q, e, bit_depth)) return;
        for (int i = 0; i < changed; ++i) {
            store_n(s - (i + 1) * stride, p[i], count);
            store_n(s + i * stride, q[i], count);
        }
        return;
    }
    constexpr int parts = taps == 14 ? 2 : 1;
    Px* left = s - 4 * parts;
    I16x8 t[2][8] = {};
    for (int i = 0; i < count; ++i)
        for (int k = 0; k < parts; ++k) t[k][i] = load<I16x8>(left + i * stride + 8 * k);
    for (int k = 0; k < parts; ++k) transpose8(t[k]);
    for (int i = 0; i < 4 * parts; ++i) {
        p[i] = t[(4 * parts - 1 - i) >> 3][(4 * parts - 1 - i) & 7];
        q[i] = t[(4 * parts + i) >> 3][(4 * parts + i) & 7];
    }
    if (!filter_edge_lanes<taps>(p, q, e, bit_depth)) return;
    for (int i = 0; i < 4 * parts; ++i) {
        t[(4 * parts - 1 - i) >> 3][(4 * parts - 1 - i) & 7] = p[i];
        t[(4 * parts + i) >> 3][(4 * parts + i) & 7] = q[i];
    }
    for (int k = 0; k < parts; ++k) transpose8(t[k]);
    for (int i = 0; i < count; ++i)
        for (int k = 0; k < parts; ++k) store(left + i * stride + 8 * k, t[k][i]);
}

// ============================================================================
// Constrained directional enhancement filter (section 7.15)
// ============================================================================

inline constexpr Px kCdefUnavailable = 0x7fff; // in the border around the picture

// Section 7.15.2. The partial sums of a direction occupy up to 15 lines.
// Each line contains at most eight centred 8-bit samples, even at depth 12.
struct CdefLines {
    I16x8 lo{}, hi{};

    template<int n> AV1_INLINE void add(I16x8 row) {
        lo += __builtin_shufflevector(I16x8{}, row, 8 - n, 9 - n, 10 - n, 11 - n, 12 - n, 13 - n, 14 - n, 15 - n);
        if constexpr (n)
            hi += __builtin_shufflevector(row, I16x8{}, 8 - n, 9 - n, 10 - n, 11 - n, 12 - n, 13 - n, 14 - n, 15 - n);
    }

    // Pair the shortest lines from each end, then multiply their squares
    // by 840 / length. Unpaired lines have eight samples.
    template<int step> AV1_INLINE int cost() const {
        I32x4 sum;
        if constexpr (step == 0) {
            sum = madd(lo, lo) * 105;
        } else {
            const auto other = step == 1 ? __builtin_shufflevector(hi, hi, 6, 5, 4, 3, 2, 1, 0, 7)
                                         : __builtin_shufflevector(hi, hi, 2, 1, 0, 3, 4, 5, 6, 7);
            const auto a = zip_lo(lo, other), b = zip_hi(lo, other);
            const I32x4 wa = step == 1 ? I32x4{840, 420, 280, 210} : I32x4{420, 210, 140, 105};
            const I32x4 wb = step == 1 ? I32x4{168, 140, 120, 105} : splat32(105);
            sum = madd(a, a) * wa + madd(b, b) * wb;
        }
        return (sum[0] + sum[1]) + (sum[2] + sum[3]);
    }
};

inline int cdef_direction(const Px* src, ptrdiff_t stride, int bit_depth, int& variance) {
    I16x8 rows[8];
    CdefLines diag, reverse;
    unroll<8>([&](auto i) AV1_INLINE_LAMBDA {
        const I16x8 x = (load<I16x8>(src + i.v * stride) >> (bit_depth - 8)) - splat(128);
        rows[i.v] = x;
        diag.add<i.v>(x);
        reverse.add<7 - i.v>(x); // same costs when the line numbers are reversed
    });
    int cost[8];
    cost[0] = diag.cost<1>();
    cost[4] = reverse.cost<1>();
    // The shallower angles shift by one sample per pair of rows.
    const auto angles = [&](int d, int step) AV1_INLINE_LAMBDA {
        CdefLines a, straight, b;
        unroll<4>([&](auto i) AV1_INLINE_LAMBDA {
            const auto x = rows[2 * i.v] + rows[2 * i.v + 1];
            a.add<3 - i.v>(x);
            straight.add<0>(x);
            b.add<i.v>(x);
        });
        cost[d - step] = a.cost<2>();
        cost[d] = straight.cost<0>();
        cost[d + step] = b.cost<2>();
    };
    angles(6, 1);
    transpose8(rows);
    // Transposition exchanges directions 1 and 7, and 3 and 5.
    angles(2, -1);
    int best = 0, dir = 0;
    for (int i = 0; i < 8; ++i) {
        if (cost[i] > best) {
            best = cost[i];
            dir = i;
        }
    }
    variance = (best - cost[(dir + 4) & 7]) >> 10;
    return dir;
}

// Section 7.15.3 for a block of 4 or 8 by 4 or 8 samples
inline void cdef_filter(Px* dst, ptrdiff_t stride, const Px* src, ptrdiff_t src_stride, int w, int h, int pri, int sec,
                        int damping, int dir, int bit_depth) {
    const int odd = (pri >> (bit_depth - 8)) & 1;
    const int16_t near_tap = odd ? 3 : 4, far_tap = odd ? 3 : 2;
    ptrdiff_t offset[3][2];
    for (int k = 0; k < 2; ++k)
        for (int t = 0; t < 3; ++t) {
            const auto& d = tab::cdef_directions[(dir + (t == 1 ? 2 : t == 2 ? -2 : 0)) & 7][k];
            offset[t][k] = d[0] * src_stride + d[1];
        }
    const int pri_shift = std::max(0, damping - floor_log2(static_cast<uint32_t>(pri)));
    const int sec_shift = std::max(0, damping - floor_log2(static_cast<uint32_t>(sec)));
    // Pack two rows of subsampled chroma together so every lane is used.
    const auto filter = [&]<int width>() AV1_INLINE_LAMBDA {
        const auto samples = [&](const Px* s) AV1_INLINE_LAMBDA {
            if constexpr (width == 8) return load<I16x8>(s);
            return __builtin_shufflevector(load<I16x4>(s), load<I16x4>(s + src_stride), 0, 1, 2, 3, 4, 5, 6, 7);
        };
        for (int i = 0; i < h; i += 8 / width) {
            const auto* row = src + i * src_stride;
            const I16x8 x = samples(row);
            I16x8 sum{}, lo = x, hi = x;
            const auto pair = [&](ptrdiff_t delta, int strength, int shift) AV1_INLINE_LAMBDA {
                const auto constrain = [&](I16x8 p) AV1_INLINE_LAMBDA {
                    p = select(p == splat(kCdefUnavailable), x, p);
                    lo = vmin(lo, p);
                    hi = vmax(hi, p);
                    const I16x8 diff = p - x, neg = diff >> 15, mag = vmax(diff, -diff);
                    const I16x8 v = vmin(mag, vmax(splat(strength) - (mag >> shift), I16x8{}));
                    return (v ^ neg) - neg;
                };
                const auto a = constrain(samples(row + delta));
                return a + constrain(samples(row - delta));
            };
            if (pri) {
                sum = pair(offset[0][0], pri, pri_shift) * near_tap;
                sum += pair(offset[0][1], pri, pri_shift) * far_tap;
            }
            if (sec) {
                for (int k = 0; k < 2; ++k) {
                    const auto a = pair(offset[1][k], sec, sec_shift);
                    sum += (a + pair(offset[2][k], sec, sec_shift)) * static_cast<int16_t>(2 - k);
                }
            }
            const auto out = vclip(x + ((splat(8) + sum + (sum >> 15)) >> 4), lo, hi);
            store_n(dst + i * stride, out, width);
            if constexpr (width == 4)
                store(dst + (i + 1) * stride, __builtin_shufflevector(out, out, 4, 5, 6, 7));
        }
    };
    if (w == 8) filter.operator()<8>();
    else filter.operator()<4>();
}

// ============================================================================
// Upscaling (section 7.16) of one row
// ============================================================================

inline void upscale_row(Px* __restrict dst, const Px* __restrict src, int src_w, int dst_w, int max_x, int max) {
    const int step = ((src_w << 14) + dst_w / 2) / dst_w, err = dst_w * step - (src_w << 14);
    const int start = ((-((dst_w - src_w) << 13) + dst_w / 2) / dst_w + 128 - err / 2) & 16383;
    int pos = start - (1 << 14);
    for (int x = 0; x < dst_w; ++x, pos += step) {
        const int px = (pos >> 14) - 3;
        const auto& f = tab::upscale_filter[(pos & 16383) >> 8];
        int sum = 64;
        if (px >= 0 && px + 7 <= max_x) {
            for (int k = 0; k < 8; ++k) sum += src[px + k] * f[k];
        } else {
            for (int k = 0; k < 8; ++k) sum += src[std::clamp(px + k, 0, max_x)] * f[k];
        }
        dst[x] = static_cast<Px>(clip_px(sum >> 7, max));
    }
}

// ============================================================================
// Loop restoration (section 7.17) of blocks with up to 64x64 samples
// ============================================================================

// Source samples with a border of 3 rows, and of 4 columns around the width rounded up to 8
struct RestorationBlock {
    static constexpr int kSize = 64, kStride = kSize + 16;
    alignas(16) Px data[(kSize + 6) * kStride];
    Px* at(int x, int y) { return data + (y + 3) * kStride + x + 8; }
    const Px* at(int x, int y) const { return data + (y + 3) * kStride + x + 8; }
};

// Section 7.17.4, coef are the 3 coded ones
inline void restore_wiener(Px* dst, ptrdiff_t stride, const RestorationBlock& src, int w, int h, const int8_t* vcoef,
                           const int8_t* hcoef, int bit_depth) {
    const int round0 = bit_depth == 12 ? 5 : 3, round1 = bit_depth == 12 ? 9 : 11;
    const int offset = 1 << (bit_depth + 7 - round0 - 1), limit = (1 << (bit_depth + 8 - round0)) - 1;
    const auto center = [](const int8_t* c) AV1_INLINE_LAMBDA { return 128 - 2 * (c[0] + c[1] + c[2]); };
    const auto pair = [](int a, int b) AV1_INLINE_LAMBDA {
        const int16_t x = static_cast<int16_t>(a), y = static_cast<int16_t>(b);
        return I16x8{x, y, x, y, x, y, x, y};
    };
    alignas(16) int16_t mid[(64 + 6) * 64];
    {
        const I16x8 f01 = pair(hcoef[0], hcoef[1]), f23 = pair(hcoef[2], center(hcoef));
        const I32x4 r = splat32(1 << (round0 - 1));
        const I16x8 lo = splat(-offset), hi = splat(limit - offset);
        for (int y = 0; y < h + 6; ++y) {
            const Px* s = src.at(0, y - 3);
            for (int x = 0; x < w; x += 8) {
                const auto px = [&](int t) AV1_INLINE_LAMBDA { return load<I16x8>(s + x + t); };
                const I16x8 a = px(-3) + px(3), b = px(-2) + px(2), c = px(-1) + px(1), d = px(0);
                const I32x4 l = (madd(zip_lo(a, b), f01) + madd(zip_lo(c, d), f23) + r) >> round0;
                const I32x4 u = (madd(zip_hi(a, b), f01) + madd(zip_hi(c, d), f23) + r) >> round0;
                store(mid + y * 64 + x, vclip(narrow(l, u), lo, hi));
            }
        }
    }
    const I16x8 f01 = pair(vcoef[0], vcoef[1]), f23 = pair(vcoef[2], center(vcoef)), f45 = pair(vcoef[2], vcoef[1]),
                f6 = pair(vcoef[0], 0);
    const I32x4 r = splat32(1 << (round1 - 1));
    const I16x8 max = splat((1 << bit_depth) - 1);
    for (int y = 0; y < h; ++y, dst += stride) {
        for (int x = 0; x < w; x += 8) {
            const auto m = [&](int t) AV1_INLINE_LAMBDA { return load<I16x8>(mid + (y + t) * 64 + x); };
            const I16x8 a = m(0), b = m(1), c = m(2), d = m(3), e = m(4), f = m(5), g = m(6), z{};
            const I32x4 l = madd(zip_lo(a, b), f01) + madd(zip_lo(c, d), f23) + madd(zip_lo(e, f), f45) + madd(zip_lo(g, z), f6);
            const I32x4 u = madd(zip_hi(a, b), f01) + madd(zip_hi(c, d), f23) + madd(zip_hi(e, f), f45) + madd(zip_hi(g, z), f6);
            const I16x8 v = vclip(narrow((l + r) >> round1, (u + r) >> round1), I16x8{}, max);
            if (x + 8 <= w) {
                store(dst + x, v);
            } else {
                Px t[8];
                store(t, v);
                std::memcpy(dst + x, t, static_cast<size_t>(w - x) * sizeof(Px));
            }
        }
    }
}

// Section 7.17.3: pass 0 has a radius of 2 and uses every second row, pass 1 a radius of 1. The inner loops have
// constant counts, so that compilers vectorize them without own code for the rest of a row.
template<int pass> inline void restore_box_filter(int32_t* __restrict out, const RestorationBlock& src, int width, int h,
                                                  int eps, int bit_depth) {
    const int w = (width + 7) & ~7;
    constexpr int r = pass ? 1 : 2, n = (2 * r + 1) * (2 * r + 1), kW = RestorationBlock::kSize + 16;
    constexpr uint32_t one_over_n = (4096 + n / 2) / n;
    const uint32_t n2e = static_cast<uint32_t>(n * n * eps), s = ((1u << 20) + n2e / 2) / n2e;
    const int down = bit_depth - 8;
    const uint32_t round_a = down ? 1u << (2 * down - 1) : 0, round_b = down ? 1u << (down - 1) : 0;
    alignas(16) int32_t A[(64 + 2) * kW], B[(64 + 2) * kW];
    for (int i = -1; i <= h; i += pass ? 1 : 2) {
        alignas(16) uint32_t sum[kW + 8], sq[kW + 8]; // of the columns, from x = -4 on
        const Px* rows[2 * r + 1];
        for (int k = 0; k <= 2 * r; ++k) rows[k] = src.at(-4, i - r + k);
        for (int x = 0; x < w + 8; x += 8) {
            for (int k = 0; k < 8; ++k) {
                uint32_t a = 0, b = 0;
                for (int t = 0; t <= 2 * r; ++t) {
                    const uint32_t c = rows[t][x + k];
                    a += c * c;
                    b += c;
                }
                sq[x + k] = a;
                sum[x + k] = b;
            }
        }
        sum[w + 8] = sq[w + 8] = 0;
        int32_t *a_row = A + (i + 1) * kW, *b_row = B + (i + 1) * kW; // from x = -1 on
        for (int x = 0; x < w + 2; x += 4) {
            uint32_t z[4], b[4];
            for (int k = 0; k < 4; ++k) {
                uint32_t av = 0, bv = 0;
                for (int t = -r; t <= r; ++t) {
                    av += sq[x + k + 3 + t];
                    bv += sum[x + k + 3 + t];
                }
                b[k] = bv;
                av = (av + round_a) >> (2 * down);
                const uint32_t d = (bv + round_b) >> down, m = av * n, dd = d * d;
                z[k] = ((m > dd ? m - dd : 0) * s + (1u << 19)) >> 20;
            }
            for (int k = 0; k < 4; ++k) {
                const uint32_t v = z[k];
                const uint32_t a2 = v >= 255 ? 256 : v == 0 ? 1 : ((v << 8) + v / 2) / (v + 1);
                a_row[x + k] = static_cast<int32_t>(a2);
                b_row[x + k] = static_cast<int32_t>(((256 - a2) * b[k] * one_over_n + 2048) >> 12);
            }
        }
    }
    for (int i = 0; i < h; ++i, out += RestorationBlock::kSize) {
        const int32_t *a1 = A + (i + 1) * kW + 1, *b1 = B + (i + 1) * kW + 1;
        const int32_t *a0 = a1 - kW, *a2 = a1 + kW, *b0 = b1 - kW, *b2 = b1 + kW;
        const Px* px = src.at(0, i);
        for (int x = 0; x < w; x += 8) {
            if constexpr (pass == 1) {
                const auto weigh = [x](const int32_t* t, const int32_t* m, const int32_t* l, int k) AV1_INLINE_LAMBDA {
                    return 4 * (t[x + k] + m[x + k - 1] + m[x + k] + m[x + k + 1] + l[x + k]) +
                           3 * (t[x + k - 1] + t[x + k + 1] + l[x + k - 1] + l[x + k + 1]);
                };
                for (int k = 0; k < 8; ++k) out[x + k] = (weigh(a0, a1, a2, k) * px[x + k] + weigh(b0, b1, b2, k) + 256) >> 9;
            } else if (i & 1) {
                const auto weigh = [x](const int32_t* m, int k) AV1_INLINE_LAMBDA {
                    return 6 * m[x + k] + 5 * (m[x + k - 1] + m[x + k + 1]);
                };
                for (int k = 0; k < 8; ++k) out[x + k] = (weigh(a1, k) * px[x + k] + weigh(b1, k) + 128) >> 8;
            } else {
                const auto weigh = [x](const int32_t* t, const int32_t* l, int k) AV1_INLINE_LAMBDA {
                    return 6 * (t[x + k] + l[x + k]) + 5 * (t[x + k - 1] + t[x + k + 1] + l[x + k - 1] + l[x + k + 1]);
                };
                for (int k = 0; k < 8; ++k) out[x + k] = (weigh(a0, a2, k) * px[x + k] + weigh(b0, b2, k) + 256) >> 9;
            }
        }
    }
}

// Section 7.17.2
inline void restore_self_guided(Px* dst, ptrdiff_t stride, const RestorationBlock& src, int w, int h, int set,
                                const int8_t* xqd, int bit_depth) {
    alignas(16) int32_t flt[2][64 * 64];
    const auto& p = tab::sgr_params[set];
    if (p[0]) restore_box_filter<0>(flt[0], src, w, h, p[1], bit_depth);
    if (p[2]) restore_box_filter<1>(flt[1], src, w, h, p[3], bit_depth);
    const int w0 = p[0] ? xqd[0] : 0, w2 = p[2] ? 128 - xqd[0] - xqd[1] : 0, w1 = 128 - w0 - w2;
    const int max = (1 << bit_depth) - 1;
    for (int y = 0; y < h; ++y, dst += stride) {
        const Px* s = src.at(0, y);
        const int32_t *f0 = p[0] ? flt[0] + y * 64 : flt[1] + y * 64, *f1 = p[2] ? flt[1] + y * 64 : flt[0] + y * 64;
        for (int x = 0; x < w; ++x)
            dst[x] = static_cast<Px>(clip_px((w1 * (s[x] << 4) + w0 * f0[x] + w2 * f1[x] + 1024) >> 11, max));
    }
}

// ============================================================================
// Film grain synthesis (section 7.18.3)
// ============================================================================

struct FilmGrain {
    bool apply = false, chroma_from_luma = false, overlap = false, clip = false;
    uint16_t seed = 0;
    uint8_t points[3] = {};         // of luma, cb and cr
    uint8_t point[3][15][2] = {};   // value and scaling
    uint8_t scaling_shift = 8, lag = 0, ar_shift = 6, scale_shift = 0;
    int8_t coef[3][25] = {};
    int16_t mult[2] = {}, luma_mult[2] = {}, offset[2] = {}; // of cb and cr, without their bias
};

class GrainSynthesis {
public:
    GrainSynthesis(const FilmGrain& g, int bit_depth, bool mono, int ss_x, int ss_y)
        : g_(g), bd_(bit_depth), planes_(mono ? 1 : 3), ss_x_(ss_x), ss_y_(ss_y), min_(-(128 << (bit_depth - 8))),
          max_((128 << (bit_depth - 8)) - 1) {
        generate();
        for (int p = 0; p < planes_; ++p) init_scaling(p);
    }

    // Section 7.18.3.5, in place. Luma has to be the original while chroma is handled, so it comes last.
    void apply(Px* const* plane, const ptrdiff_t* stride, int w, int h, bool identity_matrix) {
        const int noise_w = w + 64;
        for (int p = 0; p < planes_; ++p)
            for (auto& s : stripe_[p]) s.assign(static_cast<size_t>(noise_w) * 34, 0);
        std::vector<int16_t> noise(static_cast<size_t>(noise_w));
        for (int num = 0; num * 32 < h; ++num) {
            make_stripe(num, w, noise_w);
            for (int p = planes_ - 1; p >= 0; --p) {
                if (!used(p)) continue;
                const int sx = p ? ss_x_ : 0, sy = p ? ss_y_ : 0;
                const int pw = (w + sx) >> sx, ph = (h + sy) >> sy, first = (num * 32) >> sy;
                for (int i = 0; i < (32 >> sy) && first + i < ph; ++i) {
                    blend_rows(noise.data(), num, p, i, pw, noise_w);
                    const int y = first + i;
                    Px* row = plane[p] + y * stride[p];
                    if (p) add_chroma(row, plane[0] + (y << sy) * stride[0], noise.data(), p, pw, w, identity_matrix);
                    else add_luma(row, noise.data(), pw);
                }
            }
        }
    }

private:
    static constexpr int kGrainW = 82, kGrainH = 73;

    bool used(int p) const { return g_.points[p] || (p && g_.chroma_from_luma); }

    int random(int bits) {
        const uint32_t r = random_, bit = (r ^ (r >> 1) ^ (r >> 3) ^ (r >> 12)) & 1;
        random_ = (r >> 1) | (bit << 15);
        return static_cast<int>((random_ >> (16 - bits)) & ((1u << bits) - 1));
    }

    // Section 7.18.3.3
    void generate() {
        static constexpr uint16_t kSeed[3] = {0, 0xb524, 0x49d8};
        const int shift = 12 - bd_ + g_.scale_shift, lag = g_.lag;
        for (int p = 0; p < planes_; ++p) {
            if (!used(p)) continue;
            const int sx = p ? ss_x_ : 0, sy = p ? ss_y_ : 0, w = sx ? 44 : kGrainW, h = sy ? 38 : kGrainH;
            random_ = g_.seed ^ kSeed[p];
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                    grain_[p][y][x] = static_cast<int16_t>(round2(tab::gaussian_sequence[random(11)], shift));
            for (int y = 3; y < h; ++y) {
                for (int x = 3; x < w - 3; ++x) {
                    int s = 0, pos = 0;
                    for (int dy = -lag; dy <= 0; ++dy)
                        for (int dx = -lag; dx <= (dy ? lag : -1); ++dx) s += grain_[p][y + dy][x + dx] * g_.coef[p][pos++];
                    if (p && g_.points[0]) {
                        int luma = 0;
                        const int lx = ((x - 3) << sx) + 3, ly = ((y - 3) << sy) + 3;
                        for (int i = 0; i <= sy; ++i)
                            for (int j = 0; j <= sx; ++j) luma += grain_[0][ly + i][lx + j];
                        s += round2(luma, sx + sy) * g_.coef[p][pos];
                    }
                    grain_[p][y][x] = clip(grain_[p][y][x] + round2(s, g_.ar_shift));
                }
            }
        }
    }

    // Section 7.18.3.4
    void init_scaling(int p) {
        const int src = g_.chroma_from_luma ? 0 : p, n = g_.points[src];
        const auto& pt = g_.point[src];
        auto& lut = scaling_[p];
        std::memset(lut, 0, sizeof(lut));
        if (!n) return;
        for (int x = 0; x < pt[0][0]; ++x) lut[x] = pt[0][1];
        for (int i = 0; i + 1 < n; ++i) {
            const int dx = pt[i + 1][0] - pt[i][0], delta = (pt[i + 1][1] - pt[i][1]) * ((65536 + (dx >> 1)) / dx);
            for (int x = 0; x < dx; ++x) lut[pt[i][0] + x] = static_cast<uint8_t>(pt[i][1] + ((x * delta + 32768) >> 16));
        }
        for (int x = pt[n - 1][0]; x < 257; ++x) lut[x] = pt[n - 1][1];
    }
    int scale(int p, int v) const {
        const int shift = bd_ - 8, x = v >> shift, start = scaling_[p][x];
        return start + round2((scaling_[p][x + 1] - start) * (v - (x << shift)), shift);
    }

    int16_t clip(int v) const { return static_cast<int16_t>(std::clamp(v, min_, max_)); }
    int16_t overlap(int a, int b, int wa, int wb) const { return clip((a * wa + b * wb + 16) >> 5); }

    // One row of blocks; those of the row before stay in the other buffer
    void make_stripe(int num, int w, int noise_w) {
        random_ = g_.seed;
        random_ ^= static_cast<uint32_t>(((num * 37 + 178) & 255) << 8);
        random_ ^= static_cast<uint32_t>((num * 173 + 105) & 255);
        for (int x = 0; x < (w + 1) / 2; x += 16) {
            const int rand = random(8), ox = rand >> 4, oy = rand & 15;
            for (int p = 0; p < planes_; ++p) {
                if (!used(p)) continue;
                const int sx = p ? ss_x_ : 0, sy = p ? ss_y_ : 0;
                const int gx = sx ? 6 + ox : 9 + ox * 2, gy = sy ? 6 + oy : 9 + oy * 2;
                const bool blend = g_.overlap && x > 0;
                for (int i = 0; i < 34 >> sy; ++i) {
                    int16_t* out = stripe_[p][num & 1].data() + i * noise_w + (sx ? x : x * 2);
                    const int16_t* g = &grain_[p][gy + i][gx];
                    int j = 0;
                    if (blend && sx) {
                        out[0] = overlap(out[0], g[0], 23, 22);
                        j = 1;
                    } else if (blend) {
                        out[0] = overlap(out[0], g[0], 27, 17);
                        out[1] = overlap(out[1], g[1], 17, 27);
                        j = 2;
                    }
                    for (; j < 34 >> sx; ++j) out[j] = g[j];
                }
            }
        }
    }
    void blend_rows(int16_t* out, int num, int p, int i, int w, int noise_w) const {
        const int sy = p ? ss_y_ : 0;
        const int16_t* cur = stripe_[p][num & 1].data() + i * noise_w;
        if (!num || !g_.overlap || i >= (sy ? 1 : 2)) {
            std::memcpy(out, cur, static_cast<size_t>(w) * sizeof(int16_t));
            return;
        }
        const int16_t* old = stripe_[p][(num & 1) ^ 1].data() + (i + (32 >> sy)) * noise_w;
        const int wa = sy ? 23 : i ? 17 : 27, wb = sy ? 22 : i ? 27 : 17;
        for (int x = 0; x < w; ++x) out[x] = overlap(old[x], cur[x], wa, wb);
    }

    int low() const { return g_.clip ? 16 << (bd_ - 8) : 0; }
    int high(bool luma) const { return g_.clip ? (luma ? 235 : 240) << (bd_ - 8) : (1 << bd_) - 1; }
    void add_luma(Px* row, const int16_t* noise, int w) const {
        const int lo = low(), hi = high(true);
        for (int x = 0; x < w; ++x)
            row[x] = static_cast<Px>(std::clamp(row[x] + round2(scale(0, row[x]) * noise[x], g_.scaling_shift), lo, hi));
    }
    void add_chroma(Px* row, const Px* luma, const int16_t* noise, int p, int w, int luma_w, bool identity) const {
        const int lo = low(), hi = high(identity), max = (1 << bd_) - 1;
        for (int x = 0; x < w; ++x) {
            int v = luma[x << ss_x_];
            if (ss_x_) v = (v + luma[std::min((x << 1) + 1, luma_w - 1)] + 1) >> 1;
            if (!g_.chroma_from_luma) {
                const int mixed = v * g_.luma_mult[p - 1] + row[x] * g_.mult[p - 1];
                v = clip_px((mixed >> 6) + g_.offset[p - 1] * (1 << (bd_ - 8)), max);
            }
            row[x] = static_cast<Px>(std::clamp(row[x] + round2(scale(p, v) * noise[x], g_.scaling_shift), lo, hi));
        }
    }

    const FilmGrain& g_;
    const int bd_, planes_, ss_x_, ss_y_, min_, max_;
    uint32_t random_ = 0;
    int16_t grain_[3][kGrainH][kGrainW] = {};
    uint8_t scaling_[3][257] = {};
    std::vector<int16_t> stripe_[3][2];
};

#undef AV1_INLINE_LAMBDA
#undef AV1_INLINE

} // namespace media::av1_detail

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
