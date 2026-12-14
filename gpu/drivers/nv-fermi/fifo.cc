// NVIDIA GF100 PFIFO: channel setup, GPFIFO push buffer submission and semaphore fences
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "nvf.h"

namespace fb::nvf {
namespace {

constexpr uint32_t kGpEntries = 1024;
constexpr uint64_t kPushBytes = 1ull << 20;
constexpr uint32_t kUserdGpGet = 0x88, kUserdGpPut = 0x8c;
constexpr uint32_t kFenceWords = 5; // two fences always fit in the ring tail kept free by push_reserve

uint32_t userd_rd(Device& d, uint32_t off) { return d.vrd32(d.chan.userd.vram + d.chan.id * 0x1000 + off); }
void userd_wr(Device& d, uint32_t off, uint32_t v) { d.vwr32(d.chan.userd.vram + d.chan.id * 0x1000 + off, v); }

uint32_t fence_value(Device& d) { return d.vrd32(d.chan.fence.vram); }

void pbdma_intr(Device& d, uint32_t i) {
    const Mmio& m = d.mmio;
    const uint32_t base = 0x040000 + i * 0x2000;
    const uint32_t stat = m.rd(base + 0x108) & m.rd(base + 0x10c);
    if (stat & 0x00800000) d.status = "fifo: method on empty subchannel";
    else if (stat & 0x00200000) d.status = "fifo: illegal method";
    else if (stat) d.status = "fifo: pbdma error";
    if (stat & 0xc67fe000) {
        m.mask(0x003004 + d.chan.id * 8, 1, 0);
        m.wr(0x002634, d.chan.id);
    }
    m.wr(base + 0x0c0, 0x80600008);
    m.wr(base + 0x108, stat);
}

} // namespace

bool fifo_init(Device& d) {
    const Mmio& m = d.mmio;
    m.mask(0x200, 0x100, 0);
    m.mask(0x200, 0x100, 0x100);
    (void)m.rd(0x200);

    const uint32_t save = m.rd(0x204);
    m.wr(0x204, 0xffffffff);
    const uint32_t pbdmas = m.rd(0x204);
    m.wr(0x204, save);
    if ((pbdmas & 7) != 7) return d.fail("fifo: unexpected pbdma mask");

    m.wr(0x000204, pbdmas);
    m.wr(0x002204, pbdmas);
    m.wr(0x002208, ~(1u << 0)); // PGRAPH -> PBDMA0
    m.wr(0x00220c, ~(1u << 1));
    m.wr(0x002210, ~(1u << 1));
    m.wr(0x002214, ~(1u << 1));
    m.wr(0x002218, ~(1u << 2));
    m.wr(0x00221c, ~(1u << 1));
    m.mask(0x002a04, 0xbfffffff, 0xbfffffff);
    for (uint32_t i = 0; i < 32; ++i) {
        if (!(pbdmas & (1u << i))) continue;
        m.mask(0x04013c + i * 0x2000, 0x10000100, 0);
        m.wr(0x040108 + i * 0x2000, 0xffffffff);
        m.wr(0x04010c + i * 0x2000, 0xfffffeff);
    }

    Chan& c = d.chan;
    c.userd = d.alloc(d.cpu_heap, kUserdSize);
    if (!c.userd) return d.fail("fifo: no vram for userd");
    d.vfill(c.userd);

    m.mask(0x002200, 1, 1);
    m.wr(0x002254, 0x10000000 | static_cast<uint32_t>(c.userd.vram >> 12)); // BAR1 VA == VRAM
    m.wr(0x002100, 0xffffffff);
    m.wr(0x002140, 0x7fffffff);
    m.wr(0x002628, 1);
    return true;
}

bool chan_init(Device& d) {
    Chan& c = d.chan;
    c.inst = d.alloc(d.gpu_heap, 0x1000);
    c.runlist = d.alloc(d.gpu_heap, 0x1000);
    c.gpfifo = d.alloc(d.cpu_heap, kGpEntries * 8);
    c.push = d.alloc(d.cpu_heap, kPushBytes);
    c.fence = d.alloc(d.cpu_heap, 0x100, 0x100);
    if (!c.inst || !c.runlist || !c.gpfifo || !c.push || !c.fence) return d.fail("fifo: no vram for channel");
    d.vfill(c.inst);
    d.vfill(c.fence);
    c.gp_entries = kGpEntries;
    c.push_words = static_cast<uint32_t>(kPushBytes / 4);

    const uint64_t inst = c.inst.vram, limit = 1ull << 40;
    d.vwr32(inst + 0x200, static_cast<uint32_t>(d.vm_pd.vram));
    d.vwr32(inst + 0x204, static_cast<uint32_t>(d.vm_pd.vram >> 32));
    d.vwr32(inst + 0x208, static_cast<uint32_t>(limit - 1));
    d.vwr32(inst + 0x20c, static_cast<uint32_t>((limit - 1) >> 32));

    // RAMFC (nouveau gf100_chan_ramfc_write); the constants are undocumented.
    const uint64_t userd = c.userd.vram + c.id * 0x1000, gp = c.gpfifo.va();
    struct { uint32_t off, val; } const ramfc[] = {
        {0x08, static_cast<uint32_t>(userd)}, {0x0c, static_cast<uint32_t>(userd >> 32)},
        {0x10, 0x0000face}, {0x30, 0xfffff902},
        {0x48, static_cast<uint32_t>(gp)},
        {0x4c, static_cast<uint32_t>(gp >> 32) | (static_cast<uint32_t>(__builtin_ctz(kGpEntries)) << 16)},
        {0x54, 0x00000002}, {0x84, 0x20400000}, {0x94, 0x30000fff}, {0x9c, 0x00000100},
        {0xa4, 0x1f1f1f1f}, {0xa8, 0x1f1f1f1f}, {0xac, 0x0000001f}, {0xb8, 0xf8000000},
        {0xf8, 0x10003080}, {0xfc, 0x10000010},
    };
    for (const auto& r : ramfc) d.vwr32(inst + r.off, r.val);

    constexpr uint32_t kUserdClear[] = {0x40, 0x44, 0x48, 0x4c, 0x50, 0x58, 0x5c, 0x60, 0x88, 0x8c};
    for (uint32_t off : kUserdClear) userd_wr(d, off, 0);
    vm_flush(d);
    return true;
}

bool chan_start(Device& d) {
    const Mmio& m = d.mmio;
    Chan& c = d.chan;
    m.wr(0x003000 + c.id * 8, 0xc0000000 | static_cast<uint32_t>(c.inst.vram >> 12));
    m.wr(0x003004 + c.id * 8, 0x001f0001);

    d.vwr32(c.runlist.vram + 0, c.id);
    d.vwr32(c.runlist.vram + 4, 0x00000004);
    vm_flush(d);
    m.wr(0x002270, static_cast<uint32_t>(c.runlist.vram >> 12));
    m.wr(0x002274, 0x01f00000 | 1);
    if (!m.wait_eq(0x00227c, 0x00100000, 0, 10000 * kMsec)) return d.fail("fifo: runlist update timeout");
    return true;
}

// Reserve contiguous ring space; on wrap the whole ring is drained first.
volatile uint32_t* push_reserve(Device& d, uint32_t words) {
    Chan& c = d.chan;
    if (words + 2 * kFenceWords > c.push_words) return nullptr;
    if (c.push_put + words + 2 * kFenceWords > c.push_words) {
        if (!fence_wait(d, fence_emit(d))) return nullptr;
        c.push_put = c.push_start = 0;
    }
    return d.cpu32(c.push.vram + c.push_put * 4ull);
}

void push_commit(Device& d, volatile uint32_t* end) {
    Chan& c = d.chan;
    c.push_put = static_cast<uint32_t>((reinterpret_cast<volatile uint8_t*>(end) - d.bar1 - c.push.vram) / 4);
}

void push_kick(Device& d) {
    Chan& c = d.chan;
    if (c.push_put == c.push_start) return;
    const uint32_t next = (c.gp_put + 1) & (c.gp_entries - 1);
    if (!d.mmio.wait(2000 * kMsec, [&] { return userd_rd(d, kUserdGpGet) != next; })) {
        d.fail("fifo: gpfifo full timeout");
        return;
    }
    const uint64_t va = c.push.va() + c.push_start * 4ull;
    const uint32_t len = c.push_put - c.push_start;
    d.vwr32(c.gpfifo.vram + c.gp_put * 8ull, static_cast<uint32_t>(va) & ~3u);
    d.vwr32(c.gpfifo.vram + c.gp_put * 8ull + 4, static_cast<uint32_t>(va >> 32 & 0xff) | len << 10);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    (void)d.vrd32(c.gpfifo.vram + c.gp_put * 8ull);
    c.gp_put = next;
    c.push_start = c.push_put;
    c.seq_kicked = c.seq;
    userd_wr(d, kUserdGpPut, c.gp_put);
}

// Host semaphore release after all prior work (RELEASE_WFI enabled, 16-byte report).
void write_fence(Device& d) {
    Chan& c = d.chan;
    const uint64_t va = c.fence.va();
    const uint32_t words[kFenceWords] = {0x20000000 | 4 << 16 | 0x0010 >> 2, static_cast<uint32_t>(va >> 32) & 0xff,
                                         static_cast<uint32_t>(va), c.seq + 1, 0x00000002};
    for (uint32_t i = 0; i < kFenceWords; ++i) *d.cpu32(c.push.vram + (c.push_put + i) * 4ull) = abi::cpu_to_le32(words[i]);
    c.push_put += kFenceWords;
    ++c.seq;
    push_kick(d);
}

// A fence landing in the reserved tail drains the ring and restarts it at the beginning.
uint32_t fence_emit(Device& d) {
    Chan& c = d.chan;
    if (c.push_put + 2 * kFenceWords > c.push_words) {
        write_fence(d);
        if (!d.mmio.wait(2000 * kMsec, [&] { return fence_done(d, c.seq); })) {
            d.fail("fifo: fence timeout at ring wrap");
            return c.seq;
        }
        c.push_put = c.push_start = 0;
    }
    write_fence(d);
    return c.seq;
}

bool fence_done(Device& d, uint32_t seq) {
    return static_cast<int32_t>(fence_value(d) - seq) >= 0;
}

bool fence_wait(Device& d, uint32_t seq, uint64_t timeout_ns) {
    if (static_cast<int32_t>(seq - d.chan.seq) > 0) (void)fence_emit(d);
    if (static_cast<int32_t>(seq - d.chan.seq_kicked) > 0) push_kick(d);
    if (d.mmio.wait(timeout_ns, [&] { return fence_done(d, seq); })) return true;
    const char* before = d.status;
    fifo_poll_errors(d);
    gr_poll_errors(d);
    if (d.status == before) d.fail("fifo: fence timeout");
    return false;
}

void fifo_poll_errors(Device& d) {
    const Mmio& m = d.mmio;
    const uint32_t stat = m.rd(0x002100);
    if (!stat) return;
    if (stat & 0x10000000) {
        const uint32_t units = m.rd(0x00259c);
        d.fail("fifo: mmu fault");
        m.wr(0x00259c, units);
    }
    if (stat & 0x20000000) {
        const uint32_t mask = m.rd(0x0025a0);
        for (uint32_t i = 0; i < 3; ++i)
            if (mask & (1u << i)) pbdma_intr(d, i);
        m.wr(0x0025a0, mask);
    }
    if (stat & 0x40000000) m.wr(0x002a00, m.rd(0x002a00));
    if (stat & 0x80000000) {
        const uint32_t units = m.rd(0x0025a4);
        for (uint32_t u = 0; u < 32; ++u)
            if (units & (1u << u)) m.wr(0x0025a8 + u * 4, m.rd(0x0025a8 + u * 4));
    }
    if (stat & 0x00000100) d.fail("fifo: sched error");
    m.wr(0x002100, stat & ~0x30000000u);
}

} // namespace fb::nvf
