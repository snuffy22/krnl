// Realtek RTL8111/RTL8168 PCIe Gigabit Ethernet driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

// Realtek RTL8111 / RTL8168 / RTL8169 / RTL8101E PCIe Gigabit/Fast Ethernet driver.
// Uses 16-byte C+ descriptor rings (8 RX + 8 TX, 256-byte aligned) over BAR2/BAR0 MMIO.

namespace net {
namespace {

// Register offsets (MMIO)
constexpr uintptr_t kRegMac0      = 0x00; // MAC bytes 0..3
constexpr uintptr_t kRegMac4      = 0x04; // MAC bytes 4..5
constexpr uintptr_t kRegMar0      = 0x08; // Multicast filter 0..3
constexpr uintptr_t kRegMar4      = 0x0C; // Multicast filter 4..7
constexpr uintptr_t kRegTnpdsLo   = 0x20; // TX Normal Priority Descriptor Start Lo
constexpr uintptr_t kRegTnpdsHi   = 0x24; // TX Normal Priority Descriptor Start Hi
constexpr uintptr_t kRegThpdsLo   = 0x28; // TX High Priority Descriptor Start Lo
constexpr uintptr_t kRegThpdsHi   = 0x2C; // TX High Priority Descriptor Start Hi
constexpr uintptr_t kRegCmd       = 0x37; // Command register (8-bit)
constexpr uintptr_t kRegTpPoll    = 0x38; // Transmit Priority Polling (8-bit)
constexpr uintptr_t kRegImr       = 0x3C; // Interrupt Mask Register (16-bit)
constexpr uintptr_t kRegIsr       = 0x3E; // Interrupt Status Register (16-bit, W1C)
constexpr uintptr_t kRegTcr       = 0x40; // Transmit Configuration Register (32-bit)
constexpr uintptr_t kRegRcr       = 0x44; // Receive Configuration Register (32-bit)
constexpr uintptr_t kRegCr9346    = 0x50; // 93C46 / Config register unlock (8-bit)
constexpr uintptr_t kRegPhyStatus = 0x6C; // PHY Status (bit 1 = LinkStatus)
constexpr uintptr_t kRegRms       = 0xDA; // Rx Packet Maximum Size (16-bit)
constexpr uintptr_t kRegCPlusCmd  = 0xE0; // C+ Command Register (16-bit)
constexpr uintptr_t kRegRdsarLo   = 0xE4; // RX Descriptor Start Address Lo
constexpr uintptr_t kRegRdsarHi   = 0xE8; // RX Descriptor Start Address Hi
constexpr uintptr_t kRegMtps      = 0xEC; // Max Transmit Packet Size (8-bit, *128B)

// Command register bits
constexpr uint8_t kCmdTe          = 1u << 2; // Transmitter Enable
constexpr uint8_t kCmdRe          = 1u << 3; // Receiver Enable
constexpr uint8_t kCmdRst         = 1u << 4; // Software Reset

// TPPoll bits
constexpr uint8_t kTpPollNpq      = 1u << 6; // Normal Priority Queue doorbell

// CR9346 modes
constexpr uint8_t kCr9346Normal   = 0x00u;
constexpr uint8_t kCr9346Unlock   = 0xC0u;

// ISR / IMR bits
constexpr uint16_t kIrqRok        = 1u << 0; // Receive OK
constexpr uint16_t kIrqTok        = 1u << 2; // Transmit OK
constexpr uint16_t kIrqRdu        = 1u << 4; // Rx Descriptor Unavailable
constexpr uint16_t kIrqFovw       = 1u << 6; // Rx FIFO Overflow

// 16-byte C+ TX/RX descriptor flags (opts1)
constexpr uint32_t kDescOwn       = 1u << 31; // Owned by NIC
constexpr uint32_t kDescEor       = 1u << 30; // End of Ring
constexpr uint32_t kDescFs        = 1u << 29; // First Segment (TX)
constexpr uint32_t kDescLs        = 1u << 28; // Last Segment (TX)
constexpr uint32_t kDescRxRes     = 1u << 21; // Receive Error Summary (RX)
constexpr uint32_t kDescRxCrc     = 1u << 19; // CRC Error (RX)
constexpr uint32_t kDescLenMask   = 0x3FFFu;

[[maybe_unused]] constexpr uint32_t kMaxRxRingSize = 128u;
constexpr uint32_t kTxRingSize    = 16u;
constexpr uint32_t kRxBufStride   = 2048u;
constexpr uint32_t kTxBufStride   = 1536u;

struct alignas(16) RtlDesc {
    uint32_t opts1;
    uint32_t opts2;
    uint64_t addr;
};
static_assert(sizeof(RtlDesc) == 16, "RTL8111 descriptor must be 16 bytes");

struct Rtl8111Dev {
    NicDev    base;
    uintptr_t mmio = 0;
    uintptr_t rxq_va = 0;
    uint64_t  rxq_pa = 0;
    uintptr_t txq_va = 0;
    uint64_t  txq_pa = 0;
    uintptr_t pkt_va = 0;
    uint64_t  pkt_pa = 0;
    uintptr_t tx_pkt_va = 0;
    uint64_t  tx_pkt_pa = 0;
    uint32_t  rx_ring_size = 16u;
    uint32_t  tx_cur = 0;
    uint32_t  rx_cur = 0;
};

Rtl8111Dev g_rtl8111{};

inline uint8_t r8(uintptr_t mmio, uintptr_t off) {
    return *reinterpret_cast<volatile uint8_t*>(mmio + off);
}
inline uint16_t r16(uintptr_t mmio, uintptr_t off) {
    return abi::le16_to_cpu(*reinterpret_cast<volatile uint16_t*>(mmio + off));
}
inline uint32_t r32(uintptr_t mmio, uintptr_t off) {
    return abi::le32_to_cpu(*reinterpret_cast<volatile uint32_t*>(mmio + off));
}
inline void w8(uintptr_t mmio, uintptr_t off, uint8_t v) {
    *reinterpret_cast<volatile uint8_t*>(mmio + off) = v;
    nic_mb();
}
inline void w16(uintptr_t mmio, uintptr_t off, uint16_t v) {
    *reinterpret_cast<volatile uint16_t*>(mmio + off) = abi::cpu_to_le16(v);
    nic_mb();
}
inline void w32(uintptr_t mmio, uintptr_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t*>(mmio + off) = abi::cpu_to_le32(v);
    nic_mb();
}

bool rtl_wait_tx_slot(volatile RtlDesc* txd, uint32_t idx) {
    if ((abi::le32_to_cpu(txd[idx].opts1) & kDescOwn) == 0u) return true;
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if ((abi::le32_to_cpu(txd[idx].opts1) & kDescOwn) == 0u) {
            nic_mb();
            return true;
        }
    }
    nic_mb();
    return (abi::le32_to_cpu(txd[idx].opts1) & kDescOwn) == 0u;
}

bool rtl_submit_tx(Rtl8111Dev* d, uint64_t buf_pa, size_t frame_len, bool wait_done) {
    auto* txd = reinterpret_cast<volatile RtlDesc*>(d->txq_va);
    const uint32_t idx = d->tx_cur;
    const uint32_t eor = (idx + 1u == kTxRingSize) ? kDescEor : 0u;
    if (!rtl_wait_tx_slot(txd, idx)) return false;
    txd[idx].addr  = abi::cpu_to_le64(buf_pa);
    txd[idx].opts2 = 0u;
    nic_mb();
    txd[idx].opts1 = abi::cpu_to_le32(kDescOwn | kDescFs | kDescLs | eor |
                                      (static_cast<uint32_t>(frame_len) & kDescLenMask));
    d->tx_cur = (idx + 1u) & (kTxRingSize - 1u);
    nic_mb();
    w8(d->mmio, kRegTpPoll, kTpPollNpq);
    if (wait_done) {
        for (uint32_t spin = 0; spin < 200000u; ++spin) {
            if ((abi::le32_to_cpu(txd[idx].opts1) & kDescOwn) == 0u) break;
        }
        nic_mb();
    }
    return true;
}

void rtl8111_tx_frame(NicDev* self, abi::IoRing& /*ring*/, const uint8_t* frame, size_t frame_len) {
    auto* d = reinterpret_cast<Rtl8111Dev*>(self);
    if (frame_len == 0 || frame_len > 1514u) return;
    auto* txd = reinterpret_cast<volatile RtlDesc*>(d->txq_va);
    const uint32_t idx = d->tx_cur;
    if (!rtl_wait_tx_slot(txd, idx)) return;
    const uintptr_t off = static_cast<uintptr_t>(idx) * kTxBufStride;
    auto* buf = reinterpret_cast<uint8_t*>(d->tx_pkt_va + off);
    nic_fast_copy(buf, frame, frame_len);
    // Pad runt frames to minimum 60-byte Ethernet payload (NIC appends 4-byte FCS).
    size_t tx_len = frame_len;
    while (tx_len < 60u) buf[tx_len++] = 0u;
    (void)rtl_submit_tx(d, d->tx_pkt_pa + static_cast<uint64_t>(off), tx_len, false);
}

bool rtl8111_tx_frame_direct(NicDev* self, abi::IoRing& ring, uint32_t shm_id, uint32_t shm_off, size_t frame_len) {
    auto* d = reinterpret_cast<Rtl8111Dev*>(self);
    if (shm_id == 0 || frame_len < 60u || frame_len > 1514u) return false;
    uint64_t payload_pa = 0;
    abi::Sqe pin = usr::make_sqe(abi::OpCode::kDmaAlloc, shm_id, 0, static_cast<uint32_t>(frame_len), 1, 113);
    pin.offset = shm_off;
    pin.aux[0] = reinterpret_cast<uintptr_t>(&payload_pa);
    if (usr::ring_call(ring, pin) != 0 || payload_pa == 0) return false;
    return rtl_submit_tx(d, payload_pa, frame_len, true);
}

bool rtl8111_rx_has_pending(const NicDev* self) {
    const auto* d = reinterpret_cast<const Rtl8111Dev*>(self);
    const auto* rxd = reinterpret_cast<const volatile RtlDesc*>(d->rxq_va);
    return (abi::le32_to_cpu(rxd[d->rx_cur].opts1) & kDescOwn) == 0u;
}

void rtl8111_rx_repost(NicDev* self, uint32_t token);

bool rtl8111_rx_pop(NicDev* self, const volatile uint8_t** frame_out, uint32_t* len_out, uint32_t* token_out) {
    auto* d = reinterpret_cast<Rtl8111Dev*>(self);
    auto* rxd = reinterpret_cast<volatile RtlDesc*>(d->rxq_va);
    for (uint32_t tries = 0; tries < d->rx_ring_size; ++tries) {
        const uint32_t idx = d->rx_cur;
        const uint32_t o1 = abi::le32_to_cpu(rxd[idx].opts1);
        if ((o1 & kDescOwn) != 0u) return false;
        d->rx_cur = (idx + 1u) & (d->rx_ring_size - 1u);
        uint32_t plen = o1 & kDescLenMask;
        if ((o1 & (kDescRxRes | kDescRxCrc)) != 0u || plen < 18u || plen > kRxBufStride) {
            rtl8111_rx_repost(self, idx);
            continue;
        }
        plen -= 4u; // Strip 4-byte Ethernet FCS
        if (plen > kRxBufStride - 4u) plen = kRxBufStride - 4u;
        *frame_out = reinterpret_cast<const volatile uint8_t*>(d->pkt_va + static_cast<uintptr_t>(idx) * kRxBufStride);
        *len_out   = plen;
        *token_out = idx;
        return true;
    }
    return false;
}

void rtl8111_rx_repost(NicDev* self, uint32_t token) {
    auto* d = reinterpret_cast<Rtl8111Dev*>(self);
    if (token >= d->rx_ring_size) return;
    auto* rxd = reinterpret_cast<volatile RtlDesc*>(d->rxq_va);
    const uint32_t eor = (token + 1u == d->rx_ring_size) ? kDescEor : 0u;
    rxd[token].addr  = abi::cpu_to_le64(d->pkt_pa + static_cast<uint64_t>(token) * kRxBufStride);
    rxd[token].opts2 = 0u;
    nic_mb();
    rxd[token].opts1 = abi::cpu_to_le32(kDescOwn | eor | kRxBufStride);
    nic_mb();
    ++d->base.rx_reposted;
}

void rtl8111_ack_irq(NicDev* self) {
    auto* d = reinterpret_cast<Rtl8111Dev*>(self);
    const uint16_t isr = r16(d->mmio, kRegIsr);
    if ((isr & (kIrqRdu | kIrqFovw)) != 0u) ++d->base.rx_overflows;
    if (isr != 0u) w16(d->mmio, kRegIsr, isr); // Write-1-to-clear
}

} // namespace

