// Host unit tests for Mali-400 PP VLIW compiler, render state/texture descriptors, and GP+PP job submission
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "fake-kernel.h"
#include "core/shader/ir.h"
#include "core/shader/jit.h"
#include "core/util/sw_pipe.h"
#include "core/util/sw_pipe_rast_jit.h"
#include "drivers/mali-400/driver.cc"
#include "drivers/mali-400/mali_render.cc"
#include "drivers/mali-400/pp_shader.cc"

// Minimal pass-through shader JIT stub for host tests without librivr
namespace gpu::shader::jit {
struct Compiled {
    uint32_t n_inputs = 0;
    struct Copy { uint32_t dst, src; } copies[16]{};
    uint32_t ncopies = 0;
};
Compiled* compile(const Module& m, const uint32_t*, const uint16_t*, const uint32_t*, uint32_t, uint32_t) {
    auto* c = new Compiled{};
    c->n_inputs = static_cast<uint32_t>(m.inputs.size());
    for (const auto& inst : m.code) {
        if (inst.op == Op::kMov && inst.dst.file == File::kOutput && inst.src[0].file == File::kInput && c->ncopies < 16u) {
            c->copies[c->ncopies++] = {inst.dst.index, inst.src[0].index};
        }
    }
    return c;
}
void destroy(Compiled* c) { delete c; }
uint32_t state_regs(const Module&) { return 0; }
void run(const Compiled* c, RunCtx* ctx) {
    if (!c || !ctx) return;
    const uint32_t out_base = ctx->in_base + c->n_inputs;
    for (uint32_t g = 0; g < ctx->ng; ++g) {
        for (uint32_t i = 0; i < c->ncopies; ++i) {
            ctx->regs[(out_base + c->copies[i].dst) * interp::kGroups + g] =
                ctx->regs[(ctx->in_base + c->copies[i].src) * interp::kGroups + g];
        }
    }
}
} // namespace gpu::shader::jit

namespace gpu::sw {
// Only the opaque primary colors used by the clear test.
bool sw_pack_clear(abi::PipeFmt fmt, const pipe::Clear& op, uint8_t out[16]) {
    if (fmt != abi::PipeFmt::kR8G8B8A8Unorm && fmt != abi::PipeFmt::kB8G8R8A8Unorm) return false;
    const bool bgra = fmt == abi::PipeFmt::kB8G8R8A8Unorm;
    for (unsigned i = 0; i < 4; ++i) {
        const float v = op.color[bgra && !(i & 1u) ? 2 - i : i];
        if (v != 0 && v != 1) return false;
        out[i] = v == 1 ? 255 : 0;
    }
    return true;
}
bool sw_pipe_clear(uint8_t*, uint64_t, const pipe::State&, const pipe::Clear&) { return false; }
} // namespace gpu::sw

namespace gpu::sw::detail::jit_rop {
RtFn lookup_rt(PipeFmt, const pipe::Blend&, bool) { return nullptr; }
RtGroupFn lookup_rt_group(PipeFmt, const pipe::Blend&, bool) { return nullptr; }
DsFn lookup_ds(PipeFmt, PipeCompare, bool) { return nullptr; }
InterpFn lookup_interp(uint32_t, uint32_t, bool) { return nullptr; }
Tex2dFn lookup_tex2d(PipeFmt, bool, abi::PipeWrap, abi::PipeWrap, bool) { return nullptr; }
VFetchFn lookup_vfetch(PipeFmt) { return nullptr; }
} // namespace gpu::sw::detail::jit_rop

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using namespace fb::pp;

void test_fp16() {
    CHECK(f32_to_f16(0.0f) == 0x0000u);
    CHECK(f32_to_f16(-0.0f) == 0x8000u);
    CHECK(f32_to_f16(1.0f) == 0x3C00u);
    CHECK(f32_to_f16(-1.0f) == 0xBC00u);
    CHECK(f32_to_f16(0.5f) == 0x3800u);
    CHECK(f32_to_f16(2.0f) == 0x4000u);
    CHECK(f32_to_f16(65504.0f) == 0x7BFFu);
    CHECK(f32_to_f16(1e10f) == 0x7C00u); // +Inf
}

void test_pp_vliw_bit_exact() {
    // 1. Reproduce the identity varying shader in mali-400/driver.cc word-for-word:
    //    { 0x000000a3, 0xf0003c60, 0x00000000 }
    {
        Instruction ins{};
        ins.stop = true;
        ins.varying.active = true;
        ins.varying.alignment = 3u;
        ins.varying.offset_vector = 15u;
        ins.varying.index = 0u;
        ins.varying.dest = kRegFragColor;
        ins.varying.mask = 0xFu;

        uint32_t words[8]{};
        const uint32_t n = encode_instruction(ins, words, 8u);
        CHECK(n == 3u);
        CHECK(abi::le32_to_cpu(words[0]) == 0x000000a3u);
        CHECK(abi::le32_to_cpu(words[1]) == 0xf0003c60u);
        CHECK(abi::le32_to_cpu(words[2]) == 0x00000000u);
    }

    // 2. Reproduce Mesa Lima's kReloadProgram (clear_program.h) word-for-word:
    //    { 0x000005e6, 0xf1003c20, 0x00000000, 0x39001000, 0x00000e4e, 0x000007cf }
    {
        Instruction ins{};
        ins.stop = true;
        ins.sync = true;
        ins.varying.active = true;
        ins.varying.alignment = 1u; // vec2
        ins.varying.offset_vector = 15u;
        ins.varying.index = 0u;
        ins.varying.dest = 1u;
        ins.varying.mask = 0xFu;
        ins.sampler.active = true;
        ins.sampler.index = 0u;
        ins.sampler.type = 0x00u;
        ins.vec4_mul.active = true;
        ins.vec4_mul.op = MulOp::kMov;
        ins.vec4_mul.arg0_src = kRegTexture;
        ins.vec4_mul.arg0_swz = kSwzXyzw;
        ins.vec4_mul.dest = kRegFragColor;
        ins.vec4_mul.mask = 0xFu;

        uint32_t words[8]{};
        const uint32_t n = encode_instruction(ins, words, 8u);
        CHECK(n == 6u);
        for (uint32_t i = 0; i < 6u; ++i) {
            CHECK(abi::le32_to_cpu(words[i]) == fb::kReloadProgram[i]);
        }
    }

    // 3. Multi-instruction Program chaining: verify next_count, prefetch, and stop bit
    {
        Program p;
        Instruction i0{};
        i0.varying.active = true;
        i0.varying.dest = 1u;
        CHECK(p.emit(i0));
        CHECK(p.first_instr_words == 3u);

        Instruction i1{};
        i1.const0.active = true;
        i1.const0.fp16[0] = f32_to_f16(0.5f);
        i1.vec4_mul.active = true;
        i1.vec4_mul.op = MulOp::kMul;
        i1.vec4_mul.arg0_src = 1u;
        i1.vec4_mul.arg0_swz = kSwzXyzw;
        i1.vec4_mul.arg1_src = kRegConst0;
        i1.vec4_mul.arg1_swz = kSwzXyzw;
        i1.vec4_mul.dest = kRegFragColor;
        i1.vec4_mul.mask = 0xFu;
        CHECK(p.emit(i1));
        p.mark_stop();

        const uint32_t c0 = abi::le32_to_cpu(p.words[0]);
        const uint32_t c1 = abi::le32_to_cpu(p.words[3]);
        CHECK((c0 & 0x1Fu) == 3u);
        CHECK(((c0 >> 5) & 1u) == 0u);  // not stop
        CHECK(((c0 >> 19) & 0x3Fu) == (c1 & 0x1Fu)); // next_count matches i1's size
        CHECK(((c0 >> 25) & 1u) == 1u); // prefetch enabled
        CHECK(((c1 >> 5) & 1u) == 1u);  // stop set on last instruction
    }
}

#include "pp_texture_test.h"

// Read one packed PP operand without reusing the encoder.
uint32_t pp_bits(const Program& p, unsigned pc, unsigned start, unsigned count) {
    uint32_t bits = 0;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned b = start + i;
        bits |= ((abi::le32_to_cpu(p.words[pc + 1 + b / 32]) >> (b % 32)) & 1u) << i;
    }
    return bits;
}

void test_long_fragment() {
    using namespace gpu::shader;
    // Long straight-line programs can exceed 512 words. An oversized
    // variant still declines without writing beyond the upload slot.
    Module fs;
    fs.stage = Stage::kFragment;
    const auto t = fs.temp();
    fs.emit(Op::kMov, rdst(t), isrc(fs.input(Sem::kGeneric, 0)));
    fs.cbuf(0, 1);
    for (unsigned i = 0; i < 144; ++i)
        fs.emit(Op::kMul, rdst(t), rsrc(t), csrc(0, 0));
    fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), rsrc(t));
    CompiledFragment cf;
    CHECK(compile_fragment(fs, cf, true) && cf.program.word_count > 512);
    fs.code.resize(fs.code.size() - 1);
    for (unsigned i = 0; i < 28; ++i)
        fs.emit(Op::kPow, rdst(t), rsrc(t), csrc(0, 0));
    fs.emit(Op::kMov, odst(0), rsrc(t));
    CHECK(!compile_fragment(fs, cf, true));
    CHECK(cf.program.word_count <= Program::kMaxWords);
}

void test_sample_scale() {
    using namespace gpu::shader;
    for (unsigned mask : {7u, 15u}) {
        Module fs;
        fs.stage = Stage::kFragment;
        fs.cbuf(0, 1);
        const auto t = fs.temp(), u = mask == 7 ? t : fs.temp();
        fs.emit(Op::kTex, rdst(t), isrc(fs.input(Sem::kGeneric, 0)));
        fs.emit(Op::kMul, rdst(u, mask), rsrc(t), csrc(0, 0));
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), rsrc(u));
        CompiledFragment cf;
        CHECK(compile_fragment(fs, cf) && cf.program.instr_count == 2);
        const auto ctrl = abi::le32_to_cpu(cf.program.words[0]);
        CHECK(ctrl & (1u << (7 + kFieldSampler)));
        CHECK(ctrl & (1u << (7 + kFieldUniform)));
        CHECK(bool(ctrl & (1u << (7 + kFieldFloatMul))) == (mask == 7));
        fs.code[0].dst.sat = true;
        CHECK(compile_fragment(fs, cf) && cf.program.instr_count == 3);
        fs.code[0].dst.sat = false;
        if (t != u) {
            fs.code.back().op = Op::kAdd;
            fs.code.back().src[1] = rsrc(t);
            CHECK(compile_fragment(fs, cf) && cf.program.instr_count == 3);
        }
    }
}

