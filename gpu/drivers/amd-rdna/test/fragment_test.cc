// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Pixel shader lowering: interpolation, arithmetic, flow control, discard, derivatives, textures and exports.
#include "host_alloc.h"
#include "drivers/amd-rdna/rdna_graphics_cg.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace fb::rdna;
using namespace gpu::shader;

namespace {

void print(const char* name, Isa target, const PixelShader& ps) {
    std::printf("# %s %s\n", name, target == Isa::kGfx11 ? "gfx1100" : target == Isa::kGfx101 ? "gfx1010" : "gfx1030");
    for (uint32_t w : ps.fs.code)
        std::printf("0x%02x 0x%02x 0x%02x 0x%02x\n", w & 255, w >> 8 & 255, w >> 16 & 255, w >> 24);
}

// Two varyings, FragCoord, constants, a loop with break, discard and two outputs.
Module general() {
    Module fs;
    fs.stage = Stage::kFragment;
    const auto color = isrc(fs.input(Sem::kColor));
    const auto uv = isrc(fs.input(Sem::kGeneric, 1, Interp::kNoPerspective, 3));
    const auto flat = isrc(fs.input(Sem::kGeneric, 2, Interp::kFlat, 1));
    const auto pos = isrc(fs.input(Sem::kFragCoord));
    const auto face = isrc(fs.input(Sem::kFrontFace, 0, Interp::kSmooth, 1));
    const auto out0 = odst(fs.output(Sem::kColor, 0));
    const auto out1 = odst(fs.output(Sem::kColor, 2));
    fs.cbuf(0, 2);
    const auto r = fs.temp(), i = fs.temp();
    fs.emit(Op::kMad, rdst(r), color, csrc(0, 0), uv);
    fs.emit(Op::kMov, rdst(i, 1), msrc(fs.imm_u(0, 0, 0, 0)));
    fs.emit(Op::kLoop);
    fs.emit(Op::kIGe, rdst(i, 2), swizzled(rsrc(i), swz_rep(0)), swizzled(flat, swz_rep(0)));
    fs.emit(Op::kIf, {}, swizzled(rsrc(i), swz_rep(1)));
    fs.emit(Op::kBreak);
    fs.emit(Op::kEndIf);
    fs.emit(Op::kMul, rdst(r), rsrc(r), csrc(0, 1));
    fs.emit(Op::kIAdd, rdst(i, 1), rsrc(i), msrc(fs.imm_u(1, 0, 0, 0)));
    fs.emit(Op::kEndLoop);
    fs.emit(Op::kSlt, rdst(i, 4), swizzled(pos, swz_rep(0)), msrc(fs.imm_f(0, 0, 8, 0)));
    fs.emit(Op::kKill, {}, swizzled(rsrc(i), swz_rep(2)));
    fs.emit(Op::kSel, rdst(r, 8), swizzled(face, swz_rep(0)), rsrc(r), msrc(fs.imm_f(0, 0, 0, 0.5f)));
    fs.emit(Op::kMov, out0, rsrc(r));
    fs.emit(Op::kMov, out1, pos);
    return fs;
}

// Derivatives and every texture op of the supported targets, with texel offsets.
Module textured() {
    Module fs;
    fs.stage = Stage::kFragment;
    const auto uv = isrc(fs.input(Sem::kTexCoord));
    const auto out = odst(fs.output(Sem::kColor));
    const auto depth = odst(fs.output(Sem::kDepth, 0, 1));
    fs.sampler(0, TexTarget::k2D);
    fs.sampler(1, TexTarget::k2DArray);
    fs.sampler(2, TexTarget::k3D, TexRet::kUint);
    const auto a = fs.temp(), b = fs.temp(), lod = fs.temp();
    fs.emit(Op::kTex, rdst(a), uv).unit = 0;
    auto& off = fs.emit(Op::kTxb, rdst(b), uv, swizzled(uv, swz_rep(3)));
    off.unit = 0, off.offset[0] = -2, off.offset[1] = 7;
    fs.emit(Op::kAdd, rdst(a), rsrc(a), rsrc(b));
    auto& level = fs.emit(Op::kTxl, rdst(b), uv, swizzled(uv, swz_rep(2)));
    level.unit = 1, level.target = TexTarget::k2DArray;
    fs.emit(Op::kDdx, rdst(lod, 1), uv);
    fs.emit(Op::kDdy, rdst(lod, 2), swizzled(uv, swz_rep(1)));
    auto& grad = fs.emit(Op::kTxd, rdst(b), uv, swizzled(rsrc(lod), swz_rep(0)), swizzled(rsrc(lod), swz_rep(1)));
    grad.unit = 0;
    fs.emit(Op::kMad, rdst(a), rsrc(b), rsrc(lod), rsrc(a));
    fs.emit(Op::kF2I, rdst(lod), uv);
    auto& fetch = fs.emit(Op::kTxf, rdst(b), rsrc(lod), msrc(fs.imm_u(0, 0, 0, 0)));
    fetch.unit = 2, fetch.target = TexTarget::k3D, fetch.offset[2] = 1;
    auto& size = fs.emit(Op::kTxs, rdst(lod), msrc(fs.imm_u(0, 0, 0, 0)));
    size.unit = 2, size.target = TexTarget::k3D;
    fs.emit(Op::kIAdd, rdst(b), rsrc(b), rsrc(lod));
    fs.emit(Op::kU2F, rdst(b), rsrc(b));
    fs.emit(Op::kAdd, out, rsrc(a), rsrc(b));
    fs.emit(Op::kTxp, rdst(b, 1), uv).unit = 0;
    fs.emit(Op::kMov, depth, rsrc(b));
    return fs;
}

// No outputs: an empty export ends the shader.
Module empty() {
    Module fs;
    fs.stage = Stage::kFragment;
    fs.emit(Op::kKill);
    return fs;
}
} // namespace

