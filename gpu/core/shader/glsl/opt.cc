// Shader IR clean-up after GLSL lowering: folding, copy propagation, dead code removal, temp compaction
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "core/shader/glsl/internal.h"

namespace gpu::shader::glsl {
namespace {

bool is_ctl(Op op) { return op_info(op).cls == OpClass::kCtl; }
bool is_dp(Op op) { return op == Op::kDp2 || op == Op::kDp3 || op == Op::kDp4; }
bool componentwise(Op op) {
    const OpClass c = op_info(op).cls;
    return (c == OpClass::kF || c == OpClass::kI || c == OpClass::kAny) && !is_dp(op);
}

// Components of a source read by an instruction
uint8_t read_mask(const Inst& in, const Src& s) {
    uint8_t r = 0;
    if (componentwise(in.op)) {
        for (uint8_t c = 0; c < 4; ++c)
            if (in.dst.mask & (1u << c)) r |= static_cast<uint8_t>(1u << swz_comp(s.swizzle, c));
    } else {
        const uint8_t n = in.op == Op::kDp2 ? 2 : in.op == Op::kDp3 ? 3 : 4;
        for (uint8_t c = 0; c < n; ++c) r |= static_cast<uint8_t>(1u << swz_comp(s.swizzle, c));
    }
    return r;
}

struct Opt {
    Module& m;
    Vec<uint32_t> arr_of;   // temp -> array index or kNone
    Vec<uint32_t> defs, def_at, uses, use_at;
    Vec<uint8_t> rmask, rel_use;
    Vec<uint32_t> blk_end;  // per instruction: end of its innermost structured block
    Vec<uint8_t> arr_read;

    explicit Opt(Module& mod) : m(mod) {}

    uint32_t nsrc(const Inst& in) const {
        if (in.op == Op::kKill && in.src[0].file == File::kNone) return 0;
        return op_info(in.op).srcs;
    }

    void analyze() {
        const uint32_t nt = m.temps;
        arr_of.clear(), arr_of.resize(nt);
        for (uint32_t& a : arr_of) a = kNone;
        for (uint32_t a = 0; a < m.arrays.size(); ++a)
            for (uint32_t k = 0; k < m.arrays[a].len; ++k) arr_of[m.arrays[a].first + k] = a;
        defs.clear(), defs.resize(nt), def_at.clear(), def_at.resize(nt);
        uses.clear(), uses.resize(nt), use_at.clear(), use_at.resize(nt);
        rmask.clear(), rmask.resize(nt), rel_use.clear(), rel_use.resize(nt);
        arr_read.clear(), arr_read.resize(m.arrays.size());
        blk_end.clear(), blk_end.resize(m.code.size());
        Vec<uint32_t> open; // instruction indices of block starts awaiting their end
        Vec<uint32_t> starts;
        for (uint32_t i = 0; i < m.code.size(); ++i) {
            const Inst& in = m.code[i];
            if (in.op == Op::kElse || in.op == Op::kEndIf || in.op == Op::kEndLoop) {
                if (!starts.empty()) {
                    for (uint32_t j = starts.back(); j < i; ++j)
                        if (blk_end[j] == kNone - 1) blk_end[j] = i;
                    starts.pop();
                }
            }
            blk_end[i] = kNone - 1;
            if (in.op == Op::kIf || in.op == Op::kElse || in.op == Op::kLoop) starts.push(i + 1);
            for (uint32_t s = 0; s < nsrc(in); ++s) {
                const Src& sr = in.src[s];
                if (sr.rel != kNoRel) rel_use[sr.rel] = 1, ++uses[sr.rel], rmask[sr.rel] |= static_cast<uint8_t>(1u << sr.rel_comp);
                if (sr.file != File::kTemp) continue;
                if (arr_of[sr.index] != kNone) arr_read[arr_of[sr.index]] = 1;
                rmask[sr.index] |= read_mask(in, sr);
                ++uses[sr.index], use_at[sr.index] = i;
            }
            if (in.dst.rel != kNoRel) rel_use[in.dst.rel] = 1, ++uses[in.dst.rel], rmask[in.dst.rel] |= static_cast<uint8_t>(1u << in.dst.rel_comp);
            if (in.dst.file == File::kTemp && !is_ctl(in.op)) {
                if (in.dst.rel != kNoRel && arr_of[in.dst.index] != kNone) {
                    const TempArray& a = m.arrays[arr_of[in.dst.index]];
                    for (uint32_t k = 0; k < a.len; ++k) defs[a.first + k] += 2;
                } else {
                    ++defs[in.dst.index], def_at[in.dst.index] = i;
                }
            }
        }
        for (uint32_t& e : blk_end)
            if (e == kNone - 1) e = static_cast<uint32_t>(m.code.size());
        for (uint32_t a = 0; a < m.arrays.size(); ++a)
            if (arr_read[a])
                for (uint32_t k = 0; k < m.arrays[a].len; ++k) rmask[m.arrays[a].first + k] = kMaskAll;
    }

