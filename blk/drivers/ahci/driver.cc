// PCI AHCI SATA host controller block driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/blk_drv.h"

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
    uintptr_t dma_va = 0;
    uint64_t  dma_pa = 0;
    bool      irq_wait_broken = false;
};

AhciDev g_ahci{};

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

bool ahci_stop_port(uintptr_t port, abi::IoRing& ring) {
    // AHCI 1.3.1 §10.1.2: clear ST first and wait for CR==0, then clear FRE and wait for FR==0.
    a_w32(port + 0x18, a_r32(port + 0x18) & ~(1u << 0));
    bool cr_cleared = false;
    for (int t = 0; t < 20000; ++t) {
        if ((a_r32(port + 0x18) & (1u << 15)) == 0) { cr_cleared = true; break; }
        if ((t & 0xFF) == 0xFF) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 120));
        }
    }
    a_w32(port + 0x18, a_r32(port + 0x18) & ~(1u << 4));
    bool fr_cleared = false;
    for (int t = 0; t < 20000; ++t) {
        if ((a_r32(port + 0x18) & (1u << 14)) == 0) { fr_cleared = true; break; }
        if ((t & 0xFF) == 0xFF) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 121));
        }
    }
    return cr_cleared && fr_cleared;
}

bool ahci_start_port(uintptr_t port, abi::IoRing& ring) {
    // Wait for CR==0 and TFD BSY|DRQ==0 before starting command processing.
    bool ready = false;
    for (int t = 0; t < 20000; ++t) {
        if ((a_r32(port + 0x18) & (1u << 15)) == 0 &&
            (a_r32(port + 0x20) & 0x88u) == 0) {
            ready = true;
            break;
        }
        if ((t & 0xFF) == 0xFF) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 122));
        }
    }
    if (!ready) return false;
    a_w32(port + 0x18, a_r32(port + 0x18) | (1u << 4)); // FRE
    for (int t = 0; t < 5000; ++t) {
        if ((a_r32(port + 0x18) & (1u << 14)) != 0) break;
    }
    a_w32(port + 0x18, a_r32(port + 0x18) | (1u << 0)); // ST
    for (int t = 0; t < 20000; ++t) {
        if ((a_r32(port + 0x18) & (1u << 15)) != 0) return true;
        if ((t & 0xFF) == 0xFF) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 122));
        }
    }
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
    const uint32_t nsecs = total_bytes / 512u;
    if (nsecs == 0 || nsecs > 256u) return false;
    if (!ahci_port_link_active(d->port)) return false;

    // Wait for BSY (bit 7) and DRQ (bit 3) to clear (strictly bounded).
    bool tfd_ready = false;
    for (int t = 0; t < 50000; ++t) {
        const uint32_t tfd = a_r32(d->port + 0x20);
        if (tfd == 0xFFFFFFFFu) return false;
        if ((tfd & 0x88u) == 0) { tfd_ready = true; break; }
        if ((t & 0xFF) == 0xFF) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 123));
        }
    }
    if (!tfd_ready) return false;
    if ((a_r32(d->port + 0x38) & 1u) != 0) return false; // Slot 0 still active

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
    tbl->cfis[2]  = is_write ? 0x35u : 0x25u; // WRITE_DMA_EXT / READ_DMA_EXT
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

    auto finish_check = [&]() -> bool {
        const uint32_t is = a_r32(d->port + 0x10);
        if (is != 0) a_w32(d->port + 0x10, is); // Clear PxIS status bits
        const uint32_t gis = a_r32(d->abar + 0x08);
        if (gis != 0) a_w32(d->abar + 0x08, gis); // Clear global IS
        const uint32_t tfd = a_r32(d->port + 0x20);
        if ((is & kPxIsErrMask) != 0 || (tfd & 0x89u) != 0) {
            a_w32(d->port + 0x30, 0xFFFFFFFFu);
            return false;
        }
        blk_mb();
        return true;
    };

    // Fast path: brief poll for immediate completion before blocking on IRQ.
    for (int fast = 0; fast < 64; ++fast) {
        if ((a_r32(d->port + 0x38) & 1u) == 0) {
            return finish_check();
        }
    }

    // IRQ-driven wait when IRQ is claimed and delivering wakeups.
    if (d->base.irq_id != 0 && !d->irq_wait_broken) {
        bool fallback = false;
        for (uint32_t tries = 0; tries < 200u; ++tries) {
            const int32_t r = usr::ring_call(
                ring, usr::make_sqe(abi::OpCode::kIrqWait, d->base.irq_id, 0, 0, 10u, 124));
            if (r > 0) {
                ++d->base.irq_wakeups;
            }
            if ((a_r32(d->port + 0x38) & 1u) == 0) {
                if (r == 0) {
                    // Command finished during timeout with no IRQ delivered; disable kIrqWait.
                    d->irq_wait_broken = true;
                }
                return finish_check();
            }
            if ((a_r32(d->port + 0x10) & kPxIsErrMask) != 0) {
                break;
            }
            if (r < 0) {
                d->irq_wait_broken = true;
                fallback = true;
                break;
            }
        }
        if (!fallback) {
            // Timeout or fatal error.
            a_w32(d->port + 0x10, 0xFFFFFFFFu);
            a_w32(d->port + 0x30, 0xFFFFFFFFu);
            const uint32_t gis = a_r32(d->abar + 0x08);
            if (gis != 0) a_w32(d->abar + 0x08, gis);
            if (ahci_stop_port(d->port, ring)) {
                (void)ahci_start_port(d->port, ring);
            }
            return false;
        }
    }

    // Bounded polling fallback when no IRQ is claimed or IRQ delivery is unavailable.
    for (int t = 0; t < 200000; ++t) {
        if ((a_r32(d->port + 0x38) & 1u) == 0) {
            return finish_check();
        }
        if ((t & 0x0F) == 0x0F && (a_r32(d->port + 0x10) & kPxIsErrMask) != 0) {
            break; // Fatal task-file / host-bus / interface error
        }
        if ((t & 0xFF) == 0xFF) {
            if (t >= 4096 && (t & 0x3FF) == 0x3FF) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 1u, 123));
            } else {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 123));
            }
        }
    }

    // Timeout or fatal error: clear interrupt/error state and restart port engine so slot 0 doesn't wedge.
    a_w32(d->port + 0x10, 0xFFFFFFFFu);
    a_w32(d->port + 0x30, 0xFFFFFFFFu);
    const uint32_t gis = a_r32(d->abar + 0x08);
    if (gis != 0) a_w32(d->abar + 0x08, gis);
    if (ahci_stop_port(d->port, ring)) {
        (void)ahci_start_port(d->port, ring);
    }
    return false;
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

} // namespace

