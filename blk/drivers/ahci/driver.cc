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

constexpr size_t kAhciMaxPrdt = 16;

struct AhciCmdTable {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t rsv[48];
    AhciPrdtEntry prdt[kAhciMaxPrdt];
};

struct AhciDev {
    BlkDev base;
    uintptr_t abar = 0;
    uintptr_t port = 0;
    bool marvell9172 = false;
    DmaMem    mem;
    uintptr_t dma_va = 0;
    uint64_t  dma_pa = 0;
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
constexpr uint32_t kSataSigSemb  = 0xC33C0101u;
constexpr uint32_t kSataSigPm    = 0x96690101u;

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

// Ends the command in slot 0, so that the port does not touch its buffers any more, and starts the port again.
bool ahci_recover(AhciDev* d, abi::IoRing& ring) {
    const bool stopped = ahci_stop_port(d->port, ring);
    if (!stopped || (a_r32(d->port + 0x20) & 0x88u) != 0) {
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
    a_w32(d->port + 0x10, 0xFFFFFFFFu);
    a_w32(d->port + 0x30, 0xFFFFFFFFu);
    const uint32_t gis = a_r32(d->abar + 0x08);
    if (gis != 0) a_w32(d->abar + 0x08, gis);
    return ahci_start_port(*d, ring);
}

// Runs one command in slot 0, without data if there are no segments.
bool ahci_command(AhciDev* d, abi::IoRing& ring, uint8_t command, bool is_write, uint64_t sector, uint32_t nsecs, const SgSeg* segs,
                  size_t seg_count, uint8_t feature = 0) {
    if (!ahci_port_link_active(d->port)) return false;

    // A port that did not come back after an error gets another chance.
    if (((a_r32(d->port + 0x20) & 0x88u) != 0 || (a_r32(d->port + 0x38) & 1u) != 0 || (a_r32(d->port + 0x18) & 1u) == 0) &&
        !ahci_recover(d, ring)) return false;

    a_w32(d->port + 0x10, 0xFFFFFFFFu); // Clear PxIS
    a_w32(d->port + 0x30, 0xFFFFFFFFu); // Clear PxSERR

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
    a_w32(d->port + 0x38, 1u); // PxCI = slot 0

    uint32_t seen = 0;
    auto ack = [&] {
        const uint32_t is = a_r32(d->port + 0x10);
        if (is == 0) return;
        a_w32(d->port + 0x10, is);
        a_w32(d->abar + 0x08, a_r32(d->abar + 0x08));
        seen |= is;
    };
    const bool ended = wait_done(ring, &d->base.irq, kIoTimeoutMs,
                                 [&] { return (seen & kPxIsErrMask) != 0 || (a_r32(d->port + 0x38) & 1u) == 0; }, ack);
    blk_mb();
    const uint32_t tfd = a_r32(d->port + 0x20);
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

void ahci_release(BlkDev* self, abi::IoRing& ring) {
    auto* d = reinterpret_cast<AhciDev*>(self);
    bool stopped = true;
    if (d->port) {
        a_w32(d->port + 0x14, 0u); // PxIE
        stopped = ahci_stop_port(d->port, ring);
        a_w32(d->port + 0x10, 0xFFFFFFFFu);
    }
    if (stopped) d->mem.free(ring);
    usr::destroy(d);
}

// Each controller gets its own instance; a failed probe stops the engine before returning.
AhciDev* ahci_attach(abi::IoRing& ring, const abi::PciDevInfo& pinfo, AhciDev& d) {
    d.abar = abi::pci_bar_va(pinfo, 5);

    const uint32_t ghc = a_r32(d.abar + 0x04);
    if (ghc == 0xFFFFFFFFu) return nullptr;

    // Enable AHCI mode (GHC.AE = bit 31).
    a_w32(d.abar + 0x04, ghc | (1u << 31));

    // Find first implemented port with an active SATA disk (0x00000101), or fallback to SATA ATAPI (0xEB140101).
    const uint32_t pi = a_r32(d.abar + 0x0C);
    if (pi == 0 || pi == 0xFFFFFFFFu) return nullptr;
    uintptr_t found_port = 0;
    uintptr_t atapi_port = 0;
    for (uint32_t i = 0; i < 32; ++i) {
        if ((pi & (1u << i)) == 0) continue;
        const uintptr_t p = d.abar + 0x100u + static_cast<uintptr_t>(i) * 0x80u;
        if (!ahci_port_link_active(p)) continue;
        const uint32_t sig = a_r32(p + 0x24);
        if (sig == kSataSigSemb || sig == kSataSigPm) continue;
        if (a_r32(p + 0x20) == 0xFFFFFFFFu) continue;
        if (sig == kSataSigAta && !found_port) { found_port = p; break; }
        if (sig == kSataSigAtapi && !atapi_port) atapi_port = p;
    }
    if (found_port == 0 && atapi_port == 0) return nullptr;
    d.port = found_port ? found_port : atapi_port;
    const bool is_atapi = (found_port == 0);

    // Every port stops before DMA is on: the firmware may have left others running.
    for (uint32_t i = 0; i < 32; ++i) {
        const uintptr_t p = d.abar + 0x100u + static_cast<uintptr_t>(i) * 0x80u;
        if ((pi >> i & 1u) && (a_r32(p + 0x18) & kPortRunning) && !ahci_stop_port(p, ring)) return nullptr;
    }
    usr::pci_dma_on(ring, pinfo);

    d.base.dma32 = (a_r32(d.abar) & (1u << 31)) == 0; // CAP.S64A
    if (!d.mem.alloc(ring, 8192, d.base.dma32 ? kDma32 : 0u)) return nullptr;
    d.dma_va = d.mem.va;
    d.dma_pa = d.mem.pa;

    a_w32(d.port + 0x00, static_cast<uint32_t>((d.dma_pa + kClbOff) & 0xFFFFFFFFu));
    a_w32(d.port + 0x04, static_cast<uint32_t>((d.dma_pa + kClbOff) >> 32));
    a_w32(d.port + 0x08, static_cast<uint32_t>((d.dma_pa + kFbOff) & 0xFFFFFFFFu));
    a_w32(d.port + 0x0C, static_cast<uint32_t>((d.dma_pa + kFbOff) >> 32));
    a_w32(d.port + 0x10, 0xFFFFFFFFu); // Clear PxIS
    a_w32(d.port + 0x30, 0xFFFFFFFFu); // Clear PxSERR

    // Enable port D2H FIS interrupt (PxIE.DHRE) and global AHCI interrupt (GHC.IE)
    a_w32(d.port + 0x14, 1u);
    a_w32(d.abar + 0x04, a_r32(d.abar + 0x04) | (1u << 1));

    // Start FIS receive (FRE) and Command List processing (ST).
    d.marvell9172 = pinfo.vendor == 0x1b4b && pinfo.device == 0x9172;
    if (!ahci_start_port(d, ring)) return nullptr;

    if (is_atapi) {
        // Set PxCMD.ATAPI (bit 24) and mark for ATAPI HBA wrapper in probe_ahci_pci.
        a_w32(d.port + 0x18, a_r32(d.port + 0x18) | (1u << 24));
        d.base.name = "ahci-atapi";
        d.base.irq.claim(ring, pinfo.irq);
        d.base.release = ahci_release;
        return &d;
    }
    // IDENTIFY DEVICE (0xEC): check word 169 bit 0 for ATA DATA SET MANAGEMENT TRIM support.
    bool has_trim = false;
    {
        const SgSeg id_seg{d.dma_pa + kBounceOff, 512u};
        if (ahci_command(&d, ring, 0xECu, false, 0, 0, &id_seg, 1u)) {
            const auto* idw = reinterpret_cast<const volatile uint16_t*>(d.dma_va + kBounceOff);
            has_trim = (abi::le16_to_cpu(idw[169]) & 0x0001u) != 0u;
        }
    }

    d.base.name = "ahci-sata";
    d.base.irq.claim(ring, pinfo.irq);
    d.base.max_dma_bytes = 65536u;
    d.base.read_sector = ahci_read_sector;
    d.base.write_sector = ahci_write_sector;
    d.base.io_direct_batch = ahci_io_direct_batch;
    d.base.io_direct_sg = ahci_io_direct_sg;
    d.base.sync = ahci_sync;
    if (has_trim) d.base.discard = ahci_discard;
    d.base.release = ahci_release;
    return &d;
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
        a_w32(d->abar + 0x08, a_r32(d->abar + 0x08));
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

} // namespace

BlkDev* probe_ahci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (abi::pci_bar_va(pinfo, 5) == 0) return nullptr; // BAR5 = ABAR
    usr::init_heap(&ring);
    auto* d = usr::make<AhciDev>();
    if (!d) return nullptr;
    if (!ahci_attach(ring, pinfo, *d)) {
        ahci_release(&d->base, ring);
        return nullptr;
    }
    if (d->base.name && d->base.name[5] == 'a') { // "ahci-atapi"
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

} // namespace blk
