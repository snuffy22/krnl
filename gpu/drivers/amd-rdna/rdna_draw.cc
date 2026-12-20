// RDNA graphics PM4: GFX10.3 legacy VS or GFX11 NGG, one varying and a single MRT.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/amd-rdna/rdna_draw.h"
#include "drivers/common/pm4.h"

namespace fb::rdna {
namespace {

constexpr uint32_t kMaxDimension = 16384;
constexpr uint32_t kSw64KZX = 24;
constexpr uint64_t kLimit = 1ull << 48;
constexpr uint32_t kPcLines = 1024; // Navi 21, 22 and 23 parameter cache
constexpr uint32_t kGfx11BinAlloc = 16; // AMD's PA_SC_BINNER_CNTL_1 allocation count
// NGG subgroup of a VS without LDS: 128 vertices and primitives, and a
// primitive group size of 252 for GFX11 performance (radeonsi).
constexpr uint32_t kNggVerts = 128, kNggPrims = 128, kNggGroup = 252;

constexpr uint32_t depth_bytes(uint32_t width, uint32_t height) {
    return ((width + 127) >> 7) * ((height + 127) >> 7) * 65536;
}

constexpr uint32_t xy(uint32_t x, uint32_t y) { return x | (y << 16); }
uint32_t bits(float v) { return __builtin_bit_cast(uint32_t, v); }

// DI_PT encodings shared by the legacy GFX10 frontends. Require whole
// primitives unless primitive restart is enabled so a malformed count never
// changes the provoking vertex.
uint32_t primitive(abi::PipePrim prim, uint32_t n, bool restart) {
    switch (prim) {
    case abi::PipePrim::kPoints:        return n < 1 ? 0 : 1;
    case abi::PipePrim::kLines:         return n < 2 || (!restart && (n % 2)) ? 0 : 2;
    case abi::PipePrim::kLineStrip:     return n < 2 ? 0 : 3;
    case abi::PipePrim::kLineLoop:      return n < 2 ? 0 : 12;
    case abi::PipePrim::kTriangles:     return n < 3 || (!restart && (n % 3)) ? 0 : 4;
    case abi::PipePrim::kTriangleFan:   return n < 3 ? 0 : 5;
    case abi::PipePrim::kTriangleStrip: return n < 3 ? 0 : 6;
    case abi::PipePrim::kQuads:         return n < 4 || (!restart && (n % 4)) ? 0 : 19;
    case abi::PipePrim::kQuadStrip:     return n < 4 || (!restart && (n % 2)) ? 0 : 20;
    case abi::PipePrim::kPolygon:       return n < 3 ? 0 : 21;
    case abi::PipePrim::kLinesAdj:      return n < 4 || (!restart && (n % 4)) ? 0 : 10;
    case abi::PipePrim::kLineStripAdj:  return n < 4 ? 0 : 11;
    case abi::PipePrim::kTrianglesAdj:  return n < 6 || (!restart && (n % 6)) ? 0 : 12;
    case abi::PipePrim::kTriangleStripAdj: return n < 6 ? 0 : 13;
    case abi::PipePrim::kPatches:       return n < 1 ? 0 : 9;
    default:                            return 0;
    }
}

uint32_t half_12p4(float v) {
    if (!(v > 0.0f)) return 0;
    const float h = v * 8.0f;
    return h >= 65535.0f ? 65535u : static_cast<uint32_t>(h + 0.5f);
}

uint32_t poly_mode_bits(abi::PipePolyMode m) {
    return m == abi::PipePolyMode::kPoint ? 0u : m == abi::PipePolyMode::kLine ? 1u : 2u;
}

uint32_t stencil_op_bits(abi::PipeStencilOp op) {
    switch (op) {
    case abi::PipeStencilOp::kKeep:     return 0;
    case abi::PipeStencilOp::kZero:     return 1;
    case abi::PipeStencilOp::kReplace:  return 3;
    case abi::PipeStencilOp::kIncrSat:  return 5;
    case abi::PipeStencilOp::kDecrSat:  return 6;
    case abi::PipeStencilOp::kInvert:   return 7;
    case abi::PipeStencilOp::kIncrWrap: return 8;
    case abi::PipeStencilOp::kDecrWrap: return 9;
    default:                            return 0;
    }
}

bool valid_viewport(const DrawState& d) {
    // The unclipped rectangle must fit the signed rasterizer coordinate
    // range. Negative height and reversed depth ranges are both legal.
    auto fits = [](float v) { return v >= -32768.0f && v < 32768.0f; };
    return d.vp_w > 0 && d.vp_h != 0 && fits(d.vp_x) && fits(d.vp_y) &&
           fits(d.vp_x + d.vp_w) && fits(d.vp_y + d.vp_h) &&
           d.vp_near >= 0 && d.vp_near <= 1 && d.vp_far >= 0 && d.vp_far <= 1;
}

// Absolute register offsets in bytes, per AMD GC 10.3. The GFX ring
// supplies CLEAR_STATE, cache maintenance and completion around this stream.
struct Stream {
    uint32_t* words;
    uint32_t capacity;
    uint32_t used = 0;
    void operator()(uint32_t v) {
        if (used < capacity) words[used] = v;
        ++used;
    }
    // A fixed-size register packet needs only one bounds check.
    template <uint32_t N>
    void set(uint32_t op, uint32_t index, const uint32_t (&values)[N]) {
        if (used + N + 2 <= capacity) {
            words[used] = pm4_type3(op, N + 1u);
            words[used + 1] = index;
            __builtin_memcpy(words + used + 2, values, sizeof(values));
        }
        used += N + 2;
    }
    template <uint32_t N>
    void ctx(uint32_t reg, const uint32_t (&values)[N]) {
        set(kPm4SetContextReg, (reg - kPm4ContextRegBase) >> 2, values);
    }
    void ctx(uint32_t reg, uint32_t value) { set(kPm4SetContextReg, (reg - kPm4ContextRegBase) >> 2, {value}); }
    void sh(uint32_t reg, uint32_t value) { set(kPm4SetShReg, (reg - kPm4ShRegBase) >> 2, {value}); }
    void ucfg(uint32_t reg, uint32_t value) { set(kPm4SetUconfigReg, (reg - kPm4UconfigRegBase) >> 2, {value}); }
    void ucfg_seq(uint32_t reg, const uint32_t* values, uint32_t n) {
        (*this)(pm4_type3(kPm4SetUconfigReg, n + 1));
        (*this)((reg - kPm4UconfigRegBase) >> 2);
        for (uint32_t i = 0; i < n; ++i) (*this)(values[i]);
    }
    void ucfg_index(uint32_t reg, uint32_t index, uint32_t value) {
        (*this)(pm4_type3(0x7a, 2)); // SET_UCONFIG_REG_INDEX
        (*this)(((reg - kPm4UconfigRegBase) >> 2) | (index << 28));
        (*this)(value);
    }

    // Wave32 VGPRS is the number of eight-register blocks minus one.
    // SGPR allocation is fixed on GFX10, USER_SGPR counts live inputs.
    // Keep denormals, round to nearest, DX10 clamp, MEM_ORDERED and FWD_PROGRESS.
    static constexpr uint32_t kMode = (0xf0u << 12) | (1u << 21);
    static constexpr uint32_t kAllCus = 0xffff, kWaveLimit = 63u << 16;
    static constexpr uint32_t user_sgprs(uint32_t n) { return ((n & 31u) << 1) | ((n >> 5) << 27); }

