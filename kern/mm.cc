// Microkernel: Virtual memory, shared memory, DMA, and device mapping
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "internal.h"
#include "console_panel.h"

namespace kern_int {


namespace {

template <class Pick> void tlb_shootdown(Pick pick, [[maybe_unused]] bool global = false) {
    if (kTlbBroadcast || g_online_cpu_count <= 1u || !g_hal || !g_hal->ipi_send) return;
    const hal::CpuId me = current_cpu();
    bool sent = false;
    g_online_cpus.for_each([&](uint32_t c) {
        if (c == me || !pick(g_per_cpu[c])) return;
        PerCpu& pc = g_per_cpu[c];
        if (global) __atomic_store_n(&pc.tlb_global, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&pc.tlb_req, 1u, __ATOMIC_ACQ_REL);
        g_hal->ipi_send(c);
        sent = true;
    });
    if (!sent) return;
    __atomic_fetch_add(&g_tlb_shootdowns, 1u, __ATOMIC_RELAXED);
    // Freed pages may be reused right after this: never continue before every CPU answered.
    constexpr uint32_t kResendSpins = 500000u;
    g_online_cpus.for_each([&](uint32_t c) {
        if (c == me) return;
        PerCpu& pc = g_per_cpu[c];
        const uint32_t want = __atomic_load_n(&pc.tlb_req, __ATOMIC_ACQUIRE);
        uint32_t spins = 0, resent = 0;
        while (static_cast<int32_t>(__atomic_load_n(&pc.tlb_ack, __ATOMIC_ACQUIRE) - want) < 0) {
            service_pending_tlb_shootdown(me);
            service_cpu_reg_request(me);
            service_mailbox(me);
            kern::cpu_relax();
            if (++spins < kResendSpins) continue;
            spins = 0;
            g_hal->ipi_send(c);
            if (++resent == 100u) {
                KlogBuf log;
                log.fmt("[smp] cpu%u does not answer a TLB flush\n", static_cast<unsigned>(c));
                kwrite_buf(log.data, log.len);
            }
        }
    });
}

} // namespace

// Makes the CPUs running aspace drop its stale translations and waits for them (kern lock held). The others
// need no interrupt: the HAL flushes a changed address space when they load it.
void tlb_shootdown_broadcast(uint32_t aspace) {
    tlb_shootdown([aspace](const PerCpu& pc) {
        const size_t idx = __atomic_load_n(&pc.current_idx, __ATOMIC_ACQUIRE);
        return idx < kNoTask && __atomic_load_n(&g_tasks[idx].aspace, __ATOMIC_ACQUIRE) == aspace;
    });
}

void UnmappedPages::add(hal::PhysAddr page, size_t pages) {
    if (n == countof(pa)) flush();
    pa[n++] = page | (pages > 1u); // bit 0: a huge page
    taken += pages;
}

void UnmappedPages::flush() {
    if (n != 0) shoot_down();
    while (n != 0) {
        const hal::PhysAddr page = pa[--n] & ~hal::PhysAddr{1};
        for (size_t k = pa[n] & 1u ? kHugePages : 1u; k-- != 0;) g_pmm.free_page(page + static_cast<hal::PhysAddr>(k) * g_boot->page_size);
    }
}

void UnmappedPages::shoot_down() {
    if (alone && g_hal->tlb_flush_cpu) g_hal->tlb_flush_cpu();
    else tlb_shootdown_broadcast(aspace);
    shot_down = true;
}

bool UnmappedPages::take(hal::VirtAddr lo, hal::VirtAddr hi) {
    const uint32_t page_sz = g_boot->page_size;
    for (hal::VirtAddr va = lo; va < hi;) {
        hal::PhysAddr page = 0;
        uint32_t flags = 0;
        const bool mapped = g_hal->aspace_query_page(aspace, va, &page, &flags) && page != 0;
        if (mapped && g_hal->aspace_map_huge && (flags & hal::kMapHuge) != 0 && (va & (kHugePageSize - 1u)) == 0 && hi - va >= kHugePageSize) {
            g_hal->aspace_map_huge(aspace, va, 0, 0);
            add(page, kHugePages);
            va += kHugePageSize;
            continue;
        }
        if (mapped) {
            if (!g_hal->aspace_map_page(aspace, va, 0, 0) && !dying) return false;
            add(page);
        }
        va += page_sz;
    }
    return true;
}

// Kernel mappings went away or lost rights: every CPU, idle ones too, drops global entries as well
void tlb_shootdown_all() {
    if (g_hal && g_hal->tlb_flush_global_cpu) g_hal->tlb_flush_global_cpu();
    tlb_shootdown([](const PerCpu&) { return true; }, true);
}

#ifdef KRNL_SELFTEST
const void* volatile g_tlb_test_va = nullptr;

// The sum of the replies of the other CPUs to a mailbox request of this kind
static uint32_t ask_replies(uint32_t kind) {
    uint32_t n = 0;
    g_online_cpus.for_each([&](uint32_t c) {
        if (c == current_cpu()) return;
        PerCpu& pc = g_per_cpu[c];
        const uint32_t seq = __atomic_load_n(&pc.reply_seq, __ATOMIC_ACQUIRE);
        pc.to_cpu.push(InterCoreMsg{.kind = kind, .from_cpu = current_cpu(), .payload = 0, .reserved = 0});
        g_hal->ipi_send(c);
        for (uint32_t spin = 0; __atomic_load_n(&pc.reply_seq, __ATOMIC_ACQUIRE) == seq; ++spin) {
            if (spin % 1000000u == 999999u) g_hal->ipi_send(c);
            kern::cpu_relax();
        }
        n += pc.reply_val;
    });
    return n;
}

static hal::PhysAddr g_nx_page;
static const hal::MemRegion* g_nx_held;
static const kern::Vec<uint8_t>* g_nx_held_ok;

// kExecProbe on this CPU: how many of the test pages (each a ret) ran, plus the stores into code and read-only data
uint32_t nx_probe_here() {
    uint32_t ran = g_hal->probe_exec_phys(g_nx_page) ? 1u : 0u;
    for (size_t i = 0; i < g_nx_held_ok->size(); ++i)
        for (uint64_t o = 0; (*g_nx_held_ok)[i] && o < g_nx_held[i].size; o += kern::Pmm::kPageSize)
            ran += g_hal->probe_exec_phys(g_nx_held[i].base + o) ? 1u : 0u;
    return ran + g_hal->probe_write_image();
}

// nxtest: on every CPU a RAM page and the start code pages (still held) do not execute, the kernel's code takes no
// store. Each test page holds a ret, so a missing NX shows as a count, not a crash.
void nx_selftest(const hal::BootInfo& boot, const kern::Vec<uint8_t>& held) {
    if (!g_hal->probe_exec_phys || !g_hal->probe_write_image || !g_hal->phys_write) return;
    const uint8_t ret = 0xC3;
    g_nx_page = g_pmm.alloc_page();
    if (!g_nx_page) return;
    g_nx_held = boot.held_ram, g_nx_held_ok = &held;
    uint32_t pages = 1;
    g_hal->phys_write(g_nx_page, &ret, 1);
    for (size_t i = 0; i < held.size(); ++i)
        for (uint64_t o = 0; held[i] && o < boot.held_ram[i].size; o += kern::Pmm::kPageSize, ++pages)
            g_hal->phys_write(boot.held_ram[i].base + o, &ret, 1);
    const uint32_t bad = nx_probe_here() + (g_hal->ipi_send ? ask_replies(5) : 0u);
    g_pmm.free_page(g_nx_page);
    kwrite("[kern] nx self-test: %u CPUs, %u pages: %u executed or written: %s\n", g_online_cpu_count, pages, bad,
           bad == 0 ? "OK" : "FAILED");
}

// tlbtest: a global kernel page that every CPU has read must fault on every CPU once it is unmapped
void tlb_selftest() {
    if (!g_hal->test_map_page || !g_hal->test_unmap_page || !g_hal->probe_read || !g_hal->ipi_send) return;
    const hal::PhysAddr pa = g_pmm.alloc_page();
    void* va = pa ? g_hal->test_map_page(pa) : nullptr;
    if (!va) {
        if (pa) g_pmm.free_page(pa);
        kwrite("[kern] tlb self-test: no page\n");
        return;
    }
    // 1 per CPU that reads the page (kProbe)
    auto readers = [&] {
        uint64_t v = 0;
        return (g_hal->probe_read(va, &v) ? 1u : 0u) + ask_replies(4);
    };
    // Twice: a CPU loads CR3 at its first flush, which hides stale entries in the first round
    bool ok = true;
    for (uint32_t round = 1; round <= 2; ++round) {
        g_tlb_test_va = g_hal->test_map_page(pa);
        const uint32_t before = readers();
        g_hal->test_unmap_page(va);
        tlb_shootdown_all();
        const uint32_t after = readers();
        g_tlb_test_va = nullptr;
        ok = ok && before == g_online_cpu_count && after == 0;
        kwrite("[kern] tlb self-test %u: %u of %u CPUs read the kernel page, %u still after the unmap\n", round, before,
               g_online_cpu_count, after);
    }
    g_pmm.free_page(pa);
    kwrite("[kern] tlb self-test: %s\n", ok ? "OK" : "FAILED");
}
#endif

// Counts a request up on every other CPU and waits until its acknowledge count follows.
static void ask_other_cpus(volatile uint32_t PerCpu::*req, volatile uint32_t PerCpu::*ack) {
    if (g_online_cpu_count <= 1u || !g_hal->ipi_send) return;
    const hal::CpuId me = current_cpu();
    g_online_cpus.for_each([&](uint32_t c) {
        if (c == me) return;
        __atomic_fetch_add(&(g_per_cpu[c].*req), 1u, __ATOMIC_ACQ_REL);
        g_hal->ipi_send(c);
    });
    constexpr uint32_t kResendSpins = 500000u;
    g_online_cpus.for_each([&](uint32_t c) {
        if (c == me) return;
        PerCpu& pc = g_per_cpu[c];
        const uint32_t want = __atomic_load_n(&(pc.*req), __ATOMIC_ACQUIRE);
        uint32_t spins = 0;
        while (static_cast<int32_t>(__atomic_load_n(&(pc.*ack), __ATOMIC_ACQUIRE) - want) < 0) {
            service_pending_tlb_shootdown(me);
            service_cpu_reg_request(me);
            service_mailbox(me);
            kern::cpu_relax();
            if (++spins < kResendSpins) continue;
            spins = 0;
            g_hal->ipi_send(c);
        }
    });
}

// After cache_clean where the HAL reached only this CPU's caches: the others write theirs back before the pages are
// used, so lines that tasks there wrote through cached mappings cannot write back over device data.
void cache_wb_other_cpus() {
    if (g_hal->cache_wb_cpu) ask_other_cpus(&PerCpu::cache_req, &PerCpu::cache_ack);
}

// After icache_sync, where that reached only this CPU's caches
void icache_sync_other_cpus() {
    if (g_hal->icache_sync_cpu) ask_other_cpus(&PerCpu::icache_req, &PerCpu::icache_ack);
}

void dev_maps_forget(hal::AspaceId aspace) {
    kern::SpinLockGuard guard(g_dev_map_lock);
    for (size_t i = g_dev_maps.size(); i > 0; --i) {
        if (g_dev_maps[i - 1].aspace == aspace) g_dev_maps.erase(i - 1);
    }
}

bool dev_va_overlaps(hal::AspaceId aspace, hal::VirtAddr va, uint64_t bytes, hal::VirtAddr* next) {
    kern::SpinLockGuard guard(g_dev_map_lock);
    for (const DevMapping& m : g_dev_maps) {
        if (m.aspace == aspace && va < m.va + m.bytes + m.reserved && m.va < va + bytes) {
            *next = m.va + static_cast<hal::VirtAddr>(m.bytes + m.reserved);
            return true;
        }
    }
    return false;
}

// Map [pa, pa + bytes) into t's device VA; reuses an identical existing mapping of the same aspace.
int32_t dev_map_alloc(Task* t, hal::PhysAddr pa, uint64_t bytes, uint32_t attr, hal::VirtAddr* out_va,
                      hal::VirtAddr required_va) {
    const uint32_t page_sz = g_boot->page_size;
    if (bytes == 0 || (pa & (page_sz - 1u)) != 0 || (bytes & (page_sz - 1u)) != 0) return abi::kErrInval;
    // Syscalls serialize on g_kern_lock; g_dev_map_lock only guards against dev_maps_forget() of other aspaces.
    {
        kern::SpinLockGuard guard(g_dev_map_lock);
        for (size_t i = g_dev_maps.size(); i > 0; --i) {
            const DevMapping& m = g_dev_maps[i - 1];
            if (m.aspace != t->aspace) continue;
            hal::PhysAddr cur = 0;
            if (g_hal->aspace_query_page && (!g_hal->aspace_query_page(t->aspace, m.va, &cur, nullptr) || cur != m.pa)) {
                g_dev_maps.erase(i - 1); // Unmapped by the task since
                continue;
            }
            if (m.pa == pa && m.attr == attr && m.bytes >= bytes) {
                if (required_va && required_va != m.va) return abi::kErrNoMem;
                *out_va = m.va;
                return abi::kErrOk;
            }
        }
    }
    const bool flat = g_hal->flat_memory, hal_window = flat || g_boot->dev_vsize != 0;
    if (flat && required_va && required_va != pa) return abi::kErrNoMem;
    const hal::VirtAddr base = flat ? static_cast<hal::VirtAddr>(pa) : hal_window ? g_boot->dev_vbase : default_mmap_base();
    const hal::VirtAddr end = flat ? base + static_cast<hal::VirtAddr>(bytes)
                                   : hal_window ? g_boot->dev_vbase + g_boot->dev_vsize : user_mmap_limit();
    const uint64_t tail = hal_window && pa && pa == g_boot->fb_spares && g_boot->dma_limit ? bytes : 0;
    if (bytes + tail > static_cast<uint64_t>(end - base)) return abi::kErrNoMem;
    // 2 MiB alignment for large apertures keeps page-table usage dense.
    const hal::VirtAddr align = !flat && !required_va && bytes >= 0x200000u ? 0x200000u : page_sz;
    const size_t pages = static_cast<size_t>(bytes / page_sz);
    hal::VirtAddr va = required_va ? required_va : base;
    for (;;) {
        va = (va + align - 1u) & ~(align - 1u);
        if (required_va && va != required_va) return abi::kErrNoMem;
        if (va < base || va > end || static_cast<uint64_t>(end - va) < bytes + tail) return abi::kErrNoMem;
        hal::VirtAddr next = 0;
        if (dev_va_overlaps(t->aspace, va, bytes + tail, &next)) {
            va = next;
            continue;
        }
        if (!hal_window) {
            hal::VirtAddr free_va = 0;
            if (!find_free_va_range(t, va, static_cast<size_t>(bytes), end, &free_va)) return abi::kErrNoMem;
            if (free_va != va) {
                va = free_va;
                continue;
            }
        }
        break;
    }
    {
        kern::SpinLockGuard guard(g_dev_map_lock);
        if (!g_dev_maps.push_back(DevMapping{t->aspace, attr, pa, bytes, va, tail})) return abi::kErrNoMem;
    }
    bool mapped_ok = true;
    {
        kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
        for (size_t p = 0; p < pages;) {
            const hal::VirtAddr pva = va + static_cast<hal::VirtAddr>(p) * page_sz;
            const hal::PhysAddr ppa = pa + static_cast<hal::PhysAddr>(p) * page_sz;
            if (g_hal->aspace_map_huge && (pva & (kHugePageSize - 1u)) == 0 && (ppa & (kHugePageSize - 1u)) == 0 &&
                pages - p >= kHugePages && g_hal->aspace_map_huge(t->aspace, pva, ppa, hal::kMapRead | hal::kMapWrite | attr)) {
                p += kHugePages;
                continue;
            }
            if (!g_hal->aspace_map_page(t->aspace, pva, ppa, hal::kMapRead | hal::kMapWrite | attr)) {
                for (size_t u = 0; u < p;) {
                    const hal::VirtAddr uva = va + static_cast<hal::VirtAddr>(u) * page_sz;
                    if (g_hal->aspace_map_huge && (uva & (kHugePageSize - 1u)) == 0 && p - u >= kHugePages &&
                        g_hal->aspace_map_huge(t->aspace, uva, 0, 0)) {
                        u += kHugePages;
                        continue;
                    }
                    g_hal->aspace_map_page(t->aspace, uva, 0, 0);
                    ++u;
                }
                mapped_ok = false;
                break;
            }
            ++p;
        }
    }
    if (!mapped_ok) {
        kern::SpinLockGuard guard(g_dev_map_lock);
        for (size_t i = g_dev_maps.size(); i > 0; --i) {
            if (g_dev_maps[i - 1].aspace == t->aspace && g_dev_maps[i - 1].va == va) {
                g_dev_maps.erase(i - 1);
                break;
            }
        }
        return abi::kErrNoMem;
    }
    *out_va = va;
    return abi::kErrOk;
}

// These pages can outlive gpu-srv if it dies during scanout. Keep them
// pinned until a replacement restores the firmware plane and releases them.
int32_t scanout_frame(Task* t, const abi::Sqe& sqe) {
    static hal::PhysAddr frames[2]{};
    using Op = abi::ScanoutOp;
    if (!(t->caps & kCapConsole)) return abi::kErrPerm;
    if (!g_boot->fb_spares || !g_boot->dma_limit || sqe.aux[0] >= 2 ||
        sqe.aux[1] > static_cast<uint32_t>(Op::Release) || sqe.len != sizeof(uint64_t)) return abi::kErrInval;
    const auto op = static_cast<Op>(sqe.aux[1]);
    const size_t span = g_boot->fb_spare_bytes, page = g_boot->page_size;
    hal::VirtAddr va = 0;
    {
        kern::SpinLockGuard guard(g_dev_map_lock);
        for (const auto& m : g_dev_maps) {
            if (m.pa != g_boot->fb_spares || m.reserved != 2 * span) continue;
            if (m.aspace != t->aspace) return abi::kErrPerm;
            va = m.va + m.bytes + sqe.aux[0] * span;
        }
    }
    if (!va || !span || span % page) return abi::kErrInval;
    auto& pa = frames[sqe.aux[0]];
    const size_t pages = span / page;
    if (op == Op::Acquire) {
        if (pa) return abi::kErrExists;
        pa = g_pmm.alloc_contiguous_below(pages, g_boot->dma_limit, 0, kern::PageUse::kKernel);
        if (!pa) return abi::kErrNoMem;
        size_t i = 0;
        {
            kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
            for (; i < span; i += page) {
                g_hal->phys_zero(pa + i, page);
                if (!g_hal->aspace_map_page(t->aspace, va + i, pa + i,
                        hal::kMapRead | hal::kMapWrite | hal::kMapDevice | hal::kMapWriteCombine)) break;
            }
            if (i != span) {
                while (i) g_hal->aspace_map_page(t->aspace, va + (i -= page), 0, 0);
            }
        }
        if (i != span) {
            g_pmm.free_contiguous(pa, pages);
            pa = 0;
            return abi::kErrNoMem;
        }
    }
    const uint64_t result = pa;
    const bool ok = copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &result, sizeof(result));
    if (pa && (op == Op::Release || (!ok && op == Op::Acquire))) {
        bool unmap_ok = true;
        {
            kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
            for (size_t i = 0; i < span; i += page) {
                if (!g_hal->aspace_map_page(t->aspace, va + i, 0, 0)) {
                    unmap_ok = false;
                    break;
                }
            }
        }
        tlb_shootdown_broadcast(t->aspace);
        if (!unmap_ok) return abi::kErrInval;
        g_pmm.free_contiguous(pa, pages);
        pa = 0;
    }
    return ok ? abi::kErrOk : abi::kErrPerm;
}

// kDevMapDtProp, kDevMapDtPhandle: properties of the node of a platform device the caller may map. Of phandle
// targets only the first reg, kind and platform index are returned, so no other device gets reachable.
int32_t dt_prop_op(Task* t, const abi::Sqe& sqe) {
    if (sqe.aux[0] >= g_boot->platform_device_count) return abi::kErrNoEnt;
    const hal::PlatformDevice& dev = g_boot->platform_devices[sqe.aux[0]];
    if (!(t->caps & platform_cap(dev.kind))) return abi::kErrPerm;
    const uint64_t names_len = sqe.aux[2];
    if (names_len == 0 || names_len >= abi::kDtNamesMax) return abi::kErrInval;
    char names[abi::kDtNamesMax];
    if (!copy_from_user(names, static_cast<hal::VirtAddr>(sqe.aux[1]), static_cast<size_t>(names_len))) return abi::kErrPerm;
    names[names_len] = '\0';
    hal::fdt::FdtView fdt;
    if (dev.fdt_node == 0 || !open_boot_fdt(fdt)) return abi::kErrNotImpl;
    const auto out = static_cast<hal::VirtAddr>(sqe.addr);
    return hal::fdt::dt_request(fdt, dev.fdt_node - 1u, sqe.op_flags == abi::kDevMapDtPhandle, names,
        static_cast<size_t>(names_len), sqe.offset, sqe.len,
        [&](size_t at, const void* src, size_t bytes) { return copy_to_user(out + at, src, bytes); },
        [&](uint32_t node, abi::DtPhandleTarget& info) {
            for (uint32_t i = 0; i < g_boot->platform_device_count; ++i) {
                if (g_boot->platform_devices[i].fdt_node != node + 1u) continue;
                info.dev_index = i;
                info.kind = g_boot->platform_devices[i].kind;
                return;
            }
        });
}

// kDevMapGpuTlbi: only for the AGX, whose UAT shares the CPU's broadcast TLB maintenance.
static int32_t gpu_tlbi_op(Task* t, const abi::Sqe& sqe) {
    if (sqe.aux[0] >= g_boot->platform_device_count) return abi::kErrNoEnt;
    const hal::PlatformDevice& dev = g_boot->platform_devices[sqe.aux[0]];
    if (dev.kind != abi::kPlatformAppleAgx) return abi::kErrPerm;
    if (!(t->caps & platform_cap(dev.kind))) return abi::kErrPerm;
    if (!g_hal->coproc_tlbi) return abi::kErrNotImpl;
    g_hal->coproc_tlbi(static_cast<uint32_t>(sqe.aux[1]), sqe.aux[2], sqe.offset);
    return abi::kErrOk;
}

// Maps a platform device's /reserved-memory region, or a further reg entry, like kDevMapPlatform maps the first.
static int32_t platform_map(Task* t, const hal::PlatformDevice& dev, uint64_t phys, uint64_t size, const abi::Sqe& sqe,
                            uint32_t attr = hal::kMapDevice) {
    if (size > 0xFFFFFFFFu) return abi::kErrTooBig;
    const uint64_t page = g_boot->page_size, offset = phys & (page - 1u);
    hal::VirtAddr va = 0;
    const uint64_t bytes = (offset + size + page - 1u) & ~(page - 1u);
    const int32_t rc = dev_map_alloc(t, phys - offset, bytes, attr, &va);
    if (rc != abi::kErrOk) return rc;
    abi::PlatformDevInfo info{.mmio_va = va + offset, .mmio_size = static_cast<uint32_t>(size), .irq = dev.irq,
                             .kind = dev.kind, .mac = {}, .reserved = {}, .clock_hz = dev.clock_khz * 1000u,
                             .compat = {}, .mmio_phys = phys, .dma_offset = dev.dma_offset};
    for (size_t i = 0; i < sizeof(info.mac); ++i) info.mac[i] = dev.mac[i];
    for (size_t i = 0; i < sizeof(info.compat); ++i) info.compat[i] = dev.compat[i];
    info.compat[sizeof(info.compat) - 1u] = '\0';
    return copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, sizeof(info)) ? abi::kErrOk : abi::kErrPerm;
}

// kDevMapPlatformCall: a HAL service for the driver of a device the caller may map.
static int32_t platform_call_op(Task* t, const abi::Sqe& sqe) {
    if (sqe.aux[0] >= g_boot->platform_device_count) return abi::kErrNoEnt;
    const hal::PlatformDevice& dev = g_boot->platform_devices[sqe.aux[0]];
    if (!(t->caps & platform_cap(dev.kind))) return abi::kErrPerm;
    if (!g_hal->platform_call) return abi::kErrNotImpl;
    abi::PlatformCall call{};
    if (sqe.len != sizeof(call) || !copy_from_user(&call, static_cast<hal::VirtAddr>(sqe.addr), sizeof(call)))
        return abi::kErrInval;
    if (call.data_len > abi::kPlatformCallDataMax) return abi::kErrTooBig;
    kern::ByteBuf bounce{};
    if (!bounce.reserve(call.data_len)) return abi::kErrNoMem;
    const uint32_t len = call.data_len;
    int32_t rc = abi::kErrPerm;
    if (!len || copy_from_user(bounce.data(), static_cast<hal::VirtAddr>(call.data), len)) {
        rc = g_hal->platform_call(dev, call, bounce.data());
        if ((len && !copy_to_user(static_cast<hal::VirtAddr>(call.data), bounce.data(), len)) ||
            !copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &call, sizeof(call)))
            rc = abi::kErrPerm;
    }
    bounce.release();
    return rc;
}

static int32_t lookup_rc(hal::fdt::Lookup rc) {
    return rc == hal::fdt::Lookup::kNoNode ? abi::kErrNotImpl
         : rc == hal::fdt::Lookup::kMalformed ? abi::kErrInval : abi::kErrNoEnt;
}

// The firmware console controls an unclaimed panel. After takeover only
// its PCI driver may blank it. Restore the backlight on either owner's exit.
static ConsolePanel panel;

static bool is_console_panel_dev(const PciDevice& d) {
    return !d.bus && d.slot == 2 && !d.func && d.cls == abi::kPciClassDisplay &&
           d.vendor == abi::kPciVendIntel && (d.device == 0x5916 || d.device == 0x3ea0);
}

