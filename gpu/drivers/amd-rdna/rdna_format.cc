// AMD RDNA image formats, T#/S# descriptors, colour target and blend encodings
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/amd-rdna/rdna_format.h"

namespace fb::rdna {
namespace {
namespace P = gpu::pipe;
using F = abi::PipeFmt;

// IMG_FORMAT numbers from AMD's GFX10 and GFX11 register databases. Channel
// sizes in the names run from the most significant bits, DST_SEL maps the
// logical channels onto X (lowest) to W.
constexpr FormatInfo kFormats[] = {
    {F::kB8G8R8A8Unorm, 56, 42, 10, 0, 1, 0xf2e}, // 8_8_8_8_UNORM
    {F::kR8G8B8A8Unorm, 56, 42, 10, 0, 0, 0xfac}, // 8_8_8_8_UNORM
    {F::kB5G6R5Unorm, 133, 68, 16, 0, 2, 0x32e}, // 5_6_5_UNORM
    {F::kB4G4R4A4Unorm, 136, 71, 19, 0, 1, 0xf2e}, // 4_4_4_4_UNORM
    {F::kB5G5R5A1Unorm, 134, 69, 17, 0, 1, 0xf2e}, // 1_5_5_5_UNORM
    {F::kR8Unorm, 1, 1, 1, 0, 0, 0x204}, // 8_UNORM
    {F::kR8G8Unorm, 14, 14, 3, 0, 0, 0x22c}, // 8_8_UNORM
    {F::kR16G16B16A16Float, 71, 57, 12, 7, 0, 0xfac}, // 16_16_16_16_FLOAT
    {F::kR32G32B32A32Float, 77, 63, 14, 7, 0, 0xfac}, // 32_32_32_32_FLOAT
    {F::kR32Float, 22, 22, 4, 7, 0, 0x204}, // 32_FLOAT
    {F::kR16Float, 13, 13, 2, 7, 0, 0x204}, // 16_FLOAT
    {F::kR10G10B10A2Unorm, 50, 36, 9, 0, 0, 0xfac}, // 2_10_10_10_UNORM
    {F::kZ16Unorm, 7, 7, 0, 0, 0, 0x204}, // 16_UNORM
    {F::kZ24UnormS8Uint, 141, 76, 0, 0, 0, 0x204}, // 8_24_UNORM
    {F::kZ32Float, 22, 22, 0, 0, 0, 0x204}, // 32_FLOAT
    {F::kBc1Unorm, 169, 109, 0, 0, 0, 0xfac}, // BC1_UNORM
    {F::kBc2Unorm, 171, 111, 0, 0, 0, 0xfac}, // BC2_UNORM
    {F::kBc3Unorm, 173, 113, 0, 0, 0, 0xfac}, // BC3_UNORM
    {F::kR32G32Float, 64, 50, 11, 7, 0, 0x22c}, // 32_32_FLOAT
    {F::kR16G16Float, 29, 29, 5, 7, 0, 0x22c}, // 16_16_FLOAT
    {F::kR8G8B8A8Snorm, 57, 43, 10, 1, 0, 0xfac}, // 8_8_8_8_SNORM
    {F::kR8G8B8A8Uint, 60, 46, 10, 4, 0, 0xfac}, // 8_8_8_8_UINT
    {F::kR8G8B8A8Sint, 61, 47, 10, 5, 0, 0xfac}, // 8_8_8_8_SINT
    {F::kR16G16Unorm, 23, 23, 5, 0, 0, 0x22c}, // 16_16_UNORM
    {F::kR16G16Snorm, 24, 24, 5, 1, 0, 0x22c}, // 16_16_SNORM
    {F::kR16G16B16A16Unorm, 65, 51, 12, 0, 0, 0xfac}, // 16_16_16_16_UNORM
    {F::kR16G16B16A16Snorm, 66, 52, 12, 1, 0, 0xfac}, // 16_16_16_16_SNORM
    {F::kR16G16Sint, 28, 28, 5, 5, 0, 0x22c}, // 16_16_SINT
    {F::kR16G16B16A16Sint, 70, 56, 12, 5, 0, 0xfac}, // 16_16_16_16_SINT
    {F::kR32Uint, 20, 20, 4, 4, 0, 0x204}, // 32_UINT
    {F::kR32G32Uint, 62, 48, 11, 4, 0, 0x22c}, // 32_32_UINT
    {F::kR32G32B32A32Uint, 75, 61, 14, 4, 0, 0xfac}, // 32_32_32_32_UINT
    {F::kR32Sint, 21, 21, 4, 5, 0, 0x204}, // 32_SINT
    {F::kR32G32Sint, 63, 49, 11, 5, 0, 0x22c}, // 32_32_SINT
    {F::kR32G32B32A32Sint, 76, 62, 14, 5, 0, 0xfac}, // 32_32_32_32_SINT
    {F::kR8Snorm, 2, 2, 1, 1, 0, 0x204}, // 8_SNORM
    {F::kR8G8Snorm, 15, 15, 3, 1, 0, 0x22c}, // 8_8_SNORM
    {F::kR8Uint, 5, 5, 1, 4, 0, 0x204}, // 8_UINT
    {F::kR8Sint, 6, 6, 1, 5, 0, 0x204}, // 8_SINT
    {F::kR8G8Uint, 18, 18, 3, 4, 0, 0x22c}, // 8_8_UINT
    {F::kR8G8Sint, 19, 19, 3, 5, 0, 0x22c}, // 8_8_SINT
    {F::kR16Uint, 11, 11, 2, 4, 0, 0x204}, // 16_UINT
    {F::kR16Sint, 12, 12, 2, 5, 0, 0x204}, // 16_SINT
    {F::kR16G16Uint, 27, 27, 5, 4, 0, 0x22c}, // 16_16_UINT
    {F::kR16G16B16A16Uint, 69, 55, 12, 4, 0, 0xfac}, // 16_16_16_16_UINT
    {F::kR8G8B8A8Srgb, 130, 66, 10, 6, 0, 0xfac}, // 8_8_8_8_SRGB
    {F::kB8G8R8A8Srgb, 130, 66, 10, 6, 1, 0xf2e}, // 8_8_8_8_SRGB
    {F::kZ32FloatS8X24Uint, 146, 81, 0, 0, 0, 0x204}, // X24_8_32_FLOAT
    {F::kBc1Srgb, 170, 110, 0, 0, 0, 0xfac}, // BC1_SRGB
    {F::kBc2Srgb, 172, 112, 0, 0, 0, 0xfac}, // BC2_SRGB
    {F::kBc3Srgb, 174, 114, 0, 0, 0, 0xfac}, // BC3_SRGB
    {F::kR11G11B10Float, 36, 30, 6, 7, 0, 0x3ac}, // 10_11_11_FLOAT
    {F::kR9G9B9E5Float, 132, 67, 0, 0, 0, 0x3ac}, // 5_9_9_9_FLOAT
    {F::kR10G10B10A2Uint, 54, 40, 9, 4, 0, 0xfac}, // 2_10_10_10_UINT
    {F::kBc4Unorm, 175, 115, 0, 0, 0, 0x204}, // BC4_UNORM
    {F::kBc4Snorm, 176, 116, 0, 0, 0, 0x204}, // BC4_SNORM
    {F::kBc5Unorm, 177, 117, 0, 0, 0, 0x22c}, // BC5_UNORM
    {F::kBc5Snorm, 178, 118, 0, 0, 0, 0x22c}, // BC5_SNORM
    {F::kR16Unorm, 7, 7, 2, 0, 0, 0x204}, // 16_UNORM
    {F::kR16Snorm, 8, 8, 2, 1, 0, 0x204}, // 16_SNORM
    {F::kBc6hUfloat, 179, 119, 0, 0, 0, 0x3ac}, // BC6_UFLOAT
    {F::kBc6hSfloat, 180, 120, 0, 0, 0, 0x3ac}, // BC6_SFLOAT
    {F::kBc7Unorm, 181, 121, 0, 0, 0, 0xfac}, // BC7_UNORM
    {F::kBc7Srgb, 182, 122, 0, 0, 0, 0xfac}, // BC7_SRGB
    // Vertex buffer only
    {F::kR32G32B32Float, 74, 60, 0, 7, 0, 0x3ac}, // 32_32_32_FLOAT
    {F::kR32G32B32Uint, 72, 58, 0, 4, 0, 0x3ac}, // 32_32_32_UINT
    {F::kR32G32B32Sint, 73, 59, 0, 5, 0, 0x3ac}, // 32_32_32_SINT
    {F::kR8G8B8A8Uscaled, 58, 44, 0, 2, 0, 0xfac}, // 8_8_8_8_USCALED
    {F::kR16G16Sscaled, 26, 26, 0, 3, 0, 0x22c}, // 16_16_SSCALED
    {F::kR16G16B16A16Sscaled, 68, 54, 0, 3, 0, 0xfac}, // 16_16_16_16_SSCALED
};

uint32_t mip(uint32_t v, uint32_t l) { return l < 32 && (v >> l) ? v >> l : 1; }

// SQ_RSRC_IMG_TYPE of the sampled view
uint32_t image_type(abi::PipeTexTarget t) {
    switch (t) {
    case abi::PipeTexTarget::k1D: return 8;
    case abi::PipeTexTarget::k2D: case abi::PipeTexTarget::kRect: return 9;
    case abi::PipeTexTarget::k3D: return 10;
    case abi::PipeTexTarget::kCube: case abi::PipeTexTarget::kCubeArray: return 11;
    case abi::PipeTexTarget::k1DArray: return 12;
    case abi::PipeTexTarget::k2DArray: return 13;
    case abi::PipeTexTarget::k2DMS: return 14;
    case abi::PipeTexTarget::k2DMSArray: return 15;
    default: return 0;
    }
}

uint32_t clamp_mode(abi::PipeWrap w, bool linear) {
    switch (w) {
    case abi::PipeWrap::kRepeat: return 0;
    case abi::PipeWrap::kMirroredRepeat: return 1;
    case abi::PipeWrap::kClampToEdge: return 2;
    case abi::PipeWrap::kMirrorClampToEdge: return 3;
    case abi::PipeWrap::kClampToBorder: return 6;
    case abi::PipeWrap::kClamp: return linear ? 4 : 2; // half border, as radeonsi
    default: return ~0u;
    }
}

uint32_t ufixed(float v, float lo, float hi, uint32_t frac) {
    v = v < lo ? lo : v > hi ? hi : v;
    return static_cast<uint32_t>(static_cast<int32_t>(v * static_cast<float>(1u << frac)));
}

constexpr uint8_t kBlendFactors[] = {0, 1, 2, 3, 8, 9, 4, 5, 6, 7, 13, 14, 19, 20, 10, 15, 16, 17, 18};
// GFX11 removed BOTH_SRC_ALPHA/BOTH_INV_SRC_ALPHA (11/12) and moved CONSTANT_{COLOR,ALPHA} to 11..14.
constexpr uint8_t kBlendFactors11[] = {0, 1, 2, 3, 8, 9, 4, 5, 6, 7, 11, 12, 13, 14, 10, 15, 16, 17, 18};
constexpr uint8_t kBlendEq[] = {0, 1, 4, 2, 3};
constexpr uint8_t kRop3[] = {0x00, 0x88, 0x44, 0xcc, 0x22, 0xaa, 0x66, 0xee,
                             0x11, 0x99, 0x55, 0xdd, 0x33, 0xbb, 0x77, 0xff};
} // namespace

const FormatInfo* format_info(abi::PipeFmt fmt) {
    for (const auto& f : kFormats)
        if (f.fmt == fmt) return &f;
    return nullptr;
}

static uint64_t tile64k_slice(uint32_t width, uint32_t height, uint32_t bpp, uint32_t samples) {
    const uint32_t pixels = 65536u / (bpp * samples);
    if (!pixels) return 0;
    const uint32_t k = static_cast<uint32_t>(__builtin_ctz(pixels));
    const uint32_t tw = 1u << ((k + 1u) / 2u), th = 1u << (k / 2u);
    return uint64_t{(width + tw - 1u) / tw} * ((height + th - 1u) / th) * 65536ull;
}

bool ms_layout(abi::PipeFmt fmt, uint32_t samples, uint32_t width, uint32_t height, uint32_t depth, MsLayout& out) {
    out = {};
    if ((samples != 2 && samples != 4 && samples != 8) || !width || !height || !depth ||
        width > 16384 || height > 16384 || depth > 2048) return false;
    const P::FmtInfo& fi = P::fmt_info(fmt);
    if (fi.compressed) return false;
    uint32_t bpp = 0;
    if (fi.kind == P::kDepth || fmt == F::kS8Uint) {
        out.sw_mode = 24; // SW_64KB_Z_X
        out.depth = fmt != F::kS8Uint;
        out.stencil = P::fmt_has_stencil(fmt);
        if (fmt == F::kZ16Unorm) bpp = 2, out.db_fmt = 1;
        else if (fmt == F::kZ32Float || fmt == F::kZ24UnormS8Uint || fmt == F::kZ32FloatS8X24Uint) bpp = 4, out.db_fmt = 3;
        else if (fmt != F::kS8Uint) return false;
    } else {
        const FormatInfo* f = format_info(fmt);
        if (!f || !f->cb || !fi.bytes || (fi.bytes & (fi.bytes - 1)) || fi.bytes > 16) return false;
        out.sw_mode = 27; // SW_64KB_R_X
        bpp = fi.bytes;
    }
    uint64_t total = 65536u - 256u; // slack from a 256-byte aligned BO start to 64 KiB
    if (bpp) {
        out.slice_bytes = tile64k_slice(width, height, bpp, samples);
        if (!out.slice_bytes) return false;
        out.s_off = out.slice_bytes * depth;
        total += out.s_off;
    }
    if (out.stencil) {
        out.s_slice_bytes = tile64k_slice(width, height, 1, samples);
        if (!out.s_slice_bytes) return false;
        total += out.s_slice_bytes * depth;
    }
    out.bytes = total;
    return true;
}

bool vertex_descriptor(Isa isa, abi::PipeFmt fmt, uint32_t stride, uint64_t mc, uint64_t bytes, uint32_t out[4], const char*& why) {
    const FormatInfo* f = format_info(fmt);
    const P::FmtInfo& fi = P::fmt_info(fmt);
    why = nullptr;
    if (!f || !P::fmt_is_vertex(fmt) || f->number == 6) why = "vertex format";
    else if (stride > 16383) why = "vertex stride";
    if (why) return false;
    // Components at their own size; packed formats as a whole dword.
    const bool packed = fmt == F::kR10G10B10A2Unorm || fmt == F::kR10G10B10A2Uint || fmt == F::kR11G11B10Float;
    const uint32_t chan = packed ? 4 : fi.bytes / fi.comps;
    if ((mc | stride) % chan) {
        why = "vertex alignment";
        return false;
    }
    // NUM_RECORDS counts whole elements; with STRIDE 0 every index reads the first one.
    uint64_t records = bytes < fi.bytes ? 0 : stride ? (bytes - fi.bytes) / stride + 1 : UINT32_MAX;
    if (records > UINT32_MAX) records = UINT32_MAX;
    out[0] = static_cast<uint32_t>(mc);
    out[1] = static_cast<uint32_t>(mc >> 32 & 0xffff) | stride << 16;
    out[2] = static_cast<uint32_t>(records);
    out[3] = f->sel | img_format(isa, *f) << 12 | (isa == Isa::kGfx11 ? 0 : 1u << 24) | 1u << 28; // OOB_SELECT_STRUCTURED
    return true;
}

bool image_view(const P::Texture& t, uint64_t& offset, uint64_t& bytes, const char*& why) {
    const P::FmtInfo& fi = P::fmt_info(t.fmt);
    const uint32_t type = image_type(t.target);
    why = nullptr;
    if (!type) why = "texture target";
    else if (t.samples > 1) {
        const bool ms_t = t.target == abi::PipeTexTarget::k2D || t.target == abi::PipeTexTarget::k2DArray ||
                          t.target == abi::PipeTexTarget::k2DMS || t.target == abi::PipeTexTarget::k2DMSArray;
        MsLayout ml;
        const uint32_t layers = P::view_layers(t);
        if (!ms_t || !t.driver_layout || t.levels != 1 || t.base_level != 0 ||
            !layers || t.first_layer + uint64_t{layers} > t.depth ||
            !ms_layout(t.fmt, t.samples, t.width, t.height, t.depth, ml) || ml.bytes > t.mem.size) {
            why = "multisampled texture layout";
            return false;
        }
        if (t.stencil && !ml.stencil) { why = "stencil texture"; return false; }
        offset = 0, bytes = ml.bytes;
        return true;
    }
    else if (t.driver_layout || t.driver_zs || t.tiling) why = "texture layout";
    else if (t.stencil && t.fmt != F::kZ24UnormS8Uint && t.fmt != F::kS8Uint) why = "stencil texture";
    else if ((!t.stencil && !format_info(t.fmt)) || !fi.bytes) why = "texture format";
    else if (t.base_level >= t.levels) why = "texture levels";
    if (why) return false;
    const uint32_t level = t.base_level;
    const uint32_t w = mip(t.width, level), h = mip(t.height, level);
    const uint32_t bw = fi.compressed ? (w + 3) / 4 : w, bh = fi.compressed ? (h + 3) / 4 : h;
    const uint64_t row = uint64_t{bw} * fi.bytes;
    const uint64_t pitch = P::linear_pitch(t, level);
    // The hardware's linear pitch is 256-byte aligned; a 2D level may use a custom one of the same alignment.
    if ((pitch & 255) || pitch < row || (t.pitch && (t.levels != 1 || t.target != abi::PipeTexTarget::k2D))) {
        why = "texture pitch";
        return false;
    }
    const bool is3d = t.target == abi::PipeTexTarget::k3D;
    const uint32_t layers = is3d ? mip(t.depth, level) : P::view_layers(t);
    if (!layers || (!is3d && t.first_layer + uint64_t{layers} > t.depth)) {
        why = "texture layers";
        return false;
    }
    // Non-array views address their layer directly, arrays through BASE_ARRAY.
    const bool flat = type == 8 || type == 9;
    offset = P::linear_offset(t, level, flat ? t.first_layer : 0);
    const uint64_t slices = flat ? 1 : is3d ? layers : t.first_layer + layers;
    bytes = pitch * bh * (slices - 1) + pitch * (bh - 1) + row;
    if (offset > t.mem.size || bytes > t.mem.size - offset || (t.mem.vram + offset) & 255) {
        why = "texture extent";
        return false;
    }
    return true;
}

bool image_descriptor(Isa isa, const P::Texture& t, uint64_t mc, ImageView& out, const char*& why) {
    if (!image_view(t, out.offset, out.bytes, why)) return false;
    if (t.samples > 1) {
        MsLayout ml;
        ms_layout(t.fmt, t.samples, t.width, t.height, t.depth, ml);
        const bool is_arr = t.target == abi::PipeTexTarget::k2DMSArray || t.target == abi::PipeTexTarget::k2DArray;
        const uint32_t type = is_arr ? 15u : 14u;
        const F vfmt = t.stencil ? F::kR8Uint
                       : (t.fmt == F::kZ24UnormS8Uint || t.fmt == F::kZ32FloatS8X24Uint) ? F::kZ32Float
                       : t.fmt == F::kZ16Unorm ? F::kR16Unorm : t.fmt;
        const FormatInfo* f = format_info(vfmt);
        if (!f) { why = "texture format"; return false; }
        uint32_t sel = 0;
        for (uint32_t i = 0; i < 4; ++i) {
            const uint8_t c = t.swizzle[i];
            const uint32_t s = c <= abi::kPipeSwzA ? (f->sel >> (3 * c)) & 7 : c == abi::kPipeSwz1 ? 1 : 0;
            sel |= s << (3 * i);
        }
        const uint64_t base = ml.align_mc(mc) + (t.stencil ? ml.s_off : 0ull);
        const uint64_t va = base;
        const uint32_t layers = P::view_layers(t);
        const uint32_t log2_s = static_cast<uint32_t>(__builtin_ctz(t.samples));
        const bool gfx11 = isa == Isa::kGfx11;
        uint32_t* d = out.words;
        d[0] = static_cast<uint32_t>(va >> 8);
        d[1] = static_cast<uint32_t>(va >> 40) | (gfx11 ? (log2_s << 16) : 0u) |
               (img_format(isa, *f) << 20) | ((t.width - 1) << 30);
        d[2] = ((t.width - 1) >> 2) | ((t.height - 1) << 14) | (gfx11 ? 0 : 1u << 31);
        d[3] = sel | (log2_s << 16) | (ml.sw_mode << 20) | (type << 28);
        d[4] = (is_arr || t.first_layer) ? (((t.first_layer + layers - 1) & 0x1fff) | ((t.first_layer & 0x1fff) << 16)) : 0;
        // MSAA encodes log2(samples) in LAST_LEVEL and MAX_MIP.
        // MAX_MIP moved from word 5 to word 1 on GFX11.
        d[5] = (4u << 20) | (gfx11 ? 0u : log2_s << 4);
        d[6] = d[7] = 0;
        return true;
    }
    const FormatInfo& f = *format_info(t.stencil ? (t.fmt == F::kZ24UnormS8Uint ? F::kR8G8B8A8Uint : F::kR8Uint) : t.fmt);
    const uint32_t base_sel = t.stencil && t.fmt == F::kZ24UnormS8Uint ? 0x207u : f.sel; // byte 3 (A) -> R, 0, 0, 1
    const P::FmtInfo& fi = P::fmt_info(t.fmt);
    const uint32_t level = t.base_level, w = mip(t.width, level), h = mip(t.height, level);
    const bool is3d = t.target == abi::PipeTexTarget::k3D;
    const uint32_t layers = is3d ? mip(t.depth, level) : P::view_layers(t);
    const uint32_t bw = fi.compressed ? (w + 3) / 4 : w;
    const uint32_t pitch = P::linear_pitch(t, level) / fi.bytes; // elements
    if (w > 16384 || h > 16384 || layers > 8192 || pitch > 16384) {
        why = "texture size";
        return false;
    }
    const uint32_t type = image_type(t.target);
    const bool flat2d = type == 9 && isa != Isa::kGfx101;
    // Only GFX10.3+ 2D views have a custom linear pitch, others the natural 256-byte aligned one.
    if (!flat2d && uint64_t{pitch} * fi.bytes != ((uint64_t{bw} * fi.bytes + 255) & ~255ull)) {
        why = "texture pitch";
        return false;
    }
    // Compose the view swizzle with the format's channel placement.
    uint32_t sel = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint8_t c = t.swizzle[i];
        const uint32_t s = c <= abi::kPipeSwzA ? (base_sel >> (3 * c)) & 7 : c == abi::kPipeSwz1 ? 1 : 0;
        sel |= s << (3 * i);
    }
    const uint64_t va = mc + out.offset;
    const bool gfx11 = isa == Isa::kGfx11;
    uint32_t* d = out.words;
    d[0] = static_cast<uint32_t>(va >> 8);
    d[1] = static_cast<uint32_t>(va >> 40) | (img_format(isa, f) << 20) | ((w - 1) << 30);
    d[2] = ((w - 1) >> 2) | ((h - 1) << 14) | (gfx11 ? 0 : 1u << 31); // RESOURCE_LEVEL on GFX10
    d[3] = sel | (0u << 20) | (type << 28); // BASE_LEVEL = LAST_LEVEL = 0, SW_LINEAR
    // 2D linear: DEPTH carries the custom pitch (GFX10.3 and GFX11). Arrays: the last layer.
    const bool array = type == 11 || type == 12 || type == 13;
    const uint32_t depth = flat2d ? pitch - 1 : is3d ? layers - 1 : array ? t.first_layer + layers - 1 : 0;
    d[4] = (depth & 0x1fff) | (flat2d ? ((pitch - 1) >> 13 & 1) << 13 : 0) | (array ? (t.first_layer & 0x1fff) << 16 : 0);
    d[5] = 4u << 20; // PERF_MOD
    d[6] = d[7] = 0;
    return true;
}

