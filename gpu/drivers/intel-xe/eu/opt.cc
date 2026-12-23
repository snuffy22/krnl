// Intel EU shader compiler: copy propagation, compare and bit field simplification, dead code, constant registers
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/intel-xe/eu/live.h"

namespace fb::xe::eu::cg {
namespace {

constexpr const char kNoMem[] = "out of memory";

bool one_source(Op op) {
    switch (op) {
    case Op::kMov: case Op::kNot: case Op::kFrc: case Op::kRndd: case Op::kRnde: case Op::kRndz: case Op::kRndu: case Op::kLzd:
    case Op::kFbh: case Op::kFbl: case Op::kCbit: case Op::kBfrev: return true;
    default: return false;
    }
}
bool two_sources(const Inst& i) {
    return !is_3src(i.op) && !one_source(i.op) && !is_send(i.op) && !is_flow(i.op) && i.op != Op::kMath && i.op != Op::kSync &&
           i.op != Op::kNop;
}
bool logic(Op op) { return op == Op::kAnd || op == Op::kOr || op == Op::kXor || op == Op::kNot; }
bool int32(Type t) { return t == Type::kD || t == Type::kUD; }

// <8;8,1> dwords from the start of a GRF: one per channel
bool plain(const Reg& r) {
    return r.is_grf() && !r.subnr && r.vstride == 8 && r.width == 8 && r.hstride == 1 && type_size(r.type) == 4;
}

// <4;4,0>: a component of the vec4 each group of four channels belongs to
bool splat(const Reg& r) { return r.is_grf() && r.vstride == 4 && r.width == 4 && !r.hstride; }
// <4;1,0>: the first channel of every group of four
bool leaders(const Reg& r) { return r.is_grf() && !r.subnr && r.vstride == 4 && r.width == 1 && type_size(r.type) == 4; }

// Mirrored condition for exchanged operands
uint8_t mirror(uint8_t cm) {
    switch (cm) {
    case kCmG: return kCmL;
    case kCmL: return kCmG;
    case kCmGe: return kCmLe;
    case kCmLe: return kCmGe;
    default: return cm;
    }
}

struct Pass {
    Vec<VInst>& code;
    Vec<VReg>& regs;
    const uint32_t payload, simd;
    const bool in_place;
    const Gen& g;
    Vec<CfgBlock> bl;
    Vec<CfgEdge> edges;
    Vec<uint32_t> block_of;
    Vec<uint32_t> ndef, nuse, first; // definitions, uses and first reference per register
    Vec<uint8_t> drop;

    uint32_t width() const { return simd / 8; }
    // Writes one dword per channel of a whole value
    bool whole(const VInst& v) const {
        return v.vd != kNoV && regs[v.vd].kind == RegKind::kValue && !v.partial && !v.i.pred && plain(v.i.dst) && !v.i.dst.nr &&
               v.i.exec == simd && !v.i.group && regs[v.vd].size == width();
    }

    const char* count() {
        if (const char* e = blocks_of(code, bl, edges, block_of)) return e;
        ndef.clear(), nuse.clear(), first.clear(), drop.clear();
        if (!ndef.resize(regs.size()) || !nuse.resize(regs.size()) || !first.resize(regs.size()) || !drop.resize(code.size()))
            return kNoMem;
        for (uint32_t& x : first) x = kNoV;
        for (uint32_t ip = 0; ip < code.size(); ++ip) {
            const VInst& v = code[ip];
            for (uint32_t s = 0; s < 3; ++s)
                if (v.vs[s] != kNoV) {
                    ++nuse[v.vs[s]];
                    if (first[v.vs[s]] == kNoV) first[v.vs[s]] = ip;
                }
            if (v.vd == kNoV) continue;
            ++ndef[v.vd];
            if (first[v.vd] == kNoV) first[v.vd] = ip;
        }
        return nullptr;
    }
    void sweep() {
        size_t n = 0;
        for (size_t k = 0; k < code.size(); ++k)
            if (!drop[k]) code[n++] = code[k];
        code.resize(n);
    }

