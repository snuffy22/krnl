// VirtIO-Blk PCI block storage driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/blk_drv.h"

namespace blk {
namespace {

constexpr uintptr_t kVirtioMagic         = 0x000;
constexpr uintptr_t kVirtioVersion       = 0x004;
constexpr uintptr_t kVirtioDeviceId      = 0x008;
constexpr uintptr_t kVirtioDevFeatSel    = 0x014;
constexpr uintptr_t kVirtioDrvFeat       = 0x020;
constexpr uintptr_t kVirtioDrvFeatSel    = 0x024;
constexpr uintptr_t kVirtioQueueSel      = 0x030;
constexpr uintptr_t kVirtioQueueNumMax   = 0x034;
constexpr uintptr_t kVirtioQueueNum      = 0x038;
constexpr uintptr_t kVirtioQueueReady    = 0x044;
constexpr uintptr_t kVirtioQueueNotify   = 0x050;
constexpr uintptr_t kVirtioStatus        = 0x070;
constexpr uintptr_t kVirtioQueueDescLow  = 0x080;
constexpr uintptr_t kVirtioQueueDescHigh = 0x084;
constexpr uintptr_t kVirtioQueueDrvLow   = 0x090;
constexpr uintptr_t kVirtioQueueDrvHigh  = 0x094;
constexpr uintptr_t kVirtioQueueDevLow   = 0x0A0;
constexpr uintptr_t kVirtioQueueDevHigh  = 0x0A4;

constexpr uint16_t kVringDescFNext  = 1;
constexpr uint16_t kVringDescFWrite = 2;

struct VirtqDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct VirtioBlkReqHdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

inline uint32_t mmio_r32(uintptr_t addr) { return *reinterpret_cast<volatile uint32_t*>(addr); }
inline void mmio_w32(uintptr_t addr, uint32_t val) { *reinterpret_cast<volatile uint32_t*>(addr) = val; }
inline uint8_t pci_mmio_r8(uintptr_t addr) { return *reinterpret_cast<volatile uint8_t*>(addr); }
inline void pci_mmio_w8(uintptr_t addr, uint8_t val) { *reinterpret_cast<volatile uint8_t*>(addr) = val; }
inline uint16_t pci_mmio_r16(uintptr_t addr) { return abi::le16_to_cpu(*reinterpret_cast<volatile uint16_t*>(addr)); }
inline void pci_mmio_w16(uintptr_t addr, uint16_t val) { *reinterpret_cast<volatile uint16_t*>(addr) = abi::cpu_to_le16(val); }
inline void pci_mmio_w32(uintptr_t addr, uint32_t val) { *reinterpret_cast<volatile uint32_t*>(addr) = abi::cpu_to_le32(val); }

#if defined(__i386__) || defined(__x86_64__)
inline void io_w8(uint16_t port, uint8_t val) { asm volatile("outb %0, %1" : : "a"(val), "Nd"(port)); }
inline uint8_t io_r8(uint16_t port) { uint8_t v = 0; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
inline void io_w16(uint16_t port, uint16_t val) { asm volatile("outw %0, %1" : : "a"(val), "Nd"(port)); }
inline void io_w32(uint16_t port, uint32_t val) { asm volatile("outl %0, %1" : : "a"(val), "Nd"(port)); }
inline uint16_t io_r16(uint16_t port) { uint16_t v = 0; asm volatile("inw %1, %0" : "=a"(v) : "Nd"(port)); return v; }
#endif

struct VirtioBlkDev {
    BlkDev base;
    bool ready = false;
    bool is_pci = false;
    bool is_pci_mmio = false;
    bool is_pci_modern = false;
    bool irq_wait_broken = false;
    uintptr_t mmio = 0;
    uintptr_t modern_notify = 0;
    uintptr_t modern_isr = 0;
    uint16_t io_port = 0;
    uintptr_t dma_va = 0;
    uint64_t dma_pa = 0;
    uint16_t qsz = 8;
    uint32_t avail_off = 0x200;
    uint32_t used_off = 0x400;
    uint32_t buf_off = 0x800;
    uint16_t avail_idx = 0;
    uint16_t last_used_idx = 0;

    void ack_isr() {
        if (is_pci_modern) {
            (void)pci_mmio_r8(modern_isr);
        } else if (is_pci_mmio) {
            (void)pci_mmio_r8(mmio + 0x13);
        } else if (is_pci) {
#if defined(__i386__) || defined(__x86_64__)
            (void)io_r8(static_cast<uint16_t>(io_port + 0x13));
#endif
        } else {
            const uint32_t isr = mmio_r32(mmio + 0x060);
            if (isr != 0) mmio_w32(mmio + 0x064, isr);
        }
    }

    void notify_queue0() {
        if (is_pci_modern) {
            pci_mmio_w16(modern_notify, 0);
        } else if (is_pci_mmio) {
            pci_mmio_w16(mmio + 0x10, 0);
        } else if (is_pci) {
#if defined(__i386__) || defined(__x86_64__)
            io_w16(static_cast<uint16_t>(io_port + 0x10), 0);
#endif
        } else {
            mmio_w32(mmio + kVirtioQueueNotify, 0);
        }
    }

    bool wait_completion(abi::IoRing& ring, volatile uint16_t* used_idx_ptr) {
        // Brief fast-path poll before blocking on IRQ.
        for (uint32_t spin = 0; spin < 64u; ++spin) {
            blk_mb();
            if (*used_idx_ptr != last_used_idx) {
                if (base.irq_id != 0) ack_isr();
                return true;
            }
        }

        if (base.irq_id != 0 && !irq_wait_broken) {
            bool irq_err = false;
            for (uint32_t tries = 0; tries < 200u; ++tries) {
                const int32_t r = usr::ring_call(
                    ring, usr::make_sqe(abi::OpCode::kIrqWait, base.irq_id, 0, 0, 10u, 108));
                if (r > 0) {
                    ++base.irq_wakeups;
                }
                blk_mb();
                if (*used_idx_ptr != last_used_idx) {
                    if (r == 0) {
                        irq_wait_broken = true;
                    }
                    ack_isr();
                    return true;
                }
                if (r < 0) {
                    irq_err = true;
                    break;
                }
            }
            ack_isr();
            if (!irq_err) return false;
        }

        for (uint32_t spins = 0; spins < 2000000u; ++spins) {
            blk_mb();
            if (*used_idx_ptr != last_used_idx) {
                if (base.irq_id != 0) ack_isr();
                return true;
            }
            if ((spins & 0xFFFu) == 0xFFFu) {
                usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 110));
            }
        }
        if (base.irq_id != 0) ack_isr();
        return *used_idx_ptr != last_used_idx;
    }
};

VirtioBlkDev g_vblk{};

bool vblk_io_direct_sg(BlkDev* self, abi::IoRing& ring, bool is_write, uint64_t sector,
                       const SgSeg* segs, size_t seg_count) {
    auto* d = reinterpret_cast<VirtioBlkDev*>(self);
    if (!d->ready || !segs || seg_count == 0) return false;
    if (seg_count + 2u > static_cast<size_t>(d->qsz)) return false;

    uint32_t total = 0;
    for (size_t i = 0; i < seg_count; ++i) {
        if (segs[i].phys_addr == 0 || segs[i].byte_len == 0) return false;
        if (segs[i].byte_len > 65536u - total) return false;
        total += segs[i].byte_len;
    }
    if (total == 0 || (total & 511u) != 0) return false;

    auto* desc = reinterpret_cast<volatile VirtqDesc*>(d->dma_va + 0x000);
    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->avail_off + 2);
    auto* avail_ring = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->avail_off + 4);
    auto* used_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->used_off + 2);

    auto* hdr  = reinterpret_cast<volatile VirtioBlkReqHdr*>(d->dma_va + d->buf_off);
    auto* stat = reinterpret_cast<volatile uint8_t*>(d->dma_va + d->buf_off + 0x300u);

    hdr->type     = is_write ? 1u : 0u;
    hdr->reserved = 0;
    hdr->sector   = sector;
    *stat         = 0xFF;

    desc[0].addr  = d->dma_pa + d->buf_off;
    desc[0].len   = sizeof(VirtioBlkReqHdr);
    desc[0].flags = kVringDescFNext;
    desc[0].next  = 1;

    const uint16_t seg_flags = is_write ? kVringDescFNext : (kVringDescFNext | kVringDescFWrite);
    for (size_t i = 0; i < seg_count; ++i) {
        const uint16_t idx = static_cast<uint16_t>(i + 1u);
        desc[idx].addr  = segs[i].phys_addr;
        desc[idx].len   = segs[i].byte_len;
        desc[idx].flags = seg_flags;
        desc[idx].next  = static_cast<uint16_t>(idx + 1u);
    }

    const uint16_t stat_idx = static_cast<uint16_t>(seg_count + 1u);
    desc[stat_idx].addr  = d->dma_pa + d->buf_off + 0x300u;
    desc[stat_idx].len   = 1;
    desc[stat_idx].flags = kVringDescFWrite;
    desc[stat_idx].next  = 0;

    avail_ring[d->avail_idx % d->qsz] = 0;
    blk_mb();
    *avail_idx_ptr = ++d->avail_idx;
    blk_mb();
    d->notify_queue0();

    if (!d->wait_completion(ring, used_idx_ptr)) {
        d->last_used_idx = *used_idx_ptr;
        return false;
    }
    blk_mb();
    d->last_used_idx = *used_idx_ptr;
    return *stat == 0;
}

