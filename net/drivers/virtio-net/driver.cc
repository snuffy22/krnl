// VirtIO-Net PCI network interface driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

namespace net {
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
constexpr uintptr_t kVirtioConfig        = 0x100;

constexpr uint16_t kVringDescFWrite = 2;
constexpr uint32_t kBufStride       = 1536u;
constexpr uint16_t kMaxRxSlots      = 16u;
constexpr uint16_t kMaxTxSlots      = 8u;
// Legacy PCI can require two 32 KiB vrings plus the 36 KiB packet pool.
// The 128 KiB DMA window ends at offset 0x130000, below the first
// client mapping (SHM IDs start at one, at offset 0x140000 or higher).
constexpr uintptr_t kDmaWindowBytes = 0x20000u;

struct VirtqDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct VirtqUsedElem {
    uint32_t id;
    uint32_t len;
};

struct NetQueue {
    uintptr_t va = 0;
    uint64_t pa = 0;
    uint16_t qsz = 8;
    uint32_t avail_off = 0x100;
    uint32_t used_off = 0x200;
    uint16_t avail_idx = 0;
    uint16_t last_used_idx = 0;
};

inline uint32_t mmio_r32(uintptr_t addr) { return *reinterpret_cast<volatile uint32_t*>(addr); }
inline void mmio_w32(uintptr_t addr, uint32_t val) { *reinterpret_cast<volatile uint32_t*>(addr) = val; }
inline uint8_t mmio_r8(uintptr_t addr) { return *reinterpret_cast<volatile uint8_t*>(addr); }
inline void pci_mmio_w8(uintptr_t addr, uint8_t val) { *reinterpret_cast<volatile uint8_t*>(addr) = val; }
inline uint16_t pci_mmio_r16(uintptr_t addr) { return abi::le16_to_cpu(*reinterpret_cast<volatile uint16_t*>(addr)); }
inline void pci_mmio_w16(uintptr_t addr, uint16_t val) { *reinterpret_cast<volatile uint16_t*>(addr) = abi::cpu_to_le16(val); }
inline uint32_t pci_mmio_r32(uintptr_t addr) { return abi::le32_to_cpu(*reinterpret_cast<volatile uint32_t*>(addr)); }
inline void pci_mmio_w32(uintptr_t addr, uint32_t val) { *reinterpret_cast<volatile uint32_t*>(addr) = abi::cpu_to_le32(val); }

#if defined(__i386__) || defined(__x86_64__)
inline void io_w8(uint16_t port, uint8_t val) { asm volatile("outb %0, %1" : : "a"(val), "Nd"(port)); }
inline void io_w16(uint16_t port, uint16_t val) { asm volatile("outw %0, %1" : : "a"(val), "Nd"(port)); }
inline void io_w32(uint16_t port, uint32_t val) { asm volatile("outl %0, %1" : : "a"(val), "Nd"(port)); }
inline uint8_t io_r8(uint16_t port) { uint8_t v = 0; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
inline uint16_t io_r16(uint16_t port) { uint16_t v = 0; asm volatile("inw %1, %0" : "=a"(v) : "Nd"(port)); return v; }
inline uint32_t io_r32(uint16_t port) { uint32_t v = 0; asm volatile("inl %1, %0" : "=a"(v) : "Nd"(port)); return v; }
#endif

struct VirtioNetDev {
    NicDev base;
    bool is_pci = false;
    bool is_pci_mmio = false;
    uintptr_t mmio = 0;
    uint16_t io_port = 0;
    size_t hdr_len = 12;
    NetQueue rxq;
    NetQueue txq;
    uintptr_t pkt_va = 0;
    uint64_t pkt_pa = 0;
    uint16_t rx_slots = 0;
    uint16_t tx_slots = 0;
    uint32_t tx_buf_base_off = 0;
    uint16_t tx_free_mask = 0;
    uint16_t tx_in_flight = 0;

    void notify_queue(uint16_t qidx) {
        if (is_pci_mmio) {
            pci_mmio_w16(mmio + 0x10, qidx);
        } else if (is_pci) {
#if defined(__i386__) || defined(__x86_64__)
            io_w16(static_cast<uint16_t>(io_port + 0x10), qidx);
#endif
        } else {
            mmio_w32(mmio + kVirtioQueueNotify, qidx);
        }
    }

    void post_rx_buffers() {
        auto* desc = reinterpret_cast<volatile VirtqDesc*>(rxq.va);
        auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(rxq.va + rxq.avail_off + 2);
        auto* avail_ring = reinterpret_cast<volatile uint16_t*>(rxq.va + rxq.avail_off + 4);
        for (uint16_t i = 0; i < rx_slots; ++i) {
            desc[i].addr  = pkt_pa + static_cast<uint64_t>(i) * kBufStride;
            desc[i].len   = kBufStride;
            desc[i].flags = kVringDescFWrite;
            desc[i].next  = 0;
            avail_ring[rxq.avail_idx % rxq.qsz] = i;
            ++rxq.avail_idx;
        }
        nic_mb();
        *avail_idx_ptr = rxq.avail_idx;
        nic_mb();
        notify_queue(0);
    }
};

VirtioNetDev g_vnet{};

void vnet_ack_irq(NicDev* self) {
    auto* d = reinterpret_cast<VirtioNetDev*>(self);
    if (d->is_pci_mmio) {
        (void)mmio_r8(d->mmio + 0x13);
    } else if (d->is_pci) {
#if defined(__i386__) || defined(__x86_64__)
        (void)io_r8(static_cast<uint16_t>(d->io_port + 0x13));
#endif
    } else if (d->mmio != 0) {
        const uint32_t isr = mmio_r32(d->mmio + 0x060);
        if (isr != 0) mmio_w32(d->mmio + 0x064, isr);
    }
}

void vnet_reap_tx(VirtioNetDev* d) {
    const auto* used_idx_ptr = reinterpret_cast<const volatile uint16_t*>(d->txq.va + d->txq.used_off + 2);
    const auto* used_ring = reinterpret_cast<const volatile VirtqUsedElem*>(d->txq.va + d->txq.used_off + 4);
    const uint16_t cur_used = *used_idx_ptr;
    if (cur_used == d->txq.last_used_idx) return;
    nic_mb();
    while (d->txq.last_used_idx != cur_used) {
        const uint32_t slot = static_cast<uint32_t>(d->txq.last_used_idx) % d->txq.qsz;
        const uint32_t desc_id = used_ring[slot].id;
        ++d->txq.last_used_idx;
        if (desc_id < d->tx_slots) {
            const uint16_t bit = static_cast<uint16_t>(1u << desc_id);
            if ((d->tx_free_mask & bit) == 0u) {
                d->tx_free_mask |= bit;
                if (d->tx_in_flight > 0u) --d->tx_in_flight;
            }
        } else if (d->tx_in_flight > 0u) {
            --d->tx_in_flight;
        }
    }
}

bool vnet_wait_tx(VirtioNetDev* d, NicDev* self, abi::IoRing& ring, bool drain_all) {
    auto is_done = [&]() {
        return drain_all ? (d->tx_in_flight == 0u) : (d->tx_free_mask != 0u);
    };
    vnet_reap_tx(d);
    if (is_done()) return true;

    const auto* used_idx_ptr = reinterpret_cast<const volatile uint16_t*>(d->txq.va + d->txq.used_off + 2);
    for (uint32_t spin = 0; spin < 4096u; ++spin) {
        if (*used_idx_ptr != d->txq.last_used_idx) {
            vnet_reap_tx(d);
            if (is_done()) return true;
        }
    }

    if (d->base.irq_id != 0) {
        for (uint32_t tries = 0; tries < 50u && !is_done(); ++tries) {
            if (d->base.rx_has_pending && d->base.rx_has_pending(self)) {
                for (uint32_t s = 0; s < 4096u && *used_idx_ptr == d->txq.last_used_idx; ++s) {}
            } else {
                nic_wait_rx_irq(self, ring);
            }
            vnet_reap_tx(d);
        }
    } else {
        for (uint32_t spin = 0; spin < 200000u && !is_done(); ++spin) {
            if (*used_idx_ptr != d->txq.last_used_idx) {
                vnet_reap_tx(d);
            }
        }
    }
    vnet_reap_tx(d);
    return is_done();
}

void vnet_tx_frame(NicDev* self, abi::IoRing& ring, const uint8_t* frame, size_t frame_len) {
    auto* d = reinterpret_cast<VirtioNetDev*>(self);
    if (frame_len == 0 || frame_len > 1514u || d->tx_slots == 0) return;

    vnet_reap_tx(d);
    if (d->tx_free_mask == 0u) {
        if (!vnet_wait_tx(d, self, ring, false)) return;
    }

    uint16_t slot = 0;
    while (slot < d->tx_slots && (d->tx_free_mask & static_cast<uint16_t>(1u << slot)) == 0u) {
        ++slot;
    }
    if (slot >= d->tx_slots) return;

    const uint32_t buf_off = d->tx_buf_base_off + static_cast<uint32_t>(slot) * kBufStride;
    auto* buf = reinterpret_cast<uint8_t*>(d->pkt_va + buf_off);
    for (size_t i = 0; i < d->hdr_len; ++i) buf[i] = 0;
    nic_fast_copy(buf + d->hdr_len, frame, frame_len);

    auto* desc = reinterpret_cast<volatile VirtqDesc*>(d->txq.va);
    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->txq.va + d->txq.avail_off + 2);
    auto* avail_ring = reinterpret_cast<volatile uint16_t*>(d->txq.va + d->txq.avail_off + 4);

    desc[slot].addr  = d->pkt_pa + buf_off;
    desc[slot].len   = static_cast<uint32_t>(d->hdr_len + frame_len);
    desc[slot].flags = 0;
    desc[slot].next  = 0;

    d->tx_free_mask &= static_cast<uint16_t>(~(1u << slot));
    ++d->tx_in_flight;

    avail_ring[d->txq.avail_idx % d->txq.qsz] = slot;
    nic_mb();
    *avail_idx_ptr = ++d->txq.avail_idx;
    nic_mb();
    d->notify_queue(1);
}

bool vnet_tx_frame_direct(NicDev* self, abi::IoRing& ring, uint32_t shm_id, uint32_t shm_off, size_t frame_len) {
    auto* d = reinterpret_cast<VirtioNetDev*>(self);
    if (shm_id == 0 || frame_len == 0 || frame_len > 1514u || d->tx_slots == 0) return false;
    uint64_t payload_pa = 0;
    abi::Sqe pin = usr::make_sqe(abi::OpCode::kDmaAlloc, shm_id, 0, static_cast<uint32_t>(frame_len), 1, 113);
    pin.offset = shm_off;
    pin.aux[0] = reinterpret_cast<uintptr_t>(&payload_pa);
    if (usr::ring_call(ring, pin) != 0 || payload_pa == 0) return false;

    if (!vnet_wait_tx(d, self, ring, true)) return false;

    const uint32_t hdr_off = d->tx_buf_base_off;
    auto* buf = reinterpret_cast<uint8_t*>(d->pkt_va + hdr_off);
    for (size_t i = 0; i < d->hdr_len; ++i) buf[i] = 0;

    auto* desc = reinterpret_cast<volatile VirtqDesc*>(d->txq.va);
    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->txq.va + d->txq.avail_off + 2);
    auto* avail_ring = reinterpret_cast<volatile uint16_t*>(d->txq.va + d->txq.avail_off + 4);