    // --- one register per value where a value stays within its block ---

    const char* split() {
        Nodes N{regs, payload, g.mrfs, {}, {}};
        Liveness L;
        if (!N.init()) return kNoMem;
        if (const char* e = liveness(code, N, L)) return e;
        const uint32_t n = static_cast<uint32_t>(regs.size());
        Vec<uint32_t> name;
        Vec<uint8_t> later; // the value before the current point is still wanted at the end of the block
        Vec<uint8_t> own;   // definitions that get a register of their own
        if (!name.resize(n) || !later.resize(n) || !own.resize(code.size())) return kNoMem;
        for (uint32_t b = 0; b < L.bl.size(); ++b) {
            for (uint8_t& x : later) x = 0;
            for_bits(L.out.row(b), L.out.words, [&](uint32_t u) {
                if (N.node_of[u] < n) later[N.node_of[u]] = 1;
            });
            for (uint32_t ip = L.bl[b].end + 1; ip-- > L.bl[b].start;)
                if (whole(code[ip]) && !code[ip].i.nomask) own[ip] = !later[code[ip].vd], later[code[ip].vd] = 0;
            for (uint32_t x = 0; x < n; ++x) name[x] = x;
            for (uint32_t ip = L.bl[b].start; ip <= L.bl[b].end; ++ip) {
                VInst& v = code[ip];
                for (uint32_t& x : v.vs)
                    if (x != kNoV) x = name[x];
                if (v.vd == kNoV) continue;
                if (whole(v) && !v.i.nomask) {
                    const uint32_t x = v.vd;
                    name[x] = x;
                    if (own[ip] && ndef[x] > 1) name[x] = static_cast<uint32_t>(regs.size()), regs.push(VReg(regs[x]));
                }
                v.vd = name[v.vd];
            }
        }
        return regs.failed() ? kNoMem : nullptr;
    }

    // --- copies ---

    struct Copy {
        Reg r;                 // what the register is a copy of
        uint32_t v = kNoV;
        uint32_t block = kNoV; // kNoV: valid everywhere after the copy
        bool set = false;
    };
    Vec<Copy> copy;
    Vec<uint32_t> local; // registers with copies valid in the current block

    bool raw_copy(const VInst& v) const {
        const Reg &d = v.i.dst, &s = v.i.src[0];
        if (v.i.op != Op::kMov || !whole(v) || v.i.sat || v.i.cmod || type_size(s.type) != 4 || s.indirect) return false;
        if (d.type != s.type && !(int32(d.type) && int32(s.type))) return false;
        if (s.is_imm()) return d.type == s.type || int32(s.type);
        if (!s.is_grf() || (v.vs[0] == kNoV && s.nr >= payload)) return false;
        if ((s.neg || s.abs) && s.type != Type::kF) return false;
        if (v.vs[0] != kNoV && regs[v.vs[0]].kind == RegKind::kResponse && !in_place) return false;
        return plain(s) || splat(s) || (!s.vstride && s.width == 1 && !s.hstride);
    }

    void exchange(VInst& v) {
        const Reg r = v.i.src[0];
        v.i.src[0] = v.i.src[1], v.i.src[1] = r;
        const uint32_t x = v.vs[0];
        v.vs[0] = v.vs[1], v.vs[1] = x;
    }

