// GFXHUB registers, non-contiguous DMA pages and failure behaviour without a card.
// SPDX-License-Identifier: GPL-2.0-only
#include "host_alloc.h"
#include "core/shader/ir.h"
#include "core/util/range_heap.h"
#include "drivers/amd-rdna/rdna_device.h"
#include "drivers/common/host_bindings.h"
#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
alignas(4096) uint8_t ram[16384], vram[1 << 20];
uint32_t mmio[65536];
bool kept, pinned, corrupt;
unsigned copies;
}

namespace usr {
int32_t mock_call(abi::IoRing&, const abi::Sqe& q) {
    switch (static_cast<abi::OpCode>(q.opcode)) {
    case abi::OpCode::kDevMap:
        if (q.op_flags == abi::kDevMapPciDmaKeep) kept = q.aux[1];
        else assert(q.op_flags == abi::kDevMapPciDmaOn && kept);
        break;
    case abi::OpCode::kShmCreate: return 7;
    case abi::OpCode::kShmMap: *reinterpret_cast<uint64_t*>(q.aux[0]) = reinterpret_cast<uintptr_t>(ram); break;
    case abi::OpCode::kDmaAlloc:
        assert(kept && q.len == sizeof(ram));
        pinned = true;
        for (unsigned i = 0; i < 4; ++i) reinterpret_cast<uint64_t*>(q.aux[0])[i] = 0x100000000ull + i * 8192;
        break;
    case abi::OpCode::kShmUnmap: pinned = false; break;
    default: assert(false);
    }
    return 0;
}
}
#define ring_call mock_call
#include "drivers/amd-rdna/rdna_gart.cc"
#undef ring_call

