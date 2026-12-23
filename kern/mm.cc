// Microkernel: Virtual memory, shared memory, DMA, and device mapping
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "internal.h"

namespace kern_int {


// Makes the CPUs running aspace drop its stale translations and waits for them (kern lock held). The others
// need no interrupt: the HAL flushes a changed address space when they load it.
void tlb_shootdown_broadcast(uint32_t aspace) {
#if defined(__aarch64__)
    (void)aspace;
    return; // ARM64 tlbi *is already broadcasts across all inner-shareable cores in hardware.
#else
    if (g_online_cpu_count <= 1u || !g_hal || !g_hal->ipi_send) return;
    const hal::CpuId me = current_cpu();
    bool sent = false;
    g_online_cpus.for_each([&](uint32_t c) {
        if (c == me) return;
        PerCpu& pc = g_per_cpu[c];
        const size_t idx = __atomic_load_n(&pc.current_idx, __ATOMIC_ACQUIRE);
        if (idx >= kNoTask || __atomic_load_n(&g_tasks[idx].aspace, __ATOMIC_ACQUIRE) != aspace) return;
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
#endif
}

// After cache_clean where the HAL reached only this CPU's caches: the others write theirs back before the pages are
// used, so lines that tasks there wrote through cached mappings cannot write back over device data.
void cache_wb_other_cpus() {
    if (!g_hal->cache_wb_cpu || g_online_cpu_count <= 1u || !g_hal->ipi_send) return;
    const hal::CpuId me = current_cpu();
    g_online_cpus.for_each([&](uint32_t c) {
        if (c == me) return;
        __atomic_fetch_add(&g_per_cpu[c].cache_req, 1u, __ATOMIC_ACQ_REL);
        g_hal->ipi_send(c);
    });
    constexpr uint32_t kResendSpins = 500000u;
    g_online_cpus.for_each([&](uint32_t c) {
        if (c == me) return;
        PerCpu& pc = g_per_cpu[c];
        const uint32_t want = __atomic_load_n(&pc.cache_req, __ATOMIC_ACQUIRE);
        uint32_t spins = 0;
        while (static_cast<int32_t>(__atomic_load_n(&pc.cache_ack, __ATOMIC_ACQUIRE) - want) < 0) {
            service_pending_tlb_shootdown(me);
            kern::cpu_relax();
            if (++spins < kResendSpins) continue;
            spins = 0;
            g_hal->ipi_send(c);
        }
    });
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
    const bool hal_window = g_boot->dev_vsize != 0;
    const hal::VirtAddr base = hal_window ? g_boot->dev_vbase : default_mmap_base();
    const hal::VirtAddr end = hal_window ? g_boot->dev_vbase + g_boot->dev_vsize
                                         : user_mmap_limit();
    const uint64_t tail = hal_window && pa && pa == g_boot->fb_spares && g_boot->dma_limit ? bytes : 0;
    if (bytes + tail > static_cast<uint64_t>(end - base)) return abi::kErrNoMem;
    // 2 MiB alignment for large apertures keeps page-table usage dense.
    const hal::VirtAddr align = !required_va && bytes >= 0x200000u ? 0x200000u : page_sz;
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
    for (size_t p = 0; p < pages; ++p) {
        const hal::VirtAddr pva = va + static_cast<hal::VirtAddr>(p) * page_sz;
        if (!g_hal->aspace_map_page(t->aspace, pva, pa + static_cast<hal::PhysAddr>(p) * page_sz,
                                    hal::kMapRead | hal::kMapWrite | attr)) {
            for (size_t u = 0; u < p; ++u) g_hal->aspace_map_page(t->aspace, va + static_cast<hal::VirtAddr>(u) * page_sz, 0, 0);
            kern::SpinLockGuard guard(g_dev_map_lock);
            for (size_t i = g_dev_maps.size(); i > 0; --i) {
                if (g_dev_maps[i - 1].aspace == t->aspace && g_dev_maps[i - 1].va == va) {
                    g_dev_maps.erase(i - 1);
                    break;
                }
            }
            return abi::kErrNoMem;
        }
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
        for (; i < span; i += page) {
            g_hal->phys_zero(pa + i, page);
            if (!g_hal->aspace_map_page(t->aspace, va + i, pa + i,
                    hal::kMapRead | hal::kMapWrite | hal::kMapDevice | hal::kMapWriteCombine)) break;
        }
        if (i != span) {
            while (i) g_hal->aspace_map_page(t->aspace, va + (i -= page), 0, 0);
            g_pmm.free_contiguous(pa, pages);
            pa = 0;
            return abi::kErrNoMem;
        }
    }
    const uint64_t result = pa;
    const bool ok = copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &result, sizeof(result));
    if (pa && (op == Op::Release || (!ok && op == Op::Acquire))) {
        for (size_t i = 0; i < span; i += page)
            if (!g_hal->aspace_map_page(t->aspace, va + i, 0, 0)) return abi::kErrInval;
        g_pmm.free_contiguous(pa, pages);
        pa = 0;
    }
    return ok ? abi::kErrOk : abi::kErrPerm;
}

int32_t handle_dev_map(Task* t, const abi::Sqe& sqe) {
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
        const uint64_t page = g_boot->page_size, offset = dev.phys & (page - 1u);
        hal::VirtAddr va = 0;
        const uint64_t bytes = (offset + dev.size + page - 1u) & ~(page - 1u);
        const int32_t rc = dev_map_alloc(t, dev.phys - offset, bytes, hal::kMapDevice, &va);
        if (rc != abi::kErrOk) return rc;
        abi::PlatformDevInfo info{.mmio_va = va + offset, .mmio_size = dev.size, .irq = dev.irq,
                                 .kind = dev.kind, .mac = {}, .reserved = {}, .clock_hz = dev.clock_khz * 1000u,
                                 .compat = {}};
        for (size_t i = 0; i < sizeof(info.mac); ++i) info.mac[i] = dev.mac[i];
        for (size_t i = 0; i < sizeof(info.compat); ++i) info.compat[i] = dev.compat[i];
        info.compat[sizeof(info.compat) - 1u] = '\0';
        return copy_to_user(static_cast<hal::VirtAddr>(sqe.addr), &info, sizeof(info)) ? abi::kErrOk : abi::kErrPerm;
    }
    if (sqe.op_flags == abi::kDevMapPciDmaKeep) return set_dma_keep(*t, sqe);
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
            if (d.bus != ((bdf >> 8) & 0xFFu) || d.slot != ((bdf >> 3) & 0x1Fu) || d.func != (bdf & 0x7u)) continue;
            if ((t->caps & abi::kCapSuper) == 0 && d.owner_pid != t->pid && d.dma_pid != t->pid) return abi::kErrPerm;
            const uint32_t cur = g_hal->pci_read32(d.bus, d.slot, d.func, reg);
            g_hal->pci_write32(d.bus, d.slot, d.func, reg, (cur & ~w.mask) | (w.value & w.mask));
            return abi::kErrOk;
        }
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
            if (d.bus == bus && d.slot == slot && d.func == func) {
                const bool hwmon_bridge = (sqe.op_flags == 4 && d.cls == abi::kPciClassBridge && d.sub == 0x00u &&
                                           (t->caps & abi::kCapHwmon) != 0);
                if (d.owner_pid != 0 && d.owner_pid != t->pid && (t->caps & abi::kCapSuper) == 0 && !hwmon_bridge) {
                    return abi::kErrPerm;
                }
                const bool allowed =
                    ((t->caps & abi::kCapSuper) != 0) ||
                    (d.owner_pid != 0 && d.owner_pid == t->pid) ||
                    (d.cls == abi::kPciClassStorage && (t->caps & kCapBlk) != 0) ||
                    (d.cls == abi::kPciClassNetwork && (t->caps & kCapNet) != 0) ||
                    (d.cls == abi::kPciClassDisplay && (t->caps & kCapConsole) != 0) ||
                    (d.cls == abi::kPciClassMultimedia && (t->caps & kCapConsole) != 0) ||
                    (d.cls == 0x0Cu && d.sub == 0x03u && (t->caps & (kCapConsole | kCapBlk | kCapNet)) != 0) ||
                    (d.vendor == abi::kPciVendVirtio && d.device == abi::kPciDevVirtioInpModern &&
                     (t->caps & kCapConsole) != 0) ||
                    (d.vendor == abi::kPciVendVirtio && (d.device == 0x1009u || d.device == 0x1049u) &&
                     (t->caps & kCapBlk) != 0) ||
                    hwmon_bridge;
                if (!allowed) {
                    return abi::kErrPerm;
                }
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
                                const uint32_t pmcsr = g_hal->pci_read32(d.bus, d.slot, d.func, static_cast<uint8_t>(cp + 4u));
                                if ((pmcsr & 0x03u) != 0u) {
                                    const bool d3_reset = (pmcsr & 0x03u) == 0x03u && (pmcsr & (1u << 3)) == 0u;
                                    g_hal->pci_write32(d.bus, d.slot, d.func, static_cast<uint8_t>(cp + 4u),
                                                       (pmcsr & ~0x03u) | 0x8000u);
                                    if (d3_reset) {
                                        // PCI PM 1.2 §5.4.1: D3hot -> D0 with No_Soft_Reset=0 requires 10 ms recovery.
                                        const uint64_t wait_ticks = (g_boot && g_boot->timer_freq_hz != 0)
                                            ? (g_boot->timer_freq_hz / 100u) : 0u;
                                        const uint64_t t0 = (g_hal->timer_now && wait_ticks != 0) ? g_hal->timer_now() : 0u;
                                        for (uint32_t spin = 0; spin < 500000u; ++spin) {
                                            if (wait_ticks != 0 && (g_hal->timer_now() - t0) >= wait_ticks) break;
                                        }
                                    }
                                }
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
                    if (d.dma_pid == 0) g_pci_devs[i].dma_pid = t->pid;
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
                // SMBus hosts (PIIX4 PM function, AMD FCH) and CardBus bridges decode I/O ports outside standard BARs.
                const bool owned_smbus = d.owner_pid != 0 && d.owner_pid == t->pid &&
                    ((d.cls == abi::kPciClassSerial && d.sub == 0x05u) || (d.cls == abi::kPciClassBridge && d.sub == 0x80u));
                const bool owned_cardbus = d.owner_pid != 0 && d.owner_pid == t->pid &&
                    d.cls == abi::kPciClassBridge && d.sub == abi::kPciSubCardBus;
                if ((pci_decode_bits(d) & abi::kPciCmdIoSpace) != 0u || is_pata || d.cls == abi::kPciClassDisplay || owned_smbus || owned_cardbus) {
                    g_hal->task_grant_io(&t->ctx);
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
            const hal::VirtAddr mmio_va = g_boot->user_vbase + (is_net ? 0x108000 : 0x104000);
            const int32_t rc = dev_map_mmio_range(t, mmio_va, page_pa, 1u);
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
            if (!(d.bars[0].flags & abi::kPciBarIo) || d.bars[0].addr != io_bar) continue;
            info.pci_bdf = abi::pci_encode_bdf(d.bus, d.slot, d.func) + 1u;
            if (d.dma_pid == 0) d.dma_pid = t->pid;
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
            if (d.bus != ((bdf >> 8) & 0xFFu) || d.slot != ((bdf >> 3) & 0x1Fu) || d.func != (bdf & 0x7u)) continue;
            const bool allowed = ((t->caps & abi::kCapSuper) != 0) ||
                                 (d.owner_pid != 0 && d.owner_pid == t->pid) ||
                                 (d.cls == abi::kPciClassStorage && (t->caps & kCapBlk) != 0) ||
                                 (d.cls == abi::kPciClassNetwork && (t->caps & kCapNet) != 0);
            if (!allowed) return abi::kErrPerm;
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
        const uint64_t page = g_boot->page_size, pa = sqe.aux[0] & ~(page - 1u);
        const uint64_t end = (sqe.aux[0] + sqe.aux[1] + page - 1u) & ~(page - 1u);
        if ((t->caps & (abi::kCapSuper | kCapNet)) == 0) return abi::kErrPerm;
        if (sqe.len != sizeof(uint64_t) || sqe.aux[1] == 0 || end <= pa || end - 1u > ~static_cast<hal::PhysAddr>(0)) return abi::kErrInval;
        for (uint32_t i = 0; i < g_boot->mem_region_count; ++i) {
            const hal::MemRegion& r = g_boot->mem_regions[i];
            if (r.kind == hal::kMemUsable && pa < r.base + r.size && r.base < end) return abi::kErrPerm;
        }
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
        const hal::VirtAddr mmio_va = g_boot->user_vbase + 0x100000; // +1 MiB in server aspace
        const hal::PhysAddr console_pa = g_boot->console_phys & ~static_cast<hal::PhysAddr>(g_boot->page_size - 1u);
        const int32_t rc = dev_map_mmio_range(t, mmio_va, console_pa, 1u);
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
        if (!o) return abi::kErrInval;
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
    if (!r->owned) {
        kern::SpinLockGuard sg(g_shm_lock);
        ShmObject* o = shm_obj_locked(shm_id);
        if (!o) {
            process_of(t).vm.shm_drop_if_unused(shm_id);
            return abi::kErrInval;
        }
        r->owned = 1;
        ++o->refs;
    }
    r->dma = 1;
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
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]) + at * sizeof(*pa), pa, n * sizeof(*pa))) return abi::kErrPerm;
    }
    return abi::kErrOk;
}