    bool use(VInst& v, uint32_t s, const Copy& c) {
        Inst& i = v.i;
        Reg& u = i.src[s];
        if (is_send(i.op) || is_flow(i.op)) return false;
        const bool mods = u.neg || u.abs;
        if (i.op == Op::kMath && g.verx10 < 70 && !(plain(u) && plain(c.r) && !c.r.neg && !c.r.abs)) return false; // whole registers only
        if (c.r.is_imm()) {
            if (!(plain(u) || leaders(u)) || i.align16 || logic(i.op) * mods) return false;
            uint32_t x = static_cast<uint32_t>(c.r.imm);
            if (u.type == Type::kF) x = (u.abs ? x & 0x7fffffffu : x) ^ (u.neg ? 0x80000000u : 0);
            else if (mods) return false;
            bool swap = false;
            if (two_sources(i)) {
                if (i.src[!s].is_imm()) return false;
                if (!s) {
                    const bool sel = i.op == Op::kSel, ok = i.op == Op::kAdd || i.op == Op::kMul || i.op == Op::kAnd ||
                                                            i.op == Op::kOr || i.op == Op::kXor || i.op == Op::kCmp || sel;
                    if (!ok || type_size(i.src[1].type) != 4 || (i.op == Op::kMul && u.type != Type::kF)) return false;
                    swap = true;
                }
            } else if (!is_3src(i.op) && i.op != Op::kMov && i.op != Op::kMath) { // the last two through lower_constants()
                return false;
            }
            const Type t = u.type;
            u = imm_ud(x), u.type = t;
            v.vs[s] = kNoV;
            if (swap) {
                exchange(v);
                if (i.op == Op::kCmp) i.cmod = mirror(i.cmod);
                if (i.op == Op::kSel && i.pred) i.pred_inv = !i.pred_inv;
            }
            return true;
        }
        const bool fixed = !c.r.hstride, cmods = c.r.neg || c.r.abs; // fixed: a region of its own instead of a whole register
        if (!plain(u) && (cmods || (fixed && !leaders(u)))) return false;
        if (fixed && (i.align16 || (splat(c.r) && i.op == Op::kMath))) return false;
        if (cmods && (u.type != Type::kF || logic(i.op))) return false;
        Reg n = u;
        if (fixed) n = c.r, n.type = u.type, n.neg = u.neg, n.abs = u.abs, n.width = leaders(u) ? uint8_t{1} : c.r.width;
        else n.nr = static_cast<uint8_t>(u.nr + c.r.nr);
        if (cmods && !u.abs) n.abs = c.r.abs, n.neg = c.r.neg != u.neg;
        u = n, v.vs[s] = c.v;
        return true;
    }

    const char* copies(bool& changed) {
        copy.clear(), local.clear();
        if (!copy.resize(regs.size())) return kNoMem;
        uint32_t depth = 0, block = kNoV;
        for (uint32_t ip = 0; ip < code.size(); ++ip) {
            VInst& v = code[ip];
            if (block_of[ip] != block) {
                block = block_of[ip];
                for (const uint32_t x : local) copy[x].set = copy[x].block == kNoV && copy[x].set;
                local.clear();
            }
            depth -= v.i.op == Op::kEndif || v.i.op == Op::kWhile;
            for (uint32_t s = 0; s < 3; ++s)
                if (v.vs[s] != kNoV && copy[v.vs[s]].set) changed |= use(v, s, copy[v.vs[s]]);
            depth += v.i.op == Op::kIf || v.i.op == Op::kDo;
            if (v.vd == kNoV) continue;
            copy[v.vd].set = false;
            for (const uint32_t x : local)
                if (copy[x].v == v.vd) copy[x].set = false;
            if (!raw_copy(v) || v.vs[0] == v.vd) continue;
            // outside flow control a single definition holds for the rest of the program
            const bool global = !depth && ndef[v.vd] == 1 && first[v.vd] == ip && (v.vs[0] == kNoV || ndef[v.vs[0]] == 1);
            copy[v.vd] = {v.i.src[0], v.vs[0], global ? kNoV : block, true};
            if (!global) local.push(v.vd);
        }
        return local.failed() ? kNoMem : nullptr;
    }

    // --- compares of a mask that the flag already holds ---

