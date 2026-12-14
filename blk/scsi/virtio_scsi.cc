// VirtIO-SCSI PCI host bus adapter driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "scsi/scsi.h"

// Native VirtIO-SCSI 1.0 Modern PCI HBA Driver (1af4:1048 / 1af4:1004).
// Uses requestq (virtqueue 2) over VirtIO 1.0 modern PCI transport.

namespace blk::scsi {
namespace {

constexpr uint16_t kVringDescFNext  = 1u;
constexpr uint16_t kVringDescFWrite = 2u;
constexpr uint16_t kVscsiQsz        = 32u;
constexpr size_t   kVscsiMaxSg      = 16u;

struct [[gnu::packed]] VringDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct [[gnu::packed]] VringAvail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[kVscsiQsz];
};

struct [[gnu::packed]] VringUsedElem {
    uint32_t id;
    uint32_t len;
};

struct [[gnu::packed]] VringUsed {
    uint16_t      flags;
    uint16_t      idx;
    VringUsedElem ring[kVscsiQsz];
};

struct [[gnu::packed]] VirtioScsiCmdReq {
    uint8_t  lun[8];
    uint64_t id;
    uint8_t  task_attr;
    uint8_t  prio;
    uint8_t  crn;
    uint8_t  cdb[32];
};
static_assert(sizeof(VirtioScsiCmdReq) == 51);

struct [[gnu::packed]] VirtioScsiCmdResp {
    uint32_t sense_len;
    uint32_t resid;
    uint16_t status_qualifier;
    uint8_t  status;
    uint8_t  response;
    uint8_t  sense[96];
};
static_assert(sizeof(VirtioScsiCmdResp) == 108);

struct VirtioScsiDma {
    VringDesc         desc[kVscsiQsz]; // 0x0000..0x01FF
    VringAvail        avail;           // 0x0200..0x0243
    uint8_t           pad1[3516];      // align used to 4096
    VringUsed         used;            // 0x1000..0x1103
    uint8_t           pad2[3836];      // align req/resp to 8192
    VirtioScsiCmdReq  req;             // 0x2000..0x2032
    uint8_t           pad3[13];
    VirtioScsiCmdResp resp;            // 0x2040..0x20AB
    uint8_t           pad4[3924];      // align data to 12288
    uint8_t           data[4096];      // 0x3000..0x3FFF
};
static_assert(sizeof(VirtioScsiDma) == 16384);
static_assert(offsetof(VirtioScsiDma, avail) == 0x0200u);
static_assert(offsetof(VirtioScsiDma, used) == 0x1000u);
static_assert(offsetof(VirtioScsiDma, req) == 0x2000u);
static_assert(offsetof(VirtioScsiDma, resp) == 0x2040u);
static_assert(offsetof(VirtioScsiDma, data) == 0x3000u);

struct VirtioScsiHba {
    ScsiHba        base;
    uintptr_t      cfg = 0;
    uintptr_t      notify = 0;
    uintptr_t      isr = 0;
    VirtioScsiDma* dma = nullptr;
    uint64_t       dma_pa = 0;
    uint16_t       qsz = kVscsiQsz;
    uint16_t       last_used = 0;
    uint64_t       tag = 1;
    uint32_t       irq_id = 0;
    bool           irq_wait_broken = false;
};

VirtioScsiHba g_vscsi{};

inline uint8_t  r8(uintptr_t a)  { return *reinterpret_cast<volatile uint8_t*>(a); }
inline uint16_t r16(uintptr_t a) { return abi::le16_to_cpu(*reinterpret_cast<volatile uint16_t*>(a)); }
inline void w8(uintptr_t a, uint8_t v)   { *reinterpret_cast<volatile uint8_t*>(a) = v; blk_mb(); }
inline void w16(uintptr_t a, uint16_t v) { *reinterpret_cast<volatile uint16_t*>(a) = abi::cpu_to_le16(v); blk_mb(); }
inline void w32(uintptr_t a, uint32_t v) { *reinterpret_cast<volatile uint32_t*>(a) = abi::cpu_to_le32(v); blk_mb(); }

bool vscsi_wait_completion(VirtioScsiHba* d, abi::IoRing& ring) {
    auto* used_idx_ptr = reinterpret_cast<volatile uint16_t*>(&d->dma->used.idx);

    // Fast path: brief poll for immediate completion before blocking on IRQ.
    for (uint32_t fast = 0; fast < 64u; ++fast) {
        const uint16_t uidx = abi::le16_to_cpu(*used_idx_ptr);
        if (uidx != d->last_used) {
            d->last_used = uidx;
            if (d->irq_id != 0u && d->isr != 0u) (void)r8(d->isr);
            return true;
        }
    }

    // IRQ-driven wait when IRQ is claimed and delivering wakeups.
    if (d->irq_id != 0u && !d->irq_wait_broken) {
        bool fallback = false;
        for (uint32_t tries = 0; tries < 200u; ++tries) {
            const int32_t r = usr::ring_call(
                ring, usr::make_sqe(abi::OpCode::kIrqWait, d->irq_id, 0, 0, 10u, 124));
            blk_mb();
            if (d->isr != 0u) (void)r8(d->isr);
            const uint16_t uidx = abi::le16_to_cpu(*used_idx_ptr);
            if (uidx != d->last_used) {
                if (r == 0) {
                    // Completed during timeout with no IRQ delivered; disable kIrqWait.
                    d->irq_wait_broken = true;
                }
                d->last_used = uidx;
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqPoll, d->irq_id, 0, 0, 0, 128));
                return true;
            }
            if (r < 0) {
                d->irq_wait_broken = true;
                fallback = true;
                break;
            }
        }
        if (!fallback) return false;
    }

    // Bounded polling fallback.
    for (uint32_t spin = 0; spin < 2000000u; ++spin) {
        const uint16_t uidx = abi::le16_to_cpu(*used_idx_ptr);
        if (uidx != d->last_used) {
            d->last_used = uidx;
            return true;
        }
        if ((spin & 0x3FFFu) == 0x3FFFu) {
            usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 125));
        }
    }
    return false;
}

