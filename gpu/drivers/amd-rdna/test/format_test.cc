// Host checks of RDNA T#, S#, colour formats, blend and ROP3 encodings.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "drivers/amd-rdna/rdna_format.h"

#include <cassert>
#include <cstdio>
#include <initializer_list>

namespace {
using namespace fb::rdna;
namespace P = gpu::pipe;
using F = abi::PipeFmt;

constexpr uint64_t kMc = 0x17a5'12345600ull;

void formats() {
    // IMG_FORMAT from AMD's gfx10/gfx11 register databases.
    const FormatInfo* f = format_info(F::kR8G8B8A8Unorm);
    assert(f && img_format(Isa::kGfx103, *f) == 56 && img_format(Isa::kGfx11, *f) == 42);
    assert(f->cb == 10 && f->number == 0 && f->swap == 0 && f->sel == 0xfac);
    f = format_info(F::kB8G8R8A8Unorm);
    assert(f && f->swap == 1 && f->sel == 0xf2e);
    f = format_info(F::kR32G32B32A32Float);
    assert(f && img_format(Isa::kGfx103, *f) == 77 && img_format(Isa::kGfx11, *f) == 63 && f->cb == 14 && f->number == 7);
    f = format_info(F::kB5G6R5Unorm);
    assert(f && f->cb == 16 && f->swap == 2);
}

void images() {
    P::Texture t;
    t.fmt = F::kR8G8B8A8Unorm;
    t.width = 70, t.height = 5, t.pitch = 512;
    t.mem = {0x1000, 512 * 4 + 280};
    ImageView v;
    const char* why = nullptr;
    for (uint32_t log = 1; log <= 3; ++log) {
        P::Texture ms = t;
        ms.pitch = 0, ms.samples = 1u << log, ms.driver_layout = true;
        MsLayout ml;
        assert(ms_layout(ms.fmt, ms.samples, ms.width, ms.height, 1, ml));
        ms.mem.size = ml.bytes;
        assert(image_descriptor(Isa::kGfx103, ms, kMc, v, why));
        assert(((v.words[3] >> 16) & 15) == log && ((v.words[5] >> 4) & 15) == log);
        assert(image_descriptor(Isa::kGfx11, ms, kMc, v, why));
        assert(((v.words[1] >> 16) & 15) == log && !(v.words[5] & 0xf0));
        ms.driver_layout = false;
        assert(!image_descriptor(Isa::kGfx103, ms, kMc, v, why));
    }
    // GFX10.3: custom pitch in DEPTH (elements - 1), RESOURCE_LEVEL set.
    assert(image_descriptor(Isa::kGfx103, t, kMc, v, why));
    assert(v.offset == 0 && v.bytes == 512 * 4 + 280);
    assert(v.words[0] == 0xa5123456 && v.words[1] == 0x43800017 && v.words[2] == 0x80010011);
    assert(v.words[3] == 0x90000fac && v.words[4] == 127 && v.words[5] == 0x400000 && !v.words[6] && !v.words[7]);
    // GFX11: other IMG_FORMAT numbers, no RESOURCE_LEVEL.
    assert(image_descriptor(Isa::kGfx11, t, kMc, v, why));
    assert(v.words[1] == 0x42a00017 && v.words[2] == 0x00010011 && v.words[4] == 127);
    // GFX10.1 has the natural pitch only.
    assert(image_descriptor(Isa::kGfx101, t, kMc, v, why) && v.words[4] == 0);
    t.pitch = 768, t.mem.size = 768 * 4 + 280;
    assert(!image_descriptor(Isa::kGfx101, t, kMc, v, why));
    assert(image_descriptor(Isa::kGfx103, t, kMc, v, why) && v.words[4] == 191);
    // Rows must be 256-byte aligned.
    t.pitch = 300;
    assert(!image_view(t, v.offset, v.bytes, why) && why);
    t.pitch = 512, t.mem.size = 512 * 4 + 279;
    assert(!image_view(t, v.offset, v.bytes, why));
    // A layer of a 2D array as a 2D view, then the array itself through BASE_ARRAY.
    t = {};
    t.fmt = F::kR8G8B8A8Unorm;
    t.width = 64, t.height = 8, t.depth = 4;
    t.mem = {0, 256 * 8 * 4};
    t.first_layer = 2, t.layers = 1;
    assert(image_descriptor(Isa::kGfx11, t, kMc, v, why));
    assert(v.offset == 2 * 2048 && v.words[0] == ((kMc + 4096) >> 8 & 0xffffffff) && v.words[4] == 63);
    t.target = abi::PipeTexTarget::k2DArray, t.layers = 2;
    assert(image_descriptor(Isa::kGfx103, t, kMc, v, why));
    assert(v.offset == 0 && v.bytes == 4 * 2048 && v.words[3] >> 28 == 13 && v.words[4] == (3u | 2u << 16));
    // Swizzle composes with the format's channel placement.
    t = {};
    t.fmt = F::kB8G8R8A8Unorm;
    t.width = 64, t.height = 1;
    t.mem = {0, 256};
    t.swizzle[0] = abi::kPipeSwzB, t.swizzle[3] = abi::kPipeSwz1;
    assert(image_descriptor(Isa::kGfx11, t, kMc, v, why) && (v.words[3] & 0xfff) == (4u | 5u << 3 | 4u << 6 | 1u << 9));
    // Base level of a mip chain: 32 texels are 128 bytes, not a hardware pitch.
    t.swizzle[0] = abi::kPipeSwzR, t.swizzle[3] = abi::kPipeSwzA;
    t.width = 64, t.height = 2, t.levels = 2, t.base_level = 1;
    t.mem = {0, 512 + 128};
    assert(!image_view(t, v.offset, v.bytes, why));
    t.width = 128, t.mem = {0, 1024 + 256};
    assert(image_view(t, v.offset, v.bytes, why) && v.offset == 1024 && v.bytes == 256);
    t.target = abi::PipeTexTarget::kBuffer;
    assert(!image_view(t, v.offset, v.bytes, why) && why);
    t.target = abi::PipeTexTarget::kCube;
    t.depth = 6, t.levels = 1, t.base_level = 0, t.width = 64, t.height = 64, t.mem = {0, 6 * 256 * 64};
    assert(image_descriptor(Isa::kGfx11, t, kMc, v, why) && (v.words[3] >> 28) == 11 && (v.words[4] & 0x1fff) == 5);
    // gpu-srv's padded linear rows (Texture::row_align): every level at 256 bytes, also in arrays.
    t = {};
    t.fmt = F::kR8G8B8A8Unorm;
    t.width = 40, t.height = 6, t.depth = 3, t.levels = 3, t.base_level = 1, t.row_align = 256;
    t.target = abi::PipeTexTarget::k2DArray;
    t.mem = {0, (256 * 6 + 256 * 3 + 256) * 3};
    assert(image_descriptor(Isa::kGfx11, t, kMc, v, why));
    assert(v.offset == 256 * 6 * 3 && v.bytes == 256 * 3 * 2 + 256 * 2 + 80 && (v.words[4] & 0x1fff) == 2);
}

void vertices() {
    uint32_t w[4];
    const char* why = nullptr;
    // Typed V#: STRIDE, NUM_RECORDS in records, the buffer FORMAT and DST_SEL, OOB_SELECT_STRUCTURED.
    assert(vertex_descriptor(Isa::kGfx11, F::kR8G8B8A8Unorm, 20, kMc, 100, w, why));
    assert(w[0] == 0x12345600 && w[1] == (0x17a5u | 20u << 16) && w[2] == 5 && w[3] == (0xfacu | 42u << 12 | 1u << 28));
    assert(vertex_descriptor(Isa::kGfx103, F::kR32G32B32Float, 12, kMc, 36, w, why));
    assert(w[2] == 3 && w[3] == (0x3acu | 74u << 12 | 1u << 24 | 1u << 28));
    assert(vertex_descriptor(Isa::kGfx11, F::kR32G32B32Uint, 12, kMc, 35, w, why) && w[2] == 2 && (w[3] >> 12 & 63) == 58);
    assert(vertex_descriptor(Isa::kGfx11, F::kR16G16Sscaled, 4, kMc, 4, w, why) && w[2] == 1 && (w[3] & 0x3f000) == 26u << 12);
    assert(vertex_descriptor(Isa::kGfx101, F::kR8G8B8A8Uscaled, 4, kMc, 3, w, why) && !w[2] && (w[3] >> 12 & 127) == 58);
    assert(vertex_descriptor(Isa::kGfx11, F::kR16G16B16A16Sscaled, 8, kMc, 8, w, why) && (w[3] >> 12 & 63) == 54);
    // One element for every vertex
    assert(vertex_descriptor(Isa::kGfx11, F::kR32G32B32A32Float, 0, kMc, 16, w, why) && w[2] == ~0u);
    assert(vertex_descriptor(Isa::kGfx11, F::kR32G32B32A32Float, 0, kMc, 8, w, why) && !w[2]);
    // Components at their size, packed formats at 4 bytes
    assert(!vertex_descriptor(Isa::kGfx11, F::kR32Float, 4, kMc + 2, 64, w, why) && !__builtin_strcmp(why, "vertex alignment"));
    assert(!vertex_descriptor(Isa::kGfx11, F::kR32Float, 6, kMc, 64, w, why));
    assert(vertex_descriptor(Isa::kGfx11, F::kR16G16Float, 6, kMc + 2, 64, w, why));
    assert(!vertex_descriptor(Isa::kGfx11, F::kR11G11B10Float, 6, kMc, 64, w, why));
    assert(!vertex_descriptor(Isa::kGfx11, F::kR8G8B8A8Unorm, 16384, kMc, 1 << 20, w, why) && !__builtin_strcmp(why, "vertex stride"));
    assert(!vertex_descriptor(Isa::kGfx11, F::kR8G8B8A8Srgb, 4, kMc, 64, w, why) && !__builtin_strcmp(why, "vertex format"));
}

void samplers() {
    P::TexBinding b;
    b.tex.fmt = F::kR8G8B8A8Unorm;
    auto& s = b.samp;
    uint32_t w[4];
    const char* why = nullptr;
    s.min = s.mag = abi::PipeFilter::kNearest, s.mip = abi::PipeMipFilter::kNone;
    s.wrap[1] = abi::PipeWrap::kClampToEdge, s.wrap[2] = abi::PipeWrap::kMirroredRepeat;
    s.min_lod = 0, s.max_lod = 2.5f, s.lod_bias = -1.0f;
    for (Isa isa : {Isa::kGfx103, Isa::kGfx11}) {
        assert(sampler_descriptor(isa, b, w, why));
        assert(w[0] == (0u | 2u << 3 | 1u << 6 | 1u << 27) && w[1] == (0u | 640u << 12));
        assert(w[2] == (0x3f00u) && w[3] == 0);
    }
    // Linear, trilinear, 8x anisotropy, GL_CLAMP as half border.
    s.min = s.mag = abi::PipeFilter::kLinear, s.mip = abi::PipeMipFilter::kLinear;
    s.wrap[0] = abi::PipeWrap::kClamp, s.max_aniso = 8, s.lod_bias = 0.5f;
    assert(sampler_descriptor(Isa::kGfx11, b, w, why));
    assert(w[0] == (4u | 2u << 3 | 1u << 6 | 3u << 9) && w[2] == (128u | 3u << 20 | 3u << 22 | 2u << 26));
    s.max_aniso = 16;
    assert(sampler_descriptor(Isa::kGfx103, b, w, why));
    assert(w[0] == (4u | 2u << 3 | 1u << 6 | 4u << 9 | 2u << 16 | 4u << 21));
    assert(inverse_aniso_squared(w[0]) == __builtin_bit_cast(uint32_t, 1.0f / 256.0f));
    assert(w[1] == (640u << 12 | 10u << 24));
    assert(w[2] == (128u | 3u << 20 | 3u << 22 | 2u << 26));
    // RGB selects constant alpha one. DST_SEL supplies it even for a zero border.
    b.tex.swizzle[3] = abi::kPipeSwz1;
    assert(sampler_descriptor(Isa::kGfx103, b, w, why) && (w[0] & 7) == 4 && w[3] == 0);
    // An intensity view replicates red, including at a clamped border. The
    // sampler descriptor must still encode the original opaque black.
    b.tex.swizzle[1] = b.tex.swizzle[2] = b.tex.swizzle[3] = abi::kPipeSwzR;
    s.border[3] = 1.0f;
    assert(sampler_descriptor(Isa::kGfx103, b, w, why) && w[3] == 1u << 30);
    s.border[0] = 0.5f;
    assert(!sampler_descriptor(Isa::kGfx103, b, w, why) && why);
    s.border[0] = 0.0f;
    b.tex.swizzle[1] = abi::kPipeSwzG, b.tex.swizzle[2] = abi::kPipeSwzB, b.tex.swizzle[3] = abi::kPipeSwzA;
    // Presets work without a palette.
    s.max_aniso = 1, s.wrap[0] = abi::PipeWrap::kClampToBorder;
    s.border[3] = 1.0f;
    assert(sampler_descriptor(Isa::kGfx103, b, w, why) && w[3] == 1u << 30);
    s.border[0] = s.border[1] = s.border[2] = 1.0f;
    assert(sampler_descriptor(Isa::kGfx103, b, w, why) && w[3] == 2u << 30);
    s.border[1] = 0.5f;
    assert(!sampler_descriptor(Isa::kGfx103, b, w, why) && why);
    const auto saved_fmt = b.tex.fmt;
    b.tex.fmt = abi::PipeFmt::kR32Uint;
    assert(sampler_descriptor(Isa::kGfx103, b, w, why, true) && w[3] == 3u << 30);
    assert(!sampler_descriptor(Isa::kGfx11, b, w, why, true));
    b.tex.fmt = saved_fmt;
    s.wrap[0] = abi::PipeWrap::kRepeat;
    assert(sampler_descriptor(Isa::kGfx103, b, w, why));
    s.compare = static_cast<uint32_t>(abi::PipeCompare::kLess);
    assert(sampler_descriptor(Isa::kGfx103, b, w, why) && (w[0] >> 12 & 7) == 1);
    s.compare = abi::kPipeNone;
    // Rectangles: unnormalized, no mipmapping, no anisotropy.
    b.tex.target = abi::PipeTexTarget::kRect;
    s.max_aniso = 4;
    assert(sampler_descriptor(Isa::kGfx11, b, w, why) && (w[0] >> 15 & 1) && !(w[0] >> 9 & 7) && !(w[2] >> 26 & 3));
}

void blending() {
    P::Blend b;
    uint32_t c = 1;
    const char* why = nullptr;
    assert(blend_control(Isa::kGfx103, b, c, why) && c == 0);
    b.enable = true;
    b.src_rgb = abi::PipeBlendFactor::kSrcAlpha, b.dst_rgb = abi::PipeBlendFactor::kOneMinusSrcAlpha;
    b.src_a = abi::PipeBlendFactor::kOne, b.dst_a = abi::PipeBlendFactor::kZero;
    b.eq_rgb = abi::PipeBlendEq::kAdd, b.eq_a = abi::PipeBlendEq::kReverseSubtract;
    assert(blend_control(Isa::kGfx103, b, c, why) && c == (4u | 0u << 5 | 5u << 8 | 1u << 16 | 4u << 21 | 0u << 24 | 3u << 29));
    b.src_rgb = abi::PipeBlendFactor::kConstAlpha, b.dst_rgb = abi::PipeBlendFactor::kDstColor;
    b.eq_a = abi::PipeBlendEq::kMax;
    assert(blend_control(Isa::kGfx103, b, c, why) && c == (19u | 8u << 8 | 1u << 16 | 3u << 21 | 1u << 24 | 3u << 29));
    assert(blend_control(Isa::kGfx11, b, c, why) && c == (13u | 8u << 8 | 1u << 16 | 3u << 21 | 1u << 24 | 3u << 29));
    b.dst_rgb = abi::PipeBlendFactor::kSrc1Color;
    assert(blend_control(Isa::kGfx103, b, c, why) && c == (19u | 15u << 8 | 1u << 16 | 3u << 21 | 1u << 24 | 3u << 29));
    assert(rop3(abi::PipeLogicOp::kCopy) == 0xcc && rop3(abi::PipeLogicOp::kXor) == 0x66 &&
           rop3(abi::PipeLogicOp::kCopyInverted) == 0x33 && rop3(abi::PipeLogicOp::kSet) == 0xff);
}

} // namespace

int main() {
    formats();
    images();
    vertices();
    samplers();
    blending();
    std::puts("format tests passed");
}
