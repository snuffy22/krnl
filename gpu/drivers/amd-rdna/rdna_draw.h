// AMD RDNA graphics pipeline for single-sample filled primitives.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "abi/drm.h"
#include "drivers/amd-rdna/rdna_cg.h"
#include <stdint.h>

namespace fb::rdna {

// SW_64KB_Z_X Z32 depth tiles. The surface and each row of tiles start on
// a 64 KiB boundary. No mip chain, HTILE or base XOR. The pipe and packer
// equations differ between GFX10.3 and GFX11.
struct DepthLayout {
    uint32_t tiles = 0; // 128x128 tiles per row
    uint32_t bytes = 0;
    uint16_t xmask[10]{}, ymask[10]{};
    bool init(Isa isa, uint32_t gb_addr_config, uint32_t width, uint32_t height);
    uint32_t offset(uint32_t x, uint32_t y) const; // byte offset, checked coordinates
};

// GFX11 attribute ring bytes per shader engine, AMD's size for parts with
// MALL. The ring holds one such part for each SE and starts on 64 KiB.
constexpr uint32_t kAttrRingPerSe = 1408u << 10;

struct DrawState {
    uint64_t border_mc = 0;
    Isa isa = Isa::kGfx103;
    uint64_t color = 0, depth = 0, vs = 0, ps = 0; // MC byte addresses, zero depth is unbound
    uint64_t attr_ring = 0; // GFX11 only
    uint32_t width = 0, height = 0, pitch = 0; // linear color pitch in bytes, multiple of 256
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; // exclusive scissor
    abi::PipePrim prim = abi::PipePrim::kTriangles;
    uint32_t vertices = 0;
    // User SGPRs, default raw vertex descriptor. GFX11 takes exactly four
    // and appends the attribute ring descriptor (isa::Encoder::ngg_begin).
    uint32_t vs_user[32]{}, vs_user_count = 4;
    uint32_t vs_vgprs = 16; // register count, including the vertex ID (v5 on GFX11)
    uint32_t ps_user[12]{}, ps_user_count = 0; // optional image and sampler
    // A native VS exports clip coordinates. The shared frontend instead
    // supplies pre-clipped window coordinates and reciprocal W.
    bool native_vs = false, front_ccw = false, flat_first = false, half_z = false;
    abi::PipeCull cull = abi::PipeCull::kNone;
    float vp_x = 0, vp_y = 0, vp_w = 0, vp_h = 0, vp_near = 0, vp_far = 1;
    abi::PipeCompare depth_func = abi::PipeCompare::kLess;
    uint8_t color_mask = 15;
    bool depth_write = false, flat = false, bgra = true;
    // A packed, prevalidated index array with 'vertices' entries, no base
    // vertex or primitive restart. Leave both fields zero for sequential IDs.
    uint64_t index_mc = 0;
    uint32_t index_bytes = 0; // 2 or 4 bytes per little-endian index

    // General pipe state. With ntargets > 0 the targets replace color,
    // pitch, bgra and color_mask. Each linear target has its own format.
    struct Target {
        uint64_t mc = 0; // 256-byte aligned (64 KiB for tiled MSAA)
        uint32_t pitch = 0; // bytes, multiple of 256 (0 for tiled)
        uint32_t blend = 0; // CB_BLEND_CONTROL
        uint8_t format = 10, number = 0, swap = 0; // CB_COLOR_INFO FORMAT, NUMBER_TYPE, COMP_SWAP
        uint8_t bytes = 4, mask = 15, sw_mode = 0; // 0 = SW_LINEAR, 27 = SW_64KB_R_X
        uint16_t slice_start = 0, slice_max = 0;
    };
    Target targets[8]{};
    uint32_t ntargets = 0, rop3 = 0xcc;
    float blend_color[4]{};
    uint8_t samples = 1; // 1, 2, 4, 8
    bool msaa_en = false, alpha_to_cov = false, sample_shading = false, dual_source = false;
    uint32_t sample_mask = ~0u;
    uint8_t clip_mask = 0, cull_mask = 0;
    uint64_t stencil = 0; // 64 KiB aligned S8 plane
    uint8_t z_format_db = 3; // 1 = Z16_UNORM, 3 = Z32_FLOAT
    uint16_t z_slice_start = 0, z_slice_max = 0;
    bool stencil_en = false;
    struct StencilFace {
        abi::PipeCompare func = abi::PipeCompare::kAlways;
        abi::PipeStencilOp fail = abi::PipeStencilOp::kKeep;
        abi::PipeStencilOp zfail = abi::PipeStencilOp::kKeep;
        abi::PipeStencilOp zpass = abi::PipeStencilOp::kKeep;
        uint8_t ref = 0, mask = 0xff, writemask = 0xff;
    };
    StencilFace st_front{}, st_back{};
    // With ps_general the compiled pixel shader supplies its interface
    // (PixelShader) and the VS exports vs_params parameters.
    bool ps_general = false;
    uint32_t ps_vgprs = 16, ps_input_ena = 2, col_format = 9, z_format = 0, db_shader = 0, shader_mask = 15;
    uint32_t vs_params = 1, ps_params = 1, ps_input_cntl[32]{};
    bool depth_test = true; // with a depth buffer
    bool depth_clamp = false, depth_bounds = false, raster_discard = false, count_samples = false;
    float zmin = 0, zmax = 1;
    abi::PipePolyMode poly_front = abi::PipePolyMode::kFill, poly_back = abi::PipePolyMode::kFill;
    bool offset_front = false, offset_back = false, offset_float = false;
    uint8_t offset_db_bits = 24;
    float offset_factor = 0, offset_units = 0, offset_clamp = 0;
    bool vertex_point_size = false, point_sprite = false, sprite_lower_left = false;
    float point_size = 1, line_width = 1;
    int32_t base_vertex = 0; // added to every index
    uint32_t instances = 1;
    bool instance_id = false; // the VS reads InstanceID (isa::instance_vgpr)
    bool restart = false;
    uint32_t restart_index = ~0u;
    uint32_t pc_lines = 1024; // GFX10.3 parameter cache lines (256 on 1-SE APUs)
    // GFX10.3 native HW tessellation (merged LS-HS + TES as VS)
    bool tess = false;
    uint64_t hs = 0;
    uint32_t hs_user[16]{}, hs_user_count = 0, hs_vgprs = 0, hs_lds_bytes = 0;
    uint32_t ls_hs_config = 0, tf_param = 0;
    bool tess_rings_init = false;
    uint64_t tf_ring_mc = 0;
    uint32_t tf_ring_dw = 0, hs_offchip_param = 0;
    // GFX10.3 native HW geometry shader (merged ES-GS + Copy VS, optionally with TES as ES)
    bool gs = false;
    uint64_t esgs = 0;
    uint32_t gs_user[16]{}, gs_user_count = 0, gs_vgprs = 0, gs_lds_bytes = 0;
    uint32_t gs_onchip_cntl = 0, gs_out_prim = 0, esgs_itemsize = 0, gsvs_itemsize = 0;
    uint32_t gs_vert_itemsize = 0, gs_max_vert_out = 0, gs_invocations = 1;
    bool gs_rings_init = false;
    uint32_t gsvs_ring_size = 0; // in 256-byte units for VGT_GSVS_RING_SIZE (0x30904)
};

// Emit native-endian PM4 after CLEAR_STATE, returning dword count or 0 on error.
// GFX10.3 uses the legacy VS, GFX11 an NGG passthrough primitive shader.
constexpr uint32_t kDrawMaxDw = 640;
uint32_t emit_draw(uint32_t* words, uint32_t capacity, const DrawState& d);

} // namespace fb::rdna
