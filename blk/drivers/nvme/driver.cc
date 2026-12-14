// PCIe NVMe block storage driver with MSI/MSI-X and DMA queues
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/blk_drv.h"

namespace blk {
namespace {

struct NvmeSqe {
    uint32_t cdw0;
    uint32_t nsid;
    uint32_t rsvd2;
    uint32_t rsvd3;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
};
static_assert(sizeof(NvmeSqe) == 64, "NVMe SQE must be 64 bytes");

struct NvmeCqe {
    uint32_t dw0;
    uint32_t dw1;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;
};
static_assert(sizeof(NvmeCqe) == 16, "NVMe CQE must be 16 bytes");

constexpr uint32_t kQDepth = 16;
constexpr uint32_t kMaxBatch = kQDepth - 1u;
constexpr uint32_t kMaxDmaBytes = 65536u;
constexpr uint32_t kPrpEntriesPerSlot = 16u;
constexpr uint32_t kPrpSlotStride = kPrpEntriesPerSlot * sizeof(uint64_t);
static_assert(kQDepth * kPrpSlotStride <= 4096u, "Per-slot PRP lists must fit in one 4 KiB page");

struct NvmeDev {
    BlkDev base;
    uintptr_t mmio = 0;
    uint32_t  dstrd_bytes = 4;
    uintptr_t asq_va = 0, acq_va = 0, iosq_va = 0, iocq_va = 0, data_va = 0, prp_va = 0;
    uint64_t  asq_pa = 0, acq_pa = 0, iosq_pa = 0, iocq_pa = 0, data_pa = 0, prp_pa = 0;
    uint16_t  asq_tail = 0, acq_head = 0, acq_phase = 1;
    uint16_t  iosq_tail = 0, iocq_head = 0, iocq_phase = 1;
    uint16_t  next_cid = 1;
    bool      irq_wait_broken = false;
};

NvmeDev g_nvme{};

inline uint32_t nv_r32(uintptr_t mmio, uintptr_t off) {
    return abi::le32_to_cpu(*reinterpret_cast<const volatile uint32_t*>(mmio + off));
}

inline void nv_w32(uintptr_t mmio, uintptr_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t*>(mmio + off) = abi::cpu_to_le32(v);
}

inline uint64_t nv_r64(uintptr_t mmio, uintptr_t off) {
    const uint64_t lo = nv_r32(mmio, off);
    const uint64_t hi = nv_r32(mmio, off + 4);
    return lo | (hi << 32);
}

inline void nv_w64(uintptr_t mmio, uintptr_t off, uint64_t v) {
    nv_w32(mmio, off, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    nv_w32(mmio, off + 4, static_cast<uint32_t>(v >> 32));
}

bool nvme_alloc_dma(abi::IoRing& ring, uintptr_t va, uint64_t* pa_out) {
    uint64_t pa = 0;
    abi::Sqe sq = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, 4096, 0, 120);
    sq.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, sq) != 0 || pa == 0) return false;
    auto* p = reinterpret_cast<volatile uint8_t*>(va);
    for (size_t i = 0; i < 4096; ++i) p[i] = 0;
    *pa_out = pa;
    return true;
}