// Whether a request of t may have this many pages. Pmm's margin is for first touches, and for processes below 1 MiB:
// with little memory a shell still has to start the program that ends the one using it.
bool may_take(const Task* t, size_t pages) {
    if (g_pmm.can_spare(pages)) return true;
    const size_t sw_free = swap_free_slots();
    if (sw_free != 0 && pages <= g_pmm.free_pages() + sw_free) return true;
    constexpr size_t kSmall = (1u << 20) / kern::Pmm::kPageSize;
    const Task& p = process_of(t);
    size_t n = p.owned.size();
    if (pages > kSmall || n > kSmall - pages) return false;
    for (const Vma& v : p.vm.vmas)
        if ((v.flags & kPageFlagLazy) == 0) n += static_cast<size_t>(v.end - v.start) / kern::Pmm::kPageSize;
    kern::SpinLockGuard sg(g_shm_lock);
    for (size_t i = 0; i < g_shm.size(); ++i)
        if (g_shm[i].pa0 != 0 && g_shm[i].owner == t->pid) n += g_shm[i].npages;
    return n <= kSmall - pages;
}

int32_t handle_dma_alloc(Task* t, const abi::Sqe& sqe) {
    if ((t->caps & (kCapConsole | kCapBlk | kCapNet)) == 0 && !task_owns_pci_dev(t->pid)) {
        return abi::kErrPerm;
    }
    const uint32_t page_sz = g_boot->page_size;
    const uint32_t dma_kind = sqe.op_flags & ~abi::kDmaWc;
    if (dma_kind == abi::kDmaShm || dma_kind == abi::kDmaShmPages) return dma_pin_shm(t, sqe);
    size_t num_pages = (sqe.len == 0) ? 1 : ((sqe.len + page_sz - 1) / page_sz);
    if (num_pages > abi::kDmaAllocMaxPages || (sqe.addr & (page_sz - 1u)) != 0) {
        return abi::kErrInval;
    }
    if (!may_take(t, num_pages)) return abi::kErrNoMem;
    hal::VirtAddr base_va = static_cast<hal::VirtAddr>(sqe.addr);
    if (base_va == 0) {
        const hal::VirtAddr lo = process_of(t).vm.mmap_base ? process_of(t).vm.mmap_base : default_mmap_base();
        if (sqe.aux[1] == 0) return abi::kErrInval;
        if (!find_free_va_range(t, lo, num_pages * page_sz, user_mmap_limit(), &base_va)) return abi::kErrNoMem;
        const uint64_t va_out = base_va;
        if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &va_out, sizeof(va_out))) return abi::kErrPerm;
    }
    const hal::VirtAddr uend = g_boot->user_vbase + g_boot->user_vsize;
    if (base_va < g_boot->user_vbase || base_va >= uend ||
        num_pages * static_cast<size_t>(page_sz) > static_cast<size_t>(uend - base_va)) {
        return abi::kErrInval;
    }
    if (task_va_range_busy(t, base_va, num_pages)) {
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
    const bool want_wc = (sqe.op_flags & abi::kDmaWc) != 0u;
    const uint32_t map_flags = hal::kMapRead | hal::kMapWrite |
        (want_wc ? (hal::kMapDevice | hal::kMapWriteCombine) : 0u);
    for (size_t i = 0; i < num_pages; ++i) {
        const hal::PhysAddr p = pa + static_cast<hal::PhysAddr>(i) * page_sz;
        const hal::VirtAddr v = base_va + static_cast<hal::VirtAddr>(i) * page_sz;
        g_hal->phys_zero(p, page_sz);
        if (!g_hal->aspace_map_page(t->aspace, v, p, map_flags)) {
            for (size_t j = 0; j < i; ++j) {
                g_hal->aspace_map_page(t->aspace, base_va + static_cast<hal::VirtAddr>(j) * page_sz, 0, 0);
            }
            for (size_t j = 0; j < num_pages; ++j) {
                g_pmm.free_page(pa + static_cast<hal::PhysAddr>(j) * page_sz);
            }
            return abi::kErrInval;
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
    for (size_t i = 0; i < num_pages; ++i) {
        owned.push(g_pmm,
                      pa + static_cast<hal::PhysAddr>(i) * page_sz,
                      base_va + static_cast<hal::VirtAddr>(i) * page_sz,
                      static_cast<uint8_t>(hal::kMapRead | hal::kMapWrite), 1);
    }
    if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &pa, sizeof(pa))) {
        return abi::kErrPerm;
    }
    return abi::kErrOk;
}

