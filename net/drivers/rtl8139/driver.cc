// Realtek RTL8139 PCI Fast Ethernet driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

// Realtek RTL8139 (10ec:8139) Fast Ethernet PCI NIC driver.
// Uses BAR1 MMIO (architecture-independent), an 8 KiB + 16 + 1500 byte contiguous
// DMA RX ring (RBSTART), and 4 round-robin TX DMA buffers (TSAD0..3 / TSD0..3).

namespace net {
namespace {

// Register offsets (BAR1 MMIO)
constexpr uintptr_t kRegMac0      = 0x00; // MAC bytes 0..3
constexpr uintptr_t kRegMac4      = 0x04; // MAC bytes 4..5
constexpr uintptr_t kRegTsd0      = 0x10; // TX Status of Descriptor 0..3 (4 bytes each)
constexpr uintptr_t kRegTsad0     = 0x20; // TX Start Address of Descriptor 0..3 (4 bytes each)
constexpr uintptr_t kRegRbStart   = 0x30; // RX Buffer Start Address (32-bit PA)
constexpr uintptr_t kRegCmd       = 0x37; // Command register (8-bit)
constexpr uintptr_t kRegCapr      = 0x38; // Current Address of Packet Read (16-bit, offset - 16)
constexpr uintptr_t kRegImr       = 0x3C; // Interrupt Mask Register (16-bit)
constexpr uintptr_t kRegIsr       = 0x3E; // Interrupt Status Register (16-bit, W1C)
constexpr uintptr_t kRegTcr       = 0x40; // Transmit Configuration Register (32-bit)
constexpr uintptr_t kRegRcr       = 0x44; // Receive Configuration Register (32-bit)
constexpr uintptr_t kRegConfig1   = 0x52; // Configuration Register 1 (power on = 0x00)

// Command bits
constexpr uint8_t kCmdBufEmpty    = 1u << 0;
constexpr uint8_t kCmdTe          = 1u << 2;
constexpr uint8_t kCmdRe          = 1u << 3;
constexpr uint8_t kCmdRst         = 1u << 4;

// ISR / IMR bits
constexpr uint16_t kIrqRok        = 1u << 0;
constexpr uint16_t kIrqTok        = 1u << 2;
constexpr uint16_t kIrqRxOverflow = 1u << 4;
constexpr uint16_t kIrqFifoOver   = 1u << 6;

// RCR bits: AB | AM | APM | AAP | WRAP (bit 7) | RBLEN=00 (8K + 16)
constexpr uint32_t kRcrInit       = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 7);

constexpr uint32_t kRxRingBytes   = 8192u;
constexpr uint32_t kTxStride      = 2048u; // 4 * 2048 = 8192 bytes

struct Rtl8139Nic {
    NicDev base{};
    uintptr_t mmio = 0;
    uint8_t* rx_buf = nullptr; // 12 KiB (8192 + 16 + 1500 + pad)
    uint64_t rx_pa = 0;
    uint8_t* tx_buf = nullptr; // 8 KiB (4 * 2048)
    uint64_t tx_pa = 0;
    uint16_t rx_off = 0;
    uint32_t tx_cur = 0;
    bool     tx_in_flight[4]{};
    uint8_t  rx_copy[1600]{};
};

Rtl8139Nic g_rtl8139{};

inline uint8_t r8(uintptr_t base, uintptr_t off) {
    return *reinterpret_cast<const volatile uint8_t*>(base + off);
}
inline uint16_t r16(uintptr_t base, uintptr_t off) {
    return abi::le16_to_cpu(*reinterpret_cast<const volatile uint16_t*>(base + off));
}
inline uint32_t r32(uintptr_t base, uintptr_t off) {
    return abi::le32_to_cpu(*reinterpret_cast<const volatile uint32_t*>(base + off));
}
inline void w8(uintptr_t base, uintptr_t off, uint8_t v) {
    *reinterpret_cast<volatile uint8_t*>(base + off) = v;
}
inline void w16(uintptr_t base, uintptr_t off, uint16_t v) {
    *reinterpret_cast<volatile uint16_t*>(base + off) = abi::cpu_to_le16(v);
}
inline void w32(uintptr_t base, uintptr_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t*>(base + off) = abi::cpu_to_le32(v);
}

void rtl8139_ack_irq(NicDev* self) {
    auto* d = reinterpret_cast<Rtl8139Nic*>(self);
    const uint16_t isr = r16(d->mmio, kRegIsr);
    if (isr != 0) w16(d->mmio, kRegIsr, isr);
}

void rtl8139_tx_frame(NicDev* self, abi::IoRing& /*ring*/, const uint8_t* frame, size_t len) {
    auto* d = reinterpret_cast<Rtl8139Nic*>(self);
    if (!frame || len == 0 || len > 1518) return;
    const uint32_t slot = d->tx_cur & 3u;

    if (d->tx_in_flight[slot]) {
        bool ready = false;
        for (uint32_t spin = 0; spin < 200000u; ++spin) {
            const uint32_t tsd = r32(d->mmio, kRegTsd0 + slot * 4u);
            if ((tsd & ((1u << 15) | (1u << 13))) != 0u) { // TOK or OWN
                ready = true;
                break;
            }
        }
        if (!ready) return;
    }

    const size_t tx_len = (len < 60u) ? 60u : len;
    uint8_t* dst = d->tx_buf + slot * kTxStride;
    nic_fast_copy(dst, frame, len);
    for (size_t i = len; i < tx_len; ++i) dst[i] = 0;
    nic_mb();

    const uint32_t pa = static_cast<uint32_t>(d->tx_pa + slot * kTxStride);
    w32(d->mmio, kRegTsad0 + slot * 4u, pa);
    // Clear OWN (bit 13 = 0) and set packet length (bits 0..12) to trigger DMA TX.
    w32(d->mmio, kRegTsd0 + slot * 4u, static_cast<uint32_t>(tx_len & 0x1FFFu));
    nic_mb();

    d->tx_in_flight[slot] = true;
    d->tx_cur = (slot + 1u) & 3u;
}

bool rtl8139_rx_has_pending(const NicDev* self) {
    const auto* d = reinterpret_cast<const Rtl8139Nic*>(self);
    return (r8(d->mmio, kRegCmd) & kCmdBufEmpty) == 0;
}

bool rtl8139_rx_pop(NicDev* self, const volatile uint8_t** frame_out,
                    uint32_t* len_out, uint32_t* token_out) {
    auto* d = reinterpret_cast<Rtl8139Nic*>(self);
    if ((r8(d->mmio, kRegCmd) & kCmdBufEmpty) != 0) return false;
    nic_mb();

    const uint16_t off = d->rx_off;
    const volatile uint8_t* hdr = d->rx_buf + off;
    const uint16_t status = static_cast<uint16_t>(hdr[0] | (static_cast<uint16_t>(hdr[1]) << 8));
    const uint16_t pkt_len = static_cast<uint16_t>(hdr[2] | (static_cast<uint16_t>(hdr[3]) << 8));

    // Advance rx_off (4-byte header + pkt_len, aligned up to 4 bytes, wrapped at 8192).
    const uint16_t next_off = static_cast<uint16_t>(((off + pkt_len + 4u + 3u) & ~3u) % kRxRingBytes);

    if ((status & 0x0001u) == 0 || pkt_len < 18u || pkt_len > 1522u) {
        d->rx_off = next_off;
        w16(d->mmio, kRegCapr, static_cast<uint16_t>(d->rx_off - 16u));
        return false;
    }

    const uint32_t payload_len = (pkt_len >= 4u) ? (pkt_len - 4u) : 0u; // strip 4-byte FCS
    const uint32_t copy_len = (payload_len <= sizeof(d->rx_copy)) ? payload_len : static_cast<uint32_t>(sizeof(d->rx_copy));
    // RCR WRAP bit guarantees contiguous packet bytes up to kRxRingBytes + 1500.
    nic_fast_copy(d->rx_copy, d->rx_buf + off + 4u, copy_len);
    *frame_out = d->rx_copy;
    *len_out = copy_len;
    *token_out = next_off;
    return true;
}

void rtl8139_rx_repost(NicDev* self, uint32_t token) {
    auto* d = reinterpret_cast<Rtl8139Nic*>(self);
    d->rx_off = static_cast<uint16_t>(token % kRxRingBytes);
    w16(d->mmio, kRegCapr, static_cast<uint16_t>(d->rx_off - 16u));
    const uint16_t isr = r16(d->mmio, kRegIsr);
    if (isr != 0) w16(d->mmio, kRegIsr, isr);
    ++d->base.rx_reposted;
}

} // namespace

