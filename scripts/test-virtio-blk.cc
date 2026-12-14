// SPDX-License-Identifier: GPL-2.0-only
// Host regression test. From the repository root, run
// c++ -std=c++20 -O2 -Iinclude -Iuser -Iblk scripts/test-virtio-blk.cc -o build/test-virtio-blk
// build/test-virtio-blk

#include <cassert>
#include "drivers/blk_drv.h"

// Use the real queue submission code with memory-backed MMIO and a fake
// ring call so device completion is independent of host scheduling.
namespace usr {
int32_t fake_ring_call(abi::IoRing&, const abi::Sqe&);
}
#define ring_call fake_ring_call
#include "drivers/virtio-blk/driver.cc"
#undef ring_call

namespace {
alignas(4096) uint8_t dma[4096];
uint32_t regs[128];
blk::VirtioBlkDev dev;
unsigned irqs, yields, sleeps;
bool stall;

volatile uint16_t& used_idx() {
    return *reinterpret_cast<volatile uint16_t*>(dma + dev.used_off + 2);
}
} // namespace

int32_t usr::fake_ring_call(abi::IoRing&, const abi::Sqe& sqe) {
    switch (static_cast<abi::OpCode>(sqe.opcode)) {
    case abi::OpCode::kIrqWait:
        ++irqs;
        return 1; // Another device keeps asserting the shared line.
    case abi::OpCode::kYield:
        if (++yields == 1 && !stall) {
            dma[dev.buf_off + 0x300] = 0;
            used_idx() = 0xffff;
        }
        return 0;
    case abi::OpCode::kSleep:
        if (++sleeps == 2 && !stall) {
            dma[dev.buf_off + 0x301] = 0;
            used_idx() = 0;
        }
        return 0;
    default:
        assert(false);
        return abi::kErrInval;
    }
}

int main() {
    abi::IoRing ring{};
    dev.ready = true;
    dev.base.irq_id = 11;
    dev.mmio = reinterpret_cast<uintptr_t>(regs);
    dev.dma_va = dev.dma_pa = reinterpret_cast<uintptr_t>(dma);
    dev.avail_idx = 0xfffe;
    used_idx() = dev.avail_idx;
    const blk::DirectReq batch[] = {{false, 1, 4096, 512, 0}, {true, 2, 8192, 512, 1}};

    // The second completion wraps the ring index and arrives after polling.
    assert(blk::vblk_io_direct_batch(&dev.base, ring, batch, 2));
    assert(irqs && yields && sleeps == 2 && dev.avail_idx == 0);

    // Once timed out, never reuse the live chain, even after a late reply.
    stall = true;
    assert(!blk::vblk_io_direct_batch(&dev.base, ring, batch, 1));
    assert(!dev.ready);
    used_idx() = 1;
    assert(!blk::vblk_io_direct_batch(&dev.base, ring, batch, 1));
    assert(dev.avail_idx == 1);
}
