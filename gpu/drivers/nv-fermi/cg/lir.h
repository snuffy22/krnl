// SM20 code generator internal representation: pre-encoded Fermi instructions with virtual register slots
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "core/vec.h"
#include "drivers/nv-fermi/cg/sm20_cg.h"
#include "drivers/nv-fermi/sm20.h"

namespace fb::nvf::cg {

using gpu::Vec;

inline constexpr uint32_t kNoV = 0xffffffffu;
inline constexpr unsigned kSlots = 4;
inline constexpr uint8_t kSlotPos[kSlots] = {14, 20, 26, 49}; // 6-bit register fields of the 64-bit word

enum class Kind : uint8_t {
    kNormal,
    kLabel, // pseudo, no code; target = label id
    kBra,   // target = label
    kSsy,   // pushes reconvergence point target
    kPbk,   // pushes loop break target
    kPcnt,  // pushes loop continue target
    kSync,  // NOP.S; CFG successor = target (reconvergence label)
    kBrk,   // CFG successor = target (loop end)
    kCont,  // CFG successor = target (loop head)
    kExit,
};

struct Ref {
    uint32_t v = kNoV; // virtual register
    uint8_t sub = 0;   // component within a register tuple
};

struct LInst {
    Insn bits = 0;           // encoding with zero register fields for the slots in use
    Ref slot[kSlots];        // registers ORed into kSlotPos after allocation
    uint8_t defs = 0;        // bit per slot that is written
    Kind kind = Kind::kNormal;
    bool early_clobber = false; // defs must not share registers with uses (texture ops)
    bool partial = false;       // writes only some lanes: the def also reads the old value
    uint32_t target = 0;        // label id
    uint32_t imp_off = 0, imp_n = 0; // implicit uses in Lir::imp (EXIT keeps FP outputs alive)
    [[nodiscard]] bool predicated() const { return ((bits >> 10) & 7) != 7; }
};

struct VReg {
    uint8_t size = 1;      // consecutive registers
    int8_t fixed = -1;     // precolored register
    bool nospill = false;  // spill temporaries and tuples
};

struct Lir {
    Vec<LInst> code;
    Vec<VReg> vregs;
    Vec<uint32_t> imp;
    uint32_t labels = 0;
    uint32_t local_bytes = 0; // temp arrays; spill slots are appended by the allocator

    uint32_t vreg(uint8_t size = 1) {
        VReg r;
        r.size = size, r.nospill = size > 1;
        vregs.push(r);
        return static_cast<uint32_t>(vregs.size() - 1);
    }
    uint32_t fixed(uint8_t phys) {
        VReg r;
        r.fixed = static_cast<int8_t>(phys), r.nospill = true;
        vregs.push(r);
        return static_cast<uint32_t>(vregs.size() - 1);
    }
    uint32_t label() { return labels++; }
    LInst& put(Insn bits, Kind k = Kind::kNormal, uint32_t target = 0) {
        LInst i;
        i.bits = bits, i.kind = k, i.target = target;
        if (!code.push(i)) return sink_ = i; // failed() reports it
        return code.back();
    }
    void place(uint32_t l) { put(0, Kind::kLabel, l); }
    [[nodiscard]] bool failed() const { return code.failed() || vregs.failed() || imp.failed(); }

private:
    LInst sink_;
};

// Dense bit set
class Bits {
public:
    bool init(size_t n) {
        n_ = n;
        if (!w_.resize((n + 31) / 32)) return false;
        for (uint32_t& x : w_) x = 0;
        return true;
    }
    void set(size_t i) { w_[i / 32] |= 1u << (i % 32); }
    void clr(size_t i) { w_[i / 32] &= ~(1u << (i % 32)); }
    [[nodiscard]] bool get(size_t i) const { return (w_[i / 32] >> (i % 32)) & 1; }
    [[nodiscard]] size_t words() const { return w_.size(); }
    uint32_t* data() { return w_.data(); }
    const uint32_t* data() const { return w_.data(); }

private:
    Vec<uint32_t> w_;
    size_t n_ = 0;
};

// Heap sort of indices by key (no allocation)
template <class Key> void sort_idx(uint32_t* a, size_t n, Key key) {
    auto sift = [&](size_t i, size_t m) {
        for (;;) {
            size_t c = 2 * i + 1;
            if (c >= m) return;
            if (c + 1 < m && key(a[c]) < key(a[c + 1])) ++c;
            if (!(key(a[i]) < key(a[c]))) return;
            const uint32_t t = a[i];
            a[i] = a[c], a[c] = t, i = c;
        }
    };
    for (size_t i = n / 2; i-- > 0;) sift(i, n);
    for (size_t m = n; m > 1; --m) {
        const uint32_t t = a[0];
        a[0] = a[m - 1], a[m - 1] = t;
        sift(0, m - 1);
    }
}

// Attribute usage for the program header, indexed by a[] word (address / 4)
inline constexpr unsigned kAttrWords = 0x100;
struct SphDesc {
    gpu::shader::Stage stage = gpu::shader::Stage::kVertex;
    Vec<uint8_t> in;  // VP: 1 = read; FP: interpolation mode (1 flat, 2 perspective, 3 linear)
    Vec<uint8_t> out; // VP: 1 = written
    uint8_t color_rts = 0;        // FP
    bool depth = false, kills = false, broadcast = false;
    uint32_t local_bytes = 0;
};

// isel.cc: IR to LIR, fills the program info and header description
const char* select(const gpu::shader::Module& m, const Sm20Options& o, Lir& L, Sm20Program& p, SphDesc& sph);
// ra.cc: liveness based linear scan allocation with spilling; returns per vreg registers in phys
const char* allocate(Lir& L, uint32_t max_gprs, Vec<uint8_t>& phys, uint32_t& gprs, uint32_t& spills);
// emit.cc: final instruction words and the 20 word program header
const char* encode(const Lir& L, const Vec<uint8_t>& phys, Vec<uint32_t>& out, uint32_t& insns);
void build_sph(const SphDesc& d, uint32_t (&h)[kSphWords]);

} // namespace fb::nvf::cg
