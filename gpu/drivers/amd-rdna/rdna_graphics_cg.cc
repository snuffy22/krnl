// RDNA hardware graphics shader generation for transformed vertices
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/amd-rdna/rdna_graphics_cg.h"
#include "drivers/amd-rdna/rdna_format.h"
#include "drivers/amd-rdna/rdna_isa.h"

namespace fb::rdna {
namespace {
using namespace isa;

constexpr uint32_t kMrt0 = 0, kPos0 = 12, kParam0 = 32;
constexpr uint32_t kVertexBytes = 32;

struct GraphicsEncoder : Encoder {
    // Raw MUBUF loads with byte offsets. Bypass the per-CU and per-array
    // caches since the CPU can have uploaded new data since the previous draw.
    void fetch4(uint32_t dst, uint32_t byte_offset) {
        word((gfx11() ? 0xe05c6000u : 0xe038d000u) | byte_offset); // BUFFER_LOAD_DWORDX4 OFFEN GLC DLC
        word((gfx11() ? 0x80400000u : 0x80000000u) | dst << 8); // v0, s[0:3], SOFFSET = 0
    }

    void vertex() {
        if (gfx11()) ngg_begin();
        v2_imm(Shl, 0, 5, 0);
        fetch4(1, 0);
        fetch4(5, 16);
        wait_vm();
        if (gfx11()) return ngg_end(1, 5, 9);
        export4(kPos0, 1);
        export4(kParam0, 5);
        end();
    }

    void pixel(bool flat, bool sample) {
        interp_begin(sample ? 12 : 0);
        for (uint32_t c = 0; c < (sample ? 2u : 4u); ++c) interpolate(2 + c, 0, c, flat, 0, 6 + c);
        if (sample) emit_sample_2d_lz(*this, 2, 2, 0, 8);
        interp_end();
        export4(kMrt0, 2);
        end();
    }
};
bool compile(Isa target, bool flat, bool sample, GraphicsShaders& out) {
    out = {};
    GraphicsEncoder vs{{target, out.vs}}, ps{{target, out.ps}};
    vs.vertex();
    ps.pixel(flat, sample);
    if (vs.ok && ps.ok) return true;
    out = {};
    return false;
}

uint32_t clamp_code(abi::PipeWrap wrap) {
    switch (wrap) {
    case abi::PipeWrap::kRepeat: return 0;
    case abi::PipeWrap::kMirroredRepeat: return 1;
    case abi::PipeWrap::kClampToEdge: return 2;
    case abi::PipeWrap::kMirrorClampToEdge: return 3;
    default: return UINT32_MAX;
    }
}
namespace S = gpu::shader;
constexpr uint32_t kPrimMask = kPixelUserSgprs, kLive = kPixelUserSgprs + 1, kScratch = 10;

struct PixelIo final : FragmentIo {
    const PixelKey& key;
    PixelShader& out;
    const S::Module* mod = nullptr;
    int8_t in_param[64]{};
    uint32_t bary_base = 0;
    const char* why = nullptr;
    PixelIo(const PixelKey& k, PixelShader& o) : key(k), out(o) {
        single_level = key.single_level;
        for (int8_t& p : in_param) p = -1;
    }

    static constexpr float kPos1[][2] = {{0.5f, 0.5f}};
    static constexpr float kPos2[][2] = {{0.75f, 0.75f}, {0.25f, 0.25f}};
    static constexpr float kPos4[][2] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
    static constexpr float kPos8[][2] = {{0.5625f, 0.3125f}, {0.4375f, 0.6875f}, {0.8125f, 0.5625f}, {0.3125f, 0.1875f},
                                         {0.1875f, 0.8125f}, {0.0625f, 0.4375f}, {0.6875f, 0.9375f}, {0.9375f, 0.0625f}};