    desc[0].addr  = d->pkt_pa + hdr_off;
    desc[0].len   = static_cast<uint32_t>(d->hdr_len);
    desc[0].flags = 1u; // NEXT
    desc[0].next  = 1;
    desc[1].addr  = payload_pa;
    desc[1].len   = static_cast<uint32_t>(frame_len);
    desc[1].flags = 0;
    desc[1].next  = 0;

    d->tx_free_mask &= static_cast<uint16_t>(~1u);
    ++d->tx_in_flight;

    avail_ring[d->txq.avail_idx % d->txq.qsz] = 0;
    nic_mb();
    *avail_idx_ptr = ++d->txq.avail_idx;
    nic_mb();
    d->notify_queue(1);
    return vnet_wait_tx(d, self, ring, true);
}

bool vnet_rx_has_pending(const NicDev* self) {
    const auto* d = reinterpret_cast<const VirtioNetDev*>(self);
    const auto* used_idx_ptr = reinterpret_cast<const volatile uint16_t*>(d->rxq.va + d->rxq.used_off + 2);
    return *used_idx_ptr != d->rxq.last_used_idx;
}

bool vnet_rx_pop(NicDev* self, const volatile uint8_t** frame_out, uint32_t* len_out, uint32_t* token_out) {
    auto* d = reinterpret_cast<VirtioNetDev*>(self);
    auto* used_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->rxq.va + d->rxq.used_off + 2);
    auto* used_ring = reinterpret_cast<volatile VirtqUsedElem*>(d->rxq.va + d->rxq.used_off + 4);
    if (*used_idx_ptr == d->rxq.last_used_idx) return false;
    const uint32_t slot = d->rxq.last_used_idx % d->rxq.qsz;
    const uint32_t desc_id = used_ring[slot].id;
    const uint32_t rlen = used_ring[slot].len;
    ++d->rxq.last_used_idx;
    *token_out = desc_id;
    if (desc_id >= d->rx_slots || rlen <= d->hdr_len) {
        *frame_out = nullptr;
        *len_out = 0;
        return true;
    }
    *frame_out = reinterpret_cast<const volatile uint8_t*>(
        d->pkt_va + static_cast<uintptr_t>(desc_id) * kBufStride + d->hdr_len);
    *len_out = rlen - static_cast<uint32_t>(d->hdr_len);
    return true;
}