    static bool sets_flag(const Inst& i) { return i.dst.file == File::kArf && i.dst.nr == kArfFlag && !i.dst.subnr; } // MOV to f0.0
    static bool reads_flag(const Inst& i) { return i.src[0].file == File::kArf && i.src[0].nr == kArfFlag && !i.src[0].subnr; } // MOV from f0.0
    void flags() {
        uint32_t held = kNoV, block = kNoV; // register whose nonzero channels f0.0 selects (inv: whose zero channels)
        bool inv = false, flip = false;     // flip: the flag holds the opposite of what its readers expect
        for (uint32_t ip = 0; ip < code.size(); ++ip) {
            VInst& v = code[ip];
            Inst& i = v.i;
            if (block_of[ip] != block) block = block_of[ip], held = kNoV, flip = false;
            if (!i.flag && i.pred && flip) i.pred_inv = !i.pred_inv;
            if (sets_flag(i)) held = kNoV, flip = false;
            if (i.op == Op::kCmp && !i.flag) {
                const bool wide = !i.pred && i.exec == simd && !i.group && !i.nomask;
                const bool test = wide && i.dst.is_null() && v.vs[0] != kNoV && plain(i.src[0]) && !i.src[0].nr &&
                                  int32(i.src[0].type) && !i.src[0].neg && !i.src[0].abs && i.src[1].is_imm() && !i.src[1].imm &&
                                  (i.cmod == kCmZ || i.cmod == kCmNz);
                if (test && held == v.vs[0]) {
                    flip = inv != (i.cmod == kCmZ);
                    drop[ip] = 1;
                    continue;
                }
                flip = false;
                held = test ? v.vs[0] : whole(v) && wide ? v.vd : kNoV;
                inv = test && i.cmod == kCmZ;
                continue;
            }
            if (v.vd != kNoV && v.vd == held) held = kNoV;
        }
    }

    // A test of a register against zero whose flag serves one SEL becomes part of it
    void selects() {
        // Gen9 CSEL compares floats. Keep the integer zero test and predicated SEL for raw bits.
        if (!g.has(Op::kCsel) || g.verx10 == 90) return;
        uint32_t test = kNoV, reader = kNoV, block = kNoV;
        bool one = false;
        auto close = [&] {
            if (test != kNoV && one) {
                VInst &c = code[test], &v = code[reader];
                v.i.op = Op::kCsel, v.i.pred = kPredNone;
                v.i.cmod = (c.i.cmod == kCmZ) != v.i.pred_inv ? kCmZ : kCmNz, v.i.pred_inv = false;
                v.i.dst.type = v.i.src[0].type = v.i.src[1].type = Type::kD;
                v.i.src[2] = retype(c.i.src[0], Type::kD), v.vs[2] = c.vs[0];
                drop[test] = 1;
            }
            test = reader = kNoV, one = false;
        };
        for (uint32_t ip = 0; ip < code.size(); ++ip) {
            VInst& v = code[ip];
            const Inst& i = v.i;
            if (block_of[ip] != block) close(), block = block_of[ip];
            if (drop[ip]) continue;
            if (i.pred && !i.flag && test != kNoV) {
                const bool raw = i.op == Op::kSel && i.pred == kPredNormal && !i.sat && whole_select(v);
                one = raw && reader == kNoV, reader = ip;
                if (!raw) test = kNoV;
            }
            if (test != kNoV && v.vd != kNoV && v.vd == code[test].vs[0]) {
                if (reader == kNoV) test = kNoV;
            }
            if (reads_flag(i)) test = kNoV;
            if (sets_flag(i)) close();
            if (i.op != Op::kCmp || i.flag) continue;
            close();
            const Reg& a = i.src[0];
            if (!i.pred && i.exec == simd && !i.group && !i.nomask && i.dst.is_null() && v.vs[0] != kNoV && int32(a.type) && !a.neg &&
                !a.abs && i.src[1].is_imm() && !i.src[1].imm && (i.cmod == kCmZ || i.cmod == kCmNz))
                test = ip;
        }
        close();
    }
    bool whole_select(const VInst& v) const {
        VInst w = v;
        w.i.pred = kPredNone;
        return whole(w) && !v.i.src[0].neg && !v.i.src[0].abs && !v.i.src[1].neg && !v.i.src[1].abs && type_size(v.i.src[0].type) == 4 &&
               type_size(v.i.src[1].type) == 4;
    }