bool nvme_admin_cmd(NvmeDev* d, abi::IoRing& ring, const NvmeSqe& cmd) {
    auto* asq = reinterpret_cast<volatile NvmeSqe*>(d->asq_va);
    auto* acq = reinterpret_cast<volatile NvmeCqe*>(d->acq_va);
    const uint16_t slot = d->asq_tail;
    const auto* src = reinterpret_cast<const uint32_t*>(&cmd);
    auto* dst = reinterpret_cast<volatile uint32_t*>(&asq[slot]);
    for (size_t i = 0; i < 16; ++i) dst[i] = abi::cpu_to_le32(src[i]);
    d->asq_tail = static_cast<uint16_t>((d->asq_tail + 1u) % kQDepth);
    blk_mb();
    nv_w32(d->mmio, 0x1000u, d->asq_tail); // Admin SQ Tail Doorbell

    for (uint32_t spin = 0; spin < 2000000u; ++spin) {
        blk_mb();
        const uint16_t st = abi::le16_to_cpu(acq[d->acq_head].status);
        if ((st & 1u) == d->acq_phase) {
            d->acq_head = static_cast<uint16_t>((d->acq_head + 1u) % kQDepth);
            if (d->acq_head == 0) d->acq_phase ^= 1u;
            nv_w32(d->mmio, 0x1000u + d->dstrd_bytes, d->acq_head); // Admin CQ Head Doorbell
            return ((st >> 1) & 0x7FFu) == 0;
        }
        if ((spin & 0x3FFFu) == 0x3FFFu) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 121));
        }
    }
    return false;
}

bool nvme_fill_sqe(NvmeDev* d, uint16_t slot, bool is_write, uint64_t sector, uint64_t phys_buf, uint32_t byte_len) {
    if (byte_len == 0 || byte_len > kMaxDmaBytes) return false;
    const uint32_t page_off = static_cast<uint32_t>(phys_buf & 0xFFFu);
    const uint64_t first_page = phys_buf & ~0xFFFULL;
    const uint32_t num_pages = (page_off + byte_len + 4095u) >> 12;
    if (num_pages == 0 || (num_pages > 2u && (num_pages - 1u) > kPrpEntriesPerSlot)) {
        return false;
    }

    uint64_t prp2 = 0;
    if (num_pages == 2u) {
        prp2 = first_page + 4096ULL;
    } else if (num_pages > 2u) {
        const uintptr_t slice_off = static_cast<uintptr_t>(slot) * kPrpSlotStride;
        auto* prp_list = reinterpret_cast<volatile uint64_t*>(d->prp_va + slice_off);
        for (uint32_t p = 0; p < num_pages - 1u; ++p) {
            const uint64_t page_pa = first_page + static_cast<uint64_t>(p + 1u) * 4096ULL;
            prp_list[p] = abi::cpu_to_le64(page_pa);
        }
        prp2 = d->prp_pa + static_cast<uint64_t>(slice_off);
    }

    const uint32_t nsecs = (byte_len + 511u) >> 9;
    const uint16_t cid = d->next_cid++;
    NvmeSqe sqe{};
    sqe.cdw0  = (is_write ? 0x01u : 0x02u) | (static_cast<uint32_t>(cid) << 16);
    sqe.nsid  = 1u;
    sqe.prp1  = phys_buf;
    sqe.prp2  = prp2;
    sqe.cdw10 = static_cast<uint32_t>(sector & 0xFFFFFFFFu);
    sqe.cdw11 = static_cast<uint32_t>(sector >> 32);
    sqe.cdw12 = nsecs - 1u;

    auto* iosq = reinterpret_cast<volatile NvmeSqe*>(d->iosq_va);
    // Write SQE in little-endian dwords (prp1 at dwords 6..7, prp2 at dwords 8..9).
    auto* dst = reinterpret_cast<volatile uint32_t*>(&iosq[slot]);
    dst[0]  = abi::cpu_to_le32(sqe.cdw0);
    dst[1]  = abi::cpu_to_le32(sqe.nsid);
    dst[2]  = 0; dst[3] = 0; dst[4] = 0; dst[5] = 0;
    dst[6]  = abi::cpu_to_le32(static_cast<uint32_t>(sqe.prp1 & 0xFFFFFFFFu));
    dst[7]  = abi::cpu_to_le32(static_cast<uint32_t>(sqe.prp1 >> 32));
    dst[8]  = abi::cpu_to_le32(static_cast<uint32_t>(sqe.prp2 & 0xFFFFFFFFu));
    dst[9]  = abi::cpu_to_le32(static_cast<uint32_t>(sqe.prp2 >> 32));
    dst[10] = abi::cpu_to_le32(sqe.cdw10);
    dst[11] = abi::cpu_to_le32(sqe.cdw11);
    dst[12] = abi::cpu_to_le32(sqe.cdw12);
    dst[13] = 0; dst[14] = 0; dst[15] = 0;
    return true;
}

