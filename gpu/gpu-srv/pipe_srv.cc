// gpu-srv programmable pipeline command decoding, validation and dispatch
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "gpu-srv/pipe_srv.h"
#include "core/mem.h"

namespace gpusrv {

using namespace gpu;
using abi::GpuCmdOp;
using abi::kPipeNone;
using abi::PipeFmt;

namespace {

constexpr uint32_t kMaxInlineCbuf = 65536; // bytes per inline constant binding
constexpr uint32_t kMaxInstances = 1u << 24;

struct ShaderObj {
    uint32_t id = 0;
    shader::Module* ir = nullptr;
    pipe::Shader* hw = nullptr;
    void* sw = nullptr;
};

struct VbBind {
    uint32_t handle = kPipeNone, offset = 0, stride = 0, divisor = 0;
};
struct IbBind {
    uint32_t handle = kPipeNone, offset = 0, bytes = 0, restart = 0, restart_index = 0xffffffffu;
};
struct CbBind {
    uint32_t handle = kPipeNone, offset = 0, size = 0;
};
struct TexBind {
    uint32_t handle = kPipeNone, target = 0, base = 0, max = 1000;
    uint8_t swizzle[4] = {abi::kPipeSwzR, abi::kPipeSwzG, abi::kPipeSwzB, abi::kPipeSwzA};
};

float f32(uint32_t u) {
    float f;
    __builtin_memcpy(&f, &u, 4);
    return f;
}

bool finite(float f) { return f == f && f - f == 0.0f; }

float clampf(float v, float lo, float hi) { return !(v >= lo) ? lo : (v > hi ? hi : v); }

} // namespace

struct PipeClient {
    pipe::State st;
    Vec<ShaderObj> shaders;
    uint32_t vs_id = 0, fs_id = 0;
    uint32_t color_h[pipe::kMaxTargets] = {}, color_level[pipe::kMaxTargets] = {}, color_layer[pipe::kMaxTargets] = {};
    uint32_t zs_h = kPipeNone, zs_level = 0, zs_layer = 0;
    VbBind vb[pipe::kMaxVertexBuffers];
    IbBind ib;
    CbBind cb[pipe::kStages][pipe::kMaxCbufs];
    Vec<uint8_t> cb_data[pipe::kStages][pipe::kMaxCbufs];
    TexBind tex[pipe::kStages][pipe::kMaxUnits];
};

PipeClient* pipe_client_create() { return make<PipeClient>(); }

namespace {

void shader_free(fb::FbDev* dev, ShaderObj& s) {
    if (s.hw && dev->pipe_shader_destroy) dev->pipe_shader_destroy(dev, s.hw);
    if (s.sw && g_sw_backend.shader_destroy) g_sw_backend.shader_destroy(s.sw);
    destroy(s.ir);
    s = {};
}

ShaderObj* find_shader(PipeClient& pc, uint32_t id) {
    for (ShaderObj& s : pc.shaders)
        if (s.id == id) return &s;
    return nullptr;
}

bool hw_mode(const fb::FbDev* dev) { return dev->pipe_draw != nullptr; }

// Memory range of a BO in the addressing the executing backend uses.
bool bo_mem(const fb::FbDev* dev, const BoView& v, uint64_t off, uint64_t size, pipe::Mem& m) {
    if (off > v.size || size > v.size - off) return false;
    if (hw_mode(dev)) {
        if (!v.in_vram) return false;
        m = {v.vram + off, size};
    } else {
        m = {reinterpret_cast<uintptr_t>(v.cpu) + off, size};
    }
    return true;
}

PipeFmt legacy_fmt(const BoView& v) {
    if (v.flags & abi::kGemFlagDepth24S8) return PipeFmt::kZ24UnormS8Uint;
    if (v.flags & abi::kGemFlagDepth) return PipeFmt::kZ16Unorm;
    if (v.bpp == 16)
        return v.tex_fmt == 2 ? PipeFmt::kB4G4R4A4Unorm : v.tex_fmt == 3 ? PipeFmt::kB5G5R5A1Unorm : PipeFmt::kB5G6R5Unorm;
    return v.bpp == 32 ? PipeFmt::kB8G8R8A8Unorm : PipeFmt::kNone;
}

// Render or blit surface of one level and layer (array layer, cube face or 3D slice).
bool surface(const fb::FbDev* dev, uint32_t pid, uint32_t handle, bool depth, uint32_t level, uint32_t layer,
             pipe::Surface& s) {
    BoView v;
    if (!bo_view(const_cast<fb::FbDev*>(dev), handle, pid, v)) return false;
    s = {};
    if (v.tex.fmt != PipeFmt::kNone) {
        const pipe::Texture& t = v.tex;
        const pipe::FmtInfo& fi = pipe::fmt_info(t.fmt);
        const bool is3d = t.target == abi::PipeTexTarget::k3D;
        const uint32_t w = t.width >> level ? t.width >> level : 1, h = t.height >> level ? t.height >> level : 1;
        const uint32_t slices = is3d ? (t.depth >> level ? t.depth >> level : 1) : t.depth;
        if (fi.compressed || level >= t.levels || layer >= slices) return false;
        s.fmt = t.fmt, s.width = w, s.height = h, s.target = t.target, s.level = level, s.layer = layer;
        if (hw_mode(dev) && dev->pipe_tex_size) {
            s.tex_width = t.width, s.tex_height = t.height, s.depth = t.depth, s.levels = t.levels;
            if (!bo_mem(dev, v, 0, v.size, s.mem)) return false;
        } else {
            s.pitch = w * fi.bytes;
            if (!bo_mem(dev, v, pipe::linear_offset(t, level, layer), uint64_t{s.pitch} * h, s.mem)) return false;
        }
    } else {
        if (level || layer) return false;
        s.fmt = legacy_fmt(v), s.width = v.width, s.height = v.height, s.pitch = v.pitch;
        if (s.fmt == PipeFmt::kNone || !s.pitch || uint64_t{s.pitch} * s.height > v.size ||
            !bo_mem(dev, v, 0, uint64_t{s.pitch} * s.height, s.mem))
            return false;
    }
    return (pipe::fmt_info(s.fmt).kind == pipe::kDepth) == depth;
}

// Re-resolves every bound handle; objects may have been closed since binding.
int32_t resolve(fb::FbDev* dev, PipeClient& pc, uint32_t pid, bool draw) {
    pipe::State& st = pc.st;
    for (uint32_t i = 0; i < st.ncolor; ++i)
        if (!surface(dev, pid, pc.color_h[i], false, pc.color_level[i], pc.color_layer[i], st.color[i]))
            return abi::kErrInval;
    st.zs = {};
    if (pc.zs_h != kPipeNone && !surface(dev, pid, pc.zs_h, true, pc.zs_level, pc.zs_layer, st.zs))
        return abi::kErrInval;
    if (!draw) return 0;

    ShaderObj* vs = pc.vs_id ? find_shader(pc, pc.vs_id) : nullptr;
    ShaderObj* fs = pc.fs_id ? find_shader(pc, pc.fs_id) : nullptr;
    if (!vs || (pc.fs_id && !fs)) return abi::kErrInval;
    // The backend's compiled handle: driver program in hardware mode, software program otherwise.
    auto handle = [&](ShaderObj* s) { return s ? (hw_mode(dev) ? s->hw : static_cast<pipe::Shader*>(s->sw)) : nullptr; };
    st.vs = handle(vs), st.vs_ir = vs->ir;
    st.fs = handle(fs), st.fs_ir = fs ? fs->ir : nullptr;

    for (uint32_t i = 0; i < pipe::kMaxVertexBuffers; ++i) {
        const VbBind& b = pc.vb[i];
        st.vb[i] = {};
        if (b.handle == kPipeNone) continue;
        BoView v;
        if (!bo_view(dev, b.handle, pid, v) || b.offset > v.size ||
            !bo_mem(dev, v, b.offset, v.size - b.offset, st.vb[i].mem))
            return abi::kErrInval;
        st.vb[i].stride = b.stride, st.vb[i].divisor = b.divisor;
    }
    st.ib = {};
    if (pc.ib.handle != kPipeNone) {
        BoView v;
        if (!bo_view(dev, pc.ib.handle, pid, v) || pc.ib.offset > v.size ||
            !bo_mem(dev, v, pc.ib.offset, v.size - pc.ib.offset, st.ib.mem))
            return abi::kErrInval;
        st.ib.index_bytes = pc.ib.bytes, st.ib.restart = pc.ib.restart != 0, st.ib.restart_index = pc.ib.restart_index;
    }
    for (uint32_t s = 0; s < pipe::kStages; ++s)
        for (uint32_t b = 0; b < pipe::kMaxCbufs; ++b) {
            pipe::CBuf& c = st.cb[s][b];
            c = {};
            const CbBind& cb = pc.cb[s][b];
            if (cb.handle != kPipeNone) {
                BoView v;
                if (!bo_view(dev, cb.handle, pid, v) || !bo_mem(dev, v, cb.offset, cb.size, c.mem)) return abi::kErrInval;
                if (!hw_mode(dev)) c.cpu = v.cpu + cb.offset; // software reads constants directly
                c.bytes = cb.size;
            } else if (!pc.cb_data[s][b].empty()) {
                c.cpu = pc.cb_data[s][b].data(), c.bytes = static_cast<uint32_t>(pc.cb_data[s][b].size());
            }
        }
    for (uint32_t s = 0; s < pipe::kStages; ++s)
        for (uint32_t u = 0; u < pipe::kMaxUnits; ++u) {
            pipe::TexBinding& tb = st.tex[s][u];
            const TexBind& b = pc.tex[s][u];
            tb.tex = {};
            if (b.handle == kPipeNone) continue;
            BoView v;
            if (!bo_view(dev, b.handle, pid, v) || v.tex.fmt == PipeFmt::kNone ||
                b.target != static_cast<uint32_t>(v.tex.target) || !bo_mem(dev, v, 0, v.size, tb.tex.mem))
                return abi::kErrInval;
            const pipe::Mem m = tb.tex.mem;
            tb.tex = v.tex;
            tb.tex.mem = m;
            for (uint32_t k = 0; k < 4; ++k) tb.tex.swizzle[k] = b.swizzle[k];
            tb.tex.base_level = b.base < v.tex.levels ? b.base : v.tex.levels - 1;
            tb.tex.max_level = b.max < v.tex.levels - 1 ? b.max : v.tex.levels - 1;
        }
    return 0;
}

int32_t shader_create(fb::FbDev* dev, PipeClient& pc, const uint8_t* cmd, uint32_t words) {
    const uint32_t id = abi::rd_le32(cmd + 4), nbytes = abi::rd_le32(cmd + 8);
    if (!id || nbytes > (words - 3u) * 4u) return abi::kErrInval;
    ShaderObj obj;
    obj.id = id;
    obj.ir = make<shader::Module>();
    if (!obj.ir) return abi::kErrNoMem;
    if (!shader::deserialize(cmd + 12, nbytes, *obj.ir)) {
        shader_free(dev, obj);
        return abi::kErrInval;
    }
    if (hw_mode(dev)) {
        obj.hw = dev->pipe_shader_create ? dev->pipe_shader_create(dev, *obj.ir) : nullptr;
        if (!obj.hw) return shader_free(dev, obj), abi::kErrNotImpl;
    } else if (g_sw_backend.shader_create) {
        obj.sw = g_sw_backend.shader_create(*obj.ir);
        if (!obj.sw) return shader_free(dev, obj), abi::kErrNoMem;
    }
    if (ShaderObj* old = find_shader(pc, id)) {
        if (dev->hw_wait_idle) dev->hw_wait_idle(dev); // the old code may still execute
        shader_free(dev, *old);
        *old = obj;
        return 0;
    }
    if (!pc.shaders.push(obj)) return shader_free(dev, obj), abi::kErrNoMem;
    return 0;
}

int32_t shader_destroy(fb::FbDev* dev, PipeClient& pc, uint32_t id) {
    for (size_t i = 0; i < pc.shaders.size(); ++i) {
        if (pc.shaders[i].id != id) continue;
        if (dev->hw_wait_idle) dev->hw_wait_idle(dev);
        shader_free(dev, pc.shaders[i]);
        pc.shaders[i] = pc.shaders.back();
        pc.shaders.pop();
        if (pc.vs_id == id) pc.vs_id = 0;
        if (pc.fs_id == id) pc.fs_id = 0;
        return 0;
    }
    return abi::kErrNoEnt;
}

// Ordered CPU-side write into a BO: driver queue when available, else after the GPU is idle.
bool bo_write(fb::FbDev* dev, const BoView& v, uint64_t off, const uint8_t* src, uint32_t n) {
    if (hw_mode(dev) && v.in_vram && dev->pipe_write) return dev->pipe_write(dev, v.vram + off, src, n);
    if (dev->hw_wait_idle) dev->hw_wait_idle(dev);
    volatile uint8_t* d = v.cpu + off;
    for (uint32_t i = 0; i < n; ++i) d[i] = src[i];
    return true;
}

int32_t tex_write(fb::FbDev* dev, uint32_t pid, const uint8_t* cmd, uint32_t words) {
    auto arg = [&](uint32_t i) { return abi::rd_le32(cmd + i * 4); };
    BoView v;
    if (!bo_view(dev, arg(1), pid, v) || v.tex.fmt == PipeFmt::kNone) return abi::kErrInval;
    const pipe::Texture& t = v.tex;
    const uint32_t level = arg(2), layer = arg(3), x = arg(4), y = arg(5), w = arg(6), h = arg(7);
    if (level >= t.levels) return abi::kErrInval;
    const uint32_t lw = (t.width >> level) ? t.width >> level : 1, lh = (t.height >> level) ? t.height >> level : 1;
    const uint32_t ld = t.target == abi::PipeTexTarget::k3D ? ((t.depth >> level) ? t.depth >> level : 1) : t.depth;
    const pipe::FmtInfo& fi = pipe::fmt_info(t.fmt);
    if (layer >= ld || !w || !h || uint64_t{x} + w > lw || uint64_t{y} + h > lh) return abi::kErrInval;
    // Compressed uploads cover whole 4x4 blocks
    const uint32_t bw = fi.compressed ? 4 : 1;
    if (fi.compressed && ((x | y) & 3 || ((w & 3) && x + w != lw) || ((h & 3) && y + h != lh))) return abi::kErrInval;
    const uint64_t row = uint64_t{(w + bw - 1) / bw} * fi.bytes, rows = (h + bw - 1) / bw;
    if (row * rows > uint64_t{words - 8u} * 4u) return abi::kErrInval;
    const uint8_t* src = cmd + 32;
    if (hw_mode(dev) && dev->pipe_tex_size) { // driver layout: only the driver can place texels
        if (!dev->pipe_tex_write) return abi::kErrNotImpl;
        if (!v.in_vram) return abi::kErrInval;
        pipe::Texture tt = t;
        tt.mem = {v.vram, v.size};
        return dev->pipe_tex_write(dev, tt, level, layer, x, y, w, h, src) ? 0 : abi::kErrInval;
    }
    const uint64_t base = pipe::linear_offset(t, level, layer);
    const uint64_t pitch = uint64_t{(lw + bw - 1) / bw} * fi.bytes;
    for (uint64_t r = 0; r < rows; ++r) {
        const uint64_t off = base + (y / bw + r) * pitch + uint64_t{x / bw} * fi.bytes;
        if (off + row > v.size || !bo_write(dev, v, off, src + r * row, static_cast<uint32_t>(row))) return abi::kErrInval;
    }
    return 0;
}

int32_t buf_copy(fb::FbDev* dev, uint32_t pid, uint32_t dh, uint32_t doff, uint32_t sh, uint32_t soff, uint32_t n) {
    BoView d, s;
    if (!bo_view(dev, dh, pid, d) || !bo_view(dev, sh, pid, s) || doff > d.size || n > d.size - doff ||
        soff > s.size || n > s.size - soff)
        return abi::kErrInval;
    if (hw_mode(dev) && d.in_vram && s.in_vram && dev->pipe_copy)
        return dev->pipe_copy(dev, d.vram + doff, s.vram + soff, n) ? 0 : abi::kErrInval;
    if (dev->hw_wait_idle) dev->hw_wait_idle(dev);
    volatile uint8_t* dp = d.cpu + doff;
    const volatile uint8_t* sp = s.cpu + soff;
    if (dp < sp) {
        for (uint32_t i = 0; i < n; ++i) dp[i] = sp[i];
    } else {
        for (uint32_t i = n; i-- > 0;) dp[i] = sp[i];
    }
    return 0;
}

// Rect inside the surface, computed without wrap.
bool rect_in(const pipe::Rect& r, const pipe::Surface& s) {
    return r.w && r.h && uint64_t{r.x} + r.w <= s.width && uint64_t{r.y} + r.h <= s.height;
}

int32_t blit(fb::FbDev* dev, uint32_t pid, const uint8_t* cmd) {
    auto arg = [&](uint32_t i) { return abi::rd_le32(cmd + 4 * i); };
    pipe::Surface ds, ss;
    const pipe::Rect dr{arg(4), arg(5), arg(6), arg(7)}, sr{arg(11), arg(12), arg(13), arg(14)};
    const uint32_t filter = arg(15);
    if (!surface(dev, pid, arg(1), false, arg(2), arg(3), ds) || !surface(dev, pid, arg(8), false, arg(9), arg(10), ss) ||
        !rect_in(dr, ds) || !rect_in(sr, ss) || filter > static_cast<uint32_t>(abi::PipeFilter::kLinear))
        return abi::kErrInval;
    if (hw_mode(dev))
        return !dev->pipe_blit                                                          ? abi::kErrNotImpl
               : dev->pipe_blit(dev, ds, dr, ss, sr, static_cast<abi::PipeFilter>(filter)) ? 0
                                                                                        : abi::kErrInval;
    if (!g_sw_backend.blit) return abi::kErrNotImpl;
    if (dev->hw_wait_idle) dev->hw_wait_idle(dev);
    return g_sw_backend.blit(ds, dr, ss, sr, static_cast<abi::PipeFilter>(filter)) ? 0 : abi::kErrInval;
}

int32_t run_draw(fb::FbDev* dev, PipeClient& pc, uint32_t pid, const pipe::Draw& d) {
    if (d.prim > abi::PipePrim::kTriangleFan || !d.count || !d.instances || d.instances > kMaxInstances)
        return abi::kErrInval;
    if (d.indexed && (pc.ib.handle == kPipeNone)) return abi::kErrInval;
    if (const int32_t r = resolve(dev, pc, pid, true)) return r;
    if (hw_mode(dev)) return dev->pipe_draw(dev, pc.st, d) ? (pc.st.dirty = 0, 0) : abi::kErrInval;
    if (!g_sw_backend.draw) return abi::kErrNotImpl;
    if (dev->hw_wait_idle) dev->hw_wait_idle(dev); // surfaces may be written by 2D hooks
    return g_sw_backend.draw(pc.st, d) ? (pc.st.dirty = 0, 0) : abi::kErrInval;
}

pipe::Stencil stencil(const uint8_t* p) {
    auto a = [&](uint32_t i) { return abi::rd_le32(p + i * 4); };
    pipe::Stencil s;
    s.func = static_cast<abi::PipeCompare>(a(0) & 7);
    s.fail = static_cast<abi::PipeStencilOp>(a(1) & 7);
    s.zfail = static_cast<abi::PipeStencilOp>(a(2) & 7);
    s.zpass = static_cast<abi::PipeStencilOp>(a(3) & 7);
    s.ref = static_cast<uint8_t>(a(4)), s.mask = static_cast<uint8_t>(a(5)), s.writemask = static_cast<uint8_t>(a(6));
    return s;
}

} // namespace

void pipe_client_destroy(fb::FbDev* dev, PipeClient* pc) {
    if (!pc) return;
    if (!pc->shaders.empty() && dev->hw_wait_idle) dev->hw_wait_idle(dev);
    for (ShaderObj& s : pc->shaders) shader_free(dev, s);
    destroy(pc);
}

int32_t pipe_exec(fb::FbDev* dev, PipeClient& pc, uint32_t pid, const uint8_t* cmd, uint32_t words) {
    auto arg = [&](uint32_t i) { return i < words ? abi::rd_le32(cmd + i * 4) : 0u; };
    auto argf = [&](uint32_t i) { return f32(arg(i)); };
    auto need = [&](uint32_t n) { return words >= n; };
    pipe::State& st = pc.st;
    const auto op = abi::gpu_cmd_op(abi::rd_le32(cmd));
    switch (op) {
    case GpuCmdOp::kPipeShaderCreate: return need(3) ? shader_create(dev, pc, cmd, words) : abi::kErrInval;
    case GpuCmdOp::kPipeShaderDestroy: return need(2) ? shader_destroy(dev, pc, arg(1)) : abi::kErrInval;
    case GpuCmdOp::kPipeBindShaders: {
        if (!need(3)) return abi::kErrInval;
        const ShaderObj* vs = arg(1) ? find_shader(pc, arg(1)) : nullptr;
        const ShaderObj* fs = arg(2) ? find_shader(pc, arg(2)) : nullptr;
        if ((arg(1) && (!vs || vs->ir->stage != shader::Stage::kVertex)) ||
            (arg(2) && (!fs || fs->ir->stage != shader::Stage::kFragment)))
            return abi::kErrInval;
        pc.vs_id = arg(1), pc.fs_id = arg(2), st.dirty |= pipe::kDirtyShaders;
        return 0;
    }
    case GpuCmdOp::kPipeSetTargets: {
        const uint32_t n = arg(1);
        if (!need(5) || n > pipe::kMaxTargets || !need(5 + 3 * n)) return abi::kErrInval;
        st.ncolor = n, pc.zs_h = arg(2), pc.zs_level = arg(3), pc.zs_layer = arg(4);
        for (uint32_t i = 0; i < n; ++i)
            pc.color_h[i] = arg(5 + 3 * i), pc.color_level[i] = arg(6 + 3 * i), pc.color_layer[i] = arg(7 + 3 * i);
        st.dirty |= pipe::kDirtyTargets;
        return resolve(dev, pc, pid, false);
    }
    case GpuCmdOp::kPipeSetViewport: {
        if (!need(7)) return abi::kErrInval;
        for (uint32_t i = 1; i <= 6; ++i)
            if (!finite(argf(i))) return abi::kErrInval;
        constexpr float kLim = 32768.0f;
        st.vp = {clampf(argf(1), -kLim, kLim), clampf(argf(2), -kLim, kLim), clampf(argf(3), -kLim, kLim),
                 clampf(argf(4), -kLim, kLim), clampf(argf(5), 0.0f, 1.0f), clampf(argf(6), 0.0f, 1.0f)};
        st.dirty |= pipe::kDirtyViewport;
        return 0;
    }
    case GpuCmdOp::kPipeSetScissor: {
        if (!need(6)) return abi::kErrInval;
        constexpr uint32_t kLim = 16384;
        st.scissor_en = arg(1) != 0;
        st.scissor = {arg(2) < kLim ? arg(2) : kLim, arg(3) < kLim ? arg(3) : kLim, arg(4) < kLim ? arg(4) : kLim,
                      arg(5) < kLim ? arg(5) : kLim};
        st.dirty |= pipe::kDirtyViewport;
        return 0;
    }
    case GpuCmdOp::kPipeSetBlend: {
        if (!need(10) || arg(1) >= pipe::kMaxTargets) return abi::kErrInval;
        constexpr uint32_t kFactors = static_cast<uint32_t>(abi::PipeBlendFactor::kSrcAlphaSaturate);
        constexpr uint32_t kEqs = static_cast<uint32_t>(abi::PipeBlendEq::kMax);
        if (arg(3) > kFactors || arg(4) > kFactors || arg(6) > kFactors || arg(7) > kFactors || arg(5) > kEqs ||
            arg(8) > kEqs)
            return abi::kErrInval;
        pipe::Blend& b = st.blend[arg(1)];
        b.enable = arg(2) != 0;
        b.src_rgb = static_cast<abi::PipeBlendFactor>(arg(3)), b.dst_rgb = static_cast<abi::PipeBlendFactor>(arg(4));
        b.eq_rgb = static_cast<abi::PipeBlendEq>(arg(5));
        b.src_a = static_cast<abi::PipeBlendFactor>(arg(6)), b.dst_a = static_cast<abi::PipeBlendFactor>(arg(7));
        b.eq_a = static_cast<abi::PipeBlendEq>(arg(8));
        b.color_mask = static_cast<uint8_t>(arg(9) & 0xf);
        st.dirty |= pipe::kDirtyBlend;
        return 0;
    }
    case GpuCmdOp::kPipeSetBlendColor:
        if (!need(5)) return abi::kErrInval;
        for (uint32_t i = 0; i < 4; ++i) st.blend_color[i] = finite(argf(1 + i)) ? argf(1 + i) : 0.0f;
        st.dirty |= pipe::kDirtyBlend;
        return 0;
    case GpuCmdOp::kPipeSetDepthStencil:
        if (!need(17)) return abi::kErrInval;
        st.ds.depth_test = arg(1) & abi::kPipeDsDepthTest, st.ds.depth_write = arg(1) & abi::kPipeDsDepthWrite;
        st.ds.stencil = arg(1) & abi::kPipeDsStencil;
        st.ds.depth_func = static_cast<abi::PipeCompare>(arg(2) & 7);
        st.ds.front = stencil(cmd + 12), st.ds.back = stencil(cmd + 40);
        st.dirty |= pipe::kDirtyDs;
        return 0;
    case GpuCmdOp::kPipeSetRaster: {
        if (!need(11) || arg(2) > 3 || arg(3) > 2 || arg(4) > 2) return abi::kErrInval;
        pipe::Raster& r = st.rs;
        r.flags = arg(1), r.cull = static_cast<abi::PipeCull>(arg(2));
        r.poly_front = static_cast<abi::PipePolyMode>(arg(3)), r.poly_back = static_cast<abi::PipePolyMode>(arg(4));
        r.offset_factor = finite(argf(5)) ? argf(5) : 0.0f, r.offset_units = finite(argf(6)) ? argf(6) : 0.0f;
        r.offset_clamp = finite(argf(7)) ? argf(7) : 0.0f;
        r.point_size = clampf(argf(8), 0.125f, 2048.0f), r.line_width = clampf(argf(9), 0.125f, 64.0f);
        r.clip_mask = arg(10) & 0xff;
        st.dirty |= pipe::kDirtyRaster;
        return 0;
    }
    case GpuCmdOp::kPipeSetVertexBuffer:
        if (!need(6) || arg(1) >= pipe::kMaxVertexBuffers || arg(4) > 2048) return abi::kErrInval;
        pc.vb[arg(1)] = {arg(2), arg(3), arg(4), arg(5)};
        st.dirty |= pipe::kDirtyVertex;
        return 0;
    case GpuCmdOp::kPipeSetVertexAttribs: {
        const uint32_t n = arg(1);
        if (!need(2) || n > pipe::kMaxAttribs || !need(2 + 4 * n)) return abi::kErrInval;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t loc = arg(2 + 4 * i), slot = arg(3 + 4 * i), fmt = arg(4 + 4 * i), off = arg(5 + 4 * i);
            if (loc >= pipe::kMaxAttribs || slot >= pipe::kMaxVertexBuffers || off > 2047 ||
                !pipe::fmt_is_vertex(static_cast<PipeFmt>(fmt)))
                return abi::kErrInval;
            st.attrib[i] = {static_cast<uint8_t>(loc), static_cast<uint8_t>(slot), static_cast<PipeFmt>(fmt), off};
        }
        st.nattrib = n, st.dirty |= pipe::kDirtyVertex;
        return 0;
    }
    case GpuCmdOp::kPipeSetAttribValue:
        if (!need(6) || arg(1) >= pipe::kMaxAttribs) return abi::kErrInval;
        for (uint32_t i = 0; i < 4; ++i) st.attrib_value[arg(1)][i] = arg(2 + i);
        st.dirty |= pipe::kDirtyVertex;
        return 0;
    case GpuCmdOp::kPipeSetIndexBuffer:
        if (!need(6) || (arg(3) != 1 && arg(3) != 2 && arg(3) != 4)) return abi::kErrInval;
        pc.ib = {arg(1), arg(2), arg(3), arg(4), arg(5)};
        st.dirty |= pipe::kDirtyVertex;
        return 0;
    case GpuCmdOp::kPipeSetConstants: {
        const uint32_t stage = arg(1), binding = arg(2), n = arg(3);
        if (!need(4) || stage >= pipe::kStages || binding >= pipe::kMaxCbufs || n > kMaxInlineCbuf ||
            n > (words - 4u) * 4u)
            return abi::kErrInval;
        Vec<uint8_t>& d = pc.cb_data[stage][binding];
        d.clear();
        if (!d.append(cmd + 16, n) || !d.resize((n + 15) & ~15u)) return abi::kErrNoMem;
        pc.cb[stage][binding] = {};
        st.dirty |= pipe::kDirtyCbufs;
        return 0;
    }
    case GpuCmdOp::kPipeBindConstBuffer: {
        const uint32_t stage = arg(1), binding = arg(2);
        if (!need(6) || stage >= pipe::kStages || binding >= pipe::kMaxCbufs || arg(5) > kMaxInlineCbuf)
            return abi::kErrInval;
        pc.cb[stage][binding] = {arg(3), arg(4), arg(5)};
        pc.cb_data[stage][binding].reset();
        st.dirty |= pipe::kDirtyCbufs;
        return 0;
    }
    case GpuCmdOp::kPipeSetTexture: {
        const uint32_t stage = arg(1), unit = arg(2);
        if (!need(8) || stage >= pipe::kStages || unit >= pipe::kMaxUnits ||
            arg(4) > static_cast<uint32_t>(abi::PipeTexTarget::kRect))
            return abi::kErrInval;
        TexBind& b = pc.tex[stage][unit];
        b.handle = arg(3), b.target = arg(4), b.base = arg(6), b.max = arg(7);
        for (uint32_t k = 0; k < 4; ++k) {
            const uint8_t s = static_cast<uint8_t>(arg(5) >> (8 * k));
            b.swizzle[k] = s <= abi::kPipeSwz1 ? s : abi::kPipeSwz0;
        }
        st.dirty |= pipe::kDirtyTextures;
        return 0;
    }
    case GpuCmdOp::kPipeSetSampler: {
        const uint32_t stage = arg(1), unit = arg(2);
        if (!need(20) || stage >= pipe::kStages || unit >= pipe::kMaxUnits) return abi::kErrInval;
        constexpr uint32_t kWrap = static_cast<uint32_t>(abi::PipeWrap::kMirrorClampToEdge);
        if (arg(3) > kWrap || arg(4) > kWrap || arg(5) > kWrap || arg(6) > 1 || arg(7) > 1 || arg(8) > 2 ||
            (arg(13) != kPipeNone && arg(13) > 7))
            return abi::kErrInval;
        pipe::Sampler& s = st.tex[stage][unit].samp;
        for (uint32_t k = 0; k < 3; ++k) s.wrap[k] = static_cast<abi::PipeWrap>(arg(3 + k));
        s.min = static_cast<abi::PipeFilter>(arg(6)), s.mag = static_cast<abi::PipeFilter>(arg(7));
        s.mip = static_cast<abi::PipeMipFilter>(arg(8));
        s.lod_bias = clampf(argf(9), -16.0f, 16.0f), s.min_lod = clampf(argf(10), -1000.0f, 1000.0f);
        s.max_lod = clampf(argf(11), -1000.0f, 1000.0f);
        s.max_aniso = arg(12) < 1 ? 1 : (arg(12) > 16 ? 16 : arg(12));
        s.compare = arg(13);
        for (uint32_t k = 0; k < 4; ++k) s.border[k] = finite(argf(14 + k)) ? argf(14 + k) : 0.0f;
        st.dirty |= pipe::kDirtyTextures;
        return 0;
    }
    case GpuCmdOp::kPipeDraw: {
        if (!need(6)) return abi::kErrInval;
        pipe::Draw d;
        d.prim = static_cast<abi::PipePrim>(arg(1)), d.first = arg(2), d.count = arg(3);
        d.instances = arg(4), d.base_instance = arg(5);
        return run_draw(dev, pc, pid, d);
    }
    case GpuCmdOp::kPipeDrawIndexed: {
        if (!need(7)) return abi::kErrInval;
        pipe::Draw d;
        d.indexed = true, d.prim = static_cast<abi::PipePrim>(arg(1)), d.first = arg(2), d.count = arg(3);
        d.base_vertex = static_cast<int32_t>(arg(4)), d.instances = arg(5), d.base_instance = arg(6);
        return run_draw(dev, pc, pid, d);
    }
    case GpuCmdOp::kPipeClear: {
        if (!need(8)) return abi::kErrInval;
        pipe::Clear c;
        c.mask = arg(1);
        for (uint32_t i = 0; i < 4; ++i) c.color[i] = finite(argf(2 + i)) ? argf(2 + i) : 0.0f;
        c.depth = clampf(argf(6), 0.0f, 1.0f), c.stencil = static_cast<uint8_t>(arg(7));
        if (const int32_t r = resolve(dev, pc, pid, false)) return r;
        if (hw_mode(dev) && dev->pipe_clear) return dev->pipe_clear(dev, st, c) ? 0 : abi::kErrInval;
        if (hw_mode(dev) || !g_sw_backend.clear) return abi::kErrNotImpl;
        if (dev->hw_wait_idle) dev->hw_wait_idle(dev);
        return g_sw_backend.clear(st, c) ? 0 : abi::kErrInval;
    }
    case GpuCmdOp::kBufWrite: {
        BoView v;
        const uint32_t off = arg(2), n = arg(3);
        if (!need(4) || n > (words - 4u) * 4u || !bo_view(dev, arg(1), pid, v) || off > v.size || n > v.size - off)
            return abi::kErrInval;
        return bo_write(dev, v, off, cmd + 16, n) ? 0 : abi::kErrInval;
    }
    case GpuCmdOp::kTexWrite: return need(8) ? tex_write(dev, pid, cmd, words) : abi::kErrInval;
    case GpuCmdOp::kPipeCopyBuffer:
        return need(6) ? buf_copy(dev, pid, arg(1), arg(2), arg(3), arg(4), arg(5)) : abi::kErrInval;
    case GpuCmdOp::kPipeBlit: return need(16) ? blit(dev, pid, cmd) : abi::kErrInval;
    default: return abi::kErrInval;
    }
}

} // namespace gpusrv
