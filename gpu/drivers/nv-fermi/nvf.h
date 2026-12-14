// NVIDIA Fermi (GF100) driver internal device state and subsystem interfaces
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "drivers/fb_drv.h"
#include "drivers/nv-common/nv_mmio.h"
#include "core/util/range_heap.h"

namespace fb::nvf {

using nv::kMsec;
using nv::Mmio;
using nv::Pramin;
using VramHeap = gpu::RangeHeap;

inline constexpr uint32_t kGpcMax = 32;
inline constexpr uint32_t kTpcMax = 64;

// One shared GPU VM: VRAM is mapped linearly (kind 0) and, for the BAR1-visible part, again through the
// block-linear color and depth kinds so gpu-srv BOs can be used as textures, render targets and zeta.
inline constexpr uint64_t kVmBase = 0x0100000000ull;
inline constexpr uint64_t kVmBlBase = 0x2000000000ull; // block-linear color alias (kind 0xfe) of BAR1
inline constexpr uint64_t kVmZ16Base = 0x4000000000ull;
inline constexpr uint64_t kVmZ24Base = 0x6000000000ull;
inline constexpr uint64_t kVmZ32FBase = 0x8000000000ull;
inline constexpr uint32_t kKindPitch = 0x00, kKindZ16 = 0x01, kKindZ24S8 = 0x11, kKindZ32F = 0x7b, kKindBlColor = 0xfe;

// Driver-owned VRAM at the top of the CPU-visible BAR1 window.
inline constexpr uint64_t kCpuPoolSize = 8ull << 20;
inline constexpr uint64_t kUserdSize = 128 * 0x1000;

struct Mem {
    uint64_t vram = 0;
    uint64_t size = 0;
    [[nodiscard]] uint64_t va() const { return kVmBase + vram; }
    [[nodiscard]] explicit operator bool() const { return size != 0; }
};

struct GrTopo {
    uint32_t gpc_nr = 0, rop_nr = 0, tpc_total = 0, tpc_max = 0, sm_nr = 0;
    uint32_t screen_tile_row_offset = 0;
    uint8_t tpc_nr[kGpcMax]{};
    uint8_t tile[kTpcMax]{};
    struct { uint8_t gpc, tpc; } sm[kTpcMax]{};
};

struct Gr {
    GrTopo topo;
    uint32_t ctx_size = 0;
    Mem mmu_wr, mmu_rd, pagepool, bundle_cb, attrib_cb, ctx, mmio_list;
};

struct Chan {
    Mem inst, userd, gpfifo, push, fence, runlist;
    uint32_t id = 0;
    uint32_t gp_put = 0, gp_entries = 0;
    uint32_t push_put = 0, push_words = 0, push_start = 0;
    uint32_t seq = 0, seq_kicked = 0;
};

struct Accel;

struct Device {
    FbDev base{};
    Mmio mmio;
    Pramin pramin;
    volatile uint8_t* bar1 = nullptr; // CPU view of BAR1 VA 0 == VRAM 0 (identity)
    uint64_t bar1_size = 0;           // CPU-mapped bytes of BAR1
    uint64_t vram_size = 0;
    uint32_t chipset = 0;
    VramHeap cpu_heap; // [bar1_size - kCpuPoolSize, bar1_size)
    VramHeap gpu_heap; // [bar1_size, vram_size - 1 MiB), reached through PRAMIN
    uint64_t scanout_vram = 0;
    Mem vm_pd, bar_inst, bar_pd;
    Gr gr;
    Chan chan;
    Accel* accel = nullptr;
    const char* status = "probe";

    [[nodiscard]] bool cpu_visible(uint64_t vram, uint64_t len = 4) const { return vram + len <= bar1_size; }
    [[nodiscard]] volatile uint32_t* cpu32(uint64_t vram) const {
        return reinterpret_cast<volatile uint32_t*>(bar1 + vram);
    }
    void vwr32(uint64_t vram, uint32_t v) {
        if (cpu_visible(vram)) *cpu32(vram) = abi::cpu_to_le32(v);
        else pramin.wr32(vram, v);
    }
    [[nodiscard]] uint32_t vrd32(uint64_t vram) {
        if (cpu_visible(vram)) return abi::le32_to_cpu(*cpu32(vram));
        return pramin.rd32(vram);
    }
    void vfill(const Mem& m, uint32_t v = 0) {
        for (uint64_t i = 0; i < m.size; i += 4) vwr32(m.vram + i, v);
    }
    [[nodiscard]] Mem alloc(VramHeap& heap, uint64_t size, uint64_t align = 4096) {
        const uint64_t at = heap.alloc(size, align);
        return at ? Mem{at, size} : Mem{};
    }
    bool fail(const char* why) {
        status = why;
        base.hw_info = why;
        return false;
    }
};

// vm.cc
bool vm_init(Device& d);
void vm_flush(Device& d);

// fifo.cc
bool fifo_init(Device& d);
bool chan_init(Device& d);
bool chan_start(Device& d);
volatile uint32_t* push_reserve(Device& d, uint32_t words);
void push_commit(Device& d, volatile uint32_t* end);
void push_kick(Device& d);
uint32_t fence_emit(Device& d);
bool fence_wait(Device& d, uint32_t seq, uint64_t timeout_ns = 2000 * kMsec);
[[nodiscard]] bool fence_done(Device& d, uint32_t seq);
void fifo_poll_errors(Device& d);

// gr.cc
bool gr_init(Device& d);
bool gr_ctx_init(Device& d);
void gr_poll_errors(Device& d);

// accel.cc
bool accel_init(Device& d);
void accel_hook(Device& d);

// Push buffer writer: method headers per cl906f, data written straight into the BAR1 ring.
class Pb {
public:
    Pb(Device& d, uint32_t words) : d_(d), p_(push_reserve(d, words)), end_(p_ ? p_ + words : nullptr) {}
    ~Pb() {
        if (p_) push_commit(d_, p_);
    }
    Pb(const Pb&) = delete;
    Pb& operator=(const Pb&) = delete;

    [[nodiscard]] bool ok() const { return p_ != nullptr; }
    void word(uint32_t v) {
        if (p_ && p_ < end_) *p_++ = abi::cpu_to_le32(v);
        else if (p_) d_.fail("push: reservation overflow");
    }
    void hdr(uint32_t op, uint32_t subc, uint32_t mthd, uint32_t n) { word(op | n << 16 | subc << 13 | mthd >> 2); }
    template <class... V> void sq(uint32_t subc, uint32_t mthd, V... v) {
        hdr(0x20000000, subc, mthd, sizeof...(v));
        (word(static_cast<uint32_t>(v)), ...);
    }
    void ni(uint32_t subc, uint32_t mthd, uint32_t n) { hdr(0x60000000, subc, mthd, n); }
    void one_inc(uint32_t subc, uint32_t mthd, uint32_t n) { hdr(0xa0000000, subc, mthd, n); }
    // Immediate form carries 13 data bits; wider values use a one-word method packet.
    void imm(uint32_t subc, uint32_t mthd, uint32_t v) {
        if (v <= 0x1fff) hdr(0x80000000, subc, mthd, v);
        else sq(subc, mthd, v);
    }

private:
    Device& d_;
    volatile uint32_t* p_;
    volatile uint32_t* end_;
};

} // namespace fb::nvf
