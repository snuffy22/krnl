// SM20 instruction selection: shader IR to pre-encoded Fermi instructions on virtual registers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nv-fermi/cg/lir.h"

namespace fb::nvf::cg {
namespace {

using gpu::shader::File;
using gpu::shader::Inst;
using gpu::shader::Interp;
using gpu::shader::Io;
using gpu::shader::kNoRel;
using gpu::shader::Module;
using gpu::shader::Op;
using gpu::shader::op_info;
using gpu::shader::OpClass;
using gpu::shader::Sem;
using gpu::shader::Stage;
using gpu::shader::swz_comp;
using gpu::shader::TempArray;
using gpu::shader::TexTarget;

enum VKind : uint8_t { kVReg, kZero, kImm, kCb };

// Instruction operand: virtual register (tuple component), zero, 32-bit immediate or c[bank][offset]
struct Val {
    uint8_t k = kZero;
    uint8_t sub = 0;
    uint8_t bank = 0;
    bool neg = false, abs = false; // pending float modifiers
    uint32_t v = 0;
};

Val vr(uint32_t v, uint8_t sub = 0) {
    Val x;
    x.k = kVReg, x.v = v, x.sub = sub;
    return x;
}
Val imm(uint32_t bits) {
    Val x;
    x.k = bits ? kImm : kZero, x.v = bits;
    return x;
}
Val cbv(uint8_t bank, uint32_t off) {
    Val x;
    x.k = kCb, x.bank = bank, x.v = off;
    return x;
}
constexpr Val kZ{};
constexpr Reg kPh{0}; // placeholder for a register slot

constexpr uint32_t f2u(float f) { return __builtin_bit_cast(uint32_t, f); }
constexpr Mod kF = Mod::kFtz; // Mesa sets ftz on F32 arithmetic, compares and conversions of graphics shaders

struct TexInfo {
    uint8_t nc;
    bool array, cube, shadow;
    TexHwDim dim;
};

TexInfo tex_info(TexTarget t) {
    switch (t) {
    case TexTarget::k1D: return {1, false, false, false, TexHwDim::k1d};
    case TexTarget::k2D:
    case TexTarget::kRect: return {2, false, false, false, TexHwDim::k2d};
    case TexTarget::k3D: return {3, false, false, false, TexHwDim::k3d};
    case TexTarget::kCube: return {3, false, true, false, TexHwDim::kCube};
    case TexTarget::k1DArray: return {1, true, false, false, TexHwDim::k1dArray};
    case TexTarget::k2DArray: return {2, true, false, false, TexHwDim::k2dArray};
    case TexTarget::kCubeArray: return {3, true, true, false, TexHwDim::kCubeArray};
    case TexTarget::kShadow1D: return {1, false, false, true, TexHwDim::k1d};
    case TexTarget::kShadow2D: return {2, false, false, true, TexHwDim::k2d};
    case TexTarget::kShadowCube: return {3, false, true, true, TexHwDim::kCube};
    case TexTarget::kShadow2DArray: return {2, true, false, true, TexHwDim::k2dArray};
    }
    return {2, false, false, false, TexHwDim::k2d};
}

// Components of source s read by an instruction, before swizzling
uint8_t logical_read(const Inst& in, int s) {
    const uint8_t n = op_info(in.op).srcs;
    if (s >= n || in.src[s].file == File::kNone) return 0;
    switch (in.op) {
    case Op::kIf:
    case Op::kKill: return 1;
    case Op::kDp2: return 0x3;
    case Op::kDp3: return 0x7;
    case Op::kDp4: return 0xf;
    default: break;
    }
    if (op_info(in.op).cls != OpClass::kTex) return in.dst.mask;
    const TexInfo t = tex_info(in.target);
    const unsigned crd = t.nc + t.array;
    switch (in.op) {
    case Op::kTxs: return 1;
    case Op::kTxf: return s == 0 ? static_cast<uint8_t>((1u << crd) - 1) : 1;
    case Op::kTxd: return static_cast<uint8_t>((1u << (s == 0 ? crd + t.shadow : t.nc)) - 1);
    case Op::kTxb:
    case Op::kTxl:
        if (s == 1) return 1;
        [[fallthrough]];
    default: return static_cast<uint8_t>(((1u << (crd + t.shadow)) - 1) | (in.op == Op::kTxp ? 8 : 0));
    }
}

uint8_t phys_read(const Inst& in, int s) {
    const uint8_t l = logical_read(in, s);
    uint8_t m = 0;
    for (uint8_t c = 0; c < 4; ++c)
        if (l & (1u << c)) m |= static_cast<uint8_t>(1u << swz_comp(in.src[s].swizzle, c));
    return m;
}

uint8_t popcount4(uint8_t m) { return static_cast<uint8_t>((m & 1) + ((m >> 1) & 1) + ((m >> 2) & 1) + ((m >> 3) & 1)); }

Cmp swap_cmp(Cmp c) {
    switch (c) {
    case Cmp::kLt: return Cmp::kGt;
    case Cmp::kGt: return Cmp::kLt;
    case Cmp::kLe: return Cmp::kGe;
    case Cmp::kGe: return Cmp::kLe;
    case Cmp::kLtu: return Cmp::kGtu;
    case Cmp::kGtu: return Cmp::kLtu;
    case Cmp::kLeu: return Cmp::kGeu;
    case Cmp::kGeu: return Cmp::kLeu;
    default: return c;
    }
}

class Isel {
public:
    Isel(const Module& m, const Sm20Options& o, Lir& L, Sm20Program& p, SphDesc& s) : m_(m), o_(o), L_(L), p_(p), sph_(s) {}
    const char* run();

private:
    const Module& m_;
    const Sm20Options& o_;
    Lir& L_;
    Sm20Program& p_;
    SphDesc& sph_;
    const char* err_ = nullptr;
    bool fp_ = false;

    Vec<uint32_t> tv_;       // IR temp component -> vreg
    Vec<int32_t> tarr_;      // IR temp -> local array index or -1
    Vec<uint32_t> abase_;    // local array byte base (per Module::arrays entry, ~0 if in registers)
    Vec<uint32_t> inv_, outv_;
    Vec<uint8_t> in_read_, out_wr_;
    Vec<uint8_t> ssy_, pcnt_; // per instruction: IF uses SSY, LOOP needs PCNT
    Vec<uint32_t> fp_rank_;   // FP output -> colour register base or depth register
    uint32_t w_ = kNoV;       // FP perspective 1 / interpolated (1 / w)
    uint8_t pnext_ = 0;

    struct Cf {
        Op op;
        bool ssy, pcnt, has_else;
        uint32_t l_else, l_end, l_head;
    };
    Vec<Cf> cf_;

    bool fail(const char* e) {
        if (!err_) err_ = e;
        return false;
    }
    Pred pnew() {
        if (pnext_ >= 7) {
            fail("predicate registers exhausted");
            return P0;
        }
        return Pred{pnext_++};
    }

    // --- LIR emission ---
    static Ref ref(const Val& x) { return x.k == kVReg ? Ref{x.v, x.sub} : Ref{}; }
    static Reg R(const Val& x) { return x.k == kVReg ? kPh : RZ; }
    LInst& emit(Insn bits, const Val& d, const Val& a = kZ, const Val& b = kZ, const Val& c = kZ, uint8_t defs = 1) {
        if (bits == kBadInsn) fail("internal: unencodable instruction");
        LInst& i = L_.put(bits);
        const Val* v[kSlots] = {&d, &a, &b, &c};
        for (unsigned s = 0; s < kSlots; ++s) i.slot[s] = ref(*v[s]);
        i.defs = defs;
        return i;
    }
    LInst& emitp(Insn bits, Pred p, const Val& d, const Val& a = kZ, const Val& b = kZ, const Val& c = kZ) {
        return emit(with_pred(bits, p), d, a, b, c);
    }
    static Src srcB(const Val& x, bool flt) {
        switch (x.k) {
        case kVReg: return kPh;
        case kCb: return CBuf{x.bank, static_cast<uint16_t>(x.v)};
        case kImm: return flt ? Src(FImm{x.v}) : Src(IImm{x.v});
        default: return RZ;
        }
    }
    static bool okB(const Val& x, bool flt, bool limm) {
        if (x.k != kImm) return true;
        return limm || (flt ? !(x.v & 0xfff) : sm20::fits_i20(x.v));
    }

