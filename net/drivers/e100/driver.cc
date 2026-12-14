// Intel PRO/100 (e100 / i82557 / i82558 / i82559 / ICH) PCI Ethernet driver
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "drivers/nic.h"

// Intel PRO/100 (82557/82558/82559/82559ER/ICH) Fast Ethernet PCI NIC driver.
// Uses BAR0 CSR MMIO with flat 32-bit physical CU/RU base = 0, auto-detected
// 93C46/93C56 Microwire EEPROM MAC readout, 16 Simplified-Mode RFDs, and 8
// dedicated inline Simplified-Mode TxCBs in contiguous <4 GiB DMA memory.

namespace net {
namespace {

// CSR MMIO Register Offsets (BAR0)
constexpr uintptr_t kRegScbStatus   = 0x00; // 16-bit: STAT_ACK[15:8] | CUS[7:6] | RUS[5:2]
constexpr uintptr_t kRegScbStatusHi = 0x01; // 8-bit:  STAT_ACK (W1C)
constexpr uintptr_t kRegScbCmd      = 0x02; // 16-bit: INT_MASK[15:8] | CUC[7:4] | RUC[2:0]
constexpr uintptr_t kRegScbCmdLo    = 0x02; // 8-bit:  CUC[7:4] | RUC[2:0]
constexpr uintptr_t kRegScbPtr      = 0x04; // 32-bit: General Pointer
constexpr uintptr_t kRegPort        = 0x08; // 32-bit: PORT control
constexpr uintptr_t kRegEepromCtl   = 0x0E; // 16-bit: EEPROM Control

// SCB Status (low byte) CUS / RUS masks and states
constexpr uint8_t kScbCusMask       = 0xC0u;
constexpr uint8_t kScbRusMask       = 0x3Cu;
constexpr uint8_t kScbRusSuspended  = 0x04u;
constexpr uint8_t kScbRusReady      = 0x10u;

// SCB Command bits
constexpr uint16_t kScbCmdMask      = 0x0100u; // M bit: mask all interrupts
constexpr uint16_t kScbCucStart     = 0x0010u;
constexpr uint16_t kScbCucResume    = 0x0020u;
constexpr uint16_t kScbCucLoadBase  = 0x0060u;
constexpr uint16_t kScbRucStart     = 0x0001u;
constexpr uint16_t kScbRucResume    = 0x0002u;
constexpr uint16_t kScbRucLoadBase  = 0x0006u;

// PORT commands
constexpr uint32_t kPortSwReset     = 0x00000000u;

// EEPROM Control bits
constexpr uint16_t kEesk            = 1u << 0;
constexpr uint16_t kEecs            = 1u << 1;
constexpr uint16_t kEedi            = 1u << 2;
constexpr uint16_t kEedo            = 1u << 3;

// Command Block / RFD command and status bits
constexpr uint16_t kCbCmdIaSetup    = 0x0001u;
constexpr uint16_t kCbCmdConfigure  = 0x0002u;
constexpr uint16_t kCbCmdTx         = 0x0004u;
constexpr uint16_t kCbCmdS          = 0x4000u; // Suspend
constexpr uint16_t kCbCmdEl         = 0x8000u; // End of List

constexpr uint16_t kCbStatusComplete = 0x8000u;

constexpr uint16_t kRfdCmdS         = 0x4000u;
constexpr uint16_t kRfdCmdEl        = 0x8000u;
constexpr uint16_t kRfdStatusOk     = 0x2000u;
constexpr uint16_t kRfdStatusComplete = 0x8000u;
constexpr uint16_t kRfdCountMask    = 0x3FFFu;

constexpr uint16_t kTcbEof          = 0x8000u;
constexpr uint8_t  kTcbThreshold    = 0xE0u;
constexpr uint32_t kSimplifiedMode  = 0xFFFFFFFFu;

// Ring & DMA layout constants (48 KiB, strictly < 64 KiB DMA VA window)
constexpr uint32_t kRxRingSize      = 16u;
constexpr uint32_t kTxRingSize      = 8u;
constexpr uint32_t kBufStride       = 1536u;
constexpr uint32_t kDmaSize         = 0xC000u; // 48 KiB (0x0000..0xBFFF)
constexpr uint32_t kOffRfds         = 0x0000u; // 16 * 1552 = 24832 bytes (0x0000..0x60FF)
constexpr uint32_t kOffTxCbs        = 0x7000u; //  8 * 1552 = 12416 bytes (0x7000..0xA07F)
constexpr uint32_t kOffCmdCb        = 0xB000u; //  1 * 32   =    32 bytes (0xB000..0xB01F)

struct alignas(16) E100CmdCb {
    uint16_t status;
    uint16_t command;
    uint32_t link;
    uint8_t  params[24];
};
static_assert(sizeof(E100CmdCb) == 32, "E100CmdCb must be 32 bytes");

struct alignas(16) E100Rfd {
    uint16_t status;
    uint16_t command;
    uint32_t link;
    uint32_t rbd;
    uint16_t count;
    uint16_t size;
    uint8_t  data[kBufStride];
};
static_assert(__builtin_offsetof(E100Rfd, data) == 16, "E100Rfd header must be 16 bytes");
static_assert(sizeof(E100Rfd) == 1552, "E100Rfd must be 1552 bytes");

struct alignas(16) E100TxCb {
    uint16_t status;
    uint16_t command;
    uint32_t link;
    uint32_t tbd_array;
    uint16_t tcb_byte_count;
    uint8_t  threshold;
    uint8_t  tbd_number;
    uint8_t  data[kBufStride];
};
static_assert(__builtin_offsetof(E100TxCb, data) == 16, "E100TxCb header must be 16 bytes");
static_assert(sizeof(E100TxCb) == 1552, "E100TxCb must be 1552 bytes");

struct NicE100 {
    NicDev base{};
    uintptr_t mmio = 0;
    uint64_t dma_pa = 0;
    volatile E100Rfd* rfds = nullptr;
    volatile E100TxCb* txcbs = nullptr;
    volatile E100CmdCb* cmd_cb = nullptr;
    uint32_t rx_head = 0;
    uint32_t rx_tail = kRxRingSize - 1u;
    uint32_t tx_idx = 0;
    bool tx_started = false;
    bool irq_masked = true;