void shm_free_if_unreferenced(size_t idx) {
    ShmObject dead{};
    {
        kern::SpinLockGuard sg(g_shm_lock);
        if (idx >= g_shm.size() || g_shm[idx].refs != 0 || g_shm[idx].pa0 == 0) return;
        dead = g_shm[idx];
        g_shm[idx] = ShmObject{};
        if (idx < g_shm_free_hint) g_shm_free_hint = idx;
    }
    for (size_t p = 0; p < dead.npages; ++p) g_pmm.free_page(dead.page(p));
    dead.more.release();
    dead.allowed.release();
}

// Creates a zeroed SHM object of npages with one reference; returns its id, or 0 when out of memory.
// All pages end at or below `limit` (0 = anywhere), with `dma` they are contiguous.
uint32_t shm_alloc(size_t npages, uint32_t owner, const SlotList& allow, bool dma, uint64_t limit) {
    if (npages == 0 || npages > g_pmm.free_pages() || npages > 0xFFFFFFFFu) return 0;
    ShmObject obj{};
    obj.npages = static_cast<uint32_t>(npages);
    obj.refs = 1;
    obj.owner = owner;
    obj.allowed = allow;
    auto discard = [&]() {
        if (obj.pa0 != 0) g_pmm.free_page(obj.pa0);
        for (size_t p = 0; p < obj.more.size(); ++p) g_pmm.free_page(obj.more[p]);
        obj.more.release();
    };
    if (npages > 1 && !obj.more.reserve(npages - 1u)) return 0;
    const hal::PhysAddr base = dma ? dma_alloc_pages(npages, limit, kern::PageUse::kShm) : 0;
    if (dma && base == 0) {
        obj.more.release();
        return 0;
    }
    size_t from = 0;
    for (size_t p = 0; p < npages; ++p) {
        const hal::PhysAddr pa = dma ? base + static_cast<hal::PhysAddr>(p) * g_boot->page_size
                                     : dma_alloc_page(limit, from, kern::PageUse::kShm);
        if (pa == 0) {
            discard();
            return 0;
        }
        g_hal->phys_zero(pa, g_boot->page_size);
        if (p == 0) obj.pa0 = pa; else obj.more.push_back(pa);
    }
    size_t slot = 0;
    {
        kern::SpinLockGuard sg(g_shm_lock);
        slot = g_shm_free_hint;
        while (slot < g_shm.size() && g_shm[slot].pa0 != 0) ++slot;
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

uint32_t alloc_path_shm(const ServiceEndpoint& svc, const char* p1, size_t len1,
                        const char* p2, size_t len2) {
    const uint32_t page_sz = g_boot->page_size;
    const size_t total = len1 + 1u + (p2 ? (len2 + 1u) : 0u);
    const size_t npages = (total + page_sz - 1u) / page_sz;
    SlotList allow;
    (void)allow.add(svc.remote_cpu != 0 ? kShmCore1 : svc.owner_task_idx);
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
    const uint64_t npages64 = (sqe.len > page_sz)
        ? ((static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) >> page_shift)
        : 1ULL;
    const bool dma = (sqe.op_flags & abi::kShmDma) != 0, pages = (sqe.op_flags & abi::kShmDmaPages) != 0;
    if (dma && (pages || npages64 > abi::kDmaAllocMaxPages || sqe.aux[0] == 0)) return abi::kErrInval;
    if ((dma || pages) && (t->caps & (kCapConsole | kCapBlk | kCapNet)) == 0 && !task_owns_pci_dev(t->pid)) return abi::kErrPerm;
    if (npages64 > ~size_t{0} || !may_take(t, static_cast<size_t>(npages64))) return abi::kErrNoMem;
    SlotList allow;
    (void)allow.add(static_cast<uint32_t>(process_idx()));
    if (dma || pages || sqe.handle != 0u) {
        const Task* client = sqe.handle ? find_task_by_id(sqe.handle) : nullptr;
        if (client) (void)allow.add(client->slot);
    } else if (t->is_server && !(sqe.op_flags & abi::kShmPrivate)) {
        for (size_t i = 0; i < g_services.size(); ++i) {
            if (g_services[i].active && g_services[i].remote_cpu == 0 &&
                g_services[i].owner_task_idx == process_idx() &&
                g_services[i].last_client_slot < kNoTask) {
                (void)allow.add(g_services[i].last_client_slot);
            }
        }
    }
    const uint32_t sid = shm_alloc(static_cast<size_t>(npages64), t->pid, allow, dma, dma || pages ? sqe.aux[2] : 0); // takes over the list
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
    const uint64_t pa = dma ? static_cast<uint64_t>(shm_page_pa(sid, 0)) : 0u;
    if (dma && !copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[0]), &pa, sizeof(pa))) {
        r->owned = 0;
        process_of(t).vm.shm_drop_if_unused(sid);
        shm_unref(sid, 1);
        return abi::kErrPerm;
    }
    return static_cast<int32_t>(sid);
}

