// Wave32 hardware VS and PS interface: legacy VS on GFX10.x, NGG on GFX11
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "drivers/amd-rdna/rdna_cg.h"
#include "core/pipe.h"

namespace fb::rdna {

// Vertices are interleaved float4 vectors, starting with window XYZ, reciprocal W and
// one varying. VS takes a byte-addressed V# in s[0:3] and vertex ID in v0. The GFX11
// primitive shader takes it in user SGPRs s[8:11] and the attribute ring V# in
// s[12:15] (isa::Encoder::ngg_begin) and stores the varying to the ring.
// PS takes the primitive mask in s0 (no texture) and perspective centre I,J in v[0:1].
// Program SPI_PS_INPUT_CNTL_0.FLAT_SHADE consistently with the PS variant.
struct GraphicsShaders {
    gpu::Vec<uint32_t> vs, ps;
};

bool compile_graphics(Isa target, bool flat, GraphicsShaders& out);

// Returns four host-order words for SPI_SHADER_USER_DATA_VS_0..3.
bool vertex_descriptor(Isa target, uint64_t mc, uint32_t vertex_count, uint32_t out[4]);

// Single-level 2D sampling. The VS exports texture coordinates in PARAM0.
// PS receives T# in s[0:7], S# in s[8:11], then the primitive mask in s12.
// The caller stages source rows at sample_pitch(width) bytes in linear VRAM.
bool compile_sample_graphics(Isa target, GraphicsShaders& out);
uint32_t sample_pitch(uint32_t width);
bool sample_supported(Isa target, const gpu::pipe::TexBinding& binding);
bool sample_descriptor(Isa target, uint64_t mc, const gpu::pipe::TexBinding& binding, uint32_t out[12]);

// General pixel shaders. User SGPRs: s[0:1] image table with kImageStride
// bytes per unit (T# then S#), s[2:3] constant buffer table as for compute,
// s4 and s5 the FragCoord.y scale and offset (pipe::coord_rows). The
// primitive mask follows in s6.
constexpr uint32_t kPixelUserSgprs = 9, kImageStride = 64;
constexpr uint32_t kMaxParams = 32;

struct PixelKey {
    bool flat_colors = false; // kPipeRsFlatShade
    bool alpha_to_one = false; // kPipeMsAlphaToOne
    bool flip_y = false; // lower-left kSamplePos Y
    uint8_t samples = 1; // 1, 2, 4, 8
    uint8_t fp16_targets = 0; // MRTs exported in packed FP16 format
    uint8_t targets = 1; // bound colour targets for Module::color0_all
    bool dual_source = false; // export the second blend source as MRT1
    bool single_level = false; // no mip selection for implicit samples
    bool stencil_copy = false; // internal raw stencil result in MRTZ.y
    bool operator==(const PixelKey&) const = default;
};

struct PixelShader {
    FragmentShader fs;
    uint32_t input_ena = 0; // SPI_PS_INPUT_ENA and SPI_PS_INPUT_ADDR
    uint32_t col_format = 0; // SPI_SHADER_COL_FORMAT
    uint32_t z_format = 0; // SPI_SHADER_Z_FORMAT
    uint32_t db_control = 0; // DB_SHADER_CONTROL shader bits
    uint8_t mrt_mask = 0; // exported colour targets
    bool per_sample = false; // requires PS_ITER_SAMPLE
    // Interpolated parameter p reads FS input params[p], flat when flat[p].
    gpu::Vec<uint8_t> params, flat;
};

bool compile_pixel(Isa target, const gpu::shader::Module& ir, const PixelKey& key, PixelShader& out);

namespace isa { struct Encoder; }
// Shared by PS and CS. Registers are absolute indices. The result is a
// float4 in VGPRs [dst,dst+3] and the normalized coordinates are a float2.
void emit_sample_2d_lz(isa::Encoder& enc, uint32_t dst, uint32_t coords, uint32_t image, uint32_t sampler);

} // namespace fb::rdna