void test_pp_gamma() {
    using namespace gpu::shader;
    Module fs;
    fs.stage = Stage::kFragment;
    const auto t = fs.temp();
    fs.cbuf(1, 2);
    fs.emit(Op::kMov, rdst(t), csrc(1, 0));
    // A masked, in-place operation with a source permutation must keep
    // the original base intact through the black-texel checks.
    auto dst = rdst(t, 5);
    dst.sat = true;
    const auto exponent = csrc(1, 1, swz_rep(1));
    fs.emit(Op::kPow, dst, rsrc(t, swz(2, 1, 0, 3)), exponent);
    fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), rsrc(t));
    CompiledFragment cf;
    CHECK(compile_fragment(fs, cf));
    CHECK(cf.uniform_vec4s == 2 && cf.uniforms[1].buf == 1 && cf.uniforms[1].vec4_index == 1);
    const auto& p = cf.program;
    CHECK(p.instr_count == 10);
    // Only draw-local lowering may use the current exponent.
    gpu::pipe::State st{};
    gpu::pipe::Draw draw{};
    gpu::pipe::DrawConstant read{st, draw};
    uint32_t data[8]{};
    auto& cb = st.cb[gpu::pipe::kStageFs][1];
    cb.cpu = reinterpret_cast<const uint8_t*>(data);
    cb.bytes = sizeof(data);
    data[5] = abi::cpu_to_le32(0x3f800000u);
    CompiledFragment local;
    CHECK(compile_fragment(fs, local, false, &read) && local.program.instr_count == 3);
    CHECK(local.uniform_vec4s == 1);
    CHECK(compile_fragment(fs, local) && local.program.instr_count == 10);
    fs.code[1].exact = true;
    CHECK(compile_fragment(fs, local, false, &read) && local.program.instr_count == 10);
    fs.code[1].exact = false;
    fs.code[1].src[1].swizzle = kSwzId;
    data[4] = data[5];
    CHECK(compile_fragment(fs, local, false, &read) && local.program.instr_count == 10);
    data[6] = data[5];
    CHECK(compile_fragment(fs, local, false, &read) && local.program.instr_count == 3);
    fs.code[1].src[1] = exponent;
    data[5] = abi::cpu_to_le32(0x3f800001u);
    CHECK(compile_fragment(fs, local, false, &read) && local.program.instr_count == 10);
    unsigned pc = p.first_instr_words;
    auto next = [&] { pc += abi::le32_to_cpu(p.words[pc]) & 31u; };
    auto bits = [&](unsigned start, unsigned n) { return pp_bits(p, pc, start, n); };
    for (unsigned c : {0u, 2u}) {
        CHECK(bits(2, 4) == unsigned(CombineOp::kLog2));
        CHECK(bits(16, 6) == 4 + (2 - c) && bits(24, 6) == 8 + c);
        CHECK(bits(22, 2) == 0); // do not saturate negative logarithms
        next();
    }
    CHECK(bits(41 + 14, 4) == kRegUniform && bits(41 + 18, 8) == swz_rep(1));
    CHECK(bits(41 + 28, 4) == 2 && bits(41 + 32, 4) == 5);
    next();
    for (unsigned c : {0u, 2u}) {
        CHECK(bits(2, 4) == unsigned(CombineOp::kExp2));
        CHECK(bits(16, 6) == 8 + c && bits(24, 6) == 8 + c);
        CHECK(bits(22, 2) == unsigned(OutMod::kClampFraction));
        next();
    }
    for (unsigned c : {0u, 2u}) {
        CHECK(bits(25, 5) == unsigned(MulOp::kNe) && bits(22, 1) == 0);
        CHECK(bits(0, 6) == 4 + (2 - c) && bits(8, 6) == kRegConst0 * 4);
        CHECK(bits(30 + 25, 5) == unsigned(AccOp::kSel));
        CHECK(bits(30, 6) == 8 + c && bits(30 + 8, 6) == kRegConst0 * 4);
        CHECK(bits(61, 16) == 0);
        next();
    }
    CHECK(bits(0, 4) == 2 && bits(28, 4) == 1 && bits(32, 4) == 5);
}

void test_pp_conditional_discard() {
    using namespace gpu::shader;
    Module fs;
    fs.stage = Stage::kFragment;
    const auto tex = fs.temp(), cond = fs.temp();
    fs.sampler(0, TexTarget::k2D);
    fs.emit(Op::kTex, rdst(tex), isrc(fs.input(Sem::kTexCoord)));
    fs.emit(Op::kSle, rdst(cond, 1), rsrc(tex, swz_rep(3)), msrc(fs.imm_f(0.666f, 0, 0, 0)));
    fs.emit(Op::kIf, {}, rsrc(cond, 0));
    fs.emit(Op::kKill);
    fs.emit(Op::kEndIf);
    fs.cbuf(1, 1);
    fs.emit(Op::kPow, odst(fs.output(Sem::kColor), 7), rsrc(tex), csrc(1, 0, 0));
    fs.emit(Op::kMov, odst(0, 8), rsrc(tex));
    CompiledFragment cf;
    CHECK(compile_fragment(fs, cf));
    CHECK(cf.uses_discard && cf.alpha_func == abi::PipeCompare::kAlways);
    const auto& p = cf.program;
    unsigned pc = p.first_instr_words;
    CHECK(pp_bits(p, pc, 38, 5) == unsigned(MulOp::kGe));
    CHECK(pp_bits(p, pc, 43, 16) == f32_to_f16(0.666f));
    for (unsigned i = 0; i < 2; ++i) pc += abi::le32_to_cpu(p.words[pc]) & 31u;
    CHECK(pp_bits(p, pc, 16, 3) == 2); // branch over discard when false
    CHECK(pp_bits(p, pc, 41, 27) == 8 && pp_bits(p, pc, 68, 5) == 3);
    CHECK(pp_bits(p, pc + 4, 0, 32) == 0x007f0003);
    RenderStateConfig rsc{};
    rsc.depth_write = true;
    rsc.uses_discard = cf.uses_discard;
    rsc.blend.color_mask = 15;
    uint32_t state[16]{};
    CHECK(pack_render_state(rsc, state));
    CHECK((abi::le32_to_cpu(state[13]) & ((1u << 9) | (1u << 12))) == 0); // no early Z or pixel kill
    CHECK(abi::le32_to_cpu(state[3]) & 1u); // surviving fragments still write depth
    fs.code[3].src[0] = rsrc(tex);
    CHECK(!compile_fragment(fs, cf)); // nested condition
    fs.code[3].op = Op::kMov;
    CHECK(!compile_fragment(fs, cf)); // arbitrary branch body
}

// Five live temporaries leave only the color register to load the
// last varying. A partial output must preserve its untouched channels.
void test_pp_pressure() {
    using namespace gpu::shader;
    for (unsigned n : {5u, 6u}) {
        Module fs;
        fs.stage = Stage::kFragment;
        for (unsigned i = 0; i < 4; ++i) fs.input(Sem::kGeneric, i);
        for (unsigned i = 0; i < n; ++i)
            fs.emit(Op::kMov, rdst(fs.temp()), isrc(i % 4));
        for (unsigned i = 1; i < n; ++i)
            fs.emit(Op::kAdd, rdst(0), rsrc(0), rsrc(i));
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), rsrc(0));
        CompiledFragment cf;
        CHECK(validate(fs) && !compile_fragment(fs, cf));
        CHECK(compile_fragment(fs, cf, true) == (n == 5));
        if (n == 5) CHECK(cf.varying_count == 4);
        fs.code.back().dst.mask = 7;
        CHECK(!compile_fragment(fs, cf, true));
    }
}