NicDev* probe_rtl8111_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    const uintptr_t mmio = static_cast<uintptr_t>(pinfo.mmio_va ? pinfo.mmio_va : pinfo.mmio2_va);
    if (mmio == 0) return nullptr;

    Rtl8111Dev& d = g_rtl8111;
    d = Rtl8111Dev{};
    d.mmio = mmio;

    // 1. Mask and clear interrupts, then issue Software Reset (CMD.RST).
    w16(d.mmio, kRegImr, 0x0000u);
    w16(d.mmio, kRegIsr, 0xFFFFu);
    w8(d.mmio, kRegCmd, kCmdRst);
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if ((r8(d.mmio, kRegCmd) & kCmdRst) == 0u) break;
        nic_mb();
    }

    // 2. Read factory 6-byte MAC address from MAC0..MAC5.
    const uint32_t mlo = r32(d.mmio, kRegMac0);
    const uint16_t mhi = r16(d.mmio, kRegMac4);
    d.base.mac[0] = static_cast<uint8_t>(mlo & 0xFFu);
    d.base.mac[1] = static_cast<uint8_t>((mlo >> 8) & 0xFFu);
    d.base.mac[2] = static_cast<uint8_t>((mlo >> 16) & 0xFFu);
    d.base.mac[3] = static_cast<uint8_t>((mlo >> 24) & 0xFFu);
    d.base.mac[4] = static_cast<uint8_t>(mhi & 0xFFu);
    d.base.mac[5] = static_cast<uint8_t>((mhi >> 8) & 0xFFu);

    // 3. Allocate 256-byte-aligned RX/TX rings and dynamically sized RX/TX packet pools.
    //    On 64-bit, place the 128 KiB (64 x 2 KiB) RX pool in a dedicated high VA window
    //    well clear of net-srv SHM and PCI MMIO; fall back to 16 x 2 KiB in the 64 KiB DMA window.
    const uintptr_t dma_base = nic_dma_va_base();
    d.rxq_va    = dma_base;
    d.txq_va    = dma_base + 0x1000u;
    d.tx_pkt_va = dma_base + 0x2000u; // 16 x 1536 = 24 KiB (0x2000..0x7FFF)
    if (!nic_alloc_dma(ring, d.rxq_va, 4096, &d.rxq_pa) ||
        !nic_alloc_dma(ring, d.txq_va, 4096, &d.txq_pa) ||
        !nic_alloc_dma(ring, d.tx_pkt_va, kTxRingSize * kTxBufStride, &d.tx_pkt_pa)) {
        return nullptr;
    }
    d.rx_ring_size = 0u;
    // Dynamically probe descending power-of-two RX ring sizes based on available DMA memory.
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    const uintptr_t hi_rx_va = 0x0000001001400000ULL;
    constexpr uint32_t kRingCandidates[] = {128u, 64u, 32u};
