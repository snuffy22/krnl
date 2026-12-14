// Software pipeline texture sampling: wrap modes, filtering, mipmapping, cube maps, shadow compare, BC1-3
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/util/sw_tex.h"
#include "core/util/sw_fmt.h"

namespace gpu::sw {
namespace {

namespace fm = gpu::fmath;
using abi::PipeCompare;
using abi::PipeFilter;
using abi::PipeMipFilter;
using abi::PipeWrap;
using shader::Op;
using shader::TexRet;
using shader::TexTarget;
using shader::interp::kLanes;
using shader::interp::Reg;
using shader::interp::TexReq;

constexpr uint8_t kNo = 0xff;
constexpr uint32_t kMaxExtent = 1u << 16;

uint32_t mip(uint32_t v, uint32_t l) { return l < 32 && (v >> l) ? v >> l : 1; }

// Coordinate layout of an IR texture target: coordinate count, layer and reference components.
struct Target {
    uint8_t dims, layer, ref;
    bool cube, rect;
};

Target target_info(TexTarget t) {
    switch (t) {
    case TexTarget::k1D: return {1, kNo, kNo, false, false};
    case TexTarget::k2D: return {2, kNo, kNo, false, false};
    case TexTarget::k3D: return {3, kNo, kNo, false, false};
    case TexTarget::kCube: return {3, kNo, kNo, true, false};
    case TexTarget::k1DArray: return {1, 1, kNo, false, false};
    case TexTarget::k2DArray: return {2, 2, kNo, false, false};
    case TexTarget::kCubeArray: return {3, 3, kNo, true, false};
    case TexTarget::kRect: return {2, kNo, kNo, false, true};
    case TexTarget::kShadow1D: return {1, kNo, 1, false, false};
    case TexTarget::kShadow2D: return {2, kNo, 2, false, false};
    case TexTarget::kShadowCube: return {3, kNo, 3, true, false};
    case TexTarget::kShadow2DArray: return {2, 2, 3, false, false};
    }
    return {2, kNo, kNo, false, false};
}

inline float f(uint32_t u) { return fm::from_bits(u); }

int32_t f2i(float v) {
    if (fm::isnan(v)) return 0;
    if (v >= 2147483648.0f) return 0x7fffffff;
    if (v <= -2147483648.0f) return static_cast<int32_t>(0x80000000u);
    return static_cast<int32_t>(v);
}
uint32_t f2u(float v) {
    if (!(v > 0.0f)) return 0;
    if (v >= 4294967296.0f) return 0xffffffffu;
    return static_cast<uint32_t>(v);
}

// Texel index after wrapping, or -1 for the border color.
inline int32_t wrap(int32_t i, int32_t n, PipeWrap m) {
    switch (m) {
    case PipeWrap::kRepeat: {
        if (!(n & (n - 1))) return i & (n - 1);
        const int32_t r = i % n;
        return r < 0 ? r + n : r;
    }
    case PipeWrap::kMirroredRepeat: {
        int32_t r = i % (2 * n);
        if (r < 0) r += 2 * n;
        return r < n ? r : 2 * n - 1 - r;
    }
    case PipeWrap::kClampToBorder: return i < 0 || i >= n ? -1 : i;
    case PipeWrap::kMirrorClampToEdge: {
        const int32_t j = i < 0 ? -1 - i : i;
        return j < n ? j : n - 1;
    }
    default: return i < 0 ? 0 : i >= n ? n - 1 : i;
    }
}

inline bool compare(uint32_t func, float ref, float d) {
    switch (static_cast<PipeCompare>(func)) {
    case PipeCompare::kNever: return false;
    case PipeCompare::kLess: return ref < d;
    case PipeCompare::kEqual: return ref == d;
    case PipeCompare::kLessEqual: return ref <= d;
    case PipeCompare::kGreater: return ref > d;
    case PipeCompare::kNotEqual: return ref != d;
    case PipeCompare::kGreaterEqual: return ref >= d;
    default: return true;
    }
}

// Color of texel i (0..15) of a BC1-style color block; four: always 4-color mode (BC2/BC3).
void bc_color(const uint8_t* b, uint32_t i, bool four, float o[4]) {
    const uint32_t c0 = ld16(b), c1 = ld16(b + 2), sel = (ld32(b + 4) >> (2 * i)) & 3;
    float e[2][3];
    const uint32_t cc[2] = {c0, c1};
    for (int k = 0; k < 2; ++k)
        e[k][0] = unorm_f(cc[k] >> 11, 31), e[k][1] = unorm_f((cc[k] >> 5) & 63, 63), e[k][2] = unorm_f(cc[k] & 31, 31);
    o[3] = 1.0f;
    if (sel < 2) {
        for (int k = 0; k < 3; ++k) o[k] = e[sel][k];
    } else if (four || c0 > c1) {
        const float w = sel == 2 ? 1.0f / 3.0f : 2.0f / 3.0f;
        for (int k = 0; k < 3; ++k) o[k] = e[0][k] + (e[1][k] - e[0][k]) * w;
    } else if (sel == 2) {
        for (int k = 0; k < 3; ++k) o[k] = (e[0][k] + e[1][k]) * 0.5f;
    } else {
        o[0] = o[1] = o[2] = o[3] = 0.0f;
    }
}

float bc3_alpha(const uint8_t* b, uint32_t i) {
    const uint32_t a0 = b[0], a1 = b[1];
    const uint64_t bits = ld32(b + 2) | uint64_t{ld16(b + 6)} << 32;
    const uint32_t sel = static_cast<uint32_t>(bits >> (3 * i)) & 7;
    if (sel == 0) return un8(a0);
    if (sel == 1) return un8(a1);
    if (a0 > a1) return (static_cast<float>((8 - sel) * a0 + (sel - 1) * a1) / 7.0f) / 255.0f;
    if (sel == 6) return 0.0f;
    if (sel == 7) return 1.0f;
    return (static_cast<float>((6 - sel) * a0 + (sel - 1) * a1) / 5.0f) / 255.0f;
}

template <PipeFmt F> void fetch_texel(const TexUnit& u, const TexLevel& lv, uint32_t x, uint32_t y, uint32_t layer, float o[4]) {
    const uint8_t* row = u.base + lv.off + layer * lv.slice;
    if constexpr (F == PipeFmt::kBc1Unorm || F == PipeFmt::kBc2Unorm || F == PipeFmt::kBc3Unorm) {
        const uint8_t* b = row + uint64_t{y >> 2} * lv.pitch + (x >> 2) * (F == PipeFmt::kBc1Unorm ? 8u : 16u);
        const uint32_t i = (y & 3) * 4 + (x & 3);
        if constexpr (F == PipeFmt::kBc1Unorm) {
            bc_color(b, i, false, o);
        } else if constexpr (F == PipeFmt::kBc2Unorm) {
            bc_color(b + 8, i, true, o);
            o[3] = unorm_f((b[i >> 1] >> (4 * (i & 1))) & 15, 15);
        } else {
            bc_color(b + 8, i, true, o);
            o[3] = bc3_alpha(b, i);
        }
    } else {
        Px<F>::unpack(row + uint64_t{y} * lv.pitch + uint64_t{x} * Px<F>::kBytes, o);
    }
}

// Filters one level in texel space (c already scaled by the level extent).
template <PipeFmt F>
void sample_level(const TexUnit& u, uint32_t level, const float c[3], uint32_t layer, bool linear, float ref, float out[4]) {
    const TexLevel& lv = u.lv[level];
    const uint32_t dims = u.dims;
    if (!lv.ok || (dims < 3 && layer >= lv.d)) {
        out[0] = out[1] = out[2] = 0.0f, out[3] = 1.0f;
        return;
    }
    const int32_t n[3] = {static_cast<int32_t>(lv.w), static_cast<int32_t>(lv.h), static_cast<int32_t>(lv.d)};
    int32_t i0[3] = {0, 0, 0}, i1[3] = {0, 0, 0};
    float w[3] = {0.0f, 0.0f, 0.0f};
    for (uint32_t k = 0; k < dims; ++k) {
        float x = fm::isnan(c[k]) ? 0.0f : fm::clamp(c[k], -16777216.0f, 16777216.0f);
        if (linear) x -= 0.5f;
        const float fl = fm::floor(x);
        const int32_t i = static_cast<int32_t>(fl);
        i0[k] = wrap(i, n[k], u.wrap[k]);
        if (linear) w[k] = x - fl, i1[k] = wrap(i + 1, n[k], u.wrap[k]);
    }
    auto tap = [&](int32_t x, int32_t y, int32_t z, float o[4]) {
        if (x < 0 || y < 0 || z < 0) {
            for (int k = 0; k < 4; ++k) o[k] = u.samp.border[k];
        } else {
            fetch_texel<F>(u, lv, static_cast<uint32_t>(x), static_cast<uint32_t>(y),
                           dims == 3 ? static_cast<uint32_t>(z) : layer, o);
        }
        if (u.compare) o[0] = compare(u.samp.compare, ref, o[0]) ? 1.0f : 0.0f, o[1] = o[2] = 0.0f, o[3] = 1.0f;
    };
    if (!linear) {
        tap(i0[0], i0[1], i0[2], out);
        return;
    }
    if (dims == 2) {
        float a[4], b[4], c2[4], d[4];
        tap(i0[0], i0[1], 0, a), tap(i1[0], i0[1], 0, b), tap(i0[0], i1[1], 0, c2), tap(i1[0], i1[1], 0, d);
        for (int k = 0; k < 4; ++k) {
            const float t0 = a[k] + (b[k] - a[k]) * w[0], t1 = c2[k] + (d[k] - c2[k]) * w[0];
            out[k] = t0 + (t1 - t0) * w[1];
        }
        return;
    }
    for (int k = 0; k < 4; ++k) out[k] = 0.0f;
    const uint32_t taps = 1u << dims;
    for (uint32_t t = 0; t < taps; ++t) {
        float wt = 1.0f, o[4];
        int32_t idx[3];
        for (uint32_t k = 0; k < 3; ++k) {
            const bool hi = k < dims && (t >> k & 1);
            idx[k] = hi ? i1[k] : i0[k];
            if (k < dims) wt *= hi ? w[k] : 1.0f - w[k];
        }
        if (wt == 0.0f) continue;
        tap(idx[0], idx[1], idx[2], o);
        for (int k = 0; k < 4; ++k) out[k] += o[k] * wt;
    }
}

struct FmtFns {
    TexLevelFn sample;
    TexFetchFn fetch;
};

template <PipeFmt F> constexpr FmtFns fns() { return {sample_level<F>, fetch_texel<F>}; }

bool select_fns(PipeFmt f, FmtFns& o) {
    switch (f) {
#define SW_TEX_FMT(x)                                                                                                  \
    case PipeFmt::x: o = fns<PipeFmt::x>(); return true;
        SW_TEX_FMT(kB8G8R8A8Unorm) SW_TEX_FMT(kR8G8B8A8Unorm) SW_TEX_FMT(kB5G6R5Unorm) SW_TEX_FMT(kB4G4R4A4Unorm)
        SW_TEX_FMT(kB5G5R5A1Unorm) SW_TEX_FMT(kR8Unorm) SW_TEX_FMT(kR8G8Unorm) SW_TEX_FMT(kR16G16B16A16Float)
        SW_TEX_FMT(kR32G32B32A32Float) SW_TEX_FMT(kR32Float) SW_TEX_FMT(kR16Float) SW_TEX_FMT(kR10G10B10A2Unorm)
        SW_TEX_FMT(kZ16Unorm) SW_TEX_FMT(kZ24UnormS8Uint) SW_TEX_FMT(kZ32Float) SW_TEX_FMT(kBc1Unorm)
        SW_TEX_FMT(kBc2Unorm) SW_TEX_FMT(kBc3Unorm)
#undef SW_TEX_FMT
    default: return false;
    }
}

void init_unit(TexStage& ts, uint32_t un) {
    TexUnit& u = ts.unit[un];
    u = TexUnit{};
    const pipe::TexBinding& b = ts.binds[un];
    const pipe::Texture& t = b.tex;
    FmtFns fn;
    if (!b.bound() || !pipe::fmt_is_texture(t.fmt) || !select_fns(t.fmt, fn) || !t.width || !t.height ||
        t.width > kMaxExtent || t.height > kMaxExtent || t.depth > kMaxExtent || t.mem.vram > ts.vram_size)
        return;
    const uint64_t size = t.mem.size < ts.vram_size - t.mem.vram ? t.mem.size : ts.vram_size - t.mem.vram;
    const bool is3d = t.target == abi::PipeTexTarget::k3D;
    const uint32_t depth = t.depth ? t.depth : 1;
    uint32_t maxdim = t.width > t.height ? t.width : t.height, possible = 1;
    if (is3d && depth > maxdim) maxdim = depth;
    while (maxdim >> possible) ++possible;
    u.base = mem_at(ts.vram, t.mem.vram), u.tex = t, u.samp = b.samp;
    u.levels = t.levels ? (t.levels < possible ? t.levels : possible) : 1;
    const pipe::FmtInfo& fi = pipe::fmt_info(t.fmt);
    for (uint32_t l = 0; l < u.levels; ++l) {
        TexLevel& lv = u.lv[l];
        lv.w = mip(t.width, l), lv.h = mip(t.height, l), lv.d = is3d ? mip(depth, l) : depth;
        lv.off = pipe::linear_offset(t, l, 0);
        lv.slice = pipe::level_bytes(t.fmt, t.width, t.height, l);
        lv.pitch = fi.compressed ? ((lv.w + 3) / 4) * fi.bytes : lv.w * fi.bytes;
        lv.ok = lv.off <= size && lv.slice * lv.d <= size - lv.off;
    }
    u.base_level = t.base_level < u.levels ? t.base_level : u.levels - 1;
    u.last_level = t.max_level < u.base_level ? u.base_level : (t.max_level < u.levels ? t.max_level : u.levels - 1);
    switch (t.target) {
    case abi::PipeTexTarget::k1D:
    case abi::PipeTexTarget::k1DArray: u.dims = 1; break;
    case abi::PipeTexTarget::k3D: u.dims = 3; break;
    default: u.dims = 2; break;
    }
    const bool cube = t.target == abi::PipeTexTarget::kCube || t.target == abi::PipeTexTarget::kCubeArray;
    for (int k = 0; k < 3; ++k) u.wrap[k] = cube ? PipeWrap::kClampToEdge : b.samp.wrap[k];
    u.compare = b.samp.compare <= static_cast<uint32_t>(PipeCompare::kAlways);
    u.sample = fn.sample, u.fetch = fn.fetch;
    u.ok = true;
}

// Cube face (0..5 = +X -X +Y -Y +Z -Z) and its normalized coordinates for direction d.
uint32_t cube_face(const float d[3]) {
    const float ax = fm::fabs(d[0]), ay = fm::fabs(d[1]), az = fm::fabs(d[2]);
    if (ax >= ay && ax >= az) return d[0] >= 0.0f ? 0 : 1;
    if (ay >= az) return d[1] >= 0.0f ? 2 : 3;
    return d[2] >= 0.0f ? 4 : 5;
}

void cube_st(const float d[3], uint32_t face, float& s, float& t) {
    float sc, tc, ma;
    switch (face) {
    case 0: sc = -d[2], tc = -d[1], ma = d[0]; break;
    case 1: sc = d[2], tc = -d[1], ma = -d[0]; break;
    case 2: sc = d[0], tc = d[2], ma = d[1]; break;
    case 3: sc = d[0], tc = -d[2], ma = -d[1]; break;
    case 4: sc = d[0], tc = -d[1], ma = d[2]; break;
    default: sc = -d[0], tc = -d[1], ma = -d[2]; break;
    }
    const float inv = ma > 0.0f ? 0.5f / ma : 0.0f;
    s = sc * inv + 0.5f, t = tc * inv + 0.5f;
}

float lod_from(const float dx[3], const float dy[3], uint32_t n) {
    float sx = 0.0f, sy = 0.0f;
    for (uint32_t k = 0; k < n; ++k) sx += dx[k] * dx[k], sy += dy[k] * dy[k];
    return 0.5f * fm::log2(sx > sy ? sx : sy);
}

void sample_lane(const TexUnit& u, bool rect, const float c[3], uint32_t layer, float lam, float ref, float out[4]) {
    const pipe::Sampler& s = u.samp;
    const float cthr = (s.mag == PipeFilter::kLinear && s.min == PipeFilter::kNearest && s.mip != PipeMipFilter::kNone) ? 0.5f : 0.0f;
    const bool minify = lam > cthr;
    const bool linear = (minify ? s.min : s.mag) == PipeFilter::kLinear;
    uint32_t l0 = u.base_level, l1 = l0;
    float frac = 0.0f;
    if (minify && !rect && s.mip != PipeMipFilter::kNone) {
        const float lc = lam < 64.0f ? lam : 64.0f;
        if (s.mip == PipeMipFilter::kNearest) {
            const uint32_t d = lc <= 0.5f ? 0 : static_cast<uint32_t>(fm::ceil(lc + 0.5f)) - 1;
            l0 = l1 = u.base_level + d < u.last_level ? u.base_level + d : u.last_level;
        } else {
            const float fl = lc > 0.0f ? fm::floor(lc) : 0.0f;
            const uint32_t d = static_cast<uint32_t>(fl);
            if (u.base_level + d >= u.last_level) {
                l0 = l1 = u.last_level;
            } else {
                l0 = u.base_level + d, l1 = l0 + 1, frac = lc > 0.0f ? lc - fl : 0.0f;
            }
        }
    }
    auto at = [&](uint32_t l, float o[4]) {
        const TexLevel& lv = u.lv[l];
        float tc[3] = {c[0], c[1], c[2]};
        if (!rect) tc[0] *= static_cast<float>(lv.w), tc[1] *= static_cast<float>(lv.h), tc[2] *= static_cast<float>(lv.d);
        u.sample(u, l, tc, layer, linear, ref, o);
    };
    at(l0, out);
    if (l1 != l0 && frac > 0.0f) {
        float o2[4];
        at(l1, o2);
        for (int k = 0; k < 4; ++k) out[k] += (o2[k] - out[k]) * frac;
    }
}

void write_lane(Reg& o, uint32_t l, const float v[4], const pipe::Texture* t, TexRet ret) {
    float sw[4];
    for (int k = 0; k < 4; ++k) {
        const uint8_t sel = t ? t->swizzle[k] : static_cast<uint8_t>(k);
        sw[k] = sel <= abi::kPipeSwzA ? v[sel] : sel == abi::kPipeSwz1 ? 1.0f : 0.0f;
    }
    for (int k = 0; k < 4; ++k)
        o.v[k][l] = ret == TexRet::kInt    ? static_cast<uint32_t>(f2i(sw[k]))
                    : ret == TexRet::kUint ? f2u(sw[k])
                                           : fm::bits(sw[k]);
}

void tex_size(const TexUnit& u, const Target& ti, TexTarget tt, const TexReq& q) {
    Reg& o = *q.dst;
    for (uint32_t l = 0; l < kLanes; ++l) {
        uint32_t r[4] = {0, 0, 0, 0};
        const int32_t lod = static_cast<int32_t>(q.src[0]->v[0][l]);
        if (u.ok && lod >= 0 && static_cast<uint32_t>(lod) <= u.last_level - u.base_level) {
            const TexLevel& lv = u.lv[u.base_level + static_cast<uint32_t>(lod)];
            r[0] = lv.w, r[3] = u.last_level - u.base_level + 1;
            if (tt == TexTarget::k1DArray) r[1] = lv.d;
            else if (ti.dims >= 2 || ti.cube) r[1] = lv.h;
            if (tt == TexTarget::k3D || tt == TexTarget::k2DArray || tt == TexTarget::kShadow2DArray) r[2] = lv.d;
            else if (tt == TexTarget::kCubeArray) r[2] = lv.d / 6;
        }
        for (int k = 0; k < 4; ++k) o.v[k][l] = r[k];
    }
}

void tex_fetch(const TexUnit& u, const Target& ti, const TexReq& q) {
    Reg& o = *q.dst;
    for (uint32_t l = 0; l < kLanes; ++l) {
        float v[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        const int32_t lod = static_cast<int32_t>(q.src[1]->v[0][l]);
        if ((q.lanes >> l & 1) && lod >= 0 && static_cast<uint32_t>(lod) <= u.last_level - u.base_level) {
            const TexLevel& lv = u.lv[u.base_level + static_cast<uint32_t>(lod)];
            const uint32_t x = q.src[0]->v[0][l], y = ti.dims >= 2 ? q.src[0]->v[1][l] : 0;
            const uint32_t z = u.dims == 3 ? q.src[0]->v[2][l] : (ti.layer != kNo ? q.src[0]->v[ti.layer][l] : 0);
            if (lv.ok && x < lv.w && y < lv.h && z < lv.d) u.fetch(u, lv, x, y, z, v);
        }
        write_lane(o, l, v, &u.tex, q.ret);
    }
}

} // namespace

void tex_stage_init(TexStage& ts, const uint8_t* vram, uint64_t vram_size, const pipe::TexBinding* binds) {
    ts.vram = vram, ts.vram_size = vram_size, ts.binds = binds, ts.ready = 0;
}

void tex_sample(void* stage, const TexReq& q) {
    TexStage& ts = *static_cast<TexStage*>(stage);
    const uint32_t un = q.unit % pipe::kMaxUnits;
    if (!(ts.ready >> un & 1)) init_unit(ts, un), ts.ready |= 1u << un;
    const TexUnit& u = ts.unit[un];
    const Target ti = target_info(q.target);
    Reg& o = *q.dst;
    if (q.op == Op::kTxs) return tex_size(u, ti, q.target, q);
    if (!u.ok) {
        const float v[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        for (uint32_t l = 0; l < kLanes; ++l) write_lane(o, l, v, nullptr, q.ret);
        return;
    }
    if (q.op == Op::kTxf) return tex_fetch(u, ti, q);

    // Coordinates per lane: c = s, t, r; cube directions become face coordinates.
    const Reg& s0 = *q.src[0];
    float c[kLanes][3], ref[kLanes], dir[kLanes][3];
    uint32_t layer[kLanes], face[kLanes];
    for (uint32_t l = 0; l < kLanes; ++l) {
        const float qd = q.op == Op::kTxp ? f(s0.v[3][l]) : 1.0f;
        for (uint32_t k = 0; k < 3; ++k) c[l][k] = k < ti.dims ? f(s0.v[k][l]) / qd : 0.0f;
        ref[l] = ti.ref != kNo ? f(s0.v[ti.ref][l]) / (ti.ref == 3 ? 1.0f : qd) : 0.0f;
        if (u.compare && pipe::fmt_info(u.tex.fmt).kind == pipe::kDepth && u.tex.fmt != PipeFmt::kZ32Float)
            ref[l] = fm::clamp(ref[l], 0.0f, 1.0f);
        float lf = ti.layer != kNo ? f(s0.v[ti.layer][l]) : 0.0f;
        lf = fm::floor(fm::clamp(lf, 0.0f, 16777216.0f) + 0.5f);
        layer[l] = static_cast<uint32_t>(lf);
        if (ti.cube) {
            for (uint32_t k = 0; k < 3; ++k) dir[l][k] = c[l][k];
            face[l] = cube_face(dir[l]);
            cube_st(dir[l], face[l], c[l][0], c[l][1]);
            c[l][2] = 0.0f;
            layer[l] = layer[l] * 6 + face[l];
        }
        if (u.dims < 3 && ti.layer != kNo && !ti.cube) {
            const uint32_t n = u.lv[u.base_level].d;
            layer[l] = layer[l] < n ? layer[l] : n - 1;
        }
    }

    // Level of detail: explicit, gradients, or implicit from the quad (coarse derivatives).
    const TexLevel& b0 = u.lv[u.base_level];
    const float scale[3] = {ti.rect ? 1.0f : static_cast<float>(b0.w), ti.rect ? 1.0f : static_cast<float>(b0.h),
                            static_cast<float>(b0.d)};
    const uint32_t nd = ti.cube ? 2 : ti.dims;
    float lam[kLanes] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (q.op == Op::kTxl) {
        for (uint32_t l = 0; l < kLanes; ++l) lam[l] = f(q.src[1]->v[0][l]);
    } else if (q.op == Op::kTxd) {
        for (uint32_t l = 0; l < kLanes; ++l) {
            float dx[3], dy[3];
            if (ti.cube) {
                float px[3], py[3], s1, t1, s2, t2;
                for (uint32_t k = 0; k < 3; ++k) px[k] = dir[l][k] + f(q.src[1]->v[k][l]), py[k] = dir[l][k] + f(q.src[2]->v[k][l]);
                cube_st(px, face[l], s1, t1), cube_st(py, face[l], s2, t2);
                dx[0] = (s1 - c[l][0]) * scale[0], dx[1] = (t1 - c[l][1]) * scale[1];
                dy[0] = (s2 - c[l][0]) * scale[0], dy[1] = (t2 - c[l][1]) * scale[1];
            } else {
                for (uint32_t k = 0; k < nd; ++k) dx[k] = f(q.src[1]->v[k][l]) * scale[k], dy[k] = f(q.src[2]->v[k][l]) * scale[k];
            }
            lam[l] = lod_from(dx, dy, nd);
        }
    } else if (q.quad) {
        float cc[3][2], dx[3], dy[3];
        if (ti.cube) { // all lanes projected onto lane 0's face
            for (uint32_t l = 1; l < 3; ++l) cube_st(dir[l], face[0], cc[l][0], cc[l][1]);
            for (uint32_t k = 0; k < 2; ++k)
                dx[k] = (cc[1][k] - c[0][k]) * scale[k], dy[k] = (cc[2][k] - c[0][k]) * scale[k];
        } else {
            for (uint32_t k = 0; k < nd; ++k) dx[k] = (c[1][k] - c[0][k]) * scale[k], dy[k] = (c[2][k] - c[0][k]) * scale[k];
        }
        const float lq = lod_from(dx, dy, nd);
        for (uint32_t l = 0; l < kLanes; ++l) lam[l] = lq;
    }
    if (q.op == Op::kTxb)
        for (uint32_t l = 0; l < kLanes; ++l) lam[l] += f(q.src[1]->v[0][l]);

    for (uint32_t l = 0; l < kLanes; ++l) {
        float v[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        if (q.lanes >> l & 1) {
            const float lm = fm::clamp(lam[l] + u.samp.lod_bias, u.samp.min_lod, u.samp.max_lod);
            sample_lane(u, ti.rect, c[l], layer[l], lm, ref[l], v);
        }
        write_lane(o, l, v, &u.tex, q.ret);
    }
}

} // namespace gpu::sw