int main() {
    {
        Module fs;
        fs.stage = Stage::kFragment;
        const auto zero = msrc(fs.imm_u(0, 0, 0, 0));
        fs.sampler(1, TexTarget::kBuffer);
        const auto src = fs.temp(), a = fs.temp();
        auto& fetch = fs.emit(Op::kTxf, rdst(src), msrc(fs.imm_u(65000, 0, 0, 0)), zero);
        fetch.unit = 1, fetch.target = TexTarget::kBuffer;
        fs.emit(Op::kF2D, rdst(a, 3), rsrc(src));
        fs.emit(Op::kDMul, rdst(a, 3), rsrc(a), rsrc(a, swz(1, 0, 0, 0)));
        fs.emit(Op::kDAdd, rdst(a, 3), rsrc(a), rsrc(a));
        fs.emit(Op::kDFma, rdst(a, 3), rsrc(a), rsrc(a), rsrc(a));
        fs.emit(Op::kDLt, rdst(src, 3), rsrc(a), zero);
        fs.emit(Op::kD2F, rdst(src, 3), rsrc(a));
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), rsrc(src));
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor1)), zero);
        PixelShader ps;
        assert(compile_pixel(Isa::kGfx103, fs, {}, ps) && ps.mrt_mask == 1);
        PixelKey key;
        key.dual_source = true, key.fp16_targets = 3;
        assert(compile_pixel(Isa::kGfx103, fs, key, ps) && ps.mrt_mask == 3 && ps.col_format == 0x44);
        print("dual", Isa::kGfx103, ps);
        assert(!compile_pixel(Isa::kGfx11, fs, key, ps));
    }
    for (auto interp : {Interp::kSmooth, Interp::kNoPerspective}) {
        Module fs;
        fs.stage = Stage::kFragment;
        const auto a = isrc(fs.input(Sem::kGeneric, 0, interp));
        const auto out = odst(fs.output(Sem::kColor));
        fs.emit(Op::kInterpS, out, a, msrc(fs.imm_u(1, 0, 0, 0)));
        PixelKey key;
        key.samples = 4;
        PixelShader ps;
        assert(compile_pixel(Isa::kGfx103, fs, key, ps));
        assert(bool(ps.input_ena & (1u << 3)) == (interp == Interp::kSmooth));
        assert(bool(ps.input_ena & (1u << 5)) == (interp == Interp::kNoPerspective));
        print(interp == Interp::kSmooth ? "perspective" : "linear", Isa::kGfx103, ps);
    }
    Module simple;
    simple.stage = Stage::kFragment;
    const auto uv = isrc(simple.input(Sem::kTexCoord));
    const auto color = odst(simple.output(Sem::kColor));
    simple.sampler(0, TexTarget::k2D);
    simple.emit(Op::kTex, color, uv).unit = 0;
    PixelShader standard, fast;
    PixelKey single;
    single.single_level = true;
    assert(single != PixelKey{});
    assert(compile_pixel(Isa::kGfx103, simple, {}, standard));
    assert(compile_pixel(Isa::kGfx103, simple, single, fast));
    assert(fast.fs.derivatives && fast.fs.num_vgprs == 32 && standard.fs.num_vgprs == 64);
    assert(standard.fs.needs_mip_table && !fast.fs.needs_mip_table);
    assert(fast.fs.code.size() < standard.fs.code.size());
    print("single", Isa::kGfx103, fast);
    simple.code[0].offset[0] = 1;
    assert(compile_pixel(Isa::kGfx103, simple, single, fast) && fast.fs.num_vgprs == 64);

    assert(fast.fs.needs_mip_table);
    const Module g = general(), t = textured(), e = empty();
    for (Isa target : {Isa::kGfx103, Isa::kGfx11}) {
        PixelShader ps;
        PixelKey key;
        key.flat_colors = true;
        assert(compile_pixel(target, g, key, ps));
        assert(ps.input_ena == (2u | 1u << 5 | 0xfu << 8 | 1u << 12));
        assert(ps.params.size() == 3 && ps.params[0] == 0 && ps.params[1] == 1 && ps.params[2] == 2);
        assert(ps.flat[0] && !ps.flat[1] && ps.flat[2]);
        assert(ps.col_format == 0x909 && ps.mrt_mask == 5 && !ps.z_format && ps.db_control == 1u << 6);
        assert(ps.fs.kills && !ps.fs.derivatives);
        print("general", target, ps);
        assert(compile_pixel(target, t, {}, ps));
        assert(ps.fs.derivatives && ps.z_format == 1 && ps.db_control == 1 && ps.col_format == 9);
        print("textured", target, ps);
        assert(compile_pixel(target, e, {}, ps));
        assert(!ps.col_format && !ps.mrt_mask && ps.db_control == 1u << 6);
        print("empty", target, ps);
    }
    // GFX10.3 carries a geometry shader primitive ID as a flat parameter.
    Module bad = general();
    bad.input(Sem::kPrimitiveId, 0, Interp::kFlat, 1);
    PixelShader ps;
    assert(compile_pixel(Isa::kGfx103, bad, {}, ps) && ps.params.size() == 4 && ps.flat[3]);
    // Unsupported inputs, targets and stages are refused without output.
    assert(!compile_pixel(Isa::kGfx11, bad, {}, ps) && ps.fs.code.empty() && ps.params.empty());
    bad.input(Sem::kHelper);
    assert(compile_pixel(Isa::kGfx103, bad, {}, ps) && ps.params.size() == 4);
    bad = textured();
    bad.code[0].target = TexTarget::kCube;
    assert(!compile_pixel(Isa::kGfx103, bad, {}, ps) && ps.fs.code.empty());
    bad = general();
    bad.stage = Stage::kVertex;
    assert(!compile_pixel(Isa::kGfx103, bad, {}, ps));
    // color0_all writes colour 0 to every bound target.
    Module all = textured();
    all.color0_all = true;
    PixelKey four;
    four.targets = 4;
    assert(compile_pixel(Isa::kGfx103, all, four, ps) && ps.mrt_mask == 15 && ps.col_format == 0x9999);
}