static int32_t console_panel(Task* t, uint64_t op) {
    constexpr uint32_t caps = kCapConsole | kCapServer;
    if ((t->caps & caps) != caps) return abi::kErrPerm;
    if (panel.owner && panel.owner != t->pid) return abi::kErrBusy;
    if (op == abi::kPanelWake) return panel.wake() ? 0 : abi::kErrIo;
    if (op != abi::kPanelProbe && op != abi::kPanelBlank && op != abi::kPanelFrame) return abi::kErrInval;
    if (!g_boot->fb_phys || !g_hal->map_mmio) return abi::kErrNotImpl;
    for (const auto& d : g_pci_devs) {
        if (!is_console_panel_dev(d)) continue;
        if ((d.owner_pid || d.dma_pid) &&
            (op != abi::kPanelBlank || !panel.driver(t->pid, d.owner_pid, d.dma_pid))) return abi::kErrBusy;
        const auto& bar = d.bars[0];
        if (!bar.addr || (bar.flags & abi::kPciBarIo) || bar.size < 0xc8000 || !(d.cmd & abi::kPciCmdMemSpace))
            return abi::kErrNotImpl;
        const auto base = g_boot->pci_mem_phys + bar.addr;
        if (!panel.edp) panel.edp = static_cast<volatile uint32_t*>(g_hal->map_mmio(base + ConsolePanel::kEdp, 4));
        if (!panel.control) panel.control = static_cast<volatile uint32_t*>(g_hal->map_mmio(base + ConsolePanel::kControl, 4));
        if (op == abi::kPanelFrame) {
            // Same ownership and platform checks as backlight control. A
            // positive count is not proof of scanout until it changes.
            if (!panel.ready()) return abi::kErrIo;
            if (!panel.frame) panel.frame = static_cast<volatile uint32_t*>(g_hal->map_mmio(base + 0x70040, 4));
            if (!panel.frame) return abi::kErrNotImpl;
            const auto frame = *panel.frame;
            return frame == ~0u ? abi::kErrIo : static_cast<int32_t>(frame & 0x7fffffffu);
        }
        if (!panel.ready()) return abi::kErrNotImpl;
        if (op == abi::kPanelProbe) return 0;
        return panel.blank(t->pid) ? 0 : abi::kErrIo;
    }
    return abi::kErrNotImpl;
}

int32_t handle_dev_map(Task* t, const abi::Sqe& sqe) {
    if (sqe.op_flags == abi::kDevMapConsolePanel) return console_panel(t, sqe.aux[0]);
    if (sqe.op_flags == abi::kDevMapDtProp || sqe.op_flags == abi::kDevMapDtPhandle) return dt_prop_op(t, sqe);
    if (sqe.op_flags == abi::kDevMapGpuTlbi) return gpu_tlbi_op(t, sqe);
    if (sqe.op_flags == abi::kDevMapPlatformCall) return platform_call_op(t, sqe);
    if (sqe.op_flags == abi::kDevMapPciUsbScan) {
        constexpr uint32_t required = abi::kCapServer | abi::kCapConsole;
        if ((t->caps & required) != required) return abi::kErrPerm;
        return pci_scan_usb();
    }
    if (sqe.op_flags == abi::kDevMapScanout) return scanout_frame(t, sqe);
    if (sqe.op_flags == abi::kDevMapPlatform || sqe.op_flags == abi::kDevMapMediaPresent) {
        const uint64_t index = sqe.aux[0];
        if (index >= g_boot->platform_device_count) return abi::kErrNoEnt;
        const hal::PlatformDevice& dev = g_boot->platform_devices[index];
        const uint32_t cap = platform_cap(dev.kind);
        if (!(t->caps & cap)) return abi::kErrPerm;
        if (sqe.op_flags == abi::kDevMapMediaPresent)
            return dev.media_present ? static_cast<int32_t>(dev.media_present()) : static_cast<int32_t>(abi::kErrNotImpl);
        if (sqe.aux[1] && dev.kind != sqe.aux[1]) return abi::kErrPerm;
        if (sqe.len != sizeof(abi::PlatformDevInfo)) return abi::kErrInval;
        if (sqe.aux[2] == 0) return platform_map(t, dev, dev.phys, dev.size, sqe, dev.map_flags);
        if (sqe.aux[2] > 0xFFFFu) return abi::kErrNoEnt;
        if (dev.fdt_node == 0 && dev.regions) {
            if (sqe.aux[2] > dev.region_count) return abi::kErrNoEnt;
            const hal::PlatformRegion& r = dev.regions[sqe.aux[2] - 1u];
            return platform_map(t, dev, r.phys, r.size, sqe, r.map_flags);
        }
        hal::fdt::FdtView fdt;
        if (dev.fdt_node == 0 || !open_boot_fdt(fdt)) return abi::kErrNotImpl;
        uint64_t phys = 0, size = 0;
        const auto rc = hal::fdt::node_reg(fdt, dev.fdt_node - 1u, sqe.aux[2], phys, size);
        return rc == hal::fdt::Lookup::kOk ? platform_map(t, dev, phys, size, sqe) : lookup_rc(rc);
    }
    if (sqe.op_flags == abi::kDevMapPlatformRegion) {
        if (sqe.aux[0] >= g_boot->platform_device_count) return abi::kErrNoEnt;
        const hal::PlatformDevice& dev = g_boot->platform_devices[sqe.aux[0]];
        if (!(t->caps & platform_cap(dev.kind))) return abi::kErrPerm;
        if (sqe.len != sizeof(abi::PlatformDevInfo) || sqe.offset > 0xFFFFFFFFu) return abi::kErrInval;
        hal::fdt::FdtView fdt;
        if (dev.fdt_node == 0 || !open_boot_fdt(fdt)) return abi::kErrNotImpl;
        uint64_t phys = 0, size = 0;
        const auto rc = hal::fdt::memory_region(fdt, dev.fdt_node - 1u, static_cast<uint32_t>(sqe.offset), phys, size);
        return rc == hal::fdt::Lookup::kOk ? platform_map(t, dev, phys, size, sqe) : lookup_rc(rc);
    }
    if (sqe.op_flags == abi::kDevMapPciDmaKeep) return set_dma_keep(*t, sqe);
    if (sqe.op_flags == abi::kDevMapAgpGart) return agp_gart_op(t, sqe);
    if (sqe.op_flags == abi::kDevMapPciPm) {
        const uint32_t bdf = static_cast<uint32_t>(sqe.aux[0]);
        const uint32_t want = static_cast<uint32_t>(sqe.aux[1]);
        for (size_t i = 0; i < g_pci_devs.size(); ++i) {
            PciDevice& d = g_pci_devs[i];
            if (d.removed || d.bus != ((bdf >> 8) & 0xFFu) || d.slot != ((bdf >> 3) & 0x1Fu) || d.func != (bdf & 0x7u)) continue;
            if ((t->caps & abi::kCapSuper) == 0 && d.owner_pid != t->pid && d.dma_pid != t->pid) return abi::kErrPerm;
            if (want == abi::kPciPmQuery) return d.pm_cap >= 0x40u ? static_cast<int32_t>(d.pm_state) : abi::kErrNotImpl;
            if (want > 3u) return abi::kErrInval;
            return pci_set_power_state(d, static_cast<uint8_t>(want));
        }
        return abi::kErrNoEnt;
    }
    if (sqe.op_flags == abi::kDevMapPciCfgWrite) {
        // Owner-only masked write32 to the device-specific config region (no header/BAR access).
        abi::PciCfgWrite w{};
        const uint16_t reg = static_cast<uint16_t>(sqe.aux[1] & 0xFFCu);
        if (sqe.len < sizeof(w) || reg < abi::kPciCfgDevSpecific || !g_hal->pci_read32 || !g_hal->pci_write32 ||
            !copy_from_user(&w, static_cast<hal::VirtAddr>(sqe.addr), sizeof(w))) {
            return abi::kErrInval;
        }
        const uint32_t bdf = static_cast<uint32_t>(sqe.aux[0]);
        for (size_t i = 0; i < g_pci_devs.size(); ++i) {
            const PciDevice& d = g_pci_devs[i];
            if (d.removed || d.bus != ((bdf >> 8) & 0xFFu) || d.slot != ((bdf >> 3) & 0x1Fu) || d.func != (bdf & 0x7u)) continue;
            if ((t->caps & abi::kCapSuper) == 0 && d.owner_pid != t->pid && d.dma_pid != t->pid) return abi::kErrPerm;
            if ((t->caps & abi::kCapSuper) == 0 && pci_io_side_reg(d, reg)) return abi::kErrPerm;
            const uint32_t cur = g_hal->pci_read32(d.bus, d.slot, d.func, reg);
            g_hal->pci_write32(d.bus, d.slot, d.func, reg, (cur & ~w.mask) | (w.value & w.mask));
            return abi::kErrOk;
        }
        return abi::kErrNoEnt;
    }
    if (sqe.op_flags == abi::kDevMapSmbusPm) {
        // One PCI segment, as in the other ops: multi-segment PCI adds a segment check here
        const uint32_t bdf = static_cast<uint32_t>(sqe.aux[0]);
        if (sqe.aux[1] > abi::kSmbusPmQuery) return abi::kErrInval;
        for (const PciDevice& d : g_pci_devs)
            if (!d.removed && d.bus == ((bdf >> 8) & 0xFFu) && d.slot == ((bdf >> 3) & 0x1Fu) && d.func == (bdf & 0x7u))
                return pci_smbus_pm(d, *t, static_cast<uint32_t>(sqe.aux[1]), static_cast<uint8_t>(sqe.aux[2]), static_cast<uint8_t>(sqe.aux[2] >> 8));
        return abi::kErrNoEnt;
    }
    if (sqe.op_flags == abi::kDevMapCpuReg || sqe.op_flags == abi::kDevMapSideband) {
        // Read-only hardware monitoring registers; the arch HAL enforces the register allow-list.
        if ((t->caps & (abi::kCapSuper | abi::kCapHwmon)) == 0) return abi::kErrPerm;
        int32_t rc = abi::kErrNotImpl;
        if (sqe.op_flags == abi::kDevMapCpuReg) {
            if (sqe.len < sizeof(uint64_t)) return abi::kErrInval;
            uint64_t v = 0;
            rc = cpu_reg_on(static_cast<hal::CpuId>(sqe.aux[0]), static_cast<uint32_t>(sqe.aux[1]), &v);
            if (rc == abi::kErrOk && !copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &v, sizeof(v))) {
                rc = abi::kErrPerm;
            }
        } else if (g_hal->sideband_read) {
            if (sqe.len < sizeof(uint32_t)) return abi::kErrInval;
            uint32_t v = 0;
            rc = hw_reg_status(g_hal->sideband_read(static_cast<uint32_t>(sqe.aux[2]), static_cast<uint32_t>(sqe.aux[0]),
                                                    static_cast<uint32_t>(sqe.aux[1]), &v));
            if (rc == abi::kErrOk && !copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &v, sizeof(v))) {
                rc = abi::kErrPerm;
            }
        }
        return rc;
    }
    if (sqe.op_flags == 3 || sqe.op_flags == 4 || sqe.op_flags == abi::kDevMapEhciHandoff || sqe.op_flags == abi::kDevMapPciDmaOn) {
        // op_flags == 3: scoped per-device PCI handle (BAR mapping + metadata).
        // op_flags == 4: scoped PCI config space read32 (aux[0]=bdf, aux[1]=offset).
        // kDevMapEhciHandoff: scoped EHCI USBLEGSUP BIOS-to-OS handoff (aux[0]=bdf, aux[1]=eecp).
        // kDevMapPciDmaOn: bus mastering on, the driver has reset the device (aux[0]=bdf).
        const uint32_t bdf = static_cast<uint32_t>(sqe.aux[0]);
        const uint8_t bus  = static_cast<uint8_t>((bdf >> 8) & 0xFFu);
        const uint8_t slot = static_cast<uint8_t>((bdf >> 3) & 0x1Fu);
        const uint8_t func = static_cast<uint8_t>(bdf & 0x7u);
        for (size_t i = 0; i < g_pci_devs.size(); ++i) {
            const PciDevice& d = g_pci_devs[i];
            if (!d.removed && d.bus == bus && d.slot == slot && d.func == func) {
                const bool hwmon_bridge = (sqe.op_flags == 4 && d.cls == abi::kPciClassBridge && d.sub == 0x00u &&
                                           (t->caps & abi::kCapHwmon) != 0);
                if (!pci_allowed(d, *t) && !hwmon_bridge) return abi::kErrPerm;
                if (sqe.op_flags == 3 && is_console_panel_dev(d)) panel.takeover();
                if (sqe.op_flags == abi::kDevMapPciDmaOn) return pci_start_dma(g_pci_devs[i]);
                if (sqe.op_flags == 4) {
                    if (sqe.len < sizeof(uint32_t) || !g_hal->pci_read32) return abi::kErrInval;
                    const uint16_t reg = static_cast<uint16_t>(sqe.aux[1] & 0xFFCu);
                    const uint32_t val = g_hal->pci_read32(d.bus, d.slot, d.func, reg);
                    if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &val, sizeof(val))) {
                        return abi::kErrPerm;
                    }
                    return abi::kErrOk;
                }
                if (sqe.op_flags == abi::kDevMapEhciHandoff) {
                    if (d.cls != abi::kPciClassSerial || d.sub != 0x03u || d.prog_if != 0x20u) {
                        return abi::kErrInval;
                    }
                    if (!g_hal->pci_read32 || !g_hal->pci_write32) return abi::kErrOk;
                    uint8_t eecp = static_cast<uint8_t>(sqe.aux[1] & 0xFCu);
                    for (uint32_t step = 0; step < 16u && eecp >= 0x40u && eecp <= 0xF8u; ++step) {
                        const uint32_t legsup = g_hal->pci_read32(d.bus, d.slot, d.func, eecp);
                        if (legsup == 0xFFFFFFFFu) break;
                        const uint8_t cap_id = static_cast<uint8_t>(legsup & 0xFFu);
                        if (cap_id == 0x01u) {
                            if ((legsup & (1u << 16)) != 0u) {
                                g_hal->pci_write32(d.bus, d.slot, d.func, eecp, legsup | (1u << 24));
                                const uint64_t wait_ticks = (g_boot && g_boot->timer_freq_hz != 0)
                                    ? (g_boot->timer_freq_hz >> 1) : 0u;
                                const uint64_t t0 = (g_hal->timer_now && wait_ticks != 0)
                                    ? g_hal->timer_now() : 0u;
                                for (uint32_t spin = 0; spin < 500000u; ++spin) {
                                    if ((g_hal->pci_read32(d.bus, d.slot, d.func, eecp) & (1u << 16)) == 0u) {
                                        break;
                                    }
                                    if (wait_ticks != 0 && (g_hal->timer_now() - t0) >= wait_ticks) {
                                        break;
                                    }
                                }
                                const uint32_t post = g_hal->pci_read32(d.bus, d.slot, d.func, eecp);
                                if ((post & (1u << 16)) != 0u) {
                                    g_hal->pci_write32(d.bus, d.slot, d.func, eecp,
                                                       (post & ~(1u << 16)) | (1u << 24));
                                }
                            }
                            // Disable all EHCI legacy SMI enables and clear pending W1C SMI status bits.
                            g_hal->pci_write32(d.bus, d.slot, d.func,
                                               static_cast<uint8_t>(eecp + 4u), 0xE0000000u);
                            break;
                        }
                        const uint8_t next = static_cast<uint8_t>((legsup >> 8) & 0xFCu);
                        if (next == 0u || next == eecp) break;
                        eecp = next;
                    }
                    return abi::kErrOk;
                }
                if (sqe.len < sizeof(abi::PciDevInfo)) {
                    return abi::kErrInval;
                }
                if (!pci_responds(d)) return abi::kErrNoEnt;
                abi::PciDevInfo info{};
                info.vendor     = d.vendor;
                info.device     = d.device;
                info.bus        = d.bus;
                info.slot       = d.slot;
                info.func       = d.func;
                info.irq        = d.irq;
                info.cls        = d.cls;
                info.sub        = d.sub;
                info.prog_if    = d.prog_if;
                info.present    = 1;
                info.rev        = d.rev;
                info.owner_pid  = d.owner_pid;
                info.virtio     = d.virtio;
                const bool is_pata = (d.cls == abi::kPciClassStorage && d.sub == 0x01u);
                const bool is_uhci = (d.cls == abi::kPciClassSerial && d.sub == 0x03u && d.prog_if == 0x00u);
                if (g_hal->pci_read32 && g_hal->pci_write32) {
                    // Walk PCI capabilities: wake from D1/D2/D3hot to D0 (0x01) and
                    // clear PCIe Enable No Snoop (0x10, DEVCTL bit 11) so DMA is cache-coherent.
                    const uint32_t sts = g_hal->pci_read32(d.bus, d.slot, d.func, abi::kPciRegCommand) >> 16;
                    if ((sts & 0x10u) != 0u) {
                        uint8_t cp = static_cast<uint8_t>(g_hal->pci_read32(d.bus, d.slot, d.func, abi::kPciRegCapPtr) & 0xFCu);
                        for (uint32_t step = 0; step < 32u && cp >= 0x40u; ++step) {
                            const uint32_t cap = g_hal->pci_read32(d.bus, d.slot, d.func, cp);
                            if (cap == 0xFFFFFFFFu) break;
                            const uint8_t cid = static_cast<uint8_t>(cap & 0xFFu);
                            if (cid == 0x01u) {
                                (void)pci_set_power_state(g_pci_devs[i], 0u);
                            } else if (cid == 0x10u) {
                                const uint32_t devctl = g_hal->pci_read32(d.bus, d.slot, d.func, static_cast<uint8_t>(cp + 8u));
                                if ((devctl & (1u << 11)) != 0u) {
                                    g_hal->pci_write32(d.bus, d.slot, d.func, static_cast<uint8_t>(cp + 8u),
                                                       (devctl & 0xFFFFu) & ~(1u << 11));
                                }
                            }
                            const uint8_t next = static_cast<uint8_t>((cap >> 8) & 0xFCu);
                            if (next == 0u || next == cp) break;
                            cp = next;
                        }
                    }
                    // Restore any BAR cleared by a D3hot->D0 soft reset or firmware power transition.
                    for (uint32_t bn = 0; bn < abi::kPciNumBars; ++bn) {
                        if (d.bars[bn].size == 0 || d.bars[bn].addr == 0) continue;
                        const bool is_io = (d.bars[bn].flags & abi::kPciBarIo) != 0u;
                        const bool is_64 = !is_io && (d.bars[bn].flags & abi::kPciBarMem64) != 0u && bn + 1u < abi::kPciNumBars;
                        const uint8_t reg = static_cast<uint8_t>(abi::kPciRegBar0 + bn * 4u);
                        const uint32_t cur_lo = g_hal->pci_read32(d.bus, d.slot, d.func, reg);
                        const uint64_t cur_addr = is_io ? (cur_lo & ~0x3u)
                                                        : (static_cast<uint64_t>(cur_lo & ~0xFu) |
                                                           (is_64 ? (static_cast<uint64_t>(g_hal->pci_read32(d.bus, d.slot, d.func, static_cast<uint8_t>(reg + 4u))) << 32) : 0ULL));
                        if (cur_addr == 0u) {
                            g_hal->pci_write32(d.bus, d.slot, d.func, reg, static_cast<uint32_t>(d.bars[bn].addr));
                            if (is_64) {
                                g_hal->pci_write32(d.bus, d.slot, d.func, static_cast<uint8_t>(reg + 4u),
                                                   static_cast<uint32_t>(d.bars[bn].addr >> 32));
                            }
                            kwrite("[kern] pci %02x:%02x.%u restored bar%u=0x%llx\n", d.bus, d.slot, d.func, bn,
                                   static_cast<unsigned long long>(d.bars[bn].addr));
                        }
                        if (is_64) ++bn;
                    }
                    const uint32_t cs = g_hal->pci_read32(d.bus, d.slot, d.func, abi::kPciRegCommand);
                    const uint32_t next = pci_command_for_driver(d, cs & 0xFFFFu) | (is_pata ? abi::kPciCmdIoSpace : 0u);
                    const uint32_t next_cs = d.msi_enabled ? next | (1u << 10) : next & ~(1u << 10);
                    if (next_cs != (cs & 0xFFFFu)) {
                        g_hal->pci_write32(d.bus, d.slot, d.func, abi::kPciRegCommand, next_cs);
                    }
                    g_pci_devs[i].cmd = static_cast<uint16_t>(next_cs);
                    if (d.dma_pid == 0) {
                        g_pci_devs[i].dma_pid = t->pid;
                        iommu_attach_task_pci(t, g_pci_devs[i]);
                    }
                    if (is_uhci) {
                        // Disable UHCI legacy keyboard/mouse SMI emulation and enable PCI PIRQ (16-bit PCI reg 0xC0 = LEGSUP),
                        // preserving the upper 16 bits at 0xC2. Only write back R/WC status bits (0x8F00) that are currently set
                        // so chipsets like Intel SCH US15W (where bits 9:8 are writable control bits, not R/WC) are not corrupted.
                        const uint32_t leg = g_hal->pci_read32(d.bus, d.slot, d.func, 0xC0u);
                        g_hal->pci_write32(d.bus, d.slot, d.func, 0xC0u, (leg & 0xFFFF0000u) | (leg & 0x8F00u) | 0x2000u);
                    }
                }
                // MSI-X tables live in the BAR. The bridge path must forward
                // memory and the function must be awake before we program it.
                if (d.usb_hotplug && !d.msi_enabled && !d.owner_pid && d.dma_pid == t->pid) {
                    pci_enable_bridges(d);
                    info.irq = g_hal->msi_free && pci_configure_msi(g_pci_devs[i]) ? d.irq : 0;
                }
                info.msix_enabled = d.msi_enabled && info.irq < g_irq_lines.size() && g_irq_lines[info.irq].msi == kMsiX;
                // SMBus hosts (PIIX4 PM function, AMD FCH) and CardBus bridges decode I/O ports outside standard BARs.
                const bool owned_smbus = d.owner_pid != 0 && d.owner_pid == t->pid &&
                    ((d.cls == abi::kPciClassSerial && d.sub == 0x05u) || (d.cls == abi::kPciClassBridge && d.sub == 0x80u));
                const bool owned_cardbus = d.owner_pid != 0 && d.owner_pid == t->pid &&
                    d.cls == abi::kPciClassBridge && d.sub == abi::kPciSubCardBus;
                // Others get the ports of the devices bound to them, nothing more.
                if (full_port_io(t) && ((pci_decode_bits(d) & abi::kPciCmdIoSpace) != 0u || is_pata || d.cls == abi::kPciClassDisplay ||
                                        owned_smbus || owned_cardbus)) {
                    g_hal->task_grant_io(&t->ctx);
                } else if (d.owner_pid != 0 && d.owner_pid == t->pid) {
                    pci_io_bars(g_pci_devs[i], t->pid, true);
                }
                // Register BARs first so large prefetchable apertures cannot starve them of device VA.
                const uint32_t wc_req = static_cast<uint32_t>(sqe.aux[1]);
                for (uint32_t pass = 0; pass < 2; ++pass) {
                    for (uint32_t n = 0; n < abi::kPciNumBars; ++n) {
                        const bool pref = (d.bars[n].flags & abi::kPciBarPrefetch) != 0u;
                        if (pref != (pass == 1)) continue;
                        pci_map_bar(t, d, n, (wc_req & (1u << n)) != 0u, info.bar[n]);
                    }
                }
                info.fb_boot_off = ~0ull;
                for (uint32_t n = 0; n < abi::kPciNumBars && g_boot->fb_phys != 0; ++n) {
                    const kern::pci::Bar& b = d.bars[n];
                    if ((b.flags & abi::kPciBarIo) || b.size == 0 || g_boot->fb_phys < b.addr || g_boot->fb_phys - b.addr >= b.size) continue;
                    info.fb_boot_bar    = static_cast<uint8_t>(n);
                    info.fb_boot_off    = g_boot->fb_phys - b.addr;
                    info.fb_boot_width  = g_boot->fb_width;
                    info.fb_boot_height = g_boot->fb_height;
                    info.fb_boot_pitch  = g_boot->fb_pitch;
                    info.fb_boot_bpp    = g_boot->fb_bpp ? g_boot->fb_bpp : 32u;
                    break;
                }
                if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, sizeof(info))) {
                    return abi::kErrPerm;
                }
                return abi::kErrOk;
            }
        }
        return abi::kErrNoEnt;
    }
    if (sqe.op_flags == 1 || sqe.op_flags == 2) {
        const bool is_net = (sqe.op_flags == 2);
        const uint32_t req_cap = is_net ? kCapNet : kCapBlk;
        if ((t->caps & req_cap) == 0) {
            return abi::kErrPerm;
        }
        if (sqe.len < sizeof(abi::BlkDevInfo)) {
            return abi::kErrInval;
        }
        const hal::PhysAddr dev_phys = is_net ? g_boot->net_mmio_phys : g_boot->blk_mmio_phys;
        const uint32_t dev_io = is_net ? g_boot->net_io_port : g_boot->blk_io_port;
        const uint32_t dev_irq = is_net ? g_boot->net_irq : g_boot->blk_irq;
        abi::BlkDevInfo info{0, 0, 0, dev_irq, 0};
        if (dev_phys != 0) {
            const hal::PhysAddr page_pa = dev_phys & ~static_cast<hal::PhysAddr>(g_boot->page_size - 1u);
            const uint64_t sub_off = dev_phys - page_pa;
            hal::VirtAddr mmio_va = 0;
            const int32_t rc = dev_map_alloc(t, page_pa, g_boot->page_size, hal::kMapDevice, &mmio_va);
            if (rc != abi::kErrOk) {
                return rc;
            }
            info.present = 1;
            info.mmio_va = static_cast<uint64_t>(mmio_va) + sub_off;
        } else if (dev_io != 0) {
            g_hal->task_grant_io(&t->ctx);
            info.present = 1;
            info.io_port = dev_io;
        }
        const uint64_t io_bar = dev_io ? dev_io : (g_boot->pci_io_phys && dev_phys > g_boot->pci_io_phys) ? dev_phys - g_boot->pci_io_phys : 0;
        for (size_t i = 0; io_bar && i < g_pci_devs.size(); ++i) {
            PciDevice& d = g_pci_devs[i];
            if (d.removed || !(d.bars[0].flags & abi::kPciBarIo) || d.bars[0].addr != io_bar) continue;
            info.pci_bdf = abi::pci_encode_bdf(d.bus, d.slot, d.func) + 1u;
            if (d.dma_pid == 0) {
                d.dma_pid = t->pid;
                iommu_attach_task_pci(t, d);
            }
        }
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, sizeof(info))) {
            return abi::kErrPerm;
        }
        return abi::kErrOk;
    }

    if (sqe.op_flags == abi::kDevMapPciIntx) {
        // Drivers of devices whose MSI is unreliable fall back to the routed INTx line.
        if (!g_hal->pci_read32 || !g_hal->pci_write32) return abi::kErrNotImpl;
        const uint32_t bdf = static_cast<uint32_t>(sqe.aux[0]);
        for (size_t i = 0; i < g_pci_devs.size(); ++i) {
            PciDevice& d = g_pci_devs[i];
            if (d.removed || d.bus != ((bdf >> 8) & 0xFFu) || d.slot != ((bdf >> 3) & 0x1Fu) || d.func != (bdf & 0x7u)) continue;
            if (!pci_allowed(d, *t)) return abi::kErrPerm;
            if (d.intx_irq == 0) return abi::kErrNoEnt;
            if (d.msi_enabled) {
                if (d.msi_cap >= 0x40u && d.msi_cap <= 0xF0u) {
                    const uint32_t w0 = g_hal->pci_read32(d.bus, d.slot, d.func, d.msi_cap);
                    g_hal->pci_write32(d.bus, d.slot, d.func, d.msi_cap, w0 & ~(1u << 16));
                }
                if (d.msix_cap >= 0x40u && d.msix_cap <= 0xF0u) {
                    const uint32_t w0 = g_hal->pci_read32(d.bus, d.slot, d.func, d.msix_cap);
                    g_hal->pci_write32(d.bus, d.slot, d.func, d.msix_cap, w0 & ~(1u << 31));
                }
                if (d.irq < g_irq_lines.size()) g_irq_lines[d.irq].msi = kMsiNone, g_irq_lines[d.irq].msi_masked = false;
                g_hal->msi_free(d.irq);
                d.msi_enabled = 0;
            }
            const uint32_t cmd = g_hal->pci_read32(d.bus, d.slot, d.func, abi::kPciRegCommand);
            const uint32_t new_cmd = (cmd & 0xFFFFu) & ~(1u << 10); // INTx Disable off
            g_hal->pci_write32(d.bus, d.slot, d.func, abi::kPciRegCommand, new_cmd);
            d.cmd = static_cast<uint16_t>(new_cmd);
            d.irq = d.intx_irq;
            return static_cast<int32_t>(d.irq);
        }
        return abi::kErrNoEnt;
    }

    if (sqe.op_flags == abi::kDevMapPciRoutes) {
        return (t->caps & abi::kCapSuper) != 0 ? set_pci_routes(sqe) : abi::kErrPerm;
    }

    if (sqe.op_flags == abi::kDevMapCpuRegWrite) {
        uint64_t v = 0;
        if ((t->caps & abi::kCapSuper) == 0) return abi::kErrPerm;
        if (sqe.len != sizeof(v) || !copy_from_user(&v, static_cast<hal::VirtAddr>(sqe.addr), sizeof(v))) return abi::kErrInval;
        return cpu_reg_on(static_cast<hal::CpuId>(sqe.aux[0]), static_cast<uint32_t>(sqe.aux[1]), &v, true);
    }
    if (sqe.op_flags == abi::kDevMapPhys) {
        const uint64_t page = g_boot->page_size;
        if (sqe.len != sizeof(uint64_t) || sqe.aux[1] == 0 ||
            sqe.aux[0] > UINT64_MAX - sqe.aux[1]) {
            return abi::kErrInval;
        }
        const uint64_t raw_end = sqe.aux[0] + sqe.aux[1];
        if (raw_end > UINT64_MAX - (page - 1u)) return abi::kErrInval;
        const uint64_t pa = sqe.aux[0] & ~(page - 1u);
        const uint64_t end = (raw_end + page - 1u) & ~(page - 1u);
#if defined(__i386__) || defined(__x86_64__)
        const bool video_bios = (t->caps & kCapConsole) != 0 && sqe.aux[0] >= 0xC0000u && sqe.aux[0] < 0xE0000u &&
                                sqe.aux[1] <= 0xE0000u - sqe.aux[0]; // panel data for gpu-srv
#else
        const bool video_bios = false;
#endif
#if defined(__riscv)
        const bool soc_net_mmio = (t->caps & kCapNet) != 0 && pa >= 0x10000000ULL && end <= 0x20000000ULL;
#else
        const bool soc_net_mmio = false;
#endif
        if ((t->caps & abi::kCapSuper) == 0 && !video_bios && !soc_net_mmio) return abi::kErrPerm;
        if (end <= pa || end - 1u > ~static_cast<hal::PhysAddr>(0)) return abi::kErrInval;
        auto overlaps = [&](uint64_t base, uint64_t sz) -> bool {
            if (sz == 0) return false;
            const uint64_t rend = (base <= UINT64_MAX - sz) ? (base + sz) : UINT64_MAX;
            return pa < rend && base < end;
        };
        for (uint32_t i = 0; i < g_boot->mem_region_count; ++i) {
            const hal::MemRegion& r = g_boot->mem_regions[i];
            if ((r.kind == hal::kMemUsable || r.kind == hal::kMemReserved) && overlaps(r.base, r.size)) {
                return abi::kErrPerm;
            }
        }
        for (uint32_t i = 0; i < g_boot->held_ram_count; ++i) {
            const hal::MemRegion& r = g_boot->held_ram[i];
            if (overlaps(r.base, r.size)) return abi::kErrPerm;
        }
        if (g_boot->vdso_pa != 0 && overlaps(g_boot->vdso_pa, page)) return abi::kErrPerm;
        if (agp_aperture_closed(t->pid, pa, end - pa)) return abi::kErrPerm;
        hal::VirtAddr va = 0;
        const int32_t rc = dev_map_alloc(t, static_cast<hal::PhysAddr>(pa), end - pa, hal::kMapDevice, &va);
        if (rc != abi::kErrOk) return rc;
        const uint64_t out = static_cast<uint64_t>(va) + (sqe.aux[0] - pa);
        return copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &out, sizeof(out)) ? abi::kErrOk : abi::kErrPerm;
    }
    if (sqe.op_flags == 5) {
        if ((t->caps & (kCapConsole | kCapBlk | kCapNet | abi::kCapSuper)) == 0) {
            return abi::kErrPerm;
        }
        g_hal->task_grant_io(&t->ctx);
        return abi::kErrOk;
    }
    if (sqe.op_flags == 6) {
        // Boot/firmware-initialized framebuffer passthrough (e.g., UEFI GOP, VF2 HDMI).
        if ((t->caps & kCapConsole) == 0) {
            return abi::kErrPerm;
        }
        if (!sqe.len) { // a driver runs the display now
            if (g_hal->console_release_screen) {
                kern::SpinLockGuard guard(g_klog_lock);
                g_hal->console_release_screen();
            }
            return abi::kErrOk;
        }
        // Return only complete fields understood by the requesting driver.
        constexpr size_t prefix = offsetof(abi::FbBootInfo, fb_dma);
        constexpr size_t with_dma = offsetof(abi::FbBootInfo, scanout_dma);
        if (sqe.len < prefix) return abi::kErrInval;
        abi::FbBootInfo info{};
        if (g_boot->fb_phys != 0 && g_boot->fb_width > 0 && g_boot->fb_height > 0 &&
            g_boot->fb_pitch >= g_boot->fb_width * 4u) {
            const uint64_t page_sz = g_boot->page_size;
            const hal::PhysAddr fb_pa = g_boot->fb_phys & ~(page_sz - 1u);
            const hal::PhysAddr fb_map_pa = (g_boot->fb_uncached_phys ? g_boot->fb_uncached_phys : g_boot->fb_phys) &
                                            ~(page_sz - 1u);
            const uint64_t sub = g_boot->fb_phys - fb_pa;
            uint64_t bytes = (sub + static_cast<uint64_t>(g_boot->fb_pitch) * g_boot->fb_height + page_sz - 1u) & ~(page_sz - 1u);
            hal::VirtAddr fb_va = 0;
            int32_t fb_rc = dev_map_alloc(t, fb_map_pa, bytes, hal::kMapDevice | hal::kMapWriteCombine, &fb_va);
            while (fb_rc != abi::kErrOk && bytes > page_sz) {
                bytes = (bytes >> 1) & ~(page_sz - 1u);
                fb_rc = dev_map_alloc(t, fb_map_pa, bytes, hal::kMapDevice | hal::kMapWriteCombine, &fb_va);
            }
            if (fb_rc != abi::kErrOk || bytes <= sub) {
                return abi::kErrNoMem;
            }
            const uint64_t avail = bytes - sub;
            const uint32_t mapped = avail > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<uint32_t>(avail);
            uint32_t eff_h = g_boot->fb_height;
            if (static_cast<uint64_t>(g_boot->fb_pitch) * eff_h > mapped) {
                eff_h = mapped / g_boot->fb_pitch;
            }
            info.fb_va = static_cast<uint64_t>(fb_va) + sub;
            info.width = g_boot->fb_width;
            info.height = eff_h;
            info.pitch = g_boot->fb_pitch;
            info.bpp = g_boot->fb_bpp ? g_boot->fb_bpp : 32u;
            info.mapped_bytes = mapped;
            info.present = 1;
            if (eff_h == g_boot->fb_height) info.fb_dma = g_boot->fb_dma;
            // The scanout allocator uses offsets from fb_va. The spare
            // frames are physically separate and optional. If the next
            // range is occupied, leave the boot framebuffer alone.
            const uint64_t span = g_boot->fb_spare_bytes;
            if (info.fb_dma && !sub && g_boot->fb_spares && sqe.len >= sizeof(info) && mapped == bytes &&
                span >= bytes && !(span & (page_sz - 1u))) {
                hal::VirtAddr spare_va = 0;
                if (dev_map_alloc(t, g_boot->fb_spares, span * 2, hal::kMapDevice | hal::kMapWriteCombine,
                                  &spare_va, fb_va + bytes) == abi::kErrOk) {
                    info.scanout_dma = g_boot->fb_spares;
                    info.scanout_span = span;
                    info.scanout_count = 2;
                }
            }
        }
        const size_t len = sqe.len >= sizeof(info) ? sizeof(info) : sqe.len >= with_dma ? with_dma : prefix;
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, len)) {
            return abi::kErrPerm;
        }
        if (info.present && g_hal->console_release_screen) {
            kern::SpinLockGuard guard(g_klog_lock);
            g_hal->console_release_screen();
        }
        return abi::kErrOk;
    }

    if ((t->caps & kCapConsole) == 0) {
        return abi::kErrPerm;
    }
    if (sqe.len < sizeof(abi::ConsoleDevInfo)) {
        return abi::kErrInval;
    }

    abi::ConsoleDevInfo info{
        .kind = g_boot->console_kind,
        .io_port = g_boot->console_io_port,
        .mmio_va = 0,
        .irq = g_boot->console_irq,
        .flags = g_boot->console_flags,
    };

    if (g_boot->console_phys != 0) {
        hal::VirtAddr mmio_va = 0;
        const hal::PhysAddr console_pa = g_boot->console_phys & ~static_cast<hal::PhysAddr>(g_boot->page_size - 1u);
        const int32_t rc = dev_map_alloc(t, console_pa, g_boot->page_size, hal::kMapDevice, &mmio_va);
        if (rc != abi::kErrOk) {
            return rc;
        }
        info.mmio_va = static_cast<uint64_t>(mmio_va) +
                       (static_cast<uint64_t>(g_boot->console_phys) & (static_cast<uint64_t>(g_boot->page_size) - 1ULL));
    }
    if (g_boot->console_io_port != 0) {
        g_hal->task_grant_io(&t->ctx);
    }

    if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, sizeof(info))) {
        return abi::kErrPerm;
    }
    return abi::kErrOk;
}

