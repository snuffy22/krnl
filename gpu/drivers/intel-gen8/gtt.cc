// Intel Gen8 to Gen11 global GTT, PPGTT mirror, the pool behind FbDev::pixels and system memory for the engines
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gen8.h"
#include "regs.h"

namespace fb::gen8 {

namespace {

constexpr uint32_t kTableChunk = 16; // pages of page tables per system memory request
constexpr uint64_t kVaStart = 1ull << 32, kVaEnd = 1ull << 47; // client pages above the GGTT

// Private PAT (vol 2c PAT_INDEX): 0 write-back in LLC/eLLC, 1 write-combining, 2 write-through, 3 uncached.
// CHV snoops the CPU caches for entry 0 (bit 6, CHV and BSW only).
constexpr uint32_t kPatWb = 3u | 2u << 2 | 3u << 4, kPatWc = 1u, kPatWt = 2u | 2u << 2 | 3u << 4, kPatUc = 0u;
constexpr uint32_t kPatSnoopChv = 1u << 6;

void set_ggtt(const Device& d, uint64_t gtt, uint64_t v) { d.mmio.wr64(d.pte_base + static_cast<uint32_t>(gtt / kPage * 8), v); }
uint64_t get_ggtt(const Device& d, uint64_t gtt) { return d.mmio.rd64(d.pte_base + static_cast<uint32_t>(gtt / kPage * 8)); }

// Both tables: the PPGTT repeats the GGTT, so that engines see the same addresses in either
void set_pte(Device& d, uint64_t gtt, uint64_t v) {
    set_ggtt(d, gtt, v);
    if (d.ppgtt.ready()) (void)d.ppgtt.map(gtt, v);
}

void gtt_flush(Device& d) {
    (void)get_ggtt(d, 0);
    d.wr(reg::kGfxFlushCntl, 1);
    (void)d.rd(reg::kGfxFlushCntl);
    engine_tlb_invalidate(d);
}

template <class F> void holes(const gpu::Vec<GttRange>& used, uint64_t at, uint64_t end, F&& f) {
    while (at < end) {
        const uint64_t from = at;
        uint64_t next = end;
        for (const GttRange& r : used) {
            if (r.at <= at && r.end > at) at = r.end;
            else if (r.at > at && r.at < next) next = r.at;
        }
        if (at == from) f(at, next), at = next;
    }
}

uint64_t scratch_pte(const Device& d) { return pte(d.scratch_bus, false); }

void unmap(Device& d, uint64_t at, uint64_t end) {
    for (; at < end; at += kPage) set_pte(d, at, scratch_pte(d));
}

// Page tables come in chunks of system memory
struct TablePool {
    Device* d = nullptr;
    uint8_t* cpu = nullptr;
    uint64_t bus[kTableChunk]{};
    uint32_t used = kTableChunk;
};

bool table_get(void* ctx, PtPage& p) {
    TablePool& t = *static_cast<TablePool*>(ctx);
    if (t.used == kTableChunk) {
        if (!(t.cpu = t.d->sys.dma_alloc(kTableChunk, t.bus))) return false;
        t.used = 0;
    }
    p.cpu = t.cpu + size_t{t.used} * kPage, p.bus = t.bus[t.used++];
    return true;
}

void table_flush(void* ctx, const uint8_t* p, size_t n) {
    if (!static_cast<TablePool*>(ctx)->d->info_hw->llc) cache_flush(p, n);
}

size_t sys_maps_above(const Device& d, uint64_t off) {
    size_t lo = 0, hi = d.sys_maps.size();
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (d.sys_maps[mid].off <= off) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

bool sys_map_add(Device& d, const SysMap& m) {
    const size_t to = sys_maps_above(d, m.off);
    size_t i = d.sys_maps.size();
    if (!d.sys_maps.push({})) return false;
    for (; i > to; --i) d.sys_maps[i] = d.sys_maps[i - 1];
    d.sys_maps[i] = m;
    return true;
}

void sys_map_remove(Device& d, const SysMap* m) {
    for (size_t i = static_cast<size_t>(m - &d.sys_maps[0]); i + 1 < d.sys_maps.size(); ++i) d.sys_maps[i] = d.sys_maps[i + 1];
    d.sys_maps.pop();
}

// Client pages, only in the PPGTT; without a shared LLC only CHV snoops (open question for BXT, GLK, EHL)
bool sys_coherent(const Device& d) { return d.info_hw->llc || d.chip.platform == Platform::kChv; }

void va_unmap(Device& d, uint64_t va, uint64_t size) {
    for (uint64_t i = 0; i < size; i += kPage) d.ppgtt.unmap(va + i);
    engine_tlb_invalidate(d);
}

} // namespace

// PTE for 4KB Page (vol 5): present, writable, PAT entry 0 (cached) or 3 (PCD | PWT, uncached)
uint64_t pte(uint64_t bus, bool cached) { return (bus & kPteAddr) | kPteP | kPteRw | (cached ? 0 : kPtePcd | kPtePwt); }

void cache_flush([[maybe_unused]] const uint8_t* p, [[maybe_unused]] size_t n) {
#if defined(__i386__) || defined(__x86_64__)
    for (size_t i = 0; i < n; i += 64) asm volatile("clflush %0" : : "m"(p[i]));
#endif
    wmb();
}

void pat_init(Device& d) {
    const uint32_t wb = kPatWb | (d.chip.platform == Platform::kChv ? kPatSnoopChv : 0u);
    d.wr(reg::kPatLo, wb | kPatWc << 8 | kPatWt << 16 | kPatUc << 24);
    d.wr(reg::kPatHi, wb * 0x01010101u);
}

// GGC (vol 12, CHV vol 2c GGC): GGMS gives the GGTT entries, 8 bytes per 4 KiB page
bool gtt_init(Device& d, uint32_t ggc, uint64_t bdsm) {
    const uint32_t ggms = d.chip.platform == Platform::kChv ? ggc >> 8 & 3 : ggc >> 6 & 3;
    d.gtt_size = ggms ? (uint64_t{1} << ggms << 20) / 8 * kPage : 0;
    d.stolen = bdsm & ~0xfffffull;
    d.log("gtt: bytes ", d.gtt_size, " stolen memory at ", d.stolen);
    if (!d.gtt_size) return d.fail("gtt: no GTT memory");
    if (d.gtt_size / kPage * 8 > d.pte_base) return d.fail("gtt: entries larger than half of BAR0");
    return true;
}

// The pool starts at the firmware framebuffer, whose entries stay, and continues in system memory. The rest of the
// aperture holds what other planes show; the GGTT behind the aperture is for the driver's memory.
// Every GGTT run the firmware mapped besides the framebuffer, for displays whose planes the driver cannot read
bool firmware_ranges(Device& d, uint64_t fb_off, uint64_t fb_end, gpu::Vec<GttRange>& used) {
    uint64_t from = 0;
    bool in = false;
    for (uint64_t at = 0; at <= d.gtt_size; at += kPage) {
        const bool mapped = at < d.gtt_size && (at < fb_off || at >= fb_end) && get_ggtt(d, at) & kPteP;
        if (mapped && !in) from = at;
        if (!mapped && in && !used.push({from, at})) return d.fail("pool: out of memory");
        in = mapped;
    }
    d.log("pool: firmware GGTT runs kept ", used.size());
    return true;
}

bool pool_init(Device& d, uint32_t fb_off, uint32_t fb_bytes, uint64_t aperture, uint64_t ram) {
    const uint64_t fb_end = fb_off + ((fb_bytes + kPage - 1) & ~uint64_t{kPage - 1});
    uint64_t end = aperture < d.gtt_size ? aperture : d.gtt_size;
    if (fb_end >= end) return d.fail("pool: framebuffer outside the aperture");
    gpu::Vec<GttRange> used;
    // CHV: all firmware GGTT runs stay when no plane of the VLV display shows the framebuffer
    bool found = true;
    if (d.chip.platform == Platform::kChv ? !chv_display_take(d, fb_off, used, found) : !display_take(d, fb_off, used)) return false;
    if (!found && !firmware_ranges(d, fb_off, fb_end, used)) return false;
    for (const GttRange& r : used) if (r.at >= fb_end && r.at < end) end = r.at;
    for (uint64_t at = fb_off; at < fb_end; at += kPage)
        if (!(get_ggtt(d, at) & kPteP)) return d.fail("pool: framebuffer page without GTT entry");

    if (!d.sys.dma_alloc(1, &d.scratch_bus)) return d.fail("pool: no scratch page");
    uint64_t want = end - fb_end;
    if (want > ram / 8) want = ram / 8 & ~uint64_t{kPage - 1};
    uint8_t* cpu = nullptr;
    gpu::Vec<uint64_t> bus;
    for (; want >= 1u << 20; want = want / 2 & ~uint64_t{kPage - 1}) {
        const uint32_t n = static_cast<uint32_t>(want / kPage);
        if (bus.resize(n) && (cpu = d.sys.dma_alloc(n, bus.data()))) break;
    }
    if (!cpu) want = 0;
    else cache_flush(cpu, want); // the aperture writes around the CPU caches

    uint64_t at = fb_end;
    for (uint64_t i = 0; i < want / kPage; ++i, at += kPage) set_ggtt(d, at, pte(bus[i], false));
    if (!used.push({fb_off, at})) return d.fail("pool: out of memory");
    holes(used, 0, d.gtt_size, [&](uint64_t from, uint64_t to) { unmap(d, from, to); });
    gtt_flush(d);
    d.pool = fb_off;
    d.vram_bytes = at - fb_off;
    d.log("pool: bytes ", at - fb_off, " from system memory ", want);

    bool ok = false;
    if (aperture < d.gtt_size) holes(used, aperture, d.gtt_size - kPage, [&](uint64_t from, uint64_t to) {
        if (ok) d.gtt_heap.release(from, to - from);
        else ok = d.gtt_heap.init(from, to - from);
    });
    if (!ok) return d.fail("gtt: no space behind the aperture");
    return d.va_heap.init(kVaStart, kVaEnd - kVaStart) ? true : d.fail("gtt: no PPGTT address space");
}

// The PPGTT gets the entries of the GGTT that exist so far; set_pte() keeps both alike from now on.
bool ppgtt_init(Device& d) {
    auto* t = gpu::make<TablePool>();
    if (!t) return d.fail("ppgtt: out of memory");
    t->d = &d;
    const PtSource src{t, table_get, table_flush};
    if (!d.ppgtt.init(src, scratch_pte(d), kPteP | kPteRw)) return d.fail("ppgtt: out of memory");
    for (uint64_t at = 0; at < d.gtt_size; at += kPage) {
        uint64_t v = get_ggtt(d, at);
        if (v == scratch_pte(d) || !(v & kPteP)) continue;
        // Firmware GGTT entries can lack the PPGTT write bit. Only the
        // framebuffer taken over by this driver needs write access.
        // On Gen9 the display can see stale lines with the firmware's
        // cache bits. Match the uncached PPGTT mappings of the rest of
        // the scanout pool, including pages reused after a smaller mode.
        if (at >= d.pool && at - d.pool < d.fb_bytes)
            v = d.verx10() == 90 ? pte(v, false) : v | kPteRw;
        if (!d.ppgtt.map(at, v)) return d.fail("ppgtt: out of memory");
    }
    d.log("ppgtt: tables ", d.ppgtt.pages());
    return true;
}

uint64_t ppgtt_bytes(const Device& d) { return d.ppgtt.pages() * kPage; }

// Driver memory in the GGTT, cached where the LLC is shared; otherwise the CPU flushes what it wrote
bool sysmem_alloc(Device& d, Mem& m, uint64_t bytes) {
    const uint32_t n = static_cast<uint32_t>((bytes + kPage - 1) / kPage);
    const uint64_t at = d.gtt_heap.alloc(uint64_t{n} * kPage, kPage);
    gpu::Vec<uint64_t> bus;
    uint32_t handle = 0;
    uint8_t* cpu = at && bus.resize(n) ? d.sys.dma_alloc(n, bus.data(), &handle) : nullptr;
    if (!cpu) {
        if (at) d.gtt_heap.release(at, uint64_t{n} * kPage);
        return false;
    }
    const bool cached = d.info_hw->llc;
    if (!cached) cache_flush(cpu, size_t{n} * kPage);
    for (uint32_t i = 0; i < n; ++i) set_pte(d, at + uint64_t{i} * kPage, pte(bus[i], cached));
    gtt_flush(d);
    m = Mem{cpu, at, uint64_t{n} * kPage, handle, false};
    return true;
}

void sysmem_free(Device& d, Mem& m) {
    unmap(d, m.gtt, m.gtt + m.size);
    gtt_flush(d);
    d.gtt_heap.release(m.gtt, m.size);
    d.sys.dma_free(m.handle);
    m = Mem{};
}

const SysMap* sys_map_at(const Device& d, uint64_t off) {
    const size_t i = sys_maps_above(d, off);
    return i && off - d.sys_maps[i - 1].off < d.sys_maps[i - 1].size ? &d.sys_maps[i - 1] : nullptr;
}

// Shared buffers and BOs in system memory: PPGTT addresses above the GGTT, as pool offsets
void sys_hooks(Device& d) {
    if (!sys_coherent(d)) return d.log("gtt: no snooped system memory on this platform, sys maps off");
    d.sys_max_addr = kPteAddr + kPage;
    d.hw_sys_map = [](FbDev* self, const uint64_t* bus, uint32_t count, uint32_t page, uint8_t* cpu, uint64_t& off) {
        Device& d = dev(self);
        const uint64_t size = uint64_t{count} * page;
        const uint64_t va = size && page % kPage == 0 ? d.va_heap.alloc(size, kPage) : 0;
        if (!va) return false;
        if (!sys_map_add(d, {va - d.pool, size, cpu, 0})) return d.va_heap.release(va, size), false;
        for (uint64_t i = 0; i < size; i += kPage)
            if (!d.ppgtt.map(va + i, pte(bus[i / page] + i % page, true))) {
                va_unmap(d, va, i);
                sys_map_remove(d, sys_map_at(d, va - d.pool));
                d.va_heap.release(va, size);
                return false;
            }
        off = va - d.pool;
        return true;
    };
    d.hw_sys_unmap = [](FbDev* self, uint64_t off) {
        Device& d = dev(self);
        const SysMap* m = sys_map_at(d, off);
        if (!m) return;
        va_unmap(d, d.pool + off, m->size);
        d.va_heap.release(d.pool + off, m->size);
        sys_map_remove(d, m);
    };
    d.hw_sys_take = [](FbDev* self, uint64_t bytes, uint64_t& off, uint8_t*& cpu) {
        Device& d = dev(self);
        const uint32_t n = static_cast<uint32_t>((bytes + kPage - 1) / kPage);
        if (!bytes || bytes > d.sys_limit || d.sys_used > d.sys_limit - bytes) return false;
        gpu::Vec<uint64_t> bus;
        uint32_t handle = 0;
        const uint64_t size = uint64_t{n} * kPage, va = bus.resize(n) ? d.va_heap.alloc(size, kPage) : 0;
        uint8_t* p = va ? d.sys.dma_alloc(n, bus.data(), &handle) : nullptr;
        bool ok = p && sys_map_add(d, {va - d.pool, size, p, handle});
        for (uint32_t i = 0; ok && i < n; ++i) ok = d.ppgtt.map(va + uint64_t{i} * kPage, pte(bus[i], true));
        if (!ok) {
            if (const SysMap* m = p ? sys_map_at(d, va - d.pool) : nullptr) sys_map_remove(d, m);
            if (p) va_unmap(d, va, size), d.sys.dma_free(handle);
            if (va) d.va_heap.release(va, size);
            return false;
        }
        d.sys_used += size;
        off = va - d.pool, cpu = p;
        return true;
    };
    d.hw_sys_give = [](FbDev* self, uint64_t off) {
        Device& d = dev(self);
        const SysMap* s = sys_map_at(d, off);
        if (!s || !s->handle) return;
        const uint64_t size = s->size;
        const uint32_t handle = s->handle;
        va_unmap(d, d.pool + off, size);
        d.va_heap.release(d.pool + off, size);
        sys_map_remove(d, s);
        d.sys_used -= size;
        d.sys.dma_free(handle);
    };
}

} // namespace fb::gen8
