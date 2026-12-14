// Software pipeline pixel format conversion: per-format pack/unpack templates and half floats
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/endian.h"
#include "core/pipe.h"
#include "core/shader/fmath.h"

namespace gpu::sw {

// Base + Mem offset as integer arithmetic: a null base means Mem.vram holds CPU addresses.
template <class T> T* mem_at(T* base, uint64_t off) { return reinterpret_cast<T*>(reinterpret_cast<uintptr_t>(base) + off); }

using abi::PipeFmt;

inline uint16_t ld16(const uint8_t* p) {
    uint16_t v;
    __builtin_memcpy(&v, p, 2);
    return abi::le16_to_cpu(v);
}
inline uint32_t ld32(const uint8_t* p) {
    uint32_t v;
    __builtin_memcpy(&v, p, 4);
    return abi::le32_to_cpu(v);
}
inline float ldf(const uint8_t* p) { return fmath::from_bits(ld32(p)); }
inline void st16(uint8_t* p, uint16_t v) {
    v = abi::cpu_to_le16(v);
    __builtin_memcpy(p, &v, 2);
}
inline void st32(uint8_t* p, uint32_t v) {
    v = abi::cpu_to_le32(v);
    __builtin_memcpy(p, &v, 4);
}
inline void stf(uint8_t* p, float f) { st32(p, fmath::bits(f)); }

// Round to nearest even, Inf / NaN preserved, overflow to Inf, denormals produced.
inline uint16_t f2h(float f) {
    const uint32_t x = fmath::bits(f), s = (x >> 16) & 0x8000u, ax = x & 0x7fffffffu;
    if (ax >= 0x7f800000u) return static_cast<uint16_t>(s | 0x7c00u | (ax > 0x7f800000u ? 0x200u : 0u));
    if (ax >= 0x477ff000u) return static_cast<uint16_t>(s | 0x7c00u);
    if (ax < 0x38800000u) {
        if (ax < 0x33000000u) return static_cast<uint16_t>(s);
        const uint32_t m = (ax & 0x7fffffu) | 0x800000u, sh = 126u - (ax >> 23);
        uint32_t h = m >> sh;
        const uint32_t rem = m & ((1u << sh) - 1), half = 1u << (sh - 1);
        if (rem > half || (rem == half && (h & 1))) ++h;
        return static_cast<uint16_t>(s | h);
    }
    uint32_t h = (ax >> 13) - (112u << 10);
    const uint32_t rem = ax & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (h & 1))) ++h;
    return static_cast<uint16_t>(s | h);
}

inline float h2f(uint16_t h) {
    const uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1fu, m = h & 0x3ffu;
    if (!e) {
        const float v = static_cast<float>(m) * (1.0f / 16777216.0f);
        return s ? -v : v;
    }
    if (e == 31) return fmath::from_bits(s | 0x7f800000u | (m << 13));
    return fmath::from_bits(s | ((e + 112u) << 23) | (m << 13));
}

namespace detail {
struct U8Table {
    float v[256];
};
constexpr U8Table make_u8() {
    U8Table t{};
    for (int i = 0; i < 256; ++i) t.v[i] = static_cast<float>(i) / 255.0f;
    return t;
}
inline constexpr U8Table kU8 = make_u8();
} // namespace detail

inline float un8(uint32_t v) { return detail::kU8.v[v & 0xff]; }
inline float unorm_f(uint32_t v, uint32_t max) { return static_cast<float>(v) / static_cast<float>(max); }
// Exact round to nearest (max < 2^24); without SSE2 in integer math, as x87 float to integer conversion is slow
inline uint32_t unorm(float f, uint32_t max) {
#ifdef __SSE2__
    return static_cast<uint32_t>(static_cast<int32_t>(static_cast<double>(fmath::clamp(f, 0.0f, 1.0f)) * max + 0.5));
#else
    const uint32_t u = fmath::bits(f), e = u >> 23;
    if (u >= 0x3f800000u) return u < 0x7f800001u ? max : 0; // >= 1, +Inf; NaN and negative give 0
    if (e < 127 - 33) return 0;
    const uint32_t sh = 150 - e;
    return static_cast<uint32_t>((static_cast<uint64_t>((u & 0x7fffffu) | 0x800000u) * max + (1ull << (sh - 1))) >> sh);
#endif
}
inline uint32_t unorm24(float f) { return unorm(f, 16777215u); }

// Color render target formats (also sampled); missing components read as 0, alpha as 1.
template <PipeFmt F> struct Px;

