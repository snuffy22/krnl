// Single-sample rasterization on the graphics ring with native or shared vertex processing.
// SPDX-License-Identifier: GPL-2.0-only
#include "drivers/amd-rdna/rdna_device.h"
#include "drivers/amd-rdna/rdna_vertex.h"
#include "drivers/amd-rdna/rdna_draw.h"
#include "drivers/amd-rdna/rdna_format.h"
#include "drivers/amd-rdna/rdna_graphics_cg.h"
#include "drivers/common/raster.h"
#include "core/util/sw_fmt.h"
#include "drivers/amd-rdna/rdna_depth.h"
#include "drivers/common/wc_read.h"
#include "core/shader/fmath.h"
#include "core/shader/simple_fragment.h"

namespace fb::rdna {
namespace {
namespace P = gpu::pipe;
namespace S = gpu::shader;
using raster32::at;
using raster32::valid_surface;
using Result = FbDev::RasterResult;
using Vertex = gpu::sw::RasterVertex;
using Format = abi::PipeFmt;
static_assert(sizeof(Vertex) == 32);

// All allocations are private to one synchronous submission. Buffers start
// at 256-byte boundaries, depth tiles at 64 KiB boundaries.
struct Frame {
    Device& d;
    DrawState state{.isa = d.isa, .attr_ring = d.attr_ring ? d.mc + d.attr_ring : 0, .pc_lines = d.pc_lines};
    uint32_t used = 0;
    bool direct_vb = false, direct_ib = false;
    uint8_t* alloc(uint64_t size, uint64_t& address, uint32_t alignment = 256) {
        const uint32_t pos = (used + alignment - 1) & ~(alignment - 1);
        if (!size || pos >= d.render_bytes || size > d.render_bytes - pos) return nullptr;
        address = d.mc + d.render + pos;
        used = pos + static_cast<uint32_t>(size);
        return reinterpret_cast<uint8_t*>(d.vram + d.render + pos);
    }
    bool upload(const gpu::Vec<uint32_t>& code, uint64_t& mc) {
        auto* dst = alloc(code.size() * 4, mc);
        if (!dst) return false;
        for (size_t i = 0; i < code.size(); ++i) abi::wr_le32(dst + 4 * i, code[i]);
        return true;
    }
    bool program(const GraphicsShaders& shaders) {
        return upload(shaders.vs, state.vs) && upload(shaders.ps, state.ps);
    }
    bool vertices(const Vertex* data, uint32_t count) {
        uint64_t mc;
        auto* dst = alloc(uint64_t{count} * sizeof(Vertex), mc);
        if (!dst || !vertex_descriptor(d.isa, mc, count, state.vs_user)) return false;
        state.vertices = count;
        for (uint32_t i = 0; i < count; ++i) {
            const auto& v = data[i];
            const float xyzw[] = {v.x, v.y, v.z, v.inv_w};
            for (unsigned c = 0; c < 4; ++c) {
                abi::wr_le32(dst + 4 * c, gpu::fmath::bits(xyzw[c]));
                abi::wr_le32(dst + 16 + 4 * c, gpu::fmath::bits(v.value[c]));
            }
            dst += sizeof(Vertex);
        }
        return true;
    }
    bool submit() {
        uint32_t cmd[kDrawMaxDw];
        const uint32_t n = emit_draw(cmd, kDrawMaxDw, state);
        if (!n || !gfx_ring_submit(d, d.gfx, cmd, n)) return false;
        d.invalidate();
        return true;
    }
};

Result clear(FbDev* self, const P::State& st, const P::Clear& op) {
    auto& d = *reinterpret_cast<Device*>(self);
    if (!d.queue.ready || !self->hw_fill_area || P::target_samples(st) != 1 || st.scissor_en)
        return Result::kDeclined;
    const bool all = op.mask & abi::kPipeClearNoMasks;
    const bool color = (op.mask & abi::kPipeClearColor) && st.ncolor;
    const auto& c = st.color[0];
    const auto& z = st.zs;
    uint8_t pixel[16];
    if (color && (st.ncolor != 1 || (!all && st.blend[0].color_mask != 15) || !valid_surface(c) ||
                  !d.resident(c.mem.vram, c.mem.size) || (c.fmt != Format::kB8G8R8A8Unorm && c.fmt != Format::kR8G8B8A8Unorm) ||
                  !gpu::sw::sw_pack_clear(c.fmt, op, pixel))) return Result::kDeclined;
    const bool depth = (op.mask & abi::kPipeClearDepth) && (all || st.ds.depth_write);
    const uint32_t stencil = op.mask & abi::kPipeClearStencil ? (all ? 255u : st.ds.front.writemask) : 0;
    if ((depth || stencil) && z.valid()) {
        if (!valid_surface(z) || !d.resident(z.mem.vram, z.mem.size) ||
            (z.fmt != Format::kZ24UnormS8Uint && z.fmt != Format::kZ32Float)) return Result::kDeclined;
        const float v = gpu::fmath::clamp(op.depth, 0.f, 1.f);
        const bool packed = z.fmt == Format::kZ24UnormS8Uint;
        const uint32_t mask = packed ? (depth ? 0xffffffu : 0) | (stencil << 24) : (depth ? ~0u : 0);
        const uint32_t bits = packed ? gpu::sw::unorm24(v) | (uint32_t{op.stencil} << 24) : gpu::fmath::bits(v);
        const float native = packed ? float(bits & 0xffffffu) / 16777215.f : v;
        if (mask && !(depth && !stencil && depth_clear_tiles(d, z, gpu::fmath::bits(native)))) {
            if (!d.queue.ready || !depth_resolve(d)) return Result::kFailed;
            if (!depth_fill(d, z, bits, mask)) return d.queue.ready ? Result::kDeclined : Result::kFailed;
        }
    }
    if (color) {
        const Area a{c.mem.vram - reinterpret_cast<uintptr_t>(self->pixels), c.pitch};
        if (!self->hw_fill_area(self, a, c.width, c.height, 4, abi::rd_le32(pixel)))
            return Result::kFailed;
    }
    ++d.clears;
    return Result::kSubmitted;
}

bool stage_texture(Frame& f, const P::TexBinding& b) {
    const P::Texture& t = b.tex;
    if (!sample_supported(f.d.isa, b) || !t.mem.vram || t.mem.vram > UINTPTR_MAX || t.mem.size > UINTPTR_MAX - t.mem.vram)
        return false;
    const uint32_t pitch = sample_pitch(t.width);
    if (f.d.resident(t.mem.vram, t.mem.size) && ((t.mem.vram - f.d.vram) & 255u) == 0 &&
        (t.pitch ? t.pitch : t.width * 4) == pitch && uint64_t{pitch} * t.height <= t.mem.size) {
        f.state.ps_user_count = 12;
        return sample_descriptor(f.d.isa, f.d.mc + (t.mem.vram - f.d.vram), b, f.state.ps_user);
    }
    uint64_t mc;
    auto* dst = f.alloc(uint64_t{pitch} * t.height, mc);
    if (!dst || !sample_descriptor(f.d.isa, mc, b, f.state.ps_user)) return false;
    f.state.ps_user_count = 12;
    const auto* src = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(t.mem.vram));
    for (uint32_t y = 0; y < t.height; ++y) {
        __builtin_memcpy(dst, src, t.width * 4);
        dst += pitch;
        src += t.pitch ? t.pitch : t.width * 4;
    }
    return true;
}

// Translate a linear depth plane to and from the native Z buffer. Preserve
// the stencil byte of a packed client surface on writeback.
struct Depth {
    DepthLayout layout;
    gpu::Vec<uint32_t> words, columns;
    uint8_t* tiled = nullptr;

