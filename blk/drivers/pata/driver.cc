// Legacy PCI/ISA PATA (IDE) PIO/Bus-Master block driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/blk_drv.h"

// Native PATA / IDE Block Driver (PCI cls=01:01: PIIX3/PIIX4, NVIDIA nForce3 PATA/SATA-IDE).
// Supports legacy (0x1F0/0x170) & PCI native-mode channels, LBA28 + LBA48 addressing,
// and Bus Master IDE (BMIDE BAR4) DMA with automatic PIO fallback.

namespace blk {

#if defined(__x86_64__) || defined(__i386__)
namespace {

// ATA Task File Register offsets (relative to io_base)
constexpr uint16_t kAtaData     = 0x00;
constexpr uint16_t kAtaSecCnt   = 0x02;
constexpr uint16_t kAtaLbaLo    = 0x03;
constexpr uint16_t kAtaLbaMid   = 0x04;
constexpr uint16_t kAtaLbaHi    = 0x05;
constexpr uint16_t kAtaDrive    = 0x06;
constexpr uint16_t kAtaStatus   = 0x07;
constexpr uint16_t kAtaCmd      = 0x07;

// Status bits
constexpr uint8_t kStErr  = 0x01u;
constexpr uint8_t kStDrq  = 0x08u;
constexpr uint8_t kStDf   = 0x20u;
constexpr uint8_t kStBsy  = 0x80u;

// BMIDE register offsets (relative to channel bm_base)
constexpr uint16_t kBmCmd  = 0x00;
constexpr uint16_t kBmSts  = 0x02;
constexpr uint16_t kBmPrdt = 0x04;

struct [[gnu::packed]] BmPrdEntry {
    uint32_t addr;
    uint16_t count;
    uint16_t flags; // bit 15 = EOT (0x8000)
};
static_assert(sizeof(BmPrdEntry) == 8);

constexpr size_t kPataMaxPrd = 32;

struct PataDmaPage {
    BmPrdEntry prd[kPataMaxPrd]; // 0x000..0x0FF (256 bytes, naturally aligned within 4 KiB page)
    uint8_t    pad[256];         // 0x100..0x1FF
    uint8_t    sector[512];      // 0x200..0x3FF
};
static_assert(__builtin_offsetof(PataDmaPage, sector) == 0x200u);

struct PataDev {
    BlkDev       base;
    uint16_t     io_base = 0;
    uint16_t     ctrl_base = 0;
    uint16_t     bm_base = 0;
    uint8_t      drive = 0; // 0 = master, 1 = slave
    bool         lba48 = false;
    bool         dma_ok = false;
    uint64_t     sectors = 0;
    PataDmaPage* dma = nullptr;
    uint32_t     dma_pa = 0;
};

PataDev g_pata{};

inline uint8_t inb(uint16_t port) {
    uint8_t v = 0;
    asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
inline void outb(uint16_t port, uint8_t v) {
    asm volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}
inline void outl(uint16_t port, uint32_t v) {
    asm volatile("outl %0, %1" : : "a"(v), "Nd"(port));
}
inline void insw(uint16_t port, void* dst, size_t count) {
    asm volatile("cld; rep insw"
                 : "+D"(dst), "+c"(count)
                 : "d"(port)
                 : "memory");
}
inline void outsw(uint16_t port, const void* src, size_t count) {
    asm volatile("cld; rep outsw"
                 : "+S"(src), "+c"(count)
                 : "d"(port)
                 : "memory");
}

inline void ata_delay400(uint16_t ctrl) {
    (void)inb(ctrl); (void)inb(ctrl); (void)inb(ctrl); (void)inb(ctrl);
}

bool ata_wait_not_busy(uint16_t io, uint8_t* out_st = nullptr) {
    for (uint32_t spin = 0; spin < 500000u; ++spin) {
        const uint8_t st = inb(static_cast<uint16_t>(io + kAtaStatus));
        if ((st & kStBsy) == 0u) {
            if (out_st) *out_st = st;
            return true;
        }
    }
    return false;
}

bool ata_wait_drq(uint16_t io) {
    for (uint32_t spin = 0; spin < 500000u; ++spin) {
        const uint8_t st = inb(static_cast<uint16_t>(io + kAtaStatus));
        if ((st & kStBsy) != 0u) continue;
        if ((st & (kStErr | kStDf)) != 0u) return false;
        if ((st & kStDrq) != 0u) return true;
    }
    return false;
}

void ata_setup_lba(uint16_t io, uint16_t ctrl, uint8_t drive, uint64_t lba, uint32_t sec_cnt, bool use_lba48) {
    if (use_lba48) {
        outb(static_cast<uint16_t>(io + kAtaDrive), static_cast<uint8_t>(0x40u | ((drive & 1u) << 4)));
        ata_delay400(ctrl);
        outb(static_cast<uint16_t>(io + kAtaSecCnt), static_cast<uint8_t>((sec_cnt >> 8) & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaLbaLo),  static_cast<uint8_t>((lba >> 24) & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaLbaMid), static_cast<uint8_t>((lba >> 32) & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaLbaHi),  static_cast<uint8_t>((lba >> 40) & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaSecCnt), static_cast<uint8_t>(sec_cnt & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaLbaLo),  static_cast<uint8_t>(lba & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaLbaMid), static_cast<uint8_t>((lba >> 8) & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaLbaHi),  static_cast<uint8_t>((lba >> 16) & 0xFFu));
    } else {
        outb(static_cast<uint16_t>(io + kAtaDrive),
             static_cast<uint8_t>(0xE0u | ((drive & 1u) << 4) | ((lba >> 24) & 0x0Fu)));
        ata_delay400(ctrl);
        outb(static_cast<uint16_t>(io + kAtaSecCnt), static_cast<uint8_t>(sec_cnt & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaLbaLo),  static_cast<uint8_t>(lba & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaLbaMid), static_cast<uint8_t>((lba >> 8) & 0xFFu));
        outb(static_cast<uint16_t>(io + kAtaLbaHi),  static_cast<uint8_t>((lba >> 16) & 0xFFu));
    }
}

bool pata_io_dma_sg(PataDev* d, abi::IoRing& ring, uint64_t sector, bool is_write,
                    const SgSeg* segs, size_t seg_count) {
    if (!d || !d->dma_ok || !d->dma || !segs || seg_count == 0u) return false;

    uint32_t total = 0u;
    size_t prd_cnt = 0u;
    for (size_t i = 0; i < seg_count; ++i) {
        const uint64_t pa = segs[i].phys_addr;
        const uint32_t len = segs[i].byte_len;
        if (pa == 0u || len == 0u || (pa & 1u) != 0u || (len & 1u) != 0u) return false;
        if (len > 65536u || total > 65536u - len) return false;
        // BMIDE is 32-bit DMA only.
        if (pa > 0xFFFFFFFFULL || pa + len > 0xFFFFFFFFULL) return false;
        total += len;

        uint32_t addr = static_cast<uint32_t>(pa);
        uint32_t rem = len;
        while (rem > 0u) {
            if (prd_cnt >= kPataMaxPrd) return false;
            // BMIDE PRD entries must not cross a 64 KiB physical boundary.
            const uint32_t to_boundary = 0x10000u - (addr & 0xFFFFu);
            const uint32_t chunk = (rem < to_boundary) ? rem : to_boundary;
            d->dma->prd[prd_cnt].addr  = addr;
            d->dma->prd[prd_cnt].count = static_cast<uint16_t>(chunk & 0xFFFFu); // 65536 encodes as 0
            d->dma->prd[prd_cnt].flags = 0u;
            ++prd_cnt;
            addr += chunk;
            rem  -= chunk;
        }
    }

    if (total == 0u || (total & 511u) != 0u || total > 65536u || prd_cnt == 0u) return false;
    const uint32_t sec_cnt = total >> 9;
    if (d->sectors > 0u && (sector >= d->sectors || sec_cnt > d->sectors - sector)) return false;

    d->dma->prd[prd_cnt - 1u].flags = 0x8000u; // EOT on last PRD entry
    blk_mb();

    const bool use_48 = d->lba48 && (sector + sec_cnt >= 0x10000000ULL);

    outb(static_cast<uint16_t>(d->bm_base + kBmCmd), 0u);     // Stop DMA
    outb(static_cast<uint16_t>(d->bm_base + kBmSts), 0x06u);  // Clear IRQ | ERR
    outl(static_cast<uint16_t>(d->bm_base + kBmPrdt), d->dma_pa);
    const uint8_t dir_bit = is_write ? 0x00u : 0x08u;         // Bit 3 = 1 for disk->RAM read
    outb(static_cast<uint16_t>(d->bm_base + kBmCmd), dir_bit);

    if (!ata_wait_not_busy(d->io_base)) return false;
    ata_setup_lba(d->io_base, d->ctrl_base, d->drive, sector, sec_cnt, use_48);

    const uint8_t cmd = is_write ? (use_48 ? 0x35u : 0xCAu) : (use_48 ? 0x25u : 0xC8u);
    outb(static_cast<uint16_t>(d->io_base + kAtaCmd), cmd);
    outb(static_cast<uint16_t>(d->bm_base + kBmCmd), static_cast<uint8_t>(dir_bit | 0x01u)); // Start DMA

    bool ok = false;
    for (uint32_t spin = 0; spin < 500000u; ++spin) {
        const uint8_t bm_st = inb(static_cast<uint16_t>(d->bm_base + kBmSts));
        if ((bm_st & 0x04u) != 0u || (bm_st & 0x01u) == 0u) {
            const uint8_t ata_st = inb(static_cast<uint16_t>(d->io_base + kAtaStatus));
            if ((ata_st & kStBsy) == 0u) {
                ok = ((bm_st & 0x02u) == 0u) && ((ata_st & (kStErr | kStDf)) == 0u);
                break;
            }
        }
        if ((spin & 0xFFu) == 0xFFu) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 116));
        }
    }
    outb(static_cast<uint16_t>(d->bm_base + kBmCmd), 0u);
    outb(static_cast<uint16_t>(d->bm_base + kBmSts), 0x06u);
    blk_mb();
    return ok;
}