    inline uint8_t  r8(uintptr_t off) const  { return *reinterpret_cast<volatile uint8_t*>(mmio + off); }
    inline uint16_t r16(uintptr_t off) const { return abi::le16_to_cpu(*reinterpret_cast<volatile uint16_t*>(mmio + off)); }
    inline void w8(uintptr_t off, uint8_t v) const   { *reinterpret_cast<volatile uint8_t*>(mmio + off) = v; nic_mb(); }
    inline void w16(uintptr_t off, uint16_t v) const { *reinterpret_cast<volatile uint16_t*>(mmio + off) = abi::cpu_to_le16(v); nic_mb(); }
    inline void w32(uintptr_t off, uint32_t v) const { *reinterpret_cast<volatile uint32_t*>(mmio + off) = abi::cpu_to_le32(v); nic_mb(); }

    inline uint32_t rfd_pa(uint32_t i) const  { return static_cast<uint32_t>(dma_pa + kOffRfds + static_cast<uint64_t>(i) * sizeof(E100Rfd)); }
    inline uint32_t txcb_pa(uint32_t i) const { return static_cast<uint32_t>(dma_pa + kOffTxCbs + static_cast<uint64_t>(i) * sizeof(E100TxCb)); }
    inline uint32_t cmd_cb_pa() const         { return static_cast<uint32_t>(dma_pa + kOffCmdCb); }
};

NicE100 g_e100{};

bool e100_wait_scb_cmd(const NicE100* d) {
    for (uint32_t spin = 0; spin < 200000u; ++spin) {
        if (d->r8(kRegScbCmdLo) == 0u) return true;
        nic_mb();
    }
    return d->r8(kRegScbCmdLo) == 0u;
}

void e100_exec_scb_cmd(const NicE100* d, uint16_t cmd, uint32_t ptr, bool write_ptr = true) {
    e100_wait_scb_cmd(d);
    if (write_ptr) d->w32(kRegScbPtr, ptr);
    const uint16_t mask = d->irq_masked ? kScbCmdMask : 0u;
    d->w16(kRegScbCmd, static_cast<uint16_t>(mask | cmd));
    (void)d->r16(kRegScbStatus); // Flush posted PCI write
}

void e100_eeprom_delay(const NicE100* d) {
    (void)d->r16(kRegEepromCtl);
    for (uint32_t i = 0; i < 200u; ++i) nic_mb();
}

void e100_eeprom_shift_out(const NicE100* d, uint32_t bits, uint32_t count) {
    for (uint32_t i = count; i > 0u; --i) {
        const uint16_t v = static_cast<uint16_t>(kEecs | (((bits >> (i - 1u)) & 1u) ? kEedi : 0u));
        d->w16(kRegEepromCtl, v);
        e100_eeprom_delay(d);
        d->w16(kRegEepromCtl, static_cast<uint16_t>(v | kEesk));
        e100_eeprom_delay(d);
        d->w16(kRegEepromCtl, v);
        e100_eeprom_delay(d);
    }
}

uint32_t e100_eeprom_detect_addr_len(const NicE100* d) {
    d->w16(kRegEepromCtl, 0u);
    e100_eeprom_delay(d);
    d->w16(kRegEepromCtl, kEecs);
    e100_eeprom_delay(d);

    // Shift out 3-bit READ opcode (110b)
    e100_eeprom_shift_out(d, 0x6u, 3u);

    uint32_t addr_len = 0u;
    for (uint32_t bit = 1u; bit <= 12u; ++bit) {
        d->w16(kRegEepromCtl, kEecs);
        e100_eeprom_delay(d);
        d->w16(kRegEepromCtl, static_cast<uint16_t>(kEecs | kEesk));
        e100_eeprom_delay(d);
        d->w16(kRegEepromCtl, kEecs);
        e100_eeprom_delay(d);
        if ((d->r16(kRegEepromCtl) & kEedo) == 0u) {
            addr_len = bit;
            break;
        }
    }

    d->w16(kRegEepromCtl, 0u);
    e100_eeprom_delay(d);
    return (addr_len == 6u || addr_len == 8u) ? addr_len : 6u;
}

uint16_t e100_eeprom_read_word(const NicE100* d, uint32_t addr, uint32_t addr_len) {
    d->w16(kRegEepromCtl, 0u);
    e100_eeprom_delay(d);
    d->w16(kRegEepromCtl, kEecs);
    e100_eeprom_delay(d);

    const uint32_t cmd = (0x6u << addr_len) | (addr & ((1u << addr_len) - 1u));
    e100_eeprom_shift_out(d, cmd, 3u + addr_len);

    uint16_t word = 0u;
    for (uint32_t i = 0u; i < 16u; ++i) {
        d->w16(kRegEepromCtl, static_cast<uint16_t>(kEecs | kEesk));
        e100_eeprom_delay(d);
        word = static_cast<uint16_t>((word << 1) | ((d->r16(kRegEepromCtl) & kEedo) ? 1u : 0u));
        d->w16(kRegEepromCtl, kEecs);
        e100_eeprom_delay(d);
    }

    d->w16(kRegEepromCtl, 0u);
    e100_eeprom_delay(d);
    return word;
}

bool e100_submit_cmd_cb(NicE100* d, uint16_t cmd) {
    d->cmd_cb->status  = 0u;
    d->cmd_cb->link    = 0u;
    d->cmd_cb->command = abi::cpu_to_le16(static_cast<uint16_t>(cmd | kCbCmdEl | kCbCmdS));
    nic_mb();

    e100_exec_scb_cmd(d, kScbCucStart, d->cmd_cb_pa());

    for (uint32_t spin = 0; spin < 400000u; ++spin) {
        if ((abi::le16_to_cpu(d->cmd_cb->status) & kCbStatusComplete) != 0u) return true;
        nic_mb();
    }
    return (abi::le16_to_cpu(d->cmd_cb->status) & kCbStatusComplete) != 0u;
}

void e100_repost_rfd(NicE100* d, uint32_t tok) {
    volatile E100Rfd& rfd = d->rfds[tok];
    rfd.status  = 0u;
    rfd.count   = 0u;
    rfd.size    = abi::cpu_to_le16(kBufStride);
    rfd.rbd     = abi::cpu_to_le32(kSimplifiedMode);
    rfd.command = abi::cpu_to_le16(static_cast<uint16_t>(kRfdCmdEl | kRfdCmdS));
    nic_mb();

    const uint32_t prev_tail = d->rx_tail;
    if (prev_tail != tok) {
        d->rfds[prev_tail].command = 0u;
        nic_mb();
    }
    d->rx_tail = tok;

    const uint8_t rus = static_cast<uint8_t>(d->r8(kRegScbStatus) & kScbRusMask);
    if (rus != kScbRusReady) {
        if (rus == kScbRusSuspended) {
            e100_exec_scb_cmd(d, kScbRucResume, 0u, false);
        } else {
            e100_exec_scb_cmd(d, kScbRucStart, d->rfd_pa(d->rx_head));
        }
    }
}

void e100_tx_frame(NicDev* self, abi::IoRing& /*ring*/, const uint8_t* frame, size_t len) {
    auto* d = reinterpret_cast<NicE100*>(self);
    if (!frame || len == 0u || len > 1514u) return;
    const size_t send_len = (len < 60u) ? 60u : len;

    const uint32_t idx = d->tx_idx;
    volatile E100TxCb& tcb = d->txcbs[idx];

    // Wait only if the 8-entry TxCB ring is full and this slot has not completed yet.
    if ((abi::le16_to_cpu(tcb.status) & kCbStatusComplete) == 0u) {
        for (uint32_t spin = 0; spin < 400000u; ++spin) {
            if ((abi::le16_to_cpu(tcb.status) & kCbStatusComplete) != 0u) break;
            nic_mb();
        }
    }

    auto* dst = const_cast<uint8_t*>(tcb.data);
    nic_fast_copy(dst, frame, len);
    for (size_t i = len; i < send_len; ++i) dst[i] = 0u;

    tcb.status         = 0u;
    tcb.tbd_array      = abi::cpu_to_le32(kSimplifiedMode);
    tcb.tcb_byte_count = abi::cpu_to_le16(static_cast<uint16_t>(send_len) | kTcbEof);
    tcb.threshold      = kTcbThreshold;
    tcb.tbd_number     = 0u;
    tcb.command        = abi::cpu_to_le16(static_cast<uint16_t>(kCbCmdTx | kCbCmdS));
    nic_mb();

    if (!d->tx_started) {
        d->tx_started = true;
        e100_exec_scb_cmd(d, kScbCucStart, d->txcb_pa(idx));
    } else {
        const uint32_t prev = (idx + kTxRingSize - 1u) & (kTxRingSize - 1u);
        d->txcbs[prev].command = abi::cpu_to_le16(kCbCmdTx);
        nic_mb();
        if ((d->r8(kRegScbStatus) & kScbCusMask) == 0u) {
            e100_exec_scb_cmd(d, kScbCucStart, d->txcb_pa(idx));
        } else {
            e100_exec_scb_cmd(d, kScbCucResume, 0u, false);
        }
    }

    d->tx_idx = (idx + 1u) & (kTxRingSize - 1u);
}

bool e100_tx_direct(NicDev* /*self*/, abi::IoRing& /*ring*/, uint32_t /*shm_id*/,
                    uint32_t /*shm_off*/, size_t /*len*/) {
    return false;
}

bool e100_rx_has_pending(const NicDev* self) {
    const auto* d = reinterpret_cast<const NicE100*>(self);
    nic_mb();
    return (abi::le16_to_cpu(d->rfds[d->rx_head].status) & kRfdStatusComplete) != 0u;
}

bool e100_rx_pop(NicDev* self, const volatile uint8_t** out_frame, uint32_t* out_len, uint32_t* out_tok) {
    auto* d = reinterpret_cast<NicE100*>(self);
    nic_mb();
    for (uint32_t tries = 0; tries < kRxRingSize; ++tries) {
        const uint32_t idx = d->rx_head;
        const uint16_t st = abi::le16_to_cpu(d->rfds[idx].status);
        if ((st & kRfdStatusComplete) == 0u) return false;

        d->rx_head = (idx + 1u) % kRxRingSize;
        const uint32_t len = static_cast<uint32_t>(abi::le16_to_cpu(d->rfds[idx].count) & kRfdCountMask);
        if ((st & kRfdStatusOk) != 0u && len >= 14u && len <= 1518u) {
            *out_frame = d->rfds[idx].data;
            *out_len   = len;
            *out_tok   = idx;
            return true;
        }
        e100_repost_rfd(d, idx);
    }
    return false;
}

void e100_rx_repost(NicDev* self, uint32_t tok) {
    auto* d = reinterpret_cast<NicE100*>(self);
    if (tok >= kRxRingSize) return;
    e100_repost_rfd(d, tok);
}

void e100_ack_irq(NicDev* self) {
    auto* d = reinterpret_cast<NicE100*>(self);
    const uint8_t st_hi = d->r8(kRegScbStatusHi);
    if (st_hi != 0u) d->w8(kRegScbStatusHi, st_hi);
}

} // namespace

NicDev* probe_e100_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo) {
    if (pinfo.mmio_va == 0) return nullptr;

    NicE100& d = g_e100;
    d = NicE100{};
    d.mmio = static_cast<uintptr_t>(pinfo.mmio_va);

    // 1. Issue Software Reset via PORT, wait ~20 us, and mask all interrupts.
    d.w32(kRegPort, kPortSwReset);
    (void)d.r16(kRegScbStatus);
    for (uint32_t i = 0; i < 5000u; ++i) nic_mb();

    d.irq_masked = true;
    d.w16(kRegScbCmd, kScbCmdMask);
    const uint8_t init_ack = d.r8(kRegScbStatusHi);
    if (init_ack != 0u) d.w8(kRegScbStatusHi, init_ack);

    // 2. Read MAC address from 93C46/93C56 EEPROM words 0..2.
    const uint32_t addr_len = e100_eeprom_detect_addr_len(&d);
    for (uint32_t w = 0; w < 3u; ++w) {
        const uint16_t val = e100_eeprom_read_word(&d, w, addr_len);
        d.base.mac[w * 2u]      = static_cast<uint8_t>(val & 0xFFu);
        d.base.mac[w * 2u + 1u] = static_cast<uint8_t>((val >> 8) & 0xFFu);
    }

    bool all_zero = true;
    bool all_ff   = true;
    for (size_t i = 0; i < 6u; ++i) {
        if (d.base.mac[i] != 0x00u) all_zero = false;
        if (d.base.mac[i] != 0xFFu) all_ff   = false;
    }
    if (all_zero || all_ff) {
        static constexpr uint8_t kFallbackMac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
        for (size_t i = 0; i < 6u; ++i) d.base.mac[i] = kFallbackMac[i];
    }

    // 3. Allocate 64 KiB contiguous <4 GiB DMA memory for RFDs, TxCBs, and CmdCB.
    const uintptr_t dma_va = nic_dma_va_base();
    uint64_t dma_pa = 0;
    if (!nic_alloc_dma(ring, dma_va, kDmaSize, &dma_pa) ||
        dma_pa + kDmaSize > 0x100000000ULL) {
        return nullptr;
    }
    d.dma_pa = dma_pa;

    auto* raw = reinterpret_cast<uint8_t*>(dma_va);
    for (size_t i = 0; i < kDmaSize; ++i) raw[i] = 0u;

    d.rfds   = reinterpret_cast<volatile E100Rfd*>(dma_va + kOffRfds);
    d.txcbs  = reinterpret_cast<volatile E100TxCb*>(dma_va + kOffTxCbs);
    d.cmd_cb = reinterpret_cast<volatile E100CmdCb*>(dma_va + kOffCmdCb);

    // 4. Load flat 32-bit physical CU base = 0 and RU base = 0.
    e100_exec_scb_cmd(&d, kScbCucLoadBase, 0u);
    e100_exec_scb_cmd(&d, kScbRucLoadBase, 0u);

    // 5. Submit Configure CB (22-byte Intel 8255x configuration block).
    for (size_t i = 0; i < sizeof(d.cmd_cb->params); ++i) d.cmd_cb->params[i] = 0u;
    d.cmd_cb->params[0]  = 22u;
    d.cmd_cb->params[1]  = 0x08u;
    d.cmd_cb->params[4]  = 0x00u;
    d.cmd_cb->params[5]  = 0x00u;
    d.cmd_cb->params[6]  = 0x32u;
    d.cmd_cb->params[7]  = 0x03u;
    d.cmd_cb->params[8]  = 0x01u; // MII mode
    d.cmd_cb->params[10] = 0x2Eu;
    d.cmd_cb->params[12] = 0x60u;
    d.cmd_cb->params[15] = 0xC8u;
    d.cmd_cb->params[18] = 0xF2u;
    d.cmd_cb->params[19] = 0x80u;
    d.cmd_cb->params[20] = 0x3Fu;
    d.cmd_cb->params[21] = 0x05u;
    if (!e100_submit_cmd_cb(&d, kCbCmdConfigure)) return nullptr;

    // 6. Submit Individual Address (IA) Setup CB with station MAC address.
    for (size_t i = 0; i < sizeof(d.cmd_cb->params); ++i) d.cmd_cb->params[i] = 0u;
    for (size_t i = 0; i < 6u; ++i) d.cmd_cb->params[i] = d.base.mac[i];
    if (!e100_submit_cmd_cb(&d, kCbCmdIaSetup)) return nullptr;

    // 7. Initialize circular Simplified-Mode RFD ring (16) and TxCB ring (8).
    for (uint32_t i = 0; i < kRxRingSize; ++i) {
        const uint32_t next_i = (i + 1u) % kRxRingSize;
        d.rfds[i].status  = 0u;
        d.rfds[i].command = (i == kRxRingSize - 1u)
                          ? abi::cpu_to_le16(static_cast<uint16_t>(kRfdCmdEl | kRfdCmdS))
                          : 0u;
        d.rfds[i].link    = abi::cpu_to_le32(d.rfd_pa(next_i));
        d.rfds[i].rbd     = abi::cpu_to_le32(kSimplifiedMode);
        d.rfds[i].count   = 0u;
        d.rfds[i].size    = abi::cpu_to_le16(kBufStride);
    }
    d.rx_head = 0u;
    d.rx_tail = kRxRingSize - 1u;

    for (uint32_t i = 0; i < kTxRingSize; ++i) {
        const uint32_t next_i = (i + 1u) & (kTxRingSize - 1u);
        d.txcbs[i].status         = abi::cpu_to_le16(kCbStatusComplete);
        d.txcbs[i].command        = 0u;
        d.txcbs[i].link           = abi::cpu_to_le32(d.txcb_pa(next_i));
        d.txcbs[i].tbd_array      = abi::cpu_to_le32(kSimplifiedMode);
        d.txcbs[i].tcb_byte_count = 0u;
        d.txcbs[i].threshold      = kTcbThreshold;
        d.txcbs[i].tbd_number     = 0u;
    }
    d.tx_idx = 0u;
    d.tx_started = false;
    nic_mb();

    // 8. Start Receive Unit at RFD 0.
    e100_exec_scb_cmd(&d, kScbRucStart, d.rfd_pa(0u));

    // 9. Claim PCI IRQ, clear stale status bits, and unmask device interrupts.
    const uint8_t stale = d.r8(kRegScbStatusHi);
    if (stale != 0u) d.w8(kRegScbStatusHi, stale);

    if (pinfo.irq > 0u && pinfo.irq < 32u) {
        if (usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqClaim, pinfo.irq, 0, 0, 0, 102)) == 0) {
            d.base.irq_id = pinfo.irq;
        }
    }
    d.irq_masked = false;
    e100_wait_scb_cmd(&d);
    d.w16(kRegScbCmd, 0x0000u);

    d.base.name            = "e100";
    d.base.tx_frame        = e100_tx_frame;
    d.base.tx_frame_direct = e100_tx_direct;
    d.base.rx_has_pending  = e100_rx_has_pending;
    d.base.rx_pop          = e100_rx_pop;
    d.base.rx_repost       = e100_rx_repost;
    d.base.ack_irq         = e100_ack_irq;
    return &d.base;
}

} // namespace net