// Check whether any page in [start_va, start_va + num_pages * page_sz) is already in use in t's address space.
bool task_va_range_busy(const Task* t, hal::VirtAddr start_va, size_t num_pages) {
    if (!t || num_pages == 0) return false;
    const uint32_t page_sz = g_boot->page_size;
    // Shift rather than multiply: a checked multiply needs __multi3 on sparc64.
    const uint32_t shift = static_cast<uint32_t>(__builtin_ctz(page_sz));
    const hal::VirtAddr pages = static_cast<hal::VirtAddr>(num_pages);
    if ((pages >> (sizeof(hal::VirtAddr) * 8u - shift)) != 0) return true;
    const hal::VirtAddr bytes = pages << shift;
    if (start_va + bytes < start_va) return true;
    hal::VirtAddr next = 0;
    return va_range_conflict(process_of(t), start_va, bytes, &next);
}

// Contiguous pages that end at or below `limit` (0 = anywhere), for devices with short DMA addresses.
hal::PhysAddr dma_alloc_pages(size_t num_pages, uint64_t limit, kern::PageUse use) {
    if (g_boot->dma_limit) {
        if (!limit || limit > g_boot->dma_limit) limit = g_boot->dma_limit;
        return g_pmm.alloc_contiguous_below(num_pages, static_cast<hal::PhysAddr>(limit), 0, use);
    }
    const hal::PhysAddr pa = g_pmm.alloc_contiguous(num_pages, use);
    if (pa == 0 || limit == 0 || static_cast<uint64_t>(pa) + num_pages * g_boot->page_size <= limit) return pa;
    g_pmm.free_contiguous(pa, num_pages);
    return g_pmm.alloc_contiguous_below(num_pages, static_cast<hal::PhysAddr>(limit), 0, use);
}

// A naturally aligned run of `group` pages (a power of two) that ends at or below `limit` (0 = anywhere).
static hal::PhysAddr dma_alloc_group(size_t group, uint64_t limit, kern::PageUse use) {
    if (g_boot->dma_limit && (!limit || limit > g_boot->dma_limit)) limit = g_boot->dma_limit;
    const size_t bytes = group * g_boot->page_size;
    if (limit) return g_pmm.alloc_contiguous_below(group, static_cast<hal::PhysAddr>(limit), bytes, use);
    return g_pmm.alloc_aligned(group, use);
}

// A page that ends at or below `limit` (0 = anywhere). `from` is 0 for the first page of an object.
hal::PhysAddr dma_alloc_page(uint64_t limit, size_t& from, kern::PageUse use) {
    if (!limit) return g_pmm.alloc_page(use);
    if (g_boot->dma_limit) {
        if (limit > g_boot->dma_limit) limit = g_boot->dma_limit;
        return g_pmm.alloc_page_below(static_cast<hal::PhysAddr>(limit), from, use);
    }
    if (from == 0) {
        const hal::PhysAddr pa = g_pmm.alloc_page(use);
        if (pa == 0 || limit == 0 || static_cast<uint64_t>(pa) + g_boot->page_size <= limit) return pa;
        g_pmm.free_page(pa);
    }
    return g_pmm.alloc_page_below(static_cast<hal::PhysAddr>(limit), from, use);
}

// Physical addresses of shared memory for direct DMA: of one byte (kDmaShm) or of each page in a range (kDmaShmPages).
int32_t dma_pin_shm(Task* t, const abi::Sqe& sqe) {
    const uint32_t page_sz = g_boot->page_size, page_shift = static_cast<uint32_t>(__builtin_ctz(page_sz));
    const uint32_t shm_id = sqe.handle, page_off = static_cast<uint32_t>(sqe.offset & (page_sz - 1u));
    const bool range = sqe.op_flags == abi::kDmaShmPages;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        const ShmObject* o = shm_obj_locked(shm_id);
        if (!o || o->lazy || o->cow) return abi::kErrInval;
        if (o->sealed) return abi::kErrPerm;
        if (!shm_can_access_locked(process_idx(), shm_id)) return abi::kErrPerm;
        const uint64_t size = static_cast<uint64_t>(o->npages) << page_shift;
        if (sqe.len == 0 || sqe.offset >= size || sqe.len > size - sqe.offset) return abi::kErrInval;
        if (range ? ((page_off | sqe.len) & (page_sz - 1u)) != 0 : sqe.len > page_sz - page_off) return abi::kErrInval;
        if (g_boot->dma_limit) {
            const size_t first = static_cast<size_t>(sqe.offset >> page_shift);
            const size_t count = range ? sqe.len >> page_shift : 1u;
            for (size_t i = 0; i < count; ++i) {
                if (o->page(first + i) >= g_boot->dma_limit) return abi::kErrInval;
            }
        }
    }
    // The pin reference keeps the pages alive for the device until kShmUnmap or exit, also when not all addresses get out.
    kern::ShmRef* r = process_of(t).vm.shm_add(shm_id);
    if (!r) return abi::kErrNoMem;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        ShmObject* o = shm_obj_locked(shm_id);
        if (!o || o->lazy || o->cow || o->sealed) {
            process_of(t).vm.shm_drop_if_unused(shm_id);
            return abi::kErrInval;
        }
        if (!r->owned) {
            r->owned = 1;
            ++o->refs;
        }
        if (!r->dma) {
            r->dma = 1;
            ++o->dma_pins;
        }
    }
    const size_t first = static_cast<size_t>(sqe.offset >> page_shift), count = range ? sqe.len >> page_shift : 1u;
    uint64_t pa[32];
    for (size_t at = 0, n; at < count; at += n) {
        n = count - at < 32u ? count - at : 32u;
        {
            kern::SpinLockGuard sg(g_shm_lock);
            const ShmObject* o = shm_obj_locked(shm_id);
            if (!o || first + at + n > o->npages) return abi::kErrInval;
            for (size_t i = 0; i < n; ++i) pa[i] = static_cast<uint64_t>(o->page(first + at + i)) + page_off;
        }
        for (size_t i = 0; i < n; ++i) {
            if (process_of(t).iommu_dom >= 0) {
                iommu_map_task_dma(t, static_cast<hal::PhysAddr>(pa[i] & ~static_cast<uint64_t>(page_sz - 1u)), 1u);
            }
        }
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]) + at * sizeof(*pa), pa, n * sizeof(*pa))) return abi::kErrPerm;
    }
    return abi::kErrOk;
}

// Whether another process has this page, too, after a fork. With flat memory there is none: the second reference is a code block's.
bool shared_page(hal::PhysAddr pa) { return !g_hal->flat_memory && g_pmm.ref_count(pa) > 1; }

// Whether a process has less than 1 MiB, also with this many pages more
static bool is_small(const Task* t, size_t pages) {
    constexpr size_t kSmall = (1u << 20) / kern::Pmm::kPageSize, kMostLooks = 32u * kSmall;
    const Task& p = process_of(t);
    size_t n = p.owned.size(), looks = 0;
    if (pages > kSmall) return false;
    for (const Vma& v : p.vm.vmas) {
        if ((v.flags & kPageFlagLazy) == 0) n += static_cast<size_t>(v.end - v.start) / kern::Pmm::kPageSize;
        else for (hal::VirtAddr va = v.start; va < v.end; va += kern::Pmm::kPageSize) {
            if (n > kSmall - pages || ++looks > kMostLooks) return false;
            n += g_hal->aspace_query_page(p.aspace, va, nullptr, nullptr);
        }
    }
    kern::SpinLockGuard sg(g_shm_lock);
    for (size_t i = 0; i < g_shm.size(); ++i)
        if (g_shm[i].npages != 0 && g_shm[i].owner == t->pid) n += g_shm[i].resident();
    return n <= kSmall - pages;
}

// Whether a request of t may have this many pages. Pmm's margin is for first touches, and for processes below 1 MiB:
// with little memory a shell still has to start the program that ends the one using it.
bool may_take(const Task* t, size_t pages) {
    if (g_pmm.can_spare(pages)) return true;
    const size_t sw_free = swap_free_slots();
    if (sw_free != 0 && pages <= g_pmm.free_for_programs() + sw_free) return true;
    return is_small(t, pages);
}

int32_t handle_dma_alloc(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & (kCapConsole | kCapBlk | kCapNet | abi::kCapSuper)) == 0 && !task_owns_pci_dev(t->pid)) {
        return abi::kErrPerm;
    }
    const uint32_t page_sz = g_boot->page_size;
    const uint32_t dma_kind = sqe.op_flags & ~(abi::kDmaWc | abi::kDmaUncached);
    if (dma_kind == abi::kDmaShm || dma_kind == abi::kDmaShmPages) return dma_pin_shm(t, sqe);
    size_t num_pages = (sqe.len == 0) ? 1 : ((sqe.len + page_sz - 1) / page_sz);
    if (num_pages > abi::kDmaAllocMaxPages || (sqe.addr & (page_sz - 1u)) != 0) {
        return abi::kErrInval;
    }
    if (!may_take(t, num_pages)) return abi::kErrNoMem;
    hal::VirtAddr base_va = static_cast<hal::VirtAddr>(sqe.addr);
    const bool flat = g_hal->flat_memory;
    if (flat && (base_va != 0 || sqe.aux[1] == 0)) return abi::kErrInval;
    if (base_va == 0 && !flat) {
        const hal::VirtAddr lo = process_of(t).vm.mmap_base ? process_of(t).vm.mmap_base : default_mmap_base();
        if (sqe.aux[1] == 0) return abi::kErrInval;
        if (!find_free_va_range(t, lo, num_pages * page_sz, user_mmap_limit(), &base_va)) return abi::kErrNoMem;
        const uint64_t va_out = base_va;
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &va_out, sizeof(va_out))) return abi::kErrPerm;
    }
    const hal::VirtAddr uend = g_boot->user_vbase + g_boot->user_vsize;
    if (!flat && (base_va < g_boot->user_vbase || base_va >= uend ||
                  num_pages * static_cast<size_t>(page_sz) > static_cast<size_t>(uend - base_va))) {
        return abi::kErrInval;
    }
    if (!flat && task_va_range_busy(t, base_va, num_pages)) {
        return abi::kErrExists;
    }
    kern::PageArray& owned = process_of(t).owned;
    if (!owned.reserve(g_pmm, owned.size() + num_pages)) {
        return abi::kErrNoMem;
    }
    const hal::PhysAddr pa = (dma_kind == abi::kDmaIsa)
        ? g_pmm.alloc_contiguous_below(num_pages, 0x01000000u, 0x10000u, kern::PageUse::kUser)
        : dma_alloc_pages(num_pages, sqe.aux[2], kern::PageUse::kUser);
    if (pa == 0) {
        return abi::kErrNoMem;
    }
    if (flat) {
        base_va = static_cast<hal::VirtAddr>(pa);
        const uint64_t va_out = base_va;
        if (base_va < g_boot->user_vbase || !copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &va_out, sizeof(va_out))) {
            g_pmm.free_contiguous(pa, num_pages);
            return abi::kErrNoMem;
        }
    }
    const bool uncached = (sqe.op_flags & abi::kDmaUncached) != 0u, want_wc = uncached || (sqe.op_flags & abi::kDmaWc) != 0u;
    const uint32_t map_flags = hal::kMapRead | hal::kMapWrite |
        (uncached ? hal::kMapDevice : want_wc ? (hal::kMapDevice | hal::kMapWriteCombine) : 0u);
    {
        kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
        for (size_t i = 0; i < num_pages; ++i) {
            const hal::PhysAddr p = pa + static_cast<hal::PhysAddr>(i) * page_sz;
            const hal::VirtAddr v = base_va + static_cast<hal::VirtAddr>(i) * page_sz;
            g_hal->phys_zero(p, page_sz);
            if (!g_hal->aspace_map_page(t->aspace, v, p, map_flags)) {
                for (size_t j = 0; j < i; ++j) {
                    g_hal->aspace_map_page(t->aspace, base_va + static_cast<hal::VirtAddr>(j) * page_sz, 0, 0);
                }
                tlb_shootdown_broadcast(t->aspace);
                for (size_t j = 0; j < num_pages; ++j) {
                    g_pmm.free_page(pa + static_cast<hal::PhysAddr>(j) * page_sz);
                }
                return abi::kErrInval;
            }
        }
    }
    // Uncached/write-combining DMA pages were zeroed through the cached direct
    // map above.  Flush those lines before the user or a device uses the alias,
    // or a later eviction could overwrite device output with zeros; devices that
    // do not snoop (i810 GTT) would also read stale data.
    if (want_wc && g_hal->cache_clean) {
        g_hal->cache_clean(pa, num_pages * static_cast<size_t>(page_sz));
        cache_wb_other_cpus();
    }
    const size_t owned_before = owned.size();
    for (size_t i = 0; i < num_pages; ++i) {
        owned.push(g_pmm,
                      pa + static_cast<hal::PhysAddr>(i) * page_sz,
                      base_va + static_cast<hal::VirtAddr>(i) * page_sz,
                      static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite), 1);
    }
    if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &pa, sizeof(pa))) {
        Task& leader = process_of(t);
        {
            kern::SpinLockGuard mm_guard(leader.mm_lock);
            for (size_t i = 0; i < num_pages; ++i) {
                g_hal->aspace_map_page(t->aspace, base_va + static_cast<hal::VirtAddr>(i) * page_sz, 0, 0);
            }
        }
        tlb_shootdown_broadcast(t->aspace);
        while (owned.size() > owned_before) owned.pop();
        for (size_t i = 0; i < num_pages; ++i) {
            g_pmm.free_page(pa + static_cast<hal::PhysAddr>(i) * page_sz);
        }
        return abi::kErrPerm;
    }
    iommu_map_task_dma(t, pa, num_pages); // last: a page given back must not stay mapped for the device
    return abi::kErrOk;
}