    bool fold_consts() {
        bool changed = false;
        for (Inst& in : m.code) {
            const OpClass c = op_info(in.op).cls;
            if ((c != OpClass::kF && c != OpClass::kI && c != OpClass::kAny) || in.op == Op::kMov ||
                in.op == Op::kDdx || in.op == Op::kDdy)
                continue;
            uint32_t s[3][4] = {};
            bool all = true;
            for (uint32_t i = 0; i < nsrc(in) && all; ++i) {
                const Src& sr = in.src[i];
                if (sr.file != File::kImm || sr.rel != kNoRel) {
                    all = false;
                    break;
                }
                for (uint8_t k = 0; k < 4; ++k) {
                    uint32_t x = m.imm[sr.index * 4 + swz_comp(sr.swizzle, k)];
                    if (c == OpClass::kF) {
                        if (sr.abs) x &= 0x7fffffffu;
                        if (sr.neg) x ^= 0x80000000u;
                    }
                    s[i][k] = x;
                }
            }
            uint32_t r[4];
            if (!all || !eval_alu(in, s, r)) continue;
            const Dst d = in.dst;
            in = Inst{};
            in.op = Op::kMov, in.dst = d, in.dst.sat = false;
            in.src[0] = msrc(m.imm_u(r[0], r[1], r[2], r[3]));
            changed = true;
        }
        return changed;
    }

    static uint8_t compose(uint8_t outer, uint8_t inner) {
        uint8_t c[4];
        for (uint8_t i = 0; i < 4; ++i) c[i] = swz_comp(outer, swz_comp(inner, i));
        return swz(c[0], c[1], c[2], c[3]);
    }

    // Forward: single-def "MOV t, x" replaced by x in all dominated uses
    bool forward() {
        bool changed = false;
        for (uint32_t d = 0; d < m.code.size(); ++d) {
            Inst& mv = m.code[d];
            if (mv.op != Op::kMov || mv.dst.file != File::kTemp || mv.dst.rel != kNoRel || mv.dst.sat) continue;
            const uint32_t t = mv.dst.index;
            const Src x = mv.src[0];
            if (defs[t] != 1 || arr_of[t] != kNone || x.rel != kNoRel || x.neg || x.abs) continue;
            if (x.file == File::kTemp && (x.index == t || defs[x.index] != 1 || arr_of[x.index] != kNone || def_at[x.index] >= d))
                continue;
            if (rel_use[t] && x.file != File::kTemp) continue;
            if (x.file == File::kOutput) continue;
            const uint32_t end = blk_end[d];
            bool ok = true;
            for (uint32_t j = 0; j < m.code.size() && ok; ++j) {
                const Inst& u = m.code[j];
                for (uint32_t s = 0; s < nsrc(u); ++s) {
                    const Src& sr = u.src[s];
                    const bool hit = (sr.file == File::kTemp && sr.index == t) || sr.rel == t;
                    if (!hit) continue;
                    if (j <= d || j > end) ok = false;
                    if (sr.file == File::kTemp && sr.index == t && (read_mask(u, sr) & ~mv.dst.mask)) ok = false;
                }
                if (u.dst.rel == t && (j <= d || j > end)) ok = false;
            }
            if (!ok) continue;
            for (uint32_t j = d + 1; j <= end && j < m.code.size(); ++j) {
                Inst& u = m.code[j];
                for (uint32_t s = 0; s < nsrc(u); ++s) {
                    Src& sr = u.src[s];
                    if (sr.rel == t) sr.rel = x.index, sr.rel_comp = swz_comp(x.swizzle, sr.rel_comp);
                    if (sr.file == File::kTemp && sr.index == t) {
                        const bool n = sr.neg, a = sr.abs;
                        const uint8_t sw = sr.swizzle;
                        sr = x;
                        sr.swizzle = compose(x.swizzle, sw);
                        sr.neg = n, sr.abs = a;
                    }
                }
                if (u.dst.rel == t) u.dst.rel = x.index, u.dst.rel_comp = swz_comp(x.swizzle, u.dst.rel_comp);
            }
            mv.op = Op::kNop, mv.dst = Dst{}, mv.src[0] = Src{};
            changed = true;
            analyze();
        }
        return changed;
    }