void test_pp_ir_lowering() {
    using namespace gpu::shader;

    // 1. Identity varying color -> fast path produces exact 3-word shader
    {
        Module fs;
        fs.stage = Stage::kFragment;
        const auto col = isrc(fs.input(Sem::kColor));
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), col);
        CompiledFragment cf;
        CHECK(compile_fragment(fs, cf));
        CHECK(cf.varying_count == 1u && cf.texture_count == 0u && cf.uniform_vec4s == 0u);
        CHECK(cf.program.word_count == 3u && cf.program.first_instr_words == 3u);
        CHECK(abi::le32_to_cpu(cf.program.words[0]) == 0x000000a3u);
        CHECK(abi::le32_to_cpu(cf.program.words[1]) == 0xf0003c60u);
    }

    // 2. Solid constant color (no varyings, inline FP16 const0)
    {
        Module fs;
        fs.stage = Stage::kFragment;
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), msrc(fs.imm_f(1.0f, 0.5f, 0.25f, 1.0f)));
        CompiledFragment cf;
        CHECK(compile_fragment(fs, cf));
        CHECK(cf.varying_count == 0u && cf.program.instr_count == 1u);
        const uint32_t ctrl = abi::le32_to_cpu(cf.program.words[0]);
        CHECK(((ctrl >> 5) & 1u) == 1u); // stop
        CHECK(((ctrl >> (7u + kFieldVec4Mul)) & 1u) == 1u);
        CHECK(((ctrl >> (7u + kFieldConst0)) & 1u) == 1u);
    }

    // 3. Textured + vertex-color modulated + uniform tint + fused MAD + saturate
    {
        Module fs;
        fs.stage = Stage::kFragment;
        const auto uv  = isrc(fs.input(Sem::kTexCoord));
        const auto col = isrc(fs.input(Sem::kColor));
        const auto out0 = odst(fs.output(Sem::kColor));
        fs.sampler(0, TexTarget::k2D);
        fs.cbuf(0, 2);
        const auto t_tex = fs.temp();
        Inst ti{};
        ti.op = Op::kTex; ti.unit = 0; ti.target = TexTarget::k2D;
        ti.dst = rdst(t_tex); ti.src[0] = uv;
        fs.code.push(ti);
        auto dsat = out0;
        dsat.sat = true;
        fs.emit(Op::kMad, dsat, rsrc(t_tex), col, csrc(0, 0));
        CompiledFragment cf;
        CHECK(compile_fragment(fs, cf));
        CHECK(cf.varying_count == 2u && cf.texture_count == 1u && cf.uniform_vec4s == 1u);
        CHECK(cf.tex_units[0] == 0u && cf.uniforms[0].buf == 0u && cf.uniforms[0].vec4_index == 0u);
        CHECK(cf.program.instr_count == 3u); // color load + direct UV fetch + fused MAD
        // Verify the tex instruction has sync=1 and sampler+varying+vec4_mul fields
        const uint32_t off_tex = abi::le32_to_cpu(cf.program.words[0]) & 0x1Fu;
        const uint32_t tex_ctrl = abi::le32_to_cpu(cf.program.words[off_tex]);
        CHECK(((tex_ctrl >> 6) & 1u) == 1u); // sync
        CHECK(((tex_ctrl >> (7u + kFieldSampler)) & 1u) == 1u);
        // Verify the last instruction (fused MAD) has vec4_mul + vec4_acc + uniform + stop
        const uint32_t mad_ctrl = abi::le32_to_cpu(cf.program.words[cf.program.last_ctrl_idx]);
        CHECK(((mad_ctrl >> 5) & 1u) == 1u); // stop
        CHECK(((mad_ctrl >> (7u + kFieldVec4Mul)) & 1u) == 1u);
        CHECK(((mad_ctrl >> (7u + kFieldVec4Acc)) & 1u) == 1u);
        CHECK(((mad_ctrl >> (7u + kFieldUniform)) & 1u) == 1u);
    }

    // The RGB product, separate alpha and clamp must agree in every
    // channel before selecting a single sampler/multiply instruction.
    {
        Module fs;
        fs.stage = Stage::kFragment;
        const auto col = isrc(fs.input(Sem::kColor));
        const auto uv = isrc(fs.input(Sem::kTexCoord));
        const auto zero = msrc(fs.imm_f(0, 0, 0, 0)), one = msrc(fs.imm_f(1, 1, 1, 1));
        const auto two = msrc(fs.imm_f(2, 2, 2, 2));
        const auto a = fs.temp(), t = fs.temp(), b = fs.temp();
        fs.sampler(1, TexTarget::k2D);
        fs.emit(Op::kMov, rdst(a), col);
        fs.emit(Op::kTxp, rdst(t), uv).unit = 1;
        fs.emit(Op::kMul, rdst(a, 7), rsrc(a), rsrc(t));
        fs.emit(Op::kMul, rdst(b, 1), rsrc(a, 255), rsrc(t, 255));
        fs.emit(Op::kMov, rdst(a, 8), rsrc(b, 0));
        fs.emit(Op::kMul, rdst(a, 7), rsrc(a), two);
        fs.emit(Op::kMax, rdst(b), rsrc(a), zero);
        fs.emit(Op::kMin, rdst(a), rsrc(b), one);
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), rsrc(a));
        CompiledFragment cf;
        CHECK(compile_fragment(fs, cf));
        CHECK(cf.texture_count == 1 && cf.tex_units[0] == 1 && cf.varying_count == 2);
        CHECK(cf.program.instr_count == 2);
        CHECK(!cf.white_words); // Keep scaled RGB and unscaled alpha separate.
        const auto ctrl = abi::le32_to_cpu(cf.program.words[cf.program.first_instr_words]);
        CHECK(ctrl & (1u << (7 + kFieldFloatMul)));
        CHECK(ctrl & (1u << (7 + kFieldSampler)));
        CHECK((abi::le32_to_cpu(cf.program.words[cf.program.first_instr_words + 1]) & 3) == 3);
        fs.code[3].src[0].swizzle = 0;
        CHECK(compile_fragment(fs, cf) && cf.program.instr_count > 2);
        fs.code[3].src[0].swizzle = 255;
        fs.code[6].src[1] = one;
        CHECK(compile_fragment(fs, cf) && cf.program.instr_count > 2);
        fs.code[6].src[1] = zero;
        fs.code[2].exact = true;
        CHECK(compile_fragment(fs, cf) && cf.program.instr_count > 2);
    }

    // A white primary color can bypass interpolation. The same compiled
    // shader must still handle a later draw with nonwhite vertices.
    {
        Module fs;
        fs.stage = Stage::kFragment;
        const auto col = isrc(fs.input(Sem::kColor));
        const auto uv = isrc(fs.input(Sem::kTexCoord));
        const auto zero = msrc(fs.imm_f(0, 0, 0, 0)), one = msrc(fs.imm_f(1, 1, 1, 1));
        const auto c = fs.temp(), t = fs.temp();
        fs.sampler(0, TexTarget::k2D);
        fs.emit(Op::kTex, rdst(t), uv);
        fs.emit(Op::kMul, rdst(c), col, rsrc(t));
        fs.emit(Op::kMax, rdst(t), rsrc(c), zero);
        fs.emit(Op::kMin, rdst(c), rsrc(t), one);
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), rsrc(c));
        CompiledFragment cf;
        CHECK(compile_fragment(fs, cf));
        uint32_t words[Program::kMaxWords]{};
        CHECK(cf.upload(words, true) == 6);
        const auto sample = abi::le32_to_cpu(words[0]);
        CHECK((sample & 0x7f) == 0x66); // one synchronized sampler, then stop
        CHECK(sample & (1u << (7 + kFieldSampler)));
        CHECK(!(sample & (1u << (7 + kFieldFloatMul))));
        CHECK(cf.upload(words, false) == 3);
        CHECK(cf.program.word_count == 9);
        CHECK(!__builtin_memcmp(words, cf.program.words, 9 * sizeof(uint32_t)));
    }

    // A decal interpolates with texture alpha, retaining the previous
    // output alpha. Interpolating with a different lane must not match.
    {
        Module fs;
        fs.stage = Stage::kFragment;
        const auto col = isrc(fs.input(Sem::kColor));
        const auto uv = isrc(fs.input(Sem::kTexCoord, 0));
        const auto uv1 = isrc(fs.input(Sem::kTexCoord, 1));
        const auto zero = msrc(fs.imm_f(0, 0, 0, 0)), one = msrc(fs.imm_f(1, 1, 1, 1));
        const auto c = fs.temp(), t = fs.temp(), decal = fs.temp();
        fs.sampler(0, TexTarget::k2D);
        fs.sampler(1, TexTarget::k2D);
        fs.emit(Op::kMov, rdst(c), col);
        fs.emit(Op::kTex, rdst(t, 7), uv);
        fs.emit(Op::kTxp, rdst(decal), uv1).unit = 1;
        fs.emit(Op::kMul, rdst(c, 7), rsrc(c), rsrc(t));
        fs.emit(Op::kMax, rdst(t), rsrc(c), zero);
        fs.emit(Op::kMin, rdst(c), rsrc(t), one);
        auto neg = rsrc(c);
        neg.neg = true;
        fs.emit(Op::kAdd, rdst(t, 7), rsrc(decal), neg);
        fs.emit(Op::kMad, rdst(c, 7), rsrc(t), rsrc(decal, 255), rsrc(c));
        fs.emit(Op::kMax, rdst(t), rsrc(c), zero);
        fs.emit(Op::kMin, rdst(c), rsrc(t), one);
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), rsrc(c));
        CompiledFragment cf;
        CHECK(compile_fragment(fs, cf));
        CHECK(cf.texture_count == 2 && cf.varying_count == 3 && cf.program.instr_count == 4);
        uint32_t words[Program::kMaxWords]{};
        CHECK(cf.upload(words, true) == 9);
        const auto sample = abi::le32_to_cpu(words[0]);
        CHECK(sample & (1u << (7 + kFieldConst0))); // RGB-only stage keeps alpha one
        CHECK(sample & (1u << (7 + kFieldFloatMul)));
        CHECK(!(sample & (1u << 5)) && (sample & (1u << 25)));
        CHECK(((sample >> 19) & 63u) == (abi::le32_to_cpu(words[9]) & 31u));
        CHECK(!__builtin_memcmp(words + 9, cf.program.words + cf.after_sample,
                               (cf.program.word_count - cf.after_sample) * sizeof(uint32_t)));
        fs.code[7].src[1].swizzle = 0;
        CHECK(compile_fragment(fs, cf) && cf.program.instr_count > 4);
        fs.code[7].src[1].swizzle = 255;
        fs.code[2].dst.mask = 7;
        CHECK(compile_fragment(fs, cf) && cf.program.instr_count > 4);
    }

    // A long chain needs only two live values. Allocating a fresh
    // physical register per temporary used to address nonexistent slots.
    {
        Module fs;
        fs.stage = Stage::kFragment;
        auto src = isrc(fs.input(Sem::kGeneric, 0));
        for (unsigned i = 0; i < 16; ++i) {
            const auto t = fs.temp();
            fs.emit(Op::kMov, rdst(t), src);
            src = rsrc(t);
        }
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), src);
        CompiledFragment cf;
        CHECK(compile_fragment(fs, cf));
        for (unsigned i = 3; i < cf.program.word_count; i += 3)
            CHECK((abi::le32_to_cpu(cf.program.words[i + 1]) >> 28) < 6);
    }
    // Six simultaneously live inputs plus a reserved colour output
    // cannot be represented. Never silently alias them to one another.
    {
        Module fs;
        fs.stage = Stage::kFragment;
        Src src[6];
        for (unsigned i = 0; i < 6; ++i) src[i] = isrc(fs.input(Sem::kGeneric, i));
        const auto t = fs.temp();
        fs.emit(Op::kAdd, rdst(t), src[0], src[1]);
        for (unsigned i = 2; i < 6; ++i) fs.emit(Op::kAdd, rdst(t), rsrc(t), src[i]);
        fs.emit(Op::kMov, odst(fs.output(Sem::kColor)), rsrc(t));
        CompiledFragment cf;
        CHECK(!compile_fragment(fs, cf));
    }

    // 4. Dot products (Dp2/Dp3/Dp4), combine ops (Rcp/Rsq/Sqrt/Sin/Cos), Sel, and Kill (discard)
    {
        Module fs;
        fs.stage = Stage::kFragment;
        const auto v0 = isrc(fs.input(Sem::kGeneric, 0));
        const auto v1 = isrc(fs.input(Sem::kGeneric, 1));
        const auto out0 = odst(fs.output(Sem::kColor));
        const auto t0 = fs.temp();
        const auto t1 = fs.temp();
        const auto t2 = fs.temp();
        fs.emit(Op::kDp3, rdst(t0), v0, v1);
        fs.emit(Op::kRsq, rdst(t1), rsrc(t0));
        fs.emit(Op::kSlt, rdst(t2), rsrc(t1), msrc(fs.imm_f(0.1f, 0.1f, 0.1f, 0.1f)));
        fs.emit(Op::kKill, {}, rsrc(t2));
        fs.emit(Op::kSel, out0, rsrc(t2), v0, v1);
        CompiledFragment cf;
        CHECK(compile_fragment(fs, cf));
        CHECK(cf.uses_discard && cf.varying_count == 2u && cf.program.word_count > 10u);
    }
}

void test_render_state_and_texture_desc() {
    // 1. Alpha blend state encoding (SRC_ALPHA, ONE_MINUS_SRC_ALPHA)
    gpu::pipe::Blend b{};
    b.enable = true;
    b.src_rgb = abi::PipeBlendFactor::kSrcAlpha;
    b.dst_rgb = abi::PipeBlendFactor::kOneMinusSrcAlpha;
    b.eq_rgb  = abi::PipeBlendEq::kAdd;
    b.src_a   = abi::PipeBlendFactor::kOne;
    b.dst_a   = abi::PipeBlendFactor::kOneMinusSrcAlpha;
    b.eq_a    = abi::PipeBlendEq::kAdd;
    b.color_mask = 0xFu;
    const float bc[4] = {1.0f, 0.5f, 0.25f, 0.75f};

    RenderStateConfig rsc{};
    rsc.blend = b;
    for (int i = 0; i < 4; ++i) rsc.blend_color[i] = bc[i];
    rsc.depth_func = abi::PipeCompare::kLess;
    rsc.depth_write = true;
    rsc.shader_va = 0x01C01000u;
    rsc.first_instr_words = 6u;
    rsc.varying_count = 2u;
    rsc.varyings_va = 0x01C40000u;
    rsc.uniform_ptrs_va = 0x01C01900u;
    rsc.uniform_bytes = 16u;
    rsc.tex_ptrs_va = 0x01C01B00u;
    rsc.sampler_count = 1u;
    rsc.uses_discard = false;

    uint32_t st[16]{};
    CHECK(pack_render_state(rsc, st));
    const uint32_t w2 = abi::le32_to_cpu(st[2]);
    CHECK((w2 & 7u) == kBlendAdd);
    CHECK(((w2 >> 3) & 7u) == kBlendAdd);
    CHECK(((w2 >> 6) & 0x1Fu) == kFactorSrcAlpha);
    CHECK(((w2 >> 11) & 0x1Fu) == kFactorInvSrcAlpha);
    CHECK(((w2 >> 16) & 0xFu) == kFactorOne);
    CHECK(((w2 >> 20) & 0xFu) == (kFactorInvSrcAlpha & 0xFu));
    CHECK(((w2 >> 28) & 0xFu) == 0xFu);
    CHECK(abi::le32_to_cpu(st[9]) == (0x01C01000u | 6u));
    const uint32_t w13 = abi::le32_to_cpu(st[13]);
    CHECK((w13 & 0x1Fu) == 4u);          // 2 varyings * 16 / 8 = 4
    CHECK(((w13 >> 5) & 1u) == 1u);      // has_samplers
    CHECK(((w13 >> 7) & 1u) == 1u);      // has_uniforms
    CHECK(((w13 >> 9) & 1u) == 1u);      // early_z
    CHECK(((w13 >> 12) & 1u) == 0u);     // pixel_kill disabled when blended!
    CHECK(((w13 >> 14) & 0x3FFFu) == 1u);// sampler_count
    CHECK(((abi::le32_to_cpu(st[14]) >> 16) & 1u) == 1u); // uniform_bit
    CHECK(abi::le32_to_cpu(st[15]) == 0x01C40000u);

    // 2. Texture Descriptor encoding (common.xml)
    gpu::pipe::Sampler samp{};
    samp.wrap[0] = abi::PipeWrap::kRepeat;
    samp.wrap[1] = abi::PipeWrap::kClampToEdge;
    samp.min = abi::PipeFilter::kLinear;
    samp.mag = abi::PipeFilter::kNearest;
    uint32_t td[16]{};
    pack_texture_desc(td, 0x01C80100u, 32u, 16u, 128u, samp, true);
    const uint32_t tw0 = abi::le32_to_cpu(td[0]);
    const uint32_t tw1 = abi::le32_to_cpu(td[1]);
    const uint32_t tw2 = abi::le32_to_cpu(td[2]);
    const uint32_t tw3 = abi::le32_to_cpu(td[3]);
    CHECK((tw0 & 0x3Fu) == 0x16u);        // RGBA_8888
    CHECK(((tw0 >> 7) & 1u) == 1u);       // swap_rb
    CHECK(((tw0 >> 16) & 0x7FFFu) == 128u);// pitch
    CHECK(((tw1 >> 10) & 3u) == 1u);      // 2D
    CHECK(((tw2 >> 8) & 1u) == 1u);       // Has Stride
    CHECK(((tw2 >> 11) & 1u) == 0u);      // min linear
    CHECK(((tw2 >> 12) & 1u) == 1u);      // mag nearest
    CHECK(((tw2 >> 13) & 7u) == 0u);      // wrap S = repeat
    CHECK(((tw2 >> 16) & 7u) == 1u);      // wrap T = clamp to edge
    CHECK(((tw2 >> 22) & 0x3FFu) == 32u); // width
    CHECK(((tw3 >> 3) & 0x1FFFu) == 16u); // height
    CHECK(abi::le32_to_cpu(td[7]) == (0x01C80100u >> 8));
    for (unsigned l = 1; l <= 10; ++l) mip_address(td, l, 0x1c80000u + l * 0x1000);
    for (unsigned l = 0; l <= 10; ++l) {
        unsigned address = 0;
        for (unsigned i = 0; i < 26; ++i) {
            const unsigned bit = 222 + l * 26 + i;
            address |= ((abi::le32_to_cpu(td[bit / 32]) >> (bit % 32)) & 1) << (i + 6);
        }
        CHECK(address == (l ? 0x1c80000u + l * 0x1000 : 0x01c80100u));
    }
    bool seen[256]{};
    for (unsigned y = 0; y < 16; ++y) for (unsigned x = 0; x < 16; ++x) {
        unsigned n = tile_index(x, y);
        CHECK(n < 256 && !seen[n]);
        if (n < 256) seen[n] = true;
    }
    CHECK(tile_index(0, 1) == 3 && tile_index(1, 1) == 2 && tile_index(15, 15) == 170);
}