void shm_free_if_unreferenced(size_t idx) {
    ShmObject dead{};
    {
        kern::SpinLockGuard sg(g_shm_lock);
        if (idx >= g_shm.size() || g_shm[idx].refs != 0 || g_shm[idx].npages == 0) return;
        dead = g_shm[idx];
        g_shm[idx] = ShmObject{};
        if (idx < g_shm_free_hint) g_shm_free_hint = idx;
    }
    for (size_t p = 0; p < dead.npages; ++p)
        if (dead.page(p) != 0) g_pmm.free_page(dead.page(p));
    dead.more.release();
    dead.allowed.release();
}

// Creates a zeroed SHM object of npages with one reference; returns its id, or 0 when out of memory.
// All pages end at or below `limit` (0 = anywhere), with `dma` they are contiguous. A `lazy` one has none yet.
uint32_t shm_alloc(size_t npages, uint32_t owner, const SlotList& allow, bool dma, uint64_t limit, bool lazy, size_t group) {
    if (npages == 0 || group == 0 || npages % group || (!lazy && npages > g_pmm.free_for_programs()) || npages > 0xFFFFFFFFu) return 0;
    if (group > 1 && !g_pmm.can_spare(npages)) return 0;
    ShmObject obj{};
    obj.lazy = lazy;
    obj.npages = static_cast<uint32_t>(npages);
    obj.refs = 1;
    obj.owner = owner;
    obj.allowed = allow;
    auto discard = [&]() {
        if (obj.pa0 != 0) g_pmm.free_page(obj.pa0);
        for (size_t p = 0; p < obj.more.size(); ++p) g_pmm.free_page(obj.more[p]);
        obj.more.release();
    };
    if (group == 1 && g_hal->flat_memory) dma = true; // its address is that of its frames
    if (npages > 1 && !obj.more.reserve(npages - 1u)) return 0;
    const hal::PhysAddr base = dma ? dma_alloc_pages(npages, limit, kern::PageUse::kShm) : 0;
    if (dma && base == 0) {
        obj.more.release();
        return 0;
    }
    for (size_t p = 1; lazy && p < npages; ++p) obj.more.push_back(0);
    size_t from = 0;
    hal::PhysAddr run = 0;
    for (size_t p = 0; !lazy && p < npages; ++p) {
        if (group > 1 && p % group == 0) {
            run = dma_alloc_group(group, limit, kern::PageUse::kShm);
            if (run) g_hal->phys_zero(run, group * g_boot->page_size);
        }
        const hal::PhysAddr pa = dma ? base + static_cast<hal::PhysAddr>(p) * g_boot->page_size
                               : group > 1 ? (run ? run + (p % group) * g_boot->page_size : 0)
                                           : dma_alloc_page(limit, from, kern::PageUse::kShm);
        if (pa == 0) {
            discard();
            return 0;
        }
        if (group == 1) g_hal->phys_zero(pa, g_boot->page_size);
        if (p == 0) obj.pa0 = pa; else obj.more.push_back(pa);
    }
    size_t slot = 0;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        slot = g_shm_free_hint;
        while (slot < g_shm.size() && g_shm[slot].npages != 0) ++slot;
        if (slot == g_shm.size() && !g_shm.push_back(obj)) {
            slot = ~static_cast<size_t>(0);
        } else {
            g_shm[slot] = obj;
            g_shm_free_hint = slot + 1u;
        }
    }
    if (slot == ~static_cast<size_t>(0) || slot >= 0xFFFFFFFFu) {
        discard();
        return 0;
    }
    return static_cast<uint32_t>(slot + 1u);
}

// Allocates an absent page of a lazy object, where memory allows with its whole block at once (kern lock held).
hal::PhysAddr shm_fill(uint32_t shm_id, size_t page) {
    const size_t block = page & ~(kShmBlock - 1u);
    bool whole;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        const ShmObject* o = shm_obj_locked(shm_id);
        whole = block + kShmBlock <= o->npages;
        for (size_t i = 0; whole && i < kShmBlock; ++i) whole = o->page(block + i) == 0;
    }
    hal::PhysAddr pa = whole && g_pmm.can_spare(kShmBlock) ? g_pmm.alloc_aligned(kShmBlock, kern::PageUse::kShm) : 0;
    const size_t first = pa ? block : page, count = pa ? kShmBlock : 1u;
    if (pa == 0 && g_pmm.can_touch()) pa = g_pmm.alloc_page(kern::PageUse::kShm);
    if (pa == 0 && swap_try_reclaim_one()) pa = g_pmm.alloc_page(kern::PageUse::kShm);
    if (pa == 0) return 0;
    const size_t page_sz = g_boot->page_size;
    g_hal->phys_zero(pa, count * page_sz);
    kern::SpinLockGuard sg(g_shm_lock);
    ShmObject* o = shm_obj_locked(shm_id);
    for (size_t i = 0; i < count; ++i) o->set_page(first + i, pa + static_cast<hal::PhysAddr>(i) * page_sz);
    o->present += static_cast<uint32_t>(count);
    return pa + static_cast<hal::PhysAddr>(page - first) * page_sz;
}

// Frees pages of the process's own lazy object, which come back zeroed.
static int32_t shm_give_back(Task* t, const kern::ShmRef& r, size_t first, size_t pages) {
    {
        kern::SpinLockGuard sg(g_shm_lock);
        const ShmObject* o = shm_obj_locked(r.id);
        if (!o || !o->lazy) return abi::kErrOk;
        if (r.dma || o->owner != process_of(t).pid || o->refs != 1u + r.owned + vm_shm_refs(r.id)) return abi::kErrBusy;
    }
    const size_t page_sz = g_boot->page_size;
    {
        kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
        for (size_t p = first; p < first + pages;) {
            const hal::VirtAddr pva = r.va + static_cast<hal::VirtAddr>(p) * page_sz;
            if (g_hal->aspace_map_huge && (pva & (kHugePageSize - 1u)) == 0 && (first + pages) - p >= kHugePages &&
                g_hal->aspace_map_huge(t->aspace, pva, 0, 0)) {
                p += kHugePages;
                continue;
            }
            g_hal->aspace_map_page(t->aspace, pva, 0, 0);
            ++p;
        }
    }
    tlb_shootdown_broadcast(t->aspace);
    if (!vm_unmap_shm(r.id, first, pages)) return abi::kErrNoMem;
    kern::SpinLockGuard sg(g_shm_lock);
    ShmObject* o = shm_obj_locked(r.id);
    for (size_t p = first; p < first + pages; ++p) {
        if (o->page(p) == 0) continue;
        g_pmm.free_page(o->page(p));
        o->set_page(p, 0);
        --o->present;
    }
    return abi::kErrOk;
}

uint32_t alloc_path_shm(const ServiceEndpoint& svc, const char* p1, size_t len1,
                        const char* p2, size_t len2) {
    const uint32_t page_sz = g_boot->page_size;
    const size_t total = len1 + 1u + (p2 ? (len2 + 1u) : 0u);
    const size_t npages = (total + page_sz - 1u) / page_sz;
    SlotList allow;
    (void)allow.add(svc.owner_task_idx);
    const uint32_t sid = shm_alloc(npages, 0, allow);
    if (sid == 0) return 0;
    shm_write_bytes(sid, 0, p1, len1);
    const char nul = '\0';
    shm_write_bytes(sid, len1, &nul, 1);
    if (p2) {
        shm_write_bytes(sid, len1 + 1u, p2, len2);
        shm_write_bytes(sid, len1 + 1u + len2, &nul, 1);
    }
    return sid;
}

// Drops n references of SHM object shm_id and frees it once unreferenced.
void shm_unref(uint32_t shm_id, uint32_t n) {
    {
        kern::SpinLockGuard sg(g_shm_lock);
        ShmObject* o = shm_obj_locked(shm_id);
        if (!o) return;
        o->refs = (o->refs >= n) ? o->refs - n : 0u;
    }
    shm_free_if_unreferenced(shm_id - 1u);
}

void shm_give_up(uint32_t shm_id, uint32_t pid) {
    kern::SpinLockGuard sg(g_shm_lock);
    if (ShmObject* o = shm_obj_locked(shm_id)) o->given_up |= o->owner == pid;
}

bool shm_given_up(uint32_t shm_id) {
    kern::SpinLockGuard sg(g_shm_lock);
    const ShmObject* o = shm_obj_locked(shm_id);
    return !o || o->given_up;
}

void release_pending_path_shm(Task* t) {
    if (!t || t->pending_path_shm == 0) return;
    const uint32_t sid = t->pending_path_shm;
    t->pending_path_shm = 0;
    shm_unref(sid, 1);
}

int32_t handle_shm_create(Task* t, const abi::Sqe& sqe) {
    const uint32_t page_sz = g_boot->page_size;
    const uint32_t page_shift = static_cast<uint32_t>(__builtin_ctz(page_sz));
    const uint64_t bytes = sqe.len;
    const uint64_t npages64 = bytes > page_sz ? (bytes >> page_shift) + ((bytes & (page_sz - 1u)) != 0) : 1u;
    const bool dma = (sqe.op_flags & abi::kShmDma) != 0, pages = (sqe.op_flags & abi::kShmDmaPages) != 0;
    if (dma && (pages || sqe.aux[0] == 0)) return abi::kErrInval;
    const uint64_t group = (sqe.op_flags & abi::kShmDmaGroup) ? sqe.aux[1] : 1u;
    if (group != 1u && (!pages || group > abi::kDmaAllocMaxPages || (group & (group - 1u)) || npages64 % group))
        return abi::kErrInval;
    if ((dma || pages) && (t->caps & (kCapConsole | kCapBlk | kCapNet)) == 0 && !task_owns_pci_dev(t->pid)) return abi::kErrPerm;
    const bool lazy = (sqe.op_flags & abi::kShmLazy) != 0 && g_hal->aspace_query_page != nullptr && !g_hal->flat_memory;
    if (lazy && (dma || pages)) return abi::kErrInval;
    if (npages64 > ~size_t{0} || npages64 > 0xFFFFFFFFu) return abi::kErrNoMem;
    const uint64_t meta_pages = (npages64 * sizeof(hal::PhysAddr) + page_sz - 1u) / page_sz;
    if (!may_take(t, static_cast<size_t>(lazy ? meta_pages : npages64))) return abi::kErrNoMem;
    SlotList allow;
    (void)allow.add(static_cast<uint32_t>(process_idx()));
    if (dma || pages || sqe.handle != 0u) {
        const Task* client = sqe.handle ? find_task_by_id(sqe.handle) : nullptr;
        if (client) (void)allow.add(process_of(client).slot);
    } else if (t->is_server && !(sqe.op_flags & abi::kShmPrivate)) {
        for (size_t i = 0; i < g_services.size(); ++i) {
            if (g_services[i].active &&
                g_services[i].owner_task_idx == process_idx() &&
                g_services[i].last_client_slot < kNoTask) {
                (void)allow.add(g_services[i].last_client_slot);
            }
        }
    }
    const uint32_t sid = shm_alloc(static_cast<size_t>(npages64), t->pid, allow, dma, dma || pages ? sqe.aux[2] : 0, lazy,
                                   static_cast<size_t>(group)); // takes over the list
    if (sid == 0) {
        allow.release();
        return abi::kErrNoMem;
    }
    kern::ShmRef* r = process_of(t).vm.shm_add(sid);
    if (!r) {
        shm_unref(sid, 1);
        return abi::kErrNoMem;
    }
    r->owned = 1, r->dma = dma ? 1 : 0;
    if (dma) shm_dma_pin_delta(sid, +1);
    const uint64_t pa = dma ? static_cast<uint64_t>(shm_page_pa(sid, 0)) : 0u;
    if (dma && !copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &pa, sizeof(pa))) {
        shm_dma_pin_delta(sid, -1);
        r->owned = 0, r->dma = 0;
        process_of(t).vm.shm_drop_if_unused(sid);
        shm_unref(sid, 1);
        return abi::kErrPerm;
    }
    return static_cast<int32_t>(sid);
}

// Breaks CoW on a single shared page of shm_id (g_kern_lock held, no mm_lock held).
// Returns: > 0 with *out_pa = private writable PA, 0 if page/object missing, < 0 on OOM.
int32_t shm_cow_break(uint32_t shm_id, size_t page, hal::PhysAddr* out_pa) {
    hal::PhysAddr old_pa = 0;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        const ShmObject* o = shm_obj_locked(shm_id);
        if (!o || page >= o->npages) return 0;
        old_pa = o->page(page);
        if (old_pa == 0) return 0;
        if (!o->cow || g_pmm.ref_count(old_pa) <= 1u) {
            *out_pa = old_pa;
            return 1;
        }
    }
    const size_t page_sz = g_boot->page_size;
    hal::PhysAddr new_pa = g_pmm.alloc_page(kern::PageUse::kShm);
    if (new_pa == 0 && swap_try_reclaim_one()) new_pa = g_pmm.alloc_page(kern::PageUse::kShm);
    if (new_pa == 0) return abi::kErrNoMem;
    g_hal->phys_write(new_pa, kern::PageHeap::ptr(old_pa), page_sz);

    hal::PhysAddr drop_pa = 0;
    bool replaced = false;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        ShmObject* o = shm_obj_locked(shm_id);
        if (!o || page >= o->npages || o->page(page) != old_pa) {
            drop_pa = new_pa;
            *out_pa = (o && page < o->npages) ? o->page(page) : 0;
        } else if (g_pmm.ref_count(old_pa) <= 1u) {
            drop_pa = new_pa;
            *out_pa = old_pa;
        } else {
            o->set_page(page, new_pa);
            drop_pa = old_pa;
            *out_pa = new_pa;
            replaced = true;
        }
    }
    if (replaced) {
        // Keep any other user-space mappings and VM mappings of shm_id coherent before releasing old_pa.
        for (size_t i = 0; i < g_task_count; ++i) {
            Task& p = g_tasks[i];
            if (p.state == TaskState::kUnused || p.is_thread || p.aspace == hal::kInvalidAspace) continue;
            const kern::ShmRef* sr = p.vm.shm(shm_id);
            if (!sr || sr->va == 0 || page >= sr->pages) continue;
            const hal::VirtAddr pva = sr->va + static_cast<hal::VirtAddr>(page) * page_sz;
            kern::SpinLockGuard mm_guard(p.mm_lock);
            hal::PhysAddr cur_pa = 0;
            uint32_t cur_flags = 0;
            if (g_hal->aspace_query_page && g_hal->aspace_query_page(p.aspace, pva, &cur_pa, &cur_flags) && cur_pa == old_pa)
                (void)remap_page(p.aspace, pva, new_pa, (cur_flags & ~hal::kMapHuge) | hal::kMapRead | hal::kMapWrite); // else the next touch maps it
        }
        (void)vm_unmap_shm(shm_id, page, 1u);
        ++g_cow_faults;
    }
    if (drop_pa != 0) g_pmm.free_page(drop_pa);
    return *out_pa != 0 ? 1 : 0;
}

int32_t handle_shm_clone(Task* t, const abi::Sqe& sqe) {
    if ((sqe.op_flags & ~abi::kShmPrivate) != 0u) return abi::kErrInval;
    const uint32_t src_id = sqe.handle;
    if (src_id == 0) return abi::kErrInval;

    uint32_t npages = 0;
    bool lazy = false;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        const ShmObject* src = shm_obj_locked(src_id);
        if (!src) return abi::kErrNoEnt;
        if (src->owner != process_of(t).pid && !shm_can_access_locked(process_idx(), src_id) &&
            (t->caps & kCapSuper) == 0) {
            return abi::kErrPerm;
        }
        if (src->dma_pins != 0) return abi::kErrBusy;
        npages = src->npages;
        lazy = src->lazy;
    }
    if (npages == 0) return abi::kErrInval;

    const uint32_t page_sz = g_boot->page_size;
    const uint64_t meta_pages = (static_cast<uint64_t>(npages) * sizeof(hal::PhysAddr) + page_sz - 1u) / page_sz;
    if (!may_take(t, static_cast<size_t>(meta_pages))) return abi::kErrNoMem;

    if (vm_has_dma_shm(src_id)) return abi::kErrBusy;

    ShmObject dst{};
    dst.npages = npages;
    dst.refs = 1;
    dst.owner = process_of(t).pid;
    dst.lazy = lazy;
    dst.cow = true;
    if (!dst.allowed.add(static_cast<uint32_t>(process_idx()))) return abi::kErrNoMem;
    if (npages > 1u && !dst.more.reserve(npages - 1u)) {
        dst.allowed.release();
        return abi::kErrNoMem;
    }

    auto discard_dst = [&]() {
        if (dst.pa0 != 0) g_pmm.free_page(dst.pa0);
        for (size_t p = 0; p < dst.more.size(); ++p) {
            if (dst.more[p] != 0) g_pmm.free_page(dst.more[p]);
        }
        dst.more.release();
        dst.allowed.release();
    };

    size_t slot = ~static_cast<size_t>(0);
    bool retain_failed = false;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        ShmObject* src = shm_obj_locked(src_id);
        if (!src || src->npages != npages) {
            dst.more.release();
            dst.allowed.release();
            return abi::kErrNoEnt;
        }
        if (src->dma_pins != 0) {
            dst.more.release();
            dst.allowed.release();
            return abi::kErrBusy;
        }
        uint32_t present = 0;
        for (size_t p = 0; p < npages; ++p) {
            const hal::PhysAddr pa = src->page(p);
            if (pa != 0) {
                if (!g_pmm.retain_page(pa)) {
                    retain_failed = true;
                    break;
                }
                ++present;
            }
            if (p == 0) dst.pa0 = pa;
            else dst.more.push_back(pa);
        }
        if (!retain_failed) {
            dst.present = present;
            slot = g_shm_free_hint;
            while (slot < g_shm.size() && g_shm[slot].npages != 0) ++slot;
            if (slot == g_shm.size()) {
                if (!g_shm.push_back(dst)) {
                    slot = ~static_cast<size_t>(0);
                } else {
                    g_shm_free_hint = slot + 1u;
                    src = shm_obj_locked(src_id);
                    if (src) src->cow = true;
                }
            } else {
                g_shm[slot] = dst;
                g_shm_free_hint = slot + 1u;
                src->cow = true;
            }
        }
    }
    if (retain_failed || slot == ~static_cast<size_t>(0) || slot >= 0xFFFFFFFFu) {
        discard_dst();
        return abi::kErrNoMem;
    }

    const uint32_t new_sid = static_cast<uint32_t>(slot + 1u);
    kern::ShmRef* r = process_of(t).vm.shm_add(new_sid);
    if (!r) {
        shm_unref(new_sid, 1u);
        return abi::kErrNoMem;
    }
    r->owned = 1;

    // Write-protect any existing writable user mappings of src_id so future writes CoW-break cleanly.
    if (g_hal->aspace_query_page != nullptr) {
        for (size_t i = 0; i < g_task_count; ++i) {
            Task& p = g_tasks[i];
            if (p.state == TaskState::kUnused || p.is_thread || p.aspace == hal::kInvalidAspace) continue;
            const kern::ShmRef* sr = p.vm.shm(src_id);
            if (!sr || sr->va == 0) continue;
            bool changed = false;
            {
                kern::SpinLockGuard mm_guard(p.mm_lock);
                for (size_t pg = 0; pg < sr->pages;) {
                    const hal::VirtAddr pva = sr->va + static_cast<hal::VirtAddr>(pg) * page_sz;
                    hal::PhysAddr pa = 0;
                    uint32_t hw_flags = 0;
                    if (!g_hal->aspace_query_page(p.aspace, pva, &pa, &hw_flags) || pa == 0) {
                        ++pg;
                        continue;
                    }
                    if (g_hal->aspace_map_huge && (hw_flags & hal::kMapHuge) != 0 &&
                        (pva & (kHugePageSize - 1u)) == 0 && sr->pages - pg >= kHugePages) {
                        if (g_hal->aspace_map_huge(p.aspace, pva, 0, 0)) {
                            changed = true;
                            pg += kHugePages;
                            continue;
                        }
                    }
                    if ((hw_flags & hal::kMapWrite) != 0 && g_pmm.ref_count(pa) > 1u) {
                        const uint32_t ro_flags = (hw_flags & ~(hal::kMapWrite | hal::kMapHuge)) | hal::kMapRead;
                        if (g_hal->aspace_map_page(p.aspace, pva, pa, ro_flags)) changed = true;
                    }
                    ++pg;
                }
            }
            if (changed) {
                invalidate_pinned_rings(p, sr->va, sr->va + static_cast<hal::VirtAddr>(sr->pages) * page_sz);
                tlb_shootdown_broadcast(p.aspace);
            }
        }
    }
    vm_cow_protect_shm(src_id);
    return static_cast<int32_t>(new_sid);
}

void unpin_ring(Task& t) {
    if (t.pinned_ring_ptr == nullptr && t.pinned_ring_pa == 0) {
        t.pinned_ring_va = 0;
        return;
    }
    __atomic_store_n(&t.pinned_ring_ptr, static_cast<abi::IoRing*>(nullptr), __ATOMIC_SEQ_CST);
    t.pinned_ring_va = 0;
    while (__atomic_load_n(&t.ring_pin_busy, __ATOMIC_ACQUIRE) != 0u) kern::cpu_relax();
    if (t.pinned_ring_pa != 0) {
        const hal::PhysAddr pa = t.pinned_ring_pa;
        t.pinned_ring_pa = 0;
        g_pmm.free_page(pa);
    }
}

void invalidate_pinned_rings(Task& leader, hal::VirtAddr start, hal::VirtAddr end) {
    auto drop = [&](Task& t) {
        if ((t.pinned_ring_ptr != nullptr || t.pinned_ring_pa != 0) &&
            t.pinned_ring_va + sizeof(abi::IoRing) > start && t.pinned_ring_va < end) {
            unpin_ring(t);
        }
        if (__atomic_load_n(&t.call_pin_cache_kptr, __ATOMIC_ACQUIRE) != nullptr &&
            t.call_pin_cache_va + t.call_pin_cache_len > start && t.call_pin_cache_va < end) {
            drop_call_pin_cache(t);
        }
    };
    drop(leader);
    for_threads(leader, drop);
    __atomic_fetch_add(&leader.page_changes, 1u, __ATOMIC_SEQ_CST);
}

