// PCI AHCI SATA host controller block driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "common/klog.h"
#include "drivers/blk_drv.h"
#include "scsi/scsi.h"
#include "usr/usr.h"

namespace blk {
namespace {

struct AhciCmdHeader {
    uint16_t flags; // bits 4:0 = CFL (in dwords), bit 6 = W (write)
    uint16_t prdtl; // number of PRDT entries
    uint32_t prdbc; // bytes transferred
    uint32_t ctba;  // Command Table Base Address (low)
    uint32_t ctbau; // Command Table Base Address (high)
    uint32_t rsv[4];
};

struct AhciPrdtEntry {
    uint32_t dba;   // Data Base Address (low)
    uint32_t dbau;  // Data Base Address (high)
    uint32_t rsv;
    uint32_t dbc;   // Byte count - 1 (bits 21:0)
};

constexpr uint32_t kLinkEvents = (1u << 16) | (1u << 26); // PxSERR.DIAG.N and X
constexpr size_t kAhciMaxPrdt = 16;

struct AhciCmdTable {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t rsv[48];
    AhciPrdtEntry prdt[kAhciMaxPrdt];
};

struct ControllerId { uint16_t vendor, device; };

struct AhciDev {
    BlkDev base;
    uint32_t index = 0;
    ControllerId controller{};
    uintptr_t abar = 0;
    uintptr_t port = 0;
    bool marvell9172 = false;
    DmaMem    mem;
    uintptr_t dma_va = 0;
    uint64_t  dma_pa = 0;
    bool started = false;
    bool failed = false;
    uint64_t deadline = 0;
    bool tried_override = false;
    bool changed = false;
};

inline uint32_t a_r32(uintptr_t addr) {
    return abi::le32_to_cpu(*reinterpret_cast<const volatile uint32_t*>(addr));
}

inline void a_w32(uintptr_t addr, uint32_t v) {
    *reinterpret_cast<volatile uint32_t*>(addr) = abi::cpu_to_le32(v);
    blk_mb();
}

// DMA page layout inside 8 KiB contiguous allocation:
//   0x0000..0x03FF: Command List (1 KiB, 1024-byte aligned)
//   0x0400..0x04FF: Received FIS (256 B, 256-byte aligned)
//   0x0800..0x08FF: Command Table 0 (256 B, 128-byte aligned)
//   0x1000..0x1FFF: 4 KiB bounce buffer for non-direct sector I/O
constexpr uint32_t kClbOff    = 0x0000;
constexpr uint32_t kFbOff     = 0x0400;
constexpr uint32_t kCtbaOff   = 0x0800;
constexpr uint32_t kBounceOff = 0x1000;

constexpr uint32_t kSataSigAta   = 0x00000101u;
constexpr uint32_t kSataSigAtapi = 0xEB140101u;

// PxIS fatal error bits: TFES (30), HBFS (29), HBDS (28), IFS (27)
constexpr uint32_t kPxIsErrMask = (1u << 30) | (1u << 29) | (1u << 28) | (1u << 27);

bool ahci_port_link_active(uintptr_t port) {
    const uint32_t ssts = a_r32(port + 0x28);
    if (ssts == 0xFFFFFFFFu) return false;
    const uint32_t det = ssts & 0x0Fu;
    const uint32_t ipm = (ssts >> 8) & 0x0Fu;
    return (det == 3u && ipm == 1u);
}

constexpr uint32_t kPortRunning = 1u << 0 | 1u << 4 | 1u << 14 | 1u << 15; // ST, FRE, FR, CR

bool ahci_stop_port(uintptr_t port, abi::IoRing& ring) {
    // AHCI 1.3.1 10.1.2: clear ST and wait for CR, then clear FRE and wait for FR; each may take 500 ms.
    auto clears = [&](uint32_t run, uint32_t busy) {
        a_w32(port + 0x18, a_r32(port + 0x18) & ~run);
        return wait_done(ring, nullptr, 500u, [&] { return (a_r32(port + 0x18) & busy) == 0; });
    };
    const bool list = clears(1u << 0, 1u << 15);
    return clears(1u << 4, 1u << 14) && list;
}

bool ahci_start_port(const AhciDev& d, abi::IoRing& ring) {
    const uintptr_t port = d.port;
    // BSY and DRQ must be clear before ST; after a reset the drive may still spin up.
    if (!wait_done(ring, nullptr, 10000u, [&] {
            return (a_r32(port + 0x18) & (1u << 15)) == 0 && (a_r32(port + 0x20) & 0x88u) == 0;
        })) return false;
    a_w32(port + 0x18, a_r32(port + 0x18) | (1u << 4)); // FRE
    // The 88SE9172 can leave FR and CR clear even while it services commands.
    // Check the enable bits on that controller, including after error recovery.
    const uint32_t receive = d.marvell9172 ? 1u << 4 : 1u << 14;
    (void)wait_done(ring, nullptr, 500u, [&] { return (a_r32(port + 0x18) & receive) != 0; });
    a_w32(port + 0x18, a_r32(port + 0x18) | (1u << 0)); // ST
    const uint32_t running = d.marvell9172 ? (1u << 4) | (1u << 0) : 1u << 15;
    return wait_done(ring, nullptr, 500u, [&] { return (a_r32(port + 0x18) & running) == running; });
}

// Preserve the PHY change and COMINIT latches across normal command acknowledgments.
// A disk may have been replaced between two polls even if DET is already 3 again.

bool ahci_changed(BlkDev* self) {
    auto& d = *reinterpret_cast<AhciDev*>(self);
    if (!d.port || (a_r32(d.port + 0x28) & 15u) != 3u || (a_r32(d.port + 0x30) & kLinkEvents)) d.changed = true;
    return d.changed;
}

// Ends the command in slot 0, so that the port does not touch its buffers any more, and starts the port again.
bool ahci_recover(AhciDev* d, abi::IoRing& ring) {
    const bool stopped = ahci_stop_port(d->port, ring);
    if (!stopped || (a_r32(d->port + 0x20) & 0x88u) != 0) {
        // A reset erases link history. Retire the disk before accepting I/O again.
        if (d->base.media_ready) d->changed = true;
        // 10.4.2 port reset: COMRESET for at least 1 ms, then FIS receive on to see the drive's answer
        const uint32_t sctl = a_r32(d->port + 0x2C) & ~0xFu;
        a_w32(d->port + 0x2C, sctl | 1u);
        usr::sleep_ms(ring, 2u);
        a_w32(d->port + 0x2C, sctl);
        (void)wait_done(ring, nullptr, 1000u, [&] { return ahci_port_link_active(d->port); });
        a_w32(d->port + 0x30, 0xFFFFFFFFu);
        if (!stopped && !ahci_stop_port(d->port, ring)) return false;
        a_w32(d->port + 0x18, a_r32(d->port + 0x18) | (1u << 4));
    }
    a_w32(d->port + 0x30, ~kLinkEvents);
    a_w32(d->port + 0x10, 0xFFFFFFFFu);
    const uint32_t gis = a_r32(d->abar + 0x08) & (1u << d->index);
    if (gis != 0) a_w32(d->abar + 0x08, gis);
    return ahci_start_port(*d, ring);
}

// Runs one command in slot 0, without data if there are no segments.
bool ahci_command(AhciDev* d, abi::IoRing& ring, uint8_t command, bool is_write, uint64_t sector, uint32_t nsecs, const SgSeg* segs,
                  size_t seg_count, uint8_t feature = 0) {
    if (ahci_changed(&d->base) || !ahci_port_link_active(d->port)) return false;

    // A port that did not come back after an error gets another chance.
    if (((a_r32(d->port + 0x20) & 0x88u) != 0 || (a_r32(d->port + 0x38) & 1u) != 0 || (a_r32(d->port + 0x18) & 1u) == 0) &&
        !ahci_recover(d, ring)) return false;

    a_w32(d->port + 0x10, 0xFFFFFFFFu); // Clear PxIS
    a_w32(d->port + 0x30, ~kLinkEvents);

    auto* hdr = reinterpret_cast<volatile AhciCmdHeader*>(d->dma_va + kClbOff);
    hdr[0].flags = abi::cpu_to_le16(static_cast<uint16_t>(5u | (is_write ? (1u << 6) : 0u)));
    hdr[0].prdtl = abi::cpu_to_le16(static_cast<uint16_t>(seg_count));
    hdr[0].prdbc = 0;
    hdr[0].ctba  = abi::cpu_to_le32(static_cast<uint32_t>((d->dma_pa + kCtbaOff) & 0xFFFFFFFFu));
    hdr[0].ctbau = abi::cpu_to_le32(static_cast<uint32_t>((d->dma_pa + kCtbaOff) >> 32));

    auto* tbl = reinterpret_cast<volatile AhciCmdTable*>(d->dma_va + kCtbaOff);
    auto* cfis32 = reinterpret_cast<volatile uint32_t*>(tbl->cfis);
    for (size_t i = 0; i < 5; ++i) cfis32[i] = 0;
    tbl->cfis[0]  = 0x27u; // FIS_TYPE_REG_H2D
    tbl->cfis[1]  = 0x80u; // Command bit = 1
    tbl->cfis[2]  = command;
    tbl->cfis[3]  = feature;
    tbl->cfis[4]  = static_cast<uint8_t>(sector & 0xFFu);
    tbl->cfis[5]  = static_cast<uint8_t>((sector >> 8) & 0xFFu);
    tbl->cfis[6]  = static_cast<uint8_t>((sector >> 16) & 0xFFu);
    tbl->cfis[7]  = 0x40u; // Device: LBA mode
    tbl->cfis[8]  = static_cast<uint8_t>((sector >> 24) & 0xFFu);
    tbl->cfis[9]  = static_cast<uint8_t>((sector >> 32) & 0xFFu);
    tbl->cfis[10] = static_cast<uint8_t>((sector >> 40) & 0xFFu);
    tbl->cfis[12] = static_cast<uint8_t>(nsecs & 0xFFu);
    tbl->cfis[13] = static_cast<uint8_t>((nsecs >> 8) & 0xFFu);

    for (size_t i = 0; i < seg_count; ++i) {
        tbl->prdt[i].dba  = abi::cpu_to_le32(static_cast<uint32_t>(segs[i].phys_addr & 0xFFFFFFFFu));
        tbl->prdt[i].dbau = abi::cpu_to_le32(static_cast<uint32_t>(segs[i].phys_addr >> 32));
        tbl->prdt[i].rsv  = 0;
        const uint32_t ioc = (i + 1 == seg_count) ? (1u << 31) : 0u;
        tbl->prdt[i].dbc  = abi::cpu_to_le32((segs[i].byte_len - 1u) | ioc);
    }

    blk_mb();
    if (ahci_changed(&d->base)) return false;
    a_w32(d->port + 0x38, 1u); // PxCI = slot 0

    uint32_t seen = 0;
    auto ack = [&] {
        const uint32_t is = a_r32(d->port + 0x10);
        if (is == 0) return;
        a_w32(d->port + 0x10, is);
        a_w32(d->abar + 0x08, 1u << d->index);
        seen |= is;
    };
    const bool ended = wait_done(ring, &d->base.irq, kIoTimeoutMs,
                                 [&] { return (seen & kPxIsErrMask) != 0 || (a_r32(d->port + 0x38) & 1u) == 0; }, ack);
    blk_mb();
    const uint32_t tfd = a_r32(d->port + 0x20);
    if (ahci_changed(&d->base)) {
        (void)ahci_stop_port(d->port, ring);
        return false;
    }
    if (ended && (seen & kPxIsErrMask) == 0 && (tfd & 0x89u) == 0) return true;
    if (!ended) usr::KlogLine(ring).s("ahci: no answer from the disk, resetting the port");
    else usr::KlogLine(ring).s("ahci: ").s(!nsecs ? "flush" : is_write ? "write" : "read").s(" error at sector ").u(sector).s(" +").u(nsecs).s(": status ").x(tfd)
        .s(", interrupt ").x(seen).s(", link ").x(a_r32(d->port + 0x30)).s(", moved ").u(abi::le32_to_cpu(hdr[0].prdbc));
    if (!ahci_recover(d, ring)) usr::KlogLine(ring).s("ahci: the port does not come back");
    return false;
}

bool ahci_exec_sg(AhciDev* d, abi::IoRing& ring, bool is_write, uint64_t sector, const SgSeg* segs, size_t seg_count) {
    if (!d || d->port == 0 || !segs || seg_count == 0 || seg_count > kAhciMaxPrdt) return false;
    uint32_t total_bytes = 0;
    for (size_t i = 0; i < seg_count; ++i) {
        if (segs[i].phys_addr == 0 || segs[i].byte_len == 0 || segs[i].byte_len > 4194304u) return false;
        if (total_bytes > 131072u - segs[i].byte_len) return false;
        total_bytes += segs[i].byte_len;
    }
    if (total_bytes == 0 || (total_bytes & 511u) != 0) return false;
    return ahci_command(d, ring, is_write ? 0x35u : 0x25u, is_write, sector, total_bytes / 512u, segs, seg_count); // READ/WRITE DMA EXT
}

bool ahci_sync(BlkDev* self, abi::IoRing& ring) {
    return ahci_command(reinterpret_cast<AhciDev*>(self), ring, 0xEAu, false, 0, 0, nullptr, 0); // FLUSH CACHE EXT
}

bool ahci_discard(BlkDev* self, abi::IoRing& ring, uint64_t sector, uint64_t count) {
    auto* d = reinterpret_cast<AhciDev*>(self);
    auto* entries = reinterpret_cast<volatile uint64_t*>(d->dma_va + kBounceOff);
    const SgSeg seg{d->dma_pa + kBounceOff, 512u};
    while (count > 0u) {
        size_t n = 0;
        while (count > 0u && n < 64u) {
            const uint32_t chunk = (count > 0xFFFFu) ? 0xFFFFu : static_cast<uint32_t>(count);
            entries[n++] = abi::cpu_to_le64((static_cast<uint64_t>(chunk) << 48) | (sector & 0x0000FFFFFFFFFFFFULL));
            sector += chunk;
            count -= chunk;
        }
        while (n < 64u) entries[n++] = 0u;
        blk_mb();
        // ATA DATA SET MANAGEMENT (0x06), Feature 0x01 (TRIM), 1 x 512-byte range block.
        if (!ahci_command(d, ring, 0x06u, true, 0, 1u, &seg, 1u, 0x01u)) return false;
    }
    return true;
}

bool ahci_exec_dma(AhciDev* d, abi::IoRing& ring, bool is_write, uint64_t sector, uint64_t phys_buf, uint32_t byte_len) {
    const SgSeg seg{phys_buf, byte_len};
    return ahci_exec_sg(d, ring, is_write, sector, &seg, 1u);
}

bool ahci_io_direct_sg(BlkDev* self, abi::IoRing& ring, bool is_write, uint64_t sector, const SgSeg* segs, size_t seg_count) {
    auto* d = reinterpret_cast<AhciDev*>(self);
    return ahci_exec_sg(d, ring, is_write, sector, segs, seg_count);
}

bool ahci_io_direct_batch(BlkDev* self, abi::IoRing& ring, const DirectReq* reqs, size_t count) {
    auto* d = reinterpret_cast<AhciDev*>(self);
    bool all_ok = true;
    for (size_t i = 0; i < count; ++i) {
        if (!ahci_exec_dma(d, ring, reqs[i].is_write, reqs[i].sector, reqs[i].phys_buf, reqs[i].byte_len)) {
            all_ok = false;
        }
    }
    return all_ok;
}

bool ahci_read_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, char* out_buf, size_t len) {
    auto* d = reinterpret_cast<AhciDev*>(self);
    if (!ahci_exec_dma(d, ring, false, sector, d->dma_pa + kBounceOff, 512)) return false;
    const auto* src = reinterpret_cast<const volatile char*>(d->dma_va + kBounceOff);
    const size_t n = (len > 512) ? 512 : len;
    for (size_t i = 0; i < n; ++i) out_buf[i] = src[i];
    return true;
}

bool ahci_write_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, const char* in_buf, size_t len) {
    auto* d = reinterpret_cast<AhciDev*>(self);
    auto* dst = reinterpret_cast<volatile char*>(d->dma_va + kBounceOff);
    const size_t n = (len > 512) ? 512 : len;
    for (size_t i = 0; i < n; ++i) dst[i] = in_buf[i];
    for (size_t i = n; i < 512; ++i) dst[i] = 0;
    return ahci_exec_dma(d, ring, true, sector, d->dma_pa + kBounceOff, 512);
}