    // --- operands ---
    uint32_t temp_vreg(uint32_t t, uint8_t c) {
        uint32_t& v = tv_[t * 4 + c];
        if (v == kNoV) v = L_.vreg();
        return v;
    }
    void mov_to(const Val& d, const Val& s, uint8_t lanes = 0xf) {
        if (s.k == kImm) emit(mov(kPh, IImm{s.v}, lanes), d);
        else emit(mov(kPh, srcB(s, false), lanes), d, kZ, s);
    }
    // Value without float modifiers; folds immediates
    Val fmods(Val x) {
        if (!x.neg && !x.abs) return x;
        if (x.k == kZero || x.k == kImm) {
            uint32_t b = x.v;
            if (x.abs) b &= 0x7fffffffu;
            if (x.neg) b ^= 0x80000000u;
            return imm(b);
        }
        const bool n = x.neg, a = x.abs;
        x.neg = x.abs = false;
        if (x.k == kCb) {
            const uint32_t t = L_.vreg();
            mov_to(vr(t), x);
            x = vr(t);
        }
        const uint32_t t = L_.vreg();
        const LogicOp op = a && n ? LogicOp::kOr : a ? LogicOp::kAnd : LogicOp::kXor;
        emit(lop(kPh, op, kPh, IImm{a && !n ? 0x7fffffffu : 0x80000000u}), vr(t), x);
        return vr(t);
    }
    // Register or RZ operand; float modifiers applied when flt
    Val reg(Val x, bool flt) {
        if (flt) x = fmods(x);
        x.neg = x.abs = false;
        if (x.k == kVReg || x.k == kZero) return x;
        const uint32_t t = L_.vreg();
        mov_to(vr(t), x);
        return vr(t);
    }
    Val legalB(const Val& x, bool flt, bool limm) { return okB(x, flt, limm) ? x : reg(x, flt); }
    static Mod mods_a(const Val& x) { return (x.neg ? Mod::kNegA : Mod::kNone) | (x.abs ? Mod::kAbsA : Mod::kNone); }
    static Mod mods_b(const Val& x) { return (x.neg ? Mod::kNegB : Mod::kNone) | (x.abs ? Mod::kAbsB : Mod::kNone); }

    bool in_local(uint32_t t) const { return tarr_[t] >= 0; }
    // Byte address register and bound predicate for a relatively indexed local array access
    Val rel_addr(uint32_t index, uint32_t rel, uint8_t rel_comp, Pred& p) {
        const TempArray& a = m_.arrays[static_cast<uint32_t>(tarr_[index])];
        const Val rv = vr(temp_vreg(rel, rel_comp));
        Val idx = rv;
        if (index != a.first) {
            idx = vr(L_.vreg());
            emit(iadd(kPh, kPh, IImm{index - a.first}), idx, rv);
        }
        p = pnew();
        emit(isetp(p, Cmp::kLt, kPh, IImm{a.len}, false), kZ, idx);
        const Val ad = vr(L_.vreg());
        emit(shl(kPh, kPh, IImm{4}), ad, idx);
        return ad;
    }
    uint32_t local_off(uint32_t index, uint8_t c, bool rel) const {
        const int32_t ai = tarr_[index];
        const TempArray& a = m_.arrays[static_cast<uint32_t>(ai)];
        return abase_[static_cast<uint32_t>(ai)] + (rel ? 0 : (index - a.first) * 16) + c * 4u;
    }

    Val src(const Inst& in, int s, uint8_t lc) {
        const auto& x = in.src[s];
        const uint8_t c = swz_comp(x.swizzle, lc);
        Val v;
        switch (x.file) {
        case File::kTemp:
            if (in_local(x.index)) {
                const uint32_t d = L_.vreg();
                if (x.rel != kNoRel) {
                    Pred p;
                    const Val ad = rel_addr(x.index, x.rel, x.rel_comp, p);
                    emit(mov(kPh, RZ), vr(d));
                    emitp(ldl(kPh, kPh, local_off(x.index, c, true)), p, vr(d), ad);
                } else {
                    emit(ldl(kPh, RZ, local_off(x.index, c, false)), vr(d));
                }
                v = vr(d);
            } else {
                v = vr(temp_vreg(x.index, c));
            }
            break;
        case File::kInput:
            if (inv_[x.index * 4 + c] != kNoV) v = vr(inv_[x.index * 4 + c]);
            break;
        case File::kOutput: v = vr(outv_[x.index * 4 + c]); break;
        case File::kImm: v = imm(m_.imm[x.index * 4 + c]); break;
        case File::kConst: {
            const uint8_t bank = static_cast<uint8_t>(x.buf + 1);
            const uint32_t off = x.index * 16 + c * 4u;
            p_.cbuf_mask |= 1u << bank;
            if (x.rel == kNoRel) {
                v = cbv(bank, off);
            } else {
                const Val ad = vr(L_.vreg()), d = vr(L_.vreg());
                emit(shl(kPh, kPh, IImm{4}), ad, vr(temp_vreg(x.rel, x.rel_comp)));
                emit(ldc(kPh, kPh, bank, static_cast<uint16_t>(off)), d, ad);
                v = d;
            }
            break;
        }
        default: break;
        }
        v.neg = x.neg, v.abs = x.abs;
        return v;
    }

    // --- destinations ---
    bool aliases(const Inst& in) const {
        const auto& d = in.dst;
        if (d.file != File::kTemp && d.file != File::kOutput) return false;
        for (const auto& s : in.src) {
            if (s.file != d.file) continue;
            if (d.file == File::kOutput) {
                if (s.index == d.index) return true;
            } else if (s.index == d.index || (in_local(s.index) && in_local(d.index) && tarr_[s.index] == tarr_[d.index])) {
                return true;
            } else if (s.rel != kNoRel && s.rel == d.index) {
                return true;
            }
        }
        return false;
    }
    uint32_t res_vreg(const Inst& in, uint8_t c, bool alias) {
        const auto& d = in.dst;
        if (!alias && d.rel == kNoRel) {
            if (d.file == File::kTemp && !in_local(d.index)) return temp_vreg(d.index, c);
            if (d.file == File::kOutput) return outv_[d.index * 4 + c];
        }
        return L_.vreg();
    }
    void commit(const Inst& in, uint8_t c, uint32_t r) {
        const auto& d = in.dst;
        pnext_ = 0;
        if (d.file == File::kOutput) {
            if (outv_[d.index * 4 + c] != r) emit(mov(kPh, kPh), vr(outv_[d.index * 4 + c]), kZ, vr(r));
            return;
        }
        if (!in_local(d.index)) {
            const uint32_t t = temp_vreg(d.index, c);
            if (t != r) emit(mov(kPh, kPh), vr(t), kZ, vr(r));
            return;
        }
        if (d.rel != kNoRel) {
            Pred p;
            const Val ad = rel_addr(d.index, d.rel, d.rel_comp, p);
            emit(with_pred(stl(kPh, local_off(d.index, c, true), kPh), p), vr(r), ad, kZ, kZ, 0);
        } else {
            emit(stl(RZ, local_off(d.index, c, false), kPh), vr(r), kZ, kZ, kZ, 0);
        }
    }
    void sat_to(uint32_t d, const Val& t) { emit(f2f(kPh, kPh, Rnd::kN, false, Mod::kSat | kF), vr(d), kZ, t); }
    void set_bool(uint32_t d, Pred p) { emit(selp(kPh, RZ, IImm{0xffffffffu}, Pred{p.n, !p.neg}), vr(d)); }

