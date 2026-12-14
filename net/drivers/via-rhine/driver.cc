// VIA Rhine (VT86C100A/VT6102/VT6105) PCI Fast Ethernet driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

// VIA Rhine (VT86C100A Rhine-I / VT6102 Rhine-II / VT6105 & VT6105M Rhine-III)
// Fast Ethernet PCI NIC driver.
// Uses architecture-independent BAR1 MMIO (256-byte register window) and 16-byte
// circular Bus-Master DMA descriptor rings (4-byte aligned TX bounce buffer for
// full VT86C100A / VT6102 / VT6105 compatibility).

namespace net {
namespace {

// VIA Rhine BAR1 MMIO Register Offsets
constexpr uintptr_t kRegPar0        = 0x00; // Station MAC Address (6 bytes)
constexpr uintptr_t kRegRcr         = 0x06; // Receive Configuration Register
constexpr uintptr_t kRegTcr         = 0x07; // Transmit Configuration Register
constexpr uintptr_t kRegCr0         = 0x08; // Command Register 0
constexpr uintptr_t kRegCr1         = 0x09; // Command Register 1
constexpr uintptr_t kRegIsr         = 0x0C; // Interrupt Status Register (16-bit W1C)
constexpr uintptr_t kRegImr         = 0x0E; // Interrupt Mask Register (16-bit)
constexpr uintptr_t kRegMar0        = 0x10; // Multicast Hash Filter (8 bytes)
constexpr uintptr_t kRegRxDescAddr  = 0x18; // Current RX Descriptor Physical Address (32-bit)
constexpr uintptr_t kRegTxDescAddr  = 0x1C; // Current TX Descriptor Physical Address (32-bit)
constexpr uintptr_t kRegBcr0        = 0x6E; // Bus Control Register 0
constexpr uintptr_t kRegBcr1        = 0x6F; // Bus Control Register 1
constexpr uintptr_t kRegEecsr       = 0x74; // EEPROM Control & Status
constexpr uintptr_t kRegMiscCr1     = 0x80; // Misc Control 1 (VT6102+)
constexpr uintptr_t kRegStickHw     = 0x83; // Sticky Hardware Power Control (VT6102+)

// CR0 bits
constexpr uint8_t kCr0Start         = 1u << 1;
constexpr uint8_t kCr0Stop          = 1u << 2;
constexpr uint8_t kCr0RxOn          = 1u << 3;
constexpr uint8_t kCr0TxOn          = 1u << 4;
constexpr uint8_t kCr0Tdmd          = 1u << 5; // TX Demand (VT86C100A)
constexpr uint8_t kCr0Rdmd          = 1u << 6; // RX Demand

// CR1 bits
constexpr uint8_t kCr1Fdx           = 1u << 2; // Full Duplex
constexpr uint8_t kCr1Tdmd1         = 1u << 5; // TX Demand (VT6102/VT6105)
constexpr uint8_t kCr1Sfrst         = 1u << 7; // Software Reset

// ISR / IMR bits
constexpr uint16_t kIntrPrx         = 1u << 0; // Packet Received
constexpr uint16_t kIntrPtx         = 1u << 1; // Packet Transmitted
constexpr uint16_t kIntrRxe         = 1u << 2; // RX Error
constexpr uint16_t kIntrTxe         = 1u << 3; // TX Error
constexpr uint16_t kIntrAll         = 0xFFFFu;

// Descriptor status / control bits
constexpr uint32_t kDescOwn         = 1u << 31;
constexpr uint32_t kRxStatusOk      = 1u << 15;
constexpr uint32_t kDescChain       = 1u << 15;
constexpr uint32_t kTxCtrlStp       = 1u << 21; // Start of Packet
constexpr uint32_t kTxCtrlEdp       = 1u << 22; // End of Packet
constexpr uint32_t kTxCtrlIc        = 1u << 23; // Interrupt on Complete

constexpr uint32_t kRxRingSize      = 8u;
constexpr uint32_t kTxRingSize      = 4u;
constexpr uint32_t kRxBufStride     = 1536u;
constexpr uint32_t kTxBufStride     = 1536u;

struct alignas(16) RhineDesc {
    uint32_t status;
    uint32_t ctrl;
    uint32_t addr;
    uint32_t next_desc;
};
static_assert(sizeof(RhineDesc) == 16, "VIA Rhine DMA descriptor must be 16 bytes");

struct NicRhine {
    NicDev base{};
    uintptr_t mmio = 0;
    uint16_t device_id = 0;
    volatile RhineDesc* rx_ring = nullptr;
    volatile RhineDesc* tx_ring = nullptr;
    uint8_t* rx_bufs = nullptr;
    uint8_t* tx_bufs = nullptr;
    uint64_t dma_pa = 0;
    uint64_t tx_dma_pa = 0;
    uint32_t rx_idx = 0;
    uint32_t tx_idx = 0;