bool vscsi_exec_cdb_sg(ScsiHba* hba, abi::IoRing& ring, uint8_t target, uint8_t lun,
                       const uint8_t* cdb, uint8_t cdb_len, ScsiDir dir,
                       const SgSeg* segs, size_t seg_count, uint8_t* out_status) {
    auto* d = reinterpret_cast<VirtioScsiHba*>(hba);
    if (!cdb || cdb_len == 0u || cdb_len > 32u) return false;
    if (dir != ScsiDir::kNone && seg_count > 0u) {
        if (!segs || seg_count > kVscsiMaxSg || (seg_count + 2u) > d->qsz) return false;
        for (size_t i = 0; i < seg_count; ++i) {
            if (segs[i].phys_addr == 0u || segs[i].byte_len == 0u) return false;
        }
    }

    auto& req  = d->dma->req;
    auto& resp = d->dma->resp;
    req = VirtioScsiCmdReq{};
    req.lun[0] = 1u;
    req.lun[1] = target;
    req.lun[2] = 0u;
    req.lun[3] = lun;
    req.id     = abi::cpu_to_le64(d->tag++);
    for (uint8_t i = 0; i < cdb_len; ++i) req.cdb[i] = cdb[i];

    resp = VirtioScsiCmdResp{};
    resp.status   = 0xFFu;
    resp.response = 0xFFu;

    const uint64_t req_pa  = d->dma_pa + offsetof(VirtioScsiDma, req);
    const uint64_t resp_pa = d->dma_pa + offsetof(VirtioScsiDma, resp);

    auto set_desc = [&](uint16_t idx, uint64_t pa, uint32_t len, uint16_t flags, uint16_t next) {
        d->dma->desc[idx].addr  = abi::cpu_to_le64(pa);
        d->dma->desc[idx].len   = abi::cpu_to_le32(len);
        d->dma->desc[idx].flags = abi::cpu_to_le16(flags);
        d->dma->desc[idx].next  = abi::cpu_to_le16(next);
    };

    if (dir == ScsiDir::kNone || seg_count == 0u) {
        set_desc(0u, req_pa,  sizeof(VirtioScsiCmdReq),  kVringDescFNext,  1u);
        set_desc(1u, resp_pa, sizeof(VirtioScsiCmdResp), kVringDescFWrite, 0u);
    } else if (dir == ScsiDir::kIn) {
        // Device-readable (req) first, then device-writable (resp, data_in[0..seg_count-1])
        set_desc(0u, req_pa,  sizeof(VirtioScsiCmdReq),  kVringDescFNext,                    1u);
        set_desc(1u, resp_pa, sizeof(VirtioScsiCmdResp), kVringDescFWrite | kVringDescFNext, 2u);
        for (size_t i = 0; i < seg_count; ++i) {
            const uint16_t idx = static_cast<uint16_t>(2u + i);
            const bool last = (i + 1u == seg_count);
            const uint16_t fl = last ? kVringDescFWrite : static_cast<uint16_t>(kVringDescFWrite | kVringDescFNext);
            set_desc(idx, segs[i].phys_addr, segs[i].byte_len, fl, last ? 0u : static_cast<uint16_t>(idx + 1u));
        }
    } else {
        // Device-readable (req, data_out[0..seg_count-1]) first, then device-writable (resp)
        set_desc(0u, req_pa, sizeof(VirtioScsiCmdReq), kVringDescFNext, 1u);
        for (size_t i = 0; i < seg_count; ++i) {
            const uint16_t idx = static_cast<uint16_t>(1u + i);
            set_desc(idx, segs[i].phys_addr, segs[i].byte_len, kVringDescFNext, static_cast<uint16_t>(idx + 1u));
        }
        set_desc(static_cast<uint16_t>(1u + seg_count), resp_pa, sizeof(VirtioScsiCmdResp), kVringDescFWrite, 0u);
    }

    const uint16_t aidx = abi::le16_to_cpu(d->dma->avail.idx);
    d->dma->avail.ring[aidx % d->qsz] = 0u;
    blk_mb();
    d->dma->avail.idx = abi::cpu_to_le16(static_cast<uint16_t>(aidx + 1u));
    blk_mb();
    w16(d->notify, 2u); // Notify requestq (queue 2)

    if (!vscsi_wait_completion(d, ring)) return false;
    blk_mb();

    const uint8_t vresp = *reinterpret_cast<volatile uint8_t*>(&resp.response);
    const uint8_t scsi_st = *reinterpret_cast<volatile uint8_t*>(&resp.status);
    if (out_status) *out_status = scsi_st;
    if (vresp != 0u) return false; // Target absent / transport error
    return (scsi_st == kScsiStatusGood);
}