    bool touches(const Inst& in, const Dst& d) const {
        auto same = [&](File f, uint32_t idx, uint32_t rel) {
            if (f != d.file) return false;
            if (f == File::kTemp && arr_of[idx] != kNone && arr_of[d.index] != kNone) return arr_of[idx] == arr_of[d.index];
            return idx == d.index || rel != kNoRel || d.rel != kNoRel;
        };
        for (uint32_t s = 0; s < nsrc(in); ++s)
            if (same(in.src[s].file, in.src[s].index, in.src[s].rel)) return true;
        if (!is_ctl(in.op) && same(in.dst.file, in.dst.index, in.dst.rel)) return true;
        if (d.rel != kNoRel && in.dst.file == File::kTemp && in.dst.index == d.rel) return true;
        return false;
    }

    // Backward: "op t, ...; MOV x, t" with t used once becomes "op x, ..."
    bool backward() {
        bool changed = false;
        for (uint32_t u = 0; u < m.code.size(); ++u) {
            Inst& mv = m.code[u];
            if (mv.op != Op::kMov) continue;
            const Src s = mv.src[0];
            if (s.file != File::kTemp || s.rel != kNoRel || s.neg || s.abs) continue;
            const uint32_t t = s.index;
            if (defs[t] != 1 || uses[t] != 1 || arr_of[t] != kNone || rel_use[t] || def_at[t] >= u) continue;
            const uint32_t d = def_at[t];
            Inst& df = m.code[d];
            if (is_ctl(df.op) || df.dst.rel != kNoRel || df.dst.mask != mv.dst.mask) continue;
            bool ident = true;
            for (uint8_t c = 0; c < 4; ++c)
                if ((mv.dst.mask & (1u << c)) && swz_comp(s.swizzle, c) != c) ident = false;
            if (!ident) continue;
            if (mv.dst.sat && op_info(df.op).cls != OpClass::kF) continue;
            bool clear = true;
            for (uint32_t j = d + 1; j < u && clear; ++j)
                if (is_ctl(m.code[j].op) || touches(m.code[j], mv.dst)) clear = false;
            if (!clear) continue;
            const bool sat = df.dst.sat || mv.dst.sat;
            df.dst = mv.dst;
            df.dst.sat = sat;
            mv = Inst{};
            changed = true;
            analyze();
        }
        return changed;
    }

    bool dce() {
        bool changed = false;
        for (Inst& in : m.code) {
            if (is_ctl(in.op) || in.dst.file != File::kTemp) continue;
            const uint32_t t = in.dst.index;
            if (in.dst.rel != kNoRel) {
                if (arr_of[t] != kNone && !arr_read[arr_of[t]]) in = Inst{}, changed = true;
                continue;
            }
            const uint8_t live = in.dst.mask & rmask[t];
            if (!live) {
                in = Inst{};
                changed = true;
            } else if (live != in.dst.mask) {
                in.dst.mask = live;
                changed = true;
            }
        }
        return changed;
    }