bool pata_io_dma_phys(PataDev* d, abi::IoRing& ring, uint64_t sector, bool is_write,
                      uint32_t phys_buf, uint32_t byte_len) {
    const SgSeg seg{static_cast<uint64_t>(phys_buf), byte_len};
    return pata_io_dma_sg(d, ring, sector, is_write, &seg, 1u);
}

bool pata_io_dma(PataDev* d, abi::IoRing& ring, uint64_t sector, bool is_write, void* buf) {
    if (is_write) {
        const auto* src = static_cast<const uint8_t*>(buf);
        auto* dst = reinterpret_cast<uint64_t*>(d->dma->sector);
        for (size_t i = 0; i < 64u; ++i) {
            uint64_t w = 0u;
            __builtin_memcpy(&w, src + i * 8u, sizeof(w));
            dst[i] = w;
        }
    }
    if (!pata_io_dma_phys(d, ring, sector, is_write, d->dma_pa + 0x200u, 512u)) return false;
    if (!is_write) {
        auto* dst = static_cast<uint8_t*>(buf);
        const auto* src = reinterpret_cast<const volatile uint64_t*>(d->dma->sector);
        for (size_t i = 0; i < 64u; ++i) {
            const uint64_t w = src[i];
            __builtin_memcpy(dst + i * 8u, &w, sizeof(w));
        }
    }
    return true;
}