bool ahci_configure(AhciDev& d, abi::IoRing& ring);
AhciDev* ahci_activate(AhciDev& d, abi::IoRing& ring);
void ahci_identify(AhciDev& d, abi::IoRing& ring);

// Never reuse this port's command list until both engines
// have stopped and blk-srv has retired the previous partition endpoints.
bool ahci_media_ready(BlkDev* self, abi::IoRing& ring, bool online) {
    auto& d = *reinterpret_cast<AhciDev*>(self);
    if (online || d.started) {
        if (!ahci_changed(self)) return true;
        if (online) {
            usr::KlogLine(ring).s("ahci: link change on port ").u(d.index)
                .s(", SSTS ").x(a_r32(d.port + 0x28)).s(", SERR ").x(a_r32(d.port + 0x30));
            return false;
        }
    }
    if (d.deadline && !d.changed) {
        const uint64_t now = usr::clock_us(ring);
        // Wait across polls for a fresh signature FIS, without blocking other disks.
        const bool linked = ahci_port_link_active(d.port);
        if (linked) {
            // Acknowledge COMINIT before waiting for the task file to leave BSY.
            a_w32(d.port + 0x30, a_r32(d.port + 0x30));
            a_w32(d.port + 0x10, a_r32(d.port + 0x10));
            a_w32(d.abar + 0x08, 1u << d.index);
            const uint32_t cmd = a_r32(d.port + 0x18);
            if (!(cmd & (1u << 4))) a_w32(d.port + 0x18, cmd | (1u << 4));
        }
        const bool ata = linked && a_r32(d.port + 0x24) == kSataSigAta;
        // One command-list override on controllers advertising CAP.SCLO.
        // ST is still off. Require a successful sector read even after CLO.
        if (ata && !d.tried_override && now + 2000000u >= d.deadline &&
            (a_r32(d.port + 0x20) & 0x88u) == 0x80u && (a_r32(d.abar) & (1u << 24))) {
            d.tried_override = true;
            a_w32(d.port + 0x18, a_r32(d.port + 0x18) | (1u << 3));
            return false;
        }
        if (ata && !(a_r32(d.port + 0x18) & (1u << 3)) && !(a_r32(d.port + 0x20) & 0x88u)) {
            d.deadline = 0;
            if (ahci_activate(d, ring) && ahci_exec_dma(&d, ring, false, 0, d.dma_pa + kBounceOff, 512)) {
                d.started = true;
                ahci_identify(d, ring);
                if (ahci_changed(self)) return false;
                usr::KlogLine(ring).s("ahci: SATA disk on port ").u(d.index);
                return true;
            }
        } else if (now < d.deadline && (a_r32(d.port + 0x28) & 15u)) return false;
        // Skip an unresponsive or non-ATA target until the next link event.
        d.failed = true;
        usr::KlogLine(ring).s("ahci: port ").u(d.index).s(" not ready, SSTS ").x(a_r32(d.port + 0x28))
            .s(", SIG ").x(a_r32(d.port + 0x24)).s(", TFD ").x(a_r32(d.port + 0x20));
        d.changed = true;
    }
    if (d.changed) {
        a_w32(d.port + 0x14, 0);
        if (!ahci_stop_port(d.port, ring)) return false;
        a_w32(d.port + 0x30, 0xFFFFFFFFu);
        a_w32(d.port + 0x10, 0xFFFFFFFFu);
        a_w32(d.abar + 0x08, 1u << d.index);
        d.started = false;
        d.deadline = 0;
        d.changed = false;
    }
    const uintptr_t p = d.port;
    // DET=1 means the device is present but PHY communication has
    // not started. Some controllers signal only COMINIT until reset.
    const uint32_t det = a_r32(p + 0x28) & 15u;
    const uint32_t events = a_r32(p + 0x30) & kLinkEvents;
    if (events || det == 0) d.failed = false;
    if (events) a_w32(p + 0x30, events);
    if (det != 1u && det != 3u && !(det == 0 && (events & (1u << 26)))) return false;
    if (d.failed || !ahci_configure(d, ring)) return false;
    usr::KlogLine(ring).s("ahci: probing port ").u(d.index).s(", DET ").u(det).s(", events ").x(events);
    // PxSIG may still contain the previous disk's signature. Receive the
    // initial D2H FIS from COMRESET before starting the command engine.
    const uint32_t ctl = a_r32(p + 0x2C) & ~15u;
    d.tried_override = false;
    a_w32(p + 0x2C, ctl | 1u);
    usr::sleep_ms(ring, 2);
    a_w32(p + 0x2C, ctl);
    d.deadline = usr::clock_us(ring) + 5000000u;
    return false;
}