int32_t handle_shm_map(Task* t, const abi::Sqe& sqe) {
    const uint32_t sid = sqe.handle;
    size_t total_pages = 0;
    bool is_sealed = false, is_lazy = false, is_cow = false;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        const ShmObject* o = shm_obj_locked(sid);
        if (!o) {
            return abi::kErrInval;
        }
        if (!shm_can_access_locked(process_idx(), sid)) {
            return abi::kErrPerm;
        }
        total_pages = o->npages;
        is_sealed = o->sealed, is_lazy = o->lazy, is_cow = o->cow;
    }
    const uint32_t page_sz = g_boot->page_size;
    size_t map_pages = total_pages;
    if (const uint64_t bytes = sqe.len; bytes > 0) {
        const uint64_t req_pages = bytes / page_sz + (bytes % page_sz != 0);
        if (req_pages < map_pages) map_pages = static_cast<size_t>(req_pages);
    }
    const bool guard = (sqe.op_flags & abi::kMapGuard) != 0 && !g_hal->flat_memory;
    hal::VirtAddr va = static_cast<hal::VirtAddr>(sqe.addr);
    kern::VmMap& vm = process_of(t).vm;
    // Reports the VA like kMap: uint64_t at aux[0], so 64-bit VAs are never truncated; mapped bytes at aux[1].
    auto report_va = [&](hal::VirtAddr mapped, size_t pages) -> int32_t {
        const uint64_t va64 = static_cast<uint64_t>(mapped);
        const uint64_t bytes = static_cast<uint64_t>(pages) * page_sz;
        if (sqe.aux[0] != 0 && !copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &va64, sizeof(va64))) {
            return abi::kErrPerm;
        }
        if (sqe.aux[1] != 0 && !copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &bytes, sizeof(bytes))) {
            return abi::kErrPerm;
        }
        return abi::kErrOk;
    };
    if (const kern::ShmRef* cur = vm.shm(sid); cur && cur->va != 0) {
        if ((va == 0 || cur->va == va) && map_pages <= cur->pages) {
            return report_va(cur->va, cur->pages); // Idempotent re-map returns the existing VA
        }
        return abi::kErrInval; // One mapping per object and address space
    }
    const uint64_t map_bytes = static_cast<uint64_t>(map_pages) * page_sz;
    const uint64_t reserve_bytes = map_bytes + (guard ? page_sz : 0u);
    if (g_hal->flat_memory) {
        const auto at = static_cast<hal::VirtAddr>(shm_page_pa(sid, 0));
        if ((va != 0 && va != at) || at < g_boot->user_vbase) return abi::kErrInval;
        va = at;
    } else if (va == 0) {
        Task& m = process_of(t);
        const hal::VirtAddr lo = m.vm.mmap_base ? m.vm.mmap_base : default_mmap_base();
        if (reserve_bytes > g_boot->user_vsize ||
            !find_free_va_range(t, lo, static_cast<size_t>(reserve_bytes), user_mmap_limit(), &va)) {
            return abi::kErrNoMem;
        }
    } else {
        if ((va & (page_sz - 1u)) != 0 || va < g_boot->user_vbase ||
            reserve_bytes > g_boot->user_vsize || va > g_boot->user_vbase + g_boot->user_vsize - reserve_bytes) {
            return abi::kErrPerm;
        }
        if (task_va_range_busy(t, va, map_pages + (guard ? 1u : 0u))) {
            return abi::kErrExists;
        }
    }
    if (!vm.shm_add(sid)) {
        return abi::kErrNoMem;
    }
    const bool want_wc = !is_sealed && !is_lazy && (sqe.op_flags & abi::kMapWc) != 0u &&
                         ((t->caps & (kCapConsole | kCapBlk | kCapNet)) != 0u || task_owns_pci_dev(t->pid));
    const uint32_t map_flags = is_sealed
        ? (hal::kMapRead | ((sqe.op_flags & abi::kProtExec) ? hal::kMapExec : 0u))
        : (hal::kMapRead | hal::kMapWrite | (want_wc ? (hal::kMapDevice | hal::kMapWriteCombine) : 0u));
    invalidate_pinned_rings(process_of(t), va, va + static_cast<hal::VirtAddr>(map_bytes));
    if (!is_lazy) {
        kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
        for (size_t p = 0; p < map_pages; ++p) {
            const hal::PhysAddr pa = shm_page_pa(sid, p);
            const uint32_t pflags = (is_cow && pa != 0 && g_pmm.ref_count(pa) > 1u)
                ? (map_flags & ~hal::kMapWrite) : map_flags;
            if (pa == 0 || !g_hal->aspace_map_page(t->aspace, va + p * page_sz, pa, pflags)) {
                for (size_t j = 0; j < p; ++j) g_hal->aspace_map_page(t->aspace, va + j * page_sz, 0, 0);
                tlb_shootdown_broadcast(t->aspace);
                vm.shm_drop_if_unused(sid);
                return abi::kErrInval;
            }
        }
    }
    // kMapWc pages get a non-cached mapping (uncached DRAM alias or PAT WC).
    // Their pages were zeroed via the cached direct map (phys_zero) and may
    // still have dirty cache lines; flush them now so they cannot write back
    // over later GPU output and a device that does not snoop sees the zeros.
    if (want_wc && g_hal->cache_clean) {
        for (size_t p = 0; p < map_pages;) {
            const hal::PhysAddr base = shm_page_pa(sid, p);
            size_t n = 1;
            while (p + n < map_pages && base &&
                   shm_page_pa(sid, p + n) == base + static_cast<hal::PhysAddr>(n) * page_sz)
                ++n;
            if (base) g_hal->cache_clean(base, n * page_sz);
            p += n;
        }
        cache_wb_other_cpus();
    }
    kern::ShmRef* r = vm.shm(sid);
    r->va = va;
    r->pages = static_cast<uint32_t>(map_pages);
    r->guard = guard ? 1u : 0u;
    r->flags = is_sealed ? static_cast<uint8_t>(map_flags) : 0u;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        if (ShmObject* o = shm_obj_locked(sid)) ++o->refs;
    }
    const int32_t rep = report_va(va, map_pages);
    if (rep != abi::kErrOk) {
        if (t->aspace != hal::kInvalidAspace) {
            invalidate_pinned_rings(process_of(t), va, va + static_cast<hal::VirtAddr>(map_pages) * page_sz);
            {
                kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
                for (size_t p = 0; p < map_pages;) {
                    const hal::VirtAddr pva = va + static_cast<hal::VirtAddr>(p) * page_sz;
                    if (g_hal->aspace_map_huge && (pva & (kHugePageSize - 1u)) == 0 && map_pages - p >= kHugePages &&
                        g_hal->aspace_map_huge(t->aspace, pva, 0, 0)) {
                        p += kHugePages;
                        continue;
                    }
                    g_hal->aspace_map_page(t->aspace, pva, 0, 0);
                    ++p;
                }
            }
            tlb_shootdown_broadcast(t->aspace);
        }
        r->va = 0;
        r->pages = 0;
        r->guard = 0;
        r->flags = 0;
        vm.shm_drop_if_unused(sid);
        shm_unref(sid, 1u);
        return rep;
    }
    return abi::kErrOk;
}

int32_t handle_shm_unmap(Task* t, const abi::Sqe& sqe) {
    const uint32_t sid = sqe.handle;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        if (sid == 0 || sid > g_shm.size()) return abi::kErrInval;
    }
    if (sqe.op_flags == abi::kShmPageBusy) {
        kern::SpinLockGuard sg(g_shm_lock);
        const auto* o = shm_obj_locked(sid);
        if (!o || o->owner != t->pid || o->npages != 1) return abi::kErrInval;
        return g_pmm.ref_count(o->pa0) > 1 ? abi::kErrBusy : 0;
    }
    if ((sqe.op_flags & abi::kShmGivenUp) != 0 && !shm_given_up(sid)) return abi::kErrBusy;
    const uint32_t page_sz = g_boot->page_size;
    kern::VmMap& vm = process_of(t).vm;
    kern::ShmRef* r = vm.shm(sid);
    uint32_t ref_dec = 0;
    if (r && r->va != 0) {
        const hal::VirtAddr va = r->va;
        const size_t np = r->pages;
        if (t->aspace != hal::kInvalidAspace) {
            invalidate_pinned_rings(process_of(t), va, va + static_cast<hal::VirtAddr>(np * page_sz));
            {
                kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
                for (size_t p = 0; p < np;) {
                    const hal::VirtAddr pva = va + static_cast<hal::VirtAddr>(p) * page_sz;
                    if (g_hal->aspace_map_huge && (pva & (kHugePageSize - 1u)) == 0 && np - p >= kHugePages &&
                        g_hal->aspace_map_huge(t->aspace, pva, 0, 0)) {
                        p += kHugePages;
                        continue;
                    }
                    g_hal->aspace_map_page(t->aspace, pva, 0, 0);
                    ++p;
                }
            }
            tlb_shootdown_broadcast(t->aspace);
        }
        r->va = 0;
        r->pages = 0;
        r->guard = 0;
        ++ref_dec;
    }
    if (r && r->owned) {
        if (r->dma) {
            r->dma = 0;
            shm_dma_pin_delta(sid, -1);
        }
        r->owned = 0;
        ++ref_dec;
        shm_give_up(sid, t->pid);
    }
    vm.shm_drop_if_unused(sid);
    if (ref_dec > 0) shm_unref(sid, ref_dec);
    else shm_free_if_unreferenced(sid - 1u);
    return abi::kErrOk;
}

int32_t handle_shm_cache(Task* t, const abi::Sqe& sqe) {
    if (sqe.len == 0 || sqe.len >= sizeof(ShmObject::cache_key) || sqe.addr == 0) {
        return abi::kErrInval;
    }
    char key[sizeof(ShmObject::cache_key)]{};
    if (!copy_from_user(key, static_cast<hal::VirtAddr>(sqe.addr), sqe.len)) {
        return abi::kErrPerm;
    }
    key[sqe.len] = '\0';
    const uint64_t tag = sqe.offset;
    auto key_eq = [&](const char* a) {
        for (size_t i = 0; i <= sqe.len; ++i) {
            if (a[i] != key[i]) return false;
        }
        return true;
    };
    if (sqe.op_flags == abi::kShmCacheLookup) {
        kern::SpinLockGuard sg(g_shm_lock);
        for (size_t i = 0; i < g_shm.size(); ++i) {
            const ShmObject& o = g_shm[i];
            if (o.npages > 0 && o.sealed && o.cache_tag == tag && key_eq(o.cache_key)) {
                return static_cast<int32_t>(i + 1u);
            }
        }
        return abi::kErrNoEnt;
    }
    if (sqe.op_flags == abi::kShmCachePublish) {
        if ((t->caps & kCapSuper) == 0 && process_of(t).uid != 0) {
            return abi::kErrPerm;
        }
        const uint32_t sid = sqe.handle;
        kern::ShmRef* ref = process_of(t).vm.shm(sid);
        if (!ref || !ref->owned) {
            return abi::kErrInval;
        }
        const uint32_t expected_drop = ref->va != 0 ? 2u : 1u;
        {
            kern::SpinLockGuard sg(g_shm_lock);
            const ShmObject* o = shm_obj_locked(sid);
            if (!o || o->sealed || o->lazy || o->cow) return abi::kErrInval;
            if (o->dma_pins != 0 || ref->dma != 0) return abi::kErrBusy;
            bool exists = false;
            for (size_t i = 0; i < g_shm.size(); ++i) {
                const ShmObject& e = g_shm[i];
                if (e.npages > 0 && e.sealed && e.cache_tag == tag && key_eq(e.cache_key)) {
                    exists = true;
                    break;
                }
            }
            if (!exists && o->refs != expected_drop) return abi::kErrBusy;
        }
        const uint32_t page_sz = g_boot->page_size;
        uint32_t drop_refs = 1; // creator's owned ref
        if (ref->va != 0) {
            const hal::VirtAddr old_va = ref->va;
            const size_t np = ref->pages;
            invalidate_pinned_rings(process_of(t), old_va, old_va + static_cast<hal::VirtAddr>(np * page_sz));
            {
                kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
                for (size_t p = 0; p < np; ++p) {
                    g_hal->aspace_map_page(t->aspace, old_va + p * page_sz, 0, 0);
                }
            }
            tlb_shootdown_broadcast(t->aspace);
            ref->va = 0;
            ref->pages = 0;
            ref->guard = 0;
            ref->flags = 0;
            ++drop_refs; // also drop the temporary writable mapping ref
        }
        uint32_t canonical = 0;
        int32_t seal_err = abi::kErrOk;
        bool need_icache_sync = false;
        SlotList stale_allowed{};
        {
            kern::SpinLockGuard sg(g_shm_lock);
            for (size_t i = 0; i < g_shm.size(); ++i) {
                const ShmObject& o = g_shm[i];
                if (o.npages > 0 && o.sealed && o.cache_tag == tag && key_eq(o.cache_key)) {
                    canonical = static_cast<uint32_t>(i + 1u);
                    break;
                }
            }
            if (canonical == 0) {
                ShmObject* o = shm_obj_locked(sid);
                if (!o || o->sealed || o->lazy || o->cow) {
                    seal_err = abi::kErrInval;
                } else if (o->dma_pins != 0 || ref->dma != 0 || o->refs != drop_refs) {
                    seal_err = abi::kErrBusy;
                } else {
                    bool unshared_ok = true;
                    for (size_t p = 0; p < o->npages; ++p) {
                        const hal::PhysAddr pa = o->page(p);
                        if (pa != 0 && g_pmm.ref_count(pa) != 1u) {
                            unshared_ok = false;
                            break;
                        }
                    }
                    if (!unshared_ok) {
                        seal_err = abi::kErrBusy;
                    } else {
                    if (g_hal->icache_sync) {
                        for (size_t p = 0; p < o->npages; ++p) {
                            g_hal->icache_sync(o->page(p), page_sz);
                        }
                        need_icache_sync = true;
                    }
                    stale_allowed = o->allowed;
                    o->allowed = SlotList{};
                    o->sealed = true;
                    o->given_up = true;
                    o->cache_tag = tag;
                    for (size_t i = 0; i <= sqe.len; ++i) o->cache_key[i] = key[i];
                    ++o->refs; // permanent cache pin across processes
                    canonical = sid;
                    }
                }
            }
        }
        if (need_icache_sync) icache_sync_other_cpus();
        stale_allowed.release();
        if (seal_err != abi::kErrOk) {
            if (drop_refs > 1u) shm_unref(sid, drop_refs - 1u);
            return seal_err;
        }
        // Release creator's ownership (+ temporary writable mapping) references.
        ref->owned = 0;
        process_of(t).vm.shm_drop_if_unused(sid);
        shm_unref(sid, drop_refs);
        return static_cast<int32_t>(canonical);
    }
    return abi::kErrInval;
}

// Unmaps and unreferences every SHM object of a process (leader) address space.
// With `keep` the references to DMA memory move there.
void release_task_shm(Task& t, DmaKeep* keep) {
    release_pending_path_shm(&t);
    if (t.is_thread) return;
    const uint32_t page_sz = g_boot->page_size;
    const hal::AspaceId aspace = t.aspace;
    bool unmapped_any = false;
    {
        kern::SpinLockGuard mm_guard(t.mm_lock);
        for (const kern::ShmRef& r : t.vm.shms) {
            if (r.va == 0 || aspace == hal::kInvalidAspace) continue;
            invalidate_pinned_rings(t, r.va, r.va + static_cast<hal::VirtAddr>(r.pages) * page_sz);
            for (size_t p = 0; p < r.pages; ++p) {
                g_hal->aspace_map_page(aspace, r.va + p * page_sz, 0, 0);
            }
            unmapped_any = true;
        }
    }
    if (unmapped_any) tlb_shootdown_broadcast(aspace);
    for (const kern::ShmRef& r : t.vm.shms) {
        const bool keep_dma = (keep && r.dma);
        const uint32_t n = (r.va != 0 ? 1u : 0u) + (r.owned && !keep_dma ? 1u : 0u);
        if (r.dma && !keep_dma) shm_dma_pin_delta(r.id, -1);
        if (r.owned) shm_give_up(r.id, t.pid);
        if (n > 0) shm_unref(r.id, n);
    }
    if (keep) {
        for (size_t i = t.vm.shms.size(); i-- > 0;)
            if (!t.vm.shms[i].dma) t.vm.shms.erase(i);
        keep->shms = t.vm.shms;
        t.vm.shms = {};
        return;
    }
    t.vm.shms.clear();
}

Task* find_task_by_id(uint32_t tid) {
    for (uint32_t at = g_id_heads[tid & g_id_mask]; at != 0; at = g_tasks[at - 1u].id_next) {
        Task& t = g_tasks[at - 1u];
        if (t.id == tid && t.state != TaskState::kUnused) return &t;
    }
    return nullptr;
}

hal::VirtAddr default_mmap_base() {
    if (g_boot && g_boot->user_vsize >= 8u * 1024u * 1024u) {
        return g_boot->user_vbase + 0x400000u; // +4 MiB: cleanly above ELF + low SHM
    }
    return g_boot ? (g_boot->user_vbase + 0x140000u) : 0;
}

void iommu_map_task_dma(Task* t, hal::PhysAddr pa, size_t pages) {
    if (!t || !g_hal || !g_hal->iommu_map_page || pa == 0 || pages == 0) return;
    Task& leader = process_of(t);
    if (leader.iommu_dom < 0) return;
    const uint32_t page_sz = g_boot->page_size;
    for (size_t i = 0; i < pages; ++i) {
        const hal::PhysAddr p = pa + static_cast<hal::PhysAddr>(i) * page_sz;
        (void)g_hal->iommu_map_page(leader.iommu_dom, static_cast<uint64_t>(p), p, true);
    }
}

void iommu_attach_task_pci(Task* t, const PciDevice& d) {
    if (!t || !g_iommu_strict || !g_hal || !g_hal->iommu_status || !g_hal->iommu_create_domain ||
        !g_hal->iommu_attach_device || !g_hal->iommu_map_page) return;
    hal::IommuStatus st{};
    if (!g_hal->iommu_status(&st) || !st.active) return;
    Task& leader = process_of(t);
    if (leader.iommu_dom < 0) {
        leader.iommu_dom = g_hal->iommu_create_domain();
        if (leader.iommu_dom < 0) return;
        // Identity-map all already-pinned DMA pages owned by this driver process into its domain.
        for (size_t i = 0; i < leader.owned.size(); ++i) {
            if (leader.owned[i].dma) {
                const hal::PhysAddr p = leader.owned[i].pa;
                (void)g_hal->iommu_map_page(leader.iommu_dom, static_cast<uint64_t>(p), p, true);
            }
        }
    }
    const uint16_t bdf = static_cast<uint16_t>((static_cast<uint16_t>(d.bus) << 8) |
                                               (static_cast<uint16_t>(d.slot) << 3) | d.func);
    (void)g_hal->iommu_attach_device(leader.iommu_dom, bdf);
}

void iommu_release_task(Task& leader) {
    if (leader.iommu_dom < 0) return;
    if (g_hal && g_hal->iommu_destroy_domain) g_hal->iommu_destroy_domain(leader.iommu_dom);
    leader.iommu_dom = -1;
}

// Keep the driver name exported in /dev/pci in sync with the owner.
// devmgr only considers unbound functions for automatic driver startup.
void release_pci_bindings(uint32_t pid) {
    if (pid == 0) return;
    if (pid == panel.owner) panel.takeover();
    for (size_t i = 0; i < g_pci_devs.size(); ++i) {
        PciDevice& d = g_pci_devs[i];
        const bool bound = d.owner_pid == pid;
        if (!bound && d.dma_pid != pid) continue;
        const uint16_t bdf = static_cast<uint16_t>((static_cast<uint16_t>(d.bus) << 8) |
                                                   (static_cast<uint16_t>(d.slot) << 3) | d.func);
        bool owned_by_live_vm = false;
        for (size_t vi = 1; vi < g_vms.size() && !owned_by_live_vm; ++vi) {
            if (g_vms[vi].refs == 0) continue;
            for (uint8_t k = 0; k < g_vms[vi].pci_bdf_count; ++k) {
                if (g_vms[vi].pci_bdfs[k] == bdf) { owned_by_live_vm = true; break; }
            }
        }
        if (owned_by_live_vm) continue;
        if (bound || d.owner_pid == 0) pci_stop_dma(d);
        if (g_hal && g_hal->iommu_detach_device) {
            (void)g_hal->iommu_detach_device(bdf);
        }
        if (d.dma_pid == pid) d.dma_pid = 0;
        if (!bound) continue;
        agp_gart_unbound(d);
        pci_io_bars(d, pid, false);
        d.owner_pid = 0;
        d.driver[0] = '\0';
    }
    if (Task* leader = find_task_by_id(pid)) iommu_release_task(process_of(leader));
}

bool vma_range_overlaps(const Task* t, hal::VirtAddr start, hal::VirtAddr end) {
    return process_of(t).vm.overlaps(start, end, g_boot->page_size);
}

// First fit: the lowest VA at or above start_va where reserve_bytes are free in t's address space.
// Prefers 2 MiB alignment when reserve_bytes >= 2 MiB and the HAL supports 2 MiB huge pages, falling back to page alignment.
bool find_free_va_range(const Task* t, hal::VirtAddr start_va, size_t reserve_bytes,
                        hal::VirtAddr guard_limit, hal::VirtAddr* out_va) {
    const uint32_t page_sz = g_boot->page_size;
    if (reserve_bytes == 0) return false;
    const Task& m = process_of(t);
    auto search = [&](hal::VirtAddr align) -> bool {
        hal::VirtAddr va = (start_va + align - 1u) & ~(align - 1u);
        if (va < start_va) return false;
        for (;;) {
            if (va + reserve_bytes < va || va + reserve_bytes > guard_limit) return false;
            hal::VirtAddr next = 0;
            if (!va_range_conflict(m, va, static_cast<hal::VirtAddr>(reserve_bytes), &next)) {
                *out_va = va;
                return true;
            }
            next = (next + align - 1u) & ~(align - 1u);
            if (next <= va) return false;
            va = next;
        }
    };
    if (g_hal->aspace_map_huge && reserve_bytes >= kHugePageSize && search(kHugePageSize)) return true;
    return search(page_sz);
}

void file_pages_released(const Vma& v) {
    if (v.kind != VmaKind::kMapped || v.svc_fd >= g_services.size()) return;
    const auto& svc = g_services[v.svc_fd];
    if (svc.active && svc.epoch == v.mod_idx)
        (void)send_note(v.svc_fd, ServiceNote{abi::OpCode::kUnmap, 0, 0, 0, 0, 0});
}

// While the filesystem is replying, its page vector is in the current address
// space. Pin only frames it owns. Never grant the client access to the SHM ids.
int32_t install_file_pages(Task& client, const abi::Sqe& reply) {
    auto& v = client.pending_map;
    const size_t page = g_boot->page_size, len = static_cast<size_t>(v.end - v.start), n = len / page;
    auto fail = [&](int32_t err) -> int32_t {
        file_pages_released(v);
        return err;
    };
    if (!n || reply.len != n) return fail(abi::kErrInval);
    if (n > (~size_t{0}) / sizeof(uint32_t)) return fail(abi::kErrInval);
    const size_t ids_bytes = n * sizeof(uint32_t);
    if (reply.addr == 0 || ids_bytes > (~uint64_t{0}) - reply.addr) return fail(abi::kErrPerm);
    if constexpr (sizeof(hal::VirtAddr) < sizeof(uint64_t)) {
        if (reply.addr + ids_bytes > ~hal::VirtAddr{0}) return fail(abi::kErrPerm);
    }

    // Stage the server's SHM id vector before acquiring client.mm_lock so copy_from_user()
    // cannot fault into mm_lock (avoiding self-deadlock and AB-BA lock inversion).
    uint32_t inline_ids[64];
    kern::Vec<uint32_t> heap_ids{};
    struct VecGuard {
        kern::Vec<uint32_t>& vec;
        ~VecGuard() { vec.release(); }
    } heap_guard{heap_ids};
    uint32_t* ids = inline_ids;
    if (n > 64u) {
        if (!heap_ids.reserve(n)) return fail(abi::kErrNoMem);
        ids = heap_ids.begin();
    }
    if (!copy_from_user(ids, static_cast<hal::VirtAddr>(reply.addr), ids_bytes)) return fail(abi::kErrPerm);

    Task& m = process_of(&client);
    if (vma_range_overlaps(&client, v.start, v.end) || task_va_range_busy(&client, v.start, n)) {
        if (!client.pending_map_choose_va) return fail(abi::kErrInval);
        const hal::VirtAddr lo = m.vm.mmap_base ? m.vm.mmap_base : default_mmap_base();
        hal::VirtAddr new_va = 0;
        if (!find_free_va_range(&client, lo, len, user_mmap_limit(), &new_va)) return fail(abi::kErrNoMem);
        v.start = new_va;
        v.end = static_cast<hal::VirtAddr>(new_va + len);
    }
    auto& vm = m.vm;
    v.note_mapped(v.start, v.end);
    size_t i = 0;
    bool installed = false;
    bool reserved = false;
    {
        kern::SpinLockGuard mm_guard(m.mm_lock);
        reserved = vm.vmas.reserve(vm.vmas.size() + 1);
        if (reserved) {
            for (; i < n; ++i) {
                const uint32_t id = ids[i];
                hal::PhysAddr pa;
                {
                    kern::SpinLockGuard guard(g_shm_lock);
                    const ShmObject* o = shm_obj_locked(id);
                    if (!o || o->owner != g_tasks[process_idx()].pid || o->npages != 1 || o->lazy || o->sealed ||
                        o->given_up || o->cow || !g_pmm.retain_page(o->pa0)) break;
                    pa = o->pa0;
                }
                if (!map_filled_page(client.aspace, v.start + i * page, pa, v.flags & (hal::kMapRead | hal::kMapWrite))) {
                    g_pmm.free_page(pa);
                    break;
                }
            }
            if (i == n && vm.insert(v, page)) installed = true;
        }
    }
    if (!reserved) return fail(abi::kErrNoMem);
    if (installed) return 0;
    UnmappedPages gone{client.aspace};
    {
        kern::SpinLockGuard mm_guard(m.mm_lock);
        gone.take(v.start, v.start + i * page);
    }
    gone.flush();
    return fail(abi::kErrNoMem);
}