void vnet_rx_repost(NicDev* self, uint32_t token) {
    auto* d = reinterpret_cast<VirtioNetDev*>(self);
    if (token >= d->rx_slots) return;
    auto* avail_idx_ptr = reinterpret_cast<volatile uint16_t*>(d->rxq.va + d->rxq.avail_off + 2);
    auto* avail_ring = reinterpret_cast<volatile uint16_t*>(d->rxq.va + d->rxq.avail_off + 4);
    avail_ring[d->rxq.avail_idx % d->rxq.qsz] = static_cast<uint16_t>(token);
    nic_mb();
    *avail_idx_ptr = ++d->rxq.avail_idx;
    nic_mb();
    d->notify_queue(0);
    ++d->base.rx_reposted;
}

bool alloc_pkt_pool(VirtioNetDev& d, abi::IoRing& ring, uintptr_t cur_va) {
    const uintptr_t dma_end = nic_dma_va_base() + kDmaWindowBytes;
    if (cur_va >= dma_end) return false;
    const uint32_t avail_bytes = static_cast<uint32_t>(dma_end - cur_va);

    uint16_t rx_slots = (d.rxq.qsz < kMaxRxSlots) ? d.rxq.qsz : kMaxRxSlots;
    uint16_t tx_slots = (d.txq.qsz < kMaxTxSlots) ? d.txq.qsz : kMaxTxSlots;
    auto calc_bytes = [](uint16_t rx, uint16_t tx) -> uint32_t {
        return ((static_cast<uint32_t>(rx) + static_cast<uint32_t>(tx)) * kBufStride + 4095u) & ~4095u;
    };

    uint32_t pkt_bytes = calc_bytes(rx_slots, tx_slots);
    while (pkt_bytes > avail_bytes) {
        if (rx_slots > 4u) {
            --rx_slots;
        } else if (tx_slots > 1u) {
            --tx_slots;
        } else {
            return false;
        }
        pkt_bytes = calc_bytes(rx_slots, tx_slots);
    }

    d.pkt_va = cur_va;
    if (!nic_alloc_dma(ring, d.pkt_va, pkt_bytes, &d.pkt_pa)) return false;
    d.rx_slots = rx_slots;
    d.tx_slots = tx_slots;
    d.tx_buf_base_off = static_cast<uint32_t>(rx_slots) * kBufStride;
    d.tx_free_mask = static_cast<uint16_t>((1u << tx_slots) - 1u);
    d.tx_in_flight = 0;
    return true;
}