void ahci_release(BlkDev* self, abi::IoRing& ring) {
    auto* d = reinterpret_cast<AhciDev*>(self);
    bool stopped = true;
    if (d->port) {
        a_w32(d->port + 0x14, 0u); // PxIE
        stopped = ahci_stop_port(d->port, ring);
        a_w32(d->port + 0x10, 0xFFFFFFFFu);
        a_w32(d->abar + 0x08, 1u << d->index);
    }
    if (stopped) d->mem.free(ring);
    usr::destroy(d);
}

bool ahci_configure(AhciDev& d, abi::IoRing& ring) {
    // Empty sockets need no DMA memory until a drive appears.
    if (!d.mem.bytes && !d.mem.alloc(ring, 8192, d.base.dma32 ? kDma32 : 0u)) return false;
    d.dma_va = d.mem.va;
    d.dma_pa = d.mem.pa;
    a_w32(d.port + 0x00, static_cast<uint32_t>((d.dma_pa + kClbOff) & 0xFFFFFFFFu));
    a_w32(d.port + 0x04, static_cast<uint32_t>((d.dma_pa + kClbOff) >> 32));
    a_w32(d.port + 0x08, static_cast<uint32_t>((d.dma_pa + kFbOff) & 0xFFFFFFFFu));
    a_w32(d.port + 0x0C, static_cast<uint32_t>((d.dma_pa + kFbOff) >> 32));
    a_w32(d.port + 0x10, 0xFFFFFFFFu); // Clear PxIS
    a_w32(d.port + 0x30, 0xFFFFFFFFu); // Clear PxSERR

    a_w32(d.port + 0x14, 1u); // PxIE.DHRE
    return true;
}

