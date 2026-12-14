// NVIDIA GF100 memory setup: VRAM sizing, LTC, BAR1 identity window and the shared GPU VM
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "nvf.h"

namespace fb::nvf {
namespace {

constexpr uint64_t kBigPage = 128 * 1024;
constexpr uint64_t kPdeSpan = 128ull << 20;
constexpr uint64_t kPdSize = 8192 * 8, kLptSize = 1024 * 8;

constexpr uint64_t pte(uint64_t vram, uint32_t kind) { return (vram >> 8) | (uint64_t{kind} << 36) | 1; }
constexpr uint64_t pde_lpt(uint64_t lpt) { return 1 | (lpt >> 8); }

void wr64(Device& d, uint64_t vram, uint64_t v) {
    d.vwr32(vram, static_cast<uint32_t>(v));
    d.vwr32(vram + 4, static_cast<uint32_t>(v >> 32));
}

bool bar_flush(const Mmio& m) {
    m.wr(0x070000, 1);
    return m.wait_eq(0x070000, 2, 0);
}

bool invalidate(const Mmio& m, const Mem& pd, uint32_t type) {
    if (!m.wait(2000 * kMsec, [&] { return (m.rd(0x100c80) & 0x00ff0000) != 0; })) return false;
    m.wr(0x100cb8, static_cast<uint32_t>((pd.vram >> 12) << 4));
    m.wr(0x100cbc, 0x80000000 | type);
    return m.wait(2000 * kMsec, [&] { return (m.rd(0x100c80) & 0x00008000) != 0; });
}

void join(Device& d, const Mem& inst, const Mem& pd, uint64_t limit) {
    d.vwr32(inst.vram + 0x200, static_cast<uint32_t>(pd.vram));
    d.vwr32(inst.vram + 0x204, static_cast<uint32_t>(pd.vram >> 32));
    d.vwr32(inst.vram + 0x208, static_cast<uint32_t>(limit - 1));
    d.vwr32(inst.vram + 0x20c, static_cast<uint32_t>((limit - 1) >> 32));
}

// Map [va, va+len) to VRAM through big pages, allocating one LPT per 128 MiB PDE on demand.
bool map_big(Device& d, const Mem& pd, uint64_t va, uint64_t vram, uint64_t len, uint32_t kind) {
    for (uint64_t off = 0; off < len; off += kBigPage) {
        const uint64_t v = va + off;
        const uint64_t pde_at = pd.vram + (v / kPdeSpan) * 8;
        uint64_t lpt = static_cast<uint64_t>(d.vrd32(pde_at) & ~0xfu) << 8;
        if (!lpt) {
            const Mem t = d.alloc(d.gpu_heap, kLptSize);
            if (!t) return false;
            d.vfill(t);
            lpt = t.vram;
            wr64(d, pde_at, pde_lpt(lpt));
        }
        wr64(d, lpt + ((v % kPdeSpan) / kBigPage) * 8, pte(vram + off, kind));
    }
    return true;
}

// Uniform lower region only; mixed-density boards remap the remainder above 8 GiB.
uint64_t probe_vram(const Mmio& m) {
    const uint32_t fbps = m.rd(0x022438), off = m.rd(0x022554);
    uint64_t lcomm = ~0ull;
    uint32_t parts = 0;
    for (uint32_t i = 0; i < fbps && i < 32; ++i) {
        if (off & (1u << i)) continue;
        const uint64_t sz = static_cast<uint64_t>(m.rd(0x11020c + i * 0x1000)) << 20;
        if (sz < lcomm) lcomm = sz;
        ++parts;
    }
    return parts ? lcomm * parts : 0;
}

bool init_ltc(Device& d) {
    const Mmio& m = d.mmio;
    const uint32_t parts = m.rd(0x022438), off = m.rd(0x022554);
    uint32_t ltc_nr = 0;
    for (uint32_t i = 0; i < parts && i < 32; ++i) ltc_nr += !(off & (1u << i));
    if (!ltc_nr) return d.fail("ltc: no partitions");

    const uint32_t bits = (m.rd(0x100c80) & 0x1000) ? 16 : 17;
    uint64_t tags = (d.vram_size >> 17) / 4;
    if (tags > (1ull << bits)) tags = 1ull << bits;
    tags = (tags + 63) & ~uint64_t{63};
    const uint64_t align = ltc_nr * 0x800ull;
    const uint64_t margin = align > 0x6000 ? align : 0x6000;
    const Mem tag = d.alloc(d.gpu_heap, (tags / 64) * 0x6000 + margin + align);
    if (!tag) return d.fail("ltc: no vram for tags");

    // 128 KiB big pages; the LTC setting must agree with the MMU one.
    m.mask(0x100c80, 1, 0);
    m.mask(0x17e820, 0x00100000, 0);
    m.wr(0x17e8d8, ltc_nr);
    // floor(floor(x / 2048) / n) == floor(x / (2048 n)) keeps the division 32-bit
    m.wr(0x17e8d4, static_cast<uint32_t>((tag.vram + margin + align - 1) >> 11) / ltc_nr);
    m.mask(0x17e8c0, 2, 2);
    return true;
}

// Before 0x1704 is enabled BAR1 is expected to be a linear window onto VRAM.
bool bar1_is_linear(Device& d) {
    if (d.mmio.rd(0x1704) & 0x80000000) return true;
    const uint64_t probe = d.bar1_size - 4;
    const uint32_t keep = d.pramin.rd32(probe);
    d.pramin.wr32(probe, 0x5a3c96e1);
    (void)bar_flush(d.mmio);
    const uint32_t seen = abi::le32_to_cpu(*d.cpu32(probe));
    d.pramin.wr32(probe, keep);
    return seen == 0x5a3c96e1;
}

} // namespace

void vm_flush(Device& d) {
    (void)bar_flush(d.mmio);
    (void)invalidate(d.mmio, d.vm_pd, 0x1);
    (void)invalidate(d.mmio, d.bar_pd, 0x5);
}

bool vm_init(Device& d) {
    const Mmio& m = d.mmio;
    d.vram_size = probe_vram(m);
    if (d.vram_size < (64ull << 20)) return d.fail("vm: vram size probe failed");
    d.bar1_size &= ~(kBigPage - 1);
    if (d.bar1_size < 2 * kCpuPoolSize || d.bar1_size + (64ull << 20) > d.vram_size)
        return d.fail("vm: bar1 window size");
    if (!bar1_is_linear(d)) return d.fail("vm: bar1 not linear after post");

    const uint64_t vram_end = d.vram_size - (1ull << 20);
    if (!d.cpu_heap.init(d.bar1_size - kCpuPoolSize, kCpuPoolSize) ||
        !d.gpu_heap.init(d.bar1_size, vram_end - d.bar1_size))
        return d.fail("vm: heap");
    if (!init_ltc(d)) return false;

    d.bar_inst = d.alloc(d.gpu_heap, 0x1000);
    d.bar_pd = d.alloc(d.gpu_heap, kPdSize);
    d.vm_pd = d.alloc(d.gpu_heap, kPdSize);
    if (!d.bar_inst || !d.bar_pd || !d.vm_pd) return d.fail("vm: no vram for page tables");
    d.vfill(d.bar_inst);
    d.vfill(d.bar_pd);
    d.vfill(d.vm_pd);

    // BAR1 VA X == VRAM X keeps the firmware console mapping valid once the BAR1 VM is on.
    if (!map_big(d, d.bar_pd, 0, 0, d.bar1_size, kKindPitch)) return d.fail("vm: bar1 page tables");
    join(d, d.bar_inst, d.bar_pd, d.bar1_size);

    if (!map_big(d, d.vm_pd, kVmBase, 0, vram_end, kKindPitch) ||
        !map_big(d, d.vm_pd, kVmBlBase, 0, d.bar1_size, kKindBlColor) ||
        !map_big(d, d.vm_pd, kVmZ16Base, 0, d.bar1_size, kKindZ16) ||
        !map_big(d, d.vm_pd, kVmZ24Base, 0, d.bar1_size, kKindZ24S8) ||
        !map_big(d, d.vm_pd, kVmZ32FBase, 0, d.bar1_size, kKindZ32F))
        return d.fail("vm: gpu page tables");

    (void)bar_flush(m);
    m.wr(0x1704, 0x80000000 | static_cast<uint32_t>(d.bar_inst.vram >> 12));
    (void)bar_flush(m);
    (void)bar_flush(m);
    vm_flush(d);
    return true;
}

} // namespace fb::nvf
