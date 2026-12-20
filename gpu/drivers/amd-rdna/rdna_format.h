// AMD RDNA image formats, T#/S# descriptors, colour target and blend encodings
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "drivers/amd-rdna/rdna_cg.h"
#include "core/pipe.h"

namespace fb::rdna {

// IMG_FORMAT per generation, CB_COLOR_INFO FORMAT/NUMBER_TYPE/COMP_SWAP
// (cb 0: not renderable) and DST_SEL of the logical R, G, B, A channels.
struct FormatInfo {
    abi::PipeFmt fmt;
    uint8_t img10, img11, cb, number, swap;
    uint16_t sel;
};
const FormatInfo* format_info(abi::PipeFmt fmt);
inline uint32_t img_format(Isa isa, const FormatInfo& f) { return isa == Isa::kGfx11 ? f.img11 : f.img10; }

// GFX10.3 and GFX11 native 64 KiB tiled multisampled surface layout (SW_64KB_R_X / SW_64KB_Z_X).
// Base address is 64 KiB aligned; bytes includes 65280 bytes of alignment slack from a 256-byte BO start.
struct MsLayout {
    uint64_t slice_bytes = 0, s_slice_bytes = 0, s_off = 0, bytes = 0;
    uint32_t sw_mode = 0; // 27 = SW_64KB_R_X (color), 24 = SW_64KB_Z_X (depth/stencil)
    uint8_t db_fmt = 0;   // 1 = Z16_UNORM, 3 = Z32_FLOAT (0 for color or S8-only)
    bool depth = false, stencil = false;
    uint64_t align_mc(uint64_t mc) const { return (mc + 65535ull) & ~65535ull; }
};
bool ms_layout(abi::PipeFmt fmt, uint32_t samples, uint32_t width, uint32_t height, uint32_t depth, MsLayout& out);

// Single-level linear view of t at its base level, or a native tiled MSAA view.
struct ImageView {
    uint32_t words[8]{};
    uint64_t offset = 0, bytes = 0;
};
bool image_descriptor(Isa isa, const gpu::pipe::Texture& t, uint64_t mc, ImageView& out, const char*& why);
void tiled_stencil_descriptor(Isa isa, uint64_t mc, uint32_t width, uint32_t height, uint32_t out[8]);
// Byte offset of t's base level and whether a single-level linear view can represent it.
bool image_view(const gpu::pipe::Texture& t, uint64_t& offset, uint64_t& bytes, const char*& why);
bool sampler_descriptor(Isa isa, const gpu::pipe::TexBinding& b, uint32_t out[4], const char*& why, bool palette = false);

// Mip selection compares squared gradient lengths. MAX_ANISO_RATIO
// encodes log2(ratio), so subtract twice that exponent from float 1.
constexpr uint32_t inverse_aniso_squared(uint32_t sampler_word0) {
    return 0x3f800000u - (((sampler_word0 >> 9) & 7u) << 24);
}

// Typed V# of a vertex buffer: elements of fmt stride bytes apart from mc, bytes in total. The hardware converts
// the format, bounds the record index and supplies (0, 0, 0, 1) for absent components.
bool vertex_descriptor(Isa isa, abi::PipeFmt fmt, uint32_t stride, uint64_t mc, uint64_t bytes, uint32_t out[4], const char*& why);

// CB_BLENDn_CONTROL, or why the state is not representable
bool blend_control(Isa isa, const gpu::pipe::Blend& b, uint32_t& out, const char*& why);
uint32_t rop3(abi::PipeLogicOp op);

} // namespace fb::rdna