void bind_ops(VirtioNetDev& d, abi::IoRing& ring, uint32_t irq) {
    d.base.name = "virtio-net";
    d.base.needs_rx_poll_sleep = false;
    d.base.tx_frame = vnet_tx_frame;
    d.base.tx_frame_direct = vnet_tx_frame_direct;
    d.base.rx_has_pending = vnet_rx_has_pending;
    d.base.rx_pop = vnet_rx_pop;
    d.base.rx_repost = vnet_rx_repost;
    d.base.ack_irq = vnet_ack_irq;
    if (irq != 0 &&
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, irq, 0, 0, 0, 107)) == 0) {
        d.base.irq_id = irq;
    }
}

bool init_mmio_dev(VirtioNetDev& d, abi::IoRing& ring, uintptr_t mmio_va) {
    d.is_pci = false;
    d.is_pci_mmio = false;
    d.mmio = mmio_va;
    d.hdr_len = 12;

    if (mmio_r32(d.mmio + kVirtioMagic) != 0x74726976u ||
        mmio_r32(d.mmio + kVirtioVersion) != 2u ||
        mmio_r32(d.mmio + kVirtioDeviceId) != 1u) {
        return false;
    }

    mmio_w32(d.mmio + kVirtioStatus, 0);
    nic_mb();
    mmio_w32(d.mmio + kVirtioStatus, 1u | 2u);
    mmio_w32(d.mmio + kVirtioDevFeatSel, 0);
    mmio_w32(d.mmio + kVirtioDrvFeatSel, 0);
    mmio_w32(d.mmio + kVirtioDrvFeat, (1u << 5)); // VIRTIO_NET_F_MAC
    mmio_w32(d.mmio + kVirtioDrvFeatSel, 1);
    mmio_w32(d.mmio + kVirtioDrvFeat, 1u);        // VIRTIO_F_VERSION_1
    mmio_w32(d.mmio + kVirtioStatus, 1u | 2u | 8u);
    if ((mmio_r32(d.mmio + kVirtioStatus) & 8u) == 0) return false;

    for (size_t i = 0; i < 6; ++i) d.base.mac[i] = mmio_r8(d.mmio + kVirtioConfig + i);

    uintptr_t cur_va = nic_dma_va_base();
    for (uint16_t q = 0; q < 2; ++q) {
        NetQueue& nq = (q == 0) ? d.rxq : d.txq;
        mmio_w32(d.mmio + kVirtioQueueSel, q);
        const uint32_t qmax = mmio_r32(d.mmio + kVirtioQueueNumMax);
        if (qmax < 4u) return false;
        nq.qsz = (qmax >= 16u) ? 16u : ((qmax >= 8u) ? 8u : 4u);
        nq.va = cur_va;
        nq.avail_off = 0x100u;
        nq.used_off = 0x200u;
        if (!nic_alloc_dma(ring, cur_va, 4096, &nq.pa)) return false;
        cur_va += 4096;

        mmio_w32(d.mmio + kVirtioQueueNum, nq.qsz);

        const uint64_t desc_pa  = nq.pa;
        const uint64_t avail_pa = nq.pa + nq.avail_off;
        const uint64_t used_pa  = nq.pa + nq.used_off;
        mmio_w32(d.mmio + kVirtioQueueDescLow,  static_cast<uint32_t>(desc_pa));
        mmio_w32(d.mmio + kVirtioQueueDescHigh, static_cast<uint32_t>(desc_pa >> 32));
        mmio_w32(d.mmio + kVirtioQueueDrvLow,   static_cast<uint32_t>(avail_pa));
        mmio_w32(d.mmio + kVirtioQueueDrvHigh,  static_cast<uint32_t>(avail_pa >> 32));
        mmio_w32(d.mmio + kVirtioQueueDevLow,   static_cast<uint32_t>(used_pa));
        mmio_w32(d.mmio + kVirtioQueueDevHigh,  static_cast<uint32_t>(used_pa >> 32));
        mmio_w32(d.mmio + kVirtioQueueReady, 1);
    }

    if (!alloc_pkt_pool(d, ring, cur_va)) return false;

    mmio_w32(d.mmio + kVirtioStatus, 1u | 2u | 8u | 4u); // DRIVER_OK
    d.post_rx_buffers();
    return true;
}