void invalidate_pinned_rings(Task& leader, hal::VirtAddr start, hal::VirtAddr end) {
    auto drop = [&](Task& t) {
        if (t.pinned_ring_ptr == nullptr || t.pinned_ring_va + sizeof(abi::IoRing) <= start || t.pinned_ring_va >= end) return;
        t.pinned_ring_ptr = nullptr;
        t.pinned_ring_va = 0;
    };
    drop(leader);
    for_threads(leader, drop);
}

int32_t handle_shm_map(Task* t, const abi::Sqe& sqe) {
    const uint32_t sid = sqe.handle;
    size_t total_pages = 0;
    bool is_sealed = false;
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
        is_sealed = o->sealed;
    }
    const uint32_t page_sz = g_boot->page_size;
    size_t map_pages = total_pages;
    if (sqe.len > 0) {
        if (sqe.len > total_pages * page_sz) {
            map_pages = total_pages;
        } else {
            const size_t req_pages = (sqe.len + page_sz - 1u) / page_sz;
            if (req_pages < map_pages) map_pages = req_pages;
        }
    }
    const bool guard = (sqe.op_flags & abi::kMapGuard) != 0;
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
    if (va == 0) {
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
    const bool want_wc = !is_sealed && (sqe.op_flags & abi::kMapWc) != 0u &&
                         ((t->caps & (kCapConsole | kCapBlk | kCapNet)) != 0u || task_owns_pci_dev(t->pid));
    const uint32_t map_flags = is_sealed
        ? (hal::kMapRead | ((sqe.op_flags & abi::kProtExec) ? hal::kMapExec : 0u))
        : (hal::kMapRead | hal::kMapWrite | (want_wc ? (hal::kMapDevice | hal::kMapWriteCombine) : 0u));
    invalidate_pinned_rings(process_of(t), va, va + static_cast<hal::VirtAddr>(map_bytes));
    for (size_t p = 0; p < map_pages; ++p) {
        const hal::PhysAddr pa = shm_page_pa(sid, p);
        if (pa == 0 || !g_hal->aspace_map_page(t->aspace, va + p * page_sz, pa, map_flags)) {
            for (size_t j = 0; j < p; ++j) g_hal->aspace_map_page(t->aspace, va + j * page_sz, 0, 0);
            vm.shm_drop_if_unused(sid);
            return abi::kErrInval;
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
    return report_va(va, map_pages);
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
            for (size_t p = 0; p < np; ++p) {
                g_hal->aspace_map_page(t->aspace, va + p * page_sz, 0, 0);
            }
            tlb_shootdown_broadcast(t->aspace);
        }
        r->va = 0;
        r->pages = 0;
        r->guard = 0;
        ++ref_dec;
    }
    if (r && r->owned) {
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
        const uint32_t sid = sqe.handle;
        kern::ShmRef* ref = process_of(t).vm.shm(sid);
        if (!ref || !ref->owned) {
            return abi::kErrInval;
        }
        const uint32_t page_sz = g_boot->page_size;
        uint32_t drop_refs = 1; // creator's owned ref
        if (ref->va != 0) {
            const hal::VirtAddr old_va = ref->va;
            const size_t np = ref->pages;
            invalidate_pinned_rings(process_of(t), old_va, old_va + static_cast<hal::VirtAddr>(np * page_sz));
            for (size_t p = 0; p < np; ++p) {
                g_hal->aspace_map_page(t->aspace, old_va + p * page_sz, 0, 0);
            }
            tlb_shootdown_broadcast(t->aspace);
            ref->va = 0;
            ref->pages = 0;
            ref->guard = 0;
            ref->flags = 0;
            ++drop_refs; // also drop the temporary writable mapping ref
        }
        uint32_t canonical = 0;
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
                if (!o || o->sealed) return abi::kErrInval;
                if (g_hal->icache_sync) {
                    for (size_t p = 0; p < o->npages; ++p) {
                        g_hal->icache_sync(o->page(p), page_sz);
                    }
                }
                o->sealed = true;
                o->given_up = true;
                o->cache_tag = tag;
                for (size_t i = 0; i <= sqe.len; ++i) o->cache_key[i] = key[i];
                ++o->refs; // permanent cache pin across processes
                canonical = sid;
            }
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
    for (const kern::ShmRef& r : t.vm.shms) {
        if (r.va == 0 || aspace == hal::kInvalidAspace) continue;
        invalidate_pinned_rings(t, r.va, r.va + static_cast<hal::VirtAddr>(r.pages) * page_sz);
        for (size_t p = 0; p < r.pages; ++p) {
            g_hal->aspace_map_page(aspace, r.va + p * page_sz, 0, 0);
        }
        unmapped_any = true;
    }
    if (unmapped_any) tlb_shootdown_broadcast(aspace);
    for (const kern::ShmRef& r : t.vm.shms) {
        const uint32_t n = (r.va != 0 ? 1u : 0u) + (r.owned && !(keep && r.dma) ? 1u : 0u);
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
        return g_boot->user_vbase + 0x400000u; // +4 MiB: cleanly above ELF + low SHM/MMIO
    }
    return g_boot ? (g_boot->user_vbase + 0x140000u) : 0;
}

// Keep the driver name exported in /dev/pci in sync with the owner.
// devmgr only considers unbound functions for automatic driver startup.
void release_pci_bindings(uint32_t pid) {
    if (pid == 0) return;
    for (size_t i = 0; i < g_pci_devs.size(); ++i) {
        PciDevice& d = g_pci_devs[i];
        const bool bound = d.owner_pid == pid;
        if (!bound && d.dma_pid != pid) continue;
        if (bound || d.owner_pid == 0) pci_stop_dma(d);
        if (d.dma_pid == pid) d.dma_pid = 0;
        if (!bound) continue;
        d.owner_pid = 0;
        d.driver[0] = '\0';
    }
}

bool vma_range_overlaps(const Task* t, hal::VirtAddr start, hal::VirtAddr end) {
    return process_of(t).vm.overlaps(start, end, g_boot->page_size);
}