void test_window_frames() {
    fb::FbDev d{};
    static uint32_t memory[4096]{};
    static uint32_t queued = ~0u, shown;
    static unsigned takes, gives;
    d.pixels = memory;
    d.bpp = 32;
    d.width = d.height = 32;
    d.pitch = 128;
    d.scanout_count = 2;
    d.fb_bytes = d.scanout_span = 4096;
    d.vram_bytes = sizeof(memory);
    d.fb_dma = 0x100000;
    d.scanout_dma = 0x200000;
    for (unsigned i = 0; i < 1024; ++i) memory[i] = i;
    d.vram_take = [](fb::FbDev*, uint64_t n, uint64_t, uint64_t& off) {
        ++takes;
        off = 4096;
        return n == 8192;
    };
    d.vram_give = [](fb::FbDev*, uint64_t off, uint64_t n) {
        CHECK(queued == ~0u && !shown && off == 4096 && n == 8192);
        ++gives;
    };
    d.hw_queue_scanout = [](fb::FbDev*, uint32_t off) {
        CHECK(queued == ~0u && shown != off);
        queued = off;
        return true;
    };
    d.hw_set_scanout = [](fb::FbDev*, uint32_t off, bool) {
        CHECK(queued == off || (!off && queued == ~0u));
        shown = off;
        queued = ~0u;
        return true;
    };
    fb::mali::WindowFrames f;
    const gpu::pipe::Rect box{0, 16, 16, 16};
    CHECK(f.acquire(&d, box));
    CHECK(!f.acquire(&d, {16, 16, 16, 16}));
    for (unsigned i = 0; i < 7; ++i) {
        const unsigned slot = (1 + i) % 3;
        CHECK(queued != slot * 4096 && shown != slot * 4096);
        CHECK(f.address(&d) == (slot ? d.scanout_address((slot - 1) * 4096) : d.fb_dma));
        CHECK(memory[slot * 1024 + 127] == 127 && memory[slot * 1024 + 1023] == 1023);
        memory[slot * 1024 + 512] = i;
        CHECK(f.show(&d));
    }
    CHECK(f.release(&d));
    CHECK(takes == gives && !d.scanout_extra[0]);
    CHECK(memory[512] == 6 && memory[511] == 511 && memory[528] == 528);
    CHECK(f.acquire(&d, box) && f.release(&d));
    CHECK(takes == gives);

    // Leave the display latch busy. The waiting slot can be replaced,
    // but both displayed and queued buffers must stay untouched.
    static bool busy;
    d.hw_scanout_pending = [](fb::FbDev*) { return busy; };
    CHECK(f.acquire(&d, box));
    CHECK(f.show(&d) && queued == 4096);
    busy = true;
    CHECK(f.show(&d) && f.ready && queued == 4096);
    CHECK(f.address(&d) == d.scanout_dma + 4096 && f.replaced == 1);
    CHECK(f.show(&d) && f.ready && queued == 4096);
    busy = false;
    CHECK(f.submit(&d, false) && !f.ready && queued == 8192);
    CHECK(f.show(&d) && queued == 0);
    busy = true;
    CHECK(f.show(&d) && f.ready && queued == 0);
    CHECK(f.release(&d) && !f.ready && !f.queued && takes == gives);
}