#else
    const uintptr_t hi_rx_va = 0x10A00000U;
    constexpr uint32_t kRingCandidates[] = {32u};
#endif
    for (uint32_t cand : kRingCandidates) {
        if (cand <= kMaxRxRingSize &&
            nic_alloc_dma(ring, hi_rx_va, cand * kRxBufStride, &d.pkt_pa)) {
            d.pkt_va = hi_rx_va;
            d.rx_ring_size = cand;
            break;
        }
    }
    if (d.rx_ring_size == 0u) {
        d.pkt_va = dma_base + 0x8000u; // 16 x 2048 = 32 KiB fallback in base DMA window
        if (!nic_alloc_dma(ring, d.pkt_va, 16u * kRxBufStride, &d.pkt_pa)) {
            return nullptr;
        }
        d.rx_ring_size = 16u;
    }

    // 4. Initialize TX and RX C+ descriptor rings.
    auto* txd = reinterpret_cast<volatile RtlDesc*>(d.txq_va);
    auto* rxd = reinterpret_cast<volatile RtlDesc*>(d.rxq_va);
    for (uint32_t i = 0; i < kTxRingSize; ++i) {
        const uint32_t eor = (i + 1u == kTxRingSize) ? kDescEor : 0u;
        txd[i].opts1 = abi::cpu_to_le32(eor);
        txd[i].opts2 = 0u;
        txd[i].addr  = 0u;
    }
    for (uint32_t i = 0; i < d.rx_ring_size; ++i) {
        const uint32_t eor = (i + 1u == d.rx_ring_size) ? kDescEor : 0u;
        rxd[i].addr  = abi::cpu_to_le64(d.pkt_pa + static_cast<uint64_t>(i) * kRxBufStride);
        rxd[i].opts2 = 0u;
        rxd[i].opts1 = abi::cpu_to_le32(kDescOwn | eor | kRxBufStride);
    }
    nic_mb();

    // 5. Unlock config registers and program rings, MTU, TCR, RCR, and multicast filter.
    w8(d.mmio, kRegCr9346, kCr9346Unlock);
    w16(d.mmio, kRegCPlusCmd, 0x0000u);
    w16(d.mmio, kRegRms, static_cast<uint16_t>(kRxBufStride));
    w8(d.mmio, kRegMtps, 0x3Bu); // Max TX packet size (~1888B)

    w32(d.mmio, kRegTnpdsLo, static_cast<uint32_t>(d.txq_pa & 0xFFFFFFFFULL));
    w32(d.mmio, kRegTnpdsHi, static_cast<uint32_t>(d.txq_pa >> 32));
    w32(d.mmio, kRegThpdsLo, 0u);
    w32(d.mmio, kRegThpdsHi, 0u);
    w32(d.mmio, kRegRdsarLo, static_cast<uint32_t>(d.rxq_pa & 0xFFFFFFFFULL));
    w32(d.mmio, kRegRdsarHi, static_cast<uint32_t>(d.rxq_pa >> 32));

    w32(d.mmio, kRegMar0, 0xFFFFFFFFu);
    w32(d.mmio, kRegMar4, 0xFFFFFFFFu);

    // Enable Transmitter & Receiver BEFORE TCR/RCR (required on RTL8168/8111 silicon).
    w8(d.mmio, kRegCmd, static_cast<uint8_t>(kCmdRe | kCmdTe));

    // TCR: standard IEEE 802.3 IFG (3 << 24) | unlimited TX DMA burst (7 << 8).
    w32(d.mmio, kRegTcr, (3u << 24) | (7u << 8));
    // RCR: APM | AM | AB (0x0E) | unlimited RX DMA burst (7 << 8) | no RX FIFO threshold (7 << 13).
    w32(d.mmio, kRegRcr, 0x0Eu | (7u << 8) | (7u << 13));

    // Re-lock config registers.
    w8(d.mmio, kRegCr9346, kCr9346Normal);

    // Wait briefly (up to 500ms) for PHY link-up if not already linked.
    for (uint32_t i = 0; i < 50u; ++i) {
        if ((r8(d.mmio, kRegPhyStatus) & 0x02u) != 0u) break;
        int32_t sr = abi::kErrAgain;
        while (sr == abi::kErrAgain) {
            sr = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kSleep, 0, 0, 0, 10, 114));
        }
    }

    // 6. Enable RX/TX interrupts and claim PCI IRQ.
    w16(d.mmio, kRegIsr, 0xFFFFu);
    w16(d.mmio, kRegImr, static_cast<uint16_t>(kIrqRok | kIrqTok | kIrqRdu | kIrqFovw));

    if (pinfo.irq != 0 &&
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 102)) == 0) {
        d.base.irq_id = pinfo.irq;
    }

    d.base.name                = "rtl8111";
    d.base.rx_ring_size        = d.rx_ring_size;
    d.base.needs_rx_poll_sleep = true;
    d.base.tx_frame            = rtl8111_tx_frame;
    d.base.tx_frame_direct     = rtl8111_tx_frame_direct;
    d.base.rx_has_pending      = rtl8111_rx_has_pending;
    d.base.rx_pop              = rtl8111_rx_pop;
    d.base.rx_repost           = rtl8111_rx_repost;
    d.base.ack_irq             = rtl8111_ack_irq;
    return &d.base;
}

} // namespace net
