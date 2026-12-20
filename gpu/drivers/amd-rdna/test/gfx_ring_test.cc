// Host CP packet and ring lifecycle checks. Link against rdna_gfx_ring.cc.
// SPDX-License-Identifier: GPL-2.0-only
#include "host_alloc.h"
#include "abi/endian.h"
#include "drivers/amd-rdna/rdna_device.h"
#include "drivers/amd-rdna/rdna_gfx_ring.h"
#include <cassert>
#include <cstdio>

namespace fb::rdna {
namespace {
alignas(4096) uint32_t vram[3 * 1024 * 1024 / 4];
uint32_t mmio[0x10000], commands[kGfxMaxDwords];
uint64_t consumed, bells[256];
uint32_t count, waits;
bool stalled, writing, single_step;

// Per generation: CP register map, RB0_CNTL and the reference FNV-1a over
// the clear-state preamble built from AMD's clearstate_gfx10/11.h extents.
struct Gen {
    Isa isa;
    Regs regs;
    uint32_t control, words, hash;
    bool set_base;
    // Absolute MMIO dword offsets of the queue state: RB0 or gfx HQD.
    uint32_t base, base_hi, cntl, active, report, rptr;
};
const Gen* gen;

uint32_t ring_dwords(const Device& d) {
    const uint32_t ctrl = d.read(gen->cntl);
    assert(ctrl == gen->control);
    return 2u << (ctrl & 31);
}

void consume(const Device& d) {
    auto addr = [&](uint32_t reg) { return d.read(reg) | (uint64_t{d.read(reg + 1)} << 32); };
    const bool gfx11 = gen->isa == Isa::kGfx11;
    const uint32_t bytes = ring_dwords(d) * 4;
    const uint64_t published = gfx11 ? abi::le64_to_cpu(bells[0x8b]) : addr(0x3054);
    // Under pressure retire one short batch per poll, leaving the tail live.
    const uint64_t end = single_step ? consumed + 256 : published;
    assert(end <= published);
    assert(end > consumed && end - consumed < bytes / 4 && !(end & 255));
    const uint64_t ring = (d.read(gen->base) | (uint64_t{d.read(gen->base_hi)} << 32)) << 8;
    assert(ring == d.mc + sizeof(vram) - bytes - 8192);
    const Regs& r = gen->regs;
    assert(d.read(gen->active) == 1 && !(d.read(r.me_cntl) & r.me_halt));
    assert(addr(gen->report) == ring + bytes && addr(0x30eb) == ring + bytes + 128);
    assert(addr(r.csib) == ring + bytes + 4096 && d.read(r.csib + 2) == gen->words);
    assert(!d.read(0x3051) && d.read(0x30ae) == 7 && d.read(0x304b) == 1);
    if (gfx11) {
        // Doorbell at GFX_RING0, the MQD image mirrors the HQD registers.
        assert(d.read(0x30ed) == (0x458u | 1u << 30) && d.read(0x305a) == 0x458 && d.read(0x305b) == 0xffc);
        assert(!addr(0x3054) && !d.read(0x31a0) && addr(0x30de) == ring + 67584);
        assert(d.read(0x30fa) == 0x100 && d.read(0x30e5) == 0xa01 && !addr(0x30f1));
        const uint32_t* mqd = vram + (ring + 67584 - d.mc) / 4 + 128;
        for (uint32_t i = 0; i <= 0x1c; ++i) assert(abi::le32_to_cpu(mqd[i]) == d.read(0x30de + i) || i == 0x0a || i == 0x13);
    } else {
        assert(!d.read(0x30ed));
    }
    auto* p = vram + (ring - d.mc) / 4;
    auto take = [&] {
        assert(consumed < end);
        return abi::le32_to_cpu(p[consumed++ & (bytes / 4 - 1)]);
    };
    if (!consumed) {
        // Clear-state register extents and PM4 preamble, zero tile steering.
        uint32_t hash = 2166136261u;
        for (unsigned i = 0; i < gen->words; ++i) {
            const auto word = take();
            assert(word == abi::le32_to_cpu(p[(bytes + 4096) / 4 + i]));
            hash = (hash ^ word) * 16777619u;
        }
        assert(hash == gen->hash);
        if (gen->set_base) assert(take() == 0xc0021100 && take() == 3 && take() == 0x8000 && take() == 0x8000);
    } else {
        if (abi::le32_to_cpu(p[consumed & (bytes / 4 - 1)]) == 0xc0053c00) {
            const uint32_t seq = static_cast<uint32_t>(consumed);
            assert(take() == 0xc0053c00 && take() == 0x13); // WAIT_REG_MEM
            uint64_t at = take();
            at |= uint64_t{take()} << 32;
            assert(at == ring + bytes + 256 && take() == seq && take() == ~0u && take() == 4);
        }
        assert(take() == 0xc0065800);
        consumed += 6;
        assert(take() == 0xc3b1);
        assert(take() == 0xc0004200 && take() == 0);
        if (!writing) assert(take() == 0xc0001200 && take() == 0);
        for (uint32_t i = 0; i < count; ++i) assert(take() == commands[i]);
    }
    if (consumed + 8 != end) {
        const uint32_t nop = take();
        assert((nop & 0xc000ffff) == 0xc0001000);
        consumed += ((nop >> 16) & 0x3fff) + 1;
    }
    assert(consumed + 8 == end && take() == 0xc0064900);
    assert(take() == 0x0670f514 && take() == (1u << 29));
    uint64_t fence = take();
    fence |= uint64_t{take()} << 32;
    assert(fence == ring + bytes + 256);
    assert(take() == static_cast<uint32_t>(end) && take() == 0 && take() == 0 && consumed == end);
    vram[(fence - d.mc) / 4] = abi::cpu_to_le32(static_cast<uint32_t>(end));
    d.write(gen->rptr, static_cast<uint32_t>(end) & (bytes / 4 - 1));
}

void pressure(Device& d, GfxRing& r) {
    const uint32_t size = ring_dwords(d);
    const DrawBatch batch{100, 200, 256, 64, 64, 1};
    auto& fence = vram[r.offset / 4 + size + 256 / 4];
    count = 2;
    commands[0] = 0xc0001000;
    commands[1] = 0;
    // The first released fence will be zero after the low word wraps.
    const uint64_t start = (1ull << 32) - 256;
    consumed = r.done_wptr = r.wptr = start;
    fence = abi::cpu_to_le32(static_cast<uint32_t>(start));
    single_step = true;
    auto push = [&] {
        assert(gfx_ring_submit_async(d, r, commands, count, true, &batch));
        gfx_ring_flush(d, r);
    };
    push();
    r.track(128, 64);
    r.track(256, 64);
    for (unsigned i = 1; i < size / 256 - 1; ++i) push();
    r.track(192, 64); // adjacent but independently retired
    r.track(300, 4);  // still using part of the first batch
    assert(consumed == start && r.wptr - consumed == size - 256);
    r.track(4096, 64); // newest draw still owns its descriptors
    push();
    assert(consumed == start + 256 && r.done_wptr == consumed);
    assert(!r.overlaps(128, 64) && r.overlaps(192, 64) && r.overlaps(300, 4));
    assert(r.wptr == start + size && r.space_waits == 1 && !r.ring_drains);
    assert(r.overlaps(4096, 64) && !r.overlaps(320, 4096 - 320));
    // A stale fence, a future fence and a non-boundary sample cannot
    // authorize overwriting unconsumed packets, even across wrap.
    const uint32_t bad[] = {-256u, size, 128u};
    for (uint32_t delta : bad) {
        fence = abi::cpu_to_le32(static_cast<uint32_t>(consumed) + delta);
        const uint64_t before = consumed;
        push();
        assert(consumed == before + 256 && r.done_wptr == consumed && r.overlaps(4096, 64));
    }
    // Already completed work is reclaimable without waiting. Unknown
    // references, like explicit ranges, survive until the last fence.
    r.untracked_end = r.wptr;
    consume(d);
    push();
    assert(r.done_wptr == consumed && r.space_waits == 4 && !r.ring_drains && r.untracked_end);
    assert(gfx_ring_wait_idle(d, r) && consumed == r.wptr && !r.overlaps(0, 8192));
    single_step = false;
}

void test(const Gen& g) {
    gen = &g;
    consumed = 0, waits = 0, stalled = false;
    for (auto& v : vram) v = 0;
    for (auto& v : mmio) v = 0;
    const Regs& rg = g.regs;
    const uint32_t grbm = rg.grbm_gfx_cntl, me = rg.me_cntl, mec = rg.mec_cntl, csib = rg.csib + 2;
    Device d{};
    d.isa = g.isa;
    d.regs = g.regs;
    d.vram = reinterpret_cast<uintptr_t>(vram);
    d.mmio = reinterpret_cast<uintptr_t>(mmio);
    // Read live until attachment, including when the cached value is zero.
    mmio[rg.gb_addr_config] = 1;
    assert(d.read(rg.gb_addr_config) == 1);
    mmio[rg.gb_addr_config] = 0;
    d.cache_addr_config();
    mmio[rg.gb_addr_config] = 2;
    assert(d.read(rg.gb_addr_config) == 0);
    d.cache_addr_config();
    assert(d.read(rg.gb_addr_config) == 2);
    d.mc = 0x123400000000ull;
    d.floor = 4096;
    for (auto& b : bells) b = 0;
    d.doorbell = reinterpret_cast<uintptr_t>(bells);
    d.doorbell_bytes = sizeof(bells);
    d.bytes = sizeof(vram);
    d.write(grbm, 4); // keep the MEC selected outside the ring
    d.write(mec, 0x1234);
    GfxRing r;
    assert(!gfx_ring_init(d, r)); // ME active
    d.write(me, 0x15000000);
    d.write(0x31a1, 1);
    assert(!gfx_ring_init(d, r)); // foreign pipe 1
    d.write(0x31a1, 0);
    d.write(g.active, 1);
    assert(!gfx_ring_init(d, r)); // foreign pipe 0
    d.write(g.active, 0);
    d.write(csib, g.words);
    assert(!gfx_ring_init(d, r)); // foreign RLC IB
    d.write(csib, 0);
    d.isa = Isa::kGfx101;
    assert(!gfx_ring_init(d, r) && d.bytes == sizeof(vram) && d.read(grbm) == 4);
    d.isa = g.isa;
    assert(gfx_ring_init(d, r) && r.ready && r.wptr == 1024);
    assert(!gfx_ring_init(d, r));
    assert(!gfx_ring_submit(d, r, nullptr, 1) && !gfx_ring_submit(d, r, commands, 0));
    assert(!gfx_ring_submit(d, r, commands, kGfxMaxDwords + 1));
    for (unsigned i = 0; i < 200; ++i) {
        count = i == 0 ? 235 : i == 1 ? 236 : i == 2 ? kGfxMaxDwords : i * 71 % kGfxMaxDwords + 2;
        commands[0] = 0xc0001000 | ((count - 2) << 16);
        for (unsigned j = 1; j < count; ++j) commands[j] = i * 256 + j;
        assert(gfx_ring_submit(d, r, commands, count) && r.wptr == consumed);
    }
    if (g.isa == Isa::kGfx103) {
        d.base.pixels = vram + 256;
        d.base.vram_bytes = 4096;
        const uint8_t data[] = {1, 2, 3, 4, 5, 6, 7, 8};
        assert(!gfx_ring_write(d, r, 4092, data, 8));
        assert(!gfx_ring_write(d, r, 1, data, 8));
        assert(!gfx_ring_write(d, r, 0, data, 3));
        writing = true;
        count = 6;
        commands[0] = 0xc0043700;
        commands[1] = 0x100500;
        commands[2] = 1024 + 4096 - 8;
        commands[3] = 0x1234;
        commands[4] = 0x04030201;
        commands[5] = 0x08070605;
        assert(gfx_ring_write(d, r, 4088, data, 8) && r.overlaps(4095, 1));
        assert(!r.overlaps(0, 4088) && r.queued_writes == 1);
        assert(r.pending_writes && r.wptr == consumed);
        for (unsigned i = 0; i < 6; ++i) commands[6 + i] = commands[i];
        commands[8] -= 8;
        count = 12;
        assert(gfx_ring_write(d, r, 4080, data, 8) && r.overlaps(4080, 8));
        assert(r.pending_writes && r.wptr == consumed);
        // Consume the writes and draw under one release. Check that cache
        // invalidation is on the ME and that index fetch waits for the ME.
        DrawBatch batch{100, 200, 256, 64, 64, 1};
        const uint32_t nop[] = {0xc0001000, 0};
        assert(gfx_ring_submit_async(d, r, nop, 2, true, &batch));
        assert(!r.pending_writes && r.write_batches == 1 && r.queued_writes == 2);
        assert(r.wptr == consumed && r.pending_end > r.wptr && r.joined_writes == 1);
        const uint32_t acquire_draw[] = {0xc0065800, 1u << 31, ~0u, 0xffffff, 0, 0, 10, 0xc3b1,
                                         0xc0004200, 0, 0xc0001200, 0, nop[0], nop[1]};
        for (uint32_t dw : acquire_draw) commands[count++] = dw;
        assert(gfx_ring_wait_idle(d, r) && !r.overlaps(4095, 1));
        // A stand-alone flush still publishes writes without a draw.
        count = 6;
        assert(gfx_ring_write(d, r, 4088, data, 8));
        assert(gfx_ring_wait_idle(d, r) && !r.pending_writes && r.write_batches == 2);
        assert(r.joined_writes == 1 && r.draw_batches == 1);
        writing = false;
        count = 6;
        commands[0] = commands[4] = 0xc0001000;
        commands[2] = 0xc0001200; // Second draw's CLEAR_STATE
        commands[1] = commands[3] = commands[5] = 0;
        assert(gfx_ring_submit_async(d, r, commands, 2, true, &batch));
        r.track(100, 64);
        r.track(164, 16);
        assert(!r.overlaps(0, 100) && !r.overlaps(180, 1));
        assert(r.overlaps(99, 2) && r.overlaps(179, 1));
        assert(gfx_ring_submit_async(d, r, commands + 4, 2, true, &batch));
        assert(r.pending_end && r.wptr == consumed);
        for (unsigned i = 0; i < sizeof r.busy / sizeof r.busy[0]; ++i) r.track(256 + 2 * i, 1);
        assert(r.overlaps(0, 1)); // Table full, wait even for unrelated writes.
        assert(gfx_ring_wait_idle(d, r) && r.wptr == consumed);
        assert(!r.pending_end && !r.overlaps(100, 64) && r.draw_batches == 2);
        // Point lists can batch together. Changing primitive class on the
        // same targets releases them before the following triangles.
        DrawBatch shader = batch;
        shader.pixel_shader = 0x10000;
        assert(!(shader == batch));
        DrawBatch points = batch;
        points.points = true;
        const uint64_t start = consumed;
        assert(gfx_ring_submit_async(d, r, nop, 2, true, &points));
        assert(gfx_ring_submit_async(d, r, nop, 2, true, &points));
        assert(r.wptr == start && r.pending_end);
        assert(gfx_ring_submit_async(d, r, nop, 2, true, &batch));
        assert(consumed == start && r.wptr == start + 256 && r.pending_end > r.wptr);
        single_step = true;
        consume(d);
        count = 2;
        assert(gfx_ring_wait_idle(d, r) && consumed == start + 512);
        single_step = false;
        // A wait on a flip must preserve even unpublished writes.
        count = 2;
        commands[0] = 0xc0001000;
        commands[1] = 0;
        assert(gfx_ring_submit_async(d, r, commands, 2, true, &batch));
        r.track(100, 4);
        gfx_ring_flush(d, r);
        assert(gfx_ring_write(d, r, 4088, data, 8));
        assert(gfx_ring_wait(d, r, r.fence_seq));
        assert(!r.overlaps(100, 4) && r.overlaps(4088, 8));
        writing = true;
        count = 6;
        commands[0] = 0xc0043700;
        commands[1] = 0x100500;
        commands[2] = 1024 + 4096 - 8;
        commands[3] = 0x1234;
        commands[4] = 0x04030201;
        commands[5] = 0x08070605;
        assert(gfx_ring_wait_idle(d, r) && !r.overlaps(4088, 8));
        writing = false;
        // An odd-sized DMA copy touches only the destination. Its source
        // comes from the driver's fenced frame arena.
        writing = true;
        count = 7;
        commands[0] = 0xc0055000;
        commands[1] = 1u << 31;
        commands[2] = 8192;
        commands[3] = 0x1234;
        commands[4] = 1024 + 4093;
        commands[5] = 0x1234;
        commands[6] = 3;
        assert(!gfx_ring_upload(d, r, 4094, d.mc + 8192, 3));
        assert(!gfx_ring_upload(d, r, 0, d.mc + 8192, 0));
        assert(gfx_ring_upload(d, r, 4093, d.mc + 8192, 3));
        assert(!r.overlaps(0, 4093) && r.overlaps(4095, 1));
        assert(gfx_ring_wait_idle(d, r) && !r.overlaps(4093, 3));
        // The GPU-only window starts past a private hole, and can extend
        // beyond 4 GiB. Never wrap the upper address word back into BAR0.
        d.base.high_start = 256ull << 20;
        d.base.high_end = 8ull << 30;
        const uint64_t high = (1ull << 32) + 4093;
        assert(!gfx_ring_upload(d, r, d.base.high_start - 1, d.mc + 8192, 2));
        assert(!gfx_ring_download(d, r, d.base.high_end - 1, d.mc + 8192, 2));
        assert(!gfx_ring_upload(d, r, UINT64_MAX, d.mc + 8192, 2));
        commands[5] = 0x1235;
        assert(gfx_ring_upload(d, r, high, d.mc + 8192, 3));
        assert(r.overlaps(high, 3) && !r.overlaps(4093, 3));
        assert(gfx_ring_wait_idle(d, r));
        commands[2] = 1024 + 4093;
        commands[3] = 0x1235;
        commands[4] = 8192;
        commands[5] = 0x1234;
        assert(gfx_ring_download(d, r, high, d.mc + 8192, 3));
        assert(!r.overlaps(high, 3));
        commands[1] = (1u << 31) | (2u << 29);
        commands[2] = commands[3] = 0;
        commands[4] = 1024 + 4093;
        commands[5] = 0x1235;
        commands[6] = kGfxClearBytes;
        assert(!gfx_ring_upload(d, r, high, d.mc + 8192, kGfxClearBytes));
        assert(gfx_ring_upload(d, r, high, 0, kGfxClearBytes, true));
        assert(gfx_ring_wait_idle(d, r));
        count = 6;
        commands[0] = 0xc0043700;
        commands[1] = 0x100500;
        commands[2] = 1024 + 4096;
        commands[3] = 0x1235;
        commands[4] = 0x04030201;
        commands[5] = 0x08070605;
        assert(!gfx_ring_write(d, r, d.base.high_end - 4, data, 8));
        assert(gfx_ring_write(d, r, high + 3, data, 8) && r.pending_writes);
        assert(gfx_ring_wait_idle(d, r));
        writing = false;
        pressure(d, r);
    }
    consumed = r.wptr = r.done_wptr = (1ull << 32) - 256;
    count = 2;
    commands[0] = 0xc0001000;
    assert(gfx_ring_submit(d, r, commands, count) && consumed == (1ull << 32));
    gfx_ring_stop(d, r);
    assert(!r.ready && d.read(me) == 0x15000000 && !d.read(g.active) && !d.read(csib));
    assert(d.read(grbm) == 4 && d.read(mec) == 0x1234);
    // A new service can restore an empty matching ring, never a live one.
    r = {};
    d.bytes = sizeof(vram);
    d.write(g.active, 1);
    d.write(g.rptr, 64);
    assert(!gfx_ring_init(d, r));
    d.write(g.rptr, 0);
    consumed = 0;
    assert(gfx_ring_init(d, r));
    stalled = true;
    if (g.isa == Isa::kGfx103) {
        // Never reclaim on RPTR progress alone. A stuck release must
        // halt the ring before the pending commands are overwritten.
        const uint32_t size = ring_dwords(d);
        for (unsigned i = 0; i < size / 256 - 1; ++i) assert(gfx_ring_submit_async(d, r, commands, count));
        const uint64_t published = r.wptr;
        d.write(g.rptr, static_cast<uint32_t>(published) & (size - 1));
        assert(!gfx_ring_submit_async(d, r, commands, count));
        assert(!r.ready && r.done_wptr == 1024 && r.wptr == published && r.space_waits == 1);
    } else {
        assert(!gfx_ring_submit(d, r, commands, count) && !r.ready && r.rptr == 1024);
    }
    assert(!gfx_ring_submit(d, r, commands, count) && !gfx_ring_init(d, r));
    assert(d.read(me) == 0x15000000 && d.read(grbm) == 4 && d.read(mec) == 0x1234);
    // The CP may consume all command words and stall at EOP. An empty
    // ring is insufficient evidence of completion for a new server.
    d.write(g.rptr, g.isa == Isa::kGfx11 ? static_cast<uint32_t>(abi::le64_to_cpu(bells[0x8b])) : d.read(0x3054));
    d.bytes = sizeof(vram);
    GfxRing replacement;
    assert(!gfx_ring_init(d, replacement) && d.bytes == sizeof(vram));
    assert(waits == 2);
}
} // namespace

void Device::delay(uint32_t us) const {
    if (us == 10 && !stalled) consume(*this);
}

bool Device::wait(uint32_t reg, uint32_t mask, uint32_t value, uint32_t timeout) const {
    assert(reg == 0x21a0 && timeout);
    if (!(read(gen->regs.me_cntl) & gen->regs.me_halt)) return true; // GFX11 unhalt, CP idle
    assert(read(gen->regs.me_cntl) == 0x15000000);
    ++waits;
    return (read(reg) & mask) == value;
}
} // namespace fb::rdna

int main() {
    using namespace fb::rdna;
    test({Isa::kGfx103, gc103_regs(), 0x1012, 949, 0xa01d4f52, true, 0x3040, 0x30b1, 0x3041, 0x31a0, 0x3043, 0x21c0});
    test({Isa::kGfx11, gc11_regs(0x1260, 0xa000, 0x14, 0xd20, 0x10400, 0x16000), 0x20000b0d, 960, 0x914d9892,
          false, 0x30e6, 0x30e7, 0x30ef, 0x30e0, 0x30e9, 0x30e8});
    std::puts("RDNA graphics ring tests passed");
}