NicDev* probe_rtl8139_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0) return nullptr;
    const uintptr_t mmio = static_cast<uintptr_t>(pinfo.mmio_va);

    // 1. Power on (LWAKE + LWPTN -> CONFIG1 = 0x00) and software reset.
    w8(mmio, kRegConfig1, 0x00u);
    w8(mmio, kRegCmd, kCmdRst);
    for (uint32_t i = 0; i < 100000u; ++i) {
        if ((r8(mmio, kRegCmd) & kCmdRst) == 0) break;
    }

    // 2. Allocate contiguous DMA buffers: 12 KiB RX ring + 8 KiB TX pool.
    const uintptr_t rx_va = nic_dma_va_base();
    const uintptr_t tx_va = rx_va + 0x4000u;
    uint64_t rx_pa = 0, tx_pa = 0;
    if (!nic_alloc_dma(ring, rx_va, 12288u, &rx_pa) || rx_pa > 0xFFFFFFFFULL) return nullptr;
    if (!nic_alloc_dma(ring, tx_va, 8192u, &tx_pa) || tx_pa > 0xFFFFFFFFULL) return nullptr;

    g_rtl8139 = Rtl8139Nic{};
    g_rtl8139.mmio = mmio;
    g_rtl8139.rx_buf = reinterpret_cast<uint8_t*>(rx_va);
    g_rtl8139.rx_pa = rx_pa;
    g_rtl8139.tx_buf = reinterpret_cast<uint8_t*>(tx_va);
    g_rtl8139.tx_pa = tx_pa;
    g_rtl8139.rx_off = 0;
    g_rtl8139.tx_cur = 0;

    for (size_t i = 0; i < 12288u; ++i) g_rtl8139.rx_buf[i] = 0;
    for (size_t i = 0; i < 8192u; ++i) g_rtl8139.tx_buf[i] = 0;
    nic_mb();

    // 3. Read 6-byte hardware MAC address.
    const uint32_t mac_lo = r32(mmio, kRegMac0);
    const uint16_t mac_hi = r16(mmio, kRegMac4);
    g_rtl8139.base.mac[0] = static_cast<uint8_t>(mac_lo & 0xFFu);
    g_rtl8139.base.mac[1] = static_cast<uint8_t>((mac_lo >> 8) & 0xFFu);
    g_rtl8139.base.mac[2] = static_cast<uint8_t>((mac_lo >> 16) & 0xFFu);
    g_rtl8139.base.mac[3] = static_cast<uint8_t>((mac_lo >> 24) & 0xFFu);
    g_rtl8139.base.mac[4] = static_cast<uint8_t>(mac_hi & 0xFFu);
    g_rtl8139.base.mac[5] = static_cast<uint8_t>((mac_hi >> 8) & 0xFFu);

    // 4. Program RBSTART, RCR (accept broadcast+multicast+physical+wrap), TCR, IMR, and enable RE+TE.
    w32(mmio, kRegRbStart, static_cast<uint32_t>(rx_pa));
    w16(mmio, kRegImr, kIrqRok | kIrqTok | kIrqRxOverflow | kIrqFifoOver);
    w32(mmio, kRegRcr, kRcrInit);
    w32(mmio, kRegTcr, 0x03000700u); // standard IFG + max DMA burst
    w16(mmio, kRegCapr, 0xFFF0u);    // 0 - 16
    w16(mmio, kRegIsr, 0xFFFFu);
    w8(mmio, kRegCmd, kCmdRe | kCmdTe);
    nic_mb();

    g_rtl8139.base.name = "rtl8139";
    g_rtl8139.base.rx_ring_size = kRxRingBytes / 1536u;
    g_rtl8139.base.irq_id = pinfo.irq;
    g_rtl8139.base.needs_rx_poll_sleep = true;
    g_rtl8139.base.tx_frame = rtl8139_tx_frame;
    g_rtl8139.base.rx_has_pending = rtl8139_rx_has_pending;
    g_rtl8139.base.rx_pop = rtl8139_rx_pop;
    g_rtl8139.base.rx_repost = rtl8139_rx_repost;
    g_rtl8139.base.ack_irq = rtl8139_ack_irq;

    if (pinfo.irq != 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 102));
    }
    return &g_rtl8139.base;
}

} // namespace net