bool vblk_io_direct_batch(BlkDev* self, abi::IoRing& ring, const DirectReq* reqs, size_t count) {
    auto* d = reinterpret_cast<VirtioBlkDev*>(self);
    if (!d->ready || count == 0 || count > 2) return false;
    auto* desc = reinterpret_cast<volatile VirtqDesc*>(d->dma_va + 0x000);
    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->avail_off + 2);
    auto* avail_ring = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->avail_off + 4);
    auto* used_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->used_off + 2);

    for (size_t i = 0; i < count; ++i) {
        const DirectReq& q = reqs[i];
        if (q.phys_buf == 0 || q.byte_len == 0 || (q.byte_len & 511u) != 0) return false;
        const uint16_t d0 = static_cast<uint16_t>(i * 3u);
        const uint32_t h_off = d->buf_off + static_cast<uint32_t>(i) * 0x20u;
        const uint32_t s_off = d->buf_off + 0x300u + static_cast<uint32_t>(i);
        auto* hdr  = reinterpret_cast<volatile VirtioBlkReqHdr*>(d->dma_va + h_off);
        auto* stat = reinterpret_cast<volatile uint8_t*>(d->dma_va + s_off);
        hdr->type     = q.is_write ? 1u : 0u;
        hdr->reserved = 0;
        hdr->sector   = q.sector;
        *stat         = 0xFF;

        desc[d0 + 0].addr  = d->dma_pa + h_off;
        desc[d0 + 0].len   = sizeof(VirtioBlkReqHdr);
        desc[d0 + 0].flags = kVringDescFNext;
        desc[d0 + 0].next  = static_cast<uint16_t>(d0 + 1u);

        desc[d0 + 1].addr  = q.phys_buf;
        desc[d0 + 1].len   = q.byte_len;
        desc[d0 + 1].flags = q.is_write ? kVringDescFNext : (kVringDescFNext | kVringDescFWrite);
        desc[d0 + 1].next  = static_cast<uint16_t>(d0 + 2u);

        desc[d0 + 2].addr  = d->dma_pa + s_off;
        desc[d0 + 2].len   = 1;
        desc[d0 + 2].flags = kVringDescFWrite;
        desc[d0 + 2].next  = 0;

        avail_ring[d->avail_idx % d->qsz] = d0;
        ++d->avail_idx;
    }
    blk_mb();
    *avail_idx_ptr = d->avail_idx;
    blk_mb();
    d->notify_queue0();

    const uint16_t target_used = static_cast<uint16_t>(d->last_used_idx + static_cast<uint16_t>(count));
    for (uint32_t wait_iter = 0; *used_idx_ptr != target_used; ++wait_iter) {
        if (wait_iter >= 64u || !d->wait_completion(ring, used_idx_ptr)) {
            d->last_used_idx = *used_idx_ptr;
            return false;
        }
        blk_mb();
        d->last_used_idx = *used_idx_ptr;
        if (static_cast<int16_t>(d->last_used_idx - target_used) >= 0) break;
    }
    d->last_used_idx = *used_idx_ptr;
    bool all_ok = true;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t s_off = d->buf_off + 0x300u + static_cast<uint32_t>(i);
        if (*reinterpret_cast<volatile uint8_t*>(d->dma_va + s_off) != 0) all_ok = false;
    }
    return all_ok;
}