int32_t handle_map(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == sqe.opcode) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        if (t->pending_ipc_status < 0) return t->pending_ipc_status;
        const uint64_t va = t->pending_map.start;
        if (sqe.aux[0] && !copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &va, sizeof(va))) {
            abi::Sqe undo{};
            undo.addr = va;
            undo.len = t->pending_map.end - t->pending_map.start;
            handle_unmap(t, undo);
            return abi::kErrPerm;
        }
        return 0;
    }
    const CallPin out(t, static_cast<hal::VirtAddr>(sqe.aux[0]), sizeof(uint64_t));
    if (!out.ok()) return out.err();
    const uint32_t page_sz = g_boot->page_size;
    const bool use_vma = (g_hal->aspace_query_page != nullptr);
    const uint64_t max_map_len = static_cast<uint64_t>(g_boot->user_vsize);
    if (sqe.len == 0 || sqe.len > max_map_len) {
        return abi::kErrInval;
    }
    // Enforce W^X on requested page protections (default prot bits == 0 -> R|W).
    const bool is_shared = (sqe.op_flags & abi::kMapShared) != 0;
    const bool is_file = (sqe.op_flags & abi::kMapFile) != 0;
    const bool flat = g_hal->flat_memory;
    const bool is_guard = (sqe.op_flags & abi::kMapGuard) != 0 && !flat;
    bool is_lazy = (sqe.op_flags & abi::kMapLazy) != 0 && (!is_file || use_vma) && !is_shared && !flat;
    const uint32_t prot_bits = sqe.op_flags & (abi::kProtRead | abi::kProtWrite | abi::kProtExec);
    uint32_t map_flags = hal::kMapRead | hal::kMapWrite;
    if (prot_bits != 0) {
        if ((prot_bits & abi::kProtWrite) && (prot_bits & abi::kProtExec)) {
            return abi::kErrPerm;
        }
        map_flags = 0;
        if (prot_bits & abi::kProtRead)  map_flags |= hal::kMapRead;
        if (prot_bits & abi::kProtWrite) map_flags |= hal::kMapWrite;
        if (prot_bits & abi::kProtExec)  map_flags |= hal::kMapExec;
        if (map_flags == 0) {
            return abi::kErrInval;
        }
    }
    const hal::BootModule* file_mod = nullptr;
    uint32_t file_mod_idx = 0xFFFFFFFFu;
    uint32_t file_svc_fd = kern::Vma::kNoFd;
    size_t file_off = 0;
    if (is_file) {
        if (!process_of(t).fds.open(sqe.handle)) {
            return abi::kErrBadFd;
        }
        if (process_of(t).fds[sqe.handle].kind == FdKind::kBootElf) {
            const uint32_t mi = process_of(t).fds[sqe.handle].server_fid;
            if (mi >= g_boot->module_count) return abi::kErrBadFd;
            file_mod = &g_boot->modules[mi];
            file_mod_idx = mi;
            file_off = static_cast<size_t>(sqe.aux[1]);
        } else if (use_vma && !flat && process_of(t).fds[sqe.handle].kind == FdKind::kService) {
            file_svc_fd = sqe.handle;
            file_off = static_cast<size_t>(sqe.aux[1]);
        } else {
            return abi::kErrBadFd;
        }
    }
    const uint32_t page_shift = static_cast<uint32_t>(__builtin_ctz(page_sz));
    const uint64_t num_pages64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) >> page_shift;
    const uint64_t map_bytes64 = num_pages64 << page_shift;
    const uint64_t reserve_bytes64 = map_bytes64 + (is_guard ? page_sz : 0ULL);
    if (num_pages64 == 0 || reserve_bytes64 < map_bytes64 || reserve_bytes64 > g_boot->user_vsize) {
        return abi::kErrInval;
    }
    const size_t num_pages = static_cast<size_t>(num_pages64);
    if (is_lazy && (t->caps & kCapSuper) == 0 && t->uid != 0) {
        const uint64_t ram_cap = g_pmm.total_usable_bytes() * 4ULL;
        const uint64_t max_lazy = ram_cap > (256ULL << 20) ? ram_cap : (256ULL << 20);
        if (reserve_bytes64 > max_lazy) return abi::kErrNoMem;
    }
    if (!is_lazy && !may_take(t, num_pages)) return abi::kErrNoMem;
    // Nothing is swapped out during the call: what does not fit yet comes with the first touch of each page.
    if (use_vma && !is_shared && !flat && num_pages > g_pmm.free_for_programs() && swap_free_slots() != 0 && swap_may_wait(process_of(t))) is_lazy = true;
    const size_t reserve_pages = num_pages + (is_guard ? 1u : 0u);
    const size_t map_bytes = static_cast<size_t>(map_bytes64);
    const size_t reserve_bytes = static_cast<size_t>(reserve_bytes64);
    // Reserve top 16 pages for stack growth + 1 unmapped guard page below it.
    const hal::VirtAddr guard_limit = user_mmap_limit();
    hal::VirtAddr base_va = static_cast<hal::VirtAddr>(sqe.addr);
    Task& m = process_of(t);
    if (flat) { // the frames decide
        if (base_va != 0) return abi::kErrInval;
    } else if (base_va == 0) {
        const hal::VirtAddr lo = m.vm.mmap_base ? m.vm.mmap_base : default_mmap_base();
        if (!find_free_va_range(t, lo, reserve_bytes, guard_limit, &base_va)) {
            return abi::kErrNoMem;
        }
    } else {
        if ((base_va & (page_sz - 1u)) != 0 ||
            base_va < g_boot->user_vbase ||
            base_va + reserve_bytes < base_va ||
            base_va + reserve_bytes > guard_limit) {
            return abi::kErrInval;
        }
        if (use_vma && vma_range_overlaps(t, base_va, base_va + reserve_bytes)) {
            return abi::kErrInval;
        }
        if (task_va_range_busy(t, base_va, reserve_pages)) {
            return abi::kErrExists;
        }
    }

    if (is_shared && file_svc_fd != Vma::kNoFd) {
        const auto& fd = m.fds[file_svc_fd];
        const auto* svc = service_of(fd);
        if (!svc || !svc->maps || !fd.server_fid || is_guard || (map_flags & hal::kMapExec))
            return abi::kErrNotImpl;
        const bool write = map_flags & hal::kMapWrite;
        if (!(fd.flags & abi::kOpenRead) || (write && !(fd.flags & abi::kOpenWrite))) return abi::kErrPerm;
        if (sqe.aux[1] > UINT32_MAX || (file_off & (page_sz - 1)) || file_off + map_bytes64 > (1ull << 32) ||
            map_bytes64 > UINT32_MAX) return abi::kErrInval;
        t->pending_map = Vma{VmaKind::kMapped, static_cast<uint8_t>(map_flags | kPageFlagShared), 0,
                             fd.service_idx, static_cast<uint32_t>(file_off), svc->epoch, base_va,
                             static_cast<hal::VirtAddr>(base_va + map_bytes), write};
        t->pending_map_choose_va = (sqe.addr == 0);
        return send_meta_op(t, fd.service_idx, abi::OpCode::kMap, static_cast<uint32_t>(file_off) | (write ? 1u : 0u),
                            nullptr, 0, fd.server_fid, should_resched, static_cast<uint32_t>(map_bytes));
    }
    if (use_vma) {
        uint8_t vflags = static_cast<uint8_t>(map_flags);
        if (is_shared) vflags |= kPageFlagShared;
        if (is_lazy)   vflags |= kPageFlagLazy;
        {
            kern::SpinLockGuard mm_guard(m.mm_lock);
            // Reserve the list slot under mm_lock so try_fast_anon_fault never sees freed VMA storage.
            if (!m.vm.vmas.reserve(m.vm.vmas.size() + 1u)) return abi::kErrNoMem;
            // With flat memory the frames come first, as one run, and their address is the mapping's
            if (flat && (base_va = static_cast<hal::VirtAddr>(g_pmm.alloc_contiguous(num_pages, kern::PageUse::kUser))) == 0) return abi::kErrNoMem;
            const auto roll_back = [&](size_t mapped_pages) {
                UnmappedPages gone{t->aspace};
                gone.take(base_va, base_va + mapped_pages * page_sz);
                gone.flush();
            };
            if (!is_lazy) {
                for (size_t i = 0; i < num_pages;) {
                    const hal::VirtAddr pva = base_va + i * page_sz;
                    if (g_hal->aspace_map_huge && !is_file && (map_flags & hal::kMapExec) == 0 &&
                        (pva & (kHugePageSize - 1u)) == 0 && num_pages - i >= kHugePages && g_pmm.can_spare(kHugePages * 32u)) {
                        const hal::PhysAddr hpa = g_pmm.alloc_aligned(kHugePages, kern::PageUse::kUser);
                        if (hpa != 0) {
                            g_hal->phys_zero(hpa, kHugePageSize);
                            if (g_hal->aspace_map_huge(t->aspace, pva, hpa, map_flags)) {
                                ++g_thp_faults;
                                i += kHugePages;
                                continue;
                            }
                            g_pmm.free_contiguous(hpa, kHugePages);
                        }
                    }
                    hal::PhysAddr pa = flat ? pva : g_pmm.alloc_page(kern::PageUse::kUser);
                    if (pa == 0 && swap_try_reclaim_one(&m)) pa = g_pmm.alloc_page(kern::PageUse::kUser);
                    if (pa == 0) {
                        roll_back(i);
                        return abi::kErrNoMem;
                    }
                    g_hal->phys_zero(pa, page_sz);
                    if (file_mod != nullptr) {
                        const size_t off = file_off + i * page_sz;
                        if (off < file_mod->size) {
                            size_t copy_n = file_mod->size - off;
                            if (copy_n > page_sz) copy_n = page_sz;
                            g_hal->phys_write(pa, file_mod->data + off, copy_n);
                        }
                    }
                    if (!map_filled_page(t->aspace, pva, pa, map_flags)) {
                        for (size_t k = i; k < (flat ? num_pages : i + 1u); ++k) g_pmm.free_page(pa + static_cast<hal::PhysAddr>(k - i) * page_sz);
                        roll_back(i);
                        return abi::kErrNoMem;
                    }
                    ++i;
                }
            }
            Vma new_vma{is_file ? VmaKind::kFile : VmaKind::kAnon, vflags, static_cast<uint8_t>(is_guard ? 1u : 0u),
                        file_svc_fd, static_cast<uint32_t>(file_off), file_mod_idx, base_va,
                        static_cast<hal::VirtAddr>(base_va + map_bytes)};
            if (!is_lazy) new_vma.note_mapped(base_va, static_cast<hal::VirtAddr>(base_va + map_bytes));
            Vma* const inserted = m.vm.insert(new_vma, page_sz);
            if (!inserted) {
                if (!is_lazy) roll_back(num_pages);
                return abi::kErrNoMem;
            }
            m.vm.merge_around(static_cast<size_t>(inserted - m.vm.vmas.begin()));
        }
        if (!is_lazy) swap_maybe_reclaim();
    } else {
        kern::PageArray& owned = m.owned;
        if (!owned.reserve(g_pmm, owned.size() + num_pages)) {
            return abi::kErrNoMem;
        }
        kern::SpinLockGuard mm_guard(m.mm_lock);
        const size_t base_owned = owned.size();
        auto rollback_owned = [&](size_t count) {
            for (size_t j = 0; j < count; ++j) {
                const size_t idx = base_owned + j;
                if (owned[idx].pa != 0) {
                    g_hal->aspace_map_page(t->aspace, owned[idx].va, 0, 0);
                }
            }
            if (count != 0) tlb_shootdown_broadcast(t->aspace);
            for (size_t j = 0; j < count; ++j) {
                const size_t idx = base_owned + j;
                if (owned[idx].pa != 0) {
                    g_pmm.free_page(owned[idx].pa);
                }
            }
            owned.truncate(base_owned);
        };
        for (size_t i = 0; i < num_pages; ++i) {
            if (is_lazy) {
                owned.push(g_pmm, 0, base_va + i * page_sz, static_cast<uint8_t>(map_flags | kPageFlagLazy));
                continue;
            }
            const hal::PhysAddr pa = g_pmm.alloc_page(kern::PageUse::kUser);
            if (pa == 0) {
                rollback_owned(i);
                return abi::kErrNoMem;
            }
            g_hal->phys_zero(pa, page_sz);
            if (file_mod != nullptr) {
                const size_t off = file_off + i * page_sz;
                if (off < file_mod->size) {
                    size_t copy_n = file_mod->size - off;
                    if (copy_n > page_sz) copy_n = page_sz;
                    g_hal->phys_write(pa, file_mod->data + off, copy_n);
                }
            }
            if (!map_filled_page(t->aspace, base_va + i * page_sz, pa, map_flags)) {
                g_pmm.free_page(pa);
                rollback_owned(i);
                return abi::kErrInval;
            }
            owned.push(g_pmm, pa, base_va + i * page_sz,
                       static_cast<uint8_t>(map_flags | (is_shared ? kPageFlagShared : 0u)));
        }
    }
    if (sqe.aux[0] != 0) {
        const uint64_t va64 = static_cast<uint64_t>(base_va);
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &va64, sizeof(va64))) {
            return abi::kErrPerm;
        }
    }
    return abi::kErrOk;
}

int32_t handle_unmap(Task* t, const abi::Sqe& sqe) {
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.len == 0 || (sqe.addr & (page_sz - 1u)) != 0) {
        return abi::kErrInval;
    }
    const uint64_t aligned_len64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    if (aligned_len64 == 0 || aligned_len64 > g_boot->user_vsize) {
        return abi::kErrInval;
    }
    const hal::VirtAddr start_va = static_cast<hal::VirtAddr>(sqe.addr);
    const size_t aligned_len = static_cast<size_t>(aligned_len64);
    if (start_va + aligned_len < start_va) {
        return abi::kErrInval;
    }
    const hal::VirtAddr end_va = start_va + aligned_len;
    Task& m = process_of(t);
    invalidate_pinned_rings(m, start_va, end_va);
    UnmappedPages gone{t->aspace, false, m.threads == 0};
    size_t freed = 0;
    if (g_hal->aspace_query_page != nullptr) {
        kern::SpinLockGuard mm_guard(m.mm_lock);
        swap_drop_range(m, start_va, end_va);
        kern::Vec<Vma>& vmas = m.vm.vmas;
        size_t i = m.vm.first_end_above(start_va);
        while (i < vmas.size() && vmas[i].start < end_va) {
            const Vma v = vmas[i];
            const hal::VirtAddr lo = (start_va > v.start) ? start_va : v.start;
            const hal::VirtAddr hi = (end_va < v.end) ? end_va : v.end;
            if (lo > v.start && hi < v.end) {
                // Split around the hole [lo, hi): the right part keeps the guard page.
                Vma right = v;
                right.start = hi;
                right.clamp_mapped();
                if (right.kind == VmaKind::kFile || right.kind == VmaKind::kMapped) {
                    right.file_off += static_cast<uint32_t>(hi - v.start);
                }
                if (!vmas.insert(i + 1u, right)) {
                    gone.finish();
                    return abi::kErrNoMem;
                }
                vmas[i].end = lo;
                vmas[i].has_guard = 0;
                vmas[i].clamp_mapped();
            }
            const hal::VirtAddr scan_lo = v.has_mapped() ? (lo > v.mapped_lo ? lo : v.mapped_lo) : hi;
            const hal::VirtAddr scan_hi = v.has_mapped() ? (hi < v.mapped_hi ? hi : v.mapped_hi) : lo;
            const size_t before = gone.taken;
            if (!gone.take(scan_lo, scan_hi)) {
                gone.finish();
                return abi::kErrNoMem;
            }
            freed += static_cast<size_t>((hi - lo) / page_sz);
            if (v.kind == VmaKind::kMapped && gone.taken != before) {
                gone.flush();
                file_pages_released(v);
            }
            if (lo == v.start && hi == v.end) {
                vmas.erase(i);
                continue;
            }
            if (lo == v.start) {
                if (v.kind == VmaKind::kFile || v.kind == VmaKind::kMapped) {
                    vmas[i].file_off += static_cast<uint32_t>(hi - v.start);
                }
                vmas[i].start = hi;
                vmas[i].clamp_mapped();
            } else if (hi == v.end) {
                vmas[i].end = lo;
                vmas[i].has_guard = 0;
                vmas[i].clamp_mapped();
            }
            ++i;
        }
    } else {
        swap_drop_range(m, start_va, end_va);
    }
    kern::PageArray& owned = m.owned;
    {
        kern::SpinLockGuard mm_guard(m.mm_lock);
        size_t kept = 0;
        for (size_t i = 0; i < owned.size(); ++i) {
            const kern::PageEntry e = owned[i];
            const bool is_lazy = (e.pa == 0 && (e.flags & kPageFlagLazy) != 0);
            if ((e.pa != 0 || is_lazy) && e.va >= start_va && e.va < end_va) {
                if (e.pa != 0) {
                    g_hal->aspace_map_page(t->aspace, e.va, 0, 0);
                    gone.add(e.pa);
                }
                ++freed;
                continue;
            }
            if (e.pa != 0 || e.va != 0) owned[kept++] = e;
        }
        owned.truncate(kept);
    }
    if (freed == 0) return abi::kErrInval;
    gone.finish();
    return abi::kErrOk;
}

static void flush_protect_tlb(const Task& m, hal::AspaceId aspace) {
    // Single-threaded process: no other CPU can have this address space loaded, so flush only the local TLB.
    if (m.threads == 0) {
        if (g_hal && g_hal->tlb_flush_cpu) g_hal->tlb_flush_cpu();
        return;
    }
    tlb_shootdown_broadcast(aspace);
}

int32_t handle_protect(Task* t, const abi::Sqe& sqe) {
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.len == 0 || (sqe.addr & (page_sz - 1u)) != 0) {
        return abi::kErrInval;
    }
    if ((sqe.op_flags & abi::kProtWrite) && (sqe.op_flags & abi::kProtExec)) {
        return abi::kErrPerm;
    }
    uint32_t map_flags = 0;
    if (sqe.op_flags & abi::kProtRead)  map_flags |= hal::kMapRead;
    if (sqe.op_flags & abi::kProtWrite) map_flags |= hal::kMapWrite;
    if (sqe.op_flags & abi::kProtExec)  map_flags |= hal::kMapExec;
    const uint64_t aligned_len64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    if (aligned_len64 == 0 || aligned_len64 > g_boot->user_vsize) {
        return abi::kErrInval;
    }
    const size_t aligned_len = static_cast<size_t>(aligned_len64);
    const hal::VirtAddr start_va = static_cast<hal::VirtAddr>(sqe.addr);
    if (start_va + aligned_len < start_va) {
        return abi::kErrInval;
    }
    const hal::VirtAddr end_va = start_va + aligned_len;
    Task& m = process_of(t);
    for (size_t i = m.vm.first_end_above(start_va); i < m.vm.vmas.size() && m.vm.vmas[i].start < end_va; ++i) {
        const auto& v = m.vm.vmas[i];
        if (v.kind == VmaKind::kMapped && ((map_flags & hal::kMapExec) ||
            ((map_flags & hal::kMapWrite) && !v.writable_file))) return abi::kErrPerm;
    }
    if (map_flags == 0 && !g_hal->prot_none_supported && !g_hal->aspace_query_page) {
        return abi::kErrInval;
    }
    invalidate_pinned_rings(m, start_va, end_va);
    size_t updated = 0;
    if (g_hal->aspace_query_page != nullptr) {
        kern::SpinLockGuard mm_guard(m.mm_lock);
        if (map_flags == 0 && !g_hal->prot_none_supported) { // without HAL PROT_NONE only untouched pages can become inaccessible
            for (hal::VirtAddr va = start_va; va < end_va; va += page_sz) {
                const kern::Vma* v = m.vm.find(va);
                hal::PhysAddr pa = 0;
                if (!v || (v->flags & kPageFlagLazy) == 0 ||
                    (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0)) return abi::kErrInval;
            }
        }
        __atomic_fetch_add(&m.page_changes, 1u, __ATOMIC_RELAXED);
        kern::Vec<Vma>& vmas = m.vm.vmas;
        size_t i = m.vm.first_end_above(start_va);
        const uint32_t eff_map_flags = map_flags == 0 ? hal::kMapProtNone : map_flags;
        while (i < vmas.size() && vmas[i].start < end_va) {
            // Split at the range boundaries so the new protection covers whole VMAs.
            const hal::VirtAddr cut = (vmas[i].start < start_va) ? start_va : (vmas[i].end > end_va ? end_va : 0);
            if (cut != 0) {
                Vma right = vmas[i];
                right.start = cut;
                right.clamp_mapped();
                if (right.kind == VmaKind::kFile || right.kind == VmaKind::kMapped) {
                    right.file_off += static_cast<uint32_t>(cut - vmas[i].start);
                }
                if (!vmas.insert(i + 1u, right)) {
                    if (updated > 0) flush_protect_tlb(m, t->aspace);
                    return abi::kErrNoMem;
                }
                vmas[i].end = cut;
                vmas[i].has_guard = 0;
                vmas[i].clamp_mapped();
                if (cut == start_va) {
                    ++i;
                    continue;
                }
            }
            Vma& v = vmas[i];
            const hal::VirtAddr lo = v.start, hi = v.end;
            const bool is_shared = (v.flags & kPageFlagShared) != 0;
            const bool is_cow = !is_shared && ((v.flags & kPageFlagCow) != 0);
            const uint32_t hw_flags = is_cow ? (eff_map_flags & ~hal::kMapWrite) : eff_map_flags;
            bool any_pg_cow = is_cow;
            const hal::VirtAddr scan_lo = v.has_mapped() ? (lo > v.mapped_lo ? lo : v.mapped_lo) : hi;
            const hal::VirtAddr scan_hi = v.has_mapped() ? (hi < v.mapped_hi ? hi : v.mapped_hi) : lo;
            if (scan_lo < scan_hi) {
                for (hal::VirtAddr va = scan_lo; va < scan_hi;) {
                    hal::PhysAddr pa = 0;
                    uint32_t cur_flags = 0;
                    if (g_hal->aspace_map_huge && (va & (kHugePageSize - 1u)) == 0 && scan_hi - va >= kHugePageSize &&
                        (eff_map_flags & hal::kMapExec) == 0 &&
                        g_hal->aspace_query_page(t->aspace, va, &pa, &cur_flags) && (cur_flags & hal::kMapHuge) != 0 && pa != 0) {
                        bool block_cow = is_cow;
                        if (!block_cow && !is_shared) {
                            for (size_t k = 0; k < kHugePages; ++k) {
                                if (shared_page(pa + static_cast<hal::PhysAddr>(k) * page_sz)) {
                                    block_cow = true;
                                    break;
                                }
                            }
                        }
                        if (block_cow) any_pg_cow = true;
                        const uint32_t pflags = block_cow ? (eff_map_flags & ~hal::kMapWrite) : hw_flags;
                        if (!g_hal->aspace_map_huge(t->aspace, va, pa, pflags)) {
                            if (updated > 0) flush_protect_tlb(m, t->aspace);
                            return abi::kErrInval;
                        }
                        updated += kHugePages;
                        va += kHugePageSize;
                        continue;
                    }
                    if (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0) {
                        const bool pg_cow = is_cow || (!is_shared && shared_page(pa));
                        if (pg_cow) any_pg_cow = true;
                        const uint32_t pflags = pg_cow ? (eff_map_flags & ~hal::kMapWrite) : hw_flags;
                        if (!map_filled_page(t->aspace, va, pa, pflags)) {
                            if (updated > 0) flush_protect_tlb(m, t->aspace);
                            return abi::kErrInval;
                        }
                    }
                    ++updated;
                    va += page_sz;
                }
            } else {
                updated += static_cast<size_t>((hi - lo) / page_sz);
            }
            uint8_t nf = static_cast<uint8_t>(map_flags);
            if (is_shared) nf |= kPageFlagShared;
            if (v.flags & kPageFlagLazy) nf |= kPageFlagLazy;
            if (any_pg_cow && (map_flags & hal::kMapWrite) != 0) nf |= kPageFlagCow;
            v.flags = nf;
            i = m.vm.merge_around(i) + 1u;
        }
    }
    if (g_hal->aspace_query_page == nullptr) {
        __atomic_fetch_add(&m.page_changes, 1u, __ATOMIC_RELAXED);
    }
    kern::PageArray& owned = m.owned;
    const uint32_t eff_owned_flags = (map_flags == 0 && g_hal->prot_none_supported) ? hal::kMapProtNone : map_flags;
    {
        kern::SpinLockGuard mm_guard(m.mm_lock);
        for (size_t i = 0; i < owned.size(); ++i) {
            if (owned[i].pa != 0 && owned[i].va >= start_va && owned[i].va < end_va) {
                const uint8_t cur_flags = owned[i].flags;
                const bool is_shared = (cur_flags & kPageFlagShared) != 0;
                const bool is_cow = !is_shared && (((cur_flags & kPageFlagCow) != 0) ||
                                                   shared_page(owned[i].pa));
                const uint32_t hw_flags = is_cow ? (eff_owned_flags & ~hal::kMapWrite) : eff_owned_flags;
                if (!map_filled_page(t->aspace, owned[i].va, owned[i].pa, hw_flags)) {
                    if (updated > 0) flush_protect_tlb(m, t->aspace);
                    return abi::kErrInval;
                }
                uint8_t new_flags = static_cast<uint8_t>(map_flags);
                if (is_shared) new_flags |= kPageFlagShared;
                if (is_cow && (map_flags & hal::kMapWrite) != 0) new_flags |= kPageFlagCow;
                owned[i].flags = new_flags;
                ++updated;
            }
        }
    }
    if (updated > 0) {
        flush_protect_tlb(m, t->aspace);
        return abi::kErrOk;
    }
    return abi::kErrInval;
}

