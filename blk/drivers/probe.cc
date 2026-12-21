// Block device discovery and multi-disk probe dispatcher
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/pci_client.h"
#include "common/read_all.h"
#include "drivers/blk_drv.h"
#include "scsi/scsi.h"

namespace blk {
namespace {

using PciProbe = BlkDev* (*)(abi::IoRing&, const abi::PciDevInfo&);

struct PciBlkDriverEntry {
    uint16_t vendor;
    uint16_t device;
    PciProbe probe;
};

constexpr PciBlkDriverEntry kPciBlkDrivers[] = {
    {abi::kPciVendVirtio, abi::kPciDevVirtioBlkLegacy, probe_virtio_blk_pci},
    {abi::kPciVendVirtio, abi::kPciDevVirtioBlkModern, probe_virtio_blk_pci},
    {abi::kPciVendVirtio, 0x1004u,                     scsi::probe_virtio_scsi_pci},
    {abi::kPciVendVirtio, 0x1048u,                     scsi::probe_virtio_scsi_pci},
    {0x1B36u,             0x0010u,                     probe_nvme_pci},
    {abi::kPciVendIntel,  abi::kPciDevIntelIch9Ahci,   probe_ahci_pci},
};

// Drivers by class and subclass, in their order; each looks at the device itself.
struct ClassDriver {
    const char* cls;
    PciProbe probe;
};

constexpr ClassDriver kControllers[] = {
    {"cls=01:06", probe_ahci_pci},
    {"cls=01:08", probe_nvme_pci},
    {"cls=01:00", scsi::probe_esp_pci},
    {"cls=01:00", scsi::probe_lsi53c8xx_pci},
    {"cls=01:00", scsi::probe_aic7xxx_pci},
    {"cls=08:05", probe_sdhci_pci},
};
constexpr ClassDriver kFireWire[] = {{"cls=0c:00", sbp2::probe_sbp2_pci}};
constexpr ClassDriver kIde[] = {{"cls=01:01", probe_pata_pci}};

struct Finder {
    abi::IoRing& ring;
    usr::Vec<BlkDev*>* out;
    size_t max;
    uint32_t pid;

