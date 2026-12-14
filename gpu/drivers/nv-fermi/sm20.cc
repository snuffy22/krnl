// NVIDIA Fermi (SM20) program headers and built-in fixed-function shaders
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "sm20.h"

namespace fb::nvf {

void CodeBuf::word(uint32_t v) {
    if (n_ >= cap_) {
        ok_ = false;
        return;
    }
    w_[n_++] = v;
}

void CodeBuf::put(Insn i) {
    if (i == kBadInsn) ok_ = false;
    word(static_cast<uint32_t>(i));
    word(static_cast<uint32_t>(i >> 32));
}

namespace {

inline constexpr size_t kMaxGeneric = 32; // a[0x80..0x27f]

constexpr uint16_t generic(unsigned slot, unsigned comp = 0) { return 0x80 + slot * 16 + comp * 4; }

void set_bit(Sph& h, unsigned base_word, unsigned bit) { h.w[base_word + bit / 32] |= 1u << (bit % 32); }

} // namespace

// nvc0_vp_gen_header (nvc0_program.c:284) + nvc0_vtgp_gen_header (:217)
bool sph_vp(Sph& h, const VpIo& io) {
    if (io.attr_in.n > kMaxGeneric || io.var_out.n > kMaxGeneric) return false;
    h = {};
    h.w[0] = 0x20061 | (1 << 10);
    h.w[4] = 0xff000;
    for (size_t i = 0; i < io.attr_in.n; ++i)
        for (unsigned c = 0; c < 4; ++c)
            if (io.attr_in.p[i] & (1u << c)) set_bit(h, 5, generic(i, c) / 4);
    for (unsigned c = 0; io.pos_out && c < 4; ++c) set_bit(h, 13, (0x70 + c * 4) / 4 - 0x10);
    for (size_t i = 0; i < io.var_out.n; ++i)
        for (unsigned c = 0; c < 4; ++c)
            if (io.var_out.p[i] & (1u << c)) set_bit(h, 13, generic(i, c) / 4 - 0x10);
    return true;
}

// nvc0_fp_gen_header (nvc0_program.c:438)
bool sph_fp(Sph& h, const FpIo& io) {
    if (io.var_in.n > kMaxGeneric) return false;
    h = {};
    h.w[0] = 0x20062 | (5 << 10) | (io.kills ? 0x8000 : 0) | (io.broadcast ? 0x4000 : 0);
    h.w[5] = 0x80000000 | (io.pos_z ? 1u << 30 : 0);
    if (io.depth_out) h.w[19] |= 0x2;
    for (size_t i = 0; i < io.var_in.n; ++i)
        for (unsigned c = 0; c < 4; ++c)
            if (io.var_in.p[i].mask & (1u << c)) {
                const unsigned a = generic(i, c) / 4 * 2;
                h.w[4 + a / 32] |= uint32_t(io.var_in.p[i].mode) << (a % 32);
            }
    for (unsigned rt = 0; rt < 8; ++rt)
        if (io.color_rts & (1u << rt)) h.w[18] |= 0xfu << (4 * rt);
    if (!io.color_rts && !io.depth_out) h.w[18] |= 0xf;
    return true;
}

namespace {

// Bump allocator with vector alignment (64/128-bit register tuples must be aligned)
class Regs {
public:
    explicit constexpr Regs(uint8_t first) : next_(first) {}
    [[nodiscard]] Reg take(unsigned n) {
        const unsigned a = n > 2 ? 4 : n;
        next_ = static_cast<uint8_t>((next_ + a - 1) / a * a);
        const Reg r{next_};
        next_ = static_cast<uint8_t>(next_ + n);
        return r;
    }
    [[nodiscard]] uint8_t count() const { return next_ < 4 ? 4 : next_; }
    [[nodiscard]] bool ok() const { return next_ <= RZ.n; }

private:
    uint8_t next_;
};

constexpr CBuf c0(uint16_t off) { return CBuf{cb::kBank, off}; }

// Header goes first; code follows at +0x50, both copied as one block to SP_START_ID
class Program {
public:
    Program(uint32_t* out, size_t cap) : buf_(out, cap) {
        for (size_t i = 0; i < kSphWords; ++i) buf_.word(0);
    }
    Program& operator<<(Insn i) {
        buf_.put(i);
        return *this;
    }
    [[nodiscard]] Built finish(uint32_t* out, const Sph& h, const Regs& r) {
        buf_.put(exit());
        if (!buf_.ok() || !r.ok()) return {};
        for (size_t i = 0; i < kSphWords; ++i) out[i] = h.w[i];
        return {buf_.size(), r.count()};
    }

private:
    CodeBuf buf_;
};

void vec_copy(Program& p, Reg tmp, uint16_t in, uint16_t out, unsigned comps) {
    p << ald(tmp, in, comps) << ast(out, tmp, comps);
}

// result = combine(prev, tex) per GL texture environment, written to prev
void tex_env(Program& p, TexEnv env, Reg prev, Reg t, Reg tmp) {
    for (unsigned c = 0; c < 4; ++c) {
        const Reg d = prev + c;
        const bool alpha = c == 3;
        switch (env) {
        case TexEnv::kModulate:
            p << fmul(d, d, t + c);
            break;
        case TexEnv::kModulate2x:
            p << fmul(d, d, t + c);
            if (!alpha) p << fmul(d, d, fimm(2.0f), Mod::kSat);
            break;
        case TexEnv::kAdd:
            p << (alpha ? fmul(d, d, t + c) : fadd(d, d, t + c, Mod::kSat));
            break;
        case TexEnv::kReplace:
            p << mov(d, t + c);
            break;
        case TexEnv::kDecal: // rgb = prev + t.a * (t - prev), alpha = prev.a
            if (!alpha) p << fadd(tmp, t + c, d, Mod::kNegB) << ffma(d, tmp, t + 3, d);
            break;
        }
    }
}

} // namespace

// clip = ((pos.xyz * scale + offset) * w, w) with w = 1 / rhw; viewport maps NDC to window
Built nvf_build_vp(uint32_t* out, size_t cap, const VpDesc& d) {
    if (d.texcoords > 2) return {};
    Program p(out, cap);
    Regs    r(0);
    const Reg pos = r.take(4);
    const Reg w   = pos + 3;
    p << ald(pos, generic(kAttrPos), 4) << mufu(Mufu::kRcp, w, w);
    for (unsigned c = 0; c < 3; ++c)
        p << fmul(pos + c, pos + c, c0(cb::kVpScale + c * 4)) << fadd(pos + c, pos + c, c0(cb::kVpOffset + c * 4))
          << fmul(pos + c, pos + c, w);
    p << ast(0x70, pos, 4);

    uint8_t attr[5] = {0xf, 0xf, 0, 0, 0};
    uint8_t vout[4] = {0xf, 0, 0, 0};
    vec_copy(p, r.take(4), generic(kAttrColor0), generic(kVarColor0), 4);
    if (d.color1) {
        vec_copy(p, r.take(4), generic(kAttrColor1), generic(kVarColor1), 4);
        attr[kAttrColor1] = vout[kVarColor1] = 0xf;
    }
    for (unsigned t = 0; t < d.texcoords; ++t) {
        vec_copy(p, r.take(2), generic(kAttrTex0 + t), generic(kVarTex0 + t), 2);
        attr[kAttrTex0 + t] = vout[kVarTex0 + t] = 0x3;
    }

    Sph h;
    if (!sph_vp(h, {{attr, 3u + d.texcoords}, {vout, 2u + d.texcoords}, true})) return {};
    return p.finish(out, h, r);
}

Built nvf_build_fp(uint32_t* out, size_t cap, const FpDesc& d) {
    if (d.textures > 2) return {};
    Program p(out, cap);
    Regs    r(0);
    const Reg col = r.take(4); // r0..r3 = color output (nvc0_fp_assign_output_slots)
    const Reg w   = r.take(1);
    const Reg tmp = r.take(1);

    // w = 1 / interp(a[0x7c]) as in nv50_ir_from_nir.cpp:1516, then perspective IPAs
    p << ipa(w, 0x7c, Ipa::kLinear) << mufu(Mufu::kRcp, w, w);
    for (unsigned c = 0; c < 4; ++c) p << ipa(col + c, generic(kVarColor0, c), Ipa::kPerspective, w);

    FpVarying vin[4] = {{0xf, SphInterp::kPerspective}, {}, {}, {}};
    Reg texel[2]{};
    for (unsigned t = 0; t < d.textures; ++t) {
        const Reg uv = r.take(2);
        texel[t]     = r.take(4);
        p << ipa(uv, generic(kVarTex0 + t, 0), Ipa::kPerspective, w)
          << ipa(uv + 1, generic(kVarTex0 + t, 1), Ipa::kPerspective, w)
          << tex(texel[t], uv, static_cast<uint8_t>(t), static_cast<uint8_t>(t));
        vin[kVarTex0 + t] = {0x3, SphInterp::kPerspective};
    }
    for (unsigned t = 0; t < d.textures; ++t) tex_env(p, t ? d.env1 : d.env0, col, texel[t], tmp);

    if (d.color_sum) {
        const Reg spec = r.take(4);
        for (unsigned c = 0; c < 3; ++c)
            p << ipa(spec + c, generic(kVarColor1, c), Ipa::kPerspective, w) << fadd(col + c, col + c, spec + c, Mod::kSat);
        vin[kVarColor1] = {0x7, SphInterp::kPerspective};
    }

    if (d.fog != FogSrc::kNone) {
        const Reg fc = r.take(1);
        if (d.fog == FogSrc::kSpecAlpha) {
            p << ipa(fc, generic(kVarColor1, 3), Ipa::kPerspective, w);
            vin[kVarColor1] = {static_cast<uint8_t>(vin[kVarColor1].mask | 0x8), SphInterp::kPerspective};
        } else {
            if (d.fog == FogSrc::kZ) p << ipa(fc, 0x78, Ipa::kLinear);
            const Reg coord = d.fog == FogSrc::kZ ? fc : w;
            p << fadd(fc, coord, c0(cb::kFogEnd), Mod::kNegA) << fmul(fc, fc, c0(cb::kFogScale), Mod::kSat);
        }
        for (unsigned c = 0; c < 3; ++c) // rgb = fog + f * (rgb - fog)
            p << fadd(tmp, col + c, c0(cb::kFogColor + c * 4), Mod::kNegB)
              << ffma(col + c, tmp, fc, c0(cb::kFogColor + c * 4));
    }

    const bool kills = d.alpha_kill != Cmp::kF;
    if (kills) p << fsetp(P0, d.alpha_kill, col + 3, c0(cb::kAlphaRef)) << kil(P0);

    Sph h;
    const bool spec = d.color_sum || d.fog == FogSrc::kSpecAlpha;
    const size_t nvar = d.textures ? kVarTex0 + d.textures : (spec ? 2 : 1);
    if (!sph_fp(h, {{vin, nvar}, d.fog == FogSrc::kZ, kills, false, 1, true})) return {};
    return p.finish(out, h, r);
}

} // namespace fb::nvf