namespace fb::rdna {
bool Device::wait(uint32_t reg, uint32_t mask, uint32_t value, uint32_t) const {
    return (read(reg) & mask) == value;
}
bool gfx_ring_submit(Device&, GfxRing&, const uint32_t* pm4, uint32_t n) {
    assert(n == 2 && pm4[0] == 0xc0001000u && !pm4[1]);
    return true;
}
bool gfx_ring_wait_idle(Device&, GfxRing&) { return true; }

void late_allocations() {
    constexpr uint32_t mib = 1u << 20;
    Device d{};
    d.gart.supported = true;
    d.bytes = 128 * mib;
    d.floor = 8 * mib;
    static gpu::RangeHeap heap;
    assert(heap.init(d.floor, d.bytes - d.floor));
    d.base.vram_take = [](FbDev*, uint64_t n, uint64_t align, uint64_t& off) {
        return (off = heap.alloc(n, align)) != 0;
    };
    assert(heap.alloc(119 * mib) == d.floor);
    const auto table = heap.alloc(Gart::reserved);
    assert(table == 127 * mib);
    assert(!d.alloc(4 * mib, 256)); // the old downward allocator overlapped the table
    heap.release(d.floor, 119 * mib);
    const auto gs = d.alloc(4 * mib, 256);
    const auto tess = d.alloc(640 * 1024, 4096);
    assert(gs == d.floor && tess == gs + 4 * mib && tess + 640 * 1024 <= table);
    heap.reset();
}

void test() {
    late_allocations();
    Device d{};
    abi::IoRing ring{};
    d.ring = &ring;
    d.mmio = reinterpret_cast<uintptr_t>(mmio);
    d.vram = reinterpret_cast<uintptr_t>(vram);
    d.mc = 0x8000000000ull;
    d.physical = 0x100000000ull;
    auto& b = d.base;
    b.pixels = reinterpret_cast<volatile uint32_t*>(vram + 4096);
    b.vram_bytes = sizeof(vram) - 4096;
    b.high_end = (8ull << 30) - 4096;
    b.sys_limit = 1ull << 30;
    b.pipe_draw = [](FbDev*, gpu::pipe::State&, const gpu::pipe::Draw&) { return true; };
    b.hw_fence = [](FbDev*) -> uint64_t { return 1; };
    b.hw_fence_passed = [](FbDev*, uint64_t) { return true; };
    b.vram_take = [](FbDev*, uint64_t n, uint64_t align, uint64_t& off) {
        assert(n == Gart::reserved && align == 4096);
        off = 8192;
        return true;
    };
    b.vram_give = [](FbDev*, uint64_t off, uint64_t) { assert(off == 8192); };
    b.hw_copy_area = [](FbDev* self, const Area& dst, const Area& src, uint32_t w, uint32_t h, uint32_t bytes) {
        auto& g = reinterpret_cast<Device*>(self)->gart;
        assert(kept && pinned && !self->hw_sys_map && h == 1 && w * bytes == 8192);
        assert(g.pt[3] == (0x100006000ull | kFlags));
        ++copies;
        if (!corrupt) memcpy(g.host(dst.off, 8192), g.host(src.off, 8192), 8192);
        return true;
    };
    d.gfx.ready = d.queue.ready = true;
    d.write(d.regs.fb_top, 0x81ff);
    d.write(d.regs.cp(kAck), 1);
    d.write(d.regs.cp(kL1), 0x4200);
    assert(!gart_enable(d));
    auto& g = d.gart;
    g.supported = true;
    d.write(d.regs.context0, 1);
    assert(!gart_enable(d));
    d.write(d.regs.context0, 0);
    corrupt = true;
    assert(!gart_enable(d) && !kept && !pinned && !b.hw_sys_map && !d.read(d.regs.context0));
    corrupt = false;
    assert(gart_enable(d) && gart_enable(d) && copies == 3 && kept && !pinned && g.maps.empty());
    assert(b.sys_limit == Gart::bytes && g.first == b.high_end);
    assert(d.read(d.regs.cp(kBase)) == 0x3001 && d.read(d.regs.cp(kBase+1)) == 1);
    assert(d.read(d.regs.cp(kStart)) == 0 && d.read(d.regs.cp(kEnd)) == 0x101ff);
    assert((d.read(d.regs.cp(kL1)) & 0x3879u) == 0x59u);
    assert(g.pt[-512] == ((0x100003000ull + Gart::reserved - Gart::page) | 0x61) && !g.pt[-511]);
    assert(b.hw_rest && b.hw_rest(&b));
    assert(d.read(d.regs.cp(kReq)) == 0xf80001);
    uint64_t bus[] = {0x200000000ull, 1}, a = 0, c = 0;
    assert(!map(&b, bus, 2, 8192, ram, a) && !g.pt[0] && !a);
    bus[1] = Gart::limit - 4096;
    assert(!map(&b, bus, 2, 8192, ram, a));
    assert(!map(&b, bus, 1, 2048, ram, a));
    assert(!map(&b, bus, UINT32_MAX, 4096, ram, a));
    assert(map(&b, bus, 1, 8192, ram, a) && a == g.first);
    assert(d.buffer_address(a + 8) == Gart::client_va + 8);
    assert(g.pt[1] == (0x200001000ull | 0x67u));
    assert(map(&b, bus+1, 1, 4096, ram+8192, c) && c == a+8192);
    assert(d.gpu_range(a, 8192) && !d.gpu_range(a, 8193) && !d.gpu_range(c, UINT64_MAX));
    assert(host_address(d, c+32) == reinterpret_cast<uintptr_t>(ram+8224));
    b.sys_used = 12288;
    gpu::pipe::State st{};
    st.vb[1].mem = {a+8, 100};
    st.color[0].mem = {128, 256};
    st.ncolor = 1;
    // Old bindings from an inactive stage may refer to an unmapped buffer.
    namespace P = gpu::pipe;
    for (uint32_t s = P::kStageGs; s <= P::kStageTes; ++s) st.cb[s][0].mem = {c+4096, 16};
    HostBindings host;
    assert(host.resolve(b, st) && host.copy->vb[1].mem.vram == reinterpret_cast<uintptr_t>(ram+8));
    assert(host.copy->color[0].mem.vram == d.vram+4224 && st.vb[1].mem.vram == a+8);
    // Only the GPU uses the fragment texture and render target in a hybrid draw.
    const uint64_t high = b.high_end - 4096;
    st.tex[1][0].tex.mem = {high, 4096};
    HostBindings full, geometry;
    assert(!full.resolve(b, st));
    st.color[0].mem = {high, 4096};
    assert(geometry.resolve_geometry(b, st));
    assert(geometry.copy->vb[1].mem.vram == reinterpret_cast<uintptr_t>(ram+8));
    assert(geometry.copy->tex[1][0].tex.mem.vram == high && geometry.copy->color[0].mem.vram == high);
    st.tex[0][0].tex.mem = {high, 4096};
    HostBindings vertex;
    assert(!vertex.resolve_geometry(b, st));
    st.tex[0][0].tex.mem = st.tex[1][0].tex.mem = {};
    st.color[0].mem = {128, 256};
    gpu::shader::Module module;
    st.gs_ir = &module;
    HostBindings gs;
    assert(!gs.resolve(b, st));
    st.gs_ir = nullptr;
    st.tes_ir = &module;
    HostBindings tess;
    assert(!tess.resolve(b, st));
    unmap(&b, a);
    assert(!g.host(a, 1) && !g.pt[0] && !g.pt[1] && g.pt[2]);
    assert(map(&b, bus, 1, 4096, ram, a) && a == g.first && g.maps[1].off == c);
    unmap(&b, a);
    unmap(&b, c);
    gart_stop(d);
    assert(!kept && !g.active && !d.read(d.regs.context0) && d.read(d.regs.cp(kL1)) == 0x4200);
    g.active = true;
    assert(map(&b, bus, 1, 4096, ram, a));
    d.write(d.regs.cp(kAck), 0);
    unmap(&b, a);
    assert(b.hw_lost && !g.pt[0] && g.maps.size() == 1 && !map(&b, bus, 1, 4096, ram, c));
}
}
int main() {
    fb::rdna::test();
    puts("RDNA GART tests passed");
}