    bool full() const {
        size_t n = 0;
        // Several ports of the same PCI function share one controller.
        for (size_t i = 0; i < out->size(); ++i) {
            const BlkDev* d = (*out)[i];
            if (d->usb_id) continue;
            bool counted = false;
            if (d->pci_bdf != kNoPci)
                for (size_t j = 0; j < i; ++j) if ((*out)[j]->pci_bdf == d->pci_bdf) counted = true;
            if (!counted) ++n;
        }
        return n >= max;
    }
    bool in_use(uint32_t bdf) const {
        for (const BlkDev* d : *out) if (d->pci_bdf == bdf) return true;
        return false;
    }
    // Takes a disk if its controller can be bound to this server.
    bool add(BlkDev* d, uint32_t bdf) {
        if (!d) return false;
        d->pci_bdf = bdf;
        char row[8];
        if (bdf != kNoPci) usr::pci_format_bdf(row, bdf);
        const bool ours = bdf == kNoPci || usr::pci_bind(ring, row, "blk-srv", pid) >= 0 || !d->release;
        if (ours && out->push(d)) return true;
        if (d->release) d->release(d, ring);
        return false;
    }
    uint32_t ports(uint32_t bdf) const {
        uint32_t mask = 0;
        for (const BlkDev* d : *out) if (d->pci_bdf == bdf) mask |= d->ahci_port;
        return mask;
    }
    bool ahci(uint32_t bdf, AhciProbe mode) {
        const uint32_t claimed = ports(bdf);
        abi::PciDevInfo info{};
        if (usr::pci_map(ring, bdf, &info) != 0 || (info.owner_pid && info.owner_pid != pid)) return false;
        const size_t first = out->size();
        if (!probe_ahci_ports(ring, info, *out, mode, claimed)) return false;
        char row[8];
        usr::pci_format_bdf(row, bdf);
        if (!claimed && usr::pci_bind(ring, row, "blk-srv", pid) < 0) {
            while (out->size() > first) {
                BlkDev* d = (*out)[out->size() - 1];
                out->pop();
                d->release(d, ring);
            }
            return false;
        }
        for (size_t i = first; i < out->size(); ++i) (*out)[i]->pci_bdf = bdf;
        return true;
    }
    bool probe(uint32_t bdf, PciProbe driver) {
        abi::PciDevInfo info{};
        if (usr::pci_map(ring, bdf, &info) != 0 || (info.owner_pid && info.owner_pid != pid)) return false;
        return add(driver(ring, info), bdf);
    }
    // Tries the drivers on every controller in the text of /dev/pci that is free.
    template <size_t N>
    void probe_rows(const char* p, const ClassDriver (&drivers)[N], bool by_id) {
        usr::for_each_pci_row(p, [&](const usr::PciRow& r) {
            if (full()) return false;
            if (r.len < 27 || in_use(r.bdf)) return true;
            const PciBlkDriverEntry* exact = nullptr;
            for (const PciBlkDriverEntry& e : kPciBlkDrivers) if (e.vendor == r.vendor && e.device == r.device) exact = &e;
            if (exact) {
                if (by_id && exact->probe == probe_ahci_pci) (void)ahci(r.bdf, AhciProbe::Active);
                else if (by_id) (void)probe(r.bdf, exact->probe);
                return true;
            }
            for (const ClassDriver& d : drivers) {
                if (__builtin_memcmp(r.line + 18, d.cls, 9) != 0) continue;
                if (d.probe == probe_ahci_pci ? ahci(r.bdf, AhciProbe::Active) : probe(r.bdf, d.probe)) break;
            }
            return true;
        });
    }
};

} // namespace

bool probe_blk_all(abi::IoRing& ring, usr::Vec<BlkDev*>* out, size_t max, uint32_t pid, bool scan) {
    Finder f{ring, out, max, pid};
    if (!scan) {
        usr::for_each_platform_dev(ring, [&](uint32_t i, const abi::PlatformDevInfo& dev) {
            if (f.full()) return false;
            if (dev.kind == abi::kPlatformSunxiMmc) (void)f.add(probe_sunxi_mmc(ring, dev, i), kNoPci);
            else if (dev.kind == abi::kPlatformSdhci) (void)f.add(probe_sdhci_platform(ring, dev), kNoPci);
            else if (dev.kind == abi::kPlatformDwMmc) (void)f.add(probe_dw_mmc(ring, dev), kNoPci);
            return true;
        });
        // 0. Prefer a standalone isolated raw-block driver server (/dev/rawblk0) if present.
        (void)f.add(probe_blk_ipc(ring), kNoPci);

        // 1. The device of the BootInfo (riscv64/aarch64 virtio-mmio, ppc PCI-MMIO), which the PCI bus may list as well
        abi::BlkDevInfo info{};
        if (!f.full() &&
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kDevMap, 0, reinterpret_cast<uintptr_t>(&info), sizeof(info), 1, 100)) == 0 &&
            info.present != 0) {
            const abi::PciDevInfo pci = usr::pci_info_of(info);
            const uint32_t bdf = info.pci_bdf ? info.pci_bdf - 1u : kNoPci;
            if (info.io_port != 0) (void)f.add(probe_virtio_blk_pci(ring, pci), bdf);
            else if (info.mmio_va != 0) (void)f.add(probe_virtio_blk_mmio(ring, static_cast<uintptr_t>(info.mmio_va), pci), bdf);
        }
    }

    usr::Vec<char> pci;
    const bool has_pci = usr::read_all(ring, "/dev/pci", pci);
    if (scan && has_pci) usr::for_each_pci_row(pci.data(), [&](const usr::PciRow& r) {
        if (f.ports(r.bdf)) (void)f.ahci(r.bdf, AhciProbe::Active);
        return true;
    });
    if (has_pci) f.probe_rows(pci.data(), kControllers, true);
    constexpr uint32_t kServiceMs = 10000;
    if ((scan || (has_pci && !f.full())) && usb_disks_attach(ring, scan ? 0u : kServiceMs)) usb_disks_find(out, true);
    if (has_pci && !scan) f.probe_rows(pci.data(), kFireWire, false); // its host controller driver starts once only
    if (has_pci) f.probe_rows(pci.data(), kIde, false);
    if (!scan && !f.full()) (void)f.add(probe_floppy_isa(ring), kNoPci);

    // Empty SATA sockets must not displace a boot disk or the fallback ramdisk.
    const bool found = !out->empty();
    if (has_pci) usr::for_each_pci_row(pci.data(), [&](const usr::PciRow& r) {
        if (r.len >= 27 && __builtin_memcmp(r.line + 18, "cls=01:06", 9) == 0 &&
            (f.ports(r.bdf) || (!f.full() && !f.in_use(r.bdf))))
            (void)f.ahci(r.bdf, AhciProbe::Empty);
        return true;
    });
    return found;
}

} // namespace blk