bool nvme_wait_cqe(NvmeDev* d, abi::IoRing& ring, uint16_t* status_out) {
    auto* iocq = reinterpret_cast<volatile NvmeCqe*>(d->iocq_va);

    // Fast path: brief 64-iteration poll before blocking on IRQ.
    for (uint32_t spin = 0; spin < 64u; ++spin) {
        blk_mb();
        const uint16_t st = abi::le16_to_cpu(iocq[d->iocq_head].status);
        if ((st & 1u) == d->iocq_phase) {
            *status_out = st;
            return true;
        }
    }

    if (d->base.irq_id != 0 && !d->irq_wait_broken) {
        // Bounded IRQ-driven wait: up to 200 waits of 20 ms (~4 s total).
        bool irq_err = false;
        for (uint32_t tries = 0; tries < 200u; ++tries) {
            const int32_t r = usr::ring_call(
                ring, usr::make_sqe(abi::OpCode::kIrqWait, d->base.irq_id, 0, 0, 20u, 124));
            if (r > 0) {
                ++d->base.irq_wakeups;
            }
            blk_mb();
            const uint16_t st = abi::le16_to_cpu(iocq[d->iocq_head].status);
            if ((st & 1u) == d->iocq_phase) {
                if (r == 0) {
                    d->irq_wait_broken = true;
                }
                *status_out = st;
                return true;
            }
            if (r < 0) {
                irq_err = true;
                break;
            }
        }
        if (!irq_err) return false;
    }

    // Fallback bounded polling when no IRQ is claimed or kIrqWait is unavailable.
    for (uint32_t spin = 0; spin < 2000000u; ++spin) {
        blk_mb();
        const uint16_t st = abi::le16_to_cpu(iocq[d->iocq_head].status);
        if ((st & 1u) == d->iocq_phase) {
            *status_out = st;
            return true;
        }
        if ((spin & 0xFFu) == 0xFFu) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 122));
        }
    }
    return false;
}