bool vblk_read_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, char* out_buf, size_t len) {
    auto* d = reinterpret_cast<VirtioBlkDev*>(self);
    if (!d->ready) return false;
    auto* desc = reinterpret_cast<volatile VirtqDesc*>(d->dma_va + 0x000);
    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->avail_off + 2);
    auto* avail_ring = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->avail_off + 4);
    auto* used_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->used_off + 2);

    auto* hdr  = reinterpret_cast<volatile VirtioBlkReqHdr*>(d->dma_va + d->buf_off + 0x000);
    auto* data = reinterpret_cast<const volatile char*>(d->dma_va + d->buf_off + 0x100);
    auto* stat = reinterpret_cast<volatile uint8_t*>(d->dma_va + d->buf_off + 0x300);

    hdr->type = 0;
    hdr->reserved = 0;
    hdr->sector = sector;
    *stat = 0xFF;

    desc[0].addr  = d->dma_pa + d->buf_off + 0x000;
    desc[0].len   = sizeof(VirtioBlkReqHdr);
    desc[0].flags = kVringDescFNext;
    desc[0].next  = 1;

    desc[1].addr  = d->dma_pa + d->buf_off + 0x100;
    desc[1].len   = 512;
    desc[1].flags = kVringDescFNext | kVringDescFWrite;
    desc[1].next  = 2;

    desc[2].addr  = d->dma_pa + d->buf_off + 0x300;
    desc[2].len   = 1;
    desc[2].flags = kVringDescFWrite;
    desc[2].next  = 0;

    avail_ring[d->avail_idx % d->qsz] = 0;
    blk_mb();
    *avail_idx_ptr = ++d->avail_idx;
    blk_mb();
    d->notify_queue0();

    if (!d->wait_completion(ring, used_idx_ptr)) {
        d->last_used_idx = *used_idx_ptr;
        return false;
    }
    blk_mb();
    d->last_used_idx = *used_idx_ptr;
    if (*stat != 0) return false;

    const size_t copy_len = len > 512 ? 512 : len;
    for (size_t i = 0; i < copy_len; ++i) out_buf[i] = data[i];
    return true;
}