    inline uint8_t  r8(uintptr_t off) const  { return *reinterpret_cast<volatile uint8_t*>(mmio + off); }
    inline uint16_t r16(uintptr_t off) const { return abi::le16_to_cpu(*reinterpret_cast<volatile uint16_t*>(mmio + off)); }
    inline void w8(uintptr_t off, uint8_t v) const   { *reinterpret_cast<volatile uint8_t*>(mmio + off) = v; nic_mb(); }
    inline void w16(uintptr_t off, uint16_t v) const { *reinterpret_cast<volatile uint16_t*>(mmio + off) = abi::cpu_to_le16(v); nic_mb(); }
    inline void w32(uintptr_t off, uint32_t v) const { *reinterpret_cast<volatile uint32_t*>(mmio + off) = abi::cpu_to_le32(v); nic_mb(); }
};

NicRhine g_rhine{};

void rhine_kick_tx(NicRhine* d) {
    if (d->device_id == abi::kPciDevViaRhine1) {
        d->w8(kRegCr0, kCr0Start | kCr0RxOn | kCr0TxOn | kCr0Tdmd);
    } else {
        d->w8(kRegCr1, kCr1Fdx | kCr1Tdmd1);
    }
}

void rhine_tx_frame(NicDev* self, abi::IoRing& /*ring*/, const uint8_t* frame, size_t len) {
    auto* d = reinterpret_cast<NicRhine*>(self);
    if (!frame || len == 0 || len > 1514u) return;
    const size_t send_len = (len < 60u) ? 60u : len;

    const uint32_t idx = d->tx_idx;
    volatile RhineDesc& td = d->tx_ring[idx];
    for (uint32_t spin = 0; spin < 200000u && (abi::le32_to_cpu(td.status) & kDescOwn) != 0; ++spin) {
        nic_mb();
    }
    if ((abi::le32_to_cpu(td.status) & kDescOwn) != 0) return;

    uint8_t* tx_slot = d->tx_bufs + static_cast<size_t>(idx) * kTxBufStride;
    nic_fast_copy(tx_slot, frame, len);
    for (size_t i = len; i < send_len; ++i) tx_slot[i] = 0;

    td.addr   = abi::cpu_to_le32(static_cast<uint32_t>(d->tx_dma_pa + static_cast<uint64_t>(idx) * kTxBufStride));
    td.ctrl   = abi::cpu_to_le32(static_cast<uint32_t>(send_len) | kDescChain | kTxCtrlStp | kTxCtrlEdp | kTxCtrlIc);
    nic_mb();
    td.status = abi::cpu_to_le32(kDescOwn);
    nic_mb();

    d->tx_idx = (idx + 1u) % kTxRingSize;
    rhine_kick_tx(d);
}

bool rhine_tx_direct(NicDev* /*self*/, abi::IoRing& /*ring*/, uint32_t /*shm_id*/,
                     uint32_t /*shm_off*/, size_t /*len*/) {
    return false;
}

bool rhine_rx_has_pending(const NicDev* self) {
    const auto* d = reinterpret_cast<const NicRhine*>(self);
    nic_mb();
    return (abi::le32_to_cpu(d->rx_ring[d->rx_idx].status) & kDescOwn) == 0;
}

bool rhine_rx_pop(NicDev* self, const volatile uint8_t** out_frame, uint32_t* out_len, uint32_t* out_tok) {
    auto* d = reinterpret_cast<NicRhine*>(self);
    nic_mb();
    for (uint32_t tries = 0; tries < kRxRingSize; ++tries) {
        const uint32_t idx = d->rx_idx;
        const uint32_t st = abi::le32_to_cpu(d->rx_ring[idx].status);
        if ((st & kDescOwn) != 0) return false;

        d->rx_idx = (idx + 1u) % kRxRingSize;
        const uint32_t raw_len = (st >> 16) & 0x7FFu;
        if ((st & kRxStatusOk) != 0 && raw_len >= 18u && raw_len <= 1518u) {
            *out_frame = d->rx_bufs + idx * kRxBufStride;
            *out_len   = raw_len - 4u; // Strip 4-byte Ethernet FCS
            *out_tok   = idx;
            return true;
        }
        // Re-arm errored descriptor immediately
        d->rx_ring[idx].ctrl   = abi::cpu_to_le32(kRxBufStride | kDescChain);
        nic_mb();
        d->rx_ring[idx].status = abi::cpu_to_le32(kDescOwn);
        nic_mb();
    }
    return false;
}

void rhine_rx_repost(NicDev* self, uint32_t tok) {
    auto* d = reinterpret_cast<NicRhine*>(self);
    if (tok >= kRxRingSize) return;
    d->rx_ring[tok].ctrl   = abi::cpu_to_le32(kRxBufStride | kDescChain);
    nic_mb();
    d->rx_ring[tok].status = abi::cpu_to_le32(kDescOwn);
    nic_mb();
    d->w8(kRegCr0, kCr0Start | kCr0RxOn | kCr0TxOn | kCr0Rdmd);
}

void rhine_ack_irq(NicDev* self) {
    auto* d = reinterpret_cast<NicRhine*>(self);
    const uint16_t isr = d->r16(kRegIsr);
    if (isr != 0) d->w16(kRegIsr, isr);
}

} // namespace

NicDev* probe_via_rhine_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0) return nullptr;

    NicRhine& d = g_rhine;
    d = NicRhine{};
    d.mmio = static_cast<uintptr_t>(pinfo.mmio_va);
    d.device_id = pinfo.device;

    // 1. Wake from D3 power state on VT6102 / VT6105 (clear STICKHW DS0/DS1).
    if (pinfo.device != abi::kPciDevViaRhine1) {
        d.w8(kRegStickHw, static_cast<uint8_t>(d.r8(kRegStickHw) & ~0x03u));
    }

    // 2. Stop NIC and issue software reset (CR1.SFRST).
    d.w8(kRegCr0, kCr0Stop);
    d.w8(kRegCr1, kCr1Sfrst);
    for (int t = 0; t < 200000 && (d.r8(kRegCr1) & kCr1Sfrst) != 0; ++t) nic_mb();
    if ((d.r8(kRegCr1) & kCr1Sfrst) != 0 && pinfo.device != abi::kPciDevViaRhine1) {
        // Force reset via MISC_CR1 bit 6 on VT6102/VT6105 if SFRST didn't clear.
        d.w8(kRegMiscCr1, static_cast<uint8_t>(d.r8(kRegMiscCr1) | 0x40u));
        for (int t = 0; t < 100000; ++t) nic_mb();
    }

    // 3. Reload EEPROM so PAR0..PAR5 contains the factory MAC address.
    d.w8(kRegEecsr, 0x20u);
    for (int t = 0; t < 200000 && (d.r8(kRegEecsr) & 0x20u) != 0; ++t) nic_mb();

    bool mac_nonzero = false;
    for (size_t i = 0; i < 6; ++i) {
        d.base.mac[i] = d.r8(kRegPar0 + i);
        if (d.base.mac[i] != 0 && d.base.mac[i] != 0xFFu) mac_nonzero = true;
    }
    if (!mac_nonzero) {
        // Fallback locally administered MAC if EEPROM is blank
        static constexpr uint8_t kFallbackMac[6] = {0x52, 0x54, 0x00, 0x11, 0x06, 0x65};
        for (size_t i = 0; i < 6; ++i) {
            d.base.mac[i] = kFallbackMac[i];
            d.w8(kRegPar0 + i, kFallbackMac[i]);
        }
    }

    // 4. Allocate 16 KiB contiguous <4 GiB DMA memory for RX buffers + descriptor rings,
    //    and 8 KiB <4 GiB DMA memory for 4 per-descriptor 1536B TX bounce buffers:
    //    dma_va + 0x0000..0x2FFF: 8 x 1536B RX buffers
    //    dma_va + 0x3800..0x387F: 8 x 16B RX descriptors
    //    dma_va + 0x3900..0x393F: 4 x 16B TX descriptors
    //    dma_va + 0x4000..0x57FF: 4 x 1536B per-descriptor 4-byte-aligned TX buffers
    const uintptr_t dma_va = nic_dma_va_base();
    const uintptr_t tx_dma_va = dma_va + 0x4000u;
    uint64_t dma_pa = 0;
    uint64_t tx_dma_pa = 0;
    abi::Sqe dma_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, dma_va, 16384u, 0, 101);
    dma_sqe.aux[0] = reinterpret_cast<uintptr_t>(&dma_pa);
    if (usr::ring_call(ring, dma_sqe) != 0 || dma_pa == 0 || dma_pa + 16384u > 0x100000000ULL) {
        return nullptr;
    }
    abi::Sqe tx_sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, tx_dma_va, 8192u, 0, 103);
    tx_sqe.aux[0] = reinterpret_cast<uintptr_t>(&tx_dma_pa);
    if (usr::ring_call(ring, tx_sqe) != 0 || tx_dma_pa == 0 || tx_dma_pa + 8192u > 0x100000000ULL) {
        return nullptr;
    }
    d.dma_pa = dma_pa;
    d.tx_dma_pa = tx_dma_pa;

    auto* raw = reinterpret_cast<uint8_t*>(dma_va);
    for (size_t i = 0; i < 16384u; ++i) raw[i] = 0;
    auto* tx_raw = reinterpret_cast<uint8_t*>(tx_dma_va);
    for (size_t i = 0; i < 8192u; ++i) tx_raw[i] = 0;

    d.rx_bufs = raw;
    d.tx_bufs = tx_raw;
    d.rx_ring = reinterpret_cast<volatile RhineDesc*>(dma_va + 0x3800u);
    d.tx_ring = reinterpret_cast<volatile RhineDesc*>(dma_va + 0x3900u);

    const uint32_t rx_ring_pa = static_cast<uint32_t>(dma_pa + 0x3800u);
    const uint32_t tx_ring_pa = static_cast<uint32_t>(dma_pa + 0x3900u);

    for (uint32_t i = 0; i < kRxRingSize; ++i) {
        const uint32_t next_i = (i + 1u) % kRxRingSize;
        d.rx_ring[i].addr      = abi::cpu_to_le32(static_cast<uint32_t>(dma_pa + i * kRxBufStride));
        d.rx_ring[i].next_desc = abi::cpu_to_le32(rx_ring_pa + next_i * sizeof(RhineDesc));
        d.rx_ring[i].ctrl      = abi::cpu_to_le32(kRxBufStride | kDescChain);
        d.rx_ring[i].status    = abi::cpu_to_le32(kDescOwn);
    }
    for (uint32_t i = 0; i < kTxRingSize; ++i) {
        const uint32_t next_i = (i + 1u) % kTxRingSize;
        d.tx_ring[i].addr      = abi::cpu_to_le32(static_cast<uint32_t>(tx_dma_pa + i * kTxBufStride));
        d.tx_ring[i].next_desc = abi::cpu_to_le32(tx_ring_pa + next_i * sizeof(RhineDesc));
        d.tx_ring[i].ctrl      = abi::cpu_to_le32(kDescChain);
        d.tx_ring[i].status    = 0;
    }
    nic_mb();

    // 5. Program multicast filter (accept all multicast for IPv6 NDP/SLAAC), DMA thresholds,
    //    descriptor ring base addresses, RCR/TCR, and start RX/TX engines.
    for (size_t i = 0; i < 8; ++i) d.w8(kRegMar0 + i, 0xFFu);
    d.w8(kRegBcr0, 0x05u); // 64B DMA burst length
    d.w8(kRegBcr1, 0x00u);
    d.w8(kRegRcr, 0x6Cu);  // Store-and-forward + Broadcast + Multicast
    d.w8(kRegTcr, 0x60u);  // Store-and-forward TX
    d.w32(kRegRxDescAddr, rx_ring_pa);
    d.w32(kRegTxDescAddr, tx_ring_pa);
    d.w16(kRegIsr, kIntrAll);
    d.w16(kRegImr, kIntrPrx | kIntrPtx | kIntrRxe | kIntrTxe);

    d.w8(kRegCr1, kCr1Fdx);
    d.w8(kRegCr0, kCr0Start | kCr0RxOn | kCr0TxOn | kCr0Rdmd);

    d.base.name = (pinfo.device == abi::kPciDevViaRhine1) ? "via-rhine1"
                : (pinfo.device == abi::kPciDevViaRhine2) ? "via-rhine2"
                : "via-rhine3";
    d.base.rx_ring_size   = kRxRingSize;
    d.base.tx_frame       = rhine_tx_frame;
    d.base.tx_frame_direct = rhine_tx_direct;
    d.base.rx_has_pending = rhine_rx_has_pending;
    d.base.rx_pop         = rhine_rx_pop;
    d.base.rx_repost      = rhine_rx_repost;
    d.base.ack_irq        = rhine_ack_irq;
    if (pinfo.irq > 0 && pinfo.irq < 32u) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 102)) == 0) {
            d.base.irq_id = pinfo.irq;
        }
    }
    return &d.base;
}

} // namespace net