    void vertex10(const DrawState& d) {
        if (d.border_mc) ctx(0x28080, {static_cast<uint32_t>(d.border_mc >> 8),
                                      static_cast<uint32_t>(d.border_mc >> 40)}); // TA_BC_BASE_ADDR[_HI]
        if ((d.tess && d.tess_rings_init) || (d.gs && d.gs_rings_init)) {
            (*this)(pm4_type3(0x46, 1));
            (*this)(0x0fu | (4u << 8)); // EVENT_WRITE VS_PARTIAL_FLUSH
            (*this)(pm4_type3(0x46, 1));
            (*this)(0x24u);             // EVENT_WRITE VGT_FLUSH
            if (d.tess && d.tess_rings_init) {
                ucfg(0x30938, d.tf_ring_dw); // VGT_TF_RING_SIZE
                ucfg(0x3093c, d.hs_offchip_param); // VGT_HS_OFFCHIP_PARAM
                ucfg(0x30940, static_cast<uint32_t>(d.tf_ring_mc >> 8)); // VGT_TF_MEMORY_BASE
                ucfg(0x30984, static_cast<uint32_t>(d.tf_ring_mc >> 40)); // VGT_TF_MEMORY_BASE_HI
            }
            if (d.gs && d.gs_rings_init) {
                ucfg(0x30904, d.gsvs_ring_size); // VGT_GSVS_RING_SIZE (256-byte units)
            }
        }
        if (d.tess) {
            sh(0xb404, kAllCus); // SPI_SHADER_PGM_RSRC4_HS
            sh(0xb41c, kAllCus | kWaveLimit); // SPI_SHADER_PGM_RSRC3_HS
            const uint32_t ls_pc[] = {static_cast<uint32_t>(d.hs >> 8), static_cast<uint32_t>(d.hs >> 40)};
            pm4_set_sh_reg_seq(*this, 0xb520, ls_pc, 2); // SPI_SHADER_PGM_LO/HI_LS (merged LS-HS)
            const uint32_t lds_gran = ((d.hs_lds_bytes + 1023u) & ~1023u) / 512u;
            // LS_VGPR_COMP_CNT=2 (29:28), MEM_ORDERED (24), FWD_PROGRESS (25), WGP_MODE (26)
            const uint32_t hs_rsrc[] = {
                kMode | (2u << 28) | (7u << 24) | ((d.hs_vgprs - 1) / 8),
                user_sgprs(d.hs_user_count) | (1u << 7) | (lds_gran << 18), // OC_LDS_EN, LDS_SIZE (bits 26:18)
            };
            pm4_set_sh_reg_seq(*this, 0xb428, hs_rsrc, 2); // SPI_SHADER_PGM_RSRC1/2_HS
            if (d.hs_user_count) pm4_set_sh_reg_seq(*this, 0xb430, d.hs_user, d.hs_user_count);
            // VGT_LS_HS_CONFIG uses SET_CONTEXT_REG index 2 on GFX7-10.
            (*this)(pm4_type3(kPm4SetContextReg, 2));
            (*this)(((0x28b58u - 0x28000u) >> 2) | (2u << 28));
            (*this)(d.ls_hs_config);
            ctx(0x28b6c, d.tf_param); // VGT_TF_PARAM
            const uint32_t hos_lvl[] = {0x42800000u, 0u}; // 64.0, 0.0
            pm4_set_context_reg_seq(*this, 0x28a18, hos_lvl, 2); // VGT_HOS_MAX/MIN_TESS_LEVEL
        }
        if (d.gs) {
            sh(0xb204, kAllCus); // SPI_SHADER_PGM_RSRC4_GS
            sh(0xb21c, kAllCus | kWaveLimit); // SPI_SHADER_PGM_RSRC3_GS
            const uint32_t es_pc[] = {static_cast<uint32_t>(d.esgs >> 8), static_cast<uint32_t>(d.esgs >> 40)};
            pm4_set_sh_reg_seq(*this, 0xb320, es_pc, 2); // SPI_SHADER_PGM_LO/HI_ES (merged ES-GS)
            const uint32_t gs_lds_gran = ((d.gs_lds_bytes + 1023u) & ~1023u) / 512u;
            // MEM_ORDERED (25), FWD_PROGRESS (26), WGP_MODE (27), GS_VGPR_COMP_CNT=3 (30:29)
            // RSRC2_GS: USER_SGPR, ES_VGPR_COMP_CNT=3 (17:16), OC_LDS_EN (18) if TES+GS, LDS_SIZE (26:19)
            const uint32_t gs_rsrc[] = {
                kMode | (7u << 25) | (3u << 29) | ((d.gs_vgprs - 1) / 8),
                user_sgprs(d.gs_user_count) | (3u << 16) | (d.tess ? (1u << 18) : 0u) | (gs_lds_gran << 19),
            };
            pm4_set_sh_reg_seq(*this, 0xb228, gs_rsrc, 2); // SPI_SHADER_PGM_RSRC1/2_GS
            if (d.gs_user_count) pm4_set_sh_reg_seq(*this, 0xb230, d.gs_user, d.gs_user_count);
            const uint32_t mv = d.gs_max_vert_out;
            const uint32_t cut = mv <= 128u ? 3u : mv <= 256u ? 2u : mv <= 512u ? 1u : 0u;
            ctx(0x28a40, 3u | (cut << 4) | (1u << 20) | (1u << 21)); // VGT_GS_MODE: SCENARIO_G, GS_WRITE_OPTIMIZE, ONCHIP
            ctx(0x28a44, d.gs_onchip_cntl); // VGT_GS_ONCHIP_CNTL
            ctx(0x28a6c, d.gs_out_prim); // VGT_GS_OUT_PRIM_TYPE (GFX10): 0=pointlist, 1=linestrip, 2=tristrip
            ctx(0x28aac, d.esgs_itemsize); // VGT_ESGS_RING_ITEMSIZE
            ctx(0x28ab0, d.gsvs_itemsize); // VGT_GSVS_RING_ITEMSIZE
            const uint32_t gsvs_offs[3] = {d.gsvs_itemsize, d.gsvs_itemsize, d.gsvs_itemsize};
            pm4_set_context_reg_seq(*this, 0x28a60, gsvs_offs, 3); // VGT_GSVS_RING_OFFSET_1/2/3
            const uint32_t vitem[4] = {d.gs_vert_itemsize, 0u, 0u, 0u};
            pm4_set_context_reg_seq(*this, 0x28b5c, vitem, 4); // VGT_GS_VERT_ITEMSIZE..3
            ctx(0x28b38, mv); // VGT_GS_MAX_VERT_OUT
            ctx(0x28a5c, 2u); // VGT_GS_PER_VS
            ctx(0x28b90, d.gs_invocations > 1 ? (d.gs_invocations << 2) | 1u : 0u); // VGT_GS_INSTANCE_CNT
            ctx(0x28a84, 1u); // VGT_PRIMITIVEID_EN
        }
        sh(0xb104, kAllCus); // SPI_SHADER_PGM_RSRC4_VS
        const uint32_t vs_limit[] = {kAllCus | kWaveLimit, 0}; // RSRC3_VS, SPI_SHADER_LATE_ALLOC_VS
        pm4_set_sh_reg_seq(*this, 0xb118, vs_limit, 2);
        sh(0xb1c0, 0); // SPI_SHADER_REQ_CTRL_VS
        const bool tes_vs = d.tess && !d.gs;
        const uint32_t vs[] = {static_cast<uint32_t>(d.vs >> 8), static_cast<uint32_t>(d.vs >> 40),
                               kMode | (3u << 27) | ((tes_vs || (!d.gs && d.instance_id)) ? 3u << 24 : 0) | ((d.vs_vgprs - 1) / 8),
                               user_sgprs(d.vs_user_count) | (tes_vs ? (1u << 7) : 0u)}; // VGPR_COMP_CNT 3, OC_LDS_EN
        pm4_set_sh_reg_seq(*this, 0xb120, vs, 4);
        if (d.vs_user_count) pm4_set_sh_reg_seq(*this, 0xb130, d.vs_user, d.vs_user_count);
        if (d.tess && d.gs) {
            // LS_EN=1, HS_EN=1, ES_EN=1 (DS/TES), GS_EN=1, VS_EN=2 (COPY), DYNAMIC_HS=1, MAX_PRIMGRP=2, HS/GS/VS_W32_EN
            ctx(0x28b54, 1u | (1u << 2) | (1u << 3) | (1u << 5) | (2u << 6) | (1u << 8) | (2u << 15) |
                         (1u << 21) | (1u << 22) | (1u << 23));
        } else if (d.gs) {
            // ES_EN=2 (REAL), GS_EN=1, VS_EN=2 (COPY), MAX_PRIMGRP=2, GS_W32_EN, VS_W32_EN
            ctx(0x28b54, (2u << 3) | (1u << 5) | (2u << 6) | (2u << 15) | (1u << 22) | (1u << 23));
        } else if (d.tess) {
            // LS_EN=1, HS_EN=1, VS_EN=1 (DS/TES), DYNAMIC_HS=1, MAX_PRIMGRP_IN_WAVE=2, HS_W32_EN, VS_W32_EN
            ctx(0x28b54, 1u | (1u << 2) | (1u << 6) | (1u << 8) | (2u << 15) | (1u << 21) | (1u << 23));
        } else {
            ctx(0x28b54, (1u << 23) | (2u << 15)); // VS_W32_EN, MAX_PRIMGRP_IN_WAVE
        }
    }