    bool inputs(isa::Encoder& enc, const S::Module& ir, uint32_t first, uint32_t bary) override {
        mod = &ir;
        bary_base = bary;
        bool pull = false, ps = false, pc = false, ls = false, lc = false, lcen = false;
        bool pos = false, face = false, anc = false, cov = false;
        for (const auto& in : ir.inputs) {
            const bool np = in.interp == S::Interp::kNoPerspective;
            if (in.sem == S::Sem::kFragCoord) pos = true;
            else if (in.sem == S::Sem::kFrontFace) face = true;
            else if (in.sem == S::Sem::kSampleId || in.sem == S::Sem::kSamplePos) anc = true, out.per_sample = true;
            else if (in.sem == S::Sem::kSampleMask) cov = true;
            else if (in.interp != S::Interp::kFlat) {
                if (in.sample) (np ? ls : ps) = true, out.per_sample = true;
                else if (in.centroid) (np ? lcen : pc) = true;
                else if (np) lc = true;
            }
        }
        for (const auto& ins : ir.code) {
            if (ins.op != S::Op::kInterpC && ins.op != S::Op::kInterpS && ins.op != S::Op::kInterpO) continue;
            if (ins.src[0].file != S::File::kInput || ins.src[0].index >= ir.inputs.size()) continue;
            const auto& in = ir.inputs[ins.src[0].index];
            if (in.interp == S::Interp::kFlat) continue;
            const bool np = in.interp == S::Interp::kNoPerspective;
            if (ins.op == S::Op::kInterpC) (np ? lcen : pc) = true;
            else if (np) lc = true;
            else pull = true;
        }
        if (cov && out.per_sample && key.samples > 1) anc = true;
        // VGPR order: PERSP_SAMPLE(0), PERSP_CENTER(1), PERSP_CENTROID(2), PERSP_PULL_MODEL(3),
        // LINEAR_SAMPLE(4), LINEAR_CENTER(5), LINEAR_CENTROID(6),
        // POS_{X,Y,Z,W}(8..11), FRONT_FACE(12), ANCILLARY(13), SAMPLE_COVERAGE(14).
        out.input_ena = (ps ? 1u << 0 : 0) | (1u << 1) | (pc ? 1u << 2 : 0) | (pull ? 1u << 3 : 0) |
                        (ls ? 1u << 4 : 0) | (lc ? 1u << 5 : 0) | (lcen ? 1u << 6 : 0) |
                        (pos ? 0xfu << 8 : 0) | (face ? 1u << 12 : 0) |
                        (anc ? 1u << 13 : 0) | (cov ? 1u << 14 : 0);
        uint32_t vgpr = 0;
        const uint32_t r_ps = ps ? (vgpr += 2, vgpr - 2) : 0;
        const uint32_t r_pc = (vgpr += 2, vgpr - 2);
        const uint32_t r_pcen = pc ? (vgpr += 2, vgpr - 2) : 0;
        const uint32_t r_pull = pull ? (vgpr += 3, vgpr - 3) : 0;
        const uint32_t r_ls = ls ? (vgpr += 2, vgpr - 2) : 0;
        const uint32_t r_lc = lc ? (vgpr += 2, vgpr - 2) : 0;
        const uint32_t r_lcen = lcen ? (vgpr += 2, vgpr - 2) : 0;
        const uint32_t xyzw = pos ? (vgpr += 4, vgpr - 4) : 0;
        const uint32_t facing = face ? vgpr++ : 0;
        const uint32_t ancillary = anc ? vgpr++ : 0;
        const uint32_t coverage = cov ? vgpr++ : 0;
        const uint32_t scratch = vgpr > kScratch ? vgpr : kScratch;
        if (bary) {
            if (pull) {
                enc.copy(bary, r_pull);
                enc.copy(bary + 1, r_pull + 1);
                enc.copy(bary + 8, r_pull + 2);
            }
            if (pc) enc.copy(bary + 2, r_pcen), enc.copy(bary + 3, r_pcen + 1);
            if (lc) enc.copy(bary + 4, r_lc), enc.copy(bary + 5, r_lc + 1);
            if (lcen) enc.copy(bary + 6, r_lcen), enc.copy(bary + 7, r_lcen + 1);
        }
        enc.smov(enc.gfx11() ? 125 : 124, kPrimMask); // M0
        for (uint32_t n = 0; n < ir.inputs.size(); ++n) {
            const auto& in = ir.inputs[n];
            const uint32_t dst = first + 4 * n;
            switch (in.sem) {
            case S::Sem::kFragCoord:
                enc.copy(dst, xyzw);
                enc.v2(isa::Mul, dst + 1, 4, xyzw + 1);
                enc.v2(isa::Add, dst + 1, 5, dst + 1);
                enc.copy(dst + 2, xyzw + 2);
                enc.copy(dst + 3, xyzw + 3);
                continue;
            case S::Sem::kFrontFace:
                enc.cmp(isa::FLt, isa::kZero, facing);
                enc.v1(isa::Mov, dst, isa::kMinusOne);
                enc.v2(isa::Select, dst, isa::kZero, dst);
                for (uint32_t c = 1; c < 4; ++c) enc.imm(dst + c, 0);
                continue;
            case S::Sem::kSampleId:
                if (key.samples <= 1) enc.imm(dst, 0);
                else {
                    enc.v2_imm(isa::UShr, dst, 8, ancillary);
                    enc.v2_imm(isa::And, dst, 15, dst);
                }
                for (uint32_t c = 1; c < 4; ++c) enc.imm(dst + c, 0);
                continue;
            case S::Sem::kSamplePos: {
                const uint32_t ns = key.samples == 2 || key.samples == 4 || key.samples == 8 ? key.samples : 1u;
                const float (*p)[2] = ns == 2 ? kPos2 : ns == 4 ? kPos4 : ns == 8 ? kPos8 : kPos1;
                auto fbits = [](float v) { return __builtin_bit_cast(uint32_t, v); };
                enc.imm(dst, fbits(p[0][0]));
                enc.imm(dst + 1, fbits(key.flip_y ? 1.0f - p[0][1] : p[0][1]));
                if (ns > 1) {
                    enc.v2_imm(isa::UShr, scratch, 8, ancillary);
                    enc.v2_imm(isa::And, scratch, 15, scratch);
                    for (uint32_t s = 1; s < ns; ++s) {
                        enc.cmp_imm(isa::IEq, s, scratch);
                        enc.imm(dst + 2, fbits(p[s][0]));
                        enc.v2(isa::Select, dst, isa::v(dst), dst + 2);
                        enc.imm(dst + 2, fbits(key.flip_y ? 1.0f - p[s][1] : p[s][1]));
                        enc.v2(isa::Select, dst + 1, isa::v(dst + 1), dst + 2);
                    }
                }
                enc.imm(dst + 2, 0);
                enc.imm(dst + 3, 0);
                continue;
            }
            case S::Sem::kHelper:
                // kLive holds EXEC before whole-quad expansion.
                enc.smov(isa::kVcc, kLive);
                enc.imm(dst, 0);
                enc.v2(isa::Select, dst, isa::kMinusOne, dst);
                for (uint32_t c = 1; c < 4; ++c) enc.imm(dst + c, 0);
                continue;
            case S::Sem::kSampleMask:
                if (out.per_sample && key.samples > 1) {
                    enc.v2_imm(isa::UShr, scratch, 8, ancillary);
                    enc.v2_imm(isa::And, scratch, 15, scratch);
                    enc.imm(dst, 1);
                    enc.v2(isa::Shl, scratch, isa::v(scratch), dst);
                    enc.v2(isa::And, dst, isa::v(coverage), scratch);
                } else {
                    enc.copy(dst, coverage);
                }
                for (uint32_t c = 1; c < 4; ++c) enc.imm(dst + c, 0);
                continue;
            case S::Sem::kLayer:
                enc.v1(isa::Mov, dst, 8);
                enc.v2_imm(isa::And, dst, 0xffffu, dst);
                for (uint32_t c = 1; c < 4; ++c) enc.imm(dst + c, 0);
                continue;
            case S::Sem::kViewport:
                enc.v1(isa::Mov, dst, 8);
                enc.v2_imm(isa::UShr, dst, 16, dst);
                for (uint32_t c = 1; c < 4; ++c) enc.imm(dst + c, 0);
                continue;
            case S::Sem::kCullDist:
            case S::Sem::kPrimitiveId:
            case S::Sem::kPointCoord:
                if (enc.target != Isa::kGfx103) return (why = "pixel input semantic"), false;
                break;
            case S::Sem::kGeneric: case S::Sem::kColor: case S::Sem::kTexCoord: case S::Sem::kFog: break;
            default: return (why = "pixel input semantic"), false;
            }
            const uint32_t attr = static_cast<uint32_t>(out.params.size());
            const bool flat = in.interp == S::Interp::kFlat || in.sem == S::Sem::kPrimitiveId || (key.flat_colors && in.sem == S::Sem::kColor);
            if (attr >= kMaxParams || !out.params.push(static_cast<uint8_t>(n)) || !out.flat.push(flat))
                return (why = "pixel inputs"), false;
            if (n < 64) in_param[n] = static_cast<int8_t>(attr);
            const bool np = in.interp == S::Interp::kNoPerspective;
            const uint32_t ij = in.sample ? (np ? r_ls : r_ps)
                                : in.centroid ? (np ? r_lcen : r_pcen)
                                : (np ? r_lc : r_pc);
            for (uint32_t c = 0; c < 4; ++c) {
                if (in.mask >> c & 1u) enc.interpolate(dst + c, attr, c, flat, ij, scratch);
                else enc.imm(dst + c, 0);
            }
        }
        return enc.ok;
    }