template <> struct Px<PipeFmt::kB8G8R8A8Unorm> {
    static constexpr uint32_t kBytes = 4;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) { o[0] = un8(p[2]), o[1] = un8(p[1]), o[2] = un8(p[0]), o[3] = un8(p[3]); }
    static void pack(const float c[4], uint8_t* p) {
        p[0] = static_cast<uint8_t>(unorm(c[2], 255)), p[1] = static_cast<uint8_t>(unorm(c[1], 255));
        p[2] = static_cast<uint8_t>(unorm(c[0], 255)), p[3] = static_cast<uint8_t>(unorm(c[3], 255));
    }
};
template <> struct Px<PipeFmt::kR8G8B8A8Unorm> {
    static constexpr uint32_t kBytes = 4;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) { o[0] = un8(p[0]), o[1] = un8(p[1]), o[2] = un8(p[2]), o[3] = un8(p[3]); }
    static void pack(const float c[4], uint8_t* p) {
        for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(unorm(c[i], 255));
    }
};
template <> struct Px<PipeFmt::kB5G6R5Unorm> {
    static constexpr uint32_t kBytes = 2;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) {
        const uint32_t v = ld16(p);
        o[0] = unorm_f(v >> 11, 31), o[1] = unorm_f((v >> 5) & 63, 63), o[2] = unorm_f(v & 31, 31), o[3] = 1.0f;
    }
    static void pack(const float c[4], uint8_t* p) {
        st16(p, static_cast<uint16_t>(unorm(c[0], 31) << 11 | unorm(c[1], 63) << 5 | unorm(c[2], 31)));
    }
};
template <> struct Px<PipeFmt::kB4G4R4A4Unorm> {
    static constexpr uint32_t kBytes = 2;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) {
        const uint32_t v = ld16(p);
        o[0] = unorm_f((v >> 8) & 15, 15), o[1] = unorm_f((v >> 4) & 15, 15), o[2] = unorm_f(v & 15, 15);
        o[3] = unorm_f(v >> 12, 15);
    }
    static void pack(const float c[4], uint8_t* p) {
        st16(p, static_cast<uint16_t>(unorm(c[3], 15) << 12 | unorm(c[0], 15) << 8 | unorm(c[1], 15) << 4 | unorm(c[2], 15)));
    }
};
template <> struct Px<PipeFmt::kB5G5R5A1Unorm> {
    static constexpr uint32_t kBytes = 2;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) {
        const uint32_t v = ld16(p);
        o[0] = unorm_f((v >> 10) & 31, 31), o[1] = unorm_f((v >> 5) & 31, 31), o[2] = unorm_f(v & 31, 31);
        o[3] = static_cast<float>(v >> 15);
    }
    static void pack(const float c[4], uint8_t* p) {
        st16(p, static_cast<uint16_t>(unorm(c[3], 1) << 15 | unorm(c[0], 31) << 10 | unorm(c[1], 31) << 5 | unorm(c[2], 31)));
    }
};
template <> struct Px<PipeFmt::kR8Unorm> {
    static constexpr uint32_t kBytes = 1;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) { o[0] = un8(p[0]), o[1] = o[2] = 0.0f, o[3] = 1.0f; }
    static void pack(const float c[4], uint8_t* p) { p[0] = static_cast<uint8_t>(unorm(c[0], 255)); }
};
template <> struct Px<PipeFmt::kR8G8Unorm> {
    static constexpr uint32_t kBytes = 2;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) { o[0] = un8(p[0]), o[1] = un8(p[1]), o[2] = 0.0f, o[3] = 1.0f; }
    static void pack(const float c[4], uint8_t* p) {
        p[0] = static_cast<uint8_t>(unorm(c[0], 255)), p[1] = static_cast<uint8_t>(unorm(c[1], 255));
    }
};
template <> struct Px<PipeFmt::kR16G16B16A16Float> {
    static constexpr uint32_t kBytes = 8;
    static constexpr bool kUnorm = false;
    static void unpack(const uint8_t* p, float o[4]) {
        for (int i = 0; i < 4; ++i) o[i] = h2f(ld16(p + 2 * i));
    }
    static void pack(const float c[4], uint8_t* p) {
        for (int i = 0; i < 4; ++i) st16(p + 2 * i, f2h(c[i]));
    }
};
template <> struct Px<PipeFmt::kR32G32B32A32Float> {
    static constexpr uint32_t kBytes = 16;
    static constexpr bool kUnorm = false;
    static void unpack(const uint8_t* p, float o[4]) {
        for (int i = 0; i < 4; ++i) o[i] = ldf(p + 4 * i);
    }
    static void pack(const float c[4], uint8_t* p) {
        for (int i = 0; i < 4; ++i) stf(p + 4 * i, c[i]);
    }
};
template <> struct Px<PipeFmt::kR32Float> {
    static constexpr uint32_t kBytes = 4;
    static constexpr bool kUnorm = false;
    static void unpack(const uint8_t* p, float o[4]) { o[0] = ldf(p), o[1] = o[2] = 0.0f, o[3] = 1.0f; }
    static void pack(const float c[4], uint8_t* p) { stf(p, c[0]); }
};
template <> struct Px<PipeFmt::kR16Float> {
    static constexpr uint32_t kBytes = 2;
    static constexpr bool kUnorm = false;
    static void unpack(const uint8_t* p, float o[4]) { o[0] = h2f(ld16(p)), o[1] = o[2] = 0.0f, o[3] = 1.0f; }
    static void pack(const float c[4], uint8_t* p) { st16(p, f2h(c[0])); }
};
template <> struct Px<PipeFmt::kR10G10B10A2Unorm> {
    static constexpr uint32_t kBytes = 4;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) {
        const uint32_t v = ld32(p);
        o[0] = unorm_f(v & 1023, 1023), o[1] = unorm_f((v >> 10) & 1023, 1023), o[2] = unorm_f((v >> 20) & 1023, 1023);
        o[3] = unorm_f(v >> 30, 3);
    }
    static void pack(const float c[4], uint8_t* p) {
        st32(p, unorm(c[0], 1023) | unorm(c[1], 1023) << 10 | unorm(c[2], 1023) << 20 | unorm(c[3], 3) << 30);
    }
};
// Depth formats sampled as textures read (d, 0, 0, 1).
template <> struct Px<PipeFmt::kZ16Unorm> {
    static constexpr uint32_t kBytes = 2;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) { o[0] = unorm_f(ld16(p), 65535), o[1] = o[2] = 0.0f, o[3] = 1.0f; }
};
template <> struct Px<PipeFmt::kZ24UnormS8Uint> {
    static constexpr uint32_t kBytes = 4;
    static constexpr bool kUnorm = true;
    static void unpack(const uint8_t* p, float o[4]) {
        o[0] = static_cast<float>(static_cast<double>(ld32(p) & 0xffffffu) / 16777215.0), o[1] = o[2] = 0.0f, o[3] = 1.0f;
    }
};
template <> struct Px<PipeFmt::kZ32Float> {
    static constexpr uint32_t kBytes = 4;
    static constexpr bool kUnorm = false;
    static void unpack(const uint8_t* p, float o[4]) { o[0] = ldf(p), o[1] = o[2] = 0.0f, o[3] = 1.0f; }
};