bool vblk_write_sector(BlkDev* self, abi::IoRing& ring, uint64_t sector, const char* in_buf, size_t len) {
    auto* d = reinterpret_cast<VirtioBlkDev*>(self);
    if (!d->ready) return false;
    auto* desc = reinterpret_cast<volatile VirtqDesc*>(d->dma_va + 0x000);
    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->avail_off + 2);
    auto* avail_ring = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->avail_off + 4);
    auto* used_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->dma_va + d->used_off + 2);

    auto* hdr  = reinterpret_cast<volatile VirtioBlkReqHdr*>(d->dma_va + d->buf_off);
    auto* data = reinterpret_cast<volatile char*>(d->dma_va + d->buf_off + 0x100);
    auto* stat = reinterpret_cast<volatile uint8_t*>(d->dma_va + d->buf_off + 0x300);

    hdr->type     = 1;
    hdr->reserved = 0;
    hdr->sector   = sector;
    *stat         = 0xFF;

    const size_t copy_len = len > 512 ? 512 : len;
    for (size_t i = 0; i < copy_len; ++i) data[i] = in_buf[i];
    for (size_t i = copy_len; i < 512; ++i) data[i] = 0;

    desc[0].addr  = d->dma_pa + d->buf_off;
    desc[0].len   = sizeof(VirtioBlkReqHdr);
    desc[0].flags = kVringDescFNext;
    desc[0].next  = 1;

    desc[1].addr  = d->dma_pa + d->buf_off + 0x100;
    desc[1].len   = 512;
    desc[1].flags = kVringDescFNext;
    desc[1].next  = 2;

    desc[2].addr  = d->dma_pa + d->buf_off + 0x300;
    desc[2].len   = 1;
    desc[2].flags = kVringDescFWrite;
    desc[2].next  = 0;

    avail_ring[d->avail_idx % d->qsz] = 0;
    blk_mb();
    *avail_idx_ptr = ++d->avail_idx;
    blk_mb();
    d->notify_queue0();

    if (!d->wait_completion(ring, used_idx_ptr)) {
        d->last_used_idx = *used_idx_ptr;
        return false;
    }
    blk_mb();
    d->last_used_idx = *used_idx_ptr;
    return *stat == 0;
}