bool pata_io_direct_sg(BlkDev* self, abi::IoRing& ring, bool is_write, uint64_t sector,
                       const SgSeg* segs, size_t seg_count) {
    auto* d = reinterpret_cast<PataDev*>(self);
    return pata_io_dma_sg(d, ring, sector, is_write, segs, seg_count);
}

bool pata_io_direct_batch(BlkDev* self, abi::IoRing& ring, const DirectReq* reqs, size_t count) {
    auto* d = reinterpret_cast<PataDev*>(self);
    if (!d->dma_ok || !reqs) return false;
    for (size_t i = 0; i < count; ++i) {
        const DirectReq& r = reqs[i];
        if (r.phys_buf == 0u || r.phys_buf + r.byte_len > 0xFFFFFFFFULL) return false;
        if (d->sectors > 0u && r.sector + (r.byte_len >> 9) > d->sectors) return false;
        if (!pata_io_dma_phys(d, ring, r.sector, r.is_write, static_cast<uint32_t>(r.phys_buf), r.byte_len)) {
            return false;
        }
    }
    return true;
}

bool pata_io_pio(PataDev* d, uint64_t sector, bool is_write, void* buf) {
    const bool use_48 = d->lba48 && (sector >= 0x10000000ULL);
    if (!ata_wait_not_busy(d->io_base)) return false;
    ata_setup_lba(d->io_base, d->ctrl_base, d->drive, sector, 1u, use_48);

    const uint8_t cmd = is_write ? (use_48 ? 0x34u : 0x30u) : (use_48 ? 0x24u : 0x20u);
    outb(static_cast<uint16_t>(d->io_base + kAtaCmd), cmd);
    if (!ata_wait_drq(d->io_base)) return false;

    const uint16_t data_port = static_cast<uint16_t>(d->io_base + kAtaData);
    if (is_write) {
        outsw(data_port, buf, 256u);
        outb(static_cast<uint16_t>(d->io_base + kAtaCmd), use_48 ? 0xEAu : 0xE7u); // FLUSH CACHE
        uint8_t st = 0;
        return ata_wait_not_busy(d->io_base, &st) && ((st & (kStErr | kStDf)) == 0u);
    }
    insw(data_port, buf, 256u);
    uint8_t st = 0;
    return ata_wait_not_busy(d->io_base, &st) && ((st & (kStErr | kStDf)) == 0u);
}

