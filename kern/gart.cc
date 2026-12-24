// kDevMapAgpGart: the AGP GART of the chipset for the driver of a bound AGP display device
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// The kernel allocates and writes every table level; a driver binds pages of shared memory it pinned for DMA. Each
// bound page holds a reference of its object until it is unbound. Without an IOMMU the bound bus master reaches all
// memory anyway, so the GART adds no reach; it only must not point at pages that went back to the allocator. The
// chipset code (kern/agp.cc, kern/agp/*.cc) reaches the hardware only through g_hw below.

#include "internal.h"
#include "agp.h"

namespace kern_int {

namespace {

namespace agp = kern::agp;

uint32_t hw_cfg_read(agp::Bdf d, uint16_t reg) { return g_hal->pci_read32(d.bus, d.slot, d.func, reg); }
void hw_cfg_write(agp::Bdf d, uint16_t reg, uint32_t v) { g_hal->pci_write32(d.bus, d.slot, d.func, reg, v); }

void hw_cfg_rmw(agp::Bdf d, uint16_t reg, uint32_t v, uint32_t mask, uint32_t w1c) {
    const uint16_t at = reg & ~3u;
    g_hal->pci_write32(d.bus, d.slot, d.func, at, agp::narrow_dword(g_hal->pci_read32(d.bus, d.slot, d.func, at), reg, v, mask, w1c));
}
void hw_cfg_write16(agp::Bdf d, uint16_t reg, uint16_t v, uint32_t w1c) {
    if (g_hal->pci_write16) g_hal->pci_write16(d.bus, d.slot, d.func, reg, v);
    else hw_cfg_rmw(d, reg, v, 0xffffu, w1c);
}
void hw_cfg_write8(agp::Bdf d, uint16_t reg, uint8_t v, uint32_t w1c) {
    if (g_hal->pci_write8) g_hal->pci_write8(d.bus, d.slot, d.func, reg, v);
    else hw_cfg_rmw(d, reg, v, 0xffu, w1c);
}
bool hw_present(agp::Bdf d, uint16_t* vendor, uint16_t* device) {
    const uint32_t id = g_hal->pci_read32(d.bus, d.slot, d.func, 0);
    if (id == 0xffffffffu || (id & 0xffffu) == 0xffffu) return false;
    *vendor = static_cast<uint16_t>(id), *device = static_cast<uint16_t>(id >> 16);
    return true;
}
uint32_t hw_mmio_read(uintptr_t a, uint8_t bytes) {
    return bytes == 1 ? *reinterpret_cast<volatile uint8_t*>(a) : bytes == 2 ? *reinterpret_cast<volatile uint16_t*>(a)
                                                                             : *reinterpret_cast<volatile uint32_t*>(a);
}
void hw_mmio_write(uintptr_t a, uint8_t bytes, uint32_t v) {
    if (bytes == 1) *reinterpret_cast<volatile uint8_t*>(a) = static_cast<uint8_t>(v);
    else if (bytes == 2) *reinterpret_cast<volatile uint16_t*>(a) = static_cast<uint16_t>(v);
    else *reinterpret_cast<volatile uint32_t*>(a) = v;
}
uintptr_t hw_map(uint64_t bus, size_t len) {
    return g_hal->map_mmio ? reinterpret_cast<uintptr_t>(g_hal->map_mmio(static_cast<hal::PhysAddr>(g_boot->pci_mem_phys + bus), len)) : 0;
}
void hw_unmap(uintptr_t va, size_t len) {
    if (g_hal->unmap_mmio) g_hal->unmap_mmio(reinterpret_cast<void*>(va), len);
}
void hw_delay_us(uint32_t us) {
    const uint64_t end = g_hal->timer_now() + (uint64_t{us} * g_boot->timer_freq_hz + 999999u) / 1000000u;
    while (g_hal->timer_now() < end) {}
}

uint32_t hw_cpu_count() {
    uint32_t n = 0;
    for (const uint32_t cpu : g_online_cpus) (void)cpu, ++n;
    return n;
}
// Online CPU number i
bool hw_msr(uint32_t i, uint32_t msr, uint64_t* v, bool write) {
    for (const uint32_t cpu : g_online_cpus)
        if (!i--) return cpu_reg_on(cpu, msr, v, write, hal::PmuOp::kNone, true) == 0;
    return false;
}
void* hw_alloc(size_t bytes) {
    const hal::PhysAddr pa = g_pmm.alloc_contiguous((bytes + kern::Pmm::kPageSize - 1u) / kern::Pmm::kPageSize, kern::PageUse::kKernel);
    return pa ? reinterpret_cast<void*>(kern::PageHeap::direct_base + static_cast<uintptr_t>(pa)) : nullptr;
}
void hw_release(void* p, size_t bytes) {
    g_pmm.free_contiguous(static_cast<hal::PhysAddr>(reinterpret_cast<uintptr_t>(p) - kern::PageHeap::direct_base),
                          (bytes + kern::Pmm::kPageSize - 1u) / kern::Pmm::kPageSize);
}

// "device-rev" of the first device tree node called name (unit address aside), ~0u without
uint32_t hw_platform_rev(const char* name) {
    hal::fdt::FdtView fdt;
    uint32_t rev = ~0u;
    if (!open_boot_fdt(fdt)) return rev;
    fdt.walk([&](const hal::fdt::Node& n) {
        size_t i = 0;
        while (name[i] && n.name[i] == name[i]) ++i;
        if (rev == ~0u && !name[i] && (!n.name[i] || n.name[i] == '@')) rev = n.prop_u32("device-rev", ~0u);
    });
    return rev;
}

constexpr agp::Hw g_hw{hw_cfg_read,  hw_cfg_write, hw_cfg_write16, hw_cfg_write8, hw_present, hw_mmio_read, hw_mmio_write, hw_map,
                       hw_unmap,     hw_delay_us,  hw_cpu_count,   hw_msr,        hw_alloc,   hw_release,   hw_platform_rev};

struct Gart {
    uint32_t pid = 0;
    int32_t dev = -1; // g_pci_devs index of the display device
    uint8_t dev_cap = 0;
    agp::Ctx c;
    hal::PhysAddr table = 0;  // one level: the table; kMem*: the directory page
    size_t table_pages = 0;
    hal::PhysAddr tags = 0, scratch = 0, scratch_leaf = 0;
    size_t tag_pages = 0;
    kern::Vec<uint64_t> leaf_pa; // two levels: each leaf its own page
    kern::Vec<uint32_t*> leaf;   // every table level's entries by leaf
    uint64_t aper_cpu = 0;
    agp::Table t;
};
Gart g_gart;

// Tables of a chipset that cannot turn translation off (Ops::keeps_translation), every entry at the scratch page, from
// revoke until another enable has pointed the bridge elsewhere; the aperture stays closed to everyone meanwhile
struct Sealed {
    hal::PhysAddr table = 0, scratch = 0, scratch_leaf = 0;
    size_t table_pages = 0;
    kern::Vec<uint64_t> leaf_pa;
    agp::Aperture ap; // owner 0: closed to everyone
};
Sealed g_sealed;

void free_sealed() {
    Sealed& s = g_sealed;
    if (s.table) g_pmm.free_contiguous(s.table, s.table_pages);
    for (uint64_t pa : s.leaf_pa) g_pmm.free_page(static_cast<hal::PhysAddr>(pa));
    if (s.scratch) g_pmm.free_page(s.scratch);
    if (s.scratch_leaf) g_pmm.free_page(s.scratch_leaf);
    s.leaf_pa.release();
    s.table = s.scratch = s.scratch_leaf = 0, s.table_pages = 0, s.ap = agp::Aperture{};
}

uint8_t agp_cap(const PciDevice& d) {
    if (!d.caps_ptr) return 0;
    uint8_t cp = d.caps_ptr;
    for (int hops = 0; hops < 48 && cp >= 0x40u; ++hops) {
        const uint32_t w = g_hal->pci_read32(d.bus, d.slot, d.func, cp);
        if ((w & 0xffu) == abi::kPciCapIdAgp) return cp;
        const uint8_t next = static_cast<uint8_t>(w >> 8 & 0xfcu);
        if (next == cp) break;
        cp = next;
    }
    return 0;
}

int32_t find_dev(uint64_t bdf) {
    for (size_t i = 0; i < g_pci_devs.size(); ++i) {
        const PciDevice& d = g_pci_devs[i];
        if (abi::pci_encode_bdf(d.bus, d.slot, d.func) == bdf) return static_cast<int32_t>(i);
    }
    return -1;
}

// The first host bridge with an entry among the chipset families of this architecture
const PciDevice* chipset_dev(const agp::Chipset** row) {
    for (const PciDevice& d : g_pci_devs)
        if (d.cls == abi::kPciClassBridge && d.sub == 0 && (*row = agp::chipset(d.vendor, d.device))) return &d;
    return nullptr;
}

// The display device sits at the AGP port of this chipset: directly behind a PCI-PCI bridge on its bus, on its bus, or
// on a root bus of its own
bool at_port(const PciDevice& d, const PciDevice& chip, uint32_t flags) {
    if (flags & agp::kSameBus) return d.bus == chip.bus && d.parent == chip.parent;
    if (flags & agp::kPeerRoot) return d.parent < 0 && chip.parent < 0 && d.bus != chip.bus;
    if (!(flags & agp::kBehindPort) || d.parent < 0 || static_cast<size_t>(d.parent) >= g_pci_devs.size()) return false;
    const PciDevice& up = g_pci_devs[static_cast<size_t>(d.parent)];
    return d.bus != chip.bus && up.bus == chip.bus && up.parent == chip.parent && up.cls == abi::kPciClassBridge && up.sub == 4;
}

template <class T> T* direct(hal::PhysAddr pa) { return reinterpret_cast<T*>(kern::PageHeap::direct_base + static_cast<uintptr_t>(pa)); }
hal::PhysAddr phys(const void* p) { return static_cast<hal::PhysAddr>(reinterpret_cast<uintptr_t>(p) - kern::PageHeap::direct_base); }

void clean(hal::PhysAddr pa, size_t bytes) {
    if (g_hal->cache_clean) g_hal->cache_clean(pa, bytes);
}

// Table memory [p, p + bytes) changed: out of the CPU caches, out of a chipset cache
void sync_table(const void* p, size_t bytes) {
    clean(phys(p), bytes);
    if (!g_gart.c.ops->page_sync) return;
    const hal::PhysAddr first = phys(p) & ~hal::PhysAddr{agp::kPage - 1u};
    for (hal::PhysAddr pa = first; pa < phys(p) + bytes; pa += agp::kPage) g_gart.c.ops->page_sync(g_gart.c, pa);
}

// After entries changed: out of the caches, then out of the bridge's
void sync(uint32_t page, uint32_t n) {
    g_gart.t.pieces(page, n, [](uint32_t* p, uint32_t run) { sync_table(p, size_t{run} * 4u); });
    cache_wb_other_cpus();
    g_gart.c.ops->flush(g_gart.c);
}

// Pages that leave or enter the aperture go through the chipset cache where the chipset has one
void sync_pages(uint32_t page, uint32_t n) {
    if (!g_gart.c.ops->page_sync) return;
    for (uint32_t i = 0; i < n; ++i)
        if (g_gart.t.tag(page + i)) g_gart.c.ops->page_sync(g_gart.c, g_gart.c.ops->pa(g_gart.t.entry(page + i)));
}

void unbind(uint32_t page, uint32_t n) {
    g_gart.t.unbind(page, n, sync_pages, sync, [](uint32_t shm, uint32_t pages) { shm_unref(shm, pages); });
}

void free_tables() {
    Gart& g = g_gart;
    if (g.c.regs) g.c.hw->unmap(g.c.regs, g.c.regs_len);
    if (g.c.aper_map) g.c.hw->unmap(g.c.aper_map, g.c.aper_map_len);
    if (g.c.saved) g.c.hw->release(g.c.saved, g.c.saved_bytes);
    if (g.table) g_pmm.free_contiguous(g.table, g.table_pages);
    for (uint64_t pa : g.leaf_pa) g_pmm.free_page(static_cast<hal::PhysAddr>(pa));
    if (g.tags) g_pmm.free_contiguous(g.tags, g.tag_pages);
    if (g.scratch) g_pmm.free_page(g.scratch);
    if (g.scratch_leaf) g_pmm.free_page(g.scratch_leaf);
    g.leaf_pa.release(), g.leaf.release();
    g.pid = 0, g.dev = -1, g.dev_cap = 0, g.c = agp::Ctx{}, g.table = g.tags = g.scratch = g.scratch_leaf = 0;
    g.table_pages = g.tag_pages = 0, g.aper_cpu = 0, g.t = agp::Table{};
}

// After unbind of everything: every entry at the scratch page, flushed, no shm reference left. The table levels and
// the scratch pages move to g_sealed; free_tables then leaves them alone
void seal() {
    Gart& g = g_gart;
    Sealed& s = g_sealed;
    s.table = g.table, s.table_pages = g.table_pages, s.scratch = g.scratch, s.scratch_leaf = g.scratch_leaf;
    s.leaf_pa.swap(g.leaf_pa);
    s.ap = agp::Aperture{g.aper_cpu, g.c.geo.cpu_view ? g.c.geo.aper_size : 0, 0};
    g.table = g.scratch = g.scratch_leaf = 0, g.table_pages = 0;
}

// Everything bound goes, then AGP and translation are off (the device first, then the bridge), then no directory
// entry stays valid before the pages are freed
void revoke() {
    if (!g_gart.pid) return;
    const agp::Ctx& c = g_gart.c;
    unbind(0, g_gart.t.count());
    if (g_gart.dev >= 0 && static_cast<size_t>(g_gart.dev) < g_pci_devs.size()) {
        const PciDevice& d = g_pci_devs[static_cast<size_t>(g_gart.dev)];
        g_hal->pci_write32(d.bus, d.slot, d.func, static_cast<uint16_t>(g_gart.dev_cap + agp::kCapCommand), 0);
    }
    c.hw->cfg_write(c.agp, static_cast<uint16_t>(c.cap + agp::kCapCommand), 0);
    c.ops->disable(c);
    if (c.ops->unclaim) c.ops->unclaim(c);
    if (c.ops->keeps_translation) {
        seal();
    } else {
        g_gart.t.teardown_dir();
        if (g_gart.c.geo.dir == agp::Dir::kMemAbsolute || g_gart.c.geo.dir == agp::Dir::kMemRelative) clean(g_gart.table, agp::kPage);
    }
    cache_wb_other_cpus();
    kwrite("[kern] agp: GART of pid %u off%s\n", g_gart.pid, c.ops->keeps_translation ? ", its tables kept and the aperture closed" : "");
    free_tables();
}

// The table levels the geometry asks for, below its reach; every entry free
int32_t alloc_tables() {
    Gart& g = g_gart;
    const agp::Geometry& geo = g.c.geo;
    const hal::PhysAddr below = static_cast<hal::PhysAddr>(geo.table_reach);
    const uint32_t nleaves = (geo.table_entries + agp::kLeafEntries - 1u) / agp::kLeafEntries;
    if (!g.leaf.reserve(nleaves)) return abi::kErrNoMem;
    if (geo.dir == agp::Dir::kNone) {
        // naturally aligned to its size as Linux's __get_free_pages gives it (generic.c:850-966)
        size_t pages = 1;
        while (pages * kern::Pmm::kPageSize < size_t{geo.table_entries} * 4u) pages *= 2u;
        g.table = g_pmm.alloc_contiguous_below(pages, below, pages * kern::Pmm::kPageSize, kern::PageUse::kKernel);
        if (!g.table) return abi::kErrNoMem;
        g.table_pages = pages;
        for (uint32_t k = 0; k < nleaves; ++k) g.leaf.push_back(direct<uint32_t>(g.table) + size_t{k} * agp::kLeafEntries);
    } else {
        if (!g.leaf_pa.reserve(nleaves)) return abi::kErrNoMem;
        for (uint32_t k = 0; k < nleaves; ++k) {
            const hal::PhysAddr pa = g_pmm.alloc_contiguous_below(1, below, 0, kern::PageUse::kKernel);
            if (!pa) return abi::kErrNoMem;
            g.leaf_pa.push_back(pa), g.leaf.push_back(direct<uint32_t>(pa));
        }
        if (geo.dir != agp::Dir::kOnChip) {
            g.table = g_pmm.alloc_contiguous_below(1, below, 0, kern::PageUse::kKernel);
            g.scratch_leaf = g_pmm.alloc_contiguous_below(1, below, 0, kern::PageUse::kKernel);
            if (!g.table || !g.scratch_leaf) return abi::kErrNoMem;
            g.table_pages = 1;
        }
    }
    g.tag_pages = (size_t{geo.entries} * 4u + kern::Pmm::kPageSize - 1u) / kern::Pmm::kPageSize;
    g.tags = g_pmm.alloc_contiguous(g.tag_pages, kern::PageUse::kKernel);
    g.scratch = g_pmm.alloc_contiguous_below(1, below < geo.page_reach ? below : static_cast<hal::PhysAddr>(geo.page_reach), 0,
                                             kern::PageUse::kKernel);
    if (!g.tags || !g.scratch) return abi::kErrNoMem;
    g_hal->phys_zero(g.scratch, kern::Pmm::kPageSize);
    clean(g.scratch, kern::Pmm::kPageSize);
    g.t.init(g.c.ops, g.leaf.begin(), geo.table_entries, geo.first, geo.entries, direct<uint32_t>(g.tags), g.scratch);
    const uint32_t base = geo.dir == agp::Dir::kMemAbsolute ? static_cast<uint32_t>(geo.aper_bus >> 22) : 0;
    if (geo.dir == agp::Dir::kMemAbsolute || geo.dir == agp::Dir::kMemRelative) {
        if (base + nleaves > agp::kLeafEntries) return abi::kErrInval;
        g.t.init_dir(direct<uint32_t>(g.table), geo.dir, base, g.leaf_pa.begin(), nleaves, direct<uint32_t>(g.scratch_leaf), g.scratch_leaf);
        sync_table(direct<uint32_t>(g.table), agp::kPage);
        sync_table(direct<uint32_t>(g.scratch_leaf), agp::kPage);
    }
    for (uint32_t k = 0; k < nleaves; ++k) {
        const uint32_t left = geo.table_entries - k * agp::kLeafEntries;
        sync_table(g.leaf[k], size_t{left < agp::kLeafEntries ? left : agp::kLeafEntries} * 4u);
    }
    cache_wb_other_cpus();
    return 0;
}

int32_t enable(Task* t, const PciDevice& d, int32_t dev, abi::AgpGart& a) {
    if (g_gart.pid) return g_gart.pid == t->pid ? abi::kErrExists : abi::kErrBusy;
    const uint8_t dev_cap = d.cls == abi::kPciClassDisplay ? agp_cap(d) : 0;
    if (!dev_cap) return abi::kErrNotImpl;
    const agp::Chipset* row = nullptr;
    const PciDevice* chip = chipset_dev(&row);
    if (!chip || !at_port(d, *chip, row->flags)) return abi::kErrNoEnt;
    Gart& g = g_gart;
    agp::Ctx& c = g.c;
    c = agp::Ctx{};
    c.hw = &g_hw, c.row = row, c.ops = row->ops, c.dev = {chip->bus, chip->slot, chip->func}, c.rev = chip->rev;
    c.subsys_device = chip->subsys_device, c.display_vendor = d.vendor;
    for (uint32_t i = 0; i < 6 && i < abi::kPciNumBars; ++i)
        if (!(chip->bars[i].flags & abi::kPciBarIo)) c.bar[i] = chip->bars[i].addr, c.bar_size[i] = chip->bars[i].size;
    c.agp = c.dev, c.cap = agp_cap(*chip);
    int32_t rc = c.ops->probe(c);
    if (rc == 0 && (!c.cap || !c.geo.entries || c.geo.first + c.geo.entries > c.geo.table_entries || (!c.geo.cpu_view && c.geo.aper_bus)))
        rc = abi::kErrNoEnt;
    if (rc == 0) {
        agp::read_version(c);
        g.aper_cpu = g_boot->pci_mem_phys + c.geo.aper_bus;
        for (uint32_t i = 0; c.geo.cpu_view && i < g_boot->mem_region_count; ++i) {
            const hal::MemRegion& r = g_boot->mem_regions[i];
            if (r.kind == hal::kMemUsable && r.base < g.aper_cpu + c.geo.aper_size && g.aper_cpu < r.base + r.size) rc = abi::kErrBusy;
        }
        if (c.geo.cpu_view) {
            kern::SpinLockGuard guard(g_dev_map_lock);
            for (const DevMapping& m : g_dev_maps)
                if (m.pa < g.aper_cpu + c.geo.aper_size && g.aper_cpu < m.pa + m.bytes) rc = abi::kErrBusy;
        }
    }
    if (rc == 0) rc = alloc_tables();
    const uint32_t cmd = rc ? 0 : agp::command(c, c.hw->cfg_read(c.agp, static_cast<uint16_t>(c.cap + agp::kCapStatus)),
                                               g_hal->pci_read32(d.bus, d.slot, d.func, static_cast<uint16_t>(dev_cap + agp::kCapStatus)), a.mode);
    if (rc == 0 && !cmd) rc = abi::kErrNotImpl;
    if (rc == 0 && c.ops->claim) rc = c.ops->claim(c);
    if (rc) {
        free_tables();
        return rc;
    }
    c.ops->enable(c, agp::Tables{g.table, g.leaf_pa.begin(), static_cast<uint32_t>(g.leaf_pa.size()), g.scratch});
    if (g_sealed.table || g_sealed.scratch) {
        c.ops->flush(c); // the bridge reads the new tables only
        free_sealed();
    }
    agp::write_command(c, agp::Bdf{d.bus, d.slot, d.func}, dev_cap, cmd | agp::kEnable);
    g.pid = t->pid, g.dev = dev, g.dev_cap = dev_cap;
    a.aper_pa = c.geo.aper_bus, a.aper_size = c.geo.aper_size, a.command = cmd | agp::kEnable;
    kwrite("[kern] agp: %s GART for %02x:%02x.%u, aperture 0x%llx %llu KiB, command 0x%x%s\n", row->name, d.bus, d.slot, d.func,
           static_cast<unsigned long long>(c.geo.aper_bus), static_cast<unsigned long long>(c.geo.aper_size >> 10), a.command,
           row->flags & agp::kUnverified ? " (UNVERIFIED chipset entry)" : "");
    return abi::kErrOk;
}

// Pages of shared memory the caller pinned for DMA itself (checked before); each takes a reference of the object
int32_t bind(const abi::AgpGart& a) {
    if (!g_gart.t.in_range(a.page, a.count)) return abi::kErrInval;
    if (!g_gart.t.unbound(a.page, a.count)) return abi::kErrBusy;
    const uint32_t per = g_boot->page_size / agp::kPage; // AGP pages in a CPU page
    {
        kern::SpinLockGuard sg(g_shm_lock);
        ShmObject* o = shm_obj_locked(a.shm);
        const uint64_t agp_pages = o ? uint64_t{o->npages} * per : 0;
        if (!o || o->lazy || a.shm_page >= agp_pages || a.count > agp_pages - a.shm_page) return abi::kErrInval;
        auto pa = [&](uint32_t i) {
            const uint64_t at = a.shm_page + i;
            return o->page(static_cast<size_t>(at / per)) + static_cast<hal::PhysAddr>(at % per) * agp::kPage;
        };
        for (uint32_t i = 0; i < a.count; ++i)
            if (pa(i) + agp::kPage > g_gart.c.geo.page_reach) return abi::kErrInval;
        o->refs += a.count;
        g_gart.t.bind(a.page, a.count, a.shm, pa);
        // What the CPU wrote reaches memory before the device reads it; many pages: the whole cache at once
        if (a.count > 16u && g_hal->cache_wb_cpu) g_hal->cache_wb_cpu();
        else
            for (uint32_t i = 0; i < a.count; ++i) clean(pa(i), agp::kPage);
    }
    sync_pages(a.page, a.count);
    sync(a.page, a.count);
    return abi::kErrOk;
}

} // namespace

int32_t agp_gart_op(Task* t, const abi::Sqe& sqe) {
    abi::AgpGart a{};
    if (sqe.len < sizeof(a) || !copy_from_user(&a, static_cast<hal::VirtAddr>(sqe.addr), sizeof(a))) return abi::kErrInval;
    if (!g_hal->pci_read32 || !g_hal->pci_write32) return abi::kErrNotImpl;
    const int32_t dev = find_dev(sqe.aux[0]);
    if (dev < 0) return abi::kErrNoEnt;
    const PciDevice& d = g_pci_devs[static_cast<size_t>(dev)];
    if (d.owner_pid != t->pid) return abi::kErrPerm;
    if (a.action == abi::kAgpGartEnable) {
        const int32_t rc = enable(t, d, dev, a);
        return rc == abi::kErrOk && !copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &a, sizeof(a)) ? abi::kErrPerm : rc;
    }
    if (a.action == abi::kAgpGartBind) {
        const kern::ShmRef* r = process_of(t).vm.shm(a.shm);
        if (!r || !r->owned || !r->dma) return abi::kErrPerm;
    }
    if (!g_gart.pid) return abi::kErrNoEnt; // sealed tables bind nothing either
    if (!agp::Aperture{0, 0, g_gart.pid}.binds(t->pid) || g_gart.dev != dev) return abi::kErrPerm;
    switch (a.action) {
    case abi::kAgpGartBind: return bind(a);
    case abi::kAgpGartUnbind:
        if (!g_gart.t.in_range(a.page, a.count)) return abi::kErrInval;
        unbind(a.page, a.count);
        return abi::kErrOk;
    case abi::kAgpGartDisable: revoke(); return abi::kErrOk;
    default: return abi::kErrInval;
    }
}

// The display device loses its driver: the GART goes with it
void agp_gart_unbound(const PciDevice& d) {
    if (g_gart.pid && g_gart.dev >= 0 && &g_pci_devs[static_cast<size_t>(g_gart.dev)] == &d) revoke();
}

// Whether CPU addresses [pa, pa + bytes) meet the aperture of the GART of another process
bool agp_aperture_closed(uint32_t pid, uint64_t pa, uint64_t bytes) {
    const agp::Aperture on{g_gart.aper_cpu, g_gart.c.geo.cpu_view ? g_gart.c.geo.aper_size : 0, g_gart.pid};
    return g_sealed.ap.closed_to(pid, pa, bytes) || (g_gart.pid && on.closed_to(pid, pa, bytes));
}

} // namespace kern_int