    // NGG passthrough without GS_ALLOC_REQ (PRIMGEN_PASSTHRU_NO_MSG): the
    // VS exports the packed primitive from v0, VertexID arrives in v5 and
    // the parameter goes to the attribute ring at user SGPRs 4..7.
    void vertex11(const DrawState& d) {
        sh(0xb204, 1); // SPI_SHADER_PGM_RSRC4_GS, CU_EN, no late allocation
        sh(0xb21c, kAllCus | kWaveLimit); // RSRC3_GS
        const uint32_t es[] = {static_cast<uint32_t>(d.vs >> 8), static_cast<uint32_t>(d.vs >> 40)};
        pm4_set_sh_reg_seq(*this, 0xb320, es, 2); // SPI_SHADER_PGM_LO/HI_ES
        // GS_VGPR_COMP_CNT 0: packed primitive. ES_VGPR_COMP_CNT 0: VertexID, 3: also InstanceID in v8.
        const uint32_t gs[] = {kMode | (3u << 25) | ((d.vs_vgprs - 1) / 8),
                               user_sgprs(d.vs_user_count + 4) | (d.instance_id ? 3u << 16 : 0)};
        pm4_set_sh_reg_seq(*this, 0xb228, gs, 2); // SPI_SHADER_PGM_RSRC1/2_GS
        // Attribute ring V#: 32_32_32_32_FLOAT, a 16-byte slot for each
        // parameter of a vertex, 16-byte swizzle, 32-element index stride, unbounded.
        uint32_t user[12];
        for (uint32_t i = 0; i < 4; ++i) user[i] = d.vs_user[i];
        user[4] = static_cast<uint32_t>(d.attr_ring);
        user[5] = static_cast<uint32_t>(d.attr_ring >> 32) | (16u * (d.vs_params ? d.vs_params : 1) << 16) | (3u << 30);
        user[6] = ~0u;
        user[7] = 0xfacu | (63u << 12) | (2u << 21);
        for (uint32_t i = 4; i < d.vs_user_count; ++i) user[4 + i] = d.vs_user[i];
        pm4_set_sh_reg_seq(*this, 0xb230, user, d.vs_user_count + 4); // SPI_SHADER_USER_DATA_GS_0
        // ES_STAGE_REAL, PRIMGEN_EN, MAX_PRIMGRP_IN_WAVE, GS_W32_EN, PRIMGEN_PASSTHRU_EN and _NO_MSG
        ctx(0x28b54, (2u << 3) | (1u << 13) | (2u << 15) | (1u << 22) | (1u << 25) | (1u << 26));
        ctx(0x28708, 1); // SPI_SHADER_IDX_FORMAT, 1COMP primitive export
        ctx(0x287fc, kNggVerts); // GE_MAX_OUTPUT_PER_SUBGROUP
        ctx(0x28b4c, 1); // GE_NGG_SUBGRP_CNTL, PRIM_AMP_FACTOR
        ctx(0x28b38, 1); // VGT_GS_MAX_VERT_OUT
        ctx(0x28a84, 0); // VGT_PRIMITIVEID_EN
        ctx(0x28b90, 0); // VGT_GS_INSTANCE_CNT
        ctx(0x28aac, 1); // VGT_ESGS_RING_ITEMSIZE
        ctx(0x28838, 30u << 2); // PA_CL_NGG_CNTL, VERTEX_REUSE_DEPTH
    }

    void shaders(const DrawState& d) {
        const bool gfx11 = d.isa == Isa::kGfx11;
        if (gfx11) vertex11(d);
        else vertex10(d);
        sh(0xb004, kAllCus); // SPI_SHADER_PGM_RSRC4_PS
        sh(0xb01c, kAllCus | kWaveLimit | (uint32_t{gfx11} << 22)); // RSRC3_PS, GFX11 LDS_GROUP_SIZE
        sh(0xb0c0, 1 | (3u << 1)); // soft grouping, four requests per CU
        const uint32_t ps[] = {static_cast<uint32_t>(d.ps >> 8), static_cast<uint32_t>(d.ps >> 40),
                               kMode | (3u << 25) | ((d.ps_vgprs - 1) / 8), d.ps_user_count << 1};
        pm4_set_sh_reg_seq(*this, 0xb020, ps, 4);
        if (d.ps_user_count) pm4_set_sh_reg_seq(*this, 0xb030, d.ps_user, d.ps_user_count);

        // VS_EXPORT_COUNT is the number of parameters minus one, at least one.
        ctx(0x286c4, ((d.vs_params ? d.vs_params : 1) - 1) << 1); // SPI_VS_OUT_CONFIG
        if (d.ps_general) {
            if (d.ps_params) pm4_set_context_reg_seq(*this, 0x28644, d.ps_input_cntl, d.ps_params);
        } else ctx(0x28644, d.flat ? 1u << 10 : 0); // PARAM0, optionally FLAT_SHADE
        // SPI_PS_INPUT_ENA/ADDR, SPI_INTERP_CONTROL_0 and SPI_PS_IN_CONTROL.
        // Use hardware (s,t,0,1) for point coordinates.
        const uint32_t sprite = (1u << 1) | (2u << 2) | (3u << 5) | (1u << 11) | (uint32_t{d.sprite_lower_left} << 14);
        const uint32_t ps_control = (1u << 15) | ((d.ps_input_ena & 0x44u) ? 1u << 14 : 0u) | (d.ps_general ? d.ps_params : 1);
        ctx(0x286cc, {d.ps_input_ena, d.ps_input_ena, 1u | (d.point_sprite ? sprite : 0u), ps_control});
        ctx(0x286e0, d.samples > 1 && d.msaa_en && d.sample_shading ? 2u << 16 : 0u); // SPI_BARYC_CNTL
        const uint32_t cc = d.clip_mask | d.cull_mask;
        const bool cc0 = (cc & 0x0fu) != 0, cc1 = (cc & 0xf0u) != 0;
        const uint32_t npos = 1u + uint32_t{d.vertex_point_size} + uint32_t{cc0} + uint32_t{cc1};
        // SPI_SHADER_POS_FORMAT, Z_FORMAT and COL_FORMAT
        const uint32_t pos = 4u | (npos > 1 ? 4u << 4 : 0u) | (npos > 2 ? 4u << 8 : 0u) |
                             (npos > 3 ? 4u << 12 : 0u);
        ctx(0x2870c, {pos, d.z_format, d.col_format});
        ctx(0x2881c, uint32_t{d.clip_mask} | (cc << 8) |
                     (d.vertex_point_size ? (1u << 16) | (1u << 21) | (1u << 24) : 0u) |
                     (cc0 ? 1u << 22 : 0u) | (cc1 ? 1u << 23 : 0u)); // PA_CL_VS_OUT_CNTL
    }