bool pata_read_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, char* out_buf, size_t len) {
    auto* d = reinterpret_cast<PataDev*>(self);
    if (!out_buf || len < 512u || (d->sectors > 0 && sector >= d->sectors)) return false;
    if (d->dma_ok && pata_io_dma(d, ring, sector, false, out_buf)) return true;
    return pata_io_pio(d, sector, false, out_buf);
}

bool pata_write_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, const char* in_buf, size_t len) {
    auto* d = reinterpret_cast<PataDev*>(self);
    if (!in_buf || len < 512u || (d->sectors > 0 && sector >= d->sectors)) return false;
    if (d->dma_ok && pata_io_dma(d, ring, sector, true, const_cast<char*>(in_buf))) return true;
    return pata_io_pio(d, sector, true, const_cast<char*>(in_buf));
}

bool identify_drive(uint16_t io, uint16_t ctrl, uint8_t drive, uint64_t* out_sectors, bool* out_lba48) {
    // Disable IRQ on control port (nIEN = bit 1)
    outb(ctrl, 0x02u);
    outb(static_cast<uint16_t>(io + kAtaDrive), static_cast<uint8_t>(0xA0u | ((drive & 1u) << 4)));
    ata_delay400(ctrl);

    const uint8_t st0 = inb(static_cast<uint16_t>(io + kAtaStatus));
    if (st0 == 0xFFu || st0 == 0x00u) return false; // Floating / empty bus

    outb(static_cast<uint16_t>(io + kAtaSecCnt), 0u);
    outb(static_cast<uint16_t>(io + kAtaLbaLo),  0u);
    outb(static_cast<uint16_t>(io + kAtaLbaMid), 0u);
    outb(static_cast<uint16_t>(io + kAtaLbaHi),  0u);
    outb(static_cast<uint16_t>(io + kAtaCmd),    0xECu); // IDENTIFY DEVICE
    ata_delay400(ctrl);

    uint8_t st = inb(static_cast<uint16_t>(io + kAtaStatus));
    if (st == 0x00u || st == 0xFFu) return false;
    if (!ata_wait_not_busy(io, &st)) return false;

    // Skip ATAPI optical drives (0x14/0xEB or 0x69/0x96)
    const uint8_t lm = inb(static_cast<uint16_t>(io + kAtaLbaMid));
    const uint8_t lh = inb(static_cast<uint16_t>(io + kAtaLbaHi));
    if (lm != 0u || lh != 0u) return false;

    if (!ata_wait_drq(io)) return false;
    uint16_t id[256]{};
    insw(static_cast<uint16_t>(io + kAtaData), id, 256u);

    const bool has_lba48 = (id[83] & (1u << 10)) != 0u;
    uint64_t secs = static_cast<uint64_t>(id[60]) | (static_cast<uint64_t>(id[61]) << 16);
    if (has_lba48) {
        const uint64_t s48 = static_cast<uint64_t>(id[100]) |
                             (static_cast<uint64_t>(id[101]) << 16) |
                             (static_cast<uint64_t>(id[102]) << 32) |
                             (static_cast<uint64_t>(id[103]) << 48);
        if (s48 > secs) secs = s48;
    }
    if (secs == 0u) return false;
    *out_sectors = secs;
    *out_lba48   = has_lba48;
    return true;
}

bool is_fat_esp(PataDev* d) {
    uint8_t sec0[512]{};
    if (!pata_io_pio(d, 0u, false, sec0)) return false;
    if (sec0[510] != 0x55u || sec0[511] != 0xAAu) return false;
    // Check FAT16 ("FAT" at 54) or FAT32 ("FAT" at 82) or QEMU VVFAT MBR partition
    if ((sec0[54] == 'F' && sec0[55] == 'A' && sec0[56] == 'T') ||
        (sec0[82] == 'F' && sec0[83] == 'A' && sec0[84] == 'T')) {
        return true;
    }
    // Check MBR partition 0 type == FAT16/FAT32 (0x04, 0x06, 0x0B, 0x0C, 0x0E)
    const uint8_t ptype = sec0[446 + 4];
    return (ptype == 0x04u || ptype == 0x06u || ptype == 0x0Bu || ptype == 0x0Cu || ptype == 0x0Eu);
}

} // namespace