AhciDev* ahci_activate(AhciDev& d, abi::IoRing& ring) {
    [[maybe_unused]] const auto& pinfo = d.controller;
    // Start FIS receive (FRE) and Command List processing (ST).
    d.marvell9172 = pinfo.vendor == 0x1b4b && pinfo.device == 0x9172;
    if (!ahci_start_port(d, ring)) return nullptr;

    return &d;
}

// TRIM belongs to the current disk. Never inherit it from the previous occupant.
void ahci_identify(AhciDev& d, abi::IoRing& ring) {
    d.base.discard = nullptr;
    const SgSeg id_seg{d.dma_pa + kBounceOff, 512u};
    if (!ahci_command(&d, ring, 0xECu, false, 0, 0, &id_seg, 1u)) return;
    const auto* idw = reinterpret_cast<const volatile uint16_t*>(d.dma_va + kBounceOff);
    if (abi::le16_to_cpu(idw[169]) & 1u) d.base.discard = ahci_discard;
}

bool ahci_attach(abi::IoRing& ring, AhciDev& d, bool active, bool is_atapi) {
    d.base.dma32 = (a_r32(d.abar) & (1u << 31)) == 0; // CAP.S64A
    if (active && !ahci_configure(d, ring)) return false;
    if (active && !ahci_activate(d, ring)) return false;
    d.base.release = ahci_release;
    if (is_atapi) {
        // Set PxCMD.ATAPI (bit 24) and mark for ATAPI HBA wrapper in probe_ahci_pci.
        a_w32(d.port + 0x18, a_r32(d.port + 0x18) | (1u << 24));
        d.base.name = "ahci-atapi";
        return true;
    }
    if (active) ahci_identify(d, ring);
    d.base.name = "ahci-sata";
    d.base.max_dma_bytes = 65536u;
    d.base.read_sector = ahci_read_sector;
    d.base.write_sector = ahci_write_sector;
    d.started = active;
    d.base.media_changed = ahci_changed;
    d.base.media_ready = ahci_media_ready;
    d.base.io_direct_batch = ahci_io_direct_batch;
    d.base.io_direct_sg = ahci_io_direct_sg;
    d.base.sync = ahci_sync;
    return true;
}