    // --- combining with the only definition of an operand ---

    // The instruction defining src s of code[ip] when it serves only this use and its operands are still the same
    VInst* feeder(uint32_t ip, uint32_t s) {
        const VInst& v = code[ip];
        const uint32_t x = v.vs[s];
        if (x == kNoV || ndef[x] != 1 || nuse[x] != 1 || !plain(v.i.src[s]) || v.i.src[s].nr || v.i.src[s].neg || v.i.src[s].abs)
            return nullptr;
        const uint32_t d = first[x];
        if (d >= ip || block_of[d] != block_of[ip] || drop[d] || !whole(code[d]) || code[d].i.nomask || code[d].i.sat) return nullptr;
        for (uint32_t k = d + 1; k < ip; ++k)
            for (uint32_t t = 0; t < 3; ++t)
                if (code[k].vd != kNoV && code[k].vd == code[d].vs[t]) return nullptr;
        return &code[d];
    }
    static bool by_imm(const VInst* f, Op op) {
        return f && f->i.op == op && int32(f->i.dst.type) && int32(f->i.src[0].type) && f->i.src[1].is_imm() && !f->i.src[0].is_imm() &&
               !f->i.src[0].neg && !f->i.src[0].abs;
    }
    void three(VInst& v, Op op, Type t, uint32_t a, uint32_t b, const VInst& from) {
        v.i.op = op, v.i.dst.type = t;
        v.i.src[0] = imm_ud(a), v.i.src[1] = imm_ud(b), v.i.src[2] = retype(from.i.src[0], t);
        v.i.src[0].type = v.i.src[1].type = t;
        v.vs[0] = v.vs[1] = kNoV, v.vs[2] = from.vs[0];
    }
    void combine() {
        for (uint32_t ip = 0; ip < code.size(); ++ip) {
            VInst& v = code[ip];
            if (drop[ip] || v.i.nomask || !whole(v) || !int32(v.i.dst.type) || v.i.sat) continue;
            VInst* f = feeder(ip, 0);
            const bool imm1 = v.i.src[1].is_imm();
            const uint32_t k = static_cast<uint32_t>(v.i.src[1].imm);
            if (v.i.op == Op::kAnd && g.has(Op::kBfe) && imm1 && by_imm(f, Op::kShr) && k && !(k & (k + 1)) && ~k) {
                const uint32_t at = static_cast<uint32_t>(f->i.src[1].imm) & 31, w = static_cast<uint32_t>(__builtin_popcount(k));
                if (!at) continue;
                three(v, Op::kBfe, Type::kUD, w < 32 - at ? w : 32 - at, at, *f);
                drop[f - code.data()] = 1;
            } else if (v.i.op == Op::kAsr && g.has(Op::kBfe) && imm1 && by_imm(f, Op::kShl)) {
                const uint32_t l = static_cast<uint32_t>(f->i.src[1].imm) & 31, r = k & 31;
                if (!l || r < l) continue;
                three(v, Op::kBfe, Type::kD, 32 - r, r - l, *f);
                drop[f - code.data()] = 1;
            } else if (v.i.op == Op::kOr && by_imm(f, Op::kAnd) && g.has(Op::kBfi2) && (simd == 8 || g.verx10 >= 80)) { // WaForceSIMD8ForBFIInstruction
                VInst* g = feeder(ip, 1);
                if (!by_imm(g, Op::kAnd) || static_cast<uint32_t>(f->i.src[1].imm) != ~static_cast<uint32_t>(g->i.src[1].imm)) continue;
                // BFI2: (src0 & src1) | (~src0 & src2)
                const VInst a = *f, b = *g;
                three(v, Op::kBfi2, Type::kUD, static_cast<uint32_t>(b.i.src[1].imm), 0, a);
                v.i.src[1] = retype(b.i.src[0], Type::kUD), v.vs[1] = b.vs[0];
                drop[f - code.data()] = drop[g - code.data()] = 1;
            }
        }
    }