// First fit: the lowest VA at or above start_va where reserve_bytes are free in t's address space.
// Each step skips past one conflicting mapping, so the search always terminates.
bool find_free_va_range(const Task* t, hal::VirtAddr start_va, size_t reserve_bytes,
                        hal::VirtAddr guard_limit, hal::VirtAddr* out_va) {
    const uint32_t page_sz = g_boot->page_size;
    if (reserve_bytes == 0) return false;
    const Task& m = process_of(t);
    hal::VirtAddr va = (start_va + page_sz - 1u) & ~static_cast<hal::VirtAddr>(page_sz - 1u);
    if (va < start_va) return false;
    for (;;) {
        if (va + reserve_bytes < va || va + reserve_bytes > guard_limit) return false;
        hal::VirtAddr next = 0;
        if (!va_range_conflict(m, va, static_cast<hal::VirtAddr>(reserve_bytes), &next)) {
            *out_va = va;
            return true;
        }
        next = (next + page_sz - 1u) & ~static_cast<hal::VirtAddr>(page_sz - 1u);
        if (next <= va) return false;
        va = next;
    }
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
    if (!vm.vmas.reserve(vm.vmas.size() + 1)) return fail(abi::kErrNoMem);
    size_t i = 0;
    for (; i < n; ++i) {
        uint32_t id;
        if (!copy_from_user(&id, static_cast<hal::VirtAddr>(reply.addr + i * sizeof(id)), sizeof(id))) break;
        hal::PhysAddr pa;
        {
            kern::SpinLockGuard guard(g_shm_lock);
            const ShmObject* o = shm_obj_locked(id);
            if (!o || o->owner != g_tasks[process_idx()].pid || o->npages != 1 || o->sealed || o->given_up ||
                !g_pmm.retain_page(o->pa0)) break;
            pa = o->pa0;
        }
        if (!map_filled_page(client.aspace, v.start + i * page, pa, v.flags & (hal::kMapRead | hal::kMapWrite))) {
            g_pmm.free_page(pa);
            break;
        }
    }
    if (i == n && vm.insert(v, page)) return 0;
    hal::PhysAddr defer[64];
    size_t defer_n = 0;
    auto flush_defer = [&]() {
        if (!defer_n) return;
        tlb_shootdown_broadcast(client.aspace);
        for (size_t d = 0; d < defer_n; ++d) g_pmm.free_page(defer[d]);
        defer_n = 0;
    };
    while (i) {
        const auto va = v.start + --i * page;
        hal::PhysAddr pa = 0;
        if (g_hal->aspace_query_page(client.aspace, va, &pa, nullptr) && pa) {
            g_hal->aspace_map_page(client.aspace, va, 0, 0);
            if (defer_n == 64) flush_defer();
            defer[defer_n++] = pa;
        }
    }
    flush_defer();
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
    const uint32_t page_sz = g_boot->page_size;
    const bool use_vma = (g_hal->aspace_query_page != nullptr);
    const uint64_t max_map_len = static_cast<uint64_t>(g_boot->user_vsize);
    if (sqe.len == 0 || sqe.len > max_map_len) {
        return abi::kErrInval;
    }
    // Enforce W^X on requested page protections (default prot bits == 0 -> R|W).
    const bool is_shared = (sqe.op_flags & abi::kMapShared) != 0;
    const bool is_file = (sqe.op_flags & abi::kMapFile) != 0;
    const bool is_guard = (sqe.op_flags & abi::kMapGuard) != 0;
    const bool is_lazy = (sqe.op_flags & abi::kMapLazy) != 0 && (!is_file || use_vma) && !is_shared;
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
            const uint32_t mi = process_of(t).fds[sqe.handle].service_idx;
            if (mi >= g_boot->module_count) return abi::kErrBadFd;
            file_mod = &g_boot->modules[mi];
            file_mod_idx = mi;
            file_off = static_cast<size_t>(sqe.aux[1]);
        } else if (use_vma && process_of(t).fds[sqe.handle].kind == FdKind::kService) {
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
    if (!is_lazy && !may_take(t, num_pages)) return abi::kErrNoMem;
    const size_t reserve_pages = num_pages + (is_guard ? 1u : 0u);
    const size_t map_bytes = static_cast<size_t>(map_bytes64);
    const size_t reserve_bytes = static_cast<size_t>(reserve_bytes64);
    // Reserve top 16 pages for stack growth + 1 unmapped guard page below it.
    const hal::VirtAddr guard_limit = user_mmap_limit();
    hal::VirtAddr base_va = static_cast<hal::VirtAddr>(sqe.addr);
    Task& m = process_of(t);
    if (base_va == 0) {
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
        if (!svc || !svc->maps || svc->remote_cpu || !fd.server_fid || is_guard || (map_flags & hal::kMapExec))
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
        // Reserve the list slot first so the insert below cannot fail after the pages are mapped.
        if (!m.vm.vmas.reserve(m.vm.vmas.size() + 1u)) return abi::kErrNoMem;
        uint8_t vflags = static_cast<uint8_t>(map_flags);
        if (is_shared) vflags |= kPageFlagShared;
        if (is_lazy)   vflags |= kPageFlagLazy;
        if (!is_lazy) {
            for (size_t i = 0; i < num_pages; ++i) {
                hal::PhysAddr pa = g_pmm.alloc_page(kern::PageUse::kUser);
                if (pa == 0 && swap_try_reclaim_one()) pa = g_pmm.alloc_page(kern::PageUse::kUser);
                if (pa == 0) {
                    for (size_t j = 0; j < i; ++j) {
                        hal::PhysAddr rpa = 0;
                        if (g_hal->aspace_query_page(t->aspace, base_va + j * page_sz, &rpa, nullptr) && rpa != 0) {
                            g_hal->aspace_map_page(t->aspace, base_va + j * page_sz, 0, 0);
                            g_pmm.free_page(rpa);
                        }
                    }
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
                    for (size_t j = 0; j < i; ++j) {
                        hal::PhysAddr rpa = 0;
                        if (g_hal->aspace_query_page(t->aspace, base_va + j * page_sz, &rpa, nullptr) && rpa != 0) {
                            g_hal->aspace_map_page(t->aspace, base_va + j * page_sz, 0, 0);
                            g_pmm.free_page(rpa);
                        }
                    }
                    return abi::kErrNoMem;
                }
            }
        }
        m.vm.insert(Vma{is_file ? VmaKind::kFile : VmaKind::kAnon, vflags, static_cast<uint8_t>(is_guard ? 1u : 0u),
                        file_svc_fd, static_cast<uint32_t>(file_off), file_mod_idx, base_va,
                        static_cast<hal::VirtAddr>(base_va + map_bytes)}, page_sz);
        if (!is_lazy) swap_maybe_reclaim();
    } else {
        kern::PageArray& owned = m.owned;
        if (!owned.reserve(g_pmm, owned.size() + num_pages)) {
            return abi::kErrNoMem;
        }
        const size_t base_owned = owned.size();
        auto rollback_owned = [&](size_t count) {
            for (size_t j = 0; j < count; ++j) {
                const size_t idx = base_owned + j;
                if (owned[idx].pa != 0) {
                    g_hal->aspace_map_page(t->aspace, owned[idx].va, 0, 0);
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
    invalidate_pinned_rings(process_of(t), start_va, end_va);
    hal::PhysAddr defer_free[64];
    size_t defer_n = 0;
    bool shot_down = false;
    auto flush_deferred = [&]() {
        if (defer_n == 0) return;
        tlb_shootdown_broadcast(t->aspace);
        shot_down = true;
        for (size_t d = 0; d < defer_n; ++d) g_pmm.free_page(defer_free[d]);
        defer_n = 0;
    };
    size_t freed = 0;
    Task& m = process_of(t);
    swap_drop_range(m, start_va, end_va);
    if (g_hal->aspace_query_page != nullptr) {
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
                if (right.kind == VmaKind::kFile || right.kind == VmaKind::kMapped) {
                    right.file_off += static_cast<uint32_t>(hi - v.start);
                }
                if (!vmas.insert(i + 1u, right)) {
                    flush_deferred();
                    if (freed > 0 && !shot_down) tlb_shootdown_broadcast(t->aspace);
                    return abi::kErrNoMem;
                }
                vmas[i].end = lo;
                vmas[i].has_guard = 0;
            }
            for (hal::VirtAddr va = lo; va < hi; va += page_sz) {
                hal::PhysAddr pa = 0;
                if (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0) {
                    g_hal->aspace_map_page(t->aspace, va, 0, 0);
                    if (defer_n == 64) flush_deferred();
                    defer_free[defer_n++] = pa;
                }
                ++freed;
            }
            if (v.kind == VmaKind::kMapped) {
                flush_deferred();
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
            } else if (hi == v.end) {
                vmas[i].end = lo;
                vmas[i].has_guard = 0;
            }
            ++i;
        }
    }
    kern::PageArray& owned = m.owned;
    size_t kept = 0;
    for (size_t i = 0; i < owned.size(); ++i) {
        const kern::PageEntry e = owned[i];
        const bool is_lazy = (e.pa == 0 && (e.flags & kPageFlagLazy) != 0);
        if ((e.pa != 0 || is_lazy) && e.va >= start_va && e.va < end_va) {
            if (e.pa != 0) {
                g_hal->aspace_map_page(t->aspace, e.va, 0, 0);
                if (defer_n == 64) flush_deferred();
                defer_free[defer_n++] = e.pa;
            }
            ++freed;
            continue;
        }
        if (e.pa != 0 || e.va != 0) owned[kept++] = e;
    }
    owned.truncate(kept);
    flush_deferred();
    if (freed > 0) {
        if (!shot_down) tlb_shootdown_broadcast(t->aspace);
        return abi::kErrOk;
    }
    return abi::kErrInval;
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
    const size_t aligned_len = (static_cast<size_t>(sqe.len) + page_sz - 1u) & ~(static_cast<size_t>(page_sz) - 1u);
    const hal::VirtAddr start_va = static_cast<hal::VirtAddr>(sqe.addr);
    if (aligned_len == 0 || start_va + aligned_len < start_va) {
        return abi::kErrInval;
    }
    const hal::VirtAddr end_va = start_va + aligned_len;
    Task& m = process_of(t);
    for (size_t i = m.vm.first_end_above(start_va); i < m.vm.vmas.size() && m.vm.vmas[i].start < end_va; ++i) {
        const auto& v = m.vm.vmas[i];
        if (v.kind == VmaKind::kMapped && ((map_flags & hal::kMapExec) ||
            ((map_flags & hal::kMapWrite) && !v.writable_file))) return abi::kErrPerm;
    }
    if (map_flags == 0) { // only pages that were not touched yet can become inaccessible
        for (hal::VirtAddr va = start_va; va < end_va; va += page_sz) {
            const kern::Vma* v = m.vm.find(va);
            hal::PhysAddr pa = 0;
            if (!g_hal->aspace_query_page || !v || (v->flags & kPageFlagLazy) == 0 ||
                (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0)) return abi::kErrInval;
        }
    }
    invalidate_pinned_rings(m, start_va, end_va);
    ++m.page_changes;
    size_t updated = 0;
    if (g_hal->aspace_query_page != nullptr) {
        kern::Vec<Vma>& vmas = m.vm.vmas;
        size_t i = m.vm.first_end_above(start_va);
        while (i < vmas.size() && vmas[i].start < end_va) {
            // Split at the range boundaries so the new protection covers whole VMAs.
            const hal::VirtAddr cut = (vmas[i].start < start_va) ? start_va : (vmas[i].end > end_va ? end_va : 0);
            if (cut != 0) {
                Vma right = vmas[i];
                right.start = cut;
                if (right.kind == VmaKind::kFile || right.kind == VmaKind::kMapped) {
                    right.file_off += static_cast<uint32_t>(cut - vmas[i].start);
                }
                if (!vmas.insert(i + 1u, right)) {
                    if (updated > 0) tlb_shootdown_broadcast(t->aspace);
                    return abi::kErrNoMem;
                }
                vmas[i].end = cut;
                vmas[i].has_guard = 0;
                if (cut == start_va) {
                    ++i;
                    continue;
                }
            }
            Vma& v = vmas[i];
            const hal::VirtAddr lo = v.start, hi = v.end;
            const bool is_shared = (v.flags & kPageFlagShared) != 0;
            const bool is_cow = !is_shared && ((v.flags & kPageFlagCow) != 0);
            const uint32_t hw_flags = is_cow ? (map_flags & ~hal::kMapWrite) : map_flags;
            bool any_pg_cow = is_cow;
            for (hal::VirtAddr va = lo; va < hi; va += page_sz) {
                hal::PhysAddr pa = 0;
                if (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0) {
                    const bool pg_cow = is_cow || (!is_shared && g_pmm.ref_count(pa) > 1);
                    if (pg_cow) any_pg_cow = true;
                    const uint32_t pflags = pg_cow ? (map_flags & ~hal::kMapWrite) : hw_flags;
                    if (!map_filled_page(t->aspace, va, pa, pflags)) return abi::kErrInval;
                }
                ++updated;
            }
            uint8_t nf = static_cast<uint8_t>(map_flags);
            if (is_shared) nf |= kPageFlagShared;
            if (v.flags & kPageFlagLazy) nf |= kPageFlagLazy;
            if (any_pg_cow && (map_flags & hal::kMapWrite) != 0) nf |= kPageFlagCow;
            v.flags = nf;
            ++i;
        }
    }
    kern::PageArray& owned = m.owned;
    for (size_t i = 0; i < owned.size(); ++i) {
        if (owned[i].pa != 0 && owned[i].va >= start_va && owned[i].va < end_va) {
            const uint8_t cur_flags = owned[i].flags;
            const bool is_shared = (cur_flags & kPageFlagShared) != 0;
            const bool is_cow = !is_shared && (((cur_flags & kPageFlagCow) != 0) ||
                                               (g_pmm.ref_count(owned[i].pa) > 1));
            const uint32_t hw_flags = is_cow ? (map_flags & ~hal::kMapWrite) : map_flags;
            if (!map_filled_page(t->aspace, owned[i].va, owned[i].pa, hw_flags)) {
                return abi::kErrInval;
            }
            uint8_t new_flags = static_cast<uint8_t>(map_flags);
            if (is_shared) new_flags |= kPageFlagShared;
            if (is_cow && (map_flags & hal::kMapWrite) != 0) new_flags |= kPageFlagCow;
            owned[i].flags = new_flags;
            ++updated;
        }
    }
    if (updated > 0) {
        tlb_shootdown_broadcast(t->aspace);
        return abi::kErrOk;
    }
    return abi::kErrInval;
}

int32_t handle_remap(Task* t, const abi::Sqe& sqe) {
    if (!g_hal->aspace_query_page) return abi::kErrInval;
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.len == 0 || sqe.aux[0] == 0 || (sqe.addr & (page_sz - 1u)) != 0) return abi::kErrInval;
    const uint64_t old_bytes64 = (static_cast<uint64_t>(sqe.len) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    const uint64_t new_bytes64 = (static_cast<uint64_t>(sqe.aux[0]) + page_sz - 1ULL) & ~(static_cast<uint64_t>(page_sz) - 1ULL);
    if (old_bytes64 == 0 || new_bytes64 == 0 || old_bytes64 > g_boot->user_vsize || new_bytes64 > 64ULL * 1024 * 1024) {
        return abi::kErrInval;
    }
    const size_t old_bytes = static_cast<size_t>(old_bytes64);
    const size_t new_bytes = static_cast<size_t>(new_bytes64);

    const hal::VirtAddr old_va = static_cast<hal::VirtAddr>(sqe.addr);
    kern::VmMap& vm = process_of(t).vm;
    Vma* v = vm.find(old_va);
    if (!v || v->start != old_va || static_cast<size_t>(v->end - v->start) != old_bytes) return abi::kErrInval;

    if (v->kind == VmaKind::kMapped) return abi::kErrNotImpl;
    // In-place shrink: free tail pages directly without moving the VMA
    if (new_bytes <= old_bytes) {
        if (new_bytes < old_bytes) {
            invalidate_pinned_rings(process_of(t), old_va + new_bytes, old_va + old_bytes);
        }
        hal::PhysAddr defer_free[64];
        size_t defer_n = 0;
        bool shot_down = false;
        auto flush_deferred = [&]() {
            if (defer_n == 0) return;
            tlb_shootdown_broadcast(t->aspace);
            shot_down = true;
            for (size_t d = 0; d < defer_n; ++d) g_pmm.free_page(defer_free[d]);
            defer_n = 0;
        };
        for (hal::VirtAddr va = old_va + new_bytes; va < old_va + old_bytes; va += page_sz) {
            hal::PhysAddr pa = 0;
            if (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0) {
                g_hal->aspace_map_page(t->aspace, va, 0, 0);
                if (defer_n == 64) flush_deferred();
                defer_free[defer_n++] = pa;
            }
        }
        v->end = old_va + new_bytes;
        swap_drop_range(process_of(t), old_va + new_bytes, old_va + old_bytes);
        flush_deferred();
        if (new_bytes < old_bytes && !shot_down) {
            tlb_shootdown_broadcast(t->aspace);
        }
        if (sqe.aux[1] != 0) {
            const uint64_t va64 = static_cast<uint64_t>(old_va);
            if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &va64, sizeof(va64))) return abi::kErrPerm;
        }
        return abi::kErrOk;
    }

    const hal::VirtAddr guard_limit = user_mmap_limit();
    const size_t reserve_bytes = new_bytes + (v->has_guard ? page_sz : 0u);
    if (reserve_bytes < new_bytes) return abi::kErrInval;
    // Grow in place when the range behind the VMA (and its guard page) is free.
    const hal::VirtAddr tail = v->end + (v->has_guard ? page_sz : 0u);
    const hal::VirtAddr new_ext_end = old_va + reserve_bytes;
    hal::VirtAddr conflict_end = 0;
    if (new_ext_end > old_va && new_ext_end <= guard_limit &&
        !va_range_conflict(process_of(t), tail, new_ext_end - tail, &conflict_end)) {
        v->end = old_va + new_bytes;
        v->flags |= kPageFlagLazy;
        if (sqe.aux[1] != 0) {
            const uint64_t va64 = static_cast<uint64_t>(old_va);
            if (!copy_to_user(static_cast<hal::VirtAddr>(sqe.aux[1]), &va64, sizeof(va64))) return abi::kErrPerm;
        }
        return abi::kErrOk;
    }

    // Otherwise relocate zero-copy to a fresh VA range (preserving all resident physical frames).
    hal::VirtAddr new_va = 0;
    if (!find_free_va_range(t, vm.mmap_base ? vm.mmap_base : default_mmap_base(), reserve_bytes, guard_limit, &new_va)) {
        return abi::kErrNoMem;
    }

    for (size_t off = 0; off < old_bytes; off += page_sz) {
        hal::PhysAddr pa = 0;
        uint32_t hw_flags = 0;
        if (g_hal->aspace_query_page(t->aspace, old_va + off, &pa, &hw_flags) && pa != 0) {
            if (!g_hal->aspace_map_page(t->aspace, new_va + off, pa, hw_flags)) {
                // Roll back any pages already moved
                for (size_t r = 0; r < off; r += page_sz) {
                    hal::PhysAddr rpa = 0;
                    if (g_hal->aspace_query_page(t->aspace, new_va + r, &rpa, nullptr) && rpa != 0) {
                        g_hal->aspace_map_page(t->aspace, new_va + r, 0, 0);
                    }
                }
                return abi::kErrNoMem;
            }
        }
    }
    invalidate_pinned_rings(process_of(t), old_va, old_va + old_bytes);
    for (size_t off = 0; off < old_bytes; off += page_sz) {
        g_hal->aspace_map_page(t->aspace, old_va + off, 0, 0);
    }
    // Re-insert at the new position to keep the list sorted; erasing first frees the slot.
    Vma moved = *v;
    vm.vmas.erase(static_cast<size_t>(v - vm.vmas.begin()));
    moved.start = new_va;
    moved.end   = new_va + new_bytes;
    moved.flags |= kPageFlagLazy; // Grown tail pages fault in on demand
    vm.insert(moved, page_sz);
    (void)swap_remap_range(process_of(t), old_va, new_va, old_bytes, new_bytes);
    tlb_shootdown_broadcast(t->aspace);
    if (sqe.aux[1] != 0) {
        const uint64_t va64 = static_cast<uint64_t>(new_va);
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
    if (!g_hal->aspace_query_page) return abi::kErrOk;
    const uint32_t page_sz = g_boot->page_size;
    if (sqe.op_flags == abi::kAdvCacheFlush) {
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
        while (page < end_va) {
            hal::PhysAddr pa = 0;
            if (!g_hal->aspace_query_page(t->aspace, page, &pa, nullptr) || pa == 0) return abi::kErrNoEnt;
            const hal::VirtAddr run_va = page;
            const hal::PhysAddr run_pa = pa;
            hal::VirtAddr next = page + page_sz;
            hal::PhysAddr next_pa = pa + page_sz;
            while (next < end_va) {
                hal::PhysAddr npa = 0;
                if (!g_hal->aspace_query_page(t->aspace, next, &npa, nullptr) || npa == 0) return abi::kErrNoEnt;
                if (npa != next_pa) break;
                next += page_sz;
                next_pa += page_sz;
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
        invalidate_pinned_rings(process_of(t), start_va, end_va);
        hal::PhysAddr defer_free[64];
        size_t defer_n = 0;
        bool shot_down = false;
        auto flush_deferred = [&]() {
            if (defer_n == 0) return;
            tlb_shootdown_broadcast(t->aspace);
            shot_down = true;
            for (size_t d = 0; d < defer_n; ++d) g_pmm.free_page(defer_free[d]);
            defer_n = 0;
        };
        for (size_t i = vm.first_end_above(start_va); i < vm.vmas.size() && vm.vmas[i].start < end_va; ++i) {
            Vma& v = vm.vmas[i];
            if (v.kind != VmaKind::kAnon || (v.flags & kPageFlagShared) != 0) continue;
            const hal::VirtAddr lo = (start_va > v.start) ? start_va : v.start;
            const hal::VirtAddr hi = (end_va < v.end) ? end_va : v.end;
            swap_drop_range(process_of(t), lo, hi);
            for (hal::VirtAddr va = lo; va < hi; va += page_sz) {
                hal::PhysAddr pa = 0;
                if (g_hal->aspace_query_page(t->aspace, va, &pa, nullptr) && pa != 0) {
                    g_hal->aspace_map_page(t->aspace, va, 0, 0);
                    if (defer_n == 64) flush_deferred();
                    defer_free[defer_n++] = pa;
                }
            }
            v.flags |= kPageFlagLazy;
        }
        flush_deferred();
        if (!shot_down) tlb_shootdown_broadcast(t->aspace);
        return abi::kErrOk;
    }
    if (sqe.op_flags == abi::kAdvWillNeed) {
        for (size_t i = vm.first_end_above(start_va); i < vm.vmas.size() && vm.vmas[i].start < end_va; ++i) {
            Vma& v = vm.vmas[i];
                        const hal::VirtAddr lo = (start_va > v.start) ? start_va : v.start;
            const hal::VirtAddr hi = (end_va < v.end) ? end_va : v.end;
            const uint32_t mflags = static_cast<uint32_t>(v.flags & (hal::kMapRead | hal::kMapWrite | hal::kMapExec));
            for (hal::VirtAddr va = lo; va < hi; va += page_sz) {
                if (!g_hal->aspace_query_page(t->aspace, va, nullptr, nullptr)) {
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
    if (parent->ending) return abi::kErrAgain;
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
    t.blocked_xcore = false;
    t.pending_ipc_done = false;
    t.pending_ipc_status = 0;
    t.pending_ipc_svc = 0;
    t.owned.clear(g_pmm);
    t.pinned_ring_va = 0;
    t.pinned_ring_ptr = nullptr;
    release_task_strings(t);
    t.reserve_stdio = parent->reserve_stdio;
    t.pending_path_shm = 0;
    for (size_t i = 0; i < sizeof(t.name); ++i) t.name[i] = parent->name[i];
    t.vm.release();
    t.blocked_req_owner = 0;
    t.cpu_ticks = 0;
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
    t.code_lo = t.code_hi = 0;
    t.fds.release();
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

PageFault fault_user_page(Task* t, hal::VirtAddr page_va, bool for_write) {
    const uint32_t page_sz = g_boot->page_size;
    Task& vt = process_of(t);
    // 1. VMA-backed demand paging (lazy anon, lazy stack, demand-paged file) & VMA CoW write faults.
    const size_t vi = vt.vm.first_extent_above(page_va, page_sz);
    if (g_hal->aspace_query_page != nullptr && vi < vt.vm.vmas.size() && vt.vm.vmas[vi].start <= page_va) {
        Vma& v = vt.vm.vmas[vi];
        if (v.has_guard && page_va == v.end) return PageFault::kRefused; // Guard page: always trap!
        const uint32_t orig_flags = static_cast<uint32_t>(v.flags & (hal::kMapRead | hal::kMapWrite | hal::kMapExec));
        if (orig_flags == 0 || (for_write && (orig_flags & hal::kMapWrite) == 0)) return PageFault::kRefused;
        hal::PhysAddr old_pa = 0;
        uint32_t hw_flags = 0;
        if (g_hal->aspace_query_page(t->aspace, page_va, &old_pa, &hw_flags) && old_pa != 0) {
            // Resident page: resolve CoW write fault if VMA is writable + CoW
            if ((v.flags & kPageFlagCow) != 0 && (orig_flags & hal::kMapWrite) != 0 &&
                (hw_flags & hal::kMapWrite) == 0) {
                if (g_pmm.ref_count(old_pa) <= 1) {
                    g_hal->aspace_map_page(t->aspace, page_va, old_pa, orig_flags);
                    ++g_cow_faults;
                    return PageFault::kResolved;
                }
                if (swap_should_throttle(t) && !swap_try_reclaim_one()) return PageFault::kSwapReclaim;
                hal::PhysAddr new_pa = g_pmm.alloc_page(kern::PageUse::kUser);
                if (new_pa == 0 && swap_try_reclaim_one()) new_pa = g_pmm.alloc_page(kern::PageUse::kUser);
                if (new_pa == 0) return swap_should_throttle(t) ? PageFault::kSwapReclaim : PageFault::kNoPage;
                if (g_hal->copy_from_user(g_fork_page_buf, page_va, page_sz)) {
                    g_hal->phys_write(new_pa, g_fork_page_buf, page_sz);
                    if (g_hal->aspace_map_page(t->aspace, page_va, new_pa, orig_flags)) {
                        tlb_shootdown_broadcast(t->aspace);
                        g_pmm.free_page(old_pa);
                        ++g_cow_faults;
                        swap_maybe_reclaim();
                        return PageFault::kResolved;
                    }
                }
                g_pmm.free_page(new_pa);
            }
            return PageFault::kRefused;
        }
        // Swapped-out anonymous page: must be faulted in asynchronously from swap storage.
        if (vt.vm.swap_find(page_va) != 0) return PageFault::kSwapIn;
        if (swap_should_throttle(t) && !swap_try_reclaim_one()) return PageFault::kSwapReclaim;
        // Non-resident page inside VMA: demand-zero or demand-paged file fill
        hal::PhysAddr new_pa = g_pmm.alloc_page(kern::PageUse::kUser);
        if (new_pa == 0 && swap_try_reclaim_one()) new_pa = g_pmm.alloc_page(kern::PageUse::kUser);
        if (new_pa == 0) return swap_should_throttle(t) ? PageFault::kSwapReclaim : PageFault::kNoPage;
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
            ++g_demand_faults;
            if (page_va >= user_stack_low()) ++g_stack_grows;
            swap_maybe_reclaim();
            return PageFault::kResolved;
        }
        g_pmm.free_page(new_pa);
        return PageFault::kNoPage; // for the page table
    }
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
            const hal::PhysAddr new_pa = g_pmm.alloc_page(kern::PageUse::kUser);
            if (new_pa == 0) return PageFault::kNoPage;
            if (g_hal->copy_from_user(g_fork_page_buf, page_va, page_sz)) {
                g_hal->phys_write(new_pa, g_fork_page_buf, page_sz);
                if (g_hal->aspace_map_page(t->aspace, page_va, new_pa, orig_flags)) {
                    tlb_shootdown_broadcast(t->aspace);
                    g_pmm.free_page(old_pa);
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
            const hal::PhysAddr new_pa = g_pmm.alloc_page(kern::PageUse::kUser);
            if (new_pa == 0) return PageFault::kNoPage;
            g_hal->phys_zero(new_pa, page_sz);
            if (map_filled_page(t->aspace, page_va, new_pa, orig_flags)) {
                vt.owned[i].pa = new_pa;
                vt.owned[i].flags = static_cast<uint8_t>(orig_flags);
                ++g_demand_faults;
                return PageFault::kResolved;
            }
            g_pmm.free_page(new_pa);
            return PageFault::kNoPage; // for the page table
        }
    }
    return PageFault::kRefused;
}

// Another thread resolved the same fault first, or this CPU had an old translation: try the access again. The page
// comes back here without a change in between when the access itself is not allowed.
bool fault_was_raced(Task* t, hal::VirtAddr page_va) {
    hal::PhysAddr pa = 0;
    uint32_t flags = 0;
    if (!g_hal->aspace_query_page || !g_hal->aspace_query_page(t->aspace, page_va, &pa, &flags) || pa == 0) return false;
    const uint32_t changes = process_of(t).page_changes;
    if (t->raced_page == page_va && t->raced_changes == changes) return false;
    t->raced_page = page_va;
    t->raced_changes = changes;
    return g_hal->aspace_map_page(t->aspace, page_va, pa, flags); // drops the old translation
}

bool fault_user_range(Task* t, hal::VirtAddr va, size_t len, bool for_write) {
    if (!t || len == 0) return false;
    const hal::VirtAddr end = va + len;
    if (end < va) return false;
    const hal::VirtAddr ubase = g_boot->user_vbase;
    const hal::VirtAddr uend = ubase + g_boot->user_vsize;
    if (va < ubase || end > uend) return false;
    const uint32_t page_sz = g_boot->page_size;
    hal::VirtAddr page_va = va & ~static_cast<hal::VirtAddr>(page_sz - 1u);
    while (page_va < end) {
        bool resident = false;
        if (g_hal->aspace_query_page != nullptr) {
            hal::PhysAddr pa = 0;
            uint32_t hw_flags = 0;
            if (g_hal->aspace_query_page(t->aspace, page_va, &pa, &hw_flags) && pa != 0 &&
                (!for_write || (hw_flags & hal::kMapWrite) != 0)) {
                resident = true;
            }
        }
        if (!resident) {
            if (fault_user_page(t, page_va, for_write) != PageFault::kResolved) return false;
            ++process_of(t).page_changes;
        }
        const hal::VirtAddr next = page_va + page_sz;
        if (next < page_va) break;
        page_va = next;
    }
    return true;
}

hal::PhysAddr pmm_alloc_pt_page() {
    const hal::PhysAddr pa = g_pmm.alloc_page(kern::PageUse::kPageTable);
    if (pa != 0) __atomic_fetch_add(&g_pt_pages_alloc, 1u, __ATOMIC_RELAXED);
    return pa;
}

void pmm_free_pt_page(hal::PhysAddr pa) {
    if (pa != 0) {
        if (g_pt_pages_alloc > 0) --g_pt_pages_alloc;
        g_pmm.free_page(pa);
    }
}

} // namespace kern_int