void bind_ops(VirtioBlkDev& d, abi::IoRing& ring, uint32_t irq) {
    d.base.name = "virtio-blk";
    d.base.max_dma_bytes = 65536u;
    d.base.read_sector = vblk_read_sector;
    d.base.write_sector = vblk_write_sector;
    d.base.io_direct_batch = vblk_io_direct_batch;
    d.base.io_direct_sg = vblk_io_direct_sg;
    if (irq != 0 &&
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, irq, 0, 0, 0, 106)) == 0) {
        d.base.irq_id = irq;
    }
}

bool init_mmio(VirtioBlkDev& d, abi::IoRing& ring, uintptr_t mmio_va, uintptr_t va) {
    uint64_t pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, 4096, 0, 101);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, dma_sqe) != 0 || pa == 0) return false;

    d.is_pci = false;
    d.mmio = mmio_va;
    d.dma_va = va;
    d.dma_pa = pa;
    d.avail_off = 0x200;
    d.used_off = 0x400;
    d.buf_off = 0x800;

    if (mmio_r32(d.mmio + kVirtioMagic) != 0x74726976u ||
        mmio_r32(d.mmio + kVirtioVersion) != 2u ||
        mmio_r32(d.mmio + kVirtioDeviceId) != 2u) {
        return false;
    }
    mmio_w32(d.mmio + kVirtioStatus, 0);
    blk_mb();
    mmio_w32(d.mmio + kVirtioStatus, 1u | 2u);
    mmio_w32(d.mmio + kVirtioDevFeatSel, 0);
    mmio_w32(d.mmio + kVirtioDrvFeatSel, 0);
    mmio_w32(d.mmio + kVirtioDrvFeat, 0);
    mmio_w32(d.mmio + kVirtioStatus, 1u | 2u | 8u);
    if ((mmio_r32(d.mmio + kVirtioStatus) & 8u) == 0) return false;

    mmio_w32(d.mmio + kVirtioQueueSel, 0);
    const uint32_t qmax = mmio_r32(d.mmio + kVirtioQueueNumMax);
    if (qmax >= 32u) d.qsz = 32;
    else if (qmax >= 16u) d.qsz = 16;
    else if (qmax >= 8u) d.qsz = 8;
    else return false;
    mmio_w32(d.mmio + kVirtioQueueNum, d.qsz);

    const uint64_t desc_pa  = d.dma_pa + 0x000;
    const uint64_t avail_pa = d.dma_pa + d.avail_off;
    const uint64_t used_pa  = d.dma_pa + d.used_off;

    mmio_w32(d.mmio + kVirtioQueueDescLow,  static_cast<uint32_t>(desc_pa));
    mmio_w32(d.mmio + kVirtioQueueDescHigh, static_cast<uint32_t>(desc_pa >> 32));
    mmio_w32(d.mmio + kVirtioQueueDrvLow,   static_cast<uint32_t>(avail_pa));
    mmio_w32(d.mmio + kVirtioQueueDrvHigh,  static_cast<uint32_t>(avail_pa >> 32));
    mmio_w32(d.mmio + kVirtioQueueDevLow,   static_cast<uint32_t>(used_pa));
    mmio_w32(d.mmio + kVirtioQueueDevHigh,  static_cast<uint32_t>(used_pa >> 32));
    mmio_w32(d.mmio + kVirtioQueueReady, 1);
    mmio_w32(d.mmio + kVirtioStatus, 1u | 2u | 8u | 4u);
    d.ready = true;
    return true;
}