struct AhciAtapiHba {
    scsi::ScsiHba base{};
    AhciDev*      dev = nullptr;
    DmaMem        bounce{};
};

bool ahci_atapi_exec_cdb(scsi::ScsiHba* self, abi::IoRing& ring, uint8_t target, uint8_t lun,
                         const uint8_t* cdb, uint8_t cdb_len, scsi::ScsiDir dir,
                         void* buf, uint32_t buf_len, uint8_t* out_status) {
    auto* h = reinterpret_cast<AhciAtapiHba*>(self);
    AhciDev* d = h->dev;
    if (out_status) *out_status = 0xFFu;
    if (target != 0u || lun != 0u || !d || !cdb || cdb_len == 0u || cdb_len > 16u) return false;
    if (buf_len > h->bounce.bytes) return false;

    const bool is_write = (dir == scsi::ScsiDir::kOut);
    if (buf_len > 0 && is_write && buf) {
        __builtin_memcpy(reinterpret_cast<void*>(h->bounce.va), buf, buf_len);
    }

    if (!wait_done(ring, nullptr, 2000u, [&] { return (a_r32(d->port + 0x20) & 0x88u) == 0; })) return false;
    a_w32(d->port + 0x10, 0xFFFFFFFFu);

    auto* hdr = reinterpret_cast<volatile AhciCmdHeader*>(d->dma_va + kClbOff);
    const uint16_t flags = static_cast<uint16_t>(5u | (1u << 5) | (is_write ? (1u << 6) : 0u)); // CFL=5 | ATAPI | W
    hdr[0].flags = abi::cpu_to_le16(flags);
    hdr[0].prdtl = abi::cpu_to_le16(buf_len > 0 ? 1u : 0u);
    hdr[0].prdbc = 0;
    hdr[0].ctba  = abi::cpu_to_le32(static_cast<uint32_t>((d->dma_pa + kCtbaOff) & 0xFFFFFFFFu));
    hdr[0].ctbau = abi::cpu_to_le32(static_cast<uint32_t>((d->dma_pa + kCtbaOff) >> 32));

    auto* tbl = reinterpret_cast<volatile AhciCmdTable*>(d->dma_va + kCtbaOff);
    for (size_t i = 0; i < 64; ++i) tbl->cfis[i] = 0;
    for (size_t i = 0; i < 16; ++i) tbl->acmd[i] = (i < cdb_len) ? cdb[i] : 0u;
    tbl->cfis[0] = 0x27u; // FIS_TYPE_REG_H2D
    tbl->cfis[1] = 0x80u; // Command
    tbl->cfis[2] = 0xA0u; // ATA PACKET
    tbl->cfis[3] = buf_len > 0 ? static_cast<uint8_t>(1u | (is_write ? 0u : 4u)) : 0u; // DMA (+ DMADIR=1 for read)
    const uint32_t bc = buf_len > 0 ? buf_len : 0u;
    tbl->cfis[5] = static_cast<uint8_t>(bc & 0xFFu);
    tbl->cfis[6] = static_cast<uint8_t>((bc >> 8) & 0xFFu);

    if (buf_len > 0) {
        tbl->prdt[0].dba  = abi::cpu_to_le32(static_cast<uint32_t>(h->bounce.pa & 0xFFFFFFFFu));
        tbl->prdt[0].dbau = abi::cpu_to_le32(static_cast<uint32_t>(h->bounce.pa >> 32));
        tbl->prdt[0].rsv  = 0;
        tbl->prdt[0].dbc  = abi::cpu_to_le32((buf_len - 1u) | (1u << 31));
    }

    blk_mb();
    a_w32(d->port + 0x38, 1u);

    uint32_t seen = 0;
    auto ack = [&] {
        const uint32_t is = a_r32(d->port + 0x10);
        if (is == 0) return;
        a_w32(d->port + 0x10, is);
        a_w32(d->abar + 0x08, 1u << d->index);
        seen |= is;
    };
    const bool ended = wait_done(ring, &d->base.irq, kIoTimeoutMs,
                                 [&] { return (seen & kPxIsErrMask) != 0 || (a_r32(d->port + 0x38) & 1u) == 0; }, ack);
    blk_mb();
    const uint32_t tfd = a_r32(d->port + 0x20);
    if (!ended || (seen & kPxIsErrMask) != 0 || (tfd & 0x89u) != 0) {
        if (out_status) *out_status = scsi::kScsiStatusCheckCondition;
        if (!ended || (seen & kPxIsErrMask) != 0) (void)ahci_recover(d, ring);
        return false;
    }
    if (buf_len > 0 && !is_write && buf) {
        __builtin_memcpy(buf, reinterpret_cast<const void*>(h->bounce.va), buf_len);
    }
    if (out_status) *out_status = scsi::kScsiStatusGood;
    return true;
}