bool nvme_io_direct_sg(BlkDev* self, abi::IoRing& ring, bool is_write, uint64_t sector,
                       const SgSeg* segs, size_t seg_count) {
    auto* d = reinterpret_cast<NvmeDev*>(self);
    if (!segs || seg_count == 0 || seg_count > 16u) return false;

    uint32_t total = 0;
    for (size_t i = 0; i < seg_count; ++i) {
        if (segs[i].phys_addr == 0 || segs[i].byte_len == 0) return false;
        if (segs[i].byte_len > kMaxDmaBytes - total) return false;
        if (i > 0 && (segs[i].phys_addr & 0xFFFu) != 0) return false;
        if (i + 1u < seg_count && ((segs[i].phys_addr + segs[i].byte_len) & 0xFFFu) != 0) return false;
        total += segs[i].byte_len;
    }
    if (total == 0 || (total & 511u) != 0 || total > kMaxDmaBytes) return false;

    uint64_t page_addrs[17];
    size_t npages = 0;
    for (size_t i = 0; i < seg_count; ++i) {
        uint64_t addr = segs[i].phys_addr;
        uint32_t rem = segs[i].byte_len;
        if (i == 0) {
            if (npages >= 17u) return false;
            page_addrs[npages++] = addr;
            const uint32_t first_chunk = 4096u - static_cast<uint32_t>(addr & 0xFFFu);
            if (rem <= first_chunk) {
                rem = 0;
            } else {
                rem -= first_chunk;
                addr = (addr & ~0xFFFULL) + 4096ULL;
            }
        }
        while (rem > 0) {
            if (npages >= 17u) return false;
            page_addrs[npages++] = addr;
            if (rem <= 4096u) {
                rem = 0;
            } else {
                rem -= 4096u;
                addr += 4096ULL;
            }
        }
    }
    if (npages == 0 || (npages > 2u && (npages - 1u) > kPrpEntriesPerSlot)) {
        return false;
    }

    const uint16_t slot = d->iosq_tail;
    uint64_t prp2 = 0;
    if (npages == 2u) {
        prp2 = page_addrs[1];
    } else if (npages > 2u) {
        const uintptr_t slice_off = static_cast<uintptr_t>(slot) * kPrpSlotStride;
        auto* prp_list = reinterpret_cast<volatile uint64_t*>(d->prp_va + slice_off);
        for (size_t p = 0; p < npages - 1u; ++p) {
            prp_list[p] = abi::cpu_to_le64(page_addrs[p + 1u]);
        }
        prp2 = d->prp_pa + static_cast<uint64_t>(slice_off);
    }

    const uint32_t nsecs = total >> 9;
    const uint16_t cid = d->next_cid++;
    NvmeSqe sqe{};
    sqe.cdw0  = (is_write ? 0x01u : 0x02u) | (static_cast<uint32_t>(cid) << 16);
    sqe.nsid  = 1u;
    sqe.prp1  = page_addrs[0];
    sqe.prp2  = prp2;
    sqe.cdw10 = static_cast<uint32_t>(sector & 0xFFFFFFFFu);
    sqe.cdw11 = static_cast<uint32_t>(sector >> 32);
    sqe.cdw12 = nsecs - 1u;

    auto* iosq = reinterpret_cast<volatile NvmeSqe*>(d->iosq_va);
    auto* dst = reinterpret_cast<volatile uint32_t*>(&iosq[slot]);
    dst[0]  = abi::cpu_to_le32(sqe.cdw0);
    dst[1]  = abi::cpu_to_le32(sqe.nsid);
    dst[2]  = 0; dst[3] = 0; dst[4] = 0; dst[5] = 0;
    dst[6]  = abi::cpu_to_le32(static_cast<uint32_t>(sqe.prp1 & 0xFFFFFFFFu));
    dst[7]  = abi::cpu_to_le32(static_cast<uint32_t>(sqe.prp1 >> 32));
    dst[8]  = abi::cpu_to_le32(static_cast<uint32_t>(sqe.prp2 & 0xFFFFFFFFu));
    dst[9]  = abi::cpu_to_le32(static_cast<uint32_t>(sqe.prp2 >> 32));
    dst[10] = abi::cpu_to_le32(sqe.cdw10);
    dst[11] = abi::cpu_to_le32(sqe.cdw11);
    dst[12] = abi::cpu_to_le32(sqe.cdw12);
    dst[13] = 0; dst[14] = 0; dst[15] = 0;

    d->iosq_tail = static_cast<uint16_t>((d->iosq_tail + 1u) % kQDepth);
    blk_mb();
    nv_w32(d->mmio, 0x1000u + 2u * d->dstrd_bytes, d->iosq_tail); // I/O SQ #1 Tail Doorbell

    uint16_t st = 0;
    if (!nvme_wait_cqe(d, ring, &st)) return false;
    d->iocq_head = static_cast<uint16_t>((d->iocq_head + 1u) % kQDepth);
    if (d->iocq_head == 0) d->iocq_phase ^= 1u;
    nv_w32(d->mmio, 0x1000u + 3u * d->dstrd_bytes, d->iocq_head); // I/O CQ #1 Head Doorbell
    return ((st >> 1) & 0x7FFu) == 0;
}

