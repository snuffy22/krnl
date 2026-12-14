// NVIDIA Fermi (SM20) shader encoder, program header builder and built-in fixed-function shaders
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace fb::nvf {

// Encodings follow Mesa src/gallium/drivers/nouveau/codegen/nv50_ir_emit_nvc0.cpp (cited per encoder).
using Insn = uint64_t;
inline constexpr Insn kBadInsn = ~Insn{0}; // all-ones survives OR-ing further fields

struct Reg { uint8_t n; };
inline constexpr Reg RZ{63};
[[nodiscard]] constexpr Reg operator+(Reg r, unsigned k) { return Reg{static_cast<uint8_t>(r.n + k)}; }

struct Pred { uint8_t n; bool neg = false; };
inline constexpr Pred PT{7};
inline constexpr Pred P0{0};

struct CBuf { uint8_t bank; uint16_t off; }; // c[bank][byte offset]
struct FImm { uint32_t bits; };
struct IImm { uint32_t bits; }; // integer immediate: 20-bit sign-extended or 32-bit form
[[nodiscard]] constexpr FImm fimm(float f) { return {__builtin_bit_cast(uint32_t, f)}; }

struct Src {
    enum class Kind : uint8_t { kReg, kCBuf, kImm, kIImm };
    Kind     kind;
    uint8_t  bank = 0;
    uint32_t v;
    constexpr Src(Reg r) : kind(Kind::kReg), v(r.n) {}
    constexpr Src(CBuf c) : kind(Kind::kCBuf), bank(c.bank), v(c.off) {}
    constexpr Src(FImm f) : kind(Kind::kImm), v(f.bits) {}
    constexpr Src(IImm i) : kind(Kind::kIImm), v(i.bits) {}
};

enum class Mod : uint8_t {
    kNone = 0, kSat = 1, kNegA = 2, kNegB = 4, kNegC = 8, kAbsA = 16, kAbsB = 32, kFtz = 64, kDnz = 128
};
[[nodiscard]] constexpr Mod operator|(Mod a, Mod b) { return Mod(uint8_t(a) | uint8_t(b)); }
[[nodiscard]] constexpr uint64_t has(Mod m, Mod bit) { return (uint8_t(m) & uint8_t(bit)) ? 1 : 0; }

enum class Cmp : uint8_t { kF = 0, kLt, kEq, kLe, kGt, kNe, kGe, kLtu = 9, kEqu, kLeu, kGtu, kNeu, kGeu, kT };
enum class Mufu : uint8_t { kCos = 0, kSin, kEx2, kLg2, kRcp, kRsq };
enum class Ipa : uint8_t { kLinear = 0, kPerspective = 1, kFlat = 2 };
enum class TexDim : uint8_t { k1d = 1, k2d = 2, k3d = 3 };

namespace sm20 {

enum class Unit : uint8_t { kFloat = 0, kImm32 = 2, kInt = 3, kMove = 4, kMem = 5, kTex = 6, kExec = 7 };

[[nodiscard]] constexpr Insn f(uint64_t v, unsigned lo) { return v << lo; }
[[nodiscard]] constexpr Insn reg(Reg r, unsigned lo) { return f(r.n & 63u, lo); }
// unit bits 0..2, opcode bits 58..63, guard predicate PT (emitPredicate :281)
[[nodiscard]] constexpr Insn base(Unit u, uint8_t opc) { return f(uint8_t(u), 0) | f(opc, 58) | f(7, 10); }
[[nodiscard]] constexpr bool fits_i20(uint32_t v) { return (v & 0xfff80000u) == 0 || (v & 0xfff80000u) == 0xfff80000u; }
[[nodiscard]] constexpr bool is_limm(const Src& s) {
    return (s.kind == Src::Kind::kImm && (s.v & 0xfffu)) || (s.kind == Src::Kind::kIImm && !fits_i20(s.v));
}
[[nodiscard]] constexpr bool valid(Reg r) { return r.n < 64; }
[[nodiscard]] constexpr uint64_t bit(Mod m, Mod b) { return (uint8_t(m) & uint8_t(b)) ? 1 : 0; }

// Second operand slot: GPR, c[] (setAddress16 :312) or 20-bit float / integer immediate (setImmediate :334)
[[nodiscard]] constexpr Insn src_b(const Src& s, unsigned cbuf_kind = 1) {
    switch (s.kind) {
    case Src::Kind::kReg:  return f(s.v & 63u, 26);
    case Src::Kind::kCBuf: return f(s.v & 0xffffu, 26) | f(s.bank & 15u, 42) | f(cbuf_kind, 46);
    case Src::Kind::kImm:  return f(s.v >> 12, 26) | f(3, 46);
    case Src::Kind::kIImm: return f(s.v & 0xfffffu, 26) | f(3, 46);
    }
    return kBadInsn;
}

[[nodiscard]] constexpr bool src_ok(const Src& s) {
    return s.kind == Src::Kind::kReg ? s.v < 64 : s.kind == Src::Kind::kCBuf ? s.bank < 16 : true;
}

// emitForm_A (:394): d, a, b [, c]; a c[] third source moves b to bits 49..54
[[nodiscard]] constexpr Insn form_a(Unit u, uint8_t opc, Reg d, Reg a, const Src& b) {
    if (!valid(d) || !valid(a) || !src_ok(b) || is_limm(b)) return kBadInsn;
    return base(u, opc) | reg(d, 14) | reg(a, 20) | src_b(b);
}

[[nodiscard]] constexpr Insn form_a(Unit u, uint8_t opc, Reg d, Reg a, const Src& b, const Src& c) {
    if (c.kind == Src::Kind::kImm || !src_ok(c)) return kBadInsn;
    if (c.kind == Src::Kind::kReg) return form_a(u, opc, d, a, b) | f(c.v, 49);
    if (b.kind != Src::Kind::kReg || !valid(d) || !valid(a) || !src_ok(b)) return kBadInsn;
    return base(u, opc) | reg(d, 14) | reg(a, 20) | src_b(c, 2) | f(b.v, 49);
}

// 32-bit immediate form (setImmediate LIMM :334)
[[nodiscard]] constexpr Insn form_limm(uint8_t opc, Reg d, Reg a, uint32_t imm) {
    if (!valid(d) || !valid(a)) return kBadInsn;
    return base(Unit::kImm32, opc) | reg(d, 14) | reg(a, 20) | f(imm, 26);
}

[[nodiscard]] constexpr uint32_t neg_bits(uint32_t v, bool neg) { return neg ? v ^ 0x80000000u : v; }

} // namespace sm20

[[nodiscard]] constexpr Insn with_pred(Insn i, Pred p) {
    using sm20::f;
    return i == kBadInsn ? i : (i & ~f(0xf, 10)) | f(p.n & 7u, 10) | f(p.neg, 13);
}

// emitNOP (:529)
[[nodiscard]] constexpr Insn nop() { return sm20::base(sm20::Unit::kMove, 0x10) | sm20::f(0xf, 5); }

// emitFlow OP_EXIT (:1471)
[[nodiscard]] constexpr Insn exit() { return sm20::base(sm20::Unit::kExec, 0x20) | sm20::f(0xf, 5); }

// emitFlow OP_DISCARD (:1473)
[[nodiscard]] constexpr Insn kil(Pred p = PT) {
    return with_pred(sm20::base(sm20::Unit::kExec, 0x26) | sm20::f(0xf, 5), p);
}

// emitMOV (:2021): GPR / c[] via 0x0a form B, immediates via 32-bit form 0x06; lanes = quad lane write mask
[[nodiscard]] constexpr Insn mov(Reg d, const Src& s, uint8_t lanes = 0xf) {
    using namespace sm20;
    if (!valid(d) || !src_ok(s) || lanes > 0xf) return kBadInsn;
    if (s.kind == Src::Kind::kImm || s.kind == Src::Kind::kIImm)
        return base(Unit::kImm32, 0x06) | f(lanes, 5) | reg(d, 14) | f(s.v, 26);
    return base(Unit::kMove, 0x0a) | f(lanes, 5) | reg(d, 14) | src_b(s);
}

// emitFADD (:666) + emitNegAbs12 (:235); ftz bit 5
[[nodiscard]] constexpr Insn fadd(Reg d, Reg a, const Src& b, Mod m = Mod::kNone) {
    using namespace sm20;
    if (b.kind == Src::Kind::kIImm) return kBadInsn;
    const Insn common = f(bit(m, Mod::kFtz), 5) | f(bit(m, Mod::kAbsA), 7) | f(bit(m, Mod::kNegA), 9);
    if (is_limm(b))
        return has(m, Mod::kSat) || bit(m, Mod::kAbsB)
                   ? kBadInsn
                   : form_limm(0x0a, d, a, neg_bits(b.v, has(m, Mod::kNegB))) | common;
    return form_a(Unit::kFloat, 0x14, d, a, b) | f(has(m, Mod::kSat), 49) | f(has(m, Mod::kNegB), 8) |
           f(bit(m, Mod::kAbsB), 6) | common;
}

// emitFMUL (:592); no abs modifiers, ftz bit 6, dnz (0 * x = 0) bit 7
[[nodiscard]] constexpr Insn fmul(Reg d, Reg a, const Src& b, Mod m = Mod::kNone) {
    using namespace sm20;
    if (b.kind == Src::Kind::kIImm || bit(m, Mod::kAbsA) || bit(m, Mod::kAbsB)) return kBadInsn;
    const bool neg = has(m, Mod::kNegA) ^ has(m, Mod::kNegB);
    const Insn common = f(has(m, Mod::kSat), 5) | f(bit(m, Mod::kDnz) ? 0 : bit(m, Mod::kFtz), 6) | f(bit(m, Mod::kDnz), 7);
    if (is_limm(b)) return form_limm(0x0c, d, a, neg_bits(b.v, neg)) | common;
    return form_a(Unit::kFloat, 0x16, d, a, b) | f(neg, 57) | common;
}

// emitFMAD (:537): d = a * b + c; no abs modifiers, ftz bit 6
[[nodiscard]] constexpr Insn ffma(Reg d, Reg a, const Src& b, const Src& c, Mod m = Mod::kNone) {
    using namespace sm20;
    if (b.kind == Src::Kind::kIImm || is_limm(b) || bit(m, Mod::kAbsA) || bit(m, Mod::kAbsB)) return kBadInsn;
    return form_a(Unit::kFloat, 0x0c, d, a, b, c) | f(has(m, Mod::kSat), 5) | f(bit(m, Mod::kFtz), 6) |
           f(has(m, Mod::kNegA) ^ has(m, Mod::kNegB), 9) | f(has(m, Mod::kNegC), 8);
}

// emitSFnOp (:996)
[[nodiscard]] constexpr Insn mufu(Mufu op, Reg d, Reg a, Mod m = Mod::kNone) {
    using namespace sm20;
    if (!valid(d) || !valid(a)) return kBadInsn;
    return base(Unit::kFloat, 0x32) | reg(d, 14) | reg(a, 20) | f(uint8_t(op), 26) | f(has(m, Mod::kSat), 5);
}

// emitSET to predicate, F32 (:1167), cond code emitCondCode (:243); combine with PT
[[nodiscard]] constexpr Insn fsetp(Pred d, Cmp cc, Reg a, const Src& b, Mod m = Mod::kNone) {
    using namespace sm20;
    if (!valid(a) || !src_ok(b) || is_limm(b) || d.n > 7) return kBadInsn;
    return base(Unit::kFloat, 0x08) | f(7, 14) | f(d.n, 17) | reg(a, 20) | src_b(b) | f(7, 49) |
           f(uint8_t(cc), 55) | f(has(m, Mod::kNegB), 8) | f(has(m, Mod::kNegA), 9) | f(bit(m, Mod::kAbsB), 6) |
           f(bit(m, Mod::kAbsA), 7) | f(bit(m, Mod::kFtz), 59);
}

// emitVFETCH (:1650): d..d+comps-1 = a[addr]; hi word 0x06000000 (bit 57 set, unlike NAK sm20.rs)
[[nodiscard]] constexpr Insn ald(Reg d, uint16_t addr, unsigned comps) {
    using namespace sm20;
    if (!valid(d) || comps - 1 > 3 || addr >= 0x400 || (addr & 3)) return kBadInsn;
    return base(Unit::kTex, 0x01) | f(1, 57) | f(comps - 1, 5) | reg(d, 14) | reg(RZ, 20) | reg(RZ, 26) | f(addr, 32);
}

// emitEXPORT (:1670): a[addr] = s..s+comps-1; hi word 0x0a000000
[[nodiscard]] constexpr Insn ast(uint16_t addr, Reg s, unsigned comps) {
    using namespace sm20;
    if (!valid(s) || comps - 1 > 3 || addr >= 0x400 || (addr & ((comps == 3 ? 4 : comps) * 4 - 1))) return kBadInsn;
    return base(Unit::kTex, 0x02) | f(1, 57) | f(comps - 1, 5) | reg(RZ, 20) | reg(s, 26) | f(addr, 32) | reg(RZ, 49);
}

// emitINTERP (:1759) + emitInterpMode (:1725); perspective multiplies by w (PINTERP)
[[nodiscard]] constexpr Insn ipa(Reg d, uint16_t addr, Ipa mode, Reg w = RZ, Mod m = Mod::kNone) {
    using namespace sm20;
    if (!valid(d) || !valid(w) || (addr & 3) || (mode == Ipa::kPerspective) == (w.n == RZ.n)) return kBadInsn;
    return base(Unit::kFloat, 0x30) | f(has(m, Mod::kSat), 5) | f(uint8_t(mode), 6) | reg(d, 14) | reg(RZ, 20) |
           reg(w, 26) | f(addr, 32) | f(0x3f, 49);
}

// emitTEX (:1321), OP_TEX, p-mode, no lod/offset/shadow
[[nodiscard]] constexpr Insn tex(Reg d, Reg coord, uint8_t tic, uint8_t tsc, uint8_t mask = 0xf,
                                 TexDim dim = TexDim::k2d) {
    using namespace sm20;
    if (!valid(d) || !valid(coord) || tsc > 31 || !mask || mask > 0xf) return kBadInsn;
    return base(Unit::kTex, 0x20) | f(1, 8) | reg(d, 14) | reg(coord, 20) | reg(RZ, 26) | f(tic, 32) | f(tsc, 40) |
           f(mask, 46) | f(uint8_t(dim) - 1u, 52);
}

// --- Encoders for the shader compiler (cg/); field layouts cross-checked with NAK sm20.rs ---
enum class Rnd : uint8_t { kN = 0, kM = 1, kP = 2, kZ = 3 };
enum class LogicOp : uint8_t { kAnd = 0, kOr = 1, kXor = 2, kPassB = 3 };
enum class TexOp : uint8_t { kTex = 0x20, kTld = 0x24, kTxd = 0x38 };
enum class TexLod : uint8_t { kAuto = 0, kZero = 1, kBias = 2, kLod = 3 };
enum class TexHwDim : uint8_t { k1d = 0, k1dArray = 1, k2d = 2, k2dArray = 3, k3d = 4, kCube = 6, kCubeArray = 7 };

// emitMINMAX (:1022) F32: predicate PT selects min, !PT max
[[nodiscard]] constexpr Insn fmnmx(Reg d, Reg a, const Src& b, bool max, Mod m = Mod::kNone) {
    using namespace sm20;
    if (b.kind == Src::Kind::kIImm || is_limm(b)) return kBadInsn;
    return form_a(Unit::kFloat, 0x02, d, a, b) | f(bit(m, Mod::kFtz), 5) | f(bit(m, Mod::kAbsB), 6) |
           f(bit(m, Mod::kAbsA), 7) | f(has(m, Mod::kNegB), 8) | f(has(m, Mod::kNegA), 9) | f(7, 49) | f(max, 52);
}

// emitSET to predicate, integer (:1167): bit 5 signed
[[nodiscard]] constexpr Insn isetp(Pred d, Cmp cc, Reg a, const Src& b, bool sgn) {
    using namespace sm20;
    if (!valid(a) || !src_ok(b) || b.kind == Src::Kind::kImm || is_limm(b) || d.n > 7 || uint8_t(cc) > 7)
        return kBadInsn;
    return base(Unit::kInt, 0x06) | f(sgn, 5) | f(7, 14) | f(d.n, 17) | reg(a, 20) | src_b(b) | f(7, 49) |
           f(uint8_t(cc), 55);
}

// emitUADD (:718): IADD / IADD32I, neg bits 8 (b) and 9 (a); a 32-bit immediate folds the b negation
[[nodiscard]] constexpr Insn iadd(Reg d, Reg a, const Src& b, bool neg_a = false, bool neg_b = false) {
    using namespace sm20;
    if (b.kind == Src::Kind::kImm || (neg_a && neg_b)) return kBadInsn;
    if (is_limm(b)) return form_limm(0x02, d, a, neg_b ? 0u - b.v : b.v) | f(neg_a, 9);
    return form_a(Unit::kInt, 0x12, d, a, b) | f(neg_b, 8) | f(neg_a, 9);
}

// emitUMUL (:643): low or high 32 bits, signedness bits 5 / 7
[[nodiscard]] constexpr Insn imul(Reg d, Reg a, const Src& b, bool hi = false, bool sgn = false) {
    using namespace sm20;
    if (b.kind == Src::Kind::kImm) return kBadInsn;
    const Insn mods = f(sgn, 5) | f(hi, 6) | f(sgn, 7);
    if (is_limm(b)) return form_limm(0x04, d, a, b.v) | mods;
    return form_a(Unit::kInt, 0x14, d, a, b) | mods;
}

// emitShift (:966): wrap (bit 9) masks the shift count to 5 bits
[[nodiscard]] constexpr Insn shl(Reg d, Reg a, const Src& b, bool wrap = true) {
    using namespace sm20;
    if (b.kind == Src::Kind::kImm) return kBadInsn;
    return form_a(Unit::kInt, 0x18, d, a, b) | f(wrap, 9);
}
[[nodiscard]] constexpr Insn shr(Reg d, Reg a, const Src& b, bool sgn, bool wrap = true) {
    using namespace sm20;
    if (b.kind == Src::Kind::kImm) return kBadInsn;
    return form_a(Unit::kInt, 0x16, d, a, b) | f(sgn, 5) | f(wrap, 9);
}

// emitLogicOp (:865): LOP / LOP32I, not bits 8 (b) and 9 (a)
[[nodiscard]] constexpr Insn lop(Reg d, LogicOp op, Reg a, const Src& b, bool not_a = false, bool not_b = false) {
    using namespace sm20;
    if (b.kind == Src::Kind::kImm) return kBadInsn;
    if (is_limm(b)) {
        if (op == LogicOp::kPassB) return kBadInsn;
        return form_limm(0x0e, d, a, not_b ? ~b.v : b.v) | f(uint8_t(op), 6) | f(not_a, 9);
    }
    return form_a(Unit::kInt, 0x1a, d, a, b) | f(uint8_t(op), 6) | f(not_b, 8) | f(not_a, 9);
}

// emitMINMAX (:1022) integer
[[nodiscard]] constexpr Insn imnmx(Reg d, Reg a, const Src& b, bool max, bool sgn) {
    using namespace sm20;
    if (b.kind == Src::Kind::kImm) return kBadInsn;
    return form_a(Unit::kInt, 0x02, d, a, b) | f(sgn, 5) | f(7, 49) | f(max, 52);
}

// emitSELP (:1275): d = p ? a : b
[[nodiscard]] constexpr Insn selp(Reg d, Reg a, const Src& b, Pred p) {
    using namespace sm20;
    if (b.kind == Src::Kind::kImm || p.n > 7) return kBadInsn;
    return form_a(Unit::kMove, 0x08, d, a, b) | f(p.n, 49) | f(p.neg, 52);
}

// emitCVT (:1081): F2F (0x04), F2I (0x05), I2F (0x06), I2I (0x07); sizes log2(bytes) at 20 (dst) / 23 (src)
[[nodiscard]] constexpr Insn cvt_base(uint8_t opc, Reg d, const Src& s, unsigned dbytes = 4) {
    using namespace sm20;
    if (!valid(d) || !src_ok(s) || is_limm(s) || (dbytes != 2 && dbytes != 4)) return kBadInsn;
    return base(Unit::kMove, opc) | reg(d, 14) | src_b(s) | f(dbytes == 2 ? 1 : 2, 20) | f(2, 23);
}
[[nodiscard]] constexpr Insn f2f(Reg d, const Src& s, Rnd r, bool int_rnd, Mod m = Mod::kNone) {
    using namespace sm20;
    if (s.kind == Src::Kind::kIImm) return kBadInsn;
    return cvt_base(0x04, d, s) | f(has(m, Mod::kSat), 5) | f(bit(m, Mod::kAbsA), 6) | f(int_rnd, 7) |
           f(has(m, Mod::kNegA), 8) | f(uint8_t(r), 49) | f(bit(m, Mod::kFtz), 55);
}
[[nodiscard]] constexpr Insn f2i(Reg d, const Src& s, bool sgn, Rnd r, Mod m = Mod::kNone, unsigned dbytes = 4) {
    using namespace sm20;
    if (s.kind == Src::Kind::kIImm) return kBadInsn;
    return cvt_base(0x05, d, s, dbytes) | f(has(m, Mod::kSat), 5) | f(bit(m, Mod::kAbsA), 6) | f(sgn, 7) |
           f(has(m, Mod::kNegA), 8) | f(uint8_t(r), 49) | f(bit(m, Mod::kFtz), 55);
}
[[nodiscard]] constexpr Insn i2f(Reg d, const Src& s, bool sgn, Rnd r = Rnd::kN) {
    using namespace sm20;
    if (s.kind == Src::Kind::kImm) return kBadInsn;
    return cvt_base(0x06, d, s) | f(sgn, 9) | f(uint8_t(r), 49);
}
[[nodiscard]] constexpr Insn i2i(Reg d, const Src& s, bool sgn, bool abs, bool neg) {
    using namespace sm20;
    if (s.kind == Src::Kind::kImm) return kBadInsn;
    return cvt_base(0x07, d, s) | f(abs, 6) | f(sgn, 7) | f(neg, 8) | f(sgn, 9);
}

// emitPreOp (:980): RRO.SINCOS / RRO.EX2 range reduction before MUFU
[[nodiscard]] constexpr Insn rro(Reg d, const Src& s, bool ex2, Mod m = Mod::kNone) {
    using namespace sm20;
    if (!valid(d) || !src_ok(s) || s.kind == Src::Kind::kIImm || is_limm(s)) return kBadInsn;
    return base(Unit::kFloat, 0x18) | reg(d, 14) | src_b(s) | f(ex2, 5) | f(bit(m, Mod::kAbsA), 6) |
           f(has(m, Mod::kNegA), 8);
}

// emitINTERP with sample location: centroid in bits 8..9
[[nodiscard]] constexpr Insn ipa(Reg d, uint16_t addr, Ipa mode, Reg w, bool centroid) {
    const Insn i = ipa(d, addr, mode, w);
    return i == kBadInsn ? i : i | sm20::f(centroid, 8);
}

// emitLOAD c[] indexed (:1938): d = c[bank][idx + off], 32-bit
[[nodiscard]] constexpr Insn ldc(Reg d, Reg idx, uint8_t bank, uint16_t off) {
    using namespace sm20;
    if (!valid(d) || !valid(idx) || bank > 15 || (off & 3)) return kBadInsn;
    return base(Unit::kTex, 0x05) | f(4, 5) | reg(d, 14) | reg(idx, 20) | f(off, 26) | f(bank, 42);
}

// emitLOAD / emitSTORE l[] (:1871): 32-bit, 24-bit immediate offset added to addr
[[nodiscard]] constexpr Insn ldl(Reg d, Reg addr, uint32_t off) {
    using namespace sm20;
    if (!valid(d) || !valid(addr) || off > 0xffffff || (off & 3)) return kBadInsn;
    return base(Unit::kMem, 0x30) | f(4, 5) | reg(d, 14) | reg(addr, 20) | f(off, 26);
}
[[nodiscard]] constexpr Insn stl(Reg addr, uint32_t off, Reg data) {
    using namespace sm20;
    if (!valid(data) || !valid(addr) || off > 0xffffff || (off & 3)) return kBadInsn;
    return base(Unit::kMem, 0x32) | f(4, 5) | reg(data, 14) | reg(addr, 20) | f(off, 26);
}

// emitTEX (:1321) p-mode: s0 = [layer] coords, s1 = lod/bias, depth reference (or TXD derivatives)
[[nodiscard]] constexpr Insn texop(TexOp op, Reg d, Reg s0, Reg s1, uint8_t tic, uint8_t tsc, uint8_t mask,
                                   TexHwDim dim, bool shadow, TexLod lod, bool deriv_all = false) {
    using namespace sm20;
    if (!valid(d) || !valid(s0) || !valid(s1) || tsc > 31 || !mask || mask > 0xf) return kBadInsn;
    if ((op == TexOp::kTld && lod != TexLod::kZero && lod != TexLod::kLod) || (op == TexOp::kTxd && lod != TexLod::kAuto))
        return kBadInsn;
    const unsigned lodf = op == TexOp::kTld ? (lod == TexLod::kLod ? 1 : 0) : uint8_t(lod);
    return base(Unit::kTex, uint8_t(op)) | f(1, 8) | reg(d, 14) | reg(s0, 20) | reg(s1, 26) | f(tic, 32) | f(tsc, 40) |
           f(deriv_all, 45) | f(mask, 46) | f(uint8_t(dim), 51) | f(shadow && op != TexOp::kTld, 56) | f(lodf, 57);
}

// emitTXQ (:1402) TXQ_DIMS: (width, height, depth/layers, levels) for lod s0
[[nodiscard]] constexpr Insn txq(Reg d, Reg s0, uint8_t tic, uint8_t tsc, uint8_t mask) {
    using namespace sm20;
    if (!valid(d) || !valid(s0) || tsc > 31 || !mask || mask > 0xf) return kBadInsn;
    return base(Unit::kTex, 0x30) | f(1, 7) | reg(d, 14) | reg(s0, 20) | reg(RZ, 26) | f(tic, 32) | f(tsc, 40) |
           f(mask, 46);
}

// emitQUADOP (:1436): d = qop[lane](a from source lane or swap partner, b); qop 2 bits per lane, UL at 6..7
[[nodiscard]] constexpr Insn quadop(Reg d, Reg a, Reg b, uint8_t qop, uint8_t lane) {
    using namespace sm20;
    if (!valid(d) || !valid(a) || !valid(b) || lane > 5) return kBadInsn;
    return base(Unit::kFloat, 0x12) | f(lane, 6) | f(1, 9) | reg(d, 14) | reg(a, 20) | reg(b, 26) | f(qop, 32);
}
inline constexpr uint8_t kQopDdx = 0x99, kQopDdy = 0xa5; // emitInstruction OP_DFDX / OP_DFDY (:2888)
inline constexpr uint8_t kLaneSwapH = 4, kLaneSwapV = 5;

// emitFlow (:1449): relative targets are byte offsets from the next instruction, bits 26..49
[[nodiscard]] constexpr Insn flow_rel(uint8_t opc, int32_t rel, bool cc) {
    using namespace sm20;
    return base(Unit::kExec, opc) | f(cc ? 0xf : 0, 5) | f(uint32_t(rel) & 0xffffffu, 26);
}
[[nodiscard]] constexpr Insn bra(int32_t rel) { return flow_rel(0x10, rel, true); }
[[nodiscard]] constexpr Insn ssy(int32_t rel) { return flow_rel(0x18, rel, false); }
[[nodiscard]] constexpr Insn pbk(int32_t rel) { return flow_rel(0x1a, rel, false); }
[[nodiscard]] constexpr Insn pcnt(int32_t rel) { return flow_rel(0x1c, rel, false); }
[[nodiscard]] constexpr Insn brk() { return sm20::base(sm20::Unit::kExec, 0x2a) | sm20::f(0xf, 5); }
[[nodiscard]] constexpr Insn cont() { return sm20::base(sm20::Unit::kExec, 0x2c) | sm20::f(0xf, 5); }
[[nodiscard]] constexpr Insn quadon() { return sm20::base(sm20::Unit::kExec, 0x30); }
[[nodiscard]] constexpr Insn quadpop() { return sm20::base(sm20::Unit::kExec, 0x32); }
// OP_JOIN as NOP with the join bit (:2909): reconverge at the pending SSY target
[[nodiscard]] constexpr Insn nop_sync() { return nop() | sm20::f(1, 4); }

// Caller-owned word buffer; any overflow or invalid encoding latches !ok()
class CodeBuf {
public:
    constexpr CodeBuf(uint32_t* w, size_t cap) : w_(w), cap_(cap) {}
    void word(uint32_t v);
    void put(Insn i);
    [[nodiscard]] size_t size() const { return n_; }
    [[nodiscard]] bool ok() const { return ok_; }

private:
    uint32_t* w_;
    size_t    cap_;
    size_t    n_  = 0;
    bool      ok_ = true;
};

template <class T> struct View {
    const T* p = nullptr;
    size_t   n = 0;
    [[nodiscard]] constexpr const T* begin() const { return p; }
    [[nodiscard]] constexpr const T* end() const { return p + n; }
};

// --- Shader program header (GF100_SHADER_HEADER_SIZE, nvc0_program.h:19) ---
inline constexpr size_t kSphWords = 20;
struct Sph { uint32_t w[kSphWords]{}; };

enum class SphInterp : uint8_t { kFlat = 1, kPerspective = 2, kLinear = 3 }; // nvc0_program.c:422

// Per generic slot component masks; index i = a[0x80 + 16 * i]
struct VpIo {
    View<uint8_t> attr_in;  // vertex attribute i (VERTEX_ATTRIB_FORMAT(i))
    View<uint8_t> var_out;  // generic varying i
    bool          pos_out = true;
};

struct FpVarying {
    uint8_t   mask;
    SphInterp mode;
};

struct FpIo {
    View<FpVarying> var_in;
    bool            pos_z      = false;
    bool            kills      = false;
    bool            depth_out  = false;
    uint8_t         color_rts  = 1;    // bit per written render target (vec4 each)
    bool            broadcast  = true; // color0 to all RTs (SPH MRT_ENABLE)
};

[[nodiscard]] bool sph_vp(Sph& h, const VpIo& io);
[[nodiscard]] bool sph_fp(Sph& h, const FpIo& io);

// --- Built-in fixed-function shaders ---
// Vertex buffer layout (float unless noted), VERTEX_ATTRIB_FORMAT index:
enum VtxAttr : uint8_t {
    kAttrPos    = 0, // x_screen, y_screen, z (0..1), rhw     4 x f32
    kAttrColor0 = 1, // diffuse  0xAARRGGBB                  4 x u8 unorm, BGRA swizzle
    kAttrColor1 = 2, // specular 0xAARRGGBB                  4 x u8 unorm, BGRA swizzle
    kAttrTex0   = 3, // u0, v0 (not divided by w)            2 x f32
    kAttrTex1   = 4, // u1, v1                               2 x f32
};

// VP output / FP input generic varying slots
enum Varying : uint8_t { kVarColor0 = 0, kVarColor1 = 1, kVarTex0 = 2, kVarTex1 = 3 };

// Constant buffer c0[] shared by VP (CB_BIND stage 0) and FP (stage 4)
namespace cb {
inline constexpr uint8_t  kBank      = 0;
inline constexpr uint16_t kVpScale   = 0x00; // vec4: ndc = pos.xyz * scale + offset
inline constexpr uint16_t kVpOffset  = 0x10; // vec4
inline constexpr uint16_t kFogColor  = 0x20; // vec4 r,g,b,-
inline constexpr uint16_t kFogEnd    = 0x30; // f = sat((end - c) * scale)
inline constexpr uint16_t kFogScale  = 0x34; // 1 / (end - start)
inline constexpr uint16_t kAlphaRef  = 0x38; // shader alpha kill reference
inline constexpr uint32_t kSize      = 0x100; // CB_SIZE granularity (nvc0_transfer.c:587)
} // namespace cb

enum class TexEnv : uint8_t { kModulate, kModulate2x, kAdd, kReplace, kDecal };
enum class FogSrc : uint8_t { kNone, kW, kZ, kSpecAlpha }; // kSpecAlpha: f = specular.a (WARP)

struct VpDesc {
    bool    color1    = false;
    uint8_t texcoords = 0; // 0..2
};

struct FpDesc {
    uint8_t textures   = 0; // 0..2, TIC/TSC slot i = texture unit i
    TexEnv  env0       = TexEnv::kModulate;
    TexEnv  env1       = TexEnv::kModulate;
    bool    color_sum  = false;
    FogSrc  fog        = FogSrc::kNone;
    Cmp     alpha_kill = Cmp::kF; // discard when (alpha cmp c0[kAlphaRef]); kF = off
};

struct Built {
    size_t  words = 0; // SPH + code, 0 on failure
    uint8_t gprs  = 0; // SP_GPR_ALLOC value
};

inline constexpr size_t kMaxProgramWords = kSphWords + 2 * 96;
inline constexpr uint32_t kProgramAlign  = 0x40; // SP_START_ID alignment (nvc0_program.c:776)

[[nodiscard]] Built nvf_build_vp(uint32_t* out, size_t cap, const VpDesc& d);
[[nodiscard]] Built nvf_build_fp(uint32_t* out, size_t cap, const FpDesc& d);

} // namespace fb::nvf
