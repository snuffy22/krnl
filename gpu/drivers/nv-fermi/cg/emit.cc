// SM20 code emission: register / branch fixups, shader program header and the compiler entry point
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nv-fermi/cg/lir.h"

namespace fb::nvf {

using gpu::shader::Sem;
using gpu::shader::Stage;

// nvc0_shader_input_address / nvc0_shader_output_address (nvc0_program.c), NVC0LoweringPass::getSVAddress
uint32_t sm20_attr_addr(Stage stage, bool output, Sem sem, uint8_t index) {
    const bool vp_in = stage == Stage::kVertex && !output;
    const bool fp_in = stage == Stage::kFragment && !output;
    if (stage == Stage::kFragment && output) return ~0u;
    switch (sem) {
    case Sem::kGeneric: return index < 32 ? 0x080 + 0x10u * index : ~0u;
    case Sem::kVertexId: return vp_in && !index ? 0x2fc : ~0u;
    case Sem::kInstanceId: return vp_in && !index ? 0x2f8 : ~0u;
    default: break;
    }
    if (vp_in) return ~0u;
    switch (sem) {
    case Sem::kPosition: return !fp_in && !index ? 0x070 : ~0u;
    case Sem::kPointSize: return !fp_in && !index ? 0x06c : ~0u;
    case Sem::kColor: return index < 2 ? 0x280 + 0x10u * index : ~0u;
    case Sem::kBackColor: return !fp_in && index < 2 ? 0x2a0 + 0x10u * index : ~0u;
    case Sem::kClipDist: return !fp_in && index < 2 ? 0x2c0 + 0x10u * index : ~0u;
    case Sem::kFog: return !index ? 0x2e8 : ~0u;
    case Sem::kTexCoord: return index < 8 ? 0x300 + 0x10u * index : ~0u;
    case Sem::kFragCoord: return fp_in && !index ? 0x070 : ~0u;
    case Sem::kFrontFace: return fp_in && !index ? 0x3fc : ~0u;
    case Sem::kPointCoord: return fp_in && !index ? 0x2e0 : ~0u;
    default: return ~0u;
    }
}

namespace cg {

// nvc0_vtgp_gen_header / nvc0_fp_gen_header (nvc0_program.c)
void build_sph(const SphDesc& d, uint32_t (&h)[kSphWords]) {
    for (uint32_t& w : h) w = 0;
    if (d.stage == Stage::kVertex) {
        h[0] = 0x20061 | (1 << 10);
        h[4] = 0xff000;
        for (unsigned a = 0; a < kAttrWords; ++a) {
            if (d.in[a]) h[5 + a / 32] |= 1u << (a % 32);
            if (d.out[a] && a >= 0x10) h[13 + (a - 0x10) / 32] |= 1u << ((a - 0x10) % 32);
        }
    } else {
        h[0] = 0x20062 | (5 << 10) | (d.kills ? 0x8000 : 0) | (d.broadcast ? 0x4000 : 0);
        h[5] = 0x80000000;
        for (unsigned a = 0; a < kAttrWords; ++a) {
            if (!d.in[a]) continue;
            if (a >= 0x060 / 4 && a <= 0x07c / 4) {
                h[5] |= 1u << (24 + a - 0x060 / 4);
            } else if (a >= 0x2c0 / 4 && a <= 0x2fc / 4) {
                h[14] |= (1u << (a - 0x280 / 4)) & 0x07ff0000;
            } else if (a >= 0x040 / 4 && a <= 0x380 / 4) {
                const unsigned b = a * 2 - (a >= 0x300 / 4 ? 32 : 0);
                h[4 + b / 32] |= uint32_t(d.in[a]) << (b % 32);
            }
        }
        for (unsigned rt = 0; rt < 8; ++rt)
            if (d.color_rts & (1u << rt)) h[18] |= 0xfu << (4 * rt);
        if (!d.color_rts && !d.depth) h[18] |= 0xf;
        if (d.depth) h[19] |= 0x2;
    }
    if (d.local_bytes) {
        h[0] |= 1u << 26;
        h[1] |= (d.local_bytes + 15) & ~15u;
    }
}

const char* encode(const Lir& L, const Vec<uint8_t>& phys, Vec<uint32_t>& out, uint32_t& insns) {
    Vec<uint32_t> addr;
    if (!addr.resize(L.labels)) return "out of memory";
    uint32_t pc = 0;
    for (const LInst& in : L.code) {
        if (in.kind == Kind::kLabel) addr[in.target] = pc;
        else pc += 8;
    }
    insns = pc / 8;
    pc = 0;
    for (const LInst& in : L.code) {
        if (in.kind == Kind::kLabel) continue;
        Insn w = in.bits;
        for (unsigned s = 0; s < kSlots; ++s) {
            const Ref r = in.slot[s];
            if (r.v == kNoV) continue;
            const uint32_t p = phys[r.v] + r.sub;
            if (p > 62) return "internal: register out of range";
            w = (w & ~(Insn{63} << kSlotPos[s])) | Insn{p} << kSlotPos[s];
        }
        if (in.kind == Kind::kBra || in.kind == Kind::kSsy || in.kind == Kind::kPbk || in.kind == Kind::kPcnt) {
            const int32_t rel = static_cast<int32_t>(addr[in.target] - (pc + 8));
            w = (w & ~(Insn{0xffffff} << 26)) | Insn{uint32_t(rel) & 0xffffffu} << 26;
        }
        if (!out.push(static_cast<uint32_t>(w)) || !out.push(static_cast<uint32_t>(w >> 32))) return "out of memory";
        pc += 8;
    }
    return nullptr;
}

} // namespace cg

bool sm20_compile(const gpu::shader::Module& m, const Sm20Options& o, Sm20Program& p, const char** err) {
    auto fail = [&](const char* e) {
        if (err) *err = e;
        return false;
    };
    p = Sm20Program{};
    cg::Lir L;
    cg::SphDesc sph;
    if (!sph.in.resize(cg::kAttrWords) || !sph.out.resize(cg::kAttrWords)) return fail("out of memory");
    for (size_t i = 0; i < cg::kAttrWords; ++i) sph.in[i] = sph.out[i] = 0;
    const char* e = cg::select(m, o, L, p, sph);
    cg::Vec<uint8_t> phys;
    if (!e) e = cg::allocate(L, o.max_gprs, phys, p.gprs, p.spills);
    if (!e) {
        p.local_bytes = (L.local_bytes + 15) & ~15u;
        if (p.local_bytes > o.max_local_bytes) e = "local memory (temp arrays and spills) exceeds max_local_bytes";
    }
    if (!e) {
        sph.local_bytes = p.local_bytes;
        uint32_t h[kSphWords];
        cg::build_sph(sph, h);
        if (!p.code.append(h, kSphWords)) e = "out of memory";
    }
    if (!e) e = cg::encode(L, phys, p.code, p.insns);
    if (e) {
        p.code.clear();
        return fail(e);
    }
    if (err) *err = nullptr;
    return true;
}

} // namespace fb::nvf
