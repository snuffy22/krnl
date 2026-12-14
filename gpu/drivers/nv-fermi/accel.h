// NVIDIA GF100 3D context shared by the fixed-function hooks (accel.cc) and the programmable pipe (pipe.cc)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "nvf.h"

#include "usr/usr.h"

namespace fb::nvf {

inline constexpr uint32_t k3d = 0, kM2mf = 2, k2d = 3;
inline constexpr uint32_t kTexEntries = 2048;
inline constexpr uint32_t kTexAccel = 1024; // TIC/TSC [0, kTexAccel) for accel.cc, the rest for pipe.cc
inline constexpr uint64_t kCodeAccel = 256 * 1024;  // append-only fixed-function programs
inline constexpr uint64_t kCodeSize = 2048 * 1024; // whole code segment, [kCodeAccel, kCodeSize) for pipe programs
inline constexpr uint64_t kCodePad = 0x800;
inline constexpr uint32_t kTlsThreadBytes = 2048; // l[] per thread, as Mesa sizes TLS
inline constexpr uint32_t kM2mfChunk = 2047;

constexpr uint32_t fu(float f) { return __builtin_bit_cast(uint32_t, f); }
constexpr uint32_t hi(uint64_t va) { return static_cast<uint32_t>(va >> 32) & 0xff; }
constexpr uint32_t lo(uint64_t va) { return static_cast<uint32_t>(va); }

// ABI comparison 0..7 (GL order) and stencil ops to the OGL method enums.
constexpr uint32_t nv_cmp(uint32_t f) { return 0x200 + (f > 7 ? 7 : f); }
constexpr uint32_t nv_stencil_op(uint32_t op) {
    constexpr uint32_t kOps[] = {0x1e00, 0x0000, 0x1e01, 0x1e02, 0x1e03, 0x150a, 0x8507, 0x8508};
    return op < 8 ? kOps[op] : kOps[0];
}

inline Device& dev(FbDev* self) { return *reinterpret_cast<Device*>(self); }
inline uint32_t next_seq(const Device& d) { return d.chan.seq + 1; }
inline void wait_seq(Device& d, uint32_t seq) {
    if (seq && !fence_done(d, seq)) (void)fence_wait(d, seq);
}

// Streaming ring in driver VRAM; a segment is reused once the fence after its last user has passed.
// alloc() may wait on fences, so call it before opening a Pb.
struct Ring {
    Mem mem;
    uint64_t put = 0;
    uint32_t seg_shift = 0, nseg = 0, cur = ~0u;
    uint32_t* seq = nullptr;

    bool init(Device& d, VramHeap& heap, uint32_t seg_shift_, uint32_t segs);
    bool alloc(Device& d, uint64_t bytes, uint64_t align, uint64_t& vram);
    [[nodiscard]] uint64_t seg_bytes() const { return uint64_t{1} << seg_shift; }
};

inline bool Ring::init(Device& d, VramHeap& heap, uint32_t shift, uint32_t segs) {
    seg_shift = shift;
    nseg = segs < 2 ? 2 : segs;
    mem = d.alloc(heap, uint64_t{nseg} << seg_shift, 0x1000);
    seq = static_cast<uint32_t*>(usr::malloc(nseg * sizeof(uint32_t)));
    if (!mem || !seq) return false;
    for (uint32_t i = 0; i < nseg; ++i) seq[i] = 0;
    return true;
}

inline bool Ring::alloc(Device& d, uint64_t bytes, uint64_t align, uint64_t& vram) {
    if (!bytes || bytes > seg_bytes() || !align || (align & (align - 1))) return false;
    uint64_t at = (put + align - 1) & ~(align - 1);
    if (at + bytes > mem.size) at = 0;
    const uint32_t s0 = static_cast<uint32_t>(at >> seg_shift), s1 = static_cast<uint32_t>((at + bytes - 1) >> seg_shift);
    for (uint32_t s = s0; s <= s1; ++s) {
        if (s != cur) wait_seq(d, seq[s]);
        seq[s] = next_seq(d);
    }
    cur = s1;
    vram = mem.vram + at;
    put = at + bytes;
    return true;
}

struct PipeCtx;

struct Accel {
    struct Prog {
        uint32_t key, off;
        uint8_t gprs;
    };
    struct ZSurf {
        uint64_t vram = ~0ull;
        uint32_t pitch_px = 0, height = 0;
        bool z24 = false;
    };

    Mem code, txc, cb, runout, tls, vab;
    Ring vtx;
    uint64_t code_put = 0;
    gpu::RangeHeap code_heap; // [kCodeAccel, kCodeSize) for pipe programs
    bool code_dirty = false;
    Prog* progs = nullptr;
    uint32_t prog_n = 0, prog_cap = 0;
    uint32_t* tex_seq = nullptr;
    uint32_t tex_next = 0;

    uint32_t flags = 0, sc_x = 0, sc_y = 0, sc_w = 0, sc_h = 0;
    uint32_t alpha_func = 4;
    uint8_t alpha_ref = 128;
    bool fog = false;
    uint32_t fog_rgb = 0;
    uint32_t st_func = 7, st_sfail = 0, st_zfail = 0, st_zpass = 0;
    uint8_t st_ref = 0, st_mask = 0xff, st_wmask = 0xff;
    bool z24s8 = false;
    uint8_t tex_fmt[2]{};
    ZSurf z;

    PipeCtx* pipe = nullptr;
    bool pipe_state = false; // 3D state currently programmed by pipe.cc
};

template <class T> bool grow(T*& p, uint32_t& cap, uint32_t need) {
    if (need <= cap) return true;
    uint32_t ncap = cap ? cap : 16;
    while (ncap < need) ncap *= 2;
    auto* n = static_cast<T*>(usr::malloc(sizeof(T) * ncap));
    if (!n) return false;
    for (uint32_t i = 0; i < cap; ++i) n[i] = p[i];
    usr::free(p);
    p = n;
    cap = ncap;
    return true;
}

// accel.cc
void m2mf_push(Device& d, uint64_t vram, const void* src, uint32_t bytes);
void emit_fixed_defaults(Pb& pb);

// pipe.cc
bool pipe_init(Device& d);
void pipe_hook(Device& d);
void pipe_leave(Device& d, Pb& pb); // restores the state accel.cc expects; Pb needs kPipeLeaveWords
inline constexpr uint32_t kPipeLeaveWords = 192;

} // namespace fb::nvf