bool init_pci_io_dev(VirtioNetDev& d, abi::IoRing& ring, uint16_t port) {
#if defined(__i386__) || defined(__x86_64__)
    d.is_pci = true;
    d.is_pci_mmio = false;
    d.io_port = port;
    d.hdr_len = 10;

    io_w8(static_cast<uint16_t>(d.io_port + 0x12), 0);
    nic_mb();
    io_w8(static_cast<uint16_t>(d.io_port + 0x12), 1u | 2u);
    const uint32_t dev_feats = io_r32(static_cast<uint16_t>(d.io_port + 0x00));
    io_w32(static_cast<uint16_t>(d.io_port + 0x04), dev_feats & (1u << 5));

    for (size_t i = 0; i < 6; ++i) d.base.mac[i] = io_r8(static_cast<uint16_t>(d.io_port + 0x14 + i));

    uintptr_t cur_va = nic_dma_va_base();
    for (uint16_t q = 0; q < 2; ++q) {
        NetQueue& nq = (q == 0) ? d.rxq : d.txq;
        io_w16(static_cast<uint16_t>(d.io_port + 0x0E), q);
        nq.qsz = io_r16(static_cast<uint16_t>(d.io_port + 0x0C));
        if (nq.qsz < 4) return false;

        nq.avail_off = 16u * nq.qsz;
        nq.used_off = (nq.avail_off + 6u + 2u * nq.qsz + 4095u) & ~4095u;
        const uint32_t q_bytes = (nq.used_off + 6u + 8u * nq.qsz + 4095u) & ~4095u;

        nq.va = cur_va;
        if (!nic_alloc_dma(ring, cur_va, q_bytes, &nq.pa)) return false;
        cur_va += q_bytes;
        io_w32(static_cast<uint16_t>(d.io_port + 0x08), static_cast<uint32_t>(nq.pa >> 12));
    }

    if (!alloc_pkt_pool(d, ring, cur_va)) return false;

    io_w8(static_cast<uint16_t>(d.io_port + 0x12), 1u | 2u | 4u); // DRIVER_OK
    d.post_rx_buffers();
    return true;
#else
    (void)d; (void)ring; (void)port;
    return false;
#endif
}

