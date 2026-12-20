// Navi 23 GFXHUB 2.1. Only CP graphics and MEC use these mappings.
// SPDX-License-Identifier: GPL-2.0-only
#include "drivers/amd-rdna/rdna_device.h"

namespace fb::rdna {
namespace {

// GC 10.3 segment 0, dwords. Save the firmware state for orderly shutdown.
constexpr uint32_t kL2 = 0x15bc, kL23 = 0x15be, kL24 = 0x15d4, kL25 = 0x15dc;
constexpr uint32_t kReq = 0x1630, kAck = 0x1642, kRange = 0x1665; // invalidate engine 17
constexpr uint32_t kBase = 0x1667, kStart = 0x1687, kEnd = 0x16a7, kL1 = 0x1703;
constexpr uint32_t kSaved[] = {kL1, kL2, kL23, kL24, kL25, kRange, kRange+1, kBase, kBase+1,
                               kStart, kStart+1, kEnd, kEnd+1, 0x16fe, 0x16ff, 0x1701, 0x1702};
constexpr uint64_t kFlags = 0x67; // NC, write/read, snooped system, valid, no execute

bool pci(Device& d, uint32_t op, bool keep) {
    auto q = usr::make_sqe(abi::OpCode::kDevMap, 0, 0, 0, op, 0);
    q.aux[0] = d.gart.bdf;
    q.aux[1] = keep;
    return usr::ring_call(*d.ring, q) == 0;
}

bool invalidate(Device& d) {
    d.flush();
    d.write(d.regs.cp(kReq), (31u << 19) | 1u); // all PDE levels and L1/L2 PTEs of VMID 0
    (void)d.read(d.regs.cp(kReq));
    return d.wait(d.regs.cp(kAck), 1, 1, 100000) && d.read(d.regs.cp(kAck)) != ~0u;
}

void clear(Gart& g, uint64_t off, uint64_t size) {
    for (uint64_t i = 0; i < size; i += Gart::page) g.pt[(off - g.first + i) / Gart::page] = 0;
}

bool map(FbDev* b, const uint64_t* bus, uint32_t count, uint32_t page, uint8_t* cpu, uint64_t& off) {
    auto& d = *reinterpret_cast<Device*>(b);
    auto& g = d.gart;
    const uint64_t size = uint64_t{count} * page;
    if (!g.active || b->hw_lost || !cpu || !bus || !size || page % Gart::page || size > Gart::bytes) return false;
    for (uint32_t i = 0; i < count; ++i)
        if (!bus[i] || (bus[i] & (Gart::page - 1)) || bus[i] > Gart::limit - page) return false;
    uint64_t at = g.first;
    size_t pos = 0;
    for (; pos < g.maps.size(); ++pos) {
        const auto& m = g.maps[pos];
        if (m.off - at >= size) break;
        at = m.off + m.size;
    }
    if (size > g.first + Gart::bytes - at || !g.maps.push({})) return false;
    for (uint64_t i = 0; i < size; i += Gart::page)
        g.pt[(at - g.first + i) / Gart::page] = abi::cpu_to_le64((bus[i / page] + i % page) | kFlags);
    if (!invalidate(d)) {
        clear(g, at, size);
        d.flush();
        g.maps.pop();
        b->hw_lost = true; // never reuse a VA with an unconfirmed translation
        return false;
    }
    for (size_t i = g.maps.size() - 1; i > pos; --i) g.maps[i] = g.maps[i-1];
    g.maps[pos] = {at, size, cpu};
    ++g.mapped;
    off = at;
    return true;
}

void unmap(FbDev* b, uint64_t off) {
    auto& d = *reinterpret_cast<Device*>(b);
    auto& g = d.gart;
    if (b->hw_lost) return;
    for (size_t i = 0; i < g.maps.size(); ++i) {
        if (g.maps[i].off != off) continue;
        clear(g, off, g.maps[i].size);
        if (!invalidate(d)) {
            b->hw_lost = true;
            return;
        }
        for (++i; i < g.maps.size(); ++i) g.maps[i-1] = g.maps[i];
        g.maps.pop();
        return;
    }
    b->hw_lost = true;
}

// Exercise both DMA directions and a CPU rewrite of the same lines before
// publishing the hooks. x86-64 uses 4 KiB kernel pages.
bool smoke(Device& d) {
    constexpr uint32_t size = 4 * Gart::page, pitch = size / 2;
    auto q = usr::make_sqe(abi::OpCode::kShmCreate, 0, 0, size, abi::kShmDmaPages, 0);
    q.aux[2] = Gart::limit;
    const int32_t id = usr::ring_call(*d.ring, q);
    if (id <= 0) return false;
    const auto handle = static_cast<uint32_t>(id);
    uint64_t va = 0, bus[4]{}, off = 0;
    q = usr::make_sqe(abi::OpCode::kShmMap, handle, 0, 0, 0, 0);
    q.aux[0] = reinterpret_cast<uintptr_t>(&va);
    bool ok = usr::ring_call(*d.ring, q) == 0 && va;
    q = usr::make_sqe(abi::OpCode::kDmaAlloc, handle, 0, size, abi::kDmaShmPages, 0);
    q.aux[0] = reinterpret_cast<uintptr_t>(bus);
    auto* cpu = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(va));
    ok = ok && usr::ring_call(*d.ring, q) == 0 && map(&d.base, bus, 4, Gart::page, cpu, off);
    for (uint32_t pass = 0; ok && pass < 2; ++pass) {
        for (uint32_t i = 0; i < pitch; ++i) cpu[i] = static_cast<uint8_t>(i + (i >> 8) + pass);
        ok = d.base.hw_copy_area(&d.base, {off + pitch, pitch}, {off, pitch}, pitch / 4, 1, 4);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        for (uint32_t i = 0; ok && i < pitch; ++i)
            ok = cpu[i + pitch] == static_cast<uint8_t>(i + (i >> 8) + pass);
    }
    if (off) unmap(&d.base, off);
    if (d.base.hw_lost) return false;
    (void)usr::ring_call(*d.ring, usr::make_sqe(abi::OpCode::kShmUnmap, handle, 0, 0, 0, 0));
    return ok;
}

bool restore(Device& d) {
    d.write(d.regs.context0, d.gart.context);
    if (d.read(d.regs.context0) != d.gart.context) return false;
    for (size_t i = 0; i < sizeof(kSaved)/sizeof(*kSaved); ++i)
        d.write(d.regs.cp(kSaved[i]), d.gart.saved[i]);
    return d.read(d.regs.cp(kL1)) == d.gart.saved[0];
}

bool program(Device& d, uint64_t table, uint64_t fb_end) {
    auto read = [&](uint32_t reg) { return d.read(d.regs.cp(reg)); };
    auto write = [&](uint32_t reg, uint32_t v) { d.write(d.regs.cp(reg), v); };
    auto pair = [&](uint32_t reg, uint64_t v) {
        write(reg, static_cast<uint32_t>(v));
        write(reg + 1, static_cast<uint32_t>(v >> 32));
    };
    static_assert(sizeof(kSaved) == sizeof(d.gart.saved));
    for (size_t i = 0; i < sizeof(kSaved)/sizeof(*kSaved); ++i) d.gart.saved[i] = read(kSaved[i]);
    // Physical VRAM inside the system aperture, flat page table outside it.
    write(0x16fe, 0);
    write(0x16ff, 0xffffff); // disable AGP
    write(0x1701, static_cast<uint32_t>(d.mc >> 18));
    write(0x1702, static_cast<uint32_t>((fb_end - 1) >> 18));
    pair(kBase, table | 1);
    pair(kStart, 0);
    pair(kEnd, (Gart::client_va + Gart::bytes - 1) >> 12);
    pair(kRange, 0x1fffffffffull);
    // The system aperture covers local VRAM. UC here also bypasses caching
    // for ordinary draws. Use NC on snooped pages too for GPU atomics.
    write(kL1, (read(kL1) & ~0x3879u) | 0x59u); // NC, advanced mode, system access mode 3
    write(kL2, (read(kL2) & ~0x3fc0903u) | 0x80001u); // no system default page
    write(kL23, (read(kL23) & ~0xf803fu) | (6u << 15) | 9u);
    write(kL24, read(kL24) & ~0xc0u);
    write(kL25, read(kL25) & ~31u);
    d.write(d.regs.context0, 1); // enabled, depth zero, no retry
    return (d.read(d.regs.context0) == 1) && invalidate(d);
}

} // namespace