void tiled_stencil_descriptor(Isa isa, uint64_t mc, uint32_t width, uint32_t height, uint32_t out[8]) {
    const FormatInfo& f = *format_info(F::kR8Uint);
    const bool gfx11 = isa == Isa::kGfx11;
    out[0] = static_cast<uint32_t>(mc >> 8);
    out[1] = static_cast<uint32_t>(mc >> 40) | (img_format(isa, f) << 20) | ((width - 1) << 30);
    out[2] = ((width - 1) >> 2) | ((height - 1) << 14) | (gfx11 ? 0 : 1u << 31);
    out[3] = f.sel | (24u << 20) | (9u << 28); // SW_64KB_Z_X, 2D, BASE=LAST=0
    out[4] = 0;
    out[5] = 4u << 20;
    out[6] = out[7] = 0;
}

bool sampler_descriptor(Isa isa, const P::TexBinding& b, uint32_t out[4], const char*& why, bool palette) {
    const P::Sampler& s = b.samp;
    const P::Texture& t = b.tex;
    const bool lin = s.min == abi::PipeFilter::kLinear || s.mag == abi::PipeFilter::kLinear;
    uint32_t clamp[3], border = 0;
    bool uses_border = false;
    for (uint32_t i = 0; i < 3; ++i) {
        clamp[i] = clamp_mode(s.wrap[i], lin);
        if (clamp[i] > 7) {
            why = "texture wrap";
            return false;
        }
        uses_border |= clamp[i] == 4 || clamp[i] == 6;
    }
    if (s.compare != abi::kPipeNone && s.compare > 7) {
        why = "shadow sampler";
        return false;
    }
    if (uses_border) {
        // The image DST_SEL applies to fixed border colours as well as texels.
        // Match the sampler before swizzling: an RGB view supplies alpha one
        // even for transparent black. GL_CLAMP keeps its half-border filter.
        const bool integer = P::fmt_is_integer(t.fmt);
        const uint32_t one = integer ? 1u : 0x3f800000u;
        uint32_t v[4];
        __builtin_memcpy(v, s.border, sizeof v);
        if (!v[0] && !v[1] && !v[2] && (!v[3] || v[3] == one)) border = v[3] ? 1 : 0;
        else if (v[0] == one && v[1] == one && v[2] == one && v[3] == one) border = 2;
        else if (palette && isa == Isa::kGfx103 && integer) border = 3;
        else {
            why = "border colour";
            return false;
        }
    }
    const bool unnorm = s.unnormalized || t.target == abi::PipeTexTarget::kRect;
    uint32_t aniso = 0;
    for (uint32_t r = s.max_aniso; r > 1 && aniso < 4; r >>= 1) ++aniso;
    if (unnorm) aniso = 0;
    const bool point = s.min == abi::PipeFilter::kNearest && s.mag == abi::PipeFilter::kNearest;
    const uint32_t cmp = s.compare != abi::kPipeNone ? s.compare : 0u;
    out[0] = clamp[0] | clamp[1] << 3 | clamp[2] << 6 | aniso << 9 | cmp << 12 | uint32_t{unnorm} << 15 |
             uint32_t{point} << 27 | uint32_t{s.cube_faces} << 28; // TRUNC_COORD, DISABLE_CUBE_WRAP
    const float lo = s.min_lod < 0 ? 0 : s.min_lod, hi = s.max_lod;
    out[1] = ufixed(lo, 0, 15, 8) | ufixed(hi < lo ? lo : hi, 0, 15, 8) << 12;
    if (isa == Isa::kGfx103 && aniso) {
        // Program ANISO_THRESHOLD, ANISO_BIAS and PERF_MIP along with MAX_ANISO_RATIO.
        out[0] |= (aniso >> 1) << 16 | aniso << 21;
        out[1] |= (aniso + 6u) << 24;
    }
    const uint32_t bias = static_cast<uint32_t>(static_cast<int32_t>(
                              (s.lod_bias < -16 ? -16 : s.lod_bias > 15.99f ? 15.99f : s.lod_bias) * 256.0f)) & 0x3fff;
    const uint32_t xy = aniso ? 2u : 0u;
    const uint32_t mag = (s.mag == abi::PipeFilter::kLinear) | xy, min = (s.min == abi::PipeFilter::kLinear) | xy;
    const uint32_t mipf = unnorm ? 0 : static_cast<uint32_t>(s.mip); // none, point, linear
    const uint32_t zf = t.target == abi::PipeTexTarget::k3D ? (s.mag == abi::PipeFilter::kLinear ? 2u : 1u) : 0u;
    out[2] = bias | mag << 20 | min << 22 | zf << 24 | mipf << 26;
    out[3] = border << 30;
    why = nullptr;
    return true;
}