    // --- values computed where their message wants them ---

    const char* payloads() {
        Vec<uint32_t> at, last; // payload and GRF a value moves to; last reference
        if (!at.resize(regs.size()) || !last.resize(regs.size())) return kNoMem;
        for (uint32_t& x : at) x = kNoV;
        Vec<uint8_t> apart, off; // referenced in more than one block
        Vec<uint8_t> stay;       // message registers cannot be read, and MATH cannot write them
        if (!apart.resize(regs.size()) || !off.resize(regs.size()) || !stay.resize(regs.size())) return kNoMem;
        for (uint32_t ip = 0; ip < code.size(); ++ip) {
            auto ref = [&](uint32_t x) {
                if (x != kNoV) last[x] = ip, apart[x] |= block_of[first[x]] != block_of[ip];
            };
            ref(code[ip].vd);
            if (g.mrfs && code[ip].vd != kNoV && code[ip].i.op == Op::kMath) stay[code[ip].vd] = 1;
            for (uint32_t s = 0; s < 3; ++s) ref(code[ip].vs[s]);
        }
        for (uint32_t ip = 0; ip < code.size(); ++ip) {
            const VInst& v = code[ip];
            const uint32_t x = v.vs[0];
            if (v.i.op != Op::kMov || v.vd == kNoV || x == kNoV || regs[v.vd].kind < RegKind::kPayload || regs[v.vd].kind > RegKind::kLastPayload)
                continue;
            const Reg &d = v.i.dst, &s = v.i.src[0];
            const VInst& def = code[first[x]];
            const bool raw = d.type == s.type || (int32(d.type) && int32(s.type));
            if (regs[x].kind != RegKind::kValue || stay[x] || (g.mrfs && nuse[x] != 1) || apart[x] || last[x] != ip || def.vd != x || def_reads(def) || !plain(s) || !plain(d) ||
                s.nr || s.neg || s.abs || !raw || v.i.sat || v.i.pred || v.i.nomask || v.i.group || v.i.exec != 8 * regs[x].size)
                continue;
            at[x] = v.vd, off[x] = d.nr, drop[ip] = 1;
        }
        for (uint32_t ip = 0; ip < code.size(); ++ip) {
            VInst& v = code[ip];
            auto move = [&](uint32_t& x, Reg& r) {
                if (x != kNoV && at[x] != kNoV) r.nr = static_cast<uint8_t>(r.nr + off[x]), x = at[x];
            };
            move(v.vd, v.i.dst);
            for (uint32_t s = 0; s < 3; ++s) move(v.vs[s], v.i.src[s]);
        }
        sweep();
        return nullptr;
    }

    // --- dead code ---