// Bit ranges of the R, G, B, A channels inside a pixel (width 0 = absent).
struct ChanLayout {
    uint8_t off[4], bits[4];
};
inline bool chan_layout(PipeFmt f, ChanLayout& l) {
    switch (f) {
    case PipeFmt::kB8G8R8A8Unorm: l = {{16, 8, 0, 24}, {8, 8, 8, 8}}; return true;
    case PipeFmt::kR8G8B8A8Unorm: l = {{0, 8, 16, 24}, {8, 8, 8, 8}}; return true;
    case PipeFmt::kB5G6R5Unorm: l = {{11, 5, 0, 0}, {5, 6, 5, 0}}; return true;
    case PipeFmt::kB4G4R4A4Unorm: l = {{8, 4, 0, 12}, {4, 4, 4, 4}}; return true;
    case PipeFmt::kB5G5R5A1Unorm: l = {{10, 5, 0, 15}, {5, 5, 5, 1}}; return true;
    case PipeFmt::kR8Unorm: l = {{0, 0, 0, 0}, {8, 0, 0, 0}}; return true;
    case PipeFmt::kR8G8Unorm: l = {{0, 8, 0, 0}, {8, 8, 0, 0}}; return true;
    case PipeFmt::kR16G16B16A16Float: l = {{0, 16, 32, 48}, {16, 16, 16, 16}}; return true;
    case PipeFmt::kR32G32B32A32Float: l = {{0, 32, 64, 96}, {32, 32, 32, 32}}; return true;
    case PipeFmt::kR32Float: l = {{0, 0, 0, 0}, {32, 0, 0, 0}}; return true;
    case PipeFmt::kR16Float: l = {{0, 0, 0, 0}, {16, 0, 0, 0}}; return true;
    case PipeFmt::kR10G10B10A2Unorm: l = {{0, 10, 20, 30}, {10, 10, 10, 2}}; return true;
    default: return false;
    }
}

// Little-endian byte mask of the channels selected by cmask (bit 0 = R .. bit 3 = A).
inline void chan_mask(const ChanLayout& l, uint8_t cmask, uint8_t out[16]) {
    for (int i = 0; i < 16; ++i) out[i] = 0;
    for (int c = 0; c < 4; ++c)
        if (cmask >> c & 1)
            for (uint32_t b = l.off[c]; b < uint32_t{l.off[c]} + l.bits[c]; ++b) out[b >> 3] |= static_cast<uint8_t>(1u << (b & 7));
}

} // namespace gpu::sw
