// Conversion of decoded AV1 pictures to RGBA with 8 bits (matrix coefficients of ITU-T H.273)
// Copyright (C) 2026-2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "media/video_av1_dsp.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpsabi" // the vector functions are all inline
#endif

namespace media::av1_detail {

// All samples are brought to 12 bits, where the products with these factors have 17 fractional bits
struct RgbMatrix {
    static constexpr int kShift = 17;
    int offset[3] = {};       // of Y, U and V
    int16_t factor[3][3] = {}; // of them for R, G and B

    RgbMatrix(int primaries, int matrix, bool full_range, int bit_depth, bool mono) {
        const double full = ((1 << bit_depth) - 1) << (12 - bit_depth), one = 255.0 * (1 << kShift);
        const double luma = one / (full_range ? full : 219 * 16), chroma = one / (full_range ? full : 224 * 16);
        const auto fix = [](double v) { return static_cast<int16_t>(v < 0 ? v - 0.5 : v + 0.5); };
        const auto set = [&](int c, double y, double u, double v) {
            factor[c][0] = fix(y);
            factor[c][1] = fix(mono ? 0 : u);
            factor[c][2] = fix(mono ? 0 : v);
        };
        offset[0] = full_range ? 0 : 256;
        offset[1] = offset[2] = 2048;
        if (matrix == 0 && !mono) { // the planes are G, B and R
            offset[1] = offset[2] = offset[0];
            set(0, 0, 0, luma);
            set(1, luma, 0, 0);
            set(2, 0, luma, 0);
            return;
        }
        if (matrix == 8) { // YCgCo, made of RGB that has its range already
            set(0, luma, -luma, luma);
            set(1, luma, luma, 0);
            set(2, luma, -luma, -luma);
            return;
        }
        double kr = 0.299, kb = 0.114;
        if (matrix == 12) { // derived from the primaries
            static constexpr struct { int primaries; double kr, kb; } kPrimaries[] = {
                {1, 0.2126, 0.0722}, {4, 0.2989, 0.1144}, {5, 0.2220, 0.0713}, {6, 0.2124, 0.0866}, {7, 0.2124, 0.0866},
                {9, 0.2627, 0.0593}, {11, 0.2095, 0.0689}, {12, 0.2290, 0.0793},
            };
            for (const auto& p : kPrimaries) {
                if (p.primaries != primaries) continue;
                kr = p.kr;
                kb = p.kb;
            }
        } else if (matrix == 1) {
            kr = 0.2126, kb = 0.0722;
        } else if (matrix == 4) {
            kr = 0.30, kb = 0.11;
        } else if (matrix == 7) {
            kr = 0.212, kb = 0.087;
        } else if (matrix == 9 || matrix == 10) {
            kr = 0.2627, kb = 0.0593;
        }
        const double kg = 1 - kr - kb;
        set(0, luma, 0, 2 * (1 - kr) * chroma);
        set(1, luma, -2 * (1 - kb) * kb / kg * chroma, -2 * (1 - kr) * kr / kg * chroma);
        set(2, luma, 2 * (1 - kb) * chroma, 0);
    }
};

// Vertical 3:1 interpolation. Keep one chroma row at its native width,
// with a duplicate on either end for horizontal interpolation.
inline void chroma_row(int16_t* row, const Px* near, const Px* far, int width) {
    for (int x = 0; x < width; x += 8) {
        const I16x8 a = load<I16x8>(near + x);
        store(row + x, a + a + a + load<I16x8>(far + x));
    }
    row[-1] = row[0];
    row[width] = row[width - 1];
}

struct RgbSource {
    const Px* plane[3];
    ptrdiff_t stride[3];
    int width, height, bit_depth, ss_x, ss_y;
    bool mono;
};

// Linear RGBA for the media API or separate little-endian XRGB rows
// for display uploads. Rows can be split across command buffers.
struct RgbTarget {
    uint8_t* rgba;
    ptrdiff_t stride;
    uint8_t* const* bgra_rows;
};

template<bool Yuv>
inline void rgb_rows(const RgbSource& s, const RgbMatrix& m, RgbTarget target, int first, int end) {
    const int w = s.width, up = 12 - s.bit_depth;
    const bool bgra = target.bgra_rows != nullptr;
    const int cw = (w + s.ss_x) >> s.ss_x;
    const size_t room = static_cast<size_t>(cw) + 32;
    std::vector<int16_t> rows(2 * room);
    int16_t* const urow = rows.data() + 8;
    int16_t* const vrow = urow + room;
    const int down = s.bit_depth - 8;
    const auto round = reinterpret_cast<U16x8>(splat(down ? 1 << (down - 1) : 0));
    const auto chroma = [&](const int16_t* row, int x) __attribute__((always_inline)) {
        U16x8 v;
        if (s.ss_x) {
            // Four chroma samples supply eight output pixels. Interpolate
            // just before conversion so no full-width scratch row is needed.
            const auto c = load<U16x8>(row + x / 2 - 1);
            const auto mid = __builtin_shufflevector(c, c, 1, 1, 2, 2, 3, 3, 4, 4);
            v = mid + mid + mid + __builtin_shufflevector(c, c, 0, 2, 1, 3, 2, 4, 3, 5);
        } else v = load<U16x8>(row + x) << 2;
        return reinterpret_cast<I16x8>((v + round) >> down);
    };
    const I16x8 yo = splat(m.offset[0]), uo = splat(m.offset[1]), vo = splat(m.offset[2]), full = splat(255);
    const auto pixel_pair = [](I16x8 a, I16x8 b) {
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        return (a << 8) | b;
#else
        return a | (b << 8);
#endif
    };
    const auto pair = [](int a, int b) { return I16x8{int16_t(a), int16_t(b), int16_t(a), int16_t(b), int16_t(a), int16_t(b), int16_t(a), int16_t(b)}; };
    I16x8 yu[3], v1[3];
    // The second pair holds the factor of V and half of the rounding
    for (int c = 0; c < 3; ++c) {
        yu[c] = pair(m.factor[c][0], m.factor[c][1]);
        v1[c] = pair(m.factor[c][2], 1 << 14);
    }
    const int cy = m.factor[1][0], crv = m.factor[0][2], cgu = m.factor[1][1], cgv = m.factor[1][2], cbu = m.factor[2][1];
    for (int y = first; y < end; ++y) {
        const Px* luma = s.plane[0] + y * s.stride[0];
        if (!s.mono) {
            const int ch = (s.height + s.ss_y) >> s.ss_y, near = y >> s.ss_y;
            const int far = s.ss_y ? std::clamp(near + (y & 1 ? 1 : -1), 0, ch - 1) : near;
            for (int p = 1; p < 3; ++p) {
                chroma_row(p == 1 ? urow : vrow, s.plane[p] + near * s.stride[p], s.plane[p] + far * s.stride[p], cw);
            }
        }
        uint8_t* dst = bgra ? target.bgra_rows[y] : target.rgba + y * target.stride;
        for (int x = 0; x < w; x += 8) {
            const I16x8 yy = (load<I16x8>(luma + x) << up) - yo;
            const I16x8 u = chroma(urow, x) - uo, v = chroma(vrow, x) - vo;
            I16x8 rgb[3];
            if constexpr (Yuv) {
                // Share luma and rounding across the channels. Red has no U
                // contribution and blue has no V contribution.
                I32x4 values[3][2];
                unroll<2>([&](auto i) __attribute__((always_inline)) {
                    const auto widen = [](I16x8 a) __attribute__((always_inline)) {
                        constexpr int j = decltype(i)::v * 4;
                        return __builtin_convertvector(__builtin_shufflevector(a, a, j, j + 1, j + 2, j + 3), I32x4);
                    };
                    const I32x4 base = splat32(1 << (RgbMatrix::kShift - 1)) + widen(yy) * cy;
                    values[0][i.v] = base + widen(v) * crv;
                    values[1][i.v] = base + widen(u) * cgu + widen(v) * cgv;
                    values[2][i.v] = base + widen(u) * cbu;
                });
                for (int c = 0; c < 3; ++c) {
                    const auto* t = values[c];
                    rgb[c] = vclip(narrow(t[0] >> RgbMatrix::kShift, t[1] >> RgbMatrix::kShift), I16x8{}, full);
                }
            } else {
                const I16x8 four = splat(4);
                const I16x8 a_lo = zip_lo(yy, u), a_hi = zip_hi(yy, u), b_lo = zip_lo(v, four), b_hi = zip_hi(v, four);
                for (int c = 0; c < 3; ++c) {
                    const I32x4 lo = madd(a_lo, yu[c]) + madd(b_lo, v1[c]), hi = madd(a_hi, yu[c]) + madd(b_hi, v1[c]);
                    rgb[c] = vclip(narrow(lo >> RgbMatrix::kShift, hi >> RgbMatrix::kShift), I16x8{}, full);
                }
            }
            const I16x8 rg = pixel_pair(rgb[bgra ? 2 : 0], rgb[1]), ba = pixel_pair(rgb[bgra ? 0 : 2], full);
            const I16x8 lo = zip_lo(rg, ba), hi = zip_hi(rg, ba);
            if (x + 8 <= w) {
                store(dst + x * 4, lo);
                store(dst + x * 4 + 16, hi);
            } else {
                const I16x8 tail[2] = {lo, hi};
                std::memcpy(dst + x * 4, tail, static_cast<size_t>(w - x) * 4);
            }
        }
    }
}

// The planes need 8 readable samples behind each row. Each worker may take
// any [first, end) range, including odd rows.
inline void convert_rows(const RgbSource& s, const RgbMatrix& m, RgbTarget target, int first, int end) {
#if !defined(__SSE2__)
    const bool yuv = !m.factor[0][1] && !m.factor[2][2] &&
                     m.factor[0][0] == m.factor[1][0] && m.factor[2][0] == m.factor[1][0];
    if (yuv) return rgb_rows<true>(s, m, target, first, end);
#endif
    // Use paired dot products for general matrices and targets with PMADDWD.
    rgb_rows<false>(s, m, target, first, end);
}

inline void convert_to_rgba(const RgbSource& s, const RgbMatrix& m, uint8_t* out) {
    convert_rows(s, m, {out, 4 * s.width, nullptr}, 0, s.height);
}

} // namespace media::av1_detail

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