    bool peephole() {
        bool changed = false;
        Vec<uint32_t> idx; // non-nop instruction indices
        for (uint32_t i = 0; i < m.code.size(); ++i)
            if (m.code[i].op != Op::kNop) idx.push(i);
        for (uint32_t k = 0; k + 1 < idx.size(); ++k) {
            Inst& a = m.code[idx[k]];
            Inst& b = m.code[idx[k + 1]];
            if ((a.op == Op::kIf && b.op == Op::kEndIf)) {
                a = Inst{}, b = Inst{}, changed = true, ++k;
            } else if (a.op == Op::kElse && b.op == Op::kEndIf) {
                a = Inst{}, changed = true;
            } else if (a.op == Op::kLoop && b.op == Op::kBreak && k + 2 < idx.size() && m.code[idx[k + 2]].op == Op::kEndLoop) {
                a = Inst{}, b = Inst{}, m.code[idx[k + 2]] = Inst{}, changed = true, k += 2;
            }
        }
        return changed;
    }

    void compact_code() {
        size_t w = 0;
        for (size_t i = 0; i < m.code.size(); ++i)
            if (m.code[i].op != Op::kNop) m.code[w++] = m.code[i];
        m.code.resize(w);
    }

    void compact_temps() {
        const uint32_t nt = m.temps;
        Vec<uint8_t> used;
        used.resize(nt);
        auto mark = [&](File f, uint32_t idx, uint32_t rel) {
            if (f == File::kTemp && idx < nt) used[idx] = 1;
            if (rel != kNoRel && rel < nt) used[rel] = 1;
        };
        for (const Inst& in : m.code) {
            for (const Src& s : in.src) mark(s.file, s.index, s.rel);
            mark(in.dst.file, in.dst.index, in.dst.rel);
        }
        Vec<TempArray> keep;
        for (const TempArray& a : m.arrays) {
            bool any = false;
            for (uint32_t k = 0; k < a.len; ++k) any |= used[a.first + k] != 0;
            if (!any) continue;
            for (uint32_t k = 0; k < a.len; ++k) used[a.first + k] = 1;
            keep.push(a);
        }
        Vec<uint32_t> map;
        map.resize(nt);
        uint32_t n = 0;
        for (uint32_t i = 0; i < nt; ++i) map[i] = used[i] ? n++ : kNone;
        auto remap = [&](File f, uint32_t& idx, uint32_t& rel) {
            if (f == File::kTemp) idx = map[idx];
            if (rel != kNoRel) rel = map[rel];
        };
        for (Inst& in : m.code) {
            for (Src& s : in.src) remap(s.file, s.index, s.rel);
            remap(in.dst.file, in.dst.index, in.dst.rel);
        }
        m.arrays.clear();
        for (const TempArray& a : keep) m.arrays.push({map[a.first], a.len});
        m.temps = n;
    }

    // Drops immediates no longer referenced after folding
    void compact_imms() {
        const uint32_t ni = static_cast<uint32_t>(m.imm.size() / 4);
        Vec<uint32_t> map;
        map.resize(ni);
        for (uint32_t& x : map) x = kNone;
        for (const Inst& in : m.code)
            for (uint32_t s = 0; s < nsrc(in); ++s)
                if (in.src[s].file == File::kImm && in.src[s].index < ni) map[in.src[s].index] = 0;
        uint32_t n = 0;
        for (uint32_t i = 0; i < ni; ++i) {
            if (map[i] == kNone) continue;
            for (uint32_t k = 0; k < 4; ++k) m.imm[n * 4 + k] = m.imm[i * 4 + k];
            map[i] = n++;
        }
        m.imm.resize(n * 4);
        for (Inst& in : m.code)
            for (uint32_t s = 0; s < nsrc(in); ++s)
                if (in.src[s].file == File::kImm) in.src[s].index = map[in.src[s].index];
    }
};

} // namespace

void optimize(Module& m) {
    Opt o(m);
    for (int iter = 0; iter < 16; ++iter) {
        bool changed = o.fold_consts();
        o.analyze();
        changed |= o.forward();
        changed |= o.backward();
        o.analyze();
        changed |= o.dce();
        changed |= o.peephole();
        o.compact_code();
        if (!changed) break;
    }
    o.compact_temps();
    o.compact_imms();
}

} // namespace gpu::shader::glsl
