// SM20 register allocation: block liveness, linear scan over live hulls, aligned tuples, spill to l[]
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nv-fermi/cg/lir.h"

namespace fb::nvf::cg {
namespace {

constexpr uint32_t kNone = 0xffffffffu;

bool ends_block(Kind k) { return k == Kind::kBra || k == Kind::kSync || k == Kind::kBrk || k == Kind::kCont || k == Kind::kExit; }

// Per instruction uses and defs (whole vregs; tuples are one unit)
template <class F> void for_uses(const Lir& L, const LInst& in, F f) {
    for (unsigned s = 0; s < kSlots; ++s) {
        if (in.slot[s].v == kNoV) continue;
        const bool def = (in.defs >> s) & 1;
        if (!def || in.partial || in.predicated()) f(in.slot[s].v);
    }
    for (uint32_t k = 0; k < in.imp_n; ++k) f(L.imp[in.imp_off + k]);
}
template <class F> void for_defs(const LInst& in, F f) {
    for (unsigned s = 0; s < kSlots; ++s)
        if (in.slot[s].v != kNoV && ((in.defs >> s) & 1)) f(in.slot[s].v);
}

struct Interval {
    uint32_t start = kNone, end = 0;
};

class Ra {
public:
    Ra(Lir& L, uint32_t max_gprs, Vec<uint8_t>& phys) : L_(L), max_(max_gprs), phys_(phys) {}
    const char* run(uint32_t& gprs, uint32_t& spills);

private:
    Lir& L_;
    uint32_t max_;
    Vec<uint8_t>& phys_;
    Vec<Interval> iv_;