    bool interp(isa::Encoder& enc, const S::Inst& i, uint32_t ops, uint32_t dst) override {
        const S::Src& s = i.src[0];
        if (!mod || !bary_base || s.file != S::File::kInput || s.index >= mod->inputs.size() || s.index >= 64 || s.rel != S::kNoRel)
            return false;
        const int8_t attr = in_param[s.index];
        const bool own = attr < 0 || out.flat[attr] || (i.op == S::Op::kInterpS && key.samples <= 1);
        if (own) {
            for (uint32_t c = 0; c < 4; ++c)
                if (i.dst.mask >> c & 1u) enc.copy(dst + c, ops + c);
            return enc.ok;
        }
        const bool np = mod->inputs[s.index].interp == S::Interp::kNoPerspective;
        uint32_t ij = bary_base + (np ? 6u : 2u); // centroid
        if (i.op != S::Op::kInterpC) {
            const uint32_t ox = ops + 12, oy = ops + 13, bi = ops + 14, gx = ops + 17, gy = ops + 18, tmp = ops + 19;
            if (i.op == S::Op::kInterpO) {
                enc.copy(ox, ops + 4);
                enc.v2(isa::Mul, oy, 4, ops + 5); // s4 = rows.scale
            } else {
                const uint32_t ns = key.samples == 2 || key.samples == 4 || key.samples == 8 ? key.samples : 1u;
                const float (*p)[2] = ns == 2 ? kPos2 : ns == 4 ? kPos4 : ns == 8 ? kPos8 : kPos1;
                auto fbits = [](float v) { return __builtin_bit_cast(uint32_t, v); };
                enc.v2_imm(isa::And, tmp, ns - 1u, ops + 4);
                enc.imm(ox, fbits(p[0][0] - 0.5f));
                enc.imm(oy, fbits(p[0][1] - 0.5f));
                for (uint32_t k = 1; k < ns; ++k) {
                    enc.cmp_imm(isa::IEq, k, tmp);
                    enc.imm(gx, fbits(p[k][0] - 0.5f));
                    enc.v2(isa::Select, ox, isa::v(ox), gx);
                    enc.imm(gx, fbits(p[k][1] - 0.5f));
                    enc.v2(isa::Select, oy, isa::v(oy), gx);
                }
            }
            // Offset the affine pull-model coordinates before the perspective
            // divide. Differencing I and J after division loses precision when W varies.
            for (uint32_t k = 0; k < (np ? 2u : 3u); ++k) {
                const uint32_t c = bary_base + (k == 2 ? 8u : (np ? 4u : 0u) + k);
                enc.quad_diff(gx, c, tmp, false);
                enc.quad_diff(gy, c, tmp, true);
                enc.v2(isa::Mul, tmp, isa::v(gx), ox);
                enc.v2(isa::Add, bi + k, isa::v(c), tmp);
                enc.v2(isa::Mul, tmp, isa::v(gy), oy);
                enc.v2(isa::Add, bi + k, isa::v(bi + k), tmp);
            }
            if (!np) {
                enc.v1(isa::Rcp, tmp, isa::v(bi + 2));
                enc.v2(isa::Mul, bi, isa::v(tmp), bi);
                enc.v2(isa::Mul, bi + 1, isa::v(tmp), bi + 1);
            }
            ij = bi;
        }
        for (uint32_t c = 0; c < 4; ++c) {
            if (!(i.dst.mask >> c & 1u)) continue;
            const uint32_t ch = S::swz_comp(s.swizzle, c);
            enc.interpolate(dst + c, static_cast<uint32_t>(attr), ch, false, ij, ops + 18);
            if (s.abs) enc.v2_imm(isa::And, dst + c, 0x7fffffffu, dst + c);
            if (s.neg) enc.v2_imm(isa::Xor, dst + c, 0x80000000u, dst + c);
        }
        return enc.ok;
    }