    // Single layer, uncompressed linear. On GFX10.3 the MIP0_WIDTH field
    // supplies the custom pitch in pixels. CB_COLORn registers are 0x3c apart,
    // the extended base, ATTRIB2 and ATTRIB3 arrays four bytes apart.
    // GFX11 drops ENDIAN, CMASK and RESOURCE_LEVEL, and CB_COLORn_DCC_CONTROL
    // becomes FDCC_CONTROL with the same uncompressed block size field.
    void target(bool gfx11, uint32_t n, uint64_t mc, uint32_t pitch_px, uint32_t height, uint32_t info,
                uint32_t blend, uint32_t sw_mode = 0, uint32_t log2_samples = 0,
                uint32_t slice_start = 0, uint32_t slice_max = 0) {
        ctx(0x28c60 + 0x3c * n, static_cast<uint32_t>(mc >> 8)); // CB_COLORn_BASE
        ctx(0x28e40 + 4 * n, static_cast<uint32_t>(mc >> 40));
        // CB_COLORn_VIEW, INFO, ATTRIB and DCC_CONTROL (disabled)
        const uint32_t attr = gfx11 ? (log2_samples | (log2_samples << 3))
                                     : ((log2_samples << 12) | (log2_samples << 15));
        ctx(0x28c6c + 0x3c * n, {slice_start | (slice_max << 13), info, attr, 2u << 2});
        ctx(0x28ec0 + 4 * n, ((pitch_px - 1) << 14) | (height - 1));
        const uint32_t a3 = (slice_max & 0x7ffu) | (sw_mode << 14) | (gfx11 ? 1u << 24 : (1u << 24) | (1u << 26) | (1u << 27));
        ctx(0x28ee0 + 4 * n, a3); // 2D, MIP0_DEPTH, SW_MODE, CMASK aligned, level 1
        ctx(0x28780 + 4 * n, blend | (gfx11 && (blend & (1u << 30)) ? 1u << 31 : 0)); // CB_BLENDn_CONTROL (DISABLE_ROP3 on GFX11)
    }

    void targets(const DrawState& d) {
        const bool gfx11 = d.isa == Isa::kGfx11;
        const uint32_t ln = static_cast<uint32_t>(__builtin_ctz(d.samples));
        if (d.ntargets) {
            uint32_t mask = 0;
            for (uint32_t n = 0; n < d.ntargets; ++n) {
                const auto& t = d.targets[n];
                if (!t.mc) {
                    ctx(0x28c70 + 0x3c * n, 0); // FORMAT INVALID
                    continue;
                }
                // Clamp normalized blending, bypass it for integers, round others (AMD register spec).
                const bool norm = t.number <= 1 || t.number == 6, integer = t.number == 4 || t.number == 5;
                const uint32_t info = (t.format << (gfx11 ? 0 : 2)) | (t.number << 8) | (t.swap << 11) |
                                      (uint32_t{norm} << 15) | (uint32_t{integer} << 16) | (1u << 17) |
                                      (uint32_t{!norm} << 18);
                const uint32_t wpx = t.sw_mode ? d.width : t.pitch / t.bytes;
                target(gfx11, n, t.mc, wpx, d.height, info, t.blend, t.sw_mode, ln, t.slice_start, t.slice_max);
                mask |= uint32_t{t.mask} << (4 * n);
            }
            for (uint32_t n = d.ntargets; n < 8; ++n) {
                ctx(0x28c70 + 0x3c * n, 0);
                if (n == 1 && d.dual_source) ctx(0x28784, 1u << 30); // CB_BLEND1_CONTROL for dual-source src1
            }
            ctx(0x28238, {mask, d.shader_mask}); // CB_TARGET_MASK, CB_SHADER_MASK
            uint32_t rgba[4];
            for (uint32_t c = 0; c < 4; ++c) rgba[c] = bits(d.blend_color[c]);
            pm4_set_context_reg_seq(*this, 0x28414, rgba, 4); // CB_BLEND_RED..ALPHA
        } else {
            const uint32_t info = (10u << (gfx11 ? 0 : 2)) | (uint32_t{d.bgra} << 11) | (1u << 15) | (1u << 17);
            target(gfx11, 0, d.color, d.pitch / 4, d.height, info, 0);
            ctx(0x28238, {d.color_mask, 15}); // CB_TARGET_MASK, CB_SHADER_MASK
        }
        ctx(0x28808, (d.rop3 << 16) | (1u << 4) | 1); // ROP3, normal, no dual quad
        ctx(0x28750, 0xff); // SX_PS_DOWNCONVERT_CONTROL

        // DB_RENDER_CONTROL, DB_COUNT_CONTROL and DB_DEPTH_VIEW
        const uint32_t count = d.count_samples ? ((1u << 1) | (ln << 4) | (1u << 8) | (0xffu << 24)) : (gfx11 ? 0u : 1u);
        ctx(0x28000, {0, count, d.z_slice_start | (uint32_t{d.z_slice_max} << 13)});
        ctx(0x28010, 1u << 27); // centroid computation mode
        if (!gfx11) ctx(0x28038, 2); // DB_DFSM_CONTROL, no punchout
        ctx(0x2801c, xy(d.width - 1, d.height - 1)); // DB_DEPTH_SIZE_XY
        if (!gfx11) ctx(0x2803c, 1u << 28); // DB_DEPTH_INFO, resource level 1
        // Z32_FLOAT or Z16_UNORM, GFX11 sets ITERATE_256 as radeonsi does.
        // Always program NUM_SAMPLES on GFX11 even without a depth buffer.
        const uint32_t z_info = d.depth ? (kSw64KZX << 4) | (ln << 2) | d.z_format_db | (uint32_t{gfx11} << 20) : (ln << 2);
        const uint32_t s_info = d.stencil ? (kSw64KZX << 4) | 1u | (uint32_t{gfx11} << 20) : 0;
        const uint32_t z = static_cast<uint32_t>(d.depth >> 8), s = static_cast<uint32_t>(d.stencil >> 8);
        const uint32_t zh = static_cast<uint32_t>(d.depth >> 40), sh = static_cast<uint32_t>(d.stencil >> 40);
        // DB_Z/STENCIL_INFO and matching read/write bases, with high parts separately.
        ctx(0x28040, {z_info, s_info, z, s, z, s});
        ctx(0x28068, {zh, sh, zh, sh});
        ctx(0x28abc, 0); // DB_HTILE_SURFACE
        const uint32_t zfunc = static_cast<uint32_t>(d.depth_func);
        uint32_t db_ctl = d.depth && d.depth_test ? 2u | (uint32_t{d.depth_write} << 2) | (zfunc << 4) : 0;
        if (d.stencil && d.stencil_en) {
            db_ctl |= 1u | (1u << 7) | (static_cast<uint32_t>(d.st_front.func) << 8) |
                      (static_cast<uint32_t>(d.st_back.func) << 20);
            const uint32_t ops = stencil_op_bits(d.st_front.fail) | (stencil_op_bits(d.st_front.zpass) << 4) |
                                 (stencil_op_bits(d.st_front.zfail) << 8) | (stencil_op_bits(d.st_back.fail) << 12) |
                                 (stencil_op_bits(d.st_back.zpass) << 16) | (stencil_op_bits(d.st_back.zfail) << 20);
            ctx(0x2842c, ops); // DB_STENCIL_CONTROL
            ctx(0x28430, d.st_front.ref | (uint32_t{d.st_front.mask} << 8) | (uint32_t{d.st_front.writemask} << 16) | (1u << 24));
            ctx(0x28434, d.st_back.ref | (uint32_t{d.st_back.mask} << 8) | (uint32_t{d.st_back.writemask} << 16) | (1u << 24));
        }
        if (d.depth && d.depth_bounds) {
            db_ctl |= 1u << 3;
            const uint32_t zb[2] = {bits(d.zmin), bits(d.zmax)};
            pm4_set_context_reg_seq(*this, 0x28020, zb, 2); // DB_DEPTH_BOUNDS_MIN/MAX
        }
        uint32_t eqaa = (3u << 16) | (1u << 20);
        if (d.samples > 1) {
            eqaa |= ln | (ln << 8) | (ln << 12);
            if (d.msaa_en && d.sample_shading) eqaa |= ln << 4;
        }
        ctx(0x28800, {db_ctl, eqaa}); // DB_DEPTH_CONTROL, DB_EQAA
        // GFX10.3 PA_CL_VRS_CNTL: override the shading rate for sample
        // iteration and clear the override again for pixel shading.
        if (d.isa == Isa::kGfx103) ctx(0x28848, d.samples > 1 && d.msaa_en && d.sample_shading ? 1u << 9 : 0u);
        ctx(0x28b70, d.alpha_to_cov ? (1u | (3u << 8) | (1u << 10) | (2u << 14) | (1u << 16)) : 0u); // DB_ALPHA_TO_MASK
        // EARLY_Z_THEN_LATE_Z as radv unless the shader requested LATE_Z (writes_mem).
        // GFX10 bit 15: DUAL_QUAD_DISABLE; GFX11 bit 15: OVERRIDE_INTRINSIC_RATE_ENABLE (must be 0 for MSAA).
        const uint32_t z_order = (d.db_shader & ((3u << 4) | (1u << 9))) ? 0u : (1u << 4);
        ctx(0x2880c, d.db_shader | z_order | (d.alpha_to_cov ? 0u : 1u << 11) | (gfx11 ? 0u : 1u << 15));
    }

