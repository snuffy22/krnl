// Intel shader compiler driver: selection, register allocation, scoreboard, encoding
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/intel-xe/eu/isel.h"

namespace fb::xe::eu {

namespace {

// Wa_14013745556: the EOT instruction always carries @1; its SBID waits move to a SYNC.NOP
// (fs_generator::generate_code).
const char* eot_swsb(gpu::Vec<Inst>& prog) {
    for (size_t k = 0; k < prog.size(); ++k) {
        if (!prog[k].eot) continue;
        Swsb& s = prog[k].swsb;
        const uint8_t wait = s.mode & (kSbidSrc | kSbidDst);
        if (wait) {
            Inst n;
            n.op = Op::kSync, n.cmod = kSyncNop, n.exec = 1, n.nomask = true;
            n.dst = null_reg(Type::kUB), n.src[0] = null_reg(Type::kUB);
            n.swsb.regdist = s.regdist, n.swsb.sbid = s.sbid, n.swsb.mode = wait;
            s.mode &= kSbidSet;
            if (!s.mode) s.sbid = 0;
            gpu::Vec<Inst> out;
            if (!out.reserve(prog.size() + 1)) return "out of memory";
            for (size_t j = 0; j < prog.size(); ++j) {
                if (j == k) out.push(n);
                out.push(prog[j]);
            }
            prog = static_cast<gpu::Vec<Inst>&&>(out);
            ++k;
        }
        prog[k].swsb.regdist = 1;
    }
    return nullptr;
}

} // namespace

namespace cg {

// Tries the code that runs fastest first and settles for less when registers run out.
const char* compile_width(const gpu::shader::Module& m, const CgOptions& o, uint32_t simd, Program& p, gpu::Vec<Inst>* list,
                          bool spill) {
    const char* e = nullptr;
    const Gen& g = o.gen ? *o.gen : gfx12();
    if (g.verx10 != 125 && g.verx10 != 120 && g.verx10 != 90 && g.verx10 != 75 && g.verx10 != 70 && g.verx10 != 60)
        return "no code generation for this hardware generation";
    gpu::Vec<Inst> prog;
    CgOptions opt = o;
    const bool gs6 = g.verx10 < 70 && m.stage == gpu::shader::Stage::kGeometry;
    const bool compute = m.stage == gpu::shader::Stage::kCompute;
    const uint32_t sets = compute ? cs_sets(m, o, simd) : 1;
    gpu::shader::Module looped, steps, dbl, split;
    const bool doubles = g.has(Type::kDF) && gpu::shader::double_ops(m);
    if (doubles && !gpu::shader::lower_doubles(m, native_doubles(g), dbl, false, start_error(g))) return "out of memory";
    if (gs6) {
        const bool loop = m.gs_invocations > 1; // the hardware has no instances
        if (const char* bad = loop ? gpu::shader::lower_gs_invocations(m, looped) : nullptr) return bad;
        if (const char* bad = lower_gs6(loop ? looped : m, o, steps)) return bad;
    }
    if (sets > 1) {
        const bool partial = m.local_size[0] * m.local_size[1] * m.local_size[2] % (simd * sets);
        if (const char* bad = gpu::shader::lower_cs_sets(m, sets, partial, split)) return bad;
    }
    uint32_t effort = o.optimize ? 2 : 0; // 2: scheduled, 1: message results used in place, 0: spilling
    uint32_t pushed = ~0u;
    for (;;) {
        p = Program{};
        p.stage = m.stage;
        Isel is(gs6 ? steps : doubles ? dbl : sets > 1 ? split : m, opt, g, simd, p);
        e = is.run();
        uint32_t hi = kGrfs;
        if (o.max_grfs && is.payload_end + o.max_grfs < hi) hi = is.payload_end + o.max_grfs;
        if (!e && o.optimize) e = optimize(is.code, is.regs, is.payload_end, simd, effort > 0, g);
        if (!e) e = lower_constants(is.code, is.regs);
        if (!e && effort == 2) e = schedule(is.code, is.regs, is.payload_end, hi * 3 / 4, g);
        if (!e) e = allocate(is.code, is.regs, is.payload_end, hi, spill && !effort, p.scratch, p.spilled, g);
        if (p.gs_dual && (e == kNoRoom || (e == kPressure && effort < 2))) { // one primitive instead of two before spilling
            opt.gs_single = true, effort = o.optimize ? 2 : 0;
            continue;
        }
        if (e == kPressure && effort) {
            --effort;
            continue;
        }
        if (e == kNoRoom && p.push_regs && p.push_regs < pushed) { // fewer push constants leave more registers
            opt.max_push_regs = p.push_regs / 2, pushed = p.push_regs;
            continue;
        }
        if (!e && !prog.reserve(is.code.size() + 1)) e = "out of memory";
        p.denormals = doubles && native_doubles(g);
        const uint32_t keep = (p.denormals && m.stage != gpu::shader::Stage::kFragment ? kDoubleDenormals : 0) | (is.halves ? kHalfDenormals : 0);
        if (!e && keep) prog.push(keep_denormals(keep));
        if (!e)
            for (const VInst& v : is.code) prog.push(v.i);
        break;
    }
    if (!e && g.verx10 < 70 && p.scratch && compute) e = cs6_scratch(prog, 1 + p.push_regs);
    if (!e) e = legalize(prog, g);
    if (!e) e = lower_scoreboard(prog, g);
    if (!e && g.swsb != SwsbModel::kNone) e = eot_swsb(prog);
    if (!e) e = assemble(prog, p.code, g);
    if (e) return e;
    if (list) *list = static_cast<gpu::Vec<Inst>&&>(prog);
    p.grfs = kGrfs;
    p.insts = static_cast<uint32_t>(p.code.size() / 4);
    return nullptr;
}

// Appends the 16 pixel version of a fragment program, which shares all other state with the 8 pixel one.
static const char* add_simd16(const gpu::shader::Module& m, const CgOptions& o, Program& p) {
    if (p.dual_source) return nullptr;
    CgOptions opt = o;
    opt.max_push_regs = p.push_regs;
    Program w;
    if (compile_width(m, opt, 16, w, nullptr, false) || w.push_regs != p.push_regs) return nullptr;
    while (p.code.size() % 16) p.code.push(0); // kernel start pointers are 64 byte aligned
    p.simd16 = static_cast<uint32_t>(p.code.size() * 4), p.grf_start16 = w.grf_start;
    p.insts += w.insts;
    if (w.scratch > p.scratch) p.scratch = w.scratch;
    return p.code.append(w.code.data(), w.code.size()) && !p.code.failed() ? nullptr : "out of memory";
}

// 16 channels where a workgroup fills them and the registers suffice, else 8 as long as it has threads enough
static const char* compile_compute(const gpu::shader::Module& m, const CgOptions& o, Program& p) {
    const uint64_t n = uint64_t{m.local_size[0]} * m.local_size[1] * m.local_size[2];
    const bool fits8 = n <= 8 * max_cs_threads(o);
    if (n > 8 && fits8 && o.simd16 && !compile_width(m, o, 16, p, nullptr, false)) return nullptr;
    return compile_width(m, o, fits8 ? 8 : 16, p, nullptr);
}

static const char* compile_fragment(const gpu::shader::Module& m, const CgOptions& o, Program& p) {
    if (o.gen && o.gen->verx10 < 70) // where sample masks need 16 channels
        for (const gpu::shader::Io& x : m.outputs)
            if (x.sem == gpu::shader::Sem::kSampleMask) {
                const char* e = compile_width(m, o, 16, p, nullptr);
                return p.simd = 16, e;
            }
    const char* e = compile_width(m, o, 8, p, nullptr);
    return e || !o.simd16 ? e : add_simd16(m, o, p);
}

// Both doubles of a register side by side run fastest. Beyond kMaxInsts one after the other is better: 40 percent less code
// and a quarter of the time to compile for 13 to 35 percent more instructions executed (docs/intel-xe.md). No compact_temps():
// every value in a register of its own is what the passes here want.
const char* integer_doubles(const gpu::shader::Module& m, gpu::shader::Module& out) {
    constexpr size_t kMaxInsts = 4096;
    const bool ok = gpu::shader::lower_doubles(m, 0, out) && (out.code.size() <= kMaxInsts || gpu::shader::lower_doubles(m, 0, out, true));
    return ok ? nullptr : "out of memory";
}

} // namespace cg

bool compile(const gpu::shader::Module& in, const CgOptions& o, Program& p, const char** err) {
    gpu::shader::Module low;
    const bool doubles = gpu::shader::double_ops(in) && !(o.gen ? *o.gen : gfx12()).has(Type::kDF);
    const gpu::shader::Module& m = doubles ? low : in;
    const char* e = doubles ? cg::integer_doubles(in, low) : nullptr;
    if (!e)
        e = m.stage == gpu::shader::Stage::kCompute    ? cg::compile_compute(m, o, p)
            : m.stage == gpu::shader::Stage::kFragment ? cg::compile_fragment(m, o, p)
                                                       : cg::compile_width(m, o, 8, p, nullptr);
    if (e && err) *err = e;
    return !e;
}

} // namespace fb::xe::eu