void test_mock_gp_pp_submission() {
    // Allocate a low 32-bit physical pool for Mali-400's 32-bit MMU addresses
    static constexpr uint32_t kMmioSize = 0xC000u;
    static uint32_t mmio[kMmioSize / 4]{};
    static uint32_t gp_vs_jobs = 0u, gp_plbu_jobs = 0u, pp_jobs = 0u;
    static uint32_t last_pp_rsw_va = 0u;
    static uint32_t last_gp_vs_start = 0u, last_gp_vs_end = 0u;

    auto walk_mali400 = [&](uint32_t dir_pa, uint32_t va) -> uint32_t {
        if (!dir_pa) return 0u;
        const auto* dir = reinterpret_cast<const uint32_t*>(uintptr_t(dir_pa));
        const uint32_t pde = abi::le32_to_cpu(dir[va >> 22]);
        if ((pde & 1u) == 0u) return 0u;
        const auto* pt = reinterpret_cast<const uint32_t*>(uintptr_t(pde & ~0xFFFu));
        const uint32_t pte = abi::le32_to_cpu(pt[(va >> 12) & 0x3FFu]);
        if ((pte & 1u) == 0u) return 0u;
        return (pte & ~0xFFFu) | (va & 0xFFFu);
    };

    // Advance simulated Mali-400 GP/PP/MMU register transitions on every fake-kernel call/sleep!
    bool hold_pp = false;
    auto step_hw = [&]() {
        const uint32_t gp_cmd = abi::le32_to_cpu(mmio[fb::mali::kGpCommand / 4]);
        if (gp_cmd & (1u << 10)) {
            mmio[fb::mali::kGpInterrupt / 4] = abi::cpu_to_le32(1u << 19);
            mmio[fb::mali::kGpCommand / 4] = 0u;
        } else if (gp_cmd & 1u) {
            ++gp_vs_jobs;
            hold_pp = false;
            last_gp_vs_start = abi::le32_to_cpu(mmio[(fb::mali::kGeometry + 0) / 4]);
            last_gp_vs_end   = abi::le32_to_cpu(mmio[(fb::mali::kGeometry + 4) / 4]);
            mmio[fb::mali::kGpInterrupt / 4] = abi::cpu_to_le32(1u);
            mmio[fb::mali::kGpCommand / 4] = 0u;
        } else if (gp_cmd & (1u << 1)) {
            ++gp_plbu_jobs;
            const uint32_t dir = abi::le32_to_cpu(mmio[fb::mali::kGeometryMmu / 4]);
            const uint32_t plbu_start = abi::le32_to_cpu(mmio[(fb::mali::kGeometry + 8) / 4]);
            const uint32_t plbu_end   = abi::le32_to_cpu(mmio[(fb::mali::kGeometry + 12) / 4]);
            const uint32_t plbu_pa = walk_mali400(dir, plbu_start);
            if (plbu_pa && plbu_end > plbu_start) {
                const auto* cmds = reinterpret_cast<const fb::mali::PlbuCommand*>(uintptr_t(plbu_pa));
                const uint32_t n = (plbu_end - plbu_start) / sizeof(fb::mali::PlbuCommand);
                for (uint32_t i = 0; i < n; ++i) {
                    const uint32_t op = abi::le32_to_cpu(cmds[i].opcode);
                    if ((op & 0xF0000000u) == 0x80000000u) {
                        last_pp_rsw_va = abi::le32_to_cpu(cmds[i].value);
                    }
                }
            }
            mmio[fb::mali::kGpInterrupt / 4] = abi::cpu_to_le32(1u << 1);
            mmio[fb::mali::kGpCommand / 4] = 0u;
        }
        const uint32_t pp_ctl = abi::le32_to_cpu(mmio[fb::mali::kPpControl / 4]);
        if (pp_ctl & (1u << 7)) {
            mmio[fb::mali::kPpStatus / 4] = 0u;
            mmio[fb::mali::kPpInterrupt / 4] = abi::cpu_to_le32(1u << 12);
            mmio[fb::mali::kPpControl / 4] = 0u;
        } else if (!hold_pp && (pp_ctl & (1u << 6))) {
            ++pp_jobs;
            mmio[fb::mali::kPpInterrupt / 4] = abi::cpu_to_le32(1u);
            mmio[fb::mali::kPpControl / 4] = 0u;
        }
        for (uint32_t mmu : {fb::mali::kGeometryMmu, fb::mali::kPixelMmu}) {
            const uint32_t cmd = abi::le32_to_cpu(mmio[(mmu + 8) / 4]);
            if (cmd == 6u) {
                mmio[(mmu + 0) / 4] = 0u;
                mmio[(mmu + 4) / 4] = 0u;
                mmio[(mmu + 8) / 4] = 0xFFu;
            } else if (cmd == 0u) {
                mmio[(mmu + 4) / 4] = abi::cpu_to_le32(1u);
                mmio[(mmu + 8) / 4] = 0xFFu;
            }
        }
    };

    fake::device = step_hw;
    fake::handler = [&](const abi::Sqe& q, int32_t& r) {
        if (q.opcode == uint8_t(abi::OpCode::kDmaAlloc)) {
            const uint64_t bytes = (q.len + 4095u) & ~4095ULL;
            void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
            if (p == MAP_FAILED) return r = abi::kErrNoMem, true;
            const uint64_t addr = reinterpret_cast<uintptr_t>(p);
            *reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(q.aux[0])) = addr;
            *reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(q.aux[1])) = addr;
            return r = 0, true;
        }
        return false;
    };

    static abi::IoRing ring{};
    usr::ring_init(ring);
    static fb::FbDev display{};
    fb::mali::device = {};
    fb::mali::device.mmio = mmio;
    fb::mali::device.io = &ring;
    fb::mali::device.cores = 1u;
    CHECK(fb::mali::device.allocate(ring));
    fb::mali::init_job(*fb::mali::device.job);
    fb::mali::device.ready = true;

    // A scissored depth clear crosses two retained strips, preserving
    // their stencil bits and every pixel outside the requested box.
    {
        static fb::mali::DepthCache cache{};
        uint32_t pixels[4][6]{};
        cache.region = cache.grid = {3, 8, 6, 4};
        cache.linear = true;
        cache.count = 2;
        cache.value = 0x9a000000;
        for (unsigned i = 0; i < 2; ++i) {
            auto& s = cache.slots[i];
            s.cpu = reinterpret_cast<uint8_t*>(pixels[2 * i]);
            s.box = {3, 8 + 2 * i, 6, 2};
            s.pitch = sizeof(pixels[0]);
        }
        CHECK(!cache.clear_rect({2, 9, 2, 2}, 0));
        CHECK(cache.clear_rect({5, 9, 3, 2}, 0x4321));
        for (unsigned y = 0; y < 4; ++y)
            for (unsigned x = 0; x < 6; ++x)
                CHECK(abi::le32_to_cpu(pixels[y][x]) == (x >= 2 && x < 5 && y >= 1 && y < 3 ? 0x9a004321u : 0u));
    }

    // A maximum-size simple pass must keep the command list, positions
    // and color data disjoint even when both attachments are reloaded.
    {
        namespace M = fb::mali;
        M::Commands cmd{M::device};
        static M::Vertex v[M::kMaxVertices]{};
        v[0].x = 7;
        v[M::kMaxVertices - 1].inv_w = 0.5f;
        v[0].value[0] = 1;
        cmd.begin(16, 16);
        cmd.reload(16, 16, false, true);
        cmd.reload(16, 16, true, false);
        cmd.triangles(v, M::kMaxVertices, 0, 0, abi::PipeCompare::kLess, true);
        cmd.emit(0, 0x50000000);
        CHECK(2 * cmd.next <= M::Job::kPositionWord);
        const auto* pos = cmd.j.plbu + M::Job::kPositionWord;
        CHECK(abi::le32_to_cpu(pos[0]) == M::bits(7));
        CHECK(abi::le32_to_cpu(pos[4 * M::kMaxVertices - 1]) == M::bits(0.5f));
        CHECK(abi::le32_to_cpu(cmd.j.colors[0][0]) == M::bits(1));
    }

    // A 1080p framebuffer ends in a 56-row strip. Give every window
    // a unique marker and verify both its GPU mapping and CPU readback.
    {
        namespace M = fb::mali;
        static M::DepthCache packed{};
        M::Commands cmd{M::device};
        unsigned end = 0;
        for (unsigned y = 0; y < 1080; y += 256) {
            for (unsigned x = 0; x < 1920; x += 256) {
                const gpu::pipe::Rect box{x, y, x == 1792 ? 128u : 256u, y == 1024 ? 56u : 256u};
                M::Coverage coverage{};
                for (unsigned row = 0; row < (box.h + 15) / 16; ++row)
                    coverage.rows[row] = (1u << (box.w / 16)) - 1;
                CHECK(packed.reserve(cmd, box, box.w * 4, coverage));
                auto& slot = packed.slots[packed.count];
                CHECK(slot.offset >= end && slot.offset % M::kDmaSize + slot.bytes <= M::kDmaSize);
                end = slot.offset + slot.bytes;
                auto& bank = packed.slots[slot.offset / M::kDmaSize];
                __builtin_memset(bank.cpu + slot.offset % M::kDmaSize, packed.count + 1, slot.bytes);
                ++packed.count;
            }
        }
        CHECK(packed.count == 40 && packed.slots[33].cpu && !packed.slots[34].cpu);
        CHECK(!packed.reserve(cmd, {0, 0, 16, 16}, 64, {}));
        for (unsigned i = packed.count; i > 0; --i) {
            const auto& slot = packed.slots[i - 1];
            CHECK(packed.rebind(cmd, slot.box));
            const auto& bank = packed.slots[slot.offset / M::kDmaSize];
            const unsigned base = bank.physical + slot.offset % M::kDmaSize;
            for (unsigned off = 0; off < slot.bytes; off += M::kPageBytes) {
                unsigned idx = (M::DepthCache::kAperture - M::kGpuVa + off) / M::kPageBytes;
                CHECK(abi::le32_to_cpu(cmd.j.table[idx]) == ((base + off) | 7u));
            }
        }
        std::vector<uint32_t> full(1920 * 1080);
        auto& depth = packed.surface;
        depth.mem = {uintptr_t(full.data()), full.size() * 4};
        depth.width = 1920;
        depth.height = 1080;
        depth.pitch = 1920 * 4;
        depth.fmt = abi::PipeFmt::kZ24UnormS8Uint;
        packed.region = {0, 0, 1920, 1080};
        packed.store();
        CHECK(!packed.count && packed.readbacks == 40);
        bool intact = true;
        for (unsigned y = 0; y < 1080; ++y)
            for (unsigned x = 0; x < 1920; ++x)
                intact &= full[y * 1920 + x] == 0x01010101u * (1 + (y / 256) * 8 + x / 256);
        CHECK(intact);
    }

    // Build VS + textured & alpha-blended programmable FS
    using namespace gpu::shader;
    Module vs;
    vs.stage = Stage::kVertex;
    const auto a_pos = isrc(vs.input(Sem::kGeneric, 0));
    const auto a_uv  = isrc(vs.input(Sem::kGeneric, 1));
    const auto a_col = isrc(vs.input(Sem::kGeneric, 2));
    vs.emit(Op::kMov, odst(vs.output(Sem::kPosition)), a_pos);
    vs.emit(Op::kMov, odst(vs.output(Sem::kTexCoord)), a_uv);
    vs.emit(Op::kMov, odst(vs.output(Sem::kColor)), a_col);

    Module fs;
    fs.stage = Stage::kFragment;
    const auto f_uv  = isrc(fs.input(Sem::kTexCoord));
    const auto f_col = isrc(fs.input(Sem::kColor));
    const auto f_out = odst(fs.output(Sem::kColor));
    fs.sampler(0, TexTarget::k2D);
    fs.cbuf(0, 1);
    const auto t_tex = fs.temp();
    Inst ti{};
    ti.op = Op::kTex; ti.unit = 0; ti.target = TexTarget::k2D;
    ti.dst = rdst(t_tex); ti.src[0] = f_uv;
    fs.code.push(ti);
    fs.emit(Op::kMad, f_out, rsrc(t_tex), f_col, csrc(0, 0));

    gpu::pipe::Shader* sh = fb::mali::pp_shader_create(&display, fs);
    CHECK(sh != nullptr);
    fb::mali::pp_shader_destroy(&display, sh);

    gpu::pipe::Shader* sw_vs = gpu::sw::sw_shader_create(vs);
    gpu::pipe::Shader* sw_fs = gpu::sw::sw_shader_create(fs);
    CHECK(sw_vs != nullptr && sw_fs != nullptr);

    struct Vert { float pos[4]; float uv[4]; float col[4]; };
    Vert verts[3] = {
        {{-0.5f, -0.5f, 0.5f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f, 0.5f}},
        {{ 0.5f, -0.5f, 0.5f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 0.5f}},
        {{ 0.0f,  0.5f, 0.5f, 1.0f}, {0.5f, 1.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 1.0f, 0.5f}},
    };
    std::vector<uint32_t> color_buf(32u * 32u, 0u);
    std::vector<uint32_t> tex_buf(16u * 16u, 0xFF804020u);
    uint8_t ubuf[16]{};
    for (int i = 0; i < 4; ++i) abi::wr_le32(ubuf + i * 4, gpu::fmath::bits(0.1f));

    gpu::pipe::State st{};
    st.ncolor = 1u;
    st.color[0].mem = {reinterpret_cast<uintptr_t>(color_buf.data()), color_buf.size() * 4u};
    st.color[0].width = 32u; st.color[0].height = 32u; st.color[0].pitch = 128u;
    st.color[0].fmt = abi::PipeFmt::kR8G8B8A8Unorm;
    st.vs_ir = &vs;
    st.fs_ir = &fs;
    st.vs = sw_vs;
    st.fs = sw_fs;
    st.vp = {0.0f, 32.0f, 32.0f, -32.0f, 0.0f, 1.0f};
    st.vb[0] = {{reinterpret_cast<uintptr_t>(verts), sizeof(verts)}, sizeof(Vert)};
    st.attrib[0] = {0, 0, abi::PipeFmt::kR32G32B32A32Float, 0};
    st.attrib[1] = {1, 0, abi::PipeFmt::kR32G32B32A32Float, 16};
    st.attrib[2] = {2, 0, abi::PipeFmt::kR32G32B32A32Float, 32};
    st.nattrib = 3u;
    st.cb[gpu::pipe::kStageFs][0] = {ubuf, {}, sizeof(ubuf)};
    st.blend[0].enable = true;
    st.blend[0].src_rgb = abi::PipeBlendFactor::kSrcAlpha;
    st.blend[0].dst_rgb = abi::PipeBlendFactor::kOneMinusSrcAlpha;
    st.blend[0].eq_rgb  = abi::PipeBlendEq::kAdd;
    st.blend[0].src_a   = abi::PipeBlendFactor::kOne;
    st.blend[0].dst_a   = abi::PipeBlendFactor::kOneMinusSrcAlpha;
    st.blend[0].eq_a    = abi::PipeBlendEq::kAdd;
    st.tex[gpu::pipe::kStageFs][0].tex.mem = {reinterpret_cast<uintptr_t>(tex_buf.data()), tex_buf.size() * 4u};
    st.tex[gpu::pipe::kStageFs][0].tex.fmt = abi::PipeFmt::kR8G8B8A8Unorm;
    st.tex[gpu::pipe::kStageFs][0].tex.target = abi::PipeTexTarget::k2D;
    st.tex[gpu::pipe::kStageFs][0].tex.width = 16u;
    st.tex[gpu::pipe::kStageFs][0].tex.height = 16u;

    gpu::pipe::Draw draw{abi::PipePrim::kTriangles, false, 0, 3};
    // Decline an unsupported format before queuing
    // any jobs. A supported texture must reach the A64 pixel processor.
    static fb::FbDev pine{};
    fb::configure_pipeline(pine, "allwinner,sun50i-a64-mali");
    CHECK(pine.pipe_raster && pine.pipe_raster_present && !pine.pipe_draw && pine.pipe_shader_create && pine.pipe_shader_destroy);
    st.tex[gpu::pipe::kStageFs][0].tex.fmt = abi::PipeFmt::kR32Float;
    CHECK(pine.pipe_raster(&pine, st, draw) == fb::FbDev::RasterResult::kDeclined);
    CHECK(!gp_plbu_jobs && !pp_jobs);
    st.tex[gpu::pipe::kStageFs][0].tex.fmt = abi::PipeFmt::kR8G8B8A8Unorm;
    fb::configure_pipeline(display, "arm,mali-400");
    CHECK(display.pipe_draw && display.pipe_shader_create);
    st.raster_fs = pine.pipe_shader_create(&pine, fs);
    CHECK(st.raster_fs && st.fs == sw_fs);
    CHECK(pine.pipe_raster(&pine, st, draw) == fb::FbDev::RasterResult::kSubmitted);
    pine.pipe_shader_destroy(&pine, st.raster_fs);
    st.raster_fs = nullptr;
    CHECK(gp_plbu_jobs == 1u);
    CHECK(pp_jobs == 1u);
    CHECK(fb::mali::pp_draws == 1u);
    CHECK(last_pp_rsw_va == fb::mali::pp_aux.va(fb::mali::pp_aux.mem->states[0].custom_state));

    // Verify all GPU VAs in custom_state walk cleanly through the Mali-400 2-level page tables!
    const uint32_t dir = fb::mali::device.directory;
    const uint32_t rsw_pa = walk_mali400(dir, last_pp_rsw_va);
    CHECK(rsw_pa != 0u);
    const auto* rsw = reinterpret_cast<const uint32_t*>(uintptr_t(rsw_pa));
    const uint32_t shader_va = abi::le32_to_cpu(rsw[9]) & ~31u;
    const uint32_t uni_va    = abi::le32_to_cpu(rsw[11]) & ~15u;
    const uint32_t tex_va    = abi::le32_to_cpu(rsw[12]) & ~15u;
    const uint32_t var_va    = abi::le32_to_cpu(rsw[15]) & ~15u;
    CHECK(walk_mali400(dir, shader_va) != 0u);
    CHECK(walk_mali400(dir, uni_va) != 0u);
    CHECK(walk_mali400(dir, tex_va) != 0u);
    CHECK(walk_mali400(dir, var_va) != 0u);
    // Walk through texture pointer array -> texture descriptor -> mip0 pixel buffer
    const uint32_t tex_desc_va = abi::le32_to_cpu(*reinterpret_cast<const uint32_t*>(uintptr_t(walk_mali400(dir, tex_va))));
    const uint32_t tex_desc_pa = walk_mali400(dir, tex_desc_va);
    CHECK(tex_desc_pa != 0u);
    const uint32_t mip0_va = abi::le32_to_cpu(reinterpret_cast<const uint32_t*>(uintptr_t(tex_desc_pa))[7]) << 8;
    CHECK(walk_mali400(dir, mip0_va) != 0u);

    // Mutable client data must be snapshotted before another draw can
    // reuse it. Both states and both vertex ranges share one tile job.
    std::vector<uint32_t> private_rt(64 * 64);
    auto batched = st;
    batched.color[0].mem = {reinterpret_cast<uintptr_t>(private_rt.data()), private_rt.size() * 4u};
    CHECK(pine.pipe_raster(&pine, batched, draw) == fb::FbDev::RasterResult::kSubmitted);
    const auto saved = tex_buf[0];
    tex_buf[0] ^= 0x00ffffffu;
    CHECK(pine.pipe_raster(&pine, batched, draw) == fb::FbDev::RasterResult::kSubmitted);
    CHECK(pp_jobs == 1 && fb::mali::pass.draws == 2);
    auto& aux = fb::mali::pp_aux;
    CHECK(aux.mem->states[0].custom_state[15] != aux.mem->states[1].custom_state[15]);
    CHECK(aux.mem->states[0].tex_descs[0][7] != aux.mem->states[1].tex_descs[0][7]);
    CHECK(abi::rd_le32(aux.tex_data) != abi::rd_le32(aux.tex_data + 1024));
    CHECK(pine.pipe_raster_flush(&pine, false));
    CHECK(pp_jobs == 2 && gp_plbu_jobs == 2 && !fb::mali::pass.draws);
    tex_buf[0] = saved;

    // Offset polygons use shared geometry and retain PP shading.
    auto biased = batched;
    biased.rs.flags |= abi::kPipeRsOffsetFill;
    biased.rs.offset_units = 4.0f;
    CHECK(pine.pipe_raster(&pine, biased, draw) == fb::FbDev::RasterResult::kSubmitted);
    CHECK(fb::mali::pass.batch.offset_baked);
    CHECK(pine.pipe_raster_flush(&pine, false));

    // Keep the sub-view clear, its draw and the following full-view draw
    // in submission order. The depth replacement must not write color.
    {
        namespace M = fb::mali;
        auto scene = batched;
        std::vector<uint32_t> depth(64 * 64, 0x7fffffff);
        scene.zs = scene.color[0];
        scene.zs.fmt = abi::PipeFmt::kZ24UnormS8Uint;
        scene.zs.mem = {uintptr_t(depth.data()), depth.size() * 4u};
        scene.ds.depth_test = scene.ds.depth_write = true;
        scene.ds.depth_func = abi::PipeCompare::kLess;
        CHECK(pine.pipe_raster(&pine, scene, draw) == M::Result::kSubmitted);
        auto inset = scene;
        inset.scissor_en = true;
        inset.scissor = {8, 8, 16, 16};
        gpu::pipe::Clear op{};
        op.mask = abi::kPipeClearDepth;
        op.depth = 1;
        CHECK(M::clear(&pine, inset, op) == M::Result::kSubmitted);
        CHECK(M::pass.draws == 2 && M::pass.write_z);
        const auto* rs = aux.mem->states[1].custom_state;
        CHECK(!(abi::le32_to_cpu(rs[2]) >> 28));
        CHECK((abi::le32_to_cpu(rs[3]) & 15) == 15);
        CHECK(pine.pipe_raster(&pine, inset, draw) == M::Result::kSubmitted);
        CHECK(pine.pipe_raster(&pine, scene, draw) == M::Result::kSubmitted);
        CHECK(M::pass.draws == 4);
        CHECK(M::pass.clips[2].x == 8 && M::pass.clips[3].x == 0);
        CHECK(pine.pipe_raster_flush(&pine, false));
        CHECK(M::resolve(&pine, scene.zs.mem.vram, scene.zs.mem.size));
    }

    // A cached image can be reused across batches, but a write at the
    // same client address must preserve the previous queued snapshot.
    std::vector<uint32_t> pixels(32 * 32, 0x12345678u);
    auto& image = batched.tex[gpu::pipe::kStageFs][0].tex;
    image.width = image.height = 32;
    image.mem = {uintptr_t(pixels.data()), pixels.size() * 4u};
    CHECK(pine.pipe_raster(&pine, batched, draw) == fb::FbDev::RasterResult::kSubmitted);
    const auto old_addr = aux.mem->states[0].tex_descs[0][7];
    CHECK(pine.pipe_raster_flush(&pine, false));
    CHECK(pine.pipe_raster(&pine, batched, draw) == fb::FbDev::RasterResult::kSubmitted);
    CHECK(aux.mem->states[0].tex_descs[0][7] == old_addr);
    pixels.back() ^= 0xffu;
    CHECK(pine.pipe_raster(&pine, batched, draw) == fb::FbDev::RasterResult::kSubmitted);
    CHECK(aux.mem->states[1].tex_descs[0][7] != old_addr);
    CHECK(pine.pipe_raster_flush(&pine, false));

    // A private texture token avoids reading the backing bytes on a hit.
    // Sampler changes edit only the new draw's descriptor. A partial upload
    // receives a new token and cannot overwrite a pinned previous generation.
    image.content_version = 42;
    CHECK(pine.pipe_raster(&pine, batched, draw) == fb::FbDev::RasterResult::kSubmitted);
    const auto versioned = aux.mem->states[0].tex_descs[0][7];
    const auto verified = fb::mali::texture_version_hits;
    auto& sampler = batched.tex[gpu::pipe::kStageFs][0].samp;
    sampler.min = abi::PipeFilter::kLinear;
    CHECK(pine.pipe_raster(&pine, batched, draw) == fb::FbDev::RasterResult::kSubmitted);
    CHECK(aux.mem->states[1].tex_descs[0][7] == versioned);
    CHECK(aux.mem->states[0].tex_descs[0][2] != aux.mem->states[1].tex_descs[0][2]);
    CHECK(fb::mali::texture_version_hits == verified + 1);
    pixels[0] ^= 0xff;
    ++image.content_version;
    CHECK(pine.pipe_raster(&pine, batched, draw) == fb::FbDev::RasterResult::kSubmitted);
    CHECK(aux.mem->states[2].tex_descs[0][7] != versioned);
    const auto saved_pa = walk_mali400(dir, abi::le32_to_cpu(versioned) << 8);
    CHECK(saved_pa && abi::rd_le32(reinterpret_cast<const uint8_t*>(uintptr_t(saved_pa))) == 0x12345678u);
    CHECK(pine.pipe_raster_flush(&pine, false));

    // A 256-square mip chain already exceeds a 256 KiB DMA window.
    // Its second level must stay mapped on a version hit.
    {
        namespace M = fb::mali;
        std::vector<uint32_t> source(512 * 512, 0x12345678);
        auto textured = batched;
        auto& t = textured.tex[gpu::pipe::kStageFs][0].tex;
        t.width = t.height = 256;
        t.levels = 2;
        t.max_level = 1;
        t.content_version = 100;
        t.mem = {uintptr_t(source.data()), gpu::pipe::linear_offset(t, t.levels, 0)};
        source[256 * 256] = 0xabcdef01;
        const auto staged = M::staged_bytes;
        for (unsigned i = 0; i < 2; ++i)
            CHECK(pine.pipe_raster(&pine, textured, draw) == fb::FbDev::RasterResult::kSubmitted);
        const auto* desc = aux.mem->states[0].tex_descs[0];
        CHECK(!memcmp(desc, aux.mem->states[1].tex_descs[0], 64));
        const auto level = ((abi::le32_to_cpu(desc[7]) >> 24) | (abi::le32_to_cpu(desc[8]) << 8)) << 6;
        const auto pa = walk_mali400(dir, level);
        CHECK(pa && abi::rd_le32(reinterpret_cast<const uint8_t*>(uintptr_t(pa))) == 0xabcdef01u);
        CHECK(M::staged_bytes == staged);
        CHECK(pine.pipe_raster_flush(&pine, false));

        // Fill every resident bank. One more pinned version must use
        // staging without overwriting any previous one.
        constexpr unsigned versions = sizeof(M::tex_windows) / sizeof(M::tex_windows[0]) + 1;
        t.width = t.height = 512;
        t.levels = 1;
        t.max_level = 0;
        t.mem.size = source.size() * 4u;
        for (unsigned i = 0; i < versions; ++i) {
            ++t.content_version;
            source[0] = 42 + i;
            CHECK(pine.pipe_raster(&pine, textured, draw) == fb::FbDev::RasterResult::kSubmitted);
        }
        CHECK(M::staged_bytes == staged + M::PpAux::kTexMaxBytes);
        for (unsigned i = 0; i < versions; ++i) {
            const auto va = abi::le32_to_cpu(aux.mem->states[i].tex_descs[0][7]) << 8;
            const auto physical = walk_mali400(dir, va);
            CHECK(physical && abi::rd_le32(reinterpret_cast<const uint8_t*>(uintptr_t(physical))) == 42 + i);
        }
        CHECK(pine.pipe_raster_flush(&pine, false));
    }

    // Initialize VertexJob (GP vertex storage) as attach_mali400/verify does
    CHECK(fb::mali::vertex.allocate(fb::mali::device));
    fb::mali::vertex.ready = true;
    // A full draw list can leave its PP reading the first staging set
    // while the next draw uses the other one. Only presentation may flip.
    {
        namespace M = fb::mali;
        auto split = batched;
        // Allocate both stream pages, then run the single simulated PP.
        M::device.cores = 2;
        CHECK(M::frame_map.ensure(M::device));
        M::device.cores = 1;
        // The last 1080p strip overlaps the previous strip by eight
        // rows. A one-row taller desktop also needs a page offset.
        fb::FbDev desktop{};
        desktop.pitch = 7680;
        desktop.width = 1920;
        desktop.height = 1080;
        desktop.fb_dma = 0x42000000;
        desktop.scanout_dma = 0x50000000;
        desktop.scanout_span = 8u << 20;
        constexpr gpu::pipe::Rect window{0, 0, 64, 64};
        // A color-only clear can remain on the GPU until read by the host.
        // A replacement must discard the old region and preserve its margins.
        {
            std::vector<uint32_t> pixels(96 * 64, 0x12345678);
            auto rect = batched;
            auto& c = rect.color[0];
            c.mem = {uintptr_t(pixels.data()), pixels.size() * 4u};
            c.width = 96;
            c.height = 64;
            c.pitch = 96 * 4;
            c.fmt = abi::PipeFmt::kB8G8R8A8Unorm;
            rect.zs = {};
            rect.scissor_en = true;
            rect.scissor = {16, 16, 64, 32};
            rect.blend[0].color_mask = 15;
            gpu::pipe::Clear op{};
            op.mask = abi::kPipeClearColor;
            op.color[0] = op.color[3] = 1;
            CHECK(M::clear(&desktop, rect, op) == M::Result::kSubmitted);
            CHECK(pixels[16 * 96 + 16] == 0x12345678);
            op.color[0] = 0;
            op.color[2] = 1;
            CHECK(M::clear(&desktop, rect, op) == M::Result::kSubmitted);
            CHECK(pixels[16 * 96 + 16] == 0x12345678);
            CHECK(M::resolve(&desktop, c.mem.vram, c.mem.size));
            CHECK(pixels[16 * 96 + 16] == 0xff0000ff && pixels[47 * 96 + 79] == 0xff0000ff);
            CHECK(pixels[16 * 96 + 15] == 0x12345678 && pixels[48 * 96 + 16] == 0x12345678);
            rect.blend[0].color_mask = 7;
            CHECK(M::clear(&desktop, rect, op) == M::Result::kDeclined);
            rect.blend[0].color_mask = 15;
            rect.scissor.w = 63;
            CHECK(M::clear(&desktop, rect, op) == M::Result::kDeclined);
        }
        CHECK(!M::can_seed_frames(desktop, {0, 0, 1920, 1080}));
        for (unsigned h : {1080u, 1081u}) {
            desktop.height = h;
            CHECK(M::can_seed_frames(desktop, window));
            const unsigned before_seed = pp_jobs;
            CHECK(M::seed_frames(&desktop) && pp_jobs == before_seed + 5);
            constexpr unsigned base = M::FrameMap::kDisplayVa;
            const unsigned delta = ((h - 64) * desktop.pitch) % M::kPageBytes;
            CHECK(abi::le32_to_cpu(mmio[(M::kPixel0 + 0x104) / 4]) == base + (2u << 20) + delta);
            CHECK(abi::le32_to_cpu(mmio[(M::kPixel0 + 0x304) / 4]) == base + (4u << 20) + delta);
            CHECK(abi::le32_to_cpu(mmio[(M::kPixel0 + 11 * 4) / 4]) == 63);
            for (unsigned i = 0; i < 3; ++i) CHECK(!walk_mali400(dir, base + (i << 21)));
        }
        ++desktop.pitch;
        CHECK(!M::can_seed_frames(desktop, window));
        --desktop.pitch;
        desktop.height = 255;
        CHECK(!M::can_seed_frames(desktop, window));
        desktop.height = 1080;
        ++desktop.scanout_dma;
        CHECK(!M::can_seed_frames(desktop, window));
        split.color[0].width = split.color[0].height = 64;
        split.color[0].pitch = 256;
        split.color[0].fmt = abi::PipeFmt::kB8G8R8A8Unorm;
        split.vp = {0, 64, 64, -64, 0, 1};
        pine.hw_queue_scanout = [](fb::FbDev*, uint32_t) { CHECK(false); return false; };
        CHECK(pine.pipe_raster(&pine, split, draw) == fb::FbDev::RasterResult::kSubmitted);
        CHECK(M::flush_pass(&pine, false, nullptr));
        CHECK(!M::posted_cores && M::copy_plan.matches({0, 0, 64, 64}));
        // Cross the simple path's index limit in a single textured pass.
        CHECK(pine.pipe_raster(&pine, split, draw) == M::Result::kSubmitted);
        M::vertex.indices = M::VertexJob::kCapacity - 1;
        CHECK(pine.pipe_raster(&pine, split, draw) == M::Result::kSubmitted);
        CHECK(M::vertex.draws == 2 && M::vertex.indices == M::VertexJob::kCapacity + 3);
        const auto* bank = reinterpret_cast<const uint8_t*>(M::vertex.colors);
        for (unsigned i = 0; i < 3; ++i)
            CHECK(abi::rd_le16(bank + 2 * (M::VertexJob::kCapacity + i)) == i);
        M::Commands test_cmd{M::device};
        M::emit_textured(test_cmd, 1, M::pass.batch.clip);
        CHECK(test_cmd.next == 7);
        CHECK(abi::le32_to_cpu(test_cmd.j.plbu[2 * 4]) == M::VertexJob::kColorOut + 2 * M::VertexJob::kCapacity);
        // One code upload per specialization in this submission. Force
        // a rebuild in the same slot to exercise address invalidation.
        const auto* vs = M::vertex.mem->vs;
        CHECK(vs[1].value == vs[10].value);
        for (auto& variant : M::texture_vertex.variants) variant.cached = false;
        CHECK(pine.pipe_raster(&pine, split, draw) == M::Result::kSubmitted);
        CHECK(M::vertex.draws == 3 && vs[19].value != vs[10].value);
        CHECK(M::flush_pass(&pine, false, nullptr));
        // An inset has its own PLBU scissor but GP coordinates must stay
        // relative to the full render target, even across a batch split.
        auto inset = split;
        inset.vp = {24, 48, 16, -16, 0, 1};
        inset.scissor_en = true;
        inset.scissor = {24, 32, 16, 16};
        CHECK(pine.pipe_raster(&pine, split, draw) == M::Result::kSubmitted);
        CHECK(pine.pipe_raster(&pine, inset, draw) == M::Result::kSubmitted);
        CHECK(M::pass.draws == 2 && M::vertex.draws == 2);
        CHECK(M::pass.clips[1].x == 24 && M::pass.clips[1].y == 32);
        CHECK(M::pass.bounds[1].x >= 24 && M::pass.bounds[1].y >= 32);
        CHECK(M::pass.batch.clip.x == 0 && M::pass.batch.clip.y == 0);
        CHECK(M::flush_pass(&pine, false, nullptr));
        CHECK(pine.pipe_raster(&pine, inset, draw) == M::Result::kSubmitted);
        CHECK(M::vertex.draws == 1 && M::pass.batch.clip.w == 64 && M::pass.batch.clip.h == 64);
        CHECK(pine.pipe_raster(&pine, split, draw) == M::Result::kSubmitted);
        CHECK(M::pass.draws == 2 && M::vertex.draws == 2);
        CHECK(M::flush_pass(&pine, false, nullptr));
        // A pass full of long shaders must split even when it has
        // room for more descriptors. The next program starts at zero.
        CHECK(pine.pipe_raster(&pine, split, draw) == M::Result::kSubmitted);
        const unsigned words = M::pass.shader_words;
        CHECK(words && !(words % 16));
        M::pass.shader_words = M::PpAux::kShaderWords;
        CHECK(pine.pipe_raster(&pine, split, draw) == M::Result::kSubmitted);
        CHECK(M::pass.draws == 1 && M::pass.shader_words == words);
        CHECK(M::flush_pass(&pine, false, nullptr));
        auto* original = aux.mem;
        for (unsigned i = 0; i < M::kMaxPpDraws; ++i)
            CHECK(pine.pipe_raster(&pine, split, draw) == fb::FbDev::RasterResult::kSubmitted);
        const auto old = original->states[0].tex_descs[0][7];
        ++split.tex[gpu::pipe::kStageFs][0].tex.content_version;
        pixels.front() ^= 1;
        CHECK(pine.pipe_raster(&pine, split, draw) == fb::FbDev::RasterResult::kSubmitted);
        CHECK(M::posted_cores == 1 && !M::posted_display && M::pass.draws == 1);
        CHECK(aux.mem != original && aux.mem->states[0].tex_descs[0][7] != old);
        CHECK(original->states[0].tex_descs[0][7] == old);
        CHECK(M::resolve(&pine, uintptr_t(pixels.data()), 4) && M::posted_cores);
        // The draw that hit the previous GP limit used CPU vertices.
        CHECK(pine.pipe_raster(&pine, split, draw) == fb::FbDev::RasterResult::kSubmitted);
        // Hold the first PP pending until the GP is kicked. Its directory
        // must resolve the new varying range, leaving the old mapping intact.
        const auto count = gp_vs_jobs;
        const auto earlier = walk_mali400(dir, M::PpAux::kVaryingVa);
        CHECK(M::vertex.draws == 1);
        hold_pp = true;
        mmio[M::kPpInterrupt / 4] = 0;
        mmio[M::kPpControl / 4] = abi::cpu_to_le32(1u << 6);
        CHECK(M::finish_present(&pine, true));
        CHECK(M::vertex.transformed && gp_vs_jobs == count + 1);
        const uint32_t gp_dir = aux.table_pa + offsetof(M::PpAux::Memory, gp_directory);
        CHECK(walk_mali400(gp_dir, M::PpAux::kVaryingVa) == uintptr_t(aux.varyings));
        CHECK(earlier && earlier != uintptr_t(aux.varyings));
        CHECK(!walk_mali400(gp_dir, M::FrameMap::kDisplayVa));
        CHECK(M::resolve(&pine, uintptr_t(private_rt.data()), 4));
        CHECK(!M::vertex.transformed && gp_vs_jobs == count + 1);
        CHECK(!M::posted_cores && !M::pass.draws && !pine.pipe_finish_present);

        // A previous frame's writeback may still be targeting scanout.
        // Its mapping belongs to the PP alone until both engines retire.
        pine.pitch = 256;
        pine.height = 64;
        constexpr auto scan = M::FrameMap::kDisplayVa;
        M::frame_map.map(scan, 0x200000, pine.pitch * pine.height, 5);
        M::Mali400::Batch pending{M::device, true, 1};
        CHECK(M::post_pixels(&pine, pending, true, split.color[0].mem, {}));
        CHECK(M::posted_display && M::posted_cores == 1 && !pending.pending_pp);
        CHECK(pine.pipe_raster(&pine, split, draw) == fb::FbDev::RasterResult::kSubmitted);
        CHECK(M::vertex.draws == 1 && walk_mali400(dir, scan) == 0x200000);
        // The same GPU position address must resolve to different storage
        // for the pending PP and the next GP, just like the varyings.
        const auto pos = abi::le32_to_cpu(M::vertex.outputs(0)[0]);
        CHECK(pos == aux.va(aux.mem->positions));
        CHECK(walk_mali400(dir, pos) == uintptr_t(M::spare.mem->positions));
        CHECK(walk_mali400(dir, pos) != uintptr_t(aux.mem->positions));
        hold_pp = true;
        mmio[M::kPpInterrupt / 4] = 0;
        mmio[M::kPpControl / 4] = abi::cpu_to_le32(1u << 6);
        CHECK(M::finish_present(&pine, true));
        CHECK(M::vertex.transformed && gp_vs_jobs == count + 2);
        const uint32_t next_dir = aux.table_pa + offsetof(M::PpAux::Memory, gp_directory);
        CHECK(!walk_mali400(next_dir, scan));
        CHECK(walk_mali400(next_dir, pos) == uintptr_t(aux.mem->positions));
        CHECK(walk_mali400(dir, pos) == uintptr_t(aux.mem->positions));
        // Changing a window origin must not modify the original coordinates.
        auto* coords = aux.mem->positions[0];
        coords[0] = abi::cpu_to_le32(M::bits(24));
        coords[1] = abi::cpu_to_le32(M::bits(48));
        M::Commands shifted{M::device};
        M::emit_textured(shifted, 0, {16, 32, 32, 32});
        CHECK(abi::le32_to_cpu(M::vertex.positions[0][0]) == M::bits(8));
        CHECK(abi::le32_to_cpu(M::vertex.positions[0][1]) == M::bits(16));
        CHECK(abi::le32_to_cpu(coords[0]) == M::bits(24) && abi::le32_to_cpu(coords[1]) == M::bits(48));
        CHECK(!M::posted_cores && !walk_mali400(dir, scan));
        CHECK(pine.pipe_raster_flush(&pine, false) && gp_vs_jobs == count + 2);
        pine.pitch = pine.height = 0;
        pine.hw_queue_scanout = nullptr;
    }

    gpu::sw::sw_shader_destroy(sw_vs);
    gpu::sw::sw_shader_destroy(sw_fs);

    // ---- Full GPU pipe_draw (GP Vertex + PLBU + Programmable PP Fragment) & pipe_clear ----

    // The specialized fragment program keeps color but drops UV. An
    // integer attribute is only supported when no emitted GP code reads it.
    {
        auto selected = st;
        selected.attrib[1].fmt = abi::PipeFmt::kR32Uint;
        gpu::sw::RasterBatch batch;
        batch.selected = 1;
        batch.selection[0] = 1;
        CompiledFragment program{};
        program.varying_count = 1;
        auto& tv = fb::mali::texture_vertex;
        CHECK(tv.prepare(selected, draw, program, batch));
        CHECK(tv.variants[tv.active[0]].used_inputs == 5);
        batch.selection[0] = 0;
        CHECK(!tv.prepare(selected, draw, program, batch));
        batch.selection[0] = 2;
        CHECK(!tv.prepare(selected, draw, program, batch));
        selected.attrib[1].fmt = abi::PipeFmt::kR32G32Float;
        batch.selection[0] = 0;
        CHECK(tv.prepare(selected, draw, program, batch));
        CHECK(tv.in.data[6] == 0 && tv.in.data[7] == 1);
        selected.scissor_en = true;
        selected.scissor = {0, 0, 4, 4};
        CHECK(tv.prepare(selected, draw, program, batch) && batch.vertices.empty());
        selected.scissor = {8, 8, 8, 8};
        CHECK(tv.prepare(selected, draw, program, batch) && batch.vertices.size() == 3);
    }
    {
        auto& job = fb::mali::vertex;
        static fb::gp::Compiler compiler;
        compiler.nwords = 1024;
        compiler.program.count = 512;
        for (unsigned i = 0; i < 16; ++i) {
            CHECK(job.fits(compiler));
            job.append(compiler.program, compiler.words, compiler.nwords, nullptr, 1, 3);
        }
        CHECK(!job.fits(compiler));
        job.clear();
        compiler.nwords = 5;
        compiler.program.count = 7;
        for (unsigned i = 0; i < fb::mali::VertexJob::kDraws; ++i) {
            CHECK(job.fits(compiler));
            job.append(compiler.program, compiler.words, compiler.nwords, nullptr, 1, 3);
            CHECK(job.used == (i + 1) * 48);
        }
        CHECK(!job.fits(compiler));
        job.clear();
        CHECK(!job.used && job.fits(compiler));
    }
    display.pipe_2d_pitch = 64u;
    display.pipe_tex_linear = true;
    display.pipe_write = fb::mali::mali_pipe_write;
    display.pipe_copy = fb::mali::mali_pipe_copy;
    display.hw_sys_take = fb::mali::mali_sys_take;
    display.hw_sys_give = fb::mali::mali_sys_give;
    display.hw_sys_cpu = fb::mali::mali_sys_cpu;
    display.sys_reach = fb::mali::Mali400::kSysSpan;
    CHECK(display.pipe_2d_pitch == 64u && display.pipe_tex_linear && display.pipe_write != nullptr);

    abi::PipeCaps caps{};
    fb::mali::mali_pipe_caps(&display, caps);
    CHECK(caps.level == uint32_t(abi::PipeLevel::kSm2));
    CHECK((caps.features & (abi::kPipeFeatHw | abi::kPipeFeatVertexHw | abi::kPipeFeatNpot)) ==
          (abi::kPipeFeatHw | abi::kPipeFeatVertexHw | abi::kPipeFeatNpot));
    CHECK(caps.max_fs_units == fb::pp::kMaxTextures && caps.max_varyings == fb::pp::kMaxVaryings);
    CHECK((fb::mali::mali_pipe_fmt_caps(&display, abi::PipeFmt::kR8G8B8A8Unorm) &
           (abi::kFmtCapRender | abi::kFmtCapBlend | abi::kFmtCapFilter)) ==
          (abi::kFmtCapRender | abi::kFmtCapBlend | abi::kFmtCapFilter));

    // Allocate RT, VB, and Texture via hw_sys_take (matching gpu-srv hw_mode addressing!)
    uint64_t rt_off = 0, vb_off = 0, tex_off = 0;
    uint8_t *rt_cpu = nullptr, *vb_cpu = nullptr, *tex_cpu = nullptr;
    CHECK(fb::mali::mali_sys_take(&display, 32u * 32u * 4u, rt_off, rt_cpu));
    CHECK(fb::mali::mali_sys_take(&display, sizeof(verts), vb_off, vb_cpu));
    CHECK(fb::mali::mali_sys_take(&display, 16u * 16u * 4u, tex_off, tex_cpu));
    CHECK(fb::mali::mali_pipe_write(&display, vb_off, verts, sizeof(verts)));
    CHECK(fb::mali::mali_pipe_write(&display, tex_off, tex_buf.data(), uint32_t(tex_buf.size() * 4u)));
    CHECK(fb::mali::mali_sys_cpu(&display, rt_off, 32u * 32u * 4u) == rt_cpu);

    // Create both VS and FS through pp_shader_create
    gpu::pipe::Shader* hw_vs = fb::mali::pp_shader_create(&display, vs);
    gpu::pipe::Shader* hw_fs = fb::mali::pp_shader_create(&display, fs);
    CHECK(hw_vs != nullptr && hw_fs != nullptr);

    gpu::pipe::State pst = st;
    pst.color[0].mem = {rt_off, 32u * 32u * 4u};
    pst.color[0].pitch = 128u;
    pst.vb[0] = {{vb_off, sizeof(verts)}, sizeof(Vert)};
    pst.tex[gpu::pipe::kStageFs][0].tex.mem = {tex_off, 16u * 16u * 4u};
    pst.vs = hw_vs;
    pst.fs = hw_fs;

    // 1. Hardware pipe_clear (PP clear job)
    const uint32_t pp_before_clear = pp_jobs;
    gpu::pipe::Clear cl{};
    cl.mask = abi::kPipeClearColor;
    cl.color[0] = 0.25f; cl.color[1] = 0.5f; cl.color[2] = 0.75f; cl.color[3] = 1.0f;
    CHECK(fb::mali::mali_pipe_clear(&display, pst, cl));
    CHECK(pp_jobs == pp_before_clear + 1u);

    // 2. Unsupported state must cleanly decline with pipe_reason
    gpu::pipe::State bad_st = pst;
    bad_st.ds.stencil = true;
    display.pipe_reason = nullptr;
    CHECK(!fb::mali::mali_pipe_draw_supported(&display, bad_st, draw));
    CHECK(display.pipe_reason != nullptr);

    // 3. Full GPU GP (Vertex) + PLBU + PP (Programmable Textured/Blended Fragment) pipe_draw
    CHECK(fb::mali::mali_pipe_draw_supported(&display, pst, draw));
    const uint32_t gp_vs_before = gp_vs_jobs;
    const uint32_t gp_plbu_before = gp_plbu_jobs;
    const uint32_t pp_before = pp_jobs;
    const uint64_t vdraws_before = fb::mali::vertex_draws;
    CHECK(fb::mali::mali_pipe_draw(&display, pst, draw));
    CHECK(gp_vs_jobs == gp_vs_before + 1u);     // GPU GP vertex shader executed!
    CHECK(gp_plbu_jobs == gp_plbu_before + 1u); // GPU PLBU tile binning executed!
    CHECK(pp_jobs == pp_before + 1u);           // GPU PP fragment shader executed!
    CHECK(fb::mali::vertex_draws == vdraws_before + 1u);
    CHECK(fb::mali::pipe_draws == 1u);
    CHECK(last_gp_vs_start != 0u && last_gp_vs_end > last_gp_vs_start);
    CHECK(walk_mali400(dir, last_gp_vs_start) != 0u);
    // Position plus two interleaved outputs. A hardcoded one-varying
    // command leaves stale texture coordinates in multi-output shaders.
    CHECK(((abi::le32_to_cpu(fb::mali::vertex.mem->vs[3].value) >> 8) & 255u) == 2u);
    // Verify GP output descriptors wrote 2 interleaved varyings (stride = 32B) to PpAux::kVaryingVa
    CHECK(abi::le32_to_cpu(fb::mali::vertex.outputs(0)[0]) == fb::mali::VertexJob::kPosition);
    CHECK(abi::le32_to_cpu(fb::mali::vertex.outputs(0)[2]) == fb::mali::PpAux::kVaryingVa);
    CHECK(abi::le32_to_cpu(fb::mali::vertex.outputs(0)[3]) == ((32u << 11) | 3u));
    CHECK(abi::le32_to_cpu(fb::mali::vertex.outputs(0)[4]) == fb::mali::PpAux::kVaryingVa + 16u);
    CHECK(abi::le32_to_cpu(fb::mali::vertex.outputs(0)[5]) == ((32u << 11) | 3u));

    // 4. Zero-varying solid-color 2D-style GPU GP+PP pipe_draw
    Module solid_vs, solid_fs;
    solid_vs.stage = Stage::kVertex;
    solid_vs.emit(Op::kMov, odst(solid_vs.output(Sem::kPosition)), isrc(solid_vs.input(Sem::kGeneric, 0)));
    solid_fs.stage = Stage::kFragment;
    solid_fs.emit(Op::kMov, odst(solid_fs.output(Sem::kColor)), msrc(solid_fs.imm_f(1.0f, 0.0f, 0.0f, 1.0f)));
    gpu::pipe::Shader* hw_svs = fb::mali::pp_shader_create(&display, solid_vs);
    gpu::pipe::Shader* hw_sfs = fb::mali::pp_shader_create(&display, solid_fs);
    CHECK(hw_svs != nullptr && hw_sfs != nullptr);
    gpu::pipe::State sst = pst;
    sst.vs_ir = &solid_vs; sst.fs_ir = &solid_fs;
    sst.vs = hw_svs; sst.fs = hw_sfs;
    sst.nattrib = 1u;
    sst.blend[0].enable = false;
    CHECK(fb::mali::mali_pipe_draw(&display, sst, draw));
    CHECK(gp_vs_jobs == gp_vs_before + 2u);
    CHECK(fb::mali::pipe_draws == 2u);

    fb::mali::pp_shader_destroy(&display, hw_svs);
    fb::mali::pp_shader_destroy(&display, hw_sfs);
    fb::mali::pp_shader_destroy(&display, hw_vs);
    fb::mali::pp_shader_destroy(&display, hw_fs);
    fb::mali::mali_sys_give(&display, tex_off);
    fb::mali::mali_sys_give(&display, vb_off);
    fb::mali::mali_sys_give(&display, rt_off);
    CHECK(display.sys_used == 0u);
}

} // namespace

int main() {
    test_fp16();
    test_pp_vliw_bit_exact();
    test_long_fragment();
    test_sample_scale();
    test_pp_gamma();
    test_pp_conditional_discard();
    test_pp_texture_units();
    test_pp_pressure();
    test_pp_ir_lowering();
    test_render_state_and_texture_desc();
    test_window_frames();
    test_mock_gp_pp_submission();
    return fake::result("mali-400 pp");
}