    void raster(const DrawState& d) {
        const uint32_t br = xy(d.width, d.height);
        ctx(0x28030, {0, br}); // PA_SC_SCREEN_SCISSOR
        ctx(0x28200, {0, 1u << 31, br, 0xffff}); // window offset, scissor and cliprects pass
        ctx(0x28230, 0xaa99aaaau); // PA_SC_EDGERULE, top left
        ctx(0x28240, {1u << 31, br}); // PA_SC_GENERIC_SCISSOR
        ctx(0x28250, {xy(d.x0, d.y0) | (1u << 31), xy(d.x1, d.y1)}); // PA_SC_VPORT_SCISSOR_0
        ctx(0x282d0, {0, bits(1.0f)}); // PA_SC_VPORT_ZMIN/ZMAX_0
        if (d.native_vs) {
            const float sx = d.vp_w * 0.5f, sy = d.vp_h * 0.5f;
            const float sz = (d.vp_far - d.vp_near) * (d.half_z ? 1.0f : 0.5f);
            const float oz = d.half_z ? d.vp_near : (d.vp_near + d.vp_far) * 0.5f;
            const uint32_t vp[] = {bits(sx), bits(d.vp_x + sx), bits(sy), bits(d.vp_y + sy), bits(sz), bits(oz)};
            pm4_set_context_reg_seq(*this, 0x2843c, vp, 6); // PA_CL_VPORT_{X,Y,Z}{SCALE,OFFSET}
            const float zlo = d.vp_near < d.vp_far ? d.vp_near : d.vp_far;
            const float zhi = d.vp_near > d.vp_far ? d.vp_near : d.vp_far;
            const uint32_t zr[2] = {bits(d.depth_clamp ? zlo : 0.0f), bits(d.depth_clamp ? zhi : 1.0f)};
            pm4_set_context_reg_seq(*this, 0x282d0, zr, 2); // PA_SC_VPORT_ZMIN/ZMAX_0
            ctx(0x28810, (uint32_t{d.half_z} << 19) | (1u << 24) | (d.raster_discard ? 1u << 22 : 0u) |
                         (d.depth_clamp ? (1u << 26) | (1u << 27) : 0u)); // [0,W] or [-W,W], linear attr clip, discard, depth clamp
            // Front winding is specified after the viewport transform. A
            // polygon takes its flat attributes from the first vertex in GL.
            const bool last = !d.flat_first && d.prim != abi::PipePrim::kPolygon;
            uint32_t su_sc = static_cast<uint32_t>(d.cull) | (uint32_t{!d.front_ccw} << 2) | (uint32_t{last} << 19);
            if (d.poly_front != abi::PipePolyMode::kFill || d.poly_back != abi::PipePolyMode::kFill)
                su_sc |= (1u << 3) | (poly_mode_bits(d.poly_front) << 5) | (poly_mode_bits(d.poly_back) << 8);
            if (d.offset_front || d.offset_back) {
                su_sc |= (uint32_t{d.offset_front} << 11) | (uint32_t{d.offset_back} << 12);
                const uint32_t db_fmt = (0x100u - d.offset_db_bits) | (uint32_t{d.offset_float} << 8);
                ctx(0x28b78, db_fmt); // PA_SU_POLY_OFFSET_DB_FMT_CNTL
                ctx(0x28b7c, bits(d.offset_clamp)); // PA_SU_POLY_OFFSET_CLAMP
                const uint32_t off[4] = {bits(d.offset_factor * 16.0f), bits(d.offset_units),
                                         bits(d.offset_factor * 16.0f), bits(d.offset_units)};
                pm4_set_context_reg_seq(*this, 0x28b80, off, 4); // PA_SU_POLY_OFFSET_{FRONT,BACK}_{SCALE,OFFSET}
            }
            ctx(0x28814, {su_sc, 0x43f}); // reciprocal W, viewport scale and offset on all axes
            const uint32_t psize = half_12p4(d.point_size);
            const uint32_t size = psize | (psize << 16);
            // PA_SU_POINT_SIZE, PA_SU_POINT_MINMAX and PA_SU_LINE_CNTL
            ctx(0x28a00, {size, d.vertex_point_size ? (8u | (32768u << 16)) : size, half_12p4(d.line_width)});
        } else {
            // The common frontend already clips and maps vertices to window space.
            ctx(0x28810, {(1u << 19) | (1u << 16), 0, 3u << 8}); // DX clip space, no cull, pre-divided XYZ
        }
        const bool ms_on = d.samples > 1 && d.msaa_en;
        const uint32_t ln = static_cast<uint32_t>(__builtin_ctz(d.samples));
        ctx(0x28be4, 1u | (2u << 1) | (5u << 3)); // pixel center 0.5, even rounding, 1/256
        ctx(0x28a48, (ms_on ? 1u : 0u) | (1u << 1) | (1u << 5)); // MSAA_ENABLE, viewport scissor, alternate RBs
        // Walk fence, tile and supertile order, multi-SE discard and EOV.
        ctx(0x28a4c, (1u << 2) | (1u << 3) | (3u << 4) | (3u << 7) |
                     (ms_on && d.sample_shading ? 1u << 16 : 0u) | (1u << 17) | (3u << 25) | (7u << 28));
        static constexpr uint32_t kMaxDist[4] = {0u, 4u, 6u, 7u};
        // PA_SC_LINE_CNTL and PA_SC_AA_CONFIG
        ctx(0x28bdc, {ms_on ? (1u << 9) : 0u, ms_on ? (ln | (kMaxDist[ln] << 13) | (ln << 20)) : 0u});
        if (d.samples > 1) {
            static constexpr float k2[][2] = {{0.75f, 0.75f}, {0.25f, 0.25f}};
            static constexpr float k4[][2] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
            static constexpr float k8[][2] = {{0.5625f, 0.3125f}, {0.4375f, 0.6875f}, {0.8125f, 0.5625f}, {0.3125f, 0.1875f},
                                              {0.1875f, 0.8125f}, {0.0625f, 0.4375f}, {0.6875f, 0.9375f}, {0.9375f, 0.0625f}};
            const float (*pos)[2] = d.samples == 2 ? k2 : d.samples == 4 ? k4 : k8;
            uint32_t locs[4]{}, dist[16]{};
            for (uint32_t i = 0; i < d.samples; ++i) {
                const int32_t x = static_cast<int32_t>(pos[i][0] * 16.0f) - 8;
                const int32_t y = static_cast<int32_t>(pos[i][1] * 16.0f) - 8;
                locs[i / 4] |= (static_cast<uint32_t>(x) & 0xfu) << ((i % 4) * 8) |
                               (static_cast<uint32_t>(y) & 0xfu) << ((i % 4) * 8 + 4);
                dist[i] = static_cast<uint32_t>(x * x + y * y);
            }
            uint32_t regs[16];
            for (uint32_t px = 0; px < 4; ++px)
                for (uint32_t k = 0; k < 4; ++k) regs[px * 4 + k] = locs[k];
            uint64_t prio = 0;
            uint32_t used = 0;
            for (uint32_t k = 0; k < d.samples; ++k) {
                uint32_t best = 0;
                while (used >> best & 1u) ++best;
                for (uint32_t i = best + 1; i < d.samples; ++i)
                    if (!(used >> i & 1u) && dist[i] < dist[best]) best = i;
                used |= 1u << best;
                for (uint32_t e = k; e < 16; e += d.samples) prio |= uint64_t{best} << (e * 4);
            }
            const uint32_t cp[2] = {static_cast<uint32_t>(prio), static_cast<uint32_t>(prio >> 32)};
            pm4_set_context_reg_seq(*this, 0x28bd4, cp, 2); // PA_SC_CENTROID_PRIORITY_0/1
            pm4_set_context_reg_seq(*this, 0x28bf8, regs, 16); // PA_SC_AA_SAMPLE_LOCS_PIXEL_*
        }
        uint32_t aa_mask = ~0u;
        if (ms_on) {
            const uint32_t m = d.sample_mask & ((1u << d.samples) - 1u);
            uint32_t q = 0;
            for (uint32_t k = 0; k < 16; k += d.samples) q |= m << k;
            aa_mask = q | (q << 16);
        }
        ctx(0x28c38, {aa_mask, aa_mask}); // PA_SC_AA_MASK_X0Y0_X1Y0, X0Y1_X1Y1
        // Disable binning and bound the parameter-cache reservation.
        ctx(0x28c44, 2u | (2u << 4) | (2u << 7) | (1u << 18) | (63u << 19) | (3u << 27));
        if (d.isa == Isa::kGfx11) {
            ctx(0x28c48, kGfx11BinAlloc | (1023u << 16));
            ctx(0x28c50, 16); // PA_SC_NGG_MODE_CNTL, MAX_DEALLOCS_IN_WAVE
            return;
        }
        const uint32_t pc = d.pc_lines ? d.pc_lines : kPcLines;
        ctx(0x28c48, (pc / 3 - 1) | (1023u << 16)); // three lines per allocation
        ctx(0x28c50, pc / 2); // PA_SC_NGG_MODE_CNTL
        ctx(0x28c58, 14); // VGT_VERTEX_REUSE_BLOCK_CNTL, legacy
    }