bool init_pci_io(VirtioBlkDev& d, abi::IoRing& ring, uint16_t port, uintptr_t va) {
#if defined(__i386__) || defined(__x86_64__)
    d.is_pci = true;
    d.io_port = port;
    d.dma_va = va;

    io_w8(static_cast<uint16_t>(d.io_port + 0x12), 0);
    blk_mb();
    io_w8(static_cast<uint16_t>(d.io_port + 0x12), 1u | 2u);
    io_w32(static_cast<uint16_t>(d.io_port + 0x04), 0);
    io_w16(static_cast<uint16_t>(d.io_port + 0x0E), 0);
    d.qsz = io_r16(static_cast<uint16_t>(d.io_port + 0x0C));
    if (d.qsz < 4 || d.qsz > 1024) return false;

    d.avail_off = 16u * d.qsz;
    d.used_off = (d.avail_off + 6u + 2u * d.qsz + 4095u) & ~4095u;
    d.buf_off = (d.used_off + 6u + 8u * d.qsz + 4095u) & ~4095u;
    const uint32_t total_dma = d.buf_off + 4096u;

    uint64_t pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, total_dma, 0, 101);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, dma_sqe) != 0 || pa == 0) return false;
    d.dma_pa = pa;

    io_w32(static_cast<uint16_t>(d.io_port + 0x08), static_cast<uint32_t>(d.dma_pa >> 12));
    io_w8(static_cast<uint16_t>(d.io_port + 0x12), 1u | 2u | 4u);
    d.ready = true;
    return true;
#else
    (void)d; (void)ring; (void)port; (void)va;
    return false;
#endif
}

bool init_pci_mmio(VirtioBlkDev& d, abi::IoRing& ring, uintptr_t mmio_va, uintptr_t va) {
    d.is_pci = false;
    d.is_pci_mmio = true;
    d.mmio = mmio_va;
    d.dma_va = va;

    pci_mmio_w8(d.mmio + 0x12, 0);
    blk_mb();
    pci_mmio_w8(d.mmio + 0x12, 1u | 2u);
    pci_mmio_w32(d.mmio + 0x04, 0);
    pci_mmio_w16(d.mmio + 0x0E, 0);
    d.qsz = pci_mmio_r16(d.mmio + 0x0C);
    if (d.qsz < 4 || d.qsz > 1024) return false;

    d.avail_off = 16u * d.qsz;
    d.used_off = (d.avail_off + 6u + 2u * d.qsz + 4095u) & ~4095u;
    d.buf_off = (d.used_off + 6u + 8u * d.qsz + 4095u) & ~4095u;
    const uint32_t total_dma = d.buf_off + 4096u;

    uint64_t pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, total_dma, 0, 101);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, dma_sqe) != 0 || pa == 0) return false;
    d.dma_pa = pa;

    pci_mmio_w32(d.mmio + 0x08, static_cast<uint32_t>(d.dma_pa >> 12));
    pci_mmio_w8(d.mmio + 0x12, 1u | 2u | 4u);
    d.ready = true;
    return true;
}