    bool bind(Frame& f, const P::DepthStencil& ds) {
        auto& s = f.state;
        if (!layout.init(f.d.isa, f.d.read(f.d.regs.gb_addr_config), s.width, s.height)) return false;
        tiled = f.alloc(layout.bytes, s.depth, 65536);
        if (!tiled || !words.resize(layout.bytes / 4) || !columns.resize(s.width)) return false;
        for (uint32_t x = 0; x < s.width; ++x) columns[x] = layout.offset(x, 0);
        s.depth_func = ds.depth_func;
        s.depth_write = ds.depth_write;
        return true;
    }
    void transfer(const Frame& f, const P::Surface& z, uint32_t x0, uint32_t y0, bool store) {
        const bool packed = z.fmt == Format::kZ24UnormS8Uint;
        if (store) readback(f.d, words.data(), tiled, layout.bytes);
        for (uint32_t y = 0; y < f.state.height; ++y) {
            auto* row = at(z, x0, y0 + y);
            const uint32_t dy = layout.offset(0, y);
            for (uint32_t x = 0; x < f.state.width; ++x) {
                const uint32_t dx = columns[x];
                const uint32_t off = (dx & ~65535u) + (dy & ~65535u) + ((dx ^ dy) & 65535u);
                auto& word = words[off / 4];
                uint8_t* p = row + 4 * x;
                if (store) {
                    uint32_t v = abi::le32_to_cpu(word);
                    if (packed) {
                        const float depth = gpu::fmath::clamp(gpu::fmath::from_bits(v), 0.0f, 1.0f);
                        v = (abi::rd_le32(p) & 0xff000000u) | static_cast<uint32_t>(double(depth) * 16777215.0 + 0.5);
                    }
                    abi::wr_le32(p, v);
                } else {
                    uint32_t v = abi::rd_le32(p);
                    if (packed) v = gpu::fmath::bits(float(v & 0xffffffu) / 16777215.0f);
                    word = abi::cpu_to_le32(v);
                }
            }
        }
        if (!store) __builtin_memcpy(tiled, words.data(), layout.bytes);
    }
};

// A resident index buffer is consumed directly with hardware bounds on
// every attribute. For staged data, validate and rebase the referenced
// interval so a sparse draw cannot force a copy of the whole buffer.
struct VertexRange {
    uint32_t first = 0, count = 0;
    gpu::Vec<uint32_t> ids;