    // radeonsi's GE ring setup: SPI_GS_THROTTLE_CNTL1/2 and the attribute
    // ring base and per-SE size with L1_POLICY 1, the same on every draw.
    void rings11(const DrawState& d) {
        const uint32_t ring[] = {0x12355123, 0x1544d, static_cast<uint32_t>(d.attr_ring >> 16),
                                 ((kAttrRingPerSe >> 16) - 1) | (1u << 17)};
        ucfg_seq(0x31110, ring, 4);
        const uint32_t out_prim = d.prim == abi::PipePrim::kPoints ? 0u
                                  : (d.prim == abi::PipePrim::kLines || d.prim == abi::PipePrim::kLineStrip ||
                                     d.prim == abi::PipePrim::kLineLoop) ? 1u : 2u;
        ucfg(0x30998, out_prim); // VGT_GS_OUT_PRIM_TYPE: 0=pointlist, 1=linestrip, 2=tristrip
    }

    void draw(uint32_t prim, const DrawState& d) {
        // GE_MIN_VTX_INDX, GE_INDX_OFFSET, GE_MULTI_PRIM_IB_RESET_EN
        const uint32_t index[] = {0, static_cast<uint32_t>(d.base_vertex), d.restart ? 1u : 0u};
        ucfg_seq(0x30924, index, 3);
        if (d.restart) ctx(0x2840c, d.restart_index); // VGT_MULTI_PRIM_IB_RESET_INDX
        ucfg(0x30964, ~0u); // GE_MAX_VTX_INDX
        ucfg(0x30968, 0); // VGT_INSTANCE_BASE_ID
        if (d.isa == Isa::kGfx11) ucfg(0x3096c, kNggPrims | (kNggVerts << 9) | (kNggGroup << 21));
        else {
            // Match GE primitive groups to the patches or GS primitives in
            // the subgroup. Break tessellation waves at instance boundaries.
            const uint32_t prim_group = d.tess ? (d.ls_hs_config & 0xffu) : d.gs ? ((d.gs_onchip_cntl >> 11) & 0x7ffu) : 128u;
            ucfg(0x3096c, prim_group | (256u << 9) | (d.tess ? (1u << 18) : 0u)); // GE_CNTL
        }
        ucfg(0x30980, 0); // GE_PC_ALLOC, no oversubscription
        ucfg(0x30988, 0); // GE_USER_VGPR_EN
        ucfg_index(0x30908, 1, prim); // VGT_PRIMITIVE_TYPE
        // DRAW_INDEX_AUTO overwrites VGT_INDEX_TYPE. Always set it for a
        // fresh draw, including the instance packing field on GFX10.3.
        ucfg_index(0x3090c, 2, d.index_bytes == 4 ? 1 : 0); // VGT_INDEX_32 or VGT_INDEX_16
        (*this)(pm4_type3(kPm4NumInstances, 1));
        (*this)(d.instances);
        if (d.index_bytes) {
            (*this)(pm4_type3(0x27, 5)); // DRAW_INDEX_2
            (*this)(d.vertices); // MAX_SIZE counts indices from INDEX_BASE
            (*this)(static_cast<uint32_t>(d.index_mc));
            (*this)(static_cast<uint32_t>(d.index_mc >> 32));
            (*this)(d.vertices);
            (*this)(0); // DI_SRC_SEL_DMA
        } else {
            (*this)(pm4_type3(kPm4DrawIndexAuto, 2));
            (*this)(d.vertices);
            (*this)(2); // DI_SRC_SEL_AUTO_INDEX
        }
    }
};

bool target_valid(uint64_t mc, uint32_t pitch, uint32_t bytes, uint32_t width, uint32_t height, uint32_t sw_mode = 0) {
    if (bytes != 1 && bytes != 2 && bytes != 4 && bytes != 8 && bytes != 16) return false;
    if (sw_mode) return !(mc & 65535) && mc < kLimit;
    return pitch >= width * bytes && pitch <= kMaxDimension * bytes && !(pitch & 255) && !(mc & 255) && mc < kLimit &&
           mc <= kLimit - uint64_t{pitch} * height;
}

bool targets_valid(const DrawState& d) {
    if (d.ntargets > 8) return false;
    if (!d.ntargets) return d.color && d.color_mask <= 15 && target_valid(d.color, d.pitch, 4, d.width, d.height);
    for (uint32_t n = 0; n < d.ntargets; ++n) {
        const auto& t = d.targets[n];
        if (t.mc && (t.mask > 15 || !target_valid(t.mc, t.pitch, t.bytes, d.width, d.height, t.sw_mode))) return false;
    }
    return true;
}

} // namespace

uint32_t emit_draw(uint32_t* words, uint32_t capacity, const DrawState& d) {
    const uint32_t prim = primitive(d.prim, d.vertices, d.restart);
    if (d.index_bytes || d.index_mc) {
        if ((d.index_bytes != 2 && d.index_bytes != 4) || !d.index_mc || (d.index_mc & (d.index_bytes - 1)) ||
            d.index_mc > kLimit - uint64_t{d.vertices} * d.index_bytes) return 0;
    }
    const bool gfx11 = d.isa == Isa::kGfx11;
    if (gfx11 && ((d.vs_user_count != 4 && d.vs_user_count != 6 && d.vs_user_count != 8) || d.vs_vgprs < 6 || !d.attr_ring || (d.attr_ring & 65535) ||
                  d.attr_ring > kLimit - kAttrRingPerSe)) return 0;
    if (d.tess && (gfx11 || !d.hs || (d.hs & 255) || d.hs >= kLimit || !d.hs_vgprs || d.hs_vgprs > 256 ||
                   d.hs_user_count > 16 || d.hs_lds_bytes > 65536 || !d.ls_hs_config)) return 0;
    if (d.gs && (gfx11 || !d.esgs || (d.esgs & 255) || d.esgs >= kLimit || !d.gs_vgprs || d.gs_vgprs > 256 ||
                 d.gs_user_count > 16 || d.gs_lds_bytes > 65536 || !d.gs_onchip_cntl || !d.esgs_itemsize ||
                 !d.gsvs_itemsize || !d.gs_vert_itemsize || !d.gs_max_vert_out || d.gs_max_vert_out > 1024 ||
                 !d.gs_invocations || d.gs_invocations > 32 || d.gs_out_prim > 2 || (d.gs_rings_init && !d.gsvs_ring_size))) return 0;
    if (!words || !prim || (d.isa != Isa::kGfx103 && !gfx11) || !d.width || !d.height ||
        !d.vs_vgprs || d.vs_vgprs > 256 || d.vs_user_count > 32 || (d.instance_id && d.vs_vgprs <= (gfx11 ? 8u : 3u)) ||
        d.cull > abi::PipeCull::kFrontAndBack || (d.native_vs && !valid_viewport(d)) ||
        d.width > kMaxDimension || d.height > kMaxDimension || !targets_valid(d) ||
        d.x0 >= d.x1 || d.y0 >= d.y1 || d.x1 > d.width || d.y1 > d.height ||
        d.depth_func > abi::PipeCompare::kAlways || d.ps_user_count > 12 || !d.instances ||
        (d.samples != 1 && d.samples != 2 && d.samples != 4 && d.samples != 8) ||
        !d.ps_vgprs || d.ps_vgprs > 256 || d.ps_params > 32 || d.vs_params > 32 ||
        !d.vs || !d.ps || (d.depth & 65535) || (d.stencil & 65535) ||
        ((d.vs | d.ps) & 255) || (d.vs | d.ps | d.depth | d.stencil) >= kLimit ||
        (d.samples == 1 && d.depth > kLimit - depth_bytes(d.width, d.height))) return 0;
    Stream stream{words, capacity};
    stream.shaders(d);
    stream.targets(d);
    stream.raster(d);
    if (gfx11) stream.rings11(d);
    stream.draw(prim, d);
    return stream.used <= capacity ? stream.used : 0;
}

// AMD addrlib Gfx11 SW_64KB_Z_X, 32 bpp, one sample: the contributions of
// X and Y bits 3..9 to the 64 KiB tile offset, per NUM_PIPES and NUM_PKRS
// of GB_ADDR_CONFIG. The block number above bit 15 is linear.
struct Gfx11Z {
    uint16_t config;
    uint16_t x[7], y[7];
};
constexpr Gfx11Z kGfx11Z[] = {
    {0x000, {0x0100, 0x0400, 0x1000, 0x6000, 0x0800, 0x0000, 0x0000}, {0x0200, 0x0800, 0x2000, 0x9000, 0x0400, 0x0000, 0x0000}},
    {0x001, {0x0200, 0x0100, 0x1000, 0x4000, 0x2000, 0x0800, 0x0000}, {0x0400, 0x0900, 0x2000, 0xc000, 0x1000, 0x0000, 0x0000}},
    {0x101, {0x0200, 0x0100, 0x1000, 0x4000, 0x2000, 0x0800, 0x0000}, {0x0400, 0x0900, 0x2000, 0xc000, 0x1000, 0x0000, 0x0000}},
    {0x002, {0x0400, 0x0200, 0x1100, 0x4000, 0x8000, 0x2000, 0x0000}, {0x0800, 0x0300, 0x2100, 0x8000, 0x4000, 0x1000, 0x0000}},
    {0x102, {0x0400, 0x0200, 0x1100, 0x4000, 0x8000, 0x2000, 0x0000}, {0x0800, 0x0300, 0x2100, 0x8000, 0x4000, 0x1000, 0x0000}},
    {0x202, {0x0400, 0x0200, 0x9000, 0x2100, 0x4000, 0x0000, 0x0000}, {0x0800, 0x0300, 0x8000, 0x4100, 0x2000, 0x1000, 0x0000}},
    {0x003, {0x0800, 0x0200, 0x0500, 0x4000, 0x8000, 0x2000, 0x0000}, {0x1000, 0x0300, 0x2500, 0x8000, 0x4000, 0x0000, 0x0000}},
    {0x103, {0x0800, 0x0200, 0x0500, 0x4000, 0x8000, 0x2000, 0x0000}, {0x1000, 0x0300, 0x2500, 0x8000, 0x4000, 0x0000, 0x0000}},
    {0x203, {0x0800, 0x0200, 0x2400, 0x4100, 0x8000, 0x0000, 0x0000}, {0x1000, 0x0300, 0x0400, 0x8100, 0x4000, 0x2000, 0x0000}},
    {0x303, {0x0800, 0x0200, 0x8000, 0x2400, 0x4100, 0x0000, 0x0000}, {0x1000, 0x0300, 0x0400, 0xc000, 0x2100, 0x0000, 0x0000}},
    {0x004, {0x0400, 0x0200, 0x9000, 0x2100, 0x4000, 0x0000, 0x0000}, {0x0800, 0x0300, 0x8000, 0x4100, 0x2000, 0x1000, 0x0000}},
    {0x104, {0x0400, 0x0200, 0x9000, 0x2100, 0x4000, 0x0000, 0x0000}, {0x0800, 0x0300, 0x8000, 0x4100, 0x2000, 0x1000, 0x0000}},
    {0x204, {0x1000, 0x0200, 0x0c00, 0x4100, 0x8000, 0x0000, 0x0000}, {0x2000, 0x0300, 0x0400, 0x8900, 0x4000, 0x0000, 0x0000}},
    {0x304, {0x1000, 0x0200, 0x0800, 0x4400, 0x8100, 0x0000, 0x0000}, {0x2000, 0x0300, 0x0400, 0x8800, 0x4100, 0x0000, 0x0000}},
    {0x404, {0x1000, 0x0200, 0x0800, 0xc000, 0x0400, 0x0100, 0x0000}, {0x2000, 0x0300, 0x0400, 0x8000, 0x4800, 0x0100, 0x0000}},
    {0x005, {0x0800, 0x0200, 0x2400, 0x4100, 0x8000, 0x0000, 0x0000}, {0x1000, 0x0300, 0x0400, 0x8100, 0x4000, 0x2000, 0x0000}},
    {0x105, {0x0800, 0x0200, 0x2400, 0x4100, 0x8000, 0x0000, 0x0000}, {0x1000, 0x0300, 0x0400, 0x8100, 0x4000, 0x2000, 0x0000}},
    {0x205, {0x0800, 0x0200, 0x8000, 0x2400, 0x4100, 0x0000, 0x0000}, {0x1000, 0x0300, 0x0400, 0xc000, 0x2100, 0x0000, 0x0000}},
    {0x305, {0x2000, 0x0200, 0x0800, 0x1400, 0x8100, 0x0000, 0x0000}, {0x4000, 0x0300, 0x0400, 0x9800, 0x0100, 0x0000, 0x0000}},
    {0x405, {0x2000, 0x0200, 0x0800, 0x9000, 0x0400, 0x0100, 0x0000}, {0x4000, 0x0300, 0x0400, 0x1000, 0x8800, 0x0100, 0x0000}},
    {0x505, {0x2000, 0x0200, 0x0800, 0x8000, 0x1000, 0x0400, 0x0100}, {0x4000, 0x0300, 0x0400, 0x1000, 0x8000, 0x0800, 0x0100}},
};

bool DepthLayout::init(Isa isa, uint32_t config, uint32_t width, uint32_t height) {
    *this = {};
    if (!width || !height || width > kMaxDimension || height > kMaxDimension || (config & 0x38)) return false;
    tiles = (width + 127) >> 7;
    bytes = depth_bytes(width, height);
    if (isa == Isa::kGfx11) {
        for (const auto& eq : kGfx11Z) {
            if (eq.config != (config & 0x707)) continue;
            for (unsigned i = 0; i < 3; ++i) xmask[i] = 4u << (2 * i), ymask[i] = 8u << (2 * i);
            for (unsigned i = 0; i < 7; ++i) xmask[i + 3] = eq.x[i], ymask[i + 3] = eq.y[i];
            return true;
        }
        *this = {};
        return false;
    }
    if (isa != Isa::kGfx103) {
        *this = {};
        return false;
    }

    // GFX10.3 RB+ 64K_Z_X, four bytes per pixel, sample and array index 0.
    // The low six pixel bits are Morton ordered. Bits 8..15 select pipes
    // and banks using XORs of the tile coordinates. Encode them as the
    // contribution that each X or Y bit makes to the high byte of the offset.
    const uint32_t p = config & 7, k = (config >> 8) & 7;
    if (k > p || p - k > 2 || p > 4 || k > 3) {
        *this = {};
        return false;
    }
    auto bit = [&](unsigned dst, int x, int y, int y2 = -1) {
        const uint16_t mask = 1u << dst;
        if (x >= 0) xmask[x] |= mask;
        if (y >= 0) ymask[y] |= mask;
        if (y2 >= 0) ymask[y2] |= mask;
    };
    bit(2, 0, -1); bit(3, -1, 0);
    bit(4, 1, -1); bit(5, -1, 1);
    bit(6, 2, -1); bit(7, -1, 2);
    bit(8 + p, 3, -1); bit(9 + p, -1, 3);
    if (k == 3) {
        bit(8, 7, 7, 4); bit(9, 4, 4); bit(10, 6, 5);
        bit(p == 3 ? 15 : 11, 5, 6);
        bit(p == 3 ? 13 : 14, 6, 7);
        bit(p == 3 ? 14 : 15, 7, 6);
    } else if (k == 2) {
        bit(8, 6, 6, 4); bit(9, 4, 4);
        bit(p == 2 ? 15 : 10, 5, 5);
        if (p == 4) bit(11, 5, 6);
        else bit(10 + p, 5, 8);
        bit(p == 2 ? 13 : 14, 6, 7);
        bit(p == 2 ? 14 : 15, 7, 6);
    } else {
        if (p == 0) bit(10, 4, 9);
        else bit(p == 1 ? 8 : 9, 4, 4);
        if (p <= 1) bit(11, 9, 4);
        else bit(8, 5, 5, 4);
        if (p == 3) bit(10, 5, 5);
        else bit(12, 5, 8);
        bit(13, 8, 5); bit(14, 6, 7); bit(15, 7, 6);
    }
    return true;
}

uint32_t DepthLayout::offset(uint32_t x, uint32_t y) const {
    uint32_t addr = ((y >> 7) * tiles + (x >> 7)) << 16;
    for (unsigned i = 0; i < 10; ++i) {
        if ((x >> i) & 1u) addr ^= xmask[i];
        if ((y >> i) & 1u) addr ^= ymask[i];
    }
    return addr;
}

} // namespace fb::rdna