bool gart_enable(Device& d) {
    auto& g = d.gart;
    auto& b = d.base;
    if (!g.supported || b.hw_lost || !b.pipe_draw || !b.hw_fence || !b.hw_fence_passed ||
        !b.hw_copy_area || !b.vram_take || !b.vram_give || !d.queue.ready || !d.gfx.ready) return false;
    if (g.active) return true;
    const uint64_t origin = reinterpret_cast<uintptr_t>(b.pixels) - d.vram;
    const uint64_t fb_end = (uint64_t{d.read(d.regs.fb_top)} + 1) << 24;
    const uint64_t start = (fb_end + Gart::bytes - 1) & ~(Gart::bytes - 1);
    g.context = d.read(d.regs.context0);
    if (d.mc < Gart::client_va + Gart::bytes || (g.context & 1) || (origin & (Gart::page - 1)) || start > Gart::limit - Gart::bytes ||
        fb_end < d.mc + origin + b.vram_bytes || fb_end < d.mc + origin + b.high_end ||
        !gfx_ring_wait_idle(d, d.gfx)) return false;
    uint64_t off = 0;
    if (!b.vram_take(&b, Gart::reserved, Gart::page, off)) return false;
    const uint64_t table = d.physical + origin + off;
    if (table > Gart::limit - Gart::reserved || !pci(d, abi::kDevMapPciDmaKeep, true)) {
        b.vram_give(&b, off, Gart::reserved);
        return false;
    }
    g.pt = reinterpret_cast<volatile uint64_t*>(d.vram + origin + off);
    g.first = start - d.mc - origin;
    // Navi 23 CPG reads VA zero even on a NOP. Give it a private zeroed
    // VRAM page and leave the gap up to client_va unmapped.
    for (uint64_t i = 0; i < Gart::reserved / sizeof(uint64_t); ++i) g.pt[i] = 0;
    g.pt[0] = abi::cpu_to_le64((table + Gart::reserved - Gart::page) | 0x61u);
    g.pt += Gart::page / sizeof(uint64_t);
    d.flush();
    g.active = program(d, table, fb_end) && pci(d, abi::kDevMapPciDmaOn, false);
    if (!g.active || !smoke(d)) {
        if (b.hw_lost) return false;
        g.active = false;
        if (!restore(d)) return b.hw_lost = true, false;
        (void)pci(d, abi::kDevMapPciDmaKeep, false);
        b.vram_give(&b, off, Gart::reserved);
        g.pt = nullptr;
        return false;
    }
    const uint32_t nop[] = {0xc0001000u, 0};
    if (!gfx_ring_submit(d, d.gfx, nop, 2)) return b.hw_lost = true, false;
    b.sys_reach = Gart::bytes;
    if (b.sys_limit > b.sys_reach) b.sys_limit = b.sys_reach;
    b.sys_max_addr = Gart::limit;
    b.hw_sys_cpu = [](const FbDev* self, uint64_t off, uint64_t bytes) {
        return reinterpret_cast<const Device*>(self)->gart.host(off, bytes);
    };
    b.pipe_copy_rows = [](FbDev* self, uint64_t dst, uint64_t dp, uint64_t src, uint64_t sp, uint32_t row, uint32_t rows) {
        const auto& gart = reinterpret_cast<Device*>(self)->gart;
        if (dp > UINT32_MAX || sp > UINT32_MAX || (row & 3) || (!gart.host(dst, 1) && !gart.host(src, 1))) return false;
        return self->hw_copy_area(self, {dst, static_cast<uint32_t>(dp)}, {src, static_cast<uint32_t>(sp)}, row / 4, rows, 4);
    };
    b.hw_rest = [](FbDev* self) {
        auto& dev = *reinterpret_cast<Device*>(self);
        return self->hw_lost || self->hw_fence_passed(self, dev.gfx.wptr);
    };
    b.hw_sys_map = map;
    b.hw_sys_unmap = unmap;
    g.mapped = 0;
    return true;
}

// Both queues have stopped. On uncertain completion keep the kernel DMA pins.
void gart_stop(Device& d) {
    if (!d.gart.active || d.base.hw_lost) return;
    clear(d.gart, d.gart.first, Gart::bytes);
    if (!invalidate(d) || !restore(d)) return;
    d.gart.active = false;
    (void)pci(d, abi::kDevMapPciDmaKeep, false);
}

} // namespace fb::rdna