BlkDev* probe_ahci_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0) return nullptr;
    AhciDev& d = g_ahci;
    d = AhciDev{};
    d.abar = static_cast<uintptr_t>(pinfo.mmio_va);

    const uint32_t ghc = a_r32(d.abar + 0x04);
    if (ghc == 0xFFFFFFFFu) return nullptr;

    // Enable AHCI mode (GHC.AE = bit 31).
    a_w32(d.abar + 0x04, ghc | (1u << 31));

    // Find first implemented port with an active SATA disk (SSTS.DET==3 && SSTS.IPM==1, SIG==0x00000101).
    // Explicitly reject ATAPI (0xEB140101), SEMB (0xC33C0101), and PM (0x96690101) ports.
    const uint32_t pi = a_r32(d.abar + 0x0C);
    if (pi == 0 || pi == 0xFFFFFFFFu) return nullptr;
    uintptr_t found_port = 0;
    for (uint32_t i = 0; i < 32; ++i) {
        if ((pi & (1u << i)) == 0) continue;
        const uintptr_t p = d.abar + 0x100u + static_cast<uintptr_t>(i) * 0x80u;
        if (!ahci_port_link_active(p)) continue;
        const uint32_t sig = a_r32(p + 0x24);
        if (sig == kSataSigAtapi || sig == kSataSigSemb || sig == kSataSigPm) continue;
        if (sig != kSataSigAta) continue;
        if (a_r32(p + 0x20) == 0xFFFFFFFFu) continue;
        found_port = p;
        break;
    }
    if (found_port == 0) return nullptr;
    d.port = found_port;

    // Stop command engine before reprogramming CLB/FB.
    if (!ahci_stop_port(d.port, ring)) return nullptr;

    d.dma_va = blk_dma_va_base();
    uint64_t pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, d.dma_va, 8192, 0, 101);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, dma_sqe) != 0 || pa == 0) return nullptr;
    d.dma_pa = pa;

    auto* z = reinterpret_cast<volatile uint8_t*>(d.dma_va);
    for (size_t i = 0; i < 8192; ++i) z[i] = 0;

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
    if (!ahci_start_port(d.port, ring)) return nullptr;

    d.base.name = "ahci-sata";
    if (pinfo.irq > 0 && pinfo.irq < 32u) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 126)) == 0) {
            d.base.irq_id = pinfo.irq;
        }
    }
    d.base.max_dma_bytes = 65536u;
    d.base.read_sector = ahci_read_sector;
    d.base.write_sector = ahci_write_sector;
    d.base.io_direct_batch = ahci_io_direct_batch;
    d.base.io_direct_sg = ahci_io_direct_sg;
    return &d.base;
}

} // namespace blk
