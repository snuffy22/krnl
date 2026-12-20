// Host checks for dispatch staging, aliasing and linear 2D boundaries.
// SPDX-License-Identifier: GPL-2.0-only
#include "host_alloc.h"
#include "core/shader/simple_fragment.h"
#include "drivers/amd-rdna/rdna_pipe.cc"
#include "drivers/amd-rdna/rdna_vertex.h"
#include "drivers/common/wc_read.h"

#include <cassert>
#include <cstdio>

namespace fb::rdna {

static void feedback() {
    using namespace gpu::shader;
    using M = abi::PipePrim;
    const uint32_t v[] = {0, 1, 2, 3};
    gpu::Vec<uint32_t> ids;
    assert(stream::assemble(ids, v, 4, M::kTriangleStrip, false));
    assert(stream::assemble(ids, v, 3, M::kTriangleStrip, false));
    assert(stream::assemble(ids, v, 3, M::kLineLoop, false));
    const uint32_t expected[] = {0,1,2, 2,1,3, 0,1,2, 0,1, 1,2, 2,0};
    assert(ids.size() == sizeof(expected) / sizeof(*expected));
    for (uint32_t i = 0; i < ids.size(); ++i) assert(ids[i] == abi::cpu_to_le32(expected[i]));

    P::State st{};
    P::StreamDecl decl{Sem::kGeneric, 0, 0, 1, 0, 0};
    st.so.decl = &decl;
    st.so.nbuf = st.so.ndecl = 1;
    st.so.buf[0].stride = 4;
    Module vs, gs;
    st.vs_ir = &vs;
    vs.stage = Stage::kVertex;
    vs.emit(Op::kMov, odst(vs.output(Sem::kGeneric)), isrc(vs.input(Sem::kVertexId), swz_rep(0)));
    auto check = [&](uint32_t expected_count) {
        Module ir;
        uint32_t emits = 0;
        ComputeShader cs;
        assert(stream::lower(st, ir, emits) == (expected_count != 0));
        if (expected_count) assert(emits == expected_count && compile_compute(Isa::kGfx103, ir, cs));
    };
    check(1);
    decl.stream = 1;
    check(0);
    decl.stream = 0;
    st.gs_ir = &gs;
    gs.stage = Stage::kGeometry;
    gs.gs_max_vertices = 3;
    const auto out = odst(gs.output(Sem::kGeneric));
    const auto in = isrc(gs.input(Sem::kGeneric));
    for (int i = 0; i < 2; ++i) {
        gs.emit(Op::kMov, out, in);
        gs.emit(Op::kEmit);
    }
    check(2);
    gs.emit(Op::kIf, {}, in);
    gs.emit(Op::kEmit);
    gs.emit(Op::kEndIf);
    check(0);
    // Conditional emission is supported by the ordered single-lane path.
    Module serial;
    uint32_t emits;
    ComputeShader cs;
    assert(stream::lower(st, serial, emits, true) && serial.local_size[0] == 1);
    assert(compile_compute(Isa::kGfx103, serial, cs));
}

static void capture_registers() {
    using namespace gpu::shader;
    P::State st{};
    P::StreamDecl decls[32]{};
    Module vs, fs;
    vs.stage = Stage::kVertex;
    fs.stage = Stage::kFragment;
    st.vs_ir = &vs;
    st.fs_ir = &fs;
    vs.temp(32);
    const auto value = msrc(vs.imm_u(0, 0, 0, 0));
    vs.emit(Op::kMov, odst(vs.output(Sem::kPosition)), value);
    for (uint8_t i = 0; i < 32; ++i) {
        vs.emit(Op::kMov, odst(vs.output(Sem::kGeneric, i, 1), 1), value);
        decls[i] = {Sem::kGeneric, i, 0, 1, 0, static_cast<uint16_t>(i * 4)};
    }
    VertexShader shader;
    st.so.nbuf = 1;
    st.so.buf[0].stride = 128;
    st.so.decl = decls;
    st.so.ndecl = 32;
    assert(compile_vertex(Isa::kGfx103, st, nullptr, 0, shader));
    assert(shader.num_vgprs <= 256 && !shader.code.empty());
    decls[0].index = 42;
    assert(!compile_vertex(Isa::kGfx103, st, nullptr, 0, shader));
}

static void staging() {
    Device defaults{};
    assert(defaults.native_msaa);
    for (uint32_t words = 1; words <= 4; words *= 2) {
        ComputeShader cs;
        assert(ms_fetch(Isa::kGfx103, words, cs));
        assert(!cs.code.empty());
    }
    Layout a;
    assert(!a.add(0, 0, 1, false));
    assert(!a.add(0, UINTPTR_MAX - 1, 2, true));
    assert(!a.add(kBuffers, 256, 4, false));
    assert(a.add(0, 0, 0, true) && a.end == kCode);
    assert(a.add(0, 32, 7, false) && a.end == kCode + 256);
    assert(a.add(1, 32, 4, false)); // overlapping reads
    assert(!a.add(2, 38, 4, true));
    assert(a.add(2, 39, 4, true));
    assert(!a.add(3, 42, 4, false));
    assert(!a.add(3, 43, kArena - a.end + 1, true));
    assert(a.add(3, 43, kArena - a.end, true) && a.end == kArena);
    assert(!a.add(4, 64, 1, false));

    Device d{};
    d.floor = 4096;
    d.bytes = 8192;
    assert(!d.alloc(4097, 1) && !d.alloc(4, 3) && d.bytes == 8192);
    assert(d.alloc(4, 4096) == d.floor && !d.alloc(1, 1));

    d.vram = 0x100000;
    d.base.pixels = reinterpret_cast<volatile uint32_t*>(d.vram + 4096);
    d.base.vram_bytes = 32u << 20;
    Layout placed;
    placed.device = &d;
    assert(placed.add(0, d.vram + 4096, 32u << 20, true));
    assert(placed.ranges[0].direct && placed.ranges[0].off == 4096 && placed.end == kCode);
    assert(!placed.add(1, d.vram + 4100, 4, false));
    assert(!d.resident(d.vram, 4) && !d.resident(d.vram + 4096, (32u << 20) + 1));
    assert(placed.add(1, 4096, 64, false) && !placed.ranges[1].direct);

    d.base.high_start = 256ull << 20;
    d.base.high_end = 8ull << 30;
    d.base.pipe_draw = [](FbDev*, P::State&, const P::Draw&) { return true; };
    const uint64_t high = placed.address((1ull << 32) + 512);
    assert(!d.resident(high, 4));
    assert(placed.add(2, high, 4, true, true));
    assert(placed.ranges[2].direct && placed.ranges[2].off == (1ull << 32) + 4608);
    assert(!placed.add(3, high + 5, 4, true, true));
    assert(!placed.add(3, placed.address(d.base.high_end - 4), 8, true, true));
    assert(!placed.add(3, placed.address(d.base.vram_bytes), 4, true, true));

    alignas(4096) uint8_t shared[4096]{};
    d.gart.first = d.base.high_end;
    d.gart.active = true;
    assert(d.gart.maps.push({d.gart.first, sizeof(shared), shared}));
    const auto ptr = placed.address(d.gart.first + 16);
    assert(host_address(d, d.gart.first + 16) == reinterpret_cast<uintptr_t>(shared + 16));
    assert(placed.add(3, ptr, 4080, true, true));
    assert(placed.ranges[3].direct && placed.ranges[3].off == d.gart.first + 4112);
    assert(!placed.add(4, ptr + 4080, 4, false, true));
    assert(!placed.add(4, ptr, 4, false, true));

    S::Module m;
    assert(linear_blit::build(m, true));
    Program prog;
    assert(compile_compute(Isa::kGfx103, m, prog.cs));
    P::State st;
    st.sbuf[0] = {4096, 512};
    st.sbuf[1] = {4096, 512};
    assert(!Layout{}.plan(m, prog, st));
    Layout direct;
    direct.device = &d;
    assert(direct.plan(m, prog, st));
    assert(direct.ranges[0].direct && direct.ranges[1].direct && direct.ranges[0].off == direct.ranges[1].off);
    Layout partial;
    partial.device = &d;
    st.sbuf[1].vram += 4;
    assert(!partial.plan(m, prog, st));
    st.sbuf[1].vram += 508;
    assert(Layout{}.plan(m, prog, st));
    st.cb[2][0].cpu = reinterpret_cast<const uint8_t*>(4096);
    st.cb[2][0].bytes = 16;
    assert(!Layout{}.plan(m, prog, st));
}

static void images() {
    S::Module m;
    m.stage = S::Stage::kCompute;
    m.sbuf(0, false);
    m.image(3, S::TexTarget::k2DArray, S::TexRet::kUint, true);
    auto coord = S::isrc(m.input(S::Sem::kGlobalId));
    const uint32_t r = m.temp();
    auto& load = m.emit(S::Op::kLdImg, S::rdst(r), coord);
    load.unit = 3, load.target = S::TexTarget::k2DArray;
    auto& atom = m.emit(S::Op::kAtomImg, S::rdst(r, 1), coord, S::rsrc(r), S::rsrc(r));
    atom.unit = 3, atom.target = S::TexTarget::k2DArray;
    P::State st;
    Program unbound;
    assert(unbound.specialize(Isa::kGfx103, m, st));
    Layout empty;
    assert(empty.plan(m, unbound, st) && !empty.ranges[unbound.key.slot[3]].size);
    auto& im = st.img[3];
    auto& t = im.tex;
    t.target = abi::PipeTexTarget::k2DArray;
    t.width = 12, t.height = 8, t.depth = 4, t.levels = 2;
    t.first_layer = 1, t.layers = 2, im.level = 1;
    t.fmt = abi::PipeFmt::kR32Uint;
    t.mem = {4096, 12 * 8 * 4 * 4 + 6 * 4 * 4 * 3};
    assert(S::validate(m));
    Program p;
    assert(p.specialize(Isa::kGfx103, m, st));
    const auto& view = p.key.views[3];
    assert(view.w == 6 && view.h == 4 && view.d == 2 && view.slice == 96 && view.pitch == 24);
    assert(view.offset == 1632 && p.key.slot[3] == 1);
    Layout layout;
    assert(layout.plan(m, p, st) && layout.ranges[1].ptr == 4096 + 1632 && layout.ranges[1].size == 192);
    st.sbuf[0] = {4096 + 1632, 128};
    assert(!Layout{}.plan(m, p, st));
    --t.mem.size;
    assert(!p.specialize(Isa::kGfx103, m, st));
    ++t.mem.size;
    t.tiling = 1;
    assert(!p.specialize(Isa::kGfx103, m, st));
    t.tiling = 0;
    im.level = 0;
    assert(p.specialize(Isa::kGfx103, m, st) && view.w == 12 && view.offset == 384);
    t.fmt = abi::PipeFmt::kR32Float;
    assert(!p.specialize(Isa::kGfx103, m, st)); // no float add through an integer atomic
}

static void typed_images() {
    S::Module m;
    m.stage = S::Stage::kCompute;
    m.sbuf(0, false);
    m.image(2, S::TexTarget::k2D, S::TexRet::kFloat, true);
    const auto pos = S::isrc(m.input(S::Sem::kGlobalId));
    const auto tmp = m.temp();
    m.emit(S::Op::kLdImg, S::rdst(tmp), pos).unit = 2;
    m.emit(S::Op::kStImg, {}, pos, S::rsrc(tmp)).unit = 2;
    P::State st;
    auto& im = st.img[2];
    auto& t = im.tex;
    t.width = 15, t.height = 11, t.levels = 2, im.level = 1;
    t.fmt = abi::PipeFmt::kR8Unorm;
    t.mem = {4096, 165 + 35};
    Program p;
    assert(!p.specialize(Isa::kGfx11, m, st));
    assert(p.specialize(Isa::kGfx103, m, st) && p.typed && p.key.slot[2] == 1);
    assert(p.key.views[2].pitch == 7 && p.key.views[2].slice == 35);
    Layout layout;
    assert(layout.plan(m, p, st));
    assert(layout.ranges[1].fmt == t.fmt && layout.ranges[1].size == 35 && layout.ranges[1].ptr == 4096 + 165);
    st.sbuf[0] = {4096 + 199, 4};
    assert(!Layout{}.plan(m, p, st));
    --t.mem.size;
    assert(!p.specialize(Isa::kGfx103, m, st));
    t.fmt = abi::PipeFmt::kR32Float;
    t.mem.size = 4 * (165 + 35);
    assert(p.specialize(Isa::kGfx103, m, st) && !p.typed);
}

static void fragments() {
    S::Module m;
    m.stage = S::Stage::kFragment;
    const auto in = S::isrc(m.input(S::Sem::kGeneric));
    const auto out = S::odst(m.output(S::Sem::kColor));
    m.emit(S::Op::kMov, out, in);
    S::SimpleFragment fs;
    assert(fs.match(m) && fs.input == 0 && fs.sampler == S::kNoRel);
    m.code[0].dst.mask = 7;
    assert(!fs.match(m));
    m.code.clear();
    m.sampler(3, S::TexTarget::k2D);
    const auto r = m.temp();
    m.emit(S::Op::kMov, S::rdst(r, 3), in);
    m.emit(S::Op::kTex, S::rdst(r), S::rsrc(r)).unit = 3;
    m.emit(S::Op::kMov, out, S::rsrc(r));
    assert(fs.match(m) && fs.input == 0 && fs.sampler == 3);
    m.code[1].offset[0] = 1;
    assert(!fs.match(m));
    m.code[1].offset[0] = 0;
    m.code[0].src[0].swizzle = S::swz_rep(0);
    assert(!fs.match(m));
    m.code[0].src[0] = in;
    m.code[2].dst.sat = true;
    assert(!fs.match(m));
    m.code[2].dst.sat = false;
    m.samplers[0].ret = S::TexRet::kUint;
    assert(!fs.match(m));
}

static void readback() {
    alignas(16) uint32_t pixels[32], out[9]{};
    for (unsigned i = 0; i < 32; ++i) pixels[i] = i;
    FbDev b{};
    b.pixels = pixels;
    b.vram_bytes = sizeof(pixels);
    abi::PciBar bar{};
    attach_wc_read(b, bar);
    assert(!b.hw_read_rect);
    bar.flags = abi::kPciBarWc;
    attach_wc_read(b, bar);
    if (!b.hw_read_rect) return; // host lacks SSE4.1
    assert(!b.hw_read_rect(&b, 0, 0, 32, 1, 0, 4, 1, out));
    assert(!b.hw_read_rect(&b, 0, 0, 32, 4, 3, 4, 2, out));
    assert(!b.hw_read_rect(&b, UINT64_MAX, 4, 32, 0, 0, 4, 1, out));
    assert(!b.hw_read_rect(&b, 0, 0, 32, 5, 0, 4, 1, out));
    assert(b.hw_read_rect(&b, 16, 16, 32, 4, 1, 4, 2, out));
    for (unsigned i = 0; i < 4; ++i) assert(out[i] == 20 + i && out[4+i] == 28 + i);
    assert(!out[8]);
    Device d{};
    d.base.hw_read_rect = b.hw_read_rect;
    // A compute readback may end partway through a WC line.
    readback(d, out, reinterpret_cast<const uint8_t*>(pixels + 4), 7 * sizeof(*out));
    for (unsigned i = 0; i < 7; ++i) assert(out[i] == 4 + i);
    assert(out[7] == 31 && !out[8]);
}
} // namespace fb::rdna

int main() {
    fb::rdna::feedback();
    fb::rdna::capture_registers();
    fb::rdna::staging();
    fb::rdna::images();
    fb::rdna::typed_images();
    fb::rdna::fragments();
    fb::rdna::readback();
    std::puts("RDNA pipe tests passed");
}