int32_t handle_remap(Task* t, const abi::Sqe& sqe) {
    if (!g_hal->aspace_query_page || g_hal->flat_memory) return abi::kErrInval;
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.len == 0 || sqe.aux[0] == 0 || (sqe.addr & (page_sz - 1u)) != 0) return abi::kErrInval;
    const uint64_t old_bytes64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    const uint64_t new_bytes64 = (static_cast<uint64_t>(sqe.aux[0]) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    if (old_bytes64 == 0 || new_bytes64 == 0 || old_bytes64 > g_boot->user_vsize || new_bytes64 > g_boot->user_vsize) {
        return abi::kErrInval;
    }
    const size_t old_bytes = static_cast<size_t>(old_bytes64);
    const size_t new_bytes = static_cast<size_t>(new_bytes64);

    const hal::VirtAddr old_va = static_cast<hal::VirtAddr>(sqe.addr);
    const hal::VirtAddr old_end = old_va + old_bytes;
    if (old_end < old_va) return abi::kErrInval;
    const CallPin out(t, static_cast<hal::VirtAddr>(sqe.aux[1]), sizeof(uint64_t));
    if (!out.ok()) return out.err();
    Task& proc = process_of(t);
    kern::VmMap& vm = proc.vm;
    hal::VirtAddr result_va = 0;
    {
        kern::SpinLockGuard mm_guard(proc.mm_lock);
        Vma* v = vm.find(old_va);
        if (!v || old_va < v->start || old_end > v->end) return abi::kErrInval;
        if (v->kind == VmaKind::kMapped) return abi::kErrNotImpl;
        // Isolate [old_va, old_end) if it was coalesced with adjacent VMAs.
        size_t vi = static_cast<size_t>(v - vm.vmas.begin());
        if (v->start < old_va) {
            Vma right = *v;
            right.start = old_va;
            right.clamp_mapped();
            if (right.kind == VmaKind::kFile) right.file_off += static_cast<uint32_t>(old_va - v->start);
            if (!vm.vmas.insert(vi + 1u, right)) return abi::kErrNoMem;
            vm.vmas[vi].end = old_va;
            vm.vmas[vi].has_guard = 0;
            vm.vmas[vi].clamp_mapped();
            ++vi;
        }
        if (vm.vmas[vi].end > old_end) {
            Vma tail = vm.vmas[vi];
            tail.start = old_end;
            tail.clamp_mapped();
            if (tail.kind == VmaKind::kFile) tail.file_off += static_cast<uint32_t>(old_end - vm.vmas[vi].start);
            if (!vm.vmas.insert(vi + 1u, tail)) return abi::kErrNoMem;
            vm.vmas[vi].end = old_end;
            vm.vmas[vi].has_guard = 0;
            vm.vmas[vi].clamp_mapped();
        }
        v = &vm.vmas[vi];
        // In-place shrink: free tail pages directly without moving the VMA
        if (new_bytes <= old_bytes) {
            if (new_bytes < old_bytes) {
                invalidate_pinned_rings(proc, old_va + new_bytes, old_va + old_bytes);
            }
            UnmappedPages gone{t->aspace};
            const hal::VirtAddr shrink_lo = v->has_mapped() ? ((old_va + new_bytes) > v->mapped_lo ? (old_va + new_bytes) : v->mapped_lo) : (old_va + old_bytes);
            const hal::VirtAddr shrink_hi = v->has_mapped() ? ((old_va + old_bytes) < v->mapped_hi ? (old_va + old_bytes) : v->mapped_hi) : (old_va + new_bytes);
            if (!gone.take(shrink_lo, shrink_hi)) {
                gone.finish();
                return abi::kErrNoMem;
            }
            v->end = old_va + new_bytes;
            v->clamp_mapped();
            swap_drop_range(proc, old_va + new_bytes, old_va + old_bytes);
            if (new_bytes < old_bytes) gone.finish();
            result_va = old_va;
        } else {
            if ((t->caps & kCapSuper) == 0 && t->uid != 0) {
                const uint64_t ram_cap = g_pmm.total_usable_bytes() * 4ULL;
                const uint64_t max_lazy = ram_cap > (256ULL << 20) ? ram_cap : (256ULL << 20);
                if (new_bytes64 > max_lazy) return abi::kErrNoMem;
            }
            const hal::VirtAddr guard_limit = user_mmap_limit();
            const size_t reserve_bytes = new_bytes + (v->has_guard ? page_sz : 0u);
            if (reserve_bytes < new_bytes) return abi::kErrInval;
            // Grow in place when the range behind the VMA (and its guard page) is free.
            const hal::VirtAddr tail = v->end + (v->has_guard ? page_sz : 0u);
            const hal::VirtAddr new_ext_end = old_va + reserve_bytes;
            hal::VirtAddr conflict_end = 0;
            if (new_ext_end > old_va && new_ext_end <= guard_limit &&
                !va_range_conflict(proc, tail, new_ext_end - tail, &conflict_end)) {
                v->end = old_va + new_bytes;
                v->flags |= kPageFlagLazy;
                vm.merge_around(vi);
                result_va = old_va;
            } else {
                // Otherwise relocate zero-copy to a fresh VA range (preserving all resident physical frames).
                hal::VirtAddr new_va = 0;
                if (!find_free_va_range(t, vm.mmap_base ? vm.mmap_base : default_mmap_base(), reserve_bytes, guard_limit, &new_va)) {
                    return abi::kErrNoMem;
                }
                const size_t scan_start = v->has_mapped() && v->mapped_lo > old_va ? static_cast<size_t>(v->mapped_lo - old_va) : 0u;
                const size_t scan_end = v->has_mapped() && v->mapped_hi < old_end ? static_cast<size_t>(v->mapped_hi - old_va) : (v->has_mapped() ? old_bytes : 0u);
                auto rollback_reloc = [&](size_t moved_bytes) {
                    for (size_t r = scan_start; r < moved_bytes;) {
                        const hal::VirtAddr rva = new_va + r;
                        hal::PhysAddr rpa = 0;
                        uint32_t rflags = 0;
                        if (g_hal->aspace_map_huge && (rva & (kHugePageSize - 1u)) == 0 && moved_bytes - r >= kHugePageSize &&
                            g_hal->aspace_query_page(t->aspace, rva, &rpa, &rflags) && (rflags & hal::kMapHuge) != 0 && rpa != 0) {
                            g_hal->aspace_map_huge(t->aspace, rva, 0, 0);
                            r += kHugePageSize;
                            continue;
                        }
                        if (g_hal->aspace_query_page(t->aspace, rva, &rpa, nullptr) && rpa != 0) {
                            g_hal->aspace_map_page(t->aspace, rva, 0, 0);
                        }
                        r += page_sz;
                    }
                };
                for (size_t off = scan_start; off < scan_end;) {
                    hal::PhysAddr pa = 0;
                    uint32_t hw_flags = 0;
                    if (g_hal->aspace_query_page(t->aspace, old_va + off, &pa, &hw_flags) && pa != 0) {
                        const uint32_t clean_flags = hw_flags & ~hal::kMapHuge;
                        if (g_hal->aspace_map_huge && (hw_flags & hal::kMapHuge) != 0 &&
                            ((old_va + off) & (kHugePageSize - 1u)) == 0 && ((new_va + off) & (kHugePageSize - 1u)) == 0 &&
                            scan_end - off >= kHugePageSize) {
                            if (!g_hal->aspace_map_huge(t->aspace, new_va + off, pa, clean_flags)) {
                                rollback_reloc(off);
                                return abi::kErrNoMem;
                            }
                            off += kHugePageSize;
                            continue;
                        }
                        if (!g_hal->aspace_map_page(t->aspace, new_va + off, pa, clean_flags)) {
                            rollback_reloc(off);
                            return abi::kErrNoMem;
                        }
                    }
                    off += page_sz;
                }
                if (!proc.vm.swaps.empty() && !proc.vm.swaps.reserve(proc.vm.swaps.size() + 1u)) {
                    rollback_reloc(scan_end);
                    return abi::kErrNoMem;
                }
                invalidate_pinned_rings(proc, old_va, old_va + old_bytes);
                for (size_t off = scan_start; off < scan_end;) {
                    hal::PhysAddr pa = 0;
                    uint32_t hw_flags = 0;
                    if (g_hal->aspace_map_huge && ((old_va + off) & (kHugePageSize - 1u)) == 0 && scan_end - off >= kHugePageSize &&
                        g_hal->aspace_query_page(t->aspace, old_va + off, &pa, &hw_flags) && (hw_flags & hal::kMapHuge) != 0) {
                        g_hal->aspace_map_huge(t->aspace, old_va + off, 0, 0);
                        off += kHugePageSize;
                        continue;
                    }
                    if (!g_hal->aspace_map_page(t->aspace, old_va + off, 0, 0)) {
                        // Restore already-unmapped old_va pages from new_va before rolling back new_va.
                        for (size_t roff = scan_start; roff < off;) {
                            hal::PhysAddr rpa = 0;
                            uint32_t rflags = 0;
                            if (g_hal->aspace_query_page(t->aspace, new_va + roff, &rpa, &rflags) && rpa != 0) {
                                const uint32_t cf = rflags & (hal::kMapRead | hal::kMapWrite | hal::kMapExec | hal::kMapProtNone);
                                if (g_hal->aspace_map_huge && ((old_va + roff) & (kHugePageSize - 1u)) == 0 &&
                                    off - roff >= kHugePageSize && (rflags & hal::kMapHuge) != 0) {
                                    (void)g_hal->aspace_map_huge(t->aspace, old_va + roff, rpa, cf);
                                    roff += kHugePageSize;
                                    continue;
                                }
                                (void)g_hal->aspace_map_page(t->aspace, old_va + roff, rpa, cf);
                            }
                            roff += page_sz;
                        }
                        rollback_reloc(scan_end);
                        return abi::kErrNoMem;
                    }
                    off += page_sz;
                }
                // Re-insert at the new position to keep the list sorted; erasing first frees the slot.
                Vma moved = *v;
                vm.vmas.erase(vi);
                if (moved.has_mapped()) {
                    moved.mapped_lo = new_va + (moved.mapped_lo - old_va);
                    moved.mapped_hi = new_va + (moved.mapped_hi - old_va);
                }
                moved.start = new_va;
                moved.end   = new_va + new_bytes;
                moved.flags |= kPageFlagLazy; // Grown tail pages fault in on demand
                if (Vma* ins = vm.insert(moved, page_sz)) vm.merge_around(static_cast<size_t>(ins - vm.vmas.begin()));
                swap_remap_range(proc, old_va, new_va, old_bytes, new_bytes);
                tlb_shootdown_broadcast(t->aspace);
                result_va = new_va;
            }
        }
    }
    if (sqe.aux[1] != 0) {
        const uint64_t va64 = static_cast<uint64_t>(result_va);
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &va64, sizeof(va64))) return abi::kErrPerm;
    }
    return abi::kErrOk;
}

int32_t handle_advise(Task* t, const abi::Sqe& sqe, bool* should_resched) {
    if (t->pending_ipc_done && t->pending_ipc_op == sqe.opcode) {
        t->pending_ipc_done = false;
        t->pending_ipc_op = 0;
        return t->pending_ipc_status;
    }
    if (!g_hal->aspace_query_page || g_hal->flat_memory) return abi::kErrOk;
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.op_flags == abi::kAdvCacheFlush) {
        if (t->uid != 0 && (t->caps & (kCapSuper | abi::kCapHwCtl | kCapConsole | kCapBlk | kCapNet)) == 0 &&
            !task_owns_pci_dev(t->pid)) return abi::kErrPerm;
        if (!g_hal->cache_clean) return abi::kErrNotImpl;
        if (sqe.len == 0) return abi::kErrInval;
        const uint64_t ubase = static_cast<uint64_t>(g_boot->user_vbase);
        const uint64_t uend = ubase + static_cast<uint64_t>(g_boot->user_vsize);
        const uint64_t s64 = sqe.addr;
        const uint64_t e64 = s64 + static_cast<uint64_t>(sqe.len);
        if (e64 < s64 || s64 < ubase || e64 > uend) return abi::kErrInval;
        const hal::VirtAddr start_va = static_cast<hal::VirtAddr>(s64);
        const hal::VirtAddr end_va = static_cast<hal::VirtAddr>(e64);
        hal::VirtAddr page = start_va & ~static_cast<hal::VirtAddr>(page_sz - 1u);
        Task& leader = process_of(t);
        while (page < end_va) {
            hal::PhysAddr pa = 0;
            uint32_t qflags = 0;
            hal::VirtAddr run_va = page;
            hal::PhysAddr run_pa = 0;
            hal::VirtAddr next = page + page_sz;
            {
                kern::SpinLockGuard mm_guard(leader.mm_lock);
                if (!g_hal->aspace_query_page(t->aspace, page, &pa, &qflags) || pa == 0) return abi::kErrNoEnt;
                if ((qflags & (hal::kMapDevice | hal::kMapProtNone)) != 0) return abi::kErrPerm;
                run_pa = pa;
                hal::PhysAddr next_pa = pa + page_sz;
                while (next < end_va) {
                    hal::PhysAddr npa = 0;
                    uint32_t nflags = 0;
                    if (!g_hal->aspace_query_page(t->aspace, next, &npa, &nflags) || npa == 0) return abi::kErrNoEnt;
                    if ((nflags & (hal::kMapDevice | hal::kMapProtNone)) != 0) return abi::kErrPerm;
                    if (npa != next_pa) break;
                    next += page_sz;
                    next_pa += page_sz;
                }
            }
            const hal::VirtAddr lo = run_va < start_va ? start_va : run_va;
            const hal::VirtAddr hi = next > end_va ? end_va : next;
            const hal::PhysAddr flush_pa = run_pa + (lo - run_va);
            const uint64_t flush_len = static_cast<uint64_t>(hi - lo);
            const uint64_t fb_alias = g_boot->fb_uncached_phys;
            const uint64_t fb_span = fb_alias ? ((static_cast<uint64_t>(g_boot->fb_pitch) * g_boot->fb_height + page_sz - 1u) &
                                                 ~(static_cast<uint64_t>(page_sz) - 1u)) : 0;
            const bool fb_uncached = fb_alias != 0 && flush_pa >= fb_alias && flush_pa + flush_len <= fb_alias + fb_span;
            const bool ram_uncached = g_boot->uncached_ram_size != 0 &&
                flush_pa >= g_boot->uncached_ram_base &&
                flush_pa + flush_len <= g_boot->uncached_ram_base + g_boot->uncached_ram_size;
            if (!fb_uncached && !ram_uncached) {
                g_hal->cache_clean(flush_pa, static_cast<size_t>(flush_len));
            }
            page = next;
        }
        cache_wb_other_cpus();
        return abi::kErrOk;
    }
    if (sqe.len == 0 || (sqe.addr & (page_sz - 1u)) != 0) return abi::kErrInval;
    const uint64_t aligned_len64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    if (aligned_len64 == 0 || aligned_len64 > g_boot->user_vsize) return abi::kErrInval;
    const hal::VirtAddr start_va = static_cast<hal::VirtAddr>(sqe.addr);
    const size_t aligned_len = static_cast<size_t>(aligned_len64);
    if (start_va + aligned_len < start_va) return abi::kErrInval;
    const hal::VirtAddr end_va = start_va + aligned_len;
    kern::VmMap& vm = process_of(t).vm;

    if (sqe.op_flags == abi::kAdvDontNeed) {
        Task& proc = process_of(t);
        invalidate_pinned_rings(proc, start_va, end_va);
        UnmappedPages gone{t->aspace};
        {
            kern::SpinLockGuard mm_guard(proc.mm_lock);
            for (size_t i = vm.first_end_above(start_va); i < vm.vmas.size() && vm.vmas[i].start < end_va; ++i) {
                Vma& v = vm.vmas[i];
                if (v.kind != VmaKind::kAnon || (v.flags & kPageFlagShared) != 0) continue;
                const hal::VirtAddr lo = (start_va > v.start) ? start_va : v.start;
                const hal::VirtAddr hi = (end_va < v.end) ? end_va : v.end;
                swap_drop_range(proc, lo, hi);
                const hal::VirtAddr scan_lo = v.has_mapped() ? (lo > v.mapped_lo ? lo : v.mapped_lo) : hi;
                const hal::VirtAddr scan_hi = v.has_mapped() ? (hi < v.mapped_hi ? hi : v.mapped_hi) : lo;
                if (!gone.take(scan_lo, scan_hi)) {
                    gone.finish();
                    return abi::kErrNoMem;
                }
                v.flags |= kPageFlagLazy;
            }
        }
        gone.finish();
        for (const kern::ShmRef& r : vm.shms) {
            const hal::VirtAddr end = r.va + static_cast<hal::VirtAddr>(r.pages) * page_sz;
            const hal::VirtAddr lo = start_va > r.va ? start_va : r.va, hi = end_va < end ? end_va : end;
            if (r.va == 0 || lo >= hi) continue;
            if (const int32_t e = shm_give_back(t, r, (lo - r.va) / page_sz, (hi - lo) / page_sz); e != abi::kErrOk) return e;
        }
        return abi::kErrOk;
    }
    if (sqe.op_flags == abi::kAdvWillNeed) {
        Task& proc = process_of(t);
        kern::SpinLockGuard mm_guard(proc.mm_lock);
        for (size_t i = vm.first_end_above(start_va); i < vm.vmas.size() && vm.vmas[i].start < end_va; ++i) {
            Vma& v = vm.vmas[i];
            if (v.kind == VmaKind::kMapped) continue;
            if (v.kind == VmaKind::kFile && v.mod_idx >= g_boot->module_count) continue;
            const hal::VirtAddr lo = (start_va > v.start) ? start_va : v.start;
            const hal::VirtAddr hi = (end_va < v.end) ? end_va : v.end;
            const uint32_t mflags = static_cast<uint32_t>(v.flags & (hal::kMapRead | hal::kMapWrite | hal::kMapExec));
            if (mflags == 0) continue;
            for (hal::VirtAddr va = lo; va < hi; va += page_sz) {
                if (vm.swap_find(va) != 0) continue;
                if (!g_hal->aspace_query_page(t->aspace, va, nullptr, nullptr)) {
                    if (!may_take(t, 1u)) return abi::kErrNoMem;
                    const hal::PhysAddr pa = g_pmm.alloc_page(kern::PageUse::kUser);
                    if (pa == 0) return abi::kErrNoMem;
                    g_hal->phys_zero(pa, page_sz);
                    if (v.kind == VmaKind::kFile && v.mod_idx < g_boot->module_count) {
                        const hal::BootModule& m = g_boot->modules[v.mod_idx];
                        const size_t off = v.file_off + static_cast<size_t>(va - v.start);
                        if (off < m.size) {
                            size_t cn = m.size - off;
                            if (cn > page_sz) cn = page_sz;
                            g_hal->phys_write(pa, m.data + off, cn);
                        }
                    }
                    if (!map_filled_page(t->aspace, va, pa, mflags)) {
                        g_pmm.free_page(pa);
                        return abi::kErrNoMem;
                    }
                    v.note_mapped(va, va + page_sz);
                }
            }
        }
        return abi::kErrOk;
    }
    if (sqe.op_flags == abi::kAdvSync) {
        const Vma* mapped = nullptr;
        auto cursor = start_va;
        for (size_t i = vm.first_end_above(start_va); cursor < end_va; ++i) {
            if (i >= vm.vmas.size() || vm.vmas[i].start > cursor) return abi::kErrNoMem;
            const Vma& v = vm.vmas[i];
            cursor = v.end;
            if (v.kind != VmaKind::kMapped) continue;
            if (mapped && mapped->svc_fd != v.svc_fd) return abi::kErrNotImpl;
            if (v.svc_fd >= g_services.size()) return abi::kErrIo;
            const auto& svc = g_services[v.svc_fd];
            if (!svc.active || svc.epoch != v.mod_idx) return abi::kErrIo;
            mapped = &v;
        }
        if (!mapped) return 0;
        return send_meta_op(t, mapped->svc_fd, abi::OpCode::kAdvise, abi::kAdvSync, nullptr, 0, 0, should_resched);
    }
    return abi::kErrInval;
}

int32_t handle_thread_spawn(Task* parent, const abi::Sqe& sqe) {
    const hal::VirtAddr entry = static_cast<hal::VirtAddr>(sqe.addr);
    const hal::VirtAddr stack_top = static_cast<hal::VirtAddr>(sqe.aux[0]);
    const hal::Word arg0 = static_cast<hal::Word>(sqe.aux[1]);
    if (entry < g_boot->user_vbase || entry >= g_boot->user_vbase + g_boot->user_vsize ||
        stack_top < g_boot->user_vbase + 64 || stack_top > g_boot->user_vbase + g_boot->user_vsize ||
        (stack_top & 0xFu) != 0) {
        return abi::kErrInval;
    }
    if constexpr (sizeof(hal::Word) == 8) {
        if ((sqe.aux[2] >> 47) != 0u) return abi::kErrInval;
    }
    if (parent->ending) return abi::kErrAgain;
    if (!ready_call_sp(*parent, call_sp(stack_top))) return abi::kErrPerm;
    const size_t slot = free_task_slot();
    if (slot == kNoTask) return abi::kErrNoMem;
    const uint32_t id = new_task_id();
    if (sqe.offset != 0 && !copy_to_user(static_cast<hal::VirtAddr>(sqe.offset), &id, sizeof(id))) return abi::kErrPerm;

    Task& t = g_tasks[slot];
    t.aspace = parent->aspace;
    set_task_id(t, id);
    t.caps = parent->caps;
    t.uid = parent->uid;
    t.gid = parent->gid;
    t.exit_code = 0;
    t.stopped = parent->stopped;
    t.blocked_svc_idx = -1;
    t.blocked_req_id = 0;
    t.blocked_wait_tid = -1;
    t.blocked_irq = -1;
    t.blocked_pipe_idx = -1;
    t.blocked_space_svc1 = 0;
    t.blocked_pipe_dir = 0;
    t.blocked_needs_reply = false;
    t.blocked_deadline = 0;
    t.pending_ipc_done = false;
    t.pending_ipc_status = 0;
    t.pending_ipc_svc = 0;
    t.owned.clear(g_pmm);
    t.pinned_ring_va = 0;
    t.pinned_ring_ptr = nullptr;
    t.pinned_ring_pa = 0;
    t.ring_pin_busy = 0;
    release_task_strings(t);
    t.reserve_stdio = parent->reserve_stdio;
    t.pending_path_shm = 0;
    for (size_t i = 0; i < sizeof(t.name); ++i) t.name[i] = parent->name[i];
    t.vm.release();
    t.blocked_req_owner = 0;
    t.cpu_ticks = 0;
    t.user_ticks = 0;
    t.kern_ticks = 0;
    t.guest_ticks = 0;
    t.child_cpu_ticks = 0;
    t.syscalls = 0;
    t.switches = 0;
    t.nice = parent ? parent->nice : 0;
    t.rt_prio = 0;
    t.rt_cpu1 = 0;
    t.time_slice = slice_for(t);
    inherit_affinity(t, parent);
    t.running_on_cpu = -1;
    t.last_cpu = current_cpu();
    t.sleep_until = 0;
    t.alarm_at = 0;
    t.blocked_futex_va = 0;
    t.sleep_until = 0;
    t.alarm_at = 0;
    t.poll_until = 0;
    t.poll_interrupted = false;
    for (size_t s = 0; s < 32; ++s) t.sig_handlers[s] = 0;
    t.sig_stack_top = 0;
    t.pending_sig_mask = 0;
    t.in_signal = false;
    t.is_server = parent->is_server;
    t.no_swap = parent->no_swap;
    t.code_lo = t.code_hi = 0;
    t.fds.release();
    t.event_sets_owned = 0;
    join_process(t, process_of(parent));
    t.set_state(TaskState::kRunnable);

    g_hal->task_init_context(&t.ctx, entry, call_sp(stack_top), arg0);
    g_hal->ctx_set_tls(&t.ctx, static_cast<hal::Word>(sqe.aux[2]));
    if (t.caps & (abi::kCapConsole | abi::kCapBlk | abi::kCapNet)) {
        g_hal->task_grant_io(&t.ctx);
    }
    kick_idle_cpu_for(slot);
    return static_cast<int32_t>(t.id);
}

// Maps a page of a lazy or CoW SHM object, breaking CoW on write faults (or mapping a 2 MiB huge page when non-CoW).
static PageFault fault_shm_page(Task* t, const kern::ShmRef& r, hal::VirtAddr page_va, bool for_write) {
    constexpr size_t kAround = 16;
    const size_t page_sz = g_boot->page_size, page = static_cast<size_t>(page_va - r.va) / page_sz;
    bool is_lazy = false, is_cow = false, is_sealed = false;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        const ShmObject* o = shm_obj_locked(r.id);
        if (!o || (!o->lazy && !o->cow)) return PageFault::kRefused;
        is_lazy = o->lazy;
        is_cow = o->cow;
        is_sealed = o->sealed;
    }
    if (is_sealed && for_write) return PageFault::kRefused;

    hal::PhysAddr cur_pa = 0;
    uint32_t cur_flags = 0;
    {
        kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
        if (!g_hal->aspace_query_page(t->aspace, page_va, &cur_pa, &cur_flags)) cur_pa = 0;
    }
    if (cur_pa != 0) {
        if (!is_cow || is_sealed || (cur_flags & (hal::kMapWrite | hal::kMapProtNone)) != 0) return PageFault::kRefused;
        hal::PhysAddr priv_pa = 0;
        const int32_t rc = shm_cow_break(r.id, page, &priv_pa);
        if (rc < 0) return PageFault::kNoPage;
        if (rc == 0 || priv_pa == 0) return PageFault::kRefused;
        const uint32_t extra = cur_flags & (hal::kMapDevice | hal::kMapWriteCombine);
        {
            kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
            if (!remap_page(t->aspace, page_va, priv_pa, hal::kMapRead | hal::kMapWrite | extra)) return PageFault::kNoPage;
        }
        return PageFault::kResolved;
    }

    hal::PhysAddr pa = shm_page_pa(r.id, page);
    if (pa == 0) return PageFault::kNoPage;
    if (is_cow && for_write && g_pmm.ref_count(pa) > 1u) {
        const int32_t rc = shm_cow_break(r.id, page, &pa);
        if (rc < 0) return PageFault::kNoPage;
        if (rc == 0 || pa == 0) return PageFault::kRefused;
    }

    kern::SpinLockGuard mm_guard(process_of(t).mm_lock);
    hal::PhysAddr huge_pa = 0;
    hal::VirtAddr va_block = 0;
    if (!is_cow && is_lazy) {
        kern::SpinLockGuard sg(g_shm_lock);
        const ShmObject* o = shm_obj_locked(r.id);
        if (!o) return PageFault::kRefused;
        if (g_hal->aspace_map_huge != nullptr && page_sz * kHugePages == kHugePageSize) {
            va_block = page_va & ~static_cast<hal::VirtAddr>(kHugePageSize - 1u);
            const hal::VirtAddr va_end = va_block + kHugePageSize;
            const hal::VirtAddr r_end = r.va + static_cast<hal::VirtAddr>(r.pages) * page_sz;
            if (va_block >= r.va && va_end > va_block && va_end <= r_end) {
                const size_t block = static_cast<size_t>(va_block - r.va) / page_sz;
                if ((block & (kShmBlock - 1u)) == 0 && block + kHugePages <= r.pages && block + kHugePages <= o->npages) {
                    const hal::PhysAddr base = o->page(block);
                    if (base != 0 && (base & (kHugePageSize - 1u)) == 0) {
                        bool contiguous = true;
                        for (size_t i = 1; i < kHugePages; ++i) {
                            if (o->page(block + i) != base + static_cast<hal::PhysAddr>(i) * page_sz) {
                                contiguous = false;
                                break;
                            }
                        }
                        if (contiguous) huge_pa = base;
                    }
                }
            }
        }
    }
    if (huge_pa != 0 &&
        g_hal->aspace_map_huge(t->aspace, va_block, 0, hal::kMapRead | hal::kMapWrite) &&
        g_hal->aspace_map_huge(t->aspace, va_block, huge_pa, hal::kMapRead | hal::kMapWrite)) {
        __atomic_fetch_add(&g_demand_faults, 1u, __ATOMIC_RELAXED);
        ++g_thp_faults;
        return PageFault::kResolved;
    }
    kern::SpinLockGuard sg(g_shm_lock);
    const ShmObject* o = shm_obj_locked(r.id);
    if (!o) return PageFault::kRefused;
    const size_t first = page & ~(kAround - 1u);
    for (size_t p = first; p < first + kAround && p < r.pages; ++p) {
        const hal::VirtAddr va = r.va + static_cast<hal::VirtAddr>(p) * page_sz;
        const hal::PhysAddr ppa = o->page(p);
        if (ppa == 0 || g_hal->aspace_query_page(t->aspace, va, nullptr, nullptr)) continue;
        const uint32_t mflags = (is_cow && g_pmm.ref_count(ppa) > 1u)
            ? hal::kMapRead : (hal::kMapRead | hal::kMapWrite);
        if (!g_hal->aspace_map_page(t->aspace, va, ppa, mflags) && p == page) return PageFault::kNoPage;
    }
    __atomic_fetch_add(&g_demand_faults, 1u, __ATOMIC_RELAXED);
    return PageFault::kResolved;
}

