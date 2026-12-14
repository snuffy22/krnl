// AMD PCnet32 (Am79C970A/Am79C971/Am79C973) PCI Ethernet driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

// AMD PCnet-PCI II / FAST III (Am79C970A / Am79C971 / Am79C973, QEMU -device pcnet)
// PCI Ethernet driver.
// Operates in 32-bit DWIO mode with SWSTYLE=2 (32-bit PCnet-PCI descriptors),
// preferring architecture-independent BAR1 MMIO with x86/x86_64 BAR0 I/O fallback.

namespace net {
namespace {

// Register offsets (16-bit WIO reset and 32-bit DWIO registers)
constexpr uintptr_t kRegAprom0    = 0x00; // APROM bytes 0..3 (MAC 0..3)
constexpr uintptr_t kRegAprom4    = 0x04; // APROM bytes 4..7 (MAC 4..5)
constexpr uintptr_t kRegDwioRdp   = 0x10; // Register Data Port (32-bit)
constexpr uintptr_t kRegDwioRap   = 0x14; // Register Address Port (32-bit)
constexpr uintptr_t kRegWioReset  = 0x14; // 16-bit WIO Reset (read to reset)
constexpr uintptr_t kRegDwioReset = 0x18; // 32-bit DWIO Reset (read to reset)
constexpr uintptr_t kRegDwioBdp   = 0x1C; // Bus Configuration Register Data Port (32-bit)

// Control and Status Registers (CSR)
constexpr uint32_t kCsr0          = 0u;   // Controller Status & Control
constexpr uint32_t kCsr1          = 1u;   // Init Block Physical Address [15:0]
constexpr uint32_t kCsr2          = 2u;   // Init Block Physical Address [31:16]
constexpr uint32_t kCsr3          = 3u;   // Interrupt Masks & Deferral Control
constexpr uint32_t kCsr4          = 4u;   // Test and Features Control

// CSR0 bits
constexpr uint32_t kCsr0Init      = 0x0001u; // Initialize
constexpr uint32_t kCsr0Strt      = 0x0002u; // Start
constexpr uint32_t kCsr0Stop      = 0x0004u; // Stop
constexpr uint32_t kCsr0Tdmd      = 0x0008u; // Transmit Demand
constexpr uint32_t kCsr0Iena      = 0x0040u; // Interrupt Enable
constexpr uint32_t kCsr0Idon      = 0x0100u; // Initialization Done (W1C)

// CSR3 mask bits (1 = masked)
constexpr uint32_t kCsr3Idonm     = 0x0100u; // Mask IDON interrupt

// CSR4 feature bits
constexpr uint32_t kCsr4DmaPlus   = 0x0400u; // Disable DMA burst counter
constexpr uint32_t kCsr4ApadXmt   = 0x0800u; // Auto-pad short TX frames to 60 bytes

// Bus Configuration Registers (BCR)
constexpr uint32_t kBcr2          = 2u;   // Miscellaneous Configuration
constexpr uint32_t kBcr20         = 20u;  // Software Style

constexpr uint32_t kBcr2Asel      = 0x0002u; // Auto-select media
constexpr uint32_t kBcr20SwStyle2 = 0x0002u; // 32-bit PCnet-PCI descriptors

// Descriptor status bits (SWSTYLE = 2)
constexpr uint16_t kDescEnp       = 0x0100u; // End of Packet
constexpr uint16_t kDescStp       = 0x0200u; // Start of Packet
constexpr uint16_t kDescErr       = 0x4000u; // Error Summary
constexpr uint16_t kDescOwn       = 0x8000u; // Owned by Controller

// Ring and DMA layout constants (64 KiB contiguous <4 GiB DMA region)
constexpr uint32_t kRxRingLog2    = 4u;      // 16 RX descriptors
constexpr uint32_t kTxRingLog2    = 3u;      // 8 TX descriptors
constexpr uint32_t kRxRingSize    = 1u << kRxRingLog2;
constexpr uint32_t kTxRingSize    = 1u << kTxRingLog2;
constexpr uint32_t kRxBufStride   = 1536u;
constexpr uint32_t kTxBufStride   = 1536u;
constexpr uint32_t kDmaSize       = 65536u;
constexpr uint32_t kInitBlockOff  = 0x0000u;
constexpr uint32_t kRxRingOff     = 0x0100u;
constexpr uint32_t kTxRingOff     = 0x0200u;
constexpr uint32_t kRxBufsOff     = 0x1000u;
constexpr uint32_t kTxBufsOff     = kRxBufsOff + kRxRingSize * kRxBufStride; // 0x7000

struct PcnetInitBlock32 {
    uint16_t mode;
    uint8_t  rlen;
    uint8_t  tlen;
    uint8_t  padr[6];
    uint16_t res;
    uint8_t  ladrf[8];
    uint32_t rdra;
    uint32_t tdra;
};
static_assert(sizeof(PcnetInitBlock32) == 28, "PCnet32 32-bit init block must be 28 bytes");

struct alignas(16) PcnetRxDesc32 {
    uint32_t rbadr;
    uint16_t bcnt;
    uint16_t status;
    uint16_t mcnt;
    uint16_t rpc_rcc;
    uint32_t reserved;
};
static_assert(sizeof(PcnetRxDesc32) == 16, "PCnet32 RX descriptor must be 16 bytes");

struct alignas(16) PcnetTxDesc32 {
    uint32_t tbadr;
    uint16_t bcnt;
    uint16_t status;
    uint32_t misc;
    uint32_t reserved;
};
static_assert(sizeof(PcnetTxDesc32) == 16, "PCnet32 TX descriptor must be 16 bytes");

#if defined(__i386__) || defined(__x86_64__)
inline uint16_t io_r16(uint16_t port) {
    uint16_t v = 0;
    asm volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
inline uint32_t io_r32(uint16_t port) {
    uint32_t v = 0;
    asm volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
inline void io_w32(uint16_t port, uint32_t v) {
    asm volatile("outl %0, %1" : : "a"(v), "Nd"(port));
}
#endif

constexpr uint16_t pcnet_encode_bcnt(size_t len) {
    return static_cast<uint16_t>((static_cast<uint16_t>(-static_cast<int16_t>(len)) & 0x0FFFu) | 0xF000u);
}

struct NicPcnet32 {
    NicDev base{};
    uintptr_t mmio = 0;
    uint16_t io_port = 0;
    bool use_mmio = false;
    bool irq_claimed = false;
    volatile PcnetRxDesc32* rx_ring = nullptr;
    volatile PcnetTxDesc32* tx_ring = nullptr;
    uint8_t* rx_bufs = nullptr;
    uint8_t* tx_bufs = nullptr;
    uint64_t dma_pa = 0;
    uint32_t rx_idx = 0;
    uint32_t tx_idx = 0;

    inline uint16_t r16(uintptr_t off) const {
        if (use_mmio) {
            return abi::le16_to_cpu(*reinterpret_cast<const volatile uint16_t*>(mmio + off));
        }
#if defined(__i386__) || defined(__x86_64__)
        return io_r16(static_cast<uint16_t>(io_port + off));
#else
        return 0;
#endif
    }

    inline uint32_t r32(uintptr_t off) const {
        if (use_mmio) {
            return abi::le32_to_cpu(*reinterpret_cast<const volatile uint32_t*>(mmio + off));
        }
#if defined(__i386__) || defined(__x86_64__)
        return io_r32(static_cast<uint16_t>(io_port + off));
#else
        return 0;
#endif
    }

    inline void w32(uintptr_t off, uint32_t v) const {
        if (use_mmio) {
            *reinterpret_cast<volatile uint32_t*>(mmio + off) = abi::cpu_to_le32(v);
        } else {
#if defined(__i386__) || defined(__x86_64__)
            io_w32(static_cast<uint16_t>(io_port + off), v);
#endif
        }
        nic_mb();
    }

    inline uint32_t read_csr(uint32_t idx) const {
        w32(kRegDwioRap, idx);
        return r32(kRegDwioRdp);
    }

    inline void write_csr(uint32_t idx, uint32_t val) const {
        w32(kRegDwioRap, idx);
        w32(kRegDwioRdp, val);
    }

    inline uint32_t read_bcr(uint32_t idx) const {
        w32(kRegDwioRap, idx);
        return r32(kRegDwioBdp);
    }

    inline void write_bcr(uint32_t idx, uint32_t val) const {
        w32(kRegDwioRap, idx);
        w32(kRegDwioBdp, val);
    }
};

NicPcnet32 g_pcnet32{};

void pcnet32_tx_frame(NicDev* self, abi::IoRing& /*ring*/, const uint8_t* frame, size_t len) {
    auto* d = reinterpret_cast<NicPcnet32*>(self);
    if (!frame || len == 0 || len > 1514u) return;
    const size_t send_len = (len < 60u) ? 60u : len;

    const uint32_t idx = d->tx_idx;
    volatile PcnetTxDesc32& td = d->tx_ring[idx];
    for (uint32_t spin = 0; spin < 200000u && (abi::le16_to_cpu(td.status) & kDescOwn) != 0u; ++spin) {
        nic_mb();
    }
    if ((abi::le16_to_cpu(td.status) & kDescOwn) != 0u) return;

    uint8_t* tx_slot = d->tx_bufs + static_cast<size_t>(idx) * kTxBufStride;
    nic_fast_copy(tx_slot, frame, len);
    for (size_t i = len; i < send_len; ++i) tx_slot[i] = 0;

    td.bcnt = abi::cpu_to_le16(pcnet_encode_bcnt(send_len));
    td.misc = 0;
    nic_mb();
    td.status = abi::cpu_to_le16(kDescOwn | kDescStp | kDescEnp);
    nic_mb();

    d->tx_idx = (idx + 1u) % kTxRingSize;
    d->write_csr(kCsr0, kCsr0Tdmd | (d->irq_claimed ? kCsr0Iena : 0u));
}

bool pcnet32_tx_direct(NicDev* /*self*/, abi::IoRing& /*ring*/, uint32_t /*shm_id*/,
                       uint32_t /*shm_off*/, size_t /*len*/) {
    return false;
}

bool pcnet32_rx_has_pending(const NicDev* self) {
    const auto* d = reinterpret_cast<const NicPcnet32*>(self);
    nic_mb();
    return (abi::le16_to_cpu(d->rx_ring[d->rx_idx].status) & kDescOwn) == 0u;
}

bool pcnet32_rx_pop(NicDev* self, const volatile uint8_t** out_frame, uint32_t* out_len, uint32_t* out_tok) {
    auto* d = reinterpret_cast<NicPcnet32*>(self);
    nic_mb();
    for (uint32_t tries = 0; tries < kRxRingSize; ++tries) {
        const uint32_t idx = d->rx_idx;
        const uint16_t st = abi::le16_to_cpu(d->rx_ring[idx].status);
        if ((st & kDescOwn) != 0u) return false;

        d->rx_idx = (idx + 1u) % kRxRingSize;
        const uint32_t raw_len = static_cast<uint32_t>(abi::le16_to_cpu(d->rx_ring[idx].mcnt)) & 0x0FFFu;
        if ((st & kDescErr) == 0u &&
            (st & (kDescStp | kDescEnp)) == (kDescStp | kDescEnp) &&
            raw_len >= 18u && raw_len <= 1518u) {
            *out_frame = d->rx_bufs + static_cast<size_t>(idx) * kRxBufStride;
            *out_len = raw_len - 4u; // Strip 4-byte Ethernet FCS
            *out_tok = idx;
            return true;
        }

        // Re-arm errored or multi-descriptor entry immediately.
        d->rx_ring[idx].bcnt = abi::cpu_to_le16(pcnet_encode_bcnt(kRxBufStride));
        d->rx_ring[idx].mcnt = 0;
        d->rx_ring[idx].rpc_rcc = 0;
        nic_mb();
        d->rx_ring[idx].status = abi::cpu_to_le16(kDescOwn);
        nic_mb();
    }
    return false;
}

void pcnet32_rx_repost(NicDev* self, uint32_t tok) {
    auto* d = reinterpret_cast<NicPcnet32*>(self);
    if (tok >= kRxRingSize) return;
    d->rx_ring[tok].bcnt = abi::cpu_to_le16(pcnet_encode_bcnt(kRxBufStride));
    d->rx_ring[tok].mcnt = 0;
    d->rx_ring[tok].rpc_rcc = 0;
    nic_mb();
    d->rx_ring[tok].status = abi::cpu_to_le16(kDescOwn);
    nic_mb();
}

void pcnet32_ack_irq(NicDev* self) {
    auto* d = reinterpret_cast<NicPcnet32*>(self);
    const uint32_t st = d->read_csr(kCsr0);
    const uint32_t w1c = st & 0xFF00u;
    if (w1c != 0u) {
        d->write_csr(kCsr0, w1c | (d->irq_claimed ? kCsr0Iena : 0u));
    }
}

} // namespace

NicDev* probe_pcnet32_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    NicPcnet32& d = g_pcnet32;
    d = NicPcnet32{};

    if (pinfo.mmio_va != 0) {
        d.mmio = static_cast<uintptr_t>(pinfo.mmio_va);
        d.use_mmio = true;
    } else {
#if defined(__i386__) || defined(__x86_64__)
        if (pinfo.bar0_is_io && pinfo.bar0_addr != 0) {
            d.io_port = static_cast<uint16_t>(pinfo.bar0_addr);
            d.use_mmio = false;
        } else {
            return nullptr;
        }
#else
        return nullptr;
#endif
    }

    // 1. Reset controller in both 32-bit DWIO and 16-bit WIO modes, then lock into 32-bit DWIO mode.
    (void)d.r32(kRegDwioReset);
    (void)d.r16(kRegWioReset);
    for (int t = 0; t < 10000; ++t) nic_mb();
    d.w32(kRegDwioRdp, 0u);
    d.write_csr(kCsr0, kCsr0Stop);

    // 2. Read MAC address from APROM bytes 0..5 (LE dwords at 0x00 and 0x04).
    const uint32_t aprom0 = d.r32(kRegAprom0);
    const uint32_t aprom4 = d.r32(kRegAprom4);
    d.base.mac[0] = static_cast<uint8_t>(aprom0 & 0xFFu);
    d.base.mac[1] = static_cast<uint8_t>((aprom0 >> 8) & 0xFFu);
    d.base.mac[2] = static_cast<uint8_t>((aprom0 >> 16) & 0xFFu);
    d.base.mac[3] = static_cast<uint8_t>((aprom0 >> 24) & 0xFFu);
    d.base.mac[4] = static_cast<uint8_t>(aprom4 & 0xFFu);
    d.base.mac[5] = static_cast<uint8_t>((aprom4 >> 8) & 0xFFu);

    bool mac_valid = false;
    for (size_t i = 0; i < 6; ++i) {
        if (d.base.mac[i] != 0u && d.base.mac[i] != 0xFFu) mac_valid = true;
    }
    if (!mac_valid) {
        static constexpr uint8_t kFallbackMac[6] = {0x52, 0x54, 0x00, 0x10, 0x22, 0x20};
        for (size_t i = 0; i < 6; ++i) d.base.mac[i] = kFallbackMac[i];
    }

    // 3. Configure SWSTYLE=2 (32-bit PCnet-PCI descriptors) and ASEL (auto-select media).
    d.write_bcr(kBcr20, kBcr20SwStyle2);
    d.write_bcr(kBcr2, d.read_bcr(kBcr2) | kBcr2Asel);

    // 4. Allocate 64 KiB contiguous <4 GiB DMA region:
    //    0x0000..0x001B: PcnetInitBlock32 (28 B, 16-byte aligned)
    //    0x0100..0x01FF: 16 x 16 B RX descriptors
    //    0x0200..0x027F: 8 x 16 B TX descriptors
    //    0x1000..0x6FFF: 16 x 1536 B RX buffers
    //    0x7000..0x9FFF: 8 x 1536 B dedicated TX buffers
    const uintptr_t dma_va = nic_dma_va_base();
    uint64_t dma_pa = 0;
    if (!nic_alloc_dma(ring, dma_va, kDmaSize, &dma_pa) || dma_pa + kDmaSize > 0x100000000ULL) {
        return nullptr;
    }
    d.dma_pa = dma_pa;

    auto* raw = reinterpret_cast<uint8_t*>(dma_va);
    for (size_t i = 0; i < kDmaSize; ++i) raw[i] = 0;

    auto* init_blk = reinterpret_cast<PcnetInitBlock32*>(dma_va + kInitBlockOff);
    d.rx_ring = reinterpret_cast<volatile PcnetRxDesc32*>(dma_va + kRxRingOff);
    d.tx_ring = reinterpret_cast<volatile PcnetTxDesc32*>(dma_va + kTxRingOff);
    d.rx_bufs = raw + kRxBufsOff;
    d.tx_bufs = raw + kTxBufsOff;

    const uint32_t init_pa = static_cast<uint32_t>(dma_pa + kInitBlockOff);
    const uint32_t rx_ring_pa = static_cast<uint32_t>(dma_pa + kRxRingOff);
    const uint32_t tx_ring_pa = static_cast<uint32_t>(dma_pa + kTxRingOff);

    init_blk->mode = abi::cpu_to_le16(0x0000u);
    init_blk->rlen = static_cast<uint8_t>(kRxRingLog2 << 4);
    init_blk->tlen = static_cast<uint8_t>(kTxRingLog2 << 4);
    for (size_t i = 0; i < 6; ++i) init_blk->padr[i] = d.base.mac[i];
    init_blk->res = 0;
    for (size_t i = 0; i < 8; ++i) init_blk->ladrf[i] = 0xFFu;
    init_blk->rdra = abi::cpu_to_le32(rx_ring_pa);
    init_blk->tdra = abi::cpu_to_le32(tx_ring_pa);

    for (uint32_t i = 0; i < kRxRingSize; ++i) {
        const uint32_t buf_pa = static_cast<uint32_t>(dma_pa + kRxBufsOff + i * kRxBufStride);
        d.rx_ring[i].rbadr = abi::cpu_to_le32(buf_pa);
        d.rx_ring[i].bcnt = abi::cpu_to_le16(pcnet_encode_bcnt(kRxBufStride));
        d.rx_ring[i].mcnt = 0;
        d.rx_ring[i].rpc_rcc = 0;
        d.rx_ring[i].reserved = 0;
        d.rx_ring[i].status = abi::cpu_to_le16(kDescOwn);
    }

    for (uint32_t i = 0; i < kTxRingSize; ++i) {
        const uint32_t buf_pa = static_cast<uint32_t>(dma_pa + kTxBufsOff + i * kTxBufStride);
        d.tx_ring[i].tbadr = abi::cpu_to_le32(buf_pa);
        d.tx_ring[i].bcnt = 0;
        d.tx_ring[i].status = 0;
        d.tx_ring[i].misc = 0;
        d.tx_ring[i].reserved = 0;
    }
    nic_mb();

    // 5. Load Init Block address, configure CSR3/CSR4, issue INIT and poll for IDON.
    d.write_csr(kCsr1, init_pa & 0xFFFFu);
    d.write_csr(kCsr2, (init_pa >> 16) & 0xFFFFu);
    d.write_csr(kCsr3, kCsr3Idonm);
    d.write_csr(kCsr4, d.read_csr(kCsr4) | kCsr4ApadXmt | kCsr4DmaPlus);

    d.write_csr(kCsr0, kCsr0Init);
    bool idon = false;
    for (uint32_t spin = 0; spin < 400000u; ++spin) {
        if ((d.read_csr(kCsr0) & kCsr0Idon) != 0u) {
            idon = true;
            break;
        }
        nic_mb();
    }
    if (!idon) return nullptr;

    // 6. Claim PCI IRQ (if available) and start the controller (clear IDON, set STRT and IENA).
    if (pinfo.irq > 0 && pinfo.irq < 32u) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 102)) == 0) {
            d.base.irq_id = pinfo.irq;
            d.irq_claimed = true;
        }
    }
    d.write_csr(kCsr0, kCsr0Idon | kCsr0Strt | (d.irq_claimed ? kCsr0Iena : 0u));

    d.base.name = (pinfo.device == abi::kPciDevAmdPcnetHome) ? "pcnet-home" : "pcnet32";
    d.base.tx_frame = pcnet32_tx_frame;
    d.base.tx_frame_direct = pcnet32_tx_direct;
    d.base.rx_has_pending = pcnet32_rx_has_pending;
    d.base.rx_pop = pcnet32_rx_pop;
    d.base.rx_repost = pcnet32_rx_repost;
    d.base.ack_irq = pcnet32_ack_irq;
    return &d.base;
}

} // namespace net