    const char* intervals();
    const char* scan(Vec<uint32_t>& spill, uint32_t& top);
    const char* rewrite(const Vec<uint32_t>& spill);
};

const char* Ra::intervals() {
    const size_t n = L_.code.size(), nv = L_.vregs.size();
    // Blocks start at labels and after control transfers
    Vec<uint32_t> bstart, lblock;
    if (!lblock.resize(L_.labels)) return "out of memory";
    for (uint32_t& b : lblock) b = kNone;
    for (size_t i = 0; i < n; ++i) {
        const LInst& in = L_.code[i];
        const bool lead = i == 0 || in.kind == Kind::kLabel || ends_block(L_.code[i - 1].kind);
        if (lead && (bstart.empty() || bstart.back() != i)) bstart.push(static_cast<uint32_t>(i));
        if (in.kind == Kind::kLabel) lblock[in.target] = static_cast<uint32_t>(bstart.size() - 1);
    }
    const size_t nb = bstart.size();
    if (!bstart.push(static_cast<uint32_t>(n))) return "out of memory";

    // Successors: at most two per block
    Vec<uint32_t> succ;
    if (!succ.resize(nb * 2)) return "out of memory";
    for (size_t b = 0; b < nb; ++b) {
        const LInst& last = L_.code[bstart[b + 1] - 1];
        uint32_t s0 = kNone, s1 = kNone;
        const uint32_t fall = b + 1 < nb ? static_cast<uint32_t>(b + 1) : kNone;
        switch (last.kind) {
        case Kind::kBra:
        case Kind::kBrk:
        case Kind::kCont:
        case Kind::kSync:
            s0 = lblock[last.target];
            if (last.predicated()) s1 = fall;
            break;
        case Kind::kExit:
            if (last.predicated()) s0 = fall;
            break;
        default: s0 = fall; break;
        }
        succ[b * 2] = s0, succ[b * 2 + 1] = s1;
    }

    // use / def / live-in / live-out per block
    const size_t words = nv / 32 + 1; // never empty: the per block rows are addressed directly
    Vec<uint32_t> use, def, lin, lout;
    if (!use.resize(nb * words) || !def.resize(nb * words) || !lin.resize(nb * words) || !lout.resize(nb * words))
        return "out of memory";
    for (size_t i = 0; i < nb * words; ++i) use[i] = def[i] = lin[i] = lout[i] = 0;
    for (size_t b = 0; b < nb; ++b) {
        uint32_t* u = &use[b * words];
        uint32_t* d = &def[b * words];
        for (uint32_t i = bstart[b]; i < bstart[b + 1]; ++i) {
            const LInst& in = L_.code[i];
            for_uses(L_, in, [&](uint32_t v) {
                if (!((d[v / 32] >> (v % 32)) & 1)) u[v / 32] |= 1u << (v % 32);
            });
            for_defs(in, [&](uint32_t v) {
                if (!in.partial && !in.predicated()) d[v / 32] |= 1u << (v % 32);
            });
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t b = nb; b-- > 0;) {
            uint32_t* o = &lout[b * words];
            for (unsigned k = 0; k < 2; ++k) {
                const uint32_t s = succ[b * 2 + k];
                if (s == kNone) continue;
                const uint32_t* si = &lin[s * words];
                for (size_t w = 0; w < words; ++w) o[w] |= si[w];
            }
            uint32_t* li = &lin[b * words];
            const uint32_t* u = &use[b * words];
            const uint32_t* d = &def[b * words];
            for (size_t w = 0; w < words; ++w) {
                const uint32_t x = u[w] | (o[w] & ~d[w]);
                if (x != li[w]) li[w] = x, changed = true;
            }
        }
    }

    // Live hulls: use at 2i, def at 2i + 1 (2i for early clobber), block borders for live-in / live-out
    if (!iv_.resize(nv)) return "out of memory";
    for (Interval& x : iv_) x = {};
    auto touch = [&](uint32_t v, uint32_t p) {
        if (p < iv_[v].start) iv_[v].start = p;
        if (p > iv_[v].end) iv_[v].end = p;
    };
    for (size_t i = 0; i < n; ++i) {
        const LInst& in = L_.code[i];
        const uint32_t p = static_cast<uint32_t>(2 * i);
        for_uses(L_, in, [&](uint32_t v) { touch(v, p); });
        for_defs(in, [&](uint32_t v) { touch(v, in.early_clobber ? p : p + 1), touch(v, p + 1); });
    }
    for (size_t b = 0; b < nb; ++b)
        for (size_t w = 0; w < words; ++w) {
            for (uint32_t m = lin[b * words + w]; m; m &= m - 1)
                touch(static_cast<uint32_t>(w * 32 + __builtin_ctz(m)), 2 * bstart[b]);
            for (uint32_t m = lout[b * words + w]; m; m &= m - 1)
                touch(static_cast<uint32_t>(w * 32 + __builtin_ctz(m)), 2 * bstart[b + 1] - 1);
        }
    return nullptr;
}

const char* Ra::scan(Vec<uint32_t>& spill, uint32_t& top) {
    const size_t nv = L_.vregs.size();
    Vec<uint32_t> order;
    for (uint32_t v = 0; v < nv; ++v)
        if (iv_[v].start != kNone && L_.vregs[v].fixed < 0) order.push(v);
    if (order.failed()) return "out of memory";
    sort_idx(order.data(), order.size(), [&](uint32_t v) { return uint64_t(iv_[v].start) << 32 | v; });

    // Precolored values: per register list of hulls
    struct Fixed {
        uint8_t reg;
        uint32_t v;
    };
    Vec<Fixed> fixed;
    for (uint32_t v = 0; v < nv; ++v)
        if (iv_[v].start != kNone && L_.vregs[v].fixed >= 0) {
            fixed.push({static_cast<uint8_t>(L_.vregs[v].fixed), v});
            phys_[v] = static_cast<uint8_t>(L_.vregs[v].fixed);
            if (uint32_t(L_.vregs[v].fixed) + 1 > top) top = L_.vregs[v].fixed + 1u;
        }
    if (fixed.failed()) return "out of memory";
    auto fixed_hit = [&](uint32_t r, const Interval& x) {
        for (const Fixed& f : fixed)
            if (f.reg == r && iv_[f.v].start <= x.end && x.start <= iv_[f.v].end) return true;
        return false;
    };

    // owner[r] = vreg occupying r (its hull ends last among those assigned to r)
    Vec<uint32_t> owner;
    if (!owner.resize(max_)) return "out of memory";
    for (uint32_t& o : owner) o = kNone;
    auto busy = [&](uint32_t r, uint32_t at) { return owner[r] != kNone && iv_[owner[r]].end >= at; };

    for (uint32_t v : order) {
        const Interval x = iv_[v];
        const uint32_t sz = L_.vregs[v].size, al = sz > 2 ? 4 : sz;
        uint32_t found = kNone;
        for (uint32_t b = 0; b + sz <= max_ && found == kNone; b += al) {
            bool ok = true;
            for (uint32_t k = 0; k < sz && ok; ++k) ok = !busy(b + k, x.start) && !fixed_hit(b + k, x);
            if (ok) found = b;
        }
        if (found == kNone) {
            // Window whose spillable scalar occupants end last (spill everywhere frees them for good)
            uint32_t best_end = 0;
            for (uint32_t b = 0; b + sz <= max_; b += al) {
                uint32_t lo = kNone;
                bool ok = true;
                for (uint32_t k = 0; k < sz && ok; ++k) {
                    const uint32_t r = b + k, o = owner[r];
                    if (fixed_hit(r, x)) ok = false;
                    else if (busy(r, x.start)) {
                        ok = !L_.vregs[o].nospill && L_.vregs[o].size == 1;
                        if (iv_[o].end < lo) lo = iv_[o].end;
                    }
                }
                if (ok && lo != kNone && (found == kNone || lo > best_end)) found = b, best_end = lo;
            }
            if (!L_.vregs[v].nospill && (found == kNone || x.end > best_end)) {
                if (!spill.push(v)) return "out of memory";
                continue;
            }
            if (found == kNone) return "register allocation failed: too many unspillable values (texture tuples) live at once for max_gprs";
            for (uint32_t k = 0; k < sz; ++k)
                if (busy(found + k, x.start) && !spill.push(owner[found + k])) return "out of memory";
        }
        for (uint32_t k = 0; k < sz; ++k) owner[found + k] = v;
        phys_[v] = static_cast<uint8_t>(found);
        if (found + sz > top) top = found + sz;
    }
    return nullptr;
}

// Spill everywhere: reload before each use, store after each def, through fresh short-lived vregs
const char* Ra::rewrite(const Vec<uint32_t>& spill) {
    Vec<uint32_t> slot;
    if (!slot.resize(L_.vregs.size())) return "out of memory";
    for (uint32_t& s : slot) s = kNone;
    for (uint32_t v : spill) {
        slot[v] = L_.local_bytes;
        L_.local_bytes += 4;
    }
    Vec<LInst> out;
    if (!out.reserve(L_.code.size() + spill.size() * 4)) return "out of memory";
    for (size_t i = 0; i < L_.code.size(); ++i) {
        LInst in = L_.code[i];
        uint32_t tmp[kSlots] = {kNone, kNone, kNone, kNone};
        LInst store[kSlots];
        unsigned nstore = 0;
        for (unsigned s = 0; s < kSlots; ++s) {
            const uint32_t v = in.slot[s].v;
            if (v == kNoV || slot[v] == kNone) continue;
            uint32_t t = kNone;
            for (unsigned k = 0; k < s; ++k)
                if (in.slot[k].v == v) t = tmp[k];
            const bool def = (in.defs >> s) & 1;
            if (t == kNone) {
                t = L_.vreg();
                L_.vregs[t].nospill = true;
                bool used = false;
                for (unsigned k = s; k < kSlots; ++k)
                    if (in.slot[k].v == v && (!((in.defs >> k) & 1) || in.partial || in.predicated())) used = true;
                if (used) {
                    LInst ld;
                    ld.bits = ldl(Reg{0}, RZ, slot[v]);
                    ld.slot[0] = Ref{t, 0};
                    ld.defs = 1;
                    out.push(ld);
                }
            }
            tmp[s] = t;
            if (def) {
                bool dup = false;
                for (unsigned k = 0; k < nstore; ++k) dup |= store[k].slot[0].v == t;
                if (!dup) {
                    LInst st;
                    st.bits = stl(RZ, slot[v], Reg{0});
                    st.slot[0] = Ref{t, 0};
                    store[nstore++] = st;
                }
            }
            in.slot[s].v = t;
        }
        out.push(in);
        for (unsigned k = 0; k < nstore; ++k) out.push(store[k]);
    }
    if (out.failed() || L_.vregs.failed()) return "out of memory";
    L_.code = static_cast<Vec<LInst>&&>(out);
    return nullptr;
}

const char* Ra::run(uint32_t& gprs, uint32_t& spills) {
    if (max_ > 63) max_ = 63;
    for (const VReg& r : L_.vregs) // the FP output map needs its registers whatever the limit
        if (r.fixed >= 0 && uint32_t(r.fixed) + 1 > max_) max_ = uint32_t(r.fixed) + 1;
    spills = 0;
    for (;;) {
        if (const char* e = intervals()) return e;
        if (!phys_.resize(L_.vregs.size())) return "out of memory";
        for (uint8_t& p : phys_) p = 0;
        Vec<uint32_t> spill;
        uint32_t top = 0;
        if (const char* e = scan(spill, top)) return e;
        if (spill.empty()) {
            gprs = top < 4 ? 4 : top;
            return nullptr;
        }
        spills += static_cast<uint32_t>(spill.size());
        if (const char* e = rewrite(spill)) return e;
    }
}

} // namespace

const char* allocate(Lir& L, uint32_t max_gprs, Vec<uint8_t>& phys, uint32_t& gprs, uint32_t& spills) {
    Ra ra(L, max_gprs, phys);
    return ra.run(gprs, spills);
}

} // namespace fb::nvf::cg