bool nvme_io_direct_batch(BlkDev* self, abi::IoRing& ring, const DirectReq* reqs, size_t count) {
    auto* d = reinterpret_cast<NvmeDev*>(self);
    size_t offset = 0;
    while (offset < count) {
        const size_t rem = count - offset;
        const size_t batch = (rem > kMaxBatch) ? kMaxBatch : rem;

        for (size_t j = 0; j < batch; ++j) {
            const uint16_t slot = static_cast<uint16_t>((d->iosq_tail + j) % kQDepth);
            const DirectReq& r = reqs[offset + j];
            if (!nvme_fill_sqe(d, slot, r.is_write, r.sector, r.phys_buf, r.byte_len)) {
                return false;
            }
        }

        d->iosq_tail = static_cast<uint16_t>((d->iosq_tail + batch) % kQDepth);
        blk_mb();
        nv_w32(d->mmio, 0x1000u + 2u * d->dstrd_bytes, d->iosq_tail); // I/O SQ #1 Tail Doorbell

        bool batch_ok = true;
        size_t reaped = 0;
        for (; reaped < batch; ++reaped) {
            uint16_t st = 0;
            if (!nvme_wait_cqe(d, ring, &st)) {
                batch_ok = false;
                break;
            }
            if (((st >> 1) & 0x7FFu) != 0) {
                batch_ok = false;
            }
            d->iocq_head = static_cast<uint16_t>((d->iocq_head + 1u) % kQDepth);
            if (d->iocq_head == 0) d->iocq_phase ^= 1u;
        }

        if (reaped > 0) {
            nv_w32(d->mmio, 0x1000u + 3u * d->dstrd_bytes, d->iocq_head); // I/O CQ #1 Head Doorbell
        }
        if (!batch_ok) return false;
        offset += batch;
    }
    return true;
}

bool nvme_io_one(NvmeDev* d, abi::IoRing& ring, bool is_write, uint64_t sector, uint64_t phys_buf, uint32_t byte_len) {
    DirectReq req{};
    req.is_write = is_write;
    req.sector   = sector;
    req.phys_buf = phys_buf;
    req.byte_len = byte_len;
    req.req_id   = 0;
    return nvme_io_direct_batch(&d->base, ring, &req, 1u);
}

bool nvme_read_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, char* out_buf, size_t len) {
    auto* d = reinterpret_cast<NvmeDev*>(self);
    if (len == 0) return true;
    size_t done = 0;
    while (done < len) {
        const size_t chunk = (len - done > 4096u) ? 4096u : (len - done);
        if (!nvme_io_one(d, ring, false, sector + (done >> 9), d->data_pa, static_cast<uint32_t>(chunk))) {
            return false;
        }
        const auto* src = reinterpret_cast<const volatile uint8_t*>(d->data_va);
        for (size_t i = 0; i < chunk; ++i) out_buf[done + i] = static_cast<char>(src[i]);
        done += chunk;
    }
    return true;
}

bool nvme_write_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, const char* in_buf, size_t len) {
    auto* d = reinterpret_cast<NvmeDev*>(self);
    if (len == 0) return true;
    size_t done = 0;
    while (done < len) {
        const size_t chunk = (len - done > 4096u) ? 4096u : (len - done);
        auto* dst = reinterpret_cast<volatile uint8_t*>(d->data_va);
        for (size_t i = 0; i < chunk; ++i) dst[i] = static_cast<uint8_t>(in_buf[done + i]);
        if (!nvme_io_one(d, ring, true, sector + (done >> 9), d->data_pa, static_cast<uint32_t>(chunk))) {
            return false;
        }
        done += chunk;
    }
    return true;
}

} // namespace