bool init_pci_modern(VirtioBlkDev& d, abi::IoRing& ring, uintptr_t bar_va,
                     const abi::VirtioPciCaps& caps, uintptr_t va) {
    if (!caps.valid || bar_va == 0) return false;
    d.is_pci = false;
    d.is_pci_mmio = false;
    d.is_pci_modern = true;
    const uintptr_t cfg = bar_va + caps.common_off;
    d.mmio = cfg;
    d.modern_isr = bar_va + caps.isr_off;
    d.dma_va = va;
    d.avail_off = 0x200;
    d.used_off = 0x400;
    d.buf_off = 0x800;

    uint64_t pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, 4096, 0, 101);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, dma_sqe) != 0 || pa == 0) return false;
    d.dma_pa = pa;

    pci_mmio_w8(cfg + 0x14, 0);
    blk_mb();
    pci_mmio_w8(cfg + 0x14, 1u | 2u);
    pci_mmio_w32(cfg + 0x08, 0);
    pci_mmio_w32(cfg + 0x0C, 0);
    pci_mmio_w32(cfg + 0x08, 1);
    pci_mmio_w32(cfg + 0x0C, 1u);
    pci_mmio_w8(cfg + 0x14, 1u | 2u | 8u);
    if ((pci_mmio_r8(cfg + 0x14) & 8u) == 0) return false;

    pci_mmio_w16(cfg + 0x16, 0);
    const uint16_t qmax = pci_mmio_r16(cfg + 0x18);
    if (qmax >= 32u) d.qsz = 32;
    else if (qmax >= 16u) d.qsz = 16;
    else if (qmax >= 8u) d.qsz = 8;
    else return false;
    pci_mmio_w16(cfg + 0x18, d.qsz);
    const uint16_t notify_off = pci_mmio_r16(cfg + 0x1E);
    d.modern_notify = bar_va + caps.notify_off + static_cast<uintptr_t>(notify_off) * caps.notify_mult;

    const uint64_t desc_pa  = d.dma_pa + 0x000;
    const uint64_t avail_pa = d.dma_pa + d.avail_off;
    const uint64_t used_pa  = d.dma_pa + d.used_off;
    pci_mmio_w32(cfg + 0x20, static_cast<uint32_t>(desc_pa));
    pci_mmio_w32(cfg + 0x24, static_cast<uint32_t>(desc_pa >> 32));
    pci_mmio_w32(cfg + 0x28, static_cast<uint32_t>(avail_pa));
    pci_mmio_w32(cfg + 0x2C, static_cast<uint32_t>(avail_pa >> 32));
    pci_mmio_w32(cfg + 0x30, static_cast<uint32_t>(used_pa));
    pci_mmio_w32(cfg + 0x34, static_cast<uint32_t>(used_pa >> 32));
    pci_mmio_w16(cfg + 0x1C, 1);
    pci_mmio_w8(cfg + 0x14, 1u | 2u | 8u | 4u);
    d.ready = true;
    return true;
}

} // namespace

BlkDev* probe_virtio_blk_mmio(abi::IoRing& ring, uintptr_t mmio_va, uint32_t irq) {
    if (mmio_va == 0 || g_vblk.ready) return nullptr;
    g_vblk = VirtioBlkDev{};
    const bool ok = (mmio_r32(mmio_va + kVirtioMagic) == 0x74726976u)
                        ? init_mmio(g_vblk, ring, mmio_va, blk_dma_va_base())
                        : init_pci_mmio(g_vblk, ring, mmio_va, blk_dma_va_base());
    if (!ok) return nullptr;
    bind_ops(g_vblk, ring, irq);
    return &g_vblk.base;
}

BlkDev* probe_virtio_blk_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    // BootInfo and PCI enumeration can describe the same device.
    // Preserve the queue and operations of the already published instance.
    if (g_vblk.ready) return nullptr;
    g_vblk = VirtioBlkDev{};
    bool ok = false;
    if (pinfo.virtio.valid && pinfo.mmio_va != 0) {
        ok = init_pci_modern(g_vblk, ring, static_cast<uintptr_t>(pinfo.mmio_va),
                             pinfo.virtio, blk_dma_va_base());
    } else if (!pinfo.bar0_is_io && pinfo.mmio_va != 0) {
        ok = init_pci_mmio(g_vblk, ring, static_cast<uintptr_t>(pinfo.mmio_va), blk_dma_va_base());
    } else if (pinfo.bar0_is_io && pinfo.bar0_addr != 0) {
        ok = init_pci_io(g_vblk, ring, static_cast<uint16_t>(pinfo.bar0_addr), blk_dma_va_base());
    }
    if (!ok) return nullptr;
    bind_ops(g_vblk, ring, pinfo.irq);
    return &g_vblk.base;
}

} // namespace blk
