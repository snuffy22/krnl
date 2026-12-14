// 3Com 3c905C Boomerang/Cyclone/Tornado PCI Ethernet driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

// 3Com 3c905B / 3c905C-TX-M (Cyclone / Tornado) Fast Ethernet PCI NIC driver.
// Uses architecture-independent BAR1 MMIO (128-byte register window) and 16-byte
// Bus-Master DMA Type-1 DPD (TX) / UPD (RX) descriptor rings.

namespace net {
namespace {

// Common window-independent registers (BAR1 MMIO)
constexpr uintptr_t kRegCmdStatus   = 0x0E; // 16-bit W: Command, R: IntStatus
constexpr uintptr_t kRegDmaCtrl     = 0x20; // 32-bit DMA Control
constexpr uintptr_t kRegDnListPtr   = 0x24; // 32-bit TX Download Descriptor PA
constexpr uintptr_t kRegDnPoll      = 0x2D; // 8-bit TX Download Poll interval (3c905C)
constexpr uintptr_t kRegUpListPtr   = 0x38; // 32-bit RX Upload Descriptor PA
constexpr uintptr_t kRegUpPoll      = 0x3D; // 8-bit RX Upload Poll interval (3c905C)

// Window 0: EEPROM interface
constexpr uintptr_t kW0EepromCmd    = 0x0A; // 16-bit
constexpr uintptr_t kW0EepromData   = 0x0C; // 16-bit

// Window 2: Station Address (MAC) & Mask
constexpr uintptr_t kW2StationAddr  = 0x00; // 6 bytes
constexpr uintptr_t kW2StationMask  = 0x06; // 6 bytes

// Window 3: MAC Control
constexpr uintptr_t kW3MacControl   = 0x06; // 16-bit

// Window 4: Media Status
constexpr uintptr_t kW4MediaStatus  = 0x0A; // 16-bit

// Commands (written to kRegCmdStatus as (op << 11) | param)
constexpr uint16_t kCmdGlobalReset  = 0u << 11;
constexpr uint16_t kCmdSelectWin    = 1u << 11;
constexpr uint16_t kCmdRxEnable     = 4u << 11;
constexpr uint16_t kCmdRxReset      = 5u << 11;
constexpr uint16_t kCmdUpStall      = (6u << 11) | 0u;
constexpr uint16_t kCmdUpUnstall    = (6u << 11) | 1u;
constexpr uint16_t kCmdDnStall      = (6u << 11) | 2u;
constexpr uint16_t kCmdDnUnstall    = (6u << 11) | 3u;
constexpr uint16_t kCmdTxEnable     = 9u << 11;
constexpr uint16_t kCmdTxReset      = 11u << 11;
constexpr uint16_t kCmdAckIntr      = 13u << 11;
constexpr uint16_t kCmdSetIntrEnb   = 14u << 11;
constexpr uint16_t kCmdSetStatusEnb = 15u << 11;
constexpr uint16_t kCmdSetRxFilter  = 16u << 11;

// IntStatus bits
constexpr uint16_t kIntLatch        = 1u << 0;
constexpr uint16_t kIntHostError    = 1u << 1;
constexpr uint16_t kIntDnComplete   = 1u << 9;
constexpr uint16_t kIntUpComplete   = 1u << 10;
constexpr uint16_t kIntCmdInProg    = 1u << 12;

// RX filter flags: Station + Multicast + Broadcast
constexpr uint16_t kRxFilterInit    = 0x0007u;

// Descriptor flags
constexpr uint32_t kFragLast        = 1u << 31;
constexpr uint32_t kUpCompleteBit   = 1u << 15;
constexpr uint32_t kUpErrorBit      = 1u << 14;
constexpr uint32_t kUpLenMask       = 0x1FFFu;
constexpr uint32_t kDnIndicate      = 1u << 31;

constexpr uint32_t kRxRingSize      = 8u;
constexpr uint32_t kRxBufStride     = 1536u;
constexpr uint32_t kTxBufOff        = 0x3000u; // After 8 * 1536 = 12288 bytes of RX buffers

struct alignas(16) Desc3c90x {
    uint32_t next_ptr;
    uint32_t status_hdr; // UPD: upPktStatus; DPD: frameStartHeader
    uint32_t frag_addr;
    uint32_t frag_len;
};
static_assert(sizeof(Desc3c90x) == 16, "3c90x DMA descriptor must be 16 bytes");

struct Nic3c90x {
    NicDev base{};
    uintptr_t mmio = 0;
    volatile Desc3c90x* rx_ring = nullptr;
    uint64_t rx_ring_pa = 0;
    volatile Desc3c90x* tx_desc = nullptr;
    uint64_t tx_desc_pa = 0;
    volatile uint8_t* pkt_buf = nullptr;
    uint64_t pkt_pa = 0;
    uint32_t rx_cur = 0;
};

Nic3c90x g_3c90x{};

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

void wait_cmd(uintptr_t mmio) {
    for (uint32_t i = 0; i < 200000u; ++i) {
        if ((r16(mmio, kRegCmdStatus) & kIntCmdInProg) == 0u) break;
    }
}

void issue_cmd(uintptr_t mmio, uint16_t cmd) {
    w16(mmio, kRegCmdStatus, cmd);
    wait_cmd(mmio);
}

void select_win(uintptr_t mmio, uint16_t win) {
    w16(mmio, kRegCmdStatus, static_cast<uint16_t>(kCmdSelectWin | (win & 7u)));
}

uint16_t read_eeprom(uintptr_t mmio, uint8_t offset) {
    select_win(mmio, 0u);
    w16(mmio, kW0EepromCmd, static_cast<uint16_t>(0x0080u | (offset & 0x3Fu)));
    for (uint32_t i = 0; i < 100000u; ++i) {
        if ((r16(mmio, kW0EepromCmd) & 0x8000u) == 0u) break;
    }
    return r16(mmio, kW0EepromData);
}

void nic3c90x_ack_irq(NicDev* self) {
    auto* d = reinterpret_cast<Nic3c90x*>(self);
    const uint16_t st = r16(d->mmio, kRegCmdStatus);
    if ((st & (kIntLatch | kIntUpComplete | kIntDnComplete | kIntHostError)) != 0u) {
        w16(d->mmio, kRegCmdStatus, static_cast<uint16_t>(kCmdAckIntr | (st & 0x07FFu)));
    }
}

void nic3c90x_tx_frame(NicDev* self, abi::IoRing& /*ring*/, const uint8_t* frame, size_t len) {
    auto* d = reinterpret_cast<Nic3c90x*>(self);
    if (!frame || len == 0 || len > 1518u) return;

    const size_t tx_len = (len < 60u) ? 60u : len;
    uint8_t* dst = const_cast<uint8_t*>(d->pkt_buf) + kTxBufOff;
    nic_fast_copy(dst, frame, len);
    for (size_t i = len; i < tx_len; ++i) dst[i] = 0;

    d->tx_desc[0].next_ptr   = 0u;
    d->tx_desc[0].status_hdr = abi::cpu_to_le32(static_cast<uint32_t>(tx_len) | kDnIndicate);
    d->tx_desc[0].frag_addr  = abi::cpu_to_le32(static_cast<uint32_t>(d->pkt_pa + kTxBufOff));
    d->tx_desc[0].frag_len   = abi::cpu_to_le32(static_cast<uint32_t>(tx_len) | kFragLast);
    nic_mb();

    issue_cmd(d->mmio, kCmdDnStall);
    w32(d->mmio, kRegDnListPtr, static_cast<uint32_t>(d->tx_desc_pa));
    issue_cmd(d->mmio, kCmdDnUnstall);
    nic_mb();

    for (uint32_t spin = 0; spin < 200000u; ++spin) {
        if (r32(d->mmio, kRegDnListPtr) == 0u) break;
    }
    w16(d->mmio, kRegCmdStatus, static_cast<uint16_t>(kCmdAckIntr | kIntDnComplete | kIntLatch));
}

bool nic3c90x_rx_has_pending(const NicDev* self) {
    const auto* d = reinterpret_cast<const Nic3c90x*>(self);
    nic_mb();
    const uint32_t st = abi::le32_to_cpu(d->rx_ring[d->rx_cur].status_hdr);
    return (st & kUpCompleteBit) != 0u;
}

bool nic3c90x_rx_pop(NicDev* self, const volatile uint8_t** frame_out,
                     uint32_t* len_out, uint32_t* token_out) {
    auto* d = reinterpret_cast<Nic3c90x*>(self);
    nic_mb();
    const uint32_t idx = d->rx_cur;
    const uint32_t st = abi::le32_to_cpu(d->rx_ring[idx].status_hdr);
    if ((st & kUpCompleteBit) == 0u) return false;

    const uint32_t pkt_len = st & kUpLenMask;
    d->rx_cur = (idx + 1u) % kRxRingSize;
    if ((st & kUpErrorBit) != 0u || pkt_len < 14u || pkt_len > kRxBufStride) {
        d->rx_ring[idx].status_hdr = 0u;
        nic_mb();
        w16(d->mmio, kRegCmdStatus, kCmdUpUnstall);
        return false;
    }

    *frame_out = d->pkt_buf + idx * kRxBufStride;
    *len_out = pkt_len;
    *token_out = idx;
    return true;
}

void nic3c90x_rx_repost(NicDev* self, uint32_t token) {
    auto* d = reinterpret_cast<Nic3c90x*>(self);
    const uint32_t idx = token % kRxRingSize;
    d->rx_ring[idx].status_hdr = 0u;
    nic_mb();
    w16(d->mmio, kRegCmdStatus, kCmdUpUnstall);
    w16(d->mmio, kRegCmdStatus, static_cast<uint16_t>(kCmdAckIntr | kIntUpComplete | kIntLatch));
    ++d->base.rx_reposted;
}

} // namespace

NicDev* probe_3c90x_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0) return nullptr;
    const uintptr_t mmio = static_cast<uintptr_t>(pinfo.mmio_va);

    // 1. Global reset (preserve network/PCI config bits as needed; 0x0000 = full reset).
    issue_cmd(mmio, kCmdGlobalReset);

    // 2. Allocate contiguous DMA buffers: 4 KiB descriptor page + 16 KiB packet pool.
    const uintptr_t desc_va = nic_dma_va_base();
    const uintptr_t pkt_va  = desc_va + 0x2000u;
    uint64_t desc_pa = 0, pkt_pa = 0;
    if (!nic_alloc_dma(ring, desc_va, 4096u, &desc_pa) || desc_pa > 0xFFFFFFFFULL) return nullptr;
    if (!nic_alloc_dma(ring, pkt_va, 16384u, &pkt_pa) || pkt_pa > 0xFFFFFFFFULL) return nullptr;

    g_3c90x = Nic3c90x{};
    g_3c90x.mmio = mmio;
    g_3c90x.rx_ring = reinterpret_cast<volatile Desc3c90x*>(desc_va);
    g_3c90x.rx_ring_pa = desc_pa;
    g_3c90x.tx_desc = reinterpret_cast<volatile Desc3c90x*>(desc_va + 512u);
    g_3c90x.tx_desc_pa = desc_pa + 512u;
    g_3c90x.pkt_buf = reinterpret_cast<volatile uint8_t*>(pkt_va);
    g_3c90x.pkt_pa = pkt_pa;
    g_3c90x.rx_cur = 0u;

    for (size_t i = 0; i < 4096u; ++i) reinterpret_cast<volatile uint8_t*>(desc_va)[i] = 0;
    for (size_t i = 0; i < 16384u; ++i) g_3c90x.pkt_buf[i] = 0;

    // 3. Read 6-byte hardware MAC address (Window 2 StationAddr, fallback to EEPROM 0x0A..0x0C).
    select_win(mmio, 2u);
    bool mac_zero = true;
    for (size_t i = 0; i < 6u; ++i) {
        g_3c90x.base.mac[i] = r8(mmio, kW2StationAddr + i);
        if (g_3c90x.base.mac[i] != 0u) mac_zero = false;
    }
    if (mac_zero) {
        for (uint8_t w = 0; w < 3u; ++w) {
            const uint16_t word = read_eeprom(mmio, static_cast<uint8_t>(0x0Au + w));
            g_3c90x.base.mac[w * 2u]     = static_cast<uint8_t>((word >> 8) & 0xFFu);
            g_3c90x.base.mac[w * 2u + 1u] = static_cast<uint8_t>(word & 0xFFu);
        }
    }
    // Program StationAddr and clear StationMask in Window 2.
    select_win(mmio, 2u);
    for (size_t i = 0; i < 6u; ++i) {
        w8(mmio, kW2StationAddr + i, g_3c90x.base.mac[i]);
        w8(mmio, kW2StationMask + i, 0u);
    }

    // 4. Enable full-duplex in Window 3 MacControl and link beat/jabber in Window 4 MediaStatus.
    select_win(mmio, 3u);
    w16(mmio, kW3MacControl, r16(mmio, kW3MacControl) | 0x0020u);
    select_win(mmio, 4u);
    w16(mmio, kW4MediaStatus, r16(mmio, kW4MediaStatus) | 0x00C0u);

    // 5. Build circular 8-entry UPD RX descriptor ring.
    for (uint32_t i = 0; i < kRxRingSize; ++i) {
        const uint32_t next_idx = (i + 1u) % kRxRingSize;
        g_3c90x.rx_ring[i].next_ptr   = abi::cpu_to_le32(static_cast<uint32_t>(desc_pa + next_idx * sizeof(Desc3c90x)));
        g_3c90x.rx_ring[i].status_hdr = 0u;
        g_3c90x.rx_ring[i].frag_addr  = abi::cpu_to_le32(static_cast<uint32_t>(pkt_pa + i * kRxBufStride));
        g_3c90x.rx_ring[i].frag_len   = abi::cpu_to_le32(kRxBufStride | kFragLast);
    }
    nic_mb();

    // 6. Reset RX/TX engines, configure interrupts/filter, arm UpListPtr, and enable RX+TX.
    issue_cmd(mmio, kCmdRxReset);
    issue_cmd(mmio, kCmdTxReset);
    w32(mmio, kRegDmaCtrl, r32(mmio, kRegDmaCtrl) | 0x00000020u); // upRxEarlyEnable / standard bus master
    w8(mmio, kRegDnPoll, 0x20u);
    w8(mmio, kRegUpPoll, 0x20u);
    w16(mmio, kRegCmdStatus, static_cast<uint16_t>(kCmdSetRxFilter | kRxFilterInit));
    const uint16_t imask = kIntLatch | kIntUpComplete | kIntDnComplete | kIntHostError;
    w16(mmio, kRegCmdStatus, static_cast<uint16_t>(kCmdSetStatusEnb | imask));
    w16(mmio, kRegCmdStatus, static_cast<uint16_t>(kCmdSetIntrEnb | imask));
    w16(mmio, kRegCmdStatus, static_cast<uint16_t>(kCmdAckIntr | 0x07FFu));

    issue_cmd(mmio, kCmdUpStall);
    w32(mmio, kRegUpListPtr, static_cast<uint32_t>(desc_pa));
    issue_cmd(mmio, kCmdUpUnstall);
    issue_cmd(mmio, kCmdRxEnable);
    issue_cmd(mmio, kCmdTxEnable);
    nic_mb();

    g_3c90x.base.name = "3c905c";
    g_3c90x.base.rx_ring_size = kRxRingSize;
    g_3c90x.base.irq_id = pinfo.irq;
    g_3c90x.base.needs_rx_poll_sleep = true;
    g_3c90x.base.tx_frame = nic3c90x_tx_frame;
    g_3c90x.base.rx_has_pending = nic3c90x_rx_has_pending;
    g_3c90x.base.rx_pop = nic3c90x_rx_pop;
    g_3c90x.base.rx_repost = nic3c90x_rx_repost;
    g_3c90x.base.ack_irq = nic3c90x_ack_irq;

    if (pinfo.irq != 0) {
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 102));
    }
    return &g_3c90x.base;
}

} // namespace net