bool vscsi_exec_cdb(ScsiHba* hba, abi::IoRing& ring, uint8_t target, uint8_t lun,
                    const uint8_t* cdb, uint8_t cdb_len, ScsiDir dir,
                    void* buf, uint32_t buf_len, uint8_t* out_status) {
    auto* d = reinterpret_cast<VirtioScsiHba*>(hba);
    if (!cdb || cdb_len == 0u || cdb_len > 32u || buf_len > sizeof(d->dma->data)) return false;

    if (dir == ScsiDir::kOut && buf && buf_len > 0u) {
        const auto* src = static_cast<const uint8_t*>(buf);
        for (uint32_t i = 0; i < buf_len; ++i) d->dma->data[i] = src[i];
    }

    bool ok = false;
    if (dir == ScsiDir::kNone || !buf || buf_len == 0u) {
        ok = vscsi_exec_cdb_sg(hba, ring, target, lun, cdb, cdb_len, ScsiDir::kNone, nullptr, 0u, out_status);
    } else {
        const SgSeg seg{d->dma_pa + offsetof(VirtioScsiDma, data), buf_len};
        ok = vscsi_exec_cdb_sg(hba, ring, target, lun, cdb, cdb_len, dir, &seg, 1u, out_status);
    }
    if (!ok) return false;

    if (dir == ScsiDir::kIn && buf && buf_len > 0u) {
        auto* dst = static_cast<uint8_t*>(buf);
        const auto* src = reinterpret_cast<const volatile uint8_t*>(d->dma->data);
        for (uint32_t i = 0; i < buf_len; ++i) dst[i] = src[i];
    }
    return true;
}

} // namespace

