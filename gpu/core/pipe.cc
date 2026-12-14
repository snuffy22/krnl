// Programmable pipeline format table and linear texture layout
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/pipe.h"

namespace gpu::pipe {
namespace {

// Indexed by PipeFmt; bytes, comps, kind, compressed, bgra
constexpr FmtInfo kFmt[] = {
    {0, 0, kUnorm, false, false},                                                              // kNone
    {4, 4, kUnorm, false, true},  {4, 4, kUnorm, false, false}, {2, 3, kUnorm, false, false}, // B8G8R8A8, R8G8B8A8, B5G6R5
    {2, 4, kUnorm, false, false}, {2, 4, kUnorm, false, false}, {1, 1, kUnorm, false, false}, // B4G4R4A4, B5G5R5A1, R8
    {2, 2, kUnorm, false, false}, {8, 4, kFloat, false, false}, {16, 4, kFloat, false, false}, // R8G8, RGBA16F, RGBA32F
    {4, 1, kFloat, false, false}, {2, 1, kFloat, false, false}, {4, 4, kUnorm, false, false},  // R32F, R16F, R10G10B10A2
    {2, 1, kDepth, false, false}, {4, 2, kDepth, false, false}, {4, 1, kDepth, false, false},  // Z16, Z24S8, Z32F
    {8, 4, kUnorm, true, false},  {16, 4, kUnorm, true, false}, {16, 4, kUnorm, true, false},  // BC1, BC2, BC3
    {8, 2, kFloat, false, false}, {12, 3, kFloat, false, false}, {4, 2, kFloat, false, false}, // RG32F, RGB32F, RG16F
    {4, 4, kSnorm, false, false}, {4, 4, kUint, false, false},  {4, 4, kSint, false, false},   // RGBA8 snorm/uint/sint
    {4, 2, kUnorm, false, false}, {4, 2, kSnorm, false, false}, {8, 4, kUnorm, false, false},  // RG16 unorm/snorm, RGBA16
    {8, 4, kSnorm, false, false}, {4, 2, kSint, false, false},  {8, 4, kSint, false, false},   // RGBA16 snorm, RG16i, RGBA16i
    {4, 1, kUint, false, false},  {8, 2, kUint, false, false},  {12, 3, kUint, false, false},  // R32u .. RGB32u
    {16, 4, kUint, false, false}, {4, 1, kSint, false, false},  {8, 2, kSint, false, false},   // RGBA32u, R32i, RG32i
    {12, 3, kSint, false, false}, {16, 4, kSint, false, false}, {4, 4, kUscaled, false, false}, // RGB32i, RGBA32i, RGBA8us
    {4, 2, kSscaled, false, false}, {8, 4, kSscaled, false, false},                              // RG16ss, RGBA16ss
};
static_assert(sizeof(kFmt) / sizeof(kFmt[0]) == static_cast<size_t>(PipeFmt::kCount));

uint32_t mip(uint32_t v, uint32_t l) { return (v >> l) ? (v >> l) : 1; }

} // namespace

const FmtInfo& fmt_info(PipeFmt f) { return kFmt[f < PipeFmt::kCount ? static_cast<uint32_t>(f) : 0]; }

bool fmt_is_texture(PipeFmt f) { return f > PipeFmt::kNone && f <= PipeFmt::kBc3Unorm; }

bool fmt_is_vertex(PipeFmt f) {
    if (f == PipeFmt::kNone || f >= PipeFmt::kCount) return false;
    const FmtInfo& i = fmt_info(f);
    return !i.compressed && i.kind != kDepth && f != PipeFmt::kB5G6R5Unorm && f != PipeFmt::kB4G4R4A4Unorm &&
           f != PipeFmt::kB5G5R5A1Unorm;
}

uint64_t level_bytes(PipeFmt f, uint32_t width, uint32_t height, uint32_t l) {
    const FmtInfo& i = fmt_info(f);
    const uint64_t w = mip(width, l), h = mip(height, l);
    if (i.compressed) return ((w + 3) / 4) * ((h + 3) / 4) * i.bytes;
    return w * h * i.bytes;
}

uint64_t linear_offset(const Texture& t, uint32_t level, uint32_t layer) {
    const bool is3d = t.target == abi::PipeTexTarget::k3D;
    uint64_t off = 0;
    for (uint32_t l = 0; l < level; ++l) off += level_bytes(t.fmt, t.width, t.height, l) * (is3d ? mip(t.depth, l) : t.depth);
    return off + level_bytes(t.fmt, t.width, t.height, level) * layer;
}

uint64_t linear_size(PipeFmt f, abi::PipeTexTarget target, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels) {
    Texture t;
    t.fmt = f, t.target = target, t.width = w, t.height = h, t.depth = depth ? depth : 1;
    return linear_offset(t, levels, 0);
}

} // namespace gpu::pipe