    // --- operation lowering, each computes one component into register d ---
    void op_mov(uint32_t d, Val a, bool sat) {
        if (sat || a.neg || a.abs) {
            Mod m = mods_a(a) | (sat ? Mod::kSat : Mod::kNone) | kF;
            a.neg = a.abs = false;
            emit(f2f(kPh, srcB(legalB(a, true, false), true), Rnd::kN, false, m), vr(d), kZ, legalB(a, true, false));
        } else {
            mov_to(vr(d), a);
        }
    }
    void op_fadd(uint32_t d, Val a, Val b, bool sat) {
        if (a.k != kVReg && b.k == kVReg) {
            const Val t = a;
            a = b, b = t;
        }
        if (a.k != kVReg && a.k != kZero) a = reg(a, true);
        if (b.k == kImm || b.k == kZero) b = fmods(b);
        b = legalB(b, true, !sat);
        emit(fadd(kPh, R(a), srcB(b, true), mods_a(a) | mods_b(b) | (sat ? Mod::kSat : Mod::kNone) | kF), vr(d), a, b);
    }
    void op_fmul(uint32_t d, Val a, Val b, bool sat, Mod extra = Mod::kNone) {
        if (a.k != kVReg && b.k == kVReg) {
            const Val t = a;
            a = b, b = t;
        }
        if (a.abs || (a.k != kVReg && a.k != kZero)) a = reg(a, true);
        if (b.abs || b.k == kImm || b.k == kZero) b = fmods(b);
        b = legalB(b, true, true);
        const Mod neg = a.neg != b.neg ? Mod::kNegA : Mod::kNone;
        emit(fmul(kPh, R(a), srcB(b, true), neg | (sat ? Mod::kSat : Mod::kNone) | extra | kF), vr(d), a, b);
    }
    void op_ffma(uint32_t d, Val a, Val b, Val c, bool sat) {
        if (a.k != kVReg && b.k == kVReg) {
            const Val t = a;
            a = b, b = t;
        }
        if (a.abs || (a.k != kVReg && a.k != kZero)) a = reg(a, true);
        if (b.abs || b.k == kImm || b.k == kZero) b = fmods(b);
        if (b.k == kImm && (b.v & 0xfff)) b = reg(b, true);
        if (c.abs || c.k == kImm || c.k == kZero) c = fmods(c);
        if (c.k == kImm || (c.k == kCb && b.k != kVReg)) c = reg(c, true);
        const Mod m = (a.neg != b.neg ? Mod::kNegA : Mod::kNone) | (c.neg ? Mod::kNegC : Mod::kNone) |
                      (sat ? Mod::kSat : Mod::kNone) | kF;
        if (c.k == kCb) // b moves to bits 49..54, c takes the c[] field
            emit(ffma(kPh, R(a), kPh, CBuf{c.bank, static_cast<uint16_t>(c.v)}, m), vr(d), a, kZ, b);
        else
            emit(ffma(kPh, R(a), srcB(b, true), R(c), m), vr(d), a, b, c);
    }
    void op_fmnmx(uint32_t d, Val a, Val b, bool max, bool sat) {
        if (a.k != kVReg && b.k == kVReg) {
            const Val t = a;
            a = b, b = t;
        }
        if (a.k != kVReg && a.k != kZero) a = reg(a, true);
        if (b.k == kImm || b.k == kZero) b = fmods(b);
        b = legalB(b, true, false);
        const uint32_t t = sat ? L_.vreg() : d;
        emit(fmnmx(kPh, R(a), srcB(b, true), max, mods_a(a) | mods_b(b) | kF), vr(t), a, b);
        if (sat) sat_to(d, vr(t));
    }
    void op_mufu(uint32_t d, Mufu f, Val a, bool sat) {
        a = reg(a, true);
        const uint32_t t = sat ? L_.vreg() : d;
        emit(mufu(f, kPh, R(a)), vr(t), a);
        if (sat) sat_to(d, vr(t));
    }
    // RRO pre-op then MUFU; RRO takes the modifiers
    void op_rro_mufu(uint32_t d, Mufu f, Val a, bool sat) {
        Mod m = mods_a(a);
        a.neg = a.abs = false;
        if (a.k == kImm) a = fmods(a), m = Mod::kNone;
        a = legalB(a, true, false);
        const uint32_t t = L_.vreg();
        emit(rro(kPh, srcB(a, true), f == Mufu::kEx2, m), vr(t), kZ, a);
        op_mufu(d, f, vr(t), sat);
    }
    void op_fsetp(Pred p, Cmp cc, Val a, Val b) {
        if (a.k != kVReg && b.k == kVReg) {
            const Val t = a;
            a = b, b = t;
            cc = swap_cmp(cc);
        }
        if (a.k != kVReg && a.k != kZero) a = reg(a, true);
        if (b.k == kImm || b.k == kZero) b = fmods(b);
        b = legalB(b, true, false);
        emit(fsetp(p, cc, R(a), srcB(b, true), mods_a(a) | mods_b(b) | kF), kZ, a, b, kZ, 0);
    }
    void op_isetp(Pred p, Cmp cc, Val a, Val b, bool sgn) {
        a.neg = a.abs = b.neg = b.abs = false;
        if (a.k != kVReg && b.k == kVReg) {
            const Val t = a;
            a = b, b = t;
            cc = swap_cmp(cc);
        }
        if (a.k != kVReg && a.k != kZero) a = reg(a, false);
        b = legalB(b, false, false);
        emit(isetp(p, cc, R(a), srcB(b, false), sgn), kZ, a, b, kZ, 0);
    }
    // Integer two-operand op with an optional 32-bit immediate form
    template <class E> void op_int(uint32_t d, Val a, Val b, bool commutative, bool limm, E enc) {
        a.neg = a.abs = b.neg = b.abs = false;
        if (commutative && a.k != kVReg && b.k == kVReg) {
            const Val t = a;
            a = b, b = t;
        }
        if (a.k != kVReg && a.k != kZero) a = reg(a, false);
        b = legalB(b, false, limm);
        emit(enc(R(a), srcB(b, false)), vr(d), a, b);
    }
    void op_idiv(uint32_t d, Val a, Val b, bool sgn, bool mod);
    void op_sign(uint32_t d, Val a, bool sat);
    void op_cmp(const Inst& in, uint32_t d, Val a, Val b);