BlkDev* probe_nvme_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (!pinfo.present || pinfo.mmio_va == 0) return nullptr;
    auto& d = g_nvme;
    d = NvmeDev{};
    d.mmio = static_cast<uintptr_t>(pinfo.mmio_va);

    const uint64_t cap = nv_r64(d.mmio, 0x00);
    const uint32_t dstrd = static_cast<uint32_t>((cap >> 32) & 0xFu);
    d.dstrd_bytes = 4u << dstrd;

    // 1. Disable controller and wait for CSTS.RDY == 0.
    nv_w32(d.mmio, 0x14, nv_r32(d.mmio, 0x14) & ~1u);
    for (uint32_t i = 0; i < 500000u && (nv_r32(d.mmio, 0x1C) & 1u) != 0; ++i) {}
    if ((nv_r32(d.mmio, 0x1C) & 1u) != 0) return nullptr;

    // 2. Allocate Admin SQ/CQ, I/O SQ/CQ, bounce page, and per-slot PRP list page.
    const uintptr_t base = blk_dma_va_base();
    d.asq_va  = base + 0x0000;
    d.acq_va  = base + 0x1000;
    d.iosq_va = base + 0x2000;
    d.iocq_va = base + 0x3000;
    d.data_va = base + 0x4000;
    d.prp_va  = base + 0x5000;
    if (!nvme_alloc_dma(ring, d.asq_va,  &d.asq_pa) ||
        !nvme_alloc_dma(ring, d.acq_va,  &d.acq_pa) ||
        !nvme_alloc_dma(ring, d.iosq_va, &d.iosq_pa) ||
        !nvme_alloc_dma(ring, d.iocq_va, &d.iocq_pa) ||
        !nvme_alloc_dma(ring, d.data_va, &d.data_pa) ||
        !nvme_alloc_dma(ring, d.prp_va,  &d.prp_pa)) {
        return nullptr;
    }

    // 3. Configure AQA, ASQ, ACQ and enable controller (IOSQES=6 -> 64B, IOCQES=4 -> 16B, EN=1).
    nv_w32(d.mmio, 0x24, ((kQDepth - 1u) << 16) | (kQDepth - 1u));
    nv_w64(d.mmio, 0x28, d.asq_pa);
    nv_w64(d.mmio, 0x30, d.acq_pa);
    nv_w32(d.mmio, 0x14, (4u << 20) | (6u << 16) | 1u);

    for (uint32_t i = 0; i < 500000u && (nv_r32(d.mmio, 0x1C) & 1u) == 0; ++i) {}
    if ((nv_r32(d.mmio, 0x1C) & 1u) == 0) return nullptr;

    // 4. Create I/O Completion Queue #1 (opcode 0x05, PC=1 | IEN=1).
    NvmeSqe ccq{};
    ccq.cdw0  = 0x05u | (static_cast<uint32_t>(d.next_cid++) << 16);
    ccq.prp1  = d.iocq_pa;
    ccq.cdw10 = ((kQDepth - 1u) << 16) | 1u;
    ccq.cdw11 = 3u; // Physically Contiguous (PC=1) | Interrupts Enabled (IEN=1)
    if (!nvme_admin_cmd(&d, ring, ccq)) return nullptr;

    // 5. Create I/O Submission Queue #1 (opcode 0x01, CQID=1, PC=1).
    NvmeSqe csq{};
    csq.cdw0  = 0x01u | (static_cast<uint32_t>(d.next_cid++) << 16);
    csq.prp1  = d.iosq_pa;
    csq.cdw10 = ((kQDepth - 1u) << 16) | 1u;
    csq.cdw11 = (1u << 16) | 1u; // CQID=1 | PC=1
    if (!nvme_admin_cmd(&d, ring, csq)) return nullptr;

    nv_w32(d.mmio, 0x10u, 1u); // INTMC: unmask interrupt vector 0
    d.base.name = "nvme-pci";
    d.base.max_dma_bytes = kMaxDmaBytes;
    if (pinfo.irq > 0 && pinfo.irq < 32u) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 125)) == 0) {
            d.base.irq_id = pinfo.irq;
        }
    }
    d.base.read_sector = nvme_read_sector;
    d.base.write_sector = nvme_write_sector;
    d.base.io_direct_batch = nvme_io_direct_batch;
    d.base.io_direct_sg = nvme_io_direct_sg;
    return &d.base;
}

} // namespace blk