BlkDev* probe_virtio_scsi_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (!pinfo.virtio.valid || pinfo.mmio_va == 0) return nullptr;
    if (pinfo.vendor != abi::kPciVendVirtio || (pinfo.device != 0x1048u && pinfo.device != 0x1004u)) {
        return nullptr;
    }

    VirtioScsiHba& d = g_vscsi;
    d = VirtioScsiHba{};
    const uintptr_t bar_va = static_cast<uintptr_t>(pinfo.mmio_va);
    d.cfg = bar_va + pinfo.virtio.common_off;
    d.isr = bar_va + pinfo.virtio.isr_off;

    // Allocate 16 KiB contiguous DMA for requestq + req/resp + 4 KiB data buffer
    uint64_t pa = 0;
    const uintptr_t va = blk_dma_va_base();
    abi::Sqe sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, sizeof(VirtioScsiDma), 0, 126);
    sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, sqe) != 0 || pa == 0) return nullptr;

    d.dma    = reinterpret_cast<VirtioScsiDma*>(va);
    d.dma_pa = pa;
    auto* raw = reinterpret_cast<uint8_t*>(va);
    for (size_t i = 0; i < sizeof(VirtioScsiDma); ++i) raw[i] = 0u;

    // VirtIO 1.0 Modern handshake
    w8(d.cfg + 0x14, 0u); // Reset
    w8(d.cfg + 0x14, 1u | 2u); // ACK | DRIVER
    w32(d.cfg + 0x08, 0u); w32(d.cfg + 0x0C, 0u);
    w32(d.cfg + 0x08, 1u); w32(d.cfg + 0x0C, 1u); // VIRTIO_F_VERSION_1
    w8(d.cfg + 0x14, 1u | 2u | 8u); // FEATURES_OK
    if ((r8(d.cfg + 0x14) & 8u) == 0u) return nullptr;

    // Configure requestq (queue 2)
    w16(d.cfg + 0x16, 2u);
    const uint16_t max_q = r16(d.cfg + 0x18);
    if (max_q < 4u) return nullptr;
    d.qsz = (max_q < kVscsiQsz) ? max_q : kVscsiQsz;
    w16(d.cfg + 0x18, d.qsz);
    const uint16_t noff = r16(d.cfg + 0x1E);
    d.notify = bar_va + pinfo.virtio.notify_off + static_cast<uintptr_t>(noff) * pinfo.virtio.notify_mult;

    const uint64_t desc_pa  = pa;
    const uint64_t avail_pa = pa + offsetof(VirtioScsiDma, avail);
    const uint64_t used_pa  = pa + offsetof(VirtioScsiDma, used);
    w32(d.cfg + 0x20, static_cast<uint32_t>(desc_pa));
    w32(d.cfg + 0x24, static_cast<uint32_t>(desc_pa >> 32));
    w32(d.cfg + 0x28, static_cast<uint32_t>(avail_pa));
    w32(d.cfg + 0x2C, static_cast<uint32_t>(avail_pa >> 32));
    w32(d.cfg + 0x30, static_cast<uint32_t>(used_pa));
    w32(d.cfg + 0x34, static_cast<uint32_t>(used_pa >> 32));
    w16(d.cfg + 0x1C, 1u); // queue_enable = 1
    w8(d.cfg + 0x14, 1u | 2u | 8u | 4u); // DRIVER_OK

    if (pinfo.irq > 0u && pinfo.irq < 32u) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 127)) == 0) {
            d.irq_id = pinfo.irq;
        }
    }

    d.base.name          = "virtio-scsi";
    d.base.max_targets   = 8u;
    d.base.host_id       = 7u;
    d.base.max_dma_bytes = (d.qsz >= 18u) ? 65536u
                                          : ((d.qsz > 2u) ? static_cast<uint32_t>(d.qsz - 2u) * 4096u : 4096u);
    d.base.exec_cdb      = vscsi_exec_cdb;
    d.base.exec_cdb_sg   = vscsi_exec_cdb_sg;
    return attach_scsi_disk(&d.base, ring);
}

} // namespace blk::scsi