BlkDev* probe_pata_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.cls != abi::kPciClassStorage || pinfo.sub != 0x01u) return nullptr;

    const bool pri_native = (pinfo.prog_if & 0x01u) != 0u && pinfo.bar0_addr != 0u && pinfo.bar0_addr <= 0xFFFFu;
    const bool sec_native = (pinfo.prog_if & 0x04u) != 0u && pinfo.bar2_addr != 0u && pinfo.bar2_addr <= 0xFFFFu;
    const uint16_t pri_io   = pri_native ? static_cast<uint16_t>(pinfo.bar0_addr & 0xFFFCu) : 0x01F0u;
    const uint16_t pri_ctrl = pri_native ? static_cast<uint16_t>((pinfo.bar0_addr & 0xFFFCu) + 0x206u) : 0x03F6u;
    const uint16_t sec_io   = sec_native ? static_cast<uint16_t>(pinfo.bar2_addr & 0xFFFCu) : 0x0170u;
    const uint16_t sec_ctrl = sec_native ? static_cast<uint16_t>((pinfo.bar2_addr & 0xFFFCu) + 0x206u) : 0x0376u;
    const uint16_t bm_root  = (pinfo.bar4_addr != 0u && pinfo.bar4_addr <= 0xFFFFu)
                                  ? static_cast<uint16_t>(pinfo.bar4_addr & 0xFFFCu) : 0u;

    struct Cand { uint16_t io, ctrl, bm; uint8_t drv; uint64_t secs; bool lba48; };
    Cand first{};
    bool has_first = false;
    Cand chosen{};
    bool has_chosen = false;

    const uint16_t ch_io[2]   = {pri_io, sec_io};
    const uint16_t ch_ctrl[2] = {pri_ctrl, sec_ctrl};
    for (int ch = 0; ch < 2 && !has_chosen; ++ch) {
        const uint16_t bm = bm_root ? static_cast<uint16_t>(bm_root + ch * 8u) : 0u;
        for (uint8_t drv = 0; drv < 2u; ++drv) {
            uint64_t secs = 0;
            bool lba48 = false;
            if (!identify_drive(ch_io[ch], ch_ctrl[ch], drv, &secs, &lba48)) continue;
            Cand c{ch_io[ch], ch_ctrl[ch], bm, drv, secs, lba48};
            if (!has_first) { first = c; has_first = true; }
            PataDev tmp{};
            tmp.io_base = c.io; tmp.ctrl_base = c.ctrl; tmp.drive = c.drv; tmp.lba48 = c.lba48; tmp.sectors = c.secs;
            // Prefer a non-FAT-ESP data disk (e.g., ext2 drive) over the read-only UEFI FAT ESP if present.
            if (!is_fat_esp(&tmp)) {
                chosen = c;
                has_chosen = true;
                break;
            }
        }
    }
    if (!has_chosen) {
        if (!has_first) return nullptr;
        chosen = first;
    }

    PataDev& d = g_pata;
    d = PataDev{};
    d.io_base   = chosen.io;
    d.ctrl_base = chosen.ctrl;
    d.bm_base   = chosen.bm;
    d.drive     = chosen.drv;
    d.lba48     = chosen.lba48;
    d.sectors   = chosen.secs;

    // Allocate 4 KiB contiguous <4 GiB DMA page for BMIDE PRDT + sector bounce buffer if BAR4 BMIDE is present.
    if (d.bm_base != 0u) {
        uint64_t pa = 0;
        // PATA can be the second disk in blk-srv. Keep its page below the
        // +1 MiB device mappings, away from the first disk's DMA queues.
#if defined(__x86_64__)
        constexpr uintptr_t va = 0x00000010000F0000ULL;
#else
        constexpr uintptr_t va = 0x100F0000u;
#endif
        abi::Sqe sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, 4096u, 0, 115);
        sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
        if (usr::ring_call(ring, sqe) == 0 && pa != 0 && pa + 4096u <= 0xFFFFFFFFULL) {
            d.dma    = reinterpret_cast<PataDmaPage*>(va);
            d.dma_pa = static_cast<uint32_t>(pa);
            d.dma_ok = true;
        }
    }

    d.base.name            = d.dma_ok ? "pata-dma" : "pata-pio";
    d.base.max_dma_bytes   = d.dma_ok ? 65536u : 4096u;
    d.base.read_sector     = pata_read_sector;
    d.base.write_sector    = pata_write_sector;
    d.base.io_direct_batch = d.dma_ok ? pata_io_direct_batch : nullptr;
    d.base.io_direct_sg    = d.dma_ok ? pata_io_direct_sg : nullptr;
    return &d.base;
}
#else
BlkDev* probe_pata_pci(abi::IoRing& /*ring*/, const abi::PciDevInfo& /*pinfo*/) {
    return nullptr;
}
#endif

} // namespace blk