bool blend_control(Isa isa, const P::Blend& b, uint32_t& out, const char*& why) {
    out = 0;
    if (!b.enable) return true;
    const uint8_t* tab = isa == Isa::kGfx11 ? kBlendFactors11 : kBlendFactors;
    auto factor = [&](abi::PipeBlendFactor f) {
        const auto i = static_cast<uint32_t>(f);
        return i < sizeof kBlendFactors ? tab[i] : 0xffu;
    };
    const auto eq_rgb = static_cast<uint32_t>(b.eq_rgb), eq_a = static_cast<uint32_t>(b.eq_a);
    if (eq_rgb >= sizeof kBlendEq || eq_a >= sizeof kBlendEq) {
        why = "blend equation";
        return false;
    }
    // MIN and MAX ignore the factors.
    const bool mm_rgb = eq_rgb >= 3, mm_a = eq_a >= 3;
    const uint32_t sc = mm_rgb ? 1 : factor(b.src_rgb), dc = mm_rgb ? 1 : factor(b.dst_rgb);
    const uint32_t sa = mm_a ? 1 : factor(b.src_a), da = mm_a ? 1 : factor(b.dst_a);
    if ((sc | dc | sa | da) > 31) {
        why = "blend factor";
        return false;
    }
    out = sc | uint32_t{kBlendEq[eq_rgb]} << 5 | dc << 8 | sa << 16 | uint32_t{kBlendEq[eq_a]} << 21 | da << 24 |
          (1u << 29) | (1u << 30); // SEPARATE_ALPHA_BLEND, ENABLE
    return true;
}

uint32_t rop3(abi::PipeLogicOp op) {
    const auto i = static_cast<uint32_t>(op);
    return i < sizeof kRop3 ? kRop3[i] : 0xcc;
}

} // namespace fb::rdna