    const char* dead(bool& changed) {
        Nodes N{regs, payload, g.mrfs, {}, {}};
        Liveness L;
        if (!N.init()) return kNoMem;
        if (const char* e = liveness(code, N, L)) return e;
        drop.clear();
        if (!drop.resize(code.size())) return kNoMem;
        for (size_t b = 0; b < L.bl.size(); ++b) {
            uint32_t* live = L.out.row(b);
            bool flag = false; // f0.0 is read later in this block; no flag crosses blocks but the one of live pixels
            for (uint32_t ip = L.bl[b].end + 1; ip-- > L.bl[b].start;) {
                VInst& v = code[ip];
                if (v.vd != kNoV && !is_send(v.i.op)) {
                    bool used = false;
                    N.defs(v, [&](uint32_t u) { used |= bget(live, u); });
                    if (!used && v.i.op == Op::kCmp) v.i.dst = null_reg(v.i.dst.type), v.vd = kNoV, changed = true;
                    else if (!used) drop[ip] = 1;
                }
                if (v.i.op == Op::kCmp && !v.i.flag && v.vd == kNoV && !flag) drop[ip] = 1;
                if (drop[ip]) {
                    changed = true;
                    continue;
                }
                if (v.i.op == Op::kCmp && !v.i.flag && !v.i.pred && v.i.exec == simd) flag = false;
                if ((v.i.pred && !v.i.flag) || reads_flag(v.i)) flag = true;
                if (!def_reads(v)) N.defs(v, [&](uint32_t u) { bclr(live, u); });
                N.uses(v, [&](uint32_t u) { bset(live, u); });
            }
        }
        sweep();
        return nullptr;
    }
};

} // namespace

const char* optimize(Vec<VInst>& code, Vec<VReg>& regs, uint32_t payload, uint32_t simd, bool in_place, const Gen& g) {
    if (regs.empty()) return nullptr;
    {
        Pass p{code, regs, payload, simd, in_place, g, {}, {}, {}, {}, {}, {}, {}, {}, {}};
        if (const char* e = p.count()) return e;
        if (const char* e = p.split()) return e;
    }
    bool changed = true;
    for (uint32_t round = 0; changed && round < 8; ++round) {
        changed = false;
        Pass p{code, regs, payload, simd, in_place, g, {}, {}, {}, {}, {}, {}, {}, {}, {}};
        if (const char* e = p.count()) return e;
        if (const char* e = p.copies(changed)) return e;
        if (const char* e = p.count()) return e;
        p.flags(), p.selects(), p.combine();
        for (const uint8_t d : p.drop) changed |= d != 0;
        p.sweep();
        if (const char* e = p.dead(changed)) return e;
    }
    if (!in_place) return nullptr;
    Pass p{code, regs, payload, simd, in_place, g, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    if (const char* e = p.count()) return e;
    return p.payloads();
}

const char* lower_constants(Vec<VInst>& code, Vec<VReg>& regs) {
    Vec<uint32_t> value, pool;
    for (VInst& v : code) {
        const bool all = is_3src(v.i.op) || v.i.op == Op::kMath;
        for (uint32_t s = 0; s < 3; ++s) {
            Reg& r = v.i.src[s];
            const uint32_t n = r.type == Type::kDF ? 2 : 1;
            const uint32_t want[2] = {static_cast<uint32_t>(r.imm), static_cast<uint32_t>(r.imm >> 32)};
            if (!r.is_imm() || (!all && n == 1)) continue;
            auto has = [&](uint32_t k) { return value[k] == want[0] && (n == 1 || value[k + 1] == want[1]); };
            uint32_t k = 0;
            while (k + n <= value.size() && !has(k)) k += n;
            if (k + n > value.size()) {
                if (value.size() % n) value.push(0);
                k = static_cast<uint32_t>(value.size()), value.append(want, n);
            }
            if (k / 8 == pool.size()) pool.push(static_cast<uint32_t>(regs.size())), regs.push({});
            if (value.failed() || pool.failed() || regs.failed()) return kNoMem;
            r = scalar(grf(0, r.type, k % 8 * 4)), v.vs[s] = pool[k / 8];
        }
    }
    if (value.empty()) return nullptr;
    Vec<VInst> out;
    if (!out.reserve(code.size() + value.size())) return kNoMem;
    for (uint32_t k = 0; k < value.size(); ++k) {
        VInst m;
        m.i.op = Op::kMov, m.i.exec = 1, m.i.nomask = true;
        m.i.dst = grf(0, Type::kUD, k % 8 * 4), m.i.src[0] = imm_ud(value[k]);
        m.vd = pool[k / 8], m.partial = k % 8 != 0; // the first one defines the register
        out.push(m);
    }
    for (const VInst& v : code) out.push(v);
    if (out.failed()) return kNoMem;
    code = static_cast<Vec<VInst>&&>(out);
    return nullptr;
}

} // namespace fb::xe::eu::cg
