// Network interface controller (NIC) driver interface and probe declarations
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "abi/endian.h"
#include "abi/pci.h"
#include "common/ring_client.h"

namespace net {

struct NicDev {
    const char* name = nullptr;
    uint8_t mac[6]{};
    uint32_t irq_id = 0;
    uint32_t irq_wakeups = 0;
    uint32_t irq_timeouts = 0;
    uint32_t rx_reposted = 0;
    uint32_t rx_overflows = 0;
    uint32_t rx_ring_size = 16;
    bool needs_rx_poll_sleep = false;
    bool irq_wait_broken = false;

    void (*tx_frame)(NicDev* self, abi::IoRing& ring, const uint8_t* frame, size_t len) = nullptr;
    bool (*tx_frame_direct)(NicDev* self, abi::IoRing& ring, uint32_t shm_id, uint32_t shm_off, size_t len) = nullptr;
    bool (*rx_has_pending)(const NicDev* self) = nullptr;
    bool (*rx_pop)(NicDev* self, const volatile uint8_t** frame_out, uint32_t* len_out, uint32_t* token_out) = nullptr;
    void (*rx_repost)(NicDev* self, uint32_t token) = nullptr;
    void (*ack_irq)(NicDev* self) = nullptr;
};

inline uintptr_t nic_dma_va_base() {
#if __SIZEOF_POINTER__ == 8 && !defined(__sparc__)
    return 0x0000001000110000ULL;
#else
    return 0x10110000U;
#endif
}

inline bool nic_alloc_dma(abi::IoRing& ring, uintptr_t va, uint32_t len, uint64_t* pa_out) {
    uint64_t pa = 0;
    abi::Sqe sqe = usr::make_sqe(abi::OpCode::kDmaAlloc, 0, va, len, 0, 101);
    sqe.aux[0] = reinterpret_cast<uintptr_t>(&pa);
    if (usr::ring_call(ring, sqe) != 0 || pa == 0) return false;
    *pa_out = pa;
    return true;
}

inline void nic_mb() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

inline void nic_fast_copy(void* dst, const void* src, size_t n) {
    auto* d = reinterpret_cast<uint8_t*>(dst);
    const auto* s = reinterpret_cast<const uint8_t*>(src);
    if (((reinterpret_cast<uintptr_t>(d) | reinterpret_cast<uintptr_t>(s)) & 7u) == 0u) {
        auto* d64 = reinterpret_cast<uint64_t*>(d);
        const auto* s64 = reinterpret_cast<const uint64_t*>(s);
        size_t w = n >> 3;
        while (w >= 4u) {
            d64[0] = s64[0];
            d64[1] = s64[1];
            d64[2] = s64[2];
            d64[3] = s64[3];
            d64 += 4;
            s64 += 4;
            w -= 4u;
        }
        while (w > 0u) {
            *d64++ = *s64++;
            --w;
        }
        d = reinterpret_cast<uint8_t*>(d64);
        s = reinterpret_cast<const uint8_t*>(s64);
        n &= 7u;
    }
    while (n > 0u) {
        *d++ = *s++;
        --n;
    }
}

inline void nic_wait_rx_irq(NicDev* nic, abi::IoRing& ring) {
    if (!nic || nic->irq_id == 0) return;
    if (nic->rx_has_pending && nic->rx_has_pending(nic)) return;
    if (nic->irq_wait_broken) {
        // IRQ delivery unavailable on this board: bounded yield poll instead of 20 ms timeout stall.
        for (uint32_t i = 0; i < 4096u; ++i) {
            if (nic->rx_has_pending && nic->rx_has_pending(nic)) return;
        }
        usr::ring_call(ring, usr::make_sqe(abi::OpCode::kYield, 0, 0, 0, 0, 109));
        nic_mb();
        return;
    }
    // Bounded 20 ms IRQ wait so missed/shared/masked IRQs can never deadlock net-srv.
    const int32_t r = usr::ring_call(ring, usr::make_sqe(abi::OpCode::kIrqWait, nic->irq_id, 0, 0, 20u, 108));
    if (r > 0) {
        ++nic->irq_wakeups;
    } else if (r == 0) {
        ++nic->irq_timeouts;
        if (nic->irq_wakeups == 0u && nic->irq_timeouts >= 2u) {
            // IRQ line is not delivering wakeups on this board: switch to low-latency poll.
            nic->irq_wait_broken = true;
        }
    }
    if (nic->ack_irq) nic->ack_irq(nic);
    nic_mb();
}

// Per-driver probe entry points (implemented in net/drivers/<name>/driver.cc).
NicDev* probe_ether_ipc(abi::IoRing& ring);
NicDev* probe_virtio_net_mmio(abi::IoRing& ring, uintptr_t mmio_va, uint32_t irq);
NicDev* probe_virtio_net_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
NicDev* probe_e1000_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
NicDev* probe_e100_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
NicDev* probe_pcnet32_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
NicDev* probe_rtl8111_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
NicDev* probe_rtl8139_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
NicDev* probe_3c90x_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
NicDev* probe_via_rhine_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);
NicDev* probe_sungem_pci(abi::IoRing& ring, const abi::PciDevInfo& pinfo);

// Bus-agnostic NIC discovery (BootInfo MMIO + /dev/pci driver table).
NicDev* probe_nic(abi::IoRing& ring);

} // namespace net