    bool init(Frame& f, const P::Draw& draw, const P::IndexBuffer& ib) {
        const uint32_t limit = f.d.render_bytes;
        if (!draw.count || draw.count > limit / sizeof(uint32_t)) return false;
        if (!draw.indexed) {
            first = draw.first;
            count = draw.count;
            return count - 1 <= UINT32_MAX - first;
        }
        const auto n = ib.index_bytes;
        if ((n != 1 && n != 2 && n != 4) || !ib.mem.vram || ib.mem.vram > UINTPTR_MAX ||
            ib.mem.size > UINTPTR_MAX - ib.mem.vram || (uint64_t{draw.first} + draw.count) * n > ib.mem.size) return false;
        const auto* src = reinterpret_cast<const uint8_t*>(uintptr_t(ib.mem.vram)) + uint64_t{draw.first} * n;
        if (f.d.resident(ib.mem.vram, ib.mem.size) && n != 1 && !ib.restart && draw.base_vertex >= 0 &&
            !(reinterpret_cast<uintptr_t>(src) & (n - 1))) {
            first = static_cast<uint32_t>(draw.base_vertex);
            f.state.index_mc = f.d.mc + (reinterpret_cast<uintptr_t>(src) - f.d.vram);
            f.state.index_bytes = n;
            f.direct_ib = true;
            return true;
        }
        if (!ids.resize(draw.count)) return false;
        const uint32_t restart = ib.restart_index & (n == 1 ? 255u : n == 2 ? 65535u : ~0u);
        first = UINT32_MAX;
        uint32_t last = 0;
        for (auto& index : ids) {
            const auto raw = n == 1 ? *src : n == 2 ? abi::rd_le16(src) : abi::rd_le32(src);
            const int64_t id = int64_t{raw} + draw.base_vertex;
            if ((ib.restart && raw == restart) || id < 0 || id > UINT32_MAX) return false;
            index = static_cast<uint32_t>(id);
            if (index < first) first = index;
            if (index > last) last = index;
            src += n;
        }
        count = last - first + 1;
        return count != 0;
    }
};

bool native_vertices(Frame& f, const P::State& st, const P::Draw& draw, uint32_t input, bool sample) {
    if (st.zs.valid() && (st.zs.width != f.state.width || st.zs.height != f.state.height)) return false;
    if (!st.vs_ir || draw.instances != 1 || st.views != 1 || st.gs_ir || st.tcs_ir || st.tes_ir || st.so.nbuf ||
        st.rs.poly_front != abi::PipePolyMode::kFill || st.rs.poly_back != abi::PipePolyMode::kFill ||
        st.rs.flags & (abi::kPipeRsDiscard | abi::kPipeRsPolyStipple | abi::kPipeRsDepthClamp | abi::kPipeRsOffsetFill) ||
        P::target_samples(st) != 1 || !(st.ms.mask & 1) || st.ms.alpha_to_coverage || st.ms.alpha_to_one ||
        draw.prim < abi::PipePrim::kTriangles || draw.prim > abi::PipePrim::kPolygon) return false;
    for (const auto& io : st.vs_ir->inputs)
        if (io.sem != S::Sem::kGeneric) return false;
    auto& s = f.state;
    const auto& in = st.fs_ir->inputs[input];
    s.flat = in.interp == S::Interp::kFlat || (in.sem == S::Sem::kColor && (st.rs.flags & abi::kPipeRsFlatShade));
    if (s.flat && sample) return false;
    VertexShader vs;
    VertexRange range;
    if (!compile_vertex(f.d.isa, st, input, vs) || !range.init(f, draw, st.ib)) return false;
    if (draw.indexed && !f.direct_ib) {
        s.index_bytes = range.count <= 65536 ? 2 : 4;
        auto* dst = f.alloc(uint64_t{draw.count} * s.index_bytes, s.index_mc);
        if (!dst) return false;
        for (auto id : range.ids) {
            if (s.index_bytes == 2) abi::wr_le16(dst, static_cast<uint16_t>(id - range.first));
            else abi::wr_le32(dst, id - range.first);
            dst += s.index_bytes;
        }
    }
    const auto& ps = sample ? f.d.texture : s.flat ? f.d.flat : f.d.solid;
    if (!f.upload(vs.code, s.vs) || !f.upload(ps.ps, s.ps)) return false;
    uint64_t inputs, constants;
    auto* desc = f.alloc(16 * S::kMaxIo, inputs);
    auto* cb = f.alloc(16 * P::kMaxCbufs, constants);
    if (!desc || !cb) return false;
    __builtin_memset(cb, 0, 16 * P::kMaxCbufs);
    for (const auto& u : st.vs_ir->cbufs) {
        if (u.binding >= P::kMaxCbufs) return false;
        const auto& c = st.cb[0][u.binding];
        if (!c.bytes) continue;
        uint64_t address;
        if (!c.cpu || (c.bytes & 3)) return false;
        const auto ptr = reinterpret_cast<uintptr_t>(c.cpu);
        if (f.d.resident(ptr, c.bytes) && !(ptr & 3u)) {
            address = f.d.mc + (ptr - f.d.vram);
        } else {
            auto* dst = f.alloc(c.bytes, address);
            if (!dst) return false;
            __builtin_memcpy(dst, c.cpu, c.bytes);
        }
        raw_buffer(f.d.isa, cb + 16 * u.binding, address, c.bytes);
    }
    bool staged = false;
    for (const auto& io : st.vs_ir->inputs) {
        const P::Attrib* attr = nullptr;
        for (uint32_t a = 0; a < st.nattrib; ++a)
            if (st.attrib[a].location == io.index) attr = &st.attrib[a];
        uint64_t mc;
        if (attr) {
            const auto& vb = st.vb[attr->slot];
            const uint32_t width = P::fmt_info(attr->fmt).bytes;
            const uint64_t start = uint64_t{range.first} * vb.stride + attr->offset;
            if (vb.divisor || !width || !vb.mem.vram || vb.mem.vram > UINTPTR_MAX || vb.mem.size > UINTPTR_MAX - vb.mem.vram ||
                start > vb.mem.size || width > vb.mem.size - start) return false;
            const uint64_t span = f.direct_ib ? vb.mem.size - start : uint64_t{range.count - 1} * vb.stride + width;
            if (span > vb.mem.size - start || span > UINT32_MAX) return false;
            const auto* src = reinterpret_cast<const uint8_t*>(uintptr_t(vb.mem.vram)) + start;
            if (f.d.resident(vb.mem.vram, vb.mem.size) && !((vb.mem.vram + start) & 3u)) {
                f.direct_vb = true;
                mc = f.d.mc + (vb.mem.vram - f.d.vram) + start;
            } else {
                if (f.direct_ib) return false;
                staged = true;
                auto* dst = f.alloc(span, mc);
                if (!dst) return false;
                __builtin_memcpy(dst, src, span);
            }
            uint32_t words[4];
            const char* why;
            if (!vertex_descriptor(f.d.isa, attr->fmt, vb.stride, mc, span, words, why)) return false;
            for (uint32_t j = 0; j < 4; ++j) abi::wr_le32(desc + 4 * j, words[j]);
        } else {
            auto* dst = f.alloc(16, mc);
            if (!dst) return false;
            for (uint32_t j = 0; j < 4; ++j) abi::wr_le32(dst + 4*j, st.attrib_value[io.index][j]);
            raw_buffer(f.d.isa, desc, mc, 16);
        }
        desc += 16;
    }
    if (staged) f.direct_vb = false;
    s.vs_user[0] = static_cast<uint32_t>(inputs), s.vs_user[1] = static_cast<uint32_t>(inputs >> 32);
    s.vs_user[2] = static_cast<uint32_t>(constants), s.vs_user[3] = static_cast<uint32_t>(constants >> 32);
    s.vs_vgprs = vs.num_vgprs;
    s.vertices = draw.count;
    s.prim = draw.prim;
    s.native_vs = true;
    s.cull = st.rs.cull;
    s.front_ccw = st.rs.flags & abi::kPipeRsFrontCcw;
    s.half_z = st.rs.flags & abi::kPipeRsClipHalfZ;
    s.flat_first = st.rs.flags & abi::kPipeRsFlatFirst;
    s.vp_x = st.vp.x, s.vp_y = st.vp.y, s.vp_w = st.vp.w, s.vp_h = st.vp.h;
    s.vp_near = st.vp.znear, s.vp_far = st.vp.zfar;
    s.x0 = 0, s.y0 = 0, s.x1 = s.width, s.y1 = s.height;
    if (st.scissor_en) {
        const auto& r = st.scissor;
        if (r.x >= s.width || r.y >= s.height) return false;
        s.x0 = r.x, s.y0 = r.y;
        if (r.w < s.width - r.x) s.x1 = r.x + r.w;
        if (r.h < s.height - r.y) s.y1 = r.y + r.h;
    }
    return true;
}

// The colour attachment is the client's BO. Depth uses a private native
// tile plane. Conversion is ordered by the compute and graphics fences.
Result direct_draw(Frame& f, const P::State& st, const gpu::sw::RasterBatch& batch, const P::TexBinding* image,
                   const P::Draw* native) {
    auto& d = f.d;
    auto& s = f.state;
    const auto& c = st.color[0];
    const bool z = st.ds.depth_test && st.zs.valid();
    if (!d.resident(c.mem.vram, c.mem.size) || ((c.mem.vram - d.vram) & 255u) || (c.pitch & 255u) || c.pitch > 65536 ||
        uint64_t{c.pitch} * c.height > c.mem.size || (z && (!d.queue.ready || !d.resident(st.zs.mem.vram, st.zs.mem.size) ||
        st.zs.mem.vram < reinterpret_cast<uintptr_t>(d.base.pixels) + d.base.fb_bytes ||
        st.zs.width != c.width || st.zs.height != c.height))) return Result::kDeclined;
    s.width = c.width;
    s.height = c.height;
    s.pitch = c.pitch;
    s.color = d.mc + (c.mem.vram - d.vram);
    s.bgra = c.fmt == Format::kB8G8R8A8Unorm;
    s.color_mask = st.blend[0].color_mask;
    s.x0 = batch.clip.x, s.y0 = batch.clip.y;
    s.x1 = s.x0 + batch.clip.w, s.y1 = s.y0 + batch.clip.h;
    DepthLayout layout;
    if (z) {
        if (!layout.init(d.isa, d.read(d.regs.gb_addr_config), c.width, c.height) || !f.alloc(layout.bytes, s.depth, 65536))
            return Result::kDeclined;
        s.depth_func = st.ds.depth_func;
        s.depth_write = st.ds.depth_write;
        if (!depth_acquire(d, st.zs, layout)) return d.queue.ready && !d.z_dirty ? Result::kDeclined : Result::kFailed;
    } else if (!depth_resolve(d)) return Result::kFailed;
    if (native) {
        if (!native_vertices(f, st, *native, batch.input, image != nullptr)) return Result::kDeclined;
    } else if (!f.program(image ? d.texture : d.solid) ||
               !f.vertices(batch.vertices.data(), static_cast<uint32_t>(batch.vertices.size()))) return Result::kDeclined;
    if (image && !stage_texture(f, *image)) return Result::kDeclined;
    uint32_t cmd[kDrawMaxDw];
    const uint32_t n = emit_draw(cmd, kDrawMaxDw, s);
    if (!n) return Result::kDeclined;
    if (!gfx_ring_submit(d, d.gfx, cmd, n)) return Result::kFailed;
    if (z && s.depth_write) d.z_dirty = true;
    d.invalidate();
    ++d.draws;
    ++d.direct;
    if (native) ++d.native_vs;
    if (s.index_bytes) ++d.indexed;
    if (f.direct_vb) ++d.direct_vb;
    if (f.direct_ib) ++d.direct_ib;
    if (image) ++d.sampled;
    return Result::kSubmitted;
}

Result raster(FbDev* self, const P::State& st, const P::Draw& draw) {
    auto& d = *reinterpret_cast<Device*>(self);
    const auto& c = st.color[0];
    const auto& b = st.blend[0];
    const bool z = st.ds.depth_test && st.zs.valid();
    if (!d.gfx.ready || !st.fs_ir || st.ncolor != 1 || !valid_surface(c) || b.enable || b.logic ||
        (c.fmt != Format::kB8G8R8A8Unorm && c.fmt != Format::kR8G8B8A8Unorm) ||
        st.ds.stencil || st.ds.bounds || (z && (!valid_surface(st.zs) ||
        (st.zs.fmt != Format::kZ24UnormS8Uint && st.zs.fmt != Format::kZ32Float)))) return Result::kDeclined;
    S::SimpleFragment fs;
    if (!fs.match(*st.fs_ir)) return Result::kDeclined;
    const P::TexBinding* image = nullptr;
    if (fs.sampler != S::kNoRel) {
        if (fs.sampler >= P::kMaxUnits) return Result::kDeclined;
        image = &st.tex[1][fs.sampler];
        if (!sample_supported(d.isa, *image)) return Result::kDeclined;
    }
    Frame f{d};
    gpu::sw::RasterBatch batch;
    batch.input = fs.input;
    batch.limit = d.render_bytes / sizeof(Vertex);
    {
        Frame direct{d};
        const auto result = direct_draw(direct, st, batch, image, &draw);
        if (result != Result::kDeclined) return result;
    }
    if (!gpu::sw::prepare_triangles(st, draw, batch)) return Result::kDeclined;
    if (!batch.vertices.empty()) {
        Frame direct{d};
        const auto result = direct_draw(direct, st, batch, image, nullptr);
        if (result != Result::kDeclined) return result;
    }
    // The staged path reuses the whole private arena, including the Z tiles.
    if (!depth_resolve(d)) return Result::kFailed;
    P::Rect box;
    // PA_SU_VTX_CNTL uses a signed window coordinate with 8 subpixel bits.
    if (!raster32::bounds(batch, box, 32768)) return Result::kDeclined;
    auto& s = f.state;
    s.width = s.x1 = box.w, s.height = s.y1 = box.h;
    s.pitch = (box.w * 4 + 255u) & ~255u;
    s.color_mask = b.color_mask;
    s.bgra = c.fmt == Format::kB8G8R8A8Unorm;
    Depth depth;
    if (z && !depth.bind(f, st.ds)) return Result::kDeclined;
    auto* color = f.alloc(uint64_t{s.pitch} * s.height, s.color);
    if (!color || !f.program(image ? d.texture : d.solid) ||
        !f.vertices(batch.vertices.data(), static_cast<uint32_t>(batch.vertices.size())) ||
        (image && !stage_texture(f, *image))) return Result::kDeclined;
    for (uint32_t y = 0; y < box.h; ++y)
        __builtin_memcpy(color + y * s.pitch, at(c, box.x, box.y + y), box.w * 4);
    if (z) depth.transfer(f, st.zs, box.x, box.y, false);
    if (!f.submit()) {
        d.graphics_info = "draw_failed";
        return Result::kFailed;
    }
    for (uint32_t y = 0; y < box.h; ++y)
        readback(d, at(c, box.x, box.y + y), color + y * s.pitch, box.w * 4);
    if (z && s.depth_write) depth.transfer(f, st.zs, box.x, box.y, true);
    ++d.draws;
    if (image) ++d.sampled;
    return Result::kSubmitted;
}

// Exercise the actual vertex fetch, position export, pixel interpolation and
// color backend on scratch memory before advertising rasterization.
bool triangle_test(Device& d) {
    Frame f{d};
    f.state.width = f.state.height = f.state.x1 = f.state.y1 = 64;
    f.state.pitch = 256;
    DepthLayout layout;
    if (!layout.init(d.isa, d.read(d.regs.gb_addr_config), 64, 64)) return false;
    auto* depth = f.alloc(layout.bytes, f.state.depth, 65536);
    if (!depth) return false;
    for (uint32_t i = 0; i < layout.bytes; i += 4) abi::wr_le32(depth + i, 0x3f800000);
    f.state.depth_write = true;
    auto* pixels = f.alloc(64 * 256, f.state.color);
    if (!pixels) return false;
    __builtin_memset(pixels, 0, 64 * 256);
    constexpr Vertex v[] = {{0, 0, 0.5f, 0.04f, {1, 0, 0, 1}},
                            {64, 0, 0.5f, 0.04f, {1, 0, 0, 1}},
                            {0, 64, 0.5f, 0.04f, {1, 0, 0, 1}}};
    if (!f.program(d.solid) || !f.vertices(v, 3) || !f.submit()) return false;
    d.probe_pixel = abi::rd_le32(pixels + 8 * 256 + 8 * 4);
    d.probe_z = abi::rd_le32(depth + layout.offset(8, 8));
    return d.probe_pixel == 0xffff0000 && d.probe_z == 0x3f000000 && !abi::rd_le32(pixels + 48 * 256 + 48 * 4);
}
} // namespace