static bool thp_can_spare() {
    // Require ample free RAM (>= 64 MiB above touch_reserve) before allocating 2 MiB THPs
    // so small-RAM or swap-pressured systems avoid 512x sparse-heap bloat and split pressure.
    return g_pmm.can_spare(kHugePages * 32u);
}

// A page for memory that a program has already. The program that uses up the memory ends, or waits while swapping frees
// pages, not a server that runs next; it takes from the reserve only when swapping has nothing to free.
static hal::PhysAddr touch_page(const Task* t, Task* locked_mm = nullptr) {
    const Task& p = process_of(t);
    if (!g_pmm.can_touch() && !p.is_server && (p.caps & kCapServer) == 0 && !is_small(t, 1) &&
        (swap_free_slots() == 0 || swap_out_running() || swap_try_reclaim_one(locked_mm))) return 0;
    const hal::PhysAddr pa = g_pmm.alloc_page(kern::PageUse::kUser);
    return pa == 0 && swap_try_reclaim_one(locked_mm) ? g_pmm.alloc_page(kern::PageUse::kUser) : pa;
}

// Zeroes a huge page without any lock for the fault that follows on this CPU, still answering the other CPUs.
static void prepare_huge_page(hal::CpuId cpu) {
    constexpr size_t kPart = kHugePageSize / 32u;
    const hal::PhysAddr pa = g_pmm.alloc_aligned(kHugePages, kern::PageUse::kUser);
    for (size_t at = 0; pa != 0 && at < kHugePageSize; at += kPart) {
        g_hal->phys_zero(pa + at, kPart);
        service_pending_tlb_shootdown(cpu);
    }
    g_per_cpu[cpu].huge_ready = pa;
}

static hal::PhysAddr take_huge_page() {
    hal::PhysAddr& ready = g_per_cpu[current_cpu()].huge_ready;
    hal::PhysAddr pa = ready;
    ready = 0;
    if (pa == 0 && (pa = g_pmm.alloc_aligned(kHugePages, kern::PageUse::kUser)) != 0) g_hal->phys_zero(pa, kHugePageSize);
    return pa;
}

HugeReadyGuard::~HugeReadyGuard() { // the fault was resolved in another way
    hal::PhysAddr& ready = g_per_cpu[current_cpu()].huge_ready;
    if (ready != 0) g_pmm.free_contiguous(ready, kHugePages);
    ready = 0;
}

// A copy by the kernel cannot wait for swapping: it takes from the reserve for that.
// Lock-free-of-g_kern_lock fast path for demand-zero anonymous page faults.
// Serializes only on the faulting process's per-address-space mm_lock and uses per-CPU PMM magazines.
bool try_fast_anon_fault(hal::CpuId cpu, hal::VirtAddr page_va) {
    if (!g_hal || !g_boot || !g_hal->aspace_query_page || !g_hal->aspace_map_page) return false;
    if (__atomic_load_n(&g_s3_quiesce, __ATOMIC_ACQUIRE) != 0u) return false;
    if (cpu >= g_cpu_limit) return false;
    const size_t idx = __atomic_load_n(&g_per_cpu[cpu].current_idx, __ATOMIC_ACQUIRE);
    if (idx >= kNoTask) return false;
    Task* t = &g_tasks[idx];
    if (__atomic_load_n(&t->ending, __ATOMIC_ACQUIRE) || t->swap_wait_err || t->swap_wait_nomem) return false;
    Task& leader = process_of(t);
    if (__atomic_load_n(&leader.exiting, __ATOMIC_ACQUIRE) || leader.debug != 0 ||
        leader.aspace == hal::kInvalidAspace) return false;
    if (!leader.mm_lock.try_lock()) return false;

    bool resolved = false, huge = false;
    const uint32_t page_sz = g_boot->page_size;
    if (!__atomic_load_n(&t->ending, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&leader.exiting, __ATOMIC_ACQUIRE) &&
        leader.debug == 0 && g_pmm.can_spare(8u)) {
        const size_t vi = leader.vm.first_extent_above(page_va, page_sz);
        if (vi < leader.vm.vmas.size() && leader.vm.vmas[vi].start <= page_va) {
            const Vma& v = leader.vm.vmas[vi];
            const uint32_t orig_flags = static_cast<uint32_t>(v.flags & (hal::kMapRead | hal::kMapWrite | hal::kMapExec));
            const hal::VirtAddr va2m = page_va & ~static_cast<hal::VirtAddr>(kHugePageSize - 1u);
            const hal::VirtAddr va2m_end = va2m + kHugePageSize;
            const bool thp_eligible = (g_hal->aspace_map_huge != nullptr &&
                                       va2m >= v.start && va2m_end <= v.end && va2m_end > va2m &&
                                       thp_can_spare());
            huge = thp_eligible && v.kind == VmaKind::kAnon && (v.flags & (kPageFlagCow | kPageFlagShared)) == 0 && orig_flags != 0 &&
                   (orig_flags & hal::kMapExec) == 0 && !leader.vm.has_swap_in(va2m, va2m_end) &&
                   g_hal->aspace_map_huge(leader.aspace, va2m, 0, orig_flags);
            if (!(v.has_guard && page_va == v.end) &&
                v.kind == VmaKind::kAnon &&
                (v.flags & kPageFlagLazy) != 0 &&
                (v.flags & (kPageFlagCow | kPageFlagShared)) == 0 &&
                orig_flags != 0 && (orig_flags & hal::kMapExec) == 0 &&
                !thp_eligible &&
                leader.vm.swap_find(page_va) == 0) {
                hal::PhysAddr exist_pa = 0;
                if (!g_hal->aspace_query_page(leader.aspace, page_va, &exist_pa, nullptr) || exist_pa == 0) {
                    const hal::PhysAddr new_pa = g_pmm.alloc_page(kern::PageUse::kUser);
                    if (new_pa != 0) {
                        g_hal->phys_zero(new_pa, page_sz);
                        if (g_hal->aspace_map_page(leader.aspace, page_va, new_pa, orig_flags)) {
                            leader.vm.vmas[vi].note_mapped(page_va, page_va + page_sz);
                            __atomic_fetch_add(&leader.page_changes, 1u, __ATOMIC_RELAXED);
                            __atomic_fetch_add(&g_demand_faults, 1u, __ATOMIC_RELAXED);
                            __atomic_fetch_add(&g_fast_anon_faults, 1u, __ATOMIC_RELAXED);
                            if (page_va >= user_stack_low()) __atomic_fetch_add(&g_stack_grows, 1u, __ATOMIC_RELAXED);
                            resolved = true;
                        } else {
                            g_pmm.free_page(new_pa);
                        }
                    }
                }
            }
        }
    }
    leader.mm_lock.unlock();
    if (huge) prepare_huge_page(cpu); // the caller goes on with the kernel lock
    return resolved;
}

PageFault fault_user_page(Task* t, hal::VirtAddr page_va, bool for_write, bool can_wait) {
    if (g_hal->flat_memory) return PageFault::kRefused; // no page comes later
    const uint32_t page_sz = g_boot->page_size;
    Task& vt = process_of(t);
    // No page, or none for the page table: wait for swapping if it can free one, else the program ends
    const auto no_page = [&] { return can_wait && swap_should_throttle(t, true) ? PageFault::kSwapReclaim : PageFault::kNoPage; };
    // 1. VMA-backed demand paging (lazy anon, lazy stack, demand-paged file) & VMA CoW write faults.
    if (g_hal->aspace_query_page != nullptr) {
        kern::SpinLockGuard mm_guard(vt.mm_lock);
        const size_t vi = vt.vm.first_extent_above(page_va, page_sz);
        if (vi < vt.vm.vmas.size() && vt.vm.vmas[vi].start <= page_va) {
            Vma& v = vt.vm.vmas[vi];
            if (v.has_guard && page_va == v.end) return PageFault::kRefused; // Guard page: always trap!
            const uint32_t orig_flags = static_cast<uint32_t>(v.flags & (hal::kMapRead | hal::kMapWrite | hal::kMapExec));
            if (orig_flags == 0 || (for_write && (orig_flags & hal::kMapWrite) == 0)) return PageFault::kRefused;
            hal::PhysAddr old_pa = 0;
            uint32_t hw_flags = 0;
            if (g_hal->aspace_query_page(t->aspace, page_va, &old_pa, &hw_flags) && old_pa != 0) {
                if ((g_vdso_pa != 0 && old_pa == g_vdso_pa) || (g_vdso_va != 0 && page_va == g_vdso_va) ||
                    page_va >= g_boot->user_vbase + g_boot->user_vsize) return PageFault::kRefused;
                // Resident page: resolve CoW write fault if VMA is writable + CoW
                if ((v.flags & kPageFlagCow) != 0 && (orig_flags & hal::kMapWrite) != 0 &&
                    (hw_flags & hal::kMapWrite) == 0) {
                    if (g_pmm.ref_count(old_pa) <= 1) {
                        g_hal->aspace_map_page(t->aspace, page_va, old_pa, orig_flags);
                        ++g_cow_faults;
                        return PageFault::kResolved;
                    }
                    if (can_wait && swap_should_throttle(t) && !swap_try_reclaim_one(&vt)) return PageFault::kSwapReclaim;
                    const hal::PhysAddr new_pa = touch_page(t, &vt);
                    if (new_pa == 0) return no_page();
                    if (g_hal->copy_from_user(g_fork_page_buf, page_va, page_sz)) {
                        g_hal->phys_write(new_pa, g_fork_page_buf, page_sz);
                        if (replace_page(t->aspace, page_va, old_pa, new_pa, orig_flags)) {
                            ++g_cow_faults;
                            swap_maybe_reclaim(&vt);
                            return PageFault::kResolved;
                        }
                    }
                    g_pmm.free_page(new_pa);
                }
                return PageFault::kRefused;
            }
            // Swapped-out anonymous page: must be faulted in asynchronously from swap storage.
            if (vt.vm.swap_find(page_va) != 0) return PageFault::kSwapIn;
            if (can_wait && swap_should_throttle(t) && !swap_try_reclaim_one(&vt)) return PageFault::kSwapReclaim;
            // 2 MiB transparent huge-page demand-zero fast path for aligned anonymous VMA regions.
            if (g_hal->aspace_map_huge != nullptr && v.kind == VmaKind::kAnon &&
                (v.flags & (kPageFlagCow | kPageFlagShared)) == 0 &&
                (orig_flags & hal::kMapExec) == 0 && thp_can_spare()) {
                const hal::VirtAddr va2m = page_va & ~static_cast<hal::VirtAddr>(kHugePageSize - 1u);
                const hal::VirtAddr va2m_end = va2m + kHugePageSize;
                if (va2m >= v.start && va2m_end <= v.end && va2m_end > va2m &&
                    !vt.vm.has_swap_in(va2m, va2m_end) &&
                    g_hal->aspace_map_huge(t->aspace, va2m, 0, orig_flags)) {
                    const hal::PhysAddr hpa = take_huge_page();
                    if (hpa != 0) {
                        if (g_hal->aspace_map_huge(t->aspace, va2m, hpa, orig_flags)) {
                            v.note_mapped(va2m, va2m_end);
                            __atomic_fetch_add(&g_demand_faults, 1u, __ATOMIC_RELAXED);
                            ++g_thp_faults;
                            swap_maybe_reclaim(&vt);
                            return PageFault::kResolved;
                        }
                        g_pmm.free_contiguous(hpa, kHugePages);
                    }
                }
            }
            // Non-resident page inside VMA: demand-zero or demand-paged file fill
            const hal::PhysAddr new_pa = touch_page(t, &vt);
            if (new_pa == 0) return no_page();
            g_hal->phys_zero(new_pa, page_sz);
            if (v.kind == VmaKind::kFile && v.mod_idx < g_boot->module_count) {
                const hal::BootModule& m = g_boot->modules[v.mod_idx];
                const size_t off = v.file_off + static_cast<size_t>(page_va - v.start);
                if (off < m.size) {
                    size_t cn = m.size - off;
                    if (cn > page_sz) cn = page_sz;
                    g_hal->phys_write(new_pa, m.data + off, cn);
                }
            }
            if (map_filled_page(t->aspace, page_va, new_pa, orig_flags)) {
                v.note_mapped(page_va, page_va + page_sz);
                __atomic_fetch_add(&g_demand_faults, 1u, __ATOMIC_RELAXED);
                if (page_va >= user_stack_low()) __atomic_fetch_add(&g_stack_grows, 1u, __ATOMIC_RELAXED);
                swap_maybe_reclaim(&vt);
                return PageFault::kResolved;
            }
            g_pmm.free_page(new_pa);
            return no_page();
        }
    }
    if (const kern::ShmRef* r = vt.vm.shm_overlap(page_va, page_va + 1u, page_sz); r && page_va - r->va < static_cast<hal::VirtAddr>(r->pages) * page_sz) {
        return fault_shm_page(t, *r, page_va, for_write);
    }
    {
        kern::SpinLockGuard mm_guard(vt.mm_lock);
        for (size_t i = 0; i < vt.owned.size(); ++i) {
            if (vt.owned[i].pa != 0 && vt.owned[i].va == page_va &&
                (vt.owned[i].flags & kPageFlagCow) != 0) {
                const hal::PhysAddr old_pa = vt.owned[i].pa;
                const uint32_t orig_flags = static_cast<uint32_t>(vt.owned[i].flags & ~kPageFlagCow);
                if (for_write && (orig_flags & hal::kMapWrite) == 0) return PageFault::kRefused;
                if (g_pmm.ref_count(old_pa) <= 1) {
                    g_hal->aspace_map_page(t->aspace, page_va, old_pa, orig_flags);
                    vt.owned[i].flags = static_cast<uint8_t>(orig_flags);
                    ++g_cow_faults;
                    return PageFault::kResolved;
                }
                const hal::PhysAddr new_pa = touch_page(t, &vt);
                if (new_pa == 0) return no_page();
                if (g_hal->copy_from_user(g_fork_page_buf, page_va, page_sz)) {
                    g_hal->phys_write(new_pa, g_fork_page_buf, page_sz);
                    if (replace_page(t->aspace, page_va, old_pa, new_pa, orig_flags)) {
                        vt.owned[i].pa = new_pa;
                        vt.owned[i].flags = static_cast<uint8_t>(orig_flags);
                        ++g_cow_faults;
                        return PageFault::kResolved;
                    }
                }
                g_pmm.free_page(new_pa);
                return PageFault::kRefused;
            }
            // Demand-zero lazy kMap reservation: allocate and zero physical page on first touch.
            if (vt.owned[i].pa == 0 && vt.owned[i].va == page_va &&
                (vt.owned[i].flags & kPageFlagLazy) != 0) {
                const uint32_t orig_flags = static_cast<uint32_t>(vt.owned[i].flags & ~kPageFlagLazy);
                if (for_write && (orig_flags & hal::kMapWrite) == 0) return PageFault::kRefused;
                const hal::PhysAddr new_pa = touch_page(t, &vt);
                if (new_pa == 0) return no_page();
                g_hal->phys_zero(new_pa, page_sz);
                if (map_filled_page(t->aspace, page_va, new_pa, orig_flags)) {
                    vt.owned[i].pa = new_pa;
                    vt.owned[i].flags = static_cast<uint8_t>(orig_flags);
                    __atomic_fetch_add(&g_demand_faults, 1u, __ATOMIC_RELAXED);
                    return PageFault::kResolved;
                }
                g_pmm.free_page(new_pa);
                return no_page();
            }
        }
    }
    return PageFault::kRefused;
}

// Another thread resolved the same fault first, or this CPU had an old translation: try the access again. The page
// comes back here without a change in between when the access itself is not allowed.
bool fault_was_raced(Task* t, hal::VirtAddr page_va) {
    if (!g_hal->aspace_query_page) return false;
    Task& m = process_of(t);
    kern::SpinLockGuard mm_guard(m.mm_lock);
    hal::PhysAddr pa = 0;
    uint32_t flags = 0;
    if (!g_hal->aspace_query_page(t->aspace, page_va, &pa, &flags) || pa == 0) return false;
    if ((flags & hal::kMapProtNone) != 0) return false;
    const uint32_t changes = __atomic_load_n(&m.page_changes, __ATOMIC_RELAXED);
    if (t->raced_page == page_va && t->raced_changes == changes) return false;
    t->raced_page = page_va;
    t->raced_changes = changes;
    const uint32_t clean = flags & ~hal::kMapHuge;
    if ((flags & hal::kMapHuge) != 0 && g_hal->aspace_map_huge) {
        return g_hal->aspace_map_huge(t->aspace, page_va & ~static_cast<hal::VirtAddr>(kHugePageSize - 1u),
                                      pa & ~static_cast<hal::PhysAddr>(kHugePageSize - 1u), clean);
    }
    return g_hal->aspace_map_page(t->aspace, page_va, pa, clean); // drops the old translation
}

namespace {
bool fault_user_range_pin(Task* t, hal::VirtAddr va, size_t len, bool for_write,
                          hal::PhysAddr* out_pa, uint32_t* out_flags) {
    if (!t || len == 0) return false;
    const hal::VirtAddr end = va + len;
    if (end < va) return false;
    const hal::VirtAddr ubase = g_boot->user_vbase;
    const hal::VirtAddr uend = ubase + g_boot->user_vsize;
    if (va < ubase || end > uend) return false;
    const uint32_t page_sz = g_boot->page_size;
    hal::VirtAddr page_va = va & ~static_cast<hal::VirtAddr>(page_sz - 1u);
    const bool capture = out_pa != nullptr && out_flags != nullptr &&
                         (va & static_cast<hal::VirtAddr>(page_sz - 1u)) + len <= page_sz;
    if (out_pa) *out_pa = 0;
    if (out_flags) *out_flags = 0;
    while (page_va < end) {
        bool resident = false;
        hal::PhysAddr pa = 0;
        uint32_t hw_flags = 0;
        if (g_hal->aspace_query_page != nullptr) {
            if (g_hal->aspace_query_page(t->aspace, page_va, &pa, &hw_flags) && pa != 0 &&
                (hw_flags & hal::kMapProtNone) == 0 &&
                (!for_write || (hw_flags & hal::kMapWrite) != 0)) {
                resident = true;
            }
        }
        if (!resident) {
            const PageFault res = fault_user_page(t, page_va, for_write, false);
            if (swap_copy_missed(t, page_va, res)) return false;
            if (res == PageFault::kNoPage && begin_exit(process_of(t), kExitNoMemory, abi::kSigKill)) log_process("no free page: killing task #", 0, *t);
            if (res != PageFault::kResolved) return false;
            __atomic_fetch_add(&process_of(t).page_changes, 1u, __ATOMIC_RELEASE);
            if (capture && g_hal->aspace_query_page != nullptr) {
                (void)g_hal->aspace_query_page(t->aspace, page_va, &pa, &hw_flags);
            }
        }
        if (capture) {
            *out_pa = pa;
            *out_flags = hw_flags;
        }
        const hal::VirtAddr next = page_va + page_sz;
        if (next < page_va) break;
        page_va = next;
    }
    return true;
}
} // namespace

void drop_call_pin_cache(Task& t) {
    hal::PhysAddr old_pa = 0;
    {
        kern::SpinLockGuard g(t.call_pin_lock);
        __atomic_store_n(&t.call_pin_cache_kptr, static_cast<void*>(nullptr), __ATOMIC_RELEASE);
        t.call_pin_cache_va = 0;
        t.call_pin_cache_len = 0;
        if (__atomic_load_n(&t.call_pin_active, __ATOMIC_ACQUIRE) == 0u) {
            old_pa = t.call_pin_cache_pa;
            t.call_pin_cache_pa = 0;
        }
    }
    if (old_pa != 0) g_pmm.free_page(old_pa);
}

bool acquire_call_pin_fast(Task* t, hal::VirtAddr va, size_t len, void*& out_kptr) {
    out_kptr = nullptr;
    if (!t || va == 0 || len == 0 || len > g_boot->page_size) return false;
    const Task& leader = process_of(t);
    const uint32_t cur_gen = __atomic_load_n(&leader.page_changes, __ATOMIC_ACQUIRE);
    kern::SpinLockGuard g(t->call_pin_lock);
    if (t->call_pin_va != 0 || t->call_pin_cache_kptr == nullptr || t->call_pin_cache_pa == 0 ||
        t->call_pin_cache_va != va || t->call_pin_cache_len != static_cast<uint32_t>(len) ||
        t->call_pin_cache_gen != cur_gen) {
        return false;
    }
    t->call_pin_va = va;
    t->call_pin_len = static_cast<uint32_t>(len);
    __atomic_store_n(&t->call_pin_active, 1u, __ATOMIC_RELEASE);
    out_kptr = t->call_pin_cache_kptr;
    return true;
}

void release_call_pin_fast(Task* t) {
    hal::PhysAddr old_pa = 0;
    {
        kern::SpinLockGuard g(t->call_pin_lock);
        t->call_pin_va = 0;
        t->call_pin_len = 0;
        __atomic_store_n(&t->call_pin_active, 0u, __ATOMIC_RELEASE);
        if (t->call_pin_cache_kptr == nullptr && t->call_pin_cache_pa != 0) {
            old_pa = t->call_pin_cache_pa;
            t->call_pin_cache_pa = 0;
        }
    }
    if (old_pa != 0) g_pmm.free_page(old_pa);
}

void* call_pin_kptr(Task* t) {
    if (!t || t->call_pin_va == 0) return nullptr;
    void* kptr = __atomic_load_n(&t->call_pin_cache_kptr, __ATOMIC_ACQUIRE);
    if (kptr == nullptr) return nullptr;
    if (t->call_pin_cache_va != t->call_pin_va || t->call_pin_cache_len != t->call_pin_len) return nullptr;
    if (__atomic_load_n(&process_of(t).page_changes, __ATOMIC_ACQUIRE) != t->call_pin_cache_gen) return nullptr;
    return kptr;
}

CallPin::CallPin(Task* t, hal::VirtAddr va, size_t len) : t_(t) {
    if (va == 0) return;
    // A thread runs one call at a time and each handler pins once with a fixed size: else a kernel bug, not the caller's
    if (len > g_boot->page_size || t->call_pin_va != 0) {
        klog_fmt_unlocked_kern("[kern] BUG: CallPin of task #%u: %u bytes, %s\n", t->id, static_cast<unsigned>(len), t->call_pin_va ? "nested" : "over a page");
        err_ = abi::kErrBusy;
        return;
    }
    void* cached_kptr = nullptr;
    if (acquire_call_pin_fast(t, va, len, cached_kptr)) {
        held_ = true;
        return;
    }
    drop_call_pin_cache(*t);
    hal::PhysAddr pa = 0;
    uint32_t hw_flags = 0;
    if (!fault_user_range_pin(t, va, len, true, &pa, &hw_flags)) {
        err_ = abi::kErrPerm;
        return;
    }
    const uint32_t page_sz = g_boot->page_size;
    const hal::VirtAddr page_off = va & static_cast<hal::VirtAddr>(page_sz - 1u);
    void* kptr = nullptr;
    hal::PhysAddr retained_pa = 0;
    if (page_off + len <= page_sz && pa != 0 &&
        (hw_flags & (hal::kMapWrite | hal::kMapProtNone | hal::kMapDevice)) == hal::kMapWrite &&
        kern::PageHeap::direct(pa) && g_pmm.retain_page(pa)) {
        kptr = static_cast<uint8_t*>(kern::PageHeap::ptr(pa)) + page_off;
        retained_pa = pa;
    }
    Task& leader = process_of(t);
    {
        kern::SpinLockGuard g(t->call_pin_lock);
        t->call_pin_va = va;
        t->call_pin_len = static_cast<uint32_t>(len);
        if (kptr != nullptr) {
            t->call_pin_cache_va = va;
            t->call_pin_cache_len = static_cast<uint32_t>(len);
            t->call_pin_cache_gen = __atomic_load_n(&leader.page_changes, __ATOMIC_ACQUIRE);
            t->call_pin_cache_pa = retained_pa;
            __atomic_store_n(&t->call_pin_cache_kptr, kptr, __ATOMIC_RELEASE);
            __atomic_store_n(&t->call_pin_active, 1u, __ATOMIC_RELEASE);
        } else {
            t->call_pin_cache_pa = 0;
            __atomic_store_n(&t->call_pin_cache_kptr, static_cast<void*>(nullptr), __ATOMIC_RELEASE);
            __atomic_store_n(&t->call_pin_active, 0u, __ATOMIC_RELEASE);
        }
    }
    held_ = true;
}

CallPin::~CallPin() {
    if (held_) {
        release_call_pin_fast(t_);
    }
}

bool fault_user_range(Task* t, hal::VirtAddr va, size_t len, bool for_write) {
    return fault_user_range_pin(t, va, len, for_write, nullptr, nullptr);
}

hal::PhysAddr pmm_alloc_pt_page() {
    const hal::PhysAddr pa = g_pmm.alloc_page(kern::PageUse::kPageTable);
    if (pa != 0) __atomic_fetch_add(&g_pt_pages_alloc, 1u, __ATOMIC_RELAXED);
    return pa;
}

void pmm_free_pt_page(hal::PhysAddr pa) {
    if (pa != 0) {
        __atomic_fetch_sub(&g_pt_pages_alloc, 1u, __ATOMIC_RELAXED);
        g_pmm.free_page(pa);
    }
}

} // namespace kern_int