void ahci_atapi_release(scsi::ScsiHba* self, abi::IoRing& ring) {
    auto* h = reinterpret_cast<AhciAtapiHba*>(self);
    h->bounce.free(ring);
    if (h->dev) ahci_release(&h->dev->base, ring);
    usr::destroy(h);
}

BlkDev* probe_port(abi::IoRing& ring, const abi::PciDevInfo& pinfo, const IrqLine& irq,
                   uint32_t index, bool active, bool atapi) {
    auto* d = usr::make<AhciDev>();
    if (!d) return nullptr;
    d->abar = abi::pci_bar_va(pinfo, 5);
    d->index = index;
    d->controller = {pinfo.vendor, pinfo.device};
    d->port = d->abar + 0x100u + index * 0x80u;
    d->base.irq = irq;
    if (!ahci_attach(ring, *d, active, atapi)) {
        ahci_release(&d->base, ring);
        return nullptr;
    }
    if (atapi) {
        auto* hba = usr::make<AhciAtapiHba>();
        if (!hba || !hba->bounce.alloc(ring, 32768u, d->base.dma32 ? kDma32 : 0u)) {
            if (hba) usr::destroy(hba);
            ahci_release(&d->base, ring);
            return nullptr;
        }
        hba->dev = d;
        hba->base.name = "ahci-atapi";
        hba->base.max_targets = 1u;
        hba->base.host_id = 7u;
        hba->base.max_dma_bytes = 32768u;
        hba->base.max_cmd_bytes = 32768u;
        hba->base.dma32 = d->base.dma32;
        hba->base.exec_cdb = ahci_atapi_exec_cdb;
        hba->base.release = ahci_atapi_release;
        return scsi::attach_scsi_adapter(&hba->base, ring);
    }
    return &d->base;
}

} // namespace