void attach_raster(Device& d) {
    if (!gfx_ring_init(d, d.gfx)) {
        d.graphics_info = "ring_failed";
        return;
    }
    d.graphics_info = "render_memory";
    for (uint32_t size = 64u << 20; size >= (4u << 20); size >>= 1) {
        d.render = d.alloc(size, 65536);
        if (d.render) { d.render_bytes = size; break; }
    }
    if (!d.render) return;
    if (d.isa == Isa::kGfx11) {
        const uint32_t se = d.ip.gc.se;
        if (!se || se > 8 || !(d.attr_ring = d.alloc(kAttrRingPerSe * se, 65536))) return;
    }
    d.graphics_info = "shaders";
    if (!compile_graphics(d.isa, false, d.solid) || !compile_graphics(d.isa, true, d.flat) ||
        !compile_sample_graphics(d.isa, d.texture)) return;
    if (d.apu) {
        d.graphics_info = "gfx_nop";
        const uint32_t nop[2] = {0xc0001000u, 0u};
        if (!gfx_ring_submit(d, d.gfx, nop, 2)) return;
        d.graphics_info = "gfx_discard";
        Frame f{d};
        f.state.width = f.state.height = f.state.x1 = f.state.y1 = 64;
        f.state.pitch = 256;
        f.state.vp_w = 64.0f; f.state.vp_h = 64.0f; f.state.vp_near = 0.0f; f.state.vp_far = 1.0f;
        f.state.raster_discard = true;
        f.state.native_vs = true;
        auto* pixels = f.alloc(64 * 256, f.state.color);
        constexpr Vertex v[] = {{0, 0, 0.5f, 1.0f, {1, 0, 0, 1}},
                                {64, 0, 0.5f, 1.0f, {1, 0, 0, 1}},
                                {0, 64, 0.5f, 1.0f, {1, 0, 0, 1}}};
        if (!pixels || !f.program(d.solid) || !f.vertices(v, 3) || !f.submit()) return;
    }
    d.graphics_info = "triangle";
    if (!triangle_test(d)) return;
    // Attach the general graphics backend on request after the triangle probe.
    if (d.isa == Isa::kGfx103 || d.isa == Isa::kGfx11) {
        d.base.hw_set = [](FbDev* self, const char* key, size_t len, uint32_t value) {
            auto& dev = *reinterpret_cast<Device*>(self);
            if (len == 3 && !__builtin_memcmp(key, "shm", 3))
                return value == 1 && gart_enable(dev);
            if (dev.isa == Isa::kGfx103 && len == 4 && !__builtin_memcmp(key, "msaa", 4)) {
                if (value > 1) return false;
                dev.native_msaa = value != 0;
                return true;
            }
            if (len != 6 || __builtin_memcmp(key, "pipe3d", 6)) return false;
            if (!value || dev.base.pipe_draw) return true;
            attach_pipe3d(dev);
            if (!dev.base.pipe_draw) return false;
            expose_vram(dev);
            return true;
        };
    }
    if (d.isa == Isa::kGfx11) {
        d.graphics_info = "triangle_ok";
        return;
    }
    d.graphics_info = "raster";
    d.base.pipe_resolve_host = [](FbDev* self, uintptr_t ptr, uint64_t size) {
        return depth_resolve_host(*reinterpret_cast<Device*>(self), ptr, size);
    };
    d.base.hw_vram_free = [](FbDev* self, uint64_t offset, uint64_t size) {
        auto& dev = *reinterpret_cast<Device*>(self);
        if (depth_overlaps(dev, reinterpret_cast<uintptr_t>(self->pixels) + offset, size)) depth_discard(dev);
    };
    d.base.pipe_raster = raster;
    d.base.pipe_raster_clear = clear;
    d.base.hw_clear_z24s8 = [](FbDev* self, uint32_t off, uint32_t pitch, uint32_t w, uint32_t h,
                                uint32_t value, uint32_t planes) {
        P::Surface z;
        z.width = w, z.height = h, z.pitch = pitch * 4, z.fmt = Format::kZ24UnormS8Uint;
        z.mem = {reinterpret_cast<uintptr_t>(self->pixels) + off, uint64_t{z.pitch} * h};
        const uint32_t mask = (planes & 1 ? 0xffffffu : 0) | (planes & 2 ? 0xff000000u : 0);
        return !mask || depth_fill(*reinterpret_cast<Device*>(self), z, value, mask);
    };
    d.base.hw_3d_accel = true;
    d.base.hw_depth24 = true;
}

} // namespace fb::rdna