    void alu(const Inst& in);
    void tex(const Inst& in);
    void tex_manual_txd(const Inst& in, const TexInfo& t, Val layer, const Val* crd, Val dc, const Val* dx, const Val* dy,
                        uint8_t mask, uint32_t* res);
    void entry();
    void exit_seq();
    bool prepass();
    void flow(const Inst& in, size_t idx);
};

bool Isel::prepass() {
    if (!tv_.resize(m_.temps * 4ull) || !tarr_.resize(m_.temps) || !abase_.resize(m_.arrays.size()) ||
        !inv_.resize(m_.inputs.size() * 4) || !outv_.resize(m_.outputs.size() * 4) ||
        !in_read_.resize(m_.inputs.size()) || !out_wr_.resize(m_.outputs.size()) || !ssy_.resize(m_.code.size()) ||
        !pcnt_.resize(m_.code.size()) || !fp_rank_.resize(m_.outputs.size()))
        return fail("out of memory");
    for (uint32_t& v : tv_) v = kNoV;
    for (int32_t& a : tarr_) a = -1;
    for (uint32_t& v : inv_) v = kNoV;
    for (uint32_t& v : outv_) v = L_.vreg();
    for (uint32_t& b : abase_) b = kNoV;

    // Arrays accessed with a relative index live in l[]
    auto mark = [&](uint32_t index) {
        for (uint32_t a = 0; a < m_.arrays.size(); ++a)
            if (index >= m_.arrays[a].first && index - m_.arrays[a].first < m_.arrays[a].len && abase_[a] == kNoV) {
                abase_[a] = L_.local_bytes;
                L_.local_bytes += m_.arrays[a].len * 16;
            }
    };
    for (const Inst& in : m_.code) {
        if (in.dst.file == File::kTemp && in.dst.rel != kNoRel) mark(in.dst.index);
        for (const auto& s : in.src)
            if (s.file == File::kTemp && s.rel != kNoRel) mark(s.index);
    }
    for (uint32_t a = 0; a < m_.arrays.size(); ++a)
        if (abase_[a] != kNoV)
            for (uint32_t t = m_.arrays[a].first; t < m_.arrays[a].first + m_.arrays[a].len; ++t)
                tarr_[t] = static_cast<int32_t>(a);

    // Usage masks and constant ranges
    for (const Inst& in : m_.code) {
        for (int s = 0; s < 3; ++s) {
            const auto& x = in.src[s];
            if (x.file == File::kInput) in_read_[x.index] |= phys_read(in, s);
            if (x.file == File::kConst && (x.buf >= 15 || x.index >= 0x1000)) return fail("constant buffer binding >= 15 or offset >= 64 KiB");
        }
        if (in.dst.file == File::kOutput) out_wr_[in.dst.index] |= in.dst.mask;
        if (in.op == Op::kKill) p_.kills = true;
        if (op_info(in.op).cls == OpClass::kTex) p_.tex_mask |= 1u << in.unit;
    }

    // Control flow: SSY only where both arms reach the merge point (nv50_ir_from_nir visit(nir_if)), depth <= 6
    struct Open {
        size_t at, els;
        uint32_t depth;
    };
    Vec<Open> st;
    auto terminated = [&](size_t from, size_t to) { // (from, to) exclusive
        for (size_t i = to; i-- > from + 1;) {
            if (m_.code[i].op == Op::kNop) continue;
            const Op o = m_.code[i].op;
            return o == Op::kBreak || o == Op::kCont || o == Op::kRet;
        }
        return false;
    };
    uint32_t if_depth = 0;
    for (size_t i = 0; i < m_.code.size(); ++i) {
        switch (m_.code[i].op) {
        case Op::kIf: st.push({i, 0, ++if_depth}); break;
        case Op::kLoop: st.push({i, 0, 0}); break;
        case Op::kElse: st.back().els = i; break;
        case Op::kEndIf: {
            const Open o = st.back();
            st.pop(), --if_depth;
            const size_t then_end = o.els ? o.els : i;
            ssy_[o.at] = !terminated(o.at, then_end) && !(o.els && terminated(o.els, i)) && o.depth <= 6;
            break;
        }
        case Op::kEndLoop: st.pop(); break;
        case Op::kCont:
            for (size_t k = st.size(); k-- > 0;)
                if (m_.code[st[k].at].op == Op::kLoop) {
                    pcnt_[st[k].at] = 1;
                    break;
                }
            break;
        default: break;
        }
    }
    if (st.failed()) return fail("out of memory");

    // FP outputs: colours packed by render target order, depth after the last colour (nvc0_fp_assign_output_slots)
    if (fp_) {
        uint32_t ncol = 0;
        for (uint8_t rt = 0; rt < 8; ++rt)
            for (uint32_t o = 0; o < m_.outputs.size(); ++o)
                if (m_.outputs[o].sem == Sem::kColor && m_.outputs[o].index == rt) {
                    fp_rank_[o] = 4 * ncol++;
                    sph_.color_rts |= static_cast<uint8_t>(1u << rt);
                }
        for (uint32_t o = 0; o < m_.outputs.size(); ++o) {
            const Io& io = m_.outputs[o];
            if (io.sem == Sem::kColor && io.index >= 8) return fail("colour output index >= 8");
            if (io.sem == Sem::kDepth) fp_rank_[o] = 4 * ncol, sph_.depth = p_.writes_depth = true;
        }
        p_.color_mask = sph_.color_rts;
    }
    return true;
}

void Isel::entry() {
    for (uint32_t i = 0; i < m_.inputs.size(); ++i) {
        const Io& io = m_.inputs[i];
        const uint32_t base = sm20_attr_addr(m_.stage, false, io.sem, io.index);
        if (base == ~0u) {
            fail("unsupported input semantic or index");
            return;
        }
        uint8_t rd = in_read_[i];
        if (io.sem == Sem::kVertexId || io.sem == Sem::kInstanceId || io.sem == Sem::kFrontFace || io.sem == Sem::kFog)
            rd &= 1;
        if (io.sem == Sem::kPointCoord) rd &= 3;
        if (!fp_) {
            if (rd && io.sem == Sem::kGeneric) p_.attr_mask |= 1u << io.index;
            if (rd && io.sem == Sem::kVertexId) p_.vertex_id = true;
            if (rd && io.sem == Sem::kInstanceId) p_.instance_id = true;
            for (uint8_t c = 0; c < 4; ++c)
                if (rd & (1u << c)) {
                    const uint32_t v = inv_[i * 4 + c] = L_.vreg();
                    emit(ald(kPh, static_cast<uint16_t>(base + c * 4), 1), vr(v));
                    sph_.in[(base + c * 4) / 4] = 1;
                }
            continue;
        }
        Ipa mode = Ipa::kPerspective;
        uint8_t hdr = 2;
        if (io.sem == Sem::kFragCoord || io.sem == Sem::kPointCoord || io.interp == Interp::kNoPerspective)
            mode = Ipa::kLinear, hdr = 3;
        if (io.sem == Sem::kFrontFace || io.interp == Interp::kFlat || (o_.flatshade && io.sem == Sem::kColor))
            mode = Ipa::kFlat, hdr = 1;
        if (mode == Ipa::kPerspective && rd && w_ == kNoV) {
            w_ = L_.vreg();
            emit(ipa(kPh, 0x7c, Ipa::kLinear), vr(w_));
            emit(mufu(Mufu::kRcp, kPh, kPh), vr(w_), vr(w_));
        }
        for (uint8_t c = 0; c < 4; ++c) {
            if (!(rd & (1u << c))) continue;
            const uint16_t a = static_cast<uint16_t>(base + c * 4);
            const uint32_t v = inv_[i * 4 + c] = L_.vreg();
            emit(ipa(kPh, a, mode, mode == Ipa::kPerspective ? kPh : RZ, io.centroid), vr(v), kZ,
                 mode == Ipa::kPerspective ? vr(w_) : kZ);
            sph_.in[a / 4] = hdr;
            // y origin flip from the driver constants c0[0x10] / c0[0x18]
            if (c == 1 && (io.sem == Sem::kFragCoord || io.sem == Sem::kPointCoord)) {
                const uint16_t off = io.sem == Sem::kFragCoord ? 0x10 : 0x18;
                const uint32_t k = L_.vreg(), y = L_.vreg();
                emit(mov(kPh, CBuf{0, static_cast<uint16_t>(off + 4)}), vr(k));
                emit(ffma(kPh, kPh, CBuf{0, off}, kPh, kF), vr(y), vr(v), kZ, vr(k));
                inv_[i * 4 + c] = y;
                p_.cbuf_mask |= 1;
            }
        }
    }
    if (fp_) sph_.in[0x7c / 4] = 3; // FRAG_COORD_UMASK.w is required (nvc0_fp_gen_header)
}

void Isel::exit_seq() {
    if (!fp_) {
        for (uint32_t o = 0; o < m_.outputs.size(); ++o) {
            const Io& io = m_.outputs[o];
            const uint32_t base = sm20_attr_addr(m_.stage, true, io.sem, io.index);
            if (base == ~0u) {
                fail("unsupported output semantic or index");
                return;
            }
            uint8_t wr = out_wr_[o];
            if (io.sem == Sem::kPointSize || io.sem == Sem::kFog) wr &= 1;
            if (wr && io.sem == Sem::kPointSize) p_.point_size = true;
            if (wr && io.sem == Sem::kClipDist)
                p_.clip_mask |= static_cast<uint8_t>((wr & 0xf) << (4 * io.index));
            for (uint8_t c = 0; c < 4; ++c)
                if (wr & (1u << c)) {
                    const uint16_t a = static_cast<uint16_t>(base + c * 4);
                    emit(ast(a, kPh, 1), kZ, kZ, vr(outv_[o * 4 + c]), kZ, 0);
                    sph_.out[a / 4] = 1;
                }
        }
        L_.put(exit(), Kind::kExit);
        return;
    }
    // FP: outputs into the registers the SPH output map assigns, kept alive by the EXIT
    const uint32_t off = static_cast<uint32_t>(L_.imp.size());
    for (uint32_t o = 0; o < m_.outputs.size(); ++o) {
        const Io& io = m_.outputs[o];
        const uint8_t wr = io.sem == Sem::kDepth ? static_cast<uint8_t>(out_wr_[o] & 1) : out_wr_[o];
        for (uint8_t c = 0; c < 4; ++c) {
            if (!(wr & (1u << c))) continue;
            const uint32_t phys = fp_rank_[o] + (io.sem == Sem::kDepth ? 0 : c);
            if (phys > 62) {
                fail("fragment outputs exceed the register file");
                return;
            }
            const uint32_t f = L_.fixed(static_cast<uint8_t>(phys));
            emit(mov(kPh, kPh), vr(f), kZ, vr(outv_[o * 4 + c]));
            L_.imp.push(f);
        }
    }
    LInst& x = L_.put(exit(), Kind::kExit);
    x.imp_off = off, x.imp_n = static_cast<uint32_t>(L_.imp.size()) - off;
}

// Unsigned division by reciprocal estimate with two corrections (nir_lower_idiv / AMDGPU expandDivRem32)
void Isel::op_idiv(uint32_t d, Val a, Val b, bool sgn, bool mod) {
    a = reg(a, false), b = reg(b, false);
    Val n = a, dv = b;
    if (sgn) {
        n = vr(L_.vreg()), dv = vr(L_.vreg());
        emit(i2i(kPh, kPh, true, true, false), n, kZ, a);
        emit(i2i(kPh, kPh, true, true, false), dv, kZ, b);
    }
    const Val f = vr(L_.vreg()), rcp = vr(L_.vreg()), nd = vr(L_.vreg()), t = vr(L_.vreg());
    const Val q = vr(L_.vreg()), r = vr(L_.vreg());
    emit(i2f(kPh, kPh, false), f, kZ, dv);
    emit(mufu(Mufu::kRcp, kPh, kPh), f, f);
    emit(fmul(kPh, kPh, FImm{0x4f7ffffeu}, kF), f, f); // 2^32 - 512
    emit(f2i(kPh, kPh, false, Rnd::kZ, kF), rcp, kZ, f);
    emit(iadd(kPh, RZ, kPh, false, true), nd, kZ, dv);
    emit(imul(kPh, kPh, kPh), t, rcp, nd);
    emit(imul(kPh, kPh, kPh, true), t, rcp, t);
    emit(iadd(kPh, kPh, kPh), rcp, rcp, t);
    emit(imul(kPh, kPh, kPh, true), q, n, rcp);
    emit(imul(kPh, kPh, kPh), t, q, dv);
    emit(iadd(kPh, kPh, kPh, false, true), r, n, t);
    for (int k = 0; k < 2; ++k) {
        const Pred p = pnew();
        emit(isetp(p, Cmp::kGe, kPh, kPh, false), kZ, r, dv, kZ, 0);
        if (!mod) emitp(iadd(kPh, kPh, IImm{1}), p, q, q);
        emitp(iadd(kPh, kPh, kPh, false, true), p, r, r, dv);
    }
    mov_to(vr(d), mod ? r : q);
    if (sgn) {
        Val sv = a;
        if (!mod) {
            sv = vr(L_.vreg());
            emit(lop(kPh, LogicOp::kXor, kPh, kPh), sv, a, b);
        }
        const Pred p = pnew();
        emit(isetp(p, Cmp::kLt, kPh, RZ, true), kZ, sv, kZ, kZ, 0);
        emitp(iadd(kPh, RZ, kPh, false, true), p, vr(d), kZ, vr(d));
    }
    const Pred z = pnew(); // x / 0 = 0 and x % 0 = 0
    emit(isetp(z, Cmp::kEq, kPh, RZ, false), kZ, dv, kZ, kZ, 0);
    emitp(mov(kPh, RZ), z, vr(d));
}

void Isel::op_sign(uint32_t d, Val a, bool sat) {
    const Pred gt = pnew(), lt = pnew();
    op_fsetp(gt, Cmp::kGt, a, kZ);
    op_fsetp(lt, Cmp::kLt, a, kZ);
    const uint32_t t = sat ? L_.vreg() : d;
    emit(mov(kPh, RZ), vr(t));
    emitp(mov(kPh, FImm{f2u(1.0f)}), gt, vr(t));
    emitp(mov(kPh, FImm{f2u(-1.0f)}), lt, vr(t));
    if (sat) sat_to(d, vr(t));
}

void Isel::op_cmp(const Inst& in, uint32_t d, Val a, Val b) {
    const Pred p = pnew();
    switch (in.op) {
    case Op::kSlt: op_fsetp(p, Cmp::kLt, a, b); break;
    case Op::kSle: op_fsetp(p, Cmp::kLe, a, b); break;
    case Op::kSeq: op_fsetp(p, Cmp::kEq, a, b); break;
    case Op::kSne: op_fsetp(p, Cmp::kNeu, a, b); break; // unordered: NaN != x
    case Op::kSge: op_fsetp(p, Cmp::kGe, a, b); break;
    case Op::kSgt: op_fsetp(p, Cmp::kGt, a, b); break;
    case Op::kILt: op_isetp(p, Cmp::kLt, a, b, true); break;
    case Op::kIGe: op_isetp(p, Cmp::kGe, a, b, true); break;
    case Op::kIEq: op_isetp(p, Cmp::kEq, a, b, false); break;
    case Op::kINe: op_isetp(p, Cmp::kNe, a, b, false); break;
    case Op::kULt: op_isetp(p, Cmp::kLt, a, b, false); break;
    case Op::kUGe: op_isetp(p, Cmp::kGe, a, b, false); break;
    default: break;
    }
    set_bool(d, p);
}

void Isel::alu(const Inst& in) {
    const bool alias = aliases(in);
    // neg / abs and saturation apply to float class ops only (Mov / Sel included, compares excluded)
    const OpClass cls = op_info(in.op).cls;
    const bool int_op = cls == OpClass::kI;
    const bool sat = in.dst.sat && !int_op && !(in.op >= Op::kSlt && in.op <= Op::kSgt);
    uint32_t res[4] = {kNoV, kNoV, kNoV, kNoV};
    const uint8_t mask = in.dst.mask;

    if (in.op == Op::kDp2 || in.op == Op::kDp3 || in.op == Op::kDp4) {
        const uint8_t n = in.op == Op::kDp2 ? 2 : in.op == Op::kDp3 ? 3 : 4;
        uint8_t first = 0;
        while (!(mask & (1u << first))) ++first;
        const uint32_t t = popcount4(mask) == 1 ? res_vreg(in, first, alias) : L_.vreg();
        op_fmul(t, src(in, 0, 0), src(in, 1, 0), sat && n == 1);
        for (uint8_t k = 1; k < n; ++k) op_ffma(t, src(in, 0, k), src(in, 1, k), vr(t), sat && k == n - 1);
        for (uint8_t c = 0; c < 4; ++c)
            if (mask & (1u << c)) res[c] = t;
        for (uint8_t c = 0; c < 4; ++c)
            if (res[c] != kNoV) commit(in, c, res[c]);
        return;
    }

    for (uint8_t c = 0; c < 4; ++c) {
        if (!(mask & (1u << c))) continue;
        pnext_ = 0;
        const uint32_t d = res[c] = res_vreg(in, c, alias);
        const uint8_t ns = op_info(in.op).srcs;
        Val s0 = ns > 0 ? src(in, 0, c) : kZ;
        Val s1 = ns > 1 ? src(in, 1, c) : kZ;
        Val s2 = ns > 2 ? src(in, 2, c) : kZ;
        if (int_op) s0.neg = s0.abs = s1.neg = s1.abs = s2.neg = s2.abs = false;
        switch (in.op) {
        case Op::kMov: op_mov(d, s0, sat); break;
        case Op::kSel: {
            s0.neg = s0.abs = false;
            if (s0.k == kImm || s0.k == kZero) {
                op_mov(d, s0.k == kImm ? s1 : s2, sat);
                break;
            }
            const Pred p = pnew();
            op_isetp(p, Cmp::kNe, s0, kZ, false);
            Pred sel = p;
            s1 = fmods(s1), s2 = fmods(s2);
            if (s1.k != kVReg && s2.k == kVReg) {
                const Val t = s1;
                s1 = s2, s2 = t, sel.neg = !sel.neg;
            }
            if (s1.k != kVReg && s1.k != kZero) s1 = reg(s1, false);
            s2 = legalB(s2, false, false);
            const uint32_t t = sat ? L_.vreg() : d;
            emit(selp(kPh, R(s1), srcB(s2, false), sel), vr(t), s1, s2);
            if (sat) sat_to(d, vr(t));
            break;
        }
        case Op::kAdd: op_fadd(d, s0, s1, sat); break;
        case Op::kMul: op_fmul(d, s0, s1, sat); break;
        case Op::kMad: op_ffma(d, s0, s1, s2, sat); break;
        case Op::kDiv: { // a * rcp(b) (NVC0LoweringPass::handleDIV)
            const uint32_t r = L_.vreg();
            op_mufu(r, Mufu::kRcp, s1, false);
            op_fmul(d, vr(r), s0, sat);
            break;
        }
        case Op::kMin: op_fmnmx(d, s0, s1, false, sat); break;
        case Op::kMax: op_fmnmx(d, s0, s1, true, sat); break;
        case Op::kRcp: op_mufu(d, Mufu::kRcp, s0, sat); break;
        case Op::kRsq: op_mufu(d, Mufu::kRsq, s0, sat); break;
        case Op::kSqrt: { // rcp(rsq(x)): exact for 0, -0, inf (handleSQRT)
            const uint32_t r = L_.vreg();
            op_mufu(r, Mufu::kRsq, s0, false);
            op_mufu(d, Mufu::kRcp, vr(r), sat);
            break;
        }
        case Op::kExp2: op_rro_mufu(d, Mufu::kEx2, s0, sat); break;
        case Op::kLog2: op_mufu(d, Mufu::kLg2, s0, sat); break;
        case Op::kPow: { // ex2(lg2(x) * y) with 0 * inf = 0, so pow(x, 0) = 1 (NV50LoweringPreSSA::handlePOW)
            const uint32_t l = L_.vreg(), mm = L_.vreg();
            op_mufu(l, Mufu::kLg2, s0, false);
            op_fmul(mm, vr(l), s1, false, Mod::kDnz);
            op_rro_mufu(d, Mufu::kEx2, vr(mm), sat);
            break;
        }
        case Op::kSin: op_rro_mufu(d, Mufu::kSin, s0, sat); break;
        case Op::kCos: op_rro_mufu(d, Mufu::kCos, s0, sat); break;
        case Op::kFloor:
        case Op::kCeil:
        case Op::kTrunc:
        case Op::kRound: {
            const Rnd r = in.op == Op::kFloor ? Rnd::kM : in.op == Op::kCeil ? Rnd::kP : in.op == Op::kTrunc ? Rnd::kZ : Rnd::kN;
            const Mod m = mods_a(s0) | (sat ? Mod::kSat : Mod::kNone) | kF;
            s0.neg = s0.abs = false;
            s0 = legalB(s0, true, false);
            emit(f2f(kPh, srcB(s0, true), r, true, m), vr(d), kZ, s0);
            break;
        }
        case Op::kFract: { // x - floor(x)
            const uint32_t fl = L_.vreg();
            const Val x = s0;
            Val xb = s0;
            xb.neg = xb.abs = false;
            xb = legalB(xb, true, false);
            emit(f2f(kPh, srcB(xb, true), Rnd::kM, true, mods_a(x) | kF), vr(fl), kZ, xb);
            Val nf = vr(fl);
            nf.neg = true;
            op_fadd(d, x, nf, sat);
            break;
        }
        case Op::kSign: op_sign(d, s0, sat); break;
        case Op::kDdx:
        case Op::kDdy: {
            const Val a = reg(s0, true);
            const uint32_t t = sat ? L_.vreg() : d;
            const bool x = in.op == Op::kDdx;
            emit(quadop(kPh, R(a), R(a), x ? kQopDdx : kQopDdy, x ? kLaneSwapH : kLaneSwapV), vr(t), a, a);
            if (sat) sat_to(d, vr(t));
            break;
        }
        case Op::kSlt:
        case Op::kSle:
        case Op::kSeq:
        case Op::kSne:
        case Op::kSge:
        case Op::kSgt:
        case Op::kILt:
        case Op::kIGe:
        case Op::kIEq:
        case Op::kINe:
        case Op::kULt:
        case Op::kUGe: op_cmp(in, d, s0, s1); break;
        case Op::kIAdd: op_int(d, s0, s1, true, true, [](Reg a, Src b) { return iadd(kPh, a, b); }); break;
        case Op::kISub:
            s1.neg = s1.abs = false;
            if (s1.k == kImm) {
                op_int(d, s0, imm(0u - s1.v), true, true, [](Reg a, Src b) { return iadd(kPh, a, b); });
            } else {
                op_int(d, s0, s1, false, false, [](Reg a, Src b) { return iadd(kPh, a, b, false, true); });
            }
            break;
        case Op::kIMul: op_int(d, s0, s1, true, true, [](Reg a, Src b) { return imul(kPh, a, b); }); break;
        case Op::kINeg: op_int(d, kZ, s0, false, false, [](Reg a, Src b) { return iadd(kPh, a, b, false, true); }); break;
        case Op::kIAbs:
            s0.neg = s0.abs = false;
            s0 = legalB(s0, false, false);
            emit(i2i(kPh, srcB(s0, false), true, true, false), vr(d), kZ, s0);
            break;
        case Op::kIMin: op_int(d, s0, s1, true, false, [](Reg a, Src b) { return imnmx(kPh, a, b, false, true); }); break;
        case Op::kIMax: op_int(d, s0, s1, true, false, [](Reg a, Src b) { return imnmx(kPh, a, b, true, true); }); break;
        case Op::kUMin: op_int(d, s0, s1, true, false, [](Reg a, Src b) { return imnmx(kPh, a, b, false, false); }); break;
        case Op::kUMax: op_int(d, s0, s1, true, false, [](Reg a, Src b) { return imnmx(kPh, a, b, true, false); }); break;
        case Op::kIDiv: op_idiv(d, s0, s1, true, false); break;
        case Op::kUDiv: op_idiv(d, s0, s1, false, false); break;
        case Op::kIMod: op_idiv(d, s0, s1, true, true); break;
        case Op::kUMod: op_idiv(d, s0, s1, false, true); break;
        case Op::kShl:
        case Op::kIShr:
        case Op::kUShr: {
            if (s1.k == kImm) s1 = imm(s1.v & 31);
            const Op o = in.op;
            op_int(d, s0, s1, false, false, [o](Reg a, Src b) {
                return o == Op::kShl ? shl(kPh, a, b) : shr(kPh, a, b, o == Op::kIShr);
            });
            break;
        }
        case Op::kAnd: op_int(d, s0, s1, true, true, [](Reg a, Src b) { return lop(kPh, LogicOp::kAnd, a, b); }); break;
        case Op::kOr: op_int(d, s0, s1, true, true, [](Reg a, Src b) { return lop(kPh, LogicOp::kOr, a, b); }); break;
        case Op::kXor: op_int(d, s0, s1, true, true, [](Reg a, Src b) { return lop(kPh, LogicOp::kXor, a, b); }); break;
        case Op::kNot:
            op_int(d, kZ, s0, false, false, [](Reg a, Src b) { return lop(kPh, LogicOp::kPassB, a, b, false, true); });
            break;
        case Op::kI2F:
        case Op::kU2F: {
            s0.neg = s0.abs = false;
            s0 = legalB(s0, false, false);
            const uint32_t t = sat ? L_.vreg() : d;
            emit(i2f(kPh, srcB(s0, false), in.op == Op::kI2F), vr(t), kZ, s0);
            if (sat) sat_to(d, vr(t));
            break;
        }
        case Op::kF2I:
        case Op::kF2U: { // truncating; F2I saturates and maps NaN to 0
            if (s0.k == kImm) s0 = legalB(s0, true, false);
            emit(f2i(kPh, srcB(s0, true), in.op == Op::kF2I, Rnd::kZ, kF), vr(d), kZ, s0);
            break;
        }
        default: fail("internal: unhandled ALU op"); break;
        }
    }
    for (uint8_t c = 0; c < 4; ++c)
        if (res[c] != kNoV) commit(in, c, res[c]);
}

// Texture sampling: s0 = [layer] + coordinates, s1 = [lod / bias] + [depth reference] (NVC0LoweringPass::handleTEX)
void Isel::tex(const Inst& in) {
    pnext_ = 0;
    const TexInfo t = tex_info(in.target);
    const uint8_t unit = in.unit;
    const bool sat = in.dst.sat && in.op != Op::kTxs; // as the IR interpreter: float_result()
    const uint8_t mask = in.dst.mask;
    const bool alias = aliases(in);
    uint32_t res[4] = {kNoV, kNoV, kNoV, kNoV};

    // Results packed in mask order; shadow compare gives (r, 0, 0, 1) like the software sampler
    auto finish_with = [&](auto comp, uint8_t hwmask, bool shadow) {
        for (uint8_t c = 0; c < 4; ++c) {
            if (!(mask & (1u << c))) continue;
            uint8_t k = 0;
            for (uint8_t j = 0; j < c; ++j) k += (hwmask >> j) & 1;
            const Val v = !shadow ? comp(k) : c == 0 ? comp(0) : imm(c == 3 ? f2u(1.0f) : 0);
            const uint32_t d = res[c] = res_vreg(in, c, alias);
            if (sat && v.k == kVReg) sat_to(d, v);
            else mov_to(vr(d), v);
        }
        for (uint8_t c = 0; c < 4; ++c)
            if (res[c] != kNoV) commit(in, c, res[c]);
    };
    auto finish = [&](uint32_t r, uint8_t hwmask, bool shadow) {
        finish_with([&](uint8_t k) { return vr(r, k); }, hwmask, shadow);
    };
    auto tuple = [&](const Val* v, unsigned n) -> Val {
        if (!n) return kZ;
        if (n == 1) return reg(v[0], true);
        const uint32_t tv = L_.vreg(static_cast<uint8_t>(n));
        for (unsigned k = 0; k < n; ++k) mov_to(vr(tv, static_cast<uint8_t>(k)), fmods(v[k]));
        return vr(tv);
    };
    auto texinst = [&](Insn bits, const Val& d, const Val& a, const Val& b) {
        LInst& i = emit(bits, d, a, b);
        i.early_clobber = true;
    };

    if (in.op == Op::kTxs) {
        const Val lod = reg(src(in, 0, 0), false);
        const uint32_t r = L_.vreg(popcount4(mask));
        texinst(txq(kPh, R(lod), unit, unit, mask), vr(r), lod, kZ);
        finish(r, mask, false);
        return;
    }

    // Coordinates, layer and reference as IR components
    Val crd[3] = {}, layer = kZ, dc = kZ;
    for (uint8_t k = 0; k < t.nc; ++k) crd[k] = src(in, 0, k);
    if (t.array) layer = src(in, 0, t.nc);
    if (t.shadow && in.op != Op::kTxf) dc = src(in, 0, static_cast<uint8_t>(t.nc + t.array));

    if (in.op == Op::kTxf) { // integer texel coordinates; cube faces addressed as 2D array layers
        Val lay = layer;
        TexHwDim dim = t.dim;
        uint8_t nc = t.nc;
        if (t.cube) {
            const Val face = reg(crd[2], false);
            nc = 2, dim = TexHwDim::k2dArray;
            if (t.array) {
                const Val l6 = vr(L_.vreg());
                emit(imul(kPh, kPh, IImm{6}), l6, reg(layer, false));
                lay = vr(L_.vreg());
                emit(iadd(kPh, kPh, kPh), lay, l6, face);
            } else {
                lay = face;
            }
        }
        Val s0v[4];
        unsigned n0 = 0;
        if (t.array || t.cube) { // clamp negative layers to 0xffff: out of range (handleTEX)
            const Val l = vr(L_.vreg());
            emit(imnmx(kPh, kPh, IImm{0xffff}, false, false), l, reg(lay, false));
            s0v[n0++] = l;
        }
        for (uint8_t k = 0; k < nc; ++k) {
            Val c = crd[k];
            c.neg = c.abs = false;
            s0v[n0++] = c;
        }
        Val lod = src(in, 1, 0);
        lod.neg = lod.abs = false;
        const bool lz = lod.k == kZero;
        const Val a = tuple(s0v, n0), b = lz ? kZ : reg(lod, false);
        const uint32_t r = L_.vreg(popcount4(mask));
        texinst(texop(TexOp::kTld, kPh, R(a), R(b), unit, unit, mask, dim, false, lz ? TexLod::kZero : TexLod::kLod),
                vr(r), a, b);
        finish(r, mask, false);
        return;
    }

    // Projection divides the coordinates and the reference by s0.w
    if (in.op == Op::kTxp) {
        const uint32_t rq = L_.vreg();
        op_mufu(rq, Mufu::kRcp, src(in, 0, 3), false);
        for (uint8_t k = 0; k < t.nc; ++k) {
            const uint32_t v = L_.vreg();
            op_fmul(v, crd[k], vr(rq), false);
            crd[k] = vr(v);
        }
        if (t.shadow && t.nc + t.array != 3) { // a reference in .w is not projected
            const uint32_t v = L_.vreg();
            op_fmul(v, dc, vr(rq), false);
            dc = vr(v);
        }
    }
    // Array layer as u16: saturating round to nearest
    if (t.array) {
        const Val l = vr(L_.vreg());
        Val lv = fmods(layer);
        lv = legalB(lv, true, false);
        emit(f2i(kPh, srcB(lv, true), false, Rnd::kN, Mod::kSat | kF, 2), l, kZ, lv);
        layer = l;
    }

    const bool txd = in.op == Op::kTxd;
    Val dx[3] = {}, dy[3] = {};
    if (txd)
        for (uint8_t k = 0; k < t.nc; ++k) dx[k] = src(in, 1, k), dy[k] = src(in, 2, k);
    if (txd && (t.cube || t.shadow || t.dim == TexHwDim::k3d)) {
        if (fp_) {
            uint32_t r[4] = {};
            const uint8_t hw = t.shadow ? 1 : mask;
            tex_manual_txd(in, t, layer, crd, dc, dx, dy, hw, r);
            finish_with([&](uint8_t k) { return vr(r[k]); }, hw, t.shadow);
            return;
        }
    }

    // Cube coordinates normalised by the major axis (handleTEX)
    if (t.cube) {
        Val ab[3];
        for (uint8_t k = 0; k < 3; ++k) {
            crd[k] = reg(crd[k], true);
            ab[k] = crd[k], ab[k].abs = true;
        }
        const uint32_t mx = L_.vreg();
        op_fmnmx(mx, ab[0], ab[1], true, false);
        op_fmnmx(mx, ab[2], vr(mx), true, false);
        op_mufu(mx, Mufu::kRcp, vr(mx), false);
        for (uint8_t k = 0; k < 3; ++k) {
            const uint32_t v = L_.vreg();
            op_fmul(v, crd[k], vr(mx), false);
            crd[k] = vr(v);
        }
    }

    Val s0v[4], s1v[4];
    unsigned n0 = 0, n1 = 0;
    if (t.array) s0v[n0++] = layer;
    for (uint8_t k = 0; k < t.nc; ++k) s0v[n0++] = crd[k];

    TexLod lod = fp_ ? TexLod::kAuto : TexLod::kZero;
    TexOp op = TexOp::kTex;
    if (in.op == Op::kTxb || in.op == Op::kTxl) {
        Val l = src(in, 1, 0);
        if (in.op == Op::kTxl && !l.neg && l.k == kZero) {
            lod = TexLod::kZero;
        } else {
            lod = in.op == Op::kTxb && fp_ ? TexLod::kBias : TexLod::kLod;
            s1v[n1++] = l;
        }
    }
    if (txd && !(t.cube || t.shadow || t.dim == TexHwDim::k3d)) { // s1 = (dPdx.x, dPdy.x, dPdx.y, dPdy.y)
        op = TexOp::kTxd, lod = TexLod::kAuto;
        for (uint8_t k = 0; k < t.nc; ++k) s1v[n1++] = dx[k], s1v[n1++] = dy[k];
    }
    // else: vertex stage TXD needing the quad based lowering samples level 0
    if (t.shadow) s1v[n1++] = dc;

    const Val a = tuple(s0v, n0), b = tuple(s1v, n1);
    const uint8_t hwmask = t.shadow ? 1 : mask;
    const uint32_t r = L_.vreg(popcount4(hwmask));
    texinst(texop(op, kPh, R(a), R(b), unit, unit, hwmask, t.dim, t.shadow, lod), vr(r), a, b);
    finish(r, hwmask, t.shadow);
}

// TXD by sampling each lane's coordinate with explicit quad derivatives, as NVC0LoweringPass::handleManualTXD
void Isel::tex_manual_txd(const Inst& in, const TexInfo& t, Val layer, const Val* crd_in, Val dc, const Val* dx,
                          const Val* dy, uint8_t mask, uint32_t* res) {
    constexpr uint8_t kQopMovAdd = 0xcc, kQopMovMovAddAdd = 0xf0; // QUADOP(MOV2, ADD, MOV2, ADD), (MOV2, MOV2, ADD, ADD)
    const uint8_t unit = in.unit, n = popcount4(mask);
    Val c0[3], ddx[3], ddy[3];
    for (uint8_t k = 0; k < t.nc; ++k) c0[k] = reg(crd_in[k], true), ddx[k] = reg(dx[k], true), ddy[k] = reg(dy[k], true);
    if (t.shadow) dc = reg(dc, true);
    if (t.array) layer = reg(layer, false);
    for (uint8_t k = 0; k < n; ++k) res[k] = L_.vreg();

    for (uint8_t l = 0; l < 4; ++l) {
        L_.put(quadon());
        Val arr = layer, ref = dc;
        if (l) {
            if (t.array) {
                arr = vr(L_.vreg());
                emit(quadop(kPh, kPh, RZ, 0, l), arr, layer);
            }
            if (t.shadow) {
                ref = vr(L_.vreg());
                emit(quadop(kPh, kPh, RZ, 0, l), ref, dc);
            }
        }
        Val crd[3];
        for (uint8_t k = 0; k < t.nc; ++k) {
            crd[k] = vr(L_.vreg());
            emit(quadop(kPh, kPh, RZ, 0, l), crd[k], c0[k]);
        }
        for (uint8_t k = 0; k < t.nc; ++k) emit(quadop(kPh, kPh, kPh, kQopMovAdd, l), crd[k], ddx[k], crd[k]);
        for (uint8_t k = 0; k < t.nc; ++k) emit(quadop(kPh, kPh, kPh, kQopMovMovAddAdd, l), crd[k], ddy[k], crd[k]);
        if (t.cube) {
            Val ab[3];
            for (uint8_t k = 0; k < 3; ++k) ab[k] = crd[k], ab[k].abs = true;
            const uint32_t mx = L_.vreg();
            op_fmnmx(mx, ab[0], ab[1], true, false);
            op_fmnmx(mx, ab[2], vr(mx), true, false);
            op_mufu(mx, Mufu::kRcp, vr(mx), false);
            for (uint8_t k = 0; k < 3; ++k) {
                const uint32_t v = L_.vreg();
                op_fmul(v, crd[k], vr(mx), false);
                crd[k] = vr(v);
            }
        }
        Val s0v[4];
        unsigned n0 = 0;
        if (t.array) s0v[n0++] = arr;
        for (uint8_t k = 0; k < t.nc; ++k) s0v[n0++] = crd[k];
        Val a = s0v[0];
        if (n0 > 1) {
            const uint32_t tv = L_.vreg(static_cast<uint8_t>(n0));
            for (unsigned k = 0; k < n0; ++k) mov_to(vr(tv, static_cast<uint8_t>(k)), s0v[k]);
            a = vr(tv);
        }
        const uint32_t r = L_.vreg(n);
        LInst& ti = emit(texop(TexOp::kTex, kPh, R(a), t.shadow ? kPh : RZ, unit, unit, mask, t.dim, t.shadow,
                               TexLod::kAuto, true),
                         vr(r), a, t.shadow ? ref : kZ);
        ti.early_clobber = true;
        if (l) // broadcast lane 0's sample so the lane-masked move into lane l picks it up
            for (uint8_t k = 0; k < n; ++k) emit(quadop(kPh, kPh, RZ, 0, 0), vr(r, k), vr(r, k));
        L_.put(quadpop());
        for (uint8_t k = 0; k < n; ++k) {
            LInst& mv = emit(mov(kPh, kPh, static_cast<uint8_t>(1u << l)), vr(res[k]), kZ, vr(r, k));
            mv.partial = l != 0;
        }
    }
}

void Isel::flow(const Inst& in, size_t idx) {
    pnext_ = 0;
    switch (in.op) {
    case Op::kIf: {
        Cf c{Op::kIf, ssy_[idx] != 0, false, false, L_.label(), L_.label(), 0};
        Val x = src(in, 0, 0);
        x.neg = x.abs = false;
        const Pred p = pnew();
        op_isetp(p, Cmp::kEq, x, kZ, false);
        if (c.ssy) L_.put(ssy(0), Kind::kSsy, c.l_end);
        L_.put(with_pred(bra(0), p), Kind::kBra, c.l_else);
        cf_.push(c);
        break;
    }
    case Op::kElse: {
        Cf& c = cf_.back();
        c.has_else = true;
        if (c.ssy) L_.put(nop_sync(), Kind::kSync, c.l_end);
        else L_.put(bra(0), Kind::kBra, c.l_end);
        L_.place(c.l_else);
        break;
    }
    case Op::kEndIf: {
        const Cf c = cf_.back();
        cf_.pop();
        if (c.ssy) L_.put(nop_sync(), Kind::kSync, c.l_end);
        if (!c.has_else) {
            L_.place(c.l_else);
            if (c.ssy) L_.put(nop_sync(), Kind::kSync, c.l_end);
        }
        L_.place(c.l_end);
        break;
    }
    case Op::kLoop: { // PBK end; head: [PCNT head] (nv50_ir_from_nir visit(nir_loop))
        Cf c{Op::kLoop, false, pcnt_[idx] != 0, false, 0, L_.label(), L_.label()};
        L_.put(pbk(0), Kind::kPbk, c.l_end);
        L_.place(c.l_head);
        if (c.pcnt) L_.put(pcnt(0), Kind::kPcnt, c.l_head);
        cf_.push(c);
        break;
    }
    case Op::kEndLoop: { // a loop without continue jumps back (tryReplaceContWithBra)
        const Cf c = cf_.back();
        cf_.pop();
        if (c.pcnt) L_.put(cont(), Kind::kCont, c.l_head);
        else L_.put(bra(0), Kind::kBra, c.l_head);
        L_.place(c.l_end);
        break;
    }
    case Op::kBreak:
    case Op::kCont:
        for (size_t k = cf_.size(); k-- > 0;)
            if (cf_[k].op == Op::kLoop) {
                if (in.op == Op::kBreak) L_.put(brk(), Kind::kBrk, cf_[k].l_end);
                else L_.put(cont(), Kind::kCont, cf_[k].l_head);
                break;
            }
        break;
    case Op::kKill:
        if (in.src[0].file == File::kNone) {
            L_.put(kil());
        } else {
            Val x = src(in, 0, 0);
            x.neg = x.abs = false;
            const Pred p = pnew();
            op_isetp(p, Cmp::kNe, x, kZ, false);
            L_.put(kil(p));
        }
        break;
    case Op::kRet: exit_seq(); break;
    default: break;
    }
}

const char* Isel::run() {
    fp_ = m_.stage == Stage::kFragment;
    sph_.stage = m_.stage;
    if (!prepass()) return err_;
    entry();
    for (size_t i = 0; i < m_.code.size() && !err_; ++i) {
        const Inst& in = m_.code[i];
        const OpClass cls = op_info(in.op).cls;
        if (cls == OpClass::kCtl) flow(in, i);
        else if (cls == OpClass::kTex) tex(in);
        else alu(in);
    }
    exit_seq();
    sph_.kills = p_.kills;
    sph_.broadcast = o_.color0_broadcast;
    p_.early_depth = fp_ && m_.early_depth && !p_.kills && !p_.writes_depth;
    if (!err_ && (L_.failed() || cf_.failed())) err_ = "out of memory";
    return err_;
}

} // namespace

const char* select(const Module& m, const Sm20Options& o, Lir& L, Sm20Program& p, SphDesc& sph) {
    Isel s(m, o, L, p, sph);
    return s.run();
}

} // namespace fb::nvf::cg