bool init_pci_mmio_dev(VirtioNetDev& d, abi::IoRing& ring, uintptr_t mmio_va) {
    d.is_pci = false;
    d.is_pci_mmio = true;
    d.mmio = mmio_va;
    d.hdr_len = 10;

    pci_mmio_w8(d.mmio + 0x12, 0);
    nic_mb();
    pci_mmio_w8(d.mmio + 0x12, 1u | 2u);
    const uint32_t dev_feats = pci_mmio_r32(d.mmio + 0x00);
    pci_mmio_w32(d.mmio + 0x04, dev_feats & (1u << 5));

    for (size_t i = 0; i < 6; ++i) d.base.mac[i] = mmio_r8(d.mmio + 0x14 + i);

    uintptr_t cur_va = nic_dma_va_base();
    for (uint16_t q = 0; q < 2; ++q) {
        NetQueue& nq = (q == 0) ? d.rxq : d.txq;
        pci_mmio_w16(d.mmio + 0x0E, q);
        nq.qsz = pci_mmio_r16(d.mmio + 0x0C);
        if (nq.qsz < 4) return false;

        nq.avail_off = 16u * nq.qsz;
        nq.used_off = (nq.avail_off + 6u + 2u * nq.qsz + 4095u) & ~4095u;
        const uint32_t q_bytes = (nq.used_off + 6u + 8u * nq.qsz + 4095u) & ~4095u;

        nq.va = cur_va;
        if (!nic_alloc_dma(ring, cur_va, q_bytes, &nq.pa)) return false;
        cur_va += q_bytes;
        pci_mmio_w32(d.mmio + 0x08, static_cast<uint32_t>(nq.pa >> 12));
    }

    if (!alloc_pkt_pool(d, ring, cur_va)) return false;

    pci_mmio_w8(d.mmio + 0x12, 1u | 2u | 4u); // DRIVER_OK
    d.post_rx_buffers();
    return true;
}

} // namespace

NicDev* probe_virtio_net_mmio(abi::IoRing& ring, uintptr_t mmio_va, uint32_t irq) {
    if (mmio_va == 0) return nullptr;
    g_vnet = VirtioNetDev{};
    const bool ok = (mmio_r32(mmio_va + kVirtioMagic) == 0x74726976u)
                        ? init_mmio_dev(g_vnet, ring, mmio_va)
                        : init_pci_mmio_dev(g_vnet, ring, mmio_va);
    if (!ok) return nullptr;
    bind_ops(g_vnet, ring, irq);
    return &g_vnet.base;
}

NicDev* probe_virtio_net_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    g_vnet = VirtioNetDev{};
    bool ok = false;
    if (pinfo.bar0_is_io && pinfo.bar0_addr != 0) {
        ok = init_pci_io_dev(g_vnet, ring, static_cast<uint16_t>(pinfo.bar0_addr));
    } else if (!pinfo.bar0_is_io && pinfo.mmio_va != 0) {
        ok = init_pci_mmio_dev(g_vnet, ring, static_cast<uintptr_t>(pinfo.mmio_va));
    }
    if (!ok) return nullptr;
    bind_ops(g_vnet, ring, pinfo.irq);
    return &g_vnet.base;
}

} // namespace net