// Claim the controller interrupt once. blk-srv serializes requests, but every
// port owns its command list, received FIS area and hotplug state.
bool probe_ahci_ports(abi::IoRing& ring, const abi::PciDevInfo& info, usr::Vec<BlkDev*>& out, AhciProbe mode, uint32_t claimed) {
    const uintptr_t abar = abi::pci_bar_va(info, 5);
    if (!abar) return false;
    const uint32_t ghc = a_r32(abar + 0x04);
    if (ghc == 0xFFFFFFFFu) return false;
    if (!claimed) a_w32(abar + 0x04, ghc | (1u << 31));
    const uint32_t pi = a_r32(abar + 0x0C);
    if (!pi || pi == 0xFFFFFFFFu) return false;
    uint32_t ata = 0, atapi = 0, unsupported = 0;
    for (uint32_t i = 0; i < 32; ++i) {
        const uintptr_t p = abar + 0x100u + i * 0x80u;
        if (!(pi & ~claimed & (1u << i)) || !ahci_port_link_active(p)) continue;
        const uint32_t sig = a_r32(p + 0x24);
        if (sig == kSataSigAta) ata |= 1u << i;
        if (sig == kSataSigAtapi) atapi |= 1u << i;
        // Leave enclosure bridges and port multipliers alone.
        if (sig == 0xC33C0101u || sig == 0x96690101u) unsupported |= 1u << i;
    }
    const uint32_t vacant = pi & ~(claimed | ata | atapi | unsupported);
    const bool empty = mode == AhciProbe::Empty;
    if (empty ? !vacant : !(ata | atapi)) return false;

    // Stop firmware engines once, before any sibling can start using DMA.
    for (uint32_t i = 0; i < 32; ++i) {
        const uintptr_t p = abar + 0x100u + i * 0x80u;
        if (!(pi & ~claimed & (1u << i))) continue;
        if ((a_r32(p + 0x18) & kPortRunning) && !ahci_stop_port(p, ring)) return false;
        a_w32(p + 0x14, 0u);
    }
    IrqLine irq;
    if (!claimed) {
        usr::pci_dma_on(ring, info);
        irq.claim(ring, info.irq);
        a_w32(abar + 0x04, a_r32(abar + 0x04) | (1u << 1));
        usr::KlogLine(ring).s("ahci: ").x(info.vendor).s(":").x(info.device).s(" ports ").x(pi);
    } else {
        const uint32_t bdf = abi::pci_encode_bdf(info.bus, info.slot, info.func);
        for (const BlkDev* dev : out) if (dev->pci_bdf == bdf) irq = dev->irq;
    }

    const uint32_t groups[] = {ata, atapi, vacant};
    const size_t start = out.size();
    for (unsigned group = empty ? 2u : 0u; group < (empty ? 3u : 2u); ++group) {
        const uint32_t mask = groups[group];
        for (uint32_t i = 0; i < 32; ++i) {
            const uint32_t bit = 1u << i;
            if (!(mask & bit)) continue;
            BlkDev* dev = probe_port(ring, info, irq, i, (ata | atapi) & bit, atapi & bit);
            if (!dev) continue;
            dev->ahci_port = bit;
            dev->irq = irq;
            if (!out.push(dev)) dev->release(dev, ring);
            else if (mode == AhciProbe::First) return true;
        }
    }
    return out.size() != start;
}

// The isolated raw-block server exports only /dev/rawblk0.
BlkDev* probe_ahci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    usr::init_heap(&ring);
    usr::Vec<BlkDev*> devices;
    return probe_ahci_ports(ring, pinfo, devices, AhciProbe::First, 0) ? devices[0] : nullptr;
}

} // namespace blk