    bool texture(isa::Encoder& enc, const S::Inst& i, uint32_t ops, uint32_t dst) override {
        return emit_image_op(enc, i, ops, dst, 0u, true, why, direct_2d(enc.target, i));
    }

    void export4(isa::Encoder& enc, uint32_t target, uint32_t first, uint32_t en, bool done) {
        const uint32_t flags = done ? (enc.gfx11() ? 0x800u : 0x1800u) : 0;
        enc.word(0xf8000000u | en | target << 4 | flags);
        enc.word(en ? first | (first + 1) << 8 | (first + 2) << 16 | (first + 3) << 24 : 0);
    }

    // MRTZ first, colour targets in order, DONE and the valid mask on the last.
    bool exports(isa::Encoder& enc, const S::Module& ir, uint32_t first) override {
        uint32_t color[8], depth = S::kNoRel, smask = S::kNoRel;
        uint32_t second = S::kNoRel;
        for (auto& c : color) c = S::kNoRel;
        for (uint32_t o = 0; o < ir.outputs.size(); ++o) {
            const auto& io = ir.outputs[o];
            if (io.sem == S::Sem::kDepth) depth = first + 4 * o;
            else if (io.sem == S::Sem::kSampleMask) smask = first + 4 * o;
            else if (io.sem == S::Sem::kColor1 && enc.target == Isa::kGfx103) second = first + 4 * o;
            else if (io.sem == S::Sem::kColor && io.index < 8) color[io.index] = first + 4 * o;
            else return (why = "pixel output semantic"), false;
        }
        if (key.stencil_copy) {
            if (enc.target != Isa::kGfx103 || color[0] == S::kNoRel) return false;
            out.z_format = 2; // SPI_SHADER_32_GR
            out.db_control = (1u << 1) | (1u << 9) | (1u << 10); // STENCIL_TEST_VAL_EXPORT_ENABLE, late Z
            enc.word(0xf8001882u); // EXP MRTZ.y, DONE, VM
            enc.word(color[0] << 8);
            return enc.ok;
        }
        if (key.dual_source) {
            if (color[0] == S::kNoRel || second == S::kNoRel || color[1] != S::kNoRel)
                return (why = "dual-source exports"), false;
            color[1] = second;
        } else if (ir.color0_all && color[0] != S::kNoRel)
            for (uint32_t t = 1; t < key.targets && t < 8; ++t) color[t] = color[0];
        uint32_t last = 9;
        for (uint32_t t = 0; t < 8; ++t)
            if (color[t] != S::kNoRel) last = t;
        if (depth != S::kNoRel || smask != S::kNoRel) {
            const bool hd = depth != S::kNoRel, hm = smask != S::kNoRel;
            out.z_format = hm ? 9u : 1u; // SPI_SHADER_32_ABGR when mask exported, else 32_R
            if (hd) out.db_control |= 1u; // Z_EXPORT_ENABLE
            if (hm) out.db_control |= 1u << 8; // MASK_EXPORT_ENABLE
            const uint32_t en = (hd ? 1u : 0u) | (hm ? 4u : 0u);
            const uint32_t flags = last == 9 ? (enc.gfx11() ? 0x800u : 0x1800u) : 0;
            enc.word(0xf8000000u | en | (8u << 4) | flags);
            enc.word((hd ? depth : 0u) | (hm ? smask << 16 : 0u));
        }
        for (uint32_t t = 0; t < 8; ++t) {
            if (color[t] == S::kNoRel) continue;
            if (key.alpha_to_one) enc.imm(color[t] + 3, 0x3f800000u);
            out.mrt_mask |= static_cast<uint8_t>(1u << t);
            if (key.fp16_targets & (1u << t)) {
                out.col_format |= 4u << (4 * t); // SPI_SHADER_FP16_ABGR
                const uint32_t first = color[t];
                enc.v2(isa::PackF16, first, isa::v(first), first + 1);
                enc.v2(isa::PackF16, first + 1, isa::v(first + 2), first + 3);
                enc.word(0xf800040fu | t << 4 | (t == last ? 0x1800u : 0)); // EXP with COMPR
                enc.word(first | (first + 1) << 8);
            } else {
                out.col_format |= 9u << (4 * t); // SPI_SHADER_32_ABGR
                export4(enc, t, color[t], 15, t == last);
            }
        }
        // Without outputs, end with an empty export: NULL on GFX10, MRT0 on GFX11.
        if (last == 9 && depth == S::kNoRel && smask == S::kNoRel) export4(enc, enc.gfx11() ? 0 : 9, 0, 0, true);
        return enc.ok;
    }
};
} // namespace

bool compile_pixel(Isa target, const S::Module& ir, const PixelKey& key, PixelShader& out) {
    out = {};
    PixelIo io{key, out};
    if (!compile_fragment(target, ir, io, kLive, out.fs)) {
        const char* why = io.why ? io.why : out.fs.why;
        out = {};
        out.fs.why = why ? why : "pixel shader";
        return false;
    }
    if (out.fs.kills) out.db_control |= 1u << 6; // KILL_ENABLE
    bool writes_mem = false;
    for (const auto& ins : ir.code)
        writes_mem |= ins.op == S::Op::kStG || ins.op == S::Op::kAtomG;
    if (ir.early_depth) {
        out.db_control |= (1u << 4) | (1u << 12) | (writes_mem ? (1u << 10) : 0u); // EARLY_Z_THEN_LATE_Z, DEPTH_BEFORE_SHADER, EXEC_ON_NOOP
    } else if (writes_mem) {
        out.db_control |= 1u << 9; // LATE_Z (0), EXEC_ON_HIER_FAIL
    }
    return true;
}

bool compile_graphics(Isa target, bool flat, GraphicsShaders& out) {
    return compile(target, flat, false, out);
}

bool compile_sample_graphics(Isa target, GraphicsShaders& out) {
    return compile(target, false, true, out);
}

bool vertex_descriptor(Isa target, uint64_t mc, uint32_t vertex_count, uint32_t out[4]) {
    if (!vertex_count || vertex_count > UINT32_MAX / kVertexBytes || (mc & 3u) ||
        mc > (1ull << 48) - vertex_count * kVertexBytes) return false;
    out[0] = static_cast<uint32_t>(mc);
    out[1] = static_cast<uint32_t>(mc >> 32);
    out[2] = vertex_count * kVertexBytes;
    out[3] = raw_buffer_control(target);
    return true;
}

uint32_t sample_pitch(uint32_t width) {
    // GFX10 SW_LINEAR, one mip level. The natural pitch is 256 B aligned.
    return width && width <= 16384 ? (width * 4u + 255u) & ~255u : 0;
}

bool sample_supported(Isa target, const gpu::pipe::TexBinding& binding) {
    const auto& t = binding.tex;
    const auto& s = binding.samp;
    if (target > Isa::kGfx11 || t.target != abi::PipeTexTarget::k2D ||
        (t.fmt != abi::PipeFmt::kR8G8B8A8Unorm && t.fmt != abi::PipeFmt::kB8G8R8A8Unorm) ||
        t.samples != 1 || t.depth != 1 || t.layers > 1 || t.first_layer || t.base_level || !t.levels ||
        (t.levels > 1 && t.max_level && s.mip != abi::PipeMipFilter::kNone) ||
        t.driver_layout || t.driver_zs || t.tiling || t.stencil || !sample_pitch(t.width) ||
        !t.height || t.height > 16384) return false;
    // LZ does not use derivatives. It is sufficient exactly when both filters
    // agree and only the base level can be sampled.
    if (s.compare != abi::kPipeNone || s.unnormalized || s.max_aniso > 1 || s.min != s.mag ||
        s.mag > abi::PipeFilter::kLinear || clamp_code(s.wrap[0]) > 3 || clamp_code(s.wrap[1]) > 3) return false;
    for (auto c : t.swizzle)
        if (c > abi::kPipeSwz1) return false;
    const uint64_t row = uint64_t{t.width} * 4;
    const uint64_t pitch = t.pitch ? t.pitch : row;
    return pitch >= row && pitch * (t.height - 1) + row <= t.mem.size;
}

bool sample_descriptor(Isa target, uint64_t mc, const gpu::pipe::TexBinding& binding, uint32_t out[12]) {
    const auto& t = binding.tex;
    const auto& s = binding.samp;
    if (!sample_supported(target, binding) || (mc & 255u) ||
        mc > (1ull << 48) - uint64_t{sample_pitch(t.width)} * t.height) return false;
    // RDNA 2 ISA tables 45 and 46. Compose the view swizzle with the
    // physical byte ordering before selecting channels in the texture unit.
    const bool bgra = t.fmt == abi::PipeFmt::kB8G8R8A8Unorm;
    uint32_t select = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t c = t.swizzle[i];
        if (bgra && (c == abi::kPipeSwzR || c == abi::kPipeSwzB)) c ^= 2;
        select |= (c < 4 ? c + 4 : c - 4) << (i * 3);
    }
    const uint32_t w = t.width - 1, h = t.height - 1;
    out[0] = static_cast<uint32_t>(mc >> 8);
    out[1] = static_cast<uint32_t>(mc >> 40) | (img_format(target, *format_info(t.fmt)) << 20) | (w << 30);
    out[2] = (w >> 2) | (h << 14) | (target == Isa::kGfx11 ? 0 : 1u << 31); // RESOURCE_LEVEL until GFX11
    out[3] = select | (9u << 28); // SW_LINEAR, SQ_RSRC_IMG_2D
    out[4] = 0; // use the natural aligned pitch on both GFX10.1 and GFX10.3
    out[5] = 4u << 20; // PERF_MOD
    out[6] = out[7] = 0; // no metadata
    const bool point = s.mag == abi::PipeFilter::kNearest;
    out[8] = clamp_code(s.wrap[0]) | clamp_code(s.wrap[1]) << 3 | (point ? 1u << 27 : 0); // TRUNC_COORD
    out[9] = 0; // LOD clamped to zero
    out[10] = point ? 0 : (1u << 20) | (1u << 22); // bilinear min and mag
    out[11] = 0;
    return true;
}

void emit_sample_2d_lz(isa::Encoder& enc, uint32_t dst, uint32_t coords, uint32_t image, uint32_t sampler) {
    if (dst > 252 || coords > 254 || image > 96 || sampler > 100 || ((image | sampler) & 3u)) {
        enc.ok = false;
        return;
    }
    // IMAGE_SAMPLE_LZ, DMASK=RGBA, DIM=2D, device scope (GLC, plus DLC on
    // GFX10). The lookup uses explicit LOD zero, so a PS needs no helper
    // lanes for derivatives.
    if (enc.gfx11()) {
        enc.word(0xf07c4f04u);
        enc.word(coords | dst << 8 | (image >> 2) << 16 | (sampler >> 2) << 26);
    } else {
        enc.word(0xf09c2f88u);
        enc.word(coords | dst << 8 | (image >> 2) << 16 | (sampler >> 2) << 21);
    }
    enc.wait_vm();
}

} // namespace fb::rdna
